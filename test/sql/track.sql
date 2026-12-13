-- Tracking: every way a row can change is logged, as exactly the expected entry.
-- Expected bytes were computed with Python's cbor2 (canonical=True).

-- Row-change entries, without the TXN headers, newest last.
CREATE TEMP VIEW changes AS
SELECT seq, hex(entry) AS e FROM _ledger WHERE substr(entry, 1, 2) <> x'8208';
CREATE TEMP TABLE mark(n);
INSERT INTO mark VALUES (1); -- after INIT
CREATE TEMP VIEW since AS
SELECT group_concat(e, ' ' ORDER BY seq) AS e FROM changes WHERE seq >= (SELECT n FROM mark);

-- Bad targets.
-- error: no such table: main.nope
SELECT ledger_track('nope');
CREATE TABLE nopk(a, b);
-- error: nopk has no PRIMARY KEY
SELECT ledger_track('nopk');
CREATE VIEW vw AS SELECT 1 AS x;
-- error: no such table: main.vw
SELECT ledger_track('vw');

-- Tracking initializes the ledger, then logs TRACK and every existing row.
CREATE TABLE t(id INTEGER PRIMARY KEY, v TEXT);
INSERT INTO t VALUES (1, 'a'), (2, 'b');
SELECT ledger_track('T') = 1;
SELECT e = '8405016174782E435245415445205441424C45207428696420494E5445474552205052494D415259204B45592C2076205445585429 840101810182016161 840101810282026162' FROM since;
SELECT count(*) = 3 FROM sqlite_schema WHERE type = 'trigger' AND name LIKE '\_ledger\_1\_%' ESCAPE '\';
SELECT name = 't' AND active = 1 FROM _ledger_tables WHERE tbl = 1;
-- error: t is already tracked
SELECT ledger_track('t');
-- error: _ledger is an internal table
SELECT ledger_track('_ledger');
PRAGMA recursive_triggers;

-- INSERT, UPDATE (changed columns only), no-op UPDATE (not logged), DELETE.
UPDATE mark SET n = ledger_size();
INSERT INTO t VALUES (3, 'c');
UPDATE t SET v = 'C' WHERE id = 3;
UPDATE t SET v = v WHERE id = 3;
DELETE FROM t WHERE id = 3;
SELECT e = '840101810382036163 85020181030282816163816143 840301810382036143' FROM since;

-- UPSERT, REPLACE (its delete needs recursive_triggers), primary-key change.
UPDATE mark SET n = ledger_size();
INSERT INTO t VALUES (1, 'z') ON CONFLICT (id) DO UPDATE SET v = excluded.v;
REPLACE INTO t VALUES (2, 'y');
UPDATE t SET id = 10 WHERE id = 1;
SELECT e = '8502018101028281616181617A 840301810282026162 840101810282026179 850201810101828101810A' FROM since;

-- DELETE without WHERE logs every row.
UPDATE mark SET n = ledger_size();
DELETE FROM t;
SELECT e = '840301810282026179 840301810A820A617A' FROM since;

-- One TXN header per transaction; a rollback leaves nothing.
UPDATE mark SET n = ledger_size();
BEGIN;
INSERT INTO t VALUES (20, 'p');
INSERT INTO t VALUES (21, 'q');
INSERT INTO t VALUES (22, 'r');
COMMIT;
SELECT ledger_size() - (SELECT n FROM mark) = 4;
UPDATE mark SET n = ledger_size();
BEGIN;
INSERT INTO t VALUES (23, 's');
ROLLBACK;
SELECT ledger_size() = (SELECT n FROM mark);

-- Composite key in PRIMARY KEY order, WITHOUT ROWID, a REAL.
SELECT ledger_exec('CREATE TABLE w(a TEXT, b INT, v, PRIMARY KEY (b, a)) WITHOUT ROWID');
SELECT ledger_track('w') = 1;
UPDATE mark SET n = ledger_size();
INSERT INTO w VALUES ('x', 5, 1.5);
SELECT e = '8401028205617883617805F93E00' FROM since;

-- Generated columns are not logged.
SELECT ledger_exec('CREATE TABLE g(id INTEGER PRIMARY KEY, a, b AS (a * 2))');
SELECT ledger_track('g') = 1;
UPDATE mark SET n = ledger_size();
INSERT INTO g(id, a) VALUES (1, 4);
SELECT e = '8401038101820104' FROM since;

-- Foreign-key cascades fire the child's triggers.
PRAGMA foreign_keys = ON;
SELECT ledger_exec('CREATE TABLE p(id INTEGER PRIMARY KEY);
  CREATE TABLE c(id INTEGER PRIMARY KEY, pid REFERENCES p(id) ON DELETE CASCADE)');
INSERT INTO p VALUES (1);
INSERT INTO c VALUES (7, 1);
SELECT ledger_track('p') = 1;
SELECT ledger_track('c') = 1;
UPDATE mark SET n = ledger_size();
DELETE FROM p WHERE id = 1;
SELECT count(*) = 2 FROM changes WHERE seq >= (SELECT n FROM mark) AND e IN ('8403058107820701', '84030481018101');

-- Untracking logs UNTRACK, drops the triggers, and stops logging.
SELECT ledger_untrack('t') = 1;
SELECT e = '820601' FROM changes ORDER BY seq DESC LIMIT 1;
SELECT count(*) = 0 FROM sqlite_schema WHERE type = 'trigger' AND name LIKE '\_ledger\_1\_%' ESCAPE '\';
UPDATE mark SET n = ledger_size();
INSERT INTO t VALUES (30, 'not logged');
SELECT ledger_size() = (SELECT n FROM mark);
-- error: t is not tracked
SELECT ledger_untrack('t');
-- Tracking the same table again keeps its id and logs the current rows.
SELECT ledger_track('t') = 1;
SELECT tbl = 1 FROM _ledger_tables WHERE name = 't' AND active = 1;

-- Only triggers should call _ledger_append.
-- error: not authorized to use function
SELECT _ledger_append(1, 1, 1, 123, 123, 'unlogged');

-- The log replays to the tables.
SELECT ledger_check() = '[]';

-- Every logged entry is canonical, and the tree still proves every entry.
SELECT count(*) = 0 FROM _ledger
WHERE NOT ledger_verify_inclusion(entry, seq, ledger_size(), ledger_prove(seq), ledger_peaks());

-- With trusted_schema OFF (the sqlite3 shell's default), writes fail rather than go unlogged.
PRAGMA trusted_schema = OFF;
-- error: unsafe use of _ledger_append()
INSERT INTO t VALUES (40, 'refused');
PRAGMA trusted_schema = ON;

-- A name stays with its table (ISSUES Q6).
SELECT ledger_exec('CREATE TABLE na(id INTEGER PRIMARY KEY)') = 1;
SELECT ledger_track('na') = 1;
SELECT ledger_exec('ALTER TABLE na RENAME TO nb') = 1;
SELECT ledger_exec('CREATE TABLE na(id INTEGER PRIMARY KEY)') = 1;
-- error: na was the name of another tracked table, since dropped or renamed
SELECT ledger_track('na');
SELECT ledger_exec('ALTER TABLE na RENAME TO nc') = 1;
SELECT ledger_exec('CREATE TABLE nd(id INTEGER PRIMARY KEY)') = 1;
SELECT ledger_track('nd') = 1;
SELECT ledger_exec('ALTER TABLE nd RENAME TO ne') = 1;
-- error: nd was the name of another tracked table; a name stays with its table
SELECT ledger_exec('ALTER TABLE nb RENAME TO nd');
-- The original table can take its old name back, even untracked.
SELECT ledger_untrack('nb') = 1;
SELECT ledger_exec('DROP TABLE nc; ALTER TABLE nb RENAME TO NA') = 1;
SELECT ledger_track('na') = 1;
SELECT count(*) = 1 FROM _ledger_tables WHERE name = 'NA' AND active = 1;
-- A dropped table's name can't be tracked again by a new table.
-- error: is dropped and made again in one ledger_exec
SELECT ledger_exec('DROP TABLE na; CREATE TABLE na(id INTEGER PRIMARY KEY)');
SELECT ledger_exec('DROP TABLE na') = 1;
SELECT active = -1 FROM _ledger_tables WHERE name = 'NA';
SELECT ledger_exec('CREATE TABLE na(id INTEGER PRIMARY KEY)') = 1;
-- error: na was the name of another tracked table
SELECT ledger_track('na');
SELECT ledger_check() = '[]';
