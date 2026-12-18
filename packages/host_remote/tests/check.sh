#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")"
out="$(mktemp -d)"
trap 'rm -rf "$out"' EXIT
host=../../host
pion="${PIONC:-pionc}"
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
"$pion" build --jobs "${INVAR_PION_BUILD_JOBS:-2}" --no-main --emit-cdylib "$out/remote.dylib" ..
"$pion" build --jobs "${INVAR_PION_BUILD_JOBS:-2}" --no-main --emit-cdylib "$out/guest.dylib" guest
"$CC" "${flags[@]}" producer.m "$host/wire/iv_wire.c" "$out/guest.dylib" -framework AppKit -framework Foundation -o "$out/producer"
gpu_rev="$(awk '/name = "gpu"/{f=1} f && /rev =/{gsub(/"/,"",$3); print $3; exit}' ../../../pion.lock)"
gpu_dir="${PION_CACHE_DIR:-$HOME/.cache/pion}/git/checkouts/$gpu_rev/packages/gpu/native"
if [[ ! -f "$gpu_dir/pion_gpu.c" ]]; then
  echo "missing cached pion-native gpu at $gpu_dir (run pionc check packages/host_gpu3d)" >&2
  exit 1
fi
"$CC" -std=c11 -O2 -I"$gpu_dir" -c "$gpu_dir/pion_gpu.c" -o "$out/pion_gpu.o"
"$CC" -fobjc-arc -O2 -I"$gpu_dir" -c "$gpu_dir/pion_gpu_metal.m" -o "$out/pion_gpu_metal.o"
"$CC" "${flags[@]}" -DIV_METAL_TEST_STATS -I"$gpu_dir" consumer.m "$host/remote/iv_metal.m" "$host/wire/iv_wire.c" \
    "$out/pion_gpu.o" "$out/pion_gpu_metal.o" \
    -framework Foundation -framework Metal -framework QuartzCore -framework CoreGraphics -framework ImageIO -lz -o "$out/consumer"
for binary in "$out"/{remote.dylib,guest.dylib,producer}; do
  nm "$binary" >"$out/names"
  otool -L "$binary" >"$out/links"
  otool -l "$binary" >"$out/sections"
  otool -ov "$binary" >"$out/objc"
  otool -v -s __TEXT __objc_methname "$binary" >>"$out/objc"
  # Exclude ui/journal.pion's "present/commit" stage label from raw strings; ObjC/symbol checks stay strict.
  strings -a "$binary" | grep -vx 'present/commit' >"$out/strings"
  grep -q '_iv_remote_attach' "$out/names"
  grep -q '_iv_remote_resize_with_target' "$out/names"
  grep -q 'AppKit.framework' "$out/links"
  grep -q '__text' "$out/sections"
  grep -q 'hitTest:' "$out/objc"
  if [[ $binary == *.dylib ]]; then grep -q '_iv_host_encode' "$out/names"; fi
  if grep -q 'set_layer_cooldown' "$out/names"; then exit 1; fi
  if grep -E 'MTL[A-Z]|CAMetalLayer|Metal(Kit)?\.framework|newCommandQueue|newTextureWith|commandBuffer|renderCommandEncoder|blitCommandEncoder|computeCommandEncoder|newBufferWithLength:options:|presentDrawable:|(^|[^[:alnum:]_])commit$|_mb_(image|stream|render_(init|clear|snapshot|draw|present|offscreen))|_iv_gpu_' \
      "$out"/{names,links,sections,objc,strings}; then
    exit 1
  else
    [[ $? == 1 ]] || exit 1
  fi
  if [[ ${SANITIZE:-0} == 1 ]]; then
    grep -q '___asan_' "$out/names"
    grep -q '___ubsan_' "$out/names"
    echo "$(basename "$binary"): ASan + UBSan instrumentation verified"
  else
    if grep -q '__mod_init_func' "$out/sections"; then exit 1; fi
    if grep -q '__init_offsets' "$out/sections"; then
      # Pion seeds its hash tables before main. Reject every other initializer.
      addr=$(otool -s __TEXT __init_offsets "$binary" | awk 'NR > 2 {for(i=2;i<=NF;i++) print $i}')
      [[ $addr =~ ^[0-9a-f]{8}$ ]]
      otool -tvV "$binary" | awk -v a="00000000$addr" '$1 == a {n=10} n>0 {print; --n}' >"$out/init"
      grep -q 'PION_HASH_SEED' "$out/init"
      grep -q '_getenv' "$out/init"
      echo "$(basename "$binary"): sole initializer 0x$addr reads PION_HASH_SEED"
    fi
    echo "$(basename "$binary"): no GPU initializers"
  fi
  echo "$(basename "$binary"): no Metal linkage, GPU symbols or selectors"
done
echo iVBORw0KGgoAAAANSUhEUgAAAAIAAAACCAYAAABytg0kAAAAEUlEQVR4nGP4z8DwH4QZYAwAR8oH+WdZbrcAAAAASUVORK5CYII= | base64 -D >"$out/red.png"
"$out/producer" "$out/consumer" "$out/red.png"
"$CC" "${flags[@]}" -Wl,-dead_strip -Wno-unused-function target.m "$host"/remote/{iv_host.c,iv_mac.m,iv_metal.m} \
    "$host"/{wire/iv_wire.c,native/apple_text.m} -framework AppKit \
    -framework Foundation -framework Metal -framework QuartzCore -framework CoreGraphics \
    -framework ImageIO -framework CoreText -framework CoreFoundation -lz -o "$out/target"
"$out/target"
"$CC" "${flags[@]}" -Wl,-dead_strip -Wno-unused-function reliability.m "$host"/remote/{iv_host.c,iv_mac.m} \
    "$host"/{wire/iv_wire.c,native/apple_text.m} -framework AppKit -framework Foundation -framework QuartzCore \
    -framework CoreGraphics -framework ImageIO -framework CoreText -framework CoreFoundation -o "$out/reliability"
"$out/reliability"
