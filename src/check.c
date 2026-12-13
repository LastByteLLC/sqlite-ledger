/*
 * ledger_check() and ledger_rewind(), which both read row changes back out of the log.
 *
 * ledger_check(): the integrity check (DESIGN.md, "Integrity check"). Returns a JSON array of
 * problems, [] when everything checks out:
 *   [{"check": "tree" | "entry" | "config" | "vault" | "schema" | "table",
 *     "seq": <entry or null>, "detail": "..."}, ...]
 *
 * It reads the main database inside the caller's statement (one consistent snapshot) and works
 * in a private in-memory database ("scratch"): its main schema holds the replay of one tracked
 * table at a time, its "chk" schema the problems and the tracked tables as the log describes
 * them.
 */
#include <stdarg.h>
#include <string.h>

#include "codec.h"
#include "ledger_int.h"
#include "mmr.h"
#include "sha-256.h"
SQLITE_EXTENSION_INIT3

#define MAX_PROBLEMS 1000 /* a badly damaged ledger is reported in part */

typedef struct {
    ledger *L;
    sqlite3 *s; /* scratch */
    int problems, replaying, row_index;
    ledger_log g;
    sqlite3 *snapshot;
    sqlite3_int64 prefix;
    size_t erasures;
} chk;

/* Copies n bytes into *buf, grown as needed. NULL if out of memory. */
static const uint8_t *keep(uint8_t **buf, size_t *cap, const void *p, int n) {
    size_t want = n > 0 ? (size_t)n : 1;
    if (want > *cap) {
        uint8_t *b = sqlite3_realloc64(*buf, want);
        if (!b)
            return NULL;
        *buf = b;
        *cap = want;
    }
    if (n > 0 && p && *buf)
        memcpy(*buf, p, (size_t)n);
    return *buf;
}

static void problem(chk *c, const char *check, sqlite3_int64 seq, const char *fmt, ...) {
    if (c->problems++ >= MAX_PROBLEMS)
        return;
    va_list ap;
    va_start(ap, fmt);
    char *d = sqlite3_vmprintf(fmt, ap);
    va_end(ap);
    sqlite3_stmt *st;
    if (sqlite3_prepare_v2(c->s, "INSERT INTO chk.problems VALUES (?1, ?2, ?3)", -1, &st, NULL) ==
        SQLITE_OK) {
        sqlite3_bind_text(st, 1, check, -1, SQLITE_STATIC);
        if (seq >= 0)
            sqlite3_bind_int64(st, 2, seq);
        sqlite3_bind_text(st, 3, d ? d : "out of memory", -1, SQLITE_STATIC);
        sqlite3_step(st);
        sqlite3_finalize(st);
    }
    sqlite3_free(d);
}

static int sexec(chk *c, const char *sql) { return sqlite3_exec(c->s, sql, NULL, NULL, NULL); }

/* ---- Items ---- */

static size_t decode(const void *e, int len, codec_item **buf, size_t *cap) {
    size_t n = len > 0 ? codec_items(e, (size_t)len, *buf, *cap) : 0;
    if (n > *cap) {
        codec_item *p = sqlite3_realloc64(*buf, sizeof *p * n);
        if (!p)
            return 0;
        *buf = p;
        *cap = n;
        n = codec_items(e, (size_t)len, *buf, *cap);
    }
    return n;
}

/* Index just past item i and its elements. */
static size_t next(const codec_item *it, size_t n, size_t i) {
    size_t j = i + 1;
    while (j < n && it[j].depth > it[i].depth)
        j++;
    return j;
}

/* Element count of the array at i if its elements are all plain values, else -1. */
static int flat(const codec_item *it, size_t n, size_t i) {
    if (i >= n || it[i].kind != CI_ARRAY)
        return -1;
    for (size_t k = 1; k <= it[i].count; k++)
        if (i + k >= n || it[i + k].kind != CI_VALUE || it[i + k].depth != it[i].depth + 1)
            return -1;
    return (int)it[i].count;
}

static codec_value *vals(const codec_item *it, size_t i, int m) {
    codec_value *v = sqlite3_malloc64(sizeof *v * (size_t)(m + 1));
    for (int k = 0; v && k < m; k++)
        v[k] = it[i + 1 + (size_t)k].v;
    return v;
}

static int int_at(const codec_item *it, size_t n, size_t i, sqlite3_int64 *v) {
    if (i >= n || it[i].kind != CI_VALUE || it[i].v.type != CV_INT)
        return 0;
    *v = it[i].v.i;
    return 1;
}

/* Copy of the text at i (NULL for null or anything else); *ok = 0 if neither. */
static char *text_at(const codec_item *it, size_t n, size_t i, int *ok) {
    if (i < n && it[i].kind == CI_VALUE && it[i].v.type == CV_NULL)
        return NULL;
    if (i >= n || it[i].kind != CI_VALUE || it[i].v.type != CV_TEXT) {
        *ok = 0;
        return NULL;
    }
    return sqlite3_mprintf("%.*s", (int)it[i].v.n, it[i].v.p);
}

/* ---- Row-change entries ---- */

typedef ledger_row rowent;

int ledger_log_open(ledger_log *g, ledger *L, int erasable) {
    memset(g, 0, sizeof *g);
    g->L = L;
    g->erasable = erasable;
    /* Fails without a vault (not erasable): then every lookup finds nothing. */
    sqlite3_prepare_v2(L->db, "SELECT salt, payload FROM main._ledger_vault WHERE seq = ?1", -1,
                       &g->vault, NULL);
    return erasable && !g->vault ? SQLITE_ERROR : SQLITE_OK;
}

void ledger_log_close(ledger_log *g) {
    sqlite3_finalize(g->vault);
    sqlite3_free(g->it);
    sqlite3_free(g->pit);
    sqlite3_free(g->ebuf);
    sqlite3_free(g->pbuf);
    memset(g, 0, sizeof *g);
}

size_t ledger_log_decode(ledger_log *g, const void *e, int len) {
    const uint8_t *copy = keep(&g->ebuf, &g->ecap, e, len);
    return copy ? decode(copy, len, &g->it, &g->cap) : 0;
}

void ledger_row_free(ledger_row *r) {
    sqlite3_free(r->key);
    sqlite3_free(r->a);
    sqlite3_free(r->b);
    sqlite3_free(r->new_key);
    sqlite3_free(r->old_blob);
    sqlite3_free(r->new_blob);
    r->key = r->a = r->b = r->new_key = NULL;
    r->old_blob = r->new_blob = NULL;
}

int ledger_mask_bit(const codec_item *m, int i) {
    unsigned bit = (unsigned)i;
    if (m->kind == CI_VALUE) /* a positive int64 */
        return bit < 63u && ((uint64_t)m->v.i >> bit) & 1u;
    if (m->kind == CI_UINT)
        return bit < 64u && (m->u >> bit) & 1u;
    size_t byte = bit / 8u;
    return byte < m->v.n && ((unsigned)m->v.p[m->v.n - 1 - byte] >> (bit % 8u)) & 1u;
}

static int mask_bits(const codec_item *m) {
    int bits = m->kind == CI_BIGNUM ? (int)(8 * m->v.n) : 64, set = 0;
    for (int i = 0; i < bits; i++)
        set += ledger_mask_bit(m, i);
    return set;
}

static int payload(int op, const codec_item *it, size_t n, size_t i, rowent *r) {
    if (op == LEDGER_UPDATE) {
        if (i >= n || it[i].kind != CI_ARRAY || it[i].count != 2)
            return 0;
        size_t j = i + 1, k = next(it, n, j);
        int na = flat(it, n, j), nb = flat(it, n, k);
        if (na < 0 || nb != na || next(it, n, k) != n)
            return 0;
        r->a = vals(it, j, na);
        r->b = vals(it, k, nb);
        r->na = r->nb = na;
        return r->a && r->b;
    }
    int m = flat(it, n, i);
    if (m < 0 || next(it, n, i) != n)
        return 0;
    codec_value *v = vals(it, i, m);
    if (op == LEDGER_INSERT) {
        r->b = v;
        r->nb = m;
    } else {
        r->a = v;
        r->na = m;
    }
    return v != NULL;
}

static int collect_erasures(chk *c, sqlite3_int64 after) {
    sqlite3_stmt *read = NULL, *put = NULL;
    int rc = sqlite3_prepare_v2(c->L->db,
                                "SELECT seq,entry FROM main._ledger "
                                "WHERE seq>?1 AND substr(entry,1,2)=x'8409'",
                                -1, &read, NULL);
    if (rc == SQLITE_OK)
        rc = sqlite3_bind_int64(read, 1, after);
    if (rc == SQLITE_OK)
        rc = sqlite3_prepare_v2(c->s, "INSERT INTO chk.erasures VALUES(?1,?2,?3)", -1, &put, NULL);
    while (rc == SQLITE_OK) {
        int step = sqlite3_step(read);
        if (step != SQLITE_ROW) {
            rc = step == SQLITE_DONE ? SQLITE_OK : step;
            break;
        }
        size_t n = decode(sqlite3_column_blob(read, 1), sqlite3_column_bytes(read, 1), &c->g.it,
                          &c->g.cap),
               unused;
        const codec_item *e = c->g.it;
        if (!codec_entry_shape(e, n, &unused))
            continue; /* reported by the main log pass */
        codec_value *key = vals(e, 3, (int)e[3].count);
        uint8_t *blob = NULL;
        size_t len = 0;
        rc = key ? recovery_key_blob(key, e[3].count, &blob, &len) : SQLITE_NOMEM;
        if (rc == SQLITE_OK) {
            sqlite3_bind_int64(put, 1, e[2].v.i);
            rc = sqlite3_bind_blob64(put, 2, blob, len, SQLITE_TRANSIENT);
            sqlite3_bind_int64(put, 3, sqlite3_column_int64(read, 0));
            if (rc == SQLITE_OK && sqlite3_step(put) != SQLITE_DONE)
                rc = sqlite3_errcode(c->s);
            sqlite3_reset(put);
            c->erasures++;
        }
        sqlite3_free(blob);
        sqlite3_free(key);
    }
    sqlite3_finalize(read);
    sqlite3_finalize(put);
    return rc;
}

/* An old-format UPDATE can have a second key in the index, which predates the
 * committed new-key field. It is used only for compatibility with such logs. */
static void legacy_new_key(chk *c, sqlite3_int64 seq, rowent *r) {
    sqlite3_stmt *st = NULL;
    if (!c->row_index || sqlite3_prepare_v2(c->L->db,
                                            "SELECT key FROM main._ledger_rowidx "
                                            "WHERE tbl=?1 AND seq=?2 AND key IS NOT ?3",
                                            -1, &st, NULL) != SQLITE_OK)
        return;
    sqlite3_bind_int64(st, 1, r->tbl);
    sqlite3_bind_int64(st, 2, seq);
    sqlite3_bind_blob64(st, 3, r->old_blob, r->old_len, SQLITE_STATIC);
    if (sqlite3_step(st) == SQLITE_ROW) {
        int len = sqlite3_column_bytes(st, 0);
        const void *p = sqlite3_column_blob(st, 0);
        uint8_t *blob = len > 0 ? sqlite3_malloc64((size_t)len) : NULL;
        if (blob) {
            memcpy(blob, p, (size_t)len);
            r->new_blob = blob;
            r->new_len = (size_t)len;
        }
    }
    sqlite3_finalize(st);
}

static int covered(chk *c, sqlite3_int64 seq, const rowent *r) {
    sqlite3_stmt *st = NULL;
    int found = 0;
    if (c->erasures && sqlite3_prepare_v2(c->s,
                                          "SELECT 1 FROM chk.erasures "
                                          "WHERE tbl=?1 AND seq>?2 AND (key=?3 OR key=?4) LIMIT 1",
                                          -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, r->tbl);
        sqlite3_bind_int64(st, 2, seq);
        sqlite3_bind_blob64(st, 3, r->old_blob, r->old_len, SQLITE_STATIC);
        if (r->new_blob)
            sqlite3_bind_blob64(st, 4, r->new_blob, r->new_len, SQLITE_STATIC);
        found = sqlite3_step(st) == SQLITE_ROW;
    }
    sqlite3_finalize(st);
    return found;
}

/* Parses a row-change entry. In an erasable ledger, P comes from the vault, checked against the
 * entry's hash. */
int ledger_parse_row(ledger_log *g, sqlite3_int64 seq, const codec_item *it, size_t n,
                     ledger_row *r) {
    memset(r, 0, sizeof *r);
    if (n < 4 || it[1].kind != CI_VALUE || it[1].v.type != CV_INT || it[1].v.i < LEDGER_INSERT ||
        it[1].v.i > LEDGER_DELETE)
        return LEDGER_ROW_MALFORMED;
    r->op = (int)it[1].v.i;
    r->nkey = flat(it, n, 3);
    if ((it[0].count != (r->op == LEDGER_UPDATE ? 5u : 4u) &&
         !(g->erasable && r->op == LEDGER_UPDATE && it[0].count == 6)) ||
        !int_at(it, n, 2, &r->tbl) || r->nkey < 1)
        goto bad;
    r->key = vals(it, 3, r->nkey);
    if (!r->key)
        goto bad;
    size_t i = next(it, n, 3);
    if (r->op == LEDGER_UPDATE) {
        if (i >= n || it[i].depth != 1 ||
            !(it[i].kind == CI_UINT || it[i].kind == CI_BIGNUM ||
              (it[i].kind == CI_VALUE && it[i].v.type == CV_INT && it[i].v.i > 0)))
            goto bad;
        r->mask = it[i];
        i = next(it, n, i);
    }
    if (!g->erasable) {
        if (!payload(r->op, it, n, i, r))
            goto bad;
        return LEDGER_ROW_OK;
    }
    if (i >= n || it[i].kind != CI_VALUE || it[i].v.type != CV_BLOB || it[i].v.n != 32 ||
        recovery_key_blob(r->key, (size_t)r->nkey, &r->old_blob, &r->old_len) != SQLITE_OK)
        goto bad;
    if (it[0].count == 6) {
        size_t pos = i + 1;
        if (!codec_key_items(it, n, pos) || it[pos].count != (size_t)r->nkey ||
            next(it, n, pos) != n)
            goto bad;
        r->new_key = vals(it, pos, r->nkey);
        if (!r->new_key ||
            recovery_key_blob(r->new_key, (size_t)r->nkey, &r->new_blob, &r->new_len) != SQLITE_OK)
            goto bad;
    } else if (i + 1 != n) {
        goto bad;
    }
    int why = LEDGER_ROW_NO_VAULT;
    sqlite3_reset(g->vault);
    sqlite3_bind_int64(g->vault, 1, seq);
    if (sqlite3_step(g->vault) == SQLITE_ROW) {
        const uint8_t *salt = sqlite3_column_blob(g->vault, 0);
        int sn = sqlite3_column_bytes(g->vault, 0), pn = sqlite3_column_bytes(g->vault, 1);
        /* A copy: the values decoded from it must outlive the statement. */
        const uint8_t *pay = keep(&g->pbuf, &g->pbcap, sqlite3_column_blob(g->vault, 1), pn);
        uint8_t h[32];
        struct Sha_256 sh;
        sha_256_init(&sh, h);
        if (salt)
            sha_256_write(&sh, salt, (size_t)sn);
        if (pay)
            sha_256_write(&sh, pay, (size_t)pn);
        sha_256_close(&sh);
        int hashed = pay && sn == 16 && memcmp(h, it[i].v.p, 32) == 0;
        size_t pcount = hashed ? decode(pay, pn, &g->pit, &g->pcap) : 0;
        why = !hashed                                            ? LEDGER_ROW_BAD_HASH
              : !pcount || !payload(r->op, g->pit, pcount, 0, r) ? LEDGER_ROW_BAD_PAYLOAD
                                                                 : LEDGER_ROW_OK;
    }
    sqlite3_reset(g->vault);
    if (why != LEDGER_ROW_OK && why != LEDGER_ROW_NO_VAULT) /* erased: the key stays */
        ledger_row_free(r);
    return why;
bad:
    ledger_row_free(r);
    return LEDGER_ROW_MALFORMED;
}

/* ledger_parse_row, reporting why it failed unless replaying. Returns 1 if parsed. */
static int parse_row(chk *c, sqlite3_int64 seq, const codec_item *it, size_t n, rowent *r) {
    static const char *names[] = {"", "INSERT", "UPDATE", "DELETE"};
    int op = (int)it[1].v.i, why = ledger_parse_row(&c->g, seq, it, n, r);
    if (why == LEDGER_ROW_OK || why == LEDGER_ROW_NO_VAULT) {
        if (c->erasures && r->op == LEDGER_UPDATE && !r->new_blob)
            legacy_new_key(c, seq, r);
        r->erased = covered(c, seq, r);
        if (r->erased) {
            if (!c->replaying && why == LEDGER_ROW_OK)
                problem(c, "vault", seq, "the vault still has a row covered by ERASE");
            return 1;
        }
        if (why == LEDGER_ROW_OK)
            return 1;
    }
    ledger_row_free(r);
    if (c->replaying)
        return 0;
    if (why == LEDGER_ROW_NO_VAULT)
        problem(c, "vault", seq, "the vault has no row for this change");
    else if (why == LEDGER_ROW_BAD_HASH)
        problem(c, "vault", seq, "the vault row doesn't hash to the entry's commitment");
    else if (why == LEDGER_ROW_BAD_PAYLOAD)
        problem(c, "vault", seq, "the vault row isn't a valid %s payload", names[op]);
    else
        problem(c, "entry", seq, "malformed %s entry", names[op]);
    return 0;
}

/* ---- Pass 1: every entry, the tracked tables, the vault ---- */

static int read_init(chk *c, const codec_item *it, size_t n, const void *e, int len) {
    uint8_t want[64];
    if (n != 10 || it[6].kind != CI_BOOL || it[9].kind != CI_BOOL)
        return 0;
    size_t wn = ledger_init_entry((int)it[6].u, (int)it[9].u, want, sizeof want);
    if (wn != (size_t)len || memcmp(want, e, wn) != 0)
        return 0;
    c->g.erasable = (int)it[6].u;
    c->row_index = (int)it[9].u;
    return 1;
}

static int config_matches(const chk *c) {
    sqlite3_stmt *st = NULL;
    int rc =
        sqlite3_prepare_v2(c->L->db,
                           "SELECT count(*) FROM main._ledger_meta WHERE typeof(value)='integer' "
                           "AND ((key='format_version' AND value=?1) OR "
                           "(key='erasable' AND value=?2) OR (key='row_index' AND value=?3))",
                           -1, &st, NULL);
    int ok = 0;
    if (rc == SQLITE_OK) {
        sqlite3_bind_int(st, 1, LEDGER_FORMAT_VERSION);
        sqlite3_bind_int(st, 2, c->g.erasable);
        sqlite3_bind_int(st, 3, c->row_index);
        ok = sqlite3_step(st) == SQLITE_ROW && sqlite3_column_int(st, 0) == 3;
    }
    sqlite3_finalize(st);
    return ok;
}

/* Keep SQL definitions seen in authenticated entries independently of the schema mirror. */
static void logged_schema(chk *c, sqlite3_int64 seq, const char *type, const char *name,
                          const char *ddl) {
    char *sql = sqlite3_mprintf("INSERT OR REPLACE INTO chk.logged_schema VALUES(%Q,%Q,%Q,%lld)",
                                type, name, ddl, seq);
    if (!sql || sexec(c, sql) != SQLITE_OK)
        problem(c, "schema", seq, "can't record the logged definition of %s", name);
    sqlite3_free(sql);
}

/* The table now named name claims it; a name stays with one table. */
static void claim(chk *c, sqlite3_int64 seq, const char *name) {
    char *sql = sqlite3_mprintf(
        "INSERT INTO chk.names SELECT name, tbl FROM chk.tables WHERE active >= 0 AND name = %Q "
        "ON CONFLICT(name) DO UPDATE SET tbl = tbl WHERE tbl = excluded.tbl",
        name);
    if (!sql || sexec(c, sql) != SQLITE_OK || sqlite3_changes(c->s) != 1)
        problem(c, "entry", seq, "%s takes the name of another tracked table", name);
    sqlite3_free(sql);
}

static void schema_entry(chk *c, sqlite3_int64 seq, const codec_item *it, size_t n) {
    int ok = it[0].count == 3 && n > 3 && it[3].kind == CI_ARRAY;
    char *stmt = text_at(it, n, 2, &ok);
    sqlite3_free(stmt);
    size_t j = 4;
    for (size_t k = 0; ok && k < it[3].count; k++, j = next(it, n, j)) {
        if (j >= n || it[j].kind != CI_ARRAY || it[j].count < 4 || it[j].count > 5) {
            ok = 0;
            break;
        }
        char *type = text_at(it, n, j + 1, &ok), *name = text_at(it, n, j + 2, &ok);
        char *old_sql = text_at(it, n, j + 3, &ok), *new_sql = text_at(it, n, j + 4, &ok);
        char *old_name = it[j].count == 5 ? text_at(it, n, j + 5, &ok) : NULL;
        char *sql = NULL;
        if (!type || !name)
            ok = 0;
        if (ok && (old_sql || new_sql)) {
            logged_schema(c, seq, type, name, new_sql);
            if (old_name)
                logged_schema(c, seq, type, old_name, NULL);
        }
        if (ok && !strcmp(type, "table")) {
            if (old_name) {
                sql = sqlite3_mprintf(
                    "UPDATE chk.tables SET name = %Q WHERE active >= 0 AND name = %Q", name,
                    old_name);
                if (sql && sexec(c, sql) == SQLITE_OK && sqlite3_changes(c->s))
                    claim(c, seq, name);
                sqlite3_free(sql);
                sql = NULL;
            } else if (!new_sql) {
                sql = sqlite3_mprintf(
                    "UPDATE chk.tables SET active = -1 WHERE active >= 0 AND name = %Q", name);
            }
        }
        if (sql)
            sexec(c, sql);
        sqlite3_free(sql);
        sqlite3_free(type);
        sqlite3_free(name);
        sqlite3_free(old_sql);
        sqlite3_free(new_sql);
        sqlite3_free(old_name);
    }
    if (!ok)
        problem(c, "entry", seq, "malformed SCHEMA entry");
}

static void track_entry(chk *c, sqlite3_int64 seq, const codec_item *it, size_t n, int type) {
    sqlite3_int64 tbl;
    int ok = it[0].count == (type == LEDGER_TRACK ? 4u : 2u) && int_at(it, n, 2, &tbl);
    if (!ok) {
        problem(c, "entry", seq, "malformed %s entry", type == LEDGER_TRACK ? "TRACK" : "UNTRACK");
        return;
    }
    char *sql, *name = NULL, *create = NULL;
    if (type == LEDGER_TRACK) {
        name = text_at(it, n, 3, &ok);
        create = text_at(it, n, 4, &ok);
        /* A new tbl, or the same table tracked again under its name. */
        sql =
            ok && name && create
                ? sqlite3_mprintf("INSERT INTO chk.tables VALUES (%lld, %Q, 1, %lld, %Q) "
                                  "ON CONFLICT(tbl) DO UPDATE SET active = 1, seq = excluded.seq, "
                                  "sql = excluded.sql WHERE active = 0 AND name = excluded.name",
                                  tbl, name, seq, create)
                : NULL;
        if (sql)
            logged_schema(c, seq, "table", name, create);
    } else {
        sql = sqlite3_mprintf("UPDATE chk.tables SET active = 0 WHERE tbl = %lld AND active = 1",
                              tbl);
    }
    if (!sql || sexec(c, sql) != SQLITE_OK || sqlite3_changes(c->s) != 1)
        problem(c, "entry", seq, "%s of table %lld doesn't follow from the log",
                type == LEDGER_TRACK ? "TRACK" : "UNTRACK", tbl);
    else if (type == LEDGER_TRACK)
        claim(c, seq, name);
    sqlite3_free(sql);
    sqlite3_free(name);
    sqlite3_free(create);
}

static int known_table(chk *c, sqlite3_int64 tbl, int active_only) {
    sqlite3_stmt *st;
    int yes = 0;
    if (sqlite3_prepare_v2(c->s, "SELECT active FROM chk.tables WHERE tbl = ?1", -1, &st, NULL) ==
        SQLITE_OK) {
        sqlite3_bind_int64(st, 1, tbl);
        yes = sqlite3_step(st) == SQLITE_ROW && (!active_only || sqlite3_column_int(st, 0));
        sqlite3_finalize(st);
    }
    return yes;
}

static void rewind_entry(chk *c, sqlite3_int64 seq, const codec_item *it, size_t n) {
    sqlite3_int64 target, size;
    int ok = it[0].count == 5 && n == 6 && int_at(it, n, 2, &target) && int_at(it, n, 3, &size) &&
             it[4].kind == CI_VALUE && it[4].v.type == CV_BLOB && it[5].kind == CI_VALUE &&
             (it[5].v.type == CV_TEXT || it[5].v.type == CV_NULL) && target >= 0 && target < size &&
             size <= seq;
    if (!ok) {
        problem(c, "entry", seq, "malformed REWIND entry");
        return;
    }
    uint8_t acc[MMR_MAX * MMR_HASH];
    int np = ledger_accumulator(c->L, size, acc);
    if (np < 0 || it[4].v.n != (size_t)np * MMR_HASH || memcmp(acc, it[4].v.p, it[4].v.n) != 0)
        problem(c, "entry", seq, "the REWIND's peaks_before isn't the accumulator at size %lld",
                size);
}

static sqlite3_int64 pass_log(chk *c) {
    sqlite3_stmt *st;
    sqlite3_int64 expect = 0;
    if (sqlite3_prepare_v2(c->L->db, "SELECT seq, entry FROM main._ledger ORDER BY seq", -1, &st,
                           NULL) != SQLITE_OK)
        return 0;
    while (sqlite3_step(st) == SQLITE_ROW) {
        sqlite3_int64 seq = sqlite3_column_int64(st, 0), type = -1;
        if (seq != expect)
            problem(c, "tree", expect, "entries %lld to %lld are missing", expect, seq - 1);
        expect = seq + 1;
        const void *e = sqlite3_column_blob(st, 1);
        int len = sqlite3_column_bytes(st, 1);
        size_t n = decode(e, len, &c->g.it, &c->g.cap);
        if (!n) {
            problem(c, "entry", seq, "not deterministic CBOR");
            continue;
        }
        const codec_item *it = c->g.it;
        if (it[0].kind != CI_ARRAY || it[0].count < 2 || !int_at(it, n, 1, &type)) {
            problem(c, "entry", seq, "not an entry");
            continue;
        }
        if (seq == 0) {
            if (type != LEDGER_INIT || !read_init(c, it, n, e, len))
                problem(c, "config", 0, "entry 0 is not a valid INIT");
            else if (!config_matches(c))
                problem(c, "config", 0, "_ledger_meta doesn't match INIT");
            continue;
        }
        if (seq == 1 && type != LEDGER_TXN)
            problem(c, "entry", 1, "entry 1 is not a TXN");
        rowent r;
        switch (type) {
        case LEDGER_INSERT:
        case LEDGER_UPDATE:
        case LEDGER_DELETE:
            if (parse_row(c, seq, it, n, &r)) {
                if (!known_table(c, r.tbl, 1))
                    problem(c, "entry", seq, "a change to table %lld, which isn't tracked", r.tbl);
                ledger_row_free(&r);
            }
            break;
        case LEDGER_SCHEMA:
            schema_entry(c, seq, it, n);
            break;
        case LEDGER_TRACK:
        case LEDGER_UNTRACK:
            track_entry(c, seq, it, n, (int)type);
            break;
        case LEDGER_TXN:
            if (it[0].count != 2 || n < 3 || it[2].kind != CI_VALUE || it[2].v.type != CV_INT)
                problem(c, "entry", seq, "malformed TXN entry");
            break;
        case LEDGER_REWIND:
            rewind_entry(c, seq, it, n);
            break;
        case LEDGER_ERASE: {
            size_t unused;
            if (!c->g.erasable || !codec_entry_shape(it, n, &unused) ||
                !known_table(c, it[2].v.i, 0))
                problem(c, "entry", seq, "invalid ERASE entry");
            break;
        }
        case LEDGER_CHECKPOINT: {
            size_t unused;
            uint8_t peaks[MMR_MAX * MMR_HASH];
            if (c->g.erasable || !codec_entry_shape(it, n, &unused) || it[2].v.i > seq) {
                problem(c, "entry", seq, "invalid CHECKPOINT entry");
            } else {
                int np = ledger_accumulator(c->L, it[2].v.i, peaks);
                if (np <= 0 || it[3].v.n != (size_t)np * MMR_HASH ||
                    memcmp(peaks, it[3].v.p, it[3].v.n) != 0)
                    problem(c, "entry", seq, "CHECKPOINT peaks do not match its ledger prefix");
            }
            break;
        }
        default:
            problem(c, "entry", seq, "%s",
                    type == LEDGER_INIT ? "INIT after entry 0" : "unknown entry type");
        }
    }
    sqlite3_finalize(st);
    return expect;
}

/* _ledger_tables and the vault, against what pass_log found. */
static void pass_registry(chk *c) {
    sqlite3_stmt *st, *ins;
    if (sqlite3_prepare_v2(c->L->db, "SELECT tbl, name, active FROM main._ledger_tables", -1, &st,
                           NULL) == SQLITE_OK &&
        sqlite3_prepare_v2(c->s, "INSERT INTO chk.registry VALUES (?1, ?2, ?3)", -1, &ins, NULL) ==
            SQLITE_OK) {
        while (sqlite3_step(st) == SQLITE_ROW) {
            for (int k = 0; k < 3; k++)
                sqlite3_bind_value(ins, k + 1, sqlite3_column_value(st, k));
            sqlite3_step(ins);
            sqlite3_reset(ins);
        }
        sqlite3_finalize(ins);
    }
    sqlite3_finalize(st);
    if (sqlite3_prepare_v2(c->s,
                           "SELECT tbl FROM (SELECT tbl, name, active FROM chk.tables EXCEPT "
                           "SELECT * FROM chk.registry) UNION SELECT tbl FROM (SELECT * FROM "
                           "chk.registry EXCEPT SELECT tbl, name, active FROM chk.tables)",
                           -1, &st, NULL) == SQLITE_OK) {
        while (sqlite3_step(st) == SQLITE_ROW)
            problem(c, "schema", -1, "_ledger_tables row %lld doesn't match the log",
                    sqlite3_column_int64(st, 0));
        sqlite3_finalize(st);
    }
    if (sqlite3_prepare_v2(c->L->db, "SELECT name, tbl FROM main._ledger_names", -1, &st, NULL) ==
            SQLITE_OK &&
        sqlite3_prepare_v2(c->s, "INSERT INTO chk.claimed VALUES (?1, ?2)", -1, &ins, NULL) ==
            SQLITE_OK) {
        while (sqlite3_step(st) == SQLITE_ROW) {
            for (int k = 0; k < 2; k++)
                sqlite3_bind_value(ins, k + 1, sqlite3_column_value(st, k));
            sqlite3_step(ins);
            sqlite3_reset(ins);
        }
        sqlite3_finalize(ins);
    }
    sqlite3_finalize(st);
    if (sqlite3_prepare_v2(c->s,
                           "SELECT name FROM (SELECT * FROM chk.names EXCEPT SELECT * FROM "
                           "chk.claimed) UNION SELECT name FROM (SELECT * FROM chk.claimed EXCEPT "
                           "SELECT * FROM chk.names)",
                           -1, &st, NULL) == SQLITE_OK) {
        while (sqlite3_step(st) == SQLITE_ROW)
            problem(c, "schema", -1, "_ledger_names row %s doesn't match the log",
                    sqlite3_column_text(st, 0));
        sqlite3_finalize(st);
    }
    /* Vault rows whose entry isn't a row change (its second byte is the type). */
    if (c->g.erasable &&
        sqlite3_prepare_v2(
            c->L->db,
            "SELECT v.seq FROM main._ledger_vault v LEFT JOIN main._ledger l USING (seq) "
            "WHERE l.entry IS NULL OR substr(l.entry, 2, 1) NOT IN "
            "(x'01', x'02', x'03')",
            -1, &st, NULL) == SQLITE_OK) {
        while (sqlite3_step(st) == SQLITE_ROW)
            problem(c, "vault", sqlite3_column_int64(st, 0), "a vault row for no change");
        sqlite3_finalize(st);
    }
}

/* ---- Pass 2: the tree ---- */

static void pass_tree(chk *c, uint64_t leaves) {
    uint64_t size = mmr_size(leaves), count = 0;
    sqlite3_stmt *st;
    ledger_reader r = {c->L->db, NULL, NULL};
    if (sqlite3_prepare_v2(c->L->db, "SELECT idx, hash FROM main._ledger_mmr ORDER BY idx", -1, &st,
                           NULL) != SQLITE_OK)
        return;
    while (sqlite3_step(st) == SQLITE_ROW) {
        sqlite3_int64 idx = sqlite3_column_int64(st, 0);
        count++;
        unsigned h = idx >= 0 ? mmr_index_height((uint64_t)idx) : 0;
        if (idx < 0 || (uint64_t)idx >= size || h == 0) {
            problem(c, "tree", -1, "_ledger_mmr has a node %lld that the tree doesn't", idx);
            continue;
        }
        /* Each stored node must hash its children: leaves are recomputed from the entries. */
        uint8_t left[MMR_HASH], right[MMR_HASH], want[MMR_HASH];
        uint64_t i = (uint64_t)idx;
        if (ledger_read_node(&r, i - (UINT64_C(1) << h), left) ||
            ledger_read_node(&r, i - 1, right)) {
            problem(c, "tree", -1, "node %lld is missing a child", idx);
            continue;
        }
        mmr_hash_pospair(i + 1, left, right, want);
        if (sqlite3_column_bytes(st, 1) != MMR_HASH ||
            memcmp(sqlite3_column_blob(st, 1), want, MMR_HASH) != 0)
            problem(c, "tree", -1, "node %lld doesn't match its children", idx);
    }
    sqlite3_finalize(st);
    ledger_reader_close(&r);
    if (count != size - leaves)
        problem(c, "tree", -1, "_ledger_mmr has %lld nodes; %lld entries need %lld",
                (sqlite3_int64)count, (sqlite3_int64)leaves, (sqlite3_int64)(size - leaves));
}

/* ---- Pass 3: replay each tracked table and compare ---- */

static void bind_value(sqlite3_stmt *st, int i, const codec_value *v) {
    switch (v->type) {
    case CV_INT:
        sqlite3_bind_int64(st, i, v->i);
        break;
    case CV_REAL:
        sqlite3_bind_double(st, i, v->d);
        break;
    case CV_TEXT:
        sqlite3_bind_text64(st, i, (const char *)v->p, v->n, SQLITE_TRANSIENT, SQLITE_UTF8);
        break;
    case CV_BLOB:
        sqlite3_bind_blob64(st, i, v->p, v->n, SQLITE_TRANSIENT);
        break;
    default:
        sqlite3_bind_null(st, i);
    }
}

/* Appends `"k1" IS ?<first> AND ...` */
static void where_key(sqlite3_str *s, const ledger_table *t, int first) {
    for (int k = 0; k < t->nkey; k++)
        sqlite3_str_appendf(s, "%s\"%w\" IS ?%d", k ? " AND " : " WHERE ", t->cols[t->key[k]],
                            first + k);
}

/* Compares the replayed row's columns idx[0..n) with want. Returns 1 if they match, 0 if
 * not, -1 if there is no such row. */
static int row_is(chk *c, const ledger_table *t, const rowent *r, const int *idx,
                  const codec_value *want, int n) {
    sqlite3_str *s = sqlite3_str_new(NULL);
    sqlite3_str_appendf(s, "SELECT NULL");
    for (int k = 0; k < n; k++)
        sqlite3_str_appendf(s, ", \"%w\"", t->cols[idx[k]]);
    sqlite3_str_appendf(s, " FROM main.\"%w\"", t->name);
    where_key(s, t, 1);
    char *sql = sqlite3_str_finish(s);
    sqlite3_stmt *st;
    int res = -1;
    if (sql && sqlite3_prepare_v2(c->s, sql, -1, &st, NULL) == SQLITE_OK) {
        for (int k = 0; k < t->nkey; k++)
            bind_value(st, k + 1, &r->key[k]);
        if (sqlite3_step(st) == SQLITE_ROW) {
            res = 1;
            for (int k = 0; k < n; k++) {
                codec_value v;
                ledger_value(sqlite3_column_value(st, k + 1), &v);
                if (!codec_same(&v, &want[k]))
                    res = 0;
            }
        }
        sqlite3_finalize(st);
    }
    sqlite3_free(sql);
    return res;
}

static int run_change(sqlite3 *db, const char *sql, const codec_value *a, int na,
                      const codec_value *b, int nb) {
    sqlite3_stmt *st;
    int rc = sql ? sqlite3_prepare_v2(db, sql, -1, &st, NULL) : SQLITE_NOMEM;
    if (rc != SQLITE_OK)
        return rc;
    for (int k = 0; k < na; k++)
        bind_value(st, k + 1, &a[k]);
    for (int k = 0; k < nb; k++)
        bind_value(st, na + k + 1, &b[k]);
    rc = sqlite3_step(st);
    sqlite3_finalize(st);
    return rc == SQLITE_DONE ? SQLITE_OK : rc;
}

/* Erasure removes values, not the evidence that a key was inserted, moved or
 * deleted. Keep those keys separately instead of inventing values for constraints. */
static int unknown_key(chk *c, const char *sql, const uint8_t *key, size_t n, int *found) {
    sqlite3_stmt *st = NULL;
    int rc = sqlite3_prepare_v2(c->s, sql, -1, &st, NULL);
    if (rc == SQLITE_OK)
        rc = sqlite3_bind_blob64(st, 1, key, n, SQLITE_STATIC);
    if (rc == SQLITE_OK) {
        int step = sqlite3_step(st);
        if (found)
            *found = step == SQLITE_ROW;
        rc = step == SQLITE_ROW || step == SQLITE_DONE ? SQLITE_OK : step;
    }
    sqlite3_finalize(st);
    return rc;
}

static int apply_erasure(chk *c, const ledger_table *t, const rowent *r, sqlite3_int64 seq) {
    if (!r->old_blob)
        return 0;
    int unknown = 0;
    int rc =
        unknown_key(c, "SELECT 1 FROM chk.unknown WHERE k=?1", r->old_blob, r->old_len, &unknown);
    if (rc != SQLITE_OK)
        goto done;
    if (!r->erased && !unknown)
        return 0;
    if (r->op == LEDGER_INSERT) {
        if (unknown || row_is(c, t, r, NULL, NULL, 0) >= 0)
            problem(c, "table", seq, "the INSERT's key already exists");
    } else if (unknown) {
        rc = unknown_key(c, "DELETE FROM chk.unknown WHERE k=?1", r->old_blob, r->old_len, NULL);
    } else {
        sqlite3_str *s = sqlite3_str_new(c->s);
        sqlite3_str_appendf(s, "DELETE FROM main.\"%w\"", t->name);
        where_key(s, t, 1);
        char *sql = sqlite3_str_finish(s);
        rc = run_change(c->s, sql, r->key, r->nkey, NULL, 0);
        if (rc == SQLITE_OK && sqlite3_changes(c->s) != 1)
            problem(c, "table", seq, "the change's key is missing");
        sqlite3_free(sql);
    }
    if (rc == SQLITE_OK && r->op != LEDGER_DELETE) {
        const uint8_t *key = r->new_blob ? r->new_blob : r->old_blob;
        size_t len = r->new_blob ? r->new_len : r->old_len;
        /* An ordinary update with a known payload may move a previously erased row. */
        uint8_t *derived = NULL;
        if (r->op == LEDGER_UPDATE && !r->erased && !r->new_blob) {
            codec_value *values = sqlite3_malloc64((size_t)t->nkey * sizeof *values);
            if (!values)
                rc = SQLITE_NOMEM;
            else {
                for (int i = 0; i < t->nkey; i++) {
                    values[i] = r->key[i];
                    if (ledger_mask_bit(&r->mask, t->key[i])) {
                        int offset = 0;
                        for (int k = 0; k < t->key[i]; k++)
                            offset += ledger_mask_bit(&r->mask, k);
                        if (offset < r->nb)
                            values[i] = r->b[offset];
                    }
                }
                rc = recovery_key_blob(values, (size_t)t->nkey, &derived, &len);
                sqlite3_free(values);
                key = derived;
            }
        }
        if (rc == SQLITE_OK)
            rc = unknown_key(c, "INSERT INTO chk.unknown VALUES(?1)", key, len, NULL);
        sqlite3_free(derived);
    }
done:
    if (rc != SQLITE_OK)
        problem(c, "table", seq, "can't replay a change to a row with erased values");
    return 1;
}

static void apply(chk *c, const ledger_table *t, const rowent *r, sqlite3_int64 seq) {
    if (r->nkey != t->nkey) {
        problem(c, "table", seq, "the key has %d values; %s has %d key columns", r->nkey, t->name,
                t->nkey);
        return;
    }
    if (apply_erasure(c, t, r, seq))
        return;
    int *idx = sqlite3_malloc64(sizeof *idx * (size_t)(t->ncols + 1)), n = 0;
    sqlite3_str *s = sqlite3_str_new(NULL);
    if (!idx)
        goto done;
    if (r->op == LEDGER_UPDATE) {
        for (int i = 0; i < t->ncols; i++)
            if (ledger_mask_bit(&r->mask, i))
                idx[n++] = i;
        if (n != r->na || mask_bits(&r->mask) != n) {
            problem(c, "table", seq, "the UPDATE's mask doesn't fit %s", t->name);
            goto done;
        }
    } else {
        int m = r->op == LEDGER_INSERT ? r->nb : r->na;
        if (m != t->ncols) {
            problem(c, "table", seq, "the row has %d values; %s has %d columns", m, t->name,
                    t->ncols);
            goto done;
        }
        for (; n < t->ncols; n++)
            idx[n] = n;
    }
    if (r->op == LEDGER_INSERT) {
        for (int k = 0; k < t->nkey; k++)
            if (!codec_same(&r->key[k], &r->b[t->key[k]]))
                problem(c, "table", seq, "the INSERT's key doesn't match its row");
        if (row_is(c, t, r, idx, r->b, 0) >= 0)
            problem(c, "table", seq, "INSERT of a key %s already has", t->name);
        sqlite3_str_appendf(s, "INSERT OR REPLACE INTO main.\"%w\"(", t->name);
        for (int i = 0; i < t->ncols; i++)
            sqlite3_str_appendf(s, "%s\"%w\"", i ? ", " : "", t->cols[i]);
        sqlite3_str_appendf(s, ") VALUES (");
        for (int i = 0; i < t->ncols; i++)
            sqlite3_str_appendf(s, "%s?%d", i ? ", " : "", i + 1);
        sqlite3_str_appendf(s, ")");
        char *sql = sqlite3_str_finish(s);
        s = NULL;
        if (run_change(c->s, sql, r->b, r->nb, NULL, 0) != SQLITE_OK)
            problem(c, "table", seq, "can't replay the INSERT: %s", sqlite3_errmsg(c->s));
        sqlite3_free(sql);
        goto done;
    }
    int is = row_is(c, t, r, idx, r->a, n);
    if (is < 0)
        problem(c, "table", seq, "%s of a key %s doesn't have",
                r->op == LEDGER_UPDATE ? "UPDATE" : "DELETE", t->name);
    else if (!is)
        problem(c, "table", seq, "the %s's old values don't match the row",
                r->op == LEDGER_UPDATE ? "UPDATE" : "DELETE");
    if (r->op == LEDGER_UPDATE) {
        sqlite3_str_appendf(s, "UPDATE main.\"%w\" SET ", t->name);
        for (int k = 0; k < n; k++)
            sqlite3_str_appendf(s, "%s\"%w\" = ?%d", k ? ", " : "", t->cols[idx[k]],
                                t->nkey + k + 1);
    } else {
        sqlite3_str_appendf(s, "DELETE FROM main.\"%w\"", t->name);
    }
    where_key(s, t, 1);
    char *sql = sqlite3_str_finish(s);
    s = NULL;
    if (run_change(c->s, sql, r->key, r->nkey, r->op == LEDGER_UPDATE ? r->b : NULL,
                   r->op == LEDGER_UPDATE ? n : 0) != SQLITE_OK)
        problem(c, "table", seq, "can't replay the change: %s", sqlite3_errmsg(c->s));
    sqlite3_free(sql);
done:
    sqlite3_free(sqlite3_str_finish(s));
    sqlite3_free(idx);
}

/* A checked database may be damaged. Only prepare a single ordinary CREATE TABLE
 * from the log; never execute the logged SQL as a script. */
static int authorize_replay_create(void *state, int code, const char *x, const char *y,
                                   const char *db, const char *trigger) {
    (void)y;
    if (trigger || (db && strcmp(db, "main") != 0))
        return SQLITE_DENY;
    switch (code) {
    case SQLITE_CREATE_TABLE:
        *(int *)state = 1;
        return SQLITE_OK;
    case SQLITE_CREATE_INDEX:
    case SQLITE_REINDEX:
        return x && !strncmp(x, "sqlite_autoindex_", 17) ? SQLITE_OK : SQLITE_DENY;
    case SQLITE_READ: /* columns named in constraints and generated expressions */
        return SQLITE_OK;
    case SQLITE_INSERT:
    case SQLITE_UPDATE:
        return x && (!strcmp(x, "sqlite_master") || !strcmp(x, "sqlite_schema")) ? SQLITE_OK
                                                                                 : SQLITE_DENY;
    case SQLITE_FUNCTION:
        return SQLITE_OK; /* trusted_schema is off for functions in schema expressions */
    default:
        return SQLITE_DENY;
    }
}

static int replay_create(chk *c, const char *sql) {
    const char *tail = NULL;
    sqlite3_stmt *st = NULL;
    int create = 0;
    int rc = sqlite3_set_authorizer(c->s, authorize_replay_create, &create);
    if (rc == SQLITE_OK)
        rc = sqlite3_prepare_v3(c->s, sql, -1, SQLITE_PREPARE_NO_VTAB, &st, &tail);
    if (rc == SQLITE_OK) {
        tail += strspn(tail, " \t\r\n");
        if (!st || !create || *tail)
            rc = SQLITE_ERROR;
        else {
            rc = sqlite3_step(st);
            if (rc == SQLITE_DONE)
                rc = SQLITE_OK;
        }
    }
    sqlite3_finalize(st);
    sqlite3_set_authorizer(c->s, NULL, NULL);
    return rc;
}

/* Moves the replayed rows to the table's new definition, keeping each column's values:
 * by position when the column count is unchanged (a RENAME COLUMN), else by name; new
 * columns get their defaults. ponytail: several renames and adds in one ledger_exec can
 * fool this; ledger_check then reports those rows. */
static int migrate(chk *c, ledger_table *t, const char *new_name, const char *new_sql) {
    char *e = NULL,
         *sql = sqlite3_mprintf("ALTER TABLE main.\"%w\" RENAME TO \"__ledger_old\"", t->name);
    int rc = sql ? sexec(c, sql) : SQLITE_NOMEM;
    sqlite3_free(sql);
    if (rc == SQLITE_OK)
        rc = replay_create(c, new_sql);
    ledger_table t2;
    memset(&t2, 0, sizeof t2);
    if (rc == SQLITE_OK)
        rc = table_describe(c->s, new_name, &t2, &e);
    sqlite3_free(e);
    if (rc == SQLITE_OK) {
        sqlite3_str *to = sqlite3_str_new(NULL), *from = sqlite3_str_new(NULL);
        int any = 0;
        for (int i = 0; i < t2.ncols; i++) {
            int j = t2.ncols == t->ncols ? i : -1;
            for (int k = 0; j < 0 && k < t->ncols; k++)
                if (!sqlite3_stricmp(t2.cols[i], t->cols[k]))
                    j = k;
            if (j < 0)
                continue;
            sqlite3_str_appendf(to, "%s\"%w\"", any ? ", " : "", t2.cols[i]);
            sqlite3_str_appendf(from, "%s\"%w\"", any ? ", " : "", t->cols[j]);
            any = 1;
        }
        char *a = sqlite3_str_finish(to), *b = sqlite3_str_finish(from);
        sql = any ? sqlite3_mprintf("INSERT INTO main.\"%w\"(%s) SELECT %s FROM __ledger_old",
                                    t2.name, a, b)
                  : NULL;
        if (sql)
            rc = sexec(c, sql);
        sqlite3_free(sql);
        sqlite3_free(a);
        sqlite3_free(b);
    }
    if (rc == SQLITE_OK)
        rc = sexec(c, "DROP TABLE __ledger_old");
    table_free(t);
    *t = t2;
    return rc;
}

/* Fills chk.<into> with (key CBOR, row CBOR, key as text) for every row of the table. */
static int fill(chk *c, sqlite3 *db, const ledger_table *t, const char *into) {
    sqlite3_str *s = sqlite3_str_new(NULL);
    sqlite3_str_appendf(s, "SELECT ''");
    for (int k = 0; k < t->nkey; k++)
        sqlite3_str_appendf(s, "%s quote(\"%w\")", k ? " || ', ' ||" : " ||", t->cols[t->key[k]]);
    for (int k = 0; k < t->nkey; k++)
        sqlite3_str_appendf(s, ", \"%w\"", t->cols[t->key[k]]);
    for (int i = 0; i < t->ncols; i++)
        sqlite3_str_appendf(s, ", \"%w\"", t->cols[i]);
    sqlite3_str_appendf(s, " FROM main.\"%w\"", t->name);
    char *sql = sqlite3_str_finish(s), *ins = sqlite3_mprintf("INSERT OR REPLACE INTO chk.%s "
                                                              "VALUES (?1, ?2, ?3)",
                                                              into);
    sqlite3_stmt *st = NULL, *put = NULL;
    codec_value *v = sqlite3_malloc64(sizeof *v * (size_t)(t->nkey + t->ncols));
    int rc = sql && ins && v ? sqlite3_prepare_v2(db, sql, -1, &st, NULL) : SQLITE_NOMEM;
    if (rc == SQLITE_OK)
        rc = sqlite3_prepare_v2(c->s, ins, -1, &put, NULL);
    while (rc == SQLITE_OK && sqlite3_step(st) == SQLITE_ROW) {
        for (int i = 0; i < t->nkey + t->ncols; i++)
            ledger_value(sqlite3_column_value(st, i + 1), &v[i]);
        size_t kn = codec_key(v, (size_t)t->nkey, NULL, 0);
        size_t rn = codec_payload(LEDGER_INSERT, NULL, v + t->nkey, (size_t)t->ncols, NULL, 0);
        uint8_t *kb = sqlite3_malloc64(kn + 1), *rb = sqlite3_malloc64(rn + 1);
        if (!kb || !rb || !kn || !rn) {
            rc = SQLITE_NOMEM;
        } else {
            codec_key(v, (size_t)t->nkey, kb, kn);
            codec_payload(LEDGER_INSERT, NULL, v + t->nkey, (size_t)t->ncols, rb, rn);
            sqlite3_bind_blob64(put, 1, kb, kn, SQLITE_STATIC);
            sqlite3_bind_blob64(put, 2, rb, rn, SQLITE_STATIC);
            sqlite3_bind_value(put, 3, sqlite3_column_value(st, 0));
            sqlite3_step(put);
            sqlite3_reset(put);
        }
        sqlite3_free(kb);
        sqlite3_free(rb);
    }
    sqlite3_finalize(st);
    sqlite3_finalize(put);
    sqlite3_free(v);
    sqlite3_free(sql);
    sqlite3_free(ins);
    return rc;
}

static void compare(chk *c, const ledger_table *replay, const char *name) {
    ledger_table t;
    char *e = NULL;
    if (table_describe(c->L->db, name, &t, &e) != SQLITE_OK) {
        problem(c, "table", -1, "%s", e ? e : "out of memory");
    } else if (t.ncols != replay->ncols) {
        problem(c, "schema", -1, "%s has %d columns; the log says %d", name, t.ncols,
                replay->ncols);
    } else if (fill(c, c->s, replay, "want") == SQLITE_OK &&
               fill(c, c->L->db, &t, "have") == SQLITE_OK) {
        sqlite3_stmt *st;
        if (sqlite3_prepare_v2(c->s,
                               "SELECT coalesce((SELECT d FROM chk.want w WHERE w.k = x.k), "
                               "(SELECT d FROM chk.have h WHERE h.k = x.k)), "
                               "x.k IN (SELECT k FROM chk.want UNION SELECT k FROM chk.unknown), "
                               "x.k IN (SELECT k FROM chk.have) "
                               "FROM (SELECT k FROM (SELECT k, r FROM chk.want EXCEPT "
                               "SELECT k, r FROM chk.have) UNION SELECT k FROM (SELECT k, r FROM "
                               "chk.have EXCEPT SELECT k, r FROM chk.want) UNION SELECT k FROM "
                               "chk.unknown WHERE k NOT IN (SELECT k FROM chk.have)) x "
                               "WHERE x.k NOT IN (SELECT k FROM chk.unknown INTERSECT "
                               "SELECT k FROM chk.have) ORDER BY x.k",
                               -1, &st, NULL) == SQLITE_OK) {
            while (sqlite3_step(st) == SQLITE_ROW) {
                int want = sqlite3_column_int(st, 1), have = sqlite3_column_int(st, 2);
                problem(c, "table", -1, "%s, key (%s): %s", name, sqlite3_column_text(st, 0),
                        !have   ? "the row is missing"
                        : !want ? "the row isn't in the log"
                                : "the row differs from the log");
            }
            sqlite3_finalize(st);
        }
    }
    sexec(c, "DELETE FROM chk.want; DELETE FROM chk.have; DELETE FROM chk.unknown");
    sqlite3_free(e);
    table_free(&t);
}

static int seed_rows(chk *c, const ledger_table *t) {
    sqlite3_str *query = sqlite3_str_new(c->snapshot);
    sqlite3_str *insert = sqlite3_str_new(c->s);
    sqlite3_str_appendall(query, "SELECT ");
    sqlite3_str_appendf(insert, "INSERT OR ABORT INTO main.\"%w\"(", t->name);
    for (int i = 0; i < t->ncols; i++) {
        sqlite3_str_appendf(query, "%s\"%w\"", i ? "," : "", t->cols[i]);
        sqlite3_str_appendf(insert, "%s\"%w\"", i ? "," : "", t->cols[i]);
    }
    sqlite3_str_appendf(query, " FROM main.\"%w\"", t->name);
    sqlite3_str_appendall(insert, ") VALUES(");
    for (int i = 0; i < t->ncols; i++)
        sqlite3_str_appendall(insert, i ? ",?" : "?");
    sqlite3_str_appendchar(insert, 1, ')');
    char *sql = sqlite3_str_finish(query), *put = sqlite3_str_finish(insert);
    sqlite3_stmt *read = NULL, *write = NULL;
    int rc = sql && put ? sqlite3_prepare_v2(c->snapshot, sql, -1, &read, NULL) : SQLITE_NOMEM;
    if (rc == SQLITE_OK)
        rc = sqlite3_prepare_v2(c->s, put, -1, &write, NULL);
    while (rc == SQLITE_OK) {
        int step = sqlite3_step(read);
        if (step != SQLITE_ROW) {
            rc = step == SQLITE_DONE ? SQLITE_OK : step;
            break;
        }
        for (int i = 0; i < t->ncols && rc == SQLITE_OK; i++)
            rc = sqlite3_bind_value(write, i + 1, sqlite3_column_value(read, i));
        if (rc == SQLITE_OK && sqlite3_step(write) != SQLITE_DONE)
            rc = sqlite3_errcode(c->s);
        sqlite3_reset(write);
    }
    sqlite3_finalize(read);
    sqlite3_finalize(write);
    sqlite3_free(sql);
    sqlite3_free(put);
    return rc;
}

static char *snapshot_definition(chk *c, sqlite3_int64 tbl, sqlite3_int64 from) {
    if (!c->snapshot || from >= c->prefix)
        return NULL;
    sqlite3_stmt *st = NULL;
    char *sql = NULL;
    if (sqlite3_prepare_v2(c->snapshot,
                           "SELECT s.sql FROM main._ledger_tables t "
                           "JOIN main.sqlite_schema s ON s.type='table' AND s.name=t.name "
                           "WHERE t.tbl=?1 AND t.active",
                           -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, tbl);
        if (sqlite3_step(st) == SQLITE_ROW)
            sql = sqlite3_mprintf("%s", sqlite3_column_text(st, 0));
    }
    sqlite3_finalize(st);
    return sql;
}

/* Replays table tbl from its TRACK entry. Returns at an UNTRACK or a drop. */
static void replay(chk *c, sqlite3_int64 tbl, const char *name_now, sqlite3_int64 from,
                   const char *create_sql) {
    ledger_table t;
    char *e = NULL;
    memset(&t, 0, sizeof t);
    sqlite3_stmt *st = NULL;
    char *baseline = snapshot_definition(c, tbl, from);
    int seeded = baseline != NULL;
    int rc = replay_create(c, seeded ? baseline : create_sql);
    sqlite3_free(baseline);
    if (rc != SQLITE_OK) {
        problem(c, "table", from, "can't replay %s: %s", name_now, sqlite3_errmsg(c->s));
        return;
    }
    char *made = NULL;
    sqlite3_stmt *q;
    if (sqlite3_prepare_v2(c->s, "SELECT name FROM main.sqlite_schema WHERE type = 'table'", -1, &q,
                           NULL) == SQLITE_OK) {
        if (sqlite3_step(q) == SQLITE_ROW)
            made = sqlite3_mprintf("%s", sqlite3_column_text(q, 0));
        sqlite3_finalize(q);
    }
    int ok = made && table_describe(c->s, made, &t, &e) == SQLITE_OK;
    if (ok && seeded) {
        from = c->prefix - 1;
        if (seed_rows(c, &t) != SQLITE_OK) {
            problem(c, "table", from, "can't seed %s from the checkpoint", t.name);
            ok = 0;
        }
    }
    sqlite3_free(made);
    sqlite3_free(e);
    if (ok && sqlite3_prepare_v2(c->L->db,
                                 "SELECT seq, entry FROM main._ledger WHERE seq > ?1 ORDER BY seq",
                                 -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, from);
        while (ok && sqlite3_step(st) == SQLITE_ROW) {
            sqlite3_int64 seq = sqlite3_column_int64(st, 0), type, id;
            size_t n = decode(sqlite3_column_blob(st, 1), sqlite3_column_bytes(st, 1), &c->g.it,
                              &c->g.cap);
            const codec_item *it = c->g.it;
            if (!n || it[0].kind != CI_ARRAY || !int_at(it, n, 1, &type))
                continue;
            if (type >= LEDGER_INSERT && type <= LEDGER_DELETE && int_at(it, n, 2, &id) &&
                id == tbl) {
                rowent r;
                if (parse_row(c, seq, it, n, &r))
                    apply(c, &t, &r, seq);
                ledger_row_free(&r);
            } else if (type == LEDGER_UNTRACK && int_at(it, n, 2, &id) && id == tbl) {
                ok = 0;
            } else if (type == LEDGER_SCHEMA && n > 3 && it[3].kind == CI_ARRAY) {
                size_t j = 4;
                for (size_t k = 0; ok && k < it[3].count && j < n; k++, j = next(it, n, j)) {
                    int good = 1;
                    char *ty = text_at(it, n, j + 1, &good), *nm = text_at(it, n, j + 2, &good);
                    char *nsql = text_at(it, n, j + 4, &good);
                    char *old = it[j].count == 5 ? text_at(it, n, j + 5, &good) : NULL;
                    if (good && ty && nm && !strcmp(ty, "table") &&
                        !strcmp(old ? old : nm, t.name)) {
                        if (!nsql)
                            ok = 0; /* dropped */
                        else if (migrate(c, &t, nm, nsql) != SQLITE_OK) {
                            problem(c, "table", seq, "can't replay the change to %s: %s", nm,
                                    sqlite3_errmsg(c->s));
                            ok = 0;
                        }
                    }
                    sqlite3_free(ty);
                    sqlite3_free(nm);
                    sqlite3_free(nsql);
                    sqlite3_free(old);
                }
            }
        }
        sqlite3_finalize(st);
        if (ok)
            compare(c, &t, name_now);
    }
    if (t.name) {
        char *drop = sqlite3_mprintf("DROP TABLE IF EXISTS main.\"%w\"", t.name);
        if (drop)
            sexec(c, drop);
        sqlite3_free(drop);
    }
    table_free(&t);
    sexec(c, "DELETE FROM chk.unknown");
}

static void pass_tables(chk *c) {
    /* Read the list into memory first: DROP TABLE fails while any statement is open. */
    typedef struct {
        sqlite3_int64 tbl, seq;
        char *name, *sql;
    } tracked_table;
    tracked_table *v = NULL;
    size_t n = 0, cap = 0;
    sqlite3_stmt *st;
    if (sqlite3_prepare_v2(c->s, "SELECT tbl, seq, name, sql FROM chk.tables WHERE active = 1", -1,
                           &st, NULL) != SQLITE_OK)
        return;
    while (sqlite3_step(st) == SQLITE_ROW) {
        if (n == cap) {
            cap = cap ? 2 * cap : 8;
            tracked_table *p = sqlite3_realloc64(v, sizeof *p * cap);
            if (!p)
                break;
            v = p;
        }
        v[n].tbl = sqlite3_column_int64(st, 0);
        v[n].seq = sqlite3_column_int64(st, 1);
        v[n].name = sqlite3_mprintf("%s", sqlite3_column_text(st, 2));
        v[n].sql = sqlite3_mprintf("%s", sqlite3_column_text(st, 3));
        n++;
    }
    sqlite3_finalize(st);
    c->replaying = 1;
    for (size_t i = 0; i < n; i++) {
        if (v[i].name && v[i].sql)
            replay(c, v[i].tbl, v[i].name, v[i].seq, v[i].sql);
        sqlite3_free(v[i].name);
        sqlite3_free(v[i].sql);
    }
    c->replaying = 0;
    sqlite3_free(v);
}

/* ---- Schema ---- */

static void pass_schema(chk *c) {
    sqlite3_stmt *st;
    /* Changes not logged yet: _ledger_schema is what was last logged. */
    if (sqlite3_prepare_v2(
            c->L->db,
            "SELECT type, name FROM (SELECT type, name, sql FROM main.sqlite_schema "
            "WHERE name NOT LIKE '\\_ledger%' ESCAPE '\\' AND name NOT LIKE "
            "'sqlite\\_%' ESCAPE '\\' EXCEPT SELECT type, name, sql FROM "
            "main._ledger_schema) UNION SELECT type, name FROM (SELECT type, name, sql "
            "FROM main._ledger_schema EXCEPT SELECT type, name, sql FROM "
            "main.sqlite_schema)",
            -1, &st, NULL) == SQLITE_OK) {
        while (sqlite3_step(st) == SQLITE_ROW)
            problem(c, "schema", -1, "%s %s changed without ledger_exec()",
                    sqlite3_column_text(st, 0), sqlite3_column_text(st, 1));
        sqlite3_finalize(st);
    }
    if (sqlite3_prepare_v2(c->s, "SELECT type,name,sql,seq FROM chk.logged_schema", -1, &st,
                           NULL) == SQLITE_OK) {
        sqlite3_stmt *actual = NULL;
        if (sqlite3_prepare_v2(c->L->db,
                               "SELECT sql FROM main.sqlite_schema "
                               "WHERE type=?1 AND name=?2",
                               -1, &actual, NULL) == SQLITE_OK) {
            while (sqlite3_step(st) == SQLITE_ROW) {
                sqlite3_bind_value(actual, 1, sqlite3_column_value(st, 0));
                sqlite3_bind_value(actual, 2, sqlite3_column_value(st, 1));
                const char *want = (const char *)sqlite3_column_text(st, 2);
                int step = sqlite3_step(actual);
                const char *have =
                    step == SQLITE_ROW ? (const char *)sqlite3_column_text(actual, 0) : NULL;
                if (want ? (!have || strcmp(want, have) != 0) : step != SQLITE_DONE)
                    problem(c, "schema", sqlite3_column_int64(st, 3),
                            "%s %s differs from the last logged definition",
                            sqlite3_column_text(st, 0), sqlite3_column_text(st, 1));
                sqlite3_reset(actual);
            }
        }
        sqlite3_finalize(actual);
        sqlite3_finalize(st);
    }
    /* A trigger name alone cannot establish that the trigger records row changes. */
    if (sqlite3_prepare_v2(c->L->db, "SELECT tbl, name FROM main._ledger_tables WHERE active = 1",
                           -1, &st, NULL) == SQLITE_OK) {
        while (sqlite3_step(st) == SQLITE_ROW) {
            const char *name = (const char *)sqlite3_column_text(st, 1);
            int match = 0;
            char *err = NULL;
            track_verify(c->L, name, sqlite3_column_int64(st, 0), &match, &err);
            if (!match)
                problem(c, "schema", -1,
                        "%s: its tracking triggers are missing or out of date, so changes may not "
                        "be logged; run SELECT ledger_exec('')",
                        name);
            sqlite3_free(err);
        }
        sqlite3_finalize(st);
    }
}

int ledger_check_db(ledger *L, sqlite3 *snapshot, sqlite3_int64 prefix, char **json, char **err) {
    *json = NULL;
    sqlite3_int64 count;
    /* Confirm the ledger exists without changing the writer's cached configuration. */
    int rc = ledger_leaves(L, &count, err);
    if (rc != SQLITE_OK)
        return rc;
    chk c;
    memset(&c, 0, sizeof c);
    c.L = L;
    ledger_log_open(&c.g, L, 0); /* erasable comes from INIT */
    c.snapshot = snapshot;
    c.prefix = prefix;
    rc = sqlite3_open(":memory:", &c.s);
    if (rc == SQLITE_OK)
        rc = sqlite3_set_authorizer(c.s, NULL,
                                    NULL); /* scratch may have inherited auto-extensions */
    if (rc == SQLITE_OK)
        rc = sqlite3_db_config(c.s, SQLITE_DBCONFIG_TRUSTED_SCHEMA, 0, NULL);
    if (rc == SQLITE_OK)
        rc =
            sexec(&c, "ATTACH ':memory:' AS chk;"
                      "CREATE TABLE chk.problems(kind TEXT, seq INTEGER, detail TEXT);"
                      "CREATE TABLE chk.tables(tbl INTEGER PRIMARY KEY, name TEXT, active INT, "
                      "seq INT, sql TEXT);"
                      "CREATE TABLE chk.registry(tbl, name, active);"
                      "CREATE TABLE chk.names(name TEXT PRIMARY KEY COLLATE NOCASE, tbl INT);"
                      "CREATE TABLE chk.claimed(name, tbl);"
                      "CREATE TABLE chk.logged_schema(type TEXT, name TEXT, sql TEXT, seq INTEGER, "
                      "PRIMARY KEY(type,name)) WITHOUT ROWID;"
                      "CREATE TABLE chk.want(k BLOB PRIMARY KEY, r BLOB, d TEXT);"
                      "CREATE TABLE chk.have(k BLOB PRIMARY KEY, r BLOB, d TEXT);"
                      "CREATE TABLE chk.unknown(k BLOB PRIMARY KEY) WITHOUT ROWID;"
                      "CREATE TABLE chk.erasures(tbl INTEGER, key BLOB, seq INTEGER, "
                      "PRIMARY KEY(tbl,key,seq)) WITHOUT ROWID;");
    if (rc == SQLITE_OK)
        rc = collect_erasures(&c, -1);
    if (rc == SQLITE_OK) {
        sqlite3_int64 leaves = pass_log(&c);
        if (leaves == 0)
            problem(&c, "config", 0, "entry 0 is missing");
        if (c.g.erasable && !c.g.vault)
            problem(&c, "vault", -1, "erasable ledger has no readable vault");
        pass_registry(&c);
        pass_tree(&c, (uint64_t)leaves);
        pass_schema(&c);
        pass_tables(&c);
        if (c.problems > MAX_PROBLEMS) {
            int more = c.problems - MAX_PROBLEMS;
            c.problems = 0;
            problem(&c, "check", -1, "%d more problems not listed", more);
        }
        sqlite3_stmt *st;
        rc = sqlite3_prepare_v2(c.s,
                                "SELECT json_group_array(json_object('check', kind, 'seq', seq, "
                                "'detail', detail)) FROM (SELECT * FROM chk.problems ORDER BY "
                                "rowid)",
                                -1, &st, NULL);
        if (rc == SQLITE_OK && sqlite3_step(st) == SQLITE_ROW)
            *json = sqlite3_mprintf("%s", sqlite3_column_text(st, 0));
        else
            rc = SQLITE_ERROR;
        sqlite3_finalize(st);
    }
    if (rc == SQLITE_OK && !*json)
        rc = SQLITE_NOMEM;
    if (rc != SQLITE_OK && !*err)
        *err = sqlite3_mprintf("ledger: check failed: %s",
                               c.s ? sqlite3_errmsg(c.s) : "out of memory");
    ledger_log_close(&c.g);
    sqlite3_close(c.s);
    return rc;
}

static void fn_check(sqlite3_context *ctx, int argc, sqlite3_value **argv) {
    ledger *L = sqlite3_user_data(ctx);
    sqlite3 *snapshot = NULL;
    sqlite3_int64 prefix = 0;
    char *err = NULL, *json = NULL;
    int rc = SQLITE_OK;
    if (argc) {
        const char *path = (const char *)sqlite3_value_text(argv[0]);
        if (path && strlen(path) != (size_t)sqlite3_value_bytes(argv[0]))
            path = NULL;
        rc = checkpoint_open(L, path, &snapshot, &prefix, &err);
        if (rc == SQLITE_OK && !prefix) {
            rc = SQLITE_MISMATCH;
            err = sqlite3_mprintf("ledger: checkpoint does not match a receipt");
        }
    }
    if (rc == SQLITE_OK)
        rc = ledger_check_db(L, snapshot, prefix, &json, &err);
    sqlite3_close(snapshot);
    if (rc == SQLITE_OK)
        sqlite3_result_text(ctx, json, -1, sqlite3_free);
    else
        ledger_result_error(ctx, rc, err);
}

/* ---- ledger_rewind(seq, reason) (DESIGN.md, "Rewind") ---- */

static int rfail(char **err, int rc, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    char *msg = sqlite3_vmprintf(fmt, ap);
    va_end(ap);
    *err = sqlite3_mprintf("ledger: %s", msg ? msg : "out of memory");
    sqlite3_free(msg);
    return rc;
}

/* Undoes one row change by writing through the table, so the tracking triggers log the
 * write. The write must find the row exactly as the change left it; if it doesn't, the
 * table was changed without being logged. */
static int undo(ledger *L, const ledger_table *t, const rowent *r, sqlite3_int64 seq, char **err) {
    int nv = r->op == LEDGER_INSERT ? r->nb : r->na, n = 0, ok = 1;
    int *idx = sqlite3_malloc64(sizeof *idx * (size_t)(t->ncols + 1));
    codec_value *v = sqlite3_malloc64(sizeof *v * (size_t)(2 * t->ncols + t->nkey + 1));
    sqlite3_str *s = sqlite3_str_new(NULL);
    if (!idx || !v) {
        ok = 0;
    } else if (r->op == LEDGER_UPDATE) {
        for (int i = 0; i < t->ncols; i++)
            if (ledger_mask_bit(&r->mask, i))
                idx[n++] = i;
        ok = n == nv && mask_bits(&r->mask) == n && r->nkey == t->nkey;
    } else {
        ok = nv == t->ncols && r->nkey == t->nkey;
    }
    if (ok && r->op == LEDGER_INSERT) { /* delete the row the INSERT made */
        sqlite3_str_appendf(s, "DELETE FROM main.\"%w\"", t->name);
        for (int i = 0; i < t->ncols; i++) {
            sqlite3_str_appendf(s, "%s\"%w\" IS ?%d", i ? " AND " : " WHERE ", t->cols[i], i + 1);
            v[i] = r->b[i];
        }
        n = t->ncols;
    } else if (ok && r->op == LEDGER_DELETE) { /* put the deleted row back */
        sqlite3_str_appendf(s, "INSERT OR ABORT INTO main.\"%w\"(", t->name);
        for (int i = 0; i < t->ncols; i++)
            sqlite3_str_appendf(s, "%s\"%w\"", i ? ", " : "", t->cols[i]);
        sqlite3_str_appendf(s, ") VALUES (");
        for (int i = 0; i < t->ncols; i++) {
            sqlite3_str_appendf(s, "%s?%d", i ? ", " : "", i + 1);
            v[i] = r->a[i];
        }
        sqlite3_str_appendf(s, ")");
        n = t->ncols;
    } else if (ok) { /* write the old values back, finding the row by its new key */
        sqlite3_str_appendf(s, "UPDATE OR ABORT main.\"%w\" SET ", t->name);
        for (int k = 0; k < n; k++) {
            sqlite3_str_appendf(s, "%s\"%w\" = ?%d", k ? ", " : "", t->cols[idx[k]], k + 1);
            v[k] = r->a[k];
        }
        for (int k = 0; k < t->nkey; k++) {
            v[n + k] = r->key[k];
            for (int j = 0; j < n; j++)
                if (idx[j] == t->key[k])
                    v[n + k] = r->b[j];
            sqlite3_str_appendf(s, "%s\"%w\" IS ?%d", k ? " AND " : " WHERE ", t->cols[t->key[k]],
                                n + k + 1);
        }
        for (int k = 0; k < n; k++) {
            sqlite3_str_appendf(s, " AND \"%w\" IS ?%d", t->cols[idx[k]], n + t->nkey + k + 1);
            v[n + t->nkey + k] = r->b[k];
        }
        n = 2 * n + t->nkey;
    }
    char *sql = sqlite3_str_finish(s);
    int rc = !ok ? rfail(err, SQLITE_CORRUPT, "entry %lld doesn't fit table %s; run ledger_check()",
                         seq, t->name)
             : !sql ? SQLITE_NOMEM
                    : run_change(L->db, sql, v, n, NULL, 0);
    if (rc == SQLITE_OK && sqlite3_changes(L->db) != 1)
        rc = rfail(err, SQLITE_CONSTRAINT,
                   "can't undo entry %lld: the row in %s isn't as the log left it, so it was "
                   "changed without being logged; run ledger_check()",
                   seq, t->name);
    else if (rc != SQLITE_OK && !*err)
        rc = rfail(err, rc, "can't undo entry %lld in %s: %s", seq, t->name, sqlite3_errmsg(L->db));
    sqlite3_free(sql);
    sqlite3_free(idx);
    sqlite3_free(v);
    return rc;
}

/* The tracked table tbl, described as it is now. */
static int describe_tbl(ledger *L, sqlite3_int64 tbl, ledger_table *t, char **err) {
    sqlite3_stmt *st;
    char *name = NULL;
    memset(t, 0, sizeof *t);
    if (sqlite3_prepare_v2(L->db,
                           "SELECT name FROM main._ledger_tables WHERE tbl = ?1 AND active = 1", -1,
                           &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, tbl);
        if (sqlite3_step(st) == SQLITE_ROW)
            name = sqlite3_mprintf("%s", sqlite3_column_text(st, 0));
        sqlite3_finalize(st);
    }
    int rc = name ? table_describe(L->db, name, t, err)
                  : rfail(err, SQLITE_CORRUPT, "table %lld isn't tracked; run ledger_check()", tbl);
    /* Other triggers would also write when the changes are undone (ISSUES R2). */
    char *q = sqlite3_mprintf(
        "SELECT name FROM main.sqlite_schema WHERE type = 'trigger' AND tbl_name = ?1 COLLATE "
        "NOCASE AND name NOT LIKE '\\_ledger\\_%lld\\_%%' ESCAPE '\\' UNION ALL SELECT name FROM "
        "temp.sqlite_schema WHERE type = 'trigger' AND tbl_name = ?1 COLLATE NOCASE",
        tbl);
    if (rc == SQLITE_OK)
        rc = q ? sqlite3_prepare_v2(L->db, q, -1, &st, NULL) : SQLITE_NOMEM;
    if (rc == SQLITE_OK) {
        sqlite3_bind_text(st, 1, name, -1, SQLITE_STATIC);
        if (sqlite3_step(st) == SQLITE_ROW)
            rc = rfail(err, SQLITE_CONSTRAINT,
                       "can't rewind %s: its trigger %s would run on the undo writes; drop it, "
                       "rewind, then create it again",
                       name, sqlite3_column_text(st, 0));
        sqlite3_finalize(st);
    }
    sqlite3_free(q);
    sqlite3_free(name);
    return rc;
}

/* A SCHEMA entry that changes the columns of, or drops, a table that is or was tracked
 * blocks a rewind; other schema changes don't (ISSUES R1). Returns that table's name. */
static char *schema_blocks(ledger *L, const codec_item *it, size_t n) {
    char *hit = NULL;
    sqlite3_stmt *st;
    if (n < 4 || it[3].kind != CI_ARRAY ||
        sqlite3_prepare_v2(L->db, "SELECT 1 FROM main._ledger_names WHERE name = ?1", -1, &st,
                           NULL) != SQLITE_OK)
        return sqlite3_mprintf("?");
    size_t j = 4;
    for (size_t k = 0; !hit && k < it[3].count && j < n; k++, j = next(it, n, j)) {
        int ok = it[j].kind == CI_ARRAY && it[j].count >= 4;
        char *type = text_at(it, n, j + 1, &ok), *name = text_at(it, n, j + 2, &ok);
        char *old_sql = text_at(it, n, j + 3, &ok), *new_sql = text_at(it, n, j + 4, &ok);
        int renamed = it[j].count == 5;
        if (!ok || !type || !name) {
            hit = sqlite3_mprintf("?");
        } else if (!strcmp(type, "table") && old_sql && (!new_sql || !renamed)) {
            sqlite3_bind_text(st, 1, name, -1, SQLITE_STATIC);
            if (sqlite3_step(st) == SQLITE_ROW)
                hit = sqlite3_mprintf("%s", name);
            sqlite3_reset(st);
        }
        sqlite3_free(type);
        sqlite3_free(name);
        sqlite3_free(old_sql);
        sqlite3_free(new_sql);
    }
    sqlite3_finalize(st);
    return hit;
}

/* Undoes entries size-1 down to target+1, then appends REWIND. *undone counts row changes. */
static int rewind_log(chk *c, sqlite3_int64 target, const char *reason, sqlite3_int64 *undone,
                      char **err) {
    ledger *L = c->L;
    sqlite3_int64 size, cur = -1;
    int rc = schema_sync(L, NULL, 1, err); /* DDL made elsewhere is logged, and then blocks */
    if (rc == SQLITE_OK)
        rc = ledger_leaves(L, &size, err);
    if (rc != SQLITE_OK)
        return rc;
    if (target < 0 || target >= size)
        return rfail(err, SQLITE_RANGE, "seq must be from 0 to %lld", size - 1);
    /* Only to a state that existed: the end of a transaction (ISSUES R7). */
    sqlite3_stmt *st;
    rc = sqlite3_prepare_v2(L->db,
                            "SELECT substr(entry, 1, 2) = x'8208' FROM main._ledger "
                            "WHERE seq = ?1",
                            -1, &st, NULL);
    if (rc != SQLITE_OK)
        return rc;
    sqlite3_bind_int64(st, 1, target + 1);
    int boundary =
        target == size - 1 || (sqlite3_step(st) == SQLITE_ROW && sqlite3_column_int(st, 0));
    sqlite3_finalize(st);
    if (!boundary)
        return rfail(err, SQLITE_RANGE,
                     "entry %lld is inside a transaction; rewind to the last entry of one (the "
                     "entry before a TXN)",
                     target);
    uint8_t acc[MMR_MAX * MMR_HASH];
    int np = ledger_accumulator(L, size, acc);
    if (np < 0)
        return rfail(err, SQLITE_CORRUPT,
                     "a tree node is missing or malformed; run ledger_check()");
    rc = sqlite3_prepare_v2(L->db, "SELECT entry FROM main._ledger WHERE seq = ?1", -1, &st, NULL);
    ledger_table t;
    memset(&t, 0, sizeof t);
    for (sqlite3_int64 seq = size - 1; rc == SQLITE_OK && seq > target; seq--) {
        sqlite3_bind_int64(st, 1, seq);
        size_t n =
            sqlite3_step(st) == SQLITE_ROW
                ? ledger_log_decode(&c->g, sqlite3_column_blob(st, 0), sqlite3_column_bytes(st, 0))
                : 0;
        sqlite3_reset(st); /* nothing stays open while the undo writes */
        sqlite3_int64 type = -1;
        if (!n || c->g.it[0].kind != CI_ARRAY || !int_at(c->g.it, n, 1, &type))
            type = -1;
        rowent r;
        switch (type) {
        case LEDGER_TXN:
        case LEDGER_REWIND: /* its row changes are undone like any others */
        case LEDGER_ERASE:  /* the erased changes themselves can't be undone */
            break;
        case LEDGER_CHECKPOINT: {
            size_t unused;
            if (!codec_entry_shape(c->g.it, n, &unused))
                rc = rfail(err, SQLITE_CORRUPT,
                           "entry %lld is an invalid checkpoint; run ledger_check()", seq);
            break;
        }
        case LEDGER_INSERT:
        case LEDGER_UPDATE:
        case LEDGER_DELETE:
            if (!parse_row(c, seq, c->g.it, n, &r)) {
                rc = rfail(err, SQLITE_CORRUPT,
                           c->g.erasable
                               ? "can't undo entry %lld: its row data was erased or is "
                                 "damaged (run ledger_check())"
                               : "can't undo entry %lld: it is damaged; run ledger_check()",
                           seq);
                break;
            }
            if (r.erased) {
                ledger_row_free(&r);
                rc = rfail(err, SQLITE_CORRUPT, "can't undo entry %lld: its row data was erased",
                           seq);
                break;
            }
            if (r.tbl != cur) {
                table_free(&t);
                cur = r.tbl;
                rc = describe_tbl(L, r.tbl, &t, err);
            }
            if (rc == SQLITE_OK)
                rc = undo(L, &t, &r, seq, err);
            ledger_row_free(&r);
            ++*undone;
            break;
        case LEDGER_SCHEMA: {
            char *name = schema_blocks(L, c->g.it, n);
            /* ponytail: refused; replaying the DDL backwards is not attempted */
            if (name)
                rc = rfail(err, SQLITE_ERROR,
                           "can't rewind past entry %lld, a schema change that alters or drops "
                           "%s: rewinding across those isn't supported",
                           seq, name);
            sqlite3_free(name);
            break;
        }
        case LEDGER_TRACK:
        case LEDGER_UNTRACK:
            rc = rfail(err, SQLITE_ERROR,
                       "can't rewind past entry %lld, a tracking change: rewinding across those "
                       "isn't supported",
                       seq);
            break;
        default:
            rc = rfail(err, SQLITE_CORRUPT, "entry %lld isn't a valid entry; run ledger_check()",
                       seq);
        }
    }
    sqlite3_finalize(st);
    table_free(&t);
    if (rc != SQLITE_OK)
        return rc;
    size_t len = codec_rewind(target, size, acc, (size_t)np * MMR_HASH, reason, NULL, 0);
    uint8_t *b = len ? sqlite3_malloc64(len) : NULL;
    if (!b)
        return SQLITE_NOMEM;
    codec_rewind(target, size, acc, (size_t)np * MMR_HASH, reason, b, len);
    rc = ledger_append(L, b, len, NULL, err);
    sqlite3_free(b);
    return rc;
}

static void fn_rewind(sqlite3_context *ctx, int argc, sqlite3_value **argv) {
    (void)argc;
    ledger *L = sqlite3_user_data(ctx);
    char *err = NULL;
    if (sqlite3_value_type(argv[0]) != SQLITE_INTEGER) {
        ledger_result_error(ctx, SQLITE_MISUSE, sqlite3_mprintf("ledger: seq must be an integer"));
        return;
    }
    if (L->ddl) {
        ledger_result_error(ctx, SQLITE_MISUSE,
                            sqlite3_mprintf("ledger: can't run inside ledger_exec"));
        return;
    }
    int rc = ledger_config(L, &err);
    if (rc != SQLITE_OK) {
        ledger_result_error(ctx, rc, err);
        return;
    }
    chk c;
    memset(&c, 0, sizeof c);
    c.L = L;
    c.replaying = 1; /* parse_row reports nothing */
    rc = ledger_log_open(&c.g, L, L->erasable);
    if (rc == SQLITE_OK && c.g.erasable)
        rc = sqlite3_open(":memory:", &c.s);
    if (rc == SQLITE_OK && c.g.erasable)
        rc = sqlite3_set_authorizer(c.s, NULL, NULL);
    if (rc == SQLITE_OK && c.g.erasable)
        rc = sexec(&c, "ATTACH ':memory:' AS chk;"
                       "CREATE TABLE chk.erasures(tbl INTEGER, key BLOB, seq INTEGER, "
                       "PRIMARY KEY(tbl,key,seq)) WITHOUT ROWID");
    if (rc == SQLITE_OK && c.g.erasable)
        rc = collect_erasures(&c, sqlite3_value_int64(argv[0]));
    /* Undoing a cascade re-inserts children before their parent: check foreign keys at the
     * end. Turning the pragma off again would forget violations, so it is left on inside the
     * caller's transaction; COMMIT turns it off. */
    sqlite3_stmt *st;
    int deferred = 0;
    if (rc == SQLITE_OK &&
        sqlite3_prepare_v2(L->db, "PRAGMA defer_foreign_keys", -1, &st, NULL) == SQLITE_OK) {
        deferred = sqlite3_step(st) == SQLITE_ROW && sqlite3_column_int(st, 0);
        sqlite3_finalize(st);
    }
    sqlite3_int64 undone = 0;
    L->ddl = LEDGER_DDL_INTERNAL;
    if (rc == SQLITE_OK)
        rc = sqlite3_exec(L->db, "SAVEPOINT ledger_rewind", NULL, NULL, &err);
    if (rc == SQLITE_OK) {
        rc = sqlite3_exec(L->db, "PRAGMA defer_foreign_keys = ON", NULL, NULL, &err);
        if (rc == SQLITE_OK)
            rc = rewind_log(&c, sqlite3_value_int64(argv[0]),
                            (const char *)sqlite3_value_text(argv[1]), &undone, &err);
        if (rc == SQLITE_OK && sqlite3_exec(L->db, "RELEASE ledger_rewind", NULL, NULL, NULL)) {
            rc = sqlite3_extended_errcode(L->db); /* a foreign key the result breaks */
            err = sqlite3_mprintf("ledger: can't rewind: %s", sqlite3_errmsg(L->db));
        }
        if (rc != SQLITE_OK) {
            sqlite3_exec(L->db, "ROLLBACK TO ledger_rewind; RELEASE ledger_rewind", NULL, NULL,
                         NULL);
            if (!deferred)
                sqlite3_exec(L->db, "PRAGMA defer_foreign_keys = OFF", NULL, NULL, NULL);
        }
    }
    L->ddl = 0;
    ledger_log_close(&c.g);
    sqlite3_close(c.s);
    if (rc != SQLITE_OK)
        ledger_result_error(ctx, rc, err);
    else
        sqlite3_result_int64(ctx, undone);
}

int check_register(sqlite3 *db, ledger *L) {
    int rc = sqlite3_create_function(db, "ledger_check", 0, SQLITE_UTF8 | SQLITE_DIRECTONLY, L,
                                     fn_check, NULL, NULL);
    if (rc == SQLITE_OK)
        rc = sqlite3_create_function(db, "ledger_check", 1, SQLITE_UTF8 | SQLITE_DIRECTONLY, L,
                                     fn_check, NULL, NULL);
    if (rc == SQLITE_OK)
        rc = sqlite3_create_function(db, "ledger_rewind", 2, SQLITE_UTF8 | SQLITE_DIRECTONLY, L,
                                     fn_rewind, NULL, NULL);
    return rc;
}
