#!/usr/bin/env sh
# End-to-end verification of the official website: the Invar app it is (`website/app`, pure Pion to wasm32 + WebGL2),
# its static bundler (`website/src`), the `website/phone_demo` Apple UI gates, the built page's static checks, the page
# in a browser, and `lg::Slider`'s finger / mouse input in the Studio.
# Usage: sh website/run_e2e.sh [path/to/pionc]
# (esbuild minifies the JS runtime where it is found (INVAR_ESBUILD or PATH); without it the page is the same, larger.)
set -eu

PIONC="${1:-${PIONC:-pionc}}"
ROOT_DIR=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
TMPD=$(mktemp -d "${TMPDIR:-/tmp}/invar_website_e2e.XXXXXX")
# (a signal to the run passed on to the checks running at once (website/e2e/run_parallel.py), waited for, then the files:
# the shell runs a trap only once its foreground command is done, so they run in the background, waited for)
PAR_PID=""
stop() {
  if [ -n "$PAR_PID" ]; then kill -TERM "$PAR_PID" 2>/dev/null || true; wait "$PAR_PID" 2>/dev/null || true; fi
  rm -rf "$TMPD"
  exit "$1"
}
trap 'rm -rf "$TMPD"' EXIT
trap 'stop 130' INT
trap 'stop 143' TERM
STEP_T0=$(date +%s)
step() { printf '[website +%3ds] %s\n' "$(( $(date +%s) - STEP_T0 ))" "$1"; }
# together <name> <command...> [:: <name> <command...>]...: runs them at once, each in a process group of its own; the
# first to fail (or a signal to the run) stops the rest, whole groups, and every log is shown (website/e2e/run_parallel.py)
together() {
  python3 website/e2e/run_parallel.py "$TMPD" "$@" &
  PAR_PID=$!
  rc=0
  wait "$PAR_PID" || rc=$?
  PAR_PID=""
  return "$rc"
}

cd "$ROOT_DIR"

"$PIONC" fmt --check \
  website/src/main.pion \
  website/src/site_test.pion \
  website/app/src/*.pion \
  website/phone_demo/src/main.pion \
  website/phone_demo/src/phone_demo_test.pion
step "fmt"

# The app's wasm32 build (the longest step), the site's bundler, the three packages' tests and the two audits, at once
# (pionc's CAS takes writers at once: CI's jobs share one already). The audits' JSON is shown only when one fails; the
# app build's is read below.
# (the whole repository's audit, website/ included, is CI's linux-x86_64 job's; not run twice)
together \
  app_build sh -c 'PIONC="$1" exec python3 scripts/invar web build --pkg website/app --out "$2/app" --json > "$2/app_build.json"' sh "$PIONC" "$TMPD" :: \
  site_bundler "$PIONC" build website -o "$TMPD/invar_site" :: \
  test_site "$PIONC" test website :: \
  test_app "$PIONC" test website/app :: \
  test_phone sh -c '"$1" check website/phone_demo && "$1" test website/phone_demo' sh "$PIONC" :: \
  audit_app sh -c 'out=$(PIONC="$1" python3 scripts/invar audit --json --require-reactive website/app) || { printf "%s\n" "$out"; exit 1; }' sh "$PIONC" :: \
  audit_phone sh -c 'out=$(PIONC="$1" python3 scripts/invar audit --json --require-reactive website/phone_demo) || { printf "%s\n" "$out"; exit 1; }' sh "$PIONC" || {
  [ ! -s "$TMPD/app_build.json" ] || { echo "== app_build.json" >&2; cat "$TMPD/app_build.json" >&2; }
  exit 1
}
step "unit tests (bundler, app, phone_demo), audits, the bundler and app wasm32 ($(python3 -c 'import json,sys; d=json.load(open(sys.argv[1])); print(d["raw_bytes"], "B raw,", d.get("brotli_bytes") or d["gzip_bytes"], "B compressed, js minified:", d["js_minify_ran"])' "$TMPD/app_build.json"))"

# 1. Without the app, only --shell-only builds
if (cd "$TMPD" && "$TMPD/invar_site" "$TMPD/should_fail" --src "$ROOT_DIR/website") >/dev/null 2>&1; then
  echo "FAIL: invar_site unexpectedly succeeded without --app-dir / --wasm" >&2
  exit 1
fi
if (cd "$TMPD" && "$TMPD/invar_site" "$TMPD/should_fail2" --wasm "$TMPD/does_not_exist.wasm" --src "$ROOT_DIR/website") >/dev/null 2>&1; then
  echo "FAIL: invar_site unexpectedly succeeded with a missing --wasm" >&2
  exit 1
fi
(cd "$TMPD" && "$TMPD/invar_site" "$TMPD/dist_shell" --shell-only --src "$ROOT_DIR/website") >/dev/null
for f in index.html _headers _redirects .nojekyll LICENSE NOTICE THIRD_PARTY_NOTICES.md LICENSES/OFL-1.1.txt LICENSES/Apache-2.0.txt; do
  if [ ! -f "$TMPD/dist_shell/$f" ]; then
    echo "FAIL: --shell-only missing $f" >&2
    exit 1
  fi
done
if ls "$TMPD/dist_shell/assets/" | grep -q '\.wasm$'; then
  echo "FAIL: --shell-only must not emit the app's wasm" >&2
  exit 1
fi

# 2. The Studio (packages/lg_web) for the slider check and the site's ./studio/. INVAR_E2E_LG_WEB_WASM names an
# lg_web.wasm built already (CI: the web check's), INVAR_E2E_WAIT_FILE a file holding its build's exit status once it
# is written; else it is built here.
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
step "lg_web"

# 3. The site, bundled from the app's build and the Studio, from outside the repository (--src resolves the licences)
(cd "$TMPD" && "$TMPD/invar_site" "$TMPD/dist" --app-dir "$TMPD/app" --studio-dir "$TMPD/lg_web" --pion-url https://pion.run --src "$ROOT_DIR/website") >/dev/null
node website/check_page.mjs "$TMPD/dist" website

# 4. In a browser: the page starts, draws, asks for no bento media on its first screen, fetches and plays as it nears
# (its two halves, each in a browser of its own), and 5. on a touch screen beside a mouse, `lg::Slider` answers each
# pointer's event by the hand it came from (the web host's @hostapi.event_finger) in the Liquid Glass Studio: all three
# at once.
together \
  site_a node website/e2e/check_site.mjs "$TMPD/dist" a :: \
  site_b node website/e2e/check_site.mjs "$TMPD/dist" b :: \
  slider_hand node website/e2e/slider_hand.mjs "$TMPD/lg_web"
step "site in a browser, slider hands"

echo "PASS: invar website (pure-Invar app + bundler + phone_demo tests, audits, page checks and browser E2E)"
