#!/usr/bin/env bash
# Manual 125k-strand instanced hair benchmark (remote 2-process + standalone pass-only).
# Not run in CI. Usage: bash packages/host_remote/tests/bench_hair/run.sh [width height]
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/../../../.." && pwd)"
DIR="$(cd "$(dirname "$0")" && pwd)"
W="${1:-1280}"
H="${2:-720}"

gpu_rev="$(awk '/name = "gpu"/{f=1} f && /rev =/{gsub(/"/,"",$3); print $3; exit}' "$ROOT/pion.lock")"
gpu_dir="${PION_CACHE_DIR:-$HOME/.cache/pion}/git/checkouts/$gpu_rev/packages/gpu/native"
if [[ ! -f "$gpu_dir/pion_gpu.c" ]]; then
  echo "missing cached pion-native gpu at $gpu_dir (run pionc check packages/host_gpu3d)" >&2
  exit 1
fi

out="$(mktemp -d)"
trap 'rm -rf "$out"' EXIT

cc -std=c11 -O2 -I"$gpu_dir" -c "$gpu_dir/pion_gpu.c" -o "$out/pion_gpu.o"
cc -fobjc-arc -O2 -I"$gpu_dir" -c "$gpu_dir/pion_gpu_metal.m" -o "$out/pion_gpu_metal.o"

cc -fobjc-arc -O2 -Wall -Werror -DIV_METAL_TEST_STATS \
  -I"$ROOT/packages/host/remote" -I"$ROOT/packages/host/native" -I"$ROOT/packages/host/compat" -I"$gpu_dir" \
  "$DIR/device_bench.m" "$ROOT/packages/host/remote/iv_metal.m" "$ROOT/packages/host/wire/iv_wire.c" \
  "$out/pion_gpu.o" "$out/pion_gpu_metal.o" \
  -framework Foundation -framework Metal -framework QuartzCore -framework CoreGraphics -framework ImageIO -lz \
  -o "$out/device_bench"

cc -fobjc-arc -O2 -Wall -Werror -Wno-unused-function -fno-autolink -Wl,-dead_strip \
  -I"$ROOT/packages/host_remote/native" -I"$ROOT/packages/host/remote" -I"$ROOT/packages/host/native" -I"$ROOT/packages/host/compat" \
  "$DIR/guest_bench.m" "$ROOT/packages/host/remote/iv_host.c" "$ROOT/packages/host/remote/iv_mac.m" \
  "$ROOT/packages/host/wire/iv_wire.c" "$ROOT/packages/host/native/apple_text.m" \
  -framework AppKit -framework Foundation -framework CoreGraphics -framework CoreText -framework ImageIO -framework QuartzCore -framework CoreFoundation \
  -o "$out/guest_bench"

cc -fobjc-arc -O2 -Wall -Werror \
  -I"$ROOT/packages/host/native" -I"$ROOT/packages/host/compat" -I"$gpu_dir" \
  "$DIR/standalone_bench.m" "$out/pion_gpu.o" "$out/pion_gpu_metal.o" \
  -framework Foundation -framework Metal -framework QuartzCore \
  -o "$out/standalone_bench"

"$out/guest_bench" "$out/device_bench" "$W" "$H"
"$out/standalone_bench" "$W" "$H"
