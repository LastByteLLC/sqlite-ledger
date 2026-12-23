// Computes the Merkle Mountain Range hashes shown in the video and injects them into index.html.
// Hashing follows docs/fileformat.md on main (MMR_SHA256):
//   leaf = H(0x00 || be64(pos) || H("") || H(entry)),  node = H(be64(pos) || left || right)
// The entries here are demo JSON bytes, not the extension's CBOR, so the hashes are
// illustrative of the structure, not byte-identical to a real ledger.
// Run: node build-data.mjs
import { readFileSync, writeFileSync } from 'node:fs';
import { createHash } from 'node:crypto';

const H = (...parts) => createHash('sha256').update(Buffer.concat(parts)).digest();
const be64 = (x) => { const b = Buffer.alloc(8); b.writeBigUInt64BE(BigInt(x)); return b; };
const EMPTY = H(Buffer.alloc(0));

function mmr(entries) {
  const nodes = [];
  const peaks = [];
  entries.forEach((entry, e) => {
    let cur = { idx: nodes.length, h: 0, lo: e, hi: e + 1 };
    cur.hash = H(Buffer.from([0]), be64(cur.idx + 1), EMPTY, H(Buffer.from(entry)));
    nodes.push(cur); peaks.push(cur);
    while (peaks.length > 1 && peaks.at(-1).h === peaks.at(-2).h) {
      const right = peaks.pop(), left = peaks.pop();
      const p = { idx: nodes.length, h: left.h + 1, lo: left.lo, hi: right.hi };
      p.hash = H(be64(p.idx + 1), left.hash, right.hash);
      left.parent = p.idx; right.parent = p.idx;
      nodes.push(p); peaks.push(p);
    }
  });
  return { nodes, peaks: peaks.map((p) => p.idx) };
}

const real = [
  ['2026-11-03', '47562'], ['2026-11-05', '44970'], ['2026-11-09', '49505'], ['2026-11-12', '44140'],
  ['2026-11-14', '60240'], ['2026-11-19', '49650'], ['2026-11-21', '47562'], ['2026-11-25', '19301'],
];
const fake = [['2026-11-18', '47562'], ['2026-11-20', '44970'], ['2026-11-24', '49505']];
const entry = (ts, [date, cpt]) => JSON.stringify(['I', ts, 'case_logs', { case_date: date, surgeon: 'Dr. R. Okafor', cpt_code: cpt, assist: 'no' }]);
const day = (c) => `${c[0]}T16:00:00Z`;

const before = mmr(real.map((c) => entry(day(c), c)));
const honest = mmr([...real.map((c) => entry(day(c), c)), ...fake.map((c) => entry('2026-12-09T23:41:00Z', c))]);
// Rewritten file: the fakes moved into November with forged times, later entries shifted.
const forgedOrder = [...real.slice(0, 5), ...fake, ...real.slice(5)];
const forged = mmr(forgedOrder.map((c) => entry(day(c), c)));

if (before.nodes.some((n, i) => !n.hash.equals(honest.nodes[i].hash))) throw new Error('append changed old nodes');
const hex = (b) => b.toString('hex');
const data = {
  leaves: [...real.map((c) => ({ date: c[0].slice(5), fake: false })), ...fake.map((c) => ({ date: c[0].slice(5), fake: true }))],
  oldPeaks: before.peaks, newPeaks: honest.peaks,
  nodes: honest.nodes.map((n, i) => ({ idx: n.idx, h: n.h, lo: n.lo, hi: n.hi, parent: n.parent ?? -1, hash: hex(n.hash),
    bad: forged.nodes[i].hash.equals(n.hash) ? null : hex(forged.nodes[i].hash) })),
};
const html = readFileSync('index.html', 'utf8').replace(/\/\*DATA\*\/[\s\S]*?\/\*END\*\//, `/*DATA*/${JSON.stringify(data)}/*END*/`);
writeFileSync('index.html', html);
console.log('8 leaves: peaks', before.peaks, '| 11 leaves: peaks', honest.peaks, '| nodes changed by rewrite:', data.nodes.filter((n) => n.bad).length, 'of', data.nodes.length);
