-- Storage: ledger_init, guard triggers, TXN headers, ledger_size, ledger_peaks.
-- Needs the test build (ledger_test_append).

-- error: not initialized
SELECT ledger_size();

-- Configuration is validated before anything is created.
-- error: must be a JSON object
SELECT ledger_init('[]');
-- error: must be a JSON object
SELECT ledger_init('not json');
-- error: unknown, repeated or non-boolean option "erasble"
SELECT ledger_init('{"erasble": true}');
-- error: non-boolean option "erasable"
SELECT ledger_init('{"erasable": 1}');
-- error: repeated
SELECT ledger_init('{"erasable": true, "erasable": false}');
SELECT count(*) = 0 FROM sqlite_schema;

-- Defaults: not erasable, no row index. INIT lists every option, sorted.
SELECT ledger_init() = 1;
SELECT ledger_size() = 1;
SELECT hex(entry) = '8300018282686572617361626C65F48269726F775F696E646578F4' FROM _ledger WHERE seq = 0;
SELECT count(*) = 0 FROM sqlite_schema WHERE name IN ('_ledger_vault', '_ledger_rowidx');
SELECT group_concat(key || '=' || value, ',') = 'erasable=0,format_version=1,row_index=0' FROM _ledger_meta WHERE key <> 'schema_version';
-- error: already initialized
SELECT ledger_init('{"erasable": true}');

-- Only the extension writes the ledger, and _ledger / _ledger_mmr never change.
-- error: _ledger is written only by sqlite-ledger
INSERT INTO _ledger VALUES (1, x'00');
-- error: _ledger is append-only
UPDATE _ledger SET entry = x'00';
-- error: _ledger is append-only
DELETE FROM _ledger;
-- error: _ledger_mmr is written only by sqlite-ledger
INSERT INTO _ledger_mmr VALUES (9, x'00');
-- error: _ledger_meta is written only by sqlite-ledger
UPDATE _ledger_meta SET value = 1 WHERE key = 'erasable';
-- error: _ledger_meta is written only by sqlite-ledger
DELETE FROM _ledger_meta;

-- Each transaction starts with one TXN header [8, ts].
SELECT ledger_test_append(x'8101');
SELECT ledger_size() = 3;
BEGIN;
SELECT ledger_test_append(x'8102');
SELECT ledger_test_append(x'8103');
COMMIT;
SELECT ledger_size() = 6;

-- A rolled-back transaction leaves nothing.
BEGIN;
SELECT ledger_test_append(x'8104');
ROLLBACK;
SELECT ledger_size() = 6;

-- ROLLBACK TO can remove the header; the next append writes a new one.
BEGIN;
SAVEPOINT a;
SELECT ledger_test_append(x'8105');
ROLLBACK TO a;
SELECT ledger_test_append(x'8106');
SELECT ledger_test_append(x'8107');
COMMIT;
SELECT ledger_size() = 9;
SELECT group_concat(seq) = '1,3,6' FROM _ledger WHERE substr(entry, 1, 2) = x'8208';
SELECT group_concat(hex(entry)) = '8101,8102,8103,8106,8107' FROM _ledger WHERE substr(entry, 1, 1) = x'81';

-- Accumulators: 9 leaves = peaks of heights 3 and 0; 7 leaves = 3 peaks.
SELECT length(ledger_peaks()) = 64;
SELECT ledger_peaks() = ledger_peaks(9);
SELECT length(ledger_peaks(7)) = 96;
SELECT length(ledger_peaks(0)) = 0;
-- error: size must be an integer from 0 to 9
SELECT ledger_peaks(10);
-- error: size must be an integer from 0 to 9
SELECT ledger_peaks('3');
-- Interior nodes only: 9 leaves make 16 nodes, 7 of them interior.
SELECT count(*) = 7 AND min(idx) = 2 AND max(idx) = 14 FROM _ledger_mmr;
