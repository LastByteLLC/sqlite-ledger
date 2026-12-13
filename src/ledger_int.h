/*
 * Internal interface shared by the extension's modules. Not installed, not stable.
 */
#ifndef LEDGER_INT_H
#define LEDGER_INT_H

#include <sqlite3ext.h>
#include <stddef.h>
#include <stdint.h>

#include "codec.h"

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
    int inited;  /* this connection has seen the ledger tables (the authorizer's cue) */
    int ddl;     /* LEDGER_DDL_*: whose DDL is running */
    int saw_ddl; /* the authorizer saw DDL while ledger_exec prepared a statement */
    int syncing; /* schema_sync is appending */
} ledger;

enum { LEDGER_DDL_USER = 1, LEDGER_DDL_INTERNAL = 2 };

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

/* The INIT entry for these options (FORMAT.md §2). Returns its size. */
size_t ledger_init_entry(int erasable, int row_index, uint8_t *buf, size_t cap);

/* A table as the tracking triggers see it. */
typedef struct {
    char *name, *sql; /* as in sqlite_schema */
    int ncols, nkey;
    char **cols; /* stored columns in order (generated columns excluded) */
    int *key;    /* key[k] = index in cols of the k-th primary-key column */
} ledger_table;

/* Describes main.<name> (matched without case). Fails for internal and virtual tables and
 * tables without a PRIMARY KEY. Free with table_free, also after a failure. */
int table_describe(sqlite3 *db, const char *name, ledger_table *t, char **err);
void table_free(ledger_table *t);

/* Registers ledger_check and ledger_rewind. */
int check_register(sqlite3 *db, ledger *L);
int entry_json_register(sqlite3 *db);

/* Registers ledger_track, ledger_untrack and _ledger_append. */
int track_register(sqlite3 *db, ledger *L);

/* Converts an SQLite value; text and blobs point into v. */
void ledger_value(sqlite3_value *v, codec_value *out);

/* Drops (create = 0) or makes (create = 1) the tracking triggers of every tracked table. */
int track_triggers(ledger *L, int create, char **err);

/* Finds tracked tables whose triggers are missing or were made for different table SQL.
 * fix: remakes them; else fails naming the first. */
int track_stale(ledger *L, int fix, char **err);
int track_verify(ledger *L, const char *name, sqlite3_int64 tbl, int *match, char **err);

/* Sets the authorizer and registers ledger_exec. */
int schema_register(sqlite3 *db, ledger *L);

/* Diffs main's schema against _ledger_schema; appends a SCHEMA entry with stmt (may be
 * NULL) if log is set and anything changed; updates _ledger_tables for renamed and dropped
 * tables; then refreshes _ledger_schema and the saved schema_version. */
int schema_sync(ledger *L, const char *stmt, int log, char **err);

/* Runs schema_sync(L, NULL, 1) if main's schema_version moved since the last sync. */
int schema_check(ledger *L, char **err);

/* Saves main's current schema_version as synced. */
int schema_save_version(ledger *L);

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

/* The accumulator at leaves (FORMAT.md §1) in acc (room for MMR_MAX hashes). Returns the
 * number of peaks, or -1 if a node is missing or malformed. */
int ledger_accumulator(ledger *L, sqlite3_int64 leaves, uint8_t *acc);

/* Sets an SQL function error from an sqlite3_mprintf'd message, and frees it. */
void ledger_result_error(sqlite3_context *ctx, int rc, char *err);

/* Registers ledger_prove, ledger_consistency and the ledger_verify_* functions. */
int proof_register(sqlite3 *db, ledger *L);

#endif
