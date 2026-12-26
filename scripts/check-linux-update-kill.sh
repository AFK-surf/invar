#!/usr/bin/env bash
# Linux: an update's install killed at each of its steps in turn (packages/host/tests/linux_updater_test.c --kill-at),
# with the real slot updater (packages/updater_cli) and a model installer: the app must open after every one of them,
# the old build or the new, and the next update must go in.
#   PIONC=/path/to/pionc2 bash scripts/check-linux-update-kill.sh
#   UPDATER_BIN=/path/to/updater bash scripts/check-linux-update-kill.sh   (packages/updater_cli, built already)
set -euo pipefail
cd "$(dirname "$0")/.."
PIONC="${PIONC:-$(command -v pionc2 || true)}"
[ -n "${UPDATER_BIN:-}" ] || [ -n "$PIONC" ] || { echo "neither UPDATER_BIN nor PIONC is set" >&2; exit 1; }
CC="${CC:-cc}"
WORK="$(mktemp -d)"
trap 'rm -rf "$WORK"' EXIT
export WORK

if [ -n "${UPDATER_BIN:-}" ]; then cp "$UPDATER_BIN" "$WORK/updater"; else "$PIONC" build packages/updater_cli -o "$WORK/updater"; fi \
  > "$WORK/build.log" 2>&1 &
BUILD=$!
# shellcheck disable=SC2046
"$CC" -O1 -Wall -Wextra -Werror -Wno-unused-function -D_GNU_SOURCE -Ipackages/host/compat -Ipackages/host/native \
  $(pkg-config --cflags glib-2.0 gio-2.0 gobject-2.0 zlib) packages/host/tests/linux_updater_test.c -o "$WORK/test" \
  $(pkg-config --libs glib-2.0 gio-2.0 gobject-2.0 zlib) -ldl
"$CC" -O1 -Wall -Wextra -Werror -shared -fPIC packages/host/tests/linux_kill_step.c -o "$WORK/kill_step.so" -ldl
wait "$BUILD" || { cat "$WORK/build.log" >&2; exit 1; }

one() {
  local dir="$WORK/$2-$1" rc=0
  mkdir -p "$dir"
  env -u INVAR_WINDOW -u INVAR_WINDOW_OF -u INVAR_UPDATER_BIN XDG_DATA_HOME="$dir" TEST_UPDATER="$WORK/updater" \
    TEST_KILL_SO="$WORK/kill_step.so" timeout 60 "$WORK/test" --kill-at "$1" "$2" > "$dir.log" 2>&1 || rc=$?
  case "$rc" in
    0) ;;
    3) touch "$WORK/$2.through" ;;
    4) [ "$2" = flat ] || { tail -n 30 "$dir.log" >&2; touch "$WORK/failed"; } ;;
    *) { echo "FAILED at step $1 ($2), rc=$rc"; tail -n 30 "$dir.log"; } >&2; touch "$WORK/failed" ;;
  esac
  rm -rf "$dir"
}
export -f one

# Single worker pool capped at nproc so the three sweeps never oversubscribe the machine.
JOBS="$(nproc)"
[ "$JOBS" -ge 1 ] || JOBS=1
report() {
  local what="$1" killed old gone
  killed="$(cat "$WORK/$what"-*.log | grep -c ': killed, opened' || true)"
  old="$(cat "$WORK/$what"-*.log | grep -c ': killed, opened 2042' || true)"
  # (an app with no slots, killed between its folder moved away and the new one moved in, is not there: only then)
  gone="$(cat "$WORK/$what"-*.log | grep -c ': killed, not there' || true)"
  # (fewer steps than an install has: the shim was not in it)
  [ "$((killed + gone))" -ge 20 ] || { echo "only $killed steps were killed ($what)" >&2; return 1; }
  echo "update killed at each of $killed steps ($what): the app opened after each ($old old, $((killed - old)) new)$([ "$what" != flat ] || echo ", but $gone between its two moves")"
}

SECONDS=0
from=1
batch=$((JOBS * 2))
while [ ! -f "$WORK/failed" ]; do
  todo=""
  for what in new same flat; do
    if [ ! -f "$WORK/$what.through" ]; then
      [ "$from" -lt 1000 ] || { echo "no end of steps ($what)" >&2; exit 1; }
      for step in $(seq "$from" $((from + batch - 1))); do
        todo+="$step $what"$'\n'
      done
    fi
  done
  [ -n "$todo" ] || break
  printf '%s' "$todo" | xargs -P "$JOBS" -n 2 bash -c '
    [ ! -f "$WORK/failed" ] || exit 0
    one "$1" "$2"
  ' _
  from=$((from + batch))
done
[ ! -f "$WORK/failed" ] || exit 1
FAIL=0
for what in new same flat; do
  report "$what" || FAIL=1
done
[ "$FAIL" -eq 0 ] || exit 1
echo "check-linux-update-kill: ok (${SECONDS}s)"
