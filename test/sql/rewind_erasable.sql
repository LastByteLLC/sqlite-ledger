-- ledger_rewind() in an erasable ledger: row data comes from the vault.
CREATE TABLE t(id INTEGER PRIMARY KEY, v TEXT);
SELECT ledger_init('{"erasable": true}') = 1;
SELECT ledger_track('t') = 1;
INSERT INTO t VALUES (1, 'a'), (2, 'b');
CREATE TEMP TABLE mark AS SELECT ledger_size() - 1 AS seq;
UPDATE t SET v = 'B' WHERE id = 2;
DELETE FROM t WHERE id = 1;
INSERT INTO t VALUES (3, 'c');
SELECT ledger_rewind((SELECT seq FROM mark), 'undo') = 3;
SELECT group_concat(id || v, ',') = '1a,2b' FROM (SELECT * FROM t ORDER BY id);
-- The undo's 3 changes have vault rows of their own, like the 3 they undo.
SELECT count(*) = 6 FROM _ledger_vault WHERE seq > (SELECT seq FROM mark);
SELECT ledger_check() = '[]';

-- A change whose row data is gone (as ledger_erase will do) can't be undone.
UPDATE t SET v = 'x' WHERE id = 1;
SELECT ledger_test_raw('DELETE FROM _ledger_vault WHERE seq = (SELECT max(seq) FROM _ledger)') = 1;
-- error: its row data was erased or is damaged
SELECT ledger_rewind((SELECT seq FROM mark), 'x');
SELECT v = 'x' FROM t WHERE id = 1;
