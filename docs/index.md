SQLite Ledger is a loadable extension for [SQLite](https://www.sqlite.org/) that keeps a
[verifiable](ledger.md#integrity_and_trust_model), [append-only](fileformat.md#entries) record
of every change made to selected tables, in the same database file. A
[Merkle tree](fileformat.md#the_tree) over that record lets anyone who holds a short commitment
prove that a change is in it, and that it has only grown since, without trusting the database.
[More Information...](about.md)

SQLite Ledger [source code](https://github.com/LastByteLLC/sqlite-ledger) is distributed under
the [Apache License 2.0](license.md) and is free to use for any purpose.

<!-- latest-release -->
