// Ledger backend used by the demo page.
//
// STAND-IN: this file implements the ledger in JavaScript on top of stock
// SQLite (sql.js, SQLite compiled to WebAssembly). The page only talks to the
// object returned by createBackend(), so swapping in the real extension means
// replacing this file and nothing else. Each method notes the SQL call it
// stands in for (names follow the README's planned API; root/proof are the
// Merkle additions and are proposals).
//
//   track(tbl)      SELECT ledger_track('tbl')
//   verify(aud)     SELECT ledger_verify()          + checks against roots held outside
//   root()          SELECT ledger_root()            (ledger_head() in the README)
//   proof(seq)      SELECT ledger_proof(seq)
//
// The triggers and the _ledger table are plain SQL and would be identical with
// the C extension. Only ledger_leaf_hash() and the tree code would move to C.

import { leafHash, merkleRoot, inclusionProof, buildTree } from './merkle.js';

const TS = `strftime('%Y-%m-%dT%H:%M:%fZ', 'now')`;

const TABLE = `
CREATE TABLE IF NOT EXISTS _ledger (
    seq     INTEGER PRIMARY KEY,
    ts      TEXT NOT NULL,
    tbl     TEXT NOT NULL,
    op      TEXT NOT NULL CHECK (op IN ('I', 'U', 'D')),
    row_key TEXT NOT NULL,
    old     TEXT,
    new     TEXT,
    hash    TEXT NOT NULL CHECK (length(hash) = 64)
);`;

const GUARD_UPDATE = `
CREATE TRIGGER IF NOT EXISTS _ledger_no_update BEFORE UPDATE ON _ledger
BEGIN SELECT RAISE(ABORT, '_ledger is append-only'); END;`;

const GUARD_DELETE = `
CREATE TRIGGER IF NOT EXISTS _ledger_no_delete BEFORE DELETE ON _ledger
BEGIN SELECT RAISE(ABORT, '_ledger is append-only'); END;`;

// Canonical form of an entry. '' || x strips SQLite's JSON subtype so the
// three JSON columns are always embedded as plain strings.
const canon = (p = '') =>
  `ledger_leaf_hash(json_array(${p}seq, ${p}ts, ${p}tbl, ${p}op, '' || ${p}row_key, '' || ${p}old, '' || ${p}new))`;

const qid = (id) => '"' + String(id).replace(/"/g, '""') + '"';
const qstr = (s) => "'" + String(s).replace(/'/g, "''") + "'";

export async function createBackend(initSqlJs, wasmDir = 'vendor/') {
  const SQL = await initSqlJs({ locateFile: (f) => wasmDir + f });
  let db = null;

  const all = (sql, params) => {
    const res = db.exec(sql, params);
    if (!res.length) return [];
    const { columns, values } = res[0];
    return values.map((v) => Object.fromEntries(columns.map((c, i) => [c, v[i]])));
  };

  function open() {
    if (db) db.close();
    db = new SQL.Database();
    db.create_function('ledger_leaf_hash', (text) => (text == null ? null : leafHash(String(text))));
    // Without this, INSERT OR REPLACE removes the old row without firing the delete trigger.
    db.run('PRAGMA recursive_triggers = ON');
    db.run(TABLE + GUARD_UPDATE + GUARD_DELETE);
  }

  function tables() {
    return all(
      `SELECT name FROM sqlite_master
       WHERE type = 'table' AND substr(name, 1, 7) <> 'sqlite_' AND name <> '_ledger'
       ORDER BY rowid`,
    ).map((r) => r.name);
  }

  function columns(tbl) {
    return all(`PRAGMA table_info(${qid(tbl)})`);
  }

  function isTracked(tbl) {
    return all(`SELECT 1 AS x FROM sqlite_master WHERE type = 'trigger' AND name = ?`, [`_ledger_${tbl}_ai`])
      .length > 0;
  }

  function track(tbl) {
    const cols = columns(tbl);
    if (!cols.length) throw new Error(`no such table: ${tbl}`);
    const pk = cols.filter((c) => c.pk > 0).sort((a, b) => a.pk - b.pk);
    const val = (ref, c) =>
      `CASE typeof(${ref}.${qid(c.name)}) WHEN 'blob' THEN hex(${ref}.${qid(c.name)}) ELSE ${ref}.${qid(c.name)} END`;
    const obj = (ref) => `'' || json_object(${cols.map((c) => `${qstr(c.name)}, ${val(ref, c)}`).join(', ')})`;
    const key = (ref) =>
      pk.length ? `'' || json_array(${pk.map((c) => val(ref, c)).join(', ')})` : `'' || json_array(${ref}.rowid)`;

    const trigger = (suffix, event, op, keyRef, oldExpr, newExpr) => `
CREATE TRIGGER IF NOT EXISTS ${qid(`_ledger_${tbl}_${suffix}`)} AFTER ${event} ON ${qid(tbl)}
BEGIN
    INSERT INTO _ledger (seq, ts, tbl, op, row_key, old, new, hash)
    SELECT e.seq, e.ts, e.tbl, e.op, e.row_key, e.old, e.new, ${canon('e.')}
    FROM (
        SELECT (SELECT COALESCE(MAX(seq), 0) + 1 FROM _ledger) AS seq,
               ${TS} AS ts,
               ${qstr(tbl)} AS tbl,
               ${qstr(op)} AS op,
               ${key(keyRef)} AS row_key,
               ${oldExpr} AS old,
               ${newExpr} AS new
    ) AS e;
END;`;

    db.run(
      trigger('ai', 'INSERT', 'I', 'NEW', 'NULL', obj('NEW')) +
        trigger('au', 'UPDATE', 'U', 'OLD', obj('OLD'), obj('NEW')) +
        trigger('ad', 'DELETE', 'D', 'OLD', obj('OLD'), 'NULL'),
    );
  }

  function trackAll() {
    for (const t of tables()) if (!isTracked(t)) track(t);
  }

  // Runs application SQL. New tables are tracked automatically.
  function run(sql, params) {
    const res = db.exec(sql, params);
    trackAll();
    return res;
  }

  function rows(tbl) {
    return db.exec(`SELECT rowid AS __rowid, * FROM ${qid(tbl)}`)[0] || { columns: [], values: [] };
  }

  function entries() {
    return all(`SELECT seq, ts, tbl, op, row_key, old, new, hash, ${canon()} AS expect FROM _ledger ORDER BY seq`);
  }

  function root() {
    return merkleRoot(entries().map((e) => e.expect));
  }

  function proof(seq) {
    const list = entries();
    const index = list.findIndex((e) => e.seq === seq);
    if (index < 0) return null;
    const leaves = list.map((e) => e.expect);
    return {
      seq,
      index,
      size: leaves.length,
      leaf: leaves[index],
      proof: inclusionProof(index, leaves),
      root: merkleRoot(leaves),
    };
  }

  // Full check. `auditor` holds what was published outside the database:
  // checkpoints [{ size, root }] and receipts [{ seq, index, size, leaf, root }].
  function verify(auditor = { checkpoints: [], receipts: [] }) {
    const list = entries();
    const leaves = list.map((e) => e.expect);
    const bad = new Set();
    const problems = [];

    list.forEach((e, i) => {
      if (e.hash !== e.expect) {
        bad.add(i);
        problems.push(`Entry #${e.seq}: content does not match its stored hash.`);
      }
    });
    list.forEach((e, i) => {
      if (e.seq !== i + 1 && !problems.some((p) => p.startsWith('Sequence'))) {
        problems.push(`Sequence gap: expected #${i + 1}, found #${e.seq}. An entry was removed.`);
      }
    });

    const rootOf = (size) => (size <= leaves.length ? merkleRoot(leaves.slice(0, size)) : null);

    const checkpoints = auditor.checkpoints.map((c) => {
      const now = rootOf(c.size);
      const ok = now === c.root;
      if (!ok) {
        problems.push(
          now === null
            ? `Checkpoint at ${c.size} entries: the ledger now has only ${leaves.length}. Entries were removed.`
            : `Checkpoint at ${c.size} entries: published root no longer matches. History was rewritten.`,
        );
      }
      return { ...c, ok };
    });

    const receipts = auditor.receipts.map((r) => {
      const entry = list[r.index];
      let status = 'ok';
      if (!entry || entry.seq !== r.seq || leaves[r.index] !== r.leaf) status = 'altered';
      else if (rootOf(r.size) !== r.root) status = 'history';
      if (status === 'altered') {
        if (r.index < leaves.length) bad.add(r.index);
        problems.push(`Receipt for #${r.seq}: the entry in the database is no longer the one that was issued.`);
      } else if (status === 'history') {
        problems.push(`Receipt for #${r.seq}: entry unchanged, but other history around it was rewritten.`);
      }
      return { ...r, status };
    });

    return {
      ok: problems.length === 0,
      problems,
      entries: list,
      leaves,
      root: merkleRoot(leaves),
      tree: buildTree(leaves),
      bad: [...bad],
      checkpoints,
      receipts,
    };
  }

  // What someone with write access to the database file could do: remove the
  // guard, change history, put the guard back.
  const attacker = {
    edit(seq, field, value, recomputeHash) {
      if (field !== 'old' && field !== 'new') throw new Error('field must be old or new');
      db.run('DROP TRIGGER IF EXISTS _ledger_no_update');
      try {
        db.run(`UPDATE _ledger SET ${field} = ? WHERE seq = ?`, [value, seq]);
        if (recomputeHash) db.run(`UPDATE _ledger SET hash = ${canon()} WHERE seq = ?`, [seq]);
      } finally {
        db.run(GUARD_UPDATE);
      }
    },
    remove(seq) {
      db.run('DROP TRIGGER IF EXISTS _ledger_no_delete');
      try {
        db.run('DELETE FROM _ledger WHERE seq = ?', [seq]);
      } finally {
        db.run(GUARD_DELETE);
      }
    },
  };

  open();
  return {
    kind: 'stand-in (sql.js + JavaScript)',
    sqliteVersion: () => all('SELECT sqlite_version() AS v')[0].v,
    reset: open,
    run,
    tables,
    columns,
    rows,
    track,
    entries,
    root,
    proof,
    verify,
    attacker,
  };
}
