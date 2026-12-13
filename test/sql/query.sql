-- ledger_changes() and ledger_history().
CREATE TABLE t(id INTEGER PRIMARY KEY, v TEXT, n REAL, b BLOB);
INSERT INTO t VALUES (1, 'a"\', 1.0, x'00ff');
SELECT ledger_track('t') = 1;
BEGIN;
INSERT INTO t VALUES (2, 'b', 0.1, NULL);
UPDATE t SET v = 'B', n = 1e300 WHERE id = 2;
COMMIT;
UPDATE t SET id = 3 WHERE id = 2;
SELECT ledger_exec('ALTER TABLE t RENAME COLUMN v TO label') = 1;
INSERT INTO t VALUES (4, CAST(x'ff' AS TEXT), 9e999, NULL);
DELETE FROM t WHERE id = 1;

-- The feed: every entry but INIT and TXN, with its transaction.
CREATE TEMP TABLE feed AS SELECT * FROM ledger_changes(0);
SELECT group_concat(seq || ':' || txn || ':' || op, ' ') =
  '2:1:track 3:1:insert 5:4:insert 6:4:update 8:7:update 10:9:schema 12:11:insert 14:13:delete'
FROM feed;
SELECT count(*) = 8 AND count(*) = count(ts) FROM feed;
SELECT ts = (SELECT ts FROM feed WHERE seq = 5) FROM feed WHERE seq = 6;
SELECT count(*) = 8 FROM ledger_changes;
SELECT count(*) = 8 FROM ledger_changes(-1);
SELECT group_concat(seq) = '12,14' FROM ledger_changes(10);
SELECT count(*) = 0 FROM ledger_changes(14);
-- Row data as JSON, with the column names the change was logged with.
SELECT tbl = 't' AND key = '[1]' AND old IS NULL AND new = '{"id":1,"v":"a\"\\","n":1.0,"b":{"$b":"AP8="}}'
FROM feed WHERE seq = 3;
SELECT old = '{"v":"b","n":0.1}' AND new = '{"v":"B","n":1.0e+300}' FROM feed WHERE seq = 6;
SELECT key = '[2]' AND old = '{"id":2}' AND new = '{"id":3}' FROM feed WHERE seq = 8;
SELECT new = '{"id":4,"label":{"$b":"/w=="},"n":{"$real":"Infinity"},"b":null}' FROM feed WHERE seq = 12;
SELECT old = '{"id":1,"label":"a\"\\","n":1.0,"b":{"$b":"AP8="}}' AND new IS NULL FROM feed WHERE seq = 14;
-- Other entries: their fields.
SELECT tbl = 't' AND new = '[1,"t","CREATE TABLE t(id INTEGER PRIMARY KEY, v TEXT, n REAL, b BLOB)"]'
FROM feed WHERE seq = 2;
SELECT tbl IS NULL AND new ->> '$[0]' = 'ALTER TABLE t RENAME COLUMN v TO label' FROM feed WHERE seq = 10;
SELECT count(*) = 8 FROM feed WHERE json_valid(coalesce(new, old));
-- Its JSON works with SQLite's.
SELECT new ->> '$.label."$b"' = '/w==' AND new ->> '$.n."$real"' = 'Infinity' FROM feed WHERE seq = 12;
-- The same values as ledger_entry_json: one renderer.
SELECT ledger_entry_json(entry) = '[1,1,[4],[4,{"$b":"/w=="},{"$real":"Infinity"},null]]'
FROM _ledger WHERE seq = 12;
SELECT json_extract(ledger_entry_json(entry), '$[4][0][1]') = 0.1
   AND instr(ledger_entry_json(entry), ',0.1]') > 0 FROM _ledger WHERE seq = 6;

-- History of one row: before and after its key changed.
SELECT group_concat(seq) = '5,6,8' FROM ledger_history('t', 2);
SELECT group_concat(seq) = '8' FROM ledger_history('t', 3);
SELECT group_concat(seq) = '3,14' FROM ledger_history('T', 1);
SELECT group_concat(seq) = '3,14' FROM ledger_history('t', '1'); -- text finds integer 1
SELECT txn = 4 FROM ledger_history('t', 2) WHERE seq = 6;
-- error: nope is not tracked
SELECT * FROM ledger_history('nope', 1);
-- error: since_seq must be an integer
SELECT * FROM ledger_changes('x');

-- Composite keys, given as a JSON array; renamed tables keep their history.
SELECT ledger_exec('CREATE TABLE w(a TEXT, b INT, v, PRIMARY KEY (b, a)) WITHOUT ROWID') = 1;
SELECT ledger_track('w') = 1;
INSERT INTO w VALUES ('x', 1, 'p');
UPDATE w SET v = 'q' WHERE a = 'x';
SELECT ledger_exec('ALTER TABLE w RENAME TO w2') = 1;
DELETE FROM w2;
SELECT count(*) = 3 FROM ledger_history('w2', '[1, "x"]');
-- error: w is not tracked
SELECT count(*) FROM ledger_history('w', '[1, "x"]');
SELECT key = '[1,"x"]' AND tbl = 'w2' FROM ledger_changes(0) WHERE op = 'insert' AND tbl = 'w2';
-- error: has a 2-column key; give it as a JSON array
SELECT * FROM ledger_history('w2', 1);

-- Untracked and tracked again: both stretches of history.
SELECT ledger_untrack('t') = 1;
UPDATE t SET label = 'unlogged' WHERE id = 3;
SELECT ledger_track('t') = 1;
UPDATE t SET label = 'logged' WHERE id = 3;
SELECT group_concat(op) = 'update,insert,update' FROM ledger_history('t', 3);
SELECT count(*) = 1 FROM ledger_changes(0) WHERE op = 'untrack' AND tbl = 't';
SELECT ledger_rewind(ledger_size() - 3, 'r') = 1;
SELECT new ->> '$[3]' = 'r' FROM ledger_changes(0) WHERE op = 'rewind';

-- A key given as text finds an integer key, and the other way (ISSUES Q3).
SELECT (SELECT count(*) FROM ledger_history('t', '3')) = (SELECT count(*) FROM ledger_history('t', 3));
SELECT count(*) > 0 FROM ledger_history('t', '3');
