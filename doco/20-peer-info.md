# 20 — Connection details: each player's ping, path, and why it is not direct

**Goal.** A game can show, for each player, the round-trip time and whether datagrams go straight or through the relay, and when they do not go straight, the likely reason in words a player or the relay's operator can act on.

- **Depends on:** 16 (direct paths), 18 (the STUN server in the relay), 19 (built on its branch).
- **Version:** 0.9.0, together with 19. New API (additive); protocol version 1; no new relay frames, two new peer control messages.
- **Status:** done (see [Outcome](#outcome) and [After the review](#after-the-review)).

## Why

`vnet_peer_path()` says relay or direct, and no more. When two players stay on the relay nobody can tell why: direct paths off on one side, an old page, two subnets without a STUN server on the site, a firewall. Each needs something else done. The browser knows little more than "failed", but vnet carries both sides' candidates, and those tell most of it.

The only round-trip time vnet has is a client's own leg to the relay. Each game that wants a player's ping has to build one.

## Decisions

Settled with the user, 1 Jan 2027:

1. **Part of 0.9.0**, which goes to `main` only when its list of features is settled.
2. **The reason is a best guess and is called one.** A failed attempt cannot be explained with certainty.
3. **No IP addresses.** The game gets kinds of reasons, never an address of its own or another player.
4. **Measuring is off unless the game asks.** The reasons are always there, since they cost nothing.

## Design

### 1. The API

```c
/* vnet_config, at the end */
int peer_rtt;                 /* 1: measure the round trip to each player */

typedef struct vnet_peer_info {
    int path;                 /* VNET_PATH_*, as vnet_peer_path() */
    int rtt_ms;               /* round trip to the player's game on that path; -1: not known */
    int why;                  /* VNET_WHY_*: why the path is not direct; NONE when it is,
                                 or when nothing has been tried yet */
    int attempts;             /* failed in a row */
} vnet_peer_info;

int vnet_get_peer_info(vnet *v, const vnet_addr *peer, vnet_peer_info *out);
const char *vnet_why_string(int why);   /* a short English sentence; never NULL */
```

| `VNET_WHY_` | Meaning | How vnet knows |
|---|---|---|
| `NONE` | direct, or not tried yet | |
| `OFF_HERE` | direct paths are off in this context | configuration |
| `NO_WEBRTC_HERE` | this build or page cannot make one | no peer connections |
| `OFF_THERE` | the other player has them off | `NOPE` with that reason |
| `NO_WEBRTC_THERE` | the other player's build or page cannot | `NOPE` with that reason |
| `REFUSED` | the other side said no, without a reason (vnet 0.6 to 0.8) | bare `NOPE` |
| `NO_ANSWER` | no answer: an older vnet, or a relay with `-direct=off` | every `HELLO` unanswered |
| `NO_STUN_HERE` | no STUN server answered this browser: UDP to the internet may be blocked | servers in the list, no `srflx` candidate of ours |
| `NO_STUN_THERE` | the other browser offers no address that works outside its own subnet | no `srflx` and no plain host candidate from there |
| `SAME_SITE` | both are behind one public address but found no way to each other: probably different subnets, and the relay has no STUN server on that network | the same public address in both sides' `srflx`, and not a private `srflx` address on both |
| `BLOCKED` | both offered usable addresses and nothing got through: a firewall, or routers that do not allow it | everything else |
| `LOST` | it was direct and broke; it is tried again | |
| `FAILED` | something else went wrong (no resources, an unusable description) | |

- `why` is that of the **latest** attempt that ended. It stays during the next attempt and goes when a path is up.
- Order of the tests after a failed connection: `NO_STUN_HERE`, `NO_STUN_THERE`, `SAME_SITE`, `BLOCKED`. They apply when the connection failed or timed out after both descriptions were exchanged. Any other end of an attempt is `FAILED`.
- An attempt refused only because it came too early, or for want of resources there, is no reason to show: the old `why` stays.
- `VNET_EINVAL` and `VNET_ENOTSUP` as for `vnet_peer_path()`.

### 2. Reading candidates

In plain C, from the candidate lines that pass through `direct.c` anyway (and any in the descriptions). Of each line: the type (`host`, `srflx`, `prflx`), and the class of its address: a `.local` name, private (RFC 1918, link-local, `fc00::/7`), or public. Per attempt and side a few bits are kept, and for the comparison the first public `srflx` address. A line that cannot be read counts as nothing. The lines come from a peer: no length, number or character in them is trusted. They go to the browser unchanged, as before.

Nothing of this is logged with addresses.

### 3. Why it said no

A `NOPE` gets one byte of body: **1** off here, **2** no peer connections here, **0** or none: no reason given. Clients up to 0.8.0 do not look at the body (to be verified in the code of each release, and tested). The byte tells nothing that the answer did not.

### 4. The round trip

With `peer_rtt` on, once every 2 s for each player the game exchanges datagrams with (traffic within the last 5 s, as for direct paths), by the way the game's datagrams take at that moment:

- **Through the relay:** peer control messages `ECHO` (type 8) and `ECHO_REPLY` (type 9), `session` 0, `seq` the number of the echo. Members up to 0.8.0 ignore unknown types. With `-direct=off` the relay drops them, and `rtt_ms` stays -1.
- **On the channel:** the ping message, with bit 1 (echo) or bit 2 (reply) set in its first byte and the number in the next two. Older members ignore both, and take it for a ping, which it is too.

Rules:

- **Everybody answers**, whether its own `peer_rtt` or direct paths are on or not, by the way the echo came. At most one answer per peer in 250 ms, and 20 a second in all with a burst of 32, apart from the other budgets. At most 10 echoes a second are sent; with more players the turns are longer.
- Only the newest echo of a player counts, only on the path it went, once, and within 2 s.
- **A sample is dropped if this program did not poll for more than 250 ms while it was out**: that would measure a hidden tab. One that the other side's slow polling stretched cannot be told apart and is part of the truth: the game there answers that slowly.
- `rtt_ms` is the first sample, then moved a quarter of the way to each new one. It starts afresh when the path changes or the player's entry is given up, and is -1 after 10 s without an answer.
- Echoes are sent only while there is game traffic, so they do not keep an idle room open. They are not counted as datagrams, like the other control messages.
- With brief 19's notices on, a member that is gone loses its RTT and `why` at once.

### 5. What a game has to know (docs)

- RTT is measured from poll to poll, so a frame of each side's loop is in it.
- The reasons are for showing. A game should not decide anything by them.
- `vnet_why_string()` is English; translate by the number.

## Tests

- **C, native, with the scripted connections:** each `why` from the candidates and answers that lead to it, in both roles; it stays and goes as described; hostile candidate lines (every truncation of good ones, in memory of just their size; very long; odd characters); no address in the log or the info.
- **Echo:** both ways; over the relay, over the channel, across a change of path; old, repeated and forged replies; our own stall; the limits; off: none is sent, but answered; no echo without traffic; rtt forgotten.
- **Real relay, native over UDP:** two contexts with impairment of a known delay show it; `-direct=off` gives -1.
- **Browser:** with 0.8.0 (and 0.6.0) pages both ways round: as before, `REFUSED` or `NO_ANSWER`, and an RTT of -1; two new pages: an RTT over the relay and on a direct path, Chromium and Firefox.
- **`scripts/test-lan-direct.sh`:** its cases without a path check `why`: two subnets without a STUN server on the site `SAME_SITE`; both with usable addresses and a firewall that lets nothing through between them `BLOCKED`; UDP blocked altogether for one player `NO_STUN_HERE` there and `NO_STUN_THERE` at the other.
- `examples/direct_probe` and `relay_peer` print it.
- Each test fails without the change. No existing test is loosened.

## Docs

`include/vnet.h`, `doco/integration.md` ("When there is no direct path": a table from reason to remedy), `doco/relay-protocol.md`, `relay/README.md` (the check for LAN players now has an easier way), `README.md`, `doco/README.md`.

## Out of scope

Packet loss figures, bandwidth, TURN, changing when or how often direct paths are tried.

## Acceptance

- The three cases of the two-subnet test give the right reason in Chromium (153 and newer) and Firefox.
- Nothing is sent that was not before unless the game asks for it, except answers to echoes and the reason in a `NOPE`.
- All seven CI jobs green.

## Outcome

*Written by the implementer, 1 Jan 2027, before review.* Everything under Design, Tests and Docs is there, with the deviations below. Version 0.9.0.

**What landed**

- API in `include/vnet.h` and `src/vnet.c`; the reason read from candidates in `src/whynot.c`; the `NOPE` byte, the reasons and the echoes in `src/direct.c`; a member that is gone is forgotten in `src/relay_client.c`. No relay code changed.
- `direct_probe --rtt` and `relay_peer --peer-info` print it.
- Tests: `tests/test_whynot.cpp`, the `PeerInfo` cases in `tests/test_direct.cpp`, two in `tests/test_relay_integration.cpp`, `tests/browser/peer_info_browser.test.js`, and the reasons and round trips in `tests/browser/lan_direct.test.js` with two new cases (`blocked`, `noudp`).

**Released clients.** v0.6.0, v0.7.0 (`fb0afd8`) and 0.8.0 (`df48f22`) do not read a `NOPE`'s body, ignore unknown control types and look at bit 0 of a ping only (read in their code). v0.6.0 and 0.8.0 pages were run against new ones, each side first, in Chromium: they go on as before, with nothing counted as unroutable. The new side shows: both on, `direct`, `NONE`, rtt -1; off there, `REFUSED`, -1; off here, `OFF_HERE`, -1; relay with `-direct=off`, `NO_ANSWER`, -1. The same runs passed in Firefox and in both mixed pairs.

**What the browsers really offer** (the two-subnet test's network)

- Host candidates are `.local` names in Chromium and Firefox; Firefox adds TCP ones, which say nothing.
- Chromium gives one `srflx` for each distinct address its STUN servers saw, and gave it in every case here, the public player's included, whose `srflx` is its own address.
- With UDP blocked Chromium did not say "no more candidates" and the attempt ran into its 15 s; Firefox failed after 5 to 11 s.

| Case | A / B, the same in Chromium 159 and 153, Firefox 162 and both mixed pairs |
|---|---|
| `without`, `replaces`, `replacespublic` (no STUN server on the site in use) | `SAME_SITE` / `SAME_SITE` |
| `blocked` (each sees its own site address, nothing passes between the subnets) | `BLOCKED` / `BLOCKED` |
| `noudp` (no UDP at all for one player) | `NO_STUN_HERE` there / `NO_STUN_THERE` at the other |

**Round trips** (everything on one machine): with 120 ms of added network through the relay, 132 to 151 ms in the browsers and 122 to 123 ms natively; on a direct path with no added delay, 16 to 35 ms, which is the two pages' frames.

**Deviations**

- **A `NOPE` has a third reason, 3 "not now"**, from a member that is on and able: the receiver then keeps what it knew, as §1 asks. Without it such a refusal could not be told from that of an old client.
- **An address is missed only once the STUN server has had its time:** `NO_STUN_HERE` and `NO_STUN_THERE` need that side to have said "no more", or its description to be 4 s old. A connection that fails sooner is `FAILED`. Without this a slow answer would be reported as a blocked network.
- **A channel that opened** and an attempt that then ran out is `FAILED`: the network let the two through.
- **`NO_STUN_HERE`** also needs servers to have been configured and no plain address of our own (a host candidate that is not hidden works without one).
- **`SAME_SITE`** compares all public `srflx` addresses, not the first. It gives way to `BLOCKED` only if **each** side has a private address the other has not: a router that puts its own address gives both the same private `srflx`, which leads nowhere. A plain private host address counts like a private `srflx`, and since the review a public `srflx` address the other has not counts too.
- Of the candidates only UDP ones count; loopback, link-local, unspecified and multicast addresses count as none (§2 had link-local as private). 100.64.0.0/10 counts as public.
- **`LOST` also while a direct path is silent** and datagrams take the relay (the path reads `PROBING`).
- **A member the list does not have** (with notices on) is reported with nothing.
- **`VNET_IMPAIR` does not delay echoes**, as it acts on the game's datagrams only, so the brief's native test could not be done that way: a forwarder in the test holds every datagram of one player for 60 ms instead. The browser test does the same to one page's WebSocket.
- `src/whynot.c` and `.h` are new.

**Limits of the guess**

- With UDP blocked and a plain private host address to offer (a page with camera permission, Electron), a player is `BLOCKED`, not `NO_STUN_HERE`: a plain host candidate counts as a usable address.
- A peer that stalls for longer than 4 s in the middle of an attempt, after its description and before its STUN answer reached us, and does not come back before the attempt ends, is reported as `NO_STUN_THERE`.
- When a side of up to 0.8.0 turns direct paths off while a path is up, the other says `LOST` until its next attempt is refused (`REFUSED`).

**Results (Linux)**

- Before the review, 490 ctest cases passed with gcc (warnings as errors), with gcc under ASan and UBSan, and with clang; the IPv6 loopback one is skipped in the container, which has no `::1`.
- `gofmt`, `go vet` and `go test -race` are clean.
- MinGW and aarch64 cross builds without warnings (nothing run under Wine here).
- The whole `scripts/test-browser.sh` passes with Chromium 159 and Firefox 162, and `scripts/test-lan-direct.sh` with Chromium 159, Chromium 153, Firefox and both mixed pairs.
- Mutations, each caught by a test: no wait before a missing address is blamed, no server list asked about, the private addresses not compared or one side's enough, an opened channel judged by candidates, no `NOPE` byte, "not now" overwriting, the reason kept when direct paths are turned on again; any echo number or way taken, an echo answered twice, late or after our own stall, no clearing after a stall, no smoothing, never stale, kept across a change of path, no limit per peer or in all on answers, none on echoes sent, echoes without `peer_rtt`, no deadline in `vnet_wait()`, a gone member not forgotten. Three lines that no test could reach were removed as dead.

(Results of the final code are under "After the review".)

**Not verified:** anything across a real network; real firewalls, routers and mobile carriers (the network namespaces stand in); a STUN server's `srflx` left out by a browser because it equals a host candidate (not seen here); Safari and phones; a hidden tab's round trip by hand.

## After the review

An independent review of `e7215e4`, 1 Jan 2027: nothing that blocked, five things to fix and some smaller ones. Each was found to hold.

- **Turning direct paths off and on erased a refusal that still stands:** the reason was gone and nothing would ask again. It is kept while the peer stays refused.
- **A side that could not make a connection left the other with no reason.** Both said "not now". A page that has never made one now says "no peer connections here" (`NO_WEBRTC_THERE` there, `NO_WEBRTC_HERE` here); one that has, or a description it cannot take, says so with a new byte, 4, shown as `FAILED`. A `HELLO` with the capability now clears `OFF_THERE`, `NO_WEBRTC_THERE`, `REFUSED` and `NO_ANSWER`. *Limit:* a page whose very first connection fails for want of resources is taken for one without WebRTC until its next `HELLO`.
- **One member could stop all round-trip measuring** by changing its path again and again. Turns go to whoever was asked longest ago, and a change of path brings the next echo forward to 1 s after the last at the earliest.
- **`SAME_SITE` where a STUN server on the site cannot help:** dual stack in two subnets, and distinct 100.64/10 addresses, are `BLOCKED` now. The sentence and the docs say "may help", and the docs name the cases where it does not. The two-subnet test has a new case, `guests`: one subnet whose two players are kept apart, behind a router that puts its own address: `SAME_SITE` without `-stun-lan`, `BLOCKED` with it. (With a router that keeps the source it is `BLOCKED` both times, rightly: each then sees its own address.)
- **`LOST` when the other side turned direct paths off.** The `DOWN` carries 1, and the receiver says `OFF_THERE`, also when its browser saw the connection close first. Releases 0.6.0 to 0.8.0 do not read the body (their code), and their pages go back to the relay as before (run with 0.6.0 and 0.8.0).
- **Smaller:** `attempts` is 0 while there is a direct path and is cleared with the member; with notices on, what belongs to the former member's path is not shown for the address's next owner (but see the second round below); IPv4 on one side only and IPv6 on the other is `FAILED`; the docs cover native builds with `direct` off and the plain host address with UDP blocked; a test covers a relay that sends no member list.
- **Not changed:** a peer that stalls for 4 s and more can still be reported as `NO_STUN_THERE`; a stricter rule would cost the right answer with Chromium, which never says it has no more candidates when UDP is blocked. If the path with a former member breaks after its address has a new owner, that owner is asked only after the backoff, unless it asks itself first, as it does once the game sends to us. (With a side of up to 0.8.0, turned off mid-path, the other still says `LOST` until its next attempt is refused.)

Run after that, on Linux: 501 ctest cases (gcc with warnings as errors, under ASan and UBSan, and clang; the IPv6 loopback one skipped), MinGW and aarch64 cross builds without warnings, the whole `scripts/test-browser.sh` with Chromium 159 and Firefox, `peer_info_browser.test.js` also with Chromium 153, and `scripts/test-lan-direct.sh` with Chromium 159, 153, Firefox and both mixed pairs. No Go file changed in the fixes. The new scripted cases were each seen to fail with their change taken out again.

CI's first run of the fixes failed in one check of `peer_info_browser.test.js`: over the relay a Firefox page next to a Chromium one showed 200 ms, where the test wanted less (the runner's other Firefox pages: 145 to 196 ms). The test read the smoothed value once, 4 s in. It now gives the value 15 s to come within the same bounds; that it is never below what the network takes is still checked on the first reading. Here it reads 132 to 134 ms.

### Second round

A re-review of the fixes found the next owner of an address only partly handled, and four ways it went wrong, each reproduced with a failing test before the change:

- **A new member could be taken for the former one** (its answer to a waiting `HELLO`, or a path made before a late list): its round trip was never shown, and a refusal of its was hidden for good. Now only a path or attempt that both sides agreed to, and that began more than 3 s before the list (`DIRECT_LATE_LIST_MS`), counts as the former member's.
- **An attempt at a vacated address was handed on:** the next owner showed `NO_ANSWER` and waited out the backoff. An arrival now clears what is known about the address, as a departure does; the first list of a room clears nothing.
- **A refusal outlived the member who gave it,** and the next was never asked. It ends with that member.
- **Leaving and rejoining removed the backoff,** so that a member could have a new peer connection made each time. There is now one attempt in 10 s at most for it.

A last check of these found one more: an attempt begun in the same `vnet_poll()` as the list arrived in was taken for an old one (an unsigned difference below zero), and its round trip never shown. Fixed, with a test that failed before.

What remains: a list more than 3 s late (lost several times over UDP) can still mark a new member's path as the former's, which hides its round trip until that path is made anew; a path younger than 3 s whose member leaves can show its `LOST` to the next owner; and a list that is late about a member who has just answered wipes that answer, until it is asked again (one question more).

The browser test's "measured afresh" now checks the first value over the relay, which cannot drift into range.
