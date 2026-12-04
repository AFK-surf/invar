#!/usr/bin/env bash
# Install Linux CI native dependencies using cached .deb packages with dpkg:
# 1. Pre-filter cached .debs against dpkg-query (skipping identical or newer
#    installed versions, including amd64v3 -> amd64 mapping).
# 2. Configure Pre-Depends target libraries first (--no-triggers) so packages
#    like mount/util-linux unpack cleanly in a single main dpkg pass.
# 3. If a future distro update adds an unlisted Pre-Depends edge, re-filter and
#    retry ONLY the remaining uninstalled .debs (1-2 files instead of all ~230),
#    falling back to online apt-get only if any required package is still missing.
set -euo pipefail

CACHE_HIT="false"
DEBS_DIR="/tmp/apt-debs"
NICE_LEVEL=""
FILTER_ONLY=0
DPKG_STATUS_FILE=""
APT_PKGS="libgtk-4-dev libsoup-3.0-dev libepoxy-dev libpango1.0-dev libfontconfig1-dev libgdk-pixbuf-2.0-dev zlib1g-dev pkg-config libgl1-mesa-dri ffmpeg lld"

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
import shutil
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
    if status.strip() != "install ok installed":
        continue
    installed[(pkg, arch)] = ver
    installed_any.setdefault(pkg, []).append((arch, ver))

has_dpkg = shutil.which("dpkg") is not None


def _deb_char_order(ch):
    if ch == "~":
        return -1
    if ch == "":
        return 0
    if ch.isalpha():
        return ord(ch)
    return ord(ch) + 256


def _cmp_part(a, b):
    i = j = 0
    na, nb = len(a), len(b)
    while i < na or j < nb:
        while (i < na and not a[i].isdigit()) or (j < nb and not b[j].isdigit()):
            ca = a[i] if (i < na and not a[i].isdigit()) else ""
            cb = b[j] if (j < nb and not b[j].isdigit()) else ""
            oa, ob = _deb_char_order(ca), _deb_char_order(cb)
            if oa != ob:
                return -1 if oa < ob else 1
            if ca:
                i += 1
            if cb:
                j += 1
        ia = i
        while i < na and a[i].isdigit():
            i += 1
        jb = j
        while j < nb and b[j].isdigit():
            j += 1
        va = int(a[ia:i]) if i > ia else 0
        vb = int(b[jb:j]) if j > jb else 0
        if va != vb:
            return -1 if va < vb else 1
    return 0


def _split_ver(v):
    if ":" in v:
        ep_s, rest = v.split(":", 1)
        epoch = int(ep_s) if ep_s.isdigit() else 0
    else:
        epoch, rest = 0, v
    if "-" in rest:
        upstream, rev = rest.rsplit("-", 1)
    else:
        upstream, rev = rest, ""
    return epoch, upstream, rev


def _ver_ge(inst_ver, deb_ver):
    if inst_ver == deb_ver:
        return True
    if has_dpkg:
        r = subprocess.run(["dpkg", "--compare-versions", inst_ver, "ge", deb_ver])
        return r.returncode == 0
    e1, u1, r1 = _split_ver(inst_ver)
    e2, u2, r2 = _split_ver(deb_ver)
    if e1 != e2:
        return e1 > e2
    c = _cmp_part(u1, u2)
    if c != 0:
        return c > 0
    return _cmp_part(r1, r2) >= 0


# Libraries commonly referenced by Pre-Depends (e.g. mount/util-linux -> libmount1/libblkid1/libsmartcols1/libuuid1).
PRE_PREFIXES = (
    "libc6",
    "libgcc-s1",
    "libstdc++6",
    "libblkid",
    "libmount",
    "libsmartcols",
    "libuuid",
    "liblastlog2",
    "libtinfo",
    "libudev",
    "libsystemd",
    "libpam",
    "libzstd1",
    "zlib1g",
)


def _is_pre_lib(pkg):
    if pkg.endswith("-dev"):
        return False
    return any(pkg == p or pkg.startswith(p) for p in PRE_PREFIXES)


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
    if inst_ver is not None and _ver_ge(inst_ver, ver):
        skipped += 1
        continue
    abs_p = os.path.abspath(p)
    if _is_pre_lib(pkg):
        pre_kept.append(abs_p)
    else:
        rest_kept.append(abs_p)

sys.stderr.write(
    f"Cached .deb filter: {len(pre_kept) + len(rest_kept)}/{len(paths)} to install "
    f"({len(pre_kept)} pre-libs, {len(rest_kept)} main, {skipped} already installed or newer)\n"
)
for p in pre_kept:
    sys.stdout.write("pre\t" + p + "\n")
for p in rest_kept:
    sys.stdout.write("rest\t" + p + "\n")
PY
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
  while IFS=$'\t' read -r bucket path; do
    [ -n "$path" ] || continue
    if [ "$bucket" = "pre" ]; then
      PRE_DEBS+=("$path")
    else
      REST_DEBS+=("$path")
    fi
  done < <(filter_debs)

  DPKG_OK=1
  if [ "${#PRE_DEBS[@]}" -gt 0 ]; then
    sudo ${NICE_PREFIX[@]+"${NICE_PREFIX[@]}"} dpkg -i --force-unsafe-io --force-confold --skip-same-version -G --no-triggers "${PRE_DEBS[@]}" || DPKG_OK=0
  fi
  if [ "${#REST_DEBS[@]}" -gt 0 ]; then
    if ! sudo ${NICE_PREFIX[@]+"${NICE_PREFIX[@]}"} dpkg -i --force-unsafe-io --force-confold --skip-same-version -G "${REST_DEBS[@]}"; then
      # Retry ONLY the handful of .debs still not installed (e.g. an unlisted Pre-Depends edge).
      RETRY_DEBS=()
      while IFS=$'\t' read -r _bucket path; do
        [ -n "$path" ] && RETRY_DEBS+=("$path")
      done < <(filter_debs)
      if [ "${#RETRY_DEBS[@]}" -gt 0 ]; then
        echo "Retrying ${#RETRY_DEBS[@]} remaining .deb package(s)"
        sudo ${NICE_PREFIX[@]+"${NICE_PREFIX[@]}"} dpkg -i --force-unsafe-io --force-confold --skip-same-version -G "${RETRY_DEBS[@]}" || DPKG_OK=0
      fi
    fi
  elif [ "${#PRE_DEBS[@]}" -gt 0 ]; then
    sudo ${NICE_PREFIX[@]+"${NICE_PREFIX[@]}"} dpkg --triggers-only -a || DPKG_OK=0
  fi

  APT_OK=1
  for pkg in $APT_PKGS; do
    if [ "$(dpkg-query -W -f='${Status}' "$pkg" 2>/dev/null || true)" != "install ok installed" ]; then
      APT_OK=0
      break
    fi
  done

  if [ "$DPKG_OK" -ne 1 ] || [ "$APT_OK" -ne 1 ]; then
    echo "Cached .deb install incomplete (dpkg_ok=$DPKG_OK, apt_ok=$APT_OK); falling back to online apt-get install"
    sudo env DEBIAN_FRONTEND=noninteractive apt-get update -q
    # shellcheck disable=SC2086
    sudo env DEBIAN_FRONTEND=noninteractive apt-get install -f -y -q --no-install-recommends \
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
