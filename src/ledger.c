/*
 * sqlite-ledger: cryptographically verifiable audit ledger for SQLite.
 *
 * Entry point is sqlite3_ledger_init, which SQLite derives from the
 * library file name ("ledger") when no entry point is given. When compiled
 * into SQLite statically (-DSQLITE_CORE, e.g. for WebAssembly), register it
 * with sqlite3_auto_extension().
 */
#include <stddef.h>

#include "ledger_int.h"
SQLITE_EXTENSION_INIT1

#define LEDGER_VERSION "0.0.1"

static void ledger_version(sqlite3_context *ctx, int argc, sqlite3_value **argv) {
    (void)argc;
    (void)argv;
    sqlite3_result_text(ctx, LEDGER_VERSION, -1, SQLITE_STATIC);
}

#if defined(_WIN32)
#define LEDGER_API __declspec(dllexport)
#elif defined(__GNUC__)
#define LEDGER_API __attribute__((visibility("default")))
#else
#define LEDGER_API
#endif

LEDGER_API int sqlite3_ledger_init(sqlite3 *db, char **pzErrMsg, const sqlite3_api_routines *pApi);

LEDGER_API int sqlite3_ledger_init(sqlite3 *db, char **pzErrMsg, const sqlite3_api_routines *pApi) {
    (void)pApi; /* unused when built with SQLITE_CORE */
    SQLITE_EXTENSION_INIT2(pApi);
    if (!store_open(db)) {
        *pzErrMsg = sqlite3_mprintf("ledger: out of memory, or function registration failed");
        return SQLITE_ERROR;
    }
    return sqlite3_create_function(db, "ledger_version", 0,
                                   SQLITE_UTF8 | SQLITE_DETERMINISTIC | SQLITE_INNOCUOUS, NULL,
                                   ledger_version, NULL, NULL);
}
