# vnet

Virtual UDP for games: a small, dependency-free C11 library with a non-blocking datagram API and pluggable backends.

| Backend | Use |
|---|---|
| native UDP (`VNET_BACKEND_UDP`) | BSD sockets / Winsock, IPv4 and IPv6 |
| in-process loopback (`VNET_BACKEND_LOOPBACK`) | deterministic multi-peer tests in one thread |
| relay over UDP (`VNET_BACKEND_RELAY_UDP`) | native clients in shared rooms with virtual addresses `10.0.0.N` |
| relay over WebSocket (`VNET_BACKEND_RELAY_WS`) | browser (Emscripten) clients, in the same rooms as native ones |
| relay over WebTransport (`VNET_BACKEND_RELAY_WT`) | browser clients with real unreliable datagrams (no head-of-line blocking) |
| auto (`VNET_BACKEND_RELAY_AUTO`) | one constant for every build: WebTransport, then WebSocket, in a browser; the relay over UDP natively; same game code |

On top of a backend:

| Feature | Use |
|---|---|
| direct paths over **WebRTC** (`vnet_config.direct`) | two browsers in a room send straight to each other, and through the relay when they cannot; off by default, because it shows players each other's IP address |
| join and leave notices (`vnet_config.members`) | be told who is in the room and how somebody went: left, closed the page or fell silent; a relay is needed |
| host controls (`vnet_remove_member()`, `vnet_lock_room()`, `vnet_set_password()`, `vnet_close_room()`) | the room's creator removes or bans a player, locks the room, gives it a password, or closes it; [what a ban cannot do](doco/integration.md#the-hosts-controls) |
| room list (`vnet_set_listing()`) | show a room, with a link to join it, on the relay's public page; off by default |
| impairment (`vnet_config.impair`) | latency, jitter, loss, duplication, reordering on any backend, for tests |

What is tried first and what it falls back to is in [Transports and fallbacks](#transports-and-fallbacks).

The relay itself is a small Go server in [`relay/`](relay/README.md); its wire protocol is in [`doco/relay-protocol.md`](doco/relay-protocol.md). Work briefs and decisions are in [`doco/`](doco/README.md).

vnet carries **unreliable, unordered datagrams only** (at most `VNET_MAX_DATAGRAM` = 1100 bytes). Reliability and ordering are the game protocol's job. Nothing blocks, there are no threads and no global state, and steady-state send/receive does not allocate.

The API is documented in [`include/vnet.h`](include/vnet.h). How to wire it into a game's loop (the per-frame sequence, the status states, what to do on `FAILED`, hidden browser tabs, vendoring without CMake, the API-stability policy) is in [`doco/integration.md`](doco/integration.md).

## Using it from CMake

As a subdirectory or with `FetchContent` (use `GIT_REPOSITORY`; archive downloads can be blocked on some CI/cloud hosts):

```cmake
include(FetchContent)
FetchContent_Declare(vnet
    GIT_REPOSITORY https://github.com/VenKamikaze/vnet.git
    GIT_TAG        v0.10.0)          # pin a release tag or commit
FetchContent_MakeAvailable(vnet)

target_link_libraries(mygame PRIVATE vnet::vnet)
```

Releases are tagged `vMAJOR.MINOR.PATCH`, matching the CMake project version: `v0.1.0` (core, brief 06), `v0.2.0` (relay and WebSocket, brief 10), `v0.3.0` (WebTransport, brief 11), `v0.4.0` (API polish and browser lifecycle, brief 14), `v0.5.0` (WebTransport datagram bursts and `vnet_stats.tx_dropped`, brief 15), `v0.6.0` (direct paths between browsers, brief 16), `v0.7.0` (a page of the games on a relay, brief 17), `v0.8.0` (a STUN server in the relay, for direct paths inside a LAN, brief 18), `v0.9.0` (join and leave notices, brief 19; each player's round trip and why a path is not direct, brief 20), `v0.10.0` (the host removes, bans, locks, sets a password and closes, brief 21). Pin an exact tag: from 0.3.0 on 0.x releases only add to the API, but CMake's `find_package(vnet 0.x)` treats every 0.x as compatible, which is more generous than that (policy in [`doco/integration.md`](doco/integration.md#api-stability)). (Or `add_subdirectory(ext/vnet)` for a submodule.) As a subproject, the tests and install rules are off by default.

Or install it and use `find_package`:

```sh
cmake -S vnet -B build && cmake --build build
cmake --install build --prefix /some/prefix
```

```cmake
find_package(vnet 0.1 REQUIRED)     # with -DCMAKE_PREFIX_PATH=/some/prefix
target_link_libraries(mygame PRIVATE vnet::vnet)
```

Either way the target `vnet::vnet` brings the include path (`#include "vnet.h"`, valid C and C++) and, on Windows, `ws2_32`.

## Example: two sockets exchange a datagram

This uses the in-process loopback backend; swap `VNET_BACKEND_LOOPBACK` for `VNET_BACKEND_UDP` (and real ports) for the network.

```c
#include "vnet.h"
#include <stdio.h>

int main(void) {
    vnet_loopback_network *net = vnet_loopback_network_create();
    vnet_config cfg = {.backend = VNET_BACKEND_LOOPBACK, .loopback_network = net};
    vnet *a = vnet_create(&cfg, NULL);   /* host 127.1.0.1 */
    vnet *b = vnet_create(&cfg, NULL);   /* host 127.1.0.2 */
    int sa = vnet_open(a, 0), sb = vnet_open(b, 5000);

    vnet_addr to;
    vnet_resolve(a, "127.1.0.2:5000", &to);
    vnet_sendto(a, sa, "hello", 5, &to);

    vnet_poll(b);                        /* delivery happens on poll */
    char buf[VNET_MAX_DATAGRAM];
    vnet_addr from;
    int n = vnet_recvfrom(b, sb, buf, sizeof buf, &from);   /* VNET_EAGAIN if empty */
    if (n >= 0) {
        char who[64];
        vnet_addr_to_string(&from, who, sizeof who);
        printf("%.*s from %s\n", n, buf, who);
    }

    vnet_destroy(a); vnet_destroy(b);
    vnet_loopback_network_destroy(net);
}
```

## Playing through the relay (browser and native together)

Start a relay (`relay/README.md`: `go build`, or `docker run`), then point a context at it. The relay backends connect and enter a room asynchronously, so poll `vnet_poll()` and check `vnet_status()`:

```c
vnet_config cfg = {.backend = VNET_BACKEND_RELAY_UDP,   /* VNET_BACKEND_RELAY_WS in an Emscripten build */
                   .relay = "relay.example.org:7777",   /* ws://host:8080/vnet or wss://host/vnet for _WS */
                   .room = NULL};                       /* NULL: create a room; "K7M2QX": join it */
vnet *v = vnet_create(&cfg, NULL);
int s = vnet_open(v, 5000);

vnet_status_info st;
while (vnet_status(v, &st) == VNET_STATUS_CONNECTING) { vnet_poll(v); /* once per frame */ }
if (st.state == VNET_STATUS_FAILED) { /* st.error: VNET_ENOROOM, VNET_EROOMFULL, VNET_ETIMEDOUT, ... */ }
/* st.room is the code to show the other players; st.self is our address, 10.0.0.N */

vnet_addr host;
vnet_resolve(v, "room-host:5000", &host);              /* the creator is always 10.0.0.1 */
vnet_sendto(v, s, "hello", 5, &host);                  /* from here on, the ordinary API */
```

Everything after setup is the usual API: sockets are local ports, destinations are `10.0.0.N:port`, datagrams are unreliable and at most `VNET_MAX_DATAGRAM` bytes. Datagrams only ever reach members of your room. Over WebSocket the transport happens to be reliable and ordered; do not rely on that. A context that falls out of its room (relay restart, timeout) becomes `VNET_STATUS_FAILED` with `VNET_ECLOSED` or `VNET_ETIMEDOUT`; create a new one to rejoin.

`examples/relay_peer.c` is a complete two-player program for both worlds. Building for the browser needs a pinned Emscripten SDK:

```sh
scripts/setup-emsdk.sh                 # once: installs emsdk into .emsdk (git clone + pinned release)
scripts/setup-firefox.sh               # once, optional: a pinned Firefox release into .firefox (Linux x86-64)
scripts/test-lan-direct.sh             # as root: direct paths between two subnets, built of network namespaces
scripts/test-browser.sh                # builds relay, native peer and wasm page; runs Chromium, and Firefox if installed, via Playwright
```

## Transports and fallbacks

A player reaches the relay over one of three transports. Two browsers in the same room can also send to each other directly, over WebRTC. The game's code is the same for all of them.

### What is tried, and what it falls back to

With `VNET_BACKEND_RELAY_AUTO`, the one to pick unless you know better:

| Build | 1. Enter the room | If that does not work | 2. Once in the room, with `direct` on |
|---|---|---|---|
| browser | **WebTransport** | **WebSocket** | **WebRTC** to each other browser that has it on too; every other pair stays on the relay |
| native | **UDP** to the relay | nothing: the context becomes `FAILED` | nothing: stays on the relay |

The two steps are separate, and so are their fallbacks:

- **WebTransport to WebSocket, once, before the room is entered.** It happens when WebTransport cannot be opened (an older browser, blocked UDP, a relay without `-wt`), when the room is not entered within `wt_timeout_ms` (default 3 s), or when a full-size datagram does not fit. From `READY` on the transport never changes: if it is lost, the context is `FAILED` and the game makes a new one. A refusal by the relay (no such room, room full, locked, wrong password) is final and is not tried again over WebSocket.
- **WebRTC to relay, per pair of players, at any time.** Datagrams go through the relay until the direct path works, and again when it stops working: at once if the browser reports the loss, otherwise after about a second of silence. vnet tries again by itself later. The game stays `READY` throughout.
- **WebRTC never replaces the relay connection.** The players set up their direct paths through the relay and fall back to it, so a player who loses the relay loses the session, direct paths included.
- **There is no TURN server and no fallback to one.** The relay already does that job.

`vnet_status()` names the transport to the relay (`st.transport`: `"relay-wt"`, `"relay-ws"` or `"relay-udp"`). `vnet_peer_path(v, &peer)` tells whether one player is reached directly or through the relay, and `vnet_get_peer_info()` the round trip to that player (with `vnet_config.peer_rtt`) and, if the path is not direct, [the likely reason](doco/integration.md#when-there-is-no-direct-path).

### Compared

| | UDP (`RELAY_UDP`) | WebSocket (`RELAY_WS`) | WebTransport (`RELAY_WT`) | WebRTC (`vnet_config.direct`) |
|---|---|---|---|---|
| Runs in | native programs | browsers (Emscripten) | browsers (Emscripten) | browsers (Emscripten) |
| Connects | player to relay | player to relay | player to relay | player to player, beside the relay connection |
| Semantics | unreliable datagrams | **reliable, ordered** byte stream carrying datagram-sized messages; one lost TCP segment delays everything behind it (head-of-line blocking) | unreliable datagrams (QUIC); a lost datagram is lost and delays nothing | unreliable datagrams (an unordered data channel without retransmission) |
| What the game sees | datagrams may be lost, duplicated, reordered | the same API, but nothing is ever lost or reordered unless the relay drops it (do not rely on that) | datagrams may be lost, reordered (rarely duplicated) | datagrams may be lost, reordered, and around a change of path also duplicated; the round-trip time changes with the path |
| Browser support | n/a | all | Chrome/Edge 97+, Firefox 114+, Safari 26.4+ (macOS, iOS): [Baseline](https://web-platform-dx.github.io/web-features/) "newly available" since 2026-03-24, not yet "widely available"; `serverCertificateHashes` (used for local development) is Chrome/Edge 100+, Firefox 125+, Safari 26.4+ | tested in Chromium and Firefox, also with each other; not tested in Safari |
| Relay port | UDP 7777 | TCP 8080, or 443 behind a TLS proxy | UDP (443 or any), HTTP/3 | none of its own |
| Encryption | none | `wss://` via a reverse proxy (Caddy, nginx), as far as the relay | built in (QUIC), as far as the relay; needs a certificate the browser trusts | end to end (DTLS) |
| **Who learns a player's IP address** | the relay | the relay | the relay | the relay, **every player in the room who has it on**, and a STUN server (by default Cloudflare's, and the relay's own if it has one) |
| Hosting needs | open a UDP port | any HTTP proxy | a public CA certificate, a UDP port the network lets through (some corporate networks and mobile carriers block outgoing UDP/443), the relay itself terminating QUIC (no proxy in front) | nothing; an operator can forbid it with `-direct=off` |
| Local development | `-udp 127.0.0.1:7777` | `ws://127.0.0.1:8080/vnet` | `-wt 127.0.0.1:4433 -dev-cert`, hash passed as `relay_cert_sha256` | as the transport to the relay |
| Max datagram | `VNET_MAX_DATAGRAM` (1100) | 1100 | 1100 (a browser's `maxDatagramSize` may report less; vnet checks what really fits) | 1100 |
| Connection setup | 1 round trip (+1 for the stateless retry) | TCP + TLS + HTTP upgrade | QUIC + TLS 1.3 + one Retry round trip + HTTP/3 `CONNECT` | through the relay, in the background; an attempt gets 15 s |

### In a browser build

```c
vnet_config cfg = {.backend = VNET_BACKEND_RELAY_AUTO,   /* was VNET_BACKEND_RELAY_WS: nothing else changes */
                   .relay = "wss://relay.example.org/vnet"};   /* WebTransport: https://relay.example.org/vnet, derived */
vnet *v = vnet_create(&cfg, NULL);
/* ... poll until vnet_status() says READY, then: */
vnet_status_info st; vnet_status(v, &st);
printf("connected over %s\n", st.transport);              /* "relay-wt" or "relay-ws" */
```

`relay_wt` names the WebTransport URL when it differs from the one derived from `relay` (another port, or a `ws://` development relay); `relay_cert_sha256` pins a development certificate (leave it NULL in production); `wt_timeout_ms` is how long WebTransport gets before the WebSocket is tried (default 3 s). The fallback happens only before the room is entered: after `READY` the transport never changes (a lost session is `VNET_ECLOSED`, as before). Native builds return `VNET_ENOTSUP` for `RELAY_WT`, and `RELAY_AUTO` there means `RELAY_UDP`: give the relay's UDP address in `relay_udp` (or in `relay`, if it has no `scheme://`), so one `vnet_config` with both `relay` (the URL) and `relay_udp` (`host:port`) serves every build. `vnet_config.wake` is called from the browser event that queued a frame, so a hidden tab can poll from events (see [`doco/integration.md`](doco/integration.md#hidden-browser-tabs)). Operating the WebTransport endpoint (certificates, firewall, Docker) is in [`relay/README.md`](relay/README.md#webtransport-http3-datagrams).

### Direct paths between browsers (WebRTC)

```c
cfg.direct = settings.allow_direct ? VNET_DIRECT_AUTO : VNET_DIRECT_OFF;   /* off is the default */
```

Two browser players of a room who both have it on exchange their datagrams over a WebRTC data channel whenever their networks allow it. That is faster, takes load off the relay, and needs no relay upgrade and no other change to the game. All other pairs stay on the relay in the same room: native members, versions before 0.6.0, players who have it off, and networks that do not let the two reach each other.

A relay on the players' own network can also be their STUN server (`-stun`, `-stun-lan`), which gets players in different subnets of one site a direct path; see [`relay/README.md`](relay/README.md#direct-paths-inside-your-network). The game changes nothing.

**It is off by default because it shows players each other's IP address** (on one site, also their LAN addresses). Offer it as a setting the player understands; see [`doco/integration.md`](doco/integration.md#direct-paths-between-players-webrtc), also for [why two players may not get a direct path](doco/integration.md#when-there-is-no-direct-path).

### A page of the games on a relay

A room's creator can ask to have it shown on the relay's public page, `/rooms` (and `/rooms.json`), with the game's name, the players, a line of text and a link that joins from a browser:

```c
vnet_listing l = {.listed = 1, .game = "Doom", .info = "MAP01 co-op",
                  .join_url = "https://play.example.org/doom/?join={code}"};
vnet_set_listing(v, &l);
```

It is off on both sides until asked for: **a listed room is public** (unless the host [locks it or gives it a password](doco/integration.md#the-hosts-controls)), and the relay shows a page only with `-rooms` (links only to the sites named in `-rooms-link-sites`). See [`doco/integration.md`](doco/integration.md#showing-your-room-on-the-relays-page) and [`relay/README.md`](relay/README.md#room-list).

## Testing under bad network conditions

Any context can be impaired from code (`vnet_config.impair`) or, with no code changes, from the environment:

```sh
VNET_IMPAIR="lat=80,jit=20,loss=5,dup=1,reorder=3,seed=7" ./mygame
```

Keys: `lat`, `jit` (ms), `loss`, `dup`, `reorder` (percent, decimals allowed), `rdelay` (extra ms for reordered packets, default 50), `burst` and `blen` (burst loss: a packet starts a burst of drops with probability `burst` percent, bursts last `blen` packets on average), `seed`. The same seed, settings and sends give exactly the same outcome. **Without `seed=` every process gets seed 0 and therefore the same loss pattern**; give each peer its own (`seed=1`, `seed=2`, ...). Impairment is applied to what a context *sends*; delayed datagrams are released by `vnet_poll()`, so keep polling once per frame. A malformed `VNET_IMPAIR` makes `vnet_create()` fail rather than silently testing nothing; set `vnet_config.ignore_env` to opt out of the variable.

`vnet_set_impair(v, &imp)` changes the impairment of a live context (NULL turns it off): 500 ms of total loss and then recovery, a latency spike, an in-game debug menu. Datagrams already held back for delay are released on schedule.

On the loopback backend time is virtual (`vnet_loopback_network_step(net, ms)`), so latency tests never sleep.

## Building and testing

```sh
cmake -S . -B build && cmake --build build && ctest --test-dir build --output-on-failure
```

`vnet_version()` returns the library's version string for logs. `vnet_wait(v, ms)` sleeps until a datagram may be waiting (UDP and relay-UDP; loopback and the browser say `VNET_ENOTSUP`), for headless peers and servers. `vnet_resolve_host()` is the blocking DNS lookup, for a worker thread or settings load. `vnet_time(v)` gives the context's clock in milliseconds (virtual time on loopback), so timeout and RTT code can run on loopback in tests.

With Go installed, the same `ctest` run also builds the relay, runs its Go tests (`relay_go_tests`) and the integration tests that start it (option `VNET_BUILD_RELAY`, default on when `go` is found). `scripts/test-browser.sh` runs the browser tests, and `scripts/loadtest.sh` the load sanity test (50 rooms x 4 clients x 30 packets/s).

The test suite needs GoogleTest (`apt install libgtest-dev`, or it is fetched with `FetchContent` from git). The IPv6 UDP test needs a `::1` interface; it skips without one unless `VNET_REQUIRE_IPV6=1` is set in the environment (CI sets it), in which case a missing `::1` fails the test. Options: `VNET_BUILD_TESTS`, `VNET_BUILD_SMOKE` (only the plain-C smoke test, for cross builds), `VNET_INSTALL`, `VNET_WARNINGS_AS_ERRORS`.

Linux on ARM (aarch64), cross-compiled. The relay is pure Go and needs no C compiler:

```sh
(cd relay && CGO_ENABLED=0 GOOS=linux GOARCH=arm64 go build -trimpath -o ../build-aarch64/vnet-relay ./cmd/vnet-relay)
cmake -S . -B build-aarch64 -DCMAKE_SYSTEM_NAME=Linux -DCMAKE_SYSTEM_PROCESSOR=aarch64 \
  -DCMAKE_C_COMPILER=aarch64-linux-gnu-gcc -DVNET_BUILD_TESTS=OFF -DVNET_BUILD_RELAY=OFF
cmake --build build-aarch64
```

Windows via MinGW-w64 cross-compile:

```sh
cmake -S . -B build-mingw -DCMAKE_SYSTEM_NAME=Windows \
  -DCMAKE_C_COMPILER=x86_64-w64-mingw32-gcc -DCMAKE_RC_COMPILER=x86_64-w64-mingw32-windres \
  -DVNET_BUILD_TESTS=OFF -DVNET_BUILD_SMOKE=ON
cmake --build build-mingw      # tests/vnet_smoke.exe runs under Wine
```

Licensed under the [MIT licence](LICENSE).
