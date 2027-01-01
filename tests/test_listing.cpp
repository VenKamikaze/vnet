// SPDX-License-Identifier: MIT
// The room list (doco/17-room-list.md): the checks of vnet_listing, and the
// client's side of the frames, with a hand-moved clock and a scripted
// transport. The same against the real relay is in test_relay_integration.cpp.
#include "relay_test_util.h"

#include <deque>

extern "C" {
#include "listing.h"
}

extern unsigned long g_alloc_calls;

namespace {

struct ListTp {
    int state = RELAY_TP_OPEN;
    std::deque<Bytes> in;
    std::vector<Bytes> out;
    int send_rc = 0;
    int sends = 0;  // attempts, failed ones too
};

int TpState(void *p) { return static_cast<ListTp *>(p)->state; }
int TpSend(void *p, const uint8_t *f, size_t n) {
    auto *t = static_cast<ListTp *>(p);
    t->sends++;
    if (t->send_rc < 0) return t->send_rc;
    t->out.emplace_back(f, f + n);
    return 0;
}
int TpRecv(void *p, uint8_t *buf, size_t cap) {
    auto *t = static_cast<ListTp *>(p);
    if (t->in.empty()) return VNET_EAGAIN;
    Bytes b = t->in.front();
    t->in.pop_front();
    if (b.size() > cap) return VNET_EMSGSIZE;
    memcpy(buf, b.data(), b.size());
    return (int)b.size();
}
void TpDestroy(void *) {}

const relay_transport_ops kWs = {"relay-ws", 0, TpState, TpSend, TpRecv, TpDestroy, nullptr, nullptr, nullptr};
const relay_transport_ops kUdpStyle = {"relay-udp", RELAY_TPF_UDP_STYLE, TpState, TpSend, TpRecv, TpDestroy,
                                       nullptr, nullptr, nullptr};

vnet_listing Listing(const char *game, const char *info = nullptr, const char *url = nullptr, int max = 0,
                     int host_away = 0) {
    vnet_listing l{};
    l.listed = 1;
    l.game = game;
    l.info = info;
    l.join_url = url;
    l.max_players = max;
    l.host_not_playing = host_away;
    return l;
}

bool IsListingFrame(const Bytes &f) {
    return !f.empty() && (f[0] == RELAY_T_LISTING || f[0] == RELAY_T_ROOM_INFO || f[0] == RELAY_T_ROOM_LINK);
}

Bytes Ack(uint16_t rev, uint8_t which, uint8_t result = 0) {
    return Bytes{RELAY_T_LISTING_ACK, (uint8_t)(rev >> 8), (uint8_t)rev, which, result};
}

Bytes ListingFrame(uint16_t rev, int flags, int max, const std::string &game) {
    Bytes f{RELAY_T_LISTING, (uint8_t)(rev >> 8), (uint8_t)rev, (uint8_t)flags, (uint8_t)max, (uint8_t)game.size()};
    return Cat(f, Str2Bytes(game));
}

Bytes PartFrame(uint8_t type, uint16_t rev, const std::string &s) {
    Bytes f{type, (uint8_t)(rev >> 8), (uint8_t)rev, (uint8_t)(s.size() >> 8), (uint8_t)s.size()};
    return Cat(f, Str2Bytes(s));
}

const char *kUrl = "https://play.example.org/?join={code}";

class Listing_ : public VnetTest {
protected:
    void TearDown() override { vnet_destroy(v); }

    vnet *Make(const vnet_listing *l = nullptr, const char *room = nullptr,
               const relay_transport_ops *ops = &kWs, int *err = nullptr) {
        vnet_config cfg;
        vnet_config_init(&cfg);
        cfg.backend = VNET_BACKEND_RELAY_WS;
        cfg.room = room;
        cfg.ignore_env = 1;
        cfg.clock = TestClockFn;
        cfg.clock_user = &clk;
        cfg.keepalive_ms = 5000;
        cfg.listing = l;
        return vnet__create_with_relay_transport(&cfg, ops, &tp, err);
    }
    void Enter(int octet = 1) {
        vnet_poll(v);
        tp.in.push_back(RoomFrame(tp.out.at(0), octet, "WXYZ23"));
        vnet_poll(v);
        ASSERT_EQ(vnet_status(v, nullptr), VNET_STATUS_READY);
    }
    void Start(const vnet_listing *l = nullptr) {
        v = Make(l);
        ASSERT_NE(v, nullptr);
        Enter();
    }
    // Poll after `ms`; the listing frames that went out.
    std::vector<Bytes> Poll(uint64_t ms = 0) {
        size_t from = tp.out.size();
        // In steps, so that the context does not take it for a suspension, with
        // the relay answering keepalives.
        while (ms > 500) {
            clk.now += 500;
            ms -= 500;
            tp.in.push_back(B({RELAY_T_KEEPALIVE}));
            vnet_poll(v);
        }
        clk.now += ms;
        tp.in.push_back(B({RELAY_T_KEEPALIVE}));
        vnet_poll(v);
        std::vector<Bytes> got;
        for (size_t i = from; i < tp.out.size(); i++)
            if (IsListingFrame(tp.out[i])) got.push_back(tp.out[i]);
        return got;
    }
    std::vector<Bytes> Answer(const Bytes &ack) {
        tp.in.push_back(ack);
        return Poll();
    }
    vnet_status_info Status() {
        vnet_status_info st;
        vnet_status(v, &st);
        return st;
    }
    int State() { return Status().listing; }
    int Set(const vnet_listing &l) { return vnet_set_listing(v, &l); }

    ListTp tp;
    TestClockState clk;
    vnet *v = nullptr;
};

using V = std::vector<Bytes>;

// ------------------------------------------------------------- the checks

std::string Repeat(const std::string &s, size_t n) {
    std::string out;
    for (size_t i = 0; i < n; i++) out += s;
    return out;
}

std::string UrlOfLength(size_t n) {
    std::string u = "https://a.example/?j={code}&p=";
    return u + std::string(n - u.size(), 'p');
}

TEST_F(Listing_, EachLimitOfTheGameName) {
    Start();
    for (const std::string &good : {std::string("x"), std::string(32, 'g'), std::string(" a b "), std::string("~!\"<>")}) {
        EXPECT_EQ(Set(Listing(good.c_str())), VNET_OK) << good;
    }
    for (const std::string &bad : {std::string(), std::string(33, 'g'), std::string("   "), std::string("a\nb"),
                                   std::string("a\tb"), std::string("a\x7f"), std::string("Sp\xc3\xbcl")}) {
        EXPECT_EQ(Set(Listing(bad.c_str())), VNET_EINVAL) << bad;
    }
    EXPECT_EQ(Set(Listing(nullptr)), VNET_EINVAL);
}

TEST_F(Listing_, EachLimitOfTheTextAndThePlayerLimit) {
    Start();
    for (const std::string &good : {std::string(), std::string(100, 'a'), Repeat("\xf0\x9f\x98\x80", 100),
                                    Repeat("\xc3\xbc", 100), std::string("<b> & \"c\""),
                                    std::string("\xc2\xa0\xe2\x80\x8b\xe2\x80\x8d\xe2\x80\xaf\xe2\x80\xa7\xe2\x81\xaa")}) {
        EXPECT_EQ(Set(Listing("g", good.c_str())), VNET_OK) << good;
    }
    std::vector<std::string> bad = {
        std::string(101, 'a'), Repeat("\xf0\x9f\x98\x80", 101), Repeat("\xc3\xbc", 101), std::string(401, 'a'),
        std::string("\xff"), std::string("a\xc3"), std::string("\x80"), std::string("\xc0\xaf"),
        std::string("\xe0\x80\xaf"), std::string("\xed\xa0\x80"), std::string("\xf4\x90\x80\x80"),
        std::string("\xf8\x88\x80\x80\x80"), std::string("\xe2\x28\xa1")};
    // C0, DEL, C1, line and paragraph separators, direction marks, embeddings,
    // overrides and isolates.
    for (const char *c : {"\x01", "\t", "\n", "\r", "\x1b", "\x7f", "\xc2\x80", "\xc2\x85", "\xc2\x9f", "\xe2\x80\xa8",
                          "\xe2\x80\xa9", "\xd8\x9c", "\xe2\x80\x8e", "\xe2\x80\x8f", "\xe2\x80\xaa", "\xe2\x80\xab",
                          "\xe2\x80\xac", "\xe2\x80\xad", "\xe2\x80\xae", "\xe2\x81\xa6", "\xe2\x81\xa7",
                          "\xe2\x81\xa8", "\xe2\x81\xa9"})
        bad.push_back(std::string("a") + c + "b");
    for (const std::string &s : bad) EXPECT_EQ(Set(Listing("g", s.c_str())), VNET_EINVAL) << s;
    EXPECT_EQ(Set(Listing("g", nullptr, nullptr, 255)), VNET_OK);
    EXPECT_EQ(Set(Listing("g", nullptr, nullptr, 256)), VNET_EINVAL);
    EXPECT_EQ(Set(Listing("g", nullptr, nullptr, -1)), VNET_EINVAL);
}

TEST_F(Listing_, EachRuleOfTheJoinLink) {
    Start();
    static_assert(VNET_MAX_JOIN_URL == 1024, "the limit");
    for (const std::string &good :
         {std::string(), std::string("https://play.example.org/{code}"), std::string("HttpS://A:443?{code}"),
          std::string("http://[2001:db8::1]:80#{code}"), UrlOfLength(1024),
          std::string("https://a.example/?f=Bob's.wad&data=%2Ffiles%2Fa.pak&x=a,b;c:@d+e=(f)!*~$[]&j={code}")}) {
        EXPECT_EQ(Set(Listing("g", nullptr, good.c_str())), VNET_OK) << good;
    }
    std::vector<std::string> bad = {
        UrlOfLength(1025),
        "https://a.example/",
        "https://a.example/{code}{code}",
        "https://a.example/{code}/{",
        "https://a.example/}{code}",
        "https://a.example/{CODE}",
        "https://a.example/?j=%7Bcode%7D",
        "https://{code}.example/",
        "https://a.example{code}",
        "https://a.example:{code}/",
        "https://a.example@evil.example/{code}",
        "https://user@a.example/{code}",
        "javascript:alert(1)//{code}",
        "ftp://a.example/{code}",
        "//a.example/{code}",
        "https:/a.example/{code}",
        "https:///{code}",
        "a.example/{code}",
        " https://a.example/{code}",
    };
    for (const char *c : {" ", "\"", "<", ">", "\\", "^", "`", "|", "\n", "\t", "\x01", "\x7f", "\xc3\xbc"})
        bad.push_back(std::string("https://a.example/") + c + "{code}");
    for (const std::string &s : bad) EXPECT_EQ(Set(Listing("g", nullptr, s.c_str())), VNET_EINVAL) << s;
}

TEST_F(Listing_, ABadFieldChangesNothingAndAnUnlistedOneIgnoresTheRest) {
    Start();
    ASSERT_EQ(Set(Listing("Doom", "map 1")), VNET_OK);
    ASSERT_EQ(Poll().size(), 1u);
    EXPECT_EQ(Set(Listing("Doom", "a\nb")), VNET_EINVAL);
    EXPECT_EQ(Answer(Ack(1, RELAY_T_LISTING)), V{PartFrame(RELAY_T_ROOM_INFO, 1, "map 1")});
    vnet_listing off{};
    off.game = "\n";
    off.max_players = -5;
    off.join_url = "nonsense";
    EXPECT_EQ(Set(off), VNET_OK);
    EXPECT_EQ(vnet_set_listing(v, nullptr), VNET_OK);
    EXPECT_EQ(vnet_set_listing(nullptr, nullptr), VNET_EINVAL);
}

TEST_F(Listing_, OnlyTheCreatorOfARelayRoom) {
    vnet_listing l = Listing("Doom");
    // From the configuration.
    int err = 0;
    EXPECT_EQ(Make(&l, "ABCDEF", &kWs, &err), nullptr);
    EXPECT_EQ(err, VNET_EINVAL);
    for (int backend : {VNET_BACKEND_UDP, VNET_BACKEND_LOOPBACK}) {
        vnet_config cfg;
        vnet_config_init(&cfg);
        cfg.backend = backend;
        cfg.ignore_env = 1;
        cfg.listing = &l;
        err = 0;
        EXPECT_EQ(vnet_create(&cfg, &err), nullptr);
        EXPECT_EQ(err, VNET_EINVAL);
        // An unlisted one is fine anywhere, and setting one is not.
        vnet_listing off{};
        cfg.listing = &off;
        vnet *u = vnet_create(&cfg, &err);
        ASSERT_NE(u, nullptr);
        EXPECT_EQ(vnet_set_listing(u, &l), VNET_ENOTSUP);
        EXPECT_EQ(vnet_set_listing(u, nullptr), VNET_ENOTSUP);
        vnet_status_info st;
        vnet_status(u, &st);
        EXPECT_EQ(st.listing, VNET_LISTING_NONE);
        vnet_destroy(u);
    }
    vnet_listing bad = Listing("");
    EXPECT_EQ(Make(&bad, nullptr, &kWs, &err), nullptr);
    EXPECT_EQ(err, VNET_EINVAL);
    // A joiner.
    vnet_listing off{};
    v = Make(&off, "ABCDEF");
    ASSERT_NE(v, nullptr);
    EXPECT_EQ(Set(l), VNET_ENOTSUP);
    Enter(2);
    EXPECT_EQ(Set(l), VNET_ENOTSUP);
    EXPECT_EQ(vnet_set_listing(v, nullptr), VNET_ENOTSUP);
    EXPECT_TRUE(Poll(10000).empty());
}

// ------------------------------------------------------------- the frames

TEST_F(Listing_, FromTheConfigurationItGoesOutOnceInTheRoomOnePartAtATime) {
    std::string game = "UT2004", info = "instagib", url = kUrl;
    vnet_listing l = Listing(game.c_str(), info.c_str(), url.c_str(), 16, 1);
    v = Make(&l);
    ASSERT_NE(v, nullptr);
    game = info = url = "overwritten";  // copied
    EXPECT_EQ(State(), VNET_LISTING_PENDING);
    Enter();
    ASSERT_EQ(tp.out.size(), 2u);  // the handshake, and the LISTING with the ROOM
    EXPECT_EQ(tp.out[1], ListingFrame(1, 0x0f, 16, "UT2004"));
    EXPECT_EQ(State(), VNET_LISTING_PENDING);
    // The long frames only after the answer, one after the other.
    EXPECT_EQ(Answer(Ack(1, RELAY_T_ROOM_INFO)), V{});  // not what was asked
    EXPECT_EQ(Answer(Ack(1, RELAY_T_LISTING)), V{PartFrame(RELAY_T_ROOM_INFO, 1, "instagib")});
    EXPECT_EQ(Answer(Ack(1, RELAY_T_LISTING)), V{});
    EXPECT_EQ(Answer(Ack(1, RELAY_T_ROOM_INFO)), V{PartFrame(RELAY_T_ROOM_LINK, 1, kUrl)});
    EXPECT_EQ(State(), VNET_LISTING_PENDING);
    EXPECT_EQ(Answer(Ack(1, RELAY_T_ROOM_LINK)), V{});
    EXPECT_EQ(State(), VNET_LISTING_LISTED);
    EXPECT_EQ(Status().listing_refused, 0);
    EXPECT_TRUE(Poll(30000).empty());
}

TEST_F(Listing_, OverUdpTheFramesCarryTheToken) {
    v = Make(nullptr, nullptr, &kUdpStyle);
    Enter();
    ASSERT_EQ(Set(Listing("g", "x")), VNET_OK);
    Bytes token;
    for (int i = 0; i < RELAY_TOKEN_LEN; i++) token.push_back((uint8_t)(0xA0 + i));
    V got = Poll();
    ASSERT_EQ(got.size(), 1u);
    Bytes plain = ListingFrame(1, 0x05, 0, "g");
    EXPECT_EQ(got[0], Cat(Cat(B({RELAY_T_LISTING}), token), Bytes(plain.begin() + 1, plain.end())));
    got = Answer(Ack(1, RELAY_T_LISTING));
    ASSERT_EQ(got.size(), 1u);
    plain = PartFrame(RELAY_T_ROOM_INFO, 1, "x");
    EXPECT_EQ(got[0], Cat(Cat(B({RELAY_T_ROOM_INFO}), token), Bytes(plain.begin() + 1, plain.end())));
}

TEST_F(Listing_, TheLongestPartsAreSentWhole) {
    v = Make(nullptr, nullptr, &kUdpStyle);
    Enter();
    std::string info = Repeat("\xf0\x9f\x98\x80", 100), url = UrlOfLength(1024), game(32, 'g');
    ASSERT_EQ(Set(Listing(game.c_str(), info.c_str(), url.c_str())), VNET_OK);
    V got = Poll();
    ASSERT_EQ(got.size(), 1u);
    EXPECT_EQ(got[0].size(), 54u);  // at most this much goes to a relay that has not answered
    got = Answer(Ack(1, RELAY_T_LISTING));
    ASSERT_EQ(got.size(), 1u);
    EXPECT_EQ(got[0].size(), 421u);
    got = Answer(Ack(1, RELAY_T_ROOM_INFO));
    ASSERT_EQ(got.size(), 1u);
    EXPECT_EQ(got[0].size(), 1045u);
    EXPECT_EQ(std::string(got[0].end() - 1024, got[0].end()), url);
}

TEST_F(Listing_, ALostFrameAndALostAnswerAreMadeGoodByRepeating) {
    Start();
    ASSERT_EQ(Set(Listing("g", "x")), VNET_OK);
    Bytes first = ListingFrame(1, 0x05, 0, "g"), info = PartFrame(RELAY_T_ROOM_INFO, 1, "x");
    EXPECT_EQ(Poll(), V{first});  // lost
    EXPECT_EQ(Poll(999), V{});
    EXPECT_EQ(Poll(1), V{first});  // the answer to this one is lost
    EXPECT_EQ(Poll(1000), V{first});
    EXPECT_EQ(Answer(Ack(1, RELAY_T_LISTING)), V{info});  // lost
    // The relay is known to know the frames: every 2 s from here, without end.
    EXPECT_EQ(Poll(1999), V{});
    EXPECT_EQ(Poll(1), V{info});
    for (int i = 0; i < 20; i++) EXPECT_EQ(Poll(2000), V{info}) << i;
    EXPECT_EQ(State(), VNET_LISTING_PENDING);
    EXPECT_EQ(Answer(Ack(1, RELAY_T_ROOM_INFO)), V{});
    EXPECT_EQ(State(), VNET_LISTING_LISTED);
}

TEST_F(Listing_, AnOldRelayIsUnsupportedAfterFiveTriesAndIsAskedSlowlyFromThen) {
    Start();
    ASSERT_EQ(Set(Listing("g", "x", kUrl)), VNET_OK);
    int sent = 0;
    for (int ms = 0; ms < 4999; ms += 100) sent += (int)Poll(ms ? 100 : 0).size();
    EXPECT_EQ(sent, 5);
    EXPECT_EQ(State(), VNET_LISTING_PENDING);
    EXPECT_EQ(Poll(200), V{});
    EXPECT_EQ(State(), VNET_LISTING_UNSUPPORTED);
    EXPECT_EQ(Status().state, VNET_STATUS_READY);
    // Every 30 s from then on, with what is wanted by then, under a new rev.
    EXPECT_EQ(Poll(28000), V{});
    EXPECT_EQ(Poll(2000), V{ListingFrame(1, 0x0d, 0, "g")});
    EXPECT_EQ(Set(Listing("h")), VNET_OK);
    EXPECT_EQ(State(), VNET_LISTING_UNSUPPORTED);
    EXPECT_EQ(Poll(29000), V{});  // not before its time
    EXPECT_EQ(Poll(1000), V{ListingFrame(2, 0x01, 0, "h")});
    EXPECT_EQ(State(), VNET_LISTING_UNSUPPORTED);
    EXPECT_EQ(Poll(30000), V{ListingFrame(2, 0x01, 0, "h")});
}

// The relay has the room on its page, and only its answers were lost or late.
TEST_F(Listing_, ALateAnswerCountsAndTheOtherPartsFollow) {
    Start();
    ASSERT_EQ(Set(Listing("g", "x", kUrl)), VNET_OK);
    Poll(6000);
    ASSERT_EQ(State(), VNET_LISTING_UNSUPPORTED);
    EXPECT_EQ(Answer(Ack(1, RELAY_T_LISTING)), V{PartFrame(RELAY_T_ROOM_INFO, 1, "x")});
    EXPECT_EQ(State(), VNET_LISTING_PENDING);
    EXPECT_EQ(Answer(Ack(1, RELAY_T_ROOM_INFO)), V{PartFrame(RELAY_T_ROOM_LINK, 1, kUrl)});
    Answer(Ack(1, RELAY_T_ROOM_LINK));
    EXPECT_EQ(State(), VNET_LISTING_LISTED);
}

TEST_F(Listing_, TakingOffGoesAtOnceWhateverIsGoingOn) {
    Bytes gone = ListingFrame(2, 0, 0, "");
    // Before the first answer.
    Start();
    ASSERT_EQ(Set(Listing("g", "x")), VNET_OK);
    ASSERT_EQ(Poll().size(), 1u);
    ASSERT_EQ(vnet_set_listing(v, nullptr), VNET_OK);
    EXPECT_EQ(State(), VNET_LISTING_PENDING);
    EXPECT_EQ(Poll(), V{gone});  // not after the 2 s between changes
    // Five times a second apart, then every 30 s, and never NONE unconfirmed.
    for (int i = 0; i < 4; i++) {
        EXPECT_EQ(Poll(999), V{});
        EXPECT_EQ(Poll(1), V{gone});
    }
    EXPECT_EQ(State(), VNET_LISTING_PENDING);
    EXPECT_EQ(Poll(1000), V{});
    EXPECT_EQ(State(), VNET_LISTING_UNSUPPORTED);
    EXPECT_EQ(Poll(30000), V{gone});
    EXPECT_EQ(Answer(Ack(1, RELAY_T_LISTING)), V{});  // of the old rev
    EXPECT_EQ(State(), VNET_LISTING_UNSUPPORTED);
    EXPECT_EQ(Answer(Ack(2, RELAY_T_LISTING)), V{});
    EXPECT_EQ(State(), VNET_LISTING_NONE);
    EXPECT_EQ(Poll(60000), V{});
}

TEST_F(Listing_, TakingOffAfterGivingUpCountingAndListingAgain) {
    Start();
    ASSERT_EQ(Set(Listing("g")), VNET_OK);
    Poll(6000);
    ASSERT_EQ(State(), VNET_LISTING_UNSUPPORTED);
    ASSERT_EQ(vnet_set_listing(v, nullptr), VNET_OK);
    EXPECT_EQ(State(), VNET_LISTING_PENDING);
    EXPECT_EQ(Poll(), V{ListingFrame(2, 0, 0, "")});
    // Listed again before that is answered: it waits its turn.
    ASSERT_EQ(Set(Listing("g")), VNET_OK);
    EXPECT_EQ(Poll(1000), V{ListingFrame(2, 0, 0, "")});
    EXPECT_EQ(Answer(Ack(2, RELAY_T_LISTING)), V{});
    EXPECT_EQ(Poll(2000), V{ListingFrame(3, 0x01, 0, "g")});
}

TEST_F(Listing_, TakingOffMidRevisionOnAKnownRelay) {
    Start();
    ASSERT_EQ(Set(Listing("g", "x", kUrl)), VNET_OK);
    Poll();
    Answer(Ack(1, RELAY_T_LISTING));  // the text is on its way
    ASSERT_EQ(vnet_set_listing(v, nullptr), VNET_OK);
    Bytes gone = ListingFrame(2, 0, 0, "");
    EXPECT_EQ(Poll(), V{gone});
    EXPECT_EQ(Answer(Ack(1, RELAY_T_ROOM_INFO)), V{});
    for (int i = 0; i < 10; i++) EXPECT_EQ(Poll(2000), V{gone}) << i;  // every 2 s, without end
    EXPECT_EQ(State(), VNET_LISTING_PENDING);
    Answer(Ack(2, RELAY_T_LISTING));
    EXPECT_EQ(State(), VNET_LISTING_NONE);
}

TEST_F(Listing_, ARefusedChangeCanStillBeTakenOff) {
    Start();
    ASSERT_EQ(Set(Listing("g")), VNET_OK);
    Poll();
    Answer(Ack(1, RELAY_T_LISTING));
    ASSERT_EQ(Set(Listing("h")), VNET_OK);
    Poll(2000);
    Answer(Ack(2, RELAY_T_LISTING, 1));
    EXPECT_EQ(State(), VNET_LISTING_UNSUPPORTED);
    ASSERT_EQ(vnet_set_listing(v, nullptr), VNET_OK);
    EXPECT_EQ(Poll(), V{ListingFrame(3, 0, 0, "")});
}

// A hidden tab: one poll a second, and a text that is new at every one. The
// link, which goes last, still gets there, and so do later texts.
TEST_F(Listing_, ATextThatAlwaysChangesDoesNotKeepTheLinkFromBeingSent) {
    Start();
    int links = 0, newest_text = 0;
    size_t seen = tp.out.size();
    for (int i = 0; i < 30; i++) {
        std::string info = std::to_string(i);
        ASSERT_EQ(Set(Listing("g", info.c_str(), kUrl)), VNET_OK);
        clk.now += 1000;
        vnet_poll(v);
        for (; seen < tp.out.size(); seen++) {
            const Bytes &f = tp.out[seen];
            if (!IsListingFrame(f)) continue;
            uint16_t rev = (uint16_t)((f[1] << 8) | f[2]);
            if (f[0] == RELAY_T_ROOM_LINK) links++;
            if (f[0] == RELAY_T_ROOM_INFO) newest_text = std::stoi(std::string(f.begin() + 5, f.end()));
            tp.in.push_back(Ack(rev, f[0]));  // the relay's answer, for the next poll
        }
        tp.in.push_back(B({RELAY_T_KEEPALIVE}));
    }
    EXPECT_GE(links, 5);
    EXPECT_GE(newest_text, 25);
}

// A path that loses large packets: the link never arrives. Later changes still
// go, after it has had its five tries.
TEST_F(Listing_, APartThatNeverArrivesDoesNotHoldUpLaterChanges) {
    Start();
    ASSERT_EQ(Set(Listing("g", "one", kUrl)), VNET_OK);
    ASSERT_EQ(Poll(), V{ListingFrame(1, 13, 0, "g")});
    ASSERT_EQ(Answer(Ack(1, RELAY_T_LISTING)), V{PartFrame(RELAY_T_ROOM_INFO, 1, "one")});
    ASSERT_EQ(Answer(Ack(1, RELAY_T_ROOM_INFO)), V{PartFrame(RELAY_T_ROOM_LINK, 1, kUrl)});
    ASSERT_EQ(Set(Listing("g", "two", kUrl)), VNET_OK);
    for (int i = 2; i <= LISTING_SENDS; i++)
        ASSERT_EQ(Poll(LISTING_RETRY_MS), V{PartFrame(RELAY_T_ROOM_LINK, 1, kUrl)}) << i;
    EXPECT_TRUE(Poll(LISTING_RETRY_MS - 100).empty()) << "the last try is given its time";
    EXPECT_EQ(State(), VNET_LISTING_PENDING);
    EXPECT_EQ(Poll(100), V{ListingFrame(2, 13, 0, "g")});
    EXPECT_EQ(Answer(Ack(2, RELAY_T_LISTING)), V{PartFrame(RELAY_T_ROOM_INFO, 2, "two")});
    EXPECT_EQ(Answer(Ack(2, RELAY_T_ROOM_INFO)), V{PartFrame(RELAY_T_ROOM_LINK, 2, kUrl)});
    // With nothing newer to say, it goes on being tried.
    for (int i = 0; i < 2 * LISTING_SENDS; i++)
        ASSERT_EQ(Poll(LISTING_RETRY_MS), V{PartFrame(RELAY_T_ROOM_LINK, 2, kUrl)}) << i;
    EXPECT_EQ(State(), VNET_LISTING_PENDING);
    // And a change made then goes at the next repeat's time.
    ASSERT_EQ(Set(Listing("g", "three", kUrl)), VNET_OK);
    EXPECT_EQ(Poll(LISTING_RETRY_MS), V{ListingFrame(3, 13, 0, "g")});
}

TEST_F(Listing_, AttemptsAreCountedPerSendNotByTime) {
    Start();
    ASSERT_EQ(Set(Listing("g")), VNET_OK);
    ASSERT_EQ(Poll().size(), 1u);
    clk.now += 600000;  // suspended
    tp.in.push_back(B({RELAY_T_KEEPALIVE}));
    size_t before = tp.out.size();
    vnet_poll(v);
    EXPECT_EQ(State(), VNET_LISTING_PENDING);
    EXPECT_GT(tp.out.size(), before);
    // A send that fails is an attempt too.
    tp.send_rc = VNET_EAGAIN;
    for (int i = 0; i < 100; i++) Poll(100);
    EXPECT_EQ(State(), VNET_LISTING_UNSUPPORTED);
    EXPECT_EQ(Status().state, VNET_STATUS_READY);
}

TEST_F(Listing_, TheAnswerInTheSamePollAsTheLastTryCounts) {
    Start();
    ASSERT_EQ(Set(Listing("g")), VNET_OK);
    Poll();
    for (int i = 0; i < 4; i++) ASSERT_EQ(Poll(1000).size(), 1u);
    clk.now += 1000;
    tp.in.push_back(Ack(1, RELAY_T_LISTING));
    vnet_poll(v);
    EXPECT_EQ(State(), VNET_LISTING_LISTED);
}

TEST_F(Listing_, APageThatIsOffIsUnsupported) {
    for (int result : {2, 1, 9}) {
        tp = ListTp();
        Start();
        ASSERT_EQ(Set(Listing("g", "x")), VNET_OK);
        Poll();
        EXPECT_EQ(Answer(Ack(1, RELAY_T_LISTING, (uint8_t)result)), V{});
        EXPECT_EQ(State(), VNET_LISTING_UNSUPPORTED) << result;
        EXPECT_EQ(Poll(10000), V{});
        vnet_destroy(v);
        v = nullptr;
    }
}

TEST_F(Listing_, ARefusedPartSetsItsBitAndTheRestGoesOn) {
    Start();
    ASSERT_EQ(Set(Listing("g", "x", kUrl)), VNET_OK);
    Poll();
    Answer(Ack(1, RELAY_T_LISTING));
    EXPECT_EQ(Answer(Ack(1, RELAY_T_ROOM_INFO, 2)), V{PartFrame(RELAY_T_ROOM_LINK, 1, kUrl)});
    Answer(Ack(1, RELAY_T_ROOM_LINK, 2));
    EXPECT_EQ(State(), VNET_LISTING_LISTED);
    EXPECT_EQ(Status().listing_refused, VNET_LISTING_NO_INFO | VNET_LISTING_NO_LINK);
    // The next change: the bits stay until the relay says otherwise, and go for
    // a part that is no longer there.
    ASSERT_EQ(Set(Listing("g", "y")), VNET_OK);
    EXPECT_EQ(Poll(2000), V{ListingFrame(2, 0x05, 0, "g")});
    EXPECT_EQ(Status().listing_refused, VNET_LISTING_NO_INFO);
    Answer(Ack(2, RELAY_T_LISTING));
    Answer(Ack(2, RELAY_T_ROOM_INFO, 0));
    EXPECT_EQ(Status().listing_refused, 0);
    EXPECT_EQ(State(), VNET_LISTING_LISTED);
    // A link refused as bad (1) sets its bit too.
    ASSERT_EQ(Set(Listing("g", nullptr, kUrl)), VNET_OK);
    Poll(2000);
    Answer(Ack(3, RELAY_T_LISTING));
    Answer(Ack(3, RELAY_T_ROOM_LINK, 1));
    EXPECT_EQ(Status().listing_refused, VNET_LISTING_NO_LINK);
}

TEST_F(Listing_, TheSameAgainDoesNothingAndChangesGoOutEveryTwoSeconds) {
    Start();
    ASSERT_EQ(Set(Listing("g", "0")), VNET_OK);
    Poll();
    Answer(Ack(1, RELAY_T_LISTING));
    Answer(Ack(1, RELAY_T_ROOM_INFO));
    for (int i = 0; i < 100; i++) {
        ASSERT_EQ(Set(Listing("g", "0")), VNET_OK);
        ASSERT_EQ(Poll(100), V{});
    }
    // A change after a quiet time goes at once; the next waits, newest first.
    ASSERT_EQ(Set(Listing("g", "1")), VNET_OK);
    EXPECT_EQ(Poll(), V{ListingFrame(2, 0x05, 0, "g")});
    Answer(Ack(2, RELAY_T_LISTING));
    Answer(Ack(2, RELAY_T_ROOM_INFO));
    ASSERT_EQ(Set(Listing("g", "2")), VNET_OK);
    EXPECT_EQ(State(), VNET_LISTING_PENDING);
    EXPECT_EQ(Poll(100), V{});
    ASSERT_EQ(Set(Listing("g", "3")), VNET_OK);
    EXPECT_EQ(Poll(1899), V{});
    EXPECT_EQ(Poll(1), V{ListingFrame(3, 0x05, 0, "g")});
    EXPECT_EQ(Answer(Ack(3, RELAY_T_LISTING)), V{PartFrame(RELAY_T_ROOM_INFO, 3, "3")});
    // Changed and changed back before its turn: nothing to say.
    Answer(Ack(3, RELAY_T_ROOM_INFO));
    ASSERT_EQ(Set(Listing("g", "4")), VNET_OK);
    ASSERT_EQ(Set(Listing("g", "3")), VNET_OK);
    EXPECT_EQ(Poll(5000), V{});
    EXPECT_EQ(State(), VNET_LISTING_LISTED);
}

TEST_F(Listing_, AChangeWhileOneIsOnItsWay) {
    Start();
    ASSERT_EQ(Set(Listing("a")), VNET_OK);
    Poll();
    // Before the first answer the first stays in flight: the relay is not yet
    // known, and its five tries are counted on one frame.
    ASSERT_EQ(Set(Listing("b")), VNET_OK);
    EXPECT_EQ(Poll(1000), V{ListingFrame(1, 0x01, 0, "a")});
    EXPECT_EQ(Poll(1000), V{ListingFrame(1, 0x01, 0, "a")});
    EXPECT_EQ(Answer(Ack(1, RELAY_T_LISTING)), V{ListingFrame(2, 0x01, 0, "b")});
    // Known now, and still a newer one waits for the answer to this one.
    ASSERT_EQ(Set(Listing("c")), VNET_OK);
    EXPECT_EQ(Poll(2000), V{ListingFrame(2, 0x01, 0, "b")});
    EXPECT_EQ(Answer(Ack(2, RELAY_T_LISTING)), V{ListingFrame(3, 0x01, 0, "c")});
    EXPECT_EQ(State(), VNET_LISTING_PENDING);
    Answer(Ack(3, RELAY_T_LISTING));
    EXPECT_EQ(State(), VNET_LISTING_LISTED);
}

TEST_F(Listing_, AContentThatChangesAllTheTimeStillFindsAnOldRelay) {
    Start();
    for (int i = 0; i < 80; i++) {
        std::string info = std::to_string(i);
        ASSERT_EQ(Set(Listing("g", info.c_str())), VNET_OK);
        Poll(100);
    }
    EXPECT_EQ(State(), VNET_LISTING_UNSUPPORTED);
}

TEST_F(Listing_, TakingTheRoomOff) {
    Start();
    // Never sent: nothing to take back.
    ASSERT_EQ(Set(Listing("g")), VNET_OK);
    ASSERT_EQ(vnet_set_listing(v, nullptr), VNET_OK);
    EXPECT_EQ(Poll(5000), V{});
    EXPECT_EQ(State(), VNET_LISTING_NONE);
    ASSERT_EQ(Set(Listing("g", "x", kUrl, 4)), VNET_OK);
    Poll();
    Answer(Ack(1, RELAY_T_LISTING));
    Answer(Ack(1, RELAY_T_ROOM_INFO));
    Answer(Ack(1, RELAY_T_ROOM_LINK));
    vnet_listing off{};
    ASSERT_EQ(Set(off), VNET_OK);
    EXPECT_EQ(State(), VNET_LISTING_PENDING);
    Bytes gone = ListingFrame(2, 0, 0, "");
    EXPECT_EQ(Poll(), V{gone});
    EXPECT_EQ(Poll(2000), V{gone});  // until it is answered
    EXPECT_EQ(Answer(Ack(2, RELAY_T_LISTING)), V{});
    EXPECT_EQ(State(), VNET_LISTING_NONE);
    EXPECT_EQ(Poll(10000), V{});
}

TEST_F(Listing_, AFailedSessionHasNoListing) {
    Start();
    ASSERT_EQ(Set(Listing("g")), VNET_OK);
    Poll();
    Answer(Ack(1, RELAY_T_LISTING));
    ASSERT_EQ(State(), VNET_LISTING_LISTED);
    tp.in.push_back(ErrorFrame(Bytes{}, RELAY_E_CLOSED));
    vnet_poll(v);
    EXPECT_EQ(Status().state, VNET_STATUS_FAILED);
    EXPECT_EQ(State(), VNET_LISTING_NONE);
    EXPECT_EQ(Set(Listing("h")), VNET_OK);
    size_t before = tp.out.size();
    clk.now += 5000;
    vnet_poll(v);
    EXPECT_EQ(tp.out.size(), before);
}

// A new session is a new room: the fallback of RELAY_AUTO, or the next context.
int OpenSecond(vnet *, const void *arg, const relay_transport_ops **ops, void **tp) {
    *ops = &kWs;
    *tp = *static_cast<ListTp *const *>(arg);
    return 0;
}

TEST_F(Listing_, TheFallbackTransportsRoomIsListedFromTheStart) {
    ListTp first;
    first.state = RELAY_TP_CONNECTING;
    ListTp *second = &tp;
    vnet_listing l = Listing("g");
    vnet_config cfg;
    vnet_config_init(&cfg);
    cfg.backend = VNET_BACKEND_RELAY_AUTO;
    cfg.ignore_env = 1;
    cfg.clock = TestClockFn;
    cfg.clock_user = &clk;
    cfg.listing = &l;
    v = vnet__create_with_relay_fallback(&cfg, &kWs, &first, 3000, OpenSecond, &second, sizeof second, nullptr);
    ASSERT_NE(v, nullptr);
    first.state = RELAY_TP_FAILED;
    vnet_poll(v);
    Enter();
    ASSERT_EQ(tp.out.size(), 2u);
    EXPECT_EQ(tp.out[1], ListingFrame(1, 0x01, 0, "g"));
    EXPECT_TRUE(first.out.empty());
}

#ifdef VNET_TEST_COUNT_ALLOCS
TEST_F(Listing_, NoAllocationPerPollOrChange) {
    Start();
    tp.out.reserve(1000);
    unsigned long allocs = 0;
    for (int i = 0; i < 50; i++) {
        std::string info = std::to_string(i);
        clk.now += 2000;
        unsigned long before = g_alloc_calls;
        vnet_listing l = Listing("g", info.c_str(), kUrl);
        vnet_set_listing(v, &l);
        vnet_poll(v);
        vnet_status(v, nullptr);
        allocs += g_alloc_calls - before;
    }
    EXPECT_EQ(allocs, 0u);  // (the transport's own copies use operator new, which is not counted)
}
#endif

// vnet_wait() does not sleep past the next listing frame. (Over a real socket,
// with a frozen clock: the wait is for the time left until the repeat.)
TEST_F(Listing_, WaitWakesForTheNextFrame) {
    FakeRelay relay;
    std::string addr = relay.addr();
    vnet_config cfg = RelayUdpConfig(relay, &clk);
    cfg.relay = addr.c_str();
    vnet_listing l = Listing("g");
    cfg.listing = &l;
    v = vnet_create(&cfg, nullptr);
    ASSERT_NE(v, nullptr);
    Bytes req, f;
    ASSERT_TRUE(relay.RecvType(RELAY_T_CREATE, &req));
    relay.Send(RoomFrame(req, 1, "ABCDEF"));
    while (vnet_status(v, nullptr) != VNET_STATUS_READY) vnet_poll(v);
    ASSERT_TRUE(relay.RecvType(RELAY_T_LISTING, &f));
    auto t0 = std::chrono::steady_clock::now();
    EXPECT_EQ(vnet_wait(v, 4000), 0);
    auto took = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
    EXPECT_GE(took, 900);
    EXPECT_LT(took, 3500) << "slept until the keepalive, or the full time";
    // Taking the room off waits for nothing: neither does vnet_wait().
    ASSERT_EQ(vnet_set_listing(v, nullptr), VNET_OK);
    t0 = std::chrono::steady_clock::now();
    EXPECT_EQ(vnet_wait(v, 4000), 0);
    took = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
    EXPECT_LT(took, 500);
}

// A relay that does not know the frames, over UDP: it says nothing to them.
TEST_F(Listing_, OverUdpARelayThatIgnoresTheFramesIsUnsupported) {
    FakeRelay relay;
    std::string addr = relay.addr();
    vnet_config cfg = RelayUdpConfig(relay, &clk);
    cfg.relay = addr.c_str();
    vnet_listing l = Listing("g", "x", kUrl);
    cfg.listing = &l;
    v = vnet_create(&cfg, nullptr);
    ASSERT_NE(v, nullptr);
    Bytes req, f;
    ASSERT_TRUE(relay.RecvType(RELAY_T_CREATE, &req));
    relay.Send(RoomFrame(req, 1, "ABCDEF"));
    while (vnet_status(v, nullptr) != VNET_STATUS_READY) vnet_poll(v);
    int listings = 0, others = 0;
    for (int i = 0; i < 100; i++) {
        clk.now += 100;
        relay.Send(B({RELAY_T_KEEPALIVE}));
        vnet_poll(v);
        while (relay.TryRecv(&f)) {
            if (f[0] == RELAY_T_LISTING) listings++;
            else if (IsListingFrame(f)) others++;
        }
    }
    EXPECT_EQ(listings, LISTING_SENDS);
    EXPECT_EQ(others, 0) << "a long frame went to a relay that had not answered";
    vnet_status_info st;
    EXPECT_EQ(vnet_status(v, &st), VNET_STATUS_READY);
    EXPECT_EQ(st.listing, VNET_LISTING_UNSUPPORTED);
}

}  // namespace
