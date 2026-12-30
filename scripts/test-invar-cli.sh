#!/usr/bin/env bash
# End-to-end regression test suite for the unified `invar` CLI (`scripts/invar`) and `scripts/install.sh`.
#
# Usage:
#   bash scripts/test-invar-cli.sh                              # full suite
#   bash scripts/test-invar-cli.sh --only-ws-test-json <path>   # only validate a saved `invar test --json`
#   bash scripts/test-invar-cli.sh --only-macos-native          # only macOS-native CLI tests (scaffolds equal their templates + Metal invar shot)
#   bash scripts/test-invar-cli.sh --only-web                   # only the wasm32 steps (7, 8, 8b, 8c)
#   bash scripts/test-invar-cli.sh --skip-web                   # every step but the wasm32 ones
#   bash scripts/test-invar-cli.sh [mode] --plan                # print the steps that mode runs, run nothing
#
# --only-web and --skip-web split the suite by what it builds, for CI jobs that each own one side;
# scripts/ci-check-placement.py reads --plan for every invocation in the workflows and fails unless
# each wasm32 step runs in exactly one job.
#
# INVAR_CLI_TEST_SKIP_WS_TEST_JSON=1 skips the workspace `invar test --json` validation in step 5b so a
# caller can run the suite alongside its own workspace test run and validate that run's JSON afterwards
# with --only-ws-test-json (default 0: step 5b validates it as before).
set -euo pipefail
unset PYTHONOPTIMIZE

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
INVAR="$ROOT/scripts/invar"

assert_py() {
  local code="$1"
  shift
  python3 -B -c "$code" "$@"
}

# The CLI branches can wait concurrently. Poll in one process per pending
# sentinel instead of forking a new sleep every 100 ms. Callers still decide
# whether a timeout or a producer's non-zero status is fatal.
poll_sentinel() {
  local file="$1" strict="${2:-0}"
  if [ "$strict" = 1 ]; then
    [ ! -s "$file" ] || return 0
  else
    [ ! -f "$file" ] || return 0
  fi
  python3 -IS - "$file" "$strict" <<'PY'
import os, sys, time

path, strict = sys.argv[1:]
deadline = time.monotonic() + 150
while time.monotonic() < deadline:
    try:
        ready = os.path.getsize(path) > 0 if strict == "1" else os.path.isfile(path)
        if ready:
            break
    except OSError:
        pass
    time.sleep(0.1)
PY
}

# Optional CAS readiness sentinel (used by CI so workspace native compiles in steps 5, 5b & 11 reuse
# ws-test's warm PION_CACHE_DIR instead of racing to cold-compile packages/ui/lg/film/host).
# In CI, ws-test's EXIT trap guarantees touching the sentinel on pass or fail; the 150s
# wall-clock cap is a standalone fail-open bound so a misconfigured sentinel cannot hang.
wait_native_cas() {
  local sentinel="${INVAR_CLI_WAIT_NATIVE_CAS_FILE:-}"
  if [ -z "$sentinel" ]; then
    return 0
  fi
  local start="$SECONDS"
  poll_sentinel "$sentinel"
  if [ "${1:-}" != "quiet" ] && [ -n "${RUNNER_TEMP:-}" ]; then
    echo "cli-wait-cas $((SECONDS - start))s rc=0" >> "$RUNNER_TEMP/timings.txt" || true
  fi
}

# Optional pure-CAS readiness sentinel for Stage 0 pure packages (color, damage, halt) that have zero
# apt/native dependencies. Falls back to INVAR_CLI_WAIT_NATIVE_CAS_FILE when unset.
wait_pure_cas() {
  local sentinel="${INVAR_CLI_WAIT_PURE_CAS_FILE:-${INVAR_CLI_WAIT_NATIVE_CAS_FILE:-}}"
  if [ -z "$sentinel" ]; then
    return 0
  fi
  local start="$SECONDS"
  poll_sentinel "$sentinel"
  if [ "${1:-}" != "quiet" ] && [ -n "${RUNNER_TEMP:-}" ]; then
    echo "cli-wait-pure-cas $((SECONDS - start))s rc=0" >> "$RUNNER_TEMP/timings.txt" || true
  fi
}

wait_ready_file() {
  local sentinel="$1"
  local timing_name="$2"
  local label="$3"
  local strict="${4:-0}"
  if [ -z "$sentinel" ]; then
    return 0
  fi
  local w_start="$SECONDS"
  poll_sentinel "$sentinel" "$strict"
  local w_elapsed=$((SECONDS - w_start))
  if [ ! -f "$sentinel" ]; then
    if [ "$strict" = "1" ]; then
      if [ -n "${RUNNER_TEMP:-}" ]; then
        echo "$timing_name ${w_elapsed}s rc=1" >> "$RUNNER_TEMP/timings.txt" || true
      fi
      echo "FAIL: timed out waiting for $label sentinel ($sentinel)" >&2
      exit 1
    fi
    if [ -n "${RUNNER_TEMP:-}" ]; then
      echo "$timing_name ${w_elapsed}s rc=0" >> "$RUNNER_TEMP/timings.txt" || true
    fi
    return 0
  fi
  local w_rc=""
  local read_ok=1
  w_rc="$(tr -d '[:space:]' < "$sentinel")" || read_ok=0
  if [ "$strict" = "1" ]; then
    if [ "$read_ok" != "1" ] || [ -z "$w_rc" ]; then
      if [ -n "${RUNNER_TEMP:-}" ]; then
        echo "$timing_name ${w_elapsed}s rc=1" >> "$RUNNER_TEMP/timings.txt" || true
      fi
      echo "FAIL: unreadable or empty $label sentinel ($sentinel)" >&2
      exit 1
    fi
    if [ "$w_rc" != "0" ]; then
      local t_rc=1
      case "$w_rc" in
        ''|*[!0-9]*|0*) t_rc=1 ;;
        *) t_rc="$w_rc" ;;
      esac
      if [ -n "${RUNNER_TEMP:-}" ]; then
        echo "$timing_name ${w_elapsed}s rc=$t_rc" >> "$RUNNER_TEMP/timings.txt" || true
      fi
      echo "FAIL: precomputed $label failed (rc=$w_rc); aborting" >&2
      exit 1
    fi
    if [ -n "${RUNNER_TEMP:-}" ]; then
      echo "$timing_name ${w_elapsed}s rc=0" >> "$RUNNER_TEMP/timings.txt" || true
    fi
    return 0
  fi
  if [ -n "${RUNNER_TEMP:-}" ]; then
    echo "$timing_name ${w_elapsed}s rc=0" >> "$RUNNER_TEMP/timings.txt" || true
  fi
  if [ "$read_ok" = "1" ] && [ -n "$w_rc" ] && [ "$w_rc" != "0" ]; then
    echo "FAIL: precomputed $label failed (rc=$w_rc); skipping duplicate run" >&2
    exit 1
  fi
}

check_ws_test_json() {
  assert_py "
import json, sys
d = json.loads(sys.argv[1])
assert d['ok'] is True and d['total_failed'] == 0 and len(d['packages']) >= 40, f'workspace test failed: {d}'
zero_pkgs = [p['pkg'] for p in d['packages'] if p['passed'] <= 0]
assert not zero_pkgs, f'workspace test package name mapping mismatch (0 passed): {zero_pkgs}'
print('OK: workspace test (%d packages, %d passed, %d ms)' % (len(d['packages']), d['total_passed'], d['elapsed_ms']))
" "$1"
}

ONLY_MACOS_NATIVE=0
# all | web (steps 7, 8, 8b, 8c: the ones that build wasm32) | rest (every other step)
CLI_PART=all
PLAN=0
if [ "${1:-}" = "--only-ws-test-json" ]; then
  if [ "$#" -ne 2 ] || [ ! -f "$2" ]; then
    echo "usage: $0 --only-ws-test-json <existing ws_test.json>" >&2
    exit 2
  fi
  check_ws_test_json "$(cat -- "$2")"
  exit 0
fi
for arg in "$@"; do
  case "$arg" in
    --only-macos-native) ONLY_MACOS_NATIVE=1 ;;
    --only-web) [ "$CLI_PART" = all ] || { echo "$0: --only-web and --skip-web exclude each other" >&2; exit 2; }; CLI_PART=web ;;
    --skip-web) [ "$CLI_PART" = all ] || { echo "$0: --only-web and --skip-web exclude each other" >&2; exit 2; }; CLI_PART=rest ;;
    --plan) PLAN=1 ;;
    *)
      echo "usage: $0 [--only-ws-test-json <path> | --only-macos-native | --only-web | --skip-web] [--plan]" >&2
      exit 2
      ;;
  esac
done
if [ "$ONLY_MACOS_NATIVE" -eq 1 ] && [ "$CLI_PART" != all ]; then
  echo "$0: --only-macos-native takes neither --only-web nor --skip-web" >&2
  exit 2
fi
# Whether this run takes the web part (steps 7-8c) or the rest: the one switch the groups below are gated on,
# and what --plan reports.
cli_runs() {
  [ "$ONLY_MACOS_NATIVE" -eq 0 ] && { [ "$CLI_PART" = all ] || [ "$CLI_PART" = "$1" ]; }
}
if [ "$PLAN" -eq 1 ]; then
  STEPS=()
  if [ "$ONLY_MACOS_NATIVE" -eq 1 ]; then STEPS+=(6-macos 11); fi
  if cli_runs rest; then STEPS+=(1 2 3 4 5 5b 6 9 10 11 12 13); fi
  if cli_runs web; then STEPS+=(7 8 8b 8c); fi
  echo "${STEPS[*]}"
  exit 0
fi

if [ -n "${INVAR_CLI_TEST_TMP_DIR:-}" ]; then
  assert_py '
import os, sys
raw, root = sys.argv[1], sys.argv[2]
cand = os.path.realpath(os.path.abspath(raw))
home = os.path.realpath(os.path.expanduser("~")) if os.environ.get("HOME") else ""
cwd = os.path.realpath(os.getcwd())
root_real = os.path.realpath(root)

def is_same_or_ancestor(a, b):
    if not a or not b:
        return False
    try:
        return os.path.commonpath([a, b]) == a
    except ValueError:
        return False

if cand == os.path.sep or raw in (".", "..") or is_same_or_ancestor(cand, home) or is_same_or_ancestor(cand, root_real) or is_same_or_ancestor(cand, cwd) or is_same_or_ancestor(root_real, cand):
    sys.stderr.write(f"FAIL: unsafe INVAR_CLI_TEST_TMP_DIR={raw} (resolved={cand})\n")
    sys.exit(2)
' "$INVAR_CLI_TEST_TMP_DIR" "$ROOT"
  rm -rf "$INVAR_CLI_TEST_TMP_DIR"
  mkdir -p "$INVAR_CLI_TEST_TMP_DIR"
  TMP="$INVAR_CLI_TEST_TMP_DIR"
else
  TMP="$(mktemp -d "${TMPDIR:-/tmp}/invar_cli_test.XXXXXX")"
fi
trap 'rm -rf "$TMP"' EXIT

# Python compiles a script it is given afresh on every start, which for scripts/invar is most of the start, and
# this suite starts it dozens of times. INVAR_RUN runs that same file as the same `__main__`, only from bytecode Python
# keeps under $TMP (checked against the source's time and size each time); loaded as a module it is that module.
# INVAR_RUN_AS=<a copy of the file> runs it as that copy would run. Steps 1 and 10 start scripts/invar itself.
export INVAR_RUN="$TMP/invar_run/invar"
mkdir -p "$TMP/invar_run"
cat > "$INVAR_RUN" <<PY
#!/usr/bin/env python3
import importlib.machinery, os, sys
kept, sys.pycache_prefix = sys.pycache_prefix, r"""$TMP/pycache"""
code = importlib.machinery.SourceFileLoader("__main__", r"""$INVAR""").get_code("__main__")
sys.pycache_prefix = kept
__file__ = os.environ.pop("INVAR_RUN_AS", r"""$INVAR""")
if __name__ == "__main__":
    sys.argv[0], sys.path[0] = __file__, os.path.dirname(__file__)
exec(code)
PY
chmod +x "$INVAR_RUN"
"$INVAR_RUN" --help > /dev/null  # compile once, before the parallel groups start

run_step6_jsx_new() {
  local jsx_dir="$1"
  local new_jsx
  new_jsx="$("$INVAR_RUN" new --template jsx-app --json "$jsx_dir")"
  assert_py "
import json, sys
d = json.loads(sys.argv[1])
assert d['ok'] is True and d['template'] == 'jsx-app', f'new jsx-app failed: {d}'
print('OK: new jsx-app (%d files)' % len(d['files']))
" "$new_jsx"
}

run_step6_jsx_test() {
  local jsx_dir="$1"
  local jsx_tst
  # Scaffolded my_jsx_app lives outside invar's workspace members, so pionc assigns a distinct
  # anchor_root and cannot reuse ws-test's CAS entries. Run at nice +10 without waiting on
  # native_cas.ready so ws-test keeps priority while my_jsx_app overlaps ws-test's serial tail
  # (and hits its own CAS across runs when INVAR_CLI_TEST_TMP_DIR is fixed).
  jsx_tst="$(nice -n 10 "$INVAR_RUN" test --pkg "$jsx_dir" --json)"
  assert_py "
import json, sys
d = json.loads(sys.argv[1])
assert d['ok'] is True and d['total_passed'] >= 1, f'jsx-app test failed: {d}'
print('OK: jsx-app test (%d passed)' % d['total_passed'])
" "$jsx_tst"
}

# A scaffolded app's src/* is copied from a workspace member under examples/templates/, which ws-test builds and tests
# on every run (and on Linux too), sharing the workspace's CAS. Building and testing the scaffold itself here compiled
# the whole ui/lg/host stack a second time under other CAS keys (it sits outside the workspace), 72-100s beside ws-test
# on a deep change. Instead this asserts that the scaffold is that member: the same src/* byte for byte, and a
# pion.toml that differs from the member's only in [package].name and the dependencies' paths.
run_step6_scaffold_matches_template() {
  local app_dir="$1" tdir="$2"
  python3 -B - "$app_dir" "$ROOT/examples/templates/$tdir" <<'PYEOF'
import os, re, sys

app, member = sys.argv[1], sys.argv[2]

def files_under(root, sub):
    out = {}
    for d, _, names in os.walk(os.path.join(root, sub)):
        for n in names:
            p = os.path.join(d, n)
            with open(p, "rb") as f:
                out[os.path.relpath(p, root)] = f.read()
    return out

a_src, m_src = files_under(app, "src"), files_under(member, "src")
assert sorted(a_src) == sorted(m_src), f"src files differ: scaffold {sorted(a_src)}, template {sorted(m_src)}"
for rel in sorted(a_src):
    assert a_src[rel] == m_src[rel], f"{rel} differs from examples/templates/{os.path.basename(member)}/{rel}"

def parse_toml(path):
    """Sections -> keys -> values, for what these manifests use (strings, arrays, inline tables); fails on the rest."""
    lines = []
    with open(path, encoding="utf-8") as f:
        for ln in f.read().splitlines():
            lines.append(re.sub(r'#(?=(?:[^"]*"[^"]*")*[^"]*$).*', "", ln))
    out, sec, i = {}, None, 0
    while i < len(lines):
        ln = lines[i].strip()
        i += 1
        if not ln:
            continue
        m = re.fullmatch(r"\[([^\]]+)\]", ln)
        if m:
            sec = m.group(1).strip()
            assert sec not in out, f"{path}: section [{sec}] twice"
            out[sec] = {}
            continue
        m = re.fullmatch(r"([A-Za-z0-9_.-]+)\s*=\s*(.*)", ln)
        assert m and sec is not None, f"{path}: cannot read line {ln!r}"
        key, val = m.group(1), m.group(2)
        while val.count("[") > val.count("]") or val.count("{") > val.count("}"):
            assert i < len(lines), f"{path}: unterminated value for {key}"
            val += " " + lines[i].strip()
            i += 1
        if val.startswith("{"):
            items = re.findall(r'([A-Za-z0-9_.-]+)\s*=\s*("(?:[^"\\]|\\.)*"|[^,}]+)', val[1:-1])
            val = {k: v.strip() for k, v in items}
        elif val.startswith("["):
            val = re.findall(r'"(?:[^"\\]|\\.)*"|[^,\s\[\]]+', val[1:-1])
        assert key not in out[sec], f"{path}: [{sec}] {key} twice"
        out[sec][key] = val
    return out

a_toml = parse_toml(os.path.join(app, "pion.toml"))
m_toml = parse_toml(os.path.join(member, "pion.toml"))
# What is set aside below must still be right: a name, and dependency paths that lead to packages.
for root, t in ((app, a_toml), (member, m_toml)):
    name = t.get("package", {}).get("name", "").strip('"')
    assert name, f"{root}/pion.toml: no [package].name"
    for dep, spec in t.get("dependencies", {}).items():
        if isinstance(spec, dict) and "path" in spec:
            dep_dir = os.path.normpath(os.path.join(root, spec["path"].strip('"')))
            assert os.path.isfile(os.path.join(dep_dir, "pion.toml")), f"{root}/pion.toml: {dep} path {dep_dir} has no pion.toml"
for t in (a_toml, m_toml):
    t.get("package", {}).pop("name", None)
    for dep in t.get("dependencies", {}).values():
        if isinstance(dep, dict):
            dep.pop("path", None)
assert a_toml == m_toml, f"pion.toml differs beyond the name and paths:\n  scaffold {a_toml}\n  template {m_toml}"
print("OK: scaffold equals examples/templates/%s (%d src files; pion.toml equal but for the name and paths)"
      % (os.path.basename(member), len(a_src)))
PYEOF
}

run_step11_shot() {
  echo "=== 11. invar shot (--list, fresh output tracking, unknown preset rejection, scale override) ==="
  wait_ready_file "${INVAR_CLI_WAIT_APT_FILE:-}" "cli-wait-apt" "apt" 1
  (
    set -euo pipefail
    # lg_shots belongs to the workspace whose CAS is warming.
    wait_native_cas
    local shot_bin="$TMP/lg_shots_bin"
    local shot_list
    shot_list="$("$INVAR_RUN" shot --list --out-bin "$shot_bin" --json)"
    assert_py "
import json, sys
d = json.loads(sys.argv[1])
assert d['ok'] is True and 'ios27-parity' in d['output'], f'shot --list failed: {d}'
print('OK: invar shot --list (build %d ms)' % d['build_ms'])
" "$shot_list"

    local shot_dir="$TMP/shots"
    mkdir -p "$shot_dir"
    # Place a stale PNG in shot_dir and verify unknown --only fails and never reports stale PNG as fresh
    python3 - "$shot_dir/stale_old.png" <<'PYEOF'
import struct, sys, zlib
def chunk(ct, body):
    crc = zlib.crc32(body, zlib.crc32(ct)) & 0xFFFFFFFF
    return struct.pack(">I", len(body)) + ct + body + struct.pack(">I", crc)
data = b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", 1, 1, 8, 6, 0, 0, 0)) + chunk(b"IDAT", zlib.compress(b"\x00\x00\x00\x00\xff")) + chunk(b"IEND", b"")
with open(sys.argv[1], "wb") as f:
    f.write(data)
PYEOF
    local bogus_rc=0
    local bogus_json
    bogus_json="$("$INVAR_RUN" shot --only __no_such_preset__ --out "$shot_dir" --prebuilt-bin "$shot_bin" --json)" || bogus_rc=$?
    if [ "$bogus_rc" -eq 0 ]; then
      echo "FAIL: invar shot --only __no_such_preset__ must exit non-zero" >&2
      exit 1
    fi
    assert_py "
import json, sys
d = json.loads(sys.argv[1])
assert d['ok'] is False and d['pngs'] == [] and d['mp4s'] == [], f'stale PNG leaked on failure: {d}'
print('OK: unknown preset rejected cleanly without leaking stale PNG')
" "$bogus_json"

    # Render the first frame at the requested logical size and scale.
    local shot_ok
    shot_ok="$(INVAR_LG_AT=0 "$INVAR_RUN" shot --only ios27-parity-light --scale 1 --w 195 --h 422 --out "$shot_dir" --prebuilt-bin "$shot_bin" --json)"
    assert_py "
import json, os, runpy, sys
d = json.loads(sys.argv[1])
assert d['ok'] is True, f'ios27-parity-light shot failed: {d}'
assert len(d['pngs']) == 1 and d['mp4s'] == [], f'unexpected shot outputs: {d}'
p = d['pngs'][0]
assert os.path.basename(p['file']) == 'ios27-parity-light.png', f'wrong file: {p}'
assert p['width'] == 195 and p['height'] == 422, f'scale=1 / size override failed: {p}'
w, h, rgba = runpy.run_path(sys.argv[2])['decode_png_rgba'](p['file'])
assert (w, h) == (195, 422) and any(min(ch) < max(ch) for ch in (rgba[i::4] for i in range(3))), 'expected rendered scene pixels'
print('OK: invar shot fresh output + scale=1 and size override (%dx%d, build %d ms, run %d ms)' % (p['width'], p['height'], d['build_ms'], d['run_ms']))
" "$shot_ok" "$INVAR_RUN"

    # Relative --prebuilt-bin from a different cwd must resolve against caller cwd, and combining --prebuilt-bin + --out-bin must fail.
    local shot_rel
    shot_rel="$(cd "$TMP" && "$INVAR_RUN" shot --list --prebuilt-bin ./lg_shots_bin --json)"
    assert_py "
import json, sys
d = json.loads(sys.argv[1])
assert d['ok'] is True and d['build_ms'] == 0 and 'ios27-parity' in d['output'], f'relative prebuilt-bin failed: {d}'
print('OK: invar shot relative --prebuilt-bin works across cwd')
" "$shot_rel"
    if "$INVAR_RUN" shot --list --prebuilt-bin "$shot_bin" --out-bin "$TMP/conflict_bin" --json >/dev/null 2>&1; then
      echo "FAIL: invar shot should reject combining --prebuilt-bin and --out-bin" >&2
      exit 1
    fi
    echo "OK: invar shot rejects --prebuilt-bin + --out-bin combination"
  ) > "$TMP/step11_shots.log" 2>&1 &
  local pid_shots=$!

  (
    set -euo pipefail
    # The external preview package has its own workspace, but its objects (ui, lg, film, host) have the CAS keys of the
    # root workspace's: started at once it compiles what ws-test is compiling too. macos-smoke has it start at once.
    [ "$ONLY_MACOS_NATIVE" -eq 1 ] || wait_native_cas quiet
    python3 "$ROOT/scripts/test-invar-shot-preview.py"
  ) > "$TMP/step11_preview.log" 2>&1 &
  local pid_preview=$!

  local rc_shots=0 rc_preview=0
  wait "$pid_shots" || rc_shots=$?
  wait "$pid_preview" || rc_preview=$?
  cat "$TMP/step11_shots.log" "$TMP/step11_preview.log"
  if [ "$rc_shots" -ne 0 ] || [ "$rc_preview" -ne 0 ]; then
    echo "FAIL: step11 shot sub-tasks failed (shots_rc=$rc_shots, preview_rc=$rc_preview)" >&2
    return 1
  fi
}

if [ "$ONLY_MACOS_NATIVE" -eq 1 ]; then
  (
    set -euo pipefail
    SECONDS=0; trap 'rc=$?; [ -z "${RUNNER_TEMP:-}" ] || echo "cli-mac-step6 ${SECONDS}s rc=$rc" >> "$RUNNER_TEMP/timings.txt"' EXIT
    echo "=== 6 (macOS native). invar new jsx-app / worker-app equal their examples/templates members ==="
    JSX_DIR="$TMP/my_jsx_app"
    run_step6_jsx_new "$JSX_DIR"
    run_step6_scaffold_matches_template "$JSX_DIR" jsx_app
    WORKER_DIR="$TMP/my_worker_app"
    "$INVAR_RUN" new --template worker-app --json "$WORKER_DIR" > /dev/null
    run_step6_scaffold_matches_template "$WORKER_DIR" worker_app
  ) > "$TMP/log_step6_mac.txt" 2>&1 &
  PID_MAC_STEP6=$!

  (
    set -euo pipefail
    SECONDS=0; trap 'rc=$?; [ -z "${RUNNER_TEMP:-}" ] || echo "cli-step11 ${SECONDS}s rc=$rc" >> "$RUNNER_TEMP/timings.txt"' EXIT
    run_step11_shot
  ) > "$TMP/log_step11.txt" 2>&1 &
  PID_MAC_STEP11=$!

  MAC_CLI_FAIL=0
  wait "$PID_MAC_STEP6" || MAC_CLI_FAIL=1
  wait "$PID_MAC_STEP11" || MAC_CLI_FAIL=1
  cat "$TMP/log_step6_mac.txt" "$TMP/log_step11.txt"
  if [ "$MAC_CLI_FAIL" -ne 0 ]; then
    echo "FAIL: one or more macOS-native invar CLI E2E tests failed" >&2
    exit 1
  fi
  echo "=== MACOS-NATIVE INVAR CLI E2E TESTS PASSED! ==="
  exit 0
fi

# Report waited child CPU separately from wall time (including CAS waits).
# These are nested under cli-e2e and must not be added to the job total.
cli_timing() {
  [ -n "${RUNNER_TEMP:-}" ] || return 0
  local file="$TMP/$1.times"
  times > "$file" || return 0
  awk -v name="$1" -v wall="$SECONDS" -v rc="$2" 'NR == 2 {
    for (i = 1; i <= 2; i++) { split($i, a, "m"); cpu += a[1] * 60 + a[2] }
    printf "%s %ds rc=%d child_cpu=%.2fs\n", name, wall, rc, cpu
  }' "$file" >> "$RUNNER_TEMP/timings.txt" || true
}

# Run all independent E2E groups in parallel:
#   1-5b: help/doctor/audit/view-check/halt-test/workspace-sync/multi-pkg/filter
#   6:    jsx-app scaffold + parallel check/test/audit + dependency-free fail propagation
#   7-8b: web-app build + lg_web check + stale-file reconciliation
#   9/10/12: diff, install.sh, compare (three independent parallel subshells)
#   11:   invar shot (--list, unknown preset, ios27-parity-light, prebuilt-bin)
#   13:   invar docs (topics/symbols/search) + invar shot --all against a mock shot binary (no GPU, no pionc)
PID_STEP1_5B=""; PID_STEP6=""; PID_STEP7_8B=""; PID_STEP8C=""; PID_STEP9=""; PID_STEP10=""; PID_STEP11=""; PID_STEP12=""; PID_STEP13=""
if cli_runs rest; then
(
set -euo pipefail
SECONDS=0; trap 'cli_timing cli-step1-5b "$?"' EXIT

(
  set -euo pipefail
  echo "=== 1. invar --help ==="
  "$INVAR" --help >/dev/null
  echo "OK: --help"

  echo "=== 2. invar doctor --json ==="
  DOC_JSON="$("$INVAR_RUN" doctor --json)"
  assert_py "
import json, sys
d = json.loads(sys.argv[1])
assert d['ok'] is True, f'doctor not ok: {d}'
assert d['pionc']['found'] is True
assert d['web']['available'] is True
print('OK: doctor (os=%s, pionc=%s)' % (d['os'], d['pionc']['path']))
" "$DOC_JSON"

  echo "=== 3. invar audit --json ==="
  wait_ready_file "${INVAR_CLI_WAIT_AUDIT_FILE:-}" "cli-wait-audit" "audit"
  if [ -n "${INVAR_CLI_TEST_AUDIT_JSON:-}" ] && [ -f "$INVAR_CLI_TEST_AUDIT_JSON" ]; then
    AUD_JSON="$(cat "$INVAR_CLI_TEST_AUDIT_JSON")"
  else
    AUD_JSON="$("$INVAR_RUN" audit --json)"
  fi
  assert_py "
import json, sys
d = json.loads(sys.argv[1])
assert d['ok'] is True, f'audit failed: {d}'
assert d['error_count'] == 0, f'audit errors: {d}'
m2p = d.get('m2p_artifact_audit', {})
assert m2p.get('ran') is True and m2p.get('packages_checked', 0) >= 40 and m2p.get('violations') == 0, f'm2p_artifact_audit missing: {m2p}'
print('OK: audit (0 errors, %d warnings, %d packages m2p-clean)' % (d['warning_count'], m2p['packages_checked']))
" "$AUD_JSON"

  # 3b-3f (synthetic workspaces). Keep one outer Python driver to avoid extra shell/Python startups
  # while running each audit in a real subprocess so exit codes, stdio, and process isolation match CLI users.
  python3 -B - "$INVAR_RUN" "$ROOT" <<'PY'
import json, os, shutil, subprocess, sys, tempfile

invar_cli, root = sys.argv[1], sys.argv[2]

def run_audit(ws, flags=("--no-reactive", "--json")):
    r = subprocess.run([invar_cli, "audit", *flags, ws], capture_output=True, text=True)
    return r.returncode, json.loads(r.stdout)

def write(path, text):
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, "w", encoding="utf-8") as f:
        f.write(text)

# 3b. Verify _run_m2p_artifact_audit rejects legacy mbt2pion sidecars and provenance headers (incl. BOM/examples/stray headers)
with tempfile.TemporaryDirectory() as td:
    ws = os.path.join(td, "ws")
    os.makedirs(os.path.join(ws, "packages", "pkg_ok", "src"))
    os.makedirs(os.path.join(ws, "packages", "pkg_legacy", "src"))
    os.makedirs(os.path.join(ws, "packages", "mbt_compat", "src"))
    os.makedirs(os.path.join(ws, "examples", "ex_bad", "src"))
    write(os.path.join(ws, "pion.toml"), '[workspace]\nmembers = ["packages/pkg_ok", "packages/pkg_legacy"]\n')
    write(os.path.join(ws, "packages", "pkg_ok", "pion.toml"), '[package]\nname = "pkg_ok"\nversion = "0.1.0"\n')
    write(os.path.join(ws, "packages", "pkg_ok", "src", "lib.pion"), "pub fn ok() -> Int { 1 }\n")
    write(os.path.join(ws, "packages", "pkg_legacy", "pion.toml"), '[package]\nname = "pkg_legacy"\nversion = "0.1.0"\n[dependencies]\nmbt_compat = { path = "../mbt_compat" }\n')
    write(os.path.join(ws, "packages", "pkg_legacy", "src", "lib.pion"), '\ufeff\n// GENERATED BY mbt2pion — DO NOT HAND-EDIT\nimport "mbt_compat"\npub fn old() -> Int { 2 }\n')
    write(os.path.join(ws, "packages", "pkg_legacy", "src", "mbt2pion_abi.json"), "{}\n")
    write(os.path.join(ws, "examples", "ex_bad", "pion.toml"), '[package]\nname = "mbt_compat"\nversion = "0.1.0"\n')
    write(os.path.join(ws, "examples", "ex_bad", "src", "main.pion"), "// abi-sha256: 0123456789abcdef\npub fn main() -> Unit { () }\n")

    rc, d = run_audit(ws, ("--json", "--no-reactive"))
    e011 = [x for x in d["diagnostics"] if x["code"] == "INVAR_E011_FORBIDDEN_M2P_ARTIFACT"]
    assert rc != 0 and len(e011) == 7, f"expected 7 INVAR_E011 violations, got rc={rc}: {e011}"
    assert d["m2p_artifact_audit"] == {"ran": True, "packages_checked": 2, "violations": 7}, f"unexpected report: {d['m2p_artifact_audit']}"
print("OK: m2p artifact audit forbids legacy mbt2pion sidecars, headers, and mbt_compat")

# 3b2. Verify _run_m2p_artifact_audit rejects machine-translation residue in packages/ sources
#      (`__mbt_*` identifiers, `// origin: *.mbt` / transpiler line-span provenance, `.mbt` file references,
#      `mbt2pion` mentions, `INVAR-EXT` markers; native and shader sources such as `.c`/`.sl` included)
#      while keeping clean code, third-party provenance and non-package trees untouched.
with tempfile.TemporaryDirectory() as td:
    ws = os.path.join(td, "ws")
    write(os.path.join(ws, "pion.toml"), '[workspace]\nmembers = ["packages/pkg_ok", "packages/pkg_res"]\n')
    write(os.path.join(ws, "packages", "pkg_ok", "pion.toml"), '[package]\nname = "pkg_ok"\nversion = "0.1.0"\n')
    # Negative controls: descriptive names that merely contain `__mbt_`/`mbt`, third-party provenance, prose `origin:`.
    write(os.path.join(ws, "packages", "pkg_ok", "src", "lib.pion"),
          "// origin: FreeBSD /usr/src/lib/msun/src/e_logf.c\n"
          "// origin: tree_select.pion:select_all_docs\n"
          "pub fn ok(mbtn : Int) -> Int { let my__mbt_x = mbtn; my__mbt_x }\n"
          "// an interface file (x.mbti) and a name split as \"m\" + \"bt\" are not file references\n"
          "pub fn ext() -> String { \"m\" + \"bt\" }\n")
    write(os.path.join(ws, "packages", "pkg_ok", "native", "ok.c"), "// MBText keeps its pictures\nint ok(void) { return 1; }\n")
    write(os.path.join(ws, "packages", "pkg_ok", "native", "ok.sl"), "// smooth.pion's corners\nfloat ok(float x) { return x; }\n")
    # Outside packages/: not this gate's scope.
    write(os.path.join(ws, "examples", "ex", "src", "main.pion"), "// INVAR-EXT: kept\npub fn main() -> Unit { let __mbt_x = 1; () }\n")
    write(os.path.join(ws, "packages", "pkg_res", "pion.toml"), '[package]\nname = "pkg_res"\nversion = "0.1.0"\n')
    write(os.path.join(ws, "packages", "pkg_res", "src", "lib.pion"),
          "// origin: foo.mbt:1:1:2:2\n"
          "pub fn a(x : Int) -> Int { let __mbt_su_b_1 = x; __mbt_su_b_1 }\n"
          "// origin: foo.pion:12:1:30:4\n"
          "/// INVAR-EXT: kept marker\n"
          "pub fn b() -> Int { 2 }\n"
          "pub fn c() -> Unit { panic(\"assert_eq failed at old_test.mbt:9\") }\n"
          "// kept apart from mbt2pion-generated files\n")
    write(os.path.join(ws, "packages", "pkg_res", "native", "res.c"),
          "// INVAR-EXT: native marker\nint res(void) { int __mbt_c = 0; return __mbt_c; }\n// see host.mbt\n/* mbt2pion */\n")
    write(os.path.join(ws, "packages", "pkg_res", "native", "corner.sl"), "// smooth.mbt's corners\n// INVAR-EXT: shader marker\n")

    rc, d = run_audit(ws, ("--json", "--no-reactive"))
    e011 = [x for x in d["diagnostics"] if x["code"] == "INVAR_E011_FORBIDDEN_M2P_ARTIFACT"]
    got = sorted((x["file"], x["line"]) for x in e011)
    want = [
        ("packages/pkg_res/native/corner.sl", 1),
        ("packages/pkg_res/native/corner.sl", 2),
        ("packages/pkg_res/native/res.c", 1),
        ("packages/pkg_res/native/res.c", 3),
        ("packages/pkg_res/native/res.c", 4),
        ("packages/pkg_res/src/lib.pion", 1),
        ("packages/pkg_res/src/lib.pion", 2),
        ("packages/pkg_res/src/lib.pion", 3),
        ("packages/pkg_res/src/lib.pion", 4),
        ("packages/pkg_res/src/lib.pion", 6),
        ("packages/pkg_res/src/lib.pion", 7),
    ]
    assert rc != 0 and got == want, f"unexpected INVAR_E011 residue diagnostics rc={rc}: {e011}"
    assert d["m2p_artifact_audit"] == {"ran": True, "packages_checked": 2, "violations": 11}, f"unexpected report: {d['m2p_artifact_audit']}"

    # Positive: once the residue is cleaned the same workspace passes.
    write(os.path.join(ws, "packages", "pkg_res", "src", "lib.pion"),
          "pub fn a(x : Int) -> Int { let base = x; base }\n/// kept marker\npub fn b() -> Int { 2 }\n"
          "pub fn c() -> Unit { panic(\"assert_eq failed at old_test.pion:9\") }\n")
    write(os.path.join(ws, "packages", "pkg_res", "native", "res.c"),
          "// native marker\nint res(void) { int __mbt_c = 0; return __mbt_c; }\n// see host.pion\n")
    write(os.path.join(ws, "packages", "pkg_res", "native", "corner.sl"), "// smooth.pion's corners\n// shader marker\n")
    rc, d = run_audit(ws, ("--json", "--no-reactive"))
    e011 = [x for x in d["diagnostics"] if x["code"] == "INVAR_E011_FORBIDDEN_M2P_ARTIFACT"]
    assert rc == 0 and e011 == [] and d["m2p_artifact_audit"]["violations"] == 0, f"clean workspace failed rc={rc}: {e011}"
print("OK: m2p artifact audit forbids __mbt_ identifiers, .mbt origins/references, mbt2pion mentions and INVAR-EXT markers in packages/")

# 3c. Verify INVAR_E012_TEST_ONLY_DEPENDENCY & INVAR_E013_UNUSED_DEPENDENCY audit guards
with tempfile.TemporaryDirectory() as td:
    ws = os.path.join(td, "ws")
    for rel in (
        "packages/dep_a/src", "packages/dep_b/src", "packages/dep_c/src", "packages/dep_d/src",
        "packages/pkg_clean/src", "packages/pkg_bad/src", "packages/pkg_bad/tools",
        "packages/pkg_bad/tests", "packages/pkg_bad_tests_dir/src", "packages/pkg_bad_tests_dir/tests",
        "packages/pkg_test_only/src", "apps/app_glob/src",
    ):
        os.makedirs(os.path.join(ws, rel))

    # Use workspace glob members (including apps/* outside packages/ & examples/)
    write(os.path.join(ws, "pion.toml"), '[ workspace ]\nmembers = ["packages/*", "apps/*"]\n')
    for dep in ("dep_a", "dep_b", "dep_c", "dep_d"):
        write(os.path.join(ws, "packages", dep, "pion.toml"), f'[package]\nname = "{dep}"\nversion = "0.1.0"\n')
        write(os.path.join(ws, "packages", dep, "src", "lib.pion"), "pub fn v() -> Int { 1 }\n")

    # pkg_clean: dep_a used in prod, dep_b in [dev-dependencies] used in tests -> 0 diagnostics
    write(os.path.join(ws, "packages", "pkg_clean", "pion.toml"),
          '[package]\nname = "pkg_clean"\nversion = "0.1.0"\n\n[dependencies]\ndep_a = { path = "../dep_a" }\n\n[dev-dependencies]\ndep_b = { path = "../dep_b" }\n')
    write(os.path.join(ws, "packages", "pkg_clean", "src", "lib.pion"), 'import "dep_a"\npub fn ok() -> Int { dep_a::v() }\n')
    write(os.path.join(ws, "packages", "pkg_clean", "src", "lib_test.pion"), 'import "dep_b"\ntest "t" { let _ = dep_b::v() }\n')

    # pkg_bad:
    # - [ dependencies ] spaced header + dotted key dep_c.path
    # - dep_b only imported in src/foo_test.pion, with standalone-line `import "dep_b"` inside multi-line /* ... */
    #   and inside non-compiled tools/gen.pion (neither may silence E012)
    # - dep_c declared in [dependencies] but only imported by nested sub-package pkg_bad/tests/pion.toml
    #   (nested pion.toml isolation must prevent dep_c from counting as pkg_bad's test import -> E013, not E012)
    # - dep_d declared in [dev-dependencies] but never imported by tests -> E013
    write(os.path.join(ws, "packages", "pkg_bad", "pion.toml"),
          '[package]\nname = "pkg_bad"\nversion = "0.1.0"\n\n[ dependencies ]\ndep_a = { path = "../dep_a" }\ndep_b = { path = "../dep_b" }\ndep_c.path = "../dep_c"\n\n[ dev-dependencies ]\ndep_d = { path = "../dep_d" }\n')
    write(os.path.join(ws, "packages", "pkg_bad", "src", "lib.pion"),
          'import "dep_a"\n/*\nimport "dep_b"\n*/\n'
          'let _ = 1*/*\nimport "dep_b"\n*/2\n'
          'let _ = 1*// import "dep_b"\n'
          'pub fn ok() -> Int { dep_a::v() }\n')
    write(os.path.join(ws, "packages", "pkg_bad", "src", "foo_test.pion"), 'import "dep_b"\ntest "t" { let _ = dep_b::v() }\n')
    write(os.path.join(ws, "packages", "pkg_bad", "tools", "gen.pion"), 'import "dep_b"\n')
    write(os.path.join(ws, "packages", "pkg_bad", "tests", "pion.toml"), '[package]\nname = "nested_tests"\nversion = "0.1.0"\n')
    write(os.path.join(ws, "packages", "pkg_bad", "tests", "sub_test.pion"), 'import "dep_c"\n')

    # pkg_bad_tests_dir:
    # - dep_b imported in tests/integration_test.pion (valid pionc test file -> E012)
    # - dep_c only imported in tests/helper.pion (NOT *_test.pion, ignored by pionc -> E013)
    write(os.path.join(ws, "packages", "pkg_bad_tests_dir", "pion.toml"),
          '[package]\nname = "pkg_bad_tests_dir"\nversion = "0.1.0"\n\n[dependencies]\ndep_b = { path = "../dep_b" }\ndep_c = { path = "../dep_c" }\n')
    write(os.path.join(ws, "packages", "pkg_bad_tests_dir", "src", "lib.pion"), "pub fn ok() -> Int { 1 }\n")
    write(os.path.join(ws, "packages", "pkg_bad_tests_dir", "tests", "integration_test.pion"), 'import "dep_b"\ntest "t" { let _ = dep_b::v() }\n')
    write(os.path.join(ws, "packages", "pkg_bad_tests_dir", "tests", "helper.pion"), 'import "dep_c"\n')

    # pkg_test_only: zero prod files (like standalone parity harness) -> must NOT trigger E012 (dep_b used in tests)
    write(os.path.join(ws, "packages", "pkg_test_only", "pion.toml"),
          '[package]\nname = "pkg_test_only"\nversion = "0.1.0"\n\n[dependencies]\ndep_b = { path = "../dep_b" }\n')
    write(os.path.join(ws, "packages", "pkg_test_only", "src", "parity_test.pion"), 'import "dep_b"\ntest "t" { let _ = dep_b::v() }\n')

    # apps/app_glob: discovered only via workspace glob `apps/*`, declares unused dep_a -> E013
    write(os.path.join(ws, "apps", "app_glob", "pion.toml"),
          '[package]\nname = "app_glob"\nversion = "0.1.0"\n\n[dependencies]\ndep_a = { path = "../../packages/dep_a" }\n')
    write(os.path.join(ws, "apps", "app_glob", "src", "main.pion"), "pub fn main() -> Int { 0 }\n")

    rc, d = run_audit(ws)
    e012 = sorted((x["file"], x["message"]) for x in d["diagnostics"] if x["code"] == "INVAR_E012_TEST_ONLY_DEPENDENCY")
    e013 = sorted((x["file"], x["message"]) for x in d["diagnostics"] if x["code"] == "INVAR_E013_UNUSED_DEPENDENCY")
    assert rc != 0, f"expected audit to fail on E012/E013, got rc={rc}: {d}"
    assert [f for f, _ in e012] == ["packages/pkg_bad/pion.toml", "packages/pkg_bad_tests_dir/pion.toml"], f"unexpected E012: {e012}"
    assert all("`dep_b`" in m for _, m in e012), f"expected dep_b in E012 messages: {e012}"
    e013_pairs = sorted((f, next(k for k in ("dep_a", "dep_b", "dep_c", "dep_d") if f"`{k}`" in m)) for f, m in e013)
    expected_e013 = [
        ("apps/app_glob/pion.toml", "dep_a"),
        ("packages/pkg_bad/pion.toml", "dep_c"),
        ("packages/pkg_bad/pion.toml", "dep_d"),
        ("packages/pkg_bad_tests_dir/pion.toml", "dep_c"),
    ]
    assert e013_pairs == expected_e013, f"unexpected E013: got {e013_pairs}, want {expected_e013} (raw: {e013})"
print("OK: INVAR_E012 & INVAR_E013 audit guards (comment strip, nested pion.toml, pionc file rules, glob members)")

# 3d. Verify INVAR_E014_RELEASE_ELIDED_AUDIT_GATE across packages/{ui,lg,glass}/src
with tempfile.TemporaryDirectory() as td:
    ws = os.path.join(td, "ws")
    for pkg in ("ui", "lg", "glass"):
        os.makedirs(os.path.join(ws, "packages", pkg, "src"))
    write(os.path.join(ws, "packages", "ui", "src", "zz_invar_compat.pion"),
          '// debug_assert(false, "comment ignored")\n'
          '/* debug_assert(false, "block comment ignored") */\n'
          'pub fn s() -> String { "debug_assert(false, string ignored)" }\n'
          'pub fn bad_ui() -> Unit { debug_assert(false, "elided in release") }\n')
    write(os.path.join(ws, "packages", "ui", "src", "ok_test.pion"),
          'test "ok" { debug_assert(true, "allowed in tests") }\n')
    write(os.path.join(ws, "packages", "lg", "src", "audit.pion"),
          'pub fn bad_lg() -> Unit { debug_assert(false, "elided in release") }\n')
    write(os.path.join(ws, "packages", "glass", "src", "clean.pion"),
          'pub fn ok() -> Unit { if false { panic("enforced") } }\n')

    rc, d = run_audit(ws)
    e014 = sorted((x["file"], x["line"]) for x in d["diagnostics"] if x["code"] == "INVAR_E014_RELEASE_ELIDED_AUDIT_GATE")
    expected = [
        ("packages/lg/src/audit.pion", 1),
        ("packages/ui/src/zz_invar_compat.pion", 4),
    ]
    assert rc != 0, f"expected audit to fail on E014, got rc={rc}: {d}"
    assert e014 == expected, f"unexpected E014: got {e014}, want {expected}"
print("OK: INVAR_E014_RELEASE_ELIDED_AUDIT_GATE audit guard (ui/lg/glass non-test scan, comments/strings/tests ignored)")

# 3e. Verify INVAR_E015_TREE_DISPOSE_KEEPS: what a view::Tree keeps that may hold anything let go of by
# Tree::dispose (or a method of a struct of its own it calls), or named kept with why
with tempfile.TemporaryDirectory() as td:
    ws = os.path.join(td, "ws")
    os.makedirs(os.path.join(ws, "packages", "view", "src"))
    write(os.path.join(ws, "packages", "view", "src", "view.pion"),
          "pub struct Tree {\n"                                   # 1
          "  n : Int\n"                                           # 2  numbers: holds nothing
          "  plain : Array[(Int, Plain)]\n"                       # 3  a struct of numbers: holds nothing
          "  priv mut f : Array[() -> Unit] // released\n"        # 4
          "  g : collections::OrderedMap[\n"                      # 5  over two lines, left: reported at 5
          "    Int, (Double) -> Double]\n"                        # 6
          "  inner : Inner\n"                                     # 7  let go of by Inner::let_go, which misses one
          "  whole : Whole\n"                                     # 8  let go of by Whole::let_go, all of it
          "  s : signals::Signal[Int]\n"                          # 9  kept, with why
          "  v : Option[View]\n"                                  # 10 left
          "  e : En\n"                                            # 11 an enum holding a closure: left
          "  a : Ra\n"                                            # 12 types naming each other, one holding a View: left
          "  b : Rb\n"                                            # 13 holding it through the other: left
          "  p : Nested\n"                                        # 14 a payload with brackets in it: left
          "  q : Pairs\n"                                         # 15 bracketed numbers alone: holds nothing
          "}\n"
          "struct Plain {\n  a : Int\n  b : Array[Double]\n}\n"
          "struct Inner {\n  mut a : () -> Unit\n  b : Array[View]\n}\n"
          "struct Whole {\n  mut a : () -> Unit\n}\n"
          "enum En {\n  None\n  Some((Int) -> Int)\n}\n"
          "struct Ra {\n  b : Rb\n  v : View\n}\n"
          "struct Rb {\n  a : Ra\n}\n"
          "enum Nested {\n  Pair((Int, Int), View)\n}\n"
          "enum Pairs {\n  Pair((Int, Int), Double)\n}\n"
          "// kept: s — a signal of its own\n"
          "// kept: gone_field — stale\n"
          "fn Inner::let_go(self : Inner) -> Unit {\n  self.a = fn() { }\n}\n"
          "fn Whole::let_go(self : Whole) -> Unit {\n  self.a = fn() { }\n}\n"
          "fn Tree::helper(self : Tree) -> Unit {\n  self.f.clear()\n}\n"
          "pub fn Tree::dispose(self : Tree) -> Unit {\n"
          "  // self.g.clear() in a comment does not count\n"
          "  if self.v == None { () }\n"
          "  self.helper()\n"
          "  self.inner.let_go()\n"
          "  self.whole.let_go()\n"
          "}\n")
    rc, d = run_audit(ws)
    got = sorted((x["file"], x["line"], x["message"].split("`")[1]) for x in d["diagnostics"] if x["code"] == "INVAR_E015_TREE_DISPOSE_KEEPS")
    f = "packages/view/src/view.pion"
    expected = sorted([
        (f, 5, "Tree.g : collections::OrderedMap[ Int, (Double) -> Double]"),
        (f, 7, "Tree.inner : Inner"),
        (f, 10, "Tree.v : Option[View]"),
        (f, 11, "Tree.e : En"),
        (f, 12, "Tree.a : Ra"),
        (f, 13, "Tree.b : Rb"),
        (f, 14, "Tree.p : Nested"),
        (f, 46, "kept: gone_field"),
    ])
    assert rc != 0, f"expected audit to fail on E015, got rc={rc}: {d}"
    assert got == expected, f"unexpected E015: got {got}, want {expected}"
print("OK: INVAR_E015_TREE_DISPOSE_KEEPS audit guard (fields over lines, structs and enums of numbers, let_go of its own, kept list)")

# 3f (in-process synthetic gles_render.h helper-body rules; CLI root/external-app wiring stays in subprocess below).
with tempfile.TemporaryDirectory() as td:
    ws = os.path.join(td, "ws")
    native = os.path.join(ws, "packages", "host", "native")
    os.makedirs(native)
    gles = os.path.join(native, "gles_render.h")
    shutil.copyfile(os.path.join(root, "packages", "host", "native", "gles_render.h"), gles)
    rc, d = run_audit(ws)
    got = sorted((x["file"], x["line"], x["severity"]) for x in d["diagnostics"] if x["code"] == "INVAR_E017_RAW_GLES_INVALIDATE")
    assert rc == 0 and got == [], f"unexpected E017 on the helpers alone rc={rc}: {got}"
    n_gles = open(gles).read().count("\n")
    with open(gles, "a", encoding="utf-8") as gf:
        gf.write(
            "static void raw_discard(void) {\n"                                     # n+1
            "  const GLenum att = GL_COLOR_ATTACHMENT0;\n"                          # n+2
            "  glInvalidateFramebuffer(GL_FRAMEBUFFER, 1, &att);\n"                 # n+3 reported
            "}\n"                                                                   # n+4
            "static inline void gl_discard_for_full_pass(GLenum target, GLenum att) {\n"  # n+5 never closed: no exemption
            "  glInvalidateFramebuffer(target, 1, &att);\n"                         # n+6 reported
        )
    write(os.path.join(native, "other_host.c"),
          "// glInvalidateFramebuffer(GL_FRAMEBUFFER, 1, &att);\n"                # 1 comment
          "/* glInvalidateFramebuffer(GL_FRAMEBUFFER,\n"                          # 2 block comment
          "   1, &att); */\n"                                                     # 3
          "static const char *s = \"glInvalidateFramebuffer(\";\n"                # 4 string
          "static void gl_discard_for_full_pass_like(void) { glInvalidateFramebuffer(GL_FRAMEBUFFER, 1, 0); }\n"  # 5 reported
          "static void f(void) { gl_discard_for_full_pass(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0); }\n"  # 6 a call: fine
          "static void g(void) {\n"                                               # 7
          "  glInvalidateFramebuffer (GL_DRAW_FRAMEBUFFER, 1, &att);\n"           # 8 reported
          "}\n"                                                                   # 9
          "static void gl_discard_for_full_pass(GLenum t, GLenum a) { glInvalidateFramebuffer(t, 1, &a); }\n"  # 10 not gles_render.h: reported
          "static void h(void) { (glInvalidateFramebuffer)(GL_FRAMEBUFFER, 1, 0); }\n"  # 11 parenthesized: reported
          "static void k(void) { ((glInvalidateFramebuffer))(GL_FRAMEBUFFER, 1, 0); }\n"  # 12 reported
          "static void l(void) { glInval\\\n"                                     # 13 continued: reported at 13
          "idateFramebuffer(GL_FRAMEBUFFER, 1, 0); }\n"                           # 14
          "// a comment continued \\\n"                                           # 15 the comment goes on into 16
          "glInvalidateFramebuffer(GL_FRAMEBUFFER, 1, 0);\n"                      # 16 inside it: not reported
          "static void m(void) { glInvalidateFramebuffer(GL_FRAMEBUFFER, 1, 0); }\n"  # 17 reported (line kept after both)
          )
    rc, d = run_audit(ws)
    got = sorted((x["file"], x["line"], x["severity"]) for x in d["diagnostics"] if x["code"] == "INVAR_E017_RAW_GLES_INVALIDATE")
    o = "packages/host/native/other_host.c"
    expected = sorted([
        ("packages/host/native/gles_render.h", n_gles + 3, "error"),
        ("packages/host/native/gles_render.h", n_gles + 6, "error"),
        (o, 5, "error"), (o, 8, "error"), (o, 10, "error"), (o, 11, "error"), (o, 12, "error"), (o, 13, "error"),
        (o, 17, "error"),
    ])
    assert rc != 0, f"expected audit to fail on E017, got rc={rc}"
    assert got == expected, f"unexpected E017: got {got}, want {expected}"
PY

  # 3f (CLI wiring). Verify INVAR_E017_RAW_GLES_INVALIDATE on the repository root however it is named, skipped for an external app
  python3 -B - "$INVAR" "$ROOT" <<'PY'
import json, os, shutil, subprocess, sys, tempfile

invar_cli, root = sys.argv[1], sys.argv[2]
code = "INVAR_E017_RAW_GLES_INVALIDATE"

def audit(cli, *args, cwd=None):
    env = dict(os.environ, INVAR_RUN_AS=cli)
    argv = [sys.executable, os.environ["INVAR_RUN"], "audit", "--no-reactive", "--json", *args]
    return subprocess.run(argv, capture_output=True, text=True, cwd=cwd, env=env)

def e017(cli, target=None, cwd=None):
    r = audit(cli, *([target] if target else []), cwd=cwd)
    d = json.loads(r.stdout)
    return r.returncode, sorted((x["file"], x["line"], x["severity"]) for x in d["diagnostics"] if x["code"] == code)

# Reuse the precomputed full-repo audit JSON when provided by CI (explicit root & `.` CLI wiring
# is still exercised end-to-end on the throwaway repo `rr` immediately below).
precomputed_audit = os.environ.get("INVAR_CLI_TEST_AUDIT_JSON", "")
if precomputed_audit and os.path.isfile(precomputed_audit):
    with open(precomputed_audit, encoding="utf-8") as f:
        d_pre = json.load(f)
    got = sorted((x["file"], x["line"], x["severity"]) for x in d_pre.get("diagnostics", []) if x["code"] == code)
    assert got == [], f"unexpected E017 on the repository (precomputed audit): {got}"
else:
    # Step 3g checks the implicit root on its identical no-reactive CLI run.
    for target, cwd in ((root, None), (".", root)):
        _, got = e017(invar_cli, target, cwd)
        assert got == [], f"unexpected E017 on the repository ({target!r}): {got}"

raw = "static void f(void) { glInvalidateFramebuffer(GL_FRAMEBUFFER, 1, 0); }\n"
with tempfile.TemporaryDirectory() as td:
    # a repository root of its own (scripts/invar inside, a pion.toml at its root): audited when passed explicitly
    rr = os.path.join(td, "repo")
    os.makedirs(os.path.join(rr, "scripts"))
    os.makedirs(os.path.join(rr, "packages", "host", "native"))
    shutil.copyfile(invar_cli, os.path.join(rr, "scripts", "invar"))
    open(os.path.join(rr, "pion.toml"), "w").write('[package]\nname = "repo"\nversion = "0.1.0"\n')
    open(os.path.join(rr, "packages", "host", "native", "other.c"), "w").write(raw)
    rc, got = e017(os.path.join(rr, "scripts", "invar"), rr)
    assert rc != 0 and got == [("packages/host/native/other.c", 1, "error")], f"repo root passed explicitly: rc={rc} {got}"
    # Both checkout hygiene gates must run for implicit and explicit roots,
    # even when the checkout has a manifest just like an external app.
    with open(os.path.join(rr, "probe.txt"), "w") as f:
        f.write("mb" + "ui\n" + ".agents/" + "skills/\n")
    subprocess.run(["git", "init", "-q"], cwd=rr, check=True)
    subprocess.run(["git", "add", "probe.txt"], cwd=rr, check=True)

    def checkout_hits(*args):
        out = audit(os.path.join(rr, "scripts", "invar"), *args, cwd=rr)
        return {d["code"] for d in json.loads(out.stdout)["diagnostics"] if d["file"] == "probe.txt"}

    expected = {"INVAR_E025_RETIRED_NAME", "INVAR_W005_STALE_BRAND"}
    assert checkout_hits() == checkout_hits(".") == expected
    # an external app (a pion.toml, not the repository the audit runs from): not audited for E017
    app = os.path.join(td, "app")
    os.makedirs(os.path.join(app, "packages", "host", "native"))
    open(os.path.join(app, "pion.toml"), "w").write('[package]\nname = "app"\nversion = "0.1.0"\n')
    open(os.path.join(app, "packages", "host", "native", "other.c"), "w").write(raw)
    assert checkout_hits(app) == set()
    _, got = e017(invar_cli, app)
    assert got == [], f"external app audited for E017: {got}"
print("OK: INVAR_E017_RAW_GLES_INVALIDATE audit guard (repository root by any name, external apps skipped, closed helper bodies of gles_render.h only, parenthesized names, line continuations, comments/strings ignored)")
PY

  # 3g. Downstream app red lines INVAR_E019..E022, the .invar-audit-allowlist.json ratchet (W007 stale, E023 broken)
  # and the repository itself clean (0 errors, 0 warnings)
  python3 -B "$ROOT/scripts/test_audit_downstream.py"
  echo "OK: downstream app red lines E019-E022 + allowlist ratchet"
  # 3h. INVAR_E025: the retired framework's name only where scripts/retired-name-allowlist.json says why
  python3 -B "$ROOT/scripts/test_retired_name_audit.py"
  echo "OK: retired-name guard E025 + its allowlist"
  # 3i. INVAR_E002: all 5 GPU renderers (WebGPU included) in lockstep, a missing or drifted one caught
  python3 -B "$ROOT/scripts/test_renderer_lockstep_audit.py"
  echo "OK: renderer lockstep guard E002 over 5 renderers"
  # 3j. INVAR_E027: a package's native code includes no header outside its package
  python3 -B "$ROOT/scripts/test_native_include_audit.py"
  echo "OK: native include guard E027"
) > "$TMP/log_s1_3.txt" 2>&1 &
PID_S1_3=$!

(
  set -euo pipefail
  SECONDS=0; trap 'cli_timing cli-step4 "$?"' EXIT
  echo "=== 4. invar check --pkg color --json ==="
  CHK_JSON="$("$INVAR_RUN" check --pkg color --json)"
  assert_py "
import json, sys
d = json.loads(sys.argv[1])
assert d['ok'] is True, f'check color failed: {d}'
assert d['fmt_checked'] is False, f'expected fmt_checked=False by default: {d}'
assert len(d['packages']) == 1 and d['packages'][0]['pkg'] == 'color' and d['packages'][0]['ok'] is True, f'unexpected check color package: {d}'
print('OK: check color (%d ms)' % d['elapsed_ms'])
" "$CHK_JSON"
) > "$TMP/log_s4.txt" 2>&1 &
PID_S4=$!

(
  set -euo pipefail
  wait_pure_cas quiet
  # When overlapping Linux apt (dpkg installs lld), keep pure link keys aligned with ws-test-pure.
  [ -z "${INVAR_CLI_WAIT_APT_FILE:-}" ] || export PION_NO_FAST_LD=1
  SECONDS=0; trap 'cli_timing cli-step5 "$?"' EXIT
  echo "=== 5. invar test --pkg halt --json ==="
  TST_JSON="$("$INVAR_RUN" test --pkg halt --json)"
  assert_py "
import json, sys
d = json.loads(sys.argv[1])
assert d['ok'] is True, f'test halt failed: {d}'
assert len(d['packages']) == 1 and d['packages'][0]['pkg'] == 'halt', f'expected single halt package: {d}'
pkg = d['packages'][0]
assert pkg['ok'] is True and pkg['passed'] > 0 and pkg['failed'] == 0, f'halt package failed: {pkg}'
assert d['total_passed'] == pkg['passed'] and d['total_failed'] == 0, f'total count mismatch: {d}'
print('OK: test halt (%d passed, %d ms)' % (d['total_passed'], d['elapsed_ms']))
" "$TST_JSON"
) > "$TMP/log_s5.txt" 2>&1 &
PID_S5=$!

(
  set -euo pipefail
  echo "=== 5b. invar check (workspace) + parallel multi-pkg --only-pkg + filter + fail reporting ==="
  # Guard against root pion.toml [workspace] members drifting from discover_workspace_pkgs('check')
  # (which would silently disable the fast single-invocation workspace path).
  assert_py "
import importlib.machinery, importlib.util, os, sys
loader = importlib.machinery.SourceFileLoader('invar_cli', sys.argv[1])
spec = importlib.util.spec_from_loader('invar_cli', loader)
mod = importlib.util.module_from_spec(spec)
loader.exec_module(mod)
ws_members = mod._parse_workspace_members()
assert ws_members is not None, 'root pion.toml [workspace] members missing'
chk_pkgs, _ = mod.discover_workspace_pkgs('check')
chk_reals = {os.path.realpath(mod.resolve_pkg_dir(s)) for s in chk_pkgs}
missing_from_toml = sorted(chk_reals - ws_members)
extra_in_toml = sorted(ws_members - chk_reals)
assert chk_reals == ws_members, (
    f'pion.toml [workspace] members out of sync with discover_workspace_pkgs(\"check\"): '
    f'missing_from_toml={missing_from_toml} extra_in_toml={extra_in_toml}'
)
print('OK: pion.toml [workspace] members matches discover_workspace_pkgs(\"check\") (%d packages)' % len(ws_members))
" "$INVAR_RUN"
  # A workspace run's failed assertion is told on stderr by the package's manifest name (`pion panic at
  # <name>/src/...`), not its directory: _filter_stderr_for_pkg must keep that line, and leave out another
  # package's panic and the GL logs around it.
  assert_py "
import importlib.machinery, importlib.util, os, sys
loader = importlib.machinery.SourceFileLoader('invar_cli_filter', sys.argv[1])
spec = importlib.util.spec_from_loader('invar_cli_filter', loader)
mod = importlib.util.module_from_spec(spec)
loader.exec_module(mod)
err = 'invar: program rect made on the GL thread in 1.0 ms\\npion panic at film/src/y_test.pion:12: another package failed\\npion panic at lg_shots/src/x_test.pion:57: the sentinel failed\\ninvar: program ui made'
got = mod._filter_stderr_for_pkg(err, os.path.join(mod.INVAR_ROOT, 'packages', 'lg_shots'), 'packages/lg_shots', pname='lg_shots')
assert got == 'pion panic at lg_shots/src/x_test.pion:57: the sentinel failed', f'panic line not kept: {got!r}'
print('OK: workspace test stderr keeps a package panic named by its manifest name')
" "$INVAR_RUN"

  # A custom --html template keeps its own non-empty <title> unless a title is given (--title or boot.json's); the
  # package's name is written only where it has none, and the default template is filled as before.
  assert_py "
import importlib.machinery, importlib.util, os, sys, tempfile
loader = importlib.machinery.SourceFileLoader('invar_cli_title', sys.argv[1])
spec = importlib.util.spec_from_loader('invar_cli_title', loader)
mod = importlib.util.module_from_spec(spec)
loader.exec_module(mod)
with tempfile.TemporaryDirectory() as td:
    pkg = os.path.join(td, 'my_app')
    os.makedirs(pkg)
    def page(tpl, title='', cfg=None):
        html_path = ''
        if tpl is not None:
            html_path = os.path.join(td, 'tpl.html')
            open(html_path, 'w', encoding='utf-8').write(tpl)
        cfg_path = ''
        if cfg is not None:
            cfg_path = os.path.join(td, 'boot.json')
            open(cfg_path, 'w', encoding='utf-8').write(cfg)
        ok, err, b = mod._resolve_web_boot(pkg, 'my_app', cli_title=title, cli_html=html_path, cli_boot_config=cfg_path)
        assert ok, err
        return mod._apply_web_boot_template(open(b['html_path'], encoding='utf-8').read(), 'my_app.wasm', b)
    own = '<!doctype html><html><head><title>Acme Studio</title></head><body></body></html>'
    got = page(own)
    assert '<title>Acme Studio</title>' in got, got
    got = page(own, title='Given & Co')
    assert '<title>Given &amp; Co</title>' in got and 'Acme Studio' not in got, got
    got = page(own, cfg='{\"title\": \"From Boot\"}')
    assert '<title>From Boot</title>' in got and 'Acme Studio' not in got, got
    got = page('<html><head><title>  </title></head></html>')
    assert '<title>my_app — Invar</title>' in got, got
    got = page('<html><head><title>{{TITLE}}</title></head></html>')
    assert '<title>my_app — Invar</title>' in got, got
    got = page(None)
    assert '<title>my_app — Invar</title>' in got, got[:400]
print('OK: a custom --html template keeps its own <title> unless a title is given')
" "$INVAR_RUN"

  wait_ready_file "${INVAR_CLI_WAIT_WS_CHECK_FILE:-}" "cli-wait-ws-check" "ws-check"
  if [ -n "${INVAR_CLI_TEST_WS_CHECK_JSON:-}" ] && [ -f "$INVAR_CLI_TEST_WS_CHECK_JSON" ]; then
    WS_CHK_JSON="$(cat "$INVAR_CLI_TEST_WS_CHECK_JSON")"
  else
    WS_CHK_JSON="$("$INVAR_RUN" check --json)"
  fi
  assert_py "
import json, sys
d = json.loads(sys.argv[1])
assert d['ok'] is True and len(d['packages']) >= 40, f'workspace check failed: {d}'
print('OK: workspace check (%d packages, %d ms)' % (len(d['packages']), d['elapsed_ms']))
" "$WS_CHK_JSON"

  if [ "${INVAR_CLI_TEST_SKIP_WS_TEST_JSON:-0}" = "1" ]; then
    echo "SKIP: workspace test JSON (INVAR_CLI_TEST_SKIP_WS_TEST_JSON=1; caller runs --only-ws-test-json)"
  else
    if [ -n "${INVAR_CLI_TEST_WS_TEST_JSON:-}" ] && [ -f "$INVAR_CLI_TEST_WS_TEST_JSON" ]; then
      WS_TST_JSON="$(cat "$INVAR_CLI_TEST_WS_TEST_JSON")"
    else
      WS_TST_JSON="$("$INVAR_RUN" test --json)"
    fi
    check_ws_test_json "$WS_TST_JSON"
  fi
) > "$TMP/log_s5b_ws.txt" 2>&1 &
PID_S5B_WS=$!

(
  set -euo pipefail
  wait_pure_cas quiet
  [ -z "${INVAR_CLI_WAIT_APT_FILE:-}" ] || export PION_NO_FAST_LD=1
  SECONDS=0; trap 'cli_timing cli-step5b-multi "$?"' EXIT
  # color depends on halt, which has tests of its own. Counting both catches
  # accidental dependency runs without repeating the workspace damage suite.
  MULTI_TST_JSON="$("$INVAR_RUN" test --pkg color --pkg halt --json)"
  assert_py "
import glob, json, sys
d = json.loads(sys.argv[1])
assert d['ok'] is True and d['total_failed'] == 0, f'multi-pkg test failed: {d}'
assert [p['pkg'] for p in d['packages']] == ['color', 'halt'], f'order mismatch: {d}'
# --only-pkg must run only each package's own tests without re-running transitive deps
def own(pkg):
    return sum(1 for p in glob.glob(f'packages/{pkg}/src/*.pion') for ln in open(p) if ln.startswith('test '))
counts = [own('color'), own('halt')]
assert min(counts) > 0 and [p['passed'] for p in d['packages']] == counts, f'unexpected counts: {d} (expected={counts})'
print('OK: parallel multi-pkg --only-pkg (%d passed, %d ms)' % (d['total_passed'], d['elapsed_ms']))
" "$MULTI_TST_JSON"
) > "$TMP/log_s5b_multi.txt" 2>&1 &
PID_S5B_MULTI=$!

(
  set -euo pipefail
  wait_pure_cas quiet
  [ -z "${INVAR_CLI_WAIT_APT_FILE:-}" ] || export PION_NO_FAST_LD=1
  SECONDS=0; trap 'cli_timing cli-step5b-filter "$?"' EXIT
  ZERO_FLT_JSON="$("$INVAR_RUN" test --pkg damage --filter __no_such_test_xyz__ --json)"
  assert_py "
import json, sys
d = json.loads(sys.argv[1])
assert d['ok'] is True and d['total_passed'] == 0 and d['total_failed'] == 0, f'zero-match filter failed: {d}'
print('OK: zero-match filter (%d ms)' % d['elapsed_ms'])
" "$ZERO_FLT_JSON"
  trap - EXIT
  cli_timing cli-step5b-filter 0
  cat > "$TMP/fake_pionc.sh" <<'EOF'
#!/usr/bin/env bash
if [ "${1:-}" = "test" ] && [ "${2:-}" = "--json" ]; then
  printf '%s\n' "$*" > "$FAKE_PIONC_ARGS_FILE"
  if [[ " $* " == *" --no-run "* ]]; then
    printf '{"ok":true,"no_run":true,"packages":["damage"],"binaries":[{"package":"damage"}]}\n'
    exit 0
  fi
  if [ -n "${FAKE_PIONC_RERUN:-}" ]; then
    printf '{"ok":true,"passed":2,"failed":0,"isolated_reruns":1,"tests":[{"pkg":"damage","name":"steady","ok":true},{"pkg":"damage","name":"raced","ok":true,"isolated_rerun":true,"batch_fail":"failed","batch_prior_tests":1,"batch_prior":["steady"],"batch_error":"raced_sentinel"}]}\n'
    exit 0
  fi
  printf '{"ok": true, "passed": 1, "failed": 0, "tests": [{"pkg": "damage", "name": "t", "ok": true}]}\n'
  exit 0
fi
printf -- '--only-pkg --jobs\n'
EOF
  chmod +x "$TMP/fake_pionc.sh"
  DEF_PKG_JSON="$(PIONC="$TMP/fake_pionc.sh" FAKE_PIONC_ARGS_FILE="$TMP/fake_pionc_pkg_args.txt" "$INVAR_RUN" test --pkg damage -D INVAR_TEST_MOTION=count -D INVAR_TEST_FPS=120 --json)"
  assert_py "
import json, sys
d = json.loads(sys.argv[1])
args = open(sys.argv[2]).read().strip()
assert d['ok'] is True, f'fake pionc --pkg -D failed: {d}'
assert '-D INVAR_TEST_MOTION=count' in args and '-D INVAR_TEST_FPS=120' in args, f'-D not forwarded in --pkg path: {args!r}'
print('OK: invar test --pkg forwards -D defines')
" "$DEF_PKG_JSON" "$TMP/fake_pionc_pkg_args.txt"
  # --exclude keeps the one workspace call and names the left-out packages by manifest name (CI's two-stage ws-test).
  PIONC="$TMP/fake_pionc.sh" FAKE_PIONC_ARGS_FILE="$TMP/fake_pionc_ex_args.txt" \
    "$INVAR_RUN" test --exclude damage --exclude examples/jsx_app --json > /dev/null || true
  assert_py "
import sys
args = open(sys.argv[1]).read().split()
assert args[:2] == ['test', '--json'], args
ex = [args[i + 1] for i, a in enumerate(args) if a == '--exclude']
import runpy
cli = runpy.run_path(sys.argv[2])
testable = {cli['_read_pkg_manifest_name'](cli['resolve_pkg_dir'](p)) for p in cli['discover_workspace_pkgs']('test')[0]}
members = {cli['_read_pkg_manifest_name'](p) for p in cli['_parse_workspace_members']()}
expected = (members - testable) | {'damage', 'jsx_app'}
assert sorted(ex) == sorted(expected), f'wrong workspace exclusions: {ex!r}, expected {expected!r}'
assert '--only-pkg' not in args, f'--exclude must stay one workspace call: {args!r}'
print('OK: invar test --exclude forwards workspace excludes')
" "$TMP/fake_pionc_ex_args.txt" "$INVAR_RUN"
  # A test the one workspace call passed only when run again alone fails its package and the run, without a retry package
  # by package (step 6 has pionc's own report of such a test).
  RERUN_RC=0
  PIONC="$TMP/fake_pionc.sh" FAKE_PIONC_ARGS_FILE="$TMP/fake_pionc_rerun_args.txt" FAKE_PIONC_RERUN=1 \
    "$INVAR_RUN" test --json > "$TMP/rerun_ws.json" 2> "$TMP/rerun_ws.err" || RERUN_RC=$?
  [ "$RERUN_RC" -eq 1 ] || { echo "FAIL: a workspace run with an isolated rerun must exit 1 (got $RERUN_RC)" >&2; exit 1; }
  assert_py "
import json, sys
d, err, args = json.load(open(sys.argv[1])), open(sys.argv[2]).read(), open(sys.argv[3]).read().split()
assert d['ok'] is False and d['total_failed'] == 0 and d['total_isolated_reruns'] == 1, d
bad = [p for p in d['packages'] if not p['ok']]
assert [p['pkg'] for p in bad] == ['damage'] and [t['name'] for t in bad[0]['isolated_reruns']] == ['raced'], bad
assert 'raced_sentinel' in bad[0]['error'] and 'raced_sentinel' in err and 'steady' not in bad[0]['error'], (bad, err)
assert '--only-pkg' not in args, f'the workspace run must not be retried package by package: {args!r}'
print('OK: a workspace run fails on a test that passed only when run again alone')
" "$TMP/rerun_ws.json" "$TMP/rerun_ws.err" "$TMP/fake_pionc_rerun_args.txt"
  # A partial build report must fail without retrying package by package.
  (
    export PIONC="$TMP/fake_pionc.sh" FAKE_PIONC_ARGS_FILE="$TMP/build_args.txt"
    "$INVAR_RUN" test --pkg damage --no-run --json > "$TMP/build_pkg.json"
    rc=0
    "$INVAR_RUN" test --exclude halt --no-run --json > "$TMP/build_ws.json" || rc=$?
    [ "$rc" -eq 1 ] || { echo "FAIL: incomplete workspace build returned $rc" >&2; exit 1; }
    assert_py "
import json, sys
pkg, ws = [json.load(open(p)) for p in sys.argv[1:3]]
assert pkg['ok'] is True and pkg['no_run'] is True and pkg['built'] == ['damage'], pkg
assert ws['ok'] is False and 'missing packages' in ws['error'], ws
assert '--exclude' in open(sys.argv[3]).read().split(), 'unexpected per-package retry'
print('OK: --no-run checks workspace coverage without fallback')
" "$TMP/build_pkg.json" "$TMP/build_ws.json" "$FAKE_PIONC_ARGS_FILE"
  )
  EX_RC=0
  "$INVAR_RUN" test --pkg damage --exclude halt --json > /dev/null 2>&1 || EX_RC=$?
  [ "$EX_RC" -eq 2 ] || { echo "FAIL: invar test --pkg with --exclude must exit 2 (got $EX_RC)" >&2; exit 1; }
  EX_RC=0
  "$INVAR_RUN" test --exclude __no_such_pkg__ --json > /dev/null 2>&1 || EX_RC=$?
  [ "$EX_RC" -eq 2 ] || { echo "FAIL: invar test --exclude of an unknown package must exit 2 (got $EX_RC)" >&2; exit 1; }
  echo "OK: invar test --exclude refuses --pkg and unknown packages"
) > "$TMP/log_s5b_zero.txt" 2>&1 &
PID_S5B_ZERO=$!

S1_5B_FAIL=0
wait "$PID_S1_3" || S1_5B_FAIL=1
wait "$PID_S4" || S1_5B_FAIL=1
wait "$PID_S5" || S1_5B_FAIL=1
wait "$PID_S5B_WS" || S1_5B_FAIL=1
wait "$PID_S5B_MULTI" || S1_5B_FAIL=1
wait "$PID_S5B_ZERO" || S1_5B_FAIL=1
cat "$TMP/log_s1_3.txt" "$TMP/log_s4.txt" "$TMP/log_s5.txt" "$TMP/log_s5b_ws.txt" "$TMP/log_s5b_multi.txt" "$TMP/log_s5b_zero.txt"
exit "$S1_5B_FAIL"
) > "$TMP/log_step1_5b.txt" 2>&1 &
PID_STEP1_5B=$!

(
set -euo pipefail
SECONDS=0; trap 'cli_timing cli-step6 "$?"' EXIT
echo "=== 6. invar new jsx-app + check + test + audit + no-overwrite ==="
JSX_DIR="$TMP/my_jsx_app"
run_step6_jsx_new "$JSX_DIR"

# Refuse overwrite on second call
if "$INVAR_RUN" new --template jsx-app --json "$JSX_DIR" >/dev/null 2>&1; then
  echo "FAIL: invar new should refuse to overwrite existing files" >&2
  exit 1
fi
echo "OK: new refuses overwrite"

# An app others build too names Invar by its commit, and by the repository that has it. So does one made from Pion's
# package cache, with nothing said: a path there is this machine's alone.
CACHED="$TMP/new_cache/git/checkouts/0123456789abcdef0123456789abcdef01234567"
CLONE="$TMP/new_clone"
mkdir -p "$CACHED/scripts" "$CLONE/scripts"
cp "$ROOT/scripts/invar" "$CACHED/scripts/invar"
cp "$ROOT/scripts/invar" "$CLONE/scripts/invar"
clone_git() { git -C "$CLONE" -c user.name=t -c user.email=t@example.com -c commit.gpgsign=false "$@"; }
new_app() {
  local from="$1/scripts/invar" to="$TMP/$2"
  shift 2
  INVAR_RUN_AS="$from" "$INVAR_RUN" new --template web-app --json "$@" "$to" >/dev/null
}
new_refused() {
  if new_app "$CLONE" my_unpushed_app --git; then
    echo "FAIL: invar new --git should refuse a commit $1" >&2
    exit 1
  fi
  [ ! -e "$TMP/my_unpushed_app" ]
}
clone_git init -q
clone_git add scripts
clone_git commit -q -m one
clone_git remote add origin git@github.com:AFK-surf/invar.git
clone_git remote add near "$ROOT"
clone_git remote add fork https://someone:sec@ret@example.com/someone/invar.git
new_refused "no remote has"
clone_git update-ref refs/remotes/near/main HEAD
new_refused "only a clone on this machine has"
clone_git update-ref refs/remotes/origin/main HEAD
new_app "$CLONE" my_git_app --git
PUSHED="$(clone_git rev-parse HEAD)"
clone_git commit -q --allow-empty -m two
new_refused "not pushed yet"
clone_git update-ref refs/remotes/fork/main HEAD
new_app "$CLONE" my_fork_app --git
new_app "$CACHED" my_cached_app
FORKED="$TMP/new_cache/git/checkouts/$(clone_git rev-parse HEAD)"
MIRROR="$TMP/new_cache/git/repos-v2/fork.git"
mkdir -p "$FORKED/scripts"
cp "$ROOT/scripts/invar" "$FORKED/scripts/invar"
git clone -q --bare "$CLONE" "$MIRROR"
git -C "$MIRROR" remote set-url origin https://someone:sec@ret@example.com/someone/invar.git
new_app "$FORKED" my_cached_fork_app
assert_py "
import re, sys
for app, url, commit in zip(sys.argv[1::3], sys.argv[2::3], sys.argv[3::3]):
    with open(app + '/pion.toml', encoding='utf-8') as f:
        rows = dict(re.findall(r'^(\w+) = (\{.*\})\$', f.read(), re.M))
    want = {p: '{ git = \"%s\", rev = \"%s\", subdir = \"packages/%s\" }' % (url, commit, p)
            for p in ('host_web', 'signals', 'view', 'ui', 'lg')}
    assert rows == want, f'{app}: {rows}'
print('OK: new --git and new from the package cache name Invar by its commit and the repository that has it')
" "$TMP/my_git_app" https://github.com/AFK-surf/invar.git "$PUSHED" \
  "$TMP/my_fork_app" https://example.com/someone/invar.git "$(clone_git rev-parse HEAD)" \
  "$TMP/my_cached_app" https://github.com/AFK-surf/invar.git "$(basename "$CACHED")" \
  "$TMP/my_cached_fork_app" https://example.com/someone/invar.git "$(basename "$FORKED")"
[ ! -f "$ROOT/pion.lock" ] || cp "$ROOT/pion.lock" "$JSX_DIR/pion.lock"

(
  set -euo pipefail
  JSX_CHK="$("$INVAR_RUN" check --pkg "$JSX_DIR" --fmt --json)"
  assert_py "
import json, sys
d = json.loads(sys.argv[1])
assert d['ok'] is True and d['fmt_checked'] is True, f'jsx-app check --fmt failed: {d}'
print('OK: jsx-app check --fmt')
" "$JSX_CHK"
) > "$TMP/log_step6_chk.txt" 2>&1 &
PID_S6_CHK=$!

(
  set -euo pipefail
  if [ "${INVAR_CLI_TEST_SKIP_JSX_TEST:-0}" = "1" ]; then
    echo "SKIP: jsx-app native test (INVAR_CLI_TEST_SKIP_JSX_TEST=1; covered by macOS native CLI gate + workspace tests)"
  else
    wait_ready_file "${INVAR_CLI_WAIT_APT_FILE:-}" "cli-wait-apt-jsx" "apt" 1
    run_step6_jsx_test "$JSX_DIR"
  fi
) > "$TMP/log_step6_tst.txt" 2>&1 &
PID_S6_TST=$!

(
  set -euo pipefail
  JSX_AUD="$("$INVAR_RUN" audit --json "$JSX_DIR")"
  assert_py "
import json, sys
d = json.loads(sys.argv[1])
assert d['ok'] is True and d['error_count'] == 0 and d['warning_count'] == 0, f'jsx-app audit failed: {d}'
print('OK: jsx-app audit (0 errors, 0 warnings)')
" "$JSX_AUD"
) > "$TMP/log_step6_aud.txt" 2>&1 &
PID_S6_AUD=$!

# Verify failing test propagation in JSON output on a dependency-free package, so it runs alongside
# the jsx-app check/test/audit instead of relinking packages/ui after them.
(
  set -euo pipefail
  [ -z "${INVAR_CLI_WAIT_APT_FILE:-}" ] || export PION_NO_FAST_LD=1
  FAIL_DIR="$TMP/cli_fail_pkg"
  mkdir -p "$FAIL_DIR/src"
  printf '[package]\nname = "cli_fail_pkg"\nversion = "0.1.0"\n' > "$FAIL_DIR/pion.toml"
  printf 'test "intentional_cli_fail" {\n  debug_assert(false, "cli_fail_sentinel")\n}\n' > "$FAIL_DIR/src/main_test.pion"
  FAIL_RC=0
  FAIL_TST="$("$INVAR_RUN" test --pkg "$FAIL_DIR" --json)" || FAIL_RC=$?
  if [ "$FAIL_RC" -eq 0 ]; then
    echo "FAIL: invar test should exit non-zero on failing test" >&2
    exit 1
  fi
  assert_py "
import json, sys
d = json.loads(sys.argv[1])
assert d['ok'] is False and d['total_failed'] == 1, f'expected 1 failure: {d}'
err = d['packages'][0]['error']
assert 'intentional_cli_fail' in err and 'cli_fail_sentinel' in err, f'missing fail details: {err}'
print('OK: failing test properly reported')
" "$FAIL_TST"

  # A test that breaks on what the test before it left behind passes when pionc runs it again alone, and pionc calls that a
  # pass: the run fails all the same. It is pionc's own report here, so the gate cannot outlive a change of its fields.
  RERUN_DIR="$TMP/cli_rerun_pkg"
  mkdir -p "$RERUN_DIR/src"
  printf '[package]\nname = "cli_rerun_pkg"\nversion = "0.1.0"\n' > "$RERUN_DIR/pion.toml"
  printf '%s\n' 'let left : AtomicInt = AtomicInt::new(0)' \
    'test "cli_rerun_leaves" { left.store(1) }' \
    'test "cli_rerun_breaks" { debug_assert(left.load() == 0, "cli_rerun_sentinel") }' > "$RERUN_DIR/src/main_test.pion"
  RERUN_RC=0
  RERUN_TST="$("$INVAR_RUN" test --pkg "$RERUN_DIR" --json)" || RERUN_RC=$?
  if [ "$RERUN_RC" -ne 1 ]; then
    echo "FAIL: invar test must exit 1 on a test that passed only when run again alone (got $RERUN_RC)" >&2
    exit 1
  fi
  RERUN_ALONE="$("$INVAR_RUN" test --pkg "$RERUN_DIR" --filter cli_rerun_breaks --json)"
  assert_py "
import json, sys
d, alone = json.loads(sys.argv[1]), json.loads(sys.argv[2])
assert d['ok'] is False and d['total_passed'] == 2 and d['total_failed'] == 0 and d['total_isolated_reruns'] == 1, d
pkg = d['packages'][0]
assert pkg['ok'] is False and [t['name'] for t in pkg['isolated_reruns']] == ['cli_rerun_breaks'], pkg
assert pkg['isolated_reruns'][0]['batch_prior'] == ['cli_rerun_leaves'] and 'cli_rerun_sentinel' in pkg['error'], pkg
assert alone['ok'] is True and alone['total_passed'] == 1 and alone['total_isolated_reruns'] == 0, alone
print('OK: a test that passed only when run again alone fails the run')
" "$RERUN_TST" "$RERUN_ALONE"
) > "$TMP/log_step6_fail.txt" 2>&1 &
PID_S6_FAIL=$!

S6_PAR_FAIL=0
wait "$PID_S6_CHK" || S6_PAR_FAIL=1
wait "$PID_S6_TST" || S6_PAR_FAIL=1
wait "$PID_S6_AUD" || S6_PAR_FAIL=1
wait "$PID_S6_FAIL" || S6_PAR_FAIL=1
cat "$TMP/log_step6_chk.txt" "$TMP/log_step6_tst.txt" "$TMP/log_step6_aud.txt" "$TMP/log_step6_fail.txt"
exit "$S6_PAR_FAIL"
) > "$TMP/log_step6.txt" 2>&1 &
PID_STEP6=$!
fi

# The web part: everything here builds wasm32 (--only-web runs it alone, --skip-web leaves it out).
if cli_runs web; then
(
set -euo pipefail
WEB_DIR="$TMP/my_web_app"
WEB_OUT="$TMP/web_dist"
LG_WASM_OUT="$TMP/lg_web_step8.wasm"

(
  set -euo pipefail
  wait_ready_file "${INVAR_CLI_WAIT_WEB_CHECK_FILE:-}" "cli-wait-web-step7" "web check"
  SECONDS=0; trap 'rc=$?; [ -z "${RUNNER_TEMP:-}" ] || echo "cli-step7 ${SECONDS}s rc=$rc" >> "$RUNNER_TEMP/timings.txt"' EXIT
  echo "=== 7. invar new web-app + invar web build ==="
  "$INVAR_RUN" new --template web-app --json "$WEB_DIR" >/dev/null
  [ ! -f "$ROOT/pion.lock" ] || cp "$ROOT/pion.lock" "$WEB_DIR/pion.lock"
  # Step 8c exercises wasm-opt thoroughly, and lg_web/website already run full wasm-opt;
  # skip repeating wasm-opt on the 3 MB scaffold binary while keeping full release wasm32 build & import checks.
  WEB_BLD="$(PION_NO_WASM_OPT=1 "$INVAR_RUN" web build --pkg "$WEB_DIR" --out "$WEB_OUT" --json)"
  assert_py "
import json, os, shutil, sys
d = json.loads(sys.argv[1])
assert d['ok'] is True, f'web-app build failed: {d}'
assert d['raw_bytes'] > 0 and d['gzip_bytes'] > 0
assert d['imports_missing'] == [], f'missing imports: {d}'
if os.environ.get('INVAR_WEB_BROTLI') == '0':
    # (a runner without the brotli tool has nothing to skip: the build reports no size and no skip reason)
    want_skip = 'INVAR_WEB_BROTLI=0' if shutil.which('brotli') else None
    assert d['brotli_bytes'] is None and d.get('brotli_skipped') == want_skip, f'brotli not skipped: {d}'
assert os.path.isfile(os.path.join(d['out_dir'], 'index.html'))
for lf in ('LICENSE', 'NOTICE', 'THIRD_PARTY_NOTICES.md', 'LICENSES/Apache-2.0.txt', 'LICENSES/OFL-1.1.txt', 'LICENSES/Unicode-3.0.txt'):
    assert os.path.isfile(os.path.join(d['out_dir'], lf)), f'missing license file in web dist: {lf}'
print('OK: web-app build (%d B raw, %d B gzip, %d imports, 0 missing)' % (d['raw_bytes'], d['gzip_bytes'], d['imports_total']))
" "$WEB_BLD"
) > "$TMP/log_step7.txt" 2>&1 &
PID_S7=$!

(
  set -euo pipefail
  wait_ready_file "${INVAR_CLI_WAIT_WEB_CHECK_FILE:-}" "cli-wait-web" "web check"
  SECONDS=0; trap 'rc=$?; [ -z "${RUNNER_TEMP:-}" ] || echo "cli-step8 ${SECONDS}s rc=$rc" >> "$RUNNER_TEMP/timings.txt"' EXIT
  echo "=== 8. invar web check --json (packages/lg_web) ==="
  if [ -n "${INVAR_CLI_TEST_WEB_CHECK_JSON:-}" ] && [ -f "$INVAR_CLI_TEST_WEB_CHECK_JSON" ]; then
    WEB_CHK="$(cat "$INVAR_CLI_TEST_WEB_CHECK_JSON")"
    if [ -z "${INVAR_CLI_TEST_LG_WASM:-}" ] || [ ! -f "$INVAR_CLI_TEST_LG_WASM" ]; then
      echo "FAIL: INVAR_CLI_TEST_LG_WASM must point to an existing file when INVAR_CLI_TEST_WEB_CHECK_JSON is set" >&2
      exit 1
    fi
    cp "$INVAR_CLI_TEST_LG_WASM" "$LG_WASM_OUT"
  else
    WEB_CHK="$("$INVAR_RUN" web check --out-wasm "$LG_WASM_OUT" --json)"
    if [ ! -f "$LG_WASM_OUT" ]; then
      echo "FAIL: invar web check --out-wasm did not create $LG_WASM_OUT" >&2
      exit 1
    fi
  fi
  assert_py "
import json, sys
d = json.loads(sys.argv[1])
assert d['ok'] is True, f'web check lg_web failed: {d}'
assert d['imports_missing'] == [], f'missing imports: {d}'
# Leave indices below 128 for the first eight runtime functions after the imports.
assert 0 < d['imports_total'] <= 120, f'unexpected lg_web import count: {d}'
print('OK: web check lg_web (%d B raw, %d imports, 0 missing)' % (d['raw_bytes'], d['imports_total']))
" "$WEB_CHK"
) > "$TMP/log_step8.txt" 2>&1 &
PID_S8=$!

# Independent of Steps 7/8 artifacts: overlap site-parity and isolated Python unit checks with Steps 7/8.
(
  set -euo pipefail
  # web/index.html (with the 2 Tier 1 template markers stripped) must stay byte-identical to packages/site --shell-only.
  SITE_PARITY_OUT="$TMP/site-parity-out"
  SITE_PIONC="${PIONC:-$(command -v pionc || true)}"
  if [ -z "$SITE_PIONC" ]; then
    echo "FAIL: pionc not found (set PIONC or put pionc on PATH)" >&2
    exit 1
  fi
  "$SITE_PIONC" run "$ROOT/packages/site" -- --shell-only "$SITE_PARITY_OUT" >/dev/null
  assert_py "
import os, sys
gen = open(os.path.join(sys.argv[1], 'index.html'), encoding='utf-8').read()
tpl = open(sys.argv[2], encoding='utf-8').read()
stripped = tpl.replace('/*__INVAR_BOOT_STYLE__*/', '').replace('/*__INVAR_BOOT_CONFIG__*/{},', '')
assert gen == stripped, f'web/index.html drifted from packages/site ({len(stripped)} vs {len(gen)})'
" "$SITE_PARITY_OUT" "$ROOT/web/index.html"
  echo "OK: web/index.html matches packages/site --shell-only"
) > "$TMP/log_step8b_site_parity.txt" 2>&1 &
PID_8B_SITE_PARITY=$!

(
  set -euo pipefail
  # Isolated unit test for one-shot legacy migration (no resurrection after delete+recreate),
  # deleted-dir/stale-tmp pruning, and _filter_stderr_for_pkg preserving panics behind GL noise.
  assert_py "
import hashlib, importlib.machinery, importlib.util, json, os, runpy, shutil, sys, tempfile, time
invar_path = sys.argv[1]
loader = importlib.machinery.SourceFileLoader('invar_cli_mod', invar_path)
spec = importlib.util.spec_from_loader('invar_cli_mod', loader)
mod = importlib.util.module_from_spec(spec)
loader.exec_module(mod)
with tempfile.TemporaryDirectory() as td:
    mod.WEB_DIST_STATE = os.path.join(td, '.invar-web-dist-state.json')
    mod.WEB_DIST_STATE_DIR = os.path.join(td, '.invar-web-dist-state')
    d1 = os.path.join(td, 'd1')
    d2 = os.path.join(td, 'd2')
    os.makedirs(d1); os.makedirs(d2)
    old_f = os.path.join(d1, 'old.wasm')
    new_f = os.path.join(d1, 'new.wasm')
    keep_f = os.path.join(d2, 'app.wasm')
    open(old_f, 'wb').write(b'old-bytes')
    open(new_f, 'wb').write(b'new-bytes')
    open(keep_f, 'wb').write(b'app-bytes')
    # Seed legacy single-file state covering d1 and d2
    with open(mod.WEB_DIST_STATE, 'w', encoding='utf-8') as f:
        json.dump({
            os.path.realpath(d1): {'old.wasm': hashlib.sha256(b'old-bytes').hexdigest()},
            os.path.realpath(d2): {'app.wasm': hashlib.sha256(b'app-bytes').hexdigest()},
        }, f)
    removed = mod._web_dist_reconcile(d1, ['new.wasm'])
    assert removed == ['old.wasm'], f'expected legacy old.wasm removed, got {removed}'
    assert not os.path.exists(old_f)
    assert not os.path.exists(mod.WEB_DIST_STATE), 'legacy removed immediately on one-shot migration'
    d2_state = mod._web_dist_state_path(os.path.normcase(os.path.realpath(d2)))
    assert os.path.isfile(d2_state), 'd2 migrated immediately during one-shot migration'
    # Delete d1, prune its state via d2 build, then recreate d1 with same old bytes: must NOT resurrect legacy record
    shutil.rmtree(d1)
    mod._web_dist_reconcile(d2, ['app.wasm'])
    d1_state = mod._web_dist_state_path(os.path.normcase(os.path.realpath(d1)))
    assert not os.path.exists(d1_state), 'state file for deleted dir d1 pruned'
    os.makedirs(d1)
    open(old_f, 'wb').write(b'old-bytes')
    open(new_f, 'wb').write(b'new-bytes')
    removed_after = mod._web_dist_reconcile(d1, ['new.wasm'])
    assert removed_after == [], f'recreated dir must not resurrect legacy record, got {removed_after}'
    assert os.path.isfile(old_f), 'caller file in recreated dir preserved'
    # Stale orphaned temp file (>1h old) is pruned; fresh temp file is kept
    stale_tmp = os.path.join(mod.WEB_DIST_STATE_DIR, '.orphaned.json.tmp1')
    fresh_tmp = os.path.join(mod.WEB_DIST_STATE_DIR, '.active.json.tmp2')
    open(stale_tmp, 'w').write('{}'); open(fresh_tmp, 'w').write('{}')
    old_ts = time.time() - 7200
    os.utime(stale_tmp, (old_ts, old_ts))
    mod._web_dist_reconcile(d2, ['app.wasm'])
    assert not os.path.exists(stale_tmp), 'stale >1h temp file must be pruned'
    assert os.path.isfile(fresh_tmp), 'fresh in-flight temp file must not be pruned'
    # Nowhere to keep the record: the build stands
    mod.WEB_DIST_STATE_DIR = os.path.join(keep_f, 'state')
    assert mod._web_dist_reconcile(d2, ['app.wasm']) == []
    # Invar taken as a package (a checkout with no .git) is not written in: its records are kept in the person's cache,
    # and what is built with no --out goes to the app's own target/; a clone keeps both
    pkg_root, app_dir = os.path.join(td, 'invar-pkg'), os.path.join(td, 'app')
    os.makedirs(os.path.join(pkg_root, 'scripts')); os.makedirs(app_dir)
    shutil.copy(invar_path, os.path.join(pkg_root, 'scripts', 'invar'))
    for clone in (False, True):
        if clone: os.makedirs(os.path.join(pkg_root, '.git'))
        got = runpy.run_path(os.path.join(pkg_root, 'scripts', 'invar'))
        in_checkout = os.path.realpath(got['WEB_DIST_STATE_DIR']).startswith(os.path.realpath(pkg_root) + os.sep)
        assert in_checkout == clone, got['WEB_DIST_STATE_DIR']
        out = got['_default_out_dir'](app_dir, 'web-dist')
        assert os.path.realpath(out) == os.path.join(os.path.realpath(pkg_root if clone else app_dir), 'target', 'web-dist'), out
    # _filter_stderr_for_pkg preserves an early panic buried behind >4 KB of GL shader noise & ui warnings
    noise = '\n'.join([f'invar: program ui_{i} made on the GL thread in 12.3 ms' for i in range(120)])
    warn = 'warning: test ui::foo failed in shared batch after 4 prior test(s) but passed in isolation (+6ms)'
    fake_err = 'panic: droplet_ring_clip_film_test: decoded PNG failed\n' + noise + '\n' + warn
    filtered = mod._filter_stderr_for_pkg(fake_err, '/repo/packages/lg_shots', 'lg_shots', pname='lg_shots', fail_names=['film: droplet'])
    assert 'panic: droplet_ring_clip_film_test: decoded PNG failed' in filtered, f'panic lost: {filtered}'
    assert 'passed in isolation' not in filtered, f'unrelated isolation warning leaked: {filtered}'
print('OK: one-shot legacy migration, stale tmp pruning, and stderr panic filter')
" "$INVAR"
) > "$TMP/log_step8b_pyunit.txt" 2>&1 &
PID_8B_PYUNIT=$!

W78_FAIL=0
wait "$PID_S7" || W78_FAIL=1
wait "$PID_S8" || W78_FAIL=1
cat "$TMP/log_step7.txt" "$TMP/log_step8.txt"
if [ "$W78_FAIL" -ne 0 ]; then
  wait "$PID_8B_SITE_PARITY" 2>/dev/null || true
  wait "$PID_8B_PYUNIT" 2>/dev/null || true
  exit 1
fi

echo "=== 8b. invar web build cleans stale _headers/_redirects/wasm across packages ==="
# Steps 7 and 8 already exercise full wasm32 compilation and the size report (brotli -q 11 unless
# INVAR_WEB_BROTLI=0) on both my_web_app and lg_web; step 8b only verifies _web_dist_reconcile stale-file cleanup across
# 6 rebuilds by reusing those freshly compiled .wasm binaries via --prebuilt-wasm.
NO_BROTLI_BIN="$TMP/no_brotli_bin"
mkdir -p "$NO_BROTLI_BIN"
printf '#!/bin/sh\nexit 1\n' > "$NO_BROTLI_BIN/brotli"
chmod +x "$NO_BROTLI_BIN/brotli"

S8B_MAIN_FAIL=0
(
  set -euo pipefail
  SECONDS=0; trap 'rc=$?; [ -z "${RUNNER_TEMP:-}" ] || echo "cli-step8b ${SECONDS}s rc=$rc" >> "$RUNNER_TEMP/timings.txt"' EXIT
  export PATH="$NO_BROTLI_BIN:$PATH"
  MY_WEB_WASM="$WEB_OUT/my_web_app.wasm"

  # Load scripts/invar once; keep real subprocess CLI smoke checks (1 negative + 1 positive)
  # and keep the 4-worker dist-state concurrency guard across 4 real OS child processes (fork when available).
  python3 -B - "$INVAR" "$ROOT" "$TMP" "$WEB_DIR" "$MY_WEB_WASM" "$LG_WASM_OUT" <<'PY'
import concurrent.futures, contextlib, gzip, hashlib, io, json, multiprocessing, os, runpy, shutil, subprocess, sys
from unittest.mock import patch

invar_cli, invar_root, tmp, web_dir, my_web_wasm, lg_wasm_out = sys.argv[1:7]
cli = runpy.run_path(invar_cli)
main = cli["main"]

def run_subproc(args, discard_stdout=False):
    p = subprocess.run(
        [sys.executable, os.environ["INVAR_RUN"], *args],
        stdout=subprocess.DEVNULL if discard_stdout else subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
    )
    return p.returncode, ("" if discard_stdout else p.stdout), p.stderr

def run_inproc(args, discard_stdout=False):
    err_buf = io.StringIO()
    if discard_stdout:
        with open(os.devnull, "w", encoding="utf-8") as devnull, \
                contextlib.redirect_stdout(devnull), contextlib.redirect_stderr(err_buf):
            try:
                rc = main(args)
            except SystemExit as e:
                rc = e.code if isinstance(e.code, int) else (0 if e.code is None else 1)
        return rc, "", err_buf.getvalue()
    out_buf = io.StringIO()
    with contextlib.redirect_stdout(out_buf), contextlib.redirect_stderr(err_buf):
        try:
            rc = main(args)
        except SystemExit as e:
            rc = e.code if isinstance(e.code, int) else (0 if e.code is None else 1)
    return rc, out_buf.getvalue(), err_buf.getvalue()

def sha256_file(path):
    with open(path, "rb") as f:
        return hashlib.sha256(f.read()).hexdigest()

# 1/3: SHARED_OUT negative guards + stale-file reconciliation
shared_out = os.path.join(tmp, "shared_web_out")

# Real subprocess CLI smoke (negative exit code)
rc, _, _ = run_subproc(["web", "build", "--pkg", web_dir, "--out", shared_out, "--prebuilt-wasm", os.path.join(tmp, "missing_prebuilt.wasm"), "--json"], discard_stdout=True)
assert rc != 0, "FAIL: invar web build should reject missing --prebuilt-wasm"
rc, _, _ = run_inproc(["web", "dev", "--pkg", web_dir, "--prebuilt-wasm", my_web_wasm, "--json"], discard_stdout=True)
assert rc != 0, "FAIL: invar web dev should reject --prebuilt-wasm"

# Real subprocess CLI smoke (positive web build)
rc, _, err = run_subproc(["web", "build", "--pkg", os.path.join(invar_root, "packages", "lg_web"), "--out", shared_out, "--prebuilt-wasm", lg_wasm_out, "--json"], discard_stdout=True)
assert rc == 0, f"FAIL: lg_web build failed: {err}"
assert os.path.isfile(os.path.join(shared_out, "_headers")), "lg_web must emit _headers"
assert os.path.isfile(os.path.join(shared_out, "_redirects")), "lg_web must emit _redirects"
assert os.path.isfile(os.path.join(shared_out, "lg_web.wasm")), "lg_web must emit lg_web.wasm"

# Truncated prebuilt wasm must fail before touching existing files in SHARED_OUT.
truncated = os.path.join(tmp, "truncated.wasm")
open(truncated, "wb").write(b"\x00asm\x01\x00\x00\x00\x02\x10")
idx_before = sha256_file(os.path.join(shared_out, "index.html"))
rc, _, _ = run_inproc(["web", "build", "--pkg", web_dir, "--out", shared_out, "--prebuilt-wasm", truncated, "--json"], discard_stdout=True)
assert rc != 0, "FAIL: invar web build should reject truncated --prebuilt-wasm"
assert sha256_file(os.path.join(shared_out, "index.html")) == idx_before and os.path.isfile(os.path.join(shared_out, "lg_web.wasm")), \
    "FAIL: truncated --prebuilt-wasm modified existing output dir"

# Valid WASM structure with unknown host import (env.f) must fail before touching SHARED_OUT.
bad_import = os.path.join(tmp, "bad_import.wasm")
open(bad_import, "wb").write(b"\x00asm\x01\x00\x00\x00" + b"\x01\x04\x01\x60\x00\x00" + b"\x02\x09\x01\x03env\x01f\x00\x00")
lg_before = sha256_file(os.path.join(shared_out, "lg_web.wasm"))
rc, _, _ = run_inproc(["web", "build", "--pkg", web_dir, "--out", shared_out, "--prebuilt-wasm", bad_import, "--json"], discard_stdout=True)
assert rc != 0, "FAIL: invar web build should reject prebuilt wasm with unknown host imports"
assert sha256_file(os.path.join(shared_out, "lg_web.wasm")) == lg_before, \
    "FAIL: prebuilt wasm with unknown host imports modified existing lg_web.wasm"

# --out-wasm pointing at a managed output file (index.html or nested LICENSES/*) must fail without clobbering it.
rc, _, _ = run_inproc(["web", "build", "--pkg", web_dir, "--out", shared_out, "--prebuilt-wasm", my_web_wasm, "--out-wasm", os.path.join(shared_out, "index.html"), "--json"], discard_stdout=True)
assert rc != 0, "FAIL: invar web build should reject --out-wasm conflicting with index.html"
assert sha256_file(os.path.join(shared_out, "index.html")) == idx_before, "FAIL: conflicting --out-wasm modified index.html"
lic_path = os.path.join(shared_out, "LICENSES", "Apache-2.0.txt")
lic_before = sha256_file(lic_path)
rc, _, _ = run_inproc(["web", "build", "--pkg", web_dir, "--out", shared_out, "--prebuilt-wasm", my_web_wasm, "--out-wasm", lic_path, "--json"], discard_stdout=True)
assert rc != 0, "FAIL: invar web build should reject --out-wasm conflicting with LICENSES/Apache-2.0.txt"
assert sha256_file(lic_path) == lic_before, "FAIL: conflicting --out-wasm modified LICENSES/Apache-2.0.txt"
print("OK: web build rejects missing/truncated/bad-import --prebuilt-wasm, conflicting --out-wasm (incl. LICENSES/*), and web dev --prebuilt-wasm")

# A file of the caller's own in the output dir: never invar's to remove.
open(os.path.join(shared_out, "decoder.wasm"), "wb").write(b"\x00asm\x01\x00\x00\x00")
rc, _, err = run_inproc(["web", "build", "--pkg", web_dir, "--out", shared_out, "--prebuilt-wasm", my_web_wasm, "--json"], discard_stdout=True)
assert rc == 0, err
assert not os.path.exists(os.path.join(shared_out, "_headers")), "stale _headers must be removed for custom pkg"
assert not os.path.exists(os.path.join(shared_out, "_redirects")), "stale _redirects must be removed for custom pkg"
assert not os.path.exists(os.path.join(shared_out, "lg_web.wasm")), "stale lg_web.wasm must be removed for custom pkg"
assert os.path.isfile(os.path.join(shared_out, "my_web_app.wasm")), "custom wasm must exist"
assert os.path.isfile(os.path.join(shared_out, "decoder.wasm")), "caller-owned decoder.wasm must be kept"
assert open(os.path.join(shared_out, "decoder.wasm"), "rb").read() == b"\x00asm\x01\x00\x00\x00", "decoder.wasm untouched"
assert not any(n.startswith(".invar") for n in os.listdir(shared_out)), "no build record inside the output dir"
print("OK: shared web out dir cleaned of stale _headers, _redirects, and lg_web.wasm; decoder.wasm kept")

rc, _, err = run_inproc(["web", "build", "--pkg", os.path.join(invar_root, "packages", "lg_web"), "--out", shared_out, "--prebuilt-wasm", lg_wasm_out, "--json"], discard_stdout=True)
assert rc == 0, err
assert not os.path.exists(os.path.join(shared_out, "my_web_app.wasm")), "stale my_web_app.wasm must be removed when lg_web is built again"
assert os.path.isfile(os.path.join(shared_out, "lg_web.wasm")), "lg_web.wasm rebuilt"
assert os.path.isfile(os.path.join(shared_out, "decoder.wasm")), "decoder.wasm still kept"
print("OK: rebuilding lg_web removes my_web_app.wasm and still keeps decoder.wasm")

# The caller makes the output dir again and puts their own _headers there: a file under a name an
# earlier build wrote, but not its bytes, is the caller's and stays.
shutil.rmtree(shared_out)
os.makedirs(shared_out)
open(os.path.join(shared_out, "_headers"), "wb").write(b"/*\n  X-Mine: 1\n")
rc, _, err = run_inproc(["web", "build", "--pkg", web_dir, "--out", shared_out, "--prebuilt-wasm", my_web_wasm, "--json"], discard_stdout=True)
assert rc == 0, err
assert open(os.path.join(shared_out, "_headers"), "rb").read() == b"/*\n  X-Mine: 1\n", "caller _headers in a remade dir kept byte for byte"
assert os.path.isfile(os.path.join(shared_out, "my_web_app.wasm")), "custom wasm built"
print("OK: a caller _headers in a remade output dir is kept")

# The same when the caller only rewrites a file invar wrote there.
rc, _, err = run_inproc(["web", "build", "--pkg", os.path.join(invar_root, "packages", "lg_web"), "--out", shared_out, "--prebuilt-wasm", lg_wasm_out, "--json"], discard_stdout=True)
assert rc == 0, err
open(os.path.join(shared_out, "_headers"), "wb").write(b"/*\n  X-Mine: 2\n")
rc, _, err = run_inproc(["web", "build", "--pkg", web_dir, "--out", shared_out, "--prebuilt-wasm", my_web_wasm, "--json"], discard_stdout=True)
assert rc == 0, err
assert open(os.path.join(shared_out, "_headers"), "rb").read() == b"/*\n  X-Mine: 2\n", "rewritten _headers kept"
assert not os.path.exists(os.path.join(shared_out, "_redirects")), "untouched stale _redirects still removed"
assert not os.path.exists(os.path.join(shared_out, "lg_web.wasm")), "untouched stale lg_web.wasm still removed"
print("OK: a rewritten _headers is kept; untouched stale files are removed")

# 2/3: BOOT_OUT customization + XSS/CSS guards (isolated copy of WEB_DIR so creating web/ never races with sibling blocks)
boot_web_dir = os.path.join(tmp, "boot_web_app")
shutil.copytree(web_dir, boot_web_dir)
boot_out = os.path.join(tmp, "boot-custom-out")
os.makedirs(os.path.join(boot_web_dir, "web"))
open(os.path.join(boot_web_dir, "web", "icon.svg"), "w", encoding="utf-8").write(
    '<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 24 24"><rect width="24" height="24" rx="6" fill="#2563EB"/></svg>'
)
open(os.path.join(boot_web_dir, "web", "boot.json"), "w", encoding="utf-8").write(json.dumps({
    "title": "Acme <Studio> & Co",
    "subtitle": "Workspace",
    "icon": "./icon.svg",
    "accent": "#2563EB",
    "bgLight": "#FFFFFF",
    "bgDark": "#0B0D12",
    "loadingText": "Fetching",
    "startingText": "Warming GPU\u2026",
    "errorTitle": "Launch failed",
    "stoppedTitle": "Stopped <here>",
    "retryText": "Try again",
}, indent=2) + "\n")
rc, out, err = run_inproc(["web", "build", "--pkg", boot_web_dir, "--out", boot_out, "--prebuilt-wasm", my_web_wasm, "--no-size-report", "--json"])
assert rc == 0, err
res = json.loads(out)
assert res["ok"] is True, res
assert res["gzip_bytes"] is None and res["brotli_bytes"] is None, f"--no-size-report must leave sizes null: {res}"
assert res.get("boot_icon") == "boot-icon.svg", res
assert os.path.isfile(os.path.join(boot_out, "boot-icon.svg")), "boot-icon.svg copied"
idx = open(os.path.join(boot_out, "index.html"), encoding="utf-8").read()
assert "<title>Acme &lt;Studio&gt; &amp; Co</title>" in idx, "escaped <title>"
assert '<div id="boot-t">Acme &lt;Studio&gt; &amp; Co</div>' in idx, "escaped #boot-t"
assert '<div id="boot-sub">Workspace</div>' in idx, "#boot-sub injected"
assert '<div id="boot-m"><img src="./boot-icon.svg"' in idx, "#boot-m icon img"
assert '<link rel="icon" href="./boot-icon.svg">' in idx, "favicon updated"
assert "--ac:#2563EB" in idx and "--b:#FFFFFF" in idx and "--b:#0B0D12" in idx, "CSS theme vars injected"
assert '<div id="boot-s">Fetching</div>' in idx and "Warming GPU\u2026" in idx, "custom stage labels"
assert '<button id="boot-r" type="button">Try again</button>' in idx, "custom retry label"
assert '"stoppedTitle":"Stopped <here>"' in idx, "custom stopped title in the boot config"

# Secondary template injection guard: user title containing internal markers + XSS loadingText must stay escaped (single-pass).
boot_xss = os.path.join(tmp, "boot_xss.json")
open(boot_xss, "w", encoding="utf-8").write(json.dumps({
    "title": "/*__INVAR_BOOT_CONFIG__*/{}",
    "loadingText": "<img src=x onerror=alert(1)></script>",
}, indent=2) + "\n")
rc, out, err = run_inproc(["web", "build", "--pkg", boot_web_dir, "--out", boot_out, "--prebuilt-wasm", my_web_wasm, "--boot-config", boot_xss, "--no-size-report", "--json"])
assert rc == 0, err
res = json.loads(out)
assert res["ok"] is True, res
idx = open(os.path.join(boot_out, "index.html"), encoding="utf-8").read()
assert '<div id="boot-t">/*__INVAR_BOOT_CONFIG__*/{}</div>' in idx, "literal marker in title kept intact without re-expansion"
assert '<div id="boot-s">&lt;img src=x onerror=alert(1)&gt;&lt;/script&gt;</div>' in idx, "XSS escaped in HTML slot"
assert "<img src=x onerror=" not in idx.split('<script type="module">')[0], "no raw HTML injection before script"
assert '</script>"' not in idx, "script breakout escaped in JSON config"

# CLI --title / --boot-accent override boot.json; invalid CSS colors (injection or 5-digit hex) must fail closed; valid CSS colors (transparent, var(--brand)) accepted; same-file --boot-icon & external --boot-config sibling icon both succeed.
rc, _, _ = run_inproc(["web", "build", "--pkg", boot_web_dir, "--out", boot_out, "--prebuilt-wasm", my_web_wasm, "--boot-accent", "red;body{display:none}", "--json"], discard_stdout=True)
assert rc != 0, "FAIL: invar web build should reject invalid --boot-accent CSS injection"
rc, _, _ = run_inproc(["web", "build", "--pkg", boot_web_dir, "--out", boot_out, "--prebuilt-wasm", my_web_wasm, "--boot-accent", "#12345", "--json"], discard_stdout=True)
assert rc != 0, "FAIL: invar web build should reject 5-digit hex #12345"
for bad_color in ("inherit", "unset", "initial", "revert", "notacolor"):
    rc, _, _ = run_inproc(["web", "build", "--pkg", boot_web_dir, "--out", boot_out, "--prebuilt-wasm", my_web_wasm, "--boot-bg-dark", bad_color, "--json"], discard_stdout=True)
    assert rc != 0, f"FAIL: invar web build should reject CSS-wide/unknown color {bad_color}"
rc, _, err = run_inproc(["web", "build", "--pkg", boot_web_dir, "--out", boot_out, "--prebuilt-wasm", my_web_wasm, "--title", "Override App", "--boot-accent", "var(--brand)", "--boot-bg-light", "transparent", "--no-size-report", "--json"])
assert rc == 0, err
idx = open(os.path.join(boot_out, "index.html"), encoding="utf-8").read()
assert "<title>Override App</title>" in idx and '<div id="boot-t">Override App</div>' in idx
assert "--ac:var(--brand)" in idx and "--b:transparent" in idx
# Re-passing --boot-icon pointing at out_dir/boot-icon.svg must not crash with SameFileError.
rc, out, err = run_inproc(["web", "build", "--pkg", boot_web_dir, "--out", boot_out, "--prebuilt-wasm", my_web_wasm, "--boot-icon", os.path.join(boot_out, "boot-icon.svg"), "--no-size-report", "--json"])
assert rc == 0, err
r = json.loads(out)
assert r["ok"] is True and r.get("boot_icon") == "boot-icon.svg", r
# External --boot-config outside pkg_dir referencing sibling ./ext-logo.svg must resolve cleanly.
ext_boot = os.path.join(tmp, "ext-boot")
os.makedirs(ext_boot)
shutil.copy2(os.path.join(boot_web_dir, "web", "icon.svg"), os.path.join(ext_boot, "ext-logo.svg"))
open(os.path.join(ext_boot, "boot.json"), "w", encoding="utf-8").write('{"title":"External Cfg","icon":"./ext-logo.svg"}\n')
rc, out, err = run_inproc(["web", "build", "--pkg", boot_web_dir, "--out", boot_out, "--prebuilt-wasm", my_web_wasm, "--boot-config", os.path.join(ext_boot, "boot.json"), "--no-size-report", "--json"])
assert rc == 0, err
r = json.loads(out)
assert r["ok"] is True and r.get("boot_icon") == "boot-icon.svg", r

# Tier 2: custom <pkg>/web/index.html only substitutes explicit placeholders + wasm name, never clobbering bespoke SEO meta, nested #boot-t, or custom <noscript>.
open(os.path.join(boot_web_dir, "web", "index.html"), "w", encoding="utf-8").write(
    '<!doctype html><html><head><title>{{TITLE}}</title><meta name="description" content="My bespoke SEO"><link rel="icon" href="{{BOOT_ICON}}"></head><body><div id="boot-t"><div class="logo"></div><span>{{BOOT_TITLE}}</span></div><div data-wasm="{{WASM_URL}}"></div><noscript><p>Please <a href="/help">enable JS</a></p></noscript></body></html>\n'
)
rc, out, err = run_inproc(["web", "build", "--pkg", boot_web_dir, "--out", boot_out, "--prebuilt-wasm", my_web_wasm, "--title", 'Custom "Shell" & Co', "--no-size-report", "--json"])
assert rc == 0, err
res = json.loads(out)
assert res["ok"] is True and res.get("boot_html", "").endswith("web/index.html"), res
idx = open(os.path.join(boot_out, "index.html"), encoding="utf-8").read()
assert "<title>Custom &quot;Shell&quot; &amp; Co</title>" in idx
assert '<meta name="description" content="My bespoke SEO">' in idx, "Tier 2 bespoke meta preserved"
assert '<div id="boot-t"><div class="logo"></div><span>Custom &quot;Shell&quot; &amp; Co</span></div>' in idx, "Tier 2 nested #boot-t preserved"
assert '<noscript><p>Please <a href="/help">enable JS</a></p></noscript>' in idx, "Tier 2 bespoke noscript preserved"
assert 'href="./boot-icon.svg"' in idx and 'data-wasm="./my_web_app.wasm"' in idx
shutil.rmtree(os.path.join(boot_web_dir, "web"))

# --precompress emits .gz (and .br when brotli is available) sidecars matching raw assets, and a rebuild without --precompress reconciles them away.
rc, out, err = run_inproc(["web", "build", "--pkg", boot_web_dir, "--out", boot_out, "--prebuilt-wasm", my_web_wasm, "--precompress", "--json"])
assert rc == 0, err
res = json.loads(out)
assert res["ok"] is True, res
pf = res.get("precompress_files")
assert isinstance(pf, list) and len(pf) > 0, res
for rel in ("my_web_app.wasm", "index.html", "host.js", "pion_host_bridge.mjs", "pion_wasm_rt_web.min.mjs"):
    gz = rel + ".gz"
    assert gz in pf and os.path.isfile(os.path.join(boot_out, gz)), f"missing {gz}: {pf}"
    payload = open(os.path.join(boot_out, gz), "rb").read()
    assert payload[4:8] == bytes(4) and payload[9] == 255, f"non-portable gzip header on {rel}"
    assert gzip.decompress(payload) == open(os.path.join(boot_out, rel), "rb").read(), f"gz mismatch on {rel}"
if shutil.which("brotli") and res.get("brotli_bytes") is not None:
    for rel in ("my_web_app.wasm", "index.html", "host.js"):
        br = rel + ".br"
        assert br in pf and os.path.isfile(os.path.join(boot_out, br)), f"missing {br}: {pf}"
        dec = subprocess.check_output(["brotli", "-dc", os.path.join(boot_out, br)])
        assert dec == open(os.path.join(boot_out, rel), "rb").read(), f"br mismatch on {rel}"
rc, out, err = run_inproc(["web", "build", "--pkg", boot_web_dir, "--out", boot_out, "--prebuilt-wasm", my_web_wasm, "--no-size-report", "--json"])
assert rc == 0, err
res = json.loads(out)
assert res["ok"] is True and "precompress_files" not in res, res
assert "my_web_app.wasm.gz" in res.get("stale_removed", []), res
assert not os.path.exists(os.path.join(boot_out, "my_web_app.wasm.gz"))
assert not os.path.exists(os.path.join(boot_out, "index.html.gz"))
assert not os.path.exists(os.path.join(boot_out, "my_web_app.wasm.br"))

# Security: invalid multi-segment pkg_name and existing output symlinks must be rejected cleanly.
bad_pkg_dir = os.path.join(tmp, "bad_pkg")
os.makedirs(os.path.join(bad_pkg_dir, "src"))
open(os.path.join(bad_pkg_dir, "pion.toml"), "w", encoding="utf-8").write('name = "../escape"\n')
rc, _, _ = run_inproc(["web", "build", "--pkg", bad_pkg_dir, "--out", boot_out, "--prebuilt-wasm", my_web_wasm, "--precompress", "--json"], discard_stdout=True)
assert rc != 0, "FAIL: invar web build should reject traversal pkg_name ../escape"
sym_target = os.path.join(tmp, "sym_target.txt")
open(sym_target, "w", encoding="utf-8").write("DO_NOT_TOUCH\n")
os.symlink(sym_target, os.path.join(boot_out, "my_web_app.wasm.gz"))
rc, _, _ = run_inproc(["web", "build", "--pkg", boot_web_dir, "--out", boot_out, "--prebuilt-wasm", my_web_wasm, "--precompress", "--json"], discard_stdout=True)
assert rc != 0, "FAIL: invar web build --precompress should refuse writing to existing symlink sidecar"
assert open(sym_target, "r", encoding="utf-8").read() == "DO_NOT_TOUCH\n"
os.unlink(os.path.join(boot_out, "my_web_app.wasm.gz"))
print("OK: web boot customization & --precompress (--title escaping, XSS guard, Tier 1/2, .gz/.br sidecars + reconciliation + traversal/symlink guard)")

# A checkout whose files are read-only (0444, as Pion's package cache keeps an app's Invar): what is built from it is its
# owner's to write, so the next build writes over it; a dist an earlier build left read-only too.
ro_root = os.path.join(tmp, "ro_checkout")
shutil.copytree(os.path.join(invar_root, "web"), os.path.join(ro_root, "web"))
shutil.copytree(os.path.join(invar_root, "LICENSES"), os.path.join(ro_root, "LICENSES"))
for name in ("LICENSE", "NOTICE", "THIRD_PARTY_NOTICES.md"):
    shutil.copy2(os.path.join(invar_root, name), ro_root)
for at, _, names in os.walk(ro_root):
    for name in names:
        os.chmod(os.path.join(at, name), 0o444)
ro_out = os.path.join(tmp, "ro_checkout_out")
os.makedirs(ro_out)
shutil.copy2(os.path.join(ro_root, "web", "host.js"), ro_out)
with patch.dict(main.__globals__, {"INVAR_ROOT": ro_root}):
    for turn in (1, 2):
        rc, _, err = run_inproc(["web", "build", "--pkg", web_dir, "--out", ro_out, "--prebuilt-wasm", my_web_wasm, "--no-size-report", "--json"], discard_stdout=True)
        assert rc == 0, f"FAIL: build {turn} from a read-only checkout: {err}"
        kept = [os.path.join(at, name) for at, _, names in os.walk(ro_out) for name in names if not os.stat(os.path.join(at, name)).st_mode & 0o200]
        assert not kept, f"FAIL: build {turn} from a read-only checkout left files the next cannot write over: {kept}"
print("OK: web build twice from a checkout with read-only files")

# 3/3: Parallel invar web build processes targeting distinct output dirs must never clobber each
# other's dist-state records (regression guard for per-dir state files).
conc_base = os.path.join(tmp, "concurrent-dist-out")
os.makedirs(conc_base)
lg_web_pkg = os.path.join(invar_root, "packages", "lg_web")

def _conc_worker(i, err_q=None):
    try:
        d = os.path.join(conc_base, f"out_{i}")
        for args in (
            ["web", "build", "--pkg", lg_web_pkg, "--out", d, "--prebuilt-wasm", lg_wasm_out, "--json"],
            ["web", "build", "--pkg", web_dir, "--out", d, "--prebuilt-wasm", my_web_wasm, "--json"],
        ):
            rc, _, err = run_inproc(args, discard_stdout=True)
            assert rc == 0, f"worker {i} failed {args}: {err}"
        assert not os.path.exists(os.path.join(d, "lg_web.wasm"))
        assert not os.path.exists(os.path.join(d, "_headers"))
        assert os.path.isfile(os.path.join(d, "my_web_app.wasm"))
        rc, _, err = run_inproc(["web", "build", "--pkg", lg_web_pkg, "--out", d, "--prebuilt-wasm", lg_wasm_out, "--json"], discard_stdout=True)
        assert rc == 0, f"worker {i} rebuild failed: {err}"
        assert not os.path.exists(os.path.join(d, "my_web_app.wasm"))
        assert os.path.isfile(os.path.join(d, "lg_web.wasm"))
    except BaseException as exc:
        if err_q is not None:
            err_q.put((i, repr(exc)))
        raise

if "fork" in multiprocessing.get_all_start_methods():
    ctx = multiprocessing.get_context("fork")
    err_q = ctx.Queue()
    procs = [ctx.Process(target=_conc_worker, args=(i, err_q)) for i in (1, 2, 3, 4)]
    sys.stdout.flush()
    sys.stderr.flush()
    for p in procs:
        p.start()
    for p in procs:
        p.join()
    errs = []
    while not err_q.empty():
        errs.append(err_q.get())
    assert not errs and all(p.exitcode == 0 for p in procs), f"concurrent workers failed: {errs} {[p.exitcode for p in procs]}"
else:
    def _conc_subproc(i):
        d = os.path.join(conc_base, f"out_{i}")
        for args in (
            ["web", "build", "--pkg", lg_web_pkg, "--out", d, "--prebuilt-wasm", lg_wasm_out, "--json"],
            ["web", "build", "--pkg", web_dir, "--out", d, "--prebuilt-wasm", my_web_wasm, "--json"],
        ):
            rc, _, err = run_subproc(args, discard_stdout=True)
            assert rc == 0, f"worker {i} failed {args}: {err}"
        assert not os.path.exists(os.path.join(d, "lg_web.wasm"))
        assert not os.path.exists(os.path.join(d, "_headers"))
        assert os.path.isfile(os.path.join(d, "my_web_app.wasm"))
        rc, _, err = run_subproc(["web", "build", "--pkg", lg_web_pkg, "--out", d, "--prebuilt-wasm", lg_wasm_out, "--json"], discard_stdout=True)
        assert rc == 0, f"worker {i} rebuild failed: {err}"
        assert not os.path.exists(os.path.join(d, "my_web_app.wasm"))
        assert os.path.isfile(os.path.join(d, "lg_web.wasm"))
    with concurrent.futures.ThreadPoolExecutor(max_workers=4) as pool:
        list(pool.map(_conc_subproc, (1, 2, 3, 4)))
print("OK: concurrent per-dir web dist state (4 parallel workers)")
PY
) > "$TMP/log_step8b.txt" 2>&1 || S8B_MAIN_FAIL=1

wait "$PID_8B_SITE_PARITY" || S8B_MAIN_FAIL=1
wait "$PID_8B_PYUNIT" || S8B_MAIN_FAIL=1
cat "$TMP/log_step8b.txt" "$TMP/log_step8b_site_parity.txt" "$TMP/log_step8b_pyunit.txt"
exit "$S8B_MAIN_FAIL"
) > "$TMP/log_step7_8b.txt" 2>&1 &
PID_STEP7_8B=$!

# Step 8c tests tiny_wasm --opt & optional esbuild minification independently of step 7's my_web_app
# build so it never extends the post-step7 critical path.
(
  set -euo pipefail
  SECONDS=0; trap 'rc=$?; [ -z "${RUNNER_TEMP:-}" ] || echo "cli-step8c ${SECONDS}s rc=$rc" >> "$RUNNER_TEMP/timings.txt"' EXIT
  echo "=== 8c. invar web build --opt (no double wasm-opt, fallback, accurate status) & optional esbuild JS minification ==="
  python3 -B - "$INVAR" "$ROOT" <<'PY'
import contextlib, hashlib, io, json, os, runpy, shutil, stat, subprocess, sys, tempfile

invar_cli, invar_root = sys.argv[1], sys.argv[2]
orig_js_files = ("host.js", "host_webgpu.js", "pion_host_bridge.mjs", "pion_wasm_rt_web.min.mjs")
orig_js_bytes = {f: open(os.path.join(invar_root, "web", f), "rb").read() for f in orig_js_files}
orig_js_total = sum(len(v) for v in orig_js_bytes.values())

def write_exec(path, body):
    with open(path, "w", encoding="utf-8") as f:
        f.write(body)
    os.chmod(path, os.stat(path).st_mode | stat.S_IXUSR | stat.S_IXGRP | stat.S_IXOTH)

# Exercise the dev-only imports and MIME setup without opening a listening socket.
from unittest.mock import patch
cli = runpy.run_path(invar_cli)
main = cli["main"]

def run_cli(args, env, subprocess_mode=False):
    if subprocess_mode:
        p = subprocess.run([sys.executable, os.environ["INVAR_RUN"], *args], capture_output=True, text=True, env=env)
        return p.returncode, json.loads(p.stdout), p.stderr
    out_buf = io.StringIO()
    err_buf = io.StringIO()
    with patch.dict(os.environ, env, clear=True), \
            contextlib.redirect_stdout(out_buf), contextlib.redirect_stderr(err_buf):
        try:
            rc = main(args)
        except SystemExit as e:
            rc = e.code if isinstance(e.code, int) else (0 if e.code is None else 1)
    return rc, json.loads(out_buf.getvalue()), err_buf.getvalue()
with patch.dict(main.__globals__, _web_build_impl=lambda *a, **kw: {"ok": True}), \
        patch("http.server.ThreadingHTTPServer") as server:
    assert main(["web", "dev", "--port", "8172"]) == 0
    addr, handler = server.call_args[0]
    assert addr == ("127.0.0.1", 8172)
    assert handler.func.extensions_map[".wasm"] == "application/wasm"
    server.return_value.serve_forever.assert_called_once_with()
    server.return_value.server_close.assert_called_once_with()

# Read process umask once on the main thread before spawning worker threads.
cur_umask = None
if os.name == "posix":
    cur_umask = os.umask(0)
    os.umask(cur_umask)

with tempfile.TemporaryDirectory() as td:
    # Tiny dependency-free wasm32 package for fast real-pionc wasm-opt tests
    tiny_pkg = os.path.join(td, "tiny_wasm")
    os.makedirs(os.path.join(tiny_pkg, "src"))
    open(os.path.join(tiny_pkg, "pion.toml"), "w").write('[package]\nname = "tiny_wasm"\nversion = "0.1.0"\n')
    open(os.path.join(tiny_pkg, "src", "main.pion"), "w").write("pub fn main() -> Int {\n  0\n}\n")

    wopt_default_log = os.path.join(td, "wopt.log")
    wopt_spy = os.path.join(td, "wasm-opt-spy")
    write_exec(wopt_spy, f"""#!{sys.executable}
import os, shutil, sys
args = sys.argv[1:]
if args == ['--version']:
    print('wasm-opt version 123 (spy)')
    sys.exit(0)
if args == ['--help']:
    print('--one-caller-inline-max-function-size --skip-pass')
    sys.exit(0)
log_path = os.environ.get('WOPT_SPY_LOG', {wopt_default_log!r})
with open(log_path, 'a', encoding='utf-8') as f:
    f.write(' '.join(args) + '\\n')
out_i = args.index('-o')
shutil.copy2(args[out_i - 1], args[out_i + 1])
""")

    wopt_mid_log = os.path.join(td, "wopt_mid.log")
    wopt_mid = os.path.join(td, "wasm-opt-mid")
    write_exec(wopt_mid, f"""#!{sys.executable}
import shutil, sys
args = sys.argv[1:]
if args == ['--version']:
    print('wasm-opt version 110 (mid)')
    sys.exit(0)
if args == ['--help']:
    print('--one-caller-inline-max-function-size')
    sys.exit(0)
with open({wopt_mid_log!r}, 'a', encoding='utf-8') as f:
    f.write(' '.join(args) + '\\n')
if any('--skip-pass' in a for a in args):
    sys.stderr.write('Unknown option: --skip-pass=memory-packing\\n')
    sys.exit(1)
out_i = args.index('-o')
shutil.copy2(args[out_i - 1], args[out_i + 1])
""")

    wopt_old_log = os.path.join(td, "wopt_old.log")
    wopt_old = os.path.join(td, "wasm-opt-old")
    write_exec(wopt_old, f"""#!{sys.executable}
import shutil, sys
args = sys.argv[1:]
if args == ['--version']:
    print('wasm-opt version 95 (old)')
    sys.exit(0)
if args == ['--help']:
    print('legacy wasm-opt')
    sys.exit(0)
with open({wopt_old_log!r}, 'a', encoding='utf-8') as f:
    f.write(' '.join(args) + '\\n')
if any('one-caller-inline-max-function-size' in a or '--skip-pass' in a for a in args):
    sys.stderr.write('Unknown option\\n')
    sys.exit(1)
out_i = args.index('-o')
shutil.copy2(args[out_i - 1], args[out_i + 1])
""")

    node_only_bin = os.path.join(td, "node_only_bin")
    os.makedirs(node_only_bin)
    real_node = shutil.which("node")
    if real_node:
        os.symlink(real_node, os.path.join(node_only_bin, "node"))

    base_env = os.environ.copy()
    base_env["INVAR_WEB_BROTLI"] = "0"
    base_env.pop("PION_NO_WASM_OPT", None)
    base_env.pop("PION_WASM_OPT", None)
    base_env.pop("INVAR_ESBUILD", None)
    base_env.pop("INVAR_WEB_JS_MINIFY", None)

    cas_dbg = os.path.join(td, "cas_dbg")
    dbg_plain_out = os.path.join(td, "out_dbg_plain")
    dbg_opt_out = os.path.join(td, "out_dbg_opt")

    def case1_rel_opt():
        # 1. Release --opt must NOT invoke wasm-opt a second time (pionc already ran it with safe flags)
        log1 = os.path.join(td, "wopt_1.log")
        e1 = base_env.copy()
        e1["PION_WASM_OPT"] = wopt_spy
        e1["WOPT_SPY_LOG"] = log1
        e1["PION_CACHE_DIR"] = os.path.join(td, "cas_rel_opt")
        # Real subprocess CLI smoke (entrypoint, env propagation, JSON stdout, exit code 0)
        rc, d, _ = run_cli(["web", "build", "--pkg", tiny_pkg, "--out", os.path.join(td, "out_rel_opt"), "--opt", "--no-minify-js", "--json"], e1, subprocess_mode=True)
        assert rc == 0 and d["ok"] is True, f"release --opt failed: {d}"
        assert d["wasm_opt_ran"] is True and d["wasm_opt_by"] == "pionc" and "wasm_opt_skipped" not in d, f"bad release --opt status: {d}"
        calls = open(log1, encoding="utf-8").read().splitlines()
        assert len(calls) == 1, f"expected exactly 1 wasm-opt call (pionc only), got {len(calls)}: {calls}"
        assert "--skip-pass=memory-packing" in calls[0] and "--one-caller-inline-max-function-size=100" in calls[0], f"missing safe flags: {calls[0]}"

    def case2_rel_def():
        # 2. Default release (without --opt) accurately reports wasm_opt_ran=True, wasm_opt_by='pionc'
        log2 = os.path.join(td, "wopt_2.log")
        e2 = base_env.copy()
        e2["PION_WASM_OPT"] = wopt_spy
        e2["WOPT_SPY_LOG"] = log2
        e2["PION_CACHE_DIR"] = os.path.join(td, "cas_rel_def")
        rc, d, _ = run_cli(["web", "build", "--pkg", tiny_pkg, "--out", os.path.join(td, "out_rel_def"), "--no-minify-js", "--json"], e2)
        assert rc == 0 and d["ok"] is True and d["wasm_opt_ran"] is True and d["wasm_opt_by"] == "pionc", f"default release wasm_opt status wrong: {d}"
        assert len(open(log2, encoding="utf-8").read().splitlines()) == 1
        return os.path.join(td, "out_rel_def", "tiny_wasm.wasm")

    def case3_no_opt():
        # 3. PION_NO_WASM_OPT=1 disables wasm-opt uniformly (default and --opt)
        log3 = os.path.join(td, "wopt_3.log")
        open(log3, "w").close()
        e3 = base_env.copy()
        e3["PION_WASM_OPT"] = wopt_spy
        e3["WOPT_SPY_LOG"] = log3
        e3["PION_NO_WASM_OPT"] = "1"
        e3["PION_CACHE_DIR"] = os.path.join(td, "cas_no_opt")
        rc, d, _ = run_cli(["web", "build", "--pkg", tiny_pkg, "--out", os.path.join(td, "out_no_opt"), "--opt", "--no-minify-js", "--json"], e3)
        assert rc == 0 and d["ok"] is True and d["wasm_opt_ran"] is False and d["wasm_opt_by"] is None and d.get("wasm_opt_skipped") == "PION_NO_WASM_OPT=1", f"PION_NO_WASM_OPT=1 wrong: {d}"
        assert open(log3, encoding="utf-8").read().splitlines() == [], "spy must not run under PION_NO_WASM_OPT=1"

    def case4_missing_opt():
        # 4. Missing wasm-opt reports wasm_opt_ran=False, wasm_opt_skipped='wasm-opt not found'
        e4 = base_env.copy()
        e4["PATH"] = node_only_bin
        e4["HOME"] = os.path.join(td, "empty_home")
        e4["PION_CACHE_DIR"] = os.path.join(td, "cas_missing_opt")
        rc, d, _ = run_cli(["web", "build", "--pkg", tiny_pkg, "--out", os.path.join(td, "out_missing_opt"), "--no-minify-js", "--json"], e4)
        assert rc == 0 and d["ok"] is True and d["wasm_opt_ran"] is False and d.get("wasm_opt_skipped") == "wasm-opt not found", f"missing wasm-opt wrong: {d}"

    def case5a_dbg_plain():
        # 5a. Warm shared cas_dbg with plain --debug build
        e5a = base_env.copy()
        e5a["PION_WASM_OPT"] = wopt_spy
        e5a["PION_CACHE_DIR"] = cas_dbg
        rc0, d0, _ = run_cli(["web", "build", "--pkg", tiny_pkg, "--out", dbg_plain_out, "--debug", "--json"], e5a)
        assert rc0 == 0 and d0["ok"] is True and d0["wasm_opt_ran"] is False, f"debug plain failed: {d0}"

    def case5b_dbg_opt():
        # 5b. --debug --opt runs post-pass wasm-opt ONCE with --skip-pass=memory-packing + --one-caller-inline-max-function-size=100
        # and preserves non-0600 file permissions (matching unoptimized wasm output, not mkstemp 0600)
        log5 = os.path.join(td, "wopt_5.log")
        e5b = base_env.copy()
        e5b["PION_WASM_OPT"] = wopt_spy
        e5b["WOPT_SPY_LOG"] = log5
        e5b["PION_CACHE_DIR"] = cas_dbg
        rc, d, _ = run_cli(["web", "build", "--pkg", tiny_pkg, "--out", dbg_opt_out, "--debug", "--opt", "--json"], e5b)
        assert rc == 0 and d["ok"] is True and d["wasm_opt_ran"] is True and d["wasm_opt_by"] == "invar", f"debug --opt wrong: {d}"
        calls5 = open(log5, encoding="utf-8").read().splitlines()
        assert len(calls5) == 1 and "--skip-pass=memory-packing" in calls5[0] and "--one-caller-inline-max-function-size=100" in calls5[0], f"debug --opt args wrong: {calls5}"
        if os.name == "posix":
            plain_mode = stat.S_IMODE(os.stat(os.path.join(dbg_plain_out, "tiny_wasm.wasm")).st_mode)
            opt_mode = stat.S_IMODE(os.stat(os.path.join(dbg_opt_out, "tiny_wasm.wasm")).st_mode)
            assert opt_mode == plain_mode, f"debug --opt wasm mode regressed: got {oct(opt_mode)}, want {oct(plain_mode)}"
            if (0o666 & ~cur_umask) & 0o044:
                assert (opt_mode & 0o044) != 0, f"debug --opt wasm mode unexpectedly private: {oct(opt_mode)}"

    def case6a_dbg_mid():
        # 6a. Binaryen mid-era (<v112) per-flag fallback on --debug --opt (reusing cas_dbg)
        e6m = base_env.copy()
        e6m["PION_WASM_OPT"] = wopt_mid
        e6m["PION_CACHE_DIR"] = cas_dbg
        rc, d, _ = run_cli(["web", "build", "--pkg", tiny_pkg, "--out", os.path.join(td, "out_dbg_mid"), "--debug", "--opt", "--json"], e6m)
        assert rc == 0 and d["ok"] is True and d["wasm_opt_ran"] is True and d["wasm_opt_by"] == "invar", f"mid fallback failed: {d}"
        mid_calls = open(wopt_mid_log, encoding="utf-8").read().splitlines()
        assert len(mid_calls) == 2 and "--one-caller-inline-max-function-size=100" in mid_calls[1] and "--skip-pass" not in mid_calls[1], f"unexpected mid fallback calls: {mid_calls}"

    def case6b_dbg_old():
        # 6b. Binaryen legacy (<v98) per-flag fallback on --debug --opt (reusing cas_dbg)
        e6o = base_env.copy()
        e6o["PION_WASM_OPT"] = wopt_old
        e6o["PION_CACHE_DIR"] = cas_dbg
        rc, d, _ = run_cli(["web", "build", "--pkg", tiny_pkg, "--out", os.path.join(td, "out_dbg_old"), "--debug", "--opt", "--json"], e6o)
        assert rc == 0 and d["ok"] is True and d["wasm_opt_ran"] is True and d["wasm_opt_by"] == "invar", f"old fallback failed: {d}"
        old_calls = open(wopt_old_log, encoding="utf-8").read().splitlines()
        assert len(old_calls) == 2 and "one-caller-inline-max-function-size" not in old_calls[1] and "--skip-pass" not in old_calls[1], f"unexpected old fallback calls: {old_calls}"

    # Run sequentially in-process so os.environ / stdout / stderr redirection is race-free
    # (all pionc calls on tiny_wasm total ~0.3s).
    case5a_dbg_plain()
    case1_rel_opt()
    my_web_wasm = case2_rel_def()
    case3_no_opt()
    case4_missing_opt()

    # A SIMD input can require explicit validation features even without a target_features section.
    optimize = cli["_run_wasm_opt"]
    simd = os.path.join(td, "simd.wasm")
    # () -> v128, returning i32x4.splat(0)
    module = bytes.fromhex("0061736d01000000 0105016000017b 03020100 0a080106004100fd110b")
    open(simd, "wb").write(module)
    simd_opt = os.path.join(td, "wasm-opt-simd")
    write_exec(simd_opt, f"""#!{sys.executable}
import sys, shutil
if '--enable-simd' not in sys.argv:
    sys.exit('[wasm-validator error in function 0] all used features should be allowed')
i = sys.argv.index('-o')
shutil.copyfile(sys.argv[i - 1], sys.argv[i + 1])
""")
    ok, err = optimize(simd_opt, simd)
    assert ok and open(simd, "rb").read() == module, err
    write_exec(simd_opt, f"""#!{sys.executable}
import sys
sys.exit('[wasm-validator error in function 0] invalid module')
""")
    ok, err = optimize(simd_opt, simd)
    assert not ok and "invalid module" in err and open(simd, "rb").read() == module
    real_opt = shutil.which("wasm-opt") or shutil.which("moon-wasm-opt")
    if real_opt:
        ok, err = optimize(real_opt, simd)
        assert ok, err

    case5b_dbg_opt()
    case6a_dbg_mid()
    case6b_dbg_old()

    # 7. Fail-closed invalid PION_WASM_OPT on --debug --opt leaves existing out_dir untouched
    e7 = base_env.copy()
    e7["PION_WASM_OPT"] = os.path.join(td, "no_such_wasm_opt")
    rc, d, _ = run_cli(["web", "build", "--pkg", tiny_pkg, "--out", dbg_opt_out, "--debug", "--opt", "--json"], e7)
    assert rc != 0 and d["ok"] is False and "PION_WASM_OPT" in d.get("error", ""), f"invalid PION_WASM_OPT should fail closed: {d}"

    # 8. Optional esbuild JS minification (success, exact filenames, --no-minify-js, INVAR_WEB_JS_MINIFY=0, missing, fail-closed, atomic failure, web check --minify-js)
    esb_log = os.path.join(td, "esb.log")
    esb_spy = os.path.join(td, "esbuild-spy")
    write_exec(esb_spy, f"""#!{sys.executable}
import os, sys
args = sys.argv[1:]
with open({esb_log!r}, 'a', encoding='utf-8') as f:
    f.write(os.path.basename(args[0]) + '\\n')
assert '--minify' in args and '--target=es2022' in args, f'bad esbuild args: {{args}}'
src = args[0]
out = [a.split('=', 1)[1] for a in args if a.startswith('--outfile=')][0]
txt = open(src, 'r', encoding='utf-8').read()
lines = [ln.strip() for ln in txt.splitlines() if ln.strip() and not ln.strip().startswith('//')]
open(out, 'w', encoding='utf-8').write('/*min*/\\n' + '\\n'.join(lines) + '\\n')
""")

    # Both the CLI and the compiler normally discover tools. Check the real release path.
    ambient = os.path.join(td, "ambient")
    moon = os.path.join(td, ".moon", "bin")
    os.makedirs(ambient)
    os.makedirs(moon)
    marker = os.path.join(td, "unexpected-tool")
    for directory, tool in [(ambient, "wasm-opt"), (ambient, "esbuild"), (ambient, "brotli"), (moon, "moon-wasm-opt")]:
        write_exec(os.path.join(directory, tool), f"#!{sys.executable}\nopen({marker!r}, 'w').close()\nraise SystemExit(1)\n")
    env = dict(base_env, HOME=td, PATH=ambient + os.pathsep + base_env["PATH"], PION_CACHE_DIR=os.path.join(td, "cas_fixed"))
    env.pop("INVAR_WEB_BROTLI")
    fixed = ["web", "build", "--pkg", tiny_pkg, "--out", os.path.join(td, "fixed"), "--no-auto-tools", "--json"]
    rc, d, _ = run_cli(fixed + ["--precompress"], env)
    assert rc == 0 and not os.path.exists(marker), d
    assert all(d[key] == "--no-auto-tools" for key in ("wasm_opt_skipped", "js_minify_skipped", "brotli_skipped")), d
    rc, d, _ = run_cli(fixed + ["--minify-js"], env)
    assert rc != 0 and "INVAR_ESBUILD" in d["error"], d
    env.update(PION_WASM_OPT=wopt_spy, INVAR_ESBUILD=esb_spy, WOPT_SPY_LOG=os.path.join(td, "fixed.log"))
    rc, d, _ = run_cli(fixed, env)
    assert rc == 0 and d["wasm_opt_by"] == "pionc" and d["js_minify_ran"] and not os.path.exists(marker), d
    os.remove(esb_log)

    esb_fail_mid = os.path.join(td, "esbuild-fail-mid")
    write_exec(esb_fail_mid, f"""#!{sys.executable}
import sys
args = sys.argv[1:]
src = args[0]
out = [a.split('=', 1)[1] for a in args if a.startswith('--outfile=')][0]
if src.endswith('pion_host_bridge.mjs'):
    sys.stderr.write('simulated esbuild failure on second file\\n')
    sys.exit(1)
open(out, 'w', encoding='utf-8').write('/*partial*/\\n')
""")

    js_out = os.path.join(td, "js_min_out")
    e_esb = base_env.copy()
    e_esb["INVAR_ESBUILD"] = esb_spy
    rc, d, _ = run_cli(["web", "build", "--pkg", tiny_pkg, "--out", js_out, "--prebuilt-wasm", my_web_wasm, "--no-size-report", "--json"], e_esb)
    assert rc == 0 and d["ok"] is True and d["js_minify_ran"] is True and "js_minify_skipped" not in d, f"esbuild minify failed: {d}"
    assert d["js_bytes"] < orig_js_total, f"expected smaller js_bytes ({d['js_bytes']} vs {orig_js_total})"
    for f in orig_js_files:
        p = os.path.join(js_out, f)
        assert os.path.isfile(p) and open(p, "rb").read().startswith(b"/*min*/\n"), f"expected minified {f}"
        if os.name == "posix":
            src_mode = stat.S_IMODE(os.stat(os.path.join(invar_root, "web", f)).st_mode)
            dst_mode = stat.S_IMODE(os.stat(p).st_mode)
            assert dst_mode == src_mode, f"minified {f} mode regressed: got {oct(dst_mode)}, want {oct(src_mode)}"
            if src_mode & 0o044:
                assert (dst_mode & 0o044) != 0, f"minified {f} mode unexpectedly private: {oct(dst_mode)}"
    esb_lines = open(esb_log, encoding="utf-8").read().splitlines()
    assert len(esb_lines) == len(orig_js_files), f"expected {len(orig_js_files)} esbuild runs, got {len(esb_lines)}"
    assert set(esb_lines) == set(orig_js_files)

    # Atomic staging: mid-failure must NOT clobber existing js_out/host.js or leave .invar_jsmin_* temp files
    host_before = hashlib.sha256(open(os.path.join(js_out, "host.js"), "rb").read()).hexdigest()
    e_fail = base_env.copy()
    e_fail["INVAR_ESBUILD"] = esb_fail_mid
    rc, d, _ = run_cli(["web", "build", "--pkg", tiny_pkg, "--out", js_out, "--prebuilt-wasm", my_web_wasm, "--json"], e_fail)
    assert rc != 0 and d["ok"] is False and d.get("js_minify_ran") is False, f"mid-failure should fail: {d}"
    host_after = hashlib.sha256(open(os.path.join(js_out, "host.js"), "rb").read()).hexdigest()
    assert host_before == host_after, "mid-failure clobbered existing host.js"
    assert not any(n.startswith(".invar_jsmin_") for n in os.listdir(js_out)), "leftover .invar_jsmin_ temp file"

    # --no-minify-js & INVAR_WEB_JS_MINIFY=0 skip esbuild
    open(esb_log, "w").close()
    rc, d, _ = run_cli(["web", "build", "--pkg", tiny_pkg, "--out", js_out, "--prebuilt-wasm", my_web_wasm, "--no-minify-js", "--no-size-report", "--json"], e_esb)
    assert rc == 0 and d["ok"] is True and d["js_minify_ran"] is False and d.get("js_minify_skipped") == "--no-minify-js", f"--no-minify-js wrong: {d}"
    assert d["js_bytes"] == orig_js_total and open(esb_log, encoding="utf-8").read().splitlines() == []

    e_nojs = e_esb.copy()
    e_nojs["INVAR_WEB_JS_MINIFY"] = "0"
    rc, d, _ = run_cli(["web", "build", "--pkg", tiny_pkg, "--out", js_out, "--prebuilt-wasm", my_web_wasm, "--no-size-report", "--json"], e_nojs)
    assert rc == 0 and d["ok"] is True and d["js_minify_ran"] is False and d.get("js_minify_skipped") == "INVAR_WEB_JS_MINIFY=0", f"INVAR_WEB_JS_MINIFY=0 wrong: {d}"
    assert open(esb_log, encoding="utf-8").read().splitlines() == []

    # Missing esbuild degrades gracefully for default release build, but explicit --minify-js fails closed
    e_miss_esb = base_env.copy()
    e_miss_esb["PATH"] = node_only_bin
    rc, d, _ = run_cli(["web", "build", "--pkg", tiny_pkg, "--out", js_out, "--prebuilt-wasm", my_web_wasm, "--no-size-report", "--json"], e_miss_esb)
    assert rc == 0 and d["ok"] is True and d["js_minify_ran"] is False and d.get("js_minify_skipped") == "esbuild not found", f"missing esbuild wrong: {d}"
    host_before_req = hashlib.sha256(open(os.path.join(js_out, "host.js"), "rb").read()).hexdigest()
    rc, d, _ = run_cli(["web", "build", "--pkg", tiny_pkg, "--out", js_out, "--prebuilt-wasm", my_web_wasm, "--minify-js", "--json"], e_miss_esb)
    assert rc != 0 and d["ok"] is False and "esbuild" in d.get("error", ""), f"explicit --minify-js with missing esbuild must fail closed: {d}"
    assert hashlib.sha256(open(os.path.join(js_out, "host.js"), "rb").read()).hexdigest() == host_before_req
    rc, d, _ = run_cli(["web", "check", "--pkg", tiny_pkg, "--prebuilt-wasm", my_web_wasm, "--minify-js", "--json"], e_miss_esb)
    assert rc != 0 and d["ok"] is False and "esbuild" in d.get("error", ""), f"web check --minify-js with missing esbuild must fail closed: {d}"
    rc, d, _ = run_cli(["web", "build", "--pkg", tiny_pkg, "--out", js_out, "--prebuilt-wasm", my_web_wasm, "--minify-js", "--json"], e_nojs)
    assert rc != 0 and d["ok"] is False and "INVAR_WEB_JS_MINIFY=0" in d.get("error", ""), f"--minify-js + INVAR_WEB_JS_MINIFY=0 must fail closed: {d}"

    # Invalid INVAR_ESBUILD fails closed without touching out_dir
    host_before2 = hashlib.sha256(open(os.path.join(js_out, "host.js"), "rb").read()).hexdigest()
    e_bad_esb = base_env.copy()
    e_bad_esb["INVAR_ESBUILD"] = os.path.join(td, "no_such_esbuild")
    rc, d, _ = run_cli(["web", "build", "--pkg", tiny_pkg, "--out", js_out, "--prebuilt-wasm", my_web_wasm, "--json"], e_bad_esb)
    assert rc != 0 and d["ok"] is False and "INVAR_ESBUILD" in d.get("error", ""), f"invalid INVAR_ESBUILD should fail closed: {d}"
    assert hashlib.sha256(open(os.path.join(js_out, "host.js"), "rb").read()).hexdigest() == host_before2

    # --debug skips JS minification by default, --debug --minify-js enables it
    open(esb_log, "w").close()
    rc, d, _ = run_cli(["web", "build", "--pkg", tiny_pkg, "--out", js_out, "--prebuilt-wasm", my_web_wasm, "--debug", "--no-size-report", "--json"], e_esb)
    assert rc == 0 and d["ok"] is True and d["js_minify_ran"] is False and open(esb_log, encoding="utf-8").read().splitlines() == []
    rc, d, _ = run_cli(["web", "build", "--pkg", tiny_pkg, "--out", js_out, "--prebuilt-wasm", my_web_wasm, "--debug", "--minify-js", "--no-size-report", "--json"], e_esb)
    esb_lines2 = open(esb_log, encoding="utf-8").read().splitlines()
    assert rc == 0 and d["ok"] is True and d["js_minify_ran"] is True and len(esb_lines2) == len(orig_js_files)
    assert set(esb_lines2) == set(orig_js_files)

    # invar web check --minify-js validates minified JS with node --check
    rc, d, _ = run_cli(["web", "check", "--pkg", tiny_pkg, "--prebuilt-wasm", my_web_wasm, "--minify-js", "--no-size-report", "--json"], e_esb)
    assert rc == 0 and d["ok"] is True and d["js_minify_ran"] is True and d["js_errors"] == [], f"web check --minify-js failed: {d}"

    # invar doctor reports web.esbuild & web.wasm_opt and flags invalid overrides
    e_doc = base_env.copy()
    e_doc["PION_WASM_OPT"] = wopt_spy
    e_doc["INVAR_ESBUILD"] = esb_spy
    rc, d, _ = run_cli(["doctor", "--json"], e_doc)
    assert rc == 0 and d["ok"] is True and d["web"]["wasm_opt"] == wopt_spy and d["web"]["esbuild"] == esb_spy, f"doctor valid overrides failed: {d}"
    # Real subprocess CLI smoke (non-zero exit code + JSON error report)
    rc, d, _ = run_cli(["doctor", "--json"], e_bad_esb, subprocess_mode=True)
    assert rc != 0 and d["ok"] is False and any("INVAR_ESBUILD" in x for x in d["issues"]), f"doctor invalid INVAR_ESBUILD failed: {d}"

    # Verify INVAR_ROOT/web/* sources were never modified
    for f, b in orig_js_bytes.items():
        assert open(os.path.join(invar_root, "web", f), "rb").read() == b, f"web/{f} source was modified!"

print("OK: web build --opt (single wasm-opt, fallback, status) & optional esbuild JS minification")
PY
) > "$TMP/log_step8c.txt" 2>&1 &
PID_STEP8C=$!
fi

if cli_runs rest; then
(
set -euo pipefail
SECONDS=0; trap 'cli_timing cli-step11 "$?"' EXIT
run_step11_shot
) > "$TMP/log_step11.txt" 2>&1 &
PID_STEP11=$!

(
set -euo pipefail
SECONDS=0; trap 'cli_timing cli-step13 "$?"' EXIT
echo "=== 13. invar docs (topics/catalog/design/symbols/search/misses) ==="
python3 -B - "$INVAR_RUN" <<'PY'
import contextlib, importlib.machinery, importlib.util, io, json, os, re, subprocess, sys

invar_cli = sys.argv[1]
LOC = re.compile(r"^[^:\s]+:\d+$")

# Verify real CLI subprocess entrypoint across all modes (topics, topic, symbol, search, miss exit 1),
# then run the full assertion matrix in-process with a read-only symbol-scan cache to avoid spawning
# 36 cold Python interpreters that each rescan all 57 packages on disk.
_SUBPROC_CASES = {
    (),
    ("desktop",),
    ("catalog",),
    ("PageShell",),
    ("search", "liquid", "bottom", "tabs"),
    ("keyd",),
}
_loader = importlib.machinery.SourceFileLoader("invar_cli_docs_test", invar_cli)
_spec = importlib.util.spec_from_loader("invar_cli_docs_test", _loader)
_mod = importlib.util.module_from_spec(_spec)
_loader.exec_module(_mod)
_parser = _mod.build_parser()
_orig_scan_symbols = _mod._docs_scan_symbols
_sym_cache = {}
def _cached_scan_symbols(pkgs):
    key = tuple(pkgs)
    if key not in _sym_cache:
        _sym_cache[key] = _orig_scan_symbols(pkgs)
    return _sym_cache[key]
_mod._docs_scan_symbols = _cached_scan_symbols

def docs(*argv):
    if argv in _SUBPROC_CASES:
        r = subprocess.run([sys.executable, os.environ["INVAR_RUN"], "docs", *argv, "--json"], capture_output=True, text=True)
        return r.returncode, json.loads(r.stdout)
    ns = _parser.parse_args(["docs", *argv, "--json"])
    buf = io.StringIO()
    with contextlib.redirect_stdout(buf):
        rc = _mod.cmd_docs(ns)
    return rc, json.loads(buf.getvalue())

rc, d = docs()
names = {t["name"] for t in d["topics"]}
aliases = {a for t in d["topics"] for a in t["aliases"]}
assert rc == 0 and d["ok"] is True and d["mode"] == "topics", d
assert names == {"rules", "desktop", "design", "catalog", "cli", "packages"} and {"agents", "lg", "host", "window"} <= aliases, d["topics"]
rc, dd = docs("desktop")
assert rc == 0 and dd["ok"] and all(s["file"] == "packages/host/DESKTOP.md" for s in dd["sections"]), dd
rc, dh = docs("host")
assert rc == 0 and dh["ok"] and [s["heading"] for s in dh["sections"]] == [s["heading"] for s in dd["sections"]], dh
print("OK: invar docs lists built-in topics %s" % sorted(names))

rc, d = docs("catalog")
heads = [s["heading"] for s in d["sections"]]
assert rc == 0 and d["ok"] and all(LOC.match(s["loc"]) for s in d["sections"]), d
assert any("<lg::PageShell>" in h for h in heads) and any("liquid_bottom_tabs_node" in h for h in heads), heads
assert all(s["file"] == "packages/lg/CATALOG.md" for s in d["sections"])
rc, d2 = docs("lg", "--toc")
assert rc == 0 and [s["heading"] for s in d2["sections"]] == heads and "body" not in d2["sections"][0], d2
print("OK: invar docs catalog (%d sections, alias lg + --toc)" % len(heads))

rc, d = docs("design")
assert rc == 0 and d["ok"] and sum(1 for s in d["sections"] if s["heading"].startswith("Law ")) == 5, d
rc, d = docs("design", "law 2")
assert rc == 0 and len(d["sections"]) == 1 and d["sections"][0]["loc"].startswith("packages/lg/DESIGN.md:"), d
assert "Glass-on-Glass" in d["sections"][0]["heading"] and d["sections"][0]["body"], d
print("OK: invar docs design (5 laws, heading filter -> %s)" % d["sections"][0]["loc"])

rc, d = docs("rules", "scrolling")
assert rc == 0 and d["sections"][0]["file"] == "AGENTS.md" and "<lg::PageShell" in d["sections"][0]["body"], d
# Headings inside fenced code (e.g. `# Unified invar CLI`) are not sections.
rc, d = docs("agents")
assert rc == 0 and not any(s["heading"].startswith("Unified invar CLI") for s in d["sections"]), d
rc, d = docs("cli", "shot")
assert rc == 0 and d["sections"][0]["heading"] == "invar shot" and "--all" in d["sections"][0]["body"], d
assert d["sections"][0]["loc"].startswith("scripts/invar:"), d
rc, d = docs("packages")
pk = {s["heading"]: s for s in d["sections"]}
assert rc == 0 and {"ui", "lg", "signals", "film"} <= set(pk) and "README.md:" in pk["signals"]["body"], d
print("OK: invar docs rules/cli/packages (%d packages)" % len(pk))

def sym(name, *extra):
    rc, d = docs(name, *extra)
    assert rc == 0 and d["ok"] and d["mode"] == "symbol", (name, d)
    for s in d["symbols"]:
        assert LOC.match(s["loc"]) and s["loc"] == "%s:%d" % (s["file"], s["line"]) and s["signature"], s
    return d

d = sym("PageShell")
assert d["matches"] and d["matches"][0]["loc"].startswith("packages/lg/CATALOG.md:"), d
top = d["symbols"][0]
assert top["qualified"] == "lg::PageShell" and top["file"].startswith("packages/lg/src/") and top["doc"], top
assert "pub fn PageShell(" in top["signature"] and "bottom_edge_blur" in top["signature"], top
print("OK: invar docs PageShell -> CATALOG %s + %s" % (d["matches"][0]["loc"], top["loc"]))

d = sym("Keyed")
top = d["symbols"][0]
assert top["qualified"] == "signals::Keyed" and top["kind"] == "struct" and top["signature"].startswith("pub struct Keyed"), top
assert any(s["name"] == "Keyed::set" for s in d["symbols"]), d["symbols"]
d = sym("TaskEpoch", "--pkg", "ui")
assert d["symbols"][0]["kind"] == "struct" and "PendingTask" in d["symbols"][0]["doc"], d
# pub use re-exports in packages/ui transparently resolve type, methods, and docs from sub-packages.
d = sym("ShaderSource", "--pkg", "ui")
assert d["symbols"][0]["qualified"] == "ui::ShaderSource" and d["symbols"][0]["reexport_of"] == "shader_source::ShaderSource" and d["symbols"][0]["file"] == "packages/shader_source/src/shader_source.pion", d
assert any(s["qualified"] == "ui::ShaderSource::lint_portable" and s["reexport_of"] == "shader_source::ShaderSource::lint_portable" for s in d["symbols"]), d["symbols"]
d = sym("Context", "--pkg", "ui")
assert d["symbols"][0]["qualified"] == "ui::Context" and d["symbols"][0]["reexport_of"] == "ui_context::Context" and d["symbols"][0]["file"] == "packages/ui_context/src/context.pion", d
assert any(s["qualified"] == "ui::Context::provide_by" and s["reexport_of"] == "ui_context::Context::provide_by" for s in d["symbols"]), d["symbols"]
d = sym("liquid_bottom_tabs")
assert d["matches"] and any(s["name"] == "liquid_bottom_tabs_node" for s in d["symbols"]), d
d = sym("assert_apple_ui")
assert d["symbols"][0]["loc"].startswith("packages/lg/src/") and "assert_ui_craft" in d["symbols"][0]["doc"], d
print("OK: invar docs Keyed/TaskEpoch/liquid_bottom_tabs/assert_apple_ui (%s)" % d["symbols"][0]["loc"])

rc, d = docs("search", "liquid", "bottom", "tabs")
assert rc == 0 and d["ok"] and d["mode"] == "search" and 0 < len(d["matches"]) <= 30, d
for m in d["matches"]:
    assert LOC.match(m["loc"]), m
assert any(m["type"] == "symbol" and m["name"] == "liquid_bottom_tabs_node" for m in d["matches"]), d
assert any(m["type"] == "section" and m["topic"] == "catalog" for m in d["matches"]), d
rc, d2 = docs("--search", "liquid bottom tabs", "--limit", "2")
assert rc == 0 and len(d2["matches"]) == 2 and d2["truncated"] is True and d2["total"] == d["total"], d2
print("OK: invar docs search liquid bottom tabs (%d of %d results, AND-matched)" % (len(d["matches"]), d["total"]))

# One-line bodies / trailing comments never pull the next declaration into a signature.
d = sym("set_stream_audio", "--pkg", "ui")
sig = d["symbols"][0]["signature"]
assert d["symbols"][0]["name"] == "Tester::set_stream_audio" and "\n" not in sig and sig.endswith("-> Unit"), sig
assert "set_stream_audio_clock" not in sig and "///" not in sig and "{" not in sig, sig
# Bare `///|` block separators are not documentation.
rc, d = docs("search", "tester", "--pkg", "ui", "--limit", "200")
assert rc == 0 and d["matches"] and not any(m["doc"].strip() == "|" for m in d["matches"]), d
rc, d = docs("Tester::set_stream_audio_clock", "--pkg", "ui")
assert rc == 0 and d["symbols"][0]["doc"] and not any(l.strip() == "|" for l in d["symbols"][0]["doc"].splitlines()), d
# --pkg: de-duplicated, accepts packages/<name>, rejects traversal.
rc, d1 = docs("Keyed", "--pkg", "signals")
rc2, d2 = docs("Keyed", "--pkg", "signals", "--pkg", "packages/signals", "--pkg", "signals")
assert rc == rc2 == 0 and [s["loc"] for s in d1["symbols"]] == [s["loc"] for s in d2["symbols"]], (d1, d2)
# --topic scopes search to that topic only; --pkg alone scopes it to those packages' symbols.
rc, d = docs("--topic", "rules", "--search", "scrolling")
assert rc == 0 and d["matches"] and all(m["type"] == "section" and m["topic"] == "rules" for m in d["matches"]), d
rc, d = docs("search", "keyed", "--pkg", "signals")
assert rc == 0 and d["matches"] and all(m["type"] == "symbol" and m["pkg"] == "signals" for m in d["matches"]), d
# Terminology bridge regression queries (CSS/SwiftUI/Flutter terms -> Invar layout primitives).
def _search_names(*words, limit=10):
    rc, d = docs("search", *words, "--limit", str(limit))
    assert rc == 0 and d["ok"] and d["matches"], (words, rc, d)
    return [m.get("name") for m in d["matches"] if m["type"] == "symbol"], d

names, d = _search_names("align", "labels", "column", "same", "width")
assert names[0] == "View::tracks", (names, d)
names, d = _search_names("first", "line", "icon", "align")
assert names[0] == "View::lines_up_first_line", (names, d)
names, d = _search_names("truncate", "ellipsis")
assert names[0] == "View::allow_ellipsis" and {"View::shorter", "WordsLook::one_line", "View::words"} & set(names[:10]), (names, d)
names, d = _search_names("min-content")
assert names[0] == "View::tracks" and {"View::min_width", "View::keeps_held"} & set(names[:5]), (names, d)
names, d = _search_names("display", "none", "hide")
assert names[0] == "View::laid_nowhere" and "View::hides" in names[:5], (names, d)
names, d = _search_names("measure", "text", "width", limit=10)
assert names[0] == "View::tracks" and "measure_text_width" in names[:5], (names, d)
# Exact-identifier priority (case-sensitive before case-insensitive) and scope-aware compat handling.
for q, want in (
    (("--pkg", "view", "--search", "view::View::align_items", "--limit", "1"), "view::View::align_items"),
    (("search", "ui::measure_text_width", "--limit", "1"), "ui::measure_text_width"),
    (("search", "view::View::on_visibility", "--limit", "1"), "view::View::on_visibility"),
    (("search", "view::View::lines_up_first_line", "--limit", "1"), "view::View::lines_up_first_line"),
    (("search", "View::tracks", "--limit", "1"), "view::View::tracks"),
    (("search", "view::Tracks", "--limit", "1"), "view::Tracks"),
    (("search", "view::View::tracks", "--limit", "1"), "view::View::tracks"),
    (("search", "headless::overlay", "--limit", "1"), "headless::overlay"),
    (("search", "headless::Overlay", "--limit", "1"), "headless::Overlay"),
    (("--pkg", "ui", "--search", "measure text width", "--limit", "1"), "ui::measure_text_width"),
):
    rc, d = docs(*q)
    assert rc == 0 and d["ok"] and d["matches"] and d["matches"][0]["qualified"] == want, (q, rc, d)
# Strict AND contract: any uncovered word (even with phrase/term/topic/pkg hits) must exit 1.
for bad in (
    ("search", "gap", "zzqqxx"),
    ("search", "first", "line", "zzqqxx"),
    ("search", "display-none-zzqqxx"),
    ("search", "foo", "bar", "zzqqxx"),
    ("search", "liquid", "bottom", "tabs", "zzqqxx"),
    ("--topic", "rules", "--search", "render thread zzqqxx"),
    ("--pkg", "signals", "--search", "keyed signals zzqqxx"),
):
    rc, d = docs(*bad)
    assert rc == 1 and d["ok"] is False and "matches" not in d and "matches all of" in d["error"], (bad, rc, d)
# File-header `///| <prose>` blocks must never attach across a blank line to constants beneath them.
for pkg in ("glass", "player", "skia"):
    rc, d = docs("search", "topologically", "--pkg", pkg)
    assert rc == 1 and d["ok"] is False and "matches all of" in d["error"], (pkg, rc, d)
# `view::GlyphAt` keeps its full contiguous doc comment.
rc, d = docs("view::GlyphAt", "--pkg", "view")
assert rc == 0 and "- `index`" in d["symbols"][0]["doc"] and "- `line_x`" in d["symbols"][0]["doc"], d
print("OK: invar docs search terminology bridge, strict AND, exact-id priority, file-header boundary")
print("OK: invar docs one-line signatures, ///| separators, --pkg dedup, --topic/--pkg search scope")

for argv in (("NoSuchSymbolXyz",), ("--topic", "nosuchtopic"), ("catalog", "zzzz-no-heading"), ("search", "zzqqxx-none"), ("Keyed", "--pkg", "nosuchpkg"), ("search",),
             ("Keyed", "--pkg", "../signals"), ("Keyed", "--pkg", "packages/../signals"), ("Keyed", "--limit", "0"),
             ("search", "keyed", "--limit", "-1"), ("--topic", "nosuchtopic", "--search", "scrolling")):
    rc, d = docs(*argv)
    assert rc == 1 and d["ok"] is False and d["error"], (argv, rc, d)
rc, d = docs("keyd")
assert rc == 1 and "keyed" in d["suggestions"], d
print("OK: invar docs misses exit 1 with ok=false and suggestions (%s)" % d["suggestions"][:3])
PY

echo "=== 13b. invar shot --all (mock shot binary: one list, 3x default, per-preset dirs, failure, exclusivity) ==="
python3 -B - "$INVAR_RUN" "$TMP/shot_all" <<'PY'
import json, os, stat, subprocess, sys

invar_cli, work = sys.argv[1], sys.argv[2]
os.makedirs(work, exist_ok=True)
mock = os.path.join(work, "mock_shots")
calls = os.path.join(work, "calls.log")
with open(mock, "w") as f:
    f.write(r'''#!/usr/bin/env python3
import os, struct, sys, zlib
log = os.environ["MOCK_SHOT_LOG"]
only = os.environ.get("INVAR_LG_ONLY", "")
with open(log, "a") as f:
    f.write("%s|%s|%s\n" % ("list" if os.environ.get("INVAR_LG_LIST") else "run", only, os.environ.get("INVAR_LG_SCALE", "")))
if os.environ.get("INVAR_LG_LIST"):
    print("shots presets: alpha, beta-film, gamma")
    sys.exit(0)
if only == os.environ.get("MOCK_SHOT_FAIL"):
    print("shots: %s/%s.png failed" % (os.environ["INVAR_LG_OUT"], only))
    sys.exit(1)
scale = int(float(os.environ.get("INVAR_LG_SCALE") or "2"))
def png(path, w, h):
    raw = b"".join(b"\x00" + b"\x00\x00\x00\xff" * w for _ in range(h))
    def chunk(t, d):
        return struct.pack(">I", len(d)) + t + d + struct.pack(">I", zlib.crc32(t + d) & 0xffffffff)
    with open(path, "wb") as f:
        f.write(b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, 6, 0, 0, 0)) + chunk(b"IDAT", zlib.compress(raw)) + chunk(b"IEND", b""))
out = os.environ["INVAR_LG_OUT"]
for mode in ("light", "dark"):
    png(os.path.join(out, "%s-%s.png" % (only, mode)), 4 * scale, 3 * scale)
if only == "beta-film":
    with open(os.path.join(out, "beta-film.mp4"), "wb") as f:
        f.write(b"\x00\x00\x00\x18ftypmp42")
if only in ("alpha", "gamma"):
    png(os.path.join(out, "shared.png"), 1, 1)  # same file name from two presets
print("shots: done")
''')
os.chmod(mock, os.stat(mock).st_mode | stat.S_IXUSR)

def run(*argv, **extra_env):
    env = dict(os.environ, MOCK_SHOT_LOG=calls, PIONC="/nonexistent/pionc", **extra_env)
    if os.path.exists(calls):
        os.unlink(calls)
    r = subprocess.run([sys.executable, invar_cli, "shot", *argv], capture_output=True, text=True, env=env)
    log = open(calls).read().splitlines() if os.path.exists(calls) else []
    return r.returncode, r.stdout, log

out = os.path.normpath(os.path.join(work, "out"))
rc, so, log = run("--all", "--prebuilt-bin", mock, "--out", out, "--json")
d = json.loads(so)
assert rc == 0 and d["ok"] is True and d["build_ms"] == 0 and os.path.normpath(d["out_dir"]) == out, d
assert log == ["list||3", "run|alpha|3", "run|beta-film|3", "run|gamma|3"], log
assert [p["preset"] for p in d["presets"]] == ["alpha", "beta-film", "gamma"] and all(p["ok"] for p in d["presets"]), d
by = {p["preset"]: p for p in d["presets"]}
assert [len(by[k]["pngs"]) for k in ("alpha", "beta-film", "gamma")] == [3, 2, 3] and len(d["pngs"]) == 8 and len(d["mp4s"]) == 1, d
for name, p in by.items():
    assert p["out_dir"] == os.path.join(out, name), p
    assert all(os.path.dirname(f["file"]) == p["out_dir"] and os.path.isfile(f["file"]) for f in p["pngs"] + p["mp4s"]), p
assert all((p["width"], p["height"]) == (12, 9) for p in d["pngs"] if not p["file"].endswith("shared.png")), d["pngs"]
assert by["beta-film"]["mp4s"][0]["file"] == os.path.join(out, "beta-film", "beta-film.mp4"), by["beta-film"]
# Two presets writing the same file name stay isolated and both succeed.
assert os.path.isfile(os.path.join(out, "alpha", "shared.png")) and os.path.isfile(os.path.join(out, "gamma", "shared.png"))
assert not [f for f in os.listdir(out) if f.endswith((".png", ".mp4"))], os.listdir(out)
assert all(set(p) >= {"preset", "ok", "run_ms", "pngs", "mp4s", "error"} for p in d["presets"]), d
assert set(d) >= {"ok", "out_dir", "build_ms", "total_run_ms", "presets", "pngs", "mp4s"}, d
print("OK: invar shot --all renders 3 presets into <out>/<preset>/ at default scale 3 with 1 list call and 0 builds (%d PNGs, %d MP4; shared.png isolated)" % (len(d["pngs"]), len(d["mp4s"])))

rc, so, log = run("--all", "--scale", "1", "--prebuilt-bin", mock, "--out", out, "--json")
d = json.loads(so)
assert rc == 0 and all(l.endswith("|1") for l in log), log
assert all((p["width"], p["height"]) == (4, 3) for p in d["pngs"] if not p["file"].endswith("shared.png")), d
# Re-rendering into the same --out still reports every preset's files (rewritten this run), none stale.
assert len(d["pngs"]) == 8 and all(p["ok"] for p in d["presets"]), d
rc, so, log = run("--only", "alpha", "--prebuilt-bin", mock, "--out", out, "--json")
assert rc == 0 and log == ["run|alpha|"], log  # single-preset default stays untouched (no forced scale)
print("OK: invar shot --all honours --scale 1; plain --only keeps the preset's own default scale")

rc, so, log = run("--all", "--prebuilt-bin", mock, "--out", os.path.join(work, "out_fail"), "--json", MOCK_SHOT_FAIL="beta-film")
d = json.loads(so)
by = {p["preset"]: p for p in d["presets"]}
assert rc != 0 and d["ok"] is False and d["failed"] == ["beta-film"], d
assert by["alpha"]["ok"] and by["gamma"]["ok"] and len(d["pngs"]) == 6 and by["beta-film"]["pngs"] == [], d
assert by["beta-film"]["ok"] is False and "beta-film.png failed" in by["beta-film"]["error"], by["beta-film"]
assert len(log) == 4, log  # a failed preset does not stop the remaining presets
print("OK: invar shot --all keeps going past a failed preset and reports it (exit %d)" % rc)

for extra in (("--only", "alpha"), ("--list",)):
    rc, so, log = run("--all", *extra, "--prebuilt-bin", mock, "--out", out, "--json")
    d = json.loads(so)
    assert rc != 0 and d["ok"] is False and "--all cannot be combined" in d["error"] and log == [], (extra, d, log)
print("OK: invar shot --all rejects --only/--list before running anything")
PY
) > "$TMP/log_step13.txt" 2>&1 &
PID_STEP13=$!

(
set -euo pipefail
SECONDS=0; trap 'cli_timing cli-step9 "$?"' EXIT
echo "=== 9. invar diff --json --out --sbs (synthetic PNGs) ==="
python3 - "$TMP" << 'PYEOF'
import os, struct, sys, zlib

def write_png(path, w, h, rgba):
    def chunk(ct, body):
        crc = zlib.crc32(body, zlib.crc32(ct)) & 0xFFFFFFFF
        return struct.pack(">I", len(body)) + ct + body + struct.pack(">I", crc)
    raw = bytearray()
    for y in range(h):
        raw.append(0)
        raw.extend(rgba[y*w*4:(y+1)*w*4])
    data = b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, 6, 0, 0, 0)) + chunk(b"IDAT", zlib.compress(bytes(raw))) + chunk(b"IEND", b"")
    with open(path, "wb") as f:
        f.write(data)

tmp = sys.argv[1]
w, h = 16, 16
b1 = bytearray([40, 60, 80, 255] * (w * h))
b2 = bytearray(b1)
# Change 4 pixels at x in [4,5], y in [6,7] with R +100
for y in (6, 7):
    for x in (4, 5):
        o = (y * w + x) * 4
        b2[o] = 140
write_png(os.path.join(tmp, "before.png"), w, h, b1)
write_png(os.path.join(tmp, "after.png"), w, h, b2)
PYEOF

DIFF_JSON="$("$INVAR_RUN" diff "$TMP/before.png" "$TMP/after.png" --out "$TMP/diff.png" --sbs "$TMP/sbs.png" --json)"
assert_py "
import json, os, struct, sys
d = json.loads(sys.argv[1])
tmp = sys.argv[2]
assert d['ok'] is True and d['same_size'] is True
assert d['width'] == 16 and d['height'] == 16
assert d['changed_pixels'] == 4, f'changed_pixels={d}'
assert d['max_delta'] == 100, f'max_delta={d}'
assert d['changed_bbox'] == [4, 6, 2, 2], f'bbox={d}'
assert d['identical'] is False
with open(os.path.join(tmp, 'sbs.png'), 'rb') as f:
    hdr = f.read(24)
sw, sh = struct.unpack('>II', hdr[16:24])
assert sw == 16 * 3 + 8 and sh == 16, f'sbs size={sw}x{sh}'
assert os.path.isfile(os.path.join(tmp, 'diff.png'))
print('OK: diff changed=4, max_delta=100, bbox=[4,6,2,2], sbs=%dx%d' % (sw, sh))
" "$DIFF_JSON" "$TMP"

IDENT_JSON="$("$INVAR_RUN" diff "$TMP/before.png" "$TMP/before.png" --json)"
assert_py "
import json, sys
d = json.loads(sys.argv[1])
assert d['ok'] is True and d['identical'] is True and d['changed_pixels'] == 0 and d['max_delta'] == 0
print('OK: diff identical=True')
" "$IDENT_JSON"

python3 "$ROOT/scripts/test-invar-diff.py"
) > "$TMP/log_step9.txt" 2>&1 &
PID_STEP9=$!

(
set -euo pipefail
SECONDS=0; trap 'cli_timing cli-step10 "$?"' EXIT
echo "=== 10. scripts/install.sh symlink verification ==="
INST_BIN="$TMP/bin"
INVAR_BIN_DIR="$INST_BIN" bash "$ROOT/scripts/install.sh" >/dev/null
SYM_JSON="$("$INST_BIN/invar" doctor --json)"
assert_py "
import json, sys
d = json.loads(sys.argv[1])
assert d['ok'] is True
print('OK: installed symlink invar doctor passed')
" "$SYM_JSON"
) > "$TMP/log_step10.txt" 2>&1 &
PID_STEP10=$!

(
set -euo pipefail
SECONDS=0; trap 'cli_timing cli-step12 "$?"' EXIT
echo "=== 12. invar compare (full, multi-ROI @2x + zoom + with-diff, exact luma spread, error gates) ==="
CMP_DIR="$TMP/cmp"
mkdir -p "$CMP_DIR"
python3 - "$CMP_DIR" << 'PYEOF'
import json, os, struct, sys, zlib

def write_png(path, w, h, rgba):
    def chunk(ct, body):
        crc = zlib.crc32(body, zlib.crc32(ct)) & 0xFFFFFFFF
        return struct.pack(">I", len(body)) + ct + body + struct.pack(">I", crc)
    raw = bytearray()
    for y in range(h):
        raw.append(0)
        raw.extend(rgba[y*w*4:(y+1)*w*4])
    data = b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, 6, 0, 0, 0)) + chunk(b"IDAT", zlib.compress(bytes(raw))) + chunk(b"IEND", b"")
    with open(path, "wb") as f:
        f.write(data)

d = sys.argv[1]
w, h = 40, 40
# ref: 95% black (0,0,0) and 5% white (255,255,255) inside ROI [4..24, 4..24] (20x20 = 400 px: 380 black + 20 white)
ref = bytearray([0, 0, 0, 255] * (w * h))
cand = bytearray(ref)
for y in range(4, 24):
    for x in range(4, 24):
        idx = (y - 4) * 20 + (x - 4)
        o = (y * w + x) * 4
        if idx >= 380:
            ref[o:o+4] = bytes([255, 255, 255, 255])
            cand[o:o+4] = bytes([128, 128, 128, 255])
write_png(os.path.join(d, "ref.png"), w, h, ref)
write_png(os.path.join(d, "cand.png"), w, h, cand)
# Mismatched size PNG
small = bytearray([10, 20, 30, 255] * (20 * 20))
write_png(os.path.join(d, "small.png"), 20, 20, small)
with open(os.path.join(d, "rois.json"), "w") as f:
    json.dump([{"name": "top_left", "x": 0, "y": 0, "w": 6, "h": 6}], f)
PYEOF

# 12a. Full image compare (no --roi)
CMP_FULL_OUT="$CMP_DIR/out_full"
CMP_FULL_JSON="$("$INVAR_RUN" compare "$CMP_DIR/ref.png" "$CMP_DIR/cand.png" --out "$CMP_FULL_OUT" --json)"
assert_py "
import json, os, sys
d = json.loads(sys.argv[1])
assert d['ok'] is True and d['same_size'] is True
assert len(d['rois']) == 1 and d['rois'][0]['name'] == 'full'
assert d['rois'][0]['changed_pixels'] == 20
assert os.path.isfile(d['rois'][0]['crop_file'])
assert os.path.isfile(d['sheet_file'])
assert os.path.isfile(d['json_file'])
print('OK: invar compare full-image')
" "$CMP_FULL_JSON"

# 12b. Multi-ROI @2x logical coords + --roi-file + --zoom 2 + --with-diff + exact p99.5-p5 check
CMP_ROI_OUT="$CMP_DIR/out_roi"
CMP_ROI_JSON="$("$INVAR_RUN" compare "$CMP_DIR/ref.png" "$CMP_DIR/cand.png" --out "$CMP_ROI_OUT" --scale 2 --zoom 2 --with-diff --roi-file "$CMP_DIR/rois.json" --roi "panel=2,2,10,10" --json)"
assert_py "
import json, os, struct, sys
d = json.loads(sys.argv[1])
assert d['ok'] is True and len(d['rois']) == 2
r_tl, r_p = d['rois'][0], d['rois'][1]
assert r_tl['name'] == 'top_left' and r_tl['rect_px'] == [0, 0, 12, 12]
assert r_p['name'] == 'panel' and r_p['rect_px'] == [4, 4, 20, 20]
assert r_p['changed_pixels'] == 20 and r_p['total_pixels'] == 400
# ref ROI has 380 black (0) + 20 white (255) -> p5=0.0, p99_5=1.0, spread=1.0
assert abs(r_p['ref_luma']['p5'] - 0.0) < 1e-5 and abs(r_p['ref_luma']['p99_5'] - 1.0) < 1e-5
assert abs(r_p['ref_luma']['spread'] - 1.0) < 1e-5, f'ref spread={r_p[\"ref_luma\"]}'
# cand ROI has 380 black (0) + 20 gray (128) -> p5=0.0, p99_5=128/255, spread=128/255
expected_cand_sp = 128.0 / 255.0
assert abs(r_p['cand_luma']['spread'] - expected_cand_sp) < 1e-4, f'cand spread={r_p[\"cand_luma\"]}'
assert abs(r_p['luma_spread_delta'] - (expected_cand_sp - 1.0)) < 1e-4
# Verify crop_panel.png dimensions: 3 panels of 20*2=40 px + 2*2=4 px red separators = 124 wide, 20 header + 40 = 60 tall
with open(r_p['crop_file'], 'rb') as f:
    hdr = f.read(24)
cw, ch = struct.unpack('>II', hdr[16:24])
assert cw == 124 and ch == 60, f'unexpected crop_panel size: {cw}x{ch}'
assert os.path.isfile(d['sheet_file'])
with open(d['json_file']) as f:
    saved = json.load(f)
assert saved['rois'][1]['changed_pixels'] == 20
print('OK: invar compare multi-ROI @2x + zoom 2 + with-diff + exact luma spread (%dx%d)' % (cw, ch))
" "$CMP_ROI_JSON"

# 12c. Size mismatch exits non-zero by default
if "$INVAR_RUN" compare "$CMP_DIR/ref.png" "$CMP_DIR/small.png" --out "$CMP_DIR/out_mismatch" --json >/dev/null 2>&1; then
  echo "FAIL: invar compare should fail on size mismatch without --allow-size-diff" >&2
  exit 1
fi
echo "OK: invar compare rejects size mismatch"

# 12d. Out-of-bounds ROI exits non-zero
if "$INVAR_RUN" compare "$CMP_DIR/ref.png" "$CMP_DIR/cand.png" --out "$CMP_DIR/out_oob" --roi "bad=30,30,20,20" --json >/dev/null 2>&1; then
  echo "FAIL: invar compare should fail on out-of-bounds ROI" >&2
  exit 1
fi
echo "OK: invar compare rejects out-of-bounds ROI"

# 12e. Malformed --roi syntax exits non-zero
if "$INVAR_RUN" compare "$CMP_DIR/ref.png" "$CMP_DIR/cand.png" --out "$CMP_DIR/out_syntax" --roi "bad_no_equals" --json >/dev/null 2>&1; then
  echo "FAIL: invar compare should fail on malformed --roi syntax" >&2
  exit 1
fi
echo "OK: invar compare rejects malformed --roi syntax"

# 12f. Uncovered hotspot detection & --auto-hotspots 1 auto-cropping
python3 - "$CMP_DIR" << 'PYEOF'
import os, struct, sys, zlib
def write_png(path, w, h, rgba):
    def chunk(ct, body):
        crc = zlib.crc32(body, zlib.crc32(ct)) & 0xFFFFFFFF
        return struct.pack(">I", len(body)) + ct + body + struct.pack(">I", crc)
    raw = bytearray()
    for y in range(h):
        raw.append(0)
        raw.extend(rgba[y*w*4:(y+1)*w*4])
    data = b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, 6, 0, 0, 0)) + chunk(b"IDAT", zlib.compress(bytes(raw))) + chunk(b"IEND", b"")
    with open(path, "wb") as f:
        f.write(data)
d = sys.argv[1]
w, h = 192, 128
b1 = bytearray([20, 20, 20, 255] * (w * h))
b2 = bytearray(b1)
# Put a strong diff block outside user ROI [0,0,64,64] at [128..160, 64..96] (cell [128,64,64,64])
for y in range(64, 96):
    for x in range(128, 160):
        o = (y * w + x) * 4
        b2[o:o+4] = bytes([240, 40, 40, 255])
write_png(os.path.join(d, "hs_ref.png"), w, h, b1)
write_png(os.path.join(d, "hs_cand.png"), w, h, b2)
PYEOF

HS_JSON="$("$INVAR_RUN" compare "$CMP_DIR/hs_ref.png" "$CMP_DIR/hs_cand.png" --out "$CMP_DIR/out_hs" --roi "left=0,0,64,64" --auto-hotspots 1 --json)"
assert_py "
import json, os, sys
d = json.loads(sys.argv[1])
assert d['ok'] is True
hs = d['hotspots']
assert len(hs) >= 1, f'expected hotspot: {d}'
assert hs[0]['rect_px'] == [128, 64, 64, 64], f'wrong hotspot rect: {hs[0]}'
assert hs[0]['covered_by_roi'] is False, f'hotspot should be uncovered: {hs[0]}'
names = [r['name'] for r in d['rois']]
assert names == ['left', 'hotspot_1'], f'expected auto-cropped hotspot_1: {names}'
assert os.path.isfile(d['rois'][1]['crop_file']), 'missing crop_hotspot_1.png'
print('OK: invar compare hotspots + --auto-hotspots 1 (%s)' % os.path.basename(d['rois'][1]['crop_file']))
" "$HS_JSON"

# 12g. Adversarial hotspot test 1: 6 decreasing diff cells, ROIs cover top 5 -> 6th uncovered cell MUST be reported & cropped
python3 - "$CMP_DIR" << 'PYEOF'
import os, struct, sys, zlib
def write_png(path, w, h, rgba):
    def chunk(ct, body):
        crc = zlib.crc32(body, zlib.crc32(ct)) & 0xFFFFFFFF
        return struct.pack(">I", len(body)) + ct + body + struct.pack(">I", crc)
    raw = bytearray()
    for y in range(h):
        raw.append(0)
        raw.extend(rgba[y*w*4:(y+1)*w*4])
    data = b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, 6, 0, 0, 0)) + chunk(b"IDAT", zlib.compress(bytes(raw))) + chunk(b"IEND", b"")
    with open(path, "wb") as f:
        f.write(data)
d = sys.argv[1]
w, h = 384, 128
b1 = bytearray([20, 20, 20, 255] * (w * h))
b2 = bytearray(b1)
# 6 cells across top row: (0,0)..(320,0) with decreasing deltas 220, 190, 160, 130, 100, 70
for ci, delta in enumerate([220, 190, 160, 130, 100, 70]):
    x0 = ci * 64
    for y in range(10, 54):
        for x in range(x0 + 10, x0 + 54):
            o = (y * w + x) * 4
            b2[o] = 20 + delta
write_png(os.path.join(d, "hs6_ref.png"), w, h, b1)
write_png(os.path.join(d, "hs6_cand.png"), w, h, b2)

# Half-cell adversarial image: diff in x=0..32, ROI covers x=32..64 (50% area, 0% diff pixels)
b3 = bytearray([20, 20, 20, 255] * (128 * 64))
b4 = bytearray(b3)
for y in range(64):
    for x in range(32):
        o = (y * 128 + x) * 4
        b4[o] = 240
write_png(os.path.join(d, "half_ref.png"), 128, 64, b3)
write_png(os.path.join(d, "half_cand.png"), 128, 64, b4)

# Empty ROI file
with open(os.path.join(d, "empty_rois.json"), "w") as f:
    f.write("[]\n")
PYEOF

HS6_JSON="$("$INVAR_RUN" compare "$CMP_DIR/hs6_ref.png" "$CMP_DIR/hs6_cand.png" --out "$CMP_DIR/out_hs6" \
  --roi "c0=0,0,64,64" --roi "c1=64,0,64,64" --roi "c2=128,0,64,64" --roi "c3=192,0,64,64" --roi "c4=256,0,64,64" \
  --auto-hotspots 1 --json)"
assert_py "
import json, os, sys
d = json.loads(sys.argv[1])
assert d['ok'] is True
uncov = [h for h in d['hotspots'] if not h['covered_by_roi']]
assert len(uncov) == 1 and uncov[0]['rect_px'] == [320, 0, 64, 64], f'6th cell missed: {d[\"hotspots\"]}'
hs_roi = [r for r in d['rois'] if r['name'] == 'hotspot_1']
assert len(hs_roi) == 1 and hs_roi[0]['rect_px'] == [320, 0, 64, 64] and os.path.isfile(hs_roi[0]['crop_file'])
print('OK: invar compare 6th uncovered hotspot detected & auto-cropped despite top-5 covered')
" "$HS6_JSON"

# 12h. Adversarial hotspot test 2: diff in x=0..32, ROI in x=32..64 (50% area but 0% diff pixels) -> uncovered!
HALF_JSON="$("$INVAR_RUN" compare "$CMP_DIR/half_ref.png" "$CMP_DIR/half_cand.png" --out "$CMP_DIR/out_half" \
  --roi "right_half=32,0,32,64" --auto-hotspots 1 --json)"
assert_py "
import json, os, sys
d = json.loads(sys.argv[1])
assert d['ok'] is True
uncov = [h for h in d['hotspots'] if not h['covered_by_roi']]
assert len(uncov) == 1 and uncov[0]['rect_px'] == [0, 0, 64, 64], f'half-cell misclassified as covered: {d[\"hotspots\"]}'
hs_roi = [r for r in d['rois'] if r['name'] == 'hotspot_1']
assert len(hs_roi) == 1 and os.path.isfile(hs_roi[0]['crop_file'])
print('OK: invar compare diff-pixel hotspot coverage avoids half-cell blindspot')
" "$HALF_JSON"

# 12i. Case-insensitive global slug dedup + empty --roi-file rejection
DEDUP_JSON="$("$INVAR_RUN" compare "$CMP_DIR/ref.png" "$CMP_DIR/cand.png" --out "$CMP_DIR/out_dedup" \
  --roi "a=0,0,10,10" --roi "a=10,0,10,10" --roi "a_2=20,0,10,10" --roi "A=30,0,10,10" --json)"
assert_py "
import json, os, sys
d = json.loads(sys.argv[1])
assert d['ok'] is True and len(d['rois']) == 4
paths = [r['crop_file'] for r in d['rois']]
assert all(os.path.isfile(p) for p in paths), f'missing files: {paths}'
assert len(set(p.lower() for p in paths)) == 4, f'case-insensitive collision: {paths}'
print('OK: invar compare case-insensitive slug dedup (%s)' % [os.path.basename(p) for p in paths])
" "$DEDUP_JSON"

if "$INVAR_RUN" compare "$CMP_DIR/ref.png" "$CMP_DIR/cand.png" --out "$CMP_DIR/out_empty_rf" --roi-file "$CMP_DIR/empty_rois.json" --json >/dev/null 2>&1; then
  echo "FAIL: invar compare should fail on empty --roi-file []" >&2
  exit 1
fi
echo "OK: invar compare rejects empty --roi-file []"
) > "$TMP/log_step12.txt" 2>&1 &
PID_STEP12=$!
fi

CLI_PAR_FAIL=0
for pid in "$PID_STEP1_5B" "$PID_STEP6" "$PID_STEP7_8B" "$PID_STEP8C" "$PID_STEP9" "$PID_STEP10" "$PID_STEP11" "$PID_STEP12" "$PID_STEP13"; do
  [ -z "$pid" ] || wait "$pid" || CLI_PAR_FAIL=1
done

for log in step1_5b step6 step7_8b step8c step9 step10 step11 step12 step13; do
  [ ! -f "$TMP/log_$log.txt" ] || cat "$TMP/log_$log.txt"
done
if [ "$CLI_PAR_FAIL" -ne 0 ]; then
  echo "FAIL: one or more invar CLI E2E test groups failed" >&2
  exit 1
fi

case "$CLI_PART" in
  all) echo "=== ALL 13 INVAR CLI E2E TESTS PASSED! ===" ;;
  web) echo "=== INVAR CLI E2E WEB STEPS (7, 8, 8b, 8c) PASSED! ===" ;;
  rest) echo "=== INVAR CLI E2E STEPS BUT THE WEB ONES (7, 8, 8b, 8c) PASSED! ===" ;;
esac
