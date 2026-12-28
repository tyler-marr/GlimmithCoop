// Fog walls and window gates of a copy, one line each: node tools/walls.js <a|b|-> [other copy: only differences]
const { gc } = require('./gc');
const val = r => r.outputs ? Object.values(r.outputs).join('') : '?' + (r.error || '');
const ptr = h => { const s = h.match(/../g).reverse().join('').replace(/^0+/, ''); return s ? '0x' + s : null; };
const vec = h => [0, 8, 16].map(i => Math.round(Buffer.from(h.slice(i, i + 8), 'hex').readFloatLE(0))).join(',');
async function props(c, obj, names) {
  const o = {}; for (const v of (await gc(c, `getprop ${obj} ${names.join(' ')}`)).values || []) { const [k, x] = v.split(' = '); o[k.trim()] = x.split(' ')[0]; } return o;
}
async function list(c) {
  const out = {};
  for (const [cls, comps] of [['BP_FogOfWar_C', ['Cylinder', 'Sphere']], ['BP_StainedGlassPlinth_C', ['CollisionPlane', 'CollisionPlane2', 'GateMesh', 'ArchwayLineEffect']]])
    for (const x of (await gc(c, 'find ' + cls)).objects) {
      const a = x.match(/@ (0x\w+)/)[1], name = x.split('PersistentLevel.')[1].split(' @')[0], s = [];
      const p = await props(c, a, ['bHidden', 'RootComponent', ...comps]);
      s.push('hidden=' + p.bHidden, 'actorcoll=' + val(await gc(c, `call ${a} GetActorEnableCollision`)));
      const root = ptr(p.RootComponent || ''); if (root) s.push('at ' + vec((await props(c, root, ['RelativeLocation'])).RelativeLocation));
      for (const k of comps) { const q = p[k] && ptr(p[k]); s.push(k + ' ' + (q ? `vis=${val(await gc(c, `call ${q} IsVisible`))} coll=${val(await gc(c, `call ${q} GetCollisionEnabled`))}` : 'none')); }
      out[name] = s.join(' | ');
    }
  return out;
}
(async () => {
  const cs = process.argv.slice(2).map(c => c === '-' ? '' : c), l = await Promise.all(cs.map(list));
  for (const k of new Set(l.flatMap(o => Object.keys(o)))) if (l.length < 2) console.log(k, '|', l[0][k]);
    else if (l[0][k] !== l[1][k]) console.log(`${k}\n   ${cs[0]}: ${l[0][k]}\n   ${cs[1]}: ${l[1][k]}`); else console.log(k, 'same |', l[0][k]);
})();
