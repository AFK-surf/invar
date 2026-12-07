#!/usr/bin/env bash
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
PIONC="${PIONC:-pionc}"
TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT

"$PIONC" build --no-main --emit-cdylib "$TMP/libembed_guest.dylib" "$ROOT/examples/embed_host/guest"
clang -fobjc-arc -O2 -framework Cocoa "$ROOT/examples/embed_host/host.m" -o "$TMP/embed_host"
"$TMP/embed_host" "$TMP/libembed_guest.dylib"
