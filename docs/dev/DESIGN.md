# sqlite-ledger design and implementation plan

Status: steps 0–9, 12 and 13 are built; 10, 11 and 14 are not (see Build order). The user
documentation is [../ledger.md](../ledger.md) and [../fileformat.md](../fileformat.md); this file
covers the decisions behind it, the order of the work, and what is still open.

## Decisions

| Topic | Decision |
|-------|----------|
| Log structure | Merkle Mountain Range per `draft-ietf-scitt-receipts-mmr-profile` (the successor of `draft-bryce-cose-receipts-mmr-profile-02`) |
| Hash | SHA-256, vendored (`vendor/sha-2`) |
| Entry encoding | Deterministic CBOR (RFC 8949 §4.2.1), arrays only, no maps, via vendored QCBOR 1.7.0 |
| Leaf | One leaf per row change, plus one per init / transaction / schema / track / rewind / erase event |
| Capture | `AFTER` triggers calling `ledger_append()`; `recursive_triggers` on |
| Configuration | Set once by `ledger_init()`, written as entry 0 (`INIT`), never changed |
| Schema changes | Logged: through `ledger_exec()`, with automatic detection as a fallback |
| Rewind | Inverse replay over the whole database, written as new logged changes plus a `REWIND` entry |
| Erasure | Optional, for the whole ledger (`erasable` config). Row data is committed by salted hash, values live in a deletable vault |
| Querying | Change feed and row history (built); diff, as-of, SQLite changeset export (planned) |
| Checkpoints / snapshots | Verified compact database copies for non-erasable ledgers |
| Actor / "who" | Not in scope |

## Guarantees and limits

- **Ordinary writes can't skip the log.** Tracked tables' triggers call `ledger_append()`, which
  only exists while the extension is loaded. On a connection without the extension, a write to a
  tracked table fails with `no such function`.
- **Temp tables can't intercept the ledger.** All of the extension's SQL names its tables as
  `main._ledger…`, so a `temp` table with the same name (made before the extension was loaded;
  afterwards the authorizer refuses it) is never read or written. Tested in `test/test_store.c`.
- **Detected, not prevented:** dropping triggers from a connection without the extension, editing
  the file directly, or rewriting the ledger. `ledger_check()` finds the first two. Peaks recorded
  outside the database (`ledger_verify_consistency`) find the third.
- **Out of scope:** virtual tables, temp tables, and rowid tables without a declared `PRIMARY KEY`
  or `INTEGER PRIMARY KEY` (`VACUUM` can renumber their rowids). Generated columns are not logged.

## Configuration: `ledger_init(json)`

```sql
SELECT ledger_init('{"erasable": true}');   -- optional; must come before the first ledger_track
```

- Creates the ledger tables and appends `INIT [0, format_version, config]` at seq 0. If it is never
  called, the first `ledger_track` calls it with `{}`.
- `config` is an array of `[name, value]` pairs, sorted by name (bytewise UTF-8), names unique.
  **Every known option is written out, including defaults**, so entry 0 alone says how to read the
  rest of the log.
- The configuration can never change. A second `ledger_init` fails.
- `ledger_init` rejects unknown names. Readers (the extension, verifiers) refuse a log whose `INIT`
  holds a name they don't know, because an option may change how later entries are read. A new
  option therefore needs a new reader, and bumps the format's minor version.
- `_ledger_meta` caches the configuration; `ledger_check()` compares the cache with entry 0.

| Option | Type | Default | Meaning |
|--------|------|---------|---------|
| `erasable` | bool | `false` | Row data is stored as a salted hash; values live in `_ledger_vault` and can be erased |
| `row_index` | bool | `true` if `erasable`, else `false` | Keep `_ledger_rowidx` so history and erase don't scan the whole log |

## Capturing changes

| Case | Mechanism |
|------|-----------|
| INSERT, UPDATE, DELETE, UPSERT | `AFTER` triggers |
| `REPLACE` / `ON CONFLICT REPLACE` deletes | DELETE triggers fire only with `PRAGMA recursive_triggers=ON`; the extension sets it on every connection that loads it |
| FK `ON DELETE CASCADE` / `SET NULL` | Fire the child table's triggers (logged if the child table is tracked) |
| `DELETE FROM t` (truncate) | SQLite skips its fast truncate path when triggers exist, so each row is logged |
| Primary-key change | Logged as an UPDATE whose changed columns include the key; `key` holds the old key |
| UPDATE that changes nothing | Not logged. "Changed" compares type too, so `1` → `1.0` is logged |
| Rows already in a table when it is tracked | `ledger_track` logs an INSERT for each, after `TRACK`, so the log always describes whole tables |

All of these are tested entry by entry in `test/sql/track.sql`.

**How the triggers call the extension.** Each tracked table gets three `AFTER` triggers that call
the internal `_ledger_append()` with every value positionally (INSERT: new key, new row; UPDATE:
old key, new key, old row, new row; DELETE: old key, old row). No lookups happen per row. Limits:

- SQLite caps function arguments (`SQLITE_MAX_FUNCTION_ARG`: 1000 since 3.48, 127 before), so a
  table can have at most about (limit − 3) / 2 − key columns: ~60 columns on older SQLite.
  `ledger_track` refuses wider tables. *Upgrade path:* split the call across several statements.
- `_ledger_append` is not `SQLITE_INNOCUOUS` (it writes). With `PRAGMA trusted_schema = OFF`,
  writes to tracked tables therefore fail instead of going unlogged.
- The authorizer restricts `_ledger_append` to tracking triggers and keeps
  `recursive_triggers` enabled. Tracked primary keys must contain no NULL values so replay has
  a stable identity for every row.

### Transactions

SQLite allows one writer at a time, so a transaction's entries are always next to each other in
the log. The first logged write of each transaction appends `TXN [8, ts]`; every entry up to the
next `TXN` belongs to that transaction. The timestamp is stored once per transaction, not per row.

- A commit hook and a rollback hook clear the connection's "header written" flag. SQLite can't
  chain hooks, so the ledger owns both: applications must not set them on a ledger connection.
  If one is replaced, the next logged write fails instead of writing a wrong grouping.
- `ledger_append` already reads the log size. If a `ROLLBACK TO` removed the header (its seq is no
  longer below the size), the next append writes a new one.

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
4. **`ledger_check()`** reports any schema drift that has not been logged yet, and stale or
   missing tracking triggers.

As built (`src/schema.c`):
- `_ledger_schema` mirrors `main.sqlite_schema` as of the last logged change, without the
  ledger's own objects (`_ledger*`) and SQLite's (`sqlite_*`). The `SCHEMA` diff is computed
  against it, ordered by name then type. The schema at `INIT` is not logged; `TRACK` holds each
  tracked table's `CREATE`.
- A table that disappears while another appears with the same root page is a rename: one item,
  `[type, new_name, old_sql, new_sql, old_name]`. Tracking follows renames; dropping a tracked
  table ends its tracking (no `UNTRACK` entry: the `SCHEMA` entry says it).
- `ledger_exec` drops every tracking trigger before running the DDL and makes them again after,
  because `ALTER TABLE … DROP COLUMN` fails on a trigger that names the column.
- It runs statements that change the schema, or only read. It refuses other writes, transaction
  control, `ATTACH`, DDL on `_ledger*` objects, and renames to `_ledger*` names.
- The authorizer refuses DDL on `main` only once this connection has seen the ledger tables,
  with SQLite's own message, `not authorized`. DDL on `temp` and attached databases is allowed.
- SQLite keeps one authorizer per connection. An application that sets its own replaces this
  one; fallback detection then logs its DDL instead.
- **Stale triggers.** A connection without the extension can still run `ALTER TABLE … ADD
  COLUMN` on a tracked table: SQLite doesn't re-check triggers for it. Its own writes to the table
  fail (`_ledger_append` is missing there), but the triggers no longer name every column. Writes
  through them would log rows without the new column, and an UPDATE of only that column would
  not be logged at all. So `_ledger_tables.sql` records the table SQL the triggers were made for.
  When fallback detection runs (from a trigger, where DDL isn't safe) and finds a tracked table
  whose SQL changed, or whose triggers are missing, it refuses the write: *"t was changed without
  ledger_exec(), so changes to it can't be logged; run SELECT ledger_exec('') to resume"*. Every
  top-level call (`ledger_exec`, `ledger_track`, `ledger_untrack`) logs the change and remakes
  such triggers. Tested in `test/test_store.c`.
- Not detectable in the write path: an outside connection dropping a tracking trigger and then
  writing. Nothing calls the extension, so `ledger_check()` reports it (schema and table checks).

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
INIT     [0, format_version, [[name, value], ...]]      # seq 0 only
INSERT   [1, tbl, key, P]         P = new_row
UPDATE   [2, tbl, key, mask, P]   P = [old_vals, new_vals]   # changed columns only
DELETE   [3, tbl, key, P]         P = old_row
SCHEMA   [4, stmt / null, [[type, name, old_sql / null, new_sql / null (, old_name)], ...]]
TRACK    [5, tbl, name, create_sql]
UNTRACK  [6, tbl]
REWIND   [7, target_seq, size_before, peaks_before, reason]
TXN      [8, ts]                                        # starts each transaction
ERASE    [9, tbl, key, reason / null]
CHECKPOINT [10, size, peaks, file_sha256]
```

- `tbl` is a small integer assigned by `TRACK`, so table names are not repeated in every entry.
- `ts` is milliseconds since the Unix epoch, set by the writer, so it carries no more trust than
  the writer does.
- `key` is an array of primary-key values. Rows are arrays in column order, without generated
  columns. `mask` has bit `i` set if column `i` changed. It is an unsigned integer, or for
  tables wider than 64 columns, when needed, a positive bignum (tag 2), which is CBOR's own
  deterministic form for larger integers.
- Entry types 1–3 hold exactly what both replay (forward) and rewind (backward) need.
- Readers ignore extra trailing elements in an entry they otherwise understand, so later versions
  can add fields.

Leaf and node hashes follow the draft exactly (MMR_SHA256, empty `ts-leaf-data`, entry digest
= `SHA-256(entry_cbor)`); see [fileformat.md](../fileformat.md).

### Erasable mode

With `erasable: true`, `P` in INSERT/UPDATE/DELETE is replaced by the 32-byte byte string
`SHA-256(salt || cbor(P))`. No tag is needed: `INIT` says the ledger is erasable. The 16-byte salt
comes from `sqlite3_randomness`, which also works on wasm. The salt and `cbor(P)` go in
`_ledger_vault`.

- One hash per change, not per value: about 35 bytes in the entry plus the vault row.
- `ledger_erase(tbl, key, reason)` deletes the vault rows of every change to that key and appends
  `ERASE` and returns the number of deleted vault rows. The tree and all proofs stay valid.
  A newly recorded key-changing UPDATE commits both keys so the change can be erased under either.
  Older UPDATE entries without a committed new key can be erased under the recorded old key.
- Primary keys, table names and schema SQL stay in plain text: history, rewind and changeset
  export need the key. Use surrogate keys for tables that hold personal data.
- Rewind refuses to restore an erased change. Query functions show an erased change as
  `{"$erased": true}`.

### Storage

```sql
_ledger_meta(key TEXT PRIMARY KEY, value)                -- cached config, schema_version, ...
_ledger_schema(type, name, tbl_name, rootpage, sql)      -- sqlite_schema as last logged
_ledger_columns(tbl, seq, cols, keys)                    -- column names per trigger version
_ledger(seq INTEGER PRIMARY KEY, entry BLOB NOT NULL)    -- seq = 0-based leaf index
_ledger_mmr(idx INTEGER PRIMARY KEY, hash BLOB NOT NULL) -- interior nodes only
_ledger_vault(seq INTEGER PRIMARY KEY, salt BLOB NOT NULL, payload BLOB NOT NULL)  -- erasable only
_ledger_rowidx(tbl, key BLOB, seq, PRIMARY KEY (tbl, key, seq)) WITHOUT ROWID       -- row_index only
```

Leaf hashes are not stored, because they can be recomputed from `entry`. `_ledger_mmr` holds
interior nodes only, about 32 bytes per change. Later, a setting could store only nodes at height
≥ k, saving about 2ᵏ× the space but making each proof rehash up to 2ᵏ leaves.

Guard triggers on every ledger table `RAISE(ABORT)` on any write the extension isn't making itself
(it sets a flag that the internal function `_ledger_writing()` reports). `_ledger`, `_ledger_mmr`
and `_ledger_rowidx` also refuse every update and delete. On a connection without the extension the
guards fail with `no such function`, which also blocks the write.

## Integrity check: `ledger_check()`

Returns every problem found; none means intact (a JSON array, see *As built*).

1. **Tree:** recompute every leaf and interior node, then compare the peaks. O(n).
2. **Table contents:** replay the ledger into temporary tables and compare them with the real
   tables. An explicitly supplied, verified checkpoint seeds replay so only later row
   changes are applied. The tree and schema checks still inspect the log.
3. **Schema:** compare the tracked triggers and `sqlite_schema` with the last `SCHEMA`/`TRACK`
   entries.
4. **Config:** `_ledger_meta` matches entry 0.
5. **Vault (erasable):** every vault row hashes to its commitment; every missing row is covered by
   an `ERASE`.
6. **Outside anchor:** `ledger_verify_consistency(old, new, proof, old_peaks, new_peaks)` against
   peaks stored somewhere else. O(log n) per old peak.

A per-table running hash was rejected: adding up 256-bit hashes can be forged (Wagner's
generalized birthday attack), and the secure version (LtHash) needs about 2 KB of state per table.

### As built

`ledger_check()` is a scalar function returning a JSON array of problems, `[]` when intact:
`{"check": "tree" | "entry" | "config" | "vault" | "schema" | "table", "seq": n | null,
"detail": "..."}`. Rows: `SELECT value FROM json_each(ledger_check())`. (A scalar, not a
table-valued function: no virtual table code; `json_each` gives the rows.)

- **Entries:** seq runs from 0 without gaps; every entry is deterministic CBOR of a known type
  and shape; entry 0 is a valid `INIT` and `_ledger_meta` matches it; entry 1 is a `TXN`; every
  row change names a table tracked at that point; `TRACK`/`UNTRACK`/`SCHEMA` replayed give
  `_ledger_tables`.
- **Tree:** each `_ledger_mmr` node hashes its two children (leaves recomputed from the entries),
  and there are exactly as many nodes as the entry count needs. Without peaks stored elsewhere
  this can't catch a rewrite that recomputes every node, nor a changed entry that is still a
  lone peak; the table replay catches the second for row changes.
- **Vault:** each available vault row hashes to its commitment and decodes. Every missing
  payload must have a later matching ERASE entry, and no covered payload may still exist.
  Replay tracks erased keys without reconstructing their erased row values.
- **Schema:** compares `sqlite_schema` with the mirror and the last recorded definitions.
  It compares the complete SQL of each tracking trigger with the expected definition.
- **Tables:** each tracked table is replayed from its `TRACK` entry in a private in-memory
  database, created from the logged `CREATE` and moved through each logged change to it. Each
  UPDATE's and DELETE's old values must match the replayed row, each INSERT's key must be new.
  The result is compared with the real table row by row (as CBOR), naming each differing key.
- Cost: O(n) entries, one read of each tracked table. The log is read once per tracked table
  (ponytail: one pass for all tables if this is slow). At most 1000 problems are listed.
- Replaying a schema change maps columns by position when the count is unchanged (a column
  rename), else by name. Several renames and adds to one table in a single `ledger_exec` can
  defeat this; the check then reports those rows, falsely. `CREATE` statements that need
  functions or collations only the application defines can't be replayed and are reported.

## Rewind: `ledger_rewind(seq, reason)`

The rewind is a compensating transaction, like `git revert`. History is never deleted.

1. Open a savepoint and turn on `PRAGMA defer_foreign_keys`.
2. Walk entries `size-1` down to `seq+1` and apply each inverse: INSERT becomes DELETE, DELETE
   becomes INSERT of `old_row`, UPDATE writes back `old_vals`. These writes fire the triggers, so
   every one of them is logged.
3. Append `REWIND [target_seq, size_before, peaks_before, reason]`.
4. Release. Any error rolls back the whole rewind, leaving no partial rewind and no log entry.

It refuses to rewind across a `TRACK` or `UNTRACK` entry, a `SCHEMA` entry that alters or drops a
tracked table (other DDL is allowed; decision R1), or an erased change. The target must be the
end of a transaction (R7), and tables with other triggers are refused (R2).
Rewinding a rewind works, because it is just more entries. Cost is O(changes since `seq`).

**As built** (step 8, `src/check.c`, tests in `test/sql/rewind.sql`, `rewind_erasable.sql`):

- `ledger_rewind(seq, reason)` returns the number of row changes undone. `seq` must be an
  integer from 0 to `ledger_size() - 1`; the last entry is allowed and undoes nothing (the
  `REWIND` is still written). `reason` may be NULL.
- First it logs any DDL made without `ledger_exec` (and remakes stale triggers), so that DDL
  then blocks the rewind like any other `SCHEMA` entry. A TEMP trigger on a table being
  rewound also blocks rewind, since it could cause an unplanned connection-local side effect.
- Each undo must find the row exactly as the change left it: a `DELETE` of the whole row as
  inserted, an `UPDATE ... WHERE` the new key and new values, an `INSERT OR ABORT` (the `OR`
  overrides a table's own `ON CONFLICT REPLACE`). If a row was changed without being logged,
  the rewind stops, names the entry, and points at `ledger_check()`. Nothing is written.
- `TXN`, `REWIND`, `ERASE`, and `CHECKPOINT` entries are skipped. An erasable ledger reads the old values from
  the vault; a change with no vault row (erased) stops the rewind.
- Foreign keys are deferred (`PRAGMA defer_foreign_keys`) and checked when the rewind's
  savepoint is released. If the result breaks one, the rewind fails and leaves nothing.
- To undo a rewind, rewind to `size_before - 1`.
- `ledger_check()` now checks each `REWIND`: its shape, and that `peaks_before` is the
  accumulator at `size_before`. It does not check that the entries in between are the exact
  inverse; replaying the tables already checks the values.

Settled (were ISSUES R1, R2, R7):
- R1: only a `SCHEMA` entry that alters or drops a table that is or was tracked blocks a rewind
  (`CREATE INDEX`, untracked tables and renames don't). `TRACK`/`UNTRACK` still block.
- R2: a table to be rewound that has other triggers (main or temp) is refused: they would run
  on the undo writes. Drop the trigger, rewind, and make it again.
- R7: the target must be the last entry of a transaction (the last entry, or one followed by a
  `TXN`): only states that existed can be restored.

Open issues and edge cases: the remaining R rows in [ISSUES.md](ISSUES.md).

## Checkpoints

`ledger_checkpoint(path)` requires an absolute path and autocommit. It uses a SQLite
backup and `VACUUM INTO` to create a compact copy of main. It verifies the source and
the exported image, then appends a receipt for the captured prefix and the SHA-256
of the exact file bytes. The return value is the CHECKPOINT entry sequence.
The file and the live ledger are separate, so a failed receipt append may leave an
unverified file. No snapshot is created for an erasable ledger because a backup
would preserve vault payloads past their erasure.

`ledger_checkpoint_verify(path)` checks the file digest and recorded peaks.
`ledger_check(path)` reads the verified image and skips replaying tracked rows
already represented by that snapshot. Rewind can cross a checkpoint receipt and
still records every compensating row change.

## Query functions

Use `ledger_entry_json(entry)` to inspect canonical entry bytes as a JSON array. This
function reads the entry bytes alone. See [fileformat.md](../fileformat.md) for the binary and
non-finite value representations.

| Function | Returns | How |
|----------|---------|-----|
| `ledger_changes(since_seq)` | seq, txn, ts, op, tbl, key, old, new | Scan the log in order (change feed) |
| `ledger_history(tbl, key)` | every change to one row | `_ledger_rowidx` if enabled, else a full scan |
| `ledger_diff(a, b)` | tbl, key, net op, old, new | Fold the changes between `a` and `b` into one net change per key |
| `ledger_as_of(tbl, seq)` | key, row | Live table minus the changes after `seq`; checkpoints speed it up |
| `ledger_changeset(a, b)` | BLOB | SQLite's changeset format, written by the extension (the session API is not available to loadable extensions) |

### As built: `ledger_changes`, `ledger_history` (step 9)

Table-valued functions (eponymous virtual tables, `src/query.c`), tested in `test/sql/query.sql`
and `query_erasable.sql`:

```sql
SELECT * FROM ledger_changes(since_seq);  -- entries after since_seq; no argument: all
SELECT * FROM ledger_history('t', 42);    -- one-column key: the value
SELECT * FROM ledger_history('w', '[1, "x"]');  -- composite key: a JSON array, in key order
```

- Columns `seq, txn, ts, op, tbl, key, old, new`. `txn` is the seq of the transaction's `TXN`
  entry, `ts` its timestamp. `INIT` and `TXN` entries are not rows. `op` is `insert`, `update`,
  `delete`, `schema`, `track`, `untrack`, `rewind`, `erase` or `checkpoint`.
- `key` is a JSON array. Row changes: `old`/`new` are objects keyed by column name (an
  UPDATE's hold the changed columns only). Other entries: `new` is a JSON array of the entry's
  fields after the type.
- JSON values are written as `ledger_entry_json` writes them (fileformat.md, "JSON Inspection"):
  BLOBs and non-UTF-8 text `{"$b": "<base64>"}` (decision R), infinities
  `{"$real": "Infinity"}`, reals with a decimal point and the fewest exact digits. Row data that was erased
  (with a matching ERASE entry) is `{"$erased": true}`. An unexplained missing or mismatched vault payload is an error.
- **Column names at the time of the change.** An entry's values follow the column list of the
  triggers that logged it. Whenever triggers are made, the extension records that list (and the
  key's column positions) in `_ledger_columns`, keyed by table and the seq it applies from.
  Rows logged by `ledger_track`'s snapshot come just before the first version and use it.
- `ledger_history` finds a row before and after a primary-key change. With the row index it
  reads only that row's entries; without, it decodes the whole log.
- Settled: Q3 (a text key matches an integer key with the same value, and the reverse) and Q6 (a
  name stays with its table: `ledger_track` refuses a name an earlier tracked table had).
- Open issues: the remaining Q rows in [ISSUES.md](ISSUES.md).

## Build order

Each step ships with its tests and must pass CI (native and wasm) before the next starts.

| # | Step | Depends on | Notes |
|---|------|-----------|-------|
| 0a | ~~Settle the format decisions~~ (accepted) | — | |
| 0b | ~~Read the draft~~ (-01); `docs/fileformat.md` (was FORMAT.md): done | 0a | The format is fixed from here. ~~DDL from a SQL function~~ and ~~CBOR library~~ done |
| 0c | ~~CI: ASan/UBSan, fuzz job, wasm tests~~ | — | Running on every push |
| 1 | MMR core `src/mmr.c` (no SQLite): append, peaks, proofs, verification | 0b | Done: WG known answers; every proof to 2⁸ leaves, pairs to 2⁷, sizes near 2¹⁰ |
| 2 | Entry codec `src/codec.c`: all types, commitment form, canonical decode, JSON decoder | 0b | Canonical encoder and item decoder in `codec.c`; SQL JSON renderer in `entry_json.c` |
| 3 | Storage and `ledger_append`: `ledger_init`, tables, guard triggers, vault, `TXN` headers, hooks | 1, 2 | Done (`src/store.c`); test build adds `ledger_test_append` |
| 4 | Tracking: `ledger_track`/`ledger_untrack`, row index | 3 | Done (`src/track.c`); every case tested |
| 5 | Schema logging: `ledger_exec`, authorizer, fallback detection | 4 | Done (`src/schema.c`, `test/sql/schema.sql`) |
| 6 | Proofs: `ledger_size`, `ledger_peaks`, `ledger_prove`, `ledger_consistency`, `ledger_verify_*` | 1, 3 | Done (`src/proof.c`) |
| 7 | `ledger_check()` | 4–6 | Done (`src/check.c`); tamper tests in `test/sql/check_tamper.sql`, `check_erasable.sql` |
| 8 | `ledger_rewind()` | 5, 7 | Done (`src/check.c`); R1, R2, R7 settled; the rest in ISSUES.md |
| 9 | `ledger_changes`, `ledger_history` | 4 | Done (`src/query.c`); Q3, Q6 settled; the rest in ISSUES.md |
| 10 | `ledger_diff`, `ledger_as_of` | 9 | |
| 11 | `ledger_changeset` | 10 | Checked against SQLite's session extension in a test-only build |
| 12 | `ledger_erase` | 7, 8 | Implemented with vault checks and rewind refusal |
| 13 | Checkpoints: verified `VACUUM INTO` snapshot and replay baseline for `ledger_check` | 7, 8 | Implemented |
| 14 | Benchmarks (per row, per transaction, both modes), release files, docs | all | v0.1 |

## Decisions log

**Format decisions: accepted 2026-12-13.**

| # | Decision | Accepted |
|---|----------|----------|
| A | `TXN` header entry per transaction | Yes |
| D | Timestamp only in `TXN` | Yes |
| E | Room to grow | `format_version` + options in `INIT`; trailing elements ignored |
| M | One header per transaction: ~30 bytes extra on single-row autocommit writes | Accept |
| V | Default when `ledger_init` isn't called | `{}` (not erasable) |
| W | Primary keys in plain text in erasable mode | Yes; document surrogate keys |

Also accepted: leaf hashes follow draft -01 exactly (fileformat.md, The Tree).

**Don't change the format (proposed; open until the step that needs them):**

| # | Decision | Proposed |
|---|----------|----------|
| F | Signing (algorithm, library that builds for wasm, key location) | After v0.1; signatures sit outside entries |
| G | Hash algorithm | SHA-256 only; a format version can change it |
| H | Interior-node storage density | Store all; revisit with step 14 numbers |
| I | Rewind across schema changes | Refuse |
| J | Tables without a declared primary key | Reject |
| K | Minimum SQLite version | 3.38; confirm in step 4 |
| L | Distribution | GitHub releases; packaging later |
| R | BLOB / non-UTF-8 text in JSON output | `{"$b": "<base64>"}` |
| S | Shape of `ledger_as_of` | Fixed columns `(key, row JSON)` |
| T | `ledger_changeset` across a schema change | Refuse; caller splits the range |
| U | Commit/rollback hooks vs the application's own | **Settled:** chaining is impossible (`sqlite3_commit_hook` returns only the previous argument, not the function). The ledger owns both hooks; if anything replaces them, logged writes fail |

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
- `ledger_init`, `ledger_track`, `ledger_untrack`, `ledger_exec`, `ledger_rewind` and
  `ledger_erase` must be called as `SELECT ledger_xxx(...)` with no `FROM`. Before running
  anything, they check `sqlite3_stmt_busy` on the connection's other statements and return a clear
  error if any is still running.
- `ledger_exec` wraps its work in a savepoint, so a failure rolls back both the DDL and its
  `SCHEMA` entry together.
- The fallback schema detection in `ledger_append()` (called from triggers) only writes rows, so
  it is unaffected.
