# 19 — Who is in the room: join and leave notices

**Goal.** A game learns from the relay who is in its room, and is told within about a second when somebody comes, leaves or is lost, instead of working it out from silence.

- **Depends on:** 10 (the relay), 17 and 18 (the way new frame types are added).
- **Version:** 0.9.0. New API (additive); protocol version 1, two new frame types.
- **Status:** approved by the user on 1 Jan 2027; done. Reviewed twice, 1 Jan 2027.

## Why

The relay knows its members exactly. A WebSocket or QUIC connection that closes (a closed tab, a crashed page) frees the member's address at once. It tells nobody. The others see silence, and each game has a timeout of its own for it: 15 s in Doom Legacy, during which everybody waits for a player who is gone, or for a host who is gone.

Two more gaps follow from that:

- A freed address goes to the next joiner. A game that knows players by address sees a stranger continue as the old player, unless it guesses.
- A lobby cannot say how many are in the room before each of them has said something.

## Decisions

Settled with the user, 1 Jan 2027:

1. **The relay tells members who ask.** Nothing is sent to a client that does not ask, so old clients and games notice nothing.
2. **A notice says that somebody is gone from the room, and how it came about.** What that means for the match is the game's business.
3. **It makes nothing faster that the relay itself only learns from silence.** A pulled cable or lost Wi-Fi still takes the relay's 15 s.
4. **No rejoin.** A member that comes back is a new member, as before. That is a brief of its own, which can build on this.

## Design

### 1. The list, not the change, is what is sent

The relay sends the whole list of the room, with a revision. A lost frame is made good by any later one, and there is no history to replay. The client compares the list with what it has told the game, and makes the notices from the difference.

**The id.** Each member gets a number when it enters: 16 bits, counted up per room from 1, never 0 (it skips 0 when it wraps). Address and id together name one stay in the room. The same address with another id is another player.

### 2. The frames

| Type | Name | Layout (UDP) | WebSocket / WebTransport |
|---|---|---|---|
| `0x0C` | `MEMBERS_QUERY` | `0C token[16] rev[2]` | `0C rev[2]` (control stream) |
| `0x85` | `MEMBERS` | `85 rev[2] n[2] entry*n` | the same (control stream) |

`entry` is `octet how id[2]`. `how` is **0** here now; else gone, and how: **1** it left (`LEAVE`), **2** its connection closed, **3** it timed out.

(`relay-protocol.md` has `0x0C` and `0x85` upward earmarked for `*_EXT` handshakes that do not exist. Those move up by one; correct the text.)

- `n` covers every member that is here, the asker too, and after them the **latest eight** departures of the room, newest first. With 253 members that is 261 entries (so `n` has two bytes) and 1049 bytes, below a full `DATA`.
- `rev` in the query is the newest revision the client has, 0 for none. It asks, and it acknowledges.
- **From the first query on** the member is subscribed for the rest of its session. The relay answers a query whose `rev` is not the current one with the list. One that is current is only an acknowledgement and gets no answer.
- **When somebody comes or goes** the room's revision goes up (never 0) and every subscribed member is sent the list: at once if the room's last such round was a second or more ago, else with the next sweep. So a storm of joins costs about one round a second.
- **Repeats:** the sweep, once a second, sends the list again to a subscribed member that has not acknowledged the current revision, at most five times per revision. After that only a query brings it.
- A query counts against the member's ordinary limits. Over UDP it needs the token from the member's own proven address, as `DATA` does, and the list goes only there.
- `/stats`: `members_sent` (lists sent).
- An older relay ignores the query. That is no error.

No sending to sockets while the hub's lock is held that is not already done so today; collect and send after, as `Sweep` does.

### 3. The API

```c
/* vnet_config, at the end */
int members;                  /* 1: ask the relay who is in the room */

#define VNET_MEMBER_JOINED 1
#define VNET_MEMBER_LEFT   2

/* why, with VNET_MEMBER_LEFT */
#define VNET_LEFT_UNKNOWN   0 /* too many came and went to tell */
#define VNET_LEFT_BYE       1 /* it left the room */
#define VNET_LEFT_CLOSED    2 /* its connection closed: a closed or crashed page */
#define VNET_LEFT_TIMED_OUT 3 /* the relay heard nothing for 15 s */

typedef struct vnet_member {
    vnet_addr addr;           /* 10.0.0.N, port 0 */
    uint32_t id;              /* with addr: this stay in the room */
} vnet_member;

typedef struct vnet_member_event {
    int type;                 /* VNET_MEMBER_* */
    vnet_member member;
    int why;                  /* LEFT: VNET_LEFT_* */
    int before;               /* JOINED: 1 = was in the room when this context first learnt who is */
} vnet_member_event;

int vnet_members(vnet *v, vnet_member *out, int cap);
int vnet_next_member_event(vnet *v, vnet_member_event *out);
```

- `vnet_members()` returns how many are in the room, this context included, and writes up to `cap` of them in order of address. `VNET_EAGAIN`: not known yet. `VNET_ENOTSUP`: not a relay backend, `members` is off, or the relay does not answer (too old).
- `vnet_next_member_event()` returns 1 and the next notice, or 0. This context itself is never in one. A game drains it each frame after `vnet_poll()`.
- **Notices are made from the difference** between the newest list and what the game has been told, so nothing queues up and nothing overflows. At one address with a new id: first LEFT for the old, then JOINED for the new. Somebody who came and went between two polls is not reported.
- After `FAILED` both behave as for "not known": `VNET_EAGAIN` and 0. (`vnet_status()` has the reason.)
- No allocation after `vnet_create()`.

### 4. The client

- It asks when `READY`, if `members` is on, then again after 1 s, five times in all; after that every 30 s, with `vnet_members()` returning `VNET_ENOTSUP` until there is an answer (the pattern of the room list).
- It acknowledges each list with a new revision at once, and a repeat of the current one too (its acknowledgement was lost). An older revision (16-bit serial number) is ignored.
- A list is checked whole: length, `n`, octets 1 to 253, none twice among those here, `how` at most 3 (no longer, see the end), ids not 0, and this context's own address here. Anything wrong: the frame is ignored.
- Over WebTransport the client takes control frames up to the length of the longest list. The other limits stay.
- All relay transports, native too. The deadlines are part of `vnet_wait()`, and a list that arrives ends a wait as any frame does.

### 5. What a game has to know (docs)

- **With direct paths, "lost" is the relay's view.** Two browsers may still hear each other for a while after the relay has lost one of them. That one's own context becomes `FAILED`, so it is out all the same.
- A datagram of a player can still arrive shortly after its LEFT, and one from a new player before its JOINED. Notices and datagrams come by different ways.
- The host is `10.0.0.1`. Its LEFT means the match has no host any more.
- Nobody learns anything about a member but the address in the room, the id and how it left. No IP addresses.

## Tests

- **Go:** the frames over UDP, WebSocket and WebTransport; each way of leaving has its `how`; the id of a reused address; eight departures kept, newest first; no list to a member that did not ask; one round per second under a storm of joins; repeats until acknowledged, five at most; revision and id skip 0 when they wrap; 253 members fit; a query from a stranger's address or without a session gets nothing; the race detector with joins, leaves and queries at once. The fuzz targets know the new type.
- **C, native:** notices from lists: join, leave with each reason, reused address, missed lists, came and went unseen, more than eight gone (`UNKNOWN`), `before`; every malformed list changes nothing, also in memory of just its size; asking, giving up, a late answer; off never asks; a new context starts afresh; other backends; against the real relay over UDP with a member killed.
- **Browser:** Chromium and Firefox, WebSocket and WebTransport: a closed tab is reported to the others as `CLOSED` **within 2 s**; a page that is reloaded and gets the old address is LEFT then JOINED with another id; 0.8.0 pages on a new relay and new pages on a 0.8.0 relay work as before, and the latter report `VNET_ENOTSUP`.
- `examples/relay_peer` has `--members`, which prints the notices.
- Each test fails without the change. No existing test is loosened.

## Docs

`include/vnet.h`, `doco/integration.md` (a section with the loop and the points above), `doco/relay-protocol.md`, `relay/README.md` (the counter), `README.md` (feature table, releases), `doco/README.md`.

## Out of scope

Rejoin, host migration, kicking, names of players, telling games that do not ask.

## Acceptance

- A closed tab is known to the other players within 2 s in the browser tests, over both transports and in both browsers.
- Nothing changes on the wire for a client that does not ask.
- All seven CI jobs green.

## Outcome

*Written by the implementer, 1 Jan 2027, before review.* Everything under Design, Tests and Docs is there. Version 0.9.0.

**What landed**

- Relay: `relay/members.go` (the ids, the departures, the rounds and repeats, the query), the two frame types, how each member went in `hub.go`, `ws.go` and `wt.go`, `members_sent`.
- Client: `src/members.c`, the query and the answer in `src/relay_client.c`, the API in `include/vnet.h`. A slot of its own for the list in the WebSocket's inbox, and over WebTransport a waiting list that is replaced by the newer one.
- Tests: `relay/members_test.go`, `tests/test_members.cpp`, one case each in `tests/test_inbox.cpp` and `tests/test_relay_integration.cpp`, `tests/browser/members_browser.test.js`; `relay_peer --members` and `--leave-after`.

**How long until the others are told** (browser tests and experiments, everything on one machine)

| | Chromium, WebSocket | Chromium, WebTransport | Firefox, WebSocket | Firefox, WebTransport |
|---|---|---|---|---|
| closed tab, room quiet for over a second | 13 to 31 ms | 13 to 29 ms | 45 to 56 ms | 42 to 68 ms |
| closed tab, right after another change | about 1 s | about 1 s | about 1 s | about 1 s |
| reloaded page: the old one leaves | 24 ms | 20 ms | 71 ms | **6 to 9 s** |
| the whole browser closed | 25 ms | **18 to 20 s** | 0.4 s | **18 to 20 s** |

These are without a `pagehide` handler; see "After the review" for what one changes.

The second row is the one round a second. The last was tried by closing the browser from the test harness: over WebTransport neither browser said anything, so the relay had only silence to go by, and reported it as timed out.

**Deviations and choices the design left open**

- **A reloaded page does not always get its old address.** Firefox closes a reloaded page's WebTransport session seconds later, so the new page is in the room first, at another address: the others get JOINED, then later LEFT. The browser test expects that there, and the docs say so. In the other three combinations it is LEFT, then JOINED with another id at the old address.
- All departures are reported before any arrival, not only those at the same address, so that a game never counts more players than there are.
- With a list in hand the client still asks every 30 s. The relay repeats a change only five times, and without this a change whose every copy was lost would stay unknown until the next one.
- A WebTransport connection that QUIC gave up as idle counts as timed out, not closed. So does any connection the relay cuts off because the client stopped taking what was sent to it (after the review).
- A query with a member's token from another address is treated like `DATA`: the stranger gets a path challenge, and the list goes to the member's address.
- The sweep does not repeat a list sent less than 500 ms before.
- `vnet_next_member_event()` returns 0, never an error, also on a backend without a relay.
- **Over WebTransport, `vnet_destroy()` now closes the session about 100 ms after the `LEAVE` has been written** (at most 500 ms), instead of at once. Firefox lost the `LEAVE` otherwise, in about half of the tries (then 20 of 20 arrived, in Chromium too), and the others would have been told `CLOSED`. It stays best effort: a page that goes away at once takes the timer with it.
- The type numbers kept free for `*_EXT` handshakes are now `0x0D` and `0x86` upward.
- 0.8.0 has no tag yet: `scripts/test-browser.sh` builds commit `df48f22` for it (one line to change).
- Changes to existing tests: the three fuzz targets got a seed for the new frame, and the WebTransport one allows it. After the review, the browser harness and one case of `rooms_browser.test.js` wait for a child's `close` instead of its `exit`.

**Results (Linux)**

- 454 ctest cases pass with gcc (warnings as errors), with gcc under ASan and UBSan, and with clang; the IPv6 loopback one is skipped in the container, which has no `::1`.
- `gofmt`, `go vet` and `go test -race` are clean; the four fuzz targets ran 30 s each.
- MinGW and aarch64 cross builds without warnings. (No Wine here, so nothing was run under it.)
- `scripts/test-browser.sh` passes with Chromium 159 and Firefox, and `scripts/test-lan-direct.sh` with both and mixed. `members_browser.test.js` also passes with Chromium 153. One run of `test-browser.sh` failed in an existing case of `rooms_browser.test.js` ("UDP: and the room works", the relay of 0.5.0): no result from the native guest, while the host had all 150 datagrams. The harness took the guest's exit, which can be seen before its last line of output has been read (fixed after the review).
- Mutations, each caught by the tests named for it: in the relay, a round however recent the last, no limit on repeats, a revision or id of 0, every query answered, lists to members that did not ask, departures not shifted, a closed WebSocket reported as a `LEAVE`, an idle QUIC connection as closed, no gap before a repeat; in the client, an older list taken, own address not required, an address twice or an unknown `how` accepted, `why` matched by address alone, never "not supported", no acknowledgement of a repeat, `before` lost, asking with `members` off, no deadline in `vnet_wait()`, lists in the WebSocket's control queue.

**Not verified:** anything across a real network (the timings above are on one machine); a pulled cable or lost Wi-Fi with a browser (the timeout is tested with a killed native program and, in Go, a dead QUIC connection); a browser or phone closed or suspended by its user, as opposed to by the test harness; Safari.

## After the review

An independent review of `853daf0`, 1 Jan 2027: nothing that blocked, and these.

- **A player whose network died while the room went on sending was reported as `CLOSED`** over WebSocket: the relay's own write passed its deadline and the relay closed the connection. It is `TIMED_OUT` now, and so is every case where the relay gives a client up for not taking what is sent: a WebSocket or WebTransport control-stream write past its deadline, an overflowing WebTransport control queue, and a connection that TCP or QUIC gave up on. A connection closed for a protocol error stays `CLOSED`. The table is under "Members" in [`relay-protocol.md`](relay-protocol.md#members).
- **The docs promised too much** about how soon the others know. Closing or killing a whole browser sends nothing over WebTransport (`TIMED_OUT` after 18 to 20 s), and a silent WebTransport member takes 15 to 20 s. `vnet.h`, [`integration.md`](integration.md#who-is-in-the-room) and the protocol say so.
- **Games are asked to call `vnet_destroy()` on `pagehide`**, with a browser test (`relay_peer_bye()`, the page's `?bye=1`). The reviewer measured, on one machine: a Firefox reload over WebTransport 7.7 s `CLOSED` to 0.3 s `BYE` (4 of 4); Firefox closed as a whole 18.5 s to 0.26 s (1 run); Chromium reload `BYE` at once (4 of 4); Chromium closed as a whole: no help (1 run). The new test found that **over a WebSocket the handler is too late in Firefox when a page is reloaded or left for another**: the socket is closed before `pagehide` runs, and the others hear `CLOSED`, at once. (When the tab is closed it is in time: `BYE`, 9 of 9.) `beforeunload` would be early enough, but a page may still stay after it, so it is not recommended.
- **Nothing tested the long WebTransport control frame or the replaced list** in the browser. Two cases now do: a room of 21, and 400 lists arriving in one piece. With the limit back at 64 the first fails, and without the replacement the second, in Chromium and Firefox. The second feeds the copies in by wrapping the page's control stream; waiting for the relay to send that many would take minutes.
- **A client more than 32768 revisions behind ignored every list for good.** An older-looking list is now taken if one also came before the client's last timed query (30 s apart; acknowledgements do not count), and no newer or current one in between. A list merely overtaken on the way stays ignored. It takes up to a minute to recover.
- **Harness:** `startPeer` could resolve before the child's last line was read. It waits for `close`. `wake_browser.test.js` waits for both the line and the exit, so it is as it was.
- Two tests added for things that had none: `before` is cleared when a player leaves, and a list counts as a sign of life from the relay. The docs also say that `VNET_BACKEND_RELAY_AUTO` falling back from WebTransport to WebSocket shows as `JOINED`, `LEFT`, `JOINED`.

Run after that, on Linux: 458 ctest cases (gcc with warnings as errors, and under ASan and UBSan; the IPv6 loopback one skipped), `gofmt`, `go vet`, `go test -race`, the four fuzz targets 20 s each, `members_browser.test.js` with Chromium 159 and 153 and Firefox, and the whole `scripts/test-browser.sh`. The first run of the last failed in Firefox in "its pages are sent no list": the new cases had left members behind, which were still being sent lists. They now wait until the relay has nobody left, and the second run passed. The two-subnet test and the MinGW and macOS builds were left to CI.

The second review, of `998ac63`, found two inaccurate sentences in the docs, corrected since. It ran the client against a model of the relay over a random network (no list was rolled back with delays up to 28 s and 30% loss; a client too far behind always recovered), cut the network under a WebSocket client again (`TIMED_OUT` each time) and closed 120 connections under load (`CLOSED` each time).

CI then failed in three Go tests on a commit that changed only documents. None of it was the relay misbehaving towards a player:

- `TestMembersWebTransportControlStreamThatStopsTimedOut` (new here) did not wait for the round that follows a join, which comes after the `ROOM` reply.
- `TestWebTransportSessionsArePerAddressCapped…` is older and fails about once in 2000 runs under load, with 0.8.0 as well. It gave a slot back right after a client had been refused. That client's first flight is two packets, each refused by itself, and the second could take the slot until its handshake timed out. It also used the slot when the statistics showed it free, a moment before it was. Its neighbour `TestWebTransportConnectionsWithoutASession…` had both gaps too. Both tests now wait for the end of the refusal and for the slot itself: 9238 runs under load without a failure, and with the gaps made wider on purpose the old versions always fail and the new ones pass.
- The neighbour's failure on the macOS runner was another one: a fourth connection got no answer at all for 5 s. That was seen once and did not happen on Linux. Likely, but not proven: the test's client had a socket for every address, and macOS can give such a socket a port that another one has on 127.0.0.1, which then gets the relay's answers. (Linux does not.)

**Fixed after that, 2 Jan 2027,** also in 0.9.0: the relay remembers a refused client's address and port for 3 s, so that the rest of its first flight no longer takes a slot that has become free (it could hold one for the 10 s of the handshake timeout; the tests no longer wait for the end of a refusal). The Go tests' QUIC clients use a socket of 127.0.0.1. And the client takes a list with a `how` it does not know, as gone for an unknown reason: it used to ignore the whole list, which would have kept a later relay from ever having another one.

**Still open:** the reason Firefox over a WebSocket gives for a reload; nothing helps closing all of Chromium; no check over a real network, with a pulled cable in a browser, or in Safari; how a page restored from the back/forward cache behaves was not tried.
