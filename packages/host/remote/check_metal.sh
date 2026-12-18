#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")"
out="$(mktemp -d)"
trap 'rm -rf "$out"' EXIT
flags=(-fobjc-arc -Wall -Werror -I../native -I../compat)
libs=(-framework Foundation -framework Metal -framework QuartzCore -framework CoreGraphics -framework ImageIO -lz)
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
gpu_rev="$(awk '/name = "gpu"/{f=1} f && /rev =/{gsub(/"/,"",$3); print $3; exit}' ../../../pion.lock)"
gpu_dir="${PION_CACHE_DIR:-$HOME/.cache/pion}/git/checkouts/$gpu_rev/packages/gpu/native"
if [[ ! -f "$gpu_dir/pion_gpu.c" ]]; then
  echo "missing cached pion-native gpu at $gpu_dir (run pionc check packages/host_gpu3d)" >&2
  exit 1
fi
cc -std=c11 -O2 -I"$gpu_dir" -c "$gpu_dir/pion_gpu.c" -o "$out/pion_gpu.o"
cc -fobjc-arc -O2 -I"$gpu_dir" -c "$gpu_dir/pion_gpu_metal.m" -o "$out/pion_gpu_metal.o"
cc "${flags[@]}" -DIV_METAL_TEST_STATS -I"$gpu_dir" iv_metal_test.m iv_metal_budget_test.m ../wire/iv_wire.c "$out/pion_gpu.o" "$out/pion_gpu_metal.o" "${libs[@]}" -o "$out/test"
"$out/test"
bash check_host.sh "$out/test"
