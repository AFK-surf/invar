#!/usr/bin/env bash
# Unit tests for scripts/ci-install-linux-deps.sh:
# 1. Cached .deb filtering & exact Pre-Depends library bucketing (including
#    exact-match skipping, newer-installed downgrade retention, amd64v3
#    normalization, hold ok installed, and narrow PRE_LIBS matching).
# 2. Control-flow verification using stubbed sudo/dpkg/dpkg-query/apt-get:
#    happy single-pass, retry without --skip-same-version + dpkg --audit,
#    non-empty audit / filter failure -> two-step online apt-get fallback.
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
TMP_DIR="$(mktemp -d)"
trap 'rm -rf "$TMP_DIR"' EXIT

# --- Part 1: Filter & bucket unit test ---
DEBS="$TMP_DIR/debs"
mkdir -p "$DEBS"

touch \
  "$DEBS/libgtk-4-dev_4.14.2+ds-1ubuntu1_amd64.deb" \
  "$DEBS/libx11-6_2%3a1.8.7-1build1_amd64.deb" \
  "$DEBS/libkrb5-3_1.22.1-2ubuntu4.3_amd64v3.deb" \
  "$DEBS/libheld1_1.0-1_amd64.deb" \
  "$DEBS/libc6_2.39-0ubuntu8.3_amd64.deb" \
  "$DEBS/libmount1_2.39.3-9ubuntu6.2_amd64v3.deb" \
  "$DEBS/libmount-dev_2.39.3-9ubuntu6.2_amd64.deb" \
  "$DEBS/libsystemd-shared_255.4-1_amd64.deb" \
  "$DEBS/libpam-modules_1.5.3-5_amd64.deb" \
  "$DEBS/lld_1%3a18.0-59~exp2_amd64.deb" \
  "$DEBS/ffmpeg_7%3a6.1.1-3ubuntu5_amd64.deb" \
  "$DEBS/fonts-dejavu-core_2.37-8_all.deb" \
  "$DEBS/unparseable-custom.deb"

STATUS="$TMP_DIR/status.tsv"
cat > "$STATUS" <<'EOF'
libgtk-4-dev	amd64	4.14.2+ds-1ubuntu1	install ok installed
libx11-6	amd64	2:1.8.7-1build1	install ok installed
libkrb5-3	amd64	1.22.1-2ubuntu4.3	install ok installed
libheld1	amd64	1.0-1	hold ok installed
libc6	amd64	2.39-0ubuntu8.4	install ok installed
libmount1	amd64	2.39.3-9ubuntu6.1	install ok installed
ffmpeg	amd64	7:6.1.1-3ubuntu5	deinstall ok config-files
fonts-dejavu-core	all	2.37-8	install ok installed
EOF

OUT="$(bash "$ROOT/scripts/ci-install-linux-deps.sh" --filter-only --debs-dir "$DEBS" --dpkg-status-file "$STATUS" 2>"$TMP_DIR/err.log")"
PAIRS="$(printf '%s\n' "$OUT" | awk -F'\t' '{sub(".*/", "", $2); print $1 "\t" $2}' | sort)"

# Note: libc6 (installed 8.4 > cached 8.3) MUST be kept in pre so cached -dev
# packages requiring exact version alignment work offline without -G refusal.
# libsystemd-shared and libpam-modules MUST stay in rest (not over-broad PRE_LIBS).
EXPECTED="$(cat <<'EOF'
pre	libc6_2.39-0ubuntu8.3_amd64.deb
pre	libmount1_2.39.3-9ubuntu6.2_amd64v3.deb
rest	ffmpeg_7%3a6.1.1-3ubuntu5_amd64.deb
rest	libmount-dev_2.39.3-9ubuntu6.2_amd64.deb
rest	libpam-modules_1.5.3-5_amd64.deb
rest	libsystemd-shared_255.4-1_amd64.deb
rest	lld_1%3a18.0-59~exp2_amd64.deb
rest	unparseable-custom.deb
EOF
)"

if [ "$PAIRS" != "$EXPECTED" ]; then
  echo "FAIL: unexpected filtered .deb buckets:" >&2
  diff -u <(printf '%s\n' "$EXPECTED") <(printf '%s\n' "$PAIRS") >&2 || true
  exit 1
fi

grep -q "8/13 to install (2 pre-libs, 6 main, 5 exact-version skipped)" "$TMP_DIR/err.log" || {
  echo "FAIL: unexpected stderr summary:" >&2
  cat "$TMP_DIR/err.log" >&2
  exit 1
}

# --- Part 2: Stubbed control-flow tests ---
STUB_BIN="$TMP_DIR/stub_bin"
mkdir -p "$STUB_BIN"

cat > "$STUB_BIN/sudo" <<'EOF'
#!/usr/bin/env bash
exec "$@"
EOF

cat > "$STUB_BIN/dpkg-query" <<'EOF'
#!/usr/bin/env bash
if [ "${STUB_FAIL_QUERY:-0}" = "1" ]; then
  exit 1
fi
if [ "$#" -ge 3 ] && [ "$1" = "-W" ] && [ "$2" = '-f=${Status}' ]; then
  pkg="$3"
  awk -F'\t' -v p="$pkg" '$1 == p { print $4; found=1; exit } END { if (!found) exit 1 }' "$STUB_STATUS_FILE"
  exit $?
fi
cat "$STUB_STATUS_FILE"
EOF

cat > "$STUB_BIN/dpkg" <<'EOF'
#!/usr/bin/env bash
echo "dpkg $*" >> "$STUB_LOG"
# Verify neither -G nor --skip-same-version is ever passed.
for arg in "$@"; do
  if [ "$arg" = "-G" ] || [ "$arg" = "--skip-same-version" ]; then
    echo "UNEXPECTED_FLAG:$arg" >> "$STUB_LOG"
    exit 99
  fi
done
if [ "${1:-}" = "--audit" ]; then
  if [ -n "${STUB_AUDIT_OUT:-}" ]; then
    printf '%s\n' "$STUB_AUDIT_OUT"
  fi
  exit 0
fi
if [ "${1:-}" = "--configure" ]; then
  exit 0
fi
if [ "${1:-}" = "--triggers-only" ]; then
  exit 0
fi
count_file="$STUB_STATE_DIR/dpkg_calls"
n=0
[ -f "$count_file" ] && n="$(cat "$count_file")"
n=$((n + 1))
echo "$n" > "$count_file"

if [ "${STUB_MODE:-happy}" = "retry_ok" ] && [ "$n" -eq 2 ]; then
  # Simulate mount left unpacked on pass 1 while libmount1 & libmount-dev installed cleanly.
  printf 'libmount1\tamd64\t2.39.3-9ubuntu6\tinstall ok installed\nlibmount-dev\tamd64\t2.39.3-9ubuntu6\tinstall ok installed\nmount\tamd64\t2.39.3-9ubuntu6\tinstall ok unpacked\n' > "$STUB_STATUS_FILE"
  exit 1
fi
if [ "${STUB_MODE:-happy}" = "audit_fail" ] && [ "$n" -eq 2 ]; then
  exit 1
fi
# Mark all required packages installed on success.
printf 'libmount1\tamd64\t2.39.3-9ubuntu6\tinstall ok installed\nmount\tamd64\t2.39.3-9ubuntu6\tinstall ok installed\nlibmount-dev\tamd64\t2.39.3-9ubuntu6\tinstall ok installed\n' > "$STUB_STATUS_FILE"
exit 0
EOF

cat > "$STUB_BIN/apt-get" <<'EOF'
#!/usr/bin/env bash
echo "apt-get $*" >> "$STUB_LOG"
exit 0
EOF

chmod +x "$STUB_BIN"/*

run_scenario() {
  local mode="$1"
  local audit_out="${2:-}"
  local fail_query="${3:-0}"
  local sdir="$TMP_DIR/sc_$mode"
  mkdir -p "$sdir/debs"
  touch "$sdir/debs/libmount1_2.39.3-9ubuntu6_amd64.deb" \
        "$sdir/debs/libmount-dev_2.39.3-9ubuntu6_amd64.deb" \
        "$sdir/debs/mount_2.39.3-9ubuntu6_amd64.deb"
  # System has newer libmount1 (6.7 > cached 6): must downgrade cleanly offline.
  printf 'libmount1\tamd64\t2.39.3-9ubuntu6.7\tinstall ok installed\n' > "$sdir/status.tsv"
  : > "$sdir/calls.log"
  PATH="$STUB_BIN:$PATH" \
    STUB_LOG="$sdir/calls.log" \
    STUB_STATE_DIR="$sdir" \
    STUB_STATUS_FILE="$sdir/status.tsv" \
    STUB_MODE="$mode" \
    STUB_AUDIT_OUT="$audit_out" \
    STUB_FAIL_QUERY="$fail_query" \
    INVAR_CI_APT_PKGS="libmount-dev" \
    bash "$ROOT/scripts/ci-install-linux-deps.sh" --cache-hit true --debs-dir "$sdir/debs" >"$sdir/out.log" 2>&1
}

assert_grep() {
  local pat="$1" file="$2"
  if ! grep -q "$pat" "$file"; then
    echo "FAIL: expected match for '$pat' in $file:" >&2
    cat "$file" >&2
    exit 1
  fi
}

assert_grep_e() {
  local pat="$1" file="$2"
  if ! grep -qE "$pat" "$file"; then
    echo "FAIL: expected ERE match for '$pat' in $file:" >&2
    cat "$file" >&2
    exit 1
  fi
}

assert_not_grep() {
  local pat="$1" file="$2"
  if grep -q "$pat" "$file"; then
    echo "FAIL: unexpected match for '$pat' in $file:" >&2
    cat "$file" >&2
    exit 1
  fi
}

# 2a. Happy path: pre-lib downgrade + main pass, zero retry, zero apt-get fallback.
run_scenario happy
assert_grep "dpkg -i --force-unsafe-io --force-confold --no-triggers .*libmount1_" "$TMP_DIR/sc_happy/calls.log"
assert_grep "dpkg -i --force-unsafe-io --force-confold .*libmount-dev_.*mount_" "$TMP_DIR/sc_happy/calls.log"
assert_not_grep "apt-get" "$TMP_DIR/sc_happy/calls.log"
assert_not_grep "UNEXPECTED_FLAG" "$TMP_DIR/sc_happy/calls.log"

# 2b. Retry path: pass 2 fails with mount left unpacked -> retries mount without --skip-same-version,
# runs dpkg --configure -a and dpkg --audit -> succeeds offline with zero apt-get fallback.
run_scenario retry_ok
assert_grep "Retrying 1 remaining .deb package" "$TMP_DIR/sc_retry_ok/out.log"
assert_grep "dpkg --configure -a" "$TMP_DIR/sc_retry_ok/calls.log"
assert_grep "dpkg --audit" "$TMP_DIR/sc_retry_ok/calls.log"
assert_not_grep "apt-get" "$TMP_DIR/sc_retry_ok/calls.log"
assert_not_grep "UNEXPECTED_FLAG" "$TMP_DIR/sc_retry_ok/calls.log"

# 2c. Non-empty dpkg --audit triggers two-step online fallback:
# step 1: apt-get install -f WITHOUT package names; step 2: apt-get install libmount-dev.
run_scenario audit_fail "mount is unpacked"
assert_grep "apt-get update -q" "$TMP_DIR/sc_audit_fail/calls.log"
assert_grep_e "apt-get install -f -y -q --no-install-recommends .*-o Dpkg::Options::=--force-confold$" "$TMP_DIR/sc_audit_fail/calls.log"
assert_grep_e "apt-get install -y -q --no-install-recommends .* libmount-dev$" "$TMP_DIR/sc_audit_fail/calls.log"
assert_not_grep "UNEXPECTED_FLAG" "$TMP_DIR/sc_audit_fail/calls.log"

# 2d. Filter error (dpkg-query fails) is NOT swallowed silently; triggers online fallback.
run_scenario filter_err "" 1
assert_grep "Cached .deb filter failed" "$TMP_DIR/sc_filter_err/out.log"
assert_grep "apt-get update -q" "$TMP_DIR/sc_filter_err/calls.log"
assert_not_grep "UNEXPECTED_FLAG" "$TMP_DIR/sc_filter_err/calls.log"

echo "test-ci-install-linux-deps: ok"
