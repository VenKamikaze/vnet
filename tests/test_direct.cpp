// SPDX-License-Identifier: MIT
// Direct peer paths (src/direct.c) with fake peer connections and a fake
// clock. The first part drives one context by hand, playing the relay, the
// other members and the browser; the second (DirectRoom) lets several real
// contexts find each other through a small in-memory room.
#include "direct_test_util.h"

extern unsigned long g_alloc_calls;

namespace {

const Bytes kCaps{DIRECT_CAP_RTC};
constexpr int kPort = 5000;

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
        vnet_poll(v);
        ASSERT_EQ(vnet_status(v, nullptr), VNET_STATUS_READY);
        sock = vnet_open(v, kPort);
        tp.out.clear();
    }

    void Poll() { vnet_poll(v); }
    // Let time pass in steps short enough not to be a suspension, answering
    // the keepalives, optionally with game traffic from `peer` through the relay.
    void Run(uint64_t ms, int traffic_from = 0) {
        uint64_t end = clk.now + ms;
        while (clk.now < end) {
            clk.now += std::min<uint64_t>(50, end - clk.now);
            tp.in.push_back(B({RELAY_T_KEEPALIVE}));
            if (traffic_from) tp.in.push_back(DataToClient(traffic_from, kPort, kPort, {'x'}));
            Poll();
        }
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
            Rx(peer, DIRECT_T_ANSWER, s, 1, Str2Bytes("their answer"));
        } else {
            EXPECT_EQ(h[0].session, 0u);
            s = next_session++;
            Rx(peer, DIRECT_T_HELLO, s, 0, kCaps);
            EXPECT_EQ(rtc.created(), before) << "a connection before there is an offer";
            Rx(peer, DIRECT_T_OFFER, s, 1, Str2Bytes("their offer"));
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
    TestClockState clk;
    vnet *v = nullptr;
    int self = 0, sock = -1;
    uint32_t next_session = 0x01020304;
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
    Rx(1, DIRECT_T_OFFER, 9, 1, Str2Bytes("sdp"));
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
    Rx(1, DIRECT_T_HELLO, 9, 0, kCaps);  // our answer was lost
    EXPECT_EQ(Sent(DIRECT_T_HELLO).size(), 1u);
    Rx(1, DIRECT_T_OFFER, 9, 1, Str2Bytes("sdp"));
    ASSERT_EQ(rtc.created(), 1);
    EXPECT_FALSE(rtc.last().offerer);
    EXPECT_EQ(rtc.last().remote, std::vector<std::string>{"sdp"});
}

TEST_F(Direct, UnsolicitedMessagesCreateNothing) {
    // A hostile member with everything but our agreement, in every role and state.
    for (int octet : {1, 5}) {
        Start(octet);
        for (uint32_t session : {0u, 1u, 0xffffffffu}) {
            for (int seq : {0, 1, 63, 64, 65535}) {
                Rx(3, DIRECT_T_OFFER, session, seq, Str2Bytes("v=0"));
                Rx(3, DIRECT_T_ANSWER, session, seq, Str2Bytes("v=0"));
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
        Rx(3, DIRECT_T_OFFER, ours, 1, Str2Bytes("v=0"));
        Rx(3, DIRECT_T_ANSWER, ours, 1, Str2Bytes("v=0"));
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
    Rx(2, DIRECT_T_ANSWER, s, 1, Str2Bytes("early"));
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
    Rx(1, DIRECT_T_OFFER, 5, 1, Str2Bytes("sdp"));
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
    Up(2);
    Run(30000);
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
    // And some more times in case the other side is still waiting for ours.
    Run(5000);
    EXPECT_EQ(rtc.last().sent.size(), 2u + DIRECT_MAX_SENDS);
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
    // It may have to wait for one of our proofs before it switches.
    Run(2500, 2);
    EXPECT_EQ(Path(2), VNET_PATH_DIRECT);
    // The tail of what it sent before it switched is no reason either, however
    // often that happens.
    for (int i = 0; i < 5; i++) {
        Run(1100);
        rtc.Event(1, DIRECT_EV_MESSAGE, Chan(kPort, kPort, "x"));
        Run(100);
        Run(800, 2);
        EXPECT_EQ(Path(2), VNET_PATH_DIRECT) << i;
    }
    Run(1100);
    rtc.Event(1, DIRECT_EV_MESSAGE, Chan(kPort, kPort, "x"));
    Run(100);
    Run(1000, 2);
    EXPECT_EQ(Path(2), VNET_PATH_DIRECT);
    Run(150, 2);
    EXPECT_EQ(Path(2), VNET_PATH_RELAY);
    EXPECT_EQ(Sent(DIRECT_T_DOWN).size(), 1u);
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
    Rx(1, DIRECT_T_OFFER, 0xabcdef, 1, Str2Bytes("new"));
    EXPECT_EQ(rtc.created(), 2);
}

TEST_F(Direct, ANewSessionClosesTheOldConnectionEvenWhenItIsTooEarlyToStart) {
    Start(3);
    Rx(1, DIRECT_T_HELLO, 7, 0, kCaps);
    Rx(1, DIRECT_T_OFFER, 7, 1, Str2Bytes("sdp"));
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
    EXPECT_TRUE(Sent().empty());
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
        Rx(1, DIRECT_T_OFFER, s, 1, Str2Bytes("sdp"));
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
    Rx(1, DIRECT_T_OFFER, 5, 1, Str2Bytes("sdp"));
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
    unsigned long before = g_alloc_calls;
    int sent0 = rtc.n_sent;
    for (int i = 0; i < 500; i++) {
        vnet_sendto(v, sock, "payload", 7, &to);
        vnet_poll(v);
        vnet_recvfrom(v, sock, buf, sizeof buf, nullptr);
        clk.now += 5;
    }
    EXPECT_EQ(g_alloc_calls, before);
    EXPECT_EQ(rtc.n_sent, sent0 + 500);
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
        int octet = 0, sock = -1;
        std::map<int, std::pair<Member *, int>> link;  // pc -> the other end
        std::vector<std::string> got;
    };

    void TearDown() override {
        for (auto &m : members) vnet_destroy(m->v);
        for (auto &m : members) EXPECT_EQ(m->rtc.open_count(), 0);
    }

    static Bytes Sdp(int octet, int pc, const char *kind) {
        std::string s = std::string(kind) + " " + std::to_string(octet) + " " + std::to_string(pc) + " ";
        return Str2Bytes(s + std::string(2500, '='));  // three fragments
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
            if (l == m->link.end() || (channel_loss && Roll(channel_loss))) return;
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
        if (relay_loss && Roll(relay_loss)) return;
        for (auto &m : members)
            if (m->octet == f[4]) {
                Bytes g = f;
                g[4] = (uint8_t)from->octet;
                if (relay_reorder && Roll(50)) m->tp.in.push_front(g);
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
        for (auto &m : members) {
            vnet_poll(m->v);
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
    int relay_loss = 0, channel_loss = 0, relayed = 0;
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

}  // namespace
