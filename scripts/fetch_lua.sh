#!/usr/bin/env bash
set -euo pipefail
VER="${1:?Lua version required}"
DIR="${2:-.lua-downloads}"
case "$VER" in
  5.3.6) SHA=fc5fd69bb8736323f026672b1b7235da613d7177e72558893a0bdcd320466d60 ;;
  5.4.7) SHA=9fbf5e28ef86c69858f6d3d34eccc32e911c1a28b4120ff3e84aaa70cfbf1e30 ;;
  *) echo "unsupported verified Lua version: $VER" >&2; exit 2 ;;
esac
mkdir -p "$DIR"
FILE="$DIR/lua-$VER.tar.gz"
verify() { printf '%s  %s\n' "$SHA" "$FILE" | sha256sum --check --status; }
if [[ ! -f "$FILE" ]] || ! verify; then
  curl --fail --location --retry 4 --retry-all-errors --retry-delay 2 \
    --connect-timeout 10 --max-time 90 "https://www.lua.org/ftp/lua-$VER.tar.gz" -o "$FILE"
fi
verify || { echo 'Lua archive checksum mismatch' >&2; exit 1; }
printf '%s\n' "$FILE"
