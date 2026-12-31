# 18 — Direct paths inside a LAN: a STUN server in the relay

**Goal.** Two browsers on one site but in different subnets get a direct path on their LAN addresses, though the page and the relay are reached by a public URL. The game changes nothing.

- **Depends on:** 16 (direct paths), 17 (the way new frame types are added).
- **Version:** 0.8.0. No new API; protocol version 1, two new frame types.
- **Status:** done, reviewed (31 Dec 2026).

## Why

A browser does not tell a page its LAN address. It offers a random `.local` name instead, which is looked up by multicast DNS, and that does not cross a router. The other address it offers is what a STUN server saw. An internet STUN server sees the WAN address, which is of no use inside the site unless the router turns such traffic around. **A STUN server on the LAN sees the LAN address**, and the browser then offers that. (The mDNS draft forbids discarding it as redundant; Chromium does not, Firefox not since 110.)

Tried on 31 Dec 2026 with Chromium 159 and Firefox 162 in network namespaces (two LAN subnets, a server subnet, a NAT and an "internet"), alone and mixed:

| Case | Direct? |
|---|---|
| one subnet, internet STUN | yes |
| two subnets, internet STUN only (0.7.0) | **no** |
| two subnets, internet and LAN STUN | yes, on LAN addresses |
| the same, LAN STUN known to one of the two only | yes, unless that one is firewalled |
| the same, one of the two takes no unasked-for UDP, LAN STUN known to both | yes |
| LAN player with an internet player, both told both servers (the LAN one unreachable from outside) | yes, as fast as without |
| two subnets, STUN by the public address, router forwards it back in and keeps the source | yes |
| the same, router replaces the source by its own address | **no** |
| the same router, the LAN address of the STUN server known as well | yes |

So the client need not know where it is: it is told every address, and ICE tries them all at once. STUN is plain UDP without a certificate, so a bare IP address is fine beside a relay URL that needs a certificate.

## Decisions

Settled with the user, 31 Dec 2026:

1. **The STUN server is part of the relay**, off by default.
2. **The relay tells its clients about it.** Games and pages need no setting.
3. **The operator names the relay's LAN address.** The relay does not guess it.
4. **The LAN address goes to players who seem to come from the operator's own network**, so that internet players do not learn it. Where a proxy or Docker hides who is who, it may go to everybody.
5. **It is used in addition to the game's STUN servers**, Cloudflare's by default.
6. **A player's LAN address becomes visible to the other players of the room**, only for players who have direct paths on. The docs and the suggested wording of the setting must say so.

## Design

### 1. The relay's flags

| Flag | Default | Meaning |
|---|---|---|
| `-stun` | off | UDP listen address of the STUN server, e.g. `:3478` |
| `-stun-lan` | none | the relay's addresses on the operator's network, at most two, comma separated: `192.168.1.10` or `192.168.1.10:3478`, `[fd00::10]:3478`. IP addresses only. Without a port: the port of `-stun`. Needs `-stun` |
| `-stun-lan-for` | `private` | who is told them: `private`, `all`, or a comma-separated list of prefixes, in which `private` may stand too (`private,2001:db8:1::/48`), for a site whose players are seen with public addresses |

- `private` means loopback, link-local, RFC 1918 and `fc00::/7`, after IPv4-mapped IPv6 addresses are unmapped. The address is the one the per-address limits use, so `-trust-forwarded-for` counts.
- A bad value stops the relay at start-up. `-stun` with `-direct=off` is an error too: it would serve nobody.
- The `LISTEN` line gets ` stun=<addr>` at its end (empty when off). Environment names as for every flag.

### 2. The STUN server

`relay/stun.go`, with a socket and a goroutine of its own, apart from the game's traffic.

- Answers a Binding request (RFC 8489: type `0x0001`, magic cookie, a length that matches) with a Binding success that has `XOR-MAPPED-ADDRESS` only, IPv4 or IPv6. Attributes in the request are not evaluated. Everything else is dropped in silence.
- An answer (32 bytes, 44 for IPv6) is a little longer than the shortest request (20), so it is limited: per source address (IPv6: per /64) 20 per second with a burst of 60, and 5000 per second in all, with allowances of its own. A flood must not touch the budgets of the handshake. The number of tracked addresses is bounded.
- No allocation per request in steady state. A panic costs one datagram.
- `/stats`: `stun_requests`, `stun_replies`, `stun_refused` (over a limit), `stun_malformed`.

### 3. The frames

| Type | Name | Layout (UDP) | WebSocket / WebTransport |
|---|---|---|---|
| `0x0B` | `STUN_QUERY` | `0B token[16]` | `0B` (control stream) |
| `0x84` | `STUN_SERVERS` | `84 n entry*n` | the same (control stream) |

`entry` is `kind port[2] addr`: kind **0** "the host name in the URL you reached me by" (no `addr`), **4** an IPv4 address (4 bytes), **6** an IPv6 address (16 bytes). `n` is 0 to 3: kind 0 whenever `-stun` is on, and the LAN addresses if this member is to be told.

- **The client asks; the relay never sends it unasked.** Clients up to 0.7.0 refuse a control frame of more than 64 bytes over WebTransport, and a client without direct paths has no use for it. With `n` at most 3 the answer is 59 bytes at most, within that limit.
- The relay answers every query of a member, with `n = 0` if it has nothing to tell. Queries count against the member's ordinary limits. An older relay ignores the frame; that is no error.
- Kind 0 lets the client build the name itself, so the operator need not repeat it. It helps where the site's DNS gives the LAN address for the public name, or where the router keeps the source.

### 4. The client

- **When:** a relay context in a browser build that is `READY` and has direct paths on asks once; also when `vnet_set_direct()` turns them on later. No answer: again after 2 s, three times in all, then not again in this session. Native builds do not ask. A context with direct paths off never asks.
- **What it does with the answer:** checks it whole (lengths, kinds, `n`, port not 0) and ignores it if anything is wrong. It makes `stun:` URLs of the entries itself, so nothing the relay sends is ever used as text. They are added to the game's `ice_servers` (or the default) for peer connections made from then on, duplicates left out.
- **`ice_server_count = 0`** still means no server *of the game's*; the relay's are added all the same, since the relay knows the player's address anyway.
- **An answer that comes late:** an attempt under way is left alone. If the list adds a server, peers whose attempt has failed are tried again as after a network change.
- Nothing waits for the answer. The query goes out before the first `HELLO` on the same connection, so it is normally there in time; the Outcome says whether it was, in the browser tests, over WebSocket and WebTransport.
- A STUN server is contacted only once both players have said `HELLO`, as before.

### 5. What it cannot do

- A relay that is not on the site's network (a VPS) sees the WAN address, like any other. Such a site needs a STUN server of its own at home; the game names it in `ice_servers`.
- In Docker's bridge network the STUN server may see Docker's address. It needs `--network host`.
- On a machine with several addresses, an answer may leave from another one than was asked, and the browser drops it. Then `-stun` must name the address (`-stun 192.168.1.10:3478`).
- UDP between the subnets must be allowed.
- Chrome plans to ask the user before a page may use WebRTC on the local network.

## Tests

- **Go, `relay/stun_test.go`:** the RFC 5769 response vectors for the encoding of the address (IPv4 and IPv6); requests with attributes; every kind of malformed input; the limits, and that they leave the handshake's alone; a fuzz target. **The frames:** who is told what (`private`, `all`, prefixes, forwarded addresses, mapped addresses), `n = 0`, over UDP, WebSocket and WebTransport; at most 64 bytes; the flags' errors.
- **C, native, with the scripted WebRTC operations of `test_direct`:** what `create()` gets as servers before and after the answer; duplicates; a malformed answer changes nothing; three tries; direct off never asks; turned on later asks; a late answer; the host taken from `ws://`, `wss://` and `https://` URLs with and without port, and IPv6 literals.
- **Browser, on loopback:** the relay's STUN server is really asked (`stun_requests`), over WebSocket and WebTransport, Chromium and Firefox; 0.7.0 client with a new relay and the reverse still get a direct path.
- **Browser, two subnets:** `scripts/test-lan-direct.sh` builds the network of the table above with network namespaces and runs real vnet pages in it: no direct path without `-stun-lan`, one with it, also with the source-replacing router and with one firewalled player. It needs root, `ip` and `nft`; without them it says so and exits with a code of its own, which is not success. CI runs it with `sudo` in the browser job.
- Each test fails without the change. No existing test is loosened.

## Docs

`relay/README.md` (flags, a "Direct paths inside your network" section with an example for a relay at home), `doco/relay-protocol.md`, `doco/integration.md` ("When there is no direct path", the wording of the setting, `ice_server_count = 0`), `include/vnet.h` (comments), top-level `README.md`, `doco/README.md`.

## Acceptance

- The table's last three cases work with a vnet page and a relay with `-stun -stun-lan`, and nothing changes for a relay without them.
- All seven CI jobs green.

## Outcome

*Written by the implementer, 31 Dec 2026, before review.* Everything under Design, Tests and Docs is there. Version 0.8.0.

**What landed**

- Relay: `relay/stun.go` (the STUN server, its limits, the two frames), the flags `-stun`, `-stun-lan`, `-stun-lan-for`, the counters, ` stun=` on the `LISTEN` line.
- Client: the query in `src/relay_client.c`, the answer in `src/direct.c`; the browser transports tell their URL.
- Tests: `relay/stun_test.go`, `relay/cmd/vnet-relay/stun_flags_test.go`, `DirectStun.*` in `tests/test_direct.cpp`, the scenarios `lanstun` and `v070` in `tests/browser/direct_browser.test.js`, `scripts/test-lan-direct.sh` with `tests/browser/lan_direct.test.js`.

**The answer and the first peer connection.** In the browser tests the answer was there before the first peer connection of both players, over WebSocket and over WebTransport: the one connection each made already had the relay's server in its list.

**Deviations and choices the design left open**

- The repeats of the query are not among the deadlines of `vnet_wait()`: only browser builds ask, and they cannot wait in it. Including them also changed what two existing deadline tests see.
- A context asks only if it can make peer connections (a page without `RTCPeerConnection` does not).
- An answer is taken whenever it comes, also long after the third query.
- Who is told the LAN addresses is decided by the address itself, as the per-address limits see it, not by the /64 those count by, so that a longer prefix works.
- `-stun-lan-for ""` means `private`. A prefix in IPv4-mapped form is refused.
- The STUN limits remember a source only when it is answered; with the table full, new sources are not answered.
- A host in the relay's URL that cannot stand in a `stun:` URL (an IPv6 zone, non-ASCII) gets no kind 0 entry.
- The Docker image declares UDP port 3478.
- Changes to existing tests: the transport tables of four test files got the new, empty member; the WebTransport fuzz target allows the new frame; CI's check of the container's `LISTEN` line expects ` stun=`.
- 0.7.0 has no tag yet: `scripts/test-browser.sh` builds commit `fb0afd8` for it (one line to change).

**Results (Linux)**

- 434 ctest cases pass with gcc (warnings as errors), with gcc under ASan and UBSan, and with clang; the IPv6 loopback one is skipped in the container, which has no `::1`.
- `gofmt`, `go vet` and `go test -race` are clean; the four fuzz targets ran 30 s each.
- MinGW and aarch64 cross builds without warnings.
- `scripts/test-browser.sh` passes with Chromium and Firefox. Once, in Firefox, the existing case "a listed room whose client times out" (room list, no direct paths) reported a page error, "the connection was interrupted while the page was loading"; it passed in the four runs after.
- `scripts/test-lan-direct.sh` passes with Chromium, Firefox and both mixed orders. With the 0.7.0 page in it, the cases that need the relay's STUN server fail.
- CI on `3cfc89d`: all seven jobs pass; the two-subnet test ran on GitHub's runner with Chromium, Firefox and mixed. On the commit before this work (`ec3c8dc`, the brief alone) the Go test `TestWTRecoveredPanicLeavesTheHubUsable` had failed once in the ASan job (`panics = 0`): see below.

**After the review**

- One STUN server on a port that browsers block (53, 5060, 10080 and others) spoiled the whole list, and cost those players every direct path: Firefox refuses to make the connection, and Chromium 153 makes one that never finds a path (159 does not mind). The client leaves such a server out, and the relay warns about the port when it starts. Should a browser refuse the list all the same, the connection is made without the relay's servers. The first fix knew of Firefox only; CI, which has Chromium 153 where the development container has 159, found the rest.
- A router can also put its *public* address on what it turns around. Players at home then look like players from the internet and are not told the LAN address. The docs said otherwise. `-stun-lan-for` takes `private` as part of a list, for `private,203.0.113.1/32`; the case is in the two-subnet test.
- `-stun-lan-for` without `-stun-lan` is an error.
- `TestWTRecoveredPanicLeavesTheHubUsable` looked at the counter a moment too early (a fault of the test, older than this brief); it waits for it now.
- The browser tests start browsers without the machine's proxy settings: behind a proxy, Chromium asked it for the relay on the machine's own address.

Run again after that, on Linux: 436 ctest cases (gcc with warnings as errors, and under ASan and UBSan), `go test -race`, the whole `scripts/test-browser.sh`, and `scripts/test-lan-direct.sh` with Chromium 153 and 159, Firefox 162 and mixed.

**Not verified:** a real router and two real subnets (the test's are network namespaces, IPv4 only), a relay in Docker with `--network host`, a machine with several addresses, IPv6 addresses in `-stun-lan` on a real network, Safari, Chrome's planned permission prompt.
