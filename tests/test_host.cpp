// SPDX-License-Identifier: MIT
// The host's controls (doco/21-host-controls.md): the client's side, with a
// hand-moved clock and a scripted transport. The same against the real relay is
// in test_relay_integration.cpp; direct paths to members who go are in
// test_direct.cpp.
#include "relay_test_util.h"

#include <deque>

extern "C" {
#include "host.h"
}

extern unsigned long g_alloc_calls;

namespace {

struct HostTp {
    std::deque<Bytes> in;
    std::vector<Bytes> out;
    int state = RELAY_TP_OPEN;
    int waited = -1;  // the timeout vnet_wait() passed down
};

int TpState(void *p) { return static_cast<HostTp *>(p)->state; }
int TpWait(void *p, int timeout_ms) {
    static_cast<HostTp *>(p)->waited = timeout_ms;
    return 0;
}
int TpSend(void *p, const uint8_t *f, size_t n) {
    static_cast<HostTp *>(p)->out.emplace_back(f, f + n);
    return 0;
}
int TpRecv(void *p, uint8_t *buf, size_t cap) {
    auto *t = static_cast<HostTp *>(p);
    if (t->in.empty()) return VNET_EAGAIN;
    Bytes b = t->in.front();
    t->in.pop_front();
    if (b.size() > cap) return VNET_EMSGSIZE;
    memcpy(buf, b.data(), b.size());
    return (int)b.size();
}
void TpDestroy(void *) {}
size_t TpShort(void *) { return 200; }  // datagrams that may not fit: the size is probed

const relay_transport_ops kWs = {"relay-ws", 0, TpState, TpSend, TpRecv, TpDestroy, nullptr, nullptr, nullptr};
const relay_transport_ops kUdpStyle = {"relay-udp", RELAY_TPF_UDP_STYLE, TpState, TpSend, TpRecv, TpDestroy,
                                       nullptr, nullptr, nullptr};
const relay_transport_ops kProbing = {"relay-wt", 0, TpState, TpSend, TpRecv, TpDestroy, TpShort, nullptr, nullptr};

const relay_transport_ops kWaits = {"relay-ws", 0, TpState, TpSend, TpRecv, TpDestroy, nullptr, TpWait, nullptr};

Bytes Ack(uint16_t seq, int result) {
    return Bytes{RELAY_T_HOST_ACK, (uint8_t)(seq >> 8), (uint8_t)seq, (uint8_t)result};
}
Bytes Frame(uint16_t seq, Bytes op) {
    Bytes f{RELAY_T_HOST, (uint8_t)(seq >> 8), (uint8_t)seq};
    f.insert(f.end(), op.begin(), op.end());
    return f;
}
Bytes Remove(int octet, int id, bool ban) { return Bytes{1, (uint8_t)octet, (uint8_t)(id >> 8), (uint8_t)id, (uint8_t)ban}; }
const Bytes kClear{4}, kClose{5};

vnet_member Who(int octet, uint32_t id) {
    vnet_member m;
    memset(&m, 0, sizeof m);
    m.addr.family = VNET_AF_IPV4;
    m.addr.bytes[0] = 10;
    m.addr.bytes[3] = (uint8_t)octet;
    m.id = id;
    return m;
}

// "1:0:2#7" what, result and (a removal) who.
std::string Results(vnet *v) {
    std::string s;
    vnet_host_result r;
    for (int i = 0; i < 100 && vnet_next_host_result(v, &r) == 1; i++) {
        if (!s.empty()) s += " ";
        s += std::to_string(r.what) + ":" + std::to_string(r.result);
        if (r.what == VNET_HOST_REMOVE) {
            EXPECT_EQ(r.member.addr.family, VNET_AF_IPV4);
            s += ":" + std::to_string(r.member.addr.bytes[3]) + "#" + std::to_string(r.member.id);
        } else {
            EXPECT_EQ(r.member.addr.family, 0);
            EXPECT_EQ(r.member.id, 0u);
        }
    }
    return s;
}

using V = std::vector<Bytes>;

class Host : public VnetTest {
protected:
    void TearDown() override { vnet_destroy(v); }

    // A context that has asked for a room and not yet heard.
    void Dial(int octet = 1, const relay_transport_ops *ops = &kWs) {
        vnet_destroy(v);
        tp = HostTp();
        seen = 0;
        vnet_config cfg;
        vnet_config_init(&cfg);
        cfg.backend = VNET_BACKEND_RELAY_WS;
        cfg.ignore_env = 1;
        cfg.clock = TestClockFn;
        cfg.clock_user = &clk;
        cfg.keepalive_ms = 5000;
        cfg.room = octet == 1 ? nullptr : "WXYZ23";
        v = vnet__create_with_relay_transport(&cfg, ops, &tp, nullptr);
        ASSERT_NE(v, nullptr);
        vnet_poll(v);
    }
    void Start(int octet = 1, const relay_transport_ops *ops = &kWs) {
        Dial(octet, ops);
        tp.in.push_back(RoomFrame(tp.out.at(0), octet, "WXYZ23"));
        vnet_poll(v);
        ASSERT_EQ(vnet_status(v, nullptr), VNET_STATUS_READY);
        seen = tp.out.size();
    }
    // The HOST frames that have gone out since the last call.
    V Sent() {
        V got;
        for (; seen < tp.out.size(); seen++) {
            const Bytes &f = tp.out[seen];
            if (!f.empty() && f[0] == RELAY_T_HOST) got.push_back(f);
        }
        return got;
    }
    V Poll(uint64_t ms = 0) {
        clk.now += ms;
        tp.in.push_back(B({RELAY_T_KEEPALIVE}));
        vnet_poll(v);
        return Sent();
    }
    V Take(const Bytes &frame) {
        tp.in.push_back(frame);
        return Poll();
    }
    int Error() {
        vnet_status_info i;
        return vnet_status(v, &i) == VNET_STATUS_FAILED ? i.error : 0;
    }

    HostTp tp;
    size_t seen = 0;
    TestClockState clk;
    vnet *v = nullptr;
};

TEST_F(Host, OnlyACreatorInARoomAsks) {
    vnet_member m = Who(2, 7);
    vnet_host_result r;
    EXPECT_EQ(vnet_remove_member(nullptr, &m, 0), VNET_EINVAL);
    EXPECT_EQ(vnet_clear_bans(nullptr), VNET_EINVAL);
    EXPECT_EQ(vnet_close_room(nullptr), VNET_EINVAL);
    EXPECT_EQ(vnet_next_host_result(nullptr, &r), 0);

    Dial();  // still connecting
    EXPECT_EQ(vnet_remove_member(v, &m, 0), VNET_ENOTCONN);
    EXPECT_EQ(vnet_clear_bans(v), VNET_ENOTCONN);
    EXPECT_EQ(vnet_close_room(v), VNET_ENOTCONN);

    Start(2);  // a joiner
    EXPECT_EQ(vnet_remove_member(v, &m, 0), VNET_ENOTSUP);
    EXPECT_EQ(vnet_clear_bans(v), VNET_ENOTSUP);
    EXPECT_EQ(vnet_close_room(v), VNET_ENOTSUP);
    EXPECT_EQ(Poll(100), V{});

    vnet_config cfg;
    vnet_config_init(&cfg);
    cfg.backend = VNET_BACKEND_LOOPBACK;
    cfg.ignore_env = 1;
    vnet *local = vnet_create(&cfg, nullptr);
    ASSERT_NE(local, nullptr);
    EXPECT_EQ(vnet_remove_member(local, &m, 0), VNET_ENOTSUP);
    EXPECT_EQ(vnet_clear_bans(local), VNET_ENOTSUP);
    EXPECT_EQ(vnet_close_room(local), VNET_ENOTSUP);
    EXPECT_EQ(vnet_next_host_result(local, &r), 0);
    vnet_destroy(local);

    Start();
    EXPECT_EQ(vnet_remove_member(v, nullptr, 0), VNET_EINVAL);
    for (vnet_member bad : {Who(1, 1), Who(0, 7), Who(255, 7), Who(2, 0), Who(2, 0x10000)}) {
        int rc = vnet_remove_member(v, &bad, 0);
        if (bad.addr.bytes[3] == 255) continue;  // (nobody is there: "done")
        EXPECT_EQ(rc, VNET_EINVAL) << (int)bad.addr.bytes[3] << "#" << bad.id;
    }
    vnet_member other = m;
    other.addr.bytes[1] = 1;
    EXPECT_EQ(vnet_remove_member(v, &other, 0), VNET_EINVAL);
    other = m;
    other.addr.family = 0;
    EXPECT_EQ(vnet_remove_member(v, &other, 0), VNET_EINVAL);

    tp.state = RELAY_TP_FAILED;
    vnet_poll(v);
    EXPECT_EQ(vnet_close_room(v), VNET_ENOTCONN);
}

TEST_F(Host, OneAtATimeInTheOrderOfTheCalls) {
    Start();
    vnet_member m = Who(2, 0x0107), n = Who(3, 9);
#ifdef VNET_TEST_COUNT_ALLOCS
    g_alloc_calls = 0;
#endif
    ASSERT_EQ(vnet_remove_member(v, &m, 0), VNET_OK);
    ASSERT_EQ(vnet_remove_member(v, &n, 5), VNET_OK);
    ASSERT_EQ(vnet_clear_bans(v), VNET_OK);
    ASSERT_EQ(vnet_close_room(v), VNET_OK);
    EXPECT_EQ(Sent(), V{}) << "goes out from vnet_poll()";
    EXPECT_EQ(Poll(), V{Frame(1, Remove(2, 0x0107, false))});
    EXPECT_EQ(Results(v), "");
    EXPECT_EQ(Take(Ack(2, 0)), V{}) << "not the one on its way";
    EXPECT_EQ(Results(v), "");
    EXPECT_EQ(Take(Ack(1, 0)), V{Frame(2, Remove(3, 9, true))});
    EXPECT_EQ(Take(Ack(1, 5)), V{}) << "an old one again";
    EXPECT_EQ(Take(Ack(2, 3)), V{Frame(3, kClear)});
    EXPECT_EQ(Take(Ack(3, 0)), V{Frame(4, kClose)});
    EXPECT_EQ(Take(Ack(4, 0)), V{});
    EXPECT_EQ(Results(v), "1:0:2#263 1:1:3#9 4:0 5:0");
#ifdef VNET_TEST_COUNT_ALLOCS
    EXPECT_EQ(g_alloc_calls, 0u);
#endif
    EXPECT_EQ(Poll(5000), V{});
}

TEST_F(Host, TheRelaysResults) {
    Start();
    vnet_member m = Who(2, 7);
    const int expect[] = {VNET_HOST_DONE,       VNET_HOST_REFUSED,  VNET_HOST_REFUSED, VNET_HOST_BAN_SHARED,
                          VNET_HOST_BAN_OWN,    VNET_HOST_BAN_FULL, VNET_HOST_BAN_GONE, VNET_HOST_REFUSED};
    const int relay[] = {0, 1, 2, 3, 4, 5, 6, 255};
    for (int i = 0; i < 8; i++) {
        ASSERT_EQ(vnet_remove_member(v, &m, 1), VNET_OK);
        Poll();
        tp.in.push_back(B({RELAY_T_HOST_ACK, 0, (uint8_t)(i + 1)}));  // cut short
        tp.in.push_back(Cat(Ack((uint16_t)(i + 1), 0), B({0})));       // too long
        Poll();
        EXPECT_EQ(Results(v), "");
        Take(Ack((uint16_t)(i + 1), relay[i]));
        EXPECT_EQ(Results(v), "1:" + std::to_string(expect[i]) + ":2#7") << relay[i];
    }
}

TEST_F(Host, SixteenWaitOrAreNotCollected) {
    Start();
    for (int i = 0; i < 16; i++) ASSERT_EQ(vnet_clear_bans(v), VNET_OK) << i;
    EXPECT_EQ(vnet_close_room(v), VNET_EAGAIN);
    for (int i = 1; i <= 16; i++) {
        Poll();
        Take(Ack((uint16_t)i, 0));
    }
    EXPECT_EQ(vnet_close_room(v), VNET_EAGAIN) << "results not collected";
    vnet_host_result r;
    ASSERT_EQ(vnet_next_host_result(v, &r), 1);
    EXPECT_EQ(vnet_close_room(v), VNET_OK);
    EXPECT_EQ(Poll(), V{Frame(17, kClose)});
}

// A relay up to 0.9.0 ignores the frame.
TEST_F(Host, FiveTriesASecondApartAndThenUnsupported) {
    Start();
    ASSERT_EQ(vnet_clear_bans(v), VNET_OK);
    ASSERT_EQ(vnet_close_room(v), VNET_OK);
    EXPECT_EQ(Poll(), V{Frame(1, kClear)});
    for (int i = 0; i < 4; i++) {
        EXPECT_EQ(Poll(999), V{}) << i;
        EXPECT_EQ(Poll(1), V{Frame(1, kClear)}) << i;
    }
    EXPECT_EQ(Poll(999), V{});
    EXPECT_EQ(Results(v), "");
    EXPECT_EQ(Poll(1), V{});
    EXPECT_EQ(Results(v), "4:4 5:4") << "the waiting one and all behind it";
    ASSERT_EQ(vnet_close_room(v), VNET_OK);
    EXPECT_EQ(Results(v), "5:4") << "at once";
    EXPECT_EQ(Poll(2000), V{});
}

TEST_F(Host, ASuspendedPageDoesNotUseUpTheTries) {
    Start();
    ASSERT_EQ(vnet_clear_bans(v), VNET_OK);
    EXPECT_EQ(Poll().size(), 1u);
    EXPECT_EQ(Poll(60000).size(), 1u);
    EXPECT_EQ(Results(v), "");
}

TEST_F(Host, ARelayThatHasAnsweredIsAskedUntilItAnswers) {
    Start();
    ASSERT_EQ(vnet_clear_bans(v), VNET_OK);
    Poll();
    Take(Ack(1, 0));
    ASSERT_EQ(vnet_close_room(v), VNET_OK);
    Poll();
    for (int i = 0; i < 20; i++) EXPECT_EQ(Poll(1000), V{Frame(2, kClose)}) << i;
    EXPECT_EQ(Results(v), "4:0");
    Take(Ack(2, 0));
    EXPECT_EQ(Results(v), "5:0");
}

TEST_F(Host, WaitKnowsTheNextTry) {
    Start(1, &kWaits);
    ASSERT_EQ(vnet_clear_bans(v), VNET_OK);
    Poll();
    EXPECT_EQ(vnet_wait(v, 4000), 0);
    EXPECT_EQ(tp.waited, 1000);
    uint64_t due = 0;
    vnet_host_state hs{};
    ASSERT_EQ(vnet__host_add(&hs, VNET_HOST_CLEAR, nullptr, 0), 0);
    ASSERT_EQ(vnet__host_next_due(&hs, &due), 1);
    EXPECT_EQ(due, 0u) << "at once";
    uint8_t out[RELAY_HOST_LEN_MAX];
    ASSERT_GT(vnet__host_poll(&hs, 5000, out), 0u);
    ASSERT_EQ(vnet__host_next_due(&hs, &due), 1);
    EXPECT_EQ(due, 6000u);
}

// A connection that stalls for five seconds is not an old relay.
TEST_F(Host, ALateAnswerAfterTheTriesWereGivenUp) {
    for (bool collected : {false, true}) {
        SCOPED_TRACE(collected);
        Start();
        ASSERT_EQ(vnet_clear_bans(v), VNET_OK);
        ASSERT_EQ(vnet_close_room(v), VNET_OK);
        Poll();
        for (int i = 0; i < 5; i++) Poll(1000);
        if (collected) {
            EXPECT_EQ(Results(v), "4:4 5:4");
            EXPECT_EQ(Take(Ack(1, 0)), V{});
            EXPECT_EQ(Results(v), "");
        } else {
            Take(Ack(2, 3));  // nothing was sent under this number
            Take(Ack(1, 0));
            EXPECT_EQ(Results(v), "4:0 5:4") << "the one behind was never sent";
        }
        // The relay knows these after all: asked again, and until it answers.
        ASSERT_EQ(vnet_close_room(v), VNET_OK);
        EXPECT_EQ(Results(v), "");
        EXPECT_EQ(Poll(), V{Frame(2, kClose)});
        for (int i = 0; i < 8; i++) EXPECT_EQ(Poll(1000), V{Frame(2, kClose)}) << i;
        Take(Ack(2, 0));
        EXPECT_EQ(Results(v), "5:0");
    }
}

// Before the room is entered, nothing but an ERROR counts from a transport that
// has failed.
TEST_F(Host, AFailedTransportsRoomIsNotEntered) {
    Dial(2);
    tp.in.push_back(RoomFrame(tp.out.at(0), 2, "WXYZ23"));
    tp.state = RELAY_TP_FAILED;
    vnet_poll(v);
    EXPECT_EQ(Error(), VNET_ECONNREFUSED);
}

TEST_F(Host, OverUdpTheFrameCarriesTheToken) {
    Start(1, &kUdpStyle);
    ASSERT_EQ(vnet_close_room(v), VNET_OK);
    V got = Poll();
    ASSERT_EQ(got.size(), 1u);
    Bytes expect{RELAY_T_HOST};
    for (int i = 0; i < RELAY_TOKEN_LEN; i++) expect.push_back((uint8_t)(0xA0 + i));
    EXPECT_EQ(got[0], Cat(expect, B({0, 1, 5})));
}

TEST_F(Host, TheReasonsAJoinerAndAMemberCanGet) {
    struct {
        int reason, error;
    } join[] = {{RELAY_E_LOCKED, VNET_ELOCKED}, {RELAY_E_BANNED, VNET_EBANNED}},
      member[] = {{RELAY_E_REMOVED, VNET_EREMOVED}, {RELAY_E_CLOSED, VNET_ECLOSED}, {RELAY_E_BANNED, VNET_EBANNED}};
    for (auto c : join) {
        Dial(2);
        Take(ErrorFrame(tp.out.at(0), c.reason));
        EXPECT_EQ(Error(), c.error);
    }
    for (auto c : member) {
        Start(2);
        Take(ErrorFrame(Bytes{}, c.reason));
        EXPECT_EQ(Error(), c.error);
        // The same while the datagram size is still being probed.
        Dial(2, &kProbing);
        Take(RoomFrame(tp.out.at(0), 2, "WXYZ23"));
        ASSERT_EQ(vnet_status(v, nullptr), VNET_STATUS_CONNECTING);
        Take(ErrorFrame(Bytes{}, c.reason));
        EXPECT_EQ(Error(), c.error);
    }
    EXPECT_STRNE(vnet_strerror(VNET_ELOCKED), vnet_strerror(VNET_EREMOVED));
    EXPECT_STRNE(vnet_strerror(VNET_EREMOVED), vnet_strerror(VNET_EBANNED));
    EXPECT_STRNE(vnet_strerror(VNET_EBANNED), vnet_strerror(-999));
}

// The relay says why and closes the connection: both may be in before a poll.
TEST_F(Host, WhatArrivedBeforeTheConnectionDiedIsLookedAt) {
    Start(2);
    tp.in.push_back(ErrorFrame(Bytes{}, RELAY_E_REMOVED));
    tp.state = RELAY_TP_FAILED;
    vnet_poll(v);
    EXPECT_EQ(Error(), VNET_EREMOVED);

    Dial(2);
    tp.in.push_back(ErrorFrame(tp.out.at(0), RELAY_E_BANNED));
    tp.state = RELAY_TP_FAILED;
    vnet_poll(v);
    EXPECT_EQ(Error(), VNET_EBANNED);

    // Results too: collectable after the context has failed.
    Start();
    ASSERT_EQ(vnet_clear_bans(v), VNET_OK);
    Poll();
    tp.in.push_back(Ack(1, 0));
    tp.state = RELAY_TP_FAILED;
    vnet_poll(v);
    EXPECT_EQ(Error(), VNET_ECLOSED);
    EXPECT_EQ(Results(v), "4:0");
}

}  // namespace
