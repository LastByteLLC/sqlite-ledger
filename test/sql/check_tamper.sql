-- One tamper per check: each must be reported, and undoing it must make the ledger intact.
CREATE TEMP VIEW kinds AS SELECT DISTINCT value->>'check' AS kind FROM json_each(ledger_check());
CREATE TABLE t(id INTEGER PRIMARY KEY, v TEXT);
SELECT ledger_track('t') = 1;
INSERT INTO t VALUES (1, 'a'), (2, 'b'), (3, 'c');
UPDATE t SET v = 'B' WHERE id = 2;
DELETE FROM t WHERE id = 3;
SELECT ledger_check() = '[]';
SELECT ledger_test_raw('DROP TRIGGER _ledger_guard_insert; DROP TRIGGER _ledger_guard_update;
  DROP TRIGGER _ledger_guard_delete; DROP TRIGGER _ledger_mmr_guard_insert;
  DROP TRIGGER _ledger_mmr_guard_update; DROP TRIGGER _ledger_mmr_guard_delete') = 1;

-- Tree: a stored node changed.
CREATE TEMP TABLE keep AS SELECT idx, hash FROM _ledger_mmr ORDER BY idx LIMIT 1;
UPDATE _ledger_mmr SET hash = zeroblob(32) WHERE idx = (SELECT idx FROM keep);
SELECT group_concat(kind) = 'tree' FROM kinds;
UPDATE _ledger_mmr SET hash = (SELECT hash FROM keep) WHERE idx = (SELECT idx FROM keep);
SELECT ledger_check() = '[]';

-- Tree: a node missing.
DELETE FROM _ledger_mmr WHERE idx = (SELECT idx FROM keep);
SELECT EXISTS (SELECT 1 FROM json_each(ledger_check()) WHERE value->>'detail' LIKE '%nodes; % entries need %');
INSERT INTO _ledger_mmr SELECT * FROM keep;

-- Entry: a row change rewritten (its parent node no longer matches; the table neither).
CREATE TEMP TABLE e AS SELECT seq, entry FROM _ledger WHERE hex(entry) = '840101810182016161';
UPDATE _ledger SET entry = x'840101810182016178' WHERE seq = (SELECT seq FROM e);
SELECT group_concat(kind) = 'table,tree' FROM (SELECT kind FROM kinds ORDER BY kind);
-- ... and not canonical.
UPDATE _ledger SET entry = x'84010181018201780161' WHERE seq = (SELECT seq FROM e);
SELECT EXISTS (SELECT 1 FROM json_each(ledger_check()) WHERE value->>'check' = 'entry' AND value->>'seq' = (SELECT seq FROM e));
UPDATE _ledger SET entry = (SELECT entry FROM e) WHERE seq = (SELECT seq FROM e);
SELECT ledger_check() = '[]';

-- Tree: an entry missing.
DELETE FROM _ledger WHERE seq = (SELECT seq FROM e);
SELECT EXISTS (SELECT 1 FROM json_each(ledger_check()) WHERE value->>'check' = 'tree' AND value->>'detail' LIKE 'entries % are missing');
INSERT INTO _ledger SELECT * FROM e;
SELECT ledger_check() = '[]';

-- Config: _ledger_meta no longer matches INIT.
SELECT ledger_test_raw('UPDATE _ledger_meta SET value = 1 WHERE key = ''row_index''') = 1;
SELECT group_concat(kind) = 'config' FROM kinds;
SELECT ledger_test_raw('UPDATE _ledger_meta SET value = 0 WHERE key = ''row_index''') = 1;
SELECT ledger_check() = '[]';

-- Schema: the tracked-table registry, a missing trigger, an unlogged change.
SELECT ledger_test_raw('UPDATE _ledger_tables SET name = ''u'' WHERE tbl = 1') = 1;
SELECT EXISTS (SELECT 1 FROM json_each(ledger_check()) WHERE value->>'detail' = '_ledger_tables row 1 doesn''t match the log');
SELECT ledger_test_raw('UPDATE _ledger_tables SET name = ''t'' WHERE tbl = 1') = 1;
SELECT ledger_test_raw('DROP TRIGGER _ledger_1_update') = 1;
SELECT group_concat(kind) = 'schema' FROM kinds;
SELECT ledger_test_raw('CREATE INDEX quiet ON t(v)') = 1;
SELECT EXISTS (SELECT 1 FROM json_each(ledger_check()) WHERE value->>'detail' = 'index quiet changed without ledger_exec()');

-- Table: a change that wasn't logged (the trigger was missing).
UPDATE t SET v = 'sneaky' WHERE id = 1;
SELECT ledger_exec('') = 1; -- logs the index, remakes the trigger
SELECT group_concat(kind) = 'table' FROM kinds;
SELECT EXISTS (SELECT 1 FROM json_each(ledger_check()) WHERE value->>'detail' = 't, key (1): the row differs from the log');
UPDATE t SET v = 'a' WHERE id = 1; -- logged: old 'sneaky' doesn't match the log's 'a'
SELECT EXISTS (SELECT 1 FROM json_each(ledger_check()) WHERE value->>'detail' = 'the UPDATE''s old values don''t match the row');

-- A REWIND whose peaks_before isn't the accumulator at its size.
SELECT ledger_test_append(x'8507000140F6') = 1;
SELECT EXISTS (SELECT 1 FROM json_each(ledger_check()) WHERE value->>'detail' = 'the REWIND''s peaks_before isn''t the accumulator at size 1');
SELECT ledger_test_append(x'8407000140') = 1;
SELECT EXISTS (SELECT 1 FROM json_each(ledger_check()) WHERE value->>'detail' = 'malformed REWIND entry');
