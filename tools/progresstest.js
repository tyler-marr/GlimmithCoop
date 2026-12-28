// The Esc menu's puzzle progress against the game's own window counters. node tools/progresstest.js <copy>
const { gc } = require('./gc'); const c = process.argv[2] || 'a';
(async () => {
  const mine = {}; let bad = 0;
  for (const o of (await gc(c, 'find BP_StainedGlassPlinth_C')).objects) {
    const a = o.match(/@ (0x\w+)/)[1], v = async f => (await gc(c, `call ${a} ${f}`)).outputs.ReturnValue;
    const key = `${await v('GetTotalPuzzleCount')}/${await v('GetSolvedPuzzleCount')}`; mine[key] = (mine[key] || 0) + 1;
  }
  const r = await gc(c, 'menu progress'), col = +(process.argv[3] || 0);
  for (const l of r.rows.slice(0, -1)) { const p = l.split('|'), k = `${p.at(-1)}/${p[1 + col]}`; if (mine[k]) mine[k]--; else { bad++; console.log('FAIL', l, k); } }
  console.log(r.rows.join('\n')); console.log('left over (windows only):', Object.entries(mine).filter(x => x[1]).map(x => x[0]).join(' '));
  console.log(bad ? 'FAIL' : 'PASS'); process.exit(bad ? 1 : 0);
})();
