#!/usr/bin/env bash
# Fetch and SHA-256-verify the official prebuilt AFK-surf/pion toolchain tarball
# from ci-toolchains-<first-hex-char> releases into .pion/{out,runtime,std} (std beside out/ is where pionc
# finds the standard library: <pionc dir>/../std).
# Always fails open (hit=false, exit 0) on missing release, network error, or checksum
# mismatch so CI falls back seamlessly to source bootstrap.
#
# Usage: PION_SHA=<40-hex> bash scripts/ci-fetch-pion-prebuilt.sh <darwin-arm64|linux-x86_64>
set -uo pipefail

SECONDS=0
PLAT="${1:-}"
SHA="${PION_SHA:-}"

finish() {
  local hit="$1"
  if [ -n "${GITHUB_OUTPUT:-}" ]; then
    echo "hit=${hit}" >> "$GITHUB_OUTPUT"
  fi
  if [ -n "${RUNNER_TEMP:-}" ]; then
    echo "pion-prebuilt ${SECONDS}s hit=${hit}" >> "$RUNNER_TEMP/timings.txt" || true
  fi
  exit 0
}

case "$PLAT" in
  darwin-arm64|linux-x86_64) ;;
  *)
    echo "pion-prebuilt: unsupported platform '${PLAT}'; falling back to bootstrap" >&2
    finish false
    ;;
esac

if [[ ! "$SHA" =~ ^[0-9a-fA-F]{40}$ ]]; then
  echo "pion-prebuilt: invalid PION_SHA '${SHA}'; falling back to bootstrap" >&2
  finish false
fi

SHA_LOWER="$(printf '%s' "$SHA" | tr 'A-F' 'a-f')"
SHARD="${SHA_LOWER:0:1}"
BASE="https://github.com/AFK-surf/pion/releases/download/ci-toolchains-${SHARD}/pion-${SHA_LOWER}-${PLAT}.tar.gz"

if ! TMP="$(mktemp -d)" || [ -z "$TMP" ]; then
  echo "pion-prebuilt: mktemp -d failed; falling back to bootstrap" >&2
  finish false
fi
trap 'rm -rf "$TMP"' EXIT

if ! curl -fsSL --retry 1 --retry-delay 1 --connect-timeout 4 --max-time 8 "${BASE}.sha256" -o "$TMP/pion.tar.gz.sha256"; then
  echo "pion-prebuilt: ${BASE}.sha256 unavailable; falling back to bootstrap" >&2
  finish false
fi

WANT_HASH="$(awk 'NR==1 {print tolower($1)}' "$TMP/pion.tar.gz.sha256")"
if [[ ! "$WANT_HASH" =~ ^[0-9a-f]{64}$ ]]; then
  echo "pion-prebuilt: malformed .sha256 file; falling back to bootstrap" >&2
  finish false
fi

if ! curl -fsSL --retry 1 --retry-delay 1 --connect-timeout 4 --max-time 18 "${BASE}" -o "$TMP/pion.tar.gz"; then
  echo "pion-prebuilt: ${BASE} download failed; falling back to bootstrap" >&2
  finish false
fi

if command -v shasum >/dev/null 2>&1; then
  GOT_HASH="$(shasum -a 256 "$TMP/pion.tar.gz" | awk '{print tolower($1)}')"
elif command -v sha256sum >/dev/null 2>&1; then
  GOT_HASH="$(sha256sum "$TMP/pion.tar.gz" | awk '{print tolower($1)}')"
else
  echo "pion-prebuilt: neither shasum nor sha256sum found; falling back to bootstrap" >&2
  finish false
fi

if [ "$GOT_HASH" != "$WANT_HASH" ]; then
  echo "pion-prebuilt: SHA-256 mismatch (want=${WANT_HASH}, got=${GOT_HASH}); falling back to bootstrap" >&2
  finish false
fi

mkdir -p "$TMP/unpack"
if ! tar -xzf "$TMP/pion.tar.gz" -C "$TMP/unpack"; then
  echo "pion-prebuilt: tar extract failed; falling back to bootstrap" >&2
  finish false
fi

ROOT=""
if [ -f "$TMP/unpack/bin/pionc" ]; then
  ROOT="$TMP/unpack"
else
  for d in "$TMP/unpack"/*; do
    if [ -d "$d" ] && [ -f "$d/bin/pionc" ]; then
      ROOT="$d"
      break
    fi
  done
fi

if [ -z "$ROOT" ]; then
  echo "pion-prebuilt: bin/pionc not found in tarball; falling back to bootstrap" >&2
  finish false
fi

REQUIRED=(
  "bin/pionc"
  "bin/qbe"
  "lib/libpionrt.a"
  "lib/libpionrt_simd.a"
  "share/pion/pion_wasm_rt.mjs"
  "share/pion/pion_wasm_rt_web.mjs"
  "share/pion/std/json/pion.toml"
)
for rel in "${REQUIRED[@]}"; do
  if [ ! -f "$ROOT/$rel" ]; then
    echo "pion-prebuilt: missing required artifact '${rel}' in tarball; falling back to bootstrap" >&2
    finish false
  fi
done

fail_install() {
  echo "pion-prebuilt: $1; cleaning partial .pion/{out,runtime,std} and falling back to bootstrap" >&2
  rm -rf .pion/out .pion/runtime .pion/std
  finish false
}

mkdir -p .pion/out .pion/runtime || fail_install "mkdir .pion/{out,runtime} failed"
cp -f "$ROOT/bin/pionc" .pion/out/pionc2 || fail_install "copy pionc failed"
cp -f "$ROOT/bin/qbe" .pion/out/qbe || fail_install "copy qbe failed"
chmod +x .pion/out/pionc2 .pion/out/qbe || fail_install "chmod +x pionc2/qbe failed"
cp -f "$ROOT/lib/libpionrt.a" .pion/out/libpionrt.a || fail_install "copy libpionrt.a failed"
cp -f "$ROOT/lib/libpionrt_simd.a" .pion/out/libpionrt_simd.a || fail_install "copy libpionrt_simd.a failed"
cp -f "$ROOT/share/pion/pion_wasm_rt.mjs" .pion/runtime/pion_wasm_rt.mjs || fail_install "copy pion_wasm_rt.mjs failed"
cp -f "$ROOT/share/pion/pion_wasm_rt_web.mjs" .pion/runtime/pion_wasm_rt_web.mjs || fail_install "copy pion_wasm_rt_web.mjs failed"
rm -rf .pion/std || fail_install "remove stale .pion/std failed"
cp -R "$ROOT/share/pion/std" .pion/std || fail_install "copy std failed"

INSTALLED=(
  ".pion/out/pionc2"
  ".pion/out/qbe"
  ".pion/out/libpionrt.a"
  ".pion/out/libpionrt_simd.a"
  ".pion/runtime/pion_wasm_rt.mjs"
  ".pion/runtime/pion_wasm_rt_web.mjs"
  ".pion/std/json/pion.toml"
)
for dst in "${INSTALLED[@]}"; do
  if [ ! -s "$dst" ]; then
    fail_install "installed artifact '${dst}' missing or empty"
  fi
done
if [ ! -x .pion/out/pionc2 ] || [ ! -x .pion/out/qbe ]; then
  fail_install "installed pionc2/qbe not executable"
fi

echo "pion-prebuilt: installed ${PLAT} @ ${SHA_LOWER:0:8} (sha256 verified) in ${SECONDS}s"
finish true
