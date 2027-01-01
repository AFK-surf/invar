// Direct3D 11 renderer: one instanced quad per scene instance, the Metal/GLES
// shader in HLSL, made a pixel shader for each kind it draws most (kind_ps).
// Without a usable GPU (CI) the device is WARP.
// The canvas is a composition swap chain with alpha in a DirectComposition
// tree, over a visual the native views (win_views.cpp) go in: they show through
// the holes the app paints (kind 9, taken out destination-out by their cover), as
// on the other hosts. Where DirectComposition cannot be had, the swap chain is
// the window's own and there are no native views.
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <objbase.h>
#include <d3d11.h>
#include <d3d11_1.h>
#include <dxgi1_3.h>
#include <dcomp.h>
#include <dwmapi.h>
#include <d3dcompiler.h>
#include <wincodec.h>
#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <new>
#include "win_chain_wait.h"
#include "win_panel_clip.h"
#include "win_render.h"
#include "frame_pace.h"
#include "frame_snap_ids.h"
#include "win_flight.h"
#ifdef MB_NO_MOONBIT_H
extern "C" size_t invar_test_array_length(const void *p);
#ifndef Moonbit_array_length
#define Moonbit_array_length(x) invar_test_array_length(x)
#endif
#endif
#include "corner_sl.h"
#include "win_d3d_core.h"
#include "win_d3d_passes.h"
#include "win_d3d_custom.h"
#include "win_d3d_mesh.h"
// the groups of instances the host keeps, drawn out as a frame is taken (submit)
#include "groups.h"
// Exposes only ud_inflate() in this TU (do not expect full ud_apply later in the same TU).
#define UD_INFLATE_ONLY
#include "update_delta.h"
#include "atlas_pages.h"
#include "win_embed_sched.h"
#include "win_shared_tex.h"
#include "gpu3d_exec.h"
#include "win_gpu3d_jobs.h"

#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "d3dcompiler.lib")
#pragma comment(lib, "dcomp.lib")
#pragma comment(lib, "dwmapi.lib")
#pragma comment(lib, "gdi32.lib")
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "windowscodecs.lib")
#pragma comment(lib, "ole32.lib")

int mb_atlas_size = 4096;
static int video_support = 1;
// the glyphs' atlas: a texture array of pages mb_atlas_size square (atlas_pages.h), as many as atlas_pages_n
static ID3D11Texture2D *atlas;
static int atlas_pages_n = 1;
// Only page zero can be smaller than the logical page stride. With multiple pages the
// shader uses the same reciprocal for the page number and the texel coordinates.
static int atlas_side;
static int atlas_initial_side(void) { return mb_atlas_size < 1024 ? mb_atlas_size : 1024; }
// glyphs put in the atlas and not yet in its texture (mb_atlas_upload, atlas_flush)
struct AtlasPut {
  int page, x, y, w, h;
  size_t off;
};
static AtlasPut *atlas_puts;
static int atlas_puts_n, atlas_puts_cap;
static uint8_t *atlas_px_buf;
static size_t atlas_px_len, atlas_px_cap;
static const size_t atlas_batch_bytes = 4u << 20;
static uint8_t *atlas_row_buf;
static size_t atlas_row_cap;

static int valid_atlas_size(int size) {
  return size >= 512 && size <= 4096 && (size & (size - 1)) == 0;
}

enum {
  WARM_IDLE = 0,
  WARM_RUNNING = 1,
  WARM_READY = 2,
  WARM_CONSUMED = 3,
  WARM_SHUTDOWN = 4,
  WARM_FAILED = 5,
  WARM_DISCARDING = 6,
};
static SRWLOCK warm_lock = SRWLOCK_INIT;
static CONDITION_VARIABLE warm_cv = CONDITION_VARIABLE_INIT;
static int warm_state = WARM_IDLE;

static INIT_ONCE render_knobs_once = INIT_ONCE_STATIC_INIT;
static BOOL CALLBACK init_render_knobs_once_cb(PINIT_ONCE, PVOID, PVOID *) {
  const wchar_t *a = mb_win_env(L"INVAR_ATLAS_SIZE");
  if (a && *a) {
    int sz = (int)wcstol(a, NULL, 10);
    if (valid_atlas_size(sz)) mb_atlas_size = sz;
  }
  const wchar_t *nv = mb_win_env(L"INVAR_NO_VIDEO");
  if (nv && *nv && *nv != L'0') video_support = 0;
  return TRUE;
}
static void init_render_knobs(void) {
  InitOnceExecuteOnce(&render_knobs_once, init_render_knobs_once_cb, NULL, NULL);
}

extern "C" void mb_render_set_atlas_size(int size) {
  if (!valid_atlas_size(size)) return;
  AcquireSRWLockExclusive(&warm_lock);
  if (warm_state == WARM_IDLE && !atlas) mb_atlas_size = size;
  ReleaseSRWLockExclusive(&warm_lock);
}

extern "C" void mb_render_set_video_support(int on) {
  AcquireSRWLockExclusive(&warm_lock);
  if (warm_state == WARM_IDLE) video_support = on != 0;
  ReleaseSRWLockExclusive(&warm_lock);
}

// Windows text tuning (win_text.cpp mb_host_set_win_text_tuning): the shader's cbuffer U text_tuning, 1 on and 0 off.
static float text_tuning;
extern "C" void mb_host_render_dirty(double x, double y, double w, double h);
extern "C" void mb_render_set_win_text_tuning(int on) {
  float v = on ? 1.0f : 0.0f;
  if (v == text_tuning) return;
  text_tuning = v;
  mb_host_render_dirty(0, 0, -1, -1);
}

static ID3D11Device *dev;
static ID3D11DeviceContext *ctx;
static SRWLOCK dev_lock = SRWLOCK_INIT;
static volatile LONG64 g_device_gen = 0;
static volatile LONG dev_dying = 0;
static volatile LONG dev_published = 0;

static void win_device_publish(void) {
  AcquireSRWLockExclusive(&dev_lock);
  if (dev && ctx && !InterlockedCompareExchange(&dev_dying, 0, 0)) {
    InterlockedIncrement64(&g_device_gen);
    InterlockedExchange(&dev_published, 1);
  }
  ReleaseSRWLockExclusive(&dev_lock);
}

static void win_device_unpublish(void) {
  AcquireSRWLockExclusive(&dev_lock);
  InterlockedExchange(&dev_published, 0);
  ReleaseSRWLockExclusive(&dev_lock);
}
// The frames not shown (@hostapi.frames_dropped), and the same by class (@hostapi.present_classes; their sum is
// win_frames_dropped): refused or held back with the GPU done with what came before (the compositor had not taken it
// yet: the next one takes its place, no harm), the same with the GPU still drawing, lost with the device.
static volatile LONG win_frames_dropped = 0;
static volatile LONG win_frames_replaced = 0;
static volatile LONG win_frames_busy = 0;
static volatile LONG win_frames_device_lost = 0;
static void win_count_dropped(volatile LONG *cls) {
  InterlockedIncrement(cls);
  InterlockedIncrement(&win_frames_dropped);
}
static uint32_t dev_rebuild_count = 0;
static int dev_lost_streak = 0;
static ULONGLONG dev_lost_until_ms = 0;
static int is_offscreen_mode = 0;
static int initial_device_is_warp = 0;
static int using_warp_fallback = 0;
// Whether the window's device draws in software from the first: WARP made so (initial_device_is_warp), or the adapter
// the system gave is software (the Microsoft Basic Render Driver of a machine with no GPU of its own, a virtual one, a
// broken driver's). Said as the device is made and made again (mb_render_init, win_device_rebuild).
static int device_is_software = 0;
// whether the device draws in software (WARP, or an adapter the system says is software): one frame in flight per
// window (win_flight.h)
static int render_software = 0;
// the adapter's name, as said as the device was made (win_adapter_say): the log line of a fence past its limit
static wchar_t adapter_said[128] = L"?";
static int hw_rebuild_fails = 0;
static ULONGLONG warp_hw_probe_at_ms = 0;
static int dev_rebuilding = 0;
#ifdef MB_NO_MOONBIT_H
static int (*test_hw_probe_fn)(void) = NULL;
#endif
static int device_lost_pending = 0;
static ID3D11Query *finish_q;
static ID3D11Device *finish_q_dev;

extern "C" void mb_host_request_frame(void);
extern "C" void mb_host_wake_after(double ms);
extern "C" void mb_host_wake_now(void);

static inline int is_device_lost_hr(HRESULT hr) {
  return hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET ||
         hr == DXGI_ERROR_DRIVER_INTERNAL_ERROR;
}

static uint64_t win_dev_backoff_ms(int streak) {
  if (streak <= 0) return 0;
  int shift = streak > 5 ? 5 : streak - 1;
  uint64_t ms = 100ULL << shift;
  return ms > 2000ULL ? 2000ULL : ms;
}

// High-resolution short wait (avoids 15.6ms default Sleep granularity on Windows).
static void win_sleep_short_ms(int ms) {
  static HANDLE hi_timer;
  if (ms <= 0) return;
  if (!hi_timer) {
    hi_timer = CreateWaitableTimerExW(NULL, NULL, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
  }
  if (hi_timer) {
    LARGE_INTEGER due;
    due.QuadPart = -(LONGLONG)ms * 10000LL;
    if (SetWaitableTimer(hi_timer, &due, 0, NULL, NULL, FALSE)) {
      WaitForSingleObject(hi_timer, (DWORD)(ms + 5));
      return;
    }
  }
  Sleep((DWORD)ms);
}

static double win_now_qpc_ms(void);
static double cached_refresh_ms = 0.0;
static uint64_t cached_refresh_at_ms = 0;
// The displays whose rate the system was asked, till they change (win_display_refresh_ms).
static struct {
  HMONITOR mon;
  double ms;
  double retry_at_ms;
} displays_asked[8];
static unsigned displays_asked_n;

// INVAR_GLASS=liquid: glass drawn as it is on a software adapter all the same (a run on one that checks the glass's
// real drawing: CI's WARP runners); a fall back to WARP after the GPU failed is still said.
static int glass_kept = -1;  // (asked once; -1 not yet)
static int glass_kept_on_software(void) {
  if (glass_kept < 0) {
    const wchar_t *v = mb_win_env(L"INVAR_GLASS");
    glass_kept = v && _wcsicmp(v, L"liquid") == 0;
  }
  return glass_kept;
}

// Whether the device draws in software now (@hostapi.thermal_throttled, as `ui` draws glass solid by it): fallen back
// to WARP after the GPU failed, the device lost and not made again yet, or a software adapter from the first (unless
// INVAR_GLASS=liquid). An offscreen run (an offscreen render's pictures, on WARP whatever the machine has) is none of these.
int mb_render_is_software_fallback(void) {
  if (using_warp_fallback) return 1;
  if (!dev && dev_lost_streak > 0) return 1;
  if (device_is_software && !is_offscreen_mode && !glass_kept_on_software()) return 1;
  return 0;
}

extern "C" void mb_render_chains_retry_now(void);
void mb_render_display_changed(void) {
  cached_refresh_ms = 0.0;
  cached_refresh_at_ms = 0;
  displays_asked_n = 0;
  if (using_warp_fallback) warp_hw_probe_at_ms = 0;
  // (a display changed: a composition gone may be back)
  mb_render_chains_retry_now();
}

static int win_try_recover_hardware(void);

// The compositor's timing and its next composition waited for, unless a test gives them.
#ifndef MB_WIN_DWM_TIMING
#define MB_WIN_DWM_TIMING(ti) DwmGetCompositionTimingInfo(NULL, (ti))
#endif
#ifndef MB_WIN_DWM_FLUSH
#define MB_WIN_DWM_FLUSH() DwmFlush()
#endif

static double win_refresh_ms_from_paths(const DISPLAYCONFIG_PATH_INFO *paths, UINT32 np, const wchar_t *device_name,
                                        LONG(WINAPI *get_device_info)(DISPLAYCONFIG_DEVICE_INFO_HEADER *),
                                        int *partial = NULL) {
  double ms = 0.0;
  int any_failed = 0;
  for (UINT32 i = 0; i < np; i++) {
    DISPLAYCONFIG_SOURCE_DEVICE_NAME name = {};
    name.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
    name.header.size = sizeof name;
    name.header.adapterId = paths[i].sourceInfo.adapterId;
    name.header.id = paths[i].sourceInfo.id;
    if (get_device_info(&name.header) != ERROR_SUCCESS) {
      any_failed = 1;
      continue;
    }
    if (wcscmp(name.viewGdiDeviceName, device_name)) continue;
    DISPLAYCONFIG_RATIONAL hz = paths[i].targetInfo.refreshRate;
    if (hz.Numerator) {
      double cand = 1000.0 * (double)hz.Denominator / (double)hz.Numerator;
      if (cand > 0.5 && cand <= 50.0 && (ms == 0.0 || cand < ms)) ms = cand;
    }
  }
  if (partial) *partial = any_failed;
  return ms;
}

// The refresh period (ms) of display `mon` as the system has it set, to the fraction (59.94 is 60000/1001);
// 0.0 for the primary display (whose beat the compositor says), or -1.0 on a transient query failure (not cached).
static double win_monitor_refresh_ms(HMONITOR mon, int *partial = NULL) {
  if (partial) *partial = 0;
  if (!mon) return 0.0;
  MONITORINFOEXW mi = {};
  mi.cbSize = sizeof mi;
  if (!GetMonitorInfoW(mon, &mi)) return -1.0;
  if (mi.dwFlags & MONITORINFOF_PRIMARY) return 0.0;
  UINT32 np = 0, nm = 0;
  if (GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &np, &nm) != ERROR_SUCCESS) return -1.0;
  auto *paths = (DISPLAYCONFIG_PATH_INFO *)calloc(np + 1, sizeof(DISPLAYCONFIG_PATH_INFO));
  auto *modes = (DISPLAYCONFIG_MODE_INFO *)calloc(nm + 1, sizeof(DISPLAYCONFIG_MODE_INFO));
  if (!paths || !modes || QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &np, paths, &nm, modes, NULL) != ERROR_SUCCESS) {
    free(paths);
    free(modes);
    return -1.0;
  }
  double ms = win_refresh_ms_from_paths(paths, np, mi.szDevice, DisplayConfigGetDeviceInfo, partial);
  free(paths);
  free(modes);
  return ms > 0.0 ? ms : -1.0;
}
// A window's display and that display's period, unless a test plays them.
#ifndef MB_WIN_MONITOR_OF
#define MB_WIN_MONITOR_OF(h) MonitorFromWindow((h), MONITOR_DEFAULTTONEAREST)
#endif
#ifndef MB_WIN_MONITOR_REFRESH_MS
#define MB_WIN_MONITOR_REFRESH_MS(mon, partial) win_monitor_refresh_ms((mon), (partial))
#endif
// The same, each display asked once till the displays change: a window carried over a border and back compares a handle.
// Transient query failures (< 0.0) and partial clone-path failures (partial != 0) are cached with a short 1000 ms TTL
// (never permanently) so a secondary display avoids per-call syscall churn during failure while recovering automatically
// once the TTL expires or on display change / present refusal.
static double win_display_refresh_ms(HMONITOR mon) {
  if (!mon) return 0.0;
  const unsigned most = sizeof displays_asked / sizeof *displays_asked;
  double now = win_now_qpc_ms();
  int slot = -1;
  for (unsigned i = 0; i < displays_asked_n && i < most; i++) {
    if (displays_asked[i].mon == mon) {
      if (displays_asked[i].retry_at_ms == 0.0 || now < displays_asked[i].retry_at_ms)
        return displays_asked[i].ms >= 0.0 ? displays_asked[i].ms : 0.0;
      slot = (int)i;
      break;
    }
  }
  int partial = 0;
  double ms = MB_WIN_MONITOR_REFRESH_MS(mon, &partial);
  auto &d = slot >= 0 ? displays_asked[slot] : displays_asked[displays_asked_n++ % most];
  d.mon = mon;
  if (ms < 0.0) {
    d.ms = -1.0;
    d.retry_at_ms = now + 1000.0;
    return 0.0;
  }
  d.ms = ms;
  d.retry_at_ms = partial ? now + 1000.0 : 0.0;
  return ms;
}

// The compositor's beat, asked of it now: its period (ms, 0 where it does not say or is outside (0.5, 50.0] ms) and
// where one stands (win_now_qpc_ms's clock). It is the primary display's.
static double win_compositor_beat_ms(double *vblank_ms) {
  DWM_TIMING_INFO ti = {};
  ti.cbSize = sizeof ti;
  LARGE_INTEGER freq = {};
  if (!QueryPerformanceFrequency(&freq) || freq.QuadPart <= 0 || FAILED(MB_WIN_DWM_TIMING(&ti)) || !ti.qpcRefreshPeriod)
    return 0.0;
  double ms = 1000.0 / (double)freq.QuadPart;
  double period = (double)ti.qpcRefreshPeriod * ms;
  if (!(period > 0.5 && period <= 50.0)) return 0.0;
  *vblank_ms = (double)ti.qpcVBlank * ms;
  return period;
}

// The display's refresh period (ms), asked of the compositor at most twice a second: a display with a dynamic refresh
// rate goes between 60 and 120 Hz without a WM_DISPLAYCHANGE, so it is also asked again at once after a refused
// Present (win_present_refused).
static double win_refresh_period_ms(void) {
  uint64_t now = GetTickCount64();
  if (cached_refresh_ms > 0.0 && now >= cached_refresh_at_ms && (now - cached_refresh_at_ms) < 500) {
    return cached_refresh_ms;
  }
  double vblank, ms = win_compositor_beat_ms(&vblank);
  double out = ms > 0.5 && ms <= 50.0 ? ms : 16.67;
  cached_refresh_ms = out;
  cached_refresh_at_ms = now;
  return out;
}

// The high-resolution timer frames wait by: NULL where the system has none (before Windows 10 1803).
static HANDLE pace_timer(void) {
  static HANDLE timer = CreateWaitableTimerExW(NULL, NULL, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
  return timer;
}

static void win_device_teardown(void);
static void (*capture_device_changed)(int);
static void win_handle_device_lost(void);
static int win_device_rebuild(void);
static int win_chain_try(void);
static double win_now_qpc_ms(void);
static void win_chain_wait_from(double now);
static int win_chain_back_try(void);
// The shaders and fixed states every target is drawn with (win_d3d_core.h), made on the device by make_pipeline.
static WinD3DCore d3d_core;
static ID3D11ShaderResourceView *atlas_srv;
// the composition's device, the windows' (NULL: each swap chain is its window's own)
static IDCompositionDevice *dcomp;
// what makes a window's swap chain, kept for the windows of the run opened after the first (mb_render_open)
static IDXGIFactory2 *dxgi_factory;
// the swap chain is a flip model's (its Present1 takes the part that changed)
static int flip_chain;
// The passes every target is drawn with (win_d3d_passes.h), the device's, and what they draw with and for: win_passes
// says it of the window in use before each call into them.
static WinD3DPassEnv d3d_pass_env;
static WinD3DPasses d3d_passes = [] {
  WinD3DPasses p;
  win_d3d_passes_init(&p, &d3d_pass_env);
  return p;
}();
// What is a window's own (win_app.c: the windows of one run): its swap chain and its buffer's view, its composition's
// target, root, the native views' visual under the canvas's and the canvas's (NULL: the swap chain is the window's own),
// its buffer's size in pixels and its size in points and scale (mb_render_set_size's); the last frame, kept for
// snapshots (its own vertex buffer still holds it) and to find the runs of each image; the canvas its frames are drawn
// into and what of it is said to differ (partial redraw, below). Put in place for a window by mb_render_use.
#define MB_PARTS 8

struct ExtTexSlot {
  ID3D11Texture2D *tex;
  IDXGIKeyedMutex *mutex;
  HANDLE nt_handle;
};

#define MB_STREAM_GLASS_MAX 16
// (its adaptive glass and bare words' state over time its own: WinD3DSurfaceState)
struct RenderWin : WinD3DSurfaceState {
  HWND target_hwnd;
  int top_offset_px, top_offset_dirty;
  IDXGISwapChain1 *chain;
  ID3D11RenderTargetView *rtv;
  IDCompositionTarget *dtarget;
  IDCompositionVisual *droot, *dunder, *dcanvas;
  IDCompositionRectangleClip *dclip;
  float corner_radius_px;
  void (*panel_changed)(int wid);  // retained across device loss, unlike the clip
  int external_tex;
  int ext_publish_pending;
  MbWinSharedTexRing ext_ring;
  ExtTexSlot ext_slots[MB_WIN_SHARED_TEX_SLOTS];
  int fb_w, fb_h;
  int chain_w, chain_h;
  double vw, vh, vscale;
  ID3D11Buffer *win_vbuf;
  size_t win_vbuf_cap;
  int32_t last_count;
  float *last_inst;
  size_t last_cap;
  float last_bg[3];
  int has_glass;
  ID3D11Texture2D *canvas;
  ID3D11RenderTargetView *canvas_rtv;
  int canvas_w, canvas_h, canvas_ok;
  double dirty[MB_PARTS][4];
  int dirty_n, dirty_whole, dirty_told;
  // a picture the frame drawn last had none of yet (drawn without it): the next drawn whole
  int pictures_missing;
  // transparent ground for borderless composed child windows (mb_render_set_clear)
  int clear;
  // kept warm while hidden (mb_render_set_keep_warm, a window opened with "keepWarm"): an ordinary trim
  // (mb_render_trim, mb_render_trim_window) leaves its canvas, vertex buffer and swap chain as they are, so showing it
  // again presents at once; a forced one (mb_render_trim_all: display off, locked, suspended) takes them as any
  int keep_warm;
  // strict premultiplied-alpha DComp requirement (set only for embedded clear_bg surfaces;
  // standalone panels preserve their original opaque swap-chain fallback on DComp failure)
  int strict_clear;
  // a strict surface waiting for its composed swap chain (win_chain_wait.h): when it tries again (ms, win_now_qpc_ms;
  // 0 not waiting), and how many tries have failed
  double chain_wait_at;
  int chain_wait_n;
  // a transparent surface opted in to an opaque chain of its own where its composed chain cannot be made (clear_bg 2,
  // mb_embed_attach): drawn opaque meanwhile, its composed chain tried again on the same backoff and taken back once made
  int opaque_ok;
  // framework overlay surface (clear_bg 3): refuses HWND opaque fallback at both initial open and device rebuild,
  // unaffected by INVAR_ALLOW_OPAQUE_CLEAR=1
  int never_opaque;
  // its own chain as its composed one was taken back, kept on screen till a frame of the composed one is drawn, so
  // the surface is never seen with neither (let go then, win_own_held_release)
  IDXGISwapChain1 *own_held;
  // dedicated child HWND inside target_hwnd that hosts CreateSwapChainForHwnd while opaque_ok is in opaque fallback,
  // so target_hwnd itself is never given a swap chain (which would leave a frozen DWM redirection surface under DComp
  // after switching back to composed); HTTRANSPARENT so all mouse hit-testing stays on target_hwnd
  HWND own_hwnd;
  // whether the frame it drew last was composed (mb_render_composed), 1 + that, 0 none drawn yet: one opted in
  // (opaque_ok), the first frame after that changed shows nothing and asks for the next, so what reads it before a
  // frame (the embedding host's region on its window) is set before the first frame of the other kind is seen
  int composed_shown;
  int last_presented;
  // the next frame presented even if it is the one shown (mb_render_present_unskipped_next)
  int present_unskipped;
  // its composition visual's content taken off (mb_render_clear_visual): nothing of it seen till a frame of it is
  // presented, which puts the content back in its own commit (win_visual_reattach); 0 again as a visual is made afresh
  int visual_cleared;
  int shown_ok;
  int shown_streams;
  int32_t shown_stream_sids[8];
  uint64_t shown_stream_seqs[8];
  int shown_stream_n;
  int shown_has_images;
  double shown_w, shown_h, shown_scale;
  int shown_fb_w, shown_fb_h, shown_clear;
  float shown_light;
  int32_t shown_atlas_gen;
  uint64_t shown_atlas_overwrite_seq;
  uint64_t shown_image_gen;
  uint64_t shown_image_free_seq;
  int swap_needs_full;
  int commit_owed;
  int present_pending;
  // its last present refused for the device or compositor being busy (WAS_STILL_DRAWING, or held back by the backoff),
  // its next try already asked by mb_host_wake_after: mb_render_present_backed_off
  int present_backed_off;
  int present_drop_streak;
  double present_backoff_until_ms;
  double present_last_drop_ms;
  // its frames in flight on the device (win_flight.h): a ring of fences, 1x1 staging textures each holding one pixel of
  // what a frame was drawn into (its canvas, or the swap chain's buffer for a frame drawn straight into it:
  // win_fence_mark), the oldest at fence_head, each marked at fence_at; when one past its limit was last said
  // (fence_said_ms)
  ID3D11Texture2D *fence_stg[2];
  ID3D11Device *fence_dev;
  int fence_head, fence_n;
  double fence_at[2];
  double fence_said_ms;
  // whether the frame just drawn was drawn into the canvas (then copied whole into the swap chain's buffer), not
  // straight into the buffer (a window being sized without a canvas, one over-allocated, a canvas not made): where its
  // fence reads its pixel from
  int fence_from_canvas;
  float *next_inst;
  size_t next_cap;
  int stream_glass_n;
  int stream_glass_sids[MB_STREAM_GLASS_MAX];
  uint64_t stream_glass_seqs[MB_STREAM_GLASS_MAX];
  float stream_glass_rects[MB_STREAM_GLASS_MAX][4];
  LONG stream_glass_dirty_mask;
  int32_t last_atlas_gen;
  uint64_t last_atlas_overwrite_seq;
  uint64_t last_image_free_seq;
  int last_has_images;
  int resizing;
  // what its frames presented since the last mb_render_pace owe the compositor's beat: 0 nothing, 1 the wait, 2 it is
  // occluded (a hidden or minimized window does not wait for vsync: paced as if it did)
  int owes_beat;
  // when its last frame was let go on (its beat, where it was late; ms, win_now_qpc_ms), 0 where its frames stopped
  // since; and, where the run's windows go by displays of different rates, when its next is due, 0 whenever it wants one
  double pace_begun_ms, pace_due_ms;
};
static RenderWin render_wins[MB_WINS];
static RenderWin *rw = &render_wins[0];
static int win_composed_changed(RenderWin *w);
extern "C" void mb_render_set_panel_changed(int wid, void (*fn)(int)) {
  if (wid >= 0 && wid < MB_WINS) render_wins[wid].panel_changed = fn;
}
static void win_own_held_release(RenderWin *w);
static void release_panel_clip(RenderWin *w) {
  if (w->dclip) w->dclip->Release();
  w->dclip = NULL;
}

static void render_win_fresh(RenderWin *w) {
  memset(w, 0, sizeof *w);
  w->vw = 800, w->vh = 600, w->vscale = 1;
}
static struct RenderWinsMade {
  RenderWinsMade() {
    for (int k = 0; k < MB_WINS; k++) render_win_fresh(&render_wins[k]);
  }
} render_wins_made;
static inline HWND render_win_hwnd(const RenderWin *w) { return w->target_hwnd; }
// The refresh period (ms) of the display `w` is on where its frames go by it: 0 where they go by the compositor's beat,
// which is the primary display's (on that one, on one of the same rate to half a hundredth, on one whose rate cannot be
// had, or without a timer to wait by).
static double win_own_refresh_ms(RenderWin *w) {
  if (!w->target_hwnd || !pace_timer()) return 0.0;
  double ms = win_display_refresh_ms(MB_WIN_MONITOR_OF(w->target_hwnd));
  if (ms <= 0.0) return 0.0;
  double top = win_refresh_period_ms();
  return fabs(ms - top) > 0.005 * top ? ms : 0.0;
}
// The beat `w`'s frames go by, now: its period (ms, 0 where the compositor's is wanted and it does not say) and where
// one stands. No one says where another display's beats stand: they are counted from the clock's zero, so its frames are
// as many as it shows, each up to a beat before it is seen, and as the clock and the display drift apart one is doubled
// or left out: one each 4.2 s on a display that shows 239.76 where 240.00 is said, one in a minute or more where the
// rate is said right and the two clocks alone part. The place of one of its beats, put here for the 0, ends that.
static double win_beat_of_ms(RenderWin *w, double *vblank_ms) {
  double own = win_own_refresh_ms(w);
  *vblank_ms = 0.0;
  return own > 0.0 ? own : win_compositor_beat_ms(vblank_ms);
}
// The refresh period (ms) `w`'s frames go by, as kept for what is asked many times a frame (win_refresh_period_ms).
static double win_refresh_of_ms(RenderWin *w) {
  double own = win_own_refresh_ms(w);
  return own > 0.0 ? own : win_refresh_period_ms();
}
static inline int render_win_pictures_missing(const RenderWin *w) { return w->pictures_missing; }
static inline int render_win_has_dirty(const RenderWin *w) { return w->dirty_n > 0 || w->dirty_whole; }
static inline int render_win_composed(const RenderWin *w) { return w->dtarget != NULL; }
static inline int chain_overallocated(const RenderWin *w) {
  return w->chain_w > 0 && w->chain_h > 0 && (w->chain_w != w->fb_w || w->chain_h != w->fb_h);
}
static int sizing_now;
static int embed_mode_render;
static uint32_t resize_buffers_total;
static double last_present_ms_val;
static inline int rw_is_resizing(const RenderWin *w) {
  return w && w->resizing;
}
static inline int rw_any_resizing(void) {
  for (int i = 0; i < MB_WINS; i++) {
    if (render_wins[i].resizing) return 1;
  }
  return 0;
}
static inline void render_win_invalidate_layer(RenderWin *w) {
  w->shown_ok = 0;
  w->canvas_ok = 0;
}
// Whether the next beat waited for is the compositor's own (DwmFlush), however late the frame: a Present was refused
// since the last one, so the frames are out of step with the display (render_pace_beats).
static int pace_relock;
static inline void win_present_retry_reset(RenderWin *w) {
  if (!w) return;
  if (w->present_drop_streak > 0) pace_relock = 1;
  w->present_pending = 0;
  w->present_drop_streak = 0;
  w->present_backoff_until_ms = 0.0;
  w->present_last_drop_ms = 0.0;
}
static void win_fence_free_win(RenderWin *w);
static void win_fence_free_all(void);
// A resize bucket may be larger than the client. Clip at the visible edge in that case.
static void update_panel_clip(RenderWin *w, int width, int height) {
  if (!dcomp || !w->droot || (!w->dclip && w->corner_radius_px <= 0.0f)) return;
  if (SUCCEEDED(mb_win_panel_clip(dcomp, w->droot, &w->dclip, width, height, w->corner_radius_px)))
    dcomp->Commit();
}

extern "C" void mb_render_set_corner_radius(int wid, float radius_px) {
  if (wid < 0 || wid >= MB_WINS) return;
  RenderWin *w = &render_wins[wid];
  if (w->corner_radius_px == radius_px) return;
  w->corner_radius_px = radius_px > 0.0f ? radius_px : 0.0f;
  update_panel_clip(w, w->fb_w > 0 ? w->fb_w : w->chain_w, w->fb_h > 0 ? w->fb_h : w->chain_h);
}

// (a window's own swap chain and its buffer's view, read where `chain` and `rtv` below name the active window's)
static inline IDXGISwapChain1 *render_win_chain(const RenderWin *w) { return w->chain; }
static inline ID3D11RenderTargetView *render_win_rtv(const RenderWin *w) { return w->rtv; }
static inline ID3D11Texture2D *render_win_canvas(const RenderWin *w) { return w->canvas; }
// What the passes draw with and for of window w (win_passes; before the names below stand for rw's).
static void win_pass_env_of(WinD3DPassEnv *e, RenderWin *w) {
  e->vbuf = w->win_vbuf;
  e->vw = w->vw;
  e->vh = w->vh;
  e->vscale = w->vscale;
  e->fb_w = w->fb_w;
  e->fb_h = w->fb_h;
  memcpy(e->last_bg, w->last_bg, sizeof e->last_bg);
  e->clear_win = w->clear;
  e->clear_surface = w->clear;
  e->resizing = rw_is_resizing(w);
  e->surface = w;
}
#define target_hwnd (rw->target_hwnd)
#define chain (rw->chain)
#define rtv (rw->rtv)
#define dtarget (rw->dtarget)
#define droot (rw->droot)
#define dunder (rw->dunder)
#define dcanvas (rw->dcanvas)
#define fb_w (rw->fb_w)
#define fb_h (rw->fb_h)
#define chain_w (rw->chain_w)
#define chain_h (rw->chain_h)
#define vw (rw->vw)
#define vh (rw->vh)
#define vscale (rw->vscale)
#define vbuf (rw->win_vbuf)
#define vbuf_cap (rw->win_vbuf_cap)
#define last_count (rw->last_count)
#define last_inst (rw->last_inst)
#define last_cap (rw->last_cap)
#define last_bg (rw->last_bg)
#define canvas (rw->canvas)
#define canvas_rtv (rw->canvas_rtv)
#define canvas_w (rw->canvas_w)
#define canvas_h (rw->canvas_h)
#define canvas_ok (rw->canvas_ok)
#define dirty (rw->dirty)
#define dirty_n (rw->dirty_n)
#define dirty_whole (rw->dirty_whole)
#define dirty_told (rw->dirty_told)
#define pictures_missing (rw->pictures_missing)
#define pace_owed (rw->owes_beat)

// The window of the run drawn now (win_app.c's win_use): its swap chain, its size, its last frame and its canvas.
void mb_render_use(int wid) {
  if (wid >= 0 && wid < MB_WINS) rw = &render_wins[wid];
}

extern "C" void mb_render_set_clear(int wid, int on) {
  if (wid >= 0 && wid < MB_WINS) render_wins[wid].clear = on ? 1 : 0;
}

extern "C" void mb_render_set_keep_warm(int wid, int on) {
  if (wid >= 0 && wid < MB_WINS) render_wins[wid].keep_warm = on ? 1 : 0;
}

// the numbers of an instance (packages/ui/src/scene.pion)
#define MB_INST 64
#include "glass_damage.h"

static int fast_rect_enabled(void) {
  static int enabled = -1;
  if (enabled < 0) {
    const wchar_t *e = mb_win_env(L"INVAR_FAST_RECT");
    enabled = (e && e[0] == L'0' && e[1] == L'\0') ? 0 : 1;
  }
  return enabled;
}

// The folder the bytecode is kept in, found once ("": none is kept). INVAR_SHADERS names it where the program says so
// (its environment or its own: win_life.h's app_env; %NAMES% in it read of the environment), for a program that keeps
// its shaders and is no app (an app's id brings its one instance, its tray icon and its logs with it); else it is the
// app's own: <INVAR_DATA_DIR>\shaders where the program says its data folder (win_life.h data_said), else
// %LOCALAPPDATA%\<the app's id>\shaders. That %LOCALAPPDATA% is read of the environment, not asked of the shell as the
// other folders of the app's data are (data_root): shell32 loaded for it here was 0.27 s of a start that took its
// shaders from the folder (measured, 2026-11-13). Keep it so.
static wchar_t shader_dir[MAX_PATH * 2];
static INIT_ONCE shader_dir_once = INIT_ONCE_STATIC_INIT;

static BOOL CALLBACK shader_dir_find(PINIT_ONCE, PVOID, PVOID *) {
  wchar_t dir[MAX_PATH * 2] = L"";
  const wchar_t *said = mb_win_env(L"INVAR_SHADERS");
  const wchar_t *data = NULL;
  if (said && *said) {
    DWORD n = ExpandEnvironmentStringsW(said, dir, MAX_PATH * 2);
    if (n == 0 || n > MAX_PATH * 2) return TRUE;
  } else if ((data = mb_win_data_said()) && *data) {
    const wchar_t *id = mb_win_app_id();
    if (!id || !*id) return TRUE;
    int m = _snwprintf(dir, MAX_PATH * 2, L"%ls\\shaders", data);
    if (m < 0 || m >= MAX_PATH * 2) return TRUE;
  } else {
    if (mb_win_data_dir_only()) return TRUE;
    const wchar_t *id = mb_win_app_id();
    wchar_t local[MAX_PATH];
    DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", local, MAX_PATH);
    if (!id || !*id || n == 0 || n >= MAX_PATH) return TRUE;
    wchar_t app[MAX_PATH * 2];
    int m = _snwprintf(app, MAX_PATH * 2, L"%ls\\%ls", local, id);
    if (m < 0 || m >= MAX_PATH * 2) return TRUE;
    CreateDirectoryW(app, NULL);
    m = _snwprintf(dir, MAX_PATH * 2, L"%ls\\shaders", app);
    if (m < 0 || m >= MAX_PATH * 2) return TRUE;
  }
  // (its last folder made here; a said one's parents are the program's to have made)
  if (!CreateDirectoryW(dir, NULL) && GetLastError() != ERROR_ALREADY_EXISTS) return TRUE;
  wcscpy(shader_dir, dir);
  return TRUE;
}

// The shaders the pipelines of this process took from the baked table, the disk and the compiler (summed over the
// devices made), and those a baked-only test run missed.
static WinD3DShaderStats shader_stats;

extern "C" void invar_win_shader_stats(int *baked_hits, int *disk_hits, int *runtime_compiles) {
  if (baked_hits) *baked_hits = (int)InterlockedCompareExchange(&shader_stats.baked_hits, 0, 0);
  if (disk_hits) *disk_hits = (int)InterlockedCompareExchange(&shader_stats.disk_hits, 0, 0);
  if (runtime_compiles) *runtime_compiles = (int)InterlockedCompareExchange(&shader_stats.runtime_compiles, 0, 0);
}

extern "C" void invar_win_shader_stats_reset(void) {
  InterlockedExchange(&shader_stats.baked_hits, 0);
  InterlockedExchange(&shader_stats.disk_hits, 0);
  InterlockedExchange(&shader_stats.runtime_compiles, 0);
}

// The folder the core keeps bytecode in, asked of it at its first shader not baked (win_d3d_core.h).
static const wchar_t *shader_dir_get(void) {
  InitOnceExecuteOnce(&shader_dir_once, shader_dir_find, NULL, NULL);
  return shader_dir;
}

static bool shader_ignore_baked_env(void) {
  const wchar_t *ign = mb_win_env(L"INVAR_IGNORE_BAKED");
  return ign && *ign && *ign != L'0';
}

// The adapter a device was made on said on the log as it is made: its name, vendor and device ids, and whether it
// draws in software (WARP, or an adapter the system says is software: a machine with no GPU of its own, a remote or
// virtual one), where a frame costs far more.
static void win_adapter_say(ID3D11Device *d, D3D_DRIVER_TYPE type) {
  IDXGIDevice *xd = NULL;
  IDXGIAdapter *a = NULL;
  IDXGIAdapter1 *a1 = NULL;
  DXGI_ADAPTER_DESC1 desc;
  memset(&desc, 0, sizeof desc);
  int known = 0;
  if (SUCCEEDED(d->QueryInterface(__uuidof(IDXGIDevice), (void **)&xd)) && xd && SUCCEEDED(xd->GetAdapter(&a)) && a &&
      SUCCEEDED(a->QueryInterface(__uuidof(IDXGIAdapter1), (void **)&a1)) && a1 && SUCCEEDED(a1->GetDesc1(&desc)))
    known = 1;
  if (a1) a1->Release();
  if (a) a->Release();
  if (xd) xd->Release();
  int software = type == D3D_DRIVER_TYPE_WARP || (known && (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0) ||
                 (known && desc.VendorId == 0x1414 && desc.DeviceId == 0x8c);
  if (known) wcsncpy_s(adapter_said, 128, desc.Description, _TRUNCATE);
  fprintf(stderr, "win: adapter \"%ls\" vendor=0x%04x device=0x%04x luid=0x%08lx:0x%08lx software=%d\n",
          known ? desc.Description : L"?", known ? desc.VendorId : 0u, known ? desc.DeviceId : 0u,
          known ? (unsigned long)(uint32_t)desc.AdapterLuid.HighPart : 0ul,
          known ? (unsigned long)desc.AdapterLuid.LowPart : 0ul, software);
  fflush(stderr);
}

static int win_adapter_is_software(IDXGIAdapter *adapter);

static const uint64_t MB_WIN_PREFERRED_DEGRADED_COOLDOWN_MS = 300000ULL;
static SRWLOCK preferred_luid_lock = SRWLOCK_INIT;
static uint32_t preferred_luid_low = 0;
static int32_t preferred_luid_high = 0;
static int preferred_luid_set = 0;
static uint32_t preferred_degraded_low = 0;
static int32_t preferred_degraded_high = 0;
static int preferred_degraded_set = 0;
static uint64_t preferred_degraded_until_ms = 0;

#ifdef MB_NO_MOONBIT_H
static uint64_t (*test_preferred_now_ms_fn)(void) = NULL;
#endif

static uint64_t win_preferred_now_ms(void) {
#ifdef MB_NO_MOONBIT_H
  if (test_preferred_now_ms_fn) return test_preferred_now_ms_fn();
#endif
  return (uint64_t)GetTickCount64();
}

extern "C" void mb_render_set_preferred_adapter_luid(uint32_t low_part, int32_t high_part) {
  AcquireSRWLockExclusive(&preferred_luid_lock);
  preferred_luid_low = low_part;
  preferred_luid_high = high_part;
  preferred_luid_set = (low_part != 0u || high_part != 0) ? 1 : 0;
  preferred_degraded_set = 0;
  preferred_degraded_until_ms = 0;
  ReleaseSRWLockExclusive(&preferred_luid_lock);
}

static bool preferred_luid_get(uint32_t *low_out, int32_t *high_out) {
  AcquireSRWLockShared(&preferred_luid_lock);
  bool on = preferred_luid_set != 0;
  if (low_out) *low_out = preferred_luid_low;
  if (high_out) *high_out = preferred_luid_high;
  ReleaseSRWLockShared(&preferred_luid_lock);
  return on;
}

static void preferred_luid_mark_degraded(uint32_t low_part, int32_t high_part) {
  uint64_t now = win_preferred_now_ms();
  AcquireSRWLockExclusive(&preferred_luid_lock);
  if (preferred_luid_set && preferred_luid_low == low_part && preferred_luid_high == high_part) {
    preferred_degraded_low = low_part;
    preferred_degraded_high = high_part;
    preferred_degraded_set = 1;
    preferred_degraded_until_ms = now + MB_WIN_PREFERRED_DEGRADED_COOLDOWN_MS;
  }
  ReleaseSRWLockExclusive(&preferred_luid_lock);
}

static void preferred_luid_clear_degraded(uint32_t low_part, int32_t high_part) {
  AcquireSRWLockExclusive(&preferred_luid_lock);
  if (preferred_degraded_set && preferred_degraded_low == low_part && preferred_degraded_high == high_part) {
    preferred_degraded_set = 0;
    preferred_degraded_until_ms = 0;
  }
  ReleaseSRWLockExclusive(&preferred_luid_lock);
}

static bool preferred_luid_is_degraded(uint32_t low_part, int32_t high_part) {
  uint64_t now = win_preferred_now_ms();
  AcquireSRWLockShared(&preferred_luid_lock);
  bool degraded = preferred_degraded_set != 0 &&
                  preferred_degraded_low == low_part &&
                  preferred_degraded_high == high_part &&
                  now < preferred_degraded_until_ms;
  ReleaseSRWLockShared(&preferred_luid_lock);
  return degraded;
}

#ifdef MB_NO_MOONBIT_H
static int test_fail_preferred_create_device = 0;
static int test_fail_default_hardware_device = 0;
static int test_force_warm_luid_mismatch = 0;
static int test_force_default_luid_mismatch = 0;
static int test_treat_adapter_as_hardware = 0;
static int test_force_adapter_software = 0;
static int test_fail_pipeline_count = 0;
// (mb_host_layer_upload_rgba's next `n` new layer textures refused, as a device out of memory would)
static int test_fail_layer_alloc = 0;
extern "C" void mb_test_fail_layer_alloc(int n) { test_fail_layer_alloc = n; }
static void (*test_probe_log_fn)(int is_preferred, int ok) = NULL;
#endif

static int win_device_is_software(ID3D11Device *d) {
  if (!d) return 1;
  IDXGIDevice *xd = NULL;
  IDXGIAdapter *a = NULL;
  int sw = 1;
  if (SUCCEEDED(d->QueryInterface(__uuidof(IDXGIDevice), (void **)&xd)) && xd &&
      SUCCEEDED(xd->GetAdapter(&a)) && a) {
    sw = win_adapter_is_software(a);
  }
  if (a) a->Release();
  if (xd) xd->Release();
  return sw;
}

// Finds a hardware DXGI adapter matching (low_part, high_part). Software adapters (such as Microsoft Basic Render
// Driver) are rejected so they can never preempt a real hardware GPU or pass hardware recovery probes.
static IDXGIAdapter1 *find_hardware_adapter_by_luid(uint32_t low_part, int32_t high_part, int *rejected_software_out) {
  if (rejected_software_out) *rejected_software_out = 0;
  IDXGIFactory1 *factory = NULL;
  HRESULT hr = CreateDXGIFactory1(__uuidof(IDXGIFactory1), (void **)&factory);
  if (FAILED(hr) || !factory) return NULL;
  IDXGIAdapter1 *found = NULL;
  for (UINT i = 0;; i++) {
    IDXGIAdapter1 *cand = NULL;
    if (FAILED(factory->EnumAdapters1(i, &cand)) || !cand) break;
    DXGI_ADAPTER_DESC1 desc = {};
    if (SUCCEEDED(cand->GetDesc1(&desc)) &&
        desc.AdapterLuid.LowPart == (DWORD)low_part &&
        desc.AdapterLuid.HighPart == (LONG)high_part) {
      if (win_adapter_is_software(cand)) {
        if (rejected_software_out) *rejected_software_out = 1;
        cand->Release();
        break;
      }
      found = cand;
      break;
    }
    cand->Release();
  }
  factory->Release();
  return found;
}

static bool default_adapter_matches_luid(uint32_t low_part, int32_t high_part) {
#ifdef MB_NO_MOONBIT_H
  if (test_force_default_luid_mismatch) return false;
#endif
  IDXGIFactory1 *factory = NULL;
  if (FAILED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), (void **)&factory)) || !factory) return false;
  IDXGIAdapter1 *def = NULL;
  bool match = false;
  if (SUCCEEDED(factory->EnumAdapters1(0, &def)) && def) {
    DXGI_ADAPTER_DESC1 desc = {};
    if (SUCCEEDED(def->GetDesc1(&desc))) {
      match = (desc.AdapterLuid.LowPart == (DWORD)low_part &&
               desc.AdapterLuid.HighPart == (LONG)high_part);
    }
    def->Release();
  }
  factory->Release();
  return match;
}

static bool device_matches_luid(ID3D11Device *d, uint32_t low_part, int32_t high_part) {
#ifdef MB_NO_MOONBIT_H
  if (test_force_warm_luid_mismatch) {
    test_force_warm_luid_mismatch = 0;
    return false;
  }
#endif
  if (!d) return false;
  IDXGIDevice *xd = NULL;
  IDXGIAdapter *a = NULL;
  DXGI_ADAPTER_DESC desc = {};
  bool match = false;
  if (SUCCEEDED(d->QueryInterface(__uuidof(IDXGIDevice), (void **)&xd)) && xd &&
      SUCCEEDED(xd->GetAdapter(&a)) && a && SUCCEEDED(a->GetDesc(&desc))) {
    match = (desc.AdapterLuid.LowPart == (DWORD)low_part &&
             desc.AdapterLuid.HighPart == (LONG)high_part);
  }
  if (a) a->Release();
  if (xd) xd->Release();
  return match;
}

static HRESULT make_device_on(IDXGIAdapter *adapter, D3D_DRIVER_TYPE type, UINT flags) {
#ifdef MB_NO_MOONBIT_H
  if (adapter && test_fail_preferred_create_device > 0) {
    test_fail_preferred_create_device--;
    return DXGI_ERROR_UNSUPPORTED;
  }
  if (!adapter && type == D3D_DRIVER_TYPE_HARDWARE && test_fail_default_hardware_device) {
    return DXGI_ERROR_UNSUPPORTED;
  }
#endif
  D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0};
  ID3D11Device *new_dev = NULL;
  ID3D11DeviceContext *new_ctx = NULL;
  D3D_DRIVER_TYPE use_type = adapter ? D3D_DRIVER_TYPE_UNKNOWN : type;
  HRESULT hr = D3D11CreateDevice(adapter, use_type, NULL, D3D11_CREATE_DEVICE_BGRA_SUPPORT | flags, levels, 3,
                                 D3D11_SDK_VERSION, &new_dev, NULL, &new_ctx);
  if (SUCCEEDED(hr) && new_dev && new_ctx) {
    AcquireSRWLockExclusive(&dev_lock);
    InterlockedExchange(&dev_published, 0);
    dev = new_dev;
    ctx = new_ctx;
    InterlockedIncrement64(&g_device_gen);
    ReleaseSRWLockExclusive(&dev_lock);
    win_adapter_say(new_dev, use_type);
    return hr;
  }
  if (new_ctx) new_ctx->Release();
  if (new_dev) new_dev->Release();
  return FAILED(hr) ? hr : E_FAIL;
}

static HRESULT make_device(D3D_DRIVER_TYPE type, UINT flags) {
  return make_device_on(NULL, type, flags);
}

// Flip-model triple buffering: DWM holds the scanned-out/composing front buffer during VSync, leaving 2 writable
// backbuffers so brief DWM release jitter (mixed-refresh multi-monitor / VRR / MPO) does not trigger premature
// DXGI_ERROR_WAS_STILL_DRAWING drops. On hardware GPUs we pair BufferCount = 3 with SetMaximumFrameLatency(2) so
// DXGI allows a 2nd queued Present during a 1-beat DWM jitter (bounded at <= 2 frames of latency, ~6.9ms extra at
// 144Hz if a jitter fills the 2nd slot during continuous animation; win_stream keeps its own per-swapchain
// waitable latency 1). Software/WARP adapters (including Microsoft Basic Render Driver on headless VMs and RDP)
// keep latency 1 so saturation backpressure engages immediately.
static const UINT MB_WIN_FLIP_BUFFER_COUNT = 3;
static UINT win_device_max_frame_latency(int is_software) {
  return is_software ? 1u : 2u;
}
static int win_adapter_is_software(IDXGIAdapter *adapter) {
#ifdef MB_NO_MOONBIT_H
  if (test_force_adapter_software) return 1;
  if (test_treat_adapter_as_hardware) return 0;
#endif
  if (!adapter) return 1;
  IDXGIAdapter1 *a1 = NULL;
  if (SUCCEEDED(adapter->QueryInterface(__uuidof(IDXGIAdapter1), (void **)&a1)) && a1) {
    DXGI_ADAPTER_DESC1 d1 = {};
    HRESULT hr = a1->GetDesc1(&d1);
    a1->Release();
    if (SUCCEEDED(hr)) {
      if ((d1.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0) return 1;
      if (d1.VendorId == 0x1414u && d1.DeviceId == 0x008cu) return 1;
      return 0;
    }
  }
  DXGI_ADAPTER_DESC d0 = {};
  if (SUCCEEDED(adapter->GetDesc(&d0))) {
    if (d0.VendorId == 0x1414u && d0.DeviceId == 0x008cu) return 1;
    return 0;
  }
  return 1;
}

static DXGI_SWAP_CHAIN_DESC1 win_composed_chain_desc(UINT w, UINT h) {
  DXGI_SWAP_CHAIN_DESC1 sd = {};
  sd.Width = w > 0 ? w : 1;
  sd.Height = h > 0 ? h : 1;
  sd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
  sd.SampleDesc.Count = 1;
  sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
  sd.BufferCount = MB_WIN_FLIP_BUFFER_COUNT;
  sd.Scaling = DXGI_SCALING_STRETCH;
  sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
  sd.AlphaMode = DXGI_ALPHA_MODE_PREMULTIPLIED;
  return sd;
}

static DXGI_SWAP_CHAIN_DESC1 win_own_chain_desc(int flip) {
  DXGI_SWAP_CHAIN_DESC1 sd = {};
  sd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
  sd.SampleDesc.Count = 1;
  sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
  if (flip) {
    sd.BufferCount = MB_WIN_FLIP_BUFFER_COUNT;
    sd.Scaling = DXGI_SCALING_NONE;
    sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
  } else {
    // before Windows 10
    sd.BufferCount = 1;
    sd.Scaling = DXGI_SCALING_STRETCH;
    sd.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;
  }
  return sd;
}

// The window in place's canvas as a composition swap chain (premultiplied alpha) on top of a DirectComposition tree whose
// other visual, under it, holds the native views, the composition's device made with the first; 0 (nothing made) where
// that cannot be had. INVAR_NO_DCOMP=1: not tried.
static int make_composed(IDXGIDevice1 *xdev, HWND hwnd) {
  const wchar_t *no = mb_win_env(L"INVAR_NO_DCOMP");
  if (no && *no && *no != L'0') return 0;
  RECT rc;
  GetClientRect(hwnd, &rc);
  int ch = (int)rc.bottom - rw->top_offset_px;
  DXGI_SWAP_CHAIN_DESC1 sd =
      win_composed_chain_desc(rc.right > 0 ? (UINT)rc.right : 1, ch > 0 ? (UINT)ch : 1);
  int made_device = !dcomp;
  HRESULT hr = dcomp ? S_OK : DCompositionCreateDevice(xdev, __uuidof(IDCompositionDevice), (void **)&dcomp);
  if (SUCCEEDED(hr)) hr = dcomp->CreateTargetForHwnd(hwnd, TRUE, &dtarget);
  if (SUCCEEDED(hr)) hr = dxgi_factory->CreateSwapChainForComposition(dev, &sd, NULL, &chain);
  if (SUCCEEDED(hr)) hr = dcomp->CreateVisual(&droot);
  if (SUCCEEDED(hr)) hr = dcomp->CreateVisual(&dunder);
  if (SUCCEEDED(hr)) hr = dcomp->CreateVisual(&dcanvas);
  if (SUCCEEDED(hr)) hr = dcanvas->SetContent(chain);
  if (SUCCEEDED(hr)) rw->visual_cleared = 0;  // (a visual made afresh holds its chain)
  if (SUCCEEDED(hr)) hr = droot->AddVisual(dunder, FALSE, NULL);
  if (SUCCEEDED(hr)) hr = droot->AddVisual(dcanvas, TRUE, dunder);
  if (SUCCEEDED(hr) && rw->corner_radius_px > 0.0f)
    hr = mb_win_panel_clip(dcomp, droot, &rw->dclip, fb_w > 0 ? fb_w : (int)sd.Width,
                           fb_h > 0 ? fb_h : (int)sd.Height, rw->corner_radius_px);
  if (SUCCEEDED(hr) && rw->top_offset_px) hr = droot->SetOffsetY((float)rw->top_offset_px);
  if (SUCCEEDED(hr)) hr = dtarget->SetRoot(droot);
  if (SUCCEEDED(hr)) hr = dcomp->Commit();
  if (SUCCEEDED(hr)) {
    rw->top_offset_dirty = 0;
    fb_w = (int)sd.Width;
    fb_h = (int)sd.Height;
    chain_w = (int)sd.Width;
    chain_h = (int)sd.Height;
    return 1;
  }
  fprintf(stderr, "no DirectComposition (0x%08lx): the window's own swap chain, no native views\n", (unsigned long)hr);
  if (dcanvas) dcanvas->Release();
  if (dunder) dunder->Release();
  release_panel_clip(rw);
  if (droot) droot->Release();
  if (chain) chain->Release();
  if (dtarget) dtarget->Release();
  if (dcomp && made_device) dcomp->Release(), dcomp = NULL;
  dcanvas = dunder = droot = NULL;
  chain = NULL;
  dtarget = NULL;
  return 0;
}

static LRESULT CALLBACK win_own_hwnd_proc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
  if (msg == WM_NCHITTEST) return HTTRANSPARENT;
  if (msg == WM_ERASEBKGND) return 1;
  return DefWindowProcW(h, msg, wp, lp);
}

static void win_own_hwnd_place(HWND oh, int pw, int ph, int force_bottom) {
  if (!oh || !IsWindow(oh) || pw <= 0 || ph <= 0) return;
  RECT orc = {};
  GetClientRect(oh, &orc);
  if (!force_bottom && orc.right == pw && orc.bottom == ph) return;
  UINT flags = SWP_NOACTIVATE | (force_bottom ? 0 : SWP_NOZORDER);
  RenderWin *saved_rw = rw;
  SetWindowPos(oh, force_bottom ? HWND_BOTTOM : NULL, 0, 0, pw, ph, flags);
  rw = saved_rw;
}

static HWND win_own_hwnd_ensure(RenderWin *w) {
  HWND parent = render_win_hwnd(w);
  if (!parent || !IsWindow(parent)) return NULL;
  RECT rc = {};
  GetClientRect(parent, &rc);
  int cw = rc.right > 0 ? (int)rc.right : 1;
  int ch = rc.bottom > 0 ? (int)rc.bottom : 1;
  if (w->own_hwnd && IsWindow(w->own_hwnd)) {
    win_own_hwnd_place(w->own_hwnd, cw, ch, 0);
    return w->own_hwnd;
  }
  static int cls_reg = 0;
  HINSTANCE hi = GetModuleHandleW(NULL);
  static const wchar_t *kOwnCls = L"InvarOpaqueFallbackChild";
  if (!cls_reg) {
    WNDCLASSEXW wc = {sizeof wc};
    wc.lpfnWndProc = win_own_hwnd_proc;
    wc.hInstance = hi;
    wc.lpszClassName = kOwnCls;
    if (RegisterClassExW(&wc) || GetLastError() == ERROR_CLASS_ALREADY_EXISTS) cls_reg = 1;
  }
  if (!cls_reg) return NULL;
  // CreateWindowExW on a child of target_hwnd can synchronously re-enter target_hwnd's wndproc (win_use/win_put_back),
  // which mutates global `rw`. Save and restore `rw` around all child HWND lifecycle/sizing calls.
  RenderWin *saved_rw = rw;
  HWND oh = CreateWindowExW(WS_EX_NOPARENTNOTIFY, kOwnCls, L"",
                            WS_CHILD | WS_VISIBLE | WS_CLIPSIBLINGS | WS_CLIPCHILDREN,
                            0, 0, cw, ch, parent, NULL, hi, NULL);
  rw = saved_rw;
  w->own_hwnd = oh;
  win_own_hwnd_place(oh, cw, ch, 1);
  return w->own_hwnd;
}

static void win_own_hwnd_destroy(RenderWin *w) {
  if (!w->own_hwnd) return;
  HWND oh = w->own_hwnd;
  w->own_hwnd = NULL;
  if (IsWindow(oh)) {
    RenderWin *saved_rw = rw;
    DestroyWindow(oh);
    rw = saved_rw;
  }
}

extern "C" void mb_render_sync_own_hwnd(int wid, int pw, int ph) {
  if (wid < 0 || wid >= MB_WINS) return;
  win_own_hwnd_place(render_wins[wid].own_hwnd, pw, ph, 0);
}

// The window in place's swap chain, its own where there is no composition: a flip model's, or before Windows 10 a
// blit model's (flip_chain says which, the first window's for all). For an opted-in transparent surface (opaque_ok),
// bound to its dedicated child own_hwnd so target_hwnd is never polluted with a Win32 swap chain.
// (the tests fail it on purpose: a window's own chain the system will not make)
#ifndef MB_WIN_OWN_CHAIN_REFUSED
#define MB_WIN_OWN_CHAIN_REFUSED(hwnd) 0
#endif
static int make_own_chain(HWND hwnd) {
  if (MB_WIN_OWN_CHAIN_REFUSED(hwnd)) return 0;
  HWND chain_hwnd = hwnd;
  int made_own = 0;
  if (rw->opaque_ok) {
    int had_own = rw->own_hwnd != NULL && IsWindow(rw->own_hwnd);
    chain_hwnd = win_own_hwnd_ensure(rw);
    if (!chain_hwnd) return 0;
    made_own = !had_own;
  }
  DXGI_SWAP_CHAIN_DESC1 sd = win_own_chain_desc(1);
  if (flip_chain && SUCCEEDED(dxgi_factory->CreateSwapChainForHwnd(dev, chain_hwnd, &sd, NULL, NULL, &chain))) {
    return 1;
  }
  sd = win_own_chain_desc(0);
  flip_chain = 0;
  if (SUCCEEDED(dxgi_factory->CreateSwapChainForHwnd(dev, chain_hwnd, &sd, NULL, NULL, &chain))) {
    return 1;
  }
  if (made_own) win_own_hwnd_destroy(rw);
  return 0;
}

// (`external_stop`: the warm start's word to stop, warm_exiting, which the kinds' thread of the pipeline it makes
// heeds: the host never writes the core from another thread to stop it)
static bool make_pipeline(const volatile LONG *external_stop = NULL);
static void release_pipeline(void);

static bool make_default_hardware_device(void) {
  init_render_knobs();
  if (video_support && SUCCEEDED(make_device(D3D_DRIVER_TYPE_HARDWARE, D3D11_CREATE_DEVICE_VIDEO_SUPPORT))) return true;
  return SUCCEEDED(make_device(D3D_DRIVER_TYPE_HARDWARE, 0));
}

static bool make_hardware_device_ex(bool use_preferred, bool *used_preferred_out,
                                    uint32_t *attempted_low_out, int32_t *attempted_high_out) {
  if (used_preferred_out) *used_preferred_out = false;
  if (attempted_low_out) *attempted_low_out = 0;
  if (attempted_high_out) *attempted_high_out = 0;
  init_render_knobs();
  uint32_t pref_low = 0;
  int32_t pref_high = 0;
  if (use_preferred && preferred_luid_get(&pref_low, &pref_high)) {
    if (preferred_luid_is_degraded(pref_low, pref_high)) {
      fprintf(stderr,
              "win_render: skipping degraded preferred adapter luid=0x%08lx:0x%08lx; "
              "using default hardware adapter\n",
              (unsigned long)(uint32_t)pref_high, (unsigned long)pref_low);
      fflush(stderr);
    } else {
      int rejected_sw = 0;
      IDXGIAdapter1 *adapter = find_hardware_adapter_by_luid(pref_low, pref_high, &rejected_sw);
      if (adapter) {
        HRESULT hr = E_FAIL;
        if (video_support) {
          hr = make_device_on(adapter, D3D_DRIVER_TYPE_UNKNOWN, D3D11_CREATE_DEVICE_VIDEO_SUPPORT);
        }
        if (FAILED(hr)) {
          hr = make_device_on(adapter, D3D_DRIVER_TYPE_UNKNOWN, 0);
        }
        adapter->Release();
        if (SUCCEEDED(hr)) {
          if (used_preferred_out) *used_preferred_out = true;
          if (attempted_low_out) *attempted_low_out = pref_low;
          if (attempted_high_out) *attempted_high_out = pref_high;
          return true;
        }
        fprintf(stderr,
                "win_render: preferred adapter luid=0x%08lx:0x%08lx D3D11CreateDevice failed (hr=0x%08lx); "
                "falling back to default hardware adapter\n",
                (unsigned long)(uint32_t)pref_high, (unsigned long)pref_low, (unsigned long)hr);
        fflush(stderr);
      } else if (rejected_sw) {
        fprintf(stderr,
                "win_render: preferred adapter luid=0x%08lx:0x%08lx is a software adapter; "
                "falling back to default hardware adapter\n",
                (unsigned long)(uint32_t)pref_high, (unsigned long)pref_low);
        fflush(stderr);
      } else {
        fprintf(stderr,
                "win_render: preferred adapter luid=0x%08lx:0x%08lx not found; "
                "falling back to default hardware adapter\n",
                (unsigned long)(uint32_t)pref_high, (unsigned long)pref_low);
        fflush(stderr);
      }
    }
  }
  return make_default_hardware_device();
}

// The device, with its video side where the GPU has one (a remote screen decoded and shown by the GPU, win_stream.cpp),
// else without, else WARP's. Used by WarmStart; mb_render_init runs its own 3-stage atomic sequence.
static bool make_default_or_warp_device(void) {
  if (make_default_hardware_device()) {
    initial_device_is_warp = 0;
    return true;
  }
  if (SUCCEEDED(make_device(D3D_DRIVER_TYPE_WARP, 0))) {
    initial_device_is_warp = 1;
    return true;
  }
  return false;
}

// The device and its pipeline made on a background thread once the process commits to a GUI run (mb_host_run after
// single-instance handover), while the window's thread builds the window (CreateWindowEx, icon, DPI, placement):
// neither needs the window, and they were ~125 ms of a window's start made after it, the driver loaded and the
// shaders handed to it (an RTX 4080's, 2026-11-22). Never started from a pre-main .CRT$XCU constructor: short-lived
// CLI subcommands, single-instance handovers, and early-exit paths must not spawn D3D11/WARP background threads that
// race ExitProcess / LdrShutdownProcess. mb_render_init waits for it and makes only what is of the window (its swap
// chain, the composition); a program that draws without a window (mb_render_init_offscreen: WARP's) lets what it made
// go. INVAR_NO_WARM=1: made in mb_render_init, as before.
// Always warms the default adapter so a subsequent clear/missing preferred LUID before mb_render_init() never
// inherits a stale non-default adapter.
static HANDLE warm_thread;
static bool warm_made;
static volatile LONG warm_exiting;
#ifdef MB_NO_MOONBIT_H
static HANDLE test_warm_entered_event;
static HANDLE test_warm_pause_event;
static HANDLE test_warm_wait_entered_event;
static int test_fail_warm_pipeline;
#endif
static bool warm_is_embedded_dll(void) {
  HMODULE self_mod = NULL;
  return GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            (LPCWSTR)&warm_is_embedded_dll, &self_mod) &&
         self_mod && self_mod != GetModuleHandleW(NULL);
}
static bool warm_has_device_unlocked(void) {
  AcquireSRWLockShared(&dev_lock);
  bool has = dev != NULL;
  ReleaseSRWLockShared(&dev_lock);
  return has;
}
static bool warm_is_claimed(void) {
  AcquireSRWLockShared(&warm_lock);
  bool claimed = (warm_state == WARM_CONSUMED && warm_thread == NULL);
  ReleaseSRWLockShared(&warm_lock);
  return claimed;
}
static void warm_discard_unpublished(void) {
  release_pipeline();
  AcquireSRWLockExclusive(&dev_lock);
  InterlockedExchange(&dev_published, 0);
  ID3D11DeviceContext *old_ctx = ctx;
  ID3D11Device *old_dev = dev;
  ctx = NULL;
  dev = NULL;
  initial_device_is_warp = 0;
  InterlockedIncrement64(&g_device_gen);
  ReleaseSRWLockExclusive(&dev_lock);
  if (old_ctx) old_ctx->Release();
  if (old_dev) old_dev->Release();
}
static int warm_run_body(bool join_kinds) {
#ifdef MB_NO_MOONBIT_H
  if (test_warm_entered_event) SetEvent(test_warm_entered_event);
  if (test_warm_pause_event) WaitForSingleObject(test_warm_pause_event, INFINITE);
#endif
  bool ok = false;
  if (!InterlockedCompareExchange(&warm_exiting, 0, 0) && make_default_or_warp_device()) {
    bool pipe_ok = false;
#ifdef MB_NO_MOONBIT_H
    if (!test_fail_warm_pipeline)
#endif
      pipe_ok = !InterlockedCompareExchange(&warm_exiting, 0, 0) && make_pipeline(&warm_exiting);
    if (pipe_ok) {
      if (join_kinds) win_d3d_core_wait_kinds(&d3d_core, /*close=*/true);
      if (!InterlockedCompareExchange(&warm_exiting, 0, 0)) {
        ok = true;
      } else {
        warm_discard_unpublished();
      }
    } else {
      warm_discard_unpublished();
    }
  }
  AcquireSRWLockExclusive(&warm_lock);
  bool exiting = InterlockedCompareExchange(&warm_exiting, 0, 0) != 0;
  if (ok && !exiting) {
    warm_made = true;
    warm_state = WARM_READY;
    WakeAllConditionVariable(&warm_cv);
    ReleaseSRWLockExclusive(&warm_lock);
    return 1;
  }
  ReleaseSRWLockExclusive(&warm_lock);
  if (ok) warm_discard_unpublished();
  AcquireSRWLockExclusive(&warm_lock);
  exiting = InterlockedCompareExchange(&warm_exiting, 0, 0) != 0;
  warm_made = false;
  warm_state = exiting ? WARM_SHUTDOWN : WARM_FAILED;
  WakeAllConditionVariable(&warm_cv);
  ReleaseSRWLockExclusive(&warm_lock);
  return 0;
}
static DWORD WINAPI warm_make(LPVOID) {
  (void)warm_run_body(/*join_kinds=*/false);
  return 0;
}
void mb_render_warm_start(void) {
  if (InterlockedCompareExchange(&warm_exiting, 0, 0)) return;
  // Never spawn D3D11/DXGI init threads when loaded as an embedded DLL.
  if (warm_is_embedded_dll()) return;
  const wchar_t *no = mb_win_env(L"INVAR_NO_WARM");
  if (no && *no && *no != L'0') return;
  AcquireSRWLockExclusive(&warm_lock);
  if (warm_state != WARM_IDLE || warm_thread || warm_has_device_unlocked() ||
      InterlockedCompareExchange(&warm_exiting, 0, 0)) {
    ReleaseSRWLockExclusive(&warm_lock);
    return;
  }
  warm_state = WARM_RUNNING;
  warm_thread = CreateThread(NULL, 0, warm_make, NULL, 0, NULL);
  if (!warm_thread) warm_state = WARM_IDLE;
  ReleaseSRWLockExclusive(&warm_lock);
}
int mb_render_warm_embed_sync(void) {
  if (InterlockedCompareExchange(&warm_exiting, 0, 0)) return 0;
  const wchar_t *no = mb_win_env(L"INVAR_NO_WARM");
  if (no && *no && *no != L'0') return 0;
  AcquireSRWLockExclusive(&warm_lock);
  if (warm_state != WARM_IDLE || warm_thread || warm_has_device_unlocked() ||
      InterlockedCompareExchange(&warm_exiting, 0, 0)) {
    ReleaseSRWLockExclusive(&warm_lock);
    return 0;
  }
  warm_state = WARM_RUNNING;
  ReleaseSRWLockExclusive(&warm_lock);
  return warm_run_body(/*join_kinds=*/true);
}
int mb_render_warm_embed_status(void) {
  AcquireSRWLockShared(&warm_lock);
  int st = warm_state;
  ReleaseSRWLockShared(&warm_lock);
  return st == WARM_DISCARDING ? WARM_SHUTDOWN : st;
}
int mb_render_warm_embed_wait(void) {
  AcquireSRWLockExclusive(&warm_lock);
  while (warm_state == WARM_RUNNING || warm_state == WARM_DISCARDING) {
#ifdef MB_NO_MOONBIT_H
    if (test_warm_wait_entered_event) SetEvent(test_warm_wait_entered_event);
#endif
    SleepConditionVariableSRW(&warm_cv, &warm_lock, INFINITE, 0);
  }
  int st = warm_state;
  ReleaseSRWLockExclusive(&warm_lock);
  return st;
}
void mb_render_warm_embed_discard(void) {
  AcquireSRWLockExclusive(&warm_lock);
  if (warm_state == WARM_CONSUMED) {
    ReleaseSRWLockExclusive(&warm_lock);
    return;
  }
  InterlockedExchange(&warm_exiting, 1);
  while (warm_state == WARM_RUNNING || warm_state == WARM_DISCARDING) {
    SleepConditionVariableSRW(&warm_cv, &warm_lock, INFINITE, 0);
  }
  if (warm_state == WARM_CONSUMED || (warm_state == WARM_SHUTDOWN && !warm_thread && !warm_made)) {
    ReleaseSRWLockExclusive(&warm_lock);
    return;
  }
  HANDLE th = warm_thread;
  warm_thread = NULL;
  bool made = warm_made;
  warm_made = false;
  warm_state = WARM_DISCARDING;
  ReleaseSRWLockExclusive(&warm_lock);
  if (th) {
    WaitForSingleObject(th, INFINITE);
    CloseHandle(th);
  }
  if (made) {
    warm_discard_unpublished();
  }
  AcquireSRWLockExclusive(&warm_lock);
  warm_state = WARM_SHUTDOWN;
  WakeAllConditionVariable(&warm_cv);
  ReleaseSRWLockExclusive(&warm_lock);
}
static void warm_shutdown(void) {
  AcquireSRWLockExclusive(&warm_lock);
  InterlockedExchange(&warm_exiting, 1);
  while (warm_state == WARM_RUNNING || warm_state == WARM_DISCARDING) {
    SleepConditionVariableSRW(&warm_cv, &warm_lock, INFINITE, 0);
  }
  HANDLE th = warm_thread;
  warm_thread = NULL;
  bool made = warm_made;
  warm_made = false;
  warm_state = WARM_DISCARDING;
  ReleaseSRWLockExclusive(&warm_lock);
  if (th) {
    WaitForSingleObject(th, INFINITE);
    CloseHandle(th);
  }
  win_d3d_core_join_kinds(&d3d_core);
  if (made) {
    warm_discard_unpublished();
  }
  AcquireSRWLockExclusive(&warm_lock);
  warm_state = WARM_SHUTDOWN;
  WakeAllConditionVariable(&warm_cv);
  ReleaseSRWLockExclusive(&warm_lock);
}
#ifdef MB_NO_MOONBIT_H
static void warm_test_reset(void) {
  warm_shutdown();
  AcquireSRWLockExclusive(&warm_lock);
  warm_state = WARM_IDLE;
  warm_made = false;
  warm_thread = NULL;
  InterlockedExchange(&warm_exiting, 0);
  ReleaseSRWLockExclusive(&warm_lock);
}
#endif
static struct WarmExitGuard {
  ~WarmExitGuard() {
    // Never wait on worker threads under DllMain's loader lock when loaded as an embedded DLL.
    if (warm_is_embedded_dll()) return;
    AcquireSRWLockShared(&warm_lock);
    bool active = (warm_thread != NULL || warm_state == WARM_RUNNING || warm_made);
    ReleaseSRWLockShared(&warm_lock);
    if (!active && !d3d_core.kinds_thread) return;
    warm_shutdown();
  }
} warm_exit_guard;

// What the start's thread made, once it is done (false: nothing, made here then).
// When shutdown/discard won the lock first, sets *exiting_out = true and leaves warm_made/warm_thread
// intact so the shutdown path retains ownership of cleanup.
static bool warm_taken(bool *exiting_out) {
  if (exiting_out) *exiting_out = false;
  AcquireSRWLockExclusive(&warm_lock);
  while (warm_state == WARM_RUNNING || warm_state == WARM_DISCARDING) {
    SleepConditionVariableSRW(&warm_cv, &warm_lock, INFINITE, 0);
  }
  bool exiting = (warm_state == WARM_SHUTDOWN || InterlockedCompareExchange(&warm_exiting, 0, 0) != 0);
  if (exiting) {
    ReleaseSRWLockExclusive(&warm_lock);
    if (exiting_out) *exiting_out = true;
    return false;
  }
  HANDLE th = warm_thread;
  warm_thread = NULL;
  bool got = (warm_state == WARM_READY && warm_made);
  warm_made = false;
  warm_state = WARM_CONSUMED;
  ReleaseSRWLockExclusive(&warm_lock);
  if (th) {
    WaitForSingleObject(th, INFINITE);
    CloseHandle(th);
  }
  return got;
}

// (the tests fail it on purpose: a device that is not a DXGI one)
#ifndef MB_WIN_QI_DXGI_DEVICE
#define MB_WIN_QI_DXGI_DEVICE(d, out) ((d)->QueryInterface(__uuidof(IDXGIDevice1), (void **)(out)))
#endif

static int win_finish_device_and_surface(void *hwnd, bool warm) {
  IDXGIDevice1 *xdev = NULL;
  IDXGIAdapter *adapter = NULL;
  // (each step checked, as win_device_rebuild does: a device a driver reset left half made answers none of them, and
  // what the window is drawn with is not made without the factory)
  if (!dev || FAILED(MB_WIN_QI_DXGI_DEVICE(dev, &xdev)) || !xdev) {
    fprintf(stderr, "win_render: no DXGI device\n");
    win_device_teardown();
    return 0;
  }
  if (FAILED(xdev->GetAdapter(&adapter)) || !adapter) {
    fprintf(stderr, "win_render: no DXGI adapter\n");
    xdev->Release();
    win_device_teardown();
    return 0;
  }
  device_is_software = initial_device_is_warp || win_adapter_is_software(adapter);
  render_software = device_is_software || using_warp_fallback;
  xdev->SetMaximumFrameLatency(win_device_max_frame_latency(render_software));
  if (FAILED(adapter->GetParent(__uuidof(IDXGIFactory2), (void **)&dxgi_factory)) || !dxgi_factory) {
    fprintf(stderr, "win_render: no DXGI factory\n");
    dxgi_factory = NULL;
    adapter->Release();
    xdev->Release();
    win_device_teardown();
    return 0;
  }
  flip_chain = 1;
  if (!hwnd) {
    // Embed host mode: initialize shared D3D11 device, DXGI factory, optional
    // DirectComposition device, and pipelines without creating a slot-0 swap chain.
    const wchar_t *no_dc = mb_win_env(L"INVAR_NO_DCOMP");
    if (!(no_dc && *no_dc && *no_dc != L'0') && !dcomp) {
      (void)DCompositionCreateDevice(xdev, __uuidof(IDCompositionDevice), (void **)&dcomp);
    }
    adapter->Release();
    xdev->Release();
    if (!warm && !make_pipeline()) {
      win_device_teardown();
      return 0;
    }
    return 1;
  }
  target_hwnd = (HWND)hwnd;
  if (make_composed(xdev, (HWND)hwnd)) {
    // the composition's swap chain, made at the window's size (its first buffers' view: at the first frame's size)
    fb_w = fb_h = 0;
  } else {
    make_own_chain((HWND)hwnd);
  }
  dxgi_factory->MakeWindowAssociation((HWND)hwnd, DXGI_MWA_NO_ALT_ENTER);
  adapter->Release();
  xdev->Release();
  if (!warm && !make_pipeline()) {
    win_device_teardown();
    return 0;
  }
  if (!chain) {
    win_device_teardown();
    return 0;
  }
  return 1;
}

// Notifies `ui` (outside_gpu_reset) once a replacement D3D11 device is ready after a live device
// was released; emitting on teardown would let `ui` try to recreate shaders/targets while `!dev`
// during rebuild backoff (Linux and Android also emit on recovery).
// 0: no device has stood yet; 1: one stands; 2: one stood and was let go of (the app is owed a word once the next stands)
static void (*win_gpu_reset_cb)(void) = NULL;
static int gpu_reset_state = 0;

extern "C" void mb_render_set_gpu_reset_cb(void (*fn)(void)) {
  win_gpu_reset_cb = fn;
}

static void win_gpu_reset_mark_lost(void) {
  if (gpu_reset_state == 1) gpu_reset_state = 2;
}

static void win_gpu_reset_on_device_ready(void) {
  int owed = gpu_reset_state == 2;
  gpu_reset_state = 1;
  if (owed && win_gpu_reset_cb) win_gpu_reset_cb();
}

int mb_render_init(void *hwnd) {
  bool warm_exited = false;
  bool warm = warm_taken(&warm_exited);
  if (warm_exited) return 0;
  is_offscreen_mode = 0;
  using_warp_fallback = 0;
  warp_hw_probe_at_ms = 0;
  init_render_knobs();
  uint32_t pref_low = 0;
  int32_t pref_high = 0;
  bool pref_set = preferred_luid_get(&pref_low, &pref_high);
  bool pref_want_hw = false;
  bool saw_hw_device = false;
  bool tried_pref_luid = false;
  uint32_t tried_low = 0;
  int32_t tried_high = 0;
  bool did_teardown = false;
  int ok = 0;

  if (warm && dev) {
    if (pref_set) {
      if (preferred_luid_is_degraded(pref_low, pref_high)) {
        pref_want_hw = true;
      } else if (device_matches_luid(dev, pref_low, pref_high)) {
        pref_want_hw = !win_device_is_software(dev);
      } else {
        int rejected_sw = 0;
        IDXGIAdapter1 *want = find_hardware_adapter_by_luid(pref_low, pref_high, &rejected_sw);
        if (want) {
          want->Release();
          win_device_teardown();
          warm = false;
          did_teardown = true;
          pref_want_hw = true;
        } else if (rejected_sw) {
          fprintf(stderr,
                  "win_render: preferred adapter luid=0x%08lx:0x%08lx is a software adapter; "
                  "keeping warmed default adapter\n",
                  (unsigned long)(uint32_t)pref_high, (unsigned long)pref_low);
          fflush(stderr);
          pref_want_hw = false;
        } else {
          fprintf(stderr,
                  "win_render: preferred adapter luid=0x%08lx:0x%08lx not found; "
                  "keeping warmed default adapter\n",
                  (unsigned long)(uint32_t)pref_high, (unsigned long)pref_low);
          fflush(stderr);
          pref_want_hw = true;
        }
      }
    }
    if (warm) {
      ok = win_finish_device_and_surface(hwnd, true);
      if (!ok) {
        did_teardown = true;
        warm = false;
      }
    }
  }

  // Cold-start 3-stage atomic sequence (preferred hardware -> default hardware -> WARP).
  if (!ok && pref_set) {
    if (preferred_luid_is_degraded(pref_low, pref_high)) {
      fprintf(stderr,
              "win_render: skipping degraded preferred adapter luid=0x%08lx:0x%08lx; "
              "using default hardware adapter\n",
              (unsigned long)(uint32_t)pref_high, (unsigned long)pref_low);
      fflush(stderr);
      pref_want_hw = true;
    } else {
      int rejected_sw = 0;
      IDXGIAdapter1 *adapter = find_hardware_adapter_by_luid(pref_low, pref_high, &rejected_sw);
      if (adapter) {
        pref_want_hw = true;
        HRESULT hr = E_FAIL;
        if (video_support) {
          hr = make_device_on(adapter, D3D_DRIVER_TYPE_UNKNOWN, D3D11_CREATE_DEVICE_VIDEO_SUPPORT);
        }
        if (FAILED(hr)) {
          hr = make_device_on(adapter, D3D_DRIVER_TYPE_UNKNOWN, 0);
        }
        adapter->Release();
        if (SUCCEEDED(hr)) {
          saw_hw_device = true;
          initial_device_is_warp = 0;
          tried_pref_luid = true;
          tried_low = pref_low;
          tried_high = pref_high;
          ok = win_finish_device_and_surface(hwnd, false);
          if (ok) {
            preferred_luid_clear_degraded(pref_low, pref_high);
          } else {
            did_teardown = true;
            preferred_luid_mark_degraded(pref_low, pref_high);
            fprintf(stderr,
                    "win_render: preferred adapter luid=0x%08lx:0x%08lx failed pipeline/surface init; "
                    "falling back to default hardware adapter\n",
                    (unsigned long)(uint32_t)pref_high, (unsigned long)pref_low);
            fflush(stderr);
          }
        } else {
          fprintf(stderr,
                  "win_render: preferred adapter luid=0x%08lx:0x%08lx D3D11CreateDevice failed (hr=0x%08lx); "
                  "falling back to default hardware adapter\n",
                  (unsigned long)(uint32_t)pref_high, (unsigned long)pref_low, (unsigned long)hr);
          fflush(stderr);
        }
      } else if (rejected_sw) {
        fprintf(stderr,
                "win_render: preferred adapter luid=0x%08lx:0x%08lx is a software adapter; "
                "falling back to default hardware adapter\n",
                (unsigned long)(uint32_t)pref_high, (unsigned long)pref_low);
        fflush(stderr);
        pref_want_hw = false;
      } else {
        fprintf(stderr,
                "win_render: preferred adapter luid=0x%08lx:0x%08lx not found; "
                "falling back to default hardware adapter\n",
                (unsigned long)(uint32_t)pref_high, (unsigned long)pref_low);
        fflush(stderr);
        pref_want_hw = true;
      }
    }
  }

  if (!ok && !(tried_pref_luid && default_adapter_matches_luid(tried_low, tried_high))) {
    if (make_default_hardware_device()) {
      if (!win_device_is_software(dev)) saw_hw_device = true;
      initial_device_is_warp = 0;
      ok = win_finish_device_and_surface(hwnd, false);
      if (!ok) did_teardown = true;
    }
  }

  if (!ok) {
    if (SUCCEEDED(make_device(D3D_DRIVER_TYPE_WARP, 0))) {
      initial_device_is_warp = 1;
      ok = win_finish_device_and_surface(hwnd, false);
      if (!ok) did_teardown = true;
    } else {
      fprintf(stderr, "no Direct3D 11 device\n");
    }
  }

  if (ok && device_is_software && (pref_want_hw || saw_hw_device)) {
    initial_device_is_warp = 0;
    device_is_software = 0;
    using_warp_fallback = 1;
    render_software = 1;
    warp_hw_probe_at_ms = win_preferred_now_ms() + 60000ULL;
  }

  if (ok) {
    win_device_publish();
    if (did_teardown) {
      mb_views_device_restored();
      mb_stream_device_restored();
    }
    mb_image_device_restored();
    win_gpu_reset_on_device_ready();
  }
  return ok;
}

// Window `wid` of the run beside the first (win_app.c win_open), its HWND made: its swap chain as the first's is (in the
// composition, the views under it, where the first's is), nothing drawn in it yet. Window 0 put back in place after.
static int allow_opaque_clear_env(void) {
  const wchar_t *v = mb_win_env(L"INVAR_ALLOW_OPAQUE_CLEAR");
  return (v && *v && *v != L'0') ? 1 : 0;
}

int mb_render_open_ex(int wid, void *hwnd, int clear_bg) {
  if (wid <= 0 || wid >= MB_WINS) return 0;
  if (!dev || !dxgi_factory) {
    // During TDR recovery backoff, still register the window slot so win_device_rebuild() creates its swap chain.
    if (dev_lost_streak > 0 || dev_lost_until_ms > 0) {
      RenderWin *back = rw;
      rw = &render_wins[wid];
      render_win_fresh(rw);
      target_hwnd = (HWND)hwnd;
      rw->clear = clear_bg ? 1 : 0;
      rw->strict_clear = clear_bg ? 1 : 0;
      rw->opaque_ok = clear_bg == 2;
      rw->never_opaque = clear_bg == 3;
      rw = back;
      return 1;
    }
    return 0;
  }
  RenderWin *back = rw;
  rw = &render_wins[wid];
  render_win_fresh(rw);
  target_hwnd = (HWND)hwnd;
  rw->clear = clear_bg ? 1 : 0;
  rw->strict_clear = clear_bg ? 1 : 0;
  rw->opaque_ok = clear_bg == 2;
  rw->never_opaque = clear_bg == 3;
  int ok = 0;
  if (dcomp) {
    ok = make_composed(NULL, (HWND)hwnd);
    if (ok) fb_w = fb_h = 0;
  }
  if (!ok) {
    // Transparent (clear_bg) surfaces strictly require a DirectComposition
    // premultiplied-alpha swap chain (even on desktop WARP fallback). Only
    // allow opaque HWND swap-chain fallback when clear_bg == 0, the surface
    // opted in (clear_bg == 2: its composed chain tried again on its backoff
    // and taken back once made), or an explicit headless test opt-in
    // (`INVAR_ALLOW_OPAQUE_CLEAR=1`) is set on a surface without `never_opaque`.
    if (!clear_bg || rw->opaque_ok || (!rw->never_opaque && allow_opaque_clear_env())) {
      ok = make_own_chain((HWND)hwnd);
      if (ok && rw->opaque_ok) win_chain_wait_from(win_now_qpc_ms());
    }
  }
  if (ok) dxgi_factory->MakeWindowAssociation((HWND)hwnd, DXGI_MWA_NO_ALT_ENTER);
  rw->composed_shown = ok ? 1 + render_win_composed(rw) : 0;
  rw = back;
  return ok;
}

static mb_embed_tex_ready_fn ext_tex_ready_cb = NULL;
static uint64_t g_ext_tex_next_gen = 1;
static uint64_t g_ext_tex_next_serial = 0;

#ifdef MB_NO_MOONBIT_H
static HRESULT (*test_ext_acquire_override_fn)(int slot_idx, uint64_t gen) = NULL;
static HRESULT test_ensure_canvas_hr_override = S_OK;
static HRESULT test_ext_slot_alloc_hr_override = S_OK;
#endif

static void win_ext_sync_monotonic(RenderWin *w) {
  if (!w) return;
  if (w->ext_ring.next_gen > g_ext_tex_next_gen) g_ext_tex_next_gen = w->ext_ring.next_gen;
  else w->ext_ring.next_gen = g_ext_tex_next_gen;
  if (w->ext_ring.next_serial > g_ext_tex_next_serial) g_ext_tex_next_serial = w->ext_ring.next_serial;
  else w->ext_ring.next_serial = g_ext_tex_next_serial;
}

static void win_ext_slot_free(ExtTexSlot *s) {
  if (!s) return;
  if (s->mutex) { s->mutex->Release(); s->mutex = NULL; }
  if (s->tex) { s->tex->Release(); s->tex = NULL; }
  if (s->nt_handle) { CloseHandle(s->nt_handle); s->nt_handle = NULL; }
}

static void win_ext_slots_free_all(RenderWin *w) {
  if (!w) return;
  for (int i = 0; i < MB_WIN_SHARED_TEX_SLOTS; i++) {
    win_ext_slot_free(&w->ext_slots[i]);
  }
  win_ext_sync_monotonic(w);
  mb_win_shared_tex_reset_slots(&w->ext_ring);
  win_ext_sync_monotonic(w);
}

static int win_ext_slot_alloc(RenderWin *w, int slot_idx, int pw, int ph) {
  if (!w || !dev || slot_idx < 0 || slot_idx >= MB_WIN_SHARED_TEX_SLOTS || pw <= 0 || ph <= 0) {
    return 0;
  }
  ExtTexSlot *s = &w->ext_slots[slot_idx];
  win_ext_slot_free(s);
  D3D11_TEXTURE2D_DESC desc = {};
  desc.Width = (UINT)pw;
  desc.Height = (UINT)ph;
  desc.MipLevels = 1;
  desc.ArraySize = 1;
  desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
  desc.SampleDesc.Count = 1;
  desc.Usage = D3D11_USAGE_DEFAULT;
  desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
  desc.MiscFlags = D3D11_RESOURCE_MISC_SHARED_NTHANDLE | D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX;

  ID3D11Texture2D *tex = NULL;
  HRESULT hr = S_OK;
#ifdef MB_NO_MOONBIT_H
  if (FAILED(test_ext_slot_alloc_hr_override)) {
    hr = test_ext_slot_alloc_hr_override;
    test_ext_slot_alloc_hr_override = S_OK;
  } else
#endif
  {
    hr = dev->CreateTexture2D(&desc, NULL, &tex);
  }
  if (FAILED(hr) || !tex) {
    mb_win_shared_tex_alloc_failed(&w->ext_ring, slot_idx);
    if (is_device_lost_hr(hr)) win_handle_device_lost();
    return 0;
  }
  IDXGIResource1 *res1 = NULL;
  hr = tex->QueryInterface(__uuidof(IDXGIResource1), (void **)&res1);
  if (FAILED(hr) || !res1) {
    tex->Release();
    mb_win_shared_tex_alloc_failed(&w->ext_ring, slot_idx);
    if (is_device_lost_hr(hr)) win_handle_device_lost();
    return 0;
  }
  HANDLE nt_handle = NULL;
  hr = res1->CreateSharedHandle(NULL, DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE, NULL, &nt_handle);
  res1->Release();
  if (FAILED(hr) || !nt_handle) {
    tex->Release();
    mb_win_shared_tex_alloc_failed(&w->ext_ring, slot_idx);
    if (is_device_lost_hr(hr)) win_handle_device_lost();
    return 0;
  }
  IDXGIKeyedMutex *mutex = NULL;
  hr = tex->QueryInterface(__uuidof(IDXGIKeyedMutex), (void **)&mutex);
  if (FAILED(hr) || !mutex) {
    CloseHandle(nt_handle);
    tex->Release();
    mb_win_shared_tex_alloc_failed(&w->ext_ring, slot_idx);
    if (is_device_lost_hr(hr)) win_handle_device_lost();
    return 0;
  }
  s->tex = tex;
  s->mutex = mutex;
  s->nt_handle = nt_handle;
  win_ext_sync_monotonic(w);
  uint64_t allocated_gen = mb_win_shared_tex_alloc_done(&w->ext_ring, slot_idx, pw, ph);
  win_ext_sync_monotonic(w);
  return allocated_gen != 0;
}

static int win_ext_tex_commit(int *out_slot,
                              void **out_handle,
                              uint64_t *out_gen,
                              int *out_pw,
                              int *out_ph,
                              uint64_t *out_serial) {
  if (!rw || !rw->external_tex || !dev || !ctx || !canvas || fb_w <= 0 || fb_h <= 0) {
    if (rw) rw->last_presented = 0;
    return 0;
  }
  if (!ext_tex_ready_cb) {
    // Do not consume ring slots or mark the frame shown while no host callback is registered.
    rw->ext_publish_pending = 1;
    rw->last_presented = 0;
    return 0;
  }
  ID3D11Device *dev_before = dev;
  uint32_t rb_before = dev_rebuild_count;
  uint32_t exclude_mask = 0u;
  int saw_transient_mutex_fail = 0;
  for (int attempt = 0; attempt < MB_WIN_SHARED_TEX_SLOTS; attempt++) {
    int need_alloc = 0;
    int slot_idx = mb_win_shared_tex_pick_slot_excluding(&rw->ext_ring, fb_w, fb_h, exclude_mask, &need_alloc);
    if (slot_idx < 0) {
      rw->ext_publish_pending = 1;
      rw->last_presented = 0;
      if (saw_transient_mutex_fail) mb_host_wake_after(4.0);
      return 0;
    }
    if (need_alloc || !rw->ext_slots[slot_idx].tex || !rw->ext_slots[slot_idx].mutex ||
        !rw->ext_slots[slot_idx].nt_handle) {
      if (!win_ext_slot_alloc(rw, slot_idx, fb_w, fb_h)) {
        rw->last_presented = 0;
        // Abort immediately if the D3D11 device was torn down/rebuilt (canvas is now NULL).
        if (!dev || dev != dev_before || dev_rebuild_count != rb_before || !canvas) return 0;
        exclude_mask |= (1u << slot_idx);
        saw_transient_mutex_fail = 1;
        continue;
      }
      win_ext_sync_monotonic(rw);
    }
    ExtTexSlot *s = &rw->ext_slots[slot_idx];
    HRESULT hr_acq = S_OK;
#ifdef MB_NO_MOONBIT_H
    if (test_ext_acquire_override_fn) {
      hr_acq = test_ext_acquire_override_fn(slot_idx, rw->ext_ring.slots[slot_idx].gen);
      if (hr_acq == S_OK) hr_acq = s->mutex->AcquireSync(0, 0);
    } else
#endif
    {
      hr_acq = s->mutex->AcquireSync(0, 0);
    }
    if (hr_acq == WAIT_ABANDONED) {
      // Per DXGI contract, an abandoned keyed mutex leaves the shared surface in an
      // inconsistent state: discard and recreate the texture/mutex instead of ReleaseSync.
      win_ext_slot_free(s);
      mb_win_shared_tex_alloc_failed(&rw->ext_ring, slot_idx);
      if (!win_ext_slot_alloc(rw, slot_idx, fb_w, fb_h)) {
        rw->last_presented = 0;
        if (!dev || dev != dev_before || dev_rebuild_count != rb_before || !canvas) return 0;
        exclude_mask |= (1u << slot_idx);
        saw_transient_mutex_fail = 1;
        continue;
      }
      win_ext_sync_monotonic(rw);
      s = &rw->ext_slots[slot_idx];
#ifdef MB_NO_MOONBIT_H
      if (test_ext_acquire_override_fn) {
        hr_acq = test_ext_acquire_override_fn(slot_idx, rw->ext_ring.slots[slot_idx].gen);
        if (hr_acq == S_OK) hr_acq = s->mutex->AcquireSync(0, 0);
      } else
#endif
      {
        hr_acq = s->mutex->AcquireSync(0, 0);
      }
    }
    if (hr_acq != S_OK) {
      if (is_device_lost_hr(hr_acq)) {
        rw->last_presented = 0;
        win_handle_device_lost();
        return 0;
      }
      if (hr_acq == WAIT_ABANDONED) {
        win_ext_slot_free(s);
        mb_win_shared_tex_alloc_failed(&rw->ext_ring, slot_idx);
      }
      exclude_mask |= (1u << slot_idx);
      saw_transient_mutex_fail = 1;
      continue;
    }
    if (!dev || !ctx || !canvas || dev != dev_before || dev_rebuild_count != rb_before) {
      (void)s->mutex->ReleaseSync(0);
      rw->last_presented = 0;
      return 0;
    }
    D3D11_BOX box = {0, 0, 0, (UINT)fb_w, (UINT)fb_h, 1};
    ctx->CopySubresourceRegion(s->tex, 0, 0, 0, 0, canvas, 0, &box);
    HRESULT hr_rel = s->mutex->ReleaseSync(0);
    ctx->Flush();
    if (FAILED(hr_rel)) {
      rw->last_presented = 0;
      if (is_device_lost_hr(hr_rel)) {
        win_handle_device_lost();
        return 0;
      }
      win_ext_slot_free(s);
      mb_win_shared_tex_alloc_failed(&rw->ext_ring, slot_idx);
      exclude_mask |= (1u << slot_idx);
      saw_transient_mutex_fail = 1;
      continue;
    }
    win_ext_sync_monotonic(rw);
    uint64_t gen = rw->ext_ring.slots[slot_idx].gen;
    uint64_t serial = mb_win_shared_tex_commit(&rw->ext_ring, slot_idx);
    win_ext_sync_monotonic(rw);
    rw->ext_publish_pending = 0;
    rw->last_presented = 1;
    rw->swap_needs_full = 0;
    rw->commit_owed = 0;
    if (out_slot) *out_slot = slot_idx;
    if (out_handle) *out_handle = (void *)s->nt_handle;
    if (out_gen) *out_gen = gen;
    if (out_pw) *out_pw = fb_w;
    if (out_ph) *out_ph = fb_h;
    if (out_serial) *out_serial = serial;
    return 1;
  }
  rw->ext_publish_pending = 1;
  rw->last_presented = 0;
  if (saw_transient_mutex_fail) mb_host_wake_after(4.0);
  return 0;
}

int mb_render_open_texture(int wid, int pw, int ph, int clear_bg) {
  if (wid <= 0 || wid >= MB_WINS) return 0;
  if (!dev && dev_lost_streak == 0 && dev_lost_until_ms == 0) return 0;
  RenderWin *back = rw;
  rw = &render_wins[wid];
  win_ext_slots_free_all(rw);
  render_win_fresh(rw);
  rw->external_tex = 1;
  rw->ext_publish_pending = 0;
  rw->clear = clear_bg ? 1 : 0;
  rw->strict_clear = clear_bg ? 1 : 0;
  fb_w = pw > 0 ? pw : 1;
  fb_h = ph > 0 ? ph : 1;
  mb_win_shared_tex_init_from(&rw->ext_ring, g_ext_tex_next_gen, g_ext_tex_next_serial);
  rw = back;
  return 1;
}

int mb_render_set_texture_ready_callback(mb_embed_tex_ready_fn fn) {
  ext_tex_ready_cb = fn;
  if (!fn) return 0;
  int any_ext = 0;
  for (int k = 1; k < MB_WINS; k++) {
    if (render_wins[k].external_tex) {
      render_wins[k].shown_ok = 0;
      render_wins[k].ext_publish_pending = 0;
      any_ext = 1;
    }
  }
  return any_ext;
}

int mb_render_release_texture_slot(int wid, int slot_idx, uint64_t gen, uint64_t frame_serial) {
  if (wid <= 0 || wid >= MB_WINS) return 0;
  RenderWin *w = &render_wins[wid];
  if (!w->external_tex) return 0;
  int released = mb_win_shared_tex_release(&w->ext_ring, slot_idx, gen, frame_serial);
  if (released && w->ext_publish_pending) {
    w->ext_publish_pending = 0;
    return 1;
  }
  return 0;
}

int mb_render_open(int wid, void *hwnd) {
  return mb_render_open_ex(wid, hwnd, 0);
}

// What window `wid` kept let go of, as it closes (its views taken off it first: win_views.cpp mb_views_forget): the
// next window given its number starts as none was drawn.
// ---- a window's frames in flight (win_flight.h) ----
// Each frame that submits work ends with one pixel of what it was drawn into (its canvas, or the swap chain's buffer
// for a frame drawn straight into it: win_fence_mark) copied into a 1x1 staging texture, its fence; it is drawn when
// the texture maps. Asked without waiting (Map, DO_NOT_WAIT), never with GetData: on WARP a
// GetData asked while the rasterizer is busy yields the thread for as long as 253 ms (measured), a Map under 0.1 ms.
#ifndef MB_WIN_FENCE_MAP
#define MB_WIN_FENCE_MAP(c, t, m) ((c)->Map((t), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, (m)))
#endif
// a fence's limit (ms; mb_win_flight_limit_ms unless a test gives one)
static double win_fence_limit_ms = -1.0;
static int win_fence_poll(RenderWin *w);

// what the fences saw since last asked (mb_render_flight_counts): frames presented, Presents refused, fences let go of
// at their limit
static int flight_presented, flight_refused, flight_released;
// the same by window, and how long its fences took from marked to read (ms) since last asked (INVAR_FLIGHT_TRACE)
static int flight_presented_w[MB_WINS], flight_refused_w[MB_WINS], fence_reads_w[MB_WINS], flight_held_ad_w[MB_WINS];
static double fence_read_min_w[MB_WINS], fence_read_max_w[MB_WINS];

static void win_fence_free_win(RenderWin *w) {
  if (!w) return;
  for (int i = 0; i < 2; i++) {
    if (w->fence_stg[i]) w->fence_stg[i]->Release();
    w->fence_stg[i] = NULL;
  }
  w->fence_dev = NULL;
  w->fence_head = w->fence_n = 0;
}

static void win_fence_free_all(void) {
  for (int k = 0; k < MB_WINS; k++) win_fence_free_win(&render_wins[k]);
}

// A 1x1 staging texture `like` reads into (its format).
static ID3D11Texture2D *fence_stg_make(ID3D11Texture2D *like) {
  if (!like || !dev) return NULL;
  D3D11_TEXTURE2D_DESC td;
  like->GetDesc(&td);
  td.Width = td.Height = 1;
  td.MipLevels = td.ArraySize = 1;
  td.SampleDesc.Count = 1;
  td.SampleDesc.Quality = 0;
  td.Usage = D3D11_USAGE_STAGING;
  td.BindFlags = 0;
  td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
  td.MiscFlags = 0;
  ID3D11Texture2D *t = NULL;
  if (FAILED(dev->CreateTexture2D(&td, NULL, &t))) return NULL;
  return t;
}

// One pixel of `res` (written last by what is to be waited for) copied into `stg`: data the device can give only
// once that work is drawn.
static void fence_copy(ID3D11Texture2D *stg, ID3D11Resource *res) {
  D3D11_BOX box = {0, 0, 0, 1, 1, 1};
  ctx->CopySubresourceRegion(stg, 0, 0, 0, 0, res, 0, &box);
}

// ---- what a closed window drew with, let go of once the device is done with it ----
// A swap chain or a texture released while the device still has work to draw holds the thread till it is drawn (WARP:
// d3d10warp!UMDevice::DestroyResource waits on FlushAllRenderingTasks, the whole device's, 50 s seen behind a queue of
// full-screen frames). A closed window's (cloaked already, no one sees it) are kept here with the newest fence of its
// frames in flight, handed over as it closes (mb_render_forget; none in flight: let go of at once), and let go of once
// that fence maps (mb_render_reap: asked only while some are kept, by the window's loop, its embedded tick and a
// wake while idle, each beat for a grave's first second and a second at most after, mb_render_graves_ask_in_ms; never
// waiting), with no limit. A ninth closed while eight are kept lets the oldest go at
// once. The device going (teardown, a rebuild) or the process ending lets them all go.
//
// Nothing that draws frames ever waits for them: no window's frame is held for a closed window's resources (an
// invariant, win_vbuf_test 23c8: a fence that never maps keeps them, the frames going on). What it costs, said here as
// it is: on a software adapter, letting them go once their own fence maps still waits for the rest of the device's
// work in flight then, which the gate keeps to a frame a window (a closed window's resources taking longer than
// MB_WIN_SLOW_SAY_MS to let go of are said on the log), and where D3D11 puts the destruction off to its deletion pool
// that same wait falls in the next call on the context instead, which may be another window's frame; on a GPU it waits
// for nothing.
#define MB_GRAVES 8
struct Grave {
  IUnknown **obj;
  int n, cap;
  ID3D11Texture2D *stg;
  ID3D11Device *stg_dev;
  double put_at;
  int used;
};
static Grave graves[MB_GRAVES];

static void grave_release(Grave *g) {
  for (int i = 0; i < g->n; i++)
    if (g->obj[i]) g->obj[i]->Release();
  free(g->obj);
  if (g->stg) g->stg->Release();
  memset(g, 0, sizeof *g);
}

static void grave_put(Grave *g, IUnknown *o) {
  if (!o) return;
  if (g->n == g->cap) {
    int ncap = g->cap ? g->cap * 2 : 32;
    IUnknown **grown = (IUnknown **)realloc(g->obj, (size_t)ncap * sizeof *grown);
    if (!grown) {
      o->Release();  // (no memory to keep it: let go of now, as before)
      return;
    }
    g->obj = grown;
    g->cap = ncap;
  }
  g->obj[g->n++] = o;
}

// Whether any grave is kept: the window's loop then comes back a beat on, to let it go (win_app.c).
extern "C" int mb_render_graves_kept(void) {
  for (int i = 0; i < MB_GRAVES; i++)
    if (graves[i].used) return 1;
  return 0;
}

// How soon the kept graves are asked again (ms; -1 none kept), the display's beat `beat_ms`: the soonest of
// mb_win_grave_ask_in_ms over how long each was kept (a fence that never maps: once a second, not every beat).
extern "C" double mb_render_graves_ask_in_ms(double beat_ms) {
  double now = win_now_qpc_ms(), least = -1.0;
  for (int i = 0; i < MB_GRAVES; i++) {
    if (!graves[i].used) continue;
    double kept = graves[i].put_at > 0.0 ? now - graves[i].put_at : 0.0;
    double in = mb_win_grave_ask_in_ms(kept < 0.0 ? 0.0 : kept, beat_ms);
    if (least < 0.0 || in < least) least = in;
  }
  return least;
}

// A grave let go of now, how long that took said on the log past MB_WIN_SLOW_SAY_MS (a software adapter's release
// waiting for the rest of the device's work in flight).
static void grave_let_go(Grave *g) {
  double t0 = win_now_qpc_ms();
  grave_release(g);
  double took = win_now_qpc_ms() - t0;
  if (took >= MB_WIN_SLOW_SAY_MS) {
    fprintf(stderr, "win: a closed window's resources took %.0f ms to let go adapter=\"%ls\"\n", took, adapter_said);
    fflush(stderr);
  }
}

// Each kept grave whose own fence maps (any answer but WAS_STILL_DRAWING: drawn, or the device gone) let go of; none
// waited for, none past any limit.
extern "C" void mb_render_reap(void) {
  for (int i = 0; i < MB_GRAVES; i++) {
    Grave *g = &graves[i];
    if (!g->used) continue;
    if (g->stg && ctx && g->stg_dev == dev) {
      D3D11_MAPPED_SUBRESOURCE m;
      HRESULT hr = MB_WIN_FENCE_MAP(ctx, g->stg, &m);
      if (hr == S_OK) ctx->Unmap(g->stg, 0);
      if (hr == DXGI_ERROR_WAS_STILL_DRAWING) continue;
    }
    grave_let_go(g);
  }
}

// All kept let go of at once: the device itself going (teardown, a rebuild), nothing of it to wait for after.
static void graves_release_all(void) {
  for (int i = 0; i < MB_GRAVES; i++) grave_release(&graves[i]);
}

// A grave for a closed window's: a free one, else the oldest let go of now (eight windows closed within one frame).
static Grave *grave_take(void) {
  mb_render_reap();
  int used[MB_GRAVES];
  double at[MB_GRAVES];
  for (int i = 0; i < MB_GRAVES; i++) {
    used[i] = graves[i].used;
    at[i] = graves[i].put_at;
  }
  Grave *g = &graves[mb_win_grave_slot(used, at, MB_GRAVES)];
  if (g->used) grave_let_go(g);
  g->used = 1;
  return g;
}

void mb_render_forget(int wid) {
  if (wid <= 0 || wid >= MB_WINS) return;
  RenderWin *back = rw;
  rw = &render_wins[wid];
  win_ext_slots_free_all(rw);
  Grave *g = grave_take();
  // (its fence: the newest of its frames in flight, handed over with when it was marked; none in flight, none to wait
  // for: its frames' fences say all it drew is drawn)
  if (win_fence_poll(rw) > 0) {
    int i = (rw->fence_head + rw->fence_n - 1) % 2;
    g->stg = rw->fence_stg[i];
    g->stg_dev = rw->fence_dev;
    g->put_at = rw->fence_at[i];
    rw->fence_stg[i] = NULL;
  }
  if (g->put_at <= 0.0) g->put_at = win_now_qpc_ms();
  grave_put(g, canvas_rtv);
  grave_put(g, canvas);
  for (int i = 0; i < 2; i++) {
    grave_put(g, rw->ad_tex[i].srv);
    grave_put(g, rw->ad_tex[i].rt);
    grave_put(g, rw->ad_tex[i].t);
    grave_put(g, rw->veil_tex[i].srv);
    grave_put(g, rw->veil_tex[i].rt);
    grave_put(g, rw->veil_tex[i].t);
  }
  grave_put(g, rw->ad_peak_tex.srv);
  grave_put(g, rw->ad_peak_tex.rt);
  grave_put(g, rw->ad_peak_tex.t);
  grave_put(g, rtv);
  if (dtarget) dtarget->SetRoot(NULL);
  if (dcanvas) dcanvas->SetContent(NULL);
  release_panel_clip(rw);
  if (droot) {
    droot->RemoveAllVisuals();
    droot->Release();
  }
  if (dunder) {
    dunder->RemoveAllVisuals();
    dunder->Release();
  }
  if (dcanvas) dcanvas->Release();
  grave_put(g, chain);
  grave_put(g, rw->own_held);
  rw->own_held = NULL;
  // Destroy own_hwnd synchronously (never store HWND in Grave, where delayed reap could hit a recycled HWND).
  win_own_hwnd_destroy(rw);
  if (dtarget) dtarget->Release();
  if (dcomp) dcomp->Commit();
  if (vbuf) {
    if (ctx) {
      ID3D11Buffer *no_vb = NULL;
      UINT z = 0;
      ctx->IASetVertexBuffers(0, 1, &no_vb, &z, &z);
    }
    grave_put(g, vbuf);
  }
  free(last_inst);
  free(rw->next_inst);
  win_fence_free_win(rw);
  // (the device's state left naming none of its views)
  if (ctx) {
    ctx->OMSetRenderTargets(0, NULL, NULL);
    ctx->Flush();
  }
  // (nothing of it in flight: let go of now, as before)
  if (!g->stg) grave_let_go(g);
  render_win_fresh(rw);
  rw = back == &render_wins[wid] ? &render_wins[0] : back;
}

void *mb_render_views_visual_of(int wid) {
  if (wid < 0 || wid >= MB_WINS) return NULL;
  RenderWin *back = rw;
  rw = &render_wins[wid];
  IDCompositionVisual *v = dunder;
  rw = back;
  return v;
}

int mb_render_views_retrying(int wid) {
  return wid >= 0 && wid < MB_WINS && render_wins[wid].chain_wait_at > 0.0;
}

// The shaders, buffers, atlas and states every target is drawn with (the window's, the offscreen one).
static void blur_layers_release(void);
static void win_layers_release(void);
static ID3D11Buffer *layer_vbuf;
static size_t layer_vbuf_cap;
static ID3D11Buffer *custom_cb;

static void gpu_q_free(void);

static void graves_release_all(void);

static void release_pipeline(void) {
  graves_release_all();
  gpu_q_free();
  win_fence_free_all();
  if (finish_q) {
    finish_q->Release();
    finish_q = NULL;
    finish_q_dev = NULL;
  }
  // (glyphs queued for the atlas let go of with it: a device made anew has an atlas of its own, drawn again)
  atlas_puts_n = 0;
  atlas_px_len = 0;
  // (the kinds' thread stopped and done before what it publishes into is let go of)
  win_d3d_core_release(&d3d_core);
  if (d3d_passes.bl_comp_vbuf) { d3d_passes.bl_comp_vbuf->Release(); d3d_passes.bl_comp_vbuf = NULL; }
  if (layer_vbuf) { layer_vbuf->Release(); layer_vbuf = NULL; layer_vbuf_cap = 0; }
  if (custom_cb) { custom_cb->Release(); custom_cb = NULL; }
  if (atlas_srv) { atlas_srv->Release(); atlas_srv = NULL; }
  if (atlas) { atlas->Release(); atlas = NULL; }
}

// The glyphs' atlas made `pages` pages (each side square, RGBA), and its view: a Texture2DArray's however
// many pages, as the shader takes it.
static bool atlas_make(int side, int pages, ID3D11Texture2D **tex, ID3D11ShaderResourceView **srv) {
  *tex = NULL;
  *srv = NULL;
  D3D11_TEXTURE2D_DESC td = {};
  td.Width = td.Height = (UINT)side;
  td.MipLevels = 1;
  td.ArraySize = (UINT)pages;
  td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
  td.SampleDesc.Count = 1;
  td.Usage = D3D11_USAGE_DEFAULT;
  td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
  if (FAILED(dev->CreateTexture2D(&td, NULL, tex)) || !*tex) return false;
  D3D11_SHADER_RESOURCE_VIEW_DESC vd = {};
  vd.Format = td.Format;
  vd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DARRAY;
  vd.Texture2DArray.MostDetailedMip = 0;
  vd.Texture2DArray.MipLevels = 1;
  vd.Texture2DArray.FirstArraySlice = 0;
  vd.Texture2DArray.ArraySize = (UINT)pages;
  if (FAILED(dev->CreateShaderResourceView(*tex, &vd, srv)) || !*srv) {
    (*tex)->Release();
    *tex = NULL;
    return false;
  }
  return true;
}

static void atlas_occ_drop_from(int from);
// (win_text.cpp / win_image.cpp / win_stream.cpp: device-lost notifications on TDR rebuild)
extern "C" void mb_atlas_lost(void);
extern "C" void mb_image_device_lost(void);
extern "C" void mb_stream_device_lost(void);

#ifdef MB_NO_MOONBIT_H
extern "C" void invar_win_dump_shader_inputs(FILE *f) {
  win_d3d_core_dump_shader_inputs(f);
}
#endif

static bool make_pipeline(const volatile LONG *external_stop) {
#ifdef MB_NO_MOONBIT_H
  if (test_fail_pipeline_count > 0) {
    test_fail_pipeline_count--;
    return false;
  }
#endif
  // (those of a device before, if there was one, let go once made)
  release_pipeline();
  WinD3DCoreOpts opts = {};
  opts.cache_dir_fn = shader_dir_get;
  opts.ignore_baked = shader_ignore_baked_env();
#ifdef MB_NO_MOONBIT_H
  // (a test host's: its workers never read the shared mb_win_env buffer)
  wchar_t require_baked[2];
  opts.require_baked =
      GetEnvironmentVariableW(L"INVAR_REQUIRE_BAKED", require_baked, 2) == 1 && require_baked[0] == L'1';
#endif
  // (the kinds' own pixel shaders on the core's thread: until they are made, the one for any kind draws them)
  opts.async_kinds = true;
  opts.stats = &shader_stats;
  opts.external_stop = external_stop;
  if (!win_d3d_core_init(&d3d_core, dev, &opts)) return false;

  // (a device made anew has its atlas anew, one page: what it held is drawn again, its generation moved on)
  atlas_side = atlas_initial_side();
  if (!atlas_make(atlas_side, 1, &atlas, &atlas_srv)) {
    fprintf(stderr, "win_render: glyph atlas texture/SRV creation failed\n");
    release_pipeline();
    return false;
  }
  if (!external_stop) {
    atlas_pages_n = 1;
    atlas_occ_drop_from(0);
    mb_atlas_lost();
  }
  return true;
}

void *mb_render_device(void) {
  AcquireSRWLockShared(&dev_lock);
  ID3D11Device *d =
      (InterlockedCompareExchange(&dev_published, 0, 0) && !InterlockedCompareExchange(&dev_dying, 0, 0)) ? dev : NULL;
  ReleaseSRWLockShared(&dev_lock);
  return d;
}
void *mb_render_device_acquire(uint64_t *gen_out) {
  AcquireSRWLockShared(&dev_lock);
  ID3D11Device *d =
      (InterlockedCompareExchange(&dev_published, 0, 0) && !InterlockedCompareExchange(&dev_dying, 0, 0)) ? dev : NULL;
  if (d) d->AddRef();
  uint64_t gen = (uint64_t)InterlockedCompareExchange64(&g_device_gen, 0, 0);
  ReleaseSRWLockShared(&dev_lock);
  if (gen_out) *gen_out = gen;
  return d;
}
void *mb_render_device_and_context_acquire(void **ctx_out, uint64_t *gen_out) {
  AcquireSRWLockShared(&dev_lock);
  ID3D11Device *d = (InterlockedCompareExchange(&dev_published, 0, 0) &&
                     !InterlockedCompareExchange(&dev_dying, 0, 0) && dev && ctx)
                        ? dev
                        : NULL;
  ID3D11DeviceContext *c = d ? ctx : NULL;
  if (d) d->AddRef();
  if (c) c->AddRef();
  uint64_t gen = (uint64_t)InterlockedCompareExchange64(&g_device_gen, 0, 0);
  ReleaseSRWLockShared(&dev_lock);
  if (ctx_out) *ctx_out = c;
  if (gen_out) *gen_out = gen;
  return d;
}
uint64_t mb_render_device_gen(void) {
  return (uint64_t)InterlockedCompareExchange64(&g_device_gen, 0, 0);
}
void *mb_render_context(void) {
  AcquireSRWLockShared(&dev_lock);
  ID3D11DeviceContext *c =
      (InterlockedCompareExchange(&dev_published, 0, 0) && !InterlockedCompareExchange(&dev_dying, 0, 0)) ? ctx : NULL;
  ReleaseSRWLockShared(&dev_lock);
  return c;
}

void *mb_render_dcomp(void) { return dcomp; }
void *mb_render_views_visual(void) { return dunder; }
#ifndef MB_WIN_DCOMP_COMMIT
#define MB_WIN_DCOMP_COMMIT(dc) ((dc)->Commit())
#endif
void mb_render_commit(void) {
  if (dcomp) MB_WIN_DCOMP_COMMIT(dcomp);
}

// A view placed (win_views.cpp apply_place) is committed with the frame that paints its hole where it now is: just
// after that frame's Present, both then taken by the same composition. Committed as it was placed, the view moved a
// frame ahead of its hole while a list scrolled, the window's black showing along its edge in the hole (2026-10-29).
static bool commit_after_present;
void mb_render_commit_with_frame(void) {
  commit_after_present = true;
  rw->commit_owed = 1;
  mb_host_request_frame();
}
void mb_render_commit_soon(void) {
  if (!commit_after_present) mb_render_commit();
}
static void commit_presented(void) {
  if (!commit_after_present) return;
  commit_after_present = false;
  mb_render_commit();
}

// The surface in place, its visual's content taken off (mb_render_clear_visual), with a frame of its own just presented
// (`hr`, that Present's result) into its chain: the chain put back on the visual, committed by the commit_presented
// that follows (one commit: the content back and that frame together, never the frame shown before it). Only a frame
// presented and seen (not occluded) puts it back: one refused, failed, occluded or never presented (nothing drawn) keeps
// it off, so what the chain held before is never seen; the next frame then drawn whole (shown_ok 0) does it.
static void win_visual_reattach(HRESULT hr) {
  if (!rw->visual_cleared || !dcanvas || !chain) return;
  if (!SUCCEEDED(hr) || hr == DXGI_STATUS_OCCLUDED) return;
  if (FAILED(dcanvas->SetContent(chain))) {
    rw->shown_ok = 0;
    rw->swap_needs_full = 1;
    return;
  }
  rw->visual_cleared = 0;
  commit_after_present = true;
}

static void ensure_canvas(int tw, int th);

// What a surface whose visual was just taken off (mb_render_clear_visual) alone holds, given back at once: its canvas,
// its vertex buffer, its present retry and fences, and its swap chain's buffers taken to 16x16 (cleared and presented,
// so the composition lets go of the full-size one: its visual has no content). Its next frame sizes the chain back
// (mb_render_set_size) and is drawn whole before the visual gets its content back (win_visual_reattach). The pipeline's
// targets and views unbound and the context flushed whatever else is shown, or D3D11 kept the buffers till the next
// frame drew (a host closing a popup over a still window: about 21 MiB held). 0 where the device was lost on the way.
static int win_clear_visual_trim(void) {
  if (!target_hwnd || !dev || !ctx) return 1;
  ID3D11Buffer *null_vb[1] = {NULL};
  UINT zero_stride[1] = {0}, zero_off[1] = {0};
  ID3D11ShaderResourceView *null_srvs[8] = {};
  ctx->IASetVertexBuffers(0, 1, null_vb, zero_stride, zero_off);
  ctx->PSSetShaderResources(0, 8, null_srvs);
  ctx->VSSetShaderResources(0, 8, null_srvs);
  ctx->OMSetRenderTargets(0, NULL, NULL);
  ensure_canvas(0, 0);
  if (vbuf) vbuf->Release(), vbuf = NULL;
  vbuf_cap = 0;
  win_present_retry_reset(rw);
  win_fence_free_win(rw);
  if (chain && (fb_w > 16 || fb_h > 16 || chain_w > 16 || chain_h > 16)) {
    if (rtv) rtv->Release(), rtv = NULL;
    HRESULT hr = chain->ResizeBuffers(0, 16, 16, DXGI_FORMAT_UNKNOWN, 0);
    if (is_device_lost_hr(hr)) return 0;
    // (a resize refused otherwise: its size left as it was, so its next frame sizes it again (mb_render_set_size, no
    // rtv: never taken as the size it has))
    if (FAILED(hr)) {
      ctx->Flush();
      return 1;
    }
    fb_w = fb_h = chain_w = chain_h = 16;
    ID3D11Texture2D *back_tex = NULL;
    hr = chain->GetBuffer(0, __uuidof(ID3D11Texture2D), (void **)&back_tex);
    if (is_device_lost_hr(hr)) return 0;
    if (SUCCEEDED(hr)) {
      hr = dev->CreateRenderTargetView(back_tex, NULL, &rtv);
      back_tex->Release();
      if (is_device_lost_hr(hr)) return 0;
    }
    if (rtv) {
      float clear[4] = {0, 0, 0, 0};
      ctx->ClearRenderTargetView(rtv, clear);
      if (is_device_lost_hr(chain->Present(0, 0))) return 0;
    }
    ctx->OMSetRenderTargets(0, NULL, NULL);
  }
  ctx->Flush();
  return 1;
}

// The times IDXGIDevice3::Trim() was called (mb_render_trim*, mb_render_clear_visual): counted for the tests.
static uint32_t dxgi3_trim_count = 0;

// Whether a window of the run other than `wid` is on screen now (shown, not minimized, its visual not taken off).
static int win_other_visible(int wid, SIZE *glass = NULL) {
  RenderWin *back = rw;
  int any = 0;
  for (int k = 0; k < MB_WINS; k++) {
    rw = &render_wins[k];
    if (k == wid || !target_hwnd || rw->visual_cleared || !IsWindowVisible(target_hwnd) || IsIconic(target_hwnd))
      continue;
    any = 1;
    if (!glass || !rw->has_glass) continue;
    if (fb_w > glass->cx) glass->cx = fb_w;
    if (fb_h > glass->cy) glass->cy = fb_h;
  }
  rw = back;
  return any;
}

static void win_clear_shared(int w, int h);

int mb_render_clear_visual(int wid) {
  if (wid < 0 || wid >= MB_WINS || !dcomp) return 0;
  RenderWin *back = rw;
  rw = &render_wins[wid];
  int ok = 0, lost = 0, trim = 0;
  if (dcanvas && dtarget && chain && !rw->external_tex && SUCCEEDED(dcanvas->SetContent(NULL))) {
    rw->visual_cleared = 1;
    // (its next frame drawn whole and presented even if it is the one shown: nothing of it is on screen now)
    rw->present_unskipped = 1;
    rw->swap_needs_full = 1;
    rw->shown_ok = 0;
    rw->present_pending = 0;
    // (an own chain kept on screen as it came back to its composed one: shown no more either)
    if (rw->own_held) win_own_held_release(rw);
    ok = 1;
    // (the content taken off committed first: the composition lets go of the chain before its buffers are resized
    // and presented, never composing them meanwhile)
    mb_render_commit();
    rw->has_glass = 0;
    SIZE glass = {};
    int other = win_other_visible(wid, &glass);
    win_clear_shared(glass.cx, glass.cy);
    size_t buffer_bytes = (size_t)chain_w * chain_h * 4;
    lost = !win_clear_visual_trim();
    // Over a still window the driver can retain the released pages even after Flush. Keep its caches
    // warm for small popups and refused resizes; trim on a successful shrink of a MiB or more per buffer.
    trim = !other || (buffer_bytes >= 1024 * 1024 && chain_w == 16 && chain_h == 16);
  }
  rw = back;
  if (lost) {
    win_handle_device_lost();
    return ok;
  }
  if (trim && dev) {
    IDXGIDevice3 *dxgi3 = NULL;
    if (SUCCEEDED(dev->QueryInterface(__uuidof(IDXGIDevice3), (void **)&dxgi3)) && dxgi3) {
      dxgi3->Trim();
      dxgi3_trim_count++;
      dxgi3->Release();
    }
  }
  return ok;
}

void mb_render_set_top_offset(int px) {
  if (px < 0) px = 0;
  if (!rw || rw->top_offset_px == px) return;
  rw->top_offset_px = px;
  rw->top_offset_dirty = 1;
  rw->swap_needs_full = 1;
}

void mb_render_set_size(int pw, int ph, double w, double h, double scale) {
  vw = w;
  vh = h;
  vscale = scale;
  win_own_hwnd_place(rw->own_hwnd, pw, ph, 0);
  if (rw->external_tex) {
    if (pw > 0 && ph > 0 && (pw != fb_w || ph != fb_h)) {
      fb_w = pw;
      fb_h = ph;
      canvas_ok = 0;
      rw->shown_ok = 0;
      rw->swap_needs_full = 1;
    }
    return;
  }
  int win_resizing = rw_is_resizing(rw);
  int can_bucket = (dcomp && dcanvas && win_resizing);
  int exact_ok = (pw == fb_w && ph == fb_h && rtv != NULL &&
                  (win_resizing || (chain_w == pw && chain_h == ph)));
  if (!dev || !ctx || !chain || exact_ok) return;
  int target_w = pw, target_h = ph;
  // During interactive live resize OR an active embedded resize burst (`win_resizing`), keep a
  // 256px-bucketed grow-only swap chain. Once live resize ends (`WM_EXITSIZEMOVE`) or the
  // embedded resize burst settles (180 ms reconcile), `win_resizing` clears and the next frame
  // reconciles back to exact (pw, ph) so partial-damage Present1 dirty rects remain active.
  int need_resize = mb_win_embed_plan_bucket_size(
      pw, ph, chain_w, chain_h, rtv != NULL, can_bucket, /*shrink_margin=*/0,
      D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION, &target_w, &target_h);
  if (!need_resize) {
    update_panel_clip(rw, pw, ph);
    ensure_canvas(0, 0);
    fb_w = pw;
    fb_h = ph;
    rw->shown_ok = 0;
    rw->swap_needs_full = 1;
    win_present_retry_reset(rw);
    return;
  }
  if (!rtv || target_w != chain_w || target_h != chain_h) {
    if (rtv) rtv->Release();
    rtv = NULL;
    ctx->OMSetRenderTargets(0, NULL, NULL);
    ensure_canvas(0, 0);
    if (!can_bucket) blur_layers_release();
    resize_buffers_total++;
    HRESULT hr = chain->ResizeBuffers(0, (UINT)target_w, (UINT)target_h, DXGI_FORMAT_UNKNOWN, 0);
    if (FAILED(hr) && !is_device_lost_hr(hr) && (target_w != pw || target_h != ph)) {
      target_w = pw;
      target_h = ph;
      resize_buffers_total++;
      hr = chain->ResizeBuffers(0, (UINT)pw, (UINT)ph, DXGI_FORMAT_UNKNOWN, 0);
    }
    if (is_device_lost_hr(hr)) {
      chain_w = 0;
      chain_h = 0;
      fb_w = pw;
      fb_h = ph;
      win_handle_device_lost();
      return;
    }
    if (SUCCEEDED(hr)) {
      ID3D11Texture2D *back = NULL;
      if (SUCCEEDED(chain->GetBuffer(0, __uuidof(ID3D11Texture2D), (void **)&back))) {
        dev->CreateRenderTargetView(back, NULL, &rtv);
        back->Release();
      }
      chain_w = target_w;
      chain_h = target_h;
    } else {
      chain_w = 0;
      chain_h = 0;
    }
  } else {
    ensure_canvas(0, 0);
  }
  fb_w = pw;
  fb_h = ph;
  update_panel_clip(rw, pw, ph);
  rw->shown_ok = 0;
  rw->swap_needs_full = 1;
  win_present_retry_reset(rw);
  if (dcomp) {
    commit_after_present = true;
    rw->commit_owed = 1;
  }
}

static uint64_t g_atlas_overwrite_seq = 0;
// each page's occupied texels: per 512 square of it (grid × grid), a lazy 1-bit bitmap (32 KiB a touched square)
static uint64_t **g_atlas_occ[MB_ATLAS_PAGES_MOST];
static int g_atlas_occ_grid = 0;
static int32_t g_atlas_occ_gen = 0;
static int g_atlas_occ_has_gen = 0;

static void atlas_occ_free_page(int p) {
  if (p < 0 || p >= MB_ATLAS_PAGES_MOST || !g_atlas_occ[p]) return;
  int total = g_atlas_occ_grid * g_atlas_occ_grid;
  for (int i = 0; i < total; i++) free(g_atlas_occ[p][i]);
  free(g_atlas_occ[p]);
  g_atlas_occ[p] = NULL;
}

// The pages from `from` on gone: what was in them is no one's.
static void atlas_occ_drop_from(int from) {
  for (int p = from < 0 ? 0 : from; p < MB_ATLAS_PAGES_MOST; p++) atlas_occ_free_page(p);
}

static void atlas_occ_reset(int32_t gen) {
  int total = g_atlas_occ_grid * g_atlas_occ_grid;
  for (int p = 0; p < MB_ATLAS_PAGES_MOST; p++) {
    if (!g_atlas_occ[p]) continue;
    for (int i = 0; i < total; i++)
      if (g_atlas_occ[p][i]) memset(g_atlas_occ[p][i], 0, 512 * 8 * sizeof(uint64_t));
  }
  g_atlas_occ_gen = gen;
  g_atlas_occ_has_gen = 1;
}

// Marks the texels x, y, w × h of page `page` occupied. Normal glyph appends land on fresh texels (returns 0,
// preserving partial redraw and other windows' same_as_shown); any overwrite of an occupied region returns 1 to bump
// g_atlas_overwrite_seq. A page's grid is the page side's, fixed while the atlas is: pages added keep the others'.
static int atlas_occ_mark(int page, int x, int y, int w, int h) {
  int32_t gen = mb_atlas_gen_now();
  int grid = (mb_atlas_size + 511) >> 9;
  if (grid <= 0 || page < 0 || page >= MB_ATLAS_PAGES_MOST) return 1;
  if (grid != g_atlas_occ_grid) {
    // (a page side other than the bitmaps were made for: the atlas made anew, what was marked no one's)
    atlas_occ_drop_from(0);
    g_atlas_occ_grid = grid;
    g_atlas_occ_gen = gen;
    g_atlas_occ_has_gen = 1;
  } else if (!g_atlas_occ_has_gen || gen != g_atlas_occ_gen) {
    atlas_occ_reset(gen);
  }
  if (!g_atlas_occ[page]) {
    g_atlas_occ[page] = (uint64_t **)calloc((size_t)grid * (size_t)grid, sizeof(uint64_t *));
    if (!g_atlas_occ[page]) return 1;
  }
  uint64_t **plots = g_atlas_occ[page];
  int overlap = 0;
  int px0 = x >> 9, px1 = (x + w - 1) >> 9;
  int py0 = y >> 9, py1 = (y + h - 1) >> 9;
  for (int py = py0; py <= py1; py++) {
    int gy0 = py << 9;
    int ly0 = y > gy0 ? y - gy0 : 0;
    int ly1 = (y + h) < (gy0 + 512) ? (y + h - gy0) : 512;
    for (int px = px0; px <= px1; px++) {
      int idx = py * grid + px;
      uint64_t *bits = plots[idx];
      if (!bits) {
        bits = (uint64_t *)calloc(512 * 8, sizeof(uint64_t));
        if (!bits) return 1;
        plots[idx] = bits;
      }
      int gx0 = px << 9;
      int lx0 = x > gx0 ? x - gx0 : 0;
      int lx1 = (x + w) < (gx0 + 512) ? (x + w - gx0) : 512;
      int w0 = lx0 >> 6, w1 = (lx1 - 1) >> 6;
      for (int ly = ly0; ly < ly1; ly++) {
        uint64_t *row = bits + (size_t)ly * 8;
        for (int wi = w0; wi <= w1; wi++) {
          int b0 = (wi == w0) ? (lx0 & 63) : 0;
          int b1 = (wi == w1) ? (((lx1 - 1) & 63) + 1) : 64;
          uint64_t hi = (b1 == 64) ? ~0ULL : ((1ULL << b1) - 1ULL);
          uint64_t lo = (b0 == 0) ? 0ULL : ((1ULL << b0) - 1ULL);
          uint64_t mask = hi & ~lo;
          if (row[wi] & mask) overlap = 1;
          row[wi] |= mask;
        }
      }
    }
  }
  return overlap;
}

// The window renderer moves the text generation on itself (mb_atlas_lost, its device made anew): it counts no losses
// of its own for win_text.cpp's mb_host_atlas_generation, and its atlas keeps what was put until the app puts again.
extern "C" int32_t mb_render_atlas_lost_bumps(void) { return 0; }
extern "C" int32_t mb_render_atlas_rearm_bumps(void) { return 0; }
extern "C" void mb_render_atlas_reset(void) {}
static int atlas_grow_refused_side;
static int atlas_grow_backoff_ms;
static ULONGLONG atlas_grow_retry_at_ms;

// Whether x, y, w × h lies in one page the atlas has (y: page * side + where on it).
extern "C" int mb_atlas_fits(int x, int y, int w, int h) {
  // (each bound taken apart before any sum, so a place or size near INT_MAX is refused, never wrapped round)
  if (mb_atlas_size <= 0 || w <= 0 || h <= 0 || w > mb_atlas_size || h > mb_atlas_size || x < 0 || y < 0) return 0;
  int page = y / mb_atlas_size, ly = y - page * mb_atlas_size;
  return page < atlas_pages_n && x <= mb_atlas_size - w && ly <= mb_atlas_size - h;
}

// Glyphs put in the atlas before the next draw, queued (atlas_flush puts them in, as encode_rects begins): those on one
// shelf one after the other (same page and top, the next 1 px past the last, within one 512 px plot: hostapi's
// atlas.pion places them so) put in with one UpdateSubresource of the strip they make, not one each.
static int atlas_updates;  // UpdateSubresource calls made for the atlas (read by the tests)

// (1 put in; 0 where there is no atlas to put it in)
static int atlas_put_now(int page, int x, int y, int w, int h, const void *rgba) {
  // (a page the atlas no longer has, its device made anew since it was queued: nothing)
  if (!ctx || !atlas || page < 0 || page >= atlas_pages_n) return 0;
  atlas_updates++;
  D3D11_BOX box = {(UINT)x, (UINT)y, 0, (UINT)(x + w), (UINT)(y + h), 1};
  ctx->UpdateSubresource(atlas, D3D11CalcSubresource(0, (UINT)page, 1), &box, rgba, (UINT)w * 4, 0);
  return 1;
}

// What is queued for the atlas put in it (before anything draws from it, or its texture is made anew).
static void atlas_flush(void) {
  if (atlas_puts_n == 0) return;
  if (!ctx || !atlas) {
    atlas_puts_n = 0;
    atlas_px_len = 0;
    return;
  }
  int i = 0;
  while (i < atlas_puts_n) {
    AtlasPut first = atlas_puts[i];
    int plot_x = first.x >> 9;
    int j = i + 1;
    int right = first.x + first.w;
    int h = first.h;
    while (j < atlas_puts_n) {
      AtlasPut g = atlas_puts[j];
      if (g.page != first.page || g.y != first.y || g.x != right + 1 || (g.x >> 9) != plot_x) break;
      right = g.x + g.w;
      if (g.h > h) h = g.h;
      j++;
    }
    if (j - i == 1) {
      atlas_put_now(first.page, first.x, first.y, first.w, first.h, atlas_px_buf + first.off);
    } else {
      int w = right - first.x;
      size_t bytes = (size_t)w * (size_t)h * 4;
      if (bytes > atlas_row_cap) {
        size_t cap = bytes <= (SIZE_MAX / 2) ? bytes * 2 : bytes;
        uint8_t *grown = (uint8_t *)realloc(atlas_row_buf, cap);
        if (!grown && cap != bytes) {
          cap = bytes;
          grown = (uint8_t *)realloc(atlas_row_buf, cap);
        }
        if (grown) {
          atlas_row_buf = grown;
          atlas_row_cap = cap;
        }
      }
      if (atlas_row_buf && atlas_row_cap >= bytes) {
        // (the strip's texels no glyph of it covers, the 1 px between them and under shorter ones, clear: the shelf's
        // room, no glyph's)
        memset(atlas_row_buf, 0, bytes);
        for (int k = i; k < j; k++) {
          AtlasPut g = atlas_puts[k];
          int ox = g.x - first.x;
          const uint8_t *src = atlas_px_buf + g.off;
          size_t row_bytes = (size_t)g.w * 4;
          for (int r = 0; r < g.h; r++)
            memcpy(atlas_row_buf + ((size_t)r * (size_t)w + (size_t)ox) * 4, src + (size_t)r * row_bytes, row_bytes);
        }
        atlas_put_now(first.page, first.x, first.y, w, h, atlas_row_buf);
      } else {
        for (int k = i; k < j; k++) {
          AtlasPut g = atlas_puts[k];
          atlas_put_now(g.page, g.x, g.y, g.w, g.h, atlas_px_buf + g.off);
        }
      }
    }
    i = j;
  }
  atlas_puts_n = 0;
  atlas_px_len = 0;
}

static bool atlas_replace(int side, int n) {
  // (what is queued for the pages kept put in first: copied with them)
  atlas_flush();
  ID3D11Texture2D *t = NULL;
  ID3D11ShaderResourceView *v = NULL;
  if (!atlas_make(side, n, &t, &v)) {
    if (side > 0) {
      if (atlas_grow_refused_side) {
        ULONGLONG now = GetTickCount64();
        if (!atlas_grow_retry_at_ms || now >= atlas_grow_retry_at_ms) {
          atlas_grow_backoff_ms = atlas_grow_backoff_ms ? (atlas_grow_backoff_ms < 8000 ? atlas_grow_backoff_ms * 2 : 16000) : 500;
          atlas_grow_retry_at_ms = now + (ULONGLONG)atlas_grow_backoff_ms;
          mb_host_wake_after((double)atlas_grow_backoff_ms + 16.0);
        }
      }
      if (!atlas_grow_refused_side || side < atlas_grow_refused_side) atlas_grow_refused_side = side;
    }
    return false;
  }
  int keep = n < atlas_pages_n ? n : atlas_pages_n;
  for (int i = 0; i < keep; i++)
    ctx->CopySubresourceRegion(t, D3D11CalcSubresource(0, (UINT)i, 1), 0, 0, 0, atlas,
                               D3D11CalcSubresource(0, (UINT)i, 1), NULL);
  ID3D11ShaderResourceView *none = NULL;
  ctx->PSSetShaderResources(0, 1, &none);
  atlas_srv->Release();
  atlas->Release();
  atlas = t;
  atlas_srv = v;
  atlas_side = side;
  if (atlas_grow_refused_side && side >= atlas_grow_refused_side) {
    atlas_grow_refused_side = 0;
    atlas_grow_backoff_ms = 0;
    atlas_grow_retry_at_ms = 0;
    mb_atlas_lost();
    mb_host_request_frame();
  }
  return true;
}

int mb_atlas_upload(int x, int y, int w, int h, const void *rgba) {
  // (a region outside the atlas or empty, or no atlas or device to put it in (made anew, or not yet): its occupancy
  // unknown, so every window's next frame drawn again, and refused: the caller asks again, win_text.cpp put_refused)
  if (!atlas || !ctx || !rgba || !mb_atlas_fits(x, y, w, h)) {
    g_atlas_overwrite_seq++;
    return 0;
  }
  int page = y / mb_atlas_size, ly = y - page * mb_atlas_size;
  if (x + w > atlas_side || ly + h > atlas_side) {
    int side = atlas_side;
    while (x + w > side || ly + h > side) side *= 2;
    if (!atlas_replace(side, 1)) {
      g_atlas_overwrite_seq++;
      return 0;
    }
  }
  if (atlas_occ_mark(page, x, ly, w, h)) g_atlas_overwrite_seq++;
  size_t bytes = (size_t)w * (size_t)h * 4;
  // Bound both the pixel queue and the descriptors (even for a stream of 1x1 puts).
  // UpdateSubresource takes its own copy, so an oversized put needs no staging at all.
  if (bytes > atlas_batch_bytes - atlas_px_len || atlas_puts_n >= 4096) atlas_flush();
  if (bytes > atlas_batch_bytes) return atlas_put_now(page, x, ly, w, h, rgba);
  // (no room to queue it: what is queued put in first, then this, in order)
  if (atlas_puts_n == atlas_puts_cap) {
    int cap = atlas_puts_cap ? atlas_puts_cap * 2 : 128;
    AtlasPut *grown = (AtlasPut *)realloc(atlas_puts, (size_t)cap * sizeof *atlas_puts);
    if (!grown) {
      atlas_flush();
      return atlas_put_now(page, x, ly, w, h, rgba);
    }
    atlas_puts = grown;
    atlas_puts_cap = cap;
  }
  if (atlas_px_len + bytes > atlas_px_cap) {
    size_t need = atlas_px_len + bytes;
    size_t cap = atlas_px_cap ? atlas_px_cap : ((size_t)1 << 16);
    while (cap < need) cap *= 2;
    uint8_t *grown = (uint8_t *)realloc(atlas_px_buf, cap);
    if (!grown) {
      atlas_flush();
      return atlas_put_now(page, x, ly, w, h, rgba);
    }
    atlas_px_buf = grown;
    atlas_px_cap = cap;
  }
  memcpy(atlas_px_buf + atlas_px_len, rgba, bytes);
  atlas_puts[atlas_puts_n++] = {page, x, ly, w, h, atlas_px_len};
  atlas_px_len += bytes;
  return 1;
}

static WinD3DPasses *win_passes(void);

// Glass's own textures let go of: the levels (made again at the size the next capture needs, its blur the same to the
// byte), the slots' blurs (made again as they are next seen) and every window's adaptive state.
static void glass_free(void) {
  win_d3d_passes_glass_free_shared(win_passes());
  if (!ctx) return;
  for (int k = 0; k < MB_WINS; k++) win_d3d_surface_state_release(&render_wins[k]);
}

static void blur_layers_release(void) { win_d3d_passes_blur_layers_release(win_passes()); }

// Glass's levels (as big as the largest capture yet) let go of once this many frames in a row drew no glass (a sheet
// closed, the composer gone): held on, they are tens of MB at a window's size.
#define MB_GLASS_IDLE 180

static void glass_idle_tick(void) {
  int any_glass = d3d_passes.glass_drawn;
  if (!any_glass) {
    for (int k = 0; k < MB_WINS; k++) {
      if (render_wins[k].has_glass) {
        any_glass = 1;
        break;
      }
    }
  }
  if (any_glass) d3d_passes.glass_idle_frames = 0;
  else if (d3d_passes.glass_idle_frames < MB_GLASS_IDLE && ++d3d_passes.glass_idle_frames == MB_GLASS_IDLE && d3d_passes.lv_w > 0) glass_free();
  d3d_passes.glass_drawn = 0;
}

// A still window may never advance glass_idle_tick. Keep its adaptive history even when the
// shared scratch textures grew past what any remaining glass surface can use.
static void win_clear_shared(int w, int h) {
  bool drop_glass = !w || !h || d3d_passes.lv_w > w || d3d_passes.lv_h > h || d3d_passes.lens_w > w || d3d_passes.lens_h > h;
  bool drop_blur = !w || !h || d3d_passes.bl_w > w || d3d_passes.bl_h > h || d3d_passes.bl_py_w > w || d3d_passes.bl_py_h > h;
  if (drop_glass) {
    win_d3d_passes_glass_free_shared(win_passes());
    d3d_passes.glass_idle_frames = 0;
  }
  if (drop_blur) blur_layers_release();
  if (drop_glass || drop_blur) {
    if (layer_vbuf) layer_vbuf->Release(), layer_vbuf = NULL;
    layer_vbuf_cap = 0;
  }
}

// Physical-pixel offscreen tile layers (MB_LAYER_TEX + id): lazily allocated B8G8R8A8_UNORM or R16G16B16A16_FLOAT texture + RTV + SRV.
struct MBWinLayer {
  int32_t id;
  ID3D11Texture2D *t;
  ID3D11RenderTargetView *rt;
  ID3D11ShaderResourceView *srv;
  int pw, ph;
  int is_f16, mipmaps;
};
static MBWinLayer *win_layers;
static int win_layers_n, win_layers_cap;

struct MBWinCustomShader {
  int32_t id;
  char *src;
  ID3D11PixelShader *ps;
};
// The conversion is a runtime pass, independent of the baked startup shaders.
static char capture_source[] =
    "float4 invar_frag(float2 uv) {\n"
    "  float3 v = saturate(invar_tex0(uv).rgb * invar_u(0).x);\n"
    "  float3 hi = 1.055 * pow(v, 1.0 / 2.4) - 0.055;\n"
    "  return float4(lerp(v * 12.92, hi, step(0.0031308, v)), 1.0);\n"
    "}\n";
static MBWinCustomShader capture_shader = {0, capture_source, NULL};
extern "C" void mb_render_set_capture_device_hook(void (*fn)(int)) { capture_device_changed = fn; }

static MBWinCustomShader *win_shaders;
static int win_shaders_n, win_shaders_cap;

static WinD3DMeshPipe win_mesh_pipe;
static ID3D11Buffer *win_mesh_vb;
static size_t win_mesh_vb_cap;
static ID3D11Buffer *win_mesh_ib;
static size_t win_mesh_ib_cap;

static mb_gpu3d_exec win_gpu3d_exec;
static void win_gpu3d_teardown(void);
static inline void win_layer_tex_dropped(int32_t id) {
  if (win_gpu3d_exec.dev > 0) mb_gpu3d_exec_invalidate_layer(&win_gpu3d_exec, id);
}

static ID3D11ShaderResourceView *mb_layer_srv(int id) {
  if (id <= 0 || id >= (MB_LAYER_DEPTH_TEX - MB_LAYER_TEX)) return NULL;
  for (int i = 0; i < win_layers_n; i++)
    if (win_layers[i].id == id) return win_layers[i].srv;
  return NULL;
}

static void win_layers_release(void) {
  if (capture_shader.ps) {
    capture_shader.ps->Release();
    capture_shader.ps = NULL;
  }
  if (ctx) {
    ID3D11ShaderResourceView *none[4] = {NULL, NULL, NULL, NULL};
    ctx->PSSetShaderResources(0, 4, none);
    ctx->VSSetShaderResources(0, 3, none);
  }
  for (int i = 0; i < win_layers_n; i++) {
    win_layer_tex_dropped(win_layers[i].id);
    if (win_layers[i].srv) win_layers[i].srv->Release();
    if (win_layers[i].rt) win_layers[i].rt->Release();
    if (win_layers[i].t) win_layers[i].t->Release();
  }
  free(win_layers);
  win_layers = NULL;
  win_layers_n = win_layers_cap = 0;
  for (int i = 0; i < win_shaders_n; i++) {
    if (win_shaders[i].ps) {
      win_shaders[i].ps->Release();
      win_shaders[i].ps = NULL;
    }
  }
  if (win_mesh_pipe.vs) { win_mesh_pipe.vs->Release(); win_mesh_pipe.vs = NULL; }
  if (win_mesh_pipe.ps) { win_mesh_pipe.ps->Release(); win_mesh_pipe.ps = NULL; }
  if (win_mesh_pipe.il) { win_mesh_pipe.il->Release(); win_mesh_pipe.il = NULL; }
  if (win_mesh_pipe.cb) { win_mesh_pipe.cb->Release(); win_mesh_pipe.cb = NULL; }
  if (win_mesh_vb) { win_mesh_vb->Release(); win_mesh_vb = NULL; }
  win_mesh_vb_cap = 0;
  if (win_mesh_ib) { win_mesh_ib->Release(); win_mesh_ib = NULL; }
  win_mesh_ib_cap = 0;
  if (win_mesh_pipe.rs) { win_mesh_pipe.rs->Release(); win_mesh_pipe.rs = NULL; }
  for (int i = 0; i < 7; i++) {
    if (win_mesh_pipe.blend[i]) { win_mesh_pipe.blend[i]->Release(); win_mesh_pipe.blend[i] = NULL; }
  }
}

// What drawing holds beyond the frames given back (a window minimized or hidden: win_app.c): glass's levels,
// transient shape-segment & layer vertex buffers, every hidden/minimized window's canvas/vbuf/swapchain, and
// IDXGIDevice3::Trim() once no window remains visible on screen. `hiding_hwnd` (if non-NULL) is treated as hidden
// even when WS_VISIBLE has not been cleared yet (Win32 sends WM_SHOWWINDOW(FALSE) before clearing WS_VISIBLE).
// When `force_all` is non-zero (display off / session locked / system suspended), every window's transient GPU
// resources (glass/blur/canvas/vbuf/queries) are trimmed and IDXGIDevice3::Trim() runs, while visible non-iconic
// windows keep their swap chain intact so waking the display never flashes a 16x16 or black frame.
// The windows whose frames it made void (`1u << k`): each whose swap chain it set out to take to 16x16, its bit set
// before ResizeBuffers, so the bit says the buffer a frame began on is gone, not that the resize succeeded (every
// window on a device lost on the way).
static uint32_t win_render_trim_impl(void *hiding_hwnd, int force_all) {
  if (ctx) {
    // Unbind transient IA/VS/PS/OM slots before releasing COM pointers so D3D11 drops its internal references
    // immediately instead of holding GPU memory until the next frame rebinds those slots.
    ID3D11Buffer *null_vb[1] = {NULL};
    UINT zero_stride[1] = {0}, zero_off[1] = {0};
    ctx->IASetVertexBuffers(0, 1, null_vb, zero_stride, zero_off);
    ID3D11ShaderResourceView *null_srvs[8] = {};
    ctx->PSSetShaderResources(0, 8, null_srvs);
    ctx->VSSetShaderResources(0, 8, null_srvs);
    ctx->OMSetRenderTargets(0, NULL, NULL);
  }
  glass_free();
  blur_layers_release();
  d3d_passes.glass_idle_frames = 0;
  if (layer_vbuf) layer_vbuf->Release(), layer_vbuf = NULL;
  layer_vbuf_cap = 0;
  RenderWin *back = rw;
  int any_visible = 0;
  int any_chain_trimmed = 0;
  uint32_t trimmed = 0;
  for (int k = 0; k < MB_WINS; k++) {
    rw = &render_wins[k];
    if (!target_hwnd) {
      if (is_offscreen_mode && k == 0) {
        ensure_canvas(0, 0);
        if (vbuf) vbuf->Release(), vbuf = NULL;
        vbuf_cap = 0;
        rw->shown_ok = 0;
        rw->swap_needs_full = 1;
      }
      continue;
    }
    int hidden = (hiding_hwnd && target_hwnd == (HWND)hiding_hwnd) || !IsWindowVisible(target_hwnd);
    int iconic = IsIconic(target_hwnd) != 0;
    if (!force_all && !hidden && !iconic) {
      any_visible = 1;
      continue;
    }
    // (kept warm: an ordinary trim passes it by, hidden or minimized; only a forced one takes its buffers)
    if (!force_all && rw->keep_warm) continue;
    if (ctx) ctx->OMSetRenderTargets(0, NULL, NULL);
    ensure_canvas(0, 0);
    if (vbuf) vbuf->Release(), vbuf = NULL;
    vbuf_cap = 0;
    rw->shown_ok = 0;
    rw->swap_needs_full = 1;
    win_present_retry_reset(rw);
    win_fence_free_win(rw);
    // Only resize swap chains for hidden/minimized windows; visible non-iconic windows suspended for display-off
    // or lock keep their last front buffer intact so DWM never flashes a blank/16x16 frame before the wake redraw.
    if ((hidden || iconic) && chain && dev && ctx && (fb_w > 16 || fb_h > 16 || chain_w > 16 || chain_h > 16)) {
      any_chain_trimmed = 1;
      trimmed |= 1u << k;
      if (rtv) rtv->Release(), rtv = NULL;
      HRESULT hr_rb = chain->ResizeBuffers(0, 16, 16, DXGI_FORMAT_UNKNOWN, 0);
      if (is_device_lost_hr(hr_rb)) {
        rw = back;
        win_handle_device_lost();
        return MB_RENDER_TRIMMED_ALL;
      }
      ID3D11Texture2D *back_tex = NULL;
      if (SUCCEEDED(hr_rb) && SUCCEEDED(chain->GetBuffer(0, __uuidof(ID3D11Texture2D), (void **)&back_tex))) {
        dev->CreateRenderTargetView(back_tex, NULL, &rtv);
        back_tex->Release();
      }
      fb_w = 16;
      fb_h = 16;
      chain_w = 16;
      chain_h = 16;
      // Hidden windows clear+present the 16x16 buffer to drop DComp's hold on the old full-size surface;
      // minimized (iconic) windows skip clearing/presenting so DWM keeps the cached taskbar thumbnail intact.
      if (hidden && rtv && ctx) {
        float clear[4] = {0, 0, 0, 0};
        ctx->ClearRenderTargetView(rtv, clear);
        HRESULT hr_p = chain->Present(0, 0);
        if (is_device_lost_hr(hr_p)) {
          rw = back;
          win_handle_device_lost();
          return MB_RENDER_TRIMMED_ALL;
        }
      }
    }
  }
  rw = back;
  if (dcomp && any_chain_trimmed) dcomp->Commit();
  if (!any_visible && dev) {
    // Drop in-flight D3D11 timestamp/event queries and reset last_gpu_ms before flushing & trimming so
    // query COM objects are released for zero-GPU residency and no query can straddle Trim()/sleep.
    gpu_q_free();
    win_fence_free_all();
    if (ctx) {
      ctx->OMSetRenderTargets(0, NULL, NULL);
      ctx->Flush();
    }
    IDXGIDevice3 *dxgi3 = NULL;
    if (SUCCEEDED(dev->QueryInterface(__uuidof(IDXGIDevice3), (void **)&dxgi3)) && dxgi3) {
      dxgi3->Trim();
      dxgi3_trim_count++;
      dxgi3->Release();
    }
  }
  return trimmed;
}

uint32_t mb_render_trim_window(void *hiding_hwnd) {
  return win_render_trim_impl(hiding_hwnd, 0);
}

uint32_t mb_render_trim(void) {
  return win_render_trim_impl(NULL, 0);
}

uint32_t mb_render_trim_all(void) {
  return win_render_trim_impl(NULL, 1);
}
// Partial redraw: a window's frame is drawn into a canvas of its own, kept across frames, and
// copied into the swap chain's buffer (a flip model's holds a frame before the last); where the app says only some
// parts differ from the frame before (@hostapi.render_dirty), only those parts of the canvas are drawn again, each cut
// to it (the scissor, `cut`, while `cut_on`), the frame's ground over it first (the instance after the frame's,
// submit's), then every instance. Without a window the offscreen target is the canvas.
// (the canvas, its size and whether it holds the last frame given are the window's: RenderWin above) what the offscreen
// target holds, the frame drawn last
static int off_ok;
// (the parts of the next frame that differ, points: x, y, w, h, all of it, `dirty_whole`, and whether any was said, the
// window's)

static float g_light_angle = 0.0f;

extern "C" void mb_host_glass_light_angle(double rad) {
  g_light_angle = (float)rad;
}

extern "C" void mb_host_render_scroll_shift(double cx, double cy, double cw, double ch, int32_t dx_px, int32_t dy_px) {
  (void)cx;
  (void)cy;
  (void)cw;
  (void)ch;
  // D3D11 does not implement scroll-blit yet: fail-open to a whole-frame redraw on any non-zero shift.
  if (dx_px != 0 || dy_px != 0) {
    dirty_told = 1;
    dirty_whole = 1;
  }
}

extern "C" void mb_host_render_dirty(double x, double y, double w, double h) {
  dirty_told = 1;
  if (w < 0 || h < 0) {
    dirty_whole = 1;
  } else {
    mb_dirty_part_add(dirty, &dirty_n, MB_PARTS, x, y, w, h);
  }
}

// The parts of a target tw × th pixels the next frame draws, from what was said of them (taken: a frame nothing was
// said for is drawn whole), into `r`: how many (0 none), -1 all of it. `kept`: the target holds the frame before.
static int take_parts(int tw, int th, int kept, D3D11_RECT r[MB_PARTS]) {
  int told = dirty_told, whole = dirty_whole, n = dirty_n;
  dirty_told = dirty_whole = dirty_n = 0;
  if (!told || whole || !kept || pictures_missing) return -1;
  int k = 0;
  for (int i = 0; i < n; i++) {
    // (whole pixels round it, and one more)
    if (dirty[i][0] * vscale >= tw || dirty[i][1] * vscale >= th ||
        (dirty[i][0] + dirty[i][2]) * vscale <= 0.0 || (dirty[i][1] + dirty[i][3]) * vscale <= 0.0) continue;
    int x0 = (int)floor(dirty[i][0] * vscale) - 1, y0 = (int)floor(dirty[i][1] * vscale) - 1;
    int x1 = (int)ceil((dirty[i][0] + dirty[i][2]) * vscale) + 1, y1 = (int)ceil((dirty[i][1] + dirty[i][3]) * vscale) + 1;
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > tw) x1 = tw;
    if (y1 > th) y1 = th;
    if (x1 > x0 && y1 > y0) r[k++] = {x0, y0, x1, y1};
  }
  return k;
}

// The canvas a window's frames are drawn into, tw × th pixels: made again at another size, what it held lost.
static void ensure_canvas(int tw, int th) {
  if (canvas && canvas_w == tw && canvas_h == th) return;
  if (canvas_rtv) canvas_rtv->Release();
  if (canvas) canvas->Release();
  canvas = NULL;
  canvas_rtv = NULL;
  canvas_ok = 0;
  canvas_w = tw;
  canvas_h = th;
  if (tw <= 0 || th <= 0) return;
  D3D11_TEXTURE2D_DESC td = {};
  td.Width = (UINT)tw;
  td.Height = (UINT)th;
  td.MipLevels = td.ArraySize = 1;
  td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
  td.SampleDesc.Count = 1;
  td.Usage = D3D11_USAGE_DEFAULT;
  td.BindFlags = D3D11_BIND_RENDER_TARGET;
  HRESULT hr_tex = S_OK;
#ifdef MB_NO_MOONBIT_H
  if (FAILED(test_ensure_canvas_hr_override)) {
    hr_tex = test_ensure_canvas_hr_override;
    test_ensure_canvas_hr_override = S_OK;
  } else
#endif
  {
    hr_tex = dev->CreateTexture2D(&td, NULL, &canvas);
  }
  if (FAILED(hr_tex) || !canvas) {
    canvas = NULL;
    if (is_device_lost_hr(hr_tex)) device_lost_pending = 1;
    return;
  }
  HRESULT hr_rtv = dev->CreateRenderTargetView(canvas, NULL, &canvas_rtv);
  if (FAILED(hr_rtv) || !canvas_rtv) {
    canvas->Release();
    canvas = NULL;
    canvas_rtv = NULL;
    if (is_device_lost_hr(hr_rtv)) device_lost_pending = 1;
  }
}

static bool is_backdrop_stream(int kind, int tex) {
  return kind != 9 && tex > MB_STREAM_TEX && tex < MB_VIEW_TEX && mb_stream_is_backdrop_only(tex - MB_STREAM_TEX);
}

// A ready capture-only stream contributes to the next glass input instead of the canvas.
static int is_host_backdrop(int kind, int tid) {
  return is_backdrop_stream(kind, tid) && mb_stream_srv(tid - MB_STREAM_TEX) != NULL;
}

extern "C" int invar_win_glass_blurs(void) { return d3d_passes.glass_blurs; }

extern "C" void invar_win_glass_forget(void) {
  for (int i = 0; i < MB_GLASS_SLOTS; i++) d3d_passes.gslots[i].valid = 0;
}
#ifdef MB_NO_MOONBIT_H
static int test_liquid_ps_mode = 0;
extern "C" int invar_win_liquid_single_kind(const float *f, int32_t start, int32_t end) {
  return liquid_single_kind(f, start, end);
}
extern "C" void invar_win_set_liquid_ps_override(int mode) {
  test_liquid_ps_mode = mode;
}
#endif

// (the tests look at it: a donor's capture as the bare words it serves bind it, still alive)
#ifndef MB_WIN_DONOR_BOUND
#define MB_WIN_DONOR_BOUND(srv) ((void)0)
#endif
// (the tests fail it on purpose: a texture the driver cannot give, VRAM out)
#ifndef MB_WIN_CREATE_LEVEL_TEX
#define MB_WIN_CREATE_LEVEL_TEX(d, desc, out) ((d)->CreateTexture2D((desc), NULL, (out)))
#endif

// What the passes ask of the host (WinD3DPassEnv's hooks): the pictures, streams, the atlas, the textures they make
// (the tests fail them on purpose: MB_WIN_CREATE_LEVEL_TEX), a donor bound (MB_WIN_DONOR_BOUND), parts to draw again,
// a device lost and every window's glass let go of.
static ID3D11ShaderResourceView *win_pass_srv(void *, int tid) {
  return tid >= MB_LAYER_DEPTH_TEX ? NULL
       : tid > MB_LAYER_TEX ? mb_layer_srv(tid - MB_LAYER_TEX)
       : tid > MB_STREAM_TEX ? (ID3D11ShaderResourceView *)mb_stream_srv(tid - MB_STREAM_TEX)
       : tid ? (ID3D11ShaderResourceView *)mb_image_srv(tid) : NULL;
}
static int win_pass_view_stream(void *, int vid) { return mb_views_stream_of(vid); }
static int win_pass_backdrop(void *, int kind, int tid) { return is_backdrop_stream(kind, tid); }
static void win_pass_cache_gen(void *, WinD3DCacheGen *g) {
  g->atlas_gen = mb_atlas_gen_now();
  g->atlas_overwrite_seq = g_atlas_overwrite_seq;
  g->image_free_seq = mb_image_free_generation();
}
static void win_pass_flush_atlas(void *) { atlas_flush(); }
static HRESULT win_pass_create_tex(void *, const D3D11_TEXTURE2D_DESC *desc, const D3D11_SUBRESOURCE_DATA *init,
                                   ID3D11Texture2D **out) {
  if (init) return dev->CreateTexture2D(desc, init, out);
  return MB_WIN_CREATE_LEVEL_TEX(dev, desc, out);
}
static void win_pass_donor_bound(void *, ID3D11ShaderResourceView *srv) {
  (void)srv;
  MB_WIN_DONOR_BOUND(srv);
}
static void win_pass_dirty(void *, double x, double y, double w, double h) { mb_host_render_dirty(x, y, w, h); }
static void win_pass_device_lost(void *, HRESULT) { device_lost_pending = 1; }
static void win_pass_glass_free(void *) { glass_free(); }

// The passes, told what they draw with and for as the window in use (rw) has it now (overalloc_rtv: encode_rects').
static WinD3DPasses *win_passes(void) {
  WinD3DPassEnv *e = &d3d_pass_env;
  e->dev = dev;
  e->ctx = ctx;
  e->core = &d3d_core;
  e->atlas_srv = atlas_srv;
  e->atlas_side = atlas_side;
  e->text_tuning = text_tuning;
  win_pass_env_of(e, rw);
  e->light_angle = g_light_angle;
  e->fast_rect_off = !fast_rect_enabled();
#ifdef MB_NO_MOONBIT_H
  e->test_liquid_ps_mode = test_liquid_ps_mode;
#endif
  e->resolve_srv = win_pass_srv;
  e->view_stream_of = win_pass_view_stream;
  e->is_host_backdrop = win_pass_backdrop;
  e->cache_gen = win_pass_cache_gen;
  e->flush_atlas = win_pass_flush_atlas;
  e->create_tex2d = win_pass_create_tex;
  e->on_donor_bound = win_pass_donor_bound;
  e->on_dirty = win_pass_dirty;
  e->on_device_lost = win_pass_device_lost;
  e->glass_free = win_pass_glass_free;
  return &d3d_passes;
}

// `parts` (n_parts > 0): only those parts of the target drawn again; NULL (or n_parts < 0): all of it, cleared to the
// ground (win_d3d_passes_encode_rects), the window in use's.
static void encode_rects(ID3D11RenderTargetView *target, int pw, int ph, int32_t count, const float *bg,
                         const float *f, const D3D11_RECT *parts = NULL, int n_parts = -1, int transparent = -1) {
  WinD3DPasses *p = win_passes();
  d3d_pass_env.overalloc_rtv = target == rtv && chain_overallocated(rw);
  win_d3d_passes_encode_rects(p, target, pw, ph, count, bg, f, parts, n_parts, transparent);
}

static void encode(ID3D11RenderTargetView *target, int pw, int ph, int32_t count, const float *bg,
                   const float *f, const D3D11_RECT *part = NULL, int transparent = -1) {
  encode_rects(target, pw, ph, count, bg, f, part, part ? 1 : -1, transparent);
}

// Non-blocking D3D11 GPU timestamp disjoint query ring (4 slots): polls completed oldest slots with
// D3D11_ASYNC_GETDATA_DONOTFLUSH (zero pipeline stall) and gracefully degrades to -1.0 if CreateQuery fails.
#define MB_GPU_Q_SLOTS 4
struct GpuQuerySlot {
  ID3D11Query *disjoint;
  ID3D11Query *ts_begin;
  ID3D11Query *ts_end;
  int in_flight;
};
static GpuQuerySlot gpu_q[MB_GPU_Q_SLOTS];
static int gpu_q_head = 0;
static int gpu_q_tail = 0;
static int gpu_q_init_done = 0;
static int gpu_q_ok = 0;
static double last_gpu_ms = -1.0;

// Upper bound (60s) for a single D3D11 GPU timestamp query span, matching `apple_render.m`
// (`MB_APPLE_GPU_SEC_MAX`) and `packages/ui/src/hostcall.pion` (`gpu_ms_valid`): accommodates
// multi-second software/WARP frames while rejecting clock-domain glitches and zero-start spans.
static constexpr double MB_WIN_GPU_MS_MAX = 60000.0;

// Converts a completed D3D11 timestamp disjoint query into milliseconds, or -1.0 when invalid.
// Rejects disjoint intervals, zero frequency, zero begin timestamp (which turns `t1 - 0` into
// uptime-sized values), reversed timestamps, NaN/Inf, and >60s spans.
static double win_gpu_query_ms(const D3D11_QUERY_DATA_TIMESTAMP_DISJOINT *dj, UINT64 t0, UINT64 t1) {
  if (!dj || dj->Disjoint || dj->Frequency == 0 || t0 == 0 || t1 < t0) return -1.0;
  double ms = (double)(t1 - t0) * 1000.0 / (double)dj->Frequency;
  if (!isfinite(ms) || ms < 0.0 || ms > MB_WIN_GPU_MS_MAX) return -1.0;
  return ms;
}

static int gpu_q_active = 0;

static void gpu_q_free(void) {
  gpu_q_active = 0;
  for (int i = 0; i < MB_GPU_Q_SLOTS; i++) {
    if (gpu_q[i].disjoint) {
      gpu_q[i].disjoint->Release();
      gpu_q[i].disjoint = NULL;
    }
    if (gpu_q[i].ts_begin) {
      gpu_q[i].ts_begin->Release();
      gpu_q[i].ts_begin = NULL;
    }
    if (gpu_q[i].ts_end) {
      gpu_q[i].ts_end->Release();
      gpu_q[i].ts_end = NULL;
    }
    gpu_q[i].in_flight = 0;
  }
  gpu_q_head = 0;
  gpu_q_tail = 0;
  gpu_q_init_done = 0;
  gpu_q_ok = 0;
  last_gpu_ms = -1.0;
}

static int gpu_q_ensure(void) {
  if (gpu_q_init_done) return gpu_q_ok;
  gpu_q_init_done = 1;
  gpu_q_ok = 0;
  // (none on a software adapter: its timestamps time no GPU, and asking them (GetData) while its rasterizer is busy
  // holds the window's thread, win_flight.h; gpu_ms says -1 there, as where it is unavailable)
  if (!dev || !ctx || render_software) return 0;
  D3D11_QUERY_DESC dq = {};
  dq.Query = D3D11_QUERY_TIMESTAMP_DISJOINT;
  D3D11_QUERY_DESC tq = {};
  tq.Query = D3D11_QUERY_TIMESTAMP;
  for (int i = 0; i < MB_GPU_Q_SLOTS; i++) {
    if (FAILED(dev->CreateQuery(&dq, &gpu_q[i].disjoint)) || !gpu_q[i].disjoint ||
        FAILED(dev->CreateQuery(&tq, &gpu_q[i].ts_begin)) || !gpu_q[i].ts_begin ||
        FAILED(dev->CreateQuery(&tq, &gpu_q[i].ts_end)) || !gpu_q[i].ts_end) {
      gpu_q_free();
      gpu_q_init_done = 1;
      gpu_q_ok = 0;
      return 0;
    }
    gpu_q[i].in_flight = 0;
  }
  gpu_q_head = 0;
  gpu_q_tail = 0;
  gpu_q_ok = 1;
  return 1;
}

static void gpu_q_poll(void) {
  if (!ctx || !gpu_q_ok) return;
  for (int n = 0; n < MB_GPU_Q_SLOTS; n++) {
    GpuQuerySlot *s = &gpu_q[gpu_q_head];
    if (!s->in_flight) break;
    D3D11_QUERY_DATA_TIMESTAMP_DISJOINT dj = {};
    UINT64 t0 = 0, t1 = 0;
    HRESULT hr_d = ctx->GetData(s->disjoint, &dj, sizeof dj, D3D11_ASYNC_GETDATA_DONOTFLUSH);
    if (hr_d == S_FALSE) break;
    if (FAILED(hr_d)) {
      s->in_flight = 0;
      gpu_q_head = (gpu_q_head + 1) % MB_GPU_Q_SLOTS;
      continue;
    }
    HRESULT hr_0 = ctx->GetData(s->ts_begin, &t0, sizeof t0, D3D11_ASYNC_GETDATA_DONOTFLUSH);
    if (hr_0 == S_FALSE) break;
    HRESULT hr_1 = ctx->GetData(s->ts_end, &t1, sizeof t1, D3D11_ASYNC_GETDATA_DONOTFLUSH);
    if (hr_1 == S_FALSE) break;
    if (hr_0 == S_OK && hr_1 == S_OK) {
      double ms = win_gpu_query_ms(&dj, t0, t1);
      if (ms >= 0.0) last_gpu_ms = ms;
    }
    s->in_flight = 0;
    gpu_q_head = (gpu_q_head + 1) % MB_GPU_Q_SLOTS;
  }
}

static int gpu_q_begin(void) {
  if (!gpu_q_ensure()) return -1;
  gpu_q_poll();
  int idx = gpu_q_tail;
  if (gpu_q[idx].in_flight) return -1;
  ctx->Begin(gpu_q[idx].disjoint);
  ctx->End(gpu_q[idx].ts_begin);
  gpu_q_active = 1;
  return idx;
}

static void gpu_q_end(int idx) {
  gpu_q_active = 0;
  if (idx < 0 || idx >= MB_GPU_Q_SLOTS || !ctx || !gpu_q_ok) return;
  ctx->End(gpu_q[idx].ts_end);
  ctx->End(gpu_q[idx].disjoint);
  gpu_q[idx].in_flight = 1;
  gpu_q_tail = (idx + 1) % MB_GPU_Q_SLOTS;
}

#ifndef MB_WIN_CREATE_BUFFER
#define MB_WIN_CREATE_BUFFER(d, desc, init, out) ((d)->CreateBuffer((desc), (init), (out)))
#endif

// Ensures `vbuf` can hold at least `room` bytes: doubles when possible, falls back to exact `room`, and always clears
// `vbuf`/`vbuf_cap` on failure so callers never dereference a stale or NULL buffer.
static int ensure_vbuf(size_t room) {
  if (!dev || room == 0 || room > (size_t)UINT_MAX) return 0;
  if (vbuf && vbuf_cap >= room) return 1;
  if (vbuf) {
    vbuf->Release();
    vbuf = NULL;
  }
  vbuf_cap = 0;
  size_t cap = room <= ((size_t)UINT_MAX / 2) ? room * 2 : room;
  D3D11_BUFFER_DESC bd = {(UINT)cap, D3D11_USAGE_DYNAMIC, D3D11_BIND_VERTEX_BUFFER,
                          D3D11_CPU_ACCESS_WRITE, 0, 0};
  HRESULT hr_cb = MB_WIN_CREATE_BUFFER(dev, &bd, NULL, &vbuf);
  if (FAILED(hr_cb) || !vbuf) {
    vbuf = NULL;
    if (is_device_lost_hr(hr_cb)) {
      device_lost_pending = 1;
      return 0;
    }
    if (cap != room) {
      cap = room;
      bd.ByteWidth = (UINT)cap;
      hr_cb = MB_WIN_CREATE_BUFFER(dev, &bd, NULL, &vbuf);
      if (FAILED(hr_cb) || !vbuf) {
        vbuf = NULL;
        if (is_device_lost_hr(hr_cb)) device_lost_pending = 1;
        return 0;
      }
    } else {
      return 0;
    }
  }
  vbuf_cap = cap;
  return 1;
}

#ifndef MB_WIN_MAP_VBUF
#define MB_WIN_MAP_VBUF(c, b, m) ((c)->Map((b), 0, D3D11_MAP_WRITE_DISCARD, 0, (m)))
#endif

static int fill_vbuf(const float *f, int32_t count, const float *bg = NULL);

// The frame's instances into the vertex buffer and kept (a snapshot draws them again), as floats with its groups'
// headers drawn out (groups.h: one pass, into what is kept), then drawn into the target: a window's (`chain`) into the
// canvas, only the parts that differ where it holds the frame before; how many in `parts_out` (-1 all of it, 0 none),
// the parts in `cuts`.
static uint32_t submit_total_calls = 0;
static int last_submit_parts = -1;
#ifdef MB_NO_MOONBIT_H
static D3D11_RECT last_submit_part0;
#endif

// The frame of `w` just drawn marked in flight: one pixel of what it was drawn into last copied into the next fence.
// That is its canvas where it was drawn there (all of a frame's drawing lands in the canvas, copied whole into the swap
// chain's buffer after: the fence never reads a swap chain buffer, nor follows which of them a Present turns to), else
// the swap chain's buffer it was drawn into straight (fence_from_canvas: a window being sized without a canvas, one
// over-allocated, a canvas not made), read before that buffer is presented. `flush`: the copy submitted now, where no
// Present follows to submit it; a Present submits it otherwise. With both fences in flight (a frame that must be
// presented, let past the cap) the oldest is taken as done.
static void win_fence_mark(RenderWin *w, int flush) {
  ID3D11RenderTargetView *v = w ? render_win_rtv(w) : NULL;
  if (!w || !render_win_chain(w) || !dev || !ctx) return;
  if (w->fence_dev != dev) {
    win_fence_free_win(w);
    w->fence_dev = dev;
  }
  if (w->fence_n >= 2) {
    w->fence_head = (w->fence_head + 1) % 2;
    w->fence_n--;
  }
  ID3D11Resource *res = NULL;
  ID3D11Texture2D *cv = w->fence_from_canvas ? render_win_canvas(w) : NULL;
  if (cv) {
    cv->AddRef();
    res = cv;
  } else if (v) {
    v->GetResource(&res);
  }
  if (!res) return;
  ID3D11Texture2D *tex = NULL;
  if (FAILED(res->QueryInterface(__uuidof(ID3D11Texture2D), (void **)&tex)) || !tex) {
    res->Release();
    return;
  }
  int i = (w->fence_head + w->fence_n) % 2;
  // (made like what it reads: a fence of another format, the buffer's after the canvas's, made again)
  if (w->fence_stg[i]) {
    D3D11_TEXTURE2D_DESC have, want;
    w->fence_stg[i]->GetDesc(&have);
    tex->GetDesc(&want);
    if (have.Format != want.Format) {
      w->fence_stg[i]->Release();
      w->fence_stg[i] = NULL;
    }
  }
  if (!w->fence_stg[i]) w->fence_stg[i] = fence_stg_make(tex);
  tex->Release();
  if (w->fence_stg[i]) {
    fence_copy(w->fence_stg[i], res);
    w->fence_at[i] = win_now_qpc_ms();
    w->fence_n++;
    if (flush) ctx->Flush();
  }
  res->Release();
}

// The frames of `w` drawn as their fences say (or past their limit, said on the log) taken off the ring, oldest first:
// how many are in flight still.
static int win_fence_poll(RenderWin *w) {
  if (!w || !w->fence_n) return 0;
  if (!ctx || w->fence_dev != dev) {
    win_fence_free_win(w);
    return 0;
  }
  double limit = win_fence_limit_ms >= 0.0 ? win_fence_limit_ms : mb_win_flight_limit_ms(render_software);
  while (w->fence_n > 0) {
    int i = w->fence_head;
    ID3D11Texture2D *t = w->fence_stg[i];
    D3D11_MAPPED_SUBRESOURCE m;
    HRESULT hr = t ? MB_WIN_FENCE_MAP(ctx, t, &m) : S_OK;
    if (hr == S_OK && t) {
      ctx->Unmap(t, 0);
      // (how long it took from marked to read, for the trace)
      int wi = (int)(w - render_wins);
      double took = win_now_qpc_ms() - w->fence_at[i];
      if (!fence_reads_w[wi] || took < fence_read_min_w[wi]) fence_read_min_w[wi] = took;
      if (!fence_reads_w[wi] || took > fence_read_max_w[wi]) fence_read_max_w[wi] = took;
      fence_reads_w[wi]++;
    }
    if (hr == DXGI_ERROR_WAS_STILL_DRAWING) {
      double now = win_now_qpc_ms();
      if (!mb_win_flight_over_limit(w->fence_at[i], now, limit)) break;
      // (past its limit: taken as done, the window going on as before frames were held; said, a window at a time)
      flight_released++;
      if (mb_win_flight_say_due(w->fence_said_ms, now)) {
        w->fence_said_ms = now;
        fprintf(stderr, "win: frame in flight past its limit, taken as done: wid=%d waited_ms=%.0f adapter=\"%ls\"\n",
                (int)(w - render_wins), now - w->fence_at[i], adapter_said);
        fflush(stderr);
      }
    }
    // (S_OK: drawn; any other answer, a device lost among them: nothing of it to wait for)
    w->fence_head = (w->fence_head + 1) % 2;
    w->fence_n--;
  }
  return w->fence_n;
}

// Whether window `wid`'s next frame is to wait for what it has in flight, as far as the device goes (win_flight.h; the
// caller says whether the frame must be presented, or is one of a window being sized).
extern "C" int mb_render_flight_full(int wid) {
  if (wid < 0 || wid >= MB_WINS) return 0;
  RenderWin *w = &render_wins[wid];
  if (!(flip_chain || dcomp) || !render_win_chain(w)) return 0;
  return win_fence_poll(w) >= mb_win_flight_cap(render_software);
}

// How long till the earliest fence in flight, of any window, is past its limit (ms; 0 past it already; -1 none): the
// window's loop wakes by then (win_app.c), and asks them all (mb_render_flight_ask_all).
extern "C" double mb_render_flight_limit_in_ms(void) {
  double limit = win_fence_limit_ms >= 0.0 ? win_fence_limit_ms : mb_win_flight_limit_ms(render_software);
  double now = win_now_qpc_ms(), least = -1.0;
  for (int k = 0; k < MB_WINS; k++) {
    RenderWin *w = &render_wins[k];
    // (a fence marked at no time, none of a clock: not one to wake for)
    if (!w->fence_n || w->fence_at[w->fence_head] <= 0.0) continue;
    double in = w->fence_at[w->fence_head] + limit - now;
    if (in < 0.0) in = 0.0;
    if (least < 0.0 || in < least) least = in;
  }
  return least;
}

// Every window's fences asked (those past their limit let go of, said on the log).
extern "C" void mb_render_flight_ask_all(void) {
  for (int k = 0; k < MB_WINS; k++) win_fence_poll(&render_wins[k]);
}

// Window `wid`'s frames presented and Presents refused since last asked, its frames in flight now, and how many of its
// fences were read and how long they took from marked to read (min, max ms; 0 none) (win_app.c's trace line).
extern "C" void mb_render_flight_counts_win(int wid, int *presented, int *refused, int *in_flight, int *reads,
                                            double *read_min, double *read_max, int *held_ad) {
  if (wid < 0 || wid >= MB_WINS) return;
  *in_flight = win_fence_poll(&render_wins[wid]);
  *presented = flight_presented_w[wid];
  *held_ad = flight_held_ad_w[wid];
  flight_held_ad_w[wid] = 0;
  *refused = flight_refused_w[wid];
  *reads = fence_reads_w[wid];
  *read_min = fence_reads_w[wid] ? fence_read_min_w[wid] : 0.0;
  *read_max = fence_reads_w[wid] ? fence_read_max_w[wid] : 0.0;
  flight_presented_w[wid] = flight_refused_w[wid] = fence_reads_w[wid] = 0;
}

// Frames presented, Presents refused, fences let go of at their limit since last asked, and the frames in flight now
// over all windows (win_app.c's line each second, INVAR_FLIGHT_TRACE).
extern "C" void mb_render_flight_counts(int *presented, int *refused, int *released, int *in_flight) {
  int n = 0;
  for (int k = 0; k < MB_WINS; k++) n += win_fence_poll(&render_wins[k]);
  if (presented) *presented = flight_presented;
  if (refused) *refused = flight_refused;
  if (released) *released = flight_released;
  if (in_flight) *in_flight = n;
  flight_presented = flight_refused = flight_released = 0;
}

static double win_now_qpc_ms(void) {
#ifdef MB_WIN_TEST_PRESENT_TIME_MS
  if (MB_WIN_TEST_PRESENT_TIME_MS > 0.0) return MB_WIN_TEST_PRESENT_TIME_MS;
#endif
  static LARGE_INTEGER freq = {};
  if (freq.QuadPart <= 0) QueryPerformanceFrequency(&freq);
  LARGE_INTEGER now = {};
  if (freq.QuadPart > 0 && QueryPerformanceCounter(&now)) {
    return (double)now.QuadPart * 1000.0 / (double)freq.QuadPart;
  }
  return (double)GetTickCount64();
}

// Refresh-aware exponential retry backoff (ms) for sustained DXGI_ERROR_WAS_STILL_DRAWING backpressure:
// base = clamp(refresh_ms, 4..16ms): 1 -> base, 2 -> 2*base, 3 -> 4*base, >=4 -> 100ms when GPU is busy,
// or capped at 4*base (~27.8ms @144Hz, 64ms @60Hz) when GPU is already idle (compositor/DWM stall only).
static double win_present_backoff_for_period_ms(int streak, double refresh_ms, int gpu_busy) {
  double base = refresh_ms;
  if (!isfinite(base) || base <= 0.0) base = 16.0;
  if (base < 4.0) base = 4.0;
  if (base > 16.0) base = 16.0;
  double cap = gpu_busy ? 100.0 : (base * 4.0);
  if (cap > 100.0) cap = 100.0;
  double ms = base;
  if (streak == 2) ms = base * 2.0;
  else if (streak == 3) ms = base * 4.0;
  else if (streak >= 4) ms = cap;
  if (ms > cap) ms = cap;
  return ms;
}
static double win_present_backoff_ms(RenderWin *w, int streak, int gpu_busy) {
  return win_present_backoff_for_period_ms(streak, win_refresh_of_ms(w), gpu_busy);
}

// A Present was refused (WAS_STILL_DRAWING), tried again in place or not: the refresh period known may be of a rate the
// display left, and the frames are out of step with it.
static void win_present_refused(void) {
  cached_refresh_ms = 0.0;
  cached_refresh_at_ms = 0;
  displays_asked_n = 0;
  pace_relock = 1;
}

// Whether the GPU still draws a frame of `w` from before the one just refused, whose own fence is the newest in flight
// (win_fence_mark): what tells a GPU behind from a compositor that has not taken the last frame yet.
static int win_refused_gpu_busy(RenderWin *w) { return win_fence_poll(w) > 1; }

// Unified WAS_STILL_DRAWING / backoff drop handler across unchanged retries, changed presents, and adaptive steps:
// - Before `present_backoff_until_ms` expires: never escalate `present_drop_streak`, rate-limit `win_frames_dropped`
//   to at most once per ~0.8 display beat (sub-ms QPC time), and wake for the remaining deadline.
// - Once the deadline expires (or on first drop, streak == 0): count +1 genuine beat drop, escalate streak,
//   and arm the next refresh-aware backoff deadline.
// - `gpu_busy` says the drop's class too: busy, or replaced (the GPU done, only the compositor waited for).
static double win_present_record_drop(RenderWin *w, double now_ms, int gpu_busy) {
  int before_deadline = (w->present_drop_streak > 0 && w->present_backoff_until_ms > 0.0 &&
                         now_ms < w->present_backoff_until_ms);
  double beat_ms = win_refresh_of_ms(w);
  double min_gap_ms = (beat_ms >= 1.0 && beat_ms < 1000.0) ? (beat_ms * 0.8) : 12.8;
  if (!before_deadline || w->present_last_drop_ms <= 0.0 ||
      now_ms < w->present_last_drop_ms || (now_ms - w->present_last_drop_ms) >= min_gap_ms) {
    win_count_dropped(gpu_busy ? &win_frames_busy : &win_frames_replaced);
    w->present_last_drop_ms = now_ms;
  }
  double wake_ms;
  if (before_deadline) {
    wake_ms = w->present_backoff_until_ms - now_ms;
  } else {
    w->present_drop_streak++;
    wake_ms = win_present_backoff_ms(w, w->present_drop_streak, gpu_busy);
    w->present_backoff_until_ms = now_ms + wake_ms;
  }
  if (wake_ms < 1.0) wake_ms = 1.0;
  return wake_ms;
}

// Compares pre-veil compacted instances (`next`) against `last_inst` (which has run `veil_assign()`, rewriting
// only slot 6 from `who > 0` to `-(slot + 1)` on bare adaptive words of kind 2 or 7 with `a[23] < 0`).
static int win_inst_same_with_veil(const RenderWin *w, const float *next, const float *last, int32_t count) {
  if (count <= 0) return 1;
  if (!next || !last) return 0;
  size_t total_bytes = (size_t)count * MB_INST * sizeof(float);
  if (memcmp(next, last, total_bytes) == 0) return 1;
  if (!w) return 0;
  for (int32_t i = 0; i < count; i++) {
    const float *a = next + (size_t)i * MB_INST;
    const float *b = last + (size_t)i * MB_INST;
    if (memcmp(a, b, MB_INST * sizeof(float)) == 0) continue;
    int kind = (int)(a[5] + 0.5f);
    if ((kind != 2 && kind != 7) || a[23] >= 0.0f || a[6] <= 0.0f || b[6] >= 0.0f) return 0;
    if (memcmp(a, b, 6 * sizeof(float)) != 0) return 0;
    if (memcmp(a + 7, b + 7, (MB_INST - 7) * sizeof(float)) != 0) return 0;
    int sl = (int)(-b[6] + 0.5f) - 1;
    if (sl < 0 || sl >= MB_VEIL_MAX) return 0;
    if (b[6] != -(float)(sl + 1) || w->veil_slots[sl].who != a[6]) return 0;
  }
  return 1;
}

static int damage_capture(const float *f, int32_t start, int32_t end, int32_t count, int32_t pieces,
                            const double *key, double *bounds) {
  WinD3DGrab m;
  int pw = (int)key[0], ph = (int)key[1];
  if (!grab_of_with_donors(win_passes(), &m, f, start, end, count, pw, ph, active_donor_of(&d3d_passes), win_passes()->e->clear_surface)) return 0;
  if (bounds) {
    bounds[0] = m.px0 / vscale; bounds[1] = m.py0 / vscale;
    bounds[2] = (m.px0 + m.w) / vscale; bounds[3] = (m.py0 + m.h) / vscale;
    return 1;
  }
  if (rw_is_resizing(rw) || !under_take(win_passes(), f, start, count, pieces, &m, pw, ph, win_passes()->e->clear_surface)) return 0;
  return mb_damage_pin(&d3d_passes.damage_pins, start, slot_same(win_passes(), &m, key), MB_GLASS_SLOTS - MB_MAX_DONORS - 1);
}

static int submit(const float *inst, int32_t count, double r, double g, double b, int *parts_out = NULL,
                  D3D11_RECT *cuts = NULL, int adaptive_damage = 0, const float *preconverted = NULL,
                  int32_t preconverted_count = 0) {
  if ((!rtv && !rw->external_tex) || !dev || !ctx || count < 0) return 0;
  submit_total_calls++;
  size_t slots = (size_t)(count > 0 ? count : 1);
  const size_t stride_bytes = (size_t)MB_INST * sizeof(float);
  if (slots > ((size_t)UINT_MAX - stride_bytes) / stride_bytes) return 0;
  size_t need = slots * stride_bytes;
  // (and the frame's ground after its instances: a rect over all the window, opaque, a part drawn again first)
  size_t room = need + stride_bytes;
  size_t n = (size_t)count * MB_INST;
  if (last_cap < need || !last_inst) {
    size_t cap = need <= (SIZE_MAX / 2) ? need * 2 : need;
    float *grown = (float *)realloc(last_inst, cap);
    if (!grown && cap != need) {
      cap = need;
      grown = (float *)realloc(last_inst, cap);
    }
    if (!grown) return 0;
    last_inst = grown;
    last_cap = cap;
  }
  if (!ensure_vbuf(room)) return 0;
  D3D11_MAPPED_SUBRESOURCE m;
  HRESULT hr_map = MB_WIN_MAP_VBUF(ctx, vbuf, &m);
  if (FAILED(hr_map)) {
    vbuf->Release();
    vbuf = NULL;
    vbuf_cap = 0;
    if (is_device_lost_hr(hr_map)) device_lost_pending = 1;
    return 0;
  }
  float *f = (float *)m.pData;
  // (off-clip geometry compacted out, groups.h: from here on the frame is the instances drawn, as many as that says)
  if (preconverted) {
    count = preconverted_count < count ? preconverted_count : count;
    n = (size_t)count * MB_INST;
    if (n > 0) memcpy(last_inst, preconverted, n * sizeof(float));
  } else {
    count = mb_groups_floats_as(last_inst, inst, count, mb_groups_cull_at(vscale), NULL);
    n = (size_t)count * MB_INST;
  }
  // (the bare words' slots in their place, before the frame goes to the GPU: the frame kept says them too)
  veil_assign(win_passes(), rw, last_inst, count, rw->ad_frame_serial);
  win_pack_insts(f, last_inst, (size_t)count);
  float *gr = f + n;
  memset(gr, 0, MB_INST * sizeof(float));
  gr[0] = -16.0f; gr[1] = -16.0f; gr[2] = (float)vw + 32.0f; gr[3] = (float)vh + 32.0f;
  gr[8] = rw->clear ? 0.0f : (float)r;
  gr[9] = rw->clear ? 0.0f : (float)g;
  gr[10] = rw->clear ? 0.0f : (float)b;
  gr[11] = rw->clear ? 0.0f : 1.0f;
  gr[16] = -1e9f; gr[17] = -1e9f; gr[18] = 1e9f; gr[19] = 1e9f;
  ctx->Unmap(vbuf, 0);
  last_count = count;
  last_bg[0] = (float)r;
  last_bg[1] = (float)g;
  last_bg[2] = (float)b;
  // a window's into its canvas; without one, the offscreen target is kept as a canvas is
  int qslot = gpu_q_begin();
  ID3D11RenderTargetView *target = rtv;
  int *kept = &off_ok;
  if (chain || rw->external_tex) {
    // During live resize of a swap-chain window (or while over-allocated), render directly into the swap chain
    // backbuffer: avoids allocating a transient full-screen canvas texture and a redundant full-screen CopyResource.
    if (chain && ((rw_is_resizing(rw) && !canvas_ok) || chain_overallocated(rw))) {
      rw->fence_from_canvas = 0;
      dirty_told = dirty_whole = dirty_n = 0;
      encode(rtv, fb_w, fb_h, count, last_bg, last_inst);
      pictures_missing = d3d_passes.encode_missing;
      gpu_q_end(qslot);
      last_submit_parts = -1;
      if (parts_out) *parts_out = -1;
      return 1;
    }
    ensure_canvas(fb_w, fb_h);
    if (!canvas_rtv) {
      if (!rtv) {
        dirty_told = dirty_whole = dirty_n = 0;
        gpu_q_end(qslot);
        return 0;
      }
      rw->fence_from_canvas = 0;
      dirty_told = dirty_whole = dirty_n = 0;
      encode(rtv, fb_w, fb_h, count, last_bg, last_inst);
      pictures_missing = d3d_passes.encode_missing;
      gpu_q_end(qslot);
      last_submit_parts = -1;
      if (parts_out) *parts_out = -1;
      return 1;
    }
    target = canvas_rtv;
    rw->fence_from_canvas = 1;
    kept = &canvas_ok;
  }
  // (the frame's donors once: the damage closed over them below and every part's pass use the same)
  compute_donor_plan(win_passes(), last_inst, count,
                     (float)(vw > 0 ? vw : (double)fb_w / (vscale > 0.0 ? vscale : 1.0)),
                     (float)(vh > 0 ? vh : (double)fb_h / (vscale > 0.0 ? vscale : 1.0)), (float)vscale);
  d3d_passes.donor_plan_ready = 1;
  d3d_passes.damage_pins.mask = 0;
  if (dirty_told && !dirty_whole && dirty_n) atlas_flush();
  double key[7] = {(double)fb_w, (double)fb_h, vscale, last_bg[0], last_bg[1], last_bg[2], (double)rw->clear};
  if (dirty_told && !dirty_whole && *kept && dirty_n &&
      !mb_glass_damage_plan(last_inst, count, dirty, &dirty_n, fb_w / vscale, fb_h / vscale, vscale,
                              active_donor_of(&d3d_passes), adaptive_damage ? NULL : damage_capture, key, is_host_backdrop))
    dirty_whole = 1;
  D3D11_RECT parts[MB_PARTS];
  int np = take_parts(fb_w, fb_h, *kept, parts);
  int missing = 0;
  if (np != 0) {
    encode_rects(target, fb_w, fb_h, count, last_bg, last_inst, np < 0 ? NULL : parts, np);
    missing = d3d_passes.encode_missing;
  }
  d3d_passes.damage_pins.mask = 0;
  d3d_passes.donor_plan_ready = 0;
  if (np != 0) pictures_missing = missing;
  *kept = 1;
  last_submit_parts = np;
#ifdef MB_NO_MOONBIT_H
  if (np > 0) last_submit_part0 = parts[0];
  else memset(&last_submit_part0, 0, sizeof last_submit_part0);
#endif
  if (parts_out) *parts_out = np;
  if (cuts) for (int i = 0; i < np; i++) cuts[i] = parts[i];
  if (chain) {
    // the canvas whole into the swap chain's buffer
    ID3D11Resource *back = NULL;
    if (rtv) rtv->GetResource(&back);
    if (back) {
      ctx->CopyResource(back, canvas);
      back->Release();
    }
  }
  gpu_q_end(qslot);
  return 1;
}

// How many of the compositor's beats a frame takes: one, or, where the app wants no more than so many frames a second
// (INVAR_FRAMES_MOST, of the environment or of its INVAR_ENV resource), as many as come nearest it (mb_frame_pace_every).
// What a frame costs is paid for each, so an app whose frames cost much and show nothing more past a rate says that
// rate. The display's rate is the one the rest of the pacing goes by (win_refresh_of_ms).
static int win_frame_beats(double refresh_ms) {
  if (!dcomp) return 1;
  static int most = -1;
  if (most < 0) {
    const wchar_t *said = mb_win_env(L"INVAR_FRAMES_MOST");
    most = said && *said ? _wtoi(said) : 0;
    if (most < 0) most = 0;
  }
  return mb_frame_pace_every(1000.0 / refresh_ms, most);
}
int mb_frame_beats(void) { return win_frame_beats(win_refresh_of_ms(rw)); }
double mb_render_beat_ms(double *vblank_ms) { return win_beat_of_ms(rw, vblank_ms); }

static int pace_must_flush;

void mb_render_set_sizing(int on) { sizing_now = on != 0; }
void mb_render_set_embed_mode(int on) { embed_mode_render = on != 0; }

static inline UINT win_present_sync_interval(void) {
  return (embed_mode_render || (dcomp && sizing_now)) ? 0 : 1;
}

static inline int win_present_max_attempts(UINT pflags, int drop_streak) {
  if (embed_mode_render) return 1;
  return (pflags != 0 && drop_streak >= 2) ? 1 : (pflags != 0 && drop_streak == 1) ? 2 : 3;
}

void mb_render_set_window_resizing(int wid, int on) {
  if (wid < 0 || wid >= MB_WINS) return;
  int was_any = rw_any_resizing();
  render_wins[wid].resizing = on ? 1 : 0;
  if (was_any && !rw_any_resizing()) blur_layers_release();
}

void mb_render_set_resizing(int wid) {
  int was_any = rw_any_resizing();
  for (int i = 0; i < MB_WINS; i++) {
    render_wins[i].resizing = (wid >= 0 && wid < MB_WINS && i == wid) ? 1 : 0;
  }
  if (was_any && !rw_any_resizing()) blur_layers_release();
}

uint32_t mb_render_resize_buffers_count(void) { return resize_buffers_total; }
double mb_render_last_present_ms(void) { return last_present_ms_val; }

int mb_render_composed(int wid) {
  if (wid < 0 || wid >= MB_WINS) return 0;
  return (dcomp && render_win_composed(&render_wins[wid])) ? 1 : 0;
}

// Records whether the active RenderWin visibly presented (not occluded/failed).
static int win_record_present_stats(HRESULT hr) {
  int visible_ok = SUCCEEDED(hr) && hr != DXGI_STATUS_OCCLUDED;
  if (visible_ok && rw->top_offset_dirty && dcomp && droot) {
    if (SUCCEEDED(droot->SetOffsetY((float)rw->top_offset_px)) && SUCCEEDED(dcomp->Commit()))
      rw->top_offset_dirty = 0;
  }
  rw->last_presented = visible_ok;
  return visible_ok;
}

void mb_render_present_unskipped_next(void) {
  if (rw) rw->present_unskipped = 1;
}

int mb_render_present_test(int wid) {
  if (wid < 0 || wid >= MB_WINS) return -1;
  RenderWin *back = rw;
  rw = &render_wins[wid];
  HRESULT hr = chain ? chain->Present(0, DXGI_PRESENT_TEST) : E_FAIL;
  rw = back;
  return hr == DXGI_STATUS_OCCLUDED ? 0 : hr == S_OK ? 1 : -1;
}

extern "C" int mb_render_last_presented(int wid) {
  if (wid < 0 || wid >= MB_WINS) return 0;
  return render_wins[wid].last_presented;
}

int mb_render_present_owed(int wid) {
  return wid >= 0 && wid < MB_WINS && render_wins[wid].present_drop_streak > 0;
}

void mb_render_pace_skipped(void) {
  pace_owed = pace_owed ? pace_owed : 1;
}

void mb_render_stream_presented(int sid) {
  if (sid <= 0) return;
  for (int wi = 0; wi < MB_WINS; wi++) {
    RenderWin *w = &render_wins[wi];
    int n = w->stream_glass_n;
    if (n > MB_STREAM_GLASS_MAX) n = MB_STREAM_GLASS_MAX;
    for (int j = 0; j < n; j++) {
      if (w->stream_glass_sids[j] == sid || w->stream_glass_sids[j] == 0) {
        InterlockedOr(&w->stream_glass_dirty_mask, 1L << j);
      }
    }
  }
}

static LONG win_stream_glass_dirty_bits(RenderWin *w) {
  if (!w || w->stream_glass_n <= 0) return 0;
  HWND wh = render_win_hwnd(w);
  if (wh && (!IsWindowVisible(wh) || IsIconic(wh))) return 0;
  LONG bits = InterlockedCompareExchange(&w->stream_glass_dirty_mask, 0, 0);
  int n = w->stream_glass_n;
  if (n > MB_STREAM_GLASS_MAX) n = MB_STREAM_GLASS_MAX;
  for (int j = 0; j < n; j++) {
    if (w->stream_glass_sids[j] > 0 &&
        mb_stream_frame_seq(w->stream_glass_sids[j]) != w->stream_glass_seqs[j]) {
      bits |= (1L << j);
    }
  }
  return bits;
}

static LONG win_stream_glass_take_dirty(RenderWin *w) {
  LONG sbits = win_stream_glass_dirty_bits(w);
  if (!sbits) return 0;
  sbits |= InterlockedExchange(&w->stream_glass_dirty_mask, 0);
  RenderWin *saved = rw;
  rw = w;
  int n = w->stream_glass_n;
  if (n > MB_STREAM_GLASS_MAX) n = MB_STREAM_GLASS_MAX;
  for (int j = 0; j < n; j++) {
    if (!(sbits & (1L << j))) continue;
    const float *gr = w->stream_glass_rects[j];
    mb_host_render_dirty((double)gr[0] - 2.0, (double)gr[1] - 2.0,
                         (double)(gr[2] - gr[0]) + 4.0, (double)(gr[3] - gr[1]) + 4.0);
  }
  rw = saved;
  return sbits;
}

static void win_stream_glass_finish_step(RenderWin *w, LONG sbits, int committed) {
  if (!w || !sbits) return;
  if (committed) {
    int n = w->stream_glass_n;
    if (n > MB_STREAM_GLASS_MAX) n = MB_STREAM_GLASS_MAX;
    for (int j = 0; j < n; j++) {
      if ((sbits & (1L << j)) && w->stream_glass_sids[j] > 0) {
        w->stream_glass_seqs[j] = mb_stream_frame_seq(w->stream_glass_sids[j]);
      }
    }
  } else {
    InterlockedOr(&w->stream_glass_dirty_mask, sbits);
  }
}

static int win_adaptive_step_stale(const RenderWin *w) {
  if (!w) return 0;
  if (render_win_pictures_missing(w)) return 1;
  if (mb_atlas_gen_now() != w->last_atlas_gen) return 1;
  if (g_atlas_overwrite_seq != w->last_atlas_overwrite_seq) return 1;
  if (w->last_has_images && mb_image_free_generation() != w->last_image_free_seq) return 1;
  return 0;
}

static void win_track_stream_glass(RenderWin *w, const float *f, int32_t count) {
  if (!w || !f || count <= 0) {
    if (w) w->stream_glass_n = 0;
    return;
  }
  struct { int32_t idx; int sid; float x0, y0, x1, y1; } holes[MB_STREAM_GLASS_MAX * 2];
  int nholes = 0;
  for (int32_t i = 0; i < count && nholes < MB_STREAM_GLASS_MAX * 2; i++) {
    const float *hb = f + (size_t)i * MB_INST;
    if ((int)(hb[5] + 0.5f) != 9) continue;
    float view_tid = mb_inst_tid(hb);
    int32_t vid = (view_tid > (float)MB_VIEW_TEX && view_tid < (float)MB_LAYER_TEX) ? (int32_t)view_tid - MB_VIEW_TEX : 0;
    int sid = (vid > 0) ? mb_views_stream_of(vid) : 0;
    if (sid <= 0) continue;
    float hx0 = fmaxf(hb[0], hb[16]), hy0 = fmaxf(hb[1], hb[17]);
    float hx1 = fminf(hb[0] + hb[2], hb[18]), hy1 = fminf(hb[1] + hb[3], hb[19]);
    if (hx1 <= hx0 || hy1 <= hy0) continue;
    holes[nholes].idx = i;
    holes[nholes].sid = sid;
    holes[nholes].x0 = hx0; holes[nholes].y0 = hy0;
    holes[nholes].x1 = hx1; holes[nholes].y1 = hy1;
    nholes++;
  }
  if (nholes == 0) {
    w->stream_glass_n = 0;
    return;
  }
  int out_n = 0;
  for (int32_t i = 0; i < count; i++) {
    const float *b = f + (size_t)i * MB_INST;
    int kind = (int)(b[5] + 0.5f);
    if (kind != 5 && kind != 6) continue;
    float gx0 = fmaxf(b[0], b[16]), gy0 = fmaxf(b[1], b[17]);
    float gx1 = fminf(b[0] + b[2], b[18]), gy1 = fminf(b[1] + b[3], b[19]);
    if (gx1 <= gx0 || gy1 <= gy0) continue;
    float pad = win_glass_reach_of(b);
    float ex0 = gx0 - pad, ey0 = gy0 - pad, ex1 = gx1 + pad, ey1 = gy1 + pad;
    for (int hi = 0; hi < nholes; hi++) {
      if (holes[hi].idx >= i) break;
      if (!(holes[hi].x0 < ex1 && ex0 < holes[hi].x1 && holes[hi].y0 < ey1 && ey0 < holes[hi].y1)) continue;
      int sid = holes[hi].sid;
      if (out_n < MB_STREAM_GLASS_MAX) {
        w->stream_glass_sids[out_n] = sid;
        w->stream_glass_seqs[out_n] = mb_stream_frame_seq(sid);
        w->stream_glass_rects[out_n][0] = gx0;
        w->stream_glass_rects[out_n][1] = gy0;
        w->stream_glass_rects[out_n][2] = gx1;
        w->stream_glass_rects[out_n][3] = gy1;
        out_n++;
      } else {
        int merged = 0;
        for (int j = out_n - 1; j >= 0; j--) {
          if (w->stream_glass_sids[j] == sid) {
            if (gx0 < w->stream_glass_rects[j][0]) w->stream_glass_rects[j][0] = gx0;
            if (gy0 < w->stream_glass_rects[j][1]) w->stream_glass_rects[j][1] = gy0;
            if (gx1 > w->stream_glass_rects[j][2]) w->stream_glass_rects[j][2] = gx1;
            if (gy1 > w->stream_glass_rects[j][3]) w->stream_glass_rects[j][3] = gy1;
            merged = 1;
            break;
          }
        }
        if (!merged) {
          int last = out_n - 1;
          w->stream_glass_sids[last] = 0;
          w->stream_glass_seqs[last] = 0;
          if (gx0 < w->stream_glass_rects[last][0]) w->stream_glass_rects[last][0] = gx0;
          if (gy0 < w->stream_glass_rects[last][1]) w->stream_glass_rects[last][1] = gy0;
          if (gx1 > w->stream_glass_rects[last][2]) w->stream_glass_rects[last][2] = gx1;
          if (gy1 > w->stream_glass_rects[last][3]) w->stream_glass_rects[last][3] = gy1;
        }
      }
    }
  }
  w->stream_glass_n = out_n;
}

// A present's parts, in ms (mb_render_present_opts, mb_render_adaptive_step), each call's own on its stack (a present
// begun inside another's, by a callback on the same thread, never writes the outer one's): its frame drawn (`submit`:
// the GPU's work encoded, the vertex buffer mapped, the canvas copied; 0 for a refused frame presented again), its call
// to the swap chain (Present / Present1, its retries included) and its composition committed (the visual's content put
// back, DirectComposition's Commit, the stats' own top offset commit); with the Present's must_present, flags, sync
// interval and result. `valid`: the frame went through them.
struct WinPresentStages {
  double submit_ms, call_ms, commit_ms;
  int mp;
  UINT pflags, si;
  HRESULT hr;
  int valid;
};

// The last frame's parts, once its present (and every callback in it) has returned, read once by the app's journal
// (mb_host_present_stages).
static WinPresentStages present_told;

static inline double present_qpc_ms(LARGE_INTEGER t0, LARGE_INTEGER t1, LARGE_INTEGER f) {
  return f.QuadPart > 0 ? (double)(t1.QuadPart - t0.QuadPart) * 1000.0 / (double)f.QuadPart : 0.0;
}

// A frame's present begun elsewhere (win_app.c mb_host_present) that never reaches the renderer: nothing of the frame
// before read as this one's.
extern "C" void mb_render_clear_present_stages(void) { present_told.valid = 0; }

// The parts of the frame just presented (out[0] submit, out[1] call, out[2] commit, ms): 1 where one went through
// them since it was last asked (each frame's read once), 0 otherwise (nothing presented, a frame let go as the one
// shown, one held back by the backoff).
extern "C" int32_t mb_host_present_stages(double *out) {
  if (!out || !present_told.valid) return 0;
  out[0] = present_told.submit_ms;
  out[1] = present_told.call_ms;
  out[2] = present_told.commit_ms;
  present_told.valid = 0;
  return 1;
}

int mb_render_present_backed_off(int wid) {
  if (wid < 0 || wid >= MB_WINS) return 0;
  return render_wins[wid].present_backed_off;
}

double mb_render_present_backoff_rem_ms(int wid) {
  if (wid < 0 || wid >= MB_WINS) return 0.0;
  const RenderWin *w = &render_wins[wid];
  if (!w->present_backed_off || w->present_backoff_until_ms <= 0.0) return 0.0;
  double rem = w->present_backoff_until_ms - win_now_qpc_ms();
  return rem > 0.0 ? rem : 0.0;
}

static int render_present_opts(const float *inst, int32_t count, double r, double g, double b, int must_present,
                               WinPresentStages *st);

// A present that held the thread past MB_WIN_SLOW_SAY_MS said on the log (stderr, as the renderer's other lines: the
// log file takes it, a GUI program's stdout going nowhere): which window's, what kind (`what`: a frame's, an adaptive
// step's), how long in all, and its own parts (`st`) apart from the rest.
static void present_slow_say(const char *what, int wid, LARGE_INTEGER t0, const WinPresentStages *st) {
  LARGE_INTEGER t1, f;
  QueryPerformanceFrequency(&f);
  QueryPerformanceCounter(&t1);
  double total = present_qpc_ms(t0, t1, f);
  if (total < MB_WIN_SLOW_SAY_MS) return;
  fprintf(stderr,
          "win: present slow wid=%d what=%s ms=%.0f call=%.0f other=%.0f submit=%.0f commit=%.0f mp=%d pf=%u si=%u "
          "hr=0x%08lx\n",
          wid, what, total, st->call_ms, total - st->call_ms, st->submit_ms, st->commit_ms, st->mp,
          (unsigned)st->pflags, (unsigned)st->si, (unsigned long)st->hr);
  fflush(stderr);
}

int mb_render_present_opts(const float *inst, int32_t count, double r, double g, double b, int must_present) {
  LARGE_INTEGER t0;
  QueryPerformanceCounter(&t0);
  WinPresentStages st = {};
  st.mp = must_present;
  present_told.valid = 0;
  int wid = (int)(rw - render_wins);
  rw->present_backed_off = 0;
  int ok = render_present_opts(inst, count, r, g, b, must_present, &st);
  if (ok == 1 && rw->own_held && dtarget) win_own_held_release(rw);
  present_slow_say("frame", wid, t0, &st);
  // (told the journal only now, every callback of this present returned)
  present_told = st;
  return ok;
}

static int render_present_opts(const float *inst, int32_t count, double r, double g, double b, int must_present,
                               WinPresentStages *st) {
  // Frame painting is complete: exit active-paint mode and flush any deferred foreground subpixel prewarm
  // before GPU submit / same_as_shown early return so workers run during present & inter-frame idle.
  mb_text_flush_ahead();
  // (a receipt's frame: not let go of as the one shown below, whatever else it is)
  int unskipped = rw->present_unskipped;
  rw->present_unskipped = 0;
  // (whether it is composed as this frame comes, as mb_render_composed said it to the frame's on_before_frame: before
  // the device or its composed chain may be made again below)
  int composed_at_entry = mb_render_composed((int)(rw - render_wins));
  if (using_warp_fallback && !dev_rebuilding && dev &&
      win_preferred_now_ms() >= warp_hw_probe_at_ms) {
    uint64_t gen0 = mb_render_device_gen();
    if (win_try_recover_hardware() || mb_render_device_gen() != gen0) {
      // Hardware GPU recovery tore down/rebuilt the atlas & image SRVs (including synchronous fallback to a fresh WARP
      // device if rebuild failed): skip presenting `inst` built against the old atlas and let win_device_rebuild()'s
      // mb_host_request_frame() paint a clean frame on the new device.
      rw->last_presented = 0;
      pace_owed = 0;
      return 0;
    }
  }
  if (!dev || !ctx) {
    if (!win_device_rebuild()) {
      rw->last_presented = 0;
      pace_owed = 0;
      return 0;
    }
  }
  // (a strict surface waiting for its composed chain: drawn nothing till it is made, no beat owed for it)
  if (!chain && !rw->external_tex && target_hwnd && rw->chain_wait_at > 0.0 && !win_chain_try()) {
    rw->last_presented = 0;
    return 0;
  }
  // (a surface opted in to an opaque chain meanwhile, drawn on it: its composed chain tried again as its time comes)
  if (chain && !dtarget && rw->opaque_ok && !rw->external_tex && target_hwnd && rw->chain_wait_at > 0.0) {
    win_chain_back_try();
  }
  // (one opted in, composed or not other than in the frame it drew last, or than mb_render_composed said as this frame
  // came (the device or its composed chain made again in this very present): this one shows nothing, the next asked
  // for at once, so what reads mb_render_composed before a frame, the embedding host's region, is set before the first
  // frame of the other is seen; what was on screen stays there meanwhile, own_held for the way back)
  if (rw->opaque_ok && chain && !rw->external_tex && target_hwnd) {
    int changed = win_composed_changed(rw);
    if (changed || mb_render_composed((int)(rw - render_wins)) != composed_at_entry) {
      rw->last_presented = 0;
      mb_host_wake_window_after((int)(rw - render_wins), 0.0);
      return 0;
    }
  }
  int32_t atl_gen = mb_atlas_gen_now();
  uint64_t atl_overwrite = g_atlas_overwrite_seq;
  uint64_t img_gen = mb_image_generation();
  uint64_t img_free = mb_image_free_generation();
  float light_now = g_light_angle;

  LONG dirty_bits = InterlockedExchange(&rw->stream_glass_dirty_mask, 0);
  for (int j = 0; j < rw->stream_glass_n; j++) {
    if (rw->stream_glass_sids[j] > 0 &&
        mb_stream_frame_seq(rw->stream_glass_sids[j]) != rw->stream_glass_seqs[j]) {
      dirty_bits |= (1L << j);
    }
  }
  int stream_glass_damage = (dirty_bits != 0);

  const float *preconverted = NULL;
  int32_t preconverted_count = 0;
  // Fast-path no-op present skip (flip+DComp only) OR zero-submit retry of an already-copied backbuffer
  // after DXGI_ERROR_WAS_STILL_DRAWING: check cheap scalars before converting instances.
  // shown_image_gen == img_gen is included in the predicate so any newly decoded or freed image falls through.
  int can_noop_skip = (((flip_chain && dcomp && render_win_composed(rw)) || rw->external_tex) && !rw->swap_needs_full && !rw->top_offset_dirty);
  int can_pending_retry = (!rw->external_tex && rw->present_pending && canvas_ok && (flip_chain || dcomp) && rw->shown_stream_n == 0);
  // A frame that must be presented (a held window's, must_present 1) is never let go as the one shown, but its own
  // refused frame is presented again as any other is (its backbuffer already holds it); only one presented at once
  // (must_present 2, the app's present_now) is drawn and presented whatever is pending.
  // (a commit owed, a view placed since, needs a frame presented to go with it: a refused one presented again does)
  int skip_ok = can_noop_skip && !must_present && !rw->commit_owed;
  int retry_ok = can_pending_retry && must_present < 2;
  int shown_streams_same = !rw->shown_streams;
  if (shown_streams_same) {
    for (int j = 0; j < rw->shown_stream_n; j++) {
      if (mb_stream_frame_seq(rw->shown_stream_sids[j]) != rw->shown_stream_seqs[j]) {
        shown_streams_same = 0;
        break;
      }
    }
  }
  if ((skip_ok || retry_ok) && ((chain && rtv) || rw->external_tex) && dev && ctx && count >= 0 &&
      !rw->ad_settling && !pictures_missing &&
      !stream_glass_damage &&
      rw->shown_ok && shown_streams_same &&
      vw == rw->shown_w && vh == rw->shown_h && vscale == rw->shown_scale &&
      fb_w == rw->shown_fb_w && fb_h == rw->shown_fb_h &&
      rw->clear == rw->shown_clear && rw->shown_light == light_now &&
      rw->shown_atlas_gen == atl_gen && rw->shown_atlas_overwrite_seq == atl_overwrite &&
      rw->shown_image_gen == img_gen && rw->shown_image_free_seq == img_free &&
      (float)r == last_bg[0] && (float)g == last_bg[1] && (float)b == last_bg[2]) {
    int same = 0;
    if (count == 0) {
      if (last_count == 0) same = 1;
    } else if ((size_t)count <= SIZE_MAX / ((size_t)MB_INST * sizeof(float))) {
      size_t need = (size_t)count * MB_INST * sizeof(float);
      if (rw->next_cap < need || !rw->next_inst) {
        size_t cap = need <= (SIZE_MAX / 2) ? need * 2 : need;
        float *grown = (float *)realloc(rw->next_inst, cap);
        if (!grown && cap != need) {
          cap = need;
          grown = (float *)realloc(rw->next_inst, cap);
        }
        if (grown) {
          rw->next_inst = grown;
          rw->next_cap = cap;
        }
      }
      if (rw->next_inst && rw->next_cap >= need) {
        // (compared as drawn: off-clip geometry compacted out, groups.h)
        int32_t out_count = mb_groups_floats_as(rw->next_inst, inst, count, mb_groups_cull_at(vscale), NULL);
        preconverted = rw->next_inst;
        preconverted_count = out_count;
        if (out_count == last_count &&
            (out_count == 0 || win_inst_same_with_veil(rw, rw->next_inst, last_inst, out_count)))
          same = 1;
      }
    }
    // (the frame shown asked to be presented again, a receipt's: drawn as any other, never one held back as a retry)
    if (same && unskipped && !retry_ok) same = 0;
    if (same) {
      dirty_told = dirty_whole = dirty_n = 0;
      if (!retry_ok) {
        // glass_idle_tick() is intentionally not advanced on skipped no-op frames so shared glass caches stay warm.
        rw->last_presented = 0;
        return 0;
      }
      // The backbuffer already holds this exact scene from the prior WAS_STILL_DRAWING attempt: retry Present
      // directly with zero submit()/CopyResource work and zero UI sleep. During sustained saturation (streak >= 2),
      // honour the backoff deadline so early redundant wakes do not spam Present or inflate dropped-frame counts.
      double now_ms = win_now_qpc_ms();
      if (rw->present_drop_streak >= 2 && rw->present_backoff_until_ms > 0.0 && now_ms < rw->present_backoff_until_ms) {
        double rem = rw->present_backoff_until_ms - now_ms;
        rw->last_presented = 0;
        rw->present_backed_off = 1;
        pace_owed = 0;
        mb_host_wake_after(rem >= 1.0 ? rem : 1.0);
        return 0;
      }
      UINT sync_interval = win_present_sync_interval();
      LARGE_INTEGER pres_freq = {}, call_t0 = {}, call_t1 = {};
      QueryPerformanceFrequency(&pres_freq);
      QueryPerformanceCounter(&call_t0);
      HRESULT hr = chain->Present(sync_interval, DXGI_PRESENT_DO_NOT_WAIT);
      QueryPerformanceCounter(&call_t1);
      double present_call_ms = present_qpc_ms(call_t0, call_t1, pres_freq);
      st->call_ms = present_call_ms;
      st->pflags = DXGI_PRESENT_DO_NOT_WAIT;
      st->si = sync_interval;
      st->hr = hr;
      st->valid = 1;
      if (is_device_lost_hr(hr)) {
        win_count_dropped(&win_frames_device_lost);
        rw->last_presented = 0;
        rw->shown_ok = 0;
        rw->swap_needs_full = 1;
        canvas_ok = 0;
        win_present_retry_reset(rw);
        win_handle_device_lost();
        pace_owed = 0;
        return 0;
      }
      if (hr == DXGI_ERROR_WAS_STILL_DRAWING) {
        win_present_refused();
        double drop_now = win_now_qpc_ms();
        flight_refused++, flight_refused_w[rw - render_wins]++;
        // (what was drawn for the refused frame still in flight on the device: win_fence_poll)
        int retry_gpu_busy = win_fence_poll(rw) > 0;
        rw->last_presented = 0;
        double wake_ms = win_present_record_drop(rw, drop_now, retry_gpu_busy);
        rw->present_backed_off = 1;
        pace_owed = 0;
        mb_host_wake_after(wake_ms);
        return 0;
      }
      // (the frame drawn after a clear and refused then, now presented: the visual's content back with it)
      // (its commit timed with the stats' own, where the top offset moved: win_record_present_stats)
      LARGE_INTEGER commit_t0 = {}, commit_t1 = {};
      QueryPerformanceCounter(&commit_t0);
      win_visual_reattach(hr);
      commit_presented();
      rw->commit_owed = 0;
      win_present_retry_reset(rw);
      // (nothing drawn for it: the frame's own work was fenced as it was refused)
      flight_presented++, flight_presented_w[rw - render_wins]++;
      int visible_ok = win_record_present_stats(hr);
      QueryPerformanceCounter(&commit_t1);
      st->commit_ms = present_qpc_ms(commit_t0, commit_t1, pres_freq);
      if (visible_ok) {
        rw->swap_needs_full = 0;
      } else {
        rw->shown_ok = 0;
        rw->swap_needs_full = 1;
      }
      if (must_present && hr != DXGI_STATUS_OCCLUDED) {
        // (a held window's frame, presented at last: the compositor's beat waited for before it is uncloaked, as below)
        pace_owed = 1;
        pace_must_flush = 1;
      } else if (present_call_ms >= win_refresh_of_ms(rw)) {
        pace_owed = 0;
      } else {
        pace_owed = hr != DXGI_STATUS_OCCLUDED ? 1 : pace_owed ? pace_owed : 2;
      }
      return SUCCEEDED(hr);
    }
  }

  // Under sustained WAS_STILL_DRAWING backpressure (previous GPU submit still executing, or streak >= 2 inside
  // exponential cooldown), do not pile another submit()/CopyResource onto ctx. Keep `canvas_ok`, `shown_*`, and
  // `last_inst` intact so partial dirty rects accumulate across gated frames and recovery only shades their union
  // instead of forcing a full-window re-encode storm.
  // (a held window's frame as well, now that it is refused rather than waited for: it stays cloaked till the device
  // drains, never piling a submit a beat onto it; only one presented at once, must_present 2, goes ahead)
  int pre_gpu_busy = 0;
  if (must_present < 2 && (flip_chain || dcomp) && chain && rw->present_drop_streak > 0) {
    // (what the frame before drew still in flight on the device: win_fence_poll)
    pre_gpu_busy = win_fence_poll(rw) > 0;
    double now_ms = win_now_qpc_ms();
    int before_deadline = (rw->present_backoff_until_ms > 0.0 && now_ms < rw->present_backoff_until_ms);
    int in_backoff = (rw->present_drop_streak >= 2 && before_deadline);
    if (pre_gpu_busy || in_backoff) {
      if (dirty_bits) InterlockedOr(&rw->stream_glass_dirty_mask, dirty_bits);
      if (!dirty_told || (float)r != last_bg[0] || (float)g != last_bg[1] || (float)b != last_bg[2]) {
        dirty_told = 1;
        dirty_whole = 1;
      }
      double wake_ms = win_present_record_drop(rw, now_ms, pre_gpu_busy);
      rw->last_presented = 0;
      rw->swap_needs_full = 1;
      rw->present_pending = 0;
      rw->present_backed_off = 1;
      pace_owed = 0;
      mb_host_wake_after(wake_ms);
      return 0;
    }
  }

  // Whole-canvas invalidation on host/global state changes or atlas UV overwrites; normal glyph appends with
  // dirty_n > 0 do not bump atl_overwrite and keep canvas_ok == 1 for partial redraw.
  if (canvas_ok &&
      (!rw->shown_ok ||
       rw->clear != rw->shown_clear || light_now != rw->shown_light ||
       vw != rw->shown_w || vh != rw->shown_h || vscale != rw->shown_scale ||
       atl_gen != rw->shown_atlas_gen || atl_overwrite != rw->shown_atlas_overwrite_seq ||
       (rw->shown_has_images && img_free != rw->shown_image_free_seq) ||
       (dirty_told && !dirty_whole && dirty_n == 0 && img_gen != rw->shown_image_gen))) {
    canvas_ok = 0;
  }

  int n = -1;
  D3D11_RECT parts[MB_PARTS];
  d3d_passes.glass_drawn = 0;
  d3d_passes.ad_mode = 1;
  d3d_passes.ad_backdrop_changed = 1;
  d3d_passes.ad_cur_dt = win_d3d_ad_next_dt(rw);
  rw->ad_frame_serial++;
  int adaptive_damage = dirty_told && !dirty_whole && rw->ad_settling;
  if (adaptive_damage) {
    for (int i = 0; i < MB_ADAPTIVE_MAX; i++) {
      if (rw->ad_slots[i].active && rw->ad_slots[i].settle_left > 0.0)
        mb_host_render_dirty(rw->ad_slots[i].cx - rw->ad_slots[i].hx - 4.0,
                             rw->ad_slots[i].cy - rw->ad_slots[i].hy - 4.0,
                             rw->ad_slots[i].hx * 2.0 + 8.0, rw->ad_slots[i].hy * 2.0 + 8.0);
    }
    win_d3d_veil_settle_dirty(win_passes(), rw);
  }
  int extra_damage = adaptive_damage;
  if (stream_glass_damage && dirty_told && !dirty_whole) {
    for (int j = 0; j < rw->stream_glass_n; j++) {
      if (!(dirty_bits & (1L << j))) continue;
      const float *gr = rw->stream_glass_rects[j];
      mb_host_render_dirty((double)gr[0] - 2.0, (double)gr[1] - 2.0,
                           (double)(gr[2] - gr[0]) + 4.0, (double)(gr[3] - gr[1]) + 4.0);
    }
    extra_damage = 1;
  }
  LARGE_INTEGER pres_t0 = {}, pres_freq = {};
  QueryPerformanceFrequency(&pres_freq);
  QueryPerformanceCounter(&pres_t0);
  int measure_pres = rw_is_resizing(rw);
  if (measure_pres) last_present_ms_val = 0.0;
  int drawn = submit(inst, count, r, g, b, &n, parts, extra_damage, preconverted, preconverted_count);
  {
    LARGE_INTEGER sub_t1;
    QueryPerformanceCounter(&sub_t1);
    st->submit_ms = present_qpc_ms(pres_t0, sub_t1, pres_freq);
    st->valid = 1;
  }
  if (device_lost_pending) {
    device_lost_pending = 0;
    win_count_dropped(&win_frames_device_lost);
    rw->last_presented = 0;
    rw->shown_ok = 0;
    rw->swap_needs_full = 1;
    canvas_ok = 0;
    win_handle_device_lost();
    pace_owed = 0;
    return 0;
  }
  int streams = 0, has_images = 0;
  int32_t frame_sids[8] = {0};
  uint64_t frame_seqs[8] = {0};
  int frame_sn = 0;
  if (drawn) {
    win_track_stream_glass(rw, last_inst, last_count);
    for (int32_t i = 0; i < last_count; i++) {
      float tid = mb_inst_tid(last_inst + (size_t)i * MB_INST);
      if (tid > (float)MB_STREAM_TEX && tid < (float)MB_VIEW_TEX) {
        int32_t sid = (int32_t)(tid - (float)MB_STREAM_TEX);
        int seen = 0;
        for (int j = 0; j < frame_sn; j++) {
          if (frame_sids[j] == sid) { seen = 1; break; }
        }
        if (!seen) {
          if (frame_sn < 8) {
            frame_sids[frame_sn] = sid;
            frame_seqs[frame_sn] = mb_stream_frame_seq(sid);
            frame_sn++;
          } else {
            streams = 1;
          }
        }
      } else if (tid > 0.0f && tid <= (float)MB_STREAM_TEX) {
        has_images = 1;
      }
    }
    rw->last_atlas_gen = atl_gen;
    rw->last_atlas_overwrite_seq = atl_overwrite;
    rw->last_image_free_seq = img_free;
    rw->last_has_images = has_images;
    if (n != 0) rw->has_glass = ((chain != NULL || rw->external_tex) && d3d_passes.glass_drawn) ? 1 : 0;
    win_d3d_ad_finalize_frame(rw, n < 0, rw->ad_frame_serial);
  } else if (dirty_bits) {
    InterlockedOr(&rw->stream_glass_dirty_mask, dirty_bits);
  }
  glass_idle_tick();
  if (drawn && rw->external_tex) {
    int wid_now = (int)(rw - render_wins);
    int pub_slot = 0, pub_pw = 0, pub_ph = 0;
    void *pub_handle = NULL;
    uint64_t pub_gen = 0, pub_serial = 0;
    int published = win_ext_tex_commit(&pub_slot, &pub_handle, &pub_gen, &pub_pw, &pub_ph, &pub_serial);
    if (published) {
      rw->shown_ok = 1;
      rw->shown_streams = streams;
      rw->shown_stream_n = frame_sn;
      for (int j = 0; j < frame_sn; j++) {
        rw->shown_stream_sids[j] = frame_sids[j];
        rw->shown_stream_seqs[j] = frame_seqs[j];
      }
      rw->shown_has_images = has_images;
      rw->shown_w = vw;
      rw->shown_h = vh;
      rw->shown_scale = vscale;
      rw->shown_fb_w = fb_w;
      rw->shown_fb_h = fb_h;
      rw->shown_clear = rw->clear;
      rw->shown_light = light_now;
      rw->shown_atlas_gen = atl_gen;
      rw->shown_atlas_overwrite_seq = atl_overwrite;
      rw->shown_image_gen = img_gen;
      rw->shown_image_free_seq = img_free;
    } else {
      rw->shown_ok = 0;
    }
    pace_owed = 0;
    mb_embed_tex_ready_fn cb = ext_tex_ready_cb;
    if (published && cb) {
      // (a present the callback begins on this thread keeps its parts on its own stack: this one's `st` untouched)
      cb((int32_t)wid_now, (int32_t)pub_slot, pub_handle, pub_gen,
         (int32_t)pub_pw, (int32_t)pub_ph, pub_serial);
    }
    return published;
  }
  if (!drawn || !chain) {
    rw->last_presented = 0;
    // (nothing presented: a cleared visual stays cleared, win_visual_reattach not asked)
    LARGE_INTEGER commit_t0 = {}, commit_t1 = {};
    QueryPerformanceCounter(&commit_t0);
    commit_presented();
    QueryPerformanceCounter(&commit_t1);
    st->commit_ms = present_qpc_ms(commit_t0, commit_t1, pres_freq);
    if (drawn) rw->commit_owed = 0;
    return 0;
  }
  // Present with `DXGI_PRESENT_DO_NOT_WAIT` on flip-model / DComp swap chains (with bounded short retries on
  // `DXGI_ERROR_WAS_STILL_DRAWING`) so GPU/DWM saturation cannot block the Win32 UI thread for multi-second hangs.
  UINT sync_interval = win_present_sync_interval();
  // Present1 with DirtyRects is only valid on FLIP_SEQUENTIAL (per-window DComp composed swap chain);
  // FLIP_DISCARD (make_own_chain) rejects non-empty DirtyRects with DXGI_ERROR_INVALID_CALL.
  int use_p1 = flip_chain && dcomp && render_win_composed(rw) && n >= 0 && !rw->swap_needs_full && !chain_overallocated(rw);
  RECT dr[MB_PARTS];
  DXGI_PRESENT_PARAMETERS pp = {};
  if (use_p1) {
    for (int i = 0; i < n; i++) dr[i] = {parts[i].left, parts[i].top, parts[i].right, parts[i].bottom};
    if (n == 0) dr[n++] = {0, 0, 1, 1};
    pp.DirtyRectsCount = (UINT)n;
    pp.pDirtyRects = dr;
  }
  // A held window's frame (must_present 1) too: one refused is kept (present_pending) and presented again while the
  // window stays cloaked (win_reveal.h), never the window's thread held in Present for seconds as the compositor
  // takes its first frame; only one the app asked presented at once (must_present 2) waits in it.
  UINT pflags = ((must_present < 2) && (flip_chain || dcomp)) ? DXGI_PRESENT_DO_NOT_WAIT : 0;
  int max_attempts = win_present_max_attempts(pflags, rw->present_drop_streak);
  // (the frame's fence, its last work: submitted by the Present, or flushed below where the Present is refused)
  win_fence_mark(rw, 0);
  LARGE_INTEGER call_t0 = {}, call_t1 = {};
  QueryPerformanceCounter(&call_t0);
  HRESULT hr = S_OK;
  for (int attempt = 0; attempt < max_attempts; attempt++) {
    hr = use_p1 ? chain->Present1(sync_interval, pflags, &pp) : chain->Present(sync_interval, pflags);
    if (hr == DXGI_ERROR_WAS_STILL_DRAWING) win_present_refused();
    if (hr != DXGI_ERROR_WAS_STILL_DRAWING || pflags == 0 || attempt + 1 >= max_attempts) break;
    win_sleep_short_ms(2);
  }
  QueryPerformanceCounter(&call_t1);
  double present_call_ms = present_qpc_ms(call_t0, call_t1, pres_freq);
  st->call_ms = present_call_ms;
  st->pflags = pflags;
  st->si = sync_interval;
  st->hr = hr;
  if (is_device_lost_hr(hr)) {
    win_count_dropped(&win_frames_device_lost);
    rw->last_presented = 0;
    rw->shown_ok = 0;
    rw->swap_needs_full = 1;
    canvas_ok = 0;
    win_present_retry_reset(rw);
    win_handle_device_lost();
    pace_owed = 0;
    return 0;
  }
  if (hr == DXGI_ERROR_WAS_STILL_DRAWING) {
    // The canvas and swap-chain backbuffer already hold the fully encoded frame: keep `canvas_ok` intact and
    // record `present_pending = 1` + exponential backoff so unchanged retries Present directly with zero
    // submit()/CopyResource pileup and changed frames wait for the saturated GPU/compositor to drain.
    double drop_now = win_now_qpc_ms();
    rw->last_presented = 0;
    rw->swap_needs_full = 1;
    rw->present_pending = canvas_ok ? 1 : 0;
    rw->present_backed_off = 1;
    double wake_ms = win_present_record_drop(rw, drop_now, win_refused_gpu_busy(rw));
    // (its drawing in flight all the same, its fence with it: submitted now, no Present to do it)
    flight_refused++, flight_refused_w[rw - render_wins]++;
    ctx->Flush();
    if (canvas_ok) {
      rw->shown_ok = 1;
      rw->shown_streams = streams;
      rw->shown_stream_n = frame_sn;
      for (int j = 0; j < frame_sn; j++) {
        rw->shown_stream_sids[j] = frame_sids[j];
        rw->shown_stream_seqs[j] = frame_seqs[j];
      }
      rw->shown_has_images = has_images;
      rw->shown_w = vw;
      rw->shown_h = vh;
      rw->shown_scale = vscale;
      rw->shown_fb_w = fb_w;
      rw->shown_fb_h = fb_h;
      rw->shown_clear = rw->clear;
      rw->shown_light = light_now;
      rw->shown_atlas_gen = atl_gen;
      rw->shown_atlas_overwrite_seq = atl_overwrite;
      rw->shown_image_gen = img_gen;
      rw->shown_image_free_seq = img_free;
    } else {
      rw->shown_ok = 0;
    }
    pace_owed = 0;
    mb_host_wake_after(wake_ms);
    return 0;
  }
  // (a Present failed otherwise: the frame's fence submitted all the same)
  if (FAILED(hr)) ctx->Flush();
  LARGE_INTEGER commit_t0 = {}, commit_t1 = {};
  QueryPerformanceCounter(&commit_t0);
  win_visual_reattach(hr);
  commit_presented();
  QueryPerformanceCounter(&commit_t1);
  st->commit_ms = present_qpc_ms(commit_t0, commit_t1, pres_freq);
  rw->commit_owed = 0;
  win_present_retry_reset(rw);
  if (SUCCEEDED(hr)) flight_presented++, flight_presented_w[rw - render_wins]++;
  if (measure_pres && pres_freq.QuadPart > 0) {
    LARGE_INTEGER pres_t1;
    QueryPerformanceCounter(&pres_t1);
    last_present_ms_val = (double)(pres_t1.QuadPart - pres_t0.QuadPart) * 1000.0 / (double)pres_freq.QuadPart;
  }
  // (the stats' own commit, where the top offset moved, counted with the frame's: win_record_present_stats)
  QueryPerformanceCounter(&commit_t0);
  int visible_ok = win_record_present_stats(hr);
  QueryPerformanceCounter(&commit_t1);
  st->commit_ms += present_qpc_ms(commit_t0, commit_t1, pres_freq);
  if (visible_ok) {
    rw->shown_ok = 1;
    rw->swap_needs_full = 0;
    rw->shown_streams = streams;
    rw->shown_stream_n = frame_sn;
    for (int j = 0; j < frame_sn; j++) {
      rw->shown_stream_sids[j] = frame_sids[j];
      rw->shown_stream_seqs[j] = frame_seqs[j];
    }
    rw->shown_has_images = has_images;
    rw->shown_w = vw;
    rw->shown_h = vh;
    rw->shown_scale = vscale;
    rw->shown_fb_w = fb_w;
    rw->shown_fb_h = fb_h;
    rw->shown_clear = rw->clear;
    rw->shown_light = light_now;
    rw->shown_atlas_gen = atl_gen;
    rw->shown_atlas_overwrite_seq = atl_overwrite;
    rw->shown_image_gen = img_gen;
    rw->shown_image_free_seq = img_free;
  } else {
    rw->shown_ok = 0;
    rw->swap_needs_full = 1;
  }
  if (must_present && hr != DXGI_STATUS_OCCLUDED) {
    // Newly revealed / held windows commit their visual after Present: always wait for one DwmFlush
    // so DWM has composed the frame before held_shown_now() uncloaks the window.
    pace_owed = 1;
    pace_must_flush = 1;
  } else if (present_call_ms >= win_refresh_of_ms(rw)) {
    // Already blocked >= 1 refresh period inside Present: skip piling an extra DwmFlush on top.
    if (!pace_must_flush) pace_owed = 0;
  } else {
    pace_owed = hr != DXGI_STATUS_OCCLUDED ? 1 : pace_owed ? pace_owed : 2;
  }
  return SUCCEEDED(hr);
}

int mb_render_present(const float *inst, int32_t count, double r, double g, double b) {
  return mb_render_present_opts(inst, count, r, g, b, 0);
}

void mb_render_adaptive_reset(void) {
  if (rw) win_d3d_ad_forget(rw);
}

int mb_render_adaptive_settling(int wid) {
  if (wid < 0 || wid >= MB_WINS) return 0;
  RenderWin *w = &render_wins[wid];
  return (w->ad_settling || win_stream_glass_dirty_bits(w) != 0) ? 1 : 0;
}

static int render_adaptive_step(int wid, WinPresentStages *st);

// An adaptive step presents on its own (not through mb_render_present_opts): timed and said the same way.
int mb_render_adaptive_step(int wid) {
  LARGE_INTEGER t0;
  QueryPerformanceCounter(&t0);
  // (its own parts, never told the journal: a present its texture callback begins keeps its own)
  WinPresentStages st = {};
  int res = render_adaptive_step(wid, &st);
  present_slow_say("adaptive", wid, t0, &st);
  return res;
}

static int render_adaptive_step(int wid, WinPresentStages *st) {
  if (wid < 0 || wid >= MB_WINS) return 0;
  RenderWin *back = rw;
  rw = &render_wins[wid];
  LONG sbits = win_stream_glass_dirty_bits(rw);
  if ((!rw->ad_settling && !sbits) || !last_inst || (!rtv && !rw->external_tex) || !dev || !ctx ||
      (!chain && !rw->external_tex)) {
    rw->last_presented = 0;
    rw = back;
    return 0;
  }
  // (its visual cleared, mb_render_clear_visual: a step redraws last_inst, the frame from before the clear, and must not
  // be what puts the content back; a whole frame drawn instead, which does, win_visual_reattach)
  if (rw->visual_cleared) {
    rw->last_presented = 0;
    rw = back;
    return -1;
  }
  if (win_adaptive_step_stale(rw)) {
    rw->last_presented = 0;
    rw = back;
    return -1;
  }
  // (as many of its frames in flight as it may have, win_flight.h: the step neither encoded nor submitted, a beat on;
  // the round's beat as the other windows' frames left it)
  int ad_in_flight = chain ? win_fence_poll(rw) : 0;
  if (chain && mb_win_flight_holds(ad_in_flight, mb_win_flight_cap(render_software), 0, rw_is_resizing(rw), 0)) {
    flight_held_ad_w[wid]++;
    rw->last_presented = 0;
    mb_host_wake_after(win_refresh_of_ms(rw));
    rw = back;
    return 0;
  }
  int ad_gpu_busy = 0;
  if (rw->present_drop_streak > 0) {
    ad_gpu_busy = ad_in_flight > 0;
    double now_ms = win_now_qpc_ms();
    int before_deadline = (rw->present_backoff_until_ms > 0.0 && now_ms < rw->present_backoff_until_ms);
    if (ad_gpu_busy || before_deadline) {
      double wake_ms;
      if (before_deadline) {
        wake_ms = rw->present_backoff_until_ms - now_ms;
      } else {
        rw->present_drop_streak++;
        wake_ms = win_present_backoff_ms(rw, rw->present_drop_streak, ad_gpu_busy);
        rw->present_backoff_until_ms = now_ms + wake_ms;
      }
      if (wake_ms < 1.0) wake_ms = 1.0;
      rw->last_presented = 0;
      pace_owed = 0;
      mb_host_wake_after(wake_ms);
      rw = back;
      return 0;
    }
  }
  // If a prior gated frame left accumulated dirty damage, defer to a full UI frame after backoff drains
  // rather than rendering stale `last_inst` and wiping the pending dirty rects.
  if (render_win_has_dirty(rw)) {
    rw->last_presented = 0;
    rw = back;
    return -1;
  }
  if (!vbuf && !fill_vbuf(last_inst, last_count, last_bg)) {
    int lost = device_lost_pending;
    device_lost_pending = 0;
    rw->last_presented = 0;
    if (lost) {
      win_count_dropped(&win_frames_device_lost);
      rw->shown_ok = 0;
      rw->swap_needs_full = 1;
      canvas_ok = 0;
      rw = back;
      win_handle_device_lost();
      pace_owed = 0;
      return 0;
    }
    rw = back;
    return 0;
  }
  dirty_told = dirty_whole = dirty_n = 0;
  for (int i = 0; i < MB_ADAPTIVE_MAX; i++) {
    if (rw->ad_slots[i].active && rw->ad_slots[i].settle_left > 0.0)
      mb_host_render_dirty(rw->ad_slots[i].cx - rw->ad_slots[i].hx - 4.0,
                           rw->ad_slots[i].cy - rw->ad_slots[i].hy - 4.0,
                           rw->ad_slots[i].hx * 2.0 + 8.0, rw->ad_slots[i].hy * 2.0 + 8.0);
  }
  win_d3d_veil_settle_dirty(win_passes(), rw);
  sbits = win_stream_glass_take_dirty(rw);
  compute_donor_plan(win_passes(), last_inst, last_count,
                     (float)(vw > 0 ? vw : (double)fb_w / (vscale > 0.0 ? vscale : 1.0)),
                     (float)(vh > 0 ? vh : (double)fb_h / (vscale > 0.0 ? vscale : 1.0)), (float)vscale);
  d3d_passes.donor_plan_ready = 1;
  if (!dirty_whole && !mb_glass_damage_expand(last_inst, last_count, dirty, &dirty_n, fb_w / vscale, fb_h / vscale,
                                               vscale, active_donor_of(&d3d_passes)))
    dirty_whole = 1;
  d3d_passes.ad_mode = 1;
  d3d_passes.ad_backdrop_changed = (sbits != 0) ? 1 : 0;
  d3d_passes.ad_cur_dt = win_d3d_ad_next_dt(rw);
  rw->ad_frame_serial++;
  // (its slots seen in this frame too, as last_inst holds them: none let go)
  veil_assign(win_passes(), rw, last_inst, last_count, rw->ad_frame_serial);
  LARGE_INTEGER step_sub_t0, step_sub_t1, step_sub_f;
  QueryPerformanceFrequency(&step_sub_f);
  QueryPerformanceCounter(&step_sub_t0);
  int direct_rtv = !rw->external_tex && ((rw_is_resizing(rw) && !canvas_ok) || chain_overallocated(rw));
  if (!direct_rtv) ensure_canvas(fb_w, fb_h);
  if (rw->external_tex && !canvas_rtv) {
    int lost = device_lost_pending;
    device_lost_pending = 0;
    rw->last_presented = 0;
    rw->shown_ok = 0;
    if (lost) {
      win_count_dropped(&win_frames_device_lost);
      rw->swap_needs_full = 1;
      canvas_ok = 0;
      rw = back;
      win_handle_device_lost();
      pace_owed = 0;
      return 0;
    }
    rw = back;
    return 0;
  }
  ID3D11RenderTargetView *target = (!direct_rtv && canvas_rtv) ? canvas_rtv : rtv;
  rw->fence_from_canvas = (!direct_rtv && canvas_rtv) ? 1 : 0;
  D3D11_RECT parts[MB_PARTS];
  int np = (!direct_rtv && canvas_rtv) ? take_parts(fb_w, fb_h, canvas_ok, parts) : -1;
  if (direct_rtv || !canvas_rtv) dirty_told = dirty_whole = dirty_n = 0;
  if (np != 0) encode_rects(target, fb_w, fb_h, last_count, last_bg, last_inst, np < 0 ? NULL : parts, np);
  d3d_passes.donor_plan_ready = 0;
  if (!direct_rtv && canvas_rtv) {
    canvas_ok = 1;
    if (chain) {
      ID3D11Resource *back_res = NULL;
      if (rtv) rtv->GetResource(&back_res);
      if (back_res) {
        ctx->CopyResource(back_res, canvas);
        back_res->Release();
      }
    }
  }
  win_d3d_ad_finalize_frame(rw, np < 0, rw->ad_frame_serial);
  // (the step's drawing: encoded and copied, timed for the log as a frame's submit is; never told the journal)
  QueryPerformanceCounter(&step_sub_t1);
  st->submit_ms = present_qpc_ms(step_sub_t0, step_sub_t1, step_sub_f);
  if (rw->external_tex) {
    int pub_slot = 0, pub_pw = 0, pub_ph = 0;
    void *pub_handle = NULL;
    uint64_t pub_gen = 0, pub_serial = 0;
    int published = win_ext_tex_commit(&pub_slot, &pub_handle, &pub_gen, &pub_pw, &pub_ph, &pub_serial);
    if (!published) {
      // Ensure the next frame after slot release/recovery is never skipped by no-op
      // detection and delivers the settled canvas pixels.
      rw->shown_ok = 0;
    }
    win_stream_glass_finish_step(rw, sbits, published ? 1 : 0);
    pace_owed = 0;
    rw = back;
    mb_embed_tex_ready_fn cb = ext_tex_ready_cb;
    if (published && cb) {
      cb((int32_t)wid, (int32_t)pub_slot, pub_handle, pub_gen,
         (int32_t)pub_pw, (int32_t)pub_ph, pub_serial);
    }
    return published;
  }
  HRESULT hr = S_OK;
  UINT sync_interval = win_present_sync_interval();
  UINT pflags = (flip_chain || dcomp) ? DXGI_PRESENT_DO_NOT_WAIT : 0;
  int use_p1 = flip_chain && dcomp && render_win_composed(rw) && np >= 0 && !rw->swap_needs_full && !chain_overallocated(rw);
  RECT dr[MB_PARTS];
  DXGI_PRESENT_PARAMETERS pp = {};
  if (use_p1) {
    for (int i = 0; i < np; i++) dr[i] = {parts[i].left, parts[i].top, parts[i].right, parts[i].bottom};
    if (np == 0) dr[np++] = {0, 0, 1, 1};
    pp.DirtyRectsCount = (UINT)np;
    pp.pDirtyRects = dr;
  }
  int max_attempts = win_present_max_attempts(pflags, rw->present_drop_streak);
  // (the step's fence, its last work: submitted by the Present, or flushed below where the Present is refused)
  win_fence_mark(rw, 0);
  LARGE_INTEGER step_call_t0, step_call_t1, step_freq;
  QueryPerformanceFrequency(&step_freq);
  QueryPerformanceCounter(&step_call_t0);
  for (int attempt = 0; attempt < max_attempts; attempt++) {
    hr = use_p1 ? chain->Present1(sync_interval, pflags, &pp) : chain->Present(sync_interval, pflags);
    if (hr == DXGI_ERROR_WAS_STILL_DRAWING) win_present_refused();
    if (hr != DXGI_ERROR_WAS_STILL_DRAWING || pflags == 0 || attempt + 1 >= max_attempts) break;
    win_sleep_short_ms(2);
  }
  QueryPerformanceCounter(&step_call_t1);
  st->call_ms = present_qpc_ms(step_call_t0, step_call_t1, step_freq);
  st->pflags = pflags;
  st->si = sync_interval;
  st->hr = hr;
  if (is_device_lost_hr(hr)) {
    win_count_dropped(&win_frames_device_lost);
    rw->last_presented = 0;
    rw->shown_ok = 0;
    rw->swap_needs_full = 1;
    canvas_ok = 0;
    win_present_retry_reset(rw);
    rw = back;
    win_handle_device_lost();
    pace_owed = 0;
    return 0;
  }
  if (hr == DXGI_ERROR_WAS_STILL_DRAWING) {
    // Keep canvas_ok intact on WAS_STILL_DRAWING and back off exponentially so adaptive settle steps do not
    // pile extra work onto a saturated GPU/compositor.
    double drop_now = win_now_qpc_ms();
    rw->last_presented = 0;
    rw->swap_needs_full = 1;
    rw->present_pending = canvas_ok ? 1 : 0;
    double wake_ms = win_present_record_drop(rw, drop_now, win_refused_gpu_busy(rw));
    flight_refused++, flight_refused_w[rw - render_wins]++;
    ctx->Flush();
    pace_owed = 0;
    mb_host_wake_after(wake_ms);
    rw = back;
    return 0;
  }
  // (a Present failed otherwise: the step's fence submitted all the same)
  if (FAILED(hr)) ctx->Flush();
  LARGE_INTEGER step_commit_t0, step_commit_t1;
  QueryPerformanceCounter(&step_commit_t0);
  commit_presented();
  rw->commit_owed = 0;
  win_present_retry_reset(rw);
  if (SUCCEEDED(hr)) flight_presented++, flight_presented_w[rw - render_wins]++;
  int visible_ok = win_record_present_stats(hr);
  QueryPerformanceCounter(&step_commit_t1);
  st->commit_ms = present_qpc_ms(step_commit_t0, step_commit_t1, step_freq);
  if (visible_ok) {
    rw->swap_needs_full = 0;
  } else {
    rw->shown_ok = 0;
    rw->swap_needs_full = 1;
  }
  win_stream_glass_finish_step(rw, sbits, (canvas_rtv != NULL || visible_ok) ? 1 : 0);
  pace_owed = hr != DXGI_STATUS_OCCLUDED ? 1 : pace_owed ? pace_owed : 2;
  rw = back;
  return SUCCEEDED(hr);
}


// A round that goes by one beat lets every window go on it, whichever drew.
static void pace_let_go(double begun_ms) {
  for (int k = 0; k < MB_WINS; k++) render_wins[k].pace_begun_ms = begun_ms;
}
static double pace_let_go_last(void) {
  double last = 0.0;
  for (int k = 0; k < MB_WINS; k++)
    if (render_wins[k].pace_begun_ms > last) last = render_wins[k].pace_begun_ms;
  return last;
}
void mb_render_pace_stopped(void) { pace_let_go(0.0); }

// Waits `ms` by a high-resolution timer: 0 where there is none.
static int pace_rest(double ms) {
  HANDLE timer = pace_timer();
  LARGE_INTEGER due = {};
  due.QuadPart = -(LONGLONG)ceil(ms * 10000.0);
  if (!timer || !SetWaitableTimer(timer, &due, 0, NULL, NULL, FALSE)) return 0;
  WaitForSingleObject(timer, (DWORD)ms + 10);
  return 1;
}

// What the round's windows owe, taken: the wait where any owes it, whatever another's refused frame owes.
static int pace_owed_take(void) {
  int owed = 0;
  for (int k = 0; k < MB_WINS; k++) {
    int o = render_wins[k].owes_beat;
    render_wins[k].owes_beat = 0;
    if (o && owed != 1) owed = o;
  }
  return owed;
}

// A round where a window drawn, or one whose next frame is still to come, is on a display of another rate than the
// compositor's beat: each window drawn is given the moment its next frame is due by its own display, its frames held
// back till then (mb_render_pace_holds), and the first of those moments is waited for, so a slow display's window holds
// up no fast one's, nor draws at the fast one's rate. 0 where
// all go by the compositor's beat, or none drew: nothing done.
static int pace_each_its_own(void) {
  int own = 0, owed = 0;
  for (int k = 0; k < MB_WINS; k++) {
    RenderWin *w = &render_wins[k];
    if (w->owes_beat) owed = 1;
    if ((w->owes_beat || w->pace_due_ms > 0.0) && win_own_refresh_ms(w) > 0.0) own = 1;
  }
  if (!own || !owed) return 0;
  double now = win_now_qpc_ms(), rest = -1.0;
  for (int k = 0; k < MB_WINS; k++) {
    RenderWin *w = &render_wins[k];
    if (w->owes_beat) {
      double vblank, refresh = win_beat_of_ms(w, &vblank);
      if (refresh <= 0.0) refresh = win_refresh_period_ms();
      double begun = w->pace_begun_ms > 0.0 && !pace_relock ? w->pace_begun_ms : now;
      double left = w->owes_beat == 2 ? 16.0
                                      : mb_frame_pace_beat_wait_ms(now, begun, win_frame_beats(refresh), vblank, refresh);
      w->owes_beat = 0;
      w->pace_due_ms = left > 0.0 ? now + left : 0.0;
      w->pace_begun_ms = now;
      if (rest < 0.0 || left < rest) rest = left;
    } else if (w->pace_due_ms > 0.0) {
      double left = w->pace_due_ms > now ? w->pace_due_ms - now : 0.0;
      if (rest < 0.0 || left < rest) rest = left;
    } else {
      w->pace_begun_ms = 0.0;
    }
  }
  pace_relock = 0;
  if (rest > 0.0) pace_rest(rest);
  return 1;
}
// Whether window `wid`'s frames are held back for the moment its next is due: a state set as a round ends and let go
// of at the loop's next pass past it (mb_render_pace_tick), never by a clock read in the middle of a round.
int mb_render_pace_holds(int wid) { return wid >= 0 && wid < MB_WINS && render_wins[wid].pace_due_ms > 0.0; }
void mb_render_pace_tick(double now_ms) {
  for (int k = 0; k < MB_WINS; k++) {
    RenderWin *w = &render_wins[k];
    if (w->pace_due_ms > 0.0 && now_ms >= w->pace_due_ms) w->pace_due_ms = 0.0, w->pace_begun_ms = now_ms;
  }
}
// The first moment a window held back is due (ms), for the loop's wake: -1 where none is.
double mb_render_pace_due_ms(void) {
  double least = -1.0;
  for (int k = 0; k < MB_WINS; k++) {
    double at = render_wins[k].pace_due_ms;
    if (at > 0.0 && (least < 0.0 || at < least)) least = at;
  }
  return least;
}

// A composition's swap chain is not held to the display by its Present, so each round of frames (win_app.c: every
// window of the run that wanted one presented its, then this, once: each waiting after its own, two windows drew at
// half the display's rate) waits here for the compositor's beat: a frame for each of the display's, none between that
// no one sees. Without it a window that moves something every frame drew as many as the machine could: 1759 to 1794 a
// second whole in view on a 240 Hz display, 118% of a core, and 238 to 240 a second, 24% of one, waiting so. A waitable
// swap chain's handle held nothing there (1648 to 1691). The beat is the primary display's: a window on another display
// of another rate goes by its own (pace_each_its_own). Where the compositor will not say (FAILED), a rest, so nothing
// spins. A frame is as many beats as mb_frame_beats says, counted from the beat the frame before was let go on, not
// waited after its work: where its work had taken one beat of them already, it waits for the next alone. Waiting them
// all after the work, a frame whose work took 4.2 to 8.3 ms at 240 Hz came every 12.5 ms instead of 8.3, half its
// frames so.
//
// A late frame (its beats over as its work is done) lets the next begin at once. The first after the frames stopped is
// never late: it waits for the next beat, so no two are presented in one beat, the second shown a beat behind from
// then on. A held or newly shown window's (must_flush), and the first after a refused Present (pace_relock), wait for
// the compositor itself.
static void render_pace_beats(int max_beats, int allow_skip_when_late) {
  if (allow_skip_when_late && !pace_must_flush && !pace_relock && dcomp && pace_each_its_own()) return;
  int owed = pace_owed_take();
  int must_flush = pace_must_flush;
  pace_must_flush = 0;
  if (!owed && !must_flush) return;
  if (owed == 2 && !must_flush) Sleep(16);
  else if (dcomp) {
    // (kept till a beat is owed: a frame refused owes none itself)
    if (pace_relock) must_flush = 1;
    pace_relock = 0;
    int beats = max_beats > 0 ? max_beats : 1;
    double last_ms = pace_let_go_last(), vblank_ms, refresh_ms;
    if (allow_skip_when_late && !must_flush && (refresh_ms = win_compositor_beat_ms(&vblank_ms)) > 0.0) {
      double now_ms = win_now_qpc_ms();
      double begins_ms = last_ms > 0.0 ? last_ms : now_ms;
      if (refresh_ms > 0.5 && refresh_ms < 6.0) {
        // Where a beat is under 6 ms (past 167 a second) DwmFlush comes back 5.7 to 6.6 ms on, a beat and a half: about
        // 130 frames a second at 240 Hz. A frame waits there by a high-resolution timer, for its beat as the compositor
        // says they stand.
        double rest = mb_frame_pace_beat_wait_ms(now_ms, begins_ms, beats, vblank_ms, refresh_ms);
        if (rest <= 0.0 || pace_rest(rest)) {
          pace_let_go(win_now_qpc_ms());
          return;
        }
      } else {
        double beat = mb_frame_pace_late_beat_ms(now_ms, begins_ms, beats, refresh_ms);
        if (beat > 0.0) {
          pace_let_go(beat);
          return;
        }
      }
    }
    if (FAILED(MB_WIN_DWM_FLUSH())) {
      Sleep(16);
    } else if (beats > 1) {
      double now_ms = win_now_qpc_ms();
      // (the beats since the last frame's, to the nearest: a DwmFlush comes back a little after its beat)
      int passed = 1;
      if (last_ms > 0.0 && (refresh_ms = win_compositor_beat_ms(&vblank_ms)) > 0.0) {
        double elapsed_beats = (now_ms - last_ms) / refresh_ms + 0.5;
        if (!(elapsed_beats >= 1.0)) passed = 1;
        else if (elapsed_beats >= (double)beats) passed = beats;
        else passed = (int)elapsed_beats;
      }
      for (int i = passed; i < beats; i++)
        if (FAILED(MB_WIN_DWM_FLUSH())) break;
    }
    pace_let_go(win_now_qpc_ms());
  }
}

void mb_render_pace(void) { render_pace_beats(win_frame_beats(win_refresh_period_ms()), 1); }

// Single-beat compositor sync for interactive live resize: keeps VBlank-aligned DwmFlush by default
// (matching #612's zero-jitter alignment); set INVAR_RESIZE_PACE=skip to opt into skipping an extra
// vblank wait when a frame already exceeded one refresh period (for A/B testing).
void mb_render_pace_resize(void) {
  static int mode = -1;
  if (mode < 0) {
    const wchar_t *v = mb_win_env(L"INVAR_RESIZE_PACE");
    mode = (v && _wcsicmp(v, L"skip") == 0) ? 1 : 0;
  }
  render_pace_beats(1, mode);
}

// Without a window (an offscreen render): WARP's device whatever the machine has (the same rasterizer on every
// Windows: what the references are of), a texture the size a window's swap chain would be as
// the target, the text at the list's scale. A frame drawn there is drawn as a window's is, and its snapshot is of it.
static ID3D11Texture2D *off_target;

static void win_imports_device_dropped(void);
static void win_imports_mute_layer(int32_t layer_id);

extern "C" int mb_render_init_offscreen(double w, double h, double scale) {
  bool warm_exited = false;
  bool had_warm = warm_taken(&warm_exited);
  if (warm_exited) return 0;
  is_offscreen_mode = 1;
  win_device_unpublish();
  win_imports_device_dropped();
  // (the start's device let go of: drawn here by WARP's alone; what its pipeline holds of it is left, a run's)
  if (had_warm) {
    glass_free();
    blur_layers_release();
    win_layers_release();
    win_gpu3d_teardown();
    release_pipeline();
    AcquireSRWLockExclusive(&dev_lock);
    ID3D11DeviceContext *old_ctx = ctx;
    ID3D11Device *old_dev = dev;
    ctx = NULL;
    dev = NULL;
    InterlockedIncrement64(&g_device_gen);
    ReleaseSRWLockExclusive(&dev_lock);
    if (old_ctx) old_ctx->Release();
    if (old_dev) old_dev->Release();
  }
  init_render_knobs();
  CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);
  win_gpu_reset_mark_lost();
  if (FAILED(make_device(D3D_DRIVER_TYPE_WARP, 0))) {
    fprintf(stderr, "no Direct3D 11 WARP device\n");
    return 0;
  }
  // which WARP drew it (the app's own beside it, as render_windows.sh puts the pinned one, or the system's)
  HMODULE warp = GetModuleHandleW(L"d3d10warp.dll");
  wchar_t warp_path[MAX_PATH];
  if (warp && GetModuleFileNameW(warp, warp_path, MAX_PATH)) fwprintf(stderr, L"WARP %ls\n", warp_path);
  if (!make_pipeline()) {
    fprintf(stderr, "win_render: offscreen pipeline creation failed\n");
    if (ctx) {
      ctx->Release();
      ctx = NULL;
    }
    if (dev) {
      dev->Release();
      dev = NULL;
    }
    return 0;
  }
  // (with every kind's pixel shader: what is drawn here is what a window draws once they are made)
  win_d3d_core_wait_kinds(&d3d_core, /*close=*/false);
#ifdef MB_NO_MOONBIT_H
  // A missing specialized shader can otherwise fall back to the general pixel shader.
  if (InterlockedCompareExchange(&shader_stats.baked_miss, 0, 0)) return 0;
#endif
  vw = w;
  vh = h;
  vscale = scale;
  fb_w = (int)floor(w * scale + 0.5);
  fb_h = (int)floor(h * scale + 0.5);
  D3D11_TEXTURE2D_DESC td = {};
  td.Width = (UINT)fb_w;
  td.Height = (UINT)fb_h;
  td.MipLevels = td.ArraySize = 1;
  td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
  td.SampleDesc.Count = 1;
  td.Usage = D3D11_USAGE_DEFAULT;
  td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
  if (off_target) {
    off_target->Release();
    off_target = NULL;
  }
  if (rtv) {
    rtv->Release();
    rtv = NULL;
  }
  HRESULT hr_tex = dev->CreateTexture2D(&td, NULL, &off_target);
  if (FAILED(hr_tex) || !off_target) {
    fprintf(stderr, "win_render: offscreen CreateTexture2D failed (0x%08lx)\n", (unsigned long)hr_tex);
    release_pipeline();
    if (ctx) {
      ctx->Release();
      ctx = NULL;
    }
    if (dev) {
      dev->Release();
      dev = NULL;
    }
    return 0;
  }
  HRESULT hr_rtv = dev->CreateRenderTargetView(off_target, NULL, &rtv);
  if (FAILED(hr_rtv) || !rtv) {
    fprintf(stderr, "win_render: offscreen CreateRenderTargetView failed (0x%08lx)\n", (unsigned long)hr_rtv);
    off_target->Release();
    off_target = NULL;
    release_pipeline();
    if (ctx) {
      ctx->Release();
      ctx = NULL;
    }
    if (dev) {
      dev->Release();
      dev = NULL;
    }
    return 0;
  }
  mb_text_set_scale(scale);
  if (rw) win_d3d_ad_forget(rw);
  win_device_publish();
  mb_image_device_restored();
  win_gpu_reset_on_device_ready();
  return 1;
}

// Releases every COM object belonging to the dead D3D11 device (cross-TU image/stream/atlas caches, pipelines,
// per-window swap chains / DComp targets / canvases / vertex buffers, global DComp / DXGI factory, and ctx/dev)
// while preserving each open window's HWND, logical dimensions, and cached instance buffers for immediate rebuild.
static void win_device_teardown(void) {
  // Bump generation and block new worker acquisitions FIRST so no worker thread can race with teardown and publish
  // an SRV belonging to the dying device after mb_image_device_lost() / mb_stream_device_lost().
  AcquireSRWLockExclusive(&dev_lock);
  InterlockedExchange(&dev_published, 0);
  InterlockedExchange(&dev_dying, 1);
  InterlockedIncrement64(&g_device_gen);
  ReleaseSRWLockExclusive(&dev_lock);
  win_imports_device_dropped();
  win_gpu_reset_mark_lost();
  mb_views_device_lost();
  mb_image_device_lost();
  mb_stream_device_lost();
  if (capture_device_changed) capture_device_changed(0);
  mb_atlas_lost();
  win_gpu3d_teardown();
  win_layers_release();
  blur_layers_release();
  glass_free();
  d3d_passes.glass_idle_frames = 0;
  pace_owed_take();
  pace_must_flush = 0;
  pace_relock = 0;
  if (off_target) {
    off_target->Release();
    off_target = NULL;
  }
  off_ok = 0;
  atlas_occ_drop_from(0);
  atlas_pages_n = 1;
  atlas_grow_refused_side = 0;
  atlas_grow_backoff_ms = 0;
  atlas_grow_retry_at_ms = 0;
  g_atlas_overwrite_seq++;
  release_pipeline();
  RenderWin *saved_rw = rw;
  for (int k = 0; k < MB_WINS; k++) {
    rw = &render_wins[k];
    win_ext_slots_free_all(rw);
    rw->ext_publish_pending = 0;
    if (canvas_rtv) { canvas_rtv->Release(); canvas_rtv = NULL; }
    if (canvas) { canvas->Release(); canvas = NULL; }
    canvas_w = canvas_h = canvas_ok = 0;
    if (rtv) { rtv->Release(); rtv = NULL; }
    if (dtarget) dtarget->SetRoot(NULL);
    if (dcanvas) dcanvas->SetContent(NULL);
    release_panel_clip(rw);
    if (droot) { droot->RemoveAllVisuals(); droot->Release(); droot = NULL; }
    if (dunder) { dunder->RemoveAllVisuals(); dunder->Release(); dunder = NULL; }
    if (dcanvas) { dcanvas->Release(); dcanvas = NULL; }
    if (chain) { chain->Release(); chain = NULL; }
    win_own_held_release(rw);
    if (dtarget) { dtarget->Release(); dtarget = NULL; }
    if (vbuf) { vbuf->Release(); vbuf = NULL; }
    vbuf_cap = 0;
    chain_w = chain_h = 0;
    rw->shown_ok = 0;
    rw->swap_needs_full = 1;
    rw->last_presented = 0;
    rw->commit_owed = 0;
    rw->visual_cleared = 0;  // (its visual let go of: the next one made holds its new chain)
    rw->has_glass = 0;
    rw->chain_wait_at = 0.0;  // (no chain waited for with no device: a rebuild starts each one's backoff afresh)
    rw->chain_wait_n = 0;
    // (composed_shown kept: the first frame after the device is made again shows nothing where that changed it)
    win_present_retry_reset(rw);
    dirty_told = dirty_whole = dirty_n = 0;
  }
  rw = saved_rw;
  if (dcomp) {
    dcomp->Commit();
    dcomp->Release();
    dcomp = NULL;
  }
  if (dxgi_factory) {
    dxgi_factory->Release();
    dxgi_factory = NULL;
  }
  commit_after_present = false;
  AcquireSRWLockExclusive(&dev_lock);
  ID3D11DeviceContext *old_ctx = ctx;
  ID3D11Device *old_dev = dev;
  ctx = NULL;
  dev = NULL;
  InterlockedExchange(&dev_dying, 0);
  ReleaseSRWLockExclusive(&dev_lock);
  if (old_ctx) {
    old_ctx->ClearState();
    old_ctx->Flush();
    old_ctx->Release();
  }
  if (old_dev) old_dev->Release();
}

// Rebuilds the D3D11 device, pipelines, and swap chains (or offscreen WARP target) after DXGI device loss, with
// bounded exponential backoff (`100ms -> 200ms -> ... -> 2000ms`) so a mid-TDR driver reset never tight-loops.
// The surface in place (rw), strict and its composed chain not made, tries again after its backoff (win_chain_wait.h):
// that surface alone woken then (mb_host_wake_window_after), none of the others.
static void win_chain_wait_from(double now) {
  double d = mb_win_chain_retry_ms(rw->chain_wait_n);
  rw->chain_wait_n++;
  rw->chain_wait_at = now + d;
  if (rw->chain_wait_at <= 0.0) rw->chain_wait_at = d;  // (0 says not waiting)
  mb_host_wake_window_after((int)(rw - render_wins), d);
}

static void win_chain_size_and_reset(int clear_wait) {
  dxgi_factory->MakeWindowAssociation(target_hwnd, DXGI_MWA_NO_ALT_ENTER);
  fb_w = fb_h = 0;
  RECT rc = {};
  GetClientRect(target_hwnd, &rc);
  int pw = rc.right > 0 ? (int)rc.right : 1, ph = rc.bottom > rw->top_offset_px ? (int)rc.bottom - rw->top_offset_px : 1;
  mb_render_set_size(pw, ph, vw, vh, vscale);
  if (clear_wait) {
    rw->chain_wait_at = 0.0;
    rw->chain_wait_n = 0;
  }
  canvas_ok = 0;
  rw->shown_ok = 0;
  rw->swap_needs_full = 1;
}

// The surface in place waiting for its composed chain (chain_wait_at), asked to draw: its chain made where its time
// has come (the composition's device made again too where it is gone: the other surfaces untouched), 1 then and the
// frame goes on; if opted in (opaque_ok) and composed still fails, also retries its opaque child chain so a transient
// make_own_chain failure during rebuild never strands it blank; else 0, nothing drawn, no beat owed, its next try woken.
static int win_chain_try(void) {
  double now = win_now_qpc_ms();
  int wid = (int)(rw - render_wins);
  if (now < rw->chain_wait_at) {
    mb_host_wake_window_after(wid, rw->chain_wait_at - now);
    return 0;
  }
  IDXGIDevice1 *xdev = NULL;
  if (!dcomp && FAILED(dev->QueryInterface(__uuidof(IDXGIDevice1), (void **)&xdev))) xdev = NULL;
  int ok = (dcomp || xdev) && make_composed(dcomp ? NULL : xdev, target_hwnd);
  if (xdev) xdev->Release();
  if (!ok) {
    if (rw->opaque_ok && make_own_chain(target_hwnd)) {
      win_chain_size_and_reset(0);
      win_chain_wait_from(now);
      return rtv != NULL;
    }
    win_chain_wait_from(now);
    return 0;
  }
  win_chain_size_and_reset(1);
  if (rw->panel_changed) rw->panel_changed(wid);
  return rtv != NULL;
}

// The surface in place, opted in (opaque_ok) and drawn on an opaque chain of its own meanwhile, its time come: its
// composed chain made (the composition's device made again too where it is gone, the other surfaces untouched) and
// taken in place of its own, let go then; else its own kept, drawn on as before, its next try woken for. 1 made.
static int win_chain_back_try(void) {
  double now = win_now_qpc_ms();
  int wid = (int)(rw - render_wins);
  if (now < rw->chain_wait_at) {
    mb_host_wake_window_after(wid, rw->chain_wait_at - now);
    return 0;
  }
  IDXGISwapChain1 *own = chain;
  ID3D11RenderTargetView *own_rtv = rtv;
  int own_w = chain_w, own_h = chain_h, own_fb_w = fb_w, own_fb_h = fb_h;
  chain = NULL;
  rtv = NULL;
  IDXGIDevice1 *xdev = NULL;
  if (!dcomp && FAILED(dev->QueryInterface(__uuidof(IDXGIDevice1), (void **)&xdev))) xdev = NULL;
  int ok = (dcomp || xdev) && make_composed(dcomp ? NULL : xdev, target_hwnd);
  if (xdev) xdev->Release();
  if (!ok) {
    chain = own;
    rtv = own_rtv;
    chain_w = own_w, chain_h = own_h, fb_w = own_fb_w, fb_h = own_fb_h;
    win_chain_wait_from(now);
    return 0;
  }
  if (ctx) ctx->OMSetRenderTargets(0, NULL, NULL);
  if (own_rtv) own_rtv->Release();
  rw->own_held = own;  // (on screen till the composed chain's first frame is drawn over it)
  win_chain_size_and_reset(1);
  return 1;
}

// Whether the surface (w) is composed or not other than in the frame it drew last (composed_shown), noted as it is now.
static int win_composed_changed(RenderWin *w) {
  int now = 1 + render_win_composed(w);
  int was = w->composed_shown;
  w->composed_shown = now;
  if (!was || was == now) return 0;
  if (w->panel_changed) w->panel_changed((int)(w - render_wins));
  return 1;
}

// The own chain kept on screen as the surface (w) took its composed one back (own_held), let go of, and its
// dedicated opaque-fallback child HWND destroyed after the swap chain is released.
static void win_own_held_release(RenderWin *w) {
  if (w->own_held) {
    w->own_held->Release();
    w->own_held = NULL;
  }
  win_own_hwnd_destroy(w);
}

// What can bring DirectComposition back has come (a display changed, a session connected or unlocked): every surface
// waiting for its composed chain tries at once, each woken alone.
extern "C" void mb_render_chains_retry_now(void) {
  for (int k = 0; k < MB_WINS; k++) {
    RenderWin *w = &render_wins[k];
    if (w->chain_wait_at <= 0.0) continue;
    w->chain_wait_at = 1.0;  // (due: any time is past it; 0 would say not waiting)
    mb_host_wake_window_after(k, 0.0);
  }
}

// A shared device change can affect a hidden panel even when another surface caused it.
static void notify_panel_rebuild(void) {
  for (int k = 0; k < MB_WINS; ++k)
    if (render_wins[k].panel_changed) render_wins[k].panel_changed(k);
}

static int win_device_rebuild_ex(bool force_warp) {
  if (dev && ctx) return 1;
  if (dev_rebuilding) return 0;
  ULONGLONG now = GetTickCount64();
  if (dev_lost_until_ms && now < dev_lost_until_ms) {
    mb_host_wake_after((double)(dev_lost_until_ms - now));
    return 0;
  }
  dev_rebuilding = 1;
  dev_lost_streak++;
  int rebuilt = 0;
  int fell_back_to_warp = 0;
  if (is_offscreen_mode) {
    if (SUCCEEDED(make_device(D3D_DRIVER_TYPE_WARP, 0)) && dev && ctx && make_pipeline()) {
      win_d3d_core_wait_kinds(&d3d_core, /*close=*/true);
      RenderWin *saved_rw = rw;
      rw = &render_wins[0];
      int ow = fb_w > 0 ? fb_w : 128;
      int oh = fb_h > 0 ? fb_h : 128;
      D3D11_TEXTURE2D_DESC td = {};
      td.Width = (UINT)ow;
      td.Height = (UINT)oh;
      td.MipLevels = td.ArraySize = 1;
      td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
      td.SampleDesc.Count = 1;
      td.Usage = D3D11_USAGE_DEFAULT;
      td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
      if (SUCCEEDED(dev->CreateTexture2D(&td, NULL, &off_target)) && off_target &&
          SUCCEEDED(dev->CreateRenderTargetView(off_target, NULL, &rtv)) && rtv) {
        fb_w = ow;
        fb_h = oh;
        off_ok = 0;
        rebuilt = 1;
      }
      rw = saved_rw;
    }
  } else {
    for (int attempt = 0; attempt < 2; attempt++) {
      bool allow_pref = (attempt == 0);
      bool used_preferred = false;
      uint32_t attempted_low = 0;
      int32_t attempted_high = 0;
      bool made_dev = false;
      fell_back_to_warp = 0;
      if (initial_device_is_warp) {
        made_dev = SUCCEEDED(make_device(D3D_DRIVER_TYPE_WARP, 0));
      } else if (force_warp || hw_rebuild_fails >= 3) {
        // Whole hardware rebuild failed 3 consecutive times (or caller requested a single synchronous WARP restore):
        // fall back to WARP instead of leaving the window permanently black, and arm a 60s hardware recovery probe.
        made_dev = SUCCEEDED(make_device(D3D_DRIVER_TYPE_WARP, 0));
        if (made_dev) fell_back_to_warp = 1;
      } else {
        made_dev = make_hardware_device_ex(allow_pref, &used_preferred, &attempted_low, &attempted_high);
        if (!made_dev && dev_lost_streak >= 4) {
          made_dev = SUCCEEDED(make_device(D3D_DRIVER_TYPE_WARP, 0));
          if (made_dev) fell_back_to_warp = 1;
        }
      }
      if (made_dev && dev && ctx) {
        device_is_software = initial_device_is_warp || fell_back_to_warp;
        render_software = device_is_software;
        IDXGIDevice1 *xdev = NULL;
        IDXGIAdapter *adapter = NULL;
        if (SUCCEEDED(dev->QueryInterface(__uuidof(IDXGIDevice1), (void **)&xdev)) && xdev) {
          if (SUCCEEDED(xdev->GetAdapter(&adapter)) && adapter) {
            device_is_software = initial_device_is_warp || win_adapter_is_software(adapter);
            render_software = device_is_software || fell_back_to_warp;
            xdev->SetMaximumFrameLatency(win_device_max_frame_latency(render_software));
            adapter->GetParent(__uuidof(IDXGIFactory2), (void **)&dxgi_factory);
            adapter->Release();
          } else {
            device_is_software = 1;
            render_software = 1;
            xdev->SetMaximumFrameLatency(1);
          }
        }
        if (dxgi_factory && make_pipeline()) {
          flip_chain = 1;
          const wchar_t *no_dc = mb_win_env(L"INVAR_NO_DCOMP");
          if (!(no_dc && *no_dc && *no_dc != L'0') && !dcomp && xdev) {
            (void)DCompositionCreateDevice(xdev, __uuidof(IDCompositionDevice), (void **)&dcomp);
          }
          RenderWin *saved_rw = rw;
          int any_open = 0, any_ok = 0, first_ok = 1, waiting = 0;
          for (int k = 0; k < MB_WINS; k++) {
            rw = &render_wins[k];
            HWND h = target_hwnd;
            if (!h || !IsWindow(h)) continue;
            any_open = 1;
            // Only the first window (k == 0) must rebuild for the device to stand. A strict transparent surface whose
            // composed chain cannot be made waits for it alone (win_chain_wait.h): drawn nothing, never opaque, the
            // device and the other surfaces going on; standalone secondary panels keep their opaque fallback.
            int is_required = (k == 0);
            int sw_ok = 0;
            if ((k == 0 || dcomp) && make_composed(dcomp ? NULL : xdev, h)) {
              fb_w = fb_h = 0;
              sw_ok = 1;
            } else if ((!rw->strict_clear || rw->opaque_ok || (!rw->never_opaque && allow_opaque_clear_env())) &&
                       make_own_chain(h)) {
              sw_ok = 1;
            }
            if (sw_ok) {
              dxgi_factory->MakeWindowAssociation(h, DXGI_MWA_NO_ALT_ENTER);
              RECT rc = {};
              GetClientRect(h, &rc);
              int pw = rc.right > 0 ? (int)rc.right : (fb_w > 0 ? fb_w : 1);
              int ph = rc.bottom > rw->top_offset_px ? (int)rc.bottom - rw->top_offset_px : (fb_h > 0 ? fb_h : 1);
              mb_render_set_size(pw, ph, vw, vh, vscale);
              rw->chain_wait_at = 0.0;
              rw->chain_wait_n = 0;
              // (one opted in drawn opaque meanwhile: its composed chain tried again from the start of its backoff, its
              // views made here or, where they were not, in a frame after)
              if (rw->opaque_ok && !dtarget) win_chain_wait_from(win_now_qpc_ms());
              if (rtv) {
                any_ok = 1;
              } else if (is_required) {
                first_ok = 0;
              }
            } else if (is_required) {
              first_ok = 0;
            } else if (rw->strict_clear) {
              // (its composed chain not made: it waits for it, tried again from the start of its backoff)
              rw->chain_wait_n = 0;
              win_chain_wait_from(win_now_qpc_ms());
              waiting++;
            }
          }
          rw = saved_rw;
          rebuilt = mb_win_rebuild_stands(any_open, first_ok, any_ok, waiting);
        }
        if (xdev) xdev->Release();
      }
      if (!rebuilt && used_preferred && attempt == 0) {
        preferred_luid_mark_degraded(attempted_low, attempted_high);
        if (default_adapter_matches_luid(attempted_low, attempted_high)) {
          break;
        }
        fprintf(stderr,
                "win_render: preferred adapter luid=0x%08lx:0x%08lx failed pipeline/swapchain rebuild; "
                "falling back to default hardware adapter\n",
                (unsigned long)(uint32_t)attempted_high, (unsigned long)attempted_low);
        fflush(stderr);
        win_device_teardown();
        continue;
      }
      if (rebuilt && used_preferred && !device_is_software) {
        preferred_luid_clear_degraded(attempted_low, attempted_high);
      }
      break;
    }
  }
  dev_rebuilding = 0;
  if (!rebuilt) {
    if (!initial_device_is_warp && !fell_back_to_warp && !force_warp) hw_rebuild_fails++;
    win_device_teardown();
    uint64_t backoff = win_dev_backoff_ms(dev_lost_streak);
    dev_lost_until_ms = GetTickCount64() + backoff;
    mb_host_wake_after((double)backoff);
    notify_panel_rebuild();
    return 0;
  }
  if (!initial_device_is_warp && (fell_back_to_warp || device_is_software)) {
    using_warp_fallback = 1;
    hw_rebuild_fails = 0;
    warp_hw_probe_at_ms = win_preferred_now_ms() + 60000ULL;
  } else if (!initial_device_is_warp) {
    using_warp_fallback = 0;
    hw_rebuild_fails = 0;
    warp_hw_probe_at_ms = 0;
  }
  dev_lost_streak = 0;
  dev_lost_until_ms = 0;
  dev_rebuild_count++;
  win_device_publish();
  notify_panel_rebuild();
  mb_views_device_restored();
  mb_stream_device_restored();
  if (capture_device_changed) capture_device_changed(1);
  mb_image_device_restored();
  win_gpu_reset_on_device_ready();
  mb_host_request_frame();
  return 1;
}

static int win_device_rebuild(void) {
  return win_device_rebuild_ex(false);
}

static int win_try_recover_hardware(void) {
  if (!using_warp_fallback || dev_rebuilding) return 0;
  int probe_ok = 0;
#ifdef MB_NO_MOONBIT_H
  if (test_hw_probe_fn) {
    probe_ok = test_hw_probe_fn();
  } else
#endif
  {
    if (initial_device_is_warp || is_offscreen_mode) return 0;
    static const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_0};
    ID3D11Device *probe_dev = NULL;
    ID3D11DeviceContext *probe_ctx = NULL;
    uint32_t pref_low = 0;
    int32_t pref_high = 0;
    bool pref_set = preferred_luid_get(&pref_low, &pref_high);
    bool pref_degraded = pref_set && preferred_luid_is_degraded(pref_low, pref_high);
    bool probed_pref = false;
    if (pref_set && !pref_degraded) {
      IDXGIAdapter1 *adapter = find_hardware_adapter_by_luid(pref_low, pref_high, NULL);
      if (adapter) {
        probed_pref = true;
        HRESULT hr = D3D11CreateDevice(adapter, D3D_DRIVER_TYPE_UNKNOWN, NULL, D3D11_CREATE_DEVICE_BGRA_SUPPORT,
                                       levels, 3, D3D11_SDK_VERSION, &probe_dev, NULL, &probe_ctx);
        adapter->Release();
        if (SUCCEEDED(hr) && probe_dev && !win_device_is_software(probe_dev)) probe_ok = 1;
#ifdef MB_NO_MOONBIT_H
        if (test_probe_log_fn) test_probe_log_fn(1, probe_ok);
#endif
        if (probe_ctx) {
          probe_ctx->Release();
          probe_ctx = NULL;
        }
        if (probe_dev) {
          probe_dev->Release();
          probe_dev = NULL;
        }
      }
    }
    bool skip_default_probe =
        pref_set && default_adapter_matches_luid(pref_low, pref_high) && (pref_degraded || probed_pref);
    if (!probe_ok && !skip_default_probe) {
      HRESULT hr =
#ifdef MB_NO_MOONBIT_H
          test_fail_default_hardware_device ? DXGI_ERROR_UNSUPPORTED :
#endif
          D3D11CreateDevice(NULL, D3D_DRIVER_TYPE_HARDWARE, NULL, D3D11_CREATE_DEVICE_BGRA_SUPPORT, levels, 3,
                            D3D11_SDK_VERSION, &probe_dev, NULL, &probe_ctx);
      if (SUCCEEDED(hr) && probe_dev && !win_device_is_software(probe_dev)) probe_ok = 1;
#ifdef MB_NO_MOONBIT_H
      if (test_probe_log_fn) test_probe_log_fn(0, probe_ok);
#endif
      if (probe_ctx) probe_ctx->Release();
      if (probe_dev) probe_dev->Release();
    }
  }
  if (!probe_ok) {
    warp_hw_probe_at_ms = win_preferred_now_ms() + 60000ULL;
    return 0;
  }
  // Hardware D3D11 is available again: tear down WARP and rebuild onto the hardware GPU cleanly.
  using_warp_fallback = 0;
  hw_rebuild_fails = 0;
  warp_hw_probe_at_ms = 0;
  dev_lost_streak = 0;
  dev_lost_until_ms = 0;
  win_device_teardown();
  int rebuilt = win_device_rebuild();
  if (!rebuilt || !dev) {
    // Hardware rebuild failed after probe succeeded: attempt a single synchronous WARP restore
    // without poisoning hw_rebuild_fails so future retries still consider hardware if WARP also fails.
    dev_lost_until_ms = 0;
    (void)win_device_rebuild_ex(true);
    return 0;
  }
  return (dev && !using_warp_fallback) ? 1 : 0;
}

static void win_handle_device_lost(void) {
  if (dev_rebuilding) return;
  fprintf(stderr, "win_render: D3D11 device lost, tearing down and rebuilding\n");
  win_device_teardown();
  win_device_rebuild();
}

// A frame drawn into the offscreen target and finished: out[0] the CPU's time of it, out[1] the GPU's (not measured
// here: -1), in ms.
extern "C" void mb_render_draw_timed(const float *inst, int32_t count, double r, double g, double b, double *out) {
  if (!ctx || !rtv) {
    if (out) {
      out[0] = 0;
      out[1] = -1;
    }
    return;
  }
  LARGE_INTEGER f, t0, t1;
  QueryPerformanceFrequency(&f);
  QueryPerformanceCounter(&t0);
  submit(inst, count, r, g, b);
  if (ctx) ctx->Flush();  // (a device lost in submit: torn down, ctx NULL)
  QueryPerformanceCounter(&t1);
  if (!out) return;
  out[0] = (double)(t1.QuadPart - t0.QuadPart) * 1000.0 / (double)f.QuadPart;
  out[1] = -1;
}

// A benchmark's GPU diagnostics (bench_gpu --replay; gles_render.h gl_bench_diag_take's layout): D3D11 times no stage,
// surface_part or lookahead of its own, so none asked and each said unknown (-1), [31] 0.
extern "C" void mb_render_gpu_diag_enable(int32_t every) { (void)every; }

extern "C" int32_t mb_render_gpu_diag_take(double *out, int32_t cap) {
  if (!out || cap < 32) return 0;
  for (int i = 0; i < 32; i++) out[i] = -1.0;
  out[31] = 0.0;
  return 0;
}

static int write_png(const wchar_t *path, const uint8_t *bgra, int w, int h, int stride) {
  size_t plen = wcslen(path);
  if (plen > 4 && _wcsicmp(path + plen - 4, L".raw") == 0) {
    FILE *f = _wfopen(path, L"wb");
    if (!f) return 0;
    int32_t hd[2] = {w, h};
    fwrite(hd, 4, 2, f);
    for (int y = 0; y < h; y++) fwrite(bgra + (size_t)y * stride, 4, (size_t)w, f);
    fclose(f);
    return 1;
  }
  IWICImagingFactory *wic = NULL;
  IWICStream *stream = NULL;
  IWICBitmapEncoder *enc = NULL;
  IWICBitmapFrameEncode *frame = NULL;
  int ok = 0;
  CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);
  if (SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, NULL, CLSCTX_INPROC_SERVER,
                                 __uuidof(IWICImagingFactory), (void **)&wic)) &&
      SUCCEEDED(wic->CreateStream(&stream)) &&
      SUCCEEDED(stream->InitializeFromFilename(path, GENERIC_WRITE)) &&
      SUCCEEDED(wic->CreateEncoder(GUID_ContainerFormatPng, NULL, &enc)) &&
      SUCCEEDED(enc->Initialize(stream, WICBitmapEncoderNoCache)) &&
      SUCCEEDED(enc->CreateNewFrame(&frame, NULL)) && SUCCEEDED(frame->Initialize(NULL)) &&
      SUCCEEDED(frame->SetSize((UINT)w, (UINT)h))) {
    WICPixelFormatGUID fmt = GUID_WICPixelFormat32bppBGRA;
    ok = SUCCEEDED(frame->SetPixelFormat(&fmt)) &&
         SUCCEEDED(frame->WritePixels((UINT)h, (UINT)stride, (UINT)(stride * h), (BYTE *)bgra)) &&
         SUCCEEDED(frame->Commit()) && SUCCEEDED(enc->Commit());
  }
  if (frame) frame->Release();
  if (enc) enc->Release();
  if (stream) stream->Release();
  if (wic) wic->Release();
  return ok;
}

// Instances `f` (`count` of them) drawn on the ground `bg` into a texture of their own, `w` × `h`, and copied where the
// CPU reads it (a staging texture, to Map; NULL where it could not be made). What the vertex buffer holds is drawn: the
// caller has put `f` there.
static ID3D11Texture2D *redrawn_of(int w, int h, int32_t count, const float *bg, const float *f, int allow_clear = 0) {
  D3D11_TEXTURE2D_DESC td = {};
  td.Width = (UINT)w;
  td.Height = (UINT)h;
  td.MipLevels = td.ArraySize = 1;
  td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
  td.SampleDesc.Count = 1;
  td.Usage = D3D11_USAGE_DEFAULT;
  td.BindFlags = D3D11_BIND_RENDER_TARGET;
  ID3D11Texture2D *tex = NULL, *staging = NULL;
  ID3D11RenderTargetView *view = NULL;
  if (FAILED(dev->CreateTexture2D(&td, NULL, &tex))) return NULL;
  if (FAILED(dev->CreateRenderTargetView(tex, NULL, &view))) {
    tex->Release();
    return NULL;
  }
  int prev_ad_mode = d3d_passes.ad_mode;
  if (d3d_passes.ad_mode > 0) d3d_passes.ad_mode = 0;
  encode(view, w, h, count, bg, f, NULL, allow_clear ? -1 : 0);
  d3d_passes.ad_mode = prev_ad_mode;
  td.Usage = D3D11_USAGE_STAGING;
  td.BindFlags = 0;
  td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
  if (SUCCEEDED(dev->CreateTexture2D(&td, NULL, &staging))) ctx->CopyResource(staging, tex);
  view->Release();
  tex->Release();
  if (rtv) ctx->OMSetRenderTargets(1, &rtv, NULL);
  return staging;
}

// The last presented frame drawn again (its own vertex buffer holds it), as redrawn_of draws.
static ID3D11Texture2D *redrawn(int w, int h) {
  if (!vbuf && !fill_vbuf(last_inst, last_count, last_bg)) return NULL;
  return redrawn_of(w, h, last_count, last_bg, last_inst, 1);
}

// `count` instances of `f` into the vertex buffer, grown to hold them (plus the partial-redraw ground rect at slot
// `count` when `bg` is given): 0 where it could not be written.
static int fill_vbuf(const float *f, int32_t count, const float *bg) {
  if (!dev || !ctx || count < 0) return 0;
  size_t slots = (size_t)(count > 0 ? count : 1);
  const size_t stride_bytes = (size_t)MB_INST * sizeof(float);
  if (bg) {
    if (slots > ((size_t)UINT_MAX - stride_bytes) / stride_bytes) return 0;
  } else if (slots > (size_t)UINT_MAX / stride_bytes) {
    return 0;
  }
  size_t need = (slots + (bg ? 1 : 0)) * stride_bytes;
  if (!ensure_vbuf(need)) return 0;
  D3D11_MAPPED_SUBRESOURCE m;
  HRESULT hr_map = MB_WIN_MAP_VBUF(ctx, vbuf, &m);
  if (FAILED(hr_map)) {
    vbuf->Release();
    vbuf = NULL;
    vbuf_cap = 0;
    if (is_device_lost_hr(hr_map)) device_lost_pending = 1;
    return 0;
  }
  float *dst = (float *)m.pData;
  if (count > 0) win_pack_insts(dst, f, (size_t)count);
  if (bg) {
    float *gr = dst + (size_t)count * MB_INST;
    memset(gr, 0, stride_bytes);
    gr[0] = -16.0f; gr[1] = -16.0f; gr[2] = (float)vw + 32.0f; gr[3] = (float)vh + 32.0f;
    // (as submit writes it: none on a transparent window's, mb_render_set_clear)
    gr[8] = rw->clear ? 0.0f : bg[0];
    gr[9] = rw->clear ? 0.0f : bg[1];
    gr[10] = rw->clear ? 0.0f : bg[2];
    gr[11] = rw->clear ? 0.0f : 1.0f;
    gr[16] = -1e9f; gr[17] = -1e9f; gr[18] = 1e9f; gr[19] = 1e9f;
  }
  ctx->Unmap(vbuf, 0);
  return 1;
}

// Instances never presented (a shot's, packages/ui/src/shot.pion) drawn as a frame is, but `scale` pixels a point into a
// picture of their own w × h (their 0, 0 its top left), on the ground r, g, b, and its pixels into `out` as
// mb_render_drawn_pixels gives the frame's; the size frames are drawn at put back after, and the vertex buffer given
// back the frame's (a snapshot draws it again). 1 when read.
extern "C" int32_t mb_render_pixels_of(const float *inst, int32_t count, double r, double g, double b, double scale,
                                       int32_t w, int32_t h, moonbit_bytes_t out) {
  if (!dev || !ctx || count <= 0 || !(scale > 0) || w <= 0 || h <= 0) return 0;
  if ((size_t)w > SIZE_MAX / 4 / (size_t)h) return 0;
  if ((size_t)Moonbit_array_length(out) < (size_t)w * (size_t)h * 4) return 0;
  if ((size_t)count > (size_t)UINT_MAX / ((size_t)MB_INST * sizeof(float))) return 0;
  size_t n = (size_t)count * MB_INST;
  float *f = (float *)malloc(n * sizeof(float));
  if (!f) return 0;
  memcpy(f, inst, n * sizeof(float));
  float bg[3] = {(float)r, (float)g, (float)b};
  double kw = vw, kh = vh, ks = vscale;
  vscale = scale;
  vw = w / scale;
  vh = h / scale;
  int prev_ad_mode = d3d_passes.ad_mode;
  d3d_passes.ad_mode = -1;
  ID3D11Texture2D *staging = fill_vbuf(f, count) ? redrawn_of(w, h, count, bg, f) : NULL;
  d3d_passes.ad_mode = prev_ad_mode;
  vw = kw;
  vh = kh;
  vscale = ks;
  free(f);
  // (the frame's own back where it was, including the partial-redraw ground slot)
  if (last_inst) fill_vbuf(last_inst, last_count, last_bg);
  if (!staging) return 0;
  int ok = 0;
  D3D11_MAPPED_SUBRESOURCE m;
  if (SUCCEEDED(ctx->Map(staging, 0, D3D11_MAP_READ, 0, &m))) {
    for (int k = 0; k < h; k++) {
      const uint8_t *s = (const uint8_t *)m.pData + (size_t)k * m.RowPitch;
      uint8_t *d = out + (size_t)k * w * 4;
      for (int j = 0; j < w; j++, s += 4, d += 4) {
        d[0] = s[2];
        d[1] = s[1];
        d[2] = s[0];
        d[3] = s[3];
      }
    }
    ctx->Unmap(staging, 0);
    ok = 1;
  }
  staging->Release();
  return ok;
}

extern "C" int32_t mb_render_drawn_pixels(int32_t x, int32_t y, int32_t w, int32_t h, moonbit_bytes_t out) {
  int fw = fb_w, fh = fb_h;
  if (!dev || !last_inst || fw <= 0 || fh <= 0 || w <= 0 || h <= 0 || x < 0 || y < 0 || x + w > fw || y + h > fh) return 0;
  if ((size_t)Moonbit_array_length(out) < (size_t)w * h * 4) return 0;
  ID3D11Texture2D *staging = redrawn(fw, fh);
  if (!staging) return 0;
  int ok = 0;
  D3D11_MAPPED_SUBRESOURCE m;
  if (SUCCEEDED(ctx->Map(staging, 0, D3D11_MAP_READ, 0, &m))) {
    for (int r = 0; r < h; r++) {
      const uint8_t *s = (const uint8_t *)m.pData + (size_t)(y + r) * m.RowPitch + (size_t)x * 4;
      uint8_t *d = out + (size_t)r * w * 4;
      for (int k = 0; k < w; k++, s += 4, d += 4) {
        d[0] = s[2];
        d[1] = s[1];
        d[2] = s[0];
        d[3] = s[3];
      }
    }
    ctx->Unmap(staging, 0);
    ok = 1;
  }
  staging->Release();
  return ok;
}

int mb_render_snapshot(const wchar_t *path) {
  int w = fb_w, h = fb_h;
  if (!dev || w <= 0 || h <= 0) return 0;
  ID3D11Texture2D *staging = redrawn(w, h);
  if (!staging) return 0;
  int ok = 0;
  D3D11_MAPPED_SUBRESOURCE m;
  if (SUCCEEDED(ctx->Map(staging, 0, D3D11_MAP_READ, 0, &m))) {
    const uint8_t *px = (const uint8_t *)m.pData;
    int stride = (int)m.RowPitch;
    uint8_t *out = NULL;
    if (mb_views_count() > 0) {
      // the native views' pictures under the canvas, seen through its holes (premultiplied: canvas + under × (1 - α))
      out = (uint8_t *)calloc((size_t)w * h, 4);
      mb_views_draw_under(out, w, h, mb_app_scale());
      for (int y = 0; y < h; y++) {
        const uint8_t *s = px + (size_t)y * stride;
        uint8_t *d = out + (size_t)y * w * 4;
        for (int x = 0; x < w; x++, s += 4, d += 4) {
          int k = 255 - s[3];
          for (int c = 0; c < 3; c++) d[c] = (uint8_t)(s[c] + (d[c] * k + 127) / 255);
          d[3] = (uint8_t)(s[3] + (d[3] * k + 127) / 255);
        }
      }
      px = out;
      stride = w * 4;
    } else if (rw->clear) {
      out = (uint8_t *)calloc((size_t)w * h, 4);
      for (int y = 0; y < h; y++) {
        const uint8_t *s = px + (size_t)y * stride;
        uint8_t *d = out + (size_t)y * w * 4;
        for (int x = 0; x < w; x++, s += 4, d += 4) {
          uint8_t a = s[3];
          d[3] = a;
          if (a == 0) {
            d[0] = d[1] = d[2] = 0;
          } else if (a == 255) {
            d[0] = s[0]; d[1] = s[1]; d[2] = s[2];
          } else {
            for (int c = 0; c < 3; c++) {
              int v = ((int)s[c] * 255 + (a / 2)) / a;
              d[c] = (uint8_t)(v > 255 ? 255 : v);
            }
          }
        }
      }
      px = out;
      stride = w * 4;
    }
    ok = write_png(path, px, w, h, stride);
    free(out);
    ctx->Unmap(staging, 0);
  }
  staging->Release();
  return ok;
}

extern "C" int mb_render_snap_win(int wid, const wchar_t *path) {
  if (wid < 0 || wid >= MB_WINS || !dev || !path) return 0;
  RenderWin *back = rw;
  rw = &render_wins[wid];
  int ok = 0;
  if (last_inst && fb_w > 0 && fb_h > 0 && fill_vbuf(last_inst, last_count, last_bg)) {
    ok = mb_render_snapshot(path);
  }
  rw = back;
  if (last_inst) fill_vbuf(last_inst, last_count, last_bg);
  return ok;
}

extern "C" int mb_render_pictures_missing(void) { return pictures_missing; }

// Waits for the GPU to finish queued work (e.g. a window's first frame before reveal) using a reusable event query.
extern "C" int mb_render_finish_within(double ms) {
  static HANDLE nap;
  if (!dev || !ctx) return 0;
  if (finish_q && finish_q_dev != dev) finish_q->Release(), finish_q = NULL, finish_q_dev = NULL;
  if (!finish_q) {
    D3D11_QUERY_DESC qd = {D3D11_QUERY_EVENT, 0};
    if (FAILED(dev->CreateQuery(&qd, &finish_q)) || !finish_q) return 0;
    finish_q_dev = dev;
  }
  if (!nap) nap = CreateWaitableTimerExW(NULL, NULL, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
  ctx->End(finish_q);
  ctx->Flush();
  double from = win_now_qpc_ms();
  for (int i = 0; ctx->GetData(finish_q, NULL, 0, 0) == S_FALSE; i++) {
    if (ms >= 0.0 ? win_now_qpc_ms() - from >= ms : i >= 4000) return 0;
    LARGE_INTEGER due;
    due.QuadPart = -2500;  // 250 us
    if (nap && SetWaitableTimer(nap, &due, 0, NULL, NULL, FALSE)) WaitForSingleObject(nap, 5);
    else Sleep(0);
  }
  return 1;
}
extern "C" void mb_render_finish(void) { (void)mb_render_finish_within(-1.0); }

// (win_render.h) The fence its last frame was marked with (win_fence_mark), asked without waiting.
extern "C" int mb_render_drawn_through(int wid) {
  return wid >= 0 && wid < MB_WINS && win_fence_poll(&render_wins[wid]) <= 0;
}

// (win_render.h) One plain rect drawn as a frame is, into a target of its own let go of at once: what the first draw
// makes and compiles is made and compiled by it, on the device's own time.
extern "C" void mb_render_draw_ahead(void) {
  static uint64_t done_gen;
  if (!dev || !ctx || done_gen == mb_render_device_gen() + 1) return;
  done_gen = mb_render_device_gen() + 1;
  enum { SIDE = 32 };
  float one[MB_INST] = {0};
  one[2] = one[3] = (float)SIDE;
  one[8] = one[9] = one[10] = one[11] = 1.0f;
  one[16] = one[17] = -1e9f;
  one[18] = one[19] = 1e9f;
  float bg[3] = {0, 0, 0};
  double kw = vw, kh = vh, ks = vscale;
  int ad = d3d_passes.ad_mode;
  vw = vh = SIDE;
  vscale = 1.0;
  d3d_passes.ad_mode = -1;
  ID3D11Texture2D *drawn = fill_vbuf(one, 1) ? redrawn_of(SIDE, SIDE, 1, bg, one) : NULL;
  d3d_passes.ad_mode = ad;
  vw = kw;
  vh = kh;
  vscale = ks;
  if (last_inst) fill_vbuf(last_inst, last_count, last_bg);
  if (drawn) drawn->Release();
  ctx->Flush();
}

// The offscreen target as its frames left it (not the last frame drawn again: what drawing only the parts that differ
// made of it, an offscreen render's INVAR_DL_FROM), as a PNG.
extern "C" int mb_render_snapshot_drawn(const wchar_t *path) {
  if (!off_target) return 0;
  D3D11_TEXTURE2D_DESC td = {};
  off_target->GetDesc(&td);
  td.Usage = D3D11_USAGE_STAGING;
  td.BindFlags = 0;
  td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
  ID3D11Texture2D *staging = NULL;
  if (FAILED(dev->CreateTexture2D(&td, NULL, &staging))) return 0;
  ctx->CopyResource(staging, off_target);
  int ok = 0;
  D3D11_MAPPED_SUBRESOURCE m;
  if (SUCCEEDED(ctx->Map(staging, 0, D3D11_MAP_READ, 0, &m))) {
    ok = write_png(path, (const uint8_t *)m.pData, (int)td.Width, (int)td.Height, (int)m.RowPitch);
    ctx->Unmap(staging, 0);
  }
  staging->Release();
  return ok;
}

#ifdef MB_NO_MOONBIT_H
extern "C" int invar_win_offscreen_resize(double w, double h, double scale) {
  if (!dev || !ctx || !is_offscreen_mode) return 0;
  vw = w;
  vh = h;
  vscale = scale;
  fb_w = (int)floor(w * scale + 0.5);
  fb_h = (int)floor(h * scale + 0.5);
  D3D11_TEXTURE2D_DESC td = {};
  td.Width = (UINT)fb_w;
  td.Height = (UINT)fb_h;
  td.MipLevels = td.ArraySize = 1;
  td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
  td.SampleDesc.Count = 1;
  td.Usage = D3D11_USAGE_DEFAULT;
  td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
  if (off_target) {
    off_target->Release();
    off_target = NULL;
  }
  if (rtv) {
    rtv->Release();
    rtv = NULL;
  }
  if (FAILED(dev->CreateTexture2D(&td, NULL, &off_target)) || !off_target) return 0;
  if (FAILED(dev->CreateRenderTargetView(off_target, NULL, &rtv)) || !rtv) {
    off_target->Release();
    off_target = NULL;
    return 0;
  }
  canvas_ok = 0;
  off_ok = 0;
  glass_free();
  blur_layers_release();
  mb_text_set_scale(scale);
  if (rw) win_d3d_ad_forget(rw);
  return 1;
}

extern "C" int invar_win_offscreen_read_rgba(uint8_t *out, int max_bytes) {
  if (!dev || !ctx || !off_target || !out) return 0;
  D3D11_TEXTURE2D_DESC td = {};
  off_target->GetDesc(&td);
  size_t need = (size_t)td.Width * (size_t)td.Height * 4u;
  if ((size_t)max_bytes < need) return 0;
  td.Usage = D3D11_USAGE_STAGING;
  td.BindFlags = 0;
  td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
  ID3D11Texture2D *staging = NULL;
  if (FAILED(dev->CreateTexture2D(&td, NULL, &staging)) || !staging) return 0;
  ctx->CopyResource(staging, off_target);
  int ok = 0;
  D3D11_MAPPED_SUBRESOURCE m;
  if (SUCCEEDED(ctx->Map(staging, 0, D3D11_MAP_READ, 0, &m))) {
    for (UINT r = 0; r < td.Height; r++) {
      const uint8_t *s = (const uint8_t *)m.pData + (size_t)r * m.RowPitch;
      uint8_t *d = out + (size_t)r * td.Width * 4u;
      for (UINT k = 0; k < td.Width; k++, s += 4, d += 4) {
        d[0] = s[2];
        d[1] = s[1];
        d[2] = s[0];
        d[3] = s[3];
      }
    }
    ctx->Unmap(staging, 0);
    ok = 1;
  }
  staging->Release();
  return ok;
}

extern "C" int invar_win_last_part_rect(int *w_out, int *h_out) {
  if (w_out) *w_out = last_submit_parts > 0 ? (int)(last_submit_part0.right - last_submit_part0.left) : 0;
  if (h_out) *h_out = last_submit_parts > 0 ? (int)(last_submit_part0.bottom - last_submit_part0.top) : 0;
  return last_submit_parts;
}

extern "C" void invar_win_glass_force_mixed_pressure(int miss_tid, int hit_tid) {
  for (int i = 0; i < MB_GLASS_SLOTS; i++) {
    if (d3d_passes.gslots[i].tid == miss_tid) d3d_passes.gslots[i].valid = 0;
    d3d_passes.gslots[i].used = d3d_passes.gslots[i].tid == hit_tid ? 0u : (d3d_passes.gslots_clock + 1u);
  }
}

extern "C" void invar_win_reset_canvas_kept(void) {
  canvas_ok = 0;
  off_ok = 0;
  if (rw) win_d3d_ad_forget(rw);
}
#endif

// What the screen shows of the window's client area (the desktop's composition: the canvas over the native views),
// as a PNG: a check of what the snapshot above puts together itself.
int mb_screen_snapshot(void *hwnd, const wchar_t *path) {
  RECT rc;
  GetClientRect((HWND)hwnd, &rc);
  POINT o = {0, 0};
  ClientToScreen((HWND)hwnd, &o);
  int w = rc.right, h = rc.bottom;
  if (rw && target_hwnd == (HWND)hwnd && rw->top_offset_px > 0 && h > rw->top_offset_px) {
    o.y += rw->top_offset_px;
    h -= rw->top_offset_px;
  }
  if (w <= 0 || h <= 0) return 0;
  HDC screen = GetDC(NULL), mem = CreateCompatibleDC(screen);
  BITMAPINFO bi = {};
  bi.bmiHeader.biSize = sizeof bi.bmiHeader;
  bi.bmiHeader.biWidth = w;
  bi.bmiHeader.biHeight = -h;
  bi.bmiHeader.biPlanes = 1;
  bi.bmiHeader.biBitCount = 32;
  void *bits = NULL;
  HBITMAP bm = CreateDIBSection(mem, &bi, DIB_RGB_COLORS, &bits, NULL, 0);
  int ok = 0;
  if (bm) {
    HGDIOBJ was = SelectObject(mem, bm);
    if (BitBlt(mem, 0, 0, w, h, screen, o.x, o.y, SRCCOPY | CAPTUREBLT)) {
      GdiFlush();
      uint8_t *px = (uint8_t *)bits;
      for (int i = 0; i < w * h; i++) px[i * 4 + 3] = 255;
      ok = write_png(path, px, w, h, w * 4);
    }
    SelectObject(mem, was);
    DeleteObject(bm);
  }
  DeleteDC(mem);
  ReleaseDC(NULL, screen);
  return ok;
}

// The GPU's time for the last completed D3D11 frame (non-blocking timestamp query ring), in ms (-1: none yet).
extern "C" double mb_host_gpu_ms(void) {
  gpu_q_poll();
  return last_gpu_ms;
}
// Counts frames dropped due to sustained DXGI_ERROR_WAS_STILL_DRAWING backpressure or D3D11 device loss
// (TDR rebuild), feeding packages/ui's GPU-congestion adaptive degradation alongside mb_host_gpu_ms().
extern "C" int32_t mb_host_frames_dropped(void) {
  return (int32_t)InterlockedCompareExchange(&win_frames_dropped, 0, 0);
}

// The frames' classes (@hostapi.present_classes, version 1): replaced, busy and the device lost measured here (what
// each is: win_frames_dropped); a resource that could not be had and lateness to the screen not told (-1). Read with no
// lock: each count only grows.
extern "C" int32_t mb_host_present_classes(double *out, int32_t n) {
  if (!out || n < 8) return 0;
  out[0] = 1.0;
  out[1] = (double)(1 | 2 | 8);
  out[2] = 0.0;
  out[3] = (double)InterlockedCompareExchange(&win_frames_replaced, 0, 0);
  out[4] = (double)InterlockedCompareExchange(&win_frames_busy, 0, 0);
  out[5] = -1.0;
  out[6] = (double)InterlockedCompareExchange(&win_frames_device_lost, 0, 0);
  out[7] = -1.0;
  return 1;
}

extern "C" int32_t mb_host_gpu_sample(double *out) {
  out[0] = mb_host_gpu_ms();
  out[1] = (double)mb_host_frames_dropped();
  out[2] = 2.0;
  return out[0] >= 0.0 ? 1 : 0;
}

extern "C" int32_t mb_host_layer_supported(void) { return dev != NULL ? 1 : 0; }

static uint8_t mb_win_half_to_u8(uint16_t h) {
  uint32_t sign = (uint32_t)(h >> 15);
  uint32_t exp = (uint32_t)((h >> 10) & 0x1Fu);
  uint32_t mant = (uint32_t)(h & 0x3FFu);
  if (exp == 0x1Fu) return (mant != 0 || sign) ? 0 : 255;
  if (sign || exp == 0) return 0;
  if (exp >= 15u) return 255;
  float v = ldexpf((float)(1024u + mant), (int)exp - 25);
  int iv = (int)(v * 255.0f + 0.5f);
  return (uint8_t)(iv < 0 ? 0 : (iv > 255 ? 255 : iv));
}

static void (*win_layer_destroy_hook)(int32_t) = NULL;

extern "C" void mb_render_set_layer_destroy_hook(void (*fn)(int32_t)) {
  win_layer_destroy_hook = fn;
}

extern "C" void mb_host_layer_destroy(int32_t id) {
  if (id <= 0) return;
  win_imports_mute_layer(id);
  win_layer_tex_dropped(id);
  if (win_layer_destroy_hook) win_layer_destroy_hook(id);
  for (int i = 0; i < win_layers_n; i++) {
    if (win_layers[i].id != id) continue;
    if (ctx) {
      ID3D11ShaderResourceView *none = NULL;
      ctx->PSSetShaderResources(1, 1, &none);
    }
    if (win_layers[i].srv) win_layers[i].srv->Release();
    if (win_layers[i].rt) win_layers[i].rt->Release();
    if (win_layers[i].t) win_layers[i].t->Release();
    win_layers[i] = win_layers[--win_layers_n];
    win_d3d_passes_slots_invalidate_layer(&d3d_passes, id);
    for (int k = 0; k < MB_WINS; k++) render_win_invalidate_layer(&render_wins[k]);
    off_ok = 0;
    return;
  }
}

extern "C" int32_t mb_host_layer_read_rgba(int32_t id, uint8_t *out, int32_t max_len) {
  if (!dev || !ctx || id <= 0 || !out || max_len <= 0) return 0;
  MBWinLayer *L = NULL;
  for (int i = 0; i < win_layers_n; i++) {
    if (win_layers[i].id == id) {
      L = &win_layers[i];
      break;
    }
  }
  if (!L || !L->t || L->pw <= 0 || L->ph <= 0) return 0;
  int w = L->pw, h = L->ph;
  if ((size_t)w > (size_t)INT_MAX / 4u / (size_t)h) return 0;
  size_t row_bytes = (size_t)w * 4u;
  size_t need = row_bytes * (size_t)h;
  if ((size_t)max_len < need) return 0;

  D3D11_TEXTURE2D_DESC td = {};
  td.Width = (UINT)w;
  td.Height = (UINT)h;
  td.MipLevels = td.ArraySize = 1;
  td.Format = L->is_f16 ? DXGI_FORMAT_R16G16B16A16_FLOAT : DXGI_FORMAT_B8G8R8A8_UNORM;
  td.SampleDesc.Count = 1;
  td.Usage = D3D11_USAGE_STAGING;
  td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
  ID3D11Texture2D *staging = NULL;
  if (FAILED(dev->CreateTexture2D(&td, NULL, &staging)) || !staging) return 0;

  ctx->CopySubresourceRegion(staging, 0, 0, 0, 0, L->t, 0, NULL);
  int ok = 0;
  D3D11_MAPPED_SUBRESOURCE m;
  if (SUCCEEDED(ctx->Map(staging, 0, D3D11_MAP_READ, 0, &m))) {
    if (L->is_f16) {
      for (int y = 0; y < h; y++) {
        const uint16_t *s = (const uint16_t *)((const uint8_t *)m.pData + (size_t)y * m.RowPitch);
        uint8_t *d = out + (size_t)y * row_bytes;
        for (size_t i = 0; i < row_bytes; i++) d[i] = mb_win_half_to_u8(s[i]);
      }
    } else {
      for (int y = 0; y < h; y++) {
        const uint8_t *s = (const uint8_t *)m.pData + (size_t)y * m.RowPitch;
        uint8_t *d = out + (size_t)y * row_bytes;
        for (int x = 0; x < w; x++, s += 4, d += 4) {
          d[0] = s[2];
          d[1] = s[1];
          d[2] = s[0];
          d[3] = s[3];
        }
      }
    }
    ctx->Unmap(staging, 0);
    ok = 1;
  }
  staging->Release();
  return ok ? (int32_t)need : 0;
}

static MBWinLayer *win_layer_ensure_bgra(int32_t id, int32_t pw, int32_t ph) {
  MBWinLayer *L = NULL;
  for (int i = 0; i < win_layers_n; i++) {
    if (win_layers[i].id == id) {
      L = &win_layers[i];
      break;
    }
  }
  if (!L) {
    if (win_layers_n == win_layers_cap) {
      int ncap = win_layers_cap ? win_layers_cap * 2 : 16;
      MBWinLayer *grown = (MBWinLayer *)realloc(win_layers, (size_t)ncap * sizeof(MBWinLayer));
      if (!grown) return NULL;
      win_layers = grown;
      win_layers_cap = ncap;
    }
    L = &win_layers[win_layers_n++];
    memset(L, 0, sizeof *L);
    L->id = id;
  }
  ID3D11ShaderResourceView *none[4] = {NULL, NULL, NULL, NULL};
  ctx->PSSetShaderResources(0, 4, none);
  if (!L->t || L->pw != pw || L->ph != ph || L->is_f16 != 0 || L->mipmaps) {
    win_layer_tex_dropped(id);
    if (L->srv) L->srv->Release();
    if (L->rt) L->rt->Release();
    if (L->t) L->t->Release();
    L->srv = NULL;
    L->rt = NULL;
    L->t = NULL;
    L->pw = L->ph = 0;
    L->is_f16 = L->mipmaps = 0;
    D3D11_TEXTURE2D_DESC td = {};
    td.Width = (UINT)pw;
    td.Height = (UINT)ph;
    td.MipLevels = td.ArraySize = 1;
    td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    HRESULT hr_lt = dev->CreateTexture2D(&td, NULL, &L->t);
    if (FAILED(hr_lt) || !L->t) {
      L->t = NULL;
      if (is_device_lost_hr(hr_lt)) win_handle_device_lost();
      return NULL;
    }
    HRESULT hr_lrt = dev->CreateRenderTargetView(L->t, NULL, &L->rt);
    if (FAILED(hr_lrt) || !L->rt) {
      L->t->Release();
      L->t = NULL;
      L->rt = NULL;
      if (is_device_lost_hr(hr_lrt)) win_handle_device_lost();
      return NULL;
    }
    HRESULT hr_lsrv = dev->CreateShaderResourceView(L->t, NULL, &L->srv);
    if (FAILED(hr_lsrv) || !L->srv) {
      L->rt->Release();
      L->t->Release();
      L->rt = NULL;
      L->t = NULL;
      L->srv = NULL;
      if (is_device_lost_hr(hr_lsrv)) win_handle_device_lost();
      return NULL;
    }
    L->pw = pw;
    L->ph = ph;
  }
  return L;
}

extern "C" int32_t mb_render_layer_upload_bgra(int32_t id, int32_t pw, int32_t ph, const uint8_t *bgra,
                                               int32_t row_bytes) {
  if (!dev || !ctx || id <= 0 || pw <= 0 || ph <= 0 || pw > 8192 || ph > 8192 || !bgra || row_bytes < pw * 4) return 0;
  MBWinLayer *L = win_layer_ensure_bgra(id, pw, ph);
  if (!L || !L->t) return 0;
  ctx->UpdateSubresource(L->t, 0, NULL, bgra, (UINT)row_bytes, 0);
  win_layer_tex_dropped(id);
  win_d3d_passes_slots_invalidate_layer(&d3d_passes, id);
  for (int k = 0; k < MB_WINS; k++) render_win_invalidate_layer(&render_wins[k]);
  off_ok = 0;
  return 1;
}

// Uploads `pw` x `ph` top-down, tightly packed RGBA8 pixels (premultiplied alpha, as layers are sampled and read back
// by mb_host_layer_read_rgba) into layer `id` as BGRA8, alpha as given; a float16 layer is refused. An 8-bit layer of
// the same size with a mip chain keeps it, made again from the pixels.
extern "C" int32_t mb_host_layer_upload_rgba(int32_t id, int32_t pw, int32_t ph, const uint8_t *rgba, int32_t len) {
  if (!dev || !ctx || id <= 0 || pw <= 0 || ph <= 0 || pw > 16384 || ph > 16384 || !rgba || len <= 0) return 0;
  size_t row_bytes = (size_t)pw * 4u;
  size_t need = row_bytes * (size_t)ph;
  if ((size_t)len < need) return 0;
  MBWinLayer *L = NULL;
  for (int i = 0; i < win_layers_n; i++) {
    if (win_layers[i].id == id) {
      L = &win_layers[i];
      break;
    }
  }
  if (L && L->t && L->is_f16) return 0;
  uint8_t *bgra = (uint8_t *)malloc(need);
  if (!bgra) return 0;
  for (size_t i = 0; i < need; i += 4) {
    bgra[i] = rgba[i + 2];
    bgra[i + 1] = rgba[i + 1];
    bgra[i + 2] = rgba[i];
    bgra[i + 3] = rgba[i + 3];
  }
  int same = L && L->t && L->srv && !L->is_f16 && L->pw == pw && L->ph == ph;
  if (same) {
    ctx->UpdateSubresource(L->t, 0, NULL, bgra, (UINT)row_bytes, 0);
    free(bgra);
    if (L->mipmaps) ctx->GenerateMips(L->srv);
    win_layer_tex_dropped(id);
  } else {
    // (the new texture and its views are made, filled from the pixels, before the layer's entry changes: a refused
    // one leaves the layer as it was)
    UINT max_dim = dev->GetFeatureLevel() >= D3D_FEATURE_LEVEL_11_0 ? 16384u : 8192u;
    ID3D11Texture2D *nt = NULL;
    ID3D11RenderTargetView *nrt = NULL;
    ID3D11ShaderResourceView *nsrv = NULL;
    HRESULT hr = E_FAIL;
    if ((UINT)pw <= max_dim && (UINT)ph <= max_dim) {
#ifdef MB_NO_MOONBIT_H
      if (test_fail_layer_alloc > 0) {
        test_fail_layer_alloc--;
      } else
#endif
      {
        D3D11_TEXTURE2D_DESC td = {};
        td.Width = (UINT)pw;
        td.Height = (UINT)ph;
        td.MipLevels = td.ArraySize = 1;
        td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        D3D11_SUBRESOURCE_DATA init = {};
        init.pSysMem = bgra;
        init.SysMemPitch = (UINT)row_bytes;
        hr = dev->CreateTexture2D(&td, &init, &nt);
        if (SUCCEEDED(hr) && nt) hr = dev->CreateRenderTargetView(nt, NULL, &nrt);
        if (SUCCEEDED(hr) && nrt) hr = dev->CreateShaderResourceView(nt, NULL, &nsrv);
      }
    }
    free(bgra);
    if (FAILED(hr) || !nt || !nrt || !nsrv) {
      if (nsrv) nsrv->Release();
      if (nrt) nrt->Release();
      if (nt) nt->Release();
      if (is_device_lost_hr(hr)) win_handle_device_lost();
      return 0;
    }
    if (!L) {
      if (win_layers_n == win_layers_cap) {
        int ncap = win_layers_cap ? win_layers_cap * 2 : 16;
        MBWinLayer *grown = (MBWinLayer *)realloc(win_layers, (size_t)ncap * sizeof(MBWinLayer));
        if (!grown) {
          nsrv->Release();
          nrt->Release();
          nt->Release();
          return 0;
        }
        win_layers = grown;
        win_layers_cap = ncap;
      }
      L = &win_layers[win_layers_n++];
      memset(L, 0, sizeof *L);
      L->id = id;
    }
    ID3D11ShaderResourceView *none[4] = {NULL, NULL, NULL, NULL};
    ctx->PSSetShaderResources(0, 4, none);
    win_layer_tex_dropped(id);
    if (L->srv) L->srv->Release();
    if (L->rt) L->rt->Release();
    if (L->t) L->t->Release();
    L->t = nt;
    L->rt = nrt;
    L->srv = nsrv;
    L->pw = pw;
    L->ph = ph;
    L->is_f16 = L->mipmaps = 0;
  }
  win_d3d_passes_slots_invalidate_layer(&d3d_passes, id);
  for (int k = 0; k < MB_WINS; k++) render_win_invalidate_layer(&render_wins[k]);
  off_ok = 0;
  return 1;
}

// --- Embedder shared-texture import (UI thread only; adds no win_app.c symbol dependency) ---
#define MB_WIN_IMPORT_CAP 8

struct MBWinImportSlot {
  uint32_t frame;
  ID3D11Texture2D *tex;
  IDXGIKeyedMutex *mutex;
  int32_t w;
  int32_t h;
  uint64_t gen;
};

struct MBWinImportDone {
  int32_t req;
  int32_t layer;
  uint64_t gen;
  int32_t status;
};

static MBWinImportSlot win_imports[MB_WIN_IMPORT_CAP];
static MBWinImportDone win_import_done[MB_WIN_IMPORT_CAP];
static int win_import_done_n = 0;
static int32_t win_import_next_req = 1;

#ifdef MB_NO_MOONBIT_H
static int test_import_acquire_count = 0;
static int test_import_fail_release = 0;
static int test_import_fail_device_removed = 0;
static int test_import_fail_view_alloc = 0;
static int test_import_cand_live = 0;
extern "C" void mb_test_import_reset_acquire_count(void) { test_import_acquire_count = 0; }
extern "C" int mb_test_import_acquire_count(void) { return test_import_acquire_count; }
extern "C" void mb_test_import_fail_release(int n) { test_import_fail_release = n; }
extern "C" void mb_test_import_fail_device_removed(int n) { test_import_fail_device_removed = n; }
extern "C" void mb_test_import_fail_view_alloc(int n) { test_import_fail_view_alloc = n; }
extern "C" void mb_test_import_reset_cand_live(void) { test_import_cand_live = 0; }
extern "C" int mb_test_import_cand_live(void) { return test_import_cand_live; }
extern "C" int mb_test_import_active_count(void) {
  int n = 0;
  for (int i = 0; i < MB_WIN_IMPORT_CAP; i++) {
    if (win_imports[i].frame != 0) n++;
  }
  return n;
}
extern "C" void mb_test_import_set_next_req(int32_t next_req) { win_import_next_req = next_req; }
#endif

static int win_import_desc_valid(const D3D11_TEXTURE2D_DESC *d, uint32_t max_dim) {
  if (!d || max_dim == 0) return 0;
  if (d->Format != DXGI_FORMAT_B8G8R8A8_UNORM) return 0;
  if (d->SampleDesc.Count != 1) return 0;
  if (d->MipLevels != 1) return 0;
  if (d->ArraySize != 1) return 0;
  if (d->Width == 0 || d->Height == 0 || d->Width > max_dim || d->Height > max_dim) return 0;
  if ((d->MiscFlags & D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX) == 0) return 0;
  return 1;
}

#ifdef MB_NO_MOONBIT_H
extern "C" int mb_test_import_desc_valid(const D3D11_TEXTURE2D_DESC *d, uint32_t max_dim) {
  return win_import_desc_valid(d, max_dim);
}
#endif

static int win_import_device_removed(ID3D11Device *d) {
#ifdef MB_NO_MOONBIT_H
  if (test_import_fail_device_removed > 0) {
    test_import_fail_device_removed--;
    return 1;
  }
#endif
  if (!d) return 1;
  return d->GetDeviceRemovedReason() != S_OK ? 1 : 0;
}

static void win_imports_slot_clear(MBWinImportSlot *s) {
  if (!s) return;
  if (s->mutex) s->mutex->Release();
  if (s->tex) s->tex->Release();
  memset(s, 0, sizeof *s);
}

static void win_imports_device_dropped(void) {
  for (int i = 0; i < MB_WIN_IMPORT_CAP; i++) {
    win_imports_slot_clear(&win_imports[i]);
  }
}

static void win_imports_revoke_if(uint32_t frame, uint64_t gen) {
  for (int i = 0; i < MB_WIN_IMPORT_CAP; i++) {
    if (win_imports[i].frame == frame && win_imports[i].gen == gen) {
      win_imports_slot_clear(&win_imports[i]);
      return;
    }
  }
}

static void win_imports_mute_layer(int32_t layer_id) {
  if (layer_id <= 0 || win_import_done_n <= 0) return;
  int out = 0;
  for (int i = 0; i < win_import_done_n; i++) {
    if (win_import_done[i].layer != layer_id) {
      win_import_done[out++] = win_import_done[i];
    }
  }
  win_import_done_n = out;
}

extern "C" int32_t mb_render_import_offer(uint32_t frame, void *nt_handle) {
  if (frame == 0 || frame > (uint32_t)INT32_MAX || !nt_handle) return 0;
  uint64_t gen = 0;
  ID3D11Device *d = (ID3D11Device *)mb_render_device_acquire(&gen);
  if (!d) return 0;

  int free_idx = -1;
  for (int i = 0; i < MB_WIN_IMPORT_CAP; i++) {
    if (win_imports[i].frame != 0 && win_imports[i].gen != gen) {
      win_imports_slot_clear(&win_imports[i]);
    }
    if (win_imports[i].frame == frame) {
      d->Release();
      return 0;
    }
    if (win_imports[i].frame == 0 && free_idx < 0) free_idx = i;
  }
  if (free_idx < 0) {
    d->Release();
    return 0;
  }

  ID3D11Device1 *dev1 = NULL;
  ID3D11Texture2D *tex = NULL;
  IDXGIKeyedMutex *mutex = NULL;
  int ok = 0;
  D3D11_TEXTURE2D_DESC desc = {};

  if (SUCCEEDED(d->QueryInterface(__uuidof(ID3D11Device1), (void **)&dev1)) && dev1) {
    if (SUCCEEDED(dev1->OpenSharedResource1((HANDLE)nt_handle, __uuidof(ID3D11Texture2D), (void **)&tex)) && tex) {
      tex->GetDesc(&desc);
      D3D_FEATURE_LEVEL fl = d->GetFeatureLevel();
      uint32_t max_dim =
          (fl >= D3D_FEATURE_LEVEL_11_0) ? D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION : D3D10_REQ_TEXTURE2D_U_OR_V_DIMENSION;
      if (win_import_desc_valid(&desc, max_dim) &&
          SUCCEEDED(tex->QueryInterface(__uuidof(IDXGIKeyedMutex), (void **)&mutex)) && mutex) {
        ok = 1;
      }
    }
  }

  if (ok) {
    win_imports[free_idx].frame = frame;
    win_imports[free_idx].tex = tex;
    win_imports[free_idx].mutex = mutex;
    win_imports[free_idx].w = (int32_t)desc.Width;
    win_imports[free_idx].h = (int32_t)desc.Height;
    win_imports[free_idx].gen = gen;
    tex = NULL;
    mutex = NULL;
  }
  if (mutex) mutex->Release();
  if (tex) tex->Release();
  if (dev1) dev1->Release();
  d->Release();
  return ok;
}

extern "C" void mb_render_import_revoke(uint32_t frame) {
  if (frame == 0) return;
  for (int i = 0; i < MB_WIN_IMPORT_CAP; i++) {
    if (win_imports[i].frame == frame) {
      win_imports_slot_clear(&win_imports[i]);
      return;
    }
  }
}

// Drops this import's reference on one candidate object (texture or view). Until it is committed a
// candidate is referenced from here only, so this is its last public reference: a test build counts the
// object as gone from what Release() returns, not from a statement beside it.
static void win_import_cand_drop(IUnknown *p) {
  if (!p) return;
  ULONG left = p->Release();
#ifdef MB_NO_MOONBIT_H
  if (left == 0) test_import_cand_live--;
#else
  (void)left;
#endif
}

extern "C" int32_t mb_render_layer_import(uint32_t frame, int32_t layer_id, int32_t pw, int32_t ph, int32_t mipmaps) {
  uint64_t gen = 0;
  ID3D11DeviceContext *c = NULL;
  ID3D11Device *d = (ID3D11Device *)mb_render_device_and_context_acquire((void **)&c, &gen);
  ID3D11Texture2D *nt = NULL;
  ID3D11RenderTargetView *nrt = NULL;
  ID3D11ShaderResourceView *nsrv = NULL;
  ID3D11Texture2D *src_tex = NULL;
  IDXGIKeyedMutex *src_mutex = NULL;
  int lost = 0;
  int32_t ret = 0;
  int mips = mipmaps ? 1 : 0;
  MBWinImportSlot *slot = NULL;
  MBWinLayer *existing = NULL;

  if (!d || !c) goto cleanup;
  if (frame == 0 || frame > (uint32_t)INT32_MAX) goto cleanup;
  if (layer_id < 1 || layer_id > (0xffffff - MB_LAYER_TEX)) goto cleanup;
  if (pw <= 0 || ph <= 0) goto cleanup;
  if (win_import_next_req <= 0 || win_import_next_req >= INT32_MAX) goto cleanup;
  if (win_import_done_n >= MB_WIN_IMPORT_CAP) goto cleanup;

  for (int i = 0; i < MB_WIN_IMPORT_CAP; i++) {
    if (win_imports[i].frame == frame && win_imports[i].gen == gen) {
      slot = &win_imports[i];
      break;
    }
  }
  if (!slot || !slot->tex || !slot->mutex) goto cleanup;
  if (slot->w != pw || slot->h != ph) goto cleanup;

  for (int i = 0; i < win_layers_n; i++) {
    if (win_layers[i].id == layer_id) {
      existing = &win_layers[i];
      break;
    }
  }
  if (existing && existing->is_f16) goto cleanup;

  // Reserve layer table capacity and allocate candidate texture/views before acquiring the keyed mutex.
  if (!existing && win_layers_n == win_layers_cap) {
    int ncap = win_layers_cap ? win_layers_cap * 2 : 16;
    MBWinLayer *grown = (MBWinLayer *)realloc(win_layers, (size_t)ncap * sizeof(MBWinLayer));
    if (!grown) goto cleanup;
    win_layers = grown;
    win_layers_cap = ncap;
  }

  {
    HRESULT hr = S_OK;
#ifdef MB_NO_MOONBIT_H
    if (test_fail_layer_alloc > 0) {
      test_fail_layer_alloc--;
      hr = E_OUTOFMEMORY;
    }
#endif
    if (SUCCEEDED(hr)) {
      D3D11_TEXTURE2D_DESC td = {};
      td.Width = (UINT)pw;
      td.Height = (UINT)ph;
      td.ArraySize = 1;
      td.MipLevels = mips ? 0 : 1;
      if (mips) td.MiscFlags = D3D11_RESOURCE_MISC_GENERATE_MIPS;
      td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
      td.SampleDesc.Count = 1;
      td.Usage = D3D11_USAGE_DEFAULT;
      td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
      hr = d->CreateTexture2D(&td, NULL, &nt);
#ifdef MB_NO_MOONBIT_H
      if (SUCCEEDED(hr) && nt) test_import_cand_live++;
#endif
      if (SUCCEEDED(hr) && nt) {
        hr = d->CreateRenderTargetView(nt, NULL, &nrt);
#ifdef MB_NO_MOONBIT_H
        if (SUCCEEDED(hr) && nrt) test_import_cand_live++;
#endif
      }
      if (SUCCEEDED(hr) && nrt) {
#ifdef MB_NO_MOONBIT_H
        if (test_import_fail_view_alloc > 0) {
          test_import_fail_view_alloc--;
          hr = E_OUTOFMEMORY;
        } else
#endif
        {
          hr = d->CreateShaderResourceView(nt, NULL, &nsrv);
#ifdef MB_NO_MOONBIT_H
          if (SUCCEEDED(hr) && nsrv) test_import_cand_live++;
#endif
        }
      }
    }
    if (FAILED(hr) || !nt || !nrt || !nsrv) {
      if (is_device_lost_hr(hr) || win_import_device_removed(d)) lost = 1;
      goto cleanup;
    }
  }

  // Take local refs and acquire keyed mutex (key 0, timeout 0).
  src_tex = slot->tex;
  src_tex->AddRef();
  src_mutex = slot->mutex;
  src_mutex->AddRef();
  {
#ifdef MB_NO_MOONBIT_H
    test_import_acquire_count++;
#endif
    HRESULT hr_acq = src_mutex->AcquireSync(0, 0);
    if (hr_acq != S_OK) {
      if (hr_acq == WAIT_TIMEOUT) goto cleanup;
      if (hr_acq == WAIT_ABANDONED) {
        win_imports_revoke_if(frame, gen);
        goto cleanup;
      }
      if (is_device_lost_hr(hr_acq) || win_import_device_removed(d)) lost = 1;
      goto cleanup;
    }
  }

  // Copy into candidate texture and generate mipmaps if requested.
  c->CopySubresourceRegion(nt, 0, 0, 0, 0, src_tex, 0, NULL);
  if (mips) c->GenerateMips(nsrv);

  // Release keyed mutex, flush, check device removal and release status.
  {
    HRESULT hr_rel = src_mutex->ReleaseSync(0);
#ifdef MB_NO_MOONBIT_H
    if (test_import_fail_release > 0) {
      test_import_fail_release--;
      hr_rel = E_FAIL;
    }
#endif
    c->Flush();
    if (win_import_device_removed(d) || is_device_lost_hr(hr_rel)) {
      lost = 1;
      goto cleanup;
    }
    if (hr_rel != S_OK) {
      win_imports_revoke_if(frame, gen);
      goto cleanup;
    }
  }

  // Commit candidate texture into live layer table (never fails after gen check).
  if (gen != mb_render_device_gen()) goto cleanup;
  {
    MBWinLayer *L = NULL;
    for (int i = 0; i < win_layers_n; i++) {
      if (win_layers[i].id == layer_id) {
        L = &win_layers[i];
        break;
      }
    }
    if (!L) {
      if (win_layers_n >= win_layers_cap) goto cleanup;
      L = &win_layers[win_layers_n++];
      memset(L, 0, sizeof *L);
      L->id = layer_id;
    }
    ID3D11ShaderResourceView *none[4] = {NULL, NULL, NULL, NULL};
    c->PSSetShaderResources(0, 4, none);
    win_layer_tex_dropped(layer_id);
    if (L->srv) L->srv->Release();
    if (L->rt) L->rt->Release();
    if (L->t) L->t->Release();
    L->t = nt;
    L->rt = nrt;
    L->srv = nsrv;
    L->pw = pw;
    L->ph = ph;
    L->is_f16 = 0;
    L->mipmaps = mips;
    nt = NULL;
    nrt = NULL;
    nsrv = NULL;
#ifdef MB_NO_MOONBIT_H
    test_import_cand_live -= 3;
#endif
    win_d3d_passes_slots_invalidate_layer(&d3d_passes, layer_id);
    for (int k = 0; k < MB_WINS; k++) render_win_invalidate_layer(&render_wins[k]);
    off_ok = 0;
  }

  // Assign monotonic request ID and enqueue settlement.
  {
    int32_t req = win_import_next_req++;
    win_import_done[win_import_done_n].req = req;
    win_import_done[win_import_done_n].layer = layer_id;
    win_import_done[win_import_done_n].gen = gen;
    win_import_done[win_import_done_n].status = 1;
    win_import_done_n++;
    ret = req;
  }

cleanup:
  if (src_mutex) src_mutex->Release();
  if (src_tex) src_tex->Release();
  win_import_cand_drop(nsrv);
  win_import_cand_drop(nrt);
  win_import_cand_drop(nt);
  if (c) c->Release();
  if (d) d->Release();
  if (lost) {
    win_handle_device_lost();
    return 0;
  }
  return ret;
}

extern "C" int mb_render_imports_untold(void) { return win_import_done_n > 0 ? 1 : 0; }

extern "C" double mb_render_imports_ask_in_ms(void) { return win_import_done_n > 0 ? 0.0 : -1.0; }

extern "C" void mb_render_imports_tell(mb_outside_get_fn get_fn) {
  if (!get_fn || win_import_done_n <= 0) return;
  int32_t limit = win_import_next_req - 1;
  while (win_import_done_n > 0 && win_import_done[0].req <= limit) {
    mb_outside_fn f = get_fn();
    if (!f) return;
    int32_t status = win_import_done[0].status;
    if (win_import_done[0].gen != mb_render_device_gen()) {
      status = 0;
    } else if (status == 1) {
      uint64_t cur_gen = 0;
      ID3D11Device *d = (ID3D11Device *)mb_render_device_acquire(&cur_gen);
      if (!d) {
        status = 0;
      } else {
        int removed = win_import_device_removed(d);
        d->Release();
        if (cur_gen != win_import_done[0].gen) {
          status = 0;
        } else if (removed) {
          win_import_done[0].status = 0;
          win_handle_device_lost();
          continue;
        }
      }
    }
    MBWinImportDone item = win_import_done[0];
    item.status = status;
    for (int i = 1; i < win_import_done_n; i++) {
      win_import_done[i - 1] = win_import_done[i];
    }
    win_import_done_n--;
    f(MB_OUTSIDE_LAYER_IMPORT, item.req, item.status);
  }
}

extern "C" int32_t mb_host_layer_render(int32_t id, int32_t pw, int32_t ph, double scale, const float *inst,
                                        int32_t count) {
  if (!dev || !ctx || id <= 0 || pw <= 0 || ph <= 0 || !(scale > 0) || count < 0 || (count > 0 && !inst)) return 0;
  if ((size_t)count > (size_t)UINT_MAX / ((size_t)MB_INST * sizeof(float))) return 0;
  MBWinLayer *L = win_layer_ensure_bgra(id, pw, ph);
  if (!L) return 0;
  float *lf = NULL;
  if (count > 0) {
    lf = (float *)malloc((size_t)count * MB_INST * sizeof(float));
    if (!lf) return 0;
    count = mb_groups_floats_as(lf, inst, count, mb_groups_cull_at(scale), NULL);
  }
  // (a picture of the window's frame shown, at its size and scale: its adaptive glass and bare words as the window's
  // state has them now, read only; any other layer stateless, a subtree's of the same size too, never the window's
  // state moved on)
  int prev_ad_mode = d3d_passes.ad_mode;
  int whole_window = rw && prev_ad_mode >= 0 && id >= MB_FRAME_SNAP_ID_MIN && id <= MB_FRAME_SNAP_ID_MAX &&
                     fabs((double)pw - vw * vscale) < 1.0 &&
                     fabs((double)ph - vh * vscale) < 1.0 && fabs(scale - vscale) < 1e-3;
  d3d_passes.ad_mode = whole_window ? 0 : -1;
  if (whole_window && count > 0) veil_assign(win_passes(), rw, lf, count, rw->ad_frame_serial);
  ID3D11Buffer *saved_vbuf = vbuf;
  size_t saved_vbuf_cap = vbuf_cap;
  vbuf = layer_vbuf;
  vbuf_cap = layer_vbuf_cap;
  int ok = (count == 0) || fill_vbuf(lf, count);
  if (ok) {
    static const float zero_bg[3] = {0.0f, 0.0f, 0.0f};
    double kw = vw, kh = vh, ks = vscale;
    vscale = scale;
    vw = (double)pw / scale;
    vh = (double)ph / scale;
    encode(L->rt, pw, ph, count, zero_bg, lf, NULL, 1);
    vw = kw;
    vh = kh;
    vscale = ks;
  }
  d3d_passes.ad_mode = prev_ad_mode;
  layer_vbuf = vbuf;
  layer_vbuf_cap = vbuf_cap;
  vbuf = saved_vbuf;
  vbuf_cap = saved_vbuf_cap;
  free(lf);
  if (device_lost_pending) {
    device_lost_pending = 0;
    ok = 0;
    win_count_dropped(&win_frames_device_lost);
    win_handle_device_lost();
  }
  if (ctx) {
    if (rtv) ctx->OMSetRenderTargets(1, &rtv, NULL);
    else ctx->OMSetRenderTargets(0, NULL, NULL);
  }
  if (ok) {
    win_layer_tex_dropped(id);
    win_d3d_passes_slots_invalidate_layer(&d3d_passes, id);
    for (int k = 0; k < MB_WINS; k++) render_win_invalidate_layer(&render_wins[k]);
    off_ok = 0;
  }
  return ok ? 1 : 0;
}

static int win_custom_build_ps(MBWinCustomShader *sh) {
  if (!dev || !sh || !sh->src || !sh->src[0]) return 0;
  ID3D11PixelShader *out_ps = NULL;
  HRESULT hr = S_OK;
  ID3DBlob *err = NULL;
  WinD3DCustomCompileStatus st =
      win_d3d_custom_compile_cached(d3d_core.dev ? &d3d_core : NULL, dev, sh->src, strlen(sh->src),
                                    &out_ps, &hr, &err);
  if (st != WIN_D3D_CUSTOM_OK) {
    if (st == WIN_D3D_CUSTOM_ERR_COMPILE) {
      if (err) {
        fprintf(stderr, "win_render: custom shader compile failed: %.*s\n", (int)err->GetBufferSize(),
                (const char *)err->GetBufferPointer());
        err->Release();
      } else if (sh == &capture_shader) {
        fprintf(stderr, "win_render: capture shader D3DCompile failed hr=0x%08lx\n", (unsigned long)hr);
      }
    } else if (st == WIN_D3D_CUSTOM_ERR_CREATE_PS) {
      if (sh == &capture_shader) {
        fprintf(stderr, "win_render: capture shader CreatePixelShader failed hr=0x%08lx\n", (unsigned long)hr);
      }
    }
    return 0;
  }
  if (sh->ps) sh->ps->Release();
  sh->ps = out_ps;
  return 1;
}

extern "C" int32_t mb_host_shader_create(int32_t id, const char *msl, const char *glsl, const char *hlsl) {
  (void)msl;
  (void)glsl;
  if (!dev || id <= 0 || !hlsl || !hlsl[0]) return 0;
  MBWinCustomShader tmp = {};
  tmp.id = id;
  size_t len = strlen(hlsl);
  tmp.src = (char *)malloc(len + 1);
  if (!tmp.src) return 0;
  memcpy(tmp.src, hlsl, len + 1);
  if (!win_custom_build_ps(&tmp)) {
    free(tmp.src);
    return 0;
  }
  for (int i = 0; i < win_shaders_n; i++) {
    if (win_shaders[i].id == id) {
      if (win_shaders[i].ps) win_shaders[i].ps->Release();
      free(win_shaders[i].src);
      win_shaders[i] = tmp;
      return 1;
    }
  }
  if (win_shaders_n == win_shaders_cap) {
    int ncap = win_shaders_cap ? win_shaders_cap * 2 : 16;
    MBWinCustomShader *grown = (MBWinCustomShader *)realloc(win_shaders, (size_t)ncap * sizeof(MBWinCustomShader));
    if (!grown) {
      if (tmp.ps) tmp.ps->Release();
      free(tmp.src);
      return 0;
    }
    win_shaders = grown;
    win_shaders_cap = ncap;
  }
  win_shaders[win_shaders_n++] = tmp;
  return 1;
}

extern "C" void mb_host_shader_destroy(int32_t id) {
  if (id <= 0) return;
  for (int i = 0; i < win_shaders_n; i++) {
    if (win_shaders[i].id != id) continue;
    if (win_shaders[i].ps) win_shaders[i].ps->Release();
    free(win_shaders[i].src);
    win_shaders[i] = win_shaders[--win_shaders_n];
    return;
  }
}

static int win_custom_draw(MBWinCustomShader *sh, int32_t target_layer_id, int32_t pw, int32_t ph,
                           const double *uniforms, int32_t n_uniforms, const int32_t *tex_ids, int32_t nt,
                           int32_t flags, ID3D11ShaderResourceView *capture) {
  if (!sh->ps && !win_custom_build_ps(sh)) {
    if (capture) fprintf(stderr, "win_render: capture win_custom_build_ps failed\n");
    return 0;
  }

  if (!custom_cb) {
    HRESULT hr_cb = win_d3d_custom_cb_create(dev, &custom_cb);
    if (FAILED(hr_cb) || !custom_cb) {
      if (capture) fprintf(stderr, "win_render: capture CreateBuffer(custom_cb) failed hr=0x%08lx\n", (unsigned long)hr_cb);
      custom_cb = NULL;
      return 0;
    }
  }

  MBWinLayer *L = NULL;
  for (int i = 0; i < win_layers_n; i++) {
    if (win_layers[i].id == target_layer_id) {
      L = &win_layers[i];
      break;
    }
  }
  if (!L) {
    if (win_layers_n == win_layers_cap) {
      int ncap = win_layers_cap ? win_layers_cap * 2 : 16;
      MBWinLayer *grown = (MBWinLayer *)realloc(win_layers, (size_t)ncap * sizeof(MBWinLayer));
      if (!grown) {
        if (capture) fprintf(stderr, "win_render: capture win_layers realloc failed\n");
        return 0;
      }
      win_layers = grown;
      win_layers_cap = ncap;
    }
    L = &win_layers[win_layers_n++];
    memset(L, 0, sizeof *L);
    L->id = target_layer_id;
  }

  int want_f16 = (flags & 1) != 0 ? 1 : 0;
  ID3D11ShaderResourceView *nulls[4] = {NULL, NULL, NULL, NULL};
  ctx->PSSetShaderResources(0, 4, nulls);

  int mips = (flags & 2) != 0;
  if (!L->t || L->pw != pw || L->ph != ph || L->is_f16 != want_f16 || L->mipmaps != mips) {
    win_layer_tex_dropped(target_layer_id);
    if (L->srv) L->srv->Release();
    if (L->rt) L->rt->Release();
    if (L->t) L->t->Release();
    L->srv = NULL;
    L->rt = NULL;
    L->t = NULL;
    L->pw = L->ph = 0;
    L->is_f16 = 0;
    D3D11_TEXTURE2D_DESC td;
    win_d3d_custom_target_desc(pw, ph, want_f16, mips, &td);
    HRESULT hr_lt = dev->CreateTexture2D(&td, NULL, &L->t);
    if (FAILED(hr_lt) || !L->t) {
      if (capture) fprintf(stderr, "win_render: capture CreateTexture2D(%dx%d mips=%d) failed hr=0x%08lx\n",
                           pw, ph, mips, (unsigned long)hr_lt);
      L->t = NULL;
      if (is_device_lost_hr(hr_lt)) win_handle_device_lost();
      return 0;
    }
    HRESULT hr_lrt = dev->CreateRenderTargetView(L->t, NULL, &L->rt);
    if (FAILED(hr_lrt) || !L->rt) {
      if (capture) fprintf(stderr, "win_render: capture CreateRenderTargetView failed hr=0x%08lx\n", (unsigned long)hr_lrt);
      L->t->Release();
      L->t = NULL;
      L->rt = NULL;
      if (is_device_lost_hr(hr_lrt)) win_handle_device_lost();
      return 0;
    }
    HRESULT hr_lsrv = dev->CreateShaderResourceView(L->t, NULL, &L->srv);
    if (FAILED(hr_lsrv) || !L->srv) {
      if (capture) fprintf(stderr, "win_render: capture CreateShaderResourceView failed hr=0x%08lx\n", (unsigned long)hr_lsrv);
      L->rt->Release();
      L->t->Release();
      L->rt = NULL;
      L->t = NULL;
      L->srv = NULL;
      if (is_device_lost_hr(hr_lsrv)) win_handle_device_lost();
      return 0;
    }
    L->pw = pw;
    L->ph = ph;
    L->is_f16 = want_f16;
    L->mipmaps = mips;
  }

  float ufloat[64];
  int32_t nu = n_uniforms > 64 ? 64 : n_uniforms;
  for (int32_t i = 0; i < nu; i++) ufloat[i] = (float)uniforms[i];
  win_d3d_custom_constants(ctx, custom_cb, pw, ph, ufloat, nu);

  ID3D11ShaderResourceView *in_srv[4] = {d3d_core.stand_srv, d3d_core.stand_srv, d3d_core.stand_srv, d3d_core.stand_srv};
  for (int32_t i = 0; i < nt; i++) {
    int32_t tid = tex_ids[i];
    if (tid <= 0) continue;
    ID3D11ShaderResourceView *s = tid >= MB_LAYER_DEPTH_TEX ? NULL
                                : tid > MB_LAYER_TEX ? mb_layer_srv(tid - MB_LAYER_TEX)
                                : tid > MB_STREAM_TEX ? (ID3D11ShaderResourceView *)mb_stream_srv(tid - MB_STREAM_TEX)
                                : (ID3D11ShaderResourceView *)mb_image_srv(tid);
    if (s) in_srv[i] = s;
  }

  if (capture) in_srv[0] = capture;
  win_d3d_custom_draw(ctx, &d3d_core, custom_cb, sh->ps, L->rt, pw, ph, in_srv);
  if (rtv) ctx->OMSetRenderTargets(1, &rtv, NULL);
  else ctx->OMSetRenderTargets(0, NULL, NULL);
  if (mips) ctx->GenerateMips(L->srv);
  win_layer_tex_dropped(target_layer_id);
  win_d3d_passes_slots_invalidate_layer(&d3d_passes, target_layer_id);
  for (int k = 0; k < MB_WINS; k++) render_win_invalidate_layer(&render_wins[k]);
  off_ok = 0;
  return 1;
}

extern "C" int32_t mb_host_shader_run(int32_t shader_id, int32_t target_layer_id, int32_t pw, int32_t ph,
                                      const double *uniforms, int32_t n_uniforms, const int32_t *tex_ids, int32_t n_tex,
                                      int32_t flags) {
  if (!dev || !ctx || !d3d_core.pvs || shader_id <= 0 || target_layer_id <= 0 || pw <= 0 || ph <= 0) return 0;
  if (n_uniforms < 0 || (n_uniforms > 0 && !uniforms)) return 0;
  if (n_tex < 0 || (n_tex > 0 && !tex_ids)) return 0;
  int32_t nt = n_tex > 4 ? 4 : n_tex;
  int32_t target_tid = MB_LAYER_TEX + target_layer_id;
  for (int32_t i = 0; i < nt; i++) {
    if (tex_ids[i] == target_tid || tex_ids[i] >= MB_LAYER_DEPTH_TEX) return 0;
  }
  MBWinCustomShader *sh = NULL;
  for (int i = 0; i < win_shaders_n; i++) {
    if (win_shaders[i].id == shader_id) {
      sh = &win_shaders[i];
      break;
    }
  }
  if (!sh) return 0;
  return win_custom_draw(sh, target_layer_id, pw, ph, uniforms, n_uniforms, tex_ids, nt, flags, NULL);
}

extern "C" int mb_render_capture_frame(int layer, int w, int h, int mipmaps, double gain, void *view) {
  if (!dev || !ctx || !d3d_core.pvs || !view || layer <= 0 || w <= 0 || h <= 0) {
    fprintf(stderr, "win_render: capture frame invalid state dev=%d ctx=%d pvs=%d view=%d layer=%d w=%d h=%d\n",
            dev != NULL, ctx != NULL, d3d_core.pvs != NULL, view != NULL, layer, w, h);
    return 0;
  }
  return win_custom_draw(&capture_shader, layer, w, h, &gain, 1, NULL, 0, mipmaps ? 2 : 0,
                         static_cast<ID3D11ShaderResourceView *>(view));
}

static int win_mesh_ensure_pipeline(void) {
  if (!dev) return 0;
  if (win_d3d_mesh_pipe_ready(&win_mesh_pipe)) return 1;
  WinD3DMeshPipe next;
  memset(&next, 0, sizeof(next));
  if (FAILED(win_d3d_mesh_pipe_create_cached(d3d_core.dev ? &d3d_core : NULL, dev, &next))) return 0;
  win_d3d_mesh_pipe_release(&win_mesh_pipe);
  win_mesh_pipe = next;
  return 1;
}

static void win_mesh_resolve_srv(void *user, int32_t cmd, int32_t t0, int32_t t1,
                                 ID3D11ShaderResourceView *srvs[2]) {
  (void)user;
  (void)cmd;
  if (t0 > 0) {
    ID3D11ShaderResourceView *s = t0 >= MB_LAYER_DEPTH_TEX ? NULL
                                : t0 > MB_LAYER_TEX ? mb_layer_srv(t0 - MB_LAYER_TEX)
                                : t0 > MB_STREAM_TEX ? (ID3D11ShaderResourceView *)mb_stream_srv(t0 - MB_STREAM_TEX)
                                : (ID3D11ShaderResourceView *)mb_image_srv(t0);
    if (s) srvs[0] = s;
  }
  if (t1 > 0) {
    ID3D11ShaderResourceView *s = t1 >= MB_LAYER_DEPTH_TEX ? NULL
                                : t1 > MB_LAYER_TEX ? mb_layer_srv(t1 - MB_LAYER_TEX)
                                : t1 > MB_STREAM_TEX ? (ID3D11ShaderResourceView *)mb_stream_srv(t1 - MB_STREAM_TEX)
                                : (ID3D11ShaderResourceView *)mb_image_srv(t1);
    if (s) srvs[1] = s;
  }
}

static int win_mesh_f32_exact_int(float f, int32_t *out) {
  if (!(f == f) || f < -16777216.0f || f >= 16777216.0f) return 0;
  int32_t v = (int32_t)f;
  if ((float)v != f) return 0;
  *out = v;
  return 1;
}

extern "C" int32_t mb_host_mesh_draw_batch(int32_t target_layer_id, int32_t pw, int32_t ph, int32_t clear,
                                           const float *verts, int32_t n_verts,
                                           const int32_t *indices, int32_t n_indices,
                                           const float *cmds, int32_t n_cmds) {
  if (!dev || !ctx || target_layer_id <= 0 || pw <= 0 || ph <= 0) return 0;
  if (n_verts < 0 || n_indices < 0 || n_cmds < 0) return 0;
  if (n_verts > 0 && !verts) return 0;
  if (n_indices > 0 && !indices) return 0;
  if (n_cmds > 0 && !cmds) return 0;
  int32_t target_tid = MB_LAYER_TEX + target_layer_id;
  for (int32_t i = 0; i < n_cmds; i++) {
    const float *c = cmds + (size_t)i * 24;
    int32_t io = 0, ic = 0, bv = 0, t0 = 0, t1 = 0, bm = 0, sm = 0;
    if (!win_mesh_f32_exact_int(c[0], &io) || !win_mesh_f32_exact_int(c[1], &ic) ||
        !win_mesh_f32_exact_int(c[2], &bv) || !win_mesh_f32_exact_int(c[3], &t0) ||
        !win_mesh_f32_exact_int(c[4], &t1) || !win_mesh_f32_exact_int(c[5], &bm) ||
        !win_mesh_f32_exact_int(c[6], &sm)) return 0;
    if (t0 == target_tid || t1 == target_tid || t0 >= MB_LAYER_DEPTH_TEX || t1 >= MB_LAYER_DEPTH_TEX) return 0;
    if (bm < 0 || bm > 6 || sm < 0 || sm > 2) return 0;
    if (ic < 3 || io < 0 || ic > n_indices - io || bv < 0 || bv >= n_verts) return 0;
    int32_t max_rel = n_verts - bv;
    for (int32_t k = 0; k < ic; k++) {
      int32_t idx = indices[io + k];
      if (idx < 0 || idx >= max_rel) return 0;
    }
  }
  if (!win_mesh_ensure_pipeline()) return 0;

  MBWinLayer *L = NULL;
  for (int i = 0; i < win_layers_n; i++) {
    if (win_layers[i].id == target_layer_id) { L = &win_layers[i]; break; }
  }
  if (L && L->t && L->is_f16 != 0) return 0;
  if (!L) {
    if (win_layers_n == win_layers_cap) {
      int ncap = win_layers_cap ? win_layers_cap * 2 : 16;
      MBWinLayer *grown = (MBWinLayer *)realloc(win_layers, (size_t)ncap * sizeof(MBWinLayer));
      if (!grown) return 0;
      win_layers = grown;
      win_layers_cap = ncap;
    }
    L = &win_layers[win_layers_n++];
    memset(L, 0, sizeof *L);
    L->id = target_layer_id;
  }
  ID3D11ShaderResourceView *nulls[4] = {NULL, NULL, NULL, NULL};
  ctx->PSSetShaderResources(0, 4, nulls);
  int fresh = 0;
  if (!L->t || L->pw != pw || L->ph != ph) {
    fresh = 1;
    win_layer_tex_dropped(target_layer_id);
    if (L->srv) L->srv->Release();
    if (L->rt) L->rt->Release();
    if (L->t) L->t->Release();
    L->srv = NULL; L->rt = NULL; L->t = NULL;
    L->pw = L->ph = 0; L->is_f16 = L->mipmaps = 0;
    D3D11_TEXTURE2D_DESC td = {};
    td.Width = (UINT)pw;
    td.Height = (UINT)ph;
    td.MipLevels = td.ArraySize = 1;
    td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    if (FAILED(dev->CreateTexture2D(&td, NULL, &L->t)) || !L->t) return 0;
    if (FAILED(dev->CreateRenderTargetView(L->t, NULL, &L->rt)) || !L->rt) {
      L->t->Release(); L->t = NULL; return 0;
    }
    if (FAILED(dev->CreateShaderResourceView(L->t, NULL, &L->srv)) || !L->srv) {
      L->rt->Release(); L->t->Release(); L->rt = NULL; L->t = NULL; return 0;
    }
    L->pw = pw; L->ph = ph; L->is_f16 = 0;
  }

  if (n_verts > 0) {
    size_t vbytes = (size_t)n_verts * 4 * sizeof(float);
    if (FAILED(win_d3d_mesh_buf_reserve(dev, &win_mesh_vb, &win_mesh_vb_cap, 65536,
                                        D3D11_BIND_VERTEX_BUFFER, vbytes))) return 0;
    if (FAILED(win_d3d_mesh_buf_write(ctx, win_mesh_vb, verts, vbytes))) return 0;
  }
  if (n_indices > 0) {
    size_t ibytes = (size_t)n_indices * sizeof(int32_t);
    if (FAILED(win_d3d_mesh_buf_reserve(dev, &win_mesh_ib, &win_mesh_ib_cap, 32768,
                                        D3D11_BIND_INDEX_BUFFER, ibytes))) return 0;
    if (FAILED(win_d3d_mesh_buf_write(ctx, win_mesh_ib, indices, ibytes))) return 0;
  }

  win_d3d_mesh_draw(ctx, &win_mesh_pipe, d3d_core.sampler, d3d_core.stand_srv,
                    win_mesh_vb, win_mesh_ib, L->rt, pw, ph, clear || fresh,
                    cmds, n_cmds, n_verts, n_indices, win_mesh_resolve_srv, NULL);
  ctx->PSSetShaderResources(0, 4, nulls);
  ctx->RSSetState(d3d_core.raster);
  if (rtv) ctx->OMSetRenderTargets(1, &rtv, NULL);
  else ctx->OMSetRenderTargets(0, NULL, NULL);
  win_layer_tex_dropped(target_layer_id);
  win_d3d_passes_slots_invalidate_layer(&d3d_passes, target_layer_id);
  for (int k = 0; k < MB_WINS; k++) render_win_invalidate_layer(&render_wins[k]);
  off_ok = 0;
  return 1;
}

// ---- the glyphs' atlas's pages (atlas_pages.h) ----
extern "C" {
int mb_atlas_pages_said;
void mb_render_set_atlas_max_pages(int n) { mb_atlas_pages_said = n > 0 ? n : 0; }

// (one atlas: colour glyphs in it with the others, atlas_size(true) 0)
int32_t mb_host_atlas_pages_most(int32_t colour) {
  if (colour) return 1;
  return mb_atlas_pages_cap(mb_atlas_size, 4, D3D11_REQ_TEXTURE2D_ARRAY_AXIS_DIMENSION);
}

int32_t mb_host_atlas_pages_now(int32_t colour) { return colour ? 1 : atlas_pages_n; }

int32_t mb_host_atlas_initial_size(int32_t colour) { return colour ? 0 : atlas_initial_side(); }

// How many pages the atlas's texture has (for tests).
int32_t mb_render_atlas_pages_held(int32_t colour) {
  if (colour || !atlas) return colour ? 1 : 0;
  D3D11_TEXTURE2D_DESC d;
  atlas->GetDesc(&d);
  return (int32_t)d.ArraySize;
}

// The atlas made `n` pages, now (uploads and draws are this thread's, in order): a texture array of n made, the pages
// both have copied into it on the GPU, put in the old one's place. Pages given back are no one's (their texels'
// occupancy dropped) and every window's next frame is drawn whole, as one may show a glyph that was on them.
int32_t mb_host_atlas_pages(int32_t colour, int32_t n) {
  if (colour) return n == 1;
  if (n == atlas_pages_n) return 1;
  if (n < 1 || n > mb_host_atlas_pages_most(0) || !dev || !ctx || !atlas) return 0;
  if (!atlas_replace(mb_atlas_size, n)) return 0;
  if (n < atlas_pages_n) {
    atlas_occ_drop_from(n);
    g_atlas_overwrite_seq++;
  } else {
    // (pages added several times in a frame: each copy handed to the GPU before the next texture is made)
    ctx->Flush();
  }
  atlas_pages_n = n;
  return 1;
}
}

// ---- 3D GPU passes into ShaderTarget (`mb_gpu3d_exec` over D3D11 host adoption) ----

static const mb_gpu3d_host_api *win_gpu3d_api = NULL;
static LONGLONG win_gpu3d_dev_gen = -1;
static LONGLONG win_gpu3d_adopt_failed_gen = -1;
static LONGLONG win_gpu3d_caps_gen = -1;
static int32_t win_gpu3d_caps_cached = 0;
static int win_gpu3d_timing_on = 0;
static double win_gpu3d_last_cpu_ms = 0.0;
static double win_gpu3d_last_gpu_ms = 0.0;
#ifdef MB_NO_MOONBIT_H
static int win_gpu3d_test_fail_device_lost = 0;
#endif

#define MB_GPU3D_Q_SLOTS 4
static GpuQuerySlot gpu3d_q[MB_GPU3D_Q_SLOTS];
static int gpu3d_q_head = 0, gpu3d_q_tail = 0, gpu3d_q_init_done = 0, gpu3d_q_ok = 0;

static void gpu3d_q_free(void) {
  for (int i = 0; i < MB_GPU3D_Q_SLOTS; i++) {
    if (gpu3d_q[i].disjoint) {
      gpu3d_q[i].disjoint->Release();
      gpu3d_q[i].disjoint = NULL;
    }
    if (gpu3d_q[i].ts_begin) {
      gpu3d_q[i].ts_begin->Release();
      gpu3d_q[i].ts_begin = NULL;
    }
    if (gpu3d_q[i].ts_end) {
      gpu3d_q[i].ts_end->Release();
      gpu3d_q[i].ts_end = NULL;
    }
    gpu3d_q[i].in_flight = 0;
  }
  gpu3d_q_head = 0;
  gpu3d_q_tail = 0;
  gpu3d_q_init_done = 0;
  gpu3d_q_ok = 0;
  win_gpu3d_last_gpu_ms = 0.0;
}

static int gpu3d_q_ensure(void) {
  if (gpu3d_q_init_done) return gpu3d_q_ok;
  gpu3d_q_init_done = 1;
  gpu3d_q_ok = 0;
  // Never allocate timestamp queries on a software adapter (GetData stalls the render thread).
  if (!dev || !ctx || win_device_is_software(dev)) return 0;
  D3D11_QUERY_DESC dq = {};
  dq.Query = D3D11_QUERY_TIMESTAMP_DISJOINT;
  D3D11_QUERY_DESC tq = {};
  tq.Query = D3D11_QUERY_TIMESTAMP;
  for (int i = 0; i < MB_GPU3D_Q_SLOTS; i++) {
    if (FAILED(dev->CreateQuery(&dq, &gpu3d_q[i].disjoint)) || !gpu3d_q[i].disjoint ||
        FAILED(dev->CreateQuery(&tq, &gpu3d_q[i].ts_begin)) || !gpu3d_q[i].ts_begin ||
        FAILED(dev->CreateQuery(&tq, &gpu3d_q[i].ts_end)) || !gpu3d_q[i].ts_end) {
      gpu3d_q_free();
      gpu3d_q_init_done = 1;
      gpu3d_q_ok = 0;
      return 0;
    }
    gpu3d_q[i].in_flight = 0;
  }
  gpu3d_q_head = 0;
  gpu3d_q_tail = 0;
  gpu3d_q_ok = 1;
  return 1;
}

static void gpu3d_q_poll(void) {
  if (!gpu3d_q_ok || !ctx) return;
  for (int n = 0; n < MB_GPU3D_Q_SLOTS; n++) {
    GpuQuerySlot *s = &gpu3d_q[gpu3d_q_head];
    if (!s->in_flight) break;
    D3D11_QUERY_DATA_TIMESTAMP_DISJOINT dj = {};
    UINT64 t0 = 0, t1 = 0;
    HRESULT hr_d = ctx->GetData(s->disjoint, &dj, sizeof dj, D3D11_ASYNC_GETDATA_DONOTFLUSH);
    if (hr_d == S_FALSE) break;
    if (FAILED(hr_d)) {
      s->in_flight = 0;
      gpu3d_q_head = (gpu3d_q_head + 1) % MB_GPU3D_Q_SLOTS;
      continue;
    }
    HRESULT hr_0 = ctx->GetData(s->ts_begin, &t0, sizeof t0, D3D11_ASYNC_GETDATA_DONOTFLUSH);
    if (hr_0 == S_FALSE) break;
    HRESULT hr_1 = ctx->GetData(s->ts_end, &t1, sizeof t1, D3D11_ASYNC_GETDATA_DONOTFLUSH);
    if (hr_1 == S_FALSE) break;
    if (hr_0 == S_OK && hr_1 == S_OK) {
      double ms = win_gpu_query_ms(&dj, t0, t1);
      if (ms >= 0.0) win_gpu3d_last_gpu_ms = ms;
    }
    s->in_flight = 0;
    gpu3d_q_head = (gpu3d_q_head + 1) % MB_GPU3D_Q_SLOTS;
  }
}

static int gpu3d_q_begin(void) {
  if (!win_gpu3d_timing_on || gpu_q_active || !gpu3d_q_ensure()) return -1;
  gpu3d_q_poll();
  int idx = gpu3d_q_tail;
  if (gpu3d_q[idx].in_flight) return -1;
  ctx->Begin(gpu3d_q[idx].disjoint);
  ctx->End(gpu3d_q[idx].ts_begin);
  return idx;
}

static void gpu3d_q_end(int idx) {
  if (idx < 0 || idx >= MB_GPU3D_Q_SLOTS || !ctx || !gpu3d_q_ok) return;
  ctx->End(gpu3d_q[idx].ts_end);
  ctx->End(gpu3d_q[idx].disjoint);
  gpu3d_q[idx].in_flight = 1;
  gpu3d_q_tail = (idx + 1) % MB_GPU3D_Q_SLOTS;
}

static void win_gpu3d_teardown(void) {
  gpu3d_q_free();
  mb_gpu3d_exec_reset(&win_gpu3d_exec);
  win_gpu3d_dev_gen = -1;
  win_gpu3d_adopt_failed_gen = -1;
  win_gpu3d_caps_gen = -1;
  win_gpu3d_caps_cached = 0;
}

static int win_gpu3d_fmt_from_dxgi(DXGI_FORMAT fmt) {
  switch (fmt) {
    case DXGI_FORMAT_B8G8R8A8_UNORM: return MB_GPU3D_FMT_BGRA8_UNORM;
    case DXGI_FORMAT_R8G8B8A8_UNORM: return MB_GPU3D_FMT_RGBA8_UNORM;
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB: return MB_GPU3D_FMT_RGBA8_UNORM_SRGB;
    case DXGI_FORMAT_R16G16_FLOAT: return MB_GPU3D_FMT_RG16_FLOAT;
    case DXGI_FORMAT_R16G16B16A16_FLOAT: return MB_GPU3D_FMT_RGBA16_FLOAT;
    case DXGI_FORMAT_R32G32B32A32_FLOAT: return MB_GPU3D_FMT_RGBA32_FLOAT;
    default: return MB_GPU3D_FMT_NONE;
  }
}

// Note: `mb_stream_srv` may lazily allocate/release stream textures or run a video processor blit
// on `ctx`, so this lookup callback has side effects and must only run on the render thread.
static int win_gpu3d_lookup_tex(void *u, int32_t tid, mb_gpu3d_host_texture *out) {
  (void)u;
  if (tid <= 0 || tid >= MB_LAYER_DEPTH_TEX || !out) return 0;
  ID3D11ShaderResourceView *srv =
      tid > MB_LAYER_TEX    ? mb_layer_srv(tid - MB_LAYER_TEX)
      : tid > MB_STREAM_TEX ? (ID3D11ShaderResourceView *)mb_stream_srv(tid - MB_STREAM_TEX)
                            : (ID3D11ShaderResourceView *)mb_image_srv(tid);
  if (!srv) return 0;
  ID3D11Resource *res = NULL;
  srv->GetResource(&res);
  if (!res) return 0;
  ID3D11Texture2D *tex = NULL;
  HRESULT hr = res->QueryInterface(__uuidof(ID3D11Texture2D), (void **)&tex);
  res->Release();
  if (FAILED(hr) || !tex) return 0;
  D3D11_TEXTURE2D_DESC td = {};
  tex->GetDesc(&td);
  int fmt = win_gpu3d_fmt_from_dxgi(td.Format);
  if (fmt == MB_GPU3D_FMT_NONE || td.ArraySize != 1 || td.SampleDesc.Count != 1) {
    tex->Release();
    return 0;
  }
  out->struct_size = (uint32_t)sizeof(*out);
  out->texture = (void *)tex;
  out->w = (int)td.Width;
  out->h = (int)td.Height;
  out->fmt = fmt;
  out->levels = (int)td.MipLevels;
  tex->Release();
  return 1;
}

static void win_gpu3d_say(const char *line) { fprintf(stderr, "%s\n", line); }

static int win_gpu3d_ensure_ready(void) {
  if (!InterlockedCompareExchange(&dev_published, 0, 0) || InterlockedCompareExchange(&dev_dying, 0, 0) ||
      !warm_is_claimed() || !win_gpu3d_api || !dev || !ctx)
    return 0;
  LONGLONG cur_gen = InterlockedCompareExchange64(&g_device_gen, 0, 0);
  if (win_gpu3d_exec.dev > 0 && win_gpu3d_dev_gen == cur_gen) return 1;
  if (win_gpu3d_adopt_failed_gen == cur_gen) return 0;
  // Device generation changed (teardown/rebuild or offscreen re-init): reset before adopting.
  gpu3d_q_free();
  mb_gpu3d_exec_reset(&win_gpu3d_exec);
  win_gpu3d_dev_gen = -1;
  win_gpu3d_caps_gen = -1;
  win_gpu3d_caps_cached = 0;
  win_gpu3d_exec.ways.spawn = win_gpu3d_spawn;
  win_gpu3d_exec.ways.wake = mb_host_wake_now;
  win_gpu3d_exec.ways.say = win_gpu3d_say;
  if (!mb_gpu3d_exec_init(&win_gpu3d_exec, win_gpu3d_api, MB_GPU3D_HOST_D3D11, (void *)dev, (void *)ctx,
                          MB_GPU3D_FMT_BGRA8_UNORM, MB_LAYER_TEX)) {
    win_gpu3d_adopt_failed_gen = cur_gen;
    return 0;
  }
  win_gpu3d_dev_gen = cur_gen;
  return 1;
}

// Allocates a fresh D3D11 layer texture + RTV + SRV for a 3D pass without mutating `win_layers`
// yet, so a failed or device-lost pass never leaves a half-built layer entry behind.
static int win_layer_alloc_3d(int pw, int ph, int want_f16, int mips, ID3D11Texture2D **out_t,
                              ID3D11RenderTargetView **out_rt, ID3D11ShaderResourceView **out_srv) {
  *out_t = NULL;
  *out_rt = NULL;
  *out_srv = NULL;
  D3D11_TEXTURE2D_DESC td = {};
  td.Width = (UINT)pw;
  td.Height = (UINT)ph;
  td.ArraySize = 1;
  td.MipLevels = mips ? 0 : 1;
  if (mips) td.MiscFlags = D3D11_RESOURCE_MISC_GENERATE_MIPS;
  td.Format = want_f16 ? DXGI_FORMAT_R16G16B16A16_FLOAT : DXGI_FORMAT_B8G8R8A8_UNORM;
  td.SampleDesc.Count = 1;
  td.Usage = D3D11_USAGE_DEFAULT;
  td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
  ID3D11Texture2D *nt = NULL;
  HRESULT hr = dev->CreateTexture2D(&td, NULL, &nt);
  if (FAILED(hr) || !nt) {
    if (is_device_lost_hr(hr)) win_handle_device_lost();
    return 0;
  }
  ID3D11RenderTargetView *nrt = NULL;
  hr = dev->CreateRenderTargetView(nt, NULL, &nrt);
  if (FAILED(hr) || !nrt) {
    nt->Release();
    if (is_device_lost_hr(hr)) win_handle_device_lost();
    return 0;
  }
  ID3D11ShaderResourceView *nsrv = NULL;
  hr = dev->CreateShaderResourceView(nt, NULL, &nsrv);
  if (FAILED(hr) || !nsrv) {
    nrt->Release();
    nt->Release();
    if (is_device_lost_hr(hr)) win_handle_device_lost();
    return 0;
  }
  *out_t = nt;
  *out_rt = nrt;
  *out_srv = nsrv;
  return 1;
}

// Commits a newly allocated 3D target texture into `win_layers` (never called after device loss).
static int win_layer_commit_3d(int32_t id, int pw, int ph, int want_f16, int mips, ID3D11Texture2D *nt,
                               ID3D11RenderTargetView *nrt, ID3D11ShaderResourceView *nsrv) {
  MBWinLayer *L = NULL;
  for (int i = 0; i < win_layers_n; i++) {
    if (win_layers[i].id == id) {
      L = &win_layers[i];
      break;
    }
  }
  if (!L) {
    if (win_layers_n == win_layers_cap) {
      int ncap = win_layers_cap ? win_layers_cap * 2 : 16;
      MBWinLayer *grown = (MBWinLayer *)realloc(win_layers, (size_t)ncap * sizeof *win_layers);
      if (!grown) return 0;
      win_layers = grown;
      win_layers_cap = ncap;
    }
    L = &win_layers[win_layers_n++];
    memset(L, 0, sizeof *L);
    L->id = id;
  } else {
    if (ctx) {
      ID3D11ShaderResourceView *none[4] = {NULL, NULL, NULL, NULL};
      ctx->PSSetShaderResources(0, 4, none);
    }
    if (L->srv) L->srv->Release();
    if (L->rt) L->rt->Release();
    if (L->t) L->t->Release();
  }
  L->t = nt;
  L->rt = nrt;
  L->srv = nsrv;
  L->pw = pw;
  L->ph = ph;
  L->is_f16 = want_f16;
  L->mipmaps = mips;
  return 1;
}

extern "C" {
int32_t mb_host_gpu3d_set_api(const void *api_ptr) {
  if (!api_ptr) {
    win_gpu3d_teardown();
    win_gpu3d_api = NULL;
    return 1;
  }
  const mb_gpu3d_host_api *api = (const mb_gpu3d_host_api *)api_ptr;
  if (win_gpu3d_api == api) {
    (void)win_gpu3d_ensure_ready();
    return 1;
  }
  // Refuse swapping to a different function table while one is already installed.
  if (win_gpu3d_api != NULL) return 0;
  if (!mb_gpu3d_api_valid(api)) return 0;
  win_gpu3d_teardown();
  win_gpu3d_api = api;
  (void)win_gpu3d_ensure_ready();
  return 1;
}

int32_t mb_host_gpu3d_caps(void) {
  if (!win_gpu3d_ensure_ready()) return 0;
  LONGLONG cur_gen = InterlockedCompareExchange64(&g_device_gen, 0, 0);
  if (win_gpu3d_caps_gen == cur_gen) return win_gpu3d_caps_cached;
  int32_t caps = mb_gpu3d_exec_caps_bits(&win_gpu3d_exec);
  if ((caps & MB_GPU3D_CAP_MSAA_4X) != 0) {
    UINT q = 0;
    HRESULT hr = dev->CheckMultisampleQualityLevels(DXGI_FORMAT_B8G8R8A8_UNORM, 4, &q);
    if (FAILED(hr) || q == 0) caps &= ~(MB_GPU3D_CAP_MSAA_4X | MB_GPU3D_CAP_DEPTH_RESOLVE_4X);
  }
  win_gpu3d_caps_cached = caps;
  win_gpu3d_caps_gen = cur_gen;
  return caps;
}

int32_t mb_host_gpu3d_backend_name(char *buf, int32_t cap) {
  if (!win_gpu3d_ensure_ready()) return 0;
  return mb_gpu3d_exec_backend_name(&win_gpu3d_exec, buf, cap);
}

static DXGI_FORMAT win_gpu3d_dxgi_fmt(int32_t fmt) {
  switch (fmt) {
    case MB_GPU3D_FMT_RGBA8_UNORM: return DXGI_FORMAT_R8G8B8A8_UNORM;
    case MB_GPU3D_FMT_RGBA8_UNORM_SRGB: return DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
    case MB_GPU3D_FMT_RG16_FLOAT: return DXGI_FORMAT_R16G16_FLOAT;
    case MB_GPU3D_FMT_RGBA16_FLOAT: return DXGI_FORMAT_R16G16B16A16_FLOAT;
    case MB_GPU3D_FMT_RGBA32_FLOAT: return DXGI_FORMAT_R32G32B32A32_FLOAT;
    default: return DXGI_FORMAT_UNKNOWN;
  }
}

int32_t mb_host_gpu3d_texture_create(int32_t id, int32_t w, int32_t h, int32_t fmt, int32_t mipmaps,
                                     const uint8_t *data, int64_t len) {
  if (!win_gpu3d_ensure_ready()) return 0;
  if (!mb_gpu3d_validate_texture_args(&win_gpu3d_exec, id, w, h, fmt, mipmaps, data, len)) return 0;
  int levels = mipmaps ? mb_gpu3d_mip_count(w, h) : 1;
  if (levels <= 1) {
    // Adopted D3D11 devices reject `mipmaps != 0` in `texture_new`; a 1x1 texture only has 1 level.
    return mb_gpu3d_exec_texture_create(&win_gpu3d_exec, id, w, h, fmt, 0, data, len);
  }
  if (levels > 32) return 0;
  DXGI_FORMAT dxgi_fmt = win_gpu3d_dxgi_fmt(fmt);
  int bpp = mb_gpu3d_tex_fmt_bpp(fmt);
  if (dxgi_fmt == DXGI_FORMAT_UNKNOWN || bpp <= 0) return 0;

  uint8_t *mip_bufs[32];
  D3D11_SUBRESOURCE_DATA init[32];
  memset(mip_bufs, 0, sizeof(mip_bufs));
  memset(init, 0, sizeof(init));
  init[0].pSysMem = data;
  init[0].SysMemPitch = (UINT)w * (UINT)bpp;
  int cw = w, ch = h;
  const uint8_t *prev = data;
  int ok = 0;
  ID3D11Texture2D *tex = NULL;
  for (int lv = 1; lv < levels; lv++) {
    int dw = cw > 1 ? cw / 2 : 1;
    int dh = ch > 1 ? ch / 2 : 1;
    size_t dbytes = (size_t)dw * (size_t)dh * (size_t)bpp;
    mip_bufs[lv] = (uint8_t *)malloc(dbytes);
    if (!mip_bufs[lv] || !mb_gpu3d_downsample_mip(fmt, prev, cw, ch, mip_bufs[lv], dw, dh)) {
      goto cleanup;
    }
    init[lv].pSysMem = mip_bufs[lv];
    init[lv].SysMemPitch = (UINT)dw * (UINT)bpp;
    prev = mip_bufs[lv];
    cw = dw;
    ch = dh;
  }
  {
    D3D11_TEXTURE2D_DESC td = {};
    td.Width = (UINT)w;
    td.Height = (UINT)h;
    td.MipLevels = (UINT)levels;
    td.ArraySize = 1;
    td.Format = dxgi_fmt;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    HRESULT hr = dev->CreateTexture2D(&td, init, &tex);
    if (FAILED(hr) || !tex) {
      if (is_device_lost_hr(hr)) win_handle_device_lost();
      goto cleanup;
    }
  }
  {
    mb_gpu3d_host_texture htex;
    memset(&htex, 0, sizeof(htex));
    htex.struct_size = (uint32_t)sizeof(htex);
    htex.texture = (void *)tex;
    htex.w = w;
    htex.h = h;
    htex.fmt = fmt;
    htex.levels = levels;
    ok = mb_gpu3d_exec_texture_wrap_owned(&win_gpu3d_exec, id, &htex);
  }
cleanup:
  if (tex) tex->Release();
  for (int lv = 1; lv < levels; lv++) free(mip_bufs[lv]);
  return ok;
}

void mb_host_gpu3d_texture_destroy(int32_t id) {
  if (win_gpu3d_exec.dev <= 0) return;
  mb_gpu3d_exec_texture_destroy(&win_gpu3d_exec, id);
}

int32_t mb_host_gpu3d_buffer_create(int32_t id, int32_t usage, const uint8_t *data, int64_t len) {
  if (!win_gpu3d_ensure_ready()) return 0;
  return mb_gpu3d_exec_buffer_create(&win_gpu3d_exec, id, usage, data, len);
}

int32_t mb_host_gpu3d_buffer_update(int32_t id, int64_t offset, const uint8_t *data, int64_t len) {
  if (!win_gpu3d_ensure_ready()) return 0;
  return mb_gpu3d_exec_buffer_update(&win_gpu3d_exec, id, offset, data, len);
}

void mb_host_gpu3d_buffer_destroy(int32_t id) {
  if (win_gpu3d_exec.dev <= 0) return;
  mb_gpu3d_exec_buffer_destroy(&win_gpu3d_exec, id);
}

int32_t mb_host_gpu3d_sampler_create(int32_t id, int32_t wrap_s, int32_t wrap_t, int32_t mag_f, int32_t min_f,
                                     int32_t cmp_f) {
  if (!win_gpu3d_ensure_ready()) return 0;
  return mb_gpu3d_exec_sampler_create(&win_gpu3d_exec, id, wrap_s, wrap_t, mag_f, min_f, cmp_f);
}

void mb_host_gpu3d_sampler_destroy(int32_t id) {
  if (win_gpu3d_exec.dev <= 0) return;
  mb_gpu3d_exec_sampler_destroy(&win_gpu3d_exec, id);
}

int32_t mb_host_gpu3d_pipeline_create(int32_t id, const uint8_t *desc, int64_t len) {
  if (!win_gpu3d_ensure_ready()) return 0;
  return mb_gpu3d_exec_pipeline_create(&win_gpu3d_exec, id, desc, len);
}

int32_t mb_host_gpu3d_pipelines_create(const int32_t *ids, int32_t count, const uint8_t *descs_frame,
                                       int64_t frame_len) {
  if (!win_gpu3d_ensure_ready()) return 0;
  return mb_gpu3d_exec_pipelines_create_batch(&win_gpu3d_exec, ids, count, descs_frame, frame_len);
}

int32_t mb_host_gpu3d_pipeline_start(int32_t id, const uint8_t *desc, int64_t len) {
  if (!win_gpu3d_ensure_ready()) return 0;
  return mb_gpu3d_exec_pipeline_start(&win_gpu3d_exec, id, desc, len);
}

int32_t mb_host_gpu3d_pipelines_start(const int32_t *ids, int32_t count, const uint8_t *descs_frame,
                                      int64_t frame_len) {
  if (!win_gpu3d_ensure_ready()) return 0;
  return mb_gpu3d_exec_pipelines_start(&win_gpu3d_exec, ids, count, descs_frame, frame_len);
}

int32_t mb_host_gpu3d_pipeline_status(int32_t id) { return mb_gpu3d_exec_pipeline_status(&win_gpu3d_exec, id); }

void mb_host_gpu3d_pipeline_destroy(int32_t id) {
  if (win_gpu3d_exec.dev <= 0) return;
  mb_gpu3d_exec_pipeline_destroy(&win_gpu3d_exec, id);
}

// of the last pass: MB_GPU3D_ERR_WAITS for one that only waits for its pipelines
static int32_t win_gpu3d_last_err;

int32_t mb_host_gpu3d_pass_run(int32_t target_layer_id, int32_t phys_w, int32_t phys_h, int32_t target_flags,
                               const uint8_t *pass_bytes, int64_t pass_len) {
  win_gpu3d_last_err = MB_GPU3D_ERR_INVALID;
  if (target_layer_id <= 0 || target_layer_id >= (MB_LAYER_DEPTH_TEX - MB_LAYER_TEX) ||
      phys_w <= 0 || phys_h <= 0 || !pass_bytes || pass_len <= 0)
    return 0;
  if (!win_gpu3d_ensure_ready()) return 0;

  int depth_only = (target_flags & MB_GPU3D_TARGET_DEPTH_ONLY) != 0 ? 1 : 0;
  if (depth_only && target_flags != (MB_GPU3D_TARGET_DEPTH_ONLY | MB_GPU3D_TARGET_DEPTH)) return 0;
  int want_f16 = (target_flags & MB_GPU3D_TARGET_FLOAT16) != 0 ? 1 : 0;
  int has_depth = (target_flags & MB_GPU3D_TARGET_DEPTH) != 0 ? 1 : 0;
  int samples = (target_flags & MB_GPU3D_TARGET_MSAA_4X) ? 4 : 1;
  int mips = ((target_flags & MB_GPU3D_TARGET_MIPMAPS) != 0 && (phys_w > 1 || phys_h > 1)) ? 1 : 0;
  int gpu_fmt = depth_only ? MB_GPU3D_FMT_NONE : want_f16 ? MB_GPU3D_FMT_RGBA16_FLOAT : MB_GPU3D_FMT_BGRA8_UNORM;
  int depth_fmt = depth_only ? MB_GPU3D_FMT_DEPTH32_FLOAT
                             : (has_depth ? MB_GPU3D_FMT_DEPTH24_STENCIL8 : MB_GPU3D_FMT_NONE);
  int waits = mb_gpu3d_exec_pass_waits_ex(&win_gpu3d_exec, pass_bytes, pass_len, phys_w, phys_h, depth_fmt, samples,
                                          depth_only, MB_LAYER_TEX + target_layer_id, win_gpu3d_lookup_tex, NULL);
  if (waits) {
    if (waits > 0) win_gpu3d_last_err = MB_GPU3D_ERR_WAITS;
    return 0;
  }

  // Check if an existing layer texture matches; never hold `MBWinLayer *` across alloc/loss.
  ID3D11Texture2D *dst = NULL;
  ID3D11RenderTargetView *new_rt = NULL;
  ID3D11ShaderResourceView *dst_srv = NULL;
  int allocated_new = 0;
  mb_gpu3d_host_texture target_htex;
  memset(&target_htex, 0, sizeof(target_htex));
  target_htex.struct_size = (uint32_t)sizeof(target_htex);
  target_htex.w = phys_w;
  target_htex.h = phys_h;
  target_htex.fmt = gpu_fmt;
  target_htex.levels = 1;
  if (!depth_only) {
    for (int i = 0; i < win_layers_n; i++) {
      if (win_layers[i].id == target_layer_id) {
        if (win_layers[i].t && win_layers[i].pw == phys_w && win_layers[i].ph == phys_h &&
            win_layers[i].is_f16 == want_f16 && win_layers[i].mipmaps == mips) {
          dst = win_layers[i].t;
          dst_srv = win_layers[i].srv;
        }
        break;
      }
    }
    if (!dst) {
      if (!win_layer_alloc_3d(phys_w, phys_h, want_f16, mips, &dst, &new_rt, &dst_srv)) return 0;
      allocated_new = 1;
    }

    D3D11_TEXTURE2D_DESC td = {};
    dst->GetDesc(&td);
    target_htex.texture = (void *)dst;
    target_htex.levels = (int)td.MipLevels;
  }

  LARGE_INTEGER qf = {}, q0 = {}, q1 = {};
  QueryPerformanceFrequency(&qf);
  QueryPerformanceCounter(&q0);
  int qslot = gpu3d_q_begin();

  int ok = mb_gpu3d_exec_pass(&win_gpu3d_exec, target_layer_id, &target_htex, allocated_new, depth_fmt, samples,
                              pass_bytes, pass_len, win_gpu3d_lookup_tex, NULL, (void *)ctx);

  int sim_lost = 0;
#ifdef MB_NO_MOONBIT_H
  sim_lost = win_gpu3d_test_fail_device_lost;
  win_gpu3d_test_fail_device_lost = 0;
#endif
  HRESULT removed_hr = (!ok && dev) ? dev->GetDeviceRemovedReason() : S_OK;
  if (sim_lost || is_device_lost_hr(removed_hr)) {
    // Hard rule: on device loss, drop any uncommitted local texture, handle loss, and return 0
    // immediately without touching `win_layers`, `win_gpu3d_exec`, old `ctx`, or `GenerateMips`.
    if (allocated_new) {
      if (dst_srv) dst_srv->Release();
      if (new_rt) new_rt->Release();
      if (dst) dst->Release();
    }
    win_handle_device_lost();
    win_gpu3d_last_err = MB_GPU3D_ERR_LOST;
    return 0;
  }

  if (ok && mips && dst_srv) {
    ctx->GenerateMips(dst_srv);
  }
  gpu3d_q_end(qslot);
  QueryPerformanceCounter(&q1);
  if (qf.QuadPart > 0) {
    win_gpu3d_last_cpu_ms = (double)(q1.QuadPart - q0.QuadPart) * 1000.0 / (double)qf.QuadPart;
  }

  if (!ok) {
    if (allocated_new) {
      win_layer_tex_dropped(target_layer_id);
      if (dst_srv) dst_srv->Release();
      if (new_rt) new_rt->Release();
      if (dst) dst->Release();
    }
    return 0;
  }

  if (depth_only) {
    for (int i = 0; i < win_layers_n; i++) {
      if (win_layers[i].id != target_layer_id) continue;
      if (ctx) {
        ID3D11ShaderResourceView *none = NULL;
        ctx->PSSetShaderResources(1, 1, &none);
      }
      if (win_layers[i].srv) win_layers[i].srv->Release();
      if (win_layers[i].rt) win_layers[i].rt->Release();
      if (win_layers[i].t) win_layers[i].t->Release();
      win_layers[i] = win_layers[--win_layers_n];
      win_d3d_passes_slots_invalidate_layer(&d3d_passes, target_layer_id);
      for (int k = 0; k < MB_WINS; k++) render_win_invalidate_layer(&render_wins[k]);
      off_ok = 0;
      break;
    }
  } else {
    if (allocated_new) {
      if (!win_layer_commit_3d(target_layer_id, phys_w, phys_h, want_f16, mips, dst, new_rt, dst_srv)) {
        win_layer_tex_dropped(target_layer_id);
        if (dst_srv) dst_srv->Release();
        if (new_rt) new_rt->Release();
        if (dst) dst->Release();
        return 0;
      }
    }
    win_d3d_passes_slots_invalidate_layer(&d3d_passes, target_layer_id);
    for (int k = 0; k < MB_WINS; k++) render_win_invalidate_layer(&render_wins[k]);
    off_ok = 0;
  }
  win_gpu3d_last_err = MB_GPU3D_ERR_NONE;
  return 1;
}

void mb_host_gpu3d_reset(void) {
  win_gpu3d_teardown();
}

int32_t mb_host_gpu3d_last_error(void) { return win_gpu3d_last_err; }
int32_t mb_host_gpu3d_take_failures(int32_t *out_pairs, int32_t max_pairs) {
  (void)out_pairs;
  (void)max_pairs;
  return 0;
}

uint64_t mb_host_gpu3d_rt_mem_bytes(void) {
  return mb_gpu3d_exec_rt_mem_bytes(&win_gpu3d_exec);
}

void mb_host_gpu3d_live_counts(int32_t *out5) {
  if (!out5) return;
  mb_gpu3d_live_counts c = mb_gpu3d_exec_live_counts(&win_gpu3d_exec);
  out5[0] = c.buffers;
  out5[1] = c.samplers;
  out5[2] = c.pipelines;
  out5[3] = c.rts;
  out5[4] = c.texs;
}

void mb_host_gpu3d_set_timing(int32_t on) {
  win_gpu3d_timing_on = on ? 1 : 0;
  if (!win_gpu3d_timing_on) win_gpu3d_last_gpu_ms = 0.0;
}

void mb_host_gpu3d_last_timing(double *out2) {
  if (!out2) return;
  gpu3d_q_poll();
  out2[0] = win_gpu3d_last_cpu_ms;
  out2[1] = win_gpu3d_last_gpu_ms;
}

#ifdef MB_NO_MOONBIT_H
// Test & benchmark helpers for `win_gpu3d_test.cpp`.
void mb_test_win_gpu3d_fail_next_pass_device_lost(void) {
  win_gpu3d_test_fail_device_lost = 1;
}

int32_t mb_test_win_gpu3d_queries_created(void) {
  return gpu3d_q_ok ? 1 : 0;
}

int32_t mb_test_win_gpu3d_adapter_info(char *buf, int32_t cap, int32_t *is_sw_out) {
  int sw = dev ? win_device_is_software(dev) : 1;
  if (is_sw_out) *is_sw_out = sw ? 1 : 0;
  if (!buf || cap <= 0 || !dev) return 0;
  char name[256] = "?";
  DXGI_ADAPTER_DESC desc = {};
  IDXGIDevice *xd = NULL;
  if (SUCCEEDED(dev->QueryInterface(__uuidof(IDXGIDevice), (void **)&xd)) && xd) {
    IDXGIAdapter *ad = NULL;
    if (SUCCEEDED(xd->GetAdapter(&ad)) && ad) {
      if (SUCCEEDED(ad->GetDesc(&desc))) {
        WideCharToMultiByte(CP_UTF8, 0, desc.Description, -1, name, (int)sizeof name, NULL, NULL);
      }
      ad->Release();
    }
    xd->Release();
  }
  D3D_FEATURE_LEVEL fl = dev->GetFeatureLevel();
  const char *fl_str = fl == D3D_FEATURE_LEVEL_11_1   ? "11_1"
                       : fl == D3D_FEATURE_LEVEL_11_0 ? "11_0"
                       : fl == D3D_FEATURE_LEVEL_10_1 ? "10_1"
                       : fl == D3D_FEATURE_LEVEL_10_0 ? "10_0"
                                                      : "other";
  snprintf(buf, (size_t)cap, "adapter \"%s\" vendor=0x%04x device=0x%04x driver=%s fl=%s", name,
           (unsigned)desc.VendorId, (unsigned)desc.DeviceId, sw ? "software" : "hardware", fl_str);
  return 1;
}

// Read back a single mip level of a layer texture (used by win_gpu3d_test to verify GenerateMips).
int32_t mb_test_win_layer_read_mip_rgba(int32_t id, int32_t mip, uint8_t *out, int32_t max_len) {
  if (!dev || !ctx || id <= 0 || mip < 0 || !out || max_len <= 0) return 0;
  MBWinLayer *L = NULL;
  for (int i = 0; i < win_layers_n; i++) {
    if (win_layers[i].id == id) {
      L = &win_layers[i];
      break;
    }
  }
  if (!L || !L->t) return 0;
  D3D11_TEXTURE2D_DESC td = {};
  L->t->GetDesc(&td);
  if ((UINT)mip >= td.MipLevels) return 0;
  UINT mw = td.Width >> mip;
  UINT mh = td.Height >> mip;
  if (mw < 1) mw = 1;
  if (mh < 1) mh = 1;
  int bpp = (td.Format == DXGI_FORMAT_R16G16B16A16_FLOAT) ? 8 : 4;
  int32_t need = (int32_t)(mw * mh * (UINT)bpp);
  if (max_len < need) return 0;
  D3D11_TEXTURE2D_DESC sd = {};
  sd.Width = mw;
  sd.Height = mh;
  sd.MipLevels = 1;
  sd.ArraySize = 1;
  sd.Format = td.Format;
  sd.SampleDesc.Count = 1;
  sd.Usage = D3D11_USAGE_STAGING;
  sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
  ID3D11Texture2D *stg = NULL;
  if (FAILED(dev->CreateTexture2D(&sd, NULL, &stg)) || !stg) return 0;
  ctx->CopySubresourceRegion(stg, 0, 0, 0, 0, L->t, (UINT)mip, NULL);
  D3D11_MAPPED_SUBRESOURCE mr = {};
  if (FAILED(ctx->Map(stg, 0, D3D11_MAP_READ, 0, &mr))) {
    stg->Release();
    return 0;
  }
  const uint8_t *src = (const uint8_t *)mr.pData;
  for (UINT y = 0; y < mh; y++) {
    const uint8_t *row = src + y * mr.RowPitch;
    uint8_t *dst_row = out + y * mw * (UINT)bpp;
    if (td.Format == DXGI_FORMAT_B8G8R8A8_UNORM) {
      for (UINT x = 0; x < mw; x++) {
        dst_row[x * 4 + 0] = row[x * 4 + 2];
        dst_row[x * 4 + 1] = row[x * 4 + 1];
        dst_row[x * 4 + 2] = row[x * 4 + 0];
        dst_row[x * 4 + 3] = row[x * 4 + 3];
      }
    } else {
      memcpy(dst_row, row, mw * (UINT)bpp);
    }
  }
  ctx->Unmap(stg, 0);
  stg->Release();
  return need;
}
#endif
}
