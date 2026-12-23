# Release History

This page provides a chronology of SQLite Ledger releases, newest first. The newest entry is
the version under development until it is given a date and released.

### Unreleased (0.0.1)

1. The first release.
2. Capture of INSERT, UPDATE and DELETE on tracked tables, with
   [ledger_track()](ledger.md#the_ledger_track_function) and
   [ledger_untrack()](ledger.md#the_ledger_untrack_function).
3. Logged schema changes through [ledger_exec()](ledger.md#the_ledger_exec_function).
4. Inclusion and consistency proofs, and functions to verify them without the database.
5. A full integrity check, [ledger_check()](ledger.md#the_ledger_check_function).
6. [ledger_rewind()](ledger.md#the_ledger_rewind_function), which undoes changes by writing new,
   logged changes.
7. [Erasable ledgers](ledger.md#erasable_ledgers) and [checkpoints](ledger.md#checkpoints).
8. The [ledger_changes and ledger_history](ledger.md#the_ledger_changes_and_ledger_history_table_valued_functions)
   table-valued functions.
9. Version 1 of the [ledger format](fileformat.md).
