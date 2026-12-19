#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")"

mode="all"
work_dir=""
metal_bin=""
case "${1:-}" in
  --build-only)
    mode="build"
    work_dir="${2:?output dir for --build-only}"
    ;;
  --run-only)
    mode="run"
    work_dir="${2:?dir from --build-only}"
    metal_bin="${3:?path to the Metal test binary}"
    ;;
  *)
    metal_bin="${1:?path to the Metal test binary}"
    ;;
esac

if [[ $mode == all ]]; then
  out="$(mktemp -d)"
  trap 'rm -rf "$out"' EXIT
else
  out="$work_dir"
  mkdir -p "$out"
fi

if [[ $mode != run ]]; then
  bash build_host.sh "$out/libiv_host.dylib"
  flags=(-fobjc-arc -Wall -Werror -I../native -I../compat)
  cc "${flags[@]}" -fno-autolink iv_host_test.m "$out/libiv_host.dylib" -Wl,-rpath,"$out" \
    -framework AppKit -framework Foundation -o "$out/producer"
  for binary in "$out/libiv_host.dylib" "$out/producer"; do
    nm "$binary" >"$out/names"
    otool -L "$binary" >"$out/links"
    otool -l "$binary" >"$out/sections"
    otool -ov "$binary" >"$out/objc"
    grep -q 'hitTest:' "$out/objc"
    otool -v -s __TEXT __objc_methname "$binary" >"$out/methods"
    grep -q 'hitTest:' "$out/methods"
    strings -a "$binary" >"$out/strings"
    grep -q 'hitTest:' "$out/strings"
    grep -q '_iv_host_encode' "$out/names"
    grep -q 'AppKit.framework' "$out/links"
    grep -q '__text' "$out/sections"
    if grep -E 'MTL[A-Z]|CAMetalLayer|Metal(Kit)?\.framework|__mod_init_func|__init_offsets|newCommandQueue|newTextureWith|commandBuffer|renderCommandEncoder|blitCommandEncoder|computeCommandEncoder|newBufferWithLength:options:|presentDrawable:|(^|[^[:alnum:]_])commit$|_mb_(image|stream|render_(init|clear|snapshot|draw|present|offscreen))|_iv_gpu_' \
        "$out/names" "$out/links" "$out/sections" "$out/objc" "$out/methods" "$out/strings"; then
      exit 1
    else
      [[ $? == 1 ]] || exit 1
    fi
    echo "$(basename "$binary"): no GPU entry points, Metal linkage or initializers"
  done
fi

if [[ $mode != build ]]; then
  "$out/producer" "$metal_bin"
fi
