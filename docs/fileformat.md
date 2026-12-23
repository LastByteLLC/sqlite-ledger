# The Ledger Format

<!-- toc -->

## Introduction

This document defines the bytes that the [ledger extension](ledger.md) stores and hashes: the
log entries, the Merkle tree built over them, and the proofs and accumulators that its SQL
functions return. A verifier that follows this document can check a ledger, or a proof,
without the extension.

This is format version 1. It is a draft, and is not yet frozen.

The ledger is stored in ordinary tables of the database file, so the SQLite
[database file format](https://www.sqlite.org/fileformat2.html) applies to the file as a whole.
This document describes only the content of the ledger's tables.

## The Tree

### Overview

The tree is a Merkle Mountain Range exactly as defined by
[draft-ietf-scitt-receipts-mmr-profile-01](https://datatracker.ietf.org/doc/draft-ietf-scitt-receipts-mmr-profile/),
with the hash algorithm `MMR_SHA256`. The implementation in `src/mmr.c` is a direct port of the
draft's reference code. The test suite checks it against the draft's Appendix A and against the
working group's known-answer vectors.

### Numbering

Nodes are numbered from 0 in postorder. The *index* of a node never changes. The *position* of a
node, `pos`, is its index plus 1.

A *size*, in the draft's terms, is a number of nodes. Only a *complete* size, one in which every
node that has a sibling also has its parent, has an accumulator or proofs. Leaf e, which is log
entry e (the `seq` column of `_ledger`), is node `2e − popcount(e)`. After leaf e is appended,
the tree has `2(e+1) − popcount(e+1)` nodes. The SQL functions count in leaves, and convert.

Sizes are limited to less than 2⁶² nodes, so peak heights are less than 63.

### Hashes

In what follows, `H` is SHA-256, `be64(x)` is x as an 8-byte big-endian integer, and `||` is
concatenation.

```
leaf  = H(0x00 || be64(pos) || H(ts_leaf_data) || H(entry))     # 73 bytes hashed
node  = H(be64(pos) || left || right)                           # 72 bytes hashed
```

Here `entry` is the `_ledger.entry` BLOB, defined in [Entries](#entries), and `ts_leaf_data` is
empty, so that `H(ts_leaf_data)` is always:

```
e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855
```

Timestamps are carried inside the entries instead (see [TXN](#txn)), where they are hashed
anyway.

A leaf includes its own position, so the same entry at two positions has two different hashes.
A leaf cannot be passed off as an interior node, because the inputs differ in length.

### The accumulator

The accumulator of a size is the list of its peaks' hashes, highest peak first. A log of N
entries has `popcount(N)` peaks: N has bit h set for each peak of height h. The accumulator is
the ledger's commitment. There is no single root hash.

### Proofs as SQL values

The SQL functions pass hashes as BLOBs of 32-byte values concatenated:

| Value | Bytes |
|-------|-------|
| Accumulator | The peaks, highest first. |
| Inclusion proof of node i in size s | The path from i up to its peak (draft §5, `inclusion-path`). May be empty. |
| Consistency proof from size a to size b | The inclusion path of each peak of a, in accumulator order, concatenated (draft §7, `consistency-paths`). |

A consistency proof needs no lengths. Let `split` be `bit_length(leaves_a XOR leaves_b) − 1`.
A peak of a higher than `split` has an empty path, and a peak of height h below it has a path of
`split − h` hashes. The peaks of b to the right of the proven ones (draft §7, `right-peaks`) are
taken from b's accumulator, which the verifier is given.

The draft's CBOR/COSE receipts can be built from these values without changing any hash.

### What a consistency proof does not prove

- The right peaks. The peaks of b to the right of the proven ones hold new entries. No proof
  about a can vouch for them.
- The size b. A few wrong sizes fold to the same peaks (draft §12, and the `confusable_sizes`
  known answers). Take b from the same trusted source as b's accumulator, never from the party
  being checked.
- Anything, from size 0. The empty tree is consistent with every accumulator.

## Entries

### Encoding

Each `_ledger.entry` is one CBOR array, encoded deterministically as specified by
[RFC 8949](https://www.rfc-editor.org/rfc/rfc8949) §4.2.1. Its first element is the entry type.
Integers use the shortest encoding. Floating-point values use the shortest of half, single and
double precision that keeps the exact value. Lengths are always definite. Maps are not used.

A reader must reject an entry that is not in this canonical form. The extension does so by
decoding, re-encoding and comparing the bytes.

A reader must ignore extra trailing elements in an entry whose type it otherwise understands, so
that later versions can add fields.

### Values

SQLite values are encoded as follows:

| SQLite | CBOR |
|--------|------|
| NULL | `f6` |
| INTEGER | Major type 0 or 1, shortest form. |
| REAL | The shortest float that keeps the exact value (`f9`, `fa` or `fb`). |
| TEXT, valid UTF-8 | Major type 3. |
| TEXT, not valid UTF-8 | Tag 49645 followed by a byte string of its bytes. |
| BLOB | Major type 2. |

Tag 49645 is not yet registered with IANA.

### Entry types

| Type | Name | Layout |
|------|------|--------|
| 0 | INIT | `[0, format_version, [[name, value], ...]]` |
| 1 | INSERT | `[1, tbl, key, P]` where P = new_row |
| 2 | UPDATE | `[2, tbl, key, mask, P]` where P = [old_vals, new_vals] |
| 3 | DELETE | `[3, tbl, key, P]` where P = old_row |
| 4 | SCHEMA | `[4, stmt / null, [[type, name, old_sql / null, new_sql / null (, old_name)], ...]]` |
| 5 | TRACK | `[5, tbl, name, create_sql]` |
| 6 | UNTRACK | `[6, tbl]` |
| 7 | REWIND | `[7, target_seq, size_before, peaks_before, reason / null]` |
| 8 | TXN | `[8, ts]` |
| 9 | ERASE | `[9, tbl, key, reason / null]` |
| 10 | CHECKPOINT | `[10, size, peaks, file_sha256]` |

### INIT

```
[0, format_version, [[name, value], ...]]
```

INIT is always entry 0, and only entry 0. The options are sorted by name, bytewise, and every
option known to the format version is present, including those left at their default. Hence
entry 0 alone says how to read the rest of the log. Format version 1 has two options, both
booleans: `erasable` and `row_index`. The default ledger's INIT entry is 27 bytes:

```
83                          array(3)
   00                       INIT
   01                       format_version 1
   82                       array(2)
      82 68 6572617361626c65 f4         ["erasable", false]
      82 69 726f775f696e646578 f4       ["row_index", false]
```

A reader must refuse a log whose INIT entry has a format version or an option name that it does
not know, since an option may change how later entries are read.

### TXN

```
[8, ts]        ts = milliseconds since 1970-01-01 UTC, from SQLite's clock
```

Every entry after INIT belongs to the nearest TXN before it. Each transaction that writes to the
log starts with exactly one TXN. If a ROLLBACK TO removes it, a new one is written. INIT is not
preceded by a TXN. A present-day timestamp needs 8 bytes, so a TXN entry is 11 bytes
(`82 08 1b` and 8 bytes).

### INSERT, UPDATE and DELETE

```
INSERT  [1, tbl, key, P]          P = new_row
UPDATE  [2, tbl, key, mask, P]    P = [old_vals, new_vals]   (changed columns only)
DELETE  [3, tbl, key, P]          P = old_row
```

- `tbl` is the integer assigned by the table's TRACK entry.
- `key` is an array of the primary-key values, in PRIMARY KEY order. For an UPDATE it holds
  the old values.
- A row is an array of the stored columns in table order. Generated columns are left out.
- In `mask`, bit i is set if column i changed. It is an unsigned integer or, for more than 64
  columns, a positive bignum (tag 2, with no leading zero bytes).

For example, `INSERT INTO t VALUES (1, 'a')`, with `tbl` 1, is the entry
`84 01 01 81 01 82 01 61 61`.

In an erasable ledger, P is replaced by a 32-byte byte string,
`SHA-256(salt || cbor(P))`, where salt is 16 random bytes. The salt and `cbor(P)` are kept in
`_ledger_vault`, keyed by the entry's sequence number. When an UPDATE changes the primary key,
the new key array follows the commitment as a sixth element.

### SCHEMA

```
SCHEMA  [4, stmt / null, [[type, name, old_sql / null, new_sql / null (, old_name)], ...]]
```

- `stmt` is the text given to ledger_exec(), or null when the change was detected after being
  made without it.
- There is one item for each changed object in `main.sqlite_schema`, ordered by name and then
  type, bytewise. `old_sql` is null for a new object and `new_sql` is null for a dropped one. A
  renamed table has a fifth element, its old name.
- The ledger's own objects (`_ledger*`) and SQLite's (`sqlite_*`) are left out.

### TRACK and UNTRACK

```
TRACK    [5, tbl, name, create_sql]     create_sql as in sqlite_schema
UNTRACK  [6, tbl]
```

### REWIND

```
REWIND  [7, target_seq, size_before, peaks_before, reason / null]
```

- Written by `ledger_rewind(target_seq, reason)`, after the row changes that undo entries
  `target_seq + 1` to `size_before − 1`, in the same transaction.
- `size_before` is the number of entries before the rewind started. `peaks_before` is the
  accumulator at that size, as one byte string, so that the entry identifies exactly the log it
  undid.
- `reason` is text, or null.

### ERASE

```
ERASE  [9, tbl, key, reason / null]
```

An ERASE covers the earlier row entries of table `tbl` with the given key. In an UPDATE that
changed the primary key, either key matches. The vault rows of the covered entries are deleted.
The entries themselves are not changed.

### CHECKPOINT

```
CHECKPOINT  [10, size, peaks, file_sha256]
```

A checkpoint covers the first `size` entries. `peaks` is the accumulator at that size, and
`file_sha256` is the SHA-256 of the checkpoint file's bytes. The file path is not recorded.

## JSON Inspection

The ledger_entry_json() function returns an entry as a JSON array. CBOR text and numbers become
JSON strings and numbers. Other values are written as objects:

| CBOR | JSON |
|------|------|
| Byte string, or tag 49645 | `{"$b": "<base64>"}` |
| Erasable row commitment | `{"$commit": "<base64>"}` |
| Positive bignum (tag 2) | `{"$uint": "<base64>"}`, a big-endian magnitude |
| Infinity, -Infinity, NaN | `{"$real": "Infinity"}`, `{"$real": "-Infinity"}`, `{"$real": "NaN"}` |

Finite reals always have a decimal point or an exponent (`1.0`), use the fewest of 15 to 17
significant digits that read back exactly (`0.1`), and keep the sign of zero (`-0.0`). The
ledger_changes() and ledger_history() functions write values the same way.

## Storage

The ledger creates the following tables in the main database. Tables marked append-only accept
only INSERT. Every ledger table has guard triggers that refuse any write not made by the
extension itself.

| Table | Content | Append-only |
|-------|---------|-------------|
| `_ledger(seq INTEGER PRIMARY KEY, entry BLOB NOT NULL)` | The log. `seq` is the leaf number. | yes |
| `_ledger_mmr(idx INTEGER PRIMARY KEY, hash BLOB NOT NULL)` | Interior nodes, by index. Leaf hashes are not stored. | yes |
| `_ledger_meta(key TEXT PRIMARY KEY, value)` | Cached configuration and schema version. | |
| `_ledger_tables(tbl INTEGER PRIMARY KEY, name, active, sql)` | Each table ever tracked, and the SQL its triggers were made for. | |
| `_ledger_names(name PRIMARY KEY, tbl)` | Every name a tracked table has had. | yes |
| `_ledger_columns(tbl, seq, cols, keys)` | Column lists of each version of a table's triggers. | yes |
| `_ledger_schema(type, name, tbl_name, rootpage, sql)` | `sqlite_schema` as last logged. | |
| `_ledger_vault(seq INTEGER PRIMARY KEY, salt, payload)` | Erasable ledgers only: salts and row values. | |
| `_ledger_rowidx(tbl, key, seq)` | With `row_index` only: the entries of each row. | yes |

Only `_ledger` and `_ledger_mmr` take part in the tree. The other tables are caches or indexes.
[ledger_check()](ledger.md#the_ledger_check_function) verifies them against the log, except
`_ledger_columns`, which is not yet verified.
