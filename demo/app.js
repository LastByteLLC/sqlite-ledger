import { createBackend } from './backend.js';
import { short } from './merkle.js';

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
// from the headers, through ledger_exec, and tracked.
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
    // The ledger tracks only tables with a PRIMARY KEY.
    const id = headers.includes('id') ? [] : ['id INTEGER PRIMARY KEY'];
    be.run(`CREATE TABLE ${qid(target)} (${[...id, ...headers.map((h) => qid(h) + (h === 'id' ? ' PRIMARY KEY' : ' TEXT'))].join(', ')})`);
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

const problemText = (p) => `${p.check}${p.seq != null ? ` (entry #${p.seq})` : ''}: ${p.detail}`;

// ---------- banner ----------
function renderBanner() {
  const r = state.result;
  const el = $('#banner');
  const n = r.entries.length;
  if (r.ok) {
    el.className = 'ok';
    const note = state.auditor.checkpoints.length
      ? ''
      : ' <span class="note">No checkpoint published yet, so a careful rewrite of the ledger would go unnoticed.</span>';
    el.innerHTML = `ledger_check() passed: ${n} ${n === 1 ? 'entry' : 'entries'}, ${r.peaks.length} ${
      r.peaks.length === 1 ? 'peak' : 'peaks'
    }.${note}`;
  } else {
    el.className = 'bad';
    el.innerHTML = `Tampering detected<ul>${r.problems.map((p) => `<li>${esc(problemText(p))}</li>`).join('')}</ul>`;
  }
}

// ---------- application tables ----------
function renderApp() {
  const { be } = state;
  const tables = be.tables();
  const tracked = new Set(be.tracked());
  if (!tables.includes(state.table)) state.table = tables[0] || null;
  $('#tabs').innerHTML = tables
    .map(
      (t) =>
        `<button data-table="${esc(t)}" class="${t === state.table ? 'on' : ''}">${esc(t)}${
          tracked.has(t) ? '' : ' (not tracked)'
        }</button>`,
    )
    .join('');
  const grid = $('#grid');
  if (!state.table) {
    grid.innerHTML = '<p class="empty">No tables yet. Create one with the SQL box below.</p>';
    return;
  }
  const { columns, values } = be.rows(state.table);
  const info = be.columns(state.table);
  const cols = info.map((c) => c.name);
  // Rows ledger_check found to differ from the log, matched by primary key.
  const pk = info.filter((c) => c.pk > 0).sort((a, b) => a.pk - b.pk).map((c) => columns.indexOf(c.name));
  const badKeys = new Set((state.result.badRows[state.table] || []).map((k) => k.replace(/'/g, '"')));
  const isBad = (row) => pk.length > 0 && badKeys.has(JSON.stringify(pk.map((i) => row[i])));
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
      return `<tr data-rowid="${rowid}" class="${isBad(row) ? 'bad' : ''}">${cells}<td><button class="small danger" data-delrow="${rowid}">Delete</button></td></tr>`;
    })
    .join('');
  const foot = `<tr>${cols
    .map((c) => `<td><input data-new="${esc(c)}" placeholder="${esc(c)}"></td>`)
    .join('')}<td><button class="small primary" id="addRow">Add</button></td></tr>`;
  grid.innerHTML = `<table><thead>${head}</thead><tbody>${body}</tbody><tfoot>${foot}</tfoot></table>`;
}

// ---------- ledger ----------
const OPS = { insert: 'I', update: 'U', delete: 'D', txn: 'T', track: 'K', schema: 'S', init: 'L', untrack: 'K', rewind: 'R', erase: 'E' };
const fmtObj = (obj) =>
  obj && typeof obj === 'object' ? Object.entries(obj).map(([k, v]) => `${k}: ${v}`).join(', ') : '(unreadable)';

function summarize(e) {
  const o = e.old ? safeParse(e.old) : null;
  const n = e.new ? safeParse(e.new) : null;
  switch (e.type) {
    case 'insert':
      return fmtObj(n);
    case 'delete':
      return 'removed ' + fmtObj(o);
    case 'update':
      return o && n ? Object.keys(n).map((k) => `${k}: ${o[k]} → ${n[k]}`).join(', ') : '(unreadable)';
    case 'txn':
      return 'transaction begins, ' + new Date(e.json[1]).toISOString().replace('T', ' ').slice(0, 23);
    case 'init':
      return 'ledger created ' + JSON.stringify(e.json[2]);
    case 'track':
      return e.json[3] ?? `tracking ${e.json[2]}`;
    case 'schema':
      return e.json[1];
    default:
      return e.json ? JSON.stringify(e.json) : '(entry cannot be decoded)';
  }
}

function renderLedger() {
  const r = state.result;
  const bad = new Set(r.problems.map((p) => p.seq).filter((s) => s != null));
  const leaves = r.mmr.nodes.filter((n) => !n.left);
  const rows = r.entries
    .map((e, i) => {
      const change = state.attacker
        ? `<input class="tamper" data-seq="${e.seq}" value="${esc(JSON.stringify(e.json))}" spellcheck="false">`
        : esc(summarize(e));
      const action = state.attacker
        ? `<button class="small danger" data-delentry="${e.seq}">Delete</button>`
        : `<button class="small" data-receipt="${e.seq}">Save receipt</button>`;
      const cls = [bad.has(e.seq) ? 'bad' : '', e.seq === state.selected ? 'sel' : ''].join(' ');
      const time = e.ts ? new Date(e.ts).toISOString().slice(11, 19) : '';
      return `<tr class="${cls}" data-seq="${e.seq}">
        <td class="mono">${e.seq}</td>
        <td class="mono">${esc(time)}</td>
        <td><span class="op ${OPS[e.type] || ''}" title="${esc(e.type)}">${OPS[e.type] || '?'}</span></td>
        <td>${esc(e.tbl ?? '')}</td>
        <td class="mono">${esc(e.key ?? '')}</td>
        <td class="change" title="${state.attacker ? '' : esc(summarize(e))}">${change}</td>
        <td class="mono" title="${leaves[i].hash}">${short(leaves[i].hash)}</td>
        <td>${action}</td></tr>`;
    })
    .join('');
  $('#ledgerTable tbody').innerHTML = rows || '<tr><td colspan="8" class="empty">No entries yet.</td></tr>';
}

// ---------- tree (an MMR: a row of perfect trees, one per peak) ----------
function renderTree() {
  const r = state.result;
  const wrap = $('#treeWrap');
  const { nodes, peaks } = r.mmr;
  const n = r.entries.length;
  if (!n) {
    wrap.innerHTML = '<p class="empty">The tree appears with the first ledger entry.</p>';
    $('#peaks').innerHTML = '';
    $('#proof').innerHTML = '';
    return;
  }
  const badSeq = new Set(r.problems.map((p) => p.seq).filter((s) => s != null));
  const sel = state.selected == null ? -1 : r.entries.findIndex((e) => e.seq === state.selected);
  const proof = sel >= 0 ? state.be.proof(state.selected) : null;
  const proofHashes = new Set(proof ? proof.proof : []);

  const CW = n <= 8 ? 84 : n <= 16 ? 62 : n <= 32 ? 40 : n <= 64 ? 24 : 14;
  const chars = n <= 8 ? 8 : n <= 16 ? 6 : n <= 32 ? 4 : 0;
  const NW = Math.max(CW - 8, 8);
  const NH = chars ? 22 : 12;
  const RH = chars ? 50 : 30;
  const H = Math.max(...peaks.map((p) => p.height));
  const top = 24;
  const pos = (node) => ({ x: ((node.lo + node.hi) / 2) * CW, y: top + (H - node.height) * RH });
  const onPath = (node) => sel >= node.lo && sel < node.hi;
  const peakSet = new Set(peaks);

  let edges = '';
  let svgNodes = '';
  for (const node of nodes) {
    const p = pos(node);
    const leafBad = !node.left && badSeq.has(r.entries[node.lo].seq);
    const cls = node.bad || leafBad ? 'bad' : onPath(node) ? 'path' : proofHashes.has(node.hash) ? 'sib' : '';
    svgNodes += `<g class="n ${cls}${peakSet.has(node) ? ' peak' : ''}"><title>node ${node.index}${peakSet.has(node) ? ' (peak)' : ''}: ${node.hash ?? 'missing'}</title>
      <rect x="${p.x - NW / 2}" y="${p.y}" width="${NW}" height="${NH}" rx="4"></rect>
      ${chars ? `<text x="${p.x}" y="${p.y + NH / 2}">${(node.hash ?? '----').slice(0, chars)}</text>` : ''}</g>`;
    if (!node.left) {
      if (n <= 32) svgNodes += `<text class="leaflabel" x="${p.x}" y="${p.y + NH + 13}">#${r.entries[node.lo].seq}</text>`;
      continue;
    }
    for (const child of [node.left, node.right]) {
      const c = pos(child);
      const ecls = child.bad || node.bad ? 'bad' : onPath(child) ? 'path' : '';
      edges += `<line class="edge ${ecls}" x1="${p.x}" y1="${p.y + NH}" x2="${c.x}" y2="${c.y}"></line>`;
    }
  }
  const W = n * CW;
  const svgH = top + H * RH + NH + 20;
  const labels = peaks.map((p) => `<text class="rootlabel" x="${pos(p).x}" y="${pos(p).y - 7}">peak</text>`).join('');
  wrap.innerHTML = `<svg width="${W}" height="${svgH}" viewBox="0 0 ${W} ${svgH}" role="img" aria-label="Merkle mountain range with ${n} leaves">
    ${labels}${edges}${svgNodes}</svg>`;

  $('#peaks').innerHTML = `<strong>ledger_peaks()</strong>, the commitment (${r.size} leaves):
    <div class="hashes">${r.peaks.map((h, i) => `${i + 1}. ${h}`).join('<br>')}</div>`;
  renderProof(proof);
}

function renderProof(p) {
  const el = $('#proof');
  if (!p) {
    el.innerHTML = '<p class="empty">Click a ledger entry to see the proof that it belongs to this tree.</p>';
    return;
  }
  el.innerHTML = `<strong>ledger_prove(${p.seq}, ${p.size}):</strong> ${p.proof.length} ${
    p.proof.length === 1 ? 'hash' : 'hashes'
  } instead of all ${p.size} entries.
    <div class="hashes">${p.proof.map((h, i) => `${i + 1}. ${h}`).join('<br>') || '(none: the entry is itself a peak)'}</div>
    ledger_verify_inclusion(entry, ${p.seq}, ${p.size}, proof, peaks):
    <span class="tag ${p.ok ? 'ok' : 'bad'}">${p.ok ? '1, the entry is in the tree' : '0, the proof does NOT check out'}</span>`;
}

// ---------- auditor ----------
function renderAuditor() {
  const r = state.result;
  $('#checkpoints').innerHTML = r.checkpoints.length
    ? r.checkpoints
        .map(
          (c) => `<li class="${c.ok ? '' : 'bad'}"><span class="tag ${c.ok ? 'ok' : 'bad'}">${c.ok ? 'OK' : 'MISMATCH'}</span>
            Checkpoint at ${c.size} ${c.size === 1 ? 'entry' : 'entries'}, ${c.peaks.length} ${c.peaks.length === 1 ? 'peak' : 'peaks'}
            <span class="mono" title="${c.peaks.join('\n')}">${short(c.peaks[0], 16)}…</span></li>`,
        )
        .join('')
    : '<li class="empty" style="border:none;padding:0">No checkpoints yet.</li>';
  const label = { ok: 'OK', altered: 'ALTERED', history: 'HISTORY CHANGED' };
  $('#receipts').innerHTML = r.receipts.length
    ? r.receipts
        .map(
          (c) => `<li class="${c.status === 'ok' ? '' : 'bad'}"><span class="tag ${c.status === 'ok' ? 'ok' : 'bad'}">${label[c.status]}</span>
            Receipt for entry #${c.seq}: ${c.proof.length} proof ${c.proof.length === 1 ? 'hash' : 'hashes'}, ledger of ${c.size}
            <span class="mono" title="${c.entry}">${short(c.entry, 12)}…</span></li>`,
        )
        .join('')
    : '<li class="empty" style="border:none;padding:0">No receipts yet.</li>';
}

// ---------- events ----------
function wire() {
  const { be } = state;

  $('#tabs').addEventListener('click', (ev) => {
    const t = ev.target.closest('[data-table]')?.dataset.table;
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
    const args = [state.table, Number(input.dataset.rowid), input.dataset.col, parseValue(input.value)];
    act(() =>
      state.attacker
        ? be.attacker.editRow(...args)
        : be.run(`UPDATE ${qid(args[0])} SET ${qid(args[2])} = ? WHERE rowid = ?`, [args[3], args[1]]),
    );
  });
  const addRow = () => {
    const inputs = [...grid.querySelectorAll('input[data-new]')];
    const filled = inputs.filter((i) => i.value.trim() !== '');
    if (!filled.length) return;
    act(() =>
      (state.attacker ? be.attacker.sql : be.run)(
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
    if (del) act(() => (state.attacker ? be.attacker.sql : be.run)(`DELETE FROM ${qid(state.table)} WHERE rowid = ?`, [Number(del)]));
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
      if (!state.auditor.receipts.some((x) => x.seq === p.seq && x.size === p.size)) state.auditor.receipts.push(p);
      refresh();
      return;
    }
    if (del) {
      act(() => be.attacker.remove(Number(del), state.smart));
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
    act(() => be.attacker.editEntry(Number(input.dataset.seq), input.value, state.smart));
  });

  $('#checkpoint').addEventListener('click', () => {
    const r = state.result;
    if (!r.size) return;
    if (!state.auditor.checkpoints.some((c) => c.size === r.size)) {
      state.auditor.checkpoints.push({ size: r.size, peaks: r.peaks });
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
    const res = state.attacker ? state.be.attacker.sql(sql) : state.be.run(sql);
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
    $('#backendKind').textContent = `SQLite ${state.be.sqliteVersion()} · ledger ${state.be.ledgerVersion()} (WebAssembly)`;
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
