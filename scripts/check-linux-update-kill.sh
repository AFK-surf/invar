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

# the kinds of install at once, half the cores each: a step waits about as long as it computes
JOBS=$((($(nproc) + 1) / 2))
sweep() {
  local what="$1" from=1 killed old gone
  while [ ! -f "$WORK/$what.through" ] && [ ! -f "$WORK/failed" ]; do
    [ "$from" -lt 1000 ] || { echo "no end of steps ($what)" >&2; return 1; }
    seq "$from" $((from + 4 * JOBS - 1)) | xargs -P "$JOBS" -I{} bash -c 'one {} '"$what"
    from=$((from + 4 * JOBS))
  done
  [ ! -f "$WORK/failed" ] || return 1
  killed="$(cat "$WORK/$what"-*.log | grep -c ': killed, opened' || true)"
  old="$(cat "$WORK/$what"-*.log | grep -c ': killed, opened 2042' || true)"
  # (an app with no slots, killed between its folder moved away and the new one moved in, is not there: only then)
  gone="$(cat "$WORK/$what"-*.log | grep -c ': killed, not there' || true)"
  # (fewer steps than an install has: the shim was not in it)
  [ "$((killed + gone))" -ge 20 ] || { echo "only $killed steps were killed ($what)" >&2; return 1; }
  echo "update killed at each of $killed steps ($what): the app opened after each ($old old, $((killed - old)) new)$([ "$what" != flat ] || echo ", but $gone between its two moves")"
}

SECONDS=0
PIDS=()
for what in new same flat; do
  sweep "$what" &
  PIDS+=($!)
done
FAIL=0
for pid in "${PIDS[@]}"; do wait "$pid" || FAIL=1; done
[ "$FAIL" -eq 0 ] || exit 1
echo "check-linux-update-kill: ok (${SECONDS}s)"
