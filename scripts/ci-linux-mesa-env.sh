#!/usr/bin/env bash
# The two Linux jobs compile different variants. Independent saves to one prefix
# could leave the next restore with only the last writer's shaders.
set -euo pipefail

# A bounded cache evicts entries as it writes. Hash the payload even if its
# length shrinks. Mesa's database updates the index on reads, too.
payload() (
  cd "$MESA_SHADER_CACHE_DIR" || exit 1
  find . -type f ! -name index ! -name '*.idx' ! -name '*.tmp' -print0 |
    LC_ALL=C sort -z | xargs -0 -r sha256sum -- | sha256sum | cut -d' ' -f1
)

save_cache() {
  local after
  after=$(payload)
  if [[ "$after" == "$(sha256sum </dev/null | cut -d' ' -f1)" ]]; then
    echo save=false
  elif [[ "$MATCHED_KEY" != "$BASE_KEY"-* || "$after" != "$BEFORE" ]]; then
    echo save=true
  else
    echo save=false
  fi
}

case "${1:-}" in
  before)
    before=$(payload)
    echo "digest=$before" >> "$GITHUB_OUTPUT"
    exit 0 ;;
  after)
    find "$MESA_SHADER_CACHE_DIR" -name '*.tmp' -type f -delete
    save_cache | tee -a "$GITHUB_OUTPUT"
    exit 0 ;;
  --self-test)
    MESA_SHADER_CACHE_DIR=$(mktemp -d)
    trap 'rm -rf "$MESA_SHADER_CACHE_DIR"' EXIT
    # A failed cd inside a command substitution must never hash its caller's files.
    if (cd "$MESA_SHADER_CACHE_DIR" && MESA_SHADER_CACHE_DIR=missing payload) 2>/dev/null >/dev/null; then
      echo 'ERROR: accepted a missing Mesa cache directory' >&2
      exit 1
    fi
    BASE_KEY=base
    MATCHED_KEY=old-1
    BEFORE=$(payload)
    [[ $(save_cache) == save=false ]]
    p="$MESA_SHADER_CACHE_DIR/mesa_cache.db"
    echo abc > "$p"
    BEFORE=$(payload)
    [[ $(save_cache) == save=true ]]
    MATCHED_KEY=base-1
    echo read > "$MESA_SHADER_CACHE_DIR/mesa_cache.idx"
    [[ $(save_cache) == save=false ]]
    echo xyz > "$p"
    [[ $(save_cache) == save=true ]]
    echo x > "$p"
    [[ $(save_cache) == save=true ]]
    echo 'OK: Mesa cache refresh'
    exit 0 ;;
  '') ;;
  *) exit 2 ;;
esac

mkdir -p "$RUNNER_TEMP/mesa-shader-cache"
echo "MESA_SHADER_CACHE_DIR=$RUNNER_TEMP/mesa-shader-cache" >> "$GITHUB_ENV"
echo "MESA_SHADER_CACHE_MAX_SIZE=64M" >> "$GITHUB_ENV"
# Key Mesa llvmpipe disk cache strictly by CPU microarchitecture & ISA flags:
# Mesa's lp_screen.c update_cache_blake3_cpu hashes only a 5-dword util_cpu_caps subset, omitting host
# LLVM ISA extensions (e.g. gfni, vaes, avx512_vnni/bf16/fp16, bmi2), so restoring across runner SKUs causes SIGILL.
CPU_INFO_NORM=$(awk '
  /^$/ { exit }
  /^(vendor_id|cpu family|model|stepping|model name)[ \t]*:/ { print }
  /^flags[ \t]*:/ {
    sub(/^flags[ \t]*:[ \t]*/, "")
    n = split($0, a, /[ \t]+/)
    for (i = 1; i <= n; i++) if (a[i] != "") print "flag:" a[i]
  }
' /proc/cpuinfo 2>/dev/null | LC_ALL=C sort -u)
if [ -n "$CPU_INFO_NORM" ]; then
  CPU_FP=$(printf '%s\n' "$CPU_INFO_NORM" | sha256sum | cut -c1-12)
else
  CPU_FP="unknown"
fi
platform="${ImageOS:-ubuntu}-${CPU_FP}"
MESA_PREFIX="mesa-shader-v4-${GITHUB_JOB}-$platform"
# mesa-shader-v3 is retired now that v4 holds per-job CPU-scoped snapshots.
# Keep emitting mesa_shader_legacy equal to the current v4 prefix so existing
# ci.yml restore-keys stay on v4 without touching ci.yml.
echo "mesa_shader_legacy=${MESA_PREFIX}" >> "$GITHUB_OUTPUT"
echo "Mesa llvmpipe CPU fingerprint: ${CPU_FP}"
echo "mesa_shader_prefix=${MESA_PREFIX}" >> "$GITHUB_OUTPUT"
echo "mesa_shader_base=${MESA_PREFIX}-${MESA_SHADER_HASH}" >> "$GITHUB_OUTPUT"
