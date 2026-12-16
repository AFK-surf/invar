#!/usr/bin/env bash
# End-to-end check of the Android host's updates (Updates.java) on a device or emulator:
# - "least": manifest asks for neither ACCESS_NETWORK_STATE nor REQUEST_INSTALL_PACKAGES. Runs warmUp + fetch(now=false),
#   verifies zero SecurityException/failed fetch/crash, phase=waiting, and zero pending JobScheduler jobs.
# - "declared": manifest asks for both permissions. Runs warmUp alone (isolated from network meteredness), verifies zero
#   SecurityException/crash. (Metered vs unmetered fetch logic is covered deterministically by UpdatesQueueTest.)
#
#   bash android/updates-e2e/e2e.sh run           # both manifests: build, install, run, check (status 1 on a failure)
#   bash android/updates-e2e/e2e.sh run least     # only the one asking for neither
#   bash android/updates-e2e/e2e.sh run declared  # only the one asking for both
#
# Needs ANDROID_HOME (default ~/Library/Android/sdk) with build-tools 36.0.0, android-36 and an NDK, a JDK, python3,
# the AndroidX jars (python3 scripts/fetch-android-compile-jars.py), and one device (ANDROID_SERIAL to pick one).
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$HERE/../.." && pwd)"
SDK="${ANDROID_HOME:-$HOME/Library/Android/sdk}"
BT="$SDK/build-tools/36.0.0"
AJ="$SDK/platforms/android-36/android.jar"
JARS="${INVAR_ANDROID_JARS_DIR:-$HOME/.cache/invar/android-compile-jars}"
OUT_BASE="${E2E_OUT:-$ROOT/target}"
ADB="$SDK/platform-tools/adb"
PKG=dev.invar.upde2e

usage() {
  sed -n '2,13p' "$0"
  exit 2
}

# Validate arguments before touching any output directory.
[ "${1:-}" = "run" ] || usage
if [ $# -gt 2 ]; then usage; fi
if [ $# -eq 1 ]; then
  kinds=(least declared)
else
  case "$2" in
    least|declared) kinds=("$2") ;;
    *) echo "unknown mode: $2 (expected least or declared)" >&2; usage ;;
  esac
fi

mkdir -p "$OUT_BASE"
OUT_ROOT="$(mktemp -d "$OUT_BASE/android-updates-e2e.XXXXXX")"
echo "output dir: $OUT_ROOT"

# The manifest of kind $1 (least | declared).
manifest() {
  local asks=""
  [ "$1" = declared ] && asks='    <uses-permission android:name="android.permission.ACCESS_NETWORK_STATE" />
    <uses-permission android:name="android.permission.REQUEST_INSTALL_PACKAGES" />'
  cat <<EOF
<?xml version="1.0" encoding="utf-8"?>
<manifest xmlns:android="http://schemas.android.com/apk/res/android" package="$PKG">
    <uses-permission android:name="android.permission.INTERNET" />
$asks
    <application android:label="Updates E2E" android:extractNativeLibs="true">
        <activity android:name="dev.invar.UpdatesE2E" android:exported="true" />
        <service android:name="dev.invar.Updates\$Job" android:exported="false"
            android:permission="android.permission.BIND_JOB_SERVICE" />
    </application>
</manifest>
EOF
}

# The harness app of kind $1 built into $OUT_ROOT/$1/e2e.apk.
build() {
  local OUT="$OUT_ROOT/$1"
  mkdir -p "$OUT"/{res,gen,classes,dex,lib/arm64-v8a}
  manifest "$1" > "$OUT/AndroidManifest.xml"
  "$BT/aapt2" compile --dir "$ROOT/android/app/src/main/res" -o "$OUT/res/res.zip"
  "$BT/aapt2" link -o "$OUT/base.apk" -I "$AJ" --manifest "$OUT/AndroidManifest.xml" --java "$OUT/gen" \
    --custom-package dev.invar --min-sdk-version 26 --target-sdk-version 36 "$OUT/res/res.zip"
  local cp="$AJ" j
  for j in "$JARS"/*.jar; do cp="$cp:$j"; done
  javac -proc:none -Xlint:none -nowarn --release 17 -cp "$cp" -d "$OUT/classes" \
    "$ROOT"/android/app/src/main/java/dev/invar/*.java $(find "$ROOT/android/jzlib/src" -name '*.java') \
    "$OUT/gen/dev/invar/R.java" "$HERE"/src/dev/invar/*.java 2>"$OUT/javac.log" || { cat "$OUT/javac.log"; exit 1; }
  # (the app's native library: each native method a no-op)
  python3 "$ROOT/android/browser-e2e/stubs.py" "$OUT/classes" > "$OUT/stubs.c"
  local ndk tag
  ndk="$(ls -d "$SDK"/ndk/* | sort | tail -1)"
  tag="$(ls "$ndk/toolchains/llvm/prebuilt" | head -1)"
  "$ndk/toolchains/llvm/prebuilt/$tag/bin/aarch64-linux-android26-clang" -shared -fPIC \
    -o "$OUT/lib/arm64-v8a/libinvar_android.so" "$OUT/stubs.c"
  "$BT/d8" --min-api 26 --output "$OUT/dex" --lib "$AJ" $(find "$OUT/classes" -name '*.class') "$JARS"/*.jar \
    2>"$OUT/d8.log" || { tail -30 "$OUT/d8.log"; exit 1; }
  cp "$OUT/base.apk" "$OUT/unsigned.apk"
  (cd "$OUT/dex" && zip -q "$OUT/unsigned.apk" classes*.dex)
  (cd "$OUT" && zip -q unsigned.apk lib/arm64-v8a/libinvar_android.so)
  "$BT/zipalign" -f 4 "$OUT/unsigned.apk" "$OUT/aligned.apk"
  keytool -genkeypair -keystore "$OUT/e2e.keystore" -storepass e2e-pass -keypass e2e-pass -alias e2e -keyalg RSA \
    -keysize 2048 -validity 365 -dname "CN=e2e" >/dev/null 2>&1
  "$BT/apksigner" sign --ks "$OUT/e2e.keystore" --ks-pass pass:e2e-pass --out "$OUT/e2e.apk" "$OUT/aligned.apk" 2>/dev/null
}

# A cold start of kind $1's app, scoped by start time, run_id and PID (never clears device logcat).
check() {
  local kind="$1" OUT="$OUT_ROOT/$1" i st=0
  local run_id="u$$-$(date +%s)-$kind"
  "$ADB" uninstall "$PKG" >/dev/null 2>&1 || true
  "$ADB" install -r "$OUT/e2e.apk" >/dev/null
  local start_ts
  start_ts="$("$ADB" shell 'date +"%m-%d %H:%M:%S.000"' | tr -d '\r')"
  "$ADB" shell am start -W -n "$PKG/dev.invar.UpdatesE2E" --es run_id "$run_id" --es mode "$kind" >/dev/null
  local app_pid=""
  for i in $(seq 1 30); do
    sleep 1
    if [ -z "$app_pid" ]; then
      app_pid="$("$ADB" shell pidof "$PKG" 2>/dev/null | tr -d '\r' | awk '{print $1}')"
    fi
    "$ADB" logcat -d -T "$start_ts" -s E2E:I | grep -q "run=$run_id done$" && break
  done
  if [ -z "$app_pid" ]; then
    app_pid="$("$ADB" logcat -d -T "$start_ts" -v brief -s E2E:I | grep "run=$run_id " | head -1 | sed -n 's/.*( *\([0-9][0-9]*\)).*/\1/p')"
  fi
  if [ -n "$app_pid" ]; then
    "$ADB" logcat -d -T "$start_ts" --pid="$app_pid" -v time -s E2E:I invar:I AndroidRuntime:E | grep -v '^---------' > "$OUT/run.log" || true
  else
    "$ADB" logcat -d -T "$start_ts" -v time -s E2E:I invar:I AndroidRuntime:E | grep "run=$run_id" > "$OUT/run.log" || true
  fi
  sed 's/^[0-9-]* //' "$OUT/run.log"
  grep -q "run=$run_id done$" "$OUT/run.log" || { echo "  not done in 30 s"; st=1; }
  if grep -qE 'SecurityException|FETCH failed|FATAL EXCEPTION' "$OUT/run.log"; then
    echo "  a SecurityException, a failed fetch or a crash"
    st=1
  fi
  if [ "$kind" = "least" ]; then
    grep -q '"phase":"waiting"' "$OUT/run.log" || { echo "  the fetch does not wait for a network that is not metered"; st=1; }
    grep -q "run=$run_id jobs=0$" "$OUT/run.log" || { echo "  expected zero pending jobs for least manifest"; st=1; }
  fi
  "$ADB" uninstall "$PKG" >/dev/null 2>&1 || true
  return $st
}

st=0
for k in "${kinds[@]}"; do
  echo "=== $k"
  build "$k"
  if check "$k"; then echo "=== $k passed"; else echo "=== $k FAILED"; st=1; fi
done
exit $st
