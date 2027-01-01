// SPDX-License-Identifier: MIT
// Reading candidates and guessing why a path is not direct (src/whynot.c). The
// lines come from other players: every one is also read truncated, in memory of
// just its size. test_direct.cpp has the same through the whole client.
#include "test_util.h"

#include <algorithm>
#include <memory>
#include <string>
#include <vector>

extern "C" {
#include "whynot.h"
}

namespace {

// Read a line that is in memory of exactly its length.
cand_side Line(const std::string &l, cand_side s = {}) {
    std::unique_ptr<char[]> m(new char[l.size()]);
    std::copy(l.begin(), l.end(), m.get());
    vnet__cand_line(&s, m.get(), l.size());
    return s;
}

std::string Cand(const std::string &type, const std::string &addr, const std::string &proto = "udp") {
    return "candidate:1 1 " + proto + " 2122252543 " + addr + " 36386 typ " + type;
}

// "plain srflx own=1 public=1", as far as it applies (the families aside).
std::string Text(const cand_side &s) {
    std::string t;
    if (s.flags & CAND_PLAIN) t += "plain ";
    if (s.flags & CAND_SRFLX) t += "srflx ";
    if (s.flags & CAND_ENDED) t += "ended ";
    return t + "own=" + std::to_string(s.nown) + " public=" + std::to_string(s.npublic);
}

TEST(WhyNot, ReadsTheLinesBrowsersWrite) {
    const struct {
        const char *line, *what;
    } cases[] = {
        // Chromium 153 and 159
        {"candidate:197241645 1 udp 2113937151 7ebe8cc1-9abd-4b3e-b19c-144f2fa53dfc.local 55301 typ host generation 0 "
         "ufrag 4qk4 network-cost 999",
         "own=0 public=0"},
        {"candidate:3348063665 1 udp 1677729535 203.0.113.1 55301 typ srflx raddr 0.0.0.0 rport 0 generation 0 ufrag "
         "4qk4 network-cost 999",
         "srflx own=0 public=1"},
        // Firefox 162
        {"candidate:0 1 UDP 2122252543 fdbec785-5026-4116-8dfd-d70f3ac3e660.local 36386 typ host", "own=0 public=0"},
        {"candidate:2 1 UDP 1686052607 10.2.0.2 55192 typ srflx raddr 0.0.0.0 rport 0", "srflx own=1 public=0"},
        {"candidate:3 1 TCP 2105524479 192.168.1.2 9 typ host tcptype active", "own=0 public=0"},
        {"a=candidate:1 1 udp 1 192.168.1.2 9 typ host", "plain own=1 public=0"},
        {"candidate:1 1 udp 1 198.51.100.7 9 typ host", "plain own=0 public=0"},
        {"candidate:1 1 udp 1 198.51.100.7 9 typ prflx", "srflx own=0 public=1"},
        {"candidate:1 1 udp 1 198.51.100.7 9 typ relay", "own=0 public=0"},
        {"candidate:1 1 udp 1 2001:db8::7 9 typ srflx", "srflx own=0 public=1"},
        {"candidate:1 1 udp 1 fd00::7 9 typ host", "plain own=1 public=0"},
        {"candidate:1 1 udp 1 ::ffff:192.168.0.1 9 typ host", "plain own=1 public=0"},
        // Nobody else can use these.
        {"candidate:1 1 udp 1 127.0.0.1 9 typ host", "own=0 public=0"},
        {"candidate:1 1 udp 1 169.254.3.4 9 typ host", "own=0 public=0"},
        {"candidate:1 1 udp 1 0.0.0.0 9 typ host", "own=0 public=0"},
        {"candidate:1 1 udp 1 224.0.0.251 9 typ host", "own=0 public=0"},
        {"candidate:1 1 udp 1 fe80::1 9 typ host", "own=0 public=0"},
        {"candidate:1 1 udp 1 ::1 9 typ host", "own=0 public=0"},
        {"candidate:1 1 udp 1 :: 9 typ host", "own=0 public=0"},
        {"candidate:1 1 udp 1 ff02::1 9 typ host", "own=0 public=0"},
        // Not lines of candidates.
        {"", "own=0 public=0"},
        {"a=", "own=0 public=0"},
        {"candidate:", "own=0 public=0"},
        {"Candidate:1 1 udp 1 203.0.113.1 9 typ srflx", "own=0 public=0"},
        {"candidate:1 1 udp 1 203.0.113.1 9 type srflx", "own=0 public=0"},
        {"candidate:1 1 udp 1 203.0.113.1 9 typ srflxx", "own=0 public=0"},
        {"candidate:1 1 udp 1 203.0.113.256 9 typ srflx", "own=0 public=0"},
        {"candidate:1 1 udp 1 example.org 9 typ srflx", "own=0 public=0"},
        {"candidate:1 1 udp 1 .local 9 typ host", "own=0 public=0"},
    };
    for (auto &c : cases) {
        EXPECT_EQ(Text(Line(c.line)), c.what) << c.line;
    }
}

TEST(WhyNot, WhatIsPrivate) {
    for (const char *a : {"10.0.0.1", "10.255.255.255", "172.16.0.1", "172.31.255.255", "192.168.0.1", "fc00::1",
                          "fdff:1::1"}) {
        EXPECT_EQ(Text(Line(Cand("srflx", a))), "srflx own=1 public=0") << a;
    }
    for (const char *a : {"9.255.255.255", "11.0.0.1", "172.15.0.1", "172.32.0.1", "192.167.0.1", "192.169.0.1",
                          "100.64.0.1", "169.253.0.1", "223.255.255.255", "2001:db8::1", "fbff::1", "fe00::1"}) {
        EXPECT_EQ(Text(Line(Cand("srflx", a))), "srflx own=0 public=1") << a;
    }
}

TEST(WhyNot, EveryTruncationAndOddLinesAreHarmless) {
    for (const std::string &good : {std::string("a=") + Cand("srflx", "203.0.113.1") + " raddr 0.0.0.0 rport 0",
                                    Cand("host", "fd00::1234:5678"), Cand("host", "abc.local")}) {
        for (size_t n = 0; n <= good.size(); n++) Line(good.substr(0, n));
        for (size_t at = 0; at < good.size(); at++)
            for (char c : {'\0', ' ', ':', '.', '%', '\xff', '\n'}) {
                std::string l = good;
                l[at] = c;
                Line(l);
            }
    }
    Line("candidate:1 1 udp 1 " + std::string(100000, '1') + " 1 typ srflx");
    Line("candidate:1 1 udp 1 " + std::string(100000, ':') + " 1 typ srflx");
    Line("candidate:" + std::string(100000, ' '));
    EXPECT_EQ(Text(Line("candidate:1 1 udp 1 203.0.113.1 9 typ")), "own=0 public=0");
}

TEST(WhyNot, OnlySoManyAddressesAreKept) {
    cand_side s{};
    for (int i = 1; i <= 40; i++) {
        s = Line(Cand("srflx", "203.0.113." + std::to_string(i)), s);
        s = Line(Cand("srflx", "10.1.0." + std::to_string(i)), s);
    }
    EXPECT_EQ(s.npublic, WHY_ADDRS);
    EXPECT_EQ(s.nown, WHY_ADDRS);
    s = {};
    s = Line(Cand("srflx", "203.0.113.1"), Line(Cand("srflx", "203.0.113.1"), s));
    EXPECT_EQ(s.npublic, 1) << "each once";
}

TEST(WhyNot, DescriptionsAreReadLineByLine) {
    const std::string sdp = "v=0\r\na=" + Cand("srflx", "203.0.113.1") + "\r\nx=" + Cand("host", "10.0.0.1") + "\na=" +
                            Cand("host", "10.0.0.2") + "\na=end-of-candidates";
    for (size_t n = 0; n <= sdp.size(); n++) {
        std::unique_ptr<uint8_t[]> m(new uint8_t[n]);
        std::copy(sdp.begin(), sdp.begin() + (long)n, m.get());
        cand_side s{};
        vnet__cand_sdp(&s, m.get(), n);
        if (n == sdp.size()) {
            EXPECT_EQ(Text(s), "plain srflx ended own=1 public=1");
        }
    }
}

// The verdict for two sides given as lines.
int Verdict(const std::vector<std::string> &a, const std::vector<std::string> &b, int waited = 1, int servers = 1) {
    cand_side x{}, y{};
    for (auto &l : a) x = Line(l, x);
    for (auto &l : b) y = Line(l, y);
    return vnet__why_verdict(&x, waited, &y, waited, servers);
}

TEST(WhyNot, Verdicts) {
    const std::string mdns = Cand("host", "x.local"), pub = Cand("srflx", "203.0.113.1"),
                      pub2 = Cand("srflx", "203.0.113.2"), r = Cand("srflx", "10.3.0.1"),
                      a = Cand("srflx", "10.1.0.2"), b = Cand("srflx", "10.2.0.2");
    EXPECT_EQ(Verdict({mdns}, {mdns, pub}), VNET_WHY_NO_STUN_HERE);
    EXPECT_EQ(Verdict({mdns}, {mdns, pub}, 0), VNET_WHY_FAILED);
    EXPECT_EQ(Verdict({mdns}, {mdns, pub}, 1, 0), VNET_WHY_FAILED);
    EXPECT_EQ(Verdict({pub}, {mdns}), VNET_WHY_NO_STUN_THERE);
    EXPECT_EQ(Verdict({pub}, {mdns}, 0), VNET_WHY_FAILED);
    EXPECT_EQ(Verdict({pub}, {mdns}, 1, 0), VNET_WHY_NO_STUN_THERE) << "whatever list we have";
    EXPECT_EQ(Verdict({pub}, {pub}, 0), VNET_WHY_SAME_SITE) << "what is there needs no waiting for";
    EXPECT_EQ(Verdict({pub, r}, {pub, r}), VNET_WHY_SAME_SITE);
    EXPECT_EQ(Verdict({pub, r, a}, {pub, r, b}), VNET_WHY_BLOCKED);
    EXPECT_EQ(Verdict({pub, r, a}, {pub, r}), VNET_WHY_SAME_SITE);
    EXPECT_EQ(Verdict({pub, r}, {pub, r, b}), VNET_WHY_SAME_SITE);
    EXPECT_EQ(Verdict({pub, a}, {pub, b}), VNET_WHY_BLOCKED);
    EXPECT_EQ(Verdict({pub, a}, {pub, a}), VNET_WHY_SAME_SITE);
    EXPECT_EQ(Verdict({pub}, {pub2}), VNET_WHY_BLOCKED);
    EXPECT_EQ(Verdict({pub, pub2}, {pub2}), VNET_WHY_SAME_SITE) << "any of them";
    EXPECT_EQ(Verdict({a}, {b}), VNET_WHY_BLOCKED) << "no public address to compare";
    // A public address of each side's own: IPv6, or a carrier's.
    const std::string v6a = Cand("srflx", "2001:db8:1::2"), v6b = Cand("srflx", "2001:db8:2::2"),
                      ca = Cand("srflx", "100.64.1.2"), cb = Cand("srflx", "100.64.2.2");
    EXPECT_EQ(Verdict({pub, v6a}, {pub, v6b}), VNET_WHY_BLOCKED);
    EXPECT_EQ(Verdict({pub, ca}, {pub, cb}), VNET_WHY_BLOCKED);
    EXPECT_EQ(Verdict({pub, v6a}, {pub, cb}), VNET_WHY_BLOCKED);
    EXPECT_EQ(Verdict({pub, a}, {pub, v6b}), VNET_WHY_BLOCKED);
    EXPECT_EQ(Verdict({pub, v6a}, {pub}), VNET_WHY_SAME_SITE) << "one side's says nothing";
    EXPECT_EQ(Verdict({pub}, {pub, cb}), VNET_WHY_SAME_SITE);
    EXPECT_EQ(Verdict({pub, v6a}, {pub, v6a}), VNET_WHY_SAME_SITE);
    // Nothing in common to speak: IPv4 on one side, IPv6 on the other.
    EXPECT_EQ(Verdict({pub}, {v6b}), VNET_WHY_FAILED);
    EXPECT_EQ(Verdict({v6a}, {pub}), VNET_WHY_FAILED);
    EXPECT_EQ(Verdict({Cand("host", "192.168.1.5")}, {Cand("host", "fd00::5")}), VNET_WHY_FAILED);
    EXPECT_EQ(Verdict({pub, v6a}, {v6b}), VNET_WHY_BLOCKED);
    EXPECT_EQ(Verdict({v6a}, {v6b}), VNET_WHY_BLOCKED);
    EXPECT_EQ(Verdict({Cand("srflx", "::ffff:203.0.113.1")}, {pub2}), VNET_WHY_BLOCKED) << "mapped is IPv4";
}

}  // namespace
