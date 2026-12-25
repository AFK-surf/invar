#!/usr/bin/env sh
# End-to-end verification of the official website: the Invar app it is (`website/app`, pure Pion to wasm32 + WebGL2),
# its static bundler (`website/src`), the `website/phone_demo` Apple UI gates, the built page's static checks, the page
# in a browser, `lg::Slider`'s finger / mouse input in the Studio, and whose the right click's menu is (the app's or the
# browser's: `scripts/web_menu_probe`).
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

# Pipelined DAG inside a single `together` supervisor (process-group fail-fast + signal cleanup):
# - Browser critical path (high priority, no nice):
#     T=0: `site_bundler` and `lg_web` (waits on INVAR_E2E_WAIT_FILE if set, else builds lg_web)
#     on `site_bundler`: `shell_check` (--shell-only positive & negative checks)
#     on `lg_web`: `app_build` (reuses view+ui+lg wasm32 CAS entries populated by lg_web, avoiding duplicate 4-core builds)
#                  and `slider_hand` (lg::Slider touch/mouse E2E in Studio, in parallel with `app_build`)
#     on `app_build`: `menu_probe` (a small app of `ui`'s wasm32 CAS entries), then `menu_host` (the right click's menu)
#     on `app_build,site_bundler,lg_web`: `bundle_page` (dist bundle + check_page.mjs)
#     on `bundle_page`: balanced hero_open, players and phone_rm checks (a and b on smaller pools); listed before `menu_host`
#                       so they take browser slots ahead of the short right-click probe once ready (keeping `slider_hand` early)
# - Off-critical-path unit tests & static audits (nice -n 5, two at a time on a four-core runner):
#     `test_site`, `test_app`, `test_phone`, `audit_web` (single consolidated reactive audit for website/app + website/phone_demo)
# (pionc's CAS takes writers at once: CI's jobs share one already; the whole repository's audit runs in linux-x86_64.)
# Run the shader-wait + desktop/language check on one load alongside players and phone/reduced-motion
# on four-core Linux, dropping one full 1440x900 English load with the same assertions.
browser_slots=2
if [ "$(uname -s)" = Linux ] && command -v nproc >/dev/null; then
  if [ "$(nproc)" -ge 4 ]; then browser_slots=3; else browser_slots=1; fi
fi
if [ "$browser_slots" -eq 3 ]; then
  set -- \
    browser/hero_open@bundle_page node website/e2e/check_site.mjs "$TMPD/dist" hero_open :: \
    browser/players@bundle_page node website/e2e/check_site.mjs "$TMPD/dist" players :: \
    browser/phone_rm@bundle_page node website/e2e/check_site.mjs "$TMPD/dist" phone_rm
else
  set -- \
    browser/site_a@bundle_page node website/e2e/check_site.mjs "$TMPD/dist" a :: \
    browser/site_b@bundle_page node website/e2e/check_site.mjs "$TMPD/dist" b
fi
together --pool browser="$browser_slots" --pool background=2 \
  app_build@lg_web sh -c 'PIONC="$1" python3 scripts/invar web build --pkg website/app --out "$2/app" --json > "$2/app_build.json" || { [ ! -s "$2/app_build.json" ] || { echo "== app_build.json" >&2; cat "$2/app_build.json" >&2; }; exit 1; }' sh "$PIONC" "$TMPD" :: \
  site_bundler "$PIONC" build website -o "$TMPD/invar_site" :: \
  lg_web sh -c '
    set -eu
    PIONC="$1"; TMPD="$2"
    if [ -n "${INVAR_E2E_LG_WEB_WASM:-}" ]; then
      if [ -n "${INVAR_E2E_WAIT_FILE:-}" ]; then
        WAIT_END=$(( $(date +%s) + 150 ))
        while [ ! -f "$INVAR_E2E_WAIT_FILE" ] && [ "$(date +%s)" -lt "$WAIT_END" ]; do sleep 0.2; done
        if [ ! -f "$INVAR_E2E_WAIT_FILE" ] || [ "$(tr -d "[:space:]" < "$INVAR_E2E_WAIT_FILE")" != "0" ]; then
          echo "FAIL: the lg_web.wasm build waited for ($INVAR_E2E_WAIT_FILE) did not finish cleanly" >&2
          exit 1
        fi
      fi
      PIONC="$PIONC" python3 scripts/invar web build --pkg packages/lg_web --prebuilt-wasm "$INVAR_E2E_LG_WEB_WASM" --out "$TMPD/lg_web" >/dev/null
    else
      PIONC="$PIONC" python3 scripts/invar web build --pkg packages/lg_web --out "$TMPD/lg_web" >/dev/null
    fi
  ' sh "$PIONC" "$TMPD" :: \
  shell_check@site_bundler sh -c '
    set -eu
    TMPD="$1"; ROOT_DIR="$2"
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
    if ls "$TMPD/dist_shell/assets/" | grep -q "\.wasm$"; then
      echo "FAIL: --shell-only must not emit the app'\''s wasm" >&2
      exit 1
    fi
  ' sh "$TMPD" "$ROOT_DIR" :: \
  browser/slider_hand@lg_web node website/e2e/slider_hand.mjs "$TMPD/lg_web" :: \
  menu_probe@app_build sh -c 'PIONC="$1" python3 scripts/invar web build --pkg scripts/web_menu_probe --out "$2/menu_probe" --json >/dev/null' sh "$PIONC" "$TMPD" :: \
  "$@" :: \
  browser/menu_host@menu_probe node website/e2e/menu_host.mjs "$TMPD/menu_probe" :: \
  browser/ime_host@menu_probe node website/e2e/ime_host.mjs "$TMPD/menu_probe" :: \
  bundle_page@app_build,site_bundler,lg_web sh -c '
    set -eu
    TMPD="$1"; ROOT_DIR="$2"
    python3 -c '\''import json,sys; d=json.load(open(sys.argv[1])); print("app wasm32:", d["raw_bytes"], "B raw,", d.get("brotli_bytes") or d["gzip_bytes"], "B compressed, js minified:", d["js_minify_ran"])'\'' "$TMPD/app_build.json"
    (cd "$TMPD" && "$TMPD/invar_site" "$TMPD/dist" --app-dir "$TMPD/app" --studio-dir "$TMPD/lg_web" --pion-url https://pion.run --src "$ROOT_DIR/website") >/dev/null
    node website/check_page.mjs "$TMPD/dist" website
  ' sh "$TMPD" "$ROOT_DIR" :: \
  background/test_site nice -n 5 "$PIONC" test website :: \
  background/test_app nice -n 5 "$PIONC" test website/app :: \
  background/test_phone nice -n 5 "$PIONC" test website/phone_demo :: \
  background/audit_web nice -n 5 sh -c '
    set -eu
    PIONC="$1"; TMPD="$2"; ROOT_DIR="$3"
    WS="$TMPD/audit_ws"
    mkdir -p "$WS/website"
    ln -s "$ROOT_DIR/packages" "$WS/packages"
    cp -R "$ROOT_DIR/website/app" "$WS/website/app"
    cp -R "$ROOT_DIR/website/phone_demo" "$WS/website/phone_demo"
    printf "[workspace]\nmembers = [\"website/app\", \"website/phone_demo\"]\n" > "$WS/pion.toml"
    [ ! -f "$ROOT_DIR/pion.lock" ] || cp "$ROOT_DIR/pion.lock" "$WS/pion.lock"
    out=$(PIONC="$PIONC" python3 scripts/invar audit --json --require-reactive "$WS") || { printf "%s\n" "$out"; exit 1; }
    python3 -c "import json,sys; d=json.loads(sys.argv[1]); ra=d.get(\"reactive_audit\",{}); assert d.get(\"ok\") and ra.get(\"ran\") and ra.get(\"closures_checked\",0) >= 500, d" "$out"
    for pkg in website/app website/phone_demo; do
      pout=$(PIONC="$PIONC" python3 scripts/invar audit --json --no-reactive "$pkg") || { printf "%s\n" "$pout"; exit 1; }
      python3 -c "import json,sys; d=json.loads(sys.argv[1]); assert d.get(\"ok\") and d.get(\"error_count\") == 0 and d.get(\"warning_count\") == 0, d" "$pout"
    done
  ' sh "$PIONC" "$TMPD" "$ROOT_DIR"
step "pipeline (builds, page checks, browser E2E, unit tests & audits)"

echo "PASS: invar website (pure-Invar app + bundler + phone_demo tests, audits, page checks and browser E2E)"
