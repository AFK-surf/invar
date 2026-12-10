#!/usr/bin/env bash
# Print how much a CI build took from ccache (since its last --zero-stats) and keep one line of it for the timing
# report: ci-ccache-stats.sh <label>. Never fails the step.
label="${1:-ccache}"
stats="$(ccache --print-stats 2>/dev/null)" || { echo "ccache stats: unavailable"; exit 0; }
get() { printf '%s\n' "$stats" | awk -v k="$1" '$1 == k { print $2; found = 1 } END { if (!found) print 0 }'; }
direct=$(get direct_cache_hit)
pre=$(get preprocessed_cache_hit)
miss=$(get cache_miss)
unc=$(( $(get uncacheable_call) + $(get could_not_use_precompiled_header) + $(get unsupported_compiler_option) + $(get unsupported_source_language) ))
size_kib=$(get cache_size_kibibyte)
line="$label: $((direct + pre)) hits ($direct direct, $pre preprocessed), $miss misses, $unc not cacheable, cache $((size_kib / 1024)) MB"
echo "ccache $line"
ccache --show-stats 2>/dev/null || true
[ -z "${RUNNER_TEMP:-}" ] || echo "$line" >> "$RUNNER_TEMP/ccache-stats.txt" || true
exit 0
