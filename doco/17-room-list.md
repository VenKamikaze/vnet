# 17 — Room list: a page of the games on a relay

- **Repo:** `VenKamikaze/vnet`
- **Branch:** `vnet/17-room-list`, from `claude`
- **Depends on:** 16
- **Status:** drafted 26 Dec 2026, not started. The points under [Decisions to confirm](#decisions-to-confirm) are recommendations; the user has not settled them yet.

## Goal

A relay can show the games that run on it at a URL of its own, for example `https://relay.example.org/rooms`:

| Game | Players | Info | Code |
|---|---|---|---|
| UT2004 | 5 / 16 | Friday night instagib, beginners welcome | `T3S823` |

- **Players:** how many are in the game now.
- **Game:** the name of the game. The game's code sets it through a new field in the vnet client.
- **Info:** up to 100 characters of text about this game. A game can fill it in itself (map, mode); later it can be a field the player types when hosting.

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

typedef struct vnet_listing {
    int listed;           /* 0 (the default): not on the relay's page */
    const char *game;     /* e.g. "UT2004"; required when listed */
    const char *info;     /* NULL or up to VNET_MAX_ROOM_INFO characters */
    int max_players;      /* the game's own limit, 0 = not shown */
    int host_not_playing; /* 1: the creator is a dedicated server, so it is
                             not counted as a player */
} vnet_listing;

/* The room's creator only. Can be called again at any time, e.g. at a map
 * change. Strings are copied. */
int vnet_set_listing(vnet *v, const vnet_listing *listing);
```

- `vnet_config.listing` (at the end of the struct) sets the same from the start.
- `vnet_status_info.listing` (at the end) says how it went: `NONE`, `PENDING`, `LISTED`, or `UNSUPPORTED` for a relay that is too old or has the page off. Being unlisted is never an error for the game.
- A game name that is too long or not ASCII, or text that is too long or not UTF-8, is `VNET_EINVAL`. Nothing is cut off silently. A joiner gets `VNET_ENOTSUP`.

### 3. The frames

| Type | Name | From | Layout (UDP has `token[16]` after the type) |
|---|---|---|---|
| `0x08` | `LISTING` | creator | `08 rev[2] flags max_players game_len game[≤32]` |
| `0x09` | `ROOM_INFO` | creator | `09 rev[2] len[2] text[≤400]` |
| `0x83` | `LISTING_ACK` | relay | `83 rev[2] which result` |

1. The client sends `LISTING`, at most 38 bytes, which is safe with every old relay. It repeats this until the `LISTING_ACK`, five times at most, one second apart. No answer means `UNSUPPORTED`.
2. **Only after that answer** does it send `ROOM_INFO`, the long one, and repeats it the same way. A relay that knows these frames accepts control frames of up to 512 bytes for this type, and 64 for all others as before.
3. `rev` goes up with each change, so a late copy of an old one is ignored.
4. 100 characters of UTF-8 are at most 400 bytes.

`0x08` and `0x83` are the first numbers of the ranges that `relay-protocol.md` sets aside. It suggests them for `CREATE_ROOM_EXT`, which nobody has built; its proposal moves up.

### 4. What the relay does with it

- It takes both frames **only from `10.0.0.1`** and only over that member's own session.
- **It counts the players itself**, from the members of the room, less one with `host_not_playing`. A host cannot claim a full server. Bots are not members and do not count.
- A room leaves the list when it asks to, when its creator leaves (nobody can host it any more, though the room lives on) and when it closes.
- It checks the text again, as the sender may not be vnet: valid UTF-8, the length, and no control characters, line breaks or characters that change the direction of text. A bad frame changes nothing.
- One change per room every 2 s, with a burst of 5. More are ignored and counted.

### 5. The page

On the public HTTP listener, with `-rooms`:

- **`/rooms`**: one self-contained HTML page, no scripts from elsewhere. It works without JavaScript and refreshes every 10 s. `/rooms?game=UT2004` shows one game only.
- **`/rooms.json`**: the same as data, for a game's own menu or website, readable from any origin:

  ```json
  {"rooms":[{"code":"T3S823","game":"UT2004","players":5,"max_players":16,"info":"Friday night instagib","age_s":1260}]}
  ```

- Both come from one snapshot that is at most 2 s old, so many visitors cost no more than one. Requests per address are limited.
- At most 500 rooms, the fullest first, then the newest.
- **Never shown:** IP addresses, player names, unlisted rooms.

### 6. Safety

- **The text comes from strangers.** It is escaped by `html/template`, never made into a link, and the page has a `Content-Security-Policy` that allows no scripts but its own.
- **Unwanted text:** the operator can turn the text off for everyone (`-rooms-info=false`), which keeps the game and the player count. There is no word filter.
- **The game name is a claim.** Any client can call itself "UT2004".
- **A listed code invites strangers.** A game that offers this to players has to say so next to the setting.

## In scope

1. Relay: the frames, limits, `/rooms`, `/rooms.json`, `-rooms`, `-rooms-info`, and counters in `/stats`.
2. Client: `vnet_set_listing()`, `vnet_config.listing` and the status, over UDP, WebSocket and WebTransport.
3. Docs: `relay-protocol.md`, `integration.md`, `relay/README.md` (also how to pass `/rooms` through a proxy), the header.
4. The echo demo lists its room, as an example.

## Out of scope

- Joining from the page. See follow-ups.
- Names of players, map or score as fields of their own. They fit in the info text.
- One list over several relays.
- Kicking, passwords and private-match secrets.

## Tests

Each must fail without the change.

- **Relay:** unlisted by default; not from a joiner; not with another member's token; a late `rev`; too long, broken UTF-8, control and direction characters; the player count over join, leave, timeout and `host_not_playing`; gone when the creator leaves; the rate limit; 404 with the page off.
- **Page:** `<script>`, quotes and `&` in both fields come out as text; nothing of an unlisted room in either format; the JSON parses.
- **Client:** each limit; a lost frame and a lost answer; a change while one is on its way; a new session lists the room again.
- **Old and new together:** the new client on the relay of `v0.5.0` over UDP, WebSocket and **WebTransport** stays in its room and reports `UNSUPPORTED`; an old client on the new relay works and is not listed.
- **Browser:** a page hosts a listed room, and `/rooms` shows it in Chromium and Firefox.

## Acceptance criteria

- With `-rooms`, a listed room is on the page within 3 s with its game, text and players, and the count is right within 3 s of a join or leave.
- Without `-rooms`, or without the game asking, nothing about a room can be seen anywhere.
- All existing tests pass unchanged, and protocol version 1 keeps every existing frame.

## Decisions to confirm

1. **Opt-in per room, off by default.** Rejected: every room on the page, which would open private games to anyone who looks.
2. **The page shows the code**, as it is the only way to join.
3. **The relay counts the players**, and the game only says whether its host is one.
4. **The game name is free text** of up to 32 characters, not a registered id.
5. **The page is off by default at the relay.**
6. **100 characters, not bytes**, so that every language gets the same room.

## Follow-ups

1. **A join link on the page.** The operator would set it per game, such as `-rooms-link "UT2004=https://play.example.org/#room={code}"`. It must never come from the client, or a listed room could send visitors anywhere.
2. **UT2004:** a "Show this game on the relay's page" checkbox, off by default, and a text field for the info on the host page. It is step 5 of that repository's `doco/01-vnet-rooms.md`.
3. **A list in a game's own menu**, from `/rooms.json`.
