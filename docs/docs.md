# Documentation

<details class="cat" open><summary>Overview Documents</summary>

- [About SQLite Ledger](about.md) → A high-level overview of what the extension is and does.
- [SQLite Ledger In 5 Minutes Or Less](quickstart.md) → A first session in the `sqlite3` shell:
  build, track a table, check the ledger, and prove consistency.
- [Release History](changes.md) → The changes in each release.
- [License](license.md) → The terms under which SQLite Ledger is distributed.
- [Support](support.md) → How to report a bug or a security problem.

</details>

<details class="cat" open><summary>Programming Interfaces</summary>

- [The Ledger Extension](ledger.md) → The complete reference for the SQL functions.
- [Compiling and Loading](ledger.md#compiling_and_loading) → Native and WebAssembly builds, and
  the trusted_schema setting.
- [Interface Overview](ledger.md#interface_overview) → A list of every function, with its
  arguments.
- [Function Details](ledger.md#function_details) → One section for each function.

</details>

<details class="cat" open><summary>Features</summary>

- [Schema Changes](ledger.md#schema_changes) → How CREATE, ALTER and DROP are logged.
- [Erasable Ledgers](ledger.md#erasable_ledgers) → Removing stored values while every proof stays
  valid.
- [Checkpoints](ledger.md#checkpoints) → Verified copies of the database tied to a log prefix.
- [Integrity and Trust Model](ledger.md#integrity_and_trust_model) → What the ledger proves, and
  to whom.

</details>

<details class="cat" open><summary>Technical and Design Documentation</summary>

- [The Ledger Format](fileformat.md) → The exact bytes of entries, hashes and proofs.
- [The Tree](fileformat.md#the_tree) → Numbering, hashing and proofs in the Merkle Mountain Range.
- [Entries](fileformat.md#entries) → The CBOR encoding of each entry type.
- [Storage](fileformat.md#storage) → The tables that hold the ledger.
- [Limitations](ledger.md#limitations) → Known limits of the current release.
- [Future Directions](ledger.md#future_directions) → Planned features.
- [Design Notes](https://github.com/LastByteLLC/sqlite-ledger/blob/main/docs/dev/DESIGN.md) →
  Rationale, decisions and build order.
- [Known Issues](https://github.com/LastByteLLC/sqlite-ledger/blob/main/docs/dev/ISSUES.md) →
  Open questions and deferred work.

</details>
