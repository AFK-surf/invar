#!/usr/bin/env bash
# Verify the Android 6th-platform host layer:
#   1. Compile & run pure-JDK unit tests (FramePacerTest, PresentTrackerTest, ThermalStateTest, FrameSchedulerPropertyTest, ImeRequestTest, ImeSessionTest, ImeKindsTest (step 4, against android.jar), FrameMailTest, TouchMovesTest, RawPremulTest, ImageMipsTest, HvccTest, GlyphsAheadTest, GlyphTrimTest, HighTextContrastTest, TextPiecesTest, ClusterKeysTest, TextFacesTest, UrlOpenerTest, UrlPartsTest, BrowserSettingsTest, DownloadNamesTest, BrowserProfilesTest, UrlLaunchQueueTest, InputMarkTest, UpdatesQueueTest, InstallConfirmGateTest, UpdateFetchTest, DexMetadataTest, NoticesQueueTest, ThemePrefsTest, WindowCornersTest, HostInputCacheTest, OrientationStateTest, SitePolicyTest, NativeViewsPictureTest (step 4, against android.jar + cached jars), NativeViewsStateTest (step 4, against android.jar + cached jars + stubs), ExternalNativesRuntimeTest, ExternalLoopbackRuntimeTest)
#   2. Compile android_host.c (+ film_none.c + pion_mb_compat.c + wake_bridge.c) via Android NDK
#      aarch64-linux-android26-clang and syntax-check android_host.c for API 24 when available
#   3. Verify 100% 1-to-1 bidirectional JNI parity across ALL dev/invar/*.java classes <-> android_host.c
#      and complete coverage of all host_native.pion / pion_mb_compat.c mb_* symbols
#   4. Compile all android/app/src/main/java/dev/invar/*.java + jzlib sources with javac
#      (-proc:none -XDshould-stop.ifError=FLOW) against local Android SDK android.jar (+ cached AARs)
#      and verify external-package (com.example.app) compilation & encapsulation of dev.invar.* public API
#   5. Brand hygiene gate (zero stale brand / internal identifiers)
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT"

STATIC_ONLY=0
CI_FAST=0
REQUIRE_AARS=0
for arg in "$@"; do
  case "$arg" in
    --static-only) STATIC_ONLY=1 ;;
    --ci) CI_FAST=1 ;;
    --require-aars) REQUIRE_AARS=1 ;;
    *)
      echo "Unknown argument: $arg" >&2
      exit 2
      ;;
  esac
done

if [ "$STATIC_ONLY" -eq 1 ] && [ "$REQUIRE_AARS" -eq 1 ]; then
  echo "ERROR: --static-only cannot be combined with --require-aars (step 4 is skipped in static-only mode)" >&2
  exit 2
fi

# (asked for with a directory of jars that is not whole: said before anything is compiled)
if [ "$REQUIRE_AARS" -eq 1 ] && [ -n "${INVAR_ANDROID_JARS_DIR:-}" ] \
  && ! python3 scripts/fetch-android-compile-jars.py --check --out "$INVAR_ANDROID_JARS_DIR" >&2; then
  echo "ERROR: --require-aars specified, but the compile jars in $INVAR_ANDROID_JARS_DIR are missing or not the pinned ones (run: python3 scripts/fetch-android-compile-jars.py)" >&2
  exit 1
fi

TMP_DIRS=()
cleanup() {
  for d in "${TMP_DIRS[@]:-}"; do
    if [ -n "$d" ]; then
      rm -rf "$d"
    fi
  done
}
trap cleanup EXIT

JAVAC_BIN=""
JAVA_BIN=""
NDK_CC=""
if command -v javac >/dev/null 2>&1 && command -v java >/dev/null 2>&1; then
  JAVAC_BIN="$(command -v javac)"
  JAVA_BIN="$(command -v java)"
elif [ -n "${JAVA_HOME:-}" ] && [ -x "$JAVA_HOME/bin/javac" ]; then
  JAVAC_BIN="$JAVA_HOME/bin/javac"
  JAVA_BIN="$JAVA_HOME/bin/java"
elif [ -x /usr/libexec/java_home ]; then
  JH="$(/usr/libexec/java_home 2>/dev/null || true)"
  if [ -n "$JH" ] && [ -x "$JH/bin/javac" ]; then
    JAVAC_BIN="$JH/bin/javac"
    JAVA_BIN="$JH/bin/java"
  fi
fi

# javac and javap live for a second or two: the first compiler alone costs a quarter of the CPU, for the same classes.
JAVAC=("$JAVAC_BIN" -J-XX:TieredStopAtLevel=1)

if [ "$STATIC_ONLY" -eq 0 ] && [ -n "$JAVAC_BIN" ]; then
  DENSITY_TEST_OUT="$(mktemp -d /tmp/invar-android-density.XXXXXX)"
  TMP_DIRS+=("$DENSITY_TEST_OUT")
  "${JAVAC[@]}" -d "$DENSITY_TEST_OUT" \
    android/app/src/main/java/dev/invar/CameraLuma.java \
    android/app/src/main/java/dev/invar/CameraPreview.java \
    android/camera/CameraLumaTest.java \
    android/app/src/main/java/dev/invar/DisplayDensity.java \
    android/app/src/main/java/dev/invar/WindowCorners.java \
    android/density/DisplayDensityTest.java \
    android/corners/WindowCornersTest.java \
    android/app/src/main/java/dev/invar/HostInputCache.java \
    android/host/HostInputCacheTest.java \
    android/app/src/main/java/dev/invar/GlyphTrim.java \
    android/app/src/main/java/dev/invar/HighTextContrast.java \
    android/text/HighTextContrastTest.java \
    android/app/src/main/java/dev/invar/OrientationState.java \
    android/host/OrientationStateTest.java \
    android/app/src/main/java/dev/invar/WindowCaptureState.java \
    android/host/WindowCaptureStateTest.java \
    android/app/src/main/java/dev/invar/LogicThreadGate.java \
    android/host/LogicThreadGateTest.java \
    android/app/src/main/java/dev/invar/KeepStage.java \
    android/keeps/KeepStageTest.java \
    android/app/src/main/java/dev/invar/UrlParts.java \
    android/app/src/main/java/dev/invar/SitePolicy.java \
    android/url/SitePolicyTest.java \
    android/app/src/main/java/dev/invar/PageError.java \
    android/url/PageErrorTest.java \
    android/app/src/main/java/dev/invar/PageLoad.java \
    android/url/PageLoadTest.java
  "$JAVA_BIN" -cp "$DENSITY_TEST_OUT" dev.invar.CameraLumaTest
  "$JAVA_BIN" -cp "$DENSITY_TEST_OUT" dev.invar.DisplayDensityTest
  "$JAVA_BIN" -cp "$DENSITY_TEST_OUT" dev.invar.WindowCornersTest
  "$JAVA_BIN" -cp "$DENSITY_TEST_OUT" dev.invar.HostInputCacheTest
  "$JAVA_BIN" -cp "$DENSITY_TEST_OUT" dev.invar.HighTextContrastTest
  "$JAVA_BIN" -cp "$DENSITY_TEST_OUT" dev.invar.OrientationStateTest
  "$JAVA_BIN" -cp "$DENSITY_TEST_OUT" dev.invar.WindowCaptureStateTest
  "$JAVA_BIN" -cp "$DENSITY_TEST_OUT" dev.invar.LogicThreadGateTest
  "$JAVA_BIN" -cp "$DENSITY_TEST_OUT" dev.invar.KeepStageTest
  "$JAVA_BIN" -cp "$DENSITY_TEST_OUT" dev.invar.SitePolicyTest
  "$JAVA_BIN" -cp "$DENSITY_TEST_OUT" dev.invar.PageErrorTest
  "$JAVA_BIN" -cp "$DENSITY_TEST_OUT" dev.invar.PageLoadTest
fi

if [ "$STATIC_ONLY" -eq 0 ] && [ "$CI_FAST" -eq 0 ]; then
echo "==> [1/5] Checking JDK & running pure-JDK Android host unit tests"

if [ -n "$JAVAC_BIN" ]; then
  TEST_OUT="$(mktemp -d /tmp/invar-android-tests.XXXXXX)"
  TMP_DIRS+=("$TEST_OUT")
  "${JAVAC[@]}" -d "$TEST_OUT" \
    android/app/src/main/java/dev/invar/FramePacer.java \
    android/app/src/main/java/dev/invar/FrameScheduler.java \
    android/app/src/main/java/dev/invar/RateVoter.java \
    android/app/src/main/java/dev/invar/FrameTelemetry.java \
    android/app/src/main/java/dev/invar/DriveScheduler.java \
    android/app/src/main/java/dev/invar/ImeRequest.java \
    android/app/src/main/java/dev/invar/ImeSession.java \
    android/app/src/main/java/dev/invar/FrameMail.java \
    android/app/src/main/java/dev/invar/GlSyncCoordinator.java \
    android/app/src/main/java/dev/invar/PresentTracker.java \
    android/app/src/main/java/dev/invar/ThermalState.java \
    android/app/src/main/java/dev/invar/TouchMoves.java \
    android/app/src/main/java/dev/invar/RawPremul.java \
    android/app/src/main/java/dev/invar/Hvcc.java \
    android/app/src/main/java/dev/invar/GlyphsAhead.java \
    android/app/src/main/java/dev/invar/GlyphTrim.java \
    android/app/src/main/java/dev/invar/TextPieces.java \
    android/app/src/main/java/dev/invar/KeyTable.java \
    android/app/src/main/java/dev/invar/ClusterKeys.java \
    android/app/src/main/java/dev/invar/TextFaces.java \
    android/app/src/main/java/dev/invar/WordCache.java \
    android/app/src/main/java/dev/invar/UrlOpener.java \
    android/app/src/main/java/dev/invar/UrlParts.java \
    android/app/src/main/java/dev/invar/BrowserSettings.java \
    android/app/src/main/java/dev/invar/BrowserScrollState.java \
    android/app/src/main/java/dev/invar/BrowserBottomInsetState.java \
    android/app/src/main/java/dev/invar/BrowserSnapshotState.java \
    android/app/src/main/java/dev/invar/DownloadNames.java \
    android/app/src/main/java/dev/invar/BrowserProfiles.java \
    android/app/src/main/java/dev/invar/UrlLaunchQueue.java \
    android/app/src/main/java/dev/invar/OpenTabState.java \
    android/app/src/main/java/dev/invar/InputMark.java \
    android/app/src/main/java/dev/invar/UpdatesQueue.java \
    android/app/src/main/java/dev/invar/InstallConfirmGate.java \
    android/app/src/main/java/dev/invar/UpdateFetch.java \
    android/app/src/main/java/dev/invar/DexMetadata.java \
    android/app/src/main/java/dev/invar/NoticesQueue.java \
    android/app/src/main/java/dev/invar/ThemePrefs.java \
    android/app/src/main/java/dev/invar/BackEventSanitizer.java \
    android/app/src/main/java/dev/invar/GalleryTopN.java \
    android/app/src/main/java/dev/invar/ImageUploadQueue.java \
    android/app/src/main/java/dev/invar/ImageMips.java \
    android/app/src/main/java/dev/invar/GrabState.java \
    android/app/src/main/java/dev/invar/ShareStore.java \
    android/app/src/main/java/dev/invar/WebFileChooser.java \
    android/app/src/main/java/dev/invar/DebugProps.java \
    android/pacer/FramePacerTest.java \
    android/pacer/DriveSchedulerTest.java \
    android/pacer/FrameSchedulerPropertyTest.java \
    android/pacer/PresentTrackerTest.java \
    android/pacer/ThermalStateTest.java \
    android/ime/ImeRequestTest.java \
    android/ime/ImeSessionTest.java \
    android/mail/FrameMailTest.java \
    android/mail/ImageUploadQueueTest.java \
    android/touch/TouchMovesTest.java \
    android/mail/RawPremulTest.java \
    android/mail/ImageMipsTest.java \
    android/stream/HvccTest.java \
    android/text/GlyphsAheadTest.java \
    android/text/GlyphTrimTest.java \
    android/text/TextPiecesTest.java \
    android/text/ClusterKeysTest.java \
    android/text/TextFacesTest.java \
    android/text/WordCacheTest.java \
    android/url/UrlOpenerTest.java \
    android/url/UrlPartsTest.java \
    android/url/BrowserSettingsTest.java \
    android/url/BrowserScrollStateTest.java \
    android/url/BrowserBottomInsetStateTest.java \
    android/url/BrowserSnapshotStateTest.java \
    android/url/DownloadNamesTest.java \
    android/url/BrowserProfilesTest.java \
    android/url/UrlLaunchQueueTest.java \
    android/url/OpenTabStateTest.java \
    android/url/InputMarkTest.java \
    android/updates/UpdatesQueueTest.java \
    android/updates/InstallConfirmGateTest.java \
    android/updates/UpdateFetchTest.java \
    android/updates/DexMetadataTest.java \
    android/notices/NoticesQueueTest.java \
    android/theme/ThemePrefsTest.java \
    android/back/BackEventSanitizerTest.java \
    android/gallery/GalleryTopNTest.java \
    android/grab/GrabStateTest.java \
    android/shares/ShareStoreTest.java \
    android/props/DebugPropsTest.java
  "$JAVA_BIN" -cp "$TEST_OUT" dev.invar.FramePacerTest
  "$JAVA_BIN" -cp "$TEST_OUT" dev.invar.DriveSchedulerTest
  "$JAVA_BIN" -cp "$TEST_OUT" dev.invar.FrameSchedulerPropertyTest
  "$JAVA_BIN" -cp "$TEST_OUT" dev.invar.PresentTrackerTest
  "$JAVA_BIN" -cp "$TEST_OUT" dev.invar.ThermalStateTest
  "$JAVA_BIN" -cp "$TEST_OUT" dev.invar.ImeRequestTest
  "$JAVA_BIN" -cp "$TEST_OUT" dev.invar.ImeSessionTest
  "$JAVA_BIN" -cp "$TEST_OUT" dev.invar.FrameMailTest
  "$JAVA_BIN" -cp "$TEST_OUT" dev.invar.ImageUploadQueueTest
  "$JAVA_BIN" -cp "$TEST_OUT" dev.invar.TouchMovesTest
  "$JAVA_BIN" -cp "$TEST_OUT" dev.invar.RawPremulTest
  "$JAVA_BIN" -cp "$TEST_OUT" dev.invar.ImageMipsTest
  "$JAVA_BIN" -cp "$TEST_OUT" dev.invar.HvccTest
  "$JAVA_BIN" -cp "$TEST_OUT" dev.invar.GlyphsAheadTest
  "$JAVA_BIN" -cp "$TEST_OUT" dev.invar.GlyphTrimTest
  "$JAVA_BIN" -cp "$TEST_OUT" dev.invar.TextPiecesTest
  "$JAVA_BIN" -cp "$TEST_OUT" dev.invar.ClusterKeysTest
  "$JAVA_BIN" -cp "$TEST_OUT" dev.invar.TextFacesTest
  "$JAVA_BIN" -cp "$TEST_OUT" dev.invar.WordCacheTest
  "$JAVA_BIN" -cp "$TEST_OUT" dev.invar.UrlOpenerTest
  "$JAVA_BIN" -cp "$TEST_OUT" dev.invar.UrlPartsTest
  "$JAVA_BIN" -cp "$TEST_OUT" dev.invar.BrowserSettingsTest
  "$JAVA_BIN" -cp "$TEST_OUT" dev.invar.BrowserScrollStateTest
  "$JAVA_BIN" -cp "$TEST_OUT" dev.invar.BrowserBottomInsetStateTest
  "$JAVA_BIN" -cp "$TEST_OUT" dev.invar.BrowserSnapshotStateTest
  "$JAVA_BIN" -cp "$TEST_OUT" dev.invar.DownloadNamesTest
  "$JAVA_BIN" -cp "$TEST_OUT" dev.invar.BrowserProfilesTest
  "$JAVA_BIN" -cp "$TEST_OUT" dev.invar.UrlLaunchQueueTest
  "$JAVA_BIN" -cp "$TEST_OUT" dev.invar.OpenTabStateTest
  "$JAVA_BIN" -cp "$TEST_OUT" dev.invar.InputMarkTest
  "$JAVA_BIN" -cp "$TEST_OUT" dev.invar.UpdatesQueueTest
  "$JAVA_BIN" -cp "$TEST_OUT" dev.invar.InstallConfirmGateTest
  "$JAVA_BIN" -cp "$TEST_OUT" dev.invar.UpdateFetchTest
  "$JAVA_BIN" -cp "$TEST_OUT" dev.invar.DexMetadataTest
  "$JAVA_BIN" -cp "$TEST_OUT" dev.invar.NoticesQueueTest
  "$JAVA_BIN" -cp "$TEST_OUT" dev.invar.DebugPropsTest
  "$JAVA_BIN" -cp "$TEST_OUT" dev.invar.ThemePrefsTest
  "$JAVA_BIN" -cp "$TEST_OUT" dev.invar.BackEventSanitizerTest
  "$JAVA_BIN" -cp "$TEST_OUT" dev.invar.GalleryTopNTest
  "$JAVA_BIN" -cp "$TEST_OUT" dev.invar.GrabStateTest
  "$JAVA_BIN" -cp "$TEST_OUT" dev.invar.ShareStoreTest

  WEB_AUTH_TEST_OUT="$(mktemp -d /tmp/invar-android-web-auth-tests.XXXXXX)"
  TMP_DIRS+=("$WEB_AUTH_TEST_OUT")
  "${JAVAC[@]}" -cp "$TEST_OUT" -d "$WEB_AUTH_TEST_OUT" \
    android/app/src/main/java/dev/invar/WebAuth.java \
    android/app/src/main/java/dev/invar/StartedWith.java \
    android/app/src/main/java/dev/invar/SharesWaiting.java android/url/auth/*.java
  "$JAVA_BIN" -ea -cp "$WEB_AUTH_TEST_OUT:$TEST_OUT" dev.invar.WebAuthTest
  "$JAVA_BIN" -ea -cp "$WEB_AUTH_TEST_OUT:$TEST_OUT" dev.invar.StartedWithTest

  API_TEST_OUT="$(mktemp -d /tmp/invar-android-api-tests.XXXXXX)"
  TMP_DIRS+=("$API_TEST_OUT")
  "${JAVAC[@]}" -d "$API_TEST_OUT" \
    android/app/src/main/java/dev/invar/Natives.java \
    android/app/src/main/java/dev/invar/Loopback.java \
    android/api/stubs/dev/invar/Host.java \
    android/api/stubs/dev/invar/Native.java \
    android/api/stubs/dev/invar/LoginService.java \
    android/api/NativesTestBridge.java \
    android/api/ExternalNativesRuntimeTest.java \
    android/api/ExternalLoopbackRuntimeTest.java
  "$JAVA_BIN" -cp "$API_TEST_OUT" com.example.app.ExternalNativesRuntimeTest
  "$JAVA_BIN" -cp "$API_TEST_OUT" com.example.app.ExternalLoopbackRuntimeTest
else
  echo "  SKIP: javac/java not found on this machine"
fi
fi

if [ "$STATIC_ONLY" -eq 0 ]; then
echo "==> [2/5] Verifying android_host.c C/JNI compilation"
NDK_DIR="${ANDROID_NDK_HOME:-${ANDROID_NDK_ROOT:-}}"
if [ -z "$NDK_DIR" ]; then
  for cand in \
    "$HOME/Library/Android/sdk/ndk"/* \
    "${ANDROID_HOME:-/nonexistent}/ndk"/* \
    "$HOME/Android/Sdk/ndk"/* \
    /opt/android-sdk/ndk/*; do
    if [ -d "$cand/toolchains/llvm/prebuilt" ]; then
      NDK_DIR="$cand"
    fi
  done
fi

NDK_CC=""
NDK_AR=""
NDK_NM=""
if [ -n "$NDK_DIR" ]; then
  PREBUILT="$(ls -d "$NDK_DIR/toolchains/llvm/prebuilt"/* 2>/dev/null | head -n 1 || true)"
  if [ -n "$PREBUILT" ] && [ -x "$PREBUILT/bin/aarch64-linux-android26-clang" ]; then
    NDK_CC="$PREBUILT/bin/aarch64-linux-android26-clang"
    NDK_AR="$PREBUILT/bin/llvm-ar"
    NDK_NM="$PREBUILT/bin/llvm-nm"
  fi
fi

HOST_FLAGS=(-Wall -Wextra -Wno-unused-parameter -Wno-unused-function -Ipackages/host/compat -Ipackages/host/native)
if [ -n "$NDK_CC" ]; then
  NDK_CC24="$PREBUILT/bin/aarch64-linux-android24-clang"
  if [ -x "$NDK_CC24" ]; then
    echo "  Checking android_host.c for API 24"
    API24_TMP="$(mktemp -d /tmp/invar-android-api24.XXXXXX)"
    TMP_DIRS+=("$API24_TMP")
    "$NDK_CC24" -O2 -fPIC -ffp-contract=off "${HOST_FLAGS[@]}" -Werror=implicit-function-declaration \
      -c packages/host/native/android_host.c -o "$API24_TMP/android_host_24.o"
    NDK_OBJDUMP="$PREBUILT/bin/llvm-objdump"
    if [ -x "$NDK_NM" ] && [ -x "$NDK_OBJDUMP" ]; then
      NDK_NM="$NDK_NM" NDK_OBJDUMP="$NDK_OBJDUMP" API24_OBJ="$API24_TMP/android_host_24.o" python3 - <<'PY'
import os, re, subprocess, sys

nm = os.environ["NDK_NM"]
objdump = os.environ["NDK_OBJDUMP"]
obj = os.environ["API24_OBJ"]

undef = subprocess.check_output([nm, "-u", obj], text=True)
if "AHardwareBuffer_fromHardwareBuffer" in undef:
    print("ERROR: API 24 android_host.o must not hard-link AHardwareBuffer_fromHardwareBuffer", file=sys.stderr)
    sys.exit(1)
for sym in ("dlopen", "dlsym"):
    if not re.search(rf"\bU\s+{sym}(?:@|\s|$)", undef):
        print(f"ERROR: API 24 android_host.o missing runtime loader symbol {sym}", file=sys.stderr)
        sys.exit(1)

data = open(obj, "rb").read()
for needle in (
    b"AHardwareBuffer_fromHardwareBuffer",
    b"libandroid.so",
    b"eglGetNativeClientBufferANDROID",
    b"eglCreateImageKHR",
    b"eglDestroyImageKHR",
    b"glEGLImageTargetTexture2DOES",
    b"EGL_ANDROID_get_native_client_buffer",
    b"GL_OES_EGL_image_external_essl3",
):
    if needle not in data:
        print(f"ERROR: API 24 android_host.o missing runtime lookup string {needle.decode()}", file=sys.stderr)
        sys.exit(1)

imp = subprocess.check_output(
    [objdump, "-dr", "--disassemble-symbols=Java_dev_invar_NativeViews_importHardwareBuffer", obj],
    text=True,
)
for req in ("eglGetCurrentDisplay", "eglGetCurrentContext", "glActiveTexture"):
    if req not in imp:
        print(f"ERROR: API 24 importHardwareBuffer is missing {req} (compiled as stub?)", file=sys.stderr)
        sys.exit(1)
if not ("dlsym" in imp or "ahb_egl_ready" in imp):
    print("ERROR: API 24 importHardwareBuffer missing runtime symbol lookup path", file=sys.stderr)
    sys.exit(1)
if "dlsym" not in imp:
    ready = subprocess.check_output(
        [objdump, "-dr", "--disassemble-symbols=ahb_egl_ready", obj],
        text=True,
    )
    if "dlsym" not in ready or "dlopen" not in ready:
        print("ERROR: API 24 ahb_egl_ready missing dlsym/dlopen lookup", file=sys.stderr)
        sys.exit(1)

des = subprocess.check_output(
    [objdump, "-dr", "--disassemble-symbols=Java_dev_invar_NativeViews_destroyEglImage", obj],
    text=True,
)
if "eglGetCurrentDisplay" not in des:
    print("ERROR: API 24 destroyEglImage is missing eglGetCurrentDisplay (compiled as stub?)", file=sys.stderr)
    sys.exit(1)
print("  OK   API 24 android_host.o compiles real runtime-lookup EGLImage import/destroy paths (no AHB hard link)")
PY
    else
      echo "ERROR: API 24 EGLImage gate requires llvm-nm and llvm-objdump in $PREBUILT/bin" >&2
      exit 1
    fi
  fi
  if [ "$CI_FAST" -eq 1 ]; then
    echo "  Checking android_host.c for API 26"
    "$NDK_CC" "${HOST_FLAGS[@]}" -fsyntax-only -Werror=implicit-function-declaration packages/host/native/android_host.c
  fi
fi

# A library linked with the host package's [link.android] flags, its segments' alignment read back (--ci too: a few
# lines of C of its own, nothing of the host compiled).
if [ -n "$NDK_CC" ]; then
  PAGES_TMP="$(mktemp -d /tmp/invar-android-pages.XXXXXX)"
  TMP_DIRS+=("$PAGES_TMP")
  LINK_FLAGS=()
  while IFS= read -r f; do
    if [ -n "$f" ]; then LINK_FLAGS+=("$f"); fi
  done < <(python3 -c '
import re
s = open("packages/host/pion.toml", encoding="utf-8").read().split("[link.android]", 1)[1].split("\n[", 1)[0]
m = re.search(r"^flags\s*=\s*\[(.*?)\]", s, re.M | re.S)
print("\n".join(re.findall(r"\"([^\"]+)\"", m.group(1)) if m else []))')
  echo 'int pages_probe = 1; int pages_get(void) { return pages_probe; }' > "$PAGES_TMP/pages.c"
  "$NDK_CC" -O2 -fPIC -shared "$PAGES_TMP/pages.c" ${LINK_FLAGS[@]+"${LINK_FLAGS[@]}"} -o "$PAGES_TMP/pages.so"
  "$PREBUILT/bin/llvm-readelf" -lW "$PAGES_TMP/pages.so" > "$PAGES_TMP/segments"
  if ! awk '$1 == "LOAD" { n++; if ($NF != "0x4000") bad = 1 } END { exit !n || bad }' "$PAGES_TMP/segments"; then
    echo "ERROR: a library linked with packages/host's [link.android] flags is not aligned to 16 KB pages:" >&2
    cat "$PAGES_TMP/segments" >&2
    exit 1
  fi
  echo "  OK   a library linked with [link.android] flags is aligned to 16 KB pages"
elif [ "${CI:-}" = true ]; then
  echo "ERROR: no NDK found on CI: [link.android]'s page size was not checked" >&2
  exit 1
fi

if [ -z "$NDK_CC" ]; then
  echo "  NDK not found; skipping NDK checks"
elif [ "$CI_FAST" -eq 0 ]; then
  OUT_DIR="${INVAR_ANDROID_OUT:-$ROOT/target/android-host}"
  OBJ_DIR="$OUT_DIR/obj"
  LIB="$OUT_DIR/libinvar_host_android.a"
  mkdir -p "$OBJ_DIR"
  rm -f "$OBJ_DIR"/*.o "$LIB"

  echo "  NDK CC: $NDK_CC"
  "$NDK_CC" -O2 -fPIC -Wall -Wextra -Wno-unused-parameter -Ipackages/host/compat -Ipackages/host/native \
    -c packages/hostapi/native/wake_bridge.c -o "$OBJ_DIR/wake_bridge.o"
  "$NDK_CC" -O2 -fPIC -Wall -Wextra -Wno-unused-parameter -Ipackages/host/compat -Ipackages/host/native \
    -c packages/host/compat/pion_mb_compat.c -o "$OBJ_DIR/pion_mb_compat.o"
  "$NDK_CC" -O2 -fPIC -Wall -Wextra -Wno-unused-parameter -Ipackages/host/compat -Ipackages/host/native \
    -c packages/host/native/film_none.c -o "$OBJ_DIR/film_none.o"
  "$NDK_CC" -O2 -fPIC -ffp-contract=off "${HOST_FLAGS[@]}" \
    -c packages/host/native/android_host.c -o "$OBJ_DIR/android_host.o"

  "$NDK_AR" rcs "$LIB" \
    "$OBJ_DIR/wake_bridge.o" \
    "$OBJ_DIR/pion_mb_compat.o" \
    "$OBJ_DIR/film_none.o" \
    "$OBJ_DIR/android_host.o"
  echo "  Archive built: $LIB"

  NM_OUT="$("$NDK_NM" -g --defined-only "$LIB")"
  REQUIRED_SYMS=(
    mb_android_vm
    invar_android_vm
    mb_host_run
    mb_host_present
    mb_host_ways_here
    mb_host_group_way
    mb_host_self_drive
    mb_host_render_dirty
    mb_host_render_scroll_shift
    mb_host_layer_supported
    mb_host_layer_render
    mb_host_layer_destroy
    mb_host_layer_read_rgba
    pion_host_spin_layers_able
    pion_host_spin_layers_begin
    pion_host_spin_layers_put
    pion_host_spin_layers_end
    mb_host_shader_create
    mb_host_shader_destroy
    mb_host_shader_run
    mb_host_mic_start
    mb_host_mic_stop
    mb_host_mic_poll
    mb_host_tilt_start
    mb_host_tilt_stop
    mb_host_tilt_poll
    mb_host_midi_start
    mb_host_midi_stop
    mb_host_midi_inputs
    mb_host_midi_open
    mb_host_midi_close
    mb_host_midi_poll
    mb_host_glass_light_angle
    mb_host_window_center
    mb_host_window_hide
    mb_host_window_show
    mb_host_window_set_frame
    mb_host_window_set_visible
    mb_host_window_set_hit_rects
    mb_host_wake_now
    mb_host_wake_now_ptr
    mb_host_set_ime
    mb_host_ime_field_session
    mb_host_update_mark_ready
    mb_host_ime_let_go
    mb_host_shape
    mb_host_shape_detached
    mb_host_glyph_ink_bbox
    mb_host_glyph_ink_bbox_detached
    mb_host_glyph_ink_bbox_detached_able
    mb_host_shape_detached_able
    mb_host_image_load
    mb_host_clipboard_set
    mb_host_clipboard_set_result
    mb_host_clipboard_set_html_result
    mb_host_clipboard_secret_result
    mb_host_clipboard_image_result
    mb_host_system_dark
    mb_host_pointer_kinds
    mb_host_hover_kinds
    mb_host_a11y_on
    mb_host_a11y_tree
    mb_host_app_scheme
    mb_host_display_hz
    mb_host_thread_rusage
    mb_host_thread_rusage_n
    mb_host_thread_run_delay_ms
    mb_host_present_sample
    mb_host_present_stages
    mb_host_gl_sync_took
    mb_host_present_classes
    mb_host_recent
    mb_host_web_auth
    mb_host_web_auth_take_pending
    mb_host_close_tab
    mb_stream_route_take
    mb_stream_route_acks
    mb_stream_route_acks_wait
    invar_host_app_calls_utf8
    invar_host_app_said_utf8
    invar_host_app_tell_utf8
    invar_host_post_next_utf8
    invar_host_post_json_utf8
    mb_host_post_peek_bytes
    invar_host_post_drop_utf8
    mbf_supported
    invar_hostapi_set_native_wake
    invar_hostapi_call_native_wake
    invar_hostapi_set_native_log
    invar_hostapi_call_native_log
    invar_hostapi_set_native_picked
    invar_hostapi_call_native_pk_read
    invar_hostapi_call_native_pk_release
    invar_hostapi_set_native_idle
    invar_hostapi_call_native_idle
    invar_hostapi_set_native_capture_prewarm
    invar_hostapi_call_native_capture_prewarm
    invar_hostapi_set_native_shape
    invar_hostapi_call_native_shape
    invar_hostapi_prewarm_open
    invar_hostapi_prewarm_submit
    invar_hostapi_prewarm_cancel
    invar_hostapi_prewarm_close
    invar_hostapi_prewarm_ready
    invar_hostapi_prewarm_peek
    invar_hostapi_prewarm_take
    invar_hostapi_prewarm_skip
    invar_hostapi_env_get
    pion_host_run
    pion_host_present
    pion_host_shape
    pion_host_clipboard_image_result
    Java_dev_invar_Native_start
    Java_dev_invar_Native_frame
    Java_dev_invar_Native_surfaceCreated
    Java_dev_invar_Native_micPcm
    Java_dev_invar_Native_micState
    Java_dev_invar_MBView_glDrawn
    Java_dev_invar_MBView_glPresentDelta
    Java_dev_invar_NativeViews_part
    Java_dev_invar_NativeViews_texture
    Java_dev_invar_NativeViews_importHardwareBuffer
    Java_dev_invar_NativeViews_destroyEglImage
    Java_dev_invar_Streams_avcLengthSize
    Java_dev_invar_Streams_avcCsd
    Java_dev_invar_Streams_annexB
    Java_dev_invar_Streams_routed
    Java_dev_invar_Streams_routeAck
    Java_dev_invar_Streams_routeAckWait
    Java_dev_invar_StreamLayer_under
    JNI_OnLoad
  )
  MISSING=0
  for sym in "${REQUIRED_SYMS[@]}"; do
    if grep -q " T ${sym}$" <<< "$NM_OUT"; then
      echo "  OK   $sym"
    else
      echo "  MISS $sym" >&2
      MISSING=1
    fi
  done
  if [ "$MISSING" -ne 0 ]; then
    echo "ERROR: Missing required Android host symbols in $LIB!" >&2
    exit 1
  fi

  echo "  Verifying packages/film Android bridge (-fPIC compile + NDK link)"
  "$NDK_CC" -O2 -fPIC -Wall -Wextra -Werror -Ipackages/film/native \
    -c packages/film/native/film_bridge.c -o "$OBJ_DIR/film_bridge.o"
  "$NDK_CC" -O2 -fPIC -Wall -Wextra -Werror -Ipackages/host/compat -Ipackages/film/native \
    packages/film/tests/win_film_bridge_test.c "$OBJ_DIR/film_bridge.o" "$OBJ_DIR/film_none.o" \
    -o "$OBJ_DIR/android_film_bridge_test"
  NDK_NM="$NDK_NM" FILM_OBJ="$OBJ_DIR/film_bridge.o" HOST_LIB="$LIB" python3 - <<'PY'
import os, re, subprocess, sys

nm = os.environ["NDK_NM"]
film_src = open("packages/film/src/film_native.pion", encoding="utf-8").read()
want_film = sorted(set(re.findall(r'extern "C"\s+fn\b[^=]*=\s*"(pion_film_[^"]+)"', film_src)))
if not want_film:
    print("ERROR: no pion_film_* externs found in packages/film/src/film_native.pion", file=sys.stderr)
    sys.exit(1)

def defined_syms(path):
    out = subprocess.check_output([nm, "-g", "--defined-only", path], text=True)
    syms = set()
    for line in out.splitlines():
        parts = line.split()
        if len(parts) >= 3 and parts[-2] == "T":
            syms.add(parts[-1])
    return syms

def undef_syms(path):
    out = subprocess.check_output([nm, "-u", path], text=True)
    return {line.strip().split()[-1] for line in out.splitlines() if line.strip()}

film_def = defined_syms(os.environ["FILM_OBJ"])
missing_exports = [s for s in want_film if s not in film_def]
if missing_exports:
    print(f"ERROR: Android film_bridge.o missing pion_film_* exports: {missing_exports}", file=sys.stderr)
    sys.exit(1)

host_def = defined_syms(os.environ["HOST_LIB"])
host_refs = sorted(s for s in undef_syms(os.environ["FILM_OBJ"]) if s.startswith(("mbf_", "mb_", "pion_mb_", "moonbit_")))
missing_host = [s for s in host_refs if s not in host_def]
if missing_host:
    print(f"ERROR: Android film_bridge.o references symbols missing from libinvar_host_android.a: {missing_host}", file=sys.stderr)
    sys.exit(1)

print(f"  OK   Android film_bridge.o (-fPIC) exports all {len(want_film)} pion_film_* symbols, resolves {len(host_refs)} host/compat refs, and links android_film_bridge_test")
PY
fi
fi

echo "==> [3/5] Static bidirectional JNI parity & mb_* symbol coverage check"
NDK_CC="$NDK_CC" python3 - <<'PY'
import glob, os, re, shutil, subprocess, sys

java_natives = set()
for p in sorted(glob.glob("android/app/src/main/java/dev/invar/*.java")):
    cls = os.path.splitext(os.path.basename(p))[0]
    src = open(p, encoding="utf-8").read()
    for m in re.finditer(r"\bnative\s+[A-Za-z0-9_<>\[\]\.]+\s+([A-Za-z0-9_]+)\s*\(", src):
        java_natives.add(f"{cls}_{m.group(1)}")

android_c = open("packages/host/native/android_host.c", encoding="utf-8").read()
c_natives = set(re.findall(r"Java_dev_invar_([A-Za-z0-9_]+_[A-Za-z0-9_]+)\s*\(", android_c))

missing_in_c = sorted(java_natives - c_natives)
extra_in_c = sorted(c_natives - java_natives)
if missing_in_c or extra_in_c:
    print(f"ERROR: JNI mismatch! missing_in_c={missing_in_c}, extra_in_c={extra_in_c}", file=sys.stderr)
    sys.exit(1)
print(f"  OK   dev/invar/*.java <-> android_host.c bidirectional JNI 1:1 parity ({len(java_natives)} methods)")

def read_android_compat():
    cc = os.environ.get("NDK_CC", "").strip()
    if not cc or not os.path.isfile(cc):
        cc = shutil.which("clang") or shutil.which("cc") or ""
    if cc and os.environ.get("INVAR_TEST_NO_CC", "") != "1":
        proc = subprocess.run(
            [
                cc, "-E", "-P", "-D__ANDROID__", "-U_WIN32", "-U__APPLE__",
                "-Ipackages/host/compat", "-Ipackages/host/native",
                "packages/host/compat/pion_mb_compat.c",
            ],
            capture_output=True,
            text=True,
        )
        if proc.returncode == 0 and proc.stdout:
            return proc.stdout
    raw = open("packages/host/compat/pion_mb_compat.c", encoding="utf-8").read()
    # Fallback when no C preprocessor is installed: evaluate #if/#ifdef/#ifndef/#elif/#else/#endif
    # for Android (__ANDROID__=1, __linux__=1, _WIN32=0, __APPLE__=0).
    macros = {"__ANDROID__": 1, "__linux__": 1, "_WIN32": 0, "__APPLE__": 0}

    def eval_cond(expr):
        expr = re.sub(r"//.*", "", expr)
        expr = re.sub(r"/\*.*?\*/", "", expr)
        expr = re.sub(r"\bdefined\s*\(\s*([A-Za-z_][A-Za-z0-9_]*)\s*\)",
                      lambda m: "1" if macros.get(m.group(1), 0) else "0", expr)
        expr = re.sub(r"\bdefined\s+([A-Za-z_][A-Za-z0-9_]*)",
                      lambda m: "1" if macros.get(m.group(1), 0) else "0", expr)
        expr = re.sub(r"\b([A-Za-z_][A-Za-z0-9_]*)\b",
                      lambda m: str(macros.get(m.group(1), 0)), expr)
        expr = expr.replace("&&", " and ").replace("||", " or ")
        expr = re.sub(r"!(?!=)", " not ", expr)
        try:
            return bool(eval(expr, {"__builtins__": {}}, {}))
        except Exception:
            return False

    out = []
    # Stack entries: [parent_active, any_branch_taken, current_active]
    stack = []
    for line in raw.splitlines(True):
        s = line.strip()
        m = re.match(r"#\s*(ifdef|ifndef|if|elif|else|endif)\b(.*)", s)
        if m:
            kw, rest = m.group(1), m.group(2).strip()
            parent = stack[-1][2] if stack else True
            if kw == "ifdef":
                cond = bool(macros.get(rest.split()[0], 0)) if rest else False
                cur = parent and cond
                stack.append([parent, cur, cur])
            elif kw == "ifndef":
                cond = not bool(macros.get(rest.split()[0], 0)) if rest else True
                cur = parent and cond
                stack.append([parent, cur, cur])
            elif kw == "if":
                cond = eval_cond(rest)
                cur = parent and cond
                stack.append([parent, cur, cur])
            elif kw == "elif" and stack:
                p, taken, _ = stack[-1]
                cur = p and (not taken) and eval_cond(rest)
                stack[-1] = [p, taken or cur, cur]
            elif kw == "else" and stack:
                p, taken, _ = stack[-1]
                cur = p and (not taken)
                stack[-1] = [p, True, cur]
            elif kw == "endif" and stack:
                stack.pop()
            continue
        if not stack or stack[-1][2]:
            out.append(line)
    return "".join(out)

# Collect every mb_* symbol required by packages/host/src/*.pion and pion_mb_compat.c
required = set()
for p in glob.glob("packages/host/src/*.pion"):
    s = open(p, encoding="utf-8").read()
    required.update(re.findall(r'extern "C"[^\n]*=\s*"(mb_[^"]+)"', s))
compat = read_android_compat()
required.update(re.findall(r"extern\s+[^;]*\b(mb_[a-zA-Z0-9_]+)\s*\(", compat))

# Collect all defined mb_* symbols in android_host.c + included headers + pion_mb_compat.c
sources = [
    "packages/host/native/android_host.c",
    "packages/host/native/android_device.h",
    "packages/host/native/gles_render.h",
    "packages/host/native/groups.h",
    "packages/host/native/post.h",
    "packages/host/native/term.h",
    "packages/host/native/app_calls.h",
    "packages/host/native/avc.h",
    "packages/host/compat/pion_mb_compat.c",
]
defined = set()
fn_re = re.compile(r"^(?!\s*(?:extern\b|//|\*))[A-Za-z_][A-Za-z0-9_\s\*]*?\b(mb_[a-zA-Z0-9_]+)\s*\((?:[^()]|\([^)]*\))*\)\s*\{", re.M | re.S)
for p in sources:
    s = open(p, encoding="utf-8").read()
    for m in fn_re.finditer(s):
        defined.add(m.group(1))

missing_syms = sorted(required - defined)
if missing_syms:
    print(f"ERROR: Missing required mb_* symbols in Android host: {missing_syms}", file=sys.stderr)
    sys.exit(1)
print(f"  OK   All {len(required)} required mb_* host symbols covered")

# Verify packages/film/pion.toml [link.android] & film_none.c coverage even when NDK is absent.
def read_toml_section(path, header):
    lines = []
    in_sec = False
    for raw in open(path, encoding="utf-8"):
        s = raw.split("#", 1)[0].strip()
        if s.startswith("[") and s.endswith("]"):
            in_sec = (s == f"[{header}]")
            continue
        if in_sec and s:
            lines.append(s)
    return "\n".join(lines)

def toml_array_strings(section_text, key):
    m = re.search(rf'\b{re.escape(key)}\s*=\s*\[(.*?)\]', section_text, re.S)
    return re.findall(r'"([^"]+)"', m.group(1)) if m else []

host_link = toml_array_strings(read_toml_section("packages/host/pion.toml", "link.android"), "flags")
if "-Wl,-z,max-page-size=16384" not in host_link:
    print("ERROR: packages/host/pion.toml [link.android] flags must include -Wl,-z,max-page-size=16384 (devices with 16 KB pages refuse a library aligned to 4 KB)", file=sys.stderr)
    sys.exit(1)
print("  OK   packages/host/pion.toml [link.android] links for 16 KB pages")

link_android = read_toml_section("packages/film/pion.toml", "link.android")
if "native/film_bridge.c" not in toml_array_strings(link_android, "c_sources"):
    print("ERROR: packages/film/pion.toml [link.android] must list native/film_bridge.c", file=sys.stderr)
    sys.exit(1)
if "-fPIC" not in toml_array_strings(link_android, "cc_flags"):
    print("ERROR: packages/film/pion.toml [link.android] cc_flags must include -fPIC", file=sys.stderr)
    sys.exit(1)
bridge_src = open("packages/film/native/film_bridge.c", encoding="utf-8").read()
film_none_src = open("packages/host/native/film_none.c", encoding="utf-8").read()
want_mbf = sorted(set(re.findall(r"extern\s+[^;]*\b(mbf_[a-zA-Z0-9_]+)\s*\(", bridge_src)))
have_mbf = set(m.group(1) for m in re.finditer(r"^(?!\s*(?:extern\b|//|\*))[A-Za-z_][A-Za-z0-9_\s\*]*?\b(mbf_[a-zA-Z0-9_]+)\s*\([^)]*\)\s*\{", film_none_src, re.M))
missing_mbf = [s for s in want_mbf if s not in have_mbf]
if missing_mbf:
    print(f"ERROR: film_none.c missing mbf_* symbols required by film_bridge.c: {missing_mbf}", file=sys.stderr)
    sys.exit(1)
print(f"  OK   packages/film/pion.toml [link.android] + all {len(want_mbf)} mbf_* symbols covered by film_none.c")
PY

if [ "$STATIC_ONLY" -eq 0 ]; then
HOST_CC="$(command -v cc || command -v clang || true)"
if [ -n "$HOST_CC" ]; then
  EGL_AGE_TMP="$(mktemp -d /tmp/invar-egl-age-test.XXXXXX)"
  TMP_DIRS+=("$EGL_AGE_TMP")
  "$HOST_CC" -std=c99 -Wall -Wextra -Werror -O2 -Ipackages/host/native \
    packages/host/tests/egl_age_test.c -o "$EGL_AGE_TMP/egl_age_test"
  "$EGL_AGE_TMP/egl_age_test"
  "$HOST_CC" -std=c99 -Wall -Wextra -Werror -O2 -Ipackages/host/native \
    packages/host/tests/android_corners_test.c -o "$EGL_AGE_TMP/android_corners_test" -lm
  "$EGL_AGE_TMP/android_corners_test"
  "$HOST_CC" -std=c99 -Wall -Wextra -Werror -O2 -Ipackages/host/native \
    packages/host/tests/android_sp_present_test.c -o "$EGL_AGE_TMP/android_sp_present_test"
  "$EGL_AGE_TMP/android_sp_present_test"
  "$HOST_CC" -std=c11 -Wall -Wextra -Werror -O1 -g -Ipackages/host/native \
    packages/host/tests/android_glsync_job_test.c -o "$EGL_AGE_TMP/android_glsync_job_test" -lpthread
  "$EGL_AGE_TMP/android_glsync_job_test"
  "$HOST_CC" -std=c11 -Wall -Wextra -Werror -O1 -g -Ipackages/host/native \
    packages/host/tests/android_frame_times_test.c -o "$EGL_AGE_TMP/android_frame_times_test"
  "$EGL_AGE_TMP/android_frame_times_test"

  # android_host.c's image loads, 3D pipeline statuses, waits, and 2D shader and mesh writes with Java's side faked:
  # needs JNI's headers (the JDK's) and EGL's and GLES' (the NDK's, else the system's), calls neither.
  JNI_INC=""
  if [ -n "$JAVAC_BIN" ]; then
    JNI_HOME="$("$JAVA_BIN" -XshowSettings:properties -version 2>&1 | sed -n 's/^ *java\.home = //p')"
    [ -f "$JNI_HOME/include/jni.h" ] && JNI_INC="$JNI_HOME/include"
  fi
  GL_INC=/usr/include
  [ -n "$NDK_CC" ] && GL_INC="$PREBUILT/sysroot/usr/include"
  if [ -n "$JNI_INC" ] && [ -f "$GL_INC/GLES3/gl3.h" ] && [ -f "$GL_INC/EGL/egl.h" ]; then
    mkdir -p "$EGL_AGE_TMP/gl"
    for d in EGL GLES2 GLES3 KHR; do
      if [ -d "$GL_INC/$d" ]; then ln -s "$GL_INC/$d" "$EGL_AGE_TMP/gl/$d"; fi
    done
    case "$(uname -s)" in
      Darwin) JNI_OS=darwin; UNRESOLVED=-Wl,-undefined,dynamic_lookup ;;
      *) JNI_OS=linux; UNRESOLVED=-Wl,--unresolved-symbols=ignore-all ;;
    esac
    # (each compiles all of android_host.c, so unoptimised: a sixth of the time; built side by side, run one by one)
    HOST_TESTS=(android_image_test android_gpu3d_status_test android_gpu3d_batch_test android_glsync_wait_test
                android_layer_writes_test android_shape_test android_stylus_test)
    HOST_PIDS=()
    for t in "${HOST_TESTS[@]}"; do
      "$HOST_CC" -O0 -w -Wno-incompatible-pointer-types -D_GNU_SOURCE -DANDROID -D__ANDROID__ -Ipackages/host/tests/android_stubs -I"$EGL_AGE_TMP/gl" \
        -I"$JNI_INC" -I"$JNI_INC/$JNI_OS" -Ipackages/host/compat -Ipackages/host/native \
        packages/host/tests/$t.c "$UNRESOLVED" -lm -lpthread -o "$EGL_AGE_TMP/$t" &
      HOST_PIDS+=($!)
    done
    for p in "${HOST_PIDS[@]}"; do wait "$p"; done
    for t in "${HOST_TESTS[@]}"; do "$EGL_AGE_TMP/$t"; done
  elif [ "$CI_FAST" -eq 1 ] && [ "$REQUIRE_AARS" -eq 1 ]; then
    echo "ERROR: android_image_test and android_gpu3d_status_test need jni.h (JDK: ${JNI_INC:-none}) and EGL/GLES3 headers ($GL_INC)" >&2
    exit 1
  else
    echo "  SKIP: android_image_test and the other tests of android_host.c (no jni.h, or no EGL/GLES3 headers)"
  fi
fi
echo "==> [4/5] Verifying full dev/invar/*.java compilation against Android SDK android.jar"
ANDROID_JAR=""
for cand in \
  "${ANDROID_HOME:-/nonexistent}/platforms"/android-*/android.jar \
  "${ANDROID_SDK_ROOT:-/nonexistent}/platforms"/android-*/android.jar \
  "$HOME/Library/Android/sdk/platforms"/android-*/android.jar \
  "$HOME/Android/Sdk/platforms"/android-*/android.jar \
  /opt/android-sdk/platforms/android-*/android.jar; do
  if [ -f "$cand" ]; then
    ANDROID_JAR="$cand"
  fi
done

if [ -n "$JAVAC_BIN" ] && [ -n "$ANDROID_JAR" ]; then
  JAVAC_TMP="$(mktemp -d /tmp/invar-android-javac.XXXXXX)"
  TMP_DIRS+=("$JAVAC_TMP")
  mkdir -p "$JAVAC_TMP/gen/dev/invar" "$JAVAC_TMP/classes"
  cat > "$JAVAC_TMP/gen/dev/invar/R.java" <<'EOF'
package dev.invar;
public final class R {
    public static final class drawable { public static final int ic_notification = 0x7f010001; }
    public static final class color { public static final int invar_notice = 0x7f020001; }
}
EOF
  CP="$ANDROID_JAR"
  EXTRA_COUNT=0
  if [ -n "${INVAR_ANDROID_JARS_DIR:-}" ]; then
    while IFS= read -r jar; do
      if [ -f "$jar" ]; then
        CP="$CP:$jar"
        EXTRA_COUNT=$((EXTRA_COUNT + 1))
      fi
    done < <(python3 scripts/fetch-android-compile-jars.py --print-jars --out "$INVAR_ANDROID_JARS_DIR")
  else
    while IFS= read -r jar; do
      if [ -f "$jar" ]; then
        CP="$CP:$jar"
        EXTRA_COUNT=$((EXTRA_COUNT + 1))
      fi
    done < <(python3 scripts/fetch-android-compile-jars.py --print-jars --out "$HOME/.cache/invar/android-compile-jars")
    if [ "$EXTRA_COUNT" -eq 0 ]; then
      for jar in \
        "$HOME/.cache/invar-apk/aar"/*/classes.jar \
        "$HOME/.gradle/caches/modules-2/files-2.1/androidx.annotation/annotation-jvm"/*/*/*.jar; do
        if [ -f "$jar" ]; then
          CP="$CP:$jar"
          EXTRA_COUNT=$((EXTRA_COUNT + 1))
        fi
      done
    fi
  fi

  JAVA_FILES=()
  for f in android/app/src/main/java/dev/invar/*.java android/jzlib/src/com/jcraft/jzlib/*.java; do
    [ -f "$f" ] && JAVA_FILES+=("$f")
  done
  JAVA_FILES+=("$JAVAC_TMP/gen/dev/invar/R.java")

  JAVAP_BIN="$(dirname "$JAVAC_BIN")/javap"
  HAS_AARS=0
  if [ "$EXTRA_COUNT" -gt 0 ] && [ -x "$JAVAP_BIN" ] \
    && "$JAVAP_BIN" -J-XX:TieredStopAtLevel=1 -cp "$CP" androidx.media3.exoplayer.ExoPlayer \
      androidx.window.layout.WindowInfoTracker androidx.webkit.WebViewCompat >/dev/null 2>&1; then
    HAS_AARS=1
  fi

  if [ "$REQUIRE_AARS" -eq 1 ] && [ "$HAS_AARS" -ne 1 ]; then
    echo "ERROR: --require-aars specified, but required AndroidX Window / Media3 / WebKit jars or javap are missing (run: python3 scripts/fetch-android-compile-jars.py)" >&2
    exit 1
  fi

  compile_pure_sdk_subset() {
    local sdk_cp="$1"
    local sdk_gen="$2"
    local sdk_classes="$3"
    local sdk_ext_classes="$4"
    mkdir -p "$sdk_gen/dev/invar" "$sdk_classes" "$sdk_ext_classes"
    # Pure-SDK subset. Stub Folds and NativeViews because they require AndroidX/Media3 AARs.
    # CameraView extends the real NativeViews.NView and is compiled in the full Android host above.
    local sdk_files=()
    local f
    for f in "${JAVA_FILES[@]}"; do
      case "$f" in
        */Folds.java|*/NativeViews.java|*/CameraView.java) continue ;;
        *) sdk_files+=("$f") ;;
      esac
    done
    cat > "$sdk_gen/dev/invar/Folds.java" <<'EOF'
package dev.invar;
final class Folds {
    Folds(MainActivity a, MBView v) {}
    void start() {}
    void stop() {}
    void laidOut() {}
}
EOF
    cat > "$sdk_gen/dev/invar/NativeViews.java" <<'EOF'
package dev.invar;
import android.widget.FrameLayout;
final class NativeViews {
    static FrameLayout layer;
    static int textureMost;
    static void textureMostReset() {}
    static void textureMostRead() {}
    static void framed(boolean more) {}
    static void rescale(float density) {}
    static boolean latch() { return false; }
    static void clearCookies() {}
    static void behind() {}
    static void moveTo(FrameLayout l) {}
    static void focused() {}
    static void cameraActivityDestroyed(MainActivity owner) {}
    static boolean cameraPermissionAnswered(MainActivity owner, int request, int[] results) { return false; }
    static void pauseCameras() {}
    static void resumeCameras() {}
    static boolean fileChooserAnswered(int request, int result, android.content.Intent data) { return false; }
}
EOF
    sdk_files+=("$sdk_gen/dev/invar/Folds.java" "$sdk_gen/dev/invar/NativeViews.java")
    "${JAVAC[@]}" -proc:none -XDshould-stop.ifError=FLOW -Xlint:none \
      -cp "$sdk_cp" -d "$sdk_classes" "${sdk_files[@]}"
    echo "  OK   javac compiled ${#sdk_files[@]} pure-SDK + jzlib Java files (Folds/NativeViews stubbed: no Media3/Window AARs)"
    "${JAVAC[@]}" -proc:none -XDshould-stop.ifError=FLOW -Xlint:none \
      -cp "$sdk_cp:$sdk_classes" -d "$sdk_ext_classes" \
      android/api/ExternalHostApiCompileTest.java
    echo "  OK   external-package (com.example.app) compiled against 8 pure-SDK dev.invar.* extension APIs"
  }

  mkdir -p "$JAVAC_TMP/ext-classes"
  if [ "$HAS_AARS" -eq 1 ]; then
    "${JAVAC[@]}" -proc:none -XDshould-stop.ifError=FLOW -Xlint:none \
      -cp "$CP" -d "$JAVAC_TMP/classes" "${JAVA_FILES[@]}"
    echo "  OK   javac compiled all ${#JAVA_FILES[@]} Java files (android.jar + $EXTRA_COUNT cached jars)"
    "${JAVAC[@]}" -proc:none -XDshould-stop.ifError=FLOW -Xlint:none \
      -cp "$CP:$JAVAC_TMP/classes" -d "$JAVAC_TMP/ext-classes" \
      android/api/ExternalHostApiCompileTest.java \
      android/api/ExternalNativeViewsApiCompileTest.java
    echo "  OK   external-package (com.example.app) compiled against all 9 dev.invar.* extension APIs"
    mkdir -p "$JAVAC_TMP/views-test"
    "${JAVAC[@]}" -proc:none -Xlint:none -cp "$CP:$JAVAC_TMP/classes" -d "$JAVAC_TMP/views-test" \
      android/views/NativeViewsPictureTest.java
    "${JAVA_BIN:-$(dirname "$JAVAC_BIN")/java}" -cp "$JAVAC_TMP/views-test:$JAVAC_TMP/classes:$CP" \
      dev.invar.NativeViewsPictureTest
    if [ -n "${HOST_CC:-}" ] && [ -n "${JNI_INC:-}" ]; then
      mkdir -p "$JAVAC_TMP/views-state-stubs" "$JAVAC_TMP/views-state-test" "$JAVAC_TMP/views-state-lib"
      case "$(uname -s)" in
        Darwin) VIEWS_SO_FLAG=-dynamiclib; VIEWS_SO_EXT=dylib ;;
        *) VIEWS_SO_FLAG=-shared; VIEWS_SO_EXT=so ;;
      esac
      VIEWS_TEST_LIB="$JAVAC_TMP/views-state-lib/libinvar_views_test.$VIEWS_SO_EXT"
      "$HOST_CC" -std=c99 -O1 -fPIC "$VIEWS_SO_FLAG" -Wall -Wextra -Werror \
        -I"$JNI_INC" -I"$JNI_INC/$JNI_OS" \
        android/views/stubs/native_views_stubs.c -o "$VIEWS_TEST_LIB"
      VIEWS_STUB_SRCS=()
      while IFS= read -r f; do
        VIEWS_STUB_SRCS+=("$f")
      done < <(find android/views/stubs -name '*.java' | sort)
      "${JAVAC[@]}" -proc:none -Xlint:none -cp "$ANDROID_JAR" -d "$JAVAC_TMP/views-state-stubs" \
        "${VIEWS_STUB_SRCS[@]}"
      "${JAVAC[@]}" -proc:none -Xlint:none -cp "$JAVAC_TMP/views-state-stubs:$JAVAC_TMP/classes:$CP" \
        -d "$JAVAC_TMP/views-state-test" android/views/NativeViewsStateTest.java
      "${JAVA_BIN:-$(dirname "$JAVAC_BIN")/java}" \
        -Dinvar.views.test.lib="$VIEWS_TEST_LIB" \
        -cp "$JAVAC_TMP/views-state-test:$JAVAC_TMP/views-state-stubs:$JAVAC_TMP/classes:$CP" \
        dev.invar.NativeViewsStateTest
    elif [ "$CI_FAST" -eq 1 ] && [ "$REQUIRE_AARS" -eq 1 ]; then
      echo "ERROR: NativeViewsStateTest needs a host C compiler (${HOST_CC:-none}) and jni.h (${JNI_INC:-none})" >&2
      exit 1
    else
      echo "  SKIP: NativeViewsStateTest (no host C compiler or jni.h)"
    fi
    # Also verify the pure-SDK (no-AAR) classpath & stub path so it never bitrots when CI always fetches AARs.
    compile_pure_sdk_subset "$ANDROID_JAR" "$JAVAC_TMP/sdk-gen" "$JAVAC_TMP/sdk-classes" "$JAVAC_TMP/sdk-ext-classes"
  else
    compile_pure_sdk_subset "$CP" "$JAVAC_TMP/gen" "$JAVAC_TMP/classes" "$JAVAC_TMP/ext-classes"
  fi

  # The keyboard asked for each hostapi ime_action (ImeKinds), against android.jar's own constants: compiled with them,
  # run on this JVM (constants alone, no Android class loaded).
  mkdir -p "$JAVAC_TMP/ime-kinds"
  "${JAVAC[@]}" -proc:none -Xlint:none -cp "$ANDROID_JAR" -d "$JAVAC_TMP/ime-kinds" \
    android/app/src/main/java/dev/invar/ImeKinds.java android/ime/ImeKindsTest.java
  JAVA_RUN="${JAVA_BIN:-$(dirname "$JAVAC_BIN")/java}"
  "$JAVA_RUN" -cp "$JAVAC_TMP/ime-kinds" dev.invar.ImeKindsTest
  echo "  OK   ImeKinds: every ime_action's EditorInfo input type and action"

  # A page's icons all in the first frame that asks for them (Images.loadNow): Images over the real FrameMail and
  # ImageUploadQueue, GLES30 and the rest of the host stubs ahead of android.jar.
  mkdir -p "$JAVAC_TMP/images-now"
  "${JAVAC[@]}" -proc:none -Xlint:none -cp "$ANDROID_JAR" -d "$JAVAC_TMP/images-now" \
    android/images/stubs/android/opengl/GLES30.java android/images/stubs/dev/invar/*.java \
    android/app/src/main/java/dev/invar/{Images,ImageMips,ImageUploadQueue,FrameMail,RawPremul}.java \
    android/images/ImagesNowTest.java
  "$JAVA_RUN" -cp "$JAVAC_TMP/images-now:$ANDROID_JAR" dev.invar.ImagesNowTest

  # A11y event dispatch guard: never allocate or requestSendAccessibilityEvent when AccessibilityManager is absent or
  # disabled (including INVAR_A11Y=1), while still delivering events when enabled.
  mkdir -p "$JAVAC_TMP/a11y-dispatch"
  "${JAVAC[@]}" -proc:none -Xlint:none -cp "$ANDROID_JAR" -d "$JAVAC_TMP/a11y-dispatch" \
    android/a11y/stubs/android/content/*.java \
    android/a11y/stubs/android/os/*.java \
    android/a11y/stubs/android/view/*.java \
    android/a11y/stubs/android/view/accessibility/*.java \
    android/a11y/stubs/dev/invar/*.java \
    android/app/src/main/java/dev/invar/A11y.java \
    android/a11y/A11yDispatchTest.java
  "$JAVA_RUN" -cp "$JAVAC_TMP/a11y-dispatch:$ANDROID_JAR" dev.invar.A11yDispatchTest

  if [ -x "$JAVAP_BIN" ]; then
    # C -> Java: all method and field lookups on dev/invar classes must resolve by name, descriptor and staticness.
    JAVAP_BIN="$JAVAP_BIN" CLASSES_DIR="$JAVAC_TMP/classes" HAS_AARS="$HAS_AARS" python3 - <<'PY'
import collections, os, re, subprocess, sys

javap, classes = os.environ["JAVAP_BIN"], os.environ["CLASSES_DIR"]
stubbed = set() if os.environ.get("HAS_AARS") == "1" else {"dev/invar/Folds", "dev/invar/NativeViews"}
src = open("packages/host/native/android_host.c").read()
cls = {}
for m in re.finditer(r'(\w+)\s*=\s*(?:\(\w+\))?\(\*env\)->NewGlobalRef\(env,\s*\(\*env\)->FindClass\(env,\s*"([\w/$]+)"\)\)', src):
    cls[m.group(1)] = m.group(2)
for m in re.finditer(r'jclass\s+(\w+)\s*=\s*\(\*env\)->FindClass\(env,\s*"([\w/$]+)"\)', src):
    cls[m.group(1)] = m.group(2)
# (a class kept from a local looked up before: `views = FindClass(...)` then `mbview_cls = NewGlobalRef(env, v)`)
for m in re.finditer(r'jclass\s+(\w+)\s*=\s*\(\*env\)->FindClass\(env,\s*"([\w/$]+)"\);\s*(?:[^;]*;\s*){0,3}?(\w+)\s*=\s*\(\*env\)->NewGlobalRef\(env,\s*\1\)', src):
    cls[m.group(3)] = m.group(2)
need = collections.defaultdict(set)
for st, kind, cv, name, sig in re.findall(r'Get(Static)?(Method|Field)ID\(env,\s*(\w+),\s*"(\w+|<init>)",\s*"([^"]+)"\)', src):
    c = cls.get(cv)
    if c and c.startswith("dev/invar/") and c not in stubbed:
        need[c].add((bool(st), kind, name, sig))
missing = []
# (one javap for all of them; what it says of each starts with that class's own line)
said, of = collections.defaultdict(list), None
for line in subprocess.run([javap, "-J-XX:TieredStopAtLevel=1", "-s", "-p", "-cp", classes, *(c.replace("/", ".") for c in sorted(need))], capture_output=True, text=True).stdout.split("\n"):
    head = re.match(r"\S.*?\b(?:class|interface) ([\w.$]+).*\{$", line)
    if head:
        of = head.group(1).replace(".", "/")
    elif of:
        said[of].append(line)
for c, items in sorted(need.items()):
    have, cur = set(), None
    for line in said[c]:
        l = line.strip()
        if l.startswith("descriptor:") and cur:
            have.add((*cur, l.split(":", 1)[1].strip()))
            cur = None
        elif l.endswith(";") and not l.startswith("static {}"):
            static = " static " in " " + l
            if "(" in l:
                name = l.split("(", 1)[0].split()[-1].split(".")[-1]
                cur = (static, "Method", "<init>" if name == c.split("/")[-1] else name)
            else:
                cur = (static, "Field", l[:-1].split()[-1])
    missing += [(c, it) for it in sorted(items) if it not in have]
for c, (st, kind, name, sig) in missing:
    print(f"ERROR: android_host.c looks up {'static ' if st else ''}{kind.lower()} {c}.{name} {sig}, which the Java side does not have", file=sys.stderr)
if missing:
    sys.exit(1)
print(f"  OK   all {sum(len(v) for v in need.values())} C->Java method/field lookups resolve across {len(need)} dev.invar.* classes")
PY
  fi

  if [ -x "$JAVAP_BIN" ]; then
    JAVAP_BIN="$JAVAP_BIN" CLASSES_DIR="$JAVAC_TMP/classes" HAS_AARS="$HAS_AARS" python3 - <<'PY'
import os, re, subprocess, sys

javap = os.environ["JAVAP_BIN"]
cls_dir = os.environ["CLASSES_DIR"]
has_aars = int(os.environ["HAS_AARS"]) == 1

# Exact public API allowlist for every exposed dev.invar.* extension class (rejects accidental leaks
# of internal constructors, mutable static fields, or package-private JNI/host plumbing).
allowlist = {
    "Host": {
        "public static dev.invar.MainActivity activity();",
        "public static boolean isResumed();",
        "public static android.os.Handler mainHandler();",
        "public static java.lang.String cachedThemePref(android.content.Context);",
        "public static boolean initialDark(android.content.Context, boolean);",
        "public static void saveThemePref(android.content.Context, java.lang.String);",
        "public static void log(java.lang.String);",
    },
    "Keeps": {
        "public static byte[] read(java.lang.String, long, long);",
    },
    "Loopback": {
        "public static int open(java.lang.String, int, dev.invar.Loopback$Taker) throws java.io.IOException;",
        "public static int port(int);",
        "public static void respond(int, long, int, java.util.List<java.lang.String[]>, byte[]);",
        "public static void close(int);",
    },
    "Loopback$Asked": {
        "public final long request;",
        "public final java.lang.String method;",
        "public final java.lang.String path;",
        "public final java.util.List<java.lang.String[]> headers;",
        "public final byte[] body;",
        "public java.lang.String header(java.lang.String);",
        "public java.lang.String json();",
    },
    "MainActivity": {
        "public static final java.lang.String META_ENV;",
        "public static final java.lang.String META_EDGE;",
        "public static final java.lang.String META_GROUND;",
        "public dev.invar.MainActivity();",
        "public static long hiddenAt();",
        "public void onWindowFocusChanged(boolean);",
        "public void onConfigurationChanged(android.content.res.Configuration);",
        "public void onRequestPermissionsResult(int, java.lang.String[], int[]);",
        "public void onBackPressed();",
        "public void onTrimMemory(int);",
    },
    "Native": {
        "public static native void postBytes(java.lang.String, byte[]);",
        "public static void post(java.lang.String, java.lang.String);",
        "public static void runOnLogic(java.lang.Runnable);",
    },
    "Natives": {
        "public static void put(java.lang.String, dev.invar.Natives$Handler);",
        "public static void remove(java.lang.String);",
    },
    "Notices": {
        "public static final java.lang.String OPENS;",
        "public static void show(android.content.Context, java.lang.String, java.lang.String, java.lang.String, java.lang.String, java.lang.String);",
        "public static void cancel(java.lang.String);",
        "public static void token(java.lang.String);",
    },
    "Picks": {
        "public static byte[] read(int, long, long) throws java.io.IOException;",
        "public static java.lang.String hash(int) throws java.lang.Exception;",
        "public static void release(int);",
    },
}
if has_aars:
    allowlist["NativeViews"] = {
        "public static void setDirect(dev.invar.NativeViews$Direct);",
        "public static dev.invar.NativeViews$Direct direct();",
    }

# (one javap for all of them, failing where a class is not there; what it says of each starts with that class's own line)
said, of = {}, None
for line in subprocess.check_output([javap, "-J-XX:TieredStopAtLevel=1", "-public", "-cp", cls_dir, *(f"dev.invar.{c}" for c in sorted(allowlist))], text=True).splitlines():
    head = re.match(r"\S.*?\b(?:class|interface) dev\.invar\.([\w$]+).*\{$", line)
    if head:
        of = head.group(1)
        said[of] = []
    elif of:
        said[of].append(line)
for cls, expected in sorted(allowlist.items()):
    actual = set()
    for line in said[cls]:
        s = line.strip()
        if not s or s.startswith("Compiled from ") or s.startswith("public ") and (s.endswith("{") or " class " in s or " interface " in s) or s == "}":
            continue
        if s.startswith("public "):
            actual.add(s)
    extra = sorted(actual - expected)
    missing = sorted(expected - actual)
    if extra or missing:
        print(f"ERROR: public API drift in dev.invar.{cls}!\n  unexpected public: {extra}\n  missing public:    {missing}", file=sys.stderr)
        sys.exit(1)
print(f"  OK   javap exact public API allowlist verified across {len(allowlist)} dev.invar.* classes")
PY
  fi
else
  if [ "$REQUIRE_AARS" -eq 1 ]; then
    echo "ERROR: --require-aars specified, but javac or Android SDK android.jar was not found" >&2
    exit 1
  fi
  echo "  SKIP: javac or Android SDK android.jar not found on this machine"
fi
fi

echo "==> [5/5] Brand hygiene gate"
BAD_PATTERN='still\.fail|stillfail|ui\.monoid|\bmonoid\b|youdid\.wtf|\.agents/skills/'
if grep -rnEi "$BAD_PATTERN" \
  android/ \
  packages/host/native/android_host.c \
  packages/host/native/android_device.h \
  packages/host/native/egl_age.h \
  packages/host/tests/egl_age_test.c \
  packages/host/native/android_corners.h \
  packages/host/tests/android_corners_test.c \
  packages/host/native/android_sp_present.h \
  packages/host/tests/android_sp_present_test.c \
  packages/host/native/android_glsync_job.h \
  packages/host/tests/android_glsync_job_test.c \
  packages/host_web/ \
  web/pion_host_bridge.mjs; then
  echo "ERROR: Found forbidden brand/internal identifiers!" >&2
  exit 1
fi
echo "  OK   Zero forbidden brand identifiers found"
if [ "$STATIC_ONLY" -eq 1 ]; then
  echo "==> Android host check PASSED (static-only)"
else
  echo "==> Android host check PASSED"
fi
