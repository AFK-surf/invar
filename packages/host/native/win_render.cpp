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
#include "frame_snap_ids.h"
#include "win_flight.h"
#ifdef MB_NO_MOONBIT_H
extern "C" size_t invar_test_array_length(const void *p);
#ifndef Moonbit_array_length
#define Moonbit_array_length(x) invar_test_array_length(x)
#endif
#endif
#include "corner_sl.h"
#include "contained.h"
#include "bands.h"
// the groups of instances the host keeps, drawn out as a frame is taken (submit)
#include "groups.h"
// Exposes only ud_inflate() in this TU (do not expect full ud_apply later in the same TU).
#define UD_INFLATE_ONLY
#include "update_delta.h"
#include "atlas_pages.h"
#include "win_embed_sched.h"
#include "win_shared_tex.h"
#include "gpu3d_exec.h"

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
static volatile LONG win_frames_dropped = 0;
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

static double cached_refresh_ms = 0.0;
static uint64_t cached_refresh_at_ms = 0;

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
  if (using_warp_fallback) warp_hw_probe_at_ms = 0;
  // (a display changed: a composition gone may be back)
  mb_render_chains_retry_now();
}

static int win_try_recover_hardware(void);

static double win_refresh_period_ms(void) {
  uint64_t now = GetTickCount64();
  if (cached_refresh_ms > 0.0 && now >= cached_refresh_at_ms && (now - cached_refresh_at_ms) < 5000) {
    return cached_refresh_ms;
  }
  double out = 16.67;
  DWM_TIMING_INFO ti = {};
  ti.cbSize = sizeof ti;
  LARGE_INTEGER freq = {};
  if (QueryPerformanceFrequency(&freq) && freq.QuadPart > 0 &&
      SUCCEEDED(DwmGetCompositionTimingInfo(NULL, &ti)) && ti.qpcRefreshPeriod > 0) {
    double ms = (double)ti.qpcRefreshPeriod * 1000.0 / (double)freq.QuadPart;
    if (ms >= 2.0 && ms <= 50.0) out = ms;
  }
  cached_refresh_ms = out;
  cached_refresh_at_ms = now;
  return out;
}

static void win_device_teardown(void);
static void (*capture_device_changed)(int);
static void win_handle_device_lost(void);
static int win_device_rebuild(void);
static int win_chain_try(void);
static double win_now_qpc_ms(void);
static void win_chain_wait_from(double now);
static int win_chain_back_try(void);
static ID3D11VertexShader *vs;
static ID3D11PixelShader *ps;
// a ground's flat middle (bands.h mb_pieces)
static ID3D11PixelShader *ps_flat;
// lossless fast path for axis-aligned solid/translucent rects (kind == 0)
static ID3D11PixelShader *rect_ps;
static ID3D11InputLayout *layout;
static ID3D11Buffer *ubuf;
static ID3D11ShaderResourceView *atlas_srv;
// what stands in a Texture2D slot nothing is bound to (an instance with no picture): 1 texel, clear
static ID3D11Texture2D *stand_tex;
static ID3D11ShaderResourceView *stand_srv;
static ID3D11SamplerState *sampler;
static ID3D11BlendState *blend, *blend_under, *blend_hole;
// the composition's device, the windows' (NULL: each swap chain is its window's own)
static IDCompositionDevice *dcomp;
// what makes a window's swap chain, kept for the windows of the run opened after the first (mb_render_open)
static IDXGIFactory2 *dxgi_factory;
static ID3D11RasterizerState *raster, *raster_cut;
// the swap chain is a flip model's (its Present1 takes the part that changed)
static int flip_chain;
// glass (packages/ui/src/glass.pion): its passes, their constants, the copies they work in (level j 1/2^j of the largest
// capture yet, the glass and the blur's margin round it, not of the target: a composer's strip, not the window; [4] a
// Gaussian's first half), the glass's own constants, the blurred copy in view
static ID3D11VertexShader *pvs;
static ID3D11PixelShader *pps, *edge_ps, *prog_ps, *ad_ps, *ad_peak_ps, *veil_ps, *under_ps;
static ID3D11Buffer *pbuf, *gbuf, *ad_cb, *veil_cb;
struct level { ID3D11Texture2D *t; ID3D11RenderTargetView *rt; ID3D11ShaderResourceView *srv; int w, h; };
static level lv[5];
static MBContained post_edge;
static int lv_w, lv_h;
#define MB_ADAPTIVE_MAX 16
#define MB_AD_PEAK_W 32
#define MB_AD_TAU 0.070
#define MB_AD_SETTLE_SEC 0.42
#define MB_AD_MATCH_DIST 64.0
struct MBAdSlot {
  int active;
  float cx, cy, hx, hy;
  int is_dark;
  int is_inverting;
  int through;
  float tint_a;
  double settle_left;
  uint64_t updated_serial;
  uint64_t seen_serial;
  uint64_t under_hash;
  int under_valid;
};
// A bare adaptive word's state over time (packages/ui glass.pion bare_text_who; fveil): its slot's texel in veil_tex,
// which side of grey its one ink is on eased (tau 90 ms) as what is behind it changes, not flipped.
#define MB_VEIL_MAX 32
#define MB_VEIL_TAU 0.09
#define MB_VEIL_SETTLE_SEC 0.5
struct MBVeilSlot {
  float who;
  int is_new;
  uint64_t seen_serial, updated_serial;
  double settle_left;
  float cx, cy, hx, hy;
};
struct GU { float map[4]; float uvc[4]; float gb[4]; float shape[8][4]; float rad[8][4]; float misc[4]; float ad_box[MB_ADAPTIVE_MAX][4]; float ad_meta[4]; };
static GU gu;
static ID3D11ShaderResourceView *gsrv;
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
struct RenderWin {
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
  level ad_tex[2];
  level ad_peak_tex;
  int ad_cur;
  MBAdSlot ad_slots[MB_ADAPTIVE_MAX];
  uint32_t ad_cur_mask;
  level veil_tex[2];
  int veil_cur;
  MBVeilSlot veil_slots[MB_VEIL_MAX];
  double ad_last_time;
  uint64_t ad_frame_serial;
  int ad_settling;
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
static inline void win_present_retry_reset(RenderWin *w) {
  if (!w) return;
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

// Two numbers in [-1, 1] as one uint, snorm16 each, the first in the low half (GLSL's packSnorm2x16).
static inline uint32_t win_pack_snorm2x16(float a, float b) {
  if (!(a >= -1.0f)) a = -1.0f; else if (a > 1.0f) a = 1.0f;
  if (!(b >= -1.0f)) b = -1.0f; else if (b > 1.0f) b = 1.0f;
  int16_t lo = (int16_t)lroundf(a * 32767.0f);
  int16_t hi = (int16_t)lroundf(b * 32767.0f);
  return ((uint32_t)(uint16_t)lo) | (((uint32_t)(uint16_t)hi) << 16);
}

// `n` instances as the GPU reads them, into `dst` (`src` the same or apart): vs_4_0 takes 16 inputs, so how smooth
// the corners of the first rounded rect (28-31) and of the second (48-51) are go as one uint4 in 28-31, a snorm16
// pair each (vmain's unpack_rs / unpack_ors); all else as it is. Zeros pack to zeros.
static void win_pack_insts(float *dst, const float *src, size_t n) {
  if (n == 0) return;
  if (dst != src) memcpy(dst, src, n * MB_INST * sizeof(float));
  for (size_t k = 0; k < n; k++) {
    float *d = dst + k * MB_INST;
    for (int j = 0; j < 4; j++) {
      uint32_t packed = win_pack_snorm2x16(d[28 + j], d[48 + j]);
      memcpy(&d[28 + j], &packed, sizeof(uint32_t));
    }
  }
}

static const char *shader_src =
    "// the kind of what this pixel shader draws, fixed (kind_ps); -1 any, as the instance says\n"
    "// (ALL_KINDS avoids `#if ONE_KIND < 0`, which d3dcompiler_47 evaluates as false for -1)\n"
    "#ifndef ONE_KIND\n"
    "#define ONE_KIND -1\n"
    "#define ALL_KINDS 1\n"
    "#else\n"
    "#define ALL_KINDS 0\n"
    "#endif\n"
    "#define MB_SINGLE_LIQUID (ONE_KIND == 13 || ONE_KIND == 14 || ONE_KIND == 15)\n"
    "#define MB_HAS_DROPLET (ALL_KINDS || ONE_KIND == 13 || ONE_KIND == 15)\n"
    "#define MB_HAS_TAIL (ALL_KINDS || ONE_KIND == 13)\n"
    "#define MB_HAS_CLEAR_LIQUID (ALL_KINDS || ONE_KIND == 6 || ONE_KIND == 13 || ONE_KIND == 15)\n"
    "#define MB_HAS_REG_LIQUID (ALL_KINDS || ONE_KIND == 6 || ONE_KIND == 13 || ONE_KIND == 14)\n"
    "// (inv_atlas: 1 over a page's side, atlas_side; a glyph on page p is p * atlas_side down past its place in it)\n"
    "// (text_tuning: 1 with Windows text tuning on, mb_render_set_win_text_tuning; 0 off)\n"
    "cbuffer U : register(b0) { float2 vp; float scale; float inv_atlas; float2 origin; float atlas_side; float text_tuning; float blur_layer; };\n"
    "// glass (packages/ui/src/glass.pion): where a point is in the blurred copy under it (uv = p * gmap.xy + gmap.zw, kept in guvc),\n"
    "// a liquid group's bounds, shapes, corners (x of each), how many\n"
    "cbuffer G : register(b1) { float4 gmap; float4 guvc; float4 ggb; float4 gshape[8]; float4 grad[8]; float4 gmisc; float4 gad_box[16]; float4 gad_meta; };\n"
    "Texture2DArray atlas : register(t0);\n"
    "Texture2D img : register(t1);\n"
    "Texture2D bd : register(t2);\n"
    "Texture2D ad_tex : register(t5);\n"
    "// the state of bare adaptive words over time (fveil), a texel a slot: -(slot + 1) in their p.z; the pass easing it\n"
    "// reads the one before (prev_veil) and its words' box, ink and step (VeilU)\n"
    "Texture2D veil_tex : register(t6);\n"
    "Texture2D prev_veil : register(t7);\n"
    "cbuffer VeilU : register(b2) { float4 vbox; float4 vink; float4 vparam; };\n"
    "SamplerState samp : register(s0);\n"
    "struct VIn { float4 rect : INST0; float4 p : INST1; float4 color : INST2; float4 c2 : INST3;\n"
    "  float4 clip : INST4; float4 pd : INST5; float4 rc : INST6; uint4 rs_ors : INST7; float4 rot : INST8;\n"
    "  float4 rr : INST9; float4 oclip : INST10; float4 orc : INST11; float4 fade : INST12; float4 fadex : INST13;\n"
    "  float4 rclip : INST14;\n"
    "  uint vid : SV_VertexID; };\n"
    "struct VOut { float4 pos : SV_Position; nointerpolation float4 rot : ROT;\n"
    "  nointerpolation float4 rect : INST0; nointerpolation float4 prm : INST1;\n"
    "  nointerpolation float4 color : INST2; nointerpolation float4 c2 : INST3;\n"
    "  nointerpolation float4 clip : INST4; nointerpolation float4 pd : INST5; nointerpolation float4 rc : INST6;\n"
    "  nointerpolation uint4 rs_ors : INST7; nointerpolation float4 rr : INST8;\n"
    "  nointerpolation float4 oclip : INST9; nointerpolation float4 orc : INST10;\n"
    "  float4 ramp : INST11; nointerpolation float4 fade_lengths : INST12; nointerpolation float4 rclip : INST13; };\n"
    "// how smooth the corners of its first (rs) and second (ors) rounded rects are, two snorm16 a uint (win_pack_insts)\n"
    "float4 unpack_rs(uint4 p) { return clamp((float4)(((int4)(p << 16)) >> 16) / 32767.0, -1.0, 1.0); }\n"
    "float4 unpack_ors(uint4 p) { return clamp((float4)(((int4)p) >> 16) / 32767.0, -1.0, 1.0); }\n"
    "float4 backdrop4(float2 p) {\n"
    "  return bd.SampleLevel(samp, clamp(p * gmap.xy + gmap.zw, guvc.xy, guvc.zw), 0);\n"
    "}\n"
    "float3 backdrop(float2 p) {\n"
    "  return backdrop4(p).rgb;\n"
    "}\n"
    "float luma(float3 c) { return dot(c, float3(0.2126, 0.7152, 0.0722)); }\n"
    "static float mb_ink_luma(float3 c) { return dot(c * c, float3(0.2126, 0.7152, 0.0722)); }\n"
    "// A gray glyph's linear cover blended in sRGB gives a dark ink more light taken away than its outline covers and a\n"
    "// light ink less light added, the more so the more of its pixels are partly covered: the fewer pixels a point.\n"
    "// Polarity-aware gamma: a dark ink's partial cover through 1 - (1 - c)^(1/g), a light ink's through c^(1/g), by\n"
    "// the ink's luma between them; 0 and 1 kept. With text tuning on, g gives the light back as macOS draws it at 2x (the\n"
    "// light a line of text adds or takes away, measured against Apple's own drawing): 1.45 at 1x (and below), less by a\n"
    "// scale, 1 (as is) from 2x. Off, as before: 1.8 at 1x, 1 by 1.25x.\n"
    "float3 mb_text_gamma(float3 c, float3 ink) {\n"
    "  c = saturate(c);\n"
    "  float inv_g = text_tuning >= 0.5 ? 1.0 / (1.0 + 0.45 * saturate(2.0 - scale))\n"
    "                                   : lerp(1.0 / 1.8, 1.0, smoothstep(1.0, 1.25, scale));\n"
    "  float3 ed = lerp(1.0 - pow(max(1.0 - c, 1e-6), inv_g), 1.0, step(1.0 - 1e-6, c));\n"
    "  float3 el = pow(max(c, 1e-6), inv_g) * step(1e-6, c);\n"
    "  return lerp(ed, el, luma(ink));\n"
    "}\n"
    "float mb_backdrop_luma_rect(float2 c, float2 h, float hole_y) {\n"
    "  float sum = 0.0;\n"
    "  float mx1 = -1.0, mx2 = -1.0;\n"
    "  float mn1 = 2.0, mn2 = 2.0;\n"
    "  [unroll] for (int iy = -1; iy <= 1; iy++) {\n"
    "    float py = c.y + float(iy) * (h.y * 0.60);\n"
    "    [unroll] for (int ix = -2; ix <= 2; ix++) {\n"
    "      float px = c.x + float(ix) * (h.x * 0.38);\n"
    "      float4 smp = backdrop4(float2(px, py));\n"
    "      float a = (gmisc.y > 0.5) ? saturate(smp.a) : 1.0;\n"
    "      float y = mb_ink_luma(saturate(smp.rgb + (1.0 - a) * hole_y));\n"
    "      sum += y;\n"
    "      if (y > mx1) { mx2 = mx1; mx1 = y; } else if (y > mx2) { mx2 = y; }\n"
    "      if (y < mn1) { mn2 = mn1; mn1 = y; } else if (y < mn2) { mn2 = y; }\n"
    "    }\n"
    "  }\n"
    "  return (sum - mx1 - mx2 - mn1 - mn2) / 11.0;\n"
    "}\n"
    "float mb_unpack16(float2 rg) {\n"
    "  float hi = floor(saturate(rg.x) * 255.0 + 0.5);\n"
    "  float lo = floor(saturate(rg.y) * 255.0 + 0.5);\n"
    "  return (hi * 256.0 + lo) / 65535.0;\n"
    "}\n"
    "float2 ad_sample(float2 ac, float fallback_r, bool is_dark_glass, float tint_a) {\n"
    "  int ad_n = int(gad_meta.x + 0.5);\n"
    "  [branch] if (ad_n > 0) {\n"
    "    int best = -1;\n"
    "    float best_d = 1e9;\n"
    "    float4 best_px = float4(0.0, 0.0, 0.0, 0.0);\n"
    "    [loop] for (int i = 0; i < 16; i++) {\n"
    "      if (i >= ad_n) break;\n"
    "      float d = length(ac - gad_box[i].xy);\n"
    "      if (d <= 2.0 && d < best_d) {\n"
    "        float4 px = ad_tex.Load(int3(i, 0, 0));\n"
    "        int code = int(floor(saturate(px.b) * 255.0 + 0.5));\n"
    "        bool slot_dark = (code >= 48 && code <= 95);\n"
    "        if (slot_dark != is_dark_glass) continue;\n"
    "        best = i; best_d = d; best_px = px;\n"
    "      }\n"
    "    }\n"
    "    if (best < 0) {\n"
    "      best_d = 1e9;\n"
    "      [loop] for (int i = 0; i < 16; i++) {\n"
    "        if (i >= ad_n) break;\n"
    "        float2 diff = abs(ac - gad_box[i].xy);\n"
    "        if (diff.x <= gad_box[i].z + 2.0 && diff.y <= gad_box[i].w + 2.0) {\n"
    "          float d = length(diff);\n"
    "          if (d < best_d) {\n"
    "            float4 px = ad_tex.Load(int3(i, 0, 0));\n"
    "            int code = int(floor(saturate(px.b) * 255.0 + 0.5));\n"
    "            bool slot_dark = (code >= 48 && code <= 95);\n"
    "            if (slot_dark != is_dark_glass) continue;\n"
    "            best = i; best_d = d; best_px = px;\n"
    "          }\n"
    "        }\n"
    "      }\n"
    "    }\n"
    "    if (best >= 0) {\n"
    "      return float2(mb_unpack16(best_px.rg), 1.0);\n"
    "    }\n"
    "  }\n"
    "  float bgL = mb_backdrop_luma_rect(ac, float2(max(fallback_r, 1.0), max(fallback_r, 1.0)), is_dark_glass ? 0.0 : 1.0);\n"
    "  float baseDens = lerp(0.404, tint_a, smoothstep(0.405, 0.46, tint_a));\n"
    "  float extra = saturate((baseDens - 0.404) / (1.0 - 0.404));\n"
    "  if (is_dark_glass) return float2(smoothstep(0.08, 0.42, bgL) * (1.0 - extra), 0.0);\n"
    "  float c_eq = lerp(sqrt(max(bgL, 0.0)), 0.992, pow(extra, 1.35));\n"
    "  float effBgL = c_eq * c_eq;\n"
    "  return float2((1.0 - smoothstep(0.06, 0.34, effBgL)) * (1.0 - extra), 0.0);\n"
    "}\n"
    "float4 ad_sample_ink(float2 ac, float2 self_c, float fallback_r, bool prefer_dark) {\n"
    "  int ad_n = int(gad_meta.x + 0.5);\n"
    "  int ad_cur = int(gad_meta.y + 0.5);\n"
    "  [branch] if (ad_n > 0) {\n"
    "    int best = -1, best_score = -1;\n"
    "    float best_d = 1e9;\n"
    "    float4 best_px = float4(0.0, 0.0, 0.0, 0.0);\n"
    "    [loop] for (int i = 0; i < 16; i++) {\n"
    "      if (i >= ad_n) break;\n"
    "      float4 box = gad_box[i];\n"
    "      float d = length(ac - box.xy);\n"
    "      if (d <= 2.0) {\n"
    "        float4 px = ad_tex.Load(int3(i, 0, 0));\n"
    "        int code = int(floor(saturate(px.b) * 255.0 + 0.5));\n"
    "        bool slot_dark = (code >= 48 && code <= 95);\n"
    "        bool in_strict = (abs(self_c.x - box.x) <= box.z && abs(self_c.y - box.y) <= box.w);\n"
    "        bool in_box = (abs(self_c.x - box.x) <= box.z + 2.0 && abs(self_c.y - box.y) <= box.w + 2.0);\n"
    "        bool in_cur = ((ad_cur & (1 << i)) != 0);\n"
    "        int score = (in_strict ? 8 : (in_box ? 4 : 0)) + (in_cur ? 2 : 0) + (slot_dark == prefer_dark ? 1 : 0);\n"
    "        if (score > best_score || (score == best_score && d < best_d)) {\n"
    "          best = i; best_score = score; best_d = d; best_px = px;\n"
    "        }\n"
    "      }\n"
    "    }\n"
    "    if (best < 0) {\n"
    "      best_score = -1;\n"
    "      best_d = 1e9;\n"
    "      [loop] for (int i = 0; i < 16; i++) {\n"
    "        if (i >= ad_n) break;\n"
    "        float4 box = gad_box[i];\n"
    "        float2 diff = abs(ac - box.xy);\n"
    "        if (diff.x <= box.z + 2.0 && diff.y <= box.w + 2.0) {\n"
    "          float d = length(diff);\n"
    "          float4 px = ad_tex.Load(int3(i, 0, 0));\n"
    "          int code = int(floor(saturate(px.b) * 255.0 + 0.5));\n"
    "          bool slot_dark = (code >= 48 && code <= 95);\n"
    "          bool in_strict = (abs(self_c.x - box.x) <= box.z && abs(self_c.y - box.y) <= box.w);\n"
    "          bool in_box = (abs(self_c.x - box.x) <= box.z + 2.0 && abs(self_c.y - box.y) <= box.w + 2.0);\n"
    "          bool in_cur = ((ad_cur & (1 << i)) != 0);\n"
    "          int score = (in_strict ? 8 : (in_box ? 4 : 0)) + (in_cur ? 2 : 0) + (slot_dark == prefer_dark ? 1 : 0);\n"
    "          if (score > best_score || (score == best_score && d < best_d)) {\n"
    "            best = i; best_score = score; best_d = d; best_px = px;\n"
    "          }\n"
    "        }\n"
    "      }\n"
    "    }\n"
    "    if (best >= 0) {\n"
    "      return float4(mb_unpack16(best_px.rg), best_px.a, best_px.b, 1.0);\n"
    "    }\n"
    "  }\n"
    "  float bgL = mb_backdrop_luma_rect(ac, float2(max(fallback_r, 1.0), max(fallback_r, 1.0)), prefer_dark ? 0.0 : 1.0);\n"
    "  float fbLatch = prefer_dark ? (64.0 / 255.0) : 0.0;\n"
    "  return float4(1.0 - smoothstep(0.06, 0.34, bgL), bgL, fbLatch, 0.0);\n"
    "}\n"
    "float3 mb_adaptive_ink_at(float3 rgb, float2 ac, float fallback_r, float4 rect) {\n"
    "  float ch = max(max(rgb.r, rgb.g), rgb.b) - min(min(rgb.r, rgb.g), rgb.b);\n"
    "  float origL = luma(rgb);\n"
    "  if (ch > 0.08) return rgb;\n"
    "  float4 cap = ad_sample_ink(ac, rect.xy + rect.zw * 0.5, fallback_r, origL >= 0.5);\n"
    "  float capsuleDarkT = cap.x;\n"
    "  float capsuleBgL = cap.y;\n"
    "  float capsuleLatch = cap.z;\n"
    "  if (origL >= 0.5) {\n"
    "    if (cap.w < 0.5) return rgb;\n"
    "    int code = int(floor(saturate(capsuleLatch) * 255.0 + 0.5));\n"
    "    if (code < 48 || code > 95) return rgb;\n"
    "    float liftW = smoothstep(0.03, 0.08, capsuleBgL);\n"
    "    return lerp(rgb, max(rgb, float3(0.95, 0.95, 0.95)), liftW);\n"
    "  }\n"
    "  int code = int(floor(saturate(capsuleLatch) * 255.0 + 0.5));\n"
    "  if (code >= 160) {\n"
    "    float inkT = smoothstep(0.0, 1.0, capsuleDarkT);\n"
    "    float lightL = clamp(1.06 - origL, 0.68, 0.98);\n"
    "    return lerp(rgb, float3(lightL, lightL, lightL), inkT);\n"
    "  }\n"
    "  if (origL > 0.16) {\n"
    "    float darkT = smoothstep(0.0, 1.0, capsuleDarkT);\n"
    "    return lerp(rgb, min(rgb, float3(0.20, 0.20, 0.20)), darkT);\n"
    "  }\n"
    "  return rgb;\n"
    "}\n"
    "float mb_srgb_to_lin(float c) {\n"
    "  return c <= 0.04045 ? (c / 12.92) : pow(max((c + 0.055) / 1.055, 0.0), 2.4);\n"
    "}\n"
    "float mb_wcag_luma(float3 c) {\n"
    "  return 0.2126 * mb_srgb_to_lin(c.r) + 0.7152 * mb_srgb_to_lin(c.g) + 0.0722 * mb_srgb_to_lin(c.b);\n"
    "}\n"
    "// (the trimmed mean of what is behind box c ± h, and the least and most of it, each but the one most apart)\n"
    "float3 mb_backdrop_wcag_range(float2 c, float2 h) {\n"
    "  float sum = 0.0;\n"
    "  float mx1 = -1.0, mx2 = -1.0;\n"
    "  float mn1 = 2.0, mn2 = 2.0;\n"
    "  [unroll] for (int iy = -1; iy <= 1; iy++) {\n"
    "    float py = c.y + float(iy) * (h.y * 0.60);\n"
    "    [unroll] for (int ix = -2; ix <= 2; ix++) {\n"
    "      float px = c.x + float(ix) * (h.x * 0.38);\n"
    "      float y = mb_wcag_luma(backdrop(float2(px, py)));\n"
    "      sum += y;\n"
    "      if (y > mx1) { mx2 = mx1; mx1 = y; } else if (y > mx2) { mx2 = y; }\n"
    "      if (y < mn1) { mn2 = mn1; mn1 = y; } else if (y < mn2) { mn2 = y; }\n"
    "    }\n"
    "  }\n"
    "  return float3((sum - mx1 - mx2 - mn1 - mn2) / 11.0, mn2, mx2);\n"
    "}\n"
    "float mb_backdrop_wcag_luma_rect(float2 c, float2 h) {\n"
    "  return mb_backdrop_wcag_range(c, h).x;\n"
    "}\n"
    "float mb_lin_to_srgb(float y) {\n"
    "  y = clamp(y, 0.0, 1.0);\n"
    "  return y <= 0.0031308 ? (12.92 * y) : (1.055 * pow(max(y, 0.0), 1.0 / 2.4) - 0.055);\n"
    "}\n"
    "float2 mb_bare_half(float v) {\n"
    "  float w = floor(v / 4096.0);\n"
    "  return float2(w, v - w * 4096.0);\n"
    "}\n"
    "float3 mb_bare_ink_for(float3 rgb, float Lbg) {\n"
    "  float ch = max(max(rgb.r, rgb.g), rgb.b) - min(min(rgb.r, rgb.g), rgb.b);\n"
    "  if (ch > 0.08) return rgb;\n"
    "  float origL = luma(rgb);\n"
    "  float origY = mb_wcag_luma(rgb);\n"
    "  float target = 4.65;\n"
    "  float out_c;\n"
    "  if (Lbg >= 0.1792) {\n"
    "    float pref = origL < 0.5 ? origL : clamp(1.0 - origL, 0.02, 0.45);\n"
    "    float y_pref = origL < 0.5 ? origY : mb_srgb_to_lin(pref);\n"
    "    float y_max = max(0.0, (Lbg + 0.05) / target - 0.05);\n"
    "    if (origL < 0.5 && origY <= y_max) return rgb;\n"
    "    out_c = mb_lin_to_srgb(min(y_pref, y_max));\n"
    "  } else {\n"
    "    float pref = origL >= 0.5 ? origL : clamp(1.06 - origL, 0.55, 0.98);\n"
    "    float y_pref = origL >= 0.5 ? origY : mb_srgb_to_lin(pref);\n"
    "    float y_min = min(1.0, target * (Lbg + 0.05) - 0.05);\n"
    "    if (origL >= 0.5 && origY >= y_min) return rgb;\n"
    "    out_c = mb_lin_to_srgb(max(y_pref, y_min));\n"
    "  }\n"
    "  return float3(out_c, out_c, out_c);\n"
    "}\n"
    "// (the ink bare words of ink rgb take over r, what is behind them: one ink by the trimmed mean r.x)\n"
    "float3 mb_bare_ink_pick(float3 rgb, float3 r) {\n"
    "  return mb_bare_ink_for(rgb, r.x);\n"
    "}\n"
    "float3 mb_bare_adaptive_ink_at(float3 rgb, float2 ac, float2 h) {\n"
    "  return mb_bare_ink_pick(rgb, mb_backdrop_wcag_range(ac, max(h, float2(1.0, 1.0))));\n"
    "}\n"
    "// (what bare words of ink rgb in box ac ± hh want of their state: how far short of 4.5:1 the worst of what is\n"
    "// behind them leaves them, from none there to all of it at 2:1; which side of grey they are, 1 dark)\n"
    "float2 mb_bare_want(float3 rgb, float2 ac, float2 hh) {\n"
    "  float3 r = mb_backdrop_wcag_range(ac, hh);\n"
    "  float3 ink = mb_bare_ink_pick(rgb, r);\n"
    "  float yi = mb_wcag_luma(ink);\n"
    "  float cr = yi < r.x ? (r.y + 0.05) / (yi + 0.05) : (yi + 0.05) / (r.z + 0.05);\n"
    "  return float2(1.0 - smoothstep(2.0, 4.5, cr), luma(ink) < 0.5 ? 1.0 : 0.0);\n"
    "}\n"
    "// (bare words' ink, their box ac ± h: between their ink on the light side of grey and on the dark side as their state\n"
    "// says (st.g, eased over time: fveil), or picked now where they have none)\n"
    "float3 mb_bare_ink_held(float3 rgb, float2 ac, float2 h, float4 st) {\n"
    "  if (st.a < 0.5) return mb_bare_adaptive_ink_at(rgb, ac, h);\n"
    "  float bg = mb_backdrop_wcag_luma_rect(ac, max(h, float2(1.0, 1.0)));\n"
    "  return lerp(mb_bare_ink_for(rgb, min(bg, 0.1791)), mb_bare_ink_for(rgb, max(bg, 0.1792)), st.g);\n"
    "}\n"
    "// (the state of bare words whose slot the host put in p.z, as -(slot + 1); none: a = 0)\n"
    "float4 mb_bare_state(float pz) {\n"
    "  return pz < 0.0 ? veil_tex.Load(int3((int)(-pz + 0.5) - 1, 0, 0)) : float4(0.0, 0.0, 0.0, 0.0);\n"
    "}\n"
    "// A point c in pixels at scale s, quantized to a 64th of one (damage scroll_shift.pion shift_q64): moved whole pixels,\n"
    "// it moves by exactly those, however c rounded in Float32, so a pixel is cut, covered and sampled the same. Left c * s\n"
    "// where 64ths of it would leave Float32's whole numbers (past 200000 px) or s is out of reason (no clip's 1e9 bounds).\n"
    "float mb_qpx(float c, float s) {\n"
    "  float p = c * s;\n"
    "  if (!(s >= 1.0e-3 && s <= 1.0e4 && abs(p) <= 200000.0)) return p;\n"
    "  return floor(p * 64.0 + 0.5) / 64.0;\n"
    "}\n"
    "float4 mb_qpx4(float4 c, float s) { return float4(mb_qpx(c.x, s), mb_qpx(c.y, s), mb_qpx(c.z, s), mb_qpx(c.w, s)); }\n"
    "VOut vmain(VIn I) {\n"
    "  uint vid = I.vid;\n"
    "  float2 corner = float2((vid == 1 || vid == 4 || vid == 5) ? 1.0 : 0.0,\n"
    "                         (vid == 2 || vid == 3 || vid == 5) ? 1.0 : 0.0);\n"
    "  int kind = int(I.p.y + 0.5);\n"
    "  bool merged_liquid = kind == 6 && I.pd.w > 0.0;\n"
    "  bool tail_05 = (kind == 0 || kind == 5) && I.pd.w < -0.5 && I.pd.y == 0.0 && I.pd.z == 0.0;\n"
    "  float grow = kind == 2 ? (I.p.w * 3.0 + (I.pd.x <= -2.5 ? 14.0 : 2.0)) : (kind == 6 && I.pd.w <= 0.0) ? ((I.pd.w <= -2.5) ? 14.0 : ((I.pd.w < -0.5) ? 9.0 : 2.0)) : (tail_05 ? ((I.pd.w <= -2.5) ? 14.0 : 9.0) : ((kind == 0 || kind == 4 || kind == 5 || kind == 8 || kind == 9 || kind == 16) ? 1.0 : 0.0));\n"
    "  float2 pos = I.rect.xy - grow + corner * (I.rect.zw + 2.0 * grow);\n"
    "  if (merged_liquid) pos = lerp(ggb.xy, ggb.zw, corner);\n"
    "  // turned (scene.pion 32-35): drawn turned about its point, everything of how in its own place (o.p), its clip\n"
    "  // there too or (35: one from outside what turned) where it is drawn (o.cp)\n"
    "  float2 at = pos;\n"
    "  // Without rotation, carry the rounded pixel origin in the unused pivot (a 64th of a pixel, mb_qpx). The stage\n"
    "  // boundary prevents FMA.\n"
    "  float4 vrot = float4(0.0, 0.0, kind != 17 && !merged_liquid ? float2(mb_qpx(I.rect.x, scale), mb_qpx(I.rect.y, scale)) : I.rect.xy * scale);\n"
    "  float pw = 1.0;\n"
    "  float2 pq = float2(0.0, 0.0);\n"
    "  if (kind == 17) {\n"
    "    at = (vid == 0u) ? I.rot.xy : ((vid == 1u || vid == 4u) ? I.rot.zw : ((vid == 2u || vid == 3u) ? I.rr.xy : I.rr.zw));\n"
    "    pw = max((vid == 0u) ? I.fade.x : ((vid == 1u || vid == 4u) ? I.fade.y : ((vid == 2u || vid == 3u) ? I.fade.z : I.fade.w)), 1e-4);\n"
    "    float lpad = max(I.pd.y, 0.0);\n"
    "    pq = float2(-lpad, -lpad) + corner * (I.p.zw + 2.0 * lpad);\n"
    "  } else if (I.rot.x != 0.0) {\n"
    "    float c = cos(I.rot.x), s = sin(I.rot.x);\n"
    "    float2 d = pos - I.rot.yz;\n"
    "    at = I.rot.yz + float2(c * d.x - s * d.y, s * d.x + c * d.y);\n"
    "    float k = I.rot.w > 0.5 ? 2.0 : 1.0;\n"
    "    vrot = float4(c * k, s * k, I.rot.yz);\n"
    "  }\n"
    "  float4 col = I.color;\n"
    "  float4 prm_out = I.p;\n"
    "  float4 pd_out = I.pd;\n"
    "  [branch] if (vid == 0u || vid == 3u) {\n"
    "    [branch] if (kind == 7) {\n"
    "      // inked by how light what is under its glass is, looked at round the glass's middle and locally\n"
    "      // (bare, slot 23 below 0: one ink for the whole text, from its own box, held over time as its state says)\n"
    "      col.rgb = I.pd.w < 0.0 ? mb_bare_ink_held(col.rgb, I.pd.yz, mb_bare_half(-I.pd.w), mb_bare_state(I.p.z))\n"
    "                             : mb_adaptive_ink_at(col.rgb, I.pd.yz, I.pd.w * 0.5, I.rect);\n"
    "    } else if (kind == 10 || kind == 11 || kind == 18) {\n"
    "      // (bare: inked by what is behind the line's or the shape's own middle (a shape's offset in p.zw), one ink for all of it)\n"
    "      [branch] if (I.pd.w > 0.0) col.rgb = mb_adaptive_ink_at(col.rgb, I.pd.yz, I.pd.w * 0.5, I.rect);\n"
    "      else if (I.pd.w < 0.0) col.rgb = mb_bare_adaptive_ink_at(col.rgb, I.rect.xy + I.rect.zw * 0.5 + ((kind == 11 || kind == 18) ? I.p.zw : float2(0.0, 0.0)), float2(max(-I.pd.w * 0.5, 1.0), max(-I.pd.w * 0.5, 1.0)));\n"
    "    } else if (kind == 0 && I.pd.w < 0.0 && !tail_05) {\n"
    "      float ch = max(max(col.r, col.g), col.b) - min(min(col.r, col.g), col.b);\n"
    "      float4 cap = ad_sample_ink(I.pd.yz, I.rect.xy + I.rect.zw * 0.5, -I.pd.w * 0.5, false);\n"
    "      int code = int(floor(saturate(cap.z) * 255.0 + 0.5));\n"
    "      float darkT = (code >= 160) ? cap.x : 0.0;\n"
    "      if (ch <= 0.08 && luma(col.rgb) < 0.5) {\n"
    "        col.rgb = lerp(col.rgb, float3(1.0, 1.0, 1.0), darkT);\n"
    "        col.a = lerp(col.a, (col.a >= 0.75) ? col.a : min(col.a * 1.45, 0.28), darkT);\n"
    "      } else if (ch > 0.08 && luma(col.rgb) < 0.35) {\n"
    "        col.rgb = lerp(col.rgb, min(col.rgb * 1.65 + float3(0.28, 0.20, 0.18), float3(1.0, 1.0, 1.0)), darkT);\n"
    "        col.a = lerp(col.a, (col.a >= 0.75) ? col.a : min(col.a * 1.45, 0.36), darkT);\n"
    "      }\n"
    "    } else if (kind == 6 && I.c2.z < -0.5) {\n"
    "      if (smoothstep(0.105, 0.305, col.a) > 0.0) {\n"
    "        bool is_dark_v = (luma(col.rgb) < 0.35);\n"
    "        float2 ac = merged_liquid ? ((ggb.xy + ggb.zw) * 0.5) : (I.rect.xy + I.rect.zw * 0.5);\n"
    "        float ar = (merged_liquid ? max(min(ggb.z - ggb.x, ggb.w - ggb.y) * 0.5, 1.0) : max(min(I.rect.z, I.rect.w) * 0.5, 1.0)) * 0.5;\n"
    "        float2 ad = ad_sample(ac, ar, is_dark_v, col.a);\n"
    "        pd_out.x = ad.x;\n"
    "        prm_out.y = 6.0 + ad.y * 0.25;\n"
    "      }\n"
    "    }\n"
    "  }\n"
    "  VOut o;\n"
    "  float2 rel = at - origin;\n"
    "  float2 ndc = float2(rel.x / vp.x * 2.0 - 1.0, 1.0 - rel.y / vp.y * 2.0);\n"
    "  float4 rc = I.rc;\n"
    "  float4 orc = I.orc;\n"
    "  bool off_clip = false;\n"
    "  if (I.rot.x == 0.0 && kind != 17 && !merged_liquid) {\n"
    "    float2 p0 = I.rect.xy - grow;\n"
    "    float2 p1 = I.rect.xy + I.rect.zw + grow;\n"
    "    float2 qlo = min(p0, p1);\n"
    "    float2 qhi = max(p0, p1);\n"
    "    // (in pixels at least 1.5, past the 1/128 px mb_qpx moves a clip's edge at any scale; 1 / scale + 0.5 points at 1x and up)\n"
    "    float ep = max(1.5, 0.5 * scale + 1.0) / max(scale, 1.0e-6);\n"
    "    bool rc_pos = max(max(rc.x, rc.y), max(rc.z, rc.w)) > 0.0;\n"
    "    float2 r_hi = max(I.rclip.zw, I.rclip.xy);\n"
    "    if (I.clip.z < I.clip.x || I.clip.w < I.clip.y ||\n"
    "        qhi.x < I.clip.x - ep || qlo.x > I.clip.z + ep ||\n"
    "        qhi.y < I.clip.y - ep || qlo.y > I.clip.w + ep ||\n"
    "        (rc_pos && (qhi.x < I.rclip.x - ep || qlo.x > r_hi.x + ep || qhi.y < I.rclip.y - ep || qlo.y > r_hi.y + ep))) {\n"
    "      off_clip = true;\n"
    "    } else {\n"
    "      if (rc_pos && !(kind == 4 && I.pd.z > 0.5) &&\n"
    "          qlo.x >= I.rclip.x + ep && qlo.y >= I.rclip.y + ep &&\n"
    "          qhi.x <= I.rclip.z - ep && qhi.y <= I.rclip.w - ep) {\n"
    "        float4 lim = rc * lerp(float4(1.75, 1.75, 1.75, 1.75), float4(1.25, 1.25, 1.25, 1.25), step(float4(1.0, 1.0, 1.0, 1.0), unpack_rs(I.rs_ors))) + 1.0;\n"
    "        if (!(qlo.x < I.rclip.x + lim.x && qlo.y < I.rclip.y + lim.x)) rc.x = 0.0;\n"
    "        if (!(qhi.x > I.rclip.z - lim.y && qlo.y < I.rclip.y + lim.y)) rc.y = 0.0;\n"
    "        if (!(qhi.x > I.rclip.z - lim.z && qhi.y > I.rclip.w - lim.z)) rc.z = 0.0;\n"
    "        if (!(qlo.x < I.rclip.x + lim.w && qhi.y > I.rclip.w - lim.w)) rc.w = 0.0;\n"
    "      }\n"
    "      if (min(min(orc.x, orc.y), min(orc.z, orc.w)) >= 0.0 &&\n"
    "          max(max(orc.x, orc.y), max(orc.z, orc.w)) > 0.0 &&\n"
    "          qlo.x >= I.oclip.x + ep && qlo.y >= I.oclip.y + ep &&\n"
    "          qhi.x <= I.oclip.z - ep && qhi.y <= I.oclip.w - ep) {\n"
    "        float4 olim = orc * lerp(float4(1.75, 1.75, 1.75, 1.75), float4(1.25, 1.25, 1.25, 1.25), step(float4(1.0, 1.0, 1.0, 1.0), unpack_ors(I.rs_ors))) + 1.0;\n"
    "        if (!(qlo.x < I.oclip.x + olim.x && qlo.y < I.oclip.y + olim.x)) orc.x = 0.0;\n"
    "        if (!(qhi.x > I.oclip.z - olim.y && qlo.y < I.oclip.y + olim.y)) orc.y = 0.0;\n"
    "        if (!(qhi.x > I.oclip.z - olim.z && qhi.y > I.oclip.w - olim.z)) orc.z = 0.0;\n"
    "        if (!(qlo.x < I.oclip.x + olim.w && qhi.y > I.oclip.w - olim.w)) orc.w = 0.0;\n"
    "      }\n"
    "    }\n"
    "  }\n"
    "  o.pos = off_clip ? float4(2.0, 2.0, 2.0, 1.0) : float4(ndc * pw, 0.0, pw);\n"
    "  o.rot = vrot; o.rect = I.rect; o.prm = prm_out; o.color = col; o.c2 = I.c2; o.clip = I.clip; o.pd = pd_out; o.rc = rc; o.rs_ors = I.rs_ors; o.rr = I.rr;\n"
    "  if (kind == 1) o.prm.w = I.p.x;\n"
    "  if (kind == 1 || kind == 11) o.prm.x = I.rot.x;\n"
    "  if (kind == 4 && I.pd.z > 0.5) o.pd.x = I.rot.w;\n"
    "  o.oclip = I.oclip; o.orc = orc;\n"
    "  o.fade_lengths = float4(I.fadex.y, I.fade.y, I.fadex.w, I.fade.w);\n"
    "  o.rclip = I.rclip;\n"
    "  if (kind == 17) {\n"
    "    o.rr = I.fadex;\n"
    "    o.ramp = float4(pq, 0.0, 0.0);\n"
    "  } else {\n"
    "    float2 cq = I.rot.w > 0.5 ? at : pos;\n"
    "    o.ramp = float4(\n"
    "      I.fadex.y != 0.0 ? (cq.x - I.fadex.x) / abs(I.fadex.y) : 2.0,\n"
    "      I.fade.y != 0.0 ? (cq.y - I.fade.x) / abs(I.fade.y) : 2.0,\n"
    "      I.fadex.w != 0.0 ? (I.fadex.z - cq.x) / abs(I.fadex.w) : 2.0,\n"
    "      I.fade.w != 0.0 ? (I.fade.z - cq.y) / abs(I.fade.w) : 2.0);\n"
    "  }\n"
    "  return o;\n"
    "}\n"
    MB_CORNER_SL
    "#if ONE_KIND == 4\n"
    "float mb_cr(float x) {\n"
    "  x = abs(x);\n"
    "  if (x >= 2.0) return 0.0;\n"
    "  if (x < 1.0) return (1.5 * x - 2.5) * x * x + 1.0;\n"
    "  return ((-0.5 * x + 2.5) * x - 4.0) * x + 2.0;\n"
    "}\n"
    "void mb_cr5(float tc, float inv_sz, float s, out float u[5], out float w[5]) {\n"
    "  float c = floor(tc), f = tc - c, is = 1.0 / s;\n"
    "  float k0 = mb_cr((-3.0 - f) * is), k1 = mb_cr((-2.0 - f) * is);\n"
    "  float k2 = mb_cr((-1.0 - f) * is), k3 = mb_cr(( 0.0 - f) * is);\n"
    "  float k4 = mb_cr(( 1.0 - f) * is), k5 = mb_cr(( 2.0 - f) * is);\n"
    "  float k6 = mb_cr(( 3.0 - f) * is), k7 = mb_cr(( 4.0 - f) * is);\n"
    "  float wA = k0 + k1, wC = k3 + k4, wE = k6 + k7;\n"
    "  float sum = wA + k2 + wC + k5 + wE;\n"
    "  float norm = sum > 1e-6 ? 1.0 / sum : 1.0;\n"
    "  u[0] = (c - 2.5 + (wA < -1e-6 ? k1 / wA : 0.0)) * inv_sz;\n"
    "  u[1] = (c - 0.5) * inv_sz;\n"
    "  u[2] = (c + 0.5 + (wC >  1e-6 ? k4 / wC : 0.0)) * inv_sz;\n"
    "  u[3] = (c + 2.5) * inv_sz;\n"
    "  u[4] = (c + 3.5 + (wE < -1e-6 ? k7 / wE : 0.0)) * inv_sz;\n"
    "  w[0] = wA * norm; w[1] = k2 * norm; w[2] = wC * norm; w[3] = k5 * norm; w[4] = wE * norm;\n"
    "}\n"
    "float4 mb_sample_pic(float2 uv, float2 dudx, float2 dudy) {\n"
    "  uint tw, th, mips;\n"
    "  img.GetDimensions(0, tw, th, mips);\n"
    "  float2 sz = float2(tw, th);\n"
    "  float2 rate = float2(length(dudx * sz), length(dudy * sz));\n"
    "  if (max(abs(rate.x - 1.0), abs(rate.y - 1.0)) < 0.005)\n"
    "    return img.SampleLevel(samp, uv, 0.0);\n"
    "  if (max(rate.x, rate.y) <= 1.005) {\n"
    "    float2 pos = uv * sz - 0.5;\n"
    "    float2 tc = floor(pos), f = pos - tc;\n"
    "    float2 f2 = f * f, f3 = f2 * f;\n"
    "    float2 w0 = -0.5 * f3 + f2 - 0.5 * f;\n"
    "    float2 w1 =  1.5 * f3 - 2.5 * f2 + 1.0;\n"
    "    float2 w2 = -1.5 * f3 + 2.0 * f2 + 0.5 * f;\n"
    "    float2 w3 =  0.5 * f3 - 0.5 * f2;\n"
    "    float2 w12 = w1 + w2;\n"
    "    float2 t0 = (tc - 0.5) / sz;\n"
    "    float2 t12 = (tc + 0.5 + w2 / w12) / sz;\n"
    "    float2 t3 = (tc + 2.5) / sz;\n"
    "    float4 c =\n"
    "      (img.SampleLevel(samp, float2(t0.x,  t0.y),  0.0) * w0.x  +\n"
    "       img.SampleLevel(samp, float2(t12.x, t0.y),  0.0) * w12.x +\n"
    "       img.SampleLevel(samp, float2(t3.x,  t0.y),  0.0) * w3.x)  * w0.y +\n"
    "      (img.SampleLevel(samp, float2(t0.x,  t12.y), 0.0) * w0.x  +\n"
    "       img.SampleLevel(samp, float2(t12.x, t12.y), 0.0) * w12.x +\n"
    "       img.SampleLevel(samp, float2(t3.x,  t12.y), 0.0) * w3.x)  * w12.y +\n"
    "      (img.SampleLevel(samp, float2(t0.x,  t3.y),  0.0) * w0.x  +\n"
    "       img.SampleLevel(samp, float2(t12.x, t3.y),  0.0) * w12.x +\n"
    "       img.SampleLevel(samp, float2(t3.x,  t3.y),  0.0) * w3.x)  * w3.y;\n"
    "    c.a = saturate(c.a);\n"
    "    c.rgb = clamp(c.rgb, 0.0, c.a);\n"
    "    return c;\n"
    "  }\n"
    "  float rmin = min(rate.x, rate.y);\n"
    "  uint L = (mips > 1 && rmin > 2.0) ? min((uint)max(0.0, ceil(log2(rmin)) - 1.0), mips - 1) : 0;\n"
    "  uint mw, mh, nl;\n"
    "  img.GetDimensions(L, mw, mh, nl);\n"
    "  float2 msz = float2(mw, mh);\n"
    "  float2 s = float2(length(dudx * msz), length(dudy * msz));\n"
    "  if (max(s.x, s.y) > 2.05) return img.SampleGrad(samp, uv, dudx, dudy);\n"
    "  float ux[5], wx[5], uy[5], wy[5];\n"
    "  mb_cr5(uv.x * msz.x - 0.5, 1.0 / msz.x, max(s.x, 1.0), ux, wx);\n"
    "  mb_cr5(uv.y * msz.y - 0.5, 1.0 / msz.y, max(s.y, 1.0), uy, wy);\n"
    "  float4 c = float4(0.0, 0.0, 0.0, 0.0);\n"
    "  float lv = (float)L;\n"
    "  [unroll] for (int j = 0; j < 5; j++) {\n"
    "    float4 row = float4(0.0, 0.0, 0.0, 0.0);\n"
    "    [unroll] for (int i = 0; i < 5; i++)\n"
    "      row += img.SampleLevel(samp, float2(ux[i], uy[j]), lv) * wx[i];\n"
    "    c += row * wy[j];\n"
    "  }\n"
    "  c.a = saturate(c.a);\n"
    "  c.rgb = clamp(c.rgb, 0.0, c.a);\n"
    "  return c;\n"
    "}\n"
    "#else\n"
    "float4 mb_sample_pic(float2 uv, float2 dudx, float2 dudy) {\n"
    "  return img.SampleGrad(samp, uv, dudx, dudy);\n"
    "}\n"
    "#endif\n"
    "float sd_rr(float2 p, float4 r, float4 rad) {\n"
    "  float2 hs = r.zw * 0.5;\n"
    "  return mb_sd_box(p - r.xy - hs, hs, mb_corner_of(p - r.xy - hs, rad), 1e9);\n"
    "}\n"
    "// a notch cut into the top edge (scene.pion 21-23): a circle about the top's middle (pad.y below it, pad.z its radius),\n"
    "// met by the edge through fillets (pad.w): the rounded intersection with what is outside the circle\n"
    "float notch_cut(float d, float2 p, float4 r, float4 pad) {\n"
    "  if (pad.z <= 0.0) return d;\n"
    "  float b = pad.z - length(p - float2(r.x + r.z * 0.5, r.y + pad.y));\n"
    "  float f = max(pad.w, 0.0);\n"
    "  float2 u = max(float2(f + d, f + b), 0.0);\n"
    "  return min(-f, max(d, b)) + length(u);\n"
    "}\n"
    "float smin_k(float a, float b, float k) {\n"
    "  if (k <= 0.0) return min(a, b);\n"
    "  float h = max(k - abs(a - b), 0.0) / k;\n"
    "  return min(a, b) - h * h * k * 0.25;\n"
    "}\n"
    "static const float2 mb_tail_pts[39] = {\n"
    "  float2(0.000000, -11.500000), float2(0.035041, -10.077286), float2(0.138657, -8.759954),\n"
    "  float2(0.308594, -7.549219), float2(0.542593, -6.446296), float2(0.838397, -5.452402),\n"
    "  float2(1.193750, -4.568750), float2(1.606395, -3.796557), float2(2.074074, -3.137037),\n"
    "  float2(2.594531, -2.591406), float2(3.165509, -2.160880), float2(3.784751, -1.846672),\n"
    "  float2(4.450000, -1.650000), float2(4.875231, -1.479167), float2(5.115185, -1.180000),\n"
    "  float2(5.161250, -0.817500), float2(5.004815, -0.456667), float2(4.637269, -0.162500),\n"
    "  float2(4.050000, 0.000000), float2(3.025950, -0.025100), float2(1.917600, -0.104800),\n"
    "  float2(0.745650, -0.245700), float2(-0.469200, -0.454400), float2(-1.706250, -0.737500),\n"
    "  float2(-2.944800, -1.101600), float2(-4.164150, -1.553300), float2(-5.343600, -2.099200),\n"
    "  float2(-6.462450, -2.745900), float2(-7.500000, -3.500000), float2(-8.409600, -2.843100),\n"
    "  float2(-9.340800, -2.252800), float2(-10.297200, -1.729700), float2(-11.282400, -1.274400),\n"
    "  float2(-12.300000, -0.887500), float2(-13.353600, -0.569600), float2(-14.446800, -0.321300),\n"
    "  float2(-15.583200, -0.143200), float2(-16.766400, -0.035900), float2(-18.000000, 0.000000)\n"
    "};\n"
    "float sd_popover_arrow(float2 p, float4 r, float4 rad, float pad_w) {\n"
    "  float d_box = sd_rr(p, r, rad);\n"
    "  float code = -pad_w - 3.0;\n"
    "  int side = int(floor(code / 4096.0));\n"
    "  float off = (code - float(side) * 4096.0) * 0.5;\n"
    "  float edge_len = (side < 2) ? r.z : r.w;\n"
    "  float cross_len = (side < 2) ? r.w : r.z;\n"
    "  float r_a = (side == 0) ? rad.x : ((side == 1) ? rad.w : ((side == 2) ? rad.x : rad.y));\n"
    "  float r_b = (side == 0) ? rad.y : ((side == 1) ? rad.z : ((side == 2) ? rad.w : rad.z));\n"
    "  float min_off = min(edge_len * 0.5, max(abs(r_a), 4.0) + 14.0);\n"
    "  float max_off = max(edge_len * 0.5, edge_len - max(abs(r_b), 4.0) - 14.0);\n"
    "  off = clamp(off, min_off, max_off);\n"
    "  float2 q;\n"
    "  if (side == 0) q = float2(p.x - (r.x + off), p.y - r.y);\n"
    "  else if (side == 1) q = float2(p.x - (r.x + off), (r.y + r.w) - p.y);\n"
    "  else if (side == 2) q = float2(p.y - (r.y + off), p.x - r.x);\n"
    "  else q = float2(p.y - (r.y + off), (r.x + r.z) - p.x);\n"
    "  float edge_margin = min(off, edge_len - off);\n"
    "  float base_y = min(min(22.0, cross_len * 0.5), max(2.0, edge_margin - 15.0));\n"
    "  float apex_y = -7.5;\n"
    "  float tip_r = 2.5;\n"
    "  float half_b = base_y - apex_y;\n"
    "  float2 u = float2(abs(q.x), q.y);\n"
    "  float2 v = u - float2(0.0, apex_y);\n"
    "  float2 e = float2(half_b, half_b);\n"
    "  float t = clamp(dot(v, e) / max(dot(e, e), 1e-6), 0.0, 1.0);\n"
    "  float2 w1 = v - e * t;\n"
    "  float2 w2 = float2(max(u.x - half_b, 0.0), u.y - base_y);\n"
    "  float d2 = min(dot(w1, w1), dot(w2, w2));\n"
    "  float s_in = max((v.x - v.y) * 0.70710678, u.y - base_y);\n"
    "  float d_tri = (s_in < 0.0 ? -sqrt(d2) : sqrt(d2)) - tip_r;\n"
    "  float h_sm = max(4.0 - abs(d_box - d_tri), 0.0) * 0.25;\n"
    "  return min(d_box, d_tri) - h_sm * h_sm;\n"
    "}\n"
    "float sd_bubble_shape(float2 p, float4 r, float4 rad, float pad_w) {\n"
    "  if (r.z <= 0.0 || r.w <= 0.0) return 1e6;\n"
    "  if (pad_w > -0.5) return sd_rr(p, r, rad);\n"
    "  if (pad_w <= -2.5) return sd_popover_arrow(p, r, rad, pad_w);\n"
    "  float tail_side = (pad_w > -1.5) ? 1.0 : -1.0;\n"
    "  float w = r.z, h = r.w;\n"
    "  float2 lp = float2(tail_side > 0.0 ? (p.x - r.x) : (r.x + w - p.x), p.y - r.y);\n"
    "  float tl = tail_side > 0.0 ? rad.x : rad.y;\n"
    "  float tr = tail_side > 0.0 ? rad.y : rad.x;\n"
    "  float bl = tail_side > 0.0 ? rad.w : rad.z;\n"
    "  float2 hs = float2(w * 0.5, h * 0.5);\n"
    "  float2 c = lp - hs;\n"
    "  float r_quad = (c.x < 0.0 && c.y < 0.0) ? tl : ((c.x >= 0.0 && c.y < 0.0) ? tr : ((c.x < 0.0 && c.y >= 0.0) ? bl : 0.0));\n"
    "  float d_smooth = mb_sd_box(c, hs, r_quad, 1e9);\n"
    "  float ts = clamp(min(w, h) / 36.0, 0.55, 1.0);\n"
    "  float2 q = (lp - float2(w, h)) / ts;\n"
    "  if (q.x <= -18.0 && d_smooth > 0.0) return d_smooth;\n"
    "  if (q.x <= -36.0 || q.y <= -30.0) return d_smooth;\n"
    "  if (d_smooth <= 0.0 && max(-18.0 - q.x, -11.5 - q.y) * ts >= -d_smooth) return d_smooth;\n"
    "  float d2 = 1e20;\n"
    "  float wind = 0.0;\n"
    "  [loop] for (int i = 0; i < 38; i++) {\n"
    "    float2 a = mb_tail_pts[i], b = mb_tail_pts[i + 1];\n"
    "    float2 pa = q - a, ba = b - a;\n"
    "    float seg_h = clamp(dot(pa, ba) / max(dot(ba, ba), 1e-8), 0.0, 1.0);\n"
    "    float2 diff = pa - ba * seg_h;\n"
    "    d2 = min(d2, dot(diff, diff));\n"
    "    if ((a.y > q.y) != (b.y > q.y)) {\n"
    "      if (q.x < a.x + (q.y - a.y) * (b.x - a.x) / (b.y - a.y)) wind = 1.0 - wind;\n"
    "    }\n"
    "  }\n"
    "  float ud_t = sqrt(d2);\n"
    "  if (q.x > -18.0 && q.y > -11.5) {\n"
    "    bool in_core = (wind > 0.5);\n"
    "    float d_tail = (in_core ? -ud_t : ud_t) * ts;\n"
    "    return max(d_tail, max(-lp.y, -lp.x));\n"
    "  }\n"
    "  if (d_smooth <= 0.0) {\n"
    "    return max(d_smooth, -ud_t * ts);\n"
    "  }\n"
    "  if (q.x > 0.0) {\n"
    "    return min(d_smooth, ud_t * ts);\n"
    "  }\n"
    "  return d_smooth;\n"
    "}\n"
    "float sd_liquid_single(float2 p, float4 r, float4 rad, float pad_w) {\n"
    "  return sd_bubble_shape(p, r, rad, pad_w);\n"
    "}\n"
    "float sd_group(float2 p, float k) {\n"
    "  float d = 1e9;\n"
    "  int n = int(gmisc.x + 0.5);\n"
    "  [loop] for (int i = 0; i < 8; i++) {\n"
    "    if (i >= n) break;\n"
    "    d = smin_k(d, sd_rr(p, gshape[i], grad[i]), k);\n"
    "  }\n"
    "  return d;\n"
    "}\n"
    "// Integral of linear ramp from 0 to w (contourOffset = 0, width w in device px)\n"
    "float mb_contour_int(float t, float w) {\n"
    "  float u = clamp(t, 0.0, w);\n"
    "  return u - u * u / (2.0 * w);\n"
    "}\n"
    "static float mb_para_int(float t, float w) {\n"
    "  float u = saturate(t / max(w, 0.0001));\n"
    "  return w * (2.0 * u * u - (4.0 / 3.0) * u * u * u);\n"
    "}\n"
    "static float mb_bevel_F(float t, float w0, float L) {\n"
    "  if (t <= w0) return t;\n"
    "  return w0 + L * (1.0 - exp(-(t - w0) / max(L, 0.0001)));\n"
    "}\n"
    "static float mb_bevel_cov(float sd_px, float sc, float w0_pt, float L_pt) {\n"
    "  float invS = 1.0 / max(sc, 1.0);\n"
    "  float s0 = max(sd_px - 0.5, 0.0) * invS;\n"
    "  float s1 = max(sd_px + 0.5, 0.0) * invS;\n"
    "  if (s1 <= s0) return 0.0;\n"
    "  return max(sc * (mb_bevel_F(s1, w0_pt, L_pt) - mb_bevel_F(s0, w0_pt, L_pt)), 0.0);\n"
    "}\n"
    "static float mb_snell_intersect(float s, float ior, float H_opt) {\n"
    "  float invLen = rsqrt(1.0 + s * s);\n"
    "  float cosI = invLen;\n"
    "  float sinI = abs(s) * invLen;\n"
    "  float eta = 1.0 / ior;\n"
    "  float sinT = sinI * eta;\n"
    "  float cosT = sqrt(max(1.0 - sinT * sinT, 0.0001));\n"
    "  float k = eta * cosI - cosT;\n"
    "  float Tr = k * (s * invLen);\n"
    "  float Tz = -eta + k * invLen;\n"
    "  return H_opt * (Tr / max(-Tz, 0.0001));\n"
    "}\n"
    "static float2 mb_droplet_snell(float d, float rawAmount, float halfMinor, int role, float ior) {\n"
    "  float hs = clamp(halfMinor / 19.2, 0.72, 1.25);\n"
    "  float refScale = clamp(rawAmount / 9.0, 0.0, 2.0);\n"
    "  float medialTaper = 1.0 - smoothstep(0.68 * halfMinor, 0.96 * halfMinor, d);\n"
    "  float s_lip = 0.0;\n"
    "  float s_cap = 0.0;\n"
    "  float H_opt = 0.0;\n"
    "  if (role == 1) {\n"
    "    float r_lip = 5.0 * hs;\n"
    "    float L_lip = 1.15 * hs;\n"
    "    s_lip = 10.5 * exp(-d / L_lip) * (1.0 - smoothstep(0.55 * r_lip, r_lip, d)) * medialTaper;\n"
    "    H_opt = 9.4 * hs * refScale;\n"
    "  } else if (role == 2) {\n"
    "    float r_lip = 3.8 * hs;\n"
    "    float L_lip = 0.52 * hs;\n"
    "    s_lip = 6.3 * exp(-d / L_lip) * (1.0 - smoothstep(0.55 * r_lip, r_lip, d)) * medialTaper;\n"
    "    float u = max(d - 1.20 * hs, 0.0) / (2.80 * hs);\n"
    "    s_cap = 1.28 * 1.847264 * u * u * exp(-u) * medialTaper;\n"
    "    H_opt = 10.6 * hs * refScale;\n"
    "  } else if (role == 3) {\n"
    "    float r_lip = 2.15 * hs;\n"
    "    float L_lip = 0.42 * hs;\n"
    "    s_lip = 14.5 * exp(-d / L_lip) * (1.0 - smoothstep(0.45 * r_lip, r_lip, d)) * medialTaper;\n"
    "    float u = max(d - 1.95 * hs, 0.0) / (1.80 * hs);\n"
    "    float capCut = 1.0 - smoothstep(7.5 * hs, 10.5 * hs, d);\n"
    "    s_cap = 1.16 * 1.847264 * u * u * exp(-u) * capCut * medialTaper;\n"
    "    H_opt = 10.6 * hs * refScale;\n"
    "  } else if (role == 5) {\n"
    "    float r_lip = 12.0 * hs;\n"
    "    float L_lip = 4.6 * hs;\n"
    "    s_lip = 2.6 * exp(-d / L_lip) * (1.0 - smoothstep(0.45 * r_lip, r_lip, d)) * medialTaper;\n"
    "    H_opt = 5.4 * hs * min(refScale, 1.5);\n"
    "  } else {\n"
    "    float r_lip = 4.4 * hs;\n"
    "    float L_lip = 1.75 * hs;\n"
    "    s_lip = 1.45 * exp(-d / L_lip) * (1.0 - smoothstep(0.45 * r_lip, r_lip, d)) * medialTaper;\n"
    "    float u = max(d - 2.6 * hs, 0.0) / (2.4 * hs);\n"
    "    float capCut = 1.0 - smoothstep(8.5 * hs, 12.0 * hs, d);\n"
    "    s_cap = 0.55 * 1.847264 * u * u * exp(-u) * capCut * medialTaper;\n"
    "    H_opt = 3.2 * hs * min(refScale, 1.5);\n"
    "  }\n"
    "  return float2(mb_snell_intersect(s_lip - s_cap, ior, H_opt), s_lip);\n"
    "}\n"
    "// The state of bare adaptive words over time (veil_run_updates): each its slot's texel, easing which side of grey\n"
    "// its words are (g: 1 dark) towards what is behind them now (mb_bare_want) over vparam.w seconds; a slot new takes\n"
    "// it at once (a = 1: kept).\n"
    "float4 fveil(float4 pos : SV_Position) : SV_Target {\n"
    "  float2 want = mb_bare_want(vink.rgb, vbox.xy, max(vbox.zw, float2(1.0, 1.0)));\n"
    "  float4 prev = prev_veil.Load(int3((int)(vparam.z + 0.5), 0, 0));\n"
    "  float k = (vparam.x > 0.5 || prev.a < 0.5) ? 1.0 : (vparam.y <= 0.0 ? 0.0 : 1.0 - exp(-vparam.y / vparam.w));\n"
    "  float2 now = lerp(prev.rg, want, k);\n"
    "  // (kept in 8 bits: a step under half of one is lost, so within three of where it goes it is there)\n"
    "  if (abs(now.x - want.x) < 0.013) now.x = want.x;\n"
    "  if (abs(now.y - want.y) < 0.013) now.y = want.y;\n"
    "  return float4(now, 0.0, 1.0);\n"
    "}\n"
    "// how much of the pixel at p its rounded clip keeps (r: the corners' radii, top left, then clockwise; s: how smooth\n"
    "// each is), its edge covered as a box's own (0.5 - d * scale), so what it cuts meets the ground of the box that cuts\n"
    "// it\n"
    "float clip_cover(float2 p, float4 c, float4 r, float4 s, float sc) {\n"
    "  float d = mb_sd_clip(p, c, r, s, 1.0 + 2.0 / sc);\n"
    "  return saturate(0.5 - d * sc);\n"
    "}\n"
    "// clip_cover of the pixel whose middle is fp (pixels), the clip cq in pixels (mb_qpx4): worked out from fp - cq.xy, the\n"
    "// same to the bit for a pixel and its clip moved whole pixels together\n"
    "float clip_cover_px(float2 fp, float4 cq, float4 r, float4 s, float sc) {\n"
    "  return clip_cover((fp - cq.xy) / sc, float4(0.0, 0.0, (cq.zw - cq.xy) / sc), r, s, sc);\n"
    "}\n"
    "#if ALL_KINDS || ONE_KIND == 10\n"
    "float mb_sd_quad_bezier(float2 pos, float2 A, float2 B, float2 C) {\n"
    "  float2 a = B - A;\n"
    "  float2 b = A - 2.0 * B + C;\n"
    "  float2 c = a * 2.0;\n"
    "  float2 d = A - pos;\n"
    "  float2 ac = C - A;\n"
    "  float bb = dot(b, b);\n"
    "  float t_lin = saturate(dot(pos - A, ac) / max(dot(ac, ac), 1e-12));\n"
    "  // Collinear fallback for normalized [0,1] coords (residual <= ~1.25e-6 * chord length)\n"
    "  if (bb <= 1e-10 * max(dot(a, a), 1e-8)) {\n"
    "    return length(pos - A - ac * t_lin);\n"
    "  }\n"
    "  float2 vl = d + (c + b * t_lin) * t_lin;\n"
    "  float bestT = t_lin;\n"
    "  float res = dot(vl, vl);\n"
    "  float kk = 1.0 / bb;\n"
    "  float kx = kk * dot(a, b);\n"
    "  float ky = kk * (2.0 * dot(a, a) + dot(d, b)) / 3.0;\n"
    "  float kz = kk * dot(d, a);\n"
    "  float p = ky - kx * kx;\n"
    "  float p3 = p * p * p;\n"
    "  float q = kx * (2.0 * kx * kx - 3.0 * ky) + kz;\n"
    "  float h = q * q + 4.0 * p3;\n"
    "  if (h >= 0.0) {\n"
    "    float sh = sqrt(h);\n"
    "    float2 x = (float2(sh, -sh) - q) * 0.5;\n"
    "    float2 uv = sign(x) * pow(max(abs(x), float2(1e-20, 1e-20)), float2(1.0 / 3.0, 1.0 / 3.0));\n"
    "    float t = saturate(uv.x + uv.y - kx);\n"
    "    float2 v = d + (c + b * t) * t;\n"
    "    float dd = dot(v, v);\n"
    "    if (dd < res) { res = dd; bestT = t; }\n"
    "  } else {\n"
    "    float z = sqrt(-p);\n"
    "    float denom = min(p * z * 2.0, -1e-12);\n"
    "    float ang = acos(clamp(q / denom, -1.0, 1.0)) / 3.0;\n"
    "    float m = cos(ang);\n"
    "    float n = sin(ang) * 1.732050808;\n"
    "    float t0 = saturate((m + m) * z - kx);\n"
    "    float t1 = saturate((-n - m) * z - kx);\n"
    "    float t2 = saturate((n - m) * z - kx);\n"
    "    float2 v0 = d + (c + b * t0) * t0;\n"
    "    float2 v1 = d + (c + b * t1) * t1;\n"
    "    float2 v2 = d + (c + b * t2) * t2;\n"
    "    float d0 = dot(v0, v0), d1 = dot(v1, v1), d2 = dot(v2, v2);\n"
    "    if (d0 < res) { res = d0; bestT = t0; }\n"
    "    if (d1 < res) { res = d1; bestT = t1; }\n"
    "    if (d2 < res) { res = d2; bestT = t2; }\n"
    "  }\n"
    "  // 2 safeguarded Newton-Raphson steps eliminate float32 Cardano cancellation on shallow curves\n"
    "  [unroll] for (int ni = 0; ni < 2; ni++) {\n"
    "    float2 vn = d + (c + b * bestT) * bestT;\n"
    "    float2 dp = c + 2.0 * b * bestT;\n"
    "    float fp = dot(dp, dp) + 2.0 * dot(vn, b);\n"
    "    if (fp > 1e-12) {\n"
    "      float nt = saturate(bestT - dot(vn, dp) / fp);\n"
    "      float2 nv = d + (c + b * nt) * nt;\n"
    "      float nd = dot(nv, nv);\n"
    "      if (nd < res) { res = nd; bestT = nt; } else { break; }\n"
    "    } else { break; }\n"
    "  }\n"
    "  return sqrt(res);\n"
    "}\n"
    "#endif\n"
    "// A glyph's coverage, a pixel's three stripes each its own (ClearType: win_text.cpp draw_layout), blended stripe by\n"
    "// stripe as the second source (the blend's INV_SRC1_COLOR); what else is drawn, by its alpha as before. Every\n"
    "// target is cleared opaque (encode), so the stripes always fall on a ground of the pixel's own.\n"
    "static float3 stripes;\n"
    "static bool striped;\n"
    "float4 fmain0(VOut I);\n"
    "struct FOut { float4 c : SV_Target0; float4 w : SV_Target1; };\n"
    "FOut fmain(VOut I) {\n"
    "  striped = false;\n"
    "  FOut o;\n"
    "  o.c = fmain0(I);\n"
    "  o.w = striped ? float4(stripes, o.c.a) : o.c.aaaa;\n"
    "  return o;\n"
    "}\n"
    "float4 fmain0(VOut I) {\n"
    "  float2 at_p = I.pos.xy / scale + origin;\n"
    "  bool axis_aligned = dot(I.rot.xy, I.rot.xy) == 0.0;\n"
    "  float2 screen_px = I.pos.xy + origin * scale;\n"
    "  float2 local_px = screen_px - I.rot.zw, size_px = I.rect.zw * scale;\n"
    "  float2 p = at_p, cp = at_p;\n"
    "  float rl = dot(I.rot.xy, I.rot.xy);\n"
    "  if (rl > 0.5) {\n"
    "    float2 cs = rl > 2.0 ? I.rot.xy * 0.5 : I.rot.xy;\n"
    "    float2 d = at_p - I.rot.zw;\n"
    "    p = I.rot.zw + float2(cs.x * d.x + cs.y * d.y, -cs.y * d.x + cs.x * d.y);\n"
    "    cp = rl > 2.0 ? at_p : p;\n"
    "  }\n"
    "  // cut to its square, hard; then to its rounded rects, covered as edges are: where cp is the pixel itself, in pixels\n"
    "  // against the clips' edges quantized (mb_qpx), so a pixel moved whole pixels with them is cut and covered the same\n"
    "  float cover = 1.0;\n"
    "  bool px_clip = rl <= 0.5 || rl > 2.0;\n"
    "  if (px_clip) {\n"
    "    float4 cq = mb_qpx4(I.clip, scale);\n"
    "    if (screen_px.x < cq.x || screen_px.y < cq.y || screen_px.x > cq.z || screen_px.y > cq.w) discard;\n"
    "  } else if (cp.x < I.clip.x || cp.y < I.clip.y || cp.x > I.clip.z || cp.y > I.clip.w) discard;\n"
    "  if (max(max(I.rc.x, I.rc.y), max(I.rc.z, I.rc.w)) > 0.0) {\n"
    "    cover = px_clip ? clip_cover_px(screen_px, mb_qpx4(I.rclip, scale), I.rc, unpack_rs(I.rs_ors), scale) : clip_cover(cp, I.rclip, I.rc, unpack_rs(I.rs_ors), scale);\n"
    "    if (cover <= 0.0) discard;\n"
    "  }\n"
    "  // and by the clip outside it, where it has one (positive orc: intersection; negative orc: rounded exclusion)\n"
    "  if (max(max(I.orc.x, I.orc.y), max(I.orc.z, I.orc.w)) > 0.0) {\n"
    "    cover *= px_clip ? clip_cover_px(screen_px, mb_qpx4(I.oclip, scale), I.orc, unpack_ors(I.rs_ors), scale) : clip_cover(cp, I.oclip, I.orc, unpack_ors(I.rs_ors), scale);\n"
    "    if (cover <= 0.0) discard;\n"
    "  } else if (min(min(I.orc.x, I.orc.y), min(I.orc.z, I.orc.w)) < 0.0) {\n"
    "#if ALL_KINDS || ONE_KIND == 4\n"
    "    if (unpack_ors(I.rs_ors).x < 0.0 && unpack_ors(I.rs_ors).x > -0.5) {\n"
    "      float4 oq = mb_qpx4(I.oclip, scale);\n"
    "      float2 from_c = px_clip ? (screen_px - 0.5 * (oq.xy + oq.zw)) / scale : cp - 0.5 * (I.oclip.xy + I.oclip.zw);\n"
    "      float core_r = -I.orc.x;\n"
    "      float band_w = max(core_r * (-unpack_ors(I.rs_ors).x), 1.0 / scale);\n"
    "      float t = clamp((length(from_c) - core_r) / band_w, 0.0, 1.0);\n"
    "      float cov = t * t * (3.0 - 2.0 * t);\n"
    "      if (t > 0.0 && t < 1.0) {\n"
    "        float2 px = at_p * scale;\n"
    "        float guard = min(2.0 * min(cov, 1.0 - cov), 2.0 / 255.0);\n"
    "        cov += mb_dither(px + floor(px.yx * 0.5)) * guard;\n"
    "      }\n"
    "      cover *= cov;\n"
    "    } else\n"
    "#endif\n"
    "    cover *= 1.0 - (px_clip ? clip_cover_px(screen_px, mb_qpx4(I.oclip, scale), -I.orc, unpack_ors(I.rs_ors), scale) : clip_cover(cp, I.oclip, -I.orc, unpack_ors(I.rs_ors), scale));\n"
    "    if (cover <= 0.0) discard;\n"
    "  }\n"
    "  int kind = MB_SINGLE_LIQUID ? 6 : (ONE_KIND >= 0 ? ONE_KIND : int(I.prm.y + 0.5));\n"
    "  bool prog_glass = (kind == 5 && I.pd.z < -0.5);\n"
    "  // and faded out towards a cut, each pixel by where it is (scene.pion 52-59)\n"
    "  float fade_r = 1.0;\n"
    "  if (kind != 17) {\n"
    "    float4 rmp = saturate(I.ramp);\n"
    "    bool in_smooth = false;\n"
    "    if (!prog_glass && any(I.fade_lengths < 0.0)) {\n"
    "      // A zero ramp discards below. Ignore completed smooth edges beside a linear ramp.\n"
    "      in_smooth = any(((I.fade_lengths < 0.0) ? rmp : 1.0) < 1.0);\n"
    "      // 1 - u^3 (4 - 3u), u = 1 - t: flat to C2 where it leaves whole, steepest at t = 1/3, flat (C1) at the cut\n"
    "      float4 rq = 1.0 - rmp;\n"
    "      float4 eased = 1.0 - rq * rq * rq * (4.0 - 3.0 * rq);\n"
    "      rmp = (I.fade_lengths < 0.0) ? eased : rmp;\n"
    "    }\n"
    "    fade_r = rmp.x * rmp.y * rmp.z * rmp.w;\n"
    "    if (fade_r <= 0.0) discard;\n"
    "    // Cross the Bayer phases so each 16px row and column has zero mean in window pixels.\n"
    "    [branch] if ((kind == 0 || kind == 4) && in_smooth) {\n"
    "      float2 px = at_p * scale;\n"
    "      float guard = min(2.0 * min(fade_r, 1.0 - fade_r), 2.0 / 255.0);\n"
    "      fade_r += mb_dither(px + floor(px.yx * 0.5)) * guard;\n"
    "    }\n"
    "    if (!prog_glass) {\n"
    "      cover *= fade_r;\n"
    "      if (cover <= 0.0) discard;\n"
    "    }\n"
    "  }\n"
    "  // a native view's hole: covered as a box's own edge (mb_sd_box: its smooth or circular corners), erased by that\n"
    "  // cover (blend_hole: destination-out), so its edge meets the view under it without steps\n"
    "  if (kind == 9) { float2 hh = I.rect.zw * 0.5; float2 hq = p - I.rect.xy - hh; float a = clamp(0.5 - mb_sd_box(hq, hh, mb_corner_of(hq, I.rr), 1.0 + 2.0 / scale) * scale, 0.0, 1.0); if (a <= 0.0) discard; return float4(0.0, 0.0, 0.0, a) * cover; }\n"
    "  float4 col = I.color;\n"
    "  if (kind == 18) {\n"
    "    float2 lp = p - I.rect.xy;\n"
    "    float a = mb_quad_cover(lp, I.c2.xy * I.rect.zw, I.c2.zw * I.rect.zw, I.rr.xy * I.rect.zw, I.rr.zw * I.rect.zw, int(I.prm.x + 0.5), scale);\n"
    "    return (float4(col.rgb, 1.0) * (col.a * a)) * cover;\n"
    "  }\n"
    "  if (kind == 10) {\n"
    "    // stroke type in prm.z: segment (0), quadratic Bezier (1), circular arc (2)\n"
    "    float2 lp = p - I.rect.xy;\n"
    "    float d;\n"
    // (mb_sd_quad_bezier is made only where kind 10 can be drawn: a shader of another fixed kind has none to call)
    "#if ALL_KINDS || ONE_KIND == 10\n"
    "    if (I.prm.z > 1.5) {\n"
    "      float2 q0 = lp - I.rr.xy;\n"
    "      float2 q = float2(abs(-q0.x * I.c2.y + q0.y * I.c2.x), q0.x * I.c2.x + q0.y * I.c2.y);\n"
    "      float2 sc = I.c2.zw;\n"
    "      float ra = I.rr.z;\n"
    "      bool cap = (sc.x <= 0.0 && sc.y > 0.0) || (sc.y * q.x > sc.x * q.y);\n"
    "      d = (cap ? length(q - sc * ra) : abs(length(q) - ra)) - I.prm.x;\n"
    "    } else if (I.prm.z > 0.5) {\n"
    "      float s = max(max(I.rect.z, I.rect.w), 1.0);\n"
    "      float2 sz = I.rect.zw / s;\n"
    "      d = mb_sd_quad_bezier(lp / s, I.c2.xy * sz, I.rr.xy * sz, I.c2.zw * sz) * s - I.prm.x;\n"
    "    } else\n"
    "#endif\n"
    "    {\n"
    "      float2 a = I.c2.xy * I.rect.zw, c = I.c2.zw * I.rect.zw;\n"
    "      float2 ab = c - a;\n"
    "      float h = saturate(dot(lp - a, ab) / max(dot(ab, ab), 1e-8));\n"
    "      d = length(lp - a - ab * h) - I.prm.x;\n"
    "    }\n"
    "    return (float4(col.rgb, 1.0) * col.a * saturate(0.5 - d * scale)) * cover;\n"
    "  }\n"
    "  if (kind == 1 || kind == 3 || kind == 7 || kind == 11) {\n"
    "    // within its own cell (c2: where in the atlas, in texels), however its rect is stretched or turned: a sample\n"
    "    // past the cell's edge texels would blend in what lies beside it (another glyph, one left from before the atlas\n"
    "    // started over); an unscaled, unrotated glyph snaps to exact texel centres so float32 rounding at 1.25x/1.5x\n"
    "    // never bleeds adjacent ClearType stripes.\n"
    "    float2 off = abs(I.rect.zw * scale - I.c2.zw);\n"
    "    // (exact only where its corner is on a pixel too: one half way between two had a row of its texels taken twice\n"
    "    // and the next not at all, where floor's step fell)\n"
    "    float2 r0 = I.rect.xy * scale, r0i = floor(r0 + 0.5);\n"
    "    bool exact = (kind == 1 || kind == 11) && max(off.x, off.y) <= 0.05 && max(abs(r0.x - r0i.x), abs(r0.y - r0i.y)) <= 0.05 && I.prm.x == 0.0;\n"
    "    bool local_glyph = blur_layer > 0.0 && axis_aligned && (kind == 1 || kind == 3);\n"
    "    float2 tex = exact ? floor((local_glyph ? screen_px : p * scale) - r0i) + 0.5\n"
    "        : (local_glyph ? local_px / size_px : (p - I.rect.xy) / I.rect.zw) * I.c2.zw;\n"
    "    // (its page, and where it is on it)\n"
    "    float layer = max(floor(I.c2.y * inv_atlas), 0.0);\n"
    "    float2 at = float2(I.c2.x, I.c2.y - layer * atlas_side);\n"
    "    float2 uv = clamp(at + tex, at + 0.5, at + I.c2.zw - 0.5) * inv_atlas;\n"
    "    float4 t = atlas.SampleLevel(samp, float3(uv, layer), 0);\n"
    "    if (kind == 11) {\n"
    "      if (I.pd.w == 0.0 && (I.pd.y != 0.0 || I.pd.z != 0.0)) {\n"
    "        float2 guv = (p - I.rect.xy) / max(I.rect.zw, float2(1e-6, 1e-6));\n"
    "        float gt = saturate(I.pd.x + guv.x * I.pd.y + guv.y * I.pd.z);\n"
    "        float4 c0 = float4(col.rgb * col.a, col.a);\n"
    "        float4 c1 = float4(I.rr.rgb * I.rr.a, I.rr.a);\n"
    "        float4 gf = lerp(c0, c1, gt);\n"
    "        float gn = mb_dither(p * scale) * gf.a / 255.0;\n"
    "        gf.rgb = clamp(gf.rgb + float3(gn, gn, gn), float3(0.0, 0.0, 0.0), float3(gf.a, gf.a, gf.a));\n"
    "        return (gf * t.a) * cover;\n"
    "      }\n"
    "      return (float4(col.rgb, 1.0) * (t.a * col.a)) * cover;\n"
    "    }\n"
    "    if (kind == 1) {\n"
    "      float4 gc = col;\n"
    "      if (I.prm.w > 0.5) {\n"
    "        float gt = saturate(local_glyph ? local_px.x / max(size_px.x, 1e-6) : (p.x - I.rect.x) / max(I.rect.z, 1e-6));\n"
    "        float4 c0 = float4(col.rgb * col.a, col.a);\n"
    "        float4 c1 = float4(I.rr.rgb * I.rr.a, I.rr.a);\n"
    "        float4 cm = lerp(c0, c1, gt);\n"
    "        gc = float4(cm.a > 1e-6 ? cm.rgb / cm.a : float3(0.0, 0.0, 0.0), cm.a);\n"
    "      }\n"
    "      // (a mask drawn in gray has its three the same as its alpha: as before; a glyph drawn larger or smaller than\n"
    "      // its picture, its stripes no longer on the screen's: smoothly blend into gray so micro-scales do not snap;\n"
    "      // then polarity-aware gamma, mb_text_gamma: under 125% DPI, or at every scale with text tuning on)\n"
    "      float3 cov = lerp(t.rgb, t.aaa, smoothstep(0.05, 0.20, max(off.x, off.y)));\n"
    "      if (text_tuning >= 0.5 || scale < 1.25) cov = mb_text_gamma(cov, gc.rgb);\n"
    "      stripes = cov * (gc.a * cover);\n"
    "      striped = true;\n"
    "      return float4(gc.rgb * stripes, dot(stripes, float3(1.0, 1.0, 1.0) / 3.0));\n"
    "    }\n"
    "    if (kind == 7) {\n"
    "      // (inked by what is under it: with text tuning on, the same gamma by the ink it took)\n"
    "      float a7 = text_tuning >= 0.5 ? mb_text_gamma(t.aaa, col.rgb).x : t.a;\n"
    "      return (float4(col.rgb, 1.0) * (a7 * col.a)) * cover;\n"
    "    }\n"
    "    if (I.prm.w > 0.0) { float g3 = dot(t.rgb, float3(0.2126, 0.7152, 0.0722)); t.rgb = lerp(t.rgb, float3(g3, g3, g3), I.prm.w); }\n"
    "    return (t * col.a) * cover;\n"
    "  }\n"
    "  if (kind == 6) {\n"
    "    // Copyright 2025, Tim Lehmann for whynotmake.it. Adapted from flutter_liquid_glass\n"
    "    // liquid_glass_final_render_core.glsl, Apache-2.0.\n"
    "    float k = I.pd.w;\n"
    "    float4 s_rr = max(max(abs(I.rr.x), abs(I.rr.y)), max(abs(I.rr.z), abs(I.rr.w))) > 0.0 ? I.rr : float4(I.prm.x, I.prm.x, I.prm.x, I.prm.x);\n"
    "    float d;\n"
    "    float halfMinor = 1e9;\n"
    "    float2 extSpineVec = float2(0.0, 0.0);\n"
    "    bool analytic_grad = false;\n"
    "    float2 a_normal = float2(0.0, 0.0);\n"
    "#if MB_SINGLE_LIQUID\n"
    "    float2 hs = I.rect.zw * 0.5;\n"
    "    halfMinor = min(hs.x, hs.y);\n"
    "    float2 ct = I.rect.xy + hs;\n"
    "    float2 ch = max(hs - float2(halfMinor, halfMinor), float2(0.0, 0.0));\n"
    "    extSpineVec = p - clamp(p, ct - ch, ct + ch);\n"
    "#if MB_HAS_TAIL\n"
    "    if (k >= -0.5 && I.rect.z > 0.0 && I.rect.w > 0.0) {\n"
    "#else\n"
    "    if (I.rect.z > 0.0 && I.rect.w > 0.0) {\n"
    "#endif\n"
    "      float rmax = min(max(max(s_rr.x, s_rr.y), max(s_rr.z, s_rr.w)), halfMinor);\n"
    "      float reach = ((rmax <= 0.8 * halfMinor) ? (rmax * 1.25) : min(rmax * 1.75, halfMinor * 1.4)) + 0.51;\n"
    "      float2 rel = p - ct;\n"
    "      float2 ap = abs(rel);\n"
    "      float dx = ap.x - hs.x;\n"
    "      float dy = ap.y - hs.y;\n"
    "      if (ap.x <= hs.x - reach && dy >= dx + 0.51 && ap.y >= 0.51) {\n"
    "        d = dy;\n"
    "        a_normal = float2(0.0, rel.y >= 0.0 ? 1.0 : -1.0);\n"
    "        analytic_grad = true;\n"
    "      } else if (ap.y <= hs.y - reach && dx >= dy + 0.51 && ap.x >= 0.51) {\n"
    "        d = dx;\n"
    "        a_normal = float2(rel.x >= 0.0 ? 1.0 : -1.0, 0.0);\n"
    "        analytic_grad = true;\n"
    "      } else if (ap.x <= hs.x - reach && ap.y <= hs.y - reach) {\n"
    "        d = max(dx, dy);\n"
    "      } else {\n"
    "#if MB_HAS_TAIL\n"
    "        d = sd_liquid_single(p, I.rect, s_rr, k);\n"
    "#else\n"
    "        d = sd_rr(p, I.rect, s_rr);\n"
    "#endif\n"
    "      }\n"
    "    } else {\n"
    "#if MB_HAS_TAIL\n"
    "      d = sd_liquid_single(p, I.rect, s_rr, k);\n"
    "#else\n"
    "      d = sd_rr(p, I.rect, s_rr);\n"
    "#endif\n"
    "    }\n"
    "#else\n"
    "    [branch] if (k <= 0.0) {\n"
    "      float2 hs = I.rect.zw * 0.5;\n"
    "      halfMinor = min(hs.x, hs.y);\n"
    "      float2 ct = I.rect.xy + hs;\n"
    "      float2 ch = max(hs - float2(halfMinor, halfMinor), float2(0.0, 0.0));\n"
    "      extSpineVec = p - clamp(p, ct - ch, ct + ch);\n"
    "      if (k >= -0.5 && I.rect.z > 0.0 && I.rect.w > 0.0) {\n"
    "        float rmax = min(max(max(s_rr.x, s_rr.y), max(s_rr.z, s_rr.w)), halfMinor);\n"
    "        float reach = ((rmax <= 0.8 * halfMinor) ? (rmax * 1.25) : min(rmax * 1.75, halfMinor * 1.4)) + 0.51;\n"
    "        float2 rel = p - ct;\n"
    "        float2 ap = abs(rel);\n"
    "        float dx = ap.x - hs.x;\n"
    "        float dy = ap.y - hs.y;\n"
    "        if (ap.x <= hs.x - reach && dy >= dx + 0.51 && ap.y >= 0.51) {\n"
    "          d = dy;\n"
    "          a_normal = float2(0.0, rel.y >= 0.0 ? 1.0 : -1.0);\n"
    "          analytic_grad = true;\n"
    "        } else if (ap.y <= hs.y - reach && dx >= dy + 0.51 && ap.x >= 0.51) {\n"
    "          d = dx;\n"
    "          a_normal = float2(rel.x >= 0.0 ? 1.0 : -1.0, 0.0);\n"
    "          analytic_grad = true;\n"
    "        } else if (ap.x <= hs.x - reach && ap.y <= hs.y - reach) {\n"
    "          d = max(dx, dy);\n"
    "        } else {\n"
    "          d = sd_liquid_single(p, I.rect, s_rr, k);\n"
    "        }\n"
    "      } else {\n"
    "        d = sd_liquid_single(p, I.rect, s_rr, k);\n"
    "      }\n"
    "    } else {\n"
    "      d = 1e9;\n"
    "      int n_sh = int(gmisc.x + 0.5);\n"
    "      [loop] for (int i = 0; i < 8; i++) {\n"
    "        if (i >= n_sh) break;\n"
    "        float di = sd_rr(p, gshape[i], grad[i]);\n"
    "        float2 hsi = gshape[i].zw * 0.5;\n"
    "        float hi = min(hsi.x, hsi.y);\n"
    "        float2 cti = gshape[i].xy + hsi;\n"
    "        float2 chi = max(hsi - float2(hi, hi), float2(0.0, 0.0));\n"
    "        float2 vi = p - clamp(p, cti - chi, cti + chi);\n"
    "        if (i == 0) {\n"
    "          d = di;\n"
    "          halfMinor = hi;\n"
    "          extSpineVec = vi;\n"
    "        } else {\n"
    "          float h = max(k - abs(d - di), 0.0) / k;\n"
    "          float w = d < di ? 0.5 * h : 1.0 - 0.5 * h;\n"
    "          d = min(d, di) - h * h * k * 0.25;\n"
    "          halfMinor = lerp(halfMinor, hi, w);\n"
    "          extSpineVec = lerp(extSpineVec, vi, w);\n"
    "        }\n"
    "      }\n"
    "    }\n"
    "#endif\n"
    "    halfMinor = max(halfMinor, 1.0);\n"
    "    float sd_px = -d * scale;\n"
    "    float materialAlpha = saturate(sd_px + 0.5);\n"
    "    float edgeW = max(0.90 * scale, 2.6);\n"
    "    float outward = -sd_px;\n"
    "    float ext_cov = (outward > -0.5) ? (mb_contour_int(max(outward + 0.5, 0.0), edgeW)\n"
    "                  - mb_contour_int(max(outward - 0.5, 0.0), edgeW)) : 0.0;\n"
    "    if (materialAlpha < 0.01 && ext_cov < 0.01) discard;\n"
    "#if MB_HAS_REG_LIQUID\n"
    "    float regMix = smoothstep(0.105, 0.305, col.a);\n"
    "#else\n"
    "    float regMix = 0.0;\n"
    "#endif\n"
    "#if !MB_HAS_CLEAR_LIQUID\n"
    "    bool is_clear = false;\n"
    "#elif !MB_HAS_REG_LIQUID\n"
    "    bool is_clear = true;\n"
    "#else\n"
    "    bool is_clear = (regMix <= 0.0);\n"
    "#endif\n"
    "    float spot_raw = (I.c2.z < -0.5) ? (-I.c2.z - 1.0) : I.c2.z;\n"
    "#if MB_HAS_REG_LIQUID\n"
    "    bool is_adaptive = I.c2.z < -0.5;\n"
    "    bool is_dark = (!is_clear && luma(col.rgb) < 0.35);\n"
    "#else\n"
    "    bool is_adaptive = false;\n"
    "    bool is_dark = false;\n"
    "#endif\n"
    "#if MB_HAS_CLEAR_LIQUID\n"
    "    float clearVeil = is_clear ? smoothstep(0.005, 0.102, col.a) : 0.0;\n"
    "    float droplet = is_clear ? (1.0 - clearVeil) : 0.0;\n"
    "#else\n"
    "    float clearVeil = 0.0;\n"
    "#endif\n"
    "#if MB_HAS_DROPLET\n"
    "#if MB_SINGLE_LIQUID\n"
    "    bool is_drop = (droplet > 0.001);\n"
    "#else\n"
    "    bool is_drop = (droplet > 0.001) && (k <= 0.0);\n"
    "#endif\n"
    "#endif\n"
    "    float inward = max(-d, 0.0);\n"
    "    // Negative bezel opts into whole-aperture medial-spine convex-dome minification;\n"
    "    // abs(I.c2.y) intentionally keeps |bezel| as the interior fog/bevel-shadow width.\n"
    "    bool convexDome = (I.c2.y < 0.0);\n"
    "    float rawBevel = abs(I.c2.y);\n"
    "    float rawAmount = max(I.pd.y, 0.0);\n"
    "    float colChroma = max(max(col.r, col.g), col.b) - min(min(col.r, col.g), col.b);\n"
    "    float solidFade = 1.0 - smoothstep(0.88, 0.99, col.a);\n"
    "    float lensScale = min(1.0, halfMinor / max(rawBevel, 0.001));\n"
    "    float clearBevel = min(rawBevel * lensScale, halfMinor * 0.72);\n"
    "    float clearAmount = min(rawAmount * lensScale, halfMinor * 0.58);\n"
    "    float regBevel = min(rawBevel * 0.90, 0.58 * halfMinor);\n"
    "    float regAmount = min(rawAmount * 0.96, 0.88 * halfMinor);\n"
    "    float bevel = lerp(clearBevel, regBevel, regMix);\n"
    "    float amount = lerp(clearAmount, regAmount, regMix);\n"
    "    float2 surfaceNormal = float2(0.0, 0.0);\n"
    "    float shortening = 0.0;\n"
    "    float2 disp = float2(0.0, 0.0);\n"
    "#if MB_HAS_DROPLET\n"
    "    bool need_grad = (inward < max(bevel, 23.0)) || (ext_cov > 0.0) || is_drop;\n"
    "#else\n"
    "    bool need_grad = (inward < max(bevel, 23.0)) || (ext_cov > 0.0);\n"
    "#endif\n"
    "    [branch] if (need_grad) {\n"
    "      [branch] if (analytic_grad) {\n"
    "        surfaceNormal = a_normal;\n"
    "        shortening = 1.0;\n"
    "      } else {\n"
    "        float e = 0.5;\n"
    "#if MB_SINGLE_LIQUID\n"
    "        float2 sdfGrad = float2(0.0, 0.0);\n"
    "        [loop] for (int gi = 0; gi < 4; gi++) {\n"
    "          float2 dp = (gi == 0) ? float2(e, 0.0) : ((gi == 1) ? float2(-e, 0.0) : ((gi == 2) ? float2(0.0, e) : float2(0.0, -e)));\n"
    "#if MB_HAS_TAIL\n"
    "          float sv = sd_liquid_single(p + dp, I.rect, s_rr, k);\n"
    "#else\n"
    "          float sv = sd_rr(p + dp, I.rect, s_rr);\n"
    "#endif\n"
    "          sdfGrad += (gi == 0) ? float2(sv, 0.0) : ((gi == 1) ? float2(-sv, 0.0) : ((gi == 2) ? float2(0.0, sv) : float2(0.0, -sv)));\n"
    "        }\n"
    "        sdfGrad /= (2.0 * e);\n"
    "#else\n"
    "        float2 sdfGrad;\n"
    "        [branch] if (k <= 0.0) {\n"
    "          sdfGrad = float2(0.0, 0.0);\n"
    "          [loop] for (int gi = 0; gi < 4; gi++) {\n"
    "            float2 dp = (gi == 0) ? float2(e, 0.0) : ((gi == 1) ? float2(-e, 0.0) : ((gi == 2) ? float2(0.0, e) : float2(0.0, -e)));\n"
    "            float sv = sd_liquid_single(p + dp, I.rect, s_rr, k);\n"
    "            sdfGrad += (gi == 0) ? float2(sv, 0.0) : ((gi == 1) ? float2(-sv, 0.0) : ((gi == 2) ? float2(0.0, sv) : float2(0.0, -sv)));\n"
    "          }\n"
    "          sdfGrad /= (2.0 * e);\n"
    "        } else {\n"
    "          sdfGrad = float2(\n"
    "            sd_group(p + float2(e, 0.0), k) - sd_group(p - float2(e, 0.0), k),\n"
    "            sd_group(p + float2(0.0, e), k) - sd_group(p - float2(0.0, e), k)\n"
    "          ) / (2.0 * e);\n"
    "        }\n"
    "#endif\n"
    "        float gradLen = length(sdfGrad);\n"
    "        surfaceNormal = gradLen > 0.0001 ? sdfGrad / gradLen : float2(0.0, 0.0);\n"
    "        shortening = sqrt(saturate(gradLen));\n"
    "      }\n"
    "      if (!convexDome && inward < bevel && bevel > 0.001 && amount > 0.0) {\n"
    "        float bevelX = 1.0 - saturate(inward / bevel);\n"
    "        // iOS 27.0 Glass::clear() inverted-refraction caustic spans ~73% of 14pt bevel (2.20x rawAmount).\n"
    "        float clearVeilR = smoothstep(0.005, 0.102, col.a) * (1.0 - smoothstep(0.001, 0.008, abs(I.prm.w))) * (1.0 - regMix);\n"
    "        float clearBevelX = pow(bevelX, lerp(1.0, 0.78, clearVeilR));\n"
    "        float clearAmt = amount * lerp(1.0, 2.20, clearVeilR);\n"
    "        float clearMag = clearAmt * (1.0 - sqrt(max(1.0 - clearBevelX * clearBevelX, 0.0))) * shortening;\n"
    "        float regMag = amount * (1.0 - sqrt(max(1.0 - bevelX * bevelX, 0.0))) * shortening;\n"
    "        float mag = lerp(clearMag, regMag, regMix);\n"
    "        disp = surfaceNormal * (-mag);\n"
    "      }\n"
    "    }\n"
    "    if (convexDome && rawAmount > 0.0) {\n"
    "      float domeR = max(halfMinor, 1.0);\n"
    "      float sl = length(extSpineVec);\n"
    "      float rFrac = saturate(sl / domeR);\n"
    "      float2 domeDir = sl > 0.0001 ? (extSpineVec / sl) : float2(0.0, 0.0);\n"
    "      disp = domeDir * min(rawAmount, domeR * 0.70) * (0.35 * rFrac + 0.65 * rFrac * rFrac);\n"
    "    }\n"
    "    int dropRole = (I.prm.w <= -8.0) ? (int)floor((-I.prm.w + 4.0) / 16.0) : 0;\n"
    "    float rawZoomDelta = (I.prm.w <= -8.0) ? ((-I.prm.w) - (float)dropRole * 16.0) : ((I.prm.w < 0.0) ? (-I.prm.w) : 0.0);\n"
    "    float lensZoom = clamp(1.0 + rawZoomDelta, 1.0, 3.0);\n"
    "    float2 sampleBase = p;\n"
    "    if (lensZoom > 1.0001) {\n"
    "#if MB_SINGLE_LIQUID\n"
    "      float2 zoomC = I.rect.xy + I.rect.zw * 0.5;\n"
    "#else\n"
    "      float2 zoomC = (k <= 0.0) ? (I.rect.xy + I.rect.zw * 0.5) : ((ggb.xy + ggb.zw) * 0.5);\n"
    "#endif\n"
    "      float zoomMask = (dropRole == 4) ? smoothstep(0.22, 0.52, inward / halfMinor) : 1.0;\n"
    "      float invZoom = lerp(1.0, 1.0 / lensZoom, zoomMask);\n"
    "      sampleBase = zoomC + (p - zoomC) * invZoom;\n"
    "    }\n"
    "#if MB_HAS_CLEAR_LIQUID\n"
    "    bool isRoleTab = (dropRole == 4);\n"
    "#endif\n"
    "#if MB_HAS_DROPLET\n"
    "    bool isRoleSlid = (dropRole == 1);\n"
    "    bool isRoleSw = (dropRole == 2);\n"
    "    bool isRoleSeg = (dropRole == 3);\n"
    "    bool isRoleLoupe = (dropRole == 5);\n"
    "    bool isModernDrop = is_drop && (dropRole >= 1) && (dropRole <= 5);\n"
    "    float snellSLip = 0.0;\n"
    "    float snellDmag = 0.0;\n"
    "    float dropHairline = 0.0;\n"
    "    float pressAmt = 0.0;\n"
    "    float menAA = 0.0;\n"
    "    float tabRimS = 0.0;\n"
    "    if (is_drop) {\n"
    "      pressAmt = saturate(I.c2.x);\n"
    "      dropHairline = (1.0 - smoothstep(0.18, 0.62, inward)) * pressAmt;\n"
    "      if (isModernDrop) {\n"
    "        float2 sn = mb_droplet_snell(inward, rawAmount, halfMinor, dropRole, 1.52);\n"
    "        snellSLip = sn.y;\n"
    "        snellDmag = clamp(sn.x * shortening, -halfMinor, halfMinor);\n"
    "        float2 dropDisp = surfaceNormal * snellDmag;\n"
    "        if (isRoleSlid && snellSLip > 0.6 && pressAmt > 0.001) {\n"
    "          menAA = 0.35 * smoothstep(0.6, 2.0, snellSLip) * pressAmt * droplet;\n"
    "        }\n"
    "        disp = lerp(disp, dropDisp, droplet);\n"
    "      } else {\n"
    "        float bevelX = (bevel > 0.001) ? (1.0 - saturate(inward / bevel)) : 0.0;\n"
    "        float2 paraxialDisp = -surfaceNormal * (bevelX * bevelX * 3.6 * pressAmt);\n"
    "        float2 dropDisp = lerp(paraxialDisp, surfaceNormal * 0.85, dropHairline);\n"
    "        float dLen = length(dropDisp);\n"
    "        if (dLen > halfMinor) dropDisp *= (halfMinor / dLen);\n"
    "        disp = lerp(disp, dropDisp, droplet);\n"
    "      }\n"
    "    }\n"
    "    float3 refractColor;\n"
    "    if (isModernDrop) {\n"
    "      // Lifted tab-bar lens (role 4, chroma > 0.04), fitted directly to real iOS 27.0 _UILiquidLensView 3x captures:\n"
    "      // - Backdrop pass uses pure isotropic zero-at-boundary strictly-monotonic bell magBell (0 at rimD=0 -> +5.3pt\n"
    "      //   peak at rimD=7.8pt -> 0 at rimD=17.5pt; max slope < 1.0): guarantees C0 zero-gap upward/downward tab-bar\n"
    "      //   border junction and exact 0.000pt flat crystal interior (rimD >= 17.5pt). Active icons sit above in their\n"
    "      //   own content_lens (kind == 8) pass for pure outward contour magnification.\n"
    "      // - Refined subtle chromatic dispersion: silky pastel prism on top/bottom lips, whisper-light on curved sides.\n"
    "      float rimS = isRoleTab ? clamp((abs(I.pd.z) - 0.04) / 0.12, 0.0, 1.0) * droplet : 0.0;\n"
    "      tabRimS = rimS;\n"
    "      float rimW = (rimS > 0.0 && pressAmt > 0.001 && d < 0.25) ? 1.0 - smoothstep(-0.25, 0.25, d) : 0.0;\n"
    "      if (rimW > 0.0) {\n"
    "        float rimHs = halfMinor / 36.6;\n"
    "        float rimD = inward / max(rimHs, 0.001);\n"
    "#if MB_SINGLE_LIQUID\n"
    "        float2 rimLo = I.rect.xy;\n"
    "        float2 rimHi = I.rect.xy + I.rect.zw;\n"
    "#else\n"
    "        float2 rimLo = (k <= 0.0) ? I.rect.xy : ggb.xy;\n"
    "        float2 rimHi = (k <= 0.0) ? (I.rect.xy + I.rect.zw) : ggb.zw;\n"
    "#endif\n"
    "        float2 rimOut = p - (rimLo + rimHi) * 0.5;\n"
    "        float rimOutL = length(rimOut);\n"
    "        float2 rimNv = rimOutL > 0.001 ? normalize(lerp(surfaceNormal, rimOut / rimOutL, 0.3)) : surfaceNormal;\n"
    "        float2 rimT = float2(rimNv.y, -rimNv.x);\n"
    "        float uRim = clamp(rimD / 17.5, 0.0, 1.0);\n"
    "        float magBell = (uRim > 0.0 && uRim < 1.0) ? (39.0 * pow(uRim, 1.30) * pow(1.0 - uRim, 1.60)) : 0.0;\n"
    "        float2 rimDisp = rimNv * (magBell * rimHs * pressAmt);\n"
    "        float rimM = clamp(0.115 * rimD - 0.08, 0.0, 1.0);\n"
    "        float2 rimQ0 = p + rimDisp;\n"
    "        float3 rimMid = backdrop(lerp(sampleBase + disp, rimQ0, rimS));\n"
    "        refractColor = rimMid;\n"
    "        if (rimM < 1.0) {\n"
    "          float sideScale = 0.20 + 0.80 * rimNv.y * rimNv.y;\n"
    "          float wR0 = 0.085; float wG0 = 0.380; float wB0 = 0.085;\n"
    "          float3 rimAcc = rimMid * float3(wR0, wG0, wB0);\n"
    "          float sumR = wR0; float sumG = wG0; float sumB = wB0;\n"
    "          for (int rk = 1; rk <= 6; rk++) {\n"
    "            float u = float(rk) / 6.0;\n"
    "            float wO = 0.05 + 0.36 * u;\n"
    "            float wG = max(0.0, 0.24 * (1.0 - u / 0.72));\n"
    "            float tOff = u * 4.9 * sideScale * rimHs * pressAmt;\n"
    "            float nOff = u * 0.42 * sideScale * rimHs * pressAmt;\n"
    "            float2 qA = p + rimDisp + rimNv * nOff + rimT * tOff;\n"
    "            float2 qB = p + rimDisp - rimNv * nOff - rimT * tOff;\n"
    "            float3 cA = backdrop(lerp(sampleBase + disp, qA, rimS));\n"
    "            float3 cB = backdrop(lerp(sampleBase + disp, qB, rimS));\n"
    "            rimAcc += float3(cA.r * wO, (cA.g + cB.g) * wG, cB.b * wO);\n"
    "            sumR += wO; sumG += 2.0 * wG; sumB += wO;\n"
    "          }\n"
    "          rimAcc /= float3(sumR, sumG, sumB);\n"
    "          refractColor = lerp(rimAcc, rimMid, rimM);\n"
    "        }\n"
    "        if (rimW < 1.0) refractColor = lerp(backdrop(sampleBase + disp), refractColor, rimW);\n"
    "      } else if (abs(I.pd.z) > 0.001 && snellSLip > (isRoleLoupe ? 0.05 : 0.15) && pressAmt > 0.001) {\n"
    "        float iorR = isRoleLoupe ? 1.38 : 1.47;\n"
    "        float iorB = isRoleLoupe ? 1.70 : 1.58;\n"
    "        float dispR = mb_droplet_snell(inward, rawAmount, halfMinor, dropRole, iorR).x * shortening;\n"
    "        float dispB = mb_droplet_snell(inward, rawAmount, halfMinor, dropRole, iorB).x * shortening;\n"
    "        float caW = (isRoleLoupe ? smoothstep(0.05, 0.40, snellSLip) : smoothstep(0.15, 1.20, snellSLip)) * clamp(abs(I.pd.z) / 0.04, 0.0, 1.0) * droplet;\n"
    "        float dR = clamp(lerp(snellDmag, dispR, caW), -halfMinor, halfMinor);\n"
    "        float dB = clamp(lerp(snellDmag, dispB, caW), -halfMinor, halfMinor);\n"
    "        float2 dispR2 = lerp(disp, surfaceNormal * dR, droplet);\n"
    "        float2 dispB2 = lerp(disp, surfaceNormal * dB, droplet);\n"
    "        refractColor = float3(\n"
    "          backdrop(sampleBase + dispR2).r,\n"
    "          backdrop(sampleBase + disp).g,\n"
    "          backdrop(sampleBase + dispB2).b\n"
    "        );\n"
    "      } else {\n"
    "        refractColor = backdrop(sampleBase + disp);\n"
    "      }\n"
    "    } else if (inward >= bevel || abs(I.pd.z) * (1.0 - regMix) * amount * scale <= 0.25) {\n"
    "      refractColor = backdrop(sampleBase + disp);\n"
    "    } else {\n"
    "      float ds = I.pd.z * 0.5 * (1.0 - regMix);\n"
    "      refractColor = float3(\n"
    "        backdrop(sampleBase + disp * (1.0 + ds)).r,\n"
    "        backdrop(sampleBase + disp).g,\n"
    "        backdrop(sampleBase + disp * (1.0 - ds)).b\n"
    "      );\n"
    "    }\n"
    "    if (menAA > 0.01) {\n"
    "      float aaOff = isModernDrop ? 0.25 : 0.35;\n"
    "      float2 nOff = surfaceNormal * aaOff;\n"
    "      float2 tOff = float2(-surfaceNormal.y, surfaceNormal.x) * aaOff;\n"
    "      float2 mc = sampleBase + disp;\n"
    "      float3 menAvg = (backdrop(mc + nOff + tOff) + backdrop(mc + nOff - tOff)\n"
    "                     + backdrop(mc - nOff + tOff) + backdrop(mc - nOff - tOff)) * 0.25;\n"
    "      refractColor = lerp(refractColor, menAvg, menAA);\n"
    "    }\n"
    "#else\n"
    "    float3 refractColor;\n"
    "    if (inward >= bevel || abs(I.pd.z) * (1.0 - regMix) * amount * scale <= 0.25) {\n"
    "      refractColor = backdrop(sampleBase + disp);\n"
    "    } else {\n"
    "      float ds = I.pd.z * 0.5 * (1.0 - regMix);\n"
    "      refractColor = float3(\n"
    "        backdrop(sampleBase + disp * (1.0 + ds)).r,\n"
    "        backdrop(sampleBase + disp).g,\n"
    "        backdrop(sampleBase + disp * (1.0 - ds)).b\n"
    "      );\n"
    "    }\n"
    "#endif\n"
    "    float bgA = (gmisc.y > 0.5) ? saturate(backdrop4(sampleBase + disp).a) : 1.0;\n"
    "    float3 emission;\n"
    "    float transmittance;\n"
    "    float lift;\n"
    "    float chromaGain;\n"
    "    float contourStr;\n"
    "    float contourDirAmt;\n"
    "    float bevelShadowStr;\n"
    "    float glintLum;\n"
    "    float glintFaceGain;\n"
    "    float glintVib;\n"
    "    float fogT = 0.0;\n"
    "    float darkAdGlareW = 0.0;\n"
    "    float darkMixSaved = 0.0;\n"
    "    float brightTSaved = 0.0;\n"
    "    float regExtra = 0.0;\n"
    "#if MB_HAS_CLEAR_LIQUID\n"
    "#if MB_HAS_REG_LIQUID\n"
    "    if (is_clear) {\n"
    "#else\n"
    "    {\n"
    "#endif\n"
    "      // iOS 27 clear liquid glass: col.a == 0.0 keeps crystal-clear zero-veil optical lens\n"
    "      // (lifted tab-bar / toggle / slider thumb & loupe), while Glass::clear() (col.a ~ 0.102)\n"
    "      // matches iOS 27.0 (+32/255 emission, 0.95 transmittance, 1.10 chroma, channel clamp).\n"
    "      emission = float3(1.0, 1.0, 1.0) * (0.1255 * clearVeil);\n"
    "      transmittance = lerp(1.0, 0.95, clearVeil);\n"
    "      lift = 0.0;\n"
    "      chromaGain = lerp(1.08, 1.06, clearVeil);\n"
    "      contourStr = 0.0;\n"
    "      contourDirAmt = lerp(0.32, 0.77, clearVeil);\n"
    "      bevelShadowStr = 0.0;\n"
    "      glintLum = lerp(1.85, 1.35, clearVeil);\n"
    "      glintFaceGain = lerp(0.14, 0.25, clearVeil);\n"
    "      glintVib = lerp(2.4, 1.5, clearVeil);\n"
    "    }\n"
    "#endif\n"
    "#if MB_HAS_REG_LIQUID\n"
    "#if MB_HAS_CLEAR_LIQUID\n"
    "    else {\n"
    "#else\n"
    "    {\n"
    "#endif\n"
    "      [branch] if (is_adaptive) {\n"
    "        bool is_inverting = (I.prm.z < 0.0);\n"
    "        float val = I.pd.x;\n"
    "        bool ad_slotted = (I.prm.y > 6.1);\n"
    "        if (gmisc.y > 0.5) val *= bgA;\n"
    "        float baseDens = lerp(0.404, col.a, smoothstep(0.405, 0.46, col.a));\n"
    "        if (is_dark) {\n"
    "          float extra = saturate((baseDens - 0.404) / (1.0 - 0.404));\n"
    "          float denseT = val * solidFade;\n"
    "          fogT = denseT * 0.65;\n"
    "          brightTSaved = 0.0;\n"
    "          regExtra = extra;\n"
    "          float darkPow = pow(extra, 1.00);\n"
    "          float darkCPow = pow(extra, 1.05);\n"
    "          float darkBump = 3.5 * smoothstep(0.0, 0.16, extra) * (1.0 - smoothstep(0.22, 0.38, extra));\n"
    "          float emBase = (34.0 + darkBump) / 255.0;\n"
    "          float3 darkEm = lerp(float3(emBase, emBase, emBase), col.rgb, pow(extra, 1.5));\n"
    "          float darkTrans = lerp(0.59, 0.0, darkPow);\n"
    "          float darkLift = lerp(0.55, 0.0, extra);\n"
    "          float darkChroma = lerp(1.05, 0.0, darkCPow);\n"
    "          emission = darkEm;\n"
    "          transmittance = lerp(darkTrans, min(darkTrans, 0.24), denseT);\n"
    "          lift = lerp(darkLift, 0.10, denseT);\n"
    "          chromaGain = lerp(darkChroma, 0.55, denseT);\n"
    "          darkAdGlareW = (1.0 - extra);\n"
    "          contourStr = 0.88; contourDirAmt = 1.0; bevelShadowStr = 0.036;\n"
    "          glintLum = 1.6; glintFaceGain = 0.0; glintVib = 2.85;\n"
    "        } else if (is_inverting && ad_slotted) {\n"
    "          float darkMix = val * solidFade;\n"
    "          fogT = 0.0;\n"
    "          darkMixSaved = darkMix;\n"
    "          float extra = saturate((baseDens - 0.404) / (1.0 - 0.404));\n"
    "          float lightPow = pow(extra, 1.35);\n"
    "          float lightBaseDens = lerp(0.525, 1.0, lightPow);\n"
    "          float darkDens = baseDens;\n"
    "          float darkExtra = saturate((darkDens - 0.404) / (1.0 - 0.404));\n"
    "          regExtra = lerp(extra, darkExtra, darkMix);\n"
    "          float darkPow = pow(darkExtra, 1.00);\n"
    "          float darkCPow = pow(darkExtra, 1.05);\n"
    "          float darkBump = 3.5 * smoothstep(0.0, 0.16, darkExtra) * (1.0 - smoothstep(0.22, 0.38, darkExtra));\n"
    "          float darkEmBase = (34.0 + darkBump) / 255.0;\n"
    "          float3 lightEm = lerp(float3(253.0 / 255.0, 252.0 / 255.0, 253.0 / 255.0), col.rgb, extra) * lightBaseDens;\n"
    "          float3 darkEm = lerp(float3(darkEmBase, darkEmBase, darkEmBase), float3(32.0 / 255.0, 32.0 / 255.0, 32.0 / 255.0), pow(darkExtra, 1.5));\n"
    "          float lightLift = lerp(0.04, 0.14, smoothstep(0.0, 0.16, extra)) * (1.0 - smoothstep(0.40, 0.95, extra));\n"
    "          emission = lerp(lightEm, darkEm, darkMix);\n"
    "          transmittance = lerp(1.0 - lightBaseDens, lerp(0.59, 0.0, darkPow), darkMix);\n"
    "          lift = lerp(lightLift, lerp(0.55, 0.0, darkExtra), darkMix);\n"
    "          chromaGain = lerp(lerp(1.00, 0.0, lightPow), lerp(1.05, 0.0, darkCPow), darkMix);\n"
    "          contourStr = lerp(0.43, 0.88, darkMix);\n"
    "          contourDirAmt = lerp(0.77, 1.0, darkMix);\n"
    "          bevelShadowStr = 0.036;\n"
    "          glintLum = 1.6; glintFaceGain = 0.0; glintVib = 2.85;\n"
    "        } else {\n"
    "          float denseT = val * solidFade;\n"
    "          fogT = denseT * 0.60;\n"
    "          darkMixSaved = 0.0;\n"
    "          float extra = saturate((baseDens - 0.404) / (1.0 - 0.404));\n"
    "          regExtra = extra;\n"
    "          float lightPow = pow(extra, 1.35);\n"
    "          float lightBaseDens = lerp(0.525, 1.0, lightPow);\n"
    "          float lightDens = lerp(lightBaseDens, max(lightBaseDens, 0.74), denseT);\n"
    "          float lightLift = lerp(0.04, 0.14, smoothstep(0.0, 0.16, extra)) * (1.0 - smoothstep(0.40, 0.95, extra));\n"
    "          emission = lerp(float3(253.0 / 255.0, 252.0 / 255.0, 253.0 / 255.0), col.rgb, extra) * lightDens;\n"
    "          transmittance = 1.0 - lightDens;\n"
    "          lift = lightLift * (1.0 - 0.5 * denseT);\n"
    "          chromaGain = lerp(lerp(1.00, 0.0, lightPow), 0.55, denseT);\n"
    "          contourStr = 0.43;\n"
    "          contourDirAmt = 0.77;\n"
    "          bevelShadowStr = 0.036;\n"
    "          glintLum = 1.6; glintFaceGain = 0.0; glintVib = 2.85;\n"
    "        }\n"
    "      } else if (is_dark) {\n"
    "        float darkDens = lerp(0.404, col.a, smoothstep(0.405, 0.46, col.a));\n"
    "        float extra = saturate((darkDens - 0.404) / (1.0 - 0.404));\n"
    "        regExtra = extra;\n"
    "        float darkPow = pow(extra, 1.00);\n"
    "        float darkCPow = pow(extra, 1.05);\n"
    "        float darkBump = 3.5 * smoothstep(0.0, 0.16, extra) * (1.0 - smoothstep(0.22, 0.38, extra));\n"
    "        float emBase = (34.0 + darkBump) / 255.0;\n"
    "        emission = lerp(float3(emBase, emBase, emBase), col.rgb, pow(extra, 1.5));\n"
    "        transmittance = lerp(0.59, 0.0, darkPow);\n"
    "        lift = lerp(0.55, 0.0, extra);\n"
    "        chromaGain = lerp(1.05, 0.0, darkCPow);\n"
    "        contourStr = 0.88; contourDirAmt = 1.0; bevelShadowStr = 0.036;\n"
    "        glintLum = 1.6; glintFaceGain = 0.0; glintVib = 2.85;\n"
    "      } else {\n"
    "        float baseDens = lerp(0.404, col.a, smoothstep(0.405, 0.46, col.a));\n"
    "        float extra = saturate((baseDens - 0.404) / (1.0 - 0.404));\n"
    "        regExtra = extra;\n"
    "        float lightPow = pow(extra, 1.35);\n"
    "        float lightDens = lerp(0.525, 1.0, lightPow);\n"
    "        emission = lerp(float3(253.0 / 255.0, 252.0 / 255.0, 253.0 / 255.0), col.rgb, extra) * lightDens;\n"
    "        transmittance = 1.0 - lightDens;\n"
    "        lift = lerp(0.04, 0.14, smoothstep(0.0, 0.16, extra)) * (1.0 - smoothstep(0.40, 0.95, extra));\n"
    "        chromaGain = lerp(1.00, 0.0, lightPow);\n"
    "        contourStr = 0.43; contourDirAmt = 0.77; bevelShadowStr = 0.036;\n"
    "        glintLum = 1.6; glintFaceGain = 0.0; glintVib = 2.85;\n"
    "      }\n"
    "    }\n"
    "    [branch] if (regMix > 0.001 && fogT > 0.001) {\n"
    "      float2 fc = sampleBase + disp;\n"
    "      float rD = lerp(3.2, 4.2, fogT);\n"
    "      float3 s1 = backdrop(fc + float2( rD,  rD));\n"
    "      float3 s2 = backdrop(fc + float2(-rD,  rD));\n"
    "      float3 s3 = backdrop(fc + float2( rD, -rD));\n"
    "      float3 s4 = backdrop(fc + float2(-rD, -rD));\n"
    "      float3 lowC = (refractColor * 2.0 + s1 + s2 + s3 + s4) * (1.0 / 6.0);\n"
    "      float interior = (bevel > 0.001) ? smoothstep(0.30 * bevel, 0.85 * bevel, inward) : 1.0;\n"
    "      float dampW = interior * (fogT * 0.72) * regMix;\n"
    "      refractColor = lerp(refractColor, lowC, dampW);\n"
    "    }\n"
    "    if (regMix > 0.0 && regMix < 1.0) {\n"
    "      emission = lerp(float3(0.1255, 0.1255, 0.1255), emission, regMix);\n"
    "      transmittance = lerp(0.95, transmittance, regMix);\n"
    "      lift = lerp(0.0, lift, regMix);\n"
    "      chromaGain = lerp(1.06, chromaGain, regMix);\n"
    "      contourStr = lerp(0.0, contourStr, regMix);\n"
    "      contourDirAmt = lerp(0.77, contourDirAmt, regMix);\n"
    "      bevelShadowStr = lerp(0.0, bevelShadowStr, regMix);\n"
    "      glintLum = lerp(1.35, glintLum, regMix);\n"
    "      glintFaceGain = lerp(0.25, glintFaceGain, regMix);\n"
    "      glintVib = lerp(1.5, glintVib, regMix);\n"
    "    }\n"
    "    float3 rawRefractColor = refractColor;\n"
    "    float3 extRimEnv = refractColor;\n"
    "    float extRimValid = 0.0;\n"
    "    float extBlurT = 0.0;\n"
    "    float extDensFade = 1.0 - smoothstep(0.35, 0.85, regExtra);\n"
    "    float extRadLen = length(extSpineVec);\n"
    "    float2 extRadDir = extRadLen > 0.001 ? extSpineVec / extRadLen : float2(0.0, 1.0);\n"
    "    [branch] if (regMix > 0.001 && solidFade > 0.001 && extDensFade > 0.001 && colChroma < 0.16 && inward < 76.0) {\n"
    "      float extBlur = max(I.prm.w, 0.0);\n"
    "      float extRefrSigned = min(I.pd.y, I.pd.y * (1.0 + abs(I.pd.z)));\n"
    "      float extRefrGate = smoothstep(-1.0, 0.0, I.pd.y);\n"
    "      float extMaxReach = max(3.0 * extBlur + extRefrSigned - 2.0, 0.0) * extRefrGate;\n"
    "      [branch] if (extMaxReach > 1.0) {\n"
    "        extBlurT = smoothstep(2.0, 10.0, extBlur);\n"
    "        float extBaseValid = smoothstep(1.0, 4.0, extMaxReach) * extDensFade * extRefrGate;\n"
    "        float extTintGate = 1.0 - smoothstep(0.08, 0.16, colChroma);\n"
    "        float diffTail = exp(-max(inward - 2.0, 0.0) / 30.0) * (1.0 - smoothstep(52.0, 76.0, inward));\n"
    "        float radCenterGate = smoothstep(0.18, 0.55, extRadLen / max(halfMinor, 1.0));\n"
    "        float wideGate = smoothstep(4.0, 10.0, extBlur) * smoothstep(24.0, 48.0, halfMinor) * diffTail * radCenterGate;\n"
    "        [branch] if (wideGate > 0.001) {\n"
    "          float2 rDir = extRadDir;\n"
    "          float2 tDir = float2(-rDir.y, rDir.x);\n"
    "          float dOutNear = inward + min(lerp(10.0, 22.0, extBlurT), extMaxReach * 0.60);\n"
    "          float dOutFar  = inward + min(lerp(18.0, 40.0, extBlurT), extMaxReach * 0.88);\n"
    "          float spread   = min(14.0 + 0.36 * inward, extMaxReach * 0.45);\n"
    "          float dBack    = min(lerp(10.0, 22.0, extBlurT), extMaxReach * 0.45);\n"
    "          float3 wNear = backdrop(p + rDir * dOutNear);\n"
    "          float3 wFarL = backdrop(p + rDir * dOutFar - tDir * spread);\n"
    "          float3 wFarR = backdrop(p + rDir * dOutFar + tDir * spread);\n"
    "          float3 wBack = backdrop(p - rDir * dBack);\n"
    "          float3 wideAmb = wNear * 0.24 + (wFarL + wFarR) * 0.32 + wBack * 0.12;\n"
    "          float ambDelta = smoothstep(0.008, 0.052, length(wideAmb - refractColor));\n"
    "          float ambY = luma(wideAmb);\n"
    "          float3 ambCh = wideAmb - ambY.xxx;\n"
    "          float ambChLen = length(ambCh);\n"
    "          float refY = luma(refractColor);\n"
    "          float refChLen = length(refractColor - refY.xxx);\n"
    "          float neutralRefGate = 1.0 - smoothstep(0.06, 0.16, refChLen);\n"
    "          float regDarkAmb = is_dark ? (1.0 - brightTSaved) : darkMixSaved;\n"
    "          float lightHeadroom = min(refY + 0.036 * diffTail * smoothstep(0.01, 0.08, ambChLen) * neutralRefGate, lerp(0.995, 0.945, smoothstep(0.015, 0.08, ambChLen)));\n"
    "          float lightAmbY = clamp(lightHeadroom, 0.0, 0.995);\n"
    "          float3 lightAmbD = ambCh * lerp(1.00, 1.48, diffTail * neutralRefGate);\n"
    "          float sLA = 1.0;\n"
    "          if (lightAmbD.r > 0.0001) sLA = min(sLA, (1.0 - lightAmbY) / lightAmbD.r); else if (lightAmbD.r < -0.0001) sLA = min(sLA, lightAmbY / (-lightAmbD.r));\n"
    "          if (lightAmbD.g > 0.0001) sLA = min(sLA, (1.0 - lightAmbY) / lightAmbD.g); else if (lightAmbD.g < -0.0001) sLA = min(sLA, lightAmbY / (-lightAmbD.g));\n"
    "          if (lightAmbD.b > 0.0001) sLA = min(sLA, (1.0 - lightAmbY) / lightAmbD.b); else if (lightAmbD.b < -0.0001) sLA = min(sLA, lightAmbY / (-lightAmbD.b));\n"
    "          float3 lightAmbTarget = saturate(lightAmbY.xxx + lightAmbD * saturate(sLA));\n"
    "          float darkAmbY = clamp(lerp(refY, ambY, 0.65) + 0.024 * diffTail * smoothstep(0.01, 0.08, ambChLen), 0.0, 0.995);\n"
    "          float3 darkAmbD = ambCh * lerp(0.90, 1.12, diffTail);\n"
    "          float sDA = 1.0;\n"
    "          if (darkAmbD.r > 0.0001) sDA = min(sDA, (1.0 - darkAmbY) / darkAmbD.r); else if (darkAmbD.r < -0.0001) sDA = min(sDA, darkAmbY / (-darkAmbD.r));\n"
    "          if (darkAmbD.g > 0.0001) sDA = min(sDA, (1.0 - darkAmbY) / darkAmbD.g); else if (darkAmbD.g < -0.0001) sDA = min(sDA, darkAmbY / (-darkAmbD.g));\n"
    "          if (darkAmbD.b > 0.0001) sDA = min(sDA, (1.0 - darkAmbY) / darkAmbD.b); else if (darkAmbD.b < -0.0001) sDA = min(sDA, darkAmbY / (-darkAmbD.b));\n"
    "          float3 darkAmbTarget = saturate(darkAmbY.xxx + darkAmbD * saturate(sDA));\n"
    "          float3 ambTarget = lerp(lightAmbTarget, darkAmbTarget, regDarkAmb);\n"
    "          float ambStr = lerp(0.48, 0.30, regDarkAmb) * neutralRefGate;\n"
    "          float ambW = ambStr * wideGate * extBaseValid * extTintGate * solidFade * regMix * ambDelta * bgA;\n"
    "          refractColor = lerp(refractColor, ambTarget, ambW);\n"
    "        }\n"
    "        [branch] if (need_grad && inward < 1.3) {\n"
    "          float2 rimDirRaw = lerp(surfaceNormal, extRadDir, 0.36 * extBlurT);\n"
    "          float rimDirLen = length(rimDirRaw);\n"
    "          float2 rimDir = rimDirLen > 0.001 ? rimDirRaw / rimDirLen : surfaceNormal;\n"
    "          float2 pEdge = p + surfaceNormal * inward;\n"
    "          float dRimNear = min(lerp(6.5, 18.0, extBlurT), extMaxReach);\n"
    "          float dRimFar  = min(lerp(10.0, 38.0, extBlurT), extMaxReach);\n"
    "          float3 rNear = backdrop(pEdge + rimDir * dRimNear);\n"
    "          float3 rFar  = backdrop(pEdge + rimDir * dRimFar);\n"
    "          extRimEnv = lerp(rNear, rFar, lerp(0.42, 0.72, extBlurT));\n"
    "          extRimValid = extBaseValid * shortening * bgA;\n"
    "        }\n"
    "      }\n"
    "    }\n"
    "    float tintDarkEnv = (1.0 - smoothstep(0.18, 0.55, luma(refractColor))) * bgA;\n"
    "    float regDarkContour = tintDarkEnv * max(is_dark ? 1.0 : darkMixSaved, smoothstep(0.08, 0.16, colChroma));\n"
    "    float regExtContour = lerp(0.34, 0.85, regDarkContour) * solidFade;\n"
    "    contourStr = lerp(contourStr, regExtContour, regMix);\n"
    "#endif\n"
    "    float Y = luma(refractColor);\n"
    "    float transLum = saturate(Y * (1.0 + lift * (1.0 - Y)));\n"
    "    float Lt = saturate(transLum * transmittance);\n"
    "    float darkKneeW = 0.0;\n"
    "    float baseLum = Lt;\n"
    "    float kneeScale = 1.0;\n"
    "#if MB_HAS_REG_LIQUID\n"
    "    float regDarkOpt = is_dark ? 1.0 : darkMixSaved;\n"
    "    // Symmetric monotonic p=4 gentle-knee for non-adaptive Regular overlays (extra > 0.09, e.g. 0x80 Menu/Alert, 0xCC Sheet/Drawer):\n"
    "    // - Dark overlays (regDarkOpt=1): caps Lt at Lcap=0.295*(1-regExtra) (0x80 Lcap=0.247 -> pure white ~99/255, gray97 ~89/255 vs native 86) while softer chroma knee preserves vivid iOS 27.0 color bleed.\n"
    "    // - Light overlays (regDarkOpt=0): floors darkness D=max(transmittance-Lt,0) at Dcap=0.205 -> pure black ~202/255 with continuous grayscale translucency.\n"
    "    // Branchless C1 blend: strictly monotonic in Y and col.a, zero change to 0x67 controls (at frost=0, normal contrast) or adaptive glass.\n"
    "    float overlayKnee = smoothstep(0.09, 0.16, regExtra) * regMix * (is_adaptive ? 0.0 : 1.0);\n"
    "    darkKneeW = overlayKnee * regDarkOpt;\n"
    "    [branch] if (overlayKnee > 0.0) {\n"
    "      float lightKneeW = overlayKnee * (1.0 - regDarkOpt) * bgA;\n"
    "      float kt = transLum * 2.0;\n"
    "      float kt2 = kt * kt;\n"
    "      float kDenom = 1.0 + kt2 * kt2;\n"
    "      float kInv = pow(kDenom, -0.25);\n"
    "      float Lc = Lt * kInv;\n"
    "      float D = max(transmittance - Lt, 0.0);\n"
    "      float dt = D / 0.205;\n"
    "      float dt2 = dt * dt;\n"
    "      float dInv = pow(1.0 + dt2 * dt2, -0.25);\n"
    "      float Dc = D * dInv;\n"
    "      baseLum = Lt + (Lc - Lt) * darkKneeW + (max(transmittance - Dc, 0.0) - Lt) * lightKneeW;\n"
    "      float darkKS = pow(kDenom, -0.075);\n"
    "      kneeScale = 1.0 + (darkKS - 1.0) * darkKneeW + (dInv - 1.0) * lightKneeW;\n"
    "    }\n"
    "#endif\n"
    "    float3 chromaVec = (refractColor - Y.xxx) * (chromaGain * abs(I.prm.z) * kneeScale);\n"
    "#if MB_HAS_REG_LIQUID\n"
    "    if (darkAdGlareW > 0.001) {\n"
    "      if (baseLum > 0.18) {\n"
    "        float over = baseLum - 0.18;\n"
    "        float capped = 0.18 + 0.115 * (over / (over + 0.115));\n"
    "        float newLum = lerp(baseLum, capped, darkAdGlareW);\n"
    "        chromaVec *= (newLum / max(baseLum, 0.0001));\n"
    "        baseLum = newLum;\n"
    "      }\n"
    "      float3 testRaw = emission + baseLum.xxx + chromaVec;\n"
    "      float peak = max(testRaw.r, max(testRaw.g, testRaw.b));\n"
    "      if (peak > 0.44) {\n"
    "        float lum0 = luma(emission) + baseLum;\n"
    "        float s = saturate((0.44 - lum0) / max(peak - lum0, 0.0001));\n"
    "        chromaVec *= lerp(1.0, s, darkAdGlareW);\n"
    "      }\n"
    "    }\n"
    "#endif\n"
    "    float3 transmittedColor = baseLum.xxx + chromaVec;\n"
    "    float3 rawBase = emission + transmittedColor;\n"
    "    // Exact Wave 3 legacy mapping for zero-veil lenses (col.a == 0); channel-clamped saturation for Clear glass\n"
    "    float maxC = max(rawBase.r, max(rawBase.g, rawBase.b));\n"
    "    float3 legacyBase = rawBase;\n"
    "    if (maxC > 1.0) {\n"
    "      float lumL = clamp(luma(emission) + baseLum, 0.0, 0.999);\n"
    "      float sL = saturate((1.0 - lumL) / max(maxC - lumL, 0.0001));\n"
    "      legacyBase = lumL.xxx + (rawBase - lumL.xxx) * sL;\n"
    "    }\n"
    "    legacyBase = saturate(legacyBase);\n"
    "    float clearClampW = smoothstep(0.005, 0.102, col.a);\n"
    "    float3 baseColor = lerp(legacyBase, saturate(rawBase), clearClampW);\n"
    "#if MB_HAS_REG_LIQUID\n"
    "    if (regMix > 0.001 && (maxC > 1.0 || min(rawBase.r, min(rawBase.g, rawBase.b)) < 0.0)) {\n"
    "      float lumR = clamp(luma(emission) + baseLum, 0.001, 0.999);\n"
    "      float3 dC = rawBase - lumR.xxx;\n"
    "      float s = 1.0;\n"
    "      if (dC.r > 0.0001) s = min(s, (1.0 - lumR) / dC.r);\n"
    "      else if (dC.r < -0.0001) s = min(s, lumR / (-dC.r));\n"
    "      if (dC.g > 0.0001) s = min(s, (1.0 - lumR) / dC.g);\n"
    "      else if (dC.g < -0.0001) s = min(s, lumR / (-dC.g));\n"
    "      if (dC.b > 0.0001) s = min(s, (1.0 - lumR) / dC.b);\n"
    "      else if (dC.b < -0.0001) s = min(s, lumR / (-dC.b));\n"
    "      float3 regProjected = saturate(lumR.xxx + dC * saturate(s));\n"
    "      float projMix = lerp(0.25, lerp(0.08, 0.35, regDarkOpt), smoothstep(0.08, 0.16, regExtra));\n"
    "      float3 regMapped = lerp(saturate(rawBase), regProjected, projMix);\n"
    "      baseColor = lerp(baseColor, regMapped, regMix);\n"
    "    }\n"
    "#endif\n"
    "    float holeTrans = is_dark ? min(transmittance, lerp(0.295, 0.247, darkKneeW)) : transmittance;\n"
    "    float ga = (gmisc.y > 0.5) ? (1.0 - (1.0 - bgA) * saturate(holeTrans)) : 1.0;\n"
    "    // Honor explicit chromatic tints (non-neutral) if a caller requests colored liquid glass\n"
    "#if MB_HAS_TAIL\n"
    "    bool isTailBubble = (k < -0.5);\n"
    "#else\n"
    "    bool isTailBubble = false;\n"
    "#endif\n"
    "    float prominentT = smoothstep(0.81, 0.85, col.a);\n"
    "    if (colChroma > 0.08 && col.a > 0.001) {\n"
    "      float tintW = col.a <= 0.40\n"
    "        ? col.a * 1.15\n"
    "        : lerp(0.46, 0.98, smoothstep(0.40, 0.58, col.a));\n"
    "      float3 prominentBase = lerp(baseColor, col.rgb, tintW);\n"
    "      float prominentGa = lerp(ga, 1.0, tintW);\n"
    "#if MB_HAS_TAIL\n"
    "      if (isTailBubble && prominentT < 0.999) {\n"
    "        float tClear = 1.0 - smoothstep(0.54, 0.60, col.a);\n"
    "        float3 refChroma = refractColor - Y.xxx;\n"
    "        float3 clearGlass = saturate(col.rgb * (0.635 + 0.375 * saturate(Y)) + refChroma * 0.24);\n"
    "        float regTintW = (col.a <= 0.65)\n"
    "          ? clamp(col.a * (0.67 / 0.65), 0.0, 0.67)\n"
    "          : lerp(0.67, 0.99, saturate((col.a - 0.65) / 0.15));\n"
    "        float3 darkFrost = float3(34.0 / 255.0, 34.0 / 255.0, 34.0 / 255.0) + refractColor * 0.59;\n"
    "        float3 lightFrost = float3(253.0 / 255.0, 253.0 / 255.0, 253.0 / 255.0) * 0.525 + refractColor * 0.475;\n"
    "        float3 frostedBase = lerp(darkFrost, lightFrost, smoothstep(0.20, 0.65, Y));\n"
    "        float3 regGlass = saturate(lerp(frostedBase, col.rgb, regTintW) + refChroma * lerp(0.14, 0.06, saturate((col.a - 0.65) / 0.15)));\n"
    "        float3 glassColor = lerp(regGlass, clearGlass, tClear);\n"
    "        float glassGa = lerp(ga, 1.0, saturate(lerp(regTintW, col.a * 1.40, tClear)));\n"
    "        baseColor = lerp(glassColor, prominentBase, prominentT);\n"
    "        ga = lerp(glassGa, prominentGa, prominentT);\n"
    "      } else {\n"
    "        baseColor = prominentBase;\n"
    "        ga = prominentGa;\n"
    "      }\n"
    "#else\n"
    "      baseColor = prominentBase;\n"
    "      ga = prominentGa;\n"
    "#endif\n"
    "    }\n"
    "    float spot = 0.0;\n"
    "    if (spot_raw > 0.5) {\n"
    "      float q = spot_raw - 1.0;\n"
    "      float qx = floor(q * 0.000244140625);\n"
    "      float qy = q - qx * 4096.0;\n"
    "      float2 gp = I.rect.xy + float2(qx * 0.5 - 256.0, qy * 0.5 - 256.0);\n"
    "      float gr = max(min(I.rect.z, I.rect.w) * 1.5, 64.0);\n"
    "      spot = 1.0 - smoothstep(gr * 0.1, gr, length(p - gp));\n"
    "      float spotAmt = ((isTailBubble && colChroma > 0.08 && prominentT < 0.999) ? 0.16 : 0.08) * spot;\n"
    "      baseColor = saturate(baseColor + spotAmt.xxx);\n"
    "    }\n"
    "    float2 rn = float2(0.0, 0.0);\n"
    "    float tangency = 0.0;\n"
    "    [branch] if (need_grad) {\n"
    "      float2 la = gmisc.zw;\n"
    "      rn = float2(\n"
    "        surfaceNormal.x * la.x + surfaceNormal.y * la.y,\n"
    "        -surfaceNormal.x * la.y + surfaceNormal.y * la.x\n"
    "      );\n"
    "      tangency = abs(rn.x);\n"
    "    }\n"
    "    float3 result = baseColor;\n"
    "    // (a) Inner bevel shadow (subtracts only transmittedColor; lightFacing = -rn.y)\n"
    "    if (bevelShadowStr >= 0.001 && inward < 23.0) {\n"
    "      float lightFacing = -rn.y;\n"
    "      float shadowShift = 6.0 * lightFacing;\n"
    "      float penumbra = 2.0 * shadowShift;\n"
    "      float bevelLeading = penumbra > 0.001 ? smoothstep(0.0, penumbra, inward) : 1.0;\n"
    "      float bevelFalloff = 1.0 - smoothstep(0.0, 16.0, inward - shadowShift);\n"
    "      float wrappedFacing = smoothstep(0.0, 1.0, lightFacing * 0.5 + 0.5);\n"
    "      float bevelDir = lerp(1.0, wrappedFacing, 0.5);\n"
    "      float bevelShadow = saturate(bevelLeading * bevelFalloff * bevelDir * bevelShadowStr);\n"
    "      result = max(result - transmittedColor * bevelShadow, float3(0.0, 0.0, 0.0));\n"
    "    }\n"
    "    // (b) Glint (clear glass top/bottom specular rim + unified bevel wall for Glass::clear)\n"
    "    float clearVeilC = smoothstep(0.005, 0.102, col.a);\n"
    "    if (I.c2.x > 0.01 && inward < 6.0 && regMix < 0.999) {\n"
    "      float glintProfile = lerp(\n"
    "                         saturate(1.0 - inward / 1.2) + 0.21 * saturate(1.0 - inward / 4.8),\n"
    "                         saturate(1.0 - inward / 1.35) + 0.24 * saturate(1.0 - inward / 5.5),\n"
    "                         clearVeilC);\n"
    "      float dirLobe = pow(max(1.0 - tangency, 0.0), lerp(0.85, 1.35, clearVeilC));\n"
    "      float lobe = lerp(lerp(0.30, 0.08, clearVeilC), 1.0, dirLobe);\n"
    "#if MB_HAS_CLEAR_LIQUID\n"
    "      float tabRimAmt = droplet * (isRoleTab ? clamp((abs(I.pd.z) - 0.04) / 0.12, 0.0, 1.0) : 0.0);\n"
    "      float glintGain = max(0.58 * clearVeilC, 0.44 * tabRimAmt);\n"
    "#else\n"
    "      float glintGain = 0.58 * clearVeilC;\n"
    "#endif\n"
    "      float glint = saturate(I.c2.x * glintGain * lobe * glintProfile + spot * 0.08 * glintProfile) * (1.0 - regMix);\n"
    "      float resLum = luma(result);\n"
    "      float3 glintTarget = glintLum.xxx + result * glintFaceGain + (result - resLum.xxx) * glintVib;\n"
    "      result = saturate(lerp(result, glintTarget, glint));\n"
    "      ga = lerp(ga, 1.0, glint);\n"
    "    }\n"
    "    float clrWallW = clearVeilC * (1.0 - regMix);\n"
    "    if (clrWallW > 0.001 && inward < 4.0) {\n"
    "      float clrAcross = pow(max(1.0 - rn.y * rn.y, 0.0), 1.8);\n"
    "      float clrInvS = 1.0 / max(scale, 1.0);\n"
    "      float clrW0 = lerp(max(0.20, 0.50 * clrInvS), max(0.28, 0.75 * clrInvS), clrAcross);\n"
    "      float clrL  = lerp(0.06, 0.12, clrAcross);\n"
    "      float clrCov = mb_bevel_cov(sd_px, scale, clrW0, clrL);\n"
    "      float clrHair = saturate(clrCov / max(materialAlpha, 0.001)) * clrAcross * clrWallW;\n"
    "      if (clrHair > 0.001) {\n"
    "        float3 clrEnv = backdrop(p + surfaceNormal * 1.2);\n"
    "        float clrBrightGate = smoothstep(0.55, 0.90, luma(clrEnv)) * 0.55;\n"
    "        float3 clrWall = pow(max(clrEnv, float3(1e-6, 1e-6, 1e-6)), float3(1.75, 1.75, 1.75)) * 0.695;\n"
    "        result = lerp(result, clrWall, clrHair * clrBrightGate);\n"
    "      }\n"
    "    }\n"
    "#if MB_HAS_REG_LIQUID\n"
    "    if (regMix > 0.001) {\n"
    "      float regDark = is_dark ? 1.0 : darkMixSaved;\n"
    "      float regDarkRim = regDark * tintDarkEnv;\n"
    "      float tintChroma = smoothstep(0.08, 0.16, colChroma);\n"
    "      if (I.c2.x > 0.01 && inward < 12.0 && solidFade > 0.001) {\n"
    "        float along = -rn.y;\n"
    "        float lit = max(along, 0.0);\n"
    "        float opp = max(-along, 0.0);\n"
    "        float lit2 = lit * lit;\n"
    "        float opp2 = opp * opp;\n"
    "        float diagPos = max(rn.x * rn.y, 0.0) * 2.0;\n"
    "        float diagNeg = max(-rn.x * rn.y, 0.0) * 2.0;\n"
    "        float regLobe = 1.0 * (lit2 * lit2) + lerp(0.96, 0.94, regDark) * (opp2 * opp2) + lerp(0.22, 0.30, regDark) * (diagPos * diagPos) + lerp(0.18, 0.24, regDark) * (diagNeg * diagNeg) + 0.06 * regDark;\n"
    "        float regCore = exp(-max(0.0, inward - 0.15) / 0.55);\n"
    "        float regTailLight = exp(-inward / 2.2);\n"
    "        float regTailDark  = exp(-inward / 3.8);\n"
    "        float regTail = lerp(regTailLight, regTailDark, regDark);\n"
    "        float resY = luma(result);\n"
    "        float regEaseLight = 1.0 / max(1.0 - 0.75 * resY, 0.25);\n"
    "        float regEase = lerp(regEaseLight, pow(max(1.0 - resY, 0.0), 0.25), regDarkRim);\n"
    "        float regRimGain = 1.0 * clamp(I.c2.x / 0.6, 0.0, 1.5);\n"
    "        float regCoreW = lerp(0.21, 0.24, regDark) * (1.0 - tintChroma);\n"
    "        float regTailW = lerp(0.030, 0.055, regDark) * (1.0 - tintChroma);\n"
    "        float lipY = resY;\n"
    "        if (inward < 3.0 && regDarkRim < 0.999 && tintChroma < 0.999) {\n"
    "          float2 tang = float2(-surfaceNormal.y, surfaceNormal.x) * 3.0;\n"
    "          float3 lt1 = backdrop(sampleBase + disp + tang);\n"
    "          float3 lt2 = backdrop(sampleBase + disp - tang);\n"
    "          float avgBgY = (Y + luma(lt1) + luma(lt2)) * (1.0 / 3.0);\n"
    "          lipY = saturate(luma(emission) + saturate(avgBgY * (1.0 + lift * (1.0 - avgBgY)) * transmittance));\n"
    "        }\n"
    "        float brightLip = smoothstep(0.77, 0.92, lipY) * (1.0 - regDarkRim) * (1.0 - tintChroma);\n"
    "        float lipProfile = exp(-max(0.0, inward - 0.70) / 0.55);\n"
    "#if MB_HAS_TAIL\n"
    "        float tailShort = (k < -0.5) ? shortening : 1.0;\n"
    "#else\n"
    "        float tailShort = 1.0;\n"
    "#endif\n"
    "        float regRim = (regRimGain * regLobe * (regEase * (regCoreW * regCore + regTailW * regTail) + 0.72 * brightLip * lipProfile) + spot * 0.10 * regCore) * solidFade * regMix * tailShort;\n"
    "        float regDarkEff = is_dark ? (1.0 - brightTSaved) : darkMixSaved;\n"
    "        float extRimCoreMask = 1.0 - smoothstep(0.55, 0.95, inward);\n"
    "        float3 rimSrc = lerp(refractColor, extRimEnv, extRimValid * extRimCoreMask * (1.0 - tintChroma));\n"
    "        float rimSrcY = luma(rimSrc);\n"
    "        float3 rimSrcChroma = rimSrc - rimSrcY.xxx;\n"
    "        float rimPeak = max(0.0, max(rimSrcChroma.r, max(rimSrcChroma.g, rimSrcChroma.b)));\n"
    "        float extRimW = extRimValid * extRimCoreMask * (1.0 - tintChroma);\n"
    "        float3 rimTarget = saturate((1.0 - rimPeak * 0.25 * extRimW).xxx + rimSrcChroma * lerp(1.0, lerp(1.12, 1.40, regDarkEff), extRimW));\n"
    "        float3 neutralRimRes = lerp(result, rimTarget, saturate(regRim));\n"
    "        float gaRim = lerp(ga, 1.0, saturate(regRim));\n"
    "        if (extRimValid > 0.001 && inward < 1.2 && tintChroma < 0.999) {\n"
    "          float extRimGate = smoothstep(0.0, 0.6, I.c2.x);\n"
    "          float extDiff = smoothstep(0.02, 0.18, length(extRimEnv - rawRefractColor));\n"
    "          float extLip = exp(-inward / 0.28) * (1.0 - smoothstep(0.65, 1.05, inward));\n"
    "          float extDir = lerp(0.62, 1.0, min(abs(rn.y) * 1.15, 1.0));\n"
    "          float extY = luma(extRimEnv);\n"
    "          float3 extCh = extRimEnv - extY.xxx;\n"
    "          float lightLum = clamp(lerp(0.985, extY, lerp(0.24, 0.14, extBlurT)), 0.84, 0.985);\n"
    "          float3 lightD = extCh * lerp(0.95, 0.55, extBlurT);\n"
    "          float sL = 1.0;\n"
    "          if (lightD.r > 0.0001) sL = min(sL, (1.0 - lightLum) / lightD.r); else if (lightD.r < -0.0001) sL = min(sL, lightLum / (-lightD.r));\n"
    "          if (lightD.g > 0.0001) sL = min(sL, (1.0 - lightLum) / lightD.g); else if (lightD.g < -0.0001) sL = min(sL, lightLum / (-lightD.g));\n"
    "          if (lightD.b > 0.0001) sL = min(sL, (1.0 - lightLum) / lightD.b); else if (lightD.b < -0.0001) sL = min(sL, lightLum / (-lightD.b));\n"
    "          float3 extReflLight = saturate(lightLum.xxx + lightD * saturate(sL));\n"
    "          float darkLum = clamp(extY * 1.28 + 0.16, 0.0, 0.90);\n"
    "          float3 darkD = extCh * lerp(2.15, 2.75, extBlurT);\n"
    "          float sD = 1.0;\n"
    "          if (darkD.r > 0.0001) sD = min(sD, (1.0 - darkLum) / darkD.r); else if (darkD.r < -0.0001) sD = min(sD, darkLum / (-darkD.r));\n"
    "          if (darkD.g > 0.0001) sD = min(sD, (1.0 - darkLum) / darkD.g); else if (darkD.g < -0.0001) sD = min(sD, darkLum / (-darkD.g));\n"
    "          if (darkD.b > 0.0001) sD = min(sD, (1.0 - darkLum) / darkD.b); else if (darkD.b < -0.0001) sD = min(sD, darkLum / (-darkD.b));\n"
    "          float3 extReflDark = saturate(darkLum.xxx + darkD * saturate(sD));\n"
    "          float3 extRefl = lerp(extReflLight, extReflDark, regDarkEff);\n"
    "          float extMixW = clamp(lerp(lerp(0.65, 0.52, extBlurT), lerp(0.88, 0.86, extBlurT), regDarkEff) * extRimGate * extDir * extLip * extDiff * extRimValid * solidFade * regMix * (1.0 - tintChroma), 0.0, 0.90);\n"
    "          neutralRimRes = lerp(neutralRimRes, extRefl, extMixW);\n"
    "          gaRim = lerp(gaRim, 1.0, extMixW);\n"
    "        }\n"
    "        if (tintChroma > 0.001) {\n"
    "          float stainedT = isTailBubble ? (1.0 - smoothstep(0.81, 0.85, col.a)) : 0.0;\n"
    "          float lightEnv = smoothstep(0.45, 0.85, Y) * stainedT;\n"
    "          float tintCore = exp(-inward / 0.80);\n"
    "          float tintTail = exp(-inward / 3.2);\n"
    "          float lightRimMask = lerp(1.0, smoothstep(0.38, 0.65, inward) * 0.40, lightEnv);\n"
    "          float tintRimAmt = saturate(regRimGain * regLobe * (0.95 * tintCore + 0.12 * tintTail) * solidFade * regMix * tailShort * lightRimMask);\n"
    "          float3 rLin = pow(max(result, float3(0.0, 0.0, 0.0)), float3(2.2, 2.2, 2.2));\n"
    "          float brightTint = smoothstep(0.40, 0.70, resY);\n"
    "          float tintAdd = lerp(0.007, 0.002, brightTint) * tintRimAmt;\n"
    "          float3 tintLit = pow(saturate(rLin * (1.0 + lerp(1.05, 0.65, brightTint) * tintRimAmt) + tintAdd.xxx), float3(1.0 / 2.2, 1.0 / 2.2, 1.0 / 2.2));\n"
    "          if (stainedT > 0.001) {\n"
    "            float tReg = smoothstep(0.54, 0.62, col.a);\n"
    "            float outerDarkW = (1.0 - smoothstep(0.28, 0.58, inward)) * lightEnv * solidFade * regMix;\n"
    "            tintLit *= lerp(1.0, 0.86, outerDarkW);\n"
    "            float tintPeak = smoothstep(0.38, 0.62, inward) * exp(-max(0.0, inward - 0.65) / 0.55);\n"
    "            float tintEdge = exp(-inward / 0.55);\n"
    "            float rimProfile = lerp(tintEdge, tintPeak, lightEnv);\n"
    "            float rimStrength = lerp(1.0, 0.82, lightEnv);\n"
    "            float rimAmt = clamp(regRimGain * (regLobe * 0.68 + 0.10) * rimProfile * rimStrength * solidFade * regMix * stainedT * tailShort, 0.0, 0.68);\n"
    "            float specAdd = lerp(0.24, 0.12, tReg);\n"
    "            float3 specCol = saturate(col.rgb * lerp(1.65, 1.45, tReg) + specAdd.xxx);\n"
    "            tintLit = lerp(tintLit, specCol, rimAmt);\n"
    "          }\n"
    "          result = lerp(neutralRimRes, tintLit, tintChroma);\n"
    "          ga = lerp(gaRim, lerp(ga, 1.0, tintRimAmt), tintChroma);\n"
    "        } else {\n"
    "          result = neutralRimRes;\n"
    "          ga = gaRim;\n"
    "        }\n"
    "      }\n"
    "    }\n"
    "#endif\n"
    "#if MB_HAS_DROPLET\n"
    "    if (isModernDrop) {\n"
    "      float backdropLuma = saturate(Y);\n"
    "      float brightBg = smoothstep(0.35, 0.75, backdropLuma);\n"
    "      float liftGain = isRoleLoupe ? 0.020 : (isRoleTab ? 0.025 : (isRoleSeg ? 0.014 : 0.098));\n"
    "      float liftAdd = liftGain * pressAmt * (1.0 - backdropLuma);\n"
    "      float3 dropRes = saturate(refractColor + liftAdd.xxx);\n"
    "      float domeScale = clamp(I.rect.w / 38.4, 0.80, 1.35);\n"
    "      float sizeGate = smoothstep(28.0, 36.0, I.rect.w);\n"
    "      float roleVol = isRoleLoupe ? 0.0 : (isRoleSeg ? 0.65 : (isRoleTab ? lerp(0.32, 0.30, brightBg) : 1.0));\n"
    "      float upperFace = smoothstep(-0.15, 0.85, -surfaceNormal.y);\n"
    "      float qTop = (inward - 8.5 * domeScale) / (6.2 * domeScale);\n"
    "      float topEnv = exp(-qTop * qTop) * upperFace * smoothstep(0.55, 1.80, inward);\n"
    "      dropRes *= (1.0 - lerp(0.20, 0.082, brightBg) * roleVol * sizeGate * pressAmt * topEnv);\n"
    "      float sideArc = pow(max(abs(surfaceNormal.x), 0.0), 1.6);\n"
    "      float sideEnv = exp(-max(inward - 1.5, 0.0) / 4.2) * smoothstep(0.25, 1.20, inward);\n"
    "      dropRes *= (1.0 - lerp(0.16, 0.065, brightBg) * (isRoleLoupe ? 0.0 : (isRoleSeg ? 0.55 : (isRoleTab ? lerp(0.25, 0.28, brightBg) : 1.0))) * sizeGate * pressAmt * sideArc * sideEnv);\n"
    "      float lowerFace = smoothstep(0.10, 0.85, surfaceNormal.y);\n"
    "      float lowEnv = exp(-max(inward - 2.0, 0.0) / 5.5) * smoothstep(0.50, 1.60, inward);\n"
    "      float lowAdd = lerp(0.032, 0.025, brightBg) * lowerFace * lowEnv * (isRoleLoupe ? lerp(0.65, 0.45, brightBg) : (isRoleSeg ? 0.45 : (isRoleTab ? lerp(0.30, 0.60, brightBg) : 1.0))) * sizeGate * pressAmt;\n"
    "      dropRes = saturate(dropRes + lowAdd.xxx);\n"
    "      // iOS 27 3D crystal dome volume for lifted tab lens (1.4..13.5pt bevel wall + lower caustic; flat center >= 18pt)\n"
    "      if (isRoleTab && tabRimS > 0.001 && pressAmt > 0.001 && inward < 14.0) {\n"
    "        float wallBand = smoothstep(1.4, 4.2, inward) * (1.0 - smoothstep(8.2, 13.5, inward));\n"
    "        float dirShade = lerp(0.38, 1.0, smoothstep(-0.55, 0.75, -surfaceNormal.y) * 0.62 + 0.38 * abs(surfaceNormal.x));\n"
    "        dropRes *= (1.0 - lerp(0.14, 0.036, brightBg) * wallBand * dirShade * pressAmt * tabRimS);\n"
    "        float botGlow = smoothstep(0.15, 0.90, surfaceNormal.y) * smoothstep(0.8, 2.6, inward) * (1.0 - smoothstep(5.0, 11.0, inward));\n"
    "        float botAdd = lerp(0.044, 0.026, brightBg) * botGlow * pressAmt * tabRimS;\n"
    "        dropRes = saturate(dropRes + botAdd.xxx);\n"
    "      }\n"
    "      // Stage A: Razor-thin inner 3D crystal specular rim (0.9pt crisp white crescent)\n"
    "      bool isThinLens = isRoleTab || isRoleLoupe;\n"
    "      if (pressAmt > 0.001 && inward < 12.0) {\n"
    "        float litTop = max(-surfaceNormal.y, 0.0);\n"
    "        float litBot = max(surfaceNormal.y, 0.0);\n"
    "        float lobeFloor = isRoleTab ? lerp(0.10, 0.28, tabRimS) : (isRoleLoupe ? 0.14 : 0.05);\n"
    "        float dirLobe = 0.96 * (litTop * litTop * litTop) + 1.00 * (litBot * litBot * litBot) + lobeFloor;\n"
    "        float rimStart = isRoleSw ? 0.60 : 0.45;\n"
    "        float rimPeak  = isRoleSw ? 0.95 : 0.75;\n"
    "        float rimRise = smoothstep(rimStart, rimPeak, inward);\n"
    "        float rimInset = max(inward - rimPeak, 0.0);\n"
    "        float rimEnv = rimRise * (0.90 * exp(-rimInset / 0.36) + 0.12 * exp(-rimInset / 1.15));\n"
    "        float tabRimBoost = isRoleTab ? lerp(0.28, 0.52, tabRimS) : (isRoleLoupe ? 0.34 : 0.24);\n"
    "        float tabRimBright = isRoleTab ? lerp(0.34, 0.58, tabRimS) : (isRoleLoupe ? 0.34 : 0.14);\n"
    "        float rimStr = lerp(tabRimBoost, tabRimBright, brightBg) * dirLobe * rimEnv * pressAmt;\n"
    "        dropRes = lerp(dropRes, float3(1.0, 1.0, 1.0), saturate(rimStr));\n"
    "      }\n"
    "      // Stage B: Slim Apple-exact closed-form analytic 3D bevel wall (precision pearl-silver lip Y~214 on light)\n"
    "      float across = pow(max(1.0 - surfaceNormal.y * surfaceNormal.y, 0.0), 1.35);\n"
    "      float invS = 1.0 / max(scale, 1.0);\n"
    "      float hsWall = clamp(halfMinor / 19.2, 0.72, 1.25);\n"
    "      float w0_top = (isRoleSw ? 0.30 : (isThinLens ? lerp(0.18, 0.20, brightBg) : 0.24)) * hsWall;\n"
    "      float w0_side = isThinLens ? max(0.24 * hsWall, 0.95 * invS) : max(0.52 * hsWall, 1.55 * invS);\n"
    "      float w0_eff = lerp(w0_top, w0_side, across);\n"
    "      float L_eff  = (isThinLens ? lerp(lerp(0.08, 0.13, across), lerp(0.10, 0.13, across), brightBg) : lerp(0.12, 0.42, across)) * hsWall;\n"
    "      float wallCov = mb_bevel_cov(sd_px, scale, w0_eff, L_eff);\n"
    "      float wallRaw = saturate(wallCov / max(materialAlpha, 0.001));\n"
    "      float wallBlend = wallRaw * (isThinLens ? 0.82 : 0.94) * pressAmt;\n"
    "      if (wallBlend > 0.001) {\n"
    "        float3 envBg = backdrop(p + surfaceNormal * 1.2);\n"
    "        float envY = luma(envBg);\n"
    "        float envChroma = max(envBg.r, max(envBg.g, envBg.b)) - min(envBg.r, min(envBg.g, envBg.b));\n"
    "        float brightEnv = smoothstep(0.35, 0.75, envY);\n"
    "        float satEnv = smoothstep(0.10, 0.35, envChroma);\n"
    "        float wallMix = isThinLens ? (wallRaw * lerp(lerp(0.62, 0.56, tabRimS), lerp(0.92, 0.76, tabRimS), brightEnv) * pressAmt) : wallBlend;\n"
    "        float tabMulDark = lerp(0.50, 0.62, tabRimS);\n"
    "        float tabMulBright = lerp(lerp(0.79, 0.72, across), lerp(0.84, 0.79, across), tabRimS);\n"
    "        float neutralMul = isThinLens ? lerp(tabMulDark, tabMulBright, brightEnv) : lerp(0.26, lerp(0.80, 0.72, across), brightEnv);\n"
    "        float3 neutralTint = envBg * neutralMul;\n"
    "        float3 satTint = pow(max(envBg, float3(0.0001, 0.0001, 0.0001)), float3(1.25, 1.25, 1.25)) * lerp(0.72, 0.84, isRoleTab ? tabRimS : 0.0);\n"
    "        dropRes = lerp(dropRes, lerp(neutralTint, satTint, satEnv), wallMix);\n"
    "      }\n"
    "      // Stage C: Segmented prismatic edge dispersion AFTER Stage B\n"
    "      if (!isRoleLoupe && pressAmt > 0.001 && inward < 12.0 && abs(I.pd.z) > 0.005) {\n"
    "        float chromaGate = smoothstep(0.005, 0.04, abs(I.pd.z));\n"
    "        float pBand = smoothstep(0.45, 0.75, inward) * (1.0 - smoothstep(1.35, 2.20, inward)) * pressAmt * chromaGate * (1.0 - tabRimS);\n"
    "        float hw = smoothstep(0.35, 0.85, abs(surfaceNormal.x));\n"
    "        float3 pDark = lerp(float3(-0.025, 0.015, 0.045), float3(0.048, 0.012, -0.032), hw);\n"
    "        float3 pLight = lerp(float3(-0.085, 0.0, 0.0), float3(-0.015, -0.075, -0.135), hw);\n"
    "        float3 pAdd = lerp(pDark, pLight, brightBg);\n"
    "        dropRes = saturate(dropRes + pAdd * pBand);\n"
    "      }\n"
    "      result = lerp(result, dropRes, droplet);\n"
    "    } else if (is_drop) {\n"
    "      float backdropLuma = saturate(Y);\n"
    "      float brightBg = smoothstep(0.35, 0.75, backdropLuma);\n"
    "      float liftGain = isRoleTab ? 0.025 : (isRoleSeg ? 0.008 : 0.101);\n"
    "      float lensLift = liftGain * pressAmt * (1.0 - backdropLuma) * (1.0 - dropHairline);\n"
    "      result = saturate(result + lensLift.xxx);\n"
    "      float domeScale = clamp(I.rect.w / 38.0, 0.85, 1.35);\n"
    "      float sizeGate = smoothstep(28.0, 36.0, I.rect.w);\n"
    "      float upperFace = smoothstep(0.0, 0.75, -surfaceNormal.y);\n"
    "      float qDome = (inward - 9.2 * domeScale) / (5.6 * domeScale);\n"
    "      float domeEnv = exp(-qDome * qDome) * upperFace * smoothstep(0.65, 1.85, inward);\n"
    "      float domeStr = lerp(0.196, 0.086, brightBg) * sizeGate;\n"
    "      result *= (1.0 - domeStr * domeEnv * pressAmt);\n"
    "      float lightSh = smoothstep(0.75, 1.80, inward) * (1.0 - smoothstep(4.5, 8.5, inward))\n"
    "                    * upperFace * brightBg * sizeGate;\n"
    "      result *= (1.0 - 0.032 * lightSh * pressAmt);\n"
    "      if (pressAmt > 0.001 && inward < 12.0) {\n"
    "        float along = surfaceNormal.y;\n"
    "        float lit = max(along, 0.0);\n"
    "        float opp = max(-along, 0.0);\n"
    "        float lobe = 1.0 * (lit * lit * lit) + 1.0 * (opp * opp * opp) + 0.14;\n"
    "        float insetPt = max(0.0, inward - 0.60);\n"
    "        float core = exp(-insetPt / 0.48);\n"
    "        float shoulder = exp(-insetPt / 1.8);\n"
    "        float ease = pow(max(1.0 - saturate(luma(result)), 0.0), 0.30);\n"
    "        float rimGain = isRoleSeg ? 0.85 : (isRoleTab ? 0.75 : 1.0);\n"
    "        float rimLight = pressAmt * rimGain * lobe * ease * (0.205 * core + 0.025 * shoulder) * (1.0 - dropHairline);\n"
    "        result = lerp(result, float3(1.0, 1.0, 1.0), saturate(rimLight));\n"
    "      }\n"
    "      if (isRoleSeg && pressAmt > 0.01) {\n"
    "        float prismBand = smoothstep(0.40, 0.80, inward) * (1.0 - smoothstep(1.15, 1.85, inward))\n"
    "                        * (1.0 - dropHairline) * pressAmt;\n"
    "        if (prismBand > 0.001) {\n"
    "          float hW = smoothstep(0.35, 0.85, abs(surfaceNormal.x));\n"
    "          float3 rawD = lerp(float3(-0.045, 0.015, 0.030), float3(0.075, -0.015, -0.060), hW);\n"
    "          float rawDL = luma(rawD);\n"
    "          float3 darkPrism = (rawD - rawDL.xxx) * 0.60 * prismBand;\n"
    "          float3 lightPrism = lerp(float3(-0.068, 0.0, 0.0), float3(-0.055, -0.148, -0.188), hW) * prismBand;\n"
    "          float3 pD = lerp(darkPrism, lightPrism, brightBg);\n"
    "          float sP = 1.0;\n"
    "          if (pD.r > 0.0001) sP = min(sP, (1.0 - result.r) / pD.r); else if (pD.r < -0.0001) sP = min(sP, result.r / (-pD.r));\n"
    "          if (pD.g > 0.0001) sP = min(sP, (1.0 - result.g) / pD.g); else if (pD.g < -0.0001) sP = min(sP, result.g / (-pD.g));\n"
    "          if (pD.b > 0.0001) sP = min(sP, (1.0 - result.b) / pD.b); else if (pD.b < -0.0001) sP = min(sP, result.b / (-pD.b));\n"
    "          result = saturate(result + pD * saturate(sP));\n"
    "        }\n"
    "      }\n"
    "      if (dropHairline > 0.001) {\n"
    "        float across = pow(max(1.0 - surfaceNormal.y * surfaceNormal.y, 0.0), 1.75);\n"
    "        float shadeTB = lerp(0.047, 0.161, brightBg);\n"
    "        float shadeEnds = lerp(0.063, 0.239, brightBg);\n"
    "        float shade = lerp(shadeTB, shadeEnds, across) * pressAmt;\n"
    "        result = max(result - (shade * dropHairline).xxx, float3(0.0, 0.0, 0.0));\n"
    "      }\n"
    "    }\n"
    "#endif\n"
    "    result = saturate(result + mb_dither(p * scale) / 255.0);\n"
    "    // (c) External dark contour (iOS 27.0: Regular controls place their bevel contour strictly outside the silhouette so circles keep full geometric width)\n"
    "    float extUseCov = ext_cov;\n"
    "    float contourDir = lerp(1.0, tangency, contourDirAmt);\n"
    "#if MB_HAS_REG_LIQUID\n"
    "    if (outward > -0.5 && regMix > 0.001 && solidFade > 0.001) {\n"
    "      float extAcross = pow(max(1.0 - rn.y * rn.y, 0.0), lerp(1.6, 2.2, regDarkContour));\n"
    "      float extRegDir = lerp(lerp(0.30, 1.0, extAcross), extAcross, regDarkContour);\n"
    "      float extW0 = lerp(0.28, 0.36, extAcross);\n"
    "      float extL  = lerp(0.08, 0.14, extAcross);\n"
    "      float regExtCov = mb_bevel_cov(outward, scale, extW0, extL);\n"
    "      extUseCov = lerp(ext_cov, regExtCov, regMix);\n"
    "      contourDir = lerp(contourDir, extRegDir, regMix);\n"
    "    }\n"
    "#endif\n"
    "    float extTintSuppress = isTailBubble ? lerp(1.0 - smoothstep(0.08, 0.16, colChroma), 1.0, prominentT) : 1.0;\n"
    "    float extA = extUseCov * contourStr * contourDir * extTintSuppress * I.c2.w;\n"
    "    float visA = materialAlpha * I.c2.w;\n"
    "    if (gmisc.y > 0.5) ga = max(ga, max(result.r, max(result.g, result.b)));\n"
    "    return float4(result * visA, saturate(visA * ga + extA)) * cover;\n"
    "  }\n"
    "  if (kind == 8) {\n"
    "    float4 s_rr = max(max(abs(I.rr.x), abs(I.rr.y)), max(abs(I.rr.z), abs(I.rr.w))) > 0.0 ? I.rr : I.prm.xxxx;\n"
    "    float d = sd_rr(p, I.rect, s_rr);\n"
    "    float materialAlpha = saturate(0.5 - d * scale);\n"
    "    if (materialAlpha < 0.005) discard;\n"
    "    float halfMinor = max(min(I.rect.z, I.rect.w) * 0.5, 1.0);\n"
    "    float inward = max(-d, 0.0);\n"
    "    float rawBevel = max(I.c2.y, 0.0);\n"
    "    float rawAmount = max(I.c2.z, 0.0);\n"
    "    float lensScale = min(1.0, halfMinor / max(rawBevel, 0.001));\n"
    "    float bevel = rawBevel * lensScale;\n"
    "    float amount = rawAmount * lensScale;\n"
    "    float2 disp = float2(0.0, 0.0);\n"
    "    if (inward < bevel && bevel > 0.001 && amount > 0.001) {\n"
    "      float e = 0.5;\n"
    "      float2 grad = float2(\n"
    "        sd_rr(p + float2(e, 0.0), I.rect, s_rr) - sd_rr(p - float2(e, 0.0), I.rect, s_rr),\n"
    "        sd_rr(p + float2(0.0, e), I.rect, s_rr) - sd_rr(p - float2(0.0, e), I.rect, s_rr)\n"
    "      ) / (2.0 * e);\n"
    "      float gradLen = length(grad);\n"
    "      float2 surfaceNormal = gradLen > 0.0001 ? grad / gradLen : float2(0.0, 0.0);\n"
    "      float shortening = sqrt(saturate(gradLen));\n"
    "      float bevelX = 1.0 - saturate(inward / bevel);\n"
    "      float curve = (I.prm.w <= 0.05) ? (bevelX * bevelX) : (1.0 - sqrt(max(1.0 - bevelX * bevelX, 0.0)));\n"
    "      float mag = amount * curve * shortening;\n"
    "      disp = surfaceNormal * (-mag);\n"
    "    }\n"
    "    float2 uv = (p + disp) * gmap.xy + gmap.zw;\n"
    "    float4 fg = float4(0.0, 0.0, 0.0, 0.0);\n"
    "    if (uv.x >= guvc.x && uv.x <= guvc.z && uv.y >= guvc.y && uv.y <= guvc.w) {\n"
    "      fg = bd.SampleLevel(samp, uv, 0);\n"
    "    }\n"
    "    return fg * (materialAlpha * col.a) * cover;\n"
    "  }\n"
    "  float2 hs = I.rect.zw * 0.5;\n"
    "  float2 c = I.rect.xy + hs;\n"
    "  // worked out as near the curve as its cover, its edge or its blur reaches\n"
    "  float band = 1.0 + 2.0 / scale + (kind == 2 ? max(I.prm.w, 0.5) : max(I.prm.z, 0.0));\n"
    "  // (its corner by p: rr, each its own)\n"
    "  float2 local_q = axis_aligned && (kind == 4 || (blur_layer > 0.0 && (kind == 0 || kind == 2)))\n"
    "      ? local_px / scale - hs : p - c;\n"
    "  float rad = mb_corner_of(local_q, I.rr);\n"
    "  float d = mb_sd_box(local_q, hs, rad, band);\n"
    "  bool tail_05 = (kind == 0 || kind == 5) && I.pd.w < -0.5 && I.pd.y == 0.0 && I.pd.z == 0.0;\n"
    "  float4 s_rr0 = max(max(abs(I.rr.x), abs(I.rr.y)), max(abs(I.rr.z), abs(I.rr.w))) > 0.0 ? I.rr : float4(I.prm.x, I.prm.x, I.prm.x, I.prm.x);\n"
    "  if (tail_05) {\n"
    "    d = sd_bubble_shape(p, I.rect, s_rr0, I.pd.w);\n"
    "  } else if ((kind == 0 && I.pd.w >= 0.0) || kind == 5) {\n"
    "    d = notch_cut(d, p, I.rect, I.pd);\n"
    "  }\n"
    "  if (kind == 4) {\n"
    "    float2 uv = I.c2.xy + saturate(axis_aligned ? local_px / size_px : (p - I.rect.xy) / I.rect.zw) * I.c2.zw;\n"
    "    float2 dudx = (axis_aligned ? ddx(I.pos.xy) / max(size_px, 1e-6) : ddx(p) / max(I.rect.zw, 1e-6)) * I.c2.zw;\n"
    "    float2 dudy = (axis_aligned ? ddy(I.pos.xy) / max(size_px, 1e-6) : ddy(p) / max(I.rect.zw, 1e-6)) * I.c2.zw;\n"
    "    float4 pic = mb_sample_pic(saturate(uv), dudx, dudy);\n"
    "    float edge = saturate(0.5 - d * scale);\n"
    "    if (I.pd.z > 0.5) {\n"
    "      // Only picture edges inside the frame cut it; the frame's clip covers shared edges once.\n"
    "      float2 size = I.rect.zw / I.c2.zw, lo = I.rect.xy - I.c2.xy * size, hi = lo + size;\n"
    "      float2 a = lo - p, b = p - hi;\n"
    "      if (axis_aligned) { a = -I.c2.xy * size - local_px / scale; b = local_px / scale - (1.0 - I.c2.xy) * size; }\n"
    "      if (I.c2.x >= 0.0) a.x = -1e9; if (I.c2.y >= 0.0) a.y = -1e9;\n"
    "      if (I.c2.x + I.c2.z <= 1.0) b.x = -1e9; if (I.c2.y + I.c2.w <= 1.0) b.y = -1e9;\n"
    "      float2 q = max(a, b);\n"
    "      float pd = length(max(q, 0.0)) + min(max(q.x, q.y), 0.0);\n"
    "      pic *= I.pd.w * saturate(0.5 - pd * scale);\n"
    "      pic += float4(col.rgb * I.pd.y, I.pd.y) * (1.0 - pic.a);\n"
    "      if (I.pd.x < 0.5 && max(max(abs(I.rr.x), abs(I.rr.y)), max(abs(I.rr.z), abs(I.rr.w))) <= 0.0 &&\n"
    "          max(max(I.rc.x, I.rc.y), max(I.rc.z, I.rc.w)) > 0.0 &&\n"
    "          (axis_aligned\n"
    "              // (in pixels as its rect_px, the clip quantized: damage span_shift.pion span_pic_inside)\n"
    "              ? all(mb_qpx4(I.rclip, scale).xy >= I.rot.zw) && all(mb_qpx4(I.rclip, scale).zw - I.rot.zw <= size_px)\n"
    "              : all(I.rclip.xy >= I.rect.xy) && all(I.rclip.zw <= I.rect.xy + I.rect.zw))) edge = 1.0;\n"
    "    } else if (I.pd.z < -0.5) {\n"
    "      // Template alpha-mask tint (matches pixels::tinted / SwiftUI .renderingMode(.template)).\n"
    "      pic = float4(col.rgb * pic.a, pic.a);\n"
    "    } else if (I.prm.z > 0.0) {\n"
    "      // the edge it took in (view_host.pion picture_take_ring: p.z its width, col.rgb its colour, pad.y its alpha):\n"
    "      // over it inside its box, both cut once by its one outer edge below, no a (1 - a) of it left at that edge\n"
    "      float inner = saturate(0.5 - (d + I.prm.z) * scale);\n"
    "      float4 bc = float4(col.rgb, 1.0) * I.pd.y;\n"
    "      pic = lerp(bc + pic * (1.0 - bc.a), pic, inner);\n"
    "    } else {\n"
    "      pic.rgb *= col.rgb;\n"
    "    }\n"
    "    if (I.prm.w > 0.0) { float g4 = dot(pic.rgb, float3(0.2126, 0.7152, 0.0722)); pic.rgb = lerp(pic.rgb, float3(g4, g4, g4), I.prm.w); }\n"
    "    return (pic * (col.a * edge)) * cover;\n"
    "  }\n"
    "#if ALL_KINDS\n"
    "  if (kind == 17) {\n"
    "    float2 lp = I.ramp.xy;\n"
    "    float2 sz = max(I.prm.zw, float2(1e-6, 1e-6));\n"
    "    float2 lhs = sz * 0.5;\n"
    "    float2 lq = lp - lhs;\n"
    "    float4 r4 = max(max(abs(I.rr.x), abs(I.rr.y)), max(abs(I.rr.z), abs(I.rr.w))) > 0.0 ? I.rr : float4(I.prm.x, I.prm.x, I.prm.x, I.prm.x);\n"
    "    float kband = I.pd.z > 0.0 ? I.pd.z : 1e9;\n"
    "    float ld = mb_sd_box(lq, lhs, mb_corner_of(lq, r4), kband);\n"
    "    float fw = max(length(float2(ddx(ld), ddy(ld))), 1e-4);\n"
    "    float edge = saturate(0.5 - ld / fw);\n"
    "    float2 uv_raw = I.c2.xy + (lp / sz) * I.c2.zw;\n"
    "    float2 uv = I.c2.xy + saturate(lp / sz) * I.c2.zw;\n"
    "    float2 dudx = ddx(uv_raw);\n"
    "    float2 dudy = ddy(uv_raw);\n"
    "    float4 pic = img.SampleGrad(samp, saturate(uv), dudx, dudy);\n"
    "    pic.rgb *= col.rgb;\n"
    "    return (pic * (col.a * edge)) * cover;\n"
    "  }\n"
    "#endif\n"
    "  if (kind == 2) {\n"
    "    // inside its box alone (c2.x below 0, CSS's inset box-shadow): what lies outside the hole its edge makes (moved\n"
    "    // by c2.yz, pulled in by c2.w, its corners less c2.w) inside the box, blurred by p.w (0: a sharp edge, the\n"
    "    // box's cover less the hole's, so an edge the hole shares with the box leaves nothing)\n"
    "    if (I.c2.x < -0.5) {\n"
    "      float2 q = local_q - I.c2.yz;\n"
    "      float2 hh = max(hs - float2(I.c2.w, I.c2.w), float2(0.0, 0.0));\n"
    "      float r0 = mb_corner_of(q, I.rr); float hr_abs = max(abs(r0) - I.c2.w, 0.0); float hr = r0 < 0.0 ? -hr_abs : hr_abs;\n"
    "      float inb = saturate(0.5 - d * scale);\n"
    "      float sa = I.prm.w > 0.0 ? inb * (1.0 - mb_shadow(q, hh, hr, I.prm.w))\n"
    "                               : max(inb - saturate(0.5 - mb_sd_box(q, hh, hr, band) * scale), 0.0);\n"
    "      return (float4(col.rgb, 1.0) * col.a * sa) * cover;\n"
    "    }\n"
    "    [branch] if (I.pd.x <= -2.5) {\n"
    "      float d_sh = sd_popover_arrow(p, I.rect, s_rr0, I.pd.x);\n"
    "      float sig = max(I.prm.w, 0.25);\n"
    "      float a = 0.5 * (1.0 - mb_erf(d_sh / (sig * 1.41421356)));\n"
    "      if (I.c2.x > 0.5) {\n"
    "        float db = sd_popover_arrow(p + float2(0.0, I.c2.y), I.rect, s_rr0, I.pd.x);\n"
    "        a *= saturate(0.5 + db * scale);\n"
    "      }\n"
    "      return (float4(col.rgb, 1.0) * col.a * a) * cover;\n"
    "    }\n"
    "    // as Core Animation's: the shape blurred, sigma its radius (corner.sl mb_shadow)\n"
    "    float a = mb_shadow(local_q, hs, rad, max(I.prm.w, 0.25));\n"
    "    // glass's: only outside its box (c2.y above it)\n"
    "    if (I.c2.x > 0.5) {\n"
    "      float2 q = local_q + float2(0.0, I.c2.y);\n"
    "      float db = mb_sd_box(q, hs, mb_corner_of(q, I.rr), band);\n"
    "      a *= saturate(0.5 + db * scale);\n"
    "    }\n"
    "    return (float4(col.rgb, 1.0) * col.a * a) * cover;\n"
    "  }\n"
    "  float a = clamp(0.5 - d * scale, 0.0, 1.0);\n"
    "  if (kind == 16) {\n"
    "    // a linear gradient (CSS's): col at its start, c2 at its end, along pad.yz through its middle, as long as its\n"
    "    // corners need; mixed premultiplied, dithered as it is written to 8 bits (corner.sl mb_dither)\n"
    "    float2 gd = I.pd.yz / max(length(I.pd.yz), 1e-6);\n"
    "    float gt = saturate(dot(p - c, gd) / max(abs(I.rect.z * gd.x) + abs(I.rect.w * gd.y), 1e-6) + 0.5);\n"
    "    float4 gf = lerp(float4(col.rgb, 1.0) * col.a, float4(I.c2.rgb, 1.0) * I.c2.a, gt);\n"
    "    float gn = mb_dither(p * scale) * gf.a / 255.0;\n"
    "    gf.rgb = clamp(gf.rgb + float3(gn, gn, gn), float3(0.0, 0.0, 0.0), float3(gf.a, gf.a, gf.a));\n"
    "    return (gf * a) * cover;\n"
    "  }\n"
    "  if (kind == 5) {\n"
    "    // frosted: the blurred copy, saturated, the tint over it; the rim (a hairline inside the edge, the top left lit,\n"
    "    // the foot and right less), 0.5 wide\n"
    "    float3 g3 = backdrop(p);\n"
    "    float lg = luma(g3);\n"
    "    // UIScrollEdgeEffect.soft's veil and saturation follow its mask, Core Animation's easeInEaseOut\n"
    "    // (cubic-bezier(0.42, 0, 0.58, 1)) closed form within 1/255: 0.52 smoothstep + 0.48 smootherstep, to the 0.92\n"
    "    float f_clamped = saturate(fade_r);\n"
    "    float s3 = f_clamped * f_clamped * (3.0 - 2.0 * f_clamped);\n"
    "    float s5 = f_clamped * f_clamped * f_clamped * (f_clamped * (f_clamped * 6.0 - 15.0) + 10.0);\n"
    "    float m_soft = 0.52 * s3 + 0.48 * s5;\n"
    "    float soft_w = pow(max(m_soft, 0.0), 0.92);\n"
    "    float ps = prog_glass ? soft_w : 1.0;\n"
    "    float sat = prog_glass ? lerp(1.0, I.prm.z, ps) : I.prm.z;\n"
    "    g3 = max(lerp(float3(lg, lg, lg), g3, sat), 0.0);\n"
    "    float ta = prog_glass ? (col.a * soft_w) : col.a;\n"
    "    g3 = g3 * (1.0 - ta) + col.rgb * ta;\n"
    "    if (I.c2.x + I.c2.y + I.c2.z > 0.0) {\n"
    "      float edge = saturate(0.5 + (d + 0.5) * scale);\n"
    "      float lit = 0.0, back = 0.0;\n"
    "      [loop] for (int ri = 0; ri < 2; ri++) {\n"
    "        float2 rp = (ri == 0) ? (p - 0.5) : (p + 0.5);\n"
    "        float rv = saturate(0.5 + (tail_05 ? sd_bubble_shape(rp, I.rect, s_rr0, I.pd.w) : notch_cut(sd_rr(rp, I.rect, I.rr), rp, I.rect, I.pd)) * scale);\n"
    "        if (ri == 0) lit = rv; else back = rv;\n"
    "      }\n"
    "      g3 = lerp(g3, float3(1.0, 1.0, 1.0), I.c2.x * edge);\n"
    "      g3 = lerp(g3, float3(1.0, 1.0, 1.0), I.c2.y * lit);\n"
    "      g3 = lerp(g3, float3(1.0, 1.0, 1.0), I.c2.z * back);\n"
    "    }\n"
    "    // dithered as it is written to 8 bits, so its slopes do not band (corner.sl mb_dither)\n"
    "    g3 += mb_dither(p * scale) * ps / 255.0;\n"
    "    float edge_a = prog_glass ? smoothstep(0.0, 0.04, fade_r) : 1.0;\n"
    "    return (float4(g3, 1.0) * (a * I.c2.w * edge_a)) * cover;\n"
    "  }\n"
    "  float4 fill = float4(col.rgb, 1.0) * col.a;\n"
    "  float bw = I.prm.z;\n"
    "  if (bw > 0.0) {\n"
    "    float inner = clamp(0.5 - (d + bw) * scale, 0.0, 1.0);\n"
    "    if (I.c2.a < 0.0) {\n"
    "      float ra = min(-I.c2.a, 1.0);\n"
    "      float denom = 1.0 - a * (1.0 - inner) * cover * ra;\n"
    "      return (col.a > 0.0 && denom > 1e-4) ? fill * clamp((a * inner * cover) / denom, 0.0, 1.0) : float4(0.0, 0.0, 0.0, 0.0);\n"
    "    }\n"
    "    float4 bc = float4(I.c2.rgb, 1.0) * I.c2.a;\n"
    "    fill = lerp(bc, fill, inner);\n"
    "  }\n"
    "  return (fill * a) * cover;\n"
    "}\n"
    "// the flat pipeline: a ground's colour where it is covered whole, cut by straight clips alone (bands.h mb_pieces):\n"
    "// what fmain writes there, nothing worked out\n"
    "FOut fflat(VOut I) {\n"
    "  FOut o;\n"
    "  o.c = float4(I.color.rgb, 1.0) * I.color.a;\n"
    "  o.w = o.c.aaaa;\n"
    "  return o;\n"
    "}\n";

// glass's passes over its copy of what is under it
static const char *post_src =
    "// The backdrop's passes: pa.xy the source's texel, pa.z 1 halving (dual Kawase's down), 2 a Gaussian along pb.zw of\n"
    "// deviation pa.w (texels); pb.xy the last texel's centre of what the source holds\n"
    "cbuffer PU : register(b0) { float4 pa; float4 pb; float4 pc[9]; };\n"
    "Texture2D src : register(t0);\n"
    "SamplerState samp : register(s0);\n"
    "float4 vpost(uint vid : SV_VertexID) : SV_Position {\n"
    "  return float4(vid == 1 ? 3.0 : -1.0, vid == 2 ? -3.0 : 1.0, 0.0, 1.0);\n"
    "}\n"
    "float4 fpost(float4 pos : SV_Position) : SV_Target {\n"
    "  float2 ts = pa.xy;\n"
    "  float2 lo = ts * 0.5, hi = pb.xy;\n"
    "  if (pa.z > 5.5) {\n"
    "    float2 uv = pos.xy * ts;\n"
    "    float2 dir = pb.zw * ts;\n"
    "    float sg = pa.w;\n"
    "    float k = -0.5 / (sg * sg);\n"
    "    float4 c0 = src.SampleLevel(samp, clamp(uv, lo, hi), 0);\n"
    "    float4 oS = c0;\n"
    "    float3 oL = pow(max(c0.rgb, float3(0.0, 0.0, 0.0)), float3(2.2, 2.2, 2.2));\n"
    "    float wsum = 1.0;\n"
    "    int n = int(ceil(sg * 3.0));\n"
    "    [loop] for (int i = 1; i <= 64; i += 2) {\n"
    "      if (i > n) break;\n"
    "      float w1 = exp(float(i * i) * k), w2 = exp(float((i + 1) * (i + 1)) * k);\n"
    "      float w = w1 + w2;\n"
    "      float off = (float(i) * w1 + float(i + 1) * w2) / w;\n"
    "      float4 cp = src.SampleLevel(samp, clamp(uv + dir * off, lo, hi), 0);\n"
    "      float4 cm = src.SampleLevel(samp, clamp(uv - dir * off, lo, hi), 0);\n"
    "      oS += (cp + cm) * w;\n"
    "      oL += (pow(max(cp.rgb, float3(0.0, 0.0, 0.0)), float3(2.2, 2.2, 2.2)) + pow(max(cm.rgb, float3(0.0, 0.0, 0.0)), float3(2.2, 2.2, 2.2))) * w;\n"
    "      wsum += 2.0 * w;\n"
    "    }\n"
    "    float4 outS = oS / wsum;\n"
    "    // Separable H+V bright-gated linear-light wide blur: exact for axis-aligned features, mildly directional on diagonals.\n"
    "    float3 outL = pow(max(oL / wsum, float3(0.0, 0.0, 0.0)), float3(1.0 / 2.2, 1.0 / 2.2, 1.0 / 2.2));\n"
    "    float bw = smoothstep(0.55, 0.82, 0.2126 * outS.r + 0.7152 * outS.g + 0.0722 * outS.b);\n"
    "    return float4(lerp(outS.rgb, outL, bw), outS.a);\n"
    "  }\n"
    "  if (pa.z < 1.5) {\n"
    "    float2 uv = pos.xy * 2.0 * ts;\n"
    "    float4 s = src.SampleLevel(samp, clamp(uv, lo, hi), 0) * 4.0;\n"
    "    s += src.SampleLevel(samp, clamp(uv - ts, lo, hi), 0);\n"
    "    s += src.SampleLevel(samp, clamp(uv + ts, lo, hi), 0);\n"
    "    s += src.SampleLevel(samp, clamp(uv + float2(ts.x, -ts.y), lo, hi), 0);\n"
    "    s += src.SampleLevel(samp, clamp(uv + float2(-ts.x, ts.y), lo, hi), 0);\n"
    "    return s / 8.0;\n"
    "  }\n"
    "  float2 uv = pos.xy * ts;\n"
    "  float2 dir = pb.zw * ts;\n"
    "  float sg = pa.w;\n"
    "  float k = -0.5 / (sg * sg);\n"
    "  float4 s = src.SampleLevel(samp, clamp(uv, lo, hi), 0);\n"
    "  float wsum = 1.0;\n"
    "  int n = int(ceil(sg * 3.0));\n"
    "  [loop] for (int i = 1; i <= 64; i += 2) {\n"
    "    if (i > n) break;\n"
    "    float w1 = exp(float(i * i) * k), w2 = exp(float((i + 1) * (i + 1)) * k);\n"
    "    float w = w1 + w2;\n"
    "    float off = (float(i) * w1 + float(i + 1) * w2) / w;\n"
    "    s += (src.SampleLevel(samp, clamp(uv + dir * off, lo, hi), 0) + src.SampleLevel(samp, clamp(uv - dir * off, lo, hi), 0)) * w;\n"
    "    wsum += 2.0 * w;\n"
    "  }\n"
    "  return s / wsum;\n"
    "}\n";

static const char *ad_peak_src =
    "cbuffer AdU : register(b0) { float4 u_map; float4 u_uvc; float4 u_box; float4 u_param; };\n"
    "Texture2D bd : register(t0);\n"
    "SamplerState samp : register(s0);\n"
    "static float mb_ink_luma(float3 c) { return dot(c * c, float3(0.2126, 0.7152, 0.0722)); }\n"
    "float4 fad_peak(float4 pos : SV_Position) : SV_Target {\n"
    "  int lx = (int)pos.x;\n"
    "  float2 c = u_box.xy, h = u_box.zw;\n"
    "  float peak = 0.0;\n"
    "  [branch] if (u_uvc.z > u_uvc.x && u_uvc.w > u_uvc.y) {\n"
    "    float rx = max(h.x - 4.0, 0.0);\n"
    "    float ry = max(h.y - 4.0, 0.0);\n"
    "    int nx = rx > 0.0 ? (int)clamp(ceil(rx / 8.0), 1.0, 64.0) : 0;\n"
    "    int ny = ry > 0.0 ? (int)clamp(ceil(ry / 8.0), 1.0, 8.0) : 0;\n"
    "    float sx = nx > 0 ? rx / (float)nx : 0.0;\n"
    "    float sy = ny > 0 ? ry / (float)ny : 0.0;\n"
    "    [loop] for (int iy = 0; iy <= 16; iy++) {\n"
    "      if (iy > ny * 2) break;\n"
    "      float py = c.y + (float)(iy - ny) * sy;\n"
    "      [loop] for (int ix = lx; ix <= 128; ix += 32) {\n"
    "        if (ix > nx * 2) break;\n"
    "        float px = c.x + (float)(ix - nx) * sx;\n"
    "        float2 guv = float2(px, py) * u_map.xy + u_map.zw;\n"
    "        if (guv.x >= u_uvc.x && guv.x <= u_uvc.z && guv.y >= u_uvc.y && guv.y <= u_uvc.w) {\n"
    "          float y = mb_ink_luma(saturate(bd.SampleLevel(samp, guv, 0).rgb));\n"
    "          if (y > peak) {\n"
    "            peak = y;\n"
    "            if (peak >= 0.08) break;\n"
    "          }\n"
    "        }\n"
    "      }\n"
    "      if (peak >= 0.08) break;\n"
    "    }\n"
    "  }\n"
    "  return float4(saturate(peak), 0.0, 0.0, 1.0);\n"
    "}\n";

// The corner extension is a pass of its own, before the ordinary blur.
static const char *ad_src =
    "cbuffer AdU : register(b0) { float4 u_map; float4 u_uvc; float4 u_box; float4 u_param; };\n"
    "Texture2D bd : register(t0);\n"
    "Texture2D prev_ad : register(t1);\n"
    "Texture2D peak_ad : register(t2);\n"
    "SamplerState samp : register(s0);\n"
    "float luma(float3 c) { return dot(c, float3(0.2126, 0.7152, 0.0722)); }\n"
    "static float mb_ink_luma(float3 c) { return dot(c * c, float3(0.2126, 0.7152, 0.0722)); }\n"
    "float mb_unpack16(float2 rg) {\n"
    "  float hi = floor(saturate(rg.x) * 255.0 + 0.5);\n"
    "  float lo = floor(saturate(rg.y) * 255.0 + 0.5);\n"
    "  return (hi * 256.0 + lo) / 65535.0;\n"
    "}\n"
    "float2 mb_pack16(float v) {\n"
    "  float q = floor(saturate(v) * 65535.0 + 0.5);\n"
    "  float hi = floor(q / 256.0);\n"
    "  float lo = q - hi * 256.0;\n"
    "  return float2(hi / 255.0, lo / 255.0);\n"
    "}\n"
    "float4 fad(float4 pos : SV_Position) : SV_Target {\n"
    "  float is_dark = u_param.x;\n"
    "  bool is_inverting = u_param.y > 3.5;\n"
    "  float p1 = u_param.y - (is_inverting ? 4.0 : 0.0);\n"
    "  bool is_through = p1 > 1.5;\n"
    "  float is_new = p1 - (is_through ? 2.0 : 0.0);\n"
    "  float dt = u_param.z;\n"
    "  float hole_y = (is_dark > 0.5) ? 0.0 : 1.0;\n"
    "  float2 c = u_box.xy, h = u_box.zw;\n"
    "  float sum = 0.0, mx1 = -1.0, mx2 = -1.0, mn1 = 2.0, mn2 = 2.0;\n"
    "  [unroll] for (int iy = -1; iy <= 1; iy++) {\n"
    "    float py = c.y + float(iy) * (h.y * 0.60);\n"
    "    [unroll] for (int ix = -2; ix <= 2; ix++) {\n"
    "      float px = c.x + float(ix) * (h.x * 0.38);\n"
    "      float2 uv = clamp(float2(px, py) * u_map.xy + u_map.zw, u_uvc.xy, u_uvc.zw);\n"
    "      float4 smp = bd.SampleLevel(samp, uv, 0);\n"
    "      float a = is_through ? saturate(smp.a) : 1.0;\n"
    "      float y = mb_ink_luma(saturate(smp.rgb + (1.0 - a) * hole_y));\n"
    "      sum += y;\n"
    "      if (y > mx1) { mx2 = mx1; mx1 = y; } else if (y > mx2) { mx2 = y; }\n"
    "      if (y < mn1) { mn2 = mn1; mn1 = y; } else if (y < mn2) { mn2 = y; }\n"
    "    }\n"
    "  }\n"
    "  float bgL = (sum - mx1 - mx2 - mn1 - mn2) / 11.0;\n"
    "  int sid = int(u_param.w + 0.5);\n"
    "  float4 prev = prev_ad.Load(int3(sid, 0, 0));\n"
    "  float prevT = mb_unpack16(prev.rg);\n"
    "  float latch, target;\n"
    "  float slot_tint_a = (is_dark > 0.5) ? max(is_dark - (is_dark > 1.5 ? 2.0 : 1.0), 0.0) : max(-is_dark, 0.0);\n"
    "  if (is_dark > 0.5) {\n"
    "    float baseDens = lerp(0.404, slot_tint_a, smoothstep(0.405, 0.46, slot_tint_a));\n"
    "    float extra = saturate((baseDens - 0.404) / (1.0 - 0.404));\n"
    "    target = smoothstep(0.08, 0.42, bgL) * (1.0 - extra);\n"
    "    latch = 64.0 / 255.0;\n"
    "  } else {\n"
    "    float baseDens = lerp(0.404, slot_tint_a, smoothstep(0.405, 0.46, slot_tint_a));\n"
    "    float extra = saturate((baseDens - 0.404) / (1.0 - 0.404));\n"
    "    float c_eq = lerp(sqrt(max(bgL, 0.0)), 0.992, pow(extra, 1.35));\n"
    "    float effBgL = c_eq * c_eq;\n"
    "    float q = floor(extra * 46.0 + 0.5);\n"
    "    if (is_inverting) {\n"
    "      int pcode = int(floor(saturate(prev.b) * 255.0 + 0.5));\n"
    "      bool prev_dark = (is_new <= 0.5) && (pcode > 208);\n"
    "      bool on = prev_dark ? (effBgL <= 0.21) : (effBgL < 0.14);\n"
    "      target = on ? 1.0 : 0.0;\n"
    "      latch = on ? ((255.0 - q) / 255.0) : ((160.0 + q) / 255.0);\n"
    "    } else {\n"
    "      target = (1.0 - smoothstep(0.06, 0.34, effBgL)) * (1.0 - extra);\n"
    "      latch = q / 255.0;\n"
    "    }\n"
    "  }\n"
    "  float nextT;\n"
    "  if (is_new > 0.5 || dt >= 1.0 || slot_tint_a >= 0.88) nextT = target;\n"
    "  else if (dt <= 0.0) nextT = prevT;\n"
    "  else {\n"
    "    nextT = lerp(prevT, target, 1.0 - exp(-dt / 0.070));\n"
    "    if (abs(nextT - target) < 0.003) nextT = target;\n"
    "  }\n"
    "  float outBgL = bgL;\n"
    "  [branch] if (is_dark > 0.5) {\n"
    "    outBgL = max(bgL, mx1);\n"
    "    [branch] if (outBgL < 0.08 && u_uvc.z > u_uvc.x && u_uvc.w > u_uvc.y) {\n"
    "      uint pw, ph;\n"
    "      peak_ad.GetDimensions(pw, ph);\n"
    "      [branch] if (pw >= 32u && (uint)sid < ph) {\n"
    "        [loop] for (int lx = 0; lx < 32; lx++) {\n"
    "          float y = peak_ad.Load(int3(lx, sid, 0)).r;\n"
    "          if (y > outBgL) {\n"
    "            outBgL = y;\n"
    "            if (outBgL >= 0.08) break;\n"
    "          }\n"
    "        }\n"
    "      }\n"
    "    }\n"
    "  }\n"
    "  return float4(mb_pack16(nextT), latch, saturate(outBgL));\n"
    "}\n";

static const char *edge_src =
    "#define MB_CONTAINED_LOOP [loop]\n"
    MB_CORNER_SL
    "cbuffer PU : register(b0) { float4 pa; float4 pb; float4 pc[9]; };\n"
    "Texture2D src : register(t0);\n"
    "SamplerState samp : register(s0);\n"
    "float4 fedge(float4 pos : SV_Position) : SV_Target {\n"
    "  float2 ts = pa.xy;\n"
    "  float2 lo = ts * 0.5, hi = pb.xy;\n"
    "  float2 p = pc[0].xy + pos.xy * pc[0].zw;\n"
    "  p = mb_contained_point(p, pc[1], pc[2], pc[3], pc[4], pc[5], pc[6], pc[7], pc[8], pc[0].z);\n"
    "  return src.SampleLevel(samp, clamp((p - pc[0].xy) / pc[0].zw * ts, lo, hi), 0);\n"
    "}\n";

static const char *under_src =
    MB_CORNER_SL
    "cbuffer PU : register(b0) { float4 pa; float4 pb; float4 map; float4 box; float4 rr; float4 pad[6]; };\n"
    "Texture2D src : register(t0);\n"
    "SamplerState samp : register(s0);\n"
    "float4 funder(float4 pos : SV_Position) : SV_Target {\n"
    "  float2 p = (pos.xy + pa.xy) / pa.z;\n"
    "  float2 hh = box.zw * 0.5;\n"
    "  float r = min(abs(mb_corner_of(p - box.xy - hh, rr)), min(hh.x, hh.y));\n"
    "  float2 q = abs(p - box.xy - hh) - hh + r;\n"
    "  if (length(max(q, 0.0)) + min(max(q.x, q.y), 0.0) - r > 0.0) discard;\n"
    "  float2 uv = map.xy + saturate((p - box.xy) / max(box.zw, float2(1e-4, 1e-4))) * map.zw;\n"
    "  return float4(src.SampleLevel(samp, uv, 0).rgb, 1.0);\n"
    "}\n";

static const char *prog_src =
    "cbuffer PU : register(b0) { float4 pa; float4 pb; float4 pc[9]; };\n"
    "Texture2D lv0 : register(t0); Texture2D lv1 : register(t1); Texture2D lv2 : register(t2); Texture2D lv3 : register(t3);\n"
    "SamplerState samp : register(s0);\n"
    "// A progressive blur's look at deviation target_px (whole-size pixels) from its levels: lv0 whole size, lv1..lv3\n"
    "// each Gaussian to sp^(j/k); under lv1's an exact 3x3 / 7x7 Gaussian of lv0 going over to lv1, above it between\n"
    "// the levels by the log of the deviation, at sp or more the top level itself\n"
    "float4 prog_pyr(float4 pos, float4 m0, float4 m1, float4 m2, float4 m3, float sp, float kf, float target_px) {\n"
    "  int ki = int(kf + 0.5);\n"
    "  if (target_px >= sp) {\n"
    "    if (ki <= 1) return lv1.SampleLevel(samp, clamp(pos.xy * m1.xy, m1.xy * 1.0, m1.zw), 0);\n"
    "    if (ki == 2) return lv2.SampleLevel(samp, clamp(pos.xy * m2.xy, m2.xy * 2.0, m2.zw), 0);\n"
    "    return lv3.SampleLevel(samp, clamp(pos.xy * m3.xy, m3.xy * 4.0, m3.zw), 0);\n"
    "  }\n"
    "  float sig1 = pow(sp, 1.0 / kf);\n"
    "  if (target_px <= sig1 || kf <= 1.05) {\n"
    "    float2 uv0_min = m0.xy * 0.5, uv0_max = m0.zw;\n"
    "    float2 c_uv = pos.xy * m0.xy;\n"
    "    float4 g_small;\n"
    "    if (target_px <= 0.01) {\n"
    "      g_small = lv0.SampleLevel(samp, clamp(c_uv, uv0_min, uv0_max), 0);\n"
    "    } else if (target_px <= 0.55) {\n"
    "      // Exact separable 3x3 Gaussian via 2x2 bilinear taps (center weight 0.5 split across +-o1)\n"
    "      float inv2 = -0.5 / (target_px * target_px);\n"
    "      float w1 = exp(inv2);\n"
    "      float o1 = w1 / (0.5 + w1);\n"
    "      float2 ox = float2(o1, 0.0) * m0.xy;\n"
    "      float2 oy = float2(0.0, o1) * m0.xy;\n"
    "      g_small = (lv0.SampleLevel(samp, clamp(c_uv - ox - oy, uv0_min, uv0_max), 0) +\n"
    "                 lv0.SampleLevel(samp, clamp(c_uv + ox - oy, uv0_min, uv0_max), 0) +\n"
    "                 lv0.SampleLevel(samp, clamp(c_uv - ox + oy, uv0_min, uv0_max), 0) +\n"
    "                 lv0.SampleLevel(samp, clamp(c_uv + ox + oy, uv0_min, uv0_max), 0)) * 0.25;\n"
    "    } else {\n"
    "      // Exact separable 7x7 Gaussian via 4x4 bilinear taps (zero gaps, zero comb ghosting)\n"
    "      float inv2 = -0.5 / (target_px * target_px);\n"
    "      float w1 = exp(inv2);\n"
    "      float w2 = exp(4.0 * inv2);\n"
    "      float w3 = exp(9.0 * inv2);\n"
    "      float W1 = 0.5 + w1;\n"
    "      float W2 = w2 + w3;\n"
    "      float o1 = w1 / W1;\n"
    "      float o2 = (2.0 * w2 + 3.0 * w3) / max(W2, 1e-6);\n"
    "      float inv_sum = 0.5 / (W1 + W2);\n"
    "      float p1 = W1 * inv_sum;\n"
    "      float p2 = W2 * inv_sum;\n"
    "      float ox[4] = {-o2, -o1, o1, o2};\n"
    "      float pw[4] = {p2, p1, p1, p2};\n"
    "      g_small = float4(0.0, 0.0, 0.0, 0.0);\n"
    "      [unroll] for (int iy = 0; iy < 4; iy++) {\n"
    "        float4 row = float4(0.0, 0.0, 0.0, 0.0);\n"
    "        float uy = clamp(c_uv.y + ox[iy] * m0.y, uv0_min.y, uv0_max.y);\n"
    "        [unroll] for (int ix = 0; ix < 4; ix++) {\n"
    "          float ux = clamp(c_uv.x + ox[ix] * m0.x, uv0_min.x, uv0_max.x);\n"
    "          row += lv0.SampleLevel(samp, float2(ux, uy), 0) * pw[ix];\n"
    "        }\n"
    "        g_small += row * pw[iy];\n"
    "      }\n"
    "    }\n"
    "    float blend_lo = min(1.1, sig1 * 0.45);\n"
    "    float bt = saturate((target_px - blend_lo) / max(sig1 - blend_lo, 1e-4));\n"
    "    float blend1 = bt > 0.0 ? pow(bt, 1.8) : 0.0;\n"
    "    if (blend1 > 0.0) {\n"
    "      float4 c_lv1 = lv1.SampleLevel(samp, clamp(pos.xy * m1.xy, m1.xy * 1.0, m1.zw), 0);\n"
    "      return lerp(g_small, c_lv1, blend1);\n"
    "    }\n"
    "    return g_small;\n"
    "  }\n"
    "  // three levels (k 3): lv2 at the soft core, 3.25 of 32 (mb_prog_level_px), between lv1 and lv3 by the log of the\n"
    "  // deviation, so a core of lv2 is a level itself, never lv1 mixed in\n"
    "  if (kf > 2.5) {\n"
    "    float sig2 = min(pow(sp, 2.0 / 3.0), max(sig1 * 1.35, sp * 0.1015625));\n"
    "    if (target_px <= sig2) {\n"
    "      return lerp(lv1.SampleLevel(samp, clamp(pos.xy * m1.xy, m1.xy * 1.0, m1.zw), 0), lv2.SampleLevel(samp, clamp(pos.xy * m2.xy, m2.xy * 2.0, m2.zw), 0), clamp(log(target_px / sig1) / max(log(sig2 / sig1), 1e-4), 0.0, 1.0));\n"
    "    }\n"
    "    return lerp(lv2.SampleLevel(samp, clamp(pos.xy * m2.xy, m2.xy * 2.0, m2.zw), 0), lv3.SampleLevel(samp, clamp(pos.xy * m3.xy, m3.xy * 4.0, m3.zw), 0), clamp(log(target_px / sig2) / max(log(sp / sig2), 1e-4), 0.0, 1.0));\n"
    "  }\n"
    "  float lv_u = clamp(1.0 + (kf - 1.0) * log(target_px / sig1) / max(log(sp / sig1), 1e-4), 1.0, kf);\n"
    "  int idx = min(int(floor(lv_u)), ki - 1);\n"
    "  if (idx < 0) idx = 0;\n"
    "  float f = lv_u - float(idx);\n"
    "  float4 c0, c1;\n"
    "  if (idx == 0) {\n"
    "    c0 = lv0.SampleLevel(samp, clamp(pos.xy * m0.xy, m0.xy * 0.5, m0.zw), 0);\n"
    "    c1 = lv1.SampleLevel(samp, clamp(pos.xy * m1.xy, m1.xy * 1.0, m1.zw), 0);\n"
    "  } else if (idx == 1) {\n"
    "    c0 = lv1.SampleLevel(samp, clamp(pos.xy * m1.xy, m1.xy * 1.0, m1.zw), 0);\n"
    "    c1 = lv2.SampleLevel(samp, clamp(pos.xy * m2.xy, m2.xy * 2.0, m2.zw), 0);\n"
    "  } else {\n"
    "    c0 = lv2.SampleLevel(samp, clamp(pos.xy * m2.xy, m2.xy * 2.0, m2.zw), 0);\n"
    "    c1 = lv3.SampleLevel(samp, clamp(pos.xy * m3.xy, m3.xy * 4.0, m3.zw), 0);\n"
    "  }\n"
    "  return lerp(c0, c1, f);\n"
    "}\n"
    "float4 fprog(float4 pos : SV_Position) : SV_Target {\n"
    "  if (pa.z > 4.5) {\n"
    "    float2 ts = pa.xy;\n"
    "    float2 lo = ts * 0.5, hi = pb.xy;\n"
    "    float4 cSharp;\n"
    "    float sg = pa.w;\n"
    "    if (sg > 0.3) {\n"
    "      float2 uv = pos.xy * ts;\n"
    "      float2 dir = pb.zw * ts;\n"
    "      float k = -0.5 / (sg * sg);\n"
    "      float4 o = lv0.SampleLevel(samp, clamp(uv, lo, hi), 0);\n"
    "      float wsum = 1.0;\n"
    "      int n = int(ceil(sg * 3.0));\n"
    "      [loop] for (int i = 1; i <= 64; i += 2) {\n"
    "        if (i > n) break;\n"
    "        float w1 = exp(float(i * i) * k), w2 = exp(float((i + 1) * (i + 1)) * k);\n"
    "        float w = w1 + w2;\n"
    "        float off = (float(i) * w1 + float(i + 1) * w2) / w;\n"
    "        o += (lv0.SampleLevel(samp, clamp(uv + dir * off, lo, hi), 0) + lv0.SampleLevel(samp, clamp(uv - dir * off, lo, hi), 0)) * w;\n"
    "        wsum += 2.0 * w;\n"
    "      }\n"
    "      cSharp = o / wsum;\n"
    "    } else if (pc[4].w > 0.001) {\n"
    "      float2 uv = pos.xy * ts;\n"
    "      float2 ox = float2(pc[4].w, 0.0) * ts;\n"
    "      float2 oy = float2(0.0, pc[4].w) * ts;\n"
    "      cSharp = (lv0.SampleLevel(samp, clamp(uv - ox - oy, lo, hi), 0) +\n"
    "                lv0.SampleLevel(samp, clamp(uv + ox - oy, lo, hi), 0) +\n"
    "                lv0.SampleLevel(samp, clamp(uv - ox + oy, lo, hi), 0) +\n"
    "                lv0.SampleLevel(samp, clamp(uv + ox + oy, lo, hi), 0)) * 0.25;\n"
    "    } else {\n"
    "      cSharp = lv0.SampleLevel(samp, clamp(pos.xy * ts, lo, hi), 0);\n"
    "    }\n"
    "    float4 cWide = lv3.SampleLevel(samp, clamp(pos.xy * pc[5].xy, pc[5].zw * 0.5, pc[4].xy), 0);\n"
    "    return lerp(cWide, cSharp, pc[4].z);\n"
    "  }\n"
    "  float2 p = pc[0].xy + pos.xy * pc[0].zw;\n"
    "  float ramp = 1.0;\n"
    "  if (pc[1].y != 0.0) ramp *= saturate((p.y - pc[1].x) / abs(pc[1].y));\n"
    "  if (pc[1].w != 0.0) ramp *= saturate((pc[1].z - p.y) / abs(pc[1].w));\n"
    "  if (pc[2].y != 0.0) ramp *= saturate((p.x - pc[2].x) / abs(pc[2].y));\n"
    "  if (pc[2].w != 0.0) ramp *= saturate((pc[2].z - p.x) / abs(pc[2].w));\n"
    "  float sp = max(pc[3].x, 1.0);\n"
    "  float kf = pc[3].y;\n"
    "  float4 m0 = pc[4], m1 = pc[5], m2 = pc[6], m3 = pc[7];\n"
    "  if (kf < 0.5) return lv0.SampleLevel(samp, clamp(pos.xy * m0.xy, m0.xy * 0.5, m0.zw), 0);\n"
    "  float r = saturate(ramp);\n"
    "  if (r <= 0.0) return lv0.SampleLevel(samp, clamp(pos.xy * m0.xy, m0.xy * 0.5, m0.zw), 0);\n"
    "  // UIScrollEdgeEffect.soft: the mask m, easeInEaseOut (0.52 smoothstep + 0.48 smootherstep, within 1/255), drives\n"
    "  // two Gaussians from the same levels, a core of 3.25/32 of the deviation (lv2 whole) under the whole deviation (lv3;\n"
    "  // with fewer levels sp sqrt(m)), the halo 0.60 m of it; whole (r 1) the core still shows: no seam where the ramp tops out\n"
    "  float s3 = r * r * (3.0 - 2.0 * r);\n"
    "  float s5 = r * r * r * (r * (r * 6.0 - 15.0) + 10.0);\n"
    "  float m = 0.52 * s3 + 0.48 * s5;\n"
    "  float core_px = sp * 0.1015625 * m;\n"
    "  float w_halo = 0.60 * m;\n"
    "  float4 c_core = prog_pyr(pos, m0, m1, m2, m3, sp, kf, core_px);\n"
    "  // (a branch, not ?:, which HLSL evaluates both sides of)\n"
    "  float4 c_halo;\n"
    "  [branch] if (kf > 2.5) c_halo = lv3.SampleLevel(samp, clamp(pos.xy * m3.xy, m3.xy * 4.0, m3.zw), 0);\n"
    "  else c_halo = prog_pyr(pos, m0, m1, m2, m3, sp, kf, sp * sqrt(m));\n"
    "  return lerp(c_core, c_halo, w_halo);\n"
    "}\n";

// Separate HLSL source for the lossless axis-aligned rect fast path (kept outside shader_src so baked shader keys stay intact).
static const char *rect_src =
    "cbuffer U : register(b0) { float2 vp; float scale; float inv_atlas; float2 origin; float2 _pad2; float blur_layer; };\n"
    "struct VOut { float4 pos : SV_Position; nointerpolation float4 rot : ROT;\n"
    "  nointerpolation float4 rect : INST0; nointerpolation float4 prm : INST1;\n"
    "  nointerpolation float4 color : INST2; nointerpolation float4 c2 : INST3;\n"
    "  nointerpolation float4 clip : INST4; nointerpolation float4 pd : INST5; nointerpolation float4 rc : INST6;\n"
    "  nointerpolation uint4 rs_ors : INST7; nointerpolation float4 rr : INST8;\n"
    "  nointerpolation float4 oclip : INST9; nointerpolation float4 orc : INST10;\n"
    "  float4 ramp : INST11; nointerpolation float4 fade_lengths : INST12; nointerpolation float4 rclip : INST13; };\n"
    "struct FOut { float4 c : SV_Target0; float4 w : SV_Target1; };\n"
    "// A point c in pixels at scale s, quantized to a 64th of one (damage scroll_shift.pion shift_q64): moved whole pixels,\n"
    "// it moves by exactly those, however c rounded in Float32, so a pixel is cut, covered and sampled the same. Left c * s\n"
    "// where 64ths of it would leave Float32's whole numbers (past 200000 px) or s is out of reason (no clip's 1e9 bounds).\n"
    "float mb_qpx(float c, float s) {\n"
    "  float p = c * s;\n"
    "  if (!(s >= 1.0e-3 && s <= 1.0e4 && abs(p) <= 200000.0)) return p;\n"
    "  return floor(p * 64.0 + 0.5) / 64.0;\n"
    "}\n"
    "FOut frect(VOut I) {\n"
    "  float2 p = I.pos.xy / scale + origin;\n"
    "  float2 fp = I.pos.xy + origin * scale;\n"
    "  float4 cq = float4(mb_qpx(I.clip.x, scale), mb_qpx(I.clip.y, scale), mb_qpx(I.clip.z, scale), mb_qpx(I.clip.w, scale));\n"
    "  if (fp.x < cq.x || fp.y < cq.y || fp.x > cq.z || fp.y > cq.w) discard;\n"
    "  float2 hs = I.rect.zw * 0.5;\n"
    "  float2 q = abs(blur_layer > 0.0 ? (I.pos.xy - I.rot.zw) / scale - hs : p - (I.rect.xy + hs)) - hs;\n"
    "  float d = length(max(q, 0.0)) + min(max(q.x, q.y), 0.0);\n"
    "  float a = clamp(0.5 - d * scale, 0.0, 1.0);\n"
    "  FOut o;\n"
    "  o.c = (float4(I.color.rgb, 1.0) * I.color.a) * a;\n"
    "  o.w = o.c.aaaa;\n"
    "  return o;\n"
    "}\n";

static int fast_rect_enabled(void) {
  static int enabled = -1;
  if (enabled < 0) {
    const wchar_t *e = mb_win_env(L"INVAR_FAST_RECT");
    enabled = (e && e[0] == L'0' && e[1] == L'\0') ? 0 : 1;
  }
  return enabled;
}

static int mb_rect_avoids_clip_corners(float x0, float y0, float x1, float y1,
                                       const float *c, const float *r, const float *s, float pad) {
  float r0 = r[0], r1 = r[1], r2 = r[2], r3 = r[3];
  if (r0 <= 0.0f && r1 <= 0.0f && r2 <= 0.0f && r3 <= 0.0f) return 1;
  if (x0 < c[0] + pad || y0 < c[1] + pad || x1 > c[2] - pad || y1 > c[3] - pad) return 0;
  if (r0 > 0.0f) {
    float l = r0 * (s[0] >= 1.0f ? 1.25f : 1.75f) + 1.0f;
    if (x0 < c[0] + l && y0 < c[1] + l) return 0;
  }
  if (r1 > 0.0f) {
    float l = r1 * (s[1] >= 1.0f ? 1.25f : 1.75f) + 1.0f;
    if (x1 > c[2] - l && y0 < c[1] + l) return 0;
  }
  if (r2 > 0.0f) {
    float l = r2 * (s[2] >= 1.0f ? 1.25f : 1.75f) + 1.0f;
    if (x1 > c[2] - l && y1 > c[3] - l) return 0;
  }
  if (r3 > 0.0f) {
    float l = r3 * (s[3] >= 1.0f ? 1.25f : 1.75f) + 1.0f;
    if (x0 < c[0] + l && y1 > c[3] - l) return 0;
  }
  return 1;
}

static int is_simple_rect(const float *f, int32_t i) {
  const float *b = f + (size_t)i * MB_INST;
  if (!((int)(b[5] + 0.5f) == 0 && b[2] >= 0.0f && b[3] >= 0.0f && b[6] <= 0.0f &&
        b[20] == 0.0f && b[21] == 0.0f && b[22] == 0.0f && b[23] == 0.0f &&
        b[32] == 0.0f && b[4] == 0.0f && b[36] == 0.0f && b[37] == 0.0f && b[38] == 0.0f && b[39] == 0.0f &&
        b[53] == 0.0f && b[55] == 0.0f && b[57] == 0.0f && b[59] == 0.0f)) return 0;
  if (b[44] < 0.0f || b[45] < 0.0f || b[46] < 0.0f || b[47] < 0.0f) return 0;
  float qx0 = b[0] - 1.0f, qy0 = b[1] - 1.0f, qx1 = b[0] + b[2] + 1.0f, qy1 = b[1] + b[3] + 1.0f;
  float pad = 4.5f;
  if (!mb_rect_avoids_clip_corners(qx0, qy0, qx1, qy1, b + 60, b + 24, b + 28, pad)) return 0;
  if (!mb_rect_avoids_clip_corners(qx0, qy0, qx1, qy1, b + 40, b + 44, b + 48, pad)) return 0;
  return 1;
}

static int is_redundant_clear_rect(const float *f, int32_t i, float w, float h, float cr, float cg, float cb) {
  if (w <= 0.0f || h <= 0.0f || !is_simple_rect(f, i)) return 0;
  const float *b = f + (size_t)i * MB_INST;
  return b[0] <= 0.0f && b[1] <= 0.0f && b[0] + b[2] >= w && b[1] + b[3] >= h &&
         b[16] <= 0.0f && b[17] <= 0.0f && b[18] >= w && b[19] >= h &&
         fabsf(b[11] - 1.0f) <= 1e-6f &&
         fabsf(b[8] - cr) <= 1e-6f && fabsf(b[9] - cg) <= 1e-6f && fabsf(b[10] - cb) <= 1e-6f;
}

// A shader's bytecode kept on disk once compiled (shader_dir: an app's own folder, or the one its program says; a
// program that is neither, a demo, keeps none), so a run after the first takes it from there: compiling these at level
// 3 took 2.4 to 3.6 s of a window's start on a fast machine (measured on an RTX 5080's, 2026-11-13), all of it before
// the first frame. A file's name is of all it is compiled of (its source, entry, target, defines, the compiler's
// version and the level), so a changed shader, or another compiler, is compiled anew and kept beside the old, and
// programs that share a folder share what is the same. A file says how long its bytecode is and its hash before it:
// one cut short or damaged is deleted and compiled again, never handed to the device. One that cannot be read or
// written is compiled as before.
#include "win_shaders_baked.h"

struct ShaderKept {
  char magic[4];  // "MBSH"
  UINT32 size;
  UINT64 hash;
};

static UINT64 shader_fnv(const void *p, size_t n, UINT64 h) {
  const unsigned char *b = (const unsigned char *)p;
  for (size_t i = 0; i < n; i++) {
    h ^= b[i];
    h *= 1099511628211ULL;
  }
  return h;
}

static const UINT64 shader_fnv_start = 1469598103934665603ULL;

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

// Where the bytecode of `key` is kept (false: nowhere).
static bool shader_path(wchar_t *out, size_t cap, UINT64 key) {
  InitOnceExecuteOnce(&shader_dir_once, shader_dir_find, NULL, NULL);
  if (!*shader_dir) return false;
  int n = _snwprintf(out, cap, L"%ls\\%016llx.cso", shader_dir, (unsigned long long)key);
  return n > 0 && (size_t)n < cap;
}

// Local ID3DBlob for cached or baked bytecode so reading shaders never loads d3dcompiler_47.dll.
struct KeptBlob final : public ID3DBlob {
  LONG refs = 1;
  SIZE_T size = 0;
  void *bytes = NULL;
  static KeptBlob *made(SIZE_T n) {
    KeptBlob *b = new (std::nothrow) KeptBlob();
    if (!b) return NULL;
    b->bytes = malloc(n ? n : 1);
    if (!b->bytes) {
      delete b;
      return NULL;
    }
    b->size = n;
    return b;
  }
  ~KeptBlob() { free(bytes); }
  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID id, void **out) override {
    if (!out) return E_POINTER;
    if (id == __uuidof(IUnknown) || id == __uuidof(ID3D10Blob)) {
      *out = static_cast<ID3DBlob *>(this);
      AddRef();
      return S_OK;
    }
    *out = NULL;
    return E_NOINTERFACE;
  }
  ULONG STDMETHODCALLTYPE AddRef() override { return (ULONG)InterlockedIncrement(&refs); }
  ULONG STDMETHODCALLTYPE Release() override {
    LONG n = InterlockedDecrement(&refs);
    if (!n) delete this;
    return (ULONG)n;
  }
  LPVOID STDMETHODCALLTYPE GetBufferPointer() override { return bytes; }
  SIZE_T STDMETHODCALLTYPE GetBufferSize() override { return size; }
};

// The bytecode kept at `path`, whole and as it was written; NULL (the file deleted where it is there and is not that).
static ID3DBlob *shader_kept(const wchar_t *path) {
  HANDLE f = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
  if (f == INVALID_HANDLE_VALUE) return NULL;
  ShaderKept head;
  LARGE_INTEGER size;
  ID3DBlob *blob = NULL;
  DWORD got = 0;
  bool ok = GetFileSizeEx(f, &size) && ReadFile(f, &head, sizeof head, &got, NULL) && got == sizeof head &&
            memcmp(head.magic, "MBSH", 4) == 0 && head.size > 0 && head.size < (64u << 20) &&
            size.QuadPart == (LONGLONG)sizeof head + (LONGLONG)head.size &&
            (blob = KeptBlob::made(head.size)) != NULL &&
            ReadFile(f, blob->GetBufferPointer(), head.size, &got, NULL) && got == head.size &&
            shader_fnv(blob->GetBufferPointer(), head.size, shader_fnv_start) == head.hash;
  CloseHandle(f);
  if (ok) return blob;
  if (blob) blob->Release();
  DeleteFileW(path);
  return NULL;
}

static void shader_keep(const wchar_t *path, ID3DBlob *code) {
  if (code->GetBufferSize() == 0 || code->GetBufferSize() >= (64u << 20)) return;
  // (written whole under another name and moved into place: a run reading it meanwhile reads none or all of it; the
  // name its thread's, the kinds' shaders being compiled on another: make_kinds)
  wchar_t part[MAX_PATH * 2 + 32];
  int n = _snwprintf(part, MAX_PATH * 2 + 32, L"%ls.%lu.%lu.part", path, GetCurrentProcessId(), GetCurrentThreadId());
  if (n < 0 || n >= MAX_PATH * 2 + 32) return;
  HANDLE f = CreateFileW(part, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL);
  if (f == INVALID_HANDLE_VALUE) return;
  ShaderKept head;
  memcpy(head.magic, "MBSH", 4);
  head.size = (UINT32)code->GetBufferSize();
  head.hash = shader_fnv(code->GetBufferPointer(), head.size, shader_fnv_start);
  DWORD put = 0;
  bool ok = WriteFile(f, &head, sizeof head, &put, NULL) && put == sizeof head &&
            WriteFile(f, code->GetBufferPointer(), head.size, &put, NULL) && put == head.size;
  CloseHandle(f);
  if (!ok || !MoveFileExW(part, path, MOVEFILE_REPLACE_EXISTING)) DeleteFileW(part);
}

static volatile LONG shader_baked_hits = 0;
static volatile LONG shader_disk_hits = 0;
static volatile LONG shader_runtime_compiles = 0;

extern "C" void invar_win_shader_stats(int *baked_hits, int *disk_hits, int *runtime_compiles) {
  if (baked_hits) *baked_hits = (int)InterlockedCompareExchange(&shader_baked_hits, 0, 0);
  if (disk_hits) *disk_hits = (int)InterlockedCompareExchange(&shader_disk_hits, 0, 0);
  if (runtime_compiles) *runtime_compiles = (int)InterlockedCompareExchange(&shader_runtime_compiles, 0, 0);
}

extern "C" void invar_win_shader_stats_reset(void) {
  InterlockedExchange(&shader_baked_hits, 0);
  InterlockedExchange(&shader_disk_hits, 0);
  InterlockedExchange(&shader_runtime_compiles, 0);
}

static UINT64 shader_key(const char *entry, const char *target, const char *src, const D3D_SHADER_MACRO *defines) {
  UINT64 key = shader_fnv(src, strlen(src), shader_fnv_start);
  key = shader_fnv(entry, strlen(entry) + 1, key);
  key = shader_fnv(target, strlen(target) + 1, key);
  for (const D3D_SHADER_MACRO *d = defines; d && d->Name; d++) {
    key = shader_fnv(d->Name, strlen(d->Name) + 1, key);
    key = shader_fnv(d->Definition, strlen(d->Definition) + 1, key);
  }
  UINT32 made_by[2] = {D3D_COMPILER_VERSION, D3DCOMPILE_OPTIMIZATION_LEVEL3};
  return shader_fnv(made_by, sizeof made_by, key);
}

static bool shader_ignore_baked_env(void) {
  const wchar_t *ign = mb_win_env(L"INVAR_IGNORE_BAKED");
  return ign && *ign && *ign != L'0';
}

static ID3DBlob *shader_from_baked(UINT64 key) {
  for (int i = 0; baked_shaders[i].code; i++) {
    if (baked_shaders[i].key != key) continue;
    ID3DBlob *blob = KeptBlob::made(baked_shaders[i].size);
    if (blob) {
      size_t made = 0, took = 0;
      const char *why = ud_inflate(
          baked_shaders[i].code, baked_shaders[i].zsize,
          (unsigned char *)blob->GetBufferPointer(), baked_shaders[i].size,
          &made, &took);
      if (!why && made == baked_shaders[i].size && took == baked_shaders[i].zsize) {
        InterlockedIncrement(&shader_baked_hits);
        return blob;
      }
      fprintf(stderr, "baked shader %016llx: %s\n", (unsigned long long)key, why ? why : "size mismatch");
      blob->Release();
    }
  }
  return NULL;
}

#ifdef MB_NO_MOONBIT_H
// Some specialized shaders are optional in the host. A baked-only test must fail on those misses too.
static volatile LONG test_baked_miss = 0;
#endif

static ID3DBlob *compile_uncached(const char *entry, const char *target, const char *src,
                                  const D3D_SHADER_MACRO *defines, UINT64 key) {
#ifdef MB_NO_MOONBIT_H
  // Workers cannot use the test hosts' shared mb_win_env buffer.
  wchar_t require_baked[2];
  if (GetEnvironmentVariableW(L"INVAR_REQUIRE_BAKED", require_baked, 2) == 1 && require_baked[0] == L'1') {
    fprintf(stderr, "missing baked shader: %s %s key=%016llx\n", entry, target, (unsigned long long)key);
    InterlockedExchange(&test_baked_miss, 1);
    return NULL;
  }
#endif
  wchar_t path[MAX_PATH * 2 + 32];
  bool kept = shader_path(path, MAX_PATH * 2, key);
  if (kept) {
    ID3DBlob *was = shader_kept(path);
    if (was) {
      InterlockedIncrement(&shader_disk_hits);
      return was;
    }
  }
  ID3DBlob *code = NULL, *err = NULL;
  HRESULT hr = D3DCompile(src, strlen(src), "invar", defines, NULL, entry, target,
                          D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &err);
  if (FAILED(hr)) fprintf(stderr, "shader %s: %s\n", entry, err ? (char *)err->GetBufferPointer() : "?");
  if (err) err->Release();
  if (code) {
    InterlockedIncrement(&shader_runtime_compiles);
    if (kept) shader_keep(path, code);
  }
  return code;
}

struct ShaderSpec {
  const char *entry;
  const char *target;
  const char *src;
  const D3D_SHADER_MACRO *defines;
};

struct ShaderBatch {
  const ShaderSpec *specs;
  const UINT64 *keys;
  ID3DBlob **out;
  int n;
  volatile LONG next;
};

static DWORD WINAPI compile_batch_worker(void *arg) {
  ShaderBatch *b = (ShaderBatch *)arg;
  for (;;) {
    LONG i = InterlockedIncrement(&b->next) - 1;
    if (i >= b->n) break;
    if (b->out[i]) continue;
    b->out[i] = compile_uncached(b->specs[i].entry, b->specs[i].target, b->specs[i].src,
                                 b->specs[i].defines, b->keys[i]);
  }
  return 0;
}

static int shader_compile_workers(int needed) {
  if (needed <= 1) return 1;
  SYSTEM_INFO si;
  GetSystemInfo(&si);
  int w = (int)si.dwNumberOfProcessors;
  if (w > 16) w = 16;
  if (w > needed) w = needed;
  return w < 1 ? 1 : w;
}

// Compile a batch of independent shaders: fast sequential lookup when all hit the baked table
// (zero thread overhead), or parallel D3DCompile across up to 16 CPU cores on cold misses, taken in the order given
// (heaviest first: the longest compile starts at once, the light ones fill the cores' tails).
static void compile_batch(const ShaderSpec *specs, ID3DBlob **out, int n) {
  enum { MAX_BATCH = 32 };
  bool ignore_baked = shader_ignore_baked_env();
  for (int off = 0; off < n; off += MAX_BATCH) {
    int count = n - off;
    if (count > MAX_BATCH) count = MAX_BATCH;
    UINT64 keys[MAX_BATCH];
    int missing = 0;
    for (int i = 0; i < count; i++) {
      const ShaderSpec &sp = specs[off + i];
      keys[i] = shader_key(sp.entry, sp.target, sp.src, sp.defines);
      out[off + i] = ignore_baked ? NULL : shader_from_baked(keys[i]);
      if (!out[off + i]) missing++;
    }
    if (!missing) continue;
    // Resolve shader_dir once on the calling thread before spawning workers so app_env() is never raced.
    InitOnceExecuteOnce(&shader_dir_once, shader_dir_find, NULL, NULL);
    int workers = shader_compile_workers(missing);
    ShaderBatch batch = {specs + off, keys, out + off, count, 0};
    HANDLE helpers[15];
    int spawned = 0;
    for (int w = 1; w < workers; w++) {
      HANDLE h = CreateThread(NULL, 0, compile_batch_worker, &batch, 0, NULL);
      if (h) helpers[spawned++] = h;
    }
    compile_batch_worker(&batch);
    if (spawned > 0) {
      WaitForMultipleObjects((DWORD)spawned, helpers, TRUE, INFINITE);
      for (int w = 0; w < spawned; w++) CloseHandle(helpers[w]);
    }
  }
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

static bool make_pipeline(void);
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
static HANDLE kinds_thread;
static volatile LONG kinds_stop;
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
      pipe_ok = !InterlockedCompareExchange(&warm_exiting, 0, 0) && make_pipeline();
    if (pipe_ok) {
      if (join_kinds && kinds_thread) {
        WaitForSingleObject(kinds_thread, INFINITE);
        CloseHandle(kinds_thread);
        kinds_thread = NULL;
      }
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
  InterlockedExchange(&kinds_stop, 1);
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
  InterlockedExchange(&kinds_stop, 1);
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
  if (kinds_thread) {
    InterlockedExchange(&kinds_stop, 1);
    WaitForSingleObject(kinds_thread, INFINITE);
    CloseHandle(kinds_thread);
    kinds_thread = NULL;
  }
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
  InterlockedExchange(&kinds_stop, 0);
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
    if (!active && !kinds_thread) return;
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

// The kinds drawn by a pixel shader of their own: the shader with its kind fixed (ONE_KIND), so each is compiled to its
// kind's branch alone and a pixel of it is shaded with the registers that branch needs, not the most any kind's does
// (as Metal's: apple_render.m kind_pipe says what it saved there), what it draws the same to the byte. Compiled after
// the rest, on a thread of their own (kinds_thread), the device's own to make them on: until they are, the one for
// any kind draws every kind, the same pixels. Compiled cold (INVAR_IGNORE_BAKED: baking them), they join the rest in
// one pool instead (make_pipeline), so no batch waits on another's slowest shader.
#define MB_KIND_LIQUID_SINGLE 13
#define MB_KIND_LIQUID_REG 14
#define MB_KIND_LIQUID_CLEAR 15
#define MB_KINDS 16
static int has_own_ps(int kind) {
  return (kind >= 0 && kind <= 8) || kind == 10 || kind == 11 || kind == MB_KIND_LIQUID_SINGLE ||
         kind == MB_KIND_LIQUID_REG || kind == MB_KIND_LIQUID_CLEAR;
}
// Picks the narrowest single-liquid pixel shader for a homogeneous unmerged run [start, end):
// regular (all col.a >= 0.106, no bubble tail) -> MB_KIND_LIQUID_REG;
// clear   (all col.a <= 0.104, no bubble tail) -> MB_KIND_LIQUID_CLEAR;
// mixed, tail-bubble (pad_w < -0.5), or [0.104, 0.106] boundary -> MB_KIND_LIQUID_SINGLE.
static int liquid_single_kind(const float *f, int32_t start, int32_t end) {
  int all_reg = 1, all_clear = 1;
  for (int32_t j = start; j < end; j++) {
    const float *b = f + (size_t)j * MB_INST;
    if (b[23] < -0.5f) return MB_KIND_LIQUID_SINGLE;
    if (b[11] < 0.106f) all_reg = 0;
    if (b[11] > 0.104f) all_clear = 0;
    if (!all_reg && !all_clear) return MB_KIND_LIQUID_SINGLE;
  }
  return all_reg ? MB_KIND_LIQUID_REG : (all_clear ? MB_KIND_LIQUID_CLEAR : MB_KIND_LIQUID_SINGLE);
}
static ID3D11PixelShader *kps[MB_KINDS];
static volatile LONG kinds_ready;
// The kinds with a pixel shader of their own, heaviest to compile first (the liquid ones and kind 6, then images'
// Catmull-Rom resampler, the light ones last): the order a pool of workers takes them in finishes soonest.
enum { KIND_PS_N = 14 };
static const int kind_ps_order[KIND_PS_N] = {6, MB_KIND_LIQUID_SINGLE, MB_KIND_LIQUID_REG, MB_KIND_LIQUID_CLEAR, 5, 8, 4,
                                             11, 10, 7, 3, 2, 1, 0};
static void kind_ps_defines(char (*ones)[8], D3D_SHADER_MACRO (*defines)[2]) {
  for (int i = 0; i < KIND_PS_N; i++) {
    snprintf(ones[i], sizeof ones[i], "%d", kind_ps_order[i]);
    defines[i][0] = {"ONE_KIND", ones[i]};
    defines[i][1] = {NULL, NULL};
  }
}

struct KindsBatch {
  ID3D11Device *dev;
  const int *order;
  const UINT64 *keys;
  const D3D_SHADER_MACRO (*defines)[2];
  int n;
  volatile LONG next;
};

static void publish_kind_blob(ID3D11Device *d, int k, ID3DBlob *code) {
  if (!code) return;
  ID3D11PixelShader *s = NULL;
  if (SUCCEEDED(d->CreatePixelShader(code->GetBufferPointer(), code->GetBufferSize(), NULL, &s)))
    InterlockedExchangePointer((PVOID *)&kps[k], s);
  code->Release();
}

static DWORD WINAPI make_kinds_worker(void *arg) {
  KindsBatch *b = (KindsBatch *)arg;
  for (;;) {
    if (InterlockedCompareExchange(&kinds_stop, 0, 0)) break;
    LONG i = InterlockedIncrement(&b->next) - 1;
    if (i >= b->n) break;
    int k = b->order[i];
    if (!has_own_ps(k)) continue;
    if (InterlockedCompareExchangePointer((PVOID *)&kps[k], NULL, NULL)) continue;
    ID3DBlob *code = compile_uncached("fmain", "ps_4_0", shader_src, b->defines[i], b->keys[i]);
    if (InterlockedCompareExchange(&kinds_stop, 0, 0)) {
      if (code) code->Release();
      break;
    }
    publish_kind_blob(b->dev, k, code);
  }
  return 0;
}

static DWORD WINAPI make_kinds(void *arg) {
  ID3D11Device *d = (ID3D11Device *)arg;
  // Heaviest first, each shader published as soon as it is ready.
  enum { N = KIND_PS_N };
  char ones[N][8];
  D3D_SHADER_MACRO defines[N][2];
  UINT64 keys[N];
  kind_ps_defines(ones, defines);
  bool ignore_baked = shader_ignore_baked_env();
  int missing = 0;
  for (int i = 0; i < N; i++) {
    if (InterlockedCompareExchange(&kinds_stop, 0, 0)) return 0;
    int k = kind_ps_order[i];
    keys[i] = shader_key("fmain", "ps_4_0", shader_src, defines[i]);
    if (!has_own_ps(k)) continue;
    ID3DBlob *blob = ignore_baked ? NULL : shader_from_baked(keys[i]);
    if (blob) {
      if (InterlockedCompareExchange(&kinds_stop, 0, 0)) {
        blob->Release();
        return 0;
      }
      publish_kind_blob(d, k, blob);
    } else {
      missing++;
    }
  }
  if (InterlockedCompareExchange(&kinds_stop, 0, 0)) return 0;
  if (missing > 0) {
    InitOnceExecuteOnce(&shader_dir_once, shader_dir_find, NULL, NULL);
    int workers = shader_compile_workers(missing);
    KindsBatch batch = {d, kind_ps_order, keys, defines, N, 0};
    HANDLE helpers[15];
    int spawned = 0;
    for (int w = 1; w < workers; w++) {
      HANDLE h = CreateThread(NULL, 0, make_kinds_worker, &batch, 0, NULL);
      if (h) helpers[spawned++] = h;
    }
    make_kinds_worker(&batch);
    if (spawned > 0) {
      WaitForMultipleObjects((DWORD)spawned, helpers, TRUE, INFINITE);
      for (int w = 0; w < spawned; w++) CloseHandle(helpers[w]);
    }
  }
  if (!InterlockedCompareExchange(&kinds_stop, 0, 0)) InterlockedExchange(&kinds_ready, 1);
  return 0;
}

// The pixel shader that draws a run of instances of `kind`.
static ID3D11PixelShader *kind_ps(int kind) {
  if (!has_own_ps(kind)) return ps;
  ID3D11PixelShader *s = (ID3D11PixelShader *)InterlockedCompareExchangePointer((PVOID *)&kps[kind], NULL, NULL);
  return s ? s : ps;
}

// The shaders, buffers, atlas and states every target is drawn with (the window's, the offscreen one).
static void blur_layers_release(void);
static void win_layers_release(void);
static ID3D11Buffer *bl_comp_vbuf;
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
  if (kinds_thread) {
    InterlockedExchange(&kinds_stop, 1);
    WaitForSingleObject(kinds_thread, INFINITE);
    CloseHandle(kinds_thread);
    kinds_thread = NULL;
  }
  InterlockedExchange(&kinds_stop, 0);
  InterlockedExchange(&kinds_ready, 0);
  for (int k = 0; k < MB_KINDS; k++) {
    if (kps[k]) {
      kps[k]->Release();
      kps[k] = NULL;
    }
  }
  if (bl_comp_vbuf) { bl_comp_vbuf->Release(); bl_comp_vbuf = NULL; }
  if (layer_vbuf) { layer_vbuf->Release(); layer_vbuf = NULL; layer_vbuf_cap = 0; }
  if (custom_cb) { custom_cb->Release(); custom_cb = NULL; }
  if (rect_ps) { rect_ps->Release(); rect_ps = NULL; }
  if (under_ps) { under_ps->Release(); under_ps = NULL; }
  if (prog_ps) { prog_ps->Release(); prog_ps = NULL; }
  if (ad_ps) { ad_ps->Release(); ad_ps = NULL; }
  if (ad_peak_ps) { ad_peak_ps->Release(); ad_peak_ps = NULL; }
  if (veil_ps) { veil_ps->Release(); veil_ps = NULL; }
  if (edge_ps) { edge_ps->Release(); edge_ps = NULL; }
  if (pps) { pps->Release(); pps = NULL; }
  if (pvs) { pvs->Release(); pvs = NULL; }
  if (raster_cut) { raster_cut->Release(); raster_cut = NULL; }
  if (raster) { raster->Release(); raster = NULL; }
  if (blend_under) { blend_under->Release(); blend_under = NULL; }
  if (blend_hole) { blend_hole->Release(); blend_hole = NULL; }
  if (blend) { blend->Release(); blend = NULL; }
  if (sampler) { sampler->Release(); sampler = NULL; }
  if (atlas_srv) { atlas_srv->Release(); atlas_srv = NULL; }
  if (atlas) { atlas->Release(); atlas = NULL; }
  if (stand_srv) { stand_srv->Release(); stand_srv = NULL; }
  if (stand_tex) { stand_tex->Release(); stand_tex = NULL; }
  if (ad_cb) { ad_cb->Release(); ad_cb = NULL; }
  if (veil_cb) { veil_cb->Release(); veil_cb = NULL; }
  if (gbuf) { gbuf->Release(); gbuf = NULL; }
  if (pbuf) { pbuf->Release(); pbuf = NULL; }
  if (ubuf) { ubuf->Release(); ubuf = NULL; }
  if (layout) { layout->Release(); layout = NULL; }
  if (ps_flat) { ps_flat->Release(); ps_flat = NULL; }
  if (ps) { ps->Release(); ps = NULL; }
  if (vs) { vs->Release(); vs = NULL; }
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

static const int CORE_SHADER_N = 12;
static const ShaderSpec *core_shader_specs(void) {
  static const ShaderSpec specs[CORE_SHADER_N] = {
      {"vmain", "vs_4_0", shader_src, NULL},
      {"fmain", "ps_4_0", shader_src, NULL},
      {"fflat", "ps_4_0", shader_src, NULL},
      {"vpost", "vs_4_0", post_src, NULL},
      {"fpost", "ps_4_0", post_src, NULL},
      {"fedge", "ps_4_0", edge_src, NULL},
      {"fprog", "ps_4_0", prog_src, NULL},
      {"fad", "ps_4_0", ad_src, NULL},
      {"fad_peak", "ps_4_0", ad_peak_src, NULL},
      {"fveil", "ps_4_0", shader_src, NULL},
      {"funder", "ps_4_0", under_src, NULL},
      {"frect", "ps_4_0", rect_src, NULL},
  };
  return specs;
}

#ifdef MB_NO_MOONBIT_H
extern "C" void invar_win_dump_shader_inputs(FILE *f) {
  if (!f) return;
  fprintf(f, "invar-win-shader-inputs-v1\n");
  fprintf(f, "compiler=%u opt=%u kind_n=%d order=",
          (unsigned)D3D_COMPILER_VERSION,
          (unsigned)D3DCOMPILE_OPTIMIZATION_LEVEL3,
          (int)KIND_PS_N);
  for (int i = 0; i < KIND_PS_N; i++) {
    fprintf(f, "%s%d", i ? "," : "", kind_ps_order[i]);
  }
  fprintf(f, "\n");
  const ShaderSpec *specs = core_shader_specs();
  for (int i = 0; i < CORE_SHADER_N; i++) {
    size_t len = strlen(specs[i].src);
    UINT64 key = shader_key(specs[i].entry, specs[i].target, specs[i].src, specs[i].defines);
    fprintf(f, "core[%d] entry=%s target=%s key=%016llx len=%zu\n",
            i, specs[i].entry, specs[i].target, (unsigned long long)key, len);
    fwrite(specs[i].src, 1, len, f);
    fputc('\n', f);
  }
  char kind_ones[KIND_PS_N][8];
  D3D_SHADER_MACRO kind_defines[KIND_PS_N][2];
  kind_ps_defines(kind_ones, kind_defines);
  for (int i = 0; i < KIND_PS_N; i++) {
    UINT64 key = shader_key("fmain", "ps_4_0", shader_src, kind_defines[i]);
    fprintf(f, "kind[%d] kind=%d %s=%s key=%016llx\n",
            i, kind_ps_order[i],
            kind_defines[i][0].Name, kind_defines[i][0].Definition,
            (unsigned long long)key);
  }
}
#endif

static bool make_pipeline(void) {
#ifdef MB_NO_MOONBIT_H
  if (test_fail_pipeline_count > 0) {
    test_fail_pipeline_count--;
    return false;
  }
#endif
  // (those of a device before, if there was one, let go once made)
  release_pipeline();
  const ShaderSpec *specs = core_shader_specs();
  ID3DBlob *blobs[12] = {};
  // The kinds' own pixel shaders (kind_ps_order's), when compiled here; their defines live through compile_batch.
  ID3DBlob *kind_blobs[KIND_PS_N] = {};
  char kind_ones[KIND_PS_N][8];
  D3D_SHADER_MACRO kind_defines[KIND_PS_N][2];
  // Cold (INVAR_IGNORE_BAKED, as baking them is): all 26 in one pool, heaviest first, so no batch waits on another's
  // slowest shader and every core stays busy to the end. Otherwise the 12 here (all baked: no thread at all) and the
  // kinds after, on kinds_thread.
  bool cold = shader_ignore_baked_env();
  if (cold) {
    // < 12: specs[i]; else kind_ps_order[i - 12]'s
    static const signed char cold_order[12 + KIND_PS_N] = {
        1, 12 + 0, 12 + 1, 12 + 2, 12 + 3,   // fmain, kinds 6 and the three liquid ones
        2, 9, 12 + 4, 12 + 5, 12 + 6, 0,     // fflat, fveil, kinds 5, 8, 4, vmain
        12 + 7, 12 + 8, 12 + 9, 12 + 10,     // kinds 11, 10, 7, 3
        12 + 11, 12 + 12, 12 + 13,           // kinds 2, 1, 0
        4, 5, 6, 7, 8, 3, 10, 11,            // fpost, fedge, fprog, fad, fad_peak, vpost, funder, frect
    };
    enum { ALL = 12 + KIND_PS_N };
    kind_ps_defines(kind_ones, kind_defines);
    ShaderSpec all_specs[ALL];
    ID3DBlob *all_blobs[ALL] = {};
    for (int j = 0; j < ALL; j++) {
      int s = cold_order[j];
      if (s < 12) {
        all_specs[j] = specs[s];
      } else {
        ShaderSpec ks = {"fmain", "ps_4_0", shader_src, kind_defines[s - 12]};
        all_specs[j] = ks;
      }
    }
    compile_batch(all_specs, all_blobs, ALL);
    for (int j = 0; j < ALL; j++) {
      int s = cold_order[j];
      if (s < 12)
        blobs[s] = all_blobs[j];
      else
        kind_blobs[s - 12] = all_blobs[j];
    }
  } else {
    compile_batch(specs, blobs, 12);
  }
  ID3DBlob *vcode = blobs[0], *pcode = blobs[1], *fcode = blobs[2];
  if (!vcode || !pcode || !fcode) {
    fprintf(stderr, "win_render: core shader compile failed (vmain=%p fmain=%p fflat=%p)\n",
            (void *)vcode, (void *)pcode, (void *)fcode);
    for (int i = 0; i < 12; i++) {
      if (blobs[i]) blobs[i]->Release();
    }
    for (int i = 0; i < KIND_PS_N; i++) {
      if (kind_blobs[i]) kind_blobs[i]->Release();
    }
    return false;
  }
  HRESULT hr_vs = dev->CreateVertexShader(vcode->GetBufferPointer(), vcode->GetBufferSize(), NULL, &vs);
  HRESULT hr_ps = dev->CreatePixelShader(pcode->GetBufferPointer(), pcode->GetBufferSize(), NULL, &ps);
  HRESULT hr_pf = dev->CreatePixelShader(fcode->GetBufferPointer(), fcode->GetBufferSize(), NULL, &ps_flat);
  fcode->Release();
  // the instance's sixteen float4s (scene.pion): rect, p, color, c2, its square cut, pad, its rounded rect's corners'
  // radii, how smooth, how it is turned, a box's corners' radii, the second rounded rect's rect, corners' radii and how
  // smooth, how it fades down and across, its rounded rect's rect
  // (vs_4_0 takes 16 inputs, SV_VertexID one of them: the corners' smoothness of both rounded rects, 28-31 and 48-51,
  // ride packed in 28-31 as snorm16 pairs (win_pack_insts), 48-51 not read)
  D3D11_INPUT_ELEMENT_DESC el[15];
  for (UINT i = 0; i < 15; i++)
    el[i] = {"INST", i, i == 7 ? DXGI_FORMAT_R32G32B32A32_UINT : DXGI_FORMAT_R32G32B32A32_FLOAT, 0,
             (i < 12 ? i : i + 1) * 16, D3D11_INPUT_PER_INSTANCE_DATA, 1};
  HRESULT hr_il = dev->CreateInputLayout(el, 15, vcode->GetBufferPointer(), vcode->GetBufferSize(), &layout);
  vcode->Release();
  pcode->Release();
  if (FAILED(hr_vs) || !vs || FAILED(hr_ps) || !ps || FAILED(hr_pf) || !ps_flat || FAILED(hr_il) || !layout) {
    fprintf(stderr, "win_render: core shader/input-layout creation failed (vs=0x%lx ps=0x%lx flat=0x%lx layout=0x%lx)\n",
            (unsigned long)hr_vs, (unsigned long)hr_ps, (unsigned long)hr_pf, (unsigned long)hr_il);
    for (int i = 3; i < 12; i++) {
      if (blobs[i]) blobs[i]->Release();
    }
    for (int i = 0; i < KIND_PS_N; i++) {
      if (kind_blobs[i]) kind_blobs[i]->Release();
    }
    release_pipeline();
    return false;
  }
  // (each blob let go of as it is published: none left for a later failure to leak)
  for (int i = 0; i < KIND_PS_N; i++) {
    publish_kind_blob(dev, kind_ps_order[i], kind_blobs[i]);
    kind_blobs[i] = NULL;
  }
  ID3DBlob *pv = blobs[3], *pp = blobs[4];
  ID3DBlob *ep = blobs[5];
  ID3DBlob *gp = blobs[6];
  ID3DBlob *ap = blobs[7];
  ID3DBlob *app = blobs[8];
  ID3DBlob *vlp = blobs[9];
  ID3DBlob *up = blobs[10];
  ID3DBlob *rcode = blobs[11];
  if (pv) {
    if (FAILED(dev->CreateVertexShader(pv->GetBufferPointer(), pv->GetBufferSize(), NULL, &pvs)))
      pvs = NULL;
    pv->Release();
  } else {
    fprintf(stderr, "win_render: vpost shader compile failed\n");
    pvs = NULL;
  }
  if (pp) {
    if (FAILED(dev->CreatePixelShader(pp->GetBufferPointer(), pp->GetBufferSize(), NULL, &pps)))
      pps = NULL;
    pp->Release();
  } else {
    fprintf(stderr, "win_render: fpost shader compile failed\n");
    pps = NULL;
  }
  if (ep) {
    if (FAILED(dev->CreatePixelShader(ep->GetBufferPointer(), ep->GetBufferSize(), NULL, &edge_ps)))
      edge_ps = NULL;
    ep->Release();
  } else {
    fprintf(stderr, "win_render: fedge shader compile failed\n");
    edge_ps = NULL;
  }
  if (gp) {
    if (FAILED(dev->CreatePixelShader(gp->GetBufferPointer(), gp->GetBufferSize(), NULL, &prog_ps)))
      prog_ps = NULL;
    gp->Release();
  }
  if (ap) {
    if (FAILED(dev->CreatePixelShader(ap->GetBufferPointer(), ap->GetBufferSize(), NULL, &ad_ps)))
      ad_ps = NULL;
    ap->Release();
  }
  if (app) {
    if (FAILED(dev->CreatePixelShader(app->GetBufferPointer(), app->GetBufferSize(), NULL, &ad_peak_ps)))
      ad_peak_ps = NULL;
    app->Release();
  }
  // (none: bare adaptive words picked anew each frame, not eased, veil_run_updates)
  if (vlp) {
    if (FAILED(dev->CreatePixelShader(vlp->GetBufferPointer(), vlp->GetBufferSize(), NULL, &veil_ps)))
      veil_ps = NULL;
    vlp->Release();
  }
  if (up) {
    if (FAILED(dev->CreatePixelShader(up->GetBufferPointer(), up->GetBufferSize(), NULL, &under_ps)))
      under_ps = NULL;
    up->Release();
  }
  if (rcode) {
    if (FAILED(dev->CreatePixelShader(rcode->GetBufferPointer(), rcode->GetBufferSize(), NULL, &rect_ps)))
      rect_ps = NULL;
    rcode->Release();
  }

  D3D11_BUFFER_DESC ud = {48, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
  HRESULT hr_ub = dev->CreateBuffer(&ud, NULL, &ubuf);
  D3D11_BUFFER_DESC pd = {32 + sizeof(MBContained), D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
  HRESULT hr_pb = dev->CreateBuffer(&pd, NULL, &pbuf);
  D3D11_BUFFER_DESC gd = {(UINT)sizeof(GU), D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
  HRESULT hr_gb = dev->CreateBuffer(&gd, NULL, &gbuf);
  D3D11_BUFFER_DESC adbd = {64, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
  HRESULT hr_ab = dev->CreateBuffer(&adbd, NULL, &ad_cb);
  D3D11_BUFFER_DESC vlbd = {48, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
  if (FAILED(dev->CreateBuffer(&vlbd, NULL, &veil_cb))) veil_cb = NULL;
  if (FAILED(hr_ub) || !ubuf || FAILED(hr_pb) || !pbuf || FAILED(hr_gb) || !gbuf || FAILED(hr_ab) || !ad_cb) {
    fprintf(stderr, "win_render: constant buffer creation failed\n");
    release_pipeline();
    return false;
  }

  // (a device made anew has its atlas anew, one page: what it held is drawn again, its generation moved on)
  if (atlas_pages_n > 1) {
    atlas_pages_n = 1;
    atlas_occ_drop_from(1);
    mb_atlas_lost();
  }
  atlas_side = atlas_initial_side();
  if (!atlas_make(atlas_side, 1, &atlas, &atlas_srv)) {
    fprintf(stderr, "win_render: glyph atlas texture/SRV creation failed\n");
    release_pipeline();
    return false;
  }
  {
    D3D11_TEXTURE2D_DESC sd = {};
    sd.Width = sd.Height = 1;
    sd.MipLevels = sd.ArraySize = 1;
    sd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    sd.SampleDesc.Count = 1;
    sd.Usage = D3D11_USAGE_DEFAULT;
    sd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    static const uint32_t clear_texel = 0;
    D3D11_SUBRESOURCE_DATA init = {&clear_texel, 4, 4};
    HRESULT hr_st = dev->CreateTexture2D(&sd, &init, &stand_tex);
    HRESULT hr_ss = SUCCEEDED(hr_st) && stand_tex ? dev->CreateShaderResourceView(stand_tex, NULL, &stand_srv) : E_FAIL;
    if (FAILED(hr_st) || !stand_tex || FAILED(hr_ss) || !stand_srv) {
      fprintf(stderr, "win_render: stand-in texture/SRV creation failed\n");
      release_pipeline();
      return false;
    }
  }

  D3D11_SAMPLER_DESC smp = {};
  smp.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
  smp.AddressU = smp.AddressV = smp.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
  smp.MaxLOD = D3D11_FLOAT32_MAX;
  HRESULT hr_smp = dev->CreateSamplerState(&smp, &sampler);

  // premultiplied alpha, as on Metal and GLES
  D3D11_BLEND_DESC bd = {};
  D3D11_RENDER_TARGET_BLEND_DESC &b = bd.RenderTarget[0];
  b.BlendEnable = TRUE;
  b.SrcBlend = b.SrcBlendAlpha = D3D11_BLEND_ONE;
  b.DestBlend = D3D11_BLEND_INV_SRC1_COLOR;
  b.DestBlendAlpha = D3D11_BLEND_INV_SRC1_ALPHA;
  b.BlendOp = b.BlendOpAlpha = D3D11_BLEND_OP_ADD;
  b.RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
  HRESULT hr_bl = dev->CreateBlendState(&bd, &blend);

  // Porter-Duff DST_OVER: fill transparent stream holes in glass captures without overwriting opaque UI.
  D3D11_BLEND_DESC bdu = {};
  D3D11_RENDER_TARGET_BLEND_DESC &bu = bdu.RenderTarget[0];
  bu.BlendEnable = TRUE;
  bu.SrcBlend = D3D11_BLEND_INV_DEST_ALPHA;
  bu.DestBlend = D3D11_BLEND_ONE;
  bu.BlendOp = D3D11_BLEND_OP_ADD;
  bu.SrcBlendAlpha = D3D11_BLEND_INV_DEST_ALPHA;
  bu.DestBlendAlpha = D3D11_BLEND_ONE;
  bu.BlendOpAlpha = D3D11_BLEND_OP_ADD;
  bu.RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
  if (FAILED(dev->CreateBlendState(&bdu, &blend_under))) blend_under = NULL;

  // Porter-Duff DST_OUT: a native view's hole (kind 9) takes its cover out of what is under it, its edge antialiased
  D3D11_BLEND_DESC bdh = {};
  D3D11_RENDER_TARGET_BLEND_DESC &bh = bdh.RenderTarget[0];
  bh.BlendEnable = TRUE;
  bh.SrcBlend = bh.SrcBlendAlpha = D3D11_BLEND_ZERO;
  bh.DestBlend = bh.DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
  bh.BlendOp = bh.BlendOpAlpha = D3D11_BLEND_OP_ADD;
  bh.RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
  HRESULT hr_bh = dev->CreateBlendState(&bdh, &blend_hole);

  D3D11_RASTERIZER_DESC rd = {};
  rd.FillMode = D3D11_FILL_SOLID;
  rd.CullMode = D3D11_CULL_NONE;
  rd.DepthClipEnable = TRUE;
  HRESULT hr_rs = dev->CreateRasterizerState(&rd, &raster);
  // (a part drawn again: cut to it)
  rd.ScissorEnable = TRUE;
  HRESULT hr_rc = dev->CreateRasterizerState(&rd, &raster_cut);
  if (FAILED(hr_smp) || !sampler || FAILED(hr_bl) || !blend || FAILED(hr_bh) || !blend_hole || FAILED(hr_rs) || !raster || FAILED(hr_rc) || !raster_cut) {
    fprintf(stderr, "win_render: sampler/blend/rasterizer state creation failed\n");
    release_pipeline();
    return false;
  }
  InterlockedExchange(&kinds_stop, 0);
  if (cold)
    InterlockedExchange(&kinds_ready, 1);
  else
    kinds_thread = CreateThread(NULL, 0, make_kinds, dev, 0, NULL);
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
extern "C" void mb_render_atlas_reset(void) {}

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
  if (!atlas_make(side, n, &t, &v)) return false;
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

// ---------------------------------------------------------------------------
// Glass: when the instances reach a run of glass (slot 20 negative: the capture it shares), what is drawn so far
// under it (its rects with room for the blur round them) is copied out, halved down to where the blur is a few texels
// wide (dual Kawase's downsample, at most 1/8), blurred there by a Gaussian of what deviation is left, and drawn
// through. Level 0, the copy, has 8 bits a channel as the target has; what the passes write keeps 10 (R10G10B10A2, in
// as many bytes): at 8 each pass rounds the frost's slow slopes into flat steps, a texel of the last level 8 pixels
// wide on the screen (a blur under 4 pixels, too narrow to halve, is written back into the copy: it leaves no slope
// that wide).

// (the tests look at it: a donor's capture as the bare words it serves bind it, still alive)
#ifndef MB_WIN_DONOR_BOUND
#define MB_WIN_DONOR_BOUND(srv) ((void)0)
#endif
// (the tests fail it on purpose: a texture the driver cannot give, VRAM out)
#ifndef MB_WIN_CREATE_LEVEL_TEX
#define MB_WIN_CREATE_LEVEL_TEX(d, desc, out) ((d)->CreateTexture2D((desc), NULL, (out)))
#endif

static void level_release(level *l) {
  if (l->srv) l->srv->Release();
  if (l->rt) l->rt->Release();
  if (l->t) l->t->Release();
  *l = level{};
}

static level level_tex(DXGI_FORMAT format, int w, int h) {
  if (!dev) return level{};
  level l = {NULL, NULL, NULL, w > 0 ? w : 1, h > 0 ? h : 1};
  D3D11_TEXTURE2D_DESC td = {};
  td.Width = (UINT)l.w;
  td.Height = (UINT)l.h;
  td.MipLevels = td.ArraySize = 1;
  td.Format = format;
  td.SampleDesc.Count = 1;
  td.Usage = D3D11_USAGE_DEFAULT;
  td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
  if (FAILED(MB_WIN_CREATE_LEVEL_TEX(dev, &td, &l.t)) || !l.t) return level{};
  if (FAILED(dev->CreateRenderTargetView(l.t, NULL, &l.rt)) || !l.rt) {
    l.t->Release();
    return level{};
  }
  if (FAILED(dev->CreateShaderResourceView(l.t, NULL, &l.srv)) || !l.srv) {
    l.rt->Release();
    l.t->Release();
    return level{};
  }
  return l;
}

static void glass_free(void);
static level lens_lv[4];
static int lens_w, lens_h;

static int ensure_lens_levels(int w, int h) {
  if (lens_lv[0].t && lens_w >= w && lens_h >= h) return 1;
  for (int j = 0; j < 4; j++) {
    if (lens_lv[j].srv) lens_lv[j].srv->Release();
    if (lens_lv[j].rt) lens_lv[j].rt->Release();
    if (lens_lv[j].t) lens_lv[j].t->Release();
    lens_lv[j] = level{};
  }
  int nw = (w + 255) & ~255;
  int nh = (h + 255) & ~255;
  int max_w = fb_w > 2048 ? fb_w : 2048;
  int max_h = fb_h > 2048 ? fb_h : 2048;
  if (nw > max_w) nw = max_w;
  if (nh > max_h) nh = max_h;
  if (nw < w) nw = w;
  if (nh < h) nh = h;
  lens_w = nw > lens_w ? nw : lens_w;
  lens_h = nh > lens_h ? nh : lens_h;
  for (int j = 0; j < 4; j++) {
    int lw = j < 3 ? ((lens_w + (1 << j) - 1) >> j) : lens_w;
    int lh = j < 3 ? ((lens_h + (1 << j) - 1) >> j) : lens_h;
    lens_lv[j] = level_tex(DXGI_FORMAT_B8G8R8A8_UNORM, lw, lh);
    if (!lens_lv[j].t || !lens_lv[j].rt || !lens_lv[j].srv) {
      glass_free();
      return 0;
    }
  }
  return 1;
}

static int ensure_levels(int w, int h, int rt_w, int rt_h) {
  if (lv[0].t && lv_w >= w && lv_h >= h) return 1;
  for (int j = 0; j < 5; j++) {
    if (lv[j].srv) lv[j].srv->Release();
    if (lv[j].rt) lv[j].rt->Release();
    if (lv[j].t) lv[j].t->Release();
    lv[j] = level{};
  }
  int nw = (w + 255) & ~255;
  int nh = (h + 255) & ~255;
  if (rt_w > 0 && nw > rt_w) nw = rt_w;
  if (rt_h > 0 && nh > rt_h) nh = rt_h;
  if (nw < w) nw = w;
  if (nh < h) nh = h;
  lv_w = nw > lv_w ? nw : lv_w;
  lv_h = nh > lv_h ? nh : lv_h;
  for (int j = 0; j < 4; j++) {
    lv[j] = level_tex(j == 0 ? DXGI_FORMAT_B8G8R8A8_UNORM : DXGI_FORMAT_R10G10B10A2_UNORM, (lv_w + (1 << j) - 1) >> j,
                      (lv_h + (1 << j) - 1) >> j);
    if (!lv[j].t || !lv[j].rt || !lv[j].srv) {
      glass_free();
      return 0;
    }
  }
  lv[4] = level_tex(DXGI_FORMAT_R10G10B10A2_UNORM, lv_w, lv_h);
  if (!lv[4].t || !lv[4].rt || !lv[4].srv) {
    glass_free();
    return 0;
  }
  return 1;
}

// Glass's own textures let go of: the levels (made again at the size the next capture needs, ensure_levels, its blur
// the same to the byte) and the slots' blurs (made again as they are next seen, slot_fill). Unbound first where a pass or the glass's draw left them (t0-t2): the context holds what is
// bound till it is bound again.
static int ad_mode = 1;  // 1 = update, 0 = read-only, -1 = stateless
static int ad_backdrop_changed = 1;
static double ad_cur_dt = 0.0;

static void ad_forget(RenderWin *w) {
  if (!w) return;
  memset(w->ad_slots, 0, sizeof w->ad_slots);
  memset(w->veil_slots, 0, sizeof w->veil_slots);
  w->ad_cur_mask = 0;
  w->ad_last_time = 0.0;
  w->ad_settling = 0;
}

static int ensure_ad_tex(RenderWin *w) {
  if (!w || !dev) return 0;
  if (w->ad_tex[0].t && w->ad_tex[1].t) return 1;
  for (int i = 0; i < 2; i++) {
    if (!w->ad_tex[i].t) w->ad_tex[i] = level_tex(DXGI_FORMAT_R8G8B8A8_UNORM, MB_ADAPTIVE_MAX, 1);
    if (!w->ad_tex[i].t) {
      // (one of the two had and not the other: neither kept, so the next call never takes the pair for whole and
      // copies from or into a texture that is not there, ad_run_updates' CopyResource)
      for (int j = 0; j < 2; j++) level_release(&w->ad_tex[j]);
      return 0;
    }
  }
  w->ad_cur = 0;
  return 1;
}

static int ensure_ad_peak_tex(RenderWin *w) {
  if (!w || !dev) return 0;
  if (w->ad_peak_tex.t) return 1;
  w->ad_peak_tex = level_tex(DXGI_FORMAT_R8G8B8A8_UNORM, MB_AD_PEAK_W, MB_ADAPTIVE_MAX);
  return w->ad_peak_tex.t != NULL;
}

static void ad_fill_gu(RenderWin *w) {
  if (!w || ad_mode < 0) {
    gu.ad_meta[0] = 0.0f;
    gu.ad_meta[1] = 0.0f;
    return;
  }
  int max_active = 0;
  for (int i = 0; i < MB_ADAPTIVE_MAX; i++) {
    if (w->ad_slots[i].active) {
      gu.ad_box[i][0] = w->ad_slots[i].cx;
      gu.ad_box[i][1] = w->ad_slots[i].cy;
      gu.ad_box[i][2] = w->ad_slots[i].hx;
      gu.ad_box[i][3] = w->ad_slots[i].hy;
      max_active = i + 1;
    } else {
      gu.ad_box[i][0] = -1e9f;
      gu.ad_box[i][1] = -1e9f;
      gu.ad_box[i][2] = -1e9f;
      gu.ad_box[i][3] = -1e9f;
    }
  }
  gu.ad_meta[0] = (float)max_active;
  gu.ad_meta[1] = (float)w->ad_cur_mask;
}

struct WinAdPend {
  int sid, is_new, is_dark, is_inverting, through;
  float cx, cy, hx, hy, tint_a;
};

static inline uint64_t fnv1a_bytes(uint64_t h, const void *p, size_t n) {
  const uint8_t *b = (const uint8_t *)p;
  for (size_t i = 0; i < n; i++) {
    h ^= (uint64_t)b[i];
    h *= 1099511628211ULL;
  }
  return h;
}

static int reaches(const float *f, int32_t i, int32_t run, const float g[4]);

// How far a glass's blur reaches past what it samples (points): its Gaussian's 3 sigma and 2 more (and, where dual-scale
// wide blur blends in the 1/8-scale pass, 3 sigma of the wide blur plus 8 pt for 1/8-scale tap padding).
static float ad_blur_reach(const float *a, float wide_blur) {
  int kind = (int)(a[5] + 0.5f);
  float raw_blur = (kind == 6 && a[7] < 0.0f) ? 0.0f : fabsf(a[7]);
  int is_clear_liq = (kind == 6 && a[7] >= -0.001f && a[7] <= 0.1f && a[11] < 0.12f);
  float blur = (is_clear_liq && a[11] > 0.01f && raw_blur < 0.1f) ? 1.2f : raw_blur;
  float r = 3.0f * blur + 2.0f;
  if (wide_blur > 0.0f) {
    float wr = 3.0f * wide_blur + 8.0f;
    if (wr > r) r = wr;
  }
  return r;
}

static int ad_collect_and_match(RenderWin *w, const float *f, int32_t start, int32_t count, int backdrop_changed,
                                int under_missing, float wide_blur, double dt, uint64_t serial,
                                WinAdPend out[MB_ADAPTIVE_MAX]) {
  if (!w || ad_mode <= 0 || dt < 0.0) return 0;
  const float *a = f + (size_t)start * MB_INST;
  int kind = (int)(a[5] + 0.5f);
  if (kind != 6) return 0;
  int merged_liquid = a[23] > 0.0f;
  struct { float cx, cy, hx, hy; int is_dark; int is_inverting; float tint_a, reach; } items[MB_ADAPTIVE_MAX];
  int ni = 0;
  if (merged_liquid) {
    int is_clear = (a[7] <= 0.1f && a[11] < 0.12f);
    int is_adaptive = a[14] < -0.5f;
    if (is_adaptive && !is_clear) {
      float lum = 0.2126f * a[8] + 0.7152f * a[9] + 0.0722f * a[10];
      items[ni].cx = (gu.gb[0] + gu.gb[2]) * 0.5f;
      items[ni].cy = (gu.gb[1] + gu.gb[3]) * 0.5f;
      items[ni].hx = fmaxf((gu.gb[2] - gu.gb[0]) * 0.5f, 1.0f);
      items[ni].hy = fmaxf((gu.gb[3] - gu.gb[1]) * 0.5f, 1.0f);
      items[ni].is_dark = (a[11] >= 0.05f && lum < 0.35f) ? (a[11] > 0.42f ? 2 : 1) : 0;
      items[ni].is_inverting = (a[6] < 0.0f) ? 1 : 0;
      items[ni].tint_a = fminf(fmaxf(a[11], 0.0f), 1.0f);
      items[ni].reach = ad_blur_reach(a, wide_blur);
      ni++;
    }
  } else {
    float tid = a[20];
    for (int32_t i = start; i < count && ni < MB_ADAPTIVE_MAX; i++) {
      const float *b = f + (size_t)i * MB_INST;
      if (b[20] != tid) continue;
      if ((int)(b[5] + 0.5f) != 6 || b[23] > 0.0f) continue;
      int is_clear = (b[7] <= 0.1f && b[11] < 0.12f);
      int is_adaptive = b[14] < -0.5f;
      if (!is_adaptive || is_clear) continue;
      float lum = 0.2126f * b[8] + 0.7152f * b[9] + 0.0722f * b[10];
      items[ni].cx = b[0] + b[2] * 0.5f;
      items[ni].cy = b[1] + b[3] * 0.5f;
      items[ni].hx = fmaxf(b[2] * 0.5f, 1.0f);
      items[ni].hy = fmaxf(b[3] * 0.5f, 1.0f);
      items[ni].is_dark = (b[11] >= 0.05f && lum < 0.35f) ? (b[11] > 0.42f ? 2 : 1) : 0;
      items[ni].is_inverting = (b[6] < 0.0f) ? 1 : 0;
      items[ni].tint_a = fminf(fmaxf(b[11], 0.0f), 1.0f);
      items[ni].reach = ad_blur_reach(b, wide_blur);
      ni++;
    }
  }
  int cur_through = (gu.misc[1] > 0.5f) ? 1 : 0;
  int n_upd = 0;
  for (int k = 0; k < ni; k++) {
    int sid = -1, is_new = 0, mode_changed = 0;
    for (int i = 0; i < MB_ADAPTIVE_MAX; i++) {
      MBAdSlot *s = &w->ad_slots[i];
      if (s->active && s->seen_serial == serial && ((s->is_dark > 0) == (items[k].is_dark > 0)) &&
          hypotf(items[k].cx - s->cx, items[k].cy - s->cy) <= 2.0f) {
        sid = i;
        if (s->is_dark != items[k].is_dark || s->is_inverting != items[k].is_inverting ||
            fabsf(s->tint_a - items[k].tint_a) > 0.002f || s->through != cur_through) {
          s->is_dark = items[k].is_dark;
          s->is_inverting = items[k].is_inverting;
          s->tint_a = items[k].tint_a;
          s->through = cur_through;
          mode_changed = 1;
        }
        break;
      }
    }
    if (sid < 0) {
      float best_d = (float)MB_AD_MATCH_DIST + 1e-3f;
      for (int i = 0; i < MB_ADAPTIVE_MAX; i++) {
        MBAdSlot *s = &w->ad_slots[i];
        if (!s->active || s->seen_serial == serial || ((s->is_dark > 0) != (items[k].is_dark > 0))) continue;
        float d = hypotf(items[k].cx - s->cx, items[k].cy - s->cy);
        if (d <= best_d) { best_d = d; sid = i; }
      }
      if (sid < 0) {
        for (int i = 0; i < MB_ADAPTIVE_MAX; i++) {
          if (!w->ad_slots[i].active) { sid = i; break; }
        }
        if (sid < 0) {
          uint64_t oldest = UINT64_MAX;
          for (int i = 0; i < MB_ADAPTIVE_MAX; i++) {
            if (w->ad_slots[i].seen_serial != serial && w->ad_slots[i].seen_serial < oldest) {
              oldest = w->ad_slots[i].seen_serial;
              sid = i;
            }
          }
          if (sid < 0) sid = 0;
        }
        is_new = 1;
        memset(&w->ad_slots[sid], 0, sizeof w->ad_slots[sid]);
        w->ad_slots[sid].active = 1;
        w->ad_slots[sid].is_dark = items[k].is_dark;
        w->ad_slots[sid].is_inverting = items[k].is_inverting;
        w->ad_slots[sid].through = cur_through;
        w->ad_slots[sid].tint_a = items[k].tint_a;
      } else if (w->ad_slots[sid].is_dark != items[k].is_dark ||
                 w->ad_slots[sid].is_inverting != items[k].is_inverting ||
                 fabsf(w->ad_slots[sid].tint_a - items[k].tint_a) > 0.002f ||
                 w->ad_slots[sid].through != cur_through) {
        w->ad_slots[sid].is_dark = items[k].is_dark;
        w->ad_slots[sid].is_inverting = items[k].is_inverting;
        w->ad_slots[sid].through = cur_through;
        w->ad_slots[sid].tint_a = items[k].tint_a;
        mode_changed = 1;
      }
      w->ad_slots[sid].cx = items[k].cx;
      w->ad_slots[sid].cy = items[k].cy;
      w->ad_slots[sid].hx = items[k].hx;
      w->ad_slots[sid].hy = items[k].hy;
      w->ad_slots[sid].seen_serial = serial;
    }
    MBAdSlot *s = &w->ad_slots[sid];
    if (!is_new && !mode_changed && s->updated_serial == serial) continue;
    int item_changed = mode_changed;
    if (backdrop_changed) {
      // (what it samples: its box grown by what its glass's blur reaches, and every instance whose drawing reaches that)
      float r = items[k].reach;
      float g[4] = {s->cx - s->hx - r, s->cy - s->hy - r, s->cx + s->hx + r, s->cy + s->hy + r};
      uint64_t h = 14695981039346656037ULL;
      h = fnv1a_bytes(h, last_bg, sizeof last_bg);
      h = fnv1a_bytes(h, &fb_w, sizeof fb_w);
      h = fnv1a_bytes(h, &fb_h, sizeof fb_h);
      h = fnv1a_bytes(h, &vscale, sizeof vscale);
      int has_stream = under_missing ? 1 : 0;
      int32_t run = 0;
      for (int32_t i = 0; i < start; i++) {
        const float *b = f + (size_t)i * MB_INST;
        if (i > 0 && b[20] != f[(size_t)(i - 1) * MB_INST + 20]) run = i;
        if (!reaches(f, i, run, g)) continue;
        if (b[20] > (float)MB_STREAM_TEX) has_stream = 1;
        h = fnv1a_bytes(h, b, (size_t)MB_INST * sizeof(float));
      }
      if (is_new || !s->under_valid || has_stream || h != s->under_hash) item_changed = 1;
      s->under_hash = h;
      s->under_valid = !has_stream;
    }
    int need = is_new || item_changed || s->settle_left > 0.0;
    if (need) {
      if (is_new || s->tint_a >= 0.88f) {
        s->settle_left = 0.0;
      } else if (item_changed) {
        s->settle_left = MB_AD_SETTLE_SEC;
      } else {
        s->settle_left -= dt;
        if (s->settle_left <= 0.0) s->settle_left = 0.0;
      }
      s->updated_serial = serial;
      out[n_upd++] = {sid, is_new, s->is_dark, s->is_inverting, s->through, s->cx, s->cy, s->hx, s->hy, s->tint_a};
    }
  }
  return n_upd;
}

static int ad_advance_cur_mask(RenderWin *w, const float *f, int32_t start, int32_t end, const float gb[4],
                               uint64_t serial, int reset) {
  if (!w) return 0;
  uint32_t mask = reset ? 0u : w->ad_cur_mask;
  if (ad_mode >= 0 && start < end) {
    const float *a = f + (size_t)start * MB_INST;
    if ((int)(a[5] + 0.5f) == 6) {
      int merged_liquid = a[23] > 0.0f;
      int32_t lim = merged_liquid ? (start + 1) : end;
      for (int32_t i = start; i < lim; i++) {
        const float *b = f + (size_t)i * MB_INST;
        if ((int)(b[5] + 0.5f) != 6) continue;
        if (!merged_liquid && b[23] > 0.0f) continue;
        int is_clear = (b[7] <= 0.1f && b[11] < 0.12f);
        if (b[14] >= -0.5f || is_clear) continue;
        float lum = 0.2126f * b[8] + 0.7152f * b[9] + 0.0722f * b[10];
        int is_dark = (b[11] >= 0.05f && lum < 0.35f) ? (b[11] > 0.42f ? 2 : 1) : 0;
        float cx = merged_liquid ? (gb[0] + gb[2]) * 0.5f : (b[0] + b[2] * 0.5f);
        float cy = merged_liquid ? (gb[1] + gb[3]) * 0.5f : (b[1] + b[3] * 0.5f);
        int sid = -1;
        for (int s = 0; s < MB_ADAPTIVE_MAX; s++) {
          if (w->ad_slots[s].active && (ad_mode == 0 || w->ad_slots[s].seen_serial == serial) &&
              ((w->ad_slots[s].is_dark > 0) == (is_dark > 0)) &&
              hypotf(cx - w->ad_slots[s].cx, cy - w->ad_slots[s].cy) <= 2.0f) {
            sid = s;
            break;
          }
        }
        if (sid >= 0) {
          for (int p = 0; p < MB_ADAPTIVE_MAX; p++) {
            if ((mask & (1u << p)) && w->ad_slots[p].active &&
                hypotf(cx - w->ad_slots[p].cx, cy - w->ad_slots[p].cy) <= 2.0f) {
              mask &= ~(1u << p);
            }
          }
          mask |= (1u << sid);
        }
      }
    }
  }
  if (mask != w->ad_cur_mask) {
    w->ad_cur_mask = mask;
    return 1;
  }
  return 0;
}

static void ad_run_updates(RenderWin *w, const WinAdPend *pend, int n_upd, double dt) {
  if (!w || n_upd <= 0 || !gsrv || !ad_ps || !ad_cb) return;
  if (!ensure_ad_tex(w)) return;
  int cur = w->ad_cur, nxt = 1 - cur;
  int has_dark = 0;
  for (int i = 0; i < n_upd; i++)
    if (pend[i].is_dark > 0) { has_dark = 1; break; }
  ID3D11ShaderResourceView *none7[7] = {NULL, NULL, NULL, NULL, NULL, NULL, NULL};
  ctx->PSSetShaderResources(0, 7, none7);
  ctx->VSSetShaderResources(0, 7, none7);
  ctx->RSSetState(raster_cut);
  ctx->VSSetShader(pvs, NULL, 0);
  ctx->IASetInputLayout(NULL);
  ctx->OMSetBlendState(NULL, NULL, 0xffffffff);
  ctx->PSSetConstantBuffers(0, 1, &ad_cb);
  ctx->PSSetSamplers(0, 1, &sampler);
  int peak_ok = 0;
  if (has_dark && ad_peak_ps && ensure_ad_peak_tex(w)) {
    ctx->OMSetRenderTargets(1, &w->ad_peak_tex.rt, NULL);
    D3D11_VIEWPORT pvp = {0, 0, (float)MB_AD_PEAK_W, (float)MB_ADAPTIVE_MAX, 0, 1};
    ctx->RSSetViewports(1, &pvp);
    ctx->PSSetShader(ad_peak_ps, NULL, 0);
    ctx->PSSetShaderResources(0, 1, &gsrv);
    for (int i = 0; i < n_upd; i++) {
      if (pend[i].is_dark <= 0) continue;
      D3D11_RECT sc = {0, pend[i].sid, MB_AD_PEAK_W, pend[i].sid + 1};
      ctx->RSSetScissorRects(1, &sc);
      struct { float map[4]; float uvc[4]; float box[4]; float param[4]; } u;
      memcpy(u.map, gu.map, sizeof u.map);
      memcpy(u.uvc, gu.uvc, sizeof u.uvc);
      u.box[0] = pend[i].cx; u.box[1] = pend[i].cy; u.box[2] = pend[i].hx; u.box[3] = pend[i].hy;
      u.param[0] = u.param[1] = u.param[2] = u.param[3] = 0.0f;
      ctx->UpdateSubresource(ad_cb, 0, NULL, &u, 0, 0);
      ctx->Draw(3, 0);
    }
    peak_ok = 1;
  }
  ctx->CopyResource(w->ad_tex[nxt].t, w->ad_tex[cur].t);
  ctx->OMSetRenderTargets(1, &w->ad_tex[nxt].rt, NULL);
  D3D11_VIEWPORT vp = {0, 0, (float)MB_ADAPTIVE_MAX, 1.0f, 0, 1};
  ctx->RSSetViewports(1, &vp);
  ctx->PSSetShader(ad_ps, NULL, 0);
  ID3D11ShaderResourceView *srvs[3] = {gsrv, w->ad_tex[cur].srv, peak_ok ? w->ad_peak_tex.srv : stand_srv};
  ctx->PSSetShaderResources(0, 3, srvs);
  for (int i = 0; i < n_upd; i++) {
    D3D11_RECT sc = {pend[i].sid, 0, pend[i].sid + 1, 1};
    ctx->RSSetScissorRects(1, &sc);
    struct { float map[4]; float uvc[4]; float box[4]; float param[4]; } u;
    memcpy(u.map, gu.map, sizeof u.map);
    memcpy(u.uvc, gu.uvc, sizeof u.uvc);
    u.box[0] = pend[i].cx; u.box[1] = pend[i].cy; u.box[2] = pend[i].hx; u.box[3] = pend[i].hy;
    u.param[0] = (pend[i].is_dark > 0) ? ((float)pend[i].is_dark + pend[i].tint_a) : -pend[i].tint_a;
    u.param[1] = (float)pend[i].is_new + (pend[i].through ? 2.0f : 0.0f) + (pend[i].is_inverting ? 4.0f : 0.0f);
    u.param[2] = (float)dt;
    u.param[3] = (float)pend[i].sid;
    ctx->UpdateSubresource(ad_cb, 0, NULL, &u, 0, 0);
    ctx->Draw(3, 0);
  }
  ctx->PSSetShaderResources(0, 3, none7);
  w->ad_cur = nxt;
}

static double ad_next_dt(RenderWin *w) {
  LARGE_INTEGER freq, now;
  QueryPerformanceFrequency(&freq);
  QueryPerformanceCounter(&now);
  double t = freq.QuadPart ? (double)now.QuadPart / (double)freq.QuadPart : 0.0;
  double dt = (w && w->ad_last_time > 0.0) ? (t - w->ad_last_time) : (1.0 / 60.0);
  if (w) w->ad_last_time = t;
  if (dt < 0.0) dt = 0.0;
  if (dt > 0.1) dt = 0.1;
  return dt;
}

static int ensure_veil_tex(RenderWin *w) {
  if (!w || !dev) return 0;
  if (w->veil_tex[0].t) return 1;
  for (int i = 0; i < 2; i++) {
    w->veil_tex[i] = level_tex(DXGI_FORMAT_R8G8B8A8_UNORM, MB_VEIL_MAX, 1);
    if (!w->veil_tex[i].t) {
      // (one of the two had and not the other: neither kept, the words picked anew each frame till both can be had)
      for (int j = 0; j < 2; j++) {
        if (w->veil_tex[j].srv) w->veil_tex[j].srv->Release();
        if (w->veil_tex[j].rt) w->veil_tex[j].rt->Release();
        if (w->veil_tex[j].t) w->veil_tex[j].t->Release();
        w->veil_tex[j] = level{};
      }
      return 0;
    }
    // (no state till a slot's pass: a = 0)
    const float none[4] = {0, 0, 0, 0};
    ctx->ClearRenderTargetView(w->veil_tex[i].rt, none);
  }
  w->veil_cur = 0;
  return 1;
}

// (each bare word's whose (slot 6, above 0) given its slot in its place, -(slot + 1), a slot new taking
// its state at once in its first pass; one given before marked seen)
static void veil_assign(RenderWin *w, float *f, int32_t count, uint64_t serial) {
  if (!w || ad_mode < 0 || !veil_ps || !veil_cb) return;
  // (read only: each its slot where it has one, as the frame on screen drew it, none made, none marked seen)
  if (ad_mode == 0) {
    for (int32_t i = 0; i < count; i++) {
      float *a = f + (size_t)i * MB_INST;
      int kind = (int)(a[5] + 0.5f);
      if ((kind != 2 && kind != 7) || a[23] >= 0.0f || a[6] <= 0.0f) continue;
      for (int k = 0; k < MB_VEIL_MAX; k++)
        if (w->veil_slots[k].who == a[6]) {
          a[6] = -(float)(k + 1);
          break;
        }
    }
    return;
  }
  int any = 0;
  for (int32_t i = 0; i < count; i++) {
    float *a = f + (size_t)i * MB_INST;
    int kind = (int)(a[5] + 0.5f);
    if ((kind != 2 && kind != 7) || a[23] >= 0.0f || a[6] == 0.0f) continue;
    if (a[6] < 0.0f) {
      int sl = (int)(-a[6] + 0.5f) - 1;
      if (sl >= 0 && sl < MB_VEIL_MAX) w->veil_slots[sl].seen_serial = serial;
      continue;
    }
    any = 1;
    float who = a[6];
    int sl = -1;
    for (int k = 0; k < MB_VEIL_MAX; k++)
      if (w->veil_slots[k].who == who) { sl = k; break; }
    if (sl < 0) {
      uint64_t oldest = UINT64_MAX;
      for (int k = 0; k < MB_VEIL_MAX; k++) {
        if (w->veil_slots[k].who == 0.0f) { sl = k; break; }
        if (w->veil_slots[k].seen_serial != serial && w->veil_slots[k].seen_serial < oldest) {
          oldest = w->veil_slots[k].seen_serial;
          sl = k;
        }
      }
      if (sl < 0) continue;
      memset(&w->veil_slots[sl], 0, sizeof w->veil_slots[sl]);
      w->veil_slots[sl].who = who;
      w->veil_slots[sl].is_new = 1;
    }
    w->veil_slots[sl].seen_serial = serial;
    a[6] = -(float)(sl + 1);
  }
  if (any) ensure_veil_tex(w);
}

// The state of the bare words that come after the glass run [start, end) (till the next glass), seen through
// its capture (gsrv, as gu places it), eased by dt, each once a frame; their frames asked for while what is behind them
// moved lately (backdrop_changed) or they are new. 1 where it drew (the main state then set again).
static int veil_run_updates(RenderWin *w, const float *f, int32_t start, int32_t end, int32_t count,
                            int backdrop_changed, double dt, uint64_t serial, const int *donor_of) {
  if (!w || ad_mode <= 0 || !gsrv || !veil_ps || !veil_cb || !w->veil_tex[0].t || !w->veil_tex[1].t) return 0;
  float tid = f[(size_t)start * MB_INST + 20];
  int ran = 0, past = 0;
  int cur = w->veil_cur, nxt = 1 - cur;
  for (int32_t i = end; i < count; i++) {
    const float *b = f + (size_t)i * MB_INST;
    int bk = (int)(b[5] + 0.5f);
    if ((bk == 5 || bk == 6) && b[20] < 0.0f && b[20] != tid) {
      // (past the next glass: only the words this capture serves as their donor, compute_donor_plan)
      if (!donor_of) break;
      past = 1;
      continue;
    }
    if (bk != 7 || b[23] >= 0.0f || b[6] >= 0.0f) continue;
    // (words a donor serves eased through its capture, as they are inked: not through the glass they follow, whose
    // capture leaves them out, grab_of_with_donors)
    int served = donor_of ? donor_of[i] : 0;
    if (past ? served != (int)tid : served < 0) continue;
    int sl = (int)(-b[6] + 0.5f) - 1;
    if (sl < 0 || sl >= MB_VEIL_MAX) continue;
    MBVeilSlot *v = &w->veil_slots[sl];
    if (v->updated_serial == serial) continue;
    if (!ran) {
      ID3D11ShaderResourceView *none8[8] = {NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL};
      ctx->PSSetShaderResources(0, 8, none8);
      ctx->VSSetShaderResources(0, 8, none8);
      ctx->CopyResource(w->veil_tex[nxt].t, w->veil_tex[cur].t);
      ctx->OMSetRenderTargets(1, &w->veil_tex[nxt].rt, NULL);
      D3D11_VIEWPORT vp = {0, 0, (float)MB_VEIL_MAX, 1.0f, 0, 1};
      ctx->RSSetViewports(1, &vp);
      ctx->RSSetState(raster_cut);
      ctx->VSSetShader(pvs, NULL, 0);
      ctx->PSSetShader(veil_ps, NULL, 0);
      ctx->IASetInputLayout(NULL);
      ctx->OMSetBlendState(NULL, NULL, 0xffffffff);
      ctx->UpdateSubresource(gbuf, 0, NULL, &gu, 0, 0);
      ID3D11Buffer *cbs[3] = {ubuf, gbuf, veil_cb};
      ctx->PSSetConstantBuffers(0, 3, cbs);
      ctx->PSSetShaderResources(2, 1, &gsrv);
      ctx->PSSetShaderResources(7, 1, &w->veil_tex[cur].srv);
      ctx->PSSetSamplers(0, 1, &sampler);
      ran = 1;
    }
    float cx, cy, hx, hy;
    mb_bare_text_boxf(b, &cx, &cy, &hx, &hy);
    struct { float box[4]; float ink[4]; float param[4]; } u = {
      {cx, cy, hx, hy}, {b[8], b[9], b[10], 1.0f}, {v->is_new ? 1.0f : 0.0f, (float)dt, (float)sl, (float)MB_VEIL_TAU}};
    D3D11_RECT sc = {sl, 0, sl + 1, 1};
    ctx->RSSetScissorRects(1, &sc);
    ctx->UpdateSubresource(veil_cb, 0, NULL, &u, 0, 0);
    ctx->Draw(3, 0);
    if (v->is_new) v->settle_left = 0.0;
    else if (backdrop_changed) v->settle_left = MB_VEIL_SETTLE_SEC;
    else v->settle_left = v->settle_left > dt ? v->settle_left - dt : 0.0;
    v->is_new = 0;
    v->updated_serial = serial;
    v->cx = cx; v->cy = cy; v->hx = hx; v->hy = hy;
  }
  if (ran) {
    ID3D11ShaderResourceView *none8[8] = {NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL};
    ctx->PSSetShaderResources(0, 8, none8);
    w->veil_cur = nxt;
  }
  return ran;
}

extern "C" void mb_host_render_dirty(double x, double y, double w, double h);
// (bare adaptive words easing: their own box)
static void veil_settle_dirty(RenderWin *w) {
  for (int k = 0; k < MB_VEIL_MAX; k++) {
    MBVeilSlot *v = &w->veil_slots[k];
    if (v->who != 0.0f && v->settle_left > 0.0)
      mb_host_render_dirty(v->cx - v->hx - 2.0, v->cy - v->hy - 2.0, v->hx * 2.0 + 4.0, v->hy * 2.0 + 4.0);
  }
}

static void ad_finalize_frame(RenderWin *w, int whole_frame, uint64_t serial) {
  if (!w) return;
  int settling = 0;
  for (int i = 0; i < MB_ADAPTIVE_MAX; i++) {
    MBAdSlot *s = &w->ad_slots[i];
    if (!s->active) continue;
    if (whole_frame && s->seen_serial != serial) {
      s->active = 0;
      s->settle_left = 0.0;
      continue;
    }
    if (s->settle_left > 0.0) settling = 1;
  }
  for (int k = 0; k < MB_VEIL_MAX; k++) {
    MBVeilSlot *v = &w->veil_slots[k];
    if (v->who == 0.0f) continue;
    if (whole_frame && v->seen_serial != serial) {
      memset(v, 0, sizeof *v);
      continue;
    }
    if (v->settle_left > 0.0) settling = 1;
  }
  w->ad_settling = settling;
}

static void slots_free(void);

static void glass_free_shared(void) {
  slots_free();
  if (!ctx) return;
  ID3D11ShaderResourceView *none[7] = {NULL, NULL, NULL, NULL, NULL, NULL, NULL};
  ctx->PSSetShaderResources(0, 7, none);
  ctx->VSSetShaderResources(0, 7, none);
  gsrv = NULL;
  for (int j = 0; j < 5; j++) level_release(&lv[j]);
  lv_w = lv_h = 0;
  for (int j = 0; j < 4; j++) level_release(&lens_lv[j]);
  lens_w = lens_h = 0;
}

static void glass_free(void) {
  glass_free_shared();
  if (!ctx) return;
  for (int k = 0; k < MB_WINS; k++) {
    for (int i = 0; i < 2; i++) {
      if (render_wins[k].ad_tex[i].srv) render_wins[k].ad_tex[i].srv->Release();
      if (render_wins[k].ad_tex[i].rt) render_wins[k].ad_tex[i].rt->Release();
      if (render_wins[k].ad_tex[i].t) render_wins[k].ad_tex[i].t->Release();
      render_wins[k].ad_tex[i] = level{};
      if (render_wins[k].veil_tex[i].srv) render_wins[k].veil_tex[i].srv->Release();
      if (render_wins[k].veil_tex[i].rt) render_wins[k].veil_tex[i].rt->Release();
      if (render_wins[k].veil_tex[i].t) render_wins[k].veil_tex[i].t->Release();
      render_wins[k].veil_tex[i] = level{};
    }
    if (render_wins[k].ad_peak_tex.srv) render_wins[k].ad_peak_tex.srv->Release();
    if (render_wins[k].ad_peak_tex.rt) render_wins[k].ad_peak_tex.rt->Release();
    if (render_wins[k].ad_peak_tex.t) render_wins[k].ad_peak_tex.t->Release();
    render_wins[k].ad_peak_tex = level{};
    ad_forget(&render_wins[k]);
  }
}

// Glass's levels (as big as the largest capture yet) let go of once this many frames in a row drew no glass (a sheet
// closed, the composer gone): held on, they are tens of MB at a window's size.
#define MB_GLASS_IDLE 180
static int glass_idle_frames;
static int glass_drawn;  // a frame drawing now reached glass (encode)

static void glass_idle_tick(void) {
  int any_glass = glass_drawn;
  if (!any_glass) {
    for (int k = 0; k < MB_WINS; k++) {
      if (render_wins[k].has_glass) {
        any_glass = 1;
        break;
      }
    }
  }
  if (any_glass) glass_idle_frames = 0;
  else if (glass_idle_frames < MB_GLASS_IDLE && ++glass_idle_frames == MB_GLASS_IDLE && lv_w > 0) glass_free();
  glass_drawn = 0;
}

// Offscreen blur layers (kind == 14 PUSH_BLUR_LAYER / kind == 15 POP_BLUR_LAYER): lazily allocated
// B8G8R8A8_UNORM layer targets and blur pyramid (full 8-bit alpha for smooth premultiplied edges).
#define MB_BLUR_LAYERS 4
static level bl_lv[MB_BLUR_LAYERS];
static int bl_w, bl_h;
static level bl_py[5];
static int bl_py_w, bl_py_h;

static void blur_layers_release(void) {
  if (ctx) {
    ID3D11ShaderResourceView *none[3] = {NULL, NULL, NULL};
    ctx->PSSetShaderResources(0, 3, none);
    ctx->VSSetShaderResources(0, 3, none);
  }
  for (int j = 0; j < MB_BLUR_LAYERS; j++) {
    if (bl_lv[j].srv) bl_lv[j].srv->Release();
    if (bl_lv[j].rt) bl_lv[j].rt->Release();
    if (bl_lv[j].t) bl_lv[j].t->Release();
    bl_lv[j] = level{};
  }
  bl_w = bl_h = 0;
  for (int j = 0; j < 5; j++) {
    if (bl_py[j].srv) bl_py[j].srv->Release();
    if (bl_py[j].rt) bl_py[j].rt->Release();
    if (bl_py[j].t) bl_py[j].t->Release();
    bl_py[j] = level{};
  }
  bl_py_w = bl_py_h = 0;
}

// A still window may never advance glass_idle_tick. Keep its adaptive history even when the
// shared scratch textures grew past what any remaining glass surface can use.
static void win_clear_shared(int w, int h) {
  bool drop_glass = !w || !h || lv_w > w || lv_h > h || lens_w > w || lens_h > h;
  bool drop_blur = !w || !h || bl_w > w || bl_h > h || bl_py_w > w || bl_py_h > h;
  if (drop_glass) {
    glass_free_shared();
    glass_idle_frames = 0;
  }
  if (drop_blur) blur_layers_release();
  if (drop_glass || drop_blur) {
    if (layer_vbuf) layer_vbuf->Release(), layer_vbuf = NULL;
    layer_vbuf_cap = 0;
  }
}

// The blur pyramid alone let go of (bl_py), the layers (bl_lv) kept: a POP_BLUR_LAYER whose pyramid cannot be had
// (VRAM out) still has the layers under it on the stack (their targets the outer layers draw back into, L.prev_rtv).
static void blur_py_release(void) {
  if (ctx) {
    ID3D11ShaderResourceView *none[3] = {NULL, NULL, NULL};
    ctx->PSSetShaderResources(0, 3, none);
    ctx->VSSetShaderResources(0, 3, none);
  }
  for (int j = 0; j < 5; j++) level_release(&bl_py[j]);
  bl_py_w = bl_py_h = 0;
}

static int ensure_blur_layer(int depth, int tw, int th) {
  if (!dev || depth < 0 || depth >= MB_BLUR_LAYERS || tw <= 0 || th <= 0) return 0;
  int win_resizing = rw_is_resizing(rw);
  int need_realloc = win_resizing ? (bl_w < tw || bl_h < th) : (bl_w != tw || bl_h != th);
  if (need_realloc) {
    for (int j = 0; j < MB_BLUR_LAYERS; j++) {
      if (bl_lv[j].srv) bl_lv[j].srv->Release();
      if (bl_lv[j].rt) bl_lv[j].rt->Release();
      if (bl_lv[j].t) bl_lv[j].t->Release();
      bl_lv[j] = level{};
    }
    if (win_resizing) {
      int nw = tw > bl_w ? ((tw + 255) & ~255) : bl_w;
      int nh = th > bl_h ? ((th + 255) & ~255) : bl_h;
      if (nw > D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION) nw = tw;
      if (nh > D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION) nh = th;
      bl_w = nw;
      bl_h = nh;
    } else {
      bl_w = tw;
      bl_h = th;
    }
  }
  if (!bl_lv[depth].t) {
    bl_lv[depth] = level_tex(DXGI_FORMAT_B8G8R8A8_UNORM, bl_w, bl_h);
    if (!bl_lv[depth].t || !bl_lv[depth].rt || !bl_lv[depth].srv) {
      bl_lv[depth] = level{};
      return 0;
    }
  }
  return 1;
}

static int ensure_blur_py(int w, int h) {
  if (!dev || w <= 0 || h <= 0) return 0;
  if (bl_py[0].t && bl_py_w >= w && bl_py_h >= h) return 1;
  int was_w = bl_py_w, was_h = bl_py_h;
  for (int j = 0; j < 5; j++) level_release(&bl_py[j]);
  bl_py_w = w > was_w ? w : was_w;
  bl_py_h = h > was_h ? h : was_h;
  for (int j = 0; j < 4; j++) {
    bl_py[j] = level_tex(DXGI_FORMAT_B8G8R8A8_UNORM, (bl_py_w + (1 << j) - 1) >> j,
                         (bl_py_h + (1 << j) - 1) >> j);
    if (!bl_py[j].t || !bl_py[j].rt || !bl_py[j].srv) {
      blur_py_release();
      return 0;
    }
  }
  bl_py[4] = level_tex(DXGI_FORMAT_B8G8R8A8_UNORM, bl_py_w, bl_py_h);
  if (!bl_py[4].t || !bl_py[4].rt || !bl_py[4].srv) {
    blur_py_release();
    return 0;
  }
  return 1;
}

static int ensure_bl_comp_vbuf(void) {
  if (bl_comp_vbuf) return 1;
  if (!dev) return 0;
  D3D11_BUFFER_DESC bd = {(UINT)(MB_INST * sizeof(float)), D3D11_USAGE_DYNAMIC,
                          D3D11_BIND_VERTEX_BUFFER, D3D11_CPU_ACCESS_WRITE, 0, 0};
  if (FAILED(dev->CreateBuffer(&bd, NULL, &bl_comp_vbuf)) || !bl_comp_vbuf) {
    bl_comp_vbuf = NULL;
    return 0;
  }
  return 1;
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

static ID3D11VertexShader *win_mesh_vs;
static ID3D11PixelShader *win_mesh_ps;
static ID3D11InputLayout *win_mesh_il;
static ID3D11Buffer *win_mesh_cb;
static ID3D11Buffer *win_mesh_vb;
static size_t win_mesh_vb_cap;
static ID3D11Buffer *win_mesh_ib;
static size_t win_mesh_ib_cap;
static ID3D11RasterizerState *win_mesh_rs;
static ID3D11BlendState *win_mesh_blend[7];

static mb_gpu3d_exec win_gpu3d_exec;
static void win_gpu3d_teardown(void);
static inline void win_layer_tex_dropped(int32_t id) {
  if (win_gpu3d_exec.dev > 0) mb_gpu3d_exec_invalidate_layer(&win_gpu3d_exec, id);
}

static ID3D11ShaderResourceView *mb_layer_srv(int id) {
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
  if (win_mesh_vs) { win_mesh_vs->Release(); win_mesh_vs = NULL; }
  if (win_mesh_ps) { win_mesh_ps->Release(); win_mesh_ps = NULL; }
  if (win_mesh_il) { win_mesh_il->Release(); win_mesh_il = NULL; }
  if (win_mesh_cb) { win_mesh_cb->Release(); win_mesh_cb = NULL; }
  if (win_mesh_vb) { win_mesh_vb->Release(); win_mesh_vb = NULL; }
  win_mesh_vb_cap = 0;
  if (win_mesh_ib) { win_mesh_ib->Release(); win_mesh_ib = NULL; }
  win_mesh_ib_cap = 0;
  if (win_mesh_rs) { win_mesh_rs->Release(); win_mesh_rs = NULL; }
  for (int i = 0; i < 7; i++) {
    if (win_mesh_blend[i]) { win_mesh_blend[i]->Release(); win_mesh_blend[i] = NULL; }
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
  glass_idle_frames = 0;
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

static void post_pass(level *src, int sw, int sh, level *dst, int w, int h, int mode, float sg, float dx, float dy) {
  ID3D11ShaderResourceView *none[3] = {NULL, NULL, NULL};
  ctx->PSSetShaderResources(0, 3, none);
  ctx->VSSetShaderResources(0, 3, none);
  ctx->OMSetRenderTargets(1, &dst->rt, NULL);
  D3D11_VIEWPORT vp = {0, 0, (float)w, (float)h, 0, 1};
  ctx->RSSetViewports(1, &vp);
  struct { float a[4], b[4]; MBContained edge; } u = {
    {1.0f / src->w, 1.0f / src->h, (float)mode, sg}, {(sw - 0.5f) / src->w, (sh - 0.5f) / src->h, dx, dy}, post_edge};
  ctx->UpdateSubresource(pbuf, 0, NULL, &u, 0, 0);
  ctx->PSSetConstantBuffers(0, 1, &pbuf);
  ctx->PSSetShaderResources(0, 1, &src->srv);
  ctx->Draw(3, 0);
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
// window's) a picture the frame being drawn has none of yet
static int encode_missing;
static int cut_on;
static D3D11_RECT cut;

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

#define MB_GRAB_STREAMS 4
struct GrabStreamHole {
  int sid;
  float rect[4];
  float clip[4];
  float rr[4];
  float uv[4];
};

static float win_glass_reach_of(const float *b) {
  int kind = (int)(b[5] + 0.5f);
  int is_contained = (kind == 5 && b[7] < 0.0f);
  int is_progressive = (kind == 5 && b[22] < -0.5f);
  if (is_contained || is_progressive) return 0.0f;
  float raw_blur = (kind == 6 && b[7] < 0.0f) ? 0.0f : fabsf(b[7]);
  int is_clear_liq = (kind == 6 && b[7] >= -0.001f && b[7] <= 0.1f && b[11] < 0.12f);
  float blur_r = (is_clear_liq && b[11] > 0.01f && raw_blur < 0.1f) ? 1.2f : raw_blur;
  float clear_refract_scale = (kind == 6 && fabsf(b[7]) < 0.01f && b[11] > 0.005f && b[11] < 0.31f) ? 2.20f : 1.0f;
  return 3.0f * blur_r + (kind == 6 ? b[21] * clear_refract_scale * (1.0f + fabsf(b[22])) + fmaxf(b[23], 0.0f) : 0.0f) + 2.0f;
}

// A capture of a run of glass (grab_of): where in the target it is copied from (px0, py0, w × h), how its blur is made
// (blur_grab) and what the glass is drawn with (show_blur). Made zeroed and compared whole (slot_same): nothing in it
// but what the capture is.
struct Grab {
  int px0, py0, w, h;
  int k, sk, lw_sk, lh_sk, use_l4;  // the levels halved down to, the one the blur is read at and its size, lv[4]'s
  int contained, progressive, dual, dual_fused_v, prog;
  int vis_x, vis_y, vis_w, vis_h;
  float sp, sg_f, dual_w, dual_wsp;
  float pbox[4], prr[4];  // progressive blur's shape (slots 52..59)
  MBContained edge;       // contained frosted glass's edge (mb_contained_make_in), the pre-pass's
  GU g;                   // the glass's uniforms the capture says (gb, shape, rad, misc[0..1])
  int stream_hole_n;
  GrabStreamHole stream_holes[MB_GRAB_STREAMS];
};

// what the run [start, end) of glass sees (frosted glass of the same capture further on, glass.pion shares_capture,
// too): into m, from a target pw × ph; 0 when none of it shows. Nothing drawn.
static int grab_of_with_donors(Grab *m, const float *f, int32_t start, int32_t end, int32_t count, int pw, int ph,
                               const int *donor_of) {
  memset(m, 0, sizeof *m);
  GU *g = &m->g;
  const float *a = f + start * MB_INST;
  // For frosted glass (kind 5), negative slot 7 is contained; for liquid glass (kind 6), negative slot 7 encodes clear-lens zoom.
  int kind = (int)(a[5] + 0.5f);
  int is_contained = (kind == 5 && a[7] < 0.0f);
  int is_progressive = (kind == 5 && a[22] < -0.5f);
  float raw_blur = (kind == 6 && a[7] < 0.0f) ? 0.0f : fabsf(a[7]);
  int is_clear_liq = (kind == 6 && a[7] >= -0.001f && a[7] <= 0.1f && a[11] < 0.12f);
  float col_ch = fmaxf(fmaxf(a[8], a[9]), a[10]) - fminf(fminf(a[8], a[9]), a[10]);
  float blur_r = (is_clear_liq && a[11] > 0.01f && raw_blur < 0.1f) ? 1.2f : raw_blur;
  float g_lo = fminf(fmaxf((a[11] - 0.02f) / 0.085f, 0.0f), 1.0f);
  g_lo = g_lo * g_lo * (3.0f - 2.0f * g_lo);
  float g_neu = fminf(fmaxf((a[11] - 0.405f) / 0.095f, 0.0f), 1.0f);
  g_neu = 1.0f - g_neu * g_neu * (3.0f - 2.0f * g_neu);
  float g_ch = fminf(fmaxf((col_ch - 0.08f) / 0.08f, 0.0f), 1.0f);
  g_ch = g_ch * g_ch * (3.0f - 2.0f * g_ch);
  float g_ta = fminf(fmaxf((a[11] - 0.72f) / 0.08f, 0.0f), 1.0f);
  g_ta = 1.0f - g_ta * g_ta * (3.0f - 2.0f * g_ta);
  float dual_b = fminf(fmaxf((blur_r - 0.2f) / 0.7f, 0.0f), 1.0f);
  dual_b = dual_b * dual_b * (3.0f - 2.0f * dual_b);
  float dual_hi = fminf(fmaxf((blur_r - 3.5f) / 1.0f, 0.0f), 1.0f);
  dual_hi = 1.0f - dual_hi * dual_hi * (3.0f - 2.0f * dual_hi);
  float dual_sz = fminf(fmaxf((fminf(a[2], a[3]) - 16.0f) / 12.0f, 0.0f), 1.0f);
  dual_sz = dual_sz * dual_sz * (3.0f - 2.0f * dual_sz);
  float min_dim = fminf(a[2], a[3]);
  float tall_t = fminf(fmaxf((min_dim - 44.0f) / 18.0f, 0.0f), 1.0f);
  tall_t = tall_t * tall_t * (3.0f - 2.0f * tall_t);
  float dual_base = 0.68f + 0.18f * tall_t;
  float dual_w = (kind == 6 && !is_clear_liq) ? (dual_base * dual_b * dual_hi * dual_sz * g_lo * fmaxf(g_neu, g_ch * g_ta)) : 0.0f;
  int is_dual = (dual_w > 0.005f);
  float dual_wsp = is_dual ? 14.0f : 0.0f;
  int merged_liquid = (kind == 6 && a[23] > 0.0f);
  int unmerged_liquid = (kind == 6 && !merged_liquid);
  float clear_refract_scale = (kind == 6 && fabsf(a[7]) < 0.01f && a[11] > 0.005f && a[11] < 0.31f) ? 2.20f : 1.0f;
  float margin = win_glass_reach_of(a);
  float x0 = 1e9f, y0 = 1e9f, x1 = -1e9f, y1 = -1e9f;
  int n = 0;
  for (int32_t i = start; i < end; i++) {
    const float *b = f + i * MB_INST;
    float bx0 = b[0] > b[16] ? b[0] : b[16], by0 = b[1] > b[17] ? b[1] : b[17];
    float bx1 = b[0] + b[2] < b[18] ? b[0] + b[2] : b[18], by1 = b[1] + b[3] < b[19] ? b[1] + b[3] : b[19];
    if (kind == 6) {
      float m23 = fmaxf(unmerged_liquid ? b[23] : a[23], 0.0f) + ((unmerged_liquid && b[23] <= -2.5f) ? 13.0f : ((unmerged_liquid && b[23] < -0.5f) ? 8.0f : 0.0f));
      bx0 = b[0] - m23; by0 = b[1] - m23; bx1 = b[0] + b[2] + m23; by1 = b[1] + b[3] + m23;
      if (merged_liquid && n < 8) {
        for (int k = 0; k < 4; k++) g->shape[n][k] = b[k];
        if (fmaxf(fmaxf(fabsf(b[36]), fabsf(b[37])), fmaxf(fabsf(b[38]), fabsf(b[39]))) > 0.0f) {
          for (int k = 0; k < 4; k++) g->rad[n][k] = b[36 + k];
        } else {
          for (int k = 0; k < 4; k++) g->rad[n][k] = b[4];
        }
        n++;
      }
      if (unmerged_liquid) {
        float bm = 3.0f * blur_r + b[21] * clear_refract_scale * (1.0f + fabsf(b[22])) + fmaxf(b[23], 0.0f) + 2.0f;
        if (bm > margin) margin = bm;
      }
    } else if (kind == 5 && b[21] == 0.0f && b[22] == 0.0f && b[23] < -0.5f) {
      float tp = (b[23] <= -2.5f) ? 13.0f : 8.0f;
      bx0 = (b[0] - tp) > b[16] ? (b[0] - tp) : b[16];
      by0 = (b[1] - tp) > b[17] ? (b[1] - tp) : b[17];
      bx1 = (b[0] + b[2] + tp) < b[18] ? (b[0] + b[2] + tp) : b[18];
      by1 = (b[1] + b[3] + tp) < b[19] ? (b[1] + b[3] + tp) : b[19];
    }
    if (bx0 < x0) x0 = bx0;
    if (by0 < y0) y0 = by0;
    if (bx1 > x1) x1 = bx1;
    if (by1 > y1) y1 = by1;
  }
  for (int32_t i = end; (kind == 5 || unmerged_liquid) && i < count; i++) {
    const float *b = f + i * MB_INST;
    if (b[20] != a[20]) continue;
    float bx0, by0, bx1, by1;
    if (unmerged_liquid) {
      float m23 = fmaxf(b[23], 0.0f) + (b[23] <= -2.5f ? 13.0f : (b[23] < -0.5f ? 8.0f : 0.0f));
      bx0 = b[0] - m23; by0 = b[1] - m23; bx1 = b[0] + b[2] + m23; by1 = b[1] + b[3] + m23;
      {
        float bm = 3.0f * blur_r + b[21] * clear_refract_scale * (1.0f + fabsf(b[22])) + fmaxf(b[23], 0.0f) + 2.0f;
        if (bm > margin) margin = bm;
      }
    } else {
      float t5 = (b[21] == 0.0f && b[22] == 0.0f && b[23] < -0.5f) ? (b[23] <= -2.5f ? 13.0f : 8.0f) : 0.0f;
      bx0 = (b[0] - t5) > b[16] ? (b[0] - t5) : b[16]; by0 = (b[1] - t5) > b[17] ? (b[1] - t5) : b[17];
      bx1 = (b[0] + b[2] + t5) < b[18] ? (b[0] + b[2] + t5) : b[18]; by1 = (b[1] + b[3] + t5) < b[19] ? (b[1] + b[3] + t5) : b[19];
    }
    if (bx0 < x0) x0 = bx0;
    if (by0 < y0) y0 = by0;
    if (bx1 > x1) x1 = bx1;
    if (by1 > y1) y1 = by1;
  }
  // (what bare adaptive words after it sample, behind their whole box (glass_damage.h mb_bare_text_box): in the capture
  // too, not clamped to its edge; but those a donor's capture serves, compute_donor_plan)
  float cap_x0 = x0, cap_y0 = y0, cap_x1 = x1, cap_y1 = y1;
  // (a progressive blur's capture past the edges it fades at, its halo's, from its own box before the bare words below
  // widen it, as glass_damage.h does: mb_prog_capture_reach)
  if (is_progressive) {
    double rx0 = cap_x0, ry0 = cap_y0, rx1 = cap_x1, ry1 = cap_y1;
    mb_prog_capture_reach(a, blur_r, &rx0, &ry0, &rx1, &ry1);
    cap_x0 = (float)rx0; cap_y0 = (float)ry0; cap_x1 = (float)rx1; cap_y1 = (float)ry1;
  }
  for (int32_t i = end; i < count; ) {
    const float *b = f + i * MB_INST;
    int bk = (int)(b[5] + 0.5f);
    if (bk == 8) {
      int32_t child_n = (int32_t)(b[12] + 0.5f);
      if (child_n < 0) child_n = 0;
      if (i + 1 + child_n > count) child_n = count - i - 1;
      i += 1 + child_n;
      continue;
    }
    if ((bk == 5 || bk == 6) && b[20] < 0.0f && b[20] != a[20]) break;
    if ((bk == 2 || bk == 7 || bk == 10 || bk == 11 || bk == 18) && b[23] < 0.0f && (!donor_of || donor_of[i] >= 0)) {
      float cx, cy, hx, hy;
      if (bk == 2 || bk == 7) {
        mb_bare_text_boxf(b, &cx, &cy, &hx, &hy);
      } else if (bk == 10) {
        cx = b[0] + b[2] * 0.5f; cy = b[1] + b[3] * 0.5f;
        hx = hy = fmaxf(-b[23] * 0.5f, 1.0f);
      } else {
        cx = b[0] + b[2] * 0.5f + b[6]; cy = b[1] + b[3] * 0.5f + b[7];
        hx = hy = fmaxf(-b[23] * 0.5f, 1.0f);
      }
      if (cx - hx < cap_x0) cap_x0 = cx - hx;
      if (cy - hy < cap_y0) cap_y0 = cy - hy;
      if (cx + hx > cap_x1) cap_x1 = cx + hx;
      if (cy + hy > cap_y1) cap_y1 = cy + hy;
    }
    i++;
  }
  g->misc[0] = (float)n;
  float through_hole = 0.0f;
  if (kind == 5 || kind == 6) {
    float gx0 = cap_x0 - margin, gy0 = cap_y0 - margin, gx1 = cap_x1 + margin, gy1 = cap_y1 + margin;
    for (int32_t hi = 0; hi < start; hi++) {
      const float *hb = f + (size_t)hi * MB_INST;
      if ((int)(hb[5] + 0.5f) != 9) continue;
      float hx0 = fmaxf(hb[0], hb[16]), hy0 = fmaxf(hb[1], hb[17]);
      float hx1 = fminf(hb[0] + hb[2], hb[18]), hy1 = fminf(hb[1] + hb[3], hb[19]);
      if (!(hx1 > hx0 && hy1 > hy0 && hx0 < gx1 && gx0 < hx1 && hy0 < gy1 && gy0 < hy1)) continue;
      int32_t vid = (hb[20] > (float)MB_VIEW_TEX && hb[20] < (float)MB_LAYER_TEX) ? ((int32_t)hb[20] - MB_VIEW_TEX) : 0;
      int sid = (vid > 0) ? mb_views_stream_of(vid) : 0;
      int has_srv = (sid > 0 && mb_stream_srv(sid) != NULL) ? 1 : 0;
      if (under_ps && blend_under && has_srv && m->stream_hole_n < MB_GRAB_STREAMS) {
        GrabStreamHole *sh = &m->stream_holes[m->stream_hole_n++];
        sh->sid = sid;
        sh->rect[0] = hb[0]; sh->rect[1] = hb[1]; sh->rect[2] = hb[2]; sh->rect[3] = hb[3];
        sh->clip[0] = hx0; sh->clip[1] = hy0; sh->clip[2] = hx1; sh->clip[3] = hy1;
        for (int rk = 0; rk < 4; rk++) sh->rr[rk] = hb[36 + rk];
        if (hb[14] > 0.0f || hb[15] > 0.0f) {
          sh->uv[0] = hb[12]; sh->uv[1] = hb[13]; sh->uv[2] = hb[14]; sh->uv[3] = hb[15];
        } else {
          sh->uv[0] = 0.0f; sh->uv[1] = 0.0f; sh->uv[2] = 1.0f; sh->uv[3] = 1.0f;
        }
      } else if (kind == 6) {
        through_hole = 1.0f;
      }
    }
  }
  g->misc[1] = through_hole;
  g->gb[0] = x0 - 2; g->gb[1] = y0 - 2; g->gb[2] = x1 + 2; g->gb[3] = y1 + 2;
  float sc = (float)vscale;
  int px0 = (int)floorf((cap_x0 - margin) * sc), py0 = (int)floorf((cap_y0 - margin) * sc);
  int px1 = (int)ceilf((cap_x1 + margin) * sc), py1 = (int)ceilf((cap_y1 + margin) * sc);
  if (px0 < 0) px0 = 0;
  if (py0 < 0) py0 = 0;
  if (px1 > pw) px1 = pw;
  if (py1 > ph) py1 = ph;
  if (px1 <= px0 || py1 <= py0 || x1 <= x0 || y1 <= y0) return 0;
  int w = px1 - px0, h = py1 - py0;
  int vis_x = 0, vis_y = 0, vis_w = w, vis_h = h;
  if (is_progressive) {
    int vx0 = (int)floorf(x0 * sc) - px0 - 2;
    int vy0 = (int)floorf(y0 * sc) - py0 - 2;
    int vx1 = (int)ceilf(x1 * sc) - px0 + 2;
    int vy1 = (int)ceilf(y1 * sc) - py0 + 2;
    if (vx0 < 0) vx0 = 0;
    if (vy0 < 0) vy0 = 0;
    if (vx1 > w) vx1 = w;
    if (vy1 > h) vy1 = h;
    if (vx1 <= vx0) { vx0 = 0; vx1 = w; }
    if (vy1 <= vy0) { vy0 = 0; vy1 = h; }
    vis_x = vx0; vis_y = vy0; vis_w = vx1 - vx0; vis_h = vy1 - vy0;
  }
  // (a progressive blur cut round contained too, its box its capture's: contained.h)
  const float cap_box[4] = {cap_x0, cap_y0, cap_x1, cap_y1};
  int contained = (is_contained || is_progressive) ? mb_contained_make_in(&m->edge, a, px0 / sc, py0 / sc, 1.0f / sc, 1.0f / sc, cap_box) : 0;
  float sharp_fade = fminf(fmaxf((blur_r - 1.5f) / 1.5f, 0.0f), 1.0f);
  sharp_fade = sharp_fade * sharp_fade * (3.0f - 2.0f * sharp_fade);
  float crisp = fminf(dual_w / 0.10f, 1.0f);
  float sp = blur_r * (1.0f - crisp * (1.0f - sharp_fade)) * sc;
  int k = 0;
  if (sp >= 2.4f) k = 1;
  while (k < 3 && sp / (float)(1 << (k + 1)) >= 2.0f) k++;
  if (is_dual && k == 0 && sc >= 2.0f) k = 1;
  if (is_progressive && k == 0 && sp > 0.5f) k = 1;
  if (is_progressive && sp >= 2.5f && k < 2) k = 2;
  if (k >= 3) { is_dual = 0; dual_w = 0.0f; dual_wsp = 0.0f; }
  int lw[4] = {w}, lh[4] = {h};
  for (int j = 1; j <= 3; j++) {
    lw[j] = (lw[j - 1] + 1) / 2;
    lh[j] = (lh[j - 1] + 1) / 2;
  }
  float sk_f = sp / (float)(1 << k);
  float pre_f = k > 0 ? 0.75f * (1.0f - powf(0.25f, (float)k)) / 3.0f + 1.0f / 6.0f : 0.0f;
  float sg_f = sqrtf(sk_f * sk_f - pre_f > 0 ? sk_f * sk_f - pre_f : 0);
  int prog = prog_ps != NULL;
  int dual_fused_v = 0;
  if (is_dual && prog) dual_fused_v = (sg_f > (k > 0 ? 0.55f : 0.3f));
  int sk = (is_progressive && prog) ? 0 : k;
  m->px0 = px0; m->py0 = py0; m->w = w; m->h = h;
  m->k = k; m->sk = sk; m->lw_sk = lw[sk]; m->lh_sk = lh[sk];
  m->use_l4 = (is_progressive && prog) || (is_dual && prog && !dual_fused_v) || (contained && k == 0);
  m->contained = contained; m->progressive = is_progressive; m->dual = is_dual; m->dual_fused_v = dual_fused_v;
  m->prog = prog;
  m->vis_x = vis_x; m->vis_y = vis_y; m->vis_w = vis_w; m->vis_h = vis_h;
  m->sp = sp; m->sg_f = sg_f; m->dual_w = dual_w; m->dual_wsp = dual_wsp;
  if (is_progressive) {
    for (int i = 0; i < 4; i++) { m->pbox[i] = a[52 + i]; m->prr[i] = a[56 + i]; }
  }
  return 1;
}

// The glass's uniforms a capture says (whether it shows or not: what the instances after it are drawn with).
static void glass_gu(const Grab *m) {
  memcpy(gu.gb, m->g.gb, sizeof gu.gb);
  memcpy(gu.shape, m->g.shape, sizeof gu.shape);
  memcpy(gu.rad, m->g.rad, sizeof gu.rad);
  gu.misc[0] = m->g.misc[0];
  gu.misc[1] = m->g.misc[1];
  gu.misc[2] = cosf(g_light_angle);
  gu.misc[3] = sinf(g_light_angle);
}

// What the glass is drawn with: the blur of capture m as level L holds it (its top left), and where.
static void show_blur(const Grab *m, const level *L) {
  float sc = (float)vscale;
  float d = (float)(1 << m->sk);
  gsrv = L->srv;
  gu.map[0] = sc / d / L->w; gu.map[1] = sc / d / L->h;
  gu.map[2] = -(float)m->px0 / d / L->w; gu.map[3] = -(float)m->py0 / d / L->h;
  if (m->progressive && m->prog) {
    gu.uvc[0] = ((float)m->vis_x + 0.5f) / L->w; gu.uvc[1] = ((float)m->vis_y + 0.5f) / L->h;
    gu.uvc[2] = ((float)(m->vis_x + m->vis_w) - 0.5f) / L->w; gu.uvc[3] = ((float)(m->vis_y + m->vis_h) - 0.5f) / L->h;
  } else {
    gu.uvc[0] = 0.5f / L->w; gu.uvc[1] = 0.5f / L->h;
    gu.uvc[2] = (m->lw_sk - 0.5f) / L->w; gu.uvc[3] = (m->lh_sk - 0.5f) / L->h;
  }
}

static int glass_blurs;  // captures copied and blurred (blur_grab), not shown from a slot (read by the tests)

extern "C" int invar_win_glass_blurs(void) { return glass_blurs; }

static void main_state(ID3D11RenderTargetView *target, int pw, int ph);

static bool is_backdrop_stream(int kind, int tex) {
  return kind != 9 && tex > MB_STREAM_TEX && tex < MB_VIEW_TEX && mb_stream_is_backdrop_only(tex - MB_STREAM_TEX);
}

// A ready capture-only stream contributes to the next glass input instead of the canvas.
static int is_host_backdrop(int kind, int tid) {
  return is_backdrop_stream(kind, tid) && mb_stream_srv(tid - MB_STREAM_TEX) != NULL;
}

// Draw capture-only streams into the blur input. The viewport keeps their original
// scene coordinates, UVs and clips while addressing this capture's slice of the canvas.
static void draw_capture_streams(const float *f, int first, int end, const Grab *m, int pw, int ph) {
  main_state(lv[0].rt, pw, ph);
  const float sc = (float)vscale;
  D3D11_VIEWPORT vp = {0, 0, (float)m->w, (float)m->h, 0, 1};
  struct { float vp[2], scale, inv_atlas, origin[2], padding[2], blur_layer, pad[3]; } u = {
    {(float)m->w / sc, (float)m->h / sc}, sc, 1.0f / (float)atlas_side,
    {(float)m->px0 / sc, (float)m->py0 / sc}, {(float)atlas_side, text_tuning}, 0.0f, {0}};
  ctx->UpdateSubresource(ubuf, 0, NULL, &u, 0, 0);
  D3D11_RECT slice = {0, 0, m->w, m->h};
  ctx->RSSetViewports(1, &vp);
  ctx->RSSetState(raster_cut);
  ctx->RSSetScissorRects(1, &slice);
  for (int i = first; i < end; ++i) {
    const float *b = f + (size_t)i * MB_INST;
    int tex = (int)b[20];
    if (!is_backdrop_stream((int)(b[5] + 0.5f), tex)) continue;
    auto *srv = (ID3D11ShaderResourceView *)mb_stream_srv(tex - MB_STREAM_TEX);
    if (!srv) continue;
    ctx->PSSetShaderResources(1, 1, &srv);
    ctx->PSSetShader(kind_ps((int)(b[5] + 0.5f)), NULL, 0);
    ctx->DrawInstanced(6, 1, 0, (UINT)i);
  }
  ID3D11ShaderResourceView *none = NULL;
  ctx->PSSetShaderResources(1, 1, &none);
  ctx->OMSetRenderTargets(0, NULL, NULL);
  u.vp[0] = (float)vw; u.vp[1] = (float)vh;
  u.origin[0] = u.origin[1] = 0;
  ctx->UpdateSubresource(ubuf, 0, NULL, &u, 0, 0);
}

// Copy the target, composite stream inputs and blur the result in private GPU textures.
static level *blur_grab(ID3D11RenderTargetView *target, const Grab *m, int pw, int ph,
                        const float *f, int first_stream, int end_stream) {
  glass_blurs++;
  int px0 = m->px0, py0 = m->py0, w = m->w, h = m->h, k = m->k;
  float sc = (float)vscale;
  if (!ensure_levels(w, h, pw, ph)) return NULL;
  ID3D11Resource *res = NULL;
  target->GetResource(&res);
  if (!res) return NULL;
  D3D11_BOX box = {(UINT)px0, (UINT)py0, 0, (UINT)(px0 + w), (UINT)(py0 + h), 1};
  ctx->CopySubresourceRegion(lv[0].t, 0, 0, 0, 0, res, 0, &box);
  res->Release();
  if (m->stream_hole_n > 0 && under_ps && blend_under) {
    ID3D11ShaderResourceView *ssrvs[MB_GRAB_STREAMS] = {};
    for (int si = 0; si < m->stream_hole_n; si++) {
      ssrvs[si] = (ID3D11ShaderResourceView *)mb_stream_srv(m->stream_holes[si].sid);
    }
    ID3D11ShaderResourceView *none3[3] = {NULL, NULL, NULL};
    ctx->PSSetShaderResources(0, 3, none3);
    ctx->VSSetShaderResources(0, 3, none3);
    ctx->OMSetRenderTargets(1, &lv[0].rt, NULL);
    D3D11_VIEWPORT vp = {0, 0, (float)w, (float)h, 0, 1};
    ctx->RSSetViewports(1, &vp);
    ctx->VSSetShader(pvs, NULL, 0);
    ctx->PSSetShader(under_ps, NULL, 0);
    ctx->IASetInputLayout(NULL);
    ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ctx->OMSetBlendState(blend_under, NULL, 0xffffffff);
    ctx->RSSetState(raster_cut);
    ctx->PSSetSamplers(0, 1, &sampler);
    for (int si = m->stream_hole_n - 1; si >= 0; si--) {
      if (!ssrvs[si]) continue;
      const GrabStreamHole *sh = &m->stream_holes[si];
      int sx0 = (int)floorf(sh->clip[0] * sc) - px0;
      int sy0 = (int)floorf(sh->clip[1] * sc) - py0;
      int sx1 = (int)ceilf(sh->clip[2] * sc) - px0;
      int sy1 = (int)ceilf(sh->clip[3] * sc) - py0;
      if (sx0 < 0) sx0 = 0;
      if (sy0 < 0) sy0 = 0;
      if (sx1 > w) sx1 = w;
      if (sy1 > h) sy1 = h;
      if (sx1 <= sx0 || sy1 <= sy0) continue;
      struct { float a[4], b[4]; MBContained edge; } u = {};
      u.a[0] = (float)px0;
      u.a[1] = (float)py0;
      u.a[2] = sc;
      for (int rk = 0; rk < 4; rk++) {
        u.edge.map[rk] = sh->uv[rk];
        u.edge.box[rk] = sh->rect[rk];
        u.edge.rr[rk] = sh->rr[rk];
      }
      ctx->UpdateSubresource(pbuf, 0, NULL, &u, 0, 0);
      ctx->PSSetConstantBuffers(0, 1, &pbuf);
      ctx->PSSetShaderResources(0, 1, &ssrvs[si]);
      D3D11_RECT sc_r = {(LONG)sx0, (LONG)sy0, (LONG)sx1, (LONG)sy1};
      ctx->RSSetScissorRects(1, &sc_r);
      ctx->Draw(3, 0);
    }
    ctx->PSSetShaderResources(0, 1, &none3[0]);
    ctx->OMSetRenderTargets(0, NULL, NULL);
    ctx->OMSetBlendState(NULL, NULL, 0xffffffff);
    ctx->RSSetState(raster);
  }
  if (first_stream >= 0) draw_capture_streams(f, first_stream, end_stream, m, pw, ph);
  ctx->VSSetShader(pvs, NULL, 0);
  ctx->PSSetShader(pps, NULL, 0);
  ctx->IASetInputLayout(NULL);
  ctx->OMSetBlendState(NULL, NULL, 0xffffffff);
  // (the passes over the levels whole, not cut to the part)
  ctx->RSSetState(raster);
  int contained = m->contained;
  if (contained) post_edge = m->edge;
  int is_dual = m->dual, is_progressive = m->progressive;
  float sp = m->sp, sg_f = m->sg_f, dual_w = m->dual_w, dual_wsp = m->dual_wsp;
  int lw[4] = {w}, lh[4] = {h};
  for (int j = 1; j <= 3; j++) {
    lw[j] = (lw[j - 1] + 1) / 2;
    lh[j] = (lh[j - 1] + 1) / 2;
  }
  if (is_dual && m->prog) {
    for (int j = 1; j <= 3; j++) {
      post_pass(&lv[j - 1], lw[j - 1], lh[j - 1], &lv[j], lw[j], lh[j], 1, 0, 0, 0);
    }
    float wsp = (dual_wsp > 0.0f ? dual_wsp : 14.0f) * sc;
    float wsk = wsp / 8.0f;
    float wpre = 0.75f * (1.0f - 1.0f / 64.0f) / 3.0f + 1.0f / 6.0f;
    float wsg = sqrtf(fmaxf(wsk * wsk - wpre, 0.0f));
    if (wsg > 0.3f) {
      post_pass(&lv[3], lw[3], lh[3], &lv[4], lw[3], lh[3], 6, wsg, 1, 0);
      post_pass(&lv[4], lw[3], lh[3], &lv[3], lw[3], lh[3], 6, wsg, 0, 1);
    }
    int dual_fused_v = m->dual_fused_v;
    if (dual_fused_v) {
      post_pass(&lv[k], lw[k], lh[k], &lv[4], lw[k], lh[k], 2, sg_f, 1, 0);
    }
    memset(&post_edge, 0, sizeof post_edge);
    float d3 = (float)(1 << (3 - k));
    float tw3 = (float)lv[3].w, th3 = (float)lv[3].h;
    post_edge.rc[0] = ((float)lw[3] - 0.5f) / tw3;
    post_edge.rc[1] = ((float)lh[3] - 0.5f) / th3;
    post_edge.rc[2] = 1.0f - dual_w;
    post_edge.rc[3] = k > 0 ? 0.277f : 0.0f;
    post_edge.rs[0] = 1.0f / (d3 * tw3); post_edge.rs[1] = 1.0f / (d3 * th3);
    post_edge.rs[2] = 1.0f / tw3;        post_edge.rs[3] = 1.0f / th3;
    level *src = dual_fused_v ? &lv[4] : &lv[k];
    level *dst = dual_fused_v ? &lv[k] : &lv[4];
    ID3D11ShaderResourceView *none4[4] = {NULL, NULL, NULL, NULL};
    ctx->PSSetShaderResources(0, 4, none4);
    ctx->VSSetShaderResources(0, 4, none4);
    ctx->PSSetShader(prog_ps, NULL, 0);
    ctx->OMSetRenderTargets(1, &dst->rt, NULL);
    D3D11_VIEWPORT vp = {0, 0, (float)lw[k], (float)lh[k], 0, 1};
    ctx->RSSetViewports(1, &vp);
    struct { float a[4], b[4]; MBContained edge; } u = {
      {1.0f / src->w, 1.0f / src->h, 5.0f, dual_fused_v ? sg_f : 0.0f},
      {((float)lw[k] - 0.5f) / src->w, ((float)lh[k] - 0.5f) / src->h, 0.0f, dual_fused_v ? 1.0f : 0.0f},
      post_edge};
    ctx->UpdateSubresource(pbuf, 0, NULL, &u, 0, 0);
    ctx->PSSetConstantBuffers(0, 1, &pbuf);
    ID3D11ShaderResourceView *srvs[4] = {src->srv, NULL, NULL, lv[3].srv};
    ctx->PSSetShaderResources(0, 4, srvs);
    ctx->Draw(3, 0);
    ctx->PSSetShaderResources(0, 4, none4);
  } else if (is_progressive && m->prog) {
    if (contained && edge_ps) {
      // (cut round, contained.h: the capture's pixels outside the cut taken from inside it first, mode 3, then back in
      // lv[0], which the levels and mode 4 read; lv[4] is mode 4's own. Back by a pass, not a copy: lv[4]'s format,
      // R10G10B10A2, is of another group than lv[0]'s B8G8R8A8, which CopySubresourceRegion cannot cross; a Gaussian
      // along no direction looks at the one point, the same texel, each 8-bit value back as it was)
      ctx->PSSetShader(edge_ps, NULL, 0);
      post_pass(&lv[0], w, h, &lv[4], w, h, 3, 0, 0, 0);
      ctx->PSSetShader(pps, NULL, 0);
      post_pass(&lv[4], w, h, &lv[0], w, h, 2, 0.25f, 0, 0);
    }
    float prev_var = 0.0f;
    for (int j = 1; j <= k; j++) {
      post_pass(&lv[j - 1], lw[j - 1], lh[j - 1], &lv[j], lw[j], lh[j], 1, 0, 0, 0);
      float target_px = mb_prog_level_px(sp, j, k);
      float have_var = prev_var + 0.75f * (float)(1 << (2 * j - 2));
      float need_var = fmaxf(target_px * target_px - have_var, 0.0f);
      float sg_j = sqrtf(need_var) / (float)(1 << j);
      if (sg_j > 0.3f) {
        post_pass(&lv[j], lw[j], lh[j], &lv[4], lw[j], lh[j], 2, sg_j, 1, 0);
        post_pass(&lv[4], lw[j], lh[j], &lv[j], lw[j], lh[j], 2, sg_j, 0, 1);
      }
      prev_var = fmaxf(have_var, target_px * target_px);
    }
    memset(&post_edge, 0, sizeof post_edge);
    post_edge.map[0] = (float)px0 / sc; post_edge.map[1] = (float)py0 / sc;
    post_edge.map[2] = 1.0f / sc; post_edge.map[3] = 1.0f / sc;
    for (int i = 0; i < 4; i++) { post_edge.box[i] = m->pbox[i]; post_edge.rr[i] = m->prr[i]; }
    post_edge.clip[0] = sp; post_edge.clip[1] = (float)k;
    float *ms[4] = {post_edge.rc, post_edge.rs, post_edge.outer, post_edge.orc};
    for (int j = 0; j < 4; j++) {
      float dj = (float)(1 << j), tw = (float)lv[j].w, th = (float)lv[j].h;
      ms[j][0] = 1.0f / (dj * tw); ms[j][1] = 1.0f / (dj * th);
      ms[j][2] = ((float)lw[j] - 0.5f) / tw; ms[j][3] = ((float)lh[j] - 0.5f) / th;
    }
    ID3D11ShaderResourceView *none4[4] = {NULL, NULL, NULL, NULL};
    ctx->PSSetShaderResources(0, 4, none4);
    ctx->VSSetShaderResources(0, 4, none4);
    ctx->PSSetShader(prog_ps, NULL, 0);
    ctx->OMSetRenderTargets(1, &lv[4].rt, NULL);
    D3D11_VIEWPORT vp = {0, 0, (float)w, (float)h, 0, 1};
    ctx->RSSetViewports(1, &vp);
    struct { float a[4], b[4]; MBContained edge; } u = {
      {1.0f / lv[0].w, 1.0f / lv[0].h, 4.0f, 0.0f}, {(w - 0.5f) / lv[0].w, (h - 0.5f) / lv[0].h, 0.0f, 0.0f}, post_edge};
    ctx->UpdateSubresource(pbuf, 0, NULL, &u, 0, 0);
    ctx->PSSetConstantBuffers(0, 1, &pbuf);
    ID3D11ShaderResourceView *srvs[4] = {lv[0].srv, lv[1].srv, lv[2].srv, lv[3].srv};
    ctx->PSSetShaderResources(0, 4, srvs);
    ctx->RSSetState(raster_cut);
    D3D11_RECT vsc = {m->vis_x, m->vis_y, m->vis_x + m->vis_w, m->vis_y + m->vis_h};
    ctx->RSSetScissorRects(1, &vsc);
    ctx->Draw(3, 0);
    ctx->RSSetState(raster);
    ctx->PSSetShaderResources(0, 4, none4);
  } else {
    if (contained) {
      ctx->PSSetShader(edge_ps, NULL, 0);
      post_pass(&lv[0], w, h, &lv[4], w, h, 3, 0, 0, 0);
      ctx->PSSetShader(pps, NULL, 0);
    }
    for (int j = 1; j <= k; j++)
      post_pass(j == 1 && contained ? &lv[4] : &lv[j - 1], lw[j - 1], lh[j - 1], &lv[j], lw[j], lh[j], 1, 0, 0, 0);
    // what is left of the deviation once the halvings' and the last look's (bilinear) spread are taken out
    if (sg_f > 0.3f) {
      level *from = contained && k == 0 ? &lv[4] : &lv[k];
      level *tmp = contained && k == 0 ? &lv[0] : &lv[4];
      post_pass(from, lw[k], lh[k], tmp, lw[k], lh[k], 2, sg_f, 1, 0);
      post_pass(tmp, lw[k], lh[k], from, lw[k], lh[k], 2, sg_f, 0, 1);
    }
    ID3D11ShaderResourceView *none[3] = {NULL, NULL, NULL};
    ctx->PSSetShaderResources(0, 3, none);
    ctx->VSSetShaderResources(0, 3, none);
  }
  return m->use_l4 ? &lv[4] : &lv[k];
}

// ---- glass slots ----
// A run of glass whose capture is what a slot's was of (the instances before it that reach into it, transitively
// through earlier glass and adaptive ink, the pieces of the frame's shapes, the ground, the atlas and images as they
// were, at the same target size and scale) is drawn with that slot's blur: no copy, no passes. A frame where something
// moved under one group of glass makes that group's blur again, the others' kept (a caret blinking in a composer over
// a chat at rest blurs nothing). Never kept: a capture with a stream or a native view's hole under
// it (its pictures change under the same instances), one inside a blur layer (its own target), one an image under it
// had no texture for yet (encode_missing). Offscreen layers (MB_LAYER_TEX + id) are kept and selectively invalidated
// per layer on write/destroy. As apple_render.m and gles_render.h keep theirs.
#define MB_GLASS_SLOTS 32
// The slots' textures together kept under this many bytes (slots_evict_budget): past it the least lately shown are let
// go of, those of the frame being drawn kept until it is done; a blur much smaller than the level it was made in is
// copied into a texture of its own size (slot_fill) rather than taking the level's whole texture.
#define MB_GLASS_CACHE_MAX_BYTES ((size_t)64 * 1024 * 1024)
struct GlassSlot {
  level bt;
  float *under;
  size_t under_cap, under_n;
  int32_t picked;
  Grab grab;
  double key[7];
  int32_t atlas_gen;
  uint64_t atlas_overwrite_seq;
  uint64_t image_free_seq;
  int has_image;
  int valid;
  int tid;
  unsigned used;
};
static GlassSlot gslots[MB_GLASS_SLOTS];
static unsigned gslots_clock;
// (encode_rects': the slots shown before the frame being drawn have `used` at most this)
static unsigned gslots_frame_clock;
// what the capture now is of (under_take), as a slot keeps it
static float *under_now;
static size_t under_now_cap, under_now_n;
static int32_t under_picked;
static int under_has_image;

static DXGI_FORMAT level_format(const level *l) {
  D3D11_TEXTURE2D_DESC td = {};
  if (l->t) l->t->GetDesc(&td);
  return td.Format;
}

static size_t level_bytes(const level *l) { return l->t ? (size_t)l->w * (size_t)l->h * 4 : 0; }

static MBGlassDamagePins damage_pins;

static void slots_free(void) {
  for (int i = 0; i < MB_GLASS_SLOTS; i++) {
    if (damage_pins.mask & (1u << i)) continue;
    level_release(&gslots[i].bt);
    free(gslots[i].under);
    gslots[i] = GlassSlot{};
  }
  free(under_now);
  under_now = NULL;
  under_now_cap = under_now_n = 0;
}

static int slot_uses_tid(const GlassSlot *s, int32_t target_tid) {
  if (!s->valid || !s->under || s->picked <= 0) return 0;
  float target = (float)target_tid;
  for (int32_t p = 0; p < s->picked; p++) {
    if (s->under[(size_t)p * MB_INST + 20] == target) return 1;
  }
  return 0;
}

static void slots_invalidate_layer(int32_t layer_id) {
  int32_t target_tid = MB_LAYER_TEX + layer_id;
  for (int i = 0; i < MB_GLASS_SLOTS; i++) {
    if (slot_uses_tid(&gslots[i], target_tid)) gslots[i].valid = 0;
  }
}

extern "C" void invar_win_glass_forget(void) {
  for (int i = 0; i < MB_GLASS_SLOTS; i++) gslots[i].valid = 0;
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

// Whether instance i (its run of glass starting at `run`) draws anything in g (x0, y0, x1, y1, points): its quad as
// the vertex shader makes it (grown round its rect, liquid glass over its group's bounds, rotated when turned).
static int reaches(const float *f, int32_t i, int32_t run, const float g[4]) {
  const float *b = f + (size_t)i * MB_INST;
  int kind = (int)(b[5] + 0.5f);
  if (b[32] != 0.0f && kind == 6 && (b[23] > 0.0f || f[(size_t)run * MB_INST + 23] > 0.0f)) return 1;
  float e = (kind == 2 || kind == 14 || kind == 15) ? fabsf(b[7]) * 3.0f + ((kind == 2 && b[20] <= -2.5f) ? 14.0f : 2.0f) : 1.0f;
  // (liquid: its group's bounds, each shape and the first's reach round it, 2 more: grab_of; bubble tails: +9pt)
  int tail_05 = (kind == 0 || kind == 5) && b[21] == 0.0f && b[22] == 0.0f && b[23] < -0.5f;
  if (kind == 6) e = fmaxf(fmaxf(b[23], f[(size_t)run * MB_INST + 23]), 0.0f) + ((b[23] <= -2.5f) ? 14.0f : ((b[23] < -0.5f) ? 9.0f : 2.0f));
  else if (tail_05) e = (b[23] <= -2.5f) ? 14.0f : 9.0f;
  else if (kind == 8) e = fmaxf(b[7], 0.0f) * 3.0f + fmaxf(b[14], 0.0f) + 4.0f;
  e += 1.0f;
  float rx0 = fminf(b[0], b[0] + b[2]) - e, rx1 = fmaxf(b[0], b[0] + b[2]) + e;
  float ry0 = fminf(b[1], b[1] + b[3]) - e, ry1 = fmaxf(b[1], b[1] + b[3]) + e;
  float x0 = rx0, x1 = rx1, y0 = ry0, y1 = ry1;
  if (kind != 17 && b[32] != 0.0f) {
    float c = cosf(b[32]), s = sinf(b[32]);
    float ox = b[33], oy = b[34];
    float px[4] = {rx0, rx1, rx0, rx1};
    float py[4] = {ry0, ry0, ry1, ry1};
    x0 = x1 = ox + c * (px[0] - ox) - s * (py[0] - oy);
    y0 = y1 = oy + s * (px[0] - ox) + c * (py[0] - oy);
    for (int k = 1; k < 4; k++) {
      float ax = ox + c * (px[k] - ox) - s * (py[k] - oy);
      float ay = oy + s * (px[k] - ox) + c * (py[k] - oy);
      if (ax < x0) x0 = ax;
      if (ax > x1) x1 = ax;
      if (ay < y0) y0 = ay;
      if (ay > y1) y1 = ay;
    }
    x0 -= 1.0f; x1 += 1.0f;
    y0 -= 1.0f; y1 += 1.0f;
  }
  if (kind != 14 && kind != 15 && (kind == 17 || b[32] == 0.0f || b[35] > 0.5f)) {
    const float *cb = (kind == 6 && (b[23] > 0.0f || f[(size_t)run * MB_INST + 23] > 0.0f))
                          ? (f + (size_t)run * MB_INST)
                          : b;
    if (cb[16] > x0) x0 = cb[16];
    if (cb[17] > y0) y0 = cb[17];
    if (cb[18] < x1) x1 = cb[18];
    if (cb[19] < y1) y1 = cb[19];
    mb_inst_round_box(cb, &x0, &y0, &x1, &y1);
    if (cb[44] > 0.0f || cb[45] > 0.0f || cb[46] > 0.0f || cb[47] > 0.0f) {
      if (cb[40] - 1.0f > x0) x0 = cb[40] - 1.0f;
      if (cb[41] - 1.0f > y0) y0 = cb[41] - 1.0f;
      if (cb[42] + 1.0f < x1) x1 = cb[42] + 1.0f;
      if (cb[43] + 1.0f < y1) y1 = cb[43] + 1.0f;
    }
    if (x1 <= x0 || y1 <= y0) return 0;
  }
  return x1 > g[0] && x0 < g[2] && y1 > g[1] && y0 < g[3];
}

// What capture m of the run at start is of (under_now): every instance before start whose pixels (directly, or
// transitively through an earlier glass capture or adaptive ink sample) reach into the capture's rectangle, a lens's
// children with it, a blur layer's whole content with it, and the frame's shapes' pieces (from `pieces` on) where a
// shape is among them. 0 when a stream, a native view's hole or an offscreen layer is among them.
static const int *active_donor_of(void);
static int under_take(const float *f, int32_t start, int32_t count, int32_t pieces, const Grab *m, int pw, int ph) {
  float sc = (float)vscale;
  float dep[4] = {(float)m->px0 / sc, (float)m->py0 / sc, (float)(m->px0 + m->w) / sc,
                  (float)(m->py0 + m->h) / sc};
  const int *donor_of = active_donor_of();
  float seen_tids[32];
  int seen_n = 0;
  int converged = 0;
  for (int pass = 0; pass < 32; pass++) {
    int grew = 0;
    int fwd = (pass & 1) != 0;
    for (int32_t i = fwd ? 0 : start - 1; fwd ? (i < start) : (i >= 0); i += fwd ? 1 : -1) {
      const float *bi = f + (size_t)i * MB_INST;
      float tid = bi[20];
      int k = (int)(bi[5] + 0.5f);
      if (k == 8) {
        int32_t cn = (int32_t)(bi[12] + 0.5f);
        if (cn < 0) cn = 0;
        if (i + 1 + cn > start) cn = start - i - 1;
        if (reaches(f, i, i, dep)) {
          for (int32_t j = i + 1; j <= i + cn; j++) {
            const float *bj = f + (size_t)j * MB_INST;
            int kj = (int)(bj[5] + 0.5f);
            int jad = kj == 7 || ((kj == 10 || kj == 11 || kj == 18) && bj[23] > 0.0f);
            if (!jad) continue;
            float ex0, ey0, ex1, ey1;
            if (kj == 7 && bj[23] < 0.0f) {
              float cx, cy, hx, hy;
              mb_bare_text_boxf(bj, &cx, &cy, &hx, &hy);
              ex0 = cx - hx; ey0 = cy - hy; ex1 = cx + hx; ey1 = cy + hy;
            } else {
              float rad = bj[23] + 4.0f;
              ex0 = bj[21] - rad; ey0 = bj[22] - rad; ex1 = bj[21] + rad; ey1 = bj[22] + rad;
            }
            if (ex0 < dep[0]) { dep[0] = ex0; grew = 1; }
            if (ey0 < dep[1]) { dep[1] = ey0; grew = 1; }
            if (ex1 > dep[2]) { dep[2] = ex1; grew = 1; }
            if (ey1 > dep[3]) { dep[3] = ey1; grew = 1; }
          }
        }
        continue;
      }
      int is_glass = tid < 0.0f;
      int is_ad = k == 7 || ((k == 10 || k == 11 || k == 18) && bi[23] > 0.0f);
      if (!is_glass && !is_ad) continue;
      int32_t run = i;
      if (is_glass) {
        while (run > 0 && f[(size_t)(run - 1) * MB_INST + 20] == tid) run--;
      }
      if (!reaches(f, i, run, dep)) continue;
      if (is_glass) {
        int already = 0;
        for (int s = 0; s < seen_n; s++) {
          if (seen_tids[s] == tid) { already = 1; break; }
        }
        if (already) continue;
        if (seen_n >= 32) return 0;
        seen_tids[seen_n++] = tid;
        int32_t first_i = run;
        for (int32_t j = 0; j < run; j++) {
          if (f[(size_t)j * MB_INST + 20] == tid) { first_i = j; break; }
        }
        int32_t run_end = first_i + 1;
        while (run_end < count && f[(size_t)run_end * MB_INST + 20] == tid) {
          int ek = (int)(f[(size_t)run_end * MB_INST + 5] + 0.5f);
          if (ek == 8 || ek == 14 || ek == 15) break;
          run_end++;
        }
        Grab gm;
        if (grab_of_with_donors(&gm, f, first_i, run_end, count, pw, ph, donor_of)) {
          float ex0 = (float)gm.px0 / sc, ey0 = (float)gm.py0 / sc;
          float ex1 = (float)(gm.px0 + gm.w) / sc, ey1 = (float)(gm.py0 + gm.h) / sc;
          if (ex0 < dep[0]) { dep[0] = ex0; grew = 1; }
          if (ey0 < dep[1]) { dep[1] = ey0; grew = 1; }
          if (ex1 > dep[2]) { dep[2] = ex1; grew = 1; }
          if (ey1 > dep[3]) { dep[3] = ey1; grew = 1; }
        }
      } else if (k == 7 && bi[23] < 0.0f) {
        float cx, cy, hx, hy;
        mb_bare_text_boxf(bi, &cx, &cy, &hx, &hy);
        if (cx - hx < dep[0]) { dep[0] = cx - hx; grew = 1; }
        if (cy - hy < dep[1]) { dep[1] = cy - hy; grew = 1; }
        if (cx + hx > dep[2]) { dep[2] = cx + hx; grew = 1; }
        if (cy + hy > dep[3]) { dep[3] = cy + hy; grew = 1; }
      } else {
        float rad = bi[23] + 4.0f;
        float ex0 = bi[21] - rad, ey0 = bi[22] - rad;
        float ex1 = bi[21] + rad, ey1 = bi[22] + rad;
        if (ex0 < dep[0]) { dep[0] = ex0; grew = 1; }
        if (ey0 < dep[1]) { dep[1] = ey0; grew = 1; }
        if (ex1 > dep[2]) { dep[2] = ex1; grew = 1; }
        if (ey1 > dep[3]) { dep[3] = ey1; grew = 1; }
      }
    }
    if (!grew) { converged = 1; break; }
  }
  if (!converged) return 0;
  size_t most = ((size_t)start + (size_t)(count > pieces ? count - pieces : 0)) * MB_INST;
  if (most == 0) most = MB_INST;
  if (under_now_cap < most) {
    float *grown = (float *)realloc(under_now, most * sizeof(float));
    if (!grown) return 0;
    under_now = grown;
    under_now_cap = most;
  }
  float *o = under_now;
  int32_t picked = 0, run = 0;
  int has_shape = 0, has_img = 0;
  int in_blur = 0, blur_hit = 0;
  for (int32_t i = 0; i < start; i++) {
    const float *bi = f + (size_t)i * MB_INST;
    float tid = bi[20];
    if (i > 0 && tid != f[(size_t)(i - 1) * MB_INST + 20]) run = i;
    int k = (int)(bi[5] + 0.5f);
    // (a lens: its head and its children, drawn through it, taken together where any of them reaches)
    if (k == 8) {
      int32_t cn = (int32_t)(bi[12] + 0.5f);
      if (cn < 0) cn = 0;
      if (i + 1 + cn > start) cn = start - i - 1;
      int hit = blur_hit;
      for (int32_t j = i; !hit && j <= i + cn; j++) hit = reaches(f, j, j, dep);
      if (hit) {
        for (int32_t j = i; j <= i + cn; j++) {
          const float *bj = f + (size_t)j * MB_INST;
          int32_t jtid = (int32_t)bj[20];
          if (jtid > MB_LAYER_TEX) {
            if (!mb_layer_srv(jtid - MB_LAYER_TEX)) return 0;
          } else if (jtid > MB_STREAM_TEX) return 0;
          if (bj[20] > 0.0f) has_img = 1;
          memcpy(o, bj, MB_INST * sizeof(float));
          o += MB_INST;
          picked++;
        }
      }
      i += cn;
      run = i + 1;
      continue;
    }
    if (k == 14) {
      if (in_blur == 0) blur_hit = reaches(f, i, run, dep);
      in_blur++;
    }
    int hit = blur_hit || reaches(f, i, run, dep);
    if (k == 15 && in_blur > 0) {
      if (--in_blur == 0) blur_hit = 0;
    }
    if (!hit) continue;
    int32_t itid = (int32_t)tid;
    if (itid > MB_LAYER_TEX) {
      if (!mb_layer_srv(itid - MB_LAYER_TEX)) return 0;
    } else if (itid > MB_STREAM_TEX) return 0;
    if (tid > 0.0f) has_img = 1;
    memcpy(o, bi, MB_INST * sizeof(float));
    o += MB_INST;
    picked++;
  }
  (void)pieces;
  (void)has_shape;
  under_now_n = (size_t)(o - under_now);
  under_picked = picked;
  under_has_image = has_img;
  return 1;
}

// The slot whose blur is of what the capture now is (under_now), or -1.
static int slot_same(const Grab *m, const double key[7]) {
  int32_t atlas_gen = mb_atlas_gen_now();
  uint64_t image_free_seq = mb_image_free_generation();
  for (int i = 0; i < MB_GLASS_SLOTS; i++) {
    GlassSlot *s = &gslots[i];
    if (s->valid && s->bt.srv && s->under_n == under_now_n && s->picked == under_picked &&
        s->atlas_gen == atlas_gen && s->atlas_overwrite_seq == g_atlas_overwrite_seq &&
        s->has_image == under_has_image && (!under_has_image || s->image_free_seq == image_free_seq) &&
        memcmp(&s->grab, m, sizeof *m) == 0 && memcmp(s->key, key, sizeof s->key) == 0 &&
        (under_now_n == 0 || memcmp(s->under, under_now, under_now_n * sizeof(float)) == 0))
      return i;
  }
  return -1;
}

static size_t slots_total_bytes(void) {
  size_t total = 0;
  for (int i = 0; i < MB_GLASS_SLOTS; i++) total += level_bytes(&gslots[i].bt);
  return total;
}

// Donors (pure progressive frosted glass, a scroll edge's): bare adaptive words drawn after a liquid capsule whose own
// capture they would otherwise widen to their whole box (grab_of_with_donors) take what is behind them from the capture
// of a donor drawn before that capsule, wholly unoccluded since, whose visible box holds both their rect and the box
// they sample (compute_donor_plan, once a frame: donor_of[i] the donor's capture id, 0 none); its slot kept pinned while
// they draw (donor_slot_mask) so captures after it do not take it.
#define MB_MAX_DONORS 16

struct WinDonorCand {
  int32_t idx;
  int tid;
  float vx0, vy0, vx1, vy1;
};

struct WinDonorLive {
  int tid;
  int slot_idx;
  ID3D11ShaderResourceView *srv;
  float map[4];
  float uvc[4];
};

static int *donor_of_buf;
static size_t donor_of_cap;
static int donor_elig_tids[MB_MAX_DONORS];
static int donor_elig_n;
static int donor_delegated_count;
static int donor_plan_ready;
static int donor_plan_ok;
static int donor_occ_scans;
static uint32_t donor_slot_mask;
static int last_captured_slot = -1;

static const int *active_donor_of(void) {
  return (donor_plan_ok && donor_delegated_count > 0) ? donor_of_buf : NULL;
}

static int is_donor_elig_tid(int tid) {
  for (int i = 0; i < donor_elig_n; i++) {
    if (donor_elig_tids[i] == tid) return 1;
  }
  return 0;
}

static int compute_donor_plan(const float *f, int32_t count, float vp_w, float vp_h, float sc) {
  donor_plan_ok = 0;
  donor_elig_n = 0;
  donor_delegated_count = 0;
  donor_occ_scans = 0;
  if (count <= 0 || !f) return 0;
  if ((size_t)count > donor_of_cap) {
    int *nb = (int *)realloc(donor_of_buf, (size_t)count * sizeof(int));
    if (!nb) return 0;
    donor_of_buf = nb;
    donor_of_cap = (size_t)count;
  }
  if (!donor_of_buf) return 0;
  memset(donor_of_buf, 0, (size_t)count * sizeof(int));
  // Cap at 256 distinct negative tids; >256 safely falls back to no delegation (unlike Web's unbounded Map).
  int neg_tids[256];
  int neg_cnts[256];
  int neg_n = 0;
  int neg_overflow = 0;
  for (int32_t k = 0; k < count; ) {
    const float *pk = f + (size_t)k * MB_INST;
    int kk = (int)(pk[5] + 0.5f);
    if (kk == 8) {
      int32_t cn = (int32_t)(pk[12] + 0.5f);
      if (cn < 0) cn = 0;
      if (k + 1 + cn > count) cn = count - k - 1;
      k += 1 + cn;
      continue;
    }
    int t = (int)pk[20];
    if (t < 0) {
      int found = 0;
      for (int u = 0; u < neg_n; u++) {
        if (neg_tids[u] == t) {
          neg_cnts[u]++;
          found = 1;
          break;
        }
      }
      if (!found) {
        if (neg_n < 256) {
          neg_tids[neg_n] = t;
          neg_cnts[neg_n] = 1;
          neg_n++;
        } else {
          neg_overflow = 1;
          break;
        }
      }
    }
    k++;
  }
  if (neg_overflow) return 0;
  WinDonorCand elig[MB_MAX_DONORS];
  int n_elig = 0;
  // Cache exact occlusion results per (donor idx, glass start, occ_sr): bare adaptive text glyphs share one box.
  struct DonorOccEntry {
    int32_t d_idx;
    int32_t glass_start;
    float occ_sr[4];
    int occluded;
  };
  DonorOccEntry occ_cache[16];
  int occ_cache_n = 0, occ_cache_next = 0;
  int32_t cur_glass_start = -1;
  int cur_glass_kind = 0, cur_glass_tid = 0;
  float cur_glass_margin = 0.0f;
  float pad = 1.0f / (sc > 0.0f ? sc : 1.0f);
  for (int32_t i = 0; i < count; ) {
    const float *p = f + (size_t)i * MB_INST;
    int kind = (int)(p[5] + 0.5f);
    if (kind == 8) {
      int32_t child_n = (int32_t)(p[12] + 0.5f);
      if (child_n < 0) child_n = 0;
      if (i + 1 + child_n > count) child_n = count - i - 1;
      i += 1 + child_n;
      continue;
    }
    int tid = (int)p[20];
    if (tid < 0 && kind == 5 && p[22] < -0.5f && n_elig < MB_MAX_DONORS &&
        p[11] <= 0.001f && p[15] >= 0.999f && fabsf(p[6] - 1.0f) <= 0.001f &&
        p[12] == 0.0f && p[13] == 0.0f && p[14] == 0.0f && p[32] == 0.0f &&
        p[24] == 0.0f && p[25] == 0.0f && p[26] == 0.0f && p[27] == 0.0f &&
        p[44] == 0.0f && p[45] == 0.0f && p[46] == 0.0f && p[47] == 0.0f &&
        p[4] == 0.0f && p[36] == 0.0f && p[37] == 0.0f && p[38] == 0.0f && p[39] == 0.0f) {
      float vx0 = fmaxf(p[0], p[16]), vy0 = fmaxf(p[1], p[17]);
      float vx1 = fminf(p[0] + p[2], p[18]), vy1 = fminf(p[1] + p[3], p[19]);
      if (vx1 > vx0 && vy1 > vy0) {
        int occ = 0;
        for (int u = 0; u < neg_n; u++) {
          if (neg_tids[u] == tid) { occ = neg_cnts[u]; break; }
        }
        if (occ == 1) {
          elig[n_elig].idx = i;
          elig[n_elig].tid = tid;
          elig[n_elig].vx0 = vx0;
          elig[n_elig].vy0 = vy0;
          elig[n_elig].vx1 = vx1;
          elig[n_elig].vy1 = vy1;
          donor_elig_tids[n_elig] = tid;
          n_elig++;
        }
      }
    }
    if ((kind == 5 || kind == 6) && tid < 0) {
      float g_margin = 0.0f;
      if (kind == 6) {
        float raw_blur = p[7] < 0.0f ? 0.0f : fabsf(p[7]);
        int is_clear_liq = (p[7] >= -0.001f && p[7] <= 0.1f && p[11] < 0.12f);
        float blur = (is_clear_liq && p[11] > 0.01f && raw_blur < 0.1f) ? 1.2f : raw_blur;
        float clear_rs = (fabsf(p[7]) < 0.01f && p[11] > 0.005f && p[11] < 0.31f) ? 2.20f : 1.0f;
        g_margin = 3.0f * blur + p[21] * clear_rs * (1.0f + fabsf(p[22])) + fmaxf(p[23], 0.0f) + 2.0f;
      }
      if (tid != cur_glass_tid) {
        cur_glass_start = i;
        cur_glass_kind = kind;
        cur_glass_tid = tid;
        cur_glass_margin = g_margin;
      } else if (kind == 6 && g_margin > cur_glass_margin) {
        cur_glass_margin = g_margin;
      }
    } else if ((kind == 2 || kind == 7 || kind == 10 || kind == 11 || kind == 18) && p[23] < 0.0f && p[32] == 0.0f &&
               cur_glass_kind == 6 && n_elig > 0) {
      float dr[4] = {fmaxf(p[0], 0.0f), fmaxf(p[1], 0.0f),
                     fminf(p[0] + p[2], vp_w), fminf(p[1] + p[3], vp_h)};
      if (dr[2] > dr[0] && dr[3] > dr[1]) {
        float cx, cy, hx, hy;
        if (kind == 2 || kind == 7) {
          mb_bare_text_boxf(p, &cx, &cy, &hx, &hy);
        } else if (kind == 10) {
          cx = p[0] + p[2] * 0.5f; cy = p[1] + p[3] * 0.5f;
          hx = hy = fmaxf(-p[23] * 0.5f, 1.0f);
        } else {
          cx = p[0] + p[2] * 0.5f + p[6]; cy = p[1] + p[3] * 0.5f + p[7];
          hx = hy = fmaxf(-p[23] * 0.5f, 1.0f);
        }
        float sr[4] = {fmaxf(cx - 0.76f * hx - pad, 0.0f), fmaxf(cy - 0.60f * hy - pad, 0.0f),
                       fminf(cx + 0.76f * hx + pad, vp_w), fminf(cy + 0.60f * hy + pad, vp_h)};
        if (sr[2] > sr[0] && sr[3] > sr[1]) {
          float req[4] = {fminf(dr[0], sr[0]), fminf(dr[1], sr[1]),
                          fmaxf(dr[2], sr[2]), fmaxf(dr[3], sr[3])};
          float occ_sr[4] = {sr[0] - cur_glass_margin, sr[1] - cur_glass_margin,
                             sr[2] + cur_glass_margin, sr[3] + cur_glass_margin};
          for (int di = n_elig - 1; di >= 0; di--) {
            const WinDonorCand *d = &elig[di];
            if (d->idx >= cur_glass_start) continue;
            if (d->vx0 <= req[0] && d->vy0 <= req[1] && d->vx1 >= req[2] && d->vy1 >= req[3]) {
              int occluded = 0;
              int occ_hit = 0;
              for (int ci = 0; ci < occ_cache_n; ci++) {
                if (occ_cache[ci].d_idx == d->idx && occ_cache[ci].glass_start == cur_glass_start &&
                    occ_cache[ci].occ_sr[0] == occ_sr[0] && occ_cache[ci].occ_sr[1] == occ_sr[1] &&
                    occ_cache[ci].occ_sr[2] == occ_sr[2] && occ_cache[ci].occ_sr[3] == occ_sr[3]) {
                  occluded = occ_cache[ci].occluded;
                  occ_hit = 1;
                  break;
                }
              }
              if (!occ_hit) {
                donor_occ_scans++;
                int32_t run_j = d->idx + 1;
                float prev_tid_j = 0.0f;
                int has_prev_tid = 0;
                for (int32_t j = d->idx + 1; j < cur_glass_start; ) {
                  const float *bj = f + (size_t)j * MB_INST;
                  int kj = (int)(bj[5] + 0.5f);
                  if (kj == 12) { has_prev_tid = 0; j++; continue; }
                  if (kj == 8) {
                    int32_t cn = (int32_t)(bj[12] + 0.5f);
                    if (cn < 0) cn = 0;
                    if (j + 1 + cn > count) cn = count - j - 1;
                    if (bj[32] != 0.0f) { occluded = 1; break; }
                    float lm = fmaxf(bj[7], 0.0f) * 3.0f + fmaxf(bj[14], 0.0f) + 4.0f;
                    float lx0 = bj[0], ly0 = bj[1], lx1 = bj[0] + bj[2], ly1 = bj[1] + bj[3];
                    for (int32_t ci = j + 1; ci < j + 1 + cn; ci++) {
                      const float *cb = f + (size_t)ci * MB_INST;
                      int ck = (int)(cb[5] + 0.5f);
                      if (ck == 12 || cb[2] <= 0.0f || cb[3] <= 0.0f) continue;
                      if (cb[0] < lx0) lx0 = cb[0];
                      if (cb[1] < ly0) ly0 = cb[1];
                      if (cb[0] + cb[2] > lx1) lx1 = cb[0] + cb[2];
                      if (cb[1] + cb[3] > ly1) ly1 = cb[1] + cb[3];
                    }
                    if (lx1 + lm > occ_sr[0] && lx0 - lm < occ_sr[2] && ly1 + lm > occ_sr[1] && ly0 - lm < occ_sr[3]) {
                      occluded = 1;
                      break;
                    }
                    has_prev_tid = 0;
                    j += 1 + cn;
                    continue;
                  }
                  if (kj == 9) {
                    if (reaches(f, j, j, occ_sr)) { occluded = 1; break; }
                    has_prev_tid = 0;
                    j++;
                    continue;
                  }
                  float tid_j = bj[20];
                  if (tid_j < 0.0f) {
                    if (!has_prev_tid || tid_j != prev_tid_j) {
                      run_j = j;
                      prev_tid_j = tid_j;
                      has_prev_tid = 1;
                    }
                  } else {
                    run_j = j;
                    has_prev_tid = 0;
                  }
                  if (reaches(f, j, run_j, occ_sr)) { occluded = 1; break; }
                  j++;
                }
                occ_cache[occ_cache_next].d_idx = d->idx;
                occ_cache[occ_cache_next].glass_start = cur_glass_start;
                memcpy(occ_cache[occ_cache_next].occ_sr, occ_sr, sizeof occ_sr);
                occ_cache[occ_cache_next].occluded = occluded;
                occ_cache_next = (occ_cache_next + 1) & 15;
                if (occ_cache_n < 16) occ_cache_n++;
              }
              if (!occluded) {
                donor_of_buf[i] = d->tid;
                donor_delegated_count++;
              }
              break;
            }
          }
        }
      }
    }
    i++;
  }
  donor_elig_n = n_elig;
  donor_plan_ok = 1;
  return donor_delegated_count;
}


// Slots' textures let go of, the least lately shown first (invalid ones before them), until all of them together are
// under MB_GLASS_CACHE_MAX_BYTES: never `keep_idx`, nor one shown in the frame being drawn.
static void slots_evict_budget(int keep_idx) {
  while (slots_total_bytes() > MB_GLASS_CACHE_MAX_BYTES) {
    int victim = -1;
    for (int j = 0; j < MB_GLASS_SLOTS; j++) {
      if (j == keep_idx || !gslots[j].bt.t) continue;
      if ((damage_pins.mask | donor_slot_mask) & (1u << j)) continue;
      if (gslots[j].used > gslots_frame_clock) continue;
      if (victim < 0 || (!gslots[j].valid && gslots[victim].valid) ||
          (gslots[j].valid == gslots[victim].valid && gslots[j].used < gslots[victim].used)) {
        victim = j;
      }
    }
    if (victim < 0) break;
    level_release(&gslots[victim].bt);
    gslots[victim].valid = 0;
    gslots[victim].tid = 0;
  }
}

// The blur just made (in level *Lp, blur_grab) kept in the slot least lately shown (not one shown in the frame being
// drawn, unless all are): by swapping textures with the level (no copy) when the level is close to the blur's size, or
// by copying only the blur's top left (where blur_grab leaves it) into a texture of the slot's own, 64-px aligned, when
// the level is much larger. Either way show_blur reads the same texels through the slot's texture. Not yet said to be
// of anything (valid). -1 when no texture could be had for it.
static int slot_fill(const Grab *m, level *Lp, int tid) {
  int gw = m->lw_sk > 0 ? m->lw_sk : 1;
  int gh = m->lh_sk > 0 ? m->lh_sk : 1;
  int Lw = Lp->w, Lh = Lp->h;
  DXGI_FORMAT fmt = level_format(Lp);
  int bw = (gw + 63) & ~63;
  int bh = (gh + 63) & ~63;
  if (bw > Lw) bw = Lw;
  if (bh > Lh) bh = Lh;
  if (bw < 1) bw = 1;
  if (bh < 1) bh = 1;
  size_t L_area = (size_t)Lw * (size_t)Lh;
  size_t b_area = (size_t)bw * (size_t)bh;
  int full_size = (bw >= Lw && bh >= Lh);
  int use_swap = full_size || (L_area <= 2 * b_area && level_bytes(Lp) <= MB_GLASS_CACHE_MAX_BYTES);
  int t0 = -1, t1 = -1, t2 = -1, t3 = -1, t4 = -1, fallback = -1;
  int t_same = -1, t_same_any = -1, same_tid_cnt = 0;
  for (int j = 0; j < MB_GLASS_SLOTS; j++) {
    const level *bt = &gslots[j].bt;
    int has_bt = bt->t != NULL;
    if (tid != 0 && gslots[j].valid && has_bt && gslots[j].tid == tid) same_tid_cnt++;
    // (a donor's slot, the words it serves still to draw this pass: kept)
    if ((damage_pins.mask | donor_slot_mask) & (1u << j)) continue;
    if (fallback < 0 || gslots[j].used < gslots[fallback].used) fallback = j;
    if (gslots[j].used > gslots_frame_clock) continue;
    int reuse_tex = 0;
    if (has_bt && level_format(bt) == fmt) {
      reuse_tex = use_swap ? (bt->w == Lw && bt->h == Lh)
                           : (bt->w >= gw && bt->h >= gh && (size_t)bt->w * (size_t)bt->h <= 2 * b_area);
    }
    if (!gslots[j].valid) {
      if (reuse_tex) {
        if (t0 < 0) t0 = j;
      } else if (!has_bt) {
        if (t1 < 0) t1 = j;
      } else {
        if (t3 < 0) t3 = j;
      }
    } else {
      if (reuse_tex) {
        if (t2 < 0 || gslots[j].used < gslots[t2].used) t2 = j;
        if (tid != 0 && gslots[j].tid == tid && (t_same < 0 || gslots[j].used < gslots[t_same].used)) t_same = j;
      }
      if (tid != 0 && gslots[j].tid == tid && (t_same_any < 0 || gslots[j].used < gslots[t_same_any].used)) t_same_any = j;
    }
    if (t4 < 0 || gslots[j].used < gslots[t4].used) t4 = j;
  }
  size_t alloc_bytes = use_swap ? level_bytes(Lp) : (size_t)bw * (size_t)bh * 4u;
  int over_budget = slots_total_bytes() + alloc_bytes > MB_GLASS_CACHE_MAX_BYTES;
  int i = t0 >= 0 ? t0
        : (same_tid_cnt >= 3 && t_same >= 0) ? t_same
        : (over_budget && t2 >= 0) ? t2
        : (same_tid_cnt >= 3 && t_same_any >= 0) ? t_same_any
        : t1 >= 0 ? t1
        : t2 >= 0 ? t2
        : t3 >= 0 ? t3
        : t4 >= 0 ? t4
        : fallback;
  GlassSlot *s = &gslots[i];
  s->valid = 0;
  s->tid = 0;
  if (use_swap) {
    if (s->bt.t && s->bt.w == Lw && s->bt.h == Lh && level_format(&s->bt) == fmt) {
      level old = s->bt;
      s->bt = *Lp;
      *Lp = old;
    } else {
      level fresh = level_tex(fmt, Lw, Lh);
      if (!fresh.t) return -1;
      level_release(&s->bt);
      s->bt = *Lp;
      *Lp = fresh;
    }
  } else {
    if (!(s->bt.t && level_format(&s->bt) == fmt && s->bt.w >= gw && s->bt.h >= gh &&
          (size_t)s->bt.w * (size_t)s->bt.h <= 2 * b_area)) {
      level fresh = level_tex(fmt, bw, bh);
      if (!fresh.t) return -1;
      level_release(&s->bt);
      s->bt = fresh;
    }
    D3D11_BOX box = {0, 0, 0, (UINT)gw, (UINT)gh, 1};
    ctx->CopySubresourceRegion(s->bt.t, 0, 0, 0, 0, Lp->t, 0, &box);
  }
  s->tid = tid;
  slots_evict_budget(i);
  return i;
}

static void slot_show(const Grab *m, int i) {
  gslots[i].used = ++gslots_clock;
  show_blur(m, &gslots[i].bt);
}

static void slot_keep(int i, const Grab *m, const double key[7]) {
  GlassSlot *s = &gslots[i];
  if (s->under_cap < under_now_n) {
    float *grown = (float *)realloc(s->under, under_now_n * sizeof(float));
    if (!grown) return;
    s->under = grown;
    s->under_cap = under_now_n;
  }
  if (under_now_n) memcpy(s->under, under_now, under_now_n * sizeof(float));
  s->under_n = under_now_n;
  s->picked = under_picked;
  s->grab = *m;
  memcpy(s->key, key, sizeof s->key);
  s->atlas_gen = mb_atlas_gen_now();
  s->atlas_overwrite_seq = g_atlas_overwrite_seq;
  s->image_free_seq = mb_image_free_generation();
  s->has_image = under_has_image;
  s->valid = 1;
}

// what the run [start, end) of glass sees, from target (pw × ph) into gsrv and gu, frosted glass of the same capture
// further on (glass.pion shares_capture) too; 0 when none of it shows. `own_target`: target is the frame's (not a blur
// layer's), so its blur may be kept in a slot and shown again (`pieces`: where the frame's shapes' pieces start, `bg`
// and `clear` its ground).
static int capture(ID3D11RenderTargetView *target, int pw, int ph, const float *f, int32_t start, int32_t end,
                   int32_t count, int own_target, int32_t pieces, const float *bg, int clear, const int *donor_of, int first_stream) {
  Grab m;
  last_captured_slot = -1;
  int shows = grab_of_with_donors(&m, f, start, end, count, pw, ph, donor_of);
  glass_gu(&m);
  if (!shows) return 0;
  // (a capture outside the part drawn: neither copied nor drawn. One that meets it is in it whole: @damage)
  if (cut_on && (m.px0 + m.w <= cut.left || cut.right <= m.px0 || m.py0 + m.h <= cut.top || cut.bottom <= m.py0))
    return 0;
  double key[7] = {(double)pw, (double)ph, vscale, (double)bg[0], (double)bg[1], (double)bg[2], (double)clear};
  // During interactive live resize of this window, (pw, ph) changes every frame so glass cache slots never hit;
  // skip under_take CPU scans and slot_fill CreateTexture2D/eviction churn until resize settles.
  int slot = own_target ? mb_damage_slot(&damage_pins, start) : -1;
  int known = slot < 0 && !rw_is_resizing(rw) && own_target && under_take(f, start, count, pieces, &m, pw, ph);
  if (known) slot = slot_same(&m, key);
  int tid = (int)f[start * MB_INST + 20];
  int reblurred = slot < 0;
  if (slot >= 0) {
    if (tid != 0) gslots[slot].tid = tid;
    slot_show(&m, slot);
  } else {
    level *L = blur_grab(target, &m, pw, ph, f, first_stream, start);
    if (!L) return 0;
    // (an image drawn under it that had no texture yet: it comes under the same instances, so this blur is not kept
    // to be shown again as theirs; nor one that cannot be known again, shown from its level as it is)
    slot = known && !encode_missing ? slot_fill(&m, L, tid) : -1;
    if (slot >= 0) {
      slot_keep(slot, &m, key);
      slot_show(&m, slot);
    } else {
      show_blur(&m, L);
    }
  }
  WinAdPend ad_pend[MB_ADAPTIVE_MAX];
  float ad_wide_blur = (m.dual && m.prog) ? (m.dual_wsp > 0.0f ? m.dual_wsp : 14.0f) : 0.0f;
  int ad_n_upd = ad_collect_and_match(rw, f, start, count, ad_backdrop_changed, encode_missing, ad_wide_blur, ad_cur_dt,
                                      rw ? rw->ad_frame_serial : 0, ad_pend);
  if (ad_n_upd > 0) ad_run_updates(rw, ad_pend, ad_n_upd, ad_cur_dt);
  // (the bare words after it whose state is not yet eased this frame, through what it sees: own_target's only)
  if (own_target)
    veil_run_updates(rw, f, start, end, count, reblurred, ad_cur_dt, rw ? rw->ad_frame_serial : 0, donor_of);
  last_captured_slot = own_target ? slot : -1;
  ad_fill_gu(rw);
  return 1;
}

// counters of the last encode_rects (and of segs uploads), read by the tests
static int encode_inst_submitted;
static int encode_lens_drawn;

// the main pipeline's state, at the start and after the passes
static void main_state(ID3D11RenderTargetView *target, int pw, int ph) {
  D3D11_VIEWPORT vp = {0, 0, (float)pw, (float)ph, 0, 1};
  UINT stride = MB_INST * sizeof(float), off = 0;
  ctx->OMSetRenderTargets(1, &target, NULL);
  ctx->RSSetViewports(1, &vp);
  ctx->RSSetState(cut_on ? raster_cut : raster);
  if (cut_on) ctx->RSSetScissorRects(1, &cut);
  ctx->IASetInputLayout(layout);
  ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
  ctx->IASetVertexBuffers(0, 1, &vbuf, &stride, &off);
  ctx->UpdateSubresource(gbuf, 0, NULL, &gu, 0, 0);
  ID3D11Buffer *cbs[2] = {ubuf, gbuf};
  ctx->VSSetShader(vs, NULL, 0);
  ctx->VSSetConstantBuffers(0, 2, cbs);
  ctx->PSSetShader(ps, NULL, 0);
  ctx->PSSetConstantBuffers(0, 2, cbs);
  ctx->PSSetShaderResources(0, 1, &atlas_srv);
  ID3D11ShaderResourceView *bd_srv = gsrv ? gsrv : stand_srv;
  ctx->VSSetShaderResources(2, 1, &bd_srv);
  ctx->PSSetShaderResources(2, 1, &bd_srv);
  ID3D11ShaderResourceView *ad_srv = (rw && rw->ad_tex[rw->ad_cur].srv) ? rw->ad_tex[rw->ad_cur].srv : stand_srv;
  ctx->VSSetShaderResources(5, 1, &ad_srv);
  ctx->PSSetShaderResources(5, 1, &ad_srv);
  ID3D11ShaderResourceView *veil_srv =
      (rw && rw->veil_tex[rw->veil_cur].srv) ? rw->veil_tex[rw->veil_cur].srv : stand_srv;
  ctx->VSSetShaderResources(6, 1, &veil_srv);
  ctx->PSSetShaderResources(6, 1, &veil_srv);
  ctx->VSSetSamplers(0, 1, &sampler);
  ctx->PSSetSamplers(0, 1, &sampler);
  ctx->OMSetBlendState(blend, NULL, 0xffffffff);
}

// Instances start to end drawn by `run`, each that pays for it in strips (bands.h), the rest as they come.
static void draw_banded(const float *f, int32_t start, int32_t end, int32_t count, int pw, int ph,
                        ID3D11PixelShader *run) {
  MBStrip to = cut_on ? mb_strip((int)cut.left, (int)cut.top, (int)cut.right, (int)cut.bottom) : mb_strip(0, 0, pw, ph);
  MBStrip st[MB_STRIPS];
  int32_t s = start;
  for (int32_t i = start; i < end; i++) {
    if (!mb_band_kind(f, i)) continue;
    int n = mb_bands(f, i, count, (float)vscale, to, st);
    if (n < 0) continue;
    if (i > s) ctx->DrawInstanced(6, (UINT)(i - s), 0, (UINT)s);
    ctx->RSSetState(raster_cut);
    for (int k = 0; k < n; k++) {
      if (k == 0 || st[k].flat != st[k - 1].flat) ctx->PSSetShader(st[k].flat ? ps_flat : run, NULL, 0);
      D3D11_RECT r = {st[k].x0, st[k].y0, st[k].x1, st[k].y1};
      ctx->RSSetScissorRects(1, &r);
      ctx->DrawInstanced(6, 1, 0, (UINT)i);
    }
    if (n > 0 && st[n - 1].flat) ctx->PSSetShader(run, NULL, 0);
    if (cut_on) ctx->RSSetScissorRects(1, &cut);
    else ctx->RSSetState(raster);
    s = i + 1;
  }
  if (end > s) ctx->DrawInstanced(6, (UINT)(end - s), 0, (UINT)s);
}

// Whether non-glass instance `b` can reach any pixel of the top-down pixel rect [rx0, ry0, rx1, ry1) of the target:
// its quad as the vertex shader grows it, cut to its clip (and outer clip) with a pixel of slack for rounded clips'
// edges and two for rasterization, or turned (rotation fields 32-35): always. Conservative: a false 1 only draws in vain.
#define MB_CULL_SPLIT_GAP 16
static int inst_in_px_rect(const float *b, float sx, float sy, int rx0, int ry0, int rx1, int ry1) {
  int kind = (int)(b[5] + 0.5f);
  if (kind == 12) return 0;
  // (a square clip turned inside out cuts all of it, on every host, before any edge is given room below)
  if (b[18] < b[16] || b[19] < b[17]) return 0;
  if (kind != 17 && b[32] != 0.0f) return 1;
  int tail_05 = (kind == 0 || kind == 5) && b[21] == 0.0f && b[22] == 0.0f && b[23] < -0.5f;
  float grow = kind == 2 ? (fabsf(b[7]) * 3.0f + (b[20] <= -2.5f ? 14.0f : 2.0f))
             : (kind == 6 && b[23] <= 0.0f) ? ((b[23] <= -2.5f) ? 14.0f : ((b[23] < -0.5f) ? 9.0f : 2.0f))
             : tail_05 ? ((b[23] <= -2.5f) ? 14.0f : 9.0f)
             : ((kind == 0 || kind == 4 || kind == 5 || kind == 8 || kind == 9 || kind == 16) ? 1.0f : 0.0f);
  float x0 = fminf(b[0], b[0] + b[2]) - grow;
  float x1 = fmaxf(b[0], b[0] + b[2]) + grow;
  float y0 = fminf(b[1], b[1] + b[3]) - grow;
  float y1 = fmaxf(b[1], b[1] + b[3]) + grow;
  if (b[16] > x0) x0 = b[16];
  if (b[17] > y0) y0 = b[17];
  if (b[18] < x1) x1 = b[18];
  if (b[19] < y1) y1 = b[19];
  // (a rounded clip's covered edge reaches half a pixel past it, and a 128th more quantized, mb_qpx: a point or more)
  const float rpad = fmaxf(1.0f, 0.5f / fmaxf(fminf(sx, sy), 1e-6f) + 1.0f / (64.0f * fmaxf(fminf(sx, sy), 1e-6f)));
  mb_inst_round_box_pad(b, &x0, &y0, &x1, &y1, rpad);
  if (b[44] > 0.0f || b[45] > 0.0f || b[46] > 0.0f || b[47] > 0.0f) {
    float ox0 = b[40] - rpad, oy0 = b[41] - rpad, ox1 = b[42] + rpad, oy1 = b[43] + rpad;
    if (ox0 > x0) x0 = ox0;
    if (oy0 > y0) y0 = oy0;
    if (ox1 < x1) x1 = ox1;
    if (oy1 < y1) y1 = oy1;
  }
  // (a clip's edge drawn quantized to a 64th of a pixel, mb_qpx: up to a 128th past where it is in points)
  if (x1 + 1.0f / (64.0f * sx) <= x0 || y1 + 1.0f / (64.0f * sy) <= y0) return 0;
  float px0 = x0 * sx - 2.0f, py0 = y0 * sy - 2.0f;
  float px1 = x1 * sx + 2.0f, py1 = y1 * sy + 2.0f;
  return px1 > (float)rx0 && px0 < (float)rx1 && py1 > (float)ry0 && py0 < (float)ry1;
}

// `parts` (n_parts > 0): only those parts of the target drawn again, over what it holds (the frame's ground first:
// the instance after the frame's in the vertex buffer, submit's), one after another with one segs upload for all of
// them, and the runs of instances that cannot reach the part being drawn (the scissor, `cut`) left out on the CPU
// (inst_in_px_rect, a lens by its head); NULL (or n_parts < 0): all of it, cleared to the ground.
static void encode_rects(ID3D11RenderTargetView *target, int pw, int ph, int32_t count, const float *bg,
                         const float *f, const D3D11_RECT *parts = NULL, int n_parts = -1, int transparent = -1) {
  int is_partial = parts != NULL && n_parts > 0;
  if (parts != NULL && n_parts == 0) return;
  int clear_win = transparent < 0 ? rw->clear : transparent;
  float clear[4] = {clear_win ? 0.0f : bg[0], clear_win ? 0.0f : bg[1], clear_win ? 0.0f : bg[2],
                    clear_win ? 0.0f : 1.0f};
  encode_missing = 0;
  encode_inst_submitted = 0;
  encode_lens_drawn = 0;
  // (the glyphs queued for the atlas put in before anything draws from it)
  atlas_flush();
  // (the slots shown before this frame: those shown in it kept from slot_fill and slots_evict_budget till it is done)
  gslots_frame_clock = gslots_clock;
  // where the pieces of the frame's shapes start (the instances of kind 12 after every one drawn)
  int32_t pieces = count;
  while (pieces > 0 && (int)(f[(size_t)(pieces - 1) * MB_INST + 5] + 0.5f) == 12) pieces--;
  // (the frame's donors, worked out once a frame: submit's, else now)
  if (!donor_plan_ready) {
    compute_donor_plan(f, count, (float)(vw > 0 ? vw : (double)pw / (vscale > 0.0 ? vscale : 1.0)),
                       (float)(vh > 0 ? vh : (double)ph / (vscale > 0.0 ? vscale : 1.0)), (float)vscale);
  }
  const int *donor_of = active_donor_of();
  ctx->OMSetRenderTargets(1, &target, NULL);
  int overalloc_rtv = (!is_partial && rw != NULL && target == rtv && chain_overallocated(rw));
  if (!is_partial) {
    cut_on = 0;
    if (overalloc_rtv) {
      static const float zero[4] = {0.0f, 0.0f, 0.0f, 0.0f};
      ctx->ClearRenderTargetView(target, zero);
    } else {
      ctx->ClearRenderTargetView(target, clear);
    }
    if (count <= 0 && (!overalloc_rtv || clear_win)) return;
  }
  struct { float vp[2]; float scale; float inv_atlas; float origin[2]; float pad2[2]; float blur_layer, pad[3]; } u = {
    {(float)vw, (float)vh}, (float)vscale, 1.0f / (float)atlas_side, {0, 0}, {(float)atlas_side, text_tuning}, 0.0f, {0}};
  ctx->UpdateSubresource(ubuf, 0, NULL, &u, 0, 0);
  if (count <= 0) {
    // over-allocated opaque swap chain with empty instance list: fill [0..pw, 0..ph] with ground, leave margin transparent
    memset(&gu, 0, sizeof gu);
    gsrv = NULL;
    main_state(target, pw, ph);
    ctx->OMSetBlendState(NULL, NULL, 0xffffffff);
    ctx->DrawInstanced(6, 1, 0, 0);
    ctx->OMSetBlendState(blend, NULL, 0xffffffff);
    return;
  }
  // (atlas-sampled shapes: no trailing kind 12 segment upload)
  // (logical points to the target's pixels, as the vertex shader maps them: u.vp over pw × ph)
  float sx = vw > 0.0 ? (float)pw / (float)vw : (float)vscale;
  float sy = vh > 0.0 ? (float)ph / (float)vh : (float)vscale;
  struct BlurLayer {
    int px0, py0, w, h, active;
    float sigma;
    ID3D11RenderTargetView *prev_rtv;
    int prev_cut_on;
    D3D11_RECT prev_cut;
  };
  int pass_n = is_partial ? n_parts : 1;
  int missing_before = 0;  // (each part sees only its own missing pictures, as when drawn one encode at a time)
  for (int ri = 0; ri < pass_n; ri++) {
    missing_before |= encode_missing;
    encode_missing = 0;
    cut_on = is_partial;
    if (is_partial) cut = parts[ri];
    memset(&gu, 0, sizeof gu);
    if (rw) rw->ad_cur_mask = 0;
    ad_fill_gu(rw);
    gsrv = NULL;
    main_state(target, pw, ph);
    if (is_partial || (overalloc_rtv && !clear_win)) {
      ctx->OMSetBlendState(NULL, NULL, 0xffffffff);
      ctx->DrawInstanced(6, 1, 0, (UINT)count);
      ctx->OMSetBlendState(blend, NULL, 0xffffffff);
    }
    // one draw per run of instances showing the same image (slot 20; 0: none, the atlas stands in) of one kind (its
    // pixel shader: kind_ps), or sharing one capture of glass (negative)
    BlurLayer bstack[MB_BLUR_LAYERS];
    int bdepth = 0, bover = 0;
    ID3D11RenderTargetView *cur_rtv = target;
    int32_t start = 0;
    if (!clear_win) {
      float cw = (float)vw, ch = (float)vh;
      while (start < pieces && is_redundant_clear_rect(f, start, cw, ch, bg[0], bg[1], bg[2])) start++;
    }
    int bound = 0, shows = 0;
    int first_backdrop_stream = -1;
    WinDonorLive donors[MB_MAX_DONORS];
    int n_donors = 0;
    donor_slot_mask = 0;
    while (start < count) {
      int tid = (int)f[start * MB_INST + 20];
      int kind0 = (int)(f[start * MB_INST + 5] + 0.5f);
      if (mb_glass_binding_boundary(kind0)) bound = 0;
      if (kind0 == 14 || kind0 == 15) first_backdrop_stream = -1;
      if (kind0 == 14) {
        if (bdepth >= MB_BLUR_LAYERS) {
          bover++;
          start++;
          continue;
        }
        const float *a = f + (size_t)start * MB_INST;
        float sc = (float)vscale;
        float sigma = fabsf(a[7]);
        int passthrough = (sigma <= 0.0f && a[6] > 0.5f);
        float margin = sigma > 0.0f ? ceilf(3.0f * sigma) + 2.0f : 0.0f;
        float x0 = a[0] * sc, y0 = a[1] * sc, mp = margin * sc;
        float wm = (a[2] + margin) * sc, hm = (a[3] + margin) * sc;
        int px0 = (int)floor((double)x0 - mp), px1 = (int)ceil((double)x0 + wm);
        int py0 = (int)floor((double)y0 - mp), py1 = (int)ceil((double)y0 + hm);
        if (px0 < 0) px0 = 0;
        if (py0 < 0) py0 = 0;
        if (px1 > pw) px1 = pw;
        if (py1 > ph) py1 = ph;
        int bw = px1 - px0, bh = py1 - py0;
        BlurLayer L = {px0, py0, bw, bh, 0, passthrough ? -1.0f : sigma, cur_rtv, cut_on, cut};
        if ((passthrough || sigma > 0.0f) && bw > 0 && bh > 0 && ensure_blur_layer(bdepth, pw, ph)) {
          static const float zero[4] = {0.0f, 0.0f, 0.0f, 0.0f};
          L.active = 1;
          ctx->ClearRenderTargetView(bl_lv[bdepth].rt, zero);
          cur_rtv = bl_lv[bdepth].rt;
          u.blur_layer = 1.0f;
          ctx->UpdateSubresource(ubuf, 0, NULL, &u, 0, 0);
          cut_on = 1;
          cut = {px0, py0, px1, py1};
          main_state(cur_rtv, pw, ph);
        } else {
          cut_on = 1;
          cut = {0, 0, 0, 0};
          ctx->RSSetState(raster_cut);
          ctx->RSSetScissorRects(1, &cut);
        }
        bstack[bdepth++] = L;
        start++;
        continue;
      }
      if (kind0 == 15) {
        if (bover > 0) {
          bover--;
          start++;
          continue;
        }
        if (bdepth <= 0) {
          start++;
          continue;
        }
        BlurLayer L = bstack[--bdepth];
        u.blur_layer = L.prev_rtv != target ? 1.0f : 0.0f;
        ctx->UpdateSubresource(ubuf, 0, NULL, &u, 0, 0);
        if (!L.active) {
          cur_rtv = L.prev_rtv;
          cut_on = L.prev_cut_on;
          cut = L.prev_cut;
          main_state(cur_rtv, pw, ph);
          start++;
          continue;
        }
        if (L.sigma < 0.0f && ensure_bl_comp_vbuf()) {
          ID3D11ShaderResourceView *none[3] = {NULL, NULL, NULL};
          ctx->PSSetShaderResources(0, 3, none);
          ctx->VSSetShaderResources(0, 3, none);
          cur_rtv = L.prev_rtv;
          cut_on = L.prev_cut_on;
          cut = L.prev_cut;
          main_state(cur_rtv, pw, ph);
          float sc = (float)vscale;
          float comp[MB_INST];
          memcpy(comp, f + (size_t)start * MB_INST, MB_INST * sizeof(float));
          comp[0] = (float)L.px0 / sc;
          comp[1] = (float)L.py0 / sc;
          comp[2] = (float)L.w / sc;
          comp[3] = (float)L.h / sc;
          comp[4] = 0.0f;
          comp[5] = 4.0f;
          comp[6] = 0.0f;
          comp[7] = 0.0f;
          comp[8] = 1.0f;
          comp[9] = 1.0f;
          comp[10] = 1.0f;
          float W = (float)bl_lv[bdepth].w, H = (float)bl_lv[bdepth].h;
          comp[12] = (float)L.px0 / W;
          comp[13] = (float)L.py0 / H;
          comp[14] = (float)L.w / W;
          comp[15] = (float)L.h / H;
          comp[20] = 0.0f; comp[21] = 0.0f; comp[22] = 0.0f; comp[23] = 0.0f;
          comp[32] = 0.0f; comp[33] = 0.0f; comp[34] = 0.0f; comp[35] = 0.0f;
          comp[36] = 0.0f; comp[37] = 0.0f; comp[38] = 0.0f; comp[39] = 0.0f;
          D3D11_MAPPED_SUBRESOURCE cm;
          if (SUCCEEDED(ctx->Map(bl_comp_vbuf, 0, D3D11_MAP_WRITE_DISCARD, 0, &cm))) {
            win_pack_insts((float *)cm.pData, comp, 1);
            ctx->Unmap(bl_comp_vbuf, 0);
            UINT stride = MB_INST * sizeof(float), off = 0;
            ctx->IASetVertexBuffers(0, 1, &bl_comp_vbuf, &stride, &off);
            ctx->PSSetShaderResources(1, 1, &bl_lv[bdepth].srv);
            ctx->PSSetShader(kind_ps(4), NULL, 0);
            ctx->DrawInstanced(6, 1, 0, 0);
            ctx->IASetVertexBuffers(0, 1, &vbuf, &stride, &off);
            ctx->PSSetShaderResources(1, 1, &stand_srv);
          }
        } else if (L.sigma > 0.0f && ensure_blur_py(L.w, L.h) && ensure_bl_comp_vbuf()) {
          static const float zero[4] = {0.0f, 0.0f, 0.0f, 0.0f};
          ID3D11ShaderResourceView *none[3] = {NULL, NULL, NULL};
          ctx->PSSetShaderResources(0, 3, none);
          ctx->VSSetShaderResources(0, 3, none);
          ctx->ClearRenderTargetView(bl_py[0].rt, zero);
          D3D11_BOX box = {(UINT)L.px0, (UINT)L.py0, 0, (UINT)(L.px0 + L.w), (UINT)(L.py0 + L.h), 1};
          ctx->CopySubresourceRegion(bl_py[0].t, 0, 0, 0, 0, bl_lv[bdepth].t, 0, &box);
          ctx->VSSetShader(pvs, NULL, 0);
          ctx->PSSetShader(pps, NULL, 0);
          ctx->IASetInputLayout(NULL);
          ctx->OMSetBlendState(NULL, NULL, 0xffffffff);
          ctx->RSSetState(raster);
          float sc = (float)vscale;
          float sp = L.sigma * sc;
          int k = 0;
          while (k < 3 && sp / (float)(1 << (k + 1)) >= 2.0f) k++;
          int lw[4] = {L.w, 0, 0, 0}, lh[4] = {L.h, 0, 0, 0};
          for (int j = 1; j <= k; j++) {
            lw[j] = (lw[j - 1] + 1) / 2;
            lh[j] = (lh[j - 1] + 1) / 2;
            ctx->ClearRenderTargetView(bl_py[j].rt, zero);
            post_pass(&bl_py[j - 1], lw[j - 1], lh[j - 1], &bl_py[j], lw[j], lh[j], 1, 0, 0, 0);
          }
          float sk = sp / (float)(1 << k);
          float pre = k > 0 ? 0.75f * (1.0f - powf(0.25f, (float)k)) / 3.0f + 1.0f / 6.0f : 0.0f;
          float sg = sqrtf(sk * sk - pre > 0.0f ? sk * sk - pre : 0.0f);
          if (sg > 0.3f) {
            ctx->ClearRenderTargetView(bl_py[4].rt, zero);
            post_pass(&bl_py[k], lw[k], lh[k], &bl_py[4], lw[k], lh[k], 2, sg, 1, 0);
            ctx->ClearRenderTargetView(bl_py[k].rt, zero);
            post_pass(&bl_py[4], lw[k], lh[k], &bl_py[k], lw[k], lh[k], 2, sg, 0, 1);
          }
          ctx->PSSetShaderResources(0, 3, none);
          ctx->VSSetShaderResources(0, 3, none);
          cur_rtv = L.prev_rtv;
          cut_on = L.prev_cut_on;
          cut = L.prev_cut;
          main_state(cur_rtv, pw, ph);
          float comp[MB_INST];
          memcpy(comp, f + (size_t)start * MB_INST, MB_INST * sizeof(float));
          float d = (float)(1 << k);
          comp[0] = (float)L.px0 / sc;
          comp[1] = (float)L.py0 / sc;
          comp[2] = (float)L.w / sc;
          comp[3] = (float)L.h / sc;
          comp[4] = 0.0f;
          comp[5] = 4.0f;
          comp[6] = 0.0f;
          comp[7] = 0.0f;
          comp[8] = 1.0f;
          comp[9] = 1.0f;
          comp[10] = 1.0f;
          comp[12] = 0.0f;
          comp[13] = 0.0f;
          comp[14] = (float)L.w / (d * (float)bl_py[k].w);
          comp[15] = (float)L.h / (d * (float)bl_py[k].h);
          comp[20] = 0.0f; comp[21] = 0.0f; comp[22] = 0.0f; comp[23] = 0.0f;
          comp[32] = 0.0f; comp[33] = 0.0f; comp[34] = 0.0f; comp[35] = 0.0f;
          comp[36] = 0.0f; comp[37] = 0.0f; comp[38] = 0.0f; comp[39] = 0.0f;
          D3D11_MAPPED_SUBRESOURCE cm;
          if (SUCCEEDED(ctx->Map(bl_comp_vbuf, 0, D3D11_MAP_WRITE_DISCARD, 0, &cm))) {
            win_pack_insts((float *)cm.pData, comp, 1);
            ctx->Unmap(bl_comp_vbuf, 0);
            UINT stride = MB_INST * sizeof(float), off = 0;
            ctx->IASetVertexBuffers(0, 1, &bl_comp_vbuf, &stride, &off);
            ctx->PSSetShaderResources(1, 1, &bl_py[k].srv);
            ctx->PSSetShader(kind_ps(4), NULL, 0);
            ctx->DrawInstanced(6, 1, 0, 0);
            ctx->IASetVertexBuffers(0, 1, &vbuf, &stride, &off);
            ctx->PSSetShaderResources(1, 1, &stand_srv);
          }
        } else {
          cur_rtv = L.prev_rtv;
          cut_on = L.prev_cut_on;
          cut = L.prev_cut;
          main_state(cur_rtv, pw, ph);
        }
        start++;
        continue;
      }
      int32_t end = start + 1;
      while (end < count && (int)f[end * MB_INST + 20] == tid) end++;
      if (tid < 0) {
        int new_capture = (tid != bound);
        glass_drawn = 1;
        if (tid != bound) {
          shows = capture(cur_rtv, pw, ph, f, start, end, count, cur_rtv == target, pieces, bg, clear_win, donor_of, first_backdrop_stream);
          first_backdrop_stream = -1;
          bound = tid;
          // (a donor's capture kept for the bare words it serves further on, its slot pinned till the pass is done)
          if (shows && last_captured_slot >= 0 && last_captured_slot < MB_GLASS_SLOTS && is_donor_elig_tid(tid) &&
              n_donors < MB_MAX_DONORS && gsrv) {
            donor_slot_mask |= (1u << last_captured_slot);
            donors[n_donors].tid = tid;
            donors[n_donors].slot_idx = last_captured_slot;
            donors[n_donors].srv = gsrv;
            // (held by the pass itself: a later capture or lens of this frame that cannot have its levels frees the
            // glass's textures, glass_free -> slots_free, while a bare word further on still draws from this one)
            gsrv->AddRef();
            memcpy(donors[n_donors].map, gu.map, sizeof gu.map);
            memcpy(donors[n_donors].uvc, gu.uvc, sizeof gu.uvc);
            n_donors++;
          }
          main_state(cur_rtv, pw, ph);
        }
        // merged liquid (merge > 0): the group as one shape, drawn once; unmerged liquid and frosted: each instance
        int gkind_raw = (int)(f[start * MB_INST + 5] + 0.5f);
        int merged_liquid = gkind_raw == 6 && f[start * MB_INST + 23] > 0.0f;
        int gkind = gkind_raw == 5 ? 5 : (gkind_raw == 6 ? (merged_liquid ? 6 : liquid_single_kind(f, start, end)) : -1);
#ifdef MB_NO_MOONBIT_H
        if (gkind_raw == 6 && test_liquid_ps_mode == 1) gkind = merged_liquid ? -1 : MB_KIND_LIQUID_SINGLE;
        else if (gkind_raw == 6 && test_liquid_ps_mode == 2) gkind = -1;
#endif
        ctx->PSSetShader(kind_ps(gkind), NULL, 0);
        if (shows) {
          if (cur_rtv == target && rw && ad_advance_cur_mask(rw, f, start, end, gu.gb, rw->ad_frame_serial, new_capture)) {
            ad_fill_gu(rw);
            ctx->UpdateSubresource(gbuf, 0, NULL, &gu, 0, 0);
          }
          ctx->DrawInstanced(6, merged_liquid ? 1 : (UINT)(end - start), 0, (UINT)start);
          encode_inst_submitted += merged_liquid ? 1 : (end - start);
        }
        start = end;
        continue;
      }
      // holes for native views (kind 9) apart, blended destination-out (blend_hole): transparent there
      // (liquid outside a capture keeps the general ps: merged kps[6] compiles out single-droplet shading)
      int kind = kind0, hole = kind == 9, own = kind != 6 && has_own_ps(kind);
      if (kind == 8) {
        int32_t child_n = (int32_t)(f[start * MB_INST + 12] + 0.5f);
        if (child_n < 0) child_n = 0;
        if (start + 1 + child_n > count) child_n = count - start - 1;
        const float *hb = f + (size_t)start * MB_INST;
        if (child_n <= 0 || hb[11] <= 0.001f || hb[2] <= 0.0f || hb[3] <= 0.0f) {
          start += 1 + child_n;
          continue;
        }
        glass_drawn = 1;
        float sc_f = (float)vscale;
        float blur_pt = fmaxf(hb[7], 0.0f);
        float refr_pt = fmaxf(hb[14], 0.0f);
        float margin = blur_pt * 3.0f + refr_pt + 4.0f;
        float x0 = hb[0], y0 = hb[1], x1 = hb[0] + hb[2], y1 = hb[1] + hb[3];
        float cx0 = 1e9f, cy0 = 1e9f, cx1 = -1e9f, cy1 = -1e9f;
        int c_has_rot = 0, c_any = 0;
        for (int32_t ci = start + 1; ci < start + 1 + child_n; ci++) {
          const float *cb_f = f + (size_t)ci * MB_INST;
          int ck = (int)(cb_f[5] + 0.5f);
          if (ck == 12 || cb_f[2] <= 0.0f || cb_f[3] <= 0.0f) continue;
          if (cb_f[32] != 0.0f) c_has_rot = 1;
          int has_tail = (ck == 0 && cb_f[23] < -0.5f && cb_f[21] == 0.0f && cb_f[22] == 0.0f);
          float grow = (ck == 2) ? (fabsf(cb_f[7]) * 3.0f + (cb_f[20] <= -2.5f ? 14.0f : 2.0f)) : (has_tail ? (cb_f[23] <= -2.5f ? 14.0f : 9.0f) : 1.0f);
          float bx0 = cb_f[0] - grow, by0 = cb_f[1] - grow;
          float bx1 = cb_f[0] + cb_f[2] + grow, by1 = cb_f[1] + cb_f[3] + grow;
          if (bx0 < x0) x0 = bx0;
          if (by0 < y0) y0 = by0;
          if (bx1 > x1) x1 = bx1;
          if (by1 > y1) y1 = by1;
          if (bx0 < cx0) cx0 = bx0;
          if (by0 < cy0) cy0 = by0;
          if (bx1 > cx1) cx1 = bx1;
          if (by1 > cy1) cy1 = by1;
          c_any = 1;
        }
        if (!c_any) {
          start += 1 + child_n;
          continue;
        }
        float bx0_lim = hb[0] - margin, by0_lim = hb[1] - margin;
        float bx1_lim = hb[0] + hb[2] + margin, by1_lim = hb[1] + hb[3] + margin;
        if (!c_has_rot && hb[32] == 0.0f) {
          float bpad = blur_pt * 3.0f + 2.0f;
          bx0_lim = fmaxf(bx0_lim, cx0 - bpad);
          by0_lim = fmaxf(by0_lim, cy0 - bpad);
          bx1_lim = fminf(bx1_lim, cx1 + bpad);
          by1_lim = fminf(by1_lim, cy1 + bpad);
          if (bx1_lim <= bx0_lim || by1_lim <= by0_lim) {
            start += 1 + child_n;
            continue;
          }
        } else {
          bx0_lim = x0 - margin; by0_lim = y0 - margin;
          bx1_lim = x1 + margin; by1_lim = y1 + margin;
        }
        float ox = floorf(bx0_lim * sc_f) / sc_f;
        float oy = floorf(by0_lim * sc_f) / sc_f;
        int lpw = (int)ceilf((bx1_lim - ox) * sc_f);
        int lph = (int)ceilf((by1_lim - oy) * sc_f);
        int max_w = pw > 2048 ? pw : 2048;
        int max_h = ph > 2048 ? ph : 2048;
        if (lpw < 1) lpw = 1;
        if (lph < 1) lph = 1;
        if (lpw > max_w) lpw = max_w;
        if (lph > max_h) lph = max_h;
        // (a lens whose head, the one instance it draws onto the target, misses the part being drawn: neither its
        // children drawn nor it, unless adaptive ink after it, before the next glass or drawn lens, can reach the part
        // and would read the backdrop and state it leaves bound; past a blur layer's bounds, whose cut differs, any)
        int can_cull_lens = cut_on && !inst_in_px_rect(hb, sx, sy, (int)cut.left, (int)cut.top, (int)cut.right,
                                                       (int)cut.bottom);
        int cut_changed = 0;
        for (int32_t j = start + 1 + child_n; can_cull_lens && j < count; j++) {
          const float *jb = f + (size_t)j * MB_INST;
          int jk = (int)(jb[5] + 0.5f);
          if ((int)jb[20] < 0) break;
          if (jk == 8) {
            int32_t cn = (int32_t)(jb[12] + 0.5f);
            if (cn < 0) cn = 0;
            if (j + 1 + cn > count) cn = count - j - 1;
            if (cn > 0 && jb[11] > 0.001f && jb[2] > 0.0f && jb[3] > 0.0f) break;
            j += cn;
            continue;
          }
          if (jk == 14 || jk == 15) {
            cut_changed = 1;
            continue;
          }
          if ((jk == 1 || jk == 3 || jk == 7 || jk == 10 || jk == 11 || jk == 18) && jb[23] > 0.0f &&
              (cut_changed || inst_in_px_rect(jb, sx, sy, (int)cut.left, (int)cut.top, (int)cut.right,
                                              (int)cut.bottom)))
            can_cull_lens = 0;
        }
        if (can_cull_lens) {
          start += 1 + child_n;
          continue;
        }
        if (!ensure_lens_levels(lpw, lph)) {
          // (glass_free unbound every slot, the atlas's too, and the capture: the pipeline bound again for what
          // follows, the next glass captured anew)
          main_state(cur_rtv, pw, ph);
          start += 1 + child_n;
          continue;
        }
        // Pass 1: render children into lens_lv[0]
        ID3D11ShaderResourceView *none[3] = {NULL, NULL, NULL};
        ctx->PSSetShaderResources(0, 3, none);
        ctx->VSSetShaderResources(0, 3, none);
        float zclear[4] = {0, 0, 0, 0};
        ctx->OMSetRenderTargets(1, &lens_lv[0].rt, NULL);
        ctx->ClearRenderTargetView(lens_lv[0].rt, zclear);
        D3D11_VIEWPORT lvp = {0, 0, (float)lpw, (float)lph, 0, 1};
        ctx->RSSetViewports(1, &lvp);
        ctx->RSSetState(raster);
        struct { float vp[2]; float scale; float inv_atlas; float origin[2]; float pad2[2]; float blur_layer, pad[3]; } lu = {
          {(float)lpw / sc_f, (float)lph / sc_f}, sc_f, 1.0f / (float)atlas_side, {ox, oy}, {(float)atlas_side, text_tuning}, 0.0f, {0}};
        ctx->UpdateSubresource(ubuf, 0, NULL, &lu, 0, 0);
        ctx->PSSetShaderResources(0, 1, &atlas_srv);
        ctx->VSSetShaderResources(2, 1, &stand_srv);
        ctx->PSSetShaderResources(2, 1, &stand_srv);
        int32_t cs = start + 1, cend_all = start + 1 + child_n;
        while (cs < cend_all) {
          int ctid = (int)f[cs * MB_INST + 20];
          int ck = (int)(f[cs * MB_INST + 5] + 0.5f);
          if (ck == 5 || ck == 6 || ck == 8 || ck == 9 || ck == 12 || ck == 14 || ck == 15 || ctid < 0) {
            cs++;
            continue;
          }
          int cown = has_own_ps(ck);
          int32_t ce = cs + 1;
          while (ce < cend_all && (int)f[ce * MB_INST + 20] == ctid) {
            int kk = (int)(f[ce * MB_INST + 5] + 0.5f);
            if (kk == 5 || kk == 6 || kk == 8 || kk == 9 || kk == 12 || kk == 14 || kk == 15) break;
            if (cown ? kk != ck : has_own_ps(kk)) break;
            ce++;
          }
          ID3D11ShaderResourceView *ct = ctid > MB_STREAM_TEX ? (ID3D11ShaderResourceView *)mb_stream_srv(ctid - MB_STREAM_TEX)
                                        : ctid ? (ID3D11ShaderResourceView *)mb_image_srv(ctid) : stand_srv;
          if (ctid > MB_STREAM_TEX && !ct) { cs = ce; continue; }
          if (ctid > 0 && ctid <= MB_STREAM_TEX && !ct) encode_missing = 1;
          ctx->PSSetShaderResources(1, 1, ct ? &ct : &stand_srv);
          ctx->PSSetShader(cown ? kind_ps(ck) : ps, NULL, 0);
          ctx->DrawInstanced(6, (UINT)(ce - cs), 0, (UINT)cs);
          cs = ce;
        }
        // Pass 2: optional downsample + separable Gaussian blur in BGRA8 (matching apple_render.m)
        int llw[3], llh[3];
        llw[0] = lpw; llh[0] = lph;
        for (int j = 1; j <= 2; j++) { llw[j] = (llw[j - 1] + 1) / 2; llh[j] = (llh[j - 1] + 1) / 2; }
        float sp = blur_pt * sc_f;
        int lk = 0;
        if (sp >= 2.4f) lk = 1;
        while (lk < 2 && sp / (float)(1 << (lk + 1)) >= 2.0f) lk++;
        float sk_f = sp / (float)(1 << lk);
        float pre = lk > 0 ? 0.75f * (1.0f - powf(0.25f, (float)lk)) / 3.0f + 1.0f / 6.0f : 0.0f;
        float sg = sqrtf(fmaxf(sk_f * sk_f - pre, 0.0f));
        if (sp > 0.25f) {
          ctx->OMSetBlendState(NULL, NULL, 0xffffffff);
          ctx->IASetInputLayout(NULL);
          ctx->VSSetShader(pvs, NULL, 0);
          ctx->PSSetShader(pps, NULL, 0);
          for (int j = 1; j <= lk; j++) {
            post_pass(&lens_lv[j - 1], llw[j - 1], llh[j - 1], &lens_lv[j], llw[j], llh[j], 1, 0.0f, 0.0f, 0.0f);
          }
          if (sg > 0.3f) {
            post_pass(&lens_lv[lk], llw[lk], llh[lk], &lens_lv[3], llw[lk], llh[lk], 2, sg, 1.0f, 0.0f);
            post_pass(&lens_lv[3], llw[lk], llh[lk], &lens_lv[lk], llw[lk], llh[lk], 2, sg, 0.0f, 1.0f);
          }
        } else {
          lk = 0;
        }
        // Pass 3: composite refracted & SDF-clipped foreground lens onto cur_rtv
        ctx->UpdateSubresource(ubuf, 0, NULL, &u, 0, 0);
        memset(&gu, 0, sizeof gu);
        float W = (float)lens_lv[lk].w, H = (float)lens_lv[lk].h, d_lv = (float)(1 << lk);
        gu.map[0] = sc_f / d_lv / W; gu.map[1] = sc_f / d_lv / H;
        gu.map[2] = -(ox * sc_f) / d_lv / W; gu.map[3] = -(oy * sc_f) / d_lv / H;
        gu.uvc[0] = 0.5f / W; gu.uvc[1] = 0.5f / H;
        gu.uvc[2] = ((float)llw[lk] - 0.5f) / W; gu.uvc[3] = ((float)llh[lk] - 0.5f) / H;
        gsrv = lens_lv[lk].srv;
        main_state(cur_rtv, pw, ph);
        ctx->PSSetShader(kind_ps(8), NULL, 0);
        ctx->DrawInstanced(6, 1, 0, (UINT)start);
        encode_inst_submitted++;
        encode_lens_drawn++;
        start += 1 + child_n;
        continue;
      }
      int fast_rect = !hole && tid == 0 && kind == 0 && rect_ps && fast_rect_enabled() && is_simple_rect(f, start);
      // (kinds without their own pixel shader one run, as before; bare adaptive words a donor serves (donor_of below
      // 0) a run of their own, drawn over its capture)
      int run_donor = donor_of ? donor_of[start] : 0;
      end = start + 1;
      while (end < count && (int)f[end * MB_INST + 20] == tid) {
        int k = (int)(f[end * MB_INST + 5] + 0.5f);
        if (k == 8 || k == 14 || k == 15) break;
        if ((k == 9) != hole || (own ? k != kind : (k != 6 && has_own_ps(k)))) break;
        if (!hole && tid == 0 && kind == 0 && rect_ps && fast_rect_enabled() && is_simple_rect(f, end) != fast_rect) break;
        if ((donor_of ? donor_of[end] : 0) != run_donor) break;
        end++;
      }
      // (a hole's image is its view's, packages/hostapi/src/host.pion view_tex_base + its id: the view is under the canvas here)
      ID3D11ShaderResourceView *t = hole ? stand_srv
                                    : tid > MB_LAYER_TEX ? mb_layer_srv(tid - MB_LAYER_TEX)
                                    : tid > MB_STREAM_TEX ? (ID3D11ShaderResourceView *)mb_stream_srv(tid - MB_STREAM_TEX)
                                    : tid ? (ID3D11ShaderResourceView *)mb_image_srv(tid) : stand_srv;
      // (a stream or offscreen layer with no texture yet: nothing, not the atlas)
      if (!hole && tid > MB_STREAM_TEX && !t) {
        start = end;
        continue;
      }
      if (is_backdrop_stream(kind, tid)) {
        if (first_backdrop_stream < 0) first_backdrop_stream = start;
        bound = 0;
        start = end;
        continue;
      }
      if (!hole && tid > 0 && tid <= MB_STREAM_TEX && !t) encode_missing = 1;
      ID3D11PixelShader *run = fast_rect ? rect_ps : own ? kind_ps(kind) : ps;
#ifdef MB_NO_MOONBIT_H
      if (kind == 6 && test_liquid_ps_mode == 2) run = ps;
      else if (kind == 6 && test_liquid_ps_mode == 3) run = kind_ps(6);
#endif
      int swapped_donor = 0;
      float prev_map_d[4], prev_uvc_d[4];
      if (run_donor < 0) {
        for (int di = 0; di < n_donors; di++) {
          if (donors[di].tid != run_donor || !donors[di].srv) continue;
          memcpy(prev_map_d, gu.map, sizeof gu.map);
          memcpy(prev_uvc_d, gu.uvc, sizeof gu.uvc);
          memcpy(gu.map, donors[di].map, sizeof gu.map);
          memcpy(gu.uvc, donors[di].uvc, sizeof gu.uvc);
          ctx->UpdateSubresource(gbuf, 0, NULL, &gu, 0, 0);
          ID3D11ShaderResourceView *dsrv = donors[di].srv;
          MB_WIN_DONOR_BOUND(dsrv);
          ctx->VSSetShaderResources(2, 1, &dsrv);
          ctx->PSSetShaderResources(2, 1, &dsrv);
          swapped_donor = 1;
          break;
        }
      }
      if (!cut_on) {
        ctx->PSSetShaderResources(1, 1, t ? &t : &stand_srv);
        ctx->PSSetShader(run, NULL, 0);
        if (hole) ctx->OMSetBlendState(blend_hole, NULL, 0xffffffff);
        if (hole) ctx->DrawInstanced(6, (UINT)(end - start), 0, (UINT)start);
        else draw_banded(f, start, end, count, pw, ph, run);
        encode_inst_submitted += end - start;
        if (hole) ctx->OMSetBlendState(blend, NULL, 0xffffffff);
      } else {
        // only the stretches of the run that can reach the cut, a gap of fewer than MB_CULL_SPLIT_GAP left out
        // instances kept in (one draw, not many small ones)
        int rx0 = (int)cut.left, ry0 = (int)cut.top, rx1 = (int)cut.right, ry1 = (int)cut.bottom;
        int bound_run = 0;
        int32_t cur = start;
        while (cur < end) {
          while (cur < end && !inst_in_px_rect(f + (size_t)cur * MB_INST, sx, sy, rx0, ry0, rx1, ry1)) cur++;
          if (cur >= end) break;
          int32_t lo = cur, hi = cur + 1;
          int32_t j = hi;
          while (j < end) {
            if (inst_in_px_rect(f + (size_t)j * MB_INST, sx, sy, rx0, ry0, rx1, ry1)) {
              hi = j + 1;
            } else if (j - hi + 1 >= MB_CULL_SPLIT_GAP) {
              break;
            }
            j++;
          }
          if (!bound_run) {
            ctx->PSSetShaderResources(1, 1, t ? &t : &stand_srv);
            ctx->PSSetShader(run, NULL, 0);
            if (hole) ctx->OMSetBlendState(blend_hole, NULL, 0xffffffff);
            bound_run = 1;
          }
          if (hole) ctx->DrawInstanced(6, (UINT)(hi - lo), 0, (UINT)lo);
          else draw_banded(f, lo, hi, count, pw, ph, run);
          encode_inst_submitted += hi - lo;
          cur = j + 1;
        }
        if (bound_run && hole) ctx->OMSetBlendState(blend, NULL, 0xffffffff);
      }
      if (swapped_donor) {
        memcpy(gu.map, prev_map_d, sizeof gu.map);
        memcpy(gu.uvc, prev_uvc_d, sizeof gu.uvc);
        ctx->UpdateSubresource(gbuf, 0, NULL, &gu, 0, 0);
        ID3D11ShaderResourceView *bsrv = gsrv ? gsrv : stand_srv;
        ctx->VSSetShaderResources(2, 1, &bsrv);
        ctx->PSSetShaderResources(2, 1, &bsrv);
      }
      start = end;
    }
    for (int di = 0; di < n_donors; di++) {
      if (donors[di].srv) donors[di].srv->Release();
      donors[di].srv = NULL;
    }
    n_donors = 0;
    donor_slot_mask = 0;
  }
  encode_missing |= missing_before;
  if (cut_on) ctx->RSSetState(raster);
  cut_on = 0;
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
static double win_present_backoff_ms(int streak, int gpu_busy) {
  return win_present_backoff_for_period_ms(streak, win_refresh_period_ms(), gpu_busy);
}

// Unified WAS_STILL_DRAWING / backoff drop handler across unchanged retries, changed presents, and adaptive steps:
// - Before `present_backoff_until_ms` expires: never escalate `present_drop_streak`, rate-limit `win_frames_dropped`
//   to at most once per ~0.8 display beat (sub-ms QPC time), and wake for the remaining deadline.
// - Once the deadline expires (or on first drop, streak == 0): count +1 genuine beat drop, escalate streak,
//   and arm the next refresh-aware backoff deadline.
static double win_present_record_drop(RenderWin *w, double now_ms, int gpu_busy) {
  int before_deadline = (w->present_drop_streak > 0 && w->present_backoff_until_ms > 0.0 &&
                         now_ms < w->present_backoff_until_ms);
  double beat_ms = win_refresh_period_ms();
  double min_gap_ms = (beat_ms >= 1.0 && beat_ms < 1000.0) ? (beat_ms * 0.8) : 12.8;
  if (!before_deadline || w->present_last_drop_ms <= 0.0 ||
      now_ms < w->present_last_drop_ms || (now_ms - w->present_last_drop_ms) >= min_gap_ms) {
    InterlockedIncrement(&win_frames_dropped);
    w->present_last_drop_ms = now_ms;
  }
  double wake_ms;
  if (before_deadline) {
    wake_ms = w->present_backoff_until_ms - now_ms;
  } else {
    w->present_drop_streak++;
    wake_ms = win_present_backoff_ms(w->present_drop_streak, gpu_busy);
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
  Grab m;
  int pw = (int)key[0], ph = (int)key[1];
  if (!grab_of_with_donors(&m, f, start, end, count, pw, ph, active_donor_of())) return 0;
  if (bounds) {
    bounds[0] = m.px0 / vscale; bounds[1] = m.py0 / vscale;
    bounds[2] = (m.px0 + m.w) / vscale; bounds[3] = (m.py0 + m.h) / vscale;
    return 1;
  }
  if (rw_is_resizing(rw) || !under_take(f, start, count, pieces, &m, pw, ph)) return 0;
  return mb_damage_pin(&damage_pins, start, slot_same(&m, key), MB_GLASS_SLOTS - MB_MAX_DONORS - 1);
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
  veil_assign(rw, last_inst, count, rw->ad_frame_serial);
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
      pictures_missing = encode_missing;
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
      pictures_missing = encode_missing;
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
  compute_donor_plan(last_inst, count, (float)(vw > 0 ? vw : (double)fb_w / (vscale > 0.0 ? vscale : 1.0)),
                     (float)(vh > 0 ? vh : (double)fb_h / (vscale > 0.0 ? vscale : 1.0)), (float)vscale);
  donor_plan_ready = 1;
  damage_pins.mask = 0;
  if (dirty_told && !dirty_whole && dirty_n) atlas_flush();
  double key[7] = {(double)fb_w, (double)fb_h, vscale, last_bg[0], last_bg[1], last_bg[2], (double)rw->clear};
  if (dirty_told && !dirty_whole && *kept && dirty_n &&
      !mb_glass_damage_plan(last_inst, count, dirty, &dirty_n, fb_w / vscale, fb_h / vscale, vscale,
                              active_donor_of(), adaptive_damage ? NULL : damage_capture, key, is_host_backdrop))
    dirty_whole = 1;
  D3D11_RECT parts[MB_PARTS];
  int np = take_parts(fb_w, fb_h, *kept, parts);
  int missing = 0;
  if (np != 0) {
    encode_rects(target, fb_w, fb_h, count, last_bg, last_inst, np < 0 ? NULL : parts, np);
    missing = encode_missing;
  }
  damage_pins.mask = 0;
  donor_plan_ready = 0;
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

// How many of the compositor's beats a frame takes: one, or as many as keep the window to MB_FRAMES_MOST frames a
// second where the display shows twice that or more (240 Hz: two, 120 frames a second; 360: three; 144 and 165: one,
// each of theirs, not half of them). No more than 120 by default, as the other hosts' displays show at most (the
// user, 2026-11-13: 「给still fail/screenreplay默认最高120就行」): what a frame costs is paid for each, and past 120 it
// is not seen (ScreenReplay's viewer playing: 24% of a core at 240). INVAR_FRAMES_MOST says another most (0: the
// display's every frame). Asked of the compositor again each second, a display's rate being the user's to change.
int mb_frame_beats(void) {
  if (!dcomp) return 1;
  static int beats = 1;
  static ULONGLONG asked;
  ULONGLONG now = GetTickCount64();
  if (asked && now - asked < 1000) return beats;
  asked = now ? now : 1;
  static int most = -1;
  if (most < 0) {
    const wchar_t *said = mb_win_env(L"INVAR_FRAMES_MOST");
    most = said && *said ? _wtoi(said) : 120;
    if (most < 0) most = 120;
  }
  beats = 1;
  DWM_TIMING_INFO ti = {};
  ti.cbSize = sizeof ti;
  if (most > 0 && SUCCEEDED(DwmGetCompositionTimingInfo(NULL, &ti)) && ti.rateRefresh.uiDenominator) {
    // (a display's 239.76 is 240)
    double hz = (double)ti.rateRefresh.uiNumerator / (double)ti.rateRefresh.uiDenominator;
    int k = (int)((hz + 1.0) / (double)most);
    if (k > 1) beats = k;
  }
  return beats;
}

// what the frames presented since the last mb_render_pace owe the compositor's beat: 0 nothing, 1 the wait, 2 a window
// occluded (a hidden or minimized window does not wait for vsync: paced as if it did)
static int pace_owed;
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
    int32_t vid = (hb[20] > (float)MB_VIEW_TEX && hb[20] < (float)MB_LAYER_TEX) ? ((int32_t)hb[20] - MB_VIEW_TEX) : 0;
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
        InterlockedIncrement(&win_frames_dropped);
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
      } else if (present_call_ms >= win_refresh_period_ms()) {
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
  glass_drawn = 0;
  ad_mode = 1;
  ad_backdrop_changed = 1;
  ad_cur_dt = ad_next_dt(rw);
  rw->ad_frame_serial++;
  int adaptive_damage = dirty_told && !dirty_whole && rw->ad_settling;
  if (adaptive_damage) {
    for (int i = 0; i < MB_ADAPTIVE_MAX; i++) {
      if (rw->ad_slots[i].active && rw->ad_slots[i].settle_left > 0.0)
        mb_host_render_dirty(rw->ad_slots[i].cx - rw->ad_slots[i].hx - 4.0,
                             rw->ad_slots[i].cy - rw->ad_slots[i].hy - 4.0,
                             rw->ad_slots[i].hx * 2.0 + 8.0, rw->ad_slots[i].hy * 2.0 + 8.0);
    }
    veil_settle_dirty(rw);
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
    InterlockedIncrement(&win_frames_dropped);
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
      float tid = last_inst[(size_t)i * MB_INST + 20];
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
    if (n != 0) rw->has_glass = ((chain != NULL || rw->external_tex) && glass_drawn) ? 1 : 0;
    ad_finalize_frame(rw, n < 0, rw->ad_frame_serial);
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
    InterlockedIncrement(&win_frames_dropped);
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
    double wake_ms = win_present_record_drop(rw, drop_now, pre_gpu_busy);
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
  } else if (present_call_ms >= win_refresh_period_ms()) {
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
  if (rw) ad_forget(rw);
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
    mb_host_wake_after(win_refresh_period_ms());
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
        wake_ms = win_present_backoff_ms(rw->present_drop_streak, ad_gpu_busy);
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
      InterlockedIncrement(&win_frames_dropped);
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
  veil_settle_dirty(rw);
  sbits = win_stream_glass_take_dirty(rw);
  compute_donor_plan(last_inst, last_count, (float)(vw > 0 ? vw : (double)fb_w / (vscale > 0.0 ? vscale : 1.0)),
                     (float)(vh > 0 ? vh : (double)fb_h / (vscale > 0.0 ? vscale : 1.0)), (float)vscale);
  donor_plan_ready = 1;
  if (!dirty_whole && !mb_glass_damage_expand(last_inst, last_count, dirty, &dirty_n, fb_w / vscale, fb_h / vscale,
                                               vscale, active_donor_of()))
    dirty_whole = 1;
  ad_mode = 1;
  ad_backdrop_changed = (sbits != 0) ? 1 : 0;
  ad_cur_dt = ad_next_dt(rw);
  rw->ad_frame_serial++;
  // (its slots seen in this frame too, as last_inst holds them: none let go)
  veil_assign(rw, last_inst, last_count, rw->ad_frame_serial);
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
      InterlockedIncrement(&win_frames_dropped);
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
  donor_plan_ready = 0;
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
  ad_finalize_frame(rw, np < 0, rw->ad_frame_serial);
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
    if (hr != DXGI_ERROR_WAS_STILL_DRAWING || pflags == 0 || attempt + 1 >= max_attempts) break;
    win_sleep_short_ms(2);
  }
  QueryPerformanceCounter(&step_call_t1);
  st->call_ms = present_qpc_ms(step_call_t0, step_call_t1, step_freq);
  st->pflags = pflags;
  st->si = sync_interval;
  st->hr = hr;
  if (is_device_lost_hr(hr)) {
    InterlockedIncrement(&win_frames_dropped);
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
    double wake_ms = win_present_record_drop(rw, drop_now, ad_gpu_busy);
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

// A composition's swap chain is not held to the display by its Present, so each round of frames (win_app.c: every
// window of the run that wanted one presented its, then this, once: each waiting after its own, two windows drew at
// half the display's rate) waits here for the compositor to compose (DwmFlush): a frame for each of the display's, none between that no one sees. Without it a window that
  // moves something every frame (a playhead going, a motion) drew as many as the machine could: 1759 to 1794 a second
  // whole in view on a 240 Hz display, 118% of a core, and 238 to 240 a second, 24% of one, waiting so (measured on
  // ScreenReplay's viewer, an RTX 5080's machine, 2026-11-13; partly covered 461 to 484 and 212 to 217). A waitable
  // swap chain's handle held nothing there (1648 to 1691). The compositor's beat is the primary display's: a window
  // on another display of another rate draws at the primary's. Where the compositor will not say (FAILED), a
  // millisecond's rest, so nothing spins. A frame is as many beats as mb_frame_beats says, counted from the beat the
  // frame before was let go on, not waited after its work: where its work had taken one beat of them already, it waits
  // for the next alone. Waiting them all after the work, a frame whose work took 4.2 to 8.3 ms at 240 Hz (a fast drag
  // of ScreenReplay's playhead over a 4K picture) came every 12.5 ms instead of 8.3, half its frames so, 92 to 97 a
  // second in an uneven step; counted from the last, 118 to 120 a second, 8.3 ms apart (2026-11-15).
// Skip DwmFlush only for a genuinely late frame during continuous animation (1..2 beats since last_beat).
// Waking from idle (>= 3 beats) or presenting a held/newly-revealed window (must_flush) always runs DwmFlush
// to re-lock phase to VBlank (avoiding a permanent +1 queued frame of latency) and ensure DWM composition.
static int win_pace_should_skip_late(ULONGLONG elapsed, ULONGLONG target_ticks,
                                     int allow_skip_when_late, int must_flush) {
  if (!allow_skip_when_late || must_flush || target_ticks == 0) return 0;
  if (elapsed < target_ticks) return 0;
  return (elapsed / target_ticks) < 3ULL ? 1 : 0;
}

static void render_pace_beats(int max_beats, int allow_skip_when_late) {
  int owed = pace_owed;
  int must_flush = pace_must_flush;
  pace_owed = 0;
  pace_must_flush = 0;
  if (!owed && !must_flush) return;
  if (owed == 2 && !must_flush) Sleep(16);
  else if (dcomp) {
    static LARGE_INTEGER last_beat;
    int beats = max_beats > 0 ? max_beats : 1;
    // On high-refresh displays (>= 167 Hz, period < 6 ms) when uncapped to 1 beat (e.g. INVAR_FRAMES_MOST=0),
    // DwmFlush() routinely blocks 5.7-6.6 ms (~1.5 vblanks), capping 240 Hz overlays to ~130 FPS.
    // Pace against the exact QPC refresh period using a high-resolution waitable timer instead.
    if (allow_skip_when_late && !must_flush && beats == 1) {
      static LARGE_INTEGER qpc_freq = {};
      static HANDLE pace_timer = NULL;
      if (qpc_freq.QuadPart <= 0) QueryPerformanceFrequency(&qpc_freq);
      DWM_TIMING_INFO ti = {};
      ti.cbSize = sizeof ti;
      if (qpc_freq.QuadPart > 0 && SUCCEEDED(DwmGetCompositionTimingInfo(NULL, &ti)) && ti.qpcRefreshPeriod > 0) {
        double period_ms = (double)ti.qpcRefreshPeriod * 1000.0 / (double)qpc_freq.QuadPart;
        if (period_ms > 0.5 && period_ms < 6.0) {
          LARGE_INTEGER now = {};
          QueryPerformanceCounter(&now);
          if (last_beat.QuadPart > 0 && now.QuadPart > last_beat.QuadPart) {
            ULONGLONG elapsed = (ULONGLONG)(now.QuadPart - last_beat.QuadPart);
            if (elapsed < ti.qpcRefreshPeriod) {
              if (!pace_timer) {
                pace_timer = CreateWaitableTimerExW(NULL, NULL, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
              }
              if (pace_timer) {
                LONGLONG rem_hns = (LONGLONG)(((double)(ti.qpcRefreshPeriod - elapsed) * 10000000.0) / (double)qpc_freq.QuadPart);
                if (rem_hns > 2000) {
                  LARGE_INTEGER due = {};
                  due.QuadPart = -rem_hns;
                  if (SetWaitableTimer(pace_timer, &due, 0, NULL, NULL, FALSE)) {
                    WaitForSingleObject(pace_timer, 10);
                  }
                }
                QueryPerformanceCounter(&last_beat);
                return;
              }
            } else {
              last_beat = now;
              return;
            }
          } else {
            last_beat = now;
            return;
          }
        }
      }
    }
    if (allow_skip_when_late && !must_flush && last_beat.QuadPart > 0) {
      LARGE_INTEGER now;
      QueryPerformanceCounter(&now);
      DWM_TIMING_INFO ti = {};
      ti.cbSize = sizeof ti;
      if (now.QuadPart > last_beat.QuadPart &&
          SUCCEEDED(DwmGetCompositionTimingInfo(NULL, &ti)) && ti.qpcRefreshPeriod > 0 &&
          win_pace_should_skip_late((ULONGLONG)(now.QuadPart - last_beat.QuadPart),
                                    ti.qpcRefreshPeriod * (ULONGLONG)beats,
                                    allow_skip_when_late, must_flush)) {
        last_beat = now;
        return;
      }
    }
    if (FAILED(DwmFlush())) {
      Sleep(16);
    } else if (beats > 1) {
      LARGE_INTEGER now;
      QueryPerformanceCounter(&now);
      DWM_TIMING_INFO ti = {};
      ti.cbSize = sizeof ti;
      // (the beats since the last frame's, to the nearest: a DwmFlush comes back a little after its beat)
      int passed = 1;
      if (last_beat.QuadPart && SUCCEEDED(DwmGetCompositionTimingInfo(NULL, &ti)) && ti.qpcRefreshPeriod)
        passed = (int)((double)(now.QuadPart - last_beat.QuadPart) / (double)ti.qpcRefreshPeriod + 0.5);
      for (int i = passed < 1 ? 1 : passed; i < beats; i++)
        if (FAILED(DwmFlush())) break;
    }
    QueryPerformanceCounter(&last_beat);
  }
}

void mb_render_pace(void) { render_pace_beats(mb_frame_beats(), 1); }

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
  if (kinds_thread) WaitForSingleObject(kinds_thread, INFINITE);
#ifdef MB_NO_MOONBIT_H
  // A missing specialized shader can otherwise fall back to the general pixel shader.
  if (InterlockedCompareExchange(&test_baked_miss, 0, 0)) return 0;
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
  if (rw) ad_forget(rw);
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
  glass_idle_frames = 0;
  pace_owed = 0;
  pace_must_flush = 0;
  if (off_target) {
    off_target->Release();
    off_target = NULL;
  }
  off_ok = 0;
  atlas_occ_drop_from(0);
  atlas_pages_n = 1;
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
      if (kinds_thread) {
        WaitForSingleObject(kinds_thread, INFINITE);
        CloseHandle(kinds_thread);
        kinds_thread = NULL;
      }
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
  int prev_ad_mode = ad_mode;
  if (ad_mode > 0) ad_mode = 0;
  encode(view, w, h, count, bg, f, NULL, allow_clear ? -1 : 0);
  ad_mode = prev_ad_mode;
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
  int prev_ad_mode = ad_mode;
  ad_mode = -1;
  ID3D11Texture2D *staging = fill_vbuf(f, count) ? redrawn_of(w, h, count, bg, f) : NULL;
  ad_mode = prev_ad_mode;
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
extern "C" void mb_render_finish(void) {
  static HANDLE nap;
  if (!dev || !ctx) return;
  if (finish_q && finish_q_dev != dev) finish_q->Release(), finish_q = NULL, finish_q_dev = NULL;
  if (!finish_q) {
    D3D11_QUERY_DESC qd = {D3D11_QUERY_EVENT, 0};
    if (FAILED(dev->CreateQuery(&qd, &finish_q)) || !finish_q) return;
    finish_q_dev = dev;
  }
  if (!nap) nap = CreateWaitableTimerExW(NULL, NULL, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
  ctx->End(finish_q);
  ctx->Flush();
  for (int i = 0; i < 4000 && ctx->GetData(finish_q, NULL, 0, 0) == S_FALSE; i++) {
    LARGE_INTEGER due;
    due.QuadPart = -2500;  // 250 us
    if (nap && SetWaitableTimer(nap, &due, 0, NULL, NULL, FALSE)) WaitForSingleObject(nap, 5);
    else Sleep(0);
  }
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
  if (rw) ad_forget(rw);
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
    if (gslots[i].tid == miss_tid) gslots[i].valid = 0;
    gslots[i].used = gslots[i].tid == hit_tid ? 0u : (gslots_clock + 1u);
  }
}

extern "C" void invar_win_reset_canvas_kept(void) {
  canvas_ok = 0;
  off_ok = 0;
  if (rw) ad_forget(rw);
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
    slots_invalidate_layer(id);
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
  slots_invalidate_layer(id);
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
  slots_invalidate_layer(id);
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
    slots_invalidate_layer(layer_id);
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
  int prev_ad_mode = ad_mode;
  int whole_window = rw && prev_ad_mode >= 0 && id >= MB_FRAME_SNAP_ID_MIN && id <= MB_FRAME_SNAP_ID_MAX &&
                     fabs((double)pw - vw * vscale) < 1.0 &&
                     fabs((double)ph - vh * vscale) < 1.0 && fabs(scale - vscale) < 1e-3;
  ad_mode = whole_window ? 0 : -1;
  if (whole_window && count > 0) veil_assign(rw, lf, count, rw->ad_frame_serial);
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
  ad_mode = prev_ad_mode;
  layer_vbuf = vbuf;
  layer_vbuf_cap = vbuf_cap;
  vbuf = saved_vbuf;
  vbuf_cap = saved_vbuf_cap;
  free(lf);
  if (device_lost_pending) {
    device_lost_pending = 0;
    ok = 0;
    InterlockedIncrement(&win_frames_dropped);
    win_handle_device_lost();
  }
  if (ctx) {
    if (rtv) ctx->OMSetRenderTargets(1, &rtv, NULL);
    else ctx->OMSetRenderTargets(0, NULL, NULL);
  }
  if (ok) {
    slots_invalidate_layer(id);
    for (int k = 0; k < MB_WINS; k++) render_win_invalidate_layer(&render_wins[k]);
    off_ok = 0;
  }
  return ok ? 1 : 0;
}

static int win_custom_build_ps(MBWinCustomShader *sh) {
  if (!dev || !sh || !sh->src || !sh->src[0]) return 0;
  static const char *kPre =
      "cbuffer _InvarU : register(b0) { float4 _invar_res; float4 _u[16]; };\n"
      "Texture2D _t0 : register(t0);\n"
      "Texture2D _t1 : register(t1);\n"
      "Texture2D _t2 : register(t2);\n"
      "Texture2D _t3 : register(t3);\n"
      "SamplerState _s : register(s0);\n"
      "#define invar_res (_invar_res.xy)\n"
      "float4 invar_u(int i) { return _u[clamp(i, 0, 15)]; }\n"
      "float4 invar_tex0(float2 uv) { return _t0.SampleLevel(_s, uv, 0); }\n"
      "float4 invar_tex0_lod(float2 uv, float lod) { return _t0.SampleLevel(_s, uv, lod); }\n"
      "float4 invar_tex1(float2 uv) { return _t1.SampleLevel(_s, uv, 0); }\n"
      "float4 invar_tex1_lod(float2 uv, float lod) { return _t1.SampleLevel(_s, uv, lod); }\n"
      "float4 invar_tex2(float2 uv) { return _t2.SampleLevel(_s, uv, 0); }\n"
      "float4 invar_tex2_lod(float2 uv, float lod) { return _t2.SampleLevel(_s, uv, lod); }\n"
      "float4 invar_tex3(float2 uv) { return _t3.SampleLevel(_s, uv, 0); }\n"
      "float4 invar_tex3_lod(float2 uv, float lod) { return _t3.SampleLevel(_s, uv, lod); }\n"
      "float2 _iv_v2(float x) { return float2(x, x); }\n"
      "float2 _iv_v2(float x, float y) { return float2(x, y); }\n"
      "float2 _iv_v2(float2 v) { return v; }\n"
      "float3 _iv_v3(float x) { return float3(x, x, x); }\n"
      "float3 _iv_v3(float x, float y, float z) { return float3(x, y, z); }\n"
      "float3 _iv_v3(float2 v, float z) { return float3(v, z); }\n"
      "float3 _iv_v3(float x, float2 v) { return float3(x, v); }\n"
      "float3 _iv_v3(float3 v) { return v; }\n"
      "float4 _iv_v4(float x) { return float4(x, x, x, x); }\n"
      "float4 _iv_v4(float x, float y, float z, float w) { return float4(x, y, z, w); }\n"
      "float4 _iv_v4(float2 v, float z, float w) { return float4(v, z, w); }\n"
      "float4 _iv_v4(float x, float2 v, float w) { return float4(x, v, w); }\n"
      "float4 _iv_v4(float x, float y, float2 v) { return float4(x, y, v); }\n"
      "float4 _iv_v4(float2 a, float2 b) { return float4(a, b); }\n"
      "float4 _iv_v4(float3 v, float w) { return float4(v, w); }\n"
      "float4 _iv_v4(float x, float3 v) { return float4(x, v); }\n"
      "float4 _iv_v4(float4 v) { return v; }\n"
      "float mix(float a, float b, float t) { return lerp(a, b, t); }\n"
      "float2 mix(float2 a, float2 b, float t) { return lerp(a, b, t); }\n"
      "float2 mix(float2 a, float2 b, float2 t) { return lerp(a, b, t); }\n"
      "float3 mix(float3 a, float3 b, float t) { return lerp(a, b, t); }\n"
      "float3 mix(float3 a, float3 b, float3 t) { return lerp(a, b, t); }\n"
      "float4 mix(float4 a, float4 b, float t) { return lerp(a, b, t); }\n"
      "float4 mix(float4 a, float4 b, float4 t) { return lerp(a, b, t); }\n"
      "float fract(float x) { return frac(x); }\n"
      "float2 fract(float2 x) { return frac(x); }\n"
      "float3 fract(float3 x) { return frac(x); }\n"
      "float4 fract(float4 x) { return frac(x); }\n"
      "float invar_mod(float x, float y) { return x - y * floor(x / y); }\n"
      "float2 invar_mod(float2 x, float y) { return x - y * floor(x / y); }\n"
      "float2 invar_mod(float2 x, float2 y) { return x - y * floor(x / y); }\n"
      "float3 invar_mod(float3 x, float y) { return x - y * floor(x / y); }\n"
      "float3 invar_mod(float3 x, float3 y) { return x - y * floor(x / y); }\n"
      "float4 invar_mod(float4 x, float y) { return x - y * floor(x / y); }\n"
      "float4 invar_mod(float4 x, float4 y) { return x - y * floor(x / y); }\n";
  static const char *kSuf =
      "\nfloat4 _invar_fs(float4 pos : SV_Position) : SV_Target {\n"
      "  return invar_frag(pos.xy / invar_res);\n"
      "}\n";
  size_t npre = strlen(kPre), nbody = strlen(sh->src), nsuf = strlen(kSuf);
  char *full = (char *)malloc(npre + nbody + nsuf + 1);
  if (!full) return 0;
  memcpy(full, kPre, npre);
  memcpy(full + npre, sh->src, nbody);
  memcpy(full + npre + nbody, kSuf, nsuf + 1);
  ID3DBlob *code = NULL, *err = NULL;
  HRESULT hr = D3DCompile(full, npre + nbody + nsuf, "invar_custom", NULL, NULL, "_invar_fs", "ps_4_0",
                          D3DCOMPILE_OPTIMIZATION_LEVEL1, 0, &code, &err);
  free(full);
  if (FAILED(hr) || !code) {
    if (err) {
      fprintf(stderr, "win_render: custom shader compile failed: %.*s\n", (int)err->GetBufferSize(),
              (const char *)err->GetBufferPointer());
      err->Release();
    } else if (sh == &capture_shader) {
      fprintf(stderr, "win_render: capture shader D3DCompile failed hr=0x%08lx\n", (unsigned long)hr);
    }
    if (code) code->Release();
    return 0;
  }
  if (err) err->Release();
  ID3D11PixelShader *out_ps = NULL;
  hr = dev->CreatePixelShader(code->GetBufferPointer(), code->GetBufferSize(), NULL, &out_ps);
  code->Release();
  if (FAILED(hr) || !out_ps) {
    if (sh == &capture_shader) {
      fprintf(stderr, "win_render: capture shader CreatePixelShader failed hr=0x%08lx\n", (unsigned long)hr);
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
    D3D11_BUFFER_DESC bd = {};
    bd.ByteWidth = (4 + 64) * sizeof(float);
    bd.Usage = D3D11_USAGE_DEFAULT;
    bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    HRESULT hr_cb = dev->CreateBuffer(&bd, NULL, &custom_cb);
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

  float udata[4 + 64];
  memset(udata, 0, sizeof udata);
  udata[0] = (float)pw;
  udata[1] = (float)ph;
  int32_t nu = n_uniforms > 64 ? 64 : n_uniforms;
  for (int32_t i = 0; i < nu; i++) udata[4 + i] = (float)uniforms[i];
  ctx->UpdateSubresource(custom_cb, 0, NULL, udata, 0, 0);

  ID3D11ShaderResourceView *in_srv[4] = {stand_srv, stand_srv, stand_srv, stand_srv};
  for (int32_t i = 0; i < nt; i++) {
    int32_t tid = tex_ids[i];
    if (tid <= 0) continue;
    ID3D11ShaderResourceView *s = tid > MB_LAYER_TEX ? mb_layer_srv(tid - MB_LAYER_TEX)
                                : tid > MB_STREAM_TEX ? (ID3D11ShaderResourceView *)mb_stream_srv(tid - MB_STREAM_TEX)
                                : (ID3D11ShaderResourceView *)mb_image_srv(tid);
    if (s) in_srv[i] = s;
  }

  if (capture) in_srv[0] = capture;
  D3D11_VIEWPORT vp = {0.0f, 0.0f, (float)pw, (float)ph, 0.0f, 1.0f};
  ctx->OMSetRenderTargets(1, &L->rt, NULL);
  ctx->RSSetViewports(1, &vp);
  ctx->RSSetState(raster);
  ctx->OMSetBlendState(NULL, NULL, 0xffffffff);
  ctx->IASetInputLayout(NULL);
  ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
  ctx->VSSetShader(pvs, NULL, 0);
  ctx->PSSetShader(sh->ps, NULL, 0);
  ctx->PSSetConstantBuffers(0, 1, &custom_cb);
  ctx->PSSetSamplers(0, 1, &sampler);
  ctx->PSSetShaderResources(0, 4, in_srv);
  ctx->Draw(3, 0);
  ctx->PSSetShaderResources(0, 4, nulls);
  if (rtv) ctx->OMSetRenderTargets(1, &rtv, NULL);
  else ctx->OMSetRenderTargets(0, NULL, NULL);
  if (mips) ctx->GenerateMips(L->srv);
  slots_invalidate_layer(target_layer_id);
  for (int k = 0; k < MB_WINS; k++) render_win_invalidate_layer(&render_wins[k]);
  off_ok = 0;
  return 1;
}

extern "C" int32_t mb_host_shader_run(int32_t shader_id, int32_t target_layer_id, int32_t pw, int32_t ph,
                                      const double *uniforms, int32_t n_uniforms, const int32_t *tex_ids, int32_t n_tex,
                                      int32_t flags) {
  if (!dev || !ctx || !pvs || shader_id <= 0 || target_layer_id <= 0 || pw <= 0 || ph <= 0) return 0;
  if (n_uniforms < 0 || (n_uniforms > 0 && !uniforms)) return 0;
  if (n_tex < 0 || (n_tex > 0 && !tex_ids)) return 0;
  int32_t nt = n_tex > 4 ? 4 : n_tex;
  int32_t target_tid = MB_LAYER_TEX + target_layer_id;
  for (int32_t i = 0; i < nt; i++) {
    if (tex_ids[i] == target_tid) return 0;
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
  if (!dev || !ctx || !pvs || !view || layer <= 0 || w <= 0 || h <= 0) {
    fprintf(stderr, "win_render: capture frame invalid state dev=%d ctx=%d pvs=%d view=%d layer=%d w=%d h=%d\n",
            dev != NULL, ctx != NULL, pvs != NULL, view != NULL, layer, w, h);
    return 0;
  }
  return win_custom_draw(&capture_shader, layer, w, h, &gain, 1, NULL, 0, mipmaps ? 2 : 0,
                         static_cast<ID3D11ShaderResourceView *>(view));
}

static int win_mesh_ensure_pipeline(void) {
  if (!dev) return 0;
  if (win_mesh_vs && win_mesh_ps && win_mesh_il && win_mesh_cb && win_mesh_rs &&
      win_mesh_blend[0] && win_mesh_blend[1] && win_mesh_blend[2] && win_mesh_blend[3] &&
      win_mesh_blend[4] && win_mesh_blend[5] && win_mesh_blend[6]) return 1;
  static const char *kMeshHLSL =
      "cbuffer MeshU : register(b0) {\n"
      "  float4 u_view;\n"
      "  float4 u_sel1;\n"
      "  float4 u_sel2;\n"
      "  float4 u_tintAlpha;\n"
      "  float4 u_params;\n"
      "};\n"
      "Texture2D uTex : register(t0);\n"
      "Texture2D uMaskTex : register(t1);\n"
      "SamplerState uSampler : register(s0);\n"
      "struct VSIn { float2 pos : POSITION; float2 uv : TEXCOORD0; };\n"
      "struct VSOut { float4 pos : SV_Position; float2 uv : TEXCOORD0; float2 scr : TEXCOORD1; };\n"
      "VSOut vs_main(VSIn inp) {\n"
      "  float2 p = float2((inp.pos.x - u_view.x) * u_view.z, -(inp.pos.y - u_view.y) * u_view.w);\n"
      "  VSOut o;\n"
      "  o.pos = float4(p, 0.0, 1.0);\n"
      "  o.uv = inp.uv;\n"
      "  o.scr = float2(p.x * 0.5 + 0.5, 0.5 - p.y * 0.5);\n"
      "  return o;\n"
      "}\n"
      "float4 ps_main(VSOut inp) : SV_Target {\n"
      "  float4 c = u_params.y > 0.5 ? uTex.Sample(uSampler, inp.uv) : float4(1.0, 1.0, 1.0, 1.0);\n"
      "  c = float4(c.rgb * u_tintAlpha.rgb, c.a);\n"
      "  float mode = u_params.x;\n"
      "  float alpha = u_tintAlpha.a;\n"
      "  if (mode > 1.5) {\n"
      "    float a = c.a * alpha;\n"
      "    return float4(a, a, a, a);\n"
      "  }\n"
      "  float f = 1.0;\n"
      "  float s1 = dot(u_sel1, float4(1.0, 1.0, 1.0, 1.0));\n"
      "  float s2 = dot(u_sel2, float4(1.0, 1.0, 1.0, 1.0));\n"
      "  if (s1 > 0.5 || s2 > 0.5) {\n"
      "    float4 m = uMaskTex.Sample(uSampler, saturate(inp.scr));\n"
      "    if (s1 > 0.5) f *= dot(m, u_sel1);\n"
      "    if (s2 > 0.5) f *= dot(m, u_sel2);\n"
      "  }\n"
      "  c *= alpha * f;\n"
      "  if (mode > 0.5) {\n"
      "    return float4(float3(1.0 - c.a, 1.0 - c.a, 1.0 - c.a) + c.rgb, 1.0);\n"
      "  }\n"
      "  return c;\n"
      "}\n";
  ID3DBlob *vsb = NULL, *psb = NULL, *err = NULL;
  ID3D11VertexShader *n_vs = NULL;
  ID3D11PixelShader *n_ps = NULL;
  ID3D11InputLayout *n_il = NULL;
  ID3D11Buffer *n_cb = NULL;
  ID3D11RasterizerState *n_rs = NULL;
  ID3D11BlendState *n_bl[7] = {NULL, NULL, NULL, NULL, NULL, NULL, NULL};
  int ok = 0;
  HRESULT hr = D3DCompile(kMeshHLSL, strlen(kMeshHLSL), "invar_mesh", NULL, NULL, "vs_main", "vs_4_0",
                          D3DCOMPILE_OPTIMIZATION_LEVEL1, 0, &vsb, &err);
  if (err) { err->Release(); err = NULL; }
  if (FAILED(hr) || !vsb) goto fail;
  hr = D3DCompile(kMeshHLSL, strlen(kMeshHLSL), "invar_mesh", NULL, NULL, "ps_main", "ps_4_0",
                  D3DCOMPILE_OPTIMIZATION_LEVEL1, 0, &psb, &err);
  if (err) { err->Release(); err = NULL; }
  if (FAILED(hr) || !psb) goto fail;
  hr = dev->CreateVertexShader(vsb->GetBufferPointer(), vsb->GetBufferSize(), NULL, &n_vs);
  if (FAILED(hr) || !n_vs) goto fail;
  hr = dev->CreatePixelShader(psb->GetBufferPointer(), psb->GetBufferSize(), NULL, &n_ps);
  if (FAILED(hr) || !n_ps) goto fail;
  static const D3D11_INPUT_ELEMENT_DESC il_desc[2] = {
      {"POSITION", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0},
      {"TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 8, D3D11_INPUT_PER_VERTEX_DATA, 0},
  };
  hr = dev->CreateInputLayout(il_desc, 2, vsb->GetBufferPointer(), vsb->GetBufferSize(), &n_il);
  if (FAILED(hr) || !n_il) goto fail;
  {
    D3D11_BUFFER_DESC cbd = {};
    cbd.ByteWidth = 20 * sizeof(float);
    cbd.Usage = D3D11_USAGE_DEFAULT;
    cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    if (FAILED(dev->CreateBuffer(&cbd, NULL, &n_cb)) || !n_cb) goto fail;
    D3D11_RASTERIZER_DESC rsd = {};
    rsd.FillMode = D3D11_FILL_SOLID;
    rsd.CullMode = D3D11_CULL_NONE;
    rsd.DepthClipEnable = TRUE;
    if (FAILED(dev->CreateRasterizerState(&rsd, &n_rs)) || !n_rs) goto fail;
    static const uint8_t kMaskBits[4] = {
        D3D11_COLOR_WRITE_ENABLE_RED,
        D3D11_COLOR_WRITE_ENABLE_GREEN,
        D3D11_COLOR_WRITE_ENABLE_BLUE,
        D3D11_COLOR_WRITE_ENABLE_ALPHA,
    };
    for (int i = 0; i < 7; i++) {
      D3D11_BLEND_DESC bd = {};
      D3D11_RENDER_TARGET_BLEND_DESC &b = bd.RenderTarget[0];
      b.BlendEnable = TRUE;
      b.RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
      if (i == 0) {
        b.SrcBlend = b.SrcBlendAlpha = D3D11_BLEND_ONE;
        b.DestBlend = b.DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
        b.BlendOp = b.BlendOpAlpha = D3D11_BLEND_OP_ADD;
      } else if (i == 1) {
        b.SrcBlend = D3D11_BLEND_DEST_COLOR;
        b.DestBlend = D3D11_BLEND_ZERO;
        b.BlendOp = D3D11_BLEND_OP_ADD;
        b.SrcBlendAlpha = D3D11_BLEND_ZERO;
        b.DestBlendAlpha = D3D11_BLEND_ONE;
        b.BlendOpAlpha = D3D11_BLEND_OP_ADD;
      } else if (i == 2) {
        b.SrcBlend = b.SrcBlendAlpha = D3D11_BLEND_ONE;
        b.DestBlend = b.DestBlendAlpha = D3D11_BLEND_ONE;
        b.BlendOp = b.BlendOpAlpha = D3D11_BLEND_OP_ADD;
      } else {
        b.SrcBlend = b.SrcBlendAlpha = D3D11_BLEND_ONE;
        b.DestBlend = b.DestBlendAlpha = D3D11_BLEND_ONE;
        b.BlendOp = b.BlendOpAlpha = D3D11_BLEND_OP_MAX;
        b.RenderTargetWriteMask = kMaskBits[i - 3];
      }
      if (FAILED(dev->CreateBlendState(&bd, &n_bl[i])) || !n_bl[i]) goto fail;
    }
  }
  ok = 1;
fail:
  if (vsb) vsb->Release();
  if (psb) psb->Release();
  if (!ok) {
    for (int i = 0; i < 7; i++) if (n_bl[i]) n_bl[i]->Release();
    if (n_rs) n_rs->Release();
    if (n_cb) n_cb->Release();
    if (n_il) n_il->Release();
    if (n_ps) n_ps->Release();
    if (n_vs) n_vs->Release();
    return 0;
  }
  if (win_mesh_vs) win_mesh_vs->Release();
  if (win_mesh_ps) win_mesh_ps->Release();
  if (win_mesh_il) win_mesh_il->Release();
  if (win_mesh_cb) win_mesh_cb->Release();
  if (win_mesh_rs) win_mesh_rs->Release();
  for (int i = 0; i < 7; i++) if (win_mesh_blend[i]) win_mesh_blend[i]->Release();
  win_mesh_vs = n_vs; win_mesh_ps = n_ps; win_mesh_il = n_il; win_mesh_cb = n_cb; win_mesh_rs = n_rs;
  for (int i = 0; i < 7; i++) win_mesh_blend[i] = n_bl[i];
  return 1;
}

static int win_mesh_f32_exact_int(float f, int32_t *out) {
  if (!(f == f) || f < -16777216.0f || f > 16777216.0f) return 0;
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
    if (t0 == target_tid || t1 == target_tid) return 0;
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
    if (!win_mesh_vb || vbytes > win_mesh_vb_cap) {
      if (win_mesh_vb) win_mesh_vb->Release();
      size_t cap = win_mesh_vb_cap ? win_mesh_vb_cap : 65536;
      while (cap < vbytes) cap *= 2;
      D3D11_BUFFER_DESC bd = {};
      bd.ByteWidth = (UINT)cap;
      bd.Usage = D3D11_USAGE_DYNAMIC;
      bd.BindFlags = D3D11_BIND_VERTEX_BUFFER;
      bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
      if (FAILED(dev->CreateBuffer(&bd, NULL, &win_mesh_vb)) || !win_mesh_vb) {
        win_mesh_vb = NULL; win_mesh_vb_cap = 0; return 0;
      }
      win_mesh_vb_cap = cap;
    }
    D3D11_MAPPED_SUBRESOURCE ms = {};
    if (FAILED(ctx->Map(win_mesh_vb, 0, D3D11_MAP_WRITE_DISCARD, 0, &ms))) return 0;
    memcpy(ms.pData, verts, vbytes);
    ctx->Unmap(win_mesh_vb, 0);
  }
  if (n_indices > 0) {
    size_t ibytes = (size_t)n_indices * sizeof(int32_t);
    if (!win_mesh_ib || ibytes > win_mesh_ib_cap) {
      if (win_mesh_ib) win_mesh_ib->Release();
      size_t cap = win_mesh_ib_cap ? win_mesh_ib_cap : 32768;
      while (cap < ibytes) cap *= 2;
      D3D11_BUFFER_DESC bd = {};
      bd.ByteWidth = (UINT)cap;
      bd.Usage = D3D11_USAGE_DYNAMIC;
      bd.BindFlags = D3D11_BIND_INDEX_BUFFER;
      bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
      if (FAILED(dev->CreateBuffer(&bd, NULL, &win_mesh_ib)) || !win_mesh_ib) {
        win_mesh_ib = NULL; win_mesh_ib_cap = 0; return 0;
      }
      win_mesh_ib_cap = cap;
    }
    D3D11_MAPPED_SUBRESOURCE ms = {};
    if (FAILED(ctx->Map(win_mesh_ib, 0, D3D11_MAP_WRITE_DISCARD, 0, &ms))) return 0;
    memcpy(ms.pData, indices, ibytes);
    ctx->Unmap(win_mesh_ib, 0);
  }

  D3D11_VIEWPORT vp = {0.0f, 0.0f, (float)pw, (float)ph, 0.0f, 1.0f};
  ctx->OMSetRenderTargets(1, &L->rt, NULL);
  ctx->RSSetViewports(1, &vp);
  ctx->RSSetState(win_mesh_rs);
  if (clear || fresh) {
    const float z[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    ctx->ClearRenderTargetView(L->rt, z);
  }
  if (n_cmds > 0 && n_verts > 0 && n_indices > 0) {
    UINT stride = 16, offset = 0;
    ctx->IASetInputLayout(win_mesh_il);
    ctx->IASetVertexBuffers(0, 1, &win_mesh_vb, &stride, &offset);
    ctx->IASetIndexBuffer(win_mesh_ib, DXGI_FORMAT_R32_UINT, 0);
    ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ctx->VSSetShader(win_mesh_vs, NULL, 0);
    ctx->PSSetShader(win_mesh_ps, NULL, 0);
    ctx->VSSetConstantBuffers(0, 1, &win_mesh_cb);
    ctx->PSSetConstantBuffers(0, 1, &win_mesh_cb);
    ctx->PSSetSamplers(0, 1, &sampler);
    int cur_blend = -1;
    for (int32_t i = 0; i < n_cmds; i++) {
      const float *c = cmds + (size_t)i * 24;
      int32_t io = (int32_t)c[0];
      int32_t ic = (int32_t)c[1];
      int32_t bv = (int32_t)c[2];
      if (ic < 3 || io < 0 || io + ic > n_indices || bv < 0 || bv >= n_verts) continue;
      int32_t t0 = (int32_t)c[3];
      int32_t t1 = (int32_t)c[4];
      int32_t bm = (int32_t)c[5];
      if (bm < 0 || bm > 6) bm = 0;
      float u[20];
      u[0] = c[8];  u[1] = c[9];  u[2] = c[10]; u[3] = c[11];
      u[4] = c[12]; u[5] = c[13]; u[6] = c[14]; u[7] = c[15];
      u[8] = c[16]; u[9] = c[17]; u[10] = c[18]; u[11] = c[19];
      u[12] = c[20]; u[13] = c[21]; u[14] = c[22]; u[15] = c[7];
      u[16] = c[6]; u[17] = t0 > 0 ? 1.0f : 0.0f; u[18] = 0.0f; u[19] = 0.0f;
      ctx->UpdateSubresource(win_mesh_cb, 0, NULL, u, 0, 0);
      ID3D11ShaderResourceView *srvs[2] = {stand_srv, stand_srv};
      if (t0 > 0) {
        ID3D11ShaderResourceView *s = t0 > MB_LAYER_TEX ? mb_layer_srv(t0 - MB_LAYER_TEX)
                                    : t0 > MB_STREAM_TEX ? (ID3D11ShaderResourceView *)mb_stream_srv(t0 - MB_STREAM_TEX)
                                    : (ID3D11ShaderResourceView *)mb_image_srv(t0);
        if (s) srvs[0] = s;
      }
      if (t1 > 0) {
        ID3D11ShaderResourceView *s = t1 > MB_LAYER_TEX ? mb_layer_srv(t1 - MB_LAYER_TEX)
                                    : t1 > MB_STREAM_TEX ? (ID3D11ShaderResourceView *)mb_stream_srv(t1 - MB_STREAM_TEX)
                                    : (ID3D11ShaderResourceView *)mb_image_srv(t1);
        if (s) srvs[1] = s;
      }
      ctx->PSSetShaderResources(0, 2, srvs);
      if (bm != cur_blend) {
        ctx->OMSetBlendState(win_mesh_blend[bm], NULL, 0xffffffff);
        cur_blend = bm;
      }
      ctx->DrawIndexed((UINT)ic, (UINT)io, (INT)bv);
    }
    ID3D11Buffer *null_vb[1] = {NULL};
    UINT zs = 0, zo = 0;
    ctx->IASetVertexBuffers(0, 1, null_vb, &zs, &zo);
    ctx->IASetIndexBuffer(NULL, DXGI_FORMAT_R32_UINT, 0);
  }
  ctx->PSSetShaderResources(0, 4, nulls);
  ctx->RSSetState(raster);
  if (rtv) ctx->OMSetRenderTargets(1, &rtv, NULL);
  else ctx->OMSetRenderTargets(0, NULL, NULL);
  slots_invalidate_layer(target_layer_id);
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
  if (tid <= 0 || !out) return 0;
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
    if (FAILED(hr) || q == 0) caps &= ~MB_GPU3D_CAP_MSAA_4X;
  }
  win_gpu3d_caps_cached = caps;
  win_gpu3d_caps_gen = cur_gen;
  return caps;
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

void mb_host_gpu3d_pipeline_destroy(int32_t id) {
  if (win_gpu3d_exec.dev <= 0) return;
  mb_gpu3d_exec_pipeline_destroy(&win_gpu3d_exec, id);
}

int32_t mb_host_gpu3d_pass_run(int32_t target_layer_id, int32_t phys_w, int32_t phys_h, int32_t target_flags,
                               const uint8_t *pass_bytes, int64_t pass_len) {
  if (target_layer_id <= 0 || phys_w <= 0 || phys_h <= 0 || !pass_bytes || pass_len <= 0) return 0;
  if (!win_gpu3d_ensure_ready()) return 0;

  int want_f16 = (target_flags & MB_GPU3D_TARGET_FLOAT16) != 0 ? 1 : 0;
  int has_depth = (target_flags & MB_GPU3D_TARGET_DEPTH) != 0 ? 1 : 0;
  int samples = (target_flags & MB_GPU3D_TARGET_MSAA_4X) ? 4 : 1;
  int mips = ((target_flags & MB_GPU3D_TARGET_MIPMAPS) != 0 && (phys_w > 1 || phys_h > 1)) ? 1 : 0;
  int gpu_fmt = want_f16 ? MB_GPU3D_FMT_RGBA16_FLOAT : MB_GPU3D_FMT_BGRA8_UNORM;
  int depth_fmt = has_depth ? MB_GPU3D_FMT_DEPTH24_STENCIL8 : MB_GPU3D_FMT_NONE;

  // Check if an existing layer texture matches; never hold `MBWinLayer *` across alloc/loss.
  ID3D11Texture2D *dst = NULL;
  ID3D11RenderTargetView *new_rt = NULL;
  ID3D11ShaderResourceView *dst_srv = NULL;
  int allocated_new = 0;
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
  mb_gpu3d_host_texture target_htex;
  memset(&target_htex, 0, sizeof(target_htex));
  target_htex.struct_size = (uint32_t)sizeof(target_htex);
  target_htex.texture = (void *)dst;
  target_htex.w = phys_w;
  target_htex.h = phys_h;
  target_htex.fmt = gpu_fmt;
  target_htex.levels = (int)td.MipLevels;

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

  if (allocated_new) {
    if (!win_layer_commit_3d(target_layer_id, phys_w, phys_h, want_f16, mips, dst, new_rt, dst_srv)) {
      win_layer_tex_dropped(target_layer_id);
      if (dst_srv) dst_srv->Release();
      if (new_rt) new_rt->Release();
      if (dst) dst->Release();
      return 0;
    }
  }
  slots_invalidate_layer(target_layer_id);
  for (int k = 0; k < MB_WINS; k++) render_win_invalidate_layer(&render_wins[k]);
  off_ok = 0;
  return 1;
}

void mb_host_gpu3d_reset(void) {
  win_gpu3d_teardown();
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
