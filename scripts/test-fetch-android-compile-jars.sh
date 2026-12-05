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

# 1. --check must fail on an empty directory.
EMPTY_DIR="$TMP_DIR/empty"
mkdir -p "$EMPTY_DIR"
if python3 scripts/fetch-android-compile-jars.py --check --out "$EMPTY_DIR" >/dev/null 2>&1; then
  echo "FAIL: --check unexpectedly succeeded on empty dir" >&2
  exit 1
fi

# 2. --check must reject a tampered jar.
TAMPER_DIR="$TMP_DIR/tamper"
mkdir -p "$TAMPER_DIR"
printf 'not-a-valid-jar' > "$TAMPER_DIR/androidx.core_core-1.16.0.jar"
if python3 scripts/fetch-android-compile-jars.py --check --out "$TAMPER_DIR" >/dev/null 2>&1; then
  echo "FAIL: --check unexpectedly accepted tampered jar" >&2
  exit 1
fi

# 3. check-android-host.sh must reject conflicting --static-only --require-aars.
set +e
bash scripts/check-android-host.sh --static-only --require-aars >/dev/null 2>&1
RC=$?
set -e
if [ "$RC" -ne 2 ]; then
  echo "FAIL: expected exit 2 for --static-only --require-aars, got $RC" >&2
  exit 1
fi

# 4. check-android-host.sh --ci --require-aars must fail loudly when INVAR_ANDROID_JARS_DIR is empty
# (never silently fall back to ambient caches or stubs).
if INVAR_ANDROID_JARS_DIR="$EMPTY_DIR" bash scripts/check-android-host.sh --ci --require-aars >/dev/null 2>&1; then
  echo "FAIL: --ci --require-aars unexpectedly succeeded with empty INVAR_ANDROID_JARS_DIR" >&2
  exit 1
fi

echo "PASS: fetch-android-compile-jars & check-android-host --require-aars offline tests ok (key=${KEY:0:12})"
