// What a joining player sees. Copy a hosts the base game; run a stage on copy b:
//   node tools/jointest.js menu    b in the main menu; load the DLC in b afterwards, then:
//   node tools/jointest.js other   b in the other campaign
//   node tools/jointest.js button  b on the base game's map: the Join button, following, failures
const { gc, sleep } = require('./gc'); let bad = 0;
const ck = (n, ok, x) => { console.log(ok ? 'ok  ' : 'FAIL', n, x ?? ''); if (!ok) bad++; };
const status = async () => (await gc('b', 'net friends')).join_status, notices = async () => (await gc('b', 'notice')).notices.join(' | ');
const until = async (f, ok, ms = 8000) => { let v; for (const t = Date.now(); Date.now() - t < ms; await sleep(50)) if (ok(v = await f())) break; return v; };
const shown = async n => (await gc('b', 'menu list')).buttons.some(l => l.startsWith(n + ' visibility=0'));
const host = p => gc('a', 'net host-dev ' + p);
(async () => {
  const stage = process.argv[2];
  if (stage === 'menu') {
    await host(27712); await gc('b', 'net friend-dev Robin 27712'); await sleep(500);
    ck('told a friend is in co-op', /Robin is playing co-op.*once your save is loaded/.test(await notices()), await notices());
    await gc('b', 'net join-dev 27712');
    const s = await until(status, s => /Press Play/.test(s)); ck('asks to load a save, says where', /^Connected to .*Press Play and load your save/.test(s), s);
  } else if (stage === 'other') {
    const s = await until(status, s => /is in the main campaign/.test(s)); ck('says the host is in the other campaign', /is in the main campaign\. Load/.test(s), s);
    await gc('a', 'enter 0763'); await sleep(6000); const t = await status(); ck('still says so when the host opens a puzzle', /main campaign/.test(t), t);
    await gc('a', 'exit'); await sleep(3000); await gc('b', 'net leave'); await sleep(300); ck('gone after leaving', (await status()) === '', await status());
  } else {
    await gc('b', 'net friend-dev'); await gc('b', 'menu inject'); ck('no Join button without friends', !(await shown('join')));
    await host(27713); await gc('b', 'net friend-dev Robin 27713 Somebody_with_a_long_name 27799'); await gc('b', 'menu show');
    ck('both Join buttons', await until(async () => await shown('join') && await shown('join2'), x => x));
    if (process.argv[3]) { await sleep(500); await gc('b', 'console "shot showui"'); await sleep(1500); }
    await gc('b', 'menu click join2'); const f = await until(notices, n => /Couldn't join/.test(n)); ck('says why it failed', /Couldn't join/.test(f), f);
    await gc('b', 'menu click join'); const j = await until(notices, n => /Joined/.test(n)); ck('joined', /Joined .*co-op/.test(j), j);
    ck('Join buttons gone', !(await until(() => shown('join'), x => !x, 3000)) && !(await shown('join2'))); ck('Leave shown', await shown('leave'));
    await gc('b', 'menu hide'); await sleep(3000); ck('no status once in', (await status()) === '', await status());
    await gc('a', 'enter 0763'); // "Loading ..." shows only when opening takes over 0.5 s
    const d = await until(async () => (await gc('b', 'net status')).session.follow, x => x === 'synced', 15000); await sleep(200); ck('in, status gone', d === 'synced' && !(await status()), d);
    await gc('a', 'exit'); await sleep(5000); await gc('a', 'net leave'); const e = await until(notices, n => /ended|left|Lost/i.test(n.split('Joined').pop())); ck('told when the host ends', /ended|left|Lost/i.test(e), e);
    await until(() => shown('join'), x => x, 12000); ck('Join button back', await shown('join'));
    await gc('b', 'net friend-dev'); 
  }
  console.log(bad ? 'FAIL' : 'PASS'); process.exit(bad ? 1 : 0);
})();
