/* Erasable payloads and verified VACUUM INTO snapshots. */
#include <limits.h>
#include <stdarg.h>
#include <string.h>

#include "ledger_int.h"
#include "mmr.h"
#include "sha-256.h"
SQLITE_EXTENSION_INIT3

static int fail(char **err, int rc, const char *fmt, ...) {
    if (!*err) {
        va_list ap;
        va_start(ap, fmt);
        char *msg = sqlite3_vmprintf(fmt, ap);
        va_end(ap);
        *err = sqlite3_mprintf("ledger: %s", msg ? msg : "out of memory");
        sqlite3_free(msg);
    }
    return rc;
}

static int idle(ledger *L) {
    int active = 0;
    for (sqlite3_stmt *st = sqlite3_next_stmt(L->db, NULL); st; st = sqlite3_next_stmt(L->db, st))
        if (sqlite3_stmt_busy(st) && ++active > 1)
            return 0;
    return !L->ddl;
}

static int command(sqlite3 *db, const char *sql, char **err) {
    return sqlite3_exec(db, sql, NULL, NULL, err);
}

static codec_item *entry_items(const void *entry, size_t len, size_t *n) {
    *n = codec_items(entry, len, NULL, 0);
    codec_item *items = *n ? sqlite3_malloc64(*n * sizeof *items) : NULL;
    if (items && codec_items(entry, len, items, *n) != *n) {
        sqlite3_free(items);
        return NULL;
    }
    return items;
}

int recovery_key_blob(const codec_value *v, size_t n, uint8_t **out, size_t *len) {
    *len = codec_key(v, n, NULL, 0);
    *out = *len ? sqlite3_malloc64(*len) : NULL;
    if (!*out)
        return SQLITE_NOMEM;
    if (codec_key(v, n, *out, *len) != *len) {
        sqlite3_free(*out);
        *out = NULL;
        return SQLITE_ERROR;
    }
    return SQLITE_OK;
}

static int lookup_table(ledger *L, sqlite3_value *arg, sqlite3_int64 *id, char **name, char **err) {
    sqlite3_stmt *st = NULL;
    int by_id = sqlite3_value_type(arg) == SQLITE_INTEGER;
    int rc = sqlite3_prepare_v2(
        L->db,
        by_id ? "SELECT tbl,name FROM main._ledger_tables WHERE tbl=?1"
              : "SELECT tbl,name FROM main._ledger_tables WHERE name=?1 COLLATE NOCASE "
                "ORDER BY active DESC,tbl DESC LIMIT 1",
        -1, &st, NULL);
    if (rc == SQLITE_OK)
        rc = sqlite3_bind_value(st, 1, arg);
    if (rc == SQLITE_OK) {
        rc = sqlite3_step(st);
        if (rc == SQLITE_ROW) {
            *id = sqlite3_column_int64(st, 0);
            *name = sqlite3_mprintf("%s", sqlite3_column_text(st, 1));
            rc = *name ? SQLITE_OK : SQLITE_NOMEM;
        } else if (rc == SQLITE_DONE) {
            rc = fail(err, SQLITE_NOTFOUND, "table has no tracking history");
        }
    }
    sqlite3_finalize(st);
    return rc;
}

/* Archived tables may no longer have a live definition. Learn the key width from
 * the first recorded change for this tracking generation. */
static int key_width(ledger *L, sqlite3_int64 tbl, const char *name) {
    sqlite3_stmt *st = NULL;
    int width = 0;
    if (sqlite3_prepare_v2(L->db, "SELECT active FROM main._ledger_tables WHERE tbl=?1", -1, &st,
                           NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, tbl);
        if (sqlite3_step(st) == SQLITE_ROW && sqlite3_column_int(st, 0)) {
            ledger_table t;
            char *err = NULL;
            if (table_describe(L->db, name, &t, &err) == SQLITE_OK)
                width = t.nkey;
            sqlite3_free(err);
            table_free(&t);
        }
    }
    sqlite3_finalize(st);
    if (width)
        return width;
    if (sqlite3_prepare_v2(L->db,
                           "SELECT entry FROM main._ledger WHERE "
                           "substr(entry,1,2) IN (x'8401',x'8403') ORDER BY seq",
                           -1, &st, NULL) != SQLITE_OK)
        return 0;
    while (!width && sqlite3_step(st) == SQLITE_ROW) {
        size_t n = 0;
        codec_item *it =
            entry_items(sqlite3_column_blob(st, 0), (size_t)sqlite3_column_bytes(st, 0), &n);
        if (it && n > 3 && it[2].kind == CI_VALUE && it[2].v.type == CV_INT && it[2].v.i == tbl &&
            codec_key_items(it, n, 3))
            width = (int)it[3].count;
        sqlite3_free(it);
    }
    sqlite3_finalize(st);
    return width;
}

static int same_key(const codec_item *it, size_t n, size_t pos, const codec_value *key, size_t nk) {
    if (!codec_key_items(it, n, pos) || it[pos].count != nk)
        return 0;
    for (size_t i = 0; i < nk; i++)
        if (!codec_same(&it[pos + i + 1].v, key + i))
            return 0;
    return 1;
}

/* Query cursors only need this lookup for a missing vault payload. Integrity
 * checks and rewind precompute a key index for their bulk scans. */
int recovery_has_erase(ledger *L, sqlite3_int64 seq, const ledger_row *r, int *found) {
    *found = 0;
    sqlite3_stmt *st = NULL;
    int rc = sqlite3_prepare_v2(L->db,
                                "SELECT entry FROM main._ledger "
                                "WHERE seq>?1 AND substr(entry,1,2)=x'8409'",
                                -1, &st, NULL);
    if (rc == SQLITE_OK)
        rc = sqlite3_bind_int64(st, 1, seq);
    while (rc == SQLITE_OK && !*found) {
        int step = sqlite3_step(st);
        if (step != SQLITE_ROW) {
            rc = step == SQLITE_DONE ? SQLITE_OK : step;
            break;
        }
        size_t n, unused;
        codec_item *it =
            entry_items(sqlite3_column_blob(st, 0), (size_t)sqlite3_column_bytes(st, 0), &n);
        if (it && codec_entry_shape(it, n, &unused) && it[2].v.i == r->tbl)
            *found = same_key(it, n, 3, r->key, (size_t)r->nkey) ||
                     (r->new_key && same_key(it, n, 3, r->new_key, (size_t)r->nkey));
        sqlite3_free(it);
    }
    sqlite3_finalize(st);
    return rc;
}

static int erase_rows(ledger *L, sqlite3_int64 tbl, const codec_value *key, size_t nk,
                      sqlite3_int64 *removed, char **err) {
    uint8_t *kb = NULL;
    size_t kn = 0;
    int rc = recovery_key_blob(key, nk, &kb, &kn);
    sqlite3_stmt *st = NULL;
    if (rc == SQLITE_OK)
        rc = sqlite3_prepare_v2(
            L->db,
            L->row_index ? "SELECT l.seq,l.entry FROM main._ledger_rowidx r "
                           "JOIN main._ledger_vault v USING(seq) JOIN main._ledger l USING(seq) "
                           "WHERE r.tbl=?1 AND r.key=?2 ORDER BY r.seq"
                         : "SELECT l.seq,l.entry FROM main._ledger_vault v "
                           "JOIN main._ledger l USING(seq) ORDER BY v.seq",
            -1, &st, NULL);
    if (rc == SQLITE_OK && L->row_index)
        rc = sqlite3_bind_int64(st, 1, tbl);
    if (rc == SQLITE_OK && L->row_index)
        rc = sqlite3_bind_blob64(st, 2, kb, kn, SQLITE_STATIC);
    /* Collect seqs before deleting: changing a table underneath its scan can skip rows. */
    sqlite3_int64 *ids = NULL;
    size_t count = 0, cap = 0;
    while (rc == SQLITE_OK) {
        int step = sqlite3_step(st);
        if (step != SQLITE_ROW) {
            rc = step == SQLITE_DONE ? SQLITE_OK : step;
            break;
        }
        size_t n, commitment;
        codec_item *it =
            entry_items(sqlite3_column_blob(st, 1), (size_t)sqlite3_column_bytes(st, 1), &n);
        if (!it || !codec_entry_shape(it, n, &commitment) || commitment == SIZE_MAX) {
            rc = fail(err, SQLITE_CORRUPT, "invalid row commitment; run ledger_check()");
        } else if (it[2].v.i == tbl && (same_key(it, n, 3, key, nk) ||
                                        (it[1].v.i == LEDGER_UPDATE &&
                                         same_key(it, n, codec_field(it, n, 5), key, nk)))) {
            if (count == cap) {
                cap = cap ? cap * 2 : 16;
                sqlite3_int64 *grown = sqlite3_realloc64(ids, cap * sizeof *ids);
                if (grown)
                    ids = grown;
                else
                    rc = SQLITE_NOMEM;
            }
            if (rc == SQLITE_OK)
                ids[count++] = sqlite3_column_int64(st, 0);
        }
        sqlite3_free(it);
    }
    sqlite3_finalize(st);
    sqlite3_free(kb);
    for (size_t i = 0; rc == SQLITE_OK && i < count; i++)
        rc = ledger_write(L, "DELETE FROM main._ledger_vault WHERE seq=?1", 1, &ids[i], NULL, NULL);
    sqlite3_free(ids);
    *removed = (sqlite3_int64)count;
    return rc;
}

static void fn_erase(sqlite3_context *ctx, int argc, sqlite3_value **a) {
    (void)argc;
    ledger *L = sqlite3_user_data(ctx);
    char *err = NULL, *name = NULL;
    sqlite3_int64 tbl = 0, removed = 0;
    int rc = idle(L)
                 ? ledger_config(L, &err)
                 : fail(&err, SQLITE_MISUSE, "ledger_erase requires other statements to finish");
    if (rc == SQLITE_OK && !L->erasable)
        rc = fail(&err, SQLITE_MISUSE, "ledger is not erasable");
    if (rc == SQLITE_OK)
        rc = command(L->db, "SAVEPOINT ledger_erase", &err);
    int opened = rc == SQLITE_OK;
    if (rc == SQLITE_OK)
        rc = schema_check(L, &err);
    if (rc == SQLITE_OK)
        rc = lookup_table(L, a[0], &tbl, &name, &err);
    codec_value scalar, *v = &scalar;
    codec_item *items = NULL;
    size_t nkey = 1;
    if (rc == SQLITE_OK) {
        int width = key_width(L, tbl, name);
        if (width > 1) {
            size_t n;
            if (sqlite3_value_type(a[1]) == SQLITE_BLOB)
                items =
                    entry_items(sqlite3_value_blob(a[1]), (size_t)sqlite3_value_bytes(a[1]), &n);
            if (!items || !codec_key_items(items, n, 0) || items[0].count != (size_t)width)
                rc = fail(&err, SQLITE_MISMATCH, "composite key requires a canonical CBOR array");
            else {
                nkey = items[0].count;
                v = sqlite3_malloc64(nkey * sizeof *v);
                if (!v)
                    rc = SQLITE_NOMEM;
                else
                    for (size_t i = 0; i < nkey; i++)
                        v[i] = items[1 + i].v;
            }
        } else {
            ledger_value(a[1], v);
            if (v->type == CV_NULL)
                rc = fail(&err, SQLITE_MISMATCH, "primary key cannot be NULL");
        }
    }
    if (rc == SQLITE_OK)
        rc = erase_rows(L, tbl, v, nkey, &removed, &err);
    if (rc == SQLITE_OK) {
        const char *reason = (const char *)sqlite3_value_text(a[2]);
        size_t len = codec_erase(tbl, v, nkey, reason, NULL, 0);
        uint8_t *entry = len ? sqlite3_malloc64(len) : NULL;
        rc = !entry ? SQLITE_NOMEM
             : codec_erase(tbl, v, nkey, reason, entry, len) != len
                 ? SQLITE_ERROR
                 : ledger_append(L, entry, len, NULL, &err);
        sqlite3_free(entry);
    }
    if (rc == SQLITE_OK)
        rc = command(L->db, "RELEASE ledger_erase", &err);
    if (opened && rc != SQLITE_OK)
        command(L->db, "ROLLBACK TO ledger_erase; RELEASE ledger_erase", NULL);
    if (v != &scalar)
        sqlite3_free(v);
    sqlite3_free(items);
    sqlite3_free(name);
    if (rc == SQLITE_OK)
        sqlite3_result_int64(ctx, removed);
    else {
        fail(&err, rc, "%s", sqlite3_errmsg(L->db));
        ledger_result_error(ctx, rc, err);
    }
}

/* Hash a standalone snapshot via the same VFS used by SQLite. For replay, keep
 * the exact verified bytes so a later path replacement or journal cannot change them. */
static int snapshot_bytes(const char *path, uint8_t hash[32], uint8_t **image,
                          sqlite3_int64 *length, char **err) {
    if (!path || path[0] != '/')
        return fail(err, SQLITE_MISUSE, "checkpoint requires an absolute path");
    sqlite3_vfs *vfs = sqlite3_vfs_find(NULL);
    sqlite3_file *file = vfs ? sqlite3_malloc64((sqlite3_uint64)vfs->szOsFile) : NULL;
    if (!file)
        return fail(err, SQLITE_NOMEM, "could not allocate a checkpoint reader");
    memset(file, 0, (size_t)vfs->szOsFile);
    int flags = SQLITE_OPEN_READONLY | SQLITE_OPEN_MAIN_DB;
    int actual_flags = 0;
    int rc = vfs->xOpen(vfs, path, file, flags, &actual_flags);
    sqlite3_int64 size = 0;
    if (rc == SQLITE_OK)
        rc = file->pMethods->xFileSize(file, &size);
    if (rc == SQLITE_OK && image) {
        if (size <= 0 || size > INT_MAX)
            rc = fail(err, SQLITE_TOOBIG, "checkpoint is too large for in-memory replay");
        else {
            *image = sqlite3_malloc64((sqlite3_uint64)size);
            if (!*image)
                rc = SQLITE_NOMEM;
        }
    }
    struct Sha_256 sha;
    sha_256_init(&sha, hash);
    uint8_t buffer[8192];
    for (sqlite3_int64 pos = 0; rc == SQLITE_OK && pos < size;) {
        int n = size - pos > (sqlite3_int64)sizeof buffer ? (int)sizeof buffer : (int)(size - pos);
        uint8_t *ptr = image ? *image + pos : buffer;
        rc = file->pMethods->xRead(file, ptr, n, pos);
        if (rc == SQLITE_OK)
            sha_256_write(&sha, ptr, (size_t)n);
        pos += n;
    }
    if (file->pMethods)
        file->pMethods->xClose(file);
    sqlite3_free(file);
    sha_256_close(&sha);
    if (length)
        *length = size;
    return rc == SQLITE_OK ? rc : fail(err, rc, "could not read checkpoint file");
}

static int open_private(sqlite3 **db) {
    int rc = sqlite3_open(":memory:", db);
    if (rc == SQLITE_OK)
        rc = sqlite3_set_authorizer(*db, NULL, NULL);
    if (rc == SQLITE_OK)
        rc = sqlite3_db_config(*db, SQLITE_DBCONFIG_TRUSTED_SCHEMA, 0, NULL);
    return rc;
}

static int image_open(sqlite3 **db, uint8_t **image, sqlite3_int64 bytes, char **err) {
#if !defined(SQLITE_OMIT_DESERIALIZE)
#if !defined(SQLITE_CORE)
    if (!sqlite3_api->deserialize)
        return fail(err, SQLITE_MISUSE, "SQLite was built without checkpoint replay support");
#endif
    int rc = open_private(db);
    if (rc == SQLITE_OK) {
        rc = sqlite3_deserialize(*db, "main", *image, bytes, bytes,
                                 SQLITE_DESERIALIZE_FREEONCLOSE | SQLITE_DESERIALIZE_READONLY);
        *image = NULL;
    }
    return rc == SQLITE_OK ? rc : fail(err, rc, "could not open the verified checkpoint image");
#else
    (void)db;
    (void)image;
    (void)bytes;
    return fail(err, SQLITE_MISUSE, "SQLite was built without checkpoint replay support");
#endif
}

int checkpoint_open(ledger *L, const char *path, sqlite3 **snapshot, sqlite3_int64 *prefix,
                    char **err) {
    uint8_t hash[32] = {0}, *image = NULL;
    sqlite3_int64 bytes = 0;
    *prefix = 0;
    if (snapshot)
        *snapshot = NULL;
    int rc = snapshot_bytes(path, hash, snapshot ? &image : NULL, &bytes, err);
    sqlite3_stmt *st = NULL;
    if (rc == SQLITE_OK)
        rc = sqlite3_prepare_v2(L->db,
                                "SELECT seq,entry FROM main._ledger "
                                "WHERE substr(entry,1,2)=x'840a' ORDER BY seq DESC",
                                -1, &st, NULL);
    while (rc == SQLITE_OK && !*prefix) {
        int step = sqlite3_step(st);
        if (step != SQLITE_ROW) {
            rc = step == SQLITE_DONE ? SQLITE_OK : step;
            break;
        }
        size_t n, unused;
        codec_item *e =
            entry_items(sqlite3_column_blob(st, 1), (size_t)sqlite3_column_bytes(st, 1), &n);
        if (e && codec_entry_shape(e, n, &unused) && !memcmp(e[4].v.p, hash, 32) &&
            e[2].v.i <= sqlite3_column_int64(st, 0)) {
            uint8_t peaks[MMR_HASH * MMR_MAX];
            int np = ledger_accumulator(L, e[2].v.i, peaks);
            if (np > 0 && (size_t)np * MMR_HASH == e[3].v.n && !memcmp(peaks, e[3].v.p, e[3].v.n))
                *prefix = e[2].v.i;
        }
        sqlite3_free(e);
    }
    sqlite3_finalize(st);
    if (rc == SQLITE_OK && *prefix && snapshot) {
        rc = image_open(snapshot, &image, bytes, err);
        if (rc == SQLITE_OK) {
            ledger from = {.db = *snapshot};
            sqlite3_int64 size = 0;
            rc = ledger_leaves(&from, &size, err);
            if (rc == SQLITE_OK && size != *prefix)
                rc = fail(err, SQLITE_CORRUPT, "checkpoint file has a different ledger size");
        }
    }
    sqlite3_free(image);
    if (rc != SQLITE_OK) {
        if (snapshot) {
            sqlite3_close(*snapshot);
            *snapshot = NULL;
        }
        fail(err, rc, "could not verify checkpoint");
    }
    return rc;
}

static int copy_db(ledger *L, sqlite3 **copy, char **err) {
    int rc = open_private(copy);
    sqlite3_backup *backup =
        rc == SQLITE_OK ? sqlite3_backup_init(*copy, "main", L->db, "main") : NULL;
    if (backup) {
        rc = sqlite3_backup_step(backup, -1);
        int finish = sqlite3_backup_finish(backup);
        if (rc == SQLITE_DONE)
            rc = finish;
    } else if (rc == SQLITE_OK) {
        rc = sqlite3_errcode(*copy);
    }
    return rc == SQLITE_OK ? rc : fail(err, rc, "could not copy the checkpoint source");
}

static int vacuum_copy(sqlite3 *copy, const char *path, char **err) {
    sqlite3_stmt *st = NULL;
    int rc = sqlite3_prepare_v2(copy, "VACUUM INTO ?1", -1, &st, NULL);
    if (rc == SQLITE_OK)
        rc = sqlite3_bind_text(st, 1, path, -1, SQLITE_STATIC);
    if (rc == SQLITE_OK)
        rc = sqlite3_step(st);
    if (rc != SQLITE_DONE)
        fail(err, rc, "could not write checkpoint: %s", sqlite3_errmsg(copy));
    sqlite3_finalize(st);
    return rc == SQLITE_DONE ? SQLITE_OK : rc;
}

/* Attest the actual exported bytes. A receipt must never certify rows that did
 * not pass replay against the captured prefix, even if the path changed. */
static int attest_file(const char *path, sqlite3_int64 leaves, const uint8_t *peaks, int np,
                       uint8_t hash[32], char **err) {
    uint8_t *image = NULL;
    sqlite3_int64 bytes = 0, size = 0;
    sqlite3 *db = NULL;
    int rc = snapshot_bytes(path, hash, &image, &bytes, err);
    if (rc == SQLITE_OK)
        rc = image_open(&db, &image, bytes, err);
    sqlite3_free(image);
    ledger file = {.db = db};
    if (rc == SQLITE_OK)
        rc = ledger_leaves(&file, &size, err);
    if (rc == SQLITE_OK) {
        uint8_t actual[MMR_MAX * MMR_HASH];
        if (size != leaves || ledger_accumulator(&file, size, actual) != np ||
            memcmp(peaks, actual, (size_t)np * MMR_HASH) != 0)
            rc = fail(err, SQLITE_CORRUPT, "exported checkpoint has a different ledger prefix");
    }
    char *problems = NULL;
    if (rc == SQLITE_OK)
        rc = ledger_check_db(&file, NULL, 0, &problems, err);
    if (rc == SQLITE_OK && strcmp(problems, "[]") != 0)
        rc = fail(err, SQLITE_CORRUPT, "exported checkpoint failed ledger_check()");
    sqlite3_free(problems);
    sqlite3_close(db);
    return rc;
}

static int write_checkpoint(ledger *L, const char *path, sqlite3_int64 *seq, char **err) {
    sqlite3 *copy = NULL;
    int rc = copy_db(L, &copy, err);
    ledger from = {.db = copy};
    sqlite3_int64 size = 0;
    char *problems = NULL;
    if (rc == SQLITE_OK)
        rc = ledger_config(&from, err);
    if (rc == SQLITE_OK && from.erasable)
        rc = fail(err, SQLITE_MISUSE, "checkpoints are disabled for erasable ledgers");
    if (rc == SQLITE_OK)
        rc = ledger_check_db(&from, NULL, 0, &problems, err);
    if (rc == SQLITE_OK && strcmp(problems, "[]") != 0)
        rc = fail(err, SQLITE_CORRUPT, "checkpoint source failed ledger_check()");
    sqlite3_free(problems);
    if (rc == SQLITE_OK)
        rc = ledger_leaves(&from, &size, err);
    uint8_t peaks[MMR_MAX * MMR_HASH], hash[32];
    int np = rc == SQLITE_OK ? ledger_accumulator(&from, size, peaks) : -1;
    if (rc == SQLITE_OK && np <= 0)
        rc = fail(err, SQLITE_CORRUPT, "checkpoint source has no readable accumulator");
    if (rc == SQLITE_OK)
        rc = vacuum_copy(copy, path, err);
    sqlite3_close(copy);
    if (rc == SQLITE_OK)
        rc = attest_file(path, size, peaks, np, hash, err);
    if (rc == SQLITE_OK)
        rc = command(L->db, "SAVEPOINT ledger_checkpoint", err);
    int opened = rc == SQLITE_OK;
    sqlite3_int64 latest = 0;
    if (rc == SQLITE_OK)
        rc = ledger_leaves(L, &latest, err);
    if (rc == SQLITE_OK) {
        uint8_t live[MMR_MAX * MMR_HASH];
        if (size != latest || ledger_accumulator(L, latest, live) != np ||
            memcmp(live, peaks, (size_t)np * MMR_HASH) != 0)
            rc = fail(err, SQLITE_BUSY,
                      "ledger changed while checkpointing; no receipt was written");
    }
    if (rc == SQLITE_OK) {
        uint8_t entry[MMR_MAX * MMR_HASH + 80];
        size_t len =
            codec_checkpoint(size, peaks, (size_t)np * MMR_HASH, hash, entry, sizeof entry);
        rc = len && len <= sizeof entry ? ledger_append(L, entry, len, seq, err) : SQLITE_ERROR;
    }
    if (rc == SQLITE_OK)
        rc = command(L->db, "RELEASE ledger_checkpoint", err);
    if (opened && rc != SQLITE_OK)
        command(L->db, "ROLLBACK TO ledger_checkpoint; RELEASE ledger_checkpoint", NULL);
    return rc;
}

static const char *path_arg(sqlite3_value *v) {
    const char *s = (const char *)sqlite3_value_text(v);
    return s && s[0] == '/' && strlen(s) == (size_t)sqlite3_value_bytes(v) ? s : NULL;
}

static void fn_checkpoint(sqlite3_context *ctx, int argc, sqlite3_value **a) {
    (void)argc;
    ledger *L = sqlite3_user_data(ctx);
    char *err = NULL;
    sqlite3_int64 seq = 0;
    const char *path = path_arg(a[0]);
    int rc = path && idle(L) && sqlite3_get_autocommit(L->db)
                 ? SQLITE_OK
                 : fail(&err, SQLITE_MISUSE, "checkpoint requires an absolute path and autocommit");
    if (rc == SQLITE_OK)
        rc = ledger_config(L, &err);
    if (rc == SQLITE_OK && L->erasable)
        rc = fail(&err, SQLITE_MISUSE, "checkpoints are disabled for erasable ledgers");
    if (rc == SQLITE_OK)
        rc = write_checkpoint(L, path, &seq, &err);
    if (rc == SQLITE_OK)
        sqlite3_result_int64(ctx, seq);
    else {
        fail(&err, rc, "%s", sqlite3_errmsg(L->db));
        ledger_result_error(ctx, rc, err);
    }
}

static void fn_checkpoint_verify(sqlite3_context *ctx, int argc, sqlite3_value **a) {
    (void)argc;
    char *err = NULL;
    sqlite3_int64 prefix = 0;
    int rc = checkpoint_open(sqlite3_user_data(ctx), path_arg(a[0]), NULL, &prefix, &err);
    if (rc == SQLITE_OK)
        sqlite3_result_int(ctx, prefix > 0);
    else
        ledger_result_error(ctx, rc, err);
}

int recovery_register(sqlite3 *db, ledger *L) {
    int flags = SQLITE_UTF8 | SQLITE_DIRECTONLY;
    int rc = sqlite3_create_function(db, "ledger_erase", 3, flags, L, fn_erase, NULL, NULL);
    if (rc == SQLITE_OK)
        rc = sqlite3_create_function(db, "ledger_checkpoint", 1, flags, L, fn_checkpoint, NULL,
                                     NULL);
    if (rc == SQLITE_OK)
        rc = sqlite3_create_function(db, "ledger_checkpoint_verify", 1, flags, L,
                                     fn_checkpoint_verify, NULL, NULL);
    return rc;
}
