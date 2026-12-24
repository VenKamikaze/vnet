#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
#
# Install a pinned Firefox release for the browser tests (Linux x86-64).
#
#   scripts/setup-firefox.sh                  # installs into ./.firefox (git-ignored)
#   FIREFOX_DIR=/opt/ff scripts/setup-firefox.sh
#   export VNET_FIREFOX=/opt/ff/firefox/firefox     # needed only for another place
#
# This is Mozilla's ordinary build, the one players use, not the patched Firefox
# that Playwright downloads. It comes from archive.mozilla.org and is checked
# against the SHA-256 below (from SHA256SUMS of the same release). It needs the
# libraries of a desktop system (GTK 3); on a bare Debian or Ubuntu,
# "npx playwright install-deps firefox" installs them.
set -euo pipefail

FIREFOX_VERSION="162.0.2"
FIREFOX_SHA256="3d49013a713e8b3d17782bfc691fc1990f8a29b95c6548b6916b9c7a15106a31"

root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
FIREFOX_DIR="${FIREFOX_DIR:-$root/.firefox}"
bin="$FIREFOX_DIR/firefox/firefox"

if [ "$(uname -s)-$(uname -m)" != "Linux-x86_64" ]; then
    echo "only Linux x86-64 is supported here; set VNET_FIREFOX to an installed Firefox" >&2
    exit 1
fi
if [ "$("$bin" --version 2>/dev/null || true)" != "Mozilla Firefox $FIREFOX_VERSION" ]; then
    mkdir -p "$FIREFOX_DIR"
    tmp="$(mktemp -d "$FIREFOX_DIR/download.XXXXXX")"
    trap 'rm -rf "$tmp"' EXIT
    curl -fsSL --retry 3 -o "$tmp/firefox.tar.xz" \
        "https://archive.mozilla.org/pub/firefox/releases/$FIREFOX_VERSION/linux-x86_64/en-US/firefox-$FIREFOX_VERSION.tar.xz"
    echo "$FIREFOX_SHA256  $tmp/firefox.tar.xz" | sha256sum -c - >/dev/null
    tar -xJf "$tmp/firefox.tar.xz" -C "$tmp"
    rm -rf "$FIREFOX_DIR/firefox"
    mv "$tmp/firefox" "$FIREFOX_DIR/firefox"
fi
"$bin" --version
echo "installed in $FIREFOX_DIR"
