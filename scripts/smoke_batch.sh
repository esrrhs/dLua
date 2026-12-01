#!/usr/bin/env bash
# True end-to-end dlua CLI attach + acknowledged command batch, bounded by CI.
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT"
LUA_BIN="${LUA_BIN:-lua}"
TMP="$(mktemp -d /tmp/dlua-batch-XXXXXX)"
PID=""
cleanup() {
  if [[ -n "$PID" ]]; then
    kill -9 "$PID" 2>/dev/null || true
    wait "$PID" 2>/dev/null || true
    "$ROOT/scripts/ipc_cleanup.sh" "$PID"
  fi
  rm -rf "$TMP"
}
trap cleanup EXIT
cat > "$TMP/target.lua" <<'LUA'
local function leaf(x)
  local sum = x
  for i=1,10000 do sum = sum + i end
  return sum
end
local function caller()
  local n = 0
  while true do n = leaf(n % 100) end
end
caller()
LUA
"$LUA_BIN" "$TMP/target.lua" &
PID=$!
expect_failure() {
  local rc=0
  timeout 40 "$@" > "$TMP/error.out" 2>&1 || rc=$?
  [[ "$rc" -ne 0 && "$rc" -ne 124 && "$rc" -ne 137 ]] || {
    cat "$TMP/error.out"; echo "expected bounded nonzero failure, got $rc" >&2; exit 1;
  }
  kill -0 "$PID"
}
# Compare actual output, not merely a zero process exit.
timeout 40 ./dlua --batch -ex bt -p "$PID" > "$TMP/bt.out"
grep -q 'target.lua:' "$TMP/bt.out"
kill -0 "$PID"
cat > "$TMP/inner" <<'COMMANDS'
# Named arguments may be empty if the snapshot is between function calls.
info args
info locals
COMMANDS
cat > "$TMP/outer" <<'COMMANDS'
# Relative nested source; blank lines are ignored.

source inner
frame 0
info frame
backtrace
COMMANDS
timeout 40 ./dlua --batch --command "$TMP/outer" -p "$PID" > "$TMP/script.out"
grep -q 'Arguments:' "$TMP/script.out"
grep -q 'Locals:' "$TMP/script.out"
kill -0 "$PID"
timeout 40 ./dlua --batch-silent -ex where -p "$PID" > "$TMP/silent.out"
[[ ! -s "$TMP/silent.out" ]]
expect_failure ./dlua --batch -ex not-a-command -p "$PID"
expect_failure ./dlua --batch -ex 'frame xyz' -p "$PID"
expect_failure ./dlua --batch -x "$TMP/no-such-file" -p "$PID"
printf '%s\n' 'unknown-command' "print 'SHOULD_NOT_RUN'" > "$TMP/fail-fast"
expect_failure ./dlua --batch -x "$TMP/fail-fast" -p "$PID"
! grep -q 'SHOULD_NOT_RUN' "$TMP/error.out"
timeout 40 ./dlua --batch -p "$PID"
# Fresh successful command proves failures didn't leave the target paused.
timeout 40 ./dlua --batch -ex bt -p "$PID" > "$TMP/again.out"
grep -q 'target.lua:' "$TMP/again.out"
kill -0 "$PID"
[[ ! -e "/tmp/dlua-$PID-1" && ! -e "/tmp/dlua-$PID-2" ]]
echo 'smoke_batch: OK'
