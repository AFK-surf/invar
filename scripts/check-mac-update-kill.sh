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

has_through() {
  local f
  for f in "$WORK/$1.through."*; do
    [ -e "$f" ] && return 0
  done
  return 1
}

one() {
  [ ! -f "$WORK/failed" ] || return 0
  local t
  for t in "$WORK/$2.through."*; do
    [ -e "$t" ] || break
    [ "$1" -lt "${t##*.}" ] || return 0
  done
  local dir="$WORK/$2-$1" rc=0
  mkdir -p "$dir/updater"
  env -u INVAR_WINDOW -u INVAR_WINDOW_OF TEST_ROOT="$dir" TEST_UPDATER="$WORK/updater" \
    TEST_KILL_LIB="$WORK/kill_step.dylib" KILL_TRACE="$dir.steps" "$WORK/test" --kill-at "$1" "$2" > "$dir.log" 2>&1 || rc=$?
  case "$rc" in
    0) ;;
    3) : > "$WORK/$2.through.$1" ;;
    *) { echo "FAILED at step $1 ($2), rc=$rc"
         if [ -f "$dir.steps" ]; then cat "$dir.steps"; fi
         tail -n 30 "$dir.log" "$dir/app.log" "$dir/helpers" "$dir/updater/updater.log"
       } >&2 || true
       touch "$WORK/failed" ;;
  esac
  rm -rf "$dir"
}
export -f one

want_of() {
  # (another count: the updater was not watched all the way, or what it does has changed; then say the new count here)
  case "$1" in apply | helper) echo 22 ;; legacy) echo 24 ;; rollback) echo 32 ;; recover) echo 20 ;; health) echo 7 ;; *) echo 0 ;; esac
}

SECONDS=0
JOBS="${JOBS:-$(sysctl -n hw.logicalcpu)}"
KINDS="${KINDS:-apply helper legacy rollback recover health}"
# Single flat queue ordered longest-job-first (LPT) without wave barriers:
# health (slowest per step) -> helper -> rollback (most steps) -> recover -> apply -> legacy.
# Unknown kinds or kinds that grew past want are discovered right after the flat pass.
ORDERED=""
for what in health helper rollback recover apply legacy; do
  case " $KINDS " in *" $what "*) ORDERED="$ORDERED $what" ;; esac
done
for what in $KINDS; do
  case " $ORDERED " in *" $what "*) ;; *) ORDERED="$ORDERED $what" ;; esac
done
{
  for what in $ORDERED; do
    want="$(want_of "$what")"
    [ "$want" -gt 0 ] || continue
    for i in $(seq 1 "$((want + 1))"); do echo "$i $what"; done
  done
} | xargs -P "$JOBS" -L1 bash -c 'one "$0" "$1"'
for what in $ORDERED; do
  ! has_through "$what" && [ ! -f "$WORK/failed" ] || continue
  want="$(want_of "$what")"
  if [ "$want" -gt 0 ]; then from="$((want + 2))"; else from=1; fi
  while ! has_through "$what" && [ ! -f "$WORK/failed" ]; do
    [ "$from" -lt 1000 ] || { echo "no end of steps ($what)" >&2; exit 1; }
    for i in $(seq "$from" "$((from + 7))"); do echo "$i $what"; done |
      xargs -P "$JOBS" -L1 bash -c 'one "$0" "$1"'
    from="$((from + 8))"
  done
done
[ ! -f "$WORK/failed" ] || exit 1
for what in $KINDS; do
  killed="$(cat "$WORK/$what"-*.log | grep -c ': killed, opened' || true)"
  old="$(cat "$WORK/$what"-*.log | grep -c ': killed, opened 2042' || true)"
  echo "update killed at each of $killed steps ($what): the app opened after each ($old old, $((killed - old)) new)"
  want="$(want_of "$what")"
  if [ "$killed" -ne "$want" ]; then
    echo "$killed steps were killed, not $want ($what)" >&2
    at=$killed
    if [ "$killed" -lt "$want" ]; then
      # The last killed run has a truncated trace. Find the first full one in step order.
      for ((at = 1; at <= want; at++)); do
        [ ! -e "$WORK/$what.through.$at" ] || break
      done
    fi
    for sf in "$WORK/$what-$at.steps" "$WORK/$what-$((want + 1)).steps"; do
      if [ -f "$sf" ]; then
        echo "=== steps in $(basename "$sf") ===" >&2
        cat "$sf" >&2
        break
      fi
    done
    bad=1
  fi
  # (and it was through at the step after them: else as many steps were killed, but not each of the first $want)
  if [ "$want" -ne 0 ] && [ ! -e "$WORK/$what.through.$((want + 1))" ]; then
    echo "not through at step $((want + 1)) ($what)" >&2
    if [ "$killed" -eq "$want" ] && [ -f "$WORK/$what-$((want + 1)).steps" ]; then
      echo "=== steps in $what-$((want + 1)).steps ===" >&2
      cat "$WORK/$what-$((want + 1)).steps" >&2
    fi
    bad=1
  fi
done
[ -z "${bad:-}" ] || exit 1
echo "check-mac-update-kill: ok (${SECONDS}s)"
