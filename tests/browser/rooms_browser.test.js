// SPDX-License-Identifier: MIT
//
// Browser test for the room list (doco/17-room-list.md): a page running the
// Emscripten relay_peer creates a listed room, the relay's /rooms page shows it,
// and a second page clicks Join there and exchanges datagrams with the first.
// Also, for each released version given: the new client against its relay, which
// knows nothing of listing; its client against the new relay; and, if it was
// built for the browser, its page on a direct path to a new one that lists its
// room.
//
//   node rooms_browser.test.js --relay-bin PATH --peer-bin PATH --web-dir DIR
//        [--old NAME=DIR[,NAME=DIR]] [--browser chromium|firefox]
//
// Each DIR holds that version's vnet-relay and relay_peer, and maybe wasm/.
'use strict';
const http = require('http');
const net = require('net');
const { arg, COUNT, RELAY_BIN, PEER_BIN, check, failureCount, withTimeout, launchBrowser, startRelay, getJSON,
  startPeer, serveWeb, openPeerPage, pageResult, pageRoom } = require('./harness');

const BROWSER = arg('browser', 'chromium');
const OLD = arg('old', '').split(',').filter(Boolean).map((s) => {
  const [name, dir] = s.split('=');
  return { name, relayBin: `${dir}/vnet-relay`, peerBin: `${dir}/relay_peer`, webDir: `${dir}/wasm` };
});

// Text a stranger could put on the page. It must arrive as text.
const HOSTILE = '<img src=x onerror="window.__xss=1"> \'&amp;\' <script>__xss=2</script>';
const FILES = ['doom2.wad', "Bob's maps.wad"];

const children = [];
process.on('exit', () => children.forEach((c) => c.kill('SIGTERM')));
setTimeout(() => { console.error('ERROR: watchdog: still running after 8 minutes'); process.exit(1); }, 8 * 60000).unref();

async function relayWith(args) {
  const r = await startRelay(args);
  children.push(r.child);
  return r;
}
const logLine = (p, re, ms = 20000) => withTimeout(p.page.waitForFunction(
  (src) => window.vnetLog && window.vnetLog.find((l) => new RegExp(src).test(l)), re.source, { timeout: ms, polling: 20 })
  .then((h) => h.jsonValue()), ms + 1000, 'a line ' + re);

// A page that creates a listed room. `params` is [name, value] pairs.
async function openHostPage(browser, webOrigin, params) {
  const ctx = await browser.newContext();
  const page = await ctx.newPage();
  const errors = [];
  page.on('pageerror', (e) => errors.push(String(e)));
  await page.goto(`${webOrigin}/relay_peer.html?${new URLSearchParams(params)}`);
  return { ctx, page, errors };
}

async function joinFromTheList(browser, relay, webOrigin) {
  console.log(`${BROWSER}: a listed room, and Join on the relay's page`);
  const host = await openHostPage(browser, webOrigin, [['relay', `ws://${relay.http}/vnet`], ['count', String(COUNT)],
    ['timeout', '60000'], ['list', 'Doom'], ['info', HOSTILE], ['maxplayers', '4'], ...FILES.map((f) => ['file', f])]);
  const { code } = await pageRoom(host);
  check(await logLine(host, /^LISTING listed/) === 'LISTING listed refused=0', 'the host page says the room is listed');

  const ctx = await browser.newContext();
  const page = await ctx.newPage();
  const errors = [];
  page.on('pageerror', (e) => errors.push(String(e)));
  page.on('dialog', (d) => { errors.push('a dialog: ' + d.message()); d.dismiss(); });
  const row = page.locator('tbody tr', { hasText: code });
  const end = Date.now() + 15000;  // the relay keeps the page's content for 2 s
  do {
    await page.goto(`http://${relay.http}/rooms`);
  } while (!(await row.locator('a').count()) && Date.now() < end && !(await page.waitForTimeout(250)));
  check(await row.count() === 1, `/rooms shows room ${code}`);
  check(await row.locator('.game').innerText() === 'Doom', 'with its game');
  check((await row.locator('.n').innerText()).startsWith('1 / 4'), 'with one player of four');
  check(await row.locator('.info').innerText() === HOSTILE, 'the text is shown as it was written: ' +
    JSON.stringify(await row.locator('.info').innerText()));
  check(await page.locator('img, script, .info *:not(bdi)').count() === 0, 'and made no elements');
  check(await page.evaluate(() => window.__xss === undefined), 'and ran nothing');
  const json = await getJSON(relay.http, '/rooms.json');
  const listed = json.rooms.find((r) => r.code === code);
  check(listed && listed.info === HOSTILE && listed.join_url === await row.locator('a').getAttribute('href'),
    'rooms.json says the same ' + JSON.stringify(listed));

  await row.getByRole('link', { name: 'Join' }).click();
  await page.waitForURL((u) => u.origin === webOrigin);
  const guest = { ctx, page, errors };
  const [rh, rg] = await Promise.all([pageResult(host), pageResult(guest)]);
  check(rg.ok && rg.role === 'guest' && rg.room === code, 'the page behind Join is in the same room ' + JSON.stringify(rg));
  check(rg.received === COUNT && rh.ok && rh.received === COUNT, `and ${COUNT} datagrams went each way ` + JSON.stringify(rh));
  const files = await logLine(guest, /^FILES /);
  check(files === 'FILES ' + JSON.stringify(FILES), 'with the game\'s own parameters unchanged: ' + files);
  check(host.errors.length === 0 && errors.length === 0, 'no page errors ' + host.errors.concat(errors).join('; '));
  await host.ctx.close();
  await ctx.close();
}

// The longest text and the longest link arrive whole from a browser. Over
// WebTransport they are the only control frames of more than 64 bytes.
async function longest(browser, relay, webOrigin) {
  const transports = [['relay-ws', { backend: 'ws' }, `ws://${relay.http}/vnet`]];
  if (BROWSER === 'chromium') {
    transports.push(['relay-wt', { backend: 'wt', cert: relay.certHash }, `https://${relay.wt}/vnet`]);
  }
  for (const [transport, extra, url] of transports) {
    console.log(`${BROWSER}: the longest text and link over ${transport}`);
    const info = '\u{1F3AE}'.repeat(100);  // 400 bytes
    const params = [['relay', url], ...Object.entries(extra), ['count', String(COUNT)], ['timeout', '60000']];
    // The link the page will make (see shell.html), filled up to 1024 bytes.
    const link = (pad) => `${webOrigin}/relay_peer.html?` + [...['relay', 'backend', 'cert', 'count', 'timeout']
      .map((k) => params.find((p) => p[0] === k)).filter(Boolean)
      .map(([k, v]) => `${k}=${encodeURIComponent(v)}`), `file=${pad}`, 'room={code}'].join('&');
    const pad = 'p'.repeat(1024 - link('').length);
    const host = await openHostPage(browser, webOrigin, [...params, ['list', 'Long'], ['info', info], ['file', pad]]);
    const { code, line } = await pageRoom(host);
    check(line.endsWith(' ' + transport), `hosting over ${transport}`);
    check(await logLine(host, /^LISTING listed/) === 'LISTING listed refused=0', 'listed');
    let listed;
    const end = Date.now() + 15000;
    do {
      await host.page.waitForTimeout(250);
      listed = (await getJSON(relay.http, '/rooms.json')).rooms.find((r) => r.code === code);
    } while (!(listed && listed.join_url) && Date.now() < end);
    const want = link(pad).replace('{code}', code);
    check(want.length === 1024 && listed && listed.join_url === want,
      `a link of ${want.length} bytes is listed intact ` + JSON.stringify(listed && listed.join_url));
    check(listed && listed.info === info, 'and a text of 400 bytes');
    check(host.errors.length === 0, 'no page errors ' + host.errors.join('; '));
    await host.ctx.close();
  }
}

// What the page looks like with awkward rooms on it: the longest name without a
// space beside ordinary rooms, and text whose accents pile up far beyond its
// line.
async function layout(browser, relay, webOrigin) {
  console.log(`${BROWSER}: the page's layout`);
  const wide = 'M'.repeat(32);
  const stacked = 'Z' + '\u0301'.repeat(49) + '\u0323'.repeat(50);
  const rooms = [['Doom II', 'MAP01 co-op'], [wide, 'ctf'], ['Quake 2', stacked], ['UT2004', 'gjpqy שלום']];
  const hosts = [];
  for (const [game, info] of rooms) {
    const h = startPeer(relay.udp, null, ['--list', game, '--info', info, '--join-url', `${webOrigin}/?j={code}`]);
    hosts.push(h);
    children.push(h.child);
    await withTimeout(h.entered, 15000, 'a host');
  }
  const end = Date.now() + 15000;
  let listed;
  do {
    await new Promise((r) => setTimeout(r, 250));
    listed = (await getJSON(relay.http, '/rooms.json')).rooms.filter((r) => hosts.some((h) => h.code === r.code));
  } while (!(listed.length === rooms.length && listed.every((r) => r.info && r.join_url)) && Date.now() < end);

  for (const width of [390, 641, 768, 1280]) {
    const ctx = await browser.newContext({ viewport: { width, height: 900 } });
    const page = await ctx.newPage();
    await page.goto(`http://${relay.http}/rooms`);
    // A font in which accents stack, if the machine has it. (The page's policy
    // lets a script's style through, not a style sheet.)
    await page.evaluate(() => (document.body.style.fontFamily = '"DejaVu Serif",FreeSerif,serif'));
    check(await page.evaluate(() => document.documentElement.scrollWidth <= document.documentElement.clientWidth),
      `${width} px: no sideways scrolling`);
    const row = (h) => page.locator('tbody tr', { hasText: h.code });
    // Table rows are two lines at most; the phone's cards have three parts.
    const most = width > 640 ? 75 : 140;
    for (const i of [0, 2]) {
      const box = await row(hosts[i]).boundingBox();
      check(box.height <= most, `${width} px: the row of ${rooms[i][0]} is ${Math.round(box.height)} px high`);
    }
    // Its neighbours look the same whether the accents are there or not. (Less
    // their edges: rounded corners are not drawn to the same pixel every time.)
    const inside = async () => {
      const shots = [];
      for (const i of [0, 1, 3]) {
        const b = await row(hosts[i]).boundingBox();
        shots.push(await page.screenshot({ clip: { x: b.x + 4, y: b.y + 4, width: b.width - 8, height: b.height - 8 } }));
      }
      return shots;
    };
    const before = await inside();
    await row(hosts[2]).locator('.info bdi').evaluate((e) => (e.textContent = 'Z'));
    const after = await inside();
    check(before.every((shot, i) => shot.equals(after[i])), `${width} px: stacked accents stay in their own box`);
    await ctx.close();
  }
  hosts.forEach((h) => h.child.kill('SIGTERM'));
}

// What the relay sends stops arriving, so the page's client gives up. Its
// WebSocket would go on answering the relay's pings if it were left open, and
// the room would stay listed.
async function stalled(browser, relay, webOrigin) {
  console.log(`${BROWSER}: a listed room whose client times out`);
  const [host, port] = relay.http.split(':');
  let deaf = false;
  const sockets = [];
  const proxy = net.createServer((page) => {
    const up = net.connect(Number(port), host);
    sockets.push(page, up);
    page.on('data', (d) => up.write(d));
    up.on('data', (d) => { if (!deaf) page.write(d); });
    page.on('close', () => up.destroy());
    up.on('close', () => page.destroy());
    page.on('error', () => {});
    up.on('error', () => {});
  });
  await new Promise((r) => proxy.listen(0, '127.0.0.1', r));
  const p = await openHostPage(browser, webOrigin, [['relay', `ws://127.0.0.1:${proxy.address().port}/vnet`],
    ['timeout', '60000'], ['list', 'Stalled']]);
  const { code } = await pageRoom(p);
  await logLine(p, /^LISTING listed/);
  const listed = async () => (await getJSON(relay.http, '/rooms.json')).rooms.some((r) => r.code === code);
  await new Promise((r) => setTimeout(r, 2100));  // the list is kept for 2 s
  check(await listed(), 'the room is listed');
  deaf = true;
  const r = await pageResult(p);
  check(r.ok === false, 'the client gives up ' + JSON.stringify(r));
  const end = Date.now() + 5000;
  while (await listed() && Date.now() < end) await new Promise((x) => setTimeout(x, 250));
  check(!(await listed()), 'and its room is off the list');
  // The page closes its WebSocket, but the relay's answer to that does not get
  // through, only the end of the connection: Firefox sometimes reports it so.
  const cut = /^(Error: )?The connection to ws:\/\/127\.0\.0\.1:\d+\/vnet was interrupted while the page was loading\.$/;
  const errors = p.errors.filter((e) => BROWSER !== 'firefox' || !cut.test(e));
  check(errors.length === 0, 'no page errors ' + errors.join('; '));
  await p.ctx.close();
  sockets.forEach((s) => s.destroy());
  proxy.close();
}

// The new client on the old relay: it stays in its room and says UNSUPPORTED.
async function oldRelay(browser, webOrigin, old) {
  console.log(`${BROWSER}: the relay of vnet ${old.name}`);
  const relay = await startRelayOld(old, ['-wt', '127.0.0.1:0', '-dev-cert']);
  const listArgs = ['--list', 'Doom', '--info', 'x', '--join-url', 'https://a.example/?j={code}'];

  const native = startPeer(relay.udp, null, listArgs);
  const lines = [];
  const unsupported = new Promise((resolve) => native.child.stdout.on('data', (d) => {
    lines.push(String(d));
    if (/LISTING unsupported/.test(lines.join(''))) resolve(true);
  }));
  check(await withTimeout(unsupported, 20000, 'the native host to give up'), 'UDP: listing is unsupported');
  const guest = startPeer(relay.udp, native.code);
  await withTimeout(guest.entered.then(() => guest.exited), 45000, 'the native guest');
  await withTimeout(native.exited, 20000, 'the native host');
  check(native.result && native.result.ok && guest.result && guest.result.ok, 'UDP: and the room works ' +
    JSON.stringify([native.result, guest.result]));

  const kinds = [['WebSocket', { backend: 'ws' }, `ws://${relay.http}/vnet`, 'relay-ws']];
  if (BROWSER === 'chromium') {
    kinds.push(['WebTransport', { backend: 'wt', cert: relay.certHash }, `https://${relay.wt}/vnet`, 'relay-wt']);
  }
  for (const [name, extra, url, transport] of kinds) {
    const host = await openPeerPage(browser, webOrigin, url, null,
      { ...extra, list: 'Doom', info: 'x', timeout: '60000' });
    const { line } = await pageRoom(host);
    check(line.endsWith(' ' + transport), `${name}: hosting over ${transport}`);
    check(await logLine(host, /^LISTING (listed|unsupported)/) === 'LISTING unsupported refused=0',
      `${name}: listing is unsupported`);
    const g = startPeer(relay.udp, line.split(' ')[1]);
    await withTimeout(g.entered.then(() => g.exited), 45000, 'the native guest');
    const r = await pageResult(host);
    check(r.ok && g.result && g.result.ok && r.received === COUNT, `${name}: and the room works ` + JSON.stringify(r));
    await host.ctx.close();
  }
}

// startRelay() of the harness, with the old program.
async function startRelayOld(old, args) {
  const { spawn } = require('child_process');
  const readline = require('readline');
  const child = spawn(old.relayBin, ['-udp', '127.0.0.1:0', '-http', '127.0.0.1:0', '-stats', '127.0.0.1:0', ...args],
    { stdio: ['ignore', 'pipe', 'inherit'], env: { PATH: process.env.PATH } });
  children.push(child);
  return withTimeout(new Promise((resolve, reject) => {
    readline.createInterface({ input: child.stdout }).on('line', (line) => {
      const m = /^LISTEN udp=(\S+) http=(\S+) stats=(\S+) wt=(\S*) wt_cert_sha256=(\S*)/.exec(line);
      if (m) resolve({ child, udp: m[1], http: m[2], stats: m[3], wt: m[4], certHash: m[5] });
    });
    child.on('exit', (c) => reject(new Error('the old relay exited early: ' + c)));
  }), 15000, 'the old relay to start');
}

const statusOf = (hostport, p) => new Promise((resolve, reject) => {
  http.get(`http://${hostport}${p}`, (res) => { res.resume(); resolve(res.statusCode); }).on('error', reject);
});

// The old client on the new relay works as before and is not listed.
async function oldClient(relay, old) {
  console.log(`the client of vnet ${old.name} on the new relay`);
  const run = (room) => {
    const { spawn } = require('child_process');
    const p = spawn(old.peerBin, ['--relay', relay.udp, '--count', String(COUNT), ...(room ? ['--room', room] : [])],
      { stdio: ['ignore', 'pipe', 'inherit'] });
    children.push(p);
    let out = '';
    p.stdout.on('data', (d) => (out += d));
    return { out: () => out, exited: new Promise((resolve) => p.on('close', resolve)) };
  };
  const host = run(null);
  const code = await withTimeout((async () => {
    let m;
    while (!(m = /^ROOM (\S+)/m.exec(host.out()))) await new Promise((r) => setTimeout(r, 20));
    return m[1];
  })(), 15000, 'the old host');
  const before = await getJSON(relay.http, '/rooms.json');
  const guest = run(code);
  const codes = await withTimeout(Promise.all([host.exited, guest.exited]), 40000, 'the old clients');
  check(codes[0] === 0 && codes[1] === 0, 'it creates and joins a room');
  check(before.rooms.every((r) => r.code !== code), 'which is not listed');
}

// A page of the old version and a new one that lists its room, both with direct
// paths on, still find each other.
async function oldDirect(browser, relay, webOrigin, old) {
  console.log(`${BROWSER}: a direct path between vnet ${old.name} and a listed room`);
  const oldWeb = await serveWeb(old.webDir);
  const url = `ws://${relay.http}/vnet`;
  // No STUN server: two pages on this machine need none.
  const extra = { backend: 'ws', direct: '1', stun: 'none', timeout: '60000' };
  const host = await openPeerPage(browser, webOrigin, url, null, { ...extra, list: 'Direct' });
  const { code } = await pageRoom(host);
  check(await logLine(host, /^LISTING listed/) === 'LISTING listed refused=0', 'the new host is listed');
  const guest = await openPeerPage(browser, `http://127.0.0.1:${oldWeb.address().port}`, url, code, extra);
  const [rh, rg] = await Promise.all([pageResult(host), pageResult(guest)]);
  check(rh.ok && rg.ok && rh.received === COUNT && rg.received === COUNT,
    `${COUNT} datagrams each way ` + JSON.stringify([rh, rg]));
  check(rh.direct_sent >= COUNT && rg.direct_sent >= COUNT && rh.direct_received > 0 && rg.direct_received > 0,
    'all the numbered ones went directly');
  check(host.errors.length === 0 && guest.errors.length === 0, 'no page errors ' + host.errors.concat(guest.errors));
  await host.ctx.close();
  await guest.ctx.close();
  oldWeb.close();
}

async function main() {
  const web = await serveWeb();
  const webOrigin = `http://127.0.0.1:${web.address().port}`;
  const browser = await launchBrowser(BROWSER);
  try {
    const relay = await relayWith(['-rooms', '-rooms-link-sites', webOrigin, '-wt', '127.0.0.1:0', '-dev-cert']);
    await joinFromTheList(browser, relay, webOrigin);
    await longest(browser, relay, webOrigin);
    await layout(browser, relay, webOrigin);
    await stalled(browser, relay, webOrigin);
    for (const old of OLD) {
      await oldClient(relay, old);
      if (require('fs').existsSync(`${old.webDir}/relay_peer.html`)) await oldDirect(browser, relay, webOrigin, old);
    }
    check(await statusOf((await relayWith([])).http, '/rooms') === 404, 'without -rooms there is no page');
    for (const old of OLD) await oldRelay(browser, webOrigin, old);
  } finally {
    await browser.close();
    web.close();
    children.forEach((c) => c.kill('SIGTERM'));
  }
}

if (!RELAY_BIN || !PEER_BIN) { console.error('--relay-bin, --peer-bin and --web-dir are required'); process.exit(2); }
main().then(() => {
  const n = failureCount();
  console.log(n ? `${n} FAILED` : 'all passed');
  process.exit(n ? 1 : 0);
}, (e) => { console.error(e); process.exit(1); });
