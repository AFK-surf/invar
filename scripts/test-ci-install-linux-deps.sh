#!/usr/bin/env bash
# Unit tests for scripts/ci-install-linux-deps.sh cached .deb filtering and pre-lib bucketing.
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
TMP_DIR="$(mktemp -d)"
trap 'rm -rf "$TMP_DIR"' EXIT

DEBS="$TMP_DIR/debs"
mkdir -p "$DEBS"

# Synthetic cached .deb files
touch \
  "$DEBS/libgtk-4-dev_4.14.2+ds-1ubuntu1_amd64.deb" \
  "$DEBS/libx11-6_2%3a1.8.7-1build1_amd64.deb" \
  "$DEBS/libkrb5-3_1.22.1-2ubuntu4.3_amd64v3.deb" \
  "$DEBS/libc6_2.39-0ubuntu8.3_amd64.deb" \
  "$DEBS/libmount1_2.39.3-9ubuntu6.2_amd64v3.deb" \
  "$DEBS/libmount-dev_2.39.3-9ubuntu6.2_amd64.deb" \
  "$DEBS/lld_1%3a18.0-59~exp2_amd64.deb" \
  "$DEBS/ffmpeg_7%3a6.1.1-3ubuntu5_amd64.deb" \
  "$DEBS/fonts-dejavu-core_2.37-8_all.deb" \
  "$DEBS/tilde-old_1.0~beta1-1_amd64.deb" \
  "$DEBS/tilde-new_1.0-1_amd64.deb" \
  "$DEBS/unparseable-custom.deb"

STATUS="$TMP_DIR/status.tsv"
cat > "$STATUS" <<'EOF'
libgtk-4-dev	amd64	4.14.2+ds-1ubuntu1	install ok installed
libx11-6	amd64	2:1.8.7-1build1	install ok installed
libkrb5-3	amd64	1.22.1-2ubuntu4.3	install ok installed
libc6	amd64	2.39-0ubuntu8.4	install ok installed
libmount1	amd64	2.39.3-9ubuntu6.1	install ok installed
ffmpeg	amd64	7:6.1.1-3ubuntu5	deinstall ok config-files
fonts-dejavu-core	all	2.37-8	install ok installed
tilde-old	amd64	1.0-1	install ok installed
tilde-new	amd64	1.0~beta1-1	install ok installed
EOF

OUT="$(bash "$ROOT/scripts/ci-install-linux-deps.sh" --filter-only --debs-dir "$DEBS" --dpkg-status-file "$STATUS" 2>"$TMP_DIR/err.log")"
PAIRS="$(printf '%s\n' "$OUT" | awk -F'\t' '{sub(".*/", "", $2); print $1 "\t" $2}' | sort)"

EXPECTED="$(cat <<'EOF'
pre	libmount1_2.39.3-9ubuntu6.2_amd64v3.deb
rest	ffmpeg_7%3a6.1.1-3ubuntu5_amd64.deb
rest	libmount-dev_2.39.3-9ubuntu6.2_amd64.deb
rest	lld_1%3a18.0-59~exp2_amd64.deb
rest	tilde-new_1.0-1_amd64.deb
rest	unparseable-custom.deb
EOF
)"

if [ "$PAIRS" != "$EXPECTED" ]; then
  echo "FAIL: unexpected filtered .deb buckets:" >&2
  diff -u <(printf '%s\n' "$EXPECTED") <(printf '%s\n' "$PAIRS") >&2 || true
  exit 1
fi

grep -q "6/12 to install (1 pre-libs, 5 main, 6 already installed or newer)" "$TMP_DIR/err.log" || {
  echo "FAIL: unexpected stderr summary:" >&2
  cat "$TMP_DIR/err.log" >&2
  exit 1
}

echo "test-ci-install-linux-deps: ok"
