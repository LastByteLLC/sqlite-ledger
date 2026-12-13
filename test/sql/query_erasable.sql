-- ledger_changes() and ledger_history() in an erasable ledger with the row index.
CREATE TABLE t(id INTEGER PRIMARY KEY, v TEXT);
SELECT ledger_init('{"erasable": true}') = 1;
SELECT ledger_track('t') = 1;
INSERT INTO t VALUES (1, 'a');
BEGIN;
UPDATE t SET v = 'b' WHERE id = 1;
UPDATE t SET id = 2 WHERE id = 1;
COMMIT;
DELETE FROM t WHERE id = 2;
-- The values come from the vault.
SELECT group_concat(op || ' ' || coalesce(old, '-') || ' ' || coalesce(new, '-'), ' | ') =
  'insert - {"id":1,"v":"a"} | update {"v":"a"} {"v":"b"} | update {"id":1} {"id":2} | delete {"id":2,"v":"b"} -'
FROM ledger_changes(0) WHERE op <> 'track';
-- The row index finds the history, under both keys; txn and ts come from the TXN before it.
SELECT group_concat(seq) = '4,6,7' FROM ledger_history('t', 1);
SELECT group_concat(seq) = '7,9' FROM ledger_history('t', 2);
SELECT group_concat(txn) = '5,8' AND count(ts) = 2 FROM ledger_history('t', 2);
-- An ERASE receipt, not just a missing payload, explains the erased marker.
SELECT ledger_erase('t',2,'erase destination history')=2;
SELECT key = '[1]' AND old = '{"$erased":true}' AND new = '{"$erased":true}'
FROM ledger_history('t', 1) WHERE seq = 7;
SELECT key = '[1]' AND old = '{"$erased":true}' AND new = '{"$erased":true}'
FROM ledger_history('t', 2) WHERE seq = 7;
SELECT op='erase' FROM ledger_changes(9);
SELECT ledger_check()='[]';

-- An uncovered missing or corrupt vault payload is damage, not erasure.
SELECT ledger_test_raw('DELETE FROM _ledger_vault WHERE seq = 6') = 1;
-- error: entry 6 is damaged
SELECT count(*) FROM ledger_changes(0);
SELECT ledger_test_raw('UPDATE _ledger_vault SET salt = zeroblob(16) WHERE seq = 4') = 1;
-- error: entry 4 is damaged
SELECT count(*) FROM ledger_changes(0);
