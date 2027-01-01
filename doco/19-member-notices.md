# 19 — Who is in the room: join and leave notices

**Goal.** A game learns from the relay who is in its room, and is told within about a second when somebody comes, leaves or is lost, instead of working it out from silence.

- **Depends on:** 10 (the relay), 17 and 18 (the way new frame types are added).
- **Version:** 0.9.0. New API (additive); protocol version 1, two new frame types.
- **Status:** approved by the user on 1 Jan 2027; in progress.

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
- A list is checked whole: length, `n`, octets 1 to 253, none twice among those here, `how` at most 3, ids not 0, and this context's own address here. Anything wrong: the frame is ignored.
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
