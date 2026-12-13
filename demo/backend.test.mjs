// Usage: node demo/backend.test.mjs (after sh demo/build.sh)
// Drives backend.js on the real WebAssembly build: changes, proofs, checks, attacks.
import { createRequire } from 'node:module';
import { createBackend } from './backend.js';

const initSqlJs = createRequire(import.meta.url)('./vendor/sql-wasm.js');
const be = await createBackend(initSqlJs, new URL('./vendor/', import.meta.url).pathname);

let failures = 0;
const check = (cond, label) => {
  console.log((cond ? 'ok   ' : 'FAIL ') + label);
  if (!cond) failures++;
};
const fresh = () => {
  be.reset();
  be.run('CREATE TABLE t (id INTEGER PRIMARY KEY, a TEXT, b INTEGER)');
  be.run('INSERT INTO t (a, b) VALUES (?, ?), (?, ?)', ['x', 1, 'y', 2]);
  be.run("UPDATE t SET a = 'z' WHERE id = 1");
};

fresh();
let r = be.verify();
check(r.ok && r.size === r.entries.length && r.size > 3, `clean ledger passes ledger_check (${r.size} entries)`);
check(r.mmr.peaks.map((p) => p.hash).join() === r.peaks.join(), 'page MMR peaks equal ledger_peaks()');
check(r.entries.some((e) => e.type === 'update' && e.tbl === 't'), 'update decoded by ledger_changes');
check(be.proof(r.size - 1).ok && be.proof(0).ok, 'ledger_prove + ledger_verify_inclusion');
check(be.tracked().join() === 't', 'created table was tracked');

be.run('CREATE TABLE u (id INTEGER PRIMARY KEY, v)');
check(be.tracked().includes('u') && be.verify().ok, 'DDL after the ledger exists goes through ledger_exec');

const cp = { size: r.size, peaks: r.peaks };
const receipt = be.proof(2);
be.run("INSERT INTO t (a, b) VALUES ('w', 3)");
r = be.verify({ checkpoints: [cp], receipts: [receipt] });
check(r.ok && r.checkpoints[0].ok && r.receipts[0].status === 'ok', 'appends keep checkpoint and receipt valid');

const t = be.rows('t');
be.attacker.editRow('t', t.values[0][0], 'a', 'forged');
r = be.verify();
check(!r.ok && r.problems.some((p) => p.check === 'table'), 'row edited behind the ledger is caught: ' + r.problems.map((p) => p.detail).join('; '));

fresh();
r = be.verify();
const cp2 = { size: r.size, peaks: r.peaks };
const txn = r.entries.find((e) => e.type === 'txn' && e.seq > 1);
be.attacker.editEntry(txn.seq, JSON.stringify([8, txn.json[1] - 86400000]), false);
r = be.verify({ checkpoints: [cp2], receipts: [] });
check(!r.ok && r.mmr.nodes.some((n) => n.bad), 'edited entry breaks the tree: ' + r.problems.map((p) => p.detail).join('; '));

fresh();
r = be.verify();
const cp3 = { size: r.size, peaks: r.peaks };
const txn3 = r.entries.find((e) => e.type === 'txn' && e.seq > 1);
be.attacker.editEntry(txn3.seq, JSON.stringify([8, txn3.json[1] - 86400000]), true);
r = be.verify();
check(r.ok, 'careful attacker (tree rebuilt) passes ledger_check alone');
r = be.verify({ checkpoints: [cp3], receipts: [] });
check(!r.ok && !r.checkpoints[0].ok, 'but the published checkpoint catches it');

fresh();
r = be.verify();
const cp4 = { size: r.size, peaks: r.peaks };
be.attacker.remove(r.size - 2, true);
r = be.verify({ checkpoints: [cp4], receipts: [] });
check(!r.checkpoints[0].ok, 'truncated log fails the checkpoint');

fresh();
check(be.history('t', be.rowKey('t', 1)).map((h) => h.op).join() === 'insert,update', 'ledger_history of row 1');
r = be.verify();
const size = r.size;
be.run("UPDATE t SET b = 9 WHERE id = 2");
check(be.rewind(size - 1, 'test') === 1 && be.rows('t').values[1][3] === 2 && be.verify().ok, 'ledger_rewind undoes the update');
check(be.consistencyProof(3).proof.length > 0, 'ledger_consistency returns a proof');
const file = be.checkpointFile();
check(file.ok && be.checkFile(file.path).length === 0, 'ledger_checkpoint file verifies and seeds ledger_check');
be.setTracked('t', false);
check(!be.tracked().includes('t') && be.verify().ok, 'ledger_untrack');
be.setTracked('t', true);
check(be.tracked().includes('t'), 'ledger_track again');
be.attacker.corruptNode(2);
check(!be.verify().ok, 'corrupted tree node is caught');
fresh();
be.attacker.stripTriggers('t');
r = be.verify();
check(!r.ok && r.problems.some((p) => p.check === 'schema'), 'stripped triggers are caught');

be.reset(true);
be.run('CREATE TABLE t (id INTEGER PRIMARY KEY, a TEXT)');
be.run("INSERT INTO t (a) VALUES ('secret')");
check(be.erase('t', 1, 'test') === 1 && be.verify().ok, 'erasable ledger: ledger_erase keeps the check passing');
check(be.history('t', 1)[0].new.includes('erased'), 'erased values are gone from history');

console.log(failures ? `${failures} failed` : 'all passed');
process.exit(failures ? 1 : 0);
