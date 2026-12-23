// SHA-256 and the ledger's MMR (draft-ietf-scitt-receipts-mmr-profile, MMR_SHA256;
// see docs/fileformat.md). The extension does the real work in SQL; the page uses this
// only to lay out and colour the tree, and to rebuild it as the "careful attacker".
//
// Nodes are numbered 0, 1, 2, ... in postorder; pos = index + 1, as 8 bytes big-endian.
// leaf = SHA-256(0x00 || pos || SHA-256("") || SHA-256(entry))
// node = SHA-256(pos || left || right)

const rotr = (x, n) => (x >>> n) | (x << (32 - n));
function primes(count) {
  const out = [];
  for (let n = 2; out.length < count; n++) {
    if (out.every((p) => n % p)) out.push(n);
  }
  return out;
}
const frac32 = (x) => ((x - Math.floor(x)) * 2 ** 32) >>> 0;
const PRIMES = primes(64);
const K = Uint32Array.from(PRIMES, (p) => frac32(Math.cbrt(p)));
const H0 = Uint32Array.from(PRIMES.slice(0, 8), (p) => frac32(Math.sqrt(p)));

export function sha256(msg) {
  const len = msg.length;
  const padLen = ((len + 9 + 63) >> 6) << 6;
  const m = new Uint8Array(padLen);
  m.set(msg);
  m[len] = 0x80;
  const dv = new DataView(m.buffer);
  dv.setUint32(padLen - 8, Math.floor((len * 8) / 2 ** 32));
  dv.setUint32(padLen - 4, (len * 8) >>> 0);

  const h = H0.slice();
  const w = new Uint32Array(64);
  for (let o = 0; o < padLen; o += 64) {
    for (let i = 0; i < 16; i++) w[i] = dv.getUint32(o + i * 4);
    for (let i = 16; i < 64; i++) {
      const a = w[i - 15];
      const b = w[i - 2];
      const s0 = rotr(a, 7) ^ rotr(a, 18) ^ (a >>> 3);
      const s1 = rotr(b, 17) ^ rotr(b, 19) ^ (b >>> 10);
      w[i] = (w[i - 16] + s0 + w[i - 7] + s1) >>> 0;
    }
    let [a, b, c, d, e, f, g, hh] = h;
    for (let i = 0; i < 64; i++) {
      const S1 = rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25);
      const ch = (e & f) ^ (~e & g);
      const t1 = (hh + S1 + ch + K[i] + w[i]) >>> 0;
      const S0 = rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22);
      const maj = (a & b) ^ (a & c) ^ (b & c);
      const t2 = (S0 + maj) >>> 0;
      hh = g;
      g = f;
      f = e;
      e = (d + t1) >>> 0;
      d = c;
      c = b;
      b = a;
      a = (t1 + t2) >>> 0;
    }
    h[0] += a;
    h[1] += b;
    h[2] += c;
    h[3] += d;
    h[4] += e;
    h[5] += f;
    h[6] += g;
    h[7] += hh;
  }
  const out = new Uint8Array(32);
  const odv = new DataView(out.buffer);
  for (let i = 0; i < 8; i++) odv.setUint32(i * 4, h[i]);
  return out;
}

export const toHex = (bytes) => Array.from(bytes, (b) => b.toString(16).padStart(2, '0')).join('');

export function fromHex(hex) {
  const out = new Uint8Array(hex.length / 2);
  for (let i = 0; i < out.length; i++) out[i] = parseInt(hex.substr(i * 2, 2), 16);
  return out;
}

const EMPTY = sha256(new Uint8Array(0));

function be64(pos) {
  const b = new Uint8Array(8);
  new DataView(b.buffer).setBigUint64(0, BigInt(pos));
  return b;
}

export function leafHash(index, entry) {
  const buf = new Uint8Array(73);
  buf.set(be64(index + 1), 1);
  buf.set(EMPTY, 9);
  buf.set(sha256(entry), 41);
  return toHex(sha256(buf));
}

export function nodeHash(index, leftHex, rightHex) {
  const buf = new Uint8Array(72);
  buf.set(be64(index + 1));
  buf.set(fromHex(leftHex), 8);
  buf.set(fromHex(rightHex), 40);
  return toHex(sha256(buf));
}

// The MMR over `entries` (Uint8Array each, indexed by seq). `stored` maps an interior node's index to the
// hash in _ledger_mmr; a node is bad when that differs from the hash of its children.
// With `rebuild`, interior hashes are computed instead of read.
// Node: { index, height, lo, hi (leaf range), hash, left, right, parent, bad }.
export function buildMmr(entries, stored = new Map(), rebuild = false) {
  const nodes = [];
  const peaks = [];
  // A hole in `entries` (a deleted entry) is a missing leaf: hash null, bad.
  Array.from(entries, (entry, i) => {
    let node = entry
      ? { index: nodes.length, height: 0, lo: i, hi: i + 1, hash: leafHash(nodes.length, entry) }
      : { index: nodes.length, height: 0, lo: i, hi: i + 1, hash: null, bad: true };
    nodes.push(node);
    while (peaks.length && peaks.at(-1).height === node.height) {
      const left = peaks.pop();
      const index = nodes.length;
      const expect = left.hash && node.hash ? nodeHash(index, left.hash, node.hash) : null;
      const hash = rebuild ? expect : (stored.get(index) ?? null);
      const parent = { index, height: node.height + 1, lo: left.lo, hi: node.hi, hash, left, right: node, bad: !expect || hash !== expect };
      left.parent = node.parent = parent;
      nodes.push(parent);
      node = parent;
    }
    peaks.push(node);
  });
  return { nodes, peaks };
}

// Recompute the path from leaf `i` to its peak, as a verifier does with a proof: each
// step hashes the running value with the sibling's stored hash, and compares with the
// hash stored at that node. Shows where a chain of hashes breaks.
export function walkPath(mmr, i) {
  let node = mmr.nodes.find((n) => !n.left && n.lo === i);
  let value = node.hash;
  const steps = [{ index: node.index, what: 'leaf', value, stored: null }];
  while (node.parent) {
    const p = node.parent;
    const sib = p.left === node ? p.right : p.left;
    value = value && sib.hash ? (p.left === node ? nodeHash(p.index, value, sib.hash) : nodeHash(p.index, sib.hash, value)) : null;
    steps.push({ index: p.index, sibling: sib.index, what: p.parent ? 'node' : 'peak', value, stored: p.hash });
    node = p;
  }
  return { steps, peak: node, value };
}

export const short = (hex, n = 8) => (hex ? hex.slice(0, n) : '');
