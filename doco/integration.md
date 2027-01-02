# Integrating vnet into a game loop

For the person wiring vnet into a game for the first time (Bit Riot's native lockstep and browser netplay, or a port of an existing net driver). The reference for each call is [`include/vnet.h`](../include/vnet.h); the relay's wire format is [`relay-protocol.md`](relay-protocol.md). This page is what is scattered between them: the order of calls, the states, the traps.

vnet gives you **unreliable, unordered datagrams of at most `VNET_MAX_DATAGRAM` (1100) bytes**. Everything below follows from three rules: nothing blocks (with two named exceptions), nothing runs unless you call `vnet_poll()`, and no datagram is ever guaranteed to arrive.

## The per-frame sequence

Once per game frame, in this order:

```c
vnet_poll(v);                                      /* 1. pump: I/O, impaired datagrams, keepalives */

vnet_status_info st;
int state = vnet_status(v, &st);                   /* 2. where are we? (see the state machine) */

if (state == VNET_STATUS_READY) {
    uint8_t buf[VNET_MAX_DATAGRAM];
    vnet_addr from;
    for (;;) {                                     /* 3. drain until EAGAIN */
        int n = vnet_recvfrom(v, sock, buf, sizeof buf, &from);
        if (n >= 0) handle_packet(&from, buf, (size_t)n);
        else if (n == VNET_EAGAIN || n == VNET_EIO) break;   /* nothing more / transient: next frame */
        /* VNET_EMSGSIZE: that datagram was consumed (a bug in your buffer size); carry on */
    }
}

game_logic();                                      /* 4. */
/* 5. sends: */
int rc = vnet_sendto(v, sock, pkt, len, &peer);
/* rc >= 0: accepted. VNET_EAGAIN / VNET_EIO: it was dropped; carry on. */
```

Points that have bitten other projects:

- **Poll in every state, including menus, loading screens and "waiting for players".** A relay context sends its keepalives from `vnet_poll()`; the relay drops a UDP member that has been silent for 15 s, and a lockstep peer's own timeout (about 10 s) is shorter than that. Impaired datagrams are released by `vnet_poll()` too.
- **Drain the socket every frame.** A receive queue that fills drops datagrams, like a real network: `rx_queue_len` (loopback and relay backends, default 128 per socket) and the kernel's buffer (UDP; vnet asks for 256 KiB, which holds several hundred small datagrams on a stock Linux, up to the system's `rmem_max`).
- **`VNET_EAGAIN` and `VNET_EIO` from `vnet_sendto()` are a dropped packet, on every backend**: the OS send buffer is full, the network is unreachable for a moment, the WebSocket has too much buffered, or the browser's WebTransport datagram queue is stalled (the oldest write unsettled for 250 ms, or 512 queued; a burst of datagrams within one task is not a reason: over WebTransport, from 0.5.0, a burst up to the cap of 512 is accepted, and vnet sets the browser's own queue to 64 datagrams when the session opens, so a page that never idles is not throttled to one datagram per task. A relay built before 0.5.0 drops the tail of a burst of more than 32 datagrams from one client, without counting it). WebSocket still drops past 64 KiB buffered in one task, about 59 maximum-size datagrams). `VNET_EAGAIN` is counted in `vnet_stats.tx_dropped` (0.5.0), so a game can see its drops without checking every return value. A protocol that repeats what is unacknowledged (D7, and Bit Riot's lockstep) needs no special handling; never tear down a session for it. `VNET_EMSGSIZE` and `VNET_EINVAL` are bugs in the caller.
- A negative code you do not know is an error, but treat `VNET_EAGAIN` and `VNET_EIO` as transient (future versions may add codes).
- `vnet_recvfrom()` with a buffer smaller than the datagram returns `VNET_EMSGSIZE` and **consumes** the datagram. Always receive into a `VNET_MAX_DATAGRAM` buffer.
- A context and everything on it must be used from one thread at a time.

## The status state machine

Every backend answers `vnet_status()`; only relay backends ever leave `READY`'s neighbourhood. UDP and loopback are `READY` from the start, so one driver works on all of them.

| State | Meaning | `vnet_open` | `vnet_sendto` | `vnet_recvfrom` | `vnet_local_addr` |
|---|---|---|---|---|---|
| `CONNECTING` | relay: opening the transport, entering a room | works (ports are local) | `VNET_ENOTCONN`, nothing is queued | `VNET_EAGAIN` | `VNET_ENOTCONN` |
| `READY` | usable. Relay: in a room, `st.room` and `st.self` (10.0.0.N) are set | works | works | works | works |
| `FAILED` | final; `st.error` says why | works | `VNET_ENOTCONN` | `VNET_EAGAIN` | `VNET_ENOTCONN` |

`CONNECTING` becomes `READY` or `FAILED` and never goes back. `FAILED` is final.

Failure reasons: `VNET_ENOROOM` (no such room code), `VNET_EROOMFULL`, `VNET_ELIMIT` (a server or rate limit; also too many wrong passwords), `VNET_ETIMEDOUT` (no answer in `relay_timeout_ms`, or the relay went silent while you were polling), `VNET_ECONNREFUSED` (cannot reach the relay; for a WebSocket also a relay that is down), `VNET_ECLOSED` (the relay ended your session: it timed out, restarted, or the room closed), `VNET_EREMOVED` (the [host removed you](#the-hosts-controls)), `VNET_ELOCKED` (the host has locked or closed the room), `VNET_EPASSWORD` (the room has a [password](#a-private-room), and this was not it), `VNET_EBANNED` (your address is banned), `VNET_EPROTO` (version mismatch or a misbehaving relay), `VNET_EMSGSIZE` (WebTransport cannot carry a full-size datagram). `st.transport` names what is in use ("udp", "loopback", "relay-udp", "relay-ws", "relay-wt").

### What to do on `FAILED`

Destroy the context and make a new one: `vnet_destroy(v)`, `vnet_create()`, `vnet_open()` for every port again, and re-resolve `room-host:PORT` (a new context usually gets a new address). A reconnecting peer is a **new** context with a new virtual address; old datagrams may still reach the old address's next owner, so identify peers by a token of the game's own, not by address, and put a session id in your packets. Show the reason (`vnet_strerror(st.error)`) and let the player retry. Do not retry in a tight loop: `VNET_ELIMIT` includes the relay's handshake rate limit.

A relay restart ends every room, so a match cannot be resumed through it.

### Showing the connection

While `CONNECTING` show "connecting"; give up yourself after a time that suits the UI (`relay_timeout_ms`, default 10 s, bounds the handshake). With `VNET_BACKEND_RELAY_AUTO` in a browser the WebTransport attempt can add up to `wt_timeout_ms` (3 s) before the WebSocket one starts: show `st.transport` once `READY`. It names the way to the relay only; which players are reached directly is per player, see [direct paths](#direct-paths-between-players-webrtc).

Lobby numbers from the status: `st.max_members` (the room's limit, so the lobby can refuse a seventh player with the right message), `st.relay_rtt_ms` (the latest `KEEPALIVE` round trip to the relay; -1 until the first answer, which comes one keepalive interval after `READY`, so start it early with a smaller `keepalive_ms` if the lobby shows it; 0 on UDP and loopback). The relay RTT is one leg: a peer-to-peer RTT through the relay is about the sum of the two peers' legs, and your game's own ping/pong measures it exactly. Use the relay figure only as a floor before any peer has answered.

## Main-loop skeletons

### SDL (native)

```c
while (running) {
    SDL_Event e; while (SDL_PollEvent(&e)) { /* ... */ }
    net_frame(&game);              /* the per-frame sequence above */
    update(&game);
    render(&game);
    /* vsync or SDL_Delay as usual; vnet adds no sleep of its own */
}
```

### A headless peer or dedicated server

Instead of `nanosleep(1 ms)`, sleep until something can have arrived:

```c
for (;;) {
    vnet_wait(v, 5);               /* UDP and relay-UDP; returns 1 early if a datagram may be waiting */
    net_frame(&game);              /* still poll and drain: wait receives nothing */
    tick_if_due(&game);
}
```

`vnet_wait(v, ms)` returns 1 (something may be ready; can be spurious), 0 (timeout, or a deadline of the context is due: an impaired datagram's release, a relay keepalive or handshake retransmission) or a negative code. **Poll after it either way.** It is the one call that blocks, by name; loopback and the browser backends return `VNET_ENOTSUP` (use `VNET_ENOTSUP` as "fall back to your own sleep"). It assumes the context's clock runs in real time.

### Emscripten (browser)

```c
static void frame(void *arg) { net_frame(arg); update(arg); render(arg); }
int main(void) {
    /* ... vnet_create() with VNET_BACKEND_RELAY_AUTO ... */
    emscripten_set_main_loop_arg(frame, &game, 0, 1);   /* requestAnimationFrame */
}
```

Nothing blocks in a browser: the connection is made by events between frames, and `vnet_poll()` moves what they queued into your sockets. Allocation: vnet itself allocates nothing in steady state, but Emscripten's WebSocket glue, vnet's WebTransport and WebRTC glue and the browser allocate for every message.

## Hidden browser tabs

A tab in the background stops `requestAnimationFrame` altogether and runs timers at about 1 Hz. Two facts make that survivable:

1. **The session survives.** The relay keeps a WebSocket or WebTransport session alive for as long as the connection answers its pings, and browsers answer those by themselves. vnet does not read a pause as a dead relay: if more than one keepalive interval passes between two `vnet_poll()` calls it restarts its silence and handshake clocks and sends a `KEEPALIVE` at once. A page that comes back after a minute is still in its room. (Natively the same logic covers a debugger or a sleeping laptop, but over UDP the relay itself drops a member that was silent for 15 s, so a longer pause ends in `VNET_ECLOSED` as soon as the first `KEEPALIVE` is answered.)
2. **Network events are not throttled, so poll from them, as well as from a timer.** Set `vnet_config.wake`; the WebSocket and WebTransport transports, and direct paths, call it from the browser event that queues a frame or changes their state:

```c
static void on_wake(void *user) {
    (void)user;
    /* Do NOT call vnet from here. Only arrange for a poll: */
    emscripten_async_call(poll_and_step, NULL, 0);    /* or set a flag, or postMessage */
}
cfg.wake = on_wake;
```

The callback is called from browser events only (never from inside a vnet call), at any time between `vnet_create()` and `vnet_destroy()` (never after); it must not call any vnet function and must not block, and it may be called many times for one poll (coalesce with a flag). Native backends never call it.

**The wake does not replace a timer.** Frames and state changes call it; vnet's own timers do not, because they are not events: a failed WebSocket connect is retried (with backoff) only inside `vnet_poll()`, the WebTransport-to-WebSocket fallback deadline, the handshake timeout and the keepalives likewise, and a connection that never delivers a frame never wakes you. A page that polls from wake-ups alone stays `CONNECTING` forever behind a relay that is slow to refuse. So keep a **timer-driven poll** (`emscripten_async_call` re-arming itself, `setTimeout`, about once a second is plenty) running alongside the wake, and let the wake poll *sooner*. Mind the throttling: a hidden tab's timers run at about 1 Hz, and after about five minutes hidden Chrome's intensive throttling can run them as rarely as once a minute (Bit Riot brief 12 has the details). That is enough for vnet (a gap of more than a keepalive interval is treated as sleep and the session survives, point 1), and it is why the wake matters: the game itself keeps stepping from the network events, which are not throttled.

In a WebSocket page, control frames overtake queued datagrams (they have a queue of their own so that a burst of datagrams cannot push them out): an `ERROR(CLOSED)` can be seen before datagrams that arrived earlier, which are then of no use because the session has ended. Under D7 nothing is owed to a lost datagram.

`examples/wake_probe.c` and `tests/browser/wake_browser.test.js` are a working page with no main loop at all, a 1 Hz safety timer and a wake that schedules each poll (the exchange itself is driven by the wake-ups; the timer is there for vnet's own timers), and a page whose loop is frozen.

Keeping a lockstep game stepping in a hidden tab (what to simulate when) is Bit Riot brief 12's business; this is the hook it needs.

## Direct paths between players (WebRTC)

In browser builds, two players of a room can exchange datagrams directly (a WebRTC data channel) instead of through the relay ([brief 16](16-direct-peer-paths.md)). Turn it on in the config:

```c
cfg.direct = settings.allow_direct ? VNET_DIRECT_AUTO : VNET_DIRECT_OFF;   /* off is the default */
```

Nothing else changes: the same addresses, the same calls, the same size limit. vnet tries a direct path to every member the game exchanges datagrams with, so a game with a host gets a star and a peer-to-peer game a mesh. Pairs that cannot connect, or where one side is native, older or has it off, stay on the relay. A path that dies falls back to the relay by itself and is tried again later. That also goes for one that dies without a sign (a firewall, a lost Wi-Fi): after about a second without a message both players send through the relay, and if the path works again within some seconds it is simply used again. While nothing else is sent on a path, vnet sends a ping of a few bytes on it five times a second.

**It shows players each other's IP address. Ask the player.** The relay hides every member's address from the others; a direct path cannot. Any player who joins the room with direct paths on can learn the address of every other player who has them on, and somebody who knows an address can find out roughly where it is or flood the connection. Rooms are open to anyone with the code, so "only friends join" is not something vnet can promise. So:

- Leave it off unless the player has agreed. A good setting says what it does: *"Allow direct connections (faster; shares your IP address, and on your own network your local address, with other players)"*.
- Apply a change at once with `vnet_set_direct(v, VNET_DIRECT_OFF)` or `(v, VNET_DIRECT_AUTO)`; no reconnect is needed.
- A player who has it off never reveals an address, and nobody starts sending them one. (One case is left: the relay gives the address of a player who leaves to the next one who joins, and does not tell the others. Someone who was just setting up a path with the player who left can send the newcomer the rest of its messages, for a few seconds. The newcomer's vnet throws them away.)

**It contacts a third party.** To find out its public address a browser asks a STUN server, which therefore learns the player's IP address (and nothing about the game). The default is Cloudflare's, `VNET_DEFAULT_STUN`. It is contacted only when direct paths are on **and** another player in the room has agreed to one.

Since 0.8.0 the relay can be a STUN server too ([`-stun`](../relay/README.md#direct-paths-inside-your-network)). A browser build then asks its relay for it and uses it **in addition** to the servers below; the game sets nothing. To choose the game's own:

```c
vnet_ice_server mine = {.url = "stun:stun.example.org:3478"};
cfg.ice_servers = &mine; cfg.ice_server_count = 1;    /* your own server; copied by vnet_create() */
cfg.ice_servers = &mine; cfg.ice_server_count = 0;    /* none of the game's: the relay's, if it has one */
```

If your privacy notice lists who receives players' addresses, add the server.

### When there is no direct path

The game goes on through the relay, and `vnet_peer_path()` says `VNET_PATH_RELAY` (or `VNET_PATH_PROBING` during an attempt). That is normal and no error. Since 0.9.0 `vnet_get_peer_info()` says why, as a number (`why`) and in an English sentence (`vnet_why_string(why)`):

| `VNET_WHY_` | What happened | What can be done |
|---|---|---|
| `NONE` | the path is direct, or no attempt has ended yet (none is made before the two exchange datagrams) | nothing |
| `OFF_HERE` | this context has direct paths off | turn them on (`vnet_config.direct`). In a native build that changes nothing: it then reads `NO_WEBRTC_HERE` |
| `NO_WEBRTC_HERE` | this build or page cannot make one: a native build, or a browser that has not let the page make a single connection | a browser build, in a browser with WebRTC not blocked by a setting or an extension |
| `OFF_THERE` | the other player has them off | that player turns them on, unless theirs is a native build with `direct` off: there turning it on changes nothing |
| `NO_WEBRTC_THERE` | the other player's build or page cannot | as `NO_WEBRTC_HERE`, there |
| `REFUSED` | the other side said no and not why: vnet 0.6.0 to 0.8.0 | turn direct paths on there, or update its page to see the reason |
| `NO_ANSWER` | nothing came back: a vnet before 0.6.0, a relay with `-direct=off`, or a game that is not polling | update that page; the relay's operator allows direct paths |
| `NO_STUN_HERE` | no STUN server answered this browser | allow UDP out from this network; name a server that answers (`ice_servers`) |
| `NO_STUN_THERE` | the other browser offers no address that works outside its own network | the same, there |
| `SAME_SITE` | both are behind one public address and found no way to each other: often different subnets of one site | a STUN server inside the site may help: the relay's [`-stun` and `-stun-lan`](../relay/README.md#direct-paths-inside-your-network), with UDP allowed between the subnets. It does not when the shared address is a carrier's or a VPN's and the two are not on one network, nor when one subnet keeps its players apart (guest Wi-Fi, a firewall on one of the machines): there the network or the firewall has to change, or they stay on the relay |
| `BLOCKED` | both offered usable addresses and nothing got through | a firewall that blocks UDP between them, or routers that do not allow it (below). Often nothing: the relay does the job |
| `LOST` | it was direct and broke; it is tried again | nothing; if it stays, the next attempt says more |
| `FAILED` | something else: no resources, an unusable description, an attempt that ended before it could tell, one player with IPv4 addresses only and the other with IPv6 only | nothing; see the log |

The reason is a **best guess**, made from the addresses the two browsers offered each other: a failed connection does not say why it failed. Show it; do not decide anything by it. It is that of the latest attempt that ended, stays while the next one runs, and goes when a path is up; `OFF_THERE`, `NO_WEBRTC_THERE`, `REFUSED` and `NO_ANSWER` go as soon as the other side offers a path itself. No IP address is in it, nor in the log.

`attempts` counts the attempts that failed in a row, paths that broke soon after they came up included. It stops at 5, after which vnet no longer tries by itself, and is 0 while there is a direct path.

The usual causes in more detail:

- **One of the two has it off**, is a native build, or uses a vnet before 0.6.0; or the relay runs with `-direct=off`.
- **A firewall blocks UDP** between them.
- **Their NATs do not let them through.** Some routers and mobile carriers give every connection its own outside port, so the address the STUN server reported is of no use to the other player. A TURN server is the usual answer; vnet has none, because the relay does the same.
- **They are on one site but in different subnets**, and the relay is not set up for it. Browsers normally do not tell a page the machine's LAN address. They give a random name ending in `.local`, which the other browser looks up by multicast DNS, and that does not cross a router. What is left is the way through the public address, which many routers do not turn around inside. So two PCs in one subnet can get a direct path and two in different subnets not, without any firewall. **The fix is a STUN server inside the site**, which sees the LAN addresses: a relay there started with `-stun` and `-stun-lan` ([how](../relay/README.md#direct-paths-inside-your-network)); the page needs vnet 0.8.0, the game no change. Each player's LAN address then becomes visible to the other players of the room who have direct paths on. With a relay elsewhere, run a STUN server at home and name it in `ice_servers`. UDP between the subnets must be allowed in any case.

While the two players still exchange datagrams, vnet tries again by itself: 2 s after the loss of a path that had lasted at least 30 s, otherwise after 30 s and then twice as long each time. After five failures in a row it stops, until the other player's side starts an attempt or the network changes.

### Each player's round trip

Set `vnet_config.peer_rtt = 1` and `vnet_get_peer_info()` gives `rtt_ms` for each player the game exchanges datagrams with: the round trip to that player's game, by the way datagrams go at that moment, direct or through the relay. -1 means not known.

```c
vnet_peer_info pi;
if (vnet_get_peer_info(v, &player, &pi) == VNET_OK)
    show(player, pi.rtt_ms, pi.path, pi.why ? vnet_why_string(pi.why) : "");
```

vnet sends a small echo every 2 s for each of these players (at most 10 a second in all, so with more than 20 players the turns are longer), through the relay as a message of its own or on the direct path with a ping. The relay counts them against its per-client limits like any frame. The other side needs vnet 0.9.0, and answers whatever its own settings; with an older one, with a relay started with `-direct=off` (which drops the echoes that go through it), or without game traffic, `rtt_ms` stays -1.

- It is measured from poll to poll, so a frame of each side's loop is in it, and a game that polls rarely shows as far away. A hidden page that polls once a second may show nothing, or a second more.
- It is smoothed (each new sample counts a quarter), starts afresh when the path changes, and is -1 again after 10 s without an answer.
- `VNET_IMPAIR` delays the game's datagrams, not the echoes: `rtt_ms` does not show it.
- It is not `relay_rtt_ms`, which is this client's own leg to the relay.

**Round-trip times change when the path does.** Going direct usually shortens them; dropping back to the relay lengthens them again, at any moment. A game that measures once (a lockstep input delay chosen in the lobby, say) must allow for a drop back, or it runs slow until it measures again. `vnet_peer_path(v, &peer)` returns `VNET_PATH_RELAY`, `VNET_PATH_PROBING` (through the relay, while a direct path is being tried, or while one that has gone silent is watched) or `VNET_PATH_DIRECT` and is cheap enough to call every frame: remember the last value and measure again when it changes. Around a change, datagrams can overtake each other or get lost, as ever.

**Keep polling.** A player whose game does not call `vnet_poll()` for over a second (a level loads, a debugger) looks dead to the others: they send through the relay meanwhile and return to the direct path about half a second after the game goes on; after 15 s they give the path up, and it is set up again later. A page in the background gets no animation frames, so with a main loop driven by those alone the same happens. With the wake callback ([above](#hidden-browser-tabs)) every ping wakes the page and the path stays in use. vnet does not take its own standstill for silence of the others. The price: a page that polls only about once a second needs several seconds, not one, to notice that a path has gone silent, and what it sends until then is lost.

**A player who has left has no direct path.** Since 0.10.0, on a relay of 0.9.0 or newer, vnet closes its path to a player the relay says has gone: at once to one the [host removed](#the-hosts-controls), and to others once the list says so. A path of the last three seconds, or one set up after the list, may be the next player's at that address: where the list shows nobody there, it is closed once it is three seconds old, unless a list names somebody first; where it shows a new player, it is left. So a modified client keeps nothing for longer than that, removed or not. It asks the relay for the list for this, also with `vnet_config.members` off. With an older relay nothing says who has left, and a modified client that keeps its path can pass for the next player at its address: a game that cares should put its own session id or authentication inside its datagrams.

For the lobby or a debug screen, `vnet_get_stats()` counts `direct_tx_datagrams`, `direct_rx_datagrams`, `direct_up`, `direct_failed` and `direct_down`. `VNET_IMPAIR` applies to direct datagrams too. Native builds accept `VNET_DIRECT_AUTO` and stay on the relay, so one config serves every build; a backend without a relay refuses it (`VNET_EINVAL`).

The relay's operator can forbid direct paths ([`-direct=off`](../relay/README.md#direct-paths-webrtc)); the game then simply stays on the relay.

## Who is in the room

Since 0.9.0, on a relay of 0.9.0 or newer, a game can be told who is in its room and when somebody comes, leaves or is lost, instead of working it out from silence. It asks for it:

```c
cfg.members = 1;                       /* at vnet_create(); relay backends */
```

and drains the notices each frame, after `vnet_poll()`:

```c
vnet_member_event e;
vnet_poll(v);
while (vnet_next_member_event(v, &e)) {
    if (e.type == VNET_MEMBER_JOINED)
        player_joined(e.member.addr, e.member.id, e.before);
    else                               /* VNET_MEMBER_LEFT */
        player_left(e.member.addr, e.member.id, e.why);
}
```

| `why` | meaning |
|---|---|
| `VNET_LEFT_BYE` | it left the room (`vnet_destroy()`) |
| `VNET_LEFT_CLOSED` | its connection closed: a closed or crashed page |
| `VNET_LEFT_TIMED_OUT` | the relay gave it up: nothing was heard from it, or it stopped taking what was sent to it |
| `VNET_LEFT_REMOVED` | the [host removed it](#the-hosts-controls), or closed the room (since 0.10.0) |
| `VNET_LEFT_UNKNOWN` | too many came and went since you last looked to tell, or a newer relay gives a reason this vnet does not know |

Later versions of vnet may add reasons: take a value you do not know as `VNET_LEFT_UNKNOWN`.

For a lobby, `vnet_members(v, out, cap)` returns how many are in the room, this player included, and writes up to `cap` of them, by address. It returns `VNET_EAGAIN` while that is not known yet, and `VNET_ENOTSUP` if it never will be as things stand: no relay backend, `members` off, or the relay has not answered (it is too old, or its answers are being lost; vnet goes on asking every 30 s). The game then falls back on its own timeouts, as before.

Keep your own timeouts in any case. A closed tab or a crashed page is reported within about a second. Where nothing tells the relay, it has only silence to go by:

- a pulled cable, lost Wi-Fi or a killed native program takes up to about 15 s (over WebSocket sometimes less, if the room is sending a lot);
- a silent WebTransport member takes 15 to 20 s, because QUIC counts its 15 s from the last exchange or keep-alive;
- **closing or killing the whole browser** sends nothing over WebTransport, so the others hear `VNET_LEFT_TIMED_OUT` only after about 18 to 20 s. Closing one tab is not the same thing.

### Leave when the page goes

A browser game should call `vnet_destroy()` from its page's `pagehide` handler, so that the others are told at once that the player left (`VNET_LEFT_BYE`):

```c
EMSCRIPTEN_KEEPALIVE void game_leave(void) {
    vnet_destroy(game.net);   /* NULL is allowed */
    game.net = NULL;          /* the main loop must look at this and use it no more */
}
```

```js
// (the page can go before the game has loaded)
addEventListener('pagehide', () => { if (Module._game_leave) Module._game_leave(); });
addEventListener('pageshow', (e) => { if (e.persisted) Module._game_join_again(); });
```

What it brought in tests on one machine: a Firefox page reloaded over WebTransport, `CLOSED` after 7.7 s became `BYE` after 0.3 s; Firefox closed as a whole, `TIMED_OUT` after 18.5 s became 0.3 s (one run); a reloaded Chromium page was reported as `BYE` at once. Closing the whole of Chromium was not helped (one run). When a page is reloaded or left for another, Firefox has closed a WebSocket before `pagehide` runs, so there the others hear `CLOSED`, at once; closing the tab gives `BYE`. It is best effort, and your timeouts stay.

`pagehide` also fires, with `event.persisted` true, for a page that the browser keeps and may show again (the back/forward cache). Leave then too: such a page does not run, and its connection is not one to count on. If it is shown again (`pageshow` with `persisted`), create a new context and join again; the player is a new one, with a new id.

What a game has to know:

- **A change of transport looks like a new player.** With `VNET_BACKEND_RELAY_AUTO`, a page that enters over WebTransport and then falls back to WebSocket is seen as `JOINED`, `LEFT`, `JOINED`.
- **A stay is an address and an id.** A freed address goes to the next player who joins; the id tells them apart. A player who comes back (a reloaded page, say) is a new player, with a new id.
- **It need not be the old address, nor in that order.** The old connection may close only after the new page is in the room: Firefox over WebTransport took 6 to 9 s to close a reloaded page's connection. You then hear of the new player first, at another address, and of the old one's leaving later.
- **The notices are the difference** between the room now and what you have been told, so nothing queues up. Somebody who came and went between two looks is not reported, and every `LEFT` there is comes before any `JOINED`. `before` is 1 for those who were already there when you first heard.
- **A datagram can still arrive shortly after its player's `LEFT`,** and one from a new player before its `JOINED`: notices and datagrams come by different ways.
- **With direct paths, "lost" is the relay's view.** Two browsers may still hear each other for a while after the relay has lost one of them. That one's own context becomes `FAILED`, so it is out all the same.
- **The host is `10.0.0.1`.** Its `LEFT` means the match has no host any more.
- **Nothing else is learned** about a member: the address in the room, the id and how it left. No IP addresses, no names.
- After `FAILED`, nothing is known: `VNET_EAGAIN` and no notices. `vnet_status()` has the reason.

## The host's controls

Since 0.10.0, on a relay of 0.10.0 or newer, the player who made the room (`10.0.0.1`) can remove a player, ban one, lock the room, put a password on it and close it. Nobody else can, and nobody can once the host has gone. The host names a player as the [list of who is in the room](#who-is-in-the-room) does, so it wants `cfg.members = 1`; it is never given anybody's IP address.

```c
vnet_remove_member(v, &player, 0);   /* out, may come back */
vnet_remove_member(v, &player, 1);   /* out, and their address is refused */
vnet_clear_bans(v);
vnet_lock_room(v, 1);                /* nobody new in; 0 opens it again */
vnet_set_password(v, "swordfish");   /* new joiners must give it; NULL: none */
vnet_close_room(v);                  /* everybody else out, and nobody in */
```

The calls only queue. Drain the results each frame, after `vnet_poll()`:

```c
vnet_host_result r;
while (vnet_next_host_result(v, &r))
    show_host_result(r.what, r.result, r.member.addr);
```

| `result` | what to tell the host |
|---|---|
| `VNET_HOST_DONE` | done |
| `VNET_HOST_BAN_SHARED` | banned; others in the room share the address and cannot come back if they drop out (lifting the bans lets them) |
| `VNET_HOST_BAN_OWN` | removed, but not banned: it is the host's own address (a household, a LAN, a relay that cannot tell players apart) |
| `VNET_HOST_BAN_FULL` | removed, but not banned: 64 bans already |
| `VNET_HOST_BAN_GONE` | not banned: they had left too long ago |
| `VNET_HOST_UNSUPPORTED` | no answer: an older relay, where nothing was done, or a stalled connection |
| `VNET_HOST_REFUSED` | the relay would not (also: unlocking a closed room) |

A relay up to 0.9.0 does not answer: after five tries, a second apart, the waiting calls are `UNSUPPORTED`, and later ones at once. That says there was no answer, not that nothing was done: a connection that stalls for five seconds looks like an old relay. An answer that comes after all replaces the result if the game has not collected it, and ends the "at once". A relay that has answered before is asked for as long as it takes.

### A lock

A lock refuses joiners (`VNET_ELOCKED`); nobody who is in is put out. **Who loses the connection is out too**: there is no rejoin yet, so a game that locks at the start of a match must offer the host to unlock. A removed player who was not banned can come back whenever the room is open.

### A private room

Give the password when the room is made, and **show the room code only once the result is in**:

```c
cfg.password = host_password;        /* 1 to 24 bytes; NULL or "" = none */
vnet *v = vnet_create(&cfg, &err);

/* each frame, after vnet_poll() */
vnet_host_result r;
while (vnet_next_host_result(v, &r))
    if (r.what == VNET_HOST_PASSWORD) {
        if (r.result == VNET_HOST_DONE) show_room_code();
        else private_room_failed();  /* the room exists, and it is open */
    }
```

The room exists, without a password, from the moment it is made; vnet sends the password as the first thing after that. A relay up to 0.9.0 never has one (`UNSUPPORTED`): a game that promised a private room must then not show the code, and should offer to carry on with an open room or to leave. Such a room is never listed, also not after `vnet_set_password(v, NULL)`, which is `UNSUPPORTED` itself there: to be listed, make a new room without a password. A stalled connection also says `UNSUPPORTED`; leave and make a new room. The room is not put on the relay's page before the password is in force: `vnet_status()` says `VNET_LISTING_PENDING` until then, and `VNET_LISTING_UNSUPPORTED` if it failed.

A joiner gives what the player typed in the same field. `VNET_EPASSWORD` means the room has a password and this was not it (or none was given): ask for it, and make a new context with it. So a game need not know beforehand which rooms have one. After ten wrong ones from one address the relay answers `VNET_ELIMIT`, and then takes one more every 10 s. A password given for a room that has none does no harm.

**One person who guesses locks out everybody at their address**, with the right password too: a household, a school, and everybody where the relay sees one address for all (a proxy without `-trust-forwarded-for`, Docker's port forwarding). The same goes, at four times as many tries, for an IPv6 /48. What helps: the host takes the password off, or locks the room and lets them in later. Changing the password does not help, as the count stays.

```c
if (st.error == VNET_EPASSWORD) {
    vnet_destroy(v);
    cfg.password = ask_player_for_password();
    v = vnet_create(&cfg, &err);
}
```

The password can be changed or taken away at any time with `vnet_set_password()`; who is in stays in. It is **no secret from the network**: it goes to the relay as the code does, readable on the way over UDP and `ws://`. Tell players not to use one that they use elsewhere. Never put it in a [join link](#the-join-link): links end up in histories and logs. The relay keeps it in memory only and shows it nowhere.

**Offer remove before ban.** What the others see:

- The removed player's context is `FAILED` with `VNET_EREMOVED`: show that, not "the room closed". With `vnet_close_room()` it is `VNET_ECLOSED`, and a later joiner gets `VNET_ELOCKED`. A banned joiner gets `VNET_EBANNED`.
- Everybody else gets `VNET_MEMBER_LEFT` with `VNET_LEFT_REMOVED`, and is not told whether it was a ban. vnet closes any direct path to the removed player, at the latest after three seconds.
- A player whose game is older than 0.10.0 gets `VNET_ECLOSED` when removed and `VNET_EPROTO` when refused. It cannot give a password, so it cannot join a room that has one.

**What a ban cannot do:**

- It lasts as long as the room, no longer.
- It goes by address (an IPv6 address by its /64), so it hits everybody behind that address who joins later: a school, a household, many customers of one mobile carrier.
- A VPN, mobile data, a new address from the provider, or IPv4 in place of IPv6 get round it. WebTransport may use one of the two and WebSocket the other, so this can happen by itself.
- It does not tell players apart where the relay cannot: a proxy without [`-trust-forwarded-for`](../relay/README.md#tls-wss-in-front-of-the-relay), Docker's port forwarding. There the host shares the address and nobody is banned.
- If the host reaches the relay another way than the rest (a native program over UDP, the browsers behind a proxy that hides them), one ban shuts out every newcomer, until the bans are lifted.

Somebody who has left by the time the relay gets the call is "done", and the next player at that address is not touched. A ban still takes them if they are among the latest eight to leave, so leaving first does not dodge it, unless a script goes in and out faster than the host can click; longer gone than that it is `VNET_HOST_BAN_GONE`. If the player you ban has come back already, as another id, the answer is `VNET_HOST_BAN_SHARED`: look who has just joined.

Closing a room with more than nine players: only the latest eight departures carry a reason, so the host's notices for the others say `VNET_LEFT_UNKNOWN`.

## Showing your room on the relay's page

A relay can show a page of the games on it (`/rooms`, and the same as `/rooms.json`), with the number of players, the game's name, a line of text and a **Join** link ([brief 17](17-room-list.md)). The room's creator asks for it:

```c
vnet_listing l = {0};
l.listed = settings.public_game;       /* off by default: ask the player */
l.game = "Doom";                       /* required: 1 to 32 bytes of printable ASCII */
l.info = "MAP01 co-op";                /* up to 100 characters of UTF-8, or NULL */
l.max_players = 4;                     /* shown beside the count; 0 = not shown */
l.host_not_playing = 0;                /* 1 for a dedicated server */
l.join_url = join_url;                 /* or NULL, see below */
cfg.listing = &l;                      /* at vnet_create() ... */
vnet_set_listing(v, &l);               /* ... or at any time; NULL takes the room off */
```

**A listed room is public.** Anyone who sees the page can join (unless it is locked, or has a password: the page says which, and a locked room has no link; the page behind the link of a room with a password has to ask for it), so it is a setting the player understands, such as *"Show this game on the relay's public page"*, and it is off unless they turn it on.

Call `vnet_set_listing()` again whenever something changes (the map in the text, the mods in the link), as often as is convenient: the same content does nothing, and changes go out at most one every 2 s, each after the relay has answered the one before. The relay counts the players itself. The text limits are refused, not cut (`VNET_EINVAL`), so cut your own strings first, at a character boundary.

`vnet_status()` tells what happened, for the host's screen:

| `listing` | meaning |
|---|---|
| `VNET_LISTING_NONE` | not listed: the relay has confirmed it, or nothing was ever sent |
| `VNET_LISTING_PENDING` | asked, not yet answered in full. The room may already be on the page, with a change (or its removal) on its way |
| `VNET_LISTING_LISTED` | on the page, as last asked; see `listing_refused` for parts that are not |
| `VNET_LISTING_UNSUPPORTED` | this relay has the page off, or has not answered: it is too old, or its answers are being lost. The game goes on as before. Also: the room was to have a [password](#a-private-room) and has none, so it is not announced |

"No answer" does not prove the relay is old, and the room may be on its page, so vnet goes on asking every 30 s and the state recovers when an answer arrives. Do not tell the player "your game is not public" on `UNSUPPORTED` alone; offer the setting to turn it off, which works in every state.

Taking the room off (`vnet_set_listing(v, NULL)`) goes at the next `vnet_poll()`, whatever else is going on, and is repeated until the relay confirms it. Keep polling until the state is `NONE` if it matters (leaving the room, `vnet_destroy()`, takes it off too).

`listing_refused` has `VNET_LISTING_NO_INFO` (the operator shows no text) and `VNET_LISTING_NO_LINK` (the operator allows no link to that site).

### The join link

`join_url` is where a browser joins this room, with `{code}` where the room code goes, for example `https://play.example.org/doom/?join={code}`. The relay shows it only if its operator has listed the site (`-rooms-link-sites`, see [`relay/README.md`](../relay/README.md#room-list)). It is at most `VNET_MAX_JOIN_URL` (1024) bytes, and it carries **whatever the page needs to start the same game**: mod files, map, game mode. For example, for a page that takes a repeated `data=` parameter:

```js
var parts = publicMods.map(function (u) { return 'data=' + encodeURIComponent(u); });
parts.push('join={code}');                 // plain text, after everything else
var joinUrl = location.origin + location.pathname + '?' + parts.join('&');
```

**Do not put `{code}` through `URLSearchParams` or `encodeURIComponent()`.** They turn it into `%7Bcode%7D`, which is not the placeholder, and vnet refuses the link (`VNET_EINVAL`). Build the other parameters first and append `join={code}` as text.

If the mods or the map change during the session, call `vnet_set_listing()` again with the new link.

**The link is as public as the room.** Name only files anyone may fetch. A link to files that only the host may have (registered game data, say) must not be listed: leave those out, or leave out the link.

**The page behind the link must treat its address as untrusted.** Anyone can write a room's link, or type one. So:

- load files only from the page's own site or its own catalogue, never from an arbitrary address found in the link, and check what you load;
- treat names, maps and numbers as input: check them, and never put them into the page as HTML;
- do not take the relay from the address. A stranger's room could then send your players to a relay of theirs. (`examples/shell.html` does, because it is a test page.)

The relay checks only the form of the link and its site; the parameters are passed on byte for byte. A browser may still write one differently in its address bar (an apostrophe in the query becomes `%27`), so read them decoded, with `URLSearchParams`: decoded, they are unchanged.

## Setup details

- **Ports.** `vnet_open(v, 0)` picks an ephemeral port; `vnet_local_addr(v, s, &a)` tells you which. UDP sockets are bound to all local addresses, so tell peers `127.0.0.1:port` or your real address (the wildcard is what `vnet_local_addr` shows). Test harnesses should open port 0 and publish the result instead of fixing numbers.
- **One backend constant for every build.** Use `VNET_BACKEND_RELAY_AUTO` and fill both `relay` (the `wss://host/vnet` URL, used by browser builds) and `relay_udp` (`host:port`, used by native builds); no `#ifdef __EMSCRIPTEN__` is needed.
- **DNS.** `vnet_create()` with a relay *host name* resolves it with `getaddrinfo()` inside the call, which can freeze a frame for the resolver's timeout. Recommended: resolve once, at settings-load time or on a worker thread, with `vnet_resolve_host("relay.example.org:7777", VNET_FAMILY_ANY, &addr)`, turn the result into a numeric string with `vnet_addr_to_string()` and pass *that* as `relay_udp`. A numeric address never blocks. (`vnet_resolve()` itself is numeric-only and never blocks; the other blocking call is `vnet_wait()`.) A game connecting directly (`--join host:port`) can use `vnet_resolve_host()` the same way instead of its own lookup.
- **The clock.** `vnet_time(v)` is the context's clock in ms: the system monotonic clock, `vnet_config.clock` if you supplied one, or the loopback network's virtual clock. Do RTT and timeout arithmetic with it so the same code runs on virtual time in tests.
- **Direct UDP across the internet** (`VNET_BACKEND_UDP`) has no hole punching or STUN: one side needs a forwarded port. The relay is the answer when neither has one. (The [direct paths](#direct-paths-between-players-webrtc) of relay rooms are for browsers.)

## Testing

- **Loopback** (`VNET_BACKEND_LOOPBACK`): any number of peers in one thread, virtual time, exact repeatability. Drive it with `vnet_loopback_network_step(net, ms)`; a datagram becomes receivable when its *destination* polls.
- **Impairment** on any backend: `vnet_config.impair`, or `VNET_IMPAIR="lat=80,jit=20,loss=5,dup=1,reorder=3,burst=2,blen=5,seed=7"` in the environment (it replaces the configured value unless `ignore_env`). **Give every process its own `seed=`**: the default seed is 0, so otherwise all peers lose the same packets. A multi-process test should set it per process (`seed=<player number>`). It applies to what a context *sends*, never to handshakes or keepalives.
- **Change conditions mid-test** with `vnet_set_impair(v, &imp)`: 500 ms of `loss_pct = 100` and then `vnet_set_impair(v, NULL)`. Datagrams already delayed stay queued and are released on schedule. Call it again with the same `seed` to replay a pattern. **Burst loss** (`burst_pct`, `burst_len`; `burst=`, `blen=`) is a two-state model counted in packets: the thing a lockstep input delay is actually chosen against, which uniform loss at 5% or 20% does not show.
- A context is cheap: a test that wants a fresh network creates new contexts rather than reusing one after `FAILED`.

## Vendoring without CMake

For a build system that cannot use `vnet::vnet` (a GNU make project such as jfbuild/jfSW, say). vnet is 19 C files and one header with no dependencies:

- Add **all** of `src/*.c` to your build. Include paths: `-Ivnet/include -Ivnet/src`. Language: C11. (The browser-only files, `relay_ws.c`, `relay_wt.c` and `direct_rtc.c`, compile to `VNET_ENOTSUP` stubs natively, and `relay_udp.c` and `udp.c` to stubs under Emscripten, so the list does not change per platform.)
- POSIX: define `_POSIX_C_SOURCE=200809L` for those files (`_DARWIN_C_SOURCE` on macOS). Windows: link `ws2_32` and define `_WIN32_WINNT=0x0601` and `WIN32_LEAN_AND_MEAN` for them. Emscripten: link `-lwebsocket.js` (no ports are needed).
- Your own sources include `vnet.h` only (valid C and C++).
- `cmake/banned.h` is a developer-build guard for vnet's own development; do not copy it.
- Pin the version you copied (`vnet_version()` at run time says which one is linked), and re-copy `src/` and `include/` together.

A `pkg-config` file and a single-file amalgamation are not provided.

## API stability

- From **0.3.0** on, 0.x releases are **additive only**: new functions, error codes, backends and config/status/impairment fields. New fields go at the **end** of `vnet_config`, `vnet_impair`, `vnet_status_info` and `vnet_stats` (`tx_dropped` is the first addition to the last), so code written for an older version, with its structs zeroed or `vnet_config_init`ed, keeps its meaning **when rebuilt**. Nothing is removed, renamed or reinterpreted. This is *source* compatibility, not binary: vnet is a static library whose structs grow (an old object file would hand a new `vnet_create()` a config that is too short, and a `vnet_status()` a struct that is too small), so rebuild your code against the header of the vnet you link, and never mix a new library with objects built against an old header. Relay protocol version 1 is frozen (see [Versioning](relay-protocol.md#versioning)).
- **1.0** comes after Bit Riot's native and browser netplay (briefs 07 and 12) have consumed the API.
- **`SameMajorVersion` caveat.** The installed CMake package declares compatibility `SameMajorVersion`, which makes `find_package(vnet 0.5)` accept any 0.x. That is more generous than semver's 0.x rule (any minor may break) and than this policy (additive), and it cannot tell you a release is *older* in a way that matters to you. **Pin an exact release tag** (`GIT_TAG v0.10.0`) and bump it on purpose.
- A shared-library build, if one is ever offered, would add a `size` field to `vnet_status_info` first; as a static library it needs none.
- **Releases**: 0.1.0 core and native UDP, 0.2.0 relay and WebSocket, 0.3.0 WebTransport, 0.4.0 this API polish, 0.5.0 datagram bursts over WebTransport (adds `vnet_stats.tx_dropped`), 0.6.0 direct paths between browsers (adds `vnet_config.direct`, `vnet_peer_path()`, `vnet_set_direct()`), 0.7.0 the room list (adds `vnet_config.listing`, `vnet_set_listing()`, `vnet_status_info.listing` and `listing_refused`), 0.8.0 the relay's STUN server, for direct paths between subnets of one site (no API change), 0.9.0 join and leave notices (adds `vnet_config.members`, `vnet_members()`, `vnet_next_member_event()`) and connection details (adds `vnet_config.peer_rtt`, `vnet_get_peer_info()`, `vnet_why_string()`), 0.10.0 the host's controls (adds `vnet_remove_member()`, `vnet_clear_bans()`, `vnet_close_room()`, `vnet_next_host_result()`, the errors `VNET_ELOCKED`, `VNET_EREMOVED` and `VNET_EBANNED`, and `VNET_LEFT_REMOVED`).
