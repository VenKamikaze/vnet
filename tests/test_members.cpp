// SPDX-License-Identifier: MIT
// Who is in the room (doco/19-member-notices.md): the client's side, with a
// hand-moved clock and a scripted transport. The same against the real relay is
// in test_relay_integration.cpp.
#include "relay_test_util.h"

#include <deque>
#include <memory>

extern "C" {
#include "members.h"
}

extern unsigned long g_alloc_calls;

namespace {

struct ListTp {
    std::deque<Bytes> in;
    std::vector<Bytes> out;
};

int TpState(void *) { return RELAY_TP_OPEN; }
int TpSend(void *p, const uint8_t *f, size_t n) {
    static_cast<ListTp *>(p)->out.emplace_back(f, f + n);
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

// An entry of MEMBERS.
struct E {
    int octet, how, id;
};

Bytes Members(uint16_t rev, const std::vector<E> &es) {
    Bytes f{RELAY_T_MEMBERS, (uint8_t)(rev >> 8), (uint8_t)rev, (uint8_t)(es.size() >> 8), (uint8_t)es.size()};
    for (const E &e : es) {
        f.push_back((uint8_t)e.octet);
        f.push_back((uint8_t)e.how);
        f.push_back((uint8_t)(e.id >> 8));
        f.push_back((uint8_t)e.id);
    }
    return f;
}

Bytes Query(uint16_t rev) { return Bytes{RELAY_T_MEMBERS_QUERY, (uint8_t)(rev >> 8), (uint8_t)rev}; }

// "+2#2b" joined, already there; "+3#3" joined since; "-2#2:1" left, with why.
std::string Text(const vnet_member_event &e) {
    EXPECT_EQ(e.member.addr.family, VNET_AF_IPV4);
    EXPECT_EQ(e.member.addr.bytes[0], 10);
    EXPECT_EQ(e.member.addr.port, 0);
    std::string s = e.type == VNET_MEMBER_JOINED ? "+" : e.type == VNET_MEMBER_LEFT ? "-" : "?";
    s += std::to_string(e.member.addr.bytes[3]) + "#" + std::to_string(e.member.id);
    if (e.type == VNET_MEMBER_LEFT) {
        EXPECT_EQ(e.before, 0);
        s += ":" + std::to_string(e.why);
    } else {
        EXPECT_EQ(e.why, 0);
        if (e.before) s += "b";
    }
    return s;
}

std::string Events(vnet *v) {
    std::string out;
    vnet_member_event e;
    int guard = 0;
    while (vnet_next_member_event(v, &e) == 1 && ++guard < 1000) out += (out.empty() ? "" : " ") + Text(e);
    return out;
}

// "3: 1#1 2#2 3#3", or the error.
std::string Who(vnet *v) {
    vnet_member m[256];
    int n = vnet_members(v, m, 256);
    if (n < 0) return n == VNET_EAGAIN ? "eagain" : n == VNET_ENOTSUP ? "enotsup" : "error";
    std::string s = std::to_string(n) + ":";
    for (int i = 0; i < n; i++) s += " " + std::to_string(m[i].addr.bytes[3]) + "#" + std::to_string(m[i].id);
    return s;
}

class Members_ : public VnetTest {
protected:
    void TearDown() override { vnet_destroy(v); }

    vnet_config Config(int members = 1) {
        vnet_config cfg;
        vnet_config_init(&cfg);
        cfg.backend = VNET_BACKEND_RELAY_WS;
        cfg.ignore_env = 1;
        cfg.clock = TestClockFn;
        cfg.clock_user = &clk;
        cfg.keepalive_ms = 5000;
        cfg.members = members;
        return cfg;
    }
    // A context in a room, as 10.0.0.<octet>.
    void Start(int octet = 2, int members = 1, const relay_transport_ops *ops = &kWs) {
        vnet_destroy(v);
        tp = ListTp();
        vnet_config cfg = Config(members);
        v = vnet__create_with_relay_transport(&cfg, ops, &tp, nullptr);
        ASSERT_NE(v, nullptr);
        vnet_poll(v);
        tp.in.push_back(RoomFrame(tp.out.at(0), octet, "WXYZ23"));
        vnet_poll(v);
        ASSERT_EQ(vnet_status(v, nullptr), VNET_STATUS_READY);
    }
    // The queries that have gone out since the last call.
    std::vector<Bytes> Queries() {
        std::vector<Bytes> got;
        for (; seen < tp.out.size(); seen++) {
            const Bytes &f = tp.out[seen];
            if (!f.empty() && f[0] == RELAY_T_MEMBERS_QUERY) got.push_back(f);
        }
        return got;
    }
    // Poll after `ms`, the relay answering keepalives; the queries that went out.
    std::vector<Bytes> Poll(uint64_t ms = 0) {
        // In steps, so that the context does not take it for a suspension.
        while (ms > 500) {
            clk.now += 500;
            ms -= 500;
            tp.in.push_back(B({RELAY_T_KEEPALIVE}));
            vnet_poll(v);
        }
        clk.now += ms;
        tp.in.push_back(B({RELAY_T_KEEPALIVE}));
        vnet_poll(v);
        return Queries();
    }
    std::vector<Bytes> Take(const Bytes &list) {
        tp.in.push_back(list);
        return Poll();
    }

    ListTp tp;
    size_t seen = 0;
    TestClockState clk;
    vnet *v = nullptr;

    void SetUp() override { seen = 0; }
};

using V = std::vector<Bytes>;

TEST_F(Members_, AsksAcknowledgesAndReports) {
    Start();
    EXPECT_EQ(Queries(), V{Query(0)}) << "as soon as it is in the room";
    EXPECT_EQ(Who(v), "eagain");
    EXPECT_EQ(Events(v), "");
    EXPECT_EQ(Take(Members(5, {{1, 0, 1}, {2, 0, 2}, {3, 0, 3}})), V{Query(5)}) << "acknowledged at once";
    EXPECT_EQ(Who(v), "3: 1#1 2#2 3#3");
    EXPECT_EQ(Events(v), "+1#1b +3#3b") << "never this context itself";
    EXPECT_EQ(Events(v), "");

    // A buffer too small for all: the count all the same, and nothing past it.
    vnet_member two[3];
    memset(two, 0x5a, sizeof two);
    EXPECT_EQ(vnet_members(v, two, 2), 3);
    EXPECT_EQ(two[1].addr.bytes[3], 2);
    EXPECT_EQ(two[2].id, 0x5a5a5a5au);
    EXPECT_EQ(vnet_members(v, nullptr, 0), 3);

    // A join, and each way of leaving.
    Take(Members(6, {{1, 0, 1}, {2, 0, 2}, {3, 0, 3}, {4, 0, 4}}));
    EXPECT_EQ(Events(v), "+4#4") << "joined since: not before";
    Take(Members(9, {{2, 0, 2}, {1, VNET_LEFT_BYE, 1}, {3, VNET_LEFT_CLOSED, 3}, {4, VNET_LEFT_TIMED_OUT, 4}}));
    EXPECT_EQ(Events(v), "-1#1:1 -3#3:2 -4#4:3");
    EXPECT_EQ(Who(v), "1: 2#2");
}

TEST_F(Members_, AReusedAddressIsAnotherPlayer) {
    Start();
    Take(Members(1, {{1, 0, 1}, {2, 0, 2}, {3, 0, 3}}));
    Events(v);
    Take(Members(3, {{1, 0, 1}, {2, 0, 2}, {3, 0, 4}, {3, VNET_LEFT_CLOSED, 3}}));
    EXPECT_EQ(Events(v), "-3#3:2 +3#4");
    // Every departure before any arrival, whatever the addresses: the game
    // never counts more than are there.
    Take(Members(5, {{2, 0, 2}, {3, 0, 4}, {4, 0, 5}, {1, VNET_LEFT_BYE, 1}}));
    EXPECT_EQ(Events(v), "-1#1:1 +4#5");
}

TEST_F(Members_, RemovedByTheHostIsAReason) {
    Start();
    Take(Members(1, {{1, 0, 1}, {2, 0, 2}, {3, 0, 3}}));
    Events(v);
    Take(Members(2, {{1, 0, 1}, {2, 0, 2}, {3, VNET_LEFT_REMOVED, 3}}));
    EXPECT_EQ(Events(v), "-3#3:4");
}

// Lists are the whole truth: what was missed, or not looked at, adds up.
TEST_F(Members_, MissedListsAndALatePoller) {
    Start();
    Take(Members(1, {{1, 0, 1}, {2, 0, 2}, {3, 0, 3}}));
    // The game has not looked yet. 3 goes, 4 comes and goes, 5 comes.
    Take(Members(2, {{1, 0, 1}, {2, 0, 2}, {3, VNET_LEFT_BYE, 3}}));
    Take(Members(3, {{1, 0, 1}, {2, 0, 2}, {4, 0, 4}, {3, VNET_LEFT_BYE, 3}}));
    EXPECT_EQ(Events(v), "+1#1b +4#4") << "3 was never told, so its going is not either";
    Take(Members(8, {{1, 0, 1}, {2, 0, 2}, {5, 0, 6}, {6, VNET_LEFT_BYE, 7}, {4, VNET_LEFT_TIMED_OUT, 4}}));
    EXPECT_EQ(Events(v), "-4#4:3 +5#6") << "6 came and went unseen";
}

// Before: of those in the first list, whenever the game hears of them.
TEST_F(Members_, BeforeIsAboutTheFirstList) {
    Start();
    Take(Members(1, {{1, 0, 1}, {2, 0, 2}, {3, 0, 3}}));
    Take(Members(2, {{1, 0, 1}, {2, 0, 2}, {3, 0, 4}, {5, 0, 5}}));
    EXPECT_EQ(Events(v), "+1#1b +3#4 +5#5");
}

// A newer relay may know other ways to go. The list counts all the same.
TEST_F(Members_, AWayOfLeavingItDoesNotKnowIsUnknown) {
    for (int how : {VNET_LEFT_REMOVED + 1, 255}) {
        SCOPED_TRACE(how);
        Start();
        Take(Members(1, {{1, 0, 1}, {2, 0, 2}, {3, 0, 3}}));
        EXPECT_EQ(Events(v), "+1#1b +3#3b");
        Take(Members(2, {{1, 0, 1}, {2, 0, 2}, {4, 0, 4}, {3, how, 3}}));
        EXPECT_EQ(vnet_members(v, nullptr, 0), 3);
        EXPECT_EQ(Events(v), "-3#3:0 +4#4");
    }
}

TEST_F(Members_, MoreGoneThanTheListSays) {
    Start();
    std::vector<E> many{{2, 0, 2}};
    for (int o = 3; o <= 13; o++) many.push_back({o, 0, o});
    Take(Members(1, many));
    Events(v);
    // Eleven go; the relay names the latest eight.
    std::vector<E> after{{2, 0, 2}};
    for (int o = 13; o >= 6; o--) after.push_back({o, VNET_LEFT_BYE, o});
    Take(Members(2, after));
    EXPECT_EQ(Events(v), "-3#3:0 -4#4:0 -5#5:0 -6#6:1 -7#7:1 -8#8:1 -9#9:1 -10#10:1 -11#11:1 -12#12:1 -13#13:1");
    // A departure of another stay at the same address explains nothing.
    Take(Members(3, {{2, 0, 2}, {3, 0, 20}}));
    Events(v);
    Take(Members(4, {{2, 0, 2}, {3, VNET_LEFT_BYE, 19}}));
    EXPECT_EQ(Events(v), "-3#20:0");
}

TEST_F(Members_, AnOlderListIsIgnoredAndARepeatAcknowledged) {
    Start();
    Queries();
    Take(Members(0xfffe, {{1, 0, 1}, {2, 0, 2}}));
    Events(v);
    EXPECT_EQ(Take(Members(0xfffe, {{1, 0, 1}, {2, 0, 2}})), V{Query(0xfffe)}) << "the acknowledgement was lost";
    EXPECT_EQ(Events(v), "");
    // Newer, across the wrap of the 16-bit revision.
    EXPECT_EQ(Take(Members(2, {{1, 0, 1}, {2, 0, 2}, {3, 0, 3}})), V{Query(2)});
    EXPECT_EQ(Events(v), "+3#3");
    // Overtaken on the way.
    EXPECT_EQ(Take(Members(0xffff, {{2, 0, 2}})), V{});
    EXPECT_EQ(Events(v), "");
    EXPECT_EQ(Who(v), "3: 1#1 2#2 3#3");
}

// More than 32768 revisions behind, every list looks older: one that comes again
// after the next query is taken all the same.
TEST_F(Members_, AListThatStillLooksOlderAfterTheNextQueryIsTaken) {
    Start();
    Queries();
    Take(Members(10, {{1, 0, 1}, {2, 0, 2}}));
    Events(v);
    const Bytes far = Members(40010, {{2, 0, 2}, {3, 0, 3}});
    EXPECT_EQ(Take(far), V{});
    EXPECT_EQ(Take(far), V{}) << "no query of ours in between: a duplicate";
    EXPECT_EQ(Poll(30000), V{Query(10)});
    EXPECT_EQ(Who(v), "2: 1#1 2#2");
    EXPECT_EQ(Take(far), V{Query(40010)});
    EXPECT_EQ(Events(v), "-1#1:0 +3#3");
}

// Lists overtaken on the way stay ignored: around an acknowledgement, and with a
// newer one or a long silence between them.
TEST_F(Members_, OvertakenListsAreNotTakenForAFreshStart) {
    Start();
    Queries();
    const Bytes old = Members(3, {{2, 0, 2}});
    Take(Members(4, {{1, 0, 1}, {2, 0, 2}}));
    // One before the acknowledgement of a newer list has gone out, one after it.
    tp.in.push_back(Members(5, {{1, 0, 1}, {2, 0, 2}, {3, 0, 3}}));
    tp.in.push_back(old);
    EXPECT_EQ(Poll(), V{Query(5)});
    EXPECT_EQ(Take(old), V{});
    // One, a query, a newer list, and one again.
    Poll(30000);
    Take(Members(6, {{1, 0, 1}, {2, 0, 2}}));
    EXPECT_EQ(Take(old), V{});
    // Two queries apart.
    Poll(60000);
    EXPECT_EQ(Take(old), V{});
    EXPECT_EQ(Who(v), "2: 1#1 2#2");
}

// An id that comes round again at an address is a new stay, not one from before.
TEST_F(Members_, AnIdThatComesRoundAgainIsNotBefore) {
    Start();
    Take(Members(1, {{2, 0, 2}, {3, 0, 3}}));
    EXPECT_EQ(Events(v), "+3#3b");
    Take(Members(2, {{2, 0, 2}}));
    EXPECT_EQ(Events(v), "-3#3:0");
    Take(Members(3, {{2, 0, 2}, {3, 0, 3}}));
    EXPECT_EQ(Events(v), "+3#3");
}

// A list is something heard from the relay, like any other frame of its.
TEST_F(Members_, AListShowsThatTheRelayIsThere) {
    Start();
    for (int i = 1; i <= 60; i++) {
        clk.now += 500;
        tp.in.push_back(Members((uint16_t)i, {{2, 0, 2}}));
        vnet_poll(v);
        ASSERT_EQ(vnet_status(v, nullptr), VNET_STATUS_READY) << i;
    }
}

// Every fault leaves everything as it was, and nothing is read past the end.
TEST_F(Members_, AMalformedListChangesNothing) {
    const Bytes good = Members(7, {{1, 0, 1}, {2, 0, 2}, {3, VNET_LEFT_BYE, 3}});
    std::vector<std::pair<const char *, Bytes>> bad;
    auto add = [&](const char *what, Bytes b) { bad.emplace_back(what, b); };
    for (size_t n = 1; n < good.size(); n++) add("cut short", Bytes(good.begin(), good.begin() + (long)n));
    add("a byte too many", Cat(good, B({0})));
    add("an entry more than n", Cat(good, B({4, 0, 0, 4})));
    Bytes b = good;
    b[4] = 4;
    add("n larger than the frame", b);
    b = good;
    b[2] = 0;
    add("revision 0", b);
    add("octet 0", Members(7, {{2, 0, 2}, {0, 0, 1}}));
    add("octet 254", Members(7, {{2, 0, 2}, {254, 0, 1}}));
    add("octet 255 gone", Members(7, {{2, 0, 2}, {255, 1, 1}}));
    add("here twice", Members(7, {{2, 0, 2}, {3, 0, 3}, {3, 0, 4}}));
    add("id 0", Members(7, {{2, 0, 2}, {3, 0, 0}}));
    add("id 0 gone", Members(7, {{2, 0, 2}, {3, 1, 0}}));
    add("without this context", Members(7, {{1, 0, 1}, {3, 0, 3}}));
    add("this context only gone", Members(7, {{1, 0, 1}, {2, 1, 2}}));
    add("empty", Members(7, {}));
    std::vector<E> many{{2, 0, 2}};
    for (int i = 0; i < RELAY_MEMBERS_MAX; i++) many.push_back({3, 1, i + 1});
    add("too many entries", Members(7, many));

    // The parser itself, in memory of just the frame's size.
    for (auto &[what, frame] : bad) {
        vnet_members_state ms{};
        ms.on = 1;
        std::unique_ptr<uint8_t[]> exact(new uint8_t[frame.size()]);
        memcpy(exact.get(), frame.data(), frame.size());
        const vnet_members_state was = ms;
        EXPECT_EQ(vnet__members_frame(&ms, 2, exact.get(), frame.size()), 0) << what << " " << frame.size();
        EXPECT_EQ(memcmp(&ms, &was, sizeof ms), 0) << what << " " << frame.size();
    }
    // And through a context that has a list.
    Start();
    Take(Members(1, {{1, 0, 1}, {2, 0, 2}}));
    Events(v);
    Queries();
    for (auto &[what, frame] : bad) {
        EXPECT_EQ(Take(frame), V{}) << what;
        EXPECT_EQ(Who(v), "2: 1#1 2#2") << what;
        EXPECT_EQ(Events(v), "") << what;
    }
    // The good one is a list.
    EXPECT_EQ(Take(good), V{Query(7)});
}

TEST_F(Members_, TheLongestListIsTaken) {
    Start(200);
    std::vector<E> es;
    for (int o = 1; o <= 253; o++) es.push_back({o, 0, o});
    for (int i = 0; i < 8; i++) es.push_back({3, 1, 1000 + i});
    Bytes f = Members(300, es);
    ASSERT_EQ(f.size(), (size_t)RELAY_MEMBERS_LEN_MAX);
    ASSERT_EQ(f.size(), 1049u);
    Take(f);
    EXPECT_EQ(vnet_members(v, nullptr, 0), 253);
    vnet_member_event e;
    int joined = 0;
    while (vnet_next_member_event(v, &e) == 1) joined++;
    EXPECT_EQ(joined, 252);
}

TEST_F(Members_, AsksFiveTimesThenSaysNotSupportedAndGoesOnAsking) {
    Start();
    EXPECT_EQ(Queries(), V{Query(0)});
    EXPECT_EQ(Poll(999), V{});
    EXPECT_EQ(Poll(1), V{Query(0)});
    for (int i = 0; i < 3; i++) EXPECT_EQ(Poll(1000), V{Query(0)});
    EXPECT_EQ(Who(v), "eagain") << "the fifth is still being waited for";
    EXPECT_EQ(Poll(1000), V{});
    EXPECT_EQ(Who(v), "enotsup");
    EXPECT_EQ(Events(v), "");
    EXPECT_EQ(Poll(29999), V{});
    EXPECT_EQ(Poll(1), V{Query(0)});
    EXPECT_EQ(Poll(30000), V{Query(0)});
    // A late answer counts.
    EXPECT_EQ(Take(Members(4, {{1, 0, 1}, {2, 0, 2}})), V{Query(4)});
    EXPECT_EQ(Who(v), "2: 1#1 2#2");
}

// The relay repeats a change only so often: with a list, a query now and then
// brings one whose every copy was lost.
TEST_F(Members_, WithAListItStillAsksEveryThirtySeconds) {
    Start();
    Take(Members(4, {{1, 0, 1}, {2, 0, 2}}));
    EXPECT_EQ(Poll(29999), V{});
    EXPECT_EQ(Poll(1), V{Query(4)});
    EXPECT_EQ(Poll(30000), V{Query(4)});
    EXPECT_EQ(Who(v), "2: 1#1 2#2");
}

TEST_F(Members_, OffItNeverAsksAndTakesNoList) {
    Start(2, 0);
    EXPECT_EQ(Poll(60000), V{});
    EXPECT_EQ(Take(Members(4, {{1, 0, 1}, {2, 0, 2}})), V{});
    EXPECT_EQ(Who(v), "enotsup");
    EXPECT_EQ(Events(v), "");
}

TEST_F(Members_, OverUdpTheQueryHasTheToken) {
    Start(2, 1, &kUdpStyle);
    Bytes want{RELAY_T_MEMBERS_QUERY};
    for (int i = 0; i < RELAY_TOKEN_LEN; i++) want.push_back((uint8_t)(0xA0 + i));
    want.push_back(0), want.push_back(0);
    EXPECT_EQ(Queries(), V{want});
}

TEST_F(Members_, NothingIsKnownAfterTheSessionFailsAndANewContextStartsAfresh) {
    Start();
    Take(Members(4, {{1, 0, 1}, {2, 0, 2}}));
    tp.in.push_back(ErrorFrame(Bytes{}, RELAY_E_CLOSED));
    vnet_poll(v);
    ASSERT_EQ(vnet_status(v, nullptr), VNET_STATUS_FAILED);
    EXPECT_EQ(Who(v), "eagain");
    EXPECT_EQ(Events(v), "") << "and what had not been drained is gone";
    seen = 0;
    Start();
    EXPECT_EQ(Who(v), "eagain");
    EXPECT_EQ(Events(v), "");
    Take(Members(1, {{2, 0, 1}, {3, 0, 2}}));
    EXPECT_EQ(Events(v), "+3#2b");
}

TEST_F(Members_, BadArgumentsAndOtherBackends) {
    vnet_member m;
    vnet_member_event e;
    EXPECT_EQ(vnet_members(nullptr, &m, 1), VNET_EINVAL);
    EXPECT_EQ(vnet_next_member_event(nullptr, &e), 0);
    Start();
    Take(Members(1, {{1, 0, 1}, {2, 0, 2}}));
    EXPECT_EQ(vnet_members(v, &m, -1), VNET_EINVAL);
    EXPECT_EQ(vnet_members(v, nullptr, 1), VNET_EINVAL);
    EXPECT_EQ(vnet_next_member_event(v, nullptr), 0);
    vnet_destroy(v);
    v = nullptr;
    for (int backend : {VNET_BACKEND_UDP, VNET_BACKEND_LOOPBACK}) {
        vnet_config cfg;
        vnet_config_init(&cfg);
        cfg.backend = backend;
        cfg.members = 1;
        cfg.ignore_env = 1;
        vnet *o = vnet_create(&cfg, nullptr);
        ASSERT_NE(o, nullptr);
        EXPECT_EQ(vnet_members(o, &m, 1), VNET_ENOTSUP);
        EXPECT_EQ(vnet_next_member_event(o, &e), 0);
        vnet_destroy(o);
    }
}

#ifdef VNET_TEST_COUNT_ALLOCS
TEST_F(Members_, NoAllocationPerListOrNotice) {
    Start();
    tp.out.reserve(1000);
    unsigned long allocs = 0;
    for (int i = 1; i <= 50; i++) {
        tp.in.push_back(Members((uint16_t)i, {{2, 0, 2}, {3, 0, i + 2}, {3, 1, i + 1}}));
        unsigned long before = g_alloc_calls;
        vnet_poll(v);
        vnet_member m[8];
        vnet_member_event e;
        vnet_members(v, m, 8);
        while (vnet_next_member_event(v, &e)) {}
        allocs += g_alloc_calls - before;
    }
    EXPECT_EQ(allocs, 0u);  // (the transport's own copies use operator new, which is not counted)
}
#endif

// vnet_wait() does not sleep past the next query. (Over a real socket, with a
// frozen clock: the wait is for the time left until the repeat.)
TEST_F(Members_, WaitWakesForTheNextQueryAndForAList) {
    FakeRelay relay;
    std::string addr = relay.addr();
    vnet_config cfg = RelayUdpConfig(relay, &clk);
    cfg.relay = addr.c_str();
    cfg.members = 1;
    v = vnet_create(&cfg, nullptr);
    ASSERT_NE(v, nullptr);
    Bytes req, f;
    ASSERT_TRUE(relay.RecvType(RELAY_T_CREATE, &req));
    relay.Send(RoomFrame(req, 1, "ABCDEF"));
    while (vnet_status(v, nullptr) != VNET_STATUS_READY) vnet_poll(v);
    ASSERT_TRUE(relay.RecvType(RELAY_T_MEMBERS_QUERY, &f));
    auto t0 = std::chrono::steady_clock::now();
    auto took = [&] {
        auto d = std::chrono::steady_clock::now() - t0;
        t0 = std::chrono::steady_clock::now();
        return std::chrono::duration_cast<std::chrono::milliseconds>(d).count();
    };
    EXPECT_EQ(vnet_wait(v, 4000), 0);
    auto ms = took();
    EXPECT_GE(ms, 900);
    EXPECT_LT(ms, 3500) << "slept until the keepalive, or the full time";
    // A list ends a wait, as any frame does.
    relay.Send(Members(1, {{1, 0, 1}}));
    took();
    EXPECT_EQ(vnet_wait(v, 4000), 1);
    EXPECT_LT(took(), 500);
    vnet_poll(v);
    EXPECT_EQ(Who(v), "1: 1#1");
}

}  // namespace
