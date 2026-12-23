# SQLite Ledger Download Page

<!-- downloads -->

### Build Product Names and Info

Build products are named using one of the following templates:

1. sqlite-ledger-src-*version*.tar.gz
2. sqlite-ledger-doc-*version*.zip
3. sqlite-ledger-*os*-*cpu*-*version*.zip
4. sqlite-ledger-wasm32-*version*.zip

The *version* is the release number in the usual three-part form, for example 0.1.0. Each zip
archive holds the built library under its usual name (`ledger.so`, `ledger.dylib` or
`ledger-wasm32.a`), so that SQLite derives the entry point `sqlite3_ledger_init` from the file
name, together with the LICENSE file.

The SHA3-256 hash of each file is shown beside it, and the file `SHA3-256SUMS` in each release
lists them all.

### Building From Source

A C11 compiler, make, and SQLite 3.38 or later with its headers are needed:

```
git clone https://github.com/LastByteLLC/sqlite-ledger
cd sqlite-ledger
make            # builds build/ledger.so (Linux) or build/ledger.dylib (macOS)
make test
```

See [Compiling and Loading](ledger.md#compiling_and_loading) for WebAssembly builds and for
loading the extension.

### Source Code Repositories

The source code is kept in a Git repository on GitHub at
<https://github.com/LastByteLLC/sqlite-ledger>. Each release is tagged v*version*.
