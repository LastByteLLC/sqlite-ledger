CREATE TABLE t(id INTEGER PRIMARY KEY, label TEXT);
SELECT ledger_track('t');
INSERT INTO t VALUES(1,'before');
SELECT ledger_check()='[]';

-- A replacement with the expected name is still detected.
SELECT ledger_test_raw('DROP TRIGGER _ledger_1_update;
  CREATE TRIGGER _ledger_1_update AFTER UPDATE ON t BEGIN SELECT 1; END;') = 1;
SELECT EXISTS(SELECT 1 FROM json_each(ledger_check())
              WHERE value->>'check'='schema' AND value->>'detail' LIKE '%tracking triggers%');
-- error: changed without ledger_exec
INSERT INTO t VALUES(2,'blocked');
SELECT ledger_exec('');
SELECT ledger_check()='[]';
UPDATE t SET label='after';
SELECT json_extract(ledger_entry_json(entry),'$[0]')=2 FROM _ledger WHERE seq=ledger_size()-1;
SELECT ledger_check()='[]';

-- REPLACE still fires the delete trigger after an attempt to disable it.
-- error: not authorized
PRAGMA recursive_triggers=OFF;
-- error: not authorized
SELECT ledger_exec('PRAGMA recursive_triggers=OFF');
REPLACE INTO t VALUES(1,'replacement');
SELECT ledger_check()='[]';

-- NULL in a legacy SQLite primary key cannot identify a row for replay.
SELECT ledger_exec('CREATE TABLE nullable(id TEXT PRIMARY KEY, label TEXT)');
SELECT ledger_track('nullable');
-- error: primary keys cannot contain NULL
INSERT INTO nullable VALUES(NULL,'blocked');
SELECT count(*)=0 FROM nullable;
SELECT ledger_check()='[]';

-- Comparing both caches to the live state is insufficient if the cache and schema agree
-- on an unlogged definition. The last recorded definition is the independent check.
SELECT ledger_exec('CREATE INDEX t_label ON t(label)');
SELECT ledger_test_raw('DROP INDEX t_label;
  CREATE INDEX t_label ON t(id);
  UPDATE _ledger_schema SET sql = (SELECT sql FROM sqlite_schema WHERE name=''t_label'')
    WHERE name=''t_label''')=1;
SELECT EXISTS(SELECT 1 FROM json_each(ledger_check())
              WHERE value->>'detail'='index t_label differs from the last logged definition');
SELECT ledger_test_raw('UPDATE _ledger_meta SET value=2 WHERE key=''format_version''')=1;
SELECT EXISTS(SELECT 1 FROM json_each(ledger_check()) WHERE value->>'check'='config');
