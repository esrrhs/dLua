#!/usr/bin/env bash
# Works from a source checkout's scripts/ or an extracted release directory.
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
ROOT="$HERE"
[[ -x "$ROOT/dlua" ]] || ROOT="$(cd "$HERE/.." && pwd)"
PREFIX="${1:-$HOME/.local}"
mkdir -p "$PREFIX"
PREFIX="$(cd "$PREFIX" && pwd)"
VERSION="$("$ROOT/dlua" --version)"
VERSION="${VERSION#dLua }"
[[ "$VERSION" =~ ^[0-9]+\.[0-9]+\.[0-9]+([.-][a-zA-Z0-9]+)*$ ]] || { echo 'invalid version' >&2; exit 1; }
LIB="$PREFIX/lib/dlua/$VERSION"
mkdir -p "$LIB" "$PREFIX/bin"
cp "$ROOT/dlua" "$ROOT/dluaagent.so" "$LIB/"
if [[ -x "$ROOT/hookso" ]]; then cp "$ROOT/hookso" "$LIB/"; fi
ln -sfn "$LIB/dlua" "$PREFIX/bin/dlua"
printf 'Installed dLua %s to %s (add its bin directory to PATH).\n' "$VERSION" "$PREFIX"
printf 'Run dlua --doctor to check gdb/hookso and ptrace access.\n'
