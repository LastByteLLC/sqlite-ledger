-- sqlite-ledger schema draft (option C+: one chained change log per database).
--
-- Fixed part: created once per database, independent of the app's tables.
-- Requires the extension function ledger_sha256(text) -> lowercase hex text.
--
-- Hashes are stored as hex TEXT, not BLOB, so that `prev_hash || payload`
-- is plain text concatenation with no blob/text conversion rules involved.

CREATE TABLE IF NOT EXISTS _ledger (
    seq       INTEGER PRIMARY KEY,           -- 1, 2, 3, ... with no gaps
    ts        TEXT    NOT NULL,              -- UTC, ISO 8601, millisecond precision
    tbl       TEXT    NOT NULL,              -- tracked table name
    op        TEXT    NOT NULL CHECK (op IN ('I', 'U', 'D')),
    row_key   TEXT    NOT NULL,              -- JSON array of the primary key value(s) before the change
    old       TEXT,                          -- JSON object of the row before; NULL for 'I'
    new       TEXT,                          -- JSON object of the row after;  NULL for 'D'
    prev_hash TEXT    NOT NULL,              -- hash of entry seq-1; 64 zeros for seq 1
    hash      TEXT    NOT NULL,              -- SHA-256(prev_hash || canonical(entry))
    CHECK (length(prev_hash) = 64 AND length(hash) = 64)
) STRICT;

-- Append-only: block edits made through SQL. This does not stop someone who
-- drops these triggers or edits the file; the hash chain is what detects that.
CREATE TRIGGER IF NOT EXISTS _ledger_no_update
BEFORE UPDATE ON _ledger
BEGIN
    SELECT RAISE(ABORT, '_ledger is append-only');
END;

CREATE TRIGGER IF NOT EXISTS _ledger_no_delete
BEFORE DELETE ON _ledger
BEGIN
    SELECT RAISE(ABORT, '_ledger is append-only');
END;

-- Canonical form of an entry: json_array(seq, ts, tbl, op, row_key, old, new),
-- with row_key/old/new passed as plain strings ('' || x strips SQLite's JSON
-- subtype, so they are never embedded as nested JSON). Verification hashes the
-- stored text again; it never re-serializes rows, so it cannot drift between
-- SQLite versions.

-- Entries that fail verification: wrong hash, wrong link to the previous
-- entry, or a gap in seq. ledger_verify() is: SELECT MIN(seq) FROM _ledger_bad.
CREATE VIEW IF NOT EXISTS _ledger_bad AS
SELECT seq
FROM (
    SELECT
        seq,
        hash,
        prev_hash,
        ROW_NUMBER() OVER (ORDER BY seq) AS expect_seq,
        LAG(hash, 1, '0000000000000000000000000000000000000000000000000000000000000000')
            OVER (ORDER BY seq) AS expect_prev,
        ledger_sha256(
            prev_hash || json_array(seq, ts, tbl, op, '' || row_key, '' || old, '' || new)
        ) AS expect_hash
    FROM _ledger
)
WHERE seq <> expect_seq
   OR prev_hash <> expect_prev
   OR hash <> expect_hash;

-- Chain head. Store this outside the database to detect a full rewrite or a
-- truncated tail. ledger_head() is this query.
CREATE VIEW IF NOT EXISTS _ledger_head AS
SELECT seq, hash FROM _ledger ORDER BY seq DESC LIMIT 1;
