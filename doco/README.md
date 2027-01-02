# vnet work briefs

vnet is a small C library that gives games a non-blocking "virtual UDP" datagram API, plus a relay server. Its backends:

- **native UDP**
- **in-process loopback**, for tests
- **relay over UDP**, for native clients
- **WebSocket and WebTransport**, for browser (Emscripten) builds; two browsers can also send to each other directly, over WebRTC (brief 16)

It was planned alongside online play for [Bit Riot](https://github.com/VenKamikaze/BitRiot). Its first consumer is Bit Riot's lockstep netplay. Later consumers could be other games' existing net drivers (jfSW's `mmulti.c`, Odamex).

Each brief (`NN-*.md`) is one implement → review → merge cycle. Brief numbers match Bit Riot's master plan in [`doco/netplay/README.md`](https://github.com/VenKamikaze/BitRiot/blob/claude/doco/netplay/README.md), which shows how the two repos' work interleaves. The plan lives on the `claude` branch.

| # | Brief | Depends on | Status |
|---|---|---|---|
| 06 | [vnet core: API, loopback and native UDP](06-vnet-core.md) | — | done |
| 10 | [Relay and WebSocket transport](10-vnet-relay-websocket.md) | 06 | done |
| 11 | [WebTransport datagrams](11-vnet-webtransport.md) | 10 | done |
| 14 | [API polish and browser lifecycle](14-vnet-api-polish.md) (from the [design review](design-review.md)) | 11 | done |
| 15 | [WebTransport drops datagrams sent in a burst](15-wt-datagram-bursts.md) (found by jfsw-browser, 13 Nov 2026) | 14 | done |
| 16 | [Direct peer paths: WebRTC data channels between browsers](16-direct-peer-paths.md) | 15 | done |
| 17 | [Room list: a page of the games on a relay](17-room-list.md) | 16 | done |
| 18 | [Direct paths inside a LAN: a STUN server in the relay](18-lan-stun.md) | 16, 17 | done |
| 19 | [Who is in the room: join and leave notices](19-member-notices.md) | 10, 17, 18 | done |
| 20 | [Connection details: each player's ping, path, and why it is not direct](20-peer-info.md) | 16, 18, 19 | done |
| 21 | [Host controls: remove, ban, lock, password, close](21-host-controls.md) | 17, 19, 20 | part 1 built, not reviewed |

**State (27 Dec 2026): brief 17 is done, reviewed twice and merged into `claude` (CMake version 0.7.0, branch `vnet/17-room-list`) and, with 0.6.0, into `main` (30 Dec 2026); not tagged yet.** **State (24 Dec 2026): brief 16 is done and merged into `claude` (CMake version 0.6.0, branch `vnet/16-direct-peer-paths`); `v0.6.0` tags the merge (27 Dec 2026, after a test of doomlegacy-browser with direct paths).** **State (14 Nov 2026): brief 15 is done and merged into `claude` (CMake version 0.5.0, branch `vnet/15-wt-datagram-bursts`); `v0.5.0` tags the merge.** **State (29 Oct 2026):** 06, 10, 11 and 14 are done and merged into `claude` (14: merge eb1feeb, CMake version 0.4.0). Releases are tagged: `v0.1.0` (06), `v0.2.0` (10), `v0.3.0` (11), `v0.4.0` (14). Consumers pin a tag. CI (GitHub Actions) runs on pushes to `main`, `claude`, `vnet/**` and `fix/**`, and is green on all seven jobs; it never ran before 29 Oct because the workflow file was invalid YAML.

**Bit Riot briefs that consume vnet:** 07 (native lockstep, needs 06) and 12 (browser netplay, needs 10). Both start after 14, which added what they need (impairment changes on a live context and integration docs for 07; the hidden-tab fix, wake callback and portable relay backend for 12). A session doing those needs both repos attached.

Wire format of the relay: [`relay-protocol.md`](relay-protocol.md). Operating it: [`../relay/README.md`](../relay/README.md).

## Settled decisions

Copied from Bit Riot's plan. The D-numbers match. Don't reopen these inside a brief; if one turns out to be wrong, stop and raise it with the user.

- **D3. vnet is its own repository.** It holds the C library, its backends and the relay.
  - **Licence:** MIT.
  - **Visibility:** public.
- **D4. The relay is written in Go.** Use `quic-go/webtransport-go` plus a WebSocket library, built as one static binary.
  - Python is fine for test tools (fake clients, loss simulators).
  - No Java or Spring for the relay.
- **D5. No SDL_net in consumers.** Bit Riot's native netplay goes straight through vnet's native UDP backend. vnet also has an in-process **loopback backend** with simulated delay and loss, for tests.
- **D7. vnet is unreliable datagrams only.** Reliability and ordering belong to the game's protocol.
  - Bit Riot's lockstep protocol repeats every unacknowledged input in each packet, so it works unchanged over lossy UDP and over reliable WebSocket.
  - Don't add a reliability layer to vnet.
- **D9. Browser transport:** WebSocket first, then WebTransport datagrams, keeping WebSocket as the fallback.

## How to work a brief

**Branches.**

- `main` is the default branch.
- `claude` is the working base, as in Bit Riot. Create `vnet/NN-short-name` from `claude`, and merge back with `--no-ff` once reviewed, then push both branches.
- Never commit directly to `claude`.
- Merging `claude` into `main` is the user's call.

**Process** (the user's preferred one):

1. A coordinator session gives the brief to a Sonnet implementer.
2. An Opus reviewer reviews read-only, building in a throwaway worktree.
3. The implementer does a fix round.
4. A re-review follows if the fixes were non-trivial.
5. The coordinator verifies and merges.

**Tests.**

- Every brief adds tests that **fail without the change**.
- Never skip, loosen or quarantine a test.

**When a brief is done:**

- set its status in the table above;
- add an **Outcome** section to the brief recording what landed, any deviations, and follow-ups.

**Scope.** If the scope has to grow a lot, stop and ask.

## Cloud container network notes

These were checked in October 2026 under the *limited* network policy. The user has since switched the environment to full network access for new sessions.

First check whether GitHub archive downloads work:

```bash
curl -sS -o /dev/null -w "%{http_code}\n" -L https://github.com/libsdl-org/SDL/archive/refs/tags/release-2.30.0.zip
```

A `200` means the limits below don't apply.

**Works under the limited policy:**

- `git clone` from github.com
- storage.googleapis.com (emsdk binaries)
- proxy.golang.org and sum.golang.org (Go modules)
- npm
- apt
- the preinstalled Playwright + Chromium (`require('playwright')`; never run `playwright install`)

**Blocked under the limited policy:** github.com **archive downloads** (`…/archive/*.zip|tar.gz`). As a result:

- **CMake `FetchContent`:** use `GIT_REPOSITORY`, never `URL …zip`, or use a system package such as `libgtest-dev`.
- **Emscripten ports:** git-clone the port sources and set `EMCC_LOCAL_PORTS`. vnet's browser backend shouldn't need any ports.

If anything else is blocked, stop and tell the user which host is needed.
