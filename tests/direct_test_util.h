// SPDX-License-Identifier: MIT
// Helpers for the direct-path tests: a scripted relay transport, fake peer
// connections, and a small room that connects several real contexts.
#ifndef VNET_DIRECT_TEST_UTIL_H
#define VNET_DIRECT_TEST_UTIL_H

#include "relay_test_util.h"

extern "C" {
#include "direct.h"
}

#include <algorithm>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <set>

// ---- a relay transport the test reads and writes by hand (no token, like a WebSocket)

struct DirectTp {
    std::deque<Bytes> in;
    std::vector<Bytes> out;
    std::function<void(const Bytes &)> on_send;
    int state = RELAY_TP_OPEN;
    int send_rc = 0;  // what send() returns; when not 0 nothing is sent
    int waited = -1;  // the timeout vnet_wait() passed down
    const char *url = nullptr;  // the relay's URL, for its host
};
inline int DtState(void *p) { return static_cast<DirectTp *>(p)->state; }
inline int DtSend(void *p, const uint8_t *f, size_t n) {
    auto *t = static_cast<DirectTp *>(p);
    if (t->send_rc) return t->send_rc;
    if (t->on_send) t->on_send(Bytes(f, f + n));
    else t->out.emplace_back(f, f + n);
    return 0;
}
inline int DtRecv(void *p, uint8_t *buf, size_t cap) {
    auto *t = static_cast<DirectTp *>(p);
    if (t->in.empty()) return VNET_EAGAIN;
    Bytes b = t->in.front();
    t->in.pop_front();
    if (b.size() > cap) return VNET_EMSGSIZE;
    memcpy(buf, b.data(), b.size());
    return (int)b.size();
}
inline void DtDestroy(void *) {}
inline int DtWait(void *p, int ms) {
    static_cast<DirectTp *>(p)->waited = ms;
    return 0;
}
inline const char *DtUrl(void *p) { return static_cast<DirectTp *>(p)->url; }
inline const relay_transport_ops kDirectTpOps = {"relay-ws", 0, DtState, DtSend, DtRecv, DtDestroy, nullptr, DtWait, DtUrl};

// ---- fake peer connections. On their own they only record what they are told
// and hand over the events the test queues; an RtcNet joins two of them.

struct RtcEvent {
    int pc, type;
    Bytes data;
};

struct FakeRtc {
    struct Pc {
        bool offerer = false, closed = false;
        std::string ice;
        std::vector<std::string> remote, candidates;
        std::vector<Bytes> sent;
    };
    std::map<int, Pc> pcs;
    std::deque<RtcEvent> events;
    int next = 1;
    int refuse = 0;    // create() fails
    std::string refuse_url;  // create() fails with this among the servers
    int send_rc = 0;   // what send() returns
    bool destroyed = false;
    bool count_only = false;  // send() keeps nothing (allocation test)
    int n_sent = 0;
    std::function<void(int)> on_create;
    std::function<void(int)> on_remote;
    std::function<void(int, const Bytes &)> on_send;

    int created() const { return next - 1; }
    int open_count() const {
        int n = 0;
        for (auto &p : pcs) n += !p.second.closed;
        return n;
    }
    Pc &last() { return pcs.at(next - 1); }
    void Event(int pc, int type, const Bytes &d = {}) { events.push_back({pc, type, d}); }
};

inline const direct_rtc_ops kFakeRtcOps = {
    [](void *r, int offerer, const char *ice) {
        auto *f = static_cast<FakeRtc *>(r);
        if (f->refuse) return 0;
        if (!f->refuse_url.empty() && std::string(ice).find(f->refuse_url) != std::string::npos) return 0;
        int id = f->next++;
        f->pcs[id].offerer = offerer != 0;
        f->pcs[id].ice = ice;
        if (f->on_create) f->on_create(id);
        return id;
    },
    [](void *r, int pc, const char *sdp, size_t n) {
        auto *f = static_cast<FakeRtc *>(r);
        EXPECT_FALSE(f->pcs.at(pc).closed);
        f->pcs.at(pc).remote.emplace_back(sdp, n);
        if (f->on_remote) f->on_remote(pc);
    },
    [](void *r, int pc, const char *c, size_t n) {
        auto *f = static_cast<FakeRtc *>(r);
        EXPECT_FALSE(f->pcs.at(pc).closed);
        EXPECT_FALSE(f->pcs.at(pc).remote.empty()) << "a candidate before the description";
        f->pcs.at(pc).candidates.emplace_back(c, n);
    },
    [](void *r, int pc, const uint8_t *m, size_t n) {
        auto *f = static_cast<FakeRtc *>(r);
        EXPECT_FALSE(f->pcs.at(pc).closed);
        if (f->send_rc) return f->send_rc;
        f->n_sent++;
        if (f->count_only) return 0;
        f->pcs.at(pc).sent.emplace_back(m, m + n);
        if (f->on_send) f->on_send(pc, Bytes(m, m + n));
        return 0;
    },
    [](void *r, int *pc, int *type, uint8_t *buf, size_t cap) {
        auto *f = static_cast<FakeRtc *>(r);
        while (!f->events.empty()) {
            RtcEvent e = f->events.front();
            f->events.pop_front();
            if (e.pc && f->pcs[e.pc].closed) continue;
            *pc = e.pc;
            *type = e.type;
            if (e.data.size() > cap) return VNET_EMSGSIZE;
            if (!e.data.empty()) memcpy(buf, e.data.data(), e.data.size());
            return (int)e.data.size();
        }
        return VNET_EAGAIN;
    },
    [](void *r, int pc) {
        auto *f = static_cast<FakeRtc *>(r);
        EXPECT_FALSE(f->pcs.at(pc).closed) << "closed twice";
        f->pcs.at(pc).closed = true;
    },
    [](void *r) { static_cast<FakeRtc *>(r)->destroyed = true; },
};

// ---- peer control messages

struct Ctl {
    int peer = 0;  // destination (sent) or source
    int type = 0;
    uint32_t session = 0;
    int seq = 0, frag = 0, nfrags = 1;
    Bytes body;
};

inline Bytes CtlBytes(const Ctl &c) {
    Bytes b{'V', 'D', DIRECT_VER, (uint8_t)c.type, (uint8_t)(c.session >> 24), (uint8_t)(c.session >> 16),
            (uint8_t)(c.session >> 8), (uint8_t)c.session, (uint8_t)(c.seq >> 8), (uint8_t)c.seq, (uint8_t)c.frag,
            (uint8_t)c.nfrags};
    return Cat(b, c.body);
}

// The smallest thing that passes for a session description.
inline Bytes Sdp(const std::string &name) {
    return Str2Bytes("v=0\r\ns=" + name + "\r\nm=application 9 UDP/DTLS/SCTP webrtc-datachannel\r\n");
}

// A client-to-relay DATA frame that is a peer control message.
inline bool ParseCtl(const Bytes &f, Ctl *c) {
    if (f.size() < (size_t)RELAY_DATA_HDR_WS + DIRECT_HDR || f[0] != RELAY_T_DATA) return false;
    if (f[5] || f[6] || f[7] || f[8] || f[9] != 'V' || f[10] != 'D') return false;
    const uint8_t *m = f.data() + RELAY_DATA_HDR_WS;
    c->peer = f[4];
    c->type = m[3];
    c->session = (uint32_t)m[4] << 24 | (uint32_t)m[5] << 16 | (uint32_t)m[6] << 8 | m[7];
    c->seq = m[8] << 8 | m[9];
    c->frag = m[10];
    c->nfrags = m[11];
    c->body.assign(f.begin() + RELAY_DATA_HDR_WS + DIRECT_HDR, f.end());
    return true;
}

// A channel message: destination port, source port, payload.
inline Bytes Chan(int dport, int sport, const std::string &s) {
    return Cat(Bytes{(uint8_t)(dport >> 8), (uint8_t)dport, (uint8_t)(sport >> 8), (uint8_t)sport}, Str2Bytes(s));
}

// A ping: ports 0 and the flags.
inline Bytes Ping(int flags) { return Bytes{0, 0, 0, 0, (uint8_t)flags}; }

#endif
