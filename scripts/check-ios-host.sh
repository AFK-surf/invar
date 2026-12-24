#!/usr/bin/env bash
# Compile all 12 iOS Metal native host sources against the iOS Simulator SDK (arm64),
# archive them into libinvar_host_ios.a, and verify core exported symbols.
#
#   --with-native-tests  also build and run the Apple native unit tests (and a macOS 13.0 syntax pass)
#   --build-only         build everything the options above name but run no test (CI builds and saves the
#                        cache before its test step, which then runs them with --reuse-archive)
#   --incremental        rebuild only the objects, tests and syntax checks whose inputs changed: each target
#                        keeps a fingerprint (scripts/native-fingerprint.py: compiler and SDK versions, the
#                        command line, every repository file it reads through quoted #include/#import) in
#                        $OUT_DIR/stamps and is rebuilt when it differs or its output is missing
#   --reuse-archive      trust every output already in $OUT_DIR without looking (the caller's own content hash
#                        covers all native inputs); a missing one is still built
# INVAR_IOS_CC_JOBS bounds the compiles and links this script runs at once (default: the CPU count).
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT"

REUSE_ARCHIVE=0
WITH_NATIVE_TESTS=0
INCREMENTAL=0
BUILD_ONLY=0
for arg in "$@"; do
  case "$arg" in
    --reuse-archive) REUSE_ARCHIVE=1 ;;
    --with-native-tests) WITH_NATIVE_TESTS=1 ;;
    --incremental) INCREMENTAL=1 ;;
    --build-only) BUILD_ONLY=1 ;;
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
STAMP_DIR="$OUT_DIR/stamps"
LIB="$OUT_DIR/libinvar_host_ios.a"

mkdir -p "$OBJ_DIR" "$STAMP_DIR"
# This run's per-target compile logs only (the summary counts REBUILD/FRESH lines in them).
rm -rf "$OUT_DIR/cc-logs"

if [ "$SDK" = "iphoneos" ]; then
  MIN_FLAG="-miphoneos-version-min=$MIN_VER"
else
  MIN_FLAG="-mios-simulator-version-min=$MIN_VER"
fi

SLOT_DIR="$(mktemp -d "${TMPDIR:-/tmp}/ios-host-slots.XXXXXX")"
trap 'rm -rf "$SLOT_DIR" 7<&- 8<&-' EXIT

if [ "$SDK" = "iphonesimulator" ] && [ -n "${INVAR_IOS_SDK_PATH:-}" ] && [ -d "$INVAR_IOS_SDK_PATH" ]; then
  IOS_SDK_PATH="$INVAR_IOS_SDK_PATH"
else
  IOS_SDK_PATH=""
fi
if [ "$SDK" = "iphonesimulator" ] && [ -n "${INVAR_IOS_SDK_VER:-}" ] && [ "$INVAR_IOS_SDK_VER" != "unknown" ]; then
  IOS_SDK_VER="$INVAR_IOS_SDK_VER"
else
  IOS_SDK_VER=""
fi
if [ "$SDK" = "iphonesimulator" ] && [ -n "${INVAR_IOS_CLANG:-}" ] && [ -x "$INVAR_IOS_CLANG" ]; then
  IOS_CLANG="$INVAR_IOS_CLANG"
else
  IOS_CLANG=""
fi
if [ -z "$IOS_SDK_PATH" ] || [ -z "$IOS_SDK_VER" ] || [ -z "$IOS_CLANG" ]; then
  XCRUN_DIR="$SLOT_DIR/xcrun"
  mkdir -p "$XCRUN_DIR"
  XPIDS=()
  if [ -z "$IOS_SDK_PATH" ]; then (xcrun --sdk "$SDK" --show-sdk-path > "$XCRUN_DIR/path") & XPIDS+=("ios_sdk_path:$!"); fi
  if [ -z "$IOS_SDK_VER" ]; then (xcrun --sdk "$SDK" --show-sdk-version > "$XCRUN_DIR/ver") & XPIDS+=("ios_sdk_ver:$!"); fi
  if [ -z "$IOS_CLANG" ]; then (xcrun --sdk "$SDK" -f clang > "$XCRUN_DIR/clang") & XPIDS+=("ios_clang:$!"); fi
  XP_FAIL=0
  for xp_entry in "${XPIDS[@]}"; do
    xp_name="${xp_entry%%:*}"
    xp_pid="${xp_entry#*:}"
    if ! wait "$xp_pid"; then
      echo "ERROR: xcrun probe failed for $xp_name" >&2
      XP_FAIL=1
    fi
  done
  [ -n "$IOS_SDK_PATH" ] || IOS_SDK_PATH="$(cat "$XCRUN_DIR/path" 2>/dev/null || true)"
  [ -n "$IOS_SDK_VER" ] || IOS_SDK_VER="$(cat "$XCRUN_DIR/ver" 2>/dev/null || true)"
  [ -n "$IOS_CLANG" ] || IOS_CLANG="$(cat "$XCRUN_DIR/clang" 2>/dev/null || true)"
  rm -rf "$XCRUN_DIR"
  if [ "$XP_FAIL" -ne 0 ] || [ -z "$IOS_SDK_PATH" ] || [ ! -d "$IOS_SDK_PATH" ] || [ -z "$IOS_SDK_VER" ] || [ -z "$IOS_CLANG" ] || [ ! -x "$IOS_CLANG" ]; then
    echo "ERROR: invalid iOS SDK/clang probe result (path='$IOS_SDK_PATH' ver='$IOS_SDK_VER' clang='$IOS_CLANG')" >&2
    exit 1
  fi
fi
IOS_AR=""
IOS_RANLIB=""

COMMON_FLAGS=(
  -isysroot "$IOS_SDK_PATH"
  -arch "$ARCH"
  "$MIN_FLAG"
  -O2
  -Wunguarded-availability-new
  -Werror=unguarded-availability-new
  -Ipackages/host/compat
  -Ipackages/host/native
)

# One pool of compile/link slots for everything this script builds (iOS objects, test binaries, syntax
# checks): the tests used to compile all at once whatever INVAR_IOS_CC_JOBS said.
CC_JOBS="${INVAR_IOS_CC_JOBS:-$(sysctl -n hw.ncpu 2>/dev/null || echo 3)}"
if [ "$CC_JOBS" -lt 1 ]; then CC_JOBS=1; fi
RUN_JOBS="${INVAR_IOS_RUN_JOBS:-$(sysctl -n hw.ncpu 2>/dev/null || echo 3)}"
if [ "$RUN_JOBS" -lt 2 ]; then RUN_JOBS=2; fi

# What the fingerprints take as the compiler: both clangs and both SDKs (system headers are not hashed).
# Also computed under --reuse-archive because film_bridge.o / film_none.o always verify their incremental stamp.
COMPILER_ID=""
if [ "$INCREMENTAL" = "1" ] || [ "$REUSE_ARCHIVE" = "1" ]; then
  COMPILER_ID="$(printf '%s|%s|%s %s|macosx %s' "${INVAR_IOS_CLANG_VER:-$("$IOS_CLANG" --version | head -n 1)}" "${INVAR_CC_VER:-$(cc --version | head -n 1)}" "$SDK" "$IOS_SDK_VER" "${INVAR_MAC_SDK_VER:-$(xcrun --sdk macosx --show-sdk-version 2>/dev/null || echo unknown)}")"
fi

# build_one: scripts/native-build-one.sh (scripts/test-native-incremental.sh holds it to its rebuild rules).
source scripts/native-build-one.sh
native_slots "$SLOT_DIR" "$CC_JOBS" "$RUN_JOBS"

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

# The iOS Simulator archive: compile, archive, symbol and film bridge checks. Under --with-native-tests it runs
# in the background beside the macOS tests (it writes only $OBJ_DIR, $LIB and $OUT_DIR/cc-logs; no test reads
# them), so the slowest test no longer starts after it. (Body not indented: it holds a column-0 heredoc.)
ios_archive() {
CC_LOG_DIR="$OUT_DIR/cc-logs"
mkdir -p "$CC_LOG_DIR" 7<&- 8<&-
# Clean stale objects before launching film_bridge.o / film_none.o so non-incremental builds never race.
if { [ "$REUSE_ARCHIVE" != "1" ] || [ ! -s "$LIB" ]; } && [ "$INCREMENTAL" != "1" ]; then
  rm -f "${OBJ_DIR:?}"/*.o "$LIB" 7<&- 8<&-
fi
FILM_OBJ="$OBJ_DIR/film_bridge.o"
FILM_NONE_OBJ="$OBJ_DIR/film_none.o"
FILM_PIDS=()
(
  REUSE_ARCHIVE=0
  INCREMENTAL=1
  build_one "ios-film_bridge" "$FILM_OBJ" "$IOS_CLANG" "${COMMON_FLAGS[@]}" -Wall -Wextra -Werror -Ipackages/film/native \
    -c packages/film/native/film_bridge.c -o "$FILM_OBJ"
) > "$CC_LOG_DIR/ios-film_bridge.log" 2>&1 &
FILM_PIDS+=($!)
(
  REUSE_ARCHIVE=0
  INCREMENTAL=1
  build_one "ios-film_none" "$FILM_NONE_OBJ" "$IOS_CLANG" "${COMMON_FLAGS[@]}" -Wall -Wextra -Werror \
    -c packages/host/native/film_none.c -o "$FILM_NONE_OBJ"
) > "$CC_LOG_DIR/ios-film_none.log" 2>&1 &
FILM_PIDS+=($!)

if [ "$REUSE_ARCHIVE" = "1" ] && [ -s "$LIB" ]; then
  echo "==> Reusing cached iOS host archive $LIB (skipping C/ObjC compile)"
  FILM_FAIL=0
  for pid in "${FILM_PIDS[@]}"; do
    wait "$pid" || FILM_FAIL=1
  done
  exec 7<&- 8<&-
  cat "$CC_LOG_DIR"/ios-film_*.log
  if [ "$FILM_FAIL" -ne 0 ]; then
    echo "ERROR: packages/film iOS bridge compilation failed!" >&2
    exit 1
  fi
  OBJS_LABEL="cached archive"
else
  # Resolve ar/ranlib only when rebuilding the archive (skipped on exact --reuse-archive hits).
  AR_TOOL_FAIL=0
  if [ -z "$IOS_AR" ] || [ -z "$IOS_RANLIB" ]; then
    AR_DIR="$SLOT_DIR/ar"
    mkdir -p "$AR_DIR" 7<&- 8<&-
    (xcrun --sdk "$SDK" -f ar > "$AR_DIR/ar") & PID_AR=$!
    (xcrun --sdk "$SDK" -f ranlib > "$AR_DIR/ranlib") & PID_RANLIB=$!
    if ! wait "$PID_AR"; then
      echo "ERROR: xcrun --sdk $SDK -f ar failed" >&2
      AR_TOOL_FAIL=1
    fi
    if ! wait "$PID_RANLIB"; then
      echo "ERROR: xcrun --sdk $SDK -f ranlib failed" >&2
      AR_TOOL_FAIL=1
    fi
    IOS_AR="$(cat "$AR_DIR/ar" 2>/dev/null || true)"
    IOS_RANLIB="$(cat "$AR_DIR/ranlib" 2>/dev/null || true)"
    rm -rf "$AR_DIR" 7<&- 8<&-
    if [ -z "$IOS_AR" ] || [ ! -x "$IOS_AR" ]; then
      echo "ERROR: resolved iOS ar is missing or not executable: '$IOS_AR'" >&2
      AR_TOOL_FAIL=1
    fi
    if [ -z "$IOS_RANLIB" ] || [ ! -x "$IOS_RANLIB" ]; then
      echo "ERROR: resolved iOS ranlib is missing or not executable: '$IOS_RANLIB'" >&2
      AR_TOOL_FAIL=1
    fi
  fi
  if [ "$AR_TOOL_FAIL" -ne 0 ]; then
    for pid in "${FILM_PIDS[@]}"; do
      wait "$pid" || true
    done
    exec 7<&- 8<&-
    cat "$CC_LOG_DIR"/ios-film_*.log
    exit 1
  fi
  OBJS=()
  CC_PIDS=()
  echo "==> iOS SDK: $SDK ($IOS_SDK_VER) (parallel -j$CC_JOBS)"
  for src in "${C_SOURCES[@]}" "${OBJC_SOURCES[@]}"; do
    base="${src##*/}"
    base="${base%.*}"
    case "$src" in
      *.c) lang_flags=(-Wall -Wextra -Wno-unused-parameter) ;;
      *) lang_flags=(-fobjc-arc) ;;
    esac
    obj="$OBJ_DIR/${base}.o"
    build_one "ios-$base" "$obj" "$IOS_CLANG" "${COMMON_FLAGS[@]}" "${lang_flags[@]}" -c "$src" -o "$obj" \
      > "$CC_LOG_DIR/ios-$base.log" 2>&1 &
    CC_PIDS+=($!)
    OBJS+=("$obj")
  done
  CC_FAIL=0
  for pid in "${CC_PIDS[@]}" "${FILM_PIDS[@]}"; do
    if ! wait "$pid"; then
      CC_FAIL=1
    fi
  done
  exec 7<&- 8<&-
  cat "$CC_LOG_DIR"/ios-*.log
  if [ "$CC_FAIL" -ne 0 ]; then
    echo "ERROR: One or more iOS host compilations failed!" >&2
    exit 1
  fi
  # The archive is made again from the objects on every run (well under a second).
  rm -f "$LIB"
  echo "==> Archiving ${#OBJS[@]} objects into $LIB"
  "$IOS_AR" rcs "$LIB" "${OBJS[@]}"
  "$IOS_RANLIB" "$LIB"
  OBJS_LABEL="${#OBJS[@]} objects"
fi

echo "==> Verifying exported core symbols and packages/film iOS bridge in $LIB"
REQUIRED_SYMS=(
  _mb_host_run
  _mb_host_present
  _mb_host_shape
  _mb_host_shape_detached
  _mb_host_glyph_ink_bbox
  _mb_host_glyph_ink_bbox_detached
  _mb_host_glyph_ink_bbox_detached_able
  _mb_host_shape_detached_able
  _mb_host_pointer_kinds
  _mb_host_hover_kinds
  _mb_host_glass_light_angle
  _mb_host_layer_supported
  _mb_host_layer_render
  _mb_host_layer_destroy
  _mb_host_layer_read_rgba
  _mb_render_spin_pixels
  _mb_render_spin_atlas_epoch
  _mb_render_spin_ready
  _mb_host_spin_layers_able
  _mb_host_spin_layers_begin
  _mb_host_spin_layers_put
  _mb_host_spin_layers_end
  _pion_host_spin_layers_able
  _pion_host_spin_layers_put
  _mb_host_shader_create
  _mb_host_shader_destroy
  _mb_host_shader_run
  _mb_host_mic_start
  _mb_host_mic_stop
  _mb_host_mic_poll
  _mb_host_tilt_start
  _mb_host_tilt_stop
  _mb_host_tilt_poll
  _mb_host_midi_start
  _mb_host_midi_stop
  _mb_host_midi_inputs
  _mb_host_midi_open
  _mb_host_midi_close
  _mb_host_midi_poll
  _pion_host_midi_inputs
  _pion_host_midi_open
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
  _mb_host_window_set_hit_rects
  _mb_host_present_sample
  _mb_host_present_stages
  _mb_core_pushed
  _mb_core_pushed_info
  _invar_host_app_calls_utf8
  _invar_host_app_said_utf8
  _invar_host_app_tell_utf8
  _invar_host_post_next_utf8
  _invar_host_post_json_utf8
  _mb_host_post_peek_bytes
  _invar_host_post_drop_utf8
  _invar_hostapi_set_native_wake
  _invar_hostapi_call_native_wake
  _invar_hostapi_set_native_log
  _invar_hostapi_call_native_log
  _invar_hostapi_set_native_picked
  _invar_hostapi_call_native_pk_read
  _invar_hostapi_call_native_pk_release
  _invar_hostapi_set_native_idle
  _invar_hostapi_call_native_idle
  _invar_hostapi_set_native_capture_prewarm
  _invar_hostapi_call_native_capture_prewarm
  _invar_hostapi_set_native_shape
  _invar_hostapi_call_native_shape
  _invar_hostapi_prewarm_open
  _invar_hostapi_prewarm_submit
  _invar_hostapi_prewarm_cancel
  _invar_hostapi_prewarm_close
  _invar_hostapi_prewarm_ready
  _invar_hostapi_prewarm_peek
  _invar_hostapi_prewarm_take
  _invar_hostapi_prewarm_skip
  _invar_hostapi_env_get
  _pion_host_run
  _pion_host_present
  _pion_host_shape
  _pion_host_pump_main_loop
  _mb_host_clipboard_image_result
  _pion_host_clipboard_image_result
  _mb_host_close_tab
  _pion_host_close_tab
)

REQUIRED_SYMS_JOINED="$(printf '%s\n' "${REQUIRED_SYMS[@]}")"
ls -lh "$LIB"
REQUIRED_SYMS="$REQUIRED_SYMS_JOINED" FILM_OBJ="$FILM_OBJ" FILM_NONE_OBJ="$FILM_NONE_OBJ" HOST_LIB="$LIB" python3 - <<'PY'
import os, re, subprocess, sys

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

def defined_syms(path):
    out = subprocess.check_output(["nm", "-gU", path], text=True)
    syms = set()
    for line in out.splitlines():
        parts = line.split()
        if len(parts) >= 3 and parts[-2] == "T":
            syms.add(parts[-1])
    return syms

def undef_syms(path):
    out = subprocess.check_output(["nm", "-u", path], text=True)
    return {line.strip().split()[-1] for line in out.splitlines() if line.strip()}

host_lib = os.environ["HOST_LIB"]
host_def = defined_syms(host_lib)

required = [s for s in os.environ["REQUIRED_SYMS"].splitlines() if s]
missing = 0
for sym in required:
    if sym in host_def:
        print(f"  OK   {sym}")
    else:
        print(f"  MISS {sym}", file=sys.stderr)
        missing = 1
if missing:
    print("ERROR: Missing required iOS host symbols!", file=sys.stderr)
    sys.exit(1)

nm_m_out = subprocess.check_output(["nm", "-m", host_lib], text=True)
for sym in ("_mb_core_pushed", "_mb_core_pushed_info"):
    if not re.search(rf"weak external {re.escape(sym)}$", nm_m_out, re.M):
        print(f"ERROR: {sym} must have weak external linkage in {host_lib}!", file=sys.stderr)
        sys.exit(1)

nm_all_out = subprocess.check_output(["nm", host_lib], text=True)
if "MBAppDelegate application:didReceiveRemoteNotification:fetchCompletionHandler:" not in nm_all_out:
    print(f"ERROR: MBAppDelegate missing application:didReceiveRemoteNotification:fetchCompletionHandler: in {host_lib}!", file=sys.stderr)
    sys.exit(1)
print("  OK   weak external _mb_core_pushed + _mb_core_pushed_info + MBAppDelegate didReceiveRemoteNotification")

print(f"==> Verifying packages/film iOS bridge compile & symbol resolution against {host_lib}")
link_ios = read_toml_section("packages/film/pion.toml", "link.ios")
if "native/film_bridge.c" not in toml_array_strings(link_ios, "c_sources"):
    print("ERROR: packages/film/pion.toml [link.ios] must list native/film_bridge.c", file=sys.stderr)
    sys.exit(1)
if "z" not in toml_array_strings(link_ios, "libs"):
    print('ERROR: packages/film/pion.toml [link.ios] must link zlib (libs = ["z"])', file=sys.stderr)
    sys.exit(1)

film_src = open("packages/film/src/film_native.pion", encoding="utf-8").read()
want_film = sorted(set(re.findall(r'extern "C"\s+fn\b[^=]*=\s*"(pion_film_[^"]+)"', film_src)))
if not want_film:
    print("ERROR: no pion_film_* externs found in packages/film/src/film_native.pion", file=sys.stderr)
    sys.exit(1)

film_def = defined_syms(os.environ["FILM_OBJ"])
missing_exports = [s for s in want_film if "_" + s not in film_def]
if missing_exports:
    print(f"ERROR: film_bridge.o missing pion_film_* exports: {missing_exports}", file=sys.stderr)
    sys.exit(1)

film_none_def = defined_syms(os.environ["FILM_NONE_OBJ"])
film_undef = undef_syms(os.environ["FILM_OBJ"])
host_refs = sorted(s for s in film_undef if s.startswith(("_mbf_", "_mb_", "_pion_mb_", "_moonbit_")))
missing_host = [s for s in host_refs if s not in host_def]
if missing_host:
    print(f"ERROR: film_bridge.o references host symbols missing from libinvar_host_ios.a: {missing_host}", file=sys.stderr)
    sys.exit(1)
mbf_refs = [s for s in host_refs if s.startswith("_mbf_")]
missing_none = [s for s in mbf_refs if s not in film_none_def]
if missing_none:
    print(f"ERROR: film_bridge.o references mbf_* symbols missing from film_none.c: {missing_none}", file=sys.stderr)
    sys.exit(1)

print(f"  OK   iOS film_bridge.o exports all {len(want_film)} pion_film_* symbols and resolves {len(host_refs)} host/compat refs ({len(mbf_refs)} mbf_* also covered by film_none.c)")
PY
echo "==> iOS Metal host check PASSED ($OBJS_LABEL)"
}

# Runs one test program (bounded by RUN_JOBS), or nothing under --build-only.
run_t() {
  if [ "$BUILD_ONLY" = "1" ]; then
    echo "  BUILT  ${1##*/} (not run: --build-only)"
    return 0
  fi
  native_with_slot 8 "$@"
}

IOS_ARCHIVE_LOG="$OUT_DIR/ios-archive.log"
rm -f "$IOS_ARCHIVE_LOG" 7<&- 8<&-
if [ "$WITH_NATIVE_TESTS" != "1" ]; then
  ios_archive
fi

if [ "$WITH_NATIVE_TESTS" = "1" ]; then
  TEST_LOG_DIR="$OUT_DIR/test-logs"
  # (this run's logs only: one a renamed or removed test left would be counted in the summary)
  rm -rf "$TEST_LOG_DIR" 7<&- 8<&-
  mkdir -p "$TEST_LOG_DIR" 7<&- 8<&-
  # --reuse-archive trusts the caller's content-hash invalidation (CI's NATIVE_HASH) for libinvar_host_ios.a
  # and these test binaries; --incremental checks each one's fingerprint; neither rebuilds everything.
  echo "==> Building (-j$CC_JOBS) & running (-j$RUN_JOBS) Apple native tests in parallel"

  # apple_render_batch_test is the longest (a few seconds to build, then ~95s of Metal runs on a fraction of a core)
  # and reads nothing the iOS archive makes: it takes the first compile slot, then the archive and the other
  # tests share the slots while it runs. Heavy Metal/AppKit/WebKit/CoreText/MIDI tests follow so RUN_JOBS slots
  # never stall on a late tail.
  (
    set -euo pipefail
    build_one apple_render_batch_test "$OUT_DIR/apple_render_batch_test" \
      cc -Wall -Werror -O2 -fobjc-arc -Ipackages/host/compat -Ipackages/host/native packages/host/tests/apple_render_batch_test.m \
      -framework Foundation -framework QuartzCore -framework Metal -framework CoreGraphics -framework ImageIO -lz \
      -o "$OUT_DIR/apple_render_batch_test"
    run_t "$OUT_DIR/apple_render_batch_test"
  ) > "$TEST_LOG_DIR/apple-render-batch.log" 2>&1 &
  PID_BATCH=$!

  ( set -euo pipefail; ios_archive ) > "$IOS_ARCHIVE_LOG" 2>&1 &
  PID_IOS_ARCHIVE=$!

  (
    set -euo pipefail
    build_one apple_text_test "$OUT_DIR/apple_text_test" \
      cc -Wall -Werror -O2 -fobjc-arc -Ipackages/host/compat -Ipackages/host/native packages/host/tests/apple_text_test.m \
      -framework Foundation -framework AppKit -framework CoreText -framework CoreGraphics -framework ImageIO \
      -o "$OUT_DIR/apple_text_test"
    run_t "$OUT_DIR/apple_text_test"
  ) > "$TEST_LOG_DIR/text.log" 2>&1 &
  PID_TEXT=$!

  (
    set -euo pipefail
    build_one apple_stream_ack_test "$OUT_DIR/apple_stream_ack_test" \
      cc -Wall -Werror -Wno-deprecated-declarations -fobjc-arc -Ipackages/host/compat -Ipackages/host/native packages/host/tests/apple_stream_ack_test.m \
      -framework Foundation -framework AppKit -framework QuartzCore -framework Metal -framework CoreGraphics -framework ImageIO \
      -framework CoreVideo -framework AVFoundation -framework CoreMedia -framework AudioToolbox -framework VideoToolbox \
      -o "$OUT_DIR/apple_stream_ack_test"
    run_t "$OUT_DIR/apple_stream_ack_test"
  ) > "$TEST_LOG_DIR/apple-stream-ack.log" 2>&1 &
  PID_STREAM_ACK=$!

  (
    set -euo pipefail
    build_one apple_views_test "$OUT_DIR/apple_views_test" \
      cc -Wall -Werror -fobjc-arc -Ipackages/host/compat -Ipackages/host/native packages/host/tests/apple_views_test.m \
      -framework Cocoa -framework QuartzCore -framework CoreGraphics -framework CoreText -framework ImageIO \
      -framework CoreVideo -framework AVFoundation -framework CoreMedia -framework WebKit -framework VideoToolbox \
      -framework JavaScriptCore -o "$OUT_DIR/apple_views_test"
    run_t "$OUT_DIR/apple_views_test"
  ) > "$TEST_LOG_DIR/apple-views.log" 2>&1 &
  PID_VIEWS=$!

  (
    set -euo pipefail
    build_one mac_tray_panel_test "$OUT_DIR/mac_tray_panel_test" \
      cc -Wall -Werror -Wno-deprecated-declarations -mmacosx-version-min=13.0 -fobjc-arc -Ipackages/host/compat -Ipackages/host/native \
      packages/host/tests/mac_tray_panel_test.m \
      -framework Cocoa -framework QuartzCore -framework Metal -framework UserNotifications -framework Security \
      -o "$OUT_DIR/mac_tray_panel_test"
    run_t "$OUT_DIR/mac_tray_panel_test"
  ) > "$TEST_LOG_DIR/mac-tray-panel.log" 2>&1 &
  PID_MAC_TRAY_PANEL=$!

  # The executor fuzz loop needs ten CPU seconds. Start it independently
  # of the short C tests so it can overlap the window and Metal checks.
  (
    set -euo pipefail
    build_one gpu3d_exec_test "$OUT_DIR/gpu3d_exec_test" \
      cc -std=c11 -Wall -Wextra -Werror -O2 -fsanitize=address,undefined -fno-sanitize-recover=undefined \
      -Ipackages/host/native packages/host/tests/gpu3d_exec_test.c \
      -lm -o "$OUT_DIR/gpu3d_exec_test"
    run_t "$OUT_DIR/gpu3d_exec_test"
  ) > "$SLOT_DIR/gpu3d-exec.log" 2>&1 &
  PID_GPU3D_EXEC=$!

  (
    set -euo pipefail
    build_one apple_midi_test "$OUT_DIR/apple_midi_test" \
      cc -Wall -Wextra -Werror -Wno-unused-parameter -mmacosx-version-min=13.0 -fobjc-arc \
      -Ipackages/host/compat -Ipackages/host/native packages/host/tests/apple_midi_test.m \
      -framework Foundation -framework CoreMIDI -framework QuartzCore \
      -o "$OUT_DIR/apple_midi_test"
    run_t "$OUT_DIR/apple_midi_test"
  ) > "$TEST_LOG_DIR/apple-midi.log" 2>&1 &
  PID_APPLE_MIDI=$!

  (
    set -euo pipefail
    build_one apple_render_sleep_test "$OUT_DIR/apple_render_sleep_test" \
      cc -Wall -Werror -O2 -fobjc-arc -Ipackages/host/compat -Ipackages/host/native packages/host/tests/apple_render_sleep_test.m \
      -framework Foundation -framework QuartzCore -framework Metal -framework CoreGraphics -framework ImageIO -lz \
      -o "$OUT_DIR/apple_render_sleep_test"
    run_t "$OUT_DIR/apple_render_sleep_test"
  ) > "$TEST_LOG_DIR/apple-render-sleep.log" 2>&1 &
  PID_SLEEP=$!

  (
    set -euo pipefail
    build_one apple_render_atlas_test "$OUT_DIR/apple_render_atlas_test" \
      cc -Wall -Werror -O2 -fobjc-arc -Ipackages/host/compat -Ipackages/host/native packages/host/tests/apple_render_atlas_test.m \
      -framework Foundation -framework QuartzCore -framework Metal -framework CoreGraphics -framework ImageIO -lz \
      -o "$OUT_DIR/apple_render_atlas_test"
    run_t "$OUT_DIR/apple_render_atlas_test"
  ) > "$TEST_LOG_DIR/apple-render-atlas.log" 2>&1 &
  PID_ATLAS=$!

  (
    set -euo pipefail
    build_one apple_render_veil_test "$OUT_DIR/apple_render_veil_test" \
      cc -Wall -Werror -O2 -fobjc-arc -Ipackages/host/compat -Ipackages/host/native packages/host/tests/apple_render_veil_test.m \
      -framework CoreVideo -framework CoreMedia -framework Foundation -framework QuartzCore -framework Metal -framework CoreGraphics -framework ImageIO -lz \
      -o "$OUT_DIR/apple_render_veil_test"
    run_t "$OUT_DIR/apple_render_veil_test"
  ) > "$TEST_LOG_DIR/apple-render-veil.log" 2>&1 &
  PID_VEIL=$!

  (
    set -euo pipefail
    build_one apple_spin_test "$OUT_DIR/apple_spin_test" \
      cc -Wall -Werror -O2 -fobjc-arc -Ipackages/host/compat -Ipackages/host/native packages/host/tests/apple_spin_test.m \
      -framework Foundation -framework QuartzCore -framework Metal -framework CoreGraphics -framework ImageIO -lz \
      -o "$OUT_DIR/apple_spin_test"
    run_t "$OUT_DIR/apple_spin_test"
  ) > "$TEST_LOG_DIR/apple-spin.log" 2>&1 &
  PID_SPIN=$!

  (
    set -euo pipefail
    build_one apple_offscreen_layer_pipelines_test "$OUT_DIR/apple_offscreen_layer_pipelines_test" \
      cc -Wall -Werror -O2 -fobjc-arc -Ipackages/host/compat -Ipackages/host/native packages/host/tests/apple_offscreen_layer_pipelines_test.m \
      -framework Foundation -framework QuartzCore -framework Metal -framework CoreGraphics -framework ImageIO -lz \
      -o "$OUT_DIR/apple_offscreen_layer_pipelines_test"
    run_t "$OUT_DIR/apple_offscreen_layer_pipelines_test"
  ) > "$TEST_LOG_DIR/apple-offscreen-layer-pipelines.log" 2>&1 &
  PID_OFFSCREEN_LAYER_PIPE=$!

  (
    set -euo pipefail
    build_one apple_color_gamut_test "$OUT_DIR/apple_color_gamut_test" \
      cc -Wall -Werror -O2 -fobjc-arc -Ipackages/host/compat -Ipackages/host/native packages/host/tests/apple_color_gamut_test.m \
      -framework Foundation -framework QuartzCore -framework Metal -framework CoreGraphics -framework ImageIO \
      -framework AVFoundation -framework CoreMedia -framework CoreVideo -lz \
      -o "$OUT_DIR/apple_color_gamut_test"
    run_t "$OUT_DIR/apple_color_gamut_test"
  ) > "$TEST_LOG_DIR/apple-color-gamut.log" 2>&1 &
  PID_APPLE_GAMUT=$!

  (
    set -euo pipefail
    build_one apple_image_test "$OUT_DIR/apple_image_test" \
      cc -Wall -Werror -O2 -fobjc-arc -Ipackages/host/compat -Ipackages/host/native packages/host/tests/apple_image_test.m \
      -framework Foundation -framework QuartzCore -framework Metal -framework CoreGraphics -framework ImageIO \
      -framework CoreText -framework CoreVideo -o "$OUT_DIR/apple_image_test"
    run_t "$OUT_DIR/apple_image_test"
  ) > "$TEST_LOG_DIR/apple-image.log" 2>&1 &
  PID_APPLE_IMAGE=$!

  (
    set -euo pipefail
    build_one mac_before_quit_test "$OUT_DIR/mac_before_quit_test" \
      cc -Wall -Werror -Wno-deprecated-declarations -mmacosx-version-min=13.0 -fobjc-arc -Ipackages/host/compat -Ipackages/host/native \
      packages/host/tests/mac_before_quit_test.m \
      -framework Cocoa -framework QuartzCore -framework Metal -framework UserNotifications -framework Security \
      -o "$OUT_DIR/mac_before_quit_test"
    if [ "$BUILD_ONLY" = "1" ]; then
      run_t "$OUT_DIR/mac_before_quit_test"
    else
      bq_out="$(run_t "$OUT_DIR/mac_before_quit_test")"
      printf '%s\n' "$bq_out"
      if ! printf '%s\n' "$bq_out" | grep -Fxq "mac_before_quit_test: OK" 7<&- 8<&-; then
        echo "ERROR: mac_before_quit_test exited 0 without printing 'mac_before_quit_test: OK'" >&2
        exit 1
      fi
    fi
  ) > "$TEST_LOG_DIR/mac-before-quit.log" 2>&1 &
  PID_MAC_BEFORE_QUIT=$!

  (
    set -euo pipefail
    build_one mac_link_watchdog_test "$OUT_DIR/mac_link_watchdog_test" \
      cc -Wall -Werror -Wno-deprecated-declarations -mmacosx-version-min=13.0 -fobjc-arc -Ipackages/host/compat -Ipackages/host/native \
      packages/host/tests/mac_link_watchdog_test.m \
      -framework Cocoa -framework QuartzCore -framework Metal -framework UserNotifications -framework Security \
      -o "$OUT_DIR/mac_link_watchdog_test"
    if [ "$BUILD_ONLY" = "1" ]; then
      run_t "$OUT_DIR/mac_link_watchdog_test"
    else
      lw_out="$(run_t "$OUT_DIR/mac_link_watchdog_test")"
      printf '%s\n' "$lw_out"
      if ! printf '%s\n' "$lw_out" | grep -Fxq "mac_link_watchdog_test: OK" 7<&- 8<&-; then
        echo "ERROR: mac_link_watchdog_test exited 0 without printing 'mac_link_watchdog_test: OK'" >&2
        exit 1
      fi
    fi
  ) > "$TEST_LOG_DIR/mac-link-watchdog.log" 2>&1 &
  PID_MAC_LINK_WATCHDOG=$!

  (
    set -euo pipefail
    build_one mac_updater_test "$OUT_DIR/mac_updater_test" \
      cc -Wall -Werror -Wno-deprecated-declarations -fobjc-arc -Ipackages/host/compat -Ipackages/host/native \
      packages/host/tests/mac_updater_test.m \
      -framework Cocoa -framework QuartzCore -framework Metal -framework UserNotifications -framework Security \
      -o "$OUT_DIR/mac_updater_test"
    run_t "$OUT_DIR/mac_updater_test"
  ) > "$TEST_LOG_DIR/mac-updater.log" 2>&1 &
  PID_MAC_UPDATER=$!

  # Lightweight tests follow once heavy tests have claimed initial slots.
  (
    set -euo pipefail
    build_one mac_backdrop_warp_test "$OUT_DIR/mac_backdrop_warp_test" \
      cc -Wall -Werror -mmacosx-version-min=13.0 -fobjc-arc -fno-autolink -Ipackages/host/native \
      packages/host/tests/mac_backdrop_warp_test.m \
      -framework AppKit -framework QuartzCore -framework Foundation \
      -o "$OUT_DIR/mac_backdrop_warp_test"
    run_t "$OUT_DIR/mac_backdrop_warp_test"
  ) > "$TEST_LOG_DIR/mac-backdrop-warp.log" 2>&1 &
  PID_MAC_BACKDROP_WARP=$!

  (
    set -euo pipefail
    build_one apple_grab_nav_test "$OUT_DIR/apple_grab_nav_test" \
      cc -Wall -Werror -fobjc-arc packages/host/tests/apple_grab_nav_test.m \
      -framework Foundation -framework CoreGraphics -framework CoreVideo -framework ImageIO \
      -o "$OUT_DIR/apple_grab_nav_test"
    run_t "$OUT_DIR/apple_grab_nav_test"
  ) > "$TEST_LOG_DIR/grab-nav.log" 2>&1 &
  PID_GRAB=$!

  (
    set -euo pipefail
    build_one apple_idle_test "$OUT_DIR/apple_idle_test" \
      cc -Wall -Werror -fobjc-arc -Ipackages/host/native packages/host/tests/apple_idle_test.m \
      -framework Foundation -framework ApplicationServices -o "$OUT_DIR/apple_idle_test"
    run_t "$OUT_DIR/apple_idle_test"
  ) > "$TEST_LOG_DIR/apple-idle.log" 2>&1 &
  PID_IDLE=$!

  (
    set -euo pipefail
    build_one raw_premul_test "$OUT_DIR/raw_premul_test" \
      cc -Wall -Wextra -Werror -O2 -Ipackages/host/native packages/host/tests/raw_premul_test.c \
      -lm -o "$OUT_DIR/raw_premul_test"
    build_one glass_damage_test "$OUT_DIR/glass_damage_test" \
      cc -Wall -Wextra -Werror -O2 -Ipackages/host/native packages/host/tests/glass_damage_test.c \
      -lm -o "$OUT_DIR/glass_damage_test"
    build_one egl_age_test "$OUT_DIR/egl_age_test" \
      cc -std=c99 -Wall -Wextra -Werror -O2 -Ipackages/host/native packages/host/tests/egl_age_test.c \
      -o "$OUT_DIR/egl_age_test"
    build_one locale_parse_test "$OUT_DIR/locale_parse_test" \
      cc -std=c99 -Wall -Wextra -Wcomment -Werror -O2 -Ipackages/host/native packages/host/tests/locale_parse_test.c \
      -o "$OUT_DIR/locale_parse_test"
    build_one hotkey_and_single_instance_test "$OUT_DIR/hotkey_and_single_instance_test" \
      cc -Wall -Wextra -Werror -O2 -Ipackages/host/native packages/host/tests/hotkey_and_single_instance_test.c \
      -o "$OUT_DIR/hotkey_and_single_instance_test"
    build_one window_place_test "$OUT_DIR/window_place_test" \
      cc -std=c99 -Wall -Wextra -Wcomment -Werror -O2 -Ipackages/host/native packages/host/tests/window_place_test.c \
      -o "$OUT_DIR/window_place_test"
    build_one mic_dsp_test "$OUT_DIR/mic_dsp_test" \
      cc -Wall -Wextra -Werror -O2 -Ipackages/host/native packages/host/tests/mic_dsp_test.c \
      -lm -o "$OUT_DIR/mic_dsp_test"
    build_one midi_buf_test "$OUT_DIR/midi_buf_test" \
      cc -std=c99 -Wall -Wextra -Werror -O2 -Ipackages/host/native packages/host/tests/midi_buf_test.c \
      -o "$OUT_DIR/midi_buf_test"
    build_one audio_session_test "$OUT_DIR/audio_session_test" \
      cc -Wall -Wextra -Werror -O2 -Ipackages/host/native packages/host/tests/audio_session_test.c \
      -o "$OUT_DIR/audio_session_test"
    build_one present_settle_test "$OUT_DIR/present_settle_test" \
      cc -std=c11 -Wall -Wextra -Werror -O2 -Ipackages/host/native packages/host/tests/present_settle_test.c \
      -lm -o "$OUT_DIR/present_settle_test"
    build_one frame_late_test "$OUT_DIR/frame_late_test" \
      cc -std=c11 -Wall -Wextra -Werror -O2 -Ipackages/host/native packages/host/tests/frame_late_test.c \
      -lm -o "$OUT_DIR/frame_late_test"
    build_one ios_wake_test "$OUT_DIR/ios_wake_test" \
      cc -std=c11 -Wall -Wextra -Werror -O2 -Ipackages/host/native packages/host/tests/ios_wake_test.c \
      -lm -o "$OUT_DIR/ios_wake_test"
    build_one ios_open_tab_test "$OUT_DIR/ios_open_tab_test" \
      cc -std=c11 -Wall -Wextra -Werror -O2 -Ipackages/host/native packages/host/tests/ios_open_tab_test.c \
      -o "$OUT_DIR/ios_open_tab_test"
    build_one compat_int32_stride_compat "$OUT_DIR/compat_int32_stride_compat.o" \
      cc -O1 -ffunction-sections -Ipackages/host/compat -Ipackages/host/native \
      -c packages/host/compat/pion_mb_compat.c -o "$OUT_DIR/compat_int32_stride_compat.o"
    build_one compat_int32_stride_test "$OUT_DIR/compat_int32_stride_test" \
      cc -Wall -Wextra -Werror -O1 -Wl,-dead_strip \
      packages/host/tests/compat_int32_stride_test.c "$OUT_DIR/compat_int32_stride_compat.o" \
      -o "$OUT_DIR/compat_int32_stride_test"
    run_t "$OUT_DIR/raw_premul_test"
    run_t "$OUT_DIR/glass_damage_test"
    run_t "$OUT_DIR/egl_age_test"
    run_t "$OUT_DIR/locale_parse_test"
    run_t "$OUT_DIR/hotkey_and_single_instance_test"
    run_t "$OUT_DIR/window_place_test"
    run_t "$OUT_DIR/mic_dsp_test"
    run_t "$OUT_DIR/midi_buf_test"
    run_t "$OUT_DIR/audio_session_test"
    run_t "$OUT_DIR/present_settle_test"
    run_t "$OUT_DIR/frame_late_test"
    run_t "$OUT_DIR/ios_wake_test"
    run_t "$OUT_DIR/ios_open_tab_test"
    GPU_NATIVE_DIR="$(python3 7<&- 8<&- - "$OUT_DIR" <<'PY'
import os, pathlib, re, subprocess, sys
out_dir = pathlib.Path(sys.argv[1])
s = pathlib.Path("packages/host_gpu3d/pion.toml").read_text()
m_path = re.search(r'gpu\s*=\s*\{[^}]*path\s*=\s*"([^"]+)"', s)
if m_path:
    p = (pathlib.Path("packages/host_gpu3d") / m_path.group(1) / "native").resolve()
    if (p / "pion_gpu_host.h").is_file():
        print(p)
        raise SystemExit(0)
m_git = re.search(r'gpu\s*=\s*\{[^}]*git\s*=\s*"([^"]+)"', s)
m_rev = re.search(r'gpu\s*=\s*\{[^}]*rev\s*=\s*"([0-9a-fA-F]+)"', s)
m_tag = re.search(r'gpu\s*=\s*\{[^}]*tag\s*=\s*"([^"]+)"', s)
m_sub = re.search(r'gpu\s*=\s*\{[^}]*subdir\s*=\s*"([^"]+)"', s)
sub = m_sub.group(1) if m_sub else ""
cache = pathlib.Path(os.environ.get("PION_CACHE_DIR", os.path.expanduser("~/.cache/pion")))

def try_cached_rev(rev):
    p = cache / "git" / "checkouts" / rev / sub / "native"
    return p if (p / "pion_gpu_host.h").is_file() else None

if m_rev:
    rev = m_rev.group(1)
    p = try_cached_rev(rev)
    if p:
        print(p)
        raise SystemExit(0)
    if m_git:
        dst = out_dir / f"gpu-dep-{rev[:12]}"
        p2 = dst / sub / "native"
        if not (p2 / "pion_gpu_host.h").is_file():
            dst.mkdir(parents=True, exist_ok=True)
            subprocess.run(["git", "-C", str(dst), "init", "-q"], check=True)
            subprocess.run(["git", "-C", str(dst), "fetch", "-q", "--depth", "1", m_git.group(1), rev], check=True)
            subprocess.run(["git", "-C", str(dst), "checkout", "-q", "FETCH_HEAD"], check=True)
        if (p2 / "pion_gpu_host.h").is_file():
            print(p2)
            raise SystemExit(0)
elif m_tag and m_git:
    tag = m_tag.group(1)
    safe = re.sub(r"[^A-Za-z0-9._-]", "_", tag)
    lock_rev = None
    lock = pathlib.Path("pion.lock")
    if lock.is_file():
        m_lock = re.search(r'name\s*=\s*"gpu"[^\[]*?rev\s*=\s*"([0-9a-fA-F]{40})"', lock.read_text(), re.S)
        if m_lock:
            lock_rev = m_lock.group(1).lower()
            p = try_cached_rev(lock_rev)
            if p:
                print(p)
                raise SystemExit(0)
    dst = out_dir / f"gpu-dep-tag-{safe}"
    p2 = dst / sub / "native"
    if not (p2 / "pion_gpu_host.h").is_file():
        dst.mkdir(parents=True, exist_ok=True)
        subprocess.run(["git", "-C", str(dst), "init", "-q"], check=True)
        subprocess.run(
            ["git", "-C", str(dst), "fetch", "-q", "--depth", "1", m_git.group(1), f"refs/tags/{tag}:refs/tags/{tag}"],
            check=True,
        )
        subprocess.run(["git", "-C", str(dst), "checkout", "-q", "FETCH_HEAD"], check=True)
    if (p2 / "pion_gpu_host.h").is_file():
        if lock_rev:
            head_rev = subprocess.check_output(["git", "-C", str(dst), "rev-parse", "HEAD"], text=True).strip().lower()
            if head_rev != lock_rev:
                print(
                    f"ERROR: gpu tag {tag!r} checked out {head_rev}, expected pion.lock rev {lock_rev}",
                    file=sys.stderr,
                )
                raise SystemExit(1)
        print(p2)
        raise SystemExit(0)
PY
)"
    if [ -n "$GPU_NATIVE_DIR" ] && [ -f "$GPU_NATIVE_DIR/pion_gpu_host.h" ]; then
      build_one gpu3d_tex_lifetime_test "$OUT_DIR/gpu3d_tex_lifetime_test" \
        cc -O2 -fobjc-arc -Wall -Werror -Ipackages/host/native -I"$GPU_NATIVE_DIR" \
        packages/host/tests/gpu3d_tex_lifetime_test.m \
        "$GPU_NATIVE_DIR/pion_gpu.c" "$GPU_NATIVE_DIR/pion_gpu_metal.m" \
        -framework Metal -framework Foundation -lm -o "$OUT_DIR/gpu3d_tex_lifetime_test"
      run_t "$OUT_DIR/gpu3d_tex_lifetime_test"
    else
      echo "ERROR: could not locate pion_gpu_host.h for gpu3d_tex_lifetime_test (run pionc check packages/host_gpu3d first)" >&2
      exit 1
    fi
    run_t "$OUT_DIR/compat_int32_stride_test"
  ) > "$TEST_LOG_DIR/raw-premul.log" 2>&1 &
  PID_PREMUL=$!

  (
    set -euo pipefail
    build_one ios_ime_test "$OUT_DIR/ios_ime_test" \
      cc -Wall -Werror -fobjc-arc -Ipackages/host/native packages/host/tests/ios_ime_test.m \
      -framework Foundation -framework CoreGraphics -o "$OUT_DIR/ios_ime_test"
    run_t "$OUT_DIR/ios_ime_test"
    build_one ios_pasteboard_test "$OUT_DIR/ios_pasteboard_test" \
      cc -Wall -Wextra -Werror -fobjc-arc -Ipackages/host/native packages/host/tests/ios_pasteboard_test.m \
      -framework Foundation -framework ImageIO -framework CoreGraphics -o "$OUT_DIR/ios_pasteboard_test"
    run_t "$OUT_DIR/ios_pasteboard_test"
    # The weak mb_core_pushed_info default alone, then under a strong override from another translation unit.
    build_one ios_push_hook_test "$OUT_DIR/ios_push_hook_test" \
      cc -Wall -Werror -fobjc-arc -Ipackages/host/native packages/host/tests/ios_push_hook_test.m \
      -framework Foundation -o "$OUT_DIR/ios_push_hook_test"
    run_t "$OUT_DIR/ios_push_hook_test"
    build_one ios_push_hook_override "$OUT_DIR/ios_push_hook_override.o" \
      cc -Wall -Werror -fobjc-arc -DMB_PUSH_OVERRIDE_TU -Ipackages/host/native \
      -c packages/host/tests/ios_push_hook_test.m -o "$OUT_DIR/ios_push_hook_override.o"
    build_one ios_push_hook_override_test "$OUT_DIR/ios_push_hook_override_test" \
      cc -Wall -Werror -fobjc-arc -DMB_PUSH_EXPECT_OVERRIDE -Ipackages/host/native packages/host/tests/ios_push_hook_test.m \
      "$OUT_DIR/ios_push_hook_override.o" -framework Foundation -o "$OUT_DIR/ios_push_hook_override_test"
    run_t "$OUT_DIR/ios_push_hook_override_test"
    build_one mac_ime_test "$OUT_DIR/mac_ime_test" \
      cc -Wall -Werror -fobjc-arc -Ipackages/host/native packages/host/tests/mac_ime_test.m \
      -framework AppKit -framework Foundation -o "$OUT_DIR/mac_ime_test"
    run_t "$OUT_DIR/mac_ime_test"
    build_one mac_pointer_lock_test "$OUT_DIR/mac_pointer_lock_test" \
      cc -Wall -Werror -fobjc-arc -Ipackages/host/native packages/host/tests/mac_pointer_lock_test.m \
      -framework AppKit -framework Foundation -o "$OUT_DIR/mac_pointer_lock_test"
    run_t "$OUT_DIR/mac_pointer_lock_test"
    build_one mac_pinch_trackpad_test "$OUT_DIR/mac_pinch_trackpad_test" \
      cc -Wall -Werror -fobjc-arc -Ipackages/host/native packages/host/tests/mac_pinch_trackpad_test.m \
      -framework AppKit -framework Foundation -o "$OUT_DIR/mac_pinch_trackpad_test"
    run_t "$OUT_DIR/mac_pinch_trackpad_test"
  ) > "$TEST_LOG_DIR/ios-ime.log" 2>&1 &
  PID_IME=$!

  (
    set -euo pipefail
    # Prove pure-UTF-8 public headers compile in strict C99 with zero moonbit.h on the include path.
    printf '#include "app_calls_api.h"\n#include "post_api.h"\nint invar_hdr_ok(void) { return 0; }\n' \
      | cc -x c -std=c99 -Wall -Wextra -Werror -Ipackages/host/native -fsyntax-only -
    build_one app_calls_post_utf8_test "$OUT_DIR/app_calls_post_utf8_test" \
      cc -Wall -Wextra -Werror -O2 -Ipackages/host/compat -Ipackages/host/native \
      packages/host/tests/app_calls_post_utf8_test.c -o "$OUT_DIR/app_calls_post_utf8_test"
    run_t "$OUT_DIR/app_calls_post_utf8_test"
  ) > "$TEST_LOG_DIR/app-calls-post-utf8.log" 2>&1 &
  PID_APP_CALLS=$!

  (
    set -euo pipefail
    build_one bands_test "$OUT_DIR/bands_test" \
      cc -Wall -Wextra -Werror -O2 -Ipackages/host/native packages/host/tests/bands_test.c \
      -lm -o "$OUT_DIR/bands_test"
    run_t "$OUT_DIR/bands_test"
  ) > "$TEST_LOG_DIR/bands.log" 2>&1 &
  PID_BANDS=$!

  (
    set -euo pipefail
    build_one embed_receipt_test "$OUT_DIR/embed_receipt_test" \
      cc -Wall -Wextra -Werror -O2 -Ipackages/host/native packages/host/tests/embed_receipt_test.c \
      -o "$OUT_DIR/embed_receipt_test"
    run_t "$OUT_DIR/embed_receipt_test"
  ) > "$TEST_LOG_DIR/embed-receipt.log" 2>&1 &
  PID_EMBED_RECEIPT=$!

  (
    set -euo pipefail
    build_one embed_flags_test "$OUT_DIR/embed_flags_test" \
      cc -std=c99 -Wall -Wextra -Wcomment -Werror -O2 -Ipackages/host/native packages/host/tests/embed_flags_test.c \
      -o "$OUT_DIR/embed_flags_test"
    run_t "$OUT_DIR/embed_flags_test"
  ) > "$TEST_LOG_DIR/embed-flags.log" 2>&1 &
  PID_EMBED_FLAGS=$!

  (
    set -euo pipefail
    build_one update_delta_test "$OUT_DIR/update_delta_test" \
      cc -std=c99 -Wall -Wextra -Werror -O2 -Ipackages/host/native packages/host/tests/update_delta_test.c \
      -o "$OUT_DIR/update_delta_test"
    run_t "$OUT_DIR/update_delta_test"
  ) > "$TEST_LOG_DIR/update-delta.log" 2>&1 &
  PID_UPDATE_DELTA=$!

  (
    set -euo pipefail
    build_one apple_share_pick_test "$OUT_DIR/apple_share_pick_test" \
      cc -Wall -Werror -mmacosx-version-min=13.0 -fobjc-arc -Ipackages/host/native \
      packages/host/tests/apple_share_pick_test.m \
      -framework Foundation \
      -o "$OUT_DIR/apple_share_pick_test"
    run_t "$OUT_DIR/apple_share_pick_test"
  ) > "$TEST_LOG_DIR/apple-share-pick.log" 2>&1 &
  PID_APPLE_SHARE_PICK=$!

  PID_MAC_SYNTAX=""
  : > "$TEST_LOG_DIR/mac-syntax.log"
  if [ "$REUSE_ARCHIVE" != "1" ]; then
    (
      set -euo pipefail
      # Verify every macOS Objective-C host source compiles cleanly against a macOS 13.0 deployment target.
      SYN_PIDS=()
      SYN_FAIL=0
      for mac_m in \
        packages/host/native/apple_render.m \
        packages/host/native/apple_text.m \
        packages/host/native/apple_image.m \
        packages/host/native/apple_listen.m \
        packages/host/native/apple_browser_login.m \
        packages/host/native/apple_passwords.m \
        packages/host/native/apple_views.m \
        packages/host/native/apple_stream.m \
        packages/host/native/apple_film.m \
        packages/host/native/mac_app.m; do
        base="${mac_m##*/}"
        build_one "mac-syntax-${base%.m}" - \
          cc -fsyntax-only -mmacosx-version-min=13.0 -Wunguarded-availability-new -Werror=unguarded-availability-new \
          -fobjc-arc -Ipackages/host/compat -Ipackages/host/native "$mac_m" &
        SYN_PIDS+=($!)
      done
      for pid in "${SYN_PIDS[@]}"; do
        wait "$pid" || SYN_FAIL=1
      done
      exit "$SYN_FAIL"
    ) > "$TEST_LOG_DIR/mac-syntax.log" 2>&1 &
    PID_MAC_SYNTAX=$!
  fi


  IOS_FAIL=0
  wait "$PID_IOS_ARCHIVE" || IOS_FAIL=1
  AN_FAIL=0
  wait "$PID_GRAB" || AN_FAIL=1
  wait "$PID_TEXT" || AN_FAIL=1
  wait "$PID_IDLE" || AN_FAIL=1
  wait "$PID_PREMUL" || AN_FAIL=1
  wait "$PID_GPU3D_EXEC" || AN_FAIL=1
  wait "$PID_IME" || AN_FAIL=1
  wait "$PID_SLEEP" || AN_FAIL=1
  wait "$PID_ATLAS" || AN_FAIL=1
  wait "$PID_APPLE_IMAGE" || AN_FAIL=1
  wait "$PID_SPIN" || AN_FAIL=1
  wait "$PID_OFFSCREEN_LAYER_PIPE" || AN_FAIL=1
  wait "$PID_APPLE_GAMUT" || AN_FAIL=1
  wait "$PID_VEIL" || AN_FAIL=1
  wait "$PID_BATCH" || AN_FAIL=1
  wait "$PID_VIEWS" || AN_FAIL=1
  wait "$PID_STREAM_ACK" || AN_FAIL=1
  wait "$PID_APP_CALLS" || AN_FAIL=1
  wait "$PID_BANDS" || AN_FAIL=1
  wait "$PID_EMBED_RECEIPT" || AN_FAIL=1
  wait "$PID_EMBED_FLAGS" || AN_FAIL=1
  wait "$PID_MAC_UPDATER" || AN_FAIL=1
  wait "$PID_UPDATE_DELTA" || AN_FAIL=1
  wait "$PID_MAC_TRAY_PANEL" || AN_FAIL=1
  wait "$PID_MAC_BEFORE_QUIT" || AN_FAIL=1
  wait "$PID_MAC_LINK_WATCHDOG" || AN_FAIL=1
  wait "$PID_MAC_BACKDROP_WARP" || AN_FAIL=1
  wait "$PID_APPLE_SHARE_PICK" || AN_FAIL=1
  wait "$PID_APPLE_MIDI" || AN_FAIL=1
  if [ -n "$PID_MAC_SYNTAX" ]; then
    wait "$PID_MAC_SYNTAX" || AN_FAIL=1
  fi
  exec 7<&- 8<&-
  # Keep the same aggregate log and cache contents after both groups finish.
  cat "$SLOT_DIR/gpu3d-exec.log" >> "$TEST_LOG_DIR/raw-premul.log"
  cat "$IOS_ARCHIVE_LOG"
  cat "$TEST_LOG_DIR/grab-nav.log" "$TEST_LOG_DIR/text.log" "$TEST_LOG_DIR/apple-idle.log" "$TEST_LOG_DIR/raw-premul.log" "$TEST_LOG_DIR/ios-ime.log" \
    "$TEST_LOG_DIR/apple-render-sleep.log" "$TEST_LOG_DIR/apple-render-atlas.log" "$TEST_LOG_DIR/apple-image.log" "$TEST_LOG_DIR/apple-spin.log" "$TEST_LOG_DIR/apple-offscreen-layer-pipelines.log" "$TEST_LOG_DIR/apple-color-gamut.log" "$TEST_LOG_DIR/apple-render-veil.log" "$TEST_LOG_DIR/apple-render-batch.log" \
    "$TEST_LOG_DIR/apple-views.log" "$TEST_LOG_DIR/apple-stream-ack.log" "$TEST_LOG_DIR/app-calls-post-utf8.log" \
    "$TEST_LOG_DIR/bands.log" "$TEST_LOG_DIR/embed-receipt.log" "$TEST_LOG_DIR/embed-flags.log" "$TEST_LOG_DIR/mac-updater.log" "$TEST_LOG_DIR/update-delta.log" "$TEST_LOG_DIR/mac-tray-panel.log" "$TEST_LOG_DIR/mac-before-quit.log" "$TEST_LOG_DIR/mac-link-watchdog.log" "$TEST_LOG_DIR/mac-backdrop-warp.log" "$TEST_LOG_DIR/apple-share-pick.log" "$TEST_LOG_DIR/apple-midi.log" "$TEST_LOG_DIR/mac-syntax.log"
  BUILD_LOGS=("$TEST_LOG_DIR"/*.log)
  if [ -d "$OUT_DIR/cc-logs" ]; then BUILD_LOGS+=("$OUT_DIR"/cc-logs/*.log); fi
  echo "==> Native targets: $(cat "${BUILD_LOGS[@]}" | grep -c '^  REBUILD ' || true) rebuilt," \
    "$(cat "${BUILD_LOGS[@]}" | grep -c '^  FRESH ' || true) fresh (incremental=$INCREMENTAL, reuse=$REUSE_ARCHIVE)"
  if [ "$IOS_FAIL" -ne 0 ]; then
    echo "ERROR: iOS host archive check failed (see its log above)!" >&2
  fi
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
  if [ "$IOS_FAIL" -ne 0 ]; then exit 1; fi
fi
