-- The public decoder accepts the bytes emitted by capture and schema logging.
CREATE TABLE e(id INTEGER PRIMARY KEY, name TEXT, payload BLOB, number REAL);
SELECT ledger_track('e');
INSERT INTO e VALUES(1, 'a' || char(0) || '"', x'ff', 1.5);
SELECT ledger_entry_json(entry) = '[1,1,[1],[1,"a\u0000\"",{"$b":"/w=="},1.5]]'
FROM _ledger WHERE seq=ledger_size()-1;
UPDATE e SET name=CAST(x'ff' AS TEXT), payload=x'';
SELECT json_extract(ledger_entry_json(entry),'$[4][1][0].$b')='/w=='
   AND json_extract(ledger_entry_json(entry),'$[4][1][1].$b')=''
FROM _ledger WHERE seq=ledger_size()-1;
SELECT ledger_exec('ALTER TABLE e ADD COLUMN note TEXT DEFAULT ''next''');
SELECT json_extract(ledger_entry_json(entry),'$[0]')=4
   AND json_extract(ledger_entry_json(entry),'$[2][0][1]')='e'
FROM _ledger WHERE seq=ledger_size()-1;
SELECT count(*)=ledger_size() FROM _ledger WHERE json_valid(ledger_entry_json(entry));
SELECT ledger_check()='[]';

-- Null is passed through. Reject non-canonical bytes and malformed entry shapes.
SELECT ledger_entry_json(NULL) IS NULL;
-- error: expected a CBOR entry BLOB
SELECT ledger_entry_json('not a blob');
-- error: invalid or noncanonical entry
SELECT ledger_entry_json(x'82180801');
-- error: invalid or noncanonical entry
SELECT ledger_entry_json(x'85020181010182808101');
-- error: invalid or noncanonical entry
SELECT ledger_entry_json(x'820001');

-- A raw erasable commitment has a distinct representation from a row BLOB.
SELECT ledger_entry_json(x'840101810158200000000000000000000000000000000000000000000000000000000000000000')
       = '[1,1,[1],{"$commit":"AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA="}]';
