/*
 * Ledger storage: the tables, ledger_init(), appending entries (with TXN headers)
 * and the tree functions ledger_size() and ledger_peaks().
 */
#include <string.h>

#include "ledger_int.h"
#include "mmr.h"
#include "qcbor/qcbor_encode.h"
#include "sha-256.h"
SQLITE_EXTENSION_INIT3

static int fail(char **err, int rc, const char *msg) {
    *err = sqlite3_mprintf("ledger: %s", msg);
    return rc;
}

/* Milliseconds since the Unix epoch, from SQLite's clock (so also wasi's). */
static sqlite3_int64 now_ms(void) {
    sqlite3_vfs *vfs = sqlite3_vfs_find(NULL);
    sqlite3_int64 t = 0;
    if (vfs && vfs->iVersion >= 2 && vfs->xCurrentTimeInt64) {
        vfs->xCurrentTimeInt64(vfs, &t);
    } else if (vfs) {
        double d = 0;
        vfs->xCurrentTime(vfs, &d);
        t = (sqlite3_int64)(d * 86400000.0);
    }
    return t - INT64_C(210866760000000); /* Julian day 0 to 1970-01-01, in ms */
}

/* ---- Encoding the two entries storage writes itself ---- */

static size_t finish(QCBOREncodeContext *e) {
    UsefulBufC out;
    return QCBOREncode_Finish(e, &out) == QCBOR_SUCCESS ? out.len : 0;
}

static size_t encode_txn(sqlite3_int64 ts, uint8_t *buf, size_t cap) {
    QCBOREncodeContext e;
    QCBOREncode_Init(&e, (UsefulBuf){buf, cap});
    QCBOREncode_OpenArray(&e);
    QCBOREncode_AddUInt64(&e, LEDGER_TXN);
    QCBOREncode_AddInt64(&e, ts);
    QCBOREncode_CloseArray(&e);
    return finish(&e);
}

/* INIT [0, version, [[name, value], ...]]: every option, sorted by name. */
size_t ledger_init_entry(int erasable, int row_index, uint8_t *buf, size_t cap) {
    QCBOREncodeContext e;
    QCBOREncode_Init(&e, (UsefulBuf){buf, cap});
    QCBOREncode_OpenArray(&e);
    QCBOREncode_AddUInt64(&e, LEDGER_INIT);
    QCBOREncode_AddUInt64(&e, LEDGER_FORMAT_VERSION);
    QCBOREncode_OpenArray(&e);
    QCBOREncode_OpenArray(&e);
    QCBOREncode_AddSZString(&e, "erasable");
    QCBOREncode_AddBool(&e, erasable);
    QCBOREncode_CloseArray(&e);
    QCBOREncode_OpenArray(&e);
    QCBOREncode_AddSZString(&e, "row_index");
    QCBOREncode_AddBool(&e, row_index);
    QCBOREncode_CloseArray(&e);
    QCBOREncode_CloseArray(&e);
    QCBOREncode_CloseArray(&e);
    return finish(&e);
}

/* ---- Reading tree nodes ---- */

void ledger_leaf_value(uint64_t seq, const void *entry, size_t len, uint8_t out[MMR_HASH]) {
    uint8_t digest[MMR_HASH];
    calc_sha_256(digest, entry, len);
    mmr_leaf_value(mmr_leaf_index(seq), "", 0, digest, out);
}

int ledger_read_node(void *ctx, uint64_t idx, uint8_t out[MMR_HASH]) {
    ledger_reader *r = ctx;
    int leaf = mmr_index_height(idx) == 0;
    sqlite3_stmt **st = leaf ? &r->entry : &r->node;
    if (!*st && sqlite3_prepare_v2(r->db,
                                   leaf ? "SELECT entry FROM main._ledger WHERE seq = ?1"
                                        : "SELECT hash FROM main._ledger_mmr WHERE idx = ?1",
                                   -1, st, NULL) != SQLITE_OK)
        return 1;
    uint64_t key = leaf ? mmr_leaf_count(idx) : idx;
    sqlite3_reset(*st);
    sqlite3_bind_int64(*st, 1, (sqlite3_int64)key);
    if (sqlite3_step(*st) != SQLITE_ROW || sqlite3_column_type(*st, 0) != SQLITE_BLOB)
        return 1;
    const void *b = sqlite3_column_blob(*st, 0);
    int n = sqlite3_column_bytes(*st, 0);
    if (leaf)
        ledger_leaf_value(key, b, (size_t)n, out);
    else if (n == MMR_HASH)
        memcpy(out, b, MMR_HASH);
    else
        return 1;
    return 0;
}

void ledger_reader_close(ledger_reader *r) {
    sqlite3_finalize(r->entry);
    sqlite3_finalize(r->node);
}

/* ---- Appending ---- */

static int insert(ledger *L, const char *sql, sqlite3_int64 key, const void *blob, size_t n) {
    sqlite3_stmt *st;
    int rc = sqlite3_prepare_v2(L->db, sql, -1, &st, NULL);
    if (rc != SQLITE_OK)
        return rc;
    sqlite3_bind_int64(st, 1, key);
    sqlite3_bind_blob(st, 2, blob, (int)n, SQLITE_STATIC);
    L->writing++;
    rc = sqlite3_step(st);
    L->writing--;
    sqlite3_finalize(st);
    return rc == SQLITE_DONE ? SQLITE_OK : rc;
}

/* Stores entry `seq` and the parents its leaf completes. */
static int append_one(ledger *L, sqlite3_int64 seq, const uint8_t *entry, size_t len, char **err) {
    if (len == 0 || len > 0x7fffffff)
        return fail(err, SQLITE_TOOBIG, "entry is empty or too large");
    uint64_t size = mmr_size((uint64_t)seq);
    uint8_t f[MMR_HASH], out[MMR_MAX * MMR_HASH];
    ledger_leaf_value((uint64_t)seq, entry, len, f);
    ledger_reader r = {L->db, NULL, NULL};
    int n = mmr_append(size, f, ledger_read_node, &r, out);
    ledger_reader_close(&r);
    if (n < 0)
        return fail(err, SQLITE_CORRUPT, "a tree node is missing or malformed; run ledger_check()");

    int rc = insert(L, "INSERT INTO main._ledger(seq, entry) VALUES (?1, ?2)", seq, entry, len);
    for (int k = 1; rc == SQLITE_OK && k < n; k++)
        rc = insert(L, "INSERT INTO main._ledger_mmr(idx, hash) VALUES (?1, ?2)",
                    (sqlite3_int64)size + k, out + (size_t)k * MMR_HASH, MMR_HASH);
    return rc == SQLITE_OK ? rc : fail(err, rc, sqlite3_errmsg(L->db));
}

static int on_commit(void *p) {
    ((ledger *)p)->txn_open = 0;
    return 0;
}

static void on_rollback(void *p) { ((ledger *)p)->txn_open = 0; }

int ledger_leaves(ledger *L, sqlite3_int64 *leaves, char **err) {
    sqlite3_stmt *st;
    if (sqlite3_prepare_v2(L->db, "SELECT max(seq) FROM main._ledger", -1, &st, NULL) != SQLITE_OK)
        return fail(err, SQLITE_ERROR, "not initialized; call ledger_init() or ledger_track()");
    int rc = sqlite3_step(st);
    *leaves = sqlite3_column_type(st, 0) == SQLITE_NULL ? 0 : sqlite3_column_int64(st, 0) + 1;
    sqlite3_finalize(st);
    return rc == SQLITE_ROW ? SQLITE_OK : fail(err, rc, sqlite3_errmsg(L->db));
}

int ledger_append(ledger *L, const uint8_t *entry, size_t len, sqlite3_int64 *seq, char **err) {
    /* SQLite can't chain hooks, so the ledger owns both (DESIGN.md, decision U). */
    void *c = sqlite3_commit_hook(L->db, on_commit, L);
    void *r = sqlite3_rollback_hook(L->db, on_rollback, L);
    if ((c && c != L) || (r && r != L))
        return fail(err, SQLITE_MISUSE,
                    "another commit or rollback hook was set on this connection; the ledger "
                    "needs both to group entries by transaction");

    /* DDL made without ledger_exec is logged before the entry it precedes. */
    int rc = schema_check(L, err);
    if (rc != SQLITE_OK)
        return rc;
    sqlite3_int64 leaves;
    rc = ledger_leaves(L, &leaves, err);
    if (rc != SQLITE_OK)
        return rc;
    /* A ROLLBACK TO can remove this transaction's header: then its seq is gone. */
    if (!L->txn_open || L->txn_seq >= leaves) {
        uint8_t buf[16];
        size_t n = encode_txn(now_ms(), buf, sizeof buf);
        rc = append_one(L, leaves, buf, n, err);
        if (rc != SQLITE_OK)
            return rc;
        L->txn_open = 1;
        L->txn_seq = leaves++;
    }
    if (seq)
        *seq = leaves;
    return append_one(L, leaves, entry, len, err);
}

int ledger_config(ledger *L, char **err) {
    if (L->cfg_loaded)
        return SQLITE_OK;
    sqlite3_stmt *st;
    if (sqlite3_prepare_v2(L->db,
                           "SELECT (SELECT value FROM main._ledger_meta WHERE key = 'erasable'), "
                           "(SELECT value FROM main._ledger_meta WHERE key = 'row_index')",
                           -1, &st, NULL) != SQLITE_OK)
        return fail(err, SQLITE_ERROR, "not initialized; call ledger_init() or ledger_track()");
    int rc = sqlite3_step(st);
    if (rc == SQLITE_ROW) {
        L->erasable = sqlite3_column_int(st, 0);
        L->row_index = sqlite3_column_int(st, 1);
        L->cfg_loaded = 1;
        L->inited = 1;
    }
    sqlite3_finalize(st);
    return rc == SQLITE_ROW ? SQLITE_OK : fail(err, rc, sqlite3_errmsg(L->db));
}

int ledger_write(ledger *L, const char *sql, int nargs, const sqlite3_int64 *ints,
                 const void *const *blobs, const size_t *lens) {
    sqlite3_stmt *st;
    int rc = sqlite3_prepare_v2(L->db, sql, -1, &st, NULL);
    if (rc != SQLITE_OK)
        return rc;
    for (int k = 0; k < nargs; k++) {
        if (blobs && blobs[k])
            sqlite3_bind_blob64(st, k + 1, blobs[k], lens[k], SQLITE_STATIC);
        else
            sqlite3_bind_int64(st, k + 1, ints[k]);
    }
    L->writing++;
    rc = sqlite3_step(st);
    L->writing--;
    sqlite3_finalize(st);
    return rc == SQLITE_DONE ? SQLITE_OK : rc;
}

/* ---- ledger_init ---- */

static int table_exists(sqlite3 *db, const char *name) {
    sqlite3_stmt *st;
    if (sqlite3_prepare_v2(db,
                           "SELECT 1 FROM main.sqlite_schema WHERE type = 'table' AND name = ?1",
                           -1, &st, NULL) != SQLITE_OK)
        return 0;
    sqlite3_bind_text(st, 1, name, -1, SQLITE_STATIC);
    int found = sqlite3_step(st) == SQLITE_ROW;
    sqlite3_finalize(st);
    return found;
}

/* Reads {"erasable": bool, "row_index": bool}; anything else is an error. */
static int parse_config(sqlite3 *db, const char *json, int *erasable, int *row_index, char **err) {
    sqlite3_stmt *st;
    int rc = sqlite3_prepare_v2(db, "SELECT json_type(?1) = 'object'", -1, &st, NULL);
    if (rc != SQLITE_OK)
        return fail(err, rc, sqlite3_errmsg(db));
    sqlite3_bind_text(st, 1, json, -1, SQLITE_STATIC);
    int obj = sqlite3_step(st) == SQLITE_ROW && sqlite3_column_int(st, 0);
    sqlite3_finalize(st);
    if (!obj)
        return fail(err, SQLITE_ERROR, "configuration must be a JSON object");

    rc = sqlite3_prepare_v2(db, "SELECT key, type FROM json_each(?1)", -1, &st, NULL);
    if (rc != SQLITE_OK)
        return fail(err, rc, sqlite3_errmsg(db));
    sqlite3_bind_text(st, 1, json, -1, SQLITE_STATIC);
    int seen[2] = {0, 0}, *vals[2] = {erasable, row_index};
    while ((rc = sqlite3_step(st)) == SQLITE_ROW) {
        const char *key = (const char *)sqlite3_column_text(st, 0);
        const char *type = (const char *)sqlite3_column_text(st, 1);
        int k = key && !strcmp(key, "erasable") ? 0 : key && !strcmp(key, "row_index") ? 1 : -1;
        int is_bool = type && (strcmp(type, "true") == 0 || strcmp(type, "false") == 0);
        if (k < 0 || seen[k] || !is_bool) {
            *err = sqlite3_mprintf("ledger: unknown, repeated or non-boolean option \"%s\"; "
                                   "the options are erasable and row_index",
                                   key ? key : "");
            sqlite3_finalize(st);
            return SQLITE_ERROR;
        }
        seen[k] = 1;
        *vals[k] = !strcmp(type, "true");
    }
    sqlite3_finalize(st);
    if (rc != SQLITE_DONE)
        return fail(err, rc, sqlite3_errmsg(db));
    if (!seen[1])
        *row_index = *erasable;
    return SQLITE_OK;
}

/* Writes are allowed only while the extension itself is writing; _ledger, _ledger_mmr and
 * _ledger_rowidx never change once written. */
static char *guard_sql(const char *t, int append_only) {
    const char *cond = append_only ? "" : "WHEN NOT _ledger_writing() ";
    const char *why = append_only ? "is append-only" : "is written only by sqlite-ledger";
    return sqlite3_mprintf(
        "CREATE TRIGGER main.%s_guard_insert BEFORE INSERT ON %s WHEN NOT _ledger_writing() BEGIN "
        "SELECT RAISE(ABORT, 'ledger: %s is written only by sqlite-ledger'); END;"
        "CREATE TRIGGER main.%s_guard_update BEFORE UPDATE ON %s %sBEGIN "
        "SELECT RAISE(ABORT, 'ledger: %s %s'); END;"
        "CREATE TRIGGER main.%s_guard_delete BEFORE DELETE ON %s %sBEGIN "
        "SELECT RAISE(ABORT, 'ledger: %s %s'); END;",
        t, t, t, t, t, cond, t, why, t, t, cond, t, why);
}

static int create_tables(ledger *L, int erasable, int row_index, char **err) {
    static const struct {
        const char *name, *cols;
        int append_only;
    } T[] = {
        {"_ledger_meta", "(key TEXT PRIMARY KEY, value) WITHOUT ROWID", 0},
        {"_ledger", "(seq INTEGER PRIMARY KEY, entry BLOB NOT NULL)", 1},
        /* active: 1 tracked, 0 untracked, -1 dropped. Names follow renames until a drop. */
        {"_ledger_tables",
         "(tbl INTEGER PRIMARY KEY, name TEXT NOT NULL, active INTEGER NOT NULL, sql TEXT)", 0},
        {"_ledger_mmr", "(idx INTEGER PRIMARY KEY, hash BLOB NOT NULL)", 1},
        {"_ledger_vault", "(seq INTEGER PRIMARY KEY, salt BLOB NOT NULL, payload BLOB NOT NULL)",
         0},
        {"_ledger_rowidx",
         "(tbl INTEGER NOT NULL, key BLOB NOT NULL, seq INTEGER NOT NULL, "
         "PRIMARY KEY (tbl, key, seq)) WITHOUT ROWID",
         1},
        {"_ledger_schema",
         "(type TEXT, name TEXT, tbl_name TEXT, rootpage INTEGER, sql TEXT, "
         "PRIMARY KEY (type, name)) WITHOUT ROWID",
         0},
        /* The columns each version of a table's triggers logs, from entry seq on (key: column
         * indexes in PRIMARY KEY order). Both are CBOR arrays. */
        {"_ledger_columns",
         "(tbl INTEGER NOT NULL, seq INTEGER NOT NULL, cols BLOB NOT NULL, keys BLOB NOT NULL, "
         "PRIMARY KEY (tbl, seq)) WITHOUT ROWID",
         1},
        /* Every name a tracked table has had. A name stays with its table: no other table can
         * be tracked under it or renamed to it. */
        {"_ledger_names", "(name TEXT PRIMARY KEY COLLATE NOCASE, tbl INTEGER NOT NULL) WITHOUT ROWID",
         1},
    };
    int rc = SQLITE_OK;
    for (size_t k = 0; rc == SQLITE_OK && k < sizeof T / sizeof *T; k++) {
        if ((k == 4 && !erasable) || (k == 5 && !row_index))
            continue;
        char *guards = guard_sql(T[k].name, T[k].append_only);
        char *sql = sqlite3_mprintf("CREATE TABLE main.%s%s;%s", T[k].name, T[k].cols, guards);
        rc = sql && guards ? sqlite3_exec(L->db, sql, NULL, NULL, err) : SQLITE_NOMEM;
        sqlite3_free(sql);
        sqlite3_free(guards);
    }
    if (rc != SQLITE_OK && !*err)
        return fail(err, rc, "out of memory");
    return rc;
}

static int write_meta(ledger *L, int erasable, int row_index) {
    sqlite3_stmt *st;
    int rc = sqlite3_prepare_v2(L->db,
                                "INSERT INTO main._ledger_meta(key, value) VALUES "
                                "('format_version', ?1), ('erasable', ?2), "
                                "('row_index', ?3)",
                                -1, &st, NULL);
    if (rc != SQLITE_OK)
        return rc;
    sqlite3_bind_int(st, 1, LEDGER_FORMAT_VERSION);
    sqlite3_bind_int(st, 2, erasable);
    sqlite3_bind_int(st, 3, row_index);
    L->writing++;
    rc = sqlite3_step(st);
    L->writing--;
    sqlite3_finalize(st);
    return rc == SQLITE_DONE ? SQLITE_OK : rc;
}

int ledger_init_db(ledger *L, const char *json, char **err) {
    if (table_exists(L->db, "_ledger"))
        return fail(err, SQLITE_ERROR, "already initialized; the configuration can't change");
    int erasable = 0, row_index = 0;
    int rc = parse_config(L->db, json, &erasable, &row_index, err);
    if (rc != SQLITE_OK)
        return rc;

    uint8_t buf[64];
    size_t n = ledger_init_entry(erasable, row_index, buf, sizeof buf);
    rc = sqlite3_exec(L->db, "SAVEPOINT ledger_init", NULL, NULL, err);
    if (rc != SQLITE_OK)
        return rc;
    int ddl = L->ddl;
    L->ddl = LEDGER_DDL_INTERNAL;
    rc = create_tables(L, erasable, row_index, err);
    if (rc == SQLITE_OK) {
        rc = write_meta(L, erasable, row_index);
        if (rc != SQLITE_OK)
            fail(err, rc, sqlite3_errmsg(L->db));
    }
    if (rc == SQLITE_OK)
        rc = append_one(L, 0, buf, n, err);
    /* The schema at INIT isn't logged; TRACK holds each tracked table's CREATE. */
    if (rc == SQLITE_OK)
        rc = schema_sync(L, NULL, 0, err);
    L->ddl = ddl;
    if (rc == SQLITE_OK)
        L->inited = 1;
    sqlite3_exec(L->db,
                 rc == SQLITE_OK ? "RELEASE ledger_init"
                                 : "ROLLBACK TO ledger_init; RELEASE ledger_init",
                 NULL, NULL, NULL);
    return rc;
}

/* ---- SQL functions ---- */

void ledger_result_error(sqlite3_context *ctx, int rc, char *err) {
    sqlite3_result_error(ctx, err ? err : "ledger: error", -1);
    sqlite3_result_error_code(ctx, rc);
    sqlite3_free(err);
}

static void fn_writing(sqlite3_context *ctx, int argc, sqlite3_value **argv) {
    (void)argc;
    (void)argv;
    sqlite3_result_int(ctx, ((ledger *)sqlite3_user_data(ctx))->writing > 0);
}

static void fn_init(sqlite3_context *ctx, int argc, sqlite3_value **argv) {
    ledger *L = sqlite3_user_data(ctx);
    const char *json = "{}";
    if (argc > 1) {
        ledger_result_error(ctx, SQLITE_MISUSE,
                            sqlite3_mprintf("ledger: ledger_init takes 0 or 1 arguments"));
        return;
    }
    if (argc == 1)
        json = (const char *)sqlite3_value_text(argv[0]);
    if (!json) {
        ledger_result_error(ctx, SQLITE_MISUSE, sqlite3_mprintf("ledger: configuration is NULL"));
        return;
    }
    char *err = NULL;
    int rc = ledger_init_db(L, json, &err);
    if (rc != SQLITE_OK) {
        ledger_result_error(ctx, rc, err);
        return;
    }
    sqlite3_result_int(ctx, 1);
}

static void fn_size(sqlite3_context *ctx, int argc, sqlite3_value **argv) {
    (void)argc;
    (void)argv;
    sqlite3_int64 leaves;
    char *err = NULL;
    int rc = ledger_leaves(sqlite3_user_data(ctx), &leaves, &err);
    if (rc != SQLITE_OK) {
        ledger_result_error(ctx, rc, err);
        return;
    }
    sqlite3_result_int64(ctx, leaves);
}

int ledger_accumulator(ledger *L, sqlite3_int64 leaves, uint8_t *acc) {
    uint64_t p[MMR_MAX];
    int n = mmr_peaks(mmr_size((uint64_t)leaves), p);
    ledger_reader r = {L->db, NULL, NULL};
    for (int k = 0; n >= 0 && k < n; k++)
        if (ledger_read_node(&r, p[k], acc + (size_t)k * MMR_HASH))
            n = -1;
    ledger_reader_close(&r);
    return n;
}

/* ledger_peaks([leaves]): the accumulator, highest peak first, as one BLOB. */
static void fn_peaks(sqlite3_context *ctx, int argc, sqlite3_value **argv) {
    ledger *L = sqlite3_user_data(ctx);
    sqlite3_int64 cur, leaves;
    char *err = NULL;
    int rc = ledger_leaves(L, &cur, &err);
    if (rc != SQLITE_OK) {
        ledger_result_error(ctx, rc, err);
        return;
    }
    if (argc > 1) {
        ledger_result_error(ctx, SQLITE_MISUSE,
                            sqlite3_mprintf("ledger: ledger_peaks takes 0 or 1 arguments"));
        return;
    }
    leaves = argc ? sqlite3_value_int64(argv[0]) : cur;
    if (leaves < 0 || leaves > cur || (argc && sqlite3_value_type(argv[0]) != SQLITE_INTEGER)) {
        ledger_result_error(ctx, SQLITE_RANGE,
                            sqlite3_mprintf("ledger: size must be an integer from 0 to %lld", cur));
        return;
    }
    uint8_t acc[MMR_MAX * MMR_HASH];
    int n = ledger_accumulator(L, leaves, acc);
    if (n < 0) {
        rc = SQLITE_CORRUPT;
        ledger_result_error(
            ctx, rc,
            sqlite3_mprintf("ledger: a tree node is missing or malformed; run ledger_check()"));
        return;
    }
    sqlite3_result_blob(ctx, acc, n * MMR_HASH, SQLITE_TRANSIENT);
}

#ifdef LEDGER_TESTING
/* Test builds only: append raw entry bytes. */
/* Runs SQL as the extension (guards and authorizer let it through), to tamper in tests. */
static void fn_test_raw(sqlite3_context *ctx, int argc, sqlite3_value **argv) {
    (void)argc;
    ledger *L = sqlite3_user_data(ctx);
    char *err = NULL;
    int ddl = L->ddl;
    L->writing++;
    L->ddl = LEDGER_DDL_INTERNAL;
    int rc = sqlite3_exec(L->db, (const char *)sqlite3_value_text(argv[0]), NULL, NULL, &err);
    L->writing--;
    L->ddl = ddl;
    if (rc != SQLITE_OK) {
        ledger_result_error(ctx, rc, sqlite3_mprintf("%s", err));
        sqlite3_free(err);
        return;
    }
    sqlite3_result_int(ctx, 1);
}

static void fn_test_append(sqlite3_context *ctx, int argc, sqlite3_value **argv) {
    (void)argc;
    char *err = NULL;
    int rc = ledger_append(sqlite3_user_data(ctx), sqlite3_value_blob(argv[0]),
                           (size_t)sqlite3_value_bytes(argv[0]), NULL, &err);
    if (rc != SQLITE_OK) {
        ledger_result_error(ctx, rc, err);
        return;
    }
    sqlite3_result_int(ctx, 1);
}
#endif

ledger *store_open(sqlite3 *db) {
    ledger *L = sqlite3_malloc(sizeof *L);
    if (!L)
        return NULL;
    memset(L, 0, sizeof *L);
    L->db = db;
    /* This function owns L: SQLite frees it when the connection closes, or now if
     * registration fails. */
    if (sqlite3_create_function_v2(db, "_ledger_writing", 0, SQLITE_UTF8 | SQLITE_INNOCUOUS, L,
                                   fn_writing, NULL, NULL, sqlite3_free) != SQLITE_OK)
        return NULL;
    int rc = sqlite3_create_function(db, "ledger_init", -1, SQLITE_UTF8 | SQLITE_DIRECTONLY, L,
                                     fn_init, NULL, NULL);
    if (rc == SQLITE_OK)
        rc = sqlite3_create_function(db, "ledger_size", 0, SQLITE_UTF8, L, fn_size, NULL, NULL);
    if (rc == SQLITE_OK)
        rc = sqlite3_create_function(db, "ledger_peaks", -1, SQLITE_UTF8, L, fn_peaks, NULL, NULL);
#ifdef LEDGER_TESTING
    if (rc == SQLITE_OK)
        rc = sqlite3_create_function(db, "ledger_test_raw", 1, SQLITE_UTF8 | SQLITE_DIRECTONLY, L,
                                     fn_test_raw, NULL, NULL);
    if (rc == SQLITE_OK)
        rc = sqlite3_create_function(db, "ledger_test_append", 1, SQLITE_UTF8 | SQLITE_DIRECTONLY,
                                     L, fn_test_append, NULL, NULL);
#endif
    return rc == SQLITE_OK ? L : NULL;
}
