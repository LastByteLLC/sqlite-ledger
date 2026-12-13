import { createBackend } from './backend.js';
import { short, walkPath } from './merkle.js';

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
  files: [],
  log: [],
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
  be.run('BEGIN');
  for (const row of SEED_CASES) be.run(INSERT_CASE, row);
  be.run('COMMIT');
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
  for (const file of files) {
    const text = await file.text();
    act(`Import ${file.name}`, () => showMsg(importRecords(file.name, text)));
  }
}


// ---------- actions, the activity log and the output area ----------
function refresh() {
  state.result = state.be.verify(state.auditor);
  if (state.selected != null && !state.result.entries.some((e) => e.seq === state.selected)) state.selected = null;
  renderBanner();
  renderApp();
  renderLedger();
  renderTree();
  renderAuditor();
}

// Runs one user action, then records what the ledger and the auditor say about the result.
function act(label, fn) {
  let error = null;
  showMsg('');
  try {
    fn();
  } catch (err) {
    error = String(err.message || err);
  }
  refresh();
  const r = state.result;
  const own = r.problems.filter((p) => p.check !== 'checkpoint' && p.check !== 'receipt').length;
  const outside = r.problems.length - own;
  let note;
  if (error) note = `refused: ${error}`;
  else if (r.ok) note = `ledger_check(): ok · ${r.size} entries`;
  else
    note = [own ? `ledger_check(): ${own} ${own === 1 ? 'problem' : 'problems'}` : 'ledger_check(): ok',
      outside ? `auditor: ${outside} mismatch${outside === 1 ? '' : 'es'}` : ''].filter(Boolean).join(' · ');
  state.log.unshift({ when: new Date().toTimeString().slice(0, 8), label, note, cls: error ? 'err' : r.ok ? '' : 'bad' });
  if (error) showMsg(error, true);
  renderLog();
}

function renderLog() {
  $('#log').innerHTML = state.log
    .slice(0, 60)
    .map((l) => `<li class="${l.cls}"><span class="when">${l.when}</span><b>${esc(l.label)}</b><br>${esc(l.note)}</li>`)
    .join('');
}

const showMsg = (text, isError = false) => {
  $('#out').innerHTML = `<p class="msg ${isError ? 'err' : ''}">${esc(text)}</p>`;
};
const cellText = (v) => (v instanceof Uint8Array ? `x'${[...v.slice(0, 24)].map((b) => b.toString(16).padStart(2, '0')).join('')}${v.length > 24 ? '…' : ''}'` : v);
function showTable(caption, columns, values) {
  $('#out').innerHTML = `<table><caption>${esc(caption)}</caption><thead><tr>${columns.map((c) => `<th>${esc(c)}</th>`).join('')}</tr></thead>
    <tbody>${values.map((row) => `<tr>${row.map((v) => `<td>${esc(cellText(v))}</td>`).join('')}</tr>`).join('') ||
      `<tr><td colspan="${columns.length}" class="empty">no rows</td></tr>`}</tbody></table>`;
}

const problemText = (p) => `${p.check}${p.seq != null ? ` (entry #${p.seq})` : ''}: ${p.detail}`;
// "case_logs, key (3): the row differs from the log" names a row.
const problemRow = (p) => p.detail.match(/^(.+?), key \((.*?)\):/);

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
    return;
  }
  el.className = 'bad';
  el.innerHTML = `Tampering detected <span class="note">(click a problem to see it)</span><ul>${r.problems
    .map((p) => {
      const row = problemRow(p);
      const attr = p.seq != null ? `data-seq="${p.seq}"` : row ? `data-row="${esc(row[1])}"` : '';
      return `<li ${attr}>${esc(problemText(p))}</li>`;
    })
    .join('')}</ul>`;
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
  const toggle = $('#trackToggle');
  toggle.hidden = !state.table;
  toggle.textContent = tracked.has(state.table) ? `ledger_untrack('${state.table}')` : `ledger_track('${state.table}')`;
  const grid = $('#grid');
  if (!state.table) {
    grid.innerHTML = '<p class="empty">No tables yet. Create one with the SQL box below.</p>';
    return;
  }
  const erasable = isErasable();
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
      return `<tr data-rowid="${rowid}" class="${isBad(row) ? 'bad' : ''}">${cells}<td style="white-space:nowrap">
        <button class="small" data-history="${rowid}" title="ledger_history()">History</button>
        ${erasable ? `<button class="small" data-erase="${rowid}" title="ledger_erase()">Erase</button>` : ''}
        <button class="small danger" data-delrow="${rowid}">Delete</button></td></tr>`;
    })
    .join('');
  const foot = `<tr>${cols
    .map((c) => `<td><input data-new="${esc(c)}" placeholder="${esc(c)}"></td>`)
    .join('')}<td><button class="small primary" id="addRow">Add</button></td></tr>`;
  grid.innerHTML = `<table><thead>${head}</thead><tbody>${body}</tbody><tfoot>${foot}</tfoot></table>`;
}

const isErasable = () => {
  const init = state.result.entries[0]?.json;
  return !!init?.[2]?.find?.((o) => o[0] === 'erasable')?.[1];
};

// ---------- ledger ----------
const OPS = { insert: 'I', update: 'U', delete: 'D', txn: 'T', track: 'K', untrack: 'K', schema: 'S', init: 'L', rewind: 'R', erase: 'E', checkpoint: 'C' };
const fmtObj = (obj) =>
  obj && typeof obj === 'object' ? Object.entries(obj).map(([k, v]) => `${k}: ${v}`).join(', ') : '(unreadable)';

function summarize(e) {
  const o = e.old ? safeParse(e.old) : null;
  const n = e.new ? safeParse(e.new) : null;
  switch (e.type) {
    case 'insert':
      return n?.$erased ? '(values erased)' : fmtObj(n);
    case 'delete':
      return 'removed ' + (o?.$erased ? '(values erased)' : fmtObj(o));
    case 'update':
      return o?.$erased || n?.$erased ? '(values erased)' : o && n ? Object.keys(n).map((k) => `${k}: ${o[k]} → ${n[k]}`).join(', ') : '(unreadable)';
    case 'txn':
      return 'transaction begins, ' + new Date(e.json[1]).toISOString().replace('T', ' ').slice(0, 23);
    case 'init':
      return 'ledger created ' + JSON.stringify(e.json[2]);
    case 'track':
      return e.json[3] ?? `tracking ${e.json[2]}`;
    case 'untrack':
      return `stopped tracking table id ${e.json[1]}`;
    case 'schema':
      return e.json[1];
    case 'rewind':
      return `rewound to entry #${e.json[1]} (from ${e.json[2]} entries): ${e.json[4] ?? ''}`;
    case 'erase':
      return `erased the stored values of row ${JSON.stringify(e.json[2])} (table id ${e.json[1]}): ${e.json[3] ?? ''}`;
    case 'checkpoint':
      return 'receipt for a ledger_checkpoint() copy of the database';
    default:
      return e.json ? JSON.stringify(e.json) : '(entry cannot be decoded)';
  }
}

const flaggedSeqs = (r) => new Set(r.problems.map((p) => p.seq).filter((s) => s != null));

function renderLedger() {
  const r = state.result;
  const bad = flaggedSeqs(r);
  const leaves = r.mmr.nodes.filter((n) => !n.left);
  const rows = r.entries
    .map((e) => {
      const change = state.attacker
        ? `<input class="tamper" data-seq="${e.seq}" value="${esc(JSON.stringify(e.json))}" spellcheck="false">`
        : esc(summarize(e));
      const action = state.attacker
        ? `<button class="small danger" data-delentry="${e.seq}">Delete</button>`
        : `<button class="small" data-receipt="${e.seq}">Receipt</button> <button class="small" data-rewind="${e.seq}" title="ledger_rewind(${e.seq}, …)">Rewind here</button>`;
      const cls = [bad.has(e.seq) ? 'bad' : '', e.seq === state.selected ? 'sel' : ''].join(' ');
      const time = e.ts ? new Date(e.ts).toISOString().slice(11, 19) : '';
      return `<tr class="${cls}" data-seq="${e.seq}">
        <td class="mono">${e.seq}</td>
        <td class="mono">${esc(time)}</td>
        <td><span class="op ${OPS[e.type] || ''}" title="${esc(e.type)}">${OPS[e.type] || '?'}</span></td>
        <td>${esc(e.tbl ?? '')}</td>
        <td class="mono">${esc(e.key ?? '')}</td>
        <td class="change" title="${state.attacker ? '' : esc(summarize(e))}">${change}</td>
        <td class="mono" title="${leaves[e.seq].hash}">${short(leaves[e.seq].hash)}</td>
        <td style="white-space:nowrap">${action}</td></tr>`;
    })
    .join('');
  $('#ledgerTable tbody').innerHTML = rows || '<tr><td colspan="8" class="empty">No entries yet.</td></tr>';
}

// ---------- tree (an MMR: a row of perfect trees, one per peak) ----------
function renderTree() {
  const r = state.result;
  const wrap = $('#treeWrap');
  const { nodes, peaks } = r.mmr;
  const n = nodes.filter((x) => !x.left).length;
  if (!n) {
    wrap.innerHTML = '<p class="empty">The tree appears with the first ledger entry.</p>';
    $('#peaks').innerHTML = '';
    $('#proof').innerHTML = '';
    return;
  }
  const flagged = flaggedSeqs(r);
  const sel = state.selected ?? -1;
  let proof = null;
  let proofError = null;
  if (sel >= 0) {
    try {
      proof = state.be.proof(state.selected);
    } catch (err) {
      proofError = String(err.message || err);
    }
  }
  const proofHashes = new Set(proof ? proof.proof : []);

  // A node that doesn't match its children, or a flagged leaf, makes everything above it untrusted.
  const broken = (node) => node.bad || (!node.left && flagged.has(node.lo));
  const untrusted = new Set();
  for (const node of nodes) if (broken(node)) for (let p = node.parent; p; p = p.parent) untrusted.add(p);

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
    const cls = broken(node) ? 'bad' : onPath(node) ? 'path' : proofHashes.has(node.hash) ? 'sib' : untrusted.has(node) ? 'untrusted' : '';
    const leaf = node.left || !node.hash ? '' : `data-leaf="${node.lo}" style="cursor:pointer"`;
    svgNodes += `<g class="n ${cls}${peakSet.has(node) ? ' peak' : ''}" ${leaf}><title>node ${node.index}${
      peakSet.has(node) ? ' (peak)' : ''
    }${!node.left && !node.hash ? ' — entry missing' : node.bad ? ' — stored hash does not match its children' : ''}: ${node.hash ?? 'missing'}</title>
      <rect x="${p.x - NW / 2}" y="${p.y}" width="${NW}" height="${NH}" rx="4"></rect>
      ${chars ? `<text x="${p.x}" y="${p.y + NH / 2}">${(node.hash ?? '----').slice(0, chars)}</text>` : ''}</g>`;
    if (!node.left) {
      if (n <= 32) svgNodes += `<text class="leaflabel" x="${p.x}" y="${p.y + NH + 13}">#${node.lo}</text>`;
      continue;
    }
    for (const child of [node.left, node.right]) {
      const c = pos(child);
      const ecls = broken(child) || node.bad ? 'bad' : onPath(child) ? 'path' : '';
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
  renderProof(sel, proof, proofError);
}

// The proof as a verifier would check it, step by step, so a break shows where it is.
function renderProof(sel, p, error) {
  const el = $('#proof');
  const r = state.result;
  if (sel < 0) {
    el.innerHTML = '<p class="empty">Click a ledger entry or a leaf to see the proof that it belongs to this tree.</p>';
    return;
  }
  const seq = sel;
  const walk = walkPath(r.mmr, sel);
  const peakNo = r.mmr.peaks.indexOf(walk.peak);
  const peakOk = r.peaks[peakNo] === walk.value;
  const rows = walk.steps
    .map((s) => {
      if (s.what === 'leaf')
        return `<tr><td>leaf, node ${s.index}</td><td>H(0x00 ‖ pos ‖ H("") ‖ H(entry))</td><td>${short(s.value, 16)}</td><td></td><td></td></tr>`;
      const ok = !!s.value && s.value === s.stored;
      return `<tr class="${ok ? '' : 'bad'}"><td>${s.what}, node ${s.index}</td><td>H(pos ‖ running ‖ node ${s.sibling})</td>
        <td>${s.value ? short(s.value, 16) : 'can\'t compute'}</td><td>stored ${short(s.stored ?? 'missing', 16)}</td><td class="mark ${ok ? 'ok' : 'bad'}">${ok ? '✓' : '✗'}</td></tr>`;
    })
    .join('');
  const verdict = error
    ? `<span class="tag bad">ledger_prove failed: ${esc(error)}</span>`
    : `ledger_verify_inclusion(entry, ${p.seq}, ${p.size}, proof, peaks):
       <span class="tag ${p.ok ? 'ok' : 'bad'}">${p.ok ? '1, the entry is in the tree' : '0, the proof does NOT check out'}</span>`;
  el.innerHTML = `<strong>Proof for entry #${seq}</strong>${
    p ? `: ledger_prove(${p.seq}, ${p.size}) gives ${p.proof.length} ${p.proof.length === 1 ? 'hash' : 'hashes'} instead of all ${p.size} entries.` : ''
  }
    <table class="walk"><tbody>${rows}
      <tr class="${peakOk ? '' : 'bad'}"><td>vs ledger_peaks()[${peakNo}]</td><td></td><td>${short(walk.value, 16)}</td>
        <td>peak ${short(r.peaks[peakNo], 16)}</td><td class="mark ${peakOk ? 'ok' : 'bad'}">${peakOk ? '✓' : '✗'}</td></tr>
    </tbody></table>${verdict}`;
}

// ---------- auditor ----------
function peakCompare(c) {
  let now;
  try {
    now = state.be.peaksAt(c.size);
  } catch {
    return `<div class="peakcmp bad">the ledger no longer has ${c.size} entries</div>`;
  }
  let consistency = '';
  try {
    const cp = state.be.consistencyProof(c.size);
    consistency = `ledger_consistency(${cp.from}, ${cp.to}): ${cp.proof.length} ${cp.proof.length === 1 ? 'hash' : 'hashes'}`;
  } catch (err) {
    consistency = `ledger_consistency failed: ${err.message || err}`;
  }
  return `<div class="peakcmp">${c.peaks
    .map((h, i) => {
      const ok = now[i] === h;
      return `peak ${i + 1}: then ${short(h, 10)} · now ${short(now[i] ?? 'none', 10)} <span class="${ok ? 'ok' : 'bad'}">${ok ? '✓' : '✗'}</span>`;
    })
    .join('<br>')}<br>${esc(consistency)}</div>`;
}

function renderAuditor() {
  const r = state.result;
  const file = $('#checkpointFile');
  file.disabled = isErasable();
  file.title = file.disabled
    ? 'ledger_checkpoint is disabled for erasable ledgers: a copy would keep erased values'
    : 'ledger_checkpoint(path): a compact copy of the database plus a logged receipt';
  const files = state.files.map((f) => {
    let ok = false;
    try {
      ok = state.be.checkpointVerify(f.path);
    } catch {
      ok = false;
    }
    return `<li class="${ok ? '' : 'bad'}"><span class="tag ${ok ? 'ok' : 'bad'}">${ok ? 'FILE OK' : 'FILE MISMATCH'}</span>
      ${esc(f.path)}, receipt entry #${f.seq} · ledger_checkpoint_verify: ${ok ? 1 : 0}</li>`;
  });
  const cps = r.checkpoints.map(
    (c) => `<li class="${c.ok ? '' : 'bad'}"><span class="tag ${c.ok ? 'ok' : 'bad'}">${c.ok ? 'OK' : 'MISMATCH'}</span>
      Checkpoint at ${c.size} ${c.size === 1 ? 'entry' : 'entries'}${peakCompare(c)}</li>`,
  );
  $('#checkpoints').innerHTML =
    [...cps, ...files].join('') || '<li class="empty" style="border:none;padding:0">No checkpoints yet.</li>';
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

function publishCheckpoint() {
  const r = state.result;
  if (!r.size) throw new Error('the ledger is empty');
  if (!state.auditor.checkpoints.some((c) => c.size === r.size)) state.auditor.checkpoints.push({ size: r.size, peaks: r.peaks });
}

// ---------- one-click attacks ----------
function firstRow() {
  const t = state.table;
  const { values } = state.be.rows(t || '');
  if (!t || !values.length) throw new Error('no rows to attack; add one first');
  const cols = state.be.columns(t).filter((c) => !c.pk);
  return { t, rowid: values[0][0], col: cols.at(-1).name };
}
const lastOf = (type) => [...state.result.entries].reverse().find((e) => e.type === type);
function backdate(rebuild) {
  const txn = lastOf('txn');
  if (!txn) throw new Error('no transaction entry to rewrite');
  state.be.attacker.editEntry(txn.seq, JSON.stringify([8, txn.json[1] - 86400000]), rebuild);
}
const SCENARIOS = [
  ['Forge a row', 'Change a value in the table directly, with the triggers dropped, so the ledger never sees it.', () => {
    const { t, rowid, col } = firstRow();
    state.be.attacker.editRow(t, rowid, col, 'forged');
  }],
  ['Rewrite an entry', "Change a value inside a logged change. The tree's stored hashes no longer match.", () => {
    // An entry under a parent node, so the stored parent hash visibly stops matching.
    const r = state.result;
    const hasParent = (x) => r.mmr.nodes.find((n) => !n.left && n.lo === x.seq)?.parent;
    const e = [...r.entries].reverse().find((x) => x.type === 'insert' && Array.isArray(x.json?.[3]) && hasParent(x));
    if (!e) return backdate(false);
    const json = structuredClone(e.json);
    const i = json[3].findLastIndex((v) => typeof v === 'string');
    json[3][i] = 'forged';
    state.be.attacker.editEntry(e.seq, JSON.stringify(json), false);
  }],
  ['Backdate, then rebuild the tree', 'Move a transaction back a day and recompute every hash. ledger_check() passes; only an outside checkpoint notices.', () => backdate(true)],
  ['Cut off the latest entries', 'Delete the last three entries and rebuild the tree, as if they never happened.', () => {
    state.be.attacker.remove(Math.max(1, state.result.size - 3), true);
  }],
  ['Delete one entry', 'Remove an entry from the middle of the log without fixing anything up.', () => {
    state.be.attacker.remove(Math.floor(state.result.size / 2), false);
  }],
  ['Corrupt a tree node', 'Overwrite one stored interior hash in _ledger_mmr with zeros.', () => {
    const node = state.result.mmr.nodes.find((x) => x.left);
    if (!node) throw new Error('the tree has no interior nodes yet');
    state.be.attacker.corruptNode(node.index);
  }],
  ['Switch off logging', "Drop the table's tracking triggers, then change a row: nothing is logged.", () => {
    const { t, rowid, col } = firstRow();
    state.be.attacker.stripTriggers(t);
    state.be.run(`UPDATE ${qid(t)} SET ${qid(col)} = 'unlogged' WHERE rowid = ?`, [rowid]);
  }],
];

function runScenario(i) {
  const [title, , fn] = SCENARIOS[i];
  if (!state.auditor.checkpoints.length && state.result.size) act('Auditor publishes a checkpoint (before the attack)', publishCheckpoint);
  act(`Attack: ${title}`, fn);
}

// ---------- SQL snippets that exercise the extension ----------
const CHIPS = [
  'SELECT * FROM ledger_changes(0)',
  "SELECT * FROM ledger_history('case_logs', 1)",
  'SELECT ledger_size(), hex(ledger_peaks())',
  'SELECT value FROM json_each(ledger_check())',
  'SELECT hex(ledger_prove(3, ledger_size()))',
  'SELECT hex(ledger_consistency(1, ledger_size()))',
  'SELECT seq, ledger_entry_json(entry) FROM _ledger ORDER BY seq DESC LIMIT 10',
  "SELECT ledger_exec('ALTER TABLE case_logs ADD COLUMN notes TEXT')",
  'CREATE TABLE notes (id INTEGER PRIMARY KEY, body TEXT)',
  "UPDATE _ledger SET entry = x'00' WHERE seq = 1",
  'SELECT * FROM _ledger_tables',
];

function runSql() {
  const sql = $('#sql').value.trim();
  if (!sql) return;
  act(`${state.attacker ? 'Attack: ' : ''}SQL: ${sql}`, () => {
    const res = state.attacker ? state.be.attacker.sql(sql) : state.be.run(sql);
    const last = res[res.length - 1];
    if (last) showTable(sql, last.columns, last.values.slice(0, 200));
    else showMsg(/^\s*select/i.test(sql) ? 'no rows' : 'ok');
  });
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
  $('#trackToggle').addEventListener('click', () => {
    const on = !be.tracked().includes(state.table);
    act(`${on ? 'ledger_track' : 'ledger_untrack'}('${state.table}')`, () => be.setTracked(state.table, on));
  });

  const grid = $('#grid');
  grid.addEventListener('change', (ev) => {
    const input = ev.target;
    if (!input.dataset.rowid) return;
    if (input.value === input.dataset.orig) return;
    const [t, rowid, col, value] = [state.table, Number(input.dataset.rowid), input.dataset.col, parseValue(input.value)];
    if (state.attacker) act(`Attack: edit ${t}.${col} behind the ledger`, () => be.attacker.editRow(t, rowid, col, value));
    else act(`UPDATE ${t} SET ${col}`, () => be.run(`UPDATE ${qid(t)} SET ${qid(col)} = ? WHERE rowid = ?`, [value, rowid]));
  });
  const addRow = () => {
    const filled = [...grid.querySelectorAll('input[data-new]')].filter((i) => i.value.trim() !== '');
    if (!filled.length) return;
    act(`${state.attacker ? 'Attack: ' : ''}INSERT INTO ${state.table}`, () =>
      (state.attacker ? be.attacker.sql : be.run)(
        `INSERT INTO ${qid(state.table)} (${filled.map((i) => qid(i.dataset.new)).join(', ')}) VALUES (${filled.map(() => '?').join(', ')})`,
        filled.map((i) => parseValue(i.value)),
      ),
    );
  };
  grid.addEventListener('click', (ev) => {
    const d = ev.target.dataset;
    const t = state.table;
    if (ev.target.id === 'addRow') addRow();
    if (d.delrow)
      act(`${state.attacker ? 'Attack: ' : ''}DELETE FROM ${t}`, () =>
        (state.attacker ? be.attacker.sql : be.run)(`DELETE FROM ${qid(t)} WHERE rowid = ?`, [Number(d.delrow)]),
      );
    if (d.history) {
      const key = be.rowKey(t, Number(d.history));
      const rows = be.history(t, key);
      showTable(`ledger_history('${t}', ${JSON.stringify(key)})`, rows.length ? Object.keys(rows[0]) : ['seq'], rows.map(Object.values));
    }
    if (d.erase) {
      const key = be.rowKey(t, Number(d.erase));
      act(`ledger_erase('${t}', ${JSON.stringify(key)}, 'retention request')`, () =>
        showMsg(`ledger_erase removed ${be.erase(t, key, 'retention request')} stored value(s). The row's history keeps only commitments; every proof still checks out.`),
      );
    }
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
  $('#generate').addEventListener('click', () => act('Generate 10 cases (one transaction)', () => generateCases(10)));
  $('#loadSample').addEventListener('click', async () => {
    const res = await fetch('sample_case_logs.csv');
    importFiles([new File([await res.text()], 'sample_case_logs.csv')]);
  });

  $('#runSql').addEventListener('click', runSql);
  $('#sql').addEventListener('keydown', (ev) => {
    if (ev.key === 'Enter') runSql();
  });
  $('#chips').innerHTML = CHIPS.map((c) => `<button data-sql="${esc(c)}">${esc(c)}</button>`).join('');
  $('#chips').addEventListener('click', (ev) => {
    const sql = ev.target.dataset.sql;
    if (!sql) return;
    $('#sql').value = sql;
    runSql();
  });

  $('#scenarios').innerHTML = SCENARIOS.map(
    ([title, what], i) => `<button data-scenario="${i}"><b>${esc(title)}</b><span>${esc(what)}</span></button>`,
  ).join('');
  $('#scenarios').addEventListener('click', (ev) => {
    const b = ev.target.closest('[data-scenario]');
    if (b) runScenario(Number(b.dataset.scenario));
  });

  const select = (seq) => {
    state.selected = state.selected === seq ? null : seq;
    refresh();
  };
  $('#treeWrap').addEventListener('click', (ev) => {
    const leaf = ev.target.closest('[data-leaf]');
    if (leaf) select(Number(leaf.dataset.leaf));
  });
  $('#banner').addEventListener('click', (ev) => {
    const li = ev.target.closest('li');
    if (li?.dataset.seq) {
      state.selected = Number(li.dataset.seq);
      refresh();
      $(`#ledgerTable tr[data-seq="${li.dataset.seq}"]`)?.scrollIntoView({ block: 'center', behavior: 'smooth' });
    } else if (li?.dataset.row) {
      state.table = li.dataset.row;
      refresh();
      $('#grid tr.bad')?.scrollIntoView({ block: 'center', behavior: 'smooth' });
    }
  });

  const ledger = $('#ledgerTable');
  ledger.addEventListener('click', (ev) => {
    const d = ev.target.dataset;
    if (d.receipt) {
      act(`Auditor saves a receipt for entry #${d.receipt}`, () => {
        const p = be.proof(Number(d.receipt));
        if (!state.auditor.receipts.some((x) => x.seq === p.seq && x.size === p.size)) state.auditor.receipts.push(p);
      });
      return;
    }
    if (d.rewind) {
      act(`ledger_rewind(${d.rewind}, 'demo rewind')`, () =>
        showMsg(`ledger_rewind undid ${be.rewind(Number(d.rewind), 'demo rewind')} row change(s). The undo is itself logged, followed by a REWIND entry.`),
      );
      return;
    }
    if (d.delentry) {
      act(`Attack: delete entry #${d.delentry}${state.smart ? ' and everything after, rebuild the tree' : ''}`, () =>
        be.attacker.remove(Number(d.delentry), state.smart),
      );
      return;
    }
    if (ev.target.tagName === 'INPUT') return;
    const tr = ev.target.closest('tr[data-seq]');
    if (tr) select(Number(tr.dataset.seq));
  });
  ledger.addEventListener('change', (ev) => {
    const input = ev.target;
    if (!input.classList.contains('tamper')) return;
    act(`Attack: rewrite entry #${input.dataset.seq}${state.smart ? ', rebuild the tree' : ''}`, () =>
      be.attacker.editEntry(Number(input.dataset.seq), input.value, state.smart),
    );
  });

  $('#checkpoint').addEventListener('click', () => act('Auditor publishes a checkpoint', publishCheckpoint));
  $('#checkpointFile').addEventListener('click', () =>
    act('ledger_checkpoint(file)', () => {
      const f = be.checkpointFile();
      state.files.push(f);
      showMsg(`ledger_checkpoint wrote ${f.path} and logged receipt entry #${f.seq}; ledger_checkpoint_verify: ${f.ok ? 1 : 0}.`);
    }),
  );

  $('#attacker').addEventListener('change', (ev) => {
    state.attacker = ev.target.checked;
    document.body.classList.toggle('attacker', state.attacker);
    refresh();
  });
  $('#smart').addEventListener('change', (ev) => {
    state.smart = ev.target.checked;
  });
  $('#reset').addEventListener('click', reset);
}

function reset() {
  const erasable = $('#erasable').checked;
  state.be.reset(erasable);
  state.auditor = { checkpoints: [], receipts: [] };
  state.files = [];
  state.selected = null;
  state.log = [];
  showMsg('');
  act(erasable ? "Reset: ledger_init('{\"erasable\": true}'), create and track case_logs" : 'Reset: create and track case_logs', seed);
}

// Exposed for driving the demo from the console and for automated checks.
window.demo = { state, refresh, act, importRecords, importFiles, generateCases, runScenario, SCENARIOS };

(async function main() {
  try {
    state.be = await createBackend(window.initSqlJs, 'vendor/');
    $('#backendKind').textContent = `SQLite ${state.be.sqliteVersion()} · ledger ${state.be.ledgerVersion()} (WebAssembly)`;
    state.result = state.be.verify();
    wire();
    reset();
  } catch (err) {
    const el = $('#banner');
    el.className = 'bad';
    el.textContent = 'Failed to start: ' + (err.message || err);
    throw err;
  }
})();
