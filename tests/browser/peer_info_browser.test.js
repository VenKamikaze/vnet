// SPDX-License-Identifier: MIT
//
// Browser test for the connection details of each player (doco/20-peer-info.md):
// Chromium or Firefox pages running the Emscripten build of
// examples/direct_probe.c, new ones with each other and with the pages of
// released versions, which have never heard of echoes or of reasons.
//
//   node peer_info_browser.test.js --relay-bin PATH --web-dir DIR
//        --old NAME=DIR[,NAME=DIR...] [--browsers FIRST[,SECOND]] [--firefox-bin PATH]
//
// --old: the direct_probe page of released versions (DIR holds the built page).
// --browsers: the first page of each scenario and the second; the first has the
// lower address, so it makes the offer. The reasons that need a network of
// their own are in lan_direct.test.js.
'use strict';
const net = require('net');
const { launchBrowser, arg, check, failureCount, withTimeout, startRelay, serveWeb, pageRoom } = require('./harness');

const [FIRST, SECOND = FIRST] = arg('browsers', 'chromium').split(',');
const OLD = arg('old', '').split(',').filter(Boolean).map((x) => x.split('='));
if (!OLD.length) {
  console.error('--old NAME=DIR[,...] is required');
  process.exit(2);
}
setTimeout(() => { console.error('ERROR: watchdog: still running after 8 minutes'); process.exit(1); }, 8 * 60000).unref();
const children = new Set();
process.on('exit', () => children.forEach((c) => c.kill('SIGTERM')));

const sleep = (ms) => new Promise((r) => setTimeout(r, ms));
const WHY = { NONE: 0, OFF_HERE: 1, NO_WEBRTC_HERE: 2, OFF_THERE: 3, NO_WEBRTC_THERE: 4, REFUSED: 5, NO_ANSWER: 6 };
const DELAY = 60;  // ms, one way, of the slow page's connection to the relay

async function relay(args = []) {
  const r = await startRelay(args);
  children.add(r.child);
  return r;
}

// A TCP forwarder that holds what passes, both ways, for DELAY ms: a player that
// far from the relay. (No queueing discipline of the kernel's can be relied on.)
function slowProxy(to) {
  const [host, port] = to.split(':');
  const socks = new Set();
  const server = net.createServer((down) => {
    const up = net.connect(+port, host);
    for (const [from, into] of [[down, up], [up, down]]) {
      socks.add(from);
      from.setNoDelay(true);
      from.on('data', (d) => setTimeout(() => { if (!into.destroyed) into.write(d); }, DELAY));
      from.on('close', () => setTimeout(() => into.destroy(), DELAY));
      from.on('error', () => {});
    }
  });
  return new Promise((resolve) => server.listen(0, '127.0.0.1', () => resolve({
    http: `127.0.0.1:${server.address().port}`,
    close: () => { socks.forEach((s) => s.destroy()); server.close(); },
  })));
}

// opt: direct (true), rtt (the new page only), initScript.
async function open(browser, web, at, room, opt = {}) {
  const ctx = await browser.newContext();
  const page = await ctx.newPage();
  const errors = [];
  page.on('pageerror', (e) => errors.push(String(e)));
  if (opt.initScript) await page.addInitScript(opt.initScript);
  const q = new URLSearchParams({ relay: `ws://${at.http}/vnet`, backend: 'ws', timeout: '30000' });
  if (room) q.set('room', room);
  if (opt.direct !== false) q.set('direct', '1');
  if (web.isNew && opt.rtt !== false) q.append('arg', '--rtt');
  await page.goto(`http://127.0.0.1:${web.server.address().port}/direct_probe.html?${q}`);
  const p = { ctx, page, errors };
  p.state = () => page.evaluate(() => window.vnetProbe);
  p.cmd = (c) => page.evaluate((x) => { (window.vnetProbeCmd = window.vnetProbeCmd || []).push(x); }, c);
  p.room = async () => (await pageRoom(p)).code;
  // Wait until what is known about peer `o` satisfies fn; that then.
  p.until = async (o, what, fn, ms = 15000) => {
    const end = Date.now() + ms;
    for (;;) {
      const s = await p.state();
      if (s && s.peers[o] && fn(s.peers[o], s)) return s.peers[o];
      if (Date.now() > end) throw new Error(`timeout: ${what}; last state ${JSON.stringify(s)}`);
      await sleep(20);
    }
  };
  p.peer = async (o) => (await p.state()).peers[o];
  return p;
}

const noErrors = (t, ...pages) => {
  const e = pages.flatMap((p) => p.errors);
  check(e.length === 0, `${t}: no page errors ${e.join('; ')}`);
};
const close = (...pages) => Promise.all(pages.map((p) => p.ctx.close()));
async function flows(t, a, b) {
  const before = [(await a.peer(2)).got, (await b.peer(1)).got];
  await sleep(1000);
  const got = [(await a.peer(2)).got - before[0], (await b.peer(1)).got - before[1]];
  check(got[0] > 15 && got[1] > 15, `${t}: datagrams arrive (${got} in 1 s)`);
}
const text = (x) => `${x.path}, rtt ${x.rtt}, why ${x.why} (${x.why_text})`;

// ------------------------------------------------------------------ scenarios

async function twoNew({ browser, other, web }) {
  const t = 'two new pages';
  const r = await relay();
  const slow = await slowProxy(r.http);
  const a = await open(browser, web, r, null, { direct: false });
  const b = await open(other, web, slow, await a.room(), { direct: false });
  // Through the relay, one player 60 ms from it: 120 ms there and back, and
  // each side's frames.
  // The first samples of a page that has just started can be far off, and a
  // slow machine's frames are in every one: the smoothed value gets time to
  // settle. It can never be below what the network takes.
  const relayed = (p) => p.rtt >= 2 * DELAY - 1 && p.rtt < 2 * DELAY + 80;
  await sleep(4000);
  let [x, y] = [await a.peer(2), await b.peer(1)];
  console.log(`        measured through the relay, ${2 * DELAY} ms of network: ${x.rtt} and ${y.rtt} ms`);
  check([x, y].every((p) => p.rtt >= 2 * DELAY - 1), `${t}: no less than the network takes`);
  [x, y] = await Promise.all([a.until(2, 'a round trip over the relay', relayed), b.until(1, 'a round trip over the relay', relayed)]);
  check(true, `${t}: a round trip over the relay (${text(x)}; ${text(y)})`);
  check(x.why === WHY.OFF_HERE && y.why === WHY.OFF_HERE, `${t}: off on both`);
  // Direct: the slow leg to the relay is no longer in it.
  await Promise.all([a.cmd('on'), b.cmd('on')]);
  await Promise.all([a.until(2, 'direct', (p) => p.path === 'direct'), b.until(1, 'direct', (p) => p.path === 'direct')]);
  const near = (p) => p.path === 'direct' && p.rtt >= 0 && p.rtt < 80;
  await sleep(4000);
  [x, y] = [await a.peer(2), await b.peer(1)];
  console.log(`        measured on the direct path, both on one machine: ${x.rtt} and ${y.rtt} ms`);
  [x, y] = await Promise.all([a.until(2, 'a round trip on the direct path', near), b.until(1, 'a round trip on the direct path', near)]);
  check(true, `${t}: a round trip on the direct path (${text(x)}; ${text(y)})`);
  check(x.why === WHY.NONE && y.why === WHY.NONE && x.attempts === 0, `${t}: nothing to explain`);
  // And back: measured afresh.
  await a.cmd('off');
  await Promise.all([a.until(2, 'relay', (p) => p.path === 'relay'), b.until(1, 'relay', (p) => p.path === 'relay')]);
  // The first value seen over the relay tells: measured afresh, it is all of
  // the way round. One smoothed on from the direct path's would be far below.
  x = await a.until(2, 'a new round trip', (p) => p.path === 'relay' && p.rtt !== -1);
  check(x.rtt >= 2 * DELAY - 1, `${t}: measured afresh, not on from the direct path's (${x.rtt} ms)`);
  x = await a.until(2, 'a round trip over the relay again', relayed);
  check(x.why === WHY.OFF_HERE, `${t}: back on the relay (${text(x)})`);
  y = await b.until(1, 'told why', (p) => p.why === WHY.OFF_THERE, 3000);
  check(y.path === 'relay', `${t}: and the other is told why (${text(y)})`);
  await flows(t, a, b);
  noErrors(t, a, b);
  await close(a, b);
  slow.close();
  r.child.kill('SIGTERM');
}

async function offThere({ browser, other, web }) {
  for (const [first, second, whys] of [[true, false, [WHY.OFF_THERE, WHY.OFF_HERE]], [false, true, [WHY.OFF_HERE, WHY.OFF_THERE]]]) {
    const t = `direct paths off on the ${first ? 'second' : 'first'} page`;
    const r = await relay();
    const a = await open(browser, web, r, null, { direct: first });
    const b = await open(other, web, r, await a.room(), { direct: second });
    await Promise.all([a.until(2, 'its reason', (p) => p.why === whys[0]), b.until(1, 'its reason', (p) => p.why === whys[1])]);
    check(true, `${t}: ${text(await a.peer(2))}; ${text(await b.peer(1))}`);
    noErrors(t, a, b);
    await close(a, b);
    r.child.kill('SIGTERM');
  }
}

async function noWebrtc({ browser, other, web }) {
  const t = 'a page without WebRTC';
  const r = await relay();
  const a = await open(browser, web, r, null);
  const b = await open(other, web, r, await a.room(), { initScript: () => { delete window.RTCPeerConnection; } });
  await Promise.all([a.until(2, 'its reason', (p) => p.why === WHY.NO_WEBRTC_THERE), b.until(1, 'its reason', (p) => p.why === WHY.NO_WEBRTC_HERE)]);
  check(true, `${t}: ${text(await a.peer(2))}; ${text(await b.peer(1))}`);
  noErrors(t, a, b);
  await close(a, b);
  r.child.kill('SIGTERM');
}

// WebRTC is there to be seen, but no connection can be made (an extension, a
// setting): each side hears the truth.
async function brokenWebrtc({ browser, other, web }) {
  for (const brokenFirst of [false, true]) {
    const t = `a ${brokenFirst ? 'first' : 'second'} page whose RTCPeerConnection throws`;
    const r = await relay();
    const broken = { initScript: () => { window.RTCPeerConnection = function () { throw new Error('blocked'); }; } };
    const a = await open(browser, web, r, null, brokenFirst ? broken : {});
    const b = await open(other, web, r, await a.room(), brokenFirst ? {} : broken);
    const [bad, good, o, p] = brokenFirst ? [a, b, 2, 1] : [b, a, 1, 2];
    await Promise.all([bad.until(o, 'its reason', (x) => x.why === WHY.NO_WEBRTC_HERE),
      good.until(p, 'its reason', (x) => x.why === WHY.NO_WEBRTC_THERE)]);
    check(true, `${t}: ${text(await bad.peer(o))}; ${text(await good.peer(p))}`);
    await flows(t, a, b);
    noErrors(t, a, b);
    await close(a, b);
    r.child.kill('SIGTERM');
  }
}

// A released page and a new one, each of them first once.
async function released({ browser, other, web }, name, old) {
  for (const newFirst of [true, false]) {
    // direct: on the released page, on the new one; args: of the relay.
    for (const c of [
      { oldDirect: true, newDirect: true, path: 'direct', why: WHY.NONE },
      { oldDirect: false, newDirect: true, path: 'relay', why: WHY.REFUSED },
      { oldDirect: true, newDirect: false, path: 'relay', why: WHY.OFF_HERE },
      { oldDirect: true, newDirect: true, path: 'relay', why: WHY.NO_ANSWER, args: ['-direct=off'] },
    ]) {
      const t = `${name} ${newFirst ? 'second' : 'first'}, direct ${c.oldDirect ? 'on' : 'off'} there and ${c.newDirect ? 'on' : 'off'} here${c.args ? ', relay -direct=off' : ''}`;
      const r = await relay(c.args);
      const sides = [{ web, direct: c.newDirect }, { web: old, direct: c.oldDirect }];
      if (!newFirst) sides.reverse();
      const a = await open(browser, sides[0].web, r, null, { direct: sides[0].direct });
      const b = await open(other, sides[1].web, r, await a.room(), { direct: sides[1].direct });
      const [mine, theirs, o, p] = newFirst ? [a, b, 2, 1] : [b, a, 1, 2];
      await mine.until(o, `${t}: ${c.path}, why ${c.why}`, (x) => x.path === c.path && x.why === c.why);
      // Echoes have gone out for a while by now, unanswered.
      await sleep(5000);
      const x = await mine.peer(o), s = await theirs.state();
      check(x.path === c.path && x.why === c.why && x.rtt === -1, `${t}: ${text(x)}`);
      check(s.peers[p].path === c.path && s.stats.unroutable === 0 && s.bad === 0,
        `${t}: and the released page goes on as before (${s.peers[p].path}, ${s.stats.unroutable} unroutable)`);
      await flows(t, a, b);
      // The new page turns them off with the path up: its DOWN carries a byte
      // the released page does not know. And on again.
      if (c.path === 'direct') {
        await mine.cmd('off');
        await theirs.until(p, `${t}: the released page goes back`, (y) => y.path === 'relay');
        await flows(`${t}, turned off`, a, b);
        const z = await theirs.state();
        check(z.stats.unroutable === 0 && z.bad === 0 && z.stats.direct_down === 1,
          `${t}: turned off here, the released page takes the DOWN (${JSON.stringify(z.stats)})`);
        await mine.cmd('on');
        await Promise.all([mine.until(o, 'direct again', (y) => y.path === 'direct', 40000),
          theirs.until(p, 'direct again', (y) => y.path === 'direct', 40000)]);
        check(true, `${t}: and on again: direct`);
      }
      noErrors(t, a, b);
      await close(a, b);
      r.child.kill('SIGTERM');
    }
  }
}

async function main() {
  const web = { server: await serveWeb(), isNew: true };
  const old = [];
  for (const [name, dir] of OLD) old.push([name, { server: await serveWeb(dir) }]);
  const browser = await launchBrowser(FIRST);
  const other = SECOND === FIRST ? browser : await launchBrowser(SECOND);
  console.log(`first page: ${FIRST} ${browser.version()}; second: ${SECOND} ${other.version()}`);
  const env = { browser, other, web };
  await twoNew(env);
  await offThere(env);
  await noWebrtc(env);
  await brokenWebrtc(env);
  await Promise.all(old.map(([name, o]) => released(env, name, o)));
  await browser.close();
  if (other !== browser) await other.close();
  web.server.close();
  old.forEach(([, o]) => o.server.close());
}

withTimeout(main(), 7.5 * 60000, 'the test').then(() => {
  console.log(failureCount() ? `\n${failureCount()} check(s) FAILED` : '\nall connection-detail checks passed');
  process.exit(failureCount() ? 1 : 0);
}, (e) => { console.error('ERROR:', e); process.exit(1); });
