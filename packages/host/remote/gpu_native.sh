# Shared helper for locating the pinned pion-native gpu C/ObjC sources
# (`pion_gpu.c` / `pion_gpu_metal.m`) recorded in <repo_root>/pion.lock.
# Sourced by:
#   - packages/host/remote/check_metal.sh
#   - packages/host_remote/tests/check.sh
#   - packages/host_remote/tests/bench_hair/run.sh

iv_resolve_gpu_native_dir() {
  local root="${1:?usage: iv_resolve_gpu_native_dir <repo_root>}"
  local lock="$root/pion.lock"
  if [[ ! -f "$lock" ]]; then
    echo "gpu_native.sh: missing pion.lock at $lock" >&2
    return 1
  fi
  local gpu_rev
  gpu_rev="$(awk '/name = "gpu"/{f=1} f && /rev =/{gsub(/"/,"",$3); print $3; exit}' "$lock")"
  if [[ ! "$gpu_rev" =~ ^[0-9a-fA-F]{40}$ ]]; then
    echo "gpu_native.sh: invalid or missing 40-hex gpu rev in $lock (got: '$gpu_rev')" >&2
    return 1
  fi

  local cache_dir="${PION_CACHE_DIR:-$HOME/.cache/pion}"
  local gpu_dir="$cache_dir/git/checkouts/$gpu_rev/packages/gpu/native"
  if [[ -f "$gpu_dir/pion_gpu.c" ]]; then
    echo "gpu_native.sh: cache hit ($gpu_rev): $gpu_dir" >&2
    printf '%s\n' "$gpu_dir"
    return 0
  fi

  local pion="${PIONC:-pionc}"
  local pion_path=""
  if ! pion_path="$(command -v "$pion" 2>/dev/null)"; then
    echo "gpu_native.sh: missing cached pion-native gpu ($gpu_rev) at $gpu_dir; tried 'pionc check packages/host_gpu3d' but pionc was not found (PIONC=${PIONC:-<unset>}, resolved=$pion)" >&2
    return 1
  fi

  echo "gpu_native.sh: cache miss ($gpu_rev) at $gpu_dir; running '$pion_path check packages/host_gpu3d'" >&2
  if ! (cd "$root" && "$pion_path" check packages/host_gpu3d) >&2; then
    echo "gpu_native.sh: 'pionc check packages/host_gpu3d' failed (pionc=$pion_path, rev=$gpu_rev)" >&2
    return 1
  fi
  if [[ ! -f "$gpu_dir/pion_gpu.c" ]]; then
    echo "gpu_native.sh: missing cached pion-native gpu ($gpu_rev) at $gpu_dir even after running '$pion_path check packages/host_gpu3d'" >&2
    return 1
  fi

  echo "gpu_native.sh: fetched via pionc ($gpu_rev): $gpu_dir" >&2
  printf '%s\n' "$gpu_dir"
}
