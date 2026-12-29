// The progress panel shows on the Esc menu's first page only. node tools/progresspage.js <copy, on the map>
const { gc, sleep } = require('./gc'); const c = process.argv[2] || 'a'; let bad = 0;
(async () => {
  const E = 'WBP_EscapeMenu_C';
  const sw = (await gc(c, 'find WidgetSwitcher')).objects.find(o => /Transient.*WBP_EscapeMenu_C_\d+\.WidgetTree\.WidgetSwitcher/.test(o)).match(/@ (0x\w+)/)[1];
  const ck = async (what, want) => {
    let r; await sleep(500); for (const t = Date.now(); (r = await gc(c, 'menu progress')).shown !== want && Date.now() - t < 4000;) await sleep(100); // a copy can be slow
    const page = (await gc(c, `call ${sw} GetActiveWidgetIndex`)).outputs.ReturnValue;
    const ok = r.shown === want; if (!ok) bad++; console.log(ok ? 'ok  ' : 'FAIL', what, `page=${page} on=${r.open} shown=${r.shown}`);
  };
  await gc(c, 'menu inject'); await gc(c, `call ${sw} SetActiveWidgetIndex 0`); await gc(c, 'menu show');
  if ((await gc(c, 'menu progress')).open) await gc(c, 'menu click progress');
  await ck('off at first', false);
  await gc(c, 'menu click progress'); await ck('turned on', true);
  await gc(c, `call ${E} BndEvt__EscapeMenu_Settings_K2Node_ComponentBoundEvent_1_OnClicked__DelegateSignature`); await ck('in Settings', false);
  if (process.argv[3]) { await gc(c, 'console "shot showui"'); await sleep(1500); }
  await gc(c, `call ${sw} SetActiveWidgetIndex 0`); await ck('back from Settings', true);
  await gc(c, 'menu hide'); await ck('menu closed', false);
  await gc(c, 'menu show'); await ck('menu shown again', true);
  await gc(c, 'menu click progress'); await ck('turned off', false);
  await gc(c, 'menu hide'); console.log(bad ? 'FAIL' : 'PASS'); process.exit(bad ? 1 : 0);
})();
