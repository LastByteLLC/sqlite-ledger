/*
 * Tracking: ledger_track(), ledger_untrack(), and _ledger_append(), which the tracking
 * triggers call for every row change.
 *
 * Trigger arguments, all positional (no lookups per row):
 *   INSERT  _ledger_append(tbl, 1, nkey, NEW.keys..., NEW.cols...)
 *   UPDATE  _ledger_append(tbl, 2, nkey, OLD.keys..., NEW.keys..., OLD.cols..., NEW.cols...)
 *   DELETE  _ledger_append(tbl, 3, nkey, OLD.keys..., OLD.cols...)
 */
#include <stdarg.h>
#include <string.h>

#include "codec.h"
#include "ledger_int.h"
#include "sha-256.h"
SQLITE_EXTENSION_INIT3

static int failf(char **err, int rc, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    char *msg = sqlite3_vmprintf(fmt, ap);
    va_end(ap);
    *err = sqlite3_mprintf("ledger: %s", msg ? msg : "out of memory");
    sqlite3_free(msg);
    return rc;
}

void ledger_value(sqlite3_value *v, codec_value *out) {
    memset(out, 0, sizeof *out);
    switch (sqlite3_value_type(v)) {
    case SQLITE_INTEGER:
        out->type = CV_INT;
        out->i = sqlite3_value_int64(v);
        break;
    case SQLITE_FLOAT:
        out->type = CV_REAL;
        out->d = sqlite3_value_double(v);
        break;
    case SQLITE_TEXT:
        out->type = CV_TEXT;
        out->p = sqlite3_value_text(v);
        out->n = (size_t)sqlite3_value_bytes(v);
        break;
    case SQLITE_BLOB:
        out->type = CV_BLOB;
        out->p = sqlite3_value_blob(v);
        out->n = (size_t)sqlite3_value_bytes(v);
        break;
    default:
        out->type = CV_NULL;
    }
}

static int index_key(ledger *L, sqlite3_int64 tbl, const codec_value *key, size_t nkey,
                     sqlite3_int64 seq) {
    size_t n = codec_key(key, nkey, NULL, 0);
    uint8_t *k = n ? sqlite3_malloc64(n) : NULL;
    if (!k)
        return SQLITE_NOMEM;
    codec_key(key, nkey, k, n);
    sqlite3_int64 ints[3] = {tbl, 0, seq};
    const void *blobs[3] = {NULL, k, NULL};
    size_t lens[3] = {0, n, 0};
    int rc = ledger_write(L, "INSERT INTO main._ledger_rowidx(tbl, key, seq) VALUES (?1, ?2, ?3)",
                          3, ints, blobs, lens);
    sqlite3_free(k);
    return rc;
}

/* Logs one row change. UPDATEs that change nothing are not logged. */
static int log_row(ledger *L, sqlite3_int64 tbl, int op, const codec_value *key,
                   const codec_value *new_key, size_t nkey, const codec_value *old_row,
                   const codec_value *new_row, size_t ncols, char **err) {
    int rc = ledger_config(L, err);
    if (rc == SQLITE_OK) /* before anything is skipped: stale triggers must not pass */
        rc = schema_check(L, err);
    if (rc != SQLITE_OK)
        return rc;
    for (size_t i = 0; i < nkey; i++)
        if (key[i].type == CV_NULL || (new_key && new_key[i].type == CV_NULL))
            return failf(err, SQLITE_CONSTRAINT, "tracked primary keys cannot contain NULL");
    if (op == LEDGER_UPDATE) {
        size_t i = 0;
        while (i < ncols && codec_same(old_row + i, new_row + i))
            i++;
        if (i == ncols)
            return SQLITE_OK;
    }
    uint8_t salt[16], commit[32], *payload = NULL, *entry = NULL;
    size_t plen = 0, n = 0;
    if (L->erasable) {
        plen = codec_payload(op, old_row, new_row, ncols, NULL, 0);
        if (plen == 0)
            return failf(err, SQLITE_ERROR, "can't encode a row");
        payload = sqlite3_malloc64(plen);
        if (!payload)
            return SQLITE_NOMEM;
        if (codec_payload(op, old_row, new_row, ncols, payload, plen) != plen) {
            sqlite3_free(payload);
            return failf(err, SQLITE_ERROR, "can't encode a row payload");
        }
        sqlite3_randomness(sizeof salt, salt);
        struct Sha_256 h;
        sha_256_init(&h, commit);
        sha_256_write(&h, salt, sizeof salt);
        sha_256_write(&h, payload, plen);
        sha_256_close(&h);
    }
    int moved = 0;
    for (size_t i = 0; new_key && i < nkey; i++)
        if (!codec_same(&key[i], &new_key[i]))
            moved = 1;
    const codec_value *after = L->erasable && moved ? new_key : NULL;
    n = codec_row_keys(op, tbl, key, nkey, old_row, new_row, ncols, L->erasable ? commit : NULL,
                       after, NULL, 0);
    if (n == 0) {
        sqlite3_free(payload);
        return failf(err, SQLITE_ERROR, "can't encode a row");
    }
    entry = sqlite3_malloc64(n);
    if (!entry) {
        sqlite3_free(payload);
        return SQLITE_NOMEM;
    }
    if (codec_row_keys(op, tbl, key, nkey, old_row, new_row, ncols, L->erasable ? commit : NULL,
                       after, entry, n) != n) {
        sqlite3_free(payload);
        sqlite3_free(entry);
        return failf(err, SQLITE_ERROR, "can't encode a row");
    }

    sqlite3_int64 seq;
    rc = ledger_append(L, entry, n, &seq, err);
    if (rc == SQLITE_OK && L->erasable) {
        sqlite3_int64 ints[3] = {seq, 0, 0};
        const void *blobs[3] = {NULL, salt, payload};
        size_t lens[3] = {0, sizeof salt, plen};
        rc = ledger_write(L,
                          "INSERT INTO main._ledger_vault(seq, salt, payload) VALUES (?1, ?2, ?3)",
                          3, ints, blobs, lens);
    }
    if (rc == SQLITE_OK && L->row_index) {
        rc = index_key(L, tbl, key, nkey, seq);
        if (rc == SQLITE_OK && moved) /* a primary-key change: findable under both keys */
            rc = index_key(L, tbl, new_key, nkey, seq);
    }
    if (rc != SQLITE_OK && !*err)
        failf(err, rc, "%s", sqlite3_errmsg(L->db));
    sqlite3_free(entry);
    sqlite3_free(payload);
    return rc;
}

static void fn_append(sqlite3_context *ctx, int argc, sqlite3_value **argv) {
    ledger *L = sqlite3_user_data(ctx);
    int op = argc >= 3 ? sqlite3_value_int(argv[1]) : 0;
    int nkey = argc >= 3 ? sqlite3_value_int(argv[2]) : 0;
    int images = op == LEDGER_UPDATE ? 2 : 1;
    if (nkey < 1 || nkey > (argc - 3) / images)
        nkey = 0;
    int keys = images * nkey, rest = argc - 3 - keys;
    if (op < 1 || op > 3 || nkey < 1 || rest < 0 || (op == 2 && rest % 2)) {
        ledger_result_error(ctx, SQLITE_MISUSE,
                            sqlite3_mprintf("ledger: bad _ledger_append() call; it is "
                                            "called only by tracking triggers"));
        return;
    }
    size_t ncols = (size_t)(op == 2 ? rest / 2 : rest);
    codec_value *v = sqlite3_malloc64(sizeof *v * (size_t)(argc - 3 + 1));
    if (!v) {
        sqlite3_result_error_nomem(ctx);
        return;
    }
    for (int k = 3; k < argc; k++)
        ledger_value(argv[k], &v[k - 3]);
    const codec_value *cols = v + keys;
    char *err = NULL;
    int rc = log_row(L, sqlite3_value_int64(argv[0]), op, v, op == 2 ? v + nkey : NULL,
                     (size_t)nkey, op == 1 ? NULL : cols,
                     op == 1   ? cols
                     : op == 2 ? cols + ncols
                               : NULL,
                     ncols, &err);
    sqlite3_free(v);
    if (rc != SQLITE_OK)
        ledger_result_error(ctx, rc, err);
}

/* ---- Table description ---- */

typedef ledger_table table;

void table_free(table *t) {
    for (int i = 0; t->cols && i < t->ncols; i++)
        sqlite3_free(t->cols[i]);
    sqlite3_free((void *)t->cols);
    sqlite3_free(t->key);
    sqlite3_free(t->name);
    sqlite3_free(t->sql);
}

int table_describe(sqlite3 *db, const char *arg, table *t, char **err) {
    memset(t, 0, sizeof *t);
    sqlite3_stmt *st;
    int rc = sqlite3_prepare_v2(db,
                                "SELECT name, sql FROM main.sqlite_schema WHERE type = 'table' "
                                "AND name = ?1 COLLATE NOCASE",
                                -1, &st, NULL);
    if (rc != SQLITE_OK)
        return failf(err, rc, "%s", sqlite3_errmsg(db));
    sqlite3_bind_text(st, 1, arg, -1, SQLITE_STATIC);
    if (sqlite3_step(st) == SQLITE_ROW) {
        t->name = sqlite3_mprintf("%s", sqlite3_column_text(st, 0));
        t->sql = sqlite3_mprintf("%s", sqlite3_column_text(st, 1));
    }
    sqlite3_finalize(st);
    if (!t->name)
        return failf(err, SQLITE_ERROR, "no such table: main.%s", arg);
    if (!sqlite3_strnicmp(t->name, "_ledger", 7) || !sqlite3_strnicmp(t->name, "sqlite_", 7))
        return failf(err, SQLITE_ERROR, "%s is an internal table and can't be tracked", t->name);
    if (!sqlite3_strnicmp(t->sql, "CREATE VIRTUAL", 14))
        return failf(err, SQLITE_ERROR, "%s is a virtual table and can't be tracked", t->name);

    /* hidden: 0 = ordinary column; 2 and 3 = generated (not logged). */
    rc = sqlite3_prepare_v2(db,
                            "SELECT name, pk FROM pragma_table_xinfo(?1, 'main') "
                            "WHERE hidden = 0 ORDER BY cid",
                            -1, &st, NULL);
    if (rc != SQLITE_OK)
        return failf(err, rc, "%s", sqlite3_errmsg(db));
    sqlite3_bind_text(st, 1, t->name, -1, SQLITE_STATIC);
    int cap = 0, *pk = NULL;
    while ((rc = sqlite3_step(st)) == SQLITE_ROW) {
        if (t->ncols == cap) {
            cap = cap ? 2 * cap : 16;
            char **c = sqlite3_realloc64((void *)t->cols, sizeof *c * (size_t)cap);
            int *p = c ? sqlite3_realloc64(pk, sizeof *p * (size_t)cap) : NULL;
            if (c)
                t->cols = c;
            if (p)
                pk = p;
            if (!c || !p) {
                rc = SQLITE_NOMEM;
                break;
            }
        }
        pk[t->ncols] = sqlite3_column_int(st, 1);
        t->cols[t->ncols++] = sqlite3_mprintf("%s", sqlite3_column_text(st, 0));
        t->nkey += pk[t->ncols - 1] > 0;
    }
    sqlite3_finalize(st);
    if (rc == SQLITE_DONE && t->nkey)
        t->key = sqlite3_malloc64(sizeof *t->key * (size_t)t->nkey);
    for (int i = 0; t->key && i < t->ncols; i++) /* order the key by PRIMARY KEY position */
        if (pk[i] > 0 && pk[i] <= t->nkey)
            t->key[pk[i] - 1] = i;
    sqlite3_free(pk);
    if (rc != SQLITE_DONE)
        return failf(err, rc == SQLITE_ROW ? SQLITE_NOMEM : rc, "%s", sqlite3_errmsg(db));
    if (!t->nkey)
        return failf(err, SQLITE_ERROR,
                     "%s has no PRIMARY KEY; tracked tables need one so rows have a stable "
                     "identity",
                     t->name);
    return t->key ? SQLITE_OK : SQLITE_NOMEM;
}

/* Appends `prefix."col", ...` for the key columns (key) or all columns. */
static void list(sqlite3_str *s, const table *t, const char *prefix, int key) {
    int n = key ? t->nkey : t->ncols;
    for (int i = 0; i < n; i++)
        sqlite3_str_appendf(s, ", %s\"%w\"", prefix, t->cols[key ? t->key[i] : i]);
}

static const char *const trigger_suffix[] = {"insert", "update", "delete"};
static const char *const trigger_event[] = {"INSERT", "UPDATE", "DELETE"};

static char *trigger_sql(const table *t, sqlite3_int64 tbl, int event, int qualified) {
    sqlite3_str *s = sqlite3_str_new(NULL);
    sqlite3_str_appendf(s,
                        "CREATE TRIGGER %s\"_ledger_%lld_%s\" AFTER %s ON \"%w\" "
                        "BEGIN SELECT _ledger_append(%lld, %d, %d",
                        qualified ? "main." : "", tbl, trigger_suffix[event], trigger_event[event],
                        t->name, tbl, event + 1, t->nkey);
    if (event != 0)
        list(s, t, "OLD.", 1);
    if (event != 2)
        list(s, t, "NEW.", 1);
    if (event != 0)
        list(s, t, "OLD.", 0);
    if (event != 2)
        list(s, t, "NEW.", 0);
    sqlite3_str_appendall(s, "); END");
    return sqlite3_str_finish(s);
}

static int verify_triggers(sqlite3 *db, const table *t, sqlite3_int64 tbl, int *match) {
    *match = 0;
    sqlite3_stmt *st = NULL;
    int rc = sqlite3_prepare_v2(db,
                                "SELECT tbl_name, sql FROM main.sqlite_schema "
                                "WHERE type='trigger' AND name=?1",
                                -1, &st, NULL);
    for (int i = 0; rc == SQLITE_OK && i < 3; i++) {
        char *name = sqlite3_mprintf("_ledger_%lld_%s", tbl, trigger_suffix[i]);
        char *sql = trigger_sql(t, tbl, i, 0);
        rc = name && sql ? sqlite3_bind_text(st, 1, name, -1, SQLITE_TRANSIENT) : SQLITE_NOMEM;
        int step = rc == SQLITE_OK ? sqlite3_step(st) : rc;
        const char *target = step == SQLITE_ROW ? (const char *)sqlite3_column_text(st, 0) : NULL;
        const char *actual = step == SQLITE_ROW ? (const char *)sqlite3_column_text(st, 1) : NULL;
        int ok = target && actual && !strcmp(target, t->name) && !strcmp(actual, sql);
        sqlite3_free(name);
        sqlite3_free(sql);
        if (step != SQLITE_ROW && step != SQLITE_DONE)
            rc = step;
        if (!ok || rc != SQLITE_OK) {
            sqlite3_finalize(st);
            return rc;
        }
        rc = sqlite3_reset(st);
    }
    sqlite3_finalize(st);
    *match = rc == SQLITE_OK;
    return rc;
}

int track_verify(ledger *L, const char *name, sqlite3_int64 tbl, int *match, char **err) {
    table t;
    int rc = table_describe(L->db, name, &t, err);
    *match = 0;
    if (rc == SQLITE_OK)
        rc = verify_triggers(L->db, &t, tbl, match);
    table_free(&t);
    return rc;
}

/* Logs an INSERT for every row already in the table, so the log describes all of it. */
static int snapshot(ledger *L, const table *t, sqlite3_int64 tbl, char **err) {
    sqlite3_str *s = sqlite3_str_new(NULL);
    sqlite3_str_appendf(s, "SELECT NULL");
    list(s, t, "", 1);
    list(s, t, "", 0);
    sqlite3_str_appendf(s, " FROM main.\"%w\"", t->name);
    char *sql = sqlite3_str_finish(s);
    sqlite3_stmt *st = NULL;
    int rc = sql ? sqlite3_prepare_v2(L->db, sql, -1, &st, NULL) : SQLITE_NOMEM;
    sqlite3_free(sql);
    codec_value *v =
        rc == SQLITE_OK ? sqlite3_malloc64(sizeof *v * (size_t)(t->nkey + t->ncols)) : NULL;
    if (rc == SQLITE_OK && !v)
        rc = SQLITE_NOMEM;
    while (rc == SQLITE_OK) {
        int step = sqlite3_step(st);
        if (step != SQLITE_ROW) {
            rc = step == SQLITE_DONE ? SQLITE_OK : step;
            break;
        }
        for (int i = 0; i < t->nkey + t->ncols; i++)
            ledger_value(sqlite3_column_value(st, i + 1), &v[i]);
        rc = log_row(L, tbl, 1, v, NULL, (size_t)t->nkey, NULL, v + t->nkey, (size_t)t->ncols, err);
    }
    sqlite3_free(v);
    sqlite3_finalize(st);
    if (rc != SQLITE_OK && !*err)
        failf(err, rc, "%s", sqlite3_errmsg(L->db));
    return rc;
}

static sqlite3_int64 one_int(sqlite3 *db, const char *sql, const char *arg) {
    sqlite3_stmt *st;
    sqlite3_int64 v = -1;
    if (sqlite3_prepare_v2(db, sql, -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_text(st, 1, arg, -1, SQLITE_STATIC);
        if (sqlite3_step(st) == SQLITE_ROW && sqlite3_column_type(st, 0) != SQLITE_NULL)
            v = sqlite3_column_int64(st, 0);
        sqlite3_finalize(st);
    }
    return v;
}

static int append_bytes(ledger *L, size_t (*enc)(uint8_t *, size_t, const void *), const void *arg,
                        char **err) {
    size_t n = enc(NULL, 0, arg);
    uint8_t *b = n ? sqlite3_malloc64(n) : NULL;
    if (!b)
        return n ? SQLITE_NOMEM : failf(err, SQLITE_ERROR, "can't encode an entry");
    enc(b, n, arg);
    int rc = ledger_append(L, b, n, NULL, err);
    sqlite3_free(b);
    return rc;
}

typedef struct {
    sqlite3_int64 tbl;
    const table *t;
} track_arg;

static size_t enc_track(uint8_t *b, size_t cap, const void *p) {
    const track_arg *a = p;
    return codec_track(a->tbl, a->t->name, a->t->sql, b, cap);
}

static size_t enc_untrack(uint8_t *b, size_t cap, const void *p) {
    return codec_untrack(*(const sqlite3_int64 *)p, b, cap);
}

static int drop_triggers(ledger *L, sqlite3_int64 tbl, char **err) {
    char *sql = sqlite3_mprintf("DROP TRIGGER IF EXISTS main.\"_ledger_%lld_insert\";"
                                "DROP TRIGGER IF EXISTS main.\"_ledger_%lld_update\";"
                                "DROP TRIGGER IF EXISTS main.\"_ledger_%lld_delete\";",
                                tbl, tbl, tbl);
    int rc = sql ? sqlite3_exec(L->db, sql, NULL, NULL, err) : SQLITE_NOMEM;
    sqlite3_free(sql);
    return rc;
}

/* Describes the table and checks it fits in one trigger call. */
static int describe_tracked(ledger *L, const char *name, table *t, char **err) {
    int rc = table_describe(L->db, name, t, err);
    int limit = sqlite3_limit(L->db, SQLITE_LIMIT_FUNCTION_ARG, -1);
    /* ponytail: one trigger call per change caps the width; split the call if needed. */
    if (rc == SQLITE_OK && 3 + 2 * t->nkey + 2 * t->ncols > limit)
        rc = failf(err, SQLITE_TOOBIG,
                   "%s has too many columns to track (%d; this SQLite allows up to %d)", t->name,
                   t->ncols, (limit - 3) / 2 - t->nkey);
    return rc;
}

/* Records the columns the triggers log from the next entry on, if they changed. */
static int record_columns(ledger *L, const table *t, sqlite3_int64 tbl, char **err) {
    codec_value *v = sqlite3_malloc64(sizeof *v * (size_t)(t->ncols + t->nkey));
    if (!v)
        return SQLITE_NOMEM;
    for (int i = 0; i < t->ncols; i++)
        v[i] = (codec_value){
            .type = CV_TEXT, .p = (const uint8_t *)t->cols[i], .n = strlen(t->cols[i])};
    for (int k = 0; k < t->nkey; k++)
        v[t->ncols + k] = (codec_value){.type = CV_INT, .i = t->key[k]};
    size_t cn = codec_key(v, (size_t)t->ncols, NULL, 0);
    size_t kn = codec_key(v + t->ncols, (size_t)t->nkey, NULL, 0);
    uint8_t *cb = sqlite3_malloc64(cn + 1), *kb = sqlite3_malloc64(kn + 1);
    sqlite3_int64 seq = 0;
    int rc = cb && kb ? ledger_leaves(L, &seq, err) : SQLITE_NOMEM;
    if (rc == SQLITE_OK) {
        codec_key(v, (size_t)t->ncols, cb, cn);
        codec_key(v + t->ncols, (size_t)t->nkey, kb, kn);
        sqlite3_int64 ints[4] = {tbl, seq, 0, 0};
        const void *blobs[4] = {NULL, NULL, cb, kb};
        size_t lens[4] = {0, 0, cn, kn};
        rc = ledger_write(
            L,
            "INSERT INTO main._ledger_columns(tbl, seq, cols, keys) SELECT ?1, ?2, ?3, ?4 "
            "WHERE NOT EXISTS (SELECT 1 FROM (SELECT cols, keys FROM main._ledger_columns "
            "WHERE tbl = ?1 ORDER BY seq DESC LIMIT 1) WHERE cols = ?3 AND keys = ?4)",
            4, ints, blobs, lens);
    }
    sqlite3_free(v);
    sqlite3_free(cb);
    sqlite3_free(kb);
    return rc;
}

/* (Re)makes the table's triggers, and records the table SQL and columns they were made for. */
static int make_triggers(ledger *L, const table *t, sqlite3_int64 tbl, char **err) {
    int rc = drop_triggers(L, tbl, err);
    if (rc == SQLITE_OK)
        rc = record_columns(L, t, tbl, err);
    for (int i = 0; rc == SQLITE_OK && i < 3; i++) {
        char *ddl = trigger_sql(t, tbl, i, 1);
        rc = ddl ? sqlite3_exec(L->db, ddl, NULL, NULL, err) : SQLITE_NOMEM;
        sqlite3_free(ddl);
    }
    char *sql =
        sqlite3_mprintf("UPDATE main._ledger_tables SET sql = (SELECT sql FROM main.sqlite_schema "
                        "WHERE type = 'table' AND name = %Q) WHERE tbl = %lld",
                        t->name, tbl);
    if (rc == SQLITE_OK)
        rc = sql ? ledger_write(L, sql, 0, NULL, NULL, NULL) : SQLITE_NOMEM;
    sqlite3_free(sql);
    return rc;
}

int track_stale(ledger *L, int fix, char **err) {
    sqlite3_stmt *st = NULL;
    int rc = sqlite3_prepare_v2(
        L->db,
        "SELECT tbl, name, sql IS (SELECT sql FROM main.sqlite_schema "
        "WHERE type='table' AND name=lt.name) FROM main._ledger_tables lt WHERE active = 1",
        -1, &st, NULL);
    while (rc == SQLITE_OK) {
        int step = sqlite3_step(st);
        if (step != SQLITE_ROW) {
            rc = step == SQLITE_DONE ? SQLITE_OK : step;
            break;
        }
        sqlite3_int64 tbl = sqlite3_column_int64(st, 0);
        const char *name = (const char *)sqlite3_column_text(st, 1);
        table t;
        rc = describe_tracked(L, name, &t, err);
        int match = 0;
        if (rc == SQLITE_OK && sqlite3_column_int(st, 2))
            rc = verify_triggers(L->db, &t, tbl, &match);
        if (rc == SQLITE_OK && !match) {
            if (fix)
                rc = make_triggers(L, &t, tbl, err);
            else
                rc =
                    failf(err, SQLITE_ERROR,
                          "%s was changed without ledger_exec(), so changes to it can't be logged; "
                          "run SELECT ledger_exec('') to resume",
                          name);
        }
        table_free(&t);
    }
    sqlite3_finalize(st);
    if (rc != SQLITE_OK && !*err)
        failf(err, rc, "%s", sqlite3_errmsg(L->db));
    return rc;
}

int track_triggers(ledger *L, int create, char **err) {
    sqlite3_stmt *st;
    int rc = sqlite3_prepare_v2(L->db, "SELECT tbl, name FROM main._ledger_tables WHERE active = 1", -1,
                                &st, NULL);
    while (rc == SQLITE_OK && sqlite3_step(st) == SQLITE_ROW) {
        sqlite3_int64 tbl = sqlite3_column_int64(st, 0);
        if (!create) {
            rc = drop_triggers(L, tbl, err);
            continue;
        }
        table t;
        rc = describe_tracked(L, (const char *)sqlite3_column_text(st, 1), &t, err);
        if (rc == SQLITE_OK)
            rc = make_triggers(L, &t, tbl, err);
        table_free(&t);
    }
    sqlite3_finalize(st);
    if (rc != SQLITE_OK && !*err)
        failf(err, rc, "%s", sqlite3_errmsg(L->db));
    return rc;
}

static int track(ledger *L, const char *arg, char **err) {
    char *e = NULL;
    int rc = ledger_config(L, &e);
    sqlite3_free(e);
    if (rc != SQLITE_OK) {
        rc = ledger_init_db(L, "{}", err);
        if (rc != SQLITE_OK)
            return rc;
    }
    rc = schema_sync(L, NULL, 1, err); /* first log DDL made without ledger_exec */
    if (rc != SQLITE_OK)
        return rc;

    table t;
    rc = describe_tracked(L, arg, &t, err);
    /* A name stays with the table that first had it. The same table, tracked again (it is
     * untracked and still has the name), keeps its tbl. */
    sqlite3_int64 tbl = -1, state = -2;
    if (rc == SQLITE_OK) {
        tbl = one_int(L->db, "SELECT tbl FROM main._ledger_names WHERE name = ?1", t.name);
        state = one_int(L->db,
                        "SELECT t.active FROM main._ledger_tables t, main._ledger_names n "
                        "WHERE n.name = ?1 AND t.tbl = n.tbl AND t.name = ?1 COLLATE NOCASE",
                        t.name);
    }
    if (rc == SQLITE_OK && state == 1)
        rc = failf(err, SQLITE_ERROR, "%s is already tracked", t.name);
    else if (rc == SQLITE_OK && tbl >= 0 && state != 0)
        rc = failf(err, SQLITE_ERROR,
                   "%s was the name of another tracked table, since dropped or renamed; a name "
                   "stays with its table",
                   t.name);
    if (rc != SQLITE_OK) {
        table_free(&t);
        return rc;
    }

    char *reg;
    if (tbl >= 0) {
        reg = sqlite3_mprintf("UPDATE main._ledger_tables SET active = 1 WHERE tbl = %lld", tbl);
    } else {
        tbl = one_int(L->db, "SELECT coalesce(max(tbl), 0) + 1 FROM main._ledger_tables", "");
        reg = sqlite3_mprintf(
            "INSERT INTO main._ledger_tables(tbl, name, active) VALUES (%lld, %Q, 1);"
            "INSERT INTO main._ledger_names(name, tbl) VALUES (%Q, %lld)",
            tbl, t.name, t.name, tbl);
    }
    L->writing++;
    rc = reg ? sqlite3_exec(L->db, reg, NULL, NULL, NULL) : SQLITE_NOMEM;
    L->writing--;
    sqlite3_free(reg);
    track_arg ta = {tbl, &t};
    if (rc == SQLITE_OK)
        rc = append_bytes(L, enc_track, &ta, err);
    if (rc == SQLITE_OK)
        rc = snapshot(L, &t, tbl, err);
    if (rc == SQLITE_OK)
        rc = make_triggers(L, &t, tbl, err);
    if (rc == SQLITE_OK)
        rc = schema_save_version(L);
    if (rc != SQLITE_OK && !*err)
        failf(err, rc, "%s", sqlite3_errmsg(L->db));
    table_free(&t);
    return rc;
}

static int untrack(ledger *L, const char *arg, char **err) {
    sqlite3_int64 tbl = one_int(
        L->db, "SELECT tbl FROM main._ledger_tables WHERE name = ?1 COLLATE NOCASE AND active = 1",
        arg);
    if (tbl < 0)
        return failf(err, SQLITE_ERROR, "%s is not tracked", arg);
    int rc = schema_sync(L, NULL, 1, err);
    if (rc == SQLITE_OK)
        rc = drop_triggers(L, tbl, err);
    char *sql = sqlite3_mprintf("UPDATE main._ledger_tables SET active = 0 WHERE tbl = %lld", tbl);
    if (rc == SQLITE_OK)
        rc = sql ? ledger_write(L, sql, 0, NULL, NULL, NULL) : SQLITE_NOMEM;
    sqlite3_free(sql);
    if (rc == SQLITE_OK)
        rc = append_bytes(L, enc_untrack, &tbl, err);
    if (rc == SQLITE_OK)
        rc = schema_save_version(L);
    if (rc != SQLITE_OK && !*err)
        failf(err, rc, "%s", sqlite3_errmsg(L->db));
    return rc;
}

/* Runs ledger_track / ledger_untrack in a savepoint, so a failure leaves nothing. */
static void run(sqlite3_context *ctx, sqlite3_value **argv,
                int (*fn)(ledger *, const char *, char **)) {
    ledger *L = sqlite3_user_data(ctx);
    const char *name = (const char *)sqlite3_value_text(argv[0]);
    char *err = NULL;
    if (!name) {
        ledger_result_error(ctx, SQLITE_MISUSE, sqlite3_mprintf("ledger: table name is NULL"));
        return;
    }
    if (L->ddl) {
        ledger_result_error(ctx, SQLITE_MISUSE,
                            sqlite3_mprintf("ledger: can't run inside ledger_exec"));
        return;
    }
    L->ddl = LEDGER_DDL_INTERNAL;
    int inited = L->inited, cfg_loaded = L->cfg_loaded;
    int rc = sqlite3_exec(L->db, "SAVEPOINT ledger_track", NULL, NULL, &err);
    if (rc == SQLITE_OK) {
        rc = fn(L, name, &err);
        if (rc == SQLITE_OK)
            rc = sqlite3_exec(L->db, "RELEASE ledger_track", NULL, NULL, &err);
        if (rc != SQLITE_OK) { /* a ledger made by this call is rolled back too */
            L->inited = inited;
            L->cfg_loaded = cfg_loaded;
            sqlite3_exec(L->db, "ROLLBACK TO ledger_track; RELEASE ledger_track", NULL, NULL, NULL);
        }
    }
    L->ddl = 0;
    if (rc != SQLITE_OK)
        ledger_result_error(ctx, rc, err);
    else
        sqlite3_result_int(ctx, 1);
}

static void fn_track(sqlite3_context *ctx, int argc, sqlite3_value **argv) {
    (void)argc;
    run(ctx, argv, track);
}

static void fn_untrack(sqlite3_context *ctx, int argc, sqlite3_value **argv) {
    (void)argc;
    run(ctx, argv, untrack);
}

int track_register(sqlite3 *db, ledger *L) {
    int rc = sqlite3_create_function(db, "ledger_track", 1, SQLITE_UTF8 | SQLITE_DIRECTONLY, L,
                                     fn_track, NULL, NULL);
    if (rc == SQLITE_OK)
        rc = sqlite3_create_function(db, "ledger_untrack", 1, SQLITE_UTF8 | SQLITE_DIRECTONLY, L,
                                     fn_untrack, NULL, NULL);
    /* Not SQLITE_INNOCUOUS: it writes. With trusted_schema=OFF, writes to tracked tables
     * fail rather than go unlogged. */
    if (rc == SQLITE_OK)
        rc = sqlite3_create_function(db, "_ledger_append", -1, SQLITE_UTF8, L, fn_append, NULL,
                                     NULL);
    return rc;
}
