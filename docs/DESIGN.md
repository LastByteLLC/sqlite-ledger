# sqlite-ledger design and implementation plan

Status: agreed design, not yet implemented. The README covers what the extension does and how to
use it; this file covers the decisions behind it and the order of the work.

## Decisions

| Topic | Decision |
|-------|----------|
| Log structure | Merkle Mountain Range per `draft-ietf-scitt-receipts-mmr-profile` (the successor of `draft-bryce-cose-receipts-mmr-profile-02`) |
| Hash | SHA-256, vendored (`vendor/sha-2`) |
| Entry encoding | Deterministic CBOR (RFC 8949 §4.2.1), arrays only, no maps, via vendored QCBOR 1.7.0 |
| Leaf | One leaf per row change, plus one per schema / track / rewind event |
| Capture | `AFTER` triggers calling `ledger_append()`; `recursive_triggers` on |
| Schema changes | Logged: through `ledger_exec()`, with automatic detection as a fallback |
| Rewind | Inverse replay over the whole database, written as new logged changes plus a `REWIND` entry |
| Checkpoints / snapshots | Later (step 9) |

## Guarantees and limits

- **Ordinary writes can't skip the log.** Tracked tables' triggers call `ledger_append()`, which
  only exists while the extension is loaded. On a connection without the extension, a write to a
  tracked table fails with `no such function`.
- **Detected, not prevented:** dropping triggers from a connection without the extension, editing
  the file directly, or rewriting the ledger. `ledger_check()` finds the first two. Peaks recorded
  outside the database (`ledger_verify_consistency`) find the third.
- **Out of scope:** virtual tables, temp tables, and rowid tables without a declared `PRIMARY KEY`
  or `INTEGER PRIMARY KEY` (`VACUUM` can renumber their rowids). Generated columns are not logged.

## Capturing changes

| Case | Mechanism |
|------|-----------|
| INSERT, UPDATE, DELETE, UPSERT | `AFTER` triggers |
| `REPLACE` / `ON CONFLICT REPLACE` deletes | DELETE triggers fire only with `PRAGMA recursive_triggers=ON`; the extension sets it on every connection that loads it |
| FK `ON DELETE CASCADE` / `SET NULL` | Fire the child table's triggers (logged if the child table is tracked) |
| `DELETE FROM t` (truncate) | SQLite skips its fast truncate path when triggers exist, so each row is logged |
| Primary-key change | Logged as an UPDATE whose changed columns include the key; `key` holds the old key |

### Schema changes

Any change to `sqlite_schema` is recorded, not only changes to tracked tables.

1. **`ledger_exec(sql)`** is the supported path. Inside a savepoint it reads `sqlite_schema`, runs
   the DDL, reads `sqlite_schema` again, and appends a `SCHEMA` entry with the statement and each
   object's old and new SQL. It then regenerates the triggers of any affected tracked table. For
   example, `ADD COLUMN` changes the trigger's column list, and the new triggers are covered by
   the same entry.
2. **Authorizer.** On connections with the extension loaded, `sqlite3_set_authorizer` rejects DDL
   that does not come through `ledger_exec()`.
3. **Fallback detection.** `ledger_append()` compares `PRAGMA schema_version` with the value
   recorded last time. If they differ, it first appends a `SCHEMA` entry with the diff of
   `sqlite_schema` (statement unknown). This catches DDL made from connections without the
   extension, the next time a logged write happens.
4. **`ledger_check()`** reports any schema drift that has not been logged yet.

## Entry format (deterministic CBOR)

Every entry is a CBOR array whose first element is the entry type. Integers use the shortest
encoding. Floats use the shortest form that keeps the exact value (f16, f32 or f64). Lengths are
always definite. Maps are not used, so there are no key-ordering rules to get wrong. The decoder
rejects any encoding that is not canonical. QCBOR 1.x encodes canonically, including shortest
floats (`test/test_cbor.c`), but its decoder accepts non-canonical input. So the codec decodes,
re-encodes and compares bytes; any difference is rejected. QCBOR 2.0 (in beta) adds a
deterministic decode mode that could replace this check.

SQLite value to CBOR: `NULL` → simple(22), `INTEGER` → major 0/1, `REAL` → float, `TEXT` → major
3, `BLOB` → major 2. If a `TEXT` value is not valid UTF-8 (SQLite allows that), it is stored as a
byte string under a private tag, so the bytes are kept and the CBOR stays valid.

```
INSERT   [1, tbl, ts, key, new_row]
UPDATE   [2, tbl, ts, key, changed_mask, old_vals, new_vals]   # changed columns only
DELETE   [3, tbl, ts, key, old_row]
SCHEMA   [4, ts, stmt / null, [[type, name, old_sql / null, new_sql / null], ...]]
TRACK    [5, tbl, ts, name, create_sql]
UNTRACK  [6, tbl, ts]
REWIND   [7, ts, target_seq, size_before, peaks_before, reason]
```

- `tbl` is a small integer assigned by `TRACK`, so table names are not repeated in every entry.
- `ts` is milliseconds since the Unix epoch. It is absolute, not relative to the previous entry,
  so each entry can be checked on its own. The writer sets it, so it carries no more trust than
  the writer does.
- `key` is an array of primary-key values. Rows are arrays in column order, without generated
  columns.
- Entry types 1–3 hold exactly what both replay (forward) and rewind (backward) need.

Leaf hash = `SHA-256(0x00 || entry_cbor)`. Interior node = `SHA-256(pos_be64 || left || right)`
(draft §8.2).

### Storage

```sql
_ledger_meta(key TEXT PRIMARY KEY, value)            -- format version, schema_version, ...
_ledger(seq INTEGER PRIMARY KEY, entry BLOB NOT NULL) -- seq = 0-based leaf index
_ledger_mmr(idx INTEGER PRIMARY KEY, hash BLOB NOT NULL)
```

Leaf hashes are not stored, because they can be recomputed from `entry`. `_ledger_mmr` holds
interior nodes only, about 32 bytes per change. Later, a setting could store only nodes at height ≥ k,
saving about 2ᵏ× the space but making each proof rehash up to 2ᵏ leaves. `BEFORE UPDATE/DELETE`
triggers on the three tables `RAISE(ABORT)` to stop the ledger being edited by mistake.

## Integrity check: `ledger_check()`

A table-valued function that returns one row per problem; an empty result means intact.

1. **Tree:** recompute every leaf and interior node, then compare the peaks. O(n).
2. **Table contents:** replay the ledger into temporary tables and compare them with the real
   tables. O(n) now; checkpoints will later limit this to the changes since the last checkpoint.
3. **Schema:** compare the tracked triggers and `sqlite_schema` with the last `SCHEMA`/`TRACK`
   entries.
4. **Outside anchor:** `ledger_verify_consistency(old, new, proof, old_peaks, new_peaks)` against
   peaks stored somewhere else. O(log n) per old peak.

A per-table running hash was rejected: adding up 256-bit hashes can be forged (Wagner's
generalized birthday attack), and the secure version (LtHash) needs about 2 KB of state per table.

## Rewind: `ledger_rewind(seq, reason)`

The rewind is a compensating transaction, like `git revert`. History is never deleted.

1. Open a savepoint and turn on `PRAGMA defer_foreign_keys`.
2. Walk entries `size-1` down to `seq+1` and apply each inverse: INSERT becomes DELETE, DELETE
   becomes INSERT of `old_row`, UPDATE writes back `old_vals`. These writes fire the triggers, so
   every one of them is logged.
3. Append `REWIND [target_seq, size_before, peaks_before, reason]`.
4. Release. Any error rolls back the whole rewind, leaving no partial rewind and no log entry.

It refuses to rewind across a `SCHEMA`, `TRACK` or `UNTRACK` entry. Rewinding a rewind works,
because it is just more entries. Cost is O(changes since `seq`).

Later (step 9): `ledger_checkpoint()` writes a `VACUUM INTO` snapshot and logs its state hash.
Rewinding far back then compares the live tables with the verified snapshot and applies the
differences as logged writes. `ledger_as_of(table, seq)` gives a read-only view of a table at an
earlier point.

## Build order

Each step ships with its tests and must pass CI (native and wasm) before the next starts.

0. **Spike and spec.** Read `draft-ietf-scitt-receipts-mmr-profile`, then write `docs/FORMAT.md`.
   ~~Check that DDL can run from inside a SQL function~~ (done, see below).
   ~~Choose a CBOR library~~ (QCBOR 1.7.0, vendored).
1. **MMR core** `src/mmr.c` (no SQLite): append, peaks, inclusion and consistency proofs and
   verification. Vectors generated from the draft's Python pseudocode; every proof checked for
   all sizes up to 2¹⁰.
2. **Entry encoder** `src/codec.c`: encode and decode with canonical checks. Round-trip tests, the
   same bytes on native and wasm, and a fuzz target for the decoder.
3. **Storage and append:** the tables, `ledger_append()`, and the guard triggers.
4. **Tracking:** `ledger_track`/`ledger_untrack`, `recursive_triggers`, and a test for each case
   in "Capturing changes".
5. **Schema logging:** `ledger_exec`, the authorizer, and fallback detection.
6. **Proofs:** `ledger_size`, `ledger_peaks`, `ledger_prove`, `ledger_consistency`,
   `ledger_verify_*`.
7. **`ledger_check()`**, with one tamper test per check.
8. **`ledger_rewind()`**: go forward, rewind, then check that table contents match, the ledger
   only grew, and `ledger_check()` passes.
9. **Checkpoints and `ledger_as_of`.**
10. **Benchmarks** (extra cost per logged row), release files, docs.

## Findings

### DDL from inside a SQL function (step 0)

Tested with a function that calls `sqlite3_exec` on its own connection. Results are the same on
SQLite 3.53.4 (macOS) and 3.45.1 (Ubuntu 24.04).

| Statement run from the function | Caller is `SELECT f(...)` with no table | Caller is reading a table, or the function runs in a trigger |
|---|---|---|
| `CREATE TABLE/TRIGGER/INDEX`, `ALTER TABLE` (add/rename/drop column) | works | works |
| `DROP TRIGGER` | works | works |
| `DROP TABLE`, `DROP INDEX` | works | **fails: `database table is locked`** |
| `SAVEPOINT` … `ROLLBACK TO` inside the function | rolls back the DDL | — |
| DDL inside the caller's `BEGIN` … `ROLLBACK` | rolled back with the caller | — |
| DML (`INSERT`) from a function called by a trigger | works | works |

What this means for the design:
- `ledger_track`, `ledger_untrack`, `ledger_exec` and `ledger_rewind` must be called as
  `SELECT ledger_xxx(...)` with no `FROM`. Before running anything, they check
  `sqlite3_stmt_busy` on the connection's other statements and return a clear error if any is
  still running.
- `ledger_exec` wraps its work in a savepoint, so a failure rolls back both the DDL and its
  `SCHEMA` entry together.
- The fallback schema detection in `ledger_append()` (called from triggers) only writes rows, so
  it is unaffected.
