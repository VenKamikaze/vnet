// SPDX-License-Identifier: MIT
//
// Browser test for who is in the room (doco/19-member-notices.md): pages running
// the Emscripten relay_peer with --members share a room, over a WebSocket and
// over WebTransport, and are told who came and went. A closed tab is known to the
// others within 2 s. Also, for each released version given: a new page on its
// relay, which knows nothing of this, and its clients on the new relay.
//
//   node members_browser.test.js --relay-bin PATH --web-dir DIR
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
    for (const old of OLD) await oldClient(browser, webOrigin, relay, old);
    for (const old of OLD) await oldRelay(browser, webOrigin, old);
  } finally {
    await browser.close();
    web.close();
    children.forEach((c) => c.kill('SIGTERM'));
  }
}

if (!arg('relay-bin') || !arg('web-dir')) { console.error('--relay-bin and --web-dir are required'); process.exit(2); }
main().then(() => {
  const n = failureCount();
  console.log(n ? `${n} FAILED` : 'all passed');
  process.exit(n ? 1 : 0);
}, (e) => { console.error(e); process.exit(1); });
