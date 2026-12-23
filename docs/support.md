# SQLite Ledger Support

### Bug Reports

Bugs are reported on the project's
[issue tracker](https://github.com/LastByteLLC/sqlite-ledger/issues). A good report gives the
version, from `SELECT ledger_version();`, the version of SQLite, from
`SELECT sqlite_version();`, and the shortest sequence of SQL statements that shows the problem.
The output of [ledger_check()](ledger.md#the_ledger_check_function) is often useful too.

### Security Problems

A problem that lets a change to a tracked table, to the log or to the tree go undetected by
[ledger_check()](ledger.md#the_ledger_check_function) or by proof verification is a security
problem. Such problems are reported privately, through the "Report a vulnerability" button on
the repository's [Security](https://github.com/LastByteLLC/sqlite-ledger/security) page, and not
in a public issue.

### Questions

Questions about using the extension may be asked on the
[issue tracker](https://github.com/LastByteLLC/sqlite-ledger/issues). Read the
[documentation](docs.md) first; the [quick start](quickstart.md) covers the common case.
