// SPDX-License-Identifier: MIT
// The browser side of direct peer paths: WebRTC data channels, for Emscripten
// builds. direct.c decides when a connection is made, and only does so after
// both players have agreed (doco/16-direct-peer-paths.md).
//
// As in relay_wt.c, the browser API is promise and event based, so the EM_JS
// functions keep a small state object per vnet context in JavaScript, queue
// what happens there, and C collects it (vnet_poll() -> vnet_rtc_event). The
// one way back into C is the optional wake callback, which only schedules a
// poll. Every handler checks that its connection is still there (peer.gone), and
// the wake that its context is: events can fire long after a close.
//
// Session descriptions and candidates come from other players. They are passed
// as strings to setRemoteDescription() and addIceCandidate() and are never part
// of any evaluated code.
#include "direct.h"

#if !defined(__EMSCRIPTEN__)
int vnet__direct_rtc_make(vnet *v, const direct_rtc_ops **ops, void **rtc) {
    (void)v;
    (void)ops;
    (void)rtc;
    return VNET_ENOTSUP;  // WebRTC exists in browser builds only
}
#else

#include <emscripten.h>
#include <stdlib.h>

// A channel whose send buffer is this full is not keeping up: new datagrams are
// dropped rather than queued behind stale ones (as in relay_ws.c).
#define JS_MAX_BUFFERED_BYTES 65536
// Datagrams per connection waiting in JavaScript for C; more are dropped.
#define JS_INBOX_MESSAGES 256
// Local candidates per connection waiting for C.
#define JS_MAX_CANDIDATES 64

EM_JS_DEPS(vnet_rtc_deps, "$getWasmTableEntry,$UTF8ToString,$stringToUTF8,$lengthBytesUTF8")

// Returns a context id (> 0), or 0 if this page has no WebRTC (a worker, an old
// browser). Makes no connection. wake_fn is a C function pointer
// (void (*)(void *)) or 0, called with wake_arg when there is something to
// collect.
EM_JS(int, vnet_rtc_open, (int inbox, int max_candidates, int max_msg, int wake_fn, int wake_arg), {
  if (typeof RTCPeerConnection === "undefined") return 0;
  var T = Module.vnetRTC || (Module.vnetRTC = { next: 1, s: {} });
  var s = { id: T.next++, nextPeer: 1, peers: {}, changed: false, off: [] };
  T.s[s.id] = s;
  s.wake = function () { if (wake_fn && T.s[s.id] === s) getWasmTableEntry(wake_fn)(wake_arg); };

  // The network changed: earlier failures say nothing about the new one.
  var changed = function () { s.changed = true; s.wake(); };
  var listen = function (target, type, fn) {
    if (!target || !target.addEventListener) return;
    target.addEventListener(type, fn);
    s.off.push(function () { target.removeEventListener(type, fn); });
  };
  listen(globalThis, "online", changed);
  // navigator.connection also fires "change" for every new estimate of the
  // bandwidth or the round-trip time. Only another kind of network counts; a
  // browser that does not say which kind it is has "online" only.
  var conn = typeof navigator !== "undefined" ? navigator.connection : null;
  var kind = conn ? conn.type : undefined;
  listen(conn, "change", function () {
    if (conn.type === kind) return;
    kind = conn.type;
    if (kind !== "none") changed();
  });

  // Per connection: ev, what C has to know, in order ([type, text]); q, the
  // messages of the channel; down, set once it is of no more use.
  var push = function (p, type, text) {
    if (p.gone) return;
    p.ev.push([type, text]);
    s.wake();
  };
  var down = function (p) {
    if (p.gone || p.down) return;
    p.down = true;
    s.wake();
  };
  // Descriptions and candidates are applied one after the other: a candidate may
  // not be added before the description it belongs to has been taken.
  s.then = function (p, fn) {
    p.chain = p.chain.then(function () { return p.gone ? null : fn(); }).catch(function () { down(p); });
  };
  // The description is handed over before it is applied, because applying it
  // starts the candidates, and they must come after it.
  s.describe = function (p, making) {
    return making.then(function (d) {
      if (p.gone) return null;
      push(p, 1, d.sdp);
      return p.pc.setLocalDescription(d);
    });
  };

  s.create = function (offerer, ice) {
    var p = { id: s.nextPeer++, offerer: offerer, pc: null, dc: null, ev: [], q: [], ncand: 0, last: false, down: false, told: false,
              gone: false, drops: 0, chain: Promise.resolve() };
    var servers = ice ? ice.split("\n").map(function (u) { return { urls: u }; }) : [];
    try {
      p.pc = new RTCPeerConnection({ iceServers: servers, bundlePolicy: "max-bundle" });
      // Made before the offer, or the offer has no application section.
      p.dc = p.pc.createDataChannel("vnet", { negotiated: true, id: 0, ordered: false, maxRetransmits: 0 });
    } catch (e) {
      try { if (p.pc) p.pc.close(); } catch (e2) {}
      return 0;
    }
    s.peers[p.id] = p;
    p.dc.binaryType = "arraybuffer";
    p.dc.onopen = function () { push(p, 3, ""); };
    p.dc.onclose = function () { down(p); };
    p.dc.onmessage = function (e) {
      if (p.gone || !(e.data instanceof ArrayBuffer)) return;
      if (e.data.byteLength > max_msg || p.q.length >= inbox) { p.drops++; return; }
      p.q.push(new Uint8Array(e.data));
      s.wake();
    };
    var dead = function (x) { return x === "disconnected" || x === "failed" || x === "closed"; };
    p.pc.onconnectionstatechange = p.pc.oniceconnectionstatechange = function () {
      if (dead(p.pc.connectionState) || dead(p.pc.iceConnectionState)) down(p);
    };
    p.pc.onicecandidate = function (e) {
      // The end is reported as null, as an empty candidate, or as both.
      var line = e.candidate ? e.candidate.candidate : "";
      if (p.last || p.ncand >= max_candidates) return;
      if (line === "") p.last = true;
      p.ncand++;
      push(p, 2, line);
    };
    if (offerer) s.then(p, function () { return s.describe(p, p.pc.createOffer()); });
    return p.id;
  };
  s.close = function (p) {
    p.gone = true;
    delete s.peers[p.id];
    p.ev = [];
    p.q = [];
    try { p.pc.close(); } catch (e) {}
    // The handlers hold p; whatever still fires finds p.gone.
  };
  return s.id;
})

EM_JS(int, vnet_rtc_create, (int id, int offerer, const char *ice), {
  var s = Module.vnetRTC && Module.vnetRTC.s[id];
  return s ? s.create(!!offerer, UTF8ToString(ice)) : 0;
})

EM_JS(void, vnet_rtc_remote, (int id, int pc, const char *sdp, int len), {
  var s = Module.vnetRTC && Module.vnetRTC.s[id];
  var p = s && s.peers[pc];
  if (!p) return;
  var d = { type: p.offerer ? "answer" : "offer", sdp: UTF8ToString(sdp, len) };
  s.then(p, function () {
    return p.pc.setRemoteDescription(d).then(function () {
      if (!p.offerer && !p.gone) return s.describe(p, p.pc.createAnswer());
    });
  });
})

EM_JS(void, vnet_rtc_candidate, (int id, int pc, const char *line, int len), {
  var s = Module.vnetRTC && Module.vnetRTC.s[id];
  var p = s && s.peers[pc];
  if (!p) return;
  // One m-line (the data channel's), so a candidate needs no more than its line.
  var c = { candidate: UTF8ToString(line, len), sdpMLineIndex: 0 };
  s.then(p, function () {
    // A candidate this browser cannot use is not the end of the others.
    return p.pc.addIceCandidate(c).catch(function () {});
  });
})

// 0, 1 if dropped because the browser is not keeping up, -1 when unusable.
EM_JS(int, vnet_rtc_send, (int id, int pc, const uint8_t *msg, int len, int max_buffered), {
  var s = Module.vnetRTC && Module.vnetRTC.s[id];
  var p = s && s.peers[pc];
  if (!p || p.dc.readyState !== "open") return -1;
  if (p.dc.bufferedAmount > max_buffered) { p.drops++; return 1; }
  try { p.dc.send(HEAPU8.slice(msg, msg + len)); } catch (e) { return -1; }
  return 0;
})

// The next event (DIRECT_EV_*): its length, -1 if there is none, -2 if it did
// not fit in cap (consumed). What a connection received before it went down
// comes before the news that it did.
EM_JS(int, vnet_rtc_event, (int id, int *pc, int *type, uint8_t *buf, int cap), {
  var s = Module.vnetRTC && Module.vnetRTC.s[id];
  if (!s) return -1;
  if (s.changed) { s.changed = false; HEAP32[pc >> 2] = 0; HEAP32[type >> 2] = 6; return 0; }
  for (var k in s.peers) {
    var p = s.peers[k];
    if (p.ev.length > 0) {
      var e = p.ev.shift();
      HEAP32[pc >> 2] = p.id;
      HEAP32[type >> 2] = e[0];
      var n = lengthBytesUTF8(e[1]);
      if (n >= cap) return -2;
      stringToUTF8(e[1], buf, cap);
      return n;
    }
    if (p.q.length > 0) {
      var m = p.q.shift();
      HEAP32[pc >> 2] = p.id;
      HEAP32[type >> 2] = 4;
      if (m.length > cap) return -2;
      HEAPU8.set(m, buf);
      return m.length;
    }
    if (p.down && !p.told) {
      p.told = true;
      HEAP32[pc >> 2] = p.id;
      HEAP32[type >> 2] = 5;
      return 0;
    }
  }
  return -1;
})

EM_JS(void, vnet_rtc_close, (int id, int pc), {
  var s = Module.vnetRTC && Module.vnetRTC.s[id];
  var p = s && s.peers[pc];
  if (p) s.close(p);
})

EM_JS(void, vnet_rtc_destroy, (int id), {
  var T = Module.vnetRTC;
  var s = T && T.s[id];
  if (!s) return;
  delete T.s[id];  // from here on the wake callback is not called
  for (var k in s.peers) s.close(s.peers[k]);
  s.off.forEach(function (remove) { remove(); });
  s.off = [];
})

typedef struct rtc_ctx {
    vnet *v;
    int id;
} rtc_ctx;

// Called by JavaScript (see vnet_rtc_open) from an event handler.
static void rtc_wake(void *arg) {
    rtc_ctx *c = arg;
    vnet__wake(c->v);
}

static int op_create(void *rtc, int offerer, const char *ice) {
    return vnet_rtc_create(((rtc_ctx *)rtc)->id, offerer, ice);
}

static void op_remote(void *rtc, int pc, const char *sdp, size_t len) {
    vnet_rtc_remote(((rtc_ctx *)rtc)->id, pc, sdp, (int)len);
}

static void op_candidate(void *rtc, int pc, const char *line, size_t len) {
    vnet_rtc_candidate(((rtc_ctx *)rtc)->id, pc, line, (int)len);
}

static int op_send(void *rtc, int pc, const uint8_t *msg, size_t len) {
    int rc = vnet_rtc_send(((rtc_ctx *)rtc)->id, pc, msg, (int)len, JS_MAX_BUFFERED_BYTES);
    return rc == 0 ? VNET_OK : rc > 0 ? VNET_EAGAIN : VNET_ENOTCONN;
}

static int op_event(void *rtc, int *pc, int *type, uint8_t *buf, size_t cap) {
    int n = vnet_rtc_event(((rtc_ctx *)rtc)->id, pc, type, buf, (int)cap);
    return n >= 0 ? n : n == -1 ? VNET_EAGAIN : VNET_EMSGSIZE;
}

static void op_close(void *rtc, int pc) { vnet_rtc_close(((rtc_ctx *)rtc)->id, pc); }

static void op_destroy(void *rtc) {
    vnet_rtc_destroy(((rtc_ctx *)rtc)->id);
    free(rtc);
}

static const direct_rtc_ops rtc_ops = {op_create, op_remote, op_candidate, op_send, op_event, op_close, op_destroy};

int vnet__direct_rtc_make(vnet *v, const direct_rtc_ops **ops, void **rtc) {
    rtc_ctx *c = calloc(1, sizeof *c);
    if (!c) return VNET_ENOTSUP;
    c->v = v;
    c->id = vnet_rtc_open(JS_INBOX_MESSAGES, JS_MAX_CANDIDATES, DIRECT_CHAN_MAX, v->wake ? (int)(uintptr_t)&rtc_wake : 0,
                          (int)(uintptr_t)c);
    if (c->id <= 0) {
        free(c);
        return VNET_ENOTSUP;
    }
    *ops = &rtc_ops;
    *rtc = c;
    return VNET_OK;
}

#endif /* __EMSCRIPTEN__ */
