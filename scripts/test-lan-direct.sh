#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
#
# Direct paths inside a LAN (doco/18-lan-stun.md): builds a small network of
# network namespaces on this machine and runs real vnet pages in it, against the
# real relay (tests/browser/lan_direct.test.js).
#
#   LAN 1  10.1.0.0/24  players A and A2 ----+
#   LAN 2  10.2.0.0/24  player B ------------+-- router -- "internet" 203.0.113.0/24
#   server 10.3.0.0/24  the relay -----------+      (NAT)    203.0.113.9: player C and
#                                                                         a STUN server
# The router's public address is 203.0.113.1; it forwards the relay's ports in,
# and players everywhere reach the relay by that address.
#
# Usage: scripts/test-lan-direct.sh [build-dir] [--browsers FIRST[,SECOND]]
#
# --browsers: chromium (the default) or firefox for the first and the second
# player. The relay and the wasm direct_probe are taken from the build directory
# (that of scripts/test-browser.sh by default) and built there if missing.
#
# It needs root, ip (iproute2), nft (nftables), node with `playwright`
# resolvable by require() (NODE_PATH) and the browsers (Firefox: VNET_FIREFOX or
# scripts/setup-firefox.sh). Without root, ip, nft or namespaces it says so and
# exits with 77, which is not success. Everything it makes is named after its
# process and removed again when it ends.
set -euo pipefail

root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
out="$root/build-browser"
browsers=chromium
while [ $# -gt 0 ]; do
    case $1 in
        --browsers) browsers=$2; shift 2 ;;
        -*) echo "usage: $0 [build-dir] [--browsers FIRST[,SECOND]]" >&2; exit 2 ;;
        *) out=$1; shift ;;
    esac
done
out="$(realpath -m "$out")"

cannot() {
    echo "test-lan-direct: NOT RUN: $1" >&2
    exit 77
}
[ "$(id -u)" = 0 ] || cannot "it needs root (for network namespaces); try sudo"
for tool in ip nft node; do
    command -v "$tool" >/dev/null 2>&1 || cannot "there is no '$tool'"
done

prefix=vnetlan$$
spaces="R A A2 B S W"
child=
scratch=
cleanup() {
    status=$?
    trap - EXIT INT TERM HUP
    [ -z "$child" ] || kill "$child" 2>/dev/null || true
    for n in $spaces; do
        # Only what this script started can be in its namespaces.
        for pid in $(ip netns pids "$prefix$n" 2>/dev/null); do kill -9 "$pid" 2>/dev/null || true; done
        ip netns del "$prefix$n" 2>/dev/null || true
    done
    [ -z "$scratch" ] || rm -rf "$scratch"
    exit "$status"
}
trap cleanup EXIT
trap 'exit 130' INT
trap 'exit 143' TERM HUP

ip netns add "${prefix}R" || cannot "network namespaces cannot be made here"

mkdir -p "$out"
if [ ! -x "$out/vnet-relay" ]; then
    echo "== Go relay"
    (cd "$root/relay" && CGO_ENABLED=0 go build -trimpath -o "$out/vnet-relay" ./cmd/vnet-relay)
fi
if [ ! -f "$out/wasm/direct_probe.html" ]; then
    echo "== wasm direct_probe"
    if ! command -v emcc >/dev/null 2>&1; then
        # shellcheck disable=SC1091
        source "${EMSDK_DIR:-$root/.emsdk}/emsdk_env.sh" >/dev/null
    fi
    emcmake cmake -S "$root" -B "$out/wasm" -DCMAKE_BUILD_TYPE=Release \
        -DVNET_BUILD_TESTS=OFF -DVNET_BUILD_RELAY=OFF -DVNET_INSTALL=OFF -DVNET_WARNINGS_AS_ERRORS=ON >/dev/null
    cmake --build "$out/wasm" --target direct_probe -j 4
fi

# ---- the network

for n in A A2 B S W; do ip netns add "$prefix$n"; done
for n in $spaces; do ip -n "$prefix$n" link set lo up; done
r=${prefix}R
ip -n "$r" link add lan1 type bridge
ip -n "$r" link set lan1 up
ip -n "$r" addr add 10.1.0.1/24 dev lan1

link() { # namespace address gateway: a cable from the namespace to the router
    ip -n "$r" link add "to$1" type veth peer name eth0 netns "$prefix$1"
    ip -n "$r" link set "to$1" up
    ip -n "$prefix$1" addr add "$2" dev eth0
    ip -n "$prefix$1" link set eth0 up
    ip -n "$prefix$1" route add default via "$3"
}
link A 10.1.0.2/24 10.1.0.1
link A2 10.1.0.3/24 10.1.0.1
ip -n "$r" link set toA master lan1
ip -n "$r" link set toA2 master lan1
link B 10.2.0.2/24 10.2.0.1
ip -n "$r" addr add 10.2.0.1/24 dev toB
link S 10.3.0.2/24 10.3.0.1
ip -n "$r" addr add 10.3.0.1/24 dev toS
link W 203.0.113.9/24 203.0.113.1
ip -n "$r" addr add 203.0.113.1/24 dev toW
ip netns exec "$r" sh -c 'echo 1 >/proc/sys/net/ipv4/ip_forward'
# Nothing unasked-for comes in from the internet, except what is forwarded to the
# relay. (The test adds to and empties the nat chains.)
ip netns exec "$r" nft -f - <<'NFT'
table ip filter {
    chain inwards {
        type filter hook forward priority 0;
        iifname "toW" ct state new ct status & dnat == 0 drop;
    }
}
table ip nat {
    chain pre { type nat hook prerouting priority -100; }
    chain post { type nat hook postrouting priority 100; }
}
NFT
echo "network up ($prefix)"

# ---- the test

# Firefox refuses a home directory that is somebody else's, as under sudo.
if [ -z "${PLAYWRIGHT_BROWSERS_PATH:-}" ] && [ -d "${HOME:-/nonexistent}/.cache/ms-playwright" ]; then
    export PLAYWRIGHT_BROWSERS_PATH="$HOME/.cache/ms-playwright"
fi
scratch="$(mktemp -d)"
export HOME="$scratch" TMPDIR="$scratch"   # (killed browsers leave files behind)
unset XDG_RUNTIME_DIR   # (the same for this one)
# No proxy of this machine's is of any use inside the namespaces.
unset http_proxy https_proxy HTTP_PROXY HTTPS_PROXY all_proxy ALL_PROXY

node "$root/tests/browser/lan_direct.test.js" --netns "$prefix" --browsers "$browsers" \
    --firefox-bin "${VNET_FIREFOX:-$root/.firefox/firefox/firefox}" \
    --relay-bin "$out/vnet-relay" --web-dir "$out/wasm" &
child=$!
wait "$child"
child=
