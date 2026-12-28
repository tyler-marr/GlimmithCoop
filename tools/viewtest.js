// After pair.ps1 -MapOnly -Base -GuestSlot SaveFile2: joins, checks start position, walls,
// following, stopping, returning after a puzzle and leaving. node tools/viewtest.js
const { gc, sleep } = require('./gc'); let bad = 0;
const ck = (n, ok, x) => { console.log(ok ? 'ok  ' : 'FAIL', n, x ?? ''); if (!ok) bad++; };
const view = c => gc(c, 'view'), near = (a, b, d = 80) => Math.hypot(a[0] - b[0], a[1] - b[1]) < d && Math.abs(a[4] - b[4]) < 60;
const set = (c, x, y, z, yaw, zoom) => gc(c, `view set ${x} ${y} ${z} ${yaw} ${zoom}`);
const show = (a, b) => JSON.stringify([a.view, b.view]);
(async () => {
  await gc('a', 'net host-dev 27709'); await sleep(1500); // hosting again at once must still tell guests the walls
  await set('b', 23171, 5729, 400, 160, 2000); await sleep(500);
  const b0 = await view('b'); await set('a', -61904, 1518, 1630, 160, 6000);
  await gc('a', 'net host-dev 27711'); await sleep(500); await gc('b', 'net join-dev 27711'); await sleep(2500);
  let a = await view('a'), b = await view('b');
  ck('starts at the host', near(a.view, b.view), show(a, b));
  ck('host walls opened', b.opened.split(',').length === 3, b.opened);
  await set('a', -30000, 3000, 1500, 160, 3000); await sleep(1200); b = await view('b');
  ck('stays put unless following', !near((await view('a')).view, b.view, 5000));
  await gc('b', 'view cost'); // reset the counters
  await gc('b', 'view follow on');
  let steps = new Set();
  for (let i = 0; i <= 40; i++) { await set('a', -30000 - i * 150, 3000 + i * 40, 1500, 160, 3000 + i * 50); await sleep(50); steps.add((await view('b')).view.join()); }
  await sleep(1200); a = await view('a'); b = await view('b');
  ck('follows the host', near(a.view, b.view) && b.follow, show(a, b)); ck('in small steps', steps.size > 15, steps.size + ' positions');
  await sleep(4000); ck('keeps following while still', (await view('b')).follow);
  const c = await gc('b', 'view cost'); ck('cheap, no drift', c.avg_us < 200 && c.drift < 0.5, JSON.stringify(c));
  for (let i = 0; i < 4; i++) { await gc('b', 'view walk 60'); await sleep(250); } // gentle nudges
  ck('stops when the guest moves', !(await view('b')).follow);
  await set('b', 20000, 5000, 200, 160, 2000); await gc('a', 'enter 0763'); await sleep(6500);
  const sb = await gc('b', 'state'); ck('guest pulled into the puzzle', sb.in_puzzle, sb.puzzle);
  await gc('a', 'exit'); await sleep(5500); a = await view('a'); b = await view('b');
  ck('back at the host after the puzzle', near(a.view, b.view), show(a, b));
  await set('a', -61904, 1518, 1630, 160, 4000); await set('b', -61904, 1518, 1630, 160, 4000); await sleep(400);
  await gc('b', 'net leave'); await sleep(1500); b = await view('b');
  ck('walls closed after leaving', b.opened === '', b.opened); ck('put back where it was before joining', near(b.view, b0.view), JSON.stringify([b0.view, b.view]));
  // Leaving from a region the guest has open: stay there.
  await gc('b', 'net join-dev 27711'); await sleep(2500); await set('b', 15000, 3000, 200, 160, 2000); await sleep(400); await gc('b', 'net leave'); await sleep(1500); b = await view('b');
  ck('stays when the region is open anyway', near(b.view, [15000, 3000, 0, 160, 2000]), JSON.stringify(b.view));
  await gc('a', 'net leave'); console.log(bad ? 'FAIL' : 'PASS'); process.exit(bad ? 1 : 0);
})().catch(e => { console.error(e); process.exit(2); });
