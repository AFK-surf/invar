#!/usr/bin/env bash
# Compile all 11 Linux EGL/GLES3 + GTK4 + Pango/Cairo native host C sources,
# archive them into libinvar_host_linux.a, verify core exported symbols,
# and optionally run pionc2 check + test against packages/host.
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT"

SKIP_WS_PION_TESTS="${INVAR_SKIP_WORKSPACE_PION_TESTS:-0}"
SKIP_DAMAGE_PARITY="${INVAR_SKIP_DAMAGE_PARITY:-0}"
REUSE_ARCHIVE=0
BUILD_ONLY=0
SKIP_GLES=0
for arg in "$@"; do
  case "$arg" in
    --skip-workspace-pion-tests) SKIP_WS_PION_TESTS=1 ;;
    --skip-damage-parity) SKIP_DAMAGE_PARITY=1 ;;
    --reuse-archive) REUSE_ARCHIVE=1 ;;
    --build-only) BUILD_ONLY=1 ;;
    --skip-gles) SKIP_GLES=1 ;;
    *)
      echo "Unknown argument: $arg" >&2
      exit 2
      ;;
  esac
done

# --build-only builds the archive and every native test program but runs none of them (nor the pionc
# parity/workspace tests): a later --reuse-archive runs them.
if [ "$BUILD_ONLY" = "1" ]; then
  SKIP_WS_PION_TESTS=1
  SKIP_DAMAGE_PARITY=1
fi
# --skip-gles neither builds nor runs gles_render_test (a pull request touching none of its inputs, CI's
# scripts/ci-linux-relevant.py); every other native test runs. --build-only always builds it (a build may be saved
# as the native host cache, which must hold every program), and a run that skipped it never marks its build
# reusable (cache-meta.txt, .build-ok).
if [ "$SKIP_GLES" = "1" ] && [ "$BUILD_ONLY" = "1" ]; then
  echo "NOTE: --skip-gles is ignored with --build-only (the build always includes gles_render_test)"
  SKIP_GLES=0
fi
PRE_APT_DONE_DIR="${INVAR_PRE_APT_DONE_DIR:-}"
GRAB_READY_FILE="${INVAR_LINUX_GRAB_READY_FILE:-}"
run_t() {
  if [ "$BUILD_ONLY" = "1" ]; then
    echo "  BUILT  (not run: --build-only) $*"
    return 0
  fi
  "$@"
}

CC="${CC:-cc}"
OUT_DIR="${INVAR_LINUX_OUT:-$ROOT/target/linux-host}"
OBJ_DIR="$OUT_DIR/obj"
TEST_OBJ_DIR="$OUT_DIR/.test-obj"
LIB="$OUT_DIR/libinvar_host_linux.a"
CACHE_META="$OUT_DIR/cache-meta.txt"
BUILD_OK="$OUT_DIR/.build-ok"
GLES_BUILT="$OUT_DIR/.gles-built"

LD_FAST_FLAGS=()

# Compile a single C/C++ source with -c (so ccache can cache the object file) and then link.
# Usage: cc_link <compiler> <src> <out> [compile_flags...] -- [link_flags...]
cc_link() {
  local compiler="$1" src="$2" out="$3"
  shift 3
  local cflags=() lflags=() in_link=0 arg
  for arg in "$@"; do
    if [ "$arg" = "--" ]; then
      in_link=1
    elif [ "$in_link" -eq 0 ]; then
      cflags+=("$arg")
    else
      lflags+=("$arg")
    fi
  done
  local obj="$TEST_OBJ_DIR/$(basename "$out").o"
  "$compiler" "${cflags[@]}" -c "$src" -o "$obj"
  "$compiler" "${LD_FAST_FLAGS[@]}" "$obj" "${lflags[@]}" -o "$out"
}

PKG_LIBS="gtk4 wayland-client epoxy pangocairo pangoft2 fontconfig gdk-pixbuf-2.0 zlib"
if ! pkg-config --exists $PKG_LIBS; then
  echo "ERROR: Missing Linux dev libraries. Required pkg-config modules:" >&2
  echo "  $PKG_LIBS" >&2
  echo "On Debian/Ubuntu install: sudo apt-get install -y libgtk-4-dev libepoxy-dev" >&2
  exit 1
fi

PKG_CFLAGS="$(pkg-config --cflags $PKG_LIBS)"
CURRENT_CC_VER="$($CC --version 2>&1 | head -n 1)"
GPU_REV="$(awk -F'"' '/^name = "gpu"$/ {gpu=1} gpu && /^rev = / {print $2; exit}' pion.lock)"
CURRENT_META="$GPU_REV | $CURRENT_CC_VER | $(pkg-config --modversion $PKG_LIBS | tr '\n' ' ')"

TEST_LOG_DIR="$OUT_DIR/test-logs"
mkdir -p "$OBJ_DIR" "$TEST_LOG_DIR"

REUSE_OK=0
if [ "$REUSE_ARCHIVE" = "1" ] \
  && [ -s "$LIB" ] \
  && [ -x "$OUT_DIR/groups_test" ] \
  && [ -x "$OUT_DIR/raw_premul_test" ] \
  && [ -x "$OUT_DIR/glass_damage_test" ] \
  && [ -x "$OUT_DIR/egl_age_test" ] \
  && [ -x "$OUT_DIR/hotkey_and_single_instance_test" ] \
  && [ -x "$OUT_DIR/window_place_test" ] \
  && [ -x "$OUT_DIR/mic_dsp_test" ] \
  && [ -x "$OUT_DIR/midi_buf_test" ] \
  && [ -x "$OUT_DIR/linux_midi_test" ] \
  && [ -x "$OUT_DIR/linux_keep_awake_test" ] \
  && [ -x "$OUT_DIR/linux_keep_stage_test" ] \
  && [ -x "$OUT_DIR/tray_hide_test" ] \
  && [ -x "$OUT_DIR/embed_flags_test" ] \
  && [ -x "$OUT_DIR/first_window_test" ] \
  && [ -x "$OUT_DIR/locale_parse_test" ] \
  && [ -x "$OUT_DIR/scroll_phase_test" ] \
  && [ -x "$OUT_DIR/linux_keep_awake_bus_test" ] \
  && [ -x "$OUT_DIR/linux_idle_test" ] \
  && [ -x "$OUT_DIR/linux_spawn_env_test" ] \
  && [ -x "$OUT_DIR/browser_settings_test" ] \
  && ( ! command -v c++ >/dev/null 2>&1 || [ -x "$OUT_DIR/browser_settings_test_cpp" ] ) \
  && [ -x "$OUT_DIR/compat_int32_stride_test" ] \
  && [ -x "$OUT_DIR/linux_grab_page_test" ] \
  && [ -x "$OUT_DIR/linux_page_keys_test" ] \
  && [ -x "$OUT_DIR/linux_pick_test" ] \
  && [ -x "$OUT_DIR/linux_frame_sni_test" ] \
  && [ -x "$OUT_DIR/role_size_test" ] \
  && [ -x "$OUT_DIR/linux_place_test" ] \
  && [ -x "$OUT_DIR/linux_role_size_test" ] \
  && [ -x "$OUT_DIR/linux_away_test" ] \
  && [ -x "$OUT_DIR/linux_before_quit_test" ] \
  && [ -x "$OUT_DIR/linux_rusage_test" ] \
  && [ -x "$OUT_DIR/linux_glyph_heal_test" ] \
  && [ -x "$OUT_DIR/linux_gpu_retry_test" ] \
  && [ -x "$OUT_DIR/linux_windows_layer_test" ] \
  && [ -x "$OUT_DIR/linux_wayland_layer_test" ] \
  && [ -x "$OUT_DIR/gles_render_test" ] \
  && [ -x "$OUT_DIR/app_calls_post_utf8_test" ] \
  && [ -x "$OUT_DIR/linux_text_test" ] \
  && [ -x "$OUT_DIR/linux_image_test" ] \
  && [ -x "$OUT_DIR/linux_launch_test" ] \
  && [ -x "$OUT_DIR/linux_updater_test" ] \
  && [ -x "$OUT_DIR/update_delta_test" ] \
  && [ -x "$OUT_DIR/linux_single_instance_test" ] \
  && [ -x "$OUT_DIR/linux_stream_test" ] \
  && [ -x "$OUT_DIR/stream_pace_test" ] \
  && [ -x "$OUT_DIR/frame_pace_test" ] \
  && [ -x "$OUT_DIR/frame_late_test" ] \
  && [ -x "$OUT_DIR/gpu_tier_test" ] \
  && [ -x "$OUT_DIR/layer_op_queue_test" ] \
  && [ -x "$OUT_DIR/wake_slots_test" ] \
  && [ -x "$OUT_DIR/gpu3d_exec_test" ] \
  && [ -f "$CACHE_META" ] \
  && [ "$(cat "$CACHE_META" 2>/dev/null || true)" = "$CURRENT_META" ]; then
  REUSE_OK=1
fi
if [ "$REUSE_OK" -eq 1 ] && [ -n "$GRAB_READY_FILE" ] && [ -x "$OUT_DIR/linux_grab_page_test" ]; then
  printf 'ready\n' > "${GRAB_READY_FILE}.tmp" && mv -f "${GRAB_READY_FILE}.tmp" "$GRAB_READY_FILE"
fi
if [ "$REUSE_OK" -ne 1 ] && command -v ld.lld >/dev/null 2>&1 && "$CC" -fuse-ld=lld -x c - -o /dev/null <<<'int main(void){return 0;}' 2>/dev/null; then
  LD_FAST_FLAGS=(-fuse-ld=lld)
fi

PIONC="${PIONC:-$(command -v pionc2 || true)}"
PID_PARITY=""
PARITY_WAITED=0
PID_GLES=""
GLES_WAITED=0
PID_JUDGE=""
JUDGE_WAITED=0
cleanup_bg() {
  local rc=$?
  if [ -n "${PID_PARITY:-}" ] && [ "$PARITY_WAITED" -eq 0 ]; then
    wait "$PID_PARITY" 2>/dev/null || true
  fi
  if [ -n "${PID_JUDGE:-}" ] && [ "$JUDGE_WAITED" -eq 0 ]; then
    [ "$rc" -eq 0 ] || kill "$PID_JUDGE" 2>/dev/null || true
    wait "$PID_JUDGE" 2>/dev/null || true
  fi
  if [ -n "${PID_GLES:-}" ] && [ "$GLES_WAITED" -eq 0 ]; then
    # (a run given up stops gles_render_test's parts rather than waiting them out)
    [ "$rc" -eq 0 ] || kill "$PID_GLES" 2>/dev/null || true
    wait "$PID_GLES" 2>/dev/null || true
  fi
  return "$rc"
}
trap cleanup_bg EXIT
if [ -n "$PIONC" ] && [ "$SKIP_DAMAGE_PARITY" != "1" ]; then
  (
    set -euo pipefail
    # Standalone host checks run parity directly. CI covers it in the workspace suite.
    echo "==> Running $PIONC test packages/damage/parity (groups.h against damage::Groups)"
    "$PIONC" test packages/damage/parity
  ) > "$TEST_LOG_DIR/damage_parity.log" 2>&1 &
  PID_PARITY=$!
fi
# CI covers packages/damage/judge in linux-x86_64 Stage 2 (where GALLIUM_DRIVER=llvmpipe auto-enforces GLES);
# standalone host runs with PIONC execute it here alongside gles_render_test unless --build-only or --skip-gles.
if [ -n "$PIONC" ] && [ "$BUILD_ONLY" != "1" ] && [ "$SKIP_GLES" != "1" ]; then
  (
    set -euo pipefail
    echo "==> Running $PIONC test packages/damage/judge (random frames in parts and whole, by gles_render.h)"
    LIBGL_ALWAYS_SOFTWARE=1 GALLIUM_DRIVER=llvmpipe INVAR_JUDGE_REQUIRE_GLES=1 "$PIONC" test packages/damage/judge
  ) > "$TEST_LOG_DIR/damage_judge.log" 2>&1 &
  PID_JUDGE=$!
fi

# gles_render_test is the longest single-core llvmpipe test and does not link against libinvar_host_linux.a; start it
# before the 11-file archive build so cache misses overlap both. Built once, it runs as INVAR_GLES_TEST_SHARDS (4)
# processes side by side (--part=k/N: every segment of it in exactly one), each llvmpipe on one thread.
GLES_SHARDS="${INVAR_GLES_TEST_SHARDS:-4}"
case "$GLES_SHARDS" in
  '' | *[!0-9]* | 0*)
    echo "INVAR_GLES_TEST_SHARDS must be a whole number from 1: $GLES_SHARDS" >&2
    exit 2
    ;;
esac
if [ "$REUSE_OK" -ne 1 ]; then
  rm -rf "$TEST_OBJ_DIR" "$GLES_BUILT"
  mkdir -p "$TEST_OBJ_DIR"
  EPOXY_ZLIB_CFLAGS="$(pkg-config --cflags epoxy zlib)"
  EPOXY_ZLIB_LIBS="$(pkg-config --libs epoxy zlib)"
  # Link the real adopted backend into the renderer and GTK tests only. Prefer the Pion checkout.
  [[ "$GPU_REV" =~ ^[0-9a-f]{40}$ ]]
  gpu=""
  if [ -n "$PIONC" ]; then
    gpu="$("$PIONC" fetch --locked --offline --json 2>/dev/null | python3 -c '
import json, sys
print(next(p["dir"] for p in json.load(sys.stdin)["packages"] if p["name"] == "gpu") + "/native")' 2>/dev/null || true)"
  fi
  if [ ! -f "$gpu/pion_gpu_host.h" ]; then
    dep="$OUT_DIR/gpu-$GPU_REV"
    gpu="$dep/packages/gpu/native"
    if [ ! -f "$gpu/pion_gpu_host.h" ]; then
      git init -q "$dep"
      git -C "$dep" fetch -q --depth=1 https://github.com/AFK-surf/pion-native.git "$GPU_REV"
      git -C "$dep" checkout -q "$GPU_REV" -- packages/gpu/native
    fi
  fi
  for src in pion_gpu pion_gpu_gles3; do
    "$CC" -O2 -DPION_GPU_HOST_ONLY -c "$gpu/$src.c" -o "$TEST_OBJ_DIR/$src.o"
  done
fi
(
  set -euo pipefail
  SECONDS=0
  echo "==> GLES3 renderer (gles_render.h) llvmpipe regression test"
  if [ "$SKIP_GLES" = "1" ]; then
    # (a rebuild leaves no older program behind that could pass for this tree's)
    [ "$REUSE_OK" -eq 1 ] || rm -f "$OUT_DIR/gles_render_test"
    echo "  SKIP   gles_render_test (--skip-gles: no input of it changed)"
    echo "  [timing] gles_render_test: skipped (--skip-gles)"
    exit 0
  fi
  if [ "$REUSE_OK" -ne 1 ]; then
    # shellcheck disable=SC2086
    cc_link "$CC" packages/host/tests/gles_render_test.c "$OUT_DIR/gles_render_test" \
      -O2 -Wall -Wextra -Wno-unused-function -Wno-unused-parameter \
      -DMB_TEST_GPU3D -I"$gpu" -Ipackages/host/compat -Ipackages/host/native $EPOXY_ZLIB_CFLAGS \
      -- "$TEST_OBJ_DIR/pion_gpu.o" "$TEST_OBJ_DIR/pion_gpu_gles3.o" $EPOXY_ZLIB_LIBS -ldl -lpthread -lm
    : > "$GLES_BUILT"
  fi
  if [ "$BUILD_ONLY" = "1" ]; then
    echo "  BUILT  (not run: --build-only) $OUT_DIR/gles_render_test (--part=1..$GLES_SHARDS/$GLES_SHARDS)"
    exit 0
  fi
  # CI rasterizes inline within each shard to avoid waking a worker for every small draw.
  GLES_RUN=(env LIBGL_ALWAYS_SOFTWARE=1 GALLIUM_DRIVER=llvmpipe
    LP_NUM_THREADS="${INVAR_GLES_LP_NUM_THREADS:-${LP_NUM_THREADS:-1}}"
    "$OUT_DIR/gles_render_test")
  INVAR_TEST_GPU3D=1 "${GLES_RUN[@]}"
  # A process that exits while programs are made ahead waits for the one the driver is making (Mesa's exit handlers take
  # its compiler down, and a thread in it crashes), up to 300 ms, then ends without them: at 4 moments, and with a thread
  # that ends soon or never.
  if ! printf '%s\n' 5000 20000 35000 50000 quick stuck unsaid |
    xargs -P "$GLES_SHARDS" -I{} env INVAR_TEST_AHEAD_EXIT={} "${GLES_RUN[@]}"; then
    echo "ERROR: gles_render_test: a process that exited while programs were made ahead did not end well" >&2
    exit 1
  fi
  # (a count of parts the program cannot make refused before any is started)
  if ! "$OUT_DIR/gles_render_test" --list-parts="$GLES_SHARDS" > /dev/null; then
    echo "ERROR: INVAR_GLES_TEST_SHARDS=$GLES_SHARDS: gles_render_test cannot run in that many parts" >&2
    exit 2
  fi
  # Each part a process of its own (on a core of its own), a child of this shell: stopping it stops and reaps every
  # one it started, those it has not yet noted too (jobs -p).
  stop_shards() {
    local p
    for p in $(jobs -p); do kill "$p" 2>/dev/null || true; done
    wait 2>/dev/null || true
  }
  trap 'stop_shards; exit 130' INT TERM
  declare -A SHARD_OF=()
  S0=$SECONDS
  for k in $(seq 1 "$GLES_SHARDS"); do
    PART_ARGS=()
    [ "$GLES_SHARDS" -eq 1 ] || PART_ARGS=(--part="$k/$GLES_SHARDS")
    "${GLES_RUN[@]}" "${PART_ARGS[@]}" > "$TEST_LOG_DIR/gles_render_test.$k.log" 2>&1 &
    SHARD_OF[$!]=$k
  done
  # (as each ends, its time: bash 5.1's wait -n -p; an older bash waits for them in turn)
  SHARD_FAIL=0
  while [ "${#SHARD_OF[@]}" -gt 0 ]; do
    rc=0
    if [ "${BASH_VERSINFO[0]}" -gt 5 ] || { [ "${BASH_VERSINFO[0]}" -eq 5 ] && [ "${BASH_VERSINFO[1]}" -ge 1 ]; }; then
      DONE_PID=""
      wait -n -p DONE_PID "${!SHARD_OF[@]}" || rc=$?
    else
      for DONE_PID in "${!SHARD_OF[@]}"; do break; done
      wait "$DONE_PID" || rc=$?
    fi
    if [ -z "$DONE_PID" ] || [ -z "${SHARD_OF[$DONE_PID]:-}" ]; then
      echo "ERROR: gles_render_test: lost track of its parts (wait rc=$rc)" >&2
      SHARD_FAIL=1
      break
    fi
    k="${SHARD_OF[$DONE_PID]}"
    unset "SHARD_OF[$DONE_PID]"
    T=$((SECONDS - S0))
    echo "  [timing] gles_render_test ($k/$GLES_SHARDS): ${T}s rc=$rc" >> "$TEST_LOG_DIR/gles_render_test.$k.log"
    [ "$rc" -eq 0 ] || SHARD_FAIL=1
  done
  trap - INT TERM
  for k in $(seq 1 "$GLES_SHARDS"); do
    [ "$GLES_SHARDS" -eq 1 ] || echo "  -- gles_render_test --part=$k/$GLES_SHARDS"
    cat "$TEST_LOG_DIR/gles_render_test.$k.log"
  done
  if [ "$SHARD_FAIL" -ne 0 ]; then
    echo "ERROR: gles_render_test failed" >&2
    exit 1
  fi
  echo "  [timing] gles_render_test: ${SECONDS}s"
) > "$TEST_LOG_DIR/gles_render_test.log" 2>&1 &
PID_GLES=$!

if [ "$REUSE_OK" -eq 1 ]; then
  echo "==> Reusing cached Linux host archive + native C tests ($LIB)"
  OBJS_LABEL="cached archive"
else
  rm -f "$OBJ_DIR"/*.o "$LIB" "$CACHE_META" "$BUILD_OK"
  C_SOURCES=(
    "packages/hostapi/native/wake_bridge.c"
    "packages/host/compat/pion_mb_compat.c"
    "packages/host/native/linux_render.c"
    "packages/host/native/linux_text.c"
    "packages/host/native/linux_image.c"
    "packages/host/native/linux_listen.c"
    "packages/host/native/linux_browser_login.c"
    "packages/host/native/linux_views.c"
    "packages/host/native/linux_stream.c"
    "packages/host/native/linux_film.c"
    "packages/host/native/linux_app.c"
  )

  OBJS=()
  CC_PIDS=()
  CC_FAIL=0
  MAX_JOBS="${INVAR_LINUX_CC_JOBS:-0}"
  wait_linux_slot() {
    if [ "$MAX_JOBS" -gt 0 ]; then
      while [ "${#CC_PIDS[@]}" -ge "$MAX_JOBS" ]; do
        local first="${CC_PIDS[0]}"
        CC_PIDS=("${CC_PIDS[@]:1}")
        wait "$first" || CC_FAIL=1
      done
    fi
  }
  if [ "$MAX_JOBS" -gt 0 ]; then
    echo "==> Linux host CC=$CC ($(uname -m)) (parallel, max=$MAX_JOBS)"
  else
    echo "==> Linux host CC=$CC ($(uname -m)) (parallel)"
  fi
  for src in "${C_SOURCES[@]}"; do
    wait_linux_slot
    base="$(basename "$src" .c)"
    obj="$OBJ_DIR/${base}.o"
    echo "  CC   $src"
    if [ "$base" = "pion_mb_compat" ] || [ "$base" = "wake_bridge" ]; then
      $CC -O2 -Wall -Wextra -Wno-unused-parameter -Ipackages/host/compat -Ipackages/host/native -c "$src" -o "$obj" &
    else
      $CC -O2 -Ipackages/host/compat -Ipackages/host/native $PKG_CFLAGS -c "$src" -o "$obj" &
    fi
    CC_PIDS+=($!)
    OBJS+=("$obj")
  done

  for pid in "${CC_PIDS[@]}"; do
    if ! wait "$pid"; then
      CC_FAIL=1
    fi
  done
  if [ "$CC_FAIL" -ne 0 ]; then
    echo "ERROR: One or more Linux host C compilations failed!" >&2
    exit 1
  fi

  echo "==> Archiving ${#OBJS[@]} objects into $LIB"
  ar rcs "$LIB" "${OBJS[@]}"
  ranlib "$LIB"
  OBJS_LABEL="${#OBJS[@]} objects"
fi

echo "==> Verifying exported core symbols in $LIB"
NM_OUT="$(nm -g --defined-only "$LIB")"
REQUIRED_SYMS=(
  mb_host_run
  mb_host_present
  mb_host_shape
  mb_host_shape_detached
  mb_host_glyph_ink_bbox
  mb_host_glyph_ink_bbox_detached
  mb_host_glyph_ink_bbox_detached_able
  mb_host_shape_detached_able
  mb_host_glass_light_angle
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
  mb_mic_tell
  mb_host_tilt_start
  mb_host_tilt_stop
  mb_host_tilt_poll
  mb_host_midi_start
  mb_host_midi_stop
  mb_host_midi_inputs
  mb_host_midi_open
  mb_host_midi_close
  mb_host_midi_poll
  mb_midi_tell
  pion_host_midi_inputs
  pion_host_midi_open
  mb_host_clipboard_image_result
  pion_host_clipboard_image_result
  mb_host_wake_now
  mb_host_wake_now_ptr
  invar_host_app_calls_utf8
  invar_host_app_said_utf8
  invar_host_app_tell_utf8
  invar_host_post_next_utf8
  invar_host_post_json_utf8
  mb_host_post_peek_bytes
  invar_host_post_drop_utf8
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
  mbf_supported
  mbf_snapshot
  mbf_open
  mb_render_init_offscreen
  mb_render_present
  mb_render_snapshot
  pion_host_run
  pion_host_present
  pion_host_shape
  pion_host_pump_main_loop
  # upstream host parity: stream pacing, per-face ligatures, async local font metadata, web view media suspension,
  # GIO launch context
  mb_linux_stream_tick
  mb_host_face_set_ligatures
  mb_host_face_set_features
  mb_host_face_set_fallback
  mb_host_local_font_info
  mb_host_local_font_families
  mb_text_atlas_lost
  mb_linux_launch_context
  mb_host_frames_paced
  mb_host_display_hz
  mb_host_thread_rusage
  mb_host_thread_rusage_n
  mb_host_thread_run_delay_ms
  mb_host_present_sample
  mb_host_present_stages
  mb_host_gl_sync_took
  mb_host_open_url
  mb_host_reveal_file
  mb_host_browser_login_open
  # Invar-only Linux host exports (kept through upstream syncs)
  mb_app_gl_current
  mb_host_back_enabled_for
  mb_host_ime_field_session
  mb_host_update_mark_ready
  mb_host_ime_let_go
  mb_host_set_window_close
  mb_host_set_before_quit
  mb_host_window_center
  mb_host_window_hide
  mb_host_window_show
  mb_host_window_set_frame
  mb_host_window_set_visible
  mb_host_window_set_hit_rects
)

MISSING=0
for sym in "${REQUIRED_SYMS[@]}"; do
  if printf '%s\n' "$NM_OUT" | grep " T ${sym}$" >/dev/null; then
    echo "  OK   $sym"
  else
    echo "  MISS $sym" >&2
    MISSING=1
  fi
done

if [ "$MISSING" -ne 0 ]; then
  echo "ERROR: Missing required Linux host symbols!" >&2
  exit 1
fi

if nm -u "$LIB" | grep -E '[[:space:]][Uw][[:space:]]+soup_' >/dev/null; then
  echo "ERROR: $LIB has direct undefined libsoup symbols (libsoup-3.0 must be loaded via dlopen)!" >&2
  nm -u "$LIB" | grep -E '[[:space:]][Uw][[:space:]]+soup_' >&2
  exit 1
fi
if awk '/^\[link\.linux\]/{in_sec=1; next} /^\[/{in_sec=0} in_sec && !/^[[:space:]]*#/ && /soup-3\.0/' packages/host/pion.toml | grep -q .; then
  echo "ERROR: packages/host/pion.toml [link.linux] must not link or require libsoup-3.0 directly!" >&2
  exit 1
fi
echo "  OK   no direct libsoup-3.0 link dependency in $LIB or packages/host/pion.toml"

ls -lh "$LIB"
echo "==> Linux EGL/GLES3 host archive check PASSED ($OBJS_LABEL)"

if [ "$REUSE_OK" -eq 1 ]; then
  echo "==> Running cached Linux native C tests in parallel"
else
  echo "==> Building & running Linux native C tests in parallel"
fi

pre_apt_reusable() {
  local name="$1"
  [ -n "$PRE_APT_DONE_DIR" ] && [ -f "$PRE_APT_DONE_DIR/$name.src" ] && [ -f "$PRE_APT_DONE_DIR/$name.ok" ] && [ -x "$PRE_APT_DONE_DIR/bin/$name" ] || return 1
  [ "$(cat "$PRE_APT_DONE_DIR/$name.cc_ver" 2>/dev/null || true)" = "$CURRENT_CC_VER" ] || return 1
  if [ "$REUSE_OK" -ne 1 ]; then
    cp -f "$PRE_APT_DONE_DIR/bin/$name" "$OUT_DIR/$name.pre.$$" && mv -f "$OUT_DIR/$name.pre.$$" "$OUT_DIR/$name" || return 1
  fi
}

groups_test() {
  SECONDS=0
  if pre_apt_reusable groups_test; then
    echo "==> Kept groups (groups.h) unit test (already passed during apt)"
    if [ -f "$PRE_APT_DONE_DIR/groups_test.log" ]; then
      cat "$PRE_APT_DONE_DIR/groups_test.log"
    fi
    return 0
  fi
  echo "==> Kept groups (groups.h) unit test"
  if [ "$REUSE_OK" -ne 1 ]; then
    cc_link "$CC" packages/host/native/groups_test.c "$OUT_DIR/groups_test" \
      -O1 -g -Wall -Wextra -fsanitize=address,undefined -fno-sanitize-recover=all \
      -Ipackages/host/native \
      -- -fsanitize=address,undefined -fno-sanitize-recover=all -lm
  fi
  run_t "$OUT_DIR/groups_test"
  echo "  [timing] groups_test: ${SECONDS}s"
}

raw_premul_test() {
  echo "==> MBRAWPRE (raw_premul.h) unit test"
  if [ "$REUSE_OK" -ne 1 ]; then
    cc_link "$CC" packages/host/tests/raw_premul_test.c "$OUT_DIR/raw_premul_test" \
      -O2 -Wall -Wextra -Werror -Ipackages/host/native -- -lm
  fi
  run_t "$OUT_DIR/raw_premul_test"
  echo "==> glass damage closure (glass_damage.h) unit test"
  if [ "$REUSE_OK" -ne 1 ]; then
    cc_link "$CC" packages/host/tests/glass_damage_test.c "$OUT_DIR/glass_damage_test" \
      -O2 -Wall -Wextra -Werror -Ipackages/host/native -- -lm
  fi
  run_t "$OUT_DIR/glass_damage_test"
  echo "==> EGL buffer age & partial update (egl_age.h) unit test"
  if [ "$REUSE_OK" -ne 1 ]; then
    cc_link "$CC" packages/host/tests/egl_age_test.c "$OUT_DIR/egl_age_test" \
      -std=c99 -O2 -Wall -Wextra -Werror -Ipackages/host/native --
  fi
  run_t "$OUT_DIR/egl_age_test"
  echo "==> hotkey parser & single-instance env (hotkey_parse.h / single_instance_env.h) unit test"
  if [ "$REUSE_OK" -ne 1 ]; then
    cc_link "$CC" packages/host/tests/hotkey_and_single_instance_test.c "$OUT_DIR/hotkey_and_single_instance_test" \
      -O2 -Wall -Wextra -Werror -Ipackages/host/native --
  fi
  run_t "$OUT_DIR/hotkey_and_single_instance_test"
  echo "==> where a secondary window opens across screens (window_place.h) unit test"
  if [ "$REUSE_OK" -ne 1 ]; then
    cc_link "$CC" packages/host/tests/window_place_test.c "$OUT_DIR/window_place_test" \
      -std=c99 -O2 -Wall -Wextra -Wcomment -Werror -Ipackages/host/native --
  fi
  run_t "$OUT_DIR/window_place_test"
  echo "==> microphone DSP (mic_dsp.h) unit test"
  if [ "$REUSE_OK" -ne 1 ]; then
    cc_link "$CC" packages/host/tests/mic_dsp_test.c "$OUT_DIR/mic_dsp_test" \
      -O2 -Wall -Wextra -Werror -Ipackages/host/native -- -lm
  fi
  run_t "$OUT_DIR/mic_dsp_test"
  echo "==> MIDI input core (midi_buf.h) and ALSA sequencer host (linux_midi.h) tests"
  if [ "$REUSE_OK" -ne 1 ]; then
    cc_link "$CC" packages/host/tests/midi_buf_test.c "$OUT_DIR/midi_buf_test" \
      -std=c99 -O2 -Wall -Wextra -Werror -Ipackages/host/native --
    cc_link "$CC" packages/host/tests/linux_midi_test.c "$OUT_DIR/linux_midi_test" \
      -O2 -Wall -Wextra -Werror -Ipackages/host/compat -Ipackages/host/native -- -ldl -lpthread
  fi
  run_t "$OUT_DIR/midi_buf_test"
  run_t "$OUT_DIR/linux_midi_test"
}

linux_env_test() {
  echo "==> display kept on (linux_keep_awake.h / linux_keep_awake_bus.h: the screen saver's Inhibit / UnInhibit) tests"
  if [ "$REUSE_OK" -ne 1 ]; then
    cc_link "$CC" packages/host/tests/linux_keep_awake_test.c "$OUT_DIR/linux_keep_awake_test" \
      -std=c99 -O2 -Wall -Wextra -Werror -Ipackages/host/native --
    # shellcheck disable=SC2046
    cc_link "$CC" packages/host/tests/linux_keep_awake_bus_test.c "$OUT_DIR/linux_keep_awake_bus_test" \
      -O2 -Wall -Wextra -Werror -Ipackages/host/native $(pkg-config --cflags gio-2.0) \
      -- $(pkg-config --libs gio-2.0)
  fi
  run_t "$OUT_DIR/linux_keep_awake_test"
  run_t "$OUT_DIR/linux_keep_awake_bus_test"
  echo "==> what a spawned program gets in a run on the software-rendering fallback (linux_spawn_env.h) test"
  if [ "$REUSE_OK" -ne 1 ]; then
    # shellcheck disable=SC2046
    cc_link "$CC" packages/host/tests/linux_spawn_env_test.c "$OUT_DIR/linux_spawn_env_test" \
      -O2 -Wall -Wextra -Werror -Ipackages/host/native $(pkg-config --cflags glib-2.0) \
      -- $(pkg-config --libs glib-2.0)
  fi
  run_t env -i "$OUT_DIR/linux_spawn_env_test"
  echo "==> the system's idle seconds (linux_idle.h: GNOME's idle monitor, the X screen saver extension) test"
  if [ "$REUSE_OK" -ne 1 ]; then
    # shellcheck disable=SC2046
    cc_link "$CC" packages/host/tests/linux_idle_test.c "$OUT_DIR/linux_idle_test" \
      -O2 -Wall -Wextra -Werror -Ipackages/host/native $(pkg-config --cflags gio-2.0) \
      -- $(pkg-config --libs gio-2.0) -ldl
  fi
  run_t "$OUT_DIR/linux_idle_test"
  echo "==> a keep's part file made exclusively (keep_stage.h: never over or through a file or link at its name) test"
  if [ "$REUSE_OK" -ne 1 ]; then
    cc_link "$CC" packages/host/tests/linux_keep_stage_test.c "$OUT_DIR/linux_keep_stage_test" \
      -std=c99 -O2 -Wall -Wextra -Werror -Ipackages/host/native --
  fi
  run_t "$OUT_DIR/linux_keep_stage_test"
  echo "==> hide to tray decisions shared by the Windows and Linux hosts (tray_hide.h) test"
  if [ "$REUSE_OK" -ne 1 ]; then
    cc_link "$CC" packages/host/tests/tray_hide_test.c "$OUT_DIR/tray_hide_test" \
      -std=c99 -O2 -Wall -Wextra -Werror -Ipackages/host/native --
  fi
  run_t "$OUT_DIR/tray_hide_test"
  echo "==> an embedded surface's non-activating and click-through flags, as the Mac and Windows hosts ask them (embed_flags.h) test"
  if [ "$REUSE_OK" -ne 1 ]; then
    cc_link "$CC" packages/host/tests/embed_flags_test.c "$OUT_DIR/embed_flags_test" \
      -std=c99 -O2 -Wall -Wextra -Wcomment -Werror -Ipackages/host/native --
  fi
  run_t "$OUT_DIR/embed_flags_test"
  echo "==> the Windows host before its first window is made (first_window.h) test"
  if [ "$REUSE_OK" -ne 1 ]; then
    cc_link "$CC" packages/host/tests/first_window_test.c "$OUT_DIR/first_window_test" \
      -std=c99 -O2 -Wall -Wextra -Werror -Ipackages/host/native --
  fi
  run_t "$OUT_DIR/first_window_test"
  echo "==> the person's languages as BCP-47 tags, as every host hands them on (locale_parse.h) test"
  if [ "$REUSE_OK" -ne 1 ]; then
    cc_link "$CC" packages/host/tests/locale_parse_test.c "$OUT_DIR/locale_parse_test" \
      -std=c99 -O2 -Wall -Wextra -Wcomment -Werror -Ipackages/host/native --
  fi
  run_t "$OUT_DIR/locale_parse_test"
  echo "==> a smooth scroll's phase: a touchpad's fingers and stop, another source's none (scroll_phase.h) test"
  if [ "$REUSE_OK" -ne 1 ]; then
    cc_link "$CC" packages/host/tests/scroll_phase_test.c "$OUT_DIR/scroll_phase_test" \
      -std=c99 -O2 -Wall -Wextra -Werror -Ipackages/host/native --
  fi
  run_t "$OUT_DIR/scroll_phase_test"
  echo "==> browser settings & zones (browser_settings.h / url_parts.h) unit test, as C and as C++ (Windows' host)"
  if [ "$REUSE_OK" -ne 1 ]; then
    cc_link "$CC" packages/host/tests/browser_settings_test.c "$OUT_DIR/browser_settings_test" \
      -O2 -Wall -Wextra -Werror -Wno-unused-function -Ipackages/host/native --
  fi
  run_t "$OUT_DIR/browser_settings_test"
  if command -v c++ >/dev/null 2>&1; then
    if [ "$REUSE_OK" -ne 1 ]; then
      cc_link c++ packages/host/tests/browser_settings_test.c "$OUT_DIR/browser_settings_test_cpp" \
        -x c++ -O2 -Wall -Wextra -Werror -Wno-unused-function -Ipackages/host/native --
    fi
    run_t "$OUT_DIR/browser_settings_test_cpp"
  fi
}

compat_int32_stride_test() {
  echo "==> compat 4-byte FixedArray[Int] FFI stride (pion_mb_compat.c) guard-page test"
  if [ "$REUSE_OK" -ne 1 ]; then
    $CC -O1 -ffunction-sections -fdata-sections -Ipackages/host/compat -Ipackages/host/native \
      -c packages/host/compat/pion_mb_compat.c -o "$OUT_DIR/compat_int32_stride_compat.o"
    cc_link "$CC" packages/host/tests/compat_int32_stride_test.c "$OUT_DIR/compat_int32_stride_test" \
      -O1 -Wall -Wextra -Werror -ffunction-sections -fdata-sections \
      -- "$OUT_DIR/compat_int32_stride_compat.o" -Wl,--gc-sections
  fi
  run_t "$OUT_DIR/compat_int32_stride_test"
  echo "==> Linux grab_page / player op 23 cancel (linux_views.c / linux_player.h) unit test"
  if [ "$REUSE_OK" -ne 1 ]; then
    # shellcheck disable=SC2046,SC2086
    cc_link "$CC" packages/host/tests/linux_grab_page_test.c "$OUT_DIR/linux_grab_page_test" \
      -O1 -g -Wall -Wextra -Werror -Wno-unused-function -Wno-unused-parameter \
      -fsanitize=address,undefined -fno-sanitize-recover=all \
      -Ipackages/host/compat -Ipackages/host/native $PKG_CFLAGS \
      -- -fsanitize=address,undefined -fno-sanitize-recover=all $(pkg-config --libs gtk4 gdk-pixbuf-2.0 epoxy) -lm
  fi
  if [ -n "$GRAB_READY_FILE" ] && [ ! -f "$GRAB_READY_FILE" ] && [ -x "$OUT_DIR/linux_grab_page_test" ]; then
    printf 'ready\n' > "${GRAB_READY_FILE}.tmp" && mv -f "${GRAB_READY_FILE}.tmp" "$GRAB_READY_FILE"
  fi
  run_t "$OUT_DIR/linux_grab_page_test"
  echo "==> Linux page_keys dedup & held-key repeat (linux_page_keys.h) unit test"
  if [ "$REUSE_OK" -ne 1 ]; then
    # shellcheck disable=SC2046,SC2086
    cc_link "$CC" packages/host/tests/linux_page_keys_test.c "$OUT_DIR/linux_page_keys_test" \
      -O1 -g -Wall -Wextra -Werror \
      -fsanitize=address,undefined -fno-sanitize-recover=all \
      -Ipackages/host/native \
      -- -fsanitize=address,undefined -fno-sanitize-recover=all
  fi
  run_t "$OUT_DIR/linux_page_keys_test"
  echo "==> Linux desktop zero-copy file pick (linux_app.c) unit test"
  if [ "$REUSE_OK" -ne 1 ]; then
    # shellcheck disable=SC2046,SC2086
    cc_link "$CC" packages/host/tests/linux_pick_test.c "$OUT_DIR/linux_pick_test" \
      -O1 -g -Wall -Wextra -Werror -Wno-unused-function -Wno-unused-parameter \
      -Ipackages/host/compat -Ipackages/host/native $PKG_CFLAGS \
      -- "$OBJ_DIR"/linux_*.o "$OBJ_DIR/wake_bridge.o" $(pkg-config --libs $PKG_LIBS) -lm -ldl -lpthread
  fi
  run_t "$OUT_DIR/linux_pick_test"
}

linux_frame_sni_test() {
  echo "==> Linux GTK4/X11 window_set_frame & SNI multi-monitor (linux_app.c / linux_life.h) test"
  if [ "$REUSE_OK" -ne 1 ]; then
    # shellcheck disable=SC2046,SC2086
    cc_link "$CC" packages/host/tests/linux_frame_sni_test.c "$OUT_DIR/linux_frame_sni_test" \
      -O1 -g -Wall -Wextra -Werror -Wno-unused-function -Wno-unused-parameter \
      -Ipackages/host/compat -Ipackages/host/native $PKG_CFLAGS \
      -- "$OBJ_DIR"/linux_*.o "$OBJ_DIR/wake_bridge.o" $(pkg-config --libs $PKG_LIBS) -lm -ldl -lpthread
  fi
  # Never replace a user's clipboard, even when DISPLAY is set.
  if command -v xvfb-run >/dev/null 2>&1; then
    run_t env GDK_BACKEND=x11 xvfb-run -a "$OUT_DIR/linux_frame_sni_test" --clipboard-files-only
  elif [ "${CI:-}" = "true" ]; then
    echo "ERROR: clipboard file tests need xvfb-run for an isolated clipboard" >&2
    exit 1
  else
    echo "  SKIP: clipboard file tests need xvfb-run for an isolated clipboard"
  fi
  if [ -n "${DISPLAY:-}" ]; then
    run_t env GDK_BACKEND=x11 "$OUT_DIR/linux_frame_sni_test"
  elif command -v xvfb-run >/dev/null 2>&1; then
    run_t env GDK_BACKEND=x11 xvfb-run -a -s "-screen 0 1600x1000x24" "$OUT_DIR/linux_frame_sni_test"
  else
    run_t "$OUT_DIR/linux_frame_sni_test"
  fi
}

linux_role_size_test() {
  echo "==> Window placement & secondary window sizes across runs"
  if [ "$REUSE_OK" -ne 1 ]; then
    cc_link "$CC" packages/host/tests/role_size_test.c "$OUT_DIR/role_size_test" \
      -std=c11 -Wall -Wextra -Werror -Ipackages/host/native --
    cc_link "$CC" packages/host/tests/linux_place_test.c "$OUT_DIR/linux_place_test" \
      -std=c11 -Wall -Wextra -Werror -Ipackages/host/native -- -lm
    # shellcheck disable=SC2046,SC2086
    cc_link "$CC" packages/host/tests/linux_role_size_test.c "$OUT_DIR/linux_role_size_test" \
      -O1 -g -Wall -Wextra -Werror -Wno-unused-parameter -Ipackages/host/compat -Ipackages/host/native $PKG_CFLAGS \
      -- "$LIB" $(pkg-config --libs $PKG_LIBS x11) -lm -ldl -lpthread
  fi
  run_t "$OUT_DIR/role_size_test"
  run_t "$OUT_DIR/linux_place_test"
  if command -v xvfb-run >/dev/null 2>&1; then
    run_t env LIBGL_ALWAYS_SOFTWARE=1 xvfb-run -n 199 -a -s "-screen 0 1600x1000x24" \
      bash packages/host/tests/linux_role_size_test.sh "$OUT_DIR/linux_role_size_test"
  else
    echo "  SKIP: linux_role_size_test needs a private X server (xvfb-run)"
  fi
}

linux_away_test() {
  echo "==> Linux no window on the screen: outside wakes build an unpresented frame (linux_app.c away_frame) test"
  if [ "$REUSE_OK" -ne 1 ]; then
    # shellcheck disable=SC2046,SC2086
    cc_link "$CC" packages/host/tests/linux_away_test.c "$OUT_DIR/linux_away_test" \
      -O1 -g -Wall -Wextra -Werror -Wno-unused-function -Wno-unused-parameter \
      -I"$gpu" -Ipackages/host/compat -Ipackages/host/native $PKG_CFLAGS \
      -- "$TEST_OBJ_DIR/pion_gpu.o" "$TEST_OBJ_DIR/pion_gpu_gles3.o" "$OBJ_DIR"/linux_*.o "$OBJ_DIR/wake_bridge.o" $(pkg-config --libs $PKG_LIBS) -lm -ldl -lpthread
  fi
  run_t env -u EGL_PLATFORM INVAR_OFFSCREEN_GPU3D=1 LIBGL_ALWAYS_SOFTWARE=1 "$OUT_DIR/linux_away_test"
  if command -v xvfb-run >/dev/null 2>&1; then
    run_t env -u EGL_PLATFORM INVAR_GTK_GPU3D=1 GDK_BACKEND=x11 GSK_RENDERER=ngl GDK_DISABLE=glx \
      LIBGL_ALWAYS_SOFTWARE=1 xvfb-run -a "$OUT_DIR/linux_away_test"
  fi
  if [ -n "${DISPLAY:-}" ]; then
    run_t env GDK_BACKEND=x11 LIBGL_ALWAYS_SOFTWARE=1 "$OUT_DIR/linux_away_test"
  elif command -v xvfb-run >/dev/null 2>&1; then
    run_t env GDK_BACKEND=x11 LIBGL_ALWAYS_SOFTWARE=1 xvfb-run -a -s "-screen 0 1600x1000x24" "$OUT_DIR/linux_away_test"
  else
    run_t "$OUT_DIR/linux_away_test"
  fi
  echo "==> Linux deferred quit (mb_host_set_before_quit) test"
  if [ "$REUSE_OK" -ne 1 ]; then
    # shellcheck disable=SC2046,SC2086
    cc_link "$CC" packages/host/tests/linux_before_quit_test.c "$OUT_DIR/linux_before_quit_test" \
      -O1 -g -Wall -Wextra -Werror -Wno-unused-function -Wno-unused-parameter \
      -Ipackages/host/compat -Ipackages/host/native $PKG_CFLAGS \
      -- "$OBJ_DIR"/linux_*.o "$OBJ_DIR/wake_bridge.o" $(pkg-config --libs $PKG_LIBS) -lm -ldl -lpthread
  fi
  if [ "$BUILD_ONLY" = "1" ]; then
    run_t "$OUT_DIR/linux_before_quit_test"
  else
    lbq_out="$(run_t "$OUT_DIR/linux_before_quit_test")"
    printf '%s\n' "$lbq_out"
    if ! printf '%s\n' "$lbq_out" | grep -Fxq "linux_before_quit_test: OK"; then
      echo "ERROR: linux_before_quit_test exited 0 without printing 'linux_before_quit_test: OK'" >&2
      exit 1
    fi
  fi
  echo "==> Linux thread rusage (mb_host_thread_rusage / mb_host_thread_rusage_n) cap=3/cap=4 test"
  if [ "$REUSE_OK" -ne 1 ]; then
    # shellcheck disable=SC2046,SC2086
    cc_link "$CC" packages/host/tests/linux_rusage_test.c "$OUT_DIR/linux_rusage_test" \
      -O1 -g -Wall -Wextra -Werror -Wno-unused-function -Wno-unused-parameter \
      -Ipackages/host/compat -Ipackages/host/native $PKG_CFLAGS \
      -- "$OBJ_DIR"/linux_*.o "$OBJ_DIR/wake_bridge.o" $(pkg-config --libs $PKG_LIBS) -lm -ldl -lpthread
  fi
  run_t "$OUT_DIR/linux_rusage_test"
  echo "==> Linux windows sharing an offscreen layer, written while another's frame is held (linux_render.c RenderWin) test"
  if [ "$REUSE_OK" -ne 1 ]; then
    # shellcheck disable=SC2046,SC2086
    cc_link "$CC" packages/host/tests/linux_windows_layer_test.c "$OUT_DIR/linux_windows_layer_test" \
      -O1 -g -Wall -Wextra -Werror -Wno-unused-function -Wno-unused-parameter \
      -Ipackages/host/compat -Ipackages/host/native $PKG_CFLAGS \
      -- "$OBJ_DIR"/linux_*.o "$OBJ_DIR/wake_bridge.o" $(pkg-config --libs $PKG_LIBS) -lm -ldl -lpthread
  fi
  run_t env LIBGL_ALWAYS_SOFTWARE=1 GALLIUM_DRIVER=llvmpipe "$OUT_DIR/linux_windows_layer_test"
  echo "==> Linux standing words, a glyph refused by the atlas queue: drawn whole again by the host's own frame (linux_text.c put_refused) test"
  if [ "$REUSE_OK" -ne 1 ]; then
    # shellcheck disable=SC2046,SC2086
    cc_link "$CC" packages/host/tests/linux_glyph_heal_test.c "$OUT_DIR/linux_glyph_heal_test" \
      -O1 -g -Wall -Wextra -Werror -Wno-unused-function -Wno-unused-parameter \
      -Ipackages/host/compat -Ipackages/host/native $PKG_CFLAGS \
      -- "$OBJ_DIR"/linux_*.o "$OBJ_DIR/wake_bridge.o" \
      -Wl,--wrap=mb_atlas_put -Wl,--wrap=mb_atlas_can_put -Wl,--wrap=mb_host_request_frame \
      $(pkg-config --libs $PKG_LIBS) -lm -ldl -lpthread
  fi
  if [ -n "${DISPLAY:-}" ]; then
    run_t env GDK_BACKEND=x11 LIBGL_ALWAYS_SOFTWARE=1 "$OUT_DIR/linux_glyph_heal_test"
  elif command -v xvfb-run >/dev/null 2>&1; then
    run_t env GDK_BACKEND=x11 LIBGL_ALWAYS_SOFTWARE=1 xvfb-run -a -s "-screen 0 1600x1000x24" "$OUT_DIR/linux_glyph_heal_test"
  else
    run_t "$OUT_DIR/linux_glyph_heal_test"
  fi
  echo "==> Linux a window's frame out of GPU memory: that window alone drawn again (linux_app.c linux_gpu_errors) test"
  if [ "$REUSE_OK" -ne 1 ]; then
    # shellcheck disable=SC2046,SC2086
    cc_link "$CC" packages/host/tests/linux_gpu_retry_test.c "$OUT_DIR/linux_gpu_retry_test" \
      -O1 -g -Wall -Wextra -Werror -Wno-unused-function -Wno-unused-parameter \
      -Ipackages/host/compat -Ipackages/host/native $PKG_CFLAGS \
      -- "$OBJ_DIR"/linux_*.o "$OBJ_DIR/wake_bridge.o" \
      -Wl,--wrap=mb_render_take_gpu_error -Wl,--wrap=g_timeout_add \
      $(pkg-config --libs $PKG_LIBS) -lm -ldl -lpthread
  fi
  if [ -n "${DISPLAY:-}" ]; then
    run_t env GDK_BACKEND=x11 LIBGL_ALWAYS_SOFTWARE=1 "$OUT_DIR/linux_gpu_retry_test"
  elif command -v xvfb-run >/dev/null 2>&1; then
    run_t env GDK_BACKEND=x11 LIBGL_ALWAYS_SOFTWARE=1 xvfb-run -a -s "-screen 0 1600x1000x24" "$OUT_DIR/linux_gpu_retry_test"
  else
    run_t "$OUT_DIR/linux_gpu_retry_test"
  fi
  echo "==> Linux GTK4/Wayland zwlr_layer_shell_v1 overlay positioning (linux_wayland_layer.h) E2E test"
  if [ "$REUSE_OK" -ne 1 ]; then
    # shellcheck disable=SC2046,SC2086
    cc_link "$CC" packages/host/tests/linux_wayland_layer_test.c "$OUT_DIR/linux_wayland_layer_test" \
      -O1 -g -Wall -Wextra -Werror -Wno-unused-function -Wno-unused-parameter \
      -Ipackages/host/compat -Ipackages/host/native $PKG_CFLAGS $(pkg-config --cflags wayland-server) \
      -- "$OBJ_DIR"/linux_*.o "$OBJ_DIR/wake_bridge.o" $(pkg-config --libs $PKG_LIBS wayland-server) -lm -ldl -lpthread
  fi
  run_t "$OUT_DIR/linux_wayland_layer_test"
}

linux_single_instance_test() {
  SECONDS=0
  echo "==> Linux single-instance D-Bus lifecycle (linux_life.h) E2E test"
  if [ "$REUSE_OK" -ne 1 ]; then
    # shellcheck disable=SC2046
    cc_link "$CC" packages/host/tests/linux_single_instance_test.c "$OUT_DIR/linux_single_instance_test" \
      -D_GNU_SOURCE -O2 -Wall -Wextra -Werror -Wno-unused-function \
      -Ipackages/host/compat -Ipackages/host/native $(pkg-config --cflags gtk4) \
      -- $(pkg-config --libs gtk4) -lm -ldl
  fi
  if ! command -v dbus-run-session >/dev/null 2>&1; then
    if [ "${CI:-}" = "true" ] || [ "${INVAR_REQUIRE_DBUS:-0}" = "1" ]; then
      echo "ERROR: dbus-run-session not found in CI / INVAR_REQUIRE_DBUS=1" >&2
      exit 1
    fi
    echo "  SKIP: dbus-run-session not found on this machine"
  elif [ -n "${DISPLAY:-}" ] || [ -n "${WAYLAND_DISPLAY:-}" ]; then
    run_t env -u INVAR_APP_ID -u INVAR_NO_SINGLE_INSTANCE -u INVAR_SINGLE_INSTANCE -u INVAR_WINDOW \
      dbus-run-session -- "$OUT_DIR/linux_single_instance_test"
  elif command -v xvfb-run >/dev/null 2>&1; then
    run_t env -u INVAR_APP_ID -u INVAR_NO_SINGLE_INSTANCE -u INVAR_SINGLE_INSTANCE -u INVAR_WINDOW \
      xvfb-run -a dbus-run-session -- "$OUT_DIR/linux_single_instance_test"
  elif [ "${CI:-}" = "true" ] || [ "${INVAR_REQUIRE_DBUS:-0}" = "1" ]; then
    echo "ERROR: no DISPLAY/WAYLAND_DISPLAY and xvfb-run not found in CI / INVAR_REQUIRE_DBUS=1" >&2
    exit 1
  else
    echo "  SKIP: no DISPLAY/WAYLAND_DISPLAY and xvfb-run not found on this machine"
  fi
  echo "  [timing] linux_single_instance_test: ${SECONDS}s"
}

app_calls_post_utf8_test() {
  echo "==> Pure-UTF-8 app_calls & post (app_calls_api.h / post.h) unit test"
  printf '#include "app_calls_api.h"\n#include "post_api.h"\nint invar_hdr_ok(void) { return 0; }\n' \
    | $CC -x c -std=c99 -Wall -Wextra -Werror -Ipackages/host/native -fsyntax-only -
  if [ "$REUSE_OK" -ne 1 ]; then
    cc_link "$CC" packages/host/tests/app_calls_post_utf8_test.c "$OUT_DIR/app_calls_post_utf8_test" \
      -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all \
      -Ipackages/host/compat -Ipackages/host/native \
      -- -fsanitize=address,undefined -fno-sanitize-recover=all -pthread
  fi
  run_t "$OUT_DIR/app_calls_post_utf8_test"
}

linux_text_test() {
  echo "==> Linux text (linux_text.c) faces 1..31, per-face ligatures, atlas lost, halo cover put and glyph picture, async local font info"
  if [ "$REUSE_OK" -ne 1 ]; then
    # shellcheck disable=SC2046
    cc_link "$CC" packages/host/tests/linux_text_test.c "$OUT_DIR/linux_text_test" \
      -O1 -g -Wall -Wno-unused-function -fsanitize=address,undefined -fno-sanitize-recover=all \
      -Ipackages/host/compat -Ipackages/host/native $(pkg-config --cflags pangocairo pangoft2 fontconfig) \
      -- -fsanitize=address,undefined -fno-sanitize-recover=all $(pkg-config --libs pangocairo pangoft2 fontconfig) -lm -pthread
  fi
  run_t env ASAN_OPTIONS=detect_leaks=0 "$OUT_DIR/linux_text_test"
}

linux_image_test() {
  echo "==> Linux images (linux_image.c): small MBRAWPRE ready at once, bigger ones on the pool, textures on llvmpipe"
  if [ "$REUSE_OK" -ne 1 ]; then
    # shellcheck disable=SC2046
    cc_link "$CC" packages/host/tests/linux_image_test.c "$OUT_DIR/linux_image_test" \
      -O1 -g -Wall -Wno-unused-function -fsanitize=address,undefined -fno-sanitize-recover=all \
      -Ipackages/host/compat -Ipackages/host/native $(pkg-config --cflags gdk-pixbuf-2.0 cairo pangocairo epoxy gio-2.0) \
      -- -fsanitize=address,undefined -fno-sanitize-recover=all $(pkg-config --libs gdk-pixbuf-2.0 cairo pangocairo epoxy gio-2.0) \
      -ldl -lm -pthread
  fi
  run_t env ASAN_OPTIONS=detect_leaks=0 LIBGL_ALWAYS_SOFTWARE=1 GALLIUM_DRIVER=llvmpipe LP_NUM_THREADS=1 \
    "$OUT_DIR/linux_image_test"
}

pace_launch_test() {
  SECONDS=0
  local gpu3d_pre_apt_ok=0
  if pre_apt_reusable gpu3d_exec_test; then
    gpu3d_pre_apt_ok=1
  fi
  echo "==> Linux launch (linux_launch.h), updater (linux_update.h), delta applier (update_delta.h), stream pacing (stream_pace.h) frame pacing (frame_pace.h), frame lateness (frame_late.h) and each window's wake (wake_slots.h) unit tests"
  if [ "$REUSE_OK" -ne 1 ]; then
    cc_link "$CC" packages/host/tests/linux_launch_test.c "$OUT_DIR/linux_launch_test" \
      -O2 -Wall -Wextra -Werror -std=c11 -Ipackages/host/native --
    # shellcheck disable=SC2046
    cc_link "$CC" packages/host/tests/linux_updater_test.c "$OUT_DIR/linux_updater_test" \
      -D_GNU_SOURCE -O2 -Wall -Wextra -Werror -Wno-unused-function -Ipackages/host/compat -Ipackages/host/native \
      $(pkg-config --cflags glib-2.0 gio-2.0 gobject-2.0 zlib) \
      -- $(pkg-config --libs glib-2.0 gio-2.0 gobject-2.0 zlib) -ldl
    cc_link "$CC" packages/host/tests/update_delta_test.c "$OUT_DIR/update_delta_test" \
      -O2 -Wall -Wextra -Werror -std=c99 -Ipackages/host/native --
    cc_link "$CC" packages/host/tests/stream_pace_test.c "$OUT_DIR/stream_pace_test" \
      -O2 -Wall -Wextra -Werror -std=c11 -Ipackages/host/native -- -lm
    # shellcheck disable=SC2046
    cc_link "$CC" packages/host/tests/linux_stream_test.c "$OUT_DIR/linux_stream_test" \
      -O2 -Wall -Wextra -Werror -Wno-unused-function -Wno-unused-parameter \
      -Ipackages/host/compat -Ipackages/host/native \
      $(pkg-config --cflags gdk-pixbuf-2.0 glib-2.0 gobject-2.0 epoxy) \
      -- $(pkg-config --libs gdk-pixbuf-2.0 glib-2.0 gobject-2.0 epoxy) -ldl -lm -lpthread
    cc_link "$CC" packages/host/tests/frame_pace_test.c "$OUT_DIR/frame_pace_test" \
      -O2 -Wall -Wextra -Werror -Ipackages/host/native -- -lm
    cc_link "$CC" packages/host/tests/frame_late_test.c "$OUT_DIR/frame_late_test" \
      -O2 -Wall -Wextra -Werror -std=c11 -Ipackages/host/native -- -lm
    cc_link "$CC" packages/host/tests/gpu_tier_test.c "$OUT_DIR/gpu_tier_test" \
      -O2 -Wall -Wextra -Werror -std=c11 -Ipackages/host/native --
    cc_link "$CC" packages/host/tests/layer_op_queue_test.c "$OUT_DIR/layer_op_queue_test" \
      -O2 -Wall -Wextra -Werror -std=c11 -fsanitize=address,undefined -fno-sanitize-recover=undefined \
      -Ipackages/host/native -- -fsanitize=address,undefined
    cc_link "$CC" packages/host/tests/wake_slots_test.c "$OUT_DIR/wake_slots_test" \
      -O2 -Wall -Wextra -Werror -std=c11 -Ipackages/host/native -- -lm
    if [ "$gpu3d_pre_apt_ok" -ne 1 ]; then
      cc_link "$CC" packages/host/tests/gpu3d_exec_test.c "$OUT_DIR/gpu3d_exec_test" \
        -O2 -Wall -Wextra -Werror -std=c11 -fsanitize=address,undefined -fno-sanitize-recover=undefined \
        -Ipackages/host/native -- -fsanitize=address,undefined -lm
    fi
  fi
  if command -v readelf >/dev/null 2>&1 && readelf -d "$OUT_DIR/linux_updater_test" | grep -q 'libsoup'; then
    echo "ERROR: linux_updater_test unexpectedly has DT_NEEDED on libsoup!" >&2
    readelf -d "$OUT_DIR/linux_updater_test" | grep 'NEEDED' >&2
    exit 1
  fi
  if command -v readelf >/dev/null 2>&1 && readelf -d "$OUT_DIR/linux_stream_test" | grep -q 'libgstreamer'; then
    echo "ERROR: linux_stream_test unexpectedly has DT_NEEDED on libgstreamer!" >&2
    readelf -d "$OUT_DIR/linux_stream_test" | grep 'NEEDED' >&2
    exit 1
  fi
  if pkg-config --exists libsoup-3.0 2>/dev/null; then
    $CC -x c -std=c11 -Wall -Wextra -Werror -Werror=incompatible-pointer-types -Wno-unused-function \
      -Ipackages/host/native $(pkg-config --cflags glib-2.0 gio-2.0 libsoup-3.0) -fsyntax-only - << 'EOF'
#include <libsoup/soup.h>
#include "linux_soup.h"
_Static_assert(sizeof(MbSoupMessageHeadersIter) == sizeof(SoupMessageHeadersIter), "iter size mismatch");
_Static_assert(_Alignof(MbSoupMessageHeadersIter) == _Alignof(SoupMessageHeadersIter), "iter align mismatch");
_Static_assert(sizeof(MbSoupMessageHeadersType) == sizeof(SoupMessageHeadersType), "headers type size mismatch");
_Static_assert(sizeof(guint) == sizeof(SoupStatus), "status size mismatch");
_Static_assert((int)MB_SOUP_HEADERS_REQUEST == (int)SOUP_MESSAGE_HEADERS_REQUEST, "REQUEST enum mismatch");
_Static_assert((int)MB_SOUP_HEADERS_RESPONSE == (int)SOUP_MESSAGE_HEADERS_RESPONSE, "RESPONSE enum mismatch");
_Static_assert((int)MB_SOUP_HEADERS_MULTIPART == (int)SOUP_MESSAGE_HEADERS_MULTIPART, "MULTIPART enum mismatch");
_Static_assert((int)MB_SOUP_STATUS_OK == (int)SOUP_STATUS_OK, "STATUS_OK mismatch");
_Static_assert(sizeof(MbSoupSameSitePolicy) == sizeof(SoupSameSitePolicy), "same-site size mismatch");
_Static_assert((int)MB_SOUP_SAME_SITE_NONE == (int)SOUP_SAME_SITE_POLICY_NONE, "SAME_SITE_NONE mismatch");
_Static_assert((int)MB_SOUP_SAME_SITE_LAX == (int)SOUP_SAME_SITE_POLICY_LAX, "SAME_SITE_LAX mismatch");
_Static_assert((int)MB_SOUP_SAME_SITE_STRICT == (int)SOUP_SAME_SITE_POLICY_STRICT, "SAME_SITE_STRICT mismatch");
void invar_soup_abi_check(void) {
  MbSoupApi a;
  a.soup_session_new = soup_session_new;
  a.soup_session_set_timeout = soup_session_set_timeout;
  a.soup_session_send = soup_session_send;
  a.soup_session_send_and_read = soup_session_send_and_read;
  a.soup_message_new = soup_message_new;
  a.soup_message_get_request_headers = soup_message_get_request_headers;
  a.soup_message_headers_unref = soup_message_headers_unref;
  a.soup_message_headers_append = soup_message_headers_append;
  a.soup_message_headers_set_range = soup_message_headers_set_range;
  a.soup_cookie_new = soup_cookie_new;
  a.soup_cookie_set_secure = soup_cookie_set_secure;
  a.soup_cookie_set_http_only = soup_cookie_set_http_only;
  a.soup_cookie_set_expires = soup_cookie_set_expires;
  a.soup_cookie_get_name = soup_cookie_get_name;
  a.soup_cookie_get_domain = soup_cookie_get_domain;
  a.soup_cookie_get_path = soup_cookie_get_path;
  a.soup_cookie_get_expires = soup_cookie_get_expires;
  a.soup_cookie_get_secure = soup_cookie_get_secure;
  a.soup_cookie_get_http_only = soup_cookie_get_http_only;
  a.soup_cookie_free = soup_cookie_free;
  SoupStatus (*fn_status)(SoupMessage *) = soup_message_get_status;
  SoupMessageHeaders *(*fn_hdrs_new)(SoupMessageHeadersType) = soup_message_headers_new;
  void (*fn_iter_init)(SoupMessageHeadersIter *, SoupMessageHeaders *) = soup_message_headers_iter_init;
  gboolean (*fn_iter_next)(SoupMessageHeadersIter *, const char **, const char **) = soup_message_headers_iter_next;
  void (*fn_same_site)(SoupCookie *, SoupSameSitePolicy) = soup_cookie_set_same_site_policy;
  SoupSameSitePolicy (*fn_get_same_site)(SoupCookie *) = soup_cookie_get_same_site_policy;
  (void)a; (void)fn_status; (void)fn_hdrs_new; (void)fn_iter_init; (void)fn_iter_next; (void)fn_same_site; (void)fn_get_same_site;
}
EOF
  fi
  run_t "$OUT_DIR/linux_launch_test"
  LDCONFIG_BIN="$(command -v ldconfig || command -v /sbin/ldconfig || command -v /usr/sbin/ldconfig || true)"
  if ( [ -n "$LDCONFIG_BIN" ] && "$LDCONFIG_BIN" -p 2>/dev/null | grep -q 'libsoup-3\.0\.so\.0' ) || pkg-config --exists libsoup-3.0 2>/dev/null; then
    run_t env INVAR_REQUIRE_LIBSOUP=1 "$OUT_DIR/linux_updater_test"
  else
    run_t "$OUT_DIR/linux_updater_test"
  fi
  run_t "$OUT_DIR/update_delta_test"
  run_t "$OUT_DIR/stream_pace_test"
  run_t "$OUT_DIR/linux_stream_test"
  run_t "$OUT_DIR/frame_pace_test"
  run_t "$OUT_DIR/frame_late_test"
  run_t "$OUT_DIR/gpu_tier_test"
  run_t "$OUT_DIR/layer_op_queue_test"
  run_t "$OUT_DIR/wake_slots_test"
  if [ "$gpu3d_pre_apt_ok" -eq 1 ]; then
    echo "  OK   gpu3d_exec_test (already passed during apt)"
    if [ -f "$PRE_APT_DONE_DIR/gpu3d_exec_test.log" ]; then
      cat "$PRE_APT_DONE_DIR/gpu3d_exec_test.log"
    fi
  else
    run_t "$OUT_DIR/gpu3d_exec_test"
  fi
  echo "  [timing] pace_launch_updater_tests: ${SECONDS}s"
}

# Start the long window test first. Keep each compile/link/run sequence in one
# subshell so a failed command stops that group and the others still report.
C_TEST_FAIL=0
TEST_LOGS=()
declare -A TEST_PIDS=()
wait_test() {
  local pid="" rc=0
  if (( BASH_VERSINFO[0] > 5 || (BASH_VERSINFO[0] == 5 && BASH_VERSINFO[1] >= 1) )); then
    wait -n -p pid "${!TEST_PIDS[@]}" || rc=$?
  fi
  # Older bash, or all remaining jobs already finished before wait -n.
  if [ -z "${pid:-}" ]; then
    for pid in "${!TEST_PIDS[@]}"; do break; done
    rc=0
    wait "$pid" || rc=$?
  fi
  unset "TEST_PIDS[$pid]"
  [ "$rc" -eq 0 ] || C_TEST_FAIL=1
}

for group in linux_role_size_test linux_frame_sni_test linux_away_test pace_launch_test \
    linux_single_instance_test compat_int32_stride_test linux_env_test raw_premul_test \
    groups_test app_calls_post_utf8_test linux_text_test linux_image_test; do
  if [ "${INVAR_LINUX_CC_JOBS:-0}" -gt 0 ] && [ "${#TEST_PIDS[@]}" -ge "$INVAR_LINUX_CC_JOBS" ]; then
    wait_test
  fi
  log="$TEST_LOG_DIR/$group.log"
  TEST_LOGS+=("$log")
  "$group" > "$log" 2>&1 &
  TEST_PIDS[$!]=$group
done
while [ "${#TEST_PIDS[@]}" -gt 0 ]; do wait_test; done
# Every other program is built and passed: once gles_render_test is linked too, the build is whole and may be saved,
# whether or not this run lives to see gles_render_test's end (it is the last to end by far).
if [ "$C_TEST_FAIL" -eq 0 ] && [ "$REUSE_OK" -ne 1 ] && [ "$SKIP_GLES" != "1" ]; then
  while [ ! -f "$GLES_BUILT" ] && kill -0 "$PID_GLES" 2>/dev/null; do sleep 0.1; done
  if [ -f "$GLES_BUILT" ]; then
    rm -rf "$TEST_OBJ_DIR" "$GLES_BUILT"
    printf '%s\n' "$CURRENT_META" > "$CACHE_META.tmp"
    mv -f "$CACHE_META.tmp" "$CACHE_META"
    printf 'ok\n' > "$BUILD_OK.tmp"
    mv -f "$BUILD_OK.tmp" "$BUILD_OK"
    echo "  [timing] every program built, all but gles_render_test passed: ${SECONDS}s"
  fi
fi
wait "$PID_GLES" || C_TEST_FAIL=1
GLES_WAITED=1
cat "${TEST_LOGS[@]}" "$TEST_LOG_DIR/gles_render_test.log"


PARITY_FAIL=0
if [ -n "$PID_PARITY" ]; then
  wait "$PID_PARITY" || PARITY_FAIL=1
  PARITY_WAITED=1
  cat "$TEST_LOG_DIR/damage_parity.log"
fi
JUDGE_FAIL=0
if [ -n "$PID_JUDGE" ]; then
  wait "$PID_JUDGE" || JUDGE_FAIL=1
  JUDGE_WAITED=1
  cat "$TEST_LOG_DIR/damage_judge.log"
fi

if [ "$C_TEST_FAIL" -ne 0 ]; then
  echo "ERROR: One or more Linux native C unit tests failed!" >&2
  exit 1
fi
if [ "$PARITY_FAIL" -ne 0 ]; then
  echo "ERROR: packages/damage/parity test failed!" >&2
  exit 1
fi
if [ "$JUDGE_FAIL" -ne 0 ]; then
  echo "ERROR: packages/damage/judge test failed!" >&2
  exit 1
fi

if [ -n "$PIONC" ]; then
  if [ "$SKIP_WS_PION_TESTS" != "1" ]; then
    echo "==> Running $PIONC check packages/host"
    "$PIONC" check packages/host
    echo "==> Running $PIONC test --package host packages/host (Mesa llvmpipe)"
    LIBGL_ALWAYS_SOFTWARE=1 GALLIUM_DRIVER=llvmpipe LP_NUM_THREADS="${LP_NUM_THREADS:-1}" "$PIONC" test --package host packages/host
    echo "==> Running $PIONC check packages/film"
    "$PIONC" check packages/film
    echo "==> Running $PIONC test --package film packages/film (Mesa llvmpipe)"
    LIBGL_ALWAYS_SOFTWARE=1 GALLIUM_DRIVER=llvmpipe LP_NUM_THREADS="${LP_NUM_THREADS:-1}" "$PIONC" test --package film packages/film
  else
    echo "==> Skipping workspace host/film pion check+test (covered by workspace invar check/test under llvmpipe)"
  fi
fi
