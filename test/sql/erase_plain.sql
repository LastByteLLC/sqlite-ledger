CREATE TABLE t(id INTEGER PRIMARY KEY);
SELECT ledger_track('t');
INSERT INTO t VALUES(1);
-- error: ledger is not erasable
SELECT ledger_erase('t',1,NULL);
SELECT id=1 FROM t;
SELECT ledger_check()='[]';

-- Rewind must not run a TEMP trigger on a tracked table.
CREATE TEMP TABLE mark AS SELECT ledger_size()-1 AS target, 0 AS n;
CREATE TEMP TABLE effects(value INTEGER);
CREATE TEMP TRIGGER local_update AFTER UPDATE ON main.t
BEGIN
  INSERT INTO effects VALUES(new.id);
END;
UPDATE t SET id=2;
UPDATE mark SET n=ledger_size();
-- error: can't rewind t: its trigger local_update would run on the undo writes
SELECT ledger_rewind((SELECT target FROM mark),NULL);
SELECT ledger_size()=n FROM mark;
SELECT id=2 FROM t;
SELECT count(*)=1 FROM effects;
DROP TRIGGER local_update;
SELECT ledger_rewind((SELECT target FROM mark),NULL)=1;
SELECT id=1 FROM t;
SELECT ledger_check()='[]';
