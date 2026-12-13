-- An erasable ledger gets the vault and, by default, the row index.
SELECT ledger_init('{"erasable": true}') = 1;
SELECT count(*) = 2 FROM sqlite_schema WHERE type = 'table' AND name IN ('_ledger_vault', '_ledger_rowidx');
SELECT hex(entry) = '8300018282686572617361626C65F58269726F775F696E646578F5' FROM _ledger WHERE seq = 0;
-- error: _ledger_vault is written only by sqlite-ledger
INSERT INTO _ledger_vault VALUES (1, x'00', x'00');
-- error: _ledger_rowidx is written only by sqlite-ledger
INSERT INTO _ledger_rowidx VALUES (1, x'00', 1);
