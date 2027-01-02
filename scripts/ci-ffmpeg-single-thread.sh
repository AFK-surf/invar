#!/usr/bin/env bash
# Single-threaded ffmpeg wrapper for 4-core CI runs.
# Adds -threads 1 before the arguments (input) and right after -c:v libx264 (encoder)
# while preserving -preset medium and every other flag, stdin, stderr, and exit code.
set -euo pipefail

args=(-threads 1)
prev=""
for arg in "$@"; do
  args+=("$arg")
  if [ "$arg" = "libx264" ] && { [ "$prev" = "-c:v" ] || [ "$prev" = "-vcodec" ] || [ "$prev" = "-codec:v" ]; }; then
    args+=(-threads 1)
  fi
  prev="$arg"
done

exec ffmpeg "${args[@]}"
