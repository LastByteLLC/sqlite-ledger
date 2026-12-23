# About SQLite Ledger

SQLite Ledger is a loadable extension for [SQLite](https://www.sqlite.org/) that keeps a
verifiable record of every change made to selected tables. Each INSERT, UPDATE and DELETE on a
tracked table is appended to a log in the same database file, and a Merkle tree is maintained
over that log. With the tree, anyone who has recorded a short commitment to the log can later
verify that a given change is in it, and that the log has only been appended to since, in
O(log N) time and without trusting the database.

The extension is written in portable C11 and has no dependencies other than SQLite and two
small vendored libraries. It builds as a shared library for Linux and macOS, and as a static
archive for WebAssembly. The source code is distributed under the Apache 2.0 license.

Features:

- Captures row changes with ordinary triggers, which work in every build of SQLite.
- Logs schema changes, together with the statement that made them.
- Groups the changes of each transaction, with a timestamp.
- Encodes each change as deterministic CBOR, so that every platform hashes the same bytes.
- Uses the Merkle Mountain Range of the IETF SCITT working group's
  [MMR profile](https://datatracker.ietf.org/doc/draft-ietf-scitt-receipts-mmr-profile/), and
  passes its known-answer tests.
- Returns inclusion and consistency proofs, and verifies them without the database.
- Checks the log, the tree, the schema and the contents of every tracked table in one call.
- Undoes changes with a logged rewind that never deletes history.
- Optionally stores row values apart from the log, so that they can be erased while every proof
  stays valid.
- Writes verified checkpoint copies of the database.

The extension is pre-release software. The interface and the format may still change.

## Documentation

- [SQLite Ledger In 5 Minutes Or Less](quickstart.md): a first session in the `sqlite3` shell.
- [The Ledger Extension](ledger.md): the complete reference.
- [The Ledger Format](fileformat.md): the exact bytes of entries, hashes and proofs.

## Source Code

The source code, issue tracker and build instructions are on
[GitHub](https://github.com/LastByteLLC/sqlite-ledger).
