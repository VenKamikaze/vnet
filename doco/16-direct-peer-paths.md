# 16 — Direct peer paths: WebRTC data channels between browsers

- **Repo:** `VenKamikaze/vnet`
- **Branch:** `vnet/16-direct-peer-paths`, from `claude`
- **Depends on:** 15
- **Status:** done, merged into `claude` 24 Dec 2026 (drafted 21 Dec 2026; design decisions settled by the user 23 Dec 2026, see [Decisions](#decisions)).

## Goal

Let two members of the same room exchange datagrams **directly**, without the relay in the path, when their networks allow it. The relay stays the fallback, so when no direct path works, the room behaves exactly as it does today.

This brief covers **browser↔browser** only, over WebRTC data channels. Native↔native (UDP hole punching) and native↔browser (WebRTC in native builds) are follow-ups (see [Follow-ups](#follow-ups)). The design below is written so that they slot in as more path types, not as a redesign.

What it buys:

- **Lower latency.** A direct path skips the detour through the relay. For Bit Riot's lockstep, where every peer sends its inputs to the host and waits for them to come back confirmed (Bit Riot D2, D8), it shortens every round trip, and the slowest peer sets the input delay for all.
- **Less relay bandwidth.** The relay only carries traffic for pairs that could not connect directly.

The game sees no difference: peers are still `10.0.0.N:port`, datagrams are still unreliable and at most `VNET_MAX_DATAGRAM` bytes (D7), and `vnet_sendto()` and `vnet_recvfrom()` don't change.

## Background

### STUN, ICE and TURN, briefly

- A NAT only lets in replies to traffic that went out, so two players behind NAT can't reach each other until both have sent something towards the other.
- **STUN** tells a client the public address and port its NAT gave it (a "server-reflexive candidate"). It is a tiny request and reply and carries no game traffic. Cloudflare runs a free one at `stun.cloudflare.com:3478`.
- **ICE** gathers each side's candidates (LAN addresses, the STUN address, optionally a TURN address), swaps them through some signalling channel, then has both sides send checks to every candidate pair at once. The outgoing checks open each side's NAT for the other's ("hole punching"). The first pair that works both ways is nominated and carries all traffic from then on.
- **TURN** is a relay that ICE falls back to when no direct pair works. **This design does not use TURN**: vnet's own relay is the fallback, and it already serves every transport.
- Hole punching fails mainly when a NAT gives a new public port for every destination ("symmetric" NAT, common on mobile carriers and some carrier-grade NATs) and the other side is restrictive too, or when UDP is blocked outright. Those pairs stay on the relay.

### What exists today

- Every member is in its room over one relay transport: UDP (native), WebSocket or WebTransport (browser). The relay forwards `DATA` to one destination member by its address and fills in the source itself (`relay-protocol.md`, Frames). Transports mix freely in a room.
- The relay protocol has no join/leave notifications (`relay-protocol.md`, Versioning), so a member does not know who else is in the room until it hears from them.
- No socket ever has port 0. The WebTransport size probe already sends `DATA` with both ports 0, **to the member's own address** (`relay-protocol.md`, Client guidance).
- Old clients drop `DATA` for a port they have not opened and count it in `vnet_stats.unroutable` (`relay_client.c`, the receive path).
- Released clients (0.2.0 to 0.5.0) ignore frame types they don't know, but drop a `ROOM` that is not exactly 38 bytes (`relay_client.c`, `handle_frame`), so nothing can be appended to the `ROOM` that answers a plain `CREATE_ROOM` or `JOIN_ROOM`.
- The relay closes a room that has carried no `DATA` for `-room-idle` (default 30 min). Keepalives do not count (`relay-protocol.md`, Rooms).
- Old relays count an unknown frame type after the handshake as `malformed` and keep the connection open (`relay/ws.go`, `relay/wt.go`, `relay/hub.go`). WebTransport control frames are at most 64 bytes (`maxCtlFrame`, `relay/wt.go`).

### Prior art

The UT2004 port (`VenKamikaze/UT2004`, `IpDrv/Src/WebRtc.cpp`) runs game traffic over one unordered, no-retransmit data channel per peer, in browsers and natively (libdatachannel). Lessons worth keeping:

- Use a **negotiated** channel (`negotiated: true, id: 0`), `ordered: false`, `maxRetransmits: 0`. Create it before the offer, or the offer has no application section.
- **Watch the send buffer and drop instead of queueing.** Without a cap, a slow link builds a queue that delivers datagrams seconds late. In a browser that means checking `bufferedAmount` (vnet already does the same for WebSocket); natively it meant shrinking the SCTP send buffer.
- A peer link can die mid-game (Wi-Fi to mobile handover, a NAT mapping expiring). Something has to notice and switch, and only datagrams sent in the detection window are lost.

## Design

### 1. The relay session is permanent; direct paths are per pair

Every member stays in the room over its relay transport for its whole life, exactly as today. On top of that, each context keeps a **path table** with one entry per peer address (`10.0.0.1` … `10.0.0.253`, without its own):

| State | Meaning | Where `vnet_sendto()` sends |
|---|---|---|
| `RELAY` | no direct path, or not tried yet | relay |
| `PROBING` | signalling or ICE in progress | relay |
| `DIRECT` | data channel open and something has arrived on it | data channel; the relay while the path is silent (5) |
| `FAILED` | the last attempt failed, or a direct path dropped; retried as in 5 | relay |
| `REFUSED` | the peer answered `NOPE`; not retried until that peer sends a `HELLO` | relay |

- **Sending.** `vnet_sendto()` looks up the destination's entry. `DIRECT` sends on the data channel, everything else goes to the relay as today. Sending to your own address always goes through the relay, as today.
- **Receiving.** Datagrams from a data channel are tagged with that peer's address and queued on the destination port's socket, the same queue the relay fills. `vnet_recvfrom()` cannot tell which path a datagram took.
- **Keeping the room open.** When all traffic goes direct, the relay sees no `DATA` and would close the room as idle. So a context that sent or received direct datagrams in the last 60 s sends one empty `DATA` frame, both ports 0, to its **own** address through the relay. The relay counts it as room traffic, and the client discards it when it comes back without counting it in `unroutable`. A room the game has really stopped using still expires as today.
- **Leaving.** A context that leaves the room, is destroyed or becomes `FAILED` closes all its peer connections. Room addresses are reused, so a `HELLO` with a new `session` from an address closes any older connection held for that address.
- **Mixed rooms just work.** Pairs where both sides support direct paths and ICE succeeds go direct. Everything else, including members on old vnet versions and members on networks that block UDP, stays on the relay.

### 2. Topology follows traffic

A context starts a direct attempt with a peer **the first time it sends to, or receives a datagram from, that peer** while in `RELAY` state. Nothing is attempted with members it never talks to.

- In a game where the clients only talk to a host, only client↔host links form (a star with N−1 links at the host). That covers client-server games and Bit Riot's lockstep, whose host rebroadcasts the inputs (Bit Riot D2).
- In a peer-to-peer game where everyone sends to everyone, a full mesh forms (n(n−1)/2 links).

vnet does not need to know which kind of game it is.

### 3. Signalling: peer control messages over `DATA` to port 0

Signalling messages travel between two members as ordinary relay `DATA` frames **with both ports 0**, addressed to the other member. Call them **peer control messages**. They are a client-to-client convention inside protocol version 1, not a new relay frame.

Why this route (see [Decisions](#decisions) for the alternative):

- **No relay upgrade needed.** Every relay already deployed forwards them. Only an operator who wants to forbid direct paths needs the new relay (see 7).
- **Authenticated source.** The relay fills in the sender's address, so a member cannot pretend to be another member during signalling. This is what ties a data channel to a room address (see 6).
- **Old clients are unharmed.** A pre-0.6 client has no socket on port 0, so it drops the message and counts it in `unroutable`. The sender gives up after a few unanswered `HELLO`s and the pair stays on the relay.
- **Rate limits already apply.** Signalling counts against the sender's per-client packet and byte limits like any `DATA`.

The cost is that `DATA` is unreliable over UDP and WebTransport, so the signalling layer retransmits on its own (WebSocket happens to be reliable; don't rely on that, as everywhere in vnet).

**Message format.** Every peer control message is at most `VNET_MAX_DATAGRAM` (1100) bytes:

```
'V' 'D'  ver(1)  type(1)  session(4)  seq(2)  frag(1)  nfrags(1)  body
```

- `ver` is 1. Unknown versions and types are ignored (forward compatibility).
- A port-0 message from your **own** address is never a peer control message: it is the WebTransport size probe, which keeps its current meaning, or the room-idle frame from 1.
- `session` is a random non-zero value per attempt, chosen by the member with the lower address, so stale messages from an earlier attempt are recognised and dropped. It is 0 only in a `HELLO` from the higher member that asks for an attempt.
- `seq` numbers the messages of one attempt for acknowledgement. `frag`/`nfrags` split a long body (an SDP can exceed 1100 bytes with many candidates) into at most 8 fragments.
- `type`:
  - `HELLO`: "direct paths are on here and I would like one with you". Body: capability flags (bit 0: WebRTC data channel; later bits for native hole punching). It never contains an address.
  - `OFFER`, `ANSWER`: the SDP text as the browser produced it. Send it unmodified: munging browser SDP is brittle across engines.
  - `CANDIDATE`: one trickled ICE candidate line, or end-of-candidates.
  - `ACK`: acknowledges one `seq` (all its fragments).
  - `NOPE`: "no". The answer to a `HELLO` from a context that has direct paths turned off, has no path type in common, or is out of resources, so the other side stops at once instead of timing out. A context that refused for lack of resources sends its own `HELLO` once it has room.
  - `DOWN`: "I have stopped using the direct path with you" (see 5).
- **Retransmission:** `OFFER`, `ANSWER`, `CANDIDATE` and `DOWN` are resent every 250 ms until acknowledged, at most 8 times. A `HELLO` is resent the same way until a `HELLO` or `NOPE` answers it. `NOPE` and `ACK` are never resent on their own; they are repeated when the message they answer arrives again, but only so often per peer and in all: whatever a member sends counts against its own rate limit at the relay, and anyone in the room can send it messages. After 8 unanswered sends the attempt fails (`FAILED`).

**Consent first.** An offer and its candidates contain the sender's IP address, so **neither side creates a peer connection, contacts a STUN server or sends an SDP until both have said `HELLO` for the same `session`**:

1. The lower member sends `HELLO(session)`, either because it wants a link or in answer to a `HELLO(0)` from the higher member.
2. The higher member answers `HELLO(session)` if it has direct paths on, otherwise `NOPE`.
3. Only then does the lower member send `OFFER`. An `OFFER` for a session the receiver did not agree to is answered with `NOPE` and otherwise ignored.

**Who offers.** To avoid both sides offering at once ("glare"), **the member with the lower address always makes the offer**, whichever side asked first.

### 4. The browser side

One `RTCPeerConnection` per peer, created from `EM_JS` code next to `relay_ws.c` and `relay_wt.c` (no new library, no Emscripten port):

- Configuration: the ICE servers from `vnet_config` (see 7), `bundlePolicy: 'max-bundle'`.
- One negotiated data channel: `negotiated: true, id: 0, ordered: false, maxRetransmits: 0`.
- Trickle ICE: candidates are sent as `CANDIDATE` messages as they appear, so the connection can start before gathering finishes.
- **Channel framing:** each data channel message is `dst_port[2] src_port[2] payload`. The source address is implied by the channel.
- **Backpressure:** if `bufferedAmount` is over a cap (start at 64 KiB as for WebSocket, and measure), drop the datagram and count it in `tx_dropped`, as `relay_ws.c` does.
- **Hidden tabs:** call `vnet_config.wake` from the channel's `onmessage`, as the WebSocket and WebTransport transports do, so a background tab keeps polling (`doco/integration.md`, hidden browser tabs).
- **Datagram size:** a full datagram is 1104 bytes on the channel. Measure in Chromium and Firefox whether SCTP fragments it at that size. With `maxRetransmits: 0`, a fragmented message is lost if any fragment is lost, so if full-size datagrams fragment, record the size at which they stop fragmenting and decide in the Outcome whether that needs a cap or only a note.

### 5. Switching paths

- **Up:** an entry goes from `PROBING` to `DIRECT` only when the data channel is open **and** a datagram from that peer has arrived on it. Each side sends one empty channel message (ports 0) as soon as the channel opens, so both sides prove the path in both directions. Until then everything keeps going through the relay.
- **Down:** when the connection's state becomes `disconnected`, `failed` or `closed`, or the channel closes, traffic goes back to the relay at once (the entry becomes `FAILED`) and a `DOWN` message is sent over the relay so the other side switches too.
- **Silence:** browsers report `disconnected` only after 5 s or more, and until then datagrams would go nowhere. So the path is watched with a **ping on the data channel** (decision 6):
  - A side that has sent nothing on the channel for 200 ms sends a ping: a message with both ports 0 and one byte, whose bit 0 says "I hear you" (something arrived from you in the last 1.1 s). A datagram on the channel says the same. Nothing answers a ping, and none goes through the relay.
  - **A side sends on the channel only while it hears the peer and the peer says that it hears this side.** Otherwise its datagrams take the relay, but the entry stays `DIRECT`, the channel stays open and the pings go on. This also covers a path that is dead in one direction only.
  - **Back:** once the peer has been heard again for 0.5 s, and says yes, the channel is used again, with no signalling and no new connection. After each further silence that takes twice as long, up to 8 s; 30 s without one resets it.
  - **The end:** after 15 s without a message, or as soon as the browser reports the connection dead, the path is torn down (`DOWN`) and retried as below. For the 30 s rule below it counts as having ended when the silence began.
  - **Our own standstill is not the peer's silence.** Waiting messages are taken before anything is judged, and time between two polls beyond 250 ms does not count.
  - **Relay data while the channel is quiet:** if an ordinary datagram comes through the relay and nothing has come on the channel for 450 ms, the peer has switched already. Do the same at once, and for 0.5 s don't believe messages that say it hears us. (When one direction dies, SCTP gets no acknowledgements and the messages of the *other* direction stop too, the "I don't hear you" among them.)
- **A reused address:** the relay announces no departures, so the other end of a channel may be a member that has left while its address has a new owner. That one is heard through the relay. The channel cannot be asked: a modified client can say "I don't hear you" there whenever the new owner is about to speak. So what is said on the channel does not matter for this. Whoever was heard through the relay, whatever the state of the path, and *then* uses the channel (sends a datagram on it) or gets this side to use it is counted, at most once in 500 ms; at the third count the path is torn down. Nothing takes a count back. **The rule: this side never goes back from the relay to the path without a free return (below) or a count, whatever the reason,** a timer included; and while it uses the path, the next "I hear you" after such a relay datagram counts as well. One function makes this switch and does the counting.
  - An honest peer does the same when it comes back from a silence. So the first 4 times this side starts to use the path (the first is when it comes up), what was heard before is forgotten and nothing is counted for 1 s. From then on every return counts, and at the sixth the path is set up anew. That can be soon: one outage can cost more than one return. When only one direction dies, the old datagrams that SCTP held back can bring this side back to the path for a moment. In Chromium, with one direction blocked for 2 or 4 s every 15 s or so, the third outage ended the path (measured in the third review); it was direct again within 2.5 s of the end of that outage. That is also a check: signalling goes through the relay, where only the owner of the address gets it.
  - Datagrams that arrive on the channel in the 0.5 s of doubt above are not counted. They can be old ones that SCTP held back.
- **Retry (relay to direct):** this works the same whichever relay transport the member is on.
  - After a failed attempt, try again after 30 s, doubling up to 5 min, and only if there is still traffic with that peer. **Stop after 5 failed attempts in a row**: a NAT's behaviour rarely changes mid-game.
  - After a direct path that worked drops, make the first new attempt after 2 s, since a network handover is the usual cause. If the path had lasted less than 30 s, continue the previous backoff instead, so a flapping path does not reset it.
  - When the browser reports a network change (the `online` event, and `navigator.connection`'s `change` where it exists), forget the failures and try again.
  - A `HELLO` from the peer starts an attempt whatever the state, at most one per peer every 10 s.
  - After a `NOPE` (`REFUSED`), do not retry until that peer sends a `HELLO`.
- **The relay transport itself is never upgraded.** A member that entered the room over WebSocket stays on WebSocket for its relay traffic; `RELAY_AUTO` settles that before `READY`, as today. It can still get direct paths.
- **During a switch** a datagram may arrive twice or out of order (one copy by each path). D7 already allows that; nothing is deduplicated.
- **Round-trip times change at a switch.** A game that measures them once and then relies on them has to allow for a drop back to the relay. Bit Riot picks its input delay from the lobby's pings and keeps it for the round, so a path that drops mid-round makes the game run slow until the next round picks a new delay. `vnet_peer_path()` lets a game notice.

### 6. Security and privacy

- **A direct path reveals IP addresses to other players.** Today the relay hides every member's address from the others. ICE candidates carry the member's public address (and browsers hide LAN addresses behind mDNS `.local` names). A player who learns another's address can flood their connection. That is the main reason direct paths are **opt-in** (see 7), and why the integration docs must say so plainly.
- **What consent does and does not protect.** The `HELLO` exchange means a member with direct paths off never reveals its address, and nobody begins to send it one. (If its address belonged to a member that left in the middle of an attempt, it can get the rest of that attempt's messages, and ignores them.) It does not protect a member who opted in from the others who did: anyone who joins the room with direct paths on can learn that member's address.
- **Who is on the other end.** The SDP arrives through the relay with a source address the relay filled in, and the SDP's DTLS fingerprint pins the certificate of the browser that sent it. So a channel can only belong to the member the relay vouched for, and its datagrams are tagged with that member's address. A member cannot use a direct path to pose as someone else.
- **Encryption:** data channels are always encrypted (DTLS), which the relay's UDP path is not.
- **Resource limits:** at most one peer connection per peer address (≤ 252), at most 16 attempts in `PROBING` at a time, and the per-attempt retransmit cap above. A `HELLO` flood from one member costs at most one connection.

### 7. Turning it on, and the API (version 0.6.0, all additive)

**The game opts in, and the relay can forbid.** A pair goes direct only if both members have it on and the relay does not forbid it:

| Relay | Members of the pair | Result |
|---|---|---|
| allows (default, and every relay before 0.6) | both on | direct is tried |
| allows | one or both off | relay only |
| forbids | any | relay only |

- **Game side:** `vnet_config.direct`, off by default, and `vnet_set_direct()` to change it on a live context. vnet cannot ask the player, so a game should offer a setting that says what it does, for example "Allow direct connections (shares your IP address with other players)".
- **Relay side:** a new flag `-direct`, `on` by default. With `-direct=off` the relay drops `DATA` with destination port 0 between **different** members and counts it as `direct_blocked` in `/stats`. The member's own port-0 frames (the size probe, the room-idle frame) still pass. No game traffic is affected, because `vnet_sendto()` rejects port 0. Clients need no notice: their `HELLO`s go unanswered and the pair stays on the relay.
- **The relay cannot force it on.** That would reveal players' addresses without their agreement.
- **Limit:** `-direct=off` stops vnet's signalling. It cannot stop a modified client from exchanging addresses inside ordinary game datagrams.

New fields at the end of `vnet_config`:

```c
int direct;                    /* VNET_DIRECT_OFF (0, the default) or
                                  VNET_DIRECT_AUTO: try direct paths to peers
                                  this context talks to; see doco/16. */
const vnet_ice_server *ice_servers;   /* NULL = VNET_DEFAULT_STUN only */
int ice_server_count;                 /* with ice_servers != NULL; 0 = none */
```

```c
typedef struct vnet_ice_server {
    const char *url;          /* "stun:host:port", later "turn:host:port" */
    const char *username;     /* NULL for STUN */
    const char *credential;   /* NULL for STUN */
} vnet_ice_server;
#define VNET_DEFAULT_STUN "stun:stun.cloudflare.com:3478"
```

The username and credential fields are there so a later brief can add TURN (a coturn server, or Cloudflare's) without another struct change. They are unused here.

New calls:

```c
/* The path datagrams to `peer` take now: VNET_PATH_RELAY, VNET_PATH_PROBING
   or VNET_PATH_DIRECT. Relay contexts only; others VNET_ENOTSUP. */
int vnet_peer_path(vnet *v, const vnet_addr *peer);

/* Turn direct paths on or off on a live context (VNET_DIRECT_*). Off sends
   DOWN to every direct peer, closes the connections and answers later HELLOs
   with NOPE; traffic continues over the relay. Relay contexts only; others
   VNET_ENOTSUP. */
int vnet_set_direct(vnet *v, int direct);
```

New counters at the end of `vnet_stats`: `direct_tx_datagrams`, `direct_rx_datagrams`, `direct_up` (paths that reached `DIRECT`), `direct_failed` (attempts that ended in `FAILED`), `direct_down` (paths that dropped back from `DIRECT`).

- Native builds accept `VNET_DIRECT_AUTO` and answer every `HELLO` with `NOPE` until a follow-up brief gives them a path type. They never start attempts.
- `VNET_DIRECT_AUTO` on a non-relay backend is `VNET_EINVAL` at `vnet_create()`.
- `VNET_IMPAIR` applies to direct sends too, so loss tests cover both paths.

### 8. Code layout

- `src/direct.c`: the path table, the peer-control message codec (fragmentation, retransmission, acknowledgements), glare handling, the state machine and backoff. Plain C, no browser code, so it is tested natively.
- `src/direct_rtc.c`: the `EM_JS` WebRTC glue, behind a small ops table (`create`, `set_remote`, `add_candidate`, `send`, `close`, plus callbacks) so tests can substitute a fake.
- `relay_client.c`: calls into `direct.c` from send, receive (port-0 messages) and poll.
- **Relay (Go):** only the `-direct` flag: a check in `Hub.forward`, a `Config` field and a counter. No frame changes.

## In scope

1. The path table, peer control messages, state machine and routing in `relay_client.c` (design 1–3, 5).
2. The browser WebRTC path type (design 4).
3. The API additions and the relay's `-direct` flag (design 7). Version 0.6.0.
4. **Docs:**
   - `relay-protocol.md`: a "Peer control messages" section (format, the port-0 convention, the fact that relays forward them unchanged unless `-direct=off`).
   - `relay/README.md`: the `-direct` flag and its limit.
   - `integration.md`: how to turn direct paths on, the player setting a game should offer, the IP-exposure warning, how the choice of STUN server works, and what a path switch does to measured round-trip times.
   - README: one row or paragraph in the transport comparison.
5. `examples/relay_peer.c` and the browser test page take a `--direct` option.

## Out of scope

- Native direct paths of any kind (follow-ups 1 and 2).
- TURN, and the relay handing out ICE servers (follow-up 3).
- Host migration, broadcast, join/leave notifications.
- Any change to the relay's wire protocol, or to its code beyond the `-direct` flag.
- Moving a member from one relay transport to another after `READY`.

## Tests

Every test below must fail without the change.

- **C unit tests (native, fake path ops, fake clock):**
  - the message codec, including fragments, duplicates, reordering and stale `session` values;
  - glare (both sides start at once, the lower address offers);
  - retransmission and giving up after 8 sends;
  - consent: no peer connection is created and no `OFFER` sent before both `HELLO`s, whichever side asks first, and an unagreed `OFFER` gets `NOPE`;
  - `NOPE` ends an attempt at once, and nothing is retried until that peer sends a `HELLO`;
  - `vnet_set_direct()` off and on again, with a direct path up;
  - promotion only after both directions are proven;
  - demotion on `DOWN`, on a closed channel and on relay data from a `DIRECT` peer;
  - the ping: silence both ways and one way, return without signalling, the end after 15 s, no ping while datagrams flow, a standstill here and at the peer, loss of 10 to 30 %, a former member that pings;
  - backoff timing, the stop after 5 failures, the 2 s retry after a drop, flapping, and the reset on a network change;
  - the room-idle frame: sent only while direct traffic flows, and not counted as `unroutable`;
  - a new member at a reused address does not inherit the old connection;
  - routing (`vnet_sendto()` picks the channel only in `DIRECT`);
  - the resource limits.
- **Go relay tests:** port-0 `DATA` between members is forwarded unchanged by default; with `-direct=off` it is dropped and counted, while port-0 `DATA` to the member's own address and ordinary `DATA` still pass.
- **Playwright Chromium, against a local relay:**
  - Two pages with `direct` on, in one room: `vnet_peer_path()` reaches `DIRECT`, datagrams flow both ways, and the relay's `/stats` shows no further game `DATA` forwarded between the pair after the switch.
  - **Idle room:** the same with a relay started with a short `-room-idle` (longer than 60 s): the room outlives it while the pair talks directly.
  - **Relay forbids:** with `-direct=off` both pages stay on the relay and keep exchanging datagrams.
  - **Mixed room:** a WebSocket page, a WebTransport page and a native UDP peer. The two pages go direct with each other, both stay on the relay with the native peer, and every pair exchanges datagrams.
  - **Path death:** a test hook stops one channel mid-stream. Both sides go back to the relay, and only datagrams sent within the detection window are lost (record the measured window).
  - **Silent path:** what a page sends on its channel is lost, in one direction and in both, and then not; a page that stands still for 3 s; a page that polls once a second.
  - **Old client:** a 0.5.0 build in the room (built from the tag) keeps working, its `unroutable` count rises by the few `HELLO`s, and the new client gives up and stays on the relay.
  - **Direct off on one side:** that side answers `NOPE`, and the other stays on the relay without waiting out the retransmissions.
- **Firefox:** run the two-page test if Playwright's Firefox is available in the container; otherwise say so in the Outcome. Safari is not testable here.
- **Datagram size (report only):** whether 1104-byte channel messages fragment in Chromium (and Firefox if available), from `getStats()` or packet counts.
- **Load (report only):** a 6-page full mesh at 30 packets/s: CPU per page, time until all pairs are `DIRECT`.

## Acceptance criteria

- With `direct` on, two browsers in one room that can reach each other end up exchanging datagrams directly, with no game code changes beyond setting the option.
- Pairs that cannot connect directly, and members without the feature, keep working over the relay exactly as before.
- A direct path that dies falls back to the relay by itself.
- Relays already deployed work without an upgrade. An operator who upgrades can forbid direct paths.
- No member's address reaches another member unless both have direct paths on.
- The IP-exposure trade-off is documented where a game author will see it.

## Decisions

Settled by the user on 23 Dec 2026. Don't reopen them inside the brief; if one turns out to be wrong, stop and raise it.

1. **Brief number: 16.** Checked against Bit Riot's plan (`doco/netplay/README.md` on its `claude` branch), whose table ends at 14; 15 is vnet's own.
2. **Signalling: peer control messages over `DATA` to port 0**, so deployed relays work unchanged. Rejected: a new relay frame type (`SIGNAL`), announced in another new frame sent after `ROOM` (not in `ROOM` itself, which released clients reject if it grows). It would give a reliable channel on WebSocket and WebTransport, but needs a relay upgrade and a higher limit than today's 64 bytes for WebTransport control frames, and the relay could only send it to members that announced support (an old WebTransport client treats a longer frame as a protocol error).
3. **Default STUN server: `stun.cloudflare.com:3478`** when the game names none. A non-NULL `ice_servers` with `ice_server_count` 0 turns it off. It is contacted only when direct paths are on and a peer has agreed to one, and it learns the client's IP address and nothing about the game. The integration docs must say that vnet contacts a third party in that case. Rejected: no default, which would leave direct paths working only on a LAN or with open NATs until the game sets a server.
4. **Direct paths are off by default.** The game opts in, the relay can forbid them, and the relay cannot force them on (design 7), because of the IP exposure (design 6).
5. **Members on the WebSocket fallback try too.** Often they are on WebSocket because UDP failed, and then ICE will usually fail as well. But some networks block only UDP/443 (WebTransport), and some relays offer no WebTransport at all. Each attempt costs a few dozen small relay messages at most and one peer connection, and attempts stop after 5 failures in a row.
6. **A ping on the channel** while nothing else goes out on it, so that a path that goes silent is left after about 1 s instead of 5 s (design 5). Approved by the user on 23 Dec 2026, after the first implementation had measured 5.3 s.

## Follow-ups

1. **Native↔native: UDP hole punching.** No WebRTC needed. A native context sends direct datagrams from its relay UDP socket, so the NAT mapping the relay sees is often the one the peer can use. It needs:
   - a way to learn that public address: a minimal STUN binding client in C (RFC 8489, about 150 lines), or the relay telling each member its observed address (a relay change, and an anti-amplification question);
   - a capability bit in `HELLO`, and `OFFER`/`ANSWER` bodies carrying addresses instead of SDP;
   - authentication of direct datagrams (a per-pair key exchanged over signalling, and a MAC per datagram), since raw UDP has no DTLS fingerprint to pin.
   This keeps vnet dependency-free and covers native games such as jfSW and Odamex.
2. **Native↔browser: WebRTC in native builds.** Only libdatachannel is realistic. It is C++17, pulls in OpenSSL or mbedTLS, usrsctp and libjuice, and **starts its own threads**, which goes against vnet being "dependency-free" and "no threads". It would have to be a separate optional backend (`VNET_WITH_DATACHANNEL`, off by default), with its callbacks handing data to the game thread through a locked queue, and the SCTP send buffer shrunk (the UT2004 lesson). Do it only if a consumer needs native↔browser direct paths.
3. **TURN, if ever needed.** Only if a consumer wants WebRTC-only operation without vnet's relay. The relay would hand out ICE servers (in a new frame type or an HTTP endpoint), minting short-lived credentials for coturn (`use-auth-secret`, an HMAC it can compute itself) or Cloudflare's TURN (an API call with a key that must stay on the server). A self-contained option is to embed `pion/turn` (Go, MIT) in the relay binary. `vnet_ice_server` already has the fields.

## Outcome

*Written by the implementer, 23 Dec 2026; updated the same day with the fixes from a first independent review ([below](#fixes-after-the-first-review)), [the ping](#the-ping) and the fixes from a [second](#fixes-after-the-second-review) and a [third review](#fixes-after-the-third-review).* Everything under In scope and Tests is there; [Firefox](#firefox) was added on 24 Dec 2026. Version 0.6.0.

### What landed

- **`src/direct.c`, `src/direct.h`** (portable): path table, message codec, state machine, backoff, room-idle frame. **`src/direct_rtc.c`**: the WebRTC glue, a stub that reports "no path type" in native builds.
- **`src/relay_client.c`**: hooks in send, in receive (port-0 frames), in poll, in the wait deadline, on `READY`, on failure and on destroy.
- **API** as designed, plus validation: `vnet_create()` returns `VNET_EINVAL` for an ICE server that is not `stun:`/`stuns:` (so `turn:` is refused until there is a brief for it), for more than 8 servers, and for a URL over 255 characters or with spaces or control characters.
- **Relay:** `-direct=on|off` (`VNET_RELAY_DIRECT`; any other value stops the start-up), `Config.BlockDirect`, `direct_blocked` in `/stats`. A blocked frame does not count as room traffic.
- **Tests:** 110 C tests (`tests/test_direct.cpp`), 5 Go tests, `tests/browser/direct_browser.test.js` (78 checks, wired into `scripts/test-browser.sh`), `examples/direct_probe.c` for the latter, `--direct` and `--stun` in `examples/relay_peer.c` and the test page.
- **The 0.5.0 member** of the browser test is `direct_probe.c` compiled against a build of the tag `v0.5.0`. `test-browser.sh` fetches the tag if the clone lacks it (CI checks out without tags). That fetch has not run in CI yet.

### Numbers

Chromium 158 (headless, Playwright), all on one machine, so these say nothing about real networks.

| | measured |
|---|---|
| Two pages, from opening the second page to both `DIRECT` | about 290 to 310 ms, page load included |
| Path closed at one end (`RTCPeerConnection.close()`), 50 datagrams/s each way | both back on the relay at once; 0 datagrams missing, longest silence 34 ms |
| **Path that goes silent**, both ways (UDP port dropped with `iptables`, by hand, 8 runs) | **both on the relay after 1.09 to 1.13 s; 54 to 56 datagrams missing at 50/s, in each direction.** Before the ping: 5.24 to 5.28 s and 261 to 263 (3 runs) |
| The same in one direction only (2 runs) | the side that hears nothing after 1.12 s, the other after 1.17 s; 57 missing in the dead direction, 2 in the other |
| The block lifted after 3 s (these 2, and 3 of the 8) | direct again after 0.60 to 0.67 s, same connection |
| Pings, when nothing else is sent | 5 packets and about 370 bytes a second in each direction per path, everything below WebRTC's own headers included |
| Full datagram (1104 bytes on the channel): fragmented? | **No.** A one-way run: 100 messages, 100 packets of 1154 bytes. 1160-byte messages still take one packet each, 1170-byte ones two. In the test: 156 messages, 172 packets (with acknowledgements and STUN checks), 1138 bytes per message. No cap needed |
| 6-page full mesh, 30 datagrams/s to each other | all 15 pairs `DIRECT` 163 to 278 ms (three runs, the slowest beside other work) after the last page was in its room; nothing missing |
| CPU of that mesh, per page (renderer process only, 2 runs) | sending: 4.9 % and 5.4 %, against 4.9 % and 5.2 % through the relay of a core. Not sending, so pings only: 3.3 % and 3.4 %, against 2.8 % and 2.6 % on the relay (the page's own loop), and 25 packets/s, 1.9 KB/s sent for its 5 paths |
| Room-idle frame with `-room-idle 75s` | 4 frames from 2 pages in 150 s; the room expired once the pages stopped sending |
| Memory | 46 KB per relay context (on or off), 31 KB more per attempt in progress (at most 16), freed when it ends |


### Deviations

1. **Events are polled, not called back.** The ops table has `event()` instead of callbacks: JavaScript queues, `vnet_poll()` collects, as in `relay_wt.c`. Nothing can call into a destroyed context.
2. **An attempt has a 15 s limit.** The brief only limits unanswered messages; an ICE check that never ends would have held one of the 16 places. Time a suspended page could not use does not count.
3. **The proof is repeated** every 250 ms while probing. The channel is unreliable, and one lost proof would leave one side on the relay. Once the path is up, the pings do this.
4. **Relay data ends a path only when the channel is used after it,** and at the third time (design 5, "a reused address"). The brief first had "relay data for more than 1 s". That tore down paths whose peer had simply not had our proof yet (12 of 2000 seeds of the lossy-room test at 20 % loss), and two earlier versions could be held off for ever by a member that had left: one by datagrams on the channel, one by "I don't hear you" ([below](#fixes-after-the-second-review)). The new owner's first datagrams can still be answered to the old member, and datagrams of the old one be taken for the new one's, until the owner has spoken about 3 to 7 times while the path is in use; an old member that keeps saying "I don't hear you" can save those uses for later ([below](#fixes-after-the-second-review)). An honest path is set up anew after six returns, which can be the third outage (design 5); that takes 2 to 3 s, on the relay.
5. **"There is still traffic"** means a game datagram within the last 5 s.
6. **`navigator.connection`'s `change`** counts only when `connection.type` changed. Chromium also fires it for every new bandwidth estimate, which would reset the backoff all the time. Where `type` is missing (desktop) only `online` is left.
7. **A `HELLO(0)` within 10 s of the start of a session is ignored** as a late copy, so a new member at a reused address may wait for that long.
8. **`REFUSED` survives `vnet_set_direct()` off and on;** the peer's `HELLO` lifts it, **also one that comes while direct paths are off here** and gets a `NOPE`. (The first version did not, and two players who switched in the wrong order never tried again.) When both are on but have no path type in common, a `HELLO` does not lift it, or the two would ask and refuse each other for ever.
9. **`set_direct(off)` answers an attempt in progress with a `NOPE`,** and a `DOWN` only if its channel was already open.
10. **Limits per attempt:** 63 messages each way, 32 candidates sent, candidate lines up to 400 bytes, candidates in printable ASCII only.
11. **Sending counts as traffic even if nobody is there.** A game that sends to an empty address uses up attempts on it (5, then no more). The `HELLO` of whoever joins there starts one regardless.
12. **`relay_peer --direct`** accepts its messages in any order, and waits up to 5 s for the path before it sends them.
13. **Answers are limited** (see `doco/relay-protocol.md`): at most one per peer in 125 ms and 40 a second for all peers, equally shared; separate budgets for `ACK`s; attempts that peers' `HELLO`s start: 16 at once, then one a second, on top of one per peer in 10 s.
14. **A `HELLO` that comes too early for another attempt gets a `NOPE`,** and we ask that peer ourselves when the time has come. It used to be dropped, and after quick switching off and on the peer's retransmissions ran out unanswered.
15. **An `ANSWER` or `CANDIDATE` nobody agreed to gets a `NOPE`,** as an `OFFER` does, so a sender that takes a new member for the old one stops. Only from a context with direct paths **on**: one that has them off must behave like 0.5.0 except for its answers to `HELLO` and `OFFER`.
16. **A description must have exactly one `m=` line, and that `m=application`;** otherwise the attempt ends with a `NOPE` and the browser never sees it. An offer of audio or video would otherwise make it set up media.

### Fixes after the first review

The review found three serious bugs, each with a proof. All three are fixed, with tests that fail without the fix.

1. **Every hostile `HELLO` or `OFFER` drew an answer,** also from contexts with direct paths off, and the answers used up the victim's own rate limit at the relay. Now limited (deviation 13). Repeated with a real relay at its default limits, a host and a guest that send each other game datagrams for 21 s, and attackers at 580 `HELLO`/s each:

   | host sends | attackers | version | the guest got | host's frames dropped by the relay |
   |---|---|---|---|---|
   | 60/s | 0 or 3 | 0.5.0 | 1260 of 1260 | 0 |
   | 60/s | 3 | before the fix | 1008 (20 % lost) | 22801 |
   | 60/s | 10 | before the fix | 744 (41 % lost) | 57597 |
   | 60/s | 3 or 10 | fixed; direct off, on in a native build, and on with a fake browser | 1260 | 0 |
   | 540/s | 3 | before the fix | 7902 of about 11340 (30 % lost) | 32403 |
   | 540/s | 10 | fixed | 11341 | 0 |

   What remains: many members acting together can still make a context send up to about 90 small frames a second (40 answers, 40 `ACK`s, 8 `HELLO`s), plus the offers and candidates of one attempt a second if they agree to it and then acknowledge nothing. That can matter for a host that is itself close to the relay's 600 a second. The full amount takes ten members or more. They can also delay other members' direct paths, but not prevent them: everybody gets a turn.
2. **Two players who switched off and on in the wrong order never went direct again** (deviation 8). The test goes through every order of up to six switches of two players that ends with both on, with six different pauses and with one or both talking: direct again after 32.1 s at the worst (an attempt fell between two switches, so the 30 s backoff applied).
3. **A member that left but kept its channel could hold a reused address** as long as the new owner sent less than once a second (deviation 4). Tested with new owners that send every 0.1, 1.5, 2, 10 and 60 s, and that are old, native or have direct paths off. In the review's scenario (one datagram every 2 s for ten minutes, the old member talking all the time) 3 of 300 replies go to the old member instead of all 300 (as of the ping; the old member can also use pings, see there).

Also: the description check (deviation 16), what the documents say about a player who has direct paths off, and tests for the timers and other mutations that had survived. Writing those tests showed that new `HELLO`s could overtake peers that had been told to wait; that is fixed too.

The 2000-seed run of the lossy-room test (20 % loss) was repeated: 1 seed of 2000 is not direct in time, the same one as before (484: none of 8 `HELLO`s was answered). The test in the repository covers seeds 1 to 200 only, so it never gets there; seed 484 has a test of its own: the attempt fails without a connection having been made, and both are direct after the 30 s backoff. 300 seeds of the review's own soak test (15 % loss, connections cut at random): all recover.

**Tests that were changed.** Only tests of this brief. `APeerHeardThroughTheRelayForASecondHasSwitchedBack` demanded that a direct datagram cancels what was heard through the relay, which is bug 3; it now demands the opposite, and since the ping also that a peer which says it does not hear us is not torn down. With the ping, peers with an open channel ping in the tests' `Run()`, and tests that counted proofs or looked for "nothing due" on an open path were adapted. `NoRetryWithoutTraffic` allows for the one `NOPE` of deviation 15. In others the fake descriptions got an `m=` line, and time passes between repeated messages.

### The ping

As in design 5; the numbers are 200 ms between pings and 1.1 s to silence rather than the 250 ms and 1 s first suggested, so that five pings in a row must be lost, and a page that polls once a second is still heard.

- **What the API says.** While a silent path is watched, `vnet_peer_path()` returns `VNET_PATH_PROBING` ("through the relay, while a direct path is being tried" fits), and `vnet_stats` counts nothing: `direct_down` goes up only when the path is given up, `direct_up` only for a new connection. No new constant or counter.
- **One dead direction needed more than the ping.** In Chromium the messages of the *working* direction stop as well after about 0.7 s, for want of SCTP acknowledgements, and then come in heaps. The first version therefore took 2.3 s on the side that still heard something (115 datagrams lost). Hence the rule about relay data on a quiet channel. It needs the deaf side to have something to send; if it has nothing but pings, the other side stops at its own 1.1 s of silence, after 1.16 s at the most here (1 run each with only one side sending).
- **Loss** (C test, one side sending 17/s, the other nothing, so that it is heard by its pings only; 40 runs of ten minutes each): 0.03 switches to the relay in ten minutes at 10 %, 0.8 at 20 % and 5.6 at 30 %, on the direct path 98.9 % of the time or more. At 30 % the path was set up anew 20 times in those 400 minutes (deviation 4; twice before the fixes after the second review), and it was direct 98.9 % of the time (99.1 % before); at 10 and 20 % never, before or after. With one datagram a second from the quiet side: 0, 0.1 and 2.0.
- **A former member with pings** (C test, 11 ways of using them, for ten minutes against a new owner that sends every 2 s): it gets 0 to 4 of 300 replies.
- **A page in the background**, tried by hand in a real hidden tab (Chromium with a window under Xvfb, 1 run each): with the wake callback the path stayed direct for all of 25 s. Without it the page does not poll at all; its peer was on the relay after the silence, gave the path up, and was direct again 2.4 s after the page came back. In the automated test (headless Chromium never hides a page) a page that polls once a second stays direct and loses nothing.
- **A page that stands still for 3 s:** 0 of 50 datagrams a second lost, same path afterwards.

### Fixes after the second review

The review of the ping found that a former member could again hold a reused address without end, this time with pings: relay data was evidence only while this side was sending directly, and "I don't hear you" on the channel switched that off. (For a busy new owner this was worse than before the ping.) Now it counts in every state (design 5, "a reused address"). Ten minutes, this side sending 50 datagrams a second, the new owner every so often:

| the old member | owner speaks every | before | now |
|---|---|---|---|
| sends a datagram and then "no", every 100 ms: datagrams taken for the owner's | 20 ms / 200 ms / 2 s / 10 s | 6000 / 5999 / 5990 / 5950, no end | 11 / 17 / 41 / 201, over after 1.0 / 1.6 / 4.0 / 20 s |
| says "no" only when the owner speaks: datagrams that missed the owner | 200 ms / 2 s / 10 s / 60 s | 11998 / 28153 / 29393 / 28443 of 28500 to 29995, no end | 40 / 470 / 2470 / 14970, over after 2.1 / 10 / 50 / 300 s |

So the damage is bounded by a number of uses of the path, each of which ends at about the owner's next word, not by time. An old member that uses the path at once gets 3 to 7 words of the owner, depending on how the old member goes about it, if they are a second or more apart; if they are closer, it takes seconds, or half a minute for the slowest way. An owner that says something once a minute is robbed for five minutes or so. (14971 forged datagrams in 300 s, 50 a second, if the old member first says that it hears this side and stops only around the owner's words.) Two other ways found on the way are tested too: datagrams only in short bursts between silences, and only during the 0.5 s of doubt. (A random search done here at the time found nothing else. It looked at how much was taken in 90 or 300 s, not at whether it went on, and so missed the next one.) A listener that never hears the owner at all is as before (follow-up 1). The uses can also be saved up (found in the fourth review): an old member that only says "I don't hear you" keeps the channel, takes nothing and is not counted, and can use the path later. Saying so for 20 minutes between uses of up to 2 s, it lasted 60 minutes with an owner speaking every 2 s, and got 248 forged datagrams delivered and 250 of this side's in all. The number of uses stays the same: about six at most.

Honest pairs pay for it at heavy loss (see "Loss" above) and with repeated outages (design 5).

Also: `vnet_wait()` could return at once, again and again, for part of a silence (the time from which the path may be used again had passed, but the peer was quiet again); every direct-path test now checks after every poll that nothing is overdue. More tests for the small print: unknown bits of a ping, doubts that end with the path, a first `ACK` beyond the budget, what is owed after `vnet_set_direct()`, a late `NOPE`.

### Fixes after the third review

One way was left. The counting was done when a message came in, but this side can also return to the path by a timer: once the peer has been heard again for long enough. A former member that is silent for 1.2 s, says "I hear you" until just before that moment, and starts again, was never counted, and each time got what this side sent until it noticed the next silence. Now the switch itself counts (the rule in design 5), so the reason no longer matters. Ten minutes, this side sending 50 datagrams a second:

| owner speaks every | datagrams that missed the owner before, no end | now | the last one after | path gone after |
|---|---|---|---|---|
| 20 ms | 1246 of 30000 | 112 | 21.5 s | 30.3 s |
| 200 ms | 1512 of 29995 | 130 | 21.6 s | 30.2 s |
| 2 s | 3026 of 29950 | 247 | 21.2 s | 29.3 s |
| 10 s | 3232 of 29750 | 200 | 26.3 s | 34.4 s |
| 60 s | 3150 of 28500 | 700 | 119.8 s | 128.0 s |

All tests with a former member now also check the rule itself (at most 5 returns after a word of the owner; the sixth ends the path) and that nothing is taken once the path is gone. The random search now has phases that last as long as the way back, or a little less or more, and demands that the gain has ended after half of four minutes. Of 6000 random ghosts, 6 break these rules without the fix, 4 of them gaining to the end, and none with it. The test in the repository goes through 40 of them and those 4. That is a search, not a proof; the proof is that only one function sets the route.

Honest pairs: the same figures as before this fix, in every row of the loss test and in the 2000 seeds.

### Mutations

Each applied to a copy, tests run, never committed.

| mutation | caught by |
|---|---|
| accept an `OFFER` nobody agreed to | 2 C tests (`UnsolicitedMessagesCreateNothing`, `HigherMemberAsks...`) |
| make the connection before the peer's `HELLO` | 33 C tests; in the browser `oneside` (a connection exists) |
| off: no `NOPE` / off ignored | 5 / 3 C tests; browser `oneside` |
| `NOPE` does not end it; the higher member offers | 4; 47 |
| no retransmission; 9 sends; stale session in `ACK`, in `DOWN`; no duplicate check; fragment index unchecked; candidate before the description | 4; 1; 1; 3; 1; 1; 2 |
| `DIRECT` without proof; sending on the channel while `PROBING` | 1; 1 |
| no demotion on a lost connection / on `DOWN` / on relay data; no `DOWN` sent; datagram lost on a closed channel | 7 / 2 / 2; 7; 1 |
| flapping resets the backoff; no 2 s retry; no stop after 5; retry without traffic; signalling counts as traffic; network change ignored | 1; 3; 1; 45; 3; 1 |
| unlimited attempts by `HELLO`; old connection kept on a new session; ended session revived; no cap of 16 | 2; 3; 1; 1 |
| no room-idle frame; always sent; own port-0 frame counted | 1; 1; 2 |
| `vnet_wait()` ignores the timers; spins when all places are taken | 3; 1 |
| ICE list not copied; connections survive `FAILED`; `AUTO` allowed on UDP | 1; 1; 1 |
| relay: no check / own frames blocked too / always on / all ports / counts as room traffic / not counted | 1 or 2 Go tests each |
| browser: routing always through the relay | `pair` (`/stats` shows the frames) |
| browser: no candidates sent; ordered channel; messages do not wake | `pair`; `pair`; `wake` |
| browser: close and state events ignored | first **survived** (`death` passes because the next send fails); the scenario `quiet` was added and catches it |
| *after the first review:* | |
| no limit per peer; no equal share; each kind of answer (`NOPE` to a `HELLO`, to an ended session, for lack of room, to an unagreed message; `HELLO` again; `ACK` again; first `ACK`) sent without the limit | 1 to 4 each |
| `ACK`s limited too much (no budget of their own) | 3 |
| attempts by `HELLO` without the limit for all; no turns among those who wait; new ones overtake them; the 10 s ignored | 1 or 2; 1; 1; 4 |
| `REFUSED` not lifted by a `HELLO` while off; lifted while on; lifted by `vnet_set_direct()`; kept when put off; `ended` not set when refused | 3; 1; 1; 1; 1 |
| channel data cancels the relay evidence; one datagram is enough; no minimum time; counted before the proofs | 2; 1; 1; 1 |
| description not checked; several, no, or any `m=` line accepted; `\r` not a line end; `m=` found inside a line | 1 each |
| off answers `ANSWER` and `CANDIDATE`; on does not | 1; 1 |
| next-due without: description, candidate, `DOWN`, proof (probing), proof (direct), deadline, `HELLO`, idle frame, the 10 s | 1 to 3 each |
| idle frame retried at once, or not after 1 s; no `DOWN` after a failed attempt with an open channel; one without; message taken before `OPEN` | 1; 1; 1; 1; 1 |
| *the ping:* | |
| no ping; one also while datagrams flow; not at once when "I hear you" changes | 13; 2; 1 or 2 |
| the flag always yes; ignored; a datagram is no yes; a proof is one; own silence ignored | 4; 7; 13; 1; 9 |
| sent directly although silent; `vnet_peer_path()` says `DIRECT` although silent; torn down at once instead | 5; 9; 13 |
| own standstill counted; polling once a second never notices a silence | 2; 1 |
| back at once; after one message; the wait does not grow, reset, or stop growing; does not start again after a gap | 4; 1; 1 each; 1 |
| never given up; without a `DOWN`; the silence counts as time the path was up | 4; 1; 1 |
| relay data on a quiet channel ignored; believed too soon again; also when the channel is alive | 1; 1; 7 |
| relay evidence: never; no grace; grace without limit; not spaced; once is enough; taken back | 5; 3; 1; 2; 3; 1 |
| *after the second review:* | |
| relay evidence only while sending directly (the hole); datagrams not counted while not; "yes" not counted | 3; 1; 5 |
| old datagrams counted in the time of doubt; "yes" counted although it changes nothing; "no" counted; doubt renewed while on the relay | 1; 2; 6; 1 |
| free returns without limit; free again after 30 s; evidence dropped, or counts taken back, on every return | 4; 1; 3; 4 |
| next-due in the past during the way back | 1 |
| ping: any bit is a yes, only the byte 1 is, only a ping of one byte is; doubt inherited by a new path | 1 each |
| first `ACK` beyond the budget not sent at all; what is owed survives `vnet_set_direct()` | 1; 1 |
| `NOPE` taken for an ended session, in any state, for any session; not repeated to a `HELLO` that was put off; sent to every ended one | 4; 4; 3; 1; 1 |
| `count_next` not reset for a new path | no difference possible (it ends at most 0.5 s after the old path, and a new one counts nothing in its first second): the reset is removed |
| next-due without: ping, silence, the way back, the end, the first 1.1 s; due in the past | 1 each |
| *after the third review:* | |
| a return to the path not counted by the switch itself (the hole); the timer sets the route without it | 3; 4 |
| no count for "I hear you" on a path in use; none for a datagram | 3; 1 |
| evidence kept over a free return; not used up by a count; counts not spaced; no `DOWN` with the last one | 3; 3; 2; 1 |
| the datagram that ends the path not delivered | first **survived**; now 1 |
| the poll goes on after its timer has ended the path | **survives:** the ping it might then send cannot be due, one has just been sent; the check stays as a safeguard |
| a fragment that arrives twice replaces the first copy | **survives:** no visible difference, both come from the same sender |

### Test runs

- CTest (Debug, GCC, `-Werror`): 386 of 386, one of them skipped (`UdpFamily.Ipv6LoopbackRoundTrip`, no `::1` here). The same with Clang (Release) and with `-fsanitize=address,undefined`.
- `go vet`, `gofmt`, `go test -race ./...`: pass.
- `scripts/test-browser.sh`: exit 0; 242 checks, 0 failed (WebSocket 20, WebTransport 62, wake 36, bursts 46, direct paths 78).
- On the way: one run of the first version failed a check of the new browser test that was too strict (exactly 8 `unroutable`; 7 is right when the page asks before the old member is there; it now accepts 1 to 8). The flood test ran into the 60 s limit of CTest with the sanitizers; it now sends fewer messages, and the long test of `vnet_set_direct()` was split in three.
- No test from before this brief was changed. (Those of this brief that were: [above](#fixes-after-the-first-review).)

### Firefox

*Added 24 Dec 2026, at the user's request.* `direct_browser.test.js --browsers FIRST[,SECOND]` runs its scenarios with the first page of each pair in one browser and the second in another. `scripts/test-browser.sh` runs them for Firefox with Firefox, Firefox with Chromium, and Chromium with Firefox: the first page has the lower address and makes the offer, so each browser both offers and answers to the other. `idle` runs for Firefox with Firefox only (four minutes, beside the others), and `old`, which has a single page, is not repeated in the mixed runs.

- **Which Firefox:** the ordinary release 162.0.2 from Mozilla, pinned with its SHA-256 in `scripts/setup-firefox.sh`, driven by Playwright 1.63 through its `moz-firefox` channel. CI installs it and sets `VNET_REQUIRE_FIREFOX=1`, so there the runs cannot be left out; elsewhere the script says that it did not test Firefox.
- **Result:** no change to the library was needed. `scripts/test-browser.sh`: exit 0 after 11.6 minutes; 456 checks, 0 failed, 214 of them in the Firefox runs (Firefox with Firefox 73 and 5 for `idle`, 68 in each mixed run).
- **Full datagram (1104 bytes on the channel):** Firefox does not fragment it: 152 messages, 153 packets of 1148 bytes on average (first page Firefox, second Chromium).
- **Silent path:** both sides on the relay after 1.11 to 1.16 s in all three pairings, 54 to 56 datagrams lost at 50/s in a dead direction and none in the other.
- **WebTransport:** in `mixed`, a Firefox page reaches the relay over WebTransport with a pinned certificate hash.
- **The test can fail:** with a build that uses another channel id in Firefox only, the mixed pair does not become direct and the test fails, while Chromium with Chromium passes.

### Not tested

- **Safari.** Not available here.
- **Firefox on a really blocked port.** The `silent` scenario drops messages in JavaScript in Firefox too; the `iptables` runs were made in Chromium only.
- **A real network:** NATs, a real STUN server (the test page is given a local socket that only counts requests: none before both agreed, some after), a Wi-Fi to mobile handover, the `online` and `change` events in a browser (the C side is tested with a fake event).
- **MinGW:** no toolchain in the container; CI builds it.

### Follow-ups

1. **A member that leaves the room but keeps its data channel** (a modified client) can go on talking to the peers it was direct with until its address has a new owner. After that it can use the path about six more times at most, each time until about the new owner's next word; it can put those off for as long as it stays, and there is no end if the owner never speaks, because the relay announces no departures. Join/leave notifications would close that. A smaller step, tried in the fourth review but not adopted: give up a path that has stayed unused for 15 s after relay data. It ends the patient old member without any gain, but sets up slow pages on lossy networks anew more often (at worst 32 → 82 times in 100 minutes, polling once a second at 30 % loss).
2. Those already listed above (native paths, TURN).
