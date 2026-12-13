/*
 * Linked into the demo's sql.js build (see demo/build.sh). SQLite calls
 * ledger_demo_init once from sqlite3_initialize (-DSQLITE_EXTRA_INIT), so
 * every connection the page opens gets the ledger. demo_extension(0) stops
 * that for connections opened afterwards, which is how the page plays an
 * attacker editing the file with plain SQLite; demo_extension(1) restores it.
 */
#include <stddef.h>

#include "sqlite3.h"

int sqlite3_ledger_init(sqlite3 *db, char **pzErrMsg, const sqlite3_api_routines *pApi);
int ledger_demo_init(const char *unused);

typedef void (*init_fn)(void);

static void fn_extension(sqlite3_context *ctx, int argc, sqlite3_value **argv) {
    (void)argc;
    init_fn f = (init_fn)sqlite3_ledger_init;
    sqlite3_result_int(ctx, sqlite3_value_int(argv[0]) ? sqlite3_auto_extension(f)
                                                       : sqlite3_cancel_auto_extension(f));
}

static int demo_init(sqlite3 *db, char **pzErrMsg, const sqlite3_api_routines *pApi) {
    (void)pzErrMsg;
    (void)pApi;
    return sqlite3_create_function(db, "demo_extension", 1, SQLITE_UTF8 | SQLITE_DIRECTONLY, NULL,
                                   fn_extension, NULL, NULL);
}

int ledger_demo_init(const char *unused) {
    (void)unused;
    int rc = sqlite3_auto_extension((init_fn)demo_init);
    return rc ? rc : sqlite3_auto_extension((init_fn)sqlite3_ledger_init);
}
