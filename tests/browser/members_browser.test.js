// SPDX-License-Identifier: MIT
//
// Browser test for who is in the room (doco/19-member-notices.md): pages running
// the Emscripten relay_peer with --members share a room, over a WebSocket and
// over WebTransport, and are told who came and went. A closed tab is known to the
// others within 2 s. Also, for each released version given: a new page on its
// relay, which knows nothing of this, and its clients on the new relay.
//
//   node members_browser.test.js --relay-bin PATH --web-dir DIR --peer-bin PATH
//        [--old NAME=DIR[,NAME=DIR]] [--browser chromium|firefox]
//
// Each DIR holds that version's vnet-relay and relay_peer, and maybe wasm/.
'use strict';
const fs = require('fs');
const { spawn } = require('child_process');
const readline = require('readline');
const { arg, check, failureCount, withTimeout, launchBrowser, startRelay, getJSON, serveWeb, openPeerPage,
  pageResult, pageRoom } = require('./harness');

const BROWSER = arg('browser', 'chromium');
const OLD = arg('old', '').split(',').filter(Boolean).map((s) => {
  const [name, dir] = s.split('=');
  return { name, relayBin: `${dir}/vnet-relay`, peerBin: `${dir}/relay_peer`, webDir: `${dir}/wasm` };
});
const PEER_BIN = arg('peer-bin');
const WITHIN_MS = 2000;  // a closed tab is known to the others

const children = [];
process.on('exit', () => children.forEach((c) => c.kill('SIGTERM')));
setTimeout(() => { console.error('ERROR: watchdog: still running after 8 minutes'); process.exit(1); }, 8 * 60000).unref();

async function relayWith(args, bin) {
  const r = await startRelay(args, bin);
  children.push(r.child);
  return r;
}
// The page's log has `line` (a RegExp) at least `times` times: the ms it took.
async function logged(p, re, times = 1, ms = 20000) {
  const from = Date.now();
  try {
    await p.page.waitForFunction(([src, n]) => window.vnetLog && window.vnetLog.filter((l) => new RegExp(src).test(l)).length >= n,
      [re.source, times], { timeout: ms, polling: 20 });
  } catch (e) {
    throw new Error(`no ${times} x ${re} in the page's log: ` + JSON.stringify(await p.page.evaluate(() => window.vnetLog)));
  }
  return Date.now() - from;
}
const notices = (p) => p.page.evaluate(() => window.vnetLog.filter((l) => /^(JOINED|LEFT) /.test(l)));
const count = (p, re) => p.page.evaluate((src) => window.vnetLog.filter((l) => new RegExp(src).test(l)).length, re.source);

async function closedTab(browser, webOrigin, relay, transport, url, extra) {
  console.log(`${BROWSER}: who is in the room, over ${transport}`);
  const open = (room, more = {}) => openPeerPage(browser, webOrigin, url, room,
    { members: '1', count: '5', timeout: '120000', ...extra, ...more });
  const host = await open(null);
  const { code, line } = await pageRoom(host);
  check(line.endsWith(' ' + transport), `hosting over ${transport}`);
  await logged(host, /^MEMBERS 1$/);
  const a = await open(code);
  await pageRoom(a);
  await logged(host, /^JOINED 10\.0\.0\.2 id=2 before=0$/);
  await logged(a, /^JOINED 10\.0\.0\.1 id=1 before=1$/);
  const b = await open(code);
  await pageRoom(b);
  await logged(host, /^JOINED 10\.0\.0\.3 id=3 before=0$/);
  await logged(a, /^JOINED 10\.0\.0\.3 id=3 before=0$/);
  await logged(b, /^MEMBERS 3$/);
  check(JSON.stringify(await notices(b)) === JSON.stringify(
    ['JOINED 10.0.0.1 id=1 before=1', 'JOINED 10.0.0.2 id=2 before=1']),
  'the newest is told who was there: ' + JSON.stringify(await notices(b)));

  // A tab is closed: nothing of the page gets to say goodbye.
  let t0 = Date.now();
  await a.page.close();
  await logged(host, /^LEFT 10\.0\.0\.2 id=2 why=closed$/);
  await logged(b, /^LEFT 10\.0\.0\.2 id=2 why=closed$/);
  let took = Date.now() - t0;
  check(took <= WITHIN_MS, `${transport}: a closed tab was reported as closed to the others after ${took} ms`);
  await logged(host, /^MEMBERS 2$/, 2);

  // A page that is reloaded is another player: the old one left.
  await a.ctx.close();
  // (Below, a tab is closed before its context: closing a context can stop the
  // browser's networking before it has said that the connection is closed.)
  // (Firefox closes a reloaded page's WebTransport session only some seconds
  // later, so the new page is in the room first, at another address.)
  const late = BROWSER === 'firefox' && transport === 'relay-wt';
  const reload = async (p, addr, old) => {
    const from = (await notices(host)).length;
    await p.page.reload();
    await pageRoom(p);
    await logged(host, new RegExp(`^LEFT 10\\.0\\.0\\.${addr} id=${old} why=closed$`));
    await logged(host, new RegExp(`^JOINED 10\\.0\\.0\\.\\d id=${old + 1} before=0$`));
    return (await notices(host)).slice(from);
  };
  let seen = await reload(b, 3, 3);
  check(seen.length === 2, 'a reloaded page left, and another joined: ' + JSON.stringify(seen));
  await b.page.close();
  await logged(host, /id=4 why=closed$/);
  await b.ctx.close();

  // With nobody else, the reloaded page gets its old address again.
  const c = await open(code);
  await pageRoom(c);
  await logged(host, /^JOINED 10\.0\.0\.2 id=5 before=0$/);
  seen = await reload(c, 2, 5);
  const want = late ? ['JOINED 10.0.0.3 id=6 before=0', 'LEFT 10.0.0.2 id=5 why=closed']
    : ['LEFT 10.0.0.2 id=5 why=closed', 'JOINED 10.0.0.2 id=6 before=0'];
  check(JSON.stringify(seen) === JSON.stringify(want), late
    ? 'reloaded, it joins and then the old one leaves: ' + JSON.stringify(seen)
    : 'reloaded at its old address: left, then joined with another id: ' + JSON.stringify(seen));
  await c.page.close();
  await logged(host, /id=6 why=closed$/);
  await c.ctx.close();

  // Leaving on purpose (vnet_destroy).
  const d = await open(code, { leaveafter: '1500' });
  await pageRoom(d);
  await logged(d, /^LEAVING$/);
  await logged(host, /^LEFT 10\.0\.0\.2 id=7 why=/);
  check(await count(host, /^LEFT 10\.0\.0\.2 id=7 why=bye$/) === 1,
    `${transport}: a page that left is reported as that: ` + JSON.stringify((await notices(host)).slice(-1)));
  await d.ctx.close();

  // A crashed page is a closed one. (Only Chromium can be told to crash.)
  if (BROWSER === 'chromium') {
    const e = await open(code);
    await pageRoom(e);
    await logged(host, /^JOINED 10\.0\.0\.2 id=8 /);
    const cdp = await e.ctx.newCDPSession(e.page);
    t0 = Date.now();
    cdp.send('Page.crash').catch(() => {});  // (never answered)
    await logged(host, /^LEFT 10\.0\.0\.2 id=8 why=closed$/);
    took = Date.now() - t0;
    check(took <= WITHIN_MS, `${transport}: a crashed page was reported as closed after ${took} ms`);
    await e.ctx.close();
  }
  check(await count(host, /why=(timeout|unknown)/) === 0 && host.errors.length === 0,
    'no page errors ' + host.errors.join('; '));
  await host.ctx.close();
}

// A page that leaves in its "pagehide" handler (?bye=1), reloaded: the others
// hear BYE at once. Except from Firefox over a WebSocket, which has closed the
// socket before "pagehide" runs: they hear of it at once all the same.
async function reloadWithGoodbye(browser, webOrigin, relay, transport, url, extra) {
  console.log(`${BROWSER}: a reload with the pagehide handler, over ${transport}`);
  const open = (room, more = {}) => openPeerPage(browser, webOrigin, url, room,
    { members: '1', count: '5', timeout: '60000', ...extra, ...more });
  const host = await open(null);
  const { code } = await pageRoom(host);
  await logged(host, /^MEMBERS 1$/);
  const a = await open(code, { bye: '1' });
  await pageRoom(a);
  await logged(host, /^JOINED 10\.0\.0\.2 id=2 /);
  await logged(a, /^MEMBERS 2$/);
  await new Promise((r) => setTimeout(r, 1200));  // (past the room's last round)
  const t0 = Date.now();
  await a.page.reload();
  await logged(host, /^LEFT 10\.0\.0\.2 id=2 why=/);
  const took = Date.now() - t0;
  await logged(host, /^JOINED 10\.0\.0\.\d id=3 /);
  const seen = (await notices(host)).slice(1);
  const why = BROWSER === 'firefox' && transport === 'relay-ws' ? '(bye|closed)' : 'bye';
  check(new RegExp(`^LEFT 10\\.0\\.0\\.2 id=2 why=${why}$`).test(seen[0]) && took <= WITHIN_MS && host.errors.length + a.errors.length === 0,
    `${transport}: a reloaded page that says goodbye is reported as leaving after ${took} ms: ` + JSON.stringify(seen));
  await closeAll(relay, a, host);
}

// Closes the pages and waits until the relay has nobody left, then their
// contexts. A member left behind (closing a context can stop a WebTransport
// close from being sent) would be sent lists during the cases that follow.
async function closeAll(relay, ...pages) {
  for (const p of pages) await p.page.close();
  const end = Date.now() + 25000;
  while ((await getJSON(relay.stats, '/stats')).sessions && Date.now() < end) await new Promise((r) => setTimeout(r, 100));
  for (const p of pages) await p.ctx.close();
}

// A native member of `code`, which stays until it is killed.
function nativeMember(udp, code) {
  const child = spawn(PEER_BIN, ['--relay', udp, '--room', code, '--members', '--timeout', '120000'], { stdio: 'ignore' });
  children.push(child);
  return child;
}

// WebTransport: a list far longer than any other frame on the control stream.
async function fullRoom(browser, webOrigin) {
  console.log(`${BROWSER}: a room of 21 over relay-wt`);
  const relay = await relayWith(['-wt', '127.0.0.1:0', '-dev-cert', '-max-members', '32']);
  const host = await openPeerPage(browser, webOrigin, `https://${relay.wt}/vnet`, null,
    { backend: 'wt', cert: relay.certHash, members: '1', timeout: '120000' });
  const { code } = await pageRoom(host);
  await logged(host, /^MEMBERS 1$/);
  const guests = Array.from({ length: 20 }, () => nativeMember(relay.udp, code));
  await logged(host, /^MEMBERS 21$/);
  check(await count(host, /^JOINED /) === 20 && host.errors.length === 0, 'the page is told of all 20, in lists of up to 89 bytes');
  guests.forEach((g) => g.kill('SIGTERM'));
  await host.ctx.close();
}

// Runs in the page: once window.__flood is set, the next MEMBERS list arrives
// 400 times in one piece, so more of them than the control queue holds are
// queued before C can take any.
function floodScript() {
  if (typeof WebTransport === 'undefined') return;  // (Firefox: about:blank)
  const make = WebTransport.prototype.createBidirectionalStream;
  WebTransport.prototype.createBidirectionalStream = async function (...args) {
    const bs = await make.apply(this, args);
    const reader = bs.readable.getReader();
    let acc = new Uint8Array(0);
    const join = (parts) => {
      const out = new Uint8Array(parts.reduce((n, p) => n + p.length, 0));
      let at = 0;
      for (const p of parts) { out.set(p, at); at += p.length; }
      return out;
    };
    const read = async () => {
      for (;;) {
        const out = [];
        while (acc.length >= 2 && acc.length >= 2 + (acc[0] << 8 | acc[1])) {
          const frame = acc.slice(0, 2 + (acc[0] << 8 | acc[1]));
          acc = acc.slice(frame.length);
          let times = 1;
          if (window.__flood && frame[2] === 0x85) { window.__flood = false; times = window.__flooded = 400; }
          for (let i = 0; i < times; i++) out.push(frame);
        }
        if (out.length) return { done: false, value: join(out) };
        const r = await reader.read();
        if (r.done) return r;
        acc = join([acc, r.value]);
      }
    };
    return { writable: bs.writable, readable: { getReader: () => ({ read }) } };
  };
}

async function unpolledLists(browser, webOrigin, relay) {
  console.log(`${BROWSER}: more lists than the control queue holds, over relay-wt`);
  const host = await openPeerPage(browser, webOrigin, `https://${relay.wt}/vnet`, null,
    { backend: 'wt', cert: relay.certHash, members: '1', timeout: '120000' }, floodScript);
  const { code } = await pageRoom(host);
  await logged(host, /^MEMBERS 1$/);
  await host.page.evaluate(() => { window.__flood = true; });
  const a = nativeMember(relay.udp, code);
  await logged(host, /^MEMBERS 2$/);
  const b = nativeMember(relay.udp, code);
  await logged(host, /^MEMBERS 3$/);
  check(await host.page.evaluate(() => window.__flooded) === 400 && await count(host, /^RESULT .*"ok":false/) === 0 &&
    host.errors.length === 0,
    'the session holds, and the next member is reported: ' + JSON.stringify(await notices(host)));
  a.kill('SIGTERM');
  b.kill('SIGTERM');
  await closeAll(relay, host);
}

// Two pages that exchange their datagrams as they always have; --members on
// each if `members`.
async function pair(browser, webOrigin, relay, members) {
  const url = `ws://${relay.http}/vnet`;
  const extra = { backend: 'ws', count: '20', timeout: '20000', ...(members ? { members: '1' } : {}) };
  const host = await openPeerPage(browser, webOrigin, url, null, extra);
  const { code } = await pageRoom(host);
  const guest = await openPeerPage(browser, webOrigin, url, code, extra);
  const [rh, rg] = await Promise.all([pageResult(host), pageResult(guest)]);
  check(rh.ok && rg.ok && rh.received === 20 && rg.received === 20, 'and their datagrams go both ways ' + JSON.stringify([rh, rg]));
  return { host, guest };
}

async function oldRelay(browser, webOrigin, old) {
  console.log(`${BROWSER}: a new page on the relay of ${old.name}`);
  const relay = await relayWith([], old.relayBin);
  const { host, guest } = await pair(browser, webOrigin, relay, true);
  for (const p of [host, guest]) {
    await logged(p, /^MEMBERS unsupported$/, 1, 15000);
    check((await notices(p)).length === 0 && p.errors.length === 0, 'it says it is not told who is there, and no more');
    await p.ctx.close();
  }
}

// Native and (where built) browser clients of an old version, on the new relay,
// in a room with a member that is told: they notice nothing, and it is told of
// them.
async function oldClient(browser, webOrigin, relay, old) {
  console.log(`${BROWSER}: the clients of ${old.name} on the new relay`);
  const watcher = await openPeerPage(browser, webOrigin, `ws://${relay.http}/vnet`, null,
    { backend: 'ws', members: '1', count: '20', timeout: '60000' });
  const { code } = await pageRoom(watcher);
  await logged(watcher, /^MEMBERS 1$/);  // (so that the old client is not one of those already there)
  const child = spawn(old.peerBin, ['--relay', relay.udp, '--room', code, '--count', '20', '--timeout', '20000'],
    { stdio: ['ignore', 'pipe', 'inherit'] });
  children.push(child);
  const result = withTimeout(new Promise((resolve) => readline.createInterface({ input: child.stdout }).on('line', (l) => {
    if (l.startsWith('RESULT ')) resolve(JSON.parse(l.slice(7)));
  })), 30000, 'the old client');
  const r = await result;
  check(r.ok && r.received === 20, `its native client works as before ` + JSON.stringify(r));
  await logged(watcher, /^JOINED 10\.0\.0\.2 id=2 before=0$/);
  await logged(watcher, /^LEFT 10\.0\.0\.2 id=2 why=bye$/);
  check(true, 'and the new page heard it come and go');
  await watcher.ctx.close();

  if (!fs.existsSync(`${old.webDir}/relay_peer.html`)) return;
  const oldWeb = await serveWeb(old.webDir);
  const before = (await getJSON(relay.stats, '/stats')).members_sent;
  const { host, guest } = await pair(browser, `http://127.0.0.1:${oldWeb.address().port}`, relay, false);
  check((await getJSON(relay.stats, '/stats')).members_sent === before && host.errors.length + guest.errors.length === 0,
    'its pages are sent no list');
  await host.ctx.close();
  await guest.ctx.close();
  oldWeb.close();
}

async function main() {
  const web = await serveWeb();
  const webOrigin = `http://127.0.0.1:${web.address().port}`;
  const browser = await launchBrowser(BROWSER);
  try {
    const relay = await relayWith(['-wt', '127.0.0.1:0', '-dev-cert']);
    await closedTab(browser, webOrigin, relay, 'relay-ws', `ws://${relay.http}/vnet`, { backend: 'ws' });
    await closedTab(browser, webOrigin, relay, 'relay-wt', `https://${relay.wt}/vnet`,
      { backend: 'wt', cert: relay.certHash });
    await reloadWithGoodbye(browser, webOrigin, relay, 'relay-ws', `ws://${relay.http}/vnet`, { backend: 'ws' });
    await reloadWithGoodbye(browser, webOrigin, relay, 'relay-wt', `https://${relay.wt}/vnet`,
      { backend: 'wt', cert: relay.certHash });
    await fullRoom(browser, webOrigin);
    await unpolledLists(browser, webOrigin, relay);
    for (const old of OLD) await oldClient(browser, webOrigin, relay, old);
    for (const old of OLD) await oldRelay(browser, webOrigin, old);
  } finally {
    await browser.close();
    web.close();
    children.forEach((c) => c.kill('SIGTERM'));
  }
}

if (!arg('relay-bin') || !arg('web-dir') || !PEER_BIN) { console.error('--relay-bin, --web-dir and --peer-bin are required'); process.exit(2); }
main().then(() => {
  const n = failureCount();
  console.log(n ? `${n} FAILED` : 'all passed');
  process.exit(n ? 1 : 0);
}, (e) => { console.error(e); process.exit(1); });
