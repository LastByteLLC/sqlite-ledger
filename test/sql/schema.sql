-- Schema logging: ledger_exec, the authorizer, and tracked tables across DDL.
-- Expected bytes were computed with Python's cbor2 (canonical=True).
CREATE TEMP VIEW last AS
SELECT hex(entry) AS e FROM _ledger WHERE substr(entry, 1, 2) <> x'8208' ORDER BY seq DESC LIMIT 1;

-- Before a ledger exists, DDL is unrestricted.
CREATE TABLE t(id INTEGER PRIMARY KEY, v TEXT);
INSERT INTO t VALUES (1, 'a');
SELECT ledger_track('t') = 1;

-- After: DDL on main must go through ledger_exec. TEMP objects are not logged, so allowed.
-- error: not authorized
CREATE TABLE u(x);
-- error: not authorized
CREATE INDEX tv ON t(v);
-- error: not authorized
DROP TABLE t;
CREATE TEMP TABLE scratch(x);
DROP TABLE scratch;

-- [4, stmt, [[type, name, old_sql, new_sql]]]
SELECT ledger_exec('CREATE TABLE u(x)') = 1;
SELECT e = '830471435245415445205441424C4520752878298184657461626C656175F671435245415445205441424C452075287829' FROM last;

-- Nothing changed: nothing logged.
CREATE TEMP TABLE mark AS SELECT ledger_size() AS n;
SELECT ledger_exec('CREATE TABLE IF NOT EXISTS u(x)') = 1;
SELECT ledger_size() = (SELECT n FROM mark);

-- Adding a column to a tracked table: logged, and its triggers now log the new column.
SELECT ledger_exec('ALTER TABLE t ADD COLUMN w') = 1;
SELECT e = '8304781A414C544552205441424C4520742041444420434F4C554D4E20778184657461626C656174782E435245415445205441424C45207428696420494E5445474552205052494D415259204B45592C20762054455854297831435245415445205441424C45207428696420494E5445474552205052494D415259204B45592C207620544558542C207729' FROM last;
INSERT INTO t VALUES (2, 'b', 7);
SELECT e = '84010181028302616207' FROM last;

-- Renaming a tracked table: the item carries the old name; tracking follows the table.
SELECT ledger_exec('ALTER TABLE t RENAME TO t2') = 1;
SELECT e = '8304781A414C544552205441424C4520742052454E414D4520544F2074328185657461626C656274327831435245415445205441424C45207428696420494E5445474552205052494D415259204B45592C207620544558542C2077297834435245415445205441424C45202274322228696420494E5445474552205052494D415259204B45592C207620544558542C2077296174' FROM last;
SELECT name = 't2' AND active FROM _ledger_tables WHERE tbl = 1;
DELETE FROM t2 WHERE id = 2;
SELECT substr(e, 1, 6) = '840301' FROM last;

-- Dropping a column that the triggers named works (they are rebuilt).
SELECT ledger_exec('ALTER TABLE t2 DROP COLUMN w') = 1;
INSERT INTO t2 VALUES (3, 'c');
SELECT e = '840101810382036163' FROM last;

-- Several statements, one entry; an index and a view are logged too.
UPDATE mark SET n = ledger_size();
SELECT ledger_exec('CREATE INDEX t2v ON t2(v); CREATE VIEW vv AS SELECT v FROM t2') = 1;
SELECT ledger_size() - (SELECT n FROM mark) = 2; -- TXN + SCHEMA

-- Dropping a tracked table ends its tracking.
SELECT ledger_exec('DROP VIEW vv; DROP TABLE t2') = 1;
SELECT active = -1 FROM _ledger_tables WHERE tbl = 1;
SELECT count(*) = 0 FROM sqlite_schema WHERE name LIKE '\_ledger\_1\_%' ESCAPE '\';

-- Only schema changes; failures leave nothing behind.
UPDATE mark SET n = ledger_size();
-- error: ledger_exec runs schema changes only
SELECT ledger_exec('INSERT INTO u VALUES (1)');
-- error: not authorized
SELECT ledger_exec('BEGIN');
-- error: not authorized
SELECT ledger_exec('CREATE TABLE _ledger_x(a)');
-- error: not authorized
SELECT ledger_exec('DROP TABLE _ledger');
-- error: names starting with _ledger are reserved
SELECT ledger_exec('ALTER TABLE u RENAME TO _ledger_u');
-- error: table a already exists
SELECT ledger_exec('CREATE TABLE a(x); CREATE TABLE a(x)');
SELECT count(*) = 0 FROM sqlite_schema WHERE name IN ('a', '_ledger_u');
SELECT ledger_size() = (SELECT n FROM mark);
SELECT ledger_exec('SELECT 1') = 1;
SELECT ledger_size() = (SELECT n FROM mark);

SELECT ledger_check() = '[]';

-- The mirror matches the schema, and every entry is still provable.
SELECT count(*) = 0 FROM (
  SELECT type, name, sql FROM main.sqlite_schema WHERE name NOT LIKE '\_ledger%' ESCAPE '\'
  EXCEPT SELECT type, name, sql FROM _ledger_schema);
SELECT count(*) = 0 FROM _ledger
WHERE NOT ledger_verify_inclusion(entry, seq, ledger_size(), ledger_prove(seq), ledger_peaks());
