# sqlite-ledger

A SQLite [runtime loadable extension](https://www.sqlite.org/loadext.html) that turns tables into a
**cryptographically verifiable audit trail**. Every `INSERT`, `UPDATE` and `DELETE` on a tracked
table is appended to a ledger. The ledger is a
[Merkle Mountain Range](https://datatracker.ietf.org/doc/draft-ietf-scitt-receipts-mmr-profile/)
(MMR): a list of perfect binary Merkle trees that only ever grows. Proving that an entry is in
the log takes O(log n) hashes, and so does proving that a newer log only appends to an older one
(O(log n) per old peak).

> **Status: pre-alpha.** Working: `ledger_init`, `ledger_track` / `ledger_untrack` (every
> INSERT, UPDATE and DELETE on a tracked table is logged), `ledger_exec` (schema changes),
> `ledger_entry_json`, `ledger_check`, `ledger_rewind`, `ledger_erase`, `ledger_changes`,
> `ledger_history`, checkpoints, and the proof functions. The Merkle Mountain Range passes
> the IETF working group's vectors. Planned: `ledger_diff`, `ledger_as_of`, and
> `ledger_changeset`. Known issues: [docs/ISSUES.md](docs/ISSUES.md).
> The API below is the design target and may change.

## Quick start

```sh
make            # builds build/ledger.so (Linux) or build/ledger.dylib (macOS)
make test       # SHA-256 + CBOR checks, then loads the extension into SQLite
make wasm       # builds build/ledger-wasm32.a (needs wasi-sdk, see below)
```

```sql
.load ./build/ledger
PRAGMA trusted_schema = ON;   -- the sqlite3 shell turns it off; see below
SELECT ledger_version();
```

Tracked tables are written through triggers that call the extension. SQLite only lets triggers
call functions that write when `trusted_schema` is on. It is on by default in the library, but
the `sqlite3` shell turns it off, and then writes to tracked tables fail (they are never written
unlogged).

## Planned API

```sql
-- Optional, once, before tracking anything. Fixed for the life of the ledger.
SELECT ledger_init('{"erasable": true}');

-- Start / stop recording changes to a table (installs AFTER INSERT/UPDATE/DELETE triggers).
-- Needs a PRIMARY KEY. Rows already in the table are logged first.
SELECT ledger_track('accounts');
SELECT ledger_untrack('accounts');       -- the existing ledger is kept

-- Every change lands in the append-only _ledger table as a CBOR entry; seq is the leaf index.
SELECT * FROM ledger_changes(0);         -- change feed: seq, txn, ts, op, tbl, key, old, new
SELECT * FROM ledger_history('accounts', 42);  -- composite keys: '[1, "x"]'
SELECT * FROM ledger_diff(500, 1000);    -- net change per row between two points
SELECT * FROM ledger_as_of('accounts', 500);
SELECT ledger_changeset(500, 1000);      -- SQLite session-extension changeset BLOB

-- Number of leaves, and the accumulator (the MMR's peaks), now or at an earlier size.
SELECT ledger_size();
SELECT ledger_peaks();
SELECT ledger_peaks(1000);

-- Inclusion proof: entry 42 is in the MMR of 1000 leaves.                   O(log n)
SELECT ledger_prove(42, 1000);
SELECT ledger_verify_inclusion(entry, 42, 1000, proof, peaks);             -- 1 or 0

-- Consistency proof: the 1000-leaf MMR only appends to the 500-leaf one.    O(log n) per old peak
SELECT ledger_consistency(500, 1000);
SELECT ledger_verify_consistency(500, 1000, proof, old_peaks, new_peaks);

-- Once a ledger exists, schema changes to main go through ledger_exec, which logs them (plain
-- DDL fails with "not authorized"). DDL made elsewhere is logged at the next logged change; if it
-- changed a tracked table, writes to it fail until SELECT ledger_exec('') rebuilds its triggers.
SELECT ledger_exec('ALTER TABLE accounts ADD COLUMN note TEXT');

-- Decode an entry from the ledger into the JSON equivalent of its CBOR array.
SELECT seq, ledger_entry_json(entry) FROM _ledger ORDER BY seq;

-- Integrity check: a JSON array of problems (tree, entries, vault, schema, table contents);
-- '[]' = intact. O(n). One row per problem:
SELECT value FROM json_each(ledger_check());

-- Undo everything after entry 1000. The undo is itself logged, plus a REWIND entry; returns
-- the number of row changes undone. Refuses to cross a schema or tracking change. To undo
-- a rewind, rewind to the entry just before it (ledger_size() - 1 when it was called).
SELECT ledger_rewind(1000, 'revert bad import');

-- Erasable ledgers only: delete a row's stored values from history; proofs stay valid.
SELECT ledger_erase('accounts', 42, 'retention request');

-- Verified checkpoints for non-erasable ledgers, created in autocommit mode.
SELECT ledger_checkpoint('/absolute/path/checkpoint.sqlite'); -- receipt sequence
SELECT ledger_checkpoint_verify('/absolute/path/checkpoint.sqlite');
SELECT value FROM json_each(ledger_check('/absolute/path/checkpoint.sqlite'));
```

For erasure, pass a table name or a specific tracking id. Single-column keys are
SQL values. Composite keys are canonical CBOR arrays in PRIMARY KEY order, as
stored in `_ledger_rowidx.key`. The return value counts removed vault rows.
Erasure records the request and keeps the row commitments and proofs intact.
It removes historical values from the vault. Live rows, external copies, and
physical SQLite storage remnants are outside the operation.

A checkpoint is a compact copy of the main database. Its receipt commits to the
file bytes and the ledger prefix it contains. An interrupted checkpoint can leave
a file without a receipt. Passing a verified checkpoint to `ledger_check` seeds
row replay while retaining the full tree and schema checks. Checkpoint creation
and replay require SQLite's in-memory deserialize support.

The `ledger_verify_*` functions never read the database. They take the entry bytes (or peaks)
and a proof, so an outside verifier can check a proof without access to the database. Invalid
or malformed input gives 0; a NULL argument gives NULL. Peaks and proofs are BLOBs
of 32-byte hashes joined end to end, peaks from highest to lowest. Encoding them as the draft's
CBOR/COSE receipts is left for later. The API counts in leaves; the draft's node positions are
only used internally.

### How it works (proposed)

The full design, the decisions behind it and the build order are in
[docs/DESIGN.md](docs/DESIGN.md).

The MMR follows
[draft-ietf-scitt-receipts-mmr-profile-01](https://datatracker.ietf.org/doc/draft-ietf-scitt-receipts-mmr-profile/)
(MMR_SHA256) and passes the working group's known-answer vectors. The exact hashing and proof
formats are in [docs/FORMAT.md](docs/FORMAT.md).

- **Capture:** triggers, not `sqlite3_preupdate_hook`. The preupdate hook only exists in SQLite
  builds compiled with `SQLITE_ENABLE_PREUPDATE_HOOK`; triggers work in every build.
- **Entry:** deterministic CBOR (RFC 8949 §4.2.1), so every platform hashes the same bytes.
  UPDATE stores only the changed columns, with their old and new values.
- **Layout:** nodes are numbered 0, 1, 2, … in postorder, so a parent always comes after its
  children and a node is never moved or rewritten. Leaf `e` sits at node `2e - popcount(e)`.
  ```
       6
     2   5
    0 1 3 4 7      MMR with 5 leaves: peaks 6 and 7
  ```
- **Hashing (draft §2, §4):** `node = SHA-256(pos || left || right)` and
  `leaf = SHA-256(0x00 || pos || SHA-256("") || SHA-256(entry))`, where `pos` is the node's index
  plus 1, as an 8-byte big-endian integer. A leaf's input is one byte longer than a node's, so the
  two can't be confused, and each leaf is bound to its position.
- **Storage:** entries in `_ledger(seq, entry)`, interior nodes in
  `_ledger_mmr(idx, hash)`. Leaf hashes are recomputed from entries. Adding a leaf inserts the
  parents it completes: at most log n rows, and 1 on average. Neither table is ever updated.
- **Proofs:** an inclusion proof is the path from a leaf up to its peak. When later appends merge
  that peak into a taller one, the old proof becomes the start of the new proof, so stored
  receipts only need extending. A consistency proof contains, for each old peak, its path to a
  new peak, plus the new peaks to the right.
- **Ordering:** SQLite allows one writer at a time, and the triggers run inside the writer's
  transaction, so leaves always land in a single order. A rolled-back transaction leaves no
  leaves and no nodes behind.

### Trust model

The commitment is the accumulator, meaning the list of peaks: at most log₂ n + 1 hashes. The
draft does not combine them into one root hash. A proof only means something against an
accumulator you already trust. Anyone who can write to the database file can rebuild the whole
MMR, so record `ledger_peaks()` and `ledger_size()` somewhere the writer cannot change (another
system, a signed checkpoint, a SCITT transparency service). Later, ask the database for
`ledger_consistency(old_size, ledger_size())`. If the proof checks out, the log has only been
appended to since then.

Proofs check the entries you ask about in O(log n). To find tampering in an entry nobody has asked
about, `ledger_check()` has to rehash the whole log.

## WebAssembly

SQLite's WebAssembly builds cannot load extensions at run time, so the extension is compiled
into SQLite instead. `make wasm` compiles the sources with `-DSQLITE_CORE` for `wasm32-wasip1`
into `build/ledger-wasm32.a`. Link that archive with the SQLite amalgamation and register the
extension before opening a database:

```c
sqlite3_auto_extension((void (*)(void))sqlite3_ledger_init);
```

The sources use only C11 and the standard library, with no threads, file I/O or platform
calls, so they should also build with Emscripten, though CI does not test that. Set `WASI_SDK` to the wasi-sdk install path (default
`/opt/wasi-sdk`); CI uses wasi-sdk 35.


### Browser demo

`demo/` is a page that runs the extension in the browser: sql.js rebuilt with the extension
compiled into SQLite. Three tabs: **Intro** (the idea, live SQL and interactive tree and proof
diagrams), **Walkthrough** (16 scripted steps, each running its SQL on a fresh database and showing
what changed in the ledger), and **Playground**, which edits tracked tables; draws the MMR from `_ledger` and `_ledger_mmr`;
walks each proof step by step; exercises history, rewind, erase (erasable mode), track/untrack,
`ledger_exec`, consistency proofs and checkpoint files; and runs one-click attacks with plain
SQLite (forged rows, rewritten or deleted entries, a rebuilt tree, a corrupted node, logging
switched off), logging what `ledger_check()` and the auditor's checkpoints catch after each one.

```sh
sh demo/build.sh                     # needs emcc; writes demo/vendor/sql-wasm.{js,wasm}
node demo/merkle.test.mjs && node demo/backend.test.mjs
python3 -m http.server -d demo 8000  # from the repo root; then open http://localhost:8000
```

Pushes to `main` publish it to GitHub Pages (`.github/workflows/pages.yml`), once Settings >
Pages > Source is set to GitHub Actions.

## Dependencies

All dependencies are copied into `vendor/`, so there is nothing to install apart from SQLite.

| Library | Version | License | Used for |
|---------|---------|---------|----------|
| [amosnier/sha-2](https://github.com/amosnier/sha-2) | commit `565f650` | Unlicense / 0BSD | SHA-256 |
| [QCBOR](https://github.com/laurencelundblade/QCBOR) | v1.7.0 | BSD-3-Clause | Deterministic CBOR entries; later, COSE receipts |

Both are portable C with no allocation and no platform-specific code, which keeps WebAssembly
builds working. QCBOR is built with `QCBOR_DISABLE_FLOAT_HW_USE`, because wasi-libc has no
`<fenv.h>`. That flag only turns off float dates and float-to-integer decode conversions, which
the ledger does not use. `make test` checks SHA-256 against the NIST FIPS 180-4 vectors, and checks
QCBOR's deterministic encodings against examples from RFC 8949 Appendix A. Only the QCBOR
sources the build needs are copied (`src/`, `inc/qcbor/`, `LICENSE`). The native library is built with `-fvisibility=hidden` and
exports only `sqlite3_ledger_init`, so the vendored functions cannot clash with the application's.
Vendored files are left out of `make format` and `make lint`.

## Requirements

| Tool | Version | Notes |
|------|---------|-------|
| C compiler | C11: clang ≥ 14 or gcc ≥ 11 | Set with `CC=`; CI builds with both |
| SQLite | ≥ 3.38, with extension loading enabled | Headers found through `pkg-config sqlite3` |
| make, pkg-config | any | |
| clang-format | 23.1.5 | Only for `make format` / `format-check` |
| clang-tidy | 23.1.6 | Only for `make lint` |
| [wasi-sdk](https://github.com/WebAssembly/wasi-sdk) | 35 | Only for `make wasm` / `wasm-test` |
| [wasmtime](https://wasmtime.dev) | 48.0.11 in CI | Only for `make wasm-test` |
| clang with libFuzzer | any (not Apple clang) | Only for `make fuzz` |

**macOS:** Apple's `/usr/bin/sqlite3` cannot load extensions. Use the SQLite from Homebrew
(`brew install sqlite`, then
`export PKG_CONFIG_PATH="$(brew --prefix sqlite)/lib/pkgconfig"`) or from MacPorts.

**Linux:** `apt-get install libsqlite3-dev pkg-config` (Debian/Ubuntu).

CI pins the clang-format and clang-tidy versions because each release formats code a little
differently. To install the same versions locally:

```sh
pipx install clang-format==23.1.5 clang-tidy==23.1.6
# or run without installing:
make format-check CLANG_FORMAT="uvx clang-format@23.1.5"
```

## Development

| Command | What it does |
|---------|--------------|
| `make` | Build the extension with `-std=c11 -Wall -Wextra -Wpedantic -Werror` |
| `make test` | Run the SHA-256, MMR and CBOR checks, the SQL tests and the storage cross-check |
| `make sanitize` | `make test` under AddressSanitizer and UndefinedBehaviorSanitizer |
| `make fuzz` | Fuzz the MMR verifiers and the entry check, `FUZZ_TIME` seconds each (default 60; `CC=clang`) |
| `make wasm-test` | Run the SQLite-free tests as wasm32 under wasmtime |
| `make wasm` | Build the wasm32 static archive (`WASI_SDK=/path/to/wasi-sdk`) |
| `make format` | Reformat sources in place (`.clang-format`) |
| `make format-check` | Exit non-zero if any file needs reformatting |
| `make lint` | Run clang-tidy (`.clang-tidy`); warnings are errors |
| `make clean` | Remove `build/` |

Override flags as needed, e.g. `make CC=gcc CFLAGS="-O0 -g"`.

The SQLite entry point is `sqlite3_ledger_init`. SQLite derives this name from the file name
`ledger`, so `.load ./build/ledger` needs no second argument.

### Layout

```
src/ledger.c         extension entry point
src/mmr.c, mmr.h     Merkle Mountain Range (no SQLite)
src/store.c          ledger tables, ledger_init, appending, ledger_size, ledger_peaks
src/proof.c          ledger_prove, ledger_consistency, ledger_verify_*
src/track.c          ledger_track, ledger_untrack, and the trigger callback _ledger_append
src/schema.c         ledger_exec, the DDL authorizer, and detection of unlogged DDL
src/entry_json.c     ledger_entry_json adapter over the canonical codec
src/recovery.c       vault erasure and verified checkpoint snapshots
src/check.c          ledger_check (entries, tree, vault, schema, a replay of each table) and
                     ledger_rewind
src/query.c          ledger_changes, ledger_history (table-valued functions)
src/codec.c, codec.h entry encoder and canonical-CBOR check (no SQLite)
src/ledger_int.h     interface between the extension's modules
vendor/sha-2/        vendored SHA-256 (with its LICENSE.md)
vendor/qcbor/        vendored QCBOR (with its LICENSE)
test/test_load.c     load/smoke test (links against libsqlite3)
test/test_sha256.c   NIST SHA-256 vectors
test/test_cbor.c     QCBOR deterministic-encoding checks
test/test_mmr.c      MMR: draft and WG vectors, every proof over a range of sizes, tampering
test/mmr_vectors.h   WG known answers (generated by tools/mmr_vectors.py)
test/fuzz_mmr.c      libFuzzer target for the MMR verifiers
test/test_codec.c    entry bytes for every shape, UTF-8, canonical accept/reject cases
test/fuzz_codec.c    libFuzzer target for the canonical check
test/test_sql.c      SQL test runner: every row must be 1; `-- error: text` expects a failure
test/sql/*.sql       SQL tests (run against the test build, build/ledger_test)
test/test_store.c    storage: appends checked against an independent rebuild of the tree
docs/DESIGN.md       design decisions, build order, open decisions
docs/FORMAT.md       exact hashing and proof formats
docs/ISSUES.md       pending issues, limits and edge cases
.github/workflows/   CI: lint; build/test on Linux (gcc, clang) and macOS (clang); sanitizers;
                     fuzzing; wasm32 build and tests
```

## License

Apache-2.0. See [LICENSE](LICENSE).
