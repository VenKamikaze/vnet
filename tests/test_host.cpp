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
    // Where the context keeps passwords, looked at as it lets go of the
    // transport (it is still whole then); and the buffers frames went out of.
    const uint8_t *joiner_pw = nullptr;
    const vnet_host_state *host_pw = nullptr;
    int destroyed = 0;
    bool left_at_destroy = false;
    std::vector<std::pair<const uint8_t *, size_t>> from;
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
    static_cast<HostTp *>(p)->from.emplace_back(f, n);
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
void TpDestroy(void *p);
size_t TpShort(void *) { return 200; }  // datagrams that may not fit: the size is probed

bool Blank(const uint8_t *p, size_t n) {
    for (size_t i = 0; i < n; i++)
        if (p[i]) return false;
    return true;
}
// Is any password still kept?
bool Kept(const uint8_t *joiner, const vnet_host_state *host) {
    if (!Blank(joiner, 1 + RELAY_PASSWORD_MAX)) return true;
    for (const host_op &op : host->q)
        if (!Blank(op.pw, sizeof op.pw)) return true;
    return false;
}
void TpDestroy(void *p) {
    auto *t = static_cast<HostTp *>(p);
    t->destroyed++;
    if (t->joiner_pw) t->left_at_destroy = Kept(t->joiner_pw, t->host_pw);
}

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
        cfg.password = password;
        cfg.listing = octet == 1 ? listing : nullptr;
        cfg.log = [](void *u, int, const char *line) { *static_cast<std::string *>(u) += std::string(line) + "\n"; };
        cfg.log_user = &logged;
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

    // The frames of one type that have gone out, HOST_ACKs or not.
    size_t Count(uint8_t type) {
        size_t n = 0;
        for (const Bytes &f : tp.out) n += !f.empty() && f[0] == type;
        return n;
    }

    const char *password = nullptr;
    const vnet_listing *listing = nullptr;
    std::string logged;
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
    ASSERT_EQ(vnet__host_add(&hs, VNET_HOST_CLEAR, nullptr, 0, nullptr), 0);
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

Bytes Password(const std::string &pw) {
    Bytes b{3, (uint8_t)pw.size()};
    b.insert(b.end(), pw.begin(), pw.end());
    return b;
}
const Bytes kLock{2, 1}, kUnlock{2, 0};
const char *const k24 = "0123456789abcdefghij\xc3\xa4\xc3\xb6";  // 24 bytes, 22 letters

TEST_F(Host, LockAndPasswordAreTheHosts) {
    Dial();
    EXPECT_EQ(vnet_lock_room(v, 1), VNET_ENOTCONN);
    EXPECT_EQ(vnet_set_password(v, "x"), VNET_ENOTCONN);
    EXPECT_EQ(vnet_lock_room(nullptr, 1), VNET_EINVAL);
    EXPECT_EQ(vnet_set_password(nullptr, "x"), VNET_EINVAL);
    Start(2);
    EXPECT_EQ(vnet_lock_room(v, 1), VNET_ENOTSUP);
    EXPECT_EQ(vnet_set_password(v, "x"), VNET_ENOTSUP);
    vnet_config cfg;
    vnet_config_init(&cfg);
    cfg.backend = VNET_BACKEND_LOOPBACK;
    cfg.ignore_env = 1;
    cfg.password = "a password that a backend without rooms ignores";
    vnet *local = vnet_create(&cfg, nullptr);
    ASSERT_NE(local, nullptr);
    EXPECT_EQ(vnet_lock_room(local, 1), VNET_ENOTSUP);
    EXPECT_EQ(vnet_set_password(local, "x"), VNET_ENOTSUP);
    vnet_destroy(local);
    Start();
    EXPECT_EQ(vnet_set_password(v, (std::string(k24) + "x").c_str()), VNET_EINVAL);
    EXPECT_EQ(Poll(100), V{});
}

TEST_F(Host, LockAndPasswordFrames) {
    Start();
#ifdef VNET_TEST_COUNT_ALLOCS
    g_alloc_calls = 0;
#endif
    ASSERT_EQ(vnet_lock_room(v, 7), VNET_OK);
    ASSERT_EQ(vnet_lock_room(v, 0), VNET_OK);
    ASSERT_EQ(vnet_set_password(v, k24), VNET_OK);
    ASSERT_EQ(vnet_set_password(v, ""), VNET_OK);
    ASSERT_EQ(vnet_set_password(v, nullptr), VNET_OK);
    const V expect{Frame(1, kLock), Frame(2, kUnlock), Frame(3, Password(k24)), Frame(4, Password("")),
                   Frame(5, Password(""))};
    V got;
    for (const Bytes &f : Poll()) got.push_back(f);
    for (int i = 1; i <= 5; i++)
        for (const Bytes &f : Take(Ack((uint16_t)i, i == 2 ? RELAY_HOST_BAD : 0))) got.push_back(f);
    EXPECT_EQ(got, expect);
#ifdef VNET_TEST_COUNT_ALLOCS
    EXPECT_EQ(g_alloc_calls, 0u);
#endif
    EXPECT_EQ(Results(v), "2:0 2:5 3:0 3:0 3:0");

    Start(1, &kUdpStyle);
    ASSERT_EQ(vnet_set_password(v, k24), VNET_OK);
    V udp = Poll();
    ASSERT_EQ(udp.size(), 1u);
    ASSERT_EQ(udp[0].size(), 1 + RELAY_TOKEN_LEN + 2 + 2 + 24u);
    EXPECT_EQ(Bytes(udp[0].end() - 26, udp[0].end()), Password(k24));
    EXPECT_EQ(logged.find("0123456789"), std::string::npos) << logged;
}

TEST_F(Host, ThePasswordOfTheConfigIsChecked) {
    const std::string long25 = std::string(k24) + "x";
    for (const char *room : {(const char *)nullptr, "WXYZ23"}) {
        vnet_config cfg;
        vnet_config_init(&cfg);
        cfg.backend = VNET_BACKEND_RELAY_WS;
        cfg.ignore_env = 1;
        cfg.room = room;
        cfg.password = long25.c_str();
        cfg.log = [](void *u, int, const char *line) { *static_cast<std::string *>(u) += line; };
        cfg.log_user = &logged;
        int err = 0;
        HostTp t;
        EXPECT_EQ(vnet__create_with_relay_transport(&cfg, &kWs, &t, &err), nullptr);
        EXPECT_EQ(err, VNET_EINVAL);
        EXPECT_EQ(logged.find("0123456789"), std::string::npos) << logged;
    }
}

// After the fields of JOIN_ROOM, over UDP after the cookie, in every repeat.
TEST_F(Host, AJoinersHandshakeCarriesThePassword) {
    const Bytes pw = Password(k24);
    const Bytes field(pw.begin() + 1, pw.end());
    for (const char *given : {k24, "", (const char *)nullptr}) {
        password = given;
        const bool has = given && *given;
        Dial(2);
        ASSERT_EQ(tp.out.size(), 1u);
        const Bytes &f = tp.out[0];
        ASSERT_EQ(f.size(), 2 + RELAY_NONCE_LEN + RELAY_CODE_LEN + (has ? 25u : 0u));
        if (has) {
            EXPECT_EQ(Bytes(f.end() - 25, f.end()), field);
        }
    }
    password = k24;
    Dial(2, &kUdpStyle);
    Bytes expect = tp.out.at(0);
    ASSERT_EQ(expect.size(), (size_t)RELAY_MIN_UDP_HANDSHAKE);
    EXPECT_EQ(Bytes(expect.begin() + 32, expect.begin() + 57), field);
    EXPECT_EQ(Bytes(expect.begin() + 57, expect.end()), Bytes(7, 0));
    clk.now += 5000;
    vnet_poll(v);
    ASSERT_GE(tp.out.size(), 2u);
    EXPECT_EQ(tp.out.back(), expect) << "the repeat";

    // A creator sends it to nobody in CREATE_ROOM.
    Dial(1);
    EXPECT_EQ(tp.out.at(0).size(), 2u + RELAY_NONCE_LEN);
}

// The password of a room being made is the first of the host's operations, and
// the room is not announced before the relay has it.
TEST_F(Host, ARoomWithAPasswordIsNotAnnouncedWithoutIt) {
    vnet_listing l{};
    l.listed = 1;
    l.game = "g";
    password = "secret";
    listing = &l;
    Start(1, &kWaits);
    EXPECT_EQ(Count(RELAY_T_LISTING), 0u);
    ASSERT_EQ(vnet_lock_room(v, 1), VNET_OK);
    EXPECT_EQ(Poll(), V{});
    for (int i = 0; i < 2; i++) Poll(1000);
    EXPECT_EQ(Count(RELAY_T_LISTING), 0u);
    vnet_status_info st;
    vnet_status(v, &st);
    EXPECT_EQ(st.listing, VNET_LISTING_PENDING);
    vnet_wait(v, 4000);
    EXPECT_EQ(tp.waited, 1000) << "nothing of the listing is due";
    EXPECT_EQ(Take(Ack(1, 0)), V{Frame(2, kLock)});
    EXPECT_EQ(Count(RELAY_T_LISTING), 1u);
    EXPECT_EQ(Results(v), "3:0");
}

TEST_F(Host, ARelayThatCannotIsNeverToldToList) {
    vnet_listing l{};
    l.listed = 1;
    l.game = "g";
    password = "secret";
    listing = &l;
    for (bool refused : {false, true}) {
        SCOPED_TRACE(refused);
        Start();
        EXPECT_EQ(Sent(), V{});  // (it went out with the room)
        if (refused) {
            Take(Ack(1, RELAY_HOST_BAD));
            EXPECT_EQ(Results(v), "3:5");
        } else {
            for (int i = 0; i < 8; i++) Poll(1000);
            EXPECT_EQ(Results(v), "3:4");
        }
        for (int i = 0; i < 40; i++) Poll(1000);
        EXPECT_EQ(Count(RELAY_T_LISTING), 0u);
        vnet_status_info st;
        vnet_status(v, &st);
        EXPECT_EQ(st.listing, VNET_LISTING_UNSUPPORTED);
        // A lock that is done says nothing about the password.
        ASSERT_EQ(vnet_lock_room(v, 1), VNET_OK);
        Poll();
        if (refused) {
            Take(Ack(2, 0));
            EXPECT_EQ(Count(RELAY_T_LISTING), 0u);
            ASSERT_EQ(vnet_set_password(v, "another"), VNET_OK);
            Poll();
            Take(Ack(3, 0));
        } else {
            // The answer was only late.
            Take(Ack(1, 0));
        }
        EXPECT_GE(Count(RELAY_T_LISTING), 1u);
    }
}

// A password that was set in a running room holds nothing back.
TEST_F(Host, ALaterPasswordHoldsNothingBack) {
    vnet_listing l{};
    l.listed = 1;
    l.game = "g";
    listing = &l;
    Start();
    EXPECT_EQ(Count(RELAY_T_LISTING), 1u);
    ASSERT_EQ(vnet_set_password(v, "x"), VNET_OK);
    Poll();
    Poll(1000);
    EXPECT_EQ(Count(RELAY_T_LISTING), 2u);
}

TEST_F(Host, LockedAndPasswordAreSaidToAJoiner) {
    const struct {
        int reason, error;
    } cases[] = {{RELAY_E_LOCKED, VNET_ELOCKED}, {RELAY_E_PASSWORD, VNET_EPASSWORD}};
    password = "not-to-be-seen";
    for (auto c : cases) {
        Dial(2);
        Take(ErrorFrame(tp.out.at(0), c.reason));
        EXPECT_EQ(Error(), c.error);
        EXPECT_EQ(std::string(vnet_strerror(c.error)).find(password), std::string::npos);
    }
    EXPECT_EQ(logged.find(password), std::string::npos) << logged;
    EXPECT_STRNE(vnet_strerror(VNET_EPASSWORD), vnet_strerror(-999));
    EXPECT_EQ(VNET_EPASSWORD, -21);
}

// In each of the places where the context is done with a password: in the room,
// failed, destroyed, and once a frame that carries one has gone.
TEST_F(Host, TheContextWipesWhatItKept) {
    password = "secret";
    auto watch = [&] { vnet__relay_passwords(v, &tp.joiner_pw, &tp.host_pw); };
    auto kept = [&] { return Kept(tp.joiner_pw, tp.host_pw); };
    // A joiner that gets in.
    Dial(2);
    watch();
    EXPECT_TRUE(kept()) << "for the repeats";
    ASSERT_EQ(tp.from.size(), 1u);
    EXPECT_TRUE(Blank(tp.from[0].first, tp.from[0].second)) << "the handshake's buffer";
    Take(RoomFrame(tp.out.at(0), 2, "WXYZ23"));
    ASSERT_EQ(vnet_status(v, nullptr), VNET_STATUS_READY);
    EXPECT_FALSE(kept()) << "in the room";
    // One that is refused, one whose relay is lost.
    for (bool refused : {true, false}) {
        Dial(2);
        watch();
        if (refused)
            Take(ErrorFrame(tp.out.at(0), RELAY_E_PASSWORD));
        else {
            tp.state = RELAY_TP_FAILED;
            Poll();
        }
        ASSERT_NE(Error(), 0);
        EXPECT_EQ(tp.destroyed, 1);
        EXPECT_FALSE(tp.left_at_destroy) << refused;
        EXPECT_FALSE(kept()) << refused;
    }
    // Creators: the password waits in the queue. Failed before the room, and in it.
    Dial(1);
    watch();
    EXPECT_TRUE(kept());
    Take(ErrorFrame(tp.out.at(0), RELAY_E_LIMIT));
    ASSERT_NE(Error(), 0);
    EXPECT_FALSE(kept()) << "a creator that failed";
    EXPECT_FALSE(tp.left_at_destroy);
    Start();
    watch();
    EXPECT_TRUE(kept()) << "to be repeated";
    ASSERT_GE(tp.from.size(), 2u);
    EXPECT_TRUE(Blank(tp.from.back().first, tp.from.back().second)) << "the host frame's buffer";
    tp.state = RELAY_TP_FAILED;
    Poll();
    EXPECT_FALSE(kept()) << "failed with it unanswered";
    // Destroyed with a password still to hand: a joiner on its way, a host in its room.
    for (bool host : {false, true}) {
        if (host)
            Start();
        else
            Dial(2);
        watch();
        EXPECT_TRUE(kept());
        vnet_destroy(v);
        v = nullptr;
        EXPECT_EQ(tp.destroyed, 1);
        EXPECT_FALSE(tp.left_at_destroy) << host;
        tp.joiner_pw = nullptr;
    }
}

TEST_F(Host, PasswordsAreWiped) {
    const uint8_t zeros[1 + RELAY_PASSWORD_MAX] = {0};
    for (bool answered : {true, false}) {
        vnet_host_state hs{};
        ASSERT_EQ(vnet__host_add(&hs, VNET_HOST_PASSWORD, nullptr, 0, "secret"), 0);
        uint8_t out[RELAY_HOST_LEN_MAX];
        ASSERT_EQ(vnet__host_poll(&hs, 0, out), 11u);
        EXPECT_NE(memcmp(hs.q[0].pw, zeros, sizeof zeros), 0) << "kept to be repeated";
        if (answered)
            vnet__host_ack(&hs, 1, 0);
        else
            for (uint64_t t = 1000; t <= 5000; t += 1000) vnet__host_poll(&hs, t, out);
        EXPECT_EQ(memcmp(hs.q[0].pw, zeros, sizeof zeros), 0) << answered;
    }
}

}  // namespace
