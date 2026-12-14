#!/usr/bin/env bash
# Best-effort pruning of rolling main-branch Actions caches: per key prefix, keep the newest KEEP entries and
# delete the rest.
#
# Each main push that changes the sources saves a new pion CAS / cstub / Mesa / Windows embed CAS entry under a
# fresh key (~17-230 MB each) and nothing ever deleted the old ones: 18 pushes held 8,985 MB of the repo's 10 GB
# Actions cache and evicted the toolchain and apt caches every run needs. Restores only ever read the newest entry
# of a prefix, so the second one kept is just a fallback for a run that restored it before this delete.
#
#   ci-prune-caches.sh <deadline-epoch> <keep> <prefix>...
#   ci-prune-caches.sh --self-test   # check the time limit and the deadline stop, with no API call
#
# GH_TOKEN (actions: write) and GITHUB_REPOSITORY come from the step. PRUNE_DRY_RUN=1 only lists (pull requests
# run it so every runner OS exercises this script). It stops before any call once fewer than 4 s are left before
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
  printf '#!/bin/sh\necho "$*" >> "%s/calls"\necho "11 2097152 k-old"\n' "$tmp" > "$tmp/bin/gh"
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
      out=$(PATH="$tmp/bin:$PATH" GITHUB_REPOSITORY=o/r PRUNE_DRY_RUN=1 \
        bash "${BASH_SOURCE[0]}" "$(( $(date +%s) + 60 ))" 2 k-)
      rc=$?
      check "a dry run exits 0 (rc $rc)" test "$rc" = 0
      check "a dry run lists what it would delete" grep -q "would delete 11 (2 MB) k-old" <<< "$out"
      check "a dry run only lists" test "$(wc -l < "$tmp/calls" | tr -d ' ')" = 1 -a -z "$(grep -e '-X' "$tmp/calls")"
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
      --jq ".actions_caches | sort_by(.created_at) | reverse | .[${keep}:] | .[] | \"\\(.id) \\(.size_in_bytes) \\(.key)\"" \
      > "$tmp/list" 2> "$tmp/err"; then
    echo "::warning title=Cache prune::listing ${prefix} failed: $(tr -d '\r' < "$tmp/err" | tr '\n' ' ')"
    continue
  fi
  n=$(grep -c . "$tmp/list")
  echo "${prefix}: ${n} entr$([ "$n" = 1 ] && echo y || echo ies) beyond the newest ${keep}"
  while read -r id size key; do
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
