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

/* Entry types (fileformat.md §3). */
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
    LEDGER_ERASE = 9,
    LEDGER_CHECKPOINT = 10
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
    int inited;    /* this connection has seen the ledger tables (the authorizer's cue) */
    int ddl;       /* LEDGER_DDL_*: whose DDL is running */
    int saw_ddl;   /* the authorizer saw DDL while ledger_exec prepared a statement */
    char *dropped; /* tables the running ledger_exec drops, each followed by '\n' */
    int syncing;   /* schema_sync is appending */
} ledger;

enum { LEDGER_DDL_USER = 1, LEDGER_DDL_INTERNAL = 2 };

/* Allocates the state and registers ledger_init, ledger_size and ledger_peaks.
 * Returns NULL if out of memory or registration fails. */
ledger *store_open(sqlite3 *db);

/* Creates the ledger tables and appends INIT, from a JSON object of options
 * (DESIGN.md, "Configuration"). Fails if the ledger already exists. */
int ledger_init_db(ledger *L, const char *json, char **err);

/* Appends one encoded entry (fileformat.md §3), first appending a TXN header if the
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

/* The INIT entry for these options (fileformat.md §3). Returns its size. */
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

/* ---- Reading entries back (check.c) ---- */

/* Decode buffers and, in an erasable ledger, the vault lookup. Zero it, set L and erasable,
 * and prepare vault with ledger_log_open; free with ledger_log_close. */
typedef struct {
    ledger *L;
    int erasable;
    codec_item *it, *pit; /* items of the entry and of its vault payload */
    size_t cap, pcap;
    uint8_t *ebuf, *pbuf; /* copies of the entry and of its vault payload */
    size_t ecap, pbcap;
    sqlite3_stmt *vault;
} ledger_log;
int ledger_log_open(ledger_log *g, ledger *L, int erasable);
void ledger_log_close(ledger_log *g);

/* Copies entry e into g->ebuf and decodes it into g->it. Returns the item count, or 0 if e
 * isn't canonical CBOR or memory ran out. */
size_t ledger_log_decode(ledger_log *g, const void *e, int len);

/* A row change. INSERT: b = row; DELETE: a = row; UPDATE: a = old, b = new values of the
 * columns set in mask. Values point into g's buffers until the next parse. */
typedef struct {
    int op;
    sqlite3_int64 tbl;
    codec_value *key, *a, *b, *new_key;
    int nkey, na, nb;
    codec_item mask;
    int erased;
    uint8_t *old_blob, *new_blob;
    size_t old_len, new_len;
} ledger_row;
enum {
    LEDGER_ROW_OK,
    LEDGER_ROW_MALFORMED,
    LEDGER_ROW_NO_VAULT, /* requires a matching ERASE record */
    LEDGER_ROW_BAD_HASH,
    LEDGER_ROW_BAD_PAYLOAD
};

/* Parses row-change entry seq, decoded into it[0..n). Returns LEDGER_ROW_*. On
 * LEDGER_ROW_NO_VAULT, op, tbl, key and mask are set. Free r with ledger_row_free either way. */
int ledger_parse_row(ledger_log *g, sqlite3_int64 seq, const codec_item *it, size_t n,
                     ledger_row *r);
void ledger_row_free(ledger_row *r);
int recovery_has_erase(ledger *L, sqlite3_int64 seq, const ledger_row *r, int *found);

/* Bit i of an UPDATE's mask. */
int ledger_mask_bit(const codec_item *m, int i);

/* Registers ledger_changes and ledger_history (src/query.c). */
int query_register(sqlite3 *db, ledger *L);

/* Registers ledger_check and ledger_rewind. */
int check_register(sqlite3 *db, ledger *L);
int recovery_register(sqlite3 *db, ledger *L);
int recovery_key_blob(const codec_value *v, size_t n, uint8_t **out, size_t *len);
int ledger_check_db(ledger *L, sqlite3 *snapshot, sqlite3_int64 prefix, char **json, char **err);
int checkpoint_open(ledger *L, const char *path, sqlite3 **snapshot, sqlite3_int64 *prefix,
                    char **err);

int entry_json_register(sqlite3 *db);

/* JSON (src/entry_json.c, fileformat.md §4): a string; an SQLite value; and the
 * decoded item at pos with its elements, returning the index after it (the item at index
 * commitment, if any, is a row payload commitment). Items must come from codec_items. */
void ledger_json_text(sqlite3_str *s, const uint8_t *p, size_t n);
void ledger_json_value(sqlite3_str *s, const codec_value *v);
size_t ledger_json_item(sqlite3_str *s, const codec_item *items, size_t pos, size_t commitment);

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

/* Leaf value of entry seq (fileformat.md §2). */
void ledger_leaf_value(uint64_t seq, const void *entry, size_t len, uint8_t out[32]);

/* Reads tree nodes: leaf values are recomputed from _ledger, interior nodes come from
 * _ledger_mmr. Usable as an mmr_get_fn; close when done. */
typedef struct {
    sqlite3 *db;
    sqlite3_stmt *entry, *node;
} ledger_reader;
int ledger_read_node(void *reader, uint64_t idx, uint8_t out[32]);
void ledger_reader_close(ledger_reader *r);

/* The accumulator at leaves (fileformat.md §2) in acc (room for MMR_MAX hashes). Returns the
 * number of peaks, or -1 if a node is missing or malformed. */
int ledger_accumulator(ledger *L, sqlite3_int64 leaves, uint8_t *acc);

/* Sets an SQL function error from an sqlite3_mprintf'd message, and frees it. */
void ledger_result_error(sqlite3_context *ctx, int rc, char *err);

/* Registers ledger_prove, ledger_consistency and the ledger_verify_* functions. */
int proof_register(sqlite3 *db, ledger *L);

#endif
