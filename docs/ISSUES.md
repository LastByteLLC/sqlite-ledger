# Pending issues

Every known open issue, limit and edge case, in one place. Each has an id that the code and
[DESIGN.md](DESIGN.md) refer to. **Status:** *decide* = needs a decision; *documented* = known
behaviour, kept unless someone objects; *ponytail* = deliberate shortcut with a known upgrade
path; *todo* = agreed, not done.

When an issue is settled, move its outcome into DESIGN.md and delete the row here.

## Rewind (step 8)

| # | Issue | Status | Options |
|---|-------|--------|---------|
| R1 | Any `SCHEMA`, `TRACK` or `UNTRACK` in the range blocks a rewind, even `CREATE INDEX` or a change to an untracked table | decide | Block only entries that change a tracked table's columns, or track/untrack one |
| R2 | The application's triggers fire on the undo writes. An `AFTER DELETE` audit trigger adds rows the target state didn't have (logged, so `ledger_check()` passes). A trigger that writes to a table a later undo touches makes the rewind fail (nothing is written) | decide | Refuse when tracked tables have other triggers; or turn triggers off (`SQLITE_DBCONFIG_ENABLE_TRIGGER`) and log directly, but FK actions still need logging |
| R3 | `ON DELETE/UPDATE CASCADE` and `SET NULL` fire on undo writes. The usual cases work (a cascade delete is undone, tested); odd cases fail closed | documented | — |
| R4 | Rowid tables whose key isn't `INTEGER PRIMARY KEY`: a re-inserted row gets a new rowid (rowids aren't logged) | documented | Log the rowid; or recommend `WITHOUT ROWID` |
| R5 | `AUTOINCREMENT` counters (`sqlite_sequence`) aren't rewound | documented | Usually wanted |
| R6 | Inside the caller's transaction, `defer_foreign_keys` stays on until its `COMMIT` (turning it off would forget pending violations) | documented | — |
| R7 | The target can be any entry, including the middle of a transaction | decide | Restrict to `TXN` boundaries |
| R8 | One prepared statement per undone change; the table is described again whenever consecutive entries switch table | ponytail | Cache statements per table if step 14 shows it matters |
| R9 | Undo writes are ordinary changes; only the `REWIND` entry after them says why | documented | By design, like `git revert` |

## Change feed and history (step 9)

| # | Issue | Status | Options |
|---|-------|--------|---------|
| Q1 | `tbl` is the table's *current* name (a dropped table: its last name), not the name when the change was logged. `ledger_history` takes the current name | documented | Add a column with the name at the time (needs the rename history) |
| Q2 | Column names come from `_ledger_columns`, which is written alongside the triggers but isn't in the log. Editing it mislabels `old`/`new`; `ledger_check()` doesn't verify it yet | todo | Check it against the table replay in `ledger_check()` |
| Q3 | `ledger_history` matches the key by value *and type*: `ledger_history('t', '1')` doesn't find integer key 1. No column affinity is applied | decide | Apply the key columns' affinity to the argument |
| Q4 | Composite keys are given as a JSON array, which can't hold a BLOB. A one-column BLOB key works | documented | Accept a CBOR key BLOB too |
| Q5 | Without the row index, `ledger_history` decodes the whole log. In that mode a key change whose row data was erased isn't found under its new key (the new key is in the erased data) | ponytail | Turn on `row_index` (on by default for erasable ledgers) |
| Q6 | `ledger_history(name, …)` covers every table ever tracked under that name: after untrack/track, and also an unrelated table that reused the name after a drop | decide | Restrict to the newest `tbl`, or add a `tbl` id argument |
| Q7 | For entries other than row changes, `new` is the entry's fields as a JSON array (shape per type, see FORMAT.md), not an object | decide | Named objects per type |
| Q8 | Per row: a lookup for the column version, and for `ledger_history` with the row index, a backwards search for the `TXN` | ponytail | Cache version ranges; index TXN positions |
| Q9 | Only the `since_seq` argument limits the scan; `WHERE seq > x` still reads from `since_seq` | ponytail | Push `seq` constraints into `xBestIndex` |
| Q10 | `key`, `old`, `new` are plain text: inside `json_object(...)` they become strings. Use `json(new)` | documented | Set the JSON subtype |
| Q11 | Reals: 15 significant digits if they read back exactly, else 17, with `strtod`, which follows the C locale's decimal point | ponytail | A locale-independent parser |

## Integrity check (step 7)

| # | Issue | Status | Options |
|---|-------|--------|---------|
| C1 | Without peaks stored outside the database, a rewrite that recomputes every node isn't caught, nor a changed entry that is still a lone peak (row changes are caught by the replay) | documented | `ledger_verify_consistency` against outside peaks; signing (decision F) |
| C2 | The replay maps columns by position when the count is unchanged, else by name. Several renames and adds to one table in one `ledger_exec` can make it report rows falsely | ponytail | Log a column mapping in `SCHEMA` |
| C3 | Tables whose `CREATE` needs application functions or collations can't be replayed; reported as a problem | documented | Register them on the scratch database |
| C4 | The log is read once per tracked table | ponytail | One pass for all tables |
| C5 | `ERASE` entries are accepted unchecked, and a missing vault row is always a problem | todo | Step 12 |

## Capture and schema (steps 3–5)

| # | Issue | Status | Options |
|---|-------|--------|---------|
| S1 | A connection without the extension that drops a tracking trigger and then writes isn't stopped; only `ledger_check()` finds it | documented | — (SQLite has no hook for it) |
| S2 | An application that sets its own authorizer replaces the ledger's; its DDL is then logged by fallback detection, without the statement | documented | — |
| S3 | One trigger call per change caps table width: about 60 columns before SQLite 3.48 (127 function arguments) | ponytail | Split the call |
| S4 | DESIGN.md says the top-level functions check `sqlite3_stmt_busy` and refuse while other statements run. Not built: `SELECT ledger_exec('DROP TABLE x') FROM t` fails with SQLite's "database table is locked" | todo | Check, or drop the promise |
| S5 | The ledger owns the commit and rollback hooks (decision U); an application can't use its own | documented | — |

## Format and project

| # | Issue | Status | Options |
|---|-------|--------|---------|
| F1 | CBOR tag 49645 (non-UTF-8 text) is unregistered | todo | Register a first-come-first-served tag with IANA before format 1 is frozen |
| F2 | Decisions F (signing), G (hash), H (node density), J, K (minimum SQLite), L (distribution) are proposed, not accepted | decide | DESIGN.md, decisions log |
