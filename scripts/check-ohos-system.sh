#!/usr/bin/env bash
# Run the portable HarmonyOS host tests with the same string and byte ABI as the app.
set -euo pipefail
cd "$(dirname "$0")/.."
out="$(mktemp -d)"
trap 'rm -rf "$out"' EXIT
host=packages/host
link=(-Wl,--gc-sections)
if [[ "$(uname)" == Darwin ]]; then link=(-Wl,-dead_strip); fi
cc="${CC:-clang}"
flags=(-std=c11 -I"$host/compat" -I"$host/native" -ffunction-sections -fdata-sections -fsanitize=address,undefined)
"$cc" "${flags[@]}" -DINVAR_HOST_TEXT_ONLY -c "$host/compat/pion_mb_compat.c" -o "$out/compat.o"
"$cc" "${flags[@]}" -Wall -Wextra -Werror "$host/tests/ohos_system_test.c" "$out/compat.o" \
  "${link[@]}" -pthread -lm -o "$out/system_test"
"$out/system_test"
