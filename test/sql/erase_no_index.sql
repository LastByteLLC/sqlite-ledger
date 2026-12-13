CREATE TABLE t(a TEXT,b INTEGER,value TEXT,PRIMARY KEY(b,a)) WITHOUT ROWID;
SELECT ledger_init('{"erasable":true,"row_index":false}');
SELECT ledger_track('t');
INSERT INTO t VALUES('x',2,'before');
UPDATE t SET a='z',value='after';
-- Canonical CBOR [2,"z"] matches the composite key in PRIMARY KEY order.
SELECT ledger_erase('t',x'8202617a','erase after move')=1;
SELECT ledger_check()='[]';
SELECT count(*)=1 FROM ledger_history('t','[2,"z"]') WHERE new='{"$erased":true}';
SELECT ledger_erase('t',x'82026178',NULL)=1;
SELECT ledger_check()='[]';
SELECT count(*)=0 FROM _ledger_vault;
-- error: composite key requires a canonical CBOR array
SELECT ledger_erase('t','z',NULL);
SELECT value='after' FROM t;
