/* File-level checks for receipt verification, replay and rewind. */
#include <sqlite3.h>
#include <stdio.h>

static int one(void *unused, int n, char **values, char **names) {
    (void)unused;
    (void)names;
    return n != 1 || !values[0] || values[0][0] != '1' || values[0][1] != 0;
}

static int sql(sqlite3 *db, const char *text) {
    char *err = NULL;
    int rc = sqlite3_exec(db, text, one, NULL, &err);
    if (rc != SQLITE_OK)
        fprintf(stderr, "%s: %s\n", text, err ? err : sqlite3_errmsg(db));
    sqlite3_free(err);
    return rc == SQLITE_OK;
}

static int with_path(sqlite3 *db, const char *fmt, const char *path) {
    char *query = sqlite3_mprintf(fmt, path);
    int ok = query && sql(db, query);
    sqlite3_free(query);
    return ok;
}

int main(int argc, char **argv) {
    if (argc != 3)
        return 2;
    sqlite3 *db = NULL, *copy = NULL;
    int ok = sqlite3_open(":memory:", &db) == SQLITE_OK;
    if (ok) {
        sqlite3_db_config(db, SQLITE_DBCONFIG_ENABLE_LOAD_EXTENSION, 1, NULL);
        ok = sqlite3_load_extension(db, argv[1], "sqlite3_ledger_init", NULL) == SQLITE_OK;
    }
    if (!ok && db)
        fprintf(stderr, "open: %s\n", sqlite3_errmsg(db));
    ok = ok && sql(db, "CREATE TABLE t(id INTEGER PRIMARY KEY,v TEXT);"
                       "SELECT ledger_track('t'); INSERT INTO t VALUES(1,'before');"
                       "CREATE TEMP TABLE mark AS SELECT ledger_size()-1 AS n;");
    ok = ok && with_path(db, "SELECT ledger_checkpoint(%Q)=ledger_size()-1", argv[2]) &&
         with_path(db, "SELECT ledger_checkpoint_verify(%Q)=1", argv[2]) &&
         sql(db, "SELECT count(*)=1 FROM ledger_changes(0) WHERE op='checkpoint';") &&
         sql(db, "UPDATE t SET v='after';") &&
         with_path(db, "SELECT ledger_check(%Q)='[]'", argv[2]) &&
         sql(db, "SELECT ledger_rewind((SELECT n FROM mark),'cross checkpoint')=1;"
                 "SELECT v='before' FROM t; SELECT ledger_check()='[]';") &&
         with_path(db, "SELECT ledger_check(%Q)='[]'", argv[2]) &&
         sql(db, "SELECT ledger_exec('ALTER TABLE t ADD COLUMN note DEFAULT 7');"
                 "UPDATE t SET note=8;") &&
         with_path(db, "SELECT ledger_check(%Q)='[]'", argv[2]);
    if (ok)
        ok = sqlite3_open_v2(argv[2], &copy, SQLITE_OPEN_READWRITE, NULL) == SQLITE_OK;
    ok = ok && sql(copy, "SELECT v='before' FROM t; PRAGMA user_version=77;") &&
         with_path(db, "SELECT ledger_checkpoint_verify(%Q)=0", argv[2]);
    sqlite3_close(copy);
    sqlite3_close(db);
    if (ok)
        puts("ok - checkpoints verify, seed replay across DDL, and allow rewind");
    return ok ? 0 : 1;
}
