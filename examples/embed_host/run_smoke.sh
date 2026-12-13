#!/usr/bin/env bash
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
PIONC="${PIONC:-pionc}"
TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT

"$PIONC" build --no-main --emit-cdylib "$TMP/libembed_guest.dylib" "$ROOT/examples/embed_host/guest"
if [ -n "${INVAR_EMBED_HOST_BIN:-}" ]; then
  if [ ! -x "$INVAR_EMBED_HOST_BIN" ]; then
    echo "INVAR_EMBED_HOST_BIN is not executable: $INVAR_EMBED_HOST_BIN" >&2
    exit 1
  fi
  HOST_BIN="$INVAR_EMBED_HOST_BIN"
else
  HOST_BIN="$TMP/embed_host"
  clang -fobjc-arc -O2 -framework Cocoa "$ROOT/examples/embed_host/host.m" -o "$HOST_BIN"
fi
"$HOST_BIN" "$TMP/libembed_guest.dylib"
