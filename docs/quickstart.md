# SQLite Ledger In 5 Minutes Or Less

Here is what you do to start experimenting with the ledger extension without a lot of tedious
reading and configuration.

## Build the extension

You need a C compiler, make, and SQLite 3.38 or later with its headers. On macOS, install
SQLite from Homebrew or MacPorts; the `sqlite3` program that comes with macOS cannot load
extensions.

```
git clone https://github.com/LastByteLLC/sqlite-ledger
cd sqlite-ledger
make
```

This builds `build/ledger.so` on Linux or `build/ledger.dylib` on macOS.

## Track a table

Start the `sqlite3` shell, load the extension, and turn on
[trusted_schema](ledger.md#the_trusted_schema_setting), which the shell turns off. Then create
a table and track it:

```
$ sqlite3 bank.db
sqlite> .load ./build/ledger
sqlite> PRAGMA trusted_schema = ON;
sqlite> CREATE TABLE accounts(id INTEGER PRIMARY KEY, owner TEXT, balance INTEGER);
sqlite> INSERT INTO accounts VALUES (1, 'alice', 100), (2, 'bob', 50);
sqlite> SELECT ledger_track('accounts');
1
```

From now on, every change to `accounts` is logged. The two rows already in the table were
logged first.

## Make changes and read them back

```
sqlite> UPDATE accounts SET balance = 75 WHERE id = 2;
sqlite> DELETE FROM accounts WHERE id = 1;
sqlite> SELECT seq, op, key, old, new FROM ledger_changes(2);
3|insert|[1]||{"id":1,"owner":"alice","balance":100}
4|insert|[2]||{"id":2,"owner":"bob","balance":50}
6|update|[2]|{"balance":50}|{"balance":75}
8|delete|[1]|{"id":1,"owner":"alice","balance":100}|
sqlite> SELECT seq, op, old, new FROM ledger_history('accounts', 2);
4|insert||{"id":2,"owner":"bob","balance":50}
6|update|{"balance":50}|{"balance":75}
```

The missing sequence numbers are TXN entries, which start each transaction.

## Check the ledger

```
sqlite> SELECT ledger_check();
[]
```

An empty array means that the log, the tree, the schema and the table agree. Now change the
table behind the ledger's back, from a connection that has not loaded the extension:

```
$ sqlite3 bank.db "DROP TRIGGER _ledger_1_update; UPDATE accounts SET balance = 1000000 WHERE id = 2;"
```

and check again:

```
sqlite> SELECT value FROM json_each(ledger_check());
{"check":"schema","seq":null,"detail":"accounts: its tracking triggers are missing or out of date, so changes may not be logged; run SELECT ledger_exec('')"}
{"check":"table","seq":null,"detail":"accounts, key (2): the row differs from the log"}
```

## Record a commitment and prove consistency

The size of the log and its peaks are the ledger's commitment. Keep them somewhere the
database cannot change:

```
sqlite> SELECT ledger_size(), hex(ledger_peaks());
9|5F513739E165DA4F...F2B10FFF3D
```

Later, after more changes, the database can prove that it only appended to the log you
recorded:

```
sqlite> SELECT ledger_verify_consistency(9, ledger_size(), ledger_consistency(9),
   ...>                                  ledger_peaks(9), ledger_peaks());
1
```

In practice the old peaks come from your own record, not from ledger_peaks(9), and the check can
be run anywhere: [ledger_verify_consistency()](ledger.md#the_ledger_verify_consistency_function)
does not read the database.

## Next steps

- Read [The Ledger Extension](ledger.md) for every function, including
  [ledger_rewind()](ledger.md#the_ledger_rewind_function), erasable ledgers and checkpoints.
