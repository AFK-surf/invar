#!/usr/bin/env bash
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
PIONC="${PIONC:-pionc}"
TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT

if [ "${INVAR_EMBED_SKIP_METAL_CHECK:-0}" != "1" ]; then
  bash "$ROOT/packages/host/remote/check_metal.sh" </dev/null
fi

# INVAR_PION_BUILD_JOBS caps pionc build's compile workers (CI on small runners); anything but a positive integer is ignored.
JOBS_ARGS=()
case "${INVAR_PION_BUILD_JOBS:-}" in
  ''|*[!0-9]*) ;;
  *) if [ "$((10#$INVAR_PION_BUILD_JOBS))" -gt 0 ]; then JOBS_ARGS=(--jobs "$((10#$INVAR_PION_BUILD_JOBS))"); fi ;;
esac
"$PIONC" build ${JOBS_ARGS[@]+"${JOBS_ARGS[@]}"} --no-main --emit-cdylib "$TMP/libembed_guest.dylib" "$ROOT/examples/embed_host/guest" </dev/null
if [ -n "${INVAR_EMBED_HOST_BIN:-}" ]; then
  if [ ! -x "$INVAR_EMBED_HOST_BIN" ]; then
    echo "INVAR_EMBED_HOST_BIN is not executable: $INVAR_EMBED_HOST_BIN" >&2
    exit 1
  fi
  HOST_BIN="$INVAR_EMBED_HOST_BIN"
else
  HOST_BIN="$TMP/embed_host"
  clang -fobjc-arc -O2 -framework Cocoa "$ROOT/examples/embed_host/host.m" -o "$HOST_BIN" </dev/null
fi
"$HOST_BIN" "$TMP/libembed_guest.dylib"
