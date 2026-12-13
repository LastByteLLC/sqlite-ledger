// The demo's database: sql.js rebuilt with the ledger extension compiled into SQLite
// (demo/build.sh). Every tracked change, proof and check below is the extension's own
// SQL; the page adds no ledger logic of its own. merkle.js only lays out the tree.

import { toHex, fromHex, buildMmr } from './merkle.js';

const TYPES = ['init', 'insert', 'update', 'delete', 'schema', 'track', 'untrack', 'rewind', 'txn', 'erase', 'checkpoint'];
const DDL = /^\s*(create|alter|drop)\b/i;
const qid = (id) => '"' + String(id).replace(/"/g, '""') + '"';
const split32 = (bytes) => Array.from({ length: bytes.length / 32 }, (_, i) => toHex(bytes.subarray(i * 32, i * 32 + 32)));

// Deterministic CBOR for what entry JSON holds (arrays, integers, text, null, booleans).
// The attacker uses it to write an edited entry back.
const utf8 = new TextEncoder();
function cbor(v, out = []) {
  const head = (major, n) => {
    const m = major << 5;
    if (n < 24) out.push(m | n);
    else if (n < 0x100) out.push(m | 24, n);
    else if (n < 0x10000) out.push(m | 25, n >> 8, n & 255);
    else if (n < 0x100000000) out.push(m | 26, n >>> 24, (n >>> 16) & 255, (n >>> 8) & 255, n & 255);
    else {
      out.push(m | 27);
      for (let s = 56n; s >= 0n; s -= 8n) out.push(Number((BigInt(n) >> s) & 255n));
    }
  };
  if (v === null) out.push(0xf6);
  else if (v === false) out.push(0xf4);
  else if (v === true) out.push(0xf5);
  else if (Number.isSafeInteger(v)) v >= 0 ? head(0, v) : head(1, -1 - v);
  else if (typeof v === 'string') {
    const b = utf8.encode(v);
    head(3, b.length);
    out.push(...b);
  } else if (Array.isArray(v)) {
    head(4, v.length);
    v.forEach((x) => cbor(x, out));
  } else throw new Error(`can't encode ${JSON.stringify(v)}`);
  return out;
}

export async function createBackend(initSqlJs, wasmDir = 'vendor/') {
  const SQL = await initSqlJs({ locateFile: (f) => wasmDir + f });
  let db = null;

  const all = (sql, params, d = db) => {
    const res = d.exec(sql, params);
    if (!res.length) return [];
    const { columns, values } = res[0];
    return values.map((v) => Object.fromEntries(columns.map((c, i) => [c, v[i]])));
  };
  const one = (sql, params) => db.exec(sql, params)[0]?.values[0][0];
  const open = (bytes) => {
    if (db) db.close();
    db = new SQL.Database(bytes);
  };
  const hasLedger = () => !!one(`SELECT 1 FROM sqlite_master WHERE name = '_ledger'`);

  function tables() {
    return all(
      `SELECT name FROM sqlite_master WHERE type = 'table' AND name NOT LIKE 'sqlite\\_%' ESCAPE '\\'
       AND name NOT LIKE '\\_ledger%' ESCAPE '\\' ORDER BY rowid`,
    ).map((r) => r.name);
  }
  const columns = (tbl) => all(`PRAGMA table_info(${qid(tbl)})`);
  const rows = (tbl) => db.exec(`SELECT rowid AS __rowid, * FROM ${qid(tbl)}`)[0] || { columns: [], values: [] };
  const tracked = () =>
    hasLedger() ? all('SELECT name FROM _ledger_tables WHERE active = 1').map((r) => r.name) : [];

  // A row's key as the ledger names it: the PRIMARY KEY value, or a JSON array for a
  // composite key.
  function rowKey(tbl, rowid) {
    const pk = columns(tbl).filter((c) => c.pk > 0).sort((a, b) => a.pk - b.pk);
    if (!pk.length) return rowid;
    const [vals] = db.exec(`SELECT ${pk.map((c) => qid(c.name)).join(', ')} FROM ${qid(tbl)} WHERE rowid = ?`, [rowid])[0].values;
    return vals.length === 1 ? vals[0] : JSON.stringify(vals);
  }
  const history = (tbl, key) => all('SELECT * FROM ledger_history(?, ?)', [tbl, key]);
  const erase = (tbl, key, reason) => one('SELECT ledger_erase(?, ?, ?)', [tbl, key, reason]);
  const rewind = (seq, reason) => one('SELECT ledger_rewind(?, ?)', [seq, reason]);
  const setTracked = (tbl, on) => one(`SELECT ${on ? 'ledger_track' : 'ledger_untrack'}(?)`, [tbl]);
  const peaksAt = (size) => split32(one('SELECT ledger_peaks(?)', [size]));
  function consistencyProof(oldSize) {
    const size = one('SELECT ledger_size()');
    return { from: oldSize, to: size, proof: split32(one('SELECT ledger_consistency(?, ?)', [oldSize, size])) };
  }
  // ledger_checkpoint writes a compact copy of the database to a file (here in sql.js's
  // in-memory file system) and logs a receipt for it.
  let files = 0;
  function checkpointFile() {
    const path = `/checkpoint-${++files}.sqlite`;
    const seq = one('SELECT ledger_checkpoint(?)', [path]);
    return { path, seq, ok: one('SELECT ledger_checkpoint_verify(?)', [path]) === 1 };
  }
  const checkFile = (path) => JSON.parse(one('SELECT ledger_check(?)', [path]));
  const checkpointVerify = (path) => one('SELECT ledger_checkpoint_verify(?)', [path]) === 1;

  // Application SQL. Once a ledger exists, schema changes must go through ledger_exec.
  // Tables it creates are tracked; a table without a PRIMARY KEY can't be, and says so.
  function run(sql, params) {
    const before = new Set(tables());
    const res = DDL.test(sql) && hasLedger() ? (db.run('SELECT ledger_exec(?)', [sql]), []) : db.exec(sql, params);
    for (const t of tables()) if (!before.has(t)) db.run('SELECT ledger_track(?)', [t]);
    return res;
  }

  // Every entry, decoded: { seq, entry (bytes), json, type, ts, tbl, key, old, new }.
  function entries() {
    if (!hasLedger()) return [];
    const changes = new Map();
    try {
      for (const c of all('SELECT seq, tbl, key, old, new FROM ledger_changes(0)')) changes.set(c.seq, c);
    } catch {
      // An entry an attacker broke can't be decoded; the list still shows the rest.
    }
    let ts = null;
    return all('SELECT seq, entry FROM _ledger ORDER BY seq').map(({ seq, entry }) => {
      let json = null;
      try {
        json = JSON.parse(one('SELECT ledger_entry_json(?)', [entry]));
      } catch {
        // undecodable
      }
      const type = json ? TYPES[json[0]] ?? String(json[0]) : '?';
      if (type === 'txn') ts = json[1];
      const c = changes.get(seq) || {};
      return { seq, entry, json, type, ts, tbl: c.tbl ?? null, key: c.key ?? null, old: c.old ?? null, new: c.new ?? null };
    });
  }

  function proof(seq) {
    const size = one('SELECT ledger_size()');
    const [[bytes, path, peaks]] = db.exec(
      'SELECT l.entry, ledger_prove(?1, ?2), ledger_peaks() FROM _ledger l WHERE l.seq = ?1',
      [seq, size],
    )[0].values;
    const ok = one('SELECT ledger_verify_inclusion(?, ?, ?, ?, ?)', [bytes, seq, size, path, peaks]) === 1;
    return { seq, size, entry: toHex(bytes), proof: split32(path), peaks: split32(peaks), ok };
  }

  // Is the ledger now an append-only extension of the one with these peaks?
  function consistent(size, oldSize, peaks) {
    if (oldSize > size) return false;
    try {
      return (
        one('SELECT ledger_verify_consistency(?1, ?2, ledger_consistency(?1, ?2), ?3, ledger_peaks())', [
          oldSize,
          size,
          fromHex(peaks.join('')),
        ]) === 1
      );
    } catch {
      return false;
    }
  }

  // ledger_check() plus what the auditor holds outside the database:
  // checkpoints [{ size, peaks }] and receipts (from proof()).
  function verify(auditor = { checkpoints: [], receipts: [] }) {
    const list = entries();
    const size = list.length ? one('SELECT ledger_size()') : 0;
    let problems = [];
    if (hasLedger()) {
      try {
        problems = JSON.parse(one('SELECT ledger_check()'));
      } catch (err) {
        problems = [{ check: 'check', seq: null, detail: err.message }];
      }
    }
    // ledger_check names a table row that differs from the log, not an entry. Point each
    // such problem at the last entry about that row, so the page can mark the leaf and the row.
    const badRows = {};
    for (const p of problems) {
      const m = p.check === 'table' && p.seq == null && /^(.+), key \((.*)\): /.exec(p.detail);
      if (!m) continue;
      const key = `[${m[2]}]`;
      (badRows[m[1]] ||= []).push(key);
      const last = list.filter((e) => e.tbl === m[1] && e.key === key).pop();
      if (last) p.seq = last.seq;
    }
    const stored = new Map(all(hasLedger() ? 'SELECT idx, hash FROM _ledger_mmr' : 'SELECT 1 WHERE 0').map((r) => [r.idx, toHex(r.hash)]));
    const bySeq = [];
    for (const e of list) bySeq[e.seq] = e.entry;
    const mmr = buildMmr(bySeq, stored);
    const peaks = size ? split32(one('SELECT ledger_peaks()')) : [];

    const checkpoints = auditor.checkpoints.map((c) => ({ ...c, ok: consistent(size, c.size, c.peaks) }));
    const receipts = auditor.receipts.map((r) => {
      const now = list.find((e) => e.seq === r.seq);
      const status = !now || toHex(now.entry) !== r.entry ? 'altered' : consistent(size, r.size, r.peaks) ? 'ok' : 'history';
      return { ...r, status };
    });
    for (const c of checkpoints) if (!c.ok) problems.push({ check: 'checkpoint', seq: null, detail: `the checkpoint at ${c.size} entries is not a prefix of this ledger: history was rewritten or removed` });
    for (const r of receipts) {
      if (r.status === 'altered') problems.push({ check: 'receipt', seq: r.seq, detail: 'the entry is no longer the one the receipt was issued for' });
      if (r.status === 'history') problems.push({ check: 'receipt', seq: r.seq, detail: 'the entry is unchanged, but history around it was rewritten' });
    }
    return { ok: problems.length === 0, problems, badRows, entries: list, size, peaks, mmr, checkpoints, receipts };
  }

  // Someone with write access to the file and plain SQLite (no extension): drop the
  // triggers in the way, change the file, put the triggers back.
  function asAttacker(fn, keepDropped = []) {
    const bytes = db.export();
    db.run('SELECT demo_extension(0)');
    let raw;
    try {
      raw = new SQL.Database(bytes);
    } finally {
      db.run('SELECT demo_extension(1)');
    }
    try {
      const triggers = all(`SELECT name, sql FROM sqlite_master WHERE type = 'trigger'`, [], raw);
      for (const t of all(`SELECT name FROM sqlite_master WHERE type = 'trigger'`, [], raw)) raw.run(`DROP TRIGGER ${qid(t.name)}`);
      fn(raw);
      for (const t of triggers) if (!keepDropped.includes(t.name)) raw.run(t.sql);
      open(raw.export());
    } finally {
      raw.close();
    }
  }
  const rebuildTree = (raw) => {
    const list = all('SELECT entry FROM _ledger ORDER BY seq', [], raw).map((r) => r.entry);
    raw.run('DELETE FROM _ledger_mmr');
    for (const n of buildMmr(list, new Map(), true).nodes) {
      if (n.left) raw.run('INSERT INTO _ledger_mmr (idx, hash) VALUES (?, ?)', [n.index, fromHex(n.hash)]);
    }
  };
  const attacker = {
    corruptNode(index) {
      asAttacker((raw) => raw.run('UPDATE _ledger_mmr SET hash = zeroblob(32) WHERE idx = ?', [index]));
    },
    // Remove the tracking triggers and leave them off: later changes go unlogged.
    stripTriggers(tbl) {
      const names = all(`SELECT name FROM sqlite_master WHERE type = 'trigger' AND tbl_name = ? AND name GLOB '_ledger_*'`, [tbl]).map((r) => r.name);
      asAttacker(() => {}, names);
    },
    editRow(tbl, rowid, col, value) {
      asAttacker((raw) => raw.run(`UPDATE ${qid(tbl)} SET ${qid(col)} = ? WHERE rowid = ?`, [value, rowid]));
    },
    // Any SQL on the file with the logging triggers out of the way.
    sql(sql, params) {
      asAttacker((raw) => raw.run(sql, params));
      return [];
    },
    editEntry(seq, text, rebuild) {
      const [{ entry }] = all('SELECT entry FROM _ledger WHERE seq = ?', [seq]);
      const before = JSON.parse(one('SELECT ledger_entry_json(?)', [entry]));
      if (toHex(cbor(before)) !== toHex(entry)) throw new Error(`entry ${seq} holds values this editor can't write back`);
      const bytes = Uint8Array.from(cbor(JSON.parse(text)));
      asAttacker((raw) => {
        raw.run('UPDATE _ledger SET entry = ? WHERE seq = ?', [bytes, seq]);
        if (rebuild) rebuildTree(raw);
      });
    },
    // Careful attacker: cut the log at seq and rebuild the tree, so it looks whole.
    remove(seq, rebuild) {
      asAttacker((raw) => {
        raw.run(rebuild ? 'DELETE FROM _ledger WHERE seq >= ?' : 'DELETE FROM _ledger WHERE seq = ?', [seq]);
        if (rebuild) rebuildTree(raw);
      });
    },
  };

  open();
  return {
    kind: 'sql.js + sqlite-ledger',
    sqliteVersion: () => one('SELECT sqlite_version()'),
    ledgerVersion: () => one('SELECT ledger_version()'),
    reset(erasable) {
      open();
      if (erasable) db.run(`SELECT ledger_init('{"erasable": true}')`);
    },
    run,
    exec: (sql, params) => db.exec(sql, params), // as written: no ledger_exec routing, no auto-tracking
    tables,
    tracked,
    rowKey,
    history,
    erase,
    rewind,
    setTracked,
    peaksAt,
    consistencyProof,
    checkpointFile,
    checkFile,
    checkpointVerify,
    columns,
    rows,
    entries,
    proof,
    verify,
    attacker,
  };
}
