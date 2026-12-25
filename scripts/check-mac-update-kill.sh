#!/usr/bin/env bash
# macOS: an update killed at each of its steps in turn (packages/host/tests/mac_update_kill_test.m), with the real
# updater (packages/updater_cli) and the host's own start: the app must open after every one of them, the old build or
# the new, asked to quit once at most, the next update must go in, and no second copy of the app be left.
#   PIONC=/path/to/pionc2 bash scripts/check-mac-update-kill.sh
#   UPDATER_BIN=/path/to/updater bash scripts/check-mac-update-kill.sh   (packages/updater_cli, built already)
#   --build <dir> builds what it runs, --run <dir> runs that (CI builds beside other work, then runs on a quiet machine)
#   JOBS=<n>  steps at once; KINDS="apply recover"  some kinds alone
set -euo pipefail
cd "$(dirname "$0")/.."
PIONC="${PIONC:-$(command -v pionc2 || true)}"
MODE="${1:-}" BIN="${2:-}"
case "$MODE" in "") ;; --build | --run) [ -n "$BIN" ] || { echo "$MODE needs a directory" >&2; exit 1; } ;; *) echo "unknown $MODE" >&2; exit 1 ;; esac
[ "$MODE" = --run ] || [ -n "${UPDATER_BIN:-}" ] || [ -n "$PIONC" ] || { echo "neither UPDATER_BIN nor PIONC is set" >&2; exit 1; }
# (its real path: a process's is told by the kernel)
WORK="$(cd "$(mktemp -d)" && pwd -P)"
trap 'rm -rf "$WORK"' EXIT
export WORK

if [ "$MODE" = --run ]; then
  cp "$BIN/updater" "$BIN/kill_step.dylib" "$BIN/test" "$WORK/"
else
  if [ -n "${UPDATER_BIN:-}" ]; then cp "$UPDATER_BIN" "$WORK/updater"; else "$PIONC" build packages/updater_cli -o "$WORK/updater"; fi \
    > "$WORK/build.log" 2>&1 &
  BUILD=$!
  cc -O1 -Wall -Werror -dynamiclib packages/host/tests/mac_kill_step.c -o "$WORK/kill_step.dylib"
  cc -Wall -Werror -Wno-deprecated-declarations -fobjc-arc -Ipackages/host/compat -Ipackages/host/native \
    packages/host/tests/mac_update_kill_test.m -framework Cocoa -framework WebKit -framework QuartzCore -framework Metal \
    -framework UserNotifications -framework Security -o "$WORK/test"
  wait "$BUILD" || { cat "$WORK/build.log" >&2; exit 1; }
fi
if [ "$MODE" = --build ]; then
  mkdir -p "$BIN"
  cp "$WORK/updater" "$WORK/kill_step.dylib" "$WORK/test" "$BIN/"
  echo "check-mac-update-kill: built (${SECONDS}s)"
  exit 0
fi

one() {
  local dir="$WORK/$2-$1" rc=0
  mkdir -p "$dir/updater"
  env -u INVAR_WINDOW -u INVAR_WINDOW_OF TEST_ROOT="$dir" TEST_UPDATER="$WORK/updater" \
    TEST_KILL_LIB="$WORK/kill_step.dylib" "$WORK/test" --kill-at "$1" "$2" > "$dir.log" 2>&1 || rc=$?
  case "$rc" in
    0) ;;
    3) touch "$WORK/$2.through" ;;
    *) { echo "FAILED at step $1 ($2), rc=$rc"; tail -n 30 "$dir.log" "$dir/app.log" "$dir/helpers" "$dir/updater/updater.log"; } >&2 || true
       touch "$WORK/failed" ;;
  esac
  rm -rf "$dir"
}
export -f one

SECONDS=0
JOBS="${JOBS:-$(sysctl -n hw.logicalcpu)}"
KINDS="${KINDS:-apply helper legacy rollback recover health}"
from=1
# the kinds together, some steps of each at a time, till every one is through
while :; do
  todo=""
  for what in $KINDS; do [ -f "$WORK/$what.through" ] || todo="$todo $what"; done
  [ -n "$todo" ] && [ ! -f "$WORK/failed" ] || break
  [ "$from" -lt 1000 ] || { echo "no end of steps ($todo)" >&2; exit 1; }
  for i in $(seq "$from" $((from + 7))); do for what in $todo; do echo "$i $what"; done; done |
    xargs -P "$JOBS" -L1 bash -c 'one "$0" "$1"'
  from=$((from + 8))
done
[ ! -f "$WORK/failed" ] || exit 1
for what in $KINDS; do
  killed="$(cat "$WORK/$what"-*.log | grep -c ': killed, opened' || true)"
  old="$(cat "$WORK/$what"-*.log | grep -c ': killed, opened 2042' || true)"
  echo "update killed at each of $killed steps ($what): the app opened after each ($old old, $((killed - old)) new)"
  # (another count: the updater was not watched all the way, or what it does has changed; then say the new count here)
  case "$what" in apply | helper) want=26 ;; legacy) want=28 ;; rollback) want=30 ;; recover) want=18 ;; health) want=7 ;; *) want=0 ;; esac
  [ "$killed" -eq "$want" ] || { echo "$killed steps were killed, not $want ($what)" >&2; bad=1; }
done
[ -z "${bad:-}" ] || exit 1
echo "check-mac-update-kill: ok (${SECONDS}s)"
