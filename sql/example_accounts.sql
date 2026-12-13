-- Example of what ledger_track('accounts') would generate for one table.
-- The three triggers differ only in op, row_key, old and new.
--
-- Each trigger builds the entry in a subquery (e), then inserts it together
-- with its hash. WITH clauses are not allowed inside triggers, hence the
-- subquery. seq, ts and prev_hash are computed once and are part of the hash.

CREATE TABLE IF NOT EXISTS accounts (
    id      INTEGER PRIMARY KEY,
    owner   TEXT    NOT NULL,
    balance INTEGER NOT NULL
);

CREATE TRIGGER IF NOT EXISTS _ledger_accounts_ai
AFTER INSERT ON accounts
BEGIN
    INSERT INTO _ledger (seq, ts, tbl, op, row_key, old, new, prev_hash, hash)
    SELECT e.seq, e.ts, e.tbl, e.op, e.row_key, e.old, e.new, e.prev_hash,
           ledger_sha256(
               e.prev_hash
               || json_array(e.seq, e.ts, e.tbl, e.op, '' || e.row_key, '' || e.old, '' || e.new)
           )
    FROM (
        SELECT
            (SELECT COALESCE(MAX(seq), 0) + 1 FROM _ledger) AS seq,
            strftime('%Y-%m-%dT%H:%M:%fZ', 'now') AS ts,
            'accounts' AS tbl,
            'I' AS op,
            '' || json_array(NEW.id) AS row_key,
            NULL AS old,
            '' || json_object('id', NEW.id, 'owner', NEW.owner, 'balance', NEW.balance) AS new,
            COALESCE(
                (SELECT hash FROM _ledger ORDER BY seq DESC LIMIT 1),
                '0000000000000000000000000000000000000000000000000000000000000000'
            ) AS prev_hash
    ) AS e;
END;

CREATE TRIGGER IF NOT EXISTS _ledger_accounts_au
AFTER UPDATE ON accounts
BEGIN
    INSERT INTO _ledger (seq, ts, tbl, op, row_key, old, new, prev_hash, hash)
    SELECT e.seq, e.ts, e.tbl, e.op, e.row_key, e.old, e.new, e.prev_hash,
           ledger_sha256(
               e.prev_hash
               || json_array(e.seq, e.ts, e.tbl, e.op, '' || e.row_key, '' || e.old, '' || e.new)
           )
    FROM (
        SELECT
            (SELECT COALESCE(MAX(seq), 0) + 1 FROM _ledger) AS seq,
            strftime('%Y-%m-%dT%H:%M:%fZ', 'now') AS ts,
            'accounts' AS tbl,
            'U' AS op,
            '' || json_array(OLD.id) AS row_key,
            '' || json_object('id', OLD.id, 'owner', OLD.owner, 'balance', OLD.balance) AS old,
            '' || json_object('id', NEW.id, 'owner', NEW.owner, 'balance', NEW.balance) AS new,
            COALESCE(
                (SELECT hash FROM _ledger ORDER BY seq DESC LIMIT 1),
                '0000000000000000000000000000000000000000000000000000000000000000'
            ) AS prev_hash
    ) AS e;
END;

CREATE TRIGGER IF NOT EXISTS _ledger_accounts_ad
AFTER DELETE ON accounts
BEGIN
    INSERT INTO _ledger (seq, ts, tbl, op, row_key, old, new, prev_hash, hash)
    SELECT e.seq, e.ts, e.tbl, e.op, e.row_key, e.old, e.new, e.prev_hash,
           ledger_sha256(
               e.prev_hash
               || json_array(e.seq, e.ts, e.tbl, e.op, '' || e.row_key, '' || e.old, '' || e.new)
           )
    FROM (
        SELECT
            (SELECT COALESCE(MAX(seq), 0) + 1 FROM _ledger) AS seq,
            strftime('%Y-%m-%dT%H:%M:%fZ', 'now') AS ts,
            'accounts' AS tbl,
            'D' AS op,
            '' || json_array(OLD.id) AS row_key,
            '' || json_object('id', OLD.id, 'owner', OLD.owner, 'balance', OLD.balance) AS old,
            NULL AS new,
            COALESCE(
                (SELECT hash FROM _ledger ORDER BY seq DESC LIMIT 1),
                '0000000000000000000000000000000000000000000000000000000000000000'
            ) AS prev_hash
    ) AS e;
END;
