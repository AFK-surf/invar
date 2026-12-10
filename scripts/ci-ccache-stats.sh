#!/usr/bin/env bash
# Print how much a CI build took from ccache (since its last --zero-stats) and keep one line of it for the timing
# report: ci-ccache-stats.sh <label>. Never fails the step.
label="${1:-ccache}"
stats="$(ccache --print-stats 2>/dev/null)" || { echo "ccache stats: unavailable"; exit 0; }
get() { printf '%s\n' "$stats" | awk -v k="$1" '$1 == k { print $2; found = 1 } END { if (!found) print 0 }'; }
direct=$(get direct_cache_hit)
pre=$(get preprocessed_cache_hit)
miss=$(get cache_miss)
# Every call ccache saw but could not cache: above all a compile and link in one call (called_for_link), which is
# how the test programs are built.
unc=0
for k in called_for_link called_for_preprocessing multiple_source_files no_input_file uncacheable_call \
  could_not_use_precompiled_header unsupported_compiler_option unsupported_source_language compiler_check_failed \
  compile_failed preprocessor_error; do
  unc=$((unc + $(get "$k")))
done
size_kib=$(get cache_size_kibibyte)
hits=$((direct + pre))
line="$label: $hits hits ($direct direct, $pre preprocessed), $miss misses (cacheable calls $((hits + miss)) of $((hits + miss + unc)); $unc not cacheable), cache ${size_kib} KiB"
echo "ccache $line"
ccache --show-stats 2>/dev/null || true
[ -z "${RUNNER_TEMP:-}" ] || echo "$line" >> "$RUNNER_TEMP/ccache-stats.txt" || true
exit 0
