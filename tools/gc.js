// Fast bridge client for scripts: const {gc, sleep} = require('./gc'); await gc('a', 'state')
// '' = the normal game, 'a'/'b' = test copies (sandbox.ps1).
const net = require('net');
const sleep = ms => new Promise(r => setTimeout(r, ms));
function once(copy, line) {
  return new Promise((ok, bad) => {
    const s = net.connect('\\\\.\\pipe\\GlimmithCoopTest' + (copy ? '-' + copy : ''));
    let b = '';
    s.setTimeout(15000, () => { s.destroy(); bad(new Error('timeout: ' + line)); });
    s.on('connect', () => s.write(line + '\n'));
    s.on('data', d => { b += d; if (b.includes('\n')) { s.destroy(); ok(JSON.parse(b.split('\n')[0])); } });
    s.on('error', e => { if (!b.includes('\n')) bad(e); });
  });
}
async function gc(copy, line) {
  for (let i = 0; ; i++) {
    try { return await once(copy, line); }
    catch (e) { if (i >= 100 || !/ENOENT|EBUSY|EPIPE/.test(e.code || '')) throw e; await sleep(10); }
  }
}
module.exports = { gc, sleep };
if (require.main === module) gc(process.argv[2] === '-' ? '' : process.argv[2], process.argv.slice(3).join(' ')).then(r => console.log(JSON.stringify(r)), e => { console.error(e.message); process.exit(1); });
