#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")"
out="$(mktemp -d)"
source ../../host/remote/check_timing.sh
trap 'wait 2>/dev/null || true; report_timings; rm -rf "$out"' EXIT
host=../../host
pion="${PIONC:-pionc}"
pion_jobs="${INVAR_PION_BUILD_JOBS:-2}"
flags=(-Wall -Werror -fobjc-arc -fno-autolink -I"$host/native" -I"$host/compat")
if [[ ${SANITIZE:-0} == 1 ]]; then
  cat >"$out/cc" <<'EOF'
#!/bin/sh
exec clang -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer "$@"
EOF
  chmod +x "$out/cc"
  export CC="$out/cc" UBSAN_OPTIONS=halt_on_error=1 ASAN_OPTIONS=abort_on_error=1
else
  export CC=clang
fi

audit_initializer() {
  local binary="$1" dir="$2" name="$3"
  local addr sym
  addr=$(otool -s __TEXT __init_offsets "$binary" | awk 'NR > 2 {for(i=2;i<=NF;i++) print $i}')
  [[ $addr =~ ^[0-9a-f]{8}$ ]]
  # The initializer can be unnamed. Start disassembly at the nearest preceding text
  # symbol, but accept only the ten lines at the exact __init_offsets address.
  sym=$(LC_ALL=C awk -v a="00000000$addr" '
    $1 ~ /^[0-9a-f]{16}$/ && $2 ~ /^[Tt]$/ && ("x" $1) <= ("x" a) && ("x" $1) > ("x" best) { best=$1; sym=$3 }
    END { print sym }' "$dir/names")
  [[ -n $sym ]]
  otool -tvV -p "$sym" "$binary" | awk -v a="00000000$addr" '
    ("x" $1) == ("x" a) { n=10 }
    n>0 { print; --n; ++lines }
    END { if (lines != 10) exit 1 }' >"$dir/init"
  grep -q 'PION_HASH_SEED' "$dir/init"
  grep -q '_getenv' "$dir/init"
  echo "$name: sole initializer 0x$addr reads PION_HASH_SEED"
}

audit_binary() {
  local binary="$1"
  local name
  name="$(basename "$binary")"
  local dir="$out/audit-$name"
  mkdir -p "$dir"
  nm "$binary" >"$dir/names"
  otool -L "$binary" >"$dir/links"
  otool -l "$binary" >"$dir/sections"
  otool -ov "$binary" >"$dir/objc"
  otool -v -s __TEXT __objc_methname "$binary" >>"$dir/objc"
  # Exclude ui/journal.pion's "present/commit" stage label from raw strings; ObjC/symbol checks stay strict.
  strings -a "$binary" | grep -vx 'present/commit' >"$dir/strings"
  grep -q '_iv_remote_attach' "$dir/names"
  grep -q '_iv_remote_resize_with_target' "$dir/names"
  grep -q 'AppKit.framework' "$dir/links"
  grep -q '__text' "$dir/sections"
  grep -q 'hitTest:' "$dir/objc"
  # The encoder is in an app that draws; in the package built alone nothing calls it, and the linker drops it.
  if [[ $name == guest.dylib ]]; then grep -q '_iv_host_encode' "$dir/names"; fi
  if grep -q 'set_layer_cooldown' "$dir/names"; then exit 1; fi
  if grep -E 'MTL[A-Z]|CAMetalLayer|Metal(Kit)?\.framework|newCommandQueue|newTextureWith|commandBuffer|renderCommandEncoder|blitCommandEncoder|computeCommandEncoder|newBufferWithLength:options:|presentDrawable:|(^|[^[:alnum:]_])commit$|_mb_(image|stream|render_(init|clear|snapshot|draw|present|offscreen))|_iv_gpu_' \
      "$dir"/{names,links,sections,objc,strings}; then
    exit 1
  else
    [[ $? == 1 ]] || exit 1
  fi
  if [[ ${SANITIZE:-0} == 1 ]]; then
    grep -q '___asan_' "$dir/names"
    grep -q '___ubsan_' "$dir/names"
    echo "$name: ASan + UBSan instrumentation verified"
  else
    if grep -q '__mod_init_func' "$dir/sections"; then exit 1; fi
    if grep -q '__init_offsets' "$dir/sections"; then
      # Pion seeds its hash tables before main. Reject every other initializer.
      timed "init-$name" audit_initializer "$binary" "$dir" "$name"
    fi
    echo "$name: no GPU initializers"
  fi
  echo "$name: no Metal linkage, GPU symbols or selectors"
}

fail=0
report_job() {
  local label="$1" rc="$2" log="$3"
  if [[ -s $log ]]; then
    cat "$log"
  fi
  if [[ $rc != 0 ]]; then
    echo "check.sh: $label failed (exit $rc)" >&2
    fail=1
  fi
}

wait_job() {
  local pid="$1" label="$2" log="$3" rc=0
  if [[ -n $pid ]]; then
    wait "$pid" || rc=$?
  fi
  report_job "$label" "$rc" "$log"
}

echo iVBORw0KGgoAAAANSUhEUgAAAAIAAAACCAYAAABytg0kAAAAEUlEQVR4nGP4z8DwH4QZYAwAR8oH+WdZbrcAAAAASUVORK5CYII= | base64 -D >"$out/red.png"
source "$host/remote/gpu_native.sh"
gpu_dir="$(timed gpu_sources iv_resolve_gpu_native_dir ../../..)"

# Start guest.dylib build (pionc) at T=0: it shares no C objects with common/consumer/reliability.
# Wait on optional warm-CAS sentinel only before invoking pionc.
(
  if [[ -n ${INVAR_WAIT_CAS_FILE:-} ]]; then
    wait_t0=$SECONDS
    while [[ ! -f $INVAR_WAIT_CAS_FILE && $((SECONDS - wait_t0)) -lt 170 ]]; do
      sleep 0.2
    done
    if [[ -n ${RUNNER_TEMP:-} ]]; then
      echo "host-remote-wait-cas $((SECONDS - wait_t0))s rc=0" >> "$RUNNER_TEMP/timings.txt" || true
    fi
  fi
  timed guest "$pion" build --jobs "$pion_jobs" --no-main --emit-cdylib "$out/guest.dylib" guest
) >"$out/guest-build.log" 2>&1 &
pid_guest=$!

build_common_objs() {
  # Compile shared wire object once for producer, consumer, target and reliability.
  "$CC" "${flags[@]}" -c "$host/wire/iv_wire.c" -o "$out/iv_wire.o"
  # Platform-neutral core objects compiled in plain C as the Windows host builds them.
  "$CC" -std=c11 -Wall -Wextra -Werror -O2 -c ../native/remote_common.c -o "$out/remote_common.o"
  "$CC" -std=c11 -Wall -Wextra -Werror -O2 -I"$host/native" -I"$host/compat" -I"$host/remote" -I"$host/wire" \
      -c ../native/remote_ops.c -o "$out/remote_ops.o"
}
timed common_objs build_common_objs

# Run standalone C unit tests in parallel with guest/consumer/reliability builds.
run_common_tests() {
  "$CC" -std=c11 -Wall -Wextra -Werror -O2 remote_common_test.c "$out/remote_common.o" -o "$out/remote_common_test"
  "$out/remote_common_test"
  "$CC" -std=c11 -Wall -Wextra -Werror -O2 -DIVO_TEST_FAULT_INJECT \
      -I"$host/native" -I"$host/compat" -I"$host/remote" -I"$host/wire" -I../native \
      remote_ops_test.c ../native/remote_ops.c "$out/iv_wire.o" -o "$out/remote_ops_test"
  "$out/remote_ops_test"
  # What an embedder reads the widgets with, built as an embedder does and always sanitized: it reads what others wrote.
  clang -std=c11 -Wall -Wextra -Werror -O2 -fsanitize=address,undefined -fno-sanitize-recover=all \
      -I../native iv_ax_test.c -o "$out/iv_ax_test"
  "$out/iv_ax_test"
  # (embedders compile it with their own warnings as errors)
  clang -std=c11 -fsyntax-only -Wall -Wextra -Wshadow -Wimplicit-fallthrough -Wconversion -Werror ../native/iv_ax.c
}
timed common_tests run_common_tests >"$out/common-tests.log" 2>&1 &
pid_common_tests=$!

# Lane A: compile GPU/Metal objects + consumer in parallel with guest.dylib.
build_consumer() {
  "$CC" -std=c11 -O2 -I"$gpu_dir" -c "$gpu_dir/pion_gpu.c" -o "$out/pion_gpu.o"
  "$CC" -fobjc-arc -O2 -I"$gpu_dir" -c "$gpu_dir/pion_gpu_metal.m" -o "$out/pion_gpu_metal.o"
  "$CC" "${flags[@]}" -DIV_METAL_TEST_STATS -c "$host/remote/iv_metal.m" -o "$out/iv_metal.o"
  "$CC" "${flags[@]}" -DIV_METAL_TEST_STATS -I"$gpu_dir" consumer.m "$out/iv_metal.o" "$out/iv_wire.o" \
      "$out/pion_gpu.o" "$out/pion_gpu_metal.o" \
      -framework Foundation -framework Metal -framework QuartzCore -framework CoreGraphics -framework ImageIO -lz -o "$out/consumer"
}
timed build_consumer build_consumer >"$out/consumer.log" 2>&1 &
pid_consumer=$!

# Lane B: compile shared host/mac/text objects + build reliability in parallel with guest.dylib.
build_reliability() {
  "$CC" "${flags[@]}" -Wno-unused-function -c "$host/remote/iv_host.c" -o "$out/iv_host.o"
  "$CC" "${flags[@]}" -Wno-unused-function -c "$host/remote/iv_mac.m" -o "$out/iv_mac.o"
  "$CC" "${flags[@]}" -Wno-unused-function -c "$host/native/apple_text.m" -o "$out/apple_text.o"
  "$CC" "${flags[@]}" -Wl,-dead_strip -Wno-unused-function reliability.m "$out/iv_host.o" "$out/iv_mac.o" \
      "$out/iv_wire.o" "$out/apple_text.o" "$out/remote_common.o" "$out/remote_ops.o" -framework AppKit -framework Foundation \
      -framework QuartzCore -framework CoreGraphics -framework ImageIO -framework CoreText -framework CoreFoundation \
      -o "$out/reliability"
}
# This process uses an offscreen NSView and no Metal device. Start it as
# soon as its build finishes, even if lane C is still waiting for the CAS.
(
  timed build_reliability build_reliability >"$out/reliability-build.log" 2>&1
  timed reliability "$out/reliability" >"$out/reliability-run.log" 2>&1 || echo "$?" >"$out/reliability.rc"
) &
pid_reliability=$!

pid_audit_guest=""
pid_remote=""
pid_audit_producer=""
pid_target_build=""

guest_rc=0
wait "$pid_guest" || guest_rc=$?

if [[ $guest_rc == 0 ]]; then
  ( timed audit_guest audit_binary "$out/guest.dylib" ) >"$out/audit-guest.log" 2>&1 &
  pid_audit_guest=$!

  (
    timed remote "$pion" build --jobs "$pion_jobs" --no-main --emit-cdylib "$out/remote.dylib" ..
    timed audit_remote audit_binary "$out/remote.dylib"
  ) >"$out/remote.log" 2>&1 &
  pid_remote=$!

  producer_build_rc=0
  timed build_producer "$CC" "${flags[@]}" producer.m "$out/iv_wire.o" "$out/guest.dylib" \
      -Wl,-rpath,@loader_path -framework AppKit -framework Foundation -o "$out/producer" >"$out/producer-build.log" 2>&1 || producer_build_rc=$?

  if [[ $producer_build_rc == 0 ]]; then
    ( timed audit_producer audit_binary "$out/producer" ) >"$out/audit-producer.log" 2>&1 &
    pid_audit_producer=$!
  fi
fi

consumer_rc=0
wait "$pid_consumer" || consumer_rc=$?

pid_producer=""
if [[ $consumer_rc == 0 && $guest_rc == 0 && ${producer_build_rc:-1} == 0 ]]; then
  timed producer "$out/producer" "$out/consumer" "$out/red.png" >"$out/producer-run.log" 2>&1 &
  pid_producer=$!
fi

reliability_build_rc=0
wait "$pid_reliability" || reliability_build_rc=$?
reliability_run_rc=0
if [[ -f $out/reliability.rc ]]; then
  read -r reliability_run_rc <"$out/reliability.rc"
fi

if [[ -f $out/iv_host.o && -f $out/iv_mac.o && -f $out/apple_text.o && -f $out/iv_metal.o ]]; then
  (
    timed build_target "$CC" "${flags[@]}" -Wl,-dead_strip -Wno-unused-function target.m "$out/iv_host.o" "$out/iv_mac.o" "$out/iv_metal.o" \
        "$out/iv_wire.o" "$out/apple_text.o" -framework AppKit \
        -framework Foundation -framework Metal -framework QuartzCore -framework CoreGraphics \
        -framework ImageIO -framework CoreText -framework CoreFoundation -lz -o "$out/target"
  ) >"$out/target-build.log" 2>&1 &
  pid_target_build=$!
fi

# Keep the two GPU users serial.
producer_run_rc=0
if [[ -n $pid_producer ]]; then
  wait "$pid_producer" || producer_run_rc=$?
fi

target_build_rc=0
if [[ -n $pid_target_build ]]; then
  wait "$pid_target_build" || target_build_rc=$?
fi

target_run_rc=0
if [[ -n $pid_target_build && $target_build_rc == 0 ]]; then
  timed target "$out/target" >"$out/target-run.log" 2>&1 || target_run_rc=$?
fi

wait_job "$pid_common_tests" "common/ops unit tests" "$out/common-tests.log"
report_job "guest.dylib build" "$guest_rc" "$out/guest-build.log"
if [[ $guest_rc == 0 ]]; then
  report_job "producer build" "$producer_build_rc" "$out/producer-build.log"
fi
wait_job "$pid_remote" "remote.dylib build/audit" "$out/remote.log"
wait_job "$pid_audit_guest" "guest.dylib audit" "$out/audit-guest.log"
wait_job "$pid_audit_producer" "producer audit" "$out/audit-producer.log"
report_job "consumer build" "$consumer_rc" "$out/consumer.log"
report_job "producer/consumer run" "$producer_run_rc" "$out/producer-run.log"
report_job "target build" "$target_build_rc" "$out/target-build.log"
report_job "target run" "$target_run_rc" "$out/target-run.log"
report_job "reliability build" "$reliability_build_rc" "$out/reliability-build.log"
report_job "reliability run" "$reliability_run_rc" "$out/reliability-run.log"

exit "$fail"
