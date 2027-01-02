#!/usr/bin/env bash
# HarmonyOS / OpenHarmony host gate: every C source of [link.ohos] compiled with the SDK's clang for both
# architectures, warnings as errors, then linked with the libraries pion.toml names, so that each mb_* the Pion side
# declares and each system function the host calls is there. Needs the public SDK's `native` directory:
#   OHOS_NDK_HOME=/path/to/sdk/native bash scripts/check-ohos-host.sh
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT"

NDK="${OHOS_NDK_HOME:-${OHOS_SDK_HOME:+$OHOS_SDK_HOME/native}}"
[ -z "$NDK" ] || [ -x "$NDK/llvm/bin/clang" ] || NDK="$NDK/native"
if [ -z "$NDK" ] || [ ! -x "$NDK/llvm/bin/clang" ]; then
  echo "ERROR: no HarmonyOS SDK: set OHOS_NDK_HOME to its native directory" >&2
  exit 2
fi

OUT="$(mktemp -d)"
trap 'rm -rf "$OUT"' EXIT

"${HOST_CC:-cc}" -std=c11 -Wall -Wextra -Werror -Ipackages/host/native \
  packages/host/tests/ohos_hardware_test.c -lm -o "$OUT/ohos_hardware_test"
"$OUT/ohos_hardware_test"

# the strings of the array KEY of [link.ohos] in packages/$1/pion.toml, a line each
of_toml() {
  python3 - "packages/$1/pion.toml" "$2" <<'PY'
import sys, tomllib
with open(sys.argv[1], "rb") as f:
    print("\n".join(tomllib.load(f)["link"]["ohos"].get(sys.argv[2], [])))
PY
}

# what the Pion side calls of the host by name (one with a body is the Pion side's own, which the host calls)
python3 - packages/host/src/*.pion packages/hostapi/src/*.pion packages/film/src/*.pion > "$OUT/declared" <<'PY'
import re, sys
names = set()
for path in sys.argv[1:]:
    with open(path, encoding="utf-8") as f:
        text = f.read()
    for m in re.finditer(r'extern "C" fn \w+\([^"]*?\)[^"={]*=\s*"((?:mb|pion_host|pion_film)_\w+)"(?!\s*\{)', text):
        names.add(m[1])
print("\n".join(sorted(names)))
PY
LC_ALL=C sort -u -o "$OUT/declared" "$OUT/declared"
[ "$(wc -l < "$OUT/declared")" -gt 100 ] || { echo "ERROR: the Pion side's declarations were not read" >&2; exit 1; }

# A system function newer than the oldest API this host runs on: the library would not load there.
too_new() {
  python3 - "$NDK/sysroot/usr/include" "$1" 18 <<'PY'
import pathlib, re, sys
headers, used, oldest = pathlib.Path(sys.argv[1]), set(open(sys.argv[2]).read().split()), int(sys.argv[3])
since = {}
for h in headers.rglob("*.h"):
    text = h.read_text(encoding="utf-8", errors="replace")
    for m in re.finditer(r"/\*\*((?:(?!\*/).)*)\*/([^;{}/]*?)\b(OH_\w+)\s*\(", text, re.S):
        v = re.findall(r"@since\s+(\d+)(?:\.\d+\.\d+\((\d+)\))?", m[1])
        if v and m[3] in used:
            since[m[3]] = max(int(b or a) for a, b in v)
if len(since) < 20:
    sys.exit("the SDK's headers say no API level of what the host calls")
late = sorted(f"{n} (API {v})" for n, v in since.items() if v > oldest)
if late:
    sys.exit("newer than API %d: %s" % (oldest, ", ".join(late)))
print(f"API levels: {len(since)} of {len(used)} system functions read, none past {oldest}")
PY
}

# Exercise the real clock policy with a fake display and the SDK's declarations.
"${HOST_CC:-cc}" -std=c11 -Wall -Wextra -Werror -Ipackages/host/native -idirafter "$NDK/sysroot/usr/include" \
  packages/host/tests/ohos_refresh_test.c -lm -o "$OUT/ohos_refresh_test"
"$OUT/ohos_refresh_test"

for triple in aarch64-linux-ohos x86_64-linux-ohos; do
  objs=()
  for pkg in host hostapi film; do
    flags=()
    while IFS= read -r f; do
      case "$f" in
        "") ;;
        -I*) flags+=("-Ipackages/$pkg/${f#-I}") ;;
        *) flags+=("$f") ;;
      esac
    done < <(of_toml "$pkg" cc_flags)
    [ "${#flags[@]}" -gt 0 ] || flags=(-O2 -fPIC)
    while IFS= read -r src; do
      obj="$OUT/$triple-$pkg-$(basename "$src" .c).o"
      "$NDK/llvm/bin/clang" --target="$triple" --sysroot="$NDK/sysroot" "${flags[@]}" -Wall -Werror \
        -Wno-unused-function -c "packages/$pkg/$src" -o "$obj"
      objs+=("$obj")
    done < <(of_toml "$pkg" c_sources)
  done
  libs=()
  while IFS= read -r l; do libs+=("-l$l"); done < <(of_toml host libs)
  # (what only the Pion runtime and the app's own code give is left open here; anything else missing is an error)
  "$NDK/llvm/bin/clang" --target="$triple" --sysroot="$NDK/sysroot" -shared -o "$OUT/$triple.so" "${objs[@]}" \
    "${libs[@]}"
  open="$("$NDK/llvm/bin/llvm-nm" -D --undefined-only "$OUT/$triple.so" | awk '{print $NF}' | grep -E '^(mb_|iv_|pion_film_|mbf_)' || true)"
  if [ -n "$open" ]; then
    echo "ERROR: $triple: functions of the host with no body:" >&2
    echo "$open" >&2
    exit 1
  fi
  "$NDK/llvm/bin/llvm-nm" -D --defined-only "$OUT/$triple.so" | awk '{print $NF}' | LC_ALL=C sort -u > "$OUT/given"
  missing="$(LC_ALL=C comm -23 "$OUT/declared" "$OUT/given")"
  if [ -n "$missing" ]; then
    echo "ERROR: $triple: functions the Pion side declares that no source gives:" >&2
    echo "$missing" >&2
    exit 1
  fi
  "$NDK/llvm/bin/llvm-nm" -D --undefined-only "$OUT/$triple.so" | awk '{print $NF}' | sed 's/@.*//' |
    grep '^OH_' > "$OUT/used"
  too_new "$OUT/used" || { echo "ERROR: $triple: a system function some devices do not have" >&2; exit 1; }
  echo "PASS  $triple: ${#objs[@]} sources, linked with ${#libs[@]} system libraries"
done
