SELECT ledger_init('{"erasable": true}') = 1;
SELECT ledger_exec('CREATE TABLE t(id INTEGER PRIMARY KEY, v)') = 1;
SELECT ledger_track('t') = 1;
INSERT INTO t VALUES (1, 'a'), (2, 'b');
UPDATE t SET v = 'B' WHERE id = 2;
DELETE FROM t WHERE id = 1;
SELECT ledger_check() = '[]';

-- A vault row that no longer hashes to its entry.
CREATE TEMP TABLE keep AS SELECT seq, payload FROM _ledger_vault ORDER BY seq LIMIT 1;
SELECT ledger_test_raw('UPDATE _ledger_vault SET payload = x''82016178'' WHERE seq = ' || (SELECT seq FROM keep)) = 1;
SELECT EXISTS (SELECT 1 FROM json_each(ledger_check())
  WHERE value->>'check' = 'vault' AND value->>'seq' = (SELECT seq FROM keep));
-- A missing vault row.
SELECT ledger_test_raw('DELETE FROM _ledger_vault WHERE seq = ' || (SELECT seq FROM keep)) = 1;
SELECT EXISTS (SELECT 1 FROM json_each(ledger_check())
  WHERE value->>'detail' = 'the vault has no row for this change');
-- A vault row for no change.
SELECT ledger_test_raw('INSERT INTO _ledger_vault VALUES (999, zeroblob(16), x''80'')') = 1;
SELECT EXISTS (SELECT 1 FROM json_each(ledger_check()) WHERE value->>'detail' = 'a vault row for no change' AND value->>'seq' = 999);
