# 21 — Host controls: remove, ban, lock, password, close

**Goal.** The player who made a room decides who is in it: they can remove a player, ban one by address without learning the address, lock the room, put a password on it, and close it.

- **Depends on:** 17 (the room page), 19 (the list and the ids of the members), 20 (direct paths of a member that has gone).
- **Version:** 0.10.0. New API (additive); protocol version 1, two new frame types, four new error reasons, one new way of leaving.
- **Status:** part 1 built and reviewed twice, the findings fixed; part 2 reviewed, the findings fixed; part 3 reviewed, the findings fixed. Merging waits for the user's go-ahead.
- **Needs first, in 0.9.0:** see [Before 0.9.0 is released](#before-090-is-released).

## Why

- Anyone with the code can join a room, and a code is 30 bits that get passed around. A listed room's code is public.
- A host who does not want somebody has no means at all. The game can ignore that player's datagrams, but the player keeps an address, a place, and a claim on everybody's bandwidth.
- A ban by name, which is all a game can do, ends when the player types another name. The relay knows the address each member comes from, and nobody else needs to.
- A room stays open after its host has gone.

## Decisions

Settled with the user, 2 Jan 2027 (5 is the user's choice, against the draft, which refused a ban of any shared address):

1. **Only the room's creator, `10.0.0.1`, may do any of this.** No other member, and nobody takes it over when the creator has gone.
2. **The host never learns an address.** It names a member (address in the room and id); the relay looks up where that member comes from. No address is in any frame, in the API, or on the room page.
3. **Remove and ban are two things.** Remove takes somebody out, who may come back. Ban also refuses that address from then on. Games should offer remove first.
4. **A ban lasts as long as the room,** and is kept in memory only.
5. **A shared address is banned all the same.** Only the host's own is not: that player is removed, and the host is told that the ban did not take. Others in the room who have the banned address stay in, but cannot come back if they leave or lose the connection, and the host is told that there are some.
6. **The operator can ban addresses for the whole relay,** in a file. Hosts cannot add to it.
7. **The password is no secret from the network.** It goes to the relay as the code does: readable on the way over UDP and `ws://`, encrypted over `wss://` and WebTransport. The relay keeps it in memory and never logs or shows it. Games tell players not to reuse one.
8. **No list of names, no accounts, no votes.** Those are the game's.

## Design

### 1. What a ban is made of

The key is the one the relay's limits use (`ipKey`): an IPv4 address as it is, an IPv6 address as its /64. A banned member is refused by the key it joined with and, over UDP, by the one it has moved to since.

**A ban of the host's own address is refused** (decision 5). That covers a household or LAN that the host is in, and most relays that cannot tell players apart: behind a proxy without `-trust-forwarded-for`, or behind Docker's port forwarding, where everybody has one address, the host too.

**If another member who is in the room has the banned address too,** the ban stands and the answer says so. That member is not removed. The case to warn of in the docs: a host who reaches the relay another way than the rest (a native program over UDP, with the browsers behind a proxy that hides them). One ban then shuts out every newcomer, until the host clears the bans.

At most **64** bans per room; the next one is refused, never an old one dropped.

**What it cannot do**, for the docs:

- It hits everybody behind the address who joins later: a school, a household, many customers of one mobile carrier.
- A VPN, mobile data, a new address from the provider, or IPv4 in place of IPv6 get round it. WebTransport may use one of the two and WebSocket the other, so this can even happen by itself. A lock or a password is what keeps a determined person out.

### 2. The frames

| Type | Name | Layout (UDP) | WebSocket / WebTransport |
|---|---|---|---|
| `0x0D` | `HOST` | `0D token[16] seq[2] op args` | `0D seq[2] op args` (control stream) |
| `0x86` | `HOST_ACK` | `86 seq[2] result` | the same (control stream) |

| `op` | | `args` |
|---|---|---|
| 1 | remove | `octet id[2] flags`: bit 0, ban too |
| 2 | lock | `1` locked, `0` open |
| 3 | password | `len bytes[len]`: 1 to 24 bytes, `len` 0 for none |
| 4 | clear the bans | none |
| 5 | close | none |

`result`: **0** done; **1** refused, the sender is not the host; **2** refused, the frame makes no sense (an unknown `op`, a bad length); **3** removed and banned, and others in the room have that address; **4** removed, but not banned: it is the host's own address; **5** removed, but not banned: the list is full; **6** it had left longer ago than the room remembers: not banned.

- **One at a time.** The client sends the next only when the last is answered, and repeats an unanswered one each second, five times in all, over every transport (over the limit below nothing is answered). `seq` counts up as a 16-bit serial number. The relay keeps the last `seq` and its result per session: the same again is answered with the same result and **does nothing again**, an older one is ignored. So a late copy of "lock" cannot undo an "unlock".
- **Removing somebody who is not there** (that id has gone) is done, result 0, and never touches whoever has the address now.
- **Leaving ahead of a ban does not escape it.** Each of the latest eight departures keeps the keys a ban of it would have taken (in the relay only; in no frame, log or page). A ban of one of them bans those, with results 0, 3, 4 and 5 as for a member. Of somebody longer gone it is 6.
- Over UDP it is taken **only from the host's proven address**, as the list goes only there. From anywhere else it draws a `PATH_CHALLENGE` and is not acted on.
- It counts against the member's ordinary limits, and a room takes 10 a second, burst 20; beyond that no answer, so the client repeats.
- All are at most 64 bytes, so WebTransport's limit for control frames stays.

### 3. Being removed

1. Under the hub's lock: take the ban down if there is one, then take the member out as `removeLocked` does. From that moment nothing of its is forwarded.
2. `how` **4**, removed by the host, in the list of the members. The others are not told whether it was a ban.
3. After the lock is released: send it `ERROR(REMOVED)`, and close its connection **a second later**, or when it closes it. Closed at once, the error can be lost with the connection: a WebTransport session that ends drops what is still on its streams, and a page that is not polling sees a dead connection first. Over UDP there is no connection: anything more with the token, from the same address, is answered with the reason for **three seconds** from the first such frame on, then with `NO_SESSION`, which is what a vnet up to 0.9.0 understands.

`reject()` writes to the socket and waits: it must not be called for this under the lock, nor from the host's read loop.

The address of a removed member is handed out again last: a joiner gets another free one if there is any.

**Close** is the same for every member but the host, with `ERROR(CLOSED)`; the room is then locked and off the room page. The host leaves with `vnet_destroy()`, which ends the room.

### 4. Joining

The password follows the fields of `JOIN_ROOM`, where there has only been padding, which older relays ignore:

| | |
|---|---|
| UDP | `02 ver nonce[8] code[6] cookie[16] pwlen pw[pwlen]` + zero padding to at least 64 bytes |
| WebSocket / WebTransport | `02 ver nonce[8] code[6] pwlen pw[pwlen]` |

The relay checks, in this order, after the nonce (so a repeat of a join that has succeeded still gets its `ROOM`): does the room exist, is the address banned, is the room locked, does the password match, is there a place. All in `handshake()`, which every transport goes through.

| Reason | Name | vnet error |
|---|---|---|
| 12 | `LOCKED` | `VNET_ELOCKED` |
| 13 | `PASSWORD`: none given, or the wrong one | `VNET_EPASSWORD` |
| 14 | `REMOVED` | `VNET_EREMOVED` |
| 15 | `BANNED`, by the host or the operator | `VNET_EBANNED` |

- The password is compared in constant time. **Ten wrong ones from one address** (`ipKey`), then one every 10 s, per room; an IPv6 /48 has `PrefixFactor` (4) times that in all, as with the relay's other caps; beyond either, `ERROR(RATE)`. No limit for the room as a whole: that would let one person keep everybody out.
- A lock refuses joiners only. Who is in stays in. **Who loses the connection is out too**: until there is a rejoin, a game that locks at the start must offer the host to unlock.
- Lock, password and bans stay when the host has gone. Nobody can lift them any more, and the room ends with its last member.

### 5. The room page

`/rooms.json` gets `"locked"` and `"password"` (booleans). The page says so, a locked room has no link, and one with a password keeps its link: the game's page has to ask for it. **The password is never in a link**, the page's or the game's: links end up in histories and logs.

A room made with a password is not announced before the password is in force: the client holds `LISTING` back until the relay has answered.

### 6. Direct paths

A removed player with a modified client could go on sending straight to everybody it has a direct path with. So **vnet closes its direct path to a removed member at once**, whatever state it is in.

- That needs the list. A context with direct paths on asks for it for its own use, also with `vnet_config.members` off; `vnet_members()` then still says `VNET_ENOTSUP`.
- A path to a member who has gone in another way, with the id changed or nobody at the address, is closed too, unless it is so young that it can be the new member's (`DIRECT_LATE_LIST_MS`). A young one with nobody at the address is closed once it is older than that, unless a list has named somebody there by then: no other list may ever come. The same goes for one that begins while the list shows nobody there. That ends the case "A player who has left can linger" in `integration.md`; correct the text.
- For a **removed** member the age does not count. At worst a new member's first attempt is made once more.
- It cannot come back: the signalling goes through the room. What the removed player sent just before can still be looked at after the list, and a modified client needs no answer to it: such a path lasts three seconds at most.

### 7. The operator's list

`-ban-file path`: one address or prefix (CIDR) per line, `#` for comments. Read at the start, where a bad line stops the relay, and again when the file has changed (looked at every 10 s), where a bad line keeps the old list and is logged. Members whose address is on a new list are removed.

- Checked in `handshake()`, so a banned player gets `ERROR(BANNED)` and not a connection that will not open, which a browser cannot explain and retries.
- With `-ban-file` set, and only then, a host's ban is logged with the address, so that the operator can copy it. The relay logs no addresses otherwise. `relay/README.md` says so, for the operator's privacy notice.

### 8. The API

```c
/* vnet_config, at the end */
const char *password;      /* making a room: its password. Joining: what the player
                              typed. 1 to 24 bytes; NULL or "" = none. Copied */

#define VNET_ELOCKED   (-20)  /* the host has locked the room */
#define VNET_EPASSWORD (-21)  /* the room has a password, and this is not it */
#define VNET_EREMOVED  (-22)  /* the host has removed this player */
#define VNET_EBANNED   (-23)  /* this address is banned, from the room or the relay */

#define VNET_LEFT_REMOVED 4   /* the host removed it */

int vnet_remove_member(vnet *v, const vnet_member *who, int ban);
int vnet_clear_bans(vnet *v);
int vnet_lock_room(vnet *v, int locked);
int vnet_set_password(vnet *v, const char *password);
int vnet_close_room(vnet *v);

/* What became of them */
#define VNET_HOST_REMOVE   1
#define VNET_HOST_LOCK     2
#define VNET_HOST_PASSWORD 3
#define VNET_HOST_CLEAR    4
#define VNET_HOST_CLOSE    5

#define VNET_HOST_DONE        0
#define VNET_HOST_BAN_SHARED  1  /* removed and banned; others in the room have the same
                                    address and cannot come back if they drop out */
#define VNET_HOST_BAN_OWN     2  /* removed, not banned: it is the host's own address */
#define VNET_HOST_BAN_FULL    3  /* removed, not banned: 64 bans already */
#define VNET_HOST_UNSUPPORTED 4  /* no answer: an older relay, or a stalled connection */
#define VNET_HOST_REFUSED     5  /* the relay would not */
#define VNET_HOST_BAN_GONE    6  /* not banned: it had left too long ago */

typedef struct vnet_host_result {
    int what;              /* VNET_HOST_REMOVE ... */
    int result;            /* VNET_HOST_DONE ... */
    vnet_member member;    /* REMOVE: who */
} vnet_host_result;

int vnet_next_host_result(vnet *v, vnet_host_result *out);
```

- Each call returns 0 when it has been taken, `VNET_ENOTSUP` for a joiner or another backend, `VNET_EINVAL` for a bad argument (also: removing oneself), `VNET_ENOTCONN` outside a room, `VNET_EAGAIN` when 16 wait already or their results have not been collected. They go out in the order of the calls.
- `who` is as `vnet_members()` or a notice gave it, so the host needs `vnet_config.members`.
- `vnet_next_host_result()` is drained after `vnet_poll()` as the notices are. `VNET_IMPAIR` does not touch these frames.
- **No answer after five tries** (a relay up to 0.9.0): the one waiting and all behind it are `UNSUPPORTED`, and later calls at once. It means "no answer", not "nothing was done": a stall looks the same, so any later `HOST_ACK` ends the "at once", and replaces the result of its own call if that has not been collected. **A room that was to have a password then has none**; the docs say that a game which promises a private room must look at the result before it shows the code.
- A removed context is `FAILED` with `VNET_EREMOVED`. The client takes the frames that have arrived before it looks at whether the connection is dead, or it would say `VNET_ECLOSED`.
- No allocation after `vnet_create()`.

### 9. Old and new together

| | |
|---|---|
| a 0.10.0 host, an older relay | `UNSUPPORTED`; the room works as before, open |
| a joiner up to 0.9.0, a 0.10.0 relay | refused: `VNET_EPROTO` instead of the new errors, as it does not know the reasons. It cannot give a password |
| a member up to 0.9.0 who is removed | ignores the reason, then finds the connection closed (UDP: `NO_SESSION` at its second keepalive at the latest, within 10 s): `VNET_ECLOSED` |
| a 0.9.0 member when **another** is removed | needs the change below |

## Before 0.9.0 is released

**0.9.0's client throws away a whole `MEMBERS` list that has a `how` above 3** (`check()` in `src/members.c`; `relay-protocol.md` says so too). The relay keeps the latest eight departures in every list, so after one removal a 0.9.0 player in the room would hear of nobody coming or going until eight more had left.

0.9.0 is in `claude` and not released. The user has agreed (2 Jan 2027) to make the change there first: take an unknown `how` as "gone", and report it as `VNET_LEFT_UNKNOWN`. With a test, the sentence in `relay-protocol.md`, and one in `vnet.h` that `why` can have new values. The relay then sends `how` 4 to everybody.

## Tests

- **Go:** each `op` over UDP, WebSocket and WebTransport; from a joiner, from a stranger's address and without a session nothing happens; the same `seq` twice acts once, an older one not at all; the wrong id removes nobody; a removed member gets the reason **before** the connection ends, and nothing of its is forwarded in between; bans by IPv4, by /64, after a UDP move, refused for the host's address, standing for a shared one whose other member stays in and cannot come back, 64 of them; the order of the checks; a repeated join that had succeeded, into a room locked since; wrong passwords from one address do not hinder another; the ban file: bad lines, a change, members removed; the page with lock and password; the race detector with removals, joins and data at once. The fuzz targets know the new type and the password.
- **C, native:** the queue: order, full, results, repeats, no answer; the errors for each reason; `how` 4; the frames before the dead connection; `password` in every handshake and its repeats, and after the fallback; `LISTING` held back; direct paths closed for a removed member whatever their age, and for one who has gone, not for a new one; the list asked for with `members` off and `direct` on; against the real relay over UDP.
- **Browser:** Chromium and Firefox, WebSocket and WebTransport: a removed page says so and not "closed"; the others see it within 2 s; a banned one is refused (on one machine everybody has the host's address, so this needs the network namespaces of `scripts/test-lan-direct.sh`, or a proxy with `X-Forwarded-For`); a removed page with a modified client sends nothing more over a direct path; 0.9.0 pages in a room where somebody is removed.
- `examples/relay_peer` gets `--password`, and as a host `--remove`, `--ban`, `--lock`, `--close`.
- Each test fails without the change. No existing test is loosened.

## Docs

`include/vnet.h`; `doco/integration.md` (a section "The host's controls", with what a ban cannot do, the lock and lost connections, the result to look at for a private room); `doco/relay-protocol.md` (the frames, the reasons, limits, security, and "Future extensions", whose sketch of `KICK` and a secret in `CREATE_ROOM_EXT` this replaces); `relay/README.md` (`-ban-file`, addresses in the log, `-trust-forwarded-for` and Docker); `README.md`; `doco/README.md`. New counters in `/stats`: `members_removed`, `bans_made`, `bans_refused`, `joins_refused_banned`, `joins_refused_locked`, `joins_refused_password`.

## Order of work

Three parts, each complete with its tests, so that the review is not of everything at once:

1. The frames, remove, ban and close; being removed; direct paths.
2. Lock and password; the room page.
3. The operator's list.

## Out of scope

Rejoin after a lost connection (a brief of its own; it must honour removal, bans and lock), handing the host's role on, other members' votes, muting, names, bans that outlive the room but are the host's, hiding the code of a room that has become known (a new room does that).

## Acceptance

- A removed player is out, knows why, and is known to be out by the others within 2 s, in both browsers and over every transport.
- A banned player cannot come back from the same address; nobody else is removed by a ban, and the host is told when others share the address.
- No player's address is in any frame, API, page or log, but for the log line with `-ban-file`.
- Nothing changes for a room whose host uses none of it.
- All seven CI jobs green.

## Outcome

### Part 1

*Written by the implementer, 2 Jan 2027, before review.* The frames, remove, ban and close, being removed, and direct paths. Lock, password, the room page's flags and the operator's list are not built; ops 2 and 3, reason 13 and result constants 2 and 3 are only reserved.

**What landed**

- Relay: `relay/host.go` (the frame, the bans, removal), the checks on joining in `hub.go`, `expel` for both stream transports, the five counters. `locked` is a field of the room, set by close.
- Client: `src/host.c` (the queue), `src/relay_client.c`, `vnet_remove_member()`, `vnet_clear_bans()`, `vnet_close_room()`, `vnet_next_host_result()`, `VNET_EREMOVED`, `VNET_EBANNED`, `VNET_ELOCKED`, `VNET_LEFT_REMOVED`. Direct paths to members that have gone are closed (`vnet__direct_gone()`).
- Tests: `relay/host_test.go`, `tests/test_host.cpp`, cases in `test_direct.cpp`, `test_members.cpp` and `test_relay_integration.cpp`, `tests/browser/host_browser.test.js`; `relay_peer --remove N[:MS]`, `--ban N[:MS]`, `--close MS`.

**Deviations and choices the design left open**

- **A relay that has answered once is asked until it answers.** `UNSUPPORTED` after five tries is only for one that never has: a relay that has answered knows the frame.
- **A removed UDP member is remembered for a minute.** Its frames are answered with the reason for three seconds from the first one on, so that a quiet client (it sends every 5 s) hears it too, and then with `NO_SESSION`.
- A room that is closed is left off the page altogether. Part 2 decides what a merely locked one shows.
- The client takes `ERROR(REMOVED, BANNED, CLOSED)` also while it is still checking the datagram size, so that the fallback does not join again.
- When the connection has failed before the room is entered, only `ERROR` frames are looked at, so that the fallback works as before.
- "Others in the room have that address" does not count the host: its own address is never banned.
- **A new page now asks an older relay for the list when its direct paths are on:** five queries, then one every 30 s, which a relay up to 0.8.0 counts as `malformed`. `direct_browser.test.js` expected three unknown frames from each page on a 0.7.0 relay; it now expects exactly eight.
- `direct.c`'s `former` flag is gone: a path that stands when its member has gone is now closed. Two native tests that counted the queries, one that timed the next timer, and `TheNextOwnerOfAnAddressInheritsNothing` say what is now so.

**Results (Linux)**

- 529 ctest cases with gcc (warnings as errors), under ASan and UBSan, and with clang; the IPv6 loopback one skipped (no `::1` here). MinGW and aarch64 cross builds without warnings (nothing run under Wine).
- `go vet`, `go test -race`, the four fuzz targets 20 s each.
- All of `scripts/test-browser.sh` with Chromium and Firefox, in more than one run: a run stopped at the count in `direct_browser.test.js` above, and one at a page error in Firefox's `rooms_browser.test.js` ("connection ... interrupted while the page was loading", in the case of a client that times out), which passed twice when run again. `scripts/test-lan-direct.sh` with Chromium.
- The main rules of the relay and the client were taken out one at a time, and a test failed for each; in the browser the same for closing the direct path, and with 0.9.0 pages without their fix.

**Review fixes** (2 Jan 2027). An independent review found the part ready after fixes. Each of these has a test that fails without it.

- A modified client that left within three seconds of setting a direct path up kept it: such a path, with nobody at the address in the list, is now closed once it is three seconds old. The second review got round the first version of this, also as a removed player, with an attempt that the list overtakes: "nobody there" now holds for whatever begins later, too.
- A list naming one address twice as removed closed the path of whoever had it at every later list.
- Leaving ahead of a ban dodged it: the latest eight departures are now banned all the same, and an older one is answered with result 6, `VNET_HOST_BAN_GONE`.
- A removed 0.9.0 player over UDP waited 15 s and "timed out": the reason is given for three seconds from its next frame on, then `NO_SESSION`. Checked with `relay_peer` built from `d86e97c`.
- A stall of five seconds switched the host's controls off for good: any later `HOST_ACK` takes that back.
- The tests for the macOS build no longer use the allocation counter outside Linux.
- Tests that passed without the code they were for now fail without it.

After them: 539 ctest cases with gcc and 538 (without the Go one) under ASan and UBSan, `go vet`, `go test -race`, and the host, members, connection details and direct-path browser tests with Chromium and Firefox. The Firefox page error in `rooms_browser.test.js` did not come back in 20 runs of that case, neither before this brief (`04e3b37`) nor with it; the test is as it was.

**Open**

- `scripts/test-browser.sh` builds the 0.9.0 pages from `d86e97c`, on `fixes-0.9.0`: that commit has to be on the server. Change it to the tag once there is one.

### Part 2

*Written by the implementer, 2 Jan 2027, before review.* Lock, room password, and `"locked"` and `"password"` on the room page.

**What landed**

- Relay: `relay/password.go` (keeping, comparing and limiting), ops 2 and 3, reason 13, the password field of `JOIN_ROOM` on all three transports, the counter `joins_refused_password`. The room page's flags are in the server's template: the page has no script.
- Client: `vnet_config.password`, `vnet_lock_room()`, `vnet_set_password()`, `VNET_EPASSWORD`. `examples/relay_peer` has `--password`, `--lock` and `--unlock`; with `--password` its creator prints the code only when the relay has the password.

**Where the design did not say**

- **A closed room is kept apart from a locked one.** Lock on it is done, unlock is refused (relay result 2, `VNET_HOST_REFUSED`), and it stays off the page.
- **A repeated wrong password is recognised by the password itself,** not by the nonce: the last wrong one of each address is kept. That covers a repeated UDP request and also the try over WebSocket after WebTransport, which has a new nonce.
- A guess is charged to the address and, over IPv6, to its /48 (added after review: /64s are free to somebody with a /48). A room keeps 256 of each, in tables of their own; with more, the one with the most tries left is forgotten. That bounds the memory, at a price: **somebody with more than 256 IPv4 addresses gets past "ten, then one every 10 s"** and is held only by the handshake limit (20 a second per address), and somebody with several /48s has the allowance of each. Refusing newcomers instead would let them keep everybody out.
- `vnet_status().listing` of a room whose password failed is `UNSUPPORTED`, not `PENDING` for ever. The listing goes out once a password operation is done after all (a late answer, or the game setting or removing one).
- Only a password of `vnet_config` holds the listing back, not one set in a running room.
- `vnet_config.password` is ignored by backends without rooms, as `members` is; its length is checked for relay backends.

### Part 3

*Written by the implementer, 2 Jan 2027, before review.* The operator's list, `-ban-file`.

**What landed**

- `relay/banfile.go`: the format, reading, reloading and removing; `banwatch_test.go` for the hung read. The check is the first thing in `handshake()`, and costs a map lookup for each prefix length in the list.
- Tests: `relay/banfile_test.go`, with a fuzz target for the parser (`FuzzBanList`). The client needed nothing new.

**Where the design did not say**

- **An entry is literal:** a single IPv6 address is that address, not its /64. A prefix with bits set behind its length is accepted and masked. A mapped prefix shorter than /96 is refused. The file may have 1 MiB.
- **A change is found by the content,** which is read and compared every 10 s, not by time and size: nothing is missed, and a megabyte at most is read. A change to a file written less than 2 s ago waits for it to be at rest, as it may be half done, but no longer than 30 s.
- A fault in a later reading is logged once for each different content or error, and the old list stays; so too for a file that has gone.
- The members removed are counted in `members_removed`, refusals in `joins_refused_banned`: no counters of their own.
- What the ban file has to say, and the hosts' bans, are logged without `-v` (`Config.Notef`).
- A member does not move to a listed address over UDP: what comes from there is dropped, so the member times out unless it returns (added after review).
- The file is read on a goroutine of its own, which neither the sweep nor `Close` waits for: a file system that hangs stops only the reading.
- A host's ban is logged only if it adds an address to its room, and one allowance for the whole relay (100 lines, then one every 10 s) bounds the lines. A flood can so hide bans; the next line says how many were not logged.

