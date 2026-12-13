/*
 * The change feed and row history, as table-valued functions (DESIGN.md, "Query functions"):
 *
 *   SELECT * FROM ledger_changes([since_seq])  -- every entry after since_seq, except TXN
 *   SELECT * FROM ledger_history(tbl, key)     -- every change to one row
 *
 * Columns: seq, txn (seq of the transaction's TXN), ts (its timestamp, ms), op, tbl (the
 * table's current name), key, old, new. key, old and new are JSON text:
 *   key           [v, ...] (primary-key values)
 *   insert        old NULL, new {"col": v, ...} (the row)
 *   update        old and new {"col": v, ...} (changed columns only)
 *   delete        old {"col": v, ...}, new NULL
 *   other entries old NULL, new [field, ...] (the entry's fields after its type)
 * Values as ledger_entry_json writes them (FORMAT.md, "JSON inspection"); erased row data as
 * {"$erased": true}. Column names are those the table had when the change was logged
 * (_ledger_columns).
 */
#include <stdint.h>
#include <string.h>

#include "codec.h"
#include "ledger_int.h"
SQLITE_EXTENSION_INIT3

/* ---- JSON ---- */

static void json_array(sqlite3_str *s, const codec_value *v, int n) {
    sqlite3_str_appendchar(s, 1, '[');
    for (int k = 0; k < n; k++) {
        if (k)
            sqlite3_str_appendchar(s, 1, ',');
        ledger_json_value(s, &v[k]);
    }
    sqlite3_str_appendchar(s, 1, ']');
}

/* ---- The virtual table ---- */

enum { COL_SEQ, COL_TXN, COL_TS, COL_OP, COL_TBL, COL_KEY, COL_OLD, COL_NEW, COL_ARG };

typedef struct {
    sqlite3_vtab base;
    ledger *L;
    int history;
} qtab;

typedef struct {
    sqlite3_vtab_cursor base;
    ledger_log g;
    int history, indexed, eof;
    sqlite3_stmt *scan, *txn_q, *cols_q, *name_q;
    sqlite3_int64 seq, txn, ts;
    const char *op;
    char *tbl, *key, *old, *new_;
    /* ledger_history: the tables with that name, and the key */
    sqlite3_int64 *tbls;
    int ntbls;
    sqlite3_value **want;
    codec_value *wantv;
    int nwant;
    /* the column names of the version that applies to the current row */
    sqlite3_int64 ver_tbl, ver_seq, name_tbl;
    uint8_t *cbuf, *kbuf;
    size_t cbcap, kbcap, ccap, kcap;
    codec_item *cit, *kit;
    int ncols, nkey;
    char *name;
} qcur;

typedef struct {
    ledger *L;
    int history;
} qmod;

static int q_connect(sqlite3 *db, void *aux, int argc, const char *const *argv, sqlite3_vtab **out,
                     char **err) {
    (void)argc;
    (void)argv;
    (void)err;
    const qmod *m = aux;
    int rc = sqlite3_declare_vtab(db, m->history ? "CREATE TABLE x(seq, txn, ts, op, tbl, key, "
                                                   "old, new, tbl_name HIDDEN, row_key HIDDEN)"
                                                 : "CREATE TABLE x(seq, txn, ts, op, tbl, key, "
                                                   "old, new, since HIDDEN)");
    qtab *t = rc == SQLITE_OK ? sqlite3_malloc(sizeof *t) : NULL;
    if (!t)
        return rc == SQLITE_OK ? SQLITE_NOMEM : rc;
    memset(t, 0, sizeof *t);
    t->L = m->L;
    t->history = m->history;
    *out = &t->base;
    return SQLITE_OK;
}

static int q_disconnect(sqlite3_vtab *vt) {
    sqlite3_free(vt);
    return SQLITE_OK;
}

/* The arguments are the hidden columns; ledger_history needs both. */
static int q_best(sqlite3_vtab *vt, sqlite3_index_info *ix) {
    const qtab *t = (const qtab *)vt;
    int nargs = t->history ? 2 : 1;
    unsigned seen = 0;
    for (int i = 0; i < ix->nConstraint; i++) {
        const struct sqlite3_index_constraint *c = &ix->aConstraint[i];
        int a = c->iColumn - COL_ARG;
        if (a < 0 || a >= nargs || c->op != SQLITE_INDEX_CONSTRAINT_EQ)
            continue;
        if (!c->usable)
            return SQLITE_CONSTRAINT;
        ix->aConstraintUsage[i].argvIndex = a + 1;
        ix->aConstraintUsage[i].omit = 1;
        seen |= 1u << (unsigned)a;
    }
    if (t->history && seen != 3u)
        return SQLITE_CONSTRAINT;
    if (!t->history && seen && ix->nConstraint > 1) /* keep argv[0] = since */
        for (int i = 0; i < ix->nConstraint; i++)
            if (ix->aConstraintUsage[i].argvIndex > 1)
                ix->aConstraintUsage[i].argvIndex = 1;
    ix->idxNum = (int)seen;
    ix->estimatedCost = t->history ? 100 : 1e6;
    if (ix->nOrderBy == 1 && ix->aOrderBy[0].iColumn == COL_SEQ && !ix->aOrderBy[0].desc)
        ix->orderByConsumed = 1;
    return SQLITE_OK;
}

static void clear_row(qcur *c) {
    sqlite3_free(c->tbl);
    sqlite3_free(c->key);
    sqlite3_free(c->old);
    sqlite3_free(c->new_);
    c->tbl = c->key = c->old = c->new_ = NULL;
}

static void clear_filter(qcur *c) {
    clear_row(c);
    ledger_log_close(&c->g);
    sqlite3_finalize(c->scan);
    sqlite3_finalize(c->txn_q);
    sqlite3_finalize(c->cols_q);
    sqlite3_finalize(c->name_q);
    c->scan = c->txn_q = c->cols_q = c->name_q = NULL;
    for (int k = 0; k < c->nwant; k++)
        sqlite3_value_free(c->want[k]);
    sqlite3_free((void *)c->want);
    sqlite3_free(c->wantv);
    sqlite3_free(c->tbls);
    c->want = NULL;
    c->wantv = NULL;
    c->tbls = NULL;
    c->nwant = c->ntbls = 0;
    c->ver_tbl = c->name_tbl = -1;
}

static int q_open(sqlite3_vtab *vt, sqlite3_vtab_cursor **out) {
    qcur *c = sqlite3_malloc(sizeof *c);
    if (!c)
        return SQLITE_NOMEM;
    memset(c, 0, sizeof *c);
    c->ver_tbl = c->name_tbl = -1;
    c->history = ((qtab *)vt)->history;
    *out = &c->base;
    return SQLITE_OK;
}

static int q_close(sqlite3_vtab_cursor *cur) {
    qcur *c = (qcur *)cur;
    clear_filter(c);
    sqlite3_free(c->cbuf);
    sqlite3_free(c->kbuf);
    sqlite3_free(c->cit);
    sqlite3_free(c->kit);
    sqlite3_free(c->name);
    sqlite3_free(c);
    return SQLITE_OK;
}

static int fail(qcur *c, int rc, char *msg) {
    sqlite3_free(c->base.pVtab->zErrMsg);
    c->base.pVtab->zErrMsg = msg;
    return rc;
}

/* Copies a CBOR array blob into *buf and decodes it into *it. Returns the item count. */
static size_t items_of(const void *p, int n, uint8_t **buf, size_t *bcap, codec_item **it,
                       size_t *cap) {
    if (n <= 0)
        return 0;
    if ((size_t)n > *bcap) {
        uint8_t *b = sqlite3_realloc64(*buf, (size_t)n);
        if (!b)
            return 0;
        *buf = b;
        *bcap = (size_t)n;
    }
    memcpy(*buf, p, (size_t)n);
    size_t m = codec_items(*buf, (size_t)n, *it, *cap);
    if (m > *cap) {
        codec_item *q = sqlite3_realloc64(*it, sizeof *q * m);
        if (!q)
            return 0;
        *it = q;
        *cap = m;
        m = codec_items(*buf, (size_t)n, *it, *cap);
    }
    return m;
}

/* Loads the column names table tbl's entry seq was logged with: the last version at or
 * before seq, else the first (a TRACK's snapshot rows come just before it). */
static void load_columns(qcur *c, sqlite3_int64 tbl, sqlite3_int64 seq) {
    sqlite3_reset(c->cols_q);
    sqlite3_bind_int64(c->cols_q, 1, tbl);
    sqlite3_bind_int64(c->cols_q, 2, seq);
    if (sqlite3_step(c->cols_q) != SQLITE_ROW) {
        c->ver_tbl = -1;
        c->ncols = c->nkey = -1;
        return;
    }
    sqlite3_int64 ver = sqlite3_column_int64(c->cols_q, 0);
    if (tbl == c->ver_tbl && ver == c->ver_seq)
        return;
    size_t n = items_of(sqlite3_column_blob(c->cols_q, 1), sqlite3_column_bytes(c->cols_q, 1),
                        &c->cbuf, &c->cbcap, &c->cit, &c->ccap);
    size_t m = items_of(sqlite3_column_blob(c->cols_q, 2), sqlite3_column_bytes(c->cols_q, 2),
                        &c->kbuf, &c->kbcap, &c->kit, &c->kcap);
    c->ncols = n && c->cit[0].kind == CI_ARRAY ? (int)c->cit[0].count : -1;
    c->nkey = m && c->kit[0].kind == CI_ARRAY ? (int)c->kit[0].count : -1;
    for (int i = 0; i < c->ncols; i++)
        if ((size_t)i + 1 >= n || c->cit[i + 1].v.type != CV_TEXT)
            c->ncols = -1;
    for (int k = 0; k < c->nkey; k++)
        if ((size_t)k + 1 >= m || c->kit[k + 1].v.type != CV_INT)
            c->nkey = -1;
    c->ver_tbl = tbl;
    c->ver_seq = ver;
}

/* {"col": v, ...} for columns idx[0..m) with values v; column numbers if names are unknown. */
static char *json_row(const qcur *c, const int *idx, const codec_value *v, int m, int full) {
    sqlite3_str *s = sqlite3_str_new(NULL);
    int named = c->ncols >= 0 && (!full || m == c->ncols);
    sqlite3_str_appendchar(s, 1, '{');
    for (int k = 0; k < m; k++) {
        int i = idx ? idx[k] : k;
        if (k)
            sqlite3_str_appendchar(s, 1, ',');
        if (named && i < c->ncols)
            ledger_json_text(s, c->cit[i + 1].v.p, c->cit[i + 1].v.n);
        else
            sqlite3_str_appendf(s, "\"%d\"", i);
        sqlite3_str_appendchar(s, 1, ':');
        ledger_json_value(s, &v[k]);
    }
    sqlite3_str_appendchar(s, 1, '}');
    return sqlite3_str_finish(s);
}

static char *table_name(qcur *c, sqlite3_int64 tbl) {
    if (tbl != c->name_tbl) {
        sqlite3_free(c->name);
        c->name = NULL;
        sqlite3_reset(c->name_q);
        sqlite3_bind_int64(c->name_q, 1, tbl);
        if (sqlite3_step(c->name_q) == SQLITE_ROW)
            c->name = sqlite3_mprintf("%s", sqlite3_column_text(c->name_q, 0));
        c->name_tbl = tbl;
    }
    return c->name ? sqlite3_mprintf("%s", c->name) : NULL;
}

/* For ledger_history: does row change r touch the wanted key (before or after)? */
/* Integer i and text t hold the same number: t is i's decimal form (ISSUES Q3). */
static int int_text(const codec_value *i, const codec_value *t) {
    char buf[24];
    if (i->type != CV_INT || t->type != CV_TEXT)
        return 0;
    sqlite3_snprintf(sizeof buf, buf, "%lld", (sqlite3_int64)i->i);
    return t->n == strlen(buf) && memcmp(t->p, buf, t->n) == 0;
}

/* A stored key value matches the wanted one as given, or cast between integer and text. */
static int key_eq(const codec_value *a, const codec_value *w) {
    return codec_same(a, w) || int_text(a, w) || int_text(w, a);
}

static int matches(const qcur *c, const ledger_row *r, const int *idx, int nidx) {
    int in = 0;
    for (int k = 0; k < c->ntbls; k++)
        in = in || c->tbls[k] == r->tbl;
    if (!in || r->nkey != c->nwant)
        return 0;
    int old = 1, now = 1;
    for (int k = 0; k < r->nkey; k++) {
        old = old && codec_same(&r->key[k], &c->wantv[k]);
        const codec_value *v = r->new_key ? &r->new_key[k] : &r->key[k];
        for (int j = 0; r->op == LEDGER_UPDATE && j < nidx && c->nkey == r->nkey; j++)
            if (idx[j] == c->kit[k + 1].v.i && r->b)
                v = &r->b[j];
        now = now && key_eq(v, &c->wantv[k]);
    }
    return old || now;
}

/* Fills the current row from a row-change entry. Returns 0 to skip it. */
static int row_change(qcur *c, sqlite3_int64 seq, size_t n, int *rc) {
    ledger_row r;
    int why = ledger_parse_row(&c->g, seq, c->g.it, n, &r);
    int erased = 0;
    if (why == LEDGER_ROW_NO_VAULT) {
        *rc = recovery_has_erase(c->g.L, seq, &r, &erased);
        if (*rc != SQLITE_OK) {
            ledger_row_free(&r);
            *rc = fail(c, *rc, sqlite3_mprintf("ledger: could not read ERASE records"));
            return 0;
        }
    }
    if (why != LEDGER_ROW_OK && !erased) {
        ledger_row_free(&r);
        *rc = fail(c, SQLITE_CORRUPT,
                   sqlite3_mprintf("ledger: entry %lld is damaged; run ledger_check()", seq));
        return 0;
    }
    load_columns(c, r.tbl, seq);
    int *idx = sqlite3_malloc64(sizeof *idx * (size_t)(r.na + r.nb + 1)), nidx = 0;
    if (!idx) {
        ledger_row_free(&r);
        *rc = SQLITE_NOMEM;
        return 0;
    }
    if (why == LEDGER_ROW_OK && r.op == LEDGER_UPDATE)
        for (int i = 0, bits = r.mask.kind == CI_BIGNUM ? 8 * (int)r.mask.v.n : 64;
             nidx < r.na && i < bits; i++)
            if (ledger_mask_bit(&r.mask, i))
                idx[nidx++] = i;
    int keep = !c->history || matches(c, &r, idx, nidx) ||
               (c->indexed && erased && r.op == LEDGER_UPDATE && !r.new_key);
    if (keep) {
        static const char *ops[] = {"", "insert", "update", "delete"};
        static const char erased_json[] = "{\"$erased\":true}";
        sqlite3_str *s = sqlite3_str_new(NULL);
        json_array(s, r.key, r.nkey);
        c->key = sqlite3_str_finish(s);
        c->op = ops[r.op];
        c->tbl = table_name(c, r.tbl);
        if (r.op != LEDGER_INSERT)
            c->old = why ? sqlite3_mprintf("%s", erased_json)
                         : json_row(c, r.op == LEDGER_UPDATE ? idx : NULL, r.a, r.na,
                                    r.op == LEDGER_DELETE);
        if (r.op != LEDGER_DELETE)
            c->new_ = why ? sqlite3_mprintf("%s", erased_json)
                          : json_row(c, r.op == LEDGER_UPDATE ? idx : NULL, r.b, r.nb,
                                     r.op == LEDGER_INSERT);
    }
    sqlite3_free(idx);
    ledger_row_free(&r);
    return keep;
}

/* The TXN at or before seq (ledger_history reads rows out of order). */
static void find_txn(qcur *c, sqlite3_int64 seq) {
    c->txn = c->ts = -1;
    sqlite3_reset(c->txn_q);
    sqlite3_bind_int64(c->txn_q, 1, seq);
    if (sqlite3_step(c->txn_q) == SQLITE_ROW) {
        codec_item it[3];
        if (codec_items(sqlite3_column_blob(c->txn_q, 1), (size_t)sqlite3_column_bytes(c->txn_q, 1),
                        it, 3) == 3 &&
            it[2].kind == CI_VALUE && it[2].v.type == CV_INT) {
            c->txn = sqlite3_column_int64(c->txn_q, 0);
            c->ts = it[2].v.i;
        }
    }
    sqlite3_reset(c->txn_q);
}

static int q_next(sqlite3_vtab_cursor *cur) {
    qcur *c = (qcur *)cur;
    int rc = SQLITE_OK;
    clear_row(c);
    for (;;) {
        int step = sqlite3_step(c->scan);
        if (step == SQLITE_DONE) {
            c->eof = 1;
            return SQLITE_OK;
        }
        if (step != SQLITE_ROW)
            return fail(c, step, sqlite3_mprintf("%s", sqlite3_errmsg(c->g.L->db)));
        c->seq = sqlite3_column_int64(c->scan, 0);
        size_t n = ledger_log_decode(&c->g, sqlite3_column_blob(c->scan, 1),
                                     sqlite3_column_bytes(c->scan, 1));
        const codec_item *it = c->g.it;
        if (!n || it[0].kind != CI_ARRAY || it[0].count < 2 || it[1].kind != CI_VALUE ||
            it[1].v.type != CV_INT)
            return fail(
                c, SQLITE_CORRUPT,
                sqlite3_mprintf("ledger: entry %lld is damaged; run ledger_check()", c->seq));
        sqlite3_int64 type = it[1].v.i;
        if (type == LEDGER_TXN) {
            c->txn = c->seq;
            c->ts = n >= 3 && it[2].v.type == CV_INT ? it[2].v.i : -1;
            continue;
        }
        if (type == LEDGER_INIT)
            continue;
        if (c->indexed)
            find_txn(c, c->seq);
        if (type >= LEDGER_INSERT && type <= LEDGER_DELETE) {
            if (row_change(c, c->seq, n, &rc))
                return SQLITE_OK;
            if (rc != SQLITE_OK)
                return rc;
            continue;
        }
        if (c->history)
            continue;
        static const char *ops[] = {"",        "",       "", "",      "schema",    "track",
                                    "untrack", "rewind", "", "erase", "checkpoint"};
        c->op = type >= 4 && type <= LEDGER_CHECKPOINT && *ops[type] ? ops[type] : "unknown";
        if ((type == LEDGER_TRACK || type == LEDGER_UNTRACK || type == LEDGER_ERASE) &&
            it[2].kind == CI_VALUE && it[2].v.type == CV_INT)
            c->tbl = table_name(c, it[2].v.i);
        sqlite3_str *s = sqlite3_str_new(NULL); /* the fields after the type */
        sqlite3_str_appendchar(s, 1, '[');
        size_t j = 2;
        for (size_t k = 1; k < it[0].count; k++) {
            if (k > 1)
                sqlite3_str_appendchar(s, 1, ',');
            j = ledger_json_item(s, it, j, SIZE_MAX);
        }
        sqlite3_str_appendchar(s, 1, ']');
        c->new_ = sqlite3_str_finish(s);
        return SQLITE_OK;
    }
}

static int prep(qcur *c, const char *sql, sqlite3_stmt **st) {
    int rc = sqlite3_prepare_v2(c->g.L->db, sql, -1, st, NULL);
    return rc == SQLITE_OK ? rc : fail(c, rc, sqlite3_mprintf("%s", sqlite3_errmsg(c->g.L->db)));
}

/* ledger_history's arguments: the tables named tbl_name, and the key (the value itself for a
 * one-column key, else a JSON array). */
static int history_args(qcur *c, sqlite3_value *name, sqlite3_value *key) {
    sqlite3_stmt *st;
    int rc =
        prep(c,
             "SELECT tbl, (SELECT keys FROM main._ledger_columns k WHERE k.tbl = t.tbl ORDER BY "
             "seq DESC LIMIT 1) FROM main._ledger_tables t WHERE name = ?1 COLLATE NOCASE "
             "ORDER BY tbl DESC",
             &st);
    int nkey = -1;
    sqlite3_bind_value(st, 1, name);
    while (rc == SQLITE_OK && sqlite3_step(st) == SQLITE_ROW) {
        sqlite3_int64 *p = sqlite3_realloc64(c->tbls, sizeof *p * (size_t)(c->ntbls + 1));
        if (!p) {
            rc = SQLITE_NOMEM;
            break;
        }
        c->tbls = p;
        c->tbls[c->ntbls++] = sqlite3_column_int64(st, 0);
        codec_item it[1];
        if (nkey < 0 && codec_items(sqlite3_column_blob(st, 1), (size_t)sqlite3_column_bytes(st, 1),
                                    it, 1) >= 1)
            nkey = (int)it[0].count; /* from the newest table of that name */
    }
    sqlite3_finalize(st);
    if (rc != SQLITE_OK)
        return rc;
    if (!c->ntbls)
        return fail(c, SQLITE_ERROR,
                    sqlite3_mprintf("ledger: %s is not tracked", sqlite3_value_text(name)));
    if (nkey == 1) {
        c->want = sqlite3_malloc(sizeof *c->want);
        if (!c->want)
            return SQLITE_NOMEM;
        c->want[0] = sqlite3_value_dup(key);
        if (!c->want[0])
            return SQLITE_NOMEM;
        c->nwant = 1;
    } else {
        rc = prep(c, "SELECT value FROM json_each(?1) WHERE json_type(?1) = 'array'", &st);
        sqlite3_bind_value(st, 1, key);
        while (rc == SQLITE_OK && sqlite3_step(st) == SQLITE_ROW) {
            sqlite3_value **p =
                sqlite3_realloc64((void *)c->want, sizeof *p * (size_t)(c->nwant + 1));
            if (!p) {
                rc = SQLITE_NOMEM;
                break;
            }
            c->want = p;
            p[c->nwant] = sqlite3_value_dup(sqlite3_column_value(st, 0));
            if (!p[c->nwant]) {
                rc = SQLITE_NOMEM;
                break;
            }
            c->nwant++;
        }
        sqlite3_finalize(st);
        if (rc == SQLITE_OK && c->nwant != nkey)
            return fail(c, SQLITE_MISMATCH,
                        sqlite3_mprintf("ledger: %s has a %d-column key; give it as a JSON array",
                                        sqlite3_value_text(name), nkey));
    }
    c->wantv = sqlite3_malloc64(sizeof *c->wantv * (size_t)(c->nwant + 1));
    if (!c->wantv)
        return SQLITE_NOMEM;
    for (int k = 0; k < c->nwant; k++)
        ledger_value(c->want[k], &c->wantv[k]);
    return rc;
}

static int q_filter(sqlite3_vtab_cursor *cur, int idxNum, const char *idxStr, int argc,
                    sqlite3_value **argv) {
    (void)idxStr;
    qcur *c = (qcur *)cur;
    ledger *L = ((qtab *)cur->pVtab)->L;
    clear_filter(c);
    c->eof = 0;
    c->txn = c->ts = -1;
    char *err = NULL;
    int rc = ledger_config(L, &err);
    if (rc != SQLITE_OK)
        return fail(c, rc, err);
    rc = ledger_log_open(&c->g, L, L->erasable);
    if (rc != SQLITE_OK)
        return fail(c, rc, sqlite3_mprintf("ledger: %s", sqlite3_errmsg(L->db)));
    if (rc == SQLITE_OK)
        rc = prep(c,
                  "SELECT seq, entry FROM main._ledger WHERE seq <= ?1 AND substr(entry, 1, 2) = "
                  "x'8208' ORDER BY seq DESC LIMIT 1",
                  &c->txn_q);
    if (rc == SQLITE_OK)
        rc = prep(c,
                  "SELECT seq, cols, keys FROM main._ledger_columns WHERE tbl = ?1 "
                  "ORDER BY seq <= ?2 DESC, abs(seq - ?2) LIMIT 1",
                  &c->cols_q);
    if (rc == SQLITE_OK)
        rc = prep(c, "SELECT name FROM main._ledger_tables WHERE tbl = ?1", &c->name_q);
    if (rc != SQLITE_OK)
        return rc;
    if (c->history) {
        if (argc < 2)
            return fail(c, SQLITE_MISUSE, sqlite3_mprintf("ledger: ledger_history(tbl, key)"));
        rc = history_args(c, argv[0], argv[1]);
        size_t kn = rc == SQLITE_OK ? codec_key(c->wantv, (size_t)c->nwant, NULL, 0) : 0;
        uint8_t *kb = kn ? sqlite3_malloc64(kn) : NULL;
        /* The row index holds keys as stored: a key that might be stored as the other type
         * (an integer, or text) is found by reading the log. ponytail: look up both forms. */
        int either = 0;
        for (int k = 0; rc == SQLITE_OK && k < c->nwant; k++)
            either = either || c->wantv[k].type == CV_INT || c->wantv[k].type == CV_TEXT;
        c->indexed = L->row_index && !either;
        if (rc == SQLITE_OK && c->indexed) {
            rc =
                kb ? prep(
                         c,
                         "SELECT l.seq, l.entry FROM main._ledger_rowidx x JOIN main._ledger l "
                         "USING "
                         "(seq) WHERE x.key = ?1 AND x.tbl IN (SELECT tbl FROM main._ledger_tables "
                         "WHERE name = ?2 COLLATE NOCASE) ORDER BY l.seq",
                         &c->scan)
                   : SQLITE_NOMEM;
            if (rc == SQLITE_OK) {
                codec_key(c->wantv, (size_t)c->nwant, kb, kn);
                sqlite3_bind_blob64(c->scan, 1, kb, kn, SQLITE_TRANSIENT);
                sqlite3_bind_value(c->scan, 2, argv[0]);
            }
        } else if (rc == SQLITE_OK) {
            /* ponytail: no row index means reading the whole log */
            rc = prep(c, "SELECT seq, entry FROM main._ledger ORDER BY seq", &c->scan);
        }
        sqlite3_free(kb);
    } else {
        sqlite3_int64 since = -1;
        if ((unsigned)idxNum & 1u) {
            if (sqlite3_value_type(argv[0]) != SQLITE_INTEGER)
                return fail(c, SQLITE_MISMATCH,
                            sqlite3_mprintf("ledger: since_seq must be an integer"));
            since = sqlite3_value_int64(argv[0]);
        }
        find_txn(c, since); /* the transaction already under way at since_seq */
        rc = prep(c, "SELECT seq, entry FROM main._ledger WHERE seq > ?1 ORDER BY seq", &c->scan);
        if (rc == SQLITE_OK)
            sqlite3_bind_int64(c->scan, 1, since);
    }
    return rc == SQLITE_OK ? q_next(cur) : rc;
}

static int q_eof(sqlite3_vtab_cursor *cur) { return ((qcur *)cur)->eof; }

static void text_or_null(sqlite3_context *ctx, const char *s) {
    if (s)
        sqlite3_result_text(ctx, s, -1, SQLITE_TRANSIENT);
    else
        sqlite3_result_null(ctx);
}

static int q_column(sqlite3_vtab_cursor *cur, sqlite3_context *ctx, int col) {
    const qcur *c = (const qcur *)cur;
    switch (col) {
    case COL_SEQ:
        sqlite3_result_int64(ctx, c->seq);
        break;
    case COL_TXN:
    case COL_TS:
        if (c->txn >= 0)
            sqlite3_result_int64(ctx, col == COL_TXN ? c->txn : c->ts);
        break;
    case COL_OP:
        text_or_null(ctx, c->op);
        break;
    case COL_TBL:
        text_or_null(ctx, c->tbl);
        break;
    case COL_KEY:
        text_or_null(ctx, c->key);
        break;
    case COL_OLD:
        text_or_null(ctx, c->old);
        break;
    case COL_NEW:
        text_or_null(ctx, c->new_);
        break;
    default:
        break;
    }
    return SQLITE_OK;
}

static int q_rowid(sqlite3_vtab_cursor *cur, sqlite3_int64 *rowid) {
    *rowid = ((qcur *)cur)->seq;
    return SQLITE_OK;
}

static const sqlite3_module query_module = {
    .iVersion = 0,
    .xConnect = q_connect,
    .xBestIndex = q_best,
    .xDisconnect = q_disconnect,
    .xOpen = q_open,
    .xClose = q_close,
    .xFilter = q_filter,
    .xNext = q_next,
    .xEof = q_eof,
    .xColumn = q_column,
    .xRowid = q_rowid,
};

int query_register(sqlite3 *db, ledger *L) {
    int rc = SQLITE_OK;
    for (int h = 0; rc == SQLITE_OK && h < 2; h++) {
        qmod *m = sqlite3_malloc(sizeof *m);
        if (!m)
            return SQLITE_NOMEM;
        m->L = L;
        m->history = h;
        rc = sqlite3_create_module_v2(db, h ? "ledger_history" : "ledger_changes", &query_module, m,
                                      sqlite3_free);
    }
    return rc;
}
