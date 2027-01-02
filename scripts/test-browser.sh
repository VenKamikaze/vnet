#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
#
# Browser integration tests: builds the Go relay, the native relay_peer and the
# Emscripten relay_peer (wasm), then runs tests/browser/relay_browser.test.js
# (WebSocket), tests/browser/wt_browser.test.js (WebTransport, with a
# development certificate and the fallback to WebSocket) and
# tests/browser/wake_browser.test.js (the wake callback in a page whose loop is
# frozen) and tests/browser/wt_burst.test.js (datagrams sent in a burst, and
# back-pressure) and tests/browser/direct_browser.test.js (direct peer paths over
# WebRTC), which drive Chromium with Playwright against relays started on
# loopback, and tests/browser/rooms_browser.test.js (the room list and its Join
# link), which also runs the relay and the client of v0.5.0 and of v0.6.0 against
# the new ones (and a v0.6.0 page on a direct path to a new one). The direct-path
# test runs the relay and the direct_probe page of 0.7.0 against the new ones,
# tests/browser/peer_info_browser.test.js (round trips and reasons) runs the
# direct_probe pages of v0.6.0 and 0.8.0 against new ones,
# tests/browser/host_browser.test.js (the host removes, bans and closes), which
# also runs the pages of 0.9.0 in such a room,
# and tests/browser/members_browser.test.js (join and leave notices), which also
# runs the relays and clients of v0.5.0, v0.6.0, 0.7.0 and 0.8.0 against the new
# ones, and the pages of v0.6.0 and 0.8.0.
# Tags and commits that this clone does not have are fetched.
# The direct-path test also has a member built from the tag v0.5.0, which knows
# nothing about direct paths.
#
# The room list, the notices and the direct-path tests are then repeated with Firefox: in two Firefox pages, and
# between Firefox and Chromium with either of them first (the first page makes
# the offer). That needs a Firefox: run scripts/setup-firefox.sh once, or set
# VNET_FIREFOX to the program. Without one these runs are left out with a
# warning, or are an error if VNET_REQUIRE_FIREFOX=1 (as in CI).
#
# Prerequisites: go, cmake, node with `playwright` resolvable by require()
# (NODE_PATH), a Chromium that Playwright can launch, and an activated emsdk
# (run scripts/setup-emsdk.sh once; this script sources it if emcc is not on
# PATH). Usage: scripts/test-browser.sh [build-dir]
set -euo pipefail

root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
out="$(realpath -m "${1:-$root/build-browser}")"
mkdir -p "$out"

if ! command -v emcc >/dev/null 2>&1; then
    # shellcheck disable=SC1091
    source "${EMSDK_DIR:-$root/.emsdk}/emsdk_env.sh" >/dev/null
fi
echo "emcc: $(emcc --version | head -1)"

echo "== Go relay"
(cd "$root/relay" && CGO_ENABLED=0 go build -trimpath -o "$out/vnet-relay" ./cmd/vnet-relay)

echo "== native relay_peer"
cmake -S "$root" -B "$out/native" -DCMAKE_BUILD_TYPE=Release \
    -DVNET_BUILD_TESTS=OFF -DVNET_BUILD_RELAY=OFF -DVNET_INSTALL=OFF -DVNET_WARNINGS_AS_ERRORS=ON >/dev/null
cmake --build "$out/native" --target relay_peer wake_probe burst_probe direct_probe -j 4

# Released versions to run against the new one: each one's relay and native
# relay_peer, built from its tag. v0.5.0 has no direct paths (the direct-path
# test uses a member built from it); v0.6.0 is what games ship with today, and
# is also built for the browser.
old_build() {  # old_build NAME REF (a tag or a full commit id): into $out/old-NAME
    local ref=$2 dir=$out/old-$1
    if ! git -C "$root" rev-parse -q --verify "$ref^{commit}" >/dev/null; then
        case $ref in
            v*) git -C "$root" fetch -q --depth 1 origin "refs/tags/$ref:refs/tags/$ref" ;;
            *)  git -C "$root" fetch -q --depth 1 origin "$ref" ;;
        esac
    fi
    rm -rf "$dir"
    mkdir -p "$dir/src"
    git -C "$root" archive "$ref" | tar -x -C "$dir/src"
    cmake -S "$dir/src" -B "$dir/build" -DCMAKE_BUILD_TYPE=Release -DVNET_BUILD_EXAMPLES=OFF \
        -DVNET_BUILD_TESTS=OFF -DVNET_BUILD_RELAY=OFF -DVNET_INSTALL=OFF >/dev/null
    cmake --build "$dir/build" --target vnet -j 4
    "${CC:-cc}" -std=c11 -O2 -I "$dir/src/include" "$dir/src/examples/relay_peer.c" \
        "$dir/build/libvnet.a" -o "$dir/relay_peer"
    (cd "$dir/src/relay" && CGO_ENABLED=0 go build -trimpath -o "$dir/vnet-relay" ./cmd/vnet-relay)
}
for tag in v0.5.0 v0.6.0; do
    echo "== relay and native relay_peer of $tag"
    old_build "$tag" "$tag"
done
# 0.7.0 has no tag yet: this is its commit. Make it v0.7.0 once there is one.
v070=fb0afd829745f3180e7147bd083a8bfde4d7ec82
echo "== relay and native relay_peer of 0.7.0"
old_build v0.7.0 "$v070"
# 0.8.0 likewise: make it v0.8.0 once there is one.
v080=df48f22a56195c530a2060f980ebeaeaab60e77b
echo "== relay and native relay_peer of 0.8.0"
old_build v0.8.0 "$v080"
# 0.9.0 as released has the fix for ways of leaving it does not know: this is
# that commit. Make it v0.9.0 once there is one.
v090=d86e97cdd97b09b17bc0cba8f460a4b8e0b3b64e
echo "== relay and native relay_peer of 0.9.0"
old_build v0.9.0 "$v090"
echo "== wasm relay_peer of 0.9.0"
emcmake cmake -S "$out/old-v0.9.0/src" -B "$out/old-v0.9.0/wasm" -DCMAKE_BUILD_TYPE=Release \
    -DVNET_BUILD_TESTS=OFF -DVNET_BUILD_RELAY=OFF -DVNET_INSTALL=OFF >/dev/null
cmake --build "$out/old-v0.9.0/wasm" --target relay_peer -j 4
echo "== native direct_probe with vnet 0.5.0"
"${CC:-cc}" -std=c11 -O2 -I "$out/old-v0.5.0/src/include" "$root/examples/direct_probe.c" \
    "$out/old-v0.5.0/build/libvnet.a" -o "$out/old-v0.5.0/direct_probe"
echo "== wasm relay_peer of v0.6.0"
emcmake cmake -S "$out/old-v0.6.0/src" -B "$out/old-v0.6.0/wasm" -DCMAKE_BUILD_TYPE=Release \
    -DVNET_BUILD_TESTS=OFF -DVNET_BUILD_RELAY=OFF -DVNET_INSTALL=OFF >/dev/null
cmake --build "$out/old-v0.6.0/wasm" --target relay_peer -j 4
echo "== wasm direct_probe of 0.7.0"
emcmake cmake -S "$out/old-v0.7.0/src" -B "$out/old-v0.7.0/wasm" -DCMAKE_BUILD_TYPE=Release \
    -DVNET_BUILD_TESTS=OFF -DVNET_BUILD_RELAY=OFF -DVNET_INSTALL=OFF >/dev/null
cmake --build "$out/old-v0.7.0/wasm" --target direct_probe -j 4
echo "== wasm relay_peer of 0.8.0"
emcmake cmake -S "$out/old-v0.8.0/src" -B "$out/old-v0.8.0/wasm" -DCMAKE_BUILD_TYPE=Release \
    -DVNET_BUILD_TESTS=OFF -DVNET_BUILD_RELAY=OFF -DVNET_INSTALL=OFF >/dev/null
cmake --build "$out/old-v0.8.0/wasm" --target relay_peer direct_probe -j 4
echo "== wasm direct_probe of v0.6.0"
cmake --build "$out/old-v0.6.0/wasm" --target direct_probe -j 4

echo "== wasm relay_peer"
emcmake cmake -S "$root" -B "$out/wasm" -DCMAKE_BUILD_TYPE=Release \
    -DVNET_BUILD_TESTS=OFF -DVNET_BUILD_RELAY=OFF -DVNET_INSTALL=OFF -DVNET_WARNINGS_AS_ERRORS=ON >/dev/null
cmake --build "$out/wasm" --target relay_peer wake_probe burst_probe direct_probe -j 4

echo "== Chromium: WebSocket"
node "$root/tests/browser/relay_browser.test.js" \
    --relay-bin "$out/vnet-relay" --peer-bin "$out/native/relay_peer" --web-dir "$out/wasm" "${@:2}"

echo "== Chromium: WebTransport and the fallback"
node "$root/tests/browser/wt_browser.test.js" \
    --relay-bin "$out/vnet-relay" --peer-bin "$out/native/relay_peer" --web-dir "$out/wasm" "${@:2}"

echo "== Chromium: the wake callback"
node "$root/tests/browser/wake_browser.test.js" \
    --relay-bin "$out/vnet-relay" --probe-bin "$out/native/wake_probe" --web-dir "$out/wasm"

echo "== Chromium: datagram bursts and back-pressure"
node "$root/tests/browser/wt_burst.test.js" \
    --relay-bin "$out/vnet-relay" --probe-bin "$out/native/burst_probe" --web-dir "$out/wasm"

firefox="${VNET_FIREFOX:-$root/.firefox/firefox/firefox}"
v070_args=(--v070-relay-bin "$out/old-v0.7.0/vnet-relay" --v070-web-dir "$out/old-v0.7.0/wasm")
rooms() {  # rooms BROWSER
    node "$root/tests/browser/rooms_browser.test.js" --browser "$1" --firefox-bin "$firefox" \
        --relay-bin "$out/vnet-relay" --peer-bin "$out/native/relay_peer" --web-dir "$out/wasm" \
        --old "v0.5.0=$out/old-v0.5.0,v0.6.0=$out/old-v0.6.0"
}
members() {  # members BROWSER
    node "$root/tests/browser/members_browser.test.js" --browser "$1" --firefox-bin "$firefox" \
        --relay-bin "$out/vnet-relay" --peer-bin "$out/native/relay_peer" --web-dir "$out/wasm" \
        --old "v0.5.0=$out/old-v0.5.0,v0.6.0=$out/old-v0.6.0,v0.7.0=$out/old-v0.7.0,v0.8.0=$out/old-v0.8.0"
}
echo "== Chromium: the room list"
rooms chromium

echo "== Chromium: join and leave notices"
members chromium
hosts() {  # hosts BROWSER
    node "$root/tests/browser/host_browser.test.js" --browser "$1" --firefox-bin "$firefox" \
        --relay-bin "$out/vnet-relay" --web-dir "$out/wasm" --old "v0.9.0=$out/old-v0.9.0" "${@:2}"
}
echo "== Chromium: the host's controls"
hosts chromium "${@:2}"

info() {  # info FIRST[,SECOND]
    node "$root/tests/browser/peer_info_browser.test.js" --browsers "$1" --firefox-bin "$firefox" \
        --relay-bin "$out/vnet-relay" --web-dir "$out/wasm" \
        --old "v0.6.0=$out/old-v0.6.0/wasm,v0.8.0=$out/old-v0.8.0/wasm"
}
echo "== Chromium: connection details"
info chromium

echo "== Chromium: direct peer paths"
node "$root/tests/browser/direct_browser.test.js" \
    --relay-bin "$out/vnet-relay" --peer-bin "$out/native/relay_peer" --probe-bin "$out/native/direct_probe" \
    --old-probe-bin "$out/old-v0.5.0/direct_probe" --web-dir "$out/wasm" \
        "${v070_args[@]}"

if [ ! -x "$firefox" ]; then
    echo "== Firefox: NOT TESTED, there is no $firefox (run scripts/setup-firefox.sh)" >&2
    [ "${VNET_REQUIRE_FIREFOX:-0}" != 1 ]
    exit
fi
direct() {  # direct FIRST,SECOND [more arguments]
    node "$root/tests/browser/direct_browser.test.js" --firefox-bin "$firefox" --browsers "$1" --report 0 \
        --relay-bin "$out/vnet-relay" --peer-bin "$out/native/relay_peer" --probe-bin "$out/native/direct_probe" \
        --old-probe-bin "$out/old-v0.5.0/direct_probe" --web-dir "$out/wasm" \
        "${v070_args[@]}" "${@:2}"
}
# "idle" is four minutes of waiting, so it runs beside the others.
direct firefox,firefox --only idle >"$out/firefox-idle.log" 2>&1 &
idle=$!
trap 'kill "$idle" 2>/dev/null || true' EXIT
echo "== Firefox: the room list"
rooms firefox
echo "== Firefox: join and leave notices"
members firefox
echo "== Firefox: the host's controls"
hosts firefox "${@:2}"
echo "== Firefox: connection details"
info firefox
echo "== Firefox and Chromium: connection details"
info firefox,chromium
echo "== Chromium and Firefox: connection details"
info chromium,firefox
echo "== Firefox: direct peer paths"
direct firefox,firefox --skip idle
echo "== Firefox and Chromium: direct peer paths"
direct firefox,chromium --skip idle,old
echo "== Chromium and Firefox: direct peer paths"
direct chromium,firefox --skip idle,old
echo "== Firefox: direct peer paths, a room without other traffic"
status=0
wait "$idle" || status=$?
trap - EXIT
cat "$out/firefox-idle.log"
exit "$status"
