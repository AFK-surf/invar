#!/usr/bin/env bash
# Best-effort pruning of rolling main-branch Actions caches: per key prefix, keep the newest KEEP normal entries,
# preserve the newest fresh `-seed-preseed-` entry per toolchain namespace, and delete the rest.
#
# Each main push that changes the sources saves a new pion CAS / cstub / Mesa / Windows embed CAS entry under a
# fresh key (~17-230 MB each) and nothing ever deleted the old ones: 18 pushes held 8,985 MB of the repo's 10 GB
# Actions cache and evicted the toolchain and apt caches every run needs. Restores only ever read the newest entry
# of a prefix, so the second one kept is just a fallback for a run that restored it before this delete. Preseed
# caches warmed for a new toolchain are kept for PRUNE_PRESEED_GRACE_SECS (default 86400s, one newest entry per
# toolchain namespace) so main pushes on the previous toolchain do not evict them before the bump lands.
#
#   ci-prune-caches.sh <deadline-epoch> <keep> <prefix>...
#   ci-prune-caches.sh --self-test   # check the time limit, deadline stop, and selection rules, with no API call
#
# GH_TOKEN (actions: write) and GITHUB_REPOSITORY come from the step. PRUNE_DRY_RUN=1 only lists.
# PRUNE_PRESEED_GRACE_SECS overrides the 86400s preseed protection window; PRUNE_NOW_EPOCH overrides wall clock.
# It stops before any call once fewer than 4 s are left before
# <deadline-epoch>, caps every API call at the time left, and always exits 0 so it can never fail or hang the job.
set -u

tmp=$(mktemp -d 2>/dev/null || mktemp -d -t prune)
trap 'rm -rf "$tmp"' EXIT
# Python 3 to bound the API calls. Each candidate is run once: on Windows `python3` may be the Microsoft Store
# alias stub, and `python` may be Python 2.
py=
for cand in python3 python; do
  if "$cand" -c 'import sys; sys.exit(0 if sys.version_info >= (3, 6) else 1)' >/dev/null 2>&1; then
    py=$(command -v "$cand")
    break
  fi
done

left() { echo $(( deadline - $(date +%s) )); }

# Runs "$@" for at most $1 seconds, then kills it with its children and returns 124 (macOS runners have no
# coreutils `timeout`). Python starts the command and kills it through its own process handle: under Git Bash
# on Windows, `$!` is an MSYS pid that native Windows Python's os.kill cannot reach, so a watcher signalling it
# killed nothing and a hung `gh` ran on until the job's cap. The command's stdin is closed, so it cannot eat
# the caller's input; its stdout and stderr are the caller's.
cat > "$tmp/bounded.py" <<'EOF'
import os, shutil, signal, subprocess, sys

secs, cmd = float(sys.argv[1]), sys.argv[2:]
posix = os.name == "posix"
try:
    child = subprocess.Popen([shutil.which(cmd[0]) or cmd[0]] + cmd[1:], stdin=subprocess.DEVNULL,
                             start_new_session=posix)
except OSError as err:
    print(f"cannot run {cmd[0]}: {err}", file=sys.stderr)
    sys.exit(127)
try:
    rc = child.wait(timeout=secs)
except subprocess.TimeoutExpired:
    print(f"{cmd[0]} still running after {secs:g}s: killed", file=sys.stderr)
    try:
        if posix:
            os.killpg(child.pid, signal.SIGKILL)
        else:
            subprocess.run(["taskkill", "/F", "/T", "/PID", str(child.pid)], stdin=subprocess.DEVNULL,
                           stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, timeout=5)
    except (OSError, subprocess.SubprocessError):
        pass
    try:
        child.kill()
    except OSError:
        pass
    try:
        child.wait(timeout=5)
    except subprocess.TimeoutExpired:
        pass
    sys.exit(124)
sys.exit(rc if rc >= 0 else 128 - rc)
EOF
bounded() {
  local secs=$1
  shift
  if [ -z "$py" ]; then
    echo "no Python 3 (python3 or python) on PATH to bound $1" >&2
    return 127
  fi
  "$py" "$tmp/bounded.py" "$secs" "$@"
}

# Python 3.6+ stdlib selector: avoids GNU `date` and jq timestamp parsing differences across Linux/macOS/Windows.
cat > "$tmp/prune_filter.py" <<'EOF'
import json
import os
import re
import sys
import time
from datetime import datetime, timezone
from decimal import Decimal, InvalidOperation, ROUND_FLOOR, localcontext

NS_PER_SEC = 1_000_000_000
EPOCH_UTC = datetime(1970, 1, 1, tzinfo=timezone.utc)
PRESEED_MARK = "-seed-preseed-"
PRESEED_GROUP_RE = re.compile(r"-[0-9a-f]{64}-(?:full|partial)-seed-preseed-.*$")
PRESEED_FALLBACK_RE = re.compile(r"-seed-preseed-.*$")
ISO_UTC_RE = re.compile(
    r"^(\d{4})-(\d{2})-(\d{2})T(\d{2}):(\d{2}):(\d{2})(?:\.(\d+))?(?:Z|\+00:00)$"
)


def parse_utc_epoch(value):
    if not isinstance(value, str):
        return None
    m = ISO_UTC_RE.match(value)
    if not m:
        return None
    y, mo, d, h, mi, s, frac = m.groups()
    ns = int((frac or "").ljust(9, "0")[:9])
    try:
        dt = datetime(int(y), int(mo), int(d), int(h), int(mi), int(s), tzinfo=timezone.utc)
    except ValueError:
        return None
    delta = dt - EPOCH_UTC
    whole_sec = delta.days * 86400 + delta.seconds
    return whole_sec * NS_PER_SEC + ns


def parse_secs_ns(raw, name, allow_negative):
    try:
        value = Decimal(raw)
    except InvalidOperation:
        raise ValueError("invalid {}".format(name))
    if not value.is_finite():
        raise ValueError("invalid {}".format(name))
    if not allow_negative and value < 0:
        raise ValueError("invalid {}".format(name))
    with localcontext() as ctx:
        ctx.rounding = ROUND_FLOOR
        return int((value * NS_PER_SEC).to_integral_value(rounding=ROUND_FLOOR))


def preseed_group(key):
    grouped, count = PRESEED_GROUP_RE.subn("", key)
    if count:
        return grouped
    return PRESEED_FALLBACK_RE.sub("", key)


def main():
    json_path = sys.argv[1]
    keep = int(sys.argv[2])
    if keep < 0:
        raise ValueError("keep must be non-negative")
    grace_raw = os.environ.get("PRUNE_PRESEED_GRACE_SECS", "")
    grace_ns = (
        parse_secs_ns(grace_raw, "PRUNE_PRESEED_GRACE_SECS", allow_negative=False)
        if grace_raw != ""
        else 86400 * NS_PER_SEC
    )
    now_raw = os.environ.get("PRUNE_NOW_EPOCH", "")
    if now_raw != "":
        now_ns = parse_secs_ns(now_raw, "PRUNE_NOW_EPOCH", allow_negative=True)
    elif hasattr(time, "time_ns"):
        now_ns = time.time_ns()
    else:
        now_ns = parse_secs_ns(str(time.time()), "time.time()", allow_negative=True)

    with open(json_path, "r", encoding="utf-8") as fh:
        payload = json.load(fh)
    if not isinstance(payload, dict):
        raise ValueError("API response must be a JSON object")
    caches = payload.get("actions_caches")
    if not isinstance(caches, list):
        raise ValueError("API response missing actions_caches list")

    seen_ids = set()
    fresh_groups = {}
    normal_pool = []
    for entry in caches:
        if not isinstance(entry, dict):
            raise ValueError("cache entry must be a JSON object")
        ident = entry.get("id")
        size = entry.get("size_in_bytes")
        key = entry.get("key")
        created_at = entry.get("created_at")
        if (
            isinstance(ident, bool)
            or not isinstance(ident, int)
            or isinstance(size, bool)
            or not isinstance(size, int)
            or not isinstance(key, str)
        ):
            raise ValueError("cache entry missing valid id, size_in_bytes, or key")
        if ident in seen_ids:
            raise ValueError("duplicate cache id: {}".format(ident))
        seen_ids.add(ident)
        ts_ns = parse_utc_epoch(created_at)
        sort_key = (ts_ns is not None, ts_ns if ts_ns is not None else 0, ident)
        item = (sort_key, ident, size, key.replace("\r", " ").replace("\n", " "))
        # Treat slight clock skew (created_at > now) as fresh as well.
        if PRESEED_MARK in key and ts_ns is not None and (now_ns - ts_ns) < grace_ns:
            group = preseed_group(key)
            fresh_groups.setdefault(group, []).append(item)
        else:
            normal_pool.append(item)

    to_delete = []
    for items in fresh_groups.values():
        items.sort(key=lambda r: r[0], reverse=True)
        to_delete.extend(items[1:])

    normal_pool.sort(key=lambda r: r[0], reverse=True)
    to_delete.extend(normal_pool[keep:])

    to_delete.sort(key=lambda r: r[0], reverse=True)
    for _, ident, size, key in to_delete:
        print("{} {} {}".format(ident, size, key))


if __name__ == "__main__":
    try:
        main()
    except Exception as exc:
        print("cannot select caches: {}".format(exc), file=sys.stderr)
        sys.exit(1)
EOF

# Sets $budget to the seconds the next API call may take: what is left before the deadline minus a 2 s margin,
# at most 10. Fails once fewer than 4 s are left.
call_budget() {
  budget=$(left)
  if [ "$budget" -lt 4 ]; then
    echo "::notice title=Cache prune stopped::${budget}s left before the job budget; the next main run prunes the rest"
    return 1
  fi
  budget=$(( budget - 2 ))
  [ "$budget" -gt 10 ] && budget=10
  return 0
}

self_test() {
  local fails=0 rc start out
  check() { # check <label> <condition...>
    local label=$1
    shift
    if "$@"; then echo "ok: $label"; else echo "FAIL: $label" >&2; fails=$(( fails + 1 )); fi
  }
  [ -n "$py" ] || { echo "FAIL: no Python 3 (python3 or python) on PATH" >&2; return 1; }

  start=$SECONDS
  bounded 1 "$py" -c 'import time; time.sleep(30)' 2> "$tmp/err"
  rc=$?
  check "a command past its limit is killed with 124 (rc $rc, $(( SECONDS - start ))s)" \
    test "$rc" = 124 -a $(( SECONDS - start )) -le 4
  check "the kill says so on stderr" grep -q "killed" "$tmp/err"

  # A grandchild holding the output pipe must die too, or the caller's $(...) waits for it.
  start=$SECONDS
  out=$(bounded 1 bash -c 'sleep 30 & sleep 30; echo late' 2> /dev/null)
  rc=$?
  check "its children are killed with it (rc $rc, $(( SECONDS - start ))s)" \
    test "$rc" = 124 -a -z "$out" -a $(( SECONDS - start )) -le 4

  bounded 5 "$py" -c 'import sys; print("to out"); print("to err", file=sys.stderr)' > "$tmp/out" 2> "$tmp/err"
  rc=$?
  check "a quick command keeps stdout, stderr and 0" \
    test "$rc" = 0 -a "$(tr -d '\r' < "$tmp/out")" = "to out" -a "$(tr -d '\r' < "$tmp/err")" = "to err"

  bounded 5 "$py" -c 'import sys; sys.exit(7)'
  rc=$?
  check "a failing command keeps its exit code (rc $rc)" test "$rc" = 7

  out=$(printf 'input\n' | bounded 5 "$py" -c 'import sys; print(len(sys.stdin.read()))' | tr -d '\r')
  check "the command cannot read the caller's stdin (read $out bytes)" test "$out" = 0

  bounded 5 no-such-command-for-prune-self-test 2> /dev/null
  rc=$?
  check "a missing command fails with 127 (rc $rc)" test "$rc" = 127

  # The script itself: a stub gh on PATH records every call.
  mkdir -p "$tmp/bin"
  cat > "$tmp/bin/gh" <<EOF
#!/bin/sh
echo "\$*" >> "$tmp/calls"
if [ -n "\${STUB_GH_JSON:-}" ]; then
  cat "\$STUB_GH_JSON"
fi
EOF
  chmod +x "$tmp/bin/gh"
  out=$(PATH="$tmp/bin:$PATH" GITHUB_REPOSITORY=o/r PRUNE_DRY_RUN=0 \
    bash "${BASH_SOURCE[0]}" "$(( $(date +%s) + 3 ))" 2 k-)
  rc=$?
  check "under 4s left it exits 0 at once (rc $rc)" test "$rc" = 0
  check "under 4s left it calls no API" test ! -e "$tmp/calls"
  check "under 4s left it says it stopped" grep -q "Cache prune stopped" <<< "$out"

  case "$(uname -s)" in
    MINGW* | MSYS* | CYGWIN*) echo "skip: the dry run with a stub gh (native Python cannot start a shell script)" ;;
    *)
      now_epoch=1767225600 # 2026-01-01T00:00:00Z
      cat > "$tmp/dry.json" <<'JSON'
{"actions_caches":[
  {"id":13,"size_in_bytes":2097152,"created_at":"2025-12-31T23:00:00Z","key":"k-new-1"},
  {"id":12,"size_in_bytes":2097152,"created_at":"2025-12-31T22:00:00Z","key":"k-new-2"},
  {"id":11,"size_in_bytes":2097152,"created_at":"2025-12-31T21:00:00Z","key":"k-old"}
]}
JSON
      out=$(PATH="$tmp/bin:$PATH" GITHUB_REPOSITORY=o/r PRUNE_DRY_RUN=1 PRUNE_NOW_EPOCH="$now_epoch" \
        STUB_GH_JSON="$tmp/dry.json" \
        bash "${BASH_SOURCE[0]}" "$(( $(date +%s) + 60 ))" 2 k-)
      rc=$?
      check "a dry run exits 0 (rc $rc)" test "$rc" = 0
      check "a dry run lists what it would delete" grep -q "would delete 11 (2 MB) k-old" <<< "$out"
      check "a dry run only lists" test "$(wc -l < "$tmp/calls" | tr -d ' ')" = 1 -a -z "$(grep -e '-X' "$tmp/calls")"

      run_case() {
        local json_file=$1 keep_n=$2
        PATH="$tmp/bin:$PATH" GITHUB_REPOSITORY=o/r PRUNE_DRY_RUN=1 PRUNE_NOW_EPOCH="$now_epoch" \
          STUB_GH_JSON="$json_file" \
          bash "${BASH_SOURCE[0]}" "$(( $(date +%s) + 60 ))" "$keep_n" pion-cas-v6-linux-x86_64-
      }
      tc_a="pion-cas-v6-linux-x86_64-ubuntu26-cc-$(printf 'a%.0s' $(seq 1 64))"
      tc_b="pion-cas-v6-linux-x86_64-ubuntu26-cc-$(printf 'b%.0s' $(seq 1 64))"
      src_1="$(printf '1%.0s' $(seq 1 64))"
      src_2="$(printf '2%.0s' $(seq 1 64))"
      src_3="$(printf '3%.0s' $(seq 1 64))"

      # 1. Normal entries with keep=2 delete only the 3rd and older entries.
      cat > "$tmp/case1.json" <<JSON
{"actions_caches":[
  {"id":103,"size_in_bytes":1048576,"created_at":"2025-12-31T23:30:00Z","key":"${tc_a}-${src_1}-full-run-4-1"},
  {"id":102,"size_in_bytes":1048576,"created_at":"2025-12-31T23:00:00Z","key":"${tc_a}-${src_2}-full-run-3-1"},
  {"id":101,"size_in_bytes":1048576,"created_at":"2025-12-31T22:00:00Z","key":"${tc_a}-${src_3}-full-run-2-1"},
  {"id":100,"size_in_bytes":1048576,"created_at":"2025-12-31T21:00:00Z","key":"${tc_a}-${src_3}-partial-run-1-1"}
]}
JSON
      out=$(run_case "$tmp/case1.json" 2)
      rc=$?
      check "normal keep=2 keeps newest 2 and deletes older" \
        test "$rc" = 0 \
          -a "$(grep -c 'would delete 101 ' <<< "$out")" = 1 \
          -a "$(grep -c 'would delete 100 ' <<< "$out")" = 1 \
          -a "$(grep -c 'would delete 102 ' <<< "$out")" = 0 \
          -a "$(grep -c 'would delete 103 ' <<< "$out")" = 0

      # 2. Two newer normal entries + one older normal entry + one <24h preseed entry:
      #    fresh preseed and newest 2 normal entries are preserved; only the 3rd normal entry is deleted.
      cat > "$tmp/case2.json" <<JSON
{"actions_caches":[
  {"id":203,"size_in_bytes":1048576,"created_at":"2025-12-31T23:30:00Z","key":"${tc_a}-${src_1}-full-run-3-1"},
  {"id":202,"size_in_bytes":1048576,"created_at":"2025-12-31T23:00:00Z","key":"${tc_a}-${src_2}-full-run-2-1"},
  {"id":201,"size_in_bytes":1048576,"created_at":"2025-12-31T22:00:00Z","key":"${tc_a}-${src_3}-full-run-1-1"},
  {"id":200,"size_in_bytes":1048576,"created_at":"2025-12-31T21:00:00Z","key":"${tc_b}-${src_3}-full-seed-preseed-10-1"}
]}
JSON
      out=$(run_case "$tmp/case2.json" 2)
      rc=$?
      check "fresh preseed under 24h is preserved behind 2 newer normal entries" \
        test "$rc" = 0 \
          -a "$(grep -c 'would delete 201 ' <<< "$out")" = 1 \
          -a "$(grep -c 'would delete' <<< "$out")" = 1 \
          -a "$(grep -c '::warning' <<< "$out")" = 0

      # 3. Same toolchain with two <24h preseed entries: keep only newest, delete older duplicate.
      cat > "$tmp/case3.json" <<JSON
{"actions_caches":[
  {"id":303,"size_in_bytes":1048576,"created_at":"2025-12-31T23:50:00Z","key":"${tc_a}-${src_1}-full-run-4-1"},
  {"id":302,"size_in_bytes":1048576,"created_at":"2025-12-31T23:40:00Z","key":"${tc_a}-${src_2}-full-run-3-1"},
  {"id":301,"size_in_bytes":1048576,"created_at":"2025-12-31T23:00:00Z","key":"${tc_b}-${src_2}-full-seed-preseed-21-1"},
  {"id":300,"size_in_bytes":1048576,"created_at":"2025-12-31T19:00:00Z","key":"${tc_b}-${src_3}-partial-seed-preseed-20-1"}
]}
JSON
      out=$(run_case "$tmp/case3.json" 2)
      rc=$?
      check "same toolchain keeps only newest fresh preseed" \
        test "$rc" = 0 \
          -a "$(grep -c 'would delete 300 ' <<< "$out")" = 1 \
          -a "$(grep -c 'would delete' <<< "$out")" = 1

      # 4. Different toolchains with one <24h preseed each + one older normal entry:
      #    both fresh preseeds (including slight clock skew) and newest 2 normal entries are preserved.
      cat > "$tmp/case4.json" <<JSON
{"actions_caches":[
  {"id":404,"size_in_bytes":1048576,"created_at":"2025-12-31T23:50:00Z","key":"${tc_a}-${src_1}-full-run-4-1"},
  {"id":403,"size_in_bytes":1048576,"created_at":"2025-12-31T23:40:00Z","key":"${tc_a}-${src_2}-full-run-3-1"},
  {"id":402,"size_in_bytes":1048576,"created_at":"2026-01-01T00:00:05Z","key":"${tc_a}-${src_3}-full-seed-preseed-31-1"},
  {"id":401,"size_in_bytes":1048576,"created_at":"2025-12-31T22:00:00Z","key":"${tc_a}-${src_3}-full-run-2-1"},
  {"id":400,"size_in_bytes":1048576,"created_at":"2025-12-31T20:00:00Z","key":"${tc_b}-${src_3}-full-seed-preseed-30-1"}
]}
JSON
      out=$(run_case "$tmp/case4.json" 2)
      rc=$?
      check "different toolchains each keep their fresh preseed" \
        test "$rc" = 0 \
          -a "$(grep -c 'would delete 401 ' <<< "$out")" = 1 \
          -a "$(grep -c 'would delete' <<< "$out")" = 1 \
          -a "$(grep -c '::warning' <<< "$out")" = 0

      # 5. Expired (>=24h) preseed entry + 2 newer normal entries: expired preseed is deleted.
      cat > "$tmp/case5.json" <<JSON
{"actions_caches":[
  {"id":502,"size_in_bytes":1048576,"created_at":"2025-12-31T23:30:00Z","key":"${tc_a}-${src_1}-full-run-3-1"},
  {"id":501,"size_in_bytes":1048576,"created_at":"2025-12-31T23:00:00Z","key":"${tc_a}-${src_2}-full-run-2-1"},
  {"id":500,"size_in_bytes":1048576,"created_at":"2025-12-30T23:00:00Z","key":"${tc_b}-${src_3}-full-seed-preseed-40-1"}
]}
JSON
      out=$(run_case "$tmp/case5.json" 2)
      rc=$?
      check "expired preseed older than 24h is deleted" \
        test "$rc" = 0 \
          -a "$(grep -c 'would delete 500 ' <<< "$out")" = 1 \
          -a "$(grep -c 'would delete' <<< "$out")" = 1

      # 6. Exact 24h boundary (>= grace) is treated as expired; malformed JSON fails open.
      cat > "$tmp/case6.json" <<JSON
{"actions_caches":[
  {"id":602,"size_in_bytes":1048576,"created_at":"2025-12-31T23:30:00Z","key":"${tc_a}-${src_1}-full-run-3-1"},
  {"id":601,"size_in_bytes":1048576,"created_at":"2025-12-31T23:00:00Z","key":"${tc_a}-${src_2}-full-run-2-1"},
  {"id":600,"size_in_bytes":1048576,"created_at":"2025-12-31T00:00:00Z","key":"${tc_b}-${src_3}-full-seed-preseed-50-1"}
]}
JSON
      out=$(run_case "$tmp/case6.json" 2)
      rc=$?
      check "preseed at exact 24h boundary is deleted" \
        test "$rc" = 0 \
          -a "$(grep -c 'would delete 600 ' <<< "$out")" = 1 \
          -a "$(grep -c 'would delete' <<< "$out")" = 1

      printf 'not-json\n' > "$tmp/bad.json"
      out=$(run_case "$tmp/bad.json" 2)
      rc=$?
      check "malformed API JSON warns and exits 0" \
        test "$rc" = 0 -a "$(grep -c '::warning title=Cache prune::filtering ' <<< "$out")" = 1

      # 7. Exact 24h boundary at nanosecond precision (keep=0): +999ns is still fresh, +0ns is expired.
      cat > "$tmp/case7.json" <<JSON
{"actions_caches":[
  {"id":701,"size_in_bytes":1048576,"created_at":"2025-12-31T00:00:00.000000000Z","key":"${tc_b}-${src_2}-full-seed-preseed-61-1"},
  {"id":700,"size_in_bytes":1048576,"created_at":"2025-12-31T00:00:00.000000999+00:00","key":"${tc_b}-${src_1}-full-seed-preseed-60-1"}
]}
JSON
      out=$(run_case "$tmp/case7.json" 0)
      rc=$?
      check "exact 24h boundary preserves 999ns newer preseed and deletes 0ns preseed" \
        test "$rc" = 0 \
          -a "$(grep -c 'would delete 701 ' <<< "$out")" = 1 \
          -a "$(grep -c 'would delete' <<< "$out")" = 1 \
          -a "$(grep -c '::warning' <<< "$out")" = 0

      # 8. Same-microsecond fresh preseeds sort by nanoseconds before id.
      cat > "$tmp/case8.json" <<JSON
{"actions_caches":[
  {"id":801,"size_in_bytes":1048576,"created_at":"2025-12-31T23:00:00.123456001Z","key":"${tc_b}-${src_2}-full-seed-preseed-71-1"},
  {"id":800,"size_in_bytes":1048576,"created_at":"2025-12-31T23:00:00.123456999Z","key":"${tc_b}-${src_1}-full-seed-preseed-70-1"}
]}
JSON
      out=$(run_case "$tmp/case8.json" 0)
      rc=$?
      check "same-microsecond fresh preseeds keep newer nanosecond timestamp over larger id" \
        test "$rc" = 0 \
          -a "$(grep -c 'would delete 801 ' <<< "$out")" = 1 \
          -a "$(grep -c 'would delete' <<< "$out")" = 1 \
          -a "$(grep -c '::warning' <<< "$out")" = 0

      # 9. Duplicate cache id fails open with warning and deletes nothing.
      cat > "$tmp/case9.json" <<JSON
{"actions_caches":[
  {"id":900,"size_in_bytes":1048576,"created_at":"2025-12-31T23:30:00Z","key":"${tc_a}-${src_1}-full-run-9-1"},
  {"id":900,"size_in_bytes":1048576,"created_at":"2025-12-31T22:30:00Z","key":"${tc_a}-${src_2}-full-run-8-1"}
]}
JSON
      out=$(run_case "$tmp/case9.json" 0)
      rc=$?
      check "duplicate cache id warns and exits 0 without deleting" \
        test "$rc" = 0 \
          -a "$(grep -c '::warning title=Cache prune::filtering ' <<< "$out")" = 1 \
          -a "$(grep -c 'duplicate cache id: 900' <<< "$out")" = 1 \
          -a "$(grep -c 'would delete' <<< "$out")" = 0
      ;;
  esac

  [ "$fails" = 0 ] && echo "OK: ci-prune-caches self-test" || echo "FAIL: $fails check(s)" >&2
  [ "$fails" = 0 ]
}

if [ "${1:-}" = --self-test ]; then
  self_test
  exit
fi

deadline=$1
keep=$2
shift 2
repo=${GITHUB_REPOSITORY:?GITHUB_REPOSITORY is not set}
ref=${PRUNE_REF:-refs/heads/main}
dry=${PRUNE_DRY_RUN:-0}

deleted=0
for prefix in "$@"; do
  call_budget || break
  if ! bounded "$budget" gh api \
      "repos/${repo}/actions/caches?ref=${ref}&key=${prefix}&per_page=100&sort=created_at&direction=desc" \
      > "$tmp/json" 2> "$tmp/err"; then
    echo "::warning title=Cache prune::listing ${prefix} failed: $(tr -d '\r' < "$tmp/err" | tr '\n' ' ')"
    continue
  fi
  call_budget || break
  if ! bounded "$budget" "$py" "$tmp/prune_filter.py" "$tmp/json" "$keep" \
      > "$tmp/list" 2> "$tmp/err"; then
    echo "::warning title=Cache prune::filtering ${prefix} failed: $(tr -d '\r' < "$tmp/err" | tr '\n' ' ')"
    continue
  fi
  n=$(grep -c . "$tmp/list")
  echo "${prefix}: ${n} entr$([ "$n" = 1 ] && echo y || echo ies) to prune (keep newest ${keep}, protect fresh preseed)"
  while read -r id size key; do
    id=${id%$'\r'}
    size=${size%$'\r'}
    key=${key%$'\r'}
    [ -n "$id" ] || continue
    mb=$(( size / 1048576 ))
    if [ "$dry" = 1 ]; then
      echo "  would delete ${id} (${mb} MB) ${key}"
      continue
    fi
    call_budget || break 2
    # A concurrent run may have deleted it already (404): keep going either way.
    if bounded "$budget" gh api -X DELETE "repos/${repo}/actions/caches/${id}" > /dev/null 2> "$tmp/err"; then
      echo "  deleted ${id} (${mb} MB) ${key}"
      deleted=$(( deleted + size ))
    else
      echo "  could not delete ${id} (${mb} MB) ${key}: $(tr -d '\r' < "$tmp/err" | tr '\n' ' ')"
    fi
  done < "$tmp/list"
done
echo "Pruned $(( deleted / 1048576 )) MB of ${ref} caches"
exit 0
