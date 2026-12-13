/*
 * Internal interface shared by the extension's modules. Not installed, not stable.
 */
#ifndef LEDGER_INT_H
#define LEDGER_INT_H

#include <sqlite3ext.h>
#include <stddef.h>
#include <stdint.h>

#define LEDGER_FORMAT_VERSION 1

/* Entry types (FORMAT.md §2). */
enum {
    LEDGER_INIT = 0,
    LEDGER_INSERT = 1,
    LEDGER_UPDATE = 2,
    LEDGER_DELETE = 3,
    LEDGER_SCHEMA = 4,
    LEDGER_TRACK = 5,
    LEDGER_UNTRACK = 6,
    LEDGER_REWIND = 7,
    LEDGER_TXN = 8,
    LEDGER_ERASE = 9
};

/* Per-connection state. Pass it as user data to every function that needs it; it is
 * freed when the connection closes. */
typedef struct ledger {
    sqlite3 *db;
    int writing;           /* > 0 while the extension writes the ledger tables */
    int txn_open;          /* a TXN header was written in the current transaction */
    sqlite3_int64 txn_seq; /* and its seq */
} ledger;

/* Allocates the state and registers ledger_init, ledger_size and ledger_peaks.
 * Returns NULL if out of memory or registration fails. */
ledger *store_open(sqlite3 *db);

/* Creates the ledger tables and appends INIT, from a JSON object of options
 * (DESIGN.md, "Configuration"). Fails if the ledger already exists. */
int ledger_init_db(ledger *L, const char *json, char **err);

/* Appends one encoded entry (FORMAT.md §2), first appending a TXN header if the
 * current transaction has none. Call inside a write transaction. Returns SQLITE_OK,
 * or an error code with a message in *err (free with sqlite3_free). */
int ledger_append(ledger *L, const uint8_t *entry, size_t len, char **err);

/* Number of entries in the ledger. Returns SQLITE_OK, or an error with *err set
 * (for example, the ledger has not been initialized). */
int ledger_leaves(ledger *L, sqlite3_int64 *leaves, char **err);

#endif
