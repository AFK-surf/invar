#!/bin/sh
set -eu

SCRIPT_DIR=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
STRESS_DIR="$SCRIPT_DIR/../mt_stress"
PIONC="${1:-${PIONC:-}}"
RUNS="${RUNS:-5}"
TIMEOUT_SEC="${TIMEOUT_SEC:-3}"
SKIP_RELEASE="${INVAR_MT_SKIP_RELEASE:-0}"

if [ -z "$PIONC" ] || [ ! -x "$PIONC" ]; then
  echo "usage: PIONC=/path/to/pionc2 $0 [pionc2]" >&2
  exit 2
fi

PIONC_DIR=$(CDPATH= cd -- "$(dirname -- "$PIONC")" && pwd)
if [ -z "${PION_QBE:-}" ] && [ -x "$PIONC_DIR/qbe" ]; then
  export PION_QBE="$PIONC_DIR/qbe"
fi
if [ -z "${PION_RT_LIB:-}" ] && [ -f "$PIONC_DIR/libpionrt.a" ]; then
  export PION_RT_LIB="$PIONC_DIR/libpionrt.a"
fi

TMP_DIR=$(mktemp -d)
trap 'rm -rf "$TMP_DIR"' EXIT

DEBUG_BIN="$TMP_DIR/worker_mt_stress_debug"
RELEASE_BIN="$TMP_DIR/worker_mt_stress_release"

wait_debug_cas() {
  if [ -n "${INVAR_MT_WAIT_DEBUG_CAS_FILE:-}" ]; then
    w_start=0
    while [ ! -f "$INVAR_MT_WAIT_DEBUG_CAS_FILE" ] && [ "$w_start" -lt 850 ]; do
      sleep 0.2
      w_start=$((w_start + 1))
    done
    if [ ! -f "$INVAR_MT_WAIT_DEBUG_CAS_FILE" ]; then
      echo "WARN: timed out waiting for $INVAR_MT_WAIT_DEBUG_CAS_FILE after 170s; proceeding with cold debug build" >&2
    fi
  fi
}

if [ "$SKIP_RELEASE" = "1" ]; then
  echo "=== Building worker_app/mt_stress (debug only; INVAR_MT_SKIP_RELEASE=1) ==="
  wait_debug_cas
  if ! "$PIONC" build -o "$DEBUG_BIN" "$STRESS_DIR"; then
    echo "FAIL: building worker_app/mt_stress failed" >&2
    exit 1
  fi
  set -- "debug:$DEBUG_BIN"
else
  echo "=== Building worker_app/mt_stress (debug & --release, parallel) ==="
  (
    wait_debug_cas
    "$PIONC" build -o "$DEBUG_BIN" "$STRESS_DIR"
  ) &
  PID_DBG=$!
  (
    if [ -n "${INVAR_MT_RELEASE_CAS_FILE:-}" ]; then
      trap 'touch "$INVAR_MT_RELEASE_CAS_FILE" || true' EXIT
    fi
    "$PIONC" build --release -o "$RELEASE_BIN" "$STRESS_DIR"
  ) &
  PID_REL=$!
  BUILD_FAIL=0
  wait "$PID_DBG" || BUILD_FAIL=1
  wait "$PID_REL" || BUILD_FAIL=1
  if [ "$BUILD_FAIL" -ne 0 ]; then
    echo "FAIL: building worker_app/mt_stress failed" >&2
    exit 1
  fi
  set -- "debug:$DEBUG_BIN" "release:$RELEASE_BIN"
fi

python3 - "$RUNS" "$TIMEOUT_SEC" "$@" <<'PY'
import subprocess
import sys
import time

total = int(sys.argv[1])
timeout_s = float(sys.argv[2])
suites = [arg.split(":", 1) for arg in sys.argv[3:]]

for mode, bin_path in suites:
    print(f"=== Running {mode} x{total} (timeout={sys.argv[2]}s each) ===", flush=True)
    for idx in range(1, total + 1):
        t0 = time.monotonic()
        try:
            proc = subprocess.run([bin_path], capture_output=True, text=True, timeout=timeout_s)
        except subprocess.TimeoutExpired:
            elapsed_ms = (time.monotonic() - t0) * 1000.0
            print(f"[{mode} {idx}/{total}] FAIL: timed out after {elapsed_ms:.1f} ms (>{timeout_s:.1f}s)", file=sys.stderr)
            sys.exit(1)

        elapsed_ms = (time.monotonic() - t0) * 1000.0
        out = proc.stdout.strip()
        err = proc.stderr.strip()
        if proc.returncode != 0 or not out.startswith("OK rounds=500 received=500 mismatches=0 wakes="):
            print(f"[{mode} {idx}/{total}] FAIL rc={proc.returncode} elapsed={elapsed_ms:.1f} ms stdout={out!r} stderr={err!r}", file=sys.stderr)
            sys.exit(1)

        print(f"[{mode} {idx}/{total}] PASS ({elapsed_ms:.1f} ms): {out}", flush=True)
PY

if [ "$SKIP_RELEASE" = "1" ]; then
  echo "=== worker_app/mt_stress: ALL PASSED ($RUNS/$RUNS debug) ==="
else
  echo "=== worker_app/mt_stress: ALL PASSED ($RUNS/$RUNS debug + $RUNS/$RUNS release) ==="
fi
