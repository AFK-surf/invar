#!/usr/bin/env bash
# End-to-end check of Android host self-drive (@hostapi.self_drive / groups.h mb_drive) on a real device or emulator:
# compiles real android_host.c + android_drive_app.c into libinvar_android.so (arm64-v8a, -ffp-contract=off), packages
# all dev.invar.* Java sources with MainActivity, installs and runs on the device, and verifies ANDROIDDRIVE PASS
# (without clearing device logcat, scoped by start time and app PID).
#
#   bash android/drive-e2e/e2e.sh run
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$HERE/../.." && pwd)"
SDK="${ANDROID_HOME:-$HOME/Library/Android/sdk}"
BT="$SDK/build-tools/36.0.0"
AJ="$SDK/platforms/android-36/android.jar"
JARS="${INVAR_ANDROID_JARS_DIR:-$HOME/.cache/invar/android-compile-jars}"
OUT_BASE="${E2E_OUT:-$ROOT/target}"
ADB="$SDK/platform-tools/adb"
PKG=dev.invar.drivee2e

[ "${1:-}" = "run" ] || { echo "usage: bash android/drive-e2e/e2e.sh run" >&2; exit 2; }

mkdir -p "$OUT_BASE"
OUT="$(mktemp -d "$OUT_BASE/android-drive-e2e.XXXXXX")"
mkdir -p "$OUT"/{res,gen,classes,dex,lib/arm64-v8a}
echo "output dir: $OUT"

cat > "$OUT/AndroidManifest.xml" <<EOF
<?xml version="1.0" encoding="utf-8"?>
<manifest xmlns:android="http://schemas.android.com/apk/res/android" package="$PKG">
    <uses-permission android:name="android.permission.INTERNET" />
    <uses-feature android:glEsVersion="0x00030000" android:required="true" />
    <application android:label="Drive E2E" android:hasCode="true" android:extractNativeLibs="true"
        android:theme="@android:style/Theme.Material.Light.NoActionBar">
        <activity android:name="dev.invar.DriveE2E" android:exported="true"
            android:launchMode="singleTask" android:windowSoftInputMode="adjustNothing"
            android:configChanges="orientation|screenSize|smallestScreenSize|screenLayout|keyboard|keyboardHidden|navigation|uiMode|density|fontScale|locale|layoutDirection|colorMode|touchscreen|mcc|mnc">
            <intent-filter>
                <action android:name="android.intent.action.MAIN" />
                <category android:name="android.intent.category.LAUNCHER" />
            </intent-filter>
        </activity>
    </application>
</manifest>
EOF

"$BT/aapt2" compile --dir "$ROOT/android/app/src/main/res" -o "$OUT/res/res.zip"
"$BT/aapt2" link -o "$OUT/base.apk" -I "$AJ" --manifest "$OUT/AndroidManifest.xml" --java "$OUT/gen" \
  --custom-package dev.invar --min-sdk-version 26 --target-sdk-version 36 "$OUT/res/res.zip"

cp="$AJ"
for j in "$JARS"/*.jar; do cp="$cp:$j"; done
javac -proc:none -Xlint:none -nowarn --release 17 -cp "$cp" -d "$OUT/classes" \
  "$ROOT"/android/app/src/main/java/dev/invar/*.java $(find "$ROOT/android/jzlib/src" -name '*.java') \
  "$OUT/gen/dev/invar/R.java" "$HERE"/src/dev/invar/*.java 2>"$OUT/javac.log" || { cat "$OUT/javac.log"; exit 1; }

ndk="$(ls -d "$SDK"/ndk/* | sort | tail -1)"
tag="$(ls "$ndk/toolchains/llvm/prebuilt" | head -1)"
CC="$ndk/toolchains/llvm/prebuilt/$tag/bin/aarch64-linux-android26-clang"
"$CC" -O2 -shared -fPIC -ffp-contract=off -Wall -Wextra -Wno-unused-parameter -Wno-unused-function \
  -I"$ROOT/packages/host/compat" -I"$ROOT/packages/host/native" \
  "$ROOT/packages/host/native/android_host.c" \
  "$ROOT/packages/host/native/film_none.c" \
  "$ROOT/packages/host/compat/pion_mb_compat.c" \
  "$ROOT/packages/hostapi/native/wake_bridge.c" \
  "$HERE/src/android_drive_app.c" \
  -o "$OUT/lib/arm64-v8a/libinvar_android.so" \
  -lGLESv3 -lEGL -landroid -llog -ljnigraphics -ldl -lz -lm

"$BT/d8" --min-api 26 --output "$OUT/dex" --lib "$AJ" $(find "$OUT/classes" -name '*.class') \
  2>"$OUT/d8.log" || { tail -30 "$OUT/d8.log"; exit 1; }

cp "$OUT/base.apk" "$OUT/unsigned.apk"
(cd "$OUT/dex" && zip -q "$OUT/unsigned.apk" classes*.dex)
(cd "$OUT" && zip -q unsigned.apk lib/arm64-v8a/libinvar_android.so)
"$BT/zipalign" -f 4 "$OUT/unsigned.apk" "$OUT/aligned.apk"
keytool -genkeypair -keystore "$OUT/e2e.keystore" -storepass e2e-pass -keypass e2e-pass -alias e2e -keyalg RSA \
  -keysize 2048 -validity 365 -dname "CN=e2e" >/dev/null 2>&1
"$BT/apksigner" sign --ks "$OUT/e2e.keystore" --ks-pass pass:e2e-pass --out "$OUT/e2e.apk" "$OUT/aligned.apk" 2>/dev/null

"$ADB" uninstall "$PKG" >/dev/null 2>&1 || true
"$ADB" install -r "$OUT/e2e.apk" >/dev/null
start_ts="$("$ADB" shell 'date +"%m-%d %H:%M:%S.000"' | tr -d '\r')"
"$ADB" shell am start -W -n "$PKG/dev.invar.DriveE2E" >/dev/null

app_pid=""
for i in $(seq 1 30); do
  sleep 1
  if [ -z "$app_pid" ]; then
    app_pid="$("$ADB" shell pidof "$PKG" 2>/dev/null | tr -d '\r' | awk '{print $1}' || true)"
  fi
  "$ADB" logcat -d -T "$start_ts" -s ANDROIDDRIVE:I | grep -qE 'ANDROIDDRIVE (PASS|FAILED)$' && break
done

if [ -n "$app_pid" ]; then
  "$ADB" logcat -d -T "$start_ts" --pid="$app_pid" -v time -s ANDROIDDRIVE:I invar:I AndroidRuntime:E | grep -v '^---------' > "$OUT/run.log" || true
else
  "$ADB" logcat -d -T "$start_ts" -v time -s ANDROIDDRIVE:I AndroidRuntime:E | grep -v '^---------' > "$OUT/run.log" || true
fi
sed 's/^[0-9-]* //' "$OUT/run.log"

st=0
grep -q 'ANDROIDDRIVE PASS$' "$OUT/run.log" || { echo "  did not reach ANDROIDDRIVE PASS"; st=1; }
grep -q 'FATAL EXCEPTION' "$OUT/run.log" && { echo "  FATAL EXCEPTION"; st=1; }
"$ADB" uninstall "$PKG" >/dev/null 2>&1 || true
exit $st
