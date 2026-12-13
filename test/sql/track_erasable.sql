-- Erasable ledgers: the entry holds a salted hash; the values go to the vault.
CREATE TABLE t(id INTEGER PRIMARY KEY, v TEXT);
SELECT ledger_init('{"erasable": true}') = 1;
SELECT ledger_track('t') = 1;
INSERT INTO t VALUES (1, 'a');
INSERT INTO t VALUES (2, 'a');

-- [1, 1, [1], h'<32 bytes>']
SELECT substr(entry, 1, 6) = x'840101810158' AND length(entry) = 39
FROM _ledger WHERE seq = (SELECT max(seq) - 2 FROM _ledger);
SELECT hex(payload) = '82016161' AND length(salt) = 16 FROM _ledger_vault
WHERE seq = (SELECT max(seq) - 2 FROM _ledger);
-- Same values, different salt, different hash.
SELECT count(DISTINCT substr(entry, 8)) = 2 FROM _ledger WHERE seq IN (SELECT seq FROM _ledger_vault);
-- The row index finds each key's changes.
SELECT count(*) = 2 FROM _ledger_rowidx WHERE tbl = 1;
UPDATE t SET id = 3 WHERE id = 2;
SELECT count(*) = 2 FROM _ledger_rowidx WHERE tbl = 1 AND seq = (SELECT max(seq) FROM _ledger);
SELECT ledger_check() = '[]';
-- error: _ledger_vault is written only by sqlite-ledger
DELETE FROM _ledger_vault;
