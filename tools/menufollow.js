// The host opens a puzzle while the guest has the Esc menu open: the menu must close, on its first
// page, and open normally afterwards. node tools/menufollow.js <copy, on the base game's map>
const { gc, sleep } = require('./gc'); const { spawn } = require('child_process'), fs = require('fs'), path = require('path'), os = require('os');
const c = process.argv[2] || 'a', E = 'WBP_EscapeMenu_C', port = 27751; let bad = 0;
const snap = fs.readFileSync(path.join(__dirname, 'tests', 't10-0503.snap'), 'utf8').trim(), P = 'AGeri/Puzzles/Zone2/7-1SPR/0503.puz';
const ck = (n, ok, x) => { console.log(ok ? 'ok  ' : 'FAIL', n, x ?? ''); if (!ok) bad++; };
const until = async (f, ms) => { for (const t = Date.now(); Date.now() - t < ms; await sleep(100)) if (await f()) return true; return false; };
const open = async () => (await gc(c, `call ${E} IsInViewport`)).outputs.ReturnValue, synced = async () => (await gc(c, 'net status')).session.follow === 'synced';
(async () => {
  const sw = (await gc(c, 'find WidgetSwitcher')).objects.find(o => /Transient.*WBP_EscapeMenu_C_\d+\.WidgetTree\.WidgetSwitcher/.test(o)).match(/@ (0x\w+)/)[1];
  const page = async () => (await gc(c, `call ${sw} GetActiveWidgetIndex`)).outputs.ReturnValue;
  const show = async settings => {
    await gc(c, `call ${E} AddToViewport 0`); await gc(c, `call ${E} BP_EscapeMenuOpened`);
    if (settings) await gc(c, `call ${E} BndEvt__EscapeMenu_Settings_K2Node_ComponentBoundEvent_1_OnClicked__DelegateSignature`);
    await sleep(400);
  };
  const script = path.join(os.tmpdir(), `menufollow-${c}.txt`);
  fs.writeFileSync(script, ['expect ^HELLO 4 8000', 'wait 4000', `send ENTER 2 0 ${P} ${snap}`, 'wait 5000', 'send EXIT 2', 'wait 5000', `send ENTER 3 0 ${P} ${snap}`, 'wait 5000', 'send EXIT 3', 'wait 4000'].join('\r\n'));
  const host = spawn('powershell', ['-NoProfile', '-ExecutionPolicy', 'Bypass', '-File', path.join(__dirname, 'fakepeer.ps1'), '-Mode', 'host', '-Port', port, '-Script', script, '-Name', 'Host']);
  await sleep(1500); await gc(c, `net join-dev ${port}`);
  for (const settings of [true, false]) {
    const at = settings ? 'Settings' : 'the first page';
    await show(settings); ck(`menu open on ${at}`, await open() && (await page()) === (settings ? 1 : 0));
    ck('taken into the puzzle', await until(synced, 9000)); await sleep(500);
    ck('menu closed, back on its first page', !(await open()) && (await page()) === 0);
    if (process.argv[3]) { await gc(c, 'console "shot showui"'); await sleep(1200); }
    ck('out again with the host', await until(async () => !(await synced()), 9000)); await sleep(1500);
    ck('menu still closed', !(await open()));
  }
  await gc(c, 'net leave'); await show(false); ck('menu opens as usual afterwards', await open()); await gc(c, `call ${E} BP_Close`);
  host.kill(); console.log(bad ? 'FAIL' : 'PASS'); process.exit(bad ? 1 : 0);
})();
