// Both test copies (a hosts, b joined, puzzle open) move and undo at random at the same time;
// afterwards the boards must be equal. node tools/soak.js [seconds] [undoShare] [seed]
const { gc, sleep } = require('./gc');
let seed = +(process.argv[4] || 1); const secs = +(process.argv[2] || 30), pu = +(process.argv[3] || 0.3);
const rng = s => () => (s = (s * 1103515245 + 12345) & 0x7fffffff) / 0x7fffffff;
const key = s => JSON.stringify([s.edges_h, s.edges_v, s.cells]);
async function player(c, w, h, until, n) {
  const r = rng(seed * 77 + c.charCodeAt(0)), f = m => (r() * m).toFixed(2);
  while (Date.now() < until) {
    const x = r();
    if (x < pu) { const k = r() < 0.2 ? 8 : 1; for (let i = 0; i < k; i++) { await gc(c, 'call PuzzleUIWidget BP_Undo'); n.undo++; } }
    else if (x < pu + 0.04) { await gc(c, 'call PuzzleUIWidget BP_Redo'); n.redo++; }
    else if (x < pu + 0.10) { await gc(c, `inputaction tertiary ${f(w)} ${f(h)}`); n.outline++; }
    else if (x < pu + 0.3) { await gc(c, `tap ${f(w)} ${f(h)} ${r() < 0.5 ? 0 : 2} -1 ${r() < 0.7 ? 1 : 0}`); n.tap++; }
    else { const m = [0, 0, 1, 2, 3][Math.floor(r() * 5)]; await gc(c, `drag ${f(w)} ${f(h)} ${f(w)} ${f(h)} 10 ${m} -1 1`); n.drag++; }
    await sleep(60 + r() * 240);
  }
}
(async () => {
  const s0 = await gc('a', 'state'); const w = s0.cell_stride, h = s0.cells.length / w;
  for (const c of ['a', 'b']) await gc(c, 'simlocal on');
  const before = (await gc('b', 'net status')).session, n = { undo: 0, redo: 0, outline: 0, tap: 0, drag: 0 };
  const until = Date.now() + secs * 1000;
  await Promise.all([player('a', w, h, until, n), player('b', w, h, until, n)]);
  await sleep(1500);
  const [a, b] = [await gc('a', 'state'), await gc('b', 'state')], st = (await gc('b', 'net status')).session;
  for (const c of ['a', 'b']) await gc(c, 'simlocal off');
  const d = k => st[k] - before[k];
  console.log(JSON.stringify(n), `seq ${before.seq}->${st.seq} rollbacks ${d('rollbacks')} corrections ${d('corrections')} desyncs ${d('desyncs')} resyncs ${d('resyncs')} undo entries host ${a.undo_count} guest ${b.undo_count}`);
  const ok = key(a) === key(b) && d('desyncs') === 0 && st.seq > before.seq;
  console.log(key(a) === key(b) ? 'boards equal' : 'BOARDS DIFFER', ok ? 'PASS' : 'FAIL');
  process.exit(ok ? 0 : 1);
})().catch(e => { console.error(e); process.exit(2); });
