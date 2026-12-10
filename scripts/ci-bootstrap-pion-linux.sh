#!/usr/bin/env bash
# Bootstrap pionc2 from the pion checkout in .pion (Stage 0 -> Stage 2) on a Linux x86_64 runner, for a CI job whose
# toolchain cache missed. $1 is "true" when the QBE & runtime cache was restored (only the seed is unpacked then).
# Both Linux jobs of ci.yml run it, so they build the same pionc2 the same way.
set -euo pipefail
mkdir -p "$RUNNER_TEMP/ci-logs"
SECONDS=0
OUT_DIR="$PWD/.pion/out"
COMPILER_DIR="$PWD/.pion/compiler"
TMP_DIR="$(mktemp -d)"
trap 'rc=$?; rm -rf "$TMP_DIR"; echo "bootstrap ${SECONDS}s rc=$rc" >> "$RUNNER_TEMP/timings.txt" || true' EXIT
mkdir -p "$OUT_DIR"
export PION_QBE="$OUT_DIR/qbe"
export PION_RT_LIB="$OUT_DIR/libpionrt.a"
PION_RT_CLI_LIB="$OUT_DIR/libpionrt_cli.a"

if [ "${1:-}" = "true" ] && [ -f "$PION_QBE" ] && [ -f "$PION_RT_LIB" ] && [ -f "$PION_RT_CLI_LIB" ] && [ -f "$OUT_DIR/libpionrt_simd.a" ]; then
  echo "=== [1/3] Reusing cached QBE + libpionrt.a + libpionrt_cli.a + libpionrt_simd.a; unpacking seed ==="
  chmod +x "$PION_QBE"
  gzip -dc .pion/bootstrap/pionc-seed.ssa.gz > "$TMP_DIR/pionc-seed.ssa"
else
  echo "=== [1/3] Build QBE + libpionrt.a + libpionrt_cli.a + unpack seed (parallel) ==="
  (
    set -euo pipefail
    sh .pion/scripts/build-qbe.sh "$PION_QBE"
  ) &
  PID_QBE=$!
  (
    set -euo pipefail
    sh .pion/scripts/build-runtime.sh --out-dir "$OUT_DIR" --cli
  ) &
  PID_RT=$!
  (
    set -euo pipefail
    gzip -dc .pion/bootstrap/pionc-seed.ssa.gz > "$TMP_DIR/pionc-seed.ssa"
  ) &
  PID_SEED=$!
  PREP_FAIL=0
  wait "$PID_QBE" || PREP_FAIL=1
  wait "$PID_RT" || PREP_FAIL=1
  wait "$PID_SEED" || PREP_FAIL=1
  if [ "$PREP_FAIL" -ne 0 ]; then
    exit "$PREP_FAIL"
  fi
fi

echo "=== [2/3] Stage 0 -> Stage 1: Seed -> pionc0 -> pionc1 (amd64_sysv --obj) ==="
"$PION_QBE" -t amd64_sysv --obj -o "$TMP_DIR/pionc0.o" "$TMP_DIR/pionc-seed.ssa"
cc "$TMP_DIR/pionc0.o" "$PION_RT_CLI_LIB" -lm -lpthread -o "$OUT_DIR/pionc0"
mkdir -p "$TMP_DIR/cas_s1"
# Omit --emit-ssa/--emit-asm so pionc uses parallel per-package QBE --obj;
# dev Stage 2 == Stage 3 fixed-point is already proven by upstream pion push CI on PION_SHA.
PION_RT_LIB="$PION_RT_CLI_LIB" PION_CACHE_DIR="$TMP_DIR/cas_s1" "$OUT_DIR/pionc0" build \
  -o "$OUT_DIR/pionc1" \
  "$COMPILER_DIR/src/core" \
  "$COMPILER_DIR/src/cli"

echo "=== [3/3] Stage 2: pionc1 -> pionc2 ==="
mkdir -p "$TMP_DIR/cas_s2"
PION_RT_LIB="$PION_RT_CLI_LIB" PION_CACHE_DIR="$TMP_DIR/cas_s2" "$OUT_DIR/pionc1" build \
  -o "$OUT_DIR/pionc2" \
  "$COMPILER_DIR/src/core" \
  "$COMPILER_DIR/src/cli"
"$OUT_DIR/pionc2" --version
