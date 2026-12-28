#!/bin/sh
# Fetch the pinned vendored ncurses 6.5 (spec 13) into vendor/ncurses/.
# Used when building without system ncurses: cmake -DUSE_SYSTEM_NCURSES=off
# (macOS CI runners without MacPorts/Homebrew ncurses, minimal containers).
set -eu
VER=6.5
SHA256=136d91bc269a9a5785e5f9e980bc76ab57428f604ce3e5a5a90cebc767971cc6 # ncurses-6.5.tar.gz
URL="https://ftp.gnu.org/gnu/ncurses/ncurses-$VER.tar.gz"
HERE="$(cd "$(dirname "$0")" && pwd)"
DEST="$HERE/ncurses"
if [ -d "$DEST" ]; then
    echo "vendor/ncurses already present"
    exit 0
fi
TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT
cd "$TMP"
DL=""
if command -v curl >/dev/null 2>&1; then
    DL="curl -fsSLO"
elif command -v wget >/dev/null 2>&1; then
    DL="wget -q"
else
    echo "need curl or wget to fetch ncurses" >&2
    exit 1
fi
# shellcheck disable=SC2086
$DL "$URL"
if command -v sha256sum >/dev/null 2>&1; then
    echo "$SHA256  ncurses-$VER.tar.gz" | sha256sum -c -
else # macOS, BSD
    echo "$SHA256  ncurses-$VER.tar.gz" | shasum -a 256 -c -
fi
tar xzf "ncurses-$VER.tar.gz"
mv "ncurses-$VER" "$DEST"
echo "vendored ncurses $VER -> $DEST"
