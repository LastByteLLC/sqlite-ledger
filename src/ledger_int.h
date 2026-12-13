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
    int cfg_loaded;        /* erasable and row_index are read from _ledger_meta */
    int erasable, row_index;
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
int ledger_append(ledger *L, const uint8_t *entry, size_t len, sqlite3_int64 *seq, char **err);

/* Loads L->erasable and L->row_index (once). Fails if there is no ledger yet. */
int ledger_config(ledger *L, char **err);

/* Runs one INSERT/UPDATE/DELETE on a ledger table as the extension (so the guard
 * triggers allow it). Parameter k is blobs[k] (lens[k] bytes) if blobs and blobs[k]
 * are set, else ints[k]. Returns an SQLite result code. */
int ledger_write(ledger *L, const char *sql, int nargs, const sqlite3_int64 *ints,
                 const void *const *blobs, const size_t *lens);

/* Registers ledger_track, ledger_untrack and _ledger_append. */
int track_register(sqlite3 *db, ledger *L);

/* Number of entries in the ledger. Returns SQLITE_OK, or an error with *err set
 * (for example, the ledger has not been initialized). */
int ledger_leaves(ledger *L, sqlite3_int64 *leaves, char **err);

/* Leaf value of entry seq (FORMAT.md §1). */
void ledger_leaf_value(uint64_t seq, const void *entry, size_t len, uint8_t out[32]);

/* Reads tree nodes: leaf values are recomputed from _ledger, interior nodes come from
 * _ledger_mmr. Usable as an mmr_get_fn; close when done. */
typedef struct {
    sqlite3 *db;
    sqlite3_stmt *entry, *node;
} ledger_reader;
int ledger_read_node(void *reader, uint64_t idx, uint8_t out[32]);
void ledger_reader_close(ledger_reader *r);

/* Sets an SQL function error from an sqlite3_mprintf'd message, and frees it. */
void ledger_result_error(sqlite3_context *ctx, int rc, char *err);

/* Registers ledger_prove, ledger_consistency and the ledger_verify_* functions. */
int proof_register(sqlite3 *db, ledger *L);

#endif
