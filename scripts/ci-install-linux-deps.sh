#!/usr/bin/env bash
# Install Linux CI native dependencies using cached .deb packages with dpkg:
# 1. Pre-filter cached .debs against dpkg-query, skipping ONLY exact version
#    matches (never refusing downgrades, because cached -dev packages require
#    exact runtime library versions like libmount1 (= ver) when a runner image
#    updates a base library ahead of the cache).
# 2. Configure Pre-Depends target libraries first (--no-triggers) so packages
#    like mount/util-linux unpack cleanly in one main dpkg pass.
# 3. On any main-pass error, retry ONLY the remaining non-installed .debs
#    without --skip-same-version, run dpkg --configure -a, and check
#    dpkg --audit; fall back to two-step online apt-get (install -f first to
#    repair any unpacked state, then install $APT_PKGS) if still incomplete.
set -euo pipefail

CACHE_HIT="false"
DEBS_DIR="/tmp/apt-debs"
NICE_LEVEL=""
FILTER_ONLY=0
DPKG_STATUS_FILE=""
APT_PKGS="${INVAR_CI_APT_PKGS:-libgtk-4-dev libsoup-3.0-dev libepoxy-dev libpango1.0-dev libfontconfig1-dev libgdk-pixbuf-2.0-dev zlib1g-dev pkg-config libgl1-mesa-dri ffmpeg lld ccache gstreamer1.0-plugins-base gstreamer1.0-libav}"

while [ "$#" -gt 0 ]; do
  case "$1" in
    --cache-hit)
      CACHE_HIT="${2:?missing value for --cache-hit}"
      shift 2
      ;;
    --debs-dir)
      DEBS_DIR="${2:?missing value for --debs-dir}"
      shift 2
      ;;
    --nice)
      NICE_LEVEL="${2:?missing value for --nice}"
      shift 2
      ;;
    --filter-only)
      FILTER_ONLY=1
      shift
      ;;
    --dpkg-status-file)
      DPKG_STATUS_FILE="${2:?missing value for --dpkg-status-file}"
      shift 2
      ;;
    *)
      echo "Unknown argument: $1" >&2
      exit 2
      ;;
  esac
done

# Emits tab-separated lines: "<bucket>\t<abs_path>" where bucket is "pre" or "rest".
filter_debs() {
  python3 - "$DEBS_DIR" "$DPKG_STATUS_FILE" <<'PY'
import glob
import os
import re
import subprocess
import sys
import urllib.parse

debs_dir = sys.argv[1]
status_file = sys.argv[2]

if status_file:
    with open(status_file, "r", encoding="utf-8") as fh:
        raw_status = fh.read()
else:
    proc = subprocess.run(
        ["dpkg-query", "-W", "-f=${Package}\t${Architecture}\t${Version}\t${Status}\n"],
        capture_output=True,
        text=True,
        check=True,
    )
    raw_status = proc.stdout

installed = {}
installed_any = {}
for line in raw_status.splitlines():
    parts = line.split("\t")
    if len(parts) != 4:
        continue
    pkg, arch, ver, status = parts
    if status.strip() not in ("install ok installed", "hold ok installed"):
        continue
    installed[(pkg, arch)] = ver
    installed_any.setdefault(pkg, []).append((arch, ver))

# Exact base libraries referenced by Pre-Depends (e.g. mount/util-linux -> libmount1/libblkid1/libsmartcols1/libuuid1).
PRE_LIBS = {
    "libc6",
    "libgcc-s1",
    "libstdc++6",
    "libblkid1",
    "libmount1",
    "libsmartcols1",
    "libuuid1",
    "liblastlog2-2",
    "libtinfo6",
    "libudev1",
    "libsystemd0",
    "libpam0g",
    "libzstd1",
    "zlib1g",
}

deb_re = re.compile(r"^([^_]+)_([^_]+)_([^_]+)\.deb$")
paths = sorted(glob.glob(os.path.join(debs_dir, "*.deb")))
pre_kept = []
rest_kept = []
skipped = 0

for p in paths:
    name = os.path.basename(p)
    m = deb_re.match(name)
    if not m:
        rest_kept.append(os.path.abspath(p))
        continue
    pkg, raw_ver, arch = m.group(1), m.group(2), m.group(3)
    ver = urllib.parse.unquote(raw_ver)
    inst_ver = installed.get((pkg, arch))
    if inst_ver is None and arch.startswith("amd64") and arch != "amd64":
        inst_ver = installed.get((pkg, "amd64"))
    if inst_ver is None and arch == "all":
        entries = installed_any.get(pkg)
        if entries:
            inst_ver = entries[0][1]
    # Skip ONLY exact version matches so newer runtime libraries can still be
    # aligned to cached -dev packages that depend on an exact (= ver) match.
    if inst_ver is not None and inst_ver == ver:
        skipped += 1
        continue
    abs_p = os.path.abspath(p)
    if pkg in PRE_LIBS:
        pre_kept.append(abs_p)
    else:
        rest_kept.append(abs_p)

sys.stderr.write(
    f"Cached .deb filter: {len(pre_kept) + len(rest_kept)}/{len(paths)} to install "
    f"({len(pre_kept)} pre-libs, {len(rest_kept)} main, {skipped} exact-version skipped)\n"
)
for p in pre_kept:
    sys.stdout.write("pre\t" + p + "\n")
for p in rest_kept:
    sys.stdout.write("rest\t" + p + "\n")
PY
}

pkg_installed() {
  local st
  st="$(dpkg-query -W -f='${Status}' "$1" 2>/dev/null || true)"
  [ "$st" = "install ok installed" ] || [ "$st" = "hold ok installed" ]
}

if [ "$FILTER_ONLY" -eq 1 ]; then
  filter_debs
  exit 0
fi

NICE_PREFIX=()
if [ -n "$NICE_LEVEL" ]; then
  NICE_PREFIX=(nice -n "$NICE_LEVEL")
fi

if [ "$CACHE_HIT" = "true" ] && ls "$DEBS_DIR"/*.deb >/dev/null 2>&1; then
  echo "Installing cached .deb packages from $DEBS_DIR (filtered single-pass dpkg)"
  PRE_DEBS=()
  REST_DEBS=()
  DPKG_OK=1
  if FILTER_OUT="$(filter_debs)"; then
    while IFS=$'\t' read -r bucket path; do
      [ -n "$path" ] || continue
      if [ "$bucket" = "pre" ]; then
        PRE_DEBS+=("$path")
      else
        REST_DEBS+=("$path")
      fi
    done <<< "$FILTER_OUT"
  else
    echo "Cached .deb filter failed; will fall back to online apt-get install"
    DPKG_OK=0
  fi

  if [ "$DPKG_OK" -eq 1 ]; then
    if [ "${#PRE_DEBS[@]}" -gt 0 ]; then
      sudo ${NICE_PREFIX[@]+"${NICE_PREFIX[@]}"} dpkg -i --force-unsafe-io --force-confold --no-triggers "${PRE_DEBS[@]}" || DPKG_OK=0
    fi
    if [ "${#REST_DEBS[@]}" -gt 0 ]; then
      if ! sudo ${NICE_PREFIX[@]+"${NICE_PREFIX[@]}"} dpkg -i --force-unsafe-io --force-confold "${REST_DEBS[@]}"; then
        RETRY_DEBS=()
        if RETRY_OUT="$(filter_debs)"; then
          while IFS=$'\t' read -r _bucket path; do
            [ -n "$path" ] && RETRY_DEBS+=("$path")
          done <<< "$RETRY_OUT"
        else
          DPKG_OK=0
        fi
        if [ "${#RETRY_DEBS[@]}" -gt 0 ]; then
          echo "Retrying ${#RETRY_DEBS[@]} remaining .deb package(s)"
          sudo ${NICE_PREFIX[@]+"${NICE_PREFIX[@]}"} dpkg -i --force-unsafe-io --force-confold "${RETRY_DEBS[@]}" || DPKG_OK=0
        fi
        sudo ${NICE_PREFIX[@]+"${NICE_PREFIX[@]}"} dpkg --configure -a || DPKG_OK=0
        if [ -n "$(dpkg --audit 2>/dev/null || true)" ]; then
          DPKG_OK=0
        fi
      fi
    elif [ "${#PRE_DEBS[@]}" -gt 0 ]; then
      sudo ${NICE_PREFIX[@]+"${NICE_PREFIX[@]}"} dpkg --triggers-only -a || DPKG_OK=0
    fi
  fi

  APT_OK=1
  for pkg in $APT_PKGS; do
    if ! pkg_installed "$pkg"; then
      APT_OK=0
      break
    fi
  done

  if [ "$DPKG_OK" -ne 1 ] || [ "$APT_OK" -ne 1 ]; then
    echo "Cached .deb install incomplete (dpkg_ok=$DPKG_OK, apt_ok=$APT_OK); falling back to online apt-get install"
    sudo env DEBIAN_FRONTEND=noninteractive apt-get update -q
    # Repair any unpacked/half-configured state before requesting top-level packages.
    sudo env DEBIAN_FRONTEND=noninteractive apt-get install -f -y -q --no-install-recommends \
      -o Dpkg::Options::="--force-unsafe-io" \
      -o Dpkg::Options::="--force-confold"
    # shellcheck disable=SC2086
    sudo env DEBIAN_FRONTEND=noninteractive apt-get install -y -q --no-install-recommends \
      -o Dpkg::Options::="--force-unsafe-io" \
      -o Dpkg::Options::="--force-confold" \
      $APT_PKGS
  fi
else
  mkdir -p "$DEBS_DIR"
  sudo env DEBIAN_FRONTEND=noninteractive apt-get update -q
  # shellcheck disable=SC2086
  sudo env DEBIAN_FRONTEND=noninteractive apt-get install -y -q --no-install-recommends \
    -o Dir::Cache::Archives="$DEBS_DIR" \
    -o Dpkg::Options::="--force-unsafe-io" \
    -o Dpkg::Options::="--force-confold" \
    $APT_PKGS
  sudo rm -rf "$DEBS_DIR/lock" "$DEBS_DIR/partial"
  sudo chmod -R a+rX "$DEBS_DIR"
fi
