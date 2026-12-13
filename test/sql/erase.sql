-- Indexed erasure. A committed primary-key move is findable by either key.
CREATE TABLE t(id INTEGER PRIMARY KEY, v TEXT);
SELECT ledger_init('{"erasable":true}');
SELECT ledger_track('t');
INSERT INTO t VALUES (1,'original'),(9,'untouched');
CREATE TEMP TABLE mark AS SELECT ledger_size()-1 AS target,0 AS before_erase,0 AS size,zeroblob(0) AS peaks;
UPDATE t SET id=2,v='moved' WHERE id=1;
UPDATE mark SET before_erase=ledger_size()-1,size=ledger_size(),peaks=ledger_peaks();
SELECT ledger_erase('t',2,'retention request')=1;
SELECT ledger_peaks(size)=peaks FROM mark;
SELECT ledger_verify_consistency(size,ledger_size(),ledger_consistency(size),peaks,ledger_peaks()) FROM mark;
SELECT count(*)=2 FROM _ledger_vault;
SELECT v='moved' FROM t WHERE id=2;
SELECT ledger_check()='[]';
SELECT ledger_erase(1,2,NULL)=0;
SELECT ledger_check()='[]';

-- A newer inverse is rolled back when an earlier inverse reaches erased data.
UPDATE t SET v='newer' WHERE id=9;
UPDATE mark SET size=ledger_size();
-- error: its row data was erased
SELECT ledger_rewind((SELECT target FROM mark),'cross erased move');
SELECT ledger_size()=size FROM mark;
SELECT v='newer' FROM t WHERE id=9;
SELECT ledger_check()='[]';
SELECT ledger_rewind((SELECT before_erase FROM mark),'cross marker only')=1;
SELECT v='untouched' FROM t WHERE id=9;
SELECT ledger_check()='[]';

-- Erasure keeps key existence auditable after a later non-erased move or delete.
UPDATE t SET id=3 WHERE id=2;
SELECT ledger_check()='[]';
SELECT ledger_exec('ALTER TABLE t ADD COLUMN note DEFAULT 7');
SELECT ledger_check()='[]';
DELETE FROM t WHERE id=3;
SELECT ledger_check()='[]';
SELECT ledger_untrack('t');
SELECT ledger_erase(1,1,'erase archived generation')=1;
SELECT ledger_check()='[]';
-- error: checkpoints are disabled for erasable ledgers
SELECT ledger_checkpoint('/unused/snapshot.sqlite');
