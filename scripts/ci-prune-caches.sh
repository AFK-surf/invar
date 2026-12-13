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
#
# GH_TOKEN (actions: write) and GITHUB_REPOSITORY come from the step. PRUNE_DRY_RUN=1 only lists (pull requests
# run it so every runner OS exercises this script). It stops before any call once fewer than 4 s are left before
# <deadline-epoch>, caps every API call at the time left, and always exits 0 so it can never fail or hang the job.
set -u

deadline=$1
keep=$2
shift 2
repo=${GITHUB_REPOSITORY:?GITHUB_REPOSITORY is not set}
ref=${PRUNE_REF:-refs/heads/main}
dry=${PRUNE_DRY_RUN:-0}
tmp=$(mktemp -d 2>/dev/null || mktemp -d -t prune)
trap 'rm -rf "$tmp"' EXIT

left() { echo $(( deadline - $(date +%s) )); }

# Runs "$@" for at most $1 seconds (macOS runners have no coreutils `timeout`). The watcher writes nowhere, so
# its sleep never holds the caller's output open.
bounded() {
  local secs=$1
  shift
  "$@" &
  local pid=$!
  python3 -c 'import os,signal,sys,time; time.sleep(float(sys.argv[1])); os.kill(int(sys.argv[2]), signal.SIGTERM)' "$secs" "$pid" >/dev/null 2>&1 &
  local watcher=$!
  wait "$pid"
  local rc=$?
  { kill "$watcher"; wait "$watcher"; } >/dev/null 2>&1
  return "$rc"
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

deleted=0
for prefix in "$@"; do
  call_budget || break
  if ! bounded "$budget" gh api \
      "repos/${repo}/actions/caches?ref=${ref}&key=${prefix}&per_page=100&sort=created_at&direction=desc" \
      --jq ".actions_caches | sort_by(.created_at) | reverse | .[${keep}:] | .[] | \"\\(.id) \\(.size_in_bytes) \\(.key)\"" \
      > "$tmp/list" 2> "$tmp/err"; then
    echo "::warning title=Cache prune::listing ${prefix} failed: $(tr '\n' ' ' < "$tmp/err")"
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
      echo "  could not delete ${id} (${mb} MB) ${key}: $(tr '\n' ' ' < "$tmp/err")"
    fi
  done < "$tmp/list"
done
echo "Pruned $(( deleted / 1048576 )) MB of ${ref} caches"
exit 0
