/*
 * Smoke test: load the built extension into a fresh in-memory database
 * and call one of its functions. Usage: test_load <path-to-ledger-lib>
 */
#include <sqlite3.h>
#include <stdio.h>
#include <string.h>

static int failures = 0;

#define CHECK(cond, ...)                                                                           \
    do {                                                                                           \
        if (!(cond)) {                                                                             \
            fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__);                                   \
            fprintf(stderr, __VA_ARGS__);                                                          \
            fprintf(stderr, "\n");                                                                 \
            failures++;                                                                            \
        }                                                                                          \
    } while (0)

int main(int argc, char **argv) {
    if (argc != 2) {
        fprintf(stderr, "usage: %s <extension-path>\n", argv[0]);
        return 2;
    }

    sqlite3 *db = NULL;
    char *err = NULL;
    int rc = sqlite3_open(":memory:", &db);
    CHECK(rc == SQLITE_OK, "open: %s", sqlite3_errmsg(db));

    rc = sqlite3_db_config(db, SQLITE_DBCONFIG_ENABLE_LOAD_EXTENSION, 1, NULL);
    CHECK(rc == SQLITE_OK, "enable load_extension: %s", sqlite3_errmsg(db));

    rc = sqlite3_load_extension(db, argv[1], NULL, &err);
    CHECK(rc == SQLITE_OK, "load %s: %s", argv[1], err ? err : "?");
    sqlite3_free(err);

    sqlite3_stmt *stmt = NULL;
    rc = sqlite3_prepare_v2(db, "SELECT ledger_version()", -1, &stmt, NULL);
    CHECK(rc == SQLITE_OK, "prepare: %s", sqlite3_errmsg(db));
    if (rc == SQLITE_OK) {
        CHECK(sqlite3_step(stmt) == SQLITE_ROW, "step: %s", sqlite3_errmsg(db));
        const char *v = (const char *)sqlite3_column_text(stmt, 0);
        CHECK(v && strlen(v) > 0, "ledger_version() returned empty");
    }
    sqlite3_finalize(stmt);
    sqlite3_close(db);

    if (failures) {
        fprintf(stderr, "%d check(s) failed\n", failures);
        return 1;
    }
    printf("ok - extension loads (SQLite %s)\n", sqlite3_libversion());
    return 0;
}
