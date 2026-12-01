#!/usr/bin/env bash
# Package already-built binaries; no global installation or network access.
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
DEST="${1:-$ROOT/release-packages}"
VERSION="$("$ROOT/dlua" --version)"
VERSION="${VERSION#dLua }"
[[ "$VERSION" =~ ^[0-9]+\.[0-9]+\.[0-9]+([.-][a-zA-Z0-9]+)*$ ]] || { echo 'invalid version' >&2; exit 1; }
NAME="dlua-$VERSION-linux-$(uname -m)"
mkdir -p "$DEST"
TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT
mkdir "$TMP/$NAME"
cp "$ROOT/dlua" "$ROOT/dluaagent.so" "$ROOT/LICENSE" "$ROOT/README.md" "$ROOT/README_CN.md" "$ROOT/usage.md" "$ROOT/usage_CN.md" "$TMP/$NAME/"
cp "$ROOT/scripts/install.sh" "$TMP/$NAME/install.sh"
if [[ -x "$ROOT/hookso" ]]; then cp "$ROOT/hookso" "$TMP/$NAME/"; fi
tar -czf "$DEST/$NAME.tar.gz" -C "$TMP" "$NAME"
printf '%s\n' "$DEST/$NAME.tar.gz"
