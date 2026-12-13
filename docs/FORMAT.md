# sqlite-ledger format

The exact bytes a verifier needs. [DESIGN.md](DESIGN.md) covers why.

Format version: **1** (draft, not yet frozen).

## 1. Tree

The tree is an MMR exactly as in
[draft-ietf-scitt-receipts-mmr-profile-01](https://datatracker.ietf.org/doc/draft-ietf-scitt-receipts-mmr-profile/)
with `MMR_SHA256`. `src/mmr.c` is a direct port of the draft's Python, and `make test` checks it
against the draft's Appendix A and the working group's known answers
(`tools/known-answers.json` at commit `9a59a3d` of
[ietf-wg-scitt/draft-ietf-scitt-receipts-mmr-profile](https://github.com/ietf-wg-scitt/draft-ietf-scitt-receipts-mmr-profile),
converted by `tools/mmr_vectors.py`).

### Numbering

- Nodes are numbered from 0 in postorder; the **index** of a node never changes. `pos` = index + 1.
- A **size** is a node count. Only **complete** sizes (every node has its parent) have an
  accumulator or proofs. Leaf `e` (0-based, = `_ledger.seq`) is node `2e − popcount(e)`; after it
  is appended, the size is `2(e+1) − popcount(e+1)`.
- Sizes are limited to below 2⁶², so peak heights stay below 63 (draft §2).

### Hashes

`H` is SHA-256. `be64(x)` is `x` as 8 bytes, big-endian. `||` is concatenation.

```
leaf  = H(0x00 || be64(pos) || H(ts_leaf_data) || entry_digest)     # 73 bytes in
node  = H(be64(pos) || left || right)                                # 72 bytes in
```

For the ledger:

- `entry_digest = H(entry)`, where `entry` is the `_ledger.entry` BLOB (section 2).
- `ts_leaf_data` is empty, so `H(ts_leaf_data)` is always
  `e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855`. Timestamps live inside the
  entries (`TXN`), where they are hashed anyway.

The leaf includes its own position, so the same entry at two positions has two different leaf
values, and a leaf can't be passed off as an interior node (their inputs differ in length).

### Accumulator

The accumulator of a size is its peaks' values, **highest peak first**: `popcount(leaves)` hashes,
where `leaves` has bit `h` set for each peak of height `h`. It is the ledger's commitment; there is
no single root.

### Proofs as SQL values

The SQL functions (build step 6) pass hashes as BLOBs of 32-byte values end to end:

| Value | Bytes |
|-------|-------|
| Accumulator | peaks, highest first |
| Inclusion proof of node `i` in size `s` | the path from `i` up to its peak (draft §5 `inclusion-path`); may be empty |
| Consistency proof from size `a` to size `b` | the inclusion path of each peak of `a`, in accumulator order, concatenated (draft §7 `consistency-paths`) |

A consistency proof needs no lengths: a peak of `a` higher than the split bit
(`bit_length(leaves_a XOR leaves_b) − 1`) has an empty path, and a peak of height `h` below it has
a path of `split − h` hashes. The right peaks of `b` (draft §7 `right-peaks`) come from `b`'s
accumulator, which the verifier is given.

The draft's CBOR/COSE receipts can be built from these values later without changing any hash.

### What a consistency proof does not prove

- **The right peaks.** The peaks of `b` to the right of the proven ones hold new entries; no
  proof about `a` can vouch for them.
- **The size `b`.** A few wrong sizes fold to the same roots (draft §12, and the `confusable_sizes`
  known answers). Take `b` from the same trusted source as `b`'s accumulator, never from the
  party being checked.
- **Anything, from size 0.** The empty tree is consistent with every accumulator.

## 2. Entries

Each `_ledger.entry` is one deterministic CBOR array (RFC 8949 §4.2.1) whose first element is
the entry type. Readers reject anything else: `src/codec.c` decodes, re-encodes and compares the
bytes. The types are listed in [DESIGN.md](DESIGN.md#entry-format-deterministic-cbor); the ones
written so far are fixed here.

### Values

| SQLite | CBOR |
|--------|------|
| NULL | `f6` |
| INTEGER | major type 0 or 1, shortest |
| REAL | shortest float that keeps the exact value (`f9`, `fa` or `fb`) |
| TEXT, valid UTF-8 | major type 3 |
| TEXT, not valid UTF-8 | tag 49645 + byte string of its bytes (tag not yet registered with IANA) |
| BLOB | major type 2 |

### Row changes

```
INSERT  [1, tbl, key, P]          P = new_row
UPDATE  [2, tbl, key, mask, P]    P = [old_vals, new_vals]   (changed columns only)
DELETE  [3, tbl, key, P]          P = old_row
```

- `tbl` comes from the table's `TRACK` entry; `key` is the primary-key values in `PRIMARY KEY`
  order (for UPDATE, the old values); rows hold the stored columns in table order (generated
  columns are left out).
- `mask` bit `i` = column `i` changed. An unsigned integer; beyond 64 bits, a positive bignum
  (tag 2, no leading zero bytes).
- Erasable ledgers: `P` is replaced by `h'<32 bytes>'` = `SHA-256(salt || cbor(P))`.

Example, `INSERT INTO t VALUES (1, 'a')` with `tbl` 1: `84 01 01 81 01 82 01 61 61`.

### TRACK, UNTRACK

```
TRACK    [5, tbl, name, create_sql]     create_sql as in sqlite_schema
UNTRACK  [6, tbl]
```

### SCHEMA

```
SCHEMA  [4, stmt / null, [[type, name, old_sql / null, new_sql / null (, old_name)], ...]]
```

- `stmt` is the text given to `ledger_exec`, or null when the change was detected (made
  without `ledger_exec`).
- One item per changed object in `main.sqlite_schema`, ordered by `name` then `type` (binary).
  `old_sql` is null for a new object, `new_sql` for a dropped one. A renamed table has a fifth
  element, its old name.
- The ledger's own objects (`_ledger*`) and SQLite's (`sqlite_*`) are left out.

### REWIND

```
REWIND  [7, target_seq, size_before, peaks_before, reason / null]
```

- Written by `ledger_rewind(target_seq, reason)` after the row changes that undo entries
  `target_seq + 1` to `size_before - 1`, in the same transaction.
- `size_before` is the number of entries before the rewind started; `peaks_before` is the
  accumulator at that size (§1), as one byte string, so the entry names the exact log it undid.
- `reason` is text, or null.

### INIT (seq 0)

```
[0, format_version, [[name, value], ...]]
```

Options are sorted by name (bytewise) and every known option is present. Format version 1 has
two, both booleans. The default ledger's entry is 27 bytes:

```
83                          array(3)
   00                       INIT
   01                       format_version 1
   82                       array(2)
      82 68 6572617361626c65 f4         ["erasable", false]
      82 69 726f775f696e646578 f4       ["row_index", false]
```

A reader must refuse a log whose `INIT` has a version or option name it doesn't know.

### TXN

```
[8, ts]        ts = milliseconds since 1970-01-01 UTC, from SQLite's clock
```

Every entry after `INIT` belongs to the nearest `TXN` before it. Each transaction that writes to
the ledger starts with exactly one; a `ROLLBACK TO` that removes it causes a new one to be written.
`INIT` is not preceded by a `TXN`. A present-day timestamp needs 8 bytes, so a `TXN` entry is
11 bytes (`82 08 1b` + 8).


### JSON inspection

`ledger_entry_json(entry)` returns the entry array as JSON. CBOR text and numbers become
JSON strings and numbers. BLOBs and invalid UTF-8 text use `{"$b":"<base64>"}`.
A row payload commitment uses `{"$commit":"<base64>"}` because the original row values
are separate from the entry. Positive bignums use `{"$uint":"<base64>"}` with a
big-endian unsigned magnitude. Non-finite reals use `{"$real":"<name>"}`, with
`Infinity`, `-Infinity`, or `NaN` as the name. Finite reals always have a decimal point or
exponent (`1.0`), use the fewest of 15–17 significant digits that read back exactly (`0.1`), and
keep the sign of zero (`-0.0`).

`ledger_changes` and `ledger_history` write values the same way (one renderer,
`src/entry_json.c`).

### ERASE and CHECKPOINT

```
ERASE       [9, tbl, key, reason / null]
CHECKPOINT  [10, size, peaks, file_sha256]
```

An ERASE covers matching row entries earlier in the ledger for the given table id.
In a committed UPDATE, the writer may append the new key array after the commitment
when a primary key changes. In that case ERASE matches either key. Vault deletion
does not change the committed entries.

A checkpoint covers the first `size` leaves. `peaks` is the accumulator in format
section 1 and `file_sha256` is the SHA-256 of the standalone compact SQLite file.
The file path is supplied by the caller and is not part of the receipt.
