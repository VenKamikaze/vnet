// SPDX-License-Identifier: MIT
//
// Browser test for direct peer paths (doco/16-direct-peer-paths.md): Chromium or
// Firefox pages (driven with Playwright) running the Emscripten build of examples/direct_probe.c,
// each in a browser context of its own, plus native members, against a real
// relay. The proof that datagrams really go around the relay is the relay's own
// /stats.
//
//   node direct_browser.test.js --relay-bin PATH --peer-bin PATH --probe-bin PATH
//        --old-probe-bin PATH --web-dir DIR --v070-relay-bin PATH --v070-web-dir DIR
//        [--only WORD[,WORD...]] [--skip WORD[,WORD...]] [--report 0]
//        [--browsers FIRST[,SECOND]] [--firefox-bin PATH]
//
// --browsers (chromium or firefox; chromium by default) says which browser the
// first page of each scenario runs in, and which the second: the first page has
// the lower address, so it makes the offer. --old-probe-bin is direct_probe built with vnet 0.5.0, and the two --v070
// arguments are the relay and the direct_probe page of vnet 0.7.0. The only STUN
// server any page is given is a socket of this test or the relay's own, so
// nothing outside this machine is contacted. The scenarios run
// side by side where they can; "idle" needs more than two minutes by its nature
// (vnet sends the frame that keeps a room open once a minute).
'use strict';
const { spawn, execFileSync } = require('child_process');
const dgram = require('dgram');
const os = require('os');
const readline = require('readline');
const { launchBrowser, arg, check, failureCount, withTimeout, startRelay: startRelayProcess, getJSON, serveWeb,
  openPeerPage, pageResult, pageRoom } = require('./harness');

const PROBE_BIN = arg('probe-bin');
const OLD_PROBE_BIN = arg('old-probe-bin');
const V070_RELAY_BIN = arg('v070-relay-bin');
const V070_WEB_DIR = arg('v070-web-dir');
const ONLY = arg('only', '').split(',').filter(Boolean);
const SKIP = arg('skip', '').split(',').filter(Boolean);
const [FIRST, SECOND = FIRST] = arg('browsers', 'chromium').split(',');
if (!PROBE_BIN || !OLD_PROBE_BIN || !V070_RELAY_BIN || !V070_WEB_DIR) {
  console.error('--probe-bin, --old-probe-bin, --v070-relay-bin and --v070-web-dir are required');
  process.exit(2);
}

// A failed scenario must not leave its relay (or a native member) running.
const children = new Set();
process.on('exit', () => children.forEach((c) => c.kill('SIGTERM')));
process.on('SIGTERM', () => process.exit(143));
// Nor may a hang block a CI job: the whole test takes about six minutes.
setTimeout(() => { console.error('ERROR: watchdog: still running after 15 minutes'); process.exit(1); }, 15 * 60000).unref();
async function startRelay(args, bin) {
  const r = await startRelayProcess(args, bin);
  children.add(r.child);
  return r;
}

const sleep = (ms) => new Promise((r) => setTimeout(r, ms));

// Every connection the page makes, every ICE server list and every kind of SDP it
// is asked for, so that a test can see that there were none, or stop one.
const RECORD_RTC = () => {
  window.__pcs = [];
  const Orig = window.RTCPeerConnection;
  window.RTCPeerConnection = function (cfg) {
    const pc = new Orig(cfg);
    pc.__cfg = cfg;
    pc.__createDataChannel = pc.createDataChannel;
    pc.createDataChannel = function (...a) { return (pc.__dc = pc.__createDataChannel(...a)); };
    window.__pcs.push(pc);
    return pc;
  };
  window.RTCPeerConnection.prototype = Orig.prototype;
};

async function openProbe(browser, origin, relay, room, opt = {}) {
  const ctx = await browser.newContext();
  const page = await ctx.newPage();
  const errors = [];
  page.on('pageerror', (e) => errors.push(String(e)));
  await page.addInitScript(RECORD_RTC);
  const q = new URLSearchParams({ relay: `ws://${relay.http}/vnet`, backend: opt.backend || 'ws', timeout: '30000' });
  if (opt.backend === 'wt') { q.set('relay', `https://${relay.wt}/vnet`); q.set('cert', relay.certHash); }
  if (room) q.set('room', room);
  if (opt.direct !== false) q.set('direct', '1');
  for (const a of opt.args || []) q.append('arg', a);
  await page.goto(`${origin}/direct_probe.html?${q}`);
  const p = { ctx, page, errors };
  p.state = () => page.evaluate(() => window.vnetProbe);
  p.cmd = (c) => page.evaluate((x) => { (window.vnetProbeCmd = window.vnetProbeCmd || []).push(x); }, c);
  p.pcs = () => page.evaluate(() => window.__pcs.length);
  p.room = async () => (await pageRoom(p)).code;
  // Wait until peer `o` satisfies fn(peer, state); the state then.
  p.until = async (o, what, fn, ms = 15000) => {
    const end = Date.now() + ms;
    for (;;) {
      const s = await p.state();
      if (s && s.peers[o] && fn(s.peers[o], s)) return s;
      if (Date.now() > end) throw new Error(`timeout: ${what}; last state ${JSON.stringify(s)}`);
      await sleep(20);
    }
  };
  p.direct = (o, ms) => p.until(o, `a direct path to 10.0.0.${o}`, (x) => x.path === 'direct', ms);
  return p;
}

// A native direct_probe. exited resolves to its RESULT.
function nativeProbe(bin, relay, room, args) {
  const child = spawn(bin, ['--relay', relay.udp, '--room', room, ...args], { stdio: ['ignore', 'pipe', 'inherit'] });
  children.add(child);
  const rl = readline.createInterface({ input: child.stdout });
  let entered;
  const p = { child, entered: new Promise((r) => (entered = r)) };
  p.result = new Promise((resolve, reject) => {
    rl.on('line', (l) => {
      if (/^ROOM /.test(l)) entered(l);
      const m = /^RESULT (.*)/.exec(l);
      if (m) resolve(JSON.parse(m[1]));
    });
    child.on('exit', (c) => setTimeout(() => reject(new Error('a native probe exited with ' + c)), 500));
  });
  p.result.catch(() => {});
  return p;
}

// Datagrams from peer `o` that arrived at page p within ms.
async function arrivals(p, o, ms) {
  const a = (await p.state()).peers[o].got;
  await sleep(ms);
  return (await p.state()).peers[o].got - a;
}

// This machine's own address, or loopback if it has no other.
const ownAddress = () => {
  const own = Object.values(os.networkInterfaces()).flat().find((i) => i.family === 'IPv4' && !i.internal);
  return own ? own.address : '127.0.0.1';
};

// The relay with its STUN server, reached by this machine's own address: pages
// are told the host of the relay's URL, and Chromium cannot ask a STUN server
// on 127.0.0.1 (see stunSink).
function startStunRelay(extra = [], bin) {
  const host = ownAddress();
  return startRelay(['-http', `${host}:0`, '-wt', `${host}:0`, '-dev-cert', '-dev-cert-names', host, ...extra], bin);
}

// The ICE server URLs of each peer connection the page has made.
const iceOf = (p) => p.page.evaluate(() => window.__pcs.map((pc) => pc.__cfg.iceServers.map((s) => [].concat(s.urls).join(' '))));

// Stands in for a STUN server: counts the binding requests and answers none.
function stunSink() {
  // (Chromium asks from its real interfaces, which cannot reach 127.0.0.1.)
  const host = ownAddress();
  const sock = dgram.createSocket('udp4');
  const sink = { requests: 0, close: () => sock.close() };
  sock.on('message', (m) => { if (m.length >= 20 && m.readUInt16BE(0) === 1) sink.requests++; });
  return new Promise((resolve) => sock.bind(0, host, () => {
    sink.url = `stun:${host}:${sock.address().port}`;
    resolve(sink);
  }));
}

const noErrors = (name, ...pages) => {
  const e = pages.flatMap((p) => p.errors);
  check(e.length === 0, `${name}: no page errors ${e.join('; ')}`);
};
const close = (...pages) => Promise.all(pages.map((p) => p.ctx.close()));

// ------------------------------------------------------------------ scenarios

const scenarios = {
  async pair({ browser, other, origin }, t) {
    const relay = await startRelay();
    const a = await openProbe(browser, origin, relay, null);
    const code = await a.room();
    await sleep(300);
    check((await a.pcs()) === 0, `${t}: alone in the room (and sending into it), a page makes no peer connection`);
    const t0 = Date.now();
    const b = await openProbe(other, origin, relay, code);
    await Promise.all([a.direct(2), b.direct(1)]);
    console.log(`        both direct ${Date.now() - t0} ms after the second page was opened`);
    const cfg = await a.page.evaluate(() => {
      const pc = window.__pcs[0];
      const d = pc.__dc;
      return { n: window.__pcs.length, ice: pc.__cfg.iceServers, bundle: pc.__cfg.bundlePolicy, ordered: d.ordered,
        rtx: d.maxRetransmits, neg: d.negotiated, id: d.id, max: pc.sctp.maxMessageSize };
    });
    check(cfg.n === 1 && cfg.ice.length === 0 && cfg.bundle === 'max-bundle', `${t}: one connection, with no ICE server`);
    check(cfg.ordered === false && cfg.rtx === 0 && cfg.neg && cfg.id === 0, `${t}: one negotiated, unordered channel without retransmissions`);
    await sleep(1000);  // proofs, acknowledgements
    const s0 = await getJSON(relay.stats, '/stats');
    const [ga, gb] = await Promise.all([arrivals(a, 2, 3000), arrivals(b, 1, 3000)]);
    const s1 = await getJSON(relay.stats, '/stats');
    check(ga > 60 && gb > 60, `${t}: datagrams flow both ways (${ga} and ${gb} in 3 s)`);
    check(s1.data_forwarded === s0.data_forwarded, `${t}: and the relay forwarded none of them (${s1.data_forwarded - s0.data_forwarded} DATA frames in 3 s)`);
    const [sa, sb] = [await a.state(), await b.state()];
    check(sa.bad === 0 && sb.bad === 0, `${t}: all intact`);
    check(sa.stats.direct_up === 1 && sa.stats.direct_tx > 60 && sa.stats.direct_rx > 60 && sa.stats.unroutable === 0,
      `${t}: counted (${JSON.stringify(sa.stats)})`);

    // Turned off and on again while the game runs.
    await a.cmd('off');
    await Promise.all([a.until(2, 'back to the relay', (x) => x.path === 'relay'), b.until(1, 'told to go back', (x) => x.path === 'relay')]);
    check((await arrivals(a, 2, 1000)) > 15 && (await arrivals(b, 1, 1000)) > 15, `${t}: off: both go on through the relay`);
    check((await a.page.evaluate(() => window.__pcs.every((x) => x.signalingState === 'closed'))), `${t}: off: the connection is closed`);
    await a.cmd('on');
    await Promise.all([a.direct(2), b.direct(1)]);
    check(true, `${t}: on: direct again`);

    // Destroyed with the path up, while messages keep coming.
    await a.cmd('quit');
    await b.until(1, 'the peer is gone', (x) => x.path === 'relay');
    await sleep(500);
    check((await a.page.evaluate(() => window.vnetLog.some((l) => /^RESULT /.test(l)))), `${t}: vnet_destroy() with a path up`);
    noErrors(t, a, b);
    await close(a, b);
    relay.child.kill('SIGTERM');
  },

  async sizes({ browser, other, origin }, t) {
    const relay = await startRelay();
    const a = await openProbe(browser, origin, relay, null, { args: ['--len', '1100', '--interval', '20'] });
    const b = await openProbe(other, origin, relay, await a.room(), { args: ['--len', '1100', '--interval', '20'] });
    await Promise.all([a.direct(2), b.direct(1)]);
    await sleep(500);
    const packets = () => a.page.evaluate(async () => {
      const r = { packets: 0, bytes: 0, messages: 0 };
      (await window.__pcs[0].getStats()).forEach((s) => {
        if (s.type === 'transport') { r.packets = s.packetsSent; r.bytes = s.bytesSent; }
        if (s.type === 'data-channel') r.messages = s.messagesSent;
      });
      return r;
    });
    const [p0, g] = [await packets(), await arrivals(b, 1, 3000)];
    const p1 = await packets();
    const m = p1.messages - p0.messages;
    const s = await b.state();
    check(g > 100 && s.bad === 0, `${t}: datagrams of the largest size arrive intact (${g} in 3 s, ${s.peers[1].missing} missing)`);
    console.log(`        report: ${m} messages of 1104 bytes took ${p1.packets - p0.packets} packets, ${Math.round((p1.bytes - p0.bytes) / m)} bytes per message (packets include acknowledgements of the other direction and STUN checks)`);
    noErrors(t, a, b);
    await close(a, b);
    relay.child.kill('SIGTERM');
  },

  async idle({ browser, other, origin }, t) {
    const relay = await startRelay(['-room-idle', '75s']);
    const a = await openProbe(browser, origin, relay, null, { args: ['--interval', '200'] });
    const b = await openProbe(other, origin, relay, await a.room(), { args: ['--interval', '200'] });
    await Promise.all([a.direct(2), b.direct(1)]);
    await sleep(2000);
    const s0 = await getJSON(relay.stats, '/stats');
    await sleep(150000);
    const s1 = await getJSON(relay.stats, '/stats');
    const [sa, sb] = [await a.state(), await b.state()];
    check(s1.rooms === 1 && s1.rooms_idle_closed === 0 && sa.peers[2].path === 'direct' && sb.peers[1].path === 'direct',
      `${t}: the room outlives -room-idle 75s by far while the pair talks directly`);
    const frames = s1.data_forwarded - s0.data_forwarded;
    check(frames >= 4 && frames <= 6, `${t}: kept open by one frame a minute from each (${frames} in 150 s)`);
    check(sa.stats.unroutable === 0 && sb.stats.unroutable === 0, `${t}: which nobody counts as unroutable`);
    await Promise.all([a.cmd('stop'), b.cmd('stop')]);
    const end = Date.now() + 150000;
    let s;
    do { await sleep(1000); s = await getJSON(relay.stats, '/stats'); } while (s.rooms > 0 && Date.now() < end);
    check(s.rooms === 0 && s.rooms_idle_closed === 1, `${t}: once the game stops, the room expires as it always did`);
    noErrors(t, a, b);
    await close(a, b);
    relay.child.kill('SIGTERM');
  },

  async forbidden({ browser, other, origin }, t) {
    const relay = await startRelay(['-direct=off']);
    const a = await openProbe(browser, origin, relay, null);
    const b = await openProbe(other, origin, relay, await a.room());
    await b.until(1, 'giving up', (x, s) => s.stats.direct_failed >= 1);
    await a.until(2, 'giving up', (x, s) => s.stats.direct_failed >= 1);
    const [ga, gb] = await Promise.all([arrivals(a, 2, 1000), arrivals(b, 1, 1000)]);
    check(ga > 15 && gb > 15, `${t}: the relay forbids it: datagrams go on through the relay (${ga} and ${gb} in 1 s)`);
    const s = await getJSON(relay.stats, '/stats');
    check(s.direct_blocked >= 16, `${t}: it dropped and counted the requests (direct_blocked ${s.direct_blocked})`);
    check((await a.pcs()) + (await b.pcs()) === 0, `${t}: no peer connection was made`);
    check((await a.state()).peers[2].path === 'relay' && (await b.state()).peers[1].path === 'relay', `${t}: both on the relay`);
    noErrors(t, a, b);
    await close(a, b);
    relay.child.kill('SIGTERM');
  },

  async mixed({ browser, other, origin }, t) {
    const relay = await startRelay(['-wt', '127.0.0.1:0', '-dev-cert']);
    const args = ['--peers', '3'];
    const a = await openProbe(browser, origin, relay, null, { args });
    const code = await a.room();
    const b = await openProbe(other, origin, relay, code, { args, backend: 'wt' });
    await b.room();
    const c = nativeProbe(PROBE_BIN, relay, code, [...args, '--direct', '--duration', '6000']);
    await c.entered;
    await Promise.all([a.direct(2), b.direct(1)]);
    await Promise.all([a.until(3, 'hearing 3', (x) => x.got > 60), b.until(3, 'hearing 3', (x) => x.got > 60)]);
    const [sa, sb] = [await a.state(), await b.state()];
    check(sa.peers[2].path === 'direct' && sb.peers[1].path === 'direct', `${t}: the WebSocket page and the WebTransport page are direct with each other`);
    check(sa.peers[3].path === 'relay' && sb.peers[3].path === 'relay', `${t}: and on the relay with the native member`);
    const r = await withTimeout(c.result, 15000, 'the native member');
    check(r.peers[1].got > 60 && r.peers[2].got > 60 && r.bad === 0 && r.peers[1].path === 'relay',
      `${t}: which hears both (${r.peers[1].got} and ${r.peers[2].got})`);
    check(sa.stats.direct_failed === 0 && sb.stats.direct_failed === 0 && (await a.pcs()) === 1 && (await b.pcs()) === 1,
      `${t}: and says no at once`);
    check(sa.bad + sb.bad === 0, `${t}: all intact`);
    noErrors(t, a, b);
    await close(a, b);
    relay.child.kill('SIGTERM');
  },

  async death({ browser, other, origin }, t) {
    const relay = await startRelay();
    const args = ['--interval', '20'];
    const a = await openProbe(browser, origin, relay, null, { args });
    const b = await openProbe(other, origin, relay, await a.room(), { args });
    await Promise.all([a.direct(2), b.direct(1)]);
    await sleep(500);
    const before = [await a.state(), await b.state()];
    await Promise.all([a.cmd('mark'), b.cmd('mark')]);
    await sleep(100);
    await b.page.evaluate(() => { window.__pcs[0].close(); });
    await Promise.all([a.until(2, 'back to the relay', (x) => x.path === 'relay', 5000), b.until(1, 'back to the relay', (x) => x.path === 'relay', 5000)]);
    await sleep(1000);
    const [sa, sb] = [await a.state(), await b.state()];
    check(sa.stats.direct_down === 1 && sb.stats.direct_down === 1, `${t}: the channel dies mid-stream: both go back to the relay`);
    const la = sa.peers[2].missing - before[0].peers[2].missing;
    const lb = sb.peers[1].missing - before[1].peers[1].missing;
    console.log(`        report: missing ${la} and ${lb} of 50 datagrams/s; longest silence ${sa.peers[2].max_gap} and ${sb.peers[1].max_gap} ms`);
    check(la <= 25 && lb <= 25, `${t}: only what was sent before it was noticed is lost`);
    check((await arrivals(a, 2, 1000)) > 25 && (await arrivals(b, 1, 1000)) > 25, `${t}: and they go on`);
    // Up for less than 30 s, so the next attempt is 30 s away; not awaited here.
    noErrors(t, a, b);
    await close(a, b);
    relay.child.kill('SIGTERM');
  },

  // Nobody sends, so no failing send can give it away: the browser's events must.
  async quiet({ browser, other, origin }, t) {
    const relay = await startRelay();
    const a = await openProbe(browser, origin, relay, null);
    const b = await openProbe(other, origin, relay, await a.room());
    await Promise.all([a.direct(2), b.direct(1)]);
    await Promise.all([a.cmd('stop'), b.cmd('stop')]);
    await sleep(500);
    await b.page.evaluate(() => { window.__pcs[0].close(); });
    await Promise.all([a.until(2, 'back to the relay', (x) => x.path === 'relay', 5000), b.until(1, 'back to the relay', (x) => x.path === 'relay', 5000)]);
    check(true, `${t}: the channel closes while nobody sends: both go back to the relay`);
    noErrors(t, a, b);
    await close(a, b);
    relay.child.kill('SIGTERM');
  },

  async old({ browser, origin }, t) {
    const relay = await startRelay();
    const a = await openProbe(browser, origin, relay, null);
    const code = await a.room();
    const c = nativeProbe(OLD_PROBE_BIN, relay, code, ['--duration', '6000']);
    await c.entered;
    const s = await a.until(2, 'giving up', (x, st) => st.stats.direct_failed === 1 && x.path === 'relay', 8000);
    check(s.stats.direct_failed === 1 && (await a.pcs()) === 0, `${t}: with a 0.5.0 member it gives up, without having made a connection`);
    check((await arrivals(a, 2, 1000)) > 15, `${t}: and datagrams go on through the relay`);
    const r = await withTimeout(c.result, 15000, 'the 0.5.0 member');
    check(r.peers[1].path === 'none' && r.peers[1].got > 100 && r.bad === 0 && r.peers[1].missing === 0,
      `${t}: the 0.5.0 member is not disturbed (${r.peers[1].got} datagrams, none missing)`);
    // Eight at most: the page may have asked before the member was in the room.
    check(r.stats.unroutable >= 1 && r.stats.unroutable <= 8, `${t}: it counts the few requests as unroutable (${r.stats.unroutable})`);
    noErrors(t, a);
    await close(a);
    relay.child.kill('SIGTERM');
  },

  async oneside({ browser, other, origin }, t) {
    const relay = await startRelay();
    const stun = await stunSink();
    const args = ['--stun', stun.url];
    const a = await openProbe(browser, origin, relay, null, { args });
    const b = await openProbe(other, origin, relay, await a.room(), { direct: false, args });
    // A's first request is answered with a no, so the path never even looks tried.
    await a.until(2, 'hearing 2', (x) => x.got > 30);
    const s = await a.state();
    check(s.peers[2].path === 'relay' && s.stats.direct_failed === 0, `${t}: one has it off: refused at once, not timed out`);
    await sleep(3000);
    check((await a.pcs()) + (await b.pcs()) === 0, `${t}: no peer connection on either side`);
    check(stun.requests === 0, `${t}: and nobody has asked the STUN server`);
    const [sa, sb] = [await a.state(), await b.state()];
    check(sa.stats.direct_failed === 0 && sa.peers[2].path === 'relay' && sb.stats.unroutable === 0, `${t}: and it stays that way`);
    // The player changes the setting.
    await b.cmd('on');
    await Promise.all([a.direct(2), b.direct(1)]);
    check(true, `${t}: turned on during the game: direct`);
    check(stun.requests > 0, `${t}: now it has been asked (${stun.requests} requests)`);
    stun.close();
    noErrors(t, a, b);
    await close(a, b);
    relay.child.kill('SIGTERM');
  },

  // The path goes silent without a word: what a page sends on its channel is
  // lost (as if by a firewall), in one direction or in both, and then not.
  async silent({ browser, other, origin }, t) {
    const relay = await startRelay();
    const args = ['--interval', '20'];
    const mute = (p) => p.page.evaluate(() => { window.__pcs[0].__dc.send = () => {}; });
    const unmute = (p) => p.page.evaluate(() => { delete window.__pcs[0].__dc.send; });
    for (const [what, ma, mb] of [['a to b', 1, 0], ['b to a', 0, 1], ['both ways', 1, 1]]) {
      const a = await openProbe(browser, origin, relay, null, { args });
      const b = await openProbe(other, origin, relay, await a.room(), { args });
      await Promise.all([a.direct(2), b.direct(1)]);
      await sleep(1500);
      const s0 = [await a.state(), await b.state()];
      const t0 = Date.now();
      await Promise.all([ma && mute(a), mb && mute(b)]);
      await Promise.all([a.until(2, 'off the path', (x) => x.path !== 'direct', 5000), b.until(1, 'off the path', (x) => x.path !== 'direct', 5000)]);
      const ms = Date.now() - t0;
      await sleep(500);
      const s1 = [await a.state(), await b.state()];
      const lost = [s1[1].peers[1].missing - s0[1].peers[1].missing, s1[0].peers[2].missing - s0[0].peers[2].missing];
      console.log(`        report: silence ${what}: both on the relay after ${ms} ms; lost ${lost[0]} (a to b) and ${lost[1]} (b to a) at 50/s`);
      check(ms > 700 && ms < 2000, `${t}: ${what}: both sides send through the relay again after about a second`);
      check(lost[0] <= (ma ? 90 : 5) && lost[1] <= (mb ? 90 : 5), `${t}: ${what}: only what was sent until then is lost`);
      check(s1[0].peers[2].path === 'probing' && s1[1].peers[1].path === 'probing', `${t}: ${what}: the path is kept`);
      check((await arrivals(a, 2, 1000)) > 40 && (await arrivals(b, 1, 1000)) > 40, `${t}: ${what}: datagrams arrive both ways`);
      await Promise.all([ma && unmute(a), mb && unmute(b)]);
      await Promise.all([a.direct(2, 5000), b.direct(1, 5000)]);
      const s2 = [await a.state(), await b.state()];
      check(s2.every((x) => x.stats.direct_up === 1 && x.stats.direct_down === 0) && (await a.pcs()) === 1 && (await b.pcs()) === 1,
        `${t}: ${what}: when it works again it is used again, with the same connection`);
      noErrors(t, a, b);
      await close(a, b);
    }
    relay.child.kill('SIGTERM');
  },
  // A page that stands still for a while (a level loads).
  async stall({ browser, other, origin }, t) {
    const relay = await startRelay();
    const args = ['--interval', '20'];
    const a = await openProbe(browser, origin, relay, null, { args });
    const b = await openProbe(other, origin, relay, await a.room(), { args });
    await Promise.all([a.direct(2), b.direct(1)]);
    await sleep(1500);
    const m0 = (await b.state()).peers[1].missing;
    const stalled = b.page.evaluate(() => { const end = Date.now() + 3000; while (Date.now() < end); });
    await a.until(2, 'off the path', (x) => x.path !== 'direct', 2500);
    check(true, `${t}: the peer of a page that stands still sends through the relay`);
    await stalled;
    await Promise.all([a.direct(2, 3000), b.direct(1, 3000)]);
    await sleep(500);
    const [sa, sb] = [await a.state(), await b.state()];
    check(sa.stats.direct_down === 0 && sb.stats.direct_down === 0 && (await a.pcs()) === 1, `${t}: then the same path is used again`);
    console.log(`        report: ${sb.peers[1].missing - m0} datagrams of 50/s lost by a stall of 3 s`);
    noErrors(t, a, b);
    await close(a, b);
    relay.child.kill('SIGTERM');
  },
  // Like a page in the background whose game does not use the wake callback: no
  // animation frames, one timer a second. (Headless Chromium never hides a page.)
  async background({ browser, other, origin }, t) {
    const relay = await startRelay();
    const a = await openProbe(browser, origin, relay, null);
    const b = await openProbe(other, origin, relay, await a.room());
    await Promise.all([a.direct(2), b.direct(1)]);
    await sleep(500);
    await b.page.evaluate(() => {
      window.__raf = window.requestAnimationFrame;
      window.requestAnimationFrame = (f) => setTimeout(() => f(performance.now()), 1000);
    });
    let direct = 0;
    for (let i = 0; i < 100; i++) { direct += (await a.state()).peers[2].path === 'direct'; await sleep(100); }
    await b.page.evaluate(() => { window.requestAnimationFrame = window.__raf; });
    await Promise.all([a.direct(2, 15000), b.direct(1, 15000)]);
    await sleep(500);
    const [sa, sb] = [await a.state(), await b.state()];
    console.log(`        report: the path to a page that polls once a second: direct ${direct} % of 10 s`);
    check(sa.stats.direct_down === 0 && sb.stats.direct_down === 0 && (await a.pcs()) === 1, `${t}: the path survives a page that polls once a second`);
    check(sa.peers[2].missing <= 3 && sb.peers[1].missing <= 3, `${t}: and no datagram is lost (${sa.peers[2].missing}, ${sb.peers[1].missing})`);
    noErrors(t, a, b);
    await close(a, b);
    relay.child.kill('SIGTERM');
  },
  async wake({ browser, other, origin }, t) {
    const relay = await startRelay();
    const a = await openProbe(browser, origin, relay, null);
    const b = await openProbe(other, origin, relay, await a.room(), { args: ['--wake'] });
    await Promise.all([a.direct(2), b.direct(1)]);
    await b.cmd('freeze');
    await sleep(500);
    const g = await arrivals(b, 1, 2000);
    check(g > 40, `${t}: with its loop frozen, a page is woken by datagrams on a direct path (${g} in 2 s)`);
    // Nobody sends any more. The pings of the other page keep it awake, and so its own come.
    await a.cmd('stop');
    await sleep(500);
    let left = false;
    for (let i = 0; i < 60; i++) { left = left || (await a.state()).peers[2].path !== 'direct'; await sleep(50); }
    check(!left, `${t}: pings alone keep a page awake whose loop is frozen, and the path in use`);
    noErrors(t, a, b);
    await close(a, b);
    relay.child.kill('SIGTERM');
  },

  async example({ browser, other, origin }, t) {
    const relay = await startRelay();
    const extra = { backend: 'ws', direct: '1', stun: 'none', count: '300' };
    const ws = `ws://${relay.http}/vnet`;
    const host = await openPeerPage(browser, origin, ws, null, extra);
    const guest = await openPeerPage(other, origin, ws, (await pageRoom(host)).code, extra);
    const [rh, rg] = await Promise.all([pageResult(host), pageResult(guest)]);
    check(rh.ok && rg.ok && rh.received === 300 && rg.received === 300, `${t}: relay_peer --direct: ${JSON.stringify(rh)}`);
    check(rh.direct_sent >= 300 && rg.direct_sent >= 300, `${t}: all its numbered datagrams went directly`);
    noErrors(t, host, guest);
    await close(host, guest);
    relay.child.kill('SIGTERM');
  },

  // The relay's STUN server (brief 18): pages are told about it, ask it, and
  // had the answer before their first peer connection.
  async lanstun({ browser, other, origin }, t) {
    for (const backend of ['ws', 'wt']) {
      const relay = await startStunRelay(['-stun', `${ownAddress()}:0`]);
      const want = `stun:${relay.stun}`;
      const a = await openProbe(browser, origin, relay, null, { backend });
      const code = await a.room();
      await sleep(500);
      let s = await getJSON(relay.stats, '/stats');
      check(s.stun_requests === 0 && (await a.pcs()) === 0, `${t} ${backend}: alone in the room, nobody asks the STUN server`);
      const b = await openProbe(other, origin, relay, code, { backend });
      await Promise.all([a.direct(2), b.direct(1)]);
      s = await getJSON(relay.stats, '/stats');
      check(s.stun_requests > 0 && s.stun_replies > 0 && s.stun_malformed === 0,
        `${t} ${backend}: the relay's STUN server is asked (${s.stun_requests} requests, ${s.stun_replies} answered)`);
      const [ia, ib] = [await iceOf(a), await iceOf(b)];
      check(JSON.stringify([ia, ib]) === JSON.stringify([[[want]], [[want]]]),
        `${t} ${backend}: the answer was there before the first peer connection of each (${JSON.stringify([ia, ib])})`);
      noErrors(`${t} ${backend}`, a, b);
      await close(a, b);
      relay.child.kill('SIGTERM');
    }
  },

  // 0.7.0 and this version, both ways round: a direct path as before.
  async v070({ browser, other, origin }, t) {
    const web = await serveWeb(V070_WEB_DIR);
    const oldOrigin = `http://127.0.0.1:${web.address().port}`;
    // A 0.7.0 page on the new relay, with a STUN server it knows nothing of.
    let relay = await startStunRelay(['-stun', `${ownAddress()}:0`]);
    let a = await openProbe(browser, oldOrigin, relay, null);
    let b = await openProbe(other, origin, relay, await a.room());
    await Promise.all([a.direct(2), b.direct(1)]);
    check(true, `${t}: a 0.7.0 page and a new one on the new relay: direct`);
    check(JSON.stringify(await iceOf(a)) === '[[]]', `${t}: the 0.7.0 page is told nothing`);
    check(JSON.stringify(await iceOf(b)) === JSON.stringify([[`stun:${relay.stun}`]]), `${t}: the new one is`);
    let s = await getJSON(relay.stats, '/stats');
    check(s.malformed === 0 && s.panics === 0, `${t}: and the relay is content (${s.malformed} malformed)`);
    noErrors(t, a, b);
    await close(a, b);
    relay.child.kill('SIGTERM');
    // New pages on the 0.7.0 relay: the questions go unanswered, and stop.
    relay = await startStunRelay([], V070_RELAY_BIN);
    for (const backend of ['ws', 'wt']) {
      const before = await getJSON(relay.stats, '/stats');
      a = await openProbe(browser, origin, relay, null, { backend });
      b = await openProbe(other, origin, relay, await a.room(), { backend });
      await Promise.all([a.direct(2), b.direct(1)]);
      await sleep(5000);
      s = await getJSON(relay.stats, '/stats');
      // (Three STUN_QUERY, and since 0.10.0 five MEMBERS_QUERY, as direct paths
      // need the list of who is in the room.)
      check(s.malformed - before.malformed === 16, `${t} ${backend}: the 0.7.0 relay ignores the eight queries of each (${s.malformed - before.malformed})`);
      await sleep(2500);
      const later = await getJSON(relay.stats, '/stats');
      check(later.malformed === s.malformed, `${t} ${backend}: and there is no more`);
      check((await a.state()).peers[2].path === 'direct' && (await arrivals(a, 2, 1000)) > 15, `${t} ${backend}: the direct path is there and stays`);
      check(JSON.stringify(await iceOf(a)) === '[[]]', `${t} ${backend}: with the game's servers alone`);
      noErrors(`${t} ${backend}`, a, b);
      await close(a, b);
    }
    relay.child.kill('SIGTERM');
    web.close();
  },
};

// ------------------------------------------------------------- report only

function cpuSeconds() {
  // utime + stime of every Chromium process that is not ours to name: by command line.
  const hz = 100;
  let total = 0, n = 0;
  for (const line of execFileSync('ps', ['-eo', 'pid,args'], { encoding: 'utf8' }).split('\n')) {
    const m = /^\s*(\d+) .*--type=renderer/.exec(line);
    if (!m) continue;
    try {
      const f = require('fs').readFileSync(`/proc/${m[1]}/stat`, 'utf8').replace(/^.*\) /, '').split(' ');
      total += (Number(f[11]) + Number(f[12])) / hz;
      n++;
    } catch (e) { /* gone */ }
  }
  return { total, n };
}

async function mesh(origin, direct) {
  const N = 6;
  const browser = await launchBrowser(FIRST);
  const relay = await startRelay();
  const opt = { direct, args: ['--peers', String(N), '--interval', '33'] };
  const pages = [await openProbe(browser, origin, relay, null, opt)];
  const code = await pages[0].room();
  const t0 = Date.now();
  pages.push(...await Promise.all([...Array(N - 1)].map(() => openProbe(browser, origin, relay, code, opt))));
  await Promise.all(pages.map((p) => p.room()));
  const t1 = Date.now();
  const all = (s) => s && Object.values(s.peers).length === N - 1 && Object.values(s.peers).every((x) => x.path === 'direct');
  if (direct) {
    const end = Date.now() + 60000;
    while (!(await Promise.all(pages.map((p) => p.state()))).every(all)) {
      if (Date.now() > end) throw new Error('mesh: not all direct after 60 s');
      await sleep(20);
    }
    console.log(`        report: 6-page mesh: all 15 pairs direct ${Date.now() - t1} ms after the last page was in the room (${Date.now() - t0} ms after the pages were opened)`);
  }
  await sleep(2000);
  const c0 = cpuSeconds(), s0 = await Promise.all(pages.map((p) => p.state()));
  await sleep(10000);
  const c1 = cpuSeconds(), s1 = await Promise.all(pages.map((p) => p.state()));
  const sum = (s, k) => s.reduce((n, x) => n + Object.values(x.peers).reduce((m, y) => m + y[k], 0), 0);
  console.log(`        report: 6 pages, 30 datagrams/s to each other ${direct ? 'directly' : 'through the relay'}: ` +
    `${((c1.total - c0.total) / 10 / N * 100).toFixed(1)} % of a core per page (${c1.n} renderer processes), ` +
    `${sum(s1, 'got') - sum(s0, 'got')} datagrams in 10 s, ${sum(s1, 'missing') - sum(s0, 'missing')} missing`);
  await browser.close();
  relay.child.kill('SIGTERM');
}

async function main() {
  const web = await serveWeb();
  const origin = `http://127.0.0.1:${web.address().port}`;
  const browser = await launchBrowser(FIRST);
  const other = SECOND === FIRST ? browser : await launchBrowser(SECOND);
  console.log(`first page: ${FIRST} ${browser.version()}; second page: ${SECOND} ${other.version()}`);
  const env = { browser, other, origin };
  const unknown = [...ONLY, ...SKIP].filter((n) => n !== 'mesh' && !scenarios[n]);
  if (unknown.length) throw new Error('no such scenario: ' + unknown.join(', '));
  try {
    const names = Object.keys(scenarios).filter((n) => (!ONLY.length || ONLY.includes(n)) && !SKIP.includes(n));
    // `idle` is all waiting: it runs beside the others.
    const idle = names.includes('idle') ? scenarios.idle(env, 'idle').then(() => null, (e) => e) : null;
    for (const n of names.filter((x) => x !== 'idle')) {
      console.log(n);
      await scenarios[n](env, n);
    }
    const err = await idle;
    if (err) throw err;
    if (arg('report', '1') !== '0' && !SKIP.includes('mesh') && (!ONLY.length || ONLY.includes('mesh'))) {
      console.log('mesh (report only)');
      await mesh(origin, true);
      await mesh(origin, false);
    }
  } finally {
    await Promise.all([browser.close(), other !== browser && other.close()]);
    web.close();
  }
}

main().then(() => {
  console.log(failureCount() ? `\n${failureCount()} check(s) FAILED` : '\nall direct-path checks passed');
  process.exit(failureCount() ? 1 : 0);
}, (e) => { console.error('ERROR:', e); process.exit(1); });
