# 17 — Room list: a page of the games on a relay

- **Repo:** `VenKamikaze/vnet`
- **Branch:** `vnet/17-room-list`, from `claude`
- **Depends on:** 16
- **Status:** drafted 26 Dec 2026; the [decisions](#decisions) settled by the user on 27 Dec 2026, who also brought the join link into scope; done, 0.7.0.

## Goal

A relay can show the games that run on it at a URL of its own, for example `https://relay.example.org/rooms`:

| Game | Players | Info | Code | |
|---|---|---|---|---|
| UT2004 | 5 / 16 | Friday night instagib, beginners welcome | `T3S823` | [Join](#7-the-join-link) |

- **Players:** how many are in the game now.
- **Game:** the name of the game. The game's code sets it through a new field in the vnet client.
- **Info:** up to 100 characters of text about this game. A game can fill it in itself (map, mode); later it can be a field the player types when hosting.
- **Join:** a link that opens the game in the browser and enters that room. The game's code says where it lives; the relay's operator says which sites may be linked to.

## What exists today

- The relay knows each room's code and members, and nothing else. It has no idea which game a room belongs to.
- `/stats` gives totals only, as JSON, on a private address (`-stats`). The public HTTP listener serves only `/vnet`.
- Protocol version 1 is frozen and can only be extended by new frame types (`relay-protocol.md`, Versioning). `CREATE_ROOM`'s padding and the length of `ROOM` must not change.
- An old relay ignores an unknown frame from a member (counted as `malformed`), but over WebTransport it **closes the session** on a control frame longer than 64 bytes. 100 characters of text do not fit in one.
- `10.0.0.1` is always the room's creator, and the relay fills in who sent a frame. So "only the creator may describe the room" needs no new secret.

## Design

### 1. Nothing is listed unless both sides say so

Whoever has a code can join, so **listing a room makes it public**.

- **The game asks for it, per room.** The default is unlisted, and every existing client stays unlisted.
- **The operator turns the page on** with `-rooms`. Without it the relay stores no descriptions and `/rooms` is a 404.
- The page has no count of unlisted rooms.

### 2. The client API (additive, version 0.7.0)

```c
#define VNET_MAX_GAME_NAME 32    /* bytes, printable ASCII */
#define VNET_MAX_ROOM_INFO 100   /* characters (Unicode code points), UTF-8 */
#define VNET_MAX_JOIN_URL 1024   /* bytes, {code} included as written */

typedef struct vnet_listing {
    int listed;           /* 0 (the default): not on the relay's page */
    const char *game;     /* e.g. "UT2004"; required when listed */
    const char *info;     /* NULL or up to VNET_MAX_ROOM_INFO characters */
    int max_players;      /* the game's own limit, 0 = not shown */
    int host_not_playing; /* 1: the creator is a dedicated server, so it is
                             not counted as a player */
    const char *join_url; /* NULL, or where a browser joins this room, with
                             {code} where the room code goes:
                             "https://play.example.org/doom/?join={code}".
                             It carries whatever else the page needs to start
                             the same game, such as a list of mod files */
} vnet_listing;

/* The room's creator only. Can be called again at any time, e.g. at a map
 * change. Strings are copied. */
int vnet_set_listing(vnet *v, const vnet_listing *listing);
```

- `vnet_config.listing` (`const vnet_listing *`, at the end of the struct) sets the same from the start. With `listed` set, a `room` to join or a backend that is not a relay is `VNET_EINVAL`, as for `direct`.
- `vnet_status_info.listing` (at the end) says how it went: `VNET_LISTING_NONE` (0), `PENDING`, `LISTED`, or `UNSUPPORTED` for a relay that is too old or has the page off. Being unlisted is never an error for the game: the session goes on.
- `vnet_status_info.listing_refused` (after it) says which parts the relay does not show: bits `VNET_LISTING_NO_INFO` (the operator turned the text off) and `VNET_LISTING_NO_LINK` (the operator does not allow links to this site). The room is `LISTED` all the same.
- A game name that is empty, too long, only spaces or not printable ASCII is `VNET_EINVAL`. So is text that is too long, not UTF-8, or has characters the relay would refuse (design 4), a `max_players` outside 0 to 255, and a `join_url` that breaks the rules of design 7. Nothing is cut off silently. A joiner, or a backend that is not a relay, gets `VNET_ENOTSUP`.
- `listing` NULL, or `listed` 0, takes the room off the page; the other fields are then ignored. `info` or `join_url` `""` is the same as NULL.
- The call can come before the room is entered, and can come every frame: the same content again does nothing, and changes go out at most one every 2 s, the newest winning.

### 3. The frames

| Type | Name | From | Layout (UDP has `token[16]` after the type) |
|---|---|---|---|
| `0x08` | `LISTING` | creator | `08 rev[2] flags max_players game_len game[≤32]` |
| `0x09` | `ROOM_INFO` | creator | `09 rev[2] len[2] text[1..400]` |
| `0x0A` | `ROOM_LINK` | creator | `0A rev[2] len[2] url[1..1024]` |
| `0x83` | `LISTING_ACK` | relay | `83 rev[2] which result` |

- **`flags`:** bit 0 listed, bit 1 the host does not play, bit 2 a `ROOM_INFO` follows, bit 3 a `ROOM_LINK` follows. The relay ignores other bits. With bit 0 clear, the other bits are 0 and `max_players` and `game_len` are 0.
- **`which`:** the type of the frame that is answered (`0x08`, `0x09`, `0x0A`).
- **`result`:** 0 done; 1 refused, the content breaks a rule; 2 turned off by the operator (the page, the text, or links to this site). A client treats any other value as 1.

1. The client sends `LISTING`, at most 38 bytes (54 over UDP), which is safe with every old relay. It repeats this until the `LISTING_ACK`, one second apart. After five without an answer the status is `UNSUPPORTED`, and the client asks again every 30 s (corrected after the review of 27 Dec 2026: it used to stop for good). No answer does not prove that the relay is old: it may have listed the room while only its answers were lost, and a client that had stopped could never take the room off the page again. Any later answer counts. Result 2 is final: `UNSUPPORTED`, nothing is stored, nothing more is sent.
2. **Only after that answer** does it send `ROOM_INFO` and then `ROOM_LINK`, the long ones, if there are any, each repeated the same way. A relay that knows these frames accepts control frames of up to 512 bytes for `ROOM_INFO`, 1029 for `ROOM_LINK`, and 64 for all others as before. (The longest, a `ROOM_LINK` over UDP, is 1045 bytes, less than a full `DATA` frame.)
3. `rev` goes up with each change (starting at 1; compared as a serial number, so it may wrap), and a late copy of an old one is ignored. A repeat of the current one is answered again and changes nothing. A `ROOM_INFO` or `ROOM_LINK` counts only with the `rev` of the `LISTING` that announced it.
4. When a new `LISTING` announces a text or a link, the old one stays on the page until the new one is there, so the page does not flicker. When it announces none, the old one goes at once.
5. Once a relay has answered, it is known to know the frames. Later changes are then repeated every 2 s for as long as the session lives, and are never `UNSUPPORTED` for want of an answer.
   - A new change waits until every part of the one before has been answered. Otherwise a text that changes all the time would keep the link, which goes last, from ever being sent. The exception is a `ROOM_INFO` or `ROOM_LINK` that a relay which has answered before leaves unanswered through five tries, as on a path that loses large packets: then a waiting change goes ahead.
   - **Taking the room off the page waits for nothing**, also when the relay has not answered yet. It goes out at once and is repeated until it is answered: before the relay's first answer, every second for five times and then every 30 s; after it, every 2 s. The status is `NONE` only when that has been confirmed or nothing was ever sent; until then it is `PENDING`, and `UNSUPPORTED` after five tries without an answer from a relay that has never answered.
6. 100 characters of UTF-8 are at most 400 bytes.

`0x08` and `0x83` are the first numbers of the ranges that `relay-protocol.md` sets aside. It suggests them for `CREATE_ROOM_EXT`, which nobody has built; its proposal moves up.

### 4. What the relay does with it

- It takes both frames **only from `10.0.0.1`** and only over that member's own session.
- **It counts the players itself**, from the members of the room, less one with `host_not_playing`. A host cannot claim a full server. Bots are not members and do not count.
- A room leaves the list when it asks to, when its creator leaves (nobody can host it any more, though the room lives on) and when it closes.
- It checks everything again, as the sender may not be vnet: the game's name, and for the text valid UTF-8, the length, and no control characters (C0, DEL, C1), line breaks (U+2028, U+2029 too) or characters that change the direction of text (U+061C, U+200E, U+200F, U+202A to U+202E, U+2066 to U+2069). A bad frame changes nothing.
- One change (a new `rev`) per room every 2 s, with a burst of 5. More are ignored without an answer, so the client asks again, and counted. All these frames also count against the member's ordinary rate limits.
- With the page off it answers `LISTING` with result 2 and stores nothing.

### 5. The page

On the public HTTP listener, with `-rooms`:

- **`/rooms`**: one self-contained HTML page with no scripts at all. It refreshes every 10 s with `<meta http-equiv="refresh">`. `/rooms?game=UT2004` shows one game only (upper and lower case are the same), and says so with a link back to all games.
- **`/rooms.json`**: the same as data, for a game's own menu or website, readable from any origin:

  ```json
  {"rooms":[{"code":"T3S823","game":"UT2004","players":5,"max_players":16,"full":false,"info":"Friday night instagib","join_url":"https://play.example.org/?join=T3S823","age_s":1260}]}
  ```

  `max_players`, `info` and `join_url` are left out when there is none. `?game=` works here too. Fields may be added later.

- Both are made at most once every 2 s for each game asked for and once for all games, and the finished answer is kept, so many visitors cost no more than one. Requests per address are limited.
- `GET` and `HEAD` only.
- At most 500 rooms, those with the most players first, then the newest.
- **Never shown:** IP addresses, player names, unlisted rooms.

### 6. Safety

- **The text comes from strangers.** It is escaped by `html/template`, never made into a link, and the page has a `Content-Security-Policy` that allows no scripts, no frames around it and nothing from elsewhere.
- **Unwanted text:** the operator can turn the text off for everyone (`-rooms-info=false`), which keeps the game and the player count. There is no word filter.
- **The game name is a claim.** Any client can call itself "UT2004".
- **A listed code invites strangers.** A game that offers this to players has to say so next to the setting.

### 7. The join link

The game says where it can be joined, and the operator says which sites may be linked to. Without the second half, anybody could list a room whose "Join" leads to a site that steals passwords.

- **The game** sends a template, `join_url`, with `{code}` exactly once. The relay puts the code in. So a link always names the room it stands next to, and the game need not know the code before it can fill in the field.
- **The operator** names the sites: `-rooms-link-sites "https://play.example.org,https://doom.example.org:8443"`. The default is none, and then no room has a link. An entry is `scheme://host[:port]` and nothing more: `http` or `https`, no path, no wildcard. A bad entry stops the relay at start-up with a message that names it.
- **The check** is on the text, so that there is no gap between what the relay reads and what a browser does with it:
  - only printable ASCII, without the space and without `"`, `<`, `>`, `\`, `^`, backtick, `|`, and `{` `}` other than the `{code}`;
  - `http://` or `https://` (upper and lower case are the same), then the host and port: everything up to the first `/`, `?` or `#`;
  - that part must be one of the operator's sites, letter for letter once lower-cased and with the scheme's default port taken off. `@` in it is refused;
  - `{code}` has to come after it.
- **The game's own parameters** go through as they are: the relay does not decode, sort or judge them. Some games need them in the link:
  - Quake 2's page takes `?data=URL`, up to 16 times, for paks and zips on its own site, beside `?join=CODE`;
  - a Doom page may name PWADs, in order.

  So a template can be `https://play.example.org/quake2/?data=%2Ffiles%2Fmymod.zip&data=%2Ffiles%2Fmaps.pak&join={code}`. 1024 bytes are enough for 16 files with paths of about 50 characters. A game whose list does not fit leaves `join_url` out, or names one catalogue entry for the whole set. When the files change during the session, it calls `vnet_set_listing()` again.
- **The placeholder is plain text.** `URLSearchParams` and `encodeURIComponent` turn `{code}` into `%7Bcode%7D`, which is `VNET_EINVAL`. Build the other parameters first, then append `&join={code}`.
- **A listed link is public.** A link to files that only the host's household may fetch (Quake 2's `data=` for registered paks) must not be listed.
- **Refused** links are answered with result 2 if only the operator's list stands in the way, and 1 for anything else. The room is listed without a link.
- **A full room has no link** but says "Full": when the relay has no address left in it, or the players have reached the game's `max_players`. `full` in the JSON says the same.
- **What the check does not cover:** the rest of the address. A stranger can write any path and parameters on an allowed site. So an allowed page must not do anything harmful because of its address, which holds for every link on the web: it does not connect to a relay named there, and it loads game files only from its own site or its own catalogue, never from any address in the link. `integration.md` has to say so to game authors, `relay/README.md` to operators.
- The link has `rel="noopener noreferrer nofollow ugc"`.

## In scope

1. Relay: the frames, limits, `/rooms`, `/rooms.json`, `-rooms`, `-rooms-info`, `-rooms-link-sites`, and counters in `/stats`.
2. Client: `vnet_set_listing()`, `vnet_config.listing` and the status, over UDP, WebSocket and WebTransport.
3. Docs: `relay-protocol.md`, `integration.md`, `relay/README.md` (also how to pass `/rooms` through a proxy), the header.
4. The demo (`examples/relay_peer.c` and its page) can list its room, with a join link to its own page, as an example.

## Out of scope

- Joining a native game from the page (a link with a scheme of its own, such as `ut2004://`). The page shows the code for that.
- Names of players, map or score as fields of their own. They fit in the info text.
- One list over several relays.
- Kicking, passwords and private-match secrets.

## Tests

Each must fail without the change.

- **Relay:** unlisted by default; not from a joiner; not with another member's token; a late `rev`; too long, broken UTF-8, control and direction characters; the player count over join, leave, timeout and `host_not_playing`; gone when the creator leaves; the rate limit; 404 with the page off.
- **Page:** `<script>`, quotes and `&` in both fields come out as text; nothing of an unlisted room in either format; the JSON parses.
- **Join link:** the code is in it; none without `-rooms-link-sites`; none for another site, another port, another scheme, `site.evil.example`, `site@evil.example`, `\`, control characters, `javascript:`, no or two `{code}`, `{code}` in the host; none when the room is full; a bad entry in the flag stops the relay. 1024 bytes pass on every transport and 1025 on none. Repeated parameters, `%20`, `&`, commas and an apostrophe reach the browser unchanged and in order, in the page and in the JSON.
- **Client:** each limit; a lost frame and a lost answer; a change while one is on its way; a new session lists the room again.
- **Old and new together:** the new client on the relay of `v0.5.0` over UDP, WebSocket and **WebTransport** stays in its room and reports `UNSUPPORTED`; an old client on the new relay works and is not listed.
- **Browser:** a page hosts a listed room, and `/rooms` shows it in Chromium and Firefox. A second page **clicks Join there**, lands in the same room and exchanges datagrams with the host. The link carries two file names of the game's own, which arrive unchanged.

## Acceptance criteria

- With `-rooms`, a listed room is on the page within 3 s with its game, text and players, and the count is right within 3 s of a join or leave.
- A visitor who clicks Join on the page is in the game's room, without typing the code, and the page has every parameter the host's game put in the link.
- Without `-rooms`, or without the game asking, nothing about a room can be seen anywhere.
- All existing tests pass unchanged, and protocol version 1 keeps every existing frame.

## Decisions

Settled by the user on 27 Dec 2026. Don't reopen them inside the brief; if one turns out to be wrong, stop and raise it.

1. **Opt-in per room, off by default.** Rejected: every room on the page, which would open private games to anyone who looks.
2. **The page shows the code**, as it is the only way to join.
3. **The relay counts the players**, and the game only says whether its host is one.
4. **The game name is free text** of up to 32 characters, not a registered id.
5. **The page is off by default at the relay.**
6. **100 characters, not bytes**, so that every language gets the same room.
7. **The join link comes from the game, and only to sites the operator allows** (design 7). Rejected: the operator sets one address per game (`-rooms-link "UT2004=https://…"`), which needs relay set-up for every game; and any address the game sends, which would let a stranger's room lead visitors anywhere.
8. **Links carry the game's own parameters**, such as PWADs or paks (asked for by the user on 27 Dec 2026), so they can be 1024 bytes long.

## Follow-ups

1. **UT2004:** a "Show this game on the relay's page" checkbox, off by default, and a text field for the info on the host page. It is step 5 of that repository's `doco/01-vnet-rooms.md`.
2. **A list in a game's own menu**, from `/rooms.json`.
3. **Doom Legacy in the browser** joins with `?join=CODE`. Its page has no parameter for PWADs yet (5 Dec 2026): a joiner gets them from the host during the join. If it gets one, its `join_url` names them.
4. **Quake 2 in the browser** joins with `?join=CODE` and takes `?data=URL`. Its `join_url` has to name the public files the room needs, and leave out registered ones.

## Outcome

*Written by the implementer, 27 Dec 2026, before review.* Everything under In scope and Tests is there. Version 0.7.0.

**What landed**

- Relay: `relay/listing.go` (the frames), `relay/rooms_page.go` (`/rooms`, `/rooms.json`), the flags `-rooms`, `-rooms-info`, `-rooms-link-sites`, the counters. The page is a table that becomes cards on a phone, has a dark form, and runs no script.
- Client: `src/listing.c` (the checks and the sending), `vnet_listing`, `vnet_config.listing`, `vnet_set_listing()`, `vnet_status_info.listing` and `listing_refused`.
- Example: `relay_peer --list GAME --info TEXT --max-players N --join-url URL`; `shell.html?list=GAME` lists its room with a link to itself that carries the `file=` parameters.
- Tests: `relay/listing_test.go`, `tests/test_listing.cpp`, three cases in `tests/test_relay_integration.cpp`, `tests/browser/rooms_browser.test.js`.

**Results (Linux)**

- 412 ctest cases pass with gcc (warnings as errors), with gcc under ASan and UBSan, and with clang; the IPv6 loopback one is skipped in the container, which has no `::1`.
- `go vet`, `gofmt` and `go test -race` are clean; the three fuzz targets ran 30 s each.
- `scripts/test-browser.sh` passes with Chromium and Firefox, including Join clicked on the page, the longest text and link from a browser over WebSocket (both) and WebTransport (Chromium), and vnet 0.5.0's relay and client against the new ones.
- CI on `767a5f4` plus the docs (`696b28d`): all seven jobs pass, macOS and the MinGW smoke test and relay peer under Wine among them.
- Not tried: a phone (the narrow layout was looked at in Chromium's phone emulation), a relay behind Caddy or nginx.

**Choices the design left open**

- A `LISTING` from a member who is not the creator is ignored without an answer (and counted), as is a `ROOM_INFO` or `ROOM_LINK` with another `rev` or one nothing announced.
- A refused link leaves the room listed without a link, the old one included; a refused text leaves the old text.
- Until the relay has answered once, the client keeps repeating the first revision and sends newer content after the answer, so that the five tries are counted even for a game that changes its text every frame.
- Only valid changes are charged to the room's change limit.
- `age_s`, and "newest" in the order, are the room's age, not the listing's.
- A `?game=` that no game could have is not echoed into the page.
- The page's request limit (5/s, burst 20) is in `Config` without a flag.
- The page's CSP also has `img-src data:` for an empty icon: without one, Firefox reports the refused `/favicon.ico` in its console.

**Follow-ups**

- Those listed above.
- The page's request limit as a flag, if a busy front page needs it.

## Fixes after the first review

*27 Dec 2026.* Design 3 (items 1 and 5) and design 5 were corrected first; this is what the code does now.

- **A listing is never given up for good.** After five unanswered tries the client says `UNSUPPORTED` and asks every 30 s; a late answer counts. Only result 2 is final. Before, a room whose answers were lost for 5 s stayed public and could not be taken off.
- **Taking a room off goes at once**, mid-revision and before the first answer too.
- **One revision at a time:** a text that changed at every poll of a hidden tab kept the link from ever being sent.
- The page's answers are made once per 2 s and kept, and writing one is bounded to 10 s. (`net/http` takes the deadline off again after the response, with Go 1.24.7 and 1.27.5; a test holds it to that.)
- The page: the longest name without spaces no longer crushes the text column, stacked accents are clipped to their own box, a little space above the footer. The browser test checks widths of 390, 641, 768 and 1280 px.
- `?game=` no longer folds other letters onto ASCII; useless `-rooms-link-sites` entries stop the relay; an IPv6 address is one site however written.
- A `LISTING` refused with result 1 (a correct client cannot cause one) is `UNSUPPORTED` until the next change, and the room can still be taken off.
- `scripts/test-browser.sh` runs the relay and client of v0.6.0 as well as v0.5.0, and a v0.6.0 page on a direct path to a 0.7.0 one that lists its room.
- From the second review: a session that the client itself gives up (the relay silent, or full-size datagrams not fitting) sends one `LEAVE`, and every failed session closes its transport. Before, a browser's WebSocket stayed open, answered the relay's pings and kept the room on the page until `vnet_destroy()`.
- From the second review: a part that never arrives no longer holds up later changes for ever (design 3 item 5).

That no rendering happens under the hub's lock is from the code, not from a test.

