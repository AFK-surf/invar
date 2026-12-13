#!/bin/sh
# Fetches WebView2's SDK (win_views.cpp: its header and x64/arm64 static loaders) from NuGet into native/webview2/, as
# libs/mbui/scripts/win.sh does. Run once before building the Windows host ([link.windows] + [link.amd64_win]/[link.arm64_win] in pion.toml point there).
set -e
V=1.0.4258.31
HERE="$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)"
D="$HERE/native/webview2"
if [ -f "$D/$V/build/native/include/WebView2.h" ]; then
  echo "fetch-webview2: $V kept"
  exit 0
fi
mkdir -p "$D"
# (a reset or a 5xx retried too, each try held to a minute: --retry-all-errors where this curl has it, 7.71 and later)
RETRY_ALL=
if curl --help all 2>/dev/null | grep -q -- '--retry-all-errors'; then RETRY_ALL=--retry-all-errors; fi
curl -sSfL --retry 3 $RETRY_ALL --retry-delay 2 --connect-timeout 15 --max-time 60 \
  -o "$D/$V.nupkg" "https://www.nuget.org/api/v2/package/Microsoft.Web.WebView2/$V"
rm -rf "$D/$V" && mkdir -p "$D/$V"
# windows-2022 runner images from 20261207 ship no unzip: fall back to Python's zipfile
if command -v unzip >/dev/null 2>&1; then
  (cd "$D/$V" && unzip -q ../$V.nupkg)
else
  PY=$(command -v python || command -v python3)  # python first: on Windows python3 can be the Store stub
  (cd "$D/$V" && "$PY" -m zipfile -e ../$V.nupkg .)
fi
rm -f "$D/$V.nupkg"
echo "fetch-webview2: $V ready"
