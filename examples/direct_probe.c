/* SPDX-License-Identifier: MIT */
/*
 * direct_probe: the test program for direct peer paths (vnet_config.direct,
 * doco/16-direct-peer-paths.md). It enters a room, sends a numbered datagram to
 * every other member it was told about at a steady rate, and counts what arrives
 * from each of them. tests/browser/direct_browser.test.js drives it.
 *
 *   direct_probe --relay HOST:PORT|ws://HOST:PORT/vnet [--room CODE]
 *
 *   --peers N       send to 10.0.0.1 .. 10.0.0.N, without our own (default 2)
 *   --interval MS   between two datagrams to the same peer (default 33)
 *   --len N         payload bytes, 5 .. 1100 (default 60)
 *   --duration MS   leave after this long (default: natively 10000, in a page never)
 *   --direct        turn direct paths on
 *   --rtt           measure the round trip to each peer (vnet_config.peer_rtt)
 *   --stun URL      the STUN server for them. Without it there is NONE: a test
 *                   must not contact a third party
 *   --wake          browser: poll from the wake callback too
 *   --backend auto|ws|wt|udp, --relay-wt URL, --cert-hash HEX, --timeout MS
 *
 * It prints "ROOM <code> <address> <transport>" and at the end "RESULT {json}".
 * For each peer the JSON has its path and, from vnet_get_peer_info(), "rtt" (ms,
 * -1: not known), "why" (the VNET_WHY_* number), "attempts" and "why_text".
 *
 * A page also keeps that JSON up to date in window.vnetProbe and obeys the words
 * pushed to window.vnetProbeCmd: "off" and "on" (vnet_set_direct), "stop" and
 * "go" (sending), "freeze" (the main loop ends; only wake-ups are left), "mark"
 * (forget the longest gap so far) and "quit" (vnet_destroy).
 *
 * It also compiles against older versions of vnet, which is how the test gets a
 * member that has never heard of direct paths.
 */
#define _POSIX_C_SOURCE 200809L
#include "vnet.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(__EMSCRIPTEN__)
#include <emscripten.h>
#endif

#define PORT 5000
#define MAX_PEER 253
#define MAX_SEQ 65536

#define HAS_DIRECT (VNET_VERSION_MAJOR > 0 || VNET_VERSION_MINOR >= 6)
#define HAS_PEER_INFO (VNET_VERSION_MAJOR > 0 || VNET_VERSION_MINOR >= 9)

typedef struct count {
    uint32_t sent;
    uint32_t got;           /* datagrams, copies included */
    uint32_t unique;
    uint32_t first, last;   /* lowest and highest number seen */
    uint64_t last_at, max_gap;
    uint8_t seen[MAX_SEQ / 8];
} count;

static struct {
    vnet *v;
    int sock, peers, len, sending, entered, done, direct, rtt;
    uint64_t interval, duration, timeout, t0, next_send, entered_at;
    uint32_t bad;           /* wrong length or content */
    count c[MAX_PEER + 1];
    int self;
    uint64_t steps;
} g;

static uint8_t fill(uint32_t seq, int i) { return (uint8_t)(seq * 31u + (uint32_t)i); }

static vnet_addr member(int octet) {
    vnet_addr a;
    memset(&a, 0, sizeof a);
    a.family = VNET_AF_IPV4;
    a.bytes[0] = 10;
    a.bytes[3] = (uint8_t)octet;
    a.port = PORT;
    return a;
}

#if defined(__EMSCRIPTEN__)
EM_JS(void, probe_publish, (const char *json), { window.vnetProbe = JSON.parse(UTF8ToString(json)); })
EM_JS(int, probe_command, (void), {
  var c = (window.vnetProbeCmd || []).shift();
  return c ? 1 + ["off", "on", "stop", "go", "freeze", "mark", "quit"].indexOf(c) : 0;
})
#endif

static size_t report(char *out, size_t cap) {
    static const char *const paths[] = {"relay", "probing", "direct"};
    vnet_status_info st;
    vnet_stats s;
    vnet_status(g.v, &st);
    vnet_get_stats(g.v, &s);
    size_t n = 0;
#define ADD(...) do { \
        int k_ = snprintf(out + n, cap - n, __VA_ARGS__); \
        if (k_ > 0 && (size_t)k_ < cap - n) n += (size_t)k_; \
    } while (0)
    ADD("{\"status\":%d,\"room\":\"%s\",\"self\":%d,\"steps\":%u,\"bad\":%u,\"peers\":{", (int)st.state, st.room, g.self,
        (unsigned)g.steps, (unsigned)g.bad);
    int any = 0;
    for (int o = 1; o <= g.peers; o++) {
        const count *c = &g.c[o];
        if (o == g.self) continue;
        const char *path = "none";
#if HAS_DIRECT
        vnet_addr a = member(o);
        int p = vnet_peer_path(g.v, &a);
        if (p >= 0) path = paths[p];
#else
        (void)paths;
#endif
        /* missing: not here although a later one is. (Before the first one the peer
         * may not have been in the room.) */
        uint32_t missing = c->unique ? c->last - c->first + 1 - c->unique : 0;
        ADD("%s\"%d\":{\"path\":\"%s\",\"sent\":%u,\"got\":%u,\"missing\":%u,\"copies\":%u,\"max_gap\":%u", any++ ? "," : "",
            o, path, (unsigned)c->sent, (unsigned)c->got, (unsigned)missing, (unsigned)(c->got - c->unique),
            (unsigned)c->max_gap);
#if HAS_PEER_INFO
        vnet_addr who = member(o);
        vnet_peer_info info;
        if (vnet_get_peer_info(g.v, &who, &info) == VNET_OK)
            ADD(",\"rtt\":%d,\"why\":%d,\"attempts\":%d,\"why_text\":\"%s\"", info.rtt_ms, info.why, info.attempts,
                vnet_why_string(info.why));  /* (no sentence of ours needs escaping) */
#endif
        ADD("}");
    }
    ADD("},\"stats\":{\"unroutable\":%u,\"tx_dropped\":%u,\"rx_overflow\":%u,\"wire_datagrams\":%u", (unsigned)s.unroutable,
        (unsigned)s.tx_dropped, (unsigned)s.rx_overflow, (unsigned)s.wire_datagrams);
#if HAS_DIRECT
    ADD(",\"direct_tx\":%u,\"direct_rx\":%u,\"direct_up\":%u,\"direct_failed\":%u,\"direct_down\":%u",
        (unsigned)s.direct_tx_datagrams, (unsigned)s.direct_rx_datagrams, (unsigned)s.direct_up, (unsigned)s.direct_failed,
        (unsigned)s.direct_down);
#endif
    ADD("}}");
#undef ADD
    return n;
}

static void finish(void) {
    static char json[65536];
    if (g.done) return;
    g.done = 1;
    report(json, sizeof json);
    printf("RESULT %s\n", json);
    fflush(stdout);
    vnet_destroy(g.v);
    g.v = NULL;
}

static void receive(uint64_t now) {
    uint8_t b[VNET_MAX_DATAGRAM];
    vnet_addr from;
    int n;
    while ((n = vnet_recvfrom(g.v, g.sock, b, sizeof b, &from)) >= 0) {
        count *c = &g.c[from.bytes[3] <= MAX_PEER ? from.bytes[3] : 0];
        uint32_t seq = n >= 5 ? (uint32_t)b[1] << 24 | (uint32_t)b[2] << 16 | (uint32_t)b[3] << 8 | b[4] : MAX_SEQ;
        int ok = n >= 5 && b[0] == 'P' && seq < MAX_SEQ;
        for (int i = 5; ok && i < n; i++) ok = b[i] == fill(seq, i);
        if (!ok) {
            g.bad++;
            continue;
        }
        if (c->got && now - c->last_at > c->max_gap) c->max_gap = now - c->last_at;
        c->last_at = now;
        if (!c->got || seq < c->first) c->first = seq;
        if (!c->got || seq > c->last) c->last = seq;
        c->got++;
        if (!(c->seen[seq / 8] & (1u << (seq % 8)))) {
            c->seen[seq / 8] = (uint8_t)(c->seen[seq / 8] | (1u << (seq % 8)));
            c->unique++;
        }
    }
}

static void send_round(void) {
    uint8_t b[VNET_MAX_DATAGRAM];
    for (int o = 1; o <= g.peers; o++) {
        uint32_t seq = g.c[o].sent;
        if (o == g.self || seq >= MAX_SEQ) continue;
        vnet_addr to = member(o);
        b[0] = 'P';
        b[1] = (uint8_t)(seq >> 24);
        b[2] = (uint8_t)(seq >> 16);
        b[3] = (uint8_t)(seq >> 8);
        b[4] = (uint8_t)seq;
        for (int i = 5; i < g.len; i++) b[i] = fill(seq, i);
        vnet_sendto(g.v, g.sock, b, (size_t)g.len, &to);
        g.c[o].sent++;
    }
}

static void step(void) {
    if (g.done) return;
    g.steps++;
    vnet_poll(g.v);
    uint64_t now = vnet_time(g.v);
    vnet_status_info st;
    int state = vnet_status(g.v, &st);
    if (state == VNET_STATUS_FAILED || (state != VNET_STATUS_READY && now - g.t0 > g.timeout)) {
        finish();
        return;
    }
    if (state == VNET_STATUS_READY) {
        if (!g.entered) {
            char self[40];
            g.entered = 1;
            g.entered_at = g.next_send = now;
            g.self = st.self.bytes[3];
            vnet_addr_to_string(&st.self, self, sizeof self);
            printf("ROOM %s %s %s\n", st.room, self, st.transport);
            fflush(stdout);
        }
        receive(now);
        if (now > g.next_send + 500) g.next_send = now; /* the loop stood still: do not catch up */
        for (; now >= g.next_send; g.next_send += g.interval)
            if (g.sending) send_round();
        if (g.duration && now - g.entered_at > g.duration) {
            finish();
            return;
        }
    }
#if defined(__EMSCRIPTEN__)
    int cmd;
    while (!g.done && (cmd = probe_command()) != 0) {
        switch (cmd) {
            case 1: vnet_set_direct(g.v, VNET_DIRECT_OFF); break;
            case 2: vnet_set_direct(g.v, VNET_DIRECT_AUTO); break;
            case 3: g.sending = 0; break;
            case 4: g.sending = 1; break;
            case 5: emscripten_cancel_main_loop(); break;
            case 6:
                for (int o = 0; o <= MAX_PEER; o++) g.c[o].max_gap = 0;
                break;
            case 7: finish(); break;
            default: break;
        }
    }
    if (!g.done) {
        static char json[65536];
        report(json, sizeof json);
        probe_publish(json);
    }
#endif
}

#if defined(__EMSCRIPTEN__)
static void loop(void) {
    step();
    if (g.done) emscripten_cancel_main_loop();
}
static int g_scheduled;
static void run_step(void *arg) {
    (void)arg;
    g_scheduled = 0;
    step();
}
static void on_wake(void *user) {
    (void)user;
    if (g_scheduled) return;
    g_scheduled = 1;
    emscripten_async_call(run_step, NULL, 0);
}
#endif

int main(int argc, char **argv) {
    const char *relay = NULL, *room = NULL, *backend = "auto", *relay_wt = NULL, *cert_hash = NULL, *stun = NULL;
    int wake = 0;
    g.peers = 2;
    g.interval = 33;
    g.len = 60;
    g.timeout = 30000;
    g.sending = 1;
#if !defined(__EMSCRIPTEN__)
    g.duration = 10000;
#endif
    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        const char *val = i + 1 < argc ? argv[i + 1] : NULL;
        if (!strcmp(a, "--direct")) g.direct = 1;
        else if (!strcmp(a, "--wake")) wake = 1;
        else if (!strcmp(a, "--rtt")) g.rtt = 1;
        else if (!val) goto usage;
        else if (!strcmp(a, "--relay")) relay = argv[++i];
        else if (!strcmp(a, "--room")) room = argv[++i];
        else if (!strcmp(a, "--peers")) g.peers = atoi(argv[++i]);
        else if (!strcmp(a, "--interval")) g.interval = (uint64_t)atoll(argv[++i]);
        else if (!strcmp(a, "--len")) g.len = atoi(argv[++i]);
        else if (!strcmp(a, "--duration")) g.duration = (uint64_t)atoll(argv[++i]);
        else if (!strcmp(a, "--timeout")) g.timeout = (uint64_t)atoll(argv[++i]);
        else if (!strcmp(a, "--stun")) stun = argv[++i];
        else if (!strcmp(a, "--backend")) backend = argv[++i];
        else if (!strcmp(a, "--relay-wt")) relay_wt = argv[++i];
        else if (!strcmp(a, "--cert-hash")) cert_hash = argv[++i];
        else goto usage;
    }
    if (!relay || g.peers < 1 || g.peers > MAX_PEER || g.interval < 1 || g.len < 5 || g.len > VNET_MAX_DATAGRAM) goto usage;

    vnet_config cfg;
    vnet_config_init(&cfg);
    cfg.backend = !strcmp(backend, "ws") ? VNET_BACKEND_RELAY_WS : !strcmp(backend, "wt") ? VNET_BACKEND_RELAY_WT
                : !strcmp(backend, "udp") ? VNET_BACKEND_RELAY_UDP : VNET_BACKEND_RELAY_AUTO;
    cfg.relay = relay;
    cfg.relay_udp = strstr(relay, "://") ? NULL : relay;
    cfg.relay_wt = relay_wt;
    cfg.relay_cert_sha256 = cert_hash;
    cfg.room = room && *room ? room : NULL;
    cfg.rx_queue_len = 1024;
#if HAS_PEER_INFO
    cfg.peer_rtt = g.rtt;
#endif
#if defined(__EMSCRIPTEN__)
    if (wake) cfg.wake = on_wake;
#endif
    (void)wake;
#if HAS_DIRECT
    vnet_ice_server ice = {stun, NULL, NULL};
    cfg.direct = g.direct ? VNET_DIRECT_AUTO : VNET_DIRECT_OFF;
    cfg.ice_servers = &ice;
    cfg.ice_server_count = stun ? 1 : 0;
#endif
    (void)stun;
    int err = 0;
    g.v = vnet_create(&cfg, &err);
    if (!g.v) {
        fprintf(stderr, "vnet_create: %s\n", vnet_strerror(err));
        return 1;
    }
    g.sock = vnet_open(g.v, PORT);
    g.t0 = vnet_time(g.v);
#if defined(__EMSCRIPTEN__)
    emscripten_set_main_loop(loop, 0, 1);
#else
    while (!g.done) {
        step();
        if (!g.done) vnet_wait(g.v, 5);
    }
#endif
    return 0;

usage:
    fprintf(stderr, "usage: %s --relay HOST:PORT|ws://HOST:PORT/vnet [--room CODE] [--peers N] [--interval MS] [--len N]\n"
                    "          [--duration MS] [--direct] [--rtt] [--stun URL] [--wake] [--backend auto|ws|wt|udp] [--relay-wt URL]\n"
                    "          [--cert-hash HEX] [--timeout MS]\n", argv[0]);
    return 2;
}
