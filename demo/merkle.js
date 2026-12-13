// SHA-256 and an RFC 6962 style Merkle tree (the scheme Certificate
// Transparency uses). Synchronous on purpose: SQLite calls the hash from
// inside triggers, and WebCrypto is async.
//
// Leaf hash  = SHA-256(0x00 || entry bytes)
// Node hash  = SHA-256(0x01 || left || right)
// A tree of n leaves splits at k = the largest power of two smaller than n.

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

const utf8 = new TextEncoder();

export function leafHash(text) {
  const body = utf8.encode(text);
  const buf = new Uint8Array(body.length + 1);
  buf[0] = 0x00;
  buf.set(body, 1);
  return toHex(sha256(buf));
}

export function nodeHash(leftHex, rightHex) {
  const buf = new Uint8Array(65);
  buf[0] = 0x01;
  buf.set(fromHex(leftHex), 1);
  buf.set(fromHex(rightHex), 33);
  return toHex(sha256(buf));
}

export const EMPTY_ROOT = toHex(sha256(new Uint8Array(0)));

function split(n) {
  let k = 1;
  while (k * 2 < n) k *= 2;
  return k;
}

// Full tree over leaf hashes [lo, hi). Each node: { hash, lo, hi, left, right }.
export function buildTree(leaves, lo = 0, hi = leaves.length) {
  const n = hi - lo;
  if (n <= 0) return null;
  if (n === 1) return { hash: leaves[lo], lo, hi, left: null, right: null };
  const k = split(n);
  const left = buildTree(leaves, lo, lo + k);
  const right = buildTree(leaves, lo + k, hi);
  return { hash: nodeHash(left.hash, right.hash), lo, hi, left, right };
}

export function merkleRoot(leaves) {
  const tree = buildTree(leaves);
  return tree ? tree.hash : EMPTY_ROOT;
}

// Sibling hashes from the leaf up to the root: about log2(n) of them.
export function inclusionProof(index, leaves) {
  const path = [];
  let node = buildTree(leaves);
  const stack = [];
  while (node && node.left) {
    if (index < node.left.hi) {
      stack.push(node.right.hash);
      node = node.left;
    } else {
      stack.push(node.left.hash);
      node = node.right;
    }
  }
  while (stack.length) path.push(stack.pop());
  return path;
}

// Recompute the root from one leaf and its proof. Needs no other data.
export function rootFromProof(index, size, leaf, proof) {
  function walk(m, n, depth) {
    if (n === 1) return depth === 0 ? leaf : null;
    if (depth === 0) return null;
    const k = split(n);
    const sibling = proof[depth - 1];
    if (m < k) {
      const sub = walk(m, k, depth - 1);
      return sub && nodeHash(sub, sibling);
    }
    const sub = walk(m - k, n - k, depth - 1);
    return sub && nodeHash(sibling, sub);
  }
  if (index < 0 || index >= size) return null;
  return walk(index, size, proof.length);
}

export const verifyInclusion = (index, size, leaf, proof, root) =>
  rootFromProof(index, size, leaf, proof) === root;

export const short = (hex, n = 8) => (hex ? hex.slice(0, n) : '');
