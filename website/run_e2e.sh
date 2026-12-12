#!/usr/bin/env sh
# End-to-end verification of the pure-Pion Invar official website SSG, Wasm32 physics runtime,
# and `website/phone_demo` Apple UI + 60fps motion gates, the 02 Signals figure and `lg::Slider`'s finger / mouse input
# in a browser.
# Usage: sh website/run_e2e.sh [path/to/pionc]
set -eu

PIONC="${1:-${PIONC:-pionc}}"
ROOT_DIR=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
TMPD=$(mktemp -d "${TMPDIR:-/tmp}/invar_website_e2e.XXXXXX")
trap 'rm -rf "$TMPD"' EXIT

cd "$ROOT_DIR"

"$PIONC" fmt --check \
  website/src/main.pion \
  website/src/site_test.pion \
  website/brand_rt/src/main.pion \
  website/phone_demo/src/main.pion \
  website/phone_demo/src/phone_demo_test.pion

"$PIONC" test website
"$PIONC" check website/phone_demo
"$PIONC" test website/phone_demo
PIONC="$PIONC" python3 scripts/invar audit --json --require-reactive website/phone_demo >/dev/null
"$PIONC" build website -o "$TMPD/invar_site"
"$PIONC" build --target wasm32 --release --emit-web-rt website/brand_rt -o "$TMPD/brand_rt.wasm"

# 1. Missing --wasm must fail cleanly
if "$TMPD/invar_site" "$TMPD/should_fail" --wasm "$TMPD/does_not_exist.wasm" --src "$ROOT_DIR/website" >/dev/null 2>&1; then
  echo "FAIL: invar_site unexpectedly succeeded with missing --wasm" >&2
  exit 1
fi

# 2. Run from /tmp (outside repo root) using --src to prove LICENSE/NOTICE/OFL-1.1 resolve relative to --src
(cd "$TMPD" && "$TMPD/invar_site" "$TMPD/dist" --wasm "$TMPD/brand_rt.wasm" --src "$ROOT_DIR/website")

for f in \
  index.html \
  styles.css \
  site.mjs \
  sculpture-hero.mjs \
  _headers \
  _redirects \
  .nojekyll \
  LICENSE \
  NOTICE \
  THIRD_PARTY_NOTICES.md \
  LICENSES/OFL-1.1.txt \
  LICENSES/Apache-2.0.txt \
  assets/brand_rt.wasm \
  assets/pion_wasm_rt_web.mjs \
  assets/inter.woff2 \
  assets/jetbrains-mono.woff2 \
  assets/invar-favicon.svg 
do
  if [ ! -f "$TMPD/dist/$f" ]; then
    echo "FAIL: missing website output $f" >&2
    exit 1
  fi
done

if grep -qE '__PION_URL__|__STUDIO_URL__|__HAS_WASM__|__HAS_PHONE__' "$TMPD/dist/index.html"; then
  echo "FAIL: unresolved placeholder in generated index.html" >&2
  exit 1
fi

if grep -q '·' "$TMPD/dist/index.html"; then
  echo "FAIL: forbidden middot in generated index.html" >&2
  exit 1
fi

if ! command -v node >/dev/null 2>&1; then
  echo "FAIL: node is required to verify generated brand_rt.wasm + pion_wasm_rt_web.mjs ABI" >&2
  exit 1
fi

node --input-type=module - "$TMPD/dist/assets/brand_rt.wasm" "$TMPD/dist/assets/pion_wasm_rt_web.mjs" <<'JS'
import fs from "fs";
import { pathToFileURL } from "url";

const [wasmPath, rtPath] = process.argv.slice(2);
const { createPionRuntime, PION_WASM_RT_ABI } = await import(pathToFileURL(rtPath).href);
const bytes = fs.readFileSync(wasmPath);
const rt = createPionRuntime();
const { instance } = await WebAssembly.instantiate(bytes, rt.imports);
rt.bindExports(instance.exports);
if (typeof instance.exports.main === 'function') instance.exports.main(0, 0n);

const e = instance.exports;
e.brand_init();
e.brand_tick(0.016, 0.5, 0.2, -0.1, 0);
const sc = e.brand_get(0);
const lag = e.brand_get(2);
if (!(sc > 0 && sc < 0.5) || !(lag >= 0 && lag <= sc)) {
  console.error("FAIL: unexpected brand_tick output", { sc, lag });
  process.exit(1);
}
e.brand_snap_scroll(0.95);
const snapped = e.brand_get(0);
const snappedLag = e.brand_get(2);
if (Math.abs(snapped - 0.95) > 1e-6 || Math.abs(snappedLag - 0.95) > 1e-6) {
  console.error("FAIL: brand_snap_scroll did not snap", { snapped, snappedLag });
  process.exit(1);
}
console.log(`PASS: invar brand_rt.wasm (${(bytes.length / 1024).toFixed(1)} KB) ABI v${PION_WASM_RT_ABI} runtime verified (sc=${sc.toFixed(4)}, lag=${lag.toFixed(4)})`);
JS

# 3. Verify --shell-only mode emits zero wasm/web-rt artifacts and sets data-has-wasm="0" data-has-phone="0"
(cd "$TMPD" && "$TMPD/invar_site" "$TMPD/dist_shell" --shell-only --src "$ROOT_DIR/website")
for f in index.html styles.css site.mjs sculpture-hero.mjs _headers _redirects; do
  if [ ! -s "$TMPD/dist_shell/$f" ]; then
    echo "FAIL: --shell-only missing $f" >&2
    exit 1
  fi
done
if [ -e "$TMPD/dist_shell/assets/brand_rt.wasm" ] || [ -e "$TMPD/dist_shell/assets/pion_wasm_rt_web.mjs" ]; then
  echo "FAIL: --shell-only must not emit brand_rt.wasm or pion_wasm_rt_web.mjs" >&2
  exit 1
fi
if ! grep -q 'data-has-wasm="0" data-has-phone="0"' "$TMPD/dist_shell/index.html"; then
  echo "FAIL: --shell-only index.html missing data-has-wasm=\"0\" data-has-phone=\"0\"" >&2
  exit 1
fi

node --check "$TMPD/dist_shell/site.mjs"
node --check "$TMPD/dist_shell/sculpture-hero.mjs"
if grep -qE '^import .*pion_wasm_rt_web\.mjs' "$TMPD/dist_shell/sculpture-hero.mjs"; then
  echo "FAIL: sculpture-hero.mjs must load pion_wasm_rt_web.mjs dynamically so --shell-only works" >&2
  exit 1
fi

# 4. In a browser: the 02 Signals figure (plain DOM, so the shell-only site is enough). Fast clicks on both of its tables
# each add exactly one and the two stay in sync; touch, keys, off screen, reduced motion and snap.
node website/e2e/signals_sync.mjs "$TMPD/dist_shell"

# 5. In a browser: on a touch screen beside a mouse, `lg::Slider` answers each pointer's event by the hand it came from
# (the web host's @hostapi.event_finger): a finger's tap on the track leaves it, a mouse's click after it jumps and drags
# on. It drives the Liquid Glass Studio (packages/lg_web). INVAR_E2E_LG_WEB_WASM names an lg_web.wasm built already (CI:
# the web check's), INVAR_E2E_WAIT_FILE a file holding its build's exit status once it is written; else it is built here.
if [ -n "${INVAR_E2E_LG_WEB_WASM:-}" ]; then
  if [ -n "${INVAR_E2E_WAIT_FILE:-}" ]; then
    WAIT_END=$(( $(date +%s) + 150 ))
    while [ ! -f "$INVAR_E2E_WAIT_FILE" ] && [ "$(date +%s)" -lt "$WAIT_END" ]; do sleep 0.2; done
    if [ ! -f "$INVAR_E2E_WAIT_FILE" ] || [ "$(tr -d '[:space:]' < "$INVAR_E2E_WAIT_FILE")" != "0" ]; then
      echo "FAIL: the lg_web.wasm build waited for ($INVAR_E2E_WAIT_FILE) did not finish cleanly" >&2
      exit 1
    fi
  fi
  PIONC="$PIONC" python3 scripts/invar web build --pkg packages/lg_web --prebuilt-wasm "$INVAR_E2E_LG_WEB_WASM" --out "$TMPD/lg_web" >/dev/null
else
  PIONC="$PIONC" python3 scripts/invar web build --pkg packages/lg_web --out "$TMPD/lg_web" >/dev/null
fi
node website/e2e/slider_hand.mjs "$TMPD/lg_web"

echo "PASS: invar website pure-Pion SSG + wasm32 brand_rt + phone_demo tests & audit E2E"
