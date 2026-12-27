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

# Every non-critical block (between previous PID assignment and its own) must wait for all 3 *-built.done gates.
# Check both inline build_one blocks and ios_archive / mac_syntax.
prev_ln = p_pk
for name, ln in non_crit_pids:
    block = "\n".join(lines[prev_ln:ln])
    for gate in ("apple-views-built.done", "apple-webview-built.done", "mac-page-keys-built.done"):
        assert gate in block, f"{name} (L{ln}) missing gate {gate}"
    prev_ln = ln

# Check mac_syntax (nested inside if [ "$REUSE_ARCHIVE" != "1" ]) separately too.
syn_start = line_of('  if [ "$REUSE_ARCHIVE" != "1" ]; then')
syn_end = line_of("    PID_MAC_SYNTAX=$!")
syn_block = "\n".join(lines[syn_start:syn_end])
for gate in ("apple-views-built.done", "apple-webview-built.done", "mac-page-keys-built.done"):
    assert gate in syn_block, f"PID_MAC_SYNTAX missing gate {gate}"

# All wait_for_gate_files calls referencing *-built.done must precede their first build_one.
assert text.count("apple-webview-built.done") >= len(non_crit_pids) + 2
assert text.count("mac-page-keys-built.done") >= len(non_crit_pids) + 2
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
      /wait_for_gate_files apple_webview_syms/ { flag=1 }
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
  echo "OK: critical-path trio gating, BUILD_ONLY=1 completion, and apple_webview_syms fail-closed check"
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
