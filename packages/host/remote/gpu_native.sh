# Shared helper for locating the pinned pion-native gpu C/ObjC sources
# (`pion_gpu.c` / `pion_gpu_metal.m`) recorded in <repo_root>/pion.lock.
# Sourced by:
#   - packages/host/remote/check_metal.sh
#   - packages/host_remote/tests/check.sh
#   - packages/host_remote/tests/bench_hair/run.sh
#
# `pionc fetch` says where the package is: the layout of its cache is its own and changes. A caller that has the
# sources already names their directory in IV_GPU_NATIVE_DIR.

iv_resolve_gpu_native_dir() {
  local root="${1:?usage: iv_resolve_gpu_native_dir <repo_root>}"
  local gpu_dir="${IV_GPU_NATIVE_DIR:-}"
  if [[ -z "$gpu_dir" ]]; then
    local pion="${PIONC:-pionc}" pion_path="" json=""
    if ! pion_path="$(command -v "$pion" 2>/dev/null)"; then
      echo "gpu_native.sh: pionc was not found (PIONC=${PIONC:-<unset>}, resolved=$pion)" >&2
      return 1
    fi
    if ! json="$(cd "$root" && "$pion_path" fetch --locked --json)"; then
      echo "gpu_native.sh: '$pion_path fetch --locked --json' failed: $json" >&2
      return 1
    fi
    if ! gpu_dir="$(python3 -c '
import json, sys
print(next(p["dir"] for p in json.load(sys.stdin)["packages"] if p["name"] == "gpu") + "/native")' <<<"$json")"; then
      echo "gpu_native.sh: 'pionc fetch' names no package gpu" >&2
      return 1
    fi
  fi
  if [[ ! -f "$gpu_dir/pion_gpu.c" ]]; then
    echo "gpu_native.sh: no pion_gpu.c in $gpu_dir" >&2
    return 1
  fi
  echo "gpu_native.sh: $gpu_dir" >&2
  printf '%s\n' "$gpu_dir"
}
