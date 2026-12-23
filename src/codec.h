/*
 * Entry codec: deterministic CBOR (RFC 8949 §4.2.1) for ledger entries (fileformat.md §3).
 * No SQLite: values arrive as codec_value, so the codec is tested on its own.
 *
 * Encoders write to buf (cap bytes) and return the encoded length. If the result is
 * larger than cap, nothing usable was written: call again with a buffer that big
 * (buf may be NULL to just measure). 0 means the input can't be encoded.
 */
#ifndef LEDGER_CODEC_H
#define LEDGER_CODEC_H

#include <stddef.h>
#include <stdint.h>

/* Unregistered CBOR tag for TEXT that is not valid UTF-8, kept as its bytes.
 * TODO before format 1 is frozen: register a first-come-first-served tag with IANA. */
#define CODEC_TAG_BYTES_TEXT 49645

enum { CV_NULL, CV_INT, CV_REAL, CV_TEXT, CV_BLOB };

typedef struct {
    int type;
    int64_t i;
    double d;
    const uint8_t *p; /* TEXT / BLOB bytes */
    size_t n;
} codec_value;

/* 1 if s[0..n) is well-formed UTF-8 (no overlongs, surrogates or values > U+10FFFF). */
int codec_utf8(const uint8_t *s, size_t n);

/* 1 if a and b are the same SQLite value, type included (1 and 1.0 differ). */
int codec_same(const codec_value *a, const codec_value *b);

/* The payload P of a row change, as its own CBOR item: INSERT new_row, DELETE old_row,
 * UPDATE [old_vals, new_vals] (changed columns only). In an erasable ledger its hash
 * replaces it in the entry. For UPDATE, returns 0 if no column changed. */
size_t codec_payload(int type, const codec_value *old_row, const codec_value *new_row, size_t ncols,
                     uint8_t *buf, size_t cap);

/* INSERT [1, tbl, key, P], UPDATE [2, tbl, key, mask, P] or DELETE [3, tbl, key, P].
 * key holds the primary key values (for UPDATE, the old ones). If commit is not NULL
 * (erasable ledger), P is written as that 32-byte hash. For UPDATE, returns 0 if no
 * column changed. */
size_t codec_row(int type, int64_t tbl, const codec_value *key, size_t nkey,
                 const codec_value *old_row, const codec_value *new_row, size_t ncols,
                 const uint8_t *commit, uint8_t *buf, size_t cap);

/* A committed UPDATE may expose the new primary key after its payload commitment. */
size_t codec_row_keys(int type, int64_t tbl, const codec_value *key, size_t nkey,
                      const codec_value *old_row, const codec_value *new_row, size_t ncols,
                      const uint8_t *commit, const codec_value *new_key, uint8_t *buf, size_t cap);

size_t codec_erase(int64_t tbl, const codec_value *key, size_t nkey, const char *reason,
                   uint8_t *buf, size_t cap);
size_t codec_checkpoint(int64_t leaves, const uint8_t *peaks, size_t len, const uint8_t digest[32],
                        uint8_t *buf, size_t cap);

/* A primary key as a CBOR array of its values: the key element of a row entry, and the
 * key column of _ledger_rowidx. */
size_t codec_key(const codec_value *key, size_t nkey, uint8_t *buf, size_t cap);

/* TRACK [5, tbl, name, create_sql] and UNTRACK [6, tbl]. */
size_t codec_track(int64_t tbl, const char *name, const char *create_sql, uint8_t *buf, size_t cap);
size_t codec_untrack(int64_t tbl, uint8_t *buf, size_t cap);

/* One changed schema object. old_sql / new_sql are NULL when the object didn't exist
 * before / after. old_name is set only for a renamed table. */
typedef struct {
    const char *type, *name, *old_sql, *new_sql, *old_name;
} codec_schema_item;

/* SCHEMA [4, stmt / null, [[type, name, old_sql / null, new_sql / null (, old_name)], ...]].
 * stmt is NULL when the change was detected rather than made through ledger_exec. */
size_t codec_schema(const char *stmt, const codec_schema_item *items, size_t n, uint8_t *buf,
                    size_t cap);

/* REWIND [7, target_seq, size_before, peaks_before, reason / null]: peaks_before is the
 * accumulator at size_before (fileformat.md §2), as one byte string. */
size_t codec_rewind(int64_t target_seq, int64_t size, const uint8_t *peaks, size_t npeaks,
                    const char *reason, uint8_t *buf, size_t cap);

/* A decoded item, in preorder (an array, then its elements). */
enum { CI_ARRAY, CI_VALUE, CI_UINT, CI_BIGNUM, CI_BOOL };
typedef struct {
    int kind;      /* CI_* */
    int depth;     /* 0 for the entry itself */
    size_t count;  /* CI_ARRAY: elements */
    codec_value v; /* CI_VALUE: an SQLite value; CI_BIGNUM: magnitude bytes in v.p, v.n */
    uint64_t u;    /* CI_UINT: above INT64_MAX; CI_BOOL: 0 or 1 */
} codec_item;

/* Decodes a canonical entry into items; strings point into e. Returns the number of items
 * (writing at most cap), or 0 if e is not canonical. */
size_t codec_items(const uint8_t *e, size_t n, codec_item *out, size_t cap);

/* 1 if e[0..n) is one deterministic CBOR array using only what entries use: arrays,
 * integers, shortest floats, definite strings, valid UTF-8 text, true/false/null,
 * minimal positive bignums, and CODEC_TAG_BYTES_TEXT on byte strings. */
int codec_canonical(const uint8_t *e, size_t n);

/* Checks the required fields of a decoded format 1 entry. If the row payload is a
 * commitment, writes its item index to commitment, otherwise writes SIZE_MAX. */
/* Ordinal of a direct entry field in the decoded preorder list, or n if absent. */
size_t codec_field(const codec_item *it, size_t n, size_t field);

/* Validates a nonempty flat primary-key array of SQLite scalars. */
int codec_key_items(const codec_item *it, size_t n, size_t pos);

int codec_entry_shape(const codec_item *it, size_t n, size_t *commitment);

#endif
