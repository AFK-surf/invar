#!/usr/bin/env bash
set -euo pipefail
out="${1:?output dylib path}"
root="$(cd "$(dirname "$0")" && pwd)"
tmp="$(mktemp -d)"
trap 'rm -rf "$tmp"' EXIT
cat >"$tmp/exports" <<'END'
_iv_host_*
_iv_mac_*
_iv_wire_*
_mb_host_group*
_mb_host_atlas_generation
_mb_text_generation_now
_mb_host_atlas_size
_mb_host_atlas_pages_now
_mb_host_glyph
_mb_host_glyph_put
_pion_host_atlas_put
_pion_host_glyph_picture
_pion_host_glyphs_ahead
_pion_host_shape
_pion_host_text_key
END
cc -dynamiclib -fobjc-arc -fno-autolink -Wall -Werror -Wno-unused-function -I"$root/../native" -I"$root/../compat" \
  "$root"/{iv_host.c,iv_mac.m,../wire/iv_wire.c,../native/apple_text.m,../compat/pion_mb_compat.c} \
  -Wl,-dead_strip -Wl,-objc_stubs_small -Wl,-exported_symbols_list,"$tmp/exports" -install_name "@rpath/$(basename "$out")" \
  -framework AppKit -framework Foundation -framework CoreText -framework CoreFoundation \
  -framework CoreGraphics -framework ImageIO -o "$out"
