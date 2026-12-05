#!/usr/bin/env bash
# Offline regression test for scripts/fetch-android-compile-jars.py and
# scripts/check-android-host.sh --require-aars enforcement.
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT"

TMP_DIR="$(mktemp -d /tmp/invar-test-android-jars.XXXXXX)"
cleanup() { rm -rf "$TMP_DIR"; }
trap cleanup EXIT

KEY="$(python3 scripts/fetch-android-compile-jars.py --print-key)"
case "$KEY" in
  [0-9a-f][0-9a-f][0-9a-f][0-9a-f]*)
    if [ "${#KEY}" -ne 64 ]; then
      echo "FAIL: expected 64-char hex lock key, got ${#KEY}: $KEY" >&2
      exit 1
    fi
    ;;
  *)
    echo "FAIL: invalid lock key: $KEY" >&2
    exit 1
    ;;
esac

# 1. --check must fail on an empty directory with the missing-jar error.
EMPTY_DIR="$TMP_DIR/empty"
mkdir -p "$EMPTY_DIR"
set +e
OUT_EMPTY="$(python3 scripts/fetch-android-compile-jars.py --check --out "$EMPTY_DIR" 2>&1)"
RC_EMPTY=$?
set -e
if [ "$RC_EMPTY" -eq 0 ] || ! printf '%s' "$OUT_EMPTY" | grep -q 'missing compile jar'; then
  echo "FAIL: expected missing compile jar error on empty dir (rc=$RC_EMPTY): $OUT_EMPTY" >&2
  exit 1
fi

# 2. --check must deterministically reject a tampered first jar with SHA-256 mismatch.
TAMPER_DIR="$TMP_DIR/tamper"
mkdir -p "$TAMPER_DIR"
printf 'not-a-valid-jar' > "$TAMPER_DIR/androidx.core_core-1.16.0.jar"
set +e
OUT_TAMPER="$(python3 scripts/fetch-android-compile-jars.py --check --out "$TAMPER_DIR" 2>&1)"
RC_TAMPER=$?
set -e
if [ "$RC_TAMPER" -eq 0 ] || ! printf '%s' "$OUT_TAMPER" | grep -q 'SHA-256 mismatch for androidx.core_core-1.16.0.jar'; then
  echo "FAIL: expected SHA-256 mismatch error for tampered jar (rc=$RC_TAMPER): $OUT_TAMPER" >&2
  exit 1
fi

# 3. --print-jars must emit exactly the 10 pinned jar paths and exclude any stray stale version.
printf 'stale' > "$TAMPER_DIR/androidx.media3_media3-exoplayer-1.7.0.jar"
JARS_LIST="$(python3 scripts/fetch-android-compile-jars.py --print-jars --out "$TAMPER_DIR")"
JAR_COUNT="$(printf '%s\n' "$JARS_LIST" | wc -l | tr -d ' ')"
if [ "$JAR_COUNT" -ne 10 ] || printf '%s\n' "$JARS_LIST" | grep -q '1.7.0'; then
  echo "FAIL: --print-jars returned $JAR_COUNT entries or included stale jar: $JARS_LIST" >&2
  exit 1
fi

# 4. check-android-host.sh must reject conflicting --static-only --require-aars with exit 2.
set +e
OUT_CONFLICT="$(bash scripts/check-android-host.sh --static-only --require-aars 2>&1)"
RC_CONFLICT=$?
set -e
if [ "$RC_CONFLICT" -ne 2 ] || ! printf '%s' "$OUT_CONFLICT" | grep -q -- '--static-only cannot be combined with --require-aars'; then
  echo "FAIL: expected exit 2 for --static-only --require-aars (rc=$RC_CONFLICT): $OUT_CONFLICT" >&2
  exit 1
fi

# 5. check-android-host.sh --ci --require-aars must fail loudly when INVAR_ANDROID_JARS_DIR is empty
# (never silently fall back to ambient caches or stubs).
set +e
OUT_REQ="$(INVAR_ANDROID_JARS_DIR="$EMPTY_DIR" bash scripts/check-android-host.sh --ci --require-aars 2>&1)"
RC_REQ=$?
set -e
if [ "$RC_REQ" -eq 0 ] || ! printf '%s' "$OUT_REQ" | grep -q -- '--require-aars specified'; then
  echo "FAIL: --ci --require-aars did not fail with expected message (rc=$RC_REQ): $OUT_REQ" >&2
  exit 1
fi

echo "PASS: fetch-android-compile-jars & check-android-host --require-aars offline tests ok (key=${KEY:0:12})"
