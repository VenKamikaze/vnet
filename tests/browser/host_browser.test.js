// SPDX-License-Identifier: MIT
//
// Browser test for the host's controls (doco/21-host-controls.md): pages running
// the Emscripten relay_peer share a room, and its creator removes, bans and
// closes, over a WebSocket and over WebTransport. A removed page says so, the
// others hear of it within 2 s, a banned address does not get back in, and a
// removed page that takes no notice has no direct path left. The creator gives
// the room a password and locks it: who gets in, and what the relay's page says.
// Also, for each released version given: its pages in a room where somebody is
// removed, its pages and native program at a locked room and at one with a
// password, and a room with a password on its relay.
//
//   node host_browser.test.js --relay-bin PATH --web-dir DIR
//        [--old NAME=DIR[,NAME=DIR]] [--browser chromium|firefox]
//
// Each DIR holds that version's wasm/, relay_peer and vnet-relay.
//
// Every page has the same address as far as the relay can tell, so banning is
// tried through proxies that name another one in X-Forwarded-For.
'use strict';
const { spawn } = require('child_process');
const http = require('http');
const net = require('net');
const { arg, check, failureCount, launchBrowser, startRelay, getJSON, serveWeb, openPeerPage, pageRoom } = require('./harness');

const BROWSER = arg('browser', 'chromium');
const OLD = arg('old', '').split(',').filter(Boolean).map((s) => {
  const [name, dir] = s.split('=');
  return { name, dir, webDir: `${dir}/wasm` };
});
const WITHIN_MS = 2000;  // the others know of a removal

const children = [];
const servers = [];
process.on('exit', () => children.forEach((c) => c.kill('SIGTERM')));
setTimeout(() => { console.error('ERROR: watchdog: still running after 10 minutes'); process.exit(1); }, 10 * 60000).unref();

async function relayWith(args, bin) {
  const r = await startRelay(args, bin);
  children.push(r.child);
  return r;
}
// The page's log has a line that matches `re`: the ms it took.
async function logged(p, re, ms = 20000) {
  const from = Date.now();
  try {
    await p.page.waitForFunction((src) => window.vnetLog && window.vnetLog.some((l) => new RegExp(src).test(l)), re.source,
      { timeout: ms, polling: 20 });
  } catch (e) {
    throw new Error(`no ${re} in the page's log: ` + JSON.stringify(await p.page.evaluate(() => window.vnetLog)));
  }
  return Date.now() - from;
}
const count = (p, re) => p.page.evaluate((src) => window.vnetLog.filter((l) => new RegExp(src).test(l)).length, re.source);
// The session has failed with this sentence: during the exchange or after it.
const failed = (p, sentence) => logged(p, new RegExp(`\\(${sentence}\\)|"relay: ${sentence}"`));
const REMOVED = 'the host has removed this player';
const BANNED = 'banned from the room';
const LOCKED = 'the host has locked the room';
const PASSWORD = 'the room has a password, and this is not it';
const SECRET = 'open sesame & co';
const sleep = (ms) => new Promise((r) => setTimeout(r, ms));
const listed = async (relay) => (await getJSON(relay.http, '/rooms.json')).rooms;
const roomsPage = (relay) => new Promise((resolve, reject) => {
  http.get(`http://${relay.http}/rooms`, (res) => {
    let b = '';
    res.on('data', (d) => (b += d));
    res.on('end', () => resolve(b));
  }).on('error', reject);
});
// The page of rooms is a snapshot: ask until it says this.
async function listedAs(relay, code, want) {
  let row;
  for (let i = 0; i < 100; i++) {
    row = (await listed(relay)).find((r) => r.code === code);
    if (row && want(row)) return row;
    await sleep(100);
  }
  throw new Error('the room list says ' + JSON.stringify(row));
}

// (arg: relay_peer's options, verbatim.)
function opener(browser, webOrigin, url, extra) {
  return async (room, more = {}, args = [], initScript = null) => {
    const q = new URLSearchParams({ members: '1', count: '5', timeout: '90000', ...extra, ...more });
    const add = args.map((a) => '&arg=' + encodeURIComponent(a)).join('');
    const pairs = Object.fromEntries(q);
    // (openPeerPage takes an object, which cannot repeat a key: the options go
    // in the address afterwards.)
    const p = await openPeerPage(browser, webOrigin, url, room, pairs, initScript);
    if (add) await p.page.goto(p.page.url() + add);
    return p;
  };
}

async function removeAndClose(browser, webOrigin, transport, url, extra) {
  console.log(`${BROWSER}: the host removes and closes, over ${transport}`);
  const open = opener(browser, webOrigin, url, extra);
  const host = await open(null, {}, ['--remove', '2:2500', '--close', '9000']);
  const { code, line } = await pageRoom(host);
  check(line.endsWith(' ' + transport), `hosting over ${transport}`);
  const a = await open(code);
  await pageRoom(a);
  await logged(host, /^JOINED 10\.0\.0\.2 /);
  const b = await open(code);
  await pageRoom(b);
  await logged(host, /^HOST remove result=0 10\.0\.0\.2 id=2$/);
  const took = await logged(b, /^LEFT 10\.0\.0\.2 id=2 why=removed$/);
  check(took <= WITHIN_MS, `${transport}: the others hear of a removal after ${took} ms`);
  await failed(a, REMOVED);
  check(await count(a, /room closed|relay unreachable/) === 0, 'and the removed page says that it was removed, not that the room closed');

  await logged(host, /^HOST close result=0$/);
  await failed(b, 'session closed by the relay');
  check(true, 'closing ends the others');
  const late = await open(code);
  await failed(late, LOCKED);
  check(host.errors.length + a.errors.length + b.errors.length + late.errors.length === 0 && await count(host, /^FAILED|"ok":false/) === 0,
    'nobody new gets in, and the host stays: ' + host.errors.join('; '));
  for (const p of [late, b, a, host]) await p.ctx.close();
}

async function lockAndPassword(browser, webOrigin, relay, transport, url, extra) {
  console.log(`${BROWSER}: a password and a lock, over ${transport}`);
  const open = opener(browser, webOrigin, url, extra);
  const host = await open(null, { list: 'hosttest' }, ['--password', SECRET, '--lock', '9000', '--unlock', '15000']);
  const { code } = await pageRoom(host);
  check(await count(host, /^HOST password result=0$/) === 1, 'the code is shown once the password is in force');
  let row = await listedAs(relay, code, (r) => r.password && r.join_url);  // (the link comes last)
  check(row.locked === false && row.join_url.includes(code) && !/sesame|password/i.test(row.join_url),
    'listed with "password": true, and a link without it');
  const text = await roomsPage(relay);
  check(text.includes('>Password<') && !text.includes('sesame'), 'the page says so, and not what it is');

  const none = await open(code);
  await failed(none, PASSWORD);
  const wrong = await open(code, {}, ['--password', 'open sesame']);
  await failed(wrong, PASSWORD);
  const right = await open(code, {}, ['--password', SECRET]);
  await pageRoom(right);
  check(true, 'without it or with another one: no; with it: in');

  await logged(host, /^HOST lock result=0$/);
  row = await listedAs(relay, code, (r) => r.locked);
  check(row.password === true && row.join_url === undefined, 'locked: listed so, and no link');
  check((await roomsPage(relay)).includes('>Locked<'), 'the page says so');
  const late = await open(code, {}, ['--password', SECRET]);
  await failed(late, LOCKED);
  check(await count(right, /relay: |^FAILED/) === 0, 'who is in stays in');

  await host.page.waitForFunction(() => window.vnetLog.filter((l) => l === 'HOST lock result=0').length === 2, null, { timeout: 30000 });
  await listedAs(relay, code, (r) => !r.locked);
  const again = await open(code, {}, ['--password', SECRET]);
  await pageRoom(again);
  check(true, 'opened again');
  const pages = [none, wrong, right, late, again, host];
  check(pages.every((p) => p.errors.length === 0), 'no page errors');
  let printed = 0;
  for (const p of pages) printed += await count(p, /sesame/);
  check(printed === 0, 'no page prints the password');
  for (const p of pages) await p.ctx.close();
}

// AUTO, where WebTransport works: a refusal is an answer, so the page does not
// try again over a WebSocket. And a room without a password lets in who gives one.
async function noSecondTry(browser, webOrigin, relay) {
  console.log(`${BROWSER}: refusals over backend=auto`);
  const open = opener(browser, webOrigin, `ws://${relay.http}/vnet`,
    { backend: 'auto', wt: `https://${relay.wt}/vnet`, cert: relay.certHash, verbose: '1' });
  const host = await open(null, {}, ['--lock', '6000']);
  const { code, line } = await pageRoom(host);
  check(line.endsWith(' relay-wt'), 'AUTO took WebTransport');
  const given = await open(code, {}, ['--password', 'nobody asked']);
  await pageRoom(given);
  check(true, 'a password at a room without one: in');
  await logged(host, /^HOST lock result=0$/);
  const shut = await open(code);
  await failed(shut, LOCKED);
  await sleep(4000);  // longer than AUTO waits before it falls back
  check(await count(shut, /falling back/) === 0 && await shut.page.evaluate(() => window.__wsOpened) === 0,
    'locked: no WebSocket is opened');
  for (const p of [shut, given, host]) await p.ctx.close();

  const host2 = await open(null, {}, ['--password', SECRET]);
  const second = await pageRoom(host2);
  const wrong = await open(second.code, {}, ['--password', 'x']);
  await failed(wrong, PASSWORD);
  await sleep(4000);
  check(await count(wrong, /falling back/) === 0 && await wrong.page.evaluate(() => window.__wsOpened) === 0,
    'wrong password: no WebSocket is opened');
  for (const p of [wrong, host2]) await p.ctx.close();
}

// A released native program, over UDP, to its end: its exit code and output.
function native(bin, args) {
  const child = spawn(bin, args, { stdio: ['ignore', 'pipe', 'inherit'] });
  children.push(child);
  let out = '';
  child.stdout.on('data', (d) => (out += d));
  return new Promise((resolve) => child.on('close', (code) => resolve({ code, out })));
}

// Released joiners cannot give a password, and do not know the new reasons.
async function oldJoiners(browser, webOrigin, relay, old) {
  console.log(`${BROWSER}: ${old.name} joins a room with a password, and a locked one`);
  const web = await serveWeb(old.webDir);
  const oldOrigin = `http://127.0.0.1:${web.address().port}`;
  const url = `ws://${relay.http}/vnet`;
  const now = opener(browser, webOrigin, url, { backend: 'ws' });
  const then = opener(browser, oldOrigin, url, { backend: 'ws' });
  const refused = async () => {
    const s = await getJSON(relay.stats, '/stats');
    return s.joins_refused_password + s.joins_refused_locked;
  };
  const both = async (code, what) => {
    const before = await refused();
    const page = await then(code);
    await failed(page, 'relay protocol error');
    const from = Date.now();
    const udp = await native(`${old.dir}/relay_peer`, ['--relay', relay.udp, '--room', code, '--count', '1', '--timeout', '20000']);
    check(udp.code === 1 && udp.out.includes('relay protocol error') && Date.now() - from < 8000,
      `${what}: ${old.name} says "relay protocol error", over a WebSocket and over UDP, and gives up`);
    await sleep(2500);
    check(await refused() - before === 2, 'having asked once each');
    await page.ctx.close();
  };
  const host = await now(null, {}, ['--password', SECRET]);
  await both((await pageRoom(host)).code, 'a password');
  const locked = await now(null, {}, ['--lock', '1']);
  const { code } = await pageRoom(locked);
  await logged(locked, /^HOST lock result=0$/);
  await both(code, 'locked');
  for (const p of [locked, host]) await p.ctx.close();
  web.close();
}

// A released relay knows nothing of passwords: the room is open, the game hears
// of it, and it is not announced as if it had one.
async function oldRelay(browser, webOrigin, old) {
  console.log(`${BROWSER}: a room with a password on the relay of ${old.name}`);
  const relay = await relayWith(['-rooms'], `${old.dir}/vnet-relay`);
  const open = opener(browser, webOrigin, `ws://${relay.http}/vnet`, { backend: 'ws' });
  const host = await open(null, { list: 'hosttest' }, ['--password', SECRET]);
  await logged(host, /^HOST password result=4$/);
  await sleep(3000);
  check(await count(host, /^ROOM /) === 0 && await count(host, /the room could not be given its password/) === 1,
    'UNSUPPORTED, and no code is shown');
  const s = await getJSON(relay.stats, '/stats');
  check((await listed(relay)).length === 0 && s.rooms === 1 && s.rooms_listed === 0, 'the open room is not listed');
  await host.ctx.close();
  // (The same relay does list a room that asks for no password.)
  const plain = await open(null, { list: 'hosttest' });
  await listedAs(relay, (await pageRoom(plain)).code, () => true);
  check(true, 'one without a password is');
  await plain.ctx.close();
}

// A proxy in front of the relay's WebSocket that says the client is at `address`.
function proxy(relayHttp, address) {
  const [host, port] = relayHttp.split(':');
  const server = http.createServer();
  server.on('upgrade', (req, sock, head) => {
    const up = net.connect(+port, host, () => {
      let s = `GET ${req.url} HTTP/1.1\r\nX-Forwarded-For: ${address}\r\n`;
      for (let i = 0; i < req.rawHeaders.length; i += 2) s += `${req.rawHeaders[i]}: ${req.rawHeaders[i + 1]}\r\n`;
      up.write(s + '\r\n');
      up.write(head);
      sock.pipe(up);
      up.pipe(sock);
    });
    up.on('error', () => sock.destroy());
    sock.on('error', () => up.destroy());
  });
  servers.push(server);
  return new Promise((resolve) => server.listen(0, '127.0.0.1', () => resolve(`ws://127.0.0.1:${server.address().port}/vnet`)));
}

async function ban(browser, webOrigin, relay) {
  console.log(`${BROWSER}: a ban, over relay-ws`);
  const direct = opener(browser, webOrigin, `ws://${relay.http}/vnet`, { backend: 'ws' });
  const one = opener(browser, webOrigin, await proxy(relay.http, '198.51.100.7'), { backend: 'ws' });
  const two = opener(browser, webOrigin, await proxy(relay.http, '198.51.100.8'), { backend: 'ws' });
  const host = await direct(null, {}, ['--ban', '2']);
  const { code } = await pageRoom(host);
  const a = await one(code);
  await logged(host, /^HOST remove result=0 10\.0\.0\.2 id=2$/);
  await failed(a, REMOVED);
  const again = await one(code);
  await failed(again, BANNED);
  check(true, 'the banned address is refused');
  const other = await two(code);
  await pageRoom(other);
  check(await count(other, new RegExp(BANNED)) === 0, 'another address gets in');
  for (const p of [other, again, a, host]) await p.ctx.close();
}

// Over WebTransport there is no proxy: every page has the host's address.
async function ownAddress(browser, webOrigin, url, extra) {
  console.log(`${BROWSER}: a ban of the host's own address, over relay-wt`);
  const open = opener(browser, webOrigin, url, extra);
  const host = await open(null, {}, ['--ban', '2']);
  const { code } = await pageRoom(host);
  const a = await open(code);
  await logged(host, /^HOST remove result=2 10\.0\.0\.2 id=2$/);
  await failed(a, REMOVED);
  const again = await open(code);
  await pageRoom(again);
  check(true, 'removed, not banned: it may come back');
  for (const p of [again, a, host]) await p.ctx.close();
}

// Runs in the page: its connections and what arrives on their channels.
function watchConnections() {
  if (typeof RTCPeerConnection === 'undefined') return;
  window.__pcs = [];
  const Orig = window.RTCPeerConnection;
  window.RTCPeerConnection = function (...args) {
    const pc = new Orig(...args);
    const rec = { pc, got: 0, channel: null };
    window.__pcs.push(rec);
    const make = pc.createDataChannel.bind(pc);
    pc.createDataChannel = (...a) => {
      const ch = make(...a);
      rec.channel = ch;
      ch.addEventListener('message', () => rec.got++);
      return ch;
    };
    return pc;
  };
}
// Runs in the page: a client that takes no notice of an ERROR, nor of its
// connection closing after one.
function deaf() {
  const proto = window.WebSocket.prototype;
  for (const name of ['onmessage', 'onclose', 'onerror']) {
    const d = Object.getOwnPropertyDescriptor(proto, name);
    Object.defineProperty(proto, name, {
      configurable: true,
      get: d.get,
      set(fn) {
        d.set.call(this, fn && function (e) {
          if (name === 'onmessage' && new Uint8Array(e.data)[0] === 0x82) window.__ignored = true;
          else if (!window.__ignored) fn.call(this, e);
        });
      },
    });
  }
}
const channels = (p) => p.page.evaluate(() => window.__pcs.map((r) => ({
  open: !!r.channel && r.channel.readyState === 'open' && r.pc.signalingState !== 'closed', got: r.got })));
const openChannels = (p, n, ms = 30000) => p.page.waitForFunction((k) =>
  (window.__pcs || []).filter((r) => r.channel && r.channel.readyState === 'open' && r.pc.signalingState !== 'closed').length === k,
n, { timeout: ms, polling: 50 });

async function deafClient(browser, webOrigin, relay) {
  console.log(`${BROWSER}: a removed page that takes no notice, on direct paths`);
  const open = opener(browser, webOrigin, `ws://${relay.http}/vnet`, { backend: 'ws', direct: '1' });
  const host = await open(null, {}, ['--remove', '2:8000', '--peer-info'], watchConnections);
  const { code } = await pageRoom(host);
  const a = await open(code, {}, ['--peer-info'], deaf);
  await pageRoom(a);
  await logged(host, /^JOINED 10\.0\.0\.2 /);
  // (Another, to show that only the removed one's path is closed.)
  const b = await open(code, {}, ['--peer-info']);
  await openChannels(host, 2);
  await logged(a, /^PEER 10\.0\.0\.1 path=direct /);
  await logged(b, /^PEER 10\.0\.0\.1 path=direct /);
  await logged(host, /^HOST remove result=0 10\.0\.0\.2 id=2$/);
  // At once: left alone, the removed page gives up by itself only once it has
  // heard nothing from the relay for 15 s.
  await openChannels(host, 1, 3000);
  check(true, 'the host has closed its direct path to the removed page');
  // Its traffic with the host went over that channel: none arrives now.
  const got = (await channels(host)).filter((c) => !c.open).map((c) => c.got);
  await new Promise((r) => setTimeout(r, 2000));
  const after = (await channels(host)).filter((c) => !c.open).map((c) => c.got);
  check(got.length === 1 && got[0] > 0 && after[0] === got[0],
    `and receives nothing more from it (${got[0]} messages before, ${after[0]} two seconds later)`);
  check(await a.page.evaluate(() => window.__ignored === true) && await count(a, /removed/) === 0,
    'while that page knows nothing of it');
  check(host.errors.length + b.errors.length === 0, 'no page errors ' + host.errors.concat(b.errors).join('; '));
  for (const p of [a, b, host]) await p.ctx.close();
}

// Released pages in a room where somebody is removed: they are told it left, and
// go on being told.
async function oldPages(browser, webOrigin, relay, old) {
  console.log(`${BROWSER}: the pages of ${old.name} in a room where somebody is removed`);
  const web = await serveWeb(old.webDir);
  const oldOrigin = `http://127.0.0.1:${web.address().port}`;
  const url = `ws://${relay.http}/vnet`;
  const now = opener(browser, webOrigin, url, { backend: 'ws' });
  const then = opener(browser, oldOrigin, url, { backend: 'ws' });
  const host = await now(null, {}, ['--remove', '3:2500']);
  const { code } = await pageRoom(host);
  const stays = await then(code);
  await pageRoom(stays);
  await logged(host, /^JOINED 10\.0\.0\.2 /);
  const goes = await then(code);
  await logged(stays, /^MEMBERS 3$/);
  await logged(host, /^HOST remove result=0 10\.0\.0\.3 /);
  await logged(stays, /^LEFT 10\.0\.0\.3 id=3 why=/);
  await logged(goes, /relay: |^FAILED/);
  const c = await now(code);
  await logged(stays, /^JOINED 10\.0\.0\.\d id=4 /);
  check(stays.errors.length === 0, 'the one that stays is told it left, and of the next one: ' +
    JSON.stringify(await stays.page.evaluate(() => window.vnetLog.filter((l) => /^(JOINED|LEFT) /.test(l)))));
  for (const p of [c, goes, stays, host]) await p.ctx.close();
  web.close();
}

async function main() {
  const web = await serveWeb();
  const webOrigin = `http://127.0.0.1:${web.address().port}`;
  const browser = await launchBrowser(BROWSER);
  try {
    const relay = await relayWith(['-wt', '127.0.0.1:0', '-dev-cert', '-trust-forwarded-for']);
    await removeAndClose(browser, webOrigin, 'relay-ws', `ws://${relay.http}/vnet`, { backend: 'ws' });
    await removeAndClose(browser, webOrigin, 'relay-wt', `https://${relay.wt}/vnet`, { backend: 'wt', cert: relay.certHash });
    await ban(browser, webOrigin, relay);
    await ownAddress(browser, webOrigin, `https://${relay.wt}/vnet`, { backend: 'wt', cert: relay.certHash });
    await deafClient(browser, webOrigin, relay);
    const rooms = await relayWith(['-wt', '127.0.0.1:0', '-dev-cert', '-rooms', '-rooms-link-sites', webOrigin]);
    await lockAndPassword(browser, webOrigin, rooms, 'relay-ws', `ws://${rooms.http}/vnet`, { backend: 'ws' });
    await lockAndPassword(browser, webOrigin, rooms, 'relay-wt', `https://${rooms.wt}/vnet`, { backend: 'wt', cert: rooms.certHash });
    await noSecondTry(browser, webOrigin, rooms);
    for (const old of OLD) {
      await oldPages(browser, webOrigin, relay, old);
      await oldJoiners(browser, webOrigin, rooms, old);
      await oldRelay(browser, webOrigin, old);
    }
  } finally {
    await browser.close();
    web.close();
    servers.forEach((s) => { s.close(); s.closeAllConnections(); });
    children.forEach((c) => c.kill('SIGTERM'));
  }
}

if (!arg('relay-bin') || !arg('web-dir')) { console.error('--relay-bin and --web-dir are required'); process.exit(2); }
main().then(() => {
  const n = failureCount();
  console.log(n ? `${n} FAILED` : 'all passed');
  process.exit(n ? 1 : 0);
}, (e) => { console.error(e); process.exit(1); });
