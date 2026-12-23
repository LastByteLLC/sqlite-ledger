# The Ledger Extension

<!-- toc -->

## Overview

The ledger extension is a [run-time loadable extension](https://www.sqlite.org/loadext.html)
for SQLite. It records every INSERT, UPDATE and DELETE on selected tables in an append-only
log, and it maintains a Merkle tree over that log. The tree allows anyone who holds a small
commitment to the log to verify, in O(log N) time, that a given change is recorded in it, and
that a later version of the log extends an earlier one without altering it.

The log is stored in ordinary tables inside the same database file. Each change is encoded as
one entry in deterministic CBOR ([RFC 8949](https://www.rfc-editor.org/rfc/rfc8949) §4.2.1).
The entries are the leaves of a Merkle Mountain Range (MMR) as specified by
[draft-ietf-scitt-receipts-mmr-profile](https://datatracker.ietf.org/doc/draft-ietf-scitt-receipts-mmr-profile/).
The exact bytes are defined in the separate [file format](fileformat.md) document.

The extension provides:

- capture of row changes on tracked tables, through triggers;
- logging of schema changes made with [ledger_exec()](#the_ledger_exec_function);
- inclusion and consistency proofs, and functions to verify them without the database;
- a full [integrity check](#the_ledger_check_function) of the log, the tree and the tables;
- [rewind](#the_ledger_rewind_function), which undoes changes by writing new, logged changes;
- an optional [erasable](#erasable_ledgers) mode, in which stored values can be removed from
  history while the tree and all proofs remain valid;
- verified [checkpoints](#checkpoints): compact copies of the database tied to a log prefix;
- a change feed and per-row history, as [table-valued functions](#the_ledger_changes_and_ledger_history_table_valued_functions).

The ledger is tamper-evident, not tamper-proof. Anyone able to write the database file can
alter it. Such alteration is detected by [ledger_check()](#the_ledger_check_function), or by
comparison against a commitment recorded elsewhere. See [Integrity and Trust Model](#integrity_and_trust_model).

The extension is pre-release software (version 0.0.1). The interface and the format may still
change.

## Compiling and Loading

### Native builds

The extension is a single shared library built from the C sources in `src/` and two vendored
libraries, using only C11 and the standard library. On Linux or macOS:

```
make            # builds build/ledger.so (Linux) or build/ledger.dylib (macOS)
make test
```

SQLite 3.38 or later, with extension loading enabled, is required. Note that the `sqlite3`
program supplied with macOS cannot load extensions; use one from Homebrew or MacPorts.

The extension is loaded in the usual way. The entry point is `sqlite3_ledger_init`, which
SQLite derives from the file name, so no second argument is needed:

```
.load ./build/ledger
```

or, from C, `sqlite3_load_extension(db, "./build/ledger", 0, &zErrMsg)`. The extension must be
loaded on every connection that writes to tracked tables.

### The trusted_schema setting

Tracked tables are written through triggers that call an SQL function of the extension. That
function writes to the database, so SQLite allows triggers to call it only when
[PRAGMA trusted_schema](https://www.sqlite.org/pragma.html#pragma_trusted_schema) is on.
It is on by default in the library, but the `sqlite3` command-line shell turns it off. When it
is off, writes to tracked tables fail with "unsafe use of _ledger_append()"; they are never
performed without being logged. Hence, in the shell:

```
PRAGMA trusted_schema = ON;
```

### WebAssembly

SQLite builds for WebAssembly cannot load extensions at run-time, so the extension is compiled
into SQLite instead. `make wasm` compiles the sources with `-DSQLITE_CORE` for `wasm32-wasip1`
into `build/ledger-wasm32.a`. Link that archive with the SQLite amalgamation and register the
extension before opening any database:

```
sqlite3_auto_extension((void (*)(void))sqlite3_ledger_init);
```

`demo/build.sh` builds sql.js with the extension compiled in the same way, using Emscripten.

## Interface Overview

All functions are SQL functions. Except where noted, the functions that change the database
are registered with `SQLITE_DIRECTONLY`, so they cannot be called from triggers, views or the
schema.

Setup and capture:

- [ledger_version()](#the_ledger_version_function)
- [ledger_init()](#the_ledger_init_function), ledger_init(J)
- [ledger_track(T)](#the_ledger_track_function)
- [ledger_untrack(T)](#the_ledger_untrack_function)
- [ledger_exec(S)](#the_ledger_exec_function)

Commitments and proofs:

- [ledger_size()](#the_ledger_size_function)
- [ledger_peaks()](#the_ledger_peaks_function), ledger_peaks(N)
- [ledger_prove(I)](#the_ledger_prove_function), ledger_prove(I, N)
- [ledger_consistency(M)](#the_ledger_consistency_function), ledger_consistency(M, N)
- [ledger_verify_inclusion(E, I, N, P, A)](#the_ledger_verify_inclusion_function)
- [ledger_verify_consistency(M, N, P, A, B)](#the_ledger_verify_consistency_function)

Inspection and recovery:

- [ledger_entry_json(E)](#the_ledger_entry_json_function)
- [ledger_check()](#the_ledger_check_function), ledger_check(F)
- [ledger_rewind(I, R)](#the_ledger_rewind_function)
- [ledger_erase(T, K, R)](#the_ledger_erase_function)
- [ledger_checkpoint(F)](#the_ledger_checkpoint_function)
- [ledger_checkpoint_verify(F)](#the_ledger_checkpoint_verify_function)

Table-valued functions:

- [ledger_changes(I)](#the_ledger_changes_and_ledger_history_table_valued_functions)
- [ledger_history(T, K)](#the_ledger_changes_and_ledger_history_table_valued_functions)

In the descriptions that follow, a *size* is a number of log entries. Entry I is the entry
with sequence number I; the first entry is entry 0, so a log of size N holds entries 0 through
N-1.

## Concepts

### Entries

The log is the table `_ledger(seq INTEGER PRIMARY KEY, entry BLOB)`. Each entry is a CBOR
array whose first element gives its type:

| Type | Name | Written when |
|------|------|--------------|
| 0 | INIT | The ledger is created. Always entry 0. Holds the configuration. |
| 1 | INSERT | A row is inserted into a tracked table. |
| 2 | UPDATE | A row of a tracked table is changed. Only the changed columns are stored. |
| 3 | DELETE | A row is deleted from a tracked table. |
| 4 | SCHEMA | The schema changes. |
| 5 | TRACK | A table starts being tracked. |
| 6 | UNTRACK | A table stops being tracked. |
| 7 | REWIND | A rewind completes. |
| 8 | TXN | A transaction first writes to the log. Holds a timestamp. |
| 9 | ERASE | Stored values of a row are erased. |
| 10 | CHECKPOINT | A checkpoint is written. |

The [ledger_entry_json()](#the_ledger_entry_json_function) function shows an entry as JSON:

```
sqlite> SELECT seq, ledger_entry_json(entry) FROM _ledger;
0|[0,1,[["erasable",false],["row_index",false]]]
1|[8,1797610048432]
2|[5,1,"accounts","CREATE TABLE accounts(id INTEGER PRIMARY KEY, owner TEXT, balance INTEGER)"]
3|[1,1,[1],[1,"alice",100]]
4|[1,1,[2],[2,"bob",50]]
5|[8,1797610048432]
6|[2,1,[2],4,[[50],[75]]]
```

### Transactions

SQLite permits one writer at a time, and the triggers run inside the writer's transaction.
Hence the entries of one transaction are always adjacent in the log. The first logged change of
each transaction is preceded by a TXN entry holding the time in milliseconds since 1970. Every
entry belongs to the nearest TXN before it. A transaction that rolls back leaves no entries.

Note that the timestamp is supplied by the writer, and is no more trustworthy than the writer.

### The Merkle Mountain Range

The log entries are the leaves of a Merkle Mountain Range: a list of perfect binary Merkle
trees, of decreasing height, that only ever grows. The roots of those trees are the *peaks*.
Appending a leaf adds at most log₂ N interior nodes, and on average one. No node is ever
moved or rewritten. The interior nodes are stored in `_ledger_mmr`; leaf hashes are recomputed
from the entries when needed.

```
       6
     2   5
    0 1 3 4 7      an MMR with 5 leaves: peaks 6 and 7
```

### The accumulator

The *accumulator* of a log of size N is the list of its peaks, highest first: one 32-byte hash
for each bit set in N. The accumulator is the commitment to the log. There is no single root
hash. The [ledger_peaks()](#the_ledger_peaks_function) function returns the accumulator as a
BLOB of 32-byte hashes concatenated.

Proofs are also BLOBs of concatenated 32-byte hashes. A proof means something only when it is
checked against an accumulator obtained from a trusted source.

## Function Details

### The ledger_version() function

The ledger_version() function returns the version of the extension as text, for example
`'0.0.1'`.

### The ledger_init() function

The ledger_init(J) function creates the ledger tables and writes the INIT entry. The argument
J is a JSON object giving the configuration. The recognized options are:

| Option | Type | Default | Meaning |
|--------|------|---------|---------|
| erasable | boolean | false | Row values are stored apart from the log, so that they can be [erased](#erasable_ledgers). |
| row_index | boolean | the value of erasable | Maintain an index from rows to entries, so that ledger_history() and ledger_erase() need not scan the log. |

The ledger_init() function with no argument is the same as ledger_init('{}'). It returns 1.

Calling ledger_init() is optional. If it is never called, the first call to ledger_track()
calls ledger_init('{}'). The configuration is fixed for the life of the ledger. An error is
raised if a ledger already exists ("already initialized; the configuration can't change"), or if
J names an unknown option, repeats one, or gives a value that is not a boolean.

```
SELECT ledger_init('{"erasable": true}');
```

Once a ledger exists, schema changes to the main database must be made through
[ledger_exec()](#the_ledger_exec_function). Hence it is usual to create the application's tables
before calling ledger_init() or ledger_track().

### The ledger_track() function

The ledger_track(T) function begins recording changes to the table named T in the main
database. It writes a TRACK entry, followed by one INSERT entry for each row already in the
table, so that the log always describes whole tables. It then creates AFTER INSERT, AFTER UPDATE
and AFTER DELETE triggers on T. It returns 1.

An error is raised if:

- T does not exist, is a virtual table, or is one of the ledger's own tables;
- T has no PRIMARY KEY;
- T is already tracked;
- T is the name of another table that was tracked earlier and has since been dropped or
  renamed (a name stays with its table);
- T has more columns than SQLite's limit on function arguments allows (about 60 columns
  before SQLite 3.48, and about 500 from 3.48).

Tracked primary keys may not contain NULL. Generated columns are not logged.

Changes are recorded as follows:

| Statement | Recorded as |
|-----------|-------------|
| INSERT, UPDATE, DELETE, UPSERT | One entry per row changed. |
| REPLACE, or ON CONFLICT REPLACE | A DELETE of the replaced row, then the INSERT. The extension sets PRAGMA recursive_triggers on every connection where it is loaded. |
| ON DELETE CASCADE, ON DELETE SET NULL | Logged if the child table is tracked. |
| DELETE FROM T with no WHERE clause | One DELETE per row. |
| An UPDATE of the primary key | One UPDATE; its key is the old key. |
| An UPDATE that changes no value | Not logged. A change of type, such as 1 to 1.0, is a change. |

### The ledger_untrack() function

The ledger_untrack(T) function stops recording changes to table T. It removes the triggers and
writes an UNTRACK entry. The entries already logged are kept. It returns 1. An error is raised
if T is not tracked.

### The ledger_exec() function

The ledger_exec(S) function runs the SQL text S, which may hold one or more statements that
change the schema, or that only read. It writes a SCHEMA entry holding S and, for each changed
schema object, its old and its new SQL. It rebuilds the triggers of any tracked table that S
altered. It returns 1. The whole operation runs inside a savepoint, so if any part fails then
nothing is changed and nothing is logged.

```
SELECT ledger_exec('ALTER TABLE accounts ADD COLUMN note TEXT');
```

An error is raised if S writes table content, controls transactions, attaches a database,
creates or changes an object whose name begins with `_ledger`, or calls ledger_exec(),
ledger_track() or ledger_untrack() itself.

Called with an empty string, ledger_exec('') logs any schema changes made without it and
rebuilds any tracking triggers that those changes made stale. See [Schema Changes](#schema_changes).

### The ledger_size() function

The ledger_size() function returns the number of entries in the log.

### The ledger_peaks() function

The ledger_peaks(N) function returns the [accumulator](#the_accumulator) of the log as it was
when it held N entries. N must be an integer from 0 to ledger_size(). With no argument, it
returns the current accumulator. The result is a BLOB of 32-byte hashes, highest peak first.

```
SELECT ledger_size(), hex(ledger_peaks());
```

An application that records ledger_size() and ledger_peaks() somewhere the database writer
cannot alter can later prove that the log has only been appended to since.

### The ledger_prove() function

The ledger_prove(I, N) function returns an inclusion proof that entry I is in the log of size
N: the hashes on the path from the entry's leaf up to its peak. I must be from 0 to N-1, and N
from 1 to ledger_size(). With one argument, N is the current size. The proof holds at most
log₂ N hashes and may be empty.

When later appends merge the entry's peak into a higher one, the old proof is a prefix of the
new proof.

### The ledger_consistency() function

The ledger_consistency(M, N) function returns a consistency proof that the log of size N
extends the log of size M: for each peak of the smaller log, the path from that peak to a peak
of the larger. M must be from 0 to N, and N from 0 to ledger_size(). With one argument, N is
the current size.

### The ledger_verify_inclusion() function

The ledger_verify_inclusion(E, I, N, P, A) function checks an inclusion proof. E is the entry
BLOB, I its sequence number, N the size of the log, P the proof from ledger_prove(I, N), and A
the accumulator from ledger_peaks(N). It returns 1 if the proof is valid and 0 if it is not.

```
SELECT ledger_verify_inclusion(
         (SELECT entry FROM _ledger WHERE seq = 3), 3, ledger_size(),
         ledger_prove(3), ledger_peaks());
```

This function does not read the database. All its inputs are arguments, so a verifier with
no access to the database can use it. It returns 0 if any argument is malformed, and NULL if
any argument is NULL.

### The ledger_verify_consistency() function

The ledger_verify_consistency(M, N, P, A, B) function checks a consistency proof. M and N are
the two sizes, P the proof from ledger_consistency(M, N), A the accumulator at size M and B the
accumulator at size N. It returns 1 if the proof is valid and 0 if it is not. Like
ledger_verify_inclusion(), it does not read the database, returns 0 for malformed input and
NULL if any argument is NULL.

Note that a consistency proof says nothing about the entries after size M. Also, a few wrong
values of N can produce the same peaks, so N must be taken from the same trusted source as B.
See the [file format](fileformat.md#what_a_consistency_proof_does_not_prove) for details.

### The ledger_entry_json() function

The ledger_entry_json(E) function returns the entry BLOB E as JSON text: the same array, with
CBOR values converted to JSON. It reads only its argument. It returns NULL if E is NULL, and
raises an error if E is not a valid, canonical entry.

Values that JSON cannot represent directly are written as objects with a single key beginning
with `$`:

| Value | JSON |
|-------|------|
| BLOB, or text that is not valid UTF-8 | `{"$b": "<base64>"}` |
| Row values stored apart from the log (erasable ledgers) | `{"$commit": "<base64>"}` |
| Integer wider than 64 bits | `{"$uint": "<base64>"}` |
| Infinity, -Infinity, NaN | `{"$real": "Infinity"}` and so on |

Real numbers always have a decimal point or an exponent (`1.0`), use the fewest digits that
read back exactly, and keep the sign of zero (`-0.0`).

### The ledger_check() function

The ledger_check() function checks the whole ledger, and returns a JSON array that lists every
problem found. An empty array, `'[]'`, means that no problem was found. Each problem is an
object:

```
{"check": "tree", "seq": 12, "detail": "..."}
```

where `check` is one of the following, and `seq` is the entry concerned, or null:

| check | What is verified |
|-------|------------------|
| entry | Sequence numbers run from 0 without gaps. Every entry is canonical CBOR of a known type and shape. Entry 0 is INIT and entry 1 is TXN. Each row change names a table tracked at that point. Each REWIND holds the accumulator as it was before that rewind. |
| config | The cached configuration matches entry 0. |
| tree | Every interior node is the hash of its children, with leaves recomputed from the entries, and the node count is right for the number of entries. |
| vault | In an erasable ledger, each stored value matches its commitment, and every missing value is covered by an ERASE entry. |
| schema | The schema matches the logged schema, and every tracking trigger is present and current. |
| table | Each tracked table, replayed from the log in a private in-memory database, equals the real table, row by row. |

Use [json_each()](https://www.sqlite.org/json1.html#jeach) to list the problems as rows:

```
SELECT value FROM json_each(ledger_check());
```

The ledger_check(F) function does the same, but takes the verified [checkpoint](#checkpoints)
file F as the starting point of the table replay, so that only later row changes are replayed.
The tree and schema checks still cover the whole log. An error is raised if F does not match a
CHECKPOINT entry.

The time taken is O(N) in the size of the log, plus one read of each tracked table. At most
1000 problems are listed.

### The ledger_rewind() function

The ledger_rewind(I, R) function undoes every row change made after entry I, and returns the
number of row changes undone. R is a text reason, or NULL. History is not removed: each undo is
an ordinary change, logged by the triggers, and the rewind ends with a REWIND entry that holds
I, the size before the rewind, the accumulator at that size, and R. The rewind is therefore
itself recorded, much as `git revert` records a commit.

```
SELECT ledger_rewind(6, 'revert bad import');
```

I must be an integer from 0 to ledger_size()-1, and must be the last entry of a transaction:
either the last entry in the log, or an entry followed by a TXN. Rewinding to the last entry
undoes nothing, but still writes the REWIND entry. To undo a rewind, rewind to the entry just
before it.

The rewind runs inside a savepoint with foreign key checks deferred to its end. If any step
fails, nothing is changed and nothing is logged. An error is raised, and nothing is changed,
if:

- I is inside a transaction;
- an entry after I is a TRACK or UNTRACK, or a schema change that alters or drops a tracked
  table (other schema changes, such as CREATE INDEX or a rename, are allowed);
- a table to be rewound has triggers other than the ledger's, since those would run on the
  undo writes;
- a row is not exactly as its last logged change left it, which means it was changed without
  being logged ([ledger_check()](#the_ledger_check_function) reports where);
- in an erasable ledger, a change to be undone has been erased.

Schema changes made without ledger_exec() are logged before the rewind starts, and then block
it like any other.

### The ledger_erase() function

The ledger_erase(T, K, R) function is available in [erasable ledgers](#erasable_ledgers) only.
It deletes the stored values of every logged change to the row of table T whose primary key is
K, and writes an ERASE entry with the reason R (text, or NULL). It returns the number of stored
values deleted. The log entries, and hence the tree and every proof, are unchanged.

T is the table name, or the table's integer tracking id. For a single-column primary key, K is
the key value. For a composite key, K is a BLOB holding the key as a canonical CBOR array in
PRIMARY KEY order:

```
SELECT ledger_erase('customers', 42, 'retention request');
SELECT ledger_erase('orders', x'82617801', NULL);   -- key ['x', 1]
```

After erasure, [ledger_history()](#the_ledger_changes_and_ledger_history_table_valued_functions)
and ledger_changes() show the erased values as `{"$erased": true}`.

Note that erasure removes values from the ledger's tables only. It does not change the live row
in T, copies held elsewhere, or free pages in the database file that may still hold the old
bytes; consider [PRAGMA secure_delete](https://www.sqlite.org/pragma.html#pragma_secure_delete)
and VACUUM. Primary keys, table names and schema SQL are not erasable, so tables that hold
personal data should use surrogate keys.

### The ledger_checkpoint() function

The ledger_checkpoint(F) function writes a compact copy of the main database to the file F,
verifies it, and writes a CHECKPOINT entry that holds the log size it covers, the accumulator at
that size, and the SHA-256 hash of the file. It returns the sequence number of the CHECKPOINT
entry.

```
SELECT ledger_checkpoint('/var/backups/app-2026-12-18.db');
```

F must be an absolute path, and the connection must be in autocommit mode with no other
statement running. Checkpoints are not available in erasable ledgers, because the copy would
keep values after they are erased. If the CHECKPOINT entry cannot be written, the file may be
left without one; such a file does not verify.

### The ledger_checkpoint_verify() function

The ledger_checkpoint_verify(F) function returns 1 if the file F is a checkpoint whose hash and
accumulator match a CHECKPOINT entry in the log, and 0 if they do not. An error is raised if
F is not an absolute path or cannot be read as an SQLite database.

### The ledger_changes and ledger_history table-valued functions

The ledger_changes(I) table-valued function returns one row for each entry after entry I, in
order. With no argument, it returns every entry. INIT and TXN entries are not returned as rows.

The ledger_history(T, K) table-valued function returns every logged change to one row: the row
of table T whose primary key is K. For a composite key, K is a JSON array of the key values in
PRIMARY KEY order. A key given as text matches an integer key with the same value, and the
reverse. The row is followed across changes of its primary key.

```
SELECT * FROM ledger_changes(0);
SELECT * FROM ledger_history('accounts', 2);
SELECT * FROM ledger_history('orders', '["x", 1]');
```

Both have the same columns:

| Column | Content |
|--------|---------|
| seq | The entry's sequence number. |
| txn | The sequence number of the transaction's TXN entry. |
| ts | The transaction's timestamp, in milliseconds since 1970. |
| op | `insert`, `update`, `delete`, `schema`, `track`, `untrack`, `rewind`, `erase` or `checkpoint`. |
| tbl | The table's current name. |
| key | The primary key, as a JSON array. |
| old | For UPDATE and DELETE, the old values as a JSON object keyed by column name. An UPDATE has only the changed columns. |
| new | For INSERT and UPDATE, the new values, likewise. For other entries, the entry's fields after the type, as a JSON array. |

Column names are those in effect when the change was logged. Values are written as by
[ledger_entry_json()](#the_ledger_entry_json_function). Note that key, old and new are text,
so inside other JSON functions they must be wrapped in json() to be treated as JSON.

```
sqlite> SELECT seq, op, key, old, new FROM ledger_history('accounts', 2);
4|insert|[2]||{"id":2,"owner":"bob","balance":50}
6|update|[2]|{"balance":50}|{"balance":75}
```

When the row index is enabled (see [ledger_init()](#the_ledger_init_function)),
ledger_history() reads only the row's entries. Otherwise it decodes the whole log.

## Schema Changes

Every change to the schema of the main database is logged, not only changes to tracked tables.

Once a ledger exists, the extension installs an
[authorizer](https://www.sqlite.org/c3ref/set_authorizer.html) that refuses DDL on the main
database with SQLite's own "not authorized" error. Schema changes are made instead with
[ledger_exec()](#the_ledger_exec_function), which logs each change together with the statement
that made it. DDL on the temp database and on attached databases is not affected.

A connection that has not loaded the extension can still change the schema. Such a change is
detected the next time a logged change is made: the extension compares PRAGMA schema_version
with the value it last recorded and, if they differ, writes a SCHEMA entry with the changes but
no statement. If the change altered a tracked table, its triggers no longer match its columns.
Writes to that table then fail with "T was changed without ledger_exec(), so changes to it can't
be logged; run SELECT ledger_exec('') to resume", until ledger_exec() rebuilds the triggers.

Renaming a tracked table with ledger_exec() keeps it tracked. Dropping a tracked table ends its
tracking.

## Erasable Ledgers

In an erasable ledger, created with `ledger_init('{"erasable": true}')`, the row values of each
INSERT, UPDATE and DELETE entry are replaced by a 32-byte commitment: the SHA-256 hash of a
random 16-byte salt followed by the CBOR encoding of the values. The salt and the values are
kept in a separate table, `_ledger_vault`. Each change costs about 35 bytes in the log, plus
the stored values.

Because the tree covers only the commitments, the stored values can be deleted with
[ledger_erase()](#the_ledger_erase_function) without changing any entry, any node or any
proof. [ledger_check()](#the_ledger_check_function) verifies each remaining value against its
commitment, and verifies that each missing value is covered by an ERASE entry.

The salt makes a commitment useless for guessing the values it hides. Primary keys, table names
and schema SQL are stored in the log in plain form, because history and rewind need them.

Rewind reads old values from the vault, and therefore cannot undo a change that has been
erased. Checkpoints are not available in erasable ledgers.

## Checkpoints

A checkpoint is a compact, standalone copy of the main database, made with
[ledger_checkpoint()](#the_ledger_checkpoint_function), together with a CHECKPOINT entry in
the log. The entry records the number of entries the copy contains, the accumulator at that
size, and the SHA-256 of the file. The file path is not recorded.

A verified checkpoint has two uses. It is a backup whose content is bound to a known point in
the log. And it lets [ledger_check(F)](#the_ledger_check_function) replay tables from that point
rather than from the start.

Rewind may cross a CHECKPOINT entry. Creating and replaying checkpoints require SQLite's
in-memory [deserialize](https://www.sqlite.org/c3ref/deserialize.html) support.

## Integrity and Trust Model

The extension prevents writes to tracked tables that would go unlogged, where it can:

- The tracking triggers call a function that exists only while the extension is loaded. On a
  connection without the extension, a write to a tracked table fails with "no such function".
- Guard triggers on the ledger's own tables refuse every write that the extension does not
  make itself. The log, the tree and several of the other tables also refuse every UPDATE and
  DELETE (see [Storage](fileformat.md#storage)).
- All the extension's SQL names its tables as `main._ledger...`, so a temp table of the same
  name cannot intercept it.

Someone who can write the database file can nevertheless drop the triggers, edit tables and
entries, or rebuild the whole tree. Such changes are detected rather than prevented:

- [ledger_check()](#the_ledger_check_function) detects edited entries, edited or missing tree
  nodes, missing or stale triggers, and table contents that differ from the log. It cannot
  detect a log that was cut short or rewritten, with a tree rebuilt to match. The exception is a
  rewrite of history that came before a REWIND, because each REWIND records the accumulator of
  the log it undid.
- A rewritten log is detected by comparing it with a commitment recorded earlier. Record
  ledger_size() and ledger_peaks() somewhere the writer cannot change: another system, a signed
  record, or a transparency service. Later, obtain ledger_consistency(M) for the recorded size M
  and check it with [ledger_verify_consistency()](#the_ledger_verify_consistency_function)
  against the recorded peaks. If it verifies, the log has only been appended to since.

Proofs verify the entries asked about in O(log N) time. Finding a changed entry that nobody has
asked about requires ledger_check(), which reads the whole log.

## Limitations

- Virtual tables, temp tables, and tables without a PRIMARY KEY cannot be tracked.
- The ledger owns the commit and rollback hooks of each connection that loads it, and its
  authorizer. An application must not set its own commit or rollback hook on such a
  connection; if it does, logged writes fail. An application that sets its own authorizer
  replaces the ledger's; its DDL is then logged as detected changes, without the statement.
- A connection without the extension that drops a tracking trigger and then writes to the table
  is not stopped. ledger_check() reports the result.
- Rewind applies the inverse changes with ordinary SQL. Foreign key actions such as ON DELETE
  CASCADE run on the undo writes. A rowid table whose key is not an INTEGER PRIMARY KEY may get
  new rowids. AUTOINCREMENT counters are not rewound.
- ledger_check() replays schema changes by mapping columns by position when the column count is
  unchanged, and by name otherwise. Several renames and additions to one table in a single
  ledger_exec() call can make it report rows that are in fact correct. Tables whose CREATE
  statement needs application-defined functions or collations cannot be replayed, and are
  reported.
- In ledger_changes() and ledger_history(), the tbl column holds a table's current name, not its
  name when the change was logged.

The complete list of known issues is in
[docs/dev/ISSUES.md](https://github.com/LastByteLLC/sqlite-ledger/blob/main/docs/dev/ISSUES.md).

## Future Directions

The following are designed but not yet implemented:

- `ledger_diff(M, N)`: the net change to each row between two log sizes.
- `ledger_as_of(T, N)`: the content of table T as it was at log size N.
- `ledger_changeset(M, N)`: the changes between two log sizes as a BLOB in the format of the
  [session extension](https://www.sqlite.org/sessionintro.html).
- Receipts encoded as CBOR/COSE, as in the MMR profile draft, and signed accumulators.

The design is described in
[docs/dev/DESIGN.md](https://github.com/LastByteLLC/sqlite-ledger/blob/main/docs/dev/DESIGN.md).
