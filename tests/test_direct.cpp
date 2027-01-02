// SPDX-License-Identifier: MIT
// Direct peer paths (src/direct.c) with fake peer connections and a fake
// clock. The first part drives one context by hand, playing the relay, the
// other members and the browser; the second (DirectRoom) lets several real
// contexts find each other through a small in-memory room.
#include "direct_test_util.h"

extern "C" {
#include "whynot.h"
}

#include <algorithm>
#include <random>
#include <cstdio>
#include <numeric>

extern unsigned long g_alloc_calls;

namespace {

const Bytes kCaps{DIRECT_CAP_RTC};
constexpr int kPort = 5000;

// After a poll, what comes next is in the future: a program that sleeps until then
// must not spin. (One poll can make room for an attempt that only the next one
// starts, so that one may be due at once.)
void NothingIsOverdue(vnet *v, uint64_t now) {
    uint64_t due;
    if (!vnet__direct_next_due(vnet__relay_direct(v), now, &due)) return;
    EXPECT_GE(due, now);
    if (due > now) return;
    vnet_poll(v);
    if (vnet__direct_next_due(vnet__relay_direct(v), now, &due)) {
        EXPECT_GT(due, now);
    }
}

class Direct : public VnetTest {
protected:
    void TearDown() override {
        vnet_destroy(v);
        if (use_rtc) {
            EXPECT_TRUE(rtc.destroyed);
        }
        EXPECT_EQ(rtc.open_count(), 0) << "a connection outlived the context";
    }

    void Start(int octet, int direct = VNET_DIRECT_AUTO, const vnet_impair *imp = nullptr) {
        if (v) {  // another context in the same test
            vnet_destroy(v);
            v = nullptr;
            EXPECT_TRUE(rtc.destroyed || !use_rtc);
        }
        tp.out.clear();
        tp.in.clear();
        rtc.destroyed = false;
        self = octet;
        vnet_config c = cfg;
        c.backend = VNET_BACKEND_RELAY_WS;
        c.ignore_env = 1;
        c.clock = TestClockFn;
        c.clock_user = &clk;
        c.direct = direct;
        if (imp) c.impair = *imp;
        int err = 0;
        v = vnet__create_with_relay_transport(&c, &kDirectTpOps, &tp, &err);
        ASSERT_NE(v, nullptr) << vnet_strerror(err);
        if (use_rtc) vnet__direct_set_rtc(vnet__relay_direct(v), &kFakeRtcOps, &rtc);
        ASSERT_EQ(tp.out.size(), 1u);
        tp.in.push_back(RoomFrame(tp.out[0], octet, "WXYZ23", 253));
        for (auto &f : with_room) tp.in.push_back(f);
        tp.out.clear();
        vnet_poll(v);
        ASSERT_EQ(vnet_status(v, nullptr), VNET_STATUS_READY);
        sock = vnet_open(v, kPort);
        first_out = tp.out;
        tp.out.clear();
    }

    void Poll() {
        vnet_poll(v);
        NothingIsOverdue(v, clk.now);
    }
    // Let time pass in steps short enough not to be a suspension, answering
    // the keepalives, optionally with game traffic from `peer` through the relay.
    void Run(uint64_t ms, int traffic_from = 0) {
        uint64_t end = clk.now + ms;
        while (clk.now < end) {
            clk.now += std::min<uint64_t>(50, end - clk.now);
            tp.in.push_back(B({RELAY_T_KEEPALIVE}));
            if (traffic_from) tp.in.push_back(DataToClient(traffic_from, kPort, kPort, {'x'}));
            if (peers_ping && clk.now >= next_ping) {
                next_ping = clk.now + DIRECT_PING_MS;
                Pings();
            }
            Poll();
        }
    }
    // Every peer with an open channel pings, as a vnet that hears us does.
    void Pings(int flags = DIRECT_PING_HEARING) {
        for (auto &p : rtc.pcs)
            if (!p.second.closed && !p.second.sent.empty()) rtc.Event(p.first, DIRECT_EV_MESSAGE, Ping(flags));
    }
    int SendTo(int octet, const std::string &s = "x") {
        return Send(v, sock, s, A(("10.0.0." + std::to_string(octet) + ":5000").c_str()));
    }
    void Rx(const Ctl &c) {
        tp.in.push_back(DataToClient(c.peer, 0, 0, CtlBytes(c)));
        Poll();
    }
    void Rx(int peer, int type, uint32_t session, int seq = 0, const Bytes &body = {}) {
        Rx(Ctl{peer, type, session, seq, 0, 1, body});
    }
    // The peer control messages sent since the last call (type 0: all).
    std::vector<Ctl> Sent(int type = 0) {
        std::vector<Ctl> r;
        for (auto &f : tp.out) {
            Ctl c;
            if (ParseCtl(f, &c) && (!type || c.type == type)) r.push_back(c);
        }
        tp.out.clear();
        return r;
    }
    // Ordinary DATA sent through the relay since the last look.
    int RelayData() {
        int n = 0;
        for (auto &f : tp.out) n += f[0] == RELAY_T_DATA && (f[5] || f[6]);
        return n;
    }
    int Path(int octet) {
        vnet_addr a = A(("10.0.0." + std::to_string(octet) + ":1").c_str());
        return vnet_peer_path(v, &a);
    }
    vnet_stats Stats() {
        vnet_stats s;
        vnet_get_stats(v, &s);
        return s;
    }

    // Take an attempt with `peer` to the point where both have agreed and our
    // description is out. Returns the session.
    uint32_t Agree(int peer) {
        if (Path(peer) != VNET_PATH_PROBING) {
            tp.out.clear();
            SendTo(peer);
            Poll();
        }
        auto h = Sent(DIRECT_T_HELLO);
        EXPECT_EQ(h.size(), 1u);
        if (h.empty()) return 0;
        uint32_t s;
        int before = rtc.created();
        if (self < peer) {
            s = h[0].session;
            Rx(peer, DIRECT_T_HELLO, s, 0, kCaps);
            EXPECT_EQ(rtc.created(), before + 1);
            rtc.Event(rtc.created(), DIRECT_EV_DESCRIPTION, Str2Bytes("our offer"));
            Poll();
            auto o = Sent(DIRECT_T_OFFER);
            EXPECT_EQ(o.size(), 1u);
            Rx(peer, DIRECT_T_ACK, s, o.at(0).seq);
            Rx(peer, DIRECT_T_ANSWER, s, 1, Sdp("their answer"));
        } else {
            EXPECT_EQ(h[0].session, 0u);
            s = next_session++;
            Rx(peer, DIRECT_T_HELLO, s, 0, kCaps);
            EXPECT_EQ(rtc.created(), before) << "a connection before there is an offer";
            Rx(peer, DIRECT_T_OFFER, s, 1, Sdp("their offer"));
            EXPECT_EQ(rtc.created(), before + 1);
            rtc.Event(rtc.created(), DIRECT_EV_DESCRIPTION, Str2Bytes("our answer"));
            Poll();
            auto o = Sent(DIRECT_T_ANSWER);
            EXPECT_EQ(o.size(), 1u);
            Rx(peer, DIRECT_T_ACK, s, o.at(0).seq);
        }
        Sent();
        return s;
    }
    // All the way to DIRECT.
    uint32_t Up(int peer) {
        uint32_t s = Agree(peer);
        int pc = rtc.created();
        rtc.Event(pc, DIRECT_EV_OPEN);
        rtc.Event(pc, DIRECT_EV_MESSAGE, Chan(0, 0, ""));
        Poll();
        EXPECT_EQ(Path(peer), VNET_PATH_DIRECT);
        tp.out.clear();
        return s;
    }

    vnet_config cfg{};
    DirectTp tp;
    FakeRtc rtc;
    bool use_rtc = true;
    bool peers_ping = true;  // in Run()
    uint64_t next_ping = 0;
    TestClockState clk;
    vnet *v = nullptr;
    int self = 0, sock = -1;
    uint32_t next_session = 0x01020304;
    std::vector<Bytes> with_room;  // frames that arrive together with the ROOM
    std::vector<Bytes> first_out;  // what Start()'s poll sent
};

// ------------------------------------------------------------ configuration

TEST_F(Direct, ConfigurationIsChecked) {
    auto make = [&](int backend, int direct, const vnet_ice_server *ice, int n) {
        vnet_config c{};
        c.backend = backend;
        c.relay = "127.0.0.1:9";
        c.ignore_env = 1;
        c.direct = direct;
        c.ice_servers = ice;
        c.ice_server_count = n;
        int err = 0;
        vnet_destroy(vnet_create(&c, &err));
        return err;
    };
    use_rtc = false;
    EXPECT_EQ(make(VNET_BACKEND_UDP, VNET_DIRECT_AUTO, nullptr, 0), VNET_EINVAL);
    EXPECT_EQ(make(VNET_BACKEND_LOOPBACK, VNET_DIRECT_AUTO, nullptr, 0), VNET_EINVAL);
    EXPECT_EQ(make(VNET_BACKEND_UDP, VNET_DIRECT_OFF, nullptr, 0), VNET_OK);
    EXPECT_EQ(make(VNET_BACKEND_RELAY_UDP, VNET_DIRECT_AUTO, nullptr, 0), VNET_OK);
    EXPECT_EQ(make(VNET_BACKEND_RELAY_AUTO, VNET_DIRECT_AUTO, nullptr, 0), VNET_OK);
    EXPECT_EQ(make(VNET_BACKEND_RELAY_UDP, 2, nullptr, 0), VNET_EINVAL);
    std::vector<vnet_ice_server> ok(9, vnet_ice_server{"stun:127.0.0.1:3478", nullptr, nullptr});
    EXPECT_EQ(make(VNET_BACKEND_RELAY_UDP, VNET_DIRECT_AUTO, ok.data(), 8), VNET_OK);
    EXPECT_EQ(make(VNET_BACKEND_RELAY_UDP, VNET_DIRECT_AUTO, ok.data(), 9), VNET_EINVAL);
    EXPECT_EQ(make(VNET_BACKEND_RELAY_UDP, VNET_DIRECT_AUTO, ok.data(), -1), VNET_EINVAL);
    std::string longurl = "stun:" + std::string(300, 'a');
    for (const char *bad : {(const char *)nullptr, "", "http://x", "turn:relay:3478", "stun:a\nstun:b", "stun:a b",
                            longurl.c_str()}) {
        vnet_ice_server s{bad, nullptr, nullptr};
        EXPECT_EQ(make(VNET_BACKEND_RELAY_UDP, VNET_DIRECT_AUTO, &s, 1), VNET_EINVAL) << (bad ? bad : "NULL");
    }
}

TEST_F(Direct, ApiReturnCodes) {
    Start(1);
    vnet_addr a = A("10.0.0.2:1"), six = A("[::1]:1"), far = A("192.0.2.1:1"), me = A("10.0.0.1:1");
    EXPECT_EQ(vnet_peer_path(v, &a), VNET_PATH_RELAY);
    EXPECT_EQ(vnet_peer_path(v, &me), VNET_PATH_RELAY);
    EXPECT_EQ(vnet_peer_path(v, &far), VNET_PATH_RELAY);
    EXPECT_EQ(vnet_peer_path(v, &six), VNET_EINVAL);
    EXPECT_EQ(vnet_peer_path(v, nullptr), VNET_EINVAL);
    EXPECT_EQ(vnet_peer_path(nullptr, &a), VNET_EINVAL);
    EXPECT_EQ(vnet_set_direct(v, 2), VNET_EINVAL);
    EXPECT_EQ(vnet_set_direct(nullptr, 1), VNET_EINVAL);
    EXPECT_EQ(vnet_set_direct(v, VNET_DIRECT_AUTO), VNET_OK);
    vnet *u = UdpHost();
    EXPECT_EQ(vnet_peer_path(u, &a), VNET_ENOTSUP);
    EXPECT_EQ(vnet_set_direct(u, VNET_DIRECT_AUTO), VNET_ENOTSUP);
    vnet_destroy(u);
}

TEST_F(Direct, IceServersAreCopiedAndDefaultToOneStunServer) {
    {
        std::string a = "stun:one.example:1", b = "stuns:two.example:2";
        vnet_ice_server list[2] = {{a.c_str(), nullptr, nullptr}, {b.c_str(), nullptr, nullptr}};
        cfg.ice_servers = list;
        cfg.ice_server_count = 2;
        Start(1);
        a.assign(a.size(), '#');
        b.assign(b.size(), '#');
        list[0].url = list[1].url = nullptr;
    }
    Agree(2);
    EXPECT_EQ(rtc.last().ice, "stun:one.example:1\nstuns:two.example:2");

    cfg.ice_servers = nullptr;
    Start(1);
    Agree(2);
    EXPECT_EQ(rtc.last().ice, VNET_DEFAULT_STUN);

    vnet_ice_server unused{nullptr, nullptr, nullptr};
    cfg.ice_servers = &unused;
    cfg.ice_server_count = 0;
    Start(1);
    Agree(2);
    EXPECT_EQ(rtc.last().ice, "");
}

// ------------------------------------------------------- consent and privacy

TEST_F(Direct, OffIsSilentButAnswersHelloWithNope) {
    Start(2, VNET_DIRECT_OFF);
    for (int i = 0; i < 100; i++) {
        SendTo(1);
        tp.in.push_back(DataToClient(3, kPort, kPort, {'x'}));
        clk.now += 40;
        Poll();
    }
    EXPECT_TRUE(Sent().empty()) << "0.5.0 on the wire";
    Rx(1, DIRECT_T_HELLO, 77, 0, kCaps);
    auto s = Sent();
    ASSERT_EQ(s.size(), 1u);
    EXPECT_EQ(s[0].type, DIRECT_T_NOPE);
    EXPECT_EQ(s[0].session, 77u);
    EXPECT_EQ(s[0].peer, 1);
    Rx(3, DIRECT_T_HELLO, 0, 0, kCaps);
    s = Sent();
    ASSERT_EQ(s.size(), 1u);
    EXPECT_EQ(s[0].type, DIRECT_T_NOPE);
    // Nothing else draws anything but a refusal of the offer.
    clk.now += 1000;  // or the limit on answers would hide one
    Rx(1, DIRECT_T_CANDIDATE, 77, 2, Str2Bytes("candidate:1"));
    Rx(1, DIRECT_T_ANSWER, 77, 1, Str2Bytes("sdp"));
    Rx(1, DIRECT_T_DOWN, 77, 1);
    Rx(1, DIRECT_T_ACK, 77, 1);
    Rx(1, DIRECT_T_NOPE, 77);
    EXPECT_TRUE(Sent().empty());
    EXPECT_EQ(rtc.created(), 0);
    EXPECT_EQ(Stats().unroutable, 0u);
}

TEST_F(Direct, NativeAcceptsAutoRefusesEveryHelloAndNeverStarts) {
    use_rtc = false;  // vnet__direct_rtc_make() as it is in this build
    Start(1);
    for (int i = 0; i < 50; i++) {
        SendTo(2);
        clk.now += 40;
        Poll();
    }
    EXPECT_TRUE(Sent().empty());
    EXPECT_EQ(Path(2), VNET_PATH_RELAY);
    Rx(2, DIRECT_T_HELLO, 0, 0, kCaps);
    auto s = Sent();
    ASSERT_EQ(s.size(), 1u);
    EXPECT_EQ(s[0].type, DIRECT_T_NOPE);
    EXPECT_EQ(vnet_set_direct(v, VNET_DIRECT_OFF), VNET_OK);
    EXPECT_EQ(vnet_set_direct(v, VNET_DIRECT_AUTO), VNET_OK);
}

TEST_F(Direct, NothingHappensWithoutTraffic) {
    Start(1);
    Run(20000);
    EXPECT_TRUE(Sent().empty());
    EXPECT_EQ(Path(2), VNET_PATH_RELAY);
}

TEST_F(Direct, LowerMemberAsksAndOffersOnlyAfterTheAnswer) {
    Start(1);
    EXPECT_EQ(SendTo(3, "hi"), 2);
    EXPECT_EQ(RelayData(), 1);
    Poll();
    EXPECT_EQ(Path(3), VNET_PATH_PROBING);
    EXPECT_EQ(Path(2), VNET_PATH_RELAY) << "only with those we talk to";
    auto s = Sent();
    ASSERT_EQ(s.size(), 1u);
    EXPECT_EQ(s[0].type, DIRECT_T_HELLO);
    EXPECT_EQ(s[0].peer, 3);
    EXPECT_NE(s[0].session, 0u);
    EXPECT_EQ(s[0].body, kCaps);
    // No connection (and so no STUN and no SDP) until the other has agreed,
    // and to this session.
    Run(200);
    Rx(3, DIRECT_T_HELLO, s[0].session + 1, 0, kCaps);
    Rx(2, DIRECT_T_HELLO, s[0].session, 0, kCaps);  // somebody else
    EXPECT_EQ(rtc.created(), 0);
    Rx(3, DIRECT_T_HELLO, s[0].session, 0, kCaps);
    ASSERT_EQ(rtc.created(), 1);
    EXPECT_TRUE(rtc.last().offerer);
    Rx(3, DIRECT_T_HELLO, s[0].session, 0, kCaps);  // a duplicate
    EXPECT_EQ(rtc.created(), 1);
}

TEST_F(Direct, HigherMemberAsksWithSessionZeroAndWaitsForTheOffer) {
    Start(4);
    tp.in.push_back(DataToClient(1, kPort, kPort, {'x'}));  // the room creator is a peer like any other
    Poll();
    auto s = Sent();
    ASSERT_EQ(s.size(), 1u);
    EXPECT_EQ(s[0].type, DIRECT_T_HELLO);
    EXPECT_EQ(s[0].session, 0u);
    // An offer that comes before the other's HELLO is refused.
    Rx(1, DIRECT_T_OFFER, 9, 1, Sdp("sdp"));
    s = Sent();
    ASSERT_EQ(s.size(), 1u);
    EXPECT_EQ(s[0].type, DIRECT_T_NOPE);
    EXPECT_EQ(s[0].session, 9u);
    EXPECT_EQ(rtc.created(), 0);
    Rx(1, DIRECT_T_HELLO, 9, 0, kCaps);
    s = Sent();
    ASSERT_EQ(s.size(), 1u);
    EXPECT_EQ(s[0].type, DIRECT_T_HELLO);
    EXPECT_EQ(s[0].session, 9u);
    EXPECT_EQ(rtc.created(), 0) << "both have agreed, but there is nothing to answer yet";
    clk.now += DIRECT_RESEND_MS;
    Rx(1, DIRECT_T_HELLO, 9, 0, kCaps);  // our answer was lost
    EXPECT_EQ(Sent(DIRECT_T_HELLO).size(), 1u);
    Rx(1, DIRECT_T_OFFER, 9, 1, Sdp("sdp"));
    ASSERT_EQ(rtc.created(), 1);
    EXPECT_FALSE(rtc.last().offerer);
    const Bytes sdp = Sdp("sdp");
    EXPECT_EQ(rtc.last().remote, std::vector<std::string>{std::string(sdp.begin(), sdp.end())});
}

TEST_F(Direct, UnsolicitedMessagesCreateNothing) {
    // A hostile member with everything but our agreement, in every role and state.
    for (int octet : {1, 5}) {
        Start(octet);
        for (uint32_t session : {0u, 1u, 0xffffffffu}) {
            for (int seq : {0, 1, 63, 64, 65535}) {
                Rx(3, DIRECT_T_OFFER, session, seq, Sdp("v=0"));
                Rx(3, DIRECT_T_ANSWER, session, seq, Sdp("v=0"));
                Rx(3, DIRECT_T_CANDIDATE, session, seq, Str2Bytes("candidate:1 1 udp 1 192.0.2.1 9 typ host"));
                Rx(3, DIRECT_T_ACK, session, seq);
                Rx(3, DIRECT_T_DOWN, session, seq);
            }
        }
        EXPECT_EQ(rtc.created(), 0) << octet;
        for (auto &c : Sent()) EXPECT_EQ(c.type, DIRECT_T_NOPE);
        EXPECT_EQ(Path(3), VNET_PATH_RELAY);
        // Not even while we are asking ourselves.
        SendTo(3);
        Poll();
        ASSERT_EQ(Path(3), VNET_PATH_PROBING);
        uint32_t ours = Sent(DIRECT_T_HELLO).at(0).session;
        Rx(3, DIRECT_T_OFFER, ours, 1, Sdp("v=0"));
        Rx(3, DIRECT_T_ANSWER, ours, 1, Sdp("v=0"));
        Rx(3, DIRECT_T_CANDIDATE, ours, 1, Str2Bytes("candidate:1"));
        EXPECT_EQ(rtc.created(), 0) << octet;
    }
}

TEST_F(Direct, AnAnswerBeforeOurOfferIsIgnored) {
    Start(1);
    SendTo(2);
    Poll();
    uint32_t s = Sent(DIRECT_T_HELLO).at(0).session;
    Rx(2, DIRECT_T_HELLO, s, 0, kCaps);
    ASSERT_EQ(rtc.created(), 1);
    Rx(2, DIRECT_T_ANSWER, s, 1, Sdp("early"));
    Rx(2, DIRECT_T_CANDIDATE, s, 2, Str2Bytes("candidate:1"));
    EXPECT_TRUE(rtc.last().remote.empty());
    EXPECT_TRUE(Sent(DIRECT_T_ACK).empty());
}

TEST_F(Direct, NopeEndsTheAttemptAndOnlyAHelloRevivesIt) {
    Start(1);
    SendTo(2);
    Poll();
    uint32_t s = Sent(DIRECT_T_HELLO).at(0).session;
    Rx(2, DIRECT_T_NOPE, s + 1);  // for some other session
    EXPECT_EQ(Path(2), VNET_PATH_PROBING);
    Rx(2, DIRECT_T_NOPE, s);
    EXPECT_EQ(Path(2), VNET_PATH_RELAY);
    EXPECT_EQ(Stats().direct_failed, 0u);
    rtc.Event(0, DIRECT_EV_NETWORK);
    Run(400000, 2);
    EXPECT_TRUE(Sent().empty()) << "refused: not retried";
    Rx(2, DIRECT_T_HELLO, 0, 0, kCaps);
    EXPECT_EQ(Path(2), VNET_PATH_PROBING);
    auto h = Sent(DIRECT_T_HELLO);
    ASSERT_EQ(h.size(), 1u);
    EXPECT_NE(h[0].session, 0u);
    EXPECT_NE(h[0].session, s);
}

TEST_F(Direct, NoPathTypeInCommonIsRefused) {
    Start(2);
    Rx(1, DIRECT_T_HELLO, 5, 0, Bytes{0x02});  // some later path type only
    EXPECT_EQ(Sent(DIRECT_T_NOPE).size(), 1u);
    clk.now += DIRECT_RESEND_MS;
    Rx(1, DIRECT_T_HELLO, 5);  // says nothing at all
    EXPECT_EQ(Sent(DIRECT_T_NOPE).size(), 1u);
    Rx(1, DIRECT_T_HELLO, 5, 0, Bytes{0x03, 9, 9});  // more bits and bytes than we know
    EXPECT_EQ(Sent(DIRECT_T_HELLO).size(), 1u);
}

// ------------------------------------------------------------ message codec

TEST_F(Direct, ALongDescriptionIsSentInFragments) {
    Start(1);
    SendTo(2);
    Poll();
    uint32_t s = Sent(DIRECT_T_HELLO).at(0).session;
    Rx(2, DIRECT_T_HELLO, s, 0, kCaps);
    Bytes sdp(3000);
    for (size_t i = 0; i < sdp.size(); i++) sdp[i] = (uint8_t)(i * 7 % 251 + 1);
    rtc.Event(1, DIRECT_EV_DESCRIPTION, sdp);
    Poll();
    for (auto &f : tp.out) EXPECT_LE(f.size(), (size_t)RELAY_DATA_HDR_WS + VNET_MAX_DATAGRAM);
    auto o = Sent();
    ASSERT_EQ(o.size(), 3u);
    Bytes joined;
    for (int i = 0; i < 3; i++) {
        EXPECT_EQ(o[i].type, DIRECT_T_OFFER);
        EXPECT_EQ(o[i].session, s);
        EXPECT_EQ(o[i].seq, o[0].seq);
        EXPECT_EQ(o[i].frag, i);
        EXPECT_EQ(o[i].nfrags, 3);
        joined = Cat(joined, o[i].body);
    }
    EXPECT_EQ(joined, sdp);
    // The whole message is resent until its one ACK.
    clk.now += 250;
    Poll();
    EXPECT_EQ(Sent(DIRECT_T_OFFER).size(), 3u);
    Rx(2, DIRECT_T_ACK, s, o[0].seq);
    clk.now += 250;
    Poll();
    EXPECT_TRUE(Sent().empty());
}

TEST_F(Direct, FragmentsArriveInAnyOrderTwiceAndWithLies) {
    Start(2);
    Rx(1, DIRECT_T_HELLO, 5, 0, kCaps);
    Sent();
    Bytes sdp(DIRECT_BODY_MAX * 2 + 10);
    for (size_t i = 0; i < sdp.size(); i++) sdp[i] = (uint8_t)('a' + i % 26);
    const Bytes head = Sdp("long");
    std::copy(head.begin(), head.end(), sdp.begin());
    auto frag = [&](int i, int n = 3, int seq = 1, uint32_t session = 5) {
        size_t off = (size_t)std::min(i, 2) * DIRECT_BODY_MAX;
        size_t len = std::min<size_t>(sdp.size() - off, DIRECT_BODY_MAX);
        Rx(Ctl{1, DIRECT_T_OFFER, session, seq, i, n, Bytes(sdp.begin() + off, sdp.begin() + off + len)});
    };
    frag(2);
    frag(2);
    EXPECT_TRUE(Sent(DIRECT_T_ACK).empty()) << "acknowledged only when complete";
    frag(1, 2);         // another number of fragments
    frag(1, 3, 7);      // another message
    frag(3);            // out of range
    frag(200, 255);     // more than allowed
    frag(0, 0);         // none
    frag(0, 9);
    frag(0, 3, 1, 4);   // another session
    EXPECT_EQ(rtc.created(), 0);
    frag(0);
    EXPECT_EQ(rtc.created(), 0);
    Sent();
    frag(1);
    ASSERT_EQ(rtc.created(), 1);
    ASSERT_EQ(rtc.last().remote.size(), 1u);
    EXPECT_EQ(rtc.last().remote[0], std::string(sdp.begin(), sdp.end()));
    auto a = Sent(DIRECT_T_ACK);
    ASSERT_EQ(a.size(), 1u);
    EXPECT_EQ(a[0].seq, 1);
    EXPECT_EQ(a[0].session, 5u);
    // A copy is acknowledged again (the ACK may have been lost), not used again.
    frag(0);
    EXPECT_EQ(Sent(DIRECT_T_ACK).size(), 1u);
    EXPECT_EQ(rtc.last().remote.size(), 1u);
    EXPECT_EQ(rtc.created(), 1);
}

TEST_F(Direct, ADescriptionOfEightFragmentsIsTheLargest) {
    Start(1);
    SendTo(2);
    SendTo(3);
    Poll();
    auto h = Sent(DIRECT_T_HELLO);
    ASSERT_EQ(h.size(), 2u);
    Rx(2, DIRECT_T_HELLO, h[0].session, 0, kCaps);
    Rx(3, DIRECT_T_HELLO, h[1].session, 0, kCaps);
    rtc.Event(1, DIRECT_EV_DESCRIPTION, Bytes(DIRECT_SDP_MAX, 'a'));
    rtc.Event(2, DIRECT_EV_DESCRIPTION, Bytes(DIRECT_SDP_MAX + 1, 'a'));
    Poll();
    EXPECT_EQ(Sent(DIRECT_T_OFFER).size(), 8u);
    EXPECT_EQ(Path(2), VNET_PATH_PROBING);
    EXPECT_EQ(Path(3), VNET_PATH_RELAY);
    EXPECT_EQ(Stats().direct_failed, 1u);
}

TEST_F(Direct, CandidatesWaitForTheDescriptionAndAreTakenOnce) {
    Start(2);
    Rx(1, DIRECT_T_HELLO, 5, 0, kCaps);
    Sent();
    Rx(1, DIRECT_T_CANDIDATE, 5, 2, Str2Bytes("candidate:A"));
    EXPECT_TRUE(Sent().empty()) << "not acknowledged, so it will come again";
    Rx(1, DIRECT_T_OFFER, 5, 1, Sdp("sdp"));
    Sent();
    Rx(1, DIRECT_T_CANDIDATE, 5, 2, Str2Bytes("candidate:A"));
    Rx(1, DIRECT_T_CANDIDATE, 5, 2, Str2Bytes("candidate:A"));
    Rx(1, DIRECT_T_CANDIDATE, 5, 3, Bytes{'c', 0, 10, 0xff});  // not text: swallowed
    Rx(1, DIRECT_T_CANDIDATE, 5, 4);                           // the end
    EXPECT_EQ(Sent(DIRECT_T_ACK).size(), 4u);
    Rx(1, DIRECT_T_CANDIDATE, 5, 64, Str2Bytes("candidate:B"));  // beyond the limit of an attempt
    Rx(1, DIRECT_T_CANDIDATE, 5, 0, Str2Bytes("candidate:B"));
    Rx(1, DIRECT_T_CANDIDATE, 4, 5, Str2Bytes("candidate:B"));  // a stale session
    EXPECT_TRUE(Sent().empty());
    EXPECT_EQ(rtc.last().candidates, (std::vector<std::string>{"candidate:A", ""}));
}

TEST_F(Direct, OurCandidatesAreSentAsTheyAppear) {
    Start(1);
    uint32_t s = Agree(2);
    rtc.Event(1, DIRECT_EV_CANDIDATE, Str2Bytes("candidate:A"));
    rtc.Event(1, DIRECT_EV_CANDIDATE, Bytes(DIRECT_CANDIDATE_MAX + 1, 'x'));  // absurd: left out
    rtc.Event(1, DIRECT_EV_CANDIDATE);
    Poll();
    auto c = Sent();
    ASSERT_EQ(c.size(), 2u);
    EXPECT_EQ(c[0].type, DIRECT_T_CANDIDATE);
    EXPECT_EQ(c[0].body, Str2Bytes("candidate:A"));
    EXPECT_TRUE(c[1].body.empty());
    EXPECT_NE(c[0].seq, c[1].seq);
    // Each has an acknowledgement of its own.
    Rx(2, DIRECT_T_ACK, s, c[0].seq);
    Rx(2, DIRECT_T_ACK, s + 1, c[1].seq);  // stale
    clk.now += 250;
    Poll();
    auto again = Sent();
    ASSERT_EQ(again.size(), 1u);
    EXPECT_EQ(again[0].seq, c[1].seq);
    // A browser with very many network interfaces.
    for (int i = 0; i < 100; i++) rtc.Event(1, DIRECT_EV_CANDIDATE, Str2Bytes("candidate:" + std::to_string(i)));
    Poll();
    for (auto &x : Sent()) EXPECT_LE(x.seq, DIRECT_MAX_SEQ);
}

TEST_F(Direct, UnknownVersionsTypesAndJunk) {
    Start(2);
    Bytes m = CtlBytes(Ctl{1, DIRECT_T_HELLO, 5, 0, 0, 1, kCaps});
    m[2] = 2;
    tp.in.push_back(DataToClient(1, 0, 0, m));
    Rx(1, 99, 5, 1, Str2Bytes("?"));
    EXPECT_TRUE(Sent().empty());
    EXPECT_EQ(Stats().unroutable, 0u);
    // Port 0 without our header is what it always was: a port nobody has.
    tp.in.push_back(DataToClient(1, 0, 0, Str2Bytes("hello")));
    tp.in.push_back(DataToClient(1, 0, 0, Bytes(m.begin(), m.begin() + 11)));
    m[2] = 1;
    tp.in.push_back(DataToClient(1, 0, 7, m));  // not from port 0
    Poll();
    EXPECT_EQ(Stats().unroutable, 3u);
    // The reserved addresses are never a player.
    for (int o : {0, 254, 255}) Rx(o, DIRECT_T_HELLO, 0, 0, kCaps);
    EXPECT_TRUE(Sent().empty());
}

TEST_F(Direct, PortZeroFromOurselvesIsNeitherControlNorUnroutable) {
    Start(2);
    tp.in.push_back(DataToClient(2, 0, 0, Bytes(VNET_MAX_DATAGRAM, 'p')));  // a late size probe
    tp.in.push_back(DataToClient(2, 0, 0, {}));                             // the room-idle frame
    Rx(2, DIRECT_T_HELLO, 5, 0, kCaps);                                     // whatever it says
    EXPECT_TRUE(tp.out.empty());
    EXPECT_EQ(Stats().unroutable, 0u);
    EXPECT_EQ(Path(2), VNET_PATH_RELAY);
    SendTo(2);
    Poll();
    EXPECT_TRUE(Sent().empty()) << "no path to ourselves";
}

// ----------------------------------------------- retransmission, giving up

TEST_F(Direct, HelloIsSentEightTimesThenTheAttemptFails) {
    Start(1);
    SendTo(2);
    Poll();
    int n = (int)Sent(DIRECT_T_HELLO).size();
    for (int i = 1; i < 8; i++) {
        clk.now += 249;
        Poll();
        EXPECT_TRUE(Sent().empty());
        clk.now += 1;
        Poll();
        n += (int)Sent(DIRECT_T_HELLO).size();
    }
    EXPECT_EQ(n, 8);
    EXPECT_EQ(Path(2), VNET_PATH_PROBING);
    clk.now += 250;
    Poll();
    EXPECT_TRUE(Sent().empty());
    EXPECT_EQ(Path(2), VNET_PATH_RELAY);
    EXPECT_EQ(Stats().direct_failed, 1u);
    EXPECT_EQ(rtc.created(), 0);
}

TEST_F(Direct, AnUnansweredOfferAlsoFailsAfterEightSends) {
    Start(1);
    SendTo(2);
    Poll();
    uint32_t s = Sent(DIRECT_T_HELLO).at(0).session;
    Rx(2, DIRECT_T_HELLO, s, 0, kCaps);
    rtc.Event(1, DIRECT_EV_DESCRIPTION, Str2Bytes("sdp"));
    Poll();
    int n = 0;
    for (int i = 0; i < 40; i++) {
        n += (int)Sent(DIRECT_T_OFFER).size();
        clk.now += 50;
        Poll();
    }
    EXPECT_EQ(n, 8);
    EXPECT_EQ(Path(2), VNET_PATH_RELAY);
    EXPECT_EQ(rtc.open_count(), 0);
}

TEST_F(Direct, AnAttemptThatGetsNowhereTimesOut) {
    Start(1);
    Agree(2);
    Run(DIRECT_ATTEMPT_MS - 200);
    EXPECT_EQ(Path(2), VNET_PATH_PROBING);
    Run(200);
    EXPECT_EQ(Path(2), VNET_PATH_RELAY);
    EXPECT_EQ(rtc.open_count(), 0);
    EXPECT_EQ(Stats().direct_failed, 1u);
}

TEST_F(Direct, ASuspendedPageDoesNotLoseItsAttempt) {
    Start(1);
    Agree(2);
    clk.now += 60000;
    Poll();
    EXPECT_EQ(Path(2), VNET_PATH_PROBING);
    Run(DIRECT_ATTEMPT_MS);
    EXPECT_EQ(Path(2), VNET_PATH_RELAY);
}

TEST_F(Direct, WaitDoesNotSleepPastATimer) {
    Start(1);
    // (The room's list, which direct paths ask for: answered, the next query is
    // 30 s off and no timer of this test.)
    tp.in.push_back(Bytes{RELAY_T_MEMBERS, 0, 1, 0, 2, 1, 0, 0, 1, 2, 0, 0, 2});
    Poll();
    SendTo(2);
    EXPECT_EQ(vnet_wait(v, 1000), 0);
    EXPECT_EQ(tp.waited, 0) << "the attempt starts at the next poll";
    Poll();
    vnet_wait(v, 1000);
    EXPECT_EQ(tp.waited, 250);
    clk.now += 100;
    vnet_wait(v, 1000);
    EXPECT_EQ(tp.waited, 150);
    // While nothing is left to resend, only the keepalive counts.
    uint32_t s = Sent(DIRECT_T_HELLO).at(0).session;
    Rx(2, DIRECT_T_NOPE, s);
    vnet_wait(v, 1000);
    EXPECT_EQ(tp.waited, 1000);
}

TEST_F(Direct, WaitKnowsTheRetryTheResendsAndTheIdleFrame) {
    Start(1);
    uint64_t entered = clk.now;
    Up(2);
    SendTo(2);
    Run(DIRECT_IDLE_FRAME_MS - 150 - (clk.now - entered));
    SendTo(2);  // no ping for 200 ms
    vnet_wait(v, 4000);
    EXPECT_EQ(tp.waited, 150) << "the frame that keeps the room open";
    Run(1000);
    SendTo(2);
    rtc.Event(1, DIRECT_EV_DOWN);
    Poll();
    Rx(2, DIRECT_T_ACK, Sent(DIRECT_T_DOWN).at(0).session, 2);
    vnet_wait(v, 4000);
    EXPECT_EQ(tp.waited, 2000) << "the first retry after a drop";
    Run(2000);
    ASSERT_EQ(Path(2), VNET_PATH_PROBING);
    Agree(2);
    rtc.Event(2, DIRECT_EV_CANDIDATE, Str2Bytes("candidate:A"));
    Poll();
    vnet_wait(v, 4000);
    EXPECT_EQ(tp.waited, 250);
}

// ----------------------------------------------------- promotion and routing

TEST_F(Direct, PromotedOnlyWhenBothDirectionsAreProven) {
    Start(1);
    Agree(2);
    rtc.Event(1, DIRECT_EV_OPEN);
    Poll();
    EXPECT_EQ(rtc.last().sent, std::vector<Bytes>{Chan(0, 0, "")}) << "our half of the proof, at once";
    EXPECT_EQ(Path(2), VNET_PATH_PROBING);
    tp.out.clear();
    EXPECT_EQ(SendTo(2, "relay"), 5);
    EXPECT_EQ(RelayData(), 1);
    // Unreliable, so it is repeated until the other half is here.
    clk.now += 250;
    Poll();
    EXPECT_EQ(rtc.last().sent.size(), 2u);
    rtc.Event(1, DIRECT_EV_MESSAGE, Chan(0, 0, ""));
    Poll();
    EXPECT_EQ(Path(2), VNET_PATH_DIRECT);
    EXPECT_EQ(Stats().direct_up, 1u);
    // And at once a ping, in case the other side is still waiting for ours.
    ASSERT_EQ(rtc.last().sent.size(), 3u);
    EXPECT_EQ(rtc.last().sent[2], Ping(DIRECT_PING_HEARING));
}

TEST_F(Direct, ADatagramIsProofTooAndIsDelivered) {
    Start(1);
    Agree(2);
    rtc.Event(1, DIRECT_EV_OPEN);
    rtc.Event(1, DIRECT_EV_MESSAGE, Chan(kPort, 7, "first"));
    Poll();
    EXPECT_EQ(Path(2), VNET_PATH_DIRECT);
    std::string got;
    vnet_addr from{};
    ASSERT_EQ(Recv(v, sock, &got, &from), 5);
    EXPECT_EQ(got, "first");
    EXPECT_EQ(Str(from), "10.0.0.2:7");
}

TEST_F(Direct, RoutingFollowsThePathOfEachPeer) {
    Start(2);
    Up(1);
    rtc.last().sent.clear();
    std::string big(VNET_MAX_DATAGRAM, 'b');
    EXPECT_EQ(SendTo(1, big), VNET_MAX_DATAGRAM);
    EXPECT_EQ(SendTo(1, ""), 0);
    EXPECT_TRUE(tp.out.empty());
    ASSERT_EQ(rtc.last().sent.size(), 2u);
    EXPECT_EQ(rtc.last().sent[0], Chan(kPort, kPort, big));
    EXPECT_EQ(rtc.last().sent[1], Chan(kPort, kPort, ""));
    SendTo(3);
    SendTo(2);
    EXPECT_EQ(RelayData(), 2) << "another peer and ourselves: the relay";
    EXPECT_EQ(rtc.last().sent.size(), 2u);
    vnet_stats st = Stats();
    EXPECT_EQ(st.direct_tx_datagrams, 2u);
    EXPECT_EQ(st.wire_datagrams, 5u);  // one from Up()
    EXPECT_EQ(st.tx_datagrams, 5u);

    // Inwards: the same queues, the same rules.
    int pc = rtc.created();
    rtc.Event(pc, DIRECT_EV_MESSAGE, Chan(kPort, 9, big));
    rtc.Event(pc, DIRECT_EV_MESSAGE, Chan(kPort, 9, big + "!"));
    rtc.Event(pc, DIRECT_EV_MESSAGE, Chan(4444, 9, "nobody"));
    rtc.Event(pc, DIRECT_EV_MESSAGE, Bytes{0, 1, 2});
    rtc.Event(pc, DIRECT_EV_MESSAGE, {});
    Poll();
    std::string got;
    EXPECT_EQ(Recv(v, sock, &got), VNET_MAX_DATAGRAM);
    EXPECT_EQ(got, big);
    EXPECT_EQ(Recv(v, sock, &got), VNET_EAGAIN);
    st = Stats();
    EXPECT_EQ(st.rx_oversize, 1u);
    EXPECT_EQ(st.unroutable, 1u);
    EXPECT_EQ(Path(1), VNET_PATH_DIRECT);
}

TEST_F(Direct, BackpressureOnTheChannelIsADropNotADetour) {
    Start(1);
    Up(2);
    rtc.send_rc = VNET_EAGAIN;
    EXPECT_EQ(SendTo(2), VNET_EAGAIN);
    EXPECT_EQ(Stats().tx_dropped, 1u);
    EXPECT_EQ(RelayData(), 0);
    EXPECT_EQ(Path(2), VNET_PATH_DIRECT);
}

TEST_F(Direct, ImpairmentAppliesToDirectSends) {
    Start(1);
    Up(2);
    rtc.last().sent.clear();
    vnet_impair imp{};
    imp.loss_pct = 100;
    ASSERT_EQ(vnet_set_impair(v, &imp), 0);
    EXPECT_EQ(SendTo(2), 1);
    EXPECT_TRUE(rtc.last().sent.empty());
    imp.loss_pct = 0;
    imp.latency_ms = 100;
    ASSERT_EQ(vnet_set_impair(v, &imp), 0);
    EXPECT_EQ(SendTo(2, "late"), 4);
    clk.now += 99;
    Poll();
    EXPECT_TRUE(rtc.last().sent.empty());
    clk.now += 1;
    Poll();
    EXPECT_EQ(rtc.last().sent, std::vector<Bytes>{Chan(kPort, kPort, "late")});
}

// ------------------------------------------------------------- switching down

TEST_F(Direct, ALostConnectionSwitchesBackAndTellsThePeer) {
    Start(1);
    uint32_t s = Up(2);
    rtc.Event(1, DIRECT_EV_DOWN);
    Poll();
    EXPECT_EQ(Path(2), VNET_PATH_RELAY);
    EXPECT_TRUE(rtc.last().closed);
    auto d = Sent();
    ASSERT_EQ(d.size(), 1u);
    EXPECT_EQ(d[0].type, DIRECT_T_DOWN);
    EXPECT_EQ(d[0].session, s);
    EXPECT_EQ(Stats().direct_down, 1u);
    EXPECT_EQ(SendTo(2), 1);
    EXPECT_EQ(RelayData(), 1);
    tp.out.clear();
    // Resent until acknowledged, at most eight times.
    clk.now += 250;
    Poll();
    EXPECT_EQ(Sent(DIRECT_T_DOWN).size(), 1u);
    Rx(2, DIRECT_T_ACK, s, d[0].seq + 1);
    clk.now += 250;
    Poll();
    EXPECT_EQ(Sent(DIRECT_T_DOWN).size(), 1u);
    Rx(2, DIRECT_T_ACK, s, d[0].seq);
    Run(1000);
    EXPECT_TRUE(Sent(DIRECT_T_DOWN).empty());
}

TEST_F(Direct, AnUnacknowledgedDownIsGivenUp) {
    Start(1);
    Up(2);
    rtc.Event(1, DIRECT_EV_DOWN);
    Poll();
    Run(10000);
    EXPECT_EQ(Sent(DIRECT_T_DOWN).size(), 8u);
}

TEST_F(Direct, DownFromThePeerSwitchesBack) {
    Start(1);
    uint32_t s = Up(2);
    Rx(2, DIRECT_T_DOWN, s + 1, 9);
    EXPECT_EQ(Path(2), VNET_PATH_DIRECT) << "stale";
    EXPECT_TRUE(Sent().empty());
    Rx(2, DIRECT_T_DOWN, s, 9);
    EXPECT_EQ(Path(2), VNET_PATH_RELAY);
    EXPECT_TRUE(rtc.last().closed);
    auto a = Sent();
    ASSERT_EQ(a.size(), 1u) << "acknowledged, and not answered with a DOWN";
    EXPECT_EQ(a[0].type, DIRECT_T_ACK);
    EXPECT_EQ(a[0].seq, 9);
    Rx(2, DIRECT_T_DOWN, s, 9);  // the ACK was lost
    EXPECT_EQ(Sent(DIRECT_T_ACK).size(), 1u);
    EXPECT_EQ(Stats().direct_down, 1u);
}

TEST_F(Direct, ASendOnAClosedChannelTakesTheRelayInstead) {
    Start(1);
    Up(2);
    rtc.send_rc = VNET_ENOTCONN;
    EXPECT_EQ(SendTo(2), 1);
    EXPECT_EQ(RelayData(), 1);
    EXPECT_EQ(Path(2), VNET_PATH_RELAY);
    EXPECT_EQ(Sent(DIRECT_T_DOWN).size(), 1u);
}

TEST_F(Direct, APeerHeardThroughTheRelayForASecondHasSwitchedBack) {
    Start(1);
    Up(2);
    // The tail of what it sent before it switched is no reason.
    Run(DIRECT_TAIL_MS - 50, 2);
    EXPECT_EQ(Path(2), VNET_PATH_DIRECT);
    Rx(2, DIRECT_T_NOPE, 1);  // (stale; only to show that signalling does not count either)
    Run(5000);
    // Nor is a burst.
    for (int i = 0; i < 100; i++) tp.in.push_back(DataToClient(2, kPort, kPort, {'x'}));
    Run(900, 2);
    EXPECT_EQ(Path(2), VNET_PATH_DIRECT);
    Sent();
    Run(400, 2);
    EXPECT_EQ(Path(2), VNET_PATH_RELAY) << "it says that it hears us, so this is somebody else";
    EXPECT_EQ(Sent(DIRECT_T_DOWN).size(), 1u);
    // The same, but nothing or a "no" on the channel: a peer that has fallen back.
    // We do too, and the path stays.
    for (int flags : {-1, 0}) {
        Start(1);
        Up(2);
        Run(5000);
        peers_ping = false;
        for (int i = 0; i < 100; i++) {
            if (flags >= 0) Pings(flags);
            Run(100, 2);
        }
        peers_ping = true;
        EXPECT_EQ(Path(2), VNET_PATH_PROBING);
        EXPECT_FALSE(rtc.last().closed);
        tp.out.clear();
        EXPECT_EQ(SendTo(2), 1);
        EXPECT_EQ(RelayData(), 1);
    }
}

TEST_F(Direct, AFormerMemberCannotKeepItsAddressByTalkingOnTheChannel) {
    // It has left the room but not closed the connection; the address has a new
    // owner, who has direct paths off and so never says HELLO.
    Start(1);
    Up(2);
    Run(3000);
    for (int i = 0; i < 12; i++) {
        rtc.Event(1, DIRECT_EV_MESSAGE, Chan(kPort, kPort, "still me"));
        Run(100, 2);
    }
    EXPECT_EQ(Path(2), VNET_PATH_RELAY);
    EXPECT_TRUE(rtc.last().closed);
}

TEST_F(Direct, ANewMemberAtAReusedAddressDoesNotInheritTheConnection) {
    Start(3);
    Up(1);
    Run(11000);
    // The lower member speaks of a new session: whoever it is, the old one is over.
    Rx(1, DIRECT_T_HELLO, 0xabcdef, 0, kCaps);
    EXPECT_TRUE(rtc.last().closed);
    EXPECT_EQ(Path(1), VNET_PATH_PROBING);
    auto h = Sent(DIRECT_T_HELLO);
    ASSERT_EQ(h.size(), 1u);
    EXPECT_EQ(h[0].session, 0xabcdefu);
    EXPECT_EQ(rtc.created(), 1);
    Rx(1, DIRECT_T_OFFER, 0xabcdef, 1, Sdp("new"));
    EXPECT_EQ(rtc.created(), 2);
}

TEST_F(Direct, ANewSessionClosesTheOldConnectionEvenWhenItIsTooEarlyToStart) {
    Start(3);
    Rx(1, DIRECT_T_HELLO, 7, 0, kCaps);
    Rx(1, DIRECT_T_OFFER, 7, 1, Sdp("sdp"));
    rtc.Event(1, DIRECT_EV_DESCRIPTION, Str2Bytes("sdp"));
    rtc.Event(1, DIRECT_EV_OPEN);
    rtc.Event(1, DIRECT_EV_MESSAGE, Chan(0, 0, ""));
    Poll();
    ASSERT_EQ(Path(1), VNET_PATH_DIRECT);
    Rx(1, DIRECT_T_HELLO, 8, 0, kCaps);
    EXPECT_EQ(Path(1), VNET_PATH_RELAY);
    EXPECT_TRUE(rtc.last().closed);
}

TEST_F(Direct, ANewHigherMemberAtAReusedAddress) {
    Start(1);
    uint32_t s = Up(2);
    // A late copy of the HELLO(0) that started this session changes nothing.
    Rx(2, DIRECT_T_HELLO, 0, 0, kCaps);
    EXPECT_EQ(Path(2), VNET_PATH_DIRECT);
    Run(11000);
    Rx(2, DIRECT_T_HELLO, 0, 0, kCaps);
    EXPECT_TRUE(rtc.last().closed);
    EXPECT_EQ(Path(2), VNET_PATH_PROBING);
    auto h = Sent(DIRECT_T_HELLO);
    ASSERT_EQ(h.size(), 1u);
    EXPECT_NE(h[0].session, s);
}

TEST_F(Direct, AnEndedSessionIsNotRevivedByALateHello) {
    Start(3);
    uint32_t s = Up(1);
    rtc.Event(1, DIRECT_EV_DOWN);
    Poll();
    Run(11000);
    Sent();
    Rx(1, DIRECT_T_HELLO, s, 0, kCaps);
    EXPECT_EQ(Path(1), VNET_PATH_RELAY);
    EXPECT_TRUE(Sent().empty());
}

// ------------------------------------------------------------------- retries

// Times (from now) at which attempts with peer 2 start within `ms`, while
// game traffic goes on and nobody answers.
class DirectRetry : public Direct {
protected:
    std::vector<int> Starts(uint64_t ms) {
        std::vector<int> t;
        uint64_t t0 = clk.now;
        std::set<uint32_t> sessions;
        for (auto &h : Sent(DIRECT_T_HELLO)) sessions.insert(h.session);
        while (clk.now < t0 + ms) {
            Run(50, 2);
            for (auto &h : Sent(DIRECT_T_HELLO))
                if (sessions.insert(h.session).second) t.push_back((int)(clk.now - t0));
        }
        return t;
    }
};

TEST_F(DirectRetry, FailedAttemptsBackOffAndStopAfterFive) {
    Start(1);
    // Each attempt takes 2 s to fail, then waits 30, 60, 120, 240 s.
    auto t = Starts(3600 * 1000);
    ASSERT_EQ(t.size(), 5u);
    int at = t[0];
    for (int wait : {30, 60, 120, 240}) {
        int i = wait == 30 ? 1 : wait == 60 ? 2 : wait == 120 ? 3 : 4;
        at += 2000 + wait * 1000;
        EXPECT_NEAR(t[i], at, 50 * (i + 1)) << i;
    }
    EXPECT_EQ(Stats().direct_failed, 5u);
    // A HELLO starts one whatever happened before.
    Rx(2, DIRECT_T_HELLO, 0, 0, kCaps);
    EXPECT_EQ(Path(2), VNET_PATH_PROBING);
    Run(3000);
    Sent();
    EXPECT_TRUE(Starts(600000).empty());
    // A change of network starts afresh.
    rtc.Event(0, DIRECT_EV_NETWORK);
    t = Starts(40000);
    ASSERT_EQ(t.size(), 2u);
    EXPECT_LE(t[0], 100);
    EXPECT_NEAR(t[1], 32000, 150);
}

TEST_F(DirectRetry, NoRetryWithoutTraffic) {
    Start(1);
    SendTo(2);
    Run(2100);
    ASSERT_EQ(Stats().direct_failed, 1u);
    Sent();
    Run(120000);
    EXPECT_TRUE(Sent().empty());
    // Signalling is not traffic.
    Rx(2, DIRECT_T_CANDIDATE, 1, 1, Str2Bytes("x"));
    Rx(2, DIRECT_T_ACK, 1, 1);
    Run(1000);
    auto said = Sent();
    ASSERT_EQ(said.size(), 1u) << "the candidate of a session we do not have";
    EXPECT_EQ(said[0].type, DIRECT_T_NOPE);
    SendTo(2);
    Poll();
    EXPECT_EQ(Path(2), VNET_PATH_PROBING) << "the backoff is long over";
}

TEST_F(DirectRetry, AStablePathThatDropsIsRetriedAfterTwoSeconds) {
    Start(1);
    // Two failures first: a path that lasts forgets them.
    Starts(2100 + 30000 + 2100);
    ASSERT_EQ(Stats().direct_failed, 2u);
    Run(60000, 2);
    ASSERT_EQ(Path(2), VNET_PATH_PROBING);
    uint32_t s = Sent(DIRECT_T_HELLO).at(0).session;
    Rx(2, DIRECT_T_HELLO, s, 0, kCaps);
    rtc.Event(1, DIRECT_EV_OPEN);
    rtc.Event(1, DIRECT_EV_MESSAGE, Chan(0, 0, ""));
    Poll();
    ASSERT_EQ(Path(2), VNET_PATH_DIRECT);
    Run(30000);
    rtc.Event(1, DIRECT_EV_DOWN);
    auto t = Starts(40000);
    ASSERT_EQ(t.size(), 2u);
    EXPECT_NEAR(t[0], 2050, 50);
    EXPECT_NEAR(t[1], 2050 + 2000 + 30000, 150);
}

TEST_F(DirectRetry, AFlappingPathGoesOnWithTheBackoff) {
    Start(1);
    std::vector<uint64_t> starts;
    for (int i = 0; i < 5; i++) {
        uint64_t t0 = clk.now;
        while (Path(2) != VNET_PATH_PROBING && clk.now < t0 + 1000000) Run(50, 2);
        ASSERT_EQ(Path(2), VNET_PATH_PROBING) << i;
        starts.push_back(clk.now);
        Up(2);
        Run(5000);
        rtc.Event(rtc.created(), DIRECT_EV_DOWN);
        Poll();
    }
    for (int i = 1; i < 5; i++) EXPECT_NEAR(starts[i] - starts[i - 1], 5000 + (30000 << (i - 1)), 200) << i;
    Run(1000000, 2);
    EXPECT_EQ(Path(2), VNET_PATH_RELAY) << "five in a row: enough";
    EXPECT_EQ(rtc.created(), 5);
}

TEST_F(DirectRetry, HellosStartAtMostOneAttemptInTenSeconds) {
    Start(3);
    // A hostile lower member: a new session every 100 ms, each with an offer.
    for (uint32_t s = 1; s <= 100; s++) {
        Rx(1, DIRECT_T_HELLO, s, 0, kCaps);
        Rx(1, DIRECT_T_OFFER, s, 1, Sdp("sdp"));
        EXPECT_LE(rtc.open_count(), 1);
        clk.now += 100;
    }
    EXPECT_EQ(rtc.created(), 1);
    // And a hostile higher one.
    Start(1);
    int before = rtc.created();
    for (int i = 0; i < 100; i++) {
        Rx(2, DIRECT_T_HELLO, 0, 0, kCaps);
        for (auto &h : Sent(DIRECT_T_HELLO)) Rx(2, DIRECT_T_HELLO, h.session, 0, kCaps);
        Sent();
        rtc.Event(rtc.created(), DIRECT_EV_DOWN);
        clk.now += 100;
        Poll();
    }
    EXPECT_EQ(rtc.created(), before + 1);
}

// -------------------------------------------------------------------- limits

TEST_F(Direct, SixteenAttemptsAtATime) {
    Start(100);
    for (int o = 1; o <= 40; o++) SendTo(o);
    Poll();
    int probing = 0;
    for (int o = 1; o <= 40; o++) probing += Path(o) == VNET_PATH_PROBING;
    EXPECT_EQ(probing, DIRECT_MAX_PROBING);
    Sent();
    vnet_wait(v, 4000);
    EXPECT_EQ(tp.waited, 250) << "those that wait for a place must not make it spin";
    // Somebody asks while there is no room: no, but we will ask when there is.
    Rx(200, DIRECT_T_HELLO, 0, 0, kCaps);
    auto s = Sent();
    ASSERT_EQ(s.size(), 1u);
    EXPECT_EQ(s[0].type, DIRECT_T_NOPE);
    EXPECT_EQ(Path(200), VNET_PATH_RELAY);
    for (int o = 1; o <= 40; o++) Rx(o, DIRECT_T_NOPE, 0);  // the others refuse, one after the other
    EXPECT_EQ(Path(200), VNET_PATH_PROBING);
    int asked = 0;
    for (auto &h : Sent(DIRECT_T_HELLO)) asked += h.peer == 200;
    EXPECT_EQ(asked, 1);
}

TEST_F(Direct, NoConnectionToBeHadIsANope) {
    Start(3);
    rtc.refuse = 1;
    Rx(1, DIRECT_T_HELLO, 5, 0, kCaps);
    Rx(1, DIRECT_T_OFFER, 5, 1, Sdp("sdp"));
    EXPECT_EQ(Sent(DIRECT_T_NOPE).size(), 1u);
    EXPECT_EQ(Path(1), VNET_PATH_RELAY);
    SendTo(4);
    Poll();
    uint32_t s = Sent(DIRECT_T_HELLO).at(0).session;
    Rx(4, DIRECT_T_HELLO, s, 0, kCaps);
    EXPECT_EQ(Sent(DIRECT_T_NOPE).size(), 1u);
    EXPECT_EQ(Path(4), VNET_PATH_RELAY);
}

TEST_F(Direct, RandomMessagesNeitherCrashNorPileUpConnections) {
    for (int octet : {1, 120, 253}) {
        Start(octet);
        uint32_t rnd = 12345u + (uint32_t)octet;
        auto r = [&](uint32_t n) {
            rnd = rnd * 1664525u + 1013904223u;
            return (rnd >> 8) % n;
        };
        std::map<int, uint32_t> last;  // the sessions we were told, so that some guesses are right
        for (int i = 0; i < 40000; i++) {
            int peer = (int)r(6) == 0 ? (int)r(256) : 119 + (int)r(4);
            uint32_t s = r(3) == 0 ? r(4) : last[peer];
            Bytes body(r(8) == 0 ? r(DIRECT_BODY_MAX + 1) : r(20), 'a');
            if (!body.empty()) body[0] = (uint8_t)r(4);
            if (r(3) == 0) body = Sdp("fuzz");
            int nf = r(3) ? 1 : (int)r(12);
            tp.in.push_back(DataToClient(peer, 0, 0, CtlBytes(Ctl{peer, (int)r(10), s, (int)r(70), (int)r(nf ? nf : 1), nf, body})));
            if (r(4) == 0 && rtc.created())
                rtc.Event(1 + (int)r((uint32_t)rtc.created()), (int)r(8), Bytes(r(5) ? r(30) : r(9000), 'e'));
            if (r(3) == 0) SendTo(peer ? peer : 1);
            if (r(500) == 0) vnet_set_direct(v, (int)r(2));
            clk.now += r(60);
            Poll();
            for (auto &c : Sent())
                if (c.type == DIRECT_T_HELLO && c.session) last[c.peer] = c.session;
            std::string got;
            while (Recv(v, sock, &got) >= 0) {}
            ASSERT_LE(rtc.open_count(), 252);
        }
        EXPECT_EQ(vnet_status(v, nullptr), VNET_STATUS_READY);
    }
}

// ------------------------------------------------------------- the idle room

TEST_F(Direct, RoomIdleFrameOnlyWhileDatagramsGoDirect) {
    Start(1);
    auto idle = [&] {
        int n = 0;
        for (auto &f : tp.out)
            if (f == B({RELAY_T_DATA, 10, 0, 0, 1, 0, 0, 0, 0})) {
                n++;
                tp.in.push_back(DataToClient(1, 0, 0, {}));  // the relay delivers it
            }
        tp.out.clear();
        return n;
    };
    Up(2);
    Run(200000);
    EXPECT_EQ(idle(), 0) << "a path nobody uses does not keep the room";
    int n = 0;
    for (int i = 0; i < 300; i++) {  // five minutes of sending
        SendTo(2);
        Run(1000);
        n += idle();
    }
    EXPECT_GE(n, 5);
    EXPECT_LE(n, 6);
    for (int i = 0; i < 300; i++) {  // and of listening
        rtc.Event(1, DIRECT_EV_MESSAGE, Chan(kPort, kPort, "x"));
        Run(1000);
        std::string got;
        Recv(v, sock, &got);
        n += idle();
    }
    EXPECT_GE(n, 10);
    EXPECT_LE(n, 11);
    Run(61000);
    idle();
    Run(300000);
    EXPECT_EQ(idle(), 0) << "the game has stopped: the room may expire";
    EXPECT_EQ(Stats().unroutable, 0u);
}

// ------------------------------------------------------ off and on, the end

TEST_F(Direct, SetDirectOffAndOnWithAPathUp) {
    Start(1);
    uint32_t s = Up(2);
    SendTo(3);
    Poll();
    ASSERT_EQ(Path(3), VNET_PATH_PROBING);
    Sent();
    ASSERT_EQ(vnet_set_direct(v, VNET_DIRECT_OFF), VNET_OK);
    auto c = Sent();
    ASSERT_EQ(c.size(), 2u);
    EXPECT_EQ(c[0].type, DIRECT_T_DOWN);
    EXPECT_EQ(c[0].session, s);
    EXPECT_EQ(c[1].type, DIRECT_T_NOPE);
    EXPECT_EQ(c[1].peer, 3);
    EXPECT_EQ(Path(2), VNET_PATH_RELAY);
    EXPECT_EQ(Path(3), VNET_PATH_RELAY);
    EXPECT_EQ(rtc.open_count(), 0);
    EXPECT_EQ(SendTo(2), 1);
    EXPECT_EQ(RelayData(), 1);
    tp.out.clear();
    Run(250);
    EXPECT_EQ(Sent(DIRECT_T_DOWN).size(), 1u) << "resent although it is off";
    Rx(2, DIRECT_T_ACK, s, c[0].seq);
    Run(20000, 2);
    EXPECT_TRUE(Sent().empty()) << "off: no attempts";
    Rx(2, DIRECT_T_HELLO, 0, 0, kCaps);
    EXPECT_EQ(Sent(DIRECT_T_NOPE).size(), 1u);

    ASSERT_EQ(vnet_set_direct(v, VNET_DIRECT_AUTO), VNET_OK);
    uint32_t s2 = Up(2);
    EXPECT_NE(s2, s);
    EXPECT_EQ(Stats().direct_up, 2u);
    EXPECT_EQ(Stats().direct_down, 1u);
    EXPECT_EQ(Stats().direct_failed, 0u);
}

TEST_F(Direct, AFailedSessionClosesEverything) {
    Start(1);
    Up(2);
    Agree(3);
    EXPECT_EQ(rtc.open_count(), 2);
    tp.state = RELAY_TP_FAILED;
    Poll();
    ASSERT_EQ(vnet_status(v, nullptr), VNET_STATUS_FAILED);
    EXPECT_EQ(rtc.open_count(), 0);
    EXPECT_EQ(Path(2), VNET_PATH_RELAY);
    EXPECT_EQ(SendTo(2), VNET_ENOTCONN);
    rtc.Event(0, DIRECT_EV_NETWORK);
    Poll();
    EXPECT_EQ(vnet_set_direct(v, VNET_DIRECT_OFF), VNET_OK);
}

TEST_F(Direct, DestroyClosesEverythingAndStillLeavesTheRoom) {
    Start(1);
    Up(2);
    Agree(3);
    tp.out.clear();
    vnet_destroy(v);
    v = nullptr;
    EXPECT_EQ(rtc.open_count(), 0);
    ASSERT_EQ(tp.out.size(), 1u);
    EXPECT_EQ(tp.out[0], B({RELAY_T_LEAVE}));
}

#if defined(VNET_TEST_COUNT_ALLOCS)
TEST_F(Direct, SteadyStateOnADirectPathDoesNotAllocate) {
    Start(1);
    Up(2);
    Run(3000);
    rtc.count_only = true;
    vnet_addr to = A("10.0.0.2:5000");
    tp.on_send = [](const Bytes &) {};
    char buf[VNET_MAX_DATAGRAM];
    unsigned long allocs = 0;
    int sent0 = rtc.n_sent;
    int routed = 0, pings = 0;
    // Ten seconds: sending, then only pinging, then a silence, then sending again.
    for (int i = 0; i < 2000; i++) {
        bool quiet = i >= 1000 && i < 1400;
        if (i % 40 == 0 && !quiet) rtc.Event(1, DIRECT_EV_MESSAGE, Ping(DIRECT_PING_HEARING));
        tp.in.push_back(B({RELAY_T_KEEPALIVE}));
        unsigned long before = g_alloc_calls;
        if (i < 500 || i >= 1000) vnet_sendto(v, sock, "payload", 7, &to);
        vnet_poll(v);
        vnet_recvfrom(v, sock, buf, sizeof buf, nullptr);
        allocs += g_alloc_calls - before;
        clk.now += 5;
        if (i == 499) {
            EXPECT_EQ(rtc.n_sent, sent0 + 500) << "no ping while datagrams flow";
        }
        if (i == 999) pings = rtc.n_sent - sent0 - 500;
        if (i == 1399) {
            EXPECT_EQ(Path(2), VNET_PATH_PROBING);
        }
        routed += Path(2) == VNET_PATH_DIRECT;
    }
    EXPECT_EQ(allocs, 0u);
    EXPECT_EQ(pings, 12);
    EXPECT_GT(routed, 1500);
    EXPECT_EQ(Path(2), VNET_PATH_DIRECT);
}
#endif

// ------------------------------------------------------------- a whole room

// Several real contexts in one room. The relay may lose frames; the fake
// browsers connect as soon as offer, answer and a candidate have been swapped.
class DirectRoom : public VnetTest {
protected:
    struct Member {
        vnet *v = nullptr;
        DirectTp tp;
        FakeRtc rtc;
        int octet = 0, sock = -1, pings = 0;
        bool stands_still = false;
        std::map<int, std::pair<Member *, int>> link;  // pc -> the other end
        std::vector<std::string> got;
    };

    void TearDown() override {
        for (auto &m : members) vnet_destroy(m->v);
        for (auto &m : members) EXPECT_EQ(m->rtc.open_count(), 0);
    }

    static Bytes Sdp(int octet, int pc, const char *kind) {
        std::string s = std::string(kind) + " " + std::to_string(octet) + " " + std::to_string(pc) + " ";
        return Cat(Str2Bytes(s + std::string(2500, '=')), ::Sdp(""));  // three fragments
    }

    Member &Join(int octet, int direct = VNET_DIRECT_AUTO) {
        members.push_back(std::make_unique<Member>());
        Member *m = members.back().get();
        m->octet = octet;
        vnet_config c{};
        c.backend = VNET_BACKEND_RELAY_WS;
        c.ignore_env = 1;
        c.clock = TestClockFn;
        c.clock_user = &clk;
        c.direct = direct;
        c.rx_queue_len = 4096;
        m->v = vnet__create_with_relay_transport(&c, &kDirectTpOps, &m->tp, nullptr);
        vnet__direct_set_rtc(vnet__relay_direct(m->v), &kFakeRtcOps, &m->rtc);
        m->tp.in.push_back(RoomFrame(m->tp.out[0], octet, "WXYZ23"));
        vnet_poll(m->v);
        EXPECT_EQ(vnet_status(m->v, nullptr), VNET_STATUS_READY);
        m->sock = vnet_open(m->v, kPort);
        m->tp.on_send = [this, m](const Bytes &f) { Relay(m, f); };
        m->rtc.on_create = [m](int pc) {
            if (m->rtc.pcs[pc].offerer) m->rtc.Event(pc, DIRECT_EV_DESCRIPTION, Sdp(m->octet, pc, "offer"));
        };
        m->rtc.on_remote = [this, m](int pc) { Described(m, pc); };
        m->rtc.on_send = [this, m](int pc, const Bytes &b) {
            auto l = m->link.find(pc);
            m->pings += b.size() == 5 && b[0] == 0 && b[1] == 0;
            if (l == m->link.end() || (channel_loss && Roll(channel_loss)) || dead.count(m->octet)) return;
            if (!l->second.first->rtc.pcs[l->second.second].closed) l->second.first->rtc.Event(l->second.second, DIRECT_EV_MESSAGE, b);
        };
        return *m;
    }

    bool Roll(int percent) {
        rnd = rnd * 1664525u + 1013904223u;
        return (int)((rnd >> 8) % 100) < percent;
    }

    void Relay(Member *from, const Bytes &f) {
        if (f[0] == RELAY_T_KEEPALIVE) from->tp.in.push_back(f);
        if (f[0] != RELAY_T_DATA) return;
        if (f[5] || f[6]) relayed++;
        else if (f[4] != from->octet) signalled++;
        if (relay_loss && Roll(relay_loss)) return;
        for (auto &m : members)
            if (m->octet == f[4]) {
                if (m.get() == knows_nothing && !f[5] && !f[6]) continue;  // as good as an old version
                Bytes g = f;
                g[4] = (uint8_t)from->octet;
                if (relay_delay) delayed.push_back({clk.now + relay_delay, m.get(), g});
                else if (relay_reorder && Roll(50)) m->tp.in.push_front(g);
                else m->tp.in.push_back(g);
            }
    }

    void Described(Member *m, int pc) {
        std::string s = m->rtc.pcs[pc].remote.back();
        char kind[16];
        int octet, opc;
        ASSERT_EQ(sscanf(s.c_str(), "%15s %d %d", kind, &octet, &opc), 3);
        ASSERT_EQ(s.size() > 2500, true);
        Member *o = nullptr;
        for (auto &x : members)
            if (x->octet == octet) o = x.get();
        ASSERT_NE(o, nullptr);
        m->link[pc] = {o, opc};
        if (std::string(kind) == "offer") {
            EXPECT_LT(octet, m->octet) << "the lower address offers";
            m->rtc.Event(pc, DIRECT_EV_DESCRIPTION, Sdp(m->octet, pc, "answer"));
            m->rtc.Event(pc, DIRECT_EV_CANDIDATE, Str2Bytes("candidate:1"));
        } else {
            m->rtc.Event(pc, DIRECT_EV_CANDIDATE, Str2Bytes("candidate:1"));
            m->rtc.Event(pc, DIRECT_EV_OPEN);
            o->rtc.Event(opc, DIRECT_EV_OPEN);
        }
    }

    void Step(uint64_t ms = 20) {
        clk.now += ms;
        while (!delayed.empty() && delayed.front().at <= clk.now) {
            delayed.front().to->tp.in.push_back(delayed.front().frame);
            delayed.pop_front();
        }
        for (auto &m : members) {
            if (m->stands_still) continue;
            vnet_poll(m->v);
            NothingIsOverdue(m->v, clk.now);
            std::string s;
            while (Recv(m->v, m->sock, &s) >= 0) m->got.push_back(s);
        }
    }
    int Path(Member &a, Member &b) {
        vnet_addr x = A(("10.0.0." + std::to_string(b.octet) + ":1").c_str());
        return vnet_peer_path(a.v, &x);
    }
    void SendTo(Member &a, Member &b, const std::string &s) {
        vnet_addr x = A(("10.0.0." + std::to_string(b.octet) + ":5000").c_str());
        vnet_sendto(a.v, a.sock, s.data(), s.size(), &x);
    }

    TestClockState clk;
    std::vector<std::unique_ptr<Member>> members;
    int relay_loss = 0, channel_loss = 0, relayed = 0, signalled = 0;
    const Member *knows_nothing = nullptr;
    std::set<int> dead;  // what these members send on a channel is lost without a trace
    uint64_t relay_delay = 0;
    struct Delayed {
        uint64_t at;
        Member *to;
        Bytes frame;
    };
    std::deque<Delayed> delayed;
    bool relay_reorder = false;
    uint32_t rnd = 1;
};

TEST_F(DirectRoom, BothStartAtOnceAndMeet) {
    Member &a = Join(1), &b = Join(2);
    SendTo(a, b, "a0");
    SendTo(b, a, "b0");
    for (int i = 0; i < 20 && !(Path(a, b) == VNET_PATH_DIRECT && Path(b, a) == VNET_PATH_DIRECT); i++) Step();
    ASSERT_EQ(Path(a, b), VNET_PATH_DIRECT);
    ASSERT_EQ(Path(b, a), VNET_PATH_DIRECT);
    EXPECT_EQ(a.rtc.created(), 1);
    EXPECT_EQ(b.rtc.created(), 1);
    EXPECT_TRUE(a.rtc.pcs[1].offerer);
    EXPECT_FALSE(b.rtc.pcs[1].offerer);
    int before = relayed;
    for (int i = 0; i < 100; i++) {
        SendTo(a, b, "x");
        SendTo(b, a, "y");
        Step();
    }
    EXPECT_EQ(relayed, before) << "nothing of the game goes through the relay any more";
    EXPECT_EQ(a.got.size(), 101u);
    EXPECT_EQ(b.got.size(), 101u);
}

TEST_F(DirectRoom, OnlyOneSideTalks) {
    for (int lower_talks = 0; lower_talks < 2; lower_talks++) {
        SCOPED_TRACE(lower_talks);
        Member &a = Join(1 + 2 * lower_talks), &b = Join(2 + 2 * lower_talks);
        for (int i = 0; i < 50; i++) {
            if (lower_talks) SendTo(a, b, "x");
            else SendTo(b, a, "x");
            Step();
        }
        EXPECT_EQ(Path(a, b), VNET_PATH_DIRECT);
        EXPECT_EQ(Path(b, a), VNET_PATH_DIRECT);
    }
}

TEST_F(DirectRoom, SignallingSurvivesALossyReorderingRelayAndChannel) {
    relay_loss = 20;
    channel_loss = 30;
    relay_reorder = true;
    for (uint32_t seed = 1; seed <= 200; seed++) {
        rnd = seed;
        Member &a = Join(1), &b = Join(2);
        for (int i = 0; i < 300 && !(Path(a, b) == VNET_PATH_DIRECT && Path(b, a) == VNET_PATH_DIRECT); i++) {
            SendTo(a, b, "x");
            Step();
        }
        EXPECT_EQ(Path(a, b), VNET_PATH_DIRECT) << seed;
        EXPECT_EQ(Path(b, a), VNET_PATH_DIRECT) << seed;
        for (auto &m : members) vnet_destroy(m->v);
        members.clear();
    }
}

TEST_F(DirectRoom, AStarFormsAroundTheHostAndAMeshAmongAll) {
    for (int o = 1; o <= 4; o++) Join(o);
    for (int i = 0; i < 50; i++) {
        for (int o = 1; o < 4; o++) SendTo(*members[o], *members[0], "in");
        for (int o = 1; o < 4; o++) SendTo(*members[0], *members[o], "out");
        Step();
    }
    for (int a = 0; a < 4; a++)
        for (int b = 0; b < 4; b++)
            if (a != b) {
                EXPECT_EQ(Path(*members[a], *members[b]), a == 0 || b == 0 ? VNET_PATH_DIRECT : VNET_PATH_RELAY);
            }
    for (int i = 0; i < 50; i++) {
        for (auto &a : members)
            for (auto &b : members)
                if (a != b) SendTo(*a, *b, "all");
        Step();
    }
    for (auto &a : members)
        for (auto &b : members)
            if (a != b) {
                EXPECT_EQ(Path(*a, *b), VNET_PATH_DIRECT);
            }
}

TEST_F(DirectRoom, OneSideOffStaysOnTheRelayWithoutWaiting) {
    Member &a = Join(1), &b = Join(2, VNET_DIRECT_OFF);
    SendTo(a, b, "x");
    Step();
    Step();
    Step();
    EXPECT_EQ(Path(a, b), VNET_PATH_RELAY) << "refused at once";
    for (int i = 0; i < 100; i++) {
        SendTo(a, b, "x");
        SendTo(b, a, "y");
        Step();
    }
    EXPECT_EQ(a.rtc.created() + b.rtc.created(), 0);
    EXPECT_EQ(a.got.size(), 100u);
    EXPECT_EQ(b.got.size(), 101u);
    vnet_stats s;
    vnet_get_stats(b.v, &s);
    EXPECT_EQ(s.unroutable, 0u);
    // It is turned on later: its HELLO is what the other has been waiting for.
    vnet_set_direct(b.v, VNET_DIRECT_AUTO);
    for (int i = 0; i < 50; i++) {
        SendTo(b, a, "y");
        Step();
    }
    EXPECT_EQ(Path(a, b), VNET_PATH_DIRECT);
    EXPECT_EQ(Path(b, a), VNET_PATH_DIRECT);
}

TEST_F(DirectRoom, OneSideDropsAndBothRecover) {
    Member &a = Join(1), &b = Join(2);
    auto run = [&](int steps) {
        for (int i = 0; i < steps; i++) {
            SendTo(a, b, "x");
            SendTo(b, a, "y");
            Step();
        }
    };
    run(50);
    ASSERT_EQ(Path(a, b), VNET_PATH_DIRECT);
    run(1500);  // 30 s
    a.rtc.Event(1, DIRECT_EV_DOWN);  // only one browser notices
    run(3);
    EXPECT_EQ(Path(a, b), VNET_PATH_RELAY);
    EXPECT_EQ(Path(b, a), VNET_PATH_RELAY) << "told by DOWN";
    run(150);
    EXPECT_EQ(Path(a, b), VNET_PATH_DIRECT) << "tried again after 2 s";
    EXPECT_EQ(Path(b, a), VNET_PATH_DIRECT);
    vnet_stats s;
    vnet_get_stats(a.v, &s);
    EXPECT_EQ(s.direct_up, 2u);
    EXPECT_EQ(s.direct_down, 1u);
}

// ------------------------------------- what others can make us send, bounded

// Up to 252 hostile members. A few send 600 messages a second each (the most the
// relay lets through); many send 20, or this would take minutes (each gets 8
// answers a second at most, so that is still a flood).
class DirectFlood : public Direct {
protected:
    enum { kDirectOff, kDirectOn, kNative };

    void Begin(int mode, int octet) {
        vnet_destroy(v);
        v = nullptr;
        use_rtc = mode != kNative;
        Start(octet, mode == kDirectOff ? VNET_DIRECT_OFF : VNET_DIRECT_AUTO);
    }
    // One step of 10 ms; `make` builds a hostile message.
    void Hostile(int first, int peers, const std::function<Ctl(int peer, uint32_t n)> &make) {
        clk.now += 10;
        if (clk.now % 1000 < 10) tp.in.push_back(B({RELAY_T_KEEPALIVE}));
        for (int k = 0; k < (peers <= 7 ? 6 : clk.now % 50 < 10 ? 1 : 0); k++)
            for (int i = 0; i < peers; i++) {
                Ctl c = make(first + i, ++n);
                tp.in.push_back(DataToClient(c.peer, 0, 0, CtlBytes(c)));
            }
        while (!tp.in.empty()) Poll();
    }
    uint32_t n = 1000;
    size_t most1 = 0, most252 = 0;
};

TEST_F(DirectFlood, AnswersAreLimitedWhateverIsSentAndByHowMany) {
    struct {
        const char *name;
        std::function<Ctl(int, uint32_t)> make;
    } kinds[] = {
        {"HELLO, new session", [](int p, uint32_t i) { return Ctl{p, DIRECT_T_HELLO, i, 0, 0, 1, kCaps}; }},
        {"HELLO, session 0", [](int p, uint32_t) { return Ctl{p, DIRECT_T_HELLO, 0, 0, 0, 1, kCaps}; }},
        {"HELLO, one session", [](int p, uint32_t) { return Ctl{p, DIRECT_T_HELLO, 7, 0, 0, 1, kCaps}; }},
        {"HELLO, nothing in common", [](int p, uint32_t i) { return Ctl{p, DIRECT_T_HELLO, i, 0, 0, 1, Bytes()}; }},
        {"OFFER", [](int p, uint32_t i) { return Ctl{p, DIRECT_T_OFFER, i, 1, 0, 1, Sdp("x")}; }},
        {"ANSWER", [](int p, uint32_t i) { return Ctl{p, DIRECT_T_ANSWER, i, 1, 0, 1, Sdp("x")}; }},
        {"CANDIDATE", [](int p, uint32_t i) { return Ctl{p, DIRECT_T_CANDIDATE, i, 1, 0, 1, Str2Bytes("c")}; }},
        {"everything", [](int p, uint32_t i) {
             return Ctl{p, (int)(1 + i % 7), i % 5 ? 7 : i, (int)(i % 64), 0, 1, i % 7 ? Sdp("x") : kCaps};
         }},
    };
    for (int mode : {kDirectOff, kDirectOn, kNative})
        for (int self_octet : {1, 253})
            for (auto &k : kinds)
                for (int peers : {1, 7, 252}) {
                    SCOPED_TRACE(std::string(k.name) + ", mode " + std::to_string(mode) + ", self " +
                                 std::to_string(self_octet) + ", peers " + std::to_string(peers));
                    Begin(mode, self_octet);
                    for (int i = 0; i < 300; i++) Hostile(self_octet == 1 ? 2 : 1, peers, k.make);
                    size_t sent = 0;
                    for (auto &f : tp.out) sent += f[0] == RELAY_T_DATA;
                    // Three seconds of 8 answers a second to each, or 40 in all after the
                    // first to each. Then the attempts: 16 and one a second at most, each
                    // a HELLO sent 8 times. "everything" also agrees to sessions, with 63
                    // messages to acknowledge in each, and repeats those.
                    size_t bound = std::min<size_t>(peers * 25, 121 + peers);
                    if (mode == kDirectOn) bound += 8 * std::min<size_t>(peers, 20);
                    if (mode == kDirectOn && std::string(k.name) == "everything")
                        bound += std::min<size_t>(peers * 63, 256 + 60) + 32 + 60;
                    EXPECT_LE(sent, bound);
                    if (peers == 1) most1 = std::max(most1, sent);
                    if (peers == 252) most252 = std::max(most252, sent);
                }
    RecordProperty("one_sender_in_3s", (int)most1);
    RecordProperty("senders_252_in_3s", (int)most252);
}

TEST_F(DirectFlood, RepeatedMessagesOfAnAgreedSessionAreLimitedToo) {
    Begin(kDirectOn, 2);
    uint32_t s = Up(1);
    for (int i = 0; i < 1000; i++)
        Hostile(1, 1, [&](int p, uint32_t) { return Ctl{p, DIRECT_T_OFFER, s, 1, 0, 1, Sdp("x")}; });
    size_t acks = Sent(DIRECT_T_ACK).size();
    EXPECT_GE(acks, 80u);
    EXPECT_LE(acks, 81u + 32 + 200);
    Rx(1, DIRECT_T_DOWN, s, 5);  // the first is always answered
    EXPECT_EQ(Sent(DIRECT_T_ACK).size(), 1u);
    for (int i = 0; i < 1000; i++) Hostile(1, 1, [&](int p, uint32_t) { return Ctl{p, DIRECT_T_DOWN, s, 5, 0, 1, Bytes()}; });
    EXPECT_LE(Sent(DIRECT_T_ACK).size(), 81u + 32 + 200);
}

TEST_F(DirectFlood, AnHonestPeerIsAnsweredDuringAFlood) {
    // It asks as vnet does: every 250 ms, eight times. With up to 60 others
    // flooding, one of those must be answered.
    for (int mode : {kDirectOff, kDirectOn, kNative})
        for (int honest : {2, 100, 253})
            for (int peers : {1, 3, 30, 60}) {
                SCOPED_TRACE(testing::Message() << "mode " << mode << ", honest " << honest << ", peers " << peers);
                Begin(mode, 1);
                auto flood = [&](int steps) {
                    for (int i = 0; i < steps; i++)
                        Hostile(110, peers, [](int p, uint32_t i) { return Ctl{p, DIRECT_T_HELLO, i % 2 ? 0 : i, 0, 0, 1, i % 4 ? kCaps : Bytes{0}}; });
                };
                flood(300);
                Sent();
                int answered = 0;
                for (int k = 0; k < 8; k++) {
                    Rx(honest, DIRECT_T_HELLO, 0, 0, kCaps);
                    flood(25);
                    for (auto &c : Sent()) answered += c.peer == honest && (c.type == DIRECT_T_NOPE || c.type == DIRECT_T_HELLO);
                }
                EXPECT_GE(answered, 1);
                if (peers <= 3) {
                    EXPECT_GE(answered, 8);
                }
            }
}

TEST_F(Direct, AnHonestLossyPeerGetsItsAcksAgain) {
    Start(2);
    Agree(1);
    uint32_t s = next_session - 1;
    for (int seq = 2; seq <= 21; seq++) Rx(1, DIRECT_T_CANDIDATE, s, seq, Str2Bytes("candidate:" + std::to_string(seq)));
    EXPECT_EQ(Sent(DIRECT_T_ACK).size(), 20u);
    // All twenty were lost, twice.
    for (int round = 0; round < 2; round++) {
        clk.now += DIRECT_RESEND_MS;
        for (int seq = 2; seq <= 21; seq++) Rx(1, DIRECT_T_CANDIDATE, s, seq, Str2Bytes("candidate:" + std::to_string(seq)));
        EXPECT_GE(Sent(DIRECT_T_ACK).size(), round ? 15u : 20u);
    }
    EXPECT_EQ(rtc.last().candidates.size(), 20u);
}

TEST_F(Direct, PeersHellosTogetherStartFewAttempts) {
    // 200 members, one after the other, each of which answers and then goes quiet.
    Start(1);
    std::set<int> asked;
    for (int o = 2; o <= 201; o++) {
        Rx(o, DIRECT_T_HELLO, 0, 0, kCaps);
        for (auto &h : Sent(DIRECT_T_HELLO)) asked.insert(h.peer), Rx(h.peer, DIRECT_T_HELLO, h.session, 0, kCaps);
        rtc.Event(rtc.created(), DIRECT_EV_DOWN);
        clk.now += 50;
        Poll();
    }
    EXPECT_LE(rtc.created(), DIRECT_STARTS + 10 + 1);
    EXPECT_GE(rtc.created(), DIRECT_STARTS);
    // The others were told no; now they are asked, one a second, and all of them.
    for (int i = 0; i < 260 * 20; i++) {
        clk.now += 50;
        tp.in.push_back(B({RELAY_T_KEEPALIVE}));
        Poll();
        for (auto &h : Sent(DIRECT_T_HELLO)) {
            asked.insert(h.peer);
            Rx(h.peer, DIRECT_T_NOPE, h.session);
        }
    }
    EXPECT_EQ(asked.size(), 200u);
    uint64_t due;
    EXPECT_FALSE(vnet__direct_next_due(vnet__relay_direct(v), clk.now, &due)) << "nothing left to do";
}

TEST_F(Direct, FirstAcksHaveALimitForAllPeersTogether) {
    // Sixteen members that each agree to a session and fill it at once.
    Start(100);
    size_t acks = 0, msgs = 0;
    for (int o = 1; o <= DIRECT_MAX_PROBING; o++) {
        Rx(o, DIRECT_T_HELLO, 50, 0, kCaps);
        Rx(o, DIRECT_T_OFFER, 50, 1, Sdp("x"));
        for (int seq = 2; seq <= DIRECT_MAX_SEQ; seq++) Rx(o, DIRECT_T_CANDIDATE, 50, seq, Str2Bytes("c"));
        msgs += DIRECT_MAX_SEQ;
        acks += Sent(DIRECT_T_ACK).size();
        EXPECT_EQ(rtc.last().candidates.size(), DIRECT_MAX_SEQ - 1u) << "taken all the same";
    }
    EXPECT_GE(msgs, 1000u);
    EXPECT_GE(acks, (size_t)DIRECT_FIRST_ACKS);
    EXPECT_LE(acks, (size_t)DIRECT_FIRST_ACKS + DIRECT_ACKS + DIRECT_MAX_PROBING);
}

TEST_F(Direct, MembersWhoAskAllTheTimeDoNotKeepOthersFromTheirTurn) {
    Start(253);
    bool asked = false;
    for (int s = 0; s < 2 * 60 && !asked; s++) {
        for (int o = 1; o <= 60; o++) tp.in.push_back(DataToClient(o, 0, 0, CtlBytes(Ctl{o, DIRECT_T_HELLO, (uint32_t)(1000 + s), 0, 0, 1, kCaps})));
        if (s == 20) tp.in.push_back(DataToClient(200, 0, 0, CtlBytes(Ctl{200, DIRECT_T_HELLO, 5, 0, 0, 1, kCaps})));
        for (int i = 0; i < 20; i++) {
            clk.now += 50;
            tp.in.push_back(B({RELAY_T_KEEPALIVE}));
            Poll();
        }
        for (auto &c : Sent(DIRECT_T_HELLO)) {
            asked |= c.peer == 200;
            if (c.peer != 200) Rx(c.peer, DIRECT_T_NOPE, c.session);  // makes room at once
        }
    }
    EXPECT_TRUE(asked);
}

// ------------------------------------------------- only a data channel

TEST_F(Direct, ADescriptionWithAnythingButADataChannelNeverReachesTheBrowser) {
    const std::string app = "m=application 9 UDP/DTLS/SCTP webrtc-datachannel\r\n", head = "v=0\r\ns=-\r\n";
    const std::string bad[] = {
        "garbage", head, head + "m=audio 9 UDP/TLS/RTP/SAVPF 111\r\n", head + "m=audio 9 X 111\r\n" + app,
        head + app + "a=mid:0\r\nm=video 9 X 96\r\n", head + app + "m=audio 9 X 111", head + app + "\nm=video 9 X 96",
        head + app + "\rm=video 9 X 96", "m=audio 9 X 1\r\n" + app, head + app + app, head + "m=applicationx 9 X\r\n",
        head + app + "m="};
    for (int octet : {1, 2}) {
        for (auto &sdp : bad) {
            SCOPED_TRACE(sdp);
            Start(octet);
            int peer = 3 - octet;
            SendTo(peer);
            Poll();
            uint32_t s = octet == 1 ? Sent(DIRECT_T_HELLO).at(0).session : 77;
            Rx(peer, DIRECT_T_HELLO, s, 0, kCaps);
            int made = rtc.created();
            if (octet == 1) {
                rtc.Event(made, DIRECT_EV_DESCRIPTION, Sdp("ours"));
                Poll();
            }
            Sent();
            Rx(peer, octet == 1 ? DIRECT_T_ANSWER : DIRECT_T_OFFER, s, 1, Str2Bytes(sdp));
            EXPECT_EQ(rtc.created(), made);
            if (octet == 1) {
                EXPECT_TRUE(rtc.last().remote.empty());
                EXPECT_TRUE(rtc.last().closed);
            }
            EXPECT_EQ(Path(peer), VNET_PATH_RELAY);
            EXPECT_EQ(Sent(DIRECT_T_NOPE).size(), 1u);
            EXPECT_EQ(Stats().direct_failed, 1u);
        }
    }
    // "m=" inside a line is nothing special.
    Start(1);
    Agree(2);
    EXPECT_EQ(rtc.last().remote.size(), 1u);
    Start(2);
    Rx(1, DIRECT_T_HELLO, 5, 0, kCaps);
    int made = rtc.created();
    Rx(1, DIRECT_T_OFFER, 5, 1, Str2Bytes("v=0\r\ns=m=audio\r\na=x m=video\r\n" + app));
    EXPECT_EQ(rtc.created(), made + 1);
    EXPECT_EQ(rtc.last().remote.size(), 1u);
}

// --------------------------------------------------------------- the timers

class DirectDue : public Direct {
protected:
    // How long until something is due (-1: never).
    int64_t Due() {
        uint64_t due;
        if (!vnet__direct_next_due(vnet__relay_direct(v), clk.now, &due)) return -1;
        return (int64_t)(due - clk.now);
    }
};

TEST_F(DirectDue, DescriptionCandidateDeadlineAndProof) {
    Start(1);
    EXPECT_EQ(Due(), -1);
    SendTo(2);
    Poll();
    uint32_t s = Sent(DIRECT_T_HELLO).at(0).session;
    EXPECT_EQ(Due(), 250) << "HELLO";
    clk.now += 100;
    Rx(2, DIRECT_T_HELLO, s, 0, kCaps);
    EXPECT_EQ(Due(), DIRECT_ATTEMPT_MS - 100) << "nothing sent, so only the deadline";
    rtc.Event(1, DIRECT_EV_DESCRIPTION, Sdp("x"));
    Poll();
    int seq = Sent(DIRECT_T_OFFER).at(0).seq;
    EXPECT_EQ(Due(), 250) << "description";
    clk.now += 100;
    rtc.Event(1, DIRECT_EV_CANDIDATE, Str2Bytes("candidate:A"));
    Poll();
    EXPECT_EQ(Due(), 150);
    Rx(2, DIRECT_T_ACK, s, seq);
    EXPECT_EQ(Due(), 250) << "candidate";
    Rx(2, DIRECT_T_ACK, s, seq + 1);
    EXPECT_EQ(Due(), DIRECT_ATTEMPT_MS - 200) << "deadline";
    rtc.Event(1, DIRECT_EV_OPEN);
    Poll();
    EXPECT_EQ(Due(), 250) << "proof, while probing";
}

TEST_F(DirectDue, PingSilenceHoldAndTheEnd) {
    Start(1);
    peers_ping = false;
    Up(2);
    EXPECT_EQ(Due(), DIRECT_PING_MS) << "ping";
    // The peer has not said yet that it hears us. (Sending puts off the ping.)
    Run(DIRECT_SILENT_MS - 100);
    rtc.Event(1, DIRECT_EV_MESSAGE, Chan(0, 0, ""));
    Poll();
    SendTo(2);
    EXPECT_EQ(Due(), 100) << "the end of the benefit of the doubt";
    Run(100);
    EXPECT_EQ(Path(2), VNET_PATH_PROBING);

    Start(1);
    Up(2);
    int pc = rtc.created();
    rtc.Event(pc, DIRECT_EV_MESSAGE, Ping(DIRECT_PING_HEARING));
    Poll();
    Run(DIRECT_SILENT_MS - 100);
    SendTo(2);
    EXPECT_EQ(Due(), 100) << "silence";
    Run(100);
    EXPECT_EQ(Path(2), VNET_PATH_PROBING);
    EXPECT_EQ(rtc.last().sent.back(), Ping(0));
    EXPECT_EQ(Due(), DIRECT_PING_MS);
    for (int t = 0; t <= 400; t += 200) {
        rtc.Event(pc, DIRECT_EV_MESSAGE, Ping(DIRECT_PING_HEARING));
        Poll();
        if (t < 400) Run(200);
    }
    EXPECT_EQ(Due(), 100) << "heard again for half a second";
    Run(100);
    EXPECT_EQ(Path(2), VNET_PATH_DIRECT);
    EXPECT_EQ(rtc.last().sent.back(), Ping(DIRECT_PING_HEARING)) << "at once";
    // Silence, one message, silence: too little to go back, and nothing to wait for
    // but the next ping.
    Run(1200);
    rtc.Event(pc, DIRECT_EV_MESSAGE, Ping(DIRECT_PING_HEARING));
    for (int i = 0; i < 30; i++) {
        Run(100);
        ASSERT_GT(Due(), 0) << i;
        ASSERT_EQ(Path(2), VNET_PATH_PROBING);
    }
    rtc.Event(pc, DIRECT_EV_MESSAGE, Ping(DIRECT_PING_HEARING));
    Poll();
    EXPECT_EQ(Path(2), VNET_PATH_PROBING) << "the time starts again after a gap";
    peers_ping = true;
    Run(3000);
    peers_ping = false;
    ASSERT_EQ(Path(2), VNET_PATH_DIRECT);
    rtc.Event(pc, DIRECT_EV_MESSAGE, Ping(DIRECT_PING_HEARING));
    Poll();
    // Now silence for good. Never a busy loop: what is due is in the future.
    uint64_t t0 = clk.now;
    while (Path(2) != VNET_PATH_RELAY && clk.now < t0 + 20000) {
        ASSERT_GT(Due(), 0);
        ASSERT_LE(Due(), DIRECT_PING_MS);
        if (clk.now - t0 == DIRECT_SILENT_DROP_MS - 100) {
            EXPECT_EQ(Due(), 100) << "the end";
        }
        Run((uint64_t)Due());
    }
    EXPECT_EQ(clk.now - t0, DIRECT_SILENT_DROP_MS);
}

TEST_F(DirectDue, NotTheWayBackOnceItIsQuietAgain) {
    // Heard again at 0 and at 60, so the path may be used from 500 on if the peer is
    // not quiet by then, which it is from 510 on. No poll comes in between.
    Start(1);
    Up(2);
    peers_ping = false;
    Run(DIRECT_SILENT_MS + 100);
    ASSERT_EQ(Path(2), VNET_PATH_PROBING);
    Pings();
    Poll();
    Run(DIRECT_QUIET_MS - DIRECT_HOLD_MS + 110);
    Pings();
    Poll();
    Run(420);
    clk.now += 35;
    Poll();
    for (int i = 0; i < 100; i++) {
        ASSERT_GT(Due(), 0) << "not in the past, " << i;
        clk.now++;
        Poll();
    }
    EXPECT_EQ(Path(2), VNET_PATH_PROBING);
}

TEST_F(DirectDue, IdleFrameDownAndRetry) {
    Start(1);
    uint64_t entered = clk.now;
    Up(2);
    Run(DIRECT_IDLE_FRAME_MS - 150 - (clk.now - entered));
    SendTo(2);  // (and no ping for 200 ms)
    EXPECT_EQ(Due(), 150) << "idle frame";
    Run(30000);
    rtc.Event(1, DIRECT_EV_DOWN);
    SendTo(2);
    Poll();
    int seq = Sent(DIRECT_T_DOWN).at(0).seq;
    EXPECT_EQ(Due(), 250) << "DOWN";
    clk.now += 100;
    Poll();
    EXPECT_EQ(Due(), 150);
    uint32_t s = 0;
    clk.now += 150;
    Poll();
    for (auto &c : Sent(DIRECT_T_DOWN)) s = c.session;
    Rx(2, DIRECT_T_ACK, s, seq);
    EXPECT_EQ(Due(), DIRECT_DROP_RETRY_MS - 250) << "retry";
}

TEST_F(DirectDue, APeerThatWasPutOffIsAskedWhenItsTimeComes) {
    Start(3);
    Rx(1, DIRECT_T_HELLO, 5, 0, kCaps);
    Rx(1, DIRECT_T_NOPE, 5);
    EXPECT_EQ(Due(), -1);
    clk.now += 4000;
    Poll();
    Sent();
    Rx(1, DIRECT_T_HELLO, 6, 0, kCaps);
    auto c = Sent();
    ASSERT_EQ(c.size(), 1u);
    EXPECT_EQ(c[0].type, DIRECT_T_NOPE) << "not again so soon";
    EXPECT_EQ(Due(), 6000);
    Run(5950);
    EXPECT_TRUE(Sent(DIRECT_T_HELLO).empty());
    Run(50);
    c = Sent(DIRECT_T_HELLO);
    ASSERT_EQ(c.size(), 1u) << "without traffic, and although it had refused before";
    EXPECT_EQ(c[0].session, 0u);
    // We asked this time, so its HELLO is taken at once.
    Rx(1, DIRECT_T_NOPE, 0);
    Rx(1, DIRECT_T_HELLO, 8, 0, kCaps);
    EXPECT_EQ(Path(1), VNET_PATH_PROBING);
}

TEST_F(DirectDue, AnIdleFrameThatCouldNotBeSentIsSentASecondLater) {
    Start(1);
    Up(2);
    Run(3000);
    SendTo(2);
    Run(56950);
    tp.out.clear();
    const Bytes idle = B({RELAY_T_DATA, 10, 0, 0, 1, 0, 0, 0, 0});
    clk.now += 50;
    tp.send_rc = VNET_EAGAIN;
    Poll();
    tp.send_rc = 0;
    Run(850);
    rtc.Event(1, DIRECT_EV_MESSAGE, Ping(DIRECT_PING_HEARING));
    Poll();
    SendTo(2);  // (and no ping for 200 ms)
    EXPECT_EQ(Due(), 150);
    clk.now += 149;
    Poll();
    EXPECT_EQ(std::count(tp.out.begin(), tp.out.end(), idle), 0);
    clk.now += 1;
    Poll();
    EXPECT_EQ(std::count(tp.out.begin(), tp.out.end(), idle), 1);
}

// ------------------------------------------------------------- odds and ends

TEST_F(Direct, TwoStragglersThroughTheRelayDoNotEndAPath) {
    Start(1);
    Up(2);
    Run(3000);
    for (int i = 1; i <= 3; i++) {
        EXPECT_EQ(Path(2), VNET_PATH_DIRECT) << i;
        Run(60000);
        tp.in.push_back(DataToClient(2, kPort, kPort, {'x'}));
        Poll();
        Pings();
        Poll();
    }
    EXPECT_EQ(Path(2), VNET_PATH_RELAY) << "the third is no accident";
}

TEST_F(Direct, APeerMayFallBackAFewTimesWithoutBeingTakenForAnother) {
    Start(1);
    Up(2);
    Run(3000);
    for (int i = 0; i < DIRECT_TAILS - 1; i++) {
        // It falls back: its datagram overtakes its ping.
        tp.in.push_back(DataToClient(2, kPort, kPort, {'x'}));
        Poll();
        EXPECT_EQ(Path(2), VNET_PATH_DIRECT);
        Pings(0);
        Poll();
        EXPECT_EQ(Path(2), VNET_PATH_PROBING);
        Run(3000);
        EXPECT_EQ(Path(2), VNET_PATH_DIRECT);
    }
    EXPECT_EQ(rtc.created(), 1);
    EXPECT_EQ(Stats().direct_down, 0u);
}

TEST_F(Direct, AnAttemptThatFailsWithTheChannelOpenTellsThePeer) {
    Start(1);
    uint32_t s = Agree(2);
    rtc.Event(1, DIRECT_EV_OPEN);
    Poll();
    Sent();
    rtc.Event(1, DIRECT_EV_DOWN);
    Poll();
    auto d = Sent();
    ASSERT_EQ(d.size(), 1u) << "it may be DIRECT already";
    EXPECT_EQ(d[0].type, DIRECT_T_DOWN);
    EXPECT_EQ(d[0].session, s);
    // But not when it never was open.
    Start(1);
    Agree(2);
    rtc.Event(rtc.created(), DIRECT_EV_DOWN);
    Poll();
    EXPECT_TRUE(Sent().empty());
}

TEST_F(Direct, NothingIsTakenFromAChannelThatIsNotOpen) {
    Start(1);
    Agree(2);
    rtc.Event(1, DIRECT_EV_MESSAGE, Chan(kPort, 7, "early"));
    Poll();
    EXPECT_EQ(Path(2), VNET_PATH_PROBING);
    std::string got;
    EXPECT_EQ(Recv(v, sock, &got), VNET_EAGAIN);
}

TEST_F(Direct, ARefusalOutlastsOffAndOn) {
    Start(1);
    SendTo(2);
    Poll();
    Rx(2, DIRECT_T_NOPE, Sent(DIRECT_T_HELLO).at(0).session);
    vnet_set_direct(v, VNET_DIRECT_OFF);
    vnet_set_direct(v, VNET_DIRECT_AUTO);
    Run(60000, 2);
    EXPECT_TRUE(Sent().empty()) << "it said no and has not said anything since";
    // While we are off it asks. We say no, but we have heard it.
    vnet_set_direct(v, VNET_DIRECT_OFF);
    Rx(2, DIRECT_T_HELLO, 0, 0, kCaps);
    EXPECT_EQ(Sent(DIRECT_T_NOPE).size(), 1u);
    Run(1000, 2);
    EXPECT_TRUE(Sent().empty());
    vnet_set_direct(v, VNET_DIRECT_AUTO);
    Run(50, 2);
    EXPECT_EQ(Path(2), VNET_PATH_PROBING);
}

TEST_F(Direct, TwoSidesWithNothingInCommonDoNotGoOnAskingEachOther) {
    Start(2);
    SendTo(1);
    Poll();
    Rx(1, DIRECT_T_NOPE, 0);
    Sent();
    // It is a later version, on, with another path type only.
    int hellos = 0;
    for (int i = 0; i < 100; i++) {
        Rx(1, DIRECT_T_HELLO, 50 + i, 0, Bytes{0x02});
        Run(250, 1);
        for (auto &c : Sent()) hellos += c.type == DIRECT_T_HELLO;
    }
    EXPECT_EQ(hellos, 0);
}

TEST_F(Direct, ASessionRefusedForLackOfRoomStaysRefused) {
    Start(100);
    for (int o = 110; o < 110 + DIRECT_MAX_PROBING; o++) SendTo(o);
    Poll();
    auto others = Sent(DIRECT_T_HELLO);
    ASSERT_EQ((int)others.size(), DIRECT_MAX_PROBING);
    Rx(1, DIRECT_T_HELLO, 77, 0, kCaps);
    EXPECT_EQ(Sent(DIRECT_T_NOPE).size(), 1u);
    // There is room again, and with it comes a copy of the same HELLO. The peer
    // has given that session up: joining it would lead nowhere.
    clk.now += 200;
    for (auto &h : others) tp.in.push_back(DataToClient(h.peer, 0, 0, CtlBytes(Ctl{h.peer, DIRECT_T_NOPE, h.session, 0, 0, 1, {}})));
    tp.in.push_back(DataToClient(1, 0, 0, CtlBytes(Ctl{1, DIRECT_T_HELLO, 77, 0, 0, 1, kCaps})));
    Poll();
    int asked = 0;
    for (auto &c : Sent()) {
        if (c.peer != 1) continue;
        EXPECT_NE(c.type == DIRECT_T_HELLO ? c.session : 0u, 77u);
        asked += c.type == DIRECT_T_HELLO;
    }
    EXPECT_EQ(asked, 1) << "it is asked for a new one instead";
    // And another copy is not the answer to that.
    clk.now += 200;
    Rx(1, DIRECT_T_HELLO, 77, 0, kCaps);
    EXPECT_TRUE(Sent(DIRECT_T_HELLO).empty());
    Rx(1, DIRECT_T_HELLO, 78, 0, kCaps);
    auto h = Sent(DIRECT_T_HELLO);
    ASSERT_EQ(h.size(), 1u);
    EXPECT_EQ(h[0].session, 78u);
}

class DirectSwitches : public DirectRoom, public ::testing::WithParamInterface<int> {};

TEST_P(DirectSwitches, AnyOrderOfTurningItOffAndOnEndsInADirectPath) {
    // Every sequence of up to six switches of two players that leaves both on,
    // with short and long pauses, and with either one, or both, talking.
    const int talk = GetParam();
    int cases = 0;
    uint64_t worst = 0;
    for (int n = 1; n <= 6; n++)
        for (int seq = 0; seq < 1 << n; seq++) {
            if (__builtin_popcount((unsigned)seq) % 2 || (n - __builtin_popcount((unsigned)seq)) % 2) continue;
            for (int pause : {0, 20, 300, 3000, 11000, -1}) {
                SCOPED_TRACE(testing::Message() << "n " << n << " seq " << seq << " pause " << pause << " talk " << talk);
                rnd = (uint32_t)(n * 1000 + seq);
                Member &a = Join(1), &b = Join(2);
                auto step = [&] {
                    if (talk & 1) SendTo(a, b, "x");
                    if (talk & 2) SendTo(b, a, "y");
                    Step();
                };
                auto run = [&](int ms) { for (int t = 0; t < ms; t += 20) step(); };
                run(500);
                ASSERT_EQ(Path(a, b), VNET_PATH_DIRECT);
                bool on[2] = {true, true};
                for (int i = 0; i < n; i++) {
                    int who = seq >> i & 1;
                    on[who] = !on[who];
                    vnet_set_direct(who ? b.v : a.v, on[who]);
                    run(pause >= 0 ? pause : Roll(50) ? 40 : 4000);
                }
                ASSERT_TRUE(on[0] && on[1]);
                uint64_t t0 = clk.now;
                while (clk.now < t0 + 60000 && !(Path(a, b) == VNET_PATH_DIRECT && Path(b, a) == VNET_PATH_DIRECT)) step();
                ASSERT_EQ(Path(a, b), VNET_PATH_DIRECT);
                ASSERT_EQ(Path(b, a), VNET_PATH_DIRECT);
                worst = std::max(worst, clk.now - t0);
                // And it stays, without a word: no loop of HELLO and NOPE.
                run(3000);
                int before = signalled;
                run(5000);
                ASSERT_EQ(signalled, before);
                cases++;
                for (auto &m : members) vnet_destroy(m->v);
                members.clear();
            }
        }
    EXPECT_EQ(cases, 42 * 6);
    // Both have to be able to start again: at most one backoff (30 s), if an
    // attempt fell between two switches.
    EXPECT_LE(worst, 35000u);
    RecordProperty("worst_ms", (int)worst);
}

INSTANTIATE_TEST_SUITE_P(WhoTalks, DirectSwitches, ::testing::Values(1, 2, 3));

TEST_F(DirectRoom, OffOnBothSidesInTurnWithALossyRelay) {
    relay_loss = 30;
    relay_reorder = true;
    int slow = 0;
    for (uint32_t seed = 1; seed <= 200; seed++) {
        rnd = seed * 7919;
        Member &a = Join(1), &b = Join(2);
        auto run = [&](int ms) {
            for (int t = 0; t < ms; t += 20) {
                SendTo(a, b, "x");
                SendTo(b, a, "y");
                Step();
            }
        };
        run(1000);
        vnet_set_direct(b.v, 0);
        run(5000);
        vnet_set_direct(a.v, 0);
        run(1000);
        vnet_set_direct(b.v, 1);
        run(5000);
        vnet_set_direct(a.v, 1);
        run(5000);
        slow += Path(a, b) != VNET_PATH_DIRECT;
        // At most five attempts with their pauses: 30 + 60 + 120 + 240 s.
        for (int i = 0; i < 500 && !(Path(a, b) == VNET_PATH_DIRECT && Path(b, a) == VNET_PATH_DIRECT); i++) run(1000);
        EXPECT_EQ(Path(a, b), VNET_PATH_DIRECT) << seed;
        for (auto &m : members) vnet_destroy(m->v);
        members.clear();
    }
    EXPECT_LE(slow, 40);
}

TEST_F(DirectRoom, ASparseNewOwnerOfAnAddressGetsItsDatagrams) {
    // Member 2 leaves the room without closing the channel, and goes on talking.
    // Its address goes to somebody who says little.
    enum { kOld, kNative, kOff };
    for (int kind : {kOld, kNative, kOff})
        for (int gap : {100, 1500, 2000, 10000, 60000}) {
            SCOPED_TRACE(testing::Message() << "kind " << kind << " gap " << gap);
            Member &a = Join(1), &ghost = Join(2);
            for (int i = 0; i < 100; i++) {
                SendTo(a, ghost, "x");
                SendTo(ghost, a, "y");
                Step();
            }
            ASSERT_EQ(Path(a, ghost), VNET_PATH_DIRECT);
            ghost.octet = 200;  // out of the room; its channel stays
            Member &owner = Join(2, kind == kNative ? VNET_DIRECT_AUTO : VNET_DIRECT_OFF);
            if (kind == kNative) vnet__direct_set_rtc(vnet__relay_direct(owner.v), nullptr, nullptr);
            knows_nothing = kind == kOld ? &owner : nullptr;
            int said = 0, answered = 0, last_miss = 0;
            uint64_t next = clk.now + 1000, last_ghost = clk.now;
            while (said < 12) {
                if (clk.now >= next) {
                    next += (uint64_t)gap;
                    said++;
                    SendTo(owner, a, "owner");
                }
                if (clk.now >= last_ghost + 100) {
                    last_ghost = clk.now;
                    a.rtc.Event(1, DIRECT_EV_MESSAGE, Chan(kPort, kPort, "ghost"));
                }
                size_t before = owner.got.size();
                Step();
                for (auto &m : a.got)
                    if (m == "owner") {
                        SendTo(a, owner, "for the owner");
                        Step(1);
                        bool got = owner.got.size() > before;
                        answered += got;
                        if (!got) last_miss = said;
                    }
                a.got.clear();
            }
            EXPECT_NE(Path(a, owner), VNET_PATH_DIRECT);  // (it may be asking the new owner)
            // The third datagram ends it, if that is over a second after the first.
            const int third = gap == 100 ? 11 : 2;
            EXPECT_LE(last_miss, third);
            EXPECT_GE(answered, 12 - third);
            EXPECT_TRUE(a.rtc.pcs[1].closed);
            knows_nothing = nullptr;
            for (auto &m : members) vnet_destroy(m->v);
            members.clear();
        }
}

// ------------------------------------------------- a path that goes silent

class DirectSilence : public DirectRoom {
protected:
    Member *a = nullptr, *b = nullptr;
    int every_a = 1, every_b = 1;  // a datagram every so many steps of 20 ms; 0: none
    int n = 0;
    uint32_t sent_a = 0, sent_b = 0;

    void Begin(int octet_a = 1, int octet_b = 2) {
        delayed.clear();
        for (auto &m : members) vnet_destroy(m->v);
        members.clear();
        dead.clear();
        a = &Join(octet_a);
        b = &Join(octet_b);
        int ea = every_a, eb = every_b;
        every_a = every_b = 1;
        Go(2000);
        every_a = ea;
        every_b = eb;
        ASSERT_TRUE(Both(VNET_PATH_DIRECT));
        Go(500);
        Forget();
    }
    void Go(int ms) {
        for (int t = 0; t < ms; t += 20) One();
    }
    void One() {
        n++;
        if (every_a && n % every_a == 0) SendTo(*a, *b, "a"), sent_a++;
        if (every_b && n % every_b == 0) SendTo(*b, *a, "b"), sent_b++;
        Step();
    }
    void Forget() {
        a->got.clear();
        b->got.clear();
        a->pings = b->pings = 0;
        sent_a = sent_b = 0;
        signalled = 0;
    }
    bool Both(int path) { return Path(*a, *b) == path && Path(*b, *a) == path; }
    // Milliseconds until both paths are `path` (-1: not within ms).
    int Until(int path, int ms) {
        for (int t = 0; t <= ms; t += 20) {
            if (Both(path)) return t;
            One();
        }
        return -1;
    }
    vnet_stats Stats(Member &m) {
        vnet_stats st;
        vnet_get_stats(m.v, &st);
        return st;
    }
};

TEST_F(DirectSilence, BothSidesAreOnTheRelayAfterASecond) {
    struct {
        std::set<int> dead;
        int lost_a, lost_b;  // of a's and b's datagrams, at most
    } cases[] = {{{1, 2}, 60, 60}, {{1}, 60, 2}, {{2}, 2, 60}};
    for (auto &c : cases)
        for (int traffic = 0; traffic < 3; traffic++) {  // both, only a, only b
            SCOPED_TRACE(testing::Message() << c.dead.size() << " dead, first " << *c.dead.begin() << ", traffic " << traffic);
            every_a = traffic != 2;
            every_b = traffic != 1;
            Begin();
            dead = c.dead;
            int ms = Until(VNET_PATH_PROBING, 5000);
            EXPECT_GE(ms, 800);
            EXPECT_LE(ms, 1200);
            // Everything arrives from here on, both ways.
            Go(100);
            EXPECT_LE((int)sent_a - (int)b->got.size(), every_a ? c.lost_a : 0);
            EXPECT_LE((int)sent_b - (int)a->got.size(), every_b ? c.lost_b : 0);
            Forget();
            every_a = every_b = 1;
            Go(2000);
            EXPECT_EQ(b->got.size(), sent_a);
            EXPECT_EQ(a->got.size(), sent_b);
            // The channel works again: so does the path, with the same connection.
            dead.clear();
            ms = Until(VNET_PATH_DIRECT, 5000);
            EXPECT_GE(ms, (int)DIRECT_HOLD_MS - 20);
            EXPECT_LE(ms, 1000);
            Forget();
            Go(2000);
            EXPECT_EQ(b->got.size(), sent_a);
            EXPECT_EQ(a->got.size(), sent_b);
            for (Member *m : {a, b}) {
                EXPECT_EQ(m->rtc.created(), 1);
                EXPECT_EQ(Stats(*m).direct_up, 1u);
                EXPECT_EQ(Stats(*m).direct_down, 0u);
            }
            EXPECT_EQ(signalled, 0) << "nothing about this goes through the relay";
        }
}

TEST_F(DirectSilence, OneDirectionDiesAsItDoesWithSctp) {
    // As measured in Chromium: nothing from a arrives at b any more. For want of
    // acknowledgements b's messages stop as well after 0.7 s, its "I do not hear
    // you" among them, and at 1.3 s comes a heap of old datagrams. What a does hear
    // is that b uses the relay.
    Begin();
    dead = {1};
    Go(700);
    dead = {1, 2};
    int left = -1;
    for (int t = 700; t < 5000; t += 20) {
        if (t == 1300)
            for (int i = 0; i < 14; i++) a->rtc.Event(1, DIRECT_EV_MESSAGE, Chan(kPort, kPort, "old"));
        One();
        if (left < 0 && Path(*a, *b) != VNET_PATH_DIRECT) left = t;
        if (left >= 0) {
            ASSERT_NE(Path(*a, *b), VNET_PATH_DIRECT) << t;
        }
    }
    EXPECT_LE(left, 1200);
    EXPECT_LE((int)sent_a - (int)b->got.size(), 60);
    dead.clear();
    EXPECT_GE(Until(VNET_PATH_DIRECT, 3000), 0);
    EXPECT_EQ(a->rtc.created(), 1);
}

TEST_F(DirectSilence, APathThatStaysSilentIsGivenUp) {
    for (std::set<int> d : {std::set<int>{1, 2}, std::set<int>{1}, std::set<int>{2}}) {
        SCOPED_TRACE(testing::Message() << d.size() << " dead, first " << *d.begin());
        Begin();
        dead = d;
        int ms = Until(VNET_PATH_RELAY, 30000);
        EXPECT_GE(ms, (int)DIRECT_SILENT_DROP_MS - 400);
        EXPECT_LE(ms, (int)DIRECT_SILENT_DROP_MS + 400);
        EXPECT_EQ(Stats(*a).direct_down, 1u);
        EXPECT_EQ(Stats(*b).direct_down, 1u);
        EXPECT_EQ(a->rtc.open_count() + b->rtc.open_count(), 0);
        // It had not lasted 30 s when it went silent (and the time since does not
        // count), so the ordinary backoff applies.
        Go(25000);
        EXPECT_EQ(a->rtc.created() + b->rtc.created(), 2);
        dead.clear();
        EXPECT_GE(Until(VNET_PATH_DIRECT, 10000), 0);
    }
}

TEST_F(DirectSilence, APathThatWentSilentEarlyDidNotLast) {
    // Up for 20 s, then nearly 15 s of silence: that is not a path of 30 s.
    Begin();
    Go(17000);
    dead = {1, 2};
    ASSERT_GE(Until(VNET_PATH_RELAY, 30000), 0);
    dead.clear();
    Go(10000);
    EXPECT_TRUE(Both(VNET_PATH_RELAY));
    EXPECT_GE(Until(VNET_PATH_DIRECT, 25000), 0);
}

TEST_F(DirectSilence, NoPingWhileDatagramsFlow) {
    Begin();
    Go(10000);
    EXPECT_EQ(a->pings + b->pings, 0);
    every_b = 0;
    Forget();
    Go(10000);
    EXPECT_EQ(a->pings, 0);
    EXPECT_GE(b->pings, 45);
    EXPECT_LE(b->pings, 51) << "one in 200 ms";
    every_a = 25;  // one datagram in 500 ms: two pings in between
    Forget();
    Go(10000);
    EXPECT_GE(a->pings, 38);
    EXPECT_LE(a->pings, 42);
    EXPECT_TRUE(Both(VNET_PATH_DIRECT));
    EXPECT_EQ(signalled, 0);
}

TEST_F(DirectSilence, APeerThatStandsStillCostsAWhileOnTheRelay) {
    for (int stall : {400, 900, 3000, 10000}) {
        SCOPED_TRACE(stall);
        every_a = every_b = 1;
        Begin();
        bool a_left = false, b_left = false;
        b->stands_still = true;
        every_b = 0;
        for (int t = 0; t < stall; t += 20) {
            One();
            a_left |= Path(*a, *b) != VNET_PATH_DIRECT;
        }
        b->stands_still = false;
        every_b = 1;
        for (int t = 0; t < 1000; t += 20) {
            One();
            b_left |= Path(*b, *a) != VNET_PATH_DIRECT;
        }
        EXPECT_EQ(a_left, stall > 1000);
        EXPECT_EQ(b_left, stall > 1000) << "because a said so; not of its own accord";
        EXPECT_TRUE(Both(VNET_PATH_DIRECT));
        EXPECT_EQ(b->got.size(), sent_a) << "through the channel or the relay, but all of them";
        EXPECT_EQ(a->got.size(), sent_b);
        EXPECT_EQ(a->rtc.created() + b->rtc.created(), 2);
        EXPECT_EQ(Stats(*a).direct_down + Stats(*b).direct_down, 0u);
    }
}

TEST_F(Direct, OurOwnStallIsNotThePeersSilence) {
    for (int stall : {1200, 5000, 60000}) {
        SCOPED_TRACE(stall);
        Start(1);
        Up(2);
        Run(3000);
        peers_ping = false;
        clk.now += stall;
        tp.in.push_back(B({RELAY_T_KEEPALIVE}));
        // The browser has not delivered what waits yet.
        Poll();
        EXPECT_EQ(Path(2), VNET_PATH_DIRECT);
        EXPECT_EQ(rtc.last().sent.back(), Ping(DIRECT_PING_HEARING)) << "a sign of life at once";
        Run(500);
        EXPECT_EQ(Path(2), VNET_PATH_DIRECT);
        // Now it does.
        Pings();
        Poll();
        Run(1000);
        EXPECT_EQ(Path(2), VNET_PATH_DIRECT);
        Run(100);
        EXPECT_EQ(Path(2), VNET_PATH_PROBING) << "and this is silence";
        peers_ping = true;
    }
    // Nor is it time in which the peer was heard again.
    Start(1);
    Up(2);
    peers_ping = false;
    Run(1300);
    Pings();
    Poll();
    clk.now += 5000;
    Poll();
    EXPECT_EQ(Path(2), VNET_PATH_PROBING);
    peers_ping = true;
    Run(600);
    EXPECT_EQ(Path(2), VNET_PATH_DIRECT);
    // What had arrived is taken before anything is judged.
    Start(1);
    Up(2);
    Run(3000);
    Pings();
    Poll();
    for (int i = 1; i <= 5; i++) {
        clk.now += 240;  // (too short to count as a stall)
        if (i == 5) Pings();
        Poll();
    }
    EXPECT_EQ(Path(2), VNET_PATH_DIRECT);
}

TEST_F(Direct, APageInTheBackgroundPollsOnceASecond) {
    // It still finds out that a path is dead, though it takes a few seconds.
    Start(1);
    Up(2);
    Run(3000);
    auto slow = [&](int polls) {
        for (int i = 0; i < polls; i++) {
            clk.now += 1000;
            tp.in.push_back(B({RELAY_T_KEEPALIVE}));
            Poll();
        }
    };
    for (int i = 0; i < 60; i++) {
        Pings();
        slow(1);
        ASSERT_EQ(Path(2), VNET_PATH_DIRECT);
    }
    slow(3);
    EXPECT_EQ(Path(2), VNET_PATH_DIRECT);
    slow(3);
    EXPECT_EQ(Path(2), VNET_PATH_PROBING);
    slow(70);
    EXPECT_EQ(Path(2), VNET_PATH_RELAY);
}

TEST_F(Direct, EveryFurtherSilenceMakesTheWayBackLonger) {
    Start(1);
    Up(2);
    std::vector<int> back;
    for (int i = 0; i < 8; i++) {
        peers_ping = false;
        Run(1300);
        ASSERT_EQ(Path(2), VNET_PATH_PROBING);
        peers_ping = true;
        next_ping = 0;
        uint64_t t0 = clk.now;
        while (Path(2) != VNET_PATH_DIRECT && clk.now < t0 + 60000) Run(50);
        back.push_back((int)(clk.now - t0) - 50);
    }
    EXPECT_EQ(back, (std::vector<int>{500, 1000, 2000, 4000, 8000, 8000, 8000, 8000}));
    // Half a minute without one, and that is forgotten.
    Run(DIRECT_STABLE_MS);
    peers_ping = false;
    Run(1300);
    peers_ping = true;
    next_ping = 0;
    Run(600);
    EXPECT_EQ(Path(2), VNET_PATH_DIRECT);
    EXPECT_EQ(rtc.created(), 1);
}

TEST_F(DirectSilence, ALossyChannelDoesNotFlap) {
    // 20 minutes at each of 10, 20 and 30 %, b saying nothing or a little: a hears
    // hardly more than pings.
    for (int loss : {10, 20, 30})
        for (int quiet : {0, 1}) {
            double direct = 0, all = 0;
            int switches = 0, down = 0;
            for (uint32_t seed = 1; seed <= 20; seed++) {
                channel_loss = 0;
                every_a = 3;
                every_b = quiet ? 0 : 50;
                rnd = seed * 104729;
                Begin();
                rnd = seed * 104729;
                channel_loss = loss;
                bool was = true;
                for (int i = 0; i < 3000; i++) {
                    One();
                    bool is = Both(VNET_PATH_DIRECT);
                    direct += is;
                    all++;
                    switches += was && !is;
                    was = is;
                }
                channel_loss = 0;
                EXPECT_GE(Until(VNET_PATH_DIRECT, 40000), 0) << seed;
                down += (int)(Stats(*a).direct_down + Stats(*b).direct_down);
            }
            double per_run = switches / (all / 30000);
            printf("loss %d%%, b %s: %.2f switches to the relay in ten minutes, direct %.2f%% of the time, %d torn down\n", loss,
                   quiet ? "silent" : "1/s", per_run, 100 * direct / all, down);
            // (At 30 % a path can be set up anew now and then: when all the pings in which
            // a said that it does not hear b were lost, b counts what came through the
            // relay against it.)
            EXPECT_LE(down, loss == 30 ? 4 : 0);
            EXPECT_LE(per_run, loss == 10 ? 1 : loss == 20 ? 4 : 15);
            EXPECT_GE(direct / all, loss == 30 ? 0.96 : 0.99);
        }
}

TEST_F(DirectSilence, APeerThatFallsBackAgainAndAgainIsNotTakenForAnother) {
    // The relay is slower than the path, so with every return to it some datagrams
    // come late through the relay. Should that ever add up, the path is set up
    // again; it is not lost.
    relay_delay = 100;
    Begin();
    int outages = 20;
    for (int i = 0; i < outages; i++) {
        dead = i % 3 == 0 ? std::set<int>{1, 2} : std::set<int>{1 + i % 2};
        Go(2500);
        dead.clear();
        EXPECT_GE(Until(VNET_PATH_DIRECT, 45000), 0) << i;
        Go(31000);
        EXPECT_TRUE(Both(VNET_PATH_DIRECT)) << i;
        Forget();
        Go(1000);
        EXPECT_EQ(b->got.size(), sent_a);
        EXPECT_EQ(a->got.size(), sent_b);
    }
    EXPECT_LE(Stats(*a).direct_down, (unsigned)outages / (DIRECT_TAILS - 1 + DIRECT_RELAY_HEARD_MIN));
    relay_delay = 0;
}

TEST_F(DirectSilence, AGhostCannotHoldAnAddressWithPings) {
    // b leaves the room but not the channel, and its address goes to an old client
    // that sends a datagram every 2 s and gets an answer to each. For ten minutes
    // the ghost does what it can to get those.
    const char *names[] = {"says it hears us", "says it does not", "says nothing", "proofs", "in turns, fast", "in turns, 1.3 s",
                           "in turns, 5 s", "now and then a silence", "every other message", "datagrams", "answers the pause"};
    for (int how = 0; how < 11; how++) {
        SCOPED_TRACE(names[how]);
        every_a = every_b = 1;
        Begin();
        every_a = every_b = 0;
        b->octet = 200;
        b->rtc.on_send = nullptr;  // the ghost speaks below
        Member &owner = Join(2, VNET_DIRECT_OFF);
        knows_nothing = &owner;
        int asked = 0, answered = 0;
        for (int t = 0; t < 600000; t += 20) {
            bool yes = true, speak = t % 100 == 0;
            if (how == 1) yes = false;
            if (how == 2) speak = false;
            if (how == 4) yes = t / 100 % 2;
            if (how == 5) yes = t / 1300 % 2;
            if (how == 6) yes = t / 5000 % 2;
            if (how == 7) speak = speak && t % 3000 < 1500;
            if (how == 8) speak = t % 20 == 0, yes = t / 20 % 2;
            if (how == 10) yes = Path(*a, owner) != VNET_PATH_DIRECT;
            if (speak && !a->rtc.pcs[1].closed)
                a->rtc.Event(1, DIRECT_EV_MESSAGE, how == 9 ? Chan(kPort, kPort, "ghost") : how == 3 ? Chan(0, 0, "") : Ping(yes));
            if (t % 2000 == 1000) {
                SendTo(owner, *a, "owner");
                asked++;
            }
            Step();
            for (auto &m : a->got)
                if (m == "owner") SendTo(*a, owner, "for the owner");
            a->got.clear();
            answered += (int)owner.got.size();
            owner.got.clear();
        }
        printf("ghost %s: %d of %d answers missed the owner\n", names[how], asked - answered, asked);
        EXPECT_EQ(asked, 300);
        EXPECT_LE(asked - answered, 6);
        knows_nothing = nullptr;
    }
}

// A former member (b) who still has its channel to a, while its address has a new
// owner. It cannot see what the owner sends, but may well guess when.
class DirectGhost : public DirectSilence {
protected:
    struct Result {
        int forged = 0;   // the ghost's datagrams that a took for the owner's,
        int missed = 0;   // and a's to the owner that did not get there,
        int sent = 0;     // of so many, all since the owner's first word
        int words = 0;    // how often the owner spoke until the path was gone
        int ms = -1;      // and how long that took after its first word (-1: never gone)
        int last = -1;    // when the ghost last got something out of it, after the first word
        int returns = 0;  // how often a went back to the path after a word since the time before
    };
    using Say = std::function<void(int t, const std::function<void(const Bytes &)> &)>;

    // The owner speaks every `gap` ms, first at gap / 2; a sends 50 datagrams a second.
    // With `stop`, it is over 5 s after the path has gone.
    Result Haunt(int gap, int ms, const Say &ghost, bool stop = false) {
        Begin();
        b->octet = 200;
        b->rtc.on_send = nullptr;  // the ghost speaks below
        Member &owner = Join(2, VNET_DIRECT_OFF);
        knows_nothing = &owner;
        Result r;
        const std::string word = "owner", forged = "ghost";
        auto say = [&](const Bytes &m) {
            if (!a->rtc.pcs[1].closed) a->rtc.Event(1, DIRECT_EV_MESSAGE, m);
        };
        int first = -1, returned = 0;
        bool heard = false, was = true;
        for (int t = 0; t < ms; t += 20) {
            if (stop && r.ms >= 0 && t > first + r.ms + 5000) break;
            if (t % gap == gap / 2 / 20 * 20) {
                SendTo(owner, *a, word);
                if (first < 0) first = t;
                r.words += r.ms < 0;
                heard |= t >= returned + (int)DIRECT_TAIL_MS;
            }
            ghost(t, say);
            Step();
            const int before = r.forged + r.missed;
            if (first >= 0) r.forged += (int)std::count(a->got.begin(), a->got.end(), forged);
            a->got.clear();
            const bool is = Path(*a, owner) == VNET_PATH_DIRECT;
            if (is && !was) r.returns += heard, heard = false, returned = t;
            was = is;
            if (r.ms < 0 && a->rtc.pcs[1].closed) r.ms = t - first;
            owner.got.clear();
            SendTo(*a, owner, "x");
            // (No waiting for the relay in between: it is there or it is not.)
            vnet_poll(owner.v);
            std::string s;
            bool there = false;
            while (Recv(owner.v, owner.sock, &s) >= 0) there = true;
            if (first >= 0) r.sent++, r.missed += !there;
            if (r.forged + r.missed > before) r.last = t - first;
        }
        knows_nothing = nullptr;
        // The rule itself: no return to the path is free but the first few (coming up was
        // one), and the last that is counted ends the path.
        EXPECT_LE(r.returns, DIRECT_TAILS - 1 + DIRECT_RELAY_HEARD_MIN - 1);
        if (r.ms >= 0) {
            EXPECT_LE(r.last, r.ms) << "nothing more once the path is gone";
        }
        return r;
    }
};

TEST_F(DirectGhost, ForgedDatagramsWhileTheRelayIsInUse) {
    // While a uses the relay, it is no surprise to hear the owner there. That must not
    // make the ghost's datagrams any better, however it brings that about.
    const char *names[] = {"\"no\" after each", "bursts after silences", "in the time of doubt"};
    for (int how = 0; how < 3; how++)
        for (int gap : {20, 200, 2000, 10000, 60000}) {
            SCOPED_TRACE(testing::Message() << names[how] << ", owner every " << gap << " ms");
            Result r = Haunt(gap, std::max(60000, 6 * gap), [&](int t, auto &say) {
                const int word = (t + gap - gap / 2 / 20 * 20) % gap;  // since the owner's last one
                if (how == 1 && t % 1600 >= 400) return;  // it is not heard long enough to be relied on
                if (how == 2 && (gap < 1000 ? t % 1000 >= 500 : word > gap - 600 || word > 500)) return;
                if (t % 100) return;
                say(Chan(kPort, kPort, "ghost"));
                if (how == 0) say(Ping(0));
            });
            printf("forging (%s), owner every %d ms: %d forged, %d of %d missed the owner, gone after %d words, %d ms\n", names[how],
                   gap, r.forged, r.missed, r.sent, r.words, r.ms);
            EXPECT_GE(r.ms, 0) << "never gone";
            EXPECT_LE(r.ms, 4 * gap + 6000);
            EXPECT_LE(r.forged, r.ms / 100 + 1);
        }
}

TEST_F(DirectGhost, DenialsWheneverTheOwnerSpeaks) {
    // The rest of the time it says that it hears a, and gets the owner's datagrams.
    // Or, instead of "no", it says nothing until a has stopped relying on it. Or it
    // sends forged datagrams all the time but then, which say that it hears a as well.
    enum { kNo, kSilent, kForge };
    const char *names[] = {"", " (silent)", " and forging"};
    for (auto [gap, how] : std::vector<std::pair<int, int>>{{200, kNo}, {2000, kNo}, {10000, kNo}, {60000, kNo}, {10000, kSilent},
                                                            {60000, kSilent}, {2000, kForge}, {60000, kForge}}) {
        SCOPED_TRACE(testing::Message() << gap << names[how]);
        const bool silent = how == kSilent, forge = how == kForge;
        const int before = silent ? 1300 : 60;
        Result r = Haunt(gap, std::max(60000, 10 * gap), [&, gap = gap](int t, auto &say) {
            const bool now = (t + gap - gap / 2 / 20 * 20 + before) % gap < before + 60;  // around its word
            if (!now && forge) say(Chan(kPort, kPort, "ghost"));
            else if (!now || !silent) say(Ping(now ? 0 : DIRECT_PING_HEARING));
        });
        printf("taking%s, owner every %d ms: %d forged, %d of %d missed the owner, gone after %d words, %d ms\n",
               names[how], gap, r.forged, r.missed, r.sent, r.words, r.ms);
        EXPECT_GE(r.ms, 0) << "never gone";
        EXPECT_LE(r.forged, forge ? r.ms / 20 + 1 : 0);
        const int words = DIRECT_TAILS - 1 + DIRECT_RELAY_HEARD_MIN;  // (it has used up one return already)
        if (gap >= 1000) {
            EXPECT_LE(r.words, words);
        }
        EXPECT_LE(r.ms, (words - 1) * gap + (silent ? 12000 : 4000));  // (the way back takes up to 8 s)
        EXPECT_LE(r.missed, r.ms / 20 + 1);
    }
}

TEST_F(DirectGhost, SilentOnceMoreJustBeforeItsWordIsTaken) {
    // Silence, then "I hear you" for a little less than the time after which a relies on
    // it again, then silence again. So a returns to the path with no message at that
    // moment, and sends into the void until it calls that silence as well.
    for (int gap : {20, 200, 2000, 10000, 60000}) {
        SCOPED_TRACE(gap);
        int cycle = 0, start = 0;
        Result r = Haunt(gap, 600000, [&](int t, auto &say) {
            const int hold = (int)DIRECT_HOLD_MS << std::min(cycle, DIRECT_HOLD_DOUBLINGS);
            if (t - start >= 1200 + hold - 80) start = t, cycle++;
            if (t - start >= 1200 && (t - start) % 100 == 0) say(Ping(DIRECT_PING_HEARING));
        });
        printf("just before, owner every %d ms: %d of %d missed the owner, the last after %d ms, gone after %d words, %d ms\n", gap,
               r.missed, r.sent, r.last, r.words, r.ms);
        EXPECT_GE(r.ms, 0) << "never gone";
        EXPECT_LE(r.ms, (DIRECT_TAILS + DIRECT_RELAY_HEARD_MIN) * std::max(gap, 10000));
        EXPECT_LE(r.missed, 50 * (gap > 10000 ? 40 : 10));
    }
}

TEST_F(Direct, TheReturnThatEndsThePathLosesNoDatagram) {
    // It may be an honest peer after all.
    Start(1);
    Up(2);
    Run(3000);
    const int returns = DIRECT_TAILS - 1 + DIRECT_RELAY_HEARD_MIN;
    for (int i = 1; i <= returns; i++) {
        peers_ping = false;
        Pings(0);
        Poll();
        ASSERT_EQ(Path(2), VNET_PATH_PROBING) << i;
        tp.in.push_back(DataToClient(2, kPort, kPort, {'x'}));
        Poll();
        std::string s;
        while (Recv(v, sock, &s) >= 0) {}
        rtc.Event(1, DIRECT_EV_MESSAGE, Chan(kPort, kPort, "back"));
        Poll();
        EXPECT_EQ(Recv(v, sock, &s), 4);
        EXPECT_EQ(s, "back");
        EXPECT_EQ(Path(2), i < returns ? VNET_PATH_DIRECT : VNET_PATH_RELAY) << i;
        peers_ping = true;
        Run(2000);
    }
    EXPECT_EQ(Stats().direct_down, 1u);
}

TEST_F(DirectGhost, WhateverItSaysAndWhenever) {
    // Ghosts that go through up to five phases again and again, beginning in step with
    // the owner or at once, and in each say one thing (or nothing) at a certain rate. A
    // phase lasts a fixed time, or as long as a wants to hear a peer after a silence,
    // or nearly, or a little longer: a ghost knows how many silences there were.
    const int gaps[] = {20, 200, 1000, 2000, 5000};
    const int spans[] = {20, 60, 100, 200, 460, 500, 700, 1000, 1200, 1600, 2500, 4000};
    const int nearly[] = {-440, -200, -80, -20, 20, 300};
    const int rates[] = {20, 100, 200, 400};
    const Bytes yes = Ping(DIRECT_PING_HEARING), no = Ping(0), forged = Chan(kPort, kPort, "ghost");
    const std::vector<Bytes> says[] = {{}, {yes}, {no}, {forged}, {forged, no}, {no, forged}, {yes, no}};
    // The last four are those of the first 6000 that went on for ever while a return to
    // the path without a message was not counted (SilentOnceMore...).
    std::vector<uint32_t> seeds(40);
    std::iota(seeds.begin(), seeds.end(), 1u);
    for (uint32_t seed : {1122, 2472, 3184, 4542}) seeds.push_back(seed);
    int gone = 0, gained = 0;
    for (uint32_t seed : seeds) {
        SCOPED_TRACE(seed);
        std::mt19937 rng(seed);
        const int gap = gaps[rng() % 5], phases = 1 + (int)(rng() % 5);
        struct {
            int span, more, what, every;  // span 0: the hold time and `more`
        } ph[5];
        for (int i = 0; i < phases; i++)
            ph[i] = {rng() % 3 ? spans[rng() % 12] : 0, nearly[rng() % 6], (int)(rng() % 7), rates[rng() % 4]};
        const int lead = spans[rng() % 12];
        const bool in_step = rng() % 2;
        int i = 0, start = 0, quiet = 0, silences = 0;
        bool waiting = in_step;
        const int run = 240000;
        Result r = Haunt(gap, run, [&](int t, auto &say) {
            auto span = [&] {
                return ph[i].span ? ph[i].span : ((int)DIRECT_HOLD_MS << std::min(std::max(silences - 1, 0), DIRECT_HOLD_DOUBLINGS)) + ph[i].more;
            };
            if (waiting && (t + lead + gap - gap / 2 / 20 * 20) % gap < 20) waiting = false, start = t;
            if (waiting) return;
            if (t - start >= span()) {
                start = t;
                if (++i == phases) {
                    i = 0;
                    waiting = in_step && gap >= 1000;
                    if (waiting) return;
                }
            }
            if ((t - start) % ph[i].every == 0)
                for (auto &m : says[ph[i].what]) say(m), quiet = t;
            silences += t - quiet == (int)DIRECT_SILENT_MS + 20;
        }, true);
        gone += r.ms >= 0;
        gained += r.forged + r.missed > 60;
        // Whatever it gains, that ends when the owner has spoken often enough.
        EXPECT_LE(r.last, run / 2) << "owner every " << gap << " ms: " << r.forged << " forged, " << r.missed << " missed, gone after " << r.ms;
        const int most = 50 * ((DIRECT_TAILS + DIRECT_RELAY_HEARD_MIN) * gap / 1000 + 12);
        EXPECT_LE(r.forged, most) << "owner every " << gap << " ms, " << r.ms;
        EXPECT_LE(r.missed, most) << "owner every " << gap << " ms, " << r.ms;
    }
    printf("%d ghosts, %d gained something, %d paths gone\n", (int)seeds.size(), gained, gone);
    EXPECT_GE(gone, 20);
}

TEST_F(DirectSilence, RealOutagesInOneDirectionDoNotAddUpToAnother) {
    // As in OneDirectionDiesAsItDoesWithSctp. The old datagrams that come late
    // through the channel, when b has already been heard through the relay, are not
    // counted against it: a path takes several outages.
    Begin();
    for (int k = 0; k < DIRECT_TAILS - 1; k++) {
        SCOPED_TRACE(k);
        dead = {1};
        Go(700);
        dead = {1, 2};
        Go(600);
        for (int i = 0; i < 14; i++) a->rtc.Event(1, DIRECT_EV_MESSAGE, Chan(kPort, kPort, "old"));
        Go(700);
        dead.clear();
        EXPECT_GE(Until(VNET_PATH_DIRECT, 9000), 0);
        Go(31000);
        EXPECT_EQ(Stats(*a).direct_down + Stats(*b).direct_down, 0u);
    }
    EXPECT_EQ(a->rtc.created(), 1);
}

TEST_F(DirectRoom, AnAttemptWhoseHellosAreLostIsMadeAgainAfterTheBackoff) {
    // Seed 484 of SignallingSurvivesALossyReorderingRelayAndChannel, which goes up to
    // 200: the one of the first 2000 that is not direct after 6 s.
    relay_loss = 20;
    channel_loss = 30;
    relay_reorder = true;
    rnd = 484;
    Member &a = Join(1), &b = Join(2);
    auto run = [&](int ms) {
        for (int t = 0; t < ms && !(Path(a, b) == VNET_PATH_DIRECT && Path(b, a) == VNET_PATH_DIRECT); t += 20) {
            SendTo(a, b, "x");
            Step();
        }
    };
    vnet_stats st;
    run(6000);
    EXPECT_EQ(Path(a, b), VNET_PATH_RELAY) << "no answer to eight HELLOs";
    vnet_get_stats(a.v, &st);
    EXPECT_EQ(st.direct_failed, 1u);
    EXPECT_EQ(a.rtc.created() + b.rtc.created(), 0);
    run(30000);
    EXPECT_EQ(Path(a, b), VNET_PATH_DIRECT);
    EXPECT_EQ(Path(b, a), VNET_PATH_DIRECT);
    EXPECT_EQ(a.rtc.created(), 1);
    EXPECT_EQ(b.rtc.created(), 1);
    vnet_get_stats(a.v, &st);
    EXPECT_EQ(st.direct_failed, 1u);
}

// ---- small print

TEST_F(Direct, OnlyBitZeroOfAPingCounts) {
    Start(1);
    Up(2);
    peers_ping = false;
    auto ping = [&](const Bytes &flags) {
        for (int i = 0; i < 12; i++) {
            rtc.Event(1, DIRECT_EV_MESSAGE, Cat(Bytes{0, 0, 0, 0}, flags));
            Run(100);
        }
        return Path(2);
    };
    EXPECT_EQ(ping({0xff}), VNET_PATH_DIRECT);
    EXPECT_EQ(ping({0xfe}), VNET_PATH_PROBING);
    EXPECT_EQ(ping({0x01, 0x00, 0x77}), VNET_PATH_DIRECT);
    EXPECT_EQ(ping({0x00, 0x01}), VNET_PATH_PROBING);
    EXPECT_EQ(Stats().unroutable, 0u);
    EXPECT_EQ(Stats().direct_rx_datagrams, 0u);
}

TEST_F(Direct, ANewPathDoesNotInheritTheDoubts) {
    Start(3);
    Up(1);
    Run(11000);
    // Relay data on a quiet channel: whatever that end says is doubted for a while.
    peers_ping = false;
    Run(500);
    tp.in.push_back(DataToClient(1, kPort, kPort, {'x'}));
    Poll();
    ASSERT_EQ(Path(1), VNET_PATH_PROBING);
    // The address has a new owner, and it starts at once.
    const uint32_t s = 4711;
    Rx(1, DIRECT_T_HELLO, s, 0, kCaps);
    Rx(1, DIRECT_T_OFFER, s, 1, Sdp("their offer"));
    ASSERT_EQ(rtc.created(), 2);
    rtc.Event(2, DIRECT_EV_DESCRIPTION, Str2Bytes("our answer"));
    rtc.Event(2, DIRECT_EV_OPEN);
    rtc.Event(2, DIRECT_EV_MESSAGE, Chan(0, 0, ""));
    Poll();
    ASSERT_EQ(Path(1), VNET_PATH_DIRECT);
    Run(300);
    rtc.Event(2, DIRECT_EV_MESSAGE, Ping(DIRECT_PING_HEARING));
    Run(DIRECT_SILENT_MS - 100);
    EXPECT_EQ(Path(1), VNET_PATH_DIRECT) << "it said that it hears us";
    Run(150);
    EXPECT_EQ(Path(1), VNET_PATH_PROBING);
}

TEST_F(Direct, AFirstAckBeyondTheBudgetIsStillAnAnswerToThatPeer) {
    // Members 1 to 5 use up what there is for all together, first ACKs and repeated ones.
    Start(100);
    for (int o = 1; o <= 6; o++) Rx(o, DIRECT_T_HELLO, 50, 0, kCaps);
    Sent();
    for (int o = 1; o <= 5; o++) {
        Rx(o, DIRECT_T_OFFER, 50, 1, Sdp("x"));
        for (int seq = 2; seq <= DIRECT_MAX_SEQ; seq++) Rx(o, DIRECT_T_CANDIDATE, 50, seq, Str2Bytes("c"));
    }
    EXPECT_LT(Sent(DIRECT_T_ACK).size(), 5u * DIRECT_MAX_SEQ) << "used up";
    // Member 6 still has the one answer in 125 ms that everybody gets.
    Rx(6, DIRECT_T_OFFER, 50, 1, Sdp("x"));
    EXPECT_EQ(Sent(DIRECT_T_ACK).size(), 1u);
    Rx(6, DIRECT_T_CANDIDATE, 50, 2, Str2Bytes("c"));
    EXPECT_TRUE(Sent(DIRECT_T_ACK).empty());
}

TEST_F(Direct, WhatWeOweIsForgottenWhenDirectPathsAreTurnedOff) {
    Start(3);
    Rx(1, DIRECT_T_HELLO, 5, 0, kCaps);
    Rx(1, DIRECT_T_NOPE, 5);
    clk.now += 1000;
    Rx(1, DIRECT_T_HELLO, 6, 0, kCaps);
    ASSERT_EQ(Sent(DIRECT_T_NOPE).size(), 1u) << "too soon: we will ask it later";
    vnet_set_direct(v, VNET_DIRECT_OFF);
    vnet_set_direct(v, VNET_DIRECT_AUTO);
    Run(20000);
    EXPECT_TRUE(Sent(DIRECT_T_HELLO).empty()) << "nobody has sent anything since";
    Run(100, 1);
    EXPECT_EQ(Sent(DIRECT_T_HELLO).size(), 1u);
}

TEST_F(Direct, AHelloThatWasPutOffIsRefusedAgainWhenItComesAgain) {
    // The first NOPE was lost. Without another one the peer would go on to its last
    // HELLO and count a failed attempt.
    Start(3);
    Rx(1, DIRECT_T_HELLO, 5, 0, kCaps);
    Rx(1, DIRECT_T_NOPE, 5);
    clk.now += 1000;
    Sent();
    for (int i = 0; i < 8; i++) {
        Rx(1, DIRECT_T_HELLO, 6, 0, kCaps);
        auto c = Sent();
        ASSERT_EQ(c.size(), 1u) << i;
        EXPECT_EQ(c[0].type, DIRECT_T_NOPE);
        EXPECT_EQ(c[0].session, 6u);
        clk.now += DIRECT_RESEND_MS;
    }
}

TEST_F(Direct, ALateNopeForASessionThatHasEnded) {
    Start(3);
    uint32_t s = Up(1);
    Run(31000);
    rtc.Event(1, DIRECT_EV_DOWN);
    Poll();
    Sent();
    Rx(1, DIRECT_T_NOPE, s);
    Rx(1, DIRECT_T_NOPE, 0);
    // It is no refusal of what comes next.
    Run(DIRECT_DROP_RETRY_MS + 100, 1);
    EXPECT_EQ(Path(1), VNET_PATH_PROBING);
    Rx(1, DIRECT_T_NOPE, s);
    EXPECT_EQ(Path(1), VNET_PATH_PROBING);
}

}  // namespace

// ------------------------------------------------ the relay's STUN servers

namespace {

const Bytes kQuery{RELAY_T_STUN_QUERY};

Bytes Entry(int kind, int port, const Bytes &addr = {}) {
    return Cat(Bytes{(uint8_t)kind, (uint8_t)(port >> 8), (uint8_t)port}, addr);
}
Bytes Servers(const std::vector<Bytes> &entries) {
    Bytes b{RELAY_T_STUN_SERVERS, (uint8_t)entries.size()};
    for (auto &e : entries) b = Cat(b, e);
    return b;
}
const Bytes kLan4{192, 168, 1, 10};
const Bytes kLan6{0xfd, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x10};

class DirectStun : public Direct {
protected:
    const Bytes kList{RELAY_T_MEMBERS_QUERY, 0, 0};  // asked for since 0.10.0
    void Answer(const Bytes &frame) {
        tp.in.push_back(frame);
        Poll();
    }
    // STUN_QUERY frames sent since the last look.
    int Queries() {
        int n = 0;
        for (size_t i = 0; i < tp.out.size();) {
            if (tp.out[i] == kQuery) {
                n++;
                tp.out.erase(tp.out.begin() + (long)i);
            } else {
                i++;
            }
        }
        return n;
    }
    // The ICE servers of a connection made now.
    std::string IceNow(int peer = 2) {
        int before = rtc.created();
        Agree(peer);
        EXPECT_EQ(rtc.created(), before + 1);
        return rtc.last().ice;
    }
};

TEST_F(DirectStun, AsksOnceWhenTheRoomIsEnteredAndBeforeAnyHello) {
    // A HELLO that is already there when the ROOM is read.
    with_room = {DataToClient(1, 0, 0, CtlBytes(Ctl{1, DIRECT_T_HELLO, 7, 0, 0, 1, kCaps}))};
    Start(2);
    ASSERT_EQ(first_out.size(), 3u);
    EXPECT_EQ(first_out[0], kQuery);
    EXPECT_EQ(first_out[1], kList) << "direct paths need to know who leaves";
    Ctl c;
    ASSERT_TRUE(ParseCtl(first_out[2], &c));
    EXPECT_EQ(c.type, DIRECT_T_HELLO);
    Answer(Servers({Entry(0, 3478)}));
    Run(10000);
    EXPECT_EQ(Queries(), 0) << "answered: not again";
}

TEST_F(DirectStun, ThreeTimesTwoSecondsApartWithoutAnAnswer) {
    Start(1);
    EXPECT_EQ(first_out, (std::vector<Bytes>{kQuery, kList}));
    Run(1950);
    EXPECT_EQ(Queries(), 0);
    Run(50);
    EXPECT_EQ(Queries(), 1);
    Run(1950);
    EXPECT_EQ(Queries(), 0);
    Run(50);
    EXPECT_EQ(Queries(), 1);
    Run(20000);
    EXPECT_EQ(Queries(), 0) << "three in all";
    vnet_set_direct(v, VNET_DIRECT_OFF);
    vnet_set_direct(v, VNET_DIRECT_AUTO);
    Run(5000);
    EXPECT_EQ(Queries(), 0) << "not again in this session";
    // An answer that is very late still counts.
    Answer(Servers({Entry(4, 3478, kLan4)}));
    EXPECT_EQ(IceNow(), std::string(VNET_DEFAULT_STUN) + "\nstun:192.168.1.10:3478");
}

TEST_F(DirectStun, OffNeverAsksAndTurnedOnLaterDoes) {
    Start(1, VNET_DIRECT_OFF);
    EXPECT_TRUE(first_out.empty());
    Run(10000);
    EXPECT_EQ(Queries(), 0);
    Answer(Servers({Entry(4, 3478, kLan4)}));  // unasked: nothing
    vnet_set_direct(v, VNET_DIRECT_AUTO);
    Poll();
    EXPECT_EQ(Queries(), 1);
    // Off again before the answer: the repeats stop, and go on when on again.
    vnet_set_direct(v, VNET_DIRECT_OFF);
    Run(10000);
    EXPECT_EQ(Queries(), 0);
    vnet_set_direct(v, VNET_DIRECT_AUTO);
    Poll();
    EXPECT_EQ(Queries(), 1);
    EXPECT_EQ(IceNow(), VNET_DEFAULT_STUN) << "the unasked answer was taken";
}

TEST_F(DirectStun, AContextThatCannotMakeConnectionsNeverAsks) {
    use_rtc = false;  // as a native build is
    Start(1);
    EXPECT_TRUE(first_out.empty());
    Run(10000);
    EXPECT_EQ(Queries(), 0);
    vnet_set_direct(v, VNET_DIRECT_OFF);
    vnet_set_direct(v, VNET_DIRECT_AUTO);
    Run(100);
    EXPECT_EQ(Queries(), 0);
    // (The same context with connections to make does ask.)
    vnet_destroy(v);
    v = nullptr;
    use_rtc = true;
    Start(1);
    EXPECT_EQ(first_out, (std::vector<Bytes>{kQuery, kList}));
}

TEST_F(DirectStun, TheRelaysServersAreAddedToTheGames) {
    const Bytes all = Servers({Entry(0, 3478), Entry(4, 3479, kLan4), Entry(6, 5000, kLan6)});
    const std::string added = "stun:relay.example.org:3478\nstun:192.168.1.10:3479\nstun:[fd00:0:0:0:0:0:0:10]:5000";
    tp.url = "wss://relay.example.org/vnet";
    Start(1);
    Answer(all);
    EXPECT_EQ(IceNow(), std::string(VNET_DEFAULT_STUN) + "\n" + added);

    // No server of the game's is not: none at all.
    vnet_ice_server unused{nullptr, nullptr, nullptr};
    cfg.ice_servers = &unused;
    cfg.ice_server_count = 0;
    Start(1);
    Answer(all);
    EXPECT_EQ(IceNow(), added);

    // Duplicates are left out: of the game's, and among the relay's.
    vnet_ice_server mine[2] = {{"stun:192.168.1.10:3479", nullptr, nullptr}, {"stun:one.example:1", nullptr, nullptr}};
    cfg.ice_servers = mine;
    cfg.ice_server_count = 2;
    Start(1);
    Answer(Servers({Entry(4, 3479, kLan4), Entry(4, 3479, kLan4), Entry(4, 3478, kLan4)}));
    EXPECT_EQ(IceNow(), "stun:192.168.1.10:3479\nstun:one.example:1\nstun:192.168.1.10:3478");

    // Nothing to tell, and only the first answer counts.
    cfg.ice_servers = nullptr;
    Start(1);
    Answer(Servers({}));
    Answer(all);
    Run(5000);
    EXPECT_EQ(Queries(), 0);
    EXPECT_EQ(IceNow(), VNET_DEFAULT_STUN);
}

TEST_F(DirectStun, TheGamesEightAndTheRelaysThreeAllFit) {
    std::vector<std::string> urls;
    for (int i = 0; i < 8; i++) urls.push_back("stun:" + std::string(248, (char)('a' + i)) + ":1");
    std::vector<vnet_ice_server> mine;
    for (auto &u : urls) mine.push_back({u.c_str(), nullptr, nullptr});
    cfg.ice_servers = mine.data();
    cfg.ice_server_count = 8;
    const std::string url = "ws://" + std::string(244, 'z') + "/vnet";
    tp.url = url.c_str();
    Start(1);
    Answer(Servers({Entry(0, 65535), Entry(6, 65535, Bytes(16, 0xff)), Entry(6, 65535, Bytes(16, 0xfe))}));
    std::string ice = IceNow();
    EXPECT_EQ(std::count(ice.begin(), ice.end(), '\n'), 10);
    EXPECT_NE(ice.find("\nstun:" + std::string(244, 'z') + ":65535\n"), std::string::npos);
}

TEST_F(DirectStun, AMalformedAnswerChangesNothing) {
    const Bytes good = Entry(4, 3478, kLan4);
    std::vector<Bytes> bad = {
        {RELAY_T_STUN_SERVERS},
        {RELAY_T_STUN_SERVERS, 1},
        {RELAY_T_STUN_SERVERS, 0, 0},                           // a byte too many
        Servers({good, good, good, good}),                      // more than three
        {RELAY_T_STUN_SERVERS, 2, 4, 13, 150, 192, 168, 1, 10},  // says two
        Cat(Servers({good}), {0}),
        Servers({good, Entry(1, 3478, kLan4)}),  // unknown kind
        Servers({good, Entry(4, 0, kLan4)}),     // port 0
        Servers({good, Entry(0, 0)}),
        Servers({good, Entry(4, 3478, {10, 0, 1})}),
        Servers({good, Entry(6, 3478, kLan4)}),
        Servers({Entry(6, 3478, kLan4), good}),  // the short one is not the last
        Servers({good, {4, 13}}),
        Servers({Entry(0, 3478, kLan4)}),  // HOST has no address
    };
    tp.url = "ws://relay.example.org/vnet";
    Start(1);
    for (auto &b : bad) {
        Answer(b);
        // And in memory of just its size, so that a sanitizer sees a read past the end.
        std::unique_ptr<uint8_t[]> exact(new uint8_t[b.size()]);
        std::copy(b.begin(), b.end(), exact.get());
        vnet__direct_stun_servers(vnet__relay_direct(v), tp.url, exact.get(), b.size(), clk.now);
    }
    Run(2000);
    EXPECT_EQ(Queries(), 1) << "still unanswered";
    EXPECT_EQ(IceNow(), VNET_DEFAULT_STUN);
    Answer(Servers({good}));
    Start(1);
    Answer(Servers({good}));
    EXPECT_EQ(IceNow(), std::string(VNET_DEFAULT_STUN) + "\nstun:192.168.1.10:3478");
}

TEST_F(DirectStun, TheHostIsTheOneInTheRelaysUrl) {
    const struct {
        const char *url, *host;
    } cases[] = {
        {"ws://relay.example.org/vnet", "relay.example.org"},
        {"ws://relay.example.org:8080/vnet", "relay.example.org"},
        {"wss://Relay-1.Example_x.org./vnet", "Relay-1.Example_x.org."},
        {"wss://relay.example.org:443", "relay.example.org"},
        {"https://relay.example.org:4433/vnet", "relay.example.org"},
        {"https://203.0.113.1/vnet", "203.0.113.1"},
        {"ws://203.0.113.1:80?x=1", "203.0.113.1"},
        {"ws://[fd00::10]:8080/vnet", "[fd00::10]"},
        {"wss://[2001:DB8::1]/vnet", "[2001:DB8::1]"},
        {"https://[::ffff:192.168.1.1]:4433/vnet", "[::ffff:192.168.1.1]"},
        {"ws://me:pw@relay.example.org:1/vnet", "relay.example.org"},
        {"ws://relay.example.org/a@b", "relay.example.org"},
        // None that can stand in a stun: URL.
        {nullptr, nullptr},
        {"", nullptr},
        {"relay.example.org:7777", nullptr},
        {"ws://", nullptr},
        {"ws://:80/vnet", nullptr},
        {"ws://[fd00::10/vnet", nullptr},
        {"ws://[]:80/vnet", nullptr},
        {"ws://[fe80::1%25eth0]/vnet", nullptr},
        {"ws://[fd00::10]x/vnet", nullptr},
        {"ws://ex%61mple.org/vnet", nullptr},
        {"ws://m\xc3\xbcnchen.example/vnet", nullptr},
        {"ws://a b/vnet", nullptr},
        {"ws://a\nstun:evil/vnet", nullptr},
    };
    for (auto &c : cases) {
        tp.url = c.url;
        Start(1);
        Answer(Servers({Entry(0, 3478)}));
        std::string want = VNET_DEFAULT_STUN;
        if (c.host) want += std::string("\nstun:") + c.host + ":3478";
        EXPECT_EQ(IceNow(), want) << (c.url ? c.url : "NULL");
    }
}

TEST_F(DirectStun, AServerOnAPortThatBrowsersBlockIsLeftOut) {
    tp.url = "ws://relay.example.org/vnet";
    for (int port : {1, 25, 53, 995, 5060, 6000, 6669, 10080}) {
        Start(1);
        Answer(Servers({Entry(0, port), Entry(4, 3478, kLan4), Entry(6, port, kLan6)}));
        EXPECT_EQ(IceNow(), std::string(VNET_DEFAULT_STUN) + "\nstun:192.168.1.10:3478") << port;
    }
    for (int port : {80, 443, 3478, 5349, 19302}) {
        Start(1);
        Answer(Servers({Entry(0, port)}));
        EXPECT_EQ(IceNow(), std::string(VNET_DEFAULT_STUN) + "\nstun:relay.example.org:" + std::to_string(port));
    }
}

TEST_F(DirectStun, AServerTheBrowserRefusesCostsOnlyTheRelaysServers) {
    for (int self : {1, 2}) {  // the offerer and the answerer
        rtc.refuse_url = "192.168.1.10:3478";
        Start(self);
        Answer(Servers({Entry(4, 3478, kLan4)}));
        EXPECT_EQ(IceNow(3 - self), VNET_DEFAULT_STUN);
        EXPECT_EQ(Path(3 - self), VNET_PATH_PROBING);
    }
    // Refused for another reason: the servers stay for the next attempt.
    rtc.refuse_url.clear();
    Start(1);
    Answer(Servers({Entry(4, 3478, kLan4)}));
    rtc.refuse = 1;
    int before = rtc.created();
    SendTo(2);
    Poll();
    auto h = Sent(DIRECT_T_HELLO);
    ASSERT_EQ(h.size(), 1u);
    Rx(2, DIRECT_T_HELLO, h[0].session, 0, kCaps);
    EXPECT_EQ(rtc.created(), before);
    EXPECT_EQ(Path(2), VNET_PATH_RELAY);
    rtc.refuse = 0;
    EXPECT_EQ(IceNow(3), std::string(VNET_DEFAULT_STUN) + "\nstun:192.168.1.10:3478");
}

TEST_F(DirectStun, ALateAnswerTriesFailedPeersAgainAndLeavesAnAttemptAlone) {
    Start(1);
    SendTo(2);
    Poll();
    Run(2500);  // eight HELLOs and no answer
    ASSERT_EQ(Path(2), VNET_PATH_RELAY);
    ASSERT_EQ(Stats().direct_failed, 1u);
    // An answer that brings nothing new: the backoff stays.
    Answer(Servers({}));
    Sent();
    Run(3000, 2);
    EXPECT_TRUE(Sent(DIRECT_T_HELLO).empty());

    Start(1);
    SendTo(2);
    Poll();
    Run(2500);
    Sent();
    Run(1000, 2);
    ASSERT_TRUE(Sent(DIRECT_T_HELLO).empty()) << "30 s of backoff";
    Answer(Servers({Entry(4, 3478, kLan4)}));
    Run(50, 2);
    EXPECT_EQ(Sent(DIRECT_T_HELLO).size(), 1u) << "tried again at once";

    // Under way: the connection stays, with the list it was made with.
    Start(1);
    Agree(2);
    int pc = rtc.created();
    Answer(Servers({Entry(4, 3478, kLan4)}));
    EXPECT_EQ(Path(2), VNET_PATH_PROBING);
    EXPECT_FALSE(rtc.pcs.at(pc).closed);
    EXPECT_EQ(rtc.created(), pc);
    EXPECT_TRUE(Sent().empty());
}

// ------------------------------- connection details (doco/20-peer-info.md)

// A channel message with an echo or a reply.
Bytes EchoPing(int flags, int seq) { return Bytes{0, 0, 0, 0, (uint8_t)flags, (uint8_t)(seq >> 8), (uint8_t)seq}; }

// A candidate line as browsers write them.
std::string Cand(const std::string &type, const std::string &addr) {
    return "candidate:4187180834 1 udp 1677729535 " + addr + " 40250 typ " + type + " generation 0 ufrag ZMjO";
}
const std::string kMdns = Cand("host", "7ebe8cc1-9abd-4b3e-b19c-144f2fa53dfc.local");
const std::string kPublic = Cand("srflx", "203.0.113.1");

class PeerInfo : public Direct {
protected:
    vnet_peer_info Info(int octet) {
        vnet_addr a = A(("10.0.0." + std::to_string(octet) + ":1").c_str());
        vnet_peer_info i;
        EXPECT_EQ(vnet_get_peer_info(v, &a, &i), VNET_OK);
        return i;
    }
    int Why(int octet) { return Info(octet).why; }

    // How an attempt with `peer` goes: both descriptions exchanged, then these
    // candidates, each side's end of them if wanted, and then the connection
    // fails after `after_ms`, or (0) the attempt times out.
    struct Sides {
        std::vector<std::string> ours, theirs;
        bool our_end = true, their_end = true;
    };
    void Candidates(int peer, uint32_t s, const Sides &c) {
        int pc = rtc.created();
        for (auto &l : c.ours) rtc.Event(pc, DIRECT_EV_CANDIDATE, Str2Bytes(l));
        if (c.our_end) rtc.Event(pc, DIRECT_EV_CANDIDATE, {});
        Poll();
        for (auto &m : Sent(DIRECT_T_CANDIDATE)) Rx(peer, DIRECT_T_ACK, s, m.seq);
        int seq = 2;  // their description was 1
        for (auto &l : c.theirs) Rx(peer, DIRECT_T_CANDIDATE, s, seq++, Str2Bytes(l));
        if (c.their_end) Rx(peer, DIRECT_T_CANDIDATE, s, seq++);
        Sent();
    }
    int Fail(int peer, const Sides &c, uint64_t after_ms = 0) {
        uint32_t s = Agree(peer);
        Candidates(peer, s, c);
        int pc = rtc.created();
        if (after_ms) {
            Run(after_ms);
            rtc.Event(pc, DIRECT_EV_DOWN);
            Poll();
        } else {
            Run(DIRECT_ATTEMPT_MS + 100);
        }
        EXPECT_EQ(Path(peer), VNET_PATH_RELAY);
        EXPECT_TRUE(rtc.pcs.at(pc).closed);
        return Why(peer);
    }

    // Echoes sent through the relay since the last look (others are dropped).
    std::vector<Ctl> Echoes(int type = DIRECT_T_ECHO) { return Sent(type); }
    // Echo pings sent on the last connection since the last look: their numbers.
    std::vector<int> ChanEchoes(int what = DIRECT_PING_ECHO) {
        std::vector<int> r;
        for (auto &m : rtc.last().sent)
            if (m.size() == 7 && !m[0] && !m[1] && !m[2] && !m[3] && (m[4] & what)) r.push_back(m[5] << 8 | m[6]);
        rtc.last().sent.clear();
        rtc.last().sent.push_back(Ping(0));  // (so that Run()'s pings go on)
        return r;
    }
    // The same on the channel: wait for the next, then let `ms` pass.
    int ChanEcho(uint64_t ms) {
        for (int i = 0; i < 1000; i++) {
            auto e = ChanEchoes();
            if (!e.empty()) {
                Run(ms);
                return e.back();
            }
            SendTo(2);
            Run(10);
        }
        ADD_FAILURE() << "no echo";
        return 0;
    }
    // One echo through the relay, and let `ms` pass in small steps. Its number.
    int Echo(int peer, uint64_t ms) {
        tp.out.clear();
        for (int i = 0; i < 100; i++) {
            SendTo(peer);
            Poll();
            auto e = Echoes();
            if (!e.empty()) {
                Run(ms);
                return e.back().seq;
            }
            Run(50);
        }
        ADD_FAILURE() << "no echo";
        return 0;
    }
};

TEST_F(PeerInfo, ApiReturnCodesAndSentences) {
    Start(1);
    vnet_addr a = A("10.0.0.2:1"), six = A("[::1]:1"), far = A("192.0.2.1:1"), me = A("10.0.0.1:1");
    vnet_peer_info i{7, 7, 7, 7};
    EXPECT_EQ(vnet_get_peer_info(v, &a, &i), VNET_OK);
    EXPECT_EQ(i.path, VNET_PATH_RELAY);
    EXPECT_EQ(i.rtt_ms, -1);
    EXPECT_EQ(i.why, VNET_WHY_NONE) << "nothing has been tried";
    EXPECT_EQ(i.attempts, 0);
    for (vnet_addr *other : {&far, &me}) {
        i = {7, 7, 7, 7};
        EXPECT_EQ(vnet_get_peer_info(v, other, &i), VNET_OK);
        EXPECT_EQ(i.path, VNET_PATH_RELAY);
        EXPECT_EQ(i.rtt_ms, -1);
        EXPECT_EQ(i.why, VNET_WHY_NONE);
        EXPECT_EQ(i.attempts, 0);
    }
    EXPECT_EQ(vnet_get_peer_info(v, &six, &i), VNET_EINVAL);
    EXPECT_EQ(vnet_get_peer_info(v, nullptr, &i), VNET_EINVAL);
    EXPECT_EQ(vnet_get_peer_info(v, &a, nullptr), VNET_EINVAL);
    EXPECT_EQ(vnet_get_peer_info(nullptr, &a, &i), VNET_EINVAL);
    vnet *u = UdpHost();
    EXPECT_EQ(vnet_get_peer_info(u, &a, &i), VNET_ENOTSUP);
    vnet_destroy(u);
    std::set<std::string> seen;
    for (int why = VNET_WHY_NONE; why <= VNET_WHY_FAILED; why++) {
        ASSERT_NE(vnet_why_string(why), nullptr);
        EXPECT_TRUE(seen.insert(vnet_why_string(why)).second) << why;
    }
    for (int why : {-1, VNET_WHY_FAILED + 1, 1000000}) {
        EXPECT_STREQ(vnet_why_string(why), "unknown reason");
    }
}

TEST_F(PeerInfo, TheReasonComesFromWhatBothSidesOffered) {
    const std::string lan1 = Cand("srflx", "10.1.0.2"), lan2 = Cand("srflx", "10.2.0.2"),
                      router = Cand("srflx", "10.3.0.1"), other = Cand("srflx", "203.0.113.9"),
                      plain = Cand("host", "192.168.1.5");
    const struct {
        const char *name;
        Sides c;
        int why;
    } cases[] = {
        // As Chromium and Firefox gave them between two subnets (the brief's three).
        {"two subnets, the site's router keeps the address", {{kMdns, kPublic}, {kMdns, kPublic}}, VNET_WHY_SAME_SITE},
        {"two subnets, the router puts its own address",
         {{kMdns, router, kPublic}, {kMdns, router, kPublic}},
         VNET_WHY_SAME_SITE},
        {"both see their own address, and still nothing",
         {{kMdns, lan1, router, kPublic}, {kMdns, lan2, router, kPublic}},
         VNET_WHY_BLOCKED},
        {"only one has a STUN server on the site", {{kMdns, lan1, kPublic}, {kMdns, kPublic}}, VNET_WHY_SAME_SITE},
        {"two homes", {{kMdns, kPublic}, {kMdns, other}}, VNET_WHY_BLOCKED},
        {"host addresses as they are", {{plain, kPublic}, {Cand("host", "192.168.2.5"), kPublic}}, VNET_WHY_BLOCKED},
        {"UDP blocked here", {{kMdns}, {kMdns, kPublic}}, VNET_WHY_NO_STUN_HERE},
        {"UDP blocked there", {{kMdns, kPublic}, {kMdns}}, VNET_WHY_NO_STUN_THERE},
        {"UDP blocked on both", {{kMdns}, {kMdns}}, VNET_WHY_NO_STUN_HERE},
        {"only a public address of its own", {{Cand("host", "198.51.100.4")}, {kMdns, kPublic}}, VNET_WHY_BLOCKED},
        {"TCP says nothing",
         {{kMdns, kPublic}, {"candidate:3 1 TCP 2105524479 192.168.1.5 9 typ host tcptype active"}},
         VNET_WHY_NO_STUN_THERE},
        {"nothing readable there", {{kMdns, kPublic}, {"nonsense", "candidate:1 1 udp"}}, VNET_WHY_NO_STUN_THERE},
    };
    for (int octet : {1, 5}) {
        for (auto &t : cases) {
            for (uint64_t after : {(uint64_t)0, (uint64_t)1000}) {
                Start(octet);
                EXPECT_EQ(Fail(3, t.c, after), t.why) << t.name << " as " << octet << ", fails after " << after;
                EXPECT_EQ(Info(3).attempts, 1);
                EXPECT_EQ(Info(3).rtt_ms, -1);
            }
        }
    }
}

// A missing address says something only once the STUN server has had its time.
TEST_F(PeerInfo, AnAttemptThatEndsEarlyBlamesNobodyForAMissingAddress) {
    for (int octet : {1, 5}) {
        for (bool theirs : {false, true}) {
            const int blame = theirs ? VNET_WHY_NO_STUN_THERE : VNET_WHY_NO_STUN_HERE;
            Sides c{{kMdns, kPublic}, {kMdns, kPublic}, false, false};
            (theirs ? c.theirs : c.ours) = {kMdns};
            Start(octet);
            EXPECT_EQ(Fail(3, c, 100), VNET_WHY_FAILED) << "the answer of its STUN server may be on the way";
            Start(octet);
            EXPECT_EQ(Fail(3, c, WHY_STUN_WAIT_MS), blame);
            Start(octet);
            EXPECT_EQ(Fail(3, c), blame) << "a timeout";
            (theirs ? c.their_end : c.our_end) = true;
            Start(octet);
            EXPECT_EQ(Fail(3, c, 100), blame) << "it has said that no more will come";
        }
    }
}

TEST_F(PeerInfo, NoServerToAskIsNotBlamedOnTheLine) {
    vnet_ice_server unused{nullptr, nullptr, nullptr};
    cfg.ice_servers = &unused;
    cfg.ice_server_count = 0;
    Start(1);
    EXPECT_EQ(Fail(2, {{kMdns}, {kMdns}}), VNET_WHY_FAILED);
}

TEST_F(PeerInfo, CandidatesInTheDescriptionsCountToo) {
    auto sdp = [](const std::string &name, const std::string &cand, bool end) {
        std::string s = "v=0\r\ns=" + name + "\r\nm=application 9 UDP/DTLS/SCTP webrtc-datachannel\r\na=" + kMdns +
                        "\r\n" + (cand.empty() ? "" : "a=" + cand + "\r\n") + (end ? "a=end-of-candidates\r\n" : "");
        return Str2Bytes(s);
    };
    // We offer; their answer carries the candidates.
    auto run = [&](const std::string &ours, const std::string &theirs, uint64_t after) {
        Start(1);
        SendTo(2);
        Poll();
        uint32_t s = Sent(DIRECT_T_HELLO).at(0).session;
        Rx(2, DIRECT_T_HELLO, s, 0, kCaps);
        rtc.Event(1 + (rtc.created() - 1), DIRECT_EV_DESCRIPTION, sdp("ours", ours, true));
        Poll();
        Rx(2, DIRECT_T_ACK, s, Sent(DIRECT_T_OFFER).at(0).seq);
        Rx(2, DIRECT_T_ANSWER, s, 1, sdp("theirs", theirs, true));
        Run(after);
        rtc.Event(rtc.created(), DIRECT_EV_DOWN);
        Poll();
        return Why(2);
    };
    EXPECT_EQ(run(kPublic, kPublic, 100), VNET_WHY_SAME_SITE);
    EXPECT_EQ(run(kPublic, "", 100), VNET_WHY_NO_STUN_THERE);
    EXPECT_EQ(run("", kPublic, 100), VNET_WHY_NO_STUN_HERE);
}

// Without both descriptions, or with a channel that opened, the candidates are
// not what to judge by.
TEST_F(PeerInfo, OtherEndsOfAnAttemptAreNotExplained) {
    const Sides same{{kMdns, kPublic}, {kMdns, kPublic}};
    // The offer is out and no answer comes.
    Start(1);
    SendTo(2);
    Poll();
    uint32_t s = Sent(DIRECT_T_HELLO).at(0).session;
    Rx(2, DIRECT_T_HELLO, s, 0, kCaps);
    rtc.Event(rtc.created(), DIRECT_EV_DESCRIPTION, Str2Bytes("our offer"));
    rtc.Event(rtc.created(), DIRECT_EV_CANDIDATE, Str2Bytes(kPublic));
    Poll();
    for (auto &m : Sent()) Rx(2, DIRECT_T_ACK, s, m.seq);
    Run(DIRECT_ATTEMPT_MS + 100);
    EXPECT_EQ(Why(2), VNET_WHY_FAILED);
    // The peer stops answering.
    Start(1);
    Agree(2);
    rtc.Event(rtc.created(), DIRECT_EV_CANDIDATE, Str2Bytes(kPublic));
    Run(DIRECT_MAX_SENDS * DIRECT_RESEND_MS + 300);
    ASSERT_EQ(Path(2), VNET_PATH_RELAY);
    EXPECT_EQ(Why(2), VNET_WHY_FAILED);
    // The channel opened: the network let us through.
    peers_ping = false;
    Start(1);
    s = Agree(2);
    Candidates(2, s, same);
    rtc.Event(rtc.created(), DIRECT_EV_OPEN);
    Poll();
    Run(DIRECT_ATTEMPT_MS + 100);
    EXPECT_EQ(Why(2), VNET_WHY_FAILED);
    // No connection to be had.
    Start(1);
    SendTo(2);
    Poll();
    s = Sent(DIRECT_T_HELLO).at(0).session;
    rtc.refuse = 1;
    Rx(2, DIRECT_T_HELLO, s, 0, kCaps);
    EXPECT_EQ(Why(2), VNET_WHY_NO_WEBRTC_HERE) << "none was ever made here";
    rtc.refuse = 0;
}

TEST_F(PeerInfo, NoAnswerInBothRoles) {
    for (int octet : {1, 5}) {
        Start(octet);
        SendTo(3);
        Poll();
        EXPECT_EQ(Why(3), VNET_WHY_NONE) << "the first attempt is still running";
        Run(DIRECT_MAX_SENDS * DIRECT_RESEND_MS + 100);
        EXPECT_EQ(Why(3), VNET_WHY_NO_ANSWER) << octet;
        EXPECT_EQ(Info(3).attempts, 1);
        // It stays while the next one runs, and until that one has ended.
        Run(DIRECT_BACKOFF_FIRST_MS, 3);
        ASSERT_EQ(Path(3), VNET_PATH_PROBING);
        EXPECT_EQ(Why(3), VNET_WHY_NO_ANSWER);
    }
}

TEST_F(PeerInfo, ARefusalSaysWhyIfTheOtherSideDoes) {
    const struct {
        Bytes body;
        int why;
    } cases[] = {
        {{}, VNET_WHY_REFUSED},   {{0}, VNET_WHY_REFUSED},
        {{1}, VNET_WHY_OFF_THERE}, {{2}, VNET_WHY_NO_WEBRTC_THERE},
        {{5}, VNET_WHY_REFUSED},  {{255, 1}, VNET_WHY_REFUSED},
        {{1, 99}, VNET_WHY_OFF_THERE},
    };
    for (int octet : {1, 5}) {
        for (auto &t : cases) {
            Start(octet);
            SendTo(3);
            Poll();
            uint32_t s = Sent(DIRECT_T_HELLO).at(0).session;
            Rx(3, DIRECT_T_NOPE, s, 0, t.body);
            EXPECT_EQ(Why(3), t.why) << octet;
            EXPECT_EQ(Info(3).attempts, 0) << "a refusal is not a failed attempt";
        }
        // Too early, or no room there just now: what was known stays.
        Start(octet);
        SendTo(3);
        Poll();
        Run(DIRECT_MAX_SENDS * DIRECT_RESEND_MS + 100);
        ASSERT_EQ(Why(3), VNET_WHY_NO_ANSWER);
        Run(DIRECT_BACKOFF_FIRST_MS, 3);
        uint32_t s = Sent(DIRECT_T_HELLO).back().session;
        Rx(3, DIRECT_T_NOPE, s, 0, {DIRECT_NO_NOT_NOW});
        EXPECT_EQ(Path(3), VNET_PATH_RELAY);
        EXPECT_EQ(Why(3), VNET_WHY_NO_ANSWER);
    }
}

TEST_F(PeerInfo, OurNopeSaysWhy) {
    auto body = [&]() {
        auto n = Sent(DIRECT_T_NOPE);
        EXPECT_EQ(n.size(), 1u);
        return n.empty() ? Bytes{} : n[0].body;
    };
    Start(2, VNET_DIRECT_OFF);
    Rx(1, DIRECT_T_HELLO, 7, 0, kCaps);
    EXPECT_EQ(body(), Bytes{DIRECT_NO_OFF});
    // Turned off with an attempt under way.
    Start(1);
    SendTo(2);
    Poll();
    tp.out.clear();
    vnet_set_direct(v, VNET_DIRECT_OFF);
    EXPECT_EQ(body(), Bytes{DIRECT_NO_OFF});
    // No peer connections here.
    use_rtc = false;
    rtc.destroyed = true;
    Start(2);
    Rx(1, DIRECT_T_HELLO, 7, 0, kCaps);
    EXPECT_EQ(body(), Bytes{DIRECT_NO_WEBRTC});
    // Neither: a second HELLO with a new session right after the first.
    use_rtc = true;
    rtc.destroyed = true;
    Start(2);
    Rx(1, DIRECT_T_HELLO, 7, 0, kCaps);
    Sent();
    Rx(1, DIRECT_T_HELLO, 8, 0, kCaps);
    EXPECT_EQ(body(), Bytes{DIRECT_NO_NOT_NOW});
}

TEST_F(PeerInfo, WhatIsSoOfUsComesFirstAndNeedsNoAttempt) {
    Start(1, VNET_DIRECT_OFF);
    EXPECT_EQ(Why(2), VNET_WHY_OFF_HERE);
    EXPECT_EQ(Why(1), VNET_WHY_NONE) << "ourselves";
    use_rtc = false;  // vnet__direct_rtc_make() as it is in this build
    Start(1);
    EXPECT_EQ(Why(2), VNET_WHY_NO_WEBRTC_HERE);
    vnet_set_direct(v, VNET_DIRECT_OFF);
    EXPECT_EQ(Why(2), VNET_WHY_OFF_HERE);
    use_rtc = true;
    rtc.destroyed = true;
    // Off and on again: what was found out before is forgotten.
    Start(1);
    ASSERT_EQ(Fail(2, {{kMdns, kPublic}, {kMdns, kPublic}}), VNET_WHY_SAME_SITE);
    vnet_set_direct(v, VNET_DIRECT_OFF);
    EXPECT_EQ(Why(2), VNET_WHY_OFF_HERE);
    vnet_set_direct(v, VNET_DIRECT_AUTO);
    EXPECT_EQ(Why(2), VNET_WHY_NONE);
    EXPECT_EQ(Info(2).attempts, 0);
}

TEST_F(PeerInfo, TheReasonStaysUntilAPathIsUpAndThenItIsLost) {
    Start(1);
    ASSERT_EQ(Fail(2, {{kMdns, kPublic}, {kMdns, kPublic}}), VNET_WHY_SAME_SITE);
    Run(DIRECT_BACKOFF_FIRST_MS, 2);
    ASSERT_EQ(Path(2), VNET_PATH_PROBING);
    EXPECT_EQ(Why(2), VNET_WHY_SAME_SITE) << "while the next attempt runs";
    Up(2);
    EXPECT_EQ(Why(2), VNET_WHY_NONE);
    // Silent: on the relay meanwhile.
    peers_ping = false;
    Run(DIRECT_SILENT_MS + 100);
    ASSERT_EQ(Path(2), VNET_PATH_PROBING);
    EXPECT_EQ(Why(2), VNET_WHY_LOST);
    peers_ping = true;
    Run(3000);
    ASSERT_EQ(Path(2), VNET_PATH_DIRECT);
    EXPECT_EQ(Why(2), VNET_WHY_NONE);
    // Gone.
    rtc.Event(rtc.created(), DIRECT_EV_DOWN);
    Poll();
    ASSERT_EQ(Path(2), VNET_PATH_RELAY);
    EXPECT_EQ(Why(2), VNET_WHY_LOST);
    // The peer starts over while the path is up (it reloaded): the failure from
    // before that path is not brought back.
    Start(1);
    ASSERT_EQ(Fail(2, {{kMdns, kPublic}, {kMdns, kPublic}}), VNET_WHY_SAME_SITE);
    Run(DIRECT_BACKOFF_FIRST_MS, 2);
    Up(2);
    Rx(2, DIRECT_T_HELLO, 0, 0, kCaps);
    EXPECT_NE(Why(2), VNET_WHY_SAME_SITE);
    // Turned off with the path up: nothing was lost, and nothing is said of it.
    Start(1);
    Up(2);
    vnet_set_direct(v, VNET_DIRECT_OFF);
    vnet_set_direct(v, VNET_DIRECT_AUTO);
    EXPECT_EQ(Why(2), VNET_WHY_NONE);
}

std::vector<std::string> g_log;
void Capture(void *, int, const char *msg) { g_log.push_back(msg); }

TEST_F(PeerInfo, NoAddressIsInTheLogOrTheInfo) {
    cfg.log = Capture;
    g_log.clear();
    Start(1);
    ASSERT_EQ(Fail(2, {{kMdns, Cand("srflx", "203.0.113.77")}, {Cand("srflx", "203.0.113.77"), Cand("host", "192.168.9.8")}}),
              VNET_WHY_SAME_SITE);
    ASSERT_FALSE(g_log.empty());
    for (auto &l : g_log)
        for (const char *secret : {"203.0", "192.168", ".local", "40250", "candidate"})
            EXPECT_EQ(l.find(secret), std::string::npos) << l;
    for (int why = 0; why <= VNET_WHY_FAILED; why++) {
        EXPECT_EQ(std::string(vnet_why_string(why)).find_first_of("0123456789"), std::string::npos);
    }
}

// What a member sends as candidates can be anything at all.
TEST_F(PeerInfo, HostileCandidatesAreReadWithoutHarm) {
    Start(1);
    uint32_t s = Agree(2);
    const std::string good = Cand("srflx", "203.0.113.1");
    std::vector<Bytes> lines;
    // (Cut before the type is complete: with it, the line is one.)
    for (size_t n = 1; n < good.find("srflx") + 5; n += 3) lines.push_back(Str2Bytes(good.substr(0, n)));
    lines.push_back(Bytes(DIRECT_BODY_MAX, 'x'));
    lines.push_back(Str2Bytes("candidate:" + std::string(1000, ' ') + "1"));
    lines.push_back(Str2Bytes("candidate:1 1 udp 1 " + std::string(900, ':') + " 1 typ srflx"));
    lines.push_back(Str2Bytes("candidate:1 1 udp 1 999.999.999.999 1 typ srflx"));
    lines.push_back(Bytes{'c', 'a', 'n', 'd', 0, 1, 255, 128});
    int seq = 2;
    for (auto &l : lines) Rx(2, DIRECT_T_CANDIDATE, s, seq++, l);
    ASSERT_LE(seq, DIRECT_MAX_SEQ);
    rtc.Event(rtc.created(), DIRECT_EV_CANDIDATE, Str2Bytes(kPublic));
    Poll();
    for (auto &m : Sent(DIRECT_T_CANDIDATE)) Rx(2, DIRECT_T_ACK, s, m.seq);
    Run(DIRECT_ATTEMPT_MS + 100);
    EXPECT_EQ(Why(2), VNET_WHY_NO_STUN_THERE) << "none of it was an address";
}

// Off and on again here changes nothing about what the other side said, and it
// is not going to say it again.
TEST_F(PeerInfo, ARefusalOutlivesOurOffAndOn) {
    for (int octet : {1, 5}) {
        for (auto &t : {std::pair<int, int>{DIRECT_NO_OFF, VNET_WHY_OFF_THERE},
                        {DIRECT_NO_WEBRTC, VNET_WHY_NO_WEBRTC_THERE},
                        {0, VNET_WHY_REFUSED}}) {
            Start(octet);
            SendTo(3);
            Poll();
            Rx(3, DIRECT_T_NOPE, Sent(DIRECT_T_HELLO).at(0).session, 0, {(uint8_t)t.first});
            ASSERT_EQ(Why(3), t.second);
            vnet_set_direct(v, VNET_DIRECT_OFF);
            EXPECT_EQ(Why(3), VNET_WHY_OFF_HERE);
            vnet_set_direct(v, VNET_DIRECT_AUTO);
            EXPECT_EQ(Why(3), t.second) << octet;
            tp.out.clear();
            Run(DIRECT_BACKOFF_FIRST_MS, 3);
            EXPECT_TRUE(Sent(DIRECT_T_HELLO).empty()) << "still refused";
        }
    }
}

// A member who offers to make a path has them on and can make one.
TEST_F(PeerInfo, AHelloDisprovesWhatSaidOtherwise) {
    for (int octet : {1, 5}) {
        for (int nope : {(int)DIRECT_NO_OFF, (int)DIRECT_NO_WEBRTC, 0, -1}) {
            for (bool off_here : {false, true}) {
                Start(octet);
                SendTo(3);
                Poll();
                uint32_t s = Sent(DIRECT_T_HELLO).at(0).session;
                if (nope < 0)
                    Run(DIRECT_MAX_SENDS * DIRECT_RESEND_MS + 100);  // NO_ANSWER
                else
                    Rx(3, DIRECT_T_NOPE, s, 0, {(uint8_t)nope});
                ASSERT_NE(Why(3), VNET_WHY_NONE);
                int before = Why(3);
                // A late copy of the session that is over says nothing.
                if (s) {
                    Rx(3, DIRECT_T_HELLO, s, 0, kCaps);
                    EXPECT_EQ(Why(3), before) << "a late copy";
                }
                // Nor does a HELLO without the capability.
                Rx(3, DIRECT_T_HELLO, octet == 1 ? 0 : 77, 0, {0});
                EXPECT_EQ(Why(3), before);
                if (off_here) vnet_set_direct(v, VNET_DIRECT_OFF);
                Rx(3, DIRECT_T_HELLO, octet == 1 ? 0 : 78, 0, kCaps);
                if (off_here) vnet_set_direct(v, VNET_DIRECT_AUTO);
                EXPECT_EQ(Why(3), VNET_WHY_NONE) << octet << " " << nope << " " << off_here;
            }
        }
    }
    // What was found out from an attempt stays.
    Start(1);
    ASSERT_EQ(Fail(2, {{kMdns, kPublic}, {kMdns, kPublic}}), VNET_WHY_SAME_SITE);
    Run(DIRECT_BACKOFF_FIRST_MS);
    Rx(2, DIRECT_T_HELLO, 0, 0, kCaps);
    EXPECT_EQ(Why(2), VNET_WHY_SAME_SITE);
}

// No peer connection to be had: the other side is told why, as far as it can be.
TEST_F(PeerInfo, ASideThatCannotMakeAConnectionSaysSo) {
    for (int octet : {1, 5}) {
        for (bool made_before : {false, true}) {
            Start(octet);
            if (made_before) {
                Agree(2);
                ASSERT_GE(rtc.created(), 1);
            }
            rtc.refuse = 100;
            tp.out.clear();
            SendTo(3);
            Poll();
            if (octet == 1) {
                Rx(3, DIRECT_T_HELLO, Sent(DIRECT_T_HELLO).back().session, 0, kCaps);
            } else {
                Rx(3, DIRECT_T_HELLO, 55, 0, kCaps);
                Rx(3, DIRECT_T_OFFER, 55, 1, Sdp("offer"));
            }
            auto n = Sent(DIRECT_T_NOPE);
            ASSERT_EQ(n.size(), 1u) << octet;
            EXPECT_EQ(n[0].body, Bytes{(uint8_t)(made_before ? DIRECT_NO_FAILED : DIRECT_NO_WEBRTC)}) << octet;
            EXPECT_EQ(Path(3), VNET_PATH_RELAY);
            EXPECT_EQ(Why(3), made_before ? VNET_WHY_FAILED : VNET_WHY_NO_WEBRTC_HERE) << octet;
            rtc.refuse = 0;
        }
    }
}

TEST_F(PeerInfo, ARefusalForGoodNeverLeavesNothingToShow) {
    Start(1);
    SendTo(3);
    Poll();
    Rx(3, DIRECT_T_NOPE, Sent(DIRECT_T_HELLO).at(0).session, 0, {DIRECT_NO_FAILED});
    EXPECT_EQ(Why(3), VNET_WHY_FAILED);
    // A description that is none of ours ends it the same way.
    Start(5);
    Rx(3, DIRECT_T_HELLO, 55, 0, kCaps);
    Rx(3, DIRECT_T_OFFER, 55, 1, Str2Bytes("v=0\r\nm=audio 9 RTP/AVP 0\r\n"));
    auto n = Sent(DIRECT_T_NOPE);
    ASSERT_EQ(n.size(), 1u);
    EXPECT_EQ(n[0].body, Bytes{DIRECT_NO_FAILED});
}

// ---- a path that the other side turns off

TEST_F(PeerInfo, OurDownSaysWhenWeTurnedThemOff) {
    Start(1);
    Up(2);
    tp.out.clear();
    vnet_set_direct(v, VNET_DIRECT_OFF);
    auto down = Sent(DIRECT_T_DOWN);
    ASSERT_EQ(down.size(), 1u);
    EXPECT_EQ(down[0].body, Bytes{DIRECT_NO_OFF});
    // The repeats say the same, also when they are on again by then.
    vnet_set_direct(v, VNET_DIRECT_AUTO);
    Run(DIRECT_RESEND_MS + 20);
    down = Sent(DIRECT_T_DOWN);
    ASSERT_FALSE(down.empty());
    EXPECT_EQ(down[0].body, Bytes{DIRECT_NO_OFF});
    // Any other end says nothing.
    Start(1);
    Up(2);
    tp.out.clear();
    rtc.Event(rtc.created(), DIRECT_EV_DOWN);
    Poll();
    down = Sent(DIRECT_T_DOWN);
    ASSERT_EQ(down.size(), 1u);
    EXPECT_TRUE(down[0].body.empty());
}

TEST_F(PeerInfo, TheirDownSaysThatTheyTurnedThemOff) {
    for (int octet : {1, 5}) {
        const struct {
            Bytes body;
            int why;
        } cases[] = {{{DIRECT_NO_OFF}, VNET_WHY_OFF_THERE},
                     {{}, VNET_WHY_LOST},
                     {{0}, VNET_WHY_LOST},
                     {{99}, VNET_WHY_LOST}};
        for (auto &t : cases) {
            Start(octet);
            uint32_t s = Up(3);
            Rx(3, DIRECT_T_DOWN, s, 40, t.body);
            ASSERT_EQ(Path(3), VNET_PATH_RELAY);
            EXPECT_EQ(Why(3), t.why) << octet;
            // The browser sees the connection close first; the DOWN comes after.
            Start(octet);
            s = Up(3);
            rtc.Event(rtc.created(), DIRECT_EV_DOWN);
            Poll();
            ASSERT_EQ(Why(3), VNET_WHY_LOST);
            Rx(3, DIRECT_T_DOWN, s + 1, 40, t.body);
            EXPECT_EQ(Why(3), VNET_WHY_LOST) << "another session";
            Rx(3, DIRECT_T_DOWN, s, 40, t.body);
            EXPECT_EQ(Why(3), t.why) << octet;
        }
        // During an attempt, with the channel open on their side.
        Start(octet);
        uint32_t s = Agree(3);
        Rx(3, DIRECT_T_DOWN, s, 40, {DIRECT_NO_OFF});
        EXPECT_EQ(Why(3), VNET_WHY_OFF_THERE);
        // A late one does not touch what came after.
        Start(octet);
        s = Up(3);
        rtc.Event(rtc.created(), DIRECT_EV_DOWN);
        Poll();
        vnet_set_direct(v, VNET_DIRECT_OFF);
        vnet_set_direct(v, VNET_DIRECT_AUTO);
        Rx(3, DIRECT_T_DOWN, s, 40, {DIRECT_NO_OFF});
        EXPECT_EQ(Why(3), VNET_WHY_NONE);
    }
}

// ---- attempts

TEST_F(PeerInfo, AttemptsAreThoseThatFailedInARow) {
    Start(1);
    ASSERT_EQ(Fail(2, {{kMdns, kPublic}, {kMdns, kPublic}}), VNET_WHY_SAME_SITE);
    EXPECT_EQ(Info(2).attempts, 1);
    Run(DIRECT_BACKOFF_FIRST_MS, 2);
    Up(2);
    EXPECT_EQ(Info(2).attempts, 0) << "there is a path";
    peers_ping = false;
    Run(DIRECT_SILENT_MS + 100);
    ASSERT_EQ(Path(2), VNET_PATH_PROBING);
    EXPECT_EQ(Info(2).attempts, 0) << "silent, but there";
    peers_ping = true;
    rtc.Event(rtc.created(), DIRECT_EV_DOWN);
    Poll();
    EXPECT_EQ(Info(2).attempts, 2) << "it broke soon after it came up";
}

// ---- the round trip

TEST_F(PeerInfo, NothingNewIsSentUnlessTheGameAsks) {
    Start(1);
    uint32_t s = Up(2);
    (void)s;
    rtc.last().sent.clear();
    rtc.last().sent.push_back(Ping(0));
    Run(10000, 2);
    EXPECT_GT(SendTo(2), 0);
    for (int i = 0; i < 100; i++) {
        SendTo(2);
        SendTo(3);
        Run(100);
    }
    for (auto &c : Sent()) {
        EXPECT_NE(c.type, DIRECT_T_ECHO);
        EXPECT_NE(c.type, DIRECT_T_ECHO_REPLY);
    }
    for (auto &m : rtc.pcs.at(1).sent) {
        if (!m[0] && !m[1] && !m[2] && !m[3] && m.size() > 4) {
            EXPECT_EQ(m.size(), 5u) << "a ping as up to 0.8.0";
            EXPECT_EQ(m[4] & ~DIRECT_PING_HEARING, 0);
        }
    }
    EXPECT_EQ(Info(2).rtt_ms, -1);
}

TEST_F(PeerInfo, TheRoundTripThroughTheRelay) {
    cfg.peer_rtt = 1;
    for (int octet : {1, 5}) {
        Start(octet, VNET_DIRECT_OFF);
        Run(5000);
        EXPECT_TRUE(Echoes().empty()) << "no traffic";
        SendTo(3);
        Poll();
        auto e = Echoes();
        ASSERT_EQ(e.size(), 1u);
        EXPECT_EQ(e[0].peer, 3);
        EXPECT_EQ(e[0].session, 0u);
        EXPECT_TRUE(e[0].body.empty());
        EXPECT_EQ(Info(3).rtt_ms, -1);
        Run(80);
        Rx(3, DIRECT_T_ECHO_REPLY, 0, e[0].seq);
        EXPECT_EQ(Info(3).rtt_ms, 80);
        EXPECT_EQ(Info(2).rtt_ms, -1);
        // Then a quarter of the way to each new one, every two seconds.
        tp.out.clear();
        uint64_t sent_at = clk.now - 80;
        while (clk.now < sent_at + DIRECT_ECHO_MS - 50) {
            SendTo(3);
            Run(50);
        }
        EXPECT_TRUE(Echoes().empty()) << "one in two seconds";
        int seq = Echo(3, 160);
        Rx(3, DIRECT_T_ECHO_REPLY, 0, seq);
        EXPECT_EQ(Info(3).rtt_ms, 100) << "80 and a quarter of the way to 160";
        // Ten seconds without an answer: not known. The next one starts afresh.
        Run(DIRECT_RTT_STALE_MS - 100);
        EXPECT_EQ(Info(3).rtt_ms, 100);
        Run(200);
        EXPECT_EQ(Info(3).rtt_ms, -1);
        seq = Echo(3, 40);
        Rx(3, DIRECT_T_ECHO_REPLY, 0, seq);
        EXPECT_EQ(Info(3).rtt_ms, 40);
    }
}

TEST_F(PeerInfo, NoEchoWithoutGameTraffic) {
    cfg.peer_rtt = 1;
    Start(1, VNET_DIRECT_OFF);
    SendTo(2);
    Poll();
    Run(DIRECT_TRAFFIC_MS + 100);
    Echoes();
    Run(60000);
    EXPECT_TRUE(Echoes().empty());
}

TEST_F(PeerInfo, OnlyTheAnswerToTheNewestEchoCountsOnce) {
    cfg.peer_rtt = 1;
    Start(1, VNET_DIRECT_OFF);
    SendTo(2);
    Poll();
    int first = Echoes().at(0).seq;
    Run(100);
    // Forged, repeated, from another member, by the other way.
    Rx(2, DIRECT_T_ECHO_REPLY, 0, first + 1);
    Rx(2, DIRECT_T_ECHO_REPLY, 0, 0);
    Rx(3, DIRECT_T_ECHO_REPLY, 0, first);
    EXPECT_EQ(Info(2).rtt_ms, -1);
    EXPECT_EQ(Info(3).rtt_ms, -1);
    Rx(2, DIRECT_T_ECHO_REPLY, 0, first);
    EXPECT_EQ(Info(2).rtt_ms, 100);
    Run(400);
    Rx(2, DIRECT_T_ECHO_REPLY, 0, first);
    EXPECT_EQ(Info(2).rtt_ms, 100) << "a copy";
    // An old one, after the next has gone out.
    int second = Echo(2, 100);
    Rx(2, DIRECT_T_ECHO_REPLY, 0, first);
    EXPECT_EQ(Info(2).rtt_ms, 100);
    // Too late.
    Run(DIRECT_ECHO_LATEST_MS - 99);
    Rx(2, DIRECT_T_ECHO_REPLY, 0, second);
    EXPECT_EQ(Info(2).rtt_ms, 100);
    // Also when no poll has come in between that would have given it up.
    int third = Echo(2, 0);
    Run(DIRECT_ECHO_LATEST_MS - 100);
    clk.now += 200;
    Rx(2, DIRECT_T_ECHO_REPLY, 0, third);
    EXPECT_EQ(Info(2).rtt_ms, 100);
}

// A sample that this program's own standing still is in is no measure.
TEST_F(PeerInfo, OurOwnStallIsNotTheOthersDistance) {
    cfg.peer_rtt = 1;
    Start(1, VNET_DIRECT_OFF);
    for (uint64_t stall : {(uint64_t)DIRECT_STALL_MS + 1, (uint64_t)1000}) {
        tp.out.clear();
        int seq = Echo(2, 0);
        clk.now += stall;
        Rx(2, DIRECT_T_ECHO_REPLY, 0, seq);
        EXPECT_EQ(Info(2).rtt_ms, -1) << stall;
        // Also when the answer comes a poll later.
        seq = Echo(2, 0);
        clk.now += stall;
        Poll();
        Run(20);
        Rx(2, DIRECT_T_ECHO_REPLY, 0, seq);
        EXPECT_EQ(Info(2).rtt_ms, -1) << stall;
        Run(DIRECT_ECHO_MS);
    }
    int seq = Echo(2, 0);
    clk.now += DIRECT_STALL_MS;
    Rx(2, DIRECT_T_ECHO_REPLY, 0, seq);
    EXPECT_EQ(Info(2).rtt_ms, (int)DIRECT_STALL_MS);
}

TEST_F(PeerInfo, TheRoundTripOnTheChannelAndAcrossAChangeOfPath) {
    cfg.peer_rtt = 1;
    Start(1);
    Agree(2);
    // While probing, datagrams take the relay, and so do echoes.
    Run(DIRECT_ECHO_MS, 2);
    int seq = Echo(2, 100);
    Rx(2, DIRECT_T_ECHO_REPLY, 0, seq);
    EXPECT_EQ(Info(2).rtt_ms, 100);
    int pc = rtc.created();
    rtc.Event(pc, DIRECT_EV_OPEN);
    rtc.Event(pc, DIRECT_EV_MESSAGE, Chan(0, 0, ""));
    Poll();
    ASSERT_EQ(Path(2), VNET_PATH_DIRECT);
    EXPECT_EQ(Info(2).rtt_ms, -1) << "measured on a way that datagrams no longer take";
    tp.out.clear();
    uint64_t came_up = clk.now;
    seq = ChanEcho(200);
    // (The last one went 100 ms before: sooner than a turn is due.)
    EXPECT_LE(clk.now - 200 - came_up, DIRECT_ECHO_EARLY_MS) << "the new path is soon measured";
    EXPECT_TRUE(Echoes().empty()) << "not through the relay";
    // The wrong way round, and a wrong number.
    Rx(2, DIRECT_T_ECHO_REPLY, 0, seq);
    rtc.Event(pc, DIRECT_EV_MESSAGE, EchoPing(DIRECT_PING_HEARING | DIRECT_PING_REPLY, seq + 1));
    rtc.Event(pc, DIRECT_EV_MESSAGE, Bytes{0, 0, 0, 0, DIRECT_PING_HEARING | DIRECT_PING_REPLY, 0});  // too short
    Poll();
    EXPECT_EQ(Info(2).rtt_ms, -1);
    rtc.Event(pc, DIRECT_EV_MESSAGE, EchoPing(DIRECT_PING_HEARING | DIRECT_PING_REPLY, seq));
    Poll();
    EXPECT_EQ(Info(2).rtt_ms, 200);
    // Further bytes and other bits are no matter.
    seq = ChanEcho(40);
    Bytes more = Cat(EchoPing(0x80 | DIRECT_PING_HEARING | DIRECT_PING_REPLY, seq), Bytes(20, 7));
    rtc.Event(pc, DIRECT_EV_MESSAGE, more);
    Poll();
    EXPECT_EQ(Info(2).rtt_ms, 160);
    // A stall while an echo is out, seen where the answer comes by the channel.
    seq = ChanEcho(0);
    peers_ping = false;
    clk.now += DIRECT_STALL_MS + 50;
    rtc.Event(pc, DIRECT_EV_MESSAGE, EchoPing(DIRECT_PING_HEARING | DIRECT_PING_REPLY, seq));
    Poll();
    EXPECT_EQ(Info(2).rtt_ms, 160);
    peers_ping = true;
    // The connection goes: back to the relay, afresh.
    rtc.Event(pc, DIRECT_EV_DOWN);
    Poll();
    EXPECT_EQ(Info(2).rtt_ms, -1);
    seq = Echo(2, 70);
    Rx(2, DIRECT_T_ECHO_REPLY, 0, seq);
    EXPECT_EQ(Info(2).rtt_ms, 70);
}

TEST_F(PeerInfo, EverybodyAnswersByTheWayTheEchoCame) {
    // Neither peer_rtt nor direct paths of our own.
    Start(2, VNET_DIRECT_OFF);
    Rx(1, DIRECT_T_ECHO, 0, 513);
    auto r = Sent();
    ASSERT_EQ(r.size(), 1u);
    EXPECT_EQ(r[0].type, DIRECT_T_ECHO_REPLY);
    EXPECT_EQ(r[0].peer, 1);
    EXPECT_EQ(r[0].session, 0u);
    EXPECT_EQ(r[0].seq, 513);
    EXPECT_TRUE(r[0].body.empty());
    // A reply is not answered.
    Run(300);
    Rx(1, DIRECT_T_ECHO_REPLY, 0, 513);
    EXPECT_TRUE(Sent().empty());
    // On the channel likewise, with our word on whether we hear.
    Start(1);
    Up(2);
    int pc = rtc.created();
    ChanEchoes(DIRECT_PING_REPLY);
    rtc.Event(pc, DIRECT_EV_MESSAGE, EchoPing(DIRECT_PING_HEARING | DIRECT_PING_ECHO, 771));
    Poll();
    const auto &sent = rtc.last().sent;
    EXPECT_TRUE(std::find(sent.begin(), sent.end(), EchoPing(DIRECT_PING_HEARING | DIRECT_PING_REPLY, 771)) != sent.end());
    EXPECT_TRUE(Sent(DIRECT_T_ECHO_REPLY).empty()) << "not through the relay";
    Run(300);
    ChanEchoes(DIRECT_PING_REPLY);
    rtc.Event(pc, DIRECT_EV_MESSAGE, EchoPing(DIRECT_PING_HEARING | DIRECT_PING_REPLY, 5));
    Poll();
    EXPECT_TRUE(ChanEchoes(DIRECT_PING_REPLY).empty());
}

TEST_F(PeerInfo, AnswersAreLimited) {
    Start(1, VNET_DIRECT_OFF);
    // One peer: one in a quarter of a second.
    int replies = 0;
    for (int i = 0; i < 200; i++) {  // two seconds, 100 echoes a second
        clk.now += 10;
        Rx(2, DIRECT_T_ECHO, 0, i);
        replies += (int)Sent(DIRECT_T_ECHO_REPLY).size();
    }
    EXPECT_EQ(replies, 8);
    // Everybody at once: 32, then one in 50 ms.
    Run(5000);
    Sent();
    replies = 0;
    for (int o = 2; o < 102; o++) Rx(o, DIRECT_T_ECHO, 0, 1);
    replies = (int)Sent(DIRECT_T_ECHO_REPLY).size();
    EXPECT_EQ(replies, DIRECT_ECHO_ANSWERS);
    for (int i = 0; i < 100; i++) {  // another second
        clk.now += 10;
        for (int o = 2; o < 102; o++) tp.in.push_back(DataToClient(o, 0, 0, CtlBytes(Ctl{o, DIRECT_T_ECHO, 0, 2, 0, 1, {}})));
        Poll();
    }
    replies = (int)Sent(DIRECT_T_ECHO_REPLY).size();
    EXPECT_GE(replies, 19);
    EXPECT_LE(replies, 21);
    // On the channel the same for one peer.
    Start(1);
    Up(2);
    ChanEchoes(DIRECT_PING_REPLY);
    size_t n = 0;
    for (int i = 0; i < 100; i++) {  // one second
        clk.now += 10;
        rtc.Event(rtc.created(), DIRECT_EV_MESSAGE, EchoPing(DIRECT_PING_HEARING | DIRECT_PING_ECHO, i));
        Poll();
    }
    n = ChanEchoes(DIRECT_PING_REPLY).size();
    EXPECT_EQ(n, 4u);
}

TEST_F(PeerInfo, TenEchoesASecondAtMostAndEverybodyGetsATurn) {
    cfg.peer_rtt = 1;
    Start(1, VNET_DIRECT_OFF);
    const int peers = 40;
    std::map<int, int> count;
    std::vector<uint64_t> at;
    for (int i = 0; i < 1600; i++) {  // 16 s in 10 ms steps
        clk.now += 10;
        if (i % 50 == 0)
            for (int o = 2; o < 2 + peers; o++) SendTo(o);
        tp.in.push_back(B({RELAY_T_KEEPALIVE}));
        Poll();
        for (auto &e : Echoes()) {
            count[e.peer]++;
            at.push_back(clk.now);
        }
    }
    for (size_t i = 10; i < at.size(); i++) EXPECT_GE(at[i] - at[i - 10], 1000u) << "eleven within a second";
    EXPECT_GE(at.size(), 150u);
    EXPECT_EQ(count.size(), (size_t)peers);
    for (auto &c : count) {
        EXPECT_GE(c.second, 3) << c.first;
        EXPECT_LE(c.second, 5) << c.first;
    }
}

// An application asleep in vnet_wait() has to be woken often enough that an
// answer is not thrown away as its own stall.
TEST_F(PeerInfo, WaitDoesNotSleepThroughAnEcho) {
    cfg.peer_rtt = 1;
    Start(1, VNET_DIRECT_OFF);
    uint64_t due;
    SendTo(2);
    ASSERT_TRUE(vnet__direct_next_due(vnet__relay_direct(v), clk.now, &due));
    EXPECT_EQ(due, clk.now) << "an echo to send";
    Poll();
    ASSERT_TRUE(vnet__direct_next_due(vnet__relay_direct(v), clk.now, &due));
    EXPECT_EQ(due, clk.now + DIRECT_ECHO_LOOK_MS);
    EXPECT_EQ(vnet_wait(v, 10000), 0);
    EXPECT_EQ(tp.waited, (int)DIRECT_ECHO_LOOK_MS);
    // Answered, or given up: on to the next one.
    Rx(2, DIRECT_T_ECHO_REPLY, 0, Echoes().at(0).seq);
    ASSERT_TRUE(vnet__direct_next_due(vnet__relay_direct(v), clk.now, &due));
    EXPECT_EQ(due, clk.now + DIRECT_ECHO_MS);
}

TEST_F(PeerInfo, AMemberWhoIsGoneLosesItsRoundTripAndReason) {
    cfg.peer_rtt = 1;
    cfg.members = 1;
    Start(1, VNET_DIRECT_OFF);
    auto list = [&](uint16_t rev, std::vector<std::pair<int, int>> who) {
        Bytes f{RELAY_T_MEMBERS, (uint8_t)(rev >> 8), (uint8_t)rev, 0, (uint8_t)who.size()};
        for (auto &m : who) {
            f.push_back((uint8_t)m.first);
            f.push_back(0);
            f.push_back(0);
            f.push_back((uint8_t)m.second);
        }
        tp.in.push_back(f);
        Poll();
    };
    list(1, {{1, 1}, {2, 2}, {3, 3}});
    for (int o : {2, 3}) {
        int seq = Echo(o, 30);
        Rx(o, DIRECT_T_ECHO_REPLY, 0, seq);
        ASSERT_EQ(Info(o).rtt_ms, 30);
        ASSERT_EQ(Info(o).why, VNET_WHY_OFF_HERE);
    }
    list(2, {{1, 1}, {3, 3}});
    EXPECT_EQ(Info(2).rtt_ms, -1);
    EXPECT_EQ(Info(2).why, VNET_WHY_NONE);
    EXPECT_EQ(Info(3).rtt_ms, 30) << "the others keep theirs";
    // Somebody new at the address: nothing of the old one's.
    list(3, {{1, 1}, {2, 4}, {3, 3}});
    EXPECT_EQ(Info(2).rtt_ms, -1);
    // The same with a reason from an attempt.
    Start(1);
    list(1, {{1, 1}, {2, 2}});
    ASSERT_EQ(Fail(2, {{kMdns, kPublic}, {kMdns, kPublic}}), VNET_WHY_SAME_SITE);
    list(2, {{1, 1}, {2, 5}});
    EXPECT_EQ(Why(2), VNET_WHY_NONE) << "another member has the address now";
}

// The list of who is in the room, as the relay sends it: {address, id} each.
struct Members {
    static Bytes Frame(uint16_t rev, const std::vector<std::pair<int, int>> &who) {
        Bytes f{RELAY_T_MEMBERS, (uint8_t)(rev >> 8), (uint8_t)rev, 0, (uint8_t)who.size()};
        for (auto &m : who) {
            f.push_back((uint8_t)m.first);
            f.push_back(0);
            f.push_back(0);
            f.push_back((uint8_t)m.second);
        }
        return f;
    }
};

// The address has a new owner while our path to the old one still stands.
TEST_F(PeerInfo, TheNextOwnerOfAnAddressInheritsNothing) {
    cfg.peer_rtt = 1;
    cfg.members = 1;
    for (bool dropped : {false, true}) {
        Start(1);
        tp.in.push_back(Members::Frame(1, {{1, 1}, {2, 2}}));
        ASSERT_EQ(Fail(2, {{kMdns, kPublic}, {kMdns, kPublic}}), VNET_WHY_SAME_SITE);
        Run(DIRECT_BACKOFF_FIRST_MS, 2);
        Up(2);
        int seq = ChanEcho(30);
        rtc.Event(rtc.created(), DIRECT_EV_MESSAGE, EchoPing(DIRECT_PING_HEARING | DIRECT_PING_REPLY, seq));
        Poll();
        ASSERT_EQ(Info(2).rtt_ms, 30);
        Run(DIRECT_LATE_LIST_MS);  // (a path this old is the former member's)
        tp.in.push_back(Members::Frame(2, {{1, 1}, {2, 7}}));
        peers_ping = false;
        if (dropped) rtc.Event(rtc.created(), DIRECT_EV_DOWN);  // with the list
        Poll();
        EXPECT_EQ(Why(2), VNET_WHY_NONE);
        EXPECT_EQ(Info(2).rtt_ms, -1);
        // The old path is closed (since 0.10.0): nothing is said on it or heard.
        EXPECT_TRUE(rtc.last().closed);
        EXPECT_EQ(Path(2), VNET_PATH_RELAY);
        Run(DIRECT_SILENT_MS + 100);
        EXPECT_EQ(Why(2), VNET_WHY_NONE) << "not the former member's LOST";
        EXPECT_EQ(Info(2).attempts, 0);
        // The next attempt is with the new one, and says what it says.
        peers_ping = true;
        Run(DIRECT_BACKOFF_FIRST_MS);
        ASSERT_EQ(Fail(2, {{kMdns, kPublic}, {kMdns, kPublic}}), VNET_WHY_SAME_SITE);
        EXPECT_EQ(Info(2).attempts, 1);
    }
    // A member who goes takes the count along.
    Start(1);
    tp.in.push_back(Members::Frame(1, {{1, 1}, {2, 2}}));
    ASSERT_EQ(Fail(2, {{kMdns, kPublic}, {kMdns, kPublic}}), VNET_WHY_SAME_SITE);
    ASSERT_EQ(Info(2).attempts, 1);
    tp.in.push_back(Members::Frame(2, {{1, 1}, {2, 7}}));
    Poll();
    EXPECT_EQ(Info(2).attempts, 0);
}

// A relay up to 0.8.0 never sends a list.
TEST_F(PeerInfo, WithoutAListFromTheRelayEverythingStillShows) {
    cfg.peer_rtt = 1;
    cfg.members = 1;
    Start(1, VNET_DIRECT_OFF);
    int seq = Echo(2, 40);
    Rx(2, DIRECT_T_ECHO_REPLY, 0, seq);
    EXPECT_EQ(Info(2).rtt_ms, 40);
    EXPECT_EQ(Why(2), VNET_WHY_OFF_HERE);
}

// ---- the address changes hands: what is the former member's and what is not

class Handover : public PeerInfo {
protected:
    uint16_t rev = 0;
    // Start with a list on which 1, 2 (id `id`) are in the room.
    void Room(int octet = 1, int id = 2) {
        cfg.peer_rtt = 1;
        cfg.members = 1;
        Start(octet);
        rev = 0;
        List({{1, 1}, {2, id}});
    }
    void List(const std::vector<std::pair<int, int>> &who) {
        tp.in.push_back(Members::Frame(++rev, who));
        Poll();
    }
    // The round trip on the direct path to 2, as measured now.
    void ExpectMeasuredOnTheChannel() {
        ChanEchoes();  // (what went out before)
        int seq = ChanEcho(30);
        rtc.Event(rtc.created(), DIRECT_EV_MESSAGE, EchoPing(DIRECT_PING_HEARING | DIRECT_PING_REPLY, seq));
        Poll();
        ASSERT_EQ(Path(2), VNET_PATH_DIRECT);
        EXPECT_EQ(Info(2).rtt_ms, 30);
    }
};

// Our HELLO to the former member is unanswered; the new one answers it.
TEST_F(Handover, AWaitingHelloAnsweredByTheNewMemberIsItsOwn) {
    // (A program that polls once a second takes 8 s over its 8 HELLOs.)
    for (int polls : {0, 5}) {
        SCOPED_TRACE(polls);
        Room();
        SendTo(2);
        Poll();
        for (int i = 0; i < polls; i++) {
            clk.now += 1000;
            tp.in.push_back(B({RELAY_T_KEEPALIVE}));
            Poll();
        }
        ASSERT_EQ(Path(2), VNET_PATH_PROBING);
        if (polls) {  // the next of them, for Up() to answer
            tp.out.clear();
            clk.now += 1000;
            Poll();
        }
        List({{1, 1}, {2, 7}});
        Up(2);
        ExpectMeasuredOnTheChannel();
    }
}

// The list is late: the new member has connected before it arrives.
TEST_F(Handover, APathMadeBeforeALateListIsTheNewMembers) {
    for (int after : {0, 1000}) {
        SCOPED_TRACE(after);
        Room();
        Up(2);
        Run(after, 2);
        List({{1, 1}, {2, 7}});
        ExpectMeasuredOnTheChannel();
        peers_ping = false;
        Run(DIRECT_SILENT_MS + 100);
        EXPECT_EQ(Why(2), VNET_WHY_LOST) << "its own";
        peers_ping = true;
    }
}

// The new member asks us, and its HELLO and the list come in one poll.
TEST_F(Handover, AnAttemptBegunInTheSamePollIsTheNewMembers) {
    for (bool list_first : {true, false}) {
        SCOPED_TRACE(list_first);
        Room(5);
        List({{2, 2}, {5, 1}});
        SendTo(2);  // (for the echoes: there is game traffic)
        Poll();
        Rx(2, DIRECT_T_NOPE, 0, 0, {DIRECT_NO_NOT_NOW});
        ASSERT_EQ(Path(2), VNET_PATH_RELAY);
        clk.now += 50;
        Bytes list = Members::Frame(++rev, {{2, 7}, {5, 1}});
        Bytes hello = DataToClient(2, 0, 0, CtlBytes(Ctl{2, DIRECT_T_HELLO, 77, 0, 0, 1, kCaps}));
        tp.in.push_back(list_first ? list : hello);
        tp.in.push_back(list_first ? hello : list);
        Poll();
        ASSERT_EQ(Path(2), VNET_PATH_PROBING);
        Rx(2, DIRECT_T_OFFER, 77, 1, Sdp("their offer"));
        rtc.Event(rtc.created(), DIRECT_EV_DESCRIPTION, Str2Bytes("our answer"));
        Poll();
        rtc.Event(rtc.created(), DIRECT_EV_OPEN);
        rtc.Event(rtc.created(), DIRECT_EV_MESSAGE, Chan(0, 0, ""));
        Poll();
        ASSERT_EQ(Path(2), VNET_PATH_DIRECT);
        ExpectMeasuredOnTheChannel();
    }
}

TEST_F(Handover, ARefusalByTheNewMemberToAWaitingHelloShows) {
    Room();
    SendTo(2);
    Poll();
    uint32_t s = Sent(DIRECT_T_HELLO).at(0).session;
    List({{1, 1}, {2, 7}});
    Rx(2, DIRECT_T_NOPE, s, 0, {DIRECT_NO_OFF});
    EXPECT_EQ(Why(2), VNET_WHY_OFF_THERE);
}

// Somebody leaves while the game still sends to them for a moment; the next
// one inherits nothing of the attempt to nobody, and is asked.
TEST_F(Handover, AnAttemptAtAVacantAddressIsNotTheNextOnes) {
    Room();
    Up(2);
    Run(DIRECT_ATTEMPT_MS, 2);
    rtc.Event(rtc.created(), DIRECT_EV_DOWN);
    Poll();
    List({{1, 1}});
    Run(4000, 2);  // traffic counts for a while yet
    List({{1, 1}, {2, 7}});
    EXPECT_EQ(Why(2), VNET_WHY_NONE);
    EXPECT_EQ(Info(2).attempts, 0);
    tp.out.clear();
    Run(DIRECT_HELLO_START_MS, 2);
    EXPECT_FALSE(Sent(DIRECT_T_HELLO).empty()) << "no backoff of the former's";
}

// Turned down by the former member: that says nothing of the next.
TEST_F(Handover, ARefusalEndsWithTheMemberWhoRefused) {
    for (bool left_first : {false, true}) {
        Room();
        SendTo(2);
        Poll();
        Rx(2, DIRECT_T_NOPE, Sent(DIRECT_T_HELLO).at(0).session, 0, {DIRECT_NO_OFF});
        ASSERT_EQ(Why(2), VNET_WHY_OFF_THERE);
        if (left_first) List({{1, 1}});
        List({{1, 1}, {2, 7}});
        EXPECT_EQ(Why(2), VNET_WHY_NONE);
        tp.out.clear();
        Run(DIRECT_HELLO_START_MS + 100, 2);
        EXPECT_FALSE(Sent(DIRECT_T_HELLO).empty()) << left_first;
    }
}

// Whoever leaves and rejoins at will gets no more attempts for it.
TEST_F(Handover, LeavingAndRejoiningDoesNotRemoveTheBackoff) {
    Room();
    int id = 2;
    for (int i = 0; i < 200; i++) {  // 20 s, ten times a second
        List({{1, 1}});
        List({{1, 1}, {2, ++id}});
        SendTo(2);
        Run(50, 2);
        for (auto &h : Sent(DIRECT_T_HELLO)) {
            // It agrees, and sends a description that we refuse.
            Rx(2, DIRECT_T_HELLO, h.session, 0, kCaps);
            rtc.Event(rtc.created(), DIRECT_EV_DESCRIPTION, Str2Bytes("our offer"));
            Poll();
            Rx(2, DIRECT_T_ANSWER, h.session, 1, Str2Bytes("v=0\r\nm=audio 9 RTP/AVP 0\r\n"));
        }
        Run(50, 2);
    }
    EXPECT_GE(rtc.created(), 1);
    EXPECT_LE(rtc.created(), 3);
}

// ---- brief 21: no direct path to a member who has gone

class Gone : public Handover {
protected:
    // A list on which `octet` #id is among the departed, with `how`.
    void Left(int how, int id = 2, const std::vector<std::pair<int, int>> &here = {{1, 1}}) {
        Bytes f = Members::Frame(++rev, here);
        f[4] = (uint8_t)(here.size() + 1);
        for (uint8_t x : {2, how, 0, id}) f.push_back(x);
        tp.in.push_back(f);
        Poll();
    }
};

TEST_F(Gone, TheListIsAskedForWithoutMembersWhereDirectPathsAre) {
    cfg.members = 0;
    Start(1);
    int queries = 0;
    for (auto &f : first_out) queries += f == Bytes{RELAY_T_MEMBERS_QUERY, 0, 0};
    EXPECT_EQ(queries, 1);
    tp.in.push_back(Members::Frame(1, {{1, 1}, {2, 2}}));
    Poll();
    vnet_member who[8];
    EXPECT_EQ(vnet_members(v, who, 8), VNET_ENOTSUP) << "the game did not ask";
    vnet_member_event e;
    EXPECT_EQ(vnet_next_member_event(v, &e), 0);

    // Without direct paths nothing is asked for, until they are turned on.
    Start(1, VNET_DIRECT_OFF);
    EXPECT_TRUE(first_out.empty());
    tp.out.clear();
    ASSERT_EQ(vnet_set_direct(v, VNET_DIRECT_AUTO), VNET_OK);
    Poll();
    EXPECT_NE(std::find(tp.out.begin(), tp.out.end(), Bytes{RELAY_T_MEMBERS_QUERY, 0, 0}), tp.out.end());
}

TEST_F(Gone, APathToAMemberThatIsRemovedIsClosedWhateverItsAge) {
    for (int members : {0, 1}) {
        for (bool old : {false, true}) {
            SCOPED_TRACE(testing::Message() << members << old);
            Room();
            cfg.members = members;
            Start(1);
            rev = 0;
            List({{1, 1}, {2, 2}});
            Up(2);
            if (old) Run(DIRECT_LATE_LIST_MS + 100);
            vnet_stats was;
            vnet_get_stats(v, &was);
            tp.out.clear();
            Left(VNET_LEFT_REMOVED);
            EXPECT_TRUE(rtc.last().closed);
            EXPECT_EQ(Path(2), VNET_PATH_RELAY);
            EXPECT_TRUE(Sent(DIRECT_T_DOWN).empty()) << "nobody to tell";
            vnet_stats now;
            vnet_get_stats(v, &now);
            EXPECT_EQ(now.direct_down, was.direct_down + 1);
            // Nothing is asked on the strength of what was sent to it.
            Run(DIRECT_HELLO_START_MS + 100);
            EXPECT_TRUE(Sent(DIRECT_T_HELLO).empty());
        }
    }
}

TEST_F(Gone, AnAttemptWithARemovedMemberEnds) {
    Room();
    SendTo(2);
    Poll();
    Agree(2);
    ASSERT_EQ(Path(2), VNET_PATH_PROBING);
    Left(VNET_LEFT_REMOVED);
    EXPECT_TRUE(rtc.last().closed);
    EXPECT_EQ(Path(2), VNET_PATH_RELAY);
}

// The removed member's address has a new owner in the same list, and what is
// there is young: it may be the new one's, which is then asked to start again.
TEST_F(Gone, AYoungPathAtARemovedAddressIsClosedAndThePeerTold) {
    Room();
    Up(2);
    tp.out.clear();
    Left(VNET_LEFT_REMOVED, 2, {{1, 1}, {2, 7}});
    EXPECT_TRUE(rtc.last().closed);
    EXPECT_EQ(Sent(DIRECT_T_DOWN).size(), 1u);
}

// The same list again, and a later one that still names the departure, close
// nothing that has been set up since.
TEST_F(Gone, ARemovalIsActedOnOnce) {
    Room();
    Up(2);
    Left(VNET_LEFT_REMOVED);
    Left(VNET_LEFT_REMOVED, 2, {{1, 1}, {2, 7}});
    Run(DIRECT_HELLO_START_MS, 2);
    Up(2);
    int pc = rtc.created();
    Left(VNET_LEFT_REMOVED, 2, {{1, 1}, {2, 7}});
    EXPECT_FALSE(rtc.pcs.at(pc).closed);
    EXPECT_EQ(Path(2), VNET_PATH_DIRECT);
}

TEST_F(Gone, APathToAMemberThatLeftIsClosedUnlessItCanBeTheNextOnes) {
    for (bool old : {false, true}) {
        for (bool replaced : {false, true}) {
            SCOPED_TRACE(testing::Message() << old << replaced);
            Room();
            Up(2);
            if (old) Run(DIRECT_LATE_LIST_MS + 100);
            Left(VNET_LEFT_BYE, 2, replaced ? std::vector<std::pair<int, int>>{{1, 1}, {2, 7}}
                                            : std::vector<std::pair<int, int>>{{1, 1}});
            EXPECT_EQ(rtc.last().closed, old);
            EXPECT_EQ(Path(2), old ? VNET_PATH_RELAY : VNET_PATH_DIRECT);
        }
    }
}

// One who leaves just after setting the path up: the one list that says so finds
// it too young to close, and no other may come.
TEST_F(Gone, APathOfOneWhoLeavesAtOnceIsClosedOnceItIsOldEnough) {
    for (bool up : {false, true}) {
        SCOPED_TRACE(up);
        Room();
        if (up) Up(2);
        else Agree(2);
        int pc = rtc.created();
        Left(VNET_LEFT_BYE);
        EXPECT_FALSE(rtc.pcs.at(pc).closed) << "it could be a newcomer's";
        tp.out.clear();
        Run(DIRECT_LATE_LIST_MS + 100);
        EXPECT_TRUE(rtc.pcs.at(pc).closed);
        EXPECT_NE(Path(2), VNET_PATH_DIRECT);
        EXPECT_FALSE(Sent(DIRECT_T_DOWN).empty());
    }
}

TEST_F(Gone, ANewcomerWhoseListIsLateKeepsItsPath) {
    Room();
    Up(2);
    Left(VNET_LEFT_BYE);
    Run(1000);
    List({{1, 1}, {2, 7}});
    Run(DIRECT_LATE_LIST_MS * 2);
    EXPECT_FALSE(rtc.last().closed);
    EXPECT_EQ(Path(2), VNET_PATH_DIRECT);
}

// One who leaves, or is removed, can have sent a whole attempt just before. The
// list goes ahead of it here, and nothing we send has to reach them for it to
// succeed (a modified client takes what it needs from the network).
TEST_F(Gone, AnAttemptTheListOvertookIsClosedOnceItIsOldEnough) {
    for (int how : {VNET_LEFT_BYE, VNET_LEFT_REMOVED}) {
        for (bool before : {false, true}) {
            SCOPED_TRACE(testing::Message() << how << before);
            Room();
            if (before) Up(2);  // or it is the first there is
            Left(how);
            Run(DIRECT_LATE_LIST_MS + 100);
            for (int i = 0; i < 2; i++) {  // and so is the next one
                Run(DIRECT_HELLO_START_MS);
                Up(2);
                int pc = rtc.created();
                EXPECT_EQ(Path(2), VNET_PATH_DIRECT);
                Run(DIRECT_LATE_LIST_MS + 100);
                EXPECT_TRUE(rtc.pcs.at(pc).closed);
                EXPECT_NE(Path(2), VNET_PATH_DIRECT);
            }
        }
    }
}

// The same is so of a newcomer whose first messages are ahead of the list, until
// the list names it.
TEST_F(Gone, AnAttemptOfANewcomerAheadOfItsListIsKept) {
    Room();
    Left(VNET_LEFT_BYE);
    Up(2);
    int pc = rtc.created();
    Run(1000);
    List({{1, 1}, {2, 7}});
    Run(DIRECT_LATE_LIST_MS * 2);
    EXPECT_FALSE(rtc.pcs.at(pc).closed);
    EXPECT_EQ(Path(2), VNET_PATH_DIRECT);
}

// An address at which no list ever had anybody is no other.
TEST_F(Gone, NorDoesAnythingStayWithAnAddressThatNeverHadAnybody) {
    Start(1);
    rev = 0;
    List({{1, 1}});
    Up(2);
    int pc = rtc.created();
    Run(DIRECT_LATE_LIST_MS + 100);
    EXPECT_TRUE(rtc.pcs.at(pc).closed);
}

// Two removals at one address in one list: only the newer says anything new.
TEST_F(Gone, TwoRemovalsAtOneAddressAreEachActedOnOnce) {
    Room();
    auto list = [&](int id) {  // 2#id is here; 2#7 and before it 2#2 were removed
        Bytes f = Members::Frame(++rev, {{1, 1}, {2, id}});
        f[4] = 4;
        for (uint8_t x : {2, 4, 0, 7, 2, 4, 0, 2}) f.push_back(x);
        tp.in.push_back(f);
        Poll();
    };
    list(9);
    Up(2);
    int pc = rtc.created();
    for (int i = 0; i < 3; i++) list(9);
    EXPECT_FALSE(rtc.pcs.at(pc).closed);
    EXPECT_EQ(Path(2), VNET_PATH_DIRECT);
}

// A new member at an address is not held up by what the former one asked for.
TEST_F(Gone, TheNextMembersHelloStartsAnAttemptAtOnce) {
    Room();
    Rx(2, DIRECT_T_HELLO, 0, 0, kCaps);
    ASSERT_EQ(Path(2), VNET_PATH_PROBING);
    Run(DIRECT_LATE_LIST_MS + 100);
    List({{1, 1}, {2, 7}});
    int before = rtc.created();
    tp.out.clear();
    Rx(2, DIRECT_T_HELLO, 0, 0, kCaps);
    EXPECT_EQ(Path(2), VNET_PATH_PROBING);
    EXPECT_TRUE(Sent(DIRECT_T_NOPE).empty()) << before;
}

// Nor is one asked for on behalf of a member who has gone.
TEST_F(Gone, NothingIsOwedToAMemberWhoHasGone) {
    Room();
    Rx(2, DIRECT_T_HELLO, 0, 0, kCaps);
    Rx(2, DIRECT_T_NOPE, Sent(DIRECT_T_HELLO).at(0).session);
    Rx(2, DIRECT_T_HELLO, 0, 0, kCaps);  // too soon: we shall ask
    ASSERT_EQ(Sent(DIRECT_T_NOPE).size(), 1u);
    List({{1, 1}});
    Run(DIRECT_HELLO_START_MS * 2);
    EXPECT_TRUE(Sent(DIRECT_T_HELLO).empty());
}

// The first list says who is here, not that anybody is new.
TEST_F(Handover, TheFirstListForgetsNothing) {
    cfg.members = 1;
    Start(1);
    rev = 0;
    ASSERT_EQ(Fail(2, {{kMdns, kPublic}, {kMdns, kPublic}}), VNET_WHY_SAME_SITE);
    List({{1, 1}, {2, 2}});
    EXPECT_EQ(Why(2), VNET_WHY_SAME_SITE);
    EXPECT_EQ(Info(2).attempts, 1);
}

// A list that is late about a member who has already refused us costs one more
// question, not one after another.
TEST_F(Handover, ALateListAfterARefusalIsOneMoreQuestion) {
    Room();
    List({{1, 1}});
    SendTo(2);
    Poll();
    Rx(2, DIRECT_T_NOPE, Sent(DIRECT_T_HELLO).at(0).session, 0, {DIRECT_NO_OFF});
    List({{1, 1}, {2, 7}});
    int asked = 0;
    for (int i = 0; i < 600; i++) {  // a minute
        Run(100, 2);
        for (auto &h : Sent(DIRECT_T_HELLO)) {
            asked++;
            Rx(2, DIRECT_T_NOPE, h.session, 0, {DIRECT_NO_OFF});
        }
    }
    EXPECT_EQ(asked, 1);
    EXPECT_EQ(Why(2), VNET_WHY_OFF_THERE);
}

// ---- one member against the others' round trips

// With more players than turns, it gets no more turns than anybody else.
TEST_F(PeerInfo, AMemberThatFlipsItsPathDoesNotJumpTheQueue) {
    cfg.peer_rtt = 1;
    Start(1);
    Up(2);
    int pc = rtc.created();
    rtc.pcs.at(pc).sent.clear();
    std::map<int, int> count;
    bool hears = true;
    for (int i = 0; i < 2000; i++) {  // 20 s in 10 ms steps
        clk.now += 10;
        if (i % 50 == 0)
            for (int o = 3; o < 27; o++) SendTo(o);
        if (i % 10 == 0) {
            hears = !hears;
            rtc.Event(pc, DIRECT_EV_MESSAGE, Ping(hears ? DIRECT_PING_HEARING : 0));
            SendTo(2);
        }
        tp.in.push_back(B({RELAY_T_KEEPALIVE}));
        Poll();
        for (auto &e : Echoes()) count[e.peer]++;
        for (auto &m : rtc.pcs.at(pc).sent)
            if (m.size() == 7 && (m[4] & DIRECT_PING_ECHO)) count[2]++;
        rtc.pcs.at(pc).sent.clear();
    }
    for (int o = 3; o < 27; o++) EXPECT_GE(count[o], 7) << o;
    EXPECT_LE(count[2], 9) << "ten a second for 25 players";
}

TEST_F(PeerInfo, AMemberThatFlipsItsPathDoesNotStopTheOthersBeingMeasured) {
    cfg.peer_rtt = 1;
    Start(1);
    Up(2);
    int pc = rtc.created();
    rtc.pcs.at(pc).sent.clear();
    std::map<int, int> count;
    int attacker = 0;
    bool hears = true;
    for (int i = 0; i < 2000; i++) {  // 20 s in 10 ms steps
        clk.now += 10;
        if (i % 50 == 0)
            for (int o = 3; o <= 7; o++) SendTo(o);
        if (i % 10 == 0) {  // "I hear you", "I don't", ...
            hears = !hears;
            rtc.Event(pc, DIRECT_EV_MESSAGE, Ping(hears ? DIRECT_PING_HEARING : 0));
            SendTo(2);
        }
        tp.in.push_back(B({RELAY_T_KEEPALIVE}));
        Poll();
        for (auto &e : Echoes()) (e.peer == 2 ? attacker : count[e.peer])++;
        for (auto &m : rtc.pcs.at(pc).sent)
            if (m.size() == 7 && (m[4] & DIRECT_PING_ECHO)) attacker++;
        rtc.pcs.at(pc).sent.clear();
    }
    for (int o = 3; o <= 7; o++) EXPECT_GE(count[o], 9) << o;
    EXPECT_LE(attacker, 22) << "one a second at most";
    EXPECT_GE(attacker, 9);
}

}  // namespace
