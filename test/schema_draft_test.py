"""Checks the SQL schema draft without the C extension.

ledger_sha256 is supplied by Python here; the extension must provide the same
function (text in, lowercase hex SHA-256 of its UTF-8 bytes out).

Usage: python test/schema_draft_test.py
"""

import hashlib
import json
import pathlib
import sqlite3
import sys

ROOT = pathlib.Path(__file__).resolve().parent.parent
ZERO = "0" * 64
failures = 0


def check(cond, label):
    global failures
    print(("ok   " if cond else "FAIL ") + label)
    if not cond:
        failures += 1


def connect():
    db = sqlite3.connect(":memory:", isolation_level=None)
    db.create_function(
        "ledger_sha256",
        1,
        lambda s: None if s is None else hashlib.sha256(s.encode("utf-8")).hexdigest(),
        deterministic=True,
    )
    db.executescript((ROOT / "sql" / "ledger_schema.sql").read_text(encoding="utf-8"))
    db.executescript((ROOT / "sql" / "example_accounts.sql").read_text(encoding="utf-8"))
    return db


def first_bad(db):
    return db.execute("SELECT MIN(seq) FROM _ledger_bad").fetchone()[0]


def main():
    db = connect()
    check(first_bad(db) is None, "empty ledger verifies")

    db.execute("INSERT INTO accounts VALUES (1, 'ada', 100)")
    db.execute("INSERT INTO accounts VALUES (2, 'bob', 50)")
    db.execute("UPDATE accounts SET balance = 70 WHERE id = 1")
    db.execute("DELETE FROM accounts WHERE id = 2")

    rows = db.execute(
        "SELECT seq, op, row_key, old, new, prev_hash, hash FROM _ledger ORDER BY seq"
    ).fetchall()
    check([r[0] for r in rows] == [1, 2, 3, 4], "seq is 1..4 with no gaps")
    check([r[1] for r in rows] == ["I", "I", "U", "D"], "ops recorded in order")
    check(rows[0][5] == ZERO, "first entry links to the zero hash")
    check(all(rows[i][5] == rows[i - 1][6] for i in range(1, 4)), "each entry links to the previous hash")
    check(rows[0][3] is None and json.loads(rows[0][4]) == {"id": 1, "owner": "ada", "balance": 100},
          "insert stores new row only")
    check(json.loads(rows[2][3])["balance"] == 100 and json.loads(rows[2][4])["balance"] == 70,
          "update stores old and new row")
    check(json.loads(rows[3][3])["owner"] == "bob" and rows[3][4] is None, "delete stores old row only")
    check(json.loads(rows[2][2]) == [1], "row_key is the primary key as a JSON array")
    check(first_bad(db) is None, "intact chain verifies")

    # Independent recomputation of one hash, outside SQLite.
    seq, ts, tbl, op, row_key, old, new, prev_hash, stored = db.execute(
        "SELECT seq, ts, tbl, op, row_key, old, new, prev_hash, hash FROM _ledger WHERE seq = 3"
    ).fetchone()
    payload = json.dumps([seq, ts, tbl, op, row_key, old, new], separators=(",", ":"), ensure_ascii=False)
    check(hashlib.sha256((prev_hash + payload).encode("utf-8")).hexdigest() == stored,
          "hash can be recomputed outside SQLite")

    # Append-only guards.
    for sql, label in [
        ("UPDATE _ledger SET new = '{}' WHERE seq = 1", "UPDATE on _ledger is refused"),
        ("DELETE FROM _ledger WHERE seq = 1", "DELETE on _ledger is refused"),
    ]:
        try:
            db.execute(sql)
            check(False, label)
        except sqlite3.DatabaseError:
            check(True, label)

    # Rolled-back change leaves no entry.
    db.execute("BEGIN")
    db.execute("INSERT INTO accounts VALUES (3, 'eve', 1)")
    db.execute("ROLLBACK")
    check(db.execute("SELECT COUNT(*) FROM _ledger").fetchone()[0] == 4, "rollback leaves no entry")

    # Tampering by someone who removes the guards first.
    def tampered(sql):
        t = connect()
        t.execute("INSERT INTO accounts VALUES (1, 'ada', 100)")
        t.execute("INSERT INTO accounts VALUES (2, 'bob', 50)")
        t.execute("UPDATE accounts SET balance = 70 WHERE id = 1")
        t.execute("DROP TRIGGER _ledger_no_update")
        t.execute("DROP TRIGGER _ledger_no_delete")
        t.execute(sql)
        return first_bad(t)

    check(tampered("UPDATE _ledger SET new = replace(new, '50', '5000') WHERE seq = 2") == 2,
          "edited value is detected at its seq")
    check(tampered("DELETE FROM _ledger WHERE seq = 2") == 3, "deleted middle entry is detected")
    check(tampered("UPDATE _ledger SET ts = '2000-01-01T00:00:00.000Z' WHERE seq = 1") == 1,
          "edited timestamp is detected")
    check(tampered("DELETE FROM _ledger WHERE seq = 3") is None,
          "deleted LAST entry is NOT detected by the chain alone (needs external head)")

    # Known gap: REPLACE deletes the old row without firing the delete trigger
    # unless recursive_triggers is on.
    def replace_ops(recursive):
        r = connect()
        r.execute(f"PRAGMA recursive_triggers = {'ON' if recursive else 'OFF'}")
        r.execute("INSERT INTO accounts VALUES (1, 'ada', 100)")
        r.execute("INSERT OR REPLACE INTO accounts VALUES (1, 'mallory', 999)")
        return [x[0] for x in r.execute("SELECT op FROM _ledger ORDER BY seq")]

    check(replace_ops(False) == ["I", "I"], "REPLACE with recursive_triggers OFF: old row's delete is NOT logged")
    check(replace_ops(True) == ["I", "D", "I"], "REPLACE with recursive_triggers ON: delete is logged")

    print(f"\nSQLite {sqlite3.sqlite_version}: {failures} failure(s)")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
