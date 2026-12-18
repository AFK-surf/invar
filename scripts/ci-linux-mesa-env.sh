#!/usr/bin/env bash
# linux-native and linux-x86_64 (main) both save the cache they restore when it grew, under one key family.
set -eu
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
MESA_PREFIX="mesa-shader-v3-${ImageOS:-ubuntu}-${CPU_FP}"
echo "Mesa llvmpipe CPU fingerprint: ${CPU_FP}"
echo "mesa_shader_prefix=${MESA_PREFIX}" >> "$GITHUB_OUTPUT"
echo "mesa_shader_base=${MESA_PREFIX}-${MESA_SHADER_HASH}" >> "$GITHUB_OUTPUT"
