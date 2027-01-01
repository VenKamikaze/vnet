// SPDX-License-Identifier: MIT
//
// Direct paths between two subnets of one site (doco/18-lan-stun.md). Run by
// scripts/test-lan-direct.sh, which makes the network of network namespaces this
// expects (--netns PREFIX) and describes it. Each player is a browser inside a
// namespace of its own, running the Emscripten build of examples/direct_probe.c;
// the relay runs in the server's namespace and every player reaches it by the
// router's public address.
//
//   node lan_direct.test.js --netns PREFIX --relay-bin PATH --web-dir DIR
//        [--browsers FIRST[,SECOND]] [--firefox-bin PATH] [--only WORD[,WORD...]]
//
// The same file, with --player BROWSER, is what runs inside a namespace: it
// serves the page on the namespace's own loopback and drives one browser, told
// what to do by JSON lines on its standard input.
'use strict';
const { spawn, execFileSync } = require('child_process');
const readline = require('readline');
const { launchBrowser, arg, check, failureCount, withTimeout, serveWeb, RELAY_BIN, WEB_DIR } = require('./harness');

// ------------------------------------------------- inside a player's namespace

// Every connection the page makes, so that its servers and its pair can be read.
const RECORD_RTC = () => {
  window.__pcs = [];
  const Orig = window.RTCPeerConnection;
  window.RTCPeerConnection = function (cfg) {
    const pc = new Orig(cfg);
    pc.__cfg = cfg;
    window.__pcs.push(pc);
    return pc;
  };
  window.RTCPeerConnection.prototype = Orig.prototype;
};

async function player(name) {
  const web = await serveWeb();
  const browser = await launchBrowser(name);
  const origin = `http://127.0.0.1:${web.address().port}`;
  let ctx = null, page = null;
  const errors = [];
  const ops = {
    async open(query) {
      ctx = await browser.newContext();
      page = await ctx.newPage();
      errors.length = 0;
      page.on('pageerror', (e) => errors.push(String(e)));
      await page.addInitScript(RECORD_RTC);
      await page.goto(`${origin}/direct_probe.html?${new URLSearchParams(query)}`);
      await page.waitForFunction(() => window.vnetLog.some((l) => /^ROOM /.test(l)), null, { timeout: 20000, polling: 50 });
      return page.evaluate(() => window.vnetLog.find((l) => /^ROOM /.test(l)).split(' ')[1]);
    },
    state: () => page.evaluate(() => window.vnetProbe || null),
    errors: () => errors,
    // The ICE server URLs of each connection, and the addresses of the pair the last one uses.
    ice: () => page.evaluate(async () => {
      const servers = window.__pcs.map((pc) => pc.__cfg.iceServers.map((s) => [].concat(s.urls).join(' ')));
      const pc = window.__pcs[window.__pcs.length - 1];
      let pair = null;
      if (pc) {
        const stats = await pc.getStats(), by = {};
        stats.forEach((x) => (by[x.id] = x));
        stats.forEach((x) => {
          if (x.type === 'candidate-pair' && (x.selected || (x.nominated && x.state === 'succeeded'))) pair = x;
        });
        const of = (id) => by[id] && `${by[id].candidateType} ${by[id].address || by[id].ip || '(hidden)'}`;
        pair = pair && { local: of(pair.localCandidateId), remote: of(pair.remoteCandidateId) };
      }
      return { servers, pair };
    }),
    async close() { if (ctx) await ctx.close(); ctx = page = null; },
  };
  const say = (o) => console.log(JSON.stringify(o));
  readline.createInterface({ input: process.stdin }).on('line', async (line) => {
    const m = JSON.parse(line);
    try {
      say({ id: m.id, r: await ops[m.op](m.arg) });
    } catch (e) {
      say({ id: m.id, error: String(e) });
    }
  }).on('close', async () => {
    await browser.close();
    process.exit(0);
  });
  say({ ready: `${name} ${browser.version()}` });
}

// --------------------------------------------------------------- the scenarios

const NETNS = arg('netns');
const [FIRST, SECOND = FIRST] = arg('browsers', 'chromium').split(',');
const ONLY = arg('only', '').split(',').filter(Boolean);
const PUBLIC = '203.0.113.1';        // the router's public address
const LAN = '10.3.0.2';              // the relay's address on the site
const GAME_STUN = 'stun:203.0.113.9:3478';  // the game's own, out on the internet

const sleep = (ms) => new Promise((r) => setTimeout(r, ms));
const inNs = (ns) => ['netns', 'exec', NETNS + ns];
const children = new Set();
process.on('exit', () => children.forEach((c) => c.kill('SIGKILL')));
process.on('SIGTERM', () => process.exit(143));

async function startPlayer(ns, browser) {
  const child = spawn('ip', [...inNs(ns), process.execPath, __filename, '--player', browser,
    '--firefox-bin', arg('firefox-bin', ''), '--relay-bin', RELAY_BIN, '--web-dir', WEB_DIR],
  { stdio: ['pipe', 'pipe', 'inherit'] });
  children.add(child);
  const waiting = new Map();
  let next = 0, ready;
  const p = { ns, ready: new Promise((resolve, reject) => { ready = resolve; child.on('exit', (c) => reject(new Error(`player ${ns} exited: ${c}`))); }) };
  readline.createInterface({ input: child.stdout }).on('line', (line) => {
    let m;
    try { m = JSON.parse(line); } catch (e) { return; }
    if (m.ready) return ready(m.ready);
    const w = waiting.get(m.id);
    waiting.delete(m.id);
    if (w) w(m);
  });
  p.call = (op, a) => withTimeout(new Promise((resolve, reject) => {
    const id = ++next;
    waiting.set(id, (m) => (m.error ? reject(new Error(`${ns}: ${m.error}`)) : resolve(m.r)));
    child.stdin.write(JSON.stringify({ id, op, arg: a }) + '\n');
  }), 60000, `${ns}: ${op}`);
  p.stop = () => new Promise((resolve) => { child.on('exit', resolve); child.stdin.end(); });
  await withTimeout(p.ready, 60000, `the browser in ${ns}`);
  return p;
}

// A relay in a namespace. Resolves to the fields of its LISTEN line.
function startRelay(ns, args) {
  const child = spawn('ip', [...inNs(ns), RELAY_BIN, ...args], { stdio: ['ignore', 'pipe', 'inherit'], env: { PATH: process.env.PATH } });
  children.add(child);
  return withTimeout(new Promise((resolve, reject) => {
    readline.createInterface({ input: child.stdout }).on('line', (line) => {
      if (!/^LISTEN /.test(line)) return;
      const f = Object.fromEntries(line.split(' ').slice(1).map((x) => x.split('=')));
      f.stop = () => new Promise((r) => { child.on('exit', r); child.kill('SIGTERM'); });
      resolve(f);
    });
    child.on('exit', (c) => reject(new Error('a relay exited early: ' + c)));
  }), 15000, 'a relay to start');
}

// (The rules go in as one argument: nft cannot read the pipe that node makes.)
const nft = (ns, rules) => execFileSync('ip', [...inNs(ns), 'nft', rules]);

// The router: forwards the relay's ports in from the public address. masquerade
// says whether what it turns round from the site back into the site keeps its
// source address (false) or gets the router's own: that inside (true) or the
// public one ('public').
function router({ masquerade = false, forwardStun = true } = {}) {
  nft('R', `flush chain ip nat pre
flush chain ip nat post
add rule ip nat pre ip daddr ${PUBLIC} tcp dport 8080 dnat to ${LAN}
add rule ip nat pre ip daddr ${PUBLIC} udp dport 4433 dnat to ${LAN}
${forwardStun ? `add rule ip nat pre ip daddr ${PUBLIC} udp dport 3478 dnat to ${LAN}` : ''}
${masquerade ? `add rule ip nat post iifname { "lan1", "toB" } oifname "toS" ct status dnat ${masquerade === 'public' ? `snat to ${PUBLIC}` : 'masquerade'}` : ''}
add rule ip nat post oifname "toW" masquerade
`);
}

// No datagram passes between the two subnets; the relay and the STUN servers
// are reached as ever.
const apart = (on) => nft('R', on ? `table ip apart { chain between { type filter hook forward priority -5;
ip saddr 10.1.0.0/24 ip daddr 10.2.0.0/24 drop; ip saddr 10.2.0.0/24 ip daddr 10.1.0.0/24 drop; }; }` : 'delete table ip apart');

// Player A can send and take no UDP at all.
const noUdp = (on) => nft('A', on ? `table ip noudp {
chain in { type filter hook input priority 0; iif lo accept; meta l4proto udp drop; };
chain out { type filter hook output priority 0; oif lo accept; meta l4proto udp drop; }; }` : 'delete table ip noudp');

// The two players of one subnet cannot reach each other (guest Wi-Fi): their
// ports of the router's bridge are kept apart.
const isolate = (on) => ['toA', 'toA2'].forEach((dev) =>
  execFileSync('ip', ['-n', `${NETNS}R`, 'link', 'set', dev, 'type', 'bridge_slave', 'isolated', on ? 'on' : 'off']));

// Player A takes no datagram it has not asked for.
function firewall(on) {
  nft('A', on ? `table ip fw { chain in { type filter hook input priority 0; policy drop;
ct state established,related accept; iif lo accept; }; }` : 'delete table ip fw');
}

// The VNET_WHY_* numbers that a path which is not there is explained by.
const NO_STUN_HERE = 7, NO_STUN_THERE = 8, SAME_SITE = 9, BLOCKED = 10;

// Two players enter a room of a relay started with args, and either get a direct
// path or are seen to give up, and to say why (each side's VNET_WHY_*).
async function pair(t, a, b, { args = [], direct, backend = 'ws', told, onsite = true, why }) {
  const relay = await startRelay('S', ['-udp', '', '-http', '0.0.0.0:8080',
    ...(backend === 'wt' ? ['-wt', '0.0.0.0:4433', '-dev-cert', '-dev-cert-names', PUBLIC] : []), ...args]);
  const query = [['relay', `ws://${PUBLIC}:8080/vnet`], ['backend', backend], ['direct', '1'], ['timeout', '60000'],
    ['arg', '--stun'], ['arg', GAME_STUN], ['arg', '--rtt']];
  if (backend === 'wt') { query[0][1] = `https://${PUBLIC}:4433/vnet`; query.push(['cert', relay.wt_cert_sha256]); }
  const code = await a.call('open', query);
  await b.call('open', [...query, ['room', code]]);
  const done = async (p, peer) => {
    const end = Date.now() + 25000;
    for (;;) {
      const s = await p.call('state');
      const x = s && s.peers[peer];
      if (x && (direct ? x.path === 'direct' : s.stats.direct_failed > 0 || x.path === 'direct')) return s;
      if (Date.now() > end) return s;
      await sleep(50);
    }
  };
  const t0 = Date.now();
  const [sa, sb] = await Promise.all([done(a, 2), done(b, 1)]);
  const ms = Date.now() - t0;
  const [ia, ib] = [await a.call('ice'), await b.call('ice')];
  const paths = `${sa.peers[2].path}, ${sb.peers[1].path}`;
  if (direct) {
    check(paths === 'direct, direct', `${t}: direct (${paths}) after ${ms} ms: ${JSON.stringify([ia.pair, ib.pair])}`);
    // (Nothing hairpins between players, so on the site this cannot be over the public address.)
    if (onsite) check(![ia.pair, ib.pair].some((p) => p && JSON.stringify(p).includes('203.0.113.1"')), `${t}: not by way of the public address`);
  } else {
    check(!paths.includes('direct') && sa.stats.direct_failed > 0 && sb.stats.direct_failed > 0,
      `${t}: no direct path (${paths}; ${sa.stats.direct_failed} and ${sb.stats.direct_failed} attempts failed)`);
  }
  // Either way the game goes on.
  const got = (await a.call('state')).peers[2].got;
  await sleep(1000);
  const more = (await a.call('state')).peers[2].got - got;
  check(more > 15, `${t}: datagrams arrive (${more} in 1 s)`);
  // And each player knows the round trip, and why there is no path if there is none.
  await sleep(1500);
  const [xa, xb] = [(await a.call('state')).peers[2], (await b.call('state')).peers[1]];
  const said = [xa, xb].map((x) => `why ${x.why} (${x.why_text}), rtt ${x.rtt}`).join('; ');
  const want = why || [0, 0];
  check(xa.why === want[0] && xb.why === want[1], `${t}: ${said}`);
  check([xa, xb].every((x) => x.rtt >= 0 && x.rtt < 150), `${t}: a round trip on the path in use (${xa.rtt} and ${xb.rtt} ms)`);
  if (told) told([ia.servers, ib.servers]);
  // (Firefox reports an attempt that failed, which some cases here are about, as an error of the page.)
  const errors = [...await a.call('errors'), ...await b.call('errors')]
    .filter((e) => direct || !/^WebRTC: ICE failed/.test(e));
  check(errors.length === 0, `${t}: no page errors ${errors.join('; ')}`);
  await Promise.all([a.call('close'), b.call('close')]);
  await relay.stop();
}

const STUN = ['-stun', ':3478'];
const STUN_LAN = ['-stun', ':3478', '-stun-lan', LAN];

// The servers the first connection of each player was given.
const given = (t, ...want) => (lists) => {
  const got = lists.map((l) => (l[0] || []).join(' '));
  check(JSON.stringify(got) === JSON.stringify(want.map((w) => w.join(' '))), `${t}: given ${JSON.stringify(got)}`);
};
const HOST = `stun:${PUBLIC}:3478`, ONSITE = `stun:${LAN}:3478`;

const scenarios = {
  // The network itself works: in one subnet nothing new is needed.
  async onesubnet({ A, A2 }, t) {
    router();
    await pair(t, A, A2, { direct: true, told: given(t, [GAME_STUN], [GAME_STUN]) });
  },
  // As up to 0.7.0, and with a new relay that has no STUN server.
  async without({ A, B }, t) {
    router();
    await pair(t, A, B, { direct: false, told: given(t, [GAME_STUN], [GAME_STUN]), why: [SAME_SITE, SAME_SITE] });
  },
  // A router that keeps the source: the relay's public name is enough.
  async keeps({ A, B }, t) {
    router();
    await pair(t, A, B, { args: STUN, direct: true, told: given(t, [GAME_STUN, HOST], [GAME_STUN, HOST]) });
  },
  // A router that puts its own address: it is not, without -stun-lan ...
  async replaces({ A, B }, t) {
    router({ masquerade: true });
    await pair(t, A, B, { args: STUN, direct: false, why: [SAME_SITE, SAME_SITE] });
  },
  // ... and with it, it is.
  async replaceslan({ A, B }, t) {
    router({ masquerade: true });
    const want = [GAME_STUN, HOST, ONSITE];
    await pair(t, A, B, { args: STUN_LAN, direct: true, told: given(t, want, want) });
  },
  // A router that puts its public address: the relay cannot tell who is at home,
  // unless it is told that this address is.
  async replacespublic({ A, B }, t) {
    router({ masquerade: 'public' });
    await pair(`${t} default`, A, B, { args: STUN_LAN, direct: false, told: given(`${t} default`, [GAME_STUN, HOST], [GAME_STUN, HOST]), why: [SAME_SITE, SAME_SITE] });
    const want = [GAME_STUN, HOST, ONSITE];
    await pair(`${t} listed`, A, B, { args: [...STUN_LAN, '-stun-lan-for', `private,${PUBLIC}/32`], direct: true, told: given(`${t} listed`, want, want) });
  },
  // One subnet that keeps its players apart: a STUN server on the site does not
  // help, and without one vnet cannot tell.
  async guests({ A, A2 }, t) {
    router({ masquerade: true });
    isolate(true);
    try {
      await pair(`${t} default`, A, A2, { args: STUN, direct: false, why: [SAME_SITE, SAME_SITE] });
      await pair(`${t} lan`, A, A2, { args: STUN_LAN, direct: false, why: [BLOCKED, BLOCKED] });
    } finally {
      isolate(false);
    }
  },
  // A port that browsers block costs the relay's server, no more.
  async blockedport({ A, A2 }, t) {
    router();
    await pair(t, A, A2, { args: ['-stun', ':5060'], direct: true, told: given(t, [GAME_STUN], [GAME_STUN]) });
  },
  // Nothing turned round at all, over WebSocket and over WebTransport.
  async lan({ A, B }, t) {
    router({ forwardStun: false });
    const want = [GAME_STUN, HOST, ONSITE];
    await pair(`${t} ws`, A, B, { args: STUN_LAN, direct: true, told: given(`${t} ws`, want, want) });
    await pair(`${t} wt`, A, B, { args: STUN_LAN, direct: true, backend: 'wt', told: given(`${t} wt`, want, want) });
  },
  // Each sees its own address on the site, and the router lets nothing across.
  async blocked({ A, B }, t) {
    router({ forwardStun: false });
    apart(true);
    try {
      await pair(t, A, B, { args: STUN_LAN, direct: false, why: [BLOCKED, BLOCKED] });
    } finally {
      apart(false);
    }
  },
  // UDP blocked altogether for one player, with each of the two as the one.
  async noudp({ A, B }, t) {
    router();
    noUdp(true);
    try {
      await pair(`${t} first`, A, B, { args: STUN, direct: false, why: [NO_STUN_HERE, NO_STUN_THERE] });
      await pair(`${t} second`, B, A, { args: STUN, direct: false, why: [NO_STUN_THERE, NO_STUN_HERE] });
    } finally {
      noUdp(false);
    }
  },
  async firewalled({ A, B }, t) {
    router({ forwardStun: false });
    firewall(true);
    try {
      await pair(t, A, B, { args: STUN_LAN, direct: true });
    } finally {
      firewall(false);
    }
  },
  // A player out on the internet is not told the LAN address, and gets a path.
  async internet({ A, C }, t) {
    router();
    await pair(t, A, C, { args: STUN_LAN, direct: true, onsite: false, told: given(t, [GAME_STUN, HOST, ONSITE], [GAME_STUN, HOST]) });
  },
};

async function main() {
  const unknown = ONLY.filter((n) => !scenarios[n]);
  if (!NETNS || unknown.length) throw new Error(unknown.length ? 'no such scenario: ' + unknown.join(', ') : '--netns is needed');
  // The game's STUN server: a second relay, out on the internet.
  const gameStun = await startRelay('W', ['-udp', '', '-http', '', '-stun', '203.0.113.9:3478']);
  const players = {};
  for (const [name, ns, browser] of [['A', 'A', FIRST], ['A2', 'A2', SECOND], ['B', 'B', SECOND], ['C', 'W', SECOND]]) {
    players[name] = await startPlayer(ns, browser);
  }
  console.log(`first player: ${await players.A.ready}; second player: ${await players.B.ready}`);
  for (const [n, run] of Object.entries(scenarios)) {
    if (ONLY.length && !ONLY.includes(n)) continue;
    console.log(n);
    await run(players, n);
  }
  await Promise.all(Object.values(players).map((p) => p.stop()));
  await gameStun.stop();
}

if (arg('player')) {
  player(arg('player')).catch((e) => { console.error('ERROR:', e); process.exit(1); });
} else {
  // A hang must not block a CI job: the whole test takes a few minutes.
  setTimeout(() => { console.error('ERROR: watchdog: still running after 8 minutes'); process.exit(1); }, 8 * 60000).unref();
  main().then(() => {
    console.log(failureCount() ? `\n${failureCount()} check(s) FAILED` : '\nall LAN direct-path checks passed');
    process.exit(failureCount() ? 1 : 0);
  }, (e) => { console.error('ERROR:', e); process.exit(1); });
}
