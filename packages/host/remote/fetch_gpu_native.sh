#!/usr/bin/env bash
# Downloads files of pion-native's packages/gpu/native at one commit, for CI jobs that compile them without pionc.
#   fetch_gpu_native.sh <commit> <dir> <file>...
# Each file comes from raw.githubusercontent.com, or from the GitHub API when that fails: raw answers 503 for many
# seconds at a time, so it gets one retry and the API the rest. GH_TOKEN, if set, goes to the API alone (a shared
# runner address soon uses up what the API allows without one). A failed try is told with its file and source; a file
# is there whole or not at all.
set -euo pipefail

rev="${1:?commit}"
dir="${2:?directory}"
shift 2
[[ "$rev" =~ ^[0-9a-f]{40}$ ]] || { echo "ERROR: not a full commit: '$rev'" >&2; exit 2; }
[ "$#" -gt 0 ] || { echo "ERROR: no files named" >&2; exit 2; }
raw="${GPU_NATIVE_RAW_URL:-https://raw.githubusercontent.com}"
api="${GPU_NATIVE_API_URL:-https://api.github.com}"
token="${GH_TOKEN:-}"
unset GH_TOKEN

get() { # <source> <file> <curl arguments>
  local source="$1" f="$2"
  local part="$dir/$f.part"
  shift 2
  if curl -fsSL "$@" -o "$part" 2>&1 | sed "s|^|$f from $source: |" >&2 && [ -s "$part" ]; then
    mv -f "$part" "$dir/$f"
    return 0
  fi
  rm -f "${dir:?}/${f:?}.part"
  return 1
}

fetch() {
  local f="$1" path="packages/gpu/native/$1"
  get raw "$f" --retry 1 --retry-all-errors --retry-delay 1 --max-time 10 \
    "$raw/AFK-surf/pion-native/$rev/$path" </dev/null && return 0
  # (the token by standard input, so that no process list shows it)
  if printf '%s' "${token:+Authorization: Bearer $token}" |
    get API "$f" --retry 3 --retry-all-errors --retry-delay 2 --max-time 15 -H @- \
      -H "Accept: application/vnd.github.raw" "$api/repos/AFK-surf/pion-native/contents/$path?ref=$rev"; then
    echo "$f: raw failed, the API gave it" >&2
    return 0
  fi
  echo "ERROR: $f @ $rev: neither raw nor the API gave it" >&2
  return 1
}

mkdir -p "$dir"
pids=()
for f in "$@"; do
  fetch "$f" &
  pids+=($!)
done
rc=0
for p in "${pids[@]}"; do
  wait "$p" || rc=1
done
[ "$rc" -eq 0 ] && echo "Fetched $# gpu native files @ $rev in ${SECONDS}s"
exit "$rc"
