# vnet relay

One static Go binary that lets browser and native players share a room and exchange vnet datagrams as if they were on one LAN. Rooms hand out virtual addresses `10.0.0.N` (the creator is always `10.0.0.1`), and datagrams are forwarded **only between members of the same room**: the relay is not a proxy. The wire format is in [`doco/relay-protocol.md`](../doco/relay-protocol.md).

- native clients: UDP (default port 7777) with the `VNET_BACKEND_RELAY_UDP` backend;
- browsers: a WebSocket at `/vnet` (default HTTP port 8080) with `VNET_BACKEND_RELAY_WS` (Emscripten builds);
- browsers, optionally: WebTransport datagrams at `/vnet` over HTTP/3 (UDP, off unless `-wt` is given) with `VNET_BACKEND_RELAY_WT`, or `VNET_BACKEND_RELAY_AUTO`, which tries WebTransport and falls back to the WebSocket. See [WebTransport](#webtransport-http3-datagrams);
- between two browsers, if the game and both players turn it on: **WebRTC**, straight from one to the other. The relay passes on the messages that set it up and carries the datagrams whenever it does not work. It needs no port and no setting here. See [direct paths](#direct-paths-webrtc).

The order in which a client tries these, and what it falls back to, is in the [top-level README](../README.md#transports-and-fallbacks).

## Run it

```sh
cd relay && go build -o vnet-relay ./cmd/vnet-relay      # Go 1.24; CGO is not needed
./vnet-relay -udp :7777 -http :8080 -v
```

or with Docker:

```sh
docker build -t vnet-relay relay/
docker run --rm -p 7777:7777/udp -p 8080:8080 vnet-relay -v
```

On start it prints one line, `LISTEN udp=<addr> http=<addr> stats=<addr> wt=<addr> wt_cert_sha256=<hex> stun=<addr>` (the bound addresses, `stats=`, `wt=` and `stun=` empty when off; `wt_cert_sha256=` only with `-dev-cert`; use `-udp 127.0.0.1:0` for a free port), which scripts and tests read.

Every flag can also be set from the environment as `VNET_RELAY_<NAME>` (upper case, `-` becomes `_`: `VNET_RELAY_MAX_MEMBERS=4`); the command line wins.

| Flag | Default | Meaning |
|---|---|---|
| `-udp` | `:7777` | UDP listen address; empty disables native clients |
| `-http` | `:8080` | HTTP listen address; empty disables WebSocket. Serves `/vnet` and `/healthz`, and `/rooms` and `/rooms.json` with `-rooms` |
| `-max-members` | 8 | members per room, creator included (2..253; `10.0.0.254` and `.255` are reserved) |
| `-max-rooms` | 1000 | rooms at once |
| `-max-sessions` | 20000 | members at once (also caps open WebSockets and WebTransport connections, together) |
| `-max-wt` | 4000 | WebTransport (QUIC) connections at once, with or without a session, from anywhere. Each costs roughly 150 to 250 KB of memory, far more than a WebSocket, so this cap is separate from (and below) `-max-sessions`; see [sizing](#sizing-webtransport) |
| `-max-sessions-per-ip` | 128 | members at once per source address (IPv6: per /64). Everyone behind one NAT shares it, carrier-grade NAT included |
| `-max-rooms-per-ip` | 16 | rooms created and still alive per source address |
| `-max-ws-per-ip` | 128 | open WebSockets per source address |
| `-max-pending-ws-per-ip` | 32 | WebSockets per source address that have not entered a room yet. Browsers refused here (HTTP 503) retry for about 4 s |
| `-ipv6-prefix-factor` | 4 | an IPv6 /48 may hold this many times the per-address caps in total, so many /64s of one subscriber cannot take the whole relay |
| `-ws-queue-bytes` | 65536 | bytes queued per WebSocket client before its datagrams are dropped (worst-case memory is roughly this times the number of stuck clients) |
| `-room-idle` | 30m | close a room that has carried no data for this long |
| `-direct` | `on` | `off` keeps members from setting up [direct paths](#direct-paths-webrtc) with each other |
| `-session-timeout` | 15s | drop a member silent for this long |
| `-keepalive` | 5s | keepalive interval suggested to clients |
| `-client-pps`, `-client-bps` | 600, 600000 | per-client sustained packet and byte rates (bursts are twice that) |
| `-handshake-rate`, `-handshake-burst` | 20, 50 | room create/join attempts per second per source IP. Many players behind one NAT share this |
| `-origins` | `*` | allowed `Origin` hosts for WebSockets and WebTransport sessions, comma separated |
| `-wt` | off | UDP listen address for WebTransport (HTTP/3), e.g. `:4433` or `:443`. Needs `-wt-cert` and `-wt-key`, or `-dev-cert` |
| `-wt-cert`, `-wt-key` | | the TLS certificate chain and key (PEM) for `-wt`; re-read when the files change (checked at most once a minute, on a handshake), so a renewal needs no restart. A pair that fails to load is ignored and the old one is kept |
| `-dev-cert` | off | **development only**: generate a 13-day ECDSA P-256 certificate and print its SHA-256 (the page passes it as `serverCertificateHashes`). The hash changes at every start and the certificate expires after 13 days (the relay warns from the sixth day and logs an error once it has expired). A warning is logged if `-wt` is not a loopback address |
| `-dev-cert-names` | | extra host names or IP addresses for the `-dev-cert` certificate (`localhost`, `127.0.0.1` and `::1` are always there) |
| `-max-wt-per-ip` | 128 | QUIC connections per source address, with or without a session. Counted from the moment the Initial packet is accepted; shared by everyone behind one NAT |
| `-max-pending-wt-per-ip` | 32 | of those, the ones that have not entered a room yet (including connections that never send an HTTP/3 request) |
| `-wt-queue-bytes` | 65536 | bytes of datagrams queued per WebTransport client before its datagrams are dropped (and at most 512 datagrams) |
| `-stun` | off | UDP listen address of the relay's own STUN server, e.g. `:3478`; members with direct paths on are told about it. See [direct paths inside your network](#direct-paths-inside-your-network) |
| `-stun-lan` | none | the relay's addresses on your network, at most two, comma separated: `192.168.1.10` or `192.168.1.10:3478`, `[fd00::10]:3478`. IP addresses only; without a port, the port of `-stun`. Needs `-stun` |
| `-stun-lan-for` | `private` | who is told them: `private` (players seen under a loopback, link-local or private address: RFC 1918, `fc00::/7`), `all`, or a comma-separated list of prefixes in which `private` may stand too, e.g. `private,2001:db8:1::/48`. Needs `-stun-lan` |
| `-rooms` | off | serve the [room list](#room-list) on the `-http` listener (`/rooms`, `/rooms.json`); needs `-http` |
| `-rooms-info` | on | `-rooms-info=false`: show no line of text written by players |
| `-rooms-link-sites` | none | sites that a room's Join link may lead to, comma separated, e.g. `https://play.example.org,http://localhost:8000` |
| `-trust-forwarded-for` | off | use the rightmost `X-Forwarded-For` entry (of the last such header line; a port beside it is ignored) as the client IP (only behind a proxy you control) |
| `-ban-file` | none | addresses that may neither make nor join a room; see [the operator's ban list](#the-operators-ban-list) |
| `-stats` | off | serve `/stats` on this address, e.g. `127.0.0.1:8081` |
| `-v` | off | log room creation and closure (the ban list is logged about without it) |

The public HTTP listener serves only `/vnet` and `/healthz` (and the room list with `-rooms`); the WebTransport listener serves only `CONNECT /vnet`. `/stats` (counters as JSON: rooms, members, frames, drops by reason, path validations, and `members_sent`, the [lists of who is in a room](../doco/relay-protocol.md#members) sent to members that ask, and `members_removed`, `bans_made`, `bans_refused`, `joins_refused_banned`, `joins_refused_locked` and `joins_refused_password` for [what hosts decide](#what-a-rooms-host-can-do), of which `members_removed` and `joins_refused_banned` also count what the [ban list](#the-operators-ban-list) does) is **off by default**: give `-stats` a private address (localhost or an internal interface) to turn it on.

### What a room's host can do

The player who made a room can remove and ban players, lock it, give it a password and close it ([`doco/integration.md`](../doco/integration.md#the-hosts-controls)); there is nothing to switch on. A ban goes by the address the relay sees and is kept in memory for as long as the room; it is logged only with [`-ban-file`](#the-operators-ban-list). A room's password is likewise kept in memory only, and is in no log, page or `/stats`; over `-udp` and plain `ws://` it crosses the network readably, as the room code does. Wrong passwords are counted per address (IPv6: per /64, and per /48 at `-ipv6-prefix-factor` times as many): ten, then one every 10 s. **One person who guesses locks out everybody at that address, with the right password too**, so where the relay sees one address for all (below) one guesser shuts the door on everybody; the host can then take the password off or lock the room instead (a new password does not help: the count stays). A ban is only as good as that address: behind a reverse proxy set `-trust-forwarded-for` (and let nothing reach the relay past the proxy), and with Docker use `--network host` or a setup that keeps the source address. Where everybody looks like one address, the host's ban is refused, since it would be of the host too.

### The operator's ban list

`-ban-file /etc/vnet-relay/banned` (or `VNET_RELAY_BAN_FILE`) keeps addresses out of the whole relay. Hosts cannot add to it.

```
# one address or prefix per line
192.0.2.7            # this IPv4 address
198.51.100.0/24
2001:db8:1:2::/64    # what an IPv6 player usually has
2001:db8:7::9        # this one address, not its /64
```

- Blank lines and `#` comments (also after an address) are skipped; CRLF line ends are fine. Each line is taken as written: a single address is that address only. Bits set behind a prefix's length are ignored (`198.51.100.7/24` is `198.51.100.0/24`), and an IPv4-mapped IPv6 address means the IPv4 one. At most 1 MiB.
- A listed address is answered `ERROR(BANNED)` (`VNET_EBANNED`) when it makes or joins a room. Members on a new list are removed, as a host removes one: a member's address is the one it joined from and, over UDP, the one it is at then. A host who is removed leaves its room to the others, as a host who leaves does. A member is not followed to a listed address over UDP: what it sends from there is dropped, and it times out. The room page and STUN are not affected.
- The file is looked at every 10 s, and needs no restart or signal. **Change it by writing a new file and renaming it over the old one**, so that the relay never reads half of it. (A file changed in place is left until it has been at rest for 2 s, and is taken as it is after 30 s if it never is.) A file system that hangs stops the reading only, not the relay. **At the start** a file that is missing or has a bad line stops the relay, which names the line. **Later** such a file changes nothing: the list in force stays, and the log says so once. To lift all bans, empty the file; removing it does not.
- With Docker, mount the **directory** the file is in: a mounted single file stays the old one when an editor replaces it.
  `docker run ... -v /etc/vnet-relay:/etc/vnet-relay:ro vnet-relay -ban-file /etc/vnet-relay/banned`. The relay runs as user 65534, who must be able to read it.
- **It goes by the address the relay sees.** Behind a proxy with `-trust-forwarded-for` that is the forwarded one; do not list the proxy's own address, which is what a request without the header counts as. Behind a proxy without that flag, or with Docker's port forwarding, everybody has one address, and listing it removes and refuses everybody.

**Addresses in the log (for your privacy notice).** With `-ban-file`, and only then, every ban by a room's host is logged as `a host has banned 192.0.2.7` (an IPv6 address as its /64), with neither room code nor name, so that the line's address can be copied into the file. A ban that adds nothing to its room is not logged, and the whole relay logs at most 100 such lines at once and then one every 10 s. **So a flood of bans can hide real ones**; the next line that is logged says how many were not. The relay logs no players' addresses otherwise.

### Direct paths (WebRTC)

Two browser players who both have direct paths on (`vnet_config.direct`, vnet 0.6.0 or later) can exchange datagrams over WebRTC, without the relay. That is faster and takes their traffic off the relay, and it **shows the two players each other's IP address**, which the relay otherwise hides. It is off unless the game turns it on, and the relay cannot turn it on for them.

The members set such a path up with messages to each other that the relay forwards like any other `DATA` (destination port 0; [`doco/relay-protocol.md`](../doco/relay-protocol.md#peer-control-messages)). With `-direct=off` (or `VNET_RELAY_DIRECT=off`) the relay drops those and counts them as `direct_blocked` in `/stats` (vnet 0.9.0's echoes, by which a game measures the round trip to each player, go the same way and are dropped too); everyone then stays on the relay, and no game datagram is affected, because nothing can send one to port 0. A member's own port-0 frames, to its own address, still pass.

**The limit of `-direct=off`:** it stops vnet's own signalling. It cannot stop a modified client from sending its address to others inside ordinary game datagrams.

#### Direct paths inside your network

Two PCs in one subnet find each other by themselves. Two in **different subnets of one site** usually do not: a browser does not tell a page its LAN address, and the address a STUN server out on the internet sees is your router's, which many routers do not turn around. A STUN server inside your network sees the LAN address, and the relay can be it. For a relay at home, on `192.168.1.10`, reached as `relay.example.org`:

```sh
./vnet-relay -wt :4433 -wt-cert fullchain.pem -wt-key privkey.pem \
    -stun :3478 -stun-lan 192.168.1.10
```

Keep to port 3478 (443, 5349 and 19302 are fine too): browsers block some others, such as 53 and 5060, and players then do without the relay's server. The relay warns about those when it starts. Allow the port (UDP) to the relay from every subnet with players, and UDP between those subnets. To also serve players outside, forward UDP 3478 on the router as you forward the relay's other ports (without it they use the game's STUN server only, as before). Games and pages need no change (vnet 0.8.0 or later in the page).

Members are told two things: a STUN server under the host name of the relay URL they use, and, if `-stun-lan-for` covers them, the addresses in `-stun-lan`. A player's browser then offers its LAN address to the other players of the room who have direct paths on, so **they learn it**, besides the public one.

- The relay goes by the address it sees a player under. Players at home who use the public name may show up under your **public** address: many routers put it on what they turn around. They are then not told, and get no direct path. Add that address: `-stun-lan-for private,203.0.113.1/32`. If it changes, use `all`, which tells players from the internet the relay's LAN address too. (A router that puts its LAN address, or keeps the player's, needs nothing, and nor does a site whose own DNS gives the relay's LAN address for the name.) To check, ask the game: one that shows `vnet_get_peer_info()` (vnet 0.9.0) says "a STUN server on your own network may help" for a pair that it may (not every such pair: see the [table of reasons](../doco/integration.md#when-there-is-no-direct-path)). Or open `chrome://webrtc-internals` in a second tab during a game: the servers listed for the connection should include the address from `-stun-lan`.
- Behind a reverse proxy, use `-trust-forwarded-for`. If the relay cannot tell (a proxy without that header, Docker's port forwarding), everybody looks private and is told the LAN address. Players with public addresses on your own network, as with IPv6, need their prefixes in `-stun-lan-for`.
- A relay elsewhere (a VPS) sees your public address like any STUN server, so this does not help. Run a STUN server of your own at home (another vnet-relay with `-udp "" -http "" -stun :3478` does) and have the game name it in `vnet_config.ice_servers`.
- In Docker's default bridge network the STUN server may see Docker's address instead of the player's. Use `--network host`.
- On a machine with several addresses an answer can leave from another one than was asked, and the browser drops it. Name the address: `-stun 192.168.1.10:3478`.
- Chrome plans to ask the user before a page may use WebRTC on the local network.

`/stats` has `stun_requests`, `stun_replies`, `stun_refused` (over 20 a second for one address, or 5000 in all) and `stun_malformed`. The server answers STUN Binding requests only; it is no TURN server.

If `/stats` shows `panics` > 0, restart the relay soon: a recovered panic is not guaranteed to have left its state consistent.

Datagram drops in the relay's own queues are counted: `wt_datagram_drops` (a WebTransport client could not take datagrams as fast as they came, or one did not fit), `ws_queue_drops` (the same for WebSocket) and `wt_rx_queue_drops`: datagrams **from** a WebTransport client dropped because the relay's own receive queue (512 datagrams or 512 KiB per client) was full, which means the hub's forwarding was held up for a long burst. All three should stay at 0 for a game's traffic. Only quic-go's own receive queues (below, deepened to 1024) drop silently, and only if the relay's reader goroutine is starved.

### quic-go is vendored (two constants changed)

`go.mod` replaces `github.com/quic-go/quic-go` with `third_party/quic-go`, v0.59.0 with its tests, examples and integration tests removed and **two constants raised to 1024**:

- `http3/state_tracking_stream.go`, `streamDatagramQueueLen` (32 upstream): the datagrams received for one WebTransport session;
- `datagram_queue.go`, `maxDatagramRcvQueueLen` (128 upstream): the datagrams received on one QUIC connection.

Upstream drops a received datagram **silently** when its queue is full, and a game's step sends dozens in a burst: with the stock queues a 255-datagram burst from one client lost part of its tail in most runs of a tight loop and in 9 of 60 browser runs, even with a relay goroutine that does nothing but read (`wt.go`'s `datagramReader`; the forwarder is separate, behind a queue of the relay's own (512 datagrams or 512 KiB), so a busy hub cannot make quic-go drop). The newest quic-go (v0.65.0) still has 32 and 128. The two edits are marked `VNET PATCH`; `TestWebTransportBurstOfDatagramsFromOneClientIsNotLost` fails without them. To move to a newer quic-go, copy it over, strip the tests, and reapply the two constants (an upstream option to size these queues would make the copy unnecessary).

## Room list

With `-rooms` the relay serves a page of the rooms whose creators asked to be shown: `/rooms` (HTML, no scripts, reloads itself) and `/rooms.json`. Each has the game's name, the number of players, a line of text, the room code and, if allowed, a **Join** link. A room that its host has locked says so and has no link, and one with a password says that it has one (`"locked"` and `"password"` in the JSON). `?game=NAME` shows one game. A room is on it only if its game asks; the protocol is described in [`doco/relay-protocol.md`](../doco/relay-protocol.md#room-listing).

```sh
vnet-relay -rooms -rooms-link-sites https://play.example.org
```

- **What strangers write appears on your site.** Game names and texts come from players. They are shown as text only, but they can still say anything. `-rooms-info=false` drops the free text; `/rooms` is off entirely without `-rooms`.
- **Join links** lead only to the sites in `-rooms-link-sites`: each entry is `http://` or `https://`, a host and an optional port, nothing after it. A bad entry stops the relay at start-up. Without the flag there are no links. Name only sites you trust to treat a link's parameters as untrusted input.
- **Behind a proxy**, pass the two paths as well, and keep `-trust-forwarded-for` so that the page's request limit (5/s per address, burst 20) counts visitors and not the proxy.

  Caddy:

  ```
  relay.example.org {
      reverse_proxy /vnet 127.0.0.1:8080
      reverse_proxy /rooms 127.0.0.1:8080
      reverse_proxy /rooms.json 127.0.0.1:8080
  }
  ```

  nginx (beside the `location /vnet` [below](#tls-wss-in-front-of-the-relay)):

  ```
  location ~ ^/rooms(\.json)?$ {
      proxy_pass http://127.0.0.1:8080;
      proxy_set_header X-Forwarded-For $remote_addr;
  }
  ```

The page changes within a few seconds of a room changing (the relay keeps what it collected for 2 s, and tells caches to keep it 1 s).

## WebTransport (HTTP/3 datagrams)

WebTransport lets a browser send **unreliable datagrams** to the relay, so one lost packet does not hold up the ones behind it (as a lost TCP segment does for a WebSocket). It is the better transport for client/server games and for lockstep play on lossy links, but it needs more from the host than a WebSocket does; see the comparison table in the [top-level README](../README.md#transports-and-fallbacks). The browser backend `VNET_BACKEND_RELAY_AUTO` uses it where it works and falls back to the WebSocket where it does not, so **keep the WebSocket endpoint running**.

### Development: a certificate pinned by hash

```sh
./vnet-relay -udp :7777 -http :8080 -wt 127.0.0.1:4433 -dev-cert
# 2026/10/28 23:10:39 WebTransport DEVELOPMENT certificate (local trials only, NOT FOR PRODUCTION): SHA-256 f5da9d11..., valid 312h0m0s from now, a new one at every start; ...
# LISTEN udp=[::]:7777 http=[::]:8080 stats= wt=127.0.0.1:4433 wt_cert_sha256=f5da9d11...
```

The page gives that hash to the browser (`serverCertificateHashes`); vnet takes it in `vnet_config.relay_cert_sha256`:

```c
cfg.backend = VNET_BACKEND_RELAY_AUTO;
cfg.relay = "ws://127.0.0.1:8080/vnet";            // the WebSocket fallback
cfg.relay_wt = "https://127.0.0.1:4433/vnet";      // the WebTransport URL (derived from a wss:// relay)
cfg.relay_cert_sha256 = "f5da9d11...";             // dev only; NULL in production
```

Chromium needs **no flags** for this (checked with Chromium 153 under Playwright: `new WebTransport("https://127.0.0.1:PORT/vnet", {serverCertificateHashes: [...]})` connects to a loopback relay in a default launch, headless included). The browser accepts a certificate by hash only if it is X.509v3, valid now, **valid for less than two weeks**, and not RSA; `-dev-cert` makes a 13-day ECDSA P-256 certificate, so a relay left running for more than about two weeks needs a restart. **The certificate, and so its hash, is new at every start**: a page built with yesterday's hash cannot connect after a restart (it falls back to the WebSocket under `RELAY_AUTO`); read the hash from the `LISTEN` line or the log each time, as `scripts` and the browser tests do. The relay logs a warning from the sixth day on and an error once the certificate has expired, and a warning at start-up if `-wt` is not bound to a loopback address. Never use `-dev-cert` for players. The page must be a secure context (`https://` or `http://localhost`).

### Production

1. **A real certificate** for the relay's host name, from any public CA: Let's Encrypt via certbot, Caddy's or another ACME client's certificate files, or your own. Give the relay `-wt-cert fullchain.pem -wt-key privkey.pem`; it re-reads the files when they change, so renewals need no restart (and no `serverCertificateHashes`; leave `relay_cert_sha256` NULL). The relay does not do ACME itself: it would have to answer challenges on TCP 80 or 443, which on a typical host belong to the reverse proxy.
2. **Open a UDP port** in the firewall and the cloud security group: `-wt :443` if the host has no other HTTP/3 server on UDP 443 (binding 443 needs `CAP_NET_BIND_SERVICE`, or run the relay on `:4433` and use that port in the URL), and make sure it is **UDP**, not TCP. Corporate networks and some mobile carriers block outgoing UDP/443; those clients fall back to the WebSocket by themselves after `wt_timeout_ms` (3 s).
3. **Same host name, two transports.** With the WebSocket behind Caddy/nginx on TCP 443 (above), `wss://relay.example.org/vnet` and a relay serving WebTransport on UDP 443 (or the port given in `relay_wt`) share a name; `VNET_BACKEND_RELAY_AUTO` with `relay = "wss://relay.example.org/vnet"` derives `https://relay.example.org/vnet` for WebTransport. A different port needs `relay_wt = "https://relay.example.org:4433/vnet"`. A general-purpose reverse proxy cannot be assumed to forward WebTransport (HTTP/3 extended `CONNECT` plus datagrams): this relay terminates QUIC itself, and that is the configuration that was tested.
4. **UDP socket buffers.** quic-go asks the kernel for 7 MiB buffers and logs a warning if it does not get them. On Linux: `sysctl -w net.core.rmem_max=7500000 net.core.wmem_max=7500000` (persist it in `/etc/sysctl.d/`). Without it the relay still works, with less headroom under bursts.
5. **Per-address limits and NAT.** The relay sees the QUIC connection's source address (there is no `X-Forwarded-For` for UDP), so `-max-wt-per-ip` and `-max-pending-wt-per-ip` count everyone behind one NAT together, exactly like the WebSocket ones. A client over a limit is refused at the QUIC level and falls back to the WebSocket. `-max-wt` bounds all WebTransport connections together, whoever they come from (see [sizing](#sizing-webtransport)).
6. **Origins.** `-origins game.example.org` restricts both WebSocket and WebTransport sessions to pages from that host. The default (`*`) allows any page, as for WebSockets: the relay holds no ambient credentials.
7. **Docker**: add `-p 4433:4433/udp` and mount the certificate directory read-only (the image is `scratch`; it contains no certificates, and it runs as uid 65534):

   ```sh
   docker run --rm -p 7777:7777/udp -p 8080:8080 -p 4433:4433/udp \
       -v /etc/vnet-relay/certs:/certs:ro vnet-relay \
       -wt :4433 -wt-cert /certs/fullchain.pem -wt-key /certs/privkey.pem
   ```

   **File permissions.** Let's Encrypt's `privkey.pem` is `0600 root`, which uid 65534 cannot read, and `live/` holds symlinks into `archive/`, which a single-directory mount does not carry. So do not mount `/etc/letsencrypt/live/...` directly; give the relay a copy it can read, refreshed by a certbot deploy hook (certbot runs it after every renewal; the relay notices the new files within a minute, no restart):

   ```sh
   #!/bin/sh
   # /etc/letsencrypt/renewal-hooks/deploy/vnet-relay.sh   (chmod +x)
   set -eu
   d=/etc/vnet-relay/certs
   install -d -m 750 -o root -g 65534 "$d"
   install -m 644 -o root -g 65534 "$RENEWED_LINEAGE/fullchain.pem" "$d/fullchain.pem"
   install -m 640 -o root -g 65534 "$RENEWED_LINEAGE/privkey.pem"   "$d/privkey.pem"
   ```

   (Run it once by hand with `RENEWED_LINEAGE=/etc/letsencrypt/live/relay.example.org` to create the first copy.) Without Docker, run the relay as its own user and give that user's group read access to the same copy, or use `setfacl -m u:vnet:r`. The private key then exists in two places: treat `/etc/vnet-relay/certs` like `/etc/letsencrypt`.
8. **Watch the expiry.** The relay logs a `WARNING` at every handshake (at most once an hour) when its certificate has less than 7 days left, and an `ERROR` once it has expired: a renewal that silently fails shows up as WebTransport clients falling back to the WebSocket, and in the log. Browsers refuse an expired certificate.

### Sizing WebTransport

A WebTransport member is a QUIC connection with several goroutines and buffers, not just a socket entry. Measured on one relay process (load generator on the same machine, 100-byte payloads): **about 150 KB per connection** with 1000 mostly idle clients (1 packet per second each: 157 MB resident in all) and **about 250 KB per connection** at 30 packets per second per client (200 clients: 60 MB, 56% of one core, against 9 MB and 9% for UDP). A connection can also hold up to 128 KiB of QUIC receive window and 64 KiB of queued outgoing datagrams. For received datagrams, the relay's own queue holds at most 512 KiB, and only while the hub's forwarding is held up; quic-go's two queues (1024 datagrams each, about 1.5 MB each at the maximum size) fill only if the relay's reader goroutine is starved, which a host that is not overloaded does not do. Budget **250 KB to 300 KB per connection** for normal traffic, and keep the worst case in mind (about 3.5 MB per connection with every queue full, so `-max-wt` 4000 bounds it at about 14 GB in theory):

| `-max-wt` | memory to budget |
|---|---|
| 1000 | about 300 MB |
| 4000 (default) | about 1.2 GB |
| 10000 | about 3 GB |

`-max-sessions` (20000) is shared with WebSockets and would allow 5 GB of WebTransport connections, which is why `-max-wt` is lower and separate: the per-address caps alone do not bound it (157 addresses at 128 connections each, or about 40 IPv6 /48s, can hold the lot indefinitely). Size `-max-wt` to the host, and remember the CPU: every datagram is one encrypted packet and one system call. A client refused by `-max-wt` or by a per-address cap falls back to the WebSocket, so a full WebTransport relay degrades into a WebSocket one rather than failing.

### What happens to a WebTransport member that goes quiet

The relay pings every connection (QUIC keep-alive) and QUIC's idle timeout is `session-timeout` (15 s), so a vanished client is dropped within about 15 s, and an idle but connected member (a hidden tab) is kept, as with WebSocket pings. See [`doco/relay-protocol.md`](../doco/relay-protocol.md#webtransport).

## TLS (`wss://`) in front of the relay

A page served over HTTPS may only open `wss://` connections, so production needs TLS. The relay speaks plain HTTP and expects a reverse proxy to terminate TLS and forward `/vnet` only (and `/rooms` and `/rooms.json` if you serve the [room list](#room-list)).

**Caddy** (certificates are automatic):

```
relay.example.org {
    reverse_proxy /vnet 127.0.0.1:8080
}
```

Browsers then connect to `wss://relay.example.org/vnet`. Start the relay with `-http 127.0.0.1:8080 -trust-forwarded-for` so the per-address limits see real client addresses (Caddy sets `X-Forwarded-For` itself, and the relay trusts the rightmost entry, which is the one the proxy wrote).

**nginx:**

```
location /vnet {
    proxy_pass http://127.0.0.1:8080;
    proxy_http_version 1.1;
    proxy_set_header Upgrade $http_upgrade;
    proxy_set_header Connection "upgrade";
    proxy_set_header X-Forwarded-For $remote_addr;   # set, not appended: nothing the client sent gets through
    proxy_read_timeout 1h;
}
```

Native clients do not use TLS or the proxy: open the UDP port (7777 by default) in the firewall. The UDP path is not encrypted (see the security notes in the protocol document).

**Limits that players behind one address share (for game developers, e.g. Bit Riot brief 12):** every cap above is per source address, so a classroom, a LAN party or a carrier-grade NAT with many players on one public address shares one budget (also the ten wrong [room passwords](#what-a-rooms-host-can-do), after which nobody there gets in with the right one either, until it has refilled): 128 members, 16 rooms, 128 open WebSockets and 32 sockets that have not entered a room yet at any instant, and the same two numbers again for WebTransport (128 QUIC connections, 32 of them not yet in a room), 20 new handshakes per second (burst 50). A browser that is refused retries by itself for about 4 s (the relay answers 503 and the browser backend retries); a native client gets `ERROR(LIMIT)` (`VNET_ELIMIT`) for the caps on members and rooms. Raise the flags if you expect more, and run the relay behind `-trust-forwarded-for` so that browsers behind a proxy are counted by their own addresses.

Other notes:

- One relay process is one failure domain: a restart drops all rooms (clients see `VNET_ECLOSED` within one keepalive interval).
- Capacity: one core handles the 200-client load test (50 rooms of 4, 30 packets per second each) at about 10% CPU and 6 MB of memory over UDP, 23% and 21 MB over WebSockets; see `scripts/loadtest.sh`.
- Run it unprivileged. It needs no files and no outbound connections.

## Development

```sh
cd relay && go vet ./... && go test -race -count=1 ./...
go test -run XXX -fuzz FuzzHandleUDP -fuzztime 30s .      # the fuzz targets: FuzzHandleUDP, FuzzHandleWS, FuzzHandleWT, FuzzSTUN
scripts/loadtest.sh                                         # from the repo root: 50 rooms x 4 clients x 30 pps
```

The hub is transport-agnostic (`hub.go`); the UDP loop is `server.go`, the WebSocket handler `ws.go`, WebTransport `wt.go`, the STUN server `stun.go` (certificates: `certs.go`; `conn.go` is the interface the hub sees a stream transport through). Tests use a fake clock for timeouts and rate limits (no sleeping) and real sockets for interoperability. The WebTransport tests have two layers: `wt_test.go` runs the relay against a fake session (a datagram queue that blocks, a control stream stuck in `Write`, overlapping writes, hostile bytes), `wt_e2e_test.go` uses real QUIC with webtransport-go clients that accept the development certificate by hash.
