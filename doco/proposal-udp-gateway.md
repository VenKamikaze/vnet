# Proposal: a relay UDP gateway (MVP)

Status: **proposal, not scheduled** (14 Dec 2026). Nothing here is implemented. It expands the "relay UDP gateway" item under [Future extensions](relay-protocol.md#future-extensions) into a minimal design that a later brief can implement. If it is taken up, it becomes a numbered brief and the open questions at the end get answered first.

- [Why](#why)
- [Scope](#scope)
- [Design in one paragraph](#design-in-one-paragraph)
- [Protocol additions (version 1, extended)](#protocol-additions-version-1-extended)
- [Relay behaviour](#relay-behaviour)
- [Relay configuration](#relay-configuration)
- [Client library additions](#client-library-additions)
- [Security](#security)
- [Limits and statistics](#limits-and-statistics)
- [Consumers](#consumers)
- [Tests](#tests)
- [Work breakdown](#work-breakdown)
- [Later, not in the MVP](#later-not-in-the-mvp)
- [Open questions](#open-questions)

## Why

Today the relay only routes between members of a room. A browser can therefore never reach a native program that does not itself speak vnet. Three consumers want exactly that:

| Consumer | Native UDP service the browser should reach | Today |
|---|---|---|
| OpenOMF (`openomf-browser`) | The community lobby, `lobby.openomf.org:2098`, an Erlang ENet server. It also relays a match between two players who cannot connect directly. | Browser players can only play by room code, not in the lobby. |
| Doom Legacy (`doomlegacy-browser`) | Native dedicated or listen servers (the game protocol on UDP 5029) | Browser players can only join browser hosts and vnet-enabled natives |
| Odamex (named in the protocol doc) | Native Odamex servers | Not started |

The common need is to send datagrams to **one fixed UDP endpoint** (a server's IP and port) and to get its replies back. In none of these does the browser need to reach arbitrary addresses.

**Master servers are a different problem.** Doom Legacy's master server is only an **index of game servers** and speaks **TCP**:
- `src/mserv.c:649` opens a `SOCK_STREAM` socket.
- The message types are `ADD_SERVER` 101, `REMOVE_SERVER` 103, `GET_SERVER` 200 and `GET_SHORT_SERVER` 205, at `mserv.c:190-193`.
- The client also pings each listed server over UDP (`MS_PINGNODE`).

So a UDP gateway does not replace the master server. It covers the step *after* the list: joining one of the listed servers. Getting the list into a browser (for example a small HTTP endpoint beside the page that asks the master server over TCP) is a separate piece of work; see [Consumers](#consumers).

OpenOMF's lobby is different again. It is a UDP (ENet) service that also carries the game traffic when two players cannot connect directly. So the gateway alone is enough for browser players to use it (see [Consumers](#consumers)).

## Scope

**In the MVP**
- **Targets:** a relay-side pseudo-member at the reserved address `10.0.0.254` forwards a room's datagrams to **one operator-configured UDP target per room**, and the target's replies back.
- **Choosing a target:** the room creator names the target **by name** from the relay's allowlist. Clients never give an IP address.
- **One upstream socket per member,** so the target sees each player as a distinct client (`relay-ip:port`). This is what ENet and Doom-style servers need.
- **All transports:** UDP, WebSocket and WebTransport members, through the same `DATA` frames as today.
- **Small client library changes:** one `vnet_config` field, one status field, one error code and one resolver alias.

**Not in the MVP**
- TCP, HTTP or any stream protocol (master-server listings, HTTP APIs).
- Destinations chosen by the client (addresses not on the allowlist), and therefore no peer-to-peer traffic to native players' own IP addresses.
- Datagrams over 1100 bytes in either direction. The gateway drops them and counts them; it does not fragment.
- Inbound connections from the internet into a room. The target can only answer members who wrote to it first.
- LAN broadcast and discovery, encryption of the UDP leg, and passing the player's real IP to the target (a PROXY-protocol-like header).
- More than one target per room.

## Design in one paragraph

A room creator sends `CREATE_ROOM_EXT` with the option `GATEWAY = "omf-lobby"`. The relay checks the name against its allowlist (`-gateway omf-lobby=lobby.openomf.org:2098`), creates the room, and returns the target's port in `ROOM`'s trailing bytes. Every member of that room can then send `DATA` to `10.0.0.254:<target port>`. The first such datagram from a member makes the relay open a **connected UDP socket** to the target for that member, from a configured port range. The payload goes out unchanged. Datagrams that come back on that socket become `DATA` from `10.0.0.254`, addressed to the vnet port the member last sent from. The socket closes when the member leaves or after an idle timeout. Rate limits and caps bound everything; the target only ever receives traffic that members chose to send to it, and members only ever receive traffic from their own target.

## Protocol additions (version 1, extended)

These follow the extension rules in [Versioning](relay-protocol.md#versioning): new frame types, a new `ERROR` reason sent only in reply to a new frame type, and trailing bytes on `ROOM`. Old clients and old relays keep working.

### `CREATE_ROOM_EXT` (client to relay, `0x08`)

| Transport | Layout |
|---|---|
| UDP | `08 ver nonce[8] cookie[16] opts_len[1] opts[opts_len]`, zero-padded to **at least 64 bytes** (as `CREATE_ROOM`) |
| WebSocket / WebTransport | `08 ver nonce[8] opts_len[1] opts[opts_len]` |

- **`opts`** is a list of `tag[1] len[1] value[len]` options.
- **Size limit:** the frame must still fit a WebTransport control frame of 64 bytes, so `opts_len` is at most 52.
- **Handshake rules:** the handshake works exactly as for `CREATE_ROOM`: the UDP stateless `RETRY` with a cookie, nonce idempotency, and the 64-byte minimum. A repeat with the same nonce and the same options returns the same `ROOM`; the same nonce with different options gets `ERROR(NONCE_REUSED)`.
- **Option tag `0x01`, `GATEWAY`:**
  - The value is a target name: 1 to 32 bytes of `[a-z0-9._-]`.
  - It may appear at most once.
  - An unknown tag, a duplicate, or a bad name or length gets `ERROR(BAD_OPTION)`.
- `JOIN_ROOM` needs no new frame. A joiner learns about the gateway from `ROOM`'s trailing bytes (below).
- A `CREATE_ROOM_EXT` with no options behaves like `CREATE_ROOM`. Clients send it only when they need an option.

### `ROOM` trailing bytes

After the 38 fixed bytes, a relay that supports gateways appends a TLV list in the same format. In a room with a gateway it is:

`01 02 port[2]` (tag `GATEWAY`, length 2, the target's UDP port, big-endian)

- The reply is sent to **every** member (creator and joiners), so a joiner knows the room has a gateway at `10.0.0.254:port`.
- No trailing bytes means the room has no gateway.
- The reply grows from 38 to 42 bytes. It stays smaller than the 64-byte handshake that draws it, so the rule that a handshake reply is never larger than its request still holds. `replyProven` and `replyUnauth` already check this.

### New `ERROR` reasons

| Reason | Name | When | vnet error |
|---|---|---|---|
| 12 | `NO_GATEWAY` | The `GATEWAY` name is not on this relay's allowlist, or the relay has gateways switched off | `VNET_ENOGATEWAY` (new) |
| 13 | `BAD_OPTION` | A malformed, duplicate or unknown option in `CREATE_ROOM_EXT` | `VNET_EPROTO` |
| 14 | `GATEWAY_BUSY` | The relay-wide or per-target socket budget is used up (sent only at room creation) | `VNET_ELIMIT` |

### `DATA` to and from `10.0.0.254`

- **Layout:** unchanged.
  - Member to relay: `dst_vaddr = 10.0.0.254`, `dst_port` = the target's port, `src_port` = the member's vnet port.
  - Relay to member: `src_vaddr = 10.0.0.254`, `src_port` = the target's port, `dst_port` = the vnet port the member **last** sent to the gateway from.
- **Unroutable cases:** `dst_port` other than the target's port, or `.254` in a room without a gateway, is unroutable (counted, dropped), as an unknown address is today.
- **No `.254` in old rooms:** the existing rule ("`.254` is never a player") stands. A client in a room without a gateway never gets datagrams from `.254`. A client in a gateway room gets them only from the gateway, so games that filter `.254` must allow it when the room has a gateway; see [Consumers](#consumers).

### Old peers

- **A new client on an old relay:**
  - WebSocket and WebTransport answer `CREATE_ROOM_EXT` with `ERROR(MALFORMED)` and close. The client reports `VNET_ENOTSUP` ("this relay has no gateway support").
  - Over UDP the old relay drops the frame silently, so the client sees `VNET_ETIMEDOUT`. Document that `ETIMEDOUT` together with a `gateway` request can mean an old relay.
- **An old client on a new relay:** it never sends `CREATE_ROOM_EXT`. If it joins a gateway room it ignores the trailing bytes and never addresses `.254`. Nothing changes for it.

## Relay behaviour

### Targets

- **Configuration:** each target is a name, a host and a port, from `-gateway name=host:port` (repeatable) or a `gateways` section in a config file.
- **Name resolution:** host names are resolved at start and again every `GatewayResolveInterval` (default 10 min). A failed re-resolution keeps the last good address. A name that never resolved makes the relay refuse to start.
- **Private addresses refused:** targets that resolve to loopback, link-local, RFC 1918, CGNAT (100.64/10), multicast, unspecified or ULA addresses are refused unless `-gateway-allow-private` is set. Development setups set it; it stops a mistyped name from opening the relay's own LAN.
- **Port:** the port is fixed per target. One target name means one `host:port`.

### Upstream sockets

- **Opening:** the first `DATA` from a member to `.254` opens a socket. It is a UDP socket `connect()`ed to the target (Go: `net.DialUDP`), so the kernel discards datagrams from any other source. Its local port comes from `-gateway-ports` (default: OS ephemeral range), so operators can write firewall rules.
- **Ownership:** one socket per member, reused for all that member's traffic to the gateway. It belongs to the session and **closes when the session ends** (leave, timeout, room closed), or after `GatewayIdleTimeout` (default 120 s) with no datagram in either direction. A later datagram opens a new one; the target then sees a new port, as after a NAT rebinding.
- **Reading:** each socket has one reader goroutine that turns every datagram from the target into a `DATA` frame for its member and delivers it through the existing paths (`deliver` for UDP and WebSocket, the WebTransport datagram queue). Datagrams over 1100 bytes are dropped and counted (`gateway_oversize`), never truncated.
- **Writing:** the payload is written to the socket unchanged. Socket send errors (ICMP port unreachable surfacing as `ECONNREFUSED` on a connected socket) are counted, not fatal; the socket stays open until idle.

### Rooms

- **Setting the target:** the gateway is fixed when the room is created and lives as long as the room. There is no way to change it or add one later.
- **Address:** `.254` is not a member. It takes no member slot and no address, and `max_members` is unchanged.
- **Room lifetime:** `RoomIdleTimeout` counts gateway traffic in both directions as `DATA`, so a room whose players only talk to the gateway does not close under them.

## Relay configuration

| Flag | Default | Meaning |
|---|---|---|
| `-gateway name=host:port` | none (gateways off) | Allow this target. Repeatable. |
| `-gateway-allow-private` | off | Allow targets on private, loopback or link-local addresses (development). |
| `-gateway-ports lo-hi` | OS ephemeral | Local port range for upstream sockets. |
| `-max-gateway-sockets` | 2000 | Upstream sockets at once, relay-wide. |
| `-gateway-target-pps` | 5000 | Datagrams per second sent to **one target** from all members together (token bucket, burst ×2). Excess is dropped and counted. |
| `-gateway-reply-pps` | 600 | Datagrams per second **from** the target to one member (burst ×2), the same budget as a member's own sending. |
| `-gateway-idle` | 120 s | Close an upstream socket after this long without traffic. |

Config-file equivalents go in `relay/config.go` (`Config.Gateways`, `MaxGatewaySockets` and so on), with defaults applied in `withDefaults` as for the other fields.

## Client library additions

These are additive only, per the [API stability](integration.md#api-stability) policy. They would be released as **0.6.0**.

- **`vnet_config.gateway`** (`const char *`, added at the end of the struct, needed only during `vnet_create()`):
  - With `room == NULL` (create) on a relay backend, the client sends `CREATE_ROOM_EXT` with `GATEWAY = gateway`.
  - When joining (`room` set) it is ignored; the room decides.
  - On non-relay backends it is `VNET_EINVAL`.
- **`vnet_status_info.gateway_port`** (`int`, added at the end): the target's port from `ROOM`'s trailing bytes once READY, or 0 if the room has no gateway.
- **`VNET_ENOGATEWAY` (-20):** the relay does not offer that gateway name. `vnet_strerror` gets a matching string.
- **`vnet_resolve(v, "room-gateway[:PORT]", &a)`** gives `10.0.0.254:PORT`. Without `:PORT` it uses `gateway_port`, which is only known once READY; before that it returns `VNET_ENOTCONN`. This is the counterpart of `"room-host:PORT"`.
- **Browser transports:** `relay_ws.c` and `relay_wt.c` already pass control frames through `relay_client.c`, so the new frame is built once there. The WebTransport control frame stays within 64 bytes because of the `opts_len` limit.
- **Native `RELAY_UDP`:** the same frame, padded as today.

**What a game does**

```c
vnet_config cfg; vnet_config_init(&cfg);
cfg.backend = VNET_BACKEND_RELAY_AUTO;
cfg.relay   = "wss://relay.example.org/vnet";
cfg.gateway = "omf-lobby";                  /* a name the relay operator allowed */
vnet *v = vnet_create(&cfg, NULL);
/* ... poll until READY; on FAILED with VNET_ENOGATEWAY tell the player ... */
vnet_addr lobby;
vnet_resolve(v, "room-gateway", &lobby);    /* 10.0.0.254:2098 */
vnet_sendto(v, s, buf, n, &lobby);          /* the ordinary API from here on */
```

## Security

The relay stays a router, not an open proxy. Each threat and what bounds it:

- **Using the relay to reach arbitrary hosts:** this is impossible. Destinations are only operator-named targets, chosen by name. Clients never supply an address, and private ranges are refused by default.
- **Reflection or amplification at a victim:** the target is not a victim the client can choose. Replies go only to members, whose addresses are already proven (UDP cookie, or the WebSocket or QUIC connection). A target that answers with more data than it receives can amplify only towards the member who asked, and that is limited by `-gateway-reply-pps`.
- **Flooding the target through many browser sessions:** each member is limited by today's limits (600 packets/s per client, the session caps per IP and per /48). On top of that, `-gateway-target-pps` caps all traffic to one target, and `-max-gateway-sockets` caps the sockets.
- **Forged replies arriving at the relay's upstream port:** the sockets are `connect()`ed, so the kernel only delivers datagrams from the target's `addr:port`. Ports are from a range, so firewall rules can also be written.
- **Bans at the target:** every browser player appears with the relay's IP. An IP ban at the target bans the relay, and so everyone. This is documented for operators; a "client IP" header is out of scope.
- **Privacy:** the target sees the relay's IP, not the player's. This is no worse than today, since the relay already sees players' IPs.
- **Room codes:** anyone with a gateway room's code can join it and use its gateway, within the same limits. Rooms are casual (see [Security properties](relay-protocol.md#security-properties)). An optional room secret is the separate future item already listed there.
- **The UDP leg is unencrypted,** as is every target's own protocol. The WebSocket and WebTransport legs keep their TLS.

## Limits and statistics

New counters in `relay/stats.go`, exported where the others are:
- `gateway_sockets` (gauge)
- `gateway_tx` and `gateway_rx` (datagrams)
- `gateway_oversize`
- `gateway_target_limited`
- `gateway_reply_limited`
- `gateway_send_errors`
- `gateway_unroutable` (wrong port, or no gateway in the room)

## Consumers

**OpenOMF** (see `openomf-browser` `doc/browser-port/PLAN.md`; its first release is room codes only and does not need this):
- **Setup:** the page creates a room with `gateway = "omf-lobby"`, and the game's lobby address becomes `room-gateway` (`10.0.0.254:2098`). ENet runs over vnet with its MTU set to 1100.
- **What the lobby sees:** every browser player arrives from the relay's IP, so the lobby's hole punching between two players fails. The lobby then falls back to relaying the match itself (`openomf_lobby_match.erl:127-150`, `maybe_relay`). That path works unchanged, at the cost of one more hop (browser → relay → lobby → relay or native player).
- **Native players** need no relay settings to meet browser players there.
- **Risks to check before relying on this:**
  1. The Erlang ENet port (`flambard/enet`) must honour the peer's MTU of 1100 when it sends.
  2. The game should skip or shorten its direct-connect attempts when it is behind a gateway, so a match starts without waiting for the hole-punching timeouts.

**Doom Legacy** (`doomlegacy-browser`):
- **Joining:** the page creates a room with `gateway = <server name>`, and the game connects to `10.0.0.254:5029`.
- **Changes in its `i_vnet.c`:**
  1. Accept `.254` as the server when `gateway_port != 0`. Today `is_player_address` and the receive path skip it (`src/i_vnet.c:492-498`, `:882`).
  2. Let `vn_make_node` (`src/i_vnet.c:923`) take `room-gateway`.
- **Packet size:** the native server must not send datagrams over 1100 bytes. Doom Legacy already has `-packetsize` (`d_main.c:3879`); the server operator runs it with `-packetsize 1100`. (Its LAN default `MAXPACKETLENGTH` is 1450, `i_net.h:52`.)
- **The server list** (master server, TCP) needs its own small service, for example an HTTP endpoint next to the page that asks the master server and returns JSON. Its entries only become joinable when they are also on the relay's gateway allowlist. A later "allowlist from a master server" option, under [Later](#later-not-in-the-mvp), could tie the two together.

**Odamex:** the same as Doom Legacy. Its packetiser must keep to 1100 bytes, as the protocol doc already notes.

## Tests

- **Go unit tests** (`relay/hub_test.go` style, fake clock), with a loopback UDP echo target:
  - Option parsing: a good option, unknown tag, duplicate, bad name, over-long `opts`.
  - Errors: `NO_GATEWAY` and `BAD_OPTION`.
  - Nonce idempotency with options.
  - `ROOM` trailing bytes for the creator and for joiners.
  - Routing to `.254`: the right port, the wrong port, and a room without a gateway.
  - One socket per member; replies reach the right member and the right `dst_port`.
  - The idle timeout closes the socket, and so does a member leaving.
  - Oversize replies are dropped; the per-target and per-reply rate limits work.
  - A private target is refused without `-gateway-allow-private`.
- **Go e2e tests** over real UDP, WebSocket and WebTransport (as `e2e_test.go` and `wt_e2e_test.go`): two members of one gateway room each round-trip datagrams to an echo target, and the target sees two different source ports.
- **C tests:**
  - `RELAY_UDP` against a test relay with a gateway: create, READY, `gateway_port`, `room-gateway` resolution, echo round trip.
  - A join to a gateway room sees `gateway_port`.
  - `VNET_ENOGATEWAY`.
  - `VNET_ENOTSUP` from a relay without support (a WebSocket relay started with gateways off and the frame type unknown).
- **Browser test** (`scripts/test-browser.sh`): the same echo round trip over WebSocket and WebTransport.
- **Interop:** an old client (v0.5.0) joining a gateway room on the new relay behaves exactly as today.

## Work breakdown

| Step | What | Size |
|---|---|---|
| 1 | Protocol doc: frames, `ROOM` trailing bytes, reasons 12-14, the `.254` rule (this proposal, made final) | S |
| 2 | Relay: config, target resolution, private-range check | S |
| 3 | Relay: `CREATE_ROOM_EXT` parsing on all three transports, nonce idempotency with options, `ROOM` trailer | M |
| 4 | Relay: upstream socket manager (open on first datagram, reader goroutine, idle and leave cleanup), routing to and from `.254`, limits, stats | M |
| 5 | Client: `CREATE_ROOM_EXT`, `ROOM` trailer parsing, `gateway`, `gateway_port`, `VNET_ENOGATEWAY`, `room-gateway` | S-M |
| 6 | Tests above, relay README (operating gateways, firewall, bans), integration.md section | M |

This is comparable to brief 14 in size: one implement → review → fix cycle.

## Later, not in the MVP

- **Allowlist from a master server:** the relay polls a configured master server (Doom Legacy's TCP protocol, Odamex's) and allows the servers it lists as targets, with names derived from them. The browser's server list and the gateway then come from one source.
- **Learned targets for peer-to-peer:** let a gateway room also reach addresses that its *own target* told the member about. One example is the opponent `IP:port` in OpenOMF lobby `PRESENCE` packets, so native and browser players could connect without the lobby relaying the match. This needs per-game parsing or a trusted signalling channel; it is not generic.
- **Fragmentation for large targets,** as an optional helper above vnet. This remains the game's job under D7.
- A `GET /vnet/gateways` endpoint listing names and descriptions for pages.
- A per-target `Origin` allowlist, and a "client IP" header option for targets that understand it.

## Open questions

1. Should `GATEWAY` be allowed in a `JOIN_ROOM_EXT` too (a joiner adds a gateway to an existing room)? The MVP says no: the room creator decides.
2. Should the reply port be "last sent from", as proposed, or fixed at the first datagram? "Last" handles a game that reopens its socket; "first" is easier to reason about.
3. Defaults for `-gateway-target-pps` and `-max-gateway-sockets`. They depend on the relay host; the numbers above are placeholders.
4. Should the relay send the target an explicit end-of-client signal when a socket closes? Most UDP game servers time clients out on their own; ENet does.
5. Error numbering: reasons 12-14 and `VNET_ENOGATEWAY = -20` are proposals, to be confirmed by the brief that implements them. The same applies to the `0x08` type, per the versioning section.
