#!/usr/bin/env bash
# End-to-end check of the Android host's browser (NativeViews' kind 5) on a device or emulator: a harness app
# (src/dev/invar/BrowserE2E.java) drives NativeViews as android_host.c does, with the app's own Java sources, AndroidX
# WebKit and a no-op stub of the app's native library, against a loopback HTTP server (server.py; the emulator reaches
# it at 10.0.2.2). Each phase is a cold start (`am force-stop` first).
#
#   bash android/browser-e2e/e2e.sh build                 # target/android-browser-e2e/e2e.apk (aapt2 + javac + d8 + apksigner, no Gradle)
#   bash android/browser-e2e/e2e.sh install
#   bash android/browser-e2e/e2e.sh serve &               # the loopback server, port 8765
#   bash android/browser-e2e/e2e.sh seq write read drop_active read idle read write read drop_cold read idle read
#   bash android/browser-e2e/e2e.sh seq features
#   bash android/browser-e2e/e2e.sh seq tmp tmpread       # a run's own profile: nothing of the run before's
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
OUT="${E2E_OUT:-$ROOT/target/android-browser-e2e}"
ADB="$SDK/platform-tools/adb"
PKG=dev.invar.e2e

build() {
  rm -rf "$OUT"
  mkdir -p "$OUT"/{res,gen,classes,dex,lib/arm64-v8a}
  "$BT/aapt2" compile --dir "$ROOT/android/app/src/main/res" -o "$OUT/res/res.zip"
  "$BT/aapt2" link -o "$OUT/base.apk" -I "$AJ" --manifest "$HERE/AndroidManifest.xml" --java "$OUT/gen" \
    --custom-package dev.invar --min-sdk-version 26 --target-sdk-version 36 "$OUT/res/res.zip"
  local cp="$AJ" j
  for j in "$JARS"/*.jar; do cp="$cp:$j"; done
  javac -proc:none -Xlint:none -nowarn --release 17 -cp "$cp" -d "$OUT/classes" \
    "$ROOT"/android/app/src/main/java/dev/invar/*.java $(find "$ROOT/android/jzlib/src" -name '*.java') \
    "$OUT/gen/dev/invar/R.java" "$HERE"/src/dev/invar/*.java 2>"$OUT/javac.log" || { cat "$OUT/javac.log"; exit 1; }
  # (the app's native library: each native method a no-op; the harness drives NativeViews alone)
  python3 "$HERE/stubs.py" "$OUT/classes" > "$OUT/stubs.c"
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
  echo "built $OUT/e2e.apk"
}

# A cold start in phase $1; its log (the harness's E2E lines and the host's own) when it is done.
phase() {
  "$ADB" shell am force-stop "$PKG"
  "$ADB" logcat -c
  "$ADB" shell am start -W -n "$PKG/dev.invar.BrowserE2E" --es phase "$1" >/dev/null
  local i
  for i in $(seq 1 90); do
    sleep 1
    "$ADB" logcat -d -s E2E:I | grep -q "phase $1 done" && break
  done
  "$ADB" logcat -d -v time -s E2E:I mbui:I AndroidRuntime:E | grep -v '^---------'
}

# What the device keeps of the browsers' profiles: their folders, and which hold a test account's cookie or storage.
disk() {
  "$ADB" shell "cd /data/data/$PKG/app_webview 2>/dev/null || exit 0; echo \"  disk: folders: \$(ls -d Default Prof* 2>/dev/null | tr '\n' ' ')\"; for d in Default Prof*; do for f in \"\$d/Cookies\" \"\$d/Local Storage/leveldb\"/*; do [ -f \"\$f\" ] || continue; for k in acct-a acct-b; do strings \"\$f\" 2>/dev/null | grep -q \"\$k\" && echo \"  disk: \$k in \$f\"; done; done; done" 2>/dev/null || true
}

case "${1:-}" in
  build) build ;;
  install) "$ADB" install -r "$OUT/e2e.apk" ;;
  clear) "$ADB" shell pm clear "$PKG" ;;
  serve) mkdir -p "$OUT" && exec python3 -I "$HERE/server.py" 8765 "$OUT/server.log" ;;
  seq)
    shift
    n=0
    for ph in "$@"; do
      n=$((n + 1))
      echo "=== $n $ph (cold start after am force-stop)"
      phase "$ph" | grep -E 'E2E|browser (find|download|new window|left)|refused' | sed 's/^[0-9-]* //'
      # (the device's files: readable where adb runs as root, an emulator's google_apis image)
      disk
    done
    ;;
  *) sed -n '2,16p' "$0"; exit 2 ;;
esac
