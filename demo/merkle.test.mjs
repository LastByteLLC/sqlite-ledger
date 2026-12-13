// Usage: node demo/merkle.test.mjs
import { createHash } from 'node:crypto';
import {
  sha256, toHex, leafHash, nodeHash, merkleRoot, inclusionProof, verifyInclusion, EMPTY_ROOT,
} from './merkle.js';

let failures = 0;
const check = (cond, label) => {
  console.log((cond ? 'ok   ' : 'FAIL ') + label);
  if (!cond) failures++;
};
const ref = (buf) => createHash('sha256').update(buf).digest('hex');

// SHA-256 against Node's implementation, across padding boundaries.
let shaOk = true;
for (const len of [0, 1, 3, 55, 56, 57, 63, 64, 65, 119, 120, 128, 1000, 5000]) {
  const buf = Uint8Array.from({ length: len }, (_, i) => (i * 131 + len) & 0xff);
  if (toHex(sha256(buf)) !== ref(buf)) shaOk = false;
}
check(shaOk, 'sha256 matches node:crypto for 14 lengths');

check(EMPTY_ROOT === 'e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855', 'empty tree root');
check(leafHash('') === '6e340b9cffb37a989ca544e6bb780a2c78901d3fb33738768511a30617afa01d',
  'RFC 6962 leaf hash of the empty string');
check(leafHash('héllo ✓') === ref(Buffer.concat([Buffer.from([0]), Buffer.from('héllo ✓', 'utf8')])),
  'leaf hash uses UTF-8 with a 0x00 prefix');

const a = leafHash('a');
const b = leafHash('b');
const c = leafHash('c');
check(merkleRoot([a]) === a, 'one leaf: root is the leaf');
check(merkleRoot([a, b]) === nodeHash(a, b), 'two leaves');
check(merkleRoot([a, b, c]) === nodeHash(nodeHash(a, b), c), 'three leaves split 2 + 1');

// Every proof verifies, and fails for a wrong leaf, index or root.
let proofsOk = true;
let rejectsOk = true;
let maxProof = 0;
for (let n = 1; n <= 70; n++) {
  const leaves = Array.from({ length: n }, (_, i) => leafHash(`entry-${n}-${i}`));
  const root = merkleRoot(leaves);
  for (let i = 0; i < n; i++) {
    const proof = inclusionProof(i, leaves);
    maxProof = Math.max(maxProof, proof.length);
    if (!verifyInclusion(i, n, leaves[i], proof, root)) proofsOk = false;
    if (verifyInclusion(i, n, leafHash('forged'), proof, root)) rejectsOk = false;
    if (n > 1 && verifyInclusion((i + 1) % n, n, leaves[i], proof, root)) rejectsOk = false;
    if (verifyInclusion(i, n, leaves[i], proof, leafHash('other root'))) rejectsOk = false;
  }
}
check(proofsOk, 'all inclusion proofs verify for n = 1..70');
check(rejectsOk, 'forged leaf, wrong index and wrong root are rejected');
check(maxProof === 7, `proof length is at most ceil(log2 70) = 7 (got ${maxProof})`);

// Changing one leaf changes the root.
const base = Array.from({ length: 9 }, (_, i) => leafHash(`x${i}`));
const changed = base.slice();
changed[4] = leafHash('tampered');
check(merkleRoot(base) !== merkleRoot(changed), 'changing one leaf changes the root');

console.log(`\n${failures} failure(s)`);
process.exit(failures ? 1 : 0);
