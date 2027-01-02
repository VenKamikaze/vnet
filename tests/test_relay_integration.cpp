// SPDX-License-Identifier: MIT
// Native clients (VNET_BACKEND_RELAY_UDP) against the real Go relay, started
// as a child process on loopback ports. Needs the relay binary: it is built
// by the "vnet-relay" CMake target (so this file is only compiled when Go is
// available).
#include "relay_test_util.h"

#include <atomic>
#include <csignal>
#include <deque>
#include <fcntl.h>
#include <mutex>
#include <sys/wait.h>
#include <thread>

#ifndef VNET_RELAY_BIN
#error "VNET_RELAY_BIN must name the vnet-relay binary"
#endif

namespace {

using Clock = std::chrono::steady_clock;
Clock::time_point In(int ms) { return Clock::now() + std::chrono::milliseconds(ms); }

// The relay as a child process. It prints "LISTEN udp=<addr> http=<addr>" once
// it is accepting traffic.
class RelayProc {
public:
    explicit RelayProc(std::vector<std::string> extra = {}) {
        int pipefd[2];
        EXPECT_EQ(pipe(pipefd), 0);
        pid_ = fork();
        if (pid_ == 0) {
            dup2(pipefd[1], 1);
            close(pipefd[0]);
            close(pipefd[1]);
            std::vector<std::string> args = {VNET_RELAY_BIN, "-udp", "127.0.0.1:0", "-http", "127.0.0.1:0",
                                              "-stats", "127.0.0.1:0"};
            for (auto &e : extra) args.push_back(e);
            std::vector<char *> argv;
            for (auto &a : args) argv.push_back(const_cast<char *>(a.c_str()));
            argv.push_back(nullptr);
            // A clean environment: a developer's VNET_RELAY_* must not change a test.
            char *envp[] = {const_cast<char *>("PATH=/usr/bin:/bin"), nullptr};
            execve(VNET_RELAY_BIN, argv.data(), envp);
            _exit(127);
        }
        close(pipefd[1]);
        out_ = pipefd[0];
        std::string line;
        auto deadline = In(15000);
        while (Clock::now() < deadline) {
            pollfd p{out_, POLLIN, 0};
            if (poll(&p, 1, 100) <= 0) continue;
            char c;
            if (read(out_, &c, 1) != 1) break;
            if (c == '\n') break;
            line += c;
        }
        // "LISTEN udp=127.0.0.1:1234 http=127.0.0.1:5678"
        auto field = [&](const std::string &key) {
            size_t i = line.find(key + "=");
            if (i == std::string::npos) return std::string();
            i += key.size() + 1;
            return line.substr(i, line.find(' ', i) - i);
        };
        udp_ = field("udp");
        web_ = field("http");  // clients, and the room list
        http_ = field("stats");  // /stats is served on its own listener
        EXPECT_FALSE(udp_.empty()) << "relay did not start; output: " << line;
    }
    ~RelayProc() {
        if (pid_ > 0) {
            kill(pid_, SIGTERM);
            auto deadline = In(5000);
            int status = 0;
            while (waitpid(pid_, &status, WNOHANG) == 0) {
                if (Clock::now() > deadline) {
                    kill(pid_, SIGKILL);
                    waitpid(pid_, &status, 0);
                    break;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
        }
        if (out_ >= 0) close(out_);
    }
    const std::string &udp() const { return udp_; }
    uint16_t udp_port() const { return (uint16_t)std::stoi(udp_.substr(udp_.rfind(':') + 1)); }

    // A counter from /stats ("sessions", "rooms_created", ...), or -1.
    long Stat(const std::string &name) const {
        std::string resp = Get(http_, "/stats");
        size_t i = resp.find("\"" + name + "\":");
        if (i == std::string::npos) return -1;
        return std::atol(resp.c_str() + i + name.size() + 3);
    }
    // GET /rooms.json from the client listener: the whole answer.
    std::string Rooms() const { return Get(web_, "/rooms.json"); }

    static std::string Get(const std::string &addr, const std::string &path) {
        size_t colon = addr.rfind(':');
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_port = htons((uint16_t)std::stoi(addr.substr(colon + 1)));
        inet_pton(AF_INET, addr.substr(0, colon).c_str(), &a.sin_addr);
        int fd = socket(AF_INET, SOCK_STREAM, 0);
        timeval tv{3, 0};
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
        if (connect(fd, (sockaddr *)&a, sizeof a) != 0) {
            close(fd);
            return "";
        }
        std::string req = "GET " + path + " HTTP/1.0\r\n\r\n";
        if (write(fd, req.data(), req.size()) < 0) {
            close(fd);
            return "";
        }
        std::string resp;
        char buf[1024];
        ssize_t n;
        while ((n = read(fd, buf, sizeof buf)) > 0) resp.append(buf, (size_t)n);
        close(fd);
        return resp;
    }
    bool WaitStat(const std::string &name, long want) const {
        auto deadline = In(5000);
        while (Stat(name) != want) {
            if (Clock::now() > deadline) return false;
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        return true;
    }

private:
    pid_t pid_ = -1;
    int out_ = -1;
    std::string udp_, http_, web_;
};

vnet *RelayClientFor(const std::string &relay, const char *room, const vnet_impair *imp = nullptr,
                     vnet_clock_fn clk = nullptr, void *clk_user = nullptr, int timeout_ms = 0) {
    vnet_config cfg;
    vnet_config_init(&cfg);
    cfg.backend = VNET_BACKEND_RELAY_UDP;
    cfg.relay = relay.c_str();
    cfg.room = room;
    cfg.ignore_env = 1;
    cfg.relay_timeout_ms = timeout_ms;
    cfg.rx_queue_len = 1024;  // the tests send bursts before they poll
    cfg.clock = clk;
    cfg.clock_user = clk_user;
    if (imp) cfg.impair = *imp;
    int err = 0;
    vnet *v = vnet_create(&cfg, &err);
    EXPECT_NE(v, nullptr) << vnet_strerror(err);
    return v;
}

// Poll v until its state is no longer CONNECTING (bounded).
int Settle(vnet *v, int timeout_ms = 8000) {
    auto deadline = In(timeout_ms);
    for (;;) {
        vnet_poll(v);
        int st = vnet_status(v, nullptr);
        if (st != VNET_STATUS_CONNECTING || Clock::now() > deadline) return st;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
}

std::string RoomOf(vnet *v) {
    vnet_status_info st;
    vnet_status(v, &st);
    return st.room;
}

// Pump every context until `got` has n datagrams or the deadline passes.
struct Rx {
    std::vector<std::string> data;
    std::vector<std::string> from;
};
bool Collect(const std::vector<vnet *> &pumps, vnet *v, int s, size_t n, Rx *rx, int timeout_ms = 8000) {
    auto deadline = In(timeout_ms);
    while (rx->data.size() < n) {
        for (vnet *p : pumps) vnet_poll(p);
        std::string d;
        vnet_addr f{};
        int r = Recv(v, s, &d, &f);
        if (r >= 0) {
            rx->data.push_back(d);
            rx->from.push_back(Str(f));
        } else if (Clock::now() > deadline) {
            return false;
        } else if (r == VNET_EAGAIN) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    }
    return true;
}

class RelayIntegration : public VnetTest {};

// VNET_BACKEND_RELAY_AUTO with relay_udp (the same constant a browser build uses),
// and waiting with vnet_wait() instead of sleeping: the context is woken by
// frames and by its own keepalive deadline, never by a fixed nap.
TEST_F(RelayIntegration, AutoBackendWithWaitMeasuresTheRelayRoundTripAndReportsTheRoomLimit) {
    RelayProc relay({"-max-members", "5"});
    auto make = [&](const char *room) {
        vnet_config cfg;
        vnet_config_init(&cfg);
        cfg.backend = VNET_BACKEND_RELAY_AUTO;
        cfg.relay = "wss://relay.example.org/vnet";  // a browser build would use this
        cfg.relay_udp = relay.udp().c_str();
        cfg.room = room;
        cfg.ignore_env = 1;
        cfg.keepalive_ms = 100;
        int err = 0;
        vnet *v = vnet_create(&cfg, &err);
        EXPECT_NE(v, nullptr) << vnet_strerror(err);
        return v;
    };
    vnet *host = make(nullptr);
    ASSERT_NE(host, nullptr);
    // Wake on frames: no sleeping, no spinning.
    auto deadline = In(8000);
    vnet_status_info st;
    while (vnet_status(host, &st) == VNET_STATUS_CONNECTING && Clock::now() < deadline) {
        vnet_wait(host, 500);
        vnet_poll(host);
    }
    ASSERT_EQ(vnet_status(host, &st), VNET_STATUS_READY);
    EXPECT_STREQ(st.transport, "relay-udp");
    EXPECT_EQ(st.max_members, 5) << "the room's limit, from ROOM";
    EXPECT_EQ(st.relay_rtt_ms, -1) << "no KEEPALIVE answered yet";
    // The 100 ms keepalive deadline wakes vnet_wait; its answer is a sample.
    deadline = In(5000);
    auto t0 = Clock::now();
    while (st.relay_rtt_ms < 0 && Clock::now() < deadline) {
        vnet_wait(host, 2000);
        vnet_poll(host);
        vnet_status(host, &st);
    }
    EXPECT_GE(st.relay_rtt_ms, 0);
    EXPECT_LT(st.relay_rtt_ms, 1000) << "loopback to the relay";
    double took_ms = std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
    EXPECT_LT(took_ms, 3000);

    vnet *guest = make(st.room);
    ASSERT_NE(guest, nullptr);
    ASSERT_EQ(Settle(guest), VNET_STATUS_READY);
    int hs = vnet_open(host, 5000), gs = vnet_open(guest, 5001);
    vnet_addr to_host;
    ASSERT_EQ(vnet_resolve(guest, "room-host:5000", &to_host), 0);
    ASSERT_EQ(Send(guest, gs, "ping", to_host), 4);
    std::string d;
    vnet_addr from{};
    deadline = In(5000);
    int n = VNET_EAGAIN;
    while (n == VNET_EAGAIN && Clock::now() < deadline) {
        vnet_wait(host, 1000);
        vnet_poll(host);
        n = Recv(host, hs, &d, &from);
    }
    EXPECT_EQ(n, 4);
    EXPECT_EQ(d, "ping");
    EXPECT_EQ(Str(from), "10.0.0.2:5001");
    vnet_destroy(guest);
    vnet_destroy(host);
}

TEST_F(RelayIntegration, TwoNativeClientsExchangeDatagramsInOrder) {
    RelayProc relay;
    vnet *host = RelayClientFor(relay.udp(), nullptr);
    ASSERT_NE(host, nullptr);
    ASSERT_EQ(Settle(host), VNET_STATUS_READY);
    std::string code = RoomOf(host);
    ASSERT_EQ(code.size(), 6u);
    vnet *guest = RelayClientFor(relay.udp(), code.c_str());
    ASSERT_NE(guest, nullptr);
    ASSERT_EQ(Settle(guest), VNET_STATUS_READY);

    vnet_status_info hs, gs;
    vnet_status(host, &hs);
    vnet_status(guest, &gs);
    EXPECT_EQ(Str(hs.self), "10.0.0.1:0");  // the creator is "room-host"
    EXPECT_EQ(Str(gs.self), "10.0.0.2:0");
    EXPECT_STREQ(gs.room, code.c_str());

    int hsock = vnet_open(host, 5000), gsock = vnet_open(guest, 5001);
    ASSERT_GE(hsock, 0);
    ASSERT_GE(gsock, 0);
    vnet_addr to_host{}, to_guest{};
    ASSERT_EQ(vnet_resolve(guest, "room-host:5000", &to_host), 0);
    ASSERT_EQ(vnet_resolve(host, "10.0.0.2:5001", &to_guest), 0);

    const int N = 200;
    Rx at_host, at_guest;
    // Frames of 20 in each direction, each frame collected before the next is
    // sent (like a game at its frame rate; a burst of hundreds could overflow
    // kernel socket buffers on a loaded machine).
    for (int i = 0; i < N; i += 20) {
        for (int k = i; k < i + 20; k++) {
            std::string a = "g2h-" + std::to_string(k) + std::string((size_t)(k % 97), 'x');
            std::string b = "h2g-" + std::to_string(k) + std::string((size_t)(k % 89), 'y');
            ASSERT_EQ(Send(guest, gsock, a, to_host), (int)a.size());
            ASSERT_EQ(Send(host, hsock, b, to_guest), (int)b.size());
        }
        ASSERT_TRUE(Collect({host, guest}, host, hsock, (size_t)i + 20, &at_host));
        ASSERT_TRUE(Collect({host, guest}, guest, gsock, (size_t)i + 20, &at_guest));
    }
    for (int i = 0; i < N; i++) {
        EXPECT_EQ(at_host.data[i], "g2h-" + std::to_string(i) + std::string((size_t)(i % 97), 'x'));
        EXPECT_EQ(at_guest.data[i], "h2g-" + std::to_string(i) + std::string((size_t)(i % 89), 'y'));
        EXPECT_EQ(at_host.from[i], "10.0.0.2:5001");  // sender's virtual address and port
        EXPECT_EQ(at_guest.from[i], "10.0.0.1:5000");
    }
    // The largest datagram makes the whole trip, both ways.
    std::string big(VNET_MAX_DATAGRAM, '\0');
    for (size_t i = 0; i < big.size(); i++) big[i] = (char)(i * 13);
    ASSERT_EQ(Send(host, hsock, big, to_guest), VNET_MAX_DATAGRAM);
    ASSERT_EQ(Send(guest, gsock, big, to_host), VNET_MAX_DATAGRAM);
    ASSERT_TRUE(Collect({host, guest}, guest, gsock, N + 1, &at_guest));
    ASSERT_TRUE(Collect({host, guest}, host, hsock, N + 1, &at_host));
    EXPECT_EQ(at_guest.data[N], big);
    EXPECT_EQ(at_host.data[N], big);
    at_guest.data.pop_back();
    at_host.data.pop_back();
    // Replies go to the right place: answer from the received address.
    vnet_addr who{};
    ASSERT_TRUE(vnet_resolve(host, at_host.from[0].c_str(), &who) == 0);
    ASSERT_EQ(Send(host, hsock, "pong", who), 4);
    Rx pong;
    ASSERT_TRUE(Collect({host, guest}, guest, gsock, 1, &pong));
    EXPECT_EQ(pong.data[0], "pong");

    vnet_stats st;
    vnet_get_stats(host, &st);
    EXPECT_EQ(st.tx_datagrams, (uint64_t)N + 2);   // N, the largest one, and the pong
    EXPECT_EQ(st.rx_datagrams, (uint64_t)N + 1);   // N and the largest one
    vnet_destroy(guest);
    vnet_destroy(host);
}

TEST_F(RelayIntegration, ImpairmentInFrontOfTheRelayBackend) {
    RelayProc relay;
    vnet_impair lossy{};
    lossy.loss_pct = 25;
    lossy.seed = 5;
    vnet *host = RelayClientFor(relay.udp(), nullptr, &lossy);
    ASSERT_EQ(Settle(host), VNET_STATUS_READY);  // the handshake is not impaired
    vnet *guest = RelayClientFor(relay.udp(), RoomOf(host).c_str());
    ASSERT_EQ(Settle(guest), VNET_STATUS_READY);
    int hs = vnet_open(host, 1), gs = vnet_open(guest, 2);
    vnet_addr to_guest = A("10.0.0.2:2");
    const int N = 400;
    // Send in frames of 10 and collect each frame's survivors before the next
    // (a game paces itself at its frame rate; a single huge burst would
    // overflow kernel socket buffers on a loaded machine). The impairment
    // layer is deterministic, so the number of survivors of a frame is known
    // from its loss counter.
    Rx rx;
    uint64_t lost_before = 0;
    size_t want = 0;
    for (int i = 0; i < N; i += 10) {
        for (int k = i; k < i + 10; k++)
            ASSERT_EQ(Send(host, hs, std::to_string(k), to_guest), (int)std::to_string(k).size());
        vnet_stats cur;
        vnet_get_stats(host, &cur);
        want += 10 - (size_t)(cur.impair_lost - lost_before);
        lost_before = cur.impair_lost;
        ASSERT_TRUE(Collect({host, guest}, guest, gs, want, &rx)) << "got " << rx.data.size() << " of " << want;
    }
    vnet_stats st;
    vnet_get_stats(host, &st);
    ASSERT_GT(st.impair_lost, 0u);
    ASSERT_LT(st.impair_lost, (uint64_t)N);
    ASSERT_EQ(want, (size_t)N - (size_t)st.impair_lost);
    // Exactly the datagrams the impairment layer let through, in order.
    int last = -1;
    for (auto &d : rx.data) {
        int i = std::stoi(d);
        EXPECT_GT(i, last);
        last = i;
    }
    std::string extra;
    for (int k = 0; k < 20; k++) vnet_poll(guest);
    EXPECT_EQ(Recv(guest, gs, &extra), VNET_EAGAIN) << "more datagrams than the impairment layer let through";
    vnet_destroy(guest);
    vnet_destroy(host);
}

TEST_F(RelayIntegration, LatencyIsAppliedBeforeTheRelay) {
    RelayProc relay;
    vnet_impair slow{};
    slow.latency_ms = 150;
    vnet *host = RelayClientFor(relay.udp(), nullptr, &slow);
    ASSERT_EQ(Settle(host), VNET_STATUS_READY);
    vnet *guest = RelayClientFor(relay.udp(), RoomOf(host).c_str());
    ASSERT_EQ(Settle(guest), VNET_STATUS_READY);
    int hs = vnet_open(host, 1), gs = vnet_open(guest, 2);
    auto t0 = Clock::now();
    ASSERT_EQ(Send(host, hs, "slow", A("10.0.0.2:2")), 4);
    Rx rx;
    ASSERT_TRUE(Collect({host, guest}, guest, gs, 1, &rx));
    auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - t0).count();
    EXPECT_GE(ms, 149);  // 150 ms of latency on a 1 ms clock (a send can land just before a tick)
    EXPECT_LT(ms, 5000);
    vnet_destroy(guest);
    vnet_destroy(host);
}

TEST_F(RelayIntegration, RoutingStaysInsideEachRoom) {
    RelayProc relay;
    vnet *h1 = RelayClientFor(relay.udp(), nullptr);
    vnet *h2 = RelayClientFor(relay.udp(), nullptr);
    ASSERT_EQ(Settle(h1), VNET_STATUS_READY);
    ASSERT_EQ(Settle(h2), VNET_STATUS_READY);
    ASSERT_NE(RoomOf(h1), RoomOf(h2));
    vnet *g1 = RelayClientFor(relay.udp(), RoomOf(h1).c_str());
    vnet *g2 = RelayClientFor(relay.udp(), RoomOf(h2).c_str());
    ASSERT_EQ(Settle(g1), VNET_STATUS_READY);
    ASSERT_EQ(Settle(g2), VNET_STATUS_READY);
    // Same virtual addresses in both rooms.
    vnet_status_info a, b;
    vnet_status(g1, &a);
    vnet_status(g2, &b);
    ASSERT_EQ(Str(a.self), Str(b.self));

    int sh1 = vnet_open(h1, 7), sg1 = vnet_open(g1, 7), sh2 = vnet_open(h2, 7), sg2 = vnet_open(g2, 7);
    std::vector<vnet *> all = {h1, g1, h2, g2};
    // Room 1's host sends to .2 and also probes every other address.
    ASSERT_EQ(Send(h1, sh1, "room1-only", A("10.0.0.2:7")), 10);
    for (int o = 3; o < 12; o++) Send(h1, sh1, "probe", A(("10.0.0." + std::to_string(o) + ":7").c_str()));
    Send(h1, sh1, "probe", A("8.8.8.8:7"));
    // Then room 2 sends its own marker to its guest.
    ASSERT_EQ(Send(h2, sh2, "room2-marker", A("10.0.0.2:7")), 12);
    Rx r1, r2;
    ASSERT_TRUE(Collect(all, g1, sg1, 1, &r1));
    EXPECT_EQ(r1.data[0], "room1-only");
    ASSERT_TRUE(Collect(all, g2, sg2, 1, &r2));
    // The first thing room 2's guest ever receives is its own room's marker.
    EXPECT_EQ(r2.data[0], "room2-marker");
    for (int k = 0; k < 50; k++)
        for (vnet *p : all) vnet_poll(p);
    std::string extra;
    EXPECT_EQ(Recv(g2, sg2, &extra), VNET_EAGAIN);
    EXPECT_EQ(Recv(g1, sg1, &extra), VNET_EAGAIN);
    EXPECT_EQ(Recv(h2, sh2, &extra), VNET_EAGAIN);
    EXPECT_EQ(Recv(h1, sh1, &extra), VNET_EAGAIN);
    EXPECT_GE(relay.Stat("unroutable"), 9);
    for (vnet *p : all) vnet_destroy(p);
}

TEST_F(RelayIntegration, JoiningAnUnknownRoomFails) {
    RelayProc relay;
    vnet *g = RelayClientFor(relay.udp(), "ABCDEF");
    ASSERT_NE(g, nullptr);
    EXPECT_EQ(Settle(g), VNET_STATUS_FAILED);
    vnet_status_info st;
    vnet_status(g, &st);
    EXPECT_EQ(st.error, VNET_ENOROOM);
    vnet_destroy(g);
    EXPECT_EQ(relay.Stat("sessions"), 0);
}

TEST_F(RelayIntegration, FullRoomsAreRefusedAndLeavingFreesTheAddress) {
    RelayProc relay({"-max-members", "3"});
    vnet *h = RelayClientFor(relay.udp(), nullptr);
    ASSERT_EQ(Settle(h), VNET_STATUS_READY);
    std::string code = RoomOf(h);
    vnet *g2 = RelayClientFor(relay.udp(), code.c_str());
    vnet *g3 = RelayClientFor(relay.udp(), code.c_str());
    ASSERT_EQ(Settle(g2), VNET_STATUS_READY);
    ASSERT_EQ(Settle(g3), VNET_STATUS_READY);
    vnet *g4 = RelayClientFor(relay.udp(), code.c_str());
    EXPECT_EQ(Settle(g4), VNET_STATUS_FAILED);
    vnet_status_info st;
    vnet_status(g4, &st);
    EXPECT_EQ(st.error, VNET_EROOMFULL);
    vnet_destroy(g4);

    vnet_status(g2, &st);
    std::string freed = Str(st.self);
    vnet_destroy(g2);  // sends LEAVE
    ASSERT_TRUE(relay.WaitStat("sessions", 2));
    vnet *g5 = RelayClientFor(relay.udp(), code.c_str());
    ASSERT_EQ(Settle(g5), VNET_STATUS_READY);
    vnet_status(g5, &st);
    EXPECT_EQ(Str(st.self), freed);  // the lowest free address is reused
    vnet_destroy(g5);
    vnet_destroy(g3);
    vnet_destroy(h);
    ASSERT_TRUE(relay.WaitStat("rooms", 0));  // the room dies when empty
}

TEST_F(RelayIntegration, UnreachableRelayTimesOutOnVirtualTime) {
    // Nothing listens on this port. The injected clock lets the 10 s default
    // timeout pass without waiting.
    FakeRelay silent;  // a socket that reads nothing back
    TestClockState clk;
    vnet *v = RelayClientFor(silent.addr(), nullptr, nullptr, TestClockFn, &clk);
    ASSERT_NE(v, nullptr);
    for (int i = 0; i < 100 && vnet_status(v, nullptr) == VNET_STATUS_CONNECTING; i++) {
        clk.now += 250;
        vnet_poll(v);
    }
    vnet_status_info st;
    EXPECT_EQ(vnet_status(v, &st), VNET_STATUS_FAILED);
    EXPECT_EQ(st.error, VNET_ETIMEDOUT);
    EXPECT_GE(clk.now, 10000u);
    vnet_destroy(v);
}

// A UDP forwarder that loses the first `drop_replies` datagrams of one type
// (RETRY or ROOM) that the relay sends back, so the client's request reaches
// the relay several times.
class LossyProxy {
public:
    LossyProxy(uint16_t relay_port, int drop_replies, uint8_t drop_type) : drop_(drop_replies), type_(drop_type) {
        fd_ = socket(AF_INET, SOCK_DGRAM, 0);
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        EXPECT_EQ(bind(fd_, (sockaddr *)&a, sizeof a), 0);
        socklen_t l = sizeof a;
        getsockname(fd_, (sockaddr *)&a, &l);
        port_ = ntohs(a.sin_port);
        up_ = socket(AF_INET, SOCK_DGRAM, 0);
        relay_.sin_family = AF_INET;
        relay_.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        relay_.sin_port = htons(relay_port);
        th_ = std::thread([this] { Run(); });
    }
    ~LossyProxy() {
        stop_ = true;
        th_.join();
        close(fd_);
        close(up_);
    }
    uint16_t port() const { return port_; }
    int forwarded_requests() const { return requests_; }
    int dropped() const { return dropped_; }

private:
    void Run() {
        sockaddr_in client{};
        bool have_client = false;
        while (!stop_) {
            pollfd p[2] = {{fd_, POLLIN, 0}, {up_, POLLIN, 0}};
            if (poll(p, 2, 20) <= 0) continue;
            uint8_t buf[2048];
            if (p[0].revents & POLLIN) {
                socklen_t l = sizeof client;
                ssize_t n = recvfrom(fd_, buf, sizeof buf, 0, (sockaddr *)&client, &l);
                if (n > 0) {
                    have_client = true;
                    requests_++;
                    sendto(up_, buf, (size_t)n, 0, (sockaddr *)&relay_, sizeof relay_);
                }
            }
            if (p[1].revents & POLLIN) {
                ssize_t n = recv(up_, buf, sizeof buf, 0);
                if (n > 0 && have_client) {
                    if (n > 0 && buf[0] == type_ && dropped_ < drop_) {
                        dropped_++;
                    } else {
                        sendto(fd_, buf, (size_t)n, 0, (sockaddr *)&client, sizeof client);
                    }
                }
            }
        }
    }
    int fd_, up_;
    uint16_t port_;
    sockaddr_in relay_{};
    int drop_;
    uint8_t type_;
    std::atomic<int> requests_{0}, dropped_{0};
    std::atomic<bool> stop_{false};
    std::thread th_;
};

TEST_F(RelayIntegration, LostRepliesCauseRetriesButNeverASecondRoomOrMember) {
    RelayProc relay;
    LossyProxy proxy(relay.udp_port(), 2, RELAY_T_ROOM);  // the first two ROOM replies are lost
    std::string via = "127.0.0.1:" + std::to_string(proxy.port());
    vnet *host = RelayClientFor(via, nullptr);
    ASSERT_NE(host, nullptr);
    ASSERT_EQ(Settle(host), VNET_STATUS_READY);  // after ~250 + 500 ms of real retries
    EXPECT_EQ(proxy.dropped(), 2);
    EXPECT_GE(proxy.forwarded_requests(), 3);
    EXPECT_EQ(relay.Stat("rooms_created"), 1) << "a retried CREATE_ROOM must not create another room";
    EXPECT_EQ(relay.Stat("sessions"), 1);
    EXPECT_GE(relay.Stat("handshake_retries"), 2);
    vnet_status_info st;
    vnet_status(host, &st);
    EXPECT_EQ(Str(st.self), "10.0.0.1:0");

    // The same for JOIN_ROOM: the joiner takes one address, not several.
    LossyProxy proxy2(relay.udp_port(), 2, RELAY_T_ROOM);
    std::string via2 = "127.0.0.1:" + std::to_string(proxy2.port());
    vnet *guest = RelayClientFor(via2, st.room);
    ASSERT_NE(guest, nullptr);
    ASSERT_EQ(Settle(guest), VNET_STATUS_READY);
    vnet_status_info gs;
    vnet_status(guest, &gs);
    EXPECT_EQ(Str(gs.self), "10.0.0.2:0");
    EXPECT_EQ(relay.Stat("sessions"), 2);
    vnet *third = RelayClientFor(relay.udp(), st.room);
    ASSERT_EQ(Settle(third), VNET_STATUS_READY);
    vnet_status(third, &gs);
    EXPECT_EQ(Str(gs.self), "10.0.0.3:0") << "the retried JOIN used up an address";
    vnet_destroy(third);
    vnet_destroy(guest);
    vnet_destroy(host);
}

// A UDP forwarder standing in for a NAT: it relays between one client socket
// and the relay through an upstream socket that the test can replace, which
// changes the source address (and port) the relay sees.
class Nat {
public:
    explicit Nat(uint16_t relay_port) {
        client_side_ = socket(AF_INET, SOCK_DGRAM, 0);
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        EXPECT_EQ(bind(client_side_, (sockaddr *)&a, sizeof a), 0);
        socklen_t l = sizeof a;
        getsockname(client_side_, (sockaddr *)&a, &l);
        port_ = ntohs(a.sin_port);
        relay_.sin_family = AF_INET;
        relay_.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        relay_.sin_port = htons(relay_port);
        up_ = socket(AF_INET, SOCK_DGRAM, 0);
        th_ = std::thread([this] { Run(); });
    }
    ~Nat() {  // also runs when an ASSERT leaves the test early
        stop_ = true;
        th_.join();
        close(client_side_);
        close(up_);
    }
    uint16_t port() const { return port_; }
    void Rebind() {  // a new mapping: the relay now sees another source port
        std::lock_guard<std::mutex> lk(mu_);
        close(up_);
        up_ = socket(AF_INET, SOCK_DGRAM, 0);
    }

private:
    void Run() {
        sockaddr_in client{};
        bool have = false;
        while (!stop_) {
            std::unique_lock<std::mutex> lk(mu_);
            pollfd p[2] = {{client_side_, POLLIN, 0}, {up_, POLLIN, 0}};
            if (poll(p, 2, 0) <= 0) {
                // Sleep without the lock. Holding it here left Rebind() only
                // the instant between unlock and the next lock (std::mutex
                // is not fair), so it could wait for seconds.
                lk.unlock();
                std::this_thread::sleep_for(std::chrono::microseconds(200));
                continue;
            }
            uint8_t buf[2048];
            if (p[0].revents & POLLIN) {
                socklen_t cl = sizeof client;
                ssize_t n = recvfrom(client_side_, buf, sizeof buf, 0, (sockaddr *)&client, &cl);
                if (n > 0) {
                    have = true;
                    sendto(up_, buf, (size_t)n, 0, (sockaddr *)&relay_, sizeof relay_);
                }
            }
            if (p[1].revents & POLLIN) {
                ssize_t n = recv(up_, buf, sizeof buf, 0);
                if (n > 0 && have) sendto(client_side_, buf, (size_t)n, 0, (sockaddr *)&client, sizeof client);
            }
        }
    }
    int client_side_, up_;
    uint16_t port_;
    sockaddr_in relay_{};
    std::mutex mu_;
    std::atomic<bool> stop_{false};
    std::thread th_;
};

// Send `text` from (a, sa) to `to` every few ms until it arrives at (b, sb):
// the datagram is unreliable and a path change takes a round trip to settle.
bool SendUntilReceived(vnet *a, int sa, const std::string &text, const vnet_addr &to, vnet *b, int sb,
                       Rx *rx, int timeout_ms = 8000) {
    auto deadline = In(timeout_ms);
    size_t before = rx->data.size();
    while (Clock::now() < deadline) {
        Send(a, sa, text, to);
        for (int i = 0; i < 20; i++) {
            vnet_poll(a);
            vnet_poll(b);
            std::string d;
            vnet_addr f{};
            if (Recv(b, sb, &d, &f) >= 0) {
                rx->data.push_back(d);
                rx->from.push_back(Str(f));
            }
            if (rx->data.size() > before) return true;
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
    }
    return false;
}

TEST_F(RelayIntegration, LostRetryRepliesAreJustRetriedAndKeepNoStateAtTheRelay) {
    RelayProc relay;
    LossyProxy proxy(relay.udp_port(), 3, RELAY_T_RETRY);  // the first three RETRYs are lost
    std::string via = "127.0.0.1:" + std::to_string(proxy.port());
    vnet *host = RelayClientFor(via, nullptr);
    ASSERT_NE(host, nullptr);
    // While the RETRYs are being lost the relay has created nothing at all.
    for (int i = 0; i < 20; i++) {
        vnet_poll(host);
        if (proxy.dropped() >= 3) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    EXPECT_EQ(relay.Stat("rooms_created"), 0);
    EXPECT_EQ(relay.Stat("sessions"), 0);
    ASSERT_EQ(Settle(host), VNET_STATUS_READY);
    EXPECT_EQ(proxy.dropped(), 3);
    EXPECT_EQ(relay.Stat("rooms_created"), 1);
    EXPECT_EQ(relay.Stat("sessions"), 1);
    EXPECT_GE(relay.Stat("retries_sent"), 4);
    vnet_destroy(host);
}

TEST_F(RelayIntegration, SessionSurvivesNatRebindingBecauseTheTokenIsTheIdentity) {
    RelayProc relay;
    vnet *host = RelayClientFor(relay.udp(), nullptr);
    ASSERT_EQ(Settle(host), VNET_STATUS_READY);
    Nat nat(relay.udp_port());
    std::string via = "127.0.0.1:" + std::to_string(nat.port());
    vnet *guest = RelayClientFor(via, RoomOf(host).c_str());
    ASSERT_EQ(Settle(guest), VNET_STATUS_READY);
    int hs = vnet_open(host, 1), gs = vnet_open(guest, 2);
    Rx at_guest, at_host;
    ASSERT_TRUE(SendUntilReceived(host, hs, "before", A("10.0.0.2:2"), guest, gs, &at_guest));

    nat.Rebind();
    // The guest's next datagram arrives from a new source port. The relay does
    // not trust the new source yet: it challenges it, the client answers from
    // the same socket, and only then does the session move.
    ASSERT_TRUE(SendUntilReceived(guest, gs, "from-the-new-port", A("10.0.0.1:1"), host, hs, &at_host));
    ASSERT_TRUE(SendUntilReceived(host, hs, "after", A("10.0.0.2:2"), guest, gs, &at_guest));
    EXPECT_EQ(at_guest.data.back(), "after");  // the relay now sends to the guest's new address
    EXPECT_EQ(vnet_status(guest, nullptr), VNET_STATUS_READY);
    EXPECT_GE(relay.Stat("path_migrations"), 1);
    EXPECT_GE(relay.Stat("path_challenges"), 1);
    vnet_destroy(guest);
    vnet_destroy(host);
}

// ------------------------------------------------------------ the room list

// Poll every context until the listing state of the first is `want`.
int AwaitListing(const std::vector<vnet *> &pumps, int want, int timeout_ms = 8000) {
    auto deadline = In(timeout_ms);
    vnet_status_info st;
    for (;;) {
        for (vnet *p : pumps) vnet_poll(p);
        vnet_status(pumps[0], &st);
        if (st.listing == want || Clock::now() > deadline) return st.listing;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
}

bool Contains(const std::string &hay, const std::string &needle) { return hay.find(needle) != std::string::npos; }

TEST_F(RelayIntegration, AListedRoomIsOnTheRelaysPageUntilItIsTakenOff) {
    RelayProc relay({"-rooms", "-rooms-link-sites", "https://a.example"});
    // The longest link there is, with a game's own parameters.
    std::string url = "https://a.example/?data=%2Ffiles%2Fmymod.zip&data=Bob's.wad&join={code}&pad=";
    url += std::string(VNET_MAX_JOIN_URL - url.size(), 'p');
    vnet_listing l{};
    l.listed = 1;
    l.game = "Test \"game\"";
    l.info = "Gr\xc3\xbc\xc3\x9f" "e \xf0\x9f\x98\x80";
    l.join_url = url.c_str();
    l.max_players = 8;
    vnet *host = RelayClientFor(relay.udp(), nullptr);
    ASSERT_EQ(Settle(host), VNET_STATUS_READY);
    EXPECT_TRUE(Contains(relay.Rooms(), "{\"rooms\":[]}")) << "a room is not listed unless it asks";
    ASSERT_EQ(vnet_set_listing(host, &l), VNET_OK);
    ASSERT_EQ(AwaitListing({host}, VNET_LISTING_LISTED), VNET_LISTING_LISTED);
    vnet_status_info st;
    vnet_status(host, &st);
    EXPECT_EQ(st.listing_refused, 0);
    std::string want = url;
    want.replace(want.find("{code}"), 6, st.room);
    for (size_t i; (i = want.find('&')) != std::string::npos;) want.replace(i, 1, "\x01");
    for (size_t i; (i = want.find('\x01')) != std::string::npos;) want.replace(i, 1, "\\u0026");
    vnet *guest = RelayClientFor(relay.udp(), st.room);
    ASSERT_EQ(Settle(guest), VNET_STATUS_READY);
    std::this_thread::sleep_for(std::chrono::milliseconds(2100));  // the page is kept for 2 s
    std::string rooms = relay.Rooms();
    EXPECT_TRUE(Contains(rooms, std::string("\"code\":\"") + st.room + "\"")) << rooms;
    EXPECT_TRUE(Contains(rooms, "\"game\":\"Test \\\"game\\\"\"")) << rooms;
    EXPECT_TRUE(Contains(rooms, "\"players\":2,\"max_players\":8,\"full\":false")) << rooms;
    EXPECT_TRUE(Contains(rooms, std::string("\"info\":\"") + l.info + "\"")) << rooms;
    EXPECT_TRUE(Contains(rooms, "\"join_url\":\"" + want + "\"")) << rooms;

    // A change, then off.
    l.info = "second map";
    ASSERT_EQ(vnet_set_listing(host, &l), VNET_OK);
    EXPECT_EQ(AwaitListing({host, guest}, VNET_LISTING_LISTED), VNET_LISTING_LISTED);
    std::this_thread::sleep_for(std::chrono::milliseconds(2100));
    EXPECT_TRUE(Contains(relay.Rooms(), "\"info\":\"second map\""));
    ASSERT_EQ(vnet_set_listing(host, nullptr), VNET_OK);
    EXPECT_EQ(AwaitListing({host, guest}, VNET_LISTING_NONE), VNET_LISTING_NONE);
    std::this_thread::sleep_for(std::chrono::milliseconds(2100));
    EXPECT_TRUE(Contains(relay.Rooms(), "{\"rooms\":[]}"));
    vnet_destroy(guest);
    vnet_destroy(host);
}

TEST_F(RelayIntegration, AListingTheOperatorAllowsOnlyInPart) {
    RelayProc relay({"-rooms", "-rooms-info=false", "-rooms-link-sites", "https://a.example"});
    vnet_listing l{};
    l.listed = 1;
    l.game = "g";
    l.info = "x";
    l.join_url = "https://elsewhere.example/?j={code}";
    vnet_config cfg;
    vnet_config_init(&cfg);
    cfg.backend = VNET_BACKEND_RELAY_UDP;
    std::string addr = relay.udp();
    cfg.relay = addr.c_str();
    cfg.ignore_env = 1;
    cfg.listing = &l;  // from the start
    vnet *host = vnet_create(&cfg, nullptr);
    ASSERT_NE(host, nullptr);
    ASSERT_EQ(AwaitListing({host}, VNET_LISTING_LISTED), VNET_LISTING_LISTED);
    vnet_status_info st;
    vnet_status(host, &st);
    EXPECT_EQ(st.listing_refused, VNET_LISTING_NO_INFO | VNET_LISTING_NO_LINK);
    std::string rooms = relay.Rooms();
    EXPECT_TRUE(Contains(rooms, "\"game\":\"g\"")) << rooms;
    EXPECT_FALSE(Contains(rooms, "join_url")) << rooms;
    EXPECT_FALSE(Contains(rooms, "\"info\"")) << rooms;
    vnet_destroy(host);
}

TEST_F(RelayIntegration, ARelayWithThePageOffIsUnsupportedAtOnce) {
    RelayProc relay;
    vnet *host = RelayClientFor(relay.udp(), nullptr);
    ASSERT_EQ(Settle(host), VNET_STATUS_READY);
    vnet_listing l{};
    l.listed = 1;
    l.game = "g";
    ASSERT_EQ(vnet_set_listing(host, &l), VNET_OK);
    // Well inside the 5 s an older relay takes to be given up on.
    EXPECT_EQ(AwaitListing({host}, VNET_LISTING_UNSUPPORTED, 3000), VNET_LISTING_UNSUPPORTED);
    EXPECT_EQ(vnet_status(host, nullptr), VNET_STATUS_READY);
    EXPECT_TRUE(Contains(relay.Rooms(), " 404 "));
    vnet_destroy(host);
}

// The next notice of `v`, polling every context meanwhile.
bool NextMemberEvent(const std::vector<vnet *> &pumps, vnet *v, vnet_member_event *e, int timeout_ms) {
    auto deadline = In(timeout_ms);
    for (;;) {
        for (vnet *p : pumps) vnet_poll(p);
        if (vnet_next_member_event(v, e)) return true;
        if (Clock::now() > deadline) return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
}

vnet *MemberClientFor(const std::string &relay, const char *room) {
    vnet_config cfg;
    vnet_config_init(&cfg);
    cfg.backend = VNET_BACKEND_RELAY_UDP;
    cfg.relay = relay.c_str();
    cfg.room = room;
    cfg.ignore_env = 1;
    cfg.members = 1;
    return vnet_create(&cfg, nullptr);
}

// Who is in the room, against the real relay: a member that joins, one that
// leaves, and one whose process is killed, which the relay notices only by its
// silence, after its 15 s.
TEST_F(RelayIntegration, MembersAreToldWhoCameLeftAndWasKilled) {
    RelayProc relay;
    vnet *host = MemberClientFor(relay.udp(), nullptr);
    ASSERT_NE(host, nullptr);
    ASSERT_EQ(Settle(host), VNET_STATUS_READY);
    std::string code = RoomOf(host);

    int ready[2];
    ASSERT_EQ(pipe(ready), 0);
    pid_t child = fork();
    if (child == 0) {  // a member that will be killed
        close(ready[0]);
        vnet *v = MemberClientFor(relay.udp(), code.c_str());
        while (v && vnet_status(v, nullptr) == VNET_STATUS_CONNECTING) {
            vnet_wait(v, 100);
            vnet_poll(v);
        }
        char ok = v && vnet_status(v, nullptr) == VNET_STATUS_READY;
        if (write(ready[1], &ok, 1) != 1) _exit(1);
        for (;;) {
            vnet_wait(v, 1000);
            vnet_poll(v);
        }
    }
    close(ready[1]);
    char ok = 0;
    pollfd p{ready[0], POLLIN, 0};
    bool entered = poll(&p, 1, 10000) == 1 && read(ready[0], &ok, 1) == 1 && ok;
    close(ready[0]);

    vnet_member_event e{};
    bool joined = entered && NextMemberEvent({host}, host, &e, 5000);
    kill(child, SIGKILL);
    waitpid(child, nullptr, 0);
    ASSERT_TRUE(joined);
    EXPECT_EQ(e.type, VNET_MEMBER_JOINED);
    EXPECT_EQ(Str(e.member.addr), "10.0.0.2:0");
    EXPECT_EQ(e.member.id, 2u);

    // Another joins and leaves of its own accord.
    vnet *guest = MemberClientFor(relay.udp(), code.c_str());
    ASSERT_NE(guest, nullptr);
    ASSERT_EQ(Settle(guest), VNET_STATUS_READY);
    ASSERT_TRUE(NextMemberEvent({host, guest}, host, &e, 5000));
    EXPECT_EQ(e.member.id, 3u);
    vnet_member who[8];
    EXPECT_EQ(vnet_members(host, who, 8), 3);
    ASSERT_TRUE(NextMemberEvent({host, guest}, guest, &e, 5000));
    EXPECT_EQ(e.before, 1);
    vnet_destroy(guest);
    ASSERT_TRUE(NextMemberEvent({host}, host, &e, 5000));
    EXPECT_EQ(e.type, VNET_MEMBER_LEFT);
    EXPECT_EQ(e.member.id, 3u);
    EXPECT_EQ(e.why, VNET_LEFT_BYE);

    ASSERT_TRUE(NextMemberEvent({host}, host, &e, 25000));
    EXPECT_EQ(e.type, VNET_MEMBER_LEFT);
    EXPECT_EQ(e.member.id, 2u);
    EXPECT_EQ(e.why, VNET_LEFT_TIMED_OUT);
    EXPECT_EQ(vnet_members(host, who, 8), 1);
    vnet_destroy(host);
}

// The host's controls against the real relay, over UDP.
TEST_F(RelayIntegration, TheHostRemovesBansAndCloses) {
    RelayProc relay;
    vnet *host = MemberClientFor(relay.udp(), nullptr);
    ASSERT_NE(host, nullptr);
    ASSERT_EQ(Settle(host), VNET_STATUS_READY);
    std::string code = RoomOf(host);
    vnet *a = MemberClientFor(relay.udp(), code.c_str());
    vnet *b = MemberClientFor(relay.udp(), code.c_str());
    ASSERT_NE(a, nullptr);
    ASSERT_NE(b, nullptr);
    ASSERT_EQ(Settle(a), VNET_STATUS_READY);
    ASSERT_EQ(Settle(b), VNET_STATUS_READY);
    vnet_member who[8];
    auto until = [&](std::vector<vnet *> all, auto done) {
        for (int i = 0; i < 500; i++) {
            if (done()) return true;  // (once: done() may take what it finds)
            for (vnet *v : all) vnet_poll(v);
            usleep(10000);
        }
        return false;
    };
    ASSERT_TRUE(until({host, a, b}, [&] { return vnet_members(host, who, 8) == 3; }));

    auto failed = [](vnet *v) {
        vnet_status_info i;
        return vnet_status(v, &i) == VNET_STATUS_FAILED ? i.error : 0;
    };
    auto result = [&](vnet_host_result *r) {
        return until({host, a, b}, [&] { return vnet_next_host_result(host, r) == 1; });
    };
    vnet_host_result r{};
    ASSERT_EQ(vnet_remove_member(host, &who[1], 0), VNET_OK);
    ASSERT_TRUE(result(&r));
    EXPECT_EQ(r.what, VNET_HOST_REMOVE);
    EXPECT_EQ(r.result, VNET_HOST_DONE);
    ASSERT_TRUE(until({host, a, b}, [&] { return failed(a) != 0; }));
    EXPECT_EQ(failed(a), VNET_EREMOVED);
    EXPECT_EQ(failed(b), 0);
    ASSERT_TRUE(until({host, b}, [&] { return vnet_members(host, who, 8) == 2; }));

    // Every client here has the host's own address, which is never banned.
    ASSERT_EQ(vnet_remove_member(host, &who[1], 1), VNET_OK);
    ASSERT_TRUE(result(&r));
    EXPECT_EQ(r.result, VNET_HOST_BAN_OWN);
    ASSERT_TRUE(until({host, b}, [&] { return failed(b) != 0; }));
    EXPECT_EQ(failed(b), VNET_EREMOVED);

    vnet *c = MemberClientFor(relay.udp(), code.c_str());
    ASSERT_NE(c, nullptr);
    ASSERT_EQ(Settle(c), VNET_STATUS_READY);
    ASSERT_EQ(vnet_close_room(host), VNET_OK);
    ASSERT_TRUE(result(&r));
    EXPECT_EQ(r.what, VNET_HOST_CLOSE);
    EXPECT_EQ(r.result, VNET_HOST_DONE);
    ASSERT_TRUE(until({host, c}, [&] { return failed(c) != 0; }));
    EXPECT_EQ(failed(c), VNET_ECLOSED);
    EXPECT_EQ(failed(host), 0);

    vnet *late = MemberClientFor(relay.udp(), code.c_str());
    ASSERT_NE(late, nullptr);
    ASSERT_EQ(Settle(late), VNET_STATUS_FAILED);
    EXPECT_EQ(failed(late), VNET_ELOCKED);
    for (vnet *v : {host, a, b, c, late}) vnet_destroy(v);
}

TEST_F(RelayIntegration, LockAndPassword) {
    RelayProc relay;
    auto make = [&](const char *room, const char *password) {
        vnet_config cfg;
        vnet_config_init(&cfg);
        cfg.backend = VNET_BACKEND_RELAY_AUTO;
        cfg.relay = "wss://relay.example.org/vnet";
        cfg.relay_udp = relay.udp().c_str();
        cfg.ignore_env = 1;
        cfg.room = room;
        cfg.password = password;
        return vnet_create(&cfg, nullptr);
    };
    vnet *host = make(nullptr, "open sesame");
    ASSERT_NE(host, nullptr);
    ASSERT_EQ(Settle(host), VNET_STATUS_READY);
    std::string code = RoomOf(host);
    auto result = [&](int what, int expect) {
        vnet_host_result r{};
        for (int i = 0; i < 500 && vnet_next_host_result(host, &r) == 0; i++) {
            vnet_poll(host);
            usleep(10000);
        }
        EXPECT_EQ(r.what, what);
        EXPECT_EQ(r.result, expect);
    };
    result(VNET_HOST_PASSWORD, VNET_HOST_DONE);
    auto join = [&](const char *password) {
        vnet *v = make(code.c_str(), password);
        EXPECT_NE(v, nullptr);
        int state = Settle(v);
        vnet_status_info i;
        vnet_status(v, &i);
        vnet_destroy(v);
        return state == VNET_STATUS_READY ? 0 : i.error;
    };
    EXPECT_EQ(join(nullptr), VNET_EPASSWORD);
    EXPECT_EQ(join("open says me"), VNET_EPASSWORD);
    EXPECT_EQ(join("open sesame"), 0);
    ASSERT_EQ(vnet_lock_room(host, 1), VNET_OK);
    result(VNET_HOST_LOCK, VNET_HOST_DONE);
    EXPECT_EQ(join("open sesame"), VNET_ELOCKED);
    ASSERT_EQ(vnet_lock_room(host, 0), VNET_OK);
    result(VNET_HOST_LOCK, VNET_HOST_DONE);
    ASSERT_EQ(vnet_set_password(host, nullptr), VNET_OK);
    result(VNET_HOST_PASSWORD, VNET_HOST_DONE);
    EXPECT_EQ(join(nullptr), 0);
    EXPECT_EQ(join("one too many is no harm"), 0);
    ASSERT_EQ(vnet_close_room(host), VNET_OK);
    result(VNET_HOST_CLOSE, VNET_HOST_DONE);
    ASSERT_EQ(vnet_lock_room(host, 0), VNET_OK);
    result(VNET_HOST_LOCK, VNET_HOST_REFUSED);
    EXPECT_EQ(join(nullptr), VNET_ELOCKED);
    vnet_destroy(host);
}

// A forwarder that can be told to lose everything the relay sends.
class DeafProxy {
public:
    explicit DeafProxy(uint16_t relay_port) {
        server_.sin_family = AF_INET;
        server_.sin_port = htons(relay_port);
        inet_pton(AF_INET, "127.0.0.1", &server_.sin_addr);
        front_ = Bound();
        back_ = Bound();
        sockaddr_in a{};
        socklen_t len = sizeof a;
        getsockname(front_, (sockaddr *)&a, &len);
        addr_ = "127.0.0.1:" + std::to_string(ntohs(a.sin_port));
        thread_ = std::thread([this] { Run(); });
    }
    ~DeafProxy() {
        stop_ = true;
        thread_.join();
        close(front_);
        close(back_);
    }
    const std::string &addr() const { return addr_; }
    std::atomic<bool> deaf{false};

private:
    static int Bound() {
        int fd = socket(AF_INET, SOCK_DGRAM, 0);
        sockaddr_in a{};
        a.sin_family = AF_INET;
        inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
        EXPECT_EQ(bind(fd, (sockaddr *)&a, sizeof a), 0);
        return fd;
    }
    void Run() {
        sockaddr_in client{};
        socklen_t client_len = 0;
        uint8_t buf[2048];
        while (!stop_) {
            pollfd p[2] = {{front_, POLLIN, 0}, {back_, POLLIN, 0}};
            if (poll(p, 2, 5) <= 0) continue;
            if (p[0].revents & POLLIN) {
                client_len = sizeof client;
                ssize_t n = recvfrom(front_, buf, sizeof buf, 0, (sockaddr *)&client, &client_len);
                if (n > 0) sendto(back_, buf, (size_t)n, 0, (sockaddr *)&server_, sizeof server_);
            }
            if (p[1].revents & POLLIN) {
                ssize_t n = recv(back_, buf, sizeof buf, 0);
                if (n > 0 && !deaf && client_len) sendto(front_, buf, (size_t)n, 0, (sockaddr *)&client, client_len);
            }
        }
    }
    sockaddr_in server_{};
    int front_ = -1, back_ = -1;
    std::string addr_;
    std::atomic<bool> stop_{false};
    std::thread thread_;
};

// Listed while the relay's answers are lost for 5.2 s, on a clock that runs
// fifty times as fast: the relay has the room, the client has given up counting.
struct AnswersLost {
    RelayProc relay{{"-rooms"}};
    DeafProxy proxy{relay.udp_port()};
    TestClockState clk;
    vnet *v = nullptr;

    ~AnswersLost() { vnet_destroy(v); }
    int Listing() {
        vnet_status_info st;
        vnet_status(v, &st);
        return st.listing;
    }
    // Let `ms` of the client's time pass.
    void Run(int ms) {
        for (int t = 0; t < ms; t += 100) {
            clk.now += 100;
            vnet_poll(v);
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
    }
    // Let time pass until the state is `want`, at most `ms`.
    int Until(int want, int ms) {
        for (int t = 0; t < ms && Listing() != want; t += 100) Run(100);
        return Listing();
    }
    bool OnThePage() {
        std::this_thread::sleep_for(std::chrono::milliseconds(2100));  // the page is kept for 2 s
        return relay.Rooms().find("\"game\":\"g\"") != std::string::npos;
    }
    void Start() {
        v = RelayClientFor(proxy.addr(), nullptr, nullptr, TestClockFn, &clk);
        ASSERT_NE(v, nullptr);
        ASSERT_EQ(Settle(v), VNET_STATUS_READY);
        proxy.deaf = true;
        vnet_listing l{};
        l.listed = 1;
        l.game = "g";
        l.info = "x";
        ASSERT_EQ(vnet_set_listing(v, &l), VNET_OK);
        Run(5200);
        ASSERT_EQ(Listing(), VNET_LISTING_UNSUPPORTED);
        proxy.deaf = false;
        ASSERT_TRUE(OnThePage()) << "the relay had the LISTING all along";
        ASSERT_EQ(vnet_status(v, nullptr), VNET_STATUS_READY);
    }
};

TEST_F(RelayIntegration, ARoomListedIsGoneSoonAfterTheClientTimesOut) {
    RelayProc relay{{"-rooms"}};
    DeafProxy proxy{relay.udp_port()};
    TestClockState clk;
    vnet *v = RelayClientFor(proxy.addr(), nullptr, nullptr, TestClockFn, &clk);
    ASSERT_NE(v, nullptr);
    ASSERT_EQ(Settle(v), VNET_STATUS_READY);
    vnet_listing l{};
    l.listed = 1;
    l.game = "g";
    ASSERT_EQ(vnet_set_listing(v, &l), VNET_OK);
    vnet_status_info st{};
    auto run = [&] {
        clk.now += 100;
        vnet_poll(v);
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
        vnet_status(v, &st);
    };
    for (int i = 0; i < 50 && st.listing != VNET_LISTING_LISTED; i++) run();
    ASSERT_EQ(st.listing, VNET_LISTING_LISTED);
    proxy.deaf = true;
    for (int i = 0; i < 400 && st.state == VNET_STATUS_READY; i++) run();
    ASSERT_EQ(st.state, VNET_STATUS_FAILED);
    // Well inside the relay's own 15 s (real time: about 1 s so far).
    std::this_thread::sleep_for(std::chrono::milliseconds(2100));  // the page is kept for 2 s
    EXPECT_EQ(relay.Rooms().find("\"game\":\"g\""), std::string::npos) << relay.Rooms();
    vnet_destroy(v);
}

TEST_F(RelayIntegration, ARoomListedWhileTheAnswersWereLostCanStillBeTakenOff) {
    AnswersLost t;
    t.Start();
    if (HasFatalFailure()) return;
    ASSERT_EQ(vnet_set_listing(t.v, nullptr), VNET_OK);
    EXPECT_EQ(t.Listing(), VNET_LISTING_PENDING);
    EXPECT_EQ(t.Until(VNET_LISTING_NONE, 3000), VNET_LISTING_NONE);
    EXPECT_FALSE(t.OnThePage());
}

TEST_F(RelayIntegration, ARoomListedWhileTheAnswersWereLostIsSeenToBeListedInTheEnd) {
    AnswersLost t;
    t.Start();
    if (HasFatalFailure()) return;
    EXPECT_EQ(t.Until(VNET_LISTING_LISTED, 40000), VNET_LISTING_LISTED);
    EXPECT_TRUE(t.OnThePage());
    EXPECT_NE(t.relay.Rooms().find("\"info\":\"x\""), std::string::npos);
}

// A UDP forwarder that holds every datagram, both ways, for `ms`: a member who
// is that far from the relay. (VNET_IMPAIR delays the game's datagrams only, not
// the echoes, so the distance is put into the network itself.)
class SlowProxy {
public:
    SlowProxy(uint16_t relay_port, int ms) : ms_(ms) {
        fd_ = socket(AF_INET, SOCK_DGRAM, 0);
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        EXPECT_EQ(bind(fd_, (sockaddr *)&a, sizeof a), 0);
        socklen_t l = sizeof a;
        getsockname(fd_, (sockaddr *)&a, &l);
        port_ = ntohs(a.sin_port);
        up_ = socket(AF_INET, SOCK_DGRAM, 0);
        relay_.sin_family = AF_INET;
        relay_.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        relay_.sin_port = htons(relay_port);
        th_ = std::thread([this] { Run(); });
    }
    ~SlowProxy() {
        stop_ = true;
        th_.join();
        close(fd_);
        close(up_);
    }
    std::string addr() const { return "127.0.0.1:" + std::to_string(port_); }

private:
    struct Held {
        Clock::time_point due;
        bool up;
        Bytes data;
    };
    void Run() {
        sockaddr_in client{};
        bool have_client = false;
        std::deque<Held> held;  // in order of arrival, which is the order of being due
        while (!stop_) {
            pollfd p[2] = {{fd_, POLLIN, 0}, {up_, POLLIN, 0}};
            poll(p, 2, 1);
            uint8_t buf[2048];
            if (p[0].revents & POLLIN) {
                socklen_t l = sizeof client;
                ssize_t n = recvfrom(fd_, buf, sizeof buf, 0, (sockaddr *)&client, &l);
                if (n > 0) {
                    have_client = true;
                    held.push_back({In(ms_), true, Bytes(buf, buf + n)});
                }
            }
            if (p[1].revents & POLLIN) {
                ssize_t n = recv(up_, buf, sizeof buf, 0);
                if (n > 0) held.push_back({In(ms_), false, Bytes(buf, buf + n)});
            }
            while (!held.empty() && held.front().due <= Clock::now()) {
                const Held &h = held.front();
                if (h.up) sendto(up_, h.data.data(), h.data.size(), 0, (sockaddr *)&relay_, sizeof relay_);
                else if (have_client)
                    sendto(fd_, h.data.data(), h.data.size(), 0, (sockaddr *)&client, sizeof client);
                held.pop_front();
            }
        }
    }
    int fd_, up_, ms_;
    uint16_t port_;
    sockaddr_in relay_{};
    std::atomic<bool> stop_{false};
    std::thread th_;
};

// Two native players with vnet_config.peer_rtt; `direct` is the guest's setting.
struct Pinging {
    vnet *host = nullptr, *guest = nullptr;
    int hs = -1, gs = -1;
    static vnet *Make(const std::string &relay, const char *room, int direct) {
        vnet_config cfg;
        vnet_config_init(&cfg);
        cfg.backend = VNET_BACKEND_RELAY_UDP;
        cfg.relay = relay.c_str();
        cfg.room = room;
        cfg.ignore_env = 1;
        cfg.peer_rtt = 1;
        cfg.direct = direct;
        return vnet_create(&cfg, nullptr);
    }
    void Start(const std::string &host_via, const std::string &guest_via, int direct = VNET_DIRECT_OFF) {
        host = Make(host_via, nullptr, VNET_DIRECT_OFF);
        ASSERT_NE(host, nullptr);
        ASSERT_EQ(Settle(host), VNET_STATUS_READY);
        guest = Make(guest_via, RoomOf(host).c_str(), direct);
        ASSERT_NE(guest, nullptr);
        ASSERT_EQ(Settle(guest), VNET_STATUS_READY);
        hs = vnet_open(host, 5000);
        gs = vnet_open(guest, 5000);
    }
    // A game's frames for `ms`: a datagram each way about every 20 ms, waiting
    // with vnet_wait() in between as a native server would.
    void Play(int ms) {
        auto end = In(ms), next = Clock::now();
        char buf[64];
        while (Clock::now() < end) {
            if (Clock::now() >= next) {
                next = Clock::now() + std::chrono::milliseconds(20);
                Send(host, hs, "x", A("10.0.0.2:5000"));
                Send(guest, gs, "x", A("10.0.0.1:5000"));
            }
            vnet_wait(host, 1);
            vnet_wait(guest, 1);
            vnet_poll(host);
            vnet_poll(guest);
            while (vnet_recvfrom(host, hs, buf, sizeof buf, nullptr) >= 0) {}
            while (vnet_recvfrom(guest, gs, buf, sizeof buf, nullptr) >= 0) {}
        }
    }
    static vnet_peer_info Info(vnet *v, const char *who) {
        vnet_addr a = A(who);
        vnet_peer_info i{};
        EXPECT_EQ(vnet_get_peer_info(v, &a, &i), VNET_OK);
        return i;
    }
    ~Pinging() {
        vnet_destroy(host);
        vnet_destroy(guest);
    }
};

TEST_F(RelayIntegration, TheRoundTripShowsTheDistanceThroughTheRelay) {
    RelayProc relay;
    SlowProxy far(relay.udp_port(), 60);  // the guest is 60 ms from the relay
    Pinging p;
    p.Start(relay.udp(), far.addr());
    if (HasFatalFailure()) return;
    p.Play(3000);
    for (auto i : {Pinging::Info(p.host, "10.0.0.2:1"), Pinging::Info(p.guest, "10.0.0.1:1")}) {
        EXPECT_EQ(i.path, VNET_PATH_RELAY);
        EXPECT_GE(i.rtt_ms, 119);  // twice the 60 ms, on a clock of whole milliseconds
        EXPECT_LT(i.rtt_ms, 180);
        EXPECT_EQ(i.why, VNET_WHY_OFF_HERE);
    }
}

TEST_F(RelayIntegration, WithDirectOffAtTheRelayTheRoundTripIsNotKnown) {
    RelayProc relay({"-direct=off"});
    Pinging p;
    // The guest asks for direct paths, which a native build has none of.
    p.Start(relay.udp(), relay.udp(), VNET_DIRECT_AUTO);
    if (HasFatalFailure()) return;
    p.Play(3000);
    for (auto i : {Pinging::Info(p.host, "10.0.0.2:1"), Pinging::Info(p.guest, "10.0.0.1:1")}) {
        EXPECT_EQ(i.rtt_ms, -1);
        EXPECT_EQ(i.attempts, 0);
    }
    EXPECT_EQ(Pinging::Info(p.guest, "10.0.0.1:1").why, VNET_WHY_NO_WEBRTC_HERE);
    EXPECT_GE(relay.Stat("direct_blocked"), 1);
}

}  // namespace
