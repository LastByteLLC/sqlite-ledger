# SQLite Ledger

This repository contains the source code for the SQLite Ledger extension: a
[run-time loadable extension](https://www.sqlite.org/loadext.html) that records every INSERT,
UPDATE and DELETE on selected tables in an append-only log, and maintains a
[Merkle Mountain Range](https://datatracker.ietf.org/doc/draft-ietf-scitt-receipts-mmr-profile/)
over it, so that inclusion and append-only consistency can be proven in O(log N).

The extension is pre-release software. The interface and the format may still change.

## Documentation

The documentation is in [docs/](docs/) and is published on the project's
GitHub Pages site:

- [docs/about.md](docs/about.md): what the extension is.
- [docs/quickstart.md](docs/quickstart.md): SQLite Ledger in 5 minutes or less.
- [docs/ledger.md](docs/ledger.md): the reference for every SQL function.
- [docs/fileformat.md](docs/fileformat.md): the exact format of entries, hashes and proofs.
- [docs/changes.md](docs/changes.md): the release history.
- [docs/dev/](docs/dev/): design decisions, build order and known issues.

## Compiling

```sh
make            # builds build/ledger.so (Linux) or build/ledger.dylib (macOS)
make test       # runs the unit tests and the SQL tests
make wasm       # builds build/ledger-wasm32.a (needs wasi-sdk)
```

Then, in the `sqlite3` shell:

```sql
.load ./build/ledger
PRAGMA trusted_schema = ON;   -- the shell turns it off; tracked tables need it
SELECT ledger_version();
```

## Documentation build

```sh
node docs/build.mjs                       # docs/*.md -> build/site/*.html
python3 -m http.server -d build/site 8000 # then open http://localhost:8000
```

The site uses sqlite.org's own stylesheet (`docs/vendor/sqlite.css`, public domain) and markup.
The build fails on a broken link, or if `LEDGER_VERSION` in `src/ledger.c` differs from the
newest entry in `docs/changes.md`. Pushes to `main`, and each published release, rebuild the
site (`.github/workflows/pages.yml`); the download page and the home page's "Latest Release"
come from the GitHub releases.

## Releases

1. Set `LEDGER_VERSION` in `src/ledger.c`, and give the newest entry in `docs/changes.md` that
   version and the release date (`### 2027-01-15 (0.1.0)`). Push to `main`.
2. Tag and push: `git tag v0.1.0 && git push origin v0.1.0`. A tag with a suffix
   (`v0.1.0-rc1`) makes a pre-release, which the site ignores.

`.github/workflows/release.yml` then builds and tests Linux x64 and arm64, macOS arm64 and
wasm32, bundles the source and documentation, writes `SHA3-256SUMS`, publishes the GitHub
release with the `changes.md` entry as its notes, and rebuilds the site.

`demo/` holds an unpublished browser demo (sql.js rebuilt with the extension compiled in, by
`sh demo/build.sh`), kept as the basis for an interactive section of the site.

## Dependencies

All dependencies are copied into the repository (`vendor/`, and `docs/vendor/` for the
documentation build), so there is nothing to install apart from SQLite.

| Library | Version | License | Used for |
|---------|---------|---------|----------|
| [amosnier/sha-2](https://github.com/amosnier/sha-2) | commit `565f650` | Unlicense / 0BSD | SHA-256 |
| [QCBOR](https://github.com/laurencelundblade/QCBOR) | v1.7.0 | BSD-3-Clause | Deterministic CBOR entries; later, COSE receipts |
| [marked](https://github.com/markedjs/marked) | v16.4.2 | MIT | Documentation build only (`docs/vendor/`) |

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
docs/*.md            user documentation and site pages (built into HTML by docs/build.mjs)
docs/dev/DESIGN.md   design decisions, build order, open decisions
docs/dev/ISSUES.md   pending issues, limits and edge cases
demo/                browser demo (sql.js with the extension compiled in)
.github/workflows/   CI: lint; build/test on Linux (gcc, clang) and macOS (clang); sanitizers;
                     fuzzing; wasm32 build and tests
```

## License

Apache-2.0. See [LICENSE](LICENSE).
