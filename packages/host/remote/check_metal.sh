#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")"
out="$(mktemp -d)"
source ./check_timing.sh
trap 'wait 2>/dev/null || true; report_timings; rm -rf "$out"' EXIT
flags=(-fobjc-arc -Wall -Werror -I../native -I../compat)
libs=(-framework Foundation -framework Metal -framework QuartzCore -framework CoreGraphics -framework ImageIO -lz)
source ./gpu_native.sh
gpu_dir="$(timed gpu_sources iv_resolve_gpu_native_dir ../../..)"

# Compile and audit independent translation units in 3 parallel lanes (matching 3-core macOS runners).
audit_metal() {
  cc "${flags[@]}" -c iv_metal.m -o "$out/metal.o"
  nm "$out/metal.o" > "$out/symbols"
  otool -l "$out/metal.o" > "$out/sections"
  otool -ov "$out/metal.o" > "$out/objc"
  otool -v -s __DATA __objc_selrefs "$out/metal.o" >> "$out/objc"
  otool -v -s __TEXT __objc_methname "$out/metal.o" >> "$out/objc"
  strings -a "$out/metal.o" >> "$out/objc"
  grep -q '_iv_gpu_encode' "$out/symbols"
  grep -q '__text' "$out/sections"
  grep -q 'renderCommandEncoderWithDescriptor:' "$out/symbols" "$out/objc"
  if grep -E 'MTLCreateSystemDefaultDevice|newCommandQueue|CAMetalLayer|(^|[^[:alnum:]_])commit$|__mod_init_func' \
      "$out/symbols" "$out/sections" "$out/objc"; then
    exit 1
  else
    [[ $? == 1 ]] || exit 1
  fi
}
timed audit_metal audit_metal >"$out/audit.log" 2>&1 &
pid_audit=$!

build_deps() {
  cc -std=c11 -O2 -I"$gpu_dir" -c "$gpu_dir/pion_gpu.c" -o "$out/pion_gpu.o"
  cc -fobjc-arc -O2 -I"$gpu_dir" -c "$gpu_dir/pion_gpu_metal.m" -o "$out/pion_gpu_metal.o"
  cc "${flags[@]}" -DIV_METAL_TEST_STATS -I"$gpu_dir" -c iv_metal_budget_test.m -o "$out/iv_metal_budget_test.o"
  cc "${flags[@]}" -c ../wire/iv_wire.c -o "$out/iv_wire.o"
}
timed build_deps build_deps >"$out/deps.log" 2>&1 &
pid_deps=$!

build_test() {
  cc "${flags[@]}" -DIV_METAL_TEST_STATS -I"$gpu_dir" -c iv_metal_test.m -o "$out/iv_metal_test.o"
}
timed build_test build_test >"$out/test_cc.log" 2>&1 &
pid_test_cc=$!

build_fail=0
wait "$pid_deps" || build_fail=1
wait "$pid_test_cc" || build_fail=1
[[ -s $out/deps.log ]] && cat "$out/deps.log"
[[ -s $out/test_cc.log ]] && cat "$out/test_cc.log"
if [[ $build_fail != 0 ]]; then
  wait "$pid_audit" || true
  [[ -s $out/audit.log ]] && cat "$out/audit.log"
  exit "$build_fail"
fi

timed link cc "${flags[@]}" "$out/iv_metal_test.o" "$out/iv_metal_budget_test.o" "$out/iv_wire.o" \
  "$out/pion_gpu.o" "$out/pion_gpu_metal.o" "${libs[@]}" -o "$out/test"

# Overlap check_host.sh's dylib/producer build & symbol audit with the Metal test binary's GPU/shader execution.
timed host_build bash check_host.sh --build-only "$out/host_check" >"$out/host_build.log" 2>&1 &
pid_host_build=$!

run_fail=0
timed metal_test "$out/test" || run_fail=1
wait "$pid_audit" || run_fail=1
wait "$pid_host_build" || run_fail=1
[[ -s $out/audit.log ]] && cat "$out/audit.log"
[[ -s $out/host_build.log ]] && cat "$out/host_build.log"
if [[ $run_fail != 0 ]]; then
  exit "$run_fail"
fi

timed host_run bash check_host.sh --run-only "$out/host_check" "$out/test"
