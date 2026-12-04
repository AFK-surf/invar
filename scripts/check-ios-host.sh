#!/usr/bin/env bash
# Compile all 12 iOS Metal native host sources against the iOS Simulator SDK (arm64),
# archive them into libinvar_host_ios.a, and verify core exported symbols.
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT"

REUSE_ARCHIVE=0
WITH_NATIVE_TESTS=0
for arg in "$@"; do
  case "$arg" in
    --reuse-archive) REUSE_ARCHIVE=1 ;;
    --with-native-tests) WITH_NATIVE_TESTS=1 ;;
    *)
      echo "Unknown argument: $arg" >&2
      exit 2
      ;;
  esac
done

SDK="${INVAR_IOS_SDK:-iphonesimulator}"
ARCH="${INVAR_IOS_ARCH:-arm64}"
MIN_VER="${INVAR_IOS_MIN:-16.0}"
OUT_DIR="${INVAR_IOS_OUT:-$ROOT/target/ios-host}"
OBJ_DIR="$OUT_DIR/obj"
LIB="$OUT_DIR/libinvar_host_ios.a"

mkdir -p "$OBJ_DIR"

if [ "$REUSE_ARCHIVE" = "1" ] && [ -s "$LIB" ]; then
  echo "==> Reusing cached iOS host archive $LIB (skipping C/ObjC compile)"
  OBJS_LABEL="cached archive"
else
  rm -f "$OBJ_DIR"/*.o "$LIB"

  if [ "$SDK" = "iphoneos" ]; then
    MIN_FLAG="-miphoneos-version-min=$MIN_VER"
  else
    MIN_FLAG="-mios-simulator-version-min=$MIN_VER"
  fi

  IOS_SDK_PATH="$(xcrun --sdk "$SDK" --show-sdk-path)"
  IOS_SDK_VER="$(xcrun --sdk "$SDK" --show-sdk-version)"
  IOS_CLANG="$(xcrun --sdk "$SDK" -f clang)"
  IOS_AR="$(xcrun --sdk "$SDK" -f ar)"
  IOS_RANLIB="$(xcrun --sdk "$SDK" -f ranlib)"

  COMMON_FLAGS=(
    -isysroot "$IOS_SDK_PATH"
    -arch "$ARCH"
    "$MIN_FLAG"
    -O2
    -Ipackages/host/compat
    -Ipackages/host/native
  )

  C_SOURCES=(
    "packages/hostapi/native/wake_bridge.c"
    "packages/host/compat/pion_mb_compat.c"
  )

  OBJC_SOURCES=(
    "packages/host/native/apple_render.m"
    "packages/host/native/apple_text.m"
    "packages/host/native/apple_image.m"
    "packages/host/native/apple_listen.m"
    "packages/host/native/apple_browser_login.m"
    "packages/host/native/apple_passwords.m"
    "packages/host/native/apple_views.m"
    "packages/host/native/apple_stream.m"
    "packages/host/native/apple_film.m"
    "packages/host/native/ios_app.m"
    "packages/host/native/ios_share.m"
  )

  OBJS=()
  CC_PIDS=()
  MAX_JOBS="${INVAR_IOS_CC_JOBS:-$(sysctl -n hw.ncpu 2>/dev/null || echo 3)}"
  if [ "$MAX_JOBS" -lt 1 ]; then MAX_JOBS=1; fi

  wait_ios_slot() {
    while [ "${#CC_PIDS[@]}" -ge "$MAX_JOBS" ]; do
      local first="${CC_PIDS[0]}"
      CC_PIDS=("${CC_PIDS[@]:1}")
      wait "$first" || CC_FAIL=1
    done
  }

  CC_FAIL=0
  echo "==> iOS SDK: $SDK ($IOS_SDK_VER) (parallel -j$MAX_JOBS)"
  for src in "${C_SOURCES[@]}"; do
    base="$(basename "$src" .c)"
    obj="$OBJ_DIR/${base}.o"
    echo "  CC   $src"
    wait_ios_slot
    "$IOS_CLANG" "${COMMON_FLAGS[@]}" -Wall -Wextra -Wno-unused-parameter -c "$src" -o "$obj" &
    CC_PIDS+=($!)
    OBJS+=("$obj")
  done

  for src in "${OBJC_SOURCES[@]}"; do
    base="$(basename "$src" .m)"
    obj="$OBJ_DIR/${base}.o"
    echo "  OBJC $src"
    wait_ios_slot
    "$IOS_CLANG" "${COMMON_FLAGS[@]}" -fobjc-arc -c "$src" -o "$obj" &
    CC_PIDS+=($!)
    OBJS+=("$obj")
  done

  for pid in "${CC_PIDS[@]}"; do
    if ! wait "$pid"; then
      CC_FAIL=1
    fi
  done
  if [ "$CC_FAIL" -ne 0 ]; then
    echo "ERROR: One or more iOS host compilations failed!" >&2
    exit 1
  fi

  echo "==> Archiving ${#OBJS[@]} objects into $LIB"
  "$IOS_AR" rcs "$LIB" "${OBJS[@]}"
  "$IOS_RANLIB" "$LIB"
  OBJS_LABEL="${#OBJS[@]} objects"
fi

echo "==> Verifying exported core symbols in $LIB"
NM_OUT="$(nm -gU "$LIB")"
REQUIRED_SYMS=(
  _mb_host_run
  _mb_host_present
  _mb_host_shape
  _mb_host_glass_light_angle
  _mb_host_layer_supported
  _mb_host_layer_render
  _mb_host_layer_destroy
  _mb_host_wake_now
  _mb_text_flush_ahead
  _mb_host_wake_now_ptr
  _mb_stream_route_acks
  _mb_stream_route_acks_wait
  _mb_render_memory_warning
  _mb_host_picked_read
  _mb_host_picked_hash
  _mb_host_picked_release
  _mb_host_window_set_frame
  _mb_host_window_set_visible
  _mb_core_pushed
  _invar_host_app_calls_utf8
  _invar_host_app_said_utf8
  _invar_host_app_tell_utf8
  _invar_host_post_next_utf8
  _invar_host_post_json_utf8
  _invar_hostapi_set_native_wake
  _invar_hostapi_call_native_wake
  _pion_host_run
  _pion_host_present
  _pion_host_shape
  _pion_host_pump_main_loop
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
  echo "ERROR: Missing required iOS host symbols!" >&2
  exit 1
fi

NM_M_OUT="$(nm -m "$LIB")"
if ! grep -q "weak external _mb_core_pushed$" <<< "$NM_M_OUT"; then
  echo "ERROR: _mb_core_pushed must have weak external linkage in $LIB!" >&2
  exit 1
fi
NM_ALL_OUT="$(nm "$LIB")"
if ! grep -q "MBAppDelegate application:didReceiveRemoteNotification:fetchCompletionHandler:" <<< "$NM_ALL_OUT"; then
  echo "ERROR: MBAppDelegate missing application:didReceiveRemoteNotification:fetchCompletionHandler: in $LIB!" >&2
  exit 1
fi
echo "  OK   weak external _mb_core_pushed + MBAppDelegate didReceiveRemoteNotification"

ls -lh "$LIB"
echo "==> iOS Metal host check PASSED ($OBJS_LABEL)"

if [ "$WITH_NATIVE_TESTS" = "1" ]; then
  TEST_LOG_DIR="$OUT_DIR/test-logs"
  mkdir -p "$TEST_LOG_DIR"
  # Note: --reuse-archive trusts the caller's content-hash invalidation (CI's NATIVE_HASH)
  # for both libinvar_host_ios.a and these native test binaries; omit --reuse-archive locally to rebuild.
  TESTS_REUSE=0
  if [ "$REUSE_ARCHIVE" = "1" ] \
    && [ -x "$OUT_DIR/apple_grab_nav_test" ] \
    && [ -x "$OUT_DIR/apple_text_test" ] \
    && [ -x "$OUT_DIR/raw_premul_test" ] \
    && [ -x "$OUT_DIR/ios_ime_test" ] \
    && [ -x "$OUT_DIR/apple_render_sleep_test" ] \
    && [ -x "$OUT_DIR/apple_render_veil_test" ] \
    && [ -x "$OUT_DIR/apple_views_test" ] \
    && [ -x "$OUT_DIR/apple_stream_ack_test" ] \
    && [ -x "$OUT_DIR/app_calls_post_utf8_test" ] \
    && [ -x "$OUT_DIR/bands_test" ] \
    && [ -x "$OUT_DIR/mac_updater_test" ] \
    && [ -x "$OUT_DIR/mac_tray_panel_test" ]; then
    TESTS_REUSE=1
    echo "==> Running cached Apple native tests in parallel"
  else
    echo "==> Building & running Apple native tests in parallel"
  fi

  (
    set -euo pipefail
    if [ "$TESTS_REUSE" -ne 1 ]; then
      cc -Wall -Werror -fobjc-arc packages/host/tests/apple_grab_nav_test.m \
        -framework Foundation -framework CoreGraphics -framework CoreVideo -framework ImageIO \
        -o "$OUT_DIR/apple_grab_nav_test"
    fi
    "$OUT_DIR/apple_grab_nav_test"
  ) > "$TEST_LOG_DIR/grab-nav.log" 2>&1 &
  PID_GRAB=$!

  (
    set -euo pipefail
    if [ "$TESTS_REUSE" -ne 1 ]; then
      cc -Wall -Werror -fobjc-arc -Ipackages/host/compat -Ipackages/host/native packages/host/tests/apple_text_test.m \
        -framework Foundation -framework AppKit -framework CoreText -framework CoreGraphics -framework ImageIO \
        -o "$OUT_DIR/apple_text_test"
    fi
    "$OUT_DIR/apple_text_test"
  ) > "$TEST_LOG_DIR/text.log" 2>&1 &
  PID_TEXT=$!

  (
    set -euo pipefail
    if [ "$TESTS_REUSE" -ne 1 ]; then
      cc -Wall -Wextra -Werror -O2 -Ipackages/host/native packages/host/tests/raw_premul_test.c \
        -lm -o "$OUT_DIR/raw_premul_test"
    fi
    "$OUT_DIR/raw_premul_test"
    # (glass_damage.h: a header's worth, built each time, too small to cache)
    cc -Wall -Wextra -Werror -O2 -Ipackages/host/native packages/host/tests/glass_damage_test.c \
      -lm -o "$OUT_DIR/glass_damage_test"
    "$OUT_DIR/glass_damage_test"
  ) > "$TEST_LOG_DIR/raw-premul.log" 2>&1 &
  PID_PREMUL=$!

  (
    set -euo pipefail
    if [ "$TESTS_REUSE" -ne 1 ]; then
      cc -Wall -Werror -fobjc-arc -Ipackages/host/native packages/host/tests/ios_ime_test.m \
        -framework Foundation -framework CoreGraphics -o "$OUT_DIR/ios_ime_test"
    fi
    "$OUT_DIR/ios_ime_test"
  ) > "$TEST_LOG_DIR/ios-ime.log" 2>&1 &
  PID_IME=$!

  (
    set -euo pipefail
    if [ "$TESTS_REUSE" -ne 1 ]; then
      cc -Wall -Werror -O2 -fobjc-arc -Ipackages/host/compat -Ipackages/host/native packages/host/tests/apple_render_sleep_test.m \
        -framework Foundation -framework QuartzCore -framework Metal -framework CoreGraphics -framework ImageIO -lz \
        -o "$OUT_DIR/apple_render_sleep_test"
      cc -Wall -Werror -O2 -fobjc-arc -Ipackages/host/compat -Ipackages/host/native packages/host/tests/apple_render_veil_test.m \
        -framework Foundation -framework QuartzCore -framework Metal -framework CoreGraphics -framework ImageIO -lz \
        -o "$OUT_DIR/apple_render_veil_test"
    fi
    "$OUT_DIR/apple_render_sleep_test"
    "$OUT_DIR/apple_render_veil_test"
  ) > "$TEST_LOG_DIR/apple-render-sleep.log" 2>&1 &
  PID_SLEEP=$!

  (
    set -euo pipefail
    if [ "$TESTS_REUSE" -ne 1 ]; then
      cc -Wall -Werror -fobjc-arc -Ipackages/host/compat -Ipackages/host/native packages/host/tests/apple_views_test.m \
        -framework Cocoa -framework QuartzCore -framework CoreGraphics -framework CoreText -framework ImageIO \
        -framework CoreVideo -framework AVFoundation -framework CoreMedia -framework WebKit -framework VideoToolbox \
        -framework JavaScriptCore -o "$OUT_DIR/apple_views_test"
    fi
    "$OUT_DIR/apple_views_test"
  ) > "$TEST_LOG_DIR/apple-views.log" 2>&1 &
  PID_VIEWS=$!

  (
    set -euo pipefail
    if [ "$TESTS_REUSE" -ne 1 ]; then
      cc -Wall -Werror -Wno-deprecated-declarations -fobjc-arc -Ipackages/host/compat -Ipackages/host/native packages/host/tests/apple_stream_ack_test.m \
        -framework Foundation -framework AppKit -framework QuartzCore -framework Metal -framework CoreGraphics -framework ImageIO \
        -framework CoreVideo -framework AVFoundation -framework CoreMedia -framework AudioToolbox -framework VideoToolbox \
        -o "$OUT_DIR/apple_stream_ack_test"
    fi
    "$OUT_DIR/apple_stream_ack_test"
  ) > "$TEST_LOG_DIR/apple-stream-ack.log" 2>&1 &
  PID_STREAM_ACK=$!

  (
    set -euo pipefail
    # Prove pure-UTF-8 public headers compile in strict C99 with zero moonbit.h on the include path.
    printf '#include "app_calls_api.h"\n#include "post_api.h"\nint invar_hdr_ok(void) { return 0; }\n' \
      | cc -x c -std=c99 -Wall -Wextra -Werror -Ipackages/host/native -fsyntax-only -
    if [ "$TESTS_REUSE" -ne 1 ]; then
      cc -Wall -Wextra -Werror -O2 -Ipackages/host/compat -Ipackages/host/native \
        packages/host/tests/app_calls_post_utf8_test.c -o "$OUT_DIR/app_calls_post_utf8_test"
    fi
    "$OUT_DIR/app_calls_post_utf8_test"
  ) > "$TEST_LOG_DIR/app-calls-post-utf8.log" 2>&1 &
  PID_APP_CALLS=$!

  (
    set -euo pipefail
    if [ "$TESTS_REUSE" -ne 1 ]; then
      cc -Wall -Wextra -Werror -O2 -Ipackages/host/native packages/host/tests/bands_test.c \
        -lm -o "$OUT_DIR/bands_test"
    fi
    "$OUT_DIR/bands_test"
  ) > "$TEST_LOG_DIR/bands.log" 2>&1 &
  PID_BANDS=$!

  (
    set -euo pipefail
    if [ "$TESTS_REUSE" -ne 1 ]; then
      cc -Wall -Werror -Wno-deprecated-declarations -fobjc-arc -Ipackages/host/compat -Ipackages/host/native \
        packages/host/tests/mac_updater_test.m \
        -framework Cocoa -framework QuartzCore -framework Metal -framework UserNotifications -framework Security \
        -o "$OUT_DIR/mac_updater_test"
    fi
    "$OUT_DIR/mac_updater_test"
  ) > "$TEST_LOG_DIR/mac-updater.log" 2>&1 &
  PID_MAC_UPDATER=$!

  (
    set -euo pipefail
    if [ "$TESTS_REUSE" -ne 1 ]; then
      cc -Wall -Werror -Wno-deprecated-declarations -fobjc-arc -Ipackages/host/compat -Ipackages/host/native \
        packages/host/tests/mac_tray_panel_test.m \
        -framework Cocoa -framework QuartzCore -framework Metal -framework UserNotifications -framework Security \
        -o "$OUT_DIR/mac_tray_panel_test"
    fi
    "$OUT_DIR/mac_tray_panel_test"
  ) > "$TEST_LOG_DIR/mac-tray-panel.log" 2>&1 &
  PID_MAC_TRAY_PANEL=$!

  AN_FAIL=0
  wait "$PID_GRAB" || AN_FAIL=1
  wait "$PID_TEXT" || AN_FAIL=1
  wait "$PID_PREMUL" || AN_FAIL=1
  wait "$PID_IME" || AN_FAIL=1
  wait "$PID_SLEEP" || AN_FAIL=1
  wait "$PID_VIEWS" || AN_FAIL=1
  wait "$PID_STREAM_ACK" || AN_FAIL=1
  wait "$PID_APP_CALLS" || AN_FAIL=1
  wait "$PID_BANDS" || AN_FAIL=1
  wait "$PID_MAC_UPDATER" || AN_FAIL=1
  wait "$PID_MAC_TRAY_PANEL" || AN_FAIL=1
  cat "$TEST_LOG_DIR/grab-nav.log" "$TEST_LOG_DIR/text.log" "$TEST_LOG_DIR/raw-premul.log" "$TEST_LOG_DIR/ios-ime.log" "$TEST_LOG_DIR/apple-render-sleep.log" "$TEST_LOG_DIR/apple-views.log" "$TEST_LOG_DIR/apple-stream-ack.log" "$TEST_LOG_DIR/app-calls-post-utf8.log" "$TEST_LOG_DIR/bands.log" "$TEST_LOG_DIR/mac-updater.log" "$TEST_LOG_DIR/mac-tray-panel.log"
  if [ "$AN_FAIL" -ne 0 ]; then
    echo "ERROR: One or more Apple native unit tests failed!" >&2
    if [ -d "$HOME/Library/Logs/DiagnosticReports" ]; then
      while IFS= read -r ips; do
        echo "=== macOS crash report: $ips ===" >&2
        head -n 60 "$ips" >&2 || true
      done < <(find "$HOME/Library/Logs/DiagnosticReports" -maxdepth 1 -type f -name '*_test*.ips' -mmin -3 2>/dev/null | head -n 2)
    fi
    exit 1
  fi
fi
