#!/usr/bin/env bash
# Add the generated code to aapt2's APK before alignment and per-run signing.
set -euo pipefail
cd "${1:?build directory}"
export TZ=UTC LC_ALL=C
# ZIP's earliest DOS timestamp. Omit extra fields (Unix times, uid and gid).
lib=lib/arm64-v8a/libinvar_android.so
chmod 644 dex/classes*.dex "$lib"
touch -t 198001010000 dex/classes*.dex "$lib"
cp base.apk unsigned.apk
(cd dex && zip -Xq ../unsigned.apk classes*.dex)
zip -Xq unsigned.apk "$lib"
