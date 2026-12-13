/*
 * Storage cross-check: append entries through the extension (test build), across
 * committed and rolled-back transactions, then rebuild the tree independently with
 * mmr.c and compare every stored node and every accumulator.
 */
#include <sqlite3.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "../src/mmr.h"
#include "sha-256.h"

#define CHECK(c)                                                                                   \
    do {                                                                                           \
        if (!(c)) {                                                                                \
            fprintf(stderr, "%s:%d: CHECK(%s) failed\n", __FILE__, __LINE__, #c);                  \
            exit(1);                                                                               \
        }                                                                                          \
    } while (0)

#define MAX_LEAVES 600

static uint8_t tree[2 * MAX_LEAVES][MMR_HASH];
static uint64_t tree_n;

static int get(void *ctx, uint64_t idx, uint8_t out[MMR_HASH]) {
    (void)ctx;
    memcpy(out, tree[idx], MMR_HASH);
    return 0;
}

static int app_hook(void *arg) {
    (void)arg;
    return 0;
}

static void exec(sqlite3 *db, const char *sql) {
    char *err = NULL;
    if (sqlite3_exec(db, sql, NULL, NULL, &err) != SQLITE_OK) {
        fprintf(stderr, "%s: %s\n", sql, err);
        exit(1);
    }
}

static sqlite3_int64 one(sqlite3 *db, const char *sql) {
    sqlite3_stmt *st;
    CHECK(sqlite3_prepare_v2(db, sql, -1, &st, NULL) == SQLITE_OK);
    CHECK(sqlite3_step(st) == SQLITE_ROW);
    sqlite3_int64 v = sqlite3_column_int64(st, 0);
    sqlite3_finalize(st);
    return v;
}

int main(int argc, char **argv) {
    CHECK(argc == 2);
    sqlite3 *db;
    char *err = NULL;
    CHECK(sqlite3_open(":memory:", &db) == SQLITE_OK);
    sqlite3_db_config(db, SQLITE_DBCONFIG_ENABLE_LOAD_EXTENSION, 1, NULL);
    if (sqlite3_load_extension(db, argv[1], "sqlite3_ledger_init", &err) != SQLITE_OK) {
        fprintf(stderr, "load: %s\n", err);
        return 1;
    }
    /* Keeps the library loaded while later connections open and close (reloading it
     * trips ASan's odr check). */
    sqlite3 *keep;
    CHECK(sqlite3_open(":memory:", &keep) == SQLITE_OK);
    sqlite3_db_config(keep, SQLITE_DBCONFIG_ENABLE_LOAD_EXTENSION, 1, NULL);
    CHECK(sqlite3_load_extension(keep, argv[1], "sqlite3_ledger_init", NULL) == SQLITE_OK);
    exec(db, "SELECT ledger_init()");

    /* Transactions of 1..8 entries; every fifth is rolled back. */
    srand(7);
    int committed = 0;
    for (int t = 0; one(db, "SELECT ledger_size()") < MAX_LEAVES - 20; t++) {
        exec(db, "BEGIN");
        for (int k = rand() % 8; k >= 0; k--) {
            char sql[64];
            snprintf(sql, sizeof sql, "SELECT ledger_test_append(x'8119%04x')", t & 0xffff);
            exec(db, sql);
        }
        exec(db, t % 5 == 4 ? "ROLLBACK" : "COMMIT");
        committed += t % 5 != 4;
    }

    /* Rebuild the tree from the stored entries alone. */
    sqlite3_stmt *st;
    CHECK(sqlite3_prepare_v2(db, "SELECT seq, entry FROM _ledger ORDER BY seq", -1, &st, NULL) ==
          SQLITE_OK);
    uint64_t leaves = 0;
    int txns = 0;
    sqlite3_int64 now = (sqlite3_int64)time(NULL) * 1000;
    while (sqlite3_step(st) == SQLITE_ROW) {
        CHECK((uint64_t)sqlite3_column_int64(st, 0) == leaves);
        const uint8_t *e = sqlite3_column_blob(st, 1);
        int n = sqlite3_column_bytes(st, 1);
        if (n == 11 && e[0] == 0x82 && e[1] == 0x08 && e[2] == 0x1b) { /* TXN [8, ts] */
            sqlite3_int64 ts = 0;
            for (int k = 3; k < 11; k++)
                ts = (ts << 8) | e[k];
            CHECK(ts > now - 60000 && ts < now + 60000);
            txns++;
        }
        uint8_t digest[MMR_HASH], f[MMR_HASH], out[MMR_MAX * MMR_HASH];
        calc_sha_256(digest, e, (size_t)n);
        mmr_leaf_value(mmr_leaf_index(leaves), "", 0, digest, f);
        int c = mmr_append(tree_n, f, get, NULL, out);
        CHECK(c >= 1);
        memcpy(tree[tree_n], out, (size_t)c * MMR_HASH);
        tree_n += (uint64_t)c;
        leaves++;
    }
    sqlite3_finalize(st);
    CHECK(txns == committed);

    /* Every interior node matches, and no leaf is stored. */
    CHECK(sqlite3_prepare_v2(db, "SELECT idx, hash FROM _ledger_mmr ORDER BY idx", -1, &st, NULL) ==
          SQLITE_OK);
    uint64_t interior = 0;
    while (sqlite3_step(st) == SQLITE_ROW) {
        uint64_t idx = (uint64_t)sqlite3_column_int64(st, 0);
        CHECK(idx < tree_n && mmr_index_height(idx) > 0);
        CHECK(sqlite3_column_bytes(st, 1) == MMR_HASH);
        CHECK(!memcmp(sqlite3_column_blob(st, 1), tree[idx], MMR_HASH));
        interior++;
    }
    sqlite3_finalize(st);
    CHECK(interior == tree_n - leaves);

    /* ledger_peaks(k) is the accumulator of the first k leaves, for every k. */
    CHECK(sqlite3_prepare_v2(db, "SELECT ledger_peaks(?1)", -1, &st, NULL) == SQLITE_OK);
    for (uint64_t k = 0; k <= leaves; k++) {
        uint64_t p[MMR_MAX];
        int n = mmr_peaks(mmr_size(k), p);
        sqlite3_reset(st);
        sqlite3_bind_int64(st, 1, (sqlite3_int64)k);
        CHECK(sqlite3_step(st) == SQLITE_ROW);
        CHECK(sqlite3_column_bytes(st, 0) == n * MMR_HASH);
        const uint8_t *acc = sqlite3_column_blob(st, 0);
        for (int j = 0; j < n; j++)
            CHECK(!memcmp(acc + j * MMR_HASH, tree[p[j]], MMR_HASH));
    }
    sqlite3_finalize(st);

    /* An application commit hook replaces the ledger's: the next logged write fails. */
    static int app_arg;
    sqlite3_commit_hook(db, app_hook, &app_arg);
    CHECK(sqlite3_exec(db, "SELECT ledger_test_append(x'8101')", NULL, NULL, &err) != SQLITE_OK);
    CHECK(err && strstr(err, "commit or rollback hook"));
    sqlite3_free(err);

    CHECK(sqlite3_close(db) == SQLITE_OK);

    /* Fail closed: without the extension, tracked tables and the ledger can't be written. */
    const char *path = "build/test_store.db";
    remove(path);
    CHECK(sqlite3_open(path, &db) == SQLITE_OK);
    sqlite3_db_config(db, SQLITE_DBCONFIG_ENABLE_LOAD_EXTENSION, 1, NULL);
    CHECK(sqlite3_load_extension(db, argv[1], "sqlite3_ledger_init", NULL) == SQLITE_OK);
    exec(db, "CREATE TABLE t(id INTEGER PRIMARY KEY, v);"
             "SELECT ledger_init('{\"erasable\": true}');"
             "SELECT ledger_track('t');"
             "INSERT INTO t VALUES (1, 'secret')");
    /* Erasable: the entry ends with SHA-256(salt || payload) of its vault row. */
    CHECK(sqlite3_prepare_v2(db,
                             "SELECT entry, salt, payload FROM _ledger JOIN _ledger_vault "
                             "USING (seq)",
                             -1, &st, NULL) == SQLITE_OK);
    int vault_rows = 0;
    while (sqlite3_step(st) == SQLITE_ROW) {
        const uint8_t *e = sqlite3_column_blob(st, 0);
        int en = sqlite3_column_bytes(st, 0), pn = sqlite3_column_bytes(st, 2);
        uint8_t pre[256], h[MMR_HASH];
        CHECK(sqlite3_column_bytes(st, 1) == 16 && pn > 0 && pn <= 240 && en > 34);
        memcpy(pre, sqlite3_column_blob(st, 1), 16);
        memcpy(pre + 16, sqlite3_column_blob(st, 2), (size_t)pn);
        calc_sha_256(h, pre, 16 + (size_t)pn);
        CHECK(e[en - 34] == 0x58 && e[en - 33] == 0x20 && !memcmp(e + en - 32, h, MMR_HASH));
        vault_rows++;
    }
    sqlite3_finalize(st);
    CHECK(vault_rows == 1);
    CHECK(sqlite3_close(db) == SQLITE_OK);

    CHECK(sqlite3_open(path, &db) == SQLITE_OK); /* no extension */
    CHECK(sqlite3_exec(db, "INSERT INTO t VALUES (2, 'x')", NULL, NULL, &err) != SQLITE_OK);
    CHECK(err && strstr(err, "no such function: _ledger_append"));
    sqlite3_free(err);
    CHECK(sqlite3_exec(db, "INSERT INTO _ledger VALUES (99, x'00')", NULL, NULL, &err) !=
          SQLITE_OK);
    CHECK(err && strstr(err, "no such function: _ledger_writing"));
    sqlite3_free(err);
    CHECK(one(db, "SELECT count(*) FROM t") == 1); /* reads still work */
    exec(db, "CREATE TABLE z(x)");                 /* DDL isn't stopped without the extension */
    CHECK(sqlite3_close(db) == SQLITE_OK);

    /* ...but it is logged before the next logged change: [4, null, [["table", "z", null,
     * "CREATE TABLE z(x)"]]], then the insert. */
    CHECK(sqlite3_open(path, &db) == SQLITE_OK);
    sqlite3_db_config(db, SQLITE_DBCONFIG_ENABLE_LOAD_EXTENSION, 1, NULL);
    CHECK(sqlite3_load_extension(db, argv[1], "sqlite3_ledger_init", NULL) == SQLITE_OK);
    exec(db, "UPDATE t SET v = 'x' WHERE id = 1");
    CHECK(one(db,
              "SELECT count(*) FROM _ledger WHERE seq = (SELECT max(seq) - 1 FROM _ledger) "
              "AND entry = x'8304F68184657461626C65617AF671435245415445205441424C45207A287829'") ==
          1);
    CHECK(sqlite3_close(db) == SQLITE_OK);

    /* A column added without the extension: the tracking triggers no longer name every
     * column, so writes through them fail (even one that changes only the new column). */
    CHECK(sqlite3_open(path, &db) == SQLITE_OK);
    exec(db, "ALTER TABLE t ADD COLUMN w DEFAULT 9");
    CHECK(sqlite3_close(db) == SQLITE_OK);
    CHECK(sqlite3_open(path, &db) == SQLITE_OK);
    sqlite3_db_config(db, SQLITE_DBCONFIG_ENABLE_LOAD_EXTENSION, 1, NULL);
    CHECK(sqlite3_load_extension(db, argv[1], "sqlite3_ledger_init", NULL) == SQLITE_OK);
    sqlite3_int64 before = one(db, "SELECT ledger_size()");
    CHECK(sqlite3_exec(db, "UPDATE t SET w = 5 WHERE id = 1", NULL, NULL, &err) != SQLITE_OK);
    CHECK(err && strstr(err, "t was changed without ledger_exec()"));
    sqlite3_free(err);
    CHECK(one(db, "SELECT ledger_size()") == before);
    /* Any top-level ledger call logs the change and remakes the triggers. */
    exec(db, "SELECT ledger_exec('')");
    exec(db, "UPDATE t SET w = 5 WHERE id = 1");
    /* [2, 1, [1], 4, h'<hash of [[9], [5]]>'] (the ledger is erasable) */
    CHECK(one(db, "SELECT substr(hex(entry), 1, 16) = '8502018101045820' AND hex(payload) = "
                  "'8281098105' FROM _ledger JOIN _ledger_vault USING (seq) "
                  "WHERE seq = (SELECT max(seq) FROM _ledger)") == 1);
    CHECK(one(db, "SELECT ledger_check() = '[]'") == 1);
    CHECK(sqlite3_close(db) == SQLITE_OK);
    remove(path);

    /* Temp tables named like the ledger's, made before the extension is loaded (after, the
     * authorizer refuses them), must not capture its reads or writes. */
    CHECK(sqlite3_open(":memory:", &db) == SQLITE_OK);
    static const char *const shadows[] = {"_ledger(seq, entry)",
                                          "_ledger_meta(key, value)",
                                          "_ledger_tables(tbl, name, active, sql)",
                                          "_ledger_mmr(idx, hash)",
                                          "_ledger_vault(seq, salt, payload)",
                                          "_ledger_rowidx(tbl, key, seq)",
                                          "_ledger_schema(type, name, tbl_name, rootpage, sql)",
                                          "_ledger_columns(tbl, seq, cols, keys)",
                                          "_ledger_names(name, tbl)"};
    for (size_t k = 0; k < sizeof shadows / sizeof *shadows; k++) {
        char *sql = sqlite3_mprintf("CREATE TEMP TABLE %s", shadows[k]);
        exec(db, sql);
        sqlite3_free(sql);
    }
    exec(db, "CREATE TABLE t(id INTEGER PRIMARY KEY, v TEXT)");
    sqlite3_db_config(db, SQLITE_DBCONFIG_ENABLE_LOAD_EXTENSION, 1, NULL);
    CHECK(sqlite3_load_extension(db, argv[1], "sqlite3_ledger_init", NULL) == SQLITE_OK);
    exec(db, "SELECT ledger_init('{\"erasable\": true}')");
    exec(db, "SELECT ledger_track('t')");
    exec(db, "INSERT INTO t VALUES (1, 'a'), (2, 'b')");
    exec(db, "UPDATE t SET v = 'B' WHERE id = 2");
    exec(db, "SELECT ledger_exec('ALTER TABLE t ADD COLUMN w')");
    exec(db, "SELECT ledger_exec('ALTER TABLE t RENAME TO t2')");
    exec(db, "SELECT ledger_exec('ALTER TABLE t2 RENAME TO t')");
    exec(db, "DELETE FROM t WHERE id = 1");
    CHECK(one(db, "SELECT (SELECT count(*) FROM temp._ledger) + (SELECT count(*) FROM "
                  "temp._ledger_meta) + (SELECT count(*) FROM temp._ledger_tables) + (SELECT "
                  "count(*) FROM temp._ledger_mmr) + (SELECT count(*) FROM temp._ledger_vault) + "
                  "(SELECT count(*) FROM temp._ledger_rowidx) + (SELECT count(*) FROM "
                  "temp._ledger_schema) + (SELECT count(*) FROM temp._ledger_columns) + (SELECT "
                  "count(*) FROM temp._ledger_names)") == 0);
    CHECK(one(db,
              "SELECT group_concat(op) = 'track,insert,insert,update,schema,schema,schema,delete' "
              "FROM ledger_changes(0)") == 1);
    CHECK(one(db, "SELECT count(*) FROM ledger_history('t', 1)") == 2);
    CHECK(one(db, "SELECT ledger_check() = '[]'") == 1);
    CHECK(one(db, "SELECT ledger_rewind(ledger_size() - 3, 'undo')") == 1);
    CHECK(one(db, "SELECT count(*) FROM main.t") == 2);
    CHECK(one(db, "SELECT ledger_check() = '[]' AND length(ledger_peaks()) > 0") == 1);
    CHECK(sqlite3_close(db) == SQLITE_OK);
    sqlite3_close(keep);

    printf("ok - storage: %llu entries in %d transactions match an independent rebuild\n",
           (unsigned long long)leaves, txns);
    return 0;
}
