# sqlite-ledger

A SQLite [runtime loadable extension](https://www.sqlite.org/loadext.html) that turns tables into a
**cryptographically verifiable audit trail**. Every `INSERT`, `UPDATE` and `DELETE` on a tracked
table is appended to a ledger, and each ledger entry is hash-chained to the one before it.
Changing, reordering or deleting a past entry breaks the chain, and `ledger_verify()` reports
where.

> **Status: pre-alpha.** The extension builds and loads; the ledger itself is not implemented yet.
> The API below is the design target and may change.

## Quick start

```sh
make            # builds build/ledger.so (Linux) or build/ledger.dylib (macOS)
make test       # builds the extension and checks that it loads
```

```sql
.load ./build/ledger
SELECT ledger_version();
```

## Planned API

```sql
-- Start recording changes to a table (installs AFTER INSERT/UPDATE/DELETE triggers).
SELECT ledger_track('accounts');

-- Every change lands in the append-only _ledger table.
SELECT seq, tbl, op, row_key, old, new, hash FROM _ledger;

-- Recompute the chain from the start; returns NULL if intact, else the first bad seq.
SELECT ledger_verify();

-- Current chain head. Store it outside the database to detect a full rewrite.
SELECT ledger_head();

-- Stop recording changes (the existing ledger is kept).
SELECT ledger_untrack('accounts');
```

### How it works (proposed)

- **Capture:** triggers, not `sqlite3_preupdate_hook`. The preupdate hook only exists in SQLite
  builds compiled with `SQLITE_ENABLE_PREUPDATE_HOOK`; triggers work in every build.
- **Entry:** `seq, ts, tbl, op, row_key, old, new, prev_hash, hash`. `old` and `new` are a
  canonical serialization of the row, so every platform hashes the same bytes.
- **Chain:** `hash = SHA-256(prev_hash || canonical(entry))`. SQLite allows one writer at a time,
  and the trigger runs inside the writer's transaction, so entries always land in a single order.
  A rolled-back change leaves no entry.
- **Trust model:** the chain detects edits to its history. But anyone who can write to the
  database file can rebuild the whole chain from scratch. To catch that, record `ledger_head()`
  somewhere the writer cannot change (another system, a signed checkpoint, a transparency log).

## Requirements

| Tool | Version | Notes |
|------|---------|-------|
| C compiler | C11: clang ≥ 14 or gcc ≥ 11 | Set with `CC=`; CI builds with both |
| SQLite | ≥ 3.38, with extension loading enabled | Headers found through `pkg-config sqlite3` |
| make, pkg-config | any | |
| clang-format | 23.1.5 | Only for `make format` / `format-check` |
| clang-tidy | 23.1.6 | Only for `make lint` |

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
| `make test` | Build it, then load it into an in-memory database and call into it |
| `make format` | Reformat sources in place (`.clang-format`) |
| `make format-check` | Exit non-zero if any file needs reformatting |
| `make lint` | Run clang-tidy (`.clang-tidy`); warnings are errors |
| `make clean` | Remove `build/` |

Override flags as needed, e.g. `make CC=gcc CFLAGS="-O0 -g -fsanitize=address"`.

The SQLite entry point is `sqlite3_ledger_init`. SQLite derives this name from the file name
`ledger`, so `.load ./build/ledger` needs no second argument.

### Layout

```
src/ledger.c         extension source
test/test_load.c     load/smoke test (links against libsqlite3)
.github/workflows/   CI: lint + build/test on Linux (gcc, clang) and macOS (clang)
```

## License

Apache-2.0. See [LICENSE](LICENSE).
