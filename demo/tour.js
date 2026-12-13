// The Intro and Walkthrough tabs. Each runs on its own database (same WebAssembly module as
// the Playground), so nothing here touches the Playground's data.

import { createBackend } from './backend.js';
import { buildMmr, toHex, short, walkPath } from './merkle.js';
import { treeSvg } from './svg.js';

const $ = (sel, root = document) => root.querySelector(sel);
const esc = (s) =>
  String(s ?? '').replace(/[&<>"']/g, (c) => ({ '&': '&amp;', '<': '&lt;', '>': '&gt;', '"': '&quot;', "'": '&#39;' })[c]);

// Light SQL highlighting for the code blocks.
const KW = /\b(SELECT|FROM|WHERE|INSERT|INTO|VALUES|UPDATE|SET|DELETE|CREATE|TABLE|INTEGER|PRIMARY|KEY|TEXT|NOT|NULL|BEGIN|COMMIT|ROLLBACK|ORDER|BY|DESC|LIMIT|ALTER|ADD|COLUMN|AND|AS|DROP|TRIGGER|LIKE|LOAD)\b/;
function hl(sql) {
  const re = new RegExp(`(--[^\\n]*)|('(?:[^']|'')*')|${KW.source}`, 'g');
  let out = '';
  let last = 0;
  for (const m of sql.matchAll(re)) {
    out += esc(sql.slice(last, m.index));
    out += m[1] ? `<span class="c">${esc(m[1])}</span>` : m[2] ? `<span class="s">${esc(m[2])}</span>` : `<span class="k">${m[0]}</span>`;
    last = m.index + m[0].length;
  }
  return out + esc(sql.slice(last));
}
const code = (sql) => `<pre class="code">${hl(sql)}</pre>`;

const cell = (v) =>
  v instanceof Uint8Array ? `x'${toHex(v.slice(0, 20))}${v.length > 20 ? '…' : ''}'` : v === null ? 'NULL' : v;
function table(res) {
  if (!res) return '<p class="empty">no rows</p>';
  return `<table><thead><tr>${res.columns.map((c) => `<th>${esc(c)}</th>`).join('')}</tr></thead><tbody>${res.values
    .map((r) => `<tr>${r.map((v) => `<td>${esc(cell(v))}</td>`).join('')}</tr>`)
    .join('')}</tbody></table>`;
}

// A made-up ledger of n entries, for drawings that need no database.
const dummy = (n) => buildMmr(Array.from({ length: n }, (_, i) => Uint8Array.of(i, 42)), new Map(), true);
const proofOf = (mmr, i) => walkPath(mmr, i).steps.filter((s) => s.sibling != null).map((s) => mmr.nodes[s.sibling].hash);
const peakMarks = (size, cls) => new Map(dummyPeaks(size).map((i) => [i, cls]));
// Node indexes of the peaks of an MMR with `size` leaves (they never move as it grows).
function dummyPeaks(size) {
  const out = [];
  let base = 0;
  for (let h = 62; h >= 0; h--) {
    if (size & (2 ** h)) {
      base += 2 ** (h + 1) - 1;
      out.push(base - 1);
    }
  }
  return out;
}

// ---------------------------------------------------------------- Intro
const QUICK = [
  'CREATE TABLE accounts (id INTEGER PRIMARY KEY, owner TEXT, balance INTEGER)',
  "SELECT ledger_track('accounts')",
  "INSERT INTO accounts (owner, balance) VALUES ('ada', 100), ('grace', 250)",
  "UPDATE accounts SET balance = 90 WHERE owner = 'ada'",
  'SELECT seq, op, key, old, new FROM ledger_changes(0)',
  'SELECT ledger_size(), hex(ledger_peaks())',
];

const API = [
  ['ledger_track(t) / ledger_untrack(t)', 'Start or stop logging a table. Tracking installs AFTER INSERT/UPDATE/DELETE triggers and logs the rows already there.'],
  ['ledger_init(json)', 'Optional, once, before tracking: {"erasable": true} keeps values in a vault so they can be erased later.'],
  ['ledger_exec(sql)', 'Schema changes once a ledger exists. Plain DDL on main is refused; this runs it and logs it.'],
  ['ledger_changes(after)', 'Change feed: seq, txn, ts, op, tbl, key, old, new.'],
  ['ledger_history(t, key)', 'Every logged change to one row.'],
  ['ledger_entry_json(entry)', 'Decode an entry\'s CBOR bytes to JSON.'],
  ['ledger_size() / ledger_peaks([size])', 'Number of leaves, and the commitment (peaks) now or at an earlier size.'],
  ['ledger_prove(seq, size)', 'Inclusion proof: the hashes from one leaf up to its peak. O(log n).'],
  ['ledger_verify_inclusion(entry, seq, size, proof, peaks)', '1 if the entry is in the ledger with those peaks. Never reads the database.'],
  ['ledger_consistency(old, new)', 'Consistency proof: the ledger at size new only appended to the one at size old.'],
  ['ledger_verify_consistency(old, new, proof, old_peaks, new_peaks)', '1 if the proof checks out. Never reads the database.'],
  ['ledger_check([checkpoint])', 'Full integrity check: tree, entries, schema and table contents. JSON array of problems; [] is intact.'],
  ['ledger_rewind(seq, reason)', 'Undo everything after seq. The undo is logged as new changes, so history only grows.'],
  ['ledger_erase(t, key, reason)', 'Erasable ledgers: delete a row\'s stored values from history; every proof stays valid.'],
  ['ledger_checkpoint(path) / ledger_checkpoint_verify(path)', 'A compact verified copy of the database, with its receipt in the log.'],
];

function introHtml() {
  return `<div class="doc">
  <h2>Tamper-evident history for SQLite</h2>
  <p class="lead">sqlite-ledger is a SQLite extension. Every change to a table you track becomes an entry in an
  append-only log, inside the same database file. The entries are hashed into a Merkle mountain range, so a short
  list of hashes (the <b>peaks</b>) commits to the whole history. Keep a copy of the peaks somewhere else, and you can
  later prove that nothing was changed, removed or rewritten.</p>
  <p>Everything on this page runs for real: SQLite and the extension are compiled to WebAssembly and run in your browser.</p>

  <h2>Quick start</h2>
  <div class="cols2">
    <div>${code(QUICK.join(';\n') + ';')}
      <button class="primary" id="qsRun">Run it</button> <span class="hint">runs these statements on a fresh in-browser database</span></div>
    <div><div class="result card" id="qsOut"><p class="empty">Press "Run it".</p></div><div class="viz" id="qsTree"></div></div>
  </div>

  <h2>How a change is captured</h2>
  <div class="flow">
    <div><b>Your SQL</b><code>UPDATE accounts …</code></div>
    <div><b>Trigger</b>AFTER UPDATE, installed by <code>ledger_track</code></div>
    <div><b>Entry</b>deterministic CBOR, appended to <code>_ledger</code></div>
    <div><b>Leaf</b>H(0x00 ‖ pos ‖ H("") ‖ H(entry))</div>
    <div><b>Tree</b>parents it completes, in <code>_ledger_mmr</code></div>
    <div><b>Peaks</b>the commitment, <code>ledger_peaks()</code></div>
  </div>
  <p>The triggers run inside your transaction: a rolled-back transaction leaves no entries, and SQLite's single writer
  puts every entry in one order. Each transaction starts with a TXN entry carrying its timestamp. An UPDATE stores only
  the columns that changed.</p>
  <div class="card" id="entryCard"><p class="empty">Run the quick start to decode one of its entries here.</p></div>

  <h2>The tree: a Merkle mountain range</h2>
  <p>Leaves are added left to right and never move. Whenever two trees of the same height sit side by side, a parent
  joins them. So the ledger is always a row of perfect binary trees, one for each 1-bit in the number of leaves, and
  their tops are the peaks. Appending writes at most log₂ n new nodes, and nothing is ever rewritten.</p>
  <div class="ctl">Leaves: <input type="range" id="mmrN" min="1" max="40" value="11"> <b id="mmrNOut"></b></div>
  <div class="viz" id="mmrViz"></div>

  <h2>Proofs</h2>
  <div class="cols2">
    <div>
      <h3>Inclusion: this entry is in the ledger</h3>
      <p>The proof is the sibling hashes on the way from the leaf up to its peak: about log₂ n hashes, however big the
      ledger is. The verifier rehashes the path and compares the result with a peak it already trusts.</p>
      ${code("SELECT ledger_prove(seq, size);\nSELECT ledger_verify_inclusion(entry, seq, size, proof, peaks);")}
      <div class="ctl">Entry: <input type="range" id="incI" min="0" max="12" value="5"> <b id="incOut"></b></div>
      <div class="viz" id="incViz"></div>
    </div>
    <div>
      <h3>Consistency: the ledger only grew</h3>
      <p>Every old peak (purple) is still in the new tree, under a new peak. The proof is each old peak's path up to its
      new peak. If any old entry had changed, an old peak would not be where the proof says.</p>
      ${code("SELECT ledger_consistency(old_size, new_size);\nSELECT ledger_verify_consistency(old_size, new_size, proof, old_peaks, new_peaks);")}
      <div class="ctl">Checkpoint at: <input type="range" id="conM" min="1" max="12" value="6"> <b id="conOut"></b> → now 13 entries</div>
      <div class="viz" id="conViz"></div>
    </div>
  </div>

  <h2>Who catches what</h2>
  <p>Anyone who can write to the database file can also rebuild the whole tree. So the ledger proves things relative
  to peaks you kept somewhere the writer can't change: another system, a signed checkpoint or a transparency service.</p>
  <div class="card"><table>
    <thead><tr><th>Someone with the file and plain SQLite…</th><th>ledger_check()</th><th>A kept checkpoint</th></tr></thead>
    <tbody>
      <tr><td>changes a row without the triggers</td><td class="tag bad">caught</td><td>-</td></tr>
      <tr><td>edits or deletes an entry</td><td class="tag bad">caught</td><td class="tag bad">caught</td></tr>
      <tr><td>switches off the triggers</td><td class="tag bad">caught</td><td>-</td></tr>
      <tr><td>rewrites entries <i>and</i> recomputes every hash</td><td>passes</td><td class="tag bad">caught</td></tr>
      <tr><td>cuts off the newest entries and rebuilds</td><td>passes if the rows match</td><td class="tag bad">caught</td></tr>
    </tbody></table></div>

  <h2>The SQL functions</h2>
  <div class="card"><table class="api"><tbody>${API.map(([f, d]) => `<tr><td>${esc(f)}</td><td>${esc(d)}</td></tr>`).join('')}</tbody></table></div>

  <div class="stepnav"><button class="primary" data-goto="tour">Take the walkthrough →</button>
    <button data-goto="play">Open the playground</button></div>
  </div>`;
}

async function initIntro(initSqlJs) {
  const root = $('#introView');
  root.innerHTML = introHtml();
  const be = await createBackend(initSqlJs, 'vendor/');

  $('#qsRun', root).addEventListener('click', () => {
    be.reset();
    let out = '';
    for (const sql of QUICK) {
      try {
        const res = be.exec(sql);
        if (res.length) out += `<div class="mono" style="margin-top:6px">${esc(sql)}</div>${table(res.at(-1))}`;
      } catch (err) {
        out += `<p class="err">${esc(sql)}\n${esc(err.message)}</p>`;
      }
    }
    $('#qsOut', root).innerHTML = out;
    const r = be.verify();
    $('#qsTree', root).innerHTML = treeSvg(r.mmr);
    const upd = r.entries.find((e) => e.type === 'update');
    $('#entryCard', root).innerHTML = `<b>Entry #${upd.seq}, the UPDATE</b>
      <div class="hashes mono" style="margin:6px 0">bytes: ${toHex(upd.entry)}</div>
      <div class="mono">ledger_entry_json: ${esc(JSON.stringify(upd.json))}</div>
      <p class="hint" style="margin-top:6px">[2 = UPDATE, table 1, key [1], mask of changed columns, [old values, new values]].
      Deterministic CBOR means every platform encodes, and so hashes, the same bytes.</p>`;
  });

  const mmrN = $('#mmrN', root);
  const drawMmr = () => {
    const n = Number(mmrN.value);
    const mmr = dummy(n);
    $('#mmrNOut', root).textContent = `${n} = ${n.toString(2)} in binary → ${mmr.peaks.length} ${mmr.peaks.length === 1 ? 'peak' : 'peaks'}, ${mmr.nodes.length} nodes`;
    $('#mmrViz', root).innerHTML = treeSvg(mmr, { mark: new Map([[mmr.nodes.length - 1, 'fresh']]) });
  };
  mmrN.addEventListener('input', drawMmr);
  drawMmr();

  const inc = dummy(13);
  const incI = $('#incI', root);
  const drawInc = () => {
    const i = Number(incI.value);
    const proof = proofOf(inc, i);
    $('#incOut', root).textContent = `#${i}: ${proof.length} ${proof.length === 1 ? 'hash' : 'hashes'} (orange) to rebuild its peak`;
    $('#incViz', root).innerHTML = treeSvg(inc, { selected: i, proof });
  };
  incI.addEventListener('input', drawInc);
  drawInc();

  const conM = $('#conM', root);
  const drawCon = () => {
    const m = Number(conM.value);
    const mark = peakMarks(m, 'old');
    for (const node of inc.nodes) if (!node.left && node.lo >= m) mark.set(node.index, 'fresh');
    const k = dummyPeaks(m).length;
    $('#conOut', root).textContent = `${m} ${m === 1 ? 'entry' : 'entries'}, ${k} old ${k === 1 ? 'peak' : 'peaks'}`;
    $('#conViz', root).innerHTML = treeSvg(inc, { mark });
  };
  conM.addEventListener('input', drawCon);
  drawCon();
}

// ---------------------------------------------------------------- Walkthrough
// Each step runs against the walkthrough's database. q() runs SQL exactly as shown and
// records its output; attack() shows what an attacker does with plain SQLite.
const STEPS = [
  {
    title: 'A plain SQLite table',
    text: `The extension is loaded, but it does nothing until you track a table. Here is an ordinary table with three
      rows, and no ledger tables yet.`,
    run(c) {
      c.q('CREATE TABLE accounts (id INTEGER PRIMARY KEY, owner TEXT NOT NULL, balance INTEGER NOT NULL)');
      c.q("INSERT INTO accounts (owner, balance) VALUES ('ada', 100), ('grace', 250), ('alan', 120)");
      c.q('SELECT * FROM accounts');
      c.q("SELECT name FROM sqlite_master WHERE name GLOB '_ledger*'");
    },
  },
  {
    title: 'Track the table',
    text: `<code>ledger_track</code> creates the ledger's tables, installs AFTER INSERT/UPDATE/DELETE triggers on
      <code>accounts</code>, and logs what is already there: an INIT entry (the ledger's settings), a TXN entry with
      the time, a TRACK entry with the table's schema, and one INSERT per existing row. Each entry is a leaf (yellow).`,
    run(c) {
      c.q("SELECT ledger_track('accounts')");
      c.q('SELECT seq, ledger_entry_json(entry) AS entry FROM _ledger');
      c.q("SELECT name FROM sqlite_master WHERE type = 'trigger' AND tbl_name = 'accounts'");
    },
  },
  {
    title: 'Write as usual',
    text: `Your SQL doesn't change. The triggers log each row change inside your transaction, after one TXN entry for the
      transaction. The UPDATE stores only the column that changed, with its old and new value.`,
    run(c) {
      const from = c.size();
      c.q(`BEGIN;
UPDATE accounts SET balance = balance - 30 WHERE owner = 'ada';
INSERT INTO accounts (owner, balance) VALUES ('linus', 75);
COMMIT`);
      c.q(`SELECT seq, txn, op, key, old, new FROM ledger_changes(${from - 1})`);
      c.ctx.updSeq = c.size() - 2;
    },
  },
  {
    title: 'A rollback leaves nothing',
    text: `The entries are written by the same transaction as the change. Roll it back and they are gone with it: the
      ledger records exactly what was committed, in the order SQLite's single writer committed it.`,
    run(c) {
      c.q('SELECT ledger_size()');
      c.q('BEGIN;\nDELETE FROM accounts;\nROLLBACK');
      c.q('SELECT ledger_size(), (SELECT count(*) FROM accounts) AS rows');
    },
  },
  {
    title: 'What an entry is',
    text: `An entry is a deterministic CBOR array, so every platform produces the same bytes and the same hash. This is
      the UPDATE: <code>[2 = UPDATE, table 1, key [1], mask of changed columns, [old values, new values]]</code>.`,
    run(c) {
      c.q(`SELECT seq, hex(entry) AS bytes, ledger_entry_json(entry) AS decoded FROM _ledger WHERE seq = ${c.ctx.updSeq}`);
      return { selected: c.ctx.updSeq, noProof: true };
    },
  },
  {
    title: 'Leaves, nodes and peaks',
    text: `Leaves are hashed from the entries; the interior nodes are stored in <code>_ledger_mmr</code>. The ledger is a
      row of perfect trees, one per 1-bit in the number of leaves. Their tops, the peaks, are the commitment: change any
      entry and a peak changes.`,
    run(c) {
      c.q('SELECT ledger_size() AS leaves, length(ledger_peaks()) / 32 AS peaks, hex(ledger_peaks()) AS peak_hashes');
      c.q('SELECT idx, hex(hash) AS hash FROM _ledger_mmr');
      return { mark: peakMarks(c.size(), 'old') };
    },
  },
  {
    title: 'Publish a checkpoint',
    text: `An auditor copies the size and the peaks somewhere the database's owner can't change: another system, a signed
      statement, a transparency log. That copy is what later proofs are checked against. It's 32 bytes per peak.`,
    run(c) {
      const [[size, peaks]] = c.q('SELECT ledger_size() AS size, hex(ledger_peaks()) AS peaks')[0].values;
      c.ctx.cp = { size, peaks };
      c.note(`Auditor saved: size ${size}, peaks ${short(peaks, 16)}…`);
      return { mark: peakMarks(size, 'old') };
    },
  },
  {
    title: 'Prove one entry',
    text: `To show the UPDATE is in the ledger, send the entry and its proof: the orange sibling hashes on the way up to
      its peak. The verifier rehashes the blue path and compares it with the checkpointed peak. The
      <code>ledger_verify_*</code> functions never read the database, so anyone can run them.`,
    run(c) {
      const { updSeq: s, cp } = c.ctx;
      c.q(`SELECT hex(ledger_prove(${s}, ${cp.size})) AS proof`);
      c.q(`SELECT ledger_verify_inclusion(
  (SELECT entry FROM _ledger WHERE seq = ${s}), ${s}, ${cp.size},
  ledger_prove(${s}, ${cp.size}), x'${short(cp.peaks, 16)}…') AS ok`, `SELECT ledger_verify_inclusion((SELECT entry FROM _ledger WHERE seq = ${s}), ${s}, ${cp.size}, ledger_prove(${s}, ${cp.size}), x'${cp.peaks}') AS ok`);
      return { selected: s };
    },
  },
  {
    title: 'Keep writing; prove it only grew',
    text: `New entries arrive. The consistency proof shows the ledger now is the checkpointed one with entries added:
      each old peak (purple) is still inside the tree, under a new peak.`,
    run(c) {
      const { cp } = c.ctx;
      c.ctx.importTxn = c.size();
      c.q(`BEGIN;
INSERT INTO accounts (owner, balance) VALUES ('barbara', 40), ('edsger', 55), ('margaret', 90);
COMMIT`);
      c.q(`SELECT hex(ledger_consistency(${cp.size}, ledger_size())) AS proof`);
      c.q(`SELECT ledger_verify_consistency(${cp.size}, ledger_size(),
  ledger_consistency(${cp.size}, ledger_size()), x'${short(cp.peaks, 16)}…', ledger_peaks()) AS ok`,
      `SELECT ledger_verify_consistency(${cp.size}, ledger_size(), ledger_consistency(${cp.size}, ledger_size()), x'${cp.peaks}', ledger_peaks()) AS ok`);
      return { mark: peakMarks(cp.size, 'old'), freshFrom: c.ctx.importTxn };
    },
  },
  {
    title: 'The history of one row',
    text: `<code>ledger_history</code> lists every logged change to a row, by its primary key.`,
    run(c) {
      c.q("SELECT seq, txn, op, old, new FROM ledger_history('accounts', 1)");
    },
  },
  {
    title: 'Undo a bad import',
    text: `<code>ledger_rewind</code> undoes everything after an entry. Nothing is deleted: the undo is logged as new
      changes, plus a REWIND entry, so history still only grows and the checkpoint still verifies. The target must be the
      last entry of a transaction.`,
    run(c) {
      const t = c.ctx.importTxn - 1;
      c.q(`SELECT ledger_rewind(${t}, 'undo bad import')`);
      c.q('SELECT * FROM accounts');
      c.q(`SELECT seq, op, key, old, new FROM ledger_changes(${c.ctx.importTxn + 3})`);
    },
  },
  {
    title: 'Schema changes',
    text: `Once a ledger exists, plain DDL on the database is refused, so the schema can't drift away from what was
      logged. <code>ledger_exec</code> runs the change, logs it as a SCHEMA entry, and rebuilds the triggers.`,
    run(c) {
      c.q('ALTER TABLE accounts ADD COLUMN note TEXT');
      c.q("SELECT ledger_exec('ALTER TABLE accounts ADD COLUMN note TEXT')");
      c.q('SELECT seq, ledger_entry_json(entry) AS entry FROM _ledger ORDER BY seq DESC LIMIT 2');
    },
  },
  {
    title: 'Check everything',
    text: `<code>ledger_check</code> rehashes every entry, checks every stored node, the schema, and replays the log
      against the tables. No rows means intact. It is O(n); proofs check single entries in O(log n).`,
    run(c) {
      c.q('SELECT value FROM json_each(ledger_check())');
    },
  },
  {
    title: 'A careful attacker',
    text: `Someone with the file and plain SQLite (no extension) backdates the first transaction by a day, then
      recomputes every hash above it (red), so the tree agrees with itself again. The checkpoint kept elsewhere catches
      it: the consistency proof now fails. Here <code>ledger_check</code> notices too, but only because the REWIND
      entry from step 11 recorded the peaks of its time. Without one, a rewrite like this passes
      <code>ledger_check</code> (try "Backdate, then rebuild the tree" in the Playground): only an outside copy of the
      peaks can catch it.`,
    run(c) {
      const before = c.be.verify().mmr.nodes.map((n) => n.hash);
      const txn = c.be.entries().find((e) => e.type === 'txn');
      c.attack(`-- sqlite3 bank.db (no extension)
DROP TRIGGER _ledger_guard_update;
UPDATE _ledger SET entry = <TXN with time - 1 day> WHERE seq = ${txn.seq};
-- then recompute every hash in _ledger_mmr`, () =>
        c.be.attacker.editEntry(txn.seq, JSON.stringify([8, txn.json[1] - 86400000]), true),
      );
      c.q('SELECT value FROM json_each(ledger_check())');
      const { cp } = c.ctx;
      c.q(`SELECT ledger_verify_consistency(${cp.size}, ledger_size(),
  ledger_consistency(${cp.size}, ledger_size()), x'${short(cp.peaks, 16)}…', ledger_peaks()) AS ok`,
      `SELECT ledger_verify_consistency(${cp.size}, ledger_size(), ledger_consistency(${cp.size}, ledger_size()), x'${cp.peaks}', ledger_peaks()) AS ok`);
      const after = c.be.verify().mmr.nodes;
      return { mark: new Map(after.filter((n, i) => n.hash !== before[i]).map((n) => [n.index, 'bad'])), freshFrom: Infinity };
    },
  },
  {
    title: 'A crude attacker',
    text: `Changing a row directly, with the triggers dropped, is caught by <code>ledger_check</code> alone: replaying
      the log doesn't give the row that's in the table. The page marks the last entry about that row.`,
    run(c) {
      c.attack(`-- sqlite3 bank.db (no extension)
UPDATE accounts SET balance = 1000000 WHERE id = 2;  -- triggers dropped first`, () =>
        c.be.attacker.editRow('accounts', 2, 'balance', 1000000),
      );
      c.q('SELECT value FROM json_each(ledger_check())');
    },
  },
  {
    title: 'Your turn',
    text: `That's the whole loop: track, write, commit to peaks, prove, check. The Playground has the same database
      features with a bigger table, one-click attacks, receipts, erasable ledgers and checkpoint files.`,
    run() {},
    end: true,
  },
];

async function initWalkthrough(initSqlJs) {
  const root = $('#tourView');
  root.innerHTML = `<div class="tour">
    <aside><ol class="steps" id="steps"></ol></aside>
    <section class="card" style="margin:0">
      <div class="stepnav">
        <button id="tBack">← Back</button><button class="primary" id="tNext">Next →</button>
        <button id="tPlay">▶ Play</button><button id="tRestart">Restart</button>
        <span class="hint" id="tCount" style="margin:0"></span>
      </div>
      <h2 id="tTitle" style="font-size:20px;margin:4px 0"></h2>
      <p id="tText" style="max-width:820px"></p>
      <div class="cols2">
        <div class="stepcmd" id="tCmd"></div>
        <div>
          <div class="label" style="font:600 12px system-ui;color:var(--muted);text-transform:uppercase;margin:10px 0 4px">The ledger now</div>
          <div id="tStatus"></div>
          <div class="viz" id="tTree" style="margin-top:6px"></div>
          <div class="legend"><span><span class="sw" style="background:#fff6d1;border-color:#b08800"></span>new in this step</span>
            <span><span class="sw" style="background:#efe7fd;border-color:#6d3fc9"></span>checkpointed peaks</span>
            <span><span class="sw" style="background:var(--path-bg);border-color:var(--path)"></span>proof path</span>
            <span><span class="sw" style="background:var(--sib-bg);border-color:var(--sib)"></span>proof hashes</span>
            <span><span class="sw" style="background:var(--bad-bg);border-color:var(--bad)"></span>changed / flagged</span></div>
          <table class="mini" id="tMini" style="margin-top:8px"></table>
        </div>
      </div>
    </section></div>`;
  const be = await createBackend(initSqlJs, 'vendor/');
  let at = 0;
  let timer = null;

  // Replays steps 0..k on a fresh database; only step k's output is shown.
  function go(k) {
    at = Math.max(0, Math.min(STEPS.length - 1, k));
    be.reset();
    const ctx = {};
    let shown = [];
    let vis = {};
    let before = 0;
    for (let i = 0; i <= at; i++) {
      const out = [];
      const c = {
        be,
        ctx,
        size: () => be.verify().size,
        q(sql, real = sql) {
          try {
            const res = be.exec(real);
            out.push({ sql, res: res.at(-1) });
            return res;
          } catch (err) {
            out.push({ sql, error: err.message });
            return [];
          }
        },
        attack(sql, fn) {
          fn();
          out.push({ sql, attack: true });
        },
        note(text) {
          out.push({ note: text });
        },
      };
      before = be.verify().size;
      vis = STEPS[i].run(c) || {};
      shown = out;
    }
    render(shown, vis, before);
  }

  function render(out, vis, before) {
    const step = STEPS[at];
    $('#steps', root).innerHTML = STEPS.map(
      (s, i) => `<li data-step="${i}" class="${i === at ? 'on' : i < at ? 'done' : ''}"><span>${i + 1}</span>${esc(s.title)}</li>`,
    ).join('');
    $('#tCount', root).textContent = `Step ${at + 1} of ${STEPS.length}`;
    $('#tBack', root).disabled = at === 0;
    $('#tNext', root).disabled = at === STEPS.length - 1;
    $('#tTitle', root).textContent = step.title;
    $('#tText', root).innerHTML = step.text;
    $('#tCmd', root).innerHTML = step.end
      ? `<div class="stepnav"><button class="primary" data-goto="play">Open the playground</button><button data-goto="intro">Back to the intro</button></div>`
      : out
          .map((o) => {
            if (o.note) return `<div class="callout">${esc(o.note)}</div>`;
            if (o.attack) return `<div class="label" style="color:var(--bad)">Attacker</div>${code(o.sql)}`;
            const result = o.error
              ? `<p class="err">Error: ${esc(o.error)}</p>`
              : o.res
                ? table(o.res)
                : '<p class="empty">ok, no rows</p>';
            return `${code(o.sql)}<div class="result">${result}</div>`;
          })
          .join('');

    const r = be.verify();
    const flagged = new Set(r.problems.map((p) => p.seq).filter((s) => s != null));
    const mark = new Map(vis.mark || []);
    const freshFrom = vis.freshFrom ?? before;
    for (const n of r.mmr.nodes) if (!mark.has(n.index) && n.lo >= freshFrom) mark.set(n.index, 'fresh');
    let proof = [];
    if (vis.selected != null && !vis.noProof) {
      try {
        proof = be.proof(vis.selected).proof;
      } catch {
        proof = [];
      }
    }
    $('#tTree', root).innerHTML = treeSvg(r.mmr, { selected: vis.selected ?? -1, proof, flagged, mark }) || '<p class="empty">No ledger yet.</p>';
    const own = r.problems.length;
    $('#tStatus', root).innerHTML = r.size
      ? `<span class="status ${own ? 'bad' : 'ok'}">ledger_check(): ${own ? `${own} ${own === 1 ? 'problem' : 'problems'}` : 'ok'}</span>
         <span class="hint">${r.size} entries · ${r.peaks.length} ${r.peaks.length === 1 ? 'peak' : 'peaks'}</span>`
      : '';
    $('#tMini', root).innerHTML = r.entries
      .slice(-8)
      .map(
        (e) => `<tr class="${flagged.has(e.seq) ? 'bad' : e.seq >= freshFrom ? 'fresh' : ''}"><td class="mono">#${e.seq}</td><td>${esc(e.type)}</td>
          <td class="mono" style="max-width:420px;overflow:hidden;text-overflow:ellipsis;white-space:nowrap">${esc(JSON.stringify(e.json))}</td></tr>`,
      )
      .join('');
  }

  const stop = () => {
    clearInterval(timer);
    timer = null;
    $('#tPlay', root).textContent = '▶ Play';
  };
  $('#tNext', root).addEventListener('click', () => go(at + 1));
  $('#tBack', root).addEventListener('click', () => go(at - 1));
  $('#tRestart', root).addEventListener('click', () => {
    stop();
    go(0);
  });
  $('#tPlay', root).addEventListener('click', () => {
    if (timer) return stop();
    $('#tPlay', root).textContent = '❚❚ Pause';
    timer = setInterval(() => (at < STEPS.length - 1 ? go(at + 1) : stop()), 7000);
  });
  $('#steps', root).addEventListener('click', (ev) => {
    const li = ev.target.closest('[data-step]');
    if (li) go(Number(li.dataset.step));
  });
  go(0);
  return { go, steps: STEPS };
}

export async function initTour(initSqlJs) {
  await initIntro(initSqlJs);
  return initWalkthrough(initSqlJs);
}
