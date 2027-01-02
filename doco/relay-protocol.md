# vnet relay protocol, version 1

The relay puts clients into **rooms** and forwards datagrams between the members of a room. This document is the wire format. The server is `relay/` (Go), the client is `src/relay_client.c` (C), and the browser transports are `src/relay_ws.c` (WebSocket) and `src/relay_wt.c` (WebTransport). Keep them in step; the constants are in `relay/protocol.go` and `src/relay_proto.h`.

- [Overview](#overview)
- [Frames](#frames)
- [Handshake and idempotent retries](#handshake-and-idempotent-retries)
- [WebTransport](#webtransport)
- [Rooms and virtual addresses](#rooms-and-virtual-addresses)
- [Room listing](#room-listing)
- [STUN servers](#stun-servers)
- [Members](#members)
- [The host's controls](#the-hosts-controls)
- [Sessions, keepalive and timeouts](#sessions-keepalive-and-timeouts)
- [Limits](#limits)
- [Security properties](#security-properties)
- [Errors](#errors)
- [Client guidance](#client-guidance)
- [Versioning](#versioning)

## Overview

- One protocol, three transports. All carry **whole frames**; a frame never spans datagrams or WebSocket messages.
  - **UDP:** one frame per datagram, to the relay's UDP port. Unreliable, so the client retries the handshake, and every frame after the handshake carries the session **token**.
  - **WebSocket:** one frame per **binary** message on `/vnet`. Reliable and ordered, so no retries, no padding and no token (the connection is the identity). Text messages are not part of the protocol.
  - **WebTransport** (HTTP/3 over QUIC, `CONNECT` to `/vnet`): control frames on one reliable bidirectional stream, each with a 2-byte length; `DATA` as unreliable QUIC datagrams. No retries, no padding and no token (the encrypted QUIC connection is the identity). See [WebTransport](#webtransport).
- All integers are **big-endian**. A frame is a 1-byte type followed by its fields.
- The relay hands each member a virtual IPv4 address `10.0.0.N` and forwards `DATA` between addresses **of the same room**. Nothing else is ever a destination: the relay is not a proxy.
- vnet carries unreliable datagrams only (D7). The relay does not retransmit, order or acknowledge anything. Over WebSocket, TCP happens to deliver in order; a game must not rely on that.

## Frames

`token` is 16 bytes, `nonce` 8 bytes, `code` 6 ASCII bytes, `vaddr` 4 bytes (`10 0 0 N`). `ver` is the protocol version, currently **1**.

### Client to relay

The WebTransport layouts are the WebSocket ones (no token); `CREATE_ROOM`, `JOIN_ROOM`, `LEAVE`, `KEEPALIVE`, `STUN_QUERY`, `MEMBERS_QUERY`, `HOST` and the [room listing](#room-listing) frames go on the control stream and `DATA` in a datagram.

| Type | Name | UDP layout | WebSocket / WebTransport layout |
|---|---|---|---|
| `0x01` | `CREATE_ROOM` | `01 ver nonce[8] cookie[16]` + zero padding to **at least 64 bytes** | `01 ver nonce[8]` |
| `0x02` | `JOIN_ROOM` | `02 ver nonce[8] code[6] cookie[16] pwlen pw[pwlen]` + zero padding to **at least 64 bytes** | `02 ver nonce[8] code[6] pwlen pw[pwlen]` |
| `0x03` | `LEAVE` | `03 token[16]` | `03` (the relay then closes the connection) |
| `0x04` | `KEEPALIVE` | `04 token[16]` | `04` |
| `0x06` | `PATH_RESPONSE` | `06 token[16] cookie[8]` | (not used) |
| `0x08` | `LISTING` | `08 token[16] rev[2] flags max_players game_len game[game_len]` | the same without the token |
| `0x09` | `ROOM_INFO` | `09 token[16] rev[2] len[2] text[len]` | the same without the token |
| `0x0A` | `ROOM_LINK` | `0A token[16] rev[2] len[2] url[len]` | the same without the token |
| `0x0B` | `STUN_QUERY` | `0B token[16]` | `0B` (see [STUN servers](#stun-servers)) |
| `0x0C` | `MEMBERS_QUERY` | `0C token[16] rev[2]` | `0C rev[2]` (see [Members](#members)) |
| `0x0D` | `HOST` | `0D token[16] seq[2] op args` | `0D seq[2] op args` (see [The host's controls](#the-hosts-controls)) |
| `0x10` | `DATA` | `10 token[16] dst_vaddr[4] dst_port[2] src_port[2] payload` | `10 dst_vaddr[4] dst_port[2] src_port[2] payload` |

- `payload` is 0 to **1100 bytes** (`VNET_MAX_DATAGRAM`). The largest frame in either direction is therefore 1125 bytes (UDP `DATA`). Longer payloads are dropped, never truncated.
- Padding is zero bytes after the fields and is ignored. A UDP `CREATE_ROOM`/`JOIN_ROOM` shorter than 64 bytes is **dropped without a reply** (see [Security properties](#security-properties)). Trailing bytes beyond the fields are padding, not an error.
- `pwlen pw` is the room's [password](#the-hosts-controls), 1 to 24 bytes, since vnet 0.10.0. A join without one sends `pwlen` 0 or, on a WebSocket or WebTransport, nothing at all; a `pwlen` above 24 or longer than what follows counts as none. Older relays ignore the field, as they ignore padding. This is the one use ever made of it: see [Versioning](#versioning).
- Room codes are matched case-insensitively (the relay upper-cases them).

### Relay to client

| Type | Name | Layout |
|---|---|---|
| `0x81` | `ROOM` | `81 ver nonce[8] vaddr[4] token[16] code[6] max_members keepalive_s` (38 bytes) |
| `0x82` | `ERROR` | `82 ver nonce[8] reason` (11 bytes) |
| `0x04` | `KEEPALIVE` | `04` (the answer to a `KEEPALIVE`) |
| `0x05` | `PATH_CHALLENGE` | `05 cookie[8]` (UDP only; see [Where the relay sends](#where-the-relay-sends-address-validation)) |
| `0x07` | `RETRY` | `07 ver nonce[8] cookie[16]` (UDP only, 26 bytes; the stateless retry, see [Handshake](#handshake-and-idempotent-retries)) |
| `0x10` | `DATA` | `10 src_vaddr[4] dst_port[2] src_port[2] payload` |
| `0x83` | `LISTING_ACK` | `83 rev[2] which result` (see [Room listing](#room-listing)) |
| `0x84` | `STUN_SERVERS` | `84 n entry*n` (see [STUN servers](#stun-servers)) |
| `0x85` | `MEMBERS` | `85 rev[2] n[2] entry*n` (see [Members](#members)) |
| `0x86` | `HOST_ACK` | `86 seq[2] result` (see [The host's controls](#the-hosts-controls)) |

- `ROOM` answers `CREATE_ROOM` and `JOIN_ROOM`. `nonce` echoes the request; `vaddr` is the member's address; `token` is the session token (WebSocket clients may ignore it); `code` is the room code; `max_members` is the room's member cap; `keepalive_s` is the interval the relay suggests for `KEEPALIVE` frames.
- `RETRY` answers a UDP `CREATE_ROOM`/`JOIN_ROOM` that carries no valid cookie. The relay keeps **no state** for it.
- `ERROR` carries the nonce of the request it answers. Errors that are not about a request (`NO_SESSION`, `CLOSED`, `TIMEOUT` on an established session) carry the session's nonce, or all zeros if the relay does not know the session.
- `DATA` has the same layout in both directions, with the address field meaning **destination** when a client sends it and **source** when the relay delivers it. The relay fills in the source from the sender's membership; a client cannot choose it. `src_port` and `dst_port` are opaque to the relay: they are the game's vnet ports, carried so that the receiving vnet context can hand the datagram to the right local socket.
- Clients **ignore frame types they do not know** (forward compatibility).

## Handshake and idempotent retries

The source address of a UDP datagram can be forged, so over UDP the relay creates nothing for a source until that source has shown it can receive at its address. This is a stateless retry, as QUIC does it:

1. The client picks a random 8-byte **nonce** once and sends `CREATE_ROOM` (to make a room) or `JOIN_ROOM` (to enter one) with an all-zero `cookie`.
2. **UDP only:** the relay answers `RETRY(nonce, cookie)` and forgets the request: no session, no room, no budget used, nothing stored. The cookie is an HMAC (key: a random secret that never leaves the relay and changes at each start) over the source address and port, the nonce and a 16-second time bucket; the current and the previous bucket are accepted. `RETRY` is 26 bytes, always smaller than the (at least 64-byte) request, and counts against the sender's reply budget like any answer to an unproven source.
3. The client repeats **the same request, nonce included, with the cookie filled in**. Only now does the relay apply its limits and create state; the session's address is the source of this request, which has just been proved. A cookie cannot be moved to another address, port or nonce, and expires; one that is missing, wrong or expired just draws a fresh `RETRY`. (The client keeps repeating until it gets an answer, so a lost `RETRY`, request or reply costs one retransmission.)
4. The relay answers `ROOM` or `ERROR`. Over UDP either datagram can be lost, so the client **repeats the identical request (with the cookie)** until it gets an answer. The nonce is an idempotency key:
   - a repeat of a request that already succeeded, **from the session's own address**, returns the same `ROOM` (same token, same address) and creates nothing, so a retry never makes a second room or a second member;
   - a repeat from **any other address** gets `ERROR(NONCE_REUSED)`, whatever its cookie: the ROOM, and with it the token, goes only to the address that was proved when the session was created (a client whose ROOM was lost *and* whose NAT mapping changed in the same moment has to start again with a new nonce);
   - a nonce that was used for a *different* request (CREATE vs JOIN, or another code) gets `ERROR(NONCE_REUSED)`;
   - when a session ends, its nonce is remembered for 60 s (`NonceTTL`) so that a late, reordered duplicate of the handshake gets `ERROR(CLOSED)` instead of resurrecting a room.
5. The vnet client sends the first request at once, answers a `RETRY` immediately, retransmits after 250 ms, 500 ms more, then every 1000 ms, and gives up (`VNET_ETIMEDOUT`) after `relay_timeout_ms` (default 10 s).
6. **Over WebSocket** the TCP handshake already proved the address: there is no cookie field and no `RETRY`; the handshake is sent once, when the connection opens. Repeating the same request on the same connection returns the same `ROOM`; a different request on a connection that already has a session gets `ERROR(ALREADY_IN_ROOM)`; the same nonce on another connection gets `ERROR(NONCE_REUSED)`.
7. A WebSocket connection must send `CREATE_ROOM` or `JOIN_ROOM` within 10 s (`HandshakeTimeout`) and as its first frame; anything else gets `ERROR(MALFORMED)` and the connection is closed. A browser cannot tell why a WebSocket failed to open (relay down, or HTTP 503 because this address has too many sockets pending right now), so the vnet browser backend retries a failed open five times over about 4 s before reporting `VNET_ECONNREFUSED`.

`ERROR` answers over WebSocket leave the connection open (except as above), so a client may try another code. Failed attempts count against the per-source handshake limit.

## WebTransport

WebTransport gives a browser what WebSocket cannot: **unreliable datagrams** that are not held up behind a lost packet. The relay serves it over HTTP/3 on a UDP port of its own (`-wt`), with a TLS certificate (production) or a development certificate that the page pins by hash. A session is the HTTP/3 extended `CONNECT` request for `https://host:port/vnet` (path `/vnet`, as for WebSocket).

**Carriage of the frames**

- **Control stream.** The client opens **one** bidirectional stream and sends `CREATE_ROOM` or `JOIN_ROOM` on it as its first bytes; the relay answers on the same stream. Every control frame (client to relay: `CREATE_ROOM`, `JOIN_ROOM`, `LEAVE`, `KEEPALIVE`, `LISTING`, `ROOM_INFO`, `ROOM_LINK`, `STUN_QUERY`, `MEMBERS_QUERY`; relay to client: `ROOM`, `ERROR`, `KEEPALIVE`, `LISTING_ACK`, `STUN_SERVERS`, `MEMBERS`) is written as
  `length[2] frame[length]`, big endian. `length` is 1 to **64**, with two exceptions from a client that has entered a room: `ROOM_INFO` may be up to **512** and `ROOM_LINK` up to **1029**. Everything the relay sends is at most 64, except [`MEMBERS`](#members), which may be up to **1049** and is sent only to a client that has asked for it. Anything else (zero, or too long for its type) is a framing error that cannot be recovered on a byte stream: the relay answers `ERROR(MALFORMED)` and closes the session. A stream that ends or is reset ends the session. The frames themselves are exactly the WebSocket ones (no token, no padding, no cookie; the QUIC handshake, with Retry, has already proved the address).
- **Datagrams.** `DATA` is one frame per QUIC datagram, in the WebSocket layout (`10 dst_vaddr[4] dst_port[2] src_port[2] payload` to the relay; `10 src_vaddr[4] dst_port[2] src_port[2] payload` from it). A datagram is at most 9 + 1100 = **1109 bytes**. A datagram that is not `DATA` (a control frame, an empty one, an unknown type) is counted as malformed and ignored: **a handshake in a datagram does nothing**. `DATA` on the control stream is likewise ignored (in a room) or a protocol error (before one). Datagrams that arrive before the session has entered a room are dropped (`wt_early_datagrams`).
- **Surplus streams.** The relay reads no stream other than the control stream. A second bidirectional stream and any unidirectional stream the client opens (other than HTTP/3's own) are reset at once; more than 16 of them close the session. QUIC stream limits are 4 bidirectional (the `CONNECT` stream, the control stream, margin) and 8 unidirectional.
- **One session per QUIC connection.** A second `CONNECT` on the same connection gets HTTP 429.
- **Handshake** as for WebSocket: idempotent by nonce (a repeat on the same connection returns the same `ROOM`; the same nonce on another connection gets `ERROR(NONCE_REUSED)`; a different request in a room gets `ERROR(ALREADY_IN_ROOM)`). The first control frame must arrive within `HandshakeTimeout` (10 s) of the connection being accepted, or the connection is closed.
- **Token.** `ROOM` carries a token as on every transport, but a WebTransport session is identified by its connection: **the token is no credential**. `DATA`, `KEEPALIVE`, `LEAVE` or a path response bearing a WebTransport (or WebSocket) session's token over UDP gets `ERROR(NO_SESSION)`.
- **Liveness.** The relay sends QUIC keep-alives (`PingInterval`, 5 s) and sets QUIC's idle timeout to `SessionTimeout` (15 s): a client whose QUIC stack stops answering (closed laptop, pulled cable) loses its connection, and with it its membership, within about that long. While the connection is up the member is alive, whether or not the page sends anything, as with WebSocket pings; a hidden browser tab whose timers are throttled keeps its session. The sweeper's frame-based session timeout therefore does not apply to WebTransport members. The client's `KEEPALIVE` is still answered with `KEEPALIVE`, and the client treats three silent keepalive intervals as a lost session.
- **Writes.** The relay writes the control stream from one goroutine (and from `reject`, under the same lock) and sends datagrams from another, from a queue bounded in frames (512) and bytes (64 KiB): a client that cannot keep up loses datagrams (`wt_datagram_drops`); one whose control stream backs up by more than 32 frames is closed (`wt_ctl_overflow`). A datagram larger than the connection can carry is dropped and counted, not fatal. Datagrams **from** the client are read by one goroutine that only drains quic-go's receive queue into a queue of the relay's own (512 datagrams or 512 KiB) and forwarded by another; what does not fit is dropped and counted (`wt_rx_queue_drops`). The relay uses quic-go with its two receive queues raised from 32 and 128 to 1024 (`relay/third_party/quic-go`; see `relay/README.md`): upstream drops a datagram silently when they are full.

**Browsers do not promise 1109 bytes.** `datagrams.maxDatagramSize` is a conservative bound: Chromium 153 reports **1024** while delivering datagrams of at least 1109 bytes in both directions. The vnet client therefore treats a reported size below 1109 as "unknown" and **probes** (see [Client guidance](#client-guidance)); it does not trust the number and does not refuse on it.

**Why one successful probe is enough.** The probe proves what the two endpoints and the browser will carry: the browser's own datagram limit, the relay's `max_datagram_frame_size`, and the connection's current packet size. It need not be repeated or re-run because the path cannot get *smaller than a full frame* afterwards: QUIC requires every path to carry UDP datagrams of at least **1200 bytes** (RFC 9000, section 14: a client's Initial packets are padded to 1200 bytes and the handshake cannot complete over a path that drops them; the packet size may never fall below that floor), and a full `DATA` frame needs far less than that in one packet: 1109 bytes of frame plus the DATAGRAM frame header (1 to 3 bytes), the short packet header (1 byte, the connection ID, at most 4 bytes of packet number) and the 16-byte AEAD tag, about 1140 bytes in all. So any path that completed the QUIC handshake carries a probe-sized datagram, and the one thing that can still differ, the limits on the endpoints, is what the probe measured. (PMTU discovery can only *raise* the size; datagrams larger than the current size are rejected by the sender rather than fragmented, which is why the relay counts them as dropped, not fatal.)

**A spurious failure is possible under very heavy loss.** The probe is unreliable like everything it protects: if every one of its repeats in 1.5 s is lost (six sends at 250 ms; a path losing, say, most packets), the client concludes that full-size datagrams do not fit. With `VNET_BACKEND_RELAY_AUTO` that only means the WebSocket is used, which is the right choice on such a path anyway. With the explicit `VNET_BACKEND_RELAY_WT` it is reported as `VNET_EMSGSIZE` (FAILED), so a game that insists on WebTransport should treat that error as "try again, or use `RELAY_AUTO`".

**Certificates.** Production: a certificate for the relay's host name, from a public CA (`-wt-cert`, `-wt-key`). Development: `-dev-cert` makes a 13-day ECDSA P-256 certificate and prints its SHA-256; the page passes it as `serverCertificateHashes`. Browsers accept a certificate by hash only if it is X.509v3, valid now, has a validity period of **less than two weeks**, and does not use an RSA key.

## Rooms and virtual addresses

- A room is created by `CREATE_ROOM` and lives until its last member is gone, or until it has carried no `DATA` for `RoomIdleTimeout` (default 30 min; keepalives do not count).
- The room code is 6 symbols from `ABCDEFGHJKLMNPQRSTUVWXYZ23456789` (A-Z without `I` and `O`, plus `2`-`9`: no `0/O` or `1/I` look-alikes), drawn from a CSPRNG. 30 bits, so codes are not secret: anyone with a code can join while the room has space. Rooms are not authenticated (out of scope).
- **The creator is always `10.0.0.1`.** Games may treat "host = `10.0.0.1`" as a convention (Bit Riot brief 12 does). vnet resolves `"room-host:PORT"` to `10.0.0.1:PORT`.
- Joiners get the **lowest free address from `10.0.0.2` up to `10.0.0.<max_members>`**, so addresses never exceed the member cap. The address of a member that the [host removed](#the-hosts-controls) is taken only when no other is free. An address is stable for the member's whole lifetime in the room; a member that leaves frees its address for the next joiner.
- `10.0.0.1` is **never reissued** while the room exists, even after the creator has left (the room stays open for the others, with one slot fewer). There is no host migration; rejoining as the host is not possible.
- A late datagram meant for a member that has left can reach whoever later gets that address. Games that care should put their own session id in their packets.
- A member may send to its own address; the relay delivers it back. A destination that is not a current member of the sender's room (an address that is free, outside `10.0.0.0/24`, or a member of another room) is dropped and counted (`unroutable`).
- Member cap: 8 by default, `2`-`253` configurable (`-max-members`). One cap for the whole relay.
- **Reserved addresses: `10.0.0.254` and `10.0.0.255` are never a player.** They are set aside for a future relay-side pseudo-member (`.254`: for example the gateway to a native server, see [Future extensions](#future-extensions)) and for broadcast (`.255`). A client must not treat a datagram from either as a player's, and must not use either as a player address. The relay enforces it: `-max-members` is at most 253, so `.254` is never handed to a joiner (before vnet 0.4.0 it accepted 254).

## Room listing

A room's creator can have it shown on the relay's public web page ([brief 17](17-room-list.md)). **A listed room is public**: whoever sees the page can join. Nothing is listed unless the client asks, and the relay stores and shows nothing unless its operator turned the page on (`-rooms`).

**Three frames, one revision.** `rev` numbers a description of the room, starting anywhere and counting up (compared as a 16-bit serial number, so it may wrap).

- `LISTING` announces revision `rev`. `flags`: bit 0 listed, bit 1 the creator is not playing (a dedicated server, not counted), bit 2 a `ROOM_INFO` follows, bit 3 a `ROOM_LINK` follows; the other bits are ignored. `max_players` is the game's own limit, 0 for none shown. `game` is 1 to **32 bytes** of printable ASCII, not only spaces. To take the room off the page send `flags`, `max_players` and `game_len` all 0.
- `ROOM_INFO` carries the line of text: 1 to 400 bytes of valid UTF-8, at most **100 code points**, without controls (C0, DEL, C1), line or paragraph separators or characters that change the direction of text (`U+061C`, `U+200E`, `U+200F`, `U+2028` to `U+202E`, `U+2066` to `U+2069`).
- `ROOM_LINK` carries the join link's template, 1 to **1024 bytes** (below).

`ROOM_INFO` and `ROOM_LINK` count only with the `rev` of the `LISTING` that announced them; any other is ignored without an answer. A frame is never split: the longest, `ROOM_LINK` over UDP, is 1045 bytes, below the 1125 of a full `DATA`.

**Answers.** `LISTING_ACK` names the frame type it answers in `which` (`0x08`, `0x09`, `0x0A`). `result` is **0** done, **1** refused (the content breaks a rule; nothing changed, except that a refused link leaves the room without one), **2** off (the operator has turned the page, or the text, off, or allows no link to that site).

- A repeat of the current `rev`, or of a part already applied, is answered again with the same result and changes nothing, so a lost answer is made good by sending again. An older `rev` is ignored.
- Only the creator (`10.0.0.1`) is listened to. The same frames from another member are ignored, and over UDP they need that member's own token from its own address, as `DATA` does.
- Without `-rooms` every one of them is answered with result 2. A relay older than these frames ignores them.
- Changes (new revisions) are limited to one every 2 s with a burst of 5 per room. One too many is not answered, so the client's repeat carries it later. The frames also count against the member's packet and byte rates.
- A part that a new revision announces again keeps its old value on the page until the new one arrives.
- The listing goes when the creator leaves or times out, although the room itself may live on. The frames do not keep an idle room open.

**The join link.** The template is where a browser joins the room, with `{code}` where the room code goes, and whatever else that page needs (a game's mod files, say). The relay writes the code in and otherwise passes it on byte for byte: it does not decode, reorder or interpret parameters. It is checked as text:

- printable ASCII `0x21` to `0x7E` without `"` `<` `>` `\` `^` `` ` `` `|`, and no braces other than one `{code}`;
- `http://` or `https://`, then a host and port without `@`, ending at the first `/`, `?` or `#`; `{code}` comes after them;
- scheme, host and port must be one of the operator's `-rooms-link-sites` (the host in any case, a default port may be left out, an IPv6 address written any way; the page has its short form). None configured means no links.

**The page.** `GET /rooms` is an HTML page without scripts that reloads itself every 10 s; `GET /rooms.json` is the same as data, for any origin (`Access-Control-Allow-Origin: *`). `?game=NAME` keeps one game (any case; a value that no game name could be keeps none). Rooms with the most players come first, then the newest; at most 500 are shown. The finished answers are kept for 2 s (all rooms, and each game that has one), and writing one is given up after 10 s.

```json
{"rooms":[{"code":"K7M2QX","game":"Doom","players":2,"max_players":4,"full":false,
           "info":"MAP01 co-op","join_url":"https://play.example.org/doom/?file=a.wad&join=K7M2QX","age_s":73,
           "locked":false,"password":false}]}
```

`players` is counted by the relay (without a creator that is not playing). `full` means no free address, or `players` has reached `max_players`; a full room has no `join_url`. `locked` and `password` ([the host's controls](#the-hosts-controls)) are always there; a locked room has no `join_url`, one with a password keeps it, and the link never holds the password. A closed room is not listed. `max_players`, `info` and `join_url` are left out when there are none; `age_s` is the room's age. Each address may ask 5 times a second (burst 20), then gets HTTP 429. Without `-rooms` both paths are 404. `/stats` has `rooms_listed`, `listing_changes`, `listing_refused`, `listing_rate_limited` and `rooms_page_refused`.

## STUN servers

A [direct path](#peer-control-messages) needs addresses to try, and a browser learns its own from a STUN server. A relay can be one (`-stun`), and it can be one inside the operator's network, where a browser behind it learns its LAN address ([brief 18](18-lan-stun.md)). A member asks what the relay has:

- `STUN_QUERY` has no fields. The relay answers every query of a member with `STUN_SERVERS`, with `n` = 0 if it has nothing to tell; it never sends the frame unasked. Queries count against the member's ordinary limits.
- `STUN_SERVERS` is `84 n entry*n` with `n` from 0 to **3**. An `entry` is `kind port[2] addr`: `port` is not 0, and `kind` is **0** "the host name in the URL you reached me by" (no `addr`), **4** an IPv4 address (4 bytes) or **6** an IPv6 address (16 bytes). The frame is at most 59 bytes, so it fits the 64 that every client takes on the WebTransport control stream.
- The relay sends kind 0 whenever its STUN server is on, and the addresses the operator named with `-stun-lan` (at most two) only to members that `-stun-lan-for` covers, by the address the relay sees them under.
- A client checks the whole frame (`n`, kinds, lengths, ports) and ignores it if anything is wrong. It builds the `stun:` URLs itself; no text from the relay is used.

The STUN server is a UDP port of its own and speaks STUN, not this protocol: it answers a Binding request (RFC 8489) with a Binding success that carries `XOR-MAPPED-ADDRESS` and nothing else, and drops everything else in silence.

## Members

A member that wants to know who is in its room asks the relay (since vnet 0.9.0). Nothing is sent to a client that does not ask. A client with [direct paths](#peer-control-messages) on asks for its own use, to close the path to a member that has gone (vnet 0.10.0).

- `MEMBERS_QUERY` is `0C token[16] rev[2]` over UDP and `0C rev[2]` on a WebSocket or the WebTransport control stream. `rev` is the newest revision the client has, 0 for none. It asks, and it acknowledges. Bytes after it are ignored.
- `MEMBERS` is `85 rev[2] n[2] entry*n`, the same over every transport. `rev` is the revision of the list, never 0. An `entry` is `octet how id[2]`: the member `10.0.0.octet`, and `how` **0** it is here, **1** it left (`LEAVE`), **2** its connection closed, **3** the relay heard nothing from it, **4** the host removed it. Later relays may have other values: to a client that does not know one it means gone, for a reason unknown.

**It is the list that is sent, never the change**, so a lost frame is made good by any later one, and there is no history to replay. `n` covers every member that is here, the one asking included, by ascending address, and after them the **latest eight** departures of the room, newest first. With 253 members that is 261 entries and 1049 bytes, below a full `DATA`.

**The id** is given to a member when it enters: 16 bits, counted up per room from 1, never 0 (it skips 0 when it wraps). Address and id together name one stay in the room; the same address with another id is another player.

**When the relay sends it:**

- From the first query on the member is subscribed for the rest of its session. A query whose `rev` is not the current one is answered with the list; one that is current is only an acknowledgement.
- When somebody comes or goes the room's revision goes up and every subscribed member is sent the list: at once if the room's last such round was a second or more ago, else with the next sweep (once a second). A storm of joins so costs about one round a second.
- The sweep sends the list again to a subscribed member that has not acknowledged the current revision, at most five times per revision. After that only a query brings it.

A query counts against the member's ordinary [limits](#limits). Over UDP it is taken like `DATA`: it needs the token, and the list goes to the member's proven address only (a query with a member's token from another address also draws a `PATH_CHALLENGE` there). `/stats` counts the lists sent (`members_sent`). An older relay ignores the query, which is no error.

**Losing a member, and what `how` says.**

| What happens | When it is taken out | `how` |
|---|---|---|
| it sends `LEAVE` | at once | 1, left |
| its WebSocket or QUIC connection is closed (a closed or crashed page) | at once | 2, closed |
| the relay closes the connection for a protocol error (an unusable frame, a bad control frame length, too many streams) | at once | 2, closed |
| a write to it takes too long (WebSocket, or the WebTransport control stream: 5 s), its control queue overflows (32 frames), or TCP or QUIC gives the connection up | then | 3, timed out |
| the host removes it, or closes the room | at once | 4, removed |
| nothing is heard from it: a pulled cable, lost Wi-Fi, a killed program | after the [timeout](#sessions-keepalive-and-timeouts): 15 s, over WebTransport 15 to 20 s (QUIC counts from the last exchange or keep-alive) | 3, timed out |

Over WebTransport a browser that is closed or killed as a whole sends nothing: the member is lost as a silent one is, after about 18 to 20 s.

**The client** asks as soon as it is in the room, again after a second, five times in all, and then every 30 s, reporting that the relay does not support it until there is an answer. It answers each list of a newer revision (16-bit serial numbers) with a query naming it, also when the revision is the one it has (that acknowledgement was lost), and ignores an older one, which was overtaken on the way. Older lists on both sides of one of its 30 s queries are the exception: it has then fallen more than 32768 revisions behind, and takes the list. With a list in hand it still asks every 30 s, so that a change whose every copy was lost does not stay unknown. A list is checked whole before any of it is used: its length, `n` (at most 261), octets 1 to 253, no address twice among those here, no id 0, and the client's own address among those here.

## The host's controls

The room's creator, `10.0.0.1`, decides who is in it (since vnet 0.10.0; [brief 21](21-host-controls.md)). No other member can, and nobody takes it over when the creator has gone.

- `HOST` is `0D token[16] seq[2] op args` over UDP and `0D seq[2] op args` on a WebSocket or the WebTransport control stream.
- `HOST_ACK` is `86 seq[2] result`, over every transport.

| `op` | | `args` |
|---|---|---|
| 1 | remove | `octet id[2] flags`: flags bit 0, ban its address too; other bits are ignored |
| 2 | lock or open the room | `1` locked, `0` open |
| 3 | set or take away the password | `len bytes[len]`: 1 to 24 bytes, `len` 0 for none |
| 4 | lift every ban | none |
| 5 | close the room | none |

| `result` | |
|---|---|
| 0 | done |
| 1 | refused: the sender is not the creator |
| 2 | refused: the frame makes no sense (an unknown `op`, a wrong length or value, removing oneself), or opening a closed room |
| 3 | removed and banned, and others in the room have that address |
| 4 | removed, not banned: it is the host's own address |
| 5 | removed, not banned: the room has 64 bans already |
| 6 | not banned: the member has gone, longer ago than the room remembers |

**One at a time.** The client sends the next only when the last is answered, and repeats an unanswered one each second. `seq` counts up as a 16-bit serial number. The relay keeps the last `seq` and its result for the session: the same again is answered with the same result and does nothing again, an older one is ignored. After five tries without any answer ever, the client takes the relay not to know the frame (an older one ignores it). A stalled connection looks the same, so any later `HOST_ACK` takes that back, and one with the `seq` of the operation given up is still its result if the game has not collected it.

**Remove** names a member as [`MEMBERS`](#members) does, by address and id. With nobody there of that id, whoever has the address now is not touched, and without bit 0 the answer is 0. With bit 0, so that leaving ahead of a ban does not escape it, the one that has gone is banned if it is among the [latest eight to leave](#members), with results 0 and 3 to 5 as for a member; the room remembers the addresses it had when it left, and shows them to nobody. Longer gone than that, the answer is 6. A result 4 or 5 then means only "not banned".

**Being removed.** From the moment the relay takes the member out, nothing of its is forwarded. It is sent `ERROR(REMOVED)` with its nonce, ahead of what was queued for it, and the relay closes its connection a second later, or when the client does. Over UDP, where that `ERROR` can be lost, the same is the answer to anything more from the member's address with its token, for three seconds from the first such frame on; after that, and from any other address, `NO_SESSION`, which also a vnet before 0.10.0, that ignores reason 14, takes as the end. The others see `how` 4 in the list and are not told whether it was a ban.

**Close** does the same to every member but the host, with `ERROR(CLOSED)`. The room then refuses joiners (`ERROR(LOCKED)`) and is off the [room page](#room-listing), and stays so: this is not the lock of op 2, and an unlock is answered 2. It ends when the host leaves.

**Lock and password** refuse joiners only; who is in stays in, and a repeat of a join that has succeeded gets its `ROOM`. The password is kept in memory, compared in constant time, and is in no log, answer, page or counter. An empty or missing one at a room that has one is answered `ERROR(PASSWORD)` and is not counted. **Ten wrong ones from one address** (IPv6: /64), then one every 10 s, per room; an IPv6 /48 has `-ipv6-prefix-factor` (4) times that in all, and a guess is charged to both. With either used up the answer is `ERROR(RATE)`, for the right one too: one who guesses locks out everybody at their address. The same wrong one again is not counted again (a repeated request, or the try over another transport). A room keeps count of 256 addresses and, apart from them, of 256 /48s; with more, the one with the most tries left is forgotten. So what is left are people with more than 256 IPv4 addresses, who are held by the handshake limit alone, and people with several /48s, who get the /48's allowance for each. There is no limit for the room as a whole, which would let one person keep everybody out. Lock, password and bans stay when the host has gone. A room's creator that wants a password sends it as its first `HOST` frame and does not send `LISTING` before the answer is 0.

**A ban** is of the address the member joined from and, over UDP, of the one it is at now: an IPv4 address as it is, an IPv6 address as its /64, as the [limits](#limits) count them. It lasts as long as the room and is kept in memory only. `JOIN_ROOM` from a banned address gets `ERROR(BANNED)`. The host's own address is never banned (result 4). Others in the room with a banned address stay, but cannot come back (result 3). At most 64 addresses; no old one is dropped for a new one.

**The operator's list** (`-ban-file`, [relay/README.md](../relay/README.md#the-operators-ban-list)) bans addresses and prefixes from the whole relay. It is checked before anything else in a handshake, for `CREATE_ROOM` as for `JOIN_ROOM` and on every transport: `ERROR(BANNED)`, never a refused connection, which a browser cannot explain and retries. A member who is on a list that has just been read (by the address it joined from, or is at over UDP) is removed as under **Being removed**, with `ERROR(BANNED)`; the others see `how` 4. A host removed so leaves the room as one who leaves. A UDP member does not move to a listed address: frames with its token from there are dropped (no `PATH_CHALLENGE`), and it times out unless it returns.

**The order of the checks** on `JOIN_ROOM`, after the nonce (so a repeat of a join that has succeeded still gets its `ROOM`): does the room exist, is the address banned, is the room locked (or closed), does the password match, is there a place.

`HOST` counts against the member's ordinary [limits](#limits), and a room takes 10 a second, burst 20; beyond that nothing is answered and the client repeats. Over UDP it is taken only from the host's proven address: from anywhere else it draws a `PATH_CHALLENGE` and is not acted on. `/stats` counts `members_removed`, `bans_made`, `bans_refused` (results 4 and 5; result 6 is not counted), `joins_refused_banned` (also those the operator's list refused; `members_removed` counts the members it removed), `joins_refused_locked` and `joins_refused_password` (wrong, missing, or answered `RATE` for too many wrong ones).

## Sessions, keepalive and timeouts

- A **session** is one member of one room. Over UDP it is identified by its **token**, not by its source address: a frame bearing the token is accepted from any address, so a NAT rebinding does not break a session. *Where the relay sends* is a separate matter, see below. Over WebSocket and WebTransport the session lives as long as the connection.
- `KEEPALIVE`: the client sends one about every 5 s (`keepalive_s` from `ROOM`); the relay answers with a one-byte `KEEPALIVE`. This keeps NAT mappings open, keeps the session alive, and lets the client notice a dead relay. A client's own interval must be at most a third of the relay's session timeout (vnet accepts 100 to 5000 ms and clamps the relay's suggestion to 5 s).
- **Relay side:** a session with no authenticated frame for 15 s (`SessionTimeout`; WebSocket pongs count) is dropped, and a UDP member is told with `ERROR(TIMEOUT)`. A WebTransport member is dropped when its QUIC connection is (see [WebTransport](#webtransport)). The relay pings WebSocket clients every 5 s; browsers answer pings by themselves, even in a background tab whose timers are throttled, so a hidden page keeps its session as long as the connection is up.
- **A client that was not polling is not a client that heard nothing.** The vnet client measures silence in time it was *running*: if more than one keepalive interval passes between two of its polls (a hidden browser tab, a laptop that slept, a debugger), it restarts the silence clock and the handshake deadlines and sends a `KEEPALIVE` at once, instead of finding three intervals of silence on resume. Over WebSocket and WebTransport the connection kept the session alive meanwhile, so the client stays in the room. Over UDP the relay drops a member that sent nothing for 15 s, so a longer pause is answered by `ERROR(NO_SESSION)` or `ERROR(TIMEOUT)` to that `KEEPALIVE` and ends in `VNET_ECLOSED` straight away. A client of another make should do the same.
- **Client side:** the vnet client declares the session lost (`VNET_ETIMEDOUT`) after three keepalive intervals of polling without any frame from the relay, and `VNET_ECLOSED` on `ERROR(NO_SESSION | CLOSED | TIMEOUT)` (and with `VNET_EREMOVED` on `ERROR(REMOVED)`) or when the WebSocket or WebTransport session closes.
- `ERROR(NO_SESSION)` answers an authenticated-type frame (`KEEPALIVE`, `LEAVE`, `DATA`) whose token is unknown (expired, never issued, the relay restarted, or a WebSocket session's token used over UDP).
- `LEAVE` is best effort over UDP (a lost `LEAVE` is just the 15 s timeout).

### Where the relay sends (address validation)

A UDP session's address is **proved when the session is created** (the handshake cookie, above) and afterwards moves only on proof:

1. A frame bearing the token from a source other than the session's address (a NAT rebinding, or a forgery) is processed (a token is the right to send), but does **not** move the session. The relay answers it with `PATH_CHALLENGE(cookie)` to that source: 9 bytes, always smaller than the frame that triggered it, at most one per session per second, and counted against the per-source reply limits.
2. The client answers every `PATH_CHALLENGE` it gets from the relay with `PATH_RESPONSE(token, cookie)`, from the same socket (so from the new address). The relay moves the session to the source of a `PATH_RESPONSE` only if the cookie is the one it sent to *that* source, within 10 s, once. Anything else is dropped and counted.
3. The `ROOM` reply, and with it the token, is only ever sent to the address that echoed a handshake cookie. A request with a forged source never receives a cookie, so it never creates a session and never learns a token; and a second request with the same nonce from a real address learns nothing (point 4 of the handshake).

An attacker who has stolen a token can send as that member, and can cause one 9-byte challenge per second at a spoofed address; it cannot make the relay's traffic go to an address that does not answer.

## Peer control messages

Since vnet 0.6.0 two members can agree to exchange datagrams **directly** (WebRTC data channels between browsers; [brief 16](16-direct-peer-paths.md)). They arrange that with messages to each other. These are a convention between clients inside protocol version 1, not relay frames: the relay sees ordinary `DATA` with **both ports 0**, addressed to the other member, and forwards it unchanged, with the sender's address filled in as always. No relay needs an upgrade for it. Since vnet 0.9.0 they also say why there is no direct path and measure the [round trip](#the-round-trip) ([brief 20](20-peer-info.md)).

**Port 0.** No socket has port 0, so `DATA` with both ports 0 never carries game data. It means:

| From | Means |
|---|---|
| another member, payload starting with `'V' 'D'` | a peer control message |
| yourself, 1100 bytes, while probing | the WebTransport size probe ([Client guidance](#client-guidance)) |
| yourself, empty | the room-idle frame, below |

A client that knows none of this (vnet 0.2.0 to 0.5.0) drops such frames and counts them in `vnet_stats.unroutable`.

**`-direct=off`.** The relay forwards peer control messages unless it is started with `-direct=off`. Then it drops `DATA` with destination port 0 whose destination is not the sender itself, counts it as `direct_blocked`, and does not let it keep the room open. Clients get no notice: their requests go unanswered and everything stays on the relay. This stops vnet's signalling, not a modified client that sends its address inside game datagrams.

**Room-idle frame.** The relay closes a room that carries no `DATA`. A client whose datagrams have gone directly (either way) since the last such frame sends one empty `DATA`, both ports 0, to **its own** address, at most once every 60 s, and ignores it when it comes back.

### Format

At most 1100 bytes, all integers big-endian:

```
'V' 'D'  ver(1)  type(1)  session(4)  seq(2)  frag(1)  nfrags(1)  body
```

- `ver` is 1. Unknown versions and types are ignored. Further bytes of a body are, where the table gives it a length.
- `session` names one attempt. The member with the **lower** address draws it at random (never 0); it is 0 in a `HELLO` with which the higher member asks for an attempt, in the `NOPE` to such a `HELLO`, and in `ECHO` and `ECHO_REPLY`.
- `seq` counts the `OFFER`/`ANSWER`, `CANDIDATE` and `DOWN` messages one member sends in one session, from 1. vnet takes no more than 63 in a session. It is 0 in `HELLO` and `NOPE`, in an `ACK` it is the number acknowledged, and in `ECHO` and `ECHO_REPLY` the number of the echo.
- `frag` and `nfrags`: an `OFFER` or `ANSWER` longer than 1088 bytes is cut into up to 8 fragments of 1088 bytes (the last may be shorter) with the same `seq`. Everything else has `frag` 0 and `nfrags` 1.

| Type | | Body | |
|---|---|---|---|
| 1 | `HELLO` | capability flags (1 byte; bit 0: WebRTC data channel; ignore other bits and further bytes) | "direct paths are on here, and I would like one with you" |
| 2 | `OFFER` | the SDP as the browser made it | lower member only |
| 3 | `ANSWER` | the SDP as the browser made it | higher member only |
| 4 | `CANDIDATE` | one ICE candidate line; empty: no more | |
| 5 | `ACK` | empty | acknowledges one `seq`, all its fragments |
| 6 | `NOPE` | why (1 byte, since 0.9.0; none up to 0.8.0): 1 direct paths are off here, 2 no peer connections here, 3 not now; 4 this attempt broke down here (the sender asks again after its own backoff, if it has reason to); 0, absent or unknown: not said | "no": off here, no capability in common, no resources, not yet (see below), or a message of a session nobody agreed to |
| 7 | `DOWN` | empty, or 1 byte (since 0.9.0): 1 because direct paths are now off here | "I have stopped using this session's path" |
| 8 | `ECHO` | empty | "send this back" (0.9.0) |
| 9 | `ECHO_REPLY` | empty | the answer, with the echo's `seq` |

A receiver of a `NOPE` shows 1, 2 and 4 to its game; 3 (too early, or nothing was agreed) tells it nothing new about the path. A `HELLO` with the data channel capability shows that an earlier 1 or 2, a refusal without a reason or silence no longer holds. The repeats of a `DOWN` carry the byte of the first. Clients up to 0.8.0 do not read the body of a `NOPE` or a `DOWN` and ignore types 8 and 9.

### Exchange

```
lower (offers)                          higher
                    <-- HELLO(0)              only if the higher member asks first
HELLO(S)            -->
                    <-- HELLO(S)              or NOPE(S): the end
OFFER(S)            -->  <-- ACK
                    <-- ANSWER(S)   ACK -->
CANDIDATE(S)        <-> each way, each with its ACK
```

- **Neither side makes a peer connection, contacts a STUN server or sends an SDP or a candidate before both have sent `HELLO` for the same session**, because those reveal its IP address. An `OFFER` for a session the receiver has not agreed to gets a `NOPE` and has no other effect. An `ANSWER` or `CANDIDATE` gets the same from a member that has direct paths on, and nothing from one that has them off.
- `OFFER`, `ANSWER`, `CANDIDATE` and `DOWN` are repeated every 250 ms until acknowledged, 8 times in all; a `HELLO` until a `HELLO` or `NOPE` answers it. `ACK` and `NOPE` are sent again when the message they answer comes again, within the limits below. A `CANDIDATE` that overtakes the description is not acknowledged, so it comes again.
- A `HELLO` with a new session closes whatever connection was held for that address: it was given up, or the address has a new owner.
- A `NOPE` ends the attempt. The refused member does not ask again until it gets a `HELLO`. A member that has direct paths off answers that `HELLO` with a `NOPE` and must remember it: when it turns them on, it is the one that has to ask.
- **Answers are limited**, because every frame a member sends counts against its own rate limit at the relay, and anyone in the room can send it messages. vnet answers what a peer can repeat at will at most every 125 ms per peer, and 40 times a second in all, shared equally among the peers that are asking. `ACK`s have budgets on top of that (256 first ones and 32 repeats at once, then 20 of each a second). An implementation needs limits of this kind; a peer that repeats every 250 ms must still get an answer to one of its 8 tries.
- A `HELLO` starts at most one attempt per peer in 10 s, and those of all peers together 16 at once and then one a second. One that comes too early gets a `NOPE`, and the member asks that peer itself as soon as it may.
- A description that has an `m=` line other than one `m=application` ends the attempt with a `NOPE`; the browser never sees it.

### On the channel

One negotiated data channel (id 0, unordered, no retransmissions). A message is `dst_port(2) src_port(2) payload`, at most 1104 bytes; the source address is that of the member at the other end.

Messages with both ports 0 are not datagrams:

- **Proof:** no payload. Sent when the channel opens and every 250 ms until something arrives. A member uses the channel once it is open **and** something has arrived on it.
- **Ping:** at least one byte of payload. Bit 0 of the first byte: "I hear you on this channel" (something has arrived in the last 1.1 s). From then on a member sends one whenever it has sent nothing on the channel for 200 ms, and at once when bit 0 changes. Since 0.9.0 a ping can be an echo (bit 1) or the answer to one (bit 2), with the echo's number in the next two bytes; see [the round trip](#the-round-trip). Ignore other bits and further bytes. Nothing else answers a ping.

A datagram on the channel says "I hear you" too, so **a member may send datagrams on the channel only while it hears the other side and the last message from there said that it is heard** (in the first 1.1 s the second half is taken for granted). Otherwise it sends them through the relay, and keeps the channel and the pings. It goes back when both are true again; vnet waits until it has heard the other side for 0.5 s, longer after repeated silences. After 15 s of silence it gives the session up with a `DOWN`.

A list can tell a member that another has left ([`MEMBERS`](#members); vnet then closes the path), but a list can be late or lost and an older relay sends none, so the other end of a channel can be a former member whose address has a new owner. Such a member may say anything on the channel, "I don't hear you" included, so its word proves nothing. The sign is: datagrams from that address through the relay, and after them a datagram on the channel, or this side's own return to the channel, whatever brought it about (an "I hear you", or a timer that has run out since). An honest peer gives that sign too, when it comes back after a silence, and one outage can make it do so more than once. vnet closes the channel at the third such case, counts at most two a second, and leaves out the first four times it starts to use the channel, with the second that follows. The path is then set up anew, which only the owner of the address can do, because signalling goes through the relay.

### The round trip

A client that wants to know how far another member's program is (vnet: `vnet_config.peer_rtt`) sends it an echo by the way its datagrams take at that moment: an `ECHO` through the relay, or a ping with bit 1 on the channel. The answer is an `ECHO_REPLY`, or a ping with bit 2, with the same number.

- **Every member that knows them answers**, whether it measures itself or has direct paths on or not, by the way the echo came: at most once in 250 ms per peer, and 20 a second in all with a burst of 32, apart from the other budgets. An answer counts against the answerer's rate limit at the relay, which is what these limits protect.
- vnet sends one every 2 s for each member the game has exchanged datagrams with in the last 5 s, and at most 10 a second in all, to the member who has waited longest. After a change of path the next may come early, but not within 1 s of the last, since a member can change it at will. With no game traffic none is sent, so they do not keep an idle room open.
- Only the newest echo to a member counts, only if answered by the way it went, once, and within 2 s. vnet drops the sample if it did not run for more than 250 ms while the echo was out, since that would measure its own standstill.
- With `-direct=off` the relay drops `ECHO` and `ECHO_REPLY` with the rest.

## Limits

All configurable; the defaults are in `relay/config.go`, the flags in `relay/cmd/vnet-relay`.

| Limit | Default | Effect when exceeded |
|---|---|---|
| members per room | 8 | `ERROR(ROOM_FULL)` |
| rooms | 1000 | `ERROR(LIMIT)` on `CREATE_ROOM` |
| members (and open WebSockets) | 20000 | `ERROR(LIMIT)`; WebSocket upgrade refused with HTTP 503 |
| members per source address | 128 | `ERROR(LIMIT)` |
| live rooms created per source address | 16 | `ERROR(LIMIT)` on `CREATE_ROOM` |
| the same, for an IPv6 /48 (all /64s in it together) | 4 times the per-address caps | as above |
| open WebSockets per source address / not yet in a room | 128 / 32 | HTTP 503 on the upgrade (the browser backend retries) |
| payload | 1100 bytes | frame dropped |
| per-client packets | 600/s, burst 1200 | frame dropped, counted (`rate_limited`) |
| per-client bytes (whole frames) | 600000/s, burst 1200000 | frame dropped |
| handshakes per source IP (counted only once a valid cookie has proved the source) | 20/s, burst 50 | `ERROR(RATE)` if a reply is allowed, else silence |
| replies to unauthenticated packets (`RETRY`, `ERROR`, `PATH_CHALLENGE`), per source IP | 40/s, burst 100 | no reply |
| `RETRY` and `PATH_CHALLENGE` replies to unauthenticated packets, overall | 50000/s | no reply |
| `ERROR` replies (bad version, unknown token) to unauthenticated packets, overall | 5000/s | no reply |
| `ROOM` and `ERROR` replies to a source that has just echoed a valid cookie | not charged to the budgets above | (still never larger than the request) |
| WebSocket send queue | 128 frames and 64 KiB | frames to that client dropped (`ws_queue_drops`) |
| WebSocket write | 5 s | the connection is closed |
| WebSocket message size | 1125 bytes | connection closed |
| QUIC connections, relay-wide (`-max-wt`) | 4000 | the connection is refused; the browser backend falls back to WebSocket |
| QUIC connections per source address (a session or not) / not yet in a room | 128 / 32 | the connection is refused (QUIC `CONNECTION_REFUSED`); the browser backend falls back to WebSocket |
| WebTransport datagram queue | 512 datagrams and 64 KiB | datagrams to that client dropped (`wt_datagram_drops`) |
| WebTransport receive queue (from a client, before the hub) | 512 datagrams or 512 KiB | datagrams from that client dropped (`wt_rx_queue_drops`) |
| WebTransport control stream: frame length from a client / queued answers / write | 64 bytes (`ROOM_INFO` 512, `ROOM_LINK` 1029, in a room) / 32 frames / 5 s | the session is closed |
| [`HOST`](#the-hosts-controls) frames per room / bans per room | 10/s, burst 20 / 64 | not answered / result 5 |
| wrong [passwords](#the-hosts-controls) per address (IPv6: per /64) and room, and per IPv6 /48 | 10, then one every 10 s; four times that | `ERROR(RATE)` |
| [room listing](#room-listing): changes per room | one per 2 s, burst 5 | not answered |
| game name / info text / join link | 32 bytes / 100 code points / 1024 bytes | `LISTING_ACK` result 1 |
| STUN requests answered per source address (IPv6: per /64) / in all | 20 per second, burst 60 / 5000 per second | dropped (`stun_refused`); allowances of their own, apart from the handshake's |
| `/rooms` and `/rooms.json` requests per source address | 5/s, burst 20 | HTTP 429 |
| WebTransport surplus streams | 16 | the session is closed |

Connections of every kind (WebSocket and WebTransport) count together against `max-sessions`, and the per-address numbers above are per source address as seen by the relay (IPv6 by /64, with the /48 factor).

Limited frames are *dropped*, not queued: vnet is unreliable, and queueing behind a slow link only adds latency.

## Security properties

The relay is a router for the members of a room, not a proxy and not a gateway to the internet.

- **No forwarding to non-members.** A `DATA` frame is delivered only to a current member of the sender's room, found by the destination's last address byte *inside the sender's room*.
- **Where the relay sends, precisely.** Every datagram the relay sends is addressed either (a) to the *address of a session*, which is the source of a handshake that echoed a cookie (so a host that received our `RETRY`), or a source that later answered a `PATH_CHALLENGE`; or (b) to the *source of the packet that triggered a reply*, in which case the reply is a `RETRY`, `ERROR`, `ROOM`, `PATH_CHALLENGE` or one-byte `KEEPALIVE`, never larger than the packet it answers (at most 38 bytes against at least 64 for a handshake), and for unproven sources rate-limited per source IP and overall. There is no way to make the relay send a *data* datagram, or a token, to an address that has not proved it receives. A forged source can draw small replies (b) at its victim, within those rate limits; it cannot draw state or data.
- **Anti-reflection (UDP).** An attacker can spoof a victim's source address. So:
  - `CREATE_ROOM`/`JOIN_ROOM` datagrams must be **at least 64 bytes**; shorter ones get no reply and create no state. Every reply to an unauthenticated packet is at most 38 bytes, so the relay **never answers an unauthenticated packet with a larger one**. (`replyUnauth` also checks `reply <= request` itself.)
  - A handshake without a valid cookie draws only a 26-byte `RETRY`, and no state.
  - Packets that are not valid frames get no reply at all.
  - Replies to unauthenticated sources are rate-limited per source IP and overall (table above); a spoofing flood is mostly answered with silence. There are two overall allowances, so that junk of one kind cannot starve the other: `RETRY` and `PATH_CHALLENGE` (what a real client needs to start a handshake or to survive a NAT rebinding) share a high one (50000/s); `ERROR`s to unproven sources (wrong version, unknown token) have the ordinary one (5000/s). A `ROOM` or `ERROR` sent to a source that has just echoed a valid cookie is not charged to either: the source has proved it receives there, so it is not a reflection target. Total unauthenticated output is therefore bounded at roughly 55000 packets per second of at most 26 bytes each, about 11 Mbit/s.
  - **What a flood can still do.** *Per victim address:* someone who can forge a victim's address at more than a few dozen packets per second uses up that address's reply budget and keeps the victim from starting a handshake while the flood lasts. *Relay-wide:* to deny new handshakes and NAT migrations to **everyone**, an attacker must push the `RETRY`/`PATH_CHALLENGE` allowance over 50000/s. Because each source IP is limited to 40 replies a second first, that takes forged packets from at least ~1250 distinct source addresses (easy to forge from a network that does not filter spoofed sources), each of at least 64 bytes: more than 50000 packets/s, about 26 Mbit/s of UDP payload (about 37 Mbit/s on the wire). While it lasts, clients that are not yet in a room cannot get a `RETRY` and keep retransmitting until their handshake times out, and clients whose address changed cannot validate the new one. It does **not** affect sessions that already exist: `DATA`, `KEEPALIVE`, `LEAVE` and WebSocket traffic need no unauthenticated reply, and a client that already holds a cookie still gets its `ROOM`. No state remains afterwards. A flood of the other kind (wrong-version or unknown-token packets over 5000/s, about 3 Mbit/s) only silences those `ERROR`s, which affects no handshake. The allowances are `Config.GlobalVitalReplyPerSec`/`Burst` and `GlobalReplyPerSec`/`Burst`; the only complete defence against a sustained flood of this size is network-level (ingress filtering, a firewall or a provider scrubbing service in front of the UDP port), and WebSocket clients are unaffected by it.
  - Replies to *authenticated* frames (the one-byte `KEEPALIVE`) are smaller than their request, and need a valid token.
- **WebTransport.** Every QUIC connection first goes through QUIC's **Retry**: an Initial packet from a source that has not echoed a Retry token gets one small Retry packet (132 bytes against a client Initial of 1280 in the test) and the relay keeps no state, so a forged source address cannot draw a handshake, a certificate, state or data (`TestWebTransportFirstAnswerToAnUnvalidatedAddressIsASmallRetry`). The per-address and relay-wide connection caps are applied when the validated Initial is accepted, before the TLS handshake is built, and given back exactly once when the connection ends, whether or not it ever got a session. Everything the relay sends on a connection goes to the address that completed the QUIC handshake (QUIC's own path validation covers migration). The cost is one extra round trip on connection setup. Not covered by this document: QUIC's own stateless reset and version negotiation packets (RFC 9000 requires them to be smaller than their trigger; not checked in quic-go), its limits on the number of handshakes in flight, and Initial packets from a *real* address at a high rate (each draws one Retry); these are bounded by quic-go's queues, and the network-level defences named under Anti-reflection apply.
- **The host's controls** are taken from the creator's session only, over UDP from its proven address only. No frame carries a member's address: the host names a member and the relay knows where it comes from. The relay does not log it either, unless its operator runs it with `-ban-file`: then each ban by a host is logged with the address. A ban hits everybody behind the address who joins later (a household, a school, many customers of one mobile carrier), and a VPN, mobile data, a new address or the other IP family gets round it. Behind a proxy without `-trust-forwarded-for` everybody has one address, the host too, so nobody can be banned.
- **A room password** keeps out whoever does not know it, and no more: it goes to the relay as the code does, readable on the way over UDP and `ws://`, encrypted over `wss://` and WebTransport. Guessing is slowed per address, not for the room, so somebody with many addresses can try many; a password of a few random words or more is out of reach all the same.
- **Tokens.** 128 random bits from `crypto/rand`, one per session. They travel in clear text over UDP, like every UDP game protocol without encryption: anyone who can read a client's traffic can impersonate it. A token is only ever sent to the address that proved, with a cookie, that it receives there, so an attacker who merely forges a source address never learns one. Use `wss://` for browsers; encryption of the UDP path is out of scope.
- **The nonce.** A repeat of a request's nonce is answered with that session's `ROOM`, token included, but only to the session's own address, so a guessed nonce is not enough to learn a token. Clients should still draw the nonce from a cryptographically secure source (vnet uses `getentropy()`, or `rand_s` on Windows, and **fails to create the context** rather than fall back to something weaker): a predictable nonce lets someone else claim it first.
- **Capacity per source.** One address (IPv6: one /64) can hold at most 128 members, 16 live rooms (counted until the room dies, not until its creator leaves), 128 open WebSockets and 32 WebSockets that have not entered a room yet; the handshake and reply rates are per the same key. An IPv6 /48 (a whole site; a /56 or /64 from the same provider block sits inside one) is limited to 4 times those numbers in total, so a subscriber with many /64s cannot take the relay's room budget (`-max-rooms`) by itself. Because sessions and rooms exist only for sources that echoed a cookie, forged handshakes use none of these budgets. Everyone behind one NAT shares them, including carrier-grade NAT: 128 members is the cap for all players behind one public address (flags below).
- **Relay-to-client frames carry no token.** The client accepts them only from the relay's address. An attacker who can forge the relay's source address *and* guess the client's port could inject `DATA` or end a session; this is inherent to unauthenticated UDP.
- **The room list is opt-in on both sides** and then public: the code is on it. Everything on it is written by strangers. The game name and the text reach the HTML only as escaped text, the page runs no script and loads nothing (`Content-Security-Policy`), and a link is shown only to a site the operator named. The page behind such a link gets parameters anyone could have written: it must treat them as untrusted (see [`integration.md`](integration.md#showing-your-room-on-the-relays-page)).
- **Brute forcing codes.** 30-bit codes with at most 1000 live rooms, plus the per-IP handshake limit, makes guessing impractical but not impossible for a patient attacker with many addresses. Rooms are meant for casual games, not secrets.
- **WebSocket and WebTransport.** `Origin` can be restricted (`-origins`, which applies to both); by default any origin may connect, because the relay has no ambient credentials to protect. Behind a reverse proxy, `-trust-forwarded-for` makes per-IP limits use the real client address, taken from the **rightmost** `X-Forwarded-For` entry (the one the proxy added; earlier entries are written by the client). Only enable it if the relay is reachable only through the proxy.

## Errors

| Reason | Name | When | vnet error (`vnet_status().error`) |
|---|---|---|---|
| 1 | `BAD_VERSION` | the request's `ver` is not supported; the reply's `ver` is the relay's | `VNET_EPROTO` |
| 2 | `ROOM_NOT_FOUND` | `JOIN_ROOM` for a code that is not a live room (or is malformed) | `VNET_ENOROOM` |
| 3 | `ROOM_FULL` | no free address in the room | `VNET_EROOMFULL` |
| 4 | `LIMIT` | room or session cap reached | `VNET_ELIMIT` |
| 5 | `RATE` | too many handshakes from this source, or too many wrong room passwords | `VNET_ELIMIT` |
| 6 | `MALFORMED` | WebSocket: unusable first frame | `VNET_EPROTO` |
| 7 | `NO_SESSION` | unknown token | `VNET_ECLOSED` |
| 8 | `CLOSED` | the room or session ended; or a late duplicate handshake | `VNET_ECLOSED` |
| 9 | `NONCE_REUSED` | the nonce belongs to a different request | `VNET_EPROTO` |
| 10 | `TIMEOUT` | the session was dropped for inactivity | `VNET_ECLOSED` |
| 11 | `ALREADY_IN_ROOM` | WebSocket connection already has a session | `VNET_EPROTO` |
| 12 | `LOCKED` | `JOIN_ROOM` for a room the host has locked or closed | `VNET_ELOCKED` |
| 13 | `PASSWORD` | `JOIN_ROOM` without the room's password, or with another one | `VNET_EPASSWORD` |
| 14 | `REMOVED` | the host has removed this member | `VNET_EREMOVED` |
| 15 | `BANNED` | `JOIN_ROOM` from an address the room's host has banned; `CREATE_ROOM` or `JOIN_ROOM` from one on the operator's list (`-ban-file`), and sent to a member on a new list | `VNET_EBANNED` |

A client up to vnet 0.9.0 does not know 12 to 15 and reports `VNET_EPROTO` for a refused join; a removed one finds its connection closed, or over UDP its token unknown.

Other failures seen by a client: `VNET_ETIMEDOUT` (no answer, or the relay went silent), `VNET_ECONNREFUSED` (the WebSocket could not be opened, or the relay's host name did not resolve).

## Client guidance

The vnet backends implement this; another client should:

- generate a fresh nonce per attempt from a **cryptographically secure** source (see [Security properties](#security-properties)) and keep it across retries;
- over UDP, answer a `RETRY` (matching nonce, from the relay's address) at once by repeating the request with the cookie filled in, keep the cookie for later retransmissions, and replace it when a newer `RETRY` arrives;
- answer every `PATH_CHALLENGE` with a `PATH_RESPONSE` from the same socket;
- pad UDP handshakes to 64 bytes;
- over WebTransport: open one bidirectional stream, send every control frame on it with its 2-byte length, send `DATA` only as datagrams, and read control frames with a reassembling parser (a frame may arrive in pieces, several in one chunk); a length of 0 or over 64 is a protocol error, except that a `MEMBERS` frame may be up to 1049;
- over WebTransport, if the browser's `datagrams.maxDatagramSize` is below 1109, **probe before declaring the session usable**: after `ROOM`, send a full-size `DATA` frame (1100 payload bytes) to your own address with both ports 0, repeat it every 250 ms, and treat the session as usable only when it comes back from yourself with the same bytes; give up after 1.5 s (vnet: `VNET_EMSGSIZE`, or fall back to WebSocket). The relay needs no support for this: delivering a member's datagram to its own address is ordinary routing, and no socket has port 0;
- accept `ROOM`/`ERROR` only if the nonce matches during the handshake, and frames only from the relay's address;
- send `KEEPALIVE` at the suggested interval and treat silence for three intervals as a lost session, counting only time you were running (see [Sessions, keepalive and timeouts](#sessions-keepalive-and-timeouts));
- time the `KEEPALIVE` round trip if you want the distance to the relay (vnet: `relay_rtt_ms`); the room's `max_members` is in `ROOM` for a lobby that wants to say "full" early (vnet: `max_members`);
- not count or answer `DATA` with both ports 0 from **its own** address; from others it is a [peer control message](#peer-control-messages), which a client may ignore (to refuse at once instead, answer a `HELLO` with a `NOPE` of the same session);
- to [list a room](#room-listing), send `LISTING` first and the longer frames only after its answer, and repeat until answered. Before the first answer, slow down after a few tries (the relay may be older), but do not stop: it may have listed the room while its answers were lost (vnet: five, one a second, then `VNET_LISTING_UNSUPPORTED` and one every 30 s). Only result 2 is final;
- finish one revision (every part answered) before starting the next, or a text that changes often keeps the link from being sent; taking the room off is the exception and goes at once, and so is a part that a relay which has answered before leaves unanswered after five tries: then go on to the newer content;
- on giving up a session that the relay may still have (it has gone silent), send one `LEAVE` and close the connection, or the room stays listed for as long as the connection answers pings;
- drop `DATA` for ports it has not opened, and payloads over 1100 bytes;
- when the connection has failed, look at the frames that had arrived before saying so: a removed member's `ERROR` is followed by the close;
- on `WebSocket` backpressure (`bufferedAmount` large), drop new datagrams instead of queueing stale ones.

## Versioning

- The version byte is in `CREATE_ROOM`/`JOIN_ROOM` and echoed in `ROOM`/`ERROR`. This relay speaks **version 1** only; any other value gets `ERROR(BAD_VERSION)` carrying the relay's version.
- **Protocol version 1 is frozen** as of vnet v0.2.0 (the release that contained it; `RETRY` and `PATH_CHALLENGE`/`PATH_RESPONSE` are part of it). Released clients (v0.2.0 on) and relays interoperate on exactly these frames. From here on version 1 may only be *extended*, in the ways below; anything that changes the meaning of an existing frame is version 2.
- **What may still be added to version 1** (old clients keep working because they ignore what they do not know): new frame types, new `ERROR` reasons (old clients treat an unknown reason as a protocol error, `VNET_EPROTO`, so a new reason should only be sent in reply to a new frame type that an old client cannot have sent), and more trailing bytes in a `ROOM` that answers one of the new `*_EXT` handshakes below, which only a client that knows them can have sent. **Not allowed:** a longer `ROOM` in answer to a plain `CREATE_ROOM`/`JOIN_ROOM` (corrected Dec 2026: this document used to say old clients ignore the extra bytes, but every vnet client from v0.2.0 to v0.5.0 drops a `ROOM` that is not exactly 38 bytes, so it would never enter the room; send new information in a new frame type instead), a new meaning for the padding (`JOIN_ROOM`'s password, below, is the one exception), a new field inside an existing frame, a different length for an existing frame's fixed part.
- **How version 1 is extended (decided in vnet 0.4.0): by new frame types, never by giving meaning to the padding.** The padding bytes of `CREATE_ROOM`/`JOIN_ROOM` (and the 64-byte minimum) exist to bound amplification and stay **zero, and ignored**, forever. A feature that needs options at handshake time takes new frame types: `CREATE_ROOM_EXT` and `JOIN_ROOM_EXT` (type bytes allocated from `0x0E` upward for client frames; `0x87` upward for relay frames), each carrying a length-prefixed list of tagged options, answered by `ROOM` with whatever trailing bytes the feature defines. A relay of this version that is sent a type it does not know drops it silently over UDP (counted as `malformed`) and, over WebSocket and WebTransport, answers `ERROR(MALFORMED)` and closes the connection, as for any malformed first frame; the client sees a handshake timeout or error and can retry with the plain frame. (The type numbers are proposals; the brief that first needs them confirms them.) One mechanism, so two features can never claim the same padding byte. **Vnet 0.10.0 made one exception**: `JOIN_ROOM`'s password follows its fields ([brief 21](21-host-controls.md)). It needs no new frame type because a relay that ignores it has no room with a password, and no such room can be joined by a client that does not send it. Nothing else may go there.
- [Room listing](#room-listing) (vnet 0.7.0) added the frame types `0x08` to `0x0A` and `0x83` in this way. An older relay ignores them; an older client never sends them, so it never gets the answer.
- [STUN servers](#stun-servers) (vnet 0.8.0) added `0x0B` and `0x84` in the same way. An older relay ignores the question; an older client never asks, so it never gets the answer.
- [Members](#members) (vnet 0.9.0) added `0x0C` and `0x85` in the same way. An older relay ignores the question; an older client never asks, so it never gets a list.
- [The host's controls](#the-hosts-controls) (vnet 0.10.0) added `0x0D` and `0x86`, the reasons 12 to 15, `how` 4 and `JOIN_ROOM`'s password field. The reasons answer a plain `JOIN_ROOM` or end a session, so a client up to 0.9.0 can get them; it treats them as said under [Errors](#errors). A 0.9.0 client takes an unknown `how` as gone.
- The WebTransport carriage (control stream with 2-byte lengths, `DATA` in datagrams) is part of version 1; it adds no frame types.
- [Peer control messages](#peer-control-messages) (vnet 0.6.0) are a convention between clients inside version 1; they have a version byte of their own and change no frame. vnet 0.9.0 added the bodies of `NOPE` and `DOWN`, the types 8 and 9 and two bits of the channel's ping, all of which older clients ignore.
- Not in version 1, and left to later briefs: broadcast addresses, host migration, rejoin after a drop (Bit Riot brief 13), encryption of the UDP path, and the items under Future extensions.

## Future extensions

Nothing here is implemented. It is written down so that the next consumer starts from the same facts.

- **A relay UDP gateway** (browser clients join a native server, such as an Odamex server, from an allowlist): the target would be a pseudo-member at the reserved `10.0.0.254`, configured at room creation through `CREATE_ROOM_EXT`. Three facts about today's design shape it:
  - *Packet size.* `VNET_MAX_DATAGRAM` is 1100 and is ABI. Odamex sizes its buffers at 8 KB (`MAX_UDP_PACKET 8192`) and treats 1200 bytes as its "maximum safe size" (`MAX_UDP_SIZE 1200`), so its packetiser must be taught 1100, and anything larger needs fragmentation *above* vnet, in the game's `i_net` or in an optional helper library beside vnet, not in the core (jfbuild's `mmulti.c`, `MAXPAKSIZ 256`, fits with room to spare).
  - *Rate limits are per member.* A server-style member (one Odamex server with 16 clients at 35 Hz sends about 560 packets/s) sits at the edge of the 600/s per-client limit (burst 1200). A gateway needs per-room or per-role limits, or a "server" flag in `CREATE_ROOM_EXT`.
  - *Addresses.* `DATA` carries a 4-byte `vaddr`; only `10.0.0.N` with `N <= max_members` is valid today, and `.254`/`.255` are reserved (see [Rooms and virtual addresses](#rooms-and-virtual-addresses)).
