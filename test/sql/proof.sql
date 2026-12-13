-- Proofs: ledger_prove, ledger_consistency and the verifiers. Needs the test build.

-- error: not initialized
SELECT ledger_prove(0);
SELECT ledger_init() = 1;

-- 40 entries: INIT, then 3 transactions of 1, 20 and 15 entries, each after a TXN header.
SELECT ledger_test_append(x'8101');
BEGIN;
WITH RECURSIVE n(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM n WHERE i < 20)
SELECT ledger_test_append(x'8119' || randomblob(2)) FROM n;
COMMIT;
BEGIN;
WITH RECURSIVE n(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM n WHERE i < 15)
SELECT ledger_test_append(x'8119' || randomblob(2)) FROM n;
COMMIT;
SELECT ledger_size() = 40;

CREATE TEMP TABLE sizes AS
WITH RECURSIVE n(i) AS (SELECT 0 UNION ALL SELECT i + 1 FROM n WHERE i < 40) SELECT i AS n FROM n;

-- Every entry proves into every tree that contains it.
SELECT count(*) = 0 FROM _ledger, sizes
WHERE seq < n AND NOT ledger_verify_inclusion(entry, seq, n, ledger_prove(seq, n), ledger_peaks(n));
SELECT ledger_prove(5) = ledger_prove(5, 40);

-- Changed entry, wrong position, other tree, damaged or truncated proof: all fail.
SELECT ledger_verify_inclusion(entry || x'00', seq, 40, ledger_prove(seq), ledger_peaks()) = 0 FROM _ledger WHERE seq = 7;
SELECT ledger_verify_inclusion(entry, seq + 1, 40, ledger_prove(seq), ledger_peaks()) = 0 FROM _ledger WHERE seq = 7;
SELECT ledger_verify_inclusion(entry, seq, 39, ledger_prove(seq, 39), ledger_peaks()) = 0 FROM _ledger WHERE seq = 7;
SELECT ledger_verify_inclusion(entry, seq, 40, x'ff' || substr(ledger_prove(seq), 2), ledger_peaks()) = 0 FROM _ledger WHERE seq = 7;
SELECT ledger_verify_inclusion(entry, seq, 40, substr(ledger_prove(seq), 33), ledger_peaks()) = 0 FROM _ledger WHERE seq = 7;
SELECT ledger_verify_inclusion(entry, seq, 40, substr(ledger_prove(seq), 2), ledger_peaks()) = 0 FROM _ledger WHERE seq = 7;
SELECT ledger_verify_inclusion('text', 0, 40, ledger_prove(0), ledger_peaks()) = 0;
SELECT ledger_verify_inclusion(NULL, 0, 40, ledger_prove(0), ledger_peaks()) IS NULL;

-- Every tree is consistent with every later one.
SELECT count(*) = 0 FROM sizes a, sizes b
WHERE a.n <= b.n AND NOT ledger_verify_consistency(a.n, b.n, ledger_consistency(a.n, b.n), ledger_peaks(a.n), ledger_peaks(b.n));
SELECT ledger_consistency(3) = ledger_consistency(3, 40);
SELECT length(ledger_consistency(40)) = 0;

-- Changed old peaks, changed proof, wrong sizes: all fail.
SELECT ledger_verify_consistency(21, 40, ledger_consistency(21), ledger_peaks(20), ledger_peaks()) = 0;
SELECT ledger_verify_consistency(21, 40, x'00' || substr(ledger_consistency(21), 2), ledger_peaks(21), ledger_peaks()) = 0;
SELECT ledger_verify_consistency(21, 40, substr(ledger_consistency(21), 33), ledger_peaks(21), ledger_peaks()) = 0;
SELECT ledger_verify_consistency(21, 40, ledger_consistency(21), ledger_peaks(21), ledger_peaks(39)) = 0;
SELECT ledger_verify_consistency(40, 21, ledger_consistency(21), ledger_peaks(21), ledger_peaks()) = 0;
SELECT ledger_verify_consistency(21, 40, NULL, ledger_peaks(21), ledger_peaks()) IS NULL;

-- Arguments out of range are errors when proving.
-- error: seq must be an integer from 0 to 39
SELECT ledger_prove(40);
-- error: seq must be an integer from 0 to 9
SELECT ledger_prove(10, 10);
-- error: size must be an integer from 1 to 40
SELECT ledger_prove(0, 41);
-- error: old size must be an integer from 0 to 10
SELECT ledger_consistency(11, 10);
-- error: new size must be an integer from 0 to 40
SELECT ledger_consistency(1, 41);
