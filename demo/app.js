import { createBackend } from './backend.js';
import { rootFromProof, short } from './merkle.js';

const $ = (sel) => document.querySelector(sel);
const esc = (s) =>
  String(s ?? '').replace(/[&<>"']/g, (c) => ({ '&': '&amp;', '<': '&lt;', '>': '&gt;', '"': '&quot;', "'": '&#39;' })[c]);

const state = {
  be: null,
  table: null,
  selected: null,
  attacker: false,
  smart: false,
  auditor: { checkpoints: [], receipts: [] },
  result: null,
};

// Values stay text so codes such as "00100" keep their zeros; SQLite's column
// affinity still turns "5" into 5 for INTEGER columns.
const parseValue = (text) => (text.trim() === '' ? null : text.trim());
const safeParse = (json) => {
  try {
    return JSON.parse(json);
  } catch {
    return null;
  }
};
const qid = (id) => '"' + String(id).replace(/"/g, '""') + '"';

// Synthetic surgical case logs: no real patients, surgeons or hospitals.
// Procedure names are our own short labels for the CPT codes.
const CASE_COLUMNS = ['case_date', 'procedure_time', 'hospital', 'surgeon', 'cpt_code', 'procedure', 'assist', 'status'];
const SEED_CASES = [
  ['2026-11-03', '08:15', 'Riverside General', 'Dr. R. Okafor', '47562', 'Laparoscopic cholecystectomy', 'no', 'verified'],
  ['2026-11-05', '10:40', 'Riverside General', 'Dr. R. Okafor', '44970', 'Laparoscopic appendectomy', 'yes', 'verified'],
  ['2026-11-09', '13:25', 'Northlake Medical Center', 'Dr. R. Okafor', '49505', 'Open inguinal hernia repair', 'no', 'submitted'],
];
const INSERT_CASE = `INSERT INTO case_logs (${CASE_COLUMNS.join(', ')}) VALUES (${CASE_COLUMNS.map(() => '?').join(', ')})`;

function seed() {
  const { be } = state;
  be.run(`CREATE TABLE case_logs (
    id INTEGER PRIMARY KEY, case_date TEXT NOT NULL, procedure_time TEXT NOT NULL, hospital TEXT NOT NULL,
    surgeon TEXT NOT NULL, cpt_code TEXT NOT NULL, procedure TEXT,
    assist TEXT NOT NULL DEFAULT 'no' CHECK (assist IN ('yes', 'no')), status TEXT NOT NULL DEFAULT 'submitted')`);
  for (const row of SEED_CASES) be.run(INSERT_CASE, row);
  state.table = 'case_logs';
}

// ---------- generate records on the fly ----------
const GEN = {
  hospitals: ['Riverside General', 'Northlake Medical Center', 'St. Brendan Hospital'],
  surgeons: ['Dr. R. Okafor', 'Dr. L. Brandt', 'Dr. A. Mehta'],
  cpt: [
    ['47562', 'Laparoscopic cholecystectomy'], ['44970', 'Laparoscopic appendectomy'],
    ['49505', 'Open inguinal hernia repair'], ['49650', 'Laparoscopic inguinal hernia repair'],
    ['44140', 'Partial colectomy'], ['60240', 'Total thyroidectomy'], ['19301', 'Partial mastectomy'],
    ['43644', 'Laparoscopic gastric bypass'], ['44950', 'Open appendectomy'], ['47600', 'Open cholecystectomy'],
  ],
};
function generateCases(count) {
  const { be } = state;
  if (!be.tables().includes('case_logs')) throw new Error('Table case_logs does not exist. Reset the demo first.');
  const pick = (list) => list[Math.floor(Math.random() * list.length)];
  const pad = (n) => String(n).padStart(2, '0');
  be.run('BEGIN');
  try {
    for (let i = 0; i < count; i++) {
      const [code, name] = pick(GEN.cpt);
      const date = `2026-12-${pad(1 + Math.floor(Math.random() * 12))}`;
      const time = `${pad(7 + Math.floor(Math.random() * 10))}:${pad(5 * Math.floor(Math.random() * 12))}`;
      be.run(INSERT_CASE, [date, time, pick(GEN.hospitals), pick(GEN.surgeons), code, name,
        Math.random() < 0.4 ? 'yes' : 'no', Math.random() < 0.6 ? 'verified' : 'submitted']);
    }
    be.run('COMMIT');
  } catch (err) {
    be.run('ROLLBACK');
    throw err;
  }
  state.table = 'case_logs';
}

// ---------- import (CSV or JSON) ----------
function parseCsv(text) {
  const rows = [];
  let row = [], cell = '', quoted = false;
  for (let i = 0; i < text.length; i++) {
    const ch = text[i];
    if (quoted) {
      if (ch === '"' && text[i + 1] === '"') { cell += '"'; i++; }
      else if (ch === '"') quoted = false;
      else cell += ch;
    } else if (ch === '"') quoted = true;
    else if (ch === ',' || ch === ';' || ch === '\t') { row.push(cell); cell = ''; }
    else if (ch === '\n' || ch === '\r') {
      if (ch === '\r' && text[i + 1] === '\n') i++;
      row.push(cell); cell = '';
      if (row.some((c) => c.trim() !== '')) rows.push(row);
      row = [];
    } else cell += ch;
  }
  row.push(cell);
  if (row.some((c) => c.trim() !== '')) rows.push(row);
  if (rows.length < 1) throw new Error('The file is empty.');
  const header = rows[0].map((h) => h.replace(/^\uFEFF/, '').trim());
  return rows.slice(1).map((r) => Object.fromEntries(header.map((h, i) => [h, r[i] ?? ''])));
}

// Rows go into the open table when its columns cover the file's headers
// (so a case-log export lands in case_logs); otherwise a new table is created
// from the headers and tracked automatically.
function importRecords(name, text) {
  const { be } = state;
  let records = /^\s*[\[{]/.test(text) ? JSON.parse(text) : parseCsv(text);
  if (!Array.isArray(records)) records = records.records || records.cases || records.rows || [records];
  records = records.filter((r) => r && typeof r === 'object');
  if (!records.length) throw new Error('No records found in ' + name);
  const headers = [...new Set(records.flatMap((r) => Object.keys(r)))].filter((h) => h !== '');
  const fits = (t) => {
    const cols = be.columns(t).map((c) => c.name);
    return headers.every((h) => cols.includes(h));
  };
  let target = [state.table, ...be.tables()].find((t) => t && fits(t));
  if (!target) {
    target = name.replace(/\.[^.]*$/, '').replace(/\W+/g, '_').replace(/^(\d)/, '_$1') || 'imported';
    be.run(`CREATE TABLE ${qid(target)} (${headers.map((h) => qid(h) + ' TEXT').join(', ')})`);
  }
  const sql = `INSERT INTO ${qid(target)} (${headers.map(qid).join(', ')}) VALUES (${headers.map(() => '?').join(', ')})`;
  const cell = (v) => (v == null || v === '' ? null : typeof v === 'object' ? JSON.stringify(v) : v);
  be.run('BEGIN');
  try {
    for (const r of records) be.run(sql, headers.map((h) => cell(r[h])));
    be.run('COMMIT');
  } catch (err) {
    be.run('ROLLBACK');
    throw err;
  }
  state.table = target;
  return `Imported ${records.length} ${records.length === 1 ? 'record' : 'records'} from ${name} into ${target}.`;
}

async function importFiles(files) {
  const notes = [];
  let failed = false;
  for (const file of files) {
    try {
      notes.push(importRecords(file.name, await file.text()));
    } catch (err) {
      failed = true;
      notes.push(`${file.name}: ${err.message || err}`);
    }
  }
  refresh();
  setSqlOut(notes.join('\n'), failed);
}

function refresh() {
  state.result = state.be.verify(state.auditor);
  if (state.selected != null && !state.result.entries.some((e) => e.seq === state.selected)) state.selected = null;
  renderBanner();
  renderApp();
  renderLedger();
  renderTree();
  renderAuditor();
}

function act(fn) {
  try {
    fn();
    setSqlOut('');
  } catch (err) {
    setSqlOut(String(err.message || err), true);
  }
  refresh();
}

function setSqlOut(text, isError = false) {
  const out = $('#sqlOut');
  out.textContent = text;
  out.classList.toggle('err', isError);
}

// ---------- banner ----------
function renderBanner() {
  const r = state.result;
  const el = $('#banner');
  const n = r.entries.length;
  if (r.ok) {
    el.className = 'ok';
    const note = state.auditor.checkpoints.length
      ? ''
      : ' <span class="note">No checkpoint published yet, so a full rewrite of the ledger would go unnoticed.</span>';
    el.innerHTML = `Verified: ${n} ${n === 1 ? 'entry' : 'entries'}, root <span class="mono">${short(r.root, 12)}…</span>${note}`;
  } else {
    el.className = 'bad';
    el.innerHTML = `Tampering detected<ul>${r.problems.map((p) => `<li>${esc(p)}</li>`).join('')}</ul>`;
  }
}

// ---------- application tables ----------
function renderApp() {
  const { be } = state;
  const tables = be.tables();
  if (!tables.includes(state.table)) state.table = tables[0] || null;
  $('#tabs').innerHTML = tables
    .map((t) => `<button data-table="${esc(t)}" class="${t === state.table ? 'on' : ''}">${esc(t)}</button>`)
    .join('');
  const grid = $('#grid');
  if (!state.table) {
    grid.innerHTML = '<p class="empty">No tables yet. Create one with the SQL box below.</p>';
    return;
  }
  const { columns, values } = be.rows(state.table);
  const cols = be.columns(state.table).map((c) => c.name);
  const head = `<tr>${cols.map((c) => `<th>${esc(c)}</th>`).join('')}<th></th></tr>`;
  const body = values
    .map((row) => {
      const rowid = row[0];
      const cells = cols
        .map((c) => {
          const v = row[columns.indexOf(c)];
          return `<td><input data-rowid="${rowid}" data-col="${esc(c)}" value="${esc(v)}" data-orig="${esc(v)}"></td>`;
        })
        .join('');
      return `<tr data-rowid="${rowid}">${cells}<td><button class="small danger" data-delrow="${rowid}">Delete</button></td></tr>`;
    })
    .join('');
  const foot = `<tr>${cols
    .map((c) => `<td><input data-new="${esc(c)}" placeholder="${esc(c)}"></td>`)
    .join('')}<td><button class="small primary" id="addRow">Add</button></td></tr>`;
  grid.innerHTML = `<table><thead>${head}</thead><tbody>${body}</tbody><tfoot>${foot}</tfoot></table>`;
}

// ---------- ledger ----------
function summarize(e) {
  const o = e.old ? safeParse(e.old) : null;
  const n = e.new ? safeParse(e.new) : null;
  const fmt = (obj) =>
    obj && typeof obj === 'object'
      ? Object.entries(obj)
          .map(([k, v]) => `${k}: ${v}`)
          .join(', ')
      : '(unreadable)';
  if (e.op === 'I') return fmt(n);
  if (e.op === 'D') return 'removed ' + fmt(o);
  if (!o || !n) return '(unreadable)';
  const changed = Object.keys(n).filter((k) => o[k] !== n[k]);
  return changed.length ? changed.map((k) => `${k}: ${o[k]} → ${n[k]}`).join(', ') : 'no change';
}

function renderLedger() {
  const r = state.result;
  const bad = new Set(r.bad);
  const rows = r.entries
    .map((e, i) => {
      const field = e.new != null ? 'new' : 'old';
      const change = state.attacker
        ? `<input class="tamper" data-seq="${e.seq}" data-field="${field}" value="${esc(e[field])}" spellcheck="false">`
        : esc(summarize(e));
      const action = state.attacker
        ? `<button class="small danger" data-delentry="${e.seq}">Delete</button>`
        : `<button class="small" data-receipt="${e.seq}">Save receipt</button>`;
      const cls = [bad.has(i) ? 'bad' : '', e.seq === state.selected ? 'sel' : ''].join(' ');
      return `<tr class="${cls}" data-seq="${e.seq}">
        <td class="mono">${e.seq}</td>
        <td class="mono">${esc(e.ts.slice(11, 19))}</td>
        <td><span class="op ${e.op}">${e.op}</span></td>
        <td>${esc(e.tbl)}</td>
        <td class="mono">${esc(e.row_key)}</td>
        <td class="change" title="${state.attacker ? '' : esc(summarize(e))}">${change}</td>
        <td class="mono" title="${e.hash}">${short(e.hash)}</td>
        <td>${action}</td></tr>`;
    })
    .join('');
  $('#ledgerTable tbody').innerHTML = rows || '<tr><td colspan="8" class="empty">No entries yet.</td></tr>';
}

// ---------- tree ----------
function renderTree() {
  const r = state.result;
  const wrap = $('#treeWrap');
  const n = r.leaves.length;
  if (!r.tree) {
    wrap.innerHTML = '<p class="empty">The tree appears with the first ledger entry.</p>';
    $('#proof').innerHTML = '';
    return;
  }
  const bad = new Set(r.bad);
  const sel = state.selected == null ? -1 : r.entries.findIndex((e) => e.seq === state.selected);
  const rootDistrusted = !r.ok;

  const CW = n <= 8 ? 84 : n <= 16 ? 62 : n <= 28 ? 46 : 30;
  const chars = n <= 8 ? 8 : n <= 16 ? 6 : n <= 28 ? 4 : 0;
  const NW = CW - 10;
  const NH = 24;
  const RH = 54;
  const height = (node) => (node.left ? 1 + Math.max(height(node.left), height(node.right)) : 0);
  const H = height(r.tree);
  const top = 26;
  const pos = (node) => ({ x: ((node.lo + node.hi) / 2) * CW, y: top + (H - height(node)) * RH });
  const has = (node, i) => i >= node.lo && i < node.hi;
  const hasBad = (node) => [...bad].some((i) => has(node, i));

  let edges = '';
  let nodes = '';
  (function draw(node, isSibling) {
    const p = pos(node);
    const onPath = sel >= 0 && has(node, sel);
    const isBad = hasBad(node) || (node === r.tree && rootDistrusted);
    const cls = ['n', isBad ? 'bad' : onPath ? 'path' : isSibling ? 'sib' : ''].join(' ');
    nodes += `<g class="${cls}"><title>${node.hash}</title>
      <rect x="${p.x - NW / 2}" y="${p.y}" width="${NW}" height="${NH}" rx="5"></rect>
      ${chars ? `<text x="${p.x}" y="${p.y + NH / 2}">${node.hash.slice(0, chars)}</text>` : ''}</g>`;
    if (!node.left) {
      if (n <= 28) nodes += `<text class="leaflabel" x="${p.x}" y="${p.y + NH + 14}">#${r.entries[node.lo].seq}</text>`;
      return;
    }
    for (const child of [node.left, node.right]) {
      const c = pos(child);
      const childBad = hasBad(child);
      const childPath = sel >= 0 && has(child, sel);
      edges += `<line class="edge ${childBad ? 'bad' : childPath ? 'path' : ''}" x1="${p.x}" y1="${p.y + NH}" x2="${c.x}" y2="${c.y}"></line>`;
      draw(child, onPath && !childPath);
    }
  })(r.tree, false);

  const W = n * CW;
  const svgH = top + H * RH + NH + 22;
  const rp = pos(r.tree);
  wrap.innerHTML = `<svg width="${W}" height="${svgH}" viewBox="0 0 ${W} ${svgH}" role="img" aria-label="Merkle tree with ${n} leaves">
    <text class="rootlabel" x="${rp.x}" y="14">root</text>${edges}${nodes}</svg>`;

  renderProof(sel);
}

function renderProof(index) {
  const el = $('#proof');
  const r = state.result;
  if (index < 0) {
    el.innerHTML = '<p class="empty">Click a ledger entry to see the proof that it belongs to this tree.</p>';
    return;
  }
  const p = state.be.proof(r.entries[index].seq);
  const rebuilt = rootFromProof(p.index, p.size, p.leaf, p.proof);
  const ok = rebuilt === r.root;
  el.innerHTML = `<strong>Proof for entry #${p.seq}:</strong> ${p.proof.length} ${
    p.proof.length === 1 ? 'hash' : 'hashes'
  } instead of all ${p.size} entries.
    <div class="hashes">${p.proof.map((h, i) => `${i + 1}. ${h}`).join('<br>') || '(single entry: the leaf is the root)'}</div>
    Root rebuilt from the entry and these hashes: <span class="mono">${short(rebuilt, 12)}…</span>
    <span class="tag ${ok ? 'ok' : 'bad'}">${ok ? 'matches the root' : 'does NOT match'}</span>`;
}

// ---------- auditor ----------
function renderAuditor() {
  const r = state.result;
  $('#checkpoints').innerHTML = r.checkpoints.length
    ? r.checkpoints
        .map(
          (c) => `<li class="${c.ok ? '' : 'bad'}"><span class="tag ${c.ok ? 'ok' : 'bad'}">${c.ok ? 'OK' : 'MISMATCH'}</span>
            Checkpoint at ${c.size} ${c.size === 1 ? 'entry' : 'entries'}
            <span class="mono" title="${c.root}">${short(c.root, 16)}…</span></li>`,
        )
        .join('')
    : '<li class="empty" style="border:none;padding:0">No checkpoints yet.</li>';
  const label = { ok: 'OK', altered: 'ALTERED', history: 'HISTORY CHANGED' };
  $('#receipts').innerHTML = r.receipts.length
    ? r.receipts
        .map(
          (c) => `<li class="${c.status === 'ok' ? '' : 'bad'}"><span class="tag ${c.status === 'ok' ? 'ok' : 'bad'}">${label[c.status]}</span>
            Receipt for entry #${c.seq}: ${c.proof.length} proof ${c.proof.length === 1 ? 'hash' : 'hashes'}, tree of ${c.size}
            <span class="mono" title="${c.leaf}">${short(c.leaf, 12)}…</span></li>`,
        )
        .join('')
    : '<li class="empty" style="border:none;padding:0">No receipts yet.</li>';
}

// ---------- events ----------
function wire() {
  const { be } = state;

  $('#tabs').addEventListener('click', (ev) => {
    const t = ev.target.dataset.table;
    if (t) {
      state.table = t;
      refresh();
    }
  });

  const grid = $('#grid');
  grid.addEventListener('change', (ev) => {
    const input = ev.target;
    if (!input.dataset.rowid) return;
    if (input.value === input.dataset.orig) return;
    act(() =>
      be.run(`UPDATE ${qid(state.table)} SET ${qid(input.dataset.col)} = ? WHERE rowid = ?`, [
        parseValue(input.value),
        Number(input.dataset.rowid),
      ]),
    );
  });
  const addRow = () => {
    const inputs = [...grid.querySelectorAll('input[data-new]')];
    const filled = inputs.filter((i) => i.value.trim() !== '');
    if (!filled.length) return;
    act(() =>
      be.run(
        `INSERT INTO ${qid(state.table)} (${filled.map((i) => qid(i.dataset.new)).join(', ')}) VALUES (${filled
          .map(() => '?')
          .join(', ')})`,
        filled.map((i) => parseValue(i.value)),
      ),
    );
  };
  grid.addEventListener('click', (ev) => {
    if (ev.target.id === 'addRow') addRow();
    const del = ev.target.dataset.delrow;
    if (del) act(() => be.run(`DELETE FROM ${qid(state.table)} WHERE rowid = ?`, [Number(del)]));
  });
  grid.addEventListener('keydown', (ev) => {
    if (ev.key === 'Enter' && ev.target.dataset.new) addRow();
  });

  // Drop a CSV or JSON file anywhere on the application panel to import it.
  const panel = $('#appPanel');
  const hasFiles = (ev) => [...(ev.dataTransfer?.types || [])].includes('Files');
  panel.addEventListener('dragover', (ev) => {
    if (!hasFiles(ev)) return;
    ev.preventDefault();
    panel.classList.add('drop');
  });
  panel.addEventListener('dragleave', (ev) => {
    if (!panel.contains(ev.relatedTarget)) panel.classList.remove('drop');
  });
  panel.addEventListener('drop', (ev) => {
    if (!hasFiles(ev)) return;
    ev.preventDefault();
    panel.classList.remove('drop');
    importFiles([...ev.dataTransfer.files]);
  });
  window.addEventListener('dragover', (ev) => hasFiles(ev) && ev.preventDefault());
  window.addEventListener('drop', (ev) => hasFiles(ev) && ev.preventDefault());
  $('#file').addEventListener('change', (ev) => {
    importFiles([...ev.target.files]);
    ev.target.value = '';
  });
  $('#generate').addEventListener('click', () => act(() => generateCases(10)));
  $('#loadSample').addEventListener('click', async () => {
    const res = await fetch('sample_case_logs.csv');
    importFiles([new File([await res.text()], 'sample_case_logs.csv')]);
  });

  $('#runSql').addEventListener('click', runSql);
  $('#sql').addEventListener('keydown', (ev) => {
    if (ev.key === 'Enter') runSql();
  });

  const ledger = $('#ledgerTable');
  ledger.addEventListener('click', (ev) => {
    const receipt = ev.target.dataset.receipt;
    const del = ev.target.dataset.delentry;
    if (receipt) {
      const p = be.proof(Number(receipt));
      if (p && !state.auditor.receipts.some((x) => x.seq === p.seq && x.size === p.size)) state.auditor.receipts.push(p);
      refresh();
      return;
    }
    if (del) {
      act(() => be.attacker.remove(Number(del)));
      return;
    }
    if (ev.target.tagName === 'INPUT') return;
    const tr = ev.target.closest('tr[data-seq]');
    if (tr) {
      const seq = Number(tr.dataset.seq);
      state.selected = state.selected === seq ? null : seq;
      refresh();
    }
  });
  ledger.addEventListener('change', (ev) => {
    const input = ev.target;
    if (!input.classList.contains('tamper')) return;
    act(() => be.attacker.edit(Number(input.dataset.seq), input.dataset.field, input.value, state.smart));
  });

  $('#checkpoint').addEventListener('click', () => {
    const r = state.result;
    if (!r.entries.length) return;
    if (!state.auditor.checkpoints.some((c) => c.size === r.leaves.length && c.root === r.root)) {
      state.auditor.checkpoints.push({ size: r.leaves.length, root: r.root });
    }
    refresh();
  });

  $('#attacker').addEventListener('change', (ev) => {
    state.attacker = ev.target.checked;
    document.body.classList.toggle('attacker', state.attacker);
    refresh();
  });
  $('#smart').addEventListener('change', (ev) => {
    state.smart = ev.target.checked;
  });

  $('#reset').addEventListener('click', () => {
    be.reset();
    state.auditor = { checkpoints: [], receipts: [] };
    state.selected = null;
    seed();
    setSqlOut('');
    refresh();
  });
}

function runSql() {
  const sql = $('#sql').value.trim();
  if (!sql) return;
  try {
    const res = state.be.run(sql);
    const last = res[res.length - 1];
    setSqlOut(
      last ? [last.columns.join(' | '), ...last.values.slice(0, 50).map((v) => v.join(' | '))].join('\n') : 'ok',
    );
  } catch (err) {
    setSqlOut(String(err.message || err), true);
  }
  refresh();
}

// Exposed for driving the demo from the console and for automated checks.
window.demo = { state, refresh, importRecords, importFiles, generateCases };

(async function main() {
  try {
    state.be = await createBackend(window.initSqlJs, 'vendor/');
    $('#backendKind').textContent = `backend: ${state.be.kind} · SQLite ${state.be.sqliteVersion()}`;
    seed();
    wire();
    refresh();
  } catch (err) {
    const el = $('#banner');
    el.className = 'bad';
    el.textContent = 'Failed to start: ' + (err.message || err);
    throw err;
  }
})();
