-- ledger_check() on intact ledgers: every kind of change replays to the real tables.
CREATE TEMP VIEW problems AS SELECT value->>'check' AS kind, value->>'detail' AS detail
FROM json_each(ledger_check());

CREATE TABLE t(id INTEGER PRIMARY KEY, v TEXT, n REAL, b BLOB);
INSERT INTO t VALUES (1, 'a', 1.5, x'00'), (2, 'b', NULL, NULL);
SELECT ledger_track('t') = 1;
SELECT ledger_check() = '[]';

-- Every way of changing rows.
INSERT INTO t VALUES (3, 'c', 0.1, x'ff'), (4, 'd', -0.0, x'');
UPDATE t SET v = 'B', n = 2 WHERE id = 2;
UPDATE t SET id = 30 WHERE id = 3;
DELETE FROM t WHERE id = 1;
REPLACE INTO t VALUES (4, 'D', 4, NULL);
INSERT INTO t VALUES (2, 'x', 0, NULL) ON CONFLICT (id) DO UPDATE SET v = 'up';
INSERT INTO t VALUES (5, CAST(x'ff' AS TEXT), 1e300, zeroblob(3));
SELECT ledger_check() = '[]';

-- Schema changes: add, rename and drop a column, rename the table.
SELECT ledger_exec('ALTER TABLE t ADD COLUMN w DEFAULT 7') = 1;
INSERT INTO t VALUES (6, 'f', 6, NULL, 8);
UPDATE t SET w = 9 WHERE id = 2;
SELECT ledger_exec('ALTER TABLE t RENAME COLUMN v TO label') = 1;
UPDATE t SET label = 'L' WHERE id = 6;
SELECT ledger_exec('ALTER TABLE t DROP COLUMN b') = 1;
SELECT ledger_exec('ALTER TABLE t RENAME TO t2') = 1;
DELETE FROM t2 WHERE id = 30;
SELECT ledger_check() = '[]';

-- Composite keys, WITHOUT ROWID; untracking and tracking again.
SELECT ledger_exec('CREATE TABLE w(a TEXT, b INT, v, PRIMARY KEY (b, a)) WITHOUT ROWID') = 1;
INSERT INTO w VALUES ('x', 1, 'p'), ('y', 1, 'q');
SELECT ledger_track('w') = 1;
UPDATE w SET a = 'z' WHERE a = 'x';
SELECT ledger_untrack('w') = 1;
INSERT INTO w VALUES ('n', 2, 'not logged');
SELECT ledger_track('w') = 1;
DELETE FROM w WHERE b = 1;
SELECT ledger_check() = '[]';

-- A dropped tracked table.
SELECT ledger_exec('DROP TABLE w') = 1;
SELECT ledger_check() = '[]';
SELECT count(*) = 0 FROM problems;
