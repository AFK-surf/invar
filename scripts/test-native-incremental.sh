#!/usr/bin/env bash
# Holds the incremental native build (scripts/native-build-one.sh + scripts/native-fingerprint.py) to its rules,
# with a real compiler ($CC, default cc). A target is rebuilt when anything it reads changes; a stale binary is worse
# than a slow build, so every doubt must rebuild:
#   - every way a file gets into a compile: quoted and angle includes (through -I, -iquote, -isystem), a macro
#     include, an include after a comment, a continued line, #include_next, #embed, -include, a header reached
#     through a .inc file, a new header that shadows one found later on the path;
#   - the command line, the compiler or SDK identity, the environment the compiler reads (CPATH, SDKROOT,
#     MACOSX_DEPLOYMENT_TARGET);
#   - fail closed: no stamp, an unreadable stamp, a dependency pass that fails, a missing or an empty output;
# and changing a file it does not read leaves it fresh. --reuse-archive looks at no input, but at every output.
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
CC="${CC:-cc}"
WORK="$(mktemp -d "${TMPDIR:-/tmp}/native-incr.XXXXXX")"
trap 'rm -rf "$WORK"' EXIT
cd "$WORK"

REUSE_ARCHIVE=0
INCREMENTAL=1
COMPILER_ID="cc 1|sdk 1"
NATIVE_FINGERPRINT="$ROOT/scripts/native-fingerprint.py"
# shellcheck source=native-build-one.sh
source "$ROOT/scripts/native-build-one.sh"

# Three-arg native_slots remains backward-compatible (gpu defaults to run_jobs).
(
  sub="$WORK/three-arg"
  mkdir -p "$sub"
  native_slots "$sub" 2 3
  [ ! -e "$sub/cc" ] && [ ! -e "$sub/run" ] && [ ! -e "$sub/gpu" ] || exit 1
  for ((i=0; i<3; i++)); do
    IFS= read -r -n 1 -t 5 -u 9 token || { echo "FAIL: 3-arg native_slots missing gpu slot" >&2; exit 1; }
  done
  if IFS= read -r -n 1 -t 1 -u 9 token 2>/dev/null; then
    echo "FAIL: 3-arg native_slots created extra gpu slot" >&2; exit 1
  fi
  for ((i=0; i<3; i++)); do printf '\n' >&9; done
)
# All three pools must return tokens even when every command fails. Run the
# contenders as separate shells, just like the background test groups.
native_slots "$WORK" 2 3 1
[ ! -e "$WORK/cc" ] && [ ! -e "$WORK/run" ] && [ ! -e "$WORK/gpu" ] || exit 1
cat > "$WORK/slot-probe" <<'PROBE'
set -eu
if [ -p /dev/fd/7 ] || [ -p /dev/fd/8 ] || [ -p /dev/fd/9 ]; then exit 90; fi
echo start >> "$1"
sleep 0.05
echo end >> "$1"
exit 23
PROBE
for fd in 7 8; do
  pids=()
  for ((i=0; i<25; i++)); do
    (
      # A lost token should fail the probe instead of hanging the suite.
      read() { builtin read -t 10 "$@"; }
      rc=0
      native_with_slot "$fd" "$BASH" "$WORK/slot-probe" "$WORK/events-$fd" || rc=$?
      [ "$rc" = 23 ] || { echo "FAIL: slot $fd returned $rc" >&2; exit 1; }
    ) &
    pids+=($!)
  done
  for pid in "${pids[@]}"; do wait "$pid"; done
  limit=3
  if [ "$fd" = 7 ]; then limit=2; fi
  awk -v limit="$limit" '
    /^start$/ { active++; count++; if (active > limit) bad=1 }
    /^end$/   { active--; if (active < 0) bad=1 }
    END { exit (bad || active || count != 25) }
  ' "$WORK/events-$fd" || { echo "FAIL: slot $fd concurrency" >&2; exit 1; }
  for ((i=0; i<limit; i++)); do
    IFS= read -r -n 1 -t 5 -u "$fd" token || { echo "FAIL: lost slot $fd" >&2; exit 1; }
  done
  for ((i=0; i<limit; i++)); do printf '\n' >&"$fd"; done
done
# Verify native_with_two_slots 9 8 bounds GPU concurrency to 1 and survives failed commands.
pids=()
for ((i=0; i<12; i++)); do
  (
    read() { builtin read -t 10 "$@"; }
    rc=0
    native_with_two_slots 9 8 "$BASH" "$WORK/slot-probe" "$WORK/events-gpu" || rc=$?
    [ "$rc" = 23 ] || { echo "FAIL: gpu two-slot returned $rc" >&2; exit 1; }
  ) &
  pids+=($!)
done
for pid in "${pids[@]}"; do wait "$pid"; done
awk '
  /^start$/ { active++; count++; if (active > 1) bad=1 }
  /^end$/   { active--; if (active < 0) bad=1 }
  END { exit (bad || active || count != 12) }
' "$WORK/events-gpu" || { echo "FAIL: gpu two-slot concurrency" >&2; exit 1; }
# Verify a plain slot-8 worker runs concurrently while a two-slot (9+8) holder waits on it.
mkfifo "$WORK/sync-a" "$WORK/sync-b"
FIFO_SYNC_TIMEOUT=15
FIFO_SYNC_TIMED_OUT="$WORK/fifo-sync.timeout"
rm -f "$FIFO_SYNC_TIMED_OUT" "$WORK/gpu-hold.pid" "$WORK/run-join.pid"
cat > "$WORK/gpu-hold" <<'HOLD'
set -eu
if [ -p /dev/fd/7 ] || [ -p /dev/fd/8 ] || [ -p /dev/fd/9 ]; then exit 90; fi
echo "$$" > "$3"
trap 'rm -f "$3"' EXIT
printf 'ready\n' > "$1"
IFS= read -r -t 10 line < "$2"
[ "$line" = go ]
HOLD
cat > "$WORK/run-join" <<'JOIN'
set -eu
if [ -p /dev/fd/7 ] || [ -p /dev/fd/8 ] || [ -p /dev/fd/9 ]; then exit 90; fi
echo "$$" > "$3"
trap 'rm -f "$3"' EXIT
IFS= read -r -t 10 line < "$1"
[ "$line" = ready ]
printf 'go\n' > "$2"
JOIN
(
  read() { builtin read -t 10 "$@"; }
  native_with_two_slots 9 8 "$BASH" "$WORK/gpu-hold" "$WORK/sync-a" "$WORK/sync-b" "$WORK/gpu-hold.pid"
) &
PID_GPU_HOLD=$!
(
  read() { builtin read -t 10 "$@"; }
  native_with_slot 8 "$BASH" "$WORK/run-join" "$WORK/sync-a" "$WORK/sync-b" "$WORK/run-join.pid"
) &
PID_RUN_JOIN=$!
(
  sleep_pid=""
  trap '[ -n "$sleep_pid" ] && kill "$sleep_pid" 2>/dev/null || true; [ -n "$sleep_pid" ] && wait "$sleep_pid" 2>/dev/null || true; exit 0' TERM
  sleep "$FIFO_SYNC_TIMEOUT" &
  sleep_pid=$!
  wait "$sleep_pid" 2>/dev/null || exit 0
  : > "$FIFO_SYNC_TIMED_OUT"
  for pf in "$WORK/gpu-hold.pid" "$WORK/run-join.pid"; do
    if [ -f "$pf" ]; then
      p="$(cat "$pf" 2>/dev/null || true)"
      case "$p" in ''|*[!0-9]*|0) ;; *) kill "$p" 2>/dev/null || true ;; esac
    fi
  done
  kill "$PID_GPU_HOLD" "$PID_RUN_JOIN" 2>/dev/null || true
) 6<&- 7<&- 8<&- 9<&- &
PID_FIFO_WATCHDOG=$!
RC_GPU_HOLD=0
RC_RUN_JOIN=0
wait "$PID_GPU_HOLD" || RC_GPU_HOLD=$?
wait "$PID_RUN_JOIN" || RC_RUN_JOIN=$?
kill "$PID_FIFO_WATCHDOG" 2>/dev/null || true
wait "$PID_FIFO_WATCHDOG" 2>/dev/null || true
rm -f "$WORK/sync-a" "$WORK/sync-b" "$WORK/gpu-hold.pid" "$WORK/run-join.pid"
if [ -e "$FIFO_SYNC_TIMED_OUT" ]; then
  echo "FAIL: gpu/run FIFO sync timed out after ${FIFO_SYNC_TIMEOUT}s" >&2
  exit 1
fi
if [ "$RC_GPU_HOLD" -ne 0 ] || [ "$RC_RUN_JOIN" -ne 0 ]; then
  echo "FAIL: gpu/run FIFO sync failed (gpu-hold rc=$RC_GPU_HOLD, run-join rc=$RC_RUN_JOIN)" >&2
  exit 1
fi
IFS= read -r -n 1 -t 5 -u 9 token || { echo "FAIL: lost slot 9" >&2; exit 1; }
printf '\n' >&9
echo "OK: compile, test, and gpu slots bound concurrency and survive failed commands"

# Verify INVAR_GPU_WAIT_FILE holds run_gpu_t before taking RUN_JOBS/GPU_JOBS slots so CPU run_t tasks
# proceed concurrently, releases run_gpu_t as soon as the file appears, and does not delay run_gpu_t
# when unset. Exercises the real run_timed definition from scripts/check-ios-host.sh.
(
  set -euo pipefail
  sub="$WORK/gpu-wait"
  mkdir -p "$sub"
  native_slots "$sub" 1 1 1
  BUILD_ONLY=0
  eval "$(awk '/^run_t\(\)/,/^}/' "$ROOT/scripts/check-ios-host.sh")"

  gate="$sub/web-shaders-gpu.done"
  events="$sub/events"
  rm -f "$gate" "$events" "$sub/timed-out"
  cat > "$sub/gpu-job" <<'GPUJOB'
set -eu
echo "gpu-start" >> "$1"
GPUJOB
  cat > "$sub/cpu-job" <<'CPUJOB'
set -eu
sleep 0.3
if [ -e "$1" ] && grep -qx "gpu-start" "$1"; then
  echo "FAIL: run_gpu_t ran before INVAR_GPU_WAIT_FILE existed" >&2
  exit 1
fi
echo "cpu-done" >> "$1"
: > "$2"
CPUJOB
  (
    INVAR_GPU_WAIT_FILE="$gate" run_gpu_t "$BASH" "$sub/gpu-job" "$events"
  ) &
  pid_gpu=$!
  (
    run_t "$BASH" "$sub/cpu-job" "$events" "$gate"
  ) &
  pid_cpu=$!
  (
    sleep_pid=""
    trap '[ -n "$sleep_pid" ] && kill "$sleep_pid" 2>/dev/null || true; [ -n "$sleep_pid" ] && wait "$sleep_pid" 2>/dev/null || true; exit 0' TERM
    sleep 15 &
    sleep_pid=$!
    wait "$sleep_pid" 2>/dev/null || exit 0
    : > "$sub/timed-out"
    kill "$pid_gpu" "$pid_cpu" 2>/dev/null || true
  ) 6<&- 7<&- 8<&- 9<&- &
  pid_wd=$!
  rc_gpu=0 rc_cpu=0
  wait "$pid_gpu" || rc_gpu=$?
  wait "$pid_cpu" || rc_cpu=$?
  kill "$pid_wd" 2>/dev/null || true
  wait "$pid_wd" 2>/dev/null || true
  if [ -e "$sub/timed-out" ]; then
    echo "FAIL: INVAR_GPU_WAIT_FILE test timed out" >&2
    exit 1
  fi
  [ "$rc_gpu" -eq 0 ] && [ "$rc_cpu" -eq 0 ] || { echo "FAIL: INVAR_GPU_WAIT_FILE rc gpu=$rc_gpu cpu=$rc_cpu" >&2; exit 1; }
  [ "$(tr '\n' ' ' < "$events")" = "cpu-done gpu-start " ] || { echo "FAIL: unexpected order: $(cat "$events")" >&2; exit 1; }

  # When unset, run_gpu_t runs immediately without waiting.
  rm -f "$events"
  (
    unset INVAR_GPU_WAIT_FILE
    run_gpu_t "$BASH" "$sub/gpu-job" "$events"
  )
  [ "$(tr '\n' ' ' < "$events")" = "gpu-start " ] || { echo "FAIL: unset INVAR_GPU_WAIT_FILE did not run immediately" >&2; exit 1; }
  echo "OK: INVAR_GPU_WAIT_FILE defers run_gpu_t without blocking run_t"
)

# Verify native_with_all_and_slot 9 2 8 excludes concurrent native_with_two_slots 9 8 workers,
# survives failed commands, allows another slot-8 worker to run concurrently, and honors INVAR_GPU_WAIT_FILE.
(
  set -euo pipefail
  sub="$WORK/gpu-excl"
  mkdir -p "$sub"
  native_slots "$sub" 1 2 2
  BUILD_ONLY=0
  GPU_JOBS=2
  eval "$(awk '/^run_t\(\)/,/^}/' "$ROOT/scripts/check-ios-host.sh")"

  events="$sub/events"
  rm -f "$events"
  cat > "$sub/excl-probe" <<'EPROBE'
set -eu
if [ -p /dev/fd/6 ] || [ -p /dev/fd/7 ] || [ -p /dev/fd/8 ] || [ -p /dev/fd/9 ]; then exit 90; fi
echo "excl-start" >> "$1"
sleep 0.08
echo "excl-end" >> "$1"
exit 19
EPROBE
  cat > "$sub/shared-probe" <<'SPROBE'
set -eu
if [ -p /dev/fd/6 ] || [ -p /dev/fd/7 ] || [ -p /dev/fd/8 ] || [ -p /dev/fd/9 ]; then exit 90; fi
echo "shared-start" >> "$1"
sleep 0.04
echo "shared-end" >> "$1"
exit 17
SPROBE
  # Deterministic dual-exclusive deadlock regression test: drain both fd 9 tokens, launch two
  # concurrent exclusive callers, and verify via a read wrapper that at most one caller is reading
  # fd 9 at a time (the other must remain blocked on the fd 6 mutex). Without fd 6, both callers
  # enter read -u 9 simultaneously and can split the two tokens or deadlock.
  IFS= read -r -n 1 -t 5 -u 9 tok1 || { echo "FAIL: could not drain fd 9 token 1" >&2; exit 1; }
  IFS= read -r -n 1 -t 5 -u 9 tok2 || { echo "FAIL: could not drain fd 9 token 2" >&2; exit 1; }
  rm -f "$events" "$sub/fd9-reader-0" "$sub/fd9-reader-1"
  e_pids=()
  for ((e=0; e<2; e++)); do
    (
      read() {
        local prev='' is_fd9=0 arg rc=0
        for arg in "$@"; do
          if [ "$prev" = "-u" ] && [ "$arg" = "9" ]; then is_fd9=1; fi
          prev="$arg"
        done
        if [ "$is_fd9" -eq 1 ]; then
          : > "$sub/fd9-reader-$e"
          builtin read -t 5 "$@" || rc=$?
          rm -f "$sub/fd9-reader-$e"
          return "$rc"
        fi
        builtin read -t 5 "$@"
      }
      rc=0
      native_with_all_and_slot 9 2 8 "$BASH" "$sub/excl-probe" "$events" || rc=$?
      [ "$rc" = 19 ] || { echo "FAIL: deterministic dual-exclusive caller $e returned $rc" >&2; exit 1; }
    ) &
    e_pids+=($!)
  done
  for ((w=0; w<50; w++)); do
    if [ -e "$sub/fd9-reader-0" ] || [ -e "$sub/fd9-reader-1" ]; then break; fi
    sleep 0.02
  done
  sleep 0.15
  fd9_readers=0
  [ -e "$sub/fd9-reader-0" ] && fd9_readers=$((fd9_readers + 1))
  [ -e "$sub/fd9-reader-1" ] && fd9_readers=$((fd9_readers + 1))
  printf '\n' >&9
  sleep 0.15
  printf '\n' >&9
  rc_bad=0
  for pid in "${e_pids[@]}"; do wait "$pid" || rc_bad=1; done
  if [ "$fd9_readers" -gt 1 ]; then
    echo "FAIL: deterministic dual-exclusive allowed $fd9_readers concurrent readers on fd 9 (expected <= 1)" >&2
    exit 1
  fi
  if [ "$fd9_readers" -eq 0 ]; then
    echo "FAIL: deterministic dual-exclusive observed 0 readers blocked on fd 9" >&2
    exit 1
  fi
  [ "$rc_bad" -eq 0 ] || { echo "FAIL: deterministic dual-exclusive caller failed" >&2; exit 1; }
  awk '
    /^excl-start$/ { if (excl) bad=1; excl++; ecount++ }
    /^excl-end$/   { excl--; if (excl < 0) bad=1 }
    END { exit (bad || excl || ecount != 2) }
  ' "$events" || { echo "FAIL: deterministic dual-exclusive concurrency violated:" >&2; cat "$events" >&2; exit 1; }

  # Two concurrent exclusive callers contending with 6 shared callers (must not deadlock on fd 9).
  rm -f "$events"
  for ((wave=0; wave<2; wave++)); do
    pids=()
    for ((e=0; e<2; e++)); do
      (
        read() { builtin read -t 10 "$@"; }
        rc=0
        native_with_all_and_slot 9 2 8 "$BASH" "$sub/excl-probe" "$events" || rc=$?
        [ "$rc" = 19 ] || { echo "FAIL: gpu exclusive returned $rc" >&2; exit 1; }
      ) &
      pids+=($!)
    done
    for ((i=0; i<6; i++)); do
      (
        read() { builtin read -t 10 "$@"; }
        rc=0
        native_with_two_slots 9 8 "$BASH" "$sub/shared-probe" "$events" || rc=$?
        [ "$rc" = 17 ] || { echo "FAIL: gpu shared returned $rc" >&2; exit 1; }
      ) &
      pids+=($!)
    done
    for pid in "${pids[@]}"; do wait "$pid"; done
  done
  awk '
    /^excl-start$/   { if (excl || shared) bad=1; excl++; ecount++ }
    /^excl-end$/     { excl--; if (excl < 0) bad=1 }
    /^shared-start$/ { if (excl || shared >= 2) bad=1; shared++; scount++ }
    /^shared-end$/   { shared--; if (shared < 0) bad=1 }
    END { exit (bad || excl || shared || ecount != 4 || scount != 12) }
  ' "$events" || { echo "FAIL: gpu exclusive concurrency violated:" >&2; cat "$events" >&2; exit 1; }

  # Verify a plain slot-8 worker runs concurrently while an exclusive (all 9 + one 8) holder waits on it.
  mkfifo "$sub/sync-a" "$sub/sync-b"
  (
    read() { builtin read -t 10 "$@"; }
    native_with_all_and_slot 9 2 8 "$BASH" "$WORK/gpu-hold" "$sub/sync-a" "$sub/sync-b" "$sub/gpu-hold.pid"
  ) &
  p_hold=$!
  (
    read() { builtin read -t 10 "$@"; }
    native_with_slot 8 "$BASH" "$WORK/run-join" "$sub/sync-a" "$sub/sync-b" "$sub/run-join.pid"
  ) &
  p_join=$!
  wait "$p_hold" && wait "$p_join"

  # Verify run_gpu_exclusive_t also honors INVAR_GPU_WAIT_FILE before acquiring slots.
  gate="$sub/wait-excl.done"
  rm -f "$gate" "$events"
  (
    INVAR_GPU_WAIT_FILE="$gate" run_gpu_exclusive_t "$BASH" "$sub/excl-probe" "$events" || [ $? -eq 19 ]
  ) &
  p_e=$!
  (
    sleep 0.2
    if [ -e "$events" ] && grep -qx "excl-start" "$events"; then
      echo "FAIL: run_gpu_exclusive_t ran before INVAR_GPU_WAIT_FILE existed" >&2
      exit 1
    fi
    echo "cpu-first" >> "$events"
    : > "$gate"
  ) &
  p_c=$!
  wait "$p_e" && wait "$p_c"
  [ "$(head -n 1 "$events")" = "cpu-first" ] || { echo "FAIL: unexpected exclusive wait order: $(cat "$events")" >&2; exit 1; }

  # Verify all tokens survived (1 on fd 6, 2 on fd 9, 2 on fd 8).
  IFS= read -r -n 1 -t 5 -u 6 token || { echo "FAIL: lost slot 6 after exclusive tests" >&2; exit 1; }
  for ((i=0; i<2; i++)); do
    IFS= read -r -n 1 -t 5 -u 9 token || { echo "FAIL: lost slot 9 after exclusive tests" >&2; exit 1; }
    IFS= read -r -n 1 -t 5 -u 8 token || { echo "FAIL: lost slot 8 after exclusive tests" >&2; exit 1; }
  done
  printf '\n' >&6
  for ((i=0; i<2; i++)); do printf '\n' >&9; printf '\n' >&8; done
  echo "OK: native_with_all_and_slot excludes shared GPU jobs, survives failures, and honors INVAR_GPU_WAIT_FILE"

  # Verify INVAR_GPU_TEST_TIMEOUT and INVAR_GPU_TEST_DEADLINE_EPOCH terminate hanging GPU test
  # children by exact PID, return 124, handle SIGTERM-ignoring children via SIGKILL, reject bad
  # numeric inputs, close fd 6/7/8/9, and return all slot tokens.
  drain_and_refill_gpu_tokens() {
    local check_fd6="$1" i
    if [ "$check_fd6" = "1" ]; then
      IFS= read -r -n 1 -t 5 -u 6 token || { echo "FAIL: lost slot 6" >&2; exit 1; }
    fi
    for ((i=0; i<2; i++)); do
      IFS= read -r -n 1 -t 5 -u 9 token || { echo "FAIL: lost slot 9 token $i" >&2; exit 1; }
      IFS= read -r -n 1 -t 5 -u 8 token || { echo "FAIL: lost slot 8 token $i" >&2; exit 1; }
    done
    if [ "$check_fd6" = "1" ]; then printf '\n' >&6; fi
    for ((i=0; i<2; i++)); do printf '\n' >&9; printf '\n' >&8; done
  }

  # 1) Time out the hanging child. Give both probes time to write their PID on a busy runner.
  cat > "$sub/hang-probe" <<'HPROBE'
set -eu
if [ -p /dev/fd/6 ] || [ -p /dev/fd/7 ] || [ -p /dev/fd/8 ] || [ -p /dev/fd/9 ]; then exit 90; fi
echo "$$" > "$1"
exec sleep 30
HPROBE
  hang_pid_file="$sub/hang.pid"
  rm -f "$hang_pid_file"
  hang_rc=0
  hang_err="$(INVAR_GPU_TEST_TIMEOUT=3 INVAR_GPU_TIMEOUT_SAMPLE=0 run_gpu_t "$BASH" "$sub/hang-probe" "$hang_pid_file" 2>&1)" || hang_rc=$?
  [ "$hang_rc" -eq 124 ] || { echo "FAIL: INVAR_GPU_TEST_TIMEOUT returned $hang_rc (want 124): $hang_err" >&2; exit 1; }
  case "$hang_err" in
    *"TIMEOUT bash after 3s (pid="*) ;;
    *) echo "FAIL: unexpected INVAR_GPU_TEST_TIMEOUT stderr: $hang_err" >&2; exit 1 ;;
  esac
  [ -f "$hang_pid_file" ] || { echo "FAIL: hang_pid_file missing after timeout test" >&2; exit 1; }
  hp="$(cat "$hang_pid_file")"
  if kill -0 "$hp" 2>/dev/null; then
    kill -KILL "$hp" 2>/dev/null || true
    echo "FAIL: timed-out GPU test child pid=$hp is still alive" >&2
    exit 1
  fi
  drain_and_refill_gpu_tokens 0

  # 2) Exhausted INVAR_GPU_TEST_DEADLINE_EPOCH does not launch the test, prints TIMEOUT, returns 124.
  rm -f "$sub/should-not-run"
  dl_rc=0
  dl_err="$(INVAR_GPU_TEST_TIMEOUT=45 INVAR_GPU_TEST_DEADLINE_EPOCH="$(( $(date +%s) - 5 ))" INVAR_GPU_TIMEOUT_SAMPLE=0 \
    run_gpu_t "$BASH" "$sub/hang-probe" "$sub/should-not-run" 2>&1)" || dl_rc=$?
  [ "$dl_rc" -eq 124 ] || { echo "FAIL: exhausted deadline returned $dl_rc (want 124): $dl_err" >&2; exit 1; }
  [ ! -e "$sub/should-not-run" ] || { echo "FAIL: exhausted deadline still launched test" >&2; exit 1; }
  case "$dl_err" in
    *"TIMEOUT bash deadline exhausted"*) ;;
    *) echo "FAIL: unexpected exhausted deadline stderr: $dl_err" >&2; exit 1 ;;
  esac
  drain_and_refill_gpu_tokens 0

  # 3) Active INVAR_GPU_TEST_DEADLINE_EPOCH caps execution even when INVAR_GPU_TEST_TIMEOUT=0.
  rm -f "$hang_pid_file"
  dlc_rc=0
  dlc_err="$(INVAR_GPU_TEST_TIMEOUT=0 INVAR_GPU_TEST_DEADLINE_EPOCH="$(( $(date +%s) + 3 ))" INVAR_GPU_TIMEOUT_SAMPLE=0 \
    run_gpu_t "$BASH" "$sub/hang-probe" "$hang_pid_file" 2>&1)" || dlc_rc=$?
  [ "$dlc_rc" -eq 124 ] || { echo "FAIL: active deadline returned $dlc_rc (want 124): $dlc_err" >&2; exit 1; }
  case "$dlc_err" in
    *"TIMEOUT bash after "*"s (pid="*) ;;
    *) echo "FAIL: unexpected active deadline stderr: $dlc_err" >&2; exit 1 ;;
  esac
  [ -f "$hang_pid_file" ] || { echo "FAIL: hang_pid_file missing after active deadline test" >&2; exit 1; }
  hp="$(cat "$hang_pid_file")"
  if kill -0 "$hp" 2>/dev/null; then
    kill -KILL "$hp" 2>/dev/null || true
    echo "FAIL: deadline-terminated child pid=$hp is still alive" >&2
    exit 1
  fi
  drain_and_refill_gpu_tokens 0

  # 4) SIGTERM-ignoring child under run_gpu_exclusive_t hits SIGKILL path, keeps fd 6/7/8/9 closed,
  #    and returns every token on fd 6, 9, and 8.
  cat > "$sub/term-ignore-probe" <<'TIPROBE'
set -eu
if [ -p /dev/fd/6 ] || [ -p /dev/fd/7 ] || [ -p /dev/fd/8 ] || [ -p /dev/fd/9 ]; then exit 90; fi
trap '' TERM
echo "$$" > "$1"
exec sleep 30
TIPROBE
  rm -f "$hang_pid_file"
  sig_rc=0
  sig_err="$(INVAR_GPU_TEST_TIMEOUT=3 INVAR_GPU_TIMEOUT_SAMPLE=0 \
    run_gpu_exclusive_t "$BASH" "$sub/term-ignore-probe" "$hang_pid_file" 2>&1)" || sig_rc=$?
  [ "$sig_rc" -eq 124 ] || { echo "FAIL: SIGTERM-ignore exclusive test returned $sig_rc (want 124): $sig_err" >&2; exit 1; }
  [ -f "$hang_pid_file" ] || { echo "FAIL: hang_pid_file missing after SIGTERM-ignore test" >&2; exit 1; }
  hp="$(cat "$hang_pid_file")"
  if kill -0 "$hp" 2>/dev/null; then
    kill -KILL "$hp" 2>/dev/null || true
    echo "FAIL: SIGTERM-ignoring child pid=$hp survived watchdog SIGKILL" >&2
    exit 1
  fi
  drain_and_refill_gpu_tokens 1

  # 5) Invalid numeric timeout / deadline values fail cleanly with rc=2; 00 disables cleanly.
  bad_rc=0
  INVAR_GPU_TEST_TIMEOUT=abc run_gpu_t true 2>/dev/null || bad_rc=$?
  [ "$bad_rc" -eq 2 ] || { echo "FAIL: non-numeric INVAR_GPU_TEST_TIMEOUT returned $bad_rc (want 2)" >&2; exit 1; }
  bad_rc=0
  INVAR_GPU_TEST_DEADLINE_EPOCH=12x run_gpu_t true 2>/dev/null || bad_rc=$?
  [ "$bad_rc" -eq 2 ] || { echo "FAIL: non-numeric INVAR_GPU_TEST_DEADLINE_EPOCH returned $bad_rc (want 2)" >&2; exit 1; }
  INVAR_GPU_TEST_TIMEOUT=00 INVAR_GPU_TEST_DEADLINE_EPOCH=00 run_gpu_t true
  drain_and_refill_gpu_tokens 1
  echo "OK: INVAR_GPU_TEST_TIMEOUT and INVAR_GPU_TEST_DEADLINE_EPOCH terminate hanging GPU tests, kill TERM-ignoring children, reject bad values, and return all slots"
)

# Verify wait_for_gate_files waits for every non-empty gate file, skips empty entries,
# and --build-only bypasses execution cleanly.
(
  set -euo pipefail
  sub="$WORK/gate-helper"
  mkdir -p "$sub"
  eval "$(awk '/^wait_for_gate_files\(\)/,/^}/' "$ROOT/scripts/check-ios-host.sh")"
  eval "$(awk '/^run_t\(\)/,/^}/' "$ROOT/scripts/check-ios-host.sh")"

  g1="$sub/g1.done"
  g2="$sub/g2.done"
  out="$sub/order"
  rm -f "$g1" "$g2" "$out"
  (
    wait_for_gate_files gate_test "" "$g1" "$g2"
    echo "unblocked" >> "$out"
  ) &
  p_wait=$!
  sleep 0.15
  if [ -e "$out" ]; then echo "FAIL: wait_for_gate_files returned before gates existed" >&2; exit 1; fi
  : > "$g1"
  sleep 0.15
  if [ -e "$out" ]; then echo "FAIL: wait_for_gate_files returned before second gate existed" >&2; exit 1; fi
  : > "$g2"
  wait "$p_wait"
  [ "$(cat "$out")" = "unblocked" ] || { echo "FAIL: wait_for_gate_files order" >&2; exit 1; }

  # BUILD_ONLY=1 skips running commands without touching slot fds.
  BUILD_ONLY=1
  b_out="$(run_gpu_exclusive_t /nonexistent/binary/must/not/run)"
  case "$b_out" in
    *"BUILT  run (not run: --build-only)"*) ;;
    *) echo "FAIL: unexpected BUILD_ONLY=1 output: $b_out" >&2; exit 1 ;;
  esac

  # INVAR_GPU_WAIT_FILE timeout warns with relative timestamp and proceeds cleanly.
  missing_gate="$sub/never-created.done"
  rm -f "$missing_gate"
  warn_out="$(INVAR_STEP_START_EPOCH="$(date +%s)" INVAR_GPU_WAIT_TIMEOUT=1 wait_for_gate_files apple_views_test "$missing_gate" 2>&1)"
  case "$warn_out" in
    *"WARN   apple_views_test: timed out after 1s waiting for $missing_gate (at +"*"s); proceeding"*) ;;
    *) echo "FAIL: unexpected wait_for_gate_files timeout warning: $warn_out" >&2; exit 1 ;;
  esac

  # Verify heavy Metal tests apple_render_sleep_test and apple_render_veil_test wait for WebKit tests to finish.
  grep -Fq 'wait_for_gate_files apple_render_sleep_test' "$ROOT/scripts/check-ios-host.sh" \
    || { echo "FAIL: check-ios-host.sh missing WebKit gate for apple_render_sleep_test" >&2; exit 1; }
  grep -Fq 'wait_for_gate_files apple_render_veil_test' "$ROOT/scripts/check-ios-host.sh" \
    || { echo "FAIL: check-ios-host.sh missing WebKit gate for apple_render_veil_test" >&2; exit 1; }
  echo "OK: wait_for_gate_files, timeout warning, and --build-only semantics"

  # Verify wait_for_any_gate_file unblocks as soon as any non-empty gate appears and warns on timeout.
  eval "$(awk '/^wait_for_any_gate_file\(\)/,/^}/' "$ROOT/scripts/check-ios-host.sh")"
  (
    # Already-open and empty gate lists must not start an interpreter.
    python3() { echo "FAIL: unexpected gate waiter" >&2; exit 1; }
    wait_for_gate_files ready "" "$g1" "$g2"
    wait_for_any_gate_file ready "$missing_gate" "" "$g2"
    wait_for_any_gate_file ready "" ""
  )
  # An all-gate timeout releases only that gate. Each absent file gets a
  # warning, even when another gate is open and the paths contain spaces.
  both="$(INVAR_GPU_WAIT_TIMEOUT=0 wait_for_gate_files check "$sub/one missing" "$g1" "$sub/another missing" 2>&1)"
  case "$both" in
    *"waiting for $sub/one missing (at +"*"waiting for $sub/another missing (at +"*) ;;
    *) echo "FAIL: expected both gate timeout warnings: $both" >&2; exit 1 ;;
  esac
  for which in first second; do
    a1="$sub/any-$which-1.done"
    a2="$sub/any-$which-2.done"
    aout="$sub/any-$which.out"
    rm -f "$a1" "$a2" "$aout"
    (
      wait_for_any_gate_file apple_views_test "" "$a1" "$a2"
      echo "any-ok" > "$aout"
    ) &
    p_any=$!
    sleep 0.15
    if [ -e "$aout" ]; then echo "FAIL: wait_for_any_gate_file ($which) returned before any gate existed" >&2; exit 1; fi
    if [ "$which" = "first" ]; then : > "$a1"; else : > "$a2"; fi
    wait "$p_any"
    [ "$(cat "$aout")" = "any-ok" ] || { echo "FAIL: wait_for_any_gate_file ($which) did not unblock" >&2; exit 1; }
  done
  any_warn="$(INVAR_STEP_START_EPOCH="$(date +%s)" INVAR_GPU_WAIT_TIMEOUT=1 wait_for_any_gate_file apple_views_test "$sub/any-miss-1" "$sub/any-miss-2" 2>&1)"
  case "$any_warn" in
    *"WARN   apple_views_test: timed out after 1s waiting for any of "*" (at +"*"s); proceeding"*) ;;
    *) echo "FAIL: unexpected wait_for_any_gate_file timeout warning: $any_warn" >&2; exit 1 ;;
  esac
  grep -Fq 'wait_for_any_gate_file apple_views_test "$INVAR_GPU_WAIT_FILE" "$SLOT_DIR/apple-views-1.done"' "$ROOT/scripts/check-ios-host.sh" \
    || { echo "FAIL: check-ios-host.sh missing wait_for_any_gate_file for dual-lane apple_views_test --part 3" >&2; exit 1; }
  grep -Fq 'wait_for_any_gate_file apple_views_test "$INVAR_GPU_WAIT_FILE" "$SLOT_DIR/apple-views-2.done"' "$ROOT/scripts/check-ios-host.sh" \
    || { echo "FAIL: check-ios-host.sh missing wait_for_any_gate_file for dual-lane apple_views_test --part 4" >&2; exit 1; }
  echo "OK: wait_for_any_gate_file unblocks on first gate and warns on timeout"
)

# Drive the real WebKit workers with explicit completions. A part can only
# borrow a lane after the previous owner has finished. No WebKit required.
for mode in apple apple-keys-first both; do
  (
    set -euo pipefail
    SLOT_DIR="$WORK/webkit-$mode"
    TEST_LOG_DIR="$SLOT_DIR"
    OUT_DIR="$SLOT_DIR"
    INVAR_GPU_WAIT_FILE=""
    INVAR_GPU_WAIT_TIMEOUT=5
    BUILD_ONLY=0
    mkdir -p "$SLOT_DIR"
    cd "$SLOT_DIR"
    if [ "$mode" = both ]; then
      INVAR_GPU_WAIT_FILE="$SLOT_DIR/chrome.done"
      : > mac-page-keys.done
    fi
    eval "$(awk '/^wait_for_gate_files\(\)/,/^}/; /^wait_for_any_gate_file\(\)/,/^}/' "$ROOT/scripts/check-ios-host.sh")"
    build_one() { :; }
    run_waiting() {
      local part="${1##*/}-$3"
      echo "$part" >> ran
      : > "$part.started"
      case "$part" in
        apple_views_test-1|apple_views_test-2|apple_views_test-3|apple_views_test-4|apple_webview_test-2|apple_webview_test-5)
          wait_for_gate_files "$part" "$part.release" ;;
        apple_webview_test-6) return 9 ;;  # A borrowed lane must propagate failure.
      esac
    }
    run_t() { run_waiting "$@"; }
    started() {
      wait_for_gate_files "$1" "$1.started"
      [ -f "$1.started" ] || { echo "FAIL: $mode did not start $1" >&2; exit 1; }
    }
    eval "$(sed -n '/^  # apple_views_test waits /,/^  PID_APPLE_WEBVIEW=\$!/p' "$ROOT/scripts/check-ios-host.sh")"
    started apple_views_test-1
    if [ "$mode" = both ]; then
      started apple_views_test-2
      [ ! -f apple_views_test-3.started ] && [ ! -f apple_views_test-4.started ] && [ ! -f apple_views_test-5.started ] || exit 1
      : > chrome.done
      started apple_views_test-3
      started apple_views_test-4
      : > apple_views_test-2.release
    elif [ "$mode" = apple-keys-first ]; then
      started apple_views_test-2
      started apple_views_test-3
      [ ! -f apple_views_test-4.started ] || exit 1
      : > mac-page-keys.done
      started apple_views_test-4
      sleep 0.15
      [ ! -f apple_webview_test-5.started ] || exit 1
      : > apple_views_test-2.release
    else
      started apple_views_test-2
      started apple_views_test-3
      [ ! -f apple_views_test-4.started ] || exit 1
      : > apple_views_test-2.release
      started apple_views_test-4
      [ ! -f apple_webview_test-5.started ] || exit 1
      : > mac-page-keys.done
    fi
    : > apple_views_test-1.release
    started apple_webview_test-2
    started apple_webview_test-5
    [ ! -f apple_webview_test-6.started ] && [ ! -f apple_webview_test-3.started ] || exit 1
    : > apple_views_test-3.release
    : > apple_views_test-4.release
    started apple_webview_test-6
    started apple_webview_test-3
    [ ! -f apple-webview.done ] || exit 1
    : > apple_webview_test-2.release
    : > apple_webview_test-5.release
    wait "$PID_VIEWS"
    rc=0
    wait "$PID_APPLE_WEBVIEW" || rc=$?
    [ "$rc" -eq 1 ] && [ -e apple-webview.done ] && [ -e apple-views.done ] || exit 1
    printf '%s\n' apple_views_test-{1,2,3,4,5} apple_webview_test-{1,2,3,4,5,6} | LC_ALL=C sort > expected
    LC_ALL=C sort ran | diff -u expected -
    if grep -q 'timed out' ./*.log; then echo "FAIL: WebKit gate timed out" >&2; exit 1; fi
    echo "OK: WebKit scheduling ($mode), all 11 parts and borrowed lane failure"
  )
done

# Verify dual-lane WebKit concurrency caps under both Chrome/views completion orders.
for order in views-first chrome-first; do
  (
    set -euo pipefail
    SLOT_DIR="$WORK/webkit-cap-$order"
    TEST_LOG_DIR="$SLOT_DIR"
    OUT_DIR="$SLOT_DIR"
    INVAR_GPU_WAIT_FILE="$SLOT_DIR/chrome.done"
    INVAR_GPU_WAIT_TIMEOUT=5
    BUILD_ONLY=0
    mkdir -p "$SLOT_DIR"
    cd "$SLOT_DIR"
    : > mac-page-keys.done
    eval "$(awk '/^wait_for_gate_files\(\)/,/^}/; /^wait_for_any_gate_file\(\)/,/^}/' "$ROOT/scripts/check-ios-host.sh")"
    build_one() { :; }
    run_waiting() {
      local part="${1##*/}-$3"
      : > "$part.started"
      case "$part" in
        apple_views_test-1|apple_views_test-2|apple_views_test-3|apple_views_test-4|apple_webview_test-2|apple_webview_test-5)
          wait_for_gate_files "$part" "$part.release" ;;
      esac
    }
    run_t() { run_waiting "$@"; }
    started() {
      wait_for_gate_files "$1" "$1.started"
      [ -f "$1.started" ] || { echo "FAIL: $order did not start $1" >&2; exit 1; }
    }
    eval "$(sed -n '/^  # apple_views_test waits /,/^  PID_APPLE_WEBVIEW=\$!/p' "$ROOT/scripts/check-ios-host.sh")"
    started apple_views_test-1
    started apple_views_test-2
    if [ "$order" = views-first ]; then
      # Chrome still pending: even after views 1 & 2 finish, only views 3 & 4 take their lanes (<=2 WebKit).
      : > apple_views_test-1.release
      started apple_views_test-3
      [ ! -e apple_webview_test-2.started ] || { echo "FAIL: $order started apple_webview_test-2 before chrome.done" >&2; exit 1; }
      : > apple_views_test-2.release
      started apple_views_test-4
      sleep 0.25
      for w in 1 2 3 4 5 6; do
        [ ! -e "apple_webview_test-$w.started" ] || { echo "FAIL: $order started apple_webview_test-$w before chrome.done" >&2; exit 1; }
      done
      : > chrome.done
      started apple_webview_test-2
      started apple_webview_test-5
      : > apple_views_test-3.release
      : > apple_views_test-4.release
      : > apple_webview_test-2.release
      : > apple_webview_test-5.release
    else
      # Chrome finishes while views 1 & 2 still run: only views 3 & 4 may borrow lanes (<=4 WebKit incl. page_keys);
      # apple_webview_test must wait until views 1 & 2 finish.
      : > chrome.done
      started apple_views_test-3
      started apple_views_test-4
      sleep 0.25
      for w in 1 2 3 4 5 6; do
        [ ! -e "apple_webview_test-$w.started" ] || { echo "FAIL: $order started apple_webview_test-$w while views 1/2 still running" >&2; exit 1; }
      done
      : > apple_views_test-1.release
      started apple_webview_test-2
      [ ! -e apple_webview_test-5.started ] || { echo "FAIL: $order started apple_webview_test-5 before views 2 finished" >&2; exit 1; }
      : > apple_views_test-2.release
      started apple_webview_test-5
      : > apple_views_test-3.release
      : > apple_views_test-4.release
      : > apple_webview_test-2.release
      : > apple_webview_test-5.release
    fi
    wait "$PID_VIEWS"
    wait "$PID_APPLE_WEBVIEW"
    if grep -q 'timed out' ./*.log; then echo "FAIL: $order gate timed out" >&2; exit 1; fi
    echo "OK: dual-lane WebKit concurrency cap ($order)"
  )
done

# Exercise the archive export check with the real list of required symbols.
(
  set -euo pipefail
  sub="$WORK/export-check"
  mkdir -p "$sub"
  cd "$sub"
  sed -n '/^REQUIRED_SYMS=(/,/^PY$/p' "$ROOT/scripts/check-ios-host.sh" > check.sh
  cat > nm <<'NM'
#!/bin/sh
[ "$1" = -gU ] && [ "$2" = "test archive.a" ] || exit 2
cat symbols
exit "${NM_RC:-0}"
NM
  chmod +x nm
  export LIB="test archive.a" PATH="$sub:$PATH"
  awk '/^  _[[:alnum:]_]+$/ {print "00000000 T " $1}' check.sh > symbols
  grep -q ' T _pion_host_app_scheme$' symbols
  "$BASH" -e check.sh > ok
  [ "$(grep -c '^  OK ' ok)" -eq "$(wc -l < symbols)" ]
  if NM_RC=9 "$BASH" -e check.sh > log 2>&1; then
    echo "FAIL: ignored nm failure after listing all symbols" >&2; exit 1
  fi
  sed '/ T _pion_host_app_scheme$/d' symbols > partial
  printf '%s\n' '0000 D _pion_host_app_scheme' '0000 T _pion_host_app_scheme_extra' >> partial
  mv partial symbols
  if "$BASH" -e check.sh > log 2>&1; then
    echo "FAIL: accepted a data symbol or prefix as a text export" >&2; exit 1
  fi
  grep -q '^  MISS _pion_host_app_scheme$' log
  echo "OK: archive export checks require exact text symbols and successful nm"
)

# Verify critical-path trio (apple_views_test, apple_webview_test, mac_page_keys_test) scheduling:
#   1) All three start before every non-critical job, and every non-critical job waits for all three
#      *-built.done gates before its first build_one (including ios_archive, apple_webview_syms, mac_syntax).
#   2) Under a simulated BUILD_ONLY=1 run with the real wait_for_gate_files helper, the trio completes
#      compiling before any non-critical target begins compiling, with zero deadlock.
#   3) The real PID_APPLE_WEBVIEW_SYMS block runs independently and fails closed on a symbol collision
#      or missing _iv_web_create export.
(
  set -euo pipefail
  python3 - "$ROOT/scripts/check-ios-host.sh" <<'PY'
import re, sys

text = open(sys.argv[1], encoding="utf-8").read()
lines = text.splitlines()

def line_of(needle):
    for i, line in enumerate(lines, 1):
        if needle in line:
            return i
    raise AssertionError(f"missing: {needle}")

# Critical trio must be launched first, right after PID_VIEWS.
p_views = line_of("  PID_VIEWS=$!")
p_wv = line_of("  PID_APPLE_WEBVIEW=$!")
p_pk = line_of("  PID_MAC_PAGE_KEYS=$!")
assert p_views < p_wv < p_pk, f"critical trio order wrong: views={p_views}, webview={p_wv}, page_keys={p_pk}"

non_crit_pids = []
for i, line in enumerate(lines, 1):
    m = re.match(r"^  (PID_[A-Z0-9_]+)=\$!$", line)
    if m and m.group(1) not in ("PID_VIEWS", "PID_APPLE_WEBVIEW", "PID_MAC_PAGE_KEYS"):
        non_crit_pids.append((m.group(1), i))
assert len(non_crit_pids) >= 30, f"expected >= 30 non-critical jobs, got {len(non_crit_pids)}"
for name, ln in non_crit_pids:
    assert ln > p_pk, f"non-critical job {name} (L{ln}) started before PID_MAC_PAGE_KEYS (L{p_pk})"

# PID_APPLE_WEBVIEW must not build apple_webview.o / apple_views_mac.o and must touch apple-webview-built.done.
wv_block = "\n".join(lines[p_views:p_wv])
assert "apple-webview-built.done" in wv_block, "PID_APPLE_WEBVIEW missing apple-webview-built.done"
assert "build_one apple_webview.o" not in wv_block, "PID_APPLE_WEBVIEW still builds apple_webview.o"
assert "build_one apple_views_mac.o" not in wv_block, "PID_APPLE_WEBVIEW still builds apple_views_mac.o"

# PID_MAC_PAGE_KEYS must touch mac-page-keys-built.done in trap and after build_one.
pk_block = "\n".join(lines[p_wv:p_pk])
assert pk_block.count("mac-page-keys-built.done") >= 2, "PID_MAC_PAGE_KEYS missing mac-page-keys-built.done trap/touch"

# PID_APPLE_WEBVIEW_SYMS must be awaited and logged.
assert 'wait "$PID_APPLE_WEBVIEW_SYMS" || AN_FAIL=1' in text, "PID_APPLE_WEBVIEW_SYMS not awaited"
assert '"$TEST_LOG_DIR/apple-webview-syms.log"' in text, "apple-webview-syms.log missing from aggregate output"

# The single early CPU-bound priority worker (PID_GPU3D_EXEC) registers early and gates individually.
# PID_TEXT waits for the WebKit gate before entering run_big3_worker so it overlaps the idle Metal tail
# without holding big3.apple-text.wait or starving WebKit. mac_tray_panel_test is mostly AppKit/timer wait
# and runs with run_waiting after the shared critical-build barrier. Every other worker, including the nested
# mac_syntax, must start strictly after the foreground wait in the parent.
gates = ("apple-views-built.done", "apple-webview-built.done", "mac-page-keys-built.done")
priority = {"PID_GPU3D_EXEC"}
for gate, end in zip(gates, (p_views, p_wv, p_pk)):
    # A failed build must release the shared wait just as a successful one does.
    start = max(i for i in range(end) if lines[i] == "  (")
    worker = lines[start:end]
    assert any(line.startswith("    trap ") and gate in line for line in worker), gate
    assert any(line.lstrip().startswith("touch ") and gate in line for line in worker), gate
    assert text.count(gate) >= len(priority) + 3  # each priority worker, the parent, trap and touch
barrier = line_of("  wait_for_gate_files native_builds ")
assert lines[barrier - 1] == "  wait_for_gate_files native_builds \\"
assert lines[barrier] == "    " + " ".join(f'"$SLOT_DIR/{gate}"' for gate in gates)
gpu3d = line_of("  PID_GPU3D_EXEC=$!")
assert gpu3d < barrier and all(not line.strip() or line.lstrip().startswith("#") for line in lines[gpu3d:barrier-1])
assert {name for name, ln in non_crit_pids if ln < barrier} == priority
text_ln = line_of("  PID_TEXT=$!")
assert text_ln > barrier, "PID_TEXT must start after native_builds barrier and wait for WebKit before big3 lock"
tray = line_of("  PID_MAC_TRAY_PANEL=$!")
assert tray > barrier, "PID_MAC_TRAY_PANEL should start after native_builds barrier"
tray_start = max(i for i in range(tray) if lines[i] == "  (")
tray_block = "\n".join(lines[tray_start:tray])
assert 'wait_for_gate_files mac_tray_panel_test "$SLOT_DIR/mac-page-keys.done"' in tray_block
assert "apple-webview.done" not in tray_block, "PID_MAC_TRAY_PANEL must not wait on apple-webview.done"
assert 'run_waiting "$OUT_DIR/mac_tray_panel_test"' in tray_block
prev_ln = p_pk
for name, ln in non_crit_pids:
    block = "\n".join(lines[prev_ln:ln])
    if name in priority:
        assert "run_big3_worker " in block
        assert "INVAR_BIG3_RESERVE_GATE" not in block, f"{name} (L{ln}) must not set INVAR_BIG3_RESERVE_GATE"
        if name == "PID_GPU3D_EXEC":
            assert 'export GPU3D_FUZZ_SECS="${INVAR_MACOS_GPU3D_FUZZ_SECS:-1.0}"' in block, (
                "PID_GPU3D_EXEC must default GPU3D_FUZZ_SECS via INVAR_MACOS_GPU3D_FUZZ_SECS:-1.0"
            )
        m_big3 = re.search(
            r'run_big3_worker\s+\S+\s+\S+\s+\S+\s+\\\n\s+"\$SLOT_DIR/apple-views-built\.done"\s+"\$SLOT_DIR/apple-webview-built\.done"\s+"\$SLOT_DIR/mac-page-keys-built\.done"\s+\\',
            block,
        )
        assert m_big3, f"{name} (L{ln}) must pass mac-page-keys-built.done as the 3rd gate arg to run_big3_worker"
        for gate in gates:
            assert gate in block, f"{name} (L{ln}) missing gate {gate}"
    elif name == "PID_TEXT":
        start = max(i for i in range(prev_ln, ln) if lines[i].strip() == "(")
        assert start > barrier, "PID_TEXT starts before all three critical builds"
        block_text = "\n".join(lines[start:ln])
        assert "INVAR_BIG3_RESERVE_GATE" not in block_text, "PID_TEXT must not set INVAR_BIG3_RESERVE_GATE"
        wk_guard = (
            'if [ "$BUILD_ONLY" != "1" ]; then\n'
            '      wait_for_gate_files apple_text_test \\\n'
            '        "$SLOT_DIR/apple-views.done" "$SLOT_DIR/apple-webview.done" "$SLOT_DIR/mac-page-keys.done"\n'
            '    fi'
        )
        wk_pos = re.sub(r"[ \t]+", " ", block_text).find(re.sub(r"[ \t]+", " ", wk_guard))
        b3_pos = re.sub(r"[ \t]+", " ", block_text).find("run_big3_worker apple-text apple_text_test")
        assert wk_pos != -1, "PID_TEXT missing BUILD_ONLY guard waiting on WebKit .done gates"
        assert b3_pos != -1 and wk_pos < b3_pos, "PID_TEXT must wait on WebKit .done gates before run_big3_worker"
        m_big3 = re.search(
            r'run_big3_worker\s+apple-text\s+apple_text_test\s+\S+\s+\\\n\s+"\$SLOT_DIR/apple-views-built\.done"\s+"\$SLOT_DIR/apple-webview-built\.done"\s+"\$SLOT_DIR/mac-page-keys-built\.done"\s+\\',
            block_text,
        )
        assert m_big3, "PID_TEXT must pass all three *-built.done gates to run_big3_worker"
    else:
        start = next(i for i in range(prev_ln, ln) if lines[i].strip() == "(")
        assert start > barrier, f"{name} starts before all three critical builds"
        block_text = "\n".join(lines[start:ln])
        for gate in gates:
            assert gate not in block_text, f"{name} repeats the common wait ({gate})"
    prev_ln = ln
syn_start = line_of('  if [ "$REUSE_ARCHIVE" != "1" ]; then')
syn_end = line_of("    PID_MAC_SYNTAX=$!")
assert barrier < syn_start < syn_end
assert 'build_one "mac-syntax-' in "\n".join(lines[syn_start:syn_end])

# Deferred short mac_app.m targets must wait on apple-webview.done before their first build_one
# when BUILD_ONLY != 1, while PID_MAC_TRAY_PANEL stays un-deferred.
deferred = (
    ("PID_MAC_BEFORE_QUIT", "mac_before_quit_test"),
    ("PID_MAC_LINK_WATCHDOG", "mac_link_watchdog_test"),
    ("PID_MAC_UPDATER", "mac_updater_test"),
    ("PID_MAC_SYNTAX", "mac_syntax"),
)
for pid_var, label in deferred:
    end = line_of(f"{pid_var}=$!")
    start = max(i for i in range(end) if lines[i].strip() == "(")
    blk = "\n".join(lines[start:end])
    guard = (
        'if [ "$BUILD_ONLY" != "1" ]; then\n'
        f'      wait_for_gate_files {label} "$SLOT_DIR/apple-webview.done"\n'
        '    fi'
    )
    guard_norm = re.sub(r"[ \t]+", " ", guard)
    blk_norm = re.sub(r"[ \t]+", " ", blk)
    g_pos = blk_norm.find(guard_norm)
    b_pos = blk_norm.find("build_one ")
    assert g_pos != -1, f"{pid_var} missing BUILD_ONLY guard waiting on apple-webview.done"
    assert b_pos != -1 and g_pos < b_pos, f"{pid_var} must wait on apple-webview.done before its first build_one"

PY

  sub="$WORK/crit-sched"
  mkdir -p "$sub/slots"
  eval "$(awk '/^wait_for_gate_files\(\)/,/^}/' "$ROOT/scripts/check-ios-host.sh")"
  eval "$(awk '/^run_t\(\)/,/^}/' "$ROOT/scripts/check-ios-host.sh")"

  events="$sub/events"
  : > "$events"
  SLOT_DIR="$sub/slots"
  BUILD_ONLY=1
  INVAR_GPU_WAIT_TIMEOUT=5

  # Launch trio with staggered compile times, and non-critical jobs waiting on all three *-built.done.
  crit_pids=()
  for spec in "apple_views_test:apple-views-built.done:0.20" "apple_webview_test:apple-webview-built.done:0.15" "mac_page_keys_test:mac-page-keys-built.done:0.10"; do
    IFS=: read -r cname cgate cdelay <<< "$spec"
    (
      set -euo pipefail
      trap 'touch "$SLOT_DIR/$cgate"' EXIT
      sleep "$cdelay"
      echo "built:$cname" >> "$events"
      touch "$SLOT_DIR/$cgate"
      run_t "/nonexistent/$cname" >/dev/null
    ) &
    crit_pids+=($!)
  done
  nc_pids=()
  for ncname in apple_render_batch_test ios_archive apple_webview_syms apple_text_test mac_syntax; do
    (
      set -euo pipefail
      wait_for_gate_files "$ncname" \
        "$SLOT_DIR/apple-views-built.done" "$SLOT_DIR/apple-webview-built.done" "$SLOT_DIR/mac-page-keys-built.done"
      echo "built:$ncname" >> "$events"
      run_t "/nonexistent/$ncname" >/dev/null
    ) &
    nc_pids+=($!)
  done
  # Check the foreground barrier alongside the five individual waiters.
  eval "$(awk '/^  wait_for_gate_files native_builds / {print; getline; print}' "$ROOT/scripts/check-ios-host.sh")"
  for gate in apple-views-built apple-webview-built mac-page-keys-built; do
    [ -f "$SLOT_DIR/$gate.done" ] || { echo "FAIL: barrier missed $gate" >&2; exit 1; }
  done
  for p in "${crit_pids[@]}" "${nc_pids[@]}"; do wait "$p"; done
  # The first 3 lines must all be critical-path trio builds, and all 8 targets must be built.
  first3="$(head -n 3 "$events" | sort | tr '\n' ' ')"
  [ "$first3" = "built:apple_views_test built:apple_webview_test built:mac_page_keys_test " ] \
    || { echo "FAIL: critical trio did not finish compiling before non-critical targets: $(cat "$events")" >&2; exit 1; }
  [ "$(wc -l < "$events" | tr -d ' ')" = "8" ] \
    || { echo "FAIL: expected 8 targets built under BUILD_ONLY=1, got: $(cat "$events")" >&2; exit 1; }

  # Exercise the real PID_APPLE_WEBVIEW_SYMS check block on macOS (nm -gUm is Mach-O specific).
  if [ "$(uname -s)" = "Darwin" ]; then
    syms_sub="$WORK/webview-syms"
    mkdir -p "$syms_sub/out" "$syms_sub/slots"
    syms_block="$syms_sub/check.sh"
    awk '
      /PID_APPLE_WEBVIEW_SYMS/ { next }
      /^    build_one apple_webview[.]o / { flag=1 }
      flag && /\) > "\$TEST_LOG_DIR\/apple-webview-syms.log"/ { flag=0; next }
      flag { print }
    ' "$ROOT/scripts/check-ios-host.sh" > "$syms_block"
    [ -s "$syms_block" ] || { echo "FAIL: could not extract apple_webview_syms block" >&2; exit 1; }
    touch "$syms_sub/slots/apple-views-built.done" "$syms_sub/slots/apple-webview-built.done" "$syms_sub/slots/mac-page-keys-built.done"

    run_syms_case() {
      local wv_src="$1" vw_src="$2"
      printf '%s\n' "$wv_src" > "$syms_sub/wv.c"
      printf '%s\n' "$vw_src" > "$syms_sub/vw.c"
      "$CC" -c "$syms_sub/wv.c" -o "$syms_sub/out/apple_webview.o"
      "$CC" -c "$syms_sub/vw.c" -o "$syms_sub/out/apple_views_mac.o"
      (
        set -euo pipefail
        OUT_DIR="$syms_sub/out"
        SLOT_DIR="$syms_sub/slots"
        build_one() { return 0; }
        source "$syms_block"
      )
    }

    # Clean: _iv_web_create exported, disjoint symbols -> 0
    run_syms_case 'void iv_web_create(void) {}' 'void iv_views_only(void) {}'
    # Collision: both define dup_sym -> non-zero + ERROR message
    coll_out=""
    coll_rc=0
    coll_out="$(run_syms_case 'void iv_web_create(void) {} void dup_sym(void) {}' 'void dup_sym(void) {}' 2>&1)" || coll_rc=$?
    [ "$coll_rc" -ne 0 ] || { echo "FAIL: apple_webview_syms passed despite symbol collision" >&2; exit 1; }
    case "$coll_out" in
      *"ERROR: names in both apple_webview.m and apple_views.m"*"_dup_sym"*) ;;
      *) echo "FAIL: unexpected collision error output: $coll_out" >&2; exit 1 ;;
    esac
    # Missing _iv_web_create -> non-zero
    miss_rc=0
    run_syms_case 'void other_sym(void) {}' 'void iv_views_only(void) {}' >/dev/null 2>&1 || miss_rc=$?
    [ "$miss_rc" -ne 0 ] || { echo "FAIL: apple_webview_syms passed despite missing _iv_web_create" >&2; exit 1; }
  fi

  # Behavioral simulation: the 4 deferred mac_app.m targets wait for apple-webview.done before
  # calling build_one when BUILD_ONLY != 1, and build immediately without waiting when BUILD_ONLY=1.
  python3 - "$ROOT/scripts/check-ios-host.sh" "$WORK/deferred-mac-app" "$BASH" <<'DEF_PY'
import pathlib, subprocess, sys, time

check_sh, work_raw, bash_bin = sys.argv[1:]
lines = pathlib.Path(check_sh).read_text(encoding="utf-8").splitlines()
targets = [
    ("PID_MAC_BEFORE_QUIT", "mac_before_quit_test"),
    ("PID_MAC_LINK_WATCHDOG", "mac_link_watchdog_test"),
    ("PID_MAC_UPDATER", "mac_updater_test"),
    ("PID_MAC_SYNTAX", "mac_syntax"),
]

def extract_subshell(pid_var):
    end = next(i for i, ln in enumerate(lines) if ln.strip() == f"{pid_var}=$!")
    start = max(i for i in range(end) if lines[i].strip() == "(")
    body = lines[start + 1 : end - 1]
    return "\n".join(body)

def run_mode(build_only: int):
    d = pathlib.Path(work_raw) / f"mode-{build_only}"
    slots = d / "slots"
    out = d / "out"
    logs = d / "logs"
    for p in (slots, out, logs):
        p.mkdir(parents=True, exist_ok=True)
    events = d / "events"
    events.write_text("")
    wv_gate = slots / "apple-webview.done"

    procs = []
    for pid_var, label in targets:
        body = extract_subshell(pid_var)
        script = f"""
set -euo pipefail
SLOT_DIR="{slots}"
OUT_DIR="{out}"
TEST_LOG_DIR="{logs}"
BUILD_ONLY="{build_only}"
REUSE_ARCHIVE=0
INVAR_GPU_WAIT_TIMEOUT=15
eval "$(awk '/^wait_for_gate_files\\(\\)/,/^}}/' "{check_sh}")"
build_one() {{
  echo "built:$1" >> "{events}"
  return 0
}}
run_t() {{
  case "${{1##*/}}" in
    mac_before_quit_test) echo "mac_before_quit_test: OK" ;;
    mac_link_watchdog_test) echo "mac_link_watchdog_test: OK" ;;
  esac
  return 0
}}
{body}
"""
        procs.append((pid_var, label, subprocess.Popen([bash_bin, "-c", script], stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)))

    if build_only == 0:
        time.sleep(0.25)
        early = events.read_text().strip()
        assert early == "", f"deferred targets built before apple-webview.done: {early!r}"
        wv_gate.touch()
        for pid_var, label, p in procs:
            so, se = p.communicate(timeout=15)
            assert p.returncode == 0, f"{pid_var} failed (rc={p.returncode}): {so}\n{se}"
    else:
        for pid_var, label, p in procs:
            so, se = p.communicate(timeout=5)
            assert p.returncode == 0, f"{pid_var} BUILD_ONLY=1 failed (rc={p.returncode}): {so}\n{se}"
        assert not wv_gate.exists(), "BUILD_ONLY=1 unexpectedly created apple-webview.done"

    ev_lines = events.read_text().splitlines()
    for pid_var, label in targets:
        if label == "mac_syntax":
            assert any(ln == "built:mac-syntax-mac_app" for ln in ev_lines), f"missing mac-syntax-mac_app in {ev_lines}"
        else:
            assert f"built:{label}" in ev_lines, f"missing {label} in {ev_lines}"

run_mode(0)
run_mode(1)
DEF_PY

  echo "OK: critical-path trio gating, deferred mac_app.m gating, BUILD_ONLY=1 completion, and apple_webview_syms fail-closed check"
)

# Verify kernel-managed Python fcntl.flock slot runner (scripts/native-slot-run.py):
# priority non-overtaking, crit first at the gate, big3-check-or-run barrier & miss file, mixed idle slot,
# SIGTERM/SIGINT/SIGHUP/double-SIGTERM/SIGKILL lock recovery, --on-exit-touch under queued signals
# (including the real PID_SLEEP block), timeout fail-open, and gpu timeout cleanup.
(
  set -euo pipefail
  SLOT_RUN="$ROOT/scripts/native-slot-run.py"
  python3 -m py_compile "$SLOT_RUN"
  sub="$WORK/flock-slot-run"
  mkdir -p "$sub"

  python3 -S - "$SLOT_RUN" "$sub" "$ROOT/scripts/check-ios-host.sh" <<'FLOCK_PY'
import errno, fcntl, os, pathlib, signal, subprocess, sys, time

slot_run, sub_raw, check_sh = sys.argv[1:]
sub = pathlib.Path(sub_raw)
PY = sys.executable

def try_lock(path: pathlib.Path):
    fd = os.open(str(path), os.O_RDWR | os.O_CREAT, 0o644)
    try:
        fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
        return fd
    except OSError as exc:
        os.close(fd)
        if exc.errno in (errno.EAGAIN, errno.EACCES, errno.EWOULDBLOCK):
            return None
        raise

def assert_all_locks_free(slot_dir: pathlib.Path, run_jobs: int, gpu_jobs: int):
    locks = slot_dir / "locks"
    to_check = [locks / f"run.{i}" for i in range(run_jobs)] + [locks / f"gpu.{i}" for i in range(gpu_jobs)]
    to_check.append(locks / "gpu_excl.lock")
    if locks.is_dir():
        to_check.extend(locks.glob("big3.*.wait"))
    for p in to_check:
        if not p.exists():
            continue
        fd = try_lock(p)
        assert fd is not None, f"lock still held: {p}"
        os.close(fd)
    prio = slot_dir / "prio"
    if prio.is_dir():
        left = list(prio.glob("*"))
        assert not left, f"leftover tickets: {left}"

def is_locked(path: pathlib.Path) -> bool:
    if not path.exists():
        return False
    fd = try_lock(path)
    if fd is None:
        return True
    os.close(fd)
    return False

def wait_for(pred, timeout=30.0, msg="timeout"):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        if pred():
            return
        time.sleep(0.02)
    raise AssertionError(msg)

def sr_cmd(slot_dir, mode, run_jobs, gpu_jobs, extra=(), cmd=()):
    c = [PY, slot_run, "--slot-dir", str(slot_dir), "--run-jobs", str(run_jobs), "--gpu-jobs", str(gpu_jobs), "--mode", mode]
    c.extend(extra)
    if cmd:
        c.append("--")
        c.extend(cmd)
    return c

# 1) Burst non-overtaking: 3 held run.* locks + 6 queued short + big3 + gpu arrivals.
d = sub / "burst"
(d / "locks").mkdir(parents=True)
(d / "prio").mkdir()
events = d / "events"
held = [try_lock(d / "locks" / f"run.{i}") for i in range(3)]
assert all(fd is not None for fd in held)
shorts = [
    subprocess.Popen(
        sr_cmd(d, "short", 3, 2, cmd=[PY, "-c",
            "import pathlib, sys; p=pathlib.Path(sys.argv[1]); n=len(list(p.glob('p.*'))); "
            "open(sys.argv[2],'a').write(f'short:{n}\\n')",
            str(d / "prio"), str(events)])
    )
    for _ in range(6)
]
time.sleep(0.08)
p_big3 = subprocess.Popen(sr_cmd(d, "big3", 3, 2, cmd=[PY, "-c", "import sys; open(sys.argv[1],'a').write('big3\\n')", str(events)]))
p_gpu = subprocess.Popen(sr_cmd(d, "gpu", 3, 2, cmd=[PY, "-c", "import sys; open(sys.argv[1],'a').write('gpu\\n')", str(events)]))
wait_for(lambda: len(list((d / "prio").glob("p.*"))) == 2, msg="expected 2 live priority tickets")
for fd in held:
    os.close(fd)
for p in [p_big3, p_gpu, *shorts]:
    assert p.wait(timeout=30) == 0
txt = events.read_text()
overtakes = [ln for ln in txt.splitlines() if ln.startswith("short:") and ln != "short:0"]
assert not overtakes, f"priority overtakes: {txt}"
assert_all_locks_free(d, 3, 2)

# 2) crit bypasses waiting priority tickets.
d = sub / "crit"
(d / "locks").mkdir(parents=True)
(d / "prio").mkdir()
t_fd = os.open(str(d / "prio" / "p.fake.live"), os.O_RDWR | os.O_CREAT, 0o644)
fcntl.flock(t_fd, fcntl.LOCK_EX)
# (One that yields waits INVAR_PRIO_WAIT_TIMEOUT, 60 s, so the limit of 30 s tells, on a busy machine too.)
assert subprocess.run(sr_cmd(d, "crit", 2, 1, cmd=[PY, "-c", "pass"]), timeout=30).returncode == 0
os.close(t_fd)
os.unlink(d / "prio" / "p.fake.live")
assert_all_locks_free(d, 2, 1)

# 3) big3-check-or-run: holds wait lock until gate exists, FRESH locks ticket before releasing wait lock,
#    and missing output releases wait lock and leaves a miss file.
d = sub / "big3-cor"
(d / "locks").mkdir(parents=True)
(d / "prio").mkdir()
gate = d / "built.done"
bin_path = d / "fake_big3"
bin_path.write_text(f"#!{PY}\nimport sys\nopen({str(d / 'ran')!r}, 'a').write('big3\\n')\n")
os.chmod(bin_path, 0o755)
p_b = subprocess.Popen(sr_cmd(d, "big3-check-or-run", 1, 1, extra=[
    "--key", "apple-text", "--name", "apple_text_test", "--out", str(bin_path),
    "--gate-file", str(gate), "--reuse-archive", "--run-bin", str(bin_path),
]))
wait_for(lambda: is_locked(d / "locks" / "big3.apple-text.wait"),
         msg="big3 did not acquire wait lock")
p_s = subprocess.Popen(sr_cmd(d, "short", 1, 1, extra=[], cmd=[PY, "-c",
    "import pathlib, sys; open(sys.argv[1],'a').write('short:' + ('ran' if pathlib.Path(sys.argv[2]).exists() else 'before') + '\\n')",
    str(d / "order"), str(d / "ran")]))
time.sleep(0.15)
assert p_s.poll() is None, "short did not yield while big3 held wait lock"
gate.touch()
assert p_b.wait(timeout=30) == 0
assert p_s.wait(timeout=30) == 0
assert (d / "order").read_text().strip() == "short:ran", f"wrong order: {(d / 'order').read_text()}"
assert_all_locks_free(d, 2, 1)

# Cache miss writes --miss-file, returns 0, and releases wait lock immediately.
miss_file = d / "gpu3d-exec.miss"
miss = subprocess.run(sr_cmd(d, "big3-check-or-run", 2, 1, extra=[
    "--key", "gpu3d-exec", "--name", "gpu3d_exec_test", "--out", str(d / "missing"),
    "--gate-file", str(gate), "--reuse-archive", "--run-bin", str(d / "missing"),
    "--miss-file", str(miss_file),
]), timeout=30)
assert miss.returncode == 0 and miss_file.exists(), f"expected rc=0 + miss_file on rebuild, got rc={miss.returncode}"
miss_file.unlink()
assert_all_locks_free(d, 2, 1)

# Cache hit returning exit code 42 must NOT trigger rebuild (runs once, returns 42, no .miss file).
hit42_bin = d / "fake_big3_42"
hit42_cnt = d / "hit42.count"
hit42_bin.write_text(f"#!{PY}\nimport sys\nopen({str(hit42_cnt)!r}, 'a').write('x')\nsys.exit(42)\n")
os.chmod(hit42_bin, 0o755)
hit42_script = f"""
set -euo pipefail
source "{pathlib.Path(check_sh).parent / 'native-build-one.sh'}"
eval "$(awk '/^wait_for_gate_files\\(\\)/{{x=1}} /^IOS_ARCHIVE_LOG=/{{exit}} x' "{check_sh}")"
build_one() {{ echo "unexpected rebuild" > "{d / 'hit42.rebuilt'}"; exit 99; }}
NATIVE_SLOT_RUN="{slot_run}"
NATIVE_SLOT_RUN_DIR="{d}"
SLOT_DIR="{d}"
STAMP_DIR="{d}"
COMPILER_ID="cc"
BUILD_ONLY=0 REUSE_ARCHIVE=1 INCREMENTAL=0 RUN_JOBS=2 GPU_JOBS=1
run_big3_worker hit42 fake_big3_42 "{hit42_bin}" "{gate}" "{gate}" "{gate}" true
"""
hit42_res = subprocess.run(["/bin/bash", "-c", hit42_script], stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, timeout=30)
assert hit42_res.returncode == 42, f"expected rc=42 from run_big3_worker, got {hit42_res.returncode}: {hit42_res.stderr}"
assert hit42_cnt.read_text() == "x", f"expected single run, got {hit42_cnt.read_text()!r}"
assert not (d / "hit42.rebuilt").exists(), "cache hit returning 42 wrongly triggered rebuild"
assert not (d / "big3-hit42.miss").exists(), "stale .miss file left behind"
assert_all_locks_free(d, 2, 1)

# Signal forwarding in run_big3_worker while blocked on g3 (mac-page-keys-built.done):
# sending SIGTERM/SIGHUP directly to the Bash worker must terminate native-slot-run.py,
# release big3.<key>.wait and all locks/tickets, and prevent running the test after g3 opens.
def list_slot_py_pids(slot_path: pathlib.Path):
    out = subprocess.check_output(["ps", "-eo", "pid=,command="], text=True)
    needle = str(slot_path)
    pids = []
    for ln in out.splitlines():
        parts = ln.strip().split(None, 1)
        if len(parts) == 2 and "native-slot-run.py" in parts[1] and needle in parts[1]:
            pids.append(int(parts[0]))
    return pids

def _restore_sig_dfl():
    # Ensure non-interactive bash can trap TERM/INT/HUP even when the test runner inherits SIG_IGN.
    for s in (signal.SIGTERM, signal.SIGINT, signal.SIGHUP):
        signal.signal(s, signal.SIG_DFL)

for sig_name, sig_num, want_rc in [("TERM", signal.SIGTERM, 143), ("INT", signal.SIGINT, 130), ("HUP", signal.SIGHUP, 129)]:
    sd = sub / f"big3-sig-{sig_name.lower()}"
    (sd / "locks").mkdir(parents=True)
    (sd / "prio").mkdir()
    g1 = sd / "apple-views-built.done"
    g2 = sd / "apple-webview-built.done"
    g3 = sd / "mac-page-keys-built.done"
    g1.touch()
    g2.touch()
    ran_flag = sd / "should-not-run"
    sig_bin = sd / "apple_text_test"
    sig_bin.write_text(f"#!{PY}\nimport pathlib\npathlib.Path({str(ran_flag)!r}).touch()\n")
    os.chmod(sig_bin, 0o755)
    sig_script = f"""
set -euo pipefail
source "{pathlib.Path(check_sh).parent / 'native-build-one.sh'}"
eval "$(awk '/^wait_for_gate_files\\(\\)/{{x=1}} /^IOS_ARCHIVE_LOG=/{{exit}} x' "{check_sh}")"
build_one() {{ echo "unexpected rebuild" > "{sd / 'rebuilt'}"; exit 99; }}
NATIVE_SLOT_RUN="{slot_run}"
NATIVE_SLOT_RUN_DIR="{sd}"
SLOT_DIR="{sd}"
STAMP_DIR="{sd}"
COMPILER_ID="cc"
BUILD_ONLY=0 REUSE_ARCHIVE=1 INCREMENTAL=0 RUN_JOBS=2 GPU_JOBS=1
run_big3_worker apple-text apple_text_test "{sig_bin}" "{g1}" "{g2}" "{g3}" true
"""
    p_w = subprocess.Popen(
        ["/bin/bash", "-c", sig_script],
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
        preexec_fn=_restore_sig_dfl,
    )
    try:
        wait_for(lambda: is_locked(sd / "locks" / "big3.apple-text.wait"),
                 msg=f"big3-sig-{sig_name}: native-slot-run.py did not acquire wait lock")
        live_before = list_slot_py_pids(sd)
        assert live_before, f"big3-sig-{sig_name}: expected live native-slot-run.py process"
        os.kill(p_w.pid, sig_num)
        so, se = p_w.communicate(timeout=15)
        assert p_w.returncode == want_rc, f"big3-sig-{sig_name}: rc={p_w.returncode}, want {want_rc}\n{so}\n{se}"
        wait_for(lambda: not list_slot_py_pids(sd), timeout=5.0,
                 msg=f"big3-sig-{sig_name}: orphaned native-slot-run.py still running: {list_slot_py_pids(sd)}")
        assert_all_locks_free(sd, 2, 1)
        assert not (sd / "big3-apple-text.miss").exists(), f"big3-sig-{sig_name}: stale miss file"
        assert not (sd / "rebuilt").exists(), f"big3-sig-{sig_name}: unexpected rebuild"
        g3.touch()
        time.sleep(0.15)
        assert not ran_flag.exists(), f"big3-sig-{sig_name}: test ran after g3 opened following signal"
    finally:
        for opid in list_slot_py_pids(sd):
            try:
                os.kill(opid, signal.SIGTERM)
            except ProcessLookupError:
                pass
        if p_w.poll() is None:
            try:
                os.kill(p_w.pid, signal.SIGTERM)
            except ProcessLookupError:
                pass
            p_w.wait(timeout=5)

# Cache miss path through real run_big3_worker: writes miss_file, clears it, builds, and runs.
md = sub / "big3-miss-ok"
(md / "locks").mkdir(parents=True)
(md / "prio").mkdir()
mg = md / "built.done"
mg.touch()
miss_out = md / "rebuilt_big3"
miss_ran = md / "miss.ran"
miss_built = md / "miss.built"
miss_script = f"""
set -euo pipefail
source "{pathlib.Path(check_sh).parent / 'native-build-one.sh'}"
eval "$(awk '/^wait_for_gate_files\\(\\)/{{x=1}} /^IOS_ARCHIVE_LOG=/{{exit}} x' "{check_sh}")"
build_one() {{
  touch "{miss_built}"
  cat > "{miss_out}" <<'BIN'
#!{PY}
import pathlib
pathlib.Path({str(miss_ran)!r}).touch()
BIN
  chmod +x "{miss_out}"
}}
NATIVE_SLOT_RUN="{slot_run}"
NATIVE_SLOT_RUN_DIR="{md}"
SLOT_DIR="{md}"
STAMP_DIR="{md}"
COMPILER_ID="cc"
BUILD_ONLY=0 REUSE_ARCHIVE=1 INCREMENTAL=0 RUN_JOBS=2 GPU_JOBS=1
run_big3_worker apple-text apple_text_test "{miss_out}" "{mg}" "{mg}" "{mg}" true
"""
miss_res = subprocess.run(["/bin/bash", "-c", miss_script], stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, timeout=30)
assert miss_res.returncode == 0, f"miss path failed (rc={miss_res.returncode}): {miss_res.stdout}\n{miss_res.stderr}"
assert miss_built.exists() and miss_ran.exists(), "miss path did not build and run target"
assert not (md / "big3-apple-text.miss").exists(), "miss path left stale .miss file"
assert_all_locks_free(md, 2, 1)

# Incremental check hit prints FRESH and runs binary.
fp_stub = d / "fp_stub.py"
fp_stub.write_text("#!/usr/bin/env python3\nimport sys\nsys.exit(0)\n")
inc_res = subprocess.run(sr_cmd(d, "big3-check-or-run", 2, 1, extra=[
    "--key", "mac-tray-panel", "--name", "mac_tray_panel_test", "--out", str(bin_path),
    "--gate-file", str(gate), "--incremental", "--fingerprint-script", str(fp_stub),
    "--stamp", str(d / "stamp"), "--compiler-id", "cc", "--run-bin", str(bin_path),
]), stdout=subprocess.PIPE, text=True, timeout=30)
assert inc_res.returncode == 0 and "FRESH   mac_tray_panel_test" in inc_res.stdout, inc_res.stdout
assert_all_locks_free(d, 2, 1)

# 3b) big3-check-or-run --reserve-slot-gate:
#     - FRESH bypasses reserve-slot-gate and occupies at most max(1, run_jobs - 1) slots so crit keeps 1 slot.
#     - Once reserve-slot-gate appears, the reserved slot opens for the remaining FRESH worker.
#     - MISS still blocks on reserve-slot-gate before writing miss_file and releasing the wait lock.
d = sub / "big3-reserve"
(d / "locks").mkdir(parents=True)
(d / "prio").mkdir()
built = d / "built.done"
built.touch()
reserve_gate = d / "mac-page-keys-built.done"
release_hold = d / "release.hold"
hold_bin = d / "hold_fresh"
hold_bin.write_text(
    f"#!{PY}\nimport pathlib, sys, time\n"
    "tag = sys.argv[1]\n"
    f"pathlib.Path({str(d)!r}, f'started-{{tag}}').touch()\n"
    f"rel = pathlib.Path({str(release_hold)!r})\n"
    "while not rel.exists():\n"
    "    time.sleep(0.02)\n"
)
os.chmod(hold_bin, 0o755)
fresh_procs = []
for idx in range(3):
    wbin = d / f"hold_fresh_{idx}"
    wbin.write_text(f"#!/bin/sh\nexec {PY} {hold_bin} {idx}\n")
    os.chmod(wbin, 0o755)
    p = subprocess.Popen(sr_cmd(d, "big3-check-or-run", 3, 1, extra=[
        "--key", f"k{idx}", "--name", f"fresh_{idx}", "--out", str(wbin),
        "--gate-file", str(built), "--reserve-slot-gate", str(reserve_gate),
        "--reuse-archive", "--run-bin", str(wbin),
    ]))
    fresh_procs.append(p)
wait_for(lambda: len(list(d.glob("started-*"))) == 2,
         msg="expected 2 FRESH workers to bypass reserve-slot-gate and start immediately")
time.sleep(0.15)
assert len(list(d.glob("started-*"))) == 2, f"FRESH workers stole reserved slot: {list(d.glob('started-*'))}"
# crit bypasses prio tickets and takes the reserved 3rd slot immediately.
crit_res = subprocess.run(sr_cmd(d, "crit", 3, 1, cmd=[PY, "-c", "pass"]), timeout=30)
assert crit_res.returncode == 0, f"crit failed to take reserved slot: rc={crit_res.returncode}"
# Once reserve-slot-gate lands, the 3rd FRESH worker expands into the 3rd slot.
reserve_gate.touch()
wait_for(lambda: len(list(d.glob("started-*"))) == 3,
         msg="3rd FRESH worker did not expand into 3rd slot after reserve-slot-gate appeared")
release_hold.touch()
for p in fresh_procs:
    assert p.wait(timeout=30) == 0
assert_all_locks_free(d, 3, 1)

# MISS must still wait for reserve-slot-gate before creating miss_file and releasing big3.<key>.wait.
reserve_gate.unlink()
miss_res_file = d / "miss-reserve.miss"
p_miss = subprocess.Popen(sr_cmd(d, "big3-check-or-run", 3, 1, extra=[
    "--key", "miss-res", "--name", "miss_res_test", "--out", str(d / "no-such-bin"),
    "--gate-file", str(built), "--reserve-slot-gate", str(reserve_gate),
    "--reuse-archive", "--run-bin", str(d / "no-such-bin"),
    "--miss-file", str(miss_res_file),
]))
wait_for(lambda: is_locked(d / "locks" / "big3.miss-res.wait"),
         msg="MISS worker did not acquire wait lock")
time.sleep(0.15)
assert p_miss.poll() is None, "MISS worker exited before reserve-slot-gate existed"
assert not miss_res_file.exists(), "MISS worker wrote miss_file before reserve-slot-gate existed"
reserve_gate.touch()
assert p_miss.wait(timeout=30) == 0
assert miss_res_file.exists(), "MISS worker did not write miss_file after reserve-slot-gate appeared"
assert_all_locks_free(d, 3, 1)

# run_jobs=1 edge case: FRESH still runs (max(1, 0) == 1) without deadlocking.
reserve_gate.unlink()
single_bin = d / "single_fresh"
single_bin.write_text(f"#!{PY}\npass\n")
os.chmod(single_bin, 0o755)
single_res = subprocess.run(sr_cmd(d, "big3-check-or-run", 1, 1, extra=[
    "--key", "single", "--name", "single_fresh", "--out", str(single_bin),
    "--gate-file", str(built), "--reserve-slot-gate", str(reserve_gate),
    "--reuse-archive", "--run-bin", str(single_bin),
]), timeout=30)
assert single_res.returncode == 0, f"run_jobs=1 FRESH deadlocked/failed: rc={single_res.returncode}"
assert_all_locks_free(d, 1, 1)

# 4) Mixed mode: gpu holds gpu.0, gpu_excl queued (no ticket yet), short gets idle run.1 immediately.
d = sub / "mixed"
(d / "locks").mkdir(parents=True)
(d / "prio").mkdir()
g_fd = try_lock(d / "locks" / "gpu.0")
assert g_fd is not None
p_x = subprocess.Popen(sr_cmd(d, "gpu_excl", 2, 2, cmd=[PY, "-c", "pass"]))
time.sleep(0.12)
assert not list((d / "prio").glob("p.*")), "queued gpu_excl created ticket before holding all gpu locks"
assert subprocess.run(sr_cmd(d, "short", 2, 2, cmd=[PY, "-c", "pass"]), timeout=30).returncode == 0
os.close(g_fd)
assert p_x.wait(timeout=30) == 0
assert_all_locks_free(d, 2, 2)

# 4b) --no-run-slot: gpu and gpu_excl hold only GPU_JOBS locks, proceed while all run.* slots are held,
#     and create no priority ticket.
d = sub / "gpu-no-run-slot"
(d / "locks").mkdir(parents=True)
(d / "prio").mkdir()
held_runs = [try_lock(d / "locks" / f"run.{i}") for i in range(2)]
assert all(fd is not None for fd in held_runs)
assert subprocess.run(sr_cmd(d, "gpu", 2, 2, extra=["--no-run-slot"], cmd=[PY, "-c", "pass"]), timeout=30).returncode == 0
assert subprocess.run(sr_cmd(d, "gpu_excl", 2, 2, extra=["--no-run-slot"], cmd=[PY, "-c", "pass"]), timeout=30).returncode == 0
assert not list((d / "prio").glob("p.*")), "--no-run-slot left priority tickets"
for fd in held_runs:
    os.close(fd)
assert_all_locks_free(d, 2, 2)

# 5) Signal resilience: single TERM/INT/HUP, 5x double TERM, and SIGKILL kernel recovery.
for sig_name, sig_num, want_rc in [
    ("TERM", signal.SIGTERM, 143),
    ("INT", signal.SIGINT, 130),
    ("HUP", signal.SIGHUP, 129),
    *[("DOUBLE_TERM", signal.SIGTERM, 143) for _ in range(5)],
]:
    d = sub / f"sig-{sig_name.lower()}-{time.monotonic_ns()}"
    (d / "locks").mkdir(parents=True)
    (d / "prio").mkdir()
    r0 = try_lock(d / "locks" / "run.0")
    r1 = try_lock(d / "locks" / "run.1")
    done = d / "exit.done"
    # Spawn with SIGINT ignored to simulate POSIX background subshell inheritance.
    def _pre():
        signal.signal(signal.SIGINT, signal.SIG_IGN)
        signal.signal(signal.SIGHUP, signal.SIG_IGN)
    p = subprocess.Popen(sr_cmd(d, "gpu_excl", 2, 1, extra=["--on-exit-touch", str(done)], cmd=[PY, "-c", "import sys; sys.exit(99)"]), preexec_fn=_pre)
    wait_for(lambda: len(list((d / "prio").glob("p.*"))) == 1, msg=f"{sig_name}: ticket did not appear")
    os.kill(p.pid, sig_num)
    if sig_name == "DOUBLE_TERM":
        time.sleep(0.01)
        try:
            os.kill(p.pid, signal.SIGTERM)
        except ProcessLookupError:
            pass
    rc = p.wait(timeout=30)
    os.close(r0)
    os.close(r1)
    assert rc == want_rc, f"{sig_name}: rc={rc}, want {want_rc}"
    assert done.exists(), f"{sig_name}: --on-exit-touch missing"
    assert_all_locks_free(d, 2, 1)

# SIGKILL while holding gpu_excl + all gpu.* + run.0 + locked ticket: kernel frees all locks immediately.
d = sub / "sigkill"
(d / "locks").mkdir(parents=True)
(d / "prio").mkdir()
child_pid_file = d / "child.pid"
p_k = subprocess.Popen(sr_cmd(d, "gpu_excl", 2, 2, cmd=[PY, "-c",
    "import os, pathlib, sys, time; pathlib.Path(sys.argv[1]).write_text(str(os.getpid())); time.sleep(30)",
    str(child_pid_file)]))
wait_for(lambda: child_pid_file.exists(), msg="gpu_excl child did not start")
assert is_locked(d / "locks" / "gpu_excl.lock") and is_locked(d / "locks" / "gpu.0") and is_locked(d / "locks" / "gpu.1") and is_locked(d / "locks" / "run.0")
dead_ticket = d / "prio" / "p.dead.orphan"
dead_tfd = os.open(str(dead_ticket), os.O_RDWR | os.O_CREAT, 0o644)
fcntl.flock(dead_tfd, fcntl.LOCK_EX)
os.close(dead_tfd)
os.kill(p_k.pid, signal.SIGKILL)
p_k.wait(timeout=30)
try:
    assert subprocess.run(sr_cmd(d, "short", 2, 2, cmd=[PY, "-c", "pass"]), timeout=30).returncode == 0
    assert subprocess.run(sr_cmd(d, "gpu_excl", 2, 2, cmd=[PY, "-c", "pass"]), timeout=30).returncode == 0
    assert_all_locks_free(d, 2, 2)
finally:
    cpid = int(child_pid_file.read_text().strip())
    if cpid > 1:
        try:
            os.kill(cpid, signal.SIGTERM)
        except ProcessLookupError:
            pass

# 6) Real PID_SLEEP block with exec python3: queued on gpu.0 and run.0, hit with TERM/INT/HUP.
text = pathlib.Path(check_sh).read_text(encoding="utf-8")
lines = text.splitlines()
b = None
sleep_block = None
for i, ln in enumerate(lines):
    if ln == "  (":
        b = i
    if ln.startswith("  PID_SLEEP=$!"):
        sleep_block = "\n".join(lines[b:i + 1])
        break
assert sleep_block, "could not extract PID_SLEEP block"

for stop_at in ("gpu.0",):
    for sig_name, sig_num, want_rc in [("TERM", signal.SIGTERM, 143), ("INT", signal.SIGINT, 130), ("HUP", signal.SIGHUP, 129)]:
        d = sub / f"sleep-{stop_at.replace('.', '')}-{sig_name.lower()}"
        (d / "slots" / "locks").mkdir(parents=True)
        (d / "out").mkdir()
        (d / "logs").mkdir()
        for f in ("apple-views-built", "apple-webview-built", "mac-page-keys-built", "apple-views", "apple-webview", "mac-page-keys", "apple-batch-1"):
            (d / "slots" / f"{f}.done").touch()
        fake = d / "out" / "apple_render_sleep_test"
        fake.write_text("#!/bin/sh\necho unexpected > " + str(d / "ran") + "\n")
        os.chmod(fake, 0o755)
        held = [try_lock(d / "slots" / "locks" / stop_at)]
        ready_check = f'[ -d "{d / "slots" / "prio"}" ]'
        script = f"""
set -euo pipefail
source "{pathlib.Path(check_sh).parent / 'native-build-one.sh'}"
eval "$(awk '/^wait_for_gate_files\\(\\)/{{x=1}} /^IOS_ARCHIVE_LOG=/{{exit}} x' "{check_sh}")"
NATIVE_SLOT_RUN="{slot_run}"
NATIVE_SLOT_RUN_DIR="{d / 'slots'}"
SLOT_DIR="{d / 'slots'}"
OUT_DIR="{d / 'out'}"
TEST_LOG_DIR="{d / 'logs'}"
BUILD_ONLY=0 REUSE_ARCHIVE=1 INCREMENTAL=0 CC_JOBS=1 RUN_JOBS=2 GPU_JOBS=1
export INVAR_GPU_TEST_TIMEOUT=0 INVAR_GPU_WAIT_TIMEOUT=1
{sleep_block}
ready=0
for _i in $(seq 1 400); do
  if {ready_check}; then ready=1; break; fi
  sleep 0.05
done
[ "$ready" -eq 1 ] || {{ echo "SETUP_NOT_READY"; exit 5; }}
sleep 0.05
kill -{sig_name} "$PID_SLEEP"
rc=0
wait "$PID_SLEEP" 2>/dev/null || rc=$?
echo "SLEEP_RC=$rc"
"""
        env = dict(os.environ, LC_ALL="C")
        res = subprocess.run(["/bin/bash", "-c", script], stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, env=env, timeout=60)
        for fd in held:
            os.close(fd)
        assert f"SLEEP_RC={want_rc}" in res.stdout, f"{stop_at}/{sig_name}: {res.stdout} {res.stderr}"
        assert (d / "slots" / "apple-sleep.done").exists(), f"{stop_at}/{sig_name}: missing apple-sleep.done"
        assert not (d / "ran").exists(), f"{stop_at}/{sig_name}: cancelled worker ran"
        assert_all_locks_free(d / "slots", 2, 1)

# Running PID_SLEEP hit with HUP / TERM / double TERM must return 129/143 with zero PermissionError/Traceback.
for sig_name, want_rc, do_double in [("HUP", 129, False), ("TERM", 143, False), ("TERM", 143, True)]:
    tag = "double" if do_double else sig_name.lower()
    d = sub / f"sleep-running-{tag}"
    (d / "slots" / "locks").mkdir(parents=True)
    (d / "out").mkdir()
    (d / "logs").mkdir()
    for f in ("apple-views-built", "apple-webview-built", "mac-page-keys-built", "apple-views", "apple-webview", "mac-page-keys", "apple-batch-1"):
        (d / "slots" / f"{f}.done").touch()
    fake = d / "out" / "apple_render_sleep_test"
    running_mark = d / "running"
    fake.write_text(f"#!{PY}\nimport pathlib, time\npathlib.Path({str(running_mark)!r}).touch()\ntime.sleep(30)\n")
    os.chmod(fake, 0o755)
    send_second = 'sleep 0.01; kill -TERM "$PID_SLEEP" 2>/dev/null || true' if do_double else ":"
    script = f"""
set -euo pipefail
source "{pathlib.Path(check_sh).parent / 'native-build-one.sh'}"
eval "$(awk '/^wait_for_gate_files\\(\\)/{{x=1}} /^IOS_ARCHIVE_LOG=/{{exit}} x' "{check_sh}")"
NATIVE_SLOT_RUN="{slot_run}"
NATIVE_SLOT_RUN_DIR="{d / 'slots'}"
SLOT_DIR="{d / 'slots'}"
OUT_DIR="{d / 'out'}"
TEST_LOG_DIR="{d / 'logs'}"
BUILD_ONLY=0 REUSE_ARCHIVE=1 INCREMENTAL=0 CC_JOBS=1 RUN_JOBS=2 GPU_JOBS=1
export INVAR_GPU_TEST_TIMEOUT=0 INVAR_GPU_WAIT_TIMEOUT=1
{sleep_block}
ready=0
for _i in $(seq 1 400); do
  if [ -e "{running_mark}" ]; then ready=1; break; fi
  sleep 0.05
done
[ "$ready" -eq 1 ] || {{ echo "SETUP_NOT_RUNNING"; exit 5; }}
kill -{sig_name} "$PID_SLEEP"
{send_second}
rc=0
wait "$PID_SLEEP" 2>/dev/null || rc=$?
echo "RUNNING_RC=$rc"
"""
    env = dict(os.environ, LC_ALL="C")
    res = subprocess.run(["/bin/bash", "-c", script], stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, env=env, timeout=60)
    log_txt = (d / "logs" / "apple-render-sleep.log").read_text() if (d / "logs" / "apple-render-sleep.log").exists() else ""
    combined_err = res.stderr + log_txt
    assert f"RUNNING_RC={want_rc}" in res.stdout, f"running/{tag}: {res.stdout} err={combined_err}"
    assert "PermissionError" not in combined_err and "Traceback" not in combined_err, f"running/{tag}: {combined_err}"
    assert (d / "slots" / "apple-sleep.done").exists(), f"running/{tag}: missing apple-sleep.done"
    assert_all_locks_free(d / "slots", 2, 1)

# 7) INVAR_PRIO_WAIT_TIMEOUT fail-open and --gpu-timeout process-group cleanup.
d = sub / "timeout"
(d / "locks").mkdir(parents=True)
(d / "prio").mkdir()
t_fd = os.open(str(d / "prio" / "p.stuck.live"), os.O_RDWR | os.O_CREAT, 0o644)
fcntl.flock(t_fd, fcntl.LOCK_EX)
env = dict(os.environ, INVAR_PRIO_WAIT_TIMEOUT="1")
w_res = subprocess.run(sr_cmd(d, "short", 2, 1, cmd=[PY, "-c", "pass"]), stderr=subprocess.PIPE, text=True, env=env, timeout=30)
os.close(t_fd)
assert w_res.returncode == 0 and "WARN" in w_res.stderr, f"expected fail-open WARN: {w_res.returncode} {w_res.stderr}"
# Next short auto-reaps the now-unlocked stale ticket.
assert subprocess.run(sr_cmd(d, "short", 2, 1, cmd=[PY, "-c", "pass"]), timeout=30).returncode == 0
assert_all_locks_free(d, 2, 1)

env = dict(os.environ, INVAR_GPU_TIMEOUT_SAMPLE="0")
to_res = subprocess.run(sr_cmd(d, "gpu", 2, 1, extra=["--gpu-timeout", "3", "--print-run-timing"], cmd=[PY, "-c", "import time; time.sleep(30)"]),
                        stderr=subprocess.PIPE, text=True, env=env, timeout=30)
assert to_res.returncode == 124 and "TIMEOUT" in to_res.stderr, f"expected gpu timeout 124: {to_res.returncode} {to_res.stderr}"
assert f"  RUN    {os.path.basename(PY)} -c import time" in to_res.stderr, f"timing line without the arguments (--part N): {to_res.stderr}"
assert_all_locks_free(d, 2, 1)

# 8) The real PID_MAC_PAGE_KEYS block with everything built: the critical-path test takes the only run slot before a
#    big3 that waits for mac-page-keys-built.done is let in.
b = next(i for i, ln in enumerate(lines) if ln.startswith("  PID_MAC_PAGE_KEYS=$!"))
keys_block = "\n".join(lines[max(i for i in range(b) if lines[i] == "  ("):b + 1])
d = sub / "crit-first"
for x in ("slots/locks", "slots/prio", "out", "logs"):
    (d / x).mkdir(parents=True)
for name in ("mac_page_keys_test", "apple_text_test"):
    fake = d / "out" / name
    fake.write_text(f"#!/bin/sh\necho {name} >> '{d / 'order'}'\necho 'mac_page_keys_test: OK'\n")
    os.chmod(fake, 0o755)
p_b = subprocess.Popen(sr_cmd(d / "slots", "big3-check-or-run", 1, 1, extra=[
    "--key", "apple-text", "--name", "apple_text_test", "--out", str(d / "out" / "apple_text_test"),
    "--gate-file", str(d / "slots" / "mac-page-keys-built.done"), "--reuse-archive", "--run-bin", str(d / "out" / "apple_text_test"),
]), stdout=subprocess.DEVNULL)
wait_for(lambda: is_locked(d / "slots" / "locks" / "big3.apple-text.wait"), msg="big3 did not wait at the gate")
script = f"""
set -euo pipefail
source "{pathlib.Path(check_sh).parent / 'native-build-one.sh'}"
eval "$(awk '/^wait_for_gate_files\\(\\)/{{x=1}} /^IOS_ARCHIVE_LOG=/{{exit}} x' "{check_sh}")"
NATIVE_SLOT_RUN="{slot_run}"
NATIVE_SLOT_RUN_DIR="{d / 'slots'}"
SLOT_DIR="{d / 'slots'}"
OUT_DIR="{d / 'out'}"
TEST_LOG_DIR="{d / 'logs'}"
BUILD_ONLY=0 REUSE_ARCHIVE=1 INCREMENTAL=0 CC_JOBS=1 RUN_JOBS=1 GPU_JOBS=1
{keys_block}
wait "$PID_MAC_PAGE_KEYS"
"""
res = subprocess.run(["/bin/bash", "-c", script], stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, timeout=30)
assert res.returncode == 0 and p_b.wait(timeout=30) == 0, f"crit-first: {res.stdout} {res.stderr}"
assert (d / "order").read_text().split() == ["mac_page_keys_test", "apple_text_test"], f"critical-path test was overtaken: {(d / 'order').read_text()!r}"
assert_all_locks_free(d / "slots", 1, 1)

# 9) A program that a signal ends: the shell's exit code, and its log says so.
d = sub / "crash"
c_res = subprocess.run(sr_cmd(d, "short", 1, 1, cmd=["/bin/sh", "-c", "kill -KILL $$"]), stderr=subprocess.PIPE, text=True, timeout=30)
assert c_res.returncode == 137 and "CRASH  sh -c kill" in c_res.stderr, f"crash: {c_res.returncode} {c_res.stderr!r}"
assert_all_locks_free(d, 1, 1)

# 10) A ticket is locked before a reader can see it (a reader takes an unlocked one for a dead one and removes it).
import importlib.util
stops = {s: signal.getsignal(s) for s in (signal.SIGTERM, signal.SIGINT, signal.SIGHUP)}
spec = importlib.util.spec_from_file_location("native_slot_run", slot_run)
mod = importlib.util.module_from_spec(spec)
spec.loader.exec_module(mod)
for s, how in stops.items():
    signal.signal(s, how)
d = sub / "ticket"
(d / "locks").mkdir(parents=True)
real_flock = fcntl.flock
def look_first(fd, op):
    if op == fcntl.LOCK_EX:
        mod._has_live_waiter(d / "locks", d / "prio")
    return real_flock(fd, op)
fcntl.flock = look_first
try:
    t_fd, t_path = mod._create_ticket(d / "prio")
finally:
    fcntl.flock = real_flock
assert os.path.exists(t_path) and mod._has_live_waiter(d / "locks", d / "prio"), "a new ticket was taken for a dead one"
mod._remove_ticket(t_fd, t_path)
assert_all_locks_free(d, 1, 1)

# 11) Real check-ios-host.sh call chain for --no-run-slot: with all run.* slots held,
#     run_gpu_t (via PID_SLEEP) and run_gpu_exclusive_t must acquire GPU locks and leave zero priority tickets.
d = sub / "shell-no-run-slot"
for x in ("slots/locks", "slots/prio", "out", "logs"):
    (d / x).mkdir(parents=True)
for f in ("apple-views-built", "apple-webview-built", "mac-page-keys-built", "apple-views", "apple-webview", "mac-page-keys", "apple-batch-1"):
    (d / "slots" / f"{f}.done").touch()
held_runs = [try_lock(d / "slots" / "locks" / f"run.{i}") for i in range(2)]
assert all(fd is not None for fd in held_runs)
gpu_check = d / "out" / "apple_render_sleep_test"
gpu_check.write_text(f"""#!{PY}
import fcntl, os, pathlib, sys
slot_dir = pathlib.Path({str(d / 'slots')!r})
tickets = list((slot_dir / "prio").glob("p.*"))
assert not tickets, f"unexpected priority tickets: {{tickets}}"
locked = []
for name in ("gpu.0", "gpu.1"):
    p = slot_dir / "locks" / name
    if p.exists():
        fd = os.open(str(p), os.O_RDWR)
        try:
            fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
        except BlockingIOError:
            locked.append(name)
        finally:
            os.close(fd)
assert len(locked) == 1, f"expected 1 gpu lock held, got {{locked}}"
pathlib.Path({str(d / 'gpu_ok')!r}).write_text("ok")
""")
os.chmod(gpu_check, 0o755)
excl_check = d / "out" / "fake_gpu_excl"
excl_check.write_text(f"""#!{PY}
import fcntl, os, pathlib
slot_dir = pathlib.Path({str(d / 'slots')!r})
tickets = list((slot_dir / "prio").glob("p.*"))
assert not tickets, f"unexpected priority tickets: {{tickets}}"
for name in ("gpu_excl.lock", "gpu.0", "gpu.1"):
    p = slot_dir / "locks" / name
    fd = os.open(str(p), os.O_RDWR)
    try:
        fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
        raise AssertionError(f"{{name}} was not locked")
    except BlockingIOError:
        pass
    finally:
        os.close(fd)
pathlib.Path({str(d / 'excl_ok')!r}).write_text("ok")
""")
os.chmod(excl_check, 0o755)
script = f"""
set -euo pipefail
source "{pathlib.Path(check_sh).parent / 'native-build-one.sh'}"
eval "$(awk '/^wait_for_gate_files\\(\\)/{{x=1}} /^IOS_ARCHIVE_LOG=/{{exit}} x' "{check_sh}")"
NATIVE_SLOT_RUN="{slot_run}"
NATIVE_SLOT_RUN_DIR="{d / 'slots'}"
SLOT_DIR="{d / 'slots'}"
OUT_DIR="{d / 'out'}"
TEST_LOG_DIR="{d / 'logs'}"
BUILD_ONLY=0 REUSE_ARCHIVE=1 INCREMENTAL=0 CC_JOBS=1 RUN_JOBS=2 GPU_JOBS=2
export INVAR_GPU_TEST_TIMEOUT=5 INVAR_GPU_WAIT_TIMEOUT=1
{sleep_block}
wait "$PID_SLEEP"
run_gpu_exclusive_t "$OUT_DIR/fake_gpu_excl"
"""
res = subprocess.run(["/bin/bash", "-c", script], stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, timeout=15)
for fd in held_runs:
    os.close(fd)
assert res.returncode == 0, f"shell-no-run-slot failed: rc={res.returncode} out={res.stdout} err={res.stderr}"
assert (d / "gpu_ok").exists() and (d / "excl_ok").exists(), f"shell-no-run-slot did not run checks: {res.stdout} {res.stderr}"
assert_all_locks_free(d / "slots", 2, 2)

# 12) Real PID_BATCH_1/2/3 regressions:
#     - Static check: no bash signal-forwarding wrappers left; all 5 gpu_excl tail tests gate on batch 1/2/3.
#     - Running TERM/INT/HUP directly on PID_BATCH_1/2/3 forwards to child, frees GPU locks, writes .done, logs once.
#     - Waiting on missing apple-views.done hit with TERM/INT/HUP exits <1s, writes .done, leaves zero orphans.
#     - Missing apple-batch-built.ok causes PID_BATCH_2/3 to exit 0 cleanly without running.
for forbidden in ("forward_batch_sig", "forward_pk_sig", "flush_pk_log", "mac-page-keys.out"):
    assert forbidden not in text, f"stale wrapper symbol left in check-ios-host.sh: {forbidden}"
assert text.count('"$SLOT_DIR/apple-batch-1.done" "$SLOT_DIR/apple-batch-2.done" "$SLOT_DIR/apple-batch-3.done"') == 5
assert 'wait "$PID_BATCH_1" || AN_FAIL=1' in text
assert 'wait "$PID_BATCH_2" || AN_FAIL=1' in text
assert 'wait "$PID_BATCH_3" || AN_FAIL=1' in text

def extract_block(pid_var):
    idx = next(i for i, ln in enumerate(lines) if ln.startswith(f"  {pid_var}=$!"))
    start = max(i for i in range(idx) if lines[i] == "  (")
    return "\n".join(lines[start:idx + 1])

batch_blocks = {
    1: extract_block("PID_BATCH_1"),
    2: extract_block("PID_BATCH_2"),
    3: extract_block("PID_BATCH_3"),
}

def make_sig_child(path, out_dir, marker, print_line=True, exit_rc=0):
    body = f'print("{marker}", flush=True)\n' if print_line else ""
    path.write_text(f"""#!{PY}
import os, pathlib, signal, sys, time
out = pathlib.Path({str(out_dir)!r})
{body}def _h(s, _f):
    (out / "child.sig").write_text(str(s))
    sys.exit(128 + s)
signal.signal(signal.SIGTERM, _h)
signal.signal(signal.SIGINT, _h)
signal.signal(signal.SIGHUP, _h)
(out / "child.pid").write_text(str(os.getpid()))
(out / "child.running").touch()
time.sleep(30)
sys.exit({exit_rc})
""")
    os.chmod(path, 0o755)

def run_bash_block(script, timeout=15):
    return subprocess.run(
        ["/bin/bash", "-c", script],
        stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, timeout=timeout,
        preexec_fn=lambda: (signal.signal(signal.SIGHUP, signal.SIG_DFL), signal.signal(signal.SIGINT, signal.SIG_DFL)),
    )

# 12a) Running PID_BATCH_1/2/3 with TERM/INT/HUP (also covers PID_BATCH_1 via already-built binary).
for part in (1, 2, 3):
    for sig_name, sig_num, want_rc in [("TERM", signal.SIGTERM, 143), ("INT", signal.SIGINT, 130), ("HUP", signal.SIGHUP, 129)]:
        d = sub / f"batch{part}-run-{sig_name.lower()}"
        for x in ("slots/locks", "slots/prio", "out", "logs"):
            (d / x).mkdir(parents=True)
        for f in ("apple-views", "apple-webview", "mac-page-keys", "apple-batch-built"):
            (d / "slots" / f"{f}.done").touch()
        (d / "slots" / "apple-batch-built.ok").touch()
        if part == 3:
            (d / "slots" / "apple-batch-1.done").touch()
        marker = f"BATCH_SENTINEL_P{part}_{sig_name}"
        make_sig_child(d / "out" / "apple_render_batch_test", d, marker)
        blk = batch_blocks[part]
        if part == 1:
            # Skip clang compile in isolated test; build_one is already covered by incremental tests.
            blk = blk.replace("    build_one apple_render_batch_test", "    true #", 1)
            blk = blk.replace('      cc -Wall -Werror -O0 -fobjc-arc -Ipackages/host/compat -Ipackages/host/native packages/host/tests/apple_render_batch_test.m \\\n      -framework Foundation -framework QuartzCore -framework Metal -framework CoreGraphics -framework ImageIO -lz \\\n      -o "$OUT_DIR/apple_render_batch_test"\n', "", 1)
        script = f"""
set -euo pipefail
source "{pathlib.Path(check_sh).parent / 'native-build-one.sh'}"
eval "$(awk '/^wait_for_gate_files\\(\\)/{{x=1}} /^IOS_ARCHIVE_LOG=/{{exit}} x' "{check_sh}")"
NATIVE_SLOT_RUN="{slot_run}" NATIVE_SLOT_RUN_DIR="{d / 'slots'}"
SLOT_DIR="{d / 'slots'}" OUT_DIR="{d / 'out'}" TEST_LOG_DIR="{d / 'logs'}"
BUILD_ONLY=0 REUSE_ARCHIVE=1 INCREMENTAL=0 CC_JOBS=1 RUN_JOBS=2 GPU_JOBS=2
export INVAR_GPU_TEST_TIMEOUT=0 INVAR_GPU_WAIT_TIMEOUT=1
{blk}
for _i in $(seq 1 400); do [ -e "{d / 'child.running'}" ] && break; sleep 0.02; done
[ -e "{d / 'child.running'}" ] || {{ echo "NOT_RUNNING"; exit 5; }}
kill -{sig_name} "$PID_BATCH_{part}"
rc=0
wait "$PID_BATCH_{part}" 2>/dev/null || rc=$?
echo "BATCH_RC=$rc"
"""
        res = run_bash_block(script)
        log_txt = (d / "logs" / f"apple-render-batch-{part}.log").read_text()
        assert f"BATCH_RC={want_rc}" in res.stdout, f"batch{part}/{sig_name}: {res.stdout} {res.stderr} log={log_txt}"
        assert (d / "child.sig").read_text().strip() == str(int(sig_num)), f"batch{part}/{sig_name}: child did not receive {sig_name}"
        assert log_txt.count(marker) == 1, f"batch{part}/{sig_name}: expected 1 marker, got {log_txt!r}"
        assert (d / "slots" / f"apple-batch-{part}.done").exists()
        assert_all_locks_free(d / "slots", 2, 2)

# 12b) Waiting on missing apple-views.done: TERM/INT/HUP exits <1s, writes .done, child never runs.
import re
for part in (1, 2, 3):
    for sig_name, want_rc in [("TERM", 143), ("INT", 130), ("HUP", 129)]:
        d = sub / f"batch{part}-wait-{sig_name.lower()}"
        for x in ("slots/locks", "slots/prio", "out", "logs"):
            (d / x).mkdir(parents=True)
        (d / "slots" / "apple-batch-built.done").touch()
        (d / "slots" / "apple-batch-built.ok").touch()
        make_sig_child(d / "out" / "apple_render_batch_test", d, "SHOULD_NOT_RUN")
        blk = batch_blocks[part]
        if part == 1:
            blk = blk.replace("    build_one apple_render_batch_test", "    true #", 1)
            blk = blk.replace('      cc -Wall -Werror -O0 -fobjc-arc -Ipackages/host/compat -Ipackages/host/native packages/host/tests/apple_render_batch_test.m \\\n      -framework Foundation -framework QuartzCore -framework Metal -framework CoreGraphics -framework ImageIO -lz \\\n      -o "$OUT_DIR/apple_render_batch_test"\n', "", 1)
        ready_file = d / "slot.ready"
        script = f"""
set -euo pipefail
source "{pathlib.Path(check_sh).parent / 'native-build-one.sh'}"
eval "$(awk '/^wait_for_gate_files\\(\\)/{{x=1}} /^IOS_ARCHIVE_LOG=/{{exit}} x' "{check_sh}")"
NATIVE_SLOT_RUN="{slot_run}" NATIVE_SLOT_RUN_DIR="{d / 'slots'}"
SLOT_DIR="{d / 'slots'}" OUT_DIR="{d / 'out'}" TEST_LOG_DIR="{d / 'logs'}"
BUILD_ONLY=0 REUSE_ARCHIVE=1 INCREMENTAL=0 CC_JOBS=1 RUN_JOBS=2 GPU_JOBS=2
export INVAR_GPU_TEST_TIMEOUT=0 INVAR_GPU_WAIT_TIMEOUT=30 INVAR_SLOT_READY_FILE="{ready_file}"
{blk}
for _i in $(seq 1 400); do [ -e "$INVAR_SLOT_READY_FILE" ] && break; sleep 0.02; done
if [ ! -e "$INVAR_SLOT_READY_FILE" ]; then
  kill -TERM "$PID_BATCH_{part}" 2>/dev/null || true
  wait "$PID_BATCH_{part}" 2>/dev/null || true
  echo "WAIT_NOT_READY"
  exit 5
fi
t0="$("{PY}" -S -c 'import time; print(time.monotonic())')"
kill -{sig_name} "$PID_BATCH_{part}"
rc=0
wait "$PID_BATCH_{part}" 2>/dev/null || rc=$?
t1="$("{PY}" -S -c 'import time; print(time.monotonic())')"
echo "WAIT_RC=$rc"
echo "WAIT_T=$t0 $t1"
"""
        res = run_bash_block(script)
        assert f"WAIT_RC={want_rc}" in res.stdout, f"batch{part}-wait/{sig_name}: {res.stdout} {res.stderr}"
        m_t = re.search(r"WAIT_T=([0-9.]+) ([0-9.]+)", res.stdout)
        assert m_t, f"batch{part}-wait/{sig_name}: missing WAIT_T: {res.stdout} {res.stderr}"
        dt = float(m_t.group(2)) - float(m_t.group(1))
        assert dt < 1.5, f"batch{part}-wait/{sig_name}: too slow ({dt:.3f}s)"
        assert (d / "slots" / f"apple-batch-{part}.done").exists()
        assert not (d / "child.running").exists()
        assert_all_locks_free(d / "slots", 2, 2)

# 12c) Failed batch build (apple-batch-built.done without .ok): PID_BATCH_2/3 exit 0, touch .done, never run.
for part in (2, 3):
    d = sub / f"batch{part}-build-fail"
    for x in ("slots/locks", "slots/prio", "out", "logs"):
        (d / x).mkdir(parents=True)
    for f in ("apple-views", "apple-webview", "mac-page-keys", "apple-batch-built"):
        (d / "slots" / f"{f}.done").touch()
    make_sig_child(d / "out" / "apple_render_batch_test", d, "SHOULD_NOT_RUN")
    script = f"""
set -euo pipefail
source "{pathlib.Path(check_sh).parent / 'native-build-one.sh'}"
eval "$(awk '/^wait_for_gate_files\\(\\)/{{x=1}} /^IOS_ARCHIVE_LOG=/{{exit}} x' "{check_sh}")"
NATIVE_SLOT_RUN="{slot_run}" NATIVE_SLOT_RUN_DIR="{d / 'slots'}"
SLOT_DIR="{d / 'slots'}" OUT_DIR="{d / 'out'}" TEST_LOG_DIR="{d / 'logs'}"
BUILD_ONLY=0 REUSE_ARCHIVE=1 INCREMENTAL=0 CC_JOBS=1 RUN_JOBS=2 GPU_JOBS=2
export INVAR_GPU_TEST_TIMEOUT=0 INVAR_GPU_WAIT_TIMEOUT=5
{batch_blocks[part]}
wait "$PID_BATCH_{part}"
"""
    res = run_bash_block(script)
    assert res.returncode == 0, f"batch{part}-build-fail: {res.stdout} {res.stderr}"
    assert (d / "slots" / f"apple-batch-{part}.done").exists()
    assert not (d / "child.running").exists()

# 12d) Slow build gate timeout (INVAR_GPU_WAIT_TIMEOUT=1, apple-batch-built.done absent):
#      PID_BATCH_2/3 MUST return non-zero with ERROR (never silently return 0 and skip 40/57 checks).
for part in (2, 3):
    d = sub / f"batch{part}-build-timeout"
    for x in ("slots/locks", "slots/prio", "out", "logs"):
        (d / x).mkdir(parents=True)
    make_sig_child(d / "out" / "apple_render_batch_test", d, "SHOULD_NOT_RUN")
    script = f"""
set -euo pipefail
source "{pathlib.Path(check_sh).parent / 'native-build-one.sh'}"
eval "$(awk '/^wait_for_gate_files\\(\\)/{{x=1}} /^IOS_ARCHIVE_LOG=/{{exit}} x' "{check_sh}")"
NATIVE_SLOT_RUN="{slot_run}" NATIVE_SLOT_RUN_DIR="{d / 'slots'}"
SLOT_DIR="{d / 'slots'}" OUT_DIR="{d / 'out'}" TEST_LOG_DIR="{d / 'logs'}"
BUILD_ONLY=0 REUSE_ARCHIVE=1 INCREMENTAL=0 CC_JOBS=1 RUN_JOBS=2 GPU_JOBS=2
export INVAR_GPU_TEST_TIMEOUT=0 INVAR_GPU_WAIT_TIMEOUT=1
{batch_blocks[part]}
rc=0
wait "$PID_BATCH_{part}" 2>/dev/null || rc=$?
echo "BTO_RC=$rc"
"""
    res = run_bash_block(script)
    log_txt = (d / "logs" / f"apple-render-batch-{part}.log").read_text()
    assert "BTO_RC=1" in res.stdout and "ERROR:" in log_txt, f"batch{part}-build-timeout: {res.stdout} {res.stderr} log={log_txt}"
    assert (d / "slots" / f"apple-batch-{part}.done").exists()
    assert not (d / "child.running").exists()

# 13) Real PID_MAC_PAGE_KEYS regressions: TERM/INT/HUP (running + waiting + >256KB exit log),
#     close-stdout-and-keep-running (holds lock & .done until exit + responds to cancel),
#     strict single-CR line matching, and exact-once log.
for sig_name, sig_num, want_rc in [("TERM", signal.SIGTERM, 143), ("INT", signal.SIGINT, 130), ("HUP", signal.SIGHUP, 129)]:
    d = sub / f"pk-sig-{sig_name.lower()}"
    for x in ("slots/locks", "slots/prio", "out", "logs"):
        (d / x).mkdir(parents=True)
    marker = f"PK_MARKER_{sig_name}"
    make_sig_child(d / "out" / "mac_page_keys_test", d, marker)
    script = f"""
set -euo pipefail
source "{pathlib.Path(check_sh).parent / 'native-build-one.sh'}"
eval "$(awk '/^wait_for_gate_files\\(\\)/{{x=1}} /^IOS_ARCHIVE_LOG=/{{exit}} x' "{check_sh}")"
NATIVE_SLOT_RUN="{slot_run}" NATIVE_SLOT_RUN_DIR="{d / 'slots'}"
SLOT_DIR="{d / 'slots'}" OUT_DIR="{d / 'out'}" TEST_LOG_DIR="{d / 'logs'}"
BUILD_ONLY=0 REUSE_ARCHIVE=1 INCREMENTAL=0 CC_JOBS=1 RUN_JOBS=1 GPU_JOBS=1
{keys_block}
for _i in $(seq 1 400); do [ -e "{d / 'child.running'}" ] && break; sleep 0.02; done
[ -e "{d / 'child.running'}" ] || {{ echo "PK_NOT_READY"; exit 5; }}
kill -{sig_name} "$PID_MAC_PAGE_KEYS"
rc=0
wait "$PID_MAC_PAGE_KEYS" 2>/dev/null || rc=$?
echo "PK_RC=$rc"
"""
    res = run_bash_block(script)
    pk_log = (d / "logs" / "mac-page-keys.log").read_text()
    assert f"PK_RC={want_rc}" in res.stdout, f"pk-sig/{sig_name}: {res.stdout} {res.stderr} log={pk_log}"
    assert (d / "child.sig").read_text().strip() == str(int(sig_num)), f"pk-sig/{sig_name}: child did not receive {sig_name}"
    assert pk_log.count(marker) == 1, f"pk-sig/{sig_name}: expected 1 marker, got {pk_log!r}"
    assert (d / "slots" / "mac-page-keys.done").exists() and (d / "slots" / "mac-page-keys-built.done").exists()
    assert_all_locks_free(d / "slots", 1, 1)

# 13b) Waiting for run.0 when signaled with TERM/INT/HUP must touch both .done files promptly.
for sig_name, want_rc in [("TERM", 143), ("INT", 130), ("HUP", 129)]:
    d = sub / f"pk-wait-{sig_name.lower()}"
    for x in ("slots/locks", "slots/prio", "out", "logs"):
        (d / x).mkdir(parents=True)
    held_r0 = try_lock(d / "slots" / "locks" / "run.0")
    assert held_r0 is not None
    make_sig_child(d / "out" / "mac_page_keys_test", d, "SHOULD_NOT_RUN")
    ready_file = d / "slot.ready"
    script = f"""
set -euo pipefail
source "{pathlib.Path(check_sh).parent / 'native-build-one.sh'}"
eval "$(awk '/^wait_for_gate_files\\(\\)/{{x=1}} /^IOS_ARCHIVE_LOG=/{{exit}} x' "{check_sh}")"
NATIVE_SLOT_RUN="{slot_run}" NATIVE_SLOT_RUN_DIR="{d / 'slots'}"
SLOT_DIR="{d / 'slots'}" OUT_DIR="{d / 'out'}" TEST_LOG_DIR="{d / 'logs'}"
BUILD_ONLY=0 REUSE_ARCHIVE=1 INCREMENTAL=0 CC_JOBS=1 RUN_JOBS=1 GPU_JOBS=1
export INVAR_SLOT_READY_FILE="{ready_file}"
{keys_block}
for _i in $(seq 1 400); do [ -e "$INVAR_SLOT_READY_FILE" ] && break; sleep 0.02; done
if [ ! -e "$INVAR_SLOT_READY_FILE" ]; then
  kill -TERM "$PID_MAC_PAGE_KEYS" 2>/dev/null || true
  wait "$PID_MAC_PAGE_KEYS" 2>/dev/null || true
  echo "PK_WAIT_NOT_READY"
  exit 5
fi
t0="$("{PY}" -S -c 'import time; print(time.monotonic())')"
kill -{sig_name} "$PID_MAC_PAGE_KEYS"
rc=0
wait "$PID_MAC_PAGE_KEYS" 2>/dev/null || rc=$?
t1="$("{PY}" -S -c 'import time; print(time.monotonic())')"
echo "PK_WAIT_RC=$rc"
echo "PK_WAIT_T=$t0 $t1"
"""
    res = run_bash_block(script)
    os.close(held_r0)
    assert f"PK_WAIT_RC={want_rc}" in res.stdout, f"pk-wait/{sig_name}: {res.stdout} {res.stderr}"
    m_t = re.search(r"PK_WAIT_T=([0-9.]+) ([0-9.]+)", res.stdout)
    assert m_t, f"pk-wait/{sig_name}: missing PK_WAIT_T: {res.stdout} {res.stderr}"
    dt = float(m_t.group(2)) - float(m_t.group(1))
    assert dt < 1.5, f"pk-wait/{sig_name}: too slow ({dt:.3f}s)"
    assert (d / "slots" / "mac-page-keys.done").exists() and (d / "slots" / "mac-page-keys-built.done").exists()
    assert not (d / "child.running").exists()
    assert_all_locks_free(d / "slots", 1, 1)

# 13c) Single-forward signal check on TERM/INT/HUP with >256 KB exit log:
#      child must receive the signal EXACTLY ONCE, lock must be held while running
#      (strict BlockingIOError probe), full log drained without truncation, and locks freed.
big_bytes = 270 * 1024
for sig_name, sig_num, want_rc in [("TERM", signal.SIGTERM, 143), ("INT", signal.SIGINT, 130), ("HUP", signal.SIGHUP, 129)]:
    d = sub / f"pk-once-{sig_name.lower()}"
    for x in ("slots/locks", "slots/prio", "out", "logs"):
        (d / x).mkdir(parents=True)
    fake = d / "out" / "mac_page_keys_test"
    fake.write_text(f"""#!{PY}
import os, pathlib, signal, sys, time
out = pathlib.Path({str(d)!r})
sigs = []
def _h(s, _f):
    sigs.append(str(int(s)))
    (out / "child.sigs").write_text("\\n".join(sigs))
    if len(sigs) == 1:
        sys.stdout.write("X" * {big_bytes} + "\\nEND_OF_BIG_LOG_{sig_name}\\n")
        sys.stdout.flush()
        time.sleep(0.15)
        sys.exit(128 + s)
signal.signal(signal.SIGTERM, _h)
signal.signal(signal.SIGINT, _h)
signal.signal(signal.SIGHUP, _h)
(out / "child.running").touch()
time.sleep(30)
""")
    os.chmod(fake, 0o755)
    script = f"""
set -euo pipefail
source "{pathlib.Path(check_sh).parent / 'native-build-one.sh'}"
eval "$(awk '/^wait_for_gate_files\\(\\)/{{x=1}} /^IOS_ARCHIVE_LOG=/{{exit}} x' "{check_sh}")"
NATIVE_SLOT_RUN="{slot_run}" NATIVE_SLOT_RUN_DIR="{d / 'slots'}"
SLOT_DIR="{d / 'slots'}" OUT_DIR="{d / 'out'}" TEST_LOG_DIR="{d / 'logs'}"
BUILD_ONLY=0 REUSE_ARCHIVE=1 INCREMENTAL=0 CC_JOBS=1 RUN_JOBS=1 GPU_JOBS=1
{keys_block}
for _i in $(seq 1 400); do [ -e "{d / 'child.running'}" ] && break; sleep 0.02; done
[ -e "{d / 'child.running'}" ] || {{ echo "PK_ONCE_NOT_READY"; exit 5; }}
{PY} -c 'import errno, fcntl, os, sys
p = sys.argv[1]
fd = os.open(p, os.O_RDWR)
try:
    try:
        fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
    except BlockingIOError:
        sys.exit(0)
    except OSError as exc:
        if exc.errno in (errno.EAGAIN, errno.EACCES, errno.EWOULDBLOCK):
            sys.exit(0)
        raise
    raise SystemExit("lock was NOT held")
finally:
    os.close(fd)
' "{d / 'slots' / 'locks' / 'run.0'}"
kill -{sig_name} "$PID_MAC_PAGE_KEYS"
rc=0
wait "$PID_MAC_PAGE_KEYS" 2>/dev/null || rc=$?
echo "ONCE_RC=$rc"
"""
    res = run_bash_block(script)
    pk_log = (d / "logs" / "mac-page-keys.log").read_text()
    assert f"ONCE_RC={want_rc}" in res.stdout, f"pk-once/{sig_name}: {res.stdout} {res.stderr}"
    got_sigs = (d / "child.sigs").read_text().splitlines()
    assert got_sigs == [str(int(sig_num))], f"pk-once/{sig_name}: expected single signal {int(sig_num)}, got {got_sigs}"
    assert pk_log.count("X") == big_bytes, f"pk-once/{sig_name}: truncated X count {pk_log.count('X')} != {big_bytes}"
    assert f"END_OF_BIG_LOG_{sig_name}" in pk_log, f"pk-once/{sig_name}: missing final sentinel"
    assert (d / "slots" / "mac-page-keys.done").exists() and (d / "slots" / "mac-page-keys-built.done").exists()
    assert_all_locks_free(d / "slots", 1, 1)

# 13d) Parent wait + grep -Fxq "mac_page_keys_test: OK" gate from check-ios-host.sh.
pk_wait_start = next(i for i, ln in enumerate(lines) if ln == '  if ! wait "$PID_MAC_PAGE_KEYS"; then')
pk_wait_end = next(i for i in range(pk_wait_start, len(lines)) if lines[i] == "  fi")
pk_wait_block = "\n".join(lines[pk_wait_start:pk_wait_end + 1])
for label, build_only, out_line, child_rc, want_fail, want_err in [
    ("missing-ok", "0", "mac_page_keys_test: OK extra", 0, 1, True),
    ("exact-ok", "0", "mac_page_keys_test: OK", 0, 0, False),
    ("nonzero-rc", "0", "mac_page_keys_test: OK", 3, 1, False),
    ("build-only", "1", "built only", 0, 0, False),
]:
    d = sub / f"pk-parent-{label}"
    (d / "logs").mkdir(parents=True)
    script = f"""
set -euo pipefail
TEST_LOG_DIR="{d / 'logs'}"
BUILD_ONLY="{build_only}"
AN_FAIL=0
( printf '%s\\n' '{out_line}'; exit {child_rc} ) > "$TEST_LOG_DIR/mac-page-keys.log" 2>&1 &
PID_MAC_PAGE_KEYS=$!
{pk_wait_block}
echo "AN_FAIL=$AN_FAIL"
"""
    res = run_bash_block(script)
    pk_log = (d / "logs" / "mac-page-keys.log").read_text()
    assert f"AN_FAIL={want_fail}" in res.stdout, f"pk-parent/{label}: {res.stdout} {res.stderr} log={pk_log}"
    assert ("ERROR:" in pk_log) == want_err, f"pk-parent/{label}: unexpected ERROR state in {pk_log!r}"

print("OK: flock slot runner (priority, crit first, big3-check-or-run, mixed, signals, double-TERM, SIGKILL, PID_SLEEP, shell-no-run-slot, PID_BATCH_1/2/3, PID_MAC_PAGE_KEYS, timeouts, crash, ticket)")
FLOCK_PY
)

# Syntax check all scripts/*.sh under the active bash.
for script in "$ROOT"/scripts/*.sh; do
  "$BASH" -n "$script"
done
echo "OK: bash -n scripts/*.sh"

w() { mkdir -p "$(dirname "$1")"; printf '%b' "$2" > "$1"; }

# expect <REBUILD|FRESH> <case>: builds the target once and checks what build_one said.
expect() {
  local want="$1" what="$2" got
  if [ "$TARGET" = own ]; then
    got="$(build_one own out/own.o "$COMPILER" -c -o out/own.o src/own.c -Inewdir -Iinc -Ihdr "$OUTSIDE/obj.o" 2>/dev/null \
      | awk '{print $1}' || true)"
  elif [ "$TARGET" = macroq ]; then
    got="$(build_one macroq out/macroq.o "$COMPILER" -c -o out/macroq.o mq/macroq.c 2>/dev/null | awk '{print $1}' || true)"
  elif [ "$TARGET" = link ]; then
    got="$(build_one link out/linkapp "$COMPILER" -Werror -Iinc linkapp.c -lm -o out/linkapp 2>/dev/null \
      | awk '{print $1}' || true)"
  elif [ "$TARGET" = two ]; then
    got="$(build_one two out/two "$COMPILER" -Iinc two_a.c two_b.c -o out/two 2>/dev/null | awk '{print $1}' || true)"
  elif [ "$TARGET" = asm ]; then
    got="$(build_one asm out/asm "$COMPILER" -Iinc asm_c.c asm_s.S -o out/asm 2>/dev/null | awk '{print $1}' || true)"
  elif [ "$TARGET" = main ]; then
    got="$(build_one main out/main.o "$COMPILER" -c -o out/main.o main.c "${FLAGS[@]}" -include inc/pre.h -Iinc -Ia -Ib \
      -iquote q -isystem sys 2>/dev/null | awk '{print $1}' || true)"
  else
    got="$(build_one embed out/embed.o "$COMPILER" -std=c23 -c -o out/embed.o embed.c 2>/dev/null | awk '{print $1}' || true)"
  fi
  if [ "$got" = "$want" ]; then
    echo "OK: $what -> $got"
  else
    echo "FAIL: $what -> ${got:-nothing} (want $want)" >&2
    FAILS=$((FAILS + 1))
  fi
}
# touch_and_expect <file> <case>: a changed input must rebuild once, then be fresh.
change() {
  printf '/* changed */\n' >> "$1"
  expect REBUILD "$2"
  expect FRESH "  then unchanged"
}

# Run the four independent test groups in parallel, each in its own isolated working directory.
(
  set -euo pipefail
  G="$WORK/g1"
  STAMP_DIR="$G/stamps"
  mkdir -p "$STAMP_DIR" "$G/inc" "$G/q" "$G/sys" "$G/a" "$G/b" "$G/out"
  cd "$G"

  w inc/pre.h '#define PRE 1\n'
  w inc/angle.h '#define ANGLE 1\n'
  w inc/macro.h '#define MACRO 1\n'
  w inc/comment.h '#define COMMENT 1\n'
  w inc/cont.h '#define CONT 1\n'
  w a/nx.h '#include_next "nx.h"\n'
  w b/nx.h '#define NEXT 1\n'
  w b/shadow.h '#define SHADOW 1\n'
  w q/quoted.h '#define QUOTED 1\n'
  w sys/sysh.h '#define SYSH 1\n'
  w inc/tbl.inc '#include "deep.h"\n'
  w inc/deep.h '#define DEEP 1\n'
  w inc/unused.h '#define UNUSED 1\n'
  w main.c '#include <angle.h>\n#define HDR "macro.h"\n#include HDR\n/* c */ #include "comment.h"\n#include \\\n  "cont.h"\n#include "nx.h"\n#include "shadow.h"\n#include "quoted.h"\n#include <sysh.h>\n#include "tbl.inc"\nint main(void) { return PRE + ANGLE + MACRO + COMMENT + CONT + NEXT + SHADOW + QUOTED + SYSH + DEEP; }\n'

  FLAGS=(-O0)
  COMPILER="$CC"
  FAILS=0
  TARGET=main

  expect REBUILD "first build"
  expect FRESH "nothing changed"
  printf '#define UNUSED 2\n' > inc/unused.h
  expect FRESH "a header it does not include changed"
  change inc/angle.h "an angle include found through -I"
  change inc/macro.h "a macro include"
  change inc/comment.h "an include after a block comment"
  change inc/cont.h "an include continued on the next line"
  change b/nx.h "the header #include_next reaches"
  change inc/pre.h "the file -include names"
  change q/quoted.h "a header found through -iquote"
  change sys/sysh.h "a header found through -isystem"
  change inc/deep.h "a header included by a .inc file"
  w a/shadow.h '#define SHADOW 2\n'
  expect REBUILD "a new header shadows the one found later on the path"
  expect FRESH "  then unchanged"
  FLAGS=(-O0 -DNEW_FLAG)
  expect REBUILD "its command line changed"
  expect FRESH "  then unchanged"
  COMPILER_ID="cc 1|sdk 2"
  expect REBUILD "the SDK identity changed"
  COMPILER_ID="cc 2|sdk 2"
  expect REBUILD "the compiler identity changed"
  expect FRESH "  then unchanged"
  # (values the compiler still works with: an empty include directory, the same SDK path spelled with a trailing /,
  # another deployment target)
  SDK_NOW="${SDKROOT:-$(xcrun --show-sdk-path 2>/dev/null || echo /usr)}"
  for var in CPATH SDKROOT MACOSX_DEPLOYMENT_TARGET; do
    old="${!var-}"
    case "$var" in
      CPATH) new="$G/empty-include-dir" ;;
      SDKROOT) new="$SDK_NOW/" ;;
      MACOSX_DEPLOYMENT_TARGET) new="13.0"; [ "$old" != 13.0 ] || new=14.0 ;;
    esac
    mkdir -p "$G/empty-include-dir"
    export "$var=$new"
    expect REBUILD "\$$var changed"
    if [ -n "$old" ]; then export "$var=$old"; else unset "$var"; fi
    expect REBUILD "  and back"
  done
  rm out/main.o
  expect REBUILD "its output is gone"
  : > out/main.o
  expect REBUILD "its output is empty"
  rm -f "$STAMP_DIR/main"
  expect REBUILD "its stamp is gone"
  printf 'not json' > "$STAMP_DIR/main"
  expect REBUILD "its stamp cannot be read"
  expect FRESH "  then unchanged"
  # a compiler that lists nothing as it compiles (-MD left out) and whose dependency pass (-M) fails: never stamped fresh
  cat > failm <<EOF
#!/bin/sh
n=\$#
while [ "\$n" -gt 0 ]; do
  a="\$1"; shift; n=\$((n - 1))
  case "\$a" in
    -M) exit 1 ;;
    -MD) ;;
    -MF) shift; n=\$((n - 1)) ;;
    *) set -- "\$@" "\$a" ;;
  esac
done
exec "$CC" "\$@"
EOF
  chmod +x failm
  COMPILER="$G/failm"
  expect REBUILD "the dependency pass fails"
  expect REBUILD "  and still fails (never fresh)"
  COMPILER="$CC"
  expect REBUILD "back to a working compiler"
  expect FRESH "  then unchanged"

  echo "$FAILS" > "$WORK/g1.fails"
  [ "$FAILS" -eq 0 ]
) > "$WORK/g1.log" 2>&1 &
PID_G1=$!

(
  set -euo pipefail
  G="$WORK/g2"
  STAMP_DIR="$G/stamps"
  mkdir -p "$STAMP_DIR" "$G/inc" "$G/out" "$G/src" "$G/hdr"
  cd "$G"

  COMPILER="$CC"
  FAILS=0
  # A source in a directory of its own, built without -I for it (as the test programs are): a quoted include and
  # __has_include look in the including file's own directory first, so a header new there under a name it looks up
  # must rebuild, and so must one new next to an included header under such a name; and an object given on the
  # command line from outside the repository is an input too.
  w hdr/inner.h '#include "leaf.h"\n'
  w hdr/leaf.h '#define LEAF 1\n'
  w inc/Table.dat '0\n'
  w src/own.c '#include "foo.h"\n#include "inner.h"\n#if __has_include("opt.h")\n#define OPT 1\n#else\n#define OPT 0\n#endif\n#if __has_include("config") || __has_include("extra.c") || __has_include("Bar.H") || __has_include(<sub/angled.h>)\n#define ASKED 1\n#else\n#define ASKED 0\n#endif\n/* __has_include(MACRO_IN_A_COMMENT) */\nint own(void) { return VAL + LEAF + OPT + ASKED +\n#include "Table.dat"\n; }\n'
  w inc/foo.h '#define VAL 0\n'
  OUTSIDE="$(mktemp -d "${TMPDIR:-/tmp}/native-incr-out.XXXXXX")"
  trap 'rm -rf "$OUTSIDE"' EXIT
  printf 'int outside_v = 1;\n' > "$OUTSIDE/obj.c"
  "$CC" -c -o "$OUTSIDE/obj.o" "$OUTSIDE/obj.c"
  TARGET=own
  expect REBUILD "first build of a source in its own directory, with an object from outside the repository"
  expect FRESH "  then unchanged"
  w src/foo.h '#define VAL 1\n'
  expect REBUILD "a new header beside the source shadows the -I one"
  expect FRESH "  then unchanged"
  w src/opt.h '#define OPTV 1\n'
  expect REBUILD "a new header __has_include looks for appears beside the source"
  expect FRESH "  then unchanged"
  w src/LEAF.H '#define LEAF 1\n'
  expect REBUILD "a new file named as an included header but for case"
  expect FRESH "  then unchanged"
  w hdr/leaf2.h '\n'
  expect FRESH "a new header beside an included one, under a name nothing looks up"
  # Names __has_include asks about, whatever their suffix or case (the review's counterexamples), a case-insensitive
  # shadow of a file read, a search directory that did not exist yet, a new directory holding a header looked up,
  # and a symbolic link. (Contents that still compile where they are found: a case-insensitive file system finds them.)
  for f in src/config src/extra.c src/Bar.H src/bar.h hdr/sub/angled.h src/table.dat; do
    mkdir -p "$(dirname "$f")"
    printf '0\n' > "$f"
    expect REBUILD "a new file $f, a name it looks up"
    rm -f "$f"
    expect REBUILD "  and its removal"
  done
  w src/Table.dat '1\n'
  expect REBUILD "a new src/Table.dat shadows inc/Table.dat"
  rm -f src/Table.dat
  expect REBUILD "  and its removal"
  w newdir/foo.h '#define VAL 2\n'
  expect REBUILD "a search directory that did not exist appears, with a shadowing header"
  expect FRESH "  then unchanged"
  mkdir -p inc/xpc && w inc/xpc/inner.h '\n'
  expect REBUILD "a new directory holding a header of a name it reads"
  expect FRESH "  then unchanged"
  mkdir -p hdr/other && w hdr/other/unrelated.h '\n'
  expect FRESH "a new directory holding only a header of a name nothing looks up"
  ln -s ../inc src/linked
  expect REBUILD "a new symbolic link in a searched directory"
  expect FRESH "  then unchanged"
  # Not an enumeration: in a random directory the stamp covers, a file with a random name nothing looks up leaves it
  # fresh, and one named as a random name it looks up (in random case) rebuilds, and so does its removal.
  DIRS=()
  while IFS= read -r line; do
    [ -n "$line" ] && DIRS+=("$line")
  done < <(python3 -c 'import json,sys; print("\n".join(json.load(open(sys.argv[1]))["dirs"]))' "$STAMP_DIR/own")
  NAMES=()
  while IFS= read -r line; do
    [ -n "$line" ] && NAMES+=("$line")
  done < <(python3 -c 'import json,sys; print("\n".join(json.load(open(sys.argv[1]))["names"]))' \
    "$STAMP_DIR/own")
  SUFFIXES=("" ".h" ".c" ".H" ".inc" ".bin" ".dat")
  for i in $(seq 1 12); do
    d="${DIRS[$((RANDOM % ${#DIRS[@]}))]}"
    mkdir -p "$d"
    n="$d/r${RANDOM}_$i${SUFFIXES[$((RANDOM % ${#SUFFIXES[@]}))]}"
    printf 'x\n' > "$n"
    expect FRESH "random unasked name $n"
    rm -f "$n"
    nm="${NAMES[$((RANDOM % ${#NAMES[@]}))]}"
    [ $((RANDOM % 2)) -eq 0 ] && nm="$(printf '%s' "$nm" | tr '[:lower:]' '[:upper:]')"
    n="$d/rnd$i/$nm"
    mkdir -p "$d/rnd$i"
    if [ ! -e "$n" ]; then
      printf 'x\n' > "$n"
      expect REBUILD "random asked name $n"
      rm -f "$n"
      expect REBUILD "  and its removal"
    fi
    rmdir "$d/rnd$i" 2>/dev/null || true
  done
  expect FRESH "  then unchanged"
  printf 'int outside_v = 2;\n' > "$OUTSIDE/obj.c"
  "$CC" -c -o "$OUTSIDE/obj.o" "$OUTSIDE/obj.c"
  expect REBUILD "the object from outside the repository was rebuilt"
  expect FRESH "  then unchanged"

  echo "$FAILS" > "$WORK/g2.fails"
  [ "$FAILS" -eq 0 ]
) > "$WORK/g2.log" 2>&1 &
PID_G2=$!

(
  set -euo pipefail
  G="$WORK/g3"
  STAMP_DIR="$G/stamps"
  mkdir -p "$STAMP_DIR" "$G/inc" "$G/out"
  cd "$G"

  COMPILER="$CC"
  FAILS=0
  w inc/deep.h '#define DEEP 1\n'

  # A __has_include whose argument is a macro cannot be named: that target keeps whole directory listings, so any new
  # file under a directory it searches rebuilds it.
  w mq/macroq.c '#define WANT "maybe.h"\n#if __has_include(WANT)\n#define M 1\n#else\n#define M 0\n#endif\nint macroq(void) { return M; }\n'
  TARGET=macroq
  expect REBUILD "first build of a source with __has_include(MACRO)"
  expect FRESH "  then unchanged"
  w mq/anything.txt 'x\n'
  expect REBUILD "  any new file beside it (whole listing)"
  expect FRESH "  then unchanged"
  w mq/maybe.h '#define MAYBE 1\n'
  expect REBUILD "  the header the macro names appears"

  # A test program built in one call (compile and link) with -Werror and a link-only flag (-lm): the dependency pass
  # drops what only the link uses, so the program is stamped like any other target.
  w linkapp.c '#include "deep.h"\nint main(void) { return DEEP - 1; }\n'
  TARGET=link
  expect REBUILD "first build of a compile-and-link program with -Werror -lm"
  expect FRESH "  then unchanged"
  printf '/* changed */\n' >> inc/deep.h
  expect REBUILD "  a header it includes changed"

  # Two sources in one call: a list from the compile would name the last one's headers only, so -M is asked.
  w two_a.c '#include "deep.h"\nint two(void);\nint main(void) { return DEEP - two(); }\n'
  w inc/deep2.h '#define DEEP2 1\n'
  w two_b.c '#include "deep2.h"\nint two(void) { return DEEP2; }\n'
  TARGET=two
  expect REBUILD "first build of a program of two sources"
  expect FRESH "  then unchanged"
  change inc/deep.h "  a header of its first source changed"
  change inc/deep2.h "  a header of its second source changed"
  w asm_c.c '#include "deep.h"\nint main(void) { return DEEP - 1; }\n'
  w asm_s.S '#include "deep2.h"\n'
  TARGET=asm
  expect REBUILD "first build of a program of a C and an assembly source"
  expect FRESH "  then unchanged"
  change inc/deep.h "  a header of its C source changed"
  change inc/deep2.h "  a header of its assembly source changed"
  # The compile's own list is taken only where it is known to be whole.
  for args in "a.c" "-c -o a.o a.c" "-o a a.m b.o lib.a -framework Cocoa" "-arch arm64 a.mm"; do
    # shellcheck disable=SC2086 # (words)
    if native_lists_itself cc $args; then echo "OK: cc $args lists itself"; else
      echo "FAIL: cc $args is asked with -M" >&2; FAILS=$((FAILS + 1)); fi
  done
  for args in "a.c b.c" "a.c asm_s.S" "a.c @args" "-x c a.c" "-xc a.c" "-arch arm64 -arch x86_64 a.c" "-fsyntax-only a.c" "b.o"; do
    # shellcheck disable=SC2086
    if native_lists_itself cc $args; then echo "FAIL: cc $args is taken to list itself" >&2; FAILS=$((FAILS + 1)); else
      echo "OK: cc $args is asked with -M"; fi
  done

  # #embed (C23): only where the compiler has it
  printf 'abc' > blob.bin
  w embed.c 'static const unsigned char d[] = {\n#embed "blob.bin"\n};\nint embed_size(void) { return (int)sizeof d; }\n'
  if "$CC" -std=c23 -c -o out/probe.o embed.c 2>/dev/null; then
    TARGET=embed
    expect REBUILD "first #embed build"
    expect FRESH "  then unchanged"
    printf 'abcd' > blob.bin
    expect REBUILD "the file #embed reads changed"
    expect FRESH "  then unchanged"
    printf 'x' > other.bin
    expect REBUILD "  any new file beside it (#embed: whole listing)"
  else
    echo "SKIP: $CC has no #embed"
  fi

  # The scan cache (system headers' __has_include names, by path, size and time) is taken only from this fingerprint
  # version: an entry another version wrote, or one in the unversioned layout, is scanned again.
  SCAN_OUT="$(mktemp -d "${TMPDIR:-/tmp}/native-scan.XXXXXX")"
  trap 'rm -rf "$SCAN_OUT"' EXIT
  printf '#define OUTER 1\n' > "$SCAN_OUT/outer.h"
  if python3 - "$NATIVE_FINGERPRINT" "$SCAN_OUT" <<'PY'
import importlib.util, json, os, sys
spec = importlib.util.spec_from_file_location("nf", sys.argv[1])
nf = importlib.util.module_from_spec(spec)
spec.loader.exec_module(nf)
out = sys.argv[2]
hdr = os.path.join(out, "outer.h")
st = os.stat(hdr)
entry = {nf.real_path(hdr): [[st.st_size, st.st_mtime_ns], ["planted.h"], False]}
cache = os.path.join(out, "scan-cache.json")
def names_with(data):
    with open(cache, "w") as f:
        json.dump(data, f)
    return nf.scan_files([hdr], os.getcwd(), cache)[0]
bad = []
if "planted.h" in names_with({"version": "native-fp-old", "entries": entry}):
    bad.append("an entry of another version was used")
with open(cache) as f:
    if json.load(f).get("version") != nf.VERSION:
        bad.append("the cache was not rewritten under this version")
if "planted.h" in names_with(entry):
    bad.append("an entry in the unversioned layout was used")
if "planted.h" not in names_with({"version": nf.VERSION, "entries": entry}):
    bad.append("an entry of this version was not used")
print("\n".join(bad))
sys.exit(1 if bad else 0)
PY
  then
    echo "OK: the scan cache is taken only from this fingerprint version"
  else
    echo "FAIL: the scan cache's version" >&2
    FAILS=$((FAILS + 1))
  fi

  # The compiler identity check-ios-host.sh hands the fingerprint must name both clangs and both SDK versions.
  ID_LINE="$(grep -E '^ *COMPILER_ID="\$\(' "$ROOT/scripts/check-ios-host.sh" || true)"
  for part in '"$IOS_CLANG" --version' 'cc --version' 'IOS_SDK_VER' 'xcrun --sdk macosx --show-sdk-version'; do
    case "$ID_LINE" in
      *"$part"*) ;;
      *) echo "FAIL: check-ios-host.sh's COMPILER_ID does not include $part" >&2; FAILS=$((FAILS + 1)) ;;
    esac
  done
  [ "$FAILS" -ne 0 ] || echo "OK: check-ios-host.sh's COMPILER_ID names both clangs and both SDK versions"

  echo "$FAILS" > "$WORK/g3.fails"
  [ "$FAILS" -eq 0 ]
) > "$WORK/g3.log" 2>&1 &
PID_G3=$!

# Group 4: --reuse-archive takes the iOS archive as it is only with every object there; of a cache that lacks some, or
# has some empty, those alone are compiled and the archive is made again. The first part of the real ios_archive runs,
# up to its first `fi`, with a compiler and an archiver of its own.
(
  set -euo pipefail
  FAILS=0
  OUT_DIR="$WORK/g4" SDK=none IOS_SDK_VER=0 CC_JOBS=2 INCREMENTAL=0 COMMON_FLAGS=(-c)
  OBJ_DIR="$OUT_DIR/obj" STAMP_DIR="$OUT_DIR/stamps" LIB="$OUT_DIR/lib.a"
  mkdir -p "$OBJ_DIR" "$STAMP_DIR"
  eval "$(awk '/^(C|OBJC|ASKED)_SOURCES=\(/,/^\)/; /^ASKED_FLAGS=/; /^ios_built\(\)/,/^}/' "$ROOT/scripts/check-ios-host.sh")"
  eval "ios_compile() {
    $(awk '/^ios_archive\(\)/ { on = 1; next } on { print } on && /^fi$/ { exit }' "$ROOT/scripts/check-ios-host.sh")
  }"
  fake_cc() { echo "${!#}" >> "$OUT_DIR/compiled" && echo object > "${!#}"; }
  fake_ar() { cat "${@:3}" > "$2"; }
  IOS_CLANG=fake_cc IOS_AR=fake_ar IOS_RANLIB=true

  # reused <case> <the objects it has to compile>: with --reuse-archive on what is there
  reused() {
    local what="$1" want got
    shift
    want="$(printf '%s\n' "$@" | sort)"
    : > "$OUT_DIR/compiled"
    if ! (REUSE_ARCHIVE=1; ios_compile) > "$OUT_DIR/log" 2>&1; then
      echo "FAIL: $what: $(tail -n 3 "$OUT_DIR/log")" >&2
      FAILS=$((FAILS + 1))
    fi
    got="$(sort "$OUT_DIR/compiled")"
    # (a line in the archive for each object it is made of)
    if [ "$got" != "$want" ] || [ "$(grep -c '^object$' "$LIB")" != "${#DEFAULT[@]}" ] || ! ios_built; then
      echo "FAIL: $what: compiled ${got:-nothing} (want ${want:-nothing})" >&2
      FAILS=$((FAILS + 1))
    fi
  }

  DEFAULT=() ASKED=()
  for src in "${C_SOURCES[@]}" "${OBJC_SOURCES[@]}"; do
    base="${src##*/}"
    DEFAULT+=("$OBJ_DIR/${base%.*}.o")
  done
  for src in "${ASKED_SOURCES[@]}"; do
    base="${src##*/}"
    ASKED+=("$OBJ_DIR/asked/${base%.*}.o")
  done
  reused "nothing there" "${DEFAULT[@]}" "${ASKED[@]}"
  reused "all there"
  grep -q '^==> Reusing cached' "$OUT_DIR/log" || { echo "FAIL: all there, and archived again" >&2; FAILS=$((FAILS + 1)); }
  for out in "$LIB" "${DEFAULT[@]}" "${ASKED[@]}"; do
    : > "$out"
    if ios_built; then echo "FAIL: taken with ${out#"$OUT_DIR/"} empty" >&2; FAILS=$((FAILS + 1)); fi
    rm "$out"
    if [ "$out" = "$LIB" ]; then reused "without the archive"; else reused "without ${out#"$OUT_DIR/"}" "$out"; fi
  done
  rm "$OBJ_DIR"/asked/*
  reused "with nothing in obj/asked" "${ASKED[@]}"
  for out in "$LIB" "${DEFAULT[@]}" "${ASKED[@]}"; do : > "$out"; done
  reused "with every one empty" "${DEFAULT[@]}" "${ASKED[@]}"
  [ "$FAILS" -ne 0 ] \
    || echo "OK: --reuse-archive compiles each of ${#DEFAULT[@]} + ${#ASKED[@]} iOS objects not there, and no other"
  echo "$FAILS" > "$WORK/g4.fails"
  [ "$FAILS" -eq 0 ]
) > "$WORK/g4.log" 2>&1 &
PID_G4=$!

RC_G1=0 RC_G2=0 RC_G3=0 RC_G4=0
wait "$PID_G1" || RC_G1=$?
wait "$PID_G2" || RC_G2=$?
wait "$PID_G3" || RC_G3=$?
wait "$PID_G4" || RC_G4=$?
cat "$WORK/g1.log" "$WORK/g2.log" "$WORK/g3.log" "$WORK/g4.log"

FAILS=0
for g in g1 g2 g3 g4; do
  if [ -f "$WORK/$g.fails" ]; then
    FAILS=$((FAILS + $(cat "$WORK/$g.fails")))
  fi
done
if [ "$((RC_G1 + RC_G2 + RC_G3 + RC_G4 + FAILS))" -ne 0 ]; then
  if [ "$FAILS" -eq 0 ]; then FAILS=1; fi
  echo "FAIL: $FAILS incremental native build case(s)" >&2
  exit 1
fi
echo "OK: incremental native build rebuilds on every input change and only then"
