#!/usr/bin/env bash
# Compile all 13 iOS Metal native host sources against the iOS Simulator SDK (arm64),
# archive them into libinvar_host_ios.a, and verify core exported symbols; and that a program linked with it names
# nothing of the microphone, the camera or the photo library, which are built in only where an app asks for them
# (apple.h's INVAR_IOS_*): the sources they are in are compiled a second time with all three.
#
#   --with-native-tests  also build and run the Apple native unit tests (and a macOS 13.0 syntax pass)
#   --build-only         build everything the options above name but run no test (CI builds and saves the
#                        cache before its test step, which then runs them with --reuse-archive)
#   --incremental        rebuild only the objects, tests and syntax checks whose inputs changed: each target
#                        keeps a fingerprint (scripts/native-fingerprint.py: compiler and SDK versions, the
#                        command line, every repository file it reads through quoted #include/#import) in
#                        $OUT_DIR/stamps and is rebuilt when it differs or its output is missing or empty
#   --reuse-archive      trust every output already in $OUT_DIR without looking (the caller's own content hash
#                        covers all native inputs); a missing or empty one is still built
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

# Overlap the syntax pass with SDK discovery, but check its result before
# installing the EXIT trap. On macOS Bash 3.2 a parse error after the trap
# can otherwise report success (even an apostrophe in a heredoc comment).
for script in scripts/*.sh; do "$BASH" -n "$script" || exit 1; done &
SYNTAX_PID=$!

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
  -Wall
  -Werror
  -Wunguarded-availability-new
  -Ipackages/host/compat
  -Ipackages/host/native
)

# One pool of compile/link slots for everything this script builds (iOS objects, test binaries, syntax
# checks): the tests used to compile all at once whatever INVAR_IOS_CC_JOBS said.
CC_JOBS="${INVAR_IOS_CC_JOBS:-$(sysctl -n hw.ncpu 2>/dev/null || echo 3)}"
if [ "$CC_JOBS" -lt 1 ]; then CC_JOBS=1; fi
RUN_JOBS="${INVAR_IOS_RUN_JOBS:-$(sysctl -n hw.ncpu 2>/dev/null || echo 3)}"
if [ "$RUN_JOBS" -lt 2 ]; then RUN_JOBS=2; fi
# Run Metal tests at GPU_JOBS=2 while isolating sensitive tests on the Paravirtual GPU:
# apple_color_gamut_test, apple_render_retry_test, apple_render_veil_test, apple_spin_test, and gpu3d_tex_lifetime_test
# use run_gpu_exclusive_t so concurrent Metal work does not trigger GPU hangs or memory pressure.
GPU_JOBS="${INVAR_IOS_GPU_JOBS:-2}"
if [ "$GPU_JOBS" -lt 1 ]; then GPU_JOBS=1; fi
if [ "$GPU_JOBS" -gt "$RUN_JOBS" ]; then GPU_JOBS="$RUN_JOBS"; fi

# What the fingerprints take as the compiler: both clangs and both SDKs (system headers are not hashed).
COMPILER_ID=""
if [ "$INCREMENTAL" = "1" ]; then
  COMPILER_ID="$("$IOS_CLANG" --version | head -n 1)|$(cc --version | head -n 1)|$SDK $IOS_SDK_VER|macosx $(xcrun --sdk macosx --show-sdk-version 2>/dev/null || echo unknown)"
fi

# build_one: scripts/native-build-one.sh (scripts/test-native-incremental.sh holds it to its rebuild rules).
source scripts/native-build-one.sh
wait "$SYNTAX_PID"
SLOT_DIR="$(mktemp -d "${TMPDIR:-/tmp}/ios-host-slots.XXXXXX")"
trap 'rm -rf "$SLOT_DIR" 6<&- 7<&- 8<&- 9<&-' EXIT
NATIVE_SLOT_RUN="$ROOT/scripts/native-slot-run.py"
NATIVE_SLOT_RUN_DIR="$SLOT_DIR"
native_slots "$SLOT_DIR" "$CC_JOBS" "$RUN_JOBS" "$GPU_JOBS"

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

# The sources with the microphone, the camera or the photo library in them, and what builds all three in (not
# optimized: these are only looked at, and it takes half the time).
ASKED_SOURCES=(
  "packages/host/native/apple_image.m"
  "packages/host/native/apple_views.m"
  "packages/host/native/apple_stream.m"
  "packages/host/native/ios_app.m"
)
ASKED_FLAGS=(-O0 -DINVAR_IOS_MIC=1 -DINVAR_IOS_CAMERA=1 -DINVAR_IOS_PHOTOS=1)

# Whether the archive and all that was compiled for it and for the checks is there, none of it empty.
ios_built() {
  local src base
  [ -s "$LIB" ] || return 1
  for src in "${C_SOURCES[@]}" "${OBJC_SOURCES[@]}"; do
    base="${src##*/}"
    [ -s "$OBJ_DIR/${base%.*}.o" ] || return 1
  done
  for src in "${ASKED_SOURCES[@]}"; do
    base="${src##*/}"
    [ -s "$OBJ_DIR/asked/${base%.*}.o" ] || return 1
  done
}

# The iOS Simulator archive: compile, archive, symbol and film bridge checks. Under --with-native-tests it runs
# in the background beside the macOS tests (it writes only $OBJ_DIR, $LIB and $OUT_DIR/cc-logs; no test reads
# them), so the slowest test no longer starts after it. (Body not indented: it holds a column-0 heredoc.)
ios_archive() {
if [ "$REUSE_ARCHIVE" = "1" ] && ios_built; then
  echo "==> Reusing cached iOS host archive $LIB (skipping C/ObjC compile)"
  exec 6<&- 7<&- 8<&- 9<&-
  OBJS_LABEL="cached archive"
else
  if [ "$INCREMENTAL" != "1" ] && [ "$REUSE_ARCHIVE" != "1" ]; then
    rm -f "${OBJ_DIR:?}"/*.o "$LIB" 6<&- 7<&- 8<&- 9<&-
  fi
  OBJS=()
  CC_PIDS=()
  CC_LOG_DIR="$OUT_DIR/cc-logs"
  mkdir -p "$CC_LOG_DIR" 6<&- 7<&- 8<&- 9<&-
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
  mkdir -p "$OBJ_DIR/asked" 6<&- 7<&- 8<&- 9<&-
  for src in "${ASKED_SOURCES[@]}"; do
    base="${src##*/}"
    base="${base%.*}"
    obj="$OBJ_DIR/asked/${base}.o"
    build_one "ios-asked-$base" "$obj" "$IOS_CLANG" "${COMMON_FLAGS[@]}" "${ASKED_FLAGS[@]}" -fobjc-arc -c "$src" -o "$obj" \
      > "$CC_LOG_DIR/ios-asked-$base.log" 2>&1 &
    CC_PIDS+=($!)
  done
  CC_FAIL=0
  for pid in "${CC_PIDS[@]}"; do
    if ! wait "$pid"; then
      CC_FAIL=1
    fi
  done
  exec 6<&- 7<&- 8<&- 9<&-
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

echo "==> Verifying exported core symbols in $LIB"
REQUIRED_SYMS=(
  _pion_host_app_scheme
  _pion_host_web_auth_start
  _pion_host_web_auth_take
  _mb_host_app_scheme
  _mb_host_web_auth
  _mb_host_web_auth_take_pending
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
  _mb_host_window_set_exclude_from_capture
  _mb_host_window_set_hit_rects
  _mb_host_present_sample
  _mb_host_present_stages
  _mb_host_gl_sync_took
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
  _mb_host_native_register
  _mb_host_native_unregister
  _mb_host_native_register_default
  _mb_host_native_reply
  _mb_host_native_push
)

# Index the text exports once. Bash 3.2 otherwise copies the entire nm
# listing to a new here-string and launches grep for each required name.
python3 -IS - "$LIB" "${REQUIRED_SYMS[@]}" <<'PY'
import re, subprocess, sys

listing = subprocess.check_output(["nm", "-gU", sys.argv[1]])
exports = set(re.findall(rb" T (\w+)$", listing, re.M))
missing = False
for sym in sys.argv[2:]:
    if sym.encode() in exports:
        print(f"  OK   {sym}")
    else:
        print(f"  MISS {sym}", file=sys.stderr)
        missing = True
if missing:
    sys.exit("ERROR: Missing required iOS host symbols!")
PY

NM_M_OUT="$(nm -m "$LIB")"
for sym in _mb_core_pushed _mb_core_pushed_info; do
  if ! grep -q "weak external ${sym}$" <<< "$NM_M_OUT"; then
    echo "ERROR: ${sym} must have weak external linkage in $LIB!" >&2
    exit 1
  fi
done
NM_ALL_OUT="$(nm "$LIB")"
if ! grep -q "MBAppDelegate application:didReceiveRemoteNotification:fetchCompletionHandler:" <<< "$NM_ALL_OUT"; then
  echo "ERROR: MBAppDelegate missing application:didReceiveRemoteNotification:fetchCompletionHandler: in $LIB!" >&2
  exit 1
fi
echo "  OK   weak external _mb_core_pushed + _mb_core_pushed_info + MBAppDelegate didReceiveRemoteNotification"

ls -lh "$LIB"
echo "==> Verifying that $LIB names no API the App Store wants a purpose string for (ITMS-90683)"
printf 'int main(void) { return 0; }\n' > "$SLOT_DIR/main.c"
HOST_LIB="$LIB" OBJ_DIR="$OBJ_DIR" ASKED="${ASKED_SOURCES[*]}" TMP="$SLOT_DIR" python3 - \
  "$IOS_CLANG" -isysroot "$IOS_SDK_PATH" -arch "$ARCH" "$MIN_FLAG" <<'PY'
import os, re, subprocess, sys

# What each switch builds in, and what no iOS source names at all (a first use needs a switch of its own).
ASKED = {
    "INVAR_IOS_MIC": ["requestRecordPermission", "recordPermission", "AVAudioSessionCategoryPlayAndRecord", "inputNode"],
    "INVAR_IOS_CAMERA": ["AVCaptureDevice", "AVCaptureSession", "AVCaptureVideoDataOutput", "AVMediaTypeVideo",
                         "UIImagePickerController"],
    "INVAR_IOS_PHOTOS": ["PHPhotoLibrary", "PHAsset", "PHImageManager"],
}
ALL_ASKED = [n for names in ASKED.values() for n in names]
NEVER = ["AVAudioSessionCategoryRecord", "AVMediaTypeAudio", "AVAudioRecorder", "CLLocationManager", "CBCentralManager",
         "CBPeripheralManager", "CNContactStore", "EKEventStore", "LAContext", "SFSpeechRecognizer", "CMPedometer",
         "CMMotionActivityManager", "MPMediaQuery", "MPMediaLibrary", "HMHomeManager", "HKHealthStore",
         "ATTrackingManager", "NFCReaderSession"]
lib, obj_dir, tmp = os.environ["HOST_LIB"], os.environ["OBJ_DIR"], os.environ["TMP"]
bases = [os.path.basename(s).replace(".m", ".o") for s in os.environ["ASKED"].split()]
default = [os.path.join(obj_dir, b) for b in bases]
asked = [os.path.join(obj_dir, "asked", b) for b in bases]
bad = []

def out(*args):
    return subprocess.run(args, check=True, stdout=subprocess.PIPE, text=True).stdout

# (a selector is an undefined symbol in an object and a string in a linked program: both are read of either)
def named(*paths):
    text = out("nm", "-u", *paths) + out("strings", "-a", *paths)
    return {n for n in ALL_ASKED + NEVER if n in text}

def functions(path):  # (what Pion links to)
    return {s for s in out("nm", "-gjU", path).split() if s.startswith(("_mb_", "_pion_", "_invar_"))}

toml = open("packages/host/pion.toml", encoding="utf-8").read()
table = re.search(r"^\[link\.ios\]\n.*?^frameworks = \[\n(.*?)^\]", toml, re.S | re.M).group(1)
frameworks = re.findall(r'^ *"(\w+)"', table, re.M)

# A program with every object in it, linked with [link.ios]'s frameworks: its path, and whether it loads Photos.
def link(name, *objects):
    app = os.path.join(tmp, name)
    command = [*sys.argv[1:], os.path.join(tmp, "main.c"), *objects]
    for f in frameworks:
        command += ["-framework", f]
    if subprocess.run([*command, "-lz", "-o", app]).returncode:
        sys.exit(f"ERROR: the host does not link ({name})")
    return app, "/Photos.framework/" in out("otool", "-L", app)

app, photos = link("asked-nothing", f"-Wl,-force_load,{lib}")
for what, path in (("the archive", lib), ("a program linked with it", app)):
    if named(path):
        bad.append(f"{what} names {sorted(named(path))}: an app that asked for none of it has to say what for")
if photos:
    bad.append("an app that asked for nothing loads Photos.framework")

# With everything on, the same search finds every name (one misspelled above would be found nowhere, and pass), Photos
# is loaded without [link.ios] naming it, and the functions are the same: none is left without its stand-in.
app, photos = link("asked-everything", *asked, lib)
for what, paths in (("the objects", asked), ("a program linked with them", [app])):
    lost = sorted(set(ALL_ASKED) - named(*paths))
    if lost:
        bad.append(f"{lost} not found in {what} built with {' '.join(ASKED)}")
if not photos:
    bad.append("INVAR_IOS_PHOTOS does not link Photos.framework")
for off, on in zip(default, asked):
    if functions(off) != functions(on):
        bad.append(f"{off} and {on} export different functions: {sorted(functions(off) ^ functions(on))}")

if bad:
    sys.exit("\n".join("ERROR: " + b for b in bad))
print(f"  OK   asked for nothing: links with {len(frameworks)} frameworks, Photos not loaded, none of"
      f" {len(ALL_ASKED + NEVER)} names in the archive or the program (nm -u, strings -a)")
print(f"  OK   {' '.join(ASKED)}: all {len(ALL_ASKED)} names there, Photos loaded, the same functions")
PY
echo "==> Verifying packages/film iOS bridge compile & symbol resolution against $LIB"
FILM_OBJ="$OBJ_DIR/film_bridge.o"
FILM_NONE_OBJ="$OBJ_DIR/film_none.o"
"$IOS_CLANG" "${COMMON_FLAGS[@]}" -Wall -Wextra -Werror -Ipackages/film/native \
  -c packages/film/native/film_bridge.c -o "$FILM_OBJ"
"$IOS_CLANG" "${COMMON_FLAGS[@]}" -Wall -Wextra -Werror \
  -c packages/host/native/film_none.c -o "$FILM_NONE_OBJ"
FILM_OBJ="$FILM_OBJ" FILM_NONE_OBJ="$FILM_NONE_OBJ" HOST_LIB="$LIB" python3 - <<'PY'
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

film_def = defined_syms(os.environ["FILM_OBJ"])
missing_exports = [s for s in want_film if "_" + s not in film_def]
if missing_exports:
    print(f"ERROR: film_bridge.o missing pion_film_* exports: {missing_exports}", file=sys.stderr)
    sys.exit(1)

host_def = defined_syms(os.environ["HOST_LIB"])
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

# No child for ready gates. For pending ones, keep one waiter for the
# whole chain instead of forking sleep from every blocked build or test.
wait_for_gate_files() {
  local mode=all gate_file pending=0
  if [ "$1" = --any ]; then mode=any; shift; fi
  local label="$1"
  shift
  for gate_file in "$@"; do
    [ -n "$gate_file" ] || continue
    if [ ! -e "$gate_file" ]; then
      pending=1
      if [ "$mode" = all ]; then break; fi
    elif [ "$mode" = any ]; then
      return 0
    fi
  done
  [ "$pending" = 1 ] || return 0
  python3 -IS - "$mode" "$label" "${INVAR_GPU_WAIT_TIMEOUT:-150}" "${INVAR_STEP_START_EPOCH:-}" "$SECONDS" "$@" 6<&- 7<&- 8<&- 9<&- <<'PY'
import os, sys, time

mode, label, limit, epoch, elapsed = sys.argv[1:6]
gates = [path for path in sys.argv[6:] if path]
origin = int(epoch) if epoch else int(time.time()) - int(elapsed)

def wait(paths, description):
    deadline = time.monotonic() + int(limit)
    while not any(os.path.exists(path) for path in paths):
        if time.monotonic() >= deadline:
            ts = int(time.time()) - origin
            print(f"  WARN   {label}: timed out after {limit}s waiting for {description} (at +{ts}s); proceeding",
                  file=sys.stderr)
            return
        time.sleep(0.05)

if mode == "all":
    for path in gates:
        wait([path], path)
elif gates:
    wait(gates, "any of " + " ".join(gates))
PY
}

wait_for_any_gate_file() {
  wait_for_gate_files --any "$@"
}

# Runs one test program (bounded by RUN_JOBS), yielding to waiting priority tickets.
run_t() { run_timed slot "$@"; }
# As run_t, for critical-path WebKit-side tests that never yield to priority tickets.
run_crit_t() { run_timed crit "$@"; }
# As run_crit_t, holding a priority ticket until it acquires a RUN_JOBS slot.
run_big3_t() { run_timed big3 "$@"; }
# Runs one Metal GPU test program (bounded by GPU_JOBS and RUN_JOBS).
run_gpu_t() { run_timed gpu "$@"; }
# Runs one Metal GPU test program holding all GPU_JOBS slots plus one RUN_JOBS slot.
run_gpu_exclusive_t() { run_timed gpu_exclusive "$@"; }
# As run_t, at once and in no slot: for a program that hardly computes and waits for longer than the others take.
run_waiting() { run_timed now "$@"; }
run_timed() {
  local when="$1" NATIVE_SLOT_START=$SECONDS rc=0 took ts
  shift
  if [ "$BUILD_ONLY" = "1" ]; then
    echo "  BUILT  ${*##*/} (not run: --build-only)"
    return 0
  fi
  local gpu_raw_limit="${INVAR_GPU_TEST_TIMEOUT-45}" gpu_raw_deadline="${INVAR_GPU_TEST_DEADLINE_EPOCH-}"
  local gpu_limit=0 gpu_deadline=0
  if [ "$when" = "gpu" ] || [ "$when" = "gpu_exclusive" ]; then
    if [ -z "$gpu_raw_limit" ]; then
      gpu_limit=45
    else
      case "$gpu_raw_limit" in
        *[!0-9]*)
          echo "ERROR: invalid INVAR_GPU_TEST_TIMEOUT='$gpu_raw_limit' (expected non-negative integer)" >&2
          return 2
          ;;
        *) gpu_limit=$((10#$gpu_raw_limit)) ;;
      esac
    fi
    if [ -z "$gpu_raw_deadline" ]; then
      gpu_deadline=0
    else
      case "$gpu_raw_deadline" in
        *[!0-9]*)
          echo "ERROR: invalid INVAR_GPU_TEST_DEADLINE_EPOCH='$gpu_raw_deadline' (expected non-negative integer)" >&2
          return 2
          ;;
        *) gpu_deadline=$((10#$gpu_raw_deadline)) ;;
      esac
    fi
  fi
  if [ "$when" != "now" ] && [ -n "${NATIVE_SLOT_RUN_DIR:-}" ]; then
    local mode="short"
    case "$when" in
      crit) mode="crit" ;;
      big3) mode="big3" ;;
      gpu) mode="gpu" ;;
      gpu_exclusive) mode="gpu_excl" ;;
      *) mode="short" ;;
    esac
    local py_args=(
      "${NATIVE_SLOT_RUN:-scripts/native-slot-run.py}"
      --slot-dir "$NATIVE_SLOT_RUN_DIR"
      --run-jobs "$RUN_JOBS"
      --gpu-jobs "$GPU_JOBS"
      --mode "$mode"
      --print-run-timing
    )
    if [ "$mode" = "gpu" ] || [ "$mode" = "gpu_excl" ]; then
      py_args+=(--no-run-slot)
      [ -n "${INVAR_GPU_WAIT_FILE:-}" ] && py_args+=(--gpu-wait-file "$INVAR_GPU_WAIT_FILE")
      [ "$gpu_limit" -gt 0 ] && py_args+=(--gpu-timeout "$gpu_limit")
      [ "$gpu_deadline" -gt 0 ] && py_args+=(--gpu-deadline "$gpu_deadline")
    fi
    [ -n "${INVAR_ON_EXIT_TOUCH:-}" ] && py_args+=(--on-exit-touch "$INVAR_ON_EXIT_TOUCH")
    [ -n "${INVAR_ON_SLOT_TOUCH:-}" ] && py_args+=(--on-slot-touch "$INVAR_ON_SLOT_TOUCH")
    if [ -n "${INVAR_GATE_FILES:-}" ]; then
      local gf
      while IFS= read -r gf; do
        [ -n "$gf" ] && py_args+=(--gate-file "$gf")
      done <<< "$INVAR_GATE_FILES"
    fi
    if [ -n "${INVAR_GATE_ANY_FILES:-}" ]; then
      local ga
      while IFS= read -r ga; do
        [ -n "$ga" ] && py_args+=(--gate-any-file "$ga")
      done <<< "$INVAR_GATE_ANY_FILES"
    fi
    [ -n "${INVAR_REQUIRE_FILE:-}" ] && py_args+=(--require-file "$INVAR_REQUIRE_FILE")
    if [ "${INVAR_EXEC_SLOT:-0}" = "1" ]; then
      exec python3 -S "${py_args[@]}" -- "$@"
    fi
    python3 -S "${py_args[@]}" -- "$@" || rc=$?
    return "$rc"
  fi
  if { [ "$when" = "gpu" ] || [ "$when" = "gpu_exclusive" ]; } && [ -n "${INVAR_GPU_WAIT_FILE:-}" ]; then
    local wait_start=$SECONDS wait_limit="${INVAR_GPU_WAIT_TIMEOUT:-150}"
    while [ ! -e "$INVAR_GPU_WAIT_FILE" ]; do
      if [ $((SECONDS - wait_start)) -ge "$wait_limit" ]; then
        if [ -n "${INVAR_STEP_START_EPOCH:-}" ]; then ts="$(( $(date +%s) - INVAR_STEP_START_EPOCH ))"; else ts="$SECONDS"; fi
        echo "  WARN   ${*##*/}: timed out after ${wait_limit}s waiting for $INVAR_GPU_WAIT_FILE (at +${ts}s); proceeding" >&2
        break
      fi
      sleep 0.2 6<&- 7<&- 8<&- 9<&-
    done
  fi
  case "$when" in
    now) "$@" 6<&- 7<&- 8<&- 9<&- || rc=$? ;;
    gpu|gpu_exclusive)
      if [ "$gpu_limit" -eq 0 ] && [ "$gpu_deadline" -eq 0 ]; then
        if [ "$when" = "gpu_exclusive" ]; then
          native_with_all_and_slot 9 "$GPU_JOBS" 8 "$@" || rc=$?
        else
          native_with_two_slots 9 8 "$@" || rc=$?
        fi
      else
        # shellcheck disable=SC2016
        local wd_script='
          limit="$1"; deadline="$2"; shift 2
          label="${1##*/}"
          pid=""
          stop_pid() {
            local target="$1" waited=0
            [ -n "$target" ] || return 0
            kill -TERM "$target" 2>/dev/null || true
            while [ "$waited" -lt 4 ] && kill -0 "$target" 2>/dev/null; do
              sleep 0.5
              waited=$((waited + 1))
            done
            if kill -0 "$target" 2>/dev/null; then
              kill -KILL "$target" 2>/dev/null || true
            fi
            wait "$target" 2>/dev/null || true
          }
          trap '\''stop_pid "$pid"; exit 143'\'' TERM INT
          eff_limit="$limit"
          if [ "$deadline" -gt 0 ]; then
            rem=$(( deadline - $(date +%s) ))
            if [ "$rem" -le 0 ]; then
              echo "TIMEOUT $label deadline exhausted" >&2
              exit 124
            fi
            if [ "$eff_limit" -eq 0 ] || [ "$rem" -lt "$eff_limit" ]; then
              eff_limit="$rem"
            fi
          fi
          start=$SECONDS
          "$@" &
          pid=$!
          while kill -0 "$pid" 2>/dev/null; do
            if [ $((SECONDS - start)) -ge "$eff_limit" ]; then
              echo "TIMEOUT $label after ${eff_limit}s (pid=$pid)" >&2
              if [ "${INVAR_GPU_TIMEOUT_SAMPLE:-1}" != "0" ] && command -v sample >/dev/null 2>&1; then
                sample "$pid" 1 -mayDie 2>&1 | head -n 60 >&2 || true
              fi
              stop_pid "$pid"
              exit 124
            fi
            sleep 0.5
          done
          wait "$pid"
        '
        if [ "$when" = "gpu_exclusive" ]; then
          native_with_all_and_slot 9 "$GPU_JOBS" 8 "$BASH" -c "$wd_script" _ "$gpu_limit" "$gpu_deadline" "$@" || rc=$?
        else
          native_with_two_slots 9 8 "$BASH" -c "$wd_script" _ "$gpu_limit" "$gpu_deadline" "$@" || rc=$?
        fi
      fi
      ;;
    *) native_with_slot 8 "$@" || rc=$? ;;
  esac
  took=$((SECONDS - NATIVE_SLOT_START))
  if [ -n "${INVAR_STEP_START_EPOCH:-}" ]; then ts="$(( $(date +%s) - INVAR_STEP_START_EPOCH ))"; else ts="$SECONDS"; fi
  # (stderr: some callers read what the program says)
  if [ "$took" -ge 3 ]; then echo "  RUN    ${*##*/} (${took}s, done at +${ts}s)" >&2; fi
  return "$rc"
}

run_big3_worker() {
  local key="$1" name="$2" out="$3" g1="$4" g2="$5" g3="$6" rc=0
  shift 6
  if [ "$BUILD_ONLY" = "1" ]; then
    wait_for_gate_files "$name" "$g1" "$g2" "$g3" ${INVAR_BIG3_RESERVE_GATE:+"$INVAR_BIG3_RESERVE_GATE"}
    build_one "$name" "$out" "$@"
    return $?
  fi
  local miss_file="$SLOT_DIR/big3-$key.miss"
  rm -f "$miss_file" 6<&- 7<&- 8<&- 9<&-
  local py_args=(
    "${NATIVE_SLOT_RUN:-scripts/native-slot-run.py}"
    --slot-dir "$NATIVE_SLOT_RUN_DIR"
    --run-jobs "$RUN_JOBS"
    --gpu-jobs "$GPU_JOBS"
    --mode big3-check-or-run
    --key "$key"
    --name "$name"
    --out "$out"
    --stamp "$STAMP_DIR/$name"
    --compiler-id "$COMPILER_ID"
    --fingerprint-script "$NATIVE_FINGERPRINT"
    --run-bin "$out"
    --miss-file "$miss_file"
    --print-run-timing
  )
  local g
  for g in "$g1" "$g2" "$g3"; do
    [ -n "$g" ] && py_args+=(--gate-file "$g")
  done
  [ -n "${INVAR_BIG3_RESERVE_GATE:-}" ] && py_args+=(--reserve-slot-gate "$INVAR_BIG3_RESERVE_GATE")
  [ "$REUSE_ARCHIVE" = "1" ] && py_args+=(--reuse-archive)
  [ "$INCREMENTAL" = "1" ] && py_args+=(--incremental)
  local _big3_py_pid=""
  trap 'trap "" TERM INT HUP; if [ -n "${_big3_py_pid:-}" ]; then kill -TERM "$_big3_py_pid" 2>/dev/null || true; wait "$_big3_py_pid" 2>/dev/null || true; fi; rm -f "$miss_file" 6<&- 7<&- 8<&- 9<&-; exit 143' TERM
  trap 'trap "" TERM INT HUP; if [ -n "${_big3_py_pid:-}" ]; then kill -INT "$_big3_py_pid" 2>/dev/null || true; wait "$_big3_py_pid" 2>/dev/null || true; fi; rm -f "$miss_file" 6<&- 7<&- 8<&- 9<&-; exit 130' INT
  trap 'trap "" TERM INT HUP; if [ -n "${_big3_py_pid:-}" ]; then kill -HUP "$_big3_py_pid" 2>/dev/null || true; wait "$_big3_py_pid" 2>/dev/null || true; fi; rm -f "$miss_file" 6<&- 7<&- 8<&- 9<&-; exit 129' HUP
  python3 -S "${py_args[@]}" -- "$@" 6<&- 7<&- 8<&- 9<&- &
  _big3_py_pid=$!
  wait "$_big3_py_pid" || rc=$?
  trap - TERM INT HUP
  _big3_py_pid=""
  if [ "$rc" -ne 0 ]; then
    rm -f "$miss_file" 6<&- 7<&- 8<&- 9<&-
    return "$rc"
  fi
  if [ ! -e "$miss_file" ]; then
    return 0
  fi
  rm -f "$miss_file" 6<&- 7<&- 8<&- 9<&-
  build_one "$name" "$out" "$@"
  INVAR_EXEC_SLOT=1 run_big3_t "$out"
}

IOS_ARCHIVE_LOG="$OUT_DIR/ios-archive.log"
rm -f "$IOS_ARCHIVE_LOG" 6<&- 7<&- 8<&- 9<&-
if [ "$WITH_NATIVE_TESTS" != "1" ]; then
  ios_archive
fi

if [ "$WITH_NATIVE_TESTS" = "1" ]; then
  if [ "$BUILD_ONLY" = "1" ]; then
    TEST_LOG_DIR="$OUT_DIR/build-only-logs"
  else
    TEST_LOG_DIR="$OUT_DIR/test-logs"
  fi
  # (this run's logs only: one a renamed or removed test left would be counted in the summary)
  rm -rf "$TEST_LOG_DIR" 6<&- 7<&- 8<&- 9<&-
  mkdir -p "$TEST_LOG_DIR" 6<&- 7<&- 8<&- 9<&-
  # --reuse-archive trusts the caller's content-hash invalidation (CI's NATIVE_HASH) for libinvar_host_ios.a
  # and these test binaries; --incremental checks each one's fingerprint; neither rebuilds everything.
  echo "==> Building (-j$CC_JOBS) & running (-j$RUN_JOBS, gpu -j$GPU_JOBS) Apple native tests in parallel"

  # apple_views_test waits (web pages, sound, cameras) for longer than any other runs, on a tenth of a core: built first
  # so a source change takes a compile slot immediately. Part 5 (camera/stream/look checks, zero WebKit) runs in a normal
  # RUN_JOBS slot and never blocks the WebKit->Metal gate; with INVAR_GPU_WAIT_FILE set (dual-lane CI alongside
  # web-shaders-metal) it waits for INVAR_GPU_WAIT_FILE so AVFoundation/IOSurface/NSWindow work stays out of the Chrome
  # window, and runs immediately in single-lane CI. Parts 1..4 run outside the slots. While Chrome runs there
  # are two WebKit lanes: 1 -> 3 and mac_page_keys_test -> 2 -> 4; once Chrome ends, parts 3 and 4 start
  # immediately alongside parts 1 and 2 (<= 4 total). Otherwise there are four lanes, shared with
  # apple_webview_test below: longest-first (LPT) starts parts 1, 2, 3 immediately alongside mac_page_keys_test,
  # and starts the shortest part 4 once either mac_page_keys_test or part 2 frees a lane. The views tests take the
  # focus from no other test (no activation policy).
  (
    set -euo pipefail
    trap 'touch "$SLOT_DIR/apple-views-built.done" "$SLOT_DIR/apple-views-1.done" "$SLOT_DIR/apple-views-2.done" "$SLOT_DIR/apple-views-3.done" "$SLOT_DIR/apple-views-4.done" "$SLOT_DIR/apple-views.done" 6<&- 7<&- 8<&- 9<&-' EXIT
    build_one apple_views_test "$OUT_DIR/apple_views_test" \
      cc -Wall -Werror -fobjc-arc -Ipackages/host/compat -Ipackages/host/native packages/host/tests/apple_views_test.m \
      -framework Cocoa -framework QuartzCore -framework CoreGraphics -framework CoreText -framework ImageIO \
      -framework CoreVideo -framework AVFoundation -framework CoreMedia -framework WebKit -framework VideoToolbox \
      -framework JavaScriptCore -o "$OUT_DIR/apple_views_test"
    touch "$SLOT_DIR/apple-views-built.done" 6<&- 7<&- 8<&- 9<&-
    if [ "$BUILD_ONLY" != "1" ]; then
      if [ -n "${INVAR_STEP_START_EPOCH:-}" ]; then
        echo "  [+$(( $(date +%s) - INVAR_STEP_START_EPOCH ))s] start apple_views_test" >&2
      else
        echo "  [+${SECONDS}s] start apple_views_test" >&2
      fi
    fi
    (
      rc_p=0
      if [ -n "${INVAR_GPU_WAIT_FILE:-}" ] && [ "$BUILD_ONLY" != "1" ]; then
        wait_for_gate_files apple_views_test "$INVAR_GPU_WAIT_FILE"
      fi
      run_t "$OUT_DIR/apple_views_test" --part 5 || rc_p=1
      exit "$rc_p"
    ) > "$SLOT_DIR/apple-views-5.log" 2>&1 &
    pid_v5=$!
    if [ -n "${INVAR_GPU_WAIT_FILE:-}" ]; then
      (
        rc_b=0
        if [ "$BUILD_ONLY" != "1" ]; then
          wait_for_gate_files apple_views_test "$SLOT_DIR/mac-page-keys.done"
        fi
        run_waiting "$OUT_DIR/apple_views_test" --part 2 || rc_b=1
        touch "$SLOT_DIR/apple-views-2.done" 6<&- 7<&- 8<&- 9<&- || rc_b=1
        exit "$rc_b"
      ) > "$SLOT_DIR/apple-views-b.log" 2>&1 6<&- 7<&- 8<&- 9<&- &
      pid_vb=$!
      (
        rc_4=0
        if [ "$BUILD_ONLY" != "1" ]; then
          # Stay at <=2 WebKit processes while Chrome runs; once Chrome ends, start --part 4 immediately.
          wait_for_any_gate_file apple_views_test "$INVAR_GPU_WAIT_FILE" "$SLOT_DIR/apple-views-2.done"
        fi
        run_waiting "$OUT_DIR/apple_views_test" --part 4 || rc_4=1
        touch "$SLOT_DIR/apple-views-4.done" 6<&- 7<&- 8<&- 9<&- || rc_4=1
        exit "$rc_4"
      ) > "$SLOT_DIR/apple-views-4.log" 2>&1 6<&- 7<&- 8<&- 9<&- &
      pid_v4=$!
      (
        rc_3=0
        if [ "$BUILD_ONLY" != "1" ]; then
          # Stay at <=2 WebKit processes while Chrome runs; once Chrome ends, start --part 3 immediately.
          wait_for_any_gate_file apple_views_test "$INVAR_GPU_WAIT_FILE" "$SLOT_DIR/apple-views-1.done"
        fi
        run_waiting "$OUT_DIR/apple_views_test" --part 3 || rc_3=1
        touch "$SLOT_DIR/apple-views-3.done" 6<&- 7<&- 8<&- 9<&- || rc_3=1
        exit "$rc_3"
      ) > "$SLOT_DIR/apple-views-3.log" 2>&1 6<&- 7<&- 8<&- 9<&- &
      pid_v3=$!
      rc=0
      run_waiting "$OUT_DIR/apple_views_test" --part 1 || rc=1
      touch "$SLOT_DIR/apple-views-1.done" 6<&- 7<&- 8<&- 9<&- || rc=1
      wait "$pid_v3" || rc=1
      wait "$pid_vb" || rc=1
      wait "$pid_v4" || rc=1
      touch "$SLOT_DIR/apple-views.done" 6<&- 7<&- 8<&- 9<&- || rc=1
      wait "$pid_v5" || rc=1
      cat "$SLOT_DIR/apple-views-3.log" "$SLOT_DIR/apple-views-b.log" "$SLOT_DIR/apple-views-4.log" "$SLOT_DIR/apple-views-5.log" 6<&- 7<&- 8<&- 9<&- || rc=1
      exit "$rc"
    else
      (
        rc_p=0
        run_waiting "$OUT_DIR/apple_views_test" --part 2 || rc_p=1
        touch "$SLOT_DIR/apple-views-2.done" 6<&- 7<&- 8<&- 9<&- || rc_p=1
        exit "$rc_p"
      ) > "$SLOT_DIR/apple-views-2.log" 2>&1 6<&- 7<&- 8<&- 9<&- &
      pid_v2=$!
      (
        rc_p=0
        run_waiting "$OUT_DIR/apple_views_test" --part 3 || rc_p=1
        touch "$SLOT_DIR/apple-views-3.done" 6<&- 7<&- 8<&- 9<&- || rc_p=1
        exit "$rc_p"
      ) > "$SLOT_DIR/apple-views-3.log" 2>&1 6<&- 7<&- 8<&- 9<&- &
      pid_v3=$!
      (
        rc_p=0
        if [ "$BUILD_ONLY" != "1" ]; then
          # LPT order: start parts 1, 2, 3 immediately and defer the shortest part 4 behind
          # whichever lane mac_page_keys_test or part 2 frees first (keeping total WebKit <= 4).
          wait_for_any_gate_file apple_views_test "$SLOT_DIR/mac-page-keys.done" "$SLOT_DIR/apple-views-2.done"
        fi
        run_waiting "$OUT_DIR/apple_views_test" --part 4 || rc_p=1
        touch "$SLOT_DIR/apple-views-4.done" 6<&- 7<&- 8<&- 9<&- || rc_p=1
        exit "$rc_p"
      ) > "$SLOT_DIR/apple-views-4.log" 2>&1 6<&- 7<&- 8<&- 9<&- &
      pid_v4=$!
      rc=0
      run_waiting "$OUT_DIR/apple_views_test" --part 1 || rc=1
      touch "$SLOT_DIR/apple-views-1.done" 6<&- 7<&- 8<&- 9<&- || rc=1
      wait "$pid_v2" || rc=1
      wait "$pid_v3" || rc=1
      wait "$pid_v4" || rc=1
      touch "$SLOT_DIR/apple-views.done" 6<&- 7<&- 8<&- 9<&- || rc=1
      wait "$pid_v5" || rc=1
      cat "$SLOT_DIR/apple-views-2.log" "$SLOT_DIR/apple-views-3.log" "$SLOT_DIR/apple-views-4.log" "$SLOT_DIR/apple-views-5.log" 6<&- 7<&- 8<&- 9<&- || rc=1
      exit "$rc"
    fi
  ) > "$TEST_LOG_DIR/apple-views.log" 2>&1 &
  PID_VIEWS=$!

  # The browser view behind a C header (iv_webview.h), tested with no canvas beside it. Built right after
  # apple_views_test so the critical-path WebKit tests claim compile slots before non-critical targets.
  # The cross-object symbol collision check against apple_views.m runs separately in PID_APPLE_WEBVIEW_SYMS.
  (
    set -euo pipefail
    trap 'touch "$SLOT_DIR/apple-webview-built.done" "$SLOT_DIR/apple-webview.done" 6<&- 7<&- 8<&- 9<&-' EXIT
    build_one apple_webview_test "$OUT_DIR/apple_webview_test" \
      cc -Wall -Werror -mmacosx-version-min=13.0 -fobjc-arc -Ipackages/host/compat -Ipackages/host/native \
      packages/host/tests/apple_webview_test.m packages/host/native/apple_webview.m \
      -framework Cocoa -framework WebKit -framework QuartzCore -framework ImageIO -o "$OUT_DIR/apple_webview_test"
    touch "$SLOT_DIR/apple-webview-built.done" 6<&- 7<&- 8<&- 9<&-
    # Each lane takes over one finished WebKit test. Its last, independent part can use a
    # second lane when that one is free, or stay on the first if the views are still busy.
    webview_lane() {
      local first=$1 second=$2 last=$3 spare=$4 pid rc=0
      shift 4
      if [ "$BUILD_ONLY" != 1 ]; then
        wait_for_gate_files apple_webview_test "$@" || return 1
      fi
      (
        if [ "$BUILD_ONLY" != 1 ]; then
          wait_for_any_gate_file apple_webview_test "$spare" "$SLOT_DIR/webview-$second.done" || exit 1
        fi
        run_waiting "$OUT_DIR/apple_webview_test" --part "$last" || exit 1
      ) > "$SLOT_DIR/webview-$last.log" 2>&1 6<&- 7<&- 8<&- 9<&- &
      pid=$!
      run_waiting "$OUT_DIR/apple_webview_test" --part "$first" || rc=1
      run_waiting "$OUT_DIR/apple_webview_test" --part "$second" || rc=1
      touch "$SLOT_DIR/webview-$second.done" 6<&- 7<&- 8<&- 9<&- || rc=1
      wait "$pid" || rc=1
      cat "$SLOT_DIR/webview-$last.log" 6<&- 7<&- 8<&- 9<&- || rc=1
      return "$rc"
    }
    (
      if [ -n "${INVAR_GPU_WAIT_FILE:-}" ]; then
        webview_lane 5 4 3 "$SLOT_DIR/apple-views-4.done" "$INVAR_GPU_WAIT_FILE" "$SLOT_DIR/apple-views-2.done"
      else
        webview_lane 5 4 3 "$SLOT_DIR/apple-views-4.done" "$SLOT_DIR/mac-page-keys.done" "$SLOT_DIR/apple-views-2.done"
      fi
    ) > "$SLOT_DIR/apple-webview-2.log" 2>&1 6<&- 7<&- 8<&- 9<&- &
    pid_wv2=$!
    rc=0
    webview_lane 2 1 6 "$SLOT_DIR/apple-views-3.done" "${INVAR_GPU_WAIT_FILE:-}" "$SLOT_DIR/apple-views-1.done" || rc=1
    wait "$pid_wv2" || rc=1
    touch "$SLOT_DIR/apple-webview.done" 6<&- 7<&- 8<&- 9<&- || rc=1
    cat "$SLOT_DIR/apple-webview-2.log" 6<&- 7<&- 8<&- 9<&- || rc=1
    exit "$rc"
  ) > "$TEST_LOG_DIR/apple-webview.log" 2>&1 &
  PID_APPLE_WEBVIEW=$!

  (
    set -euo pipefail
    trap 'touch "$SLOT_DIR/mac-page-keys-built.done" "$SLOT_DIR/mac-page-keys.done" 6<&- 7<&- 8<&- 9<&-' EXIT
    build_one mac_page_keys_test "$OUT_DIR/mac_page_keys_test" \
      cc -Wall -Werror -Wno-deprecated-declarations -mmacosx-version-min=13.0 -fobjc-arc -Ipackages/host/compat -Ipackages/host/native \
      packages/host/tests/mac_page_keys_test.m \
      -framework Cocoa -framework WebKit -framework QuartzCore -framework Metal -framework UserNotifications -framework Security \
      -o "$OUT_DIR/mac_page_keys_test"
    if [ "$BUILD_ONLY" = "1" ]; then
      touch "$SLOT_DIR/mac-page-keys-built.done" 6<&- 7<&- 8<&- 9<&-
      run_crit_t "$OUT_DIR/mac_page_keys_test"
    else
      # Every other test waits for this gate: opened once the critical-path test holds its run slot, or they race it there.
      INVAR_EXEC_SLOT=1 \
      INVAR_ON_SLOT_TOUCH="$SLOT_DIR/mac-page-keys-built.done" \
      INVAR_ON_EXIT_TOUCH="$SLOT_DIR/mac-page-keys.done" \
      run_crit_t "$OUT_DIR/mac_page_keys_test"
    fi
  ) > "$TEST_LOG_DIR/mac-page-keys.log" 2>&1 &
  PID_MAC_PAGE_KEYS=$!

  # Launch the executor test right after the critical-path trio so it registers its priority wait lock early
  # without starving mac_page_keys_test. The full 10s CPU fuzz pass runs in linux-native on the same pure-C11
  # code; keep a 1.0s (~1.1M iter) arm64 ASan/UBSan fuzz pass here alongside all 24 unit/differential/thread tests.
  (
    set -euo pipefail
    export GPU3D_FUZZ_SECS="${INVAR_MACOS_GPU3D_FUZZ_SECS:-1.0}"
    run_big3_worker gpu3d-exec gpu3d_exec_test "$OUT_DIR/gpu3d_exec_test" \
      "$SLOT_DIR/apple-views-built.done" "$SLOT_DIR/apple-webview-built.done" "$SLOT_DIR/mac-page-keys-built.done" \
      cc -std=c11 -Wall -Wextra -Werror -O2 -fsanitize=address,undefined -fno-sanitize-recover=undefined \
      -Ipackages/host/native packages/host/tests/gpu3d_exec_test.c \
      -lm -o "$OUT_DIR/gpu3d_exec_test"
  ) > "$SLOT_DIR/gpu3d-exec.log" 2>&1 &
  PID_GPU3D_EXEC=$!

  # All remaining workers need the same three builds. Wait in the parent
  # without holding a slot, after the priority worker has registered.
  # Each critical worker also opens its gate on exit, even on failure.
  wait_for_gate_files native_builds \
    "$SLOT_DIR/apple-views-built.done" "$SLOT_DIR/apple-webview-built.done" "$SLOT_DIR/mac-page-keys-built.done"

  # apple_text_test is pure CoreText (zero Metal/WebKit) and spends ~30 core-s (7 threads in detached_stress).
  # In non-BUILD_ONLY runs, wait for the WebKit gate before calling run_big3_worker (holding no big3.*.wait lock
  # or priority ticket while WebKit runs) so it overlaps the CPU-light Metal tail instead of starving WebKit.
  (
    set -euo pipefail
    if [ "$BUILD_ONLY" != "1" ]; then
      wait_for_gate_files apple_text_test \
        "$SLOT_DIR/apple-views.done" "$SLOT_DIR/apple-webview.done" "$SLOT_DIR/mac-page-keys.done"
    fi
    run_big3_worker apple-text apple_text_test "$OUT_DIR/apple_text_test" \
      "$SLOT_DIR/apple-views-built.done" "$SLOT_DIR/apple-webview-built.done" "$SLOT_DIR/mac-page-keys-built.done" \
      cc -Wall -Werror -fobjc-arc -Ipackages/host/compat -Ipackages/host/native packages/host/tests/apple_text_test.m \
      -framework Foundation -framework AppKit -framework CoreText -framework CoreGraphics -framework ImageIO \
      -o "$OUT_DIR/apple_text_test"
  ) > "$TEST_LOG_DIR/text.log" 2>&1 &
  PID_TEXT=$!

  # mac_tray_panel_test is mostly AppKit/timer/runloop wait (1.7-4.8 core-s over 29-57s on CI),
  # so it runs with run_waiting instead of occupying a RUN_JOBS slot in big3. Keeping at most
  # one active CPU-bound big3 worker during WebKit prevents starving short tests past INVAR_PRIO_WAIT_TIMEOUT.
  # Wait for mac-page-keys.done before running so the two tests do not overlap on NSApp.activationPolicy.
  (
    set -euo pipefail
    build_one mac_tray_panel_test "$OUT_DIR/mac_tray_panel_test" \
      cc -Wall -Werror -Wno-deprecated-declarations -mmacosx-version-min=13.0 -fobjc-arc -Ipackages/host/compat -Ipackages/host/native \
      packages/host/tests/mac_tray_panel_test.m \
      -framework Cocoa -framework QuartzCore -framework Metal -framework UserNotifications -framework Security \
      -o "$OUT_DIR/mac_tray_panel_test"
    if [ "$BUILD_ONLY" != "1" ]; then
      wait_for_gate_files mac_tray_panel_test "$SLOT_DIR/mac-page-keys.done"
    fi
    (
      run_waiting "$OUT_DIR/mac_tray_panel_test" --part 2
    ) > "$SLOT_DIR/mac-tray-panel-2.log" 2>&1 6<&- 7<&- 8<&- 9<&- &
    pid_tp2=$!
    rc_tp=0
    run_waiting "$OUT_DIR/mac_tray_panel_test" --part 1 || rc_tp=1
    wait "$pid_tp2" || rc_tp=1
    cat "$SLOT_DIR/mac-tray-panel-2.log" 6<&- 7<&- 8<&- 9<&- || rc_tp=1
    exit "$rc_tp"
  ) > "$TEST_LOG_DIR/mac-tray-panel.log" 2>&1 &
  PID_MAC_TRAY_PANEL=$!

  # apple_render_batch_test reads nothing the iOS archive makes: it defers compiling until the critical-path trio
  # (apple_views_test, apple_webview_test, mac_page_keys_test) finishes building, waits without holding slots until
  # all WebKit tests finish, and then starts its longest part (--part 2) alongside --part 1 immediately on GPU_JOBS=2
  # (slot A: batch --part 2 -> atlas / offscreen; slot B: batch --part 1 -> batch --part 3 -> sleep / baked_shaders),
  # followed by the exclusive GPU tail (retry, veil, spin, color_gamut, gpu3d_tex_lifetime).
  # Heavy Metal/AppKit/WebKit/CoreText/MIDI tests follow so RUN_JOBS slots never stall on a late tail.
  (
    set -euo pipefail
    trap 'touch "$SLOT_DIR/apple-batch-built.done" "$SLOT_DIR/apple-batch-1.done" 6<&- 7<&- 8<&- 9<&-' EXIT
    build_one apple_render_batch_test "$OUT_DIR/apple_render_batch_test" \
      cc -Wall -Werror -O0 -fobjc-arc -Ipackages/host/compat -Ipackages/host/native packages/host/tests/apple_render_batch_test.m \
      -framework Foundation -framework QuartzCore -framework Metal -framework CoreGraphics -framework ImageIO -lz \
      -o "$OUT_DIR/apple_render_batch_test"
    touch "$SLOT_DIR/apple-batch-built.ok" "$SLOT_DIR/apple-batch-built.done" 6<&- 7<&- 8<&- 9<&-
    if [ "$BUILD_ONLY" = "1" ]; then
      run_gpu_t "$OUT_DIR/apple_render_batch_test" --part 1
      touch "$SLOT_DIR/apple-batch-1.done" 6<&- 7<&- 8<&- 9<&-
    else
      INVAR_EXEC_SLOT=1 \
      INVAR_GATE_FILES="$SLOT_DIR/apple-views.done"$'\n'"$SLOT_DIR/apple-webview.done"$'\n'"$SLOT_DIR/mac-page-keys.done" \
      INVAR_ON_EXIT_TOUCH="$SLOT_DIR/apple-batch-1.done" \
      run_gpu_t "$OUT_DIR/apple_render_batch_test" --part 1
    fi
  ) > "$TEST_LOG_DIR/apple-render-batch-1.log" 2>&1 &
  PID_BATCH_1=$!

  (
    set -euo pipefail
    trap 'touch "$SLOT_DIR/apple-batch-2.done" 6<&- 7<&- 8<&- 9<&-' EXIT
    if [ "$BUILD_ONLY" = "1" ]; then exit 0; fi
    INVAR_EXEC_SLOT=1 \
    INVAR_GATE_FILES="$SLOT_DIR/apple-batch-built.done"$'\n'"$SLOT_DIR/apple-views.done"$'\n'"$SLOT_DIR/apple-webview.done"$'\n'"$SLOT_DIR/mac-page-keys.done" \
    INVAR_REQUIRE_FILE="$SLOT_DIR/apple-batch-built.ok" \
    INVAR_ON_EXIT_TOUCH="$SLOT_DIR/apple-batch-2.done" \
    run_gpu_t "$OUT_DIR/apple_render_batch_test" --part 2
  ) > "$TEST_LOG_DIR/apple-render-batch-2.log" 2>&1 &
  PID_BATCH_2=$!

  (
    set -euo pipefail
    trap 'touch "$SLOT_DIR/apple-batch-3.done" 6<&- 7<&- 8<&- 9<&-' EXIT
    if [ "$BUILD_ONLY" = "1" ]; then exit 0; fi
    INVAR_EXEC_SLOT=1 \
    INVAR_GATE_FILES="$SLOT_DIR/apple-batch-built.done"$'\n'"$SLOT_DIR/apple-views.done"$'\n'"$SLOT_DIR/apple-webview.done"$'\n'"$SLOT_DIR/mac-page-keys.done" \
    INVAR_REQUIRE_FILE="$SLOT_DIR/apple-batch-built.ok" \
    INVAR_GATE_ANY_FILES="$SLOT_DIR/apple-batch-1.done"$'\n'"$SLOT_DIR/apple-batch-2.done" \
    INVAR_ON_EXIT_TOUCH="$SLOT_DIR/apple-batch-3.done" \
    run_gpu_t "$OUT_DIR/apple_render_batch_test" --part 3
  ) > "$TEST_LOG_DIR/apple-render-batch-3.log" 2>&1 &
  PID_BATCH_3=$!

  # Queue the remaining WebKit-gated Metal tail tests (sleep, retry, veil) right after batch
  # so they build and park at their gates ahead of shorter GPU tests and later CPU work.
  (
    set -euo pipefail
    trap 'touch "$SLOT_DIR/apple-sleep.done" 6<&- 7<&- 8<&- 9<&-' EXIT
    build_one apple_render_sleep_test "$OUT_DIR/apple_render_sleep_test" \
      cc -Wall -Werror -O0 -fobjc-arc -Ipackages/host/compat -Ipackages/host/native packages/host/tests/apple_render_sleep_test.m \
      -framework Foundation -framework QuartzCore -framework Metal -framework CoreGraphics -framework ImageIO -lz \
      -o "$OUT_DIR/apple_render_sleep_test"
    # Wait for either batch --part 1 or --part 2 so both claim GPU_JOBS=2 first (dynamic LPT packing).
    if [ "$BUILD_ONLY" != "1" ]; then
      wait_for_gate_files apple_render_sleep_test \
        "$SLOT_DIR/apple-views.done" "$SLOT_DIR/apple-webview.done" "$SLOT_DIR/mac-page-keys.done"
      wait_for_any_gate_file apple_render_sleep_test \
        "$SLOT_DIR/apple-batch-1.done" "$SLOT_DIR/apple-batch-2.done"
    fi
    INVAR_EXEC_SLOT=1 INVAR_ON_EXIT_TOUCH="$SLOT_DIR/apple-sleep.done" run_gpu_t "$OUT_DIR/apple_render_sleep_test"
    touch "$SLOT_DIR/apple-sleep.done" 6<&- 7<&- 8<&- 9<&-
  ) > "$TEST_LOG_DIR/apple-render-sleep.log" 2>&1 &
  PID_SLEEP=$!

  (
    set -euo pipefail
    trap 'touch "$SLOT_DIR/apple-retry.done" 6<&- 7<&- 8<&- 9<&-' EXIT
    # Keep -O2 here so ARC lifetime optimization remains exercised for the readback completion handler test.
    # Skip auto-vectorizers to trim backend compile time without changing ARC optimization passes.
    build_one apple_render_retry_test "$OUT_DIR/apple_render_retry_test" \
      cc -Wall -Werror -O2 -fno-slp-vectorize -fno-vectorize -fobjc-arc -Ipackages/host/compat -Ipackages/host/native packages/host/tests/apple_render_retry_test.m \
      -framework Foundation -framework QuartzCore -framework Metal -framework CoreGraphics -framework ImageIO -lz \
      -o "$OUT_DIR/apple_render_retry_test"
    # Wait for all WebKit-using tests and shared batch+sleep+baked lanes while holding zero slots; run exclusively on the GPU.
    if [ "$BUILD_ONLY" != "1" ]; then
      wait_for_gate_files apple_render_retry_test \
        "$SLOT_DIR/apple-views.done" "$SLOT_DIR/apple-webview.done" "$SLOT_DIR/mac-page-keys.done" \
        "$SLOT_DIR/apple-batch-1.done" "$SLOT_DIR/apple-batch-2.done" "$SLOT_DIR/apple-batch-3.done" \
        "$SLOT_DIR/apple-sleep.done" "$SLOT_DIR/apple-baked.done"
    fi
    INVAR_EXEC_SLOT=1 INVAR_ON_EXIT_TOUCH="$SLOT_DIR/apple-retry.done" run_gpu_exclusive_t "$OUT_DIR/apple_render_retry_test"
    touch "$SLOT_DIR/apple-retry.done" 6<&- 7<&- 8<&- 9<&-
  ) > "$TEST_LOG_DIR/apple-render-retry.log" 2>&1 &
  PID_RETRY=$!

  (
    set -euo pipefail
    trap 'touch "$SLOT_DIR/apple-veil.done" 6<&- 7<&- 8<&- 9<&-' EXIT
    build_one apple_render_veil_test "$OUT_DIR/apple_render_veil_test" \
      cc -Wall -Werror -O0 -fobjc-arc -Ipackages/host/compat -Ipackages/host/native packages/host/tests/apple_render_veil_test.m \
      -framework CoreVideo -framework CoreMedia -framework Foundation -framework QuartzCore -framework Metal -framework CoreGraphics -framework ImageIO -lz \
      -o "$OUT_DIR/apple_render_veil_test"
    # Wait for all WebKit-using tests and shared batch+sleep+baked lanes while holding zero slots; run exclusively on the GPU.
    if [ "$BUILD_ONLY" != "1" ]; then
      wait_for_gate_files apple_render_veil_test \
        "$SLOT_DIR/apple-views.done" "$SLOT_DIR/apple-webview.done" "$SLOT_DIR/mac-page-keys.done" \
        "$SLOT_DIR/apple-batch-1.done" "$SLOT_DIR/apple-batch-2.done" "$SLOT_DIR/apple-batch-3.done" \
        "$SLOT_DIR/apple-sleep.done" "$SLOT_DIR/apple-baked.done"
    fi
    INVAR_EXEC_SLOT=1 INVAR_ON_EXIT_TOUCH="$SLOT_DIR/apple-veil.done" run_gpu_exclusive_t "$OUT_DIR/apple_render_veil_test"
    touch "$SLOT_DIR/apple-veil.done" 6<&- 7<&- 8<&- 9<&-
  ) > "$TEST_LOG_DIR/apple-render-veil.log" 2>&1 &
  PID_VEIL=$!

  (
    set -euo pipefail
    ios_archive
  ) > "$IOS_ARCHIVE_LOG" 2>&1 &
  PID_IOS_ARCHIVE=$!

  (
    set -euo pipefail
    build_one mac_glass_view_test "$OUT_DIR/mac_glass_view_test" \
      cc -Wall -Werror -Wno-deprecated-declarations -mmacosx-version-min=13.0 -fobjc-arc -Ipackages/host/compat -Ipackages/host/native \
      packages/host/tests/mac_glass_view_test.m \
      -framework Cocoa -framework QuartzCore -framework Metal -framework AVFoundation -framework CoreMedia -framework CoreVideo \
      -framework WebKit -framework UniformTypeIdentifiers -framework Network -framework ImageIO -framework CoreText \
      -framework VideoToolbox -o "$OUT_DIR/mac_glass_view_test"
    run_t "$OUT_DIR/mac_glass_view_test"
  ) > "$TEST_LOG_DIR/mac-glass-view.log" 2>&1 &
  PID_MAC_GLASS_VIEW=$!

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

  # Gate the remaining Metal tests on WebKit completion so virtualized Metal GPU readbacks never race WebKit:
  # exclusive Metal tests (spin, color_gamut, gpu3d_tex_lifetime) also wait for the shared batch+sleep lanes
  # so they never introduce a slot-drain bubble while batch+sleep are packed at GPU_JOBS=2.
  (
    set -euo pipefail
    build_one apple_spin_test "$OUT_DIR/apple_spin_test" \
      cc -Wall -Werror -O0 -fobjc-arc -Ipackages/host/compat -Ipackages/host/native packages/host/tests/apple_spin_test.m \
      -framework Foundation -framework QuartzCore -framework Metal -framework CoreGraphics -framework ImageIO -lz \
      -o "$OUT_DIR/apple_spin_test"
    if [ "$BUILD_ONLY" != "1" ]; then
      wait_for_gate_files apple_spin_test \
        "$SLOT_DIR/apple-views.done" "$SLOT_DIR/apple-webview.done" "$SLOT_DIR/mac-page-keys.done" \
        "$SLOT_DIR/apple-batch-1.done" "$SLOT_DIR/apple-batch-2.done" "$SLOT_DIR/apple-batch-3.done" \
        "$SLOT_DIR/apple-sleep.done" "$SLOT_DIR/apple-baked.done"
    fi
    run_gpu_exclusive_t "$OUT_DIR/apple_spin_test"
  ) > "$TEST_LOG_DIR/apple-spin.log" 2>&1 &
  PID_SPIN=$!

  (
    set -euo pipefail
    build_one apple_color_gamut_test "$OUT_DIR/apple_color_gamut_test" \
      cc -Wall -Werror -O0 -fobjc-arc -Ipackages/host/compat -Ipackages/host/native packages/host/tests/apple_color_gamut_test.m \
      -framework Foundation -framework QuartzCore -framework Metal -framework CoreGraphics -framework ImageIO \
      -framework AVFoundation -framework CoreMedia -framework CoreVideo -lz \
      -o "$OUT_DIR/apple_color_gamut_test"
    # Gate on WebKit and shared batch+sleep+baked lanes so Paravirtual GPU offscreen readbacks never race WebKit.
    if [ "$BUILD_ONLY" != "1" ]; then
      wait_for_gate_files apple_color_gamut_test \
        "$SLOT_DIR/apple-views.done" "$SLOT_DIR/apple-webview.done" "$SLOT_DIR/mac-page-keys.done" \
        "$SLOT_DIR/apple-batch-1.done" "$SLOT_DIR/apple-batch-2.done" "$SLOT_DIR/apple-batch-3.done" \
        "$SLOT_DIR/apple-sleep.done" "$SLOT_DIR/apple-baked.done"
    fi
    run_gpu_exclusive_t "$OUT_DIR/apple_color_gamut_test"
  ) > "$TEST_LOG_DIR/apple-color-gamut.log" 2>&1 &
  PID_APPLE_GAMUT=$!

  (
    set -euo pipefail
    build_one apple_render_atlas_test "$OUT_DIR/apple_render_atlas_test" \
      cc -Wall -Werror -O0 -fobjc-arc -Ipackages/host/compat -Ipackages/host/native packages/host/tests/apple_render_atlas_test.m \
      -framework Foundation -framework QuartzCore -framework Metal -framework CoreGraphics -framework ImageIO -lz \
      -o "$OUT_DIR/apple_render_atlas_test"
    if [ "$BUILD_ONLY" != "1" ]; then
      wait_for_gate_files apple_render_atlas_test \
        "$SLOT_DIR/apple-views.done" "$SLOT_DIR/apple-webview.done" "$SLOT_DIR/mac-page-keys.done"
      wait_for_any_gate_file apple_render_atlas_test \
        "$SLOT_DIR/apple-batch-1.done" "$SLOT_DIR/apple-batch-2.done"
    fi
    run_gpu_t "$OUT_DIR/apple_render_atlas_test"
  ) > "$TEST_LOG_DIR/apple-render-atlas.log" 2>&1 &
  PID_ATLAS=$!

  (
    set -euo pipefail
    build_one apple_offscreen_layer_pipelines_test "$OUT_DIR/apple_offscreen_layer_pipelines_test" \
      cc -Wall -Werror -O0 -fobjc-arc -Ipackages/host/compat -Ipackages/host/native packages/host/tests/apple_offscreen_layer_pipelines_test.m \
      -framework Foundation -framework QuartzCore -framework Metal -framework CoreGraphics -framework ImageIO -lz \
      -o "$OUT_DIR/apple_offscreen_layer_pipelines_test"
    if [ "$BUILD_ONLY" != "1" ]; then
      wait_for_gate_files apple_offscreen_layer_pipelines_test \
        "$SLOT_DIR/apple-views.done" "$SLOT_DIR/apple-webview.done" "$SLOT_DIR/mac-page-keys.done"
      wait_for_any_gate_file apple_offscreen_layer_pipelines_test \
        "$SLOT_DIR/apple-batch-1.done" "$SLOT_DIR/apple-batch-2.done"
    fi
    run_gpu_t "$OUT_DIR/apple_offscreen_layer_pipelines_test"
  ) > "$TEST_LOG_DIR/apple-offscreen-layer-pipelines.log" 2>&1 &
  PID_OFFSCREEN_LAYER_PIPE=$!

  (
    set -euo pipefail
    trap 'touch "$SLOT_DIR/apple-baked.done" 6<&- 7<&- 8<&- 9<&-' EXIT
    python3 packages/host/tools/bake_apple_shaders.py --check
    build_one apple_baked_shaders_test "$OUT_DIR/apple_baked_shaders_test" \
      cc -Wall -Werror -O0 -fobjc-arc -Ipackages/host/compat -Ipackages/host/native packages/host/tests/apple_baked_shaders_test.m \
      -framework Foundation -framework QuartzCore -framework Metal -framework CoreGraphics -framework ImageIO -lz \
      -o "$OUT_DIR/apple_baked_shaders_test"
    if [ "$BUILD_ONLY" != "1" ]; then
      wait_for_gate_files apple_baked_shaders_test \
        "$SLOT_DIR/apple-views.done" "$SLOT_DIR/apple-webview.done" "$SLOT_DIR/mac-page-keys.done"
      wait_for_any_gate_file apple_baked_shaders_test \
        "$SLOT_DIR/apple-batch-1.done" "$SLOT_DIR/apple-batch-2.done"
    fi
    INVAR_EXEC_SLOT=1 INVAR_ON_EXIT_TOUCH="$SLOT_DIR/apple-baked.done" run_gpu_t "$OUT_DIR/apple_baked_shaders_test"
    touch "$SLOT_DIR/apple-baked.done" 6<&- 7<&- 8<&- 9<&-
  ) > "$TEST_LOG_DIR/apple-baked-shaders.log" 2>&1 &
  PID_BAKED_SHADERS=$!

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
    if [ "$BUILD_ONLY" != "1" ]; then
      wait_for_gate_files mac_before_quit_test "$SLOT_DIR/apple-webview.done"
    fi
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
      if ! printf '%s\n' "$bq_out" | grep -Fxq "mac_before_quit_test: OK" 6<&- 7<&- 8<&- 9<&-; then
        echo "ERROR: mac_before_quit_test exited 0 without printing 'mac_before_quit_test: OK'" >&2
        exit 1
      fi
    fi
  ) > "$TEST_LOG_DIR/mac-before-quit.log" 2>&1 &
  PID_MAC_BEFORE_QUIT=$!

  (
    set -euo pipefail
    if [ "$BUILD_ONLY" != "1" ]; then
      wait_for_gate_files mac_link_watchdog_test "$SLOT_DIR/apple-webview.done"
    fi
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
      if ! printf '%s\n' "$lw_out" | grep -Fxq "mac_link_watchdog_test: OK" 6<&- 7<&- 8<&- 9<&-; then
        echo "ERROR: mac_link_watchdog_test exited 0 without printing 'mac_link_watchdog_test: OK'" >&2
        exit 1
      fi
    fi
  ) > "$TEST_LOG_DIR/mac-link-watchdog.log" 2>&1 &
  PID_MAC_LINK_WATCHDOG=$!

  # One program may hold the canvas's views and iv_webview.h together: the two objects share no name.
  # Runs outside PID_APPLE_WEBVIEW so compiling apple_webview.o + apple_views_mac.o never delays apple_webview_test.
  (
    set -euo pipefail
    build_one apple_webview.o "$OUT_DIR/apple_webview.o" \
      cc -Wall -Wextra -Wno-unused-parameter -Wno-missing-field-initializers -Werror -O2 -mmacosx-version-min=13.0 -fobjc-arc \
      -Ipackages/host/compat -Ipackages/host/native -c packages/host/native/apple_webview.m -o "$OUT_DIR/apple_webview.o"
    build_one apple_views_mac.o "$OUT_DIR/apple_views_mac.o" \
      cc -mmacosx-version-min=13.0 -fobjc-arc -Ipackages/host/compat -Ipackages/host/native \
      -c packages/host/native/apple_views.m -o "$OUT_DIR/apple_views_mac.o"
    # (those a linker would refuse twice: not the compiler's own, weak or private)
    names() { nm -gUm "$1" 6<&- 7<&- 8<&- 9<&- | awk '/ external / && !/weak|private/ { print $NF }' 6<&- 7<&- 8<&- 9<&- | sort -u 6<&- 7<&- 8<&- 9<&-; }
    names "$OUT_DIR/apple_webview.o" > "$SLOT_DIR/webview.names"
    names "$OUT_DIR/apple_views_mac.o" > "$SLOT_DIR/views.names"
    both="$(comm -12 "$SLOT_DIR/webview.names" "$SLOT_DIR/views.names" 6<&- 7<&- 8<&- 9<&-)"
    if [ -n "$both" ] || ! grep -Fxq _iv_web_create "$SLOT_DIR/webview.names" 6<&- 7<&- 8<&- 9<&-; then
      echo "ERROR: names in both apple_webview.m and apple_views.m (rename them at the top of apple_webview.m):" >&2
      printf '%s\n' "$both" >&2
      exit 1
    fi
  ) > "$TEST_LOG_DIR/apple-webview-syms.log" 2>&1 &
  PID_APPLE_WEBVIEW_SYMS=$!

  (
    set -euo pipefail
    if [ "$BUILD_ONLY" != "1" ]; then
      wait_for_gate_files mac_updater_test "$SLOT_DIR/apple-webview.done"
    fi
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
    build_one ios_capture_shield_test "$OUT_DIR/ios_capture_shield_test" \
      cc -std=c11 -Wall -Wextra -Werror -O2 -pthread -Ipackages/host/native packages/host/tests/ios_capture_shield_test.c \
      -o "$OUT_DIR/ios_capture_shield_test"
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
    run_t "$OUT_DIR/ios_capture_shield_test"
    GPU_NATIVE_DIR="$(python3 6<&- 7<&- 8<&- 9<&- - "$OUT_DIR" <<'PY'
import json, os, pathlib, re, subprocess, sys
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

def try_cached_rev(rev):
    # (where pionc has it, if there is a pionc and it has it: `rev` is from the lock, which it reads too)
    try:
        out = subprocess.run([os.environ.get("PIONC", "pionc"), "fetch", "--locked", "--offline", "--json"],
                             capture_output=True, text=True, check=True).stdout
        p = next(pathlib.Path(x["dir"]) for x in json.loads(out)["packages"] if x["name"] == "gpu") / "native"
    except (OSError, subprocess.CalledProcessError, ValueError, KeyError, StopIteration):
        return None
    return p if rev in p.parts and (p / "pion_gpu_host.h").is_file() else None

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
      run_t "$OUT_DIR/compat_int32_stride_test"
      if [ "$BUILD_ONLY" != "1" ]; then
        wait_for_gate_files gpu3d_tex_lifetime_test \
          "$SLOT_DIR/apple-views.done" "$SLOT_DIR/apple-webview.done" "$SLOT_DIR/mac-page-keys.done" \
          "$SLOT_DIR/apple-batch-1.done" "$SLOT_DIR/apple-batch-2.done" "$SLOT_DIR/apple-batch-3.done" \
        "$SLOT_DIR/apple-sleep.done" "$SLOT_DIR/apple-baked.done"
      fi
      run_gpu_exclusive_t "$OUT_DIR/gpu3d_tex_lifetime_test"
    else
      echo "ERROR: could not locate pion_gpu_host.h for gpu3d_tex_lifetime_test (run pionc check packages/host_gpu3d first)" >&2
      exit 1
    fi
  ) > "$TEST_LOG_DIR/raw-premul.log" 2>&1 &
  PID_PREMUL=$!

  (
    set -euo pipefail
    build_one ios_ime_test "$OUT_DIR/ios_ime_test" \
      cc -Wall -Werror -fobjc-arc -Ipackages/host/native packages/host/tests/ios_ime_test.m \
      -framework Foundation -framework CoreGraphics -o "$OUT_DIR/ios_ime_test"
    run_t "$OUT_DIR/ios_ime_test"
    build_one ios_window_state_test "$OUT_DIR/ios_window_state_test" \
      cc -Wall -Wextra -Werror -Ipackages/host/native packages/host/tests/ios_window_state_test.m \
      -lm -o "$OUT_DIR/ios_window_state_test"
    run_t "$OUT_DIR/ios_window_state_test"
    build_one ios_pasteboard_test "$OUT_DIR/ios_pasteboard_test" \
      cc -Wall -Wextra -Werror -fobjc-arc -Ipackages/host/native packages/host/tests/ios_pasteboard_test.m \
      -framework Foundation -framework ImageIO -framework CoreGraphics -o "$OUT_DIR/ios_pasteboard_test"
    run_t "$OUT_DIR/ios_pasteboard_test"
    build_one apple_sheet_queue_test "$OUT_DIR/apple_sheet_queue_test" \
      cc -Wall -Wextra -Werror -fobjc-arc -Ipackages/host/native packages/host/tests/apple_sheet_queue_test.m \
      -framework Foundation -o "$OUT_DIR/apple_sheet_queue_test"
    run_t "$OUT_DIR/apple_sheet_queue_test"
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
    build_one embed_prepare_test "$OUT_DIR/embed_prepare_test" \
      cc -Wall -Wextra -Werror -O2 -Ipackages/host/native packages/host/tests/embed_prepare_test.c \
      -o "$OUT_DIR/embed_prepare_test"
    run_t "$OUT_DIR/embed_prepare_test"
  ) > "$TEST_LOG_DIR/embed-prepare.log" 2>&1 &
  PID_EMBED_PREPARE=$!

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

  (
    set -euo pipefail
    build_one apple_native_test "$OUT_DIR/apple_native_test" \
      cc -Wall -Wextra -Werror -mmacosx-version-min=13.0 -fobjc-arc \
      -Ipackages/host/compat -Ipackages/host/native \
      packages/host/tests/apple_native_test.m \
      -framework Foundation \
      -o "$OUT_DIR/apple_native_test"
    run_t "$OUT_DIR/apple_native_test"
    build_one ios_font_scale_test "$OUT_DIR/ios_font_scale_test" \
      cc -std=c11 -Wall -Wextra -Werror -Ipackages/host/native \
      packages/host/tests/ios_font_scale_test.c -lm \
      -o "$OUT_DIR/ios_font_scale_test"
    run_t "$OUT_DIR/ios_font_scale_test"
  ) > "$TEST_LOG_DIR/apple-native.log" 2>&1 &
  PID_APPLE_NATIVE=$!

  PID_MAC_SYNTAX=""
  : > "$TEST_LOG_DIR/mac-syntax.log"
  if [ "$REUSE_ARCHIVE" != "1" ]; then
    (
      set -euo pipefail
      if [ "$BUILD_ONLY" != "1" ]; then
        wait_for_gate_files mac_syntax "$SLOT_DIR/apple-webview.done"
      fi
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
  wait "$PID_BAKED_SHADERS" || AN_FAIL=1
  wait "$PID_APPLE_GAMUT" || AN_FAIL=1
  wait "$PID_VEIL" || AN_FAIL=1
  wait "$PID_RETRY" || AN_FAIL=1
  wait "$PID_BATCH_1" || AN_FAIL=1
  wait "$PID_BATCH_2" || AN_FAIL=1
  wait "$PID_BATCH_3" || AN_FAIL=1
  wait "$PID_VIEWS" || AN_FAIL=1
  wait "$PID_STREAM_ACK" || AN_FAIL=1
  wait "$PID_APP_CALLS" || AN_FAIL=1
  wait "$PID_BANDS" || AN_FAIL=1
  wait "$PID_EMBED_RECEIPT" || AN_FAIL=1
  wait "$PID_EMBED_PREPARE" || AN_FAIL=1
  wait "$PID_EMBED_FLAGS" || AN_FAIL=1
  wait "$PID_MAC_UPDATER" || AN_FAIL=1
  wait "$PID_UPDATE_DELTA" || AN_FAIL=1
  wait "$PID_MAC_TRAY_PANEL" || AN_FAIL=1
  wait "$PID_MAC_GLASS_VIEW" || AN_FAIL=1
  wait "$PID_MAC_BEFORE_QUIT" || AN_FAIL=1
  wait "$PID_MAC_LINK_WATCHDOG" || AN_FAIL=1
  wait "$PID_APPLE_WEBVIEW" || AN_FAIL=1
  wait "$PID_APPLE_WEBVIEW_SYMS" || AN_FAIL=1
  if ! wait "$PID_MAC_PAGE_KEYS"; then
    AN_FAIL=1
  elif [ "$BUILD_ONLY" != "1" ] && ! grep -Fxq "mac_page_keys_test: OK" "$TEST_LOG_DIR/mac-page-keys.log"; then
    echo "ERROR: mac_page_keys_test exited 0 without printing 'mac_page_keys_test: OK'" >> "$TEST_LOG_DIR/mac-page-keys.log"
    AN_FAIL=1
  fi
  wait "$PID_MAC_BACKDROP_WARP" || AN_FAIL=1
  wait "$PID_APPLE_SHARE_PICK" || AN_FAIL=1
  wait "$PID_APPLE_NATIVE" || AN_FAIL=1
  wait "$PID_APPLE_MIDI" || AN_FAIL=1
  if [ -n "$PID_MAC_SYNTAX" ]; then
    wait "$PID_MAC_SYNTAX" || AN_FAIL=1
  fi
  exec 6<&- 7<&- 8<&- 9<&-
  # Keep the same aggregate log and cache contents after both groups finish.
  cat "$SLOT_DIR/gpu3d-exec.log" >> "$TEST_LOG_DIR/raw-premul.log"
  cat "$IOS_ARCHIVE_LOG"
  cat "$TEST_LOG_DIR/grab-nav.log" "$TEST_LOG_DIR/text.log" "$TEST_LOG_DIR/apple-idle.log" "$TEST_LOG_DIR/raw-premul.log" "$TEST_LOG_DIR/ios-ime.log" \
    "$TEST_LOG_DIR/apple-render-sleep.log" "$TEST_LOG_DIR/apple-render-atlas.log" "$TEST_LOG_DIR/apple-image.log" "$TEST_LOG_DIR/apple-spin.log" "$TEST_LOG_DIR/apple-offscreen-layer-pipelines.log" "$TEST_LOG_DIR/apple-baked-shaders.log" "$TEST_LOG_DIR/apple-color-gamut.log" "$TEST_LOG_DIR/apple-render-veil.log" "$TEST_LOG_DIR/apple-render-retry.log" "$TEST_LOG_DIR/apple-render-batch-1.log" "$TEST_LOG_DIR/apple-render-batch-2.log" "$TEST_LOG_DIR/apple-render-batch-3.log" \
    "$TEST_LOG_DIR/apple-views.log" "$TEST_LOG_DIR/apple-stream-ack.log" "$TEST_LOG_DIR/app-calls-post-utf8.log" \
    "$TEST_LOG_DIR/bands.log" "$TEST_LOG_DIR/embed-receipt.log" "$TEST_LOG_DIR/embed-flags.log" "$TEST_LOG_DIR/apple-webview.log" "$TEST_LOG_DIR/apple-webview-syms.log" "$TEST_LOG_DIR/mac-page-keys.log" "$TEST_LOG_DIR/mac-updater.log" "$TEST_LOG_DIR/update-delta.log" "$TEST_LOG_DIR/mac-tray-panel.log" "$TEST_LOG_DIR/mac-glass-view.log" "$TEST_LOG_DIR/mac-before-quit.log" "$TEST_LOG_DIR/mac-link-watchdog.log" "$TEST_LOG_DIR/mac-backdrop-warp.log" "$TEST_LOG_DIR/apple-share-pick.log" "$TEST_LOG_DIR/apple-native.log" "$TEST_LOG_DIR/apple-midi.log" "$TEST_LOG_DIR/mac-syntax.log"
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
