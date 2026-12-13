-- row_index can be turned off explicitly.
SELECT ledger_init('{"row_index": false, "erasable": true}') = 1;
SELECT count(*) = 0 FROM sqlite_schema WHERE name = '_ledger_rowidx';
SELECT count(*) = 1 FROM sqlite_schema WHERE name = '_ledger_vault';
