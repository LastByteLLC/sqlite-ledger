// Usage: node demo/merkle.test.mjs
// The fixture is a 13-entry ledger the extension wrote (_ledger.entry, _ledger_mmr, ledger_peaks()).
import { createHash } from 'node:crypto';
import { sha256, toHex, fromHex, buildMmr } from './merkle.js';

let failures = 0;
const check = (cond, label) => {
  console.log((cond ? 'ok   ' : 'FAIL ') + label);
  if (!cond) failures++;
};

let shaOk = true;
for (const len of [0, 1, 3, 55, 56, 57, 63, 64, 65, 119, 120, 128, 1000, 5000]) {
  const buf = Uint8Array.from({ length: len }, (_, i) => (i * 131 + len) & 0xff);
  if (toHex(sha256(buf)) !== createHash('sha256').update(buf).digest('hex')) shaOk = false;
}
check(shaOk, 'sha256 matches node:crypto for 14 lengths');

const entries = [
  '8300018282686572617361626C65F48269726F775F696E646578F4',
  '82081B000001A271B0C42A',
  '84050161747835435245415445205441424C45207428696420494E5445474552205052494D415259204B45592C206120544558542C206220494E5429',
  '840101810183016370726501',
  '82081B000001A271B0C42B',
  '83047829435245415445205441424C45207628696420494E5445474552205052494D415259204B45592C2078298184657461626C656176F67829435245415445205441424C45207628696420494E5445474552205052494D415259204B45592C207829',
  '82081B000001A271B0C42B',
  '840101810283026568656C6C6F05',
  '84010181038303617707',
  '82081B000001A271B0C42B',
  '850201810102828163707265816548454C4C4F',
  '82081B000001A271B0C42B',
  '840301810283026568656C6C6F05',
].map((h) => fromHex(h.toLowerCase()));
const stored = new Map(Object.entries({
  2: '545AA47A1B8FE742DDF8DFF1FC28165FC72474A4EE06F1EC13D69C329D3F7E62',
  5: '576ED2983CF53C85F1325F6DEE3D73E56CF8C47435B6E76D5954E2AFD4085005',
  6: 'A7B0986681881E2C4FD032F69C25C1F4EC979ED34B7A591DB6EFAA681DF552D4',
  9: '49068ED8AC1320018D0632DCF8C8E329915CAB3E8EE1C82219D7F4A5B9D3F3A9',
  12: 'A3E33CB83E7CB8E262C7C8A6A5CCCEA878AC439B093509F1163457FC86867212',
  13: 'B95DB5AE064DFB09657F853EE17B5B723DB26D6DD02ECC53ED84BC20BC19668A',
  14: '73256503708489B6850FBE44C80CE36DAE8CD055D17A75B55BB103F10CCF723A',
  17: 'A12B60DC672163407FD22B896DF3322419F8B68007D2ECF1D74DFFD7539392C2',
  20: 'B219AC920D559A4186A4C0780CC765BEBEDE4277444E1C0B7071642A34B91251',
  21: '14CD27974067F6D8AF84453F181EA928FF8E79EAB55A27F3085DD07836008E28',
}).map(([k, v]) => [Number(k), v.toLowerCase()]));
const peaks = '73256503708489B6850FBE44C80CE36DAE8CD055D17A75B55BB103F10CCF723A14CD27974067F6D8AF84453F181EA928FF8E79EAB55A27F3085DD07836008E28C0F99E1B6E2A5CB1EF28B3016D257C69B19AA5FA4D7467C2B86E311422D49E71'.toLowerCase();

const built = buildMmr(entries, stored);
check(built.nodes.length === 23, '13 leaves make 23 nodes');
check(built.peaks.map((p) => p.hash).join('') === peaks, 'peaks match ledger_peaks()');
check(built.nodes.every((n) => !n.bad), 'stored interior nodes match their children');
check(toHex(fromHex(stored.get(21))) === buildMmr(entries, new Map(), true).nodes[21].hash, 'rebuild computes stored hashes');

const tampered = entries.slice();
tampered[7] = Uint8Array.from(tampered[7], (b, i) => (i === 8 ? b ^ 1 : b));
const bad = buildMmr(tampered, stored).nodes.filter((n) => n.bad).map((n) => n.index);
check(bad.join() === '12', 'a changed entry breaks only its parent (node 12)');

console.log(failures ? `${failures} failed` : 'all passed');
process.exit(failures ? 1 : 0);
