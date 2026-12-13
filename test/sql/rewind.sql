-- ledger_rewind(): undo every change after an entry, logged as new changes plus REWIND.
CREATE TABLE t(id INTEGER PRIMARY KEY, v TEXT, n REAL, b BLOB);
SELECT ledger_track('t') = 1;
-- 0 INIT, 1 TXN, 2 TRACK; 3 TXN, 4 INSERT; 5 TXN, 6 INSERT
INSERT INTO t VALUES (1, 'a', 1.5, x'00');
INSERT INTO t VALUES (2, 'b', NULL, NULL);
SELECT ledger_size() = 7;

-- Undo entry 6: 7 TXN, 8 DELETE, 9 REWIND [7, 4, 7, peaks of size 7, "undo"].
SELECT ledger_rewind(4, 'undo') = 1;
SELECT count(*) = 1 AND min(id) = 1 FROM t;
SELECT hex(entry) = '8507040758' || '60' || hex(ledger_peaks(7)) || '64' || hex('undo')
FROM _ledger WHERE seq = 9;
SELECT hex(entry) = '8403018102' || '84026162F6F6' FROM _ledger WHERE seq = 8;
SELECT ledger_check() = '[]';

-- Every kind of change, rewound: the table is back, byte for byte, and the log only grew.
CREATE TEMP TABLE before AS SELECT id, v, n, b, typeof(v) tv, typeof(n) tn FROM t;
CREATE TEMP TABLE mark AS SELECT ledger_size() - 1 AS seq, ledger_peaks() AS peaks;
INSERT INTO t VALUES (3, 'c', 0.1, x'ff'), (4, 'd', -0.0, x'');
UPDATE t SET v = 'B', n = 2 WHERE id = 1;
UPDATE t SET id = 30 WHERE id = 3;
DELETE FROM t WHERE id = 4;
REPLACE INTO t VALUES (30, 'R', 3, NULL);
INSERT INTO t VALUES (1, 'x', 0, NULL) ON CONFLICT (id) DO UPDATE SET v = 'up';
INSERT INTO t VALUES (5, CAST(x'ff' AS TEXT), 1e300, zeroblob(3));
BEGIN;
UPDATE t SET b = x'01' WHERE id = 5;
DELETE FROM t WHERE id = 1;
COMMIT;
CREATE TEMP TABLE after AS SELECT id, v, n, b, typeof(v) tv, typeof(n) tn FROM t;
CREATE TEMP TABLE mark2 AS SELECT ledger_size() - 1 AS seq;
SELECT ledger_rewind((SELECT seq FROM mark), 'revert bad import') = 11;
SELECT NOT EXISTS (SELECT id, v, n, b, typeof(v), typeof(n) FROM t EXCEPT SELECT * FROM before)
   AND NOT EXISTS (SELECT * FROM before EXCEPT SELECT id, v, n, b, typeof(v), typeof(n) FROM t);
-- The earlier history is untouched: the old accumulator is still a prefix of the tree.
SELECT ledger_peaks((SELECT seq FROM mark) + 1) = (SELECT peaks FROM mark);
SELECT ledger_check() = '[]';

-- Rewinding the rewind (to just before it) redoes the changes.
SELECT ledger_rewind((SELECT seq FROM mark2), NULL) = 11;
SELECT NOT EXISTS (SELECT id, v, n, b, typeof(v), typeof(n) FROM t EXCEPT SELECT * FROM after)
   AND NOT EXISTS (SELECT * FROM after EXCEPT SELECT id, v, n, b, typeof(v), typeof(n) FROM t);
SELECT ledger_check() = '[]';
-- A NULL reason is stored as null.
SELECT hex(substr(entry, -1)) = 'F6' FROM _ledger WHERE seq = ledger_size() - 1;

-- Rewinding past the rewinds themselves gets back to the start.
SELECT ledger_rewind((SELECT seq FROM mark), 'again') = 33;
SELECT NOT EXISTS (SELECT id, v, n, b, typeof(v), typeof(n) FROM t EXCEPT SELECT * FROM before);
SELECT ledger_check() = '[]';

-- Rewinding to the last entry undoes nothing but is still logged.
SELECT ledger_rewind(ledger_size() - 1, 'nothing') = 0;

-- Not into the middle of a transaction: that state never existed (ISSUES R7).
BEGIN;
INSERT INTO t VALUES (7, 'g', 7, NULL);
CREATE TEMP TABLE mid AS SELECT ledger_size() - 1 AS seq;
INSERT INTO t VALUES (8, 'h', 8, NULL);
COMMIT;
-- error: entry
SELECT ledger_rewind((SELECT seq FROM mid), 'half');
-- error: is inside a transaction
SELECT ledger_rewind((SELECT seq FROM mid) - 1, 'at its TXN');
SELECT (SELECT count(*) FROM t WHERE id IN (7, 8)) = 2;
DELETE FROM t WHERE id = 8;

-- Inside the caller's transaction: rolled back with it.
CREATE TEMP TABLE size0 AS SELECT ledger_size() AS n;
BEGIN;
SELECT ledger_rewind((SELECT seq FROM mark), 'temp') > 0;
ROLLBACK;
SELECT ledger_size() = (SELECT n FROM size0) AND (SELECT count(*) FROM t WHERE id = 7) = 1;

-- Bad arguments.
-- error: seq must be from 0 to
SELECT ledger_rewind(ledger_size(), 'x');
-- error: seq must be from 0 to
SELECT ledger_rewind(-1, 'x');
-- error: seq must be an integer
SELECT ledger_rewind('3', 'x');

-- Schema changes that leave tracked tables' columns alone don't block (ISSUES R1); the
-- schema itself isn't rewound.
CREATE TEMP TABLE pre AS SELECT ledger_size() - 1 AS seq;
INSERT INTO t VALUES (9, 'i', 9, NULL);
SELECT ledger_exec('CREATE INDEX t_v ON t(v); CREATE TABLE side(x)') = 1;
INSERT INTO t VALUES (10, 'j', 10, NULL);
SELECT ledger_rewind((SELECT seq FROM pre), 'past an index') = 2;
SELECT (SELECT count(*) FROM t WHERE id IN (9, 10)) = 0
   AND (SELECT count(*) FROM sqlite_schema WHERE name IN ('t_v', 'side')) = 2;
INSERT INTO t VALUES (9, 'i', 9, NULL);

-- Altering or dropping a tracked table blocks; nothing is written. A rename doesn't.
SELECT ledger_exec('CREATE TABLE s(id INTEGER PRIMARY KEY, a)') = 1;
SELECT ledger_track('s') = 1;
DELETE FROM pre;
INSERT INTO pre SELECT ledger_size() - 1;
INSERT INTO s VALUES (1, 'x');
SELECT ledger_exec('ALTER TABLE s ADD COLUMN b') = 1;
INSERT INTO s VALUES (2, 'y', 1);
DELETE FROM size0;
INSERT INTO size0 SELECT ledger_size();
-- error: a schema change that alters or drops s
SELECT ledger_rewind((SELECT seq FROM pre), 'x');
SELECT ledger_size() = (SELECT n FROM size0) AND (SELECT count(*) FROM s) = 2;
SELECT ledger_rewind(ledger_size() - 3, 'after ddl') = 1;
DELETE FROM pre;
INSERT INTO pre SELECT ledger_size() - 1;
INSERT INTO s VALUES (3, 'z', 2);
SELECT ledger_exec('ALTER TABLE s RENAME TO s2') = 1;
INSERT INTO s2 VALUES (4, 'w', 3);
SELECT ledger_rewind((SELECT seq FROM pre), 'past a rename') = 2;
SELECT group_concat(id) = '1' FROM s2;
-- error: can't rewind past entry
SELECT ledger_rewind((SELECT seq FROM mark), 'x');

-- Other triggers on a table would run on the undo writes: refused (ISSUES R2).
SELECT ledger_exec('CREATE TABLE audit(x); CREATE TRIGGER s2_log AFTER DELETE ON s2
                    BEGIN INSERT INTO audit VALUES (old.id); END') = 1;
DELETE FROM pre;
INSERT INTO pre SELECT ledger_size() - 1;
INSERT INTO s2 VALUES (5, 'v', 4);
-- error: its trigger s2_log would run on the undo writes
SELECT ledger_rewind((SELECT seq FROM pre), 'x');
CREATE TEMP TRIGGER s2_tmp AFTER INSERT ON main.s2 BEGIN SELECT 1; END;
SELECT ledger_exec('DROP TRIGGER s2_log') = 1;
-- error: its trigger s2_tmp would run
SELECT ledger_rewind((SELECT seq FROM pre), 'x');
DROP TRIGGER s2_tmp;
SELECT ledger_rewind((SELECT seq FROM pre), 'no triggers') = 1;
SELECT count(*) = 0 FROM audit;

-- A row changed without being logged stops the rewind, and nothing is written.
DELETE FROM pre;
INSERT INTO pre SELECT ledger_size() - 1;
UPDATE t SET v = 'logged' WHERE id = 9;
SELECT ledger_test_raw('DROP TRIGGER "_ledger_1_update"; UPDATE t SET v = ''sneaky'' WHERE id = 9') = 1;
DELETE FROM size0;
INSERT INTO size0 SELECT ledger_size();
-- error: isn't as the log left it
SELECT ledger_rewind((SELECT seq FROM pre), 'x');
SELECT ledger_size() = (SELECT n FROM size0) AND (SELECT v FROM t WHERE id = 9) = 'sneaky';
-- Put it back, still unlogged (the trigger is still missing), and repair the triggers.
SELECT ledger_test_raw('UPDATE t SET v = ''logged'' WHERE id = 9') = 1;
SELECT ledger_exec('') = 1;
SELECT ledger_check() = '[]';

-- Foreign keys: undoing a cascade puts children back before their parent.
PRAGMA foreign_keys = ON;
SELECT ledger_exec('CREATE TABLE p(id INTEGER PRIMARY KEY);
                    CREATE TABLE c(id INTEGER PRIMARY KEY, p REFERENCES p ON DELETE CASCADE)') = 1;
INSERT INTO p VALUES (1), (2);
INSERT INTO c VALUES (10, 1), (11, 1), (20, 2);
SELECT ledger_track('p') = 1;
SELECT ledger_track('c') = 1;
DELETE FROM pre;
INSERT INTO pre SELECT ledger_size() - 1;
DELETE FROM p WHERE id = 1;
SELECT (SELECT count(*) FROM c) = 1;
SELECT ledger_rewind((SELECT seq FROM pre), 'cascade') = 3;
SELECT (SELECT count(*) FROM c) = 3 AND (SELECT count(*) FROM p) = 2;
SELECT count(*) = 0 FROM pragma_foreign_key_check;
SELECT ledger_check() = '[]';
-- A rewind that would break a foreign key fails and leaves nothing (u isn't tracked).
SELECT ledger_exec('CREATE TABLE u(id INTEGER PRIMARY KEY, p REFERENCES p)') = 1;
DELETE FROM pre;
INSERT INTO pre SELECT ledger_size() - 1;
INSERT INTO p VALUES (5);
INSERT INTO u VALUES (1, 5);
DELETE FROM size0;
INSERT INTO size0 SELECT ledger_size();
-- error: FOREIGN KEY constraint failed
SELECT ledger_rewind((SELECT seq FROM pre), 'x');
SELECT ledger_size() = (SELECT n FROM size0) AND (SELECT count(*) FROM p WHERE id = 5) = 1;
SELECT ledger_check() = '[]';
