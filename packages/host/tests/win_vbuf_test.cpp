// packages/host/native/win_render.cpp's per-window vertex-buffer, allocation-failure and dropped-frame tests on
// Windows (MSVC Developer Command Prompt, D3D11 WARP):
//   cl /nologo /EHsc /W3 /WX /D_CRT_SECURE_NO_WARNINGS /Ipackages\host\native packages\host\tests\win_vbuf_test.cpp ^
//     /Fe:win_vbuf_test.exe /link d3d11.lib d3dcompiler.lib dcomp.lib dwmapi.lib gdi32.lib user32.lib ^
//     windowscodecs.lib ole32.lib
//   win_vbuf_test.exe
// Verifies that D3D11 dynamic vertex buffer growth handles UINT_MAX overflow and CreateBuffer failures without
// leaving a dangling/NULL `vbuf` dereferenced by `ctx->Map` (0xC0000005), recovers cleanly on the next frame,
// isolates per-window vertex buffers across partial redraws (such as `mb_render_adaptive_step`) and
// `mb_render_pixels_of`, keeps shared glass caches alive while another open window still renders glass, that
// direct-draw Windows reports `mb_host_frames_dropped() == 0` while tracking per-window `last_presented`,
// that frame_late.h breaks a window's chain of frames as soon as it asks for no next one, and that a partial redraw
// leaves out on the CPU what cannot reach its parts yet draws exactly the pixels of a whole-frame redraw.
#define MB_NO_MOONBIT_H 1
#ifndef _CRT_SECURE_NO_WARNINGS
#define _CRT_SECURE_NO_WARNINGS
#endif
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d11.h>
#include <fcntl.h>
#include <io.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>
#include "hit_rects.h"
#include "win_backdrop.h"
#include "win_display_change.h"

static size_t test_out_bytes_len = 0;

static int fail_create_buffer_count = 0;
static HRESULT test_create_buffer(ID3D11Device *d, const D3D11_BUFFER_DESC *desc,
                                  const D3D11_SUBRESOURCE_DATA *init, ID3D11Buffer **out) {
  if (fail_create_buffer_count > 0) {
    fail_create_buffer_count--;
    *out = NULL;
    return E_OUTOFMEMORY;
  }
  return d->CreateBuffer(desc, init, out);
}
#define MB_WIN_CREATE_BUFFER(d, desc, init, out) test_create_buffer((d), (desc), (init), (out))

static int fail_map_vbuf_count = 0;
static HRESULT fail_map_vbuf_hr = E_OUTOFMEMORY;
static int map_vbuf_calls = 0;
static HRESULT test_map_vbuf(ID3D11DeviceContext *c, ID3D11Buffer *b, D3D11_MAPPED_SUBRESOURCE *m) {
  map_vbuf_calls++;
  if (fail_map_vbuf_count > 0) {
    fail_map_vbuf_count--;
    return fail_map_vbuf_hr;
  }
  return c->Map(b, 0, D3D11_MAP_WRITE_DISCARD, 0, m);
}
#define MB_WIN_MAP_VBUF(c, b, m) test_map_vbuf((c), (b), (m))

// level_tex's textures (glass levels, blur layers and pyramid, adaptive state) failed on purpose where
// test_level_fail says so (VRAM out)
static int (*test_level_fail)(const D3D11_TEXTURE2D_DESC *) = NULL;
static int test_level_fail_hits = 0;
static HRESULT test_create_level_tex(ID3D11Device *d, const D3D11_TEXTURE2D_DESC *desc, ID3D11Texture2D **out) {
  if (test_level_fail && test_level_fail(desc)) {
    test_level_fail_hits++;
    *out = NULL;
    return E_OUTOFMEMORY;
  }
  return d->CreateTexture2D(desc, NULL, out);
}
#define MB_WIN_CREATE_LEVEL_TEX(d, desc, out) test_create_level_tex((d), (desc), (out))

// a donor's capture as the bare words it serves bind it: how many hold it then (0: let go of, a dangling pointer)
static int test_donor_bound_calls = 0;
static int test_donor_bound_dead = 0;
static ULONG test_donor_bound_refs = 0;
static void test_donor_bound(ID3D11ShaderResourceView *srv) {
  test_donor_bound_calls++;
  srv->AddRef();
  test_donor_bound_refs = srv->Release();
  if (test_donor_bound_refs == 0) test_donor_bound_dead++;
}
#define MB_WIN_DONOR_BOUND(srv) test_donor_bound((srv))

// mb_render_init's QueryInterface(IDXGIDevice1) failed on purpose (a device a driver reset left half made)
static int fail_qi_dxgi_count = 0;
static HRESULT test_qi_dxgi(ID3D11Device *d, IDXGIDevice1 **out) {
  if (fail_qi_dxgi_count > 0) {
    fail_qi_dxgi_count--;
    *out = NULL;
    return E_NOINTERFACE;
  }
  return d->QueryInterface(__uuidof(IDXGIDevice1), (void **)out);
}
#define MB_WIN_QI_DXGI_DEVICE(d, out) test_qi_dxgi((d), (out))

// a window's own chain refused on purpose for this one window while set (make_own_chain)
static HWND own_chain_refused = NULL;
#define MB_WIN_OWN_CHAIN_REFUSED(hwnd) (own_chain_refused && (hwnd) == own_chain_refused)

static int dcomp_commit_calls = 0;
static HRESULT test_dcomp_commit(void *) {
  dcomp_commit_calls++;
  return S_OK;
}
#define MB_WIN_DCOMP_COMMIT(dc) test_dcomp_commit((dc))

// (a fence asked as many times as this says answers "still drawing" whatever the device has done: win_flight.h)
static int force_fence_busy_count = 0;
static ID3D11Texture2D *fence_never_maps = NULL;  // (a fence that is still drawing however often it is asked)
static HRESULT test_fence_map(ID3D11DeviceContext *c, ID3D11Texture2D *t, D3D11_MAPPED_SUBRESOURCE *m) {
  if (t && t == fence_never_maps) return DXGI_ERROR_WAS_STILL_DRAWING;
  if (force_fence_busy_count > 0) {
    force_fence_busy_count--;
    return DXGI_ERROR_WAS_STILL_DRAWING;
  }
  return c->Map(t, 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, m);
}
#define MB_WIN_FENCE_MAP(c, t, m) test_fence_map((c), (t), (m))

static int32_t test_atlas_gen = 0;
static uint64_t test_image_gen = 0;
static uint64_t test_image_free_gen = 0;
// what image 1 is drawn with (mb_image_srv): none, a picture not loaded yet, unless a test gives one
static ID3D11ShaderResourceView *test_image_srv_1 = NULL;

struct TestStreamHook {
  int vid;
  int sid;
  ID3D11ShaderResourceView *srv;
  uint64_t seq;
};
static TestStreamHook test_stream_hooks[24];
static int test_stream_hook_n = 0;
static int test_backdrop_sid = 0;

static void test_stream_hooks_reset(void) {
  test_stream_hook_n = 0;
  test_backdrop_sid = 0;
  memset(test_stream_hooks, 0, sizeof test_stream_hooks);
}

extern "C" {
size_t invar_test_array_length(const void *) { return test_out_bytes_len; }
const wchar_t *mb_win_env(const wchar_t *name) {
  static __declspec(thread) wchar_t buf[8][MAX_PATH * 2];
  static __declspec(thread) int slot = 0;
  wchar_t *dst = buf[(slot++) & 7];
  DWORD n = GetEnvironmentVariableW(name, dst, MAX_PATH * 2);
  if (n == 0 || n >= MAX_PATH * 2) return NULL;
  return dst;
}
const wchar_t *mb_win_app_id(void) { return L""; }
const wchar_t *mb_win_data_said(void) { return L""; }
int mb_win_data_dir_only(void) { return 0; }
static int test_request_frame_calls = 0;
static int test_wake_after_calls = 0;
static double test_last_wake_ms = -1.0;
// (the window in place, as win_app.c's win_active, and the one the last wake was filed under)
static int test_win_active = 0;
static int test_last_wake_win = -1;
static int test_image_lost_calls = 0;
static int test_image_restored_calls = 0;
static int test_stream_lost_calls = 0;
static int test_stream_restored_calls = 0;
static int test_views_lost_calls = 0;
static int test_views_restored_calls = 0;
void mb_host_request_frame(void) { test_request_frame_calls++; }
void mb_host_wake_now(void) {}
void mb_host_wake_after(double ms) {
  test_wake_after_calls++;
  test_last_wake_ms = ms;
  test_last_wake_win = test_win_active;
}
// (a window alone woken: a strict surface's next try for its composed chain, win_chain_wait.h)
static int test_wake_window_calls = 0;
static int test_wake_window_last_wid = -1;
static double test_wake_window_last_ms = -1.0;
void mb_host_wake_window_after(int wid, double ms) {
  test_wake_window_calls++;
  test_wake_window_last_wid = wid;
  test_wake_window_last_ms = ms;
}
void mb_image_device_lost(void) { test_image_lost_calls++; }
void mb_image_device_restored(void) { test_image_restored_calls++; }
void mb_stream_device_lost(void) { test_stream_lost_calls++; }
void mb_stream_device_restored(void) { test_stream_restored_calls++; }
void mb_views_device_lost(void) { test_views_lost_calls++; }
void mb_views_device_restored(void) { test_views_restored_calls++; }
void *mb_image_srv(int id) { return id == 1 ? (void *)test_image_srv_1 : NULL; }
uint64_t mb_image_generation(void) { return test_image_gen; }
uint64_t mb_image_free_generation(void) { return test_image_free_gen; }
void *mb_stream_srv(int id) {
  for (int i = 0; i < test_stream_hook_n; i++) {
    if (test_stream_hooks[i].sid == id) return test_stream_hooks[i].srv;
  }
  return NULL;
}
uint64_t mb_stream_frame_seq(int id) {
  for (int i = 0; i < test_stream_hook_n; i++) {
    if (test_stream_hooks[i].sid == id) return test_stream_hooks[i].seq;
  }
  return 0;
}
int32_t mb_stream_is_backdrop_only(int32_t id) { return id > 0 && id == test_backdrop_sid; }
void mb_text_set_scale(double) {}
void mb_text_flush_ahead(void) {}
int32_t mb_atlas_gen_now(void) { return test_atlas_gen; }
void mb_atlas_lost(void) { test_atlas_gen++; }
int mb_views_count(void) { return 0; }
int mb_views_stream_of(int vid) {
  for (int i = 0; i < test_stream_hook_n; i++) {
    if (test_stream_hooks[i].vid == vid) return test_stream_hooks[i].sid;
  }
  return 0;
}
void mb_views_draw_under(uint8_t *, int, int, double) {}
double mb_app_scale(void) { return 1.0; }
}

#include "win_reveal.h"
#include "win_suspend.h"
static double test_present_time_ms = 0.0;
#define MB_WIN_TEST_PRESENT_TIME_MS test_present_time_ms
// The compositor's refresh period as a case says it (never the machine's own), its beats waited for counted.
#include <dwmapi.h>
static double test_dwm_period_ms = 16.67;
// What was asked of the system and waited for, in order: T the compositor's timing, F its next beat, R a timer's rest.
static char test_waits[64];
static void test_waited(char what) {
  size_t n = strlen(test_waits);
  if (n + 1 < sizeof test_waits) test_waits[n] = what, test_waits[n + 1] = 0;
}
static double test_dwm_vblank_ms = 0.0;
static HRESULT test_dwm_timing(DWM_TIMING_INFO *ti) {
  test_waited('T');
  LARGE_INTEGER f;
  QueryPerformanceFrequency(&f);
  ti->qpcRefreshPeriod = (QPC_TIME)(test_dwm_period_ms * (double)f.QuadPart / 1000.0 + 0.5);
  ti->qpcVBlank = (QPC_TIME)(test_dwm_vblank_ms * (double)f.QuadPart / 1000.0 + 0.5);
  ti->rateRefresh.uiNumerator = (UINT32)(1000000.0 / test_dwm_period_ms + 0.5);
  ti->rateRefresh.uiDenominator = 1000;
  return S_OK;
}
static int test_dwm_flushes = 0;
static HRESULT test_dwm_flush(void) {
  test_dwm_flushes++;
  test_waited('F');
  return DwmFlush();
}
static BOOL test_set_timer(HANDLE h, const LARGE_INTEGER *due) {
  test_waited('R');
  return SetWaitableTimer(h, due, 0, NULL, NULL, FALSE);
}
#define MB_WIN_DWM_TIMING(ti) test_dwm_timing((ti))
#define MB_WIN_DWM_FLUSH() test_dwm_flush()
// The display each window is on, where a case plays them (0: the machine's own): 1 the primary, whose beat is
// test_dwm_period_ms, 2 another of test_other_ms, its rate's askings counted.
static int test_on_display[2] = {0, 0};
static double test_other_ms = 0.0;
static int test_rate_asked = 0;
static HMONITOR test_monitor_of(HWND h) {
  uintptr_t k = (uintptr_t)h - 1;
  return k < 2 && test_on_display[k] ? (HMONITOR)(uintptr_t)test_on_display[k]
                                     : MonitorFromWindow(h, MONITOR_DEFAULTTONEAREST);
}
static int test_other_partial;
static double win_monitor_refresh_ms(HMONITOR mon, int *partial);
static double test_monitor_refresh_ms(HMONITOR mon, int *partial) {
  if ((uintptr_t)mon > 2) return win_monitor_refresh_ms(mon, partial);
  test_rate_asked++;
  if (partial) *partial = (uintptr_t)mon == 2 ? test_other_partial : 0;
  return (uintptr_t)mon == 2 ? test_other_ms : 0.0;
}
#define MB_WIN_MONITOR_OF(h) test_monitor_of(h)
#define MB_WIN_MONITOR_REFRESH_MS(mon, partial) test_monitor_refresh_ms((mon), (partial))
#include <d3d11_1.h>
struct AppliedClip {
  void *clip;
  float l, t, r, b, radius;
  int mode;
};
static AppliedClip first_clip, last_clip;
static int clips_applied;
static void record_clip(void *clip, float l, float t, float r, float b, float radius, int mode) {
  last_clip = {clip, l, t, r, b, radius, mode};
  if (!clips_applied++) first_clip = last_clip;
}
#define MB_WIN_PANEL_CLIP_APPLIED record_clip
#define SetWaitableTimer(h, due, ...) test_set_timer((h), (due))
#include "win_render.cpp"
#undef SetWaitableTimer
#include "embed_receipt.h"
#include "frame_late.h"

static int failed = 0;
#define CHECK(c)                                                         \
  do {                                                                   \
    if (!(c)) {                                                          \
      printf("%s:%d: failed: %s\n", __FILE__, __LINE__, #c);             \
      fflush(stdout);                                                    \
      failed = 1;                                                        \
    }                                                                    \
  } while (0)

// A window's frames in flight (win_flight.h) as a case needs them: none (the device idle as far as the window goes),
// drawn as the device says (each fence mapped, never flushed here: a fence the renderer left unsubmitted fails by
// time), or one in flight that answers "still drawing" once.
static void fence_clear(RenderWin *w) { w->fence_head = w->fence_n = 0; }
static int fence_drain(RenderWin *w) {
  for (int spin = 0; spin < 5000; spin++) {
    if (win_fence_poll(w) == 0) return 1;
    Sleep(1);
  }
  return 0;
}
static void fence_busy(RenderWin *w) {
  RenderWin *back = rw;
  rw = w;
  if (!w->fence_n) win_fence_mark(w, 1);
  rw = back;
  force_fence_busy_count = 1;
}

// The beat a round of frames waits for, one owed, the last one `beats_ago` of `period_ms` ago: how many times the
// compositor's own was waited for. (Periods of seconds: a test thread held up changes no answer.)
static int pace_flushes(double period_ms, double beats_ago) {
  double was = test_dwm_period_ms;
  int flushes0 = test_dwm_flushes;
  test_dwm_period_ms = period_ms;
  pace_let_go(win_now_qpc_ms() - period_ms * beats_ago);
  pace_owed = 1;
  render_pace_beats(1, 1);
  test_dwm_period_ms = was;
  return test_dwm_flushes - flushes0;
}

static void fill_rect_instances(float *inst, int count) {
  memset(inst, 0, (size_t)count * MB_INST * sizeof(float));
  for (int i = 0; i < count; i++) {
    float *p = inst + (size_t)i * MB_INST;
    p[0] = (float)(i % 32);
    p[1] = (float)(i / 32);
    p[2] = 8.0f;
    p[3] = 8.0f;
    p[8] = 0.2f;
    p[9] = 0.4f;
    p[10] = 0.8f;
    p[11] = 1.0f;
    p[16] = -1e9f;
    p[17] = -1e9f;
    p[18] = 1e9f;
    p[19] = 1e9f;
  }
}

// Direct-draw Windows reports mb_host_frames_dropped() == 0 (matching Linux gles_render.h; real GPU duration is
// tracked by D3D11 timestamp queries and missed paced frames by frame_late.h), while win_record_present_stats()
// tracks per-window visible presentation status (S_OK vs DXGI_STATUS_OCCLUDED / failure).
// How smooth both rounded rects' corners are reach the GPU as snorm16 pairs in 28-31 (vs_4_0's 16 inputs), as GLSL's
// packSnorm2x16 packs them: -1, 0 and 1 exact, the rest within half a step, out of range clamped; all else as it was.
static void test_pack_rs_ors(void) {
  CHECK(win_pack_snorm2x16(0.0f, 0.0f) == 0u);
  CHECK(win_pack_snorm2x16(1.0f, -1.0f) == (0x7FFFu | (0x8001u << 16)));
  CHECK(win_pack_snorm2x16(-1.0f, 1.0f) == (0x8001u | (0x7FFFu << 16)));
  CHECK(win_pack_snorm2x16(2.0f, -3.0f) == win_pack_snorm2x16(1.0f, -1.0f));
  CHECK(win_pack_snorm2x16(0.6f, 0.0f) == (uint32_t)lroundf(0.6f * 32767.0f));
  float src[2 * MB_INST], dst[2 * MB_INST];
  for (int i = 0; i < 2 * MB_INST; i++) src[i] = (float)i * 0.25f;
  for (int j = 0; j < 4; j++) {
    src[MB_INST + 28 + j] = j == 0 ? -1.0f : j == 1 ? 0.0f : j == 2 ? 0.6f : 1.0f;
    src[MB_INST + 48 + j] = j == 0 ? 1.0f : j == 1 ? 0.6f : j == 2 ? 0.0f : -1.0f;
  }
  win_pack_insts(dst, src, 2);
  for (int k = 0; k < 2; k++) {
    for (int i = 0; i < MB_INST; i++) {
      if (i >= 28 && i < 32) continue;
      CHECK(dst[k * MB_INST + i] == src[k * MB_INST + i]);
    }
  }
  for (int j = 0; j < 4; j++) {
    uint32_t u;
    memcpy(&u, &dst[MB_INST + 28 + j], sizeof(u));
    float rs = (float)(int16_t)(u & 0xFFFFu) / 32767.0f, ors = (float)(int16_t)(u >> 16) / 32767.0f;
    CHECK(fabsf(rs - src[MB_INST + 28 + j]) <= 0.5f / 32767.0f);
    CHECK(fabsf(ors - src[MB_INST + 48 + j]) <= 0.5f / 32767.0f);
  }
}

static void test_present_stats_logic(void) {
  render_win_fresh(&render_wins[0]);
  render_win_fresh(&render_wins[1]);
  RenderWin *saved = rw;
  rw = &render_wins[0];
  CHECK(win_record_present_stats(S_OK) == 1);
  CHECK(mb_render_last_presented(0) == 1);
  CHECK(win_record_present_stats(DXGI_STATUS_OCCLUDED) == 0);
  CHECK(mb_render_last_presented(0) == 0);
  CHECK(win_record_present_stats(E_FAIL) == 0);
  CHECK(mb_render_last_presented(0) == 0);
  rw = &render_wins[1];
  CHECK(win_record_present_stats(S_OK) == 1);
  CHECK(mb_render_last_presented(1) == 1);
  CHECK(mb_render_last_presented(0) == 0);
  CHECK(mb_host_frames_dropped() == 0);
  rw = saved;
  render_win_fresh(&render_wins[0]);
  render_win_fresh(&render_wins[1]);
}

static void test_frame_late_logic(void) {
  const double p60 = 1000.0 / 60.0;
  // Multi-window independent last_begin: window A continuous late by 1 beat, window B fresh/idle.
  double win_a_last = -1.0, win_b_last = -1.0;
  CHECK(mb_frame_late_from_begin(win_a_last, 100.0, p60, 0) == 0.0);
  win_a_last = mb_frame_late_next(1, 100.0);
  // Window B draws while idle (want_next = 0) -> does not affect window A.
  CHECK(mb_frame_late_from_begin(win_b_last, 105.0, p60, 0) == 0.0);
  win_b_last = mb_frame_late_next(0, 105.0);
  CHECK(win_b_last == -1.0);
  // Window A's next continuous frame arrives 33.33ms later (1 beat late) -> late > 0.
  double late_a = mb_frame_late_from_begin(win_a_last, 133.333, p60, 0);
  CHECK(late_a > 15.0 && late_a < 18.0);
  // Settle gap: window A stops asking for next app frame (want_next = 0), 100ms later next app frame has frame_late == 0.
  win_a_last = mb_frame_late_next(0, 133.333);
  CHECK(win_a_last == -1.0);
  CHECK(mb_frame_late_from_begin(win_a_last, 233.333, p60, 0) == 0.0);
  // Scripted / away always 0.
  CHECK(mb_frame_late_from_begin(100.0, 200.0, p60, 1) == 0.0);
  // Target-based helper (iOS).
  CHECK(mb_frame_late_from_target(-1.0, 200.0) == 0.0);
  CHECK(mb_frame_late_from_target(100.0, 100.0) == 0.0);
  CHECK(mb_frame_late_from_target(100.0, 116.67) > 16.0);
  // Dead band: display link / DwmFlush jitter at or under MB_FRAME_LATE_DEADBAND_MS is 0, lateness past it is whole.
  static const double jitter[] = {0.0, 0.25, 0.5};
  for (double x : jitter) {
    CHECK(mb_frame_late_from_begin(100.0, 110.0 + x, 10.0, 0) == 0.0);
    CHECK(mb_frame_late_from_target(100.0, 100.0 + x) == 0.0);
  }
  static const double late[] = {0.51, 1.0, 16.67};
  for (double x : late) {
    CHECK(fabs(mb_frame_late_from_begin(100.0, 110.0 + x, 10.0, 0) - x) < 1e-9);
    CHECK(fabs(mb_frame_late_from_target(100.0, 100.0 + x) - x) < 1e-9);
  }
}

static void fill_p0_rect(float *p, double x, double y, double w, double h, double kind, double r, double g, double b,
                         double a, double grp) {
  memset(p, 0, MB_INST * sizeof(float));
  p[0] = (float)x;
  p[1] = (float)y;
  p[2] = (float)w;
  p[3] = (float)h;
  p[5] = (float)kind;
  p[8] = (float)r;
  p[9] = (float)g;
  p[10] = (float)b;
  p[11] = (float)a;
  p[16] = -1e9f;
  p[17] = -1e9f;
  p[18] = 1e9f;
  p[19] = 1e9f;
  p[20] = (float)grp;
}

// `off_target` (w × h) read back whole as BGRA rows; NULL on a size mismatch or failure. Freed by the caller.
static uint8_t *read_offscreen_bgra(int w, int h) {
  if (!dev || !ctx || !off_target) return NULL;
  D3D11_TEXTURE2D_DESC td = {};
  off_target->GetDesc(&td);
  if ((int)td.Width != w || (int)td.Height != h) return NULL;
  td.Usage = D3D11_USAGE_STAGING;
  td.BindFlags = 0;
  td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
  td.MiscFlags = 0;
  ID3D11Texture2D *staging = NULL;
  if (FAILED(dev->CreateTexture2D(&td, NULL, &staging))) return NULL;
  ctx->CopyResource(staging, off_target);
  D3D11_MAPPED_SUBRESOURCE m = {};
  uint8_t *out = NULL;
  if (SUCCEEDED(ctx->Map(staging, 0, D3D11_MAP_READ, 0, &m))) {
    out = (uint8_t *)malloc((size_t)w * (size_t)h * 4u);
    if (out) {
      for (int y = 0; y < h; y++) {
        memcpy(out + (size_t)y * (size_t)w * 4u, (const uint8_t *)m.pData + (size_t)y * (size_t)m.RowPitch,
               (size_t)w * 4u);
      }
    }
    ctx->Unmap(staging, 0);
  }
  staging->Release();
  return out;
}

static int bgra_diff_bytes(const uint8_t *a, const uint8_t *b, int w, int h) {
  if (!a || !b) return -1;
  int n = 0;
  for (size_t i = 0; i < (size_t)w * (size_t)h * 4u; i++) {
    if (a[i] != b[i]) n++;
  }
  return n;
}

// encode_rects(): a partial redraw leaves out, on the CPU, the instances and the lens (kind 8) that cannot reach the
// part being drawn, uploads the path segments once for all its parts, and draws (on WARP) exactly the pixels a
// whole-frame redraw of the same scene does.
static void test_partial_redraw_cull(void) {
  const int W = 128, H = 128;
  const double saved_vw = vw, saved_vh = vh, saved_vscale = vscale;
  const int saved_fb_w = fb_w, saved_fb_h = fb_h;
  vw = (double)W;
  vh = (double)H;
  vscale = 1.0;
  fb_w = W;
  fb_h = H;
  const int N_GRID = 180;
  const int TOTAL = N_GRID + 5;  // 180 rects + 1 frosted glass + 1 lens (head + child) + 1 path + 1 segment
  float *sc = (float *)calloc((size_t)TOTAL * MB_INST, sizeof(float));
  CHECK(sc != NULL);
  if (!sc) return;
  int idx = 0;
  // 180 small rects over the whole 128 x 128 target, most of them outside the parts drawn below.
  for (int i = 0; i < N_GRID; i++) {
    int col = i % 15;
    int row = i / 15;
    fill_p0_rect(sc + (size_t)idx * MB_INST, 4.0 + (double)col * 8.0, 4.0 + (double)row * 10.0, 6.0, 6.0, 0.0,
                 0.15 + 0.05 * (col % 10), 0.25 + 0.04 * (row % 10), 0.70, 1.0, 0.0);
    idx++;
  }
  // Frosted glass panel over x = [8, 88], y = [8, 32] (blur 1: its capture [3, 93] x [3, 37]).
  int glass_idx = idx++;
  fill_p0_rect(sc + (size_t)glass_idx * MB_INST, 8.0, 8.0, 80.0, 24.0, 5.0, 0.9, 0.9, 0.95, 0.35, -590.0);
  sc[(size_t)glass_idx * MB_INST + 6] = 1.0;
  sc[(size_t)glass_idx * MB_INST + 7] = 1.0;
  sc[(size_t)glass_idx * MB_INST + 15] = 1.0;
  // Lens (kind 8) at the bottom right (84, 84, 36, 36) with one child rect.
  int lens_idx = idx++;
  fill_p0_rect(sc + (size_t)lens_idx * MB_INST, 84.0, 84.0, 36.0, 36.0, 8.0, 1.0, 1.0, 1.0, 1.0, 0.0);
  sc[(size_t)lens_idx * MB_INST + 7] = 2.0;
  sc[(size_t)lens_idx * MB_INST + 12] = 1.0;
  sc[(size_t)lens_idx * MB_INST + 15] = 1.0;
  int lens_child = idx++;
  fill_p0_rect(sc + (size_t)lens_child * MB_INST, 92.0, 92.0, 20.0, 20.0, 0.0, 0.95, 0.35, 0.15, 1.0, 0.0);
  // Filled path (kind 11) at the bottom left (16, 88, 24, 24) and its segment (kind 12) at the end.
  int path_idx = idx++;
  fill_p0_rect(sc + (size_t)path_idx * MB_INST, 16.0, 88.0, 24.0, 24.0, 11.0, 0.90, 0.80, 0.20, 1.0, 0.0);
  sc[(size_t)path_idx * MB_INST + 4] = 0.0;
  sc[(size_t)path_idx * MB_INST + 12] = 0.0;
  sc[(size_t)path_idx * MB_INST + 13] = 4.0;
  int seg_idx = idx++;
  float *sd = sc + (size_t)seg_idx * MB_INST;
  sd[5] = 12.0;
  sd[0] = 0.0; sd[1] = 0.0; sd[2] = 1.0; sd[3] = 0.0;
  sd[8] = 1.0; sd[9] = 0.0; sd[10] = 1.0; sd[11] = 1.0;
  sd[12] = 1.0; sd[13] = 1.0; sd[14] = 0.0; sd[15] = 1.0;
  sd[16] = 0.0; sd[17] = 1.0; sd[18] = 0.0; sd[19] = 0.0;
  CHECK(idx == TOTAL);

  // Whole frame first: everything submitted, the lens drawn.
  off_ok = 0;
  dirty_told = dirty_whole = dirty_n = 0;
  CHECK(submit(sc, TOTAL, 0.10, 0.15, 0.20) == 1);
  int full_submitted = d3d_passes.encode_inst_submitted;
  CHECK(full_submitted >= N_GRID);
  CHECK(d3d_passes.encode_lens_drawn == 1);

  // The path's color changed; two parts drawn again: the glass panel's whole capture (a part meeting glass holds
  // it whole, @damage) and the path. The lens and the right-hand rects are outside both.
  sc[(size_t)path_idx * MB_INST + 8] = 0.20f;
  sc[(size_t)path_idx * MB_INST + 9] = 0.90f;
  sc[(size_t)path_idx * MB_INST + 10] = 0.45f;
  mb_host_render_dirty(0.0, 0.0, 96.0, 40.0);
  mb_host_render_dirty(12.0, 84.0, 32.0, 32.0);
  int np = 0;
  CHECK(submit(sc, TOTAL, 0.10, 0.15, 0.20, &np) == 1);
  CHECK(np == 2);
  int partial_submitted = d3d_passes.encode_inst_submitted;
  int lens_after_cull = d3d_passes.encode_lens_drawn;
  uint8_t *px_partial = read_offscreen_bgra(W, H);

  // The same scene drawn whole, the reference.
  off_ok = 0;
  dirty_told = dirty_whole = dirty_n = 0;
  CHECK(submit(sc, TOTAL, 0.10, 0.15, 0.20) == 1);
  CHECK(d3d_passes.encode_inst_submitted == full_submitted);
  uint8_t *px_ref = read_offscreen_bgra(W, H);
  CHECK(px_partial != NULL && px_ref != NULL);
  int diff_bytes = bgra_diff_bytes(px_partial, px_ref, W, H);
  printf("win_vbuf: partial redraw full_sub=%d part_sub=%d lens_drawn=%d diff_bytes=%d\n",
         full_submitted, partial_submitted, lens_after_cull, diff_bytes);
  CHECK(lens_after_cull == 0);
  // Not culled, two parts would submit about twice the whole frame's instances; culled, fewer than it once.
  CHECK(partial_submitted < full_submitted);
  CHECK(diff_bytes == 0);
  free(px_partial);

  // Three parts, one of them over the lens: the lens drawn (once), the same pixels.
  mb_host_render_dirty(100.0, 4.0, 20.0, 20.0);
  mb_host_render_dirty(80.0, 80.0, 44.0, 44.0);
  mb_host_render_dirty(40.0, 50.0, 16.0, 16.0);
  CHECK(submit(sc, TOTAL, 0.10, 0.15, 0.20, &np) == 1);
  CHECK(np == 3);
  int three_lens = d3d_passes.encode_lens_drawn;
  int three_submitted = d3d_passes.encode_inst_submitted;
  uint8_t *px_three = read_offscreen_bgra(W, H);
  int diff_three = bgra_diff_bytes(px_three, px_ref, W, H);
  printf("win_vbuf: partial redraw 3 parts part_sub=%d lens_drawn=%d diff_bytes=%d\n",
         three_submitted, three_lens, diff_three);
  CHECK(three_lens == 1);
  CHECK(three_submitted < full_submitted);
  CHECK(diff_three == 0);
  free(px_three);
  free(px_ref);

  free(sc);

  // A lens is culled by its head, the one instance it draws onto the target: lens A's head is in a part while its
  // child reaches far left (x = -3000, past the 2048-pixel lens target, so the target's own span ends left of x = 0),
  // and it is still drawn. Lens B is outside every part, but the adaptive ink line after it (before any glass or lens)
  // reads the backdrop and glass state lens B leaves bound, so lens B is drawn too. Both: the same pixels as whole.
  {
    const int LT = 7;
    float *lc = (float *)calloc((size_t)LT * MB_INST, sizeof(float));
    CHECK(lc != NULL);
    if (lc) {
      // 0: frosted glass at the top, outside every part (its capture [3, 43] x [-1, 21])
      fill_p0_rect(lc, 8.0, 4.0, 30.0, 12.0, 5.0, 0.9, 0.9, 0.95, 0.35, -591.0);
      lc[6] = 1.0;
      lc[7] = 1.0;
      lc[15] = 1.0;
      // 1-2: lens A, head (40, 40, 30, 30), rotated child (-3000, 45, 3020, 10) so it exercises the fallback
      // union-bounds path whose 2048-pixel lens target ends strictly left of x = 0 while head stays inside the part
      fill_p0_rect(lc + 1 * MB_INST, 40.0, 40.0, 30.0, 30.0, 8.0, 1.0, 1.0, 1.0, 1.0, 0.0);
      lc[1 * MB_INST + 7] = 2.0;
      lc[1 * MB_INST + 12] = 1.0;
      lc[1 * MB_INST + 14] = 1.0;
      lc[1 * MB_INST + 15] = 1.0;
      fill_p0_rect(lc + 2 * MB_INST, -3000.0, 45.0, 3020.0, 10.0, 0.0, 0.95, 0.35, 0.15, 1.0, 0.0);
      lc[2 * MB_INST + 32] = 0.001f;
      // 3-4: lens B, head (96, 96, 24, 24), child (100, 100, 16, 16)
      fill_p0_rect(lc + 3 * MB_INST, 96.0, 96.0, 24.0, 24.0, 8.0, 1.0, 1.0, 1.0, 1.0, 0.0);
      lc[3 * MB_INST + 7] = 2.0;
      lc[3 * MB_INST + 12] = 1.0;
      lc[3 * MB_INST + 15] = 1.0;
      fill_p0_rect(lc + 4 * MB_INST, 100.0, 100.0, 16.0, 16.0, 0.0, 0.20, 0.85, 0.30, 1.0, 0.0);
      // 5: dark adaptive ink line (kind 10, slot 23 > 0) at (20, 104, 40, 8), drawn after lens B
      fill_p0_rect(lc + 5 * MB_INST, 20.0, 104.0, 40.0, 8.0, 10.0, 0.10, 0.10, 0.10, 1.0, 0.0);
      lc[5 * MB_INST + 4] = 2.0;
      lc[5 * MB_INST + 12] = 0.0;
      lc[5 * MB_INST + 13] = 0.5;
      lc[5 * MB_INST + 14] = 1.0;
      lc[5 * MB_INST + 15] = 0.5;
      lc[5 * MB_INST + 21] = 40.0;
      lc[5 * MB_INST + 22] = 108.0;
      lc[5 * MB_INST + 23] = 6.0;
      // 6: a plain rect inside the line's part
      fill_p0_rect(lc + 6 * MB_INST, 24.0, 100.0, 8.0, 8.0, 0.0, 0.85, 0.55, 0.20, 1.0, 0.0);

      off_ok = 0;
      dirty_told = dirty_whole = dirty_n = 0;
      CHECK(submit(lc, LT, 0.60, 0.62, 0.66) == 1);
      CHECK(d3d_passes.encode_lens_drawn == 2);
      lc[6 * MB_INST + 9] = 0.75;
      mb_host_render_dirty(30.0, 30.0, 50.0, 50.0);
      mb_host_render_dirty(14.0, 100.0, 48.0, 16.0);
      int lnp = 0;
      CHECK(submit(lc, LT, 0.60, 0.62, 0.66, &lnp) == 1);
      CHECK(lnp == 2);
      int lens_partial = d3d_passes.encode_lens_drawn;
      uint8_t *lp = read_offscreen_bgra(W, H);
      off_ok = 0;
      dirty_told = dirty_whole = dirty_n = 0;
      CHECK(submit(lc, LT, 0.60, 0.62, 0.66) == 1);
      uint8_t *lr = read_offscreen_bgra(W, H);
      int diff_lens = bgra_diff_bytes(lp, lr, W, H);
      printf("win_vbuf: partial redraw lens head/adaptive lens_drawn=%d diff_bytes=%d\n", lens_partial, diff_lens);
      CHECK(lens_partial == 2);
      CHECK(diff_lens == 0);
      free(lp);
      free(lr);
      free(lc);
    }
  }
  vw = saved_vw;
  vh = saved_vh;
  vscale = saved_vscale;
  fb_w = saved_fb_w;
  fb_h = saved_fb_h;
}

static ID3D11ShaderResourceView *make_bgra_srv(int w, int h, const uint8_t *bgra, ID3D11Texture2D **out_tex) {
  *out_tex = NULL;
  if (!dev || w <= 0 || h <= 0 || !bgra) return NULL;
  D3D11_TEXTURE2D_DESC td = {};
  td.Width = (UINT)w;
  td.Height = (UINT)h;
  td.MipLevels = 1;
  td.ArraySize = 1;
  td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
  td.SampleDesc.Count = 1;
  td.Usage = D3D11_USAGE_IMMUTABLE;
  td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
  D3D11_SUBRESOURCE_DATA init = {};
  init.pSysMem = bgra;
  init.SysMemPitch = (UINT)(w * 4);
  ID3D11Texture2D *tex = NULL;
  if (FAILED(dev->CreateTexture2D(&td, &init, &tex)) || !tex) return NULL;
  ID3D11ShaderResourceView *srv = NULL;
  if (FAILED(dev->CreateShaderResourceView(tex, NULL, &srv)) || !srv) {
    tex->Release();
    return NULL;
  }
  *out_tex = tex;
  return srv;
}

// Bare adaptive words (slot 23 below 0, glass_damage.h mb_bare_text_box) inked over what is behind their whole box and
// held over time (veil_tex, fveil), read from a donor's capture (the scroll edge before a liquid capsule:
// compute_donor_plan) rather than widening the capsule's own; their ink eased to the other side of grey as the ground
// under them turns light, not flipped.
static void test_bare_veil_donor(void) {
  const int W = 128, H = 128;
  const double saved_vw = vw, saved_vh = vh, saved_vscale = vscale;
  const int saved_fb_w = fb_w, saved_fb_h = fb_h;
  vw = (double)W;
  vh = (double)H;
  vscale = 1.0;
  fb_w = W;
  fb_h = H;
  // a glyph: 16 x 16 texels covered whole at the atlas's corner
  static uint8_t cover[16 * 16 * 4];
  memset(cover, 255, sizeof cover);
  mb_atlas_upload(0, 0, 16, 16, cover);
  enum { N = 6 };
  float sc[N * MB_INST];
  fill_p0_rect(sc + 0 * MB_INST, 0, 0, 128, 128, 0, 1.0, 1.0, 1.0, 1.0, 0.0);      // white page
  fill_p0_rect(sc + 1 * MB_INST, 0, 0, 128, 40, 0, 0.02, 0.02, 0.03, 1.0, 0.0);    // dark band under the bar
  fill_p0_rect(sc + 2 * MB_INST, 0, 0, 128, 36, 5, 0.0, 0.0, 0.0, 0.0, -601.0);    // scroll edge: the donor
  sc[2 * MB_INST + 6] = 1.0;
  sc[2 * MB_INST + 7] = 2.0;
  sc[2 * MB_INST + 15] = 1.0;
  sc[2 * MB_INST + 22] = -1.0;
  fill_p0_rect(sc + 3 * MB_INST, 90, 6, 30, 20, 6, 1.0, 1.0, 1.0, 0.404, -602.0);  // a liquid capsule
  sc[3 * MB_INST + 4] = 10.0;
  sc[3 * MB_INST + 6] = 1.0;
  sc[3 * MB_INST + 7] = 2.0;
  sc[3 * MB_INST + 15] = 1.0;
  sc[3 * MB_INST + 21] = 3.0;
  fill_p0_rect(sc + 4 * MB_INST, 10, 10, 16, 16, 7, 0.10, 0.10, 0.12, 1.0, 0.0);   // bare adaptive words, whose 7
  sc[4 * MB_INST + 6] = 7.0;
  sc[4 * MB_INST + 14] = 16.0;
  sc[4 * MB_INST + 15] = 16.0;
  sc[4 * MB_INST + 21] = 18.0;
  sc[4 * MB_INST + 22] = 18.0;
  sc[4 * MB_INST + 23] = -(8.0 * 4096.0 + 8.0);
  fill_p0_rect(sc + 5 * MB_INST, 60, 90, 10, 10, 0, 0.9, 0.1, 0.1, 1.0, 0.0);
  off_ok = 0;
  dirty_told = dirty_whole = dirty_n = 0;
  d3d_passes.ad_mode = 1;
  d3d_passes.ad_cur_dt = 1.0 / 60.0;
  rw->ad_frame_serial++;
  CHECK(submit(sc, N, 1.0, 1.0, 1.0) == 1);
  CHECK(d3d_core.veil_ps != NULL && d3d_core.veil_cb != NULL);
  CHECK(rw->veil_slots[0].who == 7.0f && rw->veil_tex[0].t != NULL);
  CHECK(last_inst[4 * MB_INST + 6] == -1.0f);
  compute_donor_plan(win_passes(), last_inst, last_count, 128.0f, 128.0f, 1.0f);
  const int *dof = active_donor_of(&d3d_passes);
  CHECK(dof != NULL && dof[4] == -601 && d3d_passes.donor_delegated_count == 1 && is_donor_elig_tid(win_passes(), -601));
  {
    WinD3DGrab own, widened;
    CHECK(grab_of_with_donors(win_passes(), &own, last_inst, 3, 4, last_count, W, H, dof, win_passes()->e->clear_surface));
    CHECK(grab_of_with_donors(win_passes(), &widened, last_inst, 3, 4, last_count, W, H, NULL, win_passes()->e->clear_surface));
    // Verify transparent surface auto-through contract: kind==6 and progressive kind==5 below 0.999 alpha, non-progressive kind==5 unaffected.
    float test_glass[MB_INST];
    memset(test_glass, 0, sizeof test_glass);
    test_glass[0] = 10.0f; test_glass[1] = 10.0f; test_glass[2] = 80.0f; test_glass[3] = 40.0f;
    test_glass[4] = 16.0f; test_glass[5] = 6.0f; test_glass[6] = 1.0f; test_glass[7] = 6.0f;
    test_glass[8] = test_glass[9] = test_glass[10] = 1.0f; test_glass[11] = 0.4f;
    test_glass[12] = 0.5f; test_glass[13] = 14.0f; test_glass[15] = 1.0f;
    test_glass[16] = 0.0f; test_glass[17] = 0.0f; test_glass[18] = (float)W; test_glass[19] = (float)H;
    test_glass[20] = -701.0f;
    WinD3DGrab g_on, g_off, g_edge, g_frost;
    CHECK(grab_of_with_donors(win_passes(), &g_on, test_glass, 0, 1, 1, W, H, NULL, 1));
    CHECK(g_on.g.misc[1] == 1.0f);
    CHECK(grab_of_with_donors(win_passes(), &g_off, test_glass, 0, 1, 1, W, H, NULL, 0));
    CHECK(g_off.g.misc[1] == 0.0f);
    CHECK(grab_of_with_donors(win_passes(), &g_edge, test_glass, 0, 1, 1, W, H, NULL, win_d3d_clear_surface_alpha(0.9995f)));
    CHECK(g_edge.g.misc[1] == 0.0f);
    test_glass[5] = 5.0f; test_glass[20] = -702.0f; test_glass[22] = 0.0f;
    CHECK(grab_of_with_donors(win_passes(), &g_frost, test_glass, 0, 1, 1, W, H, NULL, 1));
    CHECK(g_frost.g.misc[1] == 0.0f);
    // Progressive kind==5 (slot 22 < -0.5) follows clear_surface (< 0.999 alpha), never opaque or >= 0.999.
    WinD3DGrab g_prog_on, g_prog_off, g_prog_edge;
    test_glass[20] = -705.0f; test_glass[22] = -1.0f;
    CHECK(grab_of_with_donors(win_passes(), &g_prog_on, test_glass, 0, 1, 1, W, H, NULL, 1));
    CHECK(g_prog_on.g.misc[1] == 1.0f);
    CHECK(grab_of_with_donors(win_passes(), &g_prog_off, test_glass, 0, 1, 1, W, H, NULL, 0));
    CHECK(g_prog_off.g.misc[1] == 0.0f);
    CHECK(grab_of_with_donors(win_passes(), &g_prog_edge, test_glass, 0, 1, 1, W, H, NULL, win_d3d_clear_surface_alpha(0.9995f)));
    CHECK(g_prog_edge.g.misc[1] == 0.0f);
    // On an opaque surface it goes through over a native view's hole painted before it, not over one it does not reach.
    float over_hole[2 * MB_INST];
    memset(over_hole, 0, sizeof over_hole);
    over_hole[0] = 20.0f; over_hole[1] = 20.0f; over_hole[2] = 40.0f; over_hole[3] = 40.0f;
    over_hole[5] = 9.0f; over_hole[15] = 1.0f; over_hole[18] = (float)W; over_hole[19] = (float)H;
    over_hole[20] = (float)(MB_VIEW_TEX + 7);
    memcpy(over_hole + MB_INST, test_glass, sizeof test_glass);
    WinD3DGrab g_prog_hole;
    CHECK(grab_of_with_donors(win_passes(), &g_prog_hole, over_hole, 1, 2, 2, W, H, NULL, 0));
    CHECK(g_prog_hole.g.misc[1] == 1.0f);
    over_hole[18] = over_hole[16];
    CHECK(grab_of_with_donors(win_passes(), &g_prog_hole, over_hole, 1, 2, 2, W, H, NULL, 0));
    CHECK(g_prog_hole.g.misc[1] == 0.0f);
    CHECK(own.w < widened.w && widened.px0 <= 10);
  }
  uint8_t *px = read_offscreen_bgra(W, H);
  CHECK(px != NULL);
  int light = px ? px[(18 * W + 18) * 4 + 2] : -1;
  CHECK(light > 160);
  free(px);
  // the band turned light: the words' side of grey eased back to dark over the next frames
  sc[1 * MB_INST + 8] = sc[1 * MB_INST + 9] = sc[1 * MB_INST + 10] = 0.97f;
  int dark = 255;
  for (int k = 0; k < 400 && dark >= 90; k++) {
    d3d_passes.ad_cur_dt = 1.0 / 60.0;
    rw->ad_frame_serial++;
    off_ok = 0;
    dirty_told = dirty_whole = dirty_n = 0;
    CHECK(submit(sc, N, 1.0, 1.0, 1.0) == 1);
    uint8_t *q = read_offscreen_bgra(W, H);
    if (q) dark = q[(18 * W + 18) * 4 + 2];
    free(q);
  }
  printf("win_vbuf: bare words over dark %d -> over light %d\n", light, dark);
  CHECK(dark < 90);
  vw = saved_vw;
  vh = saved_vh;
  vscale = saved_vscale;
  fb_w = saved_fb_w;
  fb_h = saved_fb_h;
}

// Verify win_d3d_clear_surface_alpha boundary values and that an in-process offscreen layer (transparent = 1)
// inside a transparent window (rw->clear = 1 -> env->clear_surface = 1) does not leak through to kind == 6.
static void test_clear_surface_layer_isolation(void) {
  enum { LW = 128, LH = 128 };
  CHECK(win_d3d_clear_surface_alpha(0.0f) == 1);
  CHECK(win_d3d_clear_surface_alpha(0.998f) == 1);
  CHECK(win_d3d_clear_surface_alpha(0.999f) == 0);
  CHECK(win_d3d_clear_surface_alpha(0.9995f) == 0);
  CHECK(win_d3d_clear_surface_alpha(1.0f) == 0);

  float g[MB_INST];
  memset(g, 0, sizeof g);
  g[0] = 16.0f; g[1] = 16.0f; g[2] = 96.0f; g[3] = 64.0f;
  g[4] = 16.0f; g[5] = 6.0f; g[6] = 1.0f; g[7] = 6.0f;
  g[8] = g[9] = g[10] = 1.0f; g[11] = 0.404f;
  g[12] = 0.5f; g[13] = 14.0f; g[15] = 1.0f;
  g[16] = 0.0f; g[17] = 0.0f; g[18] = (float)LW; g[19] = (float)LH;
  g[20] = -703.0f; g[21] = 18.0f; g[22] = 0.06f;

  D3D11_TEXTURE2D_DESC td = {};
  td.Width = LW;
  td.Height = LH;
  td.MipLevels = td.ArraySize = 1;
  td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
  td.SampleDesc.Count = 1;
  td.Usage = D3D11_USAGE_DEFAULT;
  td.BindFlags = D3D11_BIND_RENDER_TARGET;
  ID3D11Texture2D *tex = NULL;
  ID3D11RenderTargetView *view = NULL;
  CHECK(SUCCEEDED(dev->CreateTexture2D(&td, NULL, &tex)));
  CHECK(SUCCEEDED(dev->CreateRenderTargetView(tex, NULL, &view)));
  if (!tex || !view) {
    if (view) view->Release();
    if (tex) tex->Release();
    return;
  }
  double saved_vw = vw, saved_vh = vh, saved_vscale = vscale;
  int saved_fb_w = fb_w, saved_fb_h = fb_h;
  int saved_clear = rw->clear, saved_ad = d3d_passes.ad_mode;
  vw = (double)LW; vh = (double)LH; vscale = 1.0; fb_w = LW; fb_h = LH;
  rw->clear = 1;
  d3d_passes.ad_mode = -1;
  float bg[3] = {0.2f, 0.2f, 0.2f};
  CHECK(fill_vbuf(g, 1) == 1);
  // Sequence: main frame (-1) -> in-process layer (1) -> main frame (-1) on transparent window.
  d3d_passes.donor_plan_ready = 0;
  encode(view, LW, LH, 1, bg, g, NULL, -1);
  CHECK(d3d_passes.encode_inst_submitted == 1);
  CHECK(d3d_passes.gu.misc[1] == 1.0f);
  CHECK(win_passes()->e->clear_surface == 1);
  d3d_passes.donor_plan_ready = 0;
  encode(view, LW, LH, 1, bg, g, NULL, 1);
  CHECK(d3d_passes.encode_inst_submitted == 1);
  CHECK(d3d_passes.gu.misc[1] == 0.0f);
  CHECK(win_passes()->e->clear_surface == 1);
  d3d_passes.donor_plan_ready = 0;
  encode(view, LW, LH, 1, bg, g, NULL, -1);
  CHECK(d3d_passes.encode_inst_submitted == 1);
  CHECK(d3d_passes.gu.misc[1] == 1.0f);
  // Two unmerged kind==6 instances sharing one capture must each run Pass 1 + Pass 2 and keep gu.misc[1] restored.
  float g2[2 * MB_INST];
  memcpy(g2, g, sizeof g);
  memcpy(g2 + MB_INST, g, sizeof g);
  g2[20] = -704.0f;
  g2[MB_INST + 0] = 32.0f; g2[MB_INST + 1] = 28.0f; g2[MB_INST + 20] = -704.0f;
  CHECK(fill_vbuf(g2, 2) == 1);
  d3d_passes.donor_plan_ready = 0;
  encode(view, LW, LH, 2, bg, g2, NULL, -1);
  CHECK(d3d_passes.encode_inst_submitted == 2);
  CHECK(d3d_passes.gu.misc[1] == 1.0f);
  d3d_passes.donor_plan_ready = 0;
  encode(view, LW, LH, 2, bg, g2, NULL, 1);
  CHECK(d3d_passes.encode_inst_submitted == 2);
  CHECK(d3d_passes.gu.misc[1] == 0.0f);
  // Progressive kind==5 (slot 22 < -0.5) on transparent window vs in-process offscreen layer (transparent = 1).
  float pg[MB_INST];
  memcpy(pg, g, sizeof g);
  pg[5] = 5.0f; pg[20] = -706.0f; pg[22] = -1.0f;
  CHECK(fill_vbuf(pg, 1) == 1);
  d3d_passes.donor_plan_ready = 0;
  encode(view, LW, LH, 1, bg, pg, NULL, -1);
  CHECK(d3d_passes.encode_inst_submitted == 1);
  CHECK(d3d_passes.gu.misc[1] == 1.0f);
  d3d_passes.donor_plan_ready = 0;
  encode(view, LW, LH, 1, bg, pg, NULL, 1);
  CHECK(d3d_passes.encode_inst_submitted == 1);
  CHECK(d3d_passes.gu.misc[1] == 0.0f);
  d3d_passes.donor_plan_ready = 0;
  rw->clear = saved_clear;
  d3d_passes.ad_mode = saved_ad;
  vw = saved_vw; vh = saved_vh; vscale = saved_vscale; fb_w = saved_fb_w; fb_h = saved_fb_h;
  view->Release();
  tex->Release();
  if (rtv) ctx->OMSetRenderTargets(1, &rtv, NULL);
  if (last_inst && last_count > 0) fill_vbuf(last_inst, last_count, last_bg);
}


// ---- VRAM out, a driver reset: level_tex failing on purpose ----

static int fail_every_level(const D3D11_TEXTURE2D_DESC *) { return 1; }
static int ad_tex_second_fails_n = 0;
static int fail_second_level(const D3D11_TEXTURE2D_DESC *) { return ++ad_tex_second_fails_n == 2; }

// ensure_ad_tex: the first of its two textures made, the second not (VRAM out) -> neither kept, 0, and the next call
// does not take the pair for whole (ad_run_updates' CopyResource(NULL, ...)); with VRAM again, both made.
static void test_ensure_ad_tex_partial(void) {
  RenderWin *w = rw;
  for (int i = 0; i < 2; i++) level_release(&w->ad_tex[i]);
  ad_tex_second_fails_n = 0;
  test_level_fail = fail_second_level;
  test_level_fail_hits = 0;
  CHECK(ensure_ad_tex(win_passes(), w) == 0);
  CHECK(test_level_fail_hits == 1);
  CHECK(w->ad_tex[0].t == NULL && w->ad_tex[0].rt == NULL && w->ad_tex[0].srv == NULL);
  CHECK(w->ad_tex[1].t == NULL && w->ad_tex[1].rt == NULL && w->ad_tex[1].srv == NULL);
  // (still none: never 1 with a texture missing)
  test_level_fail = fail_every_level;
  CHECK(ensure_ad_tex(win_passes(), w) == 0);
  CHECK(w->ad_tex[0].t == NULL && w->ad_tex[1].t == NULL);
  // (one made by an earlier call and the other lost: made up, not taken for whole)
  test_level_fail = NULL;
  CHECK(ensure_ad_tex(win_passes(), w) == 1);
  CHECK(w->ad_tex[0].t != NULL && w->ad_tex[1].t != NULL && w->ad_tex[0].srv != NULL && w->ad_tex[1].rt != NULL);
  level_release(&w->ad_tex[1]);
  ID3D11Texture2D *kept = w->ad_tex[0].t;
  CHECK(ensure_ad_tex(win_passes(), w) == 1);
  CHECK(w->ad_tex[0].t == kept && w->ad_tex[1].t != NULL);
  printf("win_vbuf: ensure_ad_tex partial failure ok\n");
}

// a blur pyramid that cannot be had (VRAM out) lets go of the pyramid alone: the layers under it on the stack (their
// targets the outer layers draw back into) kept, as they were
static int fail_not_128(const D3D11_TEXTURE2D_DESC *d) {
  return d->Format == DXGI_FORMAT_B8G8R8A8_UNORM && (d->Width != 128 || d->Height != 128);
}

static void test_blur_py_keeps_layers(void) {
  const int W = 128, H = 128;
  const double saved_vw = vw, saved_vh = vh, saved_vscale = vscale;
  const int saved_fb_w = fb_w, saved_fb_h = fb_h;
  vw = (double)W;
  vh = (double)H;
  vscale = 1.0;
  fb_w = W;
  fb_h = H;
  test_level_fail = NULL;
  blur_layers_release();
  CHECK(ensure_blur_layer(win_passes(), 0, W, H) == 1 && ensure_blur_layer(win_passes(), 1, W, H) == 1);
  ID3D11Texture2D *t0 = d3d_passes.bl_lv[0].t, *t1 = d3d_passes.bl_lv[1].t;
  ID3D11RenderTargetView *rt0 = d3d_passes.bl_lv[0].rt;
  CHECK(t0 != NULL && t1 != NULL && rt0 != NULL);
  test_level_fail = fail_every_level;
  test_level_fail_hits = 0;
  CHECK(ensure_blur_py(win_passes(), 40, 40) == 0);
  CHECK(test_level_fail_hits == 1);
  CHECK(d3d_passes.bl_lv[0].t == t0 && d3d_passes.bl_lv[0].rt == rt0 && d3d_passes.bl_lv[1].t == t1);
  for (int j = 0; j < 5; j++) CHECK(d3d_passes.bl_py[j].t == NULL && d3d_passes.bl_py[j].rt == NULL && d3d_passes.bl_py[j].srv == NULL);
  CHECK(d3d_passes.bl_py_w == 0 && d3d_passes.bl_py_h == 0);
  test_level_fail = NULL;
  CHECK(ensure_blur_py(win_passes(), 40, 40) == 1);
  CHECK(d3d_passes.bl_py[0].t != NULL && d3d_passes.bl_py[4].t != NULL && d3d_passes.bl_py_w >= 40 && d3d_passes.bl_py_h >= 40);
  CHECK(d3d_passes.bl_lv[0].t == t0 && d3d_passes.bl_lv[1].t == t1);

  // a frame: a blur layer in a blur layer, each pyramid failing as they pop (the layers themselves, 128 × 128, made):
  // the outer layer's target still drawn back into, what follows drawn, as with no blur
  enum { N = 8 };
  float sc[N * MB_INST];
  fill_p0_rect(sc + 0 * MB_INST, 0, 0, 128, 128, 0, 1.0, 1.0, 1.0, 1.0, 0.0);
  fill_p0_rect(sc + 1 * MB_INST, 10, 10, 100, 100, 14, 0.0, 0.0, 0.0, 1.0, 0.0);  // PUSH_BLUR_LAYER, outer
  sc[1 * MB_INST + 7] = 3.0f;
  fill_p0_rect(sc + 2 * MB_INST, 20, 20, 40, 40, 0, 0.9, 0.1, 0.1, 1.0, 0.0);
  fill_p0_rect(sc + 3 * MB_INST, 30, 30, 30, 30, 14, 0.0, 0.0, 0.0, 1.0, 0.0);   // PUSH_BLUR_LAYER, inner
  sc[3 * MB_INST + 7] = 2.0f;
  fill_p0_rect(sc + 4 * MB_INST, 35, 35, 10, 10, 0, 0.1, 0.1, 0.9, 1.0, 0.0);
  fill_p0_rect(sc + 5 * MB_INST, 0, 0, 0, 0, 15, 0.0, 0.0, 0.0, 1.0, 0.0);       // POP_BLUR_LAYER, inner
  fill_p0_rect(sc + 6 * MB_INST, 0, 0, 0, 0, 15, 0.0, 0.0, 0.0, 1.0, 0.0);       // POP_BLUR_LAYER, outer
  fill_p0_rect(sc + 7 * MB_INST, 100, 100, 20, 20, 0, 0.1, 0.9, 0.1, 1.0, 0.0);
  blur_layers_release();
  test_level_fail = fail_not_128;
  test_level_fail_hits = 0;
  off_ok = 0;
  dirty_told = dirty_whole = dirty_n = 0;
  CHECK(submit(sc, N, 1.0, 1.0, 1.0) == 1);
  CHECK(test_level_fail_hits >= 2);
  CHECK(d3d_passes.bl_lv[0].t != NULL && d3d_passes.bl_lv[1].t != NULL);
  test_level_fail = NULL;
  uint8_t *px = read_offscreen_bgra(W, H);
  CHECK(px != NULL);
  if (px) {
    const uint8_t *g = px + (110 * W + 110) * 4;  // BGRA
    CHECK(g[1] > 200 && g[2] < 60);
  }
  free(px);
  // VRAM again: the same frame blurred
  off_ok = 0;
  dirty_told = dirty_whole = dirty_n = 0;
  CHECK(submit(sc, N, 1.0, 1.0, 1.0) == 1);
  CHECK(d3d_passes.bl_py[0].t != NULL);
  blur_layers_release();
  vw = saved_vw;
  vh = saved_vh;
  vscale = saved_vscale;
  fb_w = saved_fb_w;
  fb_h = saved_fb_h;
  printf("win_vbuf: blur pyramid failure keeps the layers ok\n");
}

// a donor's capture held by the pass that recorded it: a lens later in the same frame whose levels cannot be had
// (VRAM out) lets go of the glass's textures (glass_free -> slots_free), and the bare words after it, which the donor
// serves, still bind a live view of it
static int fail_lens_level(const D3D11_TEXTURE2D_DESC *d) {
  return d->Format == DXGI_FORMAT_B8G8R8A8_UNORM && d->Width == 256 && d->Height == 256;
}

static void test_donor_survives_glass_free(void) {
  const int W = 128, H = 128;
  const double saved_vw = vw, saved_vh = vh, saved_vscale = vscale;
  const int saved_fb_w = fb_w, saved_fb_h = fb_h;
  vw = (double)W;
  vh = (double)H;
  vscale = 1.0;
  fb_w = W;
  fb_h = H;
  static uint8_t cover[16 * 16 * 4];
  memset(cover, 255, sizeof cover);
  mb_atlas_upload(0, 0, 16, 16, cover);
  enum { N = 8 };
  float sc[N * MB_INST];
  fill_p0_rect(sc + 0 * MB_INST, 0, 0, 128, 128, 0, 1.0, 1.0, 1.0, 1.0, 0.0);      // white page
  fill_p0_rect(sc + 1 * MB_INST, 0, 0, 128, 40, 0, 0.02, 0.02, 0.03, 1.0, 0.0);    // dark band under the bar
  fill_p0_rect(sc + 2 * MB_INST, 0, 0, 128, 36, 5, 0.0, 0.0, 0.0, 0.0, -601.0);    // scroll edge: the donor
  sc[2 * MB_INST + 6] = 1.0;
  sc[2 * MB_INST + 7] = 2.0;
  sc[2 * MB_INST + 15] = 1.0;
  sc[2 * MB_INST + 22] = -1.0;
  fill_p0_rect(sc + 3 * MB_INST, 90, 6, 30, 20, 6, 1.0, 1.0, 1.0, 0.404, -602.0);  // a liquid capsule
  sc[3 * MB_INST + 4] = 10.0;
  sc[3 * MB_INST + 6] = 1.0;
  sc[3 * MB_INST + 7] = 2.0;
  sc[3 * MB_INST + 15] = 1.0;
  sc[3 * MB_INST + 21] = 3.0;
  fill_p0_rect(sc + 4 * MB_INST, 40, 70, 40, 40, 8, 1.0, 1.0, 1.0, 1.0, 0.0);      // a lens, one child
  sc[4 * MB_INST + 12] = 1.0;
  fill_p0_rect(sc + 5 * MB_INST, 45, 75, 20, 20, 0, 0.9, 0.1, 0.1, 1.0, 0.0);
  fill_p0_rect(sc + 6 * MB_INST, 10, 10, 16, 16, 7, 0.10, 0.10, 0.12, 1.0, 0.0);   // bare adaptive words
  sc[6 * MB_INST + 6] = 7.0;
  sc[6 * MB_INST + 14] = 16.0;
  sc[6 * MB_INST + 15] = 16.0;
  sc[6 * MB_INST + 21] = 18.0;
  sc[6 * MB_INST + 22] = 18.0;
  sc[6 * MB_INST + 23] = -(8.0 * 4096.0 + 8.0);
  fill_p0_rect(sc + 7 * MB_INST, 60, 110, 10, 10, 0, 0.9, 0.1, 0.1, 1.0, 0.0);
  glass_free();
  test_level_fail = fail_lens_level;
  test_level_fail_hits = 0;
  test_donor_bound_calls = test_donor_bound_dead = 0;
  test_donor_bound_refs = 0;
  off_ok = 0;
  dirty_told = dirty_whole = dirty_n = 0;
  d3d_passes.ad_mode = 1;
  d3d_passes.ad_cur_dt = 1.0 / 60.0;
  rw->ad_frame_serial++;
  CHECK(submit(sc, N, 1.0, 1.0, 1.0) == 1);
  test_level_fail = NULL;
  printf("win_vbuf: donor across glass_free: lens levels failed %d, donor bound %d (refs %lu, dead %d)\n",
         test_level_fail_hits, test_donor_bound_calls, (unsigned long)test_donor_bound_refs, test_donor_bound_dead);
  CHECK(test_level_fail_hits >= 1);  // (the lens's levels refused: glass_free mid-frame)
  CHECK(d3d_passes.lens_lv[0].t == NULL);
  CHECK(test_donor_bound_calls >= 1);
  CHECK(test_donor_bound_dead == 0 && test_donor_bound_refs >= 1);
  {
    // (what follows the refused lens drawn with the pipeline bound again: the red mark after the words)
    uint8_t *px = read_offscreen_bgra(W, H);
    CHECK(px != NULL);
    if (px) {
      const uint8_t *r = px + (115 * W + 65) * 4;  // BGRA
      CHECK(r[2] > 200 && r[1] < 60);
    }
    free(px);
  }
  // the next frame, VRAM again: drawn, the lens too, the donor's hold let go with its pass (no SRV leaked: its levels
  // freed again by glass_free, a second time, without a fault)
  off_ok = 0;
  dirty_told = dirty_whole = dirty_n = 0;
  rw->ad_frame_serial++;
  CHECK(submit(sc, N, 1.0, 1.0, 1.0) == 1);
  CHECK(d3d_passes.lens_lv[0].t != NULL);
  glass_free();
  vw = saved_vw;
  vh = saved_vh;
  vscale = saved_vscale;
  fb_w = saved_fb_w;
  fb_h = saved_fb_h;
  printf("win_vbuf: donor capture survives glass_free ok\n");
}

// Flip-model triple buffering: verify descriptors, real mb_render_init(), ResizeBuffers(0, ...) preservation,
// win_device_rebuild() preservation, MaxFrameLatency == 1 invariant, and INVAR_NO_DCOMP=1 FLIP_DISCARD path.
static void test_win_triple_buffer_headroom(void) {
  CHECK(MB_WIN_FLIP_BUFFER_COUNT == 3);

  DXGI_SWAP_CHAIN_DESC1 cd = win_composed_chain_desc(320, 240);
  CHECK(cd.Width == 320 && cd.Height == 240);
  CHECK(cd.BufferCount == MB_WIN_FLIP_BUFFER_COUNT);
  CHECK(cd.SwapEffect == DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL);
  CHECK(cd.AlphaMode == DXGI_ALPHA_MODE_PREMULTIPLIED);
  DXGI_SWAP_CHAIN_DESC1 cd_zero = win_composed_chain_desc(0, 0);
  CHECK(cd_zero.Width == 1 && cd_zero.Height == 1 && cd_zero.BufferCount == MB_WIN_FLIP_BUFFER_COUNT);

  DXGI_SWAP_CHAIN_DESC1 od_flip = win_own_chain_desc(1);
  CHECK(od_flip.BufferCount == MB_WIN_FLIP_BUFFER_COUNT);
  CHECK(od_flip.SwapEffect == DXGI_SWAP_EFFECT_FLIP_DISCARD);
  CHECK(od_flip.Scaling == DXGI_SCALING_NONE);
  DXGI_SWAP_CHAIN_DESC1 od_legacy = win_own_chain_desc(0);
  CHECK(od_legacy.BufferCount == 1);
  CHECK(od_legacy.SwapEffect == DXGI_SWAP_EFFECT_DISCARD);
  CHECK(od_legacy.Scaling == DXGI_SCALING_STRETCH);

  // Real Win32 HWND + real D3D11 device: verify mb_render_init(), ResizeBuffers(0, ...), rebuild, and FLIP_DISCARD.
  win_device_teardown();
  rw = &render_wins[0];
  render_win_fresh(rw);
  HWND hw = CreateWindowExW(WS_EX_NOACTIVATE, L"STATIC", L"win_triple_buf_test", WS_OVERLAPPEDWINDOW | WS_VISIBLE, 0, 0, 160, 160,
                            NULL, NULL, NULL, NULL);
  CHECK(hw != NULL);
  if (hw) {
    auto check_device_and_chain = [&](int expect_dcomp_off) {
      IDXGIDevice1 *xdev = NULL;
      UINT lat = 0;
      CHECK(dev != NULL && SUCCEEDED(dev->QueryInterface(__uuidof(IDXGIDevice1), (void **)&xdev)) && xdev != NULL);
      if (xdev) {
        IDXGIAdapter *adp = NULL;
        int is_sw = (initial_device_is_warp || using_warp_fallback);
        if (SUCCEEDED(xdev->GetAdapter(&adp)) && adp) {
          if (win_adapter_is_software(adp)) is_sw = 1;
          adp->Release();
        } else {
          is_sw = 1;
        }
        CHECK(SUCCEEDED(xdev->GetMaximumFrameLatency(&lat)) && lat == win_device_max_frame_latency(is_sw));
        xdev->Release();
      }
      DXGI_SWAP_CHAIN_DESC1 sd = {};
      CHECK(chain != NULL && SUCCEEDED(chain->GetDesc1(&sd)));
      CHECK(flip_chain == 1);
      CHECK(sd.BufferCount == MB_WIN_FLIP_BUFFER_COUNT);
      if (expect_dcomp_off) {
        CHECK(dcomp == NULL && render_win_composed(rw) == 0);
        CHECK(sd.SwapEffect == DXGI_SWAP_EFFECT_FLIP_DISCARD);
      } else {
        CHECK(render_win_composed(rw) == (dcomp != NULL ? 1 : 0));
        CHECK(sd.SwapEffect == (dcomp ? DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL : DXGI_SWAP_EFFECT_FLIP_DISCARD));
      }
    };

    SetEnvironmentVariableW(L"INVAR_NO_DCOMP", NULL);
    CHECK(mb_render_init(hw) == 1);
    check_device_and_chain(0);
    printf("win_vbuf: real hwnd init dcomp=%d flip=%d\n", dcomp != NULL ? 1 : 0, flip_chain);

    // ResizeBuffers(0, ...) must preserve BufferCount == 3.
    const int W = 128, H = 128;
    mb_render_set_size(W, H, (double)W, (double)H, 1.0);
    check_device_and_chain(0);

    // A bucket is larger than the panel. Check the actual successful DirectComposition calls
    // both when recreating the visual and after reconciling it with the HWND's client size.
    auto check_clip = [&](const AppliedClip &applied, int w, int h) {
      CHECK(rw->dclip && applied.clip == rw->dclip);
      CHECK(applied.l == 0 && applied.t == 0 && applied.r == (float)w && applied.b == (float)h);
      CHECK(applied.radius == 18.0f && applied.mode == DCOMPOSITION_BORDER_MODE_SOFT);
    };
    CHECK(dcomp && droot);
    mb_render_set_corner_radius(0, 18.0f);
    check_clip(last_clip, W, H);
    rw->resizing = 1;
    mb_render_set_size(301, 203, 301.0, 203.0, 1.0);
    CHECK(chain_w > fb_w && chain_h > fb_h);
    check_clip(last_clip, 301, 203);

    // Device-loss rebuild must preserve MaxFrameLatency == 1 and BufferCount == 3.
    win_device_teardown();
    CHECK(!rw->dclip && rw->corner_radius_px == 18.0f);
    clips_applied = 0;
    dev_lost_until_ms = 0;
    CHECK(win_device_rebuild() == 1);
    check_device_and_chain(0);
    CHECK(clips_applied >= 2);
    check_clip(first_clip, 301, 203);
    check_clip(last_clip, fb_w, fb_h);
    mb_render_set_size(301, 203, 301.0, 203.0, 1.0);
    CHECK(chain_w > fb_w && chain_h > fb_h);
    check_clip(last_clip, fb_w, fb_h);
    printf("win_vbuf: panel rebuild clip 0,0,%d,%d chain %d x %d radius %.1f soft %d\n",
           fb_w, fb_h, chain_w, chain_h, last_clip.radius, last_clip.mode == DCOMPOSITION_BORDER_MODE_SOFT);
    mb_render_set_corner_radius(0, 0.0f);
    CHECK(!rw->dclip);
    rw->resizing = 0;

    // INVAR_NO_DCOMP=1 (make_own_chain -> FLIP_DISCARD): must preserve MaxFrameLatency == 1, BufferCount == 3,
    // and present partial redraws via Present() (not Present1 DirtyRects, which fails on FLIP_DISCARD).
    win_device_teardown();
    rw = &render_wins[0];
    render_win_fresh(rw);
    SetEnvironmentVariableW(L"INVAR_NO_DCOMP", L"1");
    int no_dcomp_ok = mb_render_init(hw);
    SetEnvironmentVariableW(L"INVAR_NO_DCOMP", NULL);
    CHECK(no_dcomp_ok == 1);
    check_device_and_chain(1);
    mb_render_set_size(W, H, (double)W, (double)H, 1.0);
    float sc[MB_INST];
    fill_p0_rect(sc, 8.0, 8.0, 24.0, 24.0, 0.0, 0.25, 0.25, 0.30, 1.0, 0.0);
    // Use must_present == 2 (flags 0) so back-to-back WARP presents wait for VSync retirement instead of racing
    // DXGI_PRESENT_DO_NOT_WAIT's 4 ms retry window against MaxFrameLatency == 1; Present1(DirtyRects) still fails
    // with DXGI_ERROR_INVALID_CALL on FLIP_DISCARD regardless of pflags.
    dirty_told = dirty_whole = dirty_n = 0;
    int first_ok = mb_render_present_opts(sc, 1, 0.10, 0.12, 0.18, 2);
    if (first_ok != 1 || !present_told.valid || present_told.pflags != 0 || FAILED(present_told.hr))
      printf("win_vbuf: FLIP_DISCARD first present ok=%d valid=%d pflags=%u hr=0x%08lx\n",
             first_ok, present_told.valid, (unsigned)present_told.pflags, (unsigned long)present_told.hr);
    CHECK(first_ok == 1);
    CHECK(present_told.valid && present_told.pflags == 0 &&
          present_told.hr != DXGI_ERROR_INVALID_CALL && SUCCEEDED(present_told.hr));
    fill_p0_rect(sc, 8.0, 8.0, 24.0, 24.0, 0.0, 0.90, 0.85, 0.10, 1.0, 0.0);
    mb_host_render_dirty(8.0, 8.0, 24.0, 24.0);
    int second_ok = mb_render_present_opts(sc, 1, 0.10, 0.12, 0.18, 2);
    if (second_ok != 1 || !present_told.valid || present_told.pflags != 0 || FAILED(present_told.hr))
      printf("win_vbuf: FLIP_DISCARD partial present ok=%d valid=%d pflags=%u hr=0x%08lx\n",
             second_ok, present_told.valid, (unsigned)present_told.pflags, (unsigned long)present_told.hr);
    CHECK(second_ok == 1);
    CHECK(present_told.valid && present_told.pflags == 0 &&
          present_told.hr != DXGI_ERROR_INVALID_CALL && SUCCEEDED(present_told.hr));
    CHECK(last_submit_parts == 1);

    win_device_teardown();
    rw = &render_wins[0];
    target_hwnd = NULL;
    DestroyWindow(hw);
  }
  printf("win_vbuf: flip-model triple-buffer ok\n");
}

// A strict transparent surface (clear_bg) whose composed swap chain cannot be made (DirectComposition gone: a remote
// session, a driver's reset; here INVAR_NO_DCOMP) as the device is made again: the device stands and every other surface
// draws again, while it alone waits drawing nothing (never opaque), mb_render_composed 0, its presents 0 with no beat
// owed; it tries again on its own backoff (100 ms doubling to 30 s, win_chain_wait.h), that surface alone woken, at
// once on a display change; once DirectComposition is back it makes its chain and draws, the device not made again.
// Before: the device was torn down and retried while DirectComposition stayed away, no surface drawn at all. Embedded
// (no first window), strict surfaces only: the device stands, each waits.
static int strict_present(int wid, double red) {
  RenderWin *back = rw;
  rw = &render_wins[wid];
  int ok = -1;
  if (dev && ctx) {
    mb_render_set_size(120, 120, 120.0, 120.0, 1.0);
    float r[MB_INST];
    fill_p0_rect(r, 0.0, 0.0, 120.0, 120.0, 0.0, red, 0.2, 0.3, 1.0, 0.0);
    mb_host_render_dirty(0.0, 0.0, 120.0, 120.0);
    ok = mb_render_present_opts(r, 1, 0.0, 0.0, 0.0, 0);
  }
  rw = back;
  return ok;
}
static int strict_has_chain(int wid) {
  RenderWin *back = rw;
  rw = &render_wins[wid];
  int has = chain != NULL;
  rw = back;
  return has;
}
// A surface's frame drawn: a present the device refuses for now (WAS_STILL_DRAWING, counted in its drop streak: a
// software adapter's frame latency is 1, and the frame another surface presented just before may not be taken yet)
// tried again till it is drawn; one waiting for its chain (none to present into) is not.
static int strict_present_drawn(int wid, double red) {
  int refused0 = flight_refused_w[wid];
  int ok = strict_present(wid, red);
  // (the first refusal said once, with what it was: its answer, the drop streak it left, whether a Present was refused
  // WAS_STILL_DRAWING, flight_refused_w, the tries after it)
  int first_refused = flight_refused_w[wid] - refused0;
  int first_ok = ok, first_streak = render_wins[wid].present_drop_streak, first_chain = strict_has_chain(wid);
  int tries = 0;
  for (int i = 0; ok == 0 && i < 400 && strict_has_chain(wid) && render_wins[wid].present_drop_streak > 0; i++) {
    Sleep(5);
    win_present_retry_reset(&render_wins[wid]);
    ok = strict_present(wid, red);
    tries++;
  }
  if (first_ok != 1)
    printf("win_vbuf: strict surface %d first present refused: %d (chain %d, drop streak %d, Present refused still "
           "drawing %d), %d tries after, then %d\n",
           wid, first_ok, first_chain, first_streak, first_refused, tries, ok);
  if (ok != 1)
    printf("win_vbuf: strict surface %d not drawn: %d (chain %d, drop streak %d)\n", wid, ok, strict_has_chain(wid),
           render_wins[wid].present_drop_streak);
  return ok;
}
static void strict_lose_device_no_dcomp(void) {
  SetEnvironmentVariableW(L"INVAR_NO_DCOMP", L"1");
  rw = &render_wins[0];
  win_handle_device_lost();
  for (int a = 0; a < 3 && !dev; a++) {
    dev_lost_until_ms = 0;
    win_device_rebuild();
  }
}
static void test_strict_surface_waits_for_dcomp(void) {
  int f0 = failed;
  CHECK(!mb_render_views_retrying(-1) && !mb_render_views_retrying(MB_WINS));
  win_device_teardown();
  for (int k = 0; k < 3; k++) render_win_fresh(&render_wins[k]);
  rw = &render_wins[0];
  SetEnvironmentVariableW(L"INVAR_ALLOW_OPAQUE_CLEAR", NULL);
  SetEnvironmentVariableW(L"INVAR_NO_DCOMP", NULL);
  HWND primary = CreateWindowExW(WS_EX_NOACTIVATE, L"STATIC", L"strict primary", WS_POPUP | WS_VISIBLE, 30, 30, 520, 200, NULL, NULL,
                                 NULL, NULL);
  HWND side = primary ? CreateWindowExW(0, L"STATIC", L"strict side", WS_CHILD | WS_VISIBLE, 0, 0, 120, 120, primary,
                                        NULL, NULL, NULL) : NULL;
  HWND sibling = primary ? CreateWindowExW(0, L"STATIC", L"opaque sibling", WS_CHILD | WS_VISIBLE, 200, 0, 120, 120,
                                           primary, NULL, NULL, NULL) : NULL;
  CHECK(primary && side && sibling);
  if (!primary || !side || !sibling || mb_render_init(primary) != 1 || !dcomp) {
    printf("win_vbuf: strict surface: no DirectComposition here, skipped\n");
  } else {
    CHECK(mb_render_open_ex(1, side, 1) == 1 && mb_render_open_ex(2, sibling, 0) == 1);
    CHECK(strict_present_drawn(1, 0.9) == 1 && strict_present_drawn(2, 0.8) == 1);
    CHECK(mb_render_composed(1) == 1);
    // (its visual cleared, then let go of with its device below: the one made again holds its new chain, never left
    // cleared, mb_render_clear_visual)
    CHECK(mb_render_clear_visual(1) == 1 && render_wins[1].visual_cleared == 1);
    static int observed_composition, material_want, material_on, material_restored;
    observed_composition = -1;
    material_want = 3, material_on = 3, material_restored = 0;  // a rounded panel with the app's material
    // The host's resync (win_backdrop.h) as the window's message loop runs it after each notice.
    mb_render_set_panel_changed(1, [](int wid) {
      observed_composition = mb_render_composed(wid);
      int act = mb_win_backdrop_resync(material_want, material_on, observed_composition);
      if (act < 0) material_on = 0;
      if (act > 0) material_on = material_want, material_restored++;
    });
    uint32_t rebuilds0 = dev_rebuild_count;
    test_present_time_ms = 50000.0;  // (the renderer's clock, win_now_qpc_ms, held still: the backoff counted on it)
    test_wake_window_calls = 0;
    strict_lose_device_no_dcomp();
    CHECK(dev != NULL && dev_rebuild_count == rebuilds0 + 1);  // the device stands (before: 0, torn down again)
    CHECK(render_wins[1].visual_cleared == 0);
    CHECK(strict_present_drawn(2, 0.35) == 1);  // the opaque one draws again
    CHECK(observed_composition == 0);
    CHECK(material_on == 0 && material_want == 3 && material_restored == 0);  // taken off, the app's kind kept
    CHECK(!strict_has_chain(1) && mb_render_composed(1) == 0);  // the strict one waits, never opaque
    CHECK(render_wins[1].chain_wait_at == 50100.0 && render_wins[1].chain_wait_n == 1);
    CHECK(mb_render_views_retrying(1) && !mb_render_views_retrying(0) && !mb_render_views_retrying(2));
    CHECK(test_wake_window_last_wid == 1 && test_wake_window_last_ms == 100.0);  // that one alone woken
    pace_owed = 0;
    int req0 = test_request_frame_calls;
    CHECK(strict_present(1, 0.25) == 0);  // before its time: nothing drawn, no try, woken for the rest
    CHECK(pace_owed == 0 && test_request_frame_calls == req0 && render_wins[1].chain_wait_n == 1);
    CHECK(test_wake_window_last_wid == 1 && test_wake_window_last_ms == 100.0);
    // Its tries, each when its time comes: the waits double from 100 ms up to 30 s and stay there.
    double gaps[14];
    for (int i = 0; i < 14; i++) {
      test_present_time_ms = render_wins[1].chain_wait_at;
      double at = test_present_time_ms;
      CHECK(strict_present(1, 0.25) == 0);
      gaps[i] = render_wins[1].chain_wait_at - at;
    }
    CHECK(gaps[0] == 200.0 && gaps[1] == 400.0 && gaps[7] == 25600.0);
    CHECK(gaps[8] == 30000.0 && gaps[12] == 30000.0 && gaps[13] == 30000.0);  // capped at 30 s, not 2 s
    CHECK(render_wins[1].chain_wait_n == 15 && dev_rebuild_count == rebuilds0 + 1);
    // A display changed: due at once, that one woken now.
    mb_render_display_changed();
    CHECK(render_wins[1].chain_wait_at == 1.0 && test_wake_window_last_wid == 1 && test_wake_window_last_ms == 0.0);
    // DirectComposition back: its chain made at its next try, drawn, the device not made again.
    SetEnvironmentVariableW(L"INVAR_NO_DCOMP", NULL);
    CHECK(strict_present_drawn(1, 0.6) == 1);
    CHECK(strict_has_chain(1) && mb_render_composed(1) == 1 && render_wins[1].chain_wait_at == 0.0);
    CHECK(observed_composition == 1);
    CHECK(render_wins[1].visual_cleared == 0);
    CHECK(material_on == 3 && material_restored == 1);  // put back by itself
    mb_render_set_panel_changed(1, NULL);
    CHECK(!mb_render_views_retrying(1) && !mb_render_views_retrying(2));
    CHECK(dev_rebuild_count == rebuilds0 + 1);
    CHECK(strict_present_drawn(2, 0.4) == 1);
    test_present_time_ms = 0.0;

    // Embedded: no first window, strict surfaces only, none can be made: the device stands, each waits; back once
    // DirectComposition is.
    win_device_teardown();
    for (int k = 0; k < 3; k++) render_win_fresh(&render_wins[k]);
    rw = &render_wins[0];
    CHECK(mb_render_init(NULL) == 1);
    CHECK(mb_render_open_ex(1, side, 1) == 1);
    CHECK(strict_present_drawn(1, 0.7) == 1);
    uint32_t rebuilds1 = dev_rebuild_count;
    strict_lose_device_no_dcomp();
    CHECK(dev != NULL && dev_rebuild_count == rebuilds1 + 1);
    CHECK(!strict_has_chain(1) && render_wins[1].chain_wait_at > 0.0);
    CHECK(strict_present(1, 0.7) == 0);
    SetEnvironmentVariableW(L"INVAR_NO_DCOMP", NULL);
    mb_render_chains_retry_now();
    CHECK(strict_present_drawn(1, 0.7) == 1 && mb_render_composed(1) == 1 && dev_rebuild_count == rebuilds1 + 1);
  }
  SetEnvironmentVariableW(L"INVAR_NO_DCOMP", NULL);
  test_present_time_ms = 0.0;
  win_device_teardown();
  for (int k = 0; k < 3; k++) render_win_fresh(&render_wins[k]);
  rw = &render_wins[0];
  if (sibling) DestroyWindow(sibling);
  if (side) DestroyWindow(side);
  if (primary) DestroyWindow(primary);
  if (failed == f0) printf("win_vbuf: strict surface waits for its composed chain ok\n");
}

static void test_never_opaque_overlay_ignores_env(void) {
  int f0 = failed;
  win_device_teardown();
  for (int k = 0; k < 3; k++) render_win_fresh(&render_wins[k]);
  rw = &render_wins[0];
  SetEnvironmentVariableW(L"INVAR_ALLOW_OPAQUE_CLEAR", NULL);
  SetEnvironmentVariableW(L"INVAR_NO_DCOMP", NULL);
  HWND primary = CreateWindowExW(WS_EX_NOACTIVATE, L"STATIC", L"no_opaque primary", WS_POPUP | WS_VISIBLE, 30, 30, 520,
                                 200, NULL, NULL, NULL, NULL);
  HWND ov = primary ? CreateWindowExW(0, L"STATIC", L"no_opaque ov", WS_CHILD | WS_VISIBLE, 0, 0, 120, 120, primary,
                                      NULL, NULL, NULL)
                    : NULL;
  HWND emb = primary ? CreateWindowExW(0, L"STATIC", L"no_opaque emb", WS_CHILD | WS_VISIBLE, 200, 0, 120, 120, primary,
                                       NULL, NULL, NULL)
                     : NULL;
  CHECK(primary && ov && emb);
  if (!primary || !ov || !emb || mb_render_init(primary) != 1 || !dcomp) {
    printf("win_vbuf: never_opaque overlay: no DirectComposition here, skipped\n");
  } else {
    // 1) Initial open with INVAR_ALLOW_OPAQUE_CLEAR=1 and composed chain blocked (INVAR_NO_DCOMP=1):
    // clear_bg=3 (never_opaque) must refuse HWND fallback, and forgetting the failed slot must allow reuse.
    SetEnvironmentVariableW(L"INVAR_ALLOW_OPAQUE_CLEAR", L"1");
    SetEnvironmentVariableW(L"INVAR_NO_DCOMP", L"1");
    CHECK(mb_render_open_ex(1, ov, 3) == 0);
    CHECK(!strict_has_chain(1));
    mb_render_forget(1);

    // Clear INVAR_NO_DCOMP: slot 1 is reusable and opens a composed chain cleanly; slot 2 opens with clear_bg=1.
    SetEnvironmentVariableW(L"INVAR_NO_DCOMP", NULL);
    CHECK(mb_render_open_ex(1, ov, 3) == 1 && mb_render_composed(1) == 1);
    CHECK(strict_present_drawn(1, 0.7) == 1);
    CHECK(mb_render_open_ex(2, emb, 1) == 1 && mb_render_composed(2) == 1);
    CHECK(strict_present_drawn(2, 0.6) == 1);

    // 2) Device rebuild with INVAR_ALLOW_OPAQUE_CLEAR=1 and INVAR_NO_DCOMP=1:
    // slot 1 (clear_bg=3, never_opaque) must NOT get an HWND fallback chain (waits instead),
    // while slot 2 (clear_bg=1, embedded test override) keeps its existing INVAR_ALLOW_OPAQUE_CLEAR=1 fallback.
    uint32_t rebuilds0 = dev_rebuild_count;
    strict_lose_device_no_dcomp();
    CHECK(dev != NULL && dev_rebuild_count == rebuilds0 + 1);
    CHECK(!strict_has_chain(1) && mb_render_composed(1) == 0 && render_wins[1].chain_wait_at > 0.0);
    CHECK(strict_has_chain(2) && mb_render_composed(2) == 0);
  }
  SetEnvironmentVariableW(L"INVAR_ALLOW_OPAQUE_CLEAR", NULL);
  SetEnvironmentVariableW(L"INVAR_NO_DCOMP", NULL);
  win_device_teardown();
  for (int k = 0; k < 3; k++) render_win_fresh(&render_wins[k]);
  rw = &render_wins[0];
  if (emb) DestroyWindow(emb);
  if (ov) DestroyWindow(ov);
  if (primary) DestroyWindow(primary);
  if (failed == f0) printf("win_vbuf: never_opaque overlay ignores INVAR_ALLOW_OPAQUE_CLEAR ok\n");
}

// A transparent surface opted in to an opaque chain of its own where its composed one cannot be made (clear_bg 2,
// hostapi embed_attach's opaque_fallback): with DirectComposition it is drawn as a strict one is, pixel for pixel;
// with DirectComposition gone as the device is made again (here INVAR_NO_DCOMP) it is drawn opaque, mb_render_composed
// 0, the first frame after the change showing nothing and asking for the next (so what reads mb_render_composed in the
// next frame's on_before_frame, an embedding host's region, comes before the first opaque frame); its composed chain
// tried again on the strict one's backoff, its own drawn on meanwhile and kept where a try fails; once one is made,
// taken back the same way (that frame showing nothing, its own chain kept on screen till a composed frame is drawn),
// the device not made again. Attached with no DirectComposition at all (embedded), drawn opaque from its first frame.
static IDXGISwapChain1 *chain_of(int wid) {
  RenderWin *back = rw;
  rw = &render_wins[wid];
  IDXGISwapChain1 *c = chain;
  rw = back;
  return c;
}
// A surface's frame presented as the host does, whether or not there is a device (its present may make it again).
static int present_raw(int wid, double red) {
  RenderWin *back = rw;
  rw = &render_wins[wid];
  float r[MB_INST];
  fill_p0_rect(r, 0.0, 0.0, 120.0, 120.0, 0.0, red, 0.2, 0.3, 1.0, 0.0);
  mb_host_render_dirty(0.0, 0.0, 120.0, 120.0);
  int ok = mb_render_present_opts(r, 1, 0.0, 0.0, 0.0, 0);
  rw = back;
  return ok;
}
static uint8_t *canvas_bgra(int wid, int *out_w, int *out_h) {
  RenderWin *back = rw;
  rw = &render_wins[wid];
  ID3D11Texture2D *cv = canvas;
  rw = back;
  if (!cv || !ctx) return NULL;
  D3D11_TEXTURE2D_DESC d;
  cv->GetDesc(&d);
  d.Usage = D3D11_USAGE_STAGING;
  d.BindFlags = 0;
  d.MiscFlags = 0;
  d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
  ID3D11Texture2D *st = NULL;
  if (FAILED(dev->CreateTexture2D(&d, NULL, &st)) || !st) return NULL;
  ctx->CopyResource(st, cv);
  uint8_t *out = NULL;
  D3D11_MAPPED_SUBRESOURCE m;
  if (SUCCEEDED(ctx->Map(st, 0, D3D11_MAP_READ, 0, &m))) {
    out = (uint8_t *)malloc((size_t)d.Width * d.Height * 4u);
    for (UINT y = 0; out && y < d.Height; y++) memcpy(out + (size_t)y * d.Width * 4u, (uint8_t *)m.pData + (size_t)y * m.RowPitch, (size_t)d.Width * 4u);
    ctx->Unmap(st, 0);
  }
  st->Release();
  *out_w = (int)d.Width;
  *out_h = (int)d.Height;
  return out;
}
static void test_opaque_fallback_surface(void) {
  int f0 = failed;
  win_device_teardown();
  for (int k = 0; k < 4; k++) render_win_fresh(&render_wins[k]);
  rw = &render_wins[0];
  SetEnvironmentVariableW(L"INVAR_ALLOW_OPAQUE_CLEAR", NULL);
  SetEnvironmentVariableW(L"INVAR_NO_DCOMP", NULL);
  HWND primary = CreateWindowExW(WS_EX_NOACTIVATE, L"STATIC", L"fallback primary", WS_POPUP | WS_VISIBLE, 30, 30, 520, 200, NULL,
                                 NULL, NULL, NULL);
  HWND side = primary ? CreateWindowExW(0, L"STATIC", L"opted in", WS_CHILD | WS_VISIBLE, 0, 0, 120, 120, primary,
                                        NULL, NULL, NULL) : NULL;
  HWND strict = primary ? CreateWindowExW(0, L"STATIC", L"strict", WS_CHILD | WS_VISIBLE, 200, 0, 120, 120, primary,
                                          NULL, NULL, NULL) : NULL;
  CHECK(primary && side && strict);
  if (!primary || !side || !strict || mb_render_init(primary) != 1 || !dcomp) {
    printf("win_vbuf: opaque fallback: no DirectComposition here, skipped\n");
  } else {
    CHECK(mb_render_open_ex(1, side, 2) == 1 && mb_render_open_ex(3, strict, 1) == 1);
    CHECK(mb_render_composed(1) == 1 && mb_render_composed(3) == 1 && render_wins[1].chain_wait_at == 0.0);
    // With DirectComposition: drawn as the strict one is, pixel for pixel.
    CHECK(strict_present_drawn(1, 0.9) == 1 && strict_present_drawn(3, 0.9) == 1);
    int w1 = 0, h1 = 0, w3 = 0, h3 = 0;
    uint8_t *p1 = canvas_bgra(1, &w1, &h1), *p3 = canvas_bgra(3, &w3, &h3);
    CHECK(p1 && p3 && w1 == w3 && h1 == h3 && memcmp(p1, p3, (size_t)w1 * h1 * 4u) == 0);
    free(p1);
    free(p3);
    uint32_t rebuilds0 = dev_rebuild_count;
    test_present_time_ms = 50000.0;
    strict_lose_device_no_dcomp();
    CHECK(dev != NULL && dev_rebuild_count == rebuilds0 + 1);
    // Composed -> opaque: its own chain made on a dedicated HTTRANSPARENT child HWND, read 0 at once; the strict one
    // waits (as before).
    CHECK(strict_has_chain(1) && mb_render_composed(1) == 0 && !render_win_composed(&render_wins[1]));
    CHECK(render_wins[1].own_hwnd != NULL && GetParent(render_wins[1].own_hwnd) == side);
    CHECK(SendMessageW(render_wins[1].own_hwnd, WM_NCHITTEST, 0, 0) == HTTRANSPARENT);
    mb_render_sync_own_hwnd(1, 140, 130);
    {
      RECT orc = {};
      GetClientRect(render_wins[1].own_hwnd, &orc);
      CHECK(orc.right == 140 && orc.bottom == 130);
    }
    mb_render_sync_own_hwnd(1, 120, 120);
    CHECK(render_wins[1].chain_wait_at == 50100.0 && render_wins[1].chain_wait_n == 1);
    CHECK(!strict_has_chain(3) && mb_render_composed(3) == 0);
    CHECK(mb_render_views_retrying(1) && mb_render_views_retrying(3) && !mb_render_views_retrying(0));
    // The first frame after the change shows nothing and asks for the next at once.
    test_wake_window_last_wid = -1;
    CHECK(strict_present(1, 0.5) == 0);
    CHECK(test_wake_window_last_wid == 1 && test_wake_window_last_ms == 0.0 && render_wins[1].last_presented == 0);
    // The next: the first opaque frame, drawn.
    CHECK(strict_present_drawn(1, 0.5) == 1 && mb_render_composed(1) == 0);
    // Before its time: drawn opaque, no try.
    CHECK(strict_present_drawn(1, 0.45) == 1 && render_wins[1].chain_wait_n == 1);
    // Its time come, DirectComposition still gone: its own chain kept and drawn on, the next try after 200 ms.
    IDXGISwapChain1 *own = chain_of(1);
    test_present_time_ms = render_wins[1].chain_wait_at;
    double at = test_present_time_ms;
    CHECK(strict_present_drawn(1, 0.4) == 1);
    CHECK(chain_of(1) == own && mb_render_composed(1) == 0 && render_wins[1].own_held == NULL);
    CHECK(render_wins[1].chain_wait_n == 2 && render_wins[1].chain_wait_at - at == 200.0);
    // DirectComposition back: at its next try its composed chain made, that frame showing nothing (its own chain kept
    // on screen), read 1 already; the next drawn composed, its own let go of, the device not made again.
    SetEnvironmentVariableW(L"INVAR_NO_DCOMP", NULL);
    test_present_time_ms = render_wins[1].chain_wait_at;
    test_wake_window_last_wid = -1;
    CHECK(strict_present(1, 0.3) == 0);
    CHECK(mb_render_composed(1) == 1 && render_wins[1].own_held == own && chain_of(1) != own);
    CHECK(!mb_render_views_retrying(1) && mb_render_views_retrying(3));
    CHECK(render_wins[1].own_hwnd != NULL && IsWindow(render_wins[1].own_hwnd));
    CHECK(test_wake_window_last_wid == 1 && test_wake_window_last_ms == 0.0 && render_wins[1].chain_wait_at == 0.0);
    CHECK(strict_present_drawn(1, 0.3) == 1 && mb_render_composed(1) == 1 && render_wins[1].own_held == NULL);
    CHECK(render_wins[1].own_hwnd == NULL);
    CHECK(dev_rebuild_count == rebuilds0 + 1);
    test_present_time_ms = 0.0;

    // Changed back within one present, against what mb_render_composed said as the frame came, not the frame drawn
    // last. (1) The device lost and not made again at once (its backoff), drawn composed before: read 0 meanwhile; the
    // surface's own frame makes it again, composed: that frame shows nothing, the next asked for at once, the one
    // after drawn composed. (2) One opened opted in during the backoff (no frame drawn yet), its frame making the device
    // again: the same. (3) Its own chain refused as the device is made again (it waits, nothing drawn), its composed
    // chain made by the try in its frame: the same, the next asked for (else nothing would ask for it).
    HWND late = CreateWindowExW(0, L"STATIC", L"opted in late", WS_CHILD | WS_VISIBLE, 0, 130, 120, 120, primary,
                                NULL, NULL, NULL);
    CHECK(late != NULL);
    for (int path = 1; late && path <= 2; path++) {
      int wid = path == 1 ? 1 : 2;
      dev_lost_until_ms = GetTickCount64() + 600000;
      win_handle_device_lost();
      CHECK(dev == NULL && mb_render_composed(wid) == 0);
      if (path == 2) CHECK(mb_render_open_ex(2, late, 2) == 1 && render_wins[2].composed_shown == 0);
      dev_lost_until_ms = 0;
      test_wake_window_last_wid = -1;
      int before = mb_render_composed(wid);
      CHECK(before == 0 && present_raw(wid, 0.25) == 0);
      CHECK(dev != NULL && mb_render_composed(wid) == 1);
      CHECK(test_wake_window_last_wid == wid && test_wake_window_last_ms == 0.0 && render_wins[wid].last_presented == 0);
      CHECK(strict_present_drawn(wid, 0.25) == 1 && mb_render_composed(wid) == 1);
      if (failed != f0) printf("win_vbuf: opaque fallback: changed back within a present, path %d failed\n", path);
    }
    if (late) {
      dev_lost_until_ms = GetTickCount64() + 600000;
      win_handle_device_lost();
      SetEnvironmentVariableW(L"INVAR_NO_DCOMP", L"1");
      own_chain_refused = side;
      dev_lost_until_ms = 0;
      win_device_rebuild();
      own_chain_refused = NULL;
      CHECK(dev != NULL && !strict_has_chain(1) && render_wins[1].chain_wait_at > 0.0 && mb_render_composed(1) == 0);
      SetEnvironmentVariableW(L"INVAR_NO_DCOMP", NULL);
      mb_render_chains_retry_now();
      test_wake_window_last_wid = -1;
      CHECK(present_raw(1, 0.2) == 0 && mb_render_composed(1) == 1);
      CHECK(test_wake_window_last_wid == 1 && test_wake_window_last_ms == 0.0);
      CHECK(strict_present_drawn(1, 0.2) == 1 && mb_render_composed(1) == 1);
      if (failed != f0) printf("win_vbuf: opaque fallback: changed back within a present, path 3 failed\n");

      // Path 3b: own_chain_refused during rebuild, then DComp stays absent while own_chain_refused clears:
      // win_chain_try falls back to make_own_chain so the opted-in surface is not stranded blank, and keeps retrying.
      dev_lost_until_ms = GetTickCount64() + 600000;
      win_handle_device_lost();
      SetEnvironmentVariableW(L"INVAR_NO_DCOMP", L"1");
      own_chain_refused = side;
      dev_lost_until_ms = 0;
      win_device_rebuild();
      own_chain_refused = NULL;
      CHECK(dev != NULL && !strict_has_chain(1) && render_wins[1].chain_wait_at > 0.0 && mb_render_composed(1) == 0);
      mb_render_chains_retry_now();
      CHECK(present_raw(1, 0.2) == 0 && strict_has_chain(1) && render_wins[1].own_hwnd != NULL &&
            render_wins[1].chain_wait_at > 0.0 && mb_render_composed(1) == 0);
      CHECK(strict_present_drawn(1, 0.2) == 1 && mb_render_composed(1) == 0);
      SetEnvironmentVariableW(L"INVAR_NO_DCOMP", NULL);
      mb_render_chains_retry_now();
      CHECK(present_raw(1, 0.2) == 0 && mb_render_composed(1) == 1);
      CHECK(strict_present_drawn(1, 0.2) == 1 && mb_render_composed(1) == 1 && render_wins[1].own_hwnd == NULL);
    }

    // Forgetting an opted-in surface directly while in opaque fallback destroys own_hwnd synchronously.
    if (late) {
      SetEnvironmentVariableW(L"INVAR_NO_DCOMP", L"1");
      mb_render_forget(2);
      CHECK(mb_render_open_ex(2, late, 2) == 1 && render_wins[2].own_hwnd != NULL);
      HWND saved_own = render_wins[2].own_hwnd;
      CHECK(IsWindow(saved_own) && strict_present_drawn(2, 0.6) == 1);
      mb_render_forget(2);
      CHECK(render_wins[2].own_hwnd == NULL && !IsWindow(saved_own));
      SetEnvironmentVariableW(L"INVAR_NO_DCOMP", NULL);
      DestroyWindow(late);
    }

    // Embedded, no DirectComposition at all: the opted-in one attached opaque, drawn from its first frame, its composed
    // chain tried on its backoff; the strict one not attached (as before). DirectComposition back (a display changed):
    // taken back as above.
    win_device_teardown();
    for (int k = 0; k < 4; k++) render_win_fresh(&render_wins[k]);
    rw = &render_wins[0];
    SetEnvironmentVariableW(L"INVAR_NO_DCOMP", L"1");
    CHECK(mb_render_init(NULL) == 1 && dcomp == NULL);
    CHECK(mb_render_open_ex(1, side, 2) == 1 && mb_render_open_ex(3, strict, 1) == 0);
    CHECK(mb_render_composed(1) == 0 && render_wins[1].chain_wait_at > 0.0);
    CHECK(mb_render_views_retrying(1));
    CHECK(render_wins[1].own_hwnd != NULL && GetParent(render_wins[1].own_hwnd) == side);
    CHECK(strict_present_drawn(1, 0.7) == 1 && mb_render_composed(1) == 0);
    SetEnvironmentVariableW(L"INVAR_NO_DCOMP", NULL);
    mb_render_chains_retry_now();
    CHECK(strict_present(1, 0.7) == 0 && mb_render_composed(1) == 1 && render_wins[1].own_held != NULL);
    CHECK(!mb_render_views_retrying(1));
    CHECK(render_wins[1].own_hwnd != NULL && IsWindow(render_wins[1].own_hwnd));
    CHECK(strict_present_drawn(1, 0.7) == 1 && mb_render_composed(1) == 1 && render_wins[1].own_held == NULL);
    CHECK(render_wins[1].own_hwnd == NULL);
  }
  SetEnvironmentVariableW(L"INVAR_NO_DCOMP", NULL);
  test_present_time_ms = 0.0;
  win_device_teardown();
  for (int k = 0; k < 4; k++) render_win_fresh(&render_wins[k]);
  rw = &render_wins[0];
  if (strict) DestroyWindow(strict);
  if (side) DestroyWindow(side);
  if (primary) DestroyWindow(primary);
  if (failed == f0) printf("win_vbuf: opaque fallback surface ok\n");
}

static int acquire_active_luid(LUID *luid_out) {
  uint64_t gen = 0;
  ID3D11Device *d = (ID3D11Device *)mb_render_device_acquire(&gen);
  if (!d) return 0;
  IDXGIDevice *xd = NULL;
  IDXGIAdapter *a = NULL;
  DXGI_ADAPTER_DESC desc = {};
  int ok = 0;
  if (SUCCEEDED(d->QueryInterface(__uuidof(IDXGIDevice), (void **)&xd)) && xd &&
      SUCCEEDED(xd->GetAdapter(&a)) && a && SUCCEEDED(a->GetDesc(&desc))) {
    if (luid_out) *luid_out = desc.AdapterLuid;
    ok = 1;
  }
  if (a) a->Release();
  if (xd) xd->Release();
  d->Release();
  return ok;
}

struct StderrPipeCapture {
  int saved_fd;
  int pipe_fds[2];
  bool active;
  void begin() {
    saved_fd = -1;
    pipe_fds[0] = -1;
    pipe_fds[1] = -1;
    active = false;
    fflush(stderr);
    int fd = _fileno(stderr);
    if (fd < 0) return;
    if (_pipe(pipe_fds, 16384, _O_BINARY) != 0) return;
    saved_fd = _dup(fd);
    if (saved_fd < 0 || _dup2(pipe_fds[1], fd) != 0) {
      if (saved_fd >= 0) _close(saved_fd);
      _close(pipe_fds[0]);
      _close(pipe_fds[1]);
      saved_fd = -1;
      pipe_fds[0] = pipe_fds[1] = -1;
      return;
    }
    _close(pipe_fds[1]);
    pipe_fds[1] = -1;
    active = true;
  }
  void end(char *buf, size_t cap) {
    if (buf && cap > 0) buf[0] = '\0';
    if (!active) return;
    fflush(stderr);
    int fd = _fileno(stderr);
    if (fd >= 0 && saved_fd >= 0) _dup2(saved_fd, fd);
    if (saved_fd >= 0) {
      _close(saved_fd);
      saved_fd = -1;
    }
    size_t total = 0;
    if (buf && cap > 1 && pipe_fds[0] >= 0) {
      for (;;) {
        int r = _read(pipe_fds[0], buf + total, (unsigned int)(cap - 1 - total));
        if (r <= 0) break;
        total += (size_t)r;
        if (total + 1 >= cap) break;
      }
      buf[total] = '\0';
    }
    if (pipe_fds[0] >= 0) {
      _close(pipe_fds[0]);
      pipe_fds[0] = -1;
    }
    active = false;
  }
};

static int g_probe_log_n = 0;
static int g_probe_log_pref[8];
static int g_probe_log_ok[8];
static void record_probe_log(int is_preferred, int ok) {
  if (g_probe_log_n < 8) {
    g_probe_log_pref[g_probe_log_n] = is_preferred;
    g_probe_log_ok[g_probe_log_n] = ok;
    g_probe_log_n++;
  }
}
static uint64_t g_test_pref_now_ms = 1000ULL;
static uint64_t test_pref_clock_ms(void) { return g_test_pref_now_ms; }

static void test_preferred_adapter_luid(void) {
  int f0 = failed;
  win_device_teardown();
  for (int k = 0; k < 4; k++) render_win_fresh(&render_wins[k]);
  rw = &render_wins[0];
  SetEnvironmentVariableW(L"INVAR_NO_DCOMP", NULL);
  SetEnvironmentVariableW(L"INVAR_ALLOW_OPAQUE_CLEAR", NULL);
  mb_render_set_preferred_adapter_luid(0, 0);
  test_treat_adapter_as_hardware = 0;
  test_force_adapter_software = 0;
  test_fail_pipeline_count = 0;
  test_fail_preferred_create_device = 0;
  test_fail_default_hardware_device = 0;
  test_force_warm_luid_mismatch = 0;
  test_force_default_luid_mismatch = 0;
  test_probe_log_fn = NULL;
  test_preferred_now_ms_fn = NULL;

  IDXGIFactory1 *factory = NULL;
  CHECK(SUCCEEDED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), (void **)&factory)) && factory != NULL);
  LUID luid0 = {0, 0};
  LUID luid1 = {0, 0};
  LUID sw_luid = {0, 0};
  bool have_luid0 = false;
  bool have_luid1 = false;
  bool have_sw = false;
  if (factory) {
    for (UINT i = 0; i < 16; i++) {
      IDXGIAdapter1 *cand = NULL;
      if (FAILED(factory->EnumAdapters1(i, &cand)) || !cand) break;
      DXGI_ADAPTER_DESC1 desc = {};
      if (SUCCEEDED(cand->GetDesc1(&desc))) {
        if (!have_luid0) {
          luid0 = desc.AdapterLuid;
          have_luid0 = true;
        } else if (!have_luid1 &&
                   (desc.AdapterLuid.LowPart != luid0.LowPart || desc.AdapterLuid.HighPart != luid0.HighPart)) {
          luid1 = desc.AdapterLuid;
          have_luid1 = true;
        }
        if (!have_sw && win_adapter_is_software(cand)) {
          sw_luid = desc.AdapterLuid;
          have_sw = true;
        }
      }
      cand->Release();
    }
    factory->Release();
  }
  CHECK(have_luid0);
  if (!have_luid0) return;
  LUID target_luid = have_luid1 ? luid1 : luid0;

  char err_buf[8192];
  StderrPipeCapture cap;
  LUID got = {0, 0};

  // 0. Real software adapter rejection: never preempts hardware and never passes WARP hardware recovery probe.
  if (have_sw) {
    mb_render_set_preferred_adapter_luid(sw_luid.LowPart, sw_luid.HighPart);
    cap.begin();
    int ok_sw = mb_render_init(NULL);
    cap.end(err_buf, sizeof err_buf);
    CHECK(ok_sw == 1);
    CHECK(strstr(err_buf, "is a software adapter; falling back to default hardware adapter") != NULL);

    // WARP recovery probe must reject software-only adapters instead of falsely clearing using_warp_fallback.
    test_hw_probe_fn = NULL;
    is_offscreen_mode = 0;
    initial_device_is_warp = 0;
    using_warp_fallback = 1;
    g_probe_log_n = 0;
    test_probe_log_fn = record_probe_log;
    int sw_rec = win_try_recover_hardware();
    test_probe_log_fn = NULL;
    if (device_is_software) {
      CHECK(sw_rec == 0 && using_warp_fallback == 1);
      CHECK(g_probe_log_n == 1 && g_probe_log_pref[0] == 0 && g_probe_log_ok[0] == 0);
    }
    using_warp_fallback = 0;
    win_device_teardown();
  }

  // On GPU-less CI runners where every enumerated adapter is software, treat adapters as hardware for the
  // multi-GPU hardware selection, pipeline-fallback, and recovery-probe path tests below.
  test_treat_adapter_as_hardware = 1;

  // 1. Existing hardware adapter LUID selects that adapter and win_adapter_say prints luid=0x...:0x...
  mb_render_set_preferred_adapter_luid(target_luid.LowPart, target_luid.HighPart);
  cap.begin();
  int ok1 = mb_render_init(NULL);
  cap.end(err_buf, sizeof err_buf);
  CHECK(ok1 == 1);
  CHECK(acquire_active_luid(&got) && got.LowPart == target_luid.LowPart && got.HighPart == target_luid.HighPart);
  char want_luid_str[64];
  snprintf(want_luid_str, sizeof want_luid_str, "luid=0x%08lx:0x%08lx",
           (unsigned long)(uint32_t)target_luid.HighPart, (unsigned long)target_luid.LowPart);
  CHECK(strstr(err_buf, want_luid_str) != NULL);

  // 2a. Non-existent LUID falls back to default hardware adapter (Option B) and logs.
  win_device_teardown();
  mb_render_set_preferred_adapter_luid(0xdeadbeefu, 0x12345678);
  cap.begin();
  int ok2a = mb_render_init(NULL);
  cap.end(err_buf, sizeof err_buf);
  CHECK(ok2a == 1);
  CHECK(acquire_active_luid(&got) && !(got.LowPart == 0xdeadbeefu && got.HighPart == 0x12345678));
  CHECK(strstr(err_buf, "preferred adapter luid=0x12345678:0xdeadbeef not found") != NULL);

  // 2b. Found LUID whose D3D11CreateDevice fails falls back to default hardware adapter (Option B) and logs hr=.
  win_device_teardown();
  mb_render_set_preferred_adapter_luid(target_luid.LowPart, target_luid.HighPart);
  test_fail_preferred_create_device = 2;
  cap.begin();
  int ok2b = mb_render_init(NULL);
  cap.end(err_buf, sizeof err_buf);
  test_fail_preferred_create_device = 0;
  CHECK(ok2b == 1);
  CHECK(acquire_active_luid(&got) && got.LowPart == luid0.LowPart && got.HighPart == luid0.HighPart);
  CHECK(strstr(err_buf, "D3D11CreateDevice failed (hr=0x") != NULL);

  // 2c. Cold start (no WarmStart): found LUID whose D3D11CreateDevice succeeds but make_pipeline() fails falls back
  // to default hardware in the same mb_render_init() call, marks preferred LUID degraded, and fires device_restored
  // notifications so resources invalidated by the failed attempt's win_device_teardown() are reloaded.
  win_device_teardown();
  mb_render_set_preferred_adapter_luid(target_luid.LowPart, target_luid.HighPart);
  int cold_img_rest0 = test_image_restored_calls;
  int cold_st_rest0 = test_stream_restored_calls;
  int cold_vw_rest0 = test_views_restored_calls;
  test_fail_pipeline_count = 1;
  if (!have_luid1) test_force_default_luid_mismatch = 1;
  cap.begin();
  int ok2c = mb_render_init(NULL);
  cap.end(err_buf, sizeof err_buf);
  test_force_default_luid_mismatch = 0;
  test_fail_pipeline_count = 0;
  CHECK(ok2c == 1 && using_warp_fallback == 0);
  CHECK(acquire_active_luid(&got) && got.LowPart == luid0.LowPart && got.HighPart == luid0.HighPart);
  CHECK(preferred_luid_is_degraded(target_luid.LowPart, target_luid.HighPart));
  CHECK(test_image_restored_calls == cold_img_rest0 + 1);
  CHECK(test_stream_restored_calls == cold_st_rest0 + 1);
  CHECK(test_views_restored_calls == cold_vw_rest0 + 1);
  CHECK(strstr(err_buf, "failed pipeline/surface init; falling back to default hardware adapter") != NULL);

  // 3. (0, 0) clears preference (and degraded state) and restores default adapter with no preferred-adapter log.
  mb_render_set_preferred_adapter_luid(0, 0);
  uint32_t chk_lo = 1;
  int32_t chk_hi = 1;
  CHECK(!preferred_luid_get(&chk_lo, &chk_hi) && chk_lo == 0u && chk_hi == 0);
  CHECK(!preferred_luid_is_degraded(target_luid.LowPart, target_luid.HighPart));
  win_device_teardown();
  cap.begin();
  int ok3 = mb_render_init(NULL);
  cap.end(err_buf, sizeof err_buf);
  CHECK(ok3 == 1);
  CHECK(acquire_active_luid(&got) && got.LowPart == luid0.LowPart && got.HighPart == luid0.HighPart);
  CHECK(strstr(err_buf, "preferred adapter") == NULL);

  // 4a. WarmStart always warms default adapter even if a preferred LUID was set earlier, so clearing to (0, 0)
  // before mb_render_init() never inherits a stale non-default adapter.
  win_device_teardown();
  mb_render_set_preferred_adapter_luid(target_luid.LowPart, target_luid.HighPart);
  warm_made = false;
  warm_thread = CreateThread(NULL, 0, warm_make, NULL, 0, NULL);
  CHECK(warm_thread != NULL);
  CHECK(warm_thread && WaitForSingleObject(warm_thread, 5000) == WAIT_OBJECT_0);
  mb_render_set_preferred_adapter_luid(0, 0);
  CHECK(mb_render_init(NULL) == 1);
  CHECK(acquire_active_luid(&got) && got.LowPart == luid0.LowPart && got.HighPart == luid0.HighPart);

  // 4b. WarmStart mismatch with non-existent LUID keeps the warmed default device (no redundant teardown).
  win_device_teardown();
  mb_render_set_preferred_adapter_luid(0, 0);
  warm_made = false;
  warm_thread = CreateThread(NULL, 0, warm_make, NULL, 0, NULL);
  CHECK(warm_thread != NULL);
  CHECK(warm_thread && WaitForSingleObject(warm_thread, 5000) == WAIT_OBJECT_0);
  ID3D11Device *dev_warm_keep = dev;
  uint64_t gen_warm_keep = mb_render_device_gen();
  mb_render_set_preferred_adapter_luid(0xdeadbeefu, 0x12345678);
  cap.begin();
  int ok4b = mb_render_init(NULL);
  cap.end(err_buf, sizeof err_buf);
  CHECK(ok4b == 1);
  CHECK(dev_warm_keep != NULL && dev == dev_warm_keep);
  CHECK(mb_render_device_gen() == gen_warm_keep + 1);
  CHECK(strstr(err_buf, "keeping warmed default adapter") != NULL);

  // 4c. WarmStart mismatch with existing target LUID tears down, rebuilds onto target LUID, and fires
  // device_restored notifications so pre-init uploaded resources are not stranded in needs_reload.
  win_device_teardown();
  mb_render_set_preferred_adapter_luid(0, 0);
  warm_made = false;
  warm_thread = CreateThread(NULL, 0, warm_make, NULL, 0, NULL);
  CHECK(warm_thread != NULL);
  CHECK(warm_thread && WaitForSingleObject(warm_thread, 5000) == WAIT_OBJECT_0);
  ID3D11Device *dev_warm_rebuild_old = dev;
  if (dev_warm_rebuild_old) dev_warm_rebuild_old->AddRef();
  uint64_t gen_warm_rebuild = mb_render_device_gen();
  int img_restored_before = test_image_restored_calls;
  int st_restored_before = test_stream_restored_calls;
  int vw_restored_before = test_views_restored_calls;
  mb_render_set_preferred_adapter_luid(target_luid.LowPart, target_luid.HighPart);
  if (!have_luid1) test_force_warm_luid_mismatch = 1;
  CHECK(mb_render_init(NULL) == 1);
  test_force_warm_luid_mismatch = 0;
  CHECK(dev_warm_rebuild_old != NULL && dev != dev_warm_rebuild_old);
  if (dev_warm_rebuild_old) dev_warm_rebuild_old->Release();
  CHECK(mb_render_device_gen() >= gen_warm_rebuild + 2);
  CHECK(acquire_active_luid(&got) && got.LowPart == target_luid.LowPart && got.HighPart == target_luid.HighPart);
  CHECK(test_image_restored_calls == img_restored_before + 1);
  CHECK(test_stream_restored_calls == st_restored_before + 1);
  CHECK(test_views_restored_calls == vw_restored_before + 1);

  // 4d. win_device_rebuild() honors preferred LUID, and falls back to default hardware in the same call when
  // preferred adapter's pipeline fails (marking preferred degraded without falling back to WARP).
  mb_render_set_preferred_adapter_luid(target_luid.LowPart, target_luid.HighPart);
  win_device_teardown();
  dev_lost_until_ms = 0;
  dev_lost_streak = 0;
  hw_rebuild_fails = 0;
  initial_device_is_warp = 0;
  is_offscreen_mode = 0;
  CHECK(win_device_rebuild() == 1);
  CHECK(acquire_active_luid(&got) && got.LowPart == target_luid.LowPart && got.HighPart == target_luid.HighPart);

  win_device_teardown();
  dev_lost_until_ms = 0;
  dev_lost_streak = 0;
  hw_rebuild_fails = 0;
  g_test_pref_now_ms = 1000ULL;
  test_preferred_now_ms_fn = test_pref_clock_ms;
  test_fail_pipeline_count = 1;
  if (!have_luid1) test_force_default_luid_mismatch = 1;
  cap.begin();
  int rb_pipe_ok = win_device_rebuild();
  cap.end(err_buf, sizeof err_buf);
  test_force_default_luid_mismatch = 0;
  test_fail_pipeline_count = 0;
  CHECK(rb_pipe_ok == 1 && using_warp_fallback == 0 && hw_rebuild_fails == 0);
  CHECK(acquire_active_luid(&got) && got.LowPart == luid0.LowPart && got.HighPart == luid0.HighPart);
  CHECK(preferred_luid_is_degraded(target_luid.LowPart, target_luid.HighPart));
  CHECK(strstr(err_buf, "failed pipeline/swapchain rebuild; falling back to default hardware adapter") != NULL);

  // 4e. win_try_recover_hardware(): degraded preferred LUID is skipped during cooldown (probes default only, never
  // thrashes WARP); once the bounded cooldown expires it is retried automatically without re-calling the setter,
  // recovers onto target_luid, and clears the degraded state.
  test_hw_probe_fn = NULL;
  is_offscreen_mode = 0;
  initial_device_is_warp = 0;
  g_test_pref_now_ms = 1000ULL + 60000ULL;
  CHECK(preferred_luid_is_degraded(target_luid.LowPart, target_luid.HighPart));
  g_probe_log_n = 0;
  test_probe_log_fn = record_probe_log;
  using_warp_fallback = 1;
  if (!have_luid1) test_force_default_luid_mismatch = 1;
  CHECK(win_try_recover_hardware() == 1 && using_warp_fallback == 0);
  test_force_default_luid_mismatch = 0;
  CHECK(g_probe_log_n == 1 && g_probe_log_pref[0] == 0 && g_probe_log_ok[0] == 1);
  CHECK(acquire_active_luid(&got) && got.LowPart == luid0.LowPart && got.HighPart == luid0.HighPart);

  // Cooldown expired: without calling mb_render_set_preferred_adapter_luid(), preferred GPU is retried and restored.
  g_test_pref_now_ms = 1000ULL + MB_WIN_PREFERRED_DEGRADED_COOLDOWN_MS;
  CHECK(!preferred_luid_is_degraded(target_luid.LowPart, target_luid.HighPart));
  g_probe_log_n = 0;
  using_warp_fallback = 1;
  CHECK(win_try_recover_hardware() == 1 && using_warp_fallback == 0);
  CHECK(g_probe_log_n == 1 && g_probe_log_pref[0] == 1 && g_probe_log_ok[0] == 1);
  CHECK(acquire_active_luid(&got) && got.LowPart == target_luid.LowPart && got.HighPart == target_luid.HighPart);
  CHECK(!preferred_luid_is_degraded(target_luid.LowPart, target_luid.HighPart));

  mb_render_set_preferred_adapter_luid(0xdeadbeefu, 0x12345678);
  g_probe_log_n = 0;
  using_warp_fallback = 1;
  CHECK(win_try_recover_hardware() == 1 && using_warp_fallback == 0);
  CHECK(g_probe_log_n == 1 && g_probe_log_pref[0] == 0 && g_probe_log_ok[0] == 1);
  CHECK(acquire_active_luid(&got) && got.LowPart == luid0.LowPart && got.HighPart == luid0.HighPart);
  test_probe_log_fn = NULL;
  test_preferred_now_ms_fn = NULL;

  // 4f. Embed host mode (mb_render_init(NULL)): DirectComposition is optional, so missing DComp on the preferred GPU
  // keeps the preferred adapter (never tears down or switches to default hardware) so shared-texture hosts stay on the
  // requested adapter.
  win_device_teardown();
  mb_render_set_preferred_adapter_luid(target_luid.LowPart, target_luid.HighPart);
  SetEnvironmentVariableW(L"INVAR_NO_DCOMP", L"1");
  CHECK(mb_render_init(NULL) == 1 && dcomp == NULL);
  CHECK(acquire_active_luid(&got) && got.LowPart == target_luid.LowPart && got.HighPart == target_luid.HighPart);
  CHECK(!preferred_luid_is_degraded(target_luid.LowPart, target_luid.HighPart));
  SetEnvironmentVariableW(L"INVAR_NO_DCOMP", NULL);

  // 4g. Cold-start preferred pipeline failure + default hardware failure falls back to WARP with using_warp_fallback=1
  // (not locked in initial_device_is_warp=1): steps along the real 60s frame probe gate across the 5-minute degraded
  // cooldown (60s..240s stay on WARP), then recovers onto the preferred hardware adapter at 300s.
  win_device_teardown();
  mb_render_set_preferred_adapter_luid(target_luid.LowPart, target_luid.HighPart);
  const uint64_t t4g_start = 5000ULL;
  g_test_pref_now_ms = t4g_start;
  test_preferred_now_ms_fn = test_pref_clock_ms;
  test_fail_pipeline_count = 1;
  test_fail_default_hardware_device = 1;
  int ok4g = mb_render_init(NULL);
  test_fail_pipeline_count = 0;
  CHECK(ok4g == 1);
  CHECK(initial_device_is_warp == 0 && device_is_software == 0 && using_warp_fallback == 1 && render_software == 1);
  CHECK(warp_hw_probe_at_ms == t4g_start + 60000ULL);
  CHECK(preferred_luid_is_degraded(target_luid.LowPart, target_luid.HighPart));

  test_probe_log_fn = record_probe_log;
  if (!have_luid1) test_force_default_luid_mismatch = 1;
  for (uint64_t step = 1; step <= 4; step++) {
    g_test_pref_now_ms = t4g_start + step * 60000ULL;
    CHECK(win_preferred_now_ms() >= warp_hw_probe_at_ms);
    CHECK(preferred_luid_is_degraded(target_luid.LowPart, target_luid.HighPart));
    g_probe_log_n = 0;
    CHECK(win_try_recover_hardware() == 0 && using_warp_fallback == 1);
    CHECK(g_probe_log_n == 1 && g_probe_log_pref[0] == 0 && g_probe_log_ok[0] == 0);
    CHECK(warp_hw_probe_at_ms == g_test_pref_now_ms + 60000ULL);
  }
  test_force_default_luid_mismatch = 0;

  g_test_pref_now_ms = t4g_start + MB_WIN_PREFERRED_DEGRADED_COOLDOWN_MS;
  CHECK(win_preferred_now_ms() >= warp_hw_probe_at_ms);
  CHECK(!preferred_luid_is_degraded(target_luid.LowPart, target_luid.HighPart));
  g_probe_log_n = 0;
  CHECK(win_try_recover_hardware() == 1 && using_warp_fallback == 0 && initial_device_is_warp == 0);
  CHECK(g_probe_log_n == 1 && g_probe_log_pref[0] == 1 && g_probe_log_ok[0] == 1);
  CHECK(acquire_active_luid(&got) && got.LowPart == target_luid.LowPart && got.HighPart == target_luid.HighPart);
  CHECK(!preferred_luid_is_degraded(target_luid.LowPart, target_luid.HighPart));

  // 4h. Cold-start preferred + default hardware D3D11CreateDevice double-failure falls back to recoverable WARP
  // (using_warp_fallback=1, initial_device_is_warp=0, armed probe) and recovers onto preferred once healthy.
  win_device_teardown();
  mb_render_set_preferred_adapter_luid(target_luid.LowPart, target_luid.HighPart);
  const uint64_t t4h_start = 400000ULL;
  g_test_pref_now_ms = t4h_start;
  test_fail_preferred_create_device = 2;
  test_fail_default_hardware_device = 1;
  int ok4h = mb_render_init(NULL);
  test_fail_preferred_create_device = 0;
  test_fail_default_hardware_device = 0;
  CHECK(ok4h == 1);
  CHECK(initial_device_is_warp == 0 && device_is_software == 0 && using_warp_fallback == 1 && render_software == 1);
  CHECK(warp_hw_probe_at_ms > t4h_start && warp_hw_probe_at_ms == t4h_start + 60000ULL);
  g_test_pref_now_ms = t4h_start + 60000ULL;
  CHECK(win_preferred_now_ms() >= warp_hw_probe_at_ms);
  g_probe_log_n = 0;
  CHECK(win_try_recover_hardware() == 1 && using_warp_fallback == 0 && initial_device_is_warp == 0);
  CHECK(g_probe_log_n == 1 && g_probe_log_pref[0] == 1 && g_probe_log_ok[0] == 1);
  CHECK(acquire_active_luid(&got) && got.LowPart == target_luid.LowPart && got.HighPart == target_luid.HighPart);

  // 4i. Cold-start preferred + default hardware pipeline double-failure falls through Stage 2 to Stage 3 WARP and
  // returns 1 (never returns 0 while healthy WARP is available), with recoverable WARP armed.
  win_device_teardown();
  mb_render_set_preferred_adapter_luid(target_luid.LowPart, target_luid.HighPart);
  const uint64_t t4i_start = 500000ULL;
  g_test_pref_now_ms = t4i_start;
  test_fail_pipeline_count = 2;
  if (!have_luid1) test_force_default_luid_mismatch = 1;
  int ok4i = mb_render_init(NULL);
  test_force_default_luid_mismatch = 0;
  CHECK(ok4i == 1 && test_fail_pipeline_count == 0);
  test_fail_pipeline_count = 0;
  CHECK(initial_device_is_warp == 0 && device_is_software == 0 && using_warp_fallback == 1 && render_software == 1);
  CHECK(warp_hw_probe_at_ms == t4i_start + 60000ULL);
  CHECK(preferred_luid_is_degraded(target_luid.LowPart, target_luid.HighPart));

  // 4j. Preferred == system default (no mismatch hook): respects 5-minute cooldown with zero probes and zero teardowns,
  // synchronously falls back to WARP (never device-less, returns 0) if post-cooldown rebuild still fails pipeline,
  // re-arms cooldown for another 5 minutes, and recovers cleanly once healthy.
  win_device_teardown();
  mb_render_set_preferred_adapter_luid(luid0.LowPart, luid0.HighPart);
  const uint64_t t4j_start = 600000ULL;
  g_test_pref_now_ms = t4j_start;
  test_force_default_luid_mismatch = 0;
  test_fail_default_hardware_device = 0;
  test_fail_pipeline_count = 1;
  CHECK(mb_render_init(NULL) == 1);
  test_fail_pipeline_count = 0;
  CHECK(initial_device_is_warp == 0 && device_is_software == 0 && using_warp_fallback == 1 && render_software == 1);
  CHECK(preferred_luid_is_degraded(luid0.LowPart, luid0.HighPart));
  uint64_t gen_warp = mb_render_device_gen();

  for (uint64_t step = 1; step <= 4; step++) {
    g_test_pref_now_ms = t4j_start + step * 60000ULL;
    CHECK(win_preferred_now_ms() >= warp_hw_probe_at_ms);
    g_probe_log_n = 0;
    CHECK(win_try_recover_hardware() == 0);
    CHECK(g_probe_log_n == 0);
    CHECK(mb_render_device_gen() == gen_warp);
    CHECK(using_warp_fallback == 1);
    CHECK(warp_hw_probe_at_ms == g_test_pref_now_ms + 60000ULL);
  }

  g_test_pref_now_ms = t4j_start + MB_WIN_PREFERRED_DEGRADED_COOLDOWN_MS;
  CHECK(win_preferred_now_ms() >= warp_hw_probe_at_ms);
  test_fail_pipeline_count = 1;
  g_probe_log_n = 0;
  CHECK(win_try_recover_hardware() == 0);
  test_fail_pipeline_count = 0;
  CHECK(dev != NULL && ctx != NULL);
  CHECK(using_warp_fallback == 1 && initial_device_is_warp == 0);
  CHECK(preferred_luid_is_degraded(luid0.LowPart, luid0.HighPart));
  CHECK(warp_hw_probe_at_ms == g_test_pref_now_ms + 60000ULL);
  uint64_t gen_warp2 = mb_render_device_gen();

  g_test_pref_now_ms = t4j_start + MB_WIN_PREFERRED_DEGRADED_COOLDOWN_MS + 60000ULL;
  CHECK(win_preferred_now_ms() >= warp_hw_probe_at_ms);
  g_probe_log_n = 0;
  CHECK(win_try_recover_hardware() == 0);
  CHECK(g_probe_log_n == 0);
  CHECK(mb_render_device_gen() == gen_warp2);
  CHECK(using_warp_fallback == 1);

  g_test_pref_now_ms = t4j_start + 2ULL * MB_WIN_PREFERRED_DEGRADED_COOLDOWN_MS;
  test_fail_pipeline_count = 0;
  g_probe_log_n = 0;
  CHECK(win_try_recover_hardware() == 1);
  CHECK(using_warp_fallback == 0 && initial_device_is_warp == 0);
  CHECK(acquire_active_luid(&got) && got.LowPart == luid0.LowPart && got.HighPart == luid0.HighPart);

  // 4k. Synchronous WARP restore inside win_try_recover_hardware() also fails: must NOT poison hw_rebuild_fails to 3,
  // so once hardware recovers a subsequent win_device_rebuild() retries hardware and succeeds.
  win_device_teardown();
  mb_render_set_preferred_adapter_luid(luid0.LowPart, luid0.HighPart);
  const uint64_t t4k_start = 1300000ULL;
  g_test_pref_now_ms = t4k_start;
  test_force_default_luid_mismatch = 0;
  test_fail_default_hardware_device = 0;
  test_fail_pipeline_count = 1;
  CHECK(mb_render_init(NULL) == 1);
  test_fail_pipeline_count = 0;
  CHECK(initial_device_is_warp == 0 && using_warp_fallback == 1);

  g_test_pref_now_ms = t4k_start + MB_WIN_PREFERRED_DEGRADED_COOLDOWN_MS;
  test_fail_pipeline_count = 2;
  CHECK(win_try_recover_hardware() == 0);
  CHECK(test_fail_pipeline_count == 0);
  CHECK(dev == NULL && hw_rebuild_fails == 1);

  mb_render_set_preferred_adapter_luid(luid0.LowPart, luid0.HighPart);
  dev_lost_until_ms = 0;
  CHECK(win_device_rebuild() == 1);
  CHECK(dev != NULL && ctx != NULL && using_warp_fallback == 0 && initial_device_is_warp == 0 && hw_rebuild_fails == 0);
  CHECK(acquire_active_luid(&got) && got.LowPart == luid0.LowPart && got.HighPart == luid0.HighPart);

  // 4l. Hardware recovery rebuild gets a software adapter (e.g. Microsoft Basic Render Driver): win_try_recover_hardware()
  // returns 0, keeps using_warp_fallback=1 and the 60s probe schedule, and later recovers onto hardware once healthy.
  win_device_teardown();
  mb_render_set_preferred_adapter_luid(target_luid.LowPart, target_luid.HighPart);
  const uint64_t t4l_start = 1700000ULL;
  g_test_pref_now_ms = t4l_start;
  test_fail_preferred_create_device = 2;
  test_fail_default_hardware_device = 1;
  CHECK(mb_render_init(NULL) == 1);
  test_fail_preferred_create_device = 0;
  test_fail_default_hardware_device = 0;
  CHECK(initial_device_is_warp == 0 && using_warp_fallback == 1);

  g_test_pref_now_ms = t4l_start + 60000ULL;
  CHECK(win_preferred_now_ms() >= warp_hw_probe_at_ms);
  test_hw_probe_fn = []() -> int { return 1; };
  test_force_adapter_software = 1;
  CHECK(win_try_recover_hardware() == 0);
  test_force_adapter_software = 0;
  test_hw_probe_fn = NULL;
  CHECK(dev != NULL && ctx != NULL);
  CHECK(device_is_software == 1 && using_warp_fallback == 1 && initial_device_is_warp == 0);
  CHECK(warp_hw_probe_at_ms == g_test_pref_now_ms + 60000ULL);

  g_test_pref_now_ms += 60000ULL;
  CHECK(win_preferred_now_ms() >= warp_hw_probe_at_ms);
  CHECK(win_try_recover_hardware() == 1);
  CHECK(using_warp_fallback == 0 && device_is_software == 0 && initial_device_is_warp == 0);
  CHECK(acquire_active_luid(&got) && got.LowPart == target_luid.LowPart && got.HighPart == target_luid.HighPart);

  // True WARP-only machine (no preferred hardware device created): keeps initial_device_is_warp == 1.
  win_device_teardown();
  mb_render_set_preferred_adapter_luid(0, 0);
  test_fail_default_hardware_device = 1;
  CHECK(mb_render_init(NULL) == 1);
  CHECK(initial_device_is_warp == 1 && using_warp_fallback == 0);

  test_fail_default_hardware_device = 0;
  test_force_default_luid_mismatch = 0;
  test_force_adapter_software = 0;
  test_hw_probe_fn = NULL;
  test_probe_log_fn = NULL;
  test_preferred_now_ms_fn = NULL;
  test_treat_adapter_as_hardware = 0;
  mb_render_set_preferred_adapter_luid(0, 0);
  win_device_teardown();
  if (failed == f0) printf("win_vbuf: preferred adapter luid ok\n");
}

// mb_render_init on a device that answers no IDXGIDevice1 (a driver reset left it half made): 0, everything let go
// (no NULL called through), and a device made again after
static void test_render_init_no_dxgi(void) {
  fail_qi_dxgi_count = 10;
  CHECK(mb_render_init(NULL) == 0);
  CHECK(fail_qi_dxgi_count < 10);
  fail_qi_dxgi_count = 0;
  CHECK(dev == NULL && ctx == NULL && dxgi_factory == NULL);
  printf("win_vbuf: mb_render_init without a DXGI device ok\n");
}

static uint8_t *render_rgba_pixels_of(const float *inst, int32_t count, double r, double g, double b, double scale,
                                      int pw, int ph) {
  size_t bytes = (size_t)pw * (size_t)ph * 4u;
  uint8_t *out = (uint8_t *)calloc(1, bytes);
  if (!out) return NULL;
  test_out_bytes_len = bytes;
  if (!mb_render_pixels_of(inst, count, r, g, b, scale, pw, ph, out)) {
    free(out);
    return NULL;
  }
  return out;
}

static void test_stream_hole_glass_blur(void) {
  const int VW = 400, VH = 300;
  const int PW = VW * 2, PH = VH * 2;
  const size_t tex_bytes = (size_t)VW * (size_t)VH * 4u;
  uint8_t *stripe_bgra = (uint8_t *)malloc(tex_bytes);
  uint8_t *red_bgra = (uint8_t *)malloc(tex_bytes);
  uint8_t *green_bgra = (uint8_t *)malloc(tex_bytes);
  uint8_t *split_rb_bgra = (uint8_t *)malloc(tex_bytes);
  uint8_t *step_bgra = (uint8_t *)malloc(tex_bytes);
  CHECK(stripe_bgra != NULL && red_bgra != NULL && green_bgra != NULL && split_rb_bgra != NULL && step_bgra != NULL);
  if (!stripe_bgra || !red_bgra || !green_bgra || !split_rb_bgra || !step_bgra) {
    free(stripe_bgra);
    free(red_bgra);
    free(green_bgra);
    free(split_rb_bgra);
    free(step_bgra);
    return;
  }
  for (int y = 0; y < VH; y++) {
    for (int x = 0; x < VW; x++) {
      size_t off = ((size_t)y * (size_t)VW + (size_t)x) * 4u;
      if (((x / 4) & 1) == 0) {
        stripe_bgra[off + 0] = 0;
        stripe_bgra[off + 1] = 0;
        stripe_bgra[off + 2] = 0;
        stripe_bgra[off + 3] = 255;
      } else {
        // Bright blue RGB(35, 158, 207) -> BGRA(207, 158, 35, 255)
        stripe_bgra[off + 0] = 207;
        stripe_bgra[off + 1] = 158;
        stripe_bgra[off + 2] = 35;
        stripe_bgra[off + 3] = 255;
      }
      // Solid bright red RGB(230, 40, 40) -> BGRA(40, 40, 230, 255)
      red_bgra[off + 0] = 40;
      red_bgra[off + 1] = 40;
      red_bgra[off + 2] = 230;
      red_bgra[off + 3] = 255;
      // Solid green RGB(30, 220, 40) -> BGRA(40, 220, 30, 255)
      green_bgra[off + 0] = 40;
      green_bgra[off + 1] = 220;
      green_bgra[off + 2] = 30;
      green_bgra[off + 3] = 255;
      // Left red / right blue for c2 UV sub-rect check; left black / right blue for step-edge blur width check
      if (x < VW / 2) {
        split_rb_bgra[off + 0] = 40;
        split_rb_bgra[off + 1] = 40;
        split_rb_bgra[off + 2] = 230;
        split_rb_bgra[off + 3] = 255;
        step_bgra[off + 0] = 0;
        step_bgra[off + 1] = 0;
        step_bgra[off + 2] = 0;
        step_bgra[off + 3] = 255;
      } else {
        split_rb_bgra[off + 0] = 207;
        split_rb_bgra[off + 1] = 158;
        split_rb_bgra[off + 2] = 35;
        split_rb_bgra[off + 3] = 255;
        step_bgra[off + 0] = 207;
        step_bgra[off + 1] = 158;
        step_bgra[off + 2] = 35;
        step_bgra[off + 3] = 255;
      }
    }
  }

  ID3D11Texture2D *stripe_tex = NULL, *red_tex = NULL, *green_tex = NULL, *split_rb_tex = NULL, *step_tex = NULL;
  ID3D11ShaderResourceView *stripe_srv = make_bgra_srv(VW, VH, stripe_bgra, &stripe_tex);
  ID3D11ShaderResourceView *red_srv = make_bgra_srv(VW, VH, red_bgra, &red_tex);
  ID3D11ShaderResourceView *green_srv = make_bgra_srv(VW, VH, green_bgra, &green_tex);
  ID3D11ShaderResourceView *split_rb_srv = make_bgra_srv(VW, VH, split_rb_bgra, &split_rb_tex);
  ID3D11ShaderResourceView *step_srv = make_bgra_srv(VW, VH, step_bgra, &step_tex);
  free(stripe_bgra);
  free(red_bgra);
  free(green_bgra);
  free(split_rb_bgra);
  free(step_bgra);
  CHECK(stripe_srv != NULL && red_srv != NULL && green_srv != NULL && split_rb_srv != NULL && step_srv != NULL);
  if (!stripe_srv || !red_srv || !green_srv || !split_rb_srv || !step_srv) {
    if (stripe_srv) stripe_srv->Release();
    if (red_srv) red_srv->Release();
    if (green_srv) green_srv->Release();
    if (split_rb_srv) split_rb_srv->Release();
    if (step_srv) step_srv->Release();
    if (stripe_tex) stripe_tex->Release();
    if (red_tex) red_tex->Release();
    if (green_tex) green_tex->Release();
    if (split_rb_tex) split_rb_tex->Release();
    if (step_tex) step_tex->Release();
    return;
  }

  // 1. 14pt Gaussian blur over vid=7 -> sid=1 (Light liquid, Dark liquid, and Frosted kind==5).
  test_stream_hooks_reset();
  test_stream_hooks[0] = {7, 1, stripe_srv, 1ULL};
  test_stream_hook_n = 1;
  glass_free();

  float lh[2 * MB_INST];
  fill_p0_rect(lh, 0, 0, VW, VH, 9, 0, 0, 0, 1.0, (double)MB_VIEW_TEX + 7.0);
  lh[12] = 0.0; lh[13] = 0.0; lh[14] = 1.0; lh[15] = 1.0;
  // Light liquid panel glass (blur = 14.0)
  fill_p0_rect(lh + MB_INST, 40, 80, 320, 120, 6, 253.0 / 255.0, 252.0 / 255.0, 253.0 / 255.0, 128.0 / 255.0, -501.0);
  lh[MB_INST + 4] = 26.0; lh[MB_INST + 6] = 1.0; lh[MB_INST + 7] = 14.0;
  lh[MB_INST + 12] = 0.55f; lh[MB_INST + 13] = 14.0f; lh[MB_INST + 15] = 1.0f;
  lh[MB_INST + 21] = 14.0f; lh[MB_INST + 22] = 0.08f;

  auto check_blurred_blue_stripes = [&](const uint8_t *px, const char *label) {
    int min_b = 255, max_b = 0;
    int sum_r = 0, sum_b = 0, n = 0;
    for (int x = 368; x < 432; x++) {
      const uint8_t *c = px + ((size_t)280 * (size_t)PW + (size_t)x) * 4u;
      CHECK(c[3] == 255);
      if (c[2] < min_b) min_b = c[2];
      if (c[2] > max_b) max_b = c[2];
      sum_r += c[0];
      sum_b += c[2];
      n++;
    }
    double avg_r = (double)sum_r / (double)n;
    double avg_b = (double)sum_b / (double)n;
    int span_b = max_b - min_b;
    printf("win_vbuf: stream-glass %s spanB=%d avgR=%.1f avgB=%.1f\n", label, span_b, avg_r, avg_b);
    CHECK(span_b <= 15);
    CHECK(avg_b > avg_r + 8.0);
  };

  uint8_t *px_light = render_rgba_pixels_of(lh, 2, 0.0, 0.0, 0.0, 2.0, PW, PH);
  CHECK(px_light != NULL);
  if (px_light) {
    check_blurred_blue_stripes(px_light, "light-liquid");
    free(px_light);
  }

  // 2. Updated stream frame (seq 2, red) reflects immediately in the blurred glass output.
  test_stream_hooks[0].srv = red_srv;
  test_stream_hooks[0].seq = 2ULL;
  uint8_t *px_red = render_rgba_pixels_of(lh, 2, 0.0, 0.0, 0.0, 2.0, PW, PH);
  CHECK(px_red != NULL);
  if (px_red) {
    const uint8_t *c = px_red + ((size_t)280 * (size_t)PW + 400u) * 4u;
    printf("win_vbuf: stream-glass seq2-red=(%u,%u,%u,a=%u)\n", c[0], c[1], c[2], c[3]);
    CHECK(c[3] == 255);
    CHECK((int)c[0] > (int)c[2] + 40);
    free(px_red);
  }

  // Restore blue stripes for Dark liquid and Frosted kind==5 checks.
  test_stream_hooks[0].srv = stripe_srv;
  test_stream_hooks[0].seq = 3ULL;

  // Dark liquid panel glass (blur = 14.0)
  lh[MB_INST + 8] = 32.0f / 255.0f; lh[MB_INST + 9] = 32.0f / 255.0f; lh[MB_INST + 10] = 32.0f / 255.0f;
  lh[MB_INST + 11] = 128.0f / 255.0f; lh[MB_INST + 20] = -502.0f;
  uint8_t *px_dark = render_rgba_pixels_of(lh, 2, 0.0, 0.0, 0.0, 2.0, PW, PH);
  CHECK(px_dark != NULL);
  if (px_dark) {
    check_blurred_blue_stripes(px_dark, "dark-liquid");
    free(px_dark);
  }

  // Frosted glass (kind == 5, blur = 14.0)
  fill_p0_rect(lh + MB_INST, 40, 80, 320, 120, 5, 253.0 / 255.0, 252.0 / 255.0, 253.0 / 255.0, 0.40, -503.0);
  lh[MB_INST + 4] = 26.0; lh[MB_INST + 6] = 1.0; lh[MB_INST + 7] = 14.0;
  lh[MB_INST + 15] = 1.0;
  uint8_t *px_frost = render_rgba_pixels_of(lh, 2, 0.0, 0.0, 0.0, 2.0, PW, PH);
  CHECK(px_frost != NULL);
  if (px_frost) {
    check_blurred_blue_stripes(px_frost, "frosted-kind5");
    free(px_frost);
  }

  // 3. Dual-layer part-over-whole reverse DST_OVER compositing:
  //    bottom whole hole (vid=3 -> sid=2, green) + top part hole (vid=5 -> sid=3, red).
  test_stream_hooks_reset();
  test_stream_hooks[0] = {3, 2, green_srv, 1ULL};
  test_stream_hooks[1] = {5, 3, red_srv, 1ULL};
  test_stream_hook_n = 2;
  glass_free();

  float dual[3 * MB_INST];
  fill_p0_rect(dual + 0 * MB_INST, 0, 0, VW, VH, 9, 0, 0, 0, 1.0, (double)MB_VIEW_TEX + 3.0);
  dual[12] = 0.0; dual[13] = 0.0; dual[14] = 1.0; dual[15] = 1.0;
  fill_p0_rect(dual + 1 * MB_INST, 40, 80, 140, 120, 9, 0, 0, 0, 1.0, (double)MB_VIEW_TEX + 5.0);
  dual[MB_INST + 12] = 0.0; dual[MB_INST + 13] = 0.0; dual[MB_INST + 14] = 1.0; dual[MB_INST + 15] = 1.0;
  fill_p0_rect(dual + 2 * MB_INST, 40, 80, 320, 120, 6, 253.0 / 255.0, 252.0 / 255.0, 253.0 / 255.0, 128.0 / 255.0, -504.0);
  dual[2 * MB_INST + 4] = 26.0; dual[2 * MB_INST + 6] = 1.0; dual[2 * MB_INST + 7] = 14.0;
  dual[2 * MB_INST + 12] = 0.55f; dual[2 * MB_INST + 13] = 14.0f; dual[2 * MB_INST + 15] = 1.0f;
  dual[2 * MB_INST + 21] = 14.0f; dual[2 * MB_INST + 22] = 0.08f;
  uint8_t *px_dual = render_rgba_pixels_of(dual, 3, 0.0, 0.0, 0.0, 2.0, PW, PH);
  CHECK(px_dual != NULL);
  if (px_dual) {
    const uint8_t *c_part = px_dual + ((size_t)280 * (size_t)PW + 200u) * 4u;
    const uint8_t *c_whole = px_dual + ((size_t)280 * (size_t)PW + 600u) * 4u;
    printf("win_vbuf: stream-glass dual part=(%u,%u,%u,a=%u) whole=(%u,%u,%u,a=%u)\n",
           c_part[0], c_part[1], c_part[2], c_part[3], c_whole[0], c_whole[1], c_whole[2], c_whole[3]);
    CHECK(c_part[3] == 255 && (int)c_part[0] > (int)c_part[1] + 25);
    CHECK(c_whole[3] == 255 && (int)c_whole[1] > (int)c_whole[0] + 25);
    free(px_dual);
  }

  // 4. Non-video hole (vid=99 -> sid=0) and NULL-SRV stream hole keep translucent through_hole output unchanged.
  float nv[2 * MB_INST];
  fill_p0_rect(nv, 0, 0, VW, VH, 9, 0, 0, 0, 1.0, (double)MB_VIEW_TEX + 99.0);
  nv[12] = 0.0; nv[13] = 0.0; nv[14] = 1.0; nv[15] = 1.0;
  fill_p0_rect(nv + MB_INST, 40, 80, 320, 120, 6, 253.0 / 255.0, 252.0 / 255.0, 253.0 / 255.0, 128.0 / 255.0, -505.0);
  nv[MB_INST + 4] = 26.0; nv[MB_INST + 6] = 1.0; nv[MB_INST + 7] = 8.0;
  nv[MB_INST + 12] = 0.55f; nv[MB_INST + 13] = 14.0f; nv[MB_INST + 15] = 1.0f;
  nv[MB_INST + 21] = 14.0f; nv[MB_INST + 22] = 0.08f;
  uint8_t *px_nv = render_rgba_pixels_of(nv, 2, 0.0, 0.0, 0.0, 2.0, PW, PH);
  CHECK(px_nv != NULL);
  if (px_nv) {
    const uint8_t *c = px_nv + ((size_t)280 * (size_t)PW + 400u) * 4u;
    int lr = c[0], lg = c[1], lb = c[2], la = c[3];
    printf("win_vbuf: stream-glass non-video=(%d,%d,%d,a=%d)\n", lr, lg, lb, la);
    CHECK(la >= 132 && la <= 156);
    CHECK(lr <= la && lg <= la && lb <= la);
    free(px_nv);
  }
  test_stream_hooks_reset();
  test_stream_hooks[0] = {7, 1, NULL, 1ULL};
  test_stream_hook_n = 1;
  nv[20] = (double)MB_VIEW_TEX + 7.0;
  uint8_t *px_nosrv = render_rgba_pixels_of(nv, 2, 0.0, 0.0, 0.0, 2.0, PW, PH);
  CHECK(px_nosrv != NULL);
  if (px_nosrv) {
    const uint8_t *c = px_nosrv + ((size_t)280 * (size_t)PW + 400u) * 4u;
    CHECK(c[3] >= 132 && c[3] <= 156);
    CHECK(c[0] <= c[3] && c[1] <= c[3] && c[2] <= c[3]);
    free(px_nosrv);
  }

  // 4b. MB_LAYER_TEX + id on kind==9 must NOT be mistaken for a view hole (stays translucent fallback).
  //     Register the aliased vid = (MB_LAYER_TEX + 7) - MB_VIEW_TEX so removing the < MB_LAYER_TEX guard fails immediately.
  const int LAYER_ALIAS_VID = (MB_LAYER_TEX + 7) - MB_VIEW_TEX;
  test_stream_hooks_reset();
  test_stream_hooks[0] = {LAYER_ALIAS_VID, 1, stripe_srv, 1ULL};
  test_stream_hook_n = 1;
  nv[20] = (double)MB_LAYER_TEX + 7.0;
  uint8_t *px_layer_hole = render_rgba_pixels_of(nv, 2, 0.0, 0.0, 0.0, 2.0, PW, PH);
  CHECK(px_layer_hole != NULL);
  if (px_layer_hole) {
    const uint8_t *c = px_layer_hole + ((size_t)280 * (size_t)PW + 400u) * 4u;
    CHECK(c[3] >= 132 && c[3] <= 156);
    free(px_layer_hole);
  }

  // 5. c2 UV sub-rect test: left-red / right-blue texture with c2=(0.5, 0.0, 0.5, 1.0) samples right blue half.
  test_stream_hooks_reset();
  test_stream_hooks[0] = {7, 1, split_rb_srv, 10ULL};
  test_stream_hook_n = 1;
  glass_free();
  float uv_crop[2 * MB_INST];
  fill_p0_rect(uv_crop, 0, 0, VW, VH, 9, 0, 0, 0, 1.0, (double)MB_VIEW_TEX + 7.0);
  uv_crop[12] = 0.5; uv_crop[13] = 0.0; uv_crop[14] = 0.5; uv_crop[15] = 1.0;
  fill_p0_rect(uv_crop + MB_INST, 40, 80, 320, 120, 6, 253.0 / 255.0, 252.0 / 255.0, 253.0 / 255.0, 128.0 / 255.0, -506.0);
  uv_crop[MB_INST + 4] = 26.0; uv_crop[MB_INST + 6] = 1.0; uv_crop[MB_INST + 7] = 14.0;
  uv_crop[MB_INST + 12] = 0.55f; uv_crop[MB_INST + 13] = 14.0f; uv_crop[MB_INST + 15] = 1.0f;
  uv_crop[MB_INST + 21] = 14.0f; uv_crop[MB_INST + 22] = 0.08f;
  uint8_t *px_uv = render_rgba_pixels_of(uv_crop, 2, 0.0, 0.0, 0.0, 2.0, PW, PH);
  CHECK(px_uv != NULL);
  if (px_uv) {
    const uint8_t *c = px_uv + ((size_t)280 * (size_t)PW + 400u) * 4u;
    printf("win_vbuf: stream-glass uv-crop=(%u,%u,%u,a=%u)\n", c[0], c[1], c[2], c[3]);
    CHECK(c[3] == 255 && (int)c[2] > (int)c[0] + 25);
    free(px_uv);
  }

  // 5b. Rounded video hole corner clipping (hb[36..39]): outside the corner arc preserves green backdrop,
  //     inside the rounded hole composites the red stream texture.
  test_stream_hooks_reset();
  test_stream_hooks[0] = {7, 1, red_srv, 12ULL};
  test_stream_hook_n = 1;
  glass_free();
  {
    float rh[2 * MB_INST];
    fill_p0_rect(rh + 0 * MB_INST, 60.0, 60.0, 280.0, 180.0, 9.0, 0.0, 0.0, 0.0, 1.0, (double)MB_VIEW_TEX + 7.0);
    rh[4] = 40.0;
    rh[12] = 0.0; rh[13] = 0.0; rh[14] = 1.0; rh[15] = 1.0;
    rh[36] = 40.0; rh[37] = 40.0; rh[38] = 40.0; rh[39] = 40.0;
    fill_p0_rect(rh + 1 * MB_INST, 40.0, 40.0, 320.0, 220.0, 5.0, 1.0, 1.0, 1.0, 0.05, -510.0);
    rh[MB_INST + 6] = 1.0; rh[MB_INST + 7] = 1.0; rh[MB_INST + 15] = 1.0;
    uint8_t *px_rh = render_rgba_pixels_of(rh, 2, 0.0, 0.85, 0.0, 2.0, PW, PH);
    CHECK(px_rh != NULL);
    if (px_rh) {
      // (62, 62) pt -> (124, 124) px at 2x: inside hole bbox [60..340, 60..240] but outside r=40 corner arc.
      const uint8_t *c_out = px_rh + ((size_t)124 * (size_t)PW + 124u) * 4u;
      // (200, 150) pt -> (400, 300) px at 2x: center of the rounded hole.
      const uint8_t *c_in = px_rh + ((size_t)300 * (size_t)PW + 400u) * 4u;
      printf("win_vbuf: stream-glass rounded-hole out=(%u,%u,%u,a=%u) in=(%u,%u,%u,a=%u)\n",
             c_out[0], c_out[1], c_out[2], c_out[3], c_in[0], c_in[1], c_in[2], c_in[3]);
      CHECK(c_out[3] == 255 && (int)c_out[1] > (int)c_out[0] + 40);
      CHECK(c_in[3] == 255 && (int)c_in[0] > (int)c_in[1] + 40);
      free(px_rh);
    }
  }

  // 6. True 14pt step-edge blur width test: left black / right blue half-screen step has 10%->90% width in 45..110 px at 2x.
  test_stream_hooks[0].srv = step_srv;
  test_stream_hooks[0].seq = 11ULL;
  uv_crop[12] = 0.0; uv_crop[13] = 0.0; uv_crop[14] = 1.0; uv_crop[15] = 1.0;
  uv_crop[MB_INST + 20] = -507.0;
  uint8_t *px_step = render_rgba_pixels_of(uv_crop, 2, 0.0, 0.0, 0.0, 2.0, PW, PH);
  CHECK(px_step != NULL);
  if (px_step) {
    int lo_b = px_step[((size_t)280 * (size_t)PW + 160u) * 4u + 2u];
    int hi_b = px_step[((size_t)280 * (size_t)PW + 640u) * 4u + 2u];
    int span = hi_b - lo_b;
    int t10 = lo_b + (span * 10 + 50) / 100;
    int t90 = lo_b + (span * 90 + 50) / 100;
    int x10 = -1, x90 = -1;
    for (int x = 160; x <= 640; x++) {
      int b = px_step[((size_t)280 * (size_t)PW + (size_t)x) * 4u + 2u];
      if (x10 < 0 && b >= t10) x10 = x;
      if (x90 < 0 && b >= t90) { x90 = x; break; }
    }
    int width_px = (x10 >= 0 && x90 >= x10) ? (x90 - x10) : 0;
    printf("win_vbuf: stream-glass step-edge loB=%d hiB=%d x10=%d x90=%d width=%dpx\n", lo_b, hi_b, x10, x90, width_px);
    CHECK(span >= 40 && width_px >= 45 && width_px <= 110);
    free(px_step);
  }

  // 7. Per-glass-run tracking, dirty-rect extraction, rollback/commit, staleness, wildcard overflow, and MB_LAYER_TEX isolation.
  {
    float tr[3 * MB_INST];
    fill_p0_rect(tr + 0 * MB_INST, 0, 0, VW, VH, 9, 0, 0, 0, 1.0, (double)MB_VIEW_TEX + 7.0);
    fill_p0_rect(tr + 1 * MB_INST, 40, 20, 320, 48, 6, 1.0, 1.0, 1.0, 0.5, -508.0);
    tr[1 * MB_INST + 7] = 14.0;
    fill_p0_rect(tr + 2 * MB_INST, 40, 220, 320, 48, 6, 1.0, 1.0, 1.0, 0.5, -509.0);
    tr[2 * MB_INST + 7] = 14.0;
    float ftr[3 * MB_INST];
    for (int i = 0; i < 3 * MB_INST; i++) ftr[i] = (float)tr[i];
    mb_render_use(0);
    render_wins[0].ad_settling = 0;
    render_wins[1].ad_settling = 0;
    render_wins[0].stream_glass_dirty_mask = 0;
    render_wins[1].stream_glass_dirty_mask = 0;
    win_track_stream_glass(&render_wins[0], ftr, 3);
    win_track_stream_glass(&render_wins[1], NULL, 0);
    CHECK(render_wins[0].stream_glass_n == 2);
    CHECK(render_wins[0].stream_glass_rects[0][3] <= 70.0f && render_wins[0].stream_glass_rects[1][1] >= 218.0f);
    CHECK(mb_render_adaptive_settling(0) == 0 && mb_render_adaptive_settling(1) == 0);
    mb_render_stream_presented(1);
    CHECK(mb_render_adaptive_settling(0) == 1 && mb_render_adaptive_settling(1) == 0);

    // take_dirty emits 2 disjoint dirty rects; rollback keeps settling==1; commit clears settling==0 (no OCCLUDED spin).
    dirty_told = dirty_whole = dirty_n = 0;
    LONG sbits = win_stream_glass_take_dirty(&render_wins[0]);
    CHECK(sbits == 3L && dirty_n == 2 && !dirty_whole);
    win_stream_glass_finish_step(&render_wins[0], sbits, 0);
    CHECK(mb_render_adaptive_settling(0) == 1);
    dirty_told = dirty_whole = dirty_n = 0;
    sbits = win_stream_glass_take_dirty(&render_wins[0]);
    CHECK(sbits == 3L && dirty_n == 2);
    win_stream_glass_finish_step(&render_wins[0], sbits, 1);
    CHECK(mb_render_adaptive_settling(0) == 0);

    // MB_LAYER_TEX + id is never mistaken for a view hole in win_track_stream_glass (even with aliased vid registered).
    test_stream_hooks_reset();
    test_stream_hooks[0] = {LAYER_ALIAS_VID, 1, stripe_srv, 1ULL};
    test_stream_hook_n = 1;
    ftr[20] = (float)(MB_LAYER_TEX + 7);
    win_track_stream_glass(&render_wins[0], ftr, 3);
    CHECK(render_wins[0].stream_glass_n == 0);

    // Staleness check: pictures_missing, atlas gen, atlas overwrite, or freed image invalidates adaptive step.
    dirty_told = dirty_whole = dirty_n = 0;
    pictures_missing = 0;
    render_wins[0].last_atlas_gen = mb_atlas_gen_now();
    render_wins[0].last_atlas_overwrite_seq = g_atlas_overwrite_seq;
    render_wins[0].last_image_free_seq = test_image_free_gen;
    render_wins[0].last_has_images = 1;
    CHECK(win_adaptive_step_stale(&render_wins[0]) == 0);
    pictures_missing = 1;
    CHECK(win_adaptive_step_stale(&render_wins[0]) == 1);
    pictures_missing = 0;
    render_wins[0].last_atlas_gen = mb_atlas_gen_now() + 1;
    CHECK(win_adaptive_step_stale(&render_wins[0]) == 1);
    render_wins[0].last_atlas_gen = mb_atlas_gen_now();
    render_wins[0].last_atlas_overwrite_seq = g_atlas_overwrite_seq + 1ULL;
    CHECK(win_adaptive_step_stale(&render_wins[0]) == 1);
    render_wins[0].last_atlas_overwrite_seq = g_atlas_overwrite_seq;
    test_image_free_gen++;
    CHECK(win_adaptive_step_stale(&render_wins[0]) == 1);
    render_wins[0].last_image_free_seq = test_image_free_gen;
    CHECK(win_adaptive_step_stale(&render_wins[0]) == 0);
    test_image_free_gen = 0;
    render_wins[0].last_image_free_seq = 0;
    render_wins[0].last_has_images = 0;

    // Overflow past MB_STREAM_GLASS_MAX (16 distinct streams + 17th new stream -> wildcard slot 15).
    test_stream_hooks_reset();
    for (int k = 0; k < 17; k++) {
      test_stream_hooks[k] = {100 + k, 200 + k, stripe_srv, 1ULL};
    }
    test_stream_hook_n = 17;
    float ov[34 * MB_INST];
    for (int k = 0; k < 17; k++) {
      double x = (double)(k * 16);
      fill_p0_rect(ov + (size_t)(k * 2) * MB_INST, x, 0.0, 12.0, 12.0, 9, 0, 0, 0, 1.0, (double)MB_VIEW_TEX + (double)(100 + k));
      fill_p0_rect(ov + (size_t)(k * 2 + 1) * MB_INST, x, 0.0, 12.0, 12.0, 6, 1.0, 1.0, 1.0, 0.5, (double)(-600 - k));
      ov[(size_t)(k * 2 + 1) * MB_INST + 7] = 2.0;
    }
    float fov[34 * MB_INST];
    for (int i = 0; i < 34 * MB_INST; i++) fov[i] = (float)ov[i];
    render_wins[0].stream_glass_dirty_mask = 0;
    win_track_stream_glass(&render_wins[0], fov, 34);
    CHECK(render_wins[0].stream_glass_n == MB_STREAM_GLASS_MAX);
    CHECK(render_wins[0].stream_glass_sids[MB_STREAM_GLASS_MAX - 1] == 0);
    CHECK(mb_render_adaptive_settling(0) == 0);
    mb_render_stream_presented(216);
    CHECK(mb_render_adaptive_settling(0) == 1);

    dirty_told = dirty_whole = dirty_n = 0;
    render_wins[0].stream_glass_n = 0;
    render_wins[0].stream_glass_dirty_mask = 0;
  }

  test_stream_hooks_reset();
  glass_free();
  // A capture-only donor overlapping an already painted sibling is visible
  // through the glass. Outside the glass the sibling and the canvas both survive.
  test_stream_hooks[0] = {0, 1, split_rb_srv, 1ULL};
  test_stream_hook_n = 1;
  CHECK(!is_host_backdrop(4, MB_STREAM_TEX + 1));
  test_backdrop_sid = 2; // no ready frame
  CHECK(!is_host_backdrop(4, MB_STREAM_TEX + 2));
  test_backdrop_sid = 1;
  CHECK(is_host_backdrop(4, MB_STREAM_TEX + 1));
  CHECK(!is_host_backdrop(9, MB_STREAM_TEX + 1));
  float capture_only[3 * MB_INST];
  fill_p0_rect(capture_only, 30, 30, 38, 90, 0, 0, 1, 0, 1, 0);
  float *pic = capture_only + MB_INST;
  fill_p0_rect(pic, 10, 10, 200, 180, 4, 1, 1, 1, 1, MB_STREAM_TEX + 1);
  pic[14] = pic[15] = 1;
  float *lens = pic + MB_INST;
  fill_p0_rect(lens, 90, 50, 60, 60, 5, 0, 0, 0, 0, -570);
  lens[6] = 1; lens[7] = 4; lens[15] = 1;
  uint8_t *sample = render_rgba_pixels_of(capture_only, 3, 0, 0, 0, 2, PW, PH);
  CHECK(sample != NULL);
  if (sample) {
    const uint8_t *inside = sample + (80 * PW + 120) * 2 * 4;
    const uint8_t *sibling = sample + (80 * PW + 50) * 2 * 4;
    const uint8_t *outside = sample + (80 * PW + 170) * 2 * 4;
    CHECK(inside[2] > 150 && inside[0] < 70);
    CHECK(sibling[1] > 250 && sibling[0] < 5 && sibling[3] == 255);
    CHECK(outside[0] < 5 && outside[3] == 255);
    free(sample);
  }
  test_stream_hooks_reset();
  glass_free();
  stripe_srv->Release();
  red_srv->Release();
  green_srv->Release();
  split_rb_srv->Release();
  step_srv->Release();
  stripe_tex->Release();
  red_tex->Release();
  green_tex->Release();
  split_rb_tex->Release();
  step_tex->Release();
}


// ---- glass slots (capture / slot_same / slot_fill / slots_evict_budget) ----

static int valid_slots(void) {
  int n = 0;
  for (int i = 0; i < MB_GLASS_SLOTS; i++) n += d3d_passes.gslots[i].valid ? 1 : 0;
  return n;
}

// Two rects (left red-ish `under_r`, right blue) under frosted glass across their seam (blur `blur` pt), on a
// 200 × 150 pt page; `extra` (kind, tid) one more instance under the glass when kind >= 0.
static int glass_scene(float *inst, double under_r, double blur, double gx, double gy, double gw, double gh,
                       int extra_kind, double extra_tid) {
  int n = 0;
  fill_p0_rect(inst + (size_t)n * MB_INST, 0, 0, 100, 150, 0, under_r, 0.1, 0.1, 1.0, 0.0);
  n++;
  fill_p0_rect(inst + (size_t)n * MB_INST, 100, 0, 100, 150, 0, 0.1, 0.2, 0.9, 1.0, 0.0);
  n++;
  if (extra_kind >= 0) {
    fill_p0_rect(inst + (size_t)n * MB_INST, 70, 50, 60, 40, (double)extra_kind, 1.0, 1.0, 1.0, 1.0, extra_tid);
    inst[(size_t)n * MB_INST + 14] = 1.0;
    inst[(size_t)n * MB_INST + 15] = 1.0;
    n++;
  }
  fill_p0_rect(inst + (size_t)n * MB_INST, gx, gy, gw, gh, 5, 1.0, 1.0, 1.0, 0.3, -1.0);
  inst[(size_t)n * MB_INST + 4] = 12.0;
  inst[(size_t)n * MB_INST + 6] = 1.0;   // saturation
  inst[(size_t)n * MB_INST + 7] = (float)blur;
  inst[(size_t)n * MB_INST + 15] = 1.0;  // opacity
  n++;
  return n;
}

// The largest difference of any channel between two pictures, and how many bytes differ.
static int max_abs_diff(const uint8_t *a, const uint8_t *b, int w, int h, int *bytes) {
  int most = 0, n = 0;
  for (size_t i = 0; i < (size_t)w * (size_t)h * 4u; i++) {
    int d = abs((int)a[i] - (int)b[i]);
    if (d) n++;
    if (d > most) most = d;
  }
  if (bytes) *bytes = n;
  return most;
}

// RGBA pixel (x, y) of a pw-wide picture.
static const uint8_t *px_at(const uint8_t *px, int pw, int x, int y) {
  return px + ((size_t)y * (size_t)pw + (size_t)x) * 4u;
}

// The glass across the seam (x = 100 pt) of the red-ish and blue rects shows them blurred together: just left of the
// seam, under it, far bluer than the red rect outside the glass, and than under the glass away from the seam.
static void check_seam_blurred(const uint8_t *px, int pw, const char *label) {
  if (!px) return;
  int seam_b = px_at(px, pw, 199, 140)[2], out_b = px_at(px, pw, 199, 20)[2];
  printf("win_vbuf: glass slot %s seamB=%d outsideB=%d\n", label, seam_b, out_b);
  CHECK(seam_b > out_b + 60);
}

// The scene drawn on a transparent window's canvas (encode's clear_win 1), as mb_render_pixels_of draws otherwise.
static int render_clear(const float *inst, int32_t count, double scale, int pw, int ph) {
  size_t n = (size_t)count * MB_INST;
  float *f = (float *)malloc(n * sizeof(float));
  if (!f) return 0;
  memcpy(f, inst, n * sizeof(float));
  float bg[3] = {1.0f, 1.0f, 1.0f};
  double kw = vw, kh = vh, ks = vscale;
  vscale = scale;
  vw = pw / scale;
  vh = ph / scale;
  int prev_clear = rw->clear, prev_ad = d3d_passes.ad_mode;
  rw->clear = 1;
  d3d_passes.ad_mode = -1;
  ID3D11Texture2D *st = fill_vbuf(f, count) ? redrawn_of(pw, ph, count, bg, f, 1) : NULL;
  rw->clear = prev_clear;
  d3d_passes.ad_mode = prev_ad;
  vw = kw;
  vh = kh;
  vscale = ks;
  free(f);
  if (last_inst) fill_vbuf(last_inst, last_count, last_bg);
  if (!st) return 0;
  st->Release();
  return 1;
}

static void test_glass_slots(void) {
  const int PW = 400, PH = 300;
  const double S = 2.0;
  static float inst[8 * MB_INST];
  glass_free();
  test_stream_hooks_reset();

  // 1. A capture kept, shown again from its slot with the very same pixels, and made again as soon as what it is of
  //    changes: an instance under it, the atlas, the ground, a transparent canvas; one of an earlier frame still kept.
  int n = glass_scene(inst, 0.9, 8.0, 60, 40, 80, 60, -1, 0.0);
  int b0 = d3d_passes.glass_blurs;
  uint8_t *px1 = render_rgba_pixels_of(inst, n, 1.0, 1.0, 1.0, S, PW, PH);
  CHECK(px1 != NULL);
  CHECK(d3d_passes.glass_blurs == b0 + 1);
  CHECK(valid_slots() == 1);
  check_seam_blurred(px1, PW, "kept");
  // (under the glass away from the seam: the red rect, whitened by the glass's tint, not blurred into blue)
  if (px1) CHECK(px_at(px1, PW, 199, 140)[2] > px_at(px1, PW, 150, 140)[2] + 30);
  uint8_t *px2 = render_rgba_pixels_of(inst, n, 1.0, 1.0, 1.0, S, PW, PH);
  CHECK(d3d_passes.glass_blurs == b0 + 1);
  CHECK(bgra_diff_bytes(px1, px2, PW, PH) == 0);
  free(px2);
  n = glass_scene(inst, 0.5, 8.0, 60, 40, 80, 60, -1, 0.0);
  uint8_t *px3 = render_rgba_pixels_of(inst, n, 1.0, 1.0, 1.0, S, PW, PH);
  CHECK(d3d_passes.glass_blurs == b0 + 2);
  CHECK(valid_slots() == 2);
  {
    // (the glass over the left rect: what it shows changed with it)
    const uint8_t *a = px1 + ((size_t)140 * PW + 150) * 4u, *b = px3 + ((size_t)140 * PW + 150) * 4u;
    CHECK(a[0] > b[0] + 30);
  }
  free(px3);
  n = glass_scene(inst, 0.9, 8.0, 60, 40, 80, 60, -1, 0.0);
  px2 = render_rgba_pixels_of(inst, n, 1.0, 1.0, 1.0, S, PW, PH);
  CHECK(d3d_passes.glass_blurs == b0 + 2);
  CHECK(bgra_diff_bytes(px1, px2, PW, PH) == 0);
  free(px2);
  g_atlas_overwrite_seq++;
  px2 = render_rgba_pixels_of(inst, n, 1.0, 1.0, 1.0, S, PW, PH);
  CHECK(d3d_passes.glass_blurs == b0 + 3);
  CHECK(bgra_diff_bytes(px1, px2, PW, PH) == 0);
  free(px2);
  test_atlas_gen++;
  px2 = render_rgba_pixels_of(inst, n, 1.0, 1.0, 1.0, S, PW, PH);
  CHECK(d3d_passes.glass_blurs == b0 + 4);
  free(px2);
  // (no image under it: an image let go of elsewhere changes nothing it shows)
  test_image_free_gen++;
  px2 = render_rgba_pixels_of(inst, n, 1.0, 1.0, 1.0, S, PW, PH);
  CHECK(d3d_passes.glass_blurs == b0 + 4);
  free(px2);
  px2 = render_rgba_pixels_of(inst, n, 0.0, 0.0, 0.0, S, PW, PH);
  CHECK(d3d_passes.glass_blurs == b0 + 5);
  free(px2);
  CHECK(render_clear(inst, n, S, PW, PH) == 1);
  CHECK(d3d_passes.glass_blurs == b0 + 6);
  CHECK(render_clear(inst, n, S, PW, PH) == 1);
  CHECK(d3d_passes.glass_blurs == b0 + 6);
  free(px1);

  // 2. An image under it: not kept while it has no texture (each frame blurred anew), kept once it has, made again
  //    when an image is let go of (its id may be another's now).
  uint8_t img[4 * 4 * 4];
  for (int i = 0; i < 16; i++) {
    img[i * 4 + 0] = 30;
    img[i * 4 + 1] = 200;
    img[i * 4 + 2] = 60;
    img[i * 4 + 3] = 255;
  }
  ID3D11Texture2D *img_tex = NULL;
  ID3D11ShaderResourceView *img_srv = make_bgra_srv(4, 4, img, &img_tex);
  CHECK(img_srv != NULL);
  glass_free();
  n = glass_scene(inst, 0.9, 8.0, 60, 40, 80, 60, 4, 1.0);
  b0 = d3d_passes.glass_blurs;
  test_image_srv_1 = NULL;
  px1 = render_rgba_pixels_of(inst, n, 1.0, 1.0, 1.0, S, PW, PH);
  free(px1);
  px1 = render_rgba_pixels_of(inst, n, 1.0, 1.0, 1.0, S, PW, PH);
  free(px1);
  CHECK(d3d_passes.glass_blurs == b0 + 2);
  CHECK(valid_slots() == 0);
  test_image_srv_1 = img_srv;
  px1 = render_rgba_pixels_of(inst, n, 1.0, 1.0, 1.0, S, PW, PH);
  CHECK(d3d_passes.glass_blurs == b0 + 3);
  CHECK(valid_slots() == 1);
  px2 = render_rgba_pixels_of(inst, n, 1.0, 1.0, 1.0, S, PW, PH);
  CHECK(d3d_passes.glass_blurs == b0 + 3);
  CHECK(bgra_diff_bytes(px1, px2, PW, PH) == 0);
  free(px2);
  test_image_free_gen++;
  px2 = render_rgba_pixels_of(inst, n, 1.0, 1.0, 1.0, S, PW, PH);
  CHECK(d3d_passes.glass_blurs == b0 + 4);
  CHECK(bgra_diff_bytes(px1, px2, PW, PH) == 0);
  free(px2);
  free(px1);
  test_image_srv_1 = NULL;

  // 3. Never kept: a native view's hole (with a stream composited into the capture, or without), an offscreen layer.
  glass_free();
  b0 = d3d_passes.glass_blurs;
  test_stream_hooks[0] = {7, 1, img_srv, 1ULL};
  test_stream_hook_n = 1;
  n = glass_scene(inst, 0.9, 8.0, 60, 40, 80, 60, 9, (double)MB_VIEW_TEX + 7.0);
  for (int k = 0; k < 2; k++) {
    px1 = render_rgba_pixels_of(inst, n, 1.0, 1.0, 1.0, S, PW, PH);
    free(px1);
  }
  n = glass_scene(inst, 0.9, 8.0, 60, 40, 80, 60, 9, (double)MB_VIEW_TEX + 9.0);
  for (int k = 0; k < 2; k++) {
    px1 = render_rgba_pixels_of(inst, n, 1.0, 1.0, 1.0, S, PW, PH);
    free(px1);
  }
  n = glass_scene(inst, 0.9, 8.0, 60, 40, 80, 60, 4, (double)MB_LAYER_TEX + 1.0);
  for (int k = 0; k < 2; k++) {
    px1 = render_rgba_pixels_of(inst, n, 1.0, 1.0, 1.0, S, PW, PH);
    free(px1);
  }
  CHECK(d3d_passes.glass_blurs == b0 + 6);
  CHECK(valid_slots() == 0);
  CHECK(slots_total_bytes(&d3d_passes) == 0);
  test_stream_hooks_reset();

  // 4. A blur much smaller than the level it was made in (levels grown by a capture of the whole page first) kept in
  //    a compact 64-px-aligned texture of its own, then shown from it with the same pixels.
  glass_free();
  n = glass_scene(inst, 0.9, 1.0, 2, 2, 196, 146, -1, 0.0);
  px1 = render_rgba_pixels_of(inst, n, 1.0, 1.0, 1.0, S, PW, PH);
  free(px1);
  int big_w = d3d_passes.lv[0].w, big_h = d3d_passes.lv[0].h;
  n = glass_scene(inst, 0.9, 1.0, 90, 60, 20, 20, -1, 0.0);
  b0 = d3d_passes.glass_blurs;
  px1 = render_rgba_pixels_of(inst, n, 1.0, 1.0, 1.0, S, PW, PH);
  CHECK(d3d_passes.glass_blurs == b0 + 1);
  int compact = -1;
  for (int i = 0; i < MB_GLASS_SLOTS; i++) {
    const WinD3DGlassSlot *gs = &d3d_passes.gslots[i];
    if (gs->valid && gs->grab.w < 200) compact = i;
  }
  CHECK(compact >= 0);
  if (compact >= 0) {
    const WinD3DGlassSlot *gs = &d3d_passes.gslots[compact];
    int gw = gs->grab.lw_sk, gh = gs->grab.lh_sk;
    printf("win_vbuf: glass slot compact %dx%d for blur %dx%d (WinD3DLevel %dx%d)\n", gs->bt.w, gs->bt.h, gw, gh, big_w,
           big_h);
    CHECK(gs->bt.w == ((gw + 63) & ~63) && gs->bt.h == ((gh + 63) & ~63));
    CHECK(gs->bt.w < big_w && gs->bt.h < big_h);
  }
  check_seam_blurred(px1, PW, "compact");
  px2 = render_rgba_pixels_of(inst, n, 1.0, 1.0, 1.0, S, PW, PH);
  CHECK(d3d_passes.glass_blurs == b0 + 1);
  CHECK(bgra_diff_bytes(px1, px2, PW, PH) == 0);
  free(px2);
  // (the same picture with an offscreen layer under the glass that draws nothing, it having no texture: a capture not
  // kept, shown from its level-sized texture; the compact slot's texels read through its own size are the same)
  n = glass_scene(inst, 0.9, 1.0, 90, 60, 20, 20, 4, (double)MB_LAYER_TEX + 1.0);
  px2 = render_rgba_pixels_of(inst, n, 1.0, 1.0, 1.0, S, PW, PH);
  CHECK(d3d_passes.glass_blurs == b0 + 2);
  if (px1 && px2) {
    int differ = 0;
    int most = max_abs_diff(px1, px2, PW, PH, &differ);
    printf("win_vbuf: glass slot compact vs level-sized: max delta %d over %d bytes\n", most, differ);
    CHECK(most <= 1);
  }
  free(px2);
  free(px1);

  // 5. The byte budget: slots past 64 MB let go of, invalid ones first, then the least lately shown; never one shown
  //    in the frame being drawn, nor the one being filled.
  glass_free();
  d3d_passes.gslots_clock = 100;
  d3d_passes.gslots_frame_clock = 50;
  const int BW = 4096, BH = 1024;  // 16 MB each
  for (int i = 0; i < 5; i++) {
    d3d_passes.gslots[i].bt = level_tex(win_passes(), DXGI_FORMAT_B8G8R8A8_UNORM, BW, BH);
    d3d_passes.gslots[i].valid = 1;
    d3d_passes.gslots[i].used = (unsigned)(10 + i);
  }
  CHECK(d3d_passes.gslots[4].bt.t != NULL);
  d3d_passes.gslots[3].valid = 0;
  CHECK(slots_total_bytes(&d3d_passes) == (size_t)5 * BW * BH * 4);
  slots_evict_budget(win_passes(), -1);
  CHECK(slots_total_bytes(&d3d_passes) == (size_t)4 * BW * BH * 4);
  CHECK(d3d_passes.gslots[3].bt.t == NULL);
  CHECK(d3d_passes.gslots[0].bt.t != NULL && d3d_passes.gslots[1].bt.t != NULL && d3d_passes.gslots[2].bt.t != NULL && d3d_passes.gslots[4].bt.t != NULL);
  d3d_passes.gslots[0].used = 60;  // shown in the frame being drawn
  d3d_passes.gslots[5].bt = level_tex(win_passes(), DXGI_FORMAT_B8G8R8A8_UNORM, BW, BH);
  d3d_passes.gslots[5].valid = 1;
  d3d_passes.gslots[5].used = 1;
  slots_evict_budget(win_passes(), 5);
  CHECK(d3d_passes.gslots[0].bt.t != NULL && d3d_passes.gslots[5].bt.t != NULL);
  CHECK(d3d_passes.gslots[1].bt.t == NULL && !d3d_passes.gslots[1].valid);
  CHECK(d3d_passes.gslots[2].bt.t != NULL && d3d_passes.gslots[4].bt.t != NULL);
  CHECK(slots_total_bytes(&d3d_passes) <= MB_GLASS_CACHE_MAX_BYTES);
  glass_free();
  CHECK(slots_total_bytes(&d3d_passes) == 0 && valid_slots() == 0);
  d3d_passes.gslots_clock = d3d_passes.gslots_frame_clock = 0;

  if (img_srv) img_srv->Release();
  if (img_tex) img_tex->Release();
}

// Texel (x, y) of atlas page `page` as RGBA; 0 when it cannot be read.
static int atlas_texel(int page, int x, int y, uint8_t out[4]) {
  D3D11_TEXTURE2D_DESC td = {};
  td.Width = 1;
  td.Height = 1;
  td.MipLevels = td.ArraySize = 1;
  td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
  td.SampleDesc.Count = 1;
  td.Usage = D3D11_USAGE_STAGING;
  td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
  ID3D11Texture2D *st = NULL;
  if (FAILED(dev->CreateTexture2D(&td, NULL, &st)) || !st) return 0;
  D3D11_BOX box = {(UINT)x, (UINT)y, 0, (UINT)x + 1, (UINT)y + 1, 1};
  ctx->CopySubresourceRegion(st, 0, 0, 0, 0, atlas, D3D11CalcSubresource(0, (UINT)page, 1), &box);
  D3D11_MAPPED_SUBRESOURCE m = {};
  int ok = 0;
  if (SUCCEEDED(ctx->Map(st, 0, D3D11_MAP_READ, 0, &m))) {
    memcpy(out, m.pData, 4);
    ctx->Unmap(st, 0);
    ok = 1;
  }
  st->Release();
  return ok;
}

// ---- the atlas's queued uploads (mb_atlas_upload / atlas_flush) and the GPU's time (gpu_q_*) ----
static void test_atlas_flush_and_gpu_time(void) {
  atlas_flush();
  if (mb_atlas_size >= 1024) {
    const size_t bytes = 1024u * 1025 * 4;
    uint8_t *px = (uint8_t *)malloc(bytes);
    CHECK(px != NULL);
    if (px) {
      uint8_t sample[4];
      memset(px, 0x51, bytes);
      CHECK(mb_atlas_upload(0, 0, 1024, 1024, px));
      CHECK(atlas_px_len == atlas_batch_bytes);
      px[0] = 0x62;
      CHECK(mb_atlas_upload(0, 0, 1, 1, px));
      CHECK(atlas_puts_n == 1 && atlas_px_len == 4);
      CHECK(atlas_texel(0, 0, 0, sample) && sample[0] == 0x51);
      if (mb_atlas_size > 1024) {
        px[0] = 0x73;
        CHECK(mb_atlas_upload(0, 0, 1024, 1025, px));
        CHECK(atlas_puts_n == 0 && atlas_px_len == 0);
        CHECK(atlas_texel(0, 0, 0, sample) && sample[0] == 0x73);
        CHECK(atlas_texel(0, 1023, 1024, sample) && sample[0] == 0x51);
      } else {
        atlas_flush();
        CHECK(atlas_texel(0, 0, 0, sample) && sample[0] == 0x62);
      }
      CHECK(atlas_px_cap <= 4u * 1024 * 1024);
      free(px);
    }
  }
  const int Y = mb_atlas_size - 8;
  uint8_t ga[4 * 3 * 4], gb[4 * 2 * 4], gc[3 * 3 * 4], gd[2 * 2 * 4];
  memset(ga, 0x11, sizeof ga);
  memset(gb, 0x22, sizeof gb);
  memset(gc, 0x33, sizeof gc);
  memset(gd, 0x44, sizeof gd);
  // (what was there before: a texel the strip's padding clears, one past it kept)
  uint8_t dirt[1 * 3 * 4];
  memset(dirt, 0x99, sizeof dirt);
  mb_atlas_upload(4, Y, 1, 3, dirt);
  mb_atlas_upload(30, Y, 1, 3, dirt);
  atlas_flush();
  int u0 = atlas_updates;
  // A and B one after the other on one shelf (B 1 px past A, shorter), C apart
  mb_atlas_upload(0, Y, 4, 3, ga);
  mb_atlas_upload(5, Y, 4, 2, gb);
  mb_atlas_upload(20, Y, 3, 3, gc);
  CHECK(atlas_puts_n == 3);
  CHECK(atlas_updates == u0);
  atlas_flush();
  CHECK(atlas_puts_n == 0 && atlas_px_len == 0);
  CHECK(atlas_updates == u0 + 2);
  uint8_t t[4] = {};
  CHECK(atlas_texel(0, 0, Y, t) && t[0] == 0x11 && t[3] == 0x11);
  CHECK(atlas_texel(0, 3, Y + 2, t) && t[0] == 0x11);
  CHECK(atlas_texel(0, 4, Y + 1, t) && t[0] == 0 && t[3] == 0);  // the 1 px between them
  CHECK(atlas_texel(0, 5, Y, t) && t[0] == 0x22);
  CHECK(atlas_texel(0, 8, Y + 1, t) && t[0] == 0x22);
  CHECK(atlas_texel(0, 6, Y + 2, t) && t[0] == 0 && t[3] == 0);  // under the shorter one
  CHECK(atlas_texel(0, 20, Y, t) && t[0] == 0x33);
  CHECK(atlas_texel(0, 22, Y + 2, t) && t[0] == 0x33);
  CHECK(atlas_texel(0, 30, Y + 1, t) && t[0] == 0x99);

  // (queued puts go into the texture before the atlas grows: copied with the pages kept)
  mb_atlas_upload(40, Y, 2, 2, gd);
  CHECK(atlas_puts_n == 1);
  int was_pages = atlas_pages_n;
  CHECK(mb_host_atlas_pages(0, was_pages + 1) == 1);
  CHECK(atlas_puts_n == 0);
  CHECK(atlas_texel(0, 41, Y + 1, t) && t[0] == 0x44);
  CHECK(atlas_texel(0, 0, Y, t) && t[0] == 0x11);
  CHECK(mb_host_atlas_pages(0, was_pages) == 1);
  // (a put for a page the atlas does not have: not queued, every window's next frame drawn again, refused)
  uint64_t seq0 = g_atlas_overwrite_seq;
  CHECK(mb_atlas_upload(0, mb_atlas_size * was_pages + 1, 2, 2, gd) == 0);
  CHECK(atlas_puts_n == 0);
  CHECK(g_atlas_overwrite_seq == seq0 + 1);
  // (no atlas, its device made anew or not yet, or no pixels: refused, nothing queued, the next frames drawn again;
  // win_text.cpp's put then says 0, #990)
  ID3D11Texture2D *had = atlas;
  atlas = NULL;
  seq0 = g_atlas_overwrite_seq;
  CHECK(mb_atlas_upload(40, Y, 2, 2, gd) == 0);
  CHECK(atlas_puts_n == 0);
  CHECK(g_atlas_overwrite_seq == seq0 + 1);
  atlas = had;
  CHECK(mb_atlas_upload(40, Y, 2, 2, NULL) == 0);
  CHECK(atlas_puts_n == 0);
  // (one queued: 1)
  CHECK(mb_atlas_upload(40, Y, 2, 2, gd) == 1);
  CHECK(atlas_puts_n == 1);
  atlas_flush();

  // Pure D3D11 timestamp query sanitization: rejects zero begin timestamp (system uptime glitch),
  // disjoint/zero-frequency intervals, reversed timestamps, and >60s implausible spans.
  {
    D3D11_QUERY_DATA_TIMESTAMP_DISJOINT ok_dj = {10000000ULL, FALSE};
    D3D11_QUERY_DATA_TIMESTAMP_DISJOINT bad_disjoint = {10000000ULL, TRUE};
    D3D11_QUERY_DATA_TIMESTAMP_DISJOINT zero_freq = {0ULL, FALSE};
    CHECK(win_gpu_query_ms(NULL, 1000ULL, 2000ULL) == -1.0);
    CHECK(win_gpu_query_ms(&bad_disjoint, 1000ULL, 2000ULL) == -1.0);
    CHECK(win_gpu_query_ms(&zero_freq, 1000ULL, 2000ULL) == -1.0);
    CHECK(win_gpu_query_ms(&ok_dj, 0ULL, 5414852890000ULL) == -1.0);  // t0 == 0 uptime leak
    CHECK(win_gpu_query_ms(&ok_dj, 5000ULL, 4000ULL) == -1.0);        // reversed timestamps
    CHECK(win_gpu_query_ms(&ok_dj, 1000ULL, 1000ULL + 600010000ULL) == -1.0);  // >60s cap
    double m_zero = win_gpu_query_ms(&ok_dj, 1000ULL, 1000ULL);
    double m_norm = win_gpu_query_ms(&ok_dj, 5414852800000ULL, 5414852845000ULL);
    double m_slow = win_gpu_query_ms(&ok_dj, 1000ULL, 1000ULL + 38790000ULL);
    double m_cap = win_gpu_query_ms(&ok_dj, 1000ULL, 1000ULL + 600000000ULL);
    CHECK(m_zero == 0.0);
    CHECK(m_norm >= 4.499 && m_norm <= 4.501);
    CHECK(m_slow >= 3878.999 && m_slow <= 3879.001);
    CHECK(m_cap >= 59999.999 && m_cap <= 60000.001);
  }

  // The GPU's time: a ring of timestamp queries round each submitted frame, read without waiting once done.
  gpu_q_ensure();
  printf("win_vbuf: gpu queries %s\n", gpu_q_ok ? "made" : "not had (-1)");
  if (gpu_q_ok) {
    static float ginst[4 * MB_INST];
    fill_rect_instances(ginst, 4);
    for (int i = 0; i < MB_GPU_Q_SLOTS + 2; i++) CHECK(submit(ginst, 4, 1.0, 1.0, 1.0) == 1);
    ctx->Flush();
    int in_flight = 1;
    double ms = -1.0;
    for (int tries = 0; tries < 1000 && in_flight; tries++) {
      ms = mb_host_gpu_ms();
      in_flight = 0;
      for (int i = 0; i < MB_GPU_Q_SLOTS; i++) in_flight |= gpu_q[i].in_flight;
      if (in_flight) Sleep(1);
    }
    printf("win_vbuf: gpu ms %.4f\n", ms);
    CHECK(!in_flight);
    CHECK(ms >= 0.0 && ms <= MB_WIN_GPU_MS_MAX);
    // gpu_q_free() must clear last_gpu_ms so teardown/trim never leaks a stale reading.
    last_gpu_ms = 12.5;
    gpu_q_free();
    CHECK(gpu_q_ok == 0 && gpu_q_init_done == 0);
    CHECK(mb_host_gpu_ms() == -1.0);
  } else {
    CHECK(mb_host_gpu_ms() == -1.0);
  }
}

// A DWM cloak as win_app.c's cloak keeps it (`cloaked`): what was last taken.
static int ignores_cloaked;
static int ignores_cloak_track(void *, int on) {
  ignores_cloaked = on != 0;
  return 1;
}

static void test_hit_rects_and_ignores_style(void) {
  int f0 = failed;
  MbHitRects hr;
  memset(&hr, 0, sizeof hr);

  // Valid + invalid rects mixed: NaN, Inf, zero/negative dimensions filtered out
  double mixed[20] = {
      24.0, 24.0, 120.0, 48.0,
      NAN, 10.0, 20.0, 20.0,
      10.0, INFINITY, 20.0, 20.0,
      0.0, 0.0, 0.0, 30.0,
      0.0, 0.0, 30.0, -1.0,
  };
  CHECK(mb_hit_rects_set(&hr, mixed, 5) == 1);
  CHECK(hr.active == 1 && hr.n == 1);
  CHECK(mb_hit_rects_contains(&hr, 24.0, 24.0) == 1);
  CHECK(mb_hit_rects_contains(&hr, 143.5, 71.5) == 1);
  CHECK(mb_hit_rects_contains(&hr, 144.0, 24.0) == 0);
  CHECK(mb_hit_rects_contains(&hr, 24.0, 72.0) == 0);
  CHECK(mb_hit_rects_contains(&hr, 10.0, 10.0) == 0);
  CHECK(mb_hit_rects_contains(&hr, NAN, 30.0) == 0);

  // Integer region rounding helper
  int bx = 0, by = 0, bw = 0, bh = 0;
  CHECK(mb_hit_rect_to_int_bounds(24.2, 10.7, 100.4, 50.1, &bx, &by, &bw, &bh) == 1);
  CHECK(bx == 24 && by == 10 && bw == 101 && bh == 51);
  CHECK(mb_hit_rect_to_int_bounds(0.0, 0.0, 0.0, 10.0, &bx, &by, &bw, &bh) == 0);

  // Combined effective_ignores + mb_win_ignores_mouse_ex_style (no_redir=1: DComp, no LWA)
  int owned = 0, need_lwa = 0;
  uint32_t ex = 0x00200000u;  // WS_EX_NOREDIRECTIONBITMAP
  int eff = mb_hit_rects_effective_ignores(0, hr.active, mb_hit_rects_contains(&hr, 5.0, 5.0), 0);
  CHECK(eff == 1);
  ex = mb_win_ignores_mouse_ex_style(ex, eff, &owned, 1, &need_lwa);
  CHECK((ex & (MB_WIN_EX_LAYERED | MB_WIN_EX_TRANSPARENT)) == (MB_WIN_EX_LAYERED | MB_WIN_EX_TRANSPARENT));
  CHECK(owned == 1 && need_lwa == 0);

  // Cursor moves inside -> clickable, clears owned WS_EX_LAYERED | WS_EX_TRANSPARENT
  eff = mb_hit_rects_effective_ignores(0, hr.active, mb_hit_rects_contains(&hr, 40.0, 40.0), 0);
  CHECK(eff == 0);
  ex = mb_win_ignores_mouse_ex_style(ex, eff, &owned, 1, &need_lwa);
  CHECK((ex & (MB_WIN_EX_LAYERED | MB_WIN_EX_TRANSPARENT)) == 0u && owned == 0 && need_lwa == 0);

  // Drag active while cursor outside -> stays clickable
  eff = mb_hit_rects_effective_ignores(0, hr.active, mb_hit_rects_contains(&hr, 2.0, 2.0), 1);
  CHECK(eff == 0);
  ex = mb_win_ignores_mouse_ex_style(ex, eff, &owned, 1, &need_lwa);
  CHECK((ex & MB_WIN_EX_TRANSPARENT) == 0u);

  // Explicit ignores_mouse overrides both inside cursor and active drag
  eff = mb_hit_rects_effective_ignores(1, hr.active, mb_hit_rects_contains(&hr, 40.0, 40.0), 1);
  CHECK(eff == 1);
  ex = mb_win_ignores_mouse_ex_style(ex, eff, &owned, 1, &need_lwa);
  CHECK((ex & (MB_WIN_EX_LAYERED | MB_WIN_EX_TRANSPARENT)) == (MB_WIN_EX_LAYERED | MB_WIN_EX_TRANSPARENT));

  // GDI-redirected (no_redir=0) requests SetLayeredWindowAttributes when adding WS_EX_LAYERED
  int owned_gdi = 0, need_lwa_gdi = 0;
  uint32_t ex_gdi = 0u;
  ex_gdi = mb_win_ignores_mouse_ex_style(ex_gdi, 1, &owned_gdi, 0, &need_lwa_gdi);
  CHECK(owned_gdi == 1 && need_lwa_gdi == 1 &&
        (ex_gdi & (MB_WIN_EX_LAYERED | MB_WIN_EX_TRANSPARENT)) == (MB_WIN_EX_LAYERED | MB_WIN_EX_TRANSPARENT));

  // Non-empty array of all-invalid rects -> active with 0 rects (full pass-through unless drag)
  double all_bad[8] = {0.0, 0.0, -5.0, 10.0, NAN, NAN, 10.0, 10.0};
  CHECK(mb_hit_rects_set(&hr, all_bad, 2) == 1 && hr.active == 1 && hr.n == 0);
  CHECK(mb_hit_rects_effective_ignores(0, hr.active, mb_hit_rects_contains(&hr, 40.0, 40.0), 0) == 1);
  CHECK(mb_hit_rects_effective_ignores(0, hr.active, mb_hit_rects_contains(&hr, 40.0, 40.0), 1) == 0);

  // Empty array clears region mode -> restores full-window clickability
  CHECK(mb_hit_rects_set(&hr, NULL, 0) == 1 && hr.active == 0 && hr.n == 0);
  CHECK(mb_hit_rects_effective_ignores(0, hr.active, 0, 0) == 0);
  CHECK(mb_hit_rects_effective_ignores(1, hr.active, 1, 1) == 1);

  // Held (DWM-cloaked), closing or hidden by the app: through whatever its regions (pointer inside, a press held),
  // and back to its regions once uncloaked / shown (mb_win_effective_ignores, win_app.c win_apply_ignores_mouse)
  {
    double one[4] = {20.0, 20.0, 40.0, 40.0};
    CHECK(mb_hit_rects_set(&hr, one, 1) == 1 && hr.active == 1);
    int in = mb_hit_rects_contains(&hr, 30.0, 30.0);
    CHECK(in == 1);
    for (int which = 0; which < 3; which++) {
      int held = which == 0, closing = which == 1, hidden = which == 2;
      CHECK(mb_win_effective_ignores(0, held, closing, hidden, hr.active, in, 1) == 1);
      CHECK(mb_win_effective_ignores(0, held, closing, hidden, 0, 0, 0) == 1);
      for (int no_redir = 0; no_redir < 2; no_redir++) {
        int own = 0, lwa = -1;
        uint32_t base = no_redir ? 0x00200000u : 0u;  // WS_EX_NOREDIRECTIONBITMAP or a GDI-redirected window
        uint32_t x = mb_win_ignores_mouse_ex_style(base, mb_win_effective_ignores(0, held, closing, hidden, hr.active,
                                                                                  in, 1),
                                                   &own, no_redir, &lwa);
        CHECK(x == (base | MB_WIN_EX_LAYERED | MB_WIN_EX_TRANSPARENT) && own == 1 && lwa == !no_redir);
        // uncloaked with its regions, the pointer inside: clickable, the layered bit it added gone
        x = mb_win_ignores_mouse_ex_style(x, mb_win_effective_ignores(0, 0, 0, 0, hr.active, in, 0), &own, no_redir,
                                          &lwa);
        CHECK(x == base && own == 0);
        // the pointer outside its regions: through again by the regions' rule
        CHECK(mb_win_effective_ignores(0, 0, 0, 0, hr.active, mb_hit_rects_contains(&hr, 5.0, 5.0), 0) == 1);
        // held again with no regions, then shown: clickable everywhere
        x = mb_win_ignores_mouse_ex_style(x, mb_win_effective_ignores(0, held, closing, hidden, 0, 0, 0), &own,
                                          no_redir, &lwa);
        CHECK(x == (base | MB_WIN_EX_LAYERED | MB_WIN_EX_TRANSPARENT) && own == 1);
        x = mb_win_ignores_mouse_ex_style(x, mb_win_effective_ignores(0, 0, 0, 0, 0, 0, 0), &own, no_redir, &lwa);
        CHECK(x == base && own == 0);
      }
    }
  }

  // Kept cloaked by the app (keep_cloaked): `held` let go after its frame with no uncloak, still through (held ||
  // cloaked, win_app.c win_slot_cloaked) till the cloak is taken off
  {
    int held = 2, own = 0, lwa = 0;
    double retry = -1.0, paced = -1.0, margin = 0.0;
    ignores_cloaked = 1;
    uint32_t x = mb_win_ignores_mouse_ex_style(0x00200000u, mb_win_effective_ignores(0, 1, 0, 0, 0, 0, 0), &own, 1,
                                               &lwa);
    CHECK(mb_win_held_shown_step((void *)1, &held, 1, 0.0, &retry, &paced, &margin, ignores_cloak_track) == 0);
    CHECK(held == 0 && ignores_cloaked == 1);
    x = mb_win_ignores_mouse_ex_style(x, mb_win_effective_ignores(0, held || ignores_cloaked, 0, 0, 0, 0, 0), &own, 1,
                                      &lwa);
    CHECK((x & (MB_WIN_EX_LAYERED | MB_WIN_EX_TRANSPARENT)) == (MB_WIN_EX_LAYERED | MB_WIN_EX_TRANSPARENT));
    ignores_cloak_track(NULL, 0);
    x = mb_win_ignores_mouse_ex_style(x, mb_win_effective_ignores(0, held || ignores_cloaked, 0, 0, 0, 0, 0), &own, 1,
                                      &lwa);
    CHECK(x == 0x00200000u && own == 0);
  }

  mb_hit_rects_free(&hr);
  if (failed == f0) printf("win_vbuf: hit_rects and ignores style ok\n");
}

static void test_win_display_change_filter(void) {
  int f0 = failed;
  CHECK(MB_DISPLAY_CHANGED_JSON_LEN == 24);
  CHECK(strcmp(MB_DISPLAY_CHANGED_JSON, "{\"display_changed\":true}") == 0);

  // WM_DISPLAYCHANGE emits on primary window only (never duplicated on secondary windows).
  CHECK(mb_win_should_emit_display_changed(
            WM_DISPLAYCHANGE, 0, 1, WM_DISPLAYCHANGE, WM_SETTINGCHANGE, (uintptr_t)SPI_SETWORKAREA) == 1);
  CHECK(mb_win_should_emit_display_changed(
            WM_DISPLAYCHANGE, 0, 0, WM_DISPLAYCHANGE, WM_SETTINGCHANGE, (uintptr_t)SPI_SETWORKAREA) == 0);

  // WM_SETTINGCHANGE emits only for SPI_SETWORKAREA on primary window; unrelated settings never emit.
  CHECK(mb_win_should_emit_display_changed(
            WM_SETTINGCHANGE, (uintptr_t)SPI_SETWORKAREA, 1, WM_DISPLAYCHANGE, WM_SETTINGCHANGE,
            (uintptr_t)SPI_SETWORKAREA) == 1);
  CHECK(mb_win_should_emit_display_changed(
            WM_SETTINGCHANGE, (uintptr_t)SPI_SETWORKAREA, 0, WM_DISPLAYCHANGE, WM_SETTINGCHANGE,
            (uintptr_t)SPI_SETWORKAREA) == 0);
  CHECK(mb_win_should_emit_display_changed(
            WM_SETTINGCHANGE, 0, 1, WM_DISPLAYCHANGE, WM_SETTINGCHANGE, (uintptr_t)SPI_SETWORKAREA) == 0);
  CHECK(mb_win_should_emit_display_changed(
            WM_SETTINGCHANGE, (uintptr_t)SPI_SETSCREENREADER, 1, WM_DISPLAYCHANGE, WM_SETTINGCHANGE,
            (uintptr_t)SPI_SETWORKAREA) == 0);
  CHECK(mb_win_should_emit_display_changed(
            WM_SETTINGCHANGE, (uintptr_t)SPI_SETHIGHCONTRAST, 1, WM_DISPLAYCHANGE, WM_SETTINGCHANGE,
            (uintptr_t)SPI_SETWORKAREA) == 0);
  CHECK(mb_win_should_emit_display_changed(
            WM_SIZE, (uintptr_t)SPI_SETWORKAREA, 1, WM_DISPLAYCHANGE, WM_SETTINGCHANGE,
            (uintptr_t)SPI_SETWORKAREA) == 0);

  if (failed == f0) printf("win_vbuf: display_changed filter ok\n");
}

// 27. A hidden top-level window brought back after its hide trimmed it to 16x16 (win_reveal.h, win_app.c
//     win_reshow_hold / win_rehide_release / held_shown_now): held cloaked till its frame back is presented, never
//     twice, let go of when hidden again first, a failed cloak no hold, embedded children and keep_cloaked kept.
#ifndef DWM_CLOAKED_APP
#define DWM_CLOAKED_APP 0x0000001
#endif
static int reshow_cloak_calls, reshow_uncloak_calls;
static int reshow_dwm_cloak(void *h, int on) {
  BOOL b = on ? TRUE : FALSE;
  if (on) reshow_cloak_calls++;
  else reshow_uncloak_calls++;
  return SUCCEEDED(DwmSetWindowAttribute((HWND)h, DWMWA_CLOAK, &b, sizeof b));
}
static int reshow_failing_cloak(void *, int on) {
  if (on) reshow_cloak_calls++;
  else reshow_uncloak_calls++;
  return 0;
}
static int reshow_counting_cloak(void *, int on) {
  if (on) reshow_cloak_calls++;
  else reshow_uncloak_calls++;
  return 1;
}
static int reshow_cloaked(HWND h) {
  DWORD c = 0;
  if (FAILED(DwmGetWindowAttribute(h, DWMWA_CLOAKED, &c, sizeof c))) return -1;
  return (c & DWM_CLOAKED_APP) ? 1 : 0;
}

// The host's slot as these helpers see it, driven as win_app.c drives it.
struct ReshowSlot {
  HWND h;
  int embedded, closing, keep_cloaked, held, present_retries, trimmed;
  uint64_t buf_gen;
};
static void reshow_hide(ReshowSlot *s, mb_win_cloak_fn fn) {
  // (WM_SHOWWINDOW(FALSE): trimmed while WS_VISIBLE is still set, the window passed as the one hiding)
  ShowWindow(s->h, SW_HIDE);
  mb_win_buffer_lost(s->embedded, &s->buf_gen, &s->trimmed, &s->held, NULL);
  mb_win_rehide_release(s->h, s->closing, s->keep_cloaked, &s->held, &s->present_retries, fn);
}
static int reshow_show(ReshowSlot *s, mb_win_cloak_fn fn) {
  int held = mb_win_reshow_hold(s->h, s->embedded, s->closing, IsWindowVisible(s->h) != 0, s->trimmed, &s->held,
                                &s->present_retries, fn);
  ShowWindow(s->h, SW_SHOWNOACTIVATE);
  return held;
}
static void reshow_present(ReshowSlot *s, int ok) {
  int win0_rev = 0, sub = 0, pres = 0, want = 0;
  double paced_at = -1.0, margin = 0.0;
  int must = mb_win_must_present(s->held, 0, 0, 0, 1);
  mb_win_on_present_result(must, ok, ok, 0, 0, 128.0, 128.0, 1000.0, &s->held, &win0_rev, &sub, &pres,
                           &s->present_retries, &want, &paced_at, &margin);
  mb_win_trim_on_present(ok, &s->trimmed);
}
static void reshow_shown_now(ReshowSlot *s, mb_win_cloak_fn fn) {
  if (s->held != 2 || s->closing) return;
  s->held = 0;
  if (!s->keep_cloaked) fn(s->h, 0);
}

// The first window (slot 0) as held_shown_now drives it: its own hold as it is brought back, the app's reveal after a
// frame (mb_app_reveal_after_frame: win0_reveal 1) and the single uncloak decision (mb_win0_reveal_step).
struct ReshowWin0 {
  int held, trimmed, win0_reveal, to_show, shown, keep_cloaked, retries;
  double paced_at, paced_margin, uncloak_retry_at;
};
static mb_win_cloak_fn reshow_flaky_base;
static int reshow_flaky_fail_uncloaks;
static int reshow_flaky_cloak(void *h, int on) {
  if (!on && reshow_flaky_fail_uncloaks > 0) {
    reshow_flaky_fail_uncloaks--;
    reshow_uncloak_calls++;
    return 0;
  }
  return reshow_flaky_base(h, on);
}
static void reshow_win0_present(ReshowWin0 *w, int pics_missing, double frame_w, double now) {
  int sub = 0, pres = 0, want = 0;
  int must = mb_win_must_present(w->held, 1, w->win0_reveal, w->to_show, w->shown);
  mb_win_on_present_result(must, 1, 1, 1, pics_missing, frame_w, 120.0, now, &w->held, &w->win0_reveal, &sub, &pres,
                           &w->retries, &want, &w->paced_at, &w->paced_margin);
  mb_win_trim_on_present(1, &w->trimmed);
}
static int reshow_win0_shown_now(ReshowWin0 *w, void *h, double now, mb_win_cloak_fn fn) {
  int first_ready = mb_win_try_reveal_win0(&w->to_show, &w->shown, 1, 1);
  return mb_win0_reveal_step(h, &w->held, &w->win0_reveal, first_ready, w->to_show && !w->shown, 0, w->keep_cloaked,
                             now, &w->uncloak_retry_at, &w->paced_at, &w->paced_margin, fn);
}
// Hidden (trimmed), brought back (held), the app's reveal asked: mode 0 a frame with pictures missing, 1 one 32 px
// wide, 2 a complete one, 3 a complete one kept cloaked; then the next complete frame.
static void reshow_win0_scenarios(void *h, mb_win_cloak_fn fn, int dwm) {
  for (int mode = 0; mode < 4; mode++) {
    ReshowWin0 w = {0, 0, 0, 0, 1, mode == 3, 0, -1.0, 0.0, -1.0};
    uint64_t gen = 0;
    mb_win_buffer_lost(0, &gen, &w.trimmed, &w.held, &w.win0_reveal);
    reshow_cloak_calls = reshow_uncloak_calls = 0;
    CHECK(mb_win_reshow_hold(h, 0, 0, 0, w.trimmed, &w.held, &w.retries, fn) == 1 && w.held == 1);
    w.win0_reveal = 1;  // mb_app_reveal_after_frame(0)
    reshow_win0_present(&w, mode == 0, mode == 1 ? 32.0 : 160.0, 1000.0);
    CHECK(w.held == 2);
    int un = reshow_win0_shown_now(&w, h, 1000.0, fn);
    if (mode < 2) {
      // the app's reveal still waits: the hold ends its own wait, the window stays cloaked
      CHECK(un == 0 && w.held == 0 && w.win0_reveal == 1 && reshow_uncloak_calls == 0);
      if (dwm) CHECK(reshow_cloaked((HWND)h) == 1);
      reshow_win0_present(&w, 0, 160.0, 1016.0);
      CHECK(w.win0_reveal == 2);
      un = reshow_win0_shown_now(&w, h, 1016.0, fn);
    }
    if (mode == 3) {
      CHECK(un == 0 && reshow_uncloak_calls == 0 && w.held == 0 && w.win0_reveal == 0);
      if (dwm) CHECK(reshow_cloaked((HWND)h) == 1);
      fn(h, 0);
    } else {
      CHECK(un == 1 && reshow_uncloak_calls == 1 && w.held == 0 && w.win0_reveal == 0);
      if (dwm) CHECK(reshow_cloaked((HWND)h) == 0);
    }
    // nothing owed: a later round uncloaks nothing more
    CHECK(reshow_win0_shown_now(&w, h, 1032.0, fn) == 0);
  }
  // One uncloak refused: the reveal kept owed (held 2) and retried on the paced timer; the next round uncloaks.
  {
    ReshowWin0 w = {0, 1, 0, 0, 1, 0, 0, -1.0, 0.0, -1.0};
    reshow_flaky_base = fn;
    reshow_flaky_fail_uncloaks = 1;
    reshow_cloak_calls = reshow_uncloak_calls = 0;
    CHECK(mb_win_reshow_hold(h, 0, 0, 0, w.trimmed, &w.held, &w.retries, reshow_flaky_cloak) == 1);
    reshow_win0_present(&w, 0, 160.0, 2000.0);
    CHECK(reshow_win0_shown_now(&w, h, 2000.0, reshow_flaky_cloak) == 0);
    CHECK(w.held == 2 && reshow_uncloak_calls == 1 && w.paced_at == 2000.0 + MB_WIN_RETRY_BACKOFF_MS);
    if (dwm) CHECK(reshow_cloaked((HWND)h) == 1);
    reshow_win0_present(&w, 0, 160.0, w.paced_at);
    CHECK(reshow_win0_shown_now(&w, h, w.paced_at, reshow_flaky_cloak) == 1);
    CHECK(w.held == 0 && reshow_uncloak_calls == 2);
    if (dwm) CHECK(reshow_cloaked((HWND)h) == 0);
  }
  // The first showing (window_hold) and the app's reveal together: one uncloak, once both are there.
  {
    ReshowWin0 w = {0, 0, 1, 1, 0, 0, 0, -1.0, 0.0, -1.0};
    fn(h, 1);
    reshow_uncloak_calls = 0;
    reshow_win0_present(&w, 1, 160.0, 3000.0);
    CHECK(reshow_win0_shown_now(&w, h, 3000.0, fn) == 0 && w.shown == 1 && reshow_uncloak_calls == 0);
    reshow_win0_present(&w, 0, 160.0, 3016.0);
    CHECK(reshow_win0_shown_now(&w, h, 3016.0, fn) == 1 && reshow_uncloak_calls == 1);
    if (dwm) CHECK(reshow_cloaked((HWND)h) == 0);
  }
  // The app's reveal's frame there (win0_reveal 2), then hidden (trimmed) and shown again before any round: that frame
  // was given back by the trim, so the reveal waits again for a complete frame after it (one with pictures missing
  // uncloaks nothing).
  {
    ReshowWin0 w = {0, 1, 0, 0, 1, 0, 0, -1.0, 0.0, -1.0};
    reshow_cloak_calls = reshow_uncloak_calls = 0;
    CHECK(mb_win_reshow_hold(h, 0, 0, 0, w.trimmed, &w.held, &w.retries, fn) == 1);
    w.win0_reveal = 1;
    reshow_win0_present(&w, 0, 160.0, 4000.0);
    CHECK(w.held == 2 && w.win0_reveal == 2);
    // hidden: win_note_trimmed (mb_win_buffer_lost: the reveal and the hold's frame given back), win_rehide_release
    uint64_t gen = 0;
    mb_win_buffer_lost(0, &gen, &w.trimmed, &w.held, &w.win0_reveal);
    CHECK(w.win0_reveal == 1 && w.held == 1 && gen == 1);
    mb_win_rehide_release(h, 0, 0, &w.held, &w.retries, fn);
    CHECK(w.held == 0 && reshow_uncloak_calls == 1);
    // shown again: held anew (win_reshow_hold: mb_win0_reveal_on_trim again, a no-op here)
    CHECK(mb_win_reshow_hold(h, 0, 0, 0, w.trimmed, &w.held, &w.retries, fn) == 1 && w.held == 1);
    mb_win0_reveal_on_trim(&w.win0_reveal);
    CHECK(reshow_win0_shown_now(&w, h, 4004.0, fn) == 0 && reshow_uncloak_calls == 1);
    reshow_win0_present(&w, 1, 160.0, 4016.0);
    CHECK(w.held == 2 && w.win0_reveal == 1);
    CHECK(reshow_win0_shown_now(&w, h, 4016.0, fn) == 0 && w.held == 0 && reshow_uncloak_calls == 1);
    if (dwm) CHECK(reshow_cloaked((HWND)h) == 1);
    reshow_win0_present(&w, 0, 160.0, 4032.0);
    CHECK(reshow_win0_shown_now(&w, h, 4032.0, fn) == 1 && reshow_uncloak_calls == 2);
    if (dwm) CHECK(reshow_cloaked((HWND)h) == 0);
    // (a reveal not yet ready is left as it is)
    int rev = 1;
    mb_win0_reveal_on_trim(&rev);
    CHECK(rev == 1);
    rev = 0;
    mb_win0_reveal_on_trim(&rev);
    CHECK(rev == 0);
  }
  // Uncloaks refused while another window animates (a round every 16 ms): DWM asked once, then not again till
  // MB_WIN_RETRY_BACKOFF_MS is past; for the first window and for one beside it alike.
  {
    ReshowWin0 w = {0, 1, 0, 0, 1, 0, 0, -1.0, 0.0, -1.0};
    int held1 = 0, retries1 = 0;
    double retry1 = -1.0, paced1 = -1.0, margin1 = 0.0;
    reshow_flaky_base = fn;
    reshow_flaky_fail_uncloaks = 1000;
    reshow_cloak_calls = reshow_uncloak_calls = 0;
    CHECK(mb_win_reshow_hold(h, 0, 0, 0, w.trimmed, &w.held, &w.retries, reshow_flaky_cloak) == 1);
    CHECK(mb_win_reshow_hold(h, 0, 0, 0, 1, &held1, &retries1, reshow_flaky_cloak) == 1);
    reshow_win0_present(&w, 0, 160.0, 5000.0);
    held1 = 2;  // (its frame presented)
    CHECK(reshow_win0_shown_now(&w, h, 5000.0, reshow_flaky_cloak) == 0);
    CHECK(mb_win_held_shown_step(h, &held1, 0, 5000.0, &retry1, &paced1, &margin1, reshow_flaky_cloak) == 0);
    CHECK(reshow_uncloak_calls == 2 && w.held == 2 && held1 == 2);
    CHECK(w.uncloak_retry_at == 5000.0 + MB_WIN_RETRY_BACKOFF_MS && retry1 == 5000.0 + MB_WIN_RETRY_BACKOFF_MS);
    CHECK(w.paced_at == 5000.0 + MB_WIN_RETRY_BACKOFF_MS && paced1 == 5000.0 + MB_WIN_RETRY_BACKOFF_MS);
    for (int j = 1; j <= 15; j++) {
      double now = 5000.0 + 16.0 * j;
      CHECK(reshow_win0_shown_now(&w, h, now, reshow_flaky_cloak) == 0);
      CHECK(mb_win_held_shown_step(h, &held1, 0, now, &retry1, &paced1, &margin1, reshow_flaky_cloak) == 0);
    }
    CHECK(reshow_uncloak_calls == 2 && w.held == 2 && held1 == 2);
    if (dwm) CHECK(reshow_cloaked((HWND)h) == 1);
    // due: asked once more each, refused again, the next try 250 ms on
    CHECK(reshow_win0_shown_now(&w, h, 5250.0, reshow_flaky_cloak) == 0);
    CHECK(mb_win_held_shown_step(h, &held1, 0, 5250.0, &retry1, &paced1, &margin1, reshow_flaky_cloak) == 0);
    CHECK(reshow_uncloak_calls == 4 && w.uncloak_retry_at == 5500.0 && retry1 == 5500.0);
    // DWM takes it again: uncloaked at the next due round, the retry cleared
    reshow_flaky_fail_uncloaks = 0;
    CHECK(reshow_win0_shown_now(&w, h, 5300.0, reshow_flaky_cloak) == 0 && reshow_uncloak_calls == 4);
    CHECK(reshow_win0_shown_now(&w, h, 5500.0, reshow_flaky_cloak) == 1);
    CHECK(mb_win_held_shown_step(h, &held1, 0, 5500.0, &retry1, &paced1, &margin1, reshow_flaky_cloak) == 1);
    CHECK(w.held == 0 && held1 == 0 && w.uncloak_retry_at < 0.0 && retry1 < 0.0);
    if (dwm) CHECK(reshow_cloaked((HWND)h) == 0);
  }
  // Its own frame redrawn meanwhile (the pace taken): the retry's wake set back, DWM not asked; idle, it still wakes at
  // the retry. While the retry waits, frames_paced_with skips the reveal's mb_render_finish (mb_win_uncloak_waits).
  {
    ReshowWin0 w = {0, 1, 0, 0, 1, 0, 0, -1.0, 0.0, -1.0};
    reshow_flaky_base = fn;
    reshow_flaky_fail_uncloaks = 1;
    reshow_cloak_calls = reshow_uncloak_calls = 0;
    CHECK(mb_win_reshow_hold(h, 0, 0, 0, w.trimmed, &w.held, &w.retries, reshow_flaky_cloak) == 1);
    reshow_win0_present(&w, 0, 160.0, 6000.0);
    w.paced_at = 6100.0;  // (an earlier pace)
    CHECK(reshow_win0_shown_now(&w, h, 6000.0, reshow_flaky_cloak) == 0);
    CHECK(w.held == 2 && w.uncloak_retry_at == 6250.0 && w.paced_at == 6100.0 && reshow_uncloak_calls == 1);
    CHECK(mb_win_uncloak_waits(6016.0, &w.uncloak_retry_at) && !mb_win_uncloak_waits(6250.0, &w.uncloak_retry_at));
    w.paced_at = -1.0;  // (taken by its own frame at 6100)
    reshow_win0_present(&w, 0, 160.0, 6100.0);
    CHECK(reshow_win0_shown_now(&w, h, 6100.0, reshow_flaky_cloak) == 0);
    CHECK(w.held == 2 && w.paced_at == 6250.0 && w.uncloak_retry_at == 6250.0 && reshow_uncloak_calls == 1);
    CHECK(reshow_win0_shown_now(&w, h, w.paced_at, reshow_flaky_cloak) == 1 && reshow_uncloak_calls == 2);
    if (dwm) CHECK(reshow_cloaked((HWND)h) == 0);
  }
  // The app's reveal's frame there (win0_reveal 2), its uncloak refused: the reveal kept as it is (not folded into
  // `held`), so hidden (trimmed) and shown again it waits for a complete frame after the trim; one with pictures
  // missing uncloaks nothing even with DWM taking uncloaks again.
  {
    ReshowWin0 w = {0, 1, 0, 0, 1, 0, 0, -1.0, 0.0, -1.0};
    reshow_flaky_base = fn;
    reshow_flaky_fail_uncloaks = 1000;
    reshow_cloak_calls = reshow_uncloak_calls = 0;
    CHECK(mb_win_reshow_hold(h, 0, 0, 0, w.trimmed, &w.held, &w.retries, reshow_flaky_cloak) == 1);
    w.win0_reveal = 1;
    reshow_win0_present(&w, 0, 160.0, 7000.0);
    CHECK(w.held == 2 && w.win0_reveal == 2);
    CHECK(reshow_win0_shown_now(&w, h, 7000.0, reshow_flaky_cloak) == 0);
    CHECK(w.win0_reveal == 2 && w.held == 2 && reshow_uncloak_calls == 1);
    // not due: both kept, DWM not asked
    CHECK(reshow_win0_shown_now(&w, h, 7016.0, reshow_flaky_cloak) == 0);
    CHECK(w.win0_reveal == 2 && w.held == 2 && reshow_uncloak_calls == 1);
    // hidden (trimmed; its uncloak refused again on the hide), then shown again before any round
    uint64_t gen = 0;
    mb_win_buffer_lost(0, &gen, &w.trimmed, &w.held, &w.win0_reveal);
    CHECK(w.win0_reveal == 1 && w.held == 1);
    w.uncloak_retry_at = -1.0;  // (win_rehide_release)
    CHECK(mb_win_rehide_release(h, 0, 0, &w.held, &w.retries, reshow_flaky_cloak) == 0 && w.held == 2);
    CHECK(mb_win_reshow_hold(h, 0, 0, 0, w.trimmed, &w.held, &w.retries, reshow_flaky_cloak) == 1 && w.held == 1);
    mb_win0_reveal_on_trim(&w.win0_reveal);
    reshow_flaky_fail_uncloaks = 0;  // (DWM takes uncloaks again)
    reshow_win0_present(&w, 1, 160.0, 7032.0);
    CHECK(w.held == 2 && w.win0_reveal == 1);
    int calls = reshow_uncloak_calls;
    CHECK(reshow_win0_shown_now(&w, h, 7032.0, reshow_flaky_cloak) == 0);
    CHECK(w.held == 0 && w.win0_reveal == 1 && reshow_uncloak_calls == calls);
    if (dwm) CHECK(reshow_cloaked((HWND)h) == 1);
    reshow_win0_present(&w, 0, 160.0, 7048.0);
    CHECK(reshow_win0_shown_now(&w, h, 7048.0, reshow_flaky_cloak) == 1 && reshow_uncloak_calls == calls + 1);
    CHECK(w.held == 0 && w.win0_reveal == 0 && w.uncloak_retry_at < 0.0);
    if (dwm) CHECK(reshow_cloaked((HWND)h) == 0);
  }
  // The first showing taken with its uncloak refused: no state of its own left, so it is kept owed as `held` 2.
  {
    ReshowWin0 w = {0, 0, 0, 1, 0, 0, 0, -1.0, 0.0, -1.0};
    fn(h, 1);
    reshow_flaky_base = fn;
    reshow_flaky_fail_uncloaks = 1;
    reshow_uncloak_calls = 0;
    reshow_win0_present(&w, 0, 160.0, 8000.0);
    CHECK(reshow_win0_shown_now(&w, h, 8000.0, reshow_flaky_cloak) == 0);
    CHECK(w.shown == 1 && w.held == 2 && w.win0_reveal == 0 && reshow_uncloak_calls == 1);
    CHECK(reshow_win0_shown_now(&w, h, 8250.0, reshow_flaky_cloak) == 1 && w.held == 0 && reshow_uncloak_calls == 2);
    if (dwm) CHECK(reshow_cloaked((HWND)h) == 0);
  }
}

// The app hiding or minimizing its window inside its own frame (ui::on_before_frame -> window_set_visible(wid, false),
// or its minimize): the trim (WM_SHOWWINDOW(FALSE) / WM_SIZE(SIZE_MINIMIZED)) takes the buffer draw_frame sized the
// frame for, so that frame is not presented nor counted (mb_win_buffer_lost, mb_win_frame_lost). Modes: 0 no hide,
// 1 hidden in it and shown again later, 2 hidden and shown again in it, 3 minimized in it and restored later,
// 4 minimized and restored in it. Hidden: cloaked as it is shown again; minimized: never cloaked (DWM kept its
// thumbnail). For the first window (is_win0: mb_win0_reveal_step, its app's reveal waiting) and one beside it
// (mb_win_held_shown_step).
static void reshow_frame_trim_modes(void *h, mb_win_cloak_fn fn, int dwm) {
  for (int is_win0 = 0; is_win0 < 2; is_win0++) {
    for (int mode = 0; mode < 5; mode++) {
      int held = 0, trimmed = 0, retries = 0, want = 0, deferred = 0, away = 0, rev = 0, sub = 0, pres = 0;
      int presented_px = 0, minimizes = mode >= 3;
      uint64_t buf_gen = 0, frame_gen = 0;
      double paced_at = -1.0, margin = 0.0, retry_at = -1.0;
      reshow_cloak_calls = reshow_uncloak_calls = 0;
      // (the renderer's trim took this window's chain: win_note_trimmed)
      auto lost = [&]() { mb_win_buffer_lost(0, &buf_gen, &trimmed, &held, is_win0 ? &rev : NULL); };
      auto hide = [&]() {
        away = 1;
        lost();
        if (!minimizes) mb_win_rehide_release(h, 0, 0, &held, &retries, fn);
      };
      auto show = [&]() {
        // (restored from minimized: visible all along, win_reshow_hold leaves it)
        if (mb_win_reshow_hold(h, 0, 0, minimizes, trimmed, &held, &retries, fn)) retry_at = -1.0;
        away = 0;
        mb_win_restore_frame_on_show(&want, &deferred, 1);
      };
      auto present = [&](int px) {
        if (mb_win_frame_lost(buf_gen, frame_gen, away, &want, &deferred)) return;
        presented_px = px;
        int must = mb_win_must_present(held, is_win0, rev, 0, 1);
        mb_win_on_present_result(must, 1, 1, is_win0, 0, 160.0, 120.0, 1000.0, &held, &rev, &sub, &pres, &retries,
                                 &want, &paced_at, &margin);
        mb_win_trim_on_present(1, &trimmed);
      };
      auto reveal_round = [&]() {
        if (is_win0)
          return mb_win0_reveal_step(h, &held, &rev, 0, 0, 0, 0, 1000.0, &retry_at, &paced_at, &margin, fn);
        return mb_win_held_shown_step(h, &held, 0, 1000.0, &retry_at, &paced_at, &margin, fn);
      };
      if (mode == 0) {
        hide();
        show();
      }
      // (the first's app's reveal asked: a whole frame needed, never one of a buffer a trim took)
      if (is_win0) {
        rev = 1;
        if (!held && fn(h, 1)) reshow_cloak_calls--;  // (cloaked for the reveal as win_app.c has it; not counted)
      }
      // a frame: its size set (frame_gen taken), the app's frame run, presented
      frame_gen = buf_gen;
      want = deferred = 0;
      if (mode == 1 || mode == 3) hide();
      if (mode == 2 || mode == 4) hide(), show();
      want = deferred = 0;  // (the show's own ask aside: what the lost frame asks)
      present(160);
      if (mode == 0) {
        CHECK(presented_px == 160 && held == 2 && trimmed == 0);
      } else {
        // nothing presented into the trimmed buffer, no reveal or trim cleared by it
        CHECK(presented_px == 0 && trimmed == 1 && sub == 0);
        if (is_win0) CHECK(rev == 1);
        CHECK(held == (mode == 2 ? 1 : 0));
        // (shown: asked again now; away: once it is back, never spinning while out of sight)
        int back = mode == 2 || mode == 4;
        CHECK(want == back && deferred == !back);
        // minimized: never cloaked, here or as it is restored
        if (minimizes) CHECK(reshow_cloak_calls == 0);
      }
      CHECK(reveal_round() == (mode == 0 ? 1 : 0));
      if (mode >= 1) {
        if (mode == 2) CHECK(held == 1 && reshow_uncloak_calls == 0);
        if (dwm && (mode == 2 || is_win0)) CHECK(reshow_cloaked((HWND)h) == 1);
        if (mode == 1 || mode == 3) show();
        CHECK(held == (minimizes ? 0 : 1) && want == 1);
        if (minimizes) CHECK(reshow_cloak_calls == 0);
        if (dwm && (!minimizes || is_win0)) CHECK(reshow_cloaked((HWND)h) == 1);
        // the next frame, its size set again: presented whole, revealed once (the minimized one beside the first was
        // never cloaked: nothing to reveal)
        frame_gen = buf_gen;
        present(160);
        CHECK(presented_px == 160 && trimmed == 0 && sub == 1);
        int calls = reshow_uncloak_calls;
        int reveals = !(minimizes && !is_win0);
        CHECK(reveal_round() == reveals && held == 0 && reshow_uncloak_calls == calls + reveals);
        if (is_win0) CHECK(rev == 0);
      }
      if (dwm) CHECK(reshow_cloaked((HWND)h) == 0);
    }
  }
  // A reveal owed (its uncloak refused: `held` 2, cloaked) when a trim takes the buffer (minimized here, never hidden):
  // it waits for a frame presented after the trim, never let go of on the next round.
  for (int is_win0 = 0; is_win0 < 2; is_win0++) {
    int held = 2, trimmed = 0, rev = is_win0 ? 2 : 0, want = 0, sub = 0, pres = 0, retries = 0;
    uint64_t buf_gen = 0;
    double paced_at = -1.0, margin = 0.0, retry_at = -1.0;
    fn(h, 1);
    reshow_uncloak_calls = 0;
    mb_win_buffer_lost(0, &buf_gen, &trimmed, &held, is_win0 ? &rev : NULL);
    CHECK(held == 1 && rev == (is_win0 ? 1 : 0) && trimmed == 1 && buf_gen == 1);
    if (is_win0) CHECK(mb_win0_reveal_step(h, &held, &rev, 0, 0, 0, 0, 2000.0, &retry_at, &paced_at, &margin, fn) == 0);
    else CHECK(mb_win_held_shown_step(h, &held, 0, 2000.0, &retry_at, &paced_at, &margin, fn) == 0);
    CHECK(reshow_uncloak_calls == 0 && held == 1);
    if (dwm) CHECK(reshow_cloaked((HWND)h) == 1);
    // restored, a whole frame presented: revealed then
    int must = mb_win_must_present(held, is_win0, rev, 0, 1);
    CHECK(must == 1);
    mb_win_on_present_result(must, 1, 1, is_win0, 0, 160.0, 120.0, 2016.0, &held, &rev, &sub, &pres, &retries, &want,
                             &paced_at, &margin);
    mb_win_trim_on_present(1, &trimmed);
    int un = is_win0 ? mb_win0_reveal_step(h, &held, &rev, 0, 0, 0, 0, 2016.0, &retry_at, &paced_at, &margin, fn)
                     : mb_win_held_shown_step(h, &held, 0, 2016.0, &retry_at, &paced_at, &margin, fn);
    CHECK(un == 1 && held == 0 && rev == 0 && trimmed == 0 && reshow_uncloak_calls == 1);
    if (dwm) CHECK(reshow_cloaked((HWND)h) == 0);
  }
  // (the helpers alone)
  {
    // same generation never lost; lost: asked now where it is not away, else deferred till it is back
    int want = 0, deferred = 0;
    CHECK(mb_win_frame_lost(3, 3, 0, &want, &deferred) == 0 && want == 0 && deferred == 0);
    CHECK(mb_win_frame_lost(4, 3, 1, &want, &deferred) == 1 && want == 0 && deferred == 1);
    deferred = 0;
    CHECK(mb_win_frame_lost(4, 3, 0, &want, &deferred) == 1 && want == 1 && deferred == 0);
    // a buffer lost: its generation steps (embedded too), a top-level window trimmed, owed reveals sent back to waiting
    uint64_t g = 0;
    int t = 0, held = 2, rev = 2;
    mb_win_buffer_lost(1, &g, &t, &held, NULL);
    CHECK(g == 1 && t == 0 && held == 1);
    held = 1;
    mb_win_buffer_lost(0, &g, &t, &held, &rev);
    CHECK(g == 2 && t == 1 && held == 1 && rev == 1);
    held = 0, rev = 0;
    mb_win_buffer_lost(0, &g, &t, &held, &rev);
    CHECK(g == 3 && held == 0 && rev == 0);
  }
  // A frame built while the window was away (draw_frame), the app's frame bringing it back or not
  // (mb_win_after_away_frame): back, its frame asked now; still away, deferred with no frame or pace asked.
  {
    int want = 1, deferred = 0;
    double pa = 1234.0, pm = 2.0;
    mb_win_after_away_frame(1, &want, &pa, &pm, &deferred);
    CHECK(want == 0 && deferred == 1 && pa < 0.0 && pm == 0.0);
    want = 0, deferred = 0;
    mb_win_after_away_frame(1, &want, &pa, &pm, &deferred);
    CHECK(want == 0 && deferred == 1);
    mb_win_after_away_frame(0, &want, &pa, &pm, &deferred);
    CHECK(want == 1 && deferred == 0);
    want = 0;
    mb_win_after_away_frame(0, &want, &pa, &pm, &deferred);
    CHECK(want == 1 && deferred == 0);
  }
}

static void test_reshow_after_trim(void) {
  int f0 = failed;
  // (a) pure state machine
  {
    int t = 0, hd = 0;
    uint64_t g = 0;
    mb_win_buffer_lost(1, &g, &t, &hd, NULL);
    CHECK(t == 0 && g == 1);  // embedded children: their frame lost, never held as they are shown again
    mb_win_buffer_lost(0, &g, &t, &hd, NULL);
    CHECK(t == 1 && g == 2);
    mb_win_trim_on_present(0, &t);
    CHECK(t == 1);  // a failed submit leaves it trimmed
    mb_win_trim_on_present(1, &t);
    CHECK(t == 0);
    // wants a hold only for a hidden, trimmed, top-level, not closing, not held window
    CHECK(mb_win_reshow_wants_hold(0, 0, 0, 1, 0) == 1);
    CHECK(mb_win_reshow_wants_hold(1, 0, 0, 1, 0) == 0);
    CHECK(mb_win_reshow_wants_hold(0, 1, 0, 1, 0) == 0);
    CHECK(mb_win_reshow_wants_hold(0, 0, 1, 1, 0) == 0);
    CHECK(mb_win_reshow_wants_hold(0, 0, 0, 0, 0) == 0);
    CHECK(mb_win_reshow_wants_hold(0, 0, 0, 1, 1) == 0);
    CHECK(mb_win_reshow_wants_hold(0, 0, 0, 1, 2) == 1);  // (its reveal owed, still cloaked: held again)
    CHECK(mb_win_reshow_wants_hold(0, 0, 1, 1, 2) == 0);
    CHECK(mb_win_reshow_wants_hold(0, 0, 0, 0, 2) == 0);
    void *fake = (void *)(uintptr_t)0x1234;
    int held = 0, retries = 5;
    reshow_cloak_calls = reshow_uncloak_calls = 0;
    CHECK(mb_win_reshow_hold(fake, 0, 0, 0, 1, &held, &retries, reshow_failing_cloak) == 0);
    CHECK(held == 0 && retries == 5 && reshow_cloak_calls == 1);  // cloak refused: shown as before, no hold
    CHECK(mb_win_reshow_hold(NULL, 0, 0, 0, 1, &held, &retries, reshow_counting_cloak) == 0);
    CHECK(mb_win_reshow_hold(fake, 0, 0, 1, 1, &held, &retries, reshow_counting_cloak) == 0);  // visible
    CHECK(reshow_cloak_calls == 1);
    CHECK(mb_win_reshow_hold(fake, 0, 0, 0, 1, &held, &retries, reshow_counting_cloak) == 1);
    CHECK(held == 1 && retries == 0 && reshow_cloak_calls == 2);
    CHECK(mb_win_must_present(held, 0, 0, 0, 1) == 1 && mb_win_must_present(held, 1, 0, 0, 1) == 1);
    CHECK(mb_win_reshow_hold(fake, 0, 0, 0, 1, &held, &retries, reshow_counting_cloak) == 0);  // never twice
    CHECK(reshow_cloak_calls == 2);
    // hidden again before its frame: let go of, uncloaked
    retries = 3;
    CHECK(mb_win_rehide_release(fake, 0, 0, &held, &retries, reshow_counting_cloak) == 1);
    CHECK(held == 0 && retries == 0 && reshow_uncloak_calls == 1);
    CHECK(mb_win_rehide_release(fake, 0, 0, &held, &retries, reshow_counting_cloak) == 0);  // nothing held
    CHECK(reshow_uncloak_calls == 1);
    // held at 2 (presented, before held_shown_now) is let go of too
    held = 2;
    CHECK(mb_win_rehide_release(fake, 0, 0, &held, &retries, reshow_counting_cloak) == 1 && held == 0);
    // keep_cloaked: let go of, left cloaked
    held = 1;
    CHECK(mb_win_rehide_release(fake, 0, 1, &held, &retries, reshow_counting_cloak) == 0);
    CHECK(held == 0 && reshow_uncloak_calls == 2);
    // closing: its own cloak and hold kept
    held = 1;
    CHECK(mb_win_rehide_release(fake, 1, 0, &held, &retries, reshow_counting_cloak) == 0);
    CHECK(held == 1 && reshow_uncloak_calls == 2);
    // hidden again with the uncloak refused: owed (held 2), still cloaked; shown again before any round, it is held
    // again on that cloak (no second cloak) and no round uncloaks it before a frame of this showing is presented
    CHECK(mb_win_rehide_release(fake, 0, 0, &held, &retries, reshow_failing_cloak) == 0);
    CHECK(held == 2 && retries == 0 && reshow_uncloak_calls == 3);
    int cloaks_before = reshow_cloak_calls;
    retries = 4;
    CHECK(mb_win_reshow_hold(fake, 0, 0, 0, 1, &held, &retries, reshow_counting_cloak) == 1);
    CHECK(held == 1 && retries == 0 && reshow_cloak_calls == cloaks_before);
    CHECK(mb_win_must_present(held, 0, 0, 0, 1) == 1);
    double paced_at = -1.0, margin = 3.0, retry_at = -1.0;
    CHECK(mb_win_held_shown_step(fake, &held, 0, 400.0, &retry_at, &paced_at, &margin, reshow_counting_cloak) == 0);
    CHECK(held == 1 && reshow_uncloak_calls == 3);
    {
      int w0_held = held, w0_rev = 0, w0_tr = 1, w0_retries = 0;
      double w0_at = -1.0, w0_margin = 0.0, w0_retry = -1.0;
      CHECK(mb_win0_reveal_step(fake, &w0_held, &w0_rev, 0, 0, 0, 0, 400.0, &w0_retry, &w0_at, &w0_margin,
                                reshow_counting_cloak) == 0);
      CHECK(w0_held == 1 && reshow_uncloak_calls == 3);
      // (the first window the same way: refused on its hide, shown again, held on its cloak)
      w0_held = 1;
      CHECK(mb_win_rehide_release(fake, 0, 0, &w0_held, &w0_retries, reshow_failing_cloak) == 0 && w0_held == 2);
      CHECK(mb_win_reshow_hold(fake, 0, 0, 0, w0_tr, &w0_held, &w0_retries, reshow_counting_cloak) == 1);
      CHECK(w0_held == 1 && reshow_cloak_calls == cloaks_before);
      CHECK(mb_win0_reveal_step(fake, &w0_held, &w0_rev, 0, 0, 0, 0, 400.0, &w0_retry, &w0_at, &w0_margin,
                                reshow_counting_cloak) == 0);
      CHECK(w0_held == 1 && reshow_uncloak_calls == 4);
      // its fresh frame presented: uncloaked once
      int sub = 0, pres = 0, want = 0;
      mb_win_on_present_result(1, 1, 1, 1, 0, 160.0, 120.0, 410.0, &w0_held, &w0_rev, &sub, &pres, &w0_retries,
                               &want, &w0_at, &w0_margin);
      CHECK(w0_held == 2);
      CHECK(mb_win0_reveal_step(fake, &w0_held, &w0_rev, 0, 0, 0, 0, 410.0, &w0_retry, &w0_at, &w0_margin,
                                reshow_counting_cloak) == 1);
      CHECK(w0_held == 0 && reshow_uncloak_calls == 5);
    }
    // its fresh frame presented: only now uncloaked
    {
      int sub = 0, pres = 0, want = 0, w0r = 0;
      mb_win_on_present_result(1, 1, 1, 0, 0, 160.0, 120.0, 410.0, &held, &w0r, &sub, &pres, &retries, &want,
                               &paced_at, &margin);
    }
    CHECK(held == 2);
    CHECK(mb_win_held_shown_step(fake, &held, 0, 410.0, &retry_at, &paced_at, &margin, reshow_counting_cloak) == 1);
    CHECK(held == 0 && reshow_uncloak_calls == 6);
    // hidden again refused, owed: a window beside the first is left owed (held 2) for the rounds below
    held = 1;
    CHECK(mb_win_rehide_release(fake, 0, 0, &held, &retries, reshow_failing_cloak) == 0 && held == 2);
    // a window beside the first: uncloaked and let go of; keep_cloaked let go of without it; refused kept and retried
    paced_at = -1.0;
    margin = 3.0;
    reshow_uncloak_calls = 0;
    CHECK(mb_win_held_shown_step(fake, &held, 0, 500.0, &retry_at, &paced_at, &margin, reshow_failing_cloak) == 0);
    CHECK(held == 2 && reshow_uncloak_calls == 1 && paced_at == 500.0 + MB_WIN_RETRY_BACKOFF_MS && margin == 0.0);
    CHECK(retry_at == 500.0 + MB_WIN_RETRY_BACKOFF_MS);
    // (not due: DWM not asked, the retry kept)
    CHECK(mb_win_held_shown_step(fake, &held, 0, 600.0, &retry_at, &paced_at, &margin, reshow_failing_cloak) == 0);
    CHECK(held == 2 && reshow_uncloak_calls == 1 && retry_at == 750.0);
    paced_at = 800.0;  // (an earlier pace kept)
    CHECK(mb_win_held_shown_step(fake, &held, 0, 750.0, &retry_at, &paced_at, &margin, reshow_failing_cloak) == 0);
    CHECK(held == 2 && reshow_uncloak_calls == 2 && paced_at == 800.0 && retry_at == 1000.0);
    CHECK(mb_win_held_shown_step(fake, &held, 0, 860.0, &retry_at, &paced_at, &margin, reshow_counting_cloak) == 0);
    CHECK(held == 2 && reshow_uncloak_calls == 2);
    CHECK(mb_win_held_shown_step(fake, &held, 0, 1000.0, &retry_at, &paced_at, &margin, reshow_counting_cloak) == 1);
    CHECK(held == 0 && reshow_uncloak_calls == 3 && retry_at < 0.0);
    CHECK(mb_win_held_shown_step(fake, &held, 0, 1000.0, &retry_at, &paced_at, &margin, reshow_counting_cloak) == 0);
    held = 2;
    retry_at = 2000.0;  // (keep_cloaked lets it go whatever is due)
    CHECK(mb_win_held_shown_step(fake, &held, 1, 900.0, &retry_at, &paced_at, &margin, reshow_counting_cloak) == 0);
    CHECK(held == 0 && reshow_uncloak_calls == 3 && retry_at < 0.0);
    // An earlier pace kept as a refused uncloak sets its retry, then taken (the loop clears it) before the retry is
    // due: a round meanwhile asks DWM nothing and sets the pace back to the retry, so an idle loop still wakes for it.
    {
      int h1 = 2, h0 = 2, rev0 = 0;
      double r1 = -1.0, p1 = 120.0, m1 = 2.0, r0 = -1.0, p0 = 120.0, m0 = 2.0;
      reshow_uncloak_calls = 0;
      CHECK(mb_win_held_shown_step(fake, &h1, 0, 100.0, &r1, &p1, &m1, reshow_failing_cloak) == 0);
      CHECK(mb_win0_reveal_step(fake, &h0, &rev0, 0, 0, 0, 0, 100.0, &r0, &p0, &m0, reshow_failing_cloak) == 0);
      CHECK(reshow_uncloak_calls == 2 && r1 == 350.0 && r0 == 350.0 && p1 == 120.0 && p0 == 120.0);
      p1 = p0 = -1.0;  // (the paced frame at 120 taken)
      CHECK(mb_win_held_shown_step(fake, &h1, 0, 120.0, &r1, &p1, &m1, reshow_failing_cloak) == 0);
      CHECK(mb_win0_reveal_step(fake, &h0, &rev0, 0, 0, 0, 0, 120.0, &r0, &p0, &m0, reshow_failing_cloak) == 0);
      CHECK(reshow_uncloak_calls == 2 && h1 == 2 && h0 == 2);
      CHECK(p1 == 350.0 && p0 == 350.0 && m1 == 0.0 && m0 == 0.0 && r1 == 350.0 && r0 == 350.0);
      // (a sooner pace left as it is)
      p1 = p0 = 200.0;
      CHECK(mb_win_held_shown_step(fake, &h1, 0, 130.0, &r1, &p1, &m1, reshow_failing_cloak) == 0);
      CHECK(mb_win0_reveal_step(fake, &h0, &rev0, 0, 0, 0, 0, 130.0, &r0, &p0, &m0, reshow_failing_cloak) == 0);
      CHECK(reshow_uncloak_calls == 2 && p1 == 200.0 && p0 == 200.0);
      // due: asked again
      CHECK(mb_win_held_shown_step(fake, &h1, 0, 350.0, &r1, &p1, &m1, reshow_counting_cloak) == 1);
      CHECK(mb_win0_reveal_step(fake, &h0, &rev0, 0, 0, 0, 0, 350.0, &r0, &p0, &m0, reshow_counting_cloak) == 1);
      CHECK(reshow_uncloak_calls == 4 && h1 == 0 && h0 == 0 && r1 < 0.0 && r0 < 0.0);
    }
    // the first window's single decision, on a cloak that always succeeds
    reshow_win0_scenarios(fake, reshow_counting_cloak, 0);
    // a frame whose buffer the app's own hide trimmed in it
    reshow_frame_trim_modes(fake, reshow_counting_cloak, 0);
  }

  // (b) real Win32 top-level windows (WS_EX_NOACTIVATE: never activated) and DWM's own cloak
  HWND top = CreateWindowExW(WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW, L"STATIC", L"reshow_top", WS_POPUP, 40, 40, 160,
                             120, NULL, NULL, NULL, NULL);
  HWND parent = CreateWindowExW(WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW, L"STATIC", L"reshow_parent", WS_POPUP, 220, 40,
                                160, 120, NULL, NULL, NULL, NULL);
  HWND child = parent ? CreateWindowExW(0, L"STATIC", L"reshow_child", WS_CHILD | WS_VISIBLE, 0, 0, 80, 60, parent,
                                        NULL, NULL, NULL)
                      : NULL;
  CHECK(top != NULL && parent != NULL && child != NULL);
  if (top && parent && child) {
    ShowWindow(top, SW_SHOWNOACTIVATE);
    ShowWindow(parent, SW_SHOWNOACTIVATE);
    CHECK(GetForegroundWindow() != top);
    // DWM's cloak on this machine. Where it takes the cloak, the whole path runs on it (and is read back where
    // DWMWA_CLOAKED reads it); where it refuses it, the production contract is asserted on it (no hold, shown as
    // before) and the rest of the flow runs on a cloak that succeeds without DWM.
    int dwm_set = 0, dwm = 0;
    {
      BOOL on = TRUE;
      dwm_set = SUCCEEDED(DwmSetWindowAttribute(top, DWMWA_CLOAK, &on, sizeof on));
      dwm = dwm_set && reshow_cloaked(top) == 1;
      on = FALSE;
      if (dwm_set) DwmSetWindowAttribute(top, DWMWA_CLOAK, &on, sizeof on);
      if (dwm) CHECK(reshow_cloaked(top) == 0);
    }
    printf("win_vbuf: reshow_after_trim: DWM cloak %s, read back %s\n", dwm_set ? "taken" : "refused",
           dwm ? "yes" : "no");
    mb_win_cloak_fn fn = dwm_set ? reshow_dwm_cloak : reshow_counting_cloak;
    ReshowSlot s = {top, 0, 0, 0, 0, 0, 0};
    if (!dwm_set) {
      // the real DWM refusing it: shown, never held
      reshow_cloak_calls = 0;
      reshow_hide(&s, reshow_dwm_cloak);
      CHECK(s.trimmed == 1);
      CHECK(reshow_show(&s, reshow_dwm_cloak) == 0 && reshow_cloak_calls == 1);
      CHECK(IsWindowVisible(top) && s.held == 0 && s.trimmed == 1);
      reshow_present(&s, 1);
      CHECK(s.held == 0 && s.trimmed == 0);
    }

    // Several rounds of hide (trimmed) -> show (held cloaked) -> present -> uncloaked.
    for (int round = 0; round < 3; round++) {
      reshow_cloak_calls = reshow_uncloak_calls = 0;
      reshow_hide(&s, fn);
      CHECK(!IsWindowVisible(top) && s.trimmed == 1 && s.held == 0);
      CHECK(reshow_show(&s, fn) == 1);
      CHECK(IsWindowVisible(top) && s.held == 1 && reshow_cloak_calls == 1);
      if (dwm) CHECK(reshow_cloaked(top) == 1);
      // shown again while visible: never cloaked twice
      CHECK(reshow_show(&s, fn) == 0 && reshow_cloak_calls == 1);
      // a failed submit keeps it cloaked and trimmed
      reshow_present(&s, 0);
      CHECK(s.held == 1 && s.trimmed == 1 && s.present_retries == 1);
      if (dwm) CHECK(reshow_cloaked(top) == 1);
      reshow_present(&s, 1);
      CHECK(s.held == 2 && s.trimmed == 0 && s.present_retries == 0);
      reshow_shown_now(&s, fn);
      CHECK(s.held == 0 && reshow_uncloak_calls == 1);
      if (dwm) CHECK(reshow_cloaked(top) == 0);
      // its frame back presented, untrimmed: shown again needs no hold
      CHECK(reshow_show(&s, fn) == 0 && reshow_cloak_calls == 1);
    }

    // Hidden again before its frame back is presented: let go of and uncloaked; a frame then reveals nothing, and
    // the next showing (still trimmed) is held afresh.
    reshow_cloak_calls = reshow_uncloak_calls = 0;
    reshow_hide(&s, fn);
    CHECK(reshow_show(&s, fn) == 1 && s.held == 1);
    reshow_hide(&s, fn);
    CHECK(!IsWindowVisible(top) && s.held == 0 && s.present_retries == 0 && reshow_uncloak_calls == 1);
    if (dwm) CHECK(reshow_cloaked(top) == 0);
    CHECK(mb_win_must_present(s.held, 0, 0, 0, 1) == 0);
    CHECK(reshow_show(&s, fn) == 1 && s.held == 1 && reshow_cloak_calls == 2);
    if (dwm) CHECK(reshow_cloaked(top) == 1);
    reshow_present(&s, 1);
    reshow_shown_now(&s, fn);
    CHECK(s.held == 0 && s.trimmed == 0);
    if (dwm) CHECK(reshow_cloaked(top) == 0);

    // A refused cloak: shown as before, never held (no frame waits on an uncloak that cannot come).
    reshow_cloak_calls = 0;
    reshow_hide(&s, fn);
    CHECK(reshow_show(&s, reshow_failing_cloak) == 0 && reshow_cloak_calls == 1);
    CHECK(IsWindowVisible(top) && s.held == 0 && s.trimmed == 1);
    if (dwm) CHECK(reshow_cloaked(top) == 0);
    reshow_present(&s, 1);
    CHECK(s.held == 0 && s.trimmed == 0);

    // keep_cloaked: held and revealed as any, its cloak never let go of, hidden or presented.
    s.keep_cloaked = 1;
    {
      BOOL on = TRUE;
      DwmSetWindowAttribute(top, DWMWA_CLOAK, &on, sizeof on);
    }
    reshow_uncloak_calls = 0;
    reshow_hide(&s, fn);
    CHECK(reshow_show(&s, fn) == 1 && s.held == 1);
    reshow_hide(&s, fn);
    CHECK(s.held == 0 && reshow_uncloak_calls == 0);
    if (dwm) CHECK(reshow_cloaked(top) == 1);
    CHECK(reshow_show(&s, fn) == 1);
    reshow_present(&s, 1);
    reshow_shown_now(&s, fn);
    CHECK(s.held == 0 && reshow_uncloak_calls == 0);
    if (dwm) CHECK(reshow_cloaked(top) == 1);
    s.keep_cloaked = 0;
    {
      BOOL off = FALSE;
      DwmSetWindowAttribute(top, DWMWA_CLOAK, &off, sizeof off);
    }

    // The first window's single uncloak decision on the real window (DWM's cloak, or the stub where it is refused).
    reshow_win0_scenarios(top, fn, dwm);
    reshow_frame_trim_modes(top, fn, dwm);

    // Embedded child: neither trimmed on hide nor cloaked as it is shown again.
    ReshowSlot e = {child, 1, 0, 0, 0, 0, 0};
    reshow_cloak_calls = 0;
    reshow_hide(&e, fn);
    CHECK(!IsWindowVisible(child) && e.trimmed == 0);
    e.trimmed = 1;  // (even marked: an embedded child is never held)
    CHECK(reshow_show(&e, fn) == 0 && e.held == 0 && reshow_cloak_calls == 0);
    CHECK(IsWindowVisible(child));

    // Closing: its own cloak kept as it is hidden, never held again.
    s.closing = 1;
    s.held = 1;
    reshow_uncloak_calls = 0;
    reshow_hide(&s, fn);
    CHECK(s.held == 1 && reshow_uncloak_calls == 0);
    s.held = 0;
    CHECK(reshow_show(&s, fn) == 0 && s.held == 0);
  }
  if (child) DestroyWindow(child);
  if (parent) DestroyWindow(parent);
  if (top) DestroyWindow(top);
  if (failed == f0) printf("win_vbuf: reshow_after_trim ok\n");
}

static int g_test_gpu_reset_count = 0;
static void test_gpu_reset_probe(void) { g_test_gpu_reset_count++; }

static void test_gpu_reset_notify(void) {
  int f0 = failed;
  auto reset_fresh = [&]() {
    win_device_teardown();
    gpu_reset_state = 0;
    mb_render_set_preferred_adapter_luid(0, 0);
    test_treat_adapter_as_hardware = 0;
    test_fail_pipeline_count = 0;
    test_fail_default_hardware_device = 0;
    test_fail_preferred_create_device = 0;
    test_force_default_luid_mismatch = 0;
    test_force_warm_luid_mismatch = 0;
    is_offscreen_mode = 0;
    initial_device_is_warp = 0;
    using_warp_fallback = 0;
    dev_lost_until_ms = 0;
    dev_lost_streak = 0;
    hw_rebuild_fails = 0;
  };

  // 1. Fresh process state + attach probe callback.
  g_test_gpu_reset_count = 0;
  mb_render_set_gpu_reset_cb(test_gpu_reset_probe);
  reset_fresh();

  // 2. Property (1): startup first device creation must not fire, even if an earlier adapter
  //    attempt fails pipeline creation and tears down inside the same mb_render_init call.
  CHECK(mb_render_init(NULL) == 1);
  CHECK(g_test_gpu_reset_count == 0);

  reset_fresh();
  test_fail_pipeline_count = 1;
  CHECK(mb_render_init(NULL) == 1);
  test_fail_pipeline_count = 0;
  CHECK(g_test_gpu_reset_count == 0);

  // 3. Properties (2) & (5): teardown + real failed rebuild (entering !rebuilt backoff) +
  //    backoff-window call must keep count == 0; eventual successful rebuild fires exactly once;
  //    calling win_device_rebuild() while device is already live does not fire again.
  win_device_teardown();
  CHECK(g_test_gpu_reset_count == 0);
  dev_lost_until_ms = 0;
  dev_lost_streak = 0;
  hw_rebuild_fails = 0;
  test_fail_pipeline_count = 4;
  CHECK(win_device_rebuild() == 0);
  CHECK(dev == NULL);
  CHECK(g_test_gpu_reset_count == 0);
  // Still inside backoff window -> returns 0 immediately, count stays 0.
  CHECK(win_device_rebuild() == 0);
  CHECK(g_test_gpu_reset_count == 0);
  test_fail_pipeline_count = 0;
  dev_lost_until_ms = 0;
  dev_lost_streak = 0;
  hw_rebuild_fails = 0;
  CHECK(win_device_rebuild() == 1);
  CHECK(g_test_gpu_reset_count == 1);
  CHECK(win_device_rebuild() == 1);
  CHECK(g_test_gpu_reset_count == 1);

  // 4. Property (3): real frame-time loss path (win_handle_device_lost) fires once more.
  win_handle_device_lost();
  CHECK(dev != NULL);
  CHECK(g_test_gpu_reset_count == 2);

  // 5. A rebuild that falls from the preferred adapter to the default one inside one call (a teardown between the
  //    two attempts) tells once. As test_preferred_adapter_luid's 4d: a runner without a GPU has software adapters only.
  {
    LUID luid0 = {0, 0};
    bool have_luid0 = false;
    IDXGIFactory1 *factory = NULL;
    if (SUCCEEDED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), (void **)&factory)) && factory) {
      IDXGIAdapter1 *cand = NULL;
      if (SUCCEEDED(factory->EnumAdapters1(0, &cand)) && cand) {
        DXGI_ADAPTER_DESC1 desc = {};
        if (SUCCEEDED(cand->GetDesc1(&desc))) {
          luid0 = desc.AdapterLuid;
          have_luid0 = true;
        }
        cand->Release();
      }
      factory->Release();
    }
    CHECK(have_luid0);
    if (have_luid0) {
      test_treat_adapter_as_hardware = 1;
      mb_render_set_preferred_adapter_luid(luid0.LowPart, luid0.HighPart);
      win_device_teardown();
      CHECK(g_test_gpu_reset_count == 2);
      dev_lost_until_ms = 0;
      dev_lost_streak = 0;
      hw_rebuild_fails = 0;
      initial_device_is_warp = 0;
      using_warp_fallback = 0;
      is_offscreen_mode = 0;
      test_fail_pipeline_count = 1;
      test_force_default_luid_mismatch = 1;
      CHECK(win_device_rebuild() == 1);
      CHECK(test_fail_pipeline_count == 0);  // (the preferred attempt is the one that failed)
      test_force_default_luid_mismatch = 0;
      test_fail_pipeline_count = 0;
      test_treat_adapter_as_hardware = 0;
      CHECK(g_test_gpu_reset_count == 3);
      mb_render_set_preferred_adapter_luid(0, 0);
    }
  }

  // 6. Property (4a): mb_render_init_offscreen replacing an already-live device fires once.
  CHECK(mb_render_init_offscreen(128.0, 128.0, 1.0) == 1);
  CHECK(g_test_gpu_reset_count == 4);

  // 7. Property (4b, F1): discarding an unused warm-start device on first offscreen init must NOT fire.
  reset_fresh();
  warm_made = false;
  warm_thread = CreateThread(NULL, 0, warm_make, NULL, 0, NULL);
  CHECK(warm_thread != NULL);
  CHECK(warm_thread && WaitForSingleObject(warm_thread, 5000) == WAIT_OBJECT_0);
  int before_warm = g_test_gpu_reset_count;
  CHECK(mb_render_init_offscreen(128.0, 128.0, 1.0) == 1);
  CHECK(g_test_gpu_reset_count == before_warm);

  // 8. Cleanup.
  mb_render_set_gpu_reset_cb(NULL);
  test_treat_adapter_as_hardware = 0;
  test_fail_pipeline_count = 0;
  test_fail_default_hardware_device = 0;
  test_fail_preferred_create_device = 0;
  test_force_default_luid_mismatch = 0;
  test_force_warm_luid_mismatch = 0;
  mb_render_set_preferred_adapter_luid(0, 0);
  if (failed == f0) printf("win_vbuf: gpu_reset_notify ok\n");
}

static void test_kinds_stop_cancel_and_recover(void) {
  int f0 = failed;
  win_device_teardown();

  // Rapid init -> immediate teardown cancels background kind-shader compilation cleanly with zero leaks.
  for (int round = 0; round < 3; round++) {
    CHECK(mb_render_init(NULL) == 1);
    win_device_teardown();
    CHECK(d3d_core.kinds_thread == NULL);
    CHECK(InterlockedCompareExchange(&d3d_core.kinds_stop, 0, 0) == 0);
    CHECK(InterlockedCompareExchange(&d3d_core.kinds_ready, 0, 0) == 0);
    for (int k = 0; k < MB_KINDS; k++) {
      CHECK(d3d_core.kps[k] == NULL);
    }
  }

  // Subsequent init runs background kind-shader compilation to completion and publishes specialized shaders.
  CHECK(mb_render_init(NULL) == 1);
  if (d3d_core.kinds_thread) {
    CHECK(WaitForSingleObject(d3d_core.kinds_thread, INFINITE) == WAIT_OBJECT_0);
  }
  CHECK(InterlockedCompareExchange(&d3d_core.kinds_stop, 0, 0) == 0);
  CHECK(InterlockedCompareExchange(&d3d_core.kinds_ready, 0, 0) == 1);
  CHECK(InterlockedCompareExchangePointer((PVOID *)&d3d_core.kps[6], NULL, NULL) != NULL);
  CHECK(InterlockedCompareExchangePointer((PVOID *)&d3d_core.kps[MB_KIND_LIQUID_SINGLE], NULL, NULL) != NULL);
  win_device_teardown();
  CHECK(d3d_core.kinds_thread == NULL);
  CHECK(InterlockedCompareExchange(&d3d_core.kinds_stop, 0, 0) == 0);
  CHECK(InterlockedCompareExchange(&d3d_core.kinds_ready, 0, 0) == 0);
  for (int k = 0; k < MB_KINDS; k++) {
    CHECK(d3d_core.kps[k] == NULL);
  }

  if (failed == f0) printf("win_vbuf: kinds_stop cancel and recover ok\n");
}

static DWORD run_self_child(const wchar_t *exe, const wchar_t *arg) {
  wchar_t cmd[MAX_PATH * 2 + 64];
  _snwprintf(cmd, sizeof cmd / sizeof cmd[0], L"\"%ls\" %ls", exe, arg);
  cmd[(sizeof cmd / sizeof cmd[0]) - 1] = 0;
  STARTUPINFOW si = {};
  si.cb = sizeof si;
  PROCESS_INFORMATION pi = {};
  const ULONGLONG t0 = GetTickCount64();
  if (!CreateProcessW(exe, cmd, NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi)) {
    const DWORD error = GetLastError();
    fprintf(stderr, "CreateProcessW arg=%ls wait=n/a rc=n/a error=%lu elapsed_ms=%llu\n",
            arg, error, GetTickCount64() - t0);
    return 0xFFFFFFFFu;
  }
  const DWORD w = WaitForSingleObject(pi.hProcess, 90000);
  DWORD error = 0;
  DWORD code = 0;
  if (w == WAIT_OBJECT_0) {
    if (!GetExitCodeProcess(pi.hProcess, &code)) {
      error = GetLastError();
      code = 0xFFFFFFFFu;
    }
  } else {
    if (w == WAIT_FAILED) error = GetLastError();
    TerminateProcess(pi.hProcess, 124);
    code = 124;
  }
  if (code != 0) {
    fprintf(stderr, "child arg=%ls wait=%lu rc=%lu error=%lu elapsed_ms=%llu\n",
            arg, w, code, error, GetTickCount64() - t0);
  }
  CloseHandle(pi.hThread);
  CloseHandle(pi.hProcess);
  return code;
}

static int run_warm_embed_child(void) {
  int f0 = failed;
  SetEnvironmentVariableW(L"INVAR_NO_WARM", NULL);

  // 3b. mb_render_warm_embed_sync() honors INVAR_NO_WARM=1, runs on the caller's worker thread,
  // joins kinds_thread before returning, freezes startup setters, keeps GPU3D unclaimed until init,
  // and releases all unconsumed state cleanly via mb_render_warm_embed_discard().
  SetEnvironmentVariableW(L"INVAR_NO_WARM", L"1");
  CHECK(mb_render_warm_embed_sync() == 0);
  CHECK(warm_thread == NULL);
  CHECK(!warm_made);
  CHECK(dev == NULL);
  CHECK(mb_render_warm_embed_status() == WARM_IDLE);
  SetEnvironmentVariableW(L"INVAR_NO_WARM", NULL);

  {
    struct EmbedWarmCtx {
      int rc;
    } wctx = {-1};
    auto worker = [](LPVOID arg) -> DWORD {
      EmbedWarmCtx *c = (EmbedWarmCtx *)arg;
      c->rc = mb_render_warm_embed_sync();
      return 0;
    };
    HANDLE th = CreateThread(NULL, 0, worker, &wctx, 0, NULL);
    CHECK(th != NULL);
    if (th) {
      WaitForSingleObject(th, INFINITE);
      CloseHandle(th);
    }
    CHECK(wctx.rc == 1);
    CHECK(warm_thread == NULL);
    CHECK(d3d_core.kinds_thread == NULL);
    CHECK(warm_made);
    CHECK(dev != NULL);
    CHECK(ctx != NULL);
    CHECK(mb_render_warm_embed_status() == WARM_READY);
    CHECK(!warm_is_claimed());
    // Unpublished warm-up device must never leak to borrowed or worker device getters before init publishes it.
    {
      uint64_t g_pre = 0;
      void *c_pre = (void *)1;
      CHECK(mb_render_device() == NULL);
      CHECK(mb_render_context() == NULL);
      CHECK(mb_render_device_acquire(&g_pre) == NULL);
      CHECK(mb_render_device_and_context_acquire(&c_pre, &g_pre) == NULL && c_pre == NULL);
    }
    int prev_atlas = mb_atlas_size;
    int prev_video = video_support;
    mb_render_set_atlas_size(prev_atlas == 4096 ? 1024 : 4096);
    mb_render_set_video_support(!prev_video);
    CHECK(mb_atlas_size == prev_atlas);
    CHECK(video_support == prev_video);
    CHECK(mb_render_warm_embed_sync() == 0);
    mb_render_warm_embed_discard();
    CHECK(d3d_core.kinds_thread == NULL);
    CHECK(!warm_made);
    CHECK(dev == NULL);
    CHECK(ctx == NULL);
    CHECK(mb_render_warm_embed_status() == WARM_SHUTDOWN);
    CHECK(mb_render_init(NULL) == 0);
    CHECK(dev == NULL);
    warm_test_reset();
  }

  // 3c. Deterministic blocking wait (WARM_RUNNING -> CV sleep in mb_render_warm_embed_wait() ->
  // WARM_READY) followed by real mb_render_init(NULL) adoption reusing the exact warmed device.
  // Parent run_self_child() enforces the overall child timeout so all worker handles are joined
  // unconditionally before stack contexts go out of scope.
  {
    test_warm_entered_event = CreateEventW(NULL, TRUE, FALSE, NULL);
    test_warm_pause_event = CreateEventW(NULL, TRUE, FALSE, NULL);
    test_warm_wait_entered_event = CreateEventW(NULL, TRUE, FALSE, NULL);
    CHECK(test_warm_entered_event != NULL && test_warm_pause_event != NULL &&
          test_warm_wait_entered_event != NULL);
    struct ConcurrentWarmCtx {
      int rc;
    } cctx = {-1};
    struct WaiterCtx {
      int status;
    } waiter_ctx = {-1};
    auto worker = [](LPVOID arg) -> DWORD {
      ConcurrentWarmCtx *c = (ConcurrentWarmCtx *)arg;
      c->rc = mb_render_warm_embed_sync();
      return 0;
    };
    auto waiter = [](LPVOID arg) -> DWORD {
      WaiterCtx *c = (WaiterCtx *)arg;
      c->status = mb_render_warm_embed_wait();
      return 0;
    };
    HANDLE wth = CreateThread(NULL, 0, worker, &cctx, 0, NULL);
    CHECK(wth != NULL);
    if (test_warm_entered_event) WaitForSingleObject(test_warm_entered_event, INFINITE);
    CHECK(mb_render_warm_embed_status() == WARM_RUNNING);
    CHECK(!warm_is_claimed());
    HANDLE wait_th = CreateThread(NULL, 0, waiter, &waiter_ctx, 0, NULL);
    CHECK(wait_th != NULL);
    // Confirm the waiter actually entered the warm_cv wait loop while paused in WARM_RUNNING.
    if (test_warm_wait_entered_event) WaitForSingleObject(test_warm_wait_entered_event, INFINITE);
    CHECK(wait_th && WaitForSingleObject(wait_th, 0) == WAIT_TIMEOUT);
    if (test_warm_pause_event) SetEvent(test_warm_pause_event);
    if (wait_th) {
      WaitForSingleObject(wait_th, INFINITE);
      CloseHandle(wait_th);
    }
    if (wth) {
      WaitForSingleObject(wth, INFINITE);
      CloseHandle(wth);
    }
    if (test_warm_entered_event) { CloseHandle(test_warm_entered_event); test_warm_entered_event = NULL; }
    if (test_warm_pause_event) { CloseHandle(test_warm_pause_event); test_warm_pause_event = NULL; }
    if (test_warm_wait_entered_event) { CloseHandle(test_warm_wait_entered_event); test_warm_wait_entered_event = NULL; }
    CHECK(cctx.rc == 1);
    CHECK(waiter_ctx.status == WARM_READY);
    CHECK(mb_render_warm_embed_status() == WARM_READY);
    CHECK(d3d_core.kinds_thread == NULL);
    ID3D11Device *warmed_dev = dev;
    CHECK(warmed_dev != NULL);
    uint64_t g_before_pub = 0;
    CHECK(mb_render_device() == NULL);
    CHECK(mb_render_context() == NULL);
    CHECK(mb_render_device_acquire(&g_before_pub) == NULL);
    int img_rest0 = test_image_restored_calls;
    CHECK(mb_render_init(NULL) == 1);
    CHECK(dev == warmed_dev);
    CHECK(mb_render_device() == warmed_dev);
    CHECK(mb_render_context() == ctx);
    CHECK(mb_render_warm_embed_status() == WARM_CONSUMED);
    CHECK(warm_is_claimed());
    CHECK(test_image_restored_calls == img_rest0 + 1);
    {
      uint64_t g_post = 0;
      void *c_post = NULL;
      ID3D11Device *d_post = (ID3D11Device *)mb_render_device_acquire(&g_post);
      CHECK(d_post == warmed_dev && g_post > g_before_pub);
      if (d_post) d_post->Release();
      ID3D11Device *dc_post = (ID3D11Device *)mb_render_device_and_context_acquire(&c_post, &g_post);
      CHECK(dc_post == warmed_dev && c_post == (void *)ctx);
      if (c_post) ((ID3D11DeviceContext *)c_post)->Release();
      if (dc_post) dc_post->Release();
    }
    CHECK(mb_render_warm_embed_sync() == 0);
    mb_render_warm_embed_discard();
    CHECK(dev == warmed_dev);
    CHECK(mb_render_warm_embed_status() == WARM_CONSUMED);
    win_device_teardown();
    warm_test_reset();
    CHECK(dev == NULL && ctx == NULL);
  }

  // 3d. Cancel while WARM_RUNNING + concurrent double mb_render_warm_embed_discard().
  {
    test_warm_entered_event = CreateEventW(NULL, TRUE, FALSE, NULL);
    test_warm_pause_event = CreateEventW(NULL, TRUE, FALSE, NULL);
    CHECK(test_warm_entered_event != NULL && test_warm_pause_event != NULL);
    struct CancelCtx {
      int rc;
    } cctx = {-1};
    auto worker = [](LPVOID arg) -> DWORD {
      CancelCtx *c = (CancelCtx *)arg;
      c->rc = mb_render_warm_embed_sync();
      return 0;
    };
    auto discarder = [](LPVOID) -> DWORD {
      mb_render_warm_embed_discard();
      return 0;
    };
    HANDLE wth = CreateThread(NULL, 0, worker, &cctx, 0, NULL);
    CHECK(wth != NULL);
    if (test_warm_entered_event) WaitForSingleObject(test_warm_entered_event, INFINITE);
    HANDLE d1 = CreateThread(NULL, 0, discarder, NULL, 0, NULL);
    HANDLE d2 = CreateThread(NULL, 0, discarder, NULL, 0, NULL);
    CHECK(d1 != NULL && d2 != NULL);
    // Wait until a discarder has set warm_exiting before unpausing the worker so cancellation is deterministic.
    while (InterlockedCompareExchange(&warm_exiting, 0, 0) == 0) Sleep(1);
    if (test_warm_pause_event) SetEvent(test_warm_pause_event);
    if (d1) { WaitForSingleObject(d1, INFINITE); CloseHandle(d1); }
    if (d2) { WaitForSingleObject(d2, INFINITE); CloseHandle(d2); }
    if (wth) { WaitForSingleObject(wth, INFINITE); CloseHandle(wth); }
    if (test_warm_entered_event) { CloseHandle(test_warm_entered_event); test_warm_entered_event = NULL; }
    if (test_warm_pause_event) { CloseHandle(test_warm_pause_event); test_warm_pause_event = NULL; }
    CHECK(cctx.rc == 0);
    CHECK(mb_render_warm_embed_status() == WARM_SHUTDOWN);
    CHECK(!warm_made && dev == NULL && ctx == NULL && d3d_core.kinds_thread == NULL);
    CHECK(mb_render_init_offscreen(64.0, 64.0, 1.0) == 0);
    CHECK(dev == NULL);
    warm_test_reset();
  }

  // 3e. Pipeline failure rolls back cleanly to WARM_FAILED (never WARM_CONSUMED); cold init recovers.
  {
    test_fail_warm_pipeline = 1;
    CHECK(mb_render_warm_embed_sync() == 0);
    test_fail_warm_pipeline = 0;
    CHECK(mb_render_warm_embed_status() == WARM_FAILED);
    CHECK(!warm_is_claimed());
    CHECK(!warm_made && dev == NULL && ctx == NULL && d3d_core.kinds_thread == NULL);
    CHECK(mb_render_init(NULL) == 1);
    CHECK(dev != NULL);
    CHECK(mb_render_warm_embed_status() == WARM_CONSUMED);
    win_device_teardown();
    warm_test_reset();
  }

  // 3f. Offscreen init after warm-up discards the warmed device, builds a fresh WARP device,
  // bumps generation on publish, and notifies image cache restore.
  {
    CHECK(mb_render_warm_embed_sync() == 1);
    uint64_t gen0 = mb_render_device_gen();
    int img_rest0 = test_image_restored_calls;
    CHECK(dev != NULL);
    CHECK(mb_render_init_offscreen(64.0, 64.0, 1.0) == 1);
    CHECK(dev != NULL && mb_render_device_gen() > gen0);
    CHECK(test_image_restored_calls == img_rest0 + 1);
    CHECK(mb_render_warm_embed_status() == WARM_CONSUMED);
    win_device_teardown();
    warm_test_reset();
  }

  // 3g. Calling warm_taken() first (cold path) transitions WARM_IDLE -> WARM_CONSUMED so a later
  // mb_render_warm_embed_sync() refuses to race cold mb_render_init() even while dev == NULL.
  {
    bool exited = true;
    CHECK(!warm_taken(&exited) && !exited);
  }
  CHECK(mb_render_warm_embed_status() == WARM_CONSUMED);
  CHECK(mb_render_warm_embed_sync() == 0);
  CHECK(dev == NULL);
  warm_test_reset();

  return failed == f0 ? 0 : 4;
}

static void test_warm_start_explicit_and_exit_teardown(void) {
  int f0 = failed;

  // Preserve the caller's INVAR_NO_WARM env var (CI sets INVAR_NO_WARM=1).
  wchar_t saved_no_warm[64] = {};
  DWORD saved_no_warm_len = GetEnvironmentVariableW(L"INVAR_NO_WARM", saved_no_warm, 64);
  bool had_no_warm = (saved_no_warm_len > 0 && saved_no_warm_len < 64);

  // 1. Pre-main .CRT$XCU must never spawn warm_thread automatically.
  CHECK(warm_thread == NULL);
  CHECK(!warm_made);
  CHECK(dev == NULL);
  CHECK(d3d_core.kinds_thread == NULL);
  CHECK(mb_render_warm_embed_status() == WARM_IDLE);
  CHECK(!warm_is_claimed());

  // 2. mb_render_warm_start() honors INVAR_NO_WARM=1.
  SetEnvironmentVariableW(L"INVAR_NO_WARM", L"1");
  mb_render_warm_start();
  CHECK(warm_thread == NULL);
  CHECK(mb_render_warm_embed_status() == WARM_IDLE);
  SetEnvironmentVariableW(L"INVAR_NO_WARM", NULL);

  // 3. Explicit mb_render_warm_start() spawns warm_thread and warm_shutdown() cleanly joins both
  // warm_thread and any spawned kinds_thread and releases unused device state.
  mb_render_warm_start();
  CHECK(warm_thread != NULL);
  warm_test_reset();
  CHECK(warm_thread == NULL);
  CHECK(d3d_core.kinds_thread == NULL);
  CHECK(!warm_made);
  CHECK(dev == NULL);
  CHECK(ctx == NULL);
  CHECK(mb_render_warm_embed_status() == WARM_IDLE);

  // 4. Child process tests (isolated so real mb_render_init(NULL) does not pollute parent WARP state):
  //    a) Short-lived CLI exit without mb_render_warm_start() never spawns warm_thread and exits 0.
  //    b) Process that calls mb_render_warm_start() and exits without mb_render_init() tears down
  //       cleanly via ~WarmExitGuard() before LdrShutdownProcess and exits 0.
  //    c) Full embed prewarm / blocking CV wait / discard / concurrent cancel / offscreen / failure suite.
  wchar_t exe[MAX_PATH * 2];
  DWORD n = GetModuleFileNameW(NULL, exe, (DWORD)(sizeof exe / sizeof exe[0]));
  CHECK(n > 0 && n < (DWORD)(sizeof exe / sizeof exe[0]));
  if (n > 0 && n < (DWORD)(sizeof exe / sizeof exe[0])) {
    CHECK(run_self_child(exe, L"--warm-cli-exit-child") == 0);
    CHECK(run_self_child(exe, L"--warm-started-exit-child") == 0);
    CHECK(run_self_child(exe, L"--warm-embed-child") == 0);
  }

  SetEnvironmentVariableW(L"INVAR_NO_WARM", had_no_warm ? saved_no_warm : NULL);

  if (failed == f0) printf("win_vbuf: warm_start_explicit_and_exit_teardown ok\n");
}

int main(int argc, char **argv) {
  if (argc >= 2 && strcmp(argv[1], "--warm-cli-exit-child") == 0) {
    if (warm_thread != NULL || warm_made || dev != NULL || d3d_core.kinds_thread != NULL) return 2;
    return 0;
  }
  if (argc >= 2 && strcmp(argv[1], "--warm-started-exit-child") == 0) {
    SetEnvironmentVariableW(L"INVAR_NO_WARM", NULL);
    mb_render_warm_start();
    if (warm_thread == NULL) return 3;
    return 0;
  }
  if (argc >= 2 && strcmp(argv[1], "--warm-embed-child") == 0) {
    return run_warm_embed_child();
  }
  test_warm_start_explicit_and_exit_teardown();
  CHECK(mb_host_frames_dropped() == 0);
  test_pack_rs_ors();
  test_present_stats_logic();
  test_frame_late_logic();
  if (!mb_render_init_offscreen(128.0, 128.0, 1.0)) {
    fprintf(stderr, "FAIL: win_vbuf_test offscreen initialization failed\n");
    return 1;
  }
  CHECK(dev != NULL && ctx != NULL && rtv != NULL);
  if (!dev || !ctx || !rtv) return 1;

  {
    D3D11_TEXTURE2D_DESC info = {};
    atlas->GetDesc(&info);
    const int initial = mb_atlas_size < 1024 ? mb_atlas_size : 1024;
    CHECK(info.Width == (UINT)initial && info.Height == info.Width && info.ArraySize == 1);
    CHECK(mb_host_atlas_initial_size(0) == initial);
    uint8_t ink[4] = {12, 34, 56, 255}, pixel[4] = {};
    uint64_t seq = g_atlas_overwrite_seq;
    CHECK(mb_atlas_upload(initial - 1, initial - 1, 1, 1, ink));
    CHECK(atlas_side == initial);
    for (int side = initial; side < mb_atlas_size; side *= 2) {
      CHECK(mb_atlas_upload(0, side, 1, 1, ink));
      atlas->GetDesc(&info);
      CHECK(info.Width == (UINT)(side * 2) && info.Height == info.Width);
      CHECK(atlas_texel(0, initial - 1, initial - 1, pixel) && !memcmp(ink, pixel, 4));
      CHECK(g_atlas_overwrite_seq == seq && mb_host_atlas_initial_size(0) == initial);
    }
    atlas_flush();
  }

  static float inst[128 * MB_INST];
  static float finst[128 * MB_INST];
  fill_rect_instances(inst, 128);
  for (int i = 0; i < 128 * MB_INST; i++) finst[i] = (float)inst[i];

  // 1. Normal frame succeeds and allocates vbuf.
  CHECK(submit(inst, 16, 1.0, 1.0, 1.0) == 1);
  CHECK(vbuf != NULL && vbuf_cap >= 17u * MB_INST * sizeof(float));

  // 2. Overflow count (> UINT_MAX bytes) fails cleanly without crashing.
  uint8_t px[16 * 16 * 4];
  test_out_bytes_len = sizeof(px);
  CHECK(submit(inst, 20000000, 1.0, 1.0, 1.0) == 0);
  CHECK(fill_vbuf(finst, 20000000) == 0);
  CHECK(mb_render_pixels_of(inst, 20000000, 1.0, 1.0, 1.0, 1.0, 16, 16, px) == 0);

  // 3. When 2x CreateBuffer fails with E_OUTOFMEMORY, ensure_vbuf falls back to exact `room` and succeeds.
  fail_create_buffer_count = 1;
  CHECK(submit(inst, 64, 1.0, 1.0, 1.0) == 1);
  CHECK(fail_create_buffer_count == 0);
  CHECK(vbuf != NULL && vbuf_cap == 65u * MB_INST * sizeof(float));

  // 4. When both 2x and exact-size CreateBuffer fail, submit() returns 0 with vbuf cleared (no Map(NULL) crash).
  fail_create_buffer_count = 2;
  CHECK(submit(inst, 128, 1.0, 1.0, 1.0) == 0);
  CHECK(fail_create_buffer_count == 0);
  CHECK(vbuf == NULL && vbuf_cap == 0);

  // 5. Same for fill_vbuf() when CreateBuffer fails.
  fail_create_buffer_count = 2;
  CHECK(fill_vbuf(finst, 128) == 0);
  CHECK(fail_create_buffer_count == 0);
  CHECK(vbuf == NULL && vbuf_cap == 0);

  // 6. Next normal frame and offscreen pixel read recover cleanly after the failure.
  CHECK(submit(inst, 16, 1.0, 1.0, 1.0) == 1);
  CHECK(vbuf != NULL && vbuf_cap >= 17u * MB_INST * sizeof(float));
  CHECK(mb_render_pixels_of(inst, 16, 1.0, 1.0, 1.0, 1.0, 16, 16, px) == 1);

  // Helper to read a single BGRA pixel from `off_target`.
  auto read_off_bgra = [](int x, int y, uint8_t out[4]) -> int {
    D3D11_TEXTURE2D_DESC td = {};
    off_target->GetDesc(&td);
    td.Usage = D3D11_USAGE_STAGING;
    td.BindFlags = 0;
    td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ID3D11Texture2D *st = NULL;
    if (FAILED(dev->CreateTexture2D(&td, NULL, &st)) || !st) return 0;
    ctx->CopyResource(st, off_target);
    D3D11_MAPPED_SUBRESOURCE m;
    int ok = 0;
    if (SUCCEEDED(ctx->Map(st, 0, D3D11_MAP_READ, 0, &m))) {
      const uint8_t *p = (const uint8_t *)m.pData + (size_t)y * m.RowPitch + (size_t)x * 4;
      memcpy(out, p, 4);
      ctx->Unmap(st, 0);
      ok = 1;
    }
    st->Release();
    return ok;
  };

  // 7. Multi-window vertex-buffer isolation: window 1's submit() must not clobber window 0's vbuf or ground slot
  //    used by subsequent partial redraws (mb_render_adaptive_step).
  static float win0_inst[32 * MB_INST];
  memset(win0_inst, 0, sizeof win0_inst);
  for (int i = 0; i < 32; i++) {
    float *p = win0_inst + (size_t)i * MB_INST;
    p[16] = -1e9; p[17] = -1e9; p[18] = 1e9; p[19] = 1e9;
  }
  {
    // Place a bright green quad at slot 24 (well past window 1's instance count).
    float *g = win0_inst + (size_t)24 * MB_INST;
    g[0] = 20.0; g[1] = 20.0; g[2] = 40.0; g[3] = 40.0;
    g[8] = 0.0; g[9] = 1.0; g[10] = 0.0; g[11] = 1.0;
  }
  mb_render_use(0);
  CHECK(submit(win0_inst, 32, 1.0, 0.0, 0.0) == 1);
  ID3D11Buffer *win0_vb = render_wins[0].win_vbuf;
  CHECK(win0_vb != NULL);

  // Set up an offscreen render target on window 1 and submit a small 2-instance blue frame.
  D3D11_TEXTURE2D_DESC td1 = {};
  td1.Width = 128; td1.Height = 128; td1.MipLevels = td1.ArraySize = 1;
  td1.Format = DXGI_FORMAT_B8G8R8A8_UNORM; td1.SampleDesc.Count = 1;
  td1.Usage = D3D11_USAGE_DEFAULT; td1.BindFlags = D3D11_BIND_RENDER_TARGET;
  ID3D11Texture2D *win1_tex = NULL;
  ID3D11RenderTargetView *win1_rtv = NULL;
  CHECK(SUCCEEDED(dev->CreateTexture2D(&td1, NULL, &win1_tex)) && win1_tex != NULL);
  CHECK(SUCCEEDED(dev->CreateRenderTargetView(win1_tex, NULL, &win1_rtv)) && win1_rtv != NULL);
  mb_render_use(1);
  render_win_fresh(rw);
  rtv = win1_rtv;
  fb_w = 128; fb_h = 128; vw = 128.0; vh = 128.0; vscale = 1.0;
  static float win1_inst[2 * MB_INST];
  memset(win1_inst, 0, sizeof win1_inst);
  for (int i = 0; i < 2; i++) {
    float *p = win1_inst + (size_t)i * MB_INST;
    p[0] = 0.0; p[1] = 0.0; p[2] = 128.0; p[3] = 128.0;
    p[8] = 0.0; p[9] = 0.0; p[10] = 1.0; p[11] = 1.0;
    p[16] = -1e9; p[17] = -1e9; p[18] = 1e9; p[19] = 1e9;
  }
  CHECK(submit(win1_inst, 2, 0.0, 0.0, 0.0) == 1);
  CHECK(render_wins[1].win_vbuf != NULL && render_wins[1].win_vbuf != win0_vb);
  CHECK(render_wins[0].win_vbuf == win0_vb);

  // Switch back to window 0, overwrite off_target with blue, then run partial encode() without re-uploading vbuf.
  mb_render_use(0);
  const float blue_clear[4] = {0.0f, 0.0f, 1.0f, 1.0f};
  ctx->ClearRenderTargetView(rtv, blue_clear);
  const D3D11_RECT part = {10, 10, 70, 70};
  encode(rtv, fb_w, fb_h, last_count, last_bg, last_inst, &part);
  uint8_t px_ground[4] = {}, px_green[4] = {}, px_outside[4] = {};
  CHECK(read_off_bgra(12, 12, px_ground) == 1);
  CHECK(read_off_bgra(40, 40, px_green) == 1);
  CHECK(read_off_bgra(2, 2, px_outside) == 1);
  CHECK(px_ground[2] > 250 && px_ground[1] < 5 && px_ground[0] < 5);
  CHECK(px_green[1] > 250 && px_green[2] < 5 && px_green[0] < 5);
  CHECK(px_outside[0] > 250 && px_outside[1] < 5 && px_outside[2] < 5);

  // 8. mb_render_pixels_of() must restore both last_inst and the partial-redraw ground slot in vbuf.
  CHECK(mb_render_pixels_of(win1_inst, 2, 0.0, 0.0, 1.0, 1.0, 16, 16, px) == 1);
  ctx->ClearRenderTargetView(rtv, blue_clear);
  encode(rtv, fb_w, fb_h, last_count, last_bg, last_inst, &part);
  CHECK(read_off_bgra(12, 12, px_ground) == 1);
  CHECK(read_off_bgra(40, 40, px_green) == 1);
  CHECK(px_ground[2] > 250 && px_ground[1] < 5 && px_ground[0] < 5);
  CHECK(px_green[1] > 250 && px_green[2] < 5 && px_green[0] < 5);

  // 8b. On a transparent window (mb_render_set_clear) the restored ground slot stays clear, as submit() writes it.
  auto ground_alpha = [](int32_t slot) -> float {
    D3D11_BUFFER_DESC bd = {};
    vbuf->GetDesc(&bd);
    bd.Usage = D3D11_USAGE_STAGING;
    bd.BindFlags = 0;
    bd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ID3D11Buffer *st = NULL;
    float a = -1.0f;
    if (FAILED(dev->CreateBuffer(&bd, NULL, &st)) || !st) return a;
    ctx->CopyResource(st, vbuf);
    D3D11_MAPPED_SUBRESOURCE m;
    if (SUCCEEDED(ctx->Map(st, 0, D3D11_MAP_READ, 0, &m))) {
      a = ((const float *)m.pData)[(size_t)slot * MB_INST + 11];
      ctx->Unmap(st, 0);
    }
    st->Release();
    return a;
  };
  CHECK(ground_alpha(last_count) == 1.0f);
  mb_render_set_clear(0, 1);
  CHECK(fill_vbuf(last_inst, last_count, last_bg) == 1);
  CHECK(ground_alpha(last_count) == 0.0f);
  mb_render_set_clear(0, 0);
  CHECK(fill_vbuf(last_inst, last_count, last_bg) == 1);
  CHECK(ground_alpha(last_count) == 1.0f);

  // Closing window 1 releases its vbuf without affecting window 0.
  mb_render_forget(1);
  if (win1_tex) win1_tex->Release();
  CHECK(render_wins[1].win_vbuf == NULL && render_wins[1].win_vbuf_cap == 0);
  CHECK(render_wins[0].win_vbuf == win0_vb);

  // 9. Multi-window glass_idle_tick: another window drawing without glass must not free shared glass levels
  //    while window 0 still has glass on screen; once no open window has glass, idle eviction still frees them.
  CHECK(ensure_levels(win_passes(), 16, 16, 16, 16) == 1 && d3d_passes.lv_w >= 16);
  render_wins[0].has_glass = 1;
  d3d_passes.glass_idle_frames = 0;
  for (int i = 0; i < MB_GLASS_IDLE + 10; i++) {
    d3d_passes.glass_drawn = 0;
    glass_idle_tick();
  }
  CHECK(d3d_passes.lv_w >= 16);
  render_wins[0].has_glass = 0;
  for (int i = 0; i < MB_GLASS_IDLE; i++) {
    d3d_passes.glass_drawn = 0;
    glass_idle_tick();
  }
  CHECK(d3d_passes.lv_w == 0);

  if (failed) return 1;

  // Lightweight mock IDXGISwapChain1 to exercise flip+DComp same_as_shown, Present/Present1, occlusion, and glass.
  struct FakeSwapChain1 : public IDXGISwapChain1 {
    ULONG refs = 1;
    HRESULT next_hr = S_OK;
    HRESULT persist_hr = S_OK;
    int persist_count = 0;
    HRESULT resize_hr = S_OK;
    int present_full_calls = 0;
    int present1_calls = 0;
    UINT last_dirty_count = 0;
    UINT last_present_flags = 0;
    UINT last_sync_interval = 99;
    UINT present_count = 0;

    HRESULT consume_hr(void) {
      if (persist_count > 0) {
        persist_count--;
        return persist_hr;
      }
      HRESULT hr = next_hr;
      next_hr = S_OK;
      return hr;
    }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID, void **ppv) override {
      if (ppv) *ppv = NULL;
      return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef(void) override { return ++refs; }
    ULONG STDMETHODCALLTYPE Release(void) override { return refs > 0 ? --refs : 0; }
    HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID, UINT, const void *) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE SetPrivateDataInterface(REFGUID, const IUnknown *) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID, UINT *, void *) override { return E_FAIL; }
    HRESULT STDMETHODCALLTYPE GetParent(REFIID, void **ppv) override {
      if (ppv) *ppv = NULL;
      return E_NOINTERFACE;
    }
    HRESULT STDMETHODCALLTYPE GetDevice(REFIID, void **ppv) override {
      if (ppv) *ppv = NULL;
      return E_NOINTERFACE;
    }
    HRESULT STDMETHODCALLTYPE Present(UINT sync, UINT flags) override {
      present_full_calls++;
      last_sync_interval = sync;
      last_present_flags = flags;
      HRESULT hr = consume_hr();
      if (SUCCEEDED(hr) && hr != DXGI_STATUS_OCCLUDED) present_count++;
      return hr;
    }
    HRESULT STDMETHODCALLTYPE GetBuffer(UINT, REFIID, void **ppv) override {
      if (ppv) *ppv = NULL;
      return E_FAIL;
    }
    HRESULT STDMETHODCALLTYPE SetFullscreenState(BOOL, IDXGIOutput *) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE GetFullscreenState(BOOL *fs, IDXGIOutput **out) override {
      if (fs) *fs = FALSE;
      if (out) *out = NULL;
      return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetDesc(DXGI_SWAP_CHAIN_DESC *) override { return E_FAIL; }
    HRESULT STDMETHODCALLTYPE ResizeBuffers(UINT, UINT, UINT, DXGI_FORMAT, UINT) override {
      HRESULT hr = resize_hr;
      resize_hr = S_OK;
      return hr;
    }
    HRESULT STDMETHODCALLTYPE ResizeTarget(const DXGI_MODE_DESC *) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE GetContainingOutput(IDXGIOutput **out) override {
      if (out) *out = NULL;
      return E_FAIL;
    }
    HRESULT STDMETHODCALLTYPE GetFrameStatistics(DXGI_FRAME_STATISTICS *) override { return E_FAIL; }
    HRESULT STDMETHODCALLTYPE GetLastPresentCount(UINT *c) override {
      if (c) *c = present_count;
      return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetDesc1(DXGI_SWAP_CHAIN_DESC1 *) override { return E_FAIL; }
    HRESULT STDMETHODCALLTYPE GetFullscreenDesc(DXGI_SWAP_CHAIN_FULLSCREEN_DESC *) override { return E_FAIL; }
    HRESULT STDMETHODCALLTYPE GetHwnd(HWND *) override { return E_FAIL; }
    HRESULT STDMETHODCALLTYPE GetCoreWindow(REFIID, void **ppv) override {
      if (ppv) *ppv = NULL;
      return E_NOINTERFACE;
    }
    HRESULT STDMETHODCALLTYPE Present1(UINT sync, UINT flags, const DXGI_PRESENT_PARAMETERS *pp) override {
      present1_calls++;
      last_sync_interval = sync;
      last_dirty_count = pp ? pp->DirtyRectsCount : 0;
      last_present_flags = flags;
      HRESULT hr = consume_hr();
      if (SUCCEEDED(hr) && hr != DXGI_STATUS_OCCLUDED) present_count++;
      return hr;
    }
    BOOL STDMETHODCALLTYPE IsTemporaryMonoSupported(void) override { return FALSE; }
    HRESULT STDMETHODCALLTYPE GetRestrictToOutput(IDXGIOutput **out) override {
      if (out) *out = NULL;
      return E_FAIL;
    }
    HRESULT STDMETHODCALLTYPE SetBackgroundColor(const DXGI_RGBA *) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE GetBackgroundColor(DXGI_RGBA *) override { return E_FAIL; }
    HRESULT STDMETHODCALLTYPE SetRotation(DXGI_MODE_ROTATION) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE GetRotation(DXGI_MODE_ROTATION *) override { return E_FAIL; }
  };

  auto read_tex_bgra = [](ID3D11Texture2D *tex, int x, int y, uint8_t out[4]) -> int {
    D3D11_TEXTURE2D_DESC td = {};
    tex->GetDesc(&td);
    td.Usage = D3D11_USAGE_STAGING;
    td.BindFlags = 0;
    td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ID3D11Texture2D *st = NULL;
    if (FAILED(dev->CreateTexture2D(&td, NULL, &st)) || !st) return 0;
    ctx->CopyResource(st, tex);
    D3D11_MAPPED_SUBRESOURCE m;
    int ok = 0;
    if (SUCCEEDED(ctx->Map(st, 0, D3D11_MAP_READ, 0, &m))) {
      const uint8_t *p = (const uint8_t *)m.pData + (size_t)y * m.RowPitch + (size_t)x * 4;
      memcpy(out, p, 4);
      ctx->Unmap(st, 0);
      ok = 1;
    }
    st->Release();
    return ok;
  };

  auto read_uncached_ref_bgra = [](int x, int y, uint8_t out[4]) -> int {
    ID3D11Texture2D *st = redrawn(fb_w, fb_h);
    if (!st) return 0;
    D3D11_MAPPED_SUBRESOURCE m;
    int ok = 0;
    if (SUCCEEDED(ctx->Map(st, 0, D3D11_MAP_READ, 0, &m))) {
      const uint8_t *p = (const uint8_t *)m.pData + (size_t)y * m.RowPitch + (size_t)x * 4;
      memcpy(out, p, 4);
      ctx->Unmap(st, 0);
      ok = 1;
    }
    st->Release();
    return ok;
  };

  auto fill_solid_rgba = [](uint8_t *buf, int w, int h, uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
    for (int i = 0; i < w * h; i++) {
      buf[i * 4 + 0] = r;
      buf[i * 4 + 1] = g;
      buf[i * 4 + 2] = b;
      buf[i * 4 + 3] = a;
    }
  };

  // Scene with an atlas quad (kind 3) on the left [8..56, 8..56] covered by frosted glass (kind 5) [12..52, 12..52]
  // and a small cursor rect on the right [96..104, 16..32].
  static float glass_scene[3 * MB_INST];
  memset(glass_scene, 0, sizeof glass_scene);
  {
    // [0]: atlas color quad on the left, sampling atlas texels (0, 0, 16, 16)
    float *a = glass_scene + 0 * MB_INST;
    a[0] = 8.0; a[1] = 8.0; a[2] = 48.0; a[3] = 48.0;
    a[5] = 3.0;
    a[8] = 1.0; a[9] = 1.0; a[10] = 1.0; a[11] = 1.0;
    a[12] = 0.0; a[13] = 0.0; a[14] = 16.0; a[15] = 16.0;
    a[16] = -1e9; a[17] = -1e9; a[18] = 1e9; a[19] = 1e9;
    // [1]: right-side cursor rect (x in [112..120], strictly outside glass blur dependency x <= 84 + 14 = 98)
    float *c = glass_scene + 1 * MB_INST;
    c[0] = 112.0; c[1] = 16.0; c[2] = 8.0; c[3] = 16.0;
    c[5] = 0.0;
    c[8] = 1.0; c[9] = 1.0; c[10] = 0.0; c[11] = 1.0;
    c[16] = -1e9; c[17] = -1e9; c[18] = 1e9; c[19] = 1e9;
    // [2]: opaque frosted glass (g[6]=sat 1.0, g[15]=opacity 1.0) covering left atlas quad [12..56] and bare bg [56..84]
    float *g = glass_scene + 2 * MB_INST;
    g[0] = 12.0; g[1] = 12.0; g[2] = 72.0; g[3] = 40.0;
    g[4] = 4.0; g[5] = 5.0; g[6] = 1.0; g[7] = 4.0;
    g[8] = 1.0f; g[9] = 1.0f; g[10] = 1.0f; g[11] = 0.15f;
    g[15] = 1.0;
    g[16] = -1e9; g[17] = -1e9; g[18] = 1e9; g[19] = 1e9;
    g[20] = -1.0;
  }

  uint8_t atlas_red[16 * 16 * 4], atlas_blue[16 * 16 * 4], atlas_green[16 * 16 * 4];
  fill_solid_rgba(atlas_red, 16, 16, 240, 20, 20, 255);
  fill_solid_rgba(atlas_blue, 16, 16, 20, 40, 240, 255);
  fill_solid_rgba(atlas_green, 16, 16, 20, 230, 40, 255);
  mb_atlas_upload(0, 0, 16, 16, atlas_red);

  FakeSwapChain1 fake_sc0, fake_sc1;
  IDCompositionDevice *saved_dcomp = dcomp;
  int saved_flip = flip_chain;
  dcomp = (IDCompositionDevice *)1;
  flip_chain = 1;

  mb_render_use(0);
  dtarget = (IDCompositionTarget *)1;
  chain = &fake_sc0;
  rw->shown_ok = 0;
  rw->swap_needs_full = 0;
  rw->commit_owed = 0;
  canvas_ok = 0;

  // 10. same_as_shown skip hit: identical frame skips Map(vbuf), Present1, and ad_frame_serial increment.
  CHECK(mb_render_present_opts(glass_scene, 3, 0.1, 0.1, 0.1, 0) == 1);
  CHECK(rw->shown_ok == 1 && mb_render_last_presented(0) == 1);
  CHECK(fake_sc0.present_full_calls == 1 && fake_sc0.present1_calls == 0);
  // (its parts told once: submit, call and commit, none below 0; asked again, nothing)
  {
    double st[3] = {-1.0, -1.0, -1.0};
    CHECK(mb_host_present_stages(st) == 1 && st[0] >= 0.0 && st[1] >= 0.0 && st[2] >= 0.0);
    CHECK(mb_host_present_stages(st) == 0);
    CHECK(mb_host_present_stages(NULL) == 0);
  }
  int map_before = map_vbuf_calls;
  uint64_t serial_before = rw->ad_frame_serial;
  mb_host_render_dirty(112.0, 16.0, 8.0, 16.0);
  CHECK(mb_render_present_opts(glass_scene, 3, 0.1, 0.1, 0.1, 0) == 0);
  CHECK(mb_render_last_presented(0) == 0);
  CHECK(map_vbuf_calls == map_before);
  CHECK(fake_sc0.present_full_calls == 1 && fake_sc0.present1_calls == 0);
  CHECK(dirty_told == 0 && dirty_whole == 0 && dirty_n == 0);
  CHECK(rw->ad_frame_serial == serial_before);
  // (a frame let go as the one shown went through none of the parts: nothing told of it)
  {
    double st[3] = {-1.0, -1.0, -1.0};
    CHECK(mb_host_present_stages(st) == 0 && st[0] == -1.0);
  }
  // 10b. an embedded child's receipt asks the next frame presented (mb_render_present_unskipped_next): the identical
  //      frame presented and visible, once; the one after it skipped again.
  int shown_before = fake_sc0.present_full_calls + fake_sc0.present1_calls;
  mb_render_present_unskipped_next();
  CHECK(mb_render_present_opts(glass_scene, 3, 0.1, 0.1, 0.1, 0) == 1);
  CHECK(mb_render_last_presented(0) == 1);
  CHECK(fake_sc0.present_full_calls + fake_sc0.present1_calls == shown_before + 1);
  CHECK(mb_render_present_opts(glass_scene, 3, 0.1, 0.1, 0.1, 0) == 0);
  CHECK(fake_sc0.present_full_calls + fake_sc0.present1_calls == shown_before + 1);

  // 11. Left-side shared UV overwrite + right-side-only cursor damage: must invalidate the canvas,
  //     and pixels inside the left glass-covered region must match a fresh uncached full draw.
  uint8_t px_before[4] = {}, px_after[4] = {}, px_ref[4] = {};
  CHECK(read_tex_bgra(off_target, 32, 32, px_before) == 1);
  mb_atlas_upload(0, 0, 16, 16, atlas_blue);  // overwrite existing UV (0,0,16,16)
  glass_scene[1 * MB_INST + 8] = 0.0;         // change right cursor slightly
  mb_host_render_dirty(112.0, 16.0, 8.0, 16.0);  // report ONLY right-side cursor damage!
  int full_before = fake_sc0.present_full_calls;
  CHECK(mb_render_present_opts(glass_scene, 3, 0.1, 0.1, 0.1, 0) == 1);
  CHECK(fake_sc0.present_full_calls == full_before + 1);  // whole-canvas redraw forced
  CHECK(read_tex_bgra(off_target, 32, 32, px_after) == 1);
  CHECK(read_uncached_ref_bgra(32, 32, px_ref) == 1);
  CHECK(abs((int)px_after[0] - (int)px_ref[0]) <= 2 && abs((int)px_after[1] - (int)px_ref[1]) <= 2 &&
        abs((int)px_after[2] - (int)px_ref[2]) <= 2);
  CHECK(px_after[0] > px_before[0] + 80);  // blue channel jumped under glass

  // 12. Cross-window shared UV overwrite: window 1 is already shown_ok; window 0 overwrites shared UV;
  //     window 1 must NOT skip and must match a fresh uncached full draw under glass.
  D3D11_TEXTURE2D_DESC td2 = {};
  td2.Width = 128; td2.Height = 128; td2.MipLevels = td2.ArraySize = 1;
  td2.Format = DXGI_FORMAT_B8G8R8A8_UNORM; td2.SampleDesc.Count = 1;
  td2.Usage = D3D11_USAGE_DEFAULT; td2.BindFlags = D3D11_BIND_RENDER_TARGET;
  ID3D11Texture2D *w1_tex = NULL;
  ID3D11RenderTargetView *w1_rtv = NULL;
  CHECK(SUCCEEDED(dev->CreateTexture2D(&td2, NULL, &w1_tex)) && w1_tex != NULL);
  CHECK(SUCCEEDED(dev->CreateRenderTargetView(w1_tex, NULL, &w1_rtv)) && w1_rtv != NULL);
  mb_render_use(1);
  render_win_fresh(rw);
  dtarget = (IDCompositionTarget *)1;
  chain = &fake_sc1;
  rtv = w1_rtv;
  fb_w = 128; fb_h = 128; vw = 128.0; vh = 128.0; vscale = 1.0;
  CHECK(mb_render_present_opts(glass_scene, 3, 0.1, 0.1, 0.1, 0) == 1);
  CHECK(rw->shown_ok == 1);
  // Overwrite shared UV while window 0 is active!
  mb_render_use(0);
  mb_atlas_upload(0, 0, 16, 16, atlas_green);
  // Now present window 1 with identical instances & empty damage: must NOT skip and must show green under glass!
  mb_render_use(1);
  mb_host_render_dirty(0.0, 0.0, 0.0, 0.0);
  CHECK(mb_render_present_opts(glass_scene, 3, 0.1, 0.1, 0.1, 0) == 1);
  uint8_t w1_px[4] = {}, w1_ref[4] = {};
  CHECK(read_tex_bgra(w1_tex, 32, 32, w1_px) == 1);
  CHECK(read_uncached_ref_bgra(32, 32, w1_ref) == 1);
  CHECK(abs((int)w1_px[0] - (int)w1_ref[0]) <= 2 && abs((int)w1_px[1] - (int)w1_ref[1]) <= 2 &&
        abs((int)w1_px[2] - (int)w1_ref[2]) <= 2);
  CHECK(w1_px[1] > 120);  // green channel high under glass

  // 13. Normal glyph append (non-overlapping UV) + non-empty damage preserves partial redraw (Present1, np > 0),
  //     does not count as an overwrite, and preserves idle window 0's skip!
  mb_render_use(0);
  CHECK(mb_render_present_opts(glass_scene, 3, 0.1, 0.1, 0.1, 0) == 1);  // sync window 0 to green
  int w0_pfull = fake_sc0.present_full_calls, w0_p1 = fake_sc0.present1_calls;
  mb_atlas_upload(32, 0, 16, 16, atlas_red);  // fresh non-overlapping UV
  // Window 1 gets right-side cursor change + non-empty damage -> must stay partial (Present1)!
  mb_render_use(1);
  int w1_pfull = fake_sc1.present_full_calls, w1_p1 = fake_sc1.present1_calls;
  glass_scene[1 * MB_INST + 9] = 0.25;
  mb_host_render_dirty(112.0, 16.0, 8.0, 16.0);
  CHECK(mb_render_present_opts(glass_scene, 3, 0.1, 0.1, 0.1, 0) == 1);
  CHECK(fake_sc1.present1_calls == w1_p1 + 1 && fake_sc1.present_full_calls == w1_pfull);
  CHECK(fake_sc1.last_dirty_count == 1);
  // Fresh glyph append with no overwrite leaves the overwrite sequence where window 1 last showed it.
  glass_scene[1 * MB_INST + 9] = 0.5;
  mb_host_render_dirty(12.0, 12.0, 72.0, 40.0);
  CHECK(mb_render_present_opts(glass_scene, 3, 0.1, 0.1, 0.1, 0) == 1);
  CHECK(rw->shown_atlas_overwrite_seq == g_atlas_overwrite_seq);
  // Meanwhile window 0 with unchanged scene still hits same_as_shown skip!
  mb_render_use(0);
  glass_scene[1 * MB_INST + 9] = 1.0;  // restore window 0's scene
  CHECK(mb_render_present_opts(glass_scene, 3, 0.1, 0.1, 0.1, 0) == 0);
  CHECK(fake_sc0.present_full_calls == w0_pfull && fake_sc0.present1_calls == w0_p1);

  // 14. clear change + empty damage forces whole-window redraw and refreshes opaque frosted glass blur over bare bg.
  //     Use bright bg (0.8, 0.4, 0.2) so opaque glass (g[15]=1.0, tint 0.15) blurs bg RGB (~211 R) under clear=0 vs
  //     transparent (0,0,0,0 -> ~38 R) under clear=1; reusing stale blur would leave R near ~211 and fail!
  CHECK(mb_render_present_opts(glass_scene, 3, 0.8, 0.4, 0.2, 0) == 1);
  uint8_t cl0_px[4] = {}, cl1_px[4] = {}, cl1_ref[4] = {};
  CHECK(read_tex_bgra(off_target, 76, 32, cl0_px) == 1);  // inside opaque glass, >3*blur_r past atlas quad
  CHECK(cl0_px[2] > 180 && cl0_px[3] > 250);
  mb_render_set_clear(0, 1);
  mb_host_render_dirty(0.0, 0.0, 0.0, 0.0);
  w0_pfull = fake_sc0.present_full_calls;
  CHECK(mb_render_present_opts(glass_scene, 3, 0.8, 0.4, 0.2, 0) == 1);
  CHECK(fake_sc0.present_full_calls == w0_pfull + 1);
  CHECK(read_tex_bgra(off_target, 76, 32, cl1_px) == 1);
  CHECK(read_uncached_ref_bgra(76, 32, cl1_ref) == 1);
  CHECK(cl1_px[2] + 100 < cl0_px[2]);  // glass blurred RGB dropped sharply (clear=1 transparent vs clear=0 bright bg)
  CHECK(abs((int)cl1_px[0] - (int)cl1_ref[0]) <= 2 && abs((int)cl1_px[1] - (int)cl1_ref[1]) <= 2 &&
        abs((int)cl1_px[2] - (int)cl1_ref[2]) <= 2 && abs((int)cl1_px[3] - (int)cl1_ref[3]) <= 2);
  mb_render_set_clear(0, 0);
  CHECK(mb_render_present_opts(glass_scene, 3, 0.1, 0.1, 0.1, 0) == 1);

  // 15. DXGI_STATUS_OCCLUDED sets swap_needs_full = 1 and shown_ok = 0; next visible present uses full Present(1, 0).
  fake_sc0.next_hr = DXGI_STATUS_OCCLUDED;
  glass_scene[1 * MB_INST + 8] = 0.5;
  mb_host_render_dirty(112.0, 16.0, 8.0, 16.0);
  CHECK(mb_render_present_opts(glass_scene, 3, 0.1, 0.1, 0.1, 0) == 1);  // SUCCEEDED(DXGI_STATUS_OCCLUDED)
  CHECK(mb_render_last_presented(0) == 0);
  CHECK(rw->shown_ok == 0 && rw->swap_needs_full == 1);
  w0_pfull = fake_sc0.present_full_calls;
  w0_p1 = fake_sc0.present1_calls;
  mb_host_render_dirty(112.0, 16.0, 8.0, 16.0);
  CHECK(mb_render_present_opts(glass_scene, 3, 0.1, 0.1, 0.1, 0) == 1);
  CHECK(mb_render_last_presented(0) == 1);
  CHECK(fake_sc0.present_full_calls == w0_pfull + 1 && fake_sc0.present1_calls == w0_p1);
  CHECK(rw->shown_ok == 1 && rw->swap_needs_full == 0);

  // 16. must_present == 1 bypasses same_as_shown skip even on identical frame;
  //     Map(vbuf) OOM returns 0 (keeps window cloaked for retry), whereas DXGI_STATUS_OCCLUDED returns 1.
  w0_p1 = fake_sc0.present1_calls;
  mb_host_render_dirty(0.0, 0.0, 0.0, 0.0);
  CHECK(mb_render_present_opts(glass_scene, 3, 0.1, 0.1, 0.1, 1) == 1);
  CHECK(mb_render_last_presented(0) == 1 && fake_sc0.present1_calls == w0_p1 + 1);
  fail_map_vbuf_count = 1;
  CHECK(mb_render_present_opts(glass_scene, 3, 0.1, 0.1, 0.1, 1) == 0);
  CHECK(mb_render_last_presented(0) == 0);
  CHECK(mb_render_present_opts(glass_scene, 3, 0.1, 0.1, 0.1, 1) == 1);
  CHECK(mb_render_last_presented(0) == 1);
  fake_sc0.next_hr = DXGI_STATUS_OCCLUDED;
  CHECK(mb_render_present_opts(glass_scene, 3, 0.1, 0.1, 0.1, 1) == 1);
  CHECK(mb_render_last_presented(0) == 0 && rw->swap_needs_full == 1);
  CHECK(mb_render_present_opts(glass_scene, 3, 0.1, 0.1, 0.1, 1) == 1);
  CHECK(mb_render_last_presented(0) == 1 && rw->swap_needs_full == 0);

  // 16a. an embedded child's receipt (embed_receipt.h, as win_app.c mb_host_present drives it) over this renderer's own
  //      present results: an identical frame presented occluded (DXGI_STATUS_OCCLUDED: submitted, not visible) is a
  //      retry, done as a swap chain test alone (mb_render_present_test: DXGI_PRESENT_TEST, nothing drawn) while that
  //      answers occluded; once it answers shown, the frame drawn and presented visible makes the ticket due once.
  {
    MbReceipt rc = {0};
    uint64_t rc_seq = 0;
    int occ = 0;
    uint64_t t = mb_receipt_ask(&rc, &rc_seq);
    mb_receipt_arm(&rc);
    fake_sc0.next_hr = DXGI_STATUS_OCCLUDED;
    mb_render_present_unskipped_next();
    int p = mb_render_present_opts(glass_scene, 3, 0.1, 0.1, 0.1, 0);
    CHECK(p == 1 && mb_render_last_presented(0) == 0);
    CHECK(mb_receipt_after_present(&rc, mb_receipt_frame_ticket(&rc), p, p && mb_render_last_presented(0), 0, &occ) ==
          MB_RECEIPT_RETRY);
    CHECK(occ == 1 && rc.due == 0);
    UINT shown_n = fake_sc0.present_count;
    int full_n = fake_sc0.present_full_calls, p1_n = fake_sc0.present1_calls;
    fake_sc0.next_hr = DXGI_STATUS_OCCLUDED;
    CHECK(mb_receipt_retry(&rc, occ, mb_render_present_test(0)) == MB_RECEIPT_RETRY_LATER);
    CHECK(fake_sc0.last_present_flags == DXGI_PRESENT_TEST && fake_sc0.present_count == shown_n);
    CHECK(fake_sc0.present_full_calls == full_n + 1 && fake_sc0.present1_calls == p1_n);
    CHECK(mb_receipt_retry(&rc, occ, mb_render_present_test(0)) == MB_RECEIPT_RETRY_DRAW);
    mb_receipt_arm(&rc);
    mb_render_present_unskipped_next();
    p = mb_render_present_opts(glass_scene, 3, 0.1, 0.1, 0.1, 0);
    CHECK(p == 1 && mb_render_last_presented(0) == 1);
    CHECK(mb_receipt_after_present(&rc, mb_receipt_frame_ticket(&rc), p, p && mb_render_last_presented(0), 0, &occ) ==
          MB_RECEIPT_DUE);
    CHECK(occ == 0 && mb_receipt_take(&rc) == t);
    // (a refused present: Map(vbuf) failing, not presented: a retry, nothing due)
    uint64_t t2 = mb_receipt_ask(&rc, &rc_seq);
    mb_receipt_arm(&rc);
    fail_map_vbuf_count = 1;
    mb_render_present_unskipped_next();
    p = mb_render_present_opts(glass_scene, 3, 0.1, 0.1, 0.1, 0);
    CHECK(p == 0 && mb_render_last_presented(0) == 0);
    CHECK(mb_receipt_after_present(&rc, mb_receipt_frame_ticket(&rc), p, 0, 0, &occ) == MB_RECEIPT_RETRY && occ == 0);
    mb_receipt_arm(&rc);
    mb_render_present_unskipped_next();
    p = mb_render_present_opts(glass_scene, 3, 0.1, 0.1, 0.1, 0);
    CHECK(p == 1 && mb_render_last_presented(0) == 1);
    CHECK(mb_receipt_after_present(&rc, mb_receipt_frame_ticket(&rc), p, 1, 0, &occ) == MB_RECEIPT_DUE);
    CHECK(mb_receipt_take(&rc) == t2);
  }

  // 16b. Host reveal state machine (win_reveal.h): 9 consecutive Map(vbuf) failures stay cloaked,
  //      exhaust fast retries onto the 250 ms paced_at backoff timer, and uncloak on attempt 10 recovery;
  //      DXGI_STATUS_OCCLUDED reveals immediately on attempt 1.
  {
    int held = 0, win0_rev = 0, to_show = 1, shown = 0, retries = 0, want = 1;
    double paced_at = -1.0, paced_margin = 0.0, sim_now = 1000.0;
    int calls = 0, revealed = 0;
    fail_map_vbuf_count = 9;
    while (!shown && calls < 16) {
      if (!want) {
        CHECK(paced_at >= sim_now);
        sim_now = paced_at;
        paced_at = -1.0;
        paced_margin = 0.0;
        want = 1;
      }
      want = 0;
      paced_at = -1.0;
      int sub = 0, pres = 0;
      int mp = mb_win_must_present(held, 1, win0_rev, to_show, shown);
      CHECK(mp == 1);
      int ok = mb_render_present_opts(glass_scene, 3, 0.1, 0.1, 0.1, mp);
      int vis = mb_render_last_presented(0);
      mb_win_on_present_result(mp, ok, vis, 1, 0, 128.0, 128.0, sim_now,
                               &held, &win0_rev, &sub, &pres, &retries, &want, &paced_at, &paced_margin);
      calls++;
      if (mb_win_try_reveal_win0(&to_show, &shown, 1, sub)) revealed = 1;
      if (calls < 9) {
        CHECK(!shown && want == 1 && paced_at < 0.0);
      } else if (calls == 9) {
        CHECK(!shown && want == 0 && paced_at == sim_now + MB_WIN_RETRY_BACKOFF_MS);
      }
    }
    CHECK(calls == 10 && shown == 1 && to_show == 0 && revealed == 1 && retries == 0 && want == 0);
  }
  {
    // Secondary held window: 9 consecutive submit failures -> backoff -> attempt 10 recovery uncloaks;
    // OCCLUDED on attempt 1 reveals immediately.
    int held = 1, win0_rev = 0, to_show = 0, shown = 1, retries = 0, want = 1;
    double paced_at = -1.0, paced_margin = 0.0, sim_now = 2000.0;
    int calls = 0;
    fail_map_vbuf_count = 9;
    while (held != 2 && calls < 16) {
      if (!want) {
        CHECK(paced_at >= sim_now);
        sim_now = paced_at;
        paced_at = -1.0;
        want = 1;
      }
      want = 0;
      paced_at = -1.0;
      int sub = 0, pres = 0;
      int mp = mb_win_must_present(held, 0, win0_rev, to_show, shown);
      int ok = mb_render_present_opts(glass_scene, 3, 0.1, 0.1, 0.1, mp);
      mb_win_on_present_result(mp, ok, mb_render_last_presented(0), 0, 0, 128.0, 128.0, sim_now,
                               &held, &win0_rev, &sub, &pres, &retries, &want, &paced_at, &paced_margin);
      calls++;
    }
    CHECK(calls == 10 && held == 2 && retries == 0 && want == 0);

    // Primary window under DXGI_STATUS_OCCLUDED reveals immediately on attempt 1.
    held = 0; win0_rev = 0; to_show = 1; shown = 0; retries = 0; want = 0; paced_at = -1.0;
    int sub = 0, pres = 0;
    fake_sc0.next_hr = DXGI_STATUS_OCCLUDED;
    int mp = mb_win_must_present(held, 1, win0_rev, to_show, shown);
    int ok = mb_render_present_opts(glass_scene, 3, 0.1, 0.1, 0.1, mp);
    mb_win_on_present_result(mp, ok, mb_render_last_presented(0), 1, 0, 128.0, 128.0, 3000.0,
                             &held, &win0_rev, &sub, &pres, &retries, &want, &paced_at, &paced_margin);
    CHECK(mb_win_try_reveal_win0(&to_show, &shown, 1, sub) == 1);
    CHECK(shown == 1 && to_show == 0 && sub == 1 && pres == 0 && want == 0 && paced_at < 0.0);
    // Restore swap_needs_full before test 18
    CHECK(mb_render_present_opts(glass_scene, 3, 0.1, 0.1, 0.1, 1) == 1);
  }

  // 17a. Atlas pages: a page added keeps page 0's texels and is drawn from where an instance's v says (page * side
  //      down); a fresh glyph on it is no overwrite, one over it is; pages given back count as an overwrite.
  {
    const int side = mb_atlas_size;
    CHECK(atlas_pages_n == 1 && mb_host_atlas_pages_now(0) == 1);
    CHECK(mb_host_atlas_pages_most(0) >= 2 && mb_host_atlas_pages_most(1) == 1);
    CHECK(mb_host_atlas_initial_size(0) == atlas_initial_side() && mb_host_atlas_initial_size(1) == 0);
    CHECK(!mb_atlas_fits(0, side, 16, 16) && mb_atlas_fits(0, 0, 16, 16));
    static float pages_scene[2 * MB_INST];
    memset(pages_scene, 0, sizeof pages_scene);
    for (int i = 0; i < 2; i++) {
      float *q = pages_scene + i * MB_INST;
      q[0] = 8.0f + 56.0f * (float)i; q[1] = 8.0f; q[2] = 48.0f; q[3] = 48.0f;
      q[5] = 3.0f;
      q[8] = 1.0f; q[9] = 1.0f; q[10] = 1.0f; q[11] = 1.0f;
      q[12] = 0.0f; q[13] = i == 0 ? 0.0f : (float)side; q[14] = 16.0f; q[15] = 16.0f;
      q[16] = -1e9f; q[17] = -1e9f; q[18] = 1e9f; q[19] = 1e9f;
    }
    uint8_t p0_before[4] = {}, p0[4] = {}, p1[4] = {};
    CHECK(mb_render_present_opts(pages_scene, 1, 0.0, 0.0, 0.0, 1) == 1);
    CHECK(read_tex_bgra(off_target, 32, 32, p0_before) == 1);
    uint64_t seq0 = g_atlas_overwrite_seq;
    CHECK(mb_host_atlas_pages(0, 2) == 1 && atlas_pages_n == 2 && mb_host_atlas_pages_now(0) == 2);
    CHECK(g_atlas_overwrite_seq == seq0);  // a page added: nothing overwritten
    CHECK(mb_atlas_fits(0, side, 16, 16) && !mb_atlas_fits(0, 2 * side, 16, 16) && !mb_atlas_fits(side - 8, side, 16, 16));
    // (a place or size near INT_MAX refused, never wrapped round past the bounds)
    CHECK(!mb_atlas_fits(INT_MAX - 4, 0, 16, 16) && !mb_atlas_fits(0, 0, INT_MAX, 16) && !mb_atlas_fits(8, 0, 16, INT_MAX) &&
          !mb_atlas_fits(0, side - 8, 16, INT_MAX - 2));
    mb_atlas_upload(0, side, 16, 16, atlas_blue);
    CHECK(g_atlas_overwrite_seq == seq0);  // fresh texels on page 1
    CHECK(mb_render_present_opts(pages_scene, 2, 0.0, 0.0, 0.0, 1) == 1);
    CHECK(read_tex_bgra(off_target, 32, 32, p0) == 1);
    CHECK(read_tex_bgra(off_target, 88, 32, p1) == 1);
    CHECK(abs((int)p0[0] - (int)p0_before[0]) <= 1 && abs((int)p0[1] - (int)p0_before[1]) <= 1 &&
          abs((int)p0[2] - (int)p0_before[2]) <= 1);  // page 0 copied as it was
    CHECK(p1[0] > 200 && p1[1] < 80 && p1[2] < 60);   // page 1's blue, not page 0's
    mb_atlas_upload(0, side, 16, 16, atlas_red);      // over what is there
    CHECK(g_atlas_overwrite_seq == seq0 + 1);
    CHECK(mb_render_present_opts(pages_scene, 2, 0.0, 0.0, 0.0, 1) == 1);
    CHECK(read_tex_bgra(off_target, 88, 32, p1) == 1);
    CHECK(p1[2] > 200 && p1[0] < 60);
    uint64_t seq1 = g_atlas_overwrite_seq;
    CHECK(mb_host_atlas_pages(0, 1) == 1 && atlas_pages_n == 1);
    CHECK(g_atlas_overwrite_seq == seq1 + 1);  // a page given back: every window drawn whole
    CHECK(!mb_atlas_fits(0, side, 16, 16));
    CHECK(mb_render_present_opts(pages_scene, 1, 0.0, 0.0, 0.0, 1) == 1);
    CHECK(read_tex_bgra(off_target, 32, 32, p0) == 1);
    CHECK(abs((int)p0[1] - (int)p0_before[1]) <= 1);  // page 0 still as it was
    CHECK(mb_host_atlas_pages(0, 2) == 1);
    uint64_t seq2 = g_atlas_overwrite_seq;
    mb_atlas_upload(0, side, 16, 16, atlas_green);  // page 1 again, its old occupancy gone with it
    CHECK(g_atlas_overwrite_seq == seq2);
    CHECK(mb_host_atlas_pages(0, mb_host_atlas_pages_most(0) + 1) == 0 && atlas_pages_n == 2);
    CHECK(mb_host_atlas_pages(0, 1) == 1);
    CHECK(mb_render_present_opts(glass_scene, 3, 0.1, 0.1, 0.1, 1) == 1);
  }

  // 17. mb_render_pace_skipped() sets pace_owed = 1 from 0, and preserves 2 (occluded).
  pace_owed = 0;
  mb_render_pace_skipped();
  CHECK(pace_owed == 1);
  pace_owed = 2;
  mb_render_pace_skipped();
  CHECK(pace_owed == 2);
  pace_owed = 0;

  // 18. Map(vbuf) failure OOM in both submit() and fill_vbuf() releases vbuf and preserves last_inst/last_count/last_bg.
  int32_t saved_lc = last_count;
  float saved_bg[3] = {last_bg[0], last_bg[1], last_bg[2]};
  size_t saved_bytes = (size_t)saved_lc * MB_INST * sizeof(float);
  float *saved_inst = (float *)malloc(saved_bytes ? saved_bytes : 1);
  CHECK(saved_inst != NULL);
  if (saved_inst && saved_bytes > 0) memcpy(saved_inst, last_inst, saved_bytes);
  fail_map_vbuf_count = 1;
  CHECK(submit(inst, 16, 0.9, 0.8, 0.7) == 0);
  CHECK(vbuf == NULL && vbuf_cap == 0);
  CHECK(last_count == saved_lc && last_bg[0] == saved_bg[0] && last_bg[1] == saved_bg[1] && last_bg[2] == saved_bg[2]);
  CHECK(saved_bytes == 0 || (last_inst != NULL && memcmp(last_inst, saved_inst, saved_bytes) == 0));
  fail_map_vbuf_count = 1;
  CHECK(fill_vbuf(finst, 16) == 0);
  CHECK(vbuf == NULL && vbuf_cap == 0);
  CHECK(last_count == saved_lc && last_bg[0] == saved_bg[0] && last_bg[1] == saved_bg[1] && last_bg[2] == saved_bg[2]);
  CHECK(saved_bytes == 0 || (last_inst != NULL && memcmp(last_inst, saved_inst, saved_bytes) == 0));
  free(saved_inst);
  CHECK(submit(inst, 16, 0.9, 0.8, 0.7) == 1);
  CHECK(vbuf != NULL && vbuf_cap > 0);

  // 18b. MB_VIEW_TEX hole and MB_LAYER_TEX kind==4 layer do not pollute shown_streams or last_has_images;
  //      stream-glass same_as_shown skips while seq is steady and wakes on mb_render_stream_presented.
  {
    float lrect[MB_INST];
    fill_p0_rect(lrect, 0.0, 0.0, 16.0, 16.0, 0.0, 0.9, 0.1, 0.1, 1.0, 0.0);
    CHECK(mb_host_layer_render(41, 16, 16, 1.0, lrect, 1) == 1);
    test_stream_hooks_reset();
    test_stream_hooks[0] = {7, 1, NULL, 1ULL};
    test_stream_hook_n = 1;
    static float vh_scene[3 * MB_INST];
    fill_p0_rect(vh_scene + 0 * MB_INST, 0.0, 0.0, 128.0, 128.0, 9.0, 0.0, 0.0, 0.0, 1.0, (double)MB_VIEW_TEX + 7.0);
    fill_p0_rect(vh_scene + 1 * MB_INST, 10.0, 10.0, 80.0, 40.0, 5.0, 1.0, 1.0, 1.0, 0.35, -520.0);
    vh_scene[1 * MB_INST + 6] = 1.0;
    vh_scene[1 * MB_INST + 7] = 4.0;
    vh_scene[1 * MB_INST + 15] = 1.0;
    fill_p0_rect(vh_scene + 2 * MB_INST, 96.0, 96.0, 16.0, 16.0, 4.0, 1.0, 1.0, 1.0, 1.0, (double)MB_LAYER_TEX + 41.0);
    vh_scene[2 * MB_INST + 12] = 0.0; vh_scene[2 * MB_INST + 13] = 0.0;
    vh_scene[2 * MB_INST + 14] = 1.0; vh_scene[2 * MB_INST + 15] = 1.0;
    CHECK(mb_render_present_opts(vh_scene, 3, 0.1, 0.1, 0.1, 1) == 1);
    CHECK(rw->shown_streams == 0 && rw->shown_has_images == 0 && rw->last_has_images == 0);
    CHECK(rw->stream_glass_n == 1 && rw->stream_glass_sids[0] == 1);
    CHECK(mb_render_present_opts(vh_scene, 3, 0.1, 0.1, 0.1, 0) == 0);
    mb_render_stream_presented(1);
    CHECK(mb_render_present_opts(vh_scene, 3, 0.1, 0.1, 0.1, 0) == 1);
    mb_host_layer_destroy(41);
    rw->stream_glass_n = 0;
    rw->stream_glass_dirty_mask = 0;
    test_stream_hooks_reset();
  }

  // 18c. Retained offscreen layer in-place re-render and destroy invalidate shown_ok/canvas_ok/off_ok
  //      so identical kind==4 + MB_LAYER_TEX instances never hit stale same_as_shown skip.
  {
    float lrect[MB_INST];
    fill_p0_rect(lrect, 0.0, 0.0, 16.0, 16.0, 0.0, 0.95, 0.05, 0.05, 1.0, 0.0);
    CHECK(mb_host_layer_render(42, 16, 16, 1.0, lrect, 1) == 1);
    static float layer_scene[MB_INST];
    fill_p0_rect(layer_scene, 8.0, 8.0, 48.0, 48.0, 4.0, 1.0, 1.0, 1.0, 1.0, (double)MB_LAYER_TEX + 42.0);
    layer_scene[12] = 0.0; layer_scene[13] = 0.0; layer_scene[14] = 1.0; layer_scene[15] = 1.0;
    CHECK(mb_render_present_opts(layer_scene, 1, 0.0, 0.0, 0.0, 1) == 1);
    CHECK(rw->shown_ok == 1);
    uint8_t px_la[4] = {}, px_lb[4] = {};
    CHECK(read_tex_bgra(off_target, 32, 32, px_la) == 1);
    CHECK(px_la[2] > 200 && px_la[0] < 30);

    // Re-render same layer id=42 with solid blue -> must invalidate shown_ok/canvas_ok/off_ok.
    fill_p0_rect(lrect, 0.0, 0.0, 16.0, 16.0, 0.0, 0.05, 0.10, 0.95, 1.0, 0.0);
    canvas_ok = 1;
    off_ok = 1;
    CHECK(mb_host_layer_render(42, 16, 16, 1.0, lrect, 1) == 1);
    CHECK(rw->shown_ok == 0 && canvas_ok == 0 && off_ok == 0);
    // Identical scene with must_present=0 must present (not skip) and draw blue.
    CHECK(mb_render_present_opts(layer_scene, 1, 0.0, 0.0, 0.0, 0) == 1);
    CHECK(read_tex_bgra(off_target, 32, 32, px_lb) == 1);
    printf("win_vbuf: layer-rerender before=(%u,%u,%u) after=(%u,%u,%u)\n",
           px_la[2], px_la[1], px_la[0], px_lb[2], px_lb[1], px_lb[0]);
    CHECK(px_lb[0] > 200 && px_lb[2] < 30);

    // Destroying the layer must also invalidate shown_ok/canvas_ok/off_ok.
    canvas_ok = 1;
    off_ok = 1;
    mb_host_layer_destroy(42);
    CHECK(rw->shown_ok == 0 && canvas_ok == 0 && off_ok == 0);
  }

  // 18c2. An adaptive slot's backdrop changed only past its box, within its glass's blur reach (3 sigma and 2: blur 6,
  //       20 pt): settling begun (its samples are of that blur). One changed past the reach: none.
  {
    mb_render_adaptive_reset();
    static float sc[3 * MB_INST];
    fill_p0_rect(sc + 0 * MB_INST, 0.0, 0.0, 200.0, 120.0, 0.0, 0.9, 0.9, 0.9, 1.0, 0.0);
    fill_p0_rect(sc + 1 * MB_INST, 112.0, 40.0, 6.0, 20.0, 0.0, 0.1, 0.1, 0.1, 1.0, 0.0);
    fill_p0_rect(sc + 2 * MB_INST, 20.0, 20.0, 88.0, 60.0, 6.0, 1.0, 1.0, 1.0, 103.0 / 255.0, -531.0);
    sc[2 * MB_INST + 4] = 18.0;
    sc[2 * MB_INST + 6] = 1.0;
    sc[2 * MB_INST + 7] = 6.0;
    sc[2 * MB_INST + 14] = -1.0;  // adaptive liquid glass
    sc[2 * MB_INST + 15] = 1.0;
    CHECK(mb_render_present_opts(sc, 3, 0.9, 0.9, 0.9, 1) == 1);
    int sid = -1;
    for (int i = 0; i < MB_ADAPTIVE_MAX; i++)
      if (rw->ad_slots[i].active) { sid = i; break; }
    CHECK(sid >= 0);
    int within = -1, past = -1;
    if (sid >= 0) {
      // (the strip 4 pt right of the glass: in its blur's reach)
      rw->ad_slots[sid].settle_left = 0.0;
      rw->ad_settling = 0;
      sc[1 * MB_INST + 8] = sc[1 * MB_INST + 9] = sc[1 * MB_INST + 10] = 0.6f;
      CHECK(mb_render_present_opts(sc, 3, 0.9, 0.9, 0.9, 1) == 1);
      within = rw->ad_slots[sid].settle_left > 0.0;
      // (moved 40 pt past the glass, changed again: past its reach)
      rw->ad_slots[sid].settle_left = 0.0;
      rw->ad_settling = 0;
      sc[1 * MB_INST + 0] = 148.0;
      CHECK(mb_render_present_opts(sc, 3, 0.9, 0.9, 0.9, 1) == 1);
      rw->ad_slots[sid].settle_left = 0.0;
      rw->ad_settling = 0;
      sc[1 * MB_INST + 8] = sc[1 * MB_INST + 9] = sc[1 * MB_INST + 10] = 0.2f;
      CHECK(mb_render_present_opts(sc, 3, 0.9, 0.9, 0.9, 1) == 1);
      past = rw->ad_slots[sid].settle_left > 0.0;
    }
    CHECK(within == 1 && past == 0);
    printf("win_vbuf: adaptive backdrop changed in the blur's reach settles %d, past it %d\n", within, past);
    CHECK(fence_drain(rw) == 1);
  }

  // 18c3. Dual-scale wide blur (40x40 neutral adaptive glass, blur=2, tint_a=0.404, refract=40 -> wide sigma=14 pt):
  //       a strip 12 pt right of the glass (past single-scale 3*2+2=8 pt, within wide reach 3*14+8=50 pt) changes its
  //       sampled backdrop -> settling begun; one moved 60 pt past -> none.
  {
    mb_render_adaptive_reset();
    static float sc[3 * MB_INST];
    fill_p0_rect(sc + 0 * MB_INST, 0.0, 0.0, 200.0, 120.0, 0.0, 0.9, 0.9, 0.9, 1.0, 0.0);
    fill_p0_rect(sc + 1 * MB_INST, 72.0, 20.0, 12.0, 40.0, 0.0, 0.05, 0.05, 0.05, 1.0, 0.0);
    fill_p0_rect(sc + 2 * MB_INST, 20.0, 20.0, 40.0, 40.0, 6.0, 1.0, 1.0, 1.0, 0.404, -532.0);
    sc[2 * MB_INST + 4] = 16.0;
    sc[2 * MB_INST + 6] = 1.0;
    sc[2 * MB_INST + 7] = 2.0;
    sc[2 * MB_INST + 14] = -1.0;  // adaptive liquid glass
    sc[2 * MB_INST + 15] = 1.0;
    sc[2 * MB_INST + 21] = 40.0;  // capture margin covers the 12 pt strip
    CHECK(mb_render_present_opts(sc, 3, 0.9, 0.9, 0.9, 1) == 1);
    int sid = -1;
    for (int i = 0; i < MB_ADAPTIVE_MAX; i++)
      if (rw->ad_slots[i].active) { sid = i; break; }
    CHECK(sid >= 0);
    int dual_within = -1, dual_past = -1;
    if (sid >= 0) {
      rw->ad_slots[sid].settle_left = 0.0;
      rw->ad_settling = 0;
      sc[1 * MB_INST + 8] = sc[1 * MB_INST + 9] = sc[1 * MB_INST + 10] = 0.95f;
      CHECK(mb_render_present_opts(sc, 3, 0.9, 0.9, 0.9, 1) == 1);
      dual_within = rw->ad_slots[sid].settle_left > 0.0;
      // (moved 60 pt right of the glass, past wide reach 50 pt, changed again: none)
      rw->ad_slots[sid].settle_left = 0.0;
      rw->ad_settling = 0;
      sc[1 * MB_INST + 0] = 120.0;
      CHECK(mb_render_present_opts(sc, 3, 0.9, 0.9, 0.9, 1) == 1);
      rw->ad_slots[sid].settle_left = 0.0;
      rw->ad_settling = 0;
      sc[1 * MB_INST + 8] = sc[1 * MB_INST + 9] = sc[1 * MB_INST + 10] = 0.05f;
      CHECK(mb_render_present_opts(sc, 3, 0.9, 0.9, 0.9, 1) == 1);
      dual_past = rw->ad_slots[sid].settle_left > 0.0;
    }
    CHECK(dual_within == 1 && dual_past == 0);
    printf("win_vbuf: dual-scale wide blur reach settles %d, past it %d\n", dual_within, dual_past);
    CHECK(fence_drain(rw) == 1);
  }

  // 18d. Real mb_render_adaptive_step(0) over a layered video stream:
  //      black frame settled -> white frame + seq++ -> adaptive step updates ad_tex bgL & settle_left > 0;
  //      stale atlas overwrite returns -1 from mb_render_adaptive_step(0).
  {
    const int SW = 128, SH = 128;
    const size_t sbytes = (size_t)SW * (size_t)SH * 4u;
    uint8_t *blk = (uint8_t *)malloc(sbytes);
    uint8_t *wht = (uint8_t *)malloc(sbytes);
    CHECK(blk != NULL && wht != NULL);
    if (blk && wht) {
      for (size_t i = 0; i < (size_t)SW * (size_t)SH; i++) {
        blk[i * 4 + 0] = 0;   blk[i * 4 + 1] = 0;   blk[i * 4 + 2] = 0;   blk[i * 4 + 3] = 255;
        wht[i * 4 + 0] = 255; wht[i * 4 + 1] = 255; wht[i * 4 + 2] = 255; wht[i * 4 + 3] = 255;
      }
      ID3D11Texture2D *blk_tex = NULL, *wht_tex = NULL;
      ID3D11ShaderResourceView *blk_srv = make_bgra_srv(SW, SH, blk, &blk_tex);
      ID3D11ShaderResourceView *wht_srv = make_bgra_srv(SW, SH, wht, &wht_tex);
      CHECK(blk_srv != NULL && wht_srv != NULL);
      if (blk_srv && wht_srv) {
        test_stream_hooks_reset();
        test_stream_hooks[0] = {7, 1, blk_srv, 1ULL};
        test_stream_hook_n = 1;
        mb_render_adaptive_reset();
        static float ad_scene[2 * MB_INST];
        fill_p0_rect(ad_scene + 0 * MB_INST, 0.0, 0.0, 128.0, 128.0, 9.0, 0.0, 0.0, 0.0, 1.0, (double)MB_VIEW_TEX + 7.0);
        ad_scene[12] = 0.0; ad_scene[13] = 0.0; ad_scene[14] = 1.0; ad_scene[15] = 1.0;
        fill_p0_rect(ad_scene + 1 * MB_INST, 20.0, 20.0, 88.0, 60.0, 6.0,
                     32.0 / 255.0, 32.0 / 255.0, 32.0 / 255.0, 103.0 / 255.0, -530.0);
        ad_scene[1 * MB_INST + 4] = 18.0;
        ad_scene[1 * MB_INST + 6] = 1.0;
        ad_scene[1 * MB_INST + 7] = 6.0;
        ad_scene[1 * MB_INST + 12] = 0.6f;
        ad_scene[1 * MB_INST + 13] = 14.0;
        ad_scene[1 * MB_INST + 14] = -1.0;  // adaptive liquid glass
        ad_scene[1 * MB_INST + 15] = 1.0;
        ad_scene[1 * MB_INST + 21] = 14.0;
        ad_scene[1 * MB_INST + 22] = 0.06f;

        CHECK(mb_render_present_opts(ad_scene, 2, 0.0, 0.0, 0.0, 1) == 1);
        int ad_slot = -1;
        for (int i = 0; i < MB_ADAPTIVE_MAX; i++) {
          if (rw->ad_slots[i].active) { ad_slot = i; break; }
        }
        CHECK(ad_slot >= 0);
        if (ad_slot >= 0) {
          // Simulate UI settled past 0.42s on black video frame.
          rw->ad_slots[ad_slot].settle_left = 0.0;
          rw->ad_settling = 0;
          uint8_t ad_blk[4] = {}, ad_wht[4] = {};
          CHECK(rw->ad_tex[rw->ad_cur].t != NULL);
          CHECK(read_tex_bgra(rw->ad_tex[rw->ad_cur].t, ad_slot, 0, ad_blk) == 1);

          // Video switches black -> white, seq++, notify renderer, run real mb_render_adaptive_step(0).
          test_stream_hooks[0].srv = wht_srv;
          test_stream_hooks[0].seq = 2ULL;
          mb_render_stream_presented(1);
          CHECK(mb_render_adaptive_settling(0) == 1);
          // (the frames before drawn: a step is held while the window has as many in flight as it may, win_flight.h)
          CHECK(fence_drain(rw) == 1);
          CHECK(mb_render_adaptive_step(0) == 1);
          CHECK(rw->ad_slots[ad_slot].settle_left > 0.0);
          CHECK(read_tex_bgra(rw->ad_tex[rw->ad_cur].t, ad_slot, 0, ad_wht) == 1);
          printf("win_vbuf: adaptive-stream-step bgL black=%u -> white=%u settle=%.3f\n",
                 ad_blk[3], ad_wht[3], rw->ad_slots[ad_slot].settle_left);
          CHECK(ad_blk[3] < 30 && ad_wht[3] > 200);

          // Stale atlas overwrite returns -1 from real mb_render_adaptive_step(0).
          test_stream_hooks[0].seq = 3ULL;
          mb_render_stream_presented(1);
          uint64_t saved_ow = g_atlas_overwrite_seq;
          g_atlas_overwrite_seq = saved_ow + 1ULL;
          CHECK(mb_render_adaptive_step(0) == -1);
          g_atlas_overwrite_seq = saved_ow;
        }
        rw->stream_glass_n = 0;
        rw->stream_glass_dirty_mask = 0;
        rw->ad_settling = 0;
        mb_render_adaptive_reset();
        test_stream_hooks_reset();
      }
      if (blk_srv) blk_srv->Release();
      if (wht_srv) wht_srv->Release();
      if (blk_tex) blk_tex->Release();
      if (wht_tex) wht_tex->Release();
    }
    free(blk);
    free(wht);
  }

  // Clean up mock swapchain/dcomp before mb_render_forget(1).
  mb_render_use(1);
  dtarget = NULL;
  chain = NULL;
  dcomp = saved_dcomp;
  flip_chain = saved_flip;
  mb_render_forget(1);
  if (w1_tex) w1_tex->Release();
  mb_render_use(0);
  dtarget = NULL;
  chain = NULL;

  // 19. Partial redraws cull on the CPU what cannot reach their parts and draw the same pixels as a whole frame.
  test_partial_redraw_cull();
  test_bare_veil_donor();
  test_clear_surface_layer_isolation();
  test_ensure_ad_tex_partial();
  test_blur_py_keeps_layers();
  test_donor_survives_glass_free();

  // 20. Layered video streams under kind == 9 holes composite into glass captures before blur.
  test_stream_hole_glass_blur();

  // 21. Glass captures kept in slots, shown again with the same pixels, made again as what they are of changes;
  //     never kept over streams, native views or layers; compact copies; the 64 MB budget.
  test_glass_slots();

  // 22. Glyph uploads queued and put in per shelf strip; the GPU's time from the timestamp query ring.
  test_atlas_flush_and_gpu_time();

  // 23. Wave G3: DXGI_PRESENT_DO_NOT_WAIT bounded retries on DXGI_ERROR_WAS_STILL_DRAWING,
  //     DXGI_ERROR_DEVICE_REMOVED / DXGI_ERROR_DEVICE_RESET full WARP teardown + rebuild + cross-TU notifications,
  //     mb_render_device_acquire ref/gen safety, and exponential rebuild backoff curve.
  {
    CHECK(win_dev_backoff_ms(0) == 0);
    CHECK(win_dev_backoff_ms(1) == 100);
    CHECK(win_dev_backoff_ms(2) == 200);
    CHECK(win_dev_backoff_ms(3) == 400);
    CHECK(win_dev_backoff_ms(4) == 800);
    CHECK(win_dev_backoff_ms(5) == 1600);
    CHECK(win_dev_backoff_ms(6) == 2000);
    CHECK(win_dev_backoff_ms(10) == 2000);

    // 23a. Device acquire returns AddRef'd device + current generation; gen advances across teardown/rebuild.
    uint64_t g0 = 0;
    ID3D11Device *acq = (ID3D11Device *)mb_render_device_acquire(&g0);
    CHECK(acq != NULL && acq == dev && g0 > 0 && g0 == mb_render_device_gen());
    if (acq) acq->Release();

    // 23b. Transient DXGI_ERROR_WAS_STILL_DRAWING (2 times then S_OK): succeeds via bounded high-res retry with 0 drops.
    FakeSwapChain1 sc_res;
    IDCompositionDevice *prev_dc = dcomp;
    int prev_fl = flip_chain;
    dcomp = (IDCompositionDevice *)1;
    flip_chain = 1;
    mb_render_use(0);
    dtarget = (IDCompositionTarget *)1;
    chain = &sc_res;
    rw->shown_ok = 0;
    rw->swap_needs_full = 1;
    int32_t drops0 = mb_host_frames_dropped();
    sc_res.persist_hr = DXGI_ERROR_WAS_STILL_DRAWING;
    sc_res.persist_count = 2;
    CHECK(mb_render_present_opts(inst, 4, 0.2, 0.3, 0.4, 0) == 1);
    CHECK((sc_res.last_present_flags & DXGI_PRESENT_DO_NOT_WAIT) != 0);
    CHECK(sc_res.present_full_calls == 3);
    CHECK(mb_host_frames_dropped() == drops0);

    // 23c. Sustained DXGI_ERROR_WAS_STILL_DRAWING (all 3 attempts): use distinct bg so same_as_shown does not skip;
    //      drops cleanly, increments frames_dropped, preserves canvas_ok == 1 (no re-encode storm under saturation),
    //      sets swap_needs_full == 1 (so retry is not skipped), and schedules non-blocking 16ms wake_after.
    cached_refresh_ms = 16.67;
    cached_refresh_at_ms = GetTickCount64();
    int wake0 = test_wake_after_calls;
    sc_res.persist_hr = DXGI_ERROR_WAS_STILL_DRAWING;
    sc_res.persist_count = 10;
    CHECK(mb_render_present_opts(inst, 4, 0.25, 0.35, 0.45, 0) == 0);
    CHECK(mb_host_frames_dropped() == drops0 + 1);
    CHECK(mb_render_last_presented(0) == 0 && rw->swap_needs_full == 1 && canvas_ok == 1 && rw->shown_ok == 1);
    CHECK(test_wake_after_calls == wake0 + 1 && test_last_wake_ms == 16.0 && pace_owed == 0);
    sc_res.persist_count = 0;
    // Next present with the SAME scene must NOT be skipped by same_as_shown (swap_needs_full == 1),
    // must skip submit()/CopyResource (zero GPU pileup!), and succeed cleanly while keeping canvas_ok == 1.
    int calls_before_retry = sc_res.present_full_calls + sc_res.present1_calls;
    uint32_t submits_before_retry = submit_total_calls;
    CHECK(rw->present_pending == 1 && rw->present_drop_streak == 1);
    CHECK(mb_render_present_owed((int)(rw - render_wins)) == 1);
    force_fence_busy_count = 1;
    CHECK(mb_render_present_opts(inst, 4, 0.25, 0.35, 0.45, 0) == 1);
    CHECK(force_fence_busy_count == 1);  // unchanged retry bypasses GPU-busy gate and goes straight to Present
    force_fence_busy_count = 0;
    CHECK(submit_total_calls == submits_before_retry);  // zero re-submit/CopyResource on unchanged retry!
    CHECK((sc_res.present_full_calls + sc_res.present1_calls) == calls_before_retry + 1);
    CHECK(rw->swap_needs_full == 0 && canvas_ok == 1 && rw->present_pending == 0 && rw->present_drop_streak == 0);
    CHECK(mb_render_present_owed((int)(rw - render_wins)) == 0);

    // 23c1. Embed mode Present: sync_interval=0, DXGI_PRESENT_DO_NOT_WAIT, single attempt (0 UI sleep),
    //       even with must_present=1; WAS_STILL_DRAWING sets present_pending=1 and recovers on retry with 0 submits.
    mb_render_set_embed_mode(1);
    int em_calls0 = sc_res.present_full_calls + sc_res.present1_calls;
    sc_res.persist_hr = DXGI_ERROR_WAS_STILL_DRAWING;
    sc_res.persist_count = 5;
    CHECK(mb_render_present_opts(inst, 4, 0.28, 0.38, 0.48, 1) == 0);
    CHECK((sc_res.present_full_calls + sc_res.present1_calls) == em_calls0 + 1);
    CHECK(sc_res.last_sync_interval == 0);
    CHECK((sc_res.last_present_flags & DXGI_PRESENT_DO_NOT_WAIT) != 0);
    CHECK(rw->present_pending == 1 && rw->swap_needs_full == 1 && canvas_ok == 1);
    sc_res.persist_count = 0;
    uint32_t em_submits0 = submit_total_calls;
    CHECK(mb_render_present_opts(inst, 4, 0.28, 0.38, 0.48, 0) == 1);
    CHECK(sc_res.last_sync_interval == 0);
    CHECK(submit_total_calls == em_submits0);
    CHECK(rw->present_pending == 0 && rw->swap_needs_full == 0 && rw->present_drop_streak == 0);
    // Embed mode adaptive step must also use sync_interval=0 and max_attempts=1 (0 UI sleeps on WAS_STILL_DRAWING).
    rw->ad_settling = 1;
    rw->ad_slots[0].active = 1;
    rw->ad_slots[0].settle_left = 0.25;
    rw->ad_slots[0].cx = 32.0f;
    rw->ad_slots[0].cy = 32.0f;
    rw->ad_slots[0].hx = 16.0f;
    rw->ad_slots[0].hy = 16.0f;
    int ad_em_calls0 = sc_res.present_full_calls + sc_res.present1_calls;
    // (the frames before drawn: a step is held while the window has as many in flight as it may, win_flight.h; this
    // case is the Present's flags, not the hold)
    CHECK(fence_drain(rw) == 1);
    sc_res.persist_hr = DXGI_ERROR_WAS_STILL_DRAWING;
    sc_res.persist_count = 5;
    CHECK(mb_render_adaptive_step(0) == 0);
    CHECK((sc_res.present_full_calls + sc_res.present1_calls) == ad_em_calls0 + 1);
    CHECK(sc_res.last_sync_interval == 0);
    CHECK((sc_res.last_present_flags & DXGI_PRESENT_DO_NOT_WAIT) != 0);
    CHECK(rw->present_pending == 1);
    sc_res.persist_count = 0;
    rw->ad_settling = 0;
    rw->ad_slots[0].active = 0;
    rw->present_pending = 0;
    rw->present_drop_streak = 0;
    rw->present_backoff_until_ms = 0.0;
    mb_render_set_embed_mode(0);

    // 23c1b. A held window's frame (must_present 1) on a desktop window of its own (not embedded): DO_NOT_WAIT too, so
    //        a compositor slow to take it never holds the window's thread in Present (the window stays cloaked and
    //        its frame is kept); presented again with zero submit() once the backoff is past, the compositor's beat
    //        then owed (pace_must_flush) before the window is uncloaked. must_present 2 (present_now) still waits.
    {
      CHECK(embed_mode_render == 0);
      cached_refresh_ms = 16.67;
      cached_refresh_at_ms = GetTickCount64();
      double st[3] = {-1.0, -1.0, -1.0};
      int hw_wake0 = test_wake_after_calls;
      int hw_calls0 = sc_res.present_full_calls + sc_res.present1_calls;
      uint32_t hw_sub0 = submit_total_calls;
      pace_owed = 0;
      pace_must_flush = 0;
      sc_res.persist_hr = DXGI_ERROR_WAS_STILL_DRAWING;
      sc_res.persist_count = 10;
      CHECK(mb_render_present_opts(inst, 4, 0.31, 0.41, 0.51, 1) == 0);
      CHECK((sc_res.last_present_flags & DXGI_PRESENT_DO_NOT_WAIT) != 0 && sc_res.last_sync_interval == 1);
      CHECK((sc_res.present_full_calls + sc_res.present1_calls) == hw_calls0 + 3);  // bounded, never blocking
      CHECK(submit_total_calls == hw_sub0 + 1);
      CHECK(mb_render_last_presented(0) == 0 && rw->present_pending == 1 && canvas_ok == 1 && rw->shown_ok == 1);
      CHECK(rw->swap_needs_full == 1 && rw->present_drop_streak == 1);
      CHECK(test_wake_after_calls == hw_wake0 + 1 && pace_owed == 0 && pace_must_flush == 0);
      CHECK(mb_render_present_backed_off(0) == 1);
      // (its parts told though it was refused: drawn, called, nothing committed)
      CHECK(mb_host_present_stages(st) == 1 && st[0] >= 0.0 && st[1] >= 0.0 && st[2] == 0.0);
      CHECK(mb_host_present_stages(st) == 0);
      // Inside the backoff (streak 2): the same held frame waits for it (no submit, no Present, a wake at its end),
      // never presented again at each beat; nothing of it told. A view placed meanwhile (its commit asked with the
      // next frame presented, mb_render_commit_with_frame) is not committed by a frame refused.
      sc_res.persist_count = 0;
      mb_render_commit_with_frame();
      CHECK(rw->commit_owed == 1);
      int hw_commits0 = dcomp_commit_calls;
      rw->present_drop_streak = 2;
      rw->present_backoff_until_ms = win_now_qpc_ms() + 5000.0;
      int hw_calls1 = sc_res.present_full_calls + sc_res.present1_calls;
      int hw_wake1 = test_wake_after_calls;
      CHECK(mb_render_present_opts(inst, 4, 0.31, 0.41, 0.51, 1) == 0);
      CHECK((sc_res.present_full_calls + sc_res.present1_calls) == hw_calls1);
      CHECK(submit_total_calls == hw_sub0 + 1);
      CHECK(test_wake_after_calls == hw_wake1 + 1 && test_last_wake_ms > 1000.0);
      CHECK(rw->present_pending == 1 && pace_owed == 0 && mb_render_present_backed_off(0) == 1);
      CHECK(mb_render_present_backoff_rem_ms(0) > 1000.0);
      CHECK(dcomp_commit_calls == hw_commits0 && rw->commit_owed == 1);
      CHECK(mb_host_present_stages(st) == 0);
      // The backoff past: the same held frame presented again at once, zero submit()/CopyResource, one DO_NOT_WAIT
      // Present, the compositor's beat owed and flushed before the reveal; a commit owed meanwhile (a view placed, a
      // window brought back from a trim) goes with it rather than drawing the frame again.
      rw->present_backoff_until_ms = 0.0;
      CHECK(mb_render_present_backoff_rem_ms(0) == 0.0);
      CHECK(mb_render_present_opts(inst, 4, 0.31, 0.41, 0.51, 1) == 1);
      CHECK(rw->commit_owed == 0 && mb_render_present_backed_off(0) == 0);
      CHECK(dcomp_commit_calls == hw_commits0 + 1);  // (the view's commit with the frame, once)
      CHECK(submit_total_calls == hw_sub0 + 1);
      CHECK((sc_res.present_full_calls + sc_res.present1_calls) == hw_calls1 + 1);
      CHECK((sc_res.last_present_flags & DXGI_PRESENT_DO_NOT_WAIT) != 0);
      CHECK(mb_render_last_presented(0) == 1 && pace_owed == 1 && pace_must_flush == 1);
      CHECK(rw->present_pending == 0 && rw->present_drop_streak == 0 && rw->swap_needs_full == 0 && canvas_ok == 1);
      CHECK(mb_host_present_stages(st) == 1 && st[0] == 0.0 && st[1] >= 0.0 && st[2] >= 0.0);
      // Nothing pending: an identical held frame is still drawn and presented, never let go as the one shown (16).
      pace_owed = 0;
      pace_must_flush = 0;
      int hw_calls2 = sc_res.present_full_calls + sc_res.present1_calls;
      CHECK(mb_render_present_opts(inst, 4, 0.31, 0.41, 0.51, 1) == 1);
      CHECK(submit_total_calls == hw_sub0 + 2);
      CHECK((sc_res.present_full_calls + sc_res.present1_calls) == hw_calls2 + 1);
      CHECK(pace_must_flush == 1);
      // must_present 2 (the app's present_now): presented waiting (flags 0), as before.
      pace_owed = 0;
      pace_must_flush = 0;
      CHECK(mb_render_present_opts(inst, 4, 0.32, 0.42, 0.52, 2) == 1);
      CHECK(sc_res.last_present_flags == 0 && pace_must_flush == 1);
      // A held frame that changed, inside the backoff: no submit piled onto the device, no Present, a wake at its end
      // (the window kept cloaked meanwhile); must_present 2 is never held so.
      pace_owed = 0;
      pace_must_flush = 0;
      rw->present_drop_streak = 2;
      rw->present_backoff_until_ms = win_now_qpc_ms() + 5000.0;
      uint32_t hw_sub3 = submit_total_calls;
      int hw_calls3 = sc_res.present_full_calls + sc_res.present1_calls;
      int hw_wake3 = test_wake_after_calls;
      CHECK(mb_render_present_opts(inst, 4, 0.34, 0.42, 0.52, 1) == 0);
      CHECK(submit_total_calls == hw_sub3 && (sc_res.present_full_calls + sc_res.present1_calls) == hw_calls3);
      CHECK(test_wake_after_calls == hw_wake3 + 1 && pace_owed == 0 && pace_must_flush == 0);
      CHECK(mb_render_present_backed_off(0) == 1);
      CHECK(mb_host_present_stages(st) == 0);
      CHECK(mb_render_present_opts(inst, 4, 0.35, 0.42, 0.52, 2) == 1);
      CHECK(submit_total_calls == hw_sub3 + 1 && sc_res.last_present_flags == 0);
      win_present_retry_reset(rw);
      // A present begun that never reaches the renderer (win_app.c mb_host_present): the frame before's parts gone.
      CHECK(mb_render_present_opts(inst, 4, 0.33, 0.42, 0.52, 0) == 1);
      mb_render_clear_present_stages();
      CHECK(mb_host_present_stages(st) == 0);
      pace_owed = 0;
      pace_must_flush = 0;

      // The host's side (win_reveal.h, as win_app.c mb_host_present, its loops and frames_round drive it), on the
      // host's clock alone (`now`: virtual here): a held window's frame refused for the compositor being busy keeps
      // the window cloaked, uses no fast retry and asks no frame; its deadline (`until`, the renderer's backoff read
      // once as the present returns) holds it back from the rounds till a pass of the loop finds it met. So:
      // - no round waits for the compositor's beat for it, even past its deadline within the round, settling, or an
      //   animation asking its next frame (no DwmFlush), while a window beside it goes on;
      // - an early wake (the renderer's, met) leaves it held and the loop's wait ends at the deadline, at once where
      //   that is past; an embedded run's timer is kept for it, never killed;
      // - met, its kept frame is asked, presented, the beat owed, the window uncloaked.
      // A submit refused (Map(vbuf) out of memory) is no backoff: fast retried as before (16b).
      {
        int held = 1, w0r = 0, tshow = 0, wshown = 1, retries = 0, want = 0, sub = 0, pres = 0, deferred = 0;
        double paced_at = -1.0, margin = 0.0, uncloak_at = -1.0, until = 0.0;
        mb_win_cloak_fn cloak_ok = [](void *, int) -> int { return 1; };
        win_present_retry_reset(rw);
        sc_res.persist_hr = DXGI_ERROR_WAS_STILL_DRAWING;
        sc_res.persist_count = 10;
        int mp = mb_win_must_present(held, 0, w0r, tshow, wshown);
        CHECK(mp == 1);
        int ok = mb_render_present_opts(inst, 4, 0.36, 0.42, 0.52, mp);
        int bo = !ok && mb_render_present_backed_off(0);
        double rem = bo ? mb_render_present_backoff_rem_ms(0) : 0.0;
        CHECK(ok == 0 && bo == 1 && rem >= 0.0);
        double now = 5000.0;
        mb_win_on_present_result_ex(mp, ok, bo, rem, mb_render_last_presented(0), 0, 0, 128.0, 128.0, now, &held,
                                    &w0r, &sub, &pres, &retries, &want, &paced_at, &margin, &until);
        CHECK(held == 1 && want == 0 && retries == 0 && paced_at < 0.0 && sub == 0);
        CHECK(until > 0.0 && until == now + rem);
        CHECK(pace_owed == 0 && pace_must_flush == 0);
        // (a backoff already past as it is read still holds the window back for the rest of the round)
        {
          double u0 = 0.0;
          int h0 = 1, r0 = 0, wa0 = 0, s0 = 0, p0 = 0, w00 = 0;
          double pa0 = -1.0, m0 = 0.0;
          mb_win_on_present_result_ex(1, 0, 1, 0.0, 0, 0, 0, 128.0, 128.0, 0.0, &h0, &w00, &s0, &p0, &r0, &wa0, &pa0,
                                      &m0, &u0);
          CHECK(u0 > 0.0 && wa0 == 0 && r0 == 0 && mb_win_present_held_back(1, u0) == 1);
        }
        // (the deadline as a longer backoff puts it, whatever the machine's speed)
        until = now + 50.0;
        // The round goes on, its clock past the deadline (a callback's time), the window's glass settling and an
        // animation asking its next frame: still held back, no beat waited for it; a window beside it goes on.
        rw->ad_settling = 1;
        want = 1;
        int hb = mb_win_present_held_back(mb_win_must_present(held, 0, w0r, tshow, wshown), until);
        CHECK(hb == 1);
        int wants0 = mb_win_window_wants_round(want, mb_win_should_step_adaptive(mb_render_adaptive_settling(0), 0), hb);
        CHECK(wants0 == 0);
        CHECK(mb_win_should_pace_skipped(1, 0, wants0) == 0);
        CHECK(mb_win_window_wants_round(1, 0, mb_win_present_held_back(mb_win_must_present(0, 0, 0, 0, 1), 0.0)) == 1);
        CHECK(pace_owed == 0 && pace_must_flush == 0 && held == 1);
        // An early wake (the renderer's own, met: its frame asked) before the deadline: the pass keeps it standing;
        // the round skips the window; the loop's wait is no later than the deadline.
        double now1 = now + 1.0;
        CHECK(mb_win_backoff_tick(now1, 1, 0, &until, &want, &deferred) == 1 && until == now + 50.0);
        CHECK(mb_win_window_wants_round(want, 0, mb_win_present_held_back(1, until)) == 0);
        double next_wake = -1.0;
        if (until > 0.0 && (next_wake < 0.0 || until < next_wake)) next_wake = until;
        CHECK(next_wake == until);
        // (the clock read for the wait already past it: no wait, back to the pass at once)
        double now2 = until + 0.5;
        CHECK(next_wake - now2 <= 0.0);
        // An embedded run: the deadline folded into the window's own (embed_deadlines) keeps the timer armed with no
        // other wake, fence or message; without it the timer would be killed.
        {
          MbWinEmbedSched es;
          mb_win_embed_sched_reset(&es);
          int live[2] = {1, 1};
          double paced[2] = {-1.0, until};
          unsigned int delay = 0u;
          CHECK(mb_win_embed_plan_timer_paced(&es, 0, now1, -1.0, paced, live, 2, 0, 16u, &delay) > 0 && delay > 0u);
          double none[2] = {-1.0, -1.0};
          CHECK(mb_win_embed_plan_timer_paced(&es, 0, now1, -1.0, none, live, 2, 0, 16u, &delay) < 0);
        }
        // Met at the next pass: cleared, its frame asked, no longer held back; drawn, presented with no submit, the
        // beat owed and flushed before the reveal, the window uncloaked.
        CHECK(mb_win_backoff_tick(now2, 1, 0, &until, &want, &deferred) == 0 && until == 0.0 && want == 1);
        CHECK(mb_win_present_held_back(1, until) == 0 && mb_win_window_wants_round(want, 0, 0) == 1);
        rw->ad_settling = 0;
        rw->present_backoff_until_ms = 0.0;
        sc_res.persist_count = 0;
        fence_clear(rw);
        uint32_t sm_sub = submit_total_calls;
        want = 0;  // (draw_frame takes it)
        mp = mb_win_must_present(held, 0, w0r, tshow, wshown);
        CHECK(mp == 1);
        ok = mb_render_present_opts(inst, 4, 0.36, 0.42, 0.52, mp);
        bo = !ok && mb_render_present_backed_off(0);
        CHECK(ok == 1 && bo == 0 && submit_total_calls == sm_sub);
        mb_win_on_present_result_ex(mp, ok, bo, 0.0, mb_render_last_presented(0), 0, 0, 128.0, 128.0, now2, &held,
                                    &w0r, &sub, &pres, &retries, &want, &paced_at, &margin, &until);
        CHECK(held == 2 && want == 0 && retries == 0 && sub == 1 && until == 0.0);
        CHECK(pace_owed == 1 && pace_must_flush == 1);
        CHECK(mb_win_held_shown_step((void *)1, &held, 0, now2 + 20.0, &uncloak_at, &paced_at, &margin, cloak_ok) == 1);
        CHECK(held == 0);
        pace_owed = 0;
        pace_must_flush = 0;
        // A deadline of a window gone away: dropped, its frame deferred; of one that no longer must present: dropped.
        until = 7000.0;
        deferred = 0;
        CHECK(mb_win_backoff_tick(6000.0, 1, 1, &until, &want, &deferred) == 0 && until == 0.0 && deferred == 1);
        until = 7000.0;
        CHECK(mb_win_backoff_tick(6000.0, 0, 0, &until, &want, &deferred) == 0 && until == 0.0);
        // a submit refused: not a backoff, fast retried at once
        held = 1;
        retries = 0;
        want = 0;
        fail_map_vbuf_count = 1;
        ok = mb_render_present_opts(inst, 4, 0.37, 0.42, 0.52, 1);
        bo = !ok && mb_render_present_backed_off(0);
        CHECK(ok == 0 && bo == 0);
        mb_win_on_present_result_ex(1, ok, bo, 0.0, mb_render_last_presented(0), 0, 0, 128.0, 128.0, 5200.0, &held,
                                    &w0r, &sub, &pres, &retries, &want, &paced_at, &margin, &until);
        CHECK(held == 1 && want == 1 && retries == 1 && until == 0.0);
        CHECK(mb_render_present_opts(inst, 4, 0.37, 0.42, 0.52, 1) == 1);
        pace_owed = 0;
        pace_must_flush = 0;
      }
    }

    // 23c2. Sustained saturation backoff spiral guard + real GetData == S_FALSE GPU-busy gate:
    //       1) Pure backoff curve: 16 -> 32 -> 64 -> 100ms cap.
    //       2) Streak 1 -> streak 2 unchanged retry skips submit(), uses single DO_NOT_WAIT attempt, escalates wake to 32ms.
    //       3) During streak >= 2 backoff window, an early unchanged wake skips submit() & Present() without inflating drops,
    //          while a CHANGED scene skips submit(), preserves canvas_ok/shown_ok, marks dirty_whole when unspecified/bg changed,
    //          and does NOT inflate win_frames_dropped on intermediate cooldown wakes.
    //       4) When backoff expires while GPU event query still returns S_FALSE, gates submit(), counts +1 genuine busy drop,
    //          and escalates streak 2 -> 3 (64ms).
    //       5) Once backoff expires and GPU drains, scene submits cleanly and resets streak/backoff/busy to 0.
    CHECK(win_device_max_frame_latency(0) == 2u);
    CHECK(win_device_max_frame_latency(1) == 1u);
    CHECK(win_adapter_is_software(NULL) == 1);
    CHECK(win_present_backoff_for_period_ms(1, 16.67, 1) == 16.0);
    CHECK(win_present_backoff_for_period_ms(2, 16.67, 1) == 32.0);
    CHECK(win_present_backoff_for_period_ms(3, 16.67, 1) == 64.0);
    CHECK(win_present_backoff_for_period_ms(4, 16.67, 1) == 100.0);
    CHECK(win_present_backoff_for_period_ms(10, 16.67, 1) == 100.0);
    CHECK(fabs(win_present_backoff_for_period_ms(1, 6.94, 1) - 6.94) < 0.01);
    CHECK(fabs(win_present_backoff_for_period_ms(2, 6.94, 1) - 13.88) < 0.01);
    CHECK(fabs(win_present_backoff_for_period_ms(3, 6.94, 1) - 27.76) < 0.01);
    CHECK(win_present_backoff_for_period_ms(4, 6.94, 1) == 100.0);
    // When GPU is already idle (compositor/DWM stall only), 144Hz backoff stays capped at 4 beats (27.76ms), never 100ms.
    CHECK(fabs(win_present_backoff_for_period_ms(4, 6.94, 0) - 27.76) < 0.01);
    CHECK(fabs(win_present_backoff_for_period_ms(10, 6.94, 0) - 27.76) < 0.01);
    cached_refresh_ms = 16.67;
    cached_refresh_at_ms = GetTickCount64();
    // The early wakes below are inside one refresh beat, even if WARP or CI
    // suspends the test thread between calls.
    test_present_time_ms = 10000.0;
    int32_t sd_drops0 = mb_host_frames_dropped();
    sc_res.persist_hr = DXGI_ERROR_WAS_STILL_DRAWING;
    sc_res.persist_count = 20;
    CHECK(mb_render_present_opts(inst, 4, 0.26, 0.35, 0.45, 0) == 0);  // streak 1 (16ms)
    CHECK(rw->present_drop_streak == 1 && rw->present_pending == 1 && test_last_wake_ms == 16.0);
    // Early wake BEFORE streak-1 deadline while GPU is already idle (gpu_busy == 0):
    // neither unchanged retry nor changed-scene retry may escalate streak 1 -> 2 or inflate drops.
    rw->present_backoff_until_ms = win_now_qpc_ms() + 5000.0;
    fence_clear(rw);
    CHECK(mb_render_present_opts(inst, 4, 0.26, 0.35, 0.45, 0) == 0);
    CHECK(rw->present_drop_streak == 1 && rw->present_pending == 1);
    CHECK(mb_host_frames_dropped() == sd_drops0 + 1);
    fence_clear(rw);
    CHECK(mb_render_present_opts(inst, 4, 0.265, 0.35, 0.45, 0) == 0);
    CHECK(rw->present_drop_streak == 1 && rw->present_pending == 1);
    CHECK(mb_host_frames_dropped() == sd_drops0 + 1);
    // Now expire streak-1 deadline: unchanged scene retries Present once directly (0 submits), escalates 1 -> 2 (32ms).
    rw->present_backoff_until_ms = 0.0;
    uint32_t sd_sub1 = submit_total_calls;
    int sd_pres1 = sc_res.present_full_calls + sc_res.present1_calls;
    CHECK(mb_render_present_opts(inst, 4, 0.265, 0.35, 0.45, 0) == 0);  // streak 2 (32ms), 0 submits, 1 Present
    CHECK(submit_total_calls == sd_sub1);
    CHECK((sc_res.present_full_calls + sc_res.present1_calls) == sd_pres1 + 1);
    CHECK(rw->present_drop_streak == 2 && rw->present_pending == 1 && test_last_wake_ms == 32.0);
    CHECK(mb_host_frames_dropped() == sd_drops0 + 2);
    // Early unchanged wake inside 32ms backoff: 0 submits, 0 Presents, 0 extra drops.
    rw->present_backoff_until_ms = win_now_qpc_ms() + 5000.0;
    CHECK(mb_render_present_opts(inst, 4, 0.265, 0.35, 0.45, 0) == 0);
    CHECK(submit_total_calls == sd_sub1);
    CHECK((sc_res.present_full_calls + sc_res.present1_calls) == sd_pres1 + 1);
    CHECK(mb_host_frames_dropped() == sd_drops0 + 2);
    // Sub-VBlank changed scene inside backoff: 0 submits, canvas_ok/shown_ok preserved, dirty_whole set, 0 inflated drops.
    CHECK(mb_render_present_opts(inst, 4, 0.27, 0.35, 0.45, 0) == 0);
    CHECK(submit_total_calls == sd_sub1);
    CHECK(canvas_ok == 1 && rw->shown_ok == 1 && rw->present_pending == 0 && rw->swap_needs_full == 1);
    CHECK(dirty_told == 1 && dirty_whole == 1);
    CHECK(mb_host_frames_dropped() == sd_drops0 + 2);
    // 144Hz sub-ms QPC rate-limit check: 2ms elapsed adds 0 drops, 6.94ms (1 beat, <15.6ms GetTickCount64 step) adds +1 drop.
    cached_refresh_ms = 6.94;
    cached_refresh_at_ms = GetTickCount64();
    rw->present_last_drop_ms = win_now_qpc_ms() - 2.0;
    CHECK(mb_render_present_opts(inst, 4, 0.275, 0.35, 0.45, 0) == 0);
    CHECK(submit_total_calls == sd_sub1);
    CHECK(mb_host_frames_dropped() == sd_drops0 + 2);
    rw->present_last_drop_ms = win_now_qpc_ms() - 6.94;
    CHECK(mb_render_present_opts(inst, 4, 0.28, 0.35, 0.45, 0) == 0);
    CHECK(submit_total_calls == sd_sub1);
    CHECK(mb_host_frames_dropped() == sd_drops0 + 3);
    // Immediate follow-up changed scene within the same beat still adds 0 drops.
    CHECK(mb_render_present_opts(inst, 4, 0.29, 0.35, 0.45, 0) == 0);
    CHECK(mb_host_frames_dropped() == sd_drops0 + 3);
    cached_refresh_ms = 16.67;
    cached_refresh_at_ms = GetTickCount64();
    // Streak == 1 early wake before deadline while GPU is still finishing: gates without escalating streak to 2.
    {
      rw->present_drop_streak = 1;
      rw->present_backoff_until_ms = win_now_qpc_ms() + 5000.0;
      rw->present_last_drop_ms = win_now_qpc_ms();
      fence_busy(rw);
      CHECK(mb_render_present_opts(inst, 4, 0.27, 0.35, 0.45, 0) == 0);
      CHECK(submit_total_calls == sd_sub1);
      CHECK(rw->present_drop_streak == 1);
      CHECK(mb_host_frames_dropped() == sd_drops0 + 3);
      rw->present_drop_streak = 2;
    }
    // Backoff expires while the frame before is still drawing (its fence does not map): gates submit(), +1 drop,
    // escalates to streak 3 (64ms).
    rw->present_backoff_until_ms = 0.0;
    fence_busy(rw);
    CHECK(mb_render_present_opts(inst, 4, 0.27, 0.35, 0.45, 0) == 0);
    CHECK(submit_total_calls == sd_sub1);
    CHECK(canvas_ok == 1 && rw->shown_ok == 1 && rw->present_drop_streak == 3 && test_last_wake_ms == 64.0);
    CHECK(mb_host_frames_dropped() == sd_drops0 + 4);
    // Backoff expires & GPU drains (the real fence maps): new scene submits once and clears streak/backoff.
    rw->present_backoff_until_ms = 0.0;
    sc_res.persist_count = 0;
    force_fence_busy_count = 0;
    CHECK(fence_drain(rw) == 1);
    CHECK(mb_render_present_opts(inst, 4, 0.27, 0.35, 0.45, 0) == 1);
    CHECK(submit_total_calls == sd_sub1 + 1);
    CHECK(rw->present_drop_streak == 0 && rw->present_pending == 0 && rw->present_backoff_until_ms == 0);
    CHECK(rw->fence_n == 1 && rw->swap_needs_full == 0 && canvas_ok == 1);  // (the new frame in flight)

    test_present_time_ms = 0.0;
    // 23c3. Partial dirty-rect accumulation across gated frames: two consecutive distinct small dirty rects
    //       gated under backoff keep canvas_ok == 1 and recover via partial redraw of ONLY their union
    //       (last_submit_parts == 2, NOT -1 full-window) with byte-exact pixel parity against a full redraw.
    {
      const int w23 = fb_w, h23 = fb_h;
      float sc_p[3 * MB_INST];
      fill_p0_rect(sc_p + 0 * MB_INST, 10.0, 10.0, 20.0, 20.0, 0.0, 0.35, 0.35, 0.40, 1.0, 0.0);  // rect A
      fill_p0_rect(sc_p + 1 * MB_INST, 76.0, 68.0, 24.0, 24.0, 0.0, 0.35, 0.35, 0.40, 1.0, 0.0);  // rect B
      fill_p0_rect(sc_p + 2 * MB_INST, 42.0, 42.0, 20.0, 20.0, 0.0, 0.15, 0.80, 0.25, 1.0, 0.0);  // rect C (static)
      dirty_told = dirty_whole = dirty_n = 0;
      sc_res.persist_count = 0;
      CHECK(mb_render_present_opts(sc_p, 3, 0.10, 0.15, 0.25, 0) == 1);
      CHECK(canvas_ok == 1 && rw->shown_ok == 1);

      // Enter streak 2 saturation backoff on an unchanged frame (keeping rect A/B/C in canvas).
      sc_p[0 * MB_INST + 8] = 0.36f;
      mb_host_render_dirty(10.0, 10.0, 20.0, 20.0);
      sc_res.persist_hr = DXGI_ERROR_WAS_STILL_DRAWING;
      sc_res.persist_count = 10;
      CHECK(mb_render_present_opts(sc_p, 3, 0.10, 0.15, 0.25, 0) == 0);  // streak 1
      rw->present_backoff_until_ms = 0.0;
      CHECK(mb_render_present_opts(sc_p, 3, 0.10, 0.15, 0.25, 0) == 0);  // streak 2
      CHECK(rw->present_drop_streak == 2 && canvas_ok == 1);
      rw->present_backoff_until_ms = win_now_qpc_ms() + 5000.0;
      uint32_t sub_gate = submit_total_calls;

      // Gated frame 1: change ONLY rect A to bright red.
      fill_p0_rect(sc_p + 0 * MB_INST, 10.0, 10.0, 20.0, 20.0, 0.0, 0.95, 0.08, 0.08, 1.0, 0.0);
      mb_host_render_dirty(10.0, 10.0, 20.0, 20.0);
      CHECK(mb_render_present_opts(sc_p, 3, 0.10, 0.15, 0.25, 0) == 0);
      CHECK(submit_total_calls == sub_gate && canvas_ok == 1 && rw->shown_ok == 1);
      CHECK(dirty_told == 1 && dirty_whole == 0 && dirty_n == 1);

      // Gated frame 2: keep rect A red, change ONLY rect B to bright yellow.
      fill_p0_rect(sc_p + 1 * MB_INST, 76.0, 68.0, 24.0, 24.0, 0.0, 0.95, 0.88, 0.08, 1.0, 0.0);
      mb_host_render_dirty(76.0, 68.0, 24.0, 24.0);
      CHECK(mb_render_present_opts(sc_p, 3, 0.10, 0.15, 0.25, 0) == 0);
      CHECK(submit_total_calls == sub_gate && canvas_ok == 1 && rw->shown_ok == 1);
      CHECK(dirty_told == 1 && dirty_whole == 0 && dirty_n == 2);

      // Recovery frame 3: backoff expires & GPU drains; UI emits empty dirty (0,0,0,0) as frame 3 == frame 2.
      rw->present_backoff_until_ms = 0;
      fence_clear(rw);
      sc_res.persist_count = 0;
      mb_host_render_dirty(0.0, 0.0, 0.0, 0.0);
      CHECK(mb_render_present_opts(sc_p, 3, 0.10, 0.15, 0.25, 0) == 1);
      CHECK(submit_total_calls == sub_gate + 1);
      CHECK(last_submit_parts == 2);  // partial redraw of ONLY {rect A, rect B}, NOT -1 full-window!
      uint8_t *px_partial = read_offscreen_bgra(w23, h23);
      CHECK(px_partial != NULL);

      // Reference full-window redraw of the exact same final scene: pixels must match byte-for-byte.
      canvas_ok = 0;
      rw->shown_ok = 0;
      rw->swap_needs_full = 1;
      dirty_told = dirty_whole = dirty_n = 0;
      CHECK(mb_render_present_opts(sc_p, 3, 0.10, 0.15, 0.25, 0) == 1);
      CHECK(last_submit_parts == -1);
      uint8_t *px_full = read_offscreen_bgra(w23, h23);
      CHECK(px_full != NULL);
      if (px_partial && px_full) {
        CHECK(memcmp(px_partial, px_full, (size_t)w23 * (size_t)h23 * 4u) == 0);
        // Spot-check rect A (red), rect B (yellow), rect C (untouched green).
        const uint8_t *pA = px_partial + (20 * w23 + 20) * 4;
        const uint8_t *pB = px_partial + (80 * w23 + 88) * 4;
        const uint8_t *pC = px_partial + (52 * w23 + 52) * 4;
        CHECK(pA[2] > 220 && pA[1] < 40 && pA[0] < 40);
        CHECK(pB[2] > 220 && pB[1] > 200 && pB[0] < 40);
        CHECK(pC[1] > 180 && pC[2] < 60);
      }
      free(px_partial);
      free(px_full);
    }

    // 23c8. A window's frames in flight (win_flight.h). Each present marks a fence (one pixel of its swap chain buffer
    //       copied into a 1x1 staging texture) that maps once the device has drawn the frame; a frame whose Present
    //       is refused is in flight all the same. mb_render_flight_full: one in flight is full on a software adapter,
    //       two on a GPU. A fence that never maps is let go of at its limit (counted), and the window's frames go on,
    //       its next change drawn (liveness). A closed window's resources are kept with a fence and let go of once it
    //       maps, with no limit, and nothing that draws frames waits for them.
    {
      const int w28 = fb_w, h28 = fb_h;
      int flip_was = flip_chain, soft_was = render_software;
      flip_chain = 1;
      float sc_q[2 * MB_INST];
      fill_p0_rect(sc_q + 0 * MB_INST, 10.0, 10.0, 20.0, 20.0, 0.0, 0.35, 0.35, 0.40, 1.0, 0.0);  // rect A
      fill_p0_rect(sc_q + 1 * MB_INST, 60.0, 60.0, 20.0, 20.0, 0.0, 0.15, 0.80, 0.25, 1.0, 0.0);  // rect B (static)
      sc_res.persist_count = 0;
      win_present_retry_reset(rw);
      dirty_told = dirty_whole = dirty_n = 0;
      force_fence_busy_count = 0;
      CHECK(fence_drain(rw) == 1);
      int cp = 0, cr = 0, cl = 0, cn = 0;
      mb_render_flight_counts(&cp, &cr, &cl, &cn);  // (counts since the cases before, put back to none)
      CHECK(mb_render_present_opts(sc_q, 2, 0.10, 0.15, 0.25, 0) == 1);
      CHECK(rw->fence_n == 1 && rw->fence_stg[rw->fence_head] != NULL);
      render_software = 1;
      force_fence_busy_count = 1;
      CHECK(mb_render_flight_full(0) == 1);  // one in flight: full on a software adapter
      render_software = 0;
      force_fence_busy_count = 1;
      CHECK(mb_render_flight_full(0) == 0);  // a GPU's room for a second
      force_fence_busy_count = 0;
      CHECK(fence_drain(rw) == 1);  // the real fence maps once drawn
      render_software = 1;
      CHECK(mb_render_flight_full(0) == 0);
      // A GPU's two in flight: full.
      render_software = 0;
      fill_p0_rect(sc_q + 0 * MB_INST, 10.0, 10.0, 20.0, 20.0, 0.0, 0.36, 0.35, 0.40, 1.0, 0.0);
      mb_host_render_dirty(10.0, 10.0, 20.0, 20.0);
      CHECK(mb_render_present_opts(sc_q, 2, 0.10, 0.15, 0.25, 0) == 1);
      fill_p0_rect(sc_q + 0 * MB_INST, 10.0, 10.0, 20.0, 20.0, 0.0, 0.37, 0.35, 0.40, 1.0, 0.0);
      mb_host_render_dirty(10.0, 10.0, 20.0, 20.0);
      CHECK(mb_render_present_opts(sc_q, 2, 0.10, 0.15, 0.25, 0) == 1);
      CHECK(rw->fence_n == 2);
      force_fence_busy_count = 1;
      CHECK(mb_render_flight_full(0) == 1);
      force_fence_busy_count = 0;
      CHECK(fence_drain(rw) == 1);
      // A refused Present: its frame drawn all the same, in flight, and drawn by the device without a Present.
      sc_res.persist_hr = DXGI_ERROR_WAS_STILL_DRAWING;
      sc_res.persist_count = 10;
      fill_p0_rect(sc_q + 0 * MB_INST, 10.0, 10.0, 20.0, 20.0, 0.0, 0.38, 0.35, 0.40, 1.0, 0.0);
      mb_host_render_dirty(10.0, 10.0, 20.0, 20.0);
      force_fence_busy_count = 1000;  // (however fast the device)
      CHECK(mb_render_present_opts(sc_q, 2, 0.10, 0.15, 0.25, 0) == 0);
      CHECK(rw->fence_n == 1);
      force_fence_busy_count = 0;
      CHECK(fence_drain(rw) == 1);
      sc_res.persist_count = 0;
      win_present_retry_reset(rw);
      mb_render_flight_counts(&cp, &cr, &cl, &cn);
      CHECK(cp == 3 && cr >= 1 && cl == 0 && cn == 0);
      // Liveness: a fence that never maps is let go of at its limit, and the next change is drawn.
      win_fence_limit_ms = 50.0;
      test_present_time_ms = 30000.0;
      canvas_ok = 0;
      rw->shown_ok = 0;
      rw->swap_needs_full = 1;
      dirty_told = dirty_whole = dirty_n = 0;
      fill_p0_rect(sc_q + 0 * MB_INST, 10.0, 10.0, 20.0, 20.0, 0.0, 0.35, 0.35, 0.40, 1.0, 0.0);
      CHECK(mb_render_present_opts(sc_q, 2, 0.10, 0.15, 0.25, 0) == 1);
      CHECK(rw->fence_n == 1 && rw->fence_at[rw->fence_head] == 30000.0);
      render_software = 1;
      force_fence_busy_count = 1000;
      test_present_time_ms = 30049.0;
      CHECK(mb_render_flight_full(0) == 1);
      // (the loop's own ask, held or away alike: by when a fence reaches its limit, then every window asked; nothing
      // of the window's own asked here)
      CHECK(mb_render_flight_limit_in_ms() == 1.0);
      test_present_time_ms = 30050.0;
      CHECK(mb_render_flight_limit_in_ms() == 0.0);
      mb_render_flight_ask_all();
      CHECK(rw->fence_n == 0);  // let go of at its limit
      CHECK(mb_render_flight_limit_in_ms() == -1.0);
      CHECK(mb_render_flight_full(0) == 0);
      mb_render_flight_counts(&cp, &cr, &cl, &cn);
      CHECK(cl == 1);
      uint32_t sub_live = submit_total_calls;
      fill_p0_rect(sc_q + 0 * MB_INST, 10.0, 10.0, 20.0, 20.0, 0.0, 0.95, 0.08, 0.08, 1.0, 0.0);  // rect A to red
      mb_host_render_dirty(10.0, 10.0, 20.0, 20.0);
      CHECK(mb_render_present_opts(sc_q, 2, 0.10, 0.15, 0.25, 0) == 1);
      CHECK(submit_total_calls == sub_live + 1);
      force_fence_busy_count = 0;
      uint8_t *px_live = read_offscreen_bgra(w28, h28);
      CHECK(px_live != NULL);
      if (px_live) {
        const uint8_t *pA = px_live + (20 * w28 + 20) * 4;
        CHECK(pA[2] > 220 && pA[1] < 40 && pA[0] < 40);
      }
      free(px_live);
      // What a fence costs the window's thread on WARP, said (not judged): the 1x1 copy as a frame marks it, and one
      // ask (Map, DO_NOT_WAIT) of a fence the device has drawn.
      {
        test_present_time_ms = 0.0;
        CHECK(fence_drain(rw) == 1);
        LARGE_INTEGER qf, q0, q1;
        QueryPerformanceFrequency(&qf);
        double copy_ms = 0.0, ask_ms = 0.0;
        const int reps = 200;
        for (int i = 0; i < reps; i++) {
          QueryPerformanceCounter(&q0);
          win_fence_mark(rw, 1);
          QueryPerformanceCounter(&q1);
          copy_ms += (double)(q1.QuadPart - q0.QuadPart) * 1000.0 / (double)qf.QuadPart;
          for (int k = 0; k < 5000 && rw->fence_n > 0; k++) {
            QueryPerformanceCounter(&q0);
            int left = win_fence_poll(rw);
            QueryPerformanceCounter(&q1);
            if (left == 0) ask_ms += (double)(q1.QuadPart - q0.QuadPart) * 1000.0 / (double)qf.QuadPart;
            else Sleep(0);
          }
        }
        printf("win_vbuf: fence cost on WARP: mark (1x1 copy + Flush) %.4f ms, ask that maps (Map + Unmap) %.4f ms, mean of %d\n",
               copy_ms / reps, ask_ms / reps, reps);
      }
      // A closed window's resources, on a GPU: kept while the fence says the device is drawing, let go of once it maps.
      if (off_target) {
        render_software = 0;
        ULONG rc0 = off_target->AddRef();
        off_target->Release();
        Grave *g = grave_take();
        off_target->AddRef();
        grave_put(g, off_target);
        g->stg = fence_stg_make(off_target);
        CHECK(g->stg != NULL);
        if (g->stg) fence_copy(g->stg, off_target);
        g->stg_dev = dev;
        g->put_at = win_now_qpc_ms();
        ctx->Flush();
        CHECK(mb_render_graves_kept() == 1);
        force_fence_busy_count = 1;
        mb_render_reap();
        CHECK(mb_render_graves_kept() == 1);
        for (int i = 0; i < 5000 && mb_render_graves_kept(); i++) {
          mb_render_reap();
          if (mb_render_graves_kept()) Sleep(1);
        }
        CHECK(mb_render_graves_kept() == 0);
        ULONG rc1 = off_target->AddRef();
        off_target->Release();
        CHECK(rc1 == rc0);  // let go of
        // No limit, and nothing that draws frames waits for them: a grave whose fence never maps keeps them however
        // long (an hour on), and the windows' frames go on as before, on a GPU and on a software adapter alike.
        g = grave_take();
        off_target->AddRef();
        grave_put(g, off_target);
        g->stg = fence_stg_make(off_target);
        CHECK(g->stg != NULL);
        if (g->stg) fence_copy(g->stg, off_target);
        g->stg_dev = dev;
        g->put_at = 40000.0;
        fence_never_maps = g->stg;
        test_present_time_ms = 40500.0;
        CHECK(mb_render_graves_ask_in_ms(16.0) == 16.0);  // (its first second: asked each beat)
        for (int sw = 0; sw < 2; sw++) {
          render_software = sw;
          test_present_time_ms = 40000.0 + 3600000.0;
          CHECK(fence_drain(rw) == 1);
          mb_render_reap();
          CHECK(mb_render_graves_kept() == 1);
          CHECK(mb_render_flight_full(0) == 0);  // (the window's next frame not held for it)
          CHECK(mb_render_flight_limit_in_ms() == -1.0);  // (nor a wake for it)
          // (asked again a second on, not a beat on, an hour kept: a still process not woken each beat for it)
          CHECK(mb_render_graves_ask_in_ms(16.0) == 1000.0);
          fill_p0_rect(sc_q + 0 * MB_INST, 10.0, 10.0, 20.0, 20.0, 0.0, 0.20, 0.35 + 0.1 * sw, 0.40, 1.0, 0.0);
          mb_host_render_dirty(10.0, 10.0, 20.0, 20.0);
          CHECK(mb_render_present_opts(sc_q, 2, 0.10, 0.15, 0.25, 0) == 1);  // (its frame presented)
          CHECK(rw->fence_n == 1 && mb_render_graves_kept() == 1);
          CHECK(fence_drain(rw) == 1);
          CHECK(mb_render_flight_full(0) == 0);
        }
        render_software = 0;
        test_present_time_ms = 0.0;
        fence_never_maps = NULL;
        for (int i = 0; i < 5000 && mb_render_graves_kept(); i++) {
          mb_render_reap();
          if (mb_render_graves_kept()) Sleep(1);
        }
        CHECK(mb_render_graves_kept() == 0);
        // Eight kept and a ninth closed: the oldest let go of at once, none shared; the rest once their fences map.
        {
          ULONG ev_refs = off_target->AddRef();
          off_target->Release();
          force_fence_busy_count = 1000;
          for (int i = 0; i < MB_GRAVES + 1; i++) {
            Grave *eg = grave_take();
            off_target->AddRef();
            grave_put(eg, off_target);
            eg->stg = fence_stg_make(off_target);
            if (eg->stg) fence_copy(eg->stg, off_target);
            eg->stg_dev = dev;
            eg->put_at = 50000.0 + i;
          }
          CHECK(off_target->AddRef() == ev_refs + MB_GRAVES);  // (eight kept, the oldest let go of: ev_refs is one over)
          off_target->Release();
          force_fence_busy_count = 0;
          ctx->Flush();
          for (int i = 0; i < 5000 && mb_render_graves_kept(); i++) {
            mb_render_reap();
            if (mb_render_graves_kept()) Sleep(1);
          }
          CHECK(mb_render_graves_kept() == 0);
          CHECK(off_target->AddRef() == ev_refs);  // (all let go of)
          off_target->Release();
        }
        // A window closing with a frame in flight hands that frame's fence to its grave (never a fence of its own read
        // then from a swap chain buffer a Present has turned): its canvas and swap chain kept till the fence maps.
        RenderWin *w1 = &render_wins[1];
        ULONG tex_refs = off_target->AddRef();  // (held for the window, as its canvas)
        sc_res.AddRef();
        ULONG sc_refs = sc_res.refs;
        {
          RenderWin *back = rw;
          rw = w1;  // (`canvas` and `chain` name the active window's)
          canvas = off_target;
          chain = &sc_res;
          rw = back;
        }
        w1->fence_stg[0] = fence_stg_make(off_target);
        CHECK(w1->fence_stg[0] != NULL);
        if (w1->fence_stg[0]) fence_copy(w1->fence_stg[0], off_target);
        ctx->Flush();
        w1->fence_dev = dev;
        w1->fence_head = 0;
        w1->fence_n = 1;
        w1->fence_at[0] = win_now_qpc_ms();
        ID3D11Texture2D *handed = w1->fence_stg[0];
        // (this block's dcomp is a stand-in pointer, not a device: none committed as the window goes)
        IDCompositionDevice *dcomp_was = dcomp;
        dcomp = NULL;
        force_fence_busy_count = 1;
        mb_render_forget(1);
        force_fence_busy_count = 0;
        CHECK(mb_render_graves_kept() == 1);
        int handed_kept = 0;
        for (int i = 0; i < MB_GRAVES; i++)
          if (graves[i].stg && graves[i].stg == handed) handed_kept = 1;
        CHECK(handed_kept == 1);
        CHECK(w1->fence_n == 0 && w1->fence_stg[0] == NULL && render_win_chain(w1) == NULL &&
              render_win_canvas(w1) == NULL);
        CHECK(off_target->AddRef() == tex_refs + 1);  // (still held, by the grave)
        off_target->Release();
        CHECK(sc_res.refs == sc_refs);
        for (int i = 0; i < 5000 && mb_render_graves_kept(); i++) {
          mb_render_reap();
          if (mb_render_graves_kept()) Sleep(1);
        }
        CHECK(mb_render_graves_kept() == 0);
        CHECK(off_target->AddRef() == tex_refs);  // (let go of)
        off_target->Release();
        CHECK(sc_res.refs == sc_refs - 1);
        // None of its frames in flight: nothing to wait for, let go of as it closes.
        off_target->AddRef();
        sc_res.AddRef();
        {
          RenderWin *back = rw;
          rw = w1;
          canvas = off_target;
          chain = &sc_res;
          rw = back;
        }
        w1->fence_n = 0;
        mb_render_forget(1);
        dcomp = dcomp_was;
        CHECK(mb_render_graves_kept() == 0);
        CHECK(off_target->AddRef() == tex_refs);
        off_target->Release();
        CHECK(sc_res.refs == sc_refs - 1);
      }
      test_present_time_ms = 0.0;
      win_fence_limit_ms = -1.0;
      CHECK(fence_drain(rw) == 1);
      render_software = soft_was;
      flip_chain = flip_was;
    }

    // 23c4. Bare adaptive text (kind == 7, a[23] < 0, a[6] = who > 0) rewritten by veil_assign() to -(slot + 1):
    //       unchanged retry after WAS_STILL_DRAWING must match via win_inst_same_with_veil() with 0 submits.
    {
      float sc_v[2 * MB_INST];
      fill_p0_rect(sc_v + 0 * MB_INST, 0.0, 0.0, 128.0, 128.0, 0.0, 0.90, 0.92, 0.95, 1.0, 0.0);
      fill_p0_rect(sc_v + 1 * MB_INST, 12.0, 12.0, 16.0, 16.0, 7.0, 0.10, 0.10, 0.12, 1.0, 0.0);
      sc_v[1 * MB_INST + 6] = 17.0f;
      sc_v[1 * MB_INST + 14] = 16.0f;
      sc_v[1 * MB_INST + 15] = 16.0f;
      sc_v[1 * MB_INST + 21] = 20.0f;
      sc_v[1 * MB_INST + 22] = 20.0f;
      sc_v[1 * MB_INST + 23] = -(float)(8.0 * 4096.0 + 8.0);
      dirty_told = dirty_whole = dirty_n = 0;
      sc_res.persist_hr = DXGI_ERROR_WAS_STILL_DRAWING;
      sc_res.persist_count = 10;
      CHECK(mb_render_present_opts(sc_v, 2, 0.12, 0.16, 0.22, 0) == 0);
      CHECK(rw->present_pending == 1 && rw->ad_settling == 0 && last_count == 2);
      // Confirm veil_assign() actually rewrote last_inst's slot 6 to negative -(slot + 1), breaking raw memcmp.
      CHECK(last_inst[1 * MB_INST + 6] < 0.0f);
      CHECK(memcmp(sc_v, last_inst, 2 * MB_INST * sizeof(float)) != 0);
      int v_sl = (int)(-last_inst[1 * MB_INST + 6] + 0.5f) - 1;
      CHECK(v_sl >= 0 && v_sl < MB_VEIL_MAX && rw->veil_slots[v_sl].who == 17.0f);
      // Unchanged retry with caller's raw who == 17.0f must succeed with ZERO submit() calls.
      uint32_t v_sub0 = submit_total_calls;
      int v_pres0 = sc_res.present_full_calls + sc_res.present1_calls;
      sc_res.persist_count = 0;
      force_fence_busy_count = 1;
      CHECK(mb_render_present_opts(sc_v, 2, 0.12, 0.16, 0.22, 0) == 1);
      CHECK(force_fence_busy_count == 1);  // unchanged veil retry also bypasses GPU-busy gate
      force_fence_busy_count = 0;
      CHECK(submit_total_calls == v_sub0);
      CHECK((sc_res.present_full_calls + sc_res.present1_calls) == v_pres0 + 1);
      CHECK(rw->present_pending == 0 && rw->present_drop_streak == 0);
    }

    // 23c5. Resize clears present_drop_streak & present_backoff_until_ms on both bucketed and ResizeBuffers paths;
    //       window 1's drop streak is NOT cleared by window 0's successful Present.
    {
      // Bucketed live-resize path:
      IDCompositionVisual *saved_dcanvas = dcanvas;
      int saved_resizing = rw->resizing;
      dcanvas = (IDCompositionVisual *)1;
      rw->resizing = 1;
      chain_w = 256;
      chain_h = 256;
      rw->present_pending = 1;
      rw->present_drop_streak = 3;
      rw->present_backoff_until_ms = win_now_qpc_ms() + 5000.0;
      mb_render_set_size(120, 120, 120.0, 120.0, 1.0);
      CHECK(rw->present_pending == 0 && rw->present_drop_streak == 0 && rw->present_backoff_until_ms == 0);
      dcanvas = saved_dcanvas;
      rw->resizing = saved_resizing;

      // Full ResizeBuffers path (restore rtv from off_target since FakeSwapChain1::GetBuffer returns E_FAIL):
      chain_w = 64;
      chain_h = 64;
      rw->present_pending = 1;
      rw->present_drop_streak = 4;
      rw->present_backoff_until_ms = win_now_qpc_ms() + 5000.0;
      mb_render_set_size(128, 128, 128.0, 128.0, 1.0);
      CHECK(rw->present_pending == 0 && rw->present_drop_streak == 0 && rw->present_backoff_until_ms == 0);
      if (!rtv && off_target) CHECK(SUCCEEDED(dev->CreateRenderTargetView(off_target, NULL, &rtv)) && rtv != NULL);
      chain_w = fb_w;
      chain_h = fb_h;
      rw->commit_owed = 0;
      commit_after_present = false;

      // Per-window isolation: window 0 Present success must not clear window 1's streak.
      render_wins[1].present_drop_streak = 2;
      dirty_told = dirty_whole = dirty_n = 0;
      sc_res.persist_count = 0;
      CHECK(mb_render_present_opts(inst, 4, 0.28, 0.35, 0.45, 0) == 1);
      CHECK(render_wins[0].present_drop_streak == 0);
      CHECK(render_wins[1].present_drop_streak == 2);
      win_present_retry_reset(&render_wins[1]);
    }

    // 23c6. mb_render_adaptive_step() saturation gate (the fence not mapping + backoff) and clean recovery.
    {
      rw->ad_settling = 1;
      memset(&rw->ad_slots[0], 0, sizeof rw->ad_slots[0]);
      rw->ad_slots[0].active = 1;
      rw->ad_slots[0].cx = 32.0f;
      rw->ad_slots[0].cy = 32.0f;
      rw->ad_slots[0].hx = 10.0f;
      rw->ad_slots[0].hy = 10.0f;
      rw->ad_slots[0].settle_left = 0.25;
      cached_refresh_ms = 16.67;
      cached_refresh_at_ms = GetTickCount64();
      rw->present_drop_streak = 1;
      rw->present_backoff_until_ms = 0.0;
      fence_clear(rw);
      fence_busy(rw);
      int ad_pres0 = sc_res.present_full_calls + sc_res.present1_calls;
      CHECK(mb_render_adaptive_step(0) == 0);
      CHECK((sc_res.present_full_calls + sc_res.present1_calls) == ad_pres0);
      CHECK(rw->present_drop_streak == 2 && test_last_wake_ms == 32.0);
      // Inside backoff with pending dirty rects: backoff gate runs BEFORE dirty check (returns 0, not -1, preserving dirty_n).
      mb_host_render_dirty(8.0, 8.0, 12.0, 12.0);
      rw->present_backoff_until_ms = win_now_qpc_ms() + 5000.0;
      CHECK(mb_render_adaptive_step(0) == 0);
      CHECK((sc_res.present_full_calls + sc_res.present1_calls) == ad_pres0);
      CHECK(rw->present_drop_streak == 2 && dirty_n == 1);
      // Once backoff & busy drain with pending dirty rects, adaptive step returns -1 without wiping dirty_n.
      rw->present_backoff_until_ms = 0;
      force_fence_busy_count = 0;
      CHECK(fence_drain(rw) == 1);
      CHECK(mb_render_adaptive_step(0) == -1);
      CHECK((sc_res.present_full_calls + sc_res.present1_calls) == ad_pres0);
      CHECK(dirty_n == 1);
      // Clear pending dirty rects: adaptive step now presents cleanly and resets streak/backoff.
      dirty_told = dirty_whole = dirty_n = 0;
      sc_res.persist_count = 0;
      CHECK(mb_render_adaptive_step(0) == 1);
      CHECK((sc_res.present_full_calls + sc_res.present1_calls) == ad_pres0 + 1);
      CHECK(rw->present_drop_streak == 0 && rw->present_backoff_until_ms == 0);
      // Stepped by a round with another window in place (win_app.c frames_round), refused for the GPU busy, held to its
      // backoff, then refused by Present: each next try is asked of the window stepped, and the one before is put back.
      {
        void (*use)(int) = [](int k) {
          test_win_active = k;
          mb_render_use(k);
        };
        use(1);
        for (int refused = 0; refused < 3; refused++) {
          RenderWin *w0 = &render_wins[0];
          win_present_retry_reset(w0);
          fence_clear(w0);
          if (refused == 0) {
            w0->present_drop_streak = 1;
            fence_busy(w0);
          } else if (refused == 1) {
            w0->present_drop_streak = 1;
            w0->present_backoff_until_ms = win_now_qpc_ms() + 5000.0;
          } else {
            sc_res.persist_hr = DXGI_ERROR_WAS_STILL_DRAWING;
            sc_res.persist_count = 5;
          }
          int wakes0 = test_wake_after_calls;
          test_last_wake_win = -1;
          CHECK(mb_win_step_in_place(0, test_win_active, use, use, mb_render_adaptive_step) == 0);
          if (test_last_wake_win != 0)
            fprintf(stderr, "win_vbuf_test: window 0's step refused (%d): its next try asked of window %d\n", refused,
                    test_last_wake_win);
          CHECK(test_wake_after_calls == wakes0 + 1 && test_last_wake_win == 0);
          CHECK(test_win_active == 1 && rw == &render_wins[1]);
          sc_res.persist_count = 0;
        }
        use(0);
        force_fence_busy_count = 0;
        CHECK(fence_drain(rw) == 1);
        win_present_retry_reset(rw);
        rw->present_pending = 0;
        rw->swap_needs_full = 1;
      }
      rw->ad_settling = 0;
      memset(&rw->ad_slots[0], 0, sizeof rw->ad_slots[0]);
    }

    // 23c7. Per-window FLIP_DISCARD gating: both (a) dcomp == NULL and (b) global dcomp != NULL with per-window
    //       dtarget == NULL (multi-window fallback to make_own_chain) must NOT pass DirtyRects via Present1 (which
    //       returns DXGI_ERROR_INVALID_CALL on FLIP_DISCARD) and must NOT no-op skip identical frames.
    {
      // (a) Global dcomp == NULL:
      dcomp = NULL;
      dtarget = NULL;
      flip_chain = 1;
      rw->swap_needs_full = 0;
      sc_res.persist_count = 0;
      int pfull0 = sc_res.present_full_calls;
      int p10 = sc_res.present1_calls;
      mb_host_render_dirty(8.0, 8.0, 24.0, 24.0);
      CHECK(mb_render_present_opts(inst, 4, 0.28, 0.35, 0.45, 0) == 1);
      CHECK(last_submit_parts == 1);
      CHECK(sc_res.present_full_calls == pfull0 + 1 && sc_res.present1_calls == p10);

      // (b) Global dcomp != NULL, per-window dtarget == NULL (another window composed, this window FLIP_DISCARD):
      dcomp = (IDCompositionDevice *)1;
      dtarget = NULL;
      rw->swap_needs_full = 0;
      CHECK(render_win_composed(rw) == 0);
      int pfull1 = sc_res.present_full_calls;
      int p11 = sc_res.present1_calls;
      mb_host_render_dirty(8.0, 8.0, 24.0, 24.0);
      CHECK(mb_render_present_opts(inst, 4, 0.28, 0.35, 0.45, 0) == 1);
      CHECK(last_submit_parts == 1);
      CHECK(sc_res.present_full_calls == pfull1 + 1 && sc_res.present1_calls == p11);

      // (c) Composed window (dcomp != NULL && dtarget != NULL): Present1 with DirtyRects runs and identical frame skips.
      dtarget = (IDCompositionTarget *)1;
      rw->swap_needs_full = 0;
      CHECK(render_win_composed(rw) == 1);
      float inst2[4 * MB_INST];
      memcpy(inst2, inst, sizeof inst2);
      inst2[8] = inst[8] < 0.5f ? 0.85f : 0.15f;
      int pfull2 = sc_res.present_full_calls;
      int p12 = sc_res.present1_calls;
      mb_host_render_dirty(8.0, 8.0, 24.0, 24.0);
      CHECK(mb_render_present_opts(inst2, 4, 0.28, 0.35, 0.45, 0) == 1);
      CHECK(last_submit_parts == 1);
      CHECK(sc_res.present_full_calls == pfull2 && sc_res.present1_calls == p12 + 1);
      CHECK(mb_render_present_opts(inst2, 4, 0.28, 0.35, 0.45, 0) == 0);
      CHECK(sc_res.present_full_calls == pfull2 && sc_res.present1_calls == p12 + 1);
    }
    // 23c9. A surface's visual cleared (mb_render_clear_visual, win.h mb_embed_clear_visual: an embedded popup surface
    //       hidden, to be shown again with other content): its content taken off and committed at once; it stays off
    //       while no frame of it is presented and seen (nothing drawn, occluded, refused), so the chain's frame from
    //       before is never put back; the first one presented and seen, drawn whole even if unchanged, puts the chain
    //       back before the one commit that frame makes (a retry of a refused frame drawn after the clear too); an
    //       adaptive step (which redraws the frame from before) asks for a whole frame instead and keeps it off.
    {
      struct FakeVisual : public IDCompositionVisual {
        IUnknown *content = (IUnknown *)(uintptr_t)1;  // (as made: the chain on it)
        int set_calls = 0;
        int commits_at_set = -1;
        HRESULT STDMETHODCALLTYPE QueryInterface(REFIID, void **ppv) override {
          if (ppv) *ppv = NULL;
          return E_NOINTERFACE;
        }
        ULONG STDMETHODCALLTYPE AddRef(void) override { return 1; }
        ULONG STDMETHODCALLTYPE Release(void) override { return 1; }
        HRESULT STDMETHODCALLTYPE SetOffsetX(float) override { return S_OK; }
        HRESULT STDMETHODCALLTYPE SetOffsetX(IDCompositionAnimation *) override { return S_OK; }
        HRESULT STDMETHODCALLTYPE SetOffsetY(float) override { return S_OK; }
        HRESULT STDMETHODCALLTYPE SetOffsetY(IDCompositionAnimation *) override { return S_OK; }
        HRESULT STDMETHODCALLTYPE SetTransform(const D2D_MATRIX_3X2_F &) override { return S_OK; }
        HRESULT STDMETHODCALLTYPE SetTransform(IDCompositionTransform *) override { return S_OK; }
        HRESULT STDMETHODCALLTYPE SetTransformParent(IDCompositionVisual *) override { return S_OK; }
        HRESULT STDMETHODCALLTYPE SetEffect(IDCompositionEffect *) override { return S_OK; }
        HRESULT STDMETHODCALLTYPE SetBitmapInterpolationMode(DCOMPOSITION_BITMAP_INTERPOLATION_MODE) override { return S_OK; }
        HRESULT STDMETHODCALLTYPE SetBorderMode(DCOMPOSITION_BORDER_MODE) override { return S_OK; }
        HRESULT STDMETHODCALLTYPE SetClip(const D2D_RECT_F &) override { return S_OK; }
        HRESULT STDMETHODCALLTYPE SetClip(IDCompositionClip *) override { return S_OK; }
        HRESULT STDMETHODCALLTYPE SetContent(IUnknown *c) override {
          content = c;
          set_calls++;
          commits_at_set = dcomp_commit_calls;
          return S_OK;
        }
        HRESULT STDMETHODCALLTYPE AddVisual(IDCompositionVisual *, BOOL, IDCompositionVisual *) override { return S_OK; }
        HRESULT STDMETHODCALLTYPE RemoveVisual(IDCompositionVisual *) override { return S_OK; }
        HRESULT STDMETHODCALLTYPE RemoveAllVisuals(void) override { return S_OK; }
        HRESULT STDMETHODCALLTYPE SetCompositeMode(DCOMPOSITION_COMPOSITE_MODE) override { return S_OK; }
      };
      FakeVisual fv;
      IDCompositionVisual *saved_dcanvas = dcanvas;
      dcomp = (IDCompositionDevice *)1;
      flip_chain = 1;
      dtarget = (IDCompositionTarget *)1;
      chain = &sc_res;
      dcanvas = &fv;
      sc_res.persist_count = 0;
      sc_res.next_hr = S_OK;
      win_present_retry_reset(rw);
      rw->present_pending = 0;
      rw->ad_settling = 0;
      commit_after_present = false;
      float cv[4 * MB_INST];
      memcpy(cv, inst, sizeof cv);
      cv[8] = 0.62f;
      CHECK(mb_render_present_opts(cv, 4, 0.31, 0.32, 0.33, 0) == 1);
      CHECK(mb_render_present_opts(cv, 4, 0.31, 0.32, 0.33, 0) == 0);  // (unchanged: skipped, as ever)
      CHECK(fv.set_calls == 0);

      // (a) no such surface, or one with no visual: nothing done
      int commits0 = dcomp_commit_calls;
      CHECK(mb_render_clear_visual(-1) == 0 && mb_render_clear_visual(MB_WINS) == 0);
      CHECK(mb_render_clear_visual(MB_WINS - 1) == 0);  // (never opened: no visual)
      CHECK(fv.set_calls == 0 && dcomp_commit_calls == commits0 && rw == &render_wins[0]);

      // (b) cleared: content off, committed at once, its next frame drawn whole and never skipped
      CHECK(mb_render_clear_visual(0) == 1);
      CHECK(fv.set_calls == 1 && fv.content == NULL && fv.commits_at_set == commits0);
      CHECK(dcomp_commit_calls == commits0 + 1);
      CHECK(rw->visual_cleared == 1 && rw->shown_ok == 0 && rw->swap_needs_full == 1 && rw->present_unskipped == 1);

      // (c) nothing drawn (Map(vbuf) failing: render_present_opts' `!drawn || !chain` return): stays off, no commit
      fail_map_vbuf_count = 1;
      CHECK(mb_render_present_opts(cv, 4, 0.31, 0.32, 0.33, 0) == 0);
      CHECK(rw->visual_cleared == 1 && fv.set_calls == 1 && fv.content == NULL && dcomp_commit_calls == commits0 + 1);

      // (d) presented occluded (not seen): stays off
      sc_res.next_hr = DXGI_STATUS_OCCLUDED;
      CHECK(mb_render_present_opts(cv, 4, 0.31, 0.32, 0.33, 0) == 1);
      CHECK(mb_render_last_presented(0) == 0);
      CHECK(rw->visual_cleared == 1 && fv.set_calls == 1 && fv.content == NULL && dcomp_commit_calls == commits0 + 1);

      // (e) refused (WAS_STILL_DRAWING): stays off; its retry, the frame drawn after the clear presented without being
      //     drawn again, puts the chain back, set before the one commit
      sc_res.persist_hr = DXGI_ERROR_WAS_STILL_DRAWING;
      sc_res.persist_count = 10;
      CHECK(mb_render_present_opts(cv, 4, 0.31, 0.32, 0.33, 0) == 0);
      CHECK(rw->visual_cleared == 1 && fv.set_calls == 1 && dcomp_commit_calls == commits0 + 1);
      CHECK(rw->present_pending == 1 && canvas_ok == 1 && rw->present_drop_streak == 1);
      sc_res.persist_count = 0;
      uint32_t subs0 = submit_total_calls;
      CHECK(mb_render_present_opts(cv, 4, 0.31, 0.32, 0.33, 0) == 1);
      CHECK(submit_total_calls == subs0);  // (the retry: nothing drawn again)
      CHECK(mb_render_last_presented(0) == 1);
      CHECK(rw->visual_cleared == 0 && fv.set_calls == 2 && fv.content == (IUnknown *)&sc_res);
      CHECK(fv.commits_at_set == commits0 + 1 && dcomp_commit_calls == commits0 + 2 && !commit_after_present);

      // (f) cleared again, the same frame asked: drawn whole and presented (not skipped as unchanged), the chain put
      //     back before that frame's one commit; the frame after it skipped again, nothing set or committed
      CHECK(mb_render_clear_visual(0) == 1);
      CHECK(fv.set_calls == 3 && fv.content == NULL && dcomp_commit_calls == commits0 + 3);
      int pf0 = sc_res.present_full_calls, pp0 = sc_res.present1_calls;
      subs0 = submit_total_calls;
      CHECK(mb_render_present_opts(cv, 4, 0.31, 0.32, 0.33, 0) == 1);
      CHECK(submit_total_calls == subs0 + 1);
      CHECK(sc_res.present_full_calls == pf0 + 1 && sc_res.present1_calls == pp0);  // (whole: no dirty rects)
      CHECK(mb_render_last_presented(0) == 1);
      CHECK(rw->visual_cleared == 0 && fv.set_calls == 4 && fv.content == (IUnknown *)&sc_res);
      CHECK(fv.commits_at_set == commits0 + 3 && dcomp_commit_calls == commits0 + 4 && !commit_after_present);
      CHECK(mb_render_present_opts(cv, 4, 0.31, 0.32, 0.33, 0) == 0);
      CHECK(fv.set_calls == 4 && dcomp_commit_calls == commits0 + 4);

      // (g) an adaptive step while cleared: a whole frame asked for (-1), nothing presented, kept off; that frame puts
      //     it back
      CHECK(mb_render_clear_visual(0) == 1);
      rw->ad_settling = 1;
      pf0 = sc_res.present_full_calls, pp0 = sc_res.present1_calls;
      CHECK(mb_render_adaptive_step(0) == -1);
      CHECK(sc_res.present_full_calls == pf0 && sc_res.present1_calls == pp0);
      CHECK(rw->visual_cleared == 1 && fv.set_calls == 5 && fv.content == NULL);
      rw->ad_settling = 0;
      CHECK(mb_render_present_opts(cv, 4, 0.31, 0.32, 0.33, 0) == 1);
      CHECK(rw->visual_cleared == 0 && fv.set_calls == 6 && fv.content == (IUnknown *)&sc_res);

      dcanvas = saved_dcanvas;
      win_present_retry_reset(rw);
      rw->present_pending = 0;
      commit_after_present = false;
    }
    // 23c9. A display going from 120 to 60 Hz with no WM_DISPLAYCHANGE (a dynamic refresh rate), its frames refused by
    //       the compositor: each frame not shown is told by class (replaced where the GPU had done what came before,
    //       busy where it had not), the period kept is let go of at the refusal, and the first beat after waits for
    //       the compositor's own however late the frame.
    {
      int f0 = failed;
      double pc0[8] = {}, pc[8] = {};
      dcomp = (IDCompositionDevice *)1;
      dtarget = (IDCompositionTarget *)1;
      flip_chain = 1;
      win_present_retry_reset(rw);
      force_fence_busy_count = 0;
      fence_clear(rw);
      test_present_time_ms = 20000.0;
      CHECK(mb_host_present_classes(NULL, 8) == 0 && mb_host_present_classes(pc0, 7) == 0 && pc0[0] == 0.0);
      CHECK(mb_host_present_classes(pc0, 8) == 1);
      CHECK(pc0[0] == 1.0 && pc0[1] == 11.0 && pc0[2] == 0.0 && pc0[5] == -1.0 && pc0[7] == -1.0);
      CHECK(pc0[3] + pc0[4] + pc0[6] == (double)mb_host_frames_dropped());

      // The period kept: half a second, no longer.
      cached_refresh_ms = 8.33;
      cached_refresh_at_ms = GetTickCount64();
      CHECK(win_refresh_period_ms() == 8.33);
      cached_refresh_at_ms = GetTickCount64() - 600;
      CHECK(fabs(win_refresh_period_ms() - 16.67) < 0.01);

      // Refused with the GPU idle: replaced, and its next try a beat of the display's rate now (16 ms, not 8.33).
      cached_refresh_ms = 8.33;
      cached_refresh_at_ms = GetTickCount64();
      pace_relock = 0;
      sc_res.persist_hr = DXGI_ERROR_WAS_STILL_DRAWING;
      sc_res.persist_count = 100;
      CHECK(mb_render_present_opts(inst, 4, 0.51, 0.35, 0.45, 0) == 0);
      CHECK(mb_host_present_classes(pc, 8) == 1);
      CHECK(pc[3] == pc0[3] + 1.0 && pc[4] == pc0[4] && pc[6] == pc0[6]);
      CHECK(test_last_wake_ms == 16.0 && fabs(cached_refresh_ms - 16.67) < 0.01);
      CHECK(pace_relock == 1 && pace_owed == 0);

      // Presented again a beat on, what was drawn for it still drawing: busy.
      rw->present_backoff_until_ms = 0.0;
      fence_busy(rw);
      CHECK(mb_render_present_opts(inst, 4, 0.51, 0.35, 0.45, 0) == 0);
      CHECK(mb_host_present_classes(pc, 8) == 1);
      CHECK(pc[3] == pc0[3] + 1.0 && pc[4] == pc0[4] + 1.0 && pc[6] == pc0[6]);
      CHECK(rw->present_drop_streak == 2);

      // A beat with none owed (the refused frame's own) keeps it; another window's beat meanwhile takes it, and the
      // frame shown at last asks for it again: waited for though the frame is two beats late, the next late one not.
      pace_owed = 0;
      render_pace_beats(1, 1);
      CHECK(pace_relock == 1);
      CHECK(pace_flushes(50.0, 2.0) == 1 && pace_relock == 0);
      rw->present_backoff_until_ms = 0.0;
      sc_res.persist_count = 0;
      force_fence_busy_count = 0;
      CHECK(mb_render_present_opts(inst, 4, 0.51, 0.35, 0.45, 0) == 1);
      CHECK(rw->present_drop_streak == 0 && pace_relock == 1);
      CHECK(pace_flushes(50.0, 2.0) == 1);
      CHECK(pace_flushes(50.0, 2.0) == 0);
      // (a 240 Hz display, its beats timed rather than waited for: the same)
      pace_relock = 1;
      CHECK(pace_flushes(4.17, 2.0) == 1);
      CHECK(pace_flushes(4.17, 2.0) == 0);

      // Refused once, then taken as it is tried again in place: none dropped, the period and the beat asked again.
      cached_refresh_ms = 8.33;
      cached_refresh_at_ms = GetTickCount64();
      sc_res.persist_count = 1;
      CHECK(mb_render_present_opts(inst, 4, 0.52, 0.35, 0.45, 0) == 1);
      CHECK(fabs(cached_refresh_ms - 16.67) < 0.01 && pace_relock == 1);

      // The first refusal, the frame before it still drawing: busy, not replaced.
      fence_clear(rw);
      fence_busy(rw);
      sc_res.persist_count = 100;
      CHECK(rw->present_drop_streak == 0);
      CHECK(mb_render_present_opts(inst, 4, 0.53, 0.35, 0.45, 0) == 0);
      CHECK(mb_host_present_classes(pc, 8) == 1);
      CHECK(pc[3] == pc0[3] + 1.0 && pc[4] == pc0[4] + 2.0 && pc[6] == pc0[6]);
      CHECK(pc[3] + pc[4] + pc[6] == (double)mb_host_frames_dropped());

      sc_res.persist_count = 0;
      force_fence_busy_count = 0;
      fence_clear(rw);
      win_present_retry_reset(rw);
      rw->swap_needs_full = 1;
      pace_owed = 0;
      pace_relock = 0;
      test_present_time_ms = 0.0;
      if (failed == f0) printf("win_vbuf: refresh_rate_change_refusals ok\n");
    }
    drops0 = mb_host_frames_dropped() - 1;  // align expected baseline for 23d below

    // 23d. DXGI_ERROR_DEVICE_REMOVED on Present: triggers win_device_teardown() + WARP rebuild, notifies
    //      mb_views/image/stream_device_lost + restored & mb_atlas_lost, bumps g_device_gen, requests frame,
    //      and subsequent offscreen submit() + pixel readback works cleanly on the rebuilt device.
    //      (Clear fake dcomp/dtarget pointers first so win_device_teardown does not call COM Release on sentinels.)
    dcomp = NULL;
    dtarget = NULL;
    int img_lost0 = test_image_lost_calls;
    int img_rest0 = test_image_restored_calls;
    int stm_lost0 = test_stream_lost_calls;
    int stm_rest0 = test_stream_restored_calls;
    int vw_lost0 = test_views_lost_calls;
    int vw_rest0 = test_views_restored_calls;
    int32_t atl0 = test_atlas_gen;
    int req0 = test_request_frame_calls;
    uint32_t reb0 = dev_rebuild_count;
    double lost_pc0[8] = {}, lost_pc[8] = {};
    CHECK(mb_host_present_classes(lost_pc0, 8) == 1);
    sc_res.next_hr = DXGI_ERROR_DEVICE_REMOVED;
    CHECK(mb_render_present_opts(inst, 4, 0.3, 0.35, 0.45, 0) == 0);
    CHECK(mb_host_frames_dropped() == drops0 + 2);
    CHECK(mb_host_present_classes(lost_pc, 8) == 1);
    CHECK(lost_pc[6] == lost_pc0[6] + 1.0 && lost_pc[3] == lost_pc0[3] && lost_pc[4] == lost_pc0[4]);
    CHECK(test_views_lost_calls == vw_lost0 + 1 && test_views_restored_calls == vw_rest0 + 1);
    CHECK(test_image_lost_calls == img_lost0 + 1 && test_image_restored_calls == img_rest0 + 1);
    CHECK(test_stream_lost_calls == stm_lost0 + 1 && test_stream_restored_calls == stm_rest0 + 1);
    CHECK(test_atlas_gen > atl0);
    CHECK(dev_rebuild_count == reb0 + 1);
    CHECK(test_request_frame_calls > req0);
    CHECK(dev != NULL && ctx != NULL && off_target != NULL && rtv != NULL);
    CHECK(mb_render_device_gen() > g0);
    // Verify rebuilt device actually renders a bright red rect cleanly into off_target.
    float red_inst[MB_INST];
    fill_p0_rect(red_inst, 0.0, 0.0, 128.0, 128.0, 0.0, 0.95, 0.05, 0.10, 1.0, 0.0);
    CHECK(submit(red_inst, 1, 0.0, 0.0, 0.0) == 1);
    uint8_t rebuilt_px[4] = {};
    CHECK(read_off_bgra(64, 64, rebuilt_px) == 1);
    CHECK(rebuilt_px[2] > 220 && rebuilt_px[1] < 30 && rebuilt_px[0] < 40);

    // 23e. DXGI_ERROR_DEVICE_RESET on ResizeBuffers also triggers teardown + rebuild cleanly.
    uint64_t g1 = mb_render_device_gen();
    uint32_t reb1 = dev_rebuild_count;
    chain = &sc_res;
    chain_w = 64;
    chain_h = 64;
    sc_res.resize_hr = DXGI_ERROR_DEVICE_RESET;
    mb_render_set_size(128, 128, 128.0, 128.0, 1.0);
    CHECK(dev_rebuild_count == reb1 + 1);
    CHECK(mb_render_device_gen() > g1);
    CHECK(dev != NULL && ctx != NULL && off_target != NULL && rtv != NULL);
    CHECK(submit(red_inst, 1, 0.0, 0.0, 0.0) == 1);

    // 23f. P0 regression: DXGI_ERROR_DEVICE_REMOVED during mb_host_layer_render's fill_vbuf must NOT double-Release
    //      layer_vbuf, leave stale old-device saved_vbuf in rw->win_vbuf, or dereference NULL ctx.
    {
      CHECK(mb_host_layer_render(77, 32, 32, 1.0, red_inst, 1) == 1);
      CHECK(vbuf != NULL && layer_vbuf != NULL);
      uint32_t reb2 = dev_rebuild_count;
      uint64_t g2 = mb_render_device_gen();
      fail_map_vbuf_hr = DXGI_ERROR_DEVICE_REMOVED;
      fail_map_vbuf_count = 1;
      CHECK(mb_host_layer_render(77, 32, 32, 1.0, red_inst, 1) == 0);
      fail_map_vbuf_hr = E_OUTOFMEMORY;
      CHECK(dev_rebuild_count == reb2 + 1);
      CHECK(mb_render_device_gen() > g2);
      CHECK(vbuf == NULL && layer_vbuf == NULL);
      CHECK(mb_host_layer_render(77, 32, 32, 1.0, red_inst, 1) == 1);
      CHECK(submit(red_inst, 1, 0.0, 0.0, 0.0) == 1);
      mb_host_layer_destroy(77);
    }

    // 23g. P2 regression: mb_render_open during TDR backoff registers target_hwnd instead of dropping the new window.
    {
      ID3D11Device *saved_dev_p = dev;
      int saved_streak = dev_lost_streak;
      dev = NULL;
      dev_lost_streak = 1;
      HWND fake_hwnd = (HWND)(uintptr_t)0x123456;
      CHECK(mb_render_open(2, (void *)fake_hwnd) == 1);
      CHECK(render_win_hwnd(&render_wins[2]) == fake_hwnd);
      render_win_fresh(&render_wins[2]);
      dev = saved_dev_p;
      dev_lost_streak = saved_streak;
    }

    // Restore original dcomp/flip_chain flags.
    chain = NULL;
    dcomp = prev_dc;
    flip_chain = prev_fl;
  }

  // 24. Wave G5 regression: offscreen trim + real HWND multi-window SW_HIDE (WM_SHOWWINDOW timing where WS_VISIBLE
  // is still TRUE), minimized (IsIconic, preserves taskbar preview by skipping Present), and IDXGIDevice3::Trim() gating.
  {
    float red_inst[MB_INST];
    fill_p0_rect(red_inst, 0.0, 0.0, 16.0, 16.0, 0.0, 1.0, 0.0, 0.0, 1.0, 0.0);
    // 24a. Offscreen trim frees vbuf/layer_vbuf/segs_buf and invokes IDXGIDevice3::Trim().
    CHECK(mb_host_layer_render(78, 32, 32, 1.0, red_inst, 1) == 1);
    CHECK(submit(red_inst, 1, 0.0, 0.0, 0.0) == 1);
    CHECK(vbuf != NULL && layer_vbuf != NULL);
    uint32_t tr0 = dxgi3_trim_count;
    last_gpu_ms = 9.25;
    mb_render_trim();
    CHECK(vbuf == NULL && vbuf_cap == 0);
    CHECK(layer_vbuf == NULL && layer_vbuf_cap == 0);
    CHECK(gpu_q_ok == 0 && gpu_q_init_done == 0 && mb_host_gpu_ms() == -1.0);
    CHECK(dxgi3_trim_count == tr0 + 1);
    CHECK(submit(red_inst, 1, 0.0, 0.0, 0.0) == 1);
    CHECK(mb_host_layer_render(78, 32, 32, 1.0, red_inst, 1) == 1);
    mb_host_layer_destroy(78);

    // 24b–24d. Real Win32 HWNDs + FakeSwapChain to verify multi-window visibility, WM_SHOWWINDOW(FALSE) hiding_hwnd,
    // IsIconic (minimized without transparent Present), and any_visible gating of IDXGIDevice3::Trim().
    HWND h0 = CreateWindowExW(WS_EX_NOACTIVATE, L"STATIC", L"g5_w0", WS_OVERLAPPEDWINDOW | WS_VISIBLE, 0, 0, 64, 64, NULL, NULL, NULL, NULL);
    HWND h1 = CreateWindowExW(WS_EX_NOACTIVATE, L"STATIC", L"g5_w1", WS_OVERLAPPEDWINDOW | WS_VISIBLE, 0, 0, 64, 64, NULL, NULL, NULL, NULL);
    CHECK(h0 != NULL && h1 != NULL);
    if (h0 && h1) {
      int prev_off = is_offscreen_mode;
      RenderWin *saved_rw = rw;
      rw = &render_wins[0];
      ID3D11RenderTargetView *saved_rtv0 = rtv;
      int saved_fbw0 = fb_w, saved_fbh0 = fb_h;
      int saved_cw0 = chain_w, saved_ch0 = chain_h;
      HWND saved_hwnd0 = target_hwnd;
      is_offscreen_mode = 0;

      // Helper fake swap chain tracking ResizeBuffers & Present calls for window 0 and window 1.
      struct TrimChain final : public IDXGISwapChain1 {
        ID3D11Texture2D *tex = NULL;
        int resize_calls = 0;
        int last_w = 0, last_h = 0;
        int present_calls = 0;
        int commits_at_present = -1;  // (the composition's commits as the last Present came)
        HRESULT resize_hr = S_OK;     // (the next ResizeBuffers' result, once)
        HRESULT STDMETHODCALLTYPE QueryInterface(REFIID, void **) override { return E_NOINTERFACE; }
        ULONG STDMETHODCALLTYPE AddRef() override { return 1; }
        ULONG STDMETHODCALLTYPE Release() override { return 1; }
        HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID, UINT, const void *) override { return E_NOTIMPL; }
        HRESULT STDMETHODCALLTYPE SetPrivateDataInterface(REFGUID, const IUnknown *) override { return E_NOTIMPL; }
        HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID, UINT *, void *) override { return E_NOTIMPL; }
        HRESULT STDMETHODCALLTYPE GetParent(REFIID, void **) override { return E_NOTIMPL; }
        HRESULT STDMETHODCALLTYPE GetDevice(REFIID, void **) override { return E_NOTIMPL; }
        HRESULT STDMETHODCALLTYPE Present(UINT, UINT) override {
          present_calls++;
          commits_at_present = dcomp_commit_calls;
          return S_OK;
        }
        HRESULT STDMETHODCALLTYPE GetBuffer(UINT, REFIID, void **pp) override {
          if (!tex) return E_FAIL;
          tex->AddRef();
          *pp = tex;
          return S_OK;
        }
        HRESULT STDMETHODCALLTYPE SetFullscreenState(BOOL, IDXGIOutput *) override { return E_NOTIMPL; }
        HRESULT STDMETHODCALLTYPE GetFullscreenState(BOOL *, IDXGIOutput **) override { return E_NOTIMPL; }
        HRESULT STDMETHODCALLTYPE GetDesc(DXGI_SWAP_CHAIN_DESC *) override { return E_NOTIMPL; }
        HRESULT STDMETHODCALLTYPE ResizeBuffers(UINT, UINT w, UINT h, DXGI_FORMAT, UINT) override {
          resize_calls++;
          HRESULT hr = resize_hr;
          resize_hr = S_OK;
          if (FAILED(hr)) return hr;
          last_w = (int)w;
          last_h = (int)h;
          return S_OK;
        }
        HRESULT STDMETHODCALLTYPE ResizeTarget(const DXGI_MODE_DESC *) override { return E_NOTIMPL; }
        HRESULT STDMETHODCALLTYPE GetContainingOutput(IDXGIOutput **) override { return E_NOTIMPL; }
        HRESULT STDMETHODCALLTYPE GetFrameStatistics(DXGI_FRAME_STATISTICS *) override { return E_NOTIMPL; }
        HRESULT STDMETHODCALLTYPE GetLastPresentCount(UINT *) override { return E_NOTIMPL; }
        HRESULT STDMETHODCALLTYPE GetDesc1(DXGI_SWAP_CHAIN_DESC1 *) override { return E_NOTIMPL; }
        HRESULT STDMETHODCALLTYPE GetFullscreenDesc(DXGI_SWAP_CHAIN_FULLSCREEN_DESC *) override { return E_NOTIMPL; }
        HRESULT STDMETHODCALLTYPE GetHwnd(HWND *) override { return E_NOTIMPL; }
        HRESULT STDMETHODCALLTYPE GetCoreWindow(REFIID, void **) override { return E_NOTIMPL; }
        HRESULT STDMETHODCALLTYPE Present1(UINT, UINT, const DXGI_PRESENT_PARAMETERS *) override {
          present_calls++;
          return S_OK;
        }
        BOOL STDMETHODCALLTYPE IsTemporaryMonoSupported() override { return FALSE; }
        HRESULT STDMETHODCALLTYPE GetRestrictToOutput(IDXGIOutput **) override { return E_NOTIMPL; }
        HRESULT STDMETHODCALLTYPE SetBackgroundColor(const DXGI_RGBA *) override { return E_NOTIMPL; }
        HRESULT STDMETHODCALLTYPE GetBackgroundColor(DXGI_RGBA *) override { return E_NOTIMPL; }
        HRESULT STDMETHODCALLTYPE SetRotation(DXGI_MODE_ROTATION) override { return E_NOTIMPL; }
        HRESULT STDMETHODCALLTYPE GetRotation(DXGI_MODE_ROTATION *) override { return E_NOTIMPL; }
      };

      D3D11_TEXTURE2D_DESC td = {};
      td.Width = 16; td.Height = 16; td.MipLevels = td.ArraySize = 1;
      td.Format = DXGI_FORMAT_B8G8R8A8_UNORM; td.SampleDesc.Count = 1;
      td.Usage = D3D11_USAGE_DEFAULT; td.BindFlags = D3D11_BIND_RENDER_TARGET;
      ID3D11Texture2D *t0 = NULL, *t1 = NULL;
      CHECK(SUCCEEDED(dev->CreateTexture2D(&td, NULL, &t0)) && t0 != NULL);
      CHECK(SUCCEEDED(dev->CreateTexture2D(&td, NULL, &t1)) && t1 != NULL);
      TrimChain c0, c1;
      c0.tex = t0;
      c1.tex = t1;

      D3D11_BUFFER_DESC bd = {};
      bd.ByteWidth = 256; bd.Usage = D3D11_USAGE_DYNAMIC; bd.BindFlags = D3D11_BIND_VERTEX_BUFFER;
      bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
      ID3D11Buffer *vb0 = NULL, *vb1 = NULL;
      CHECK(SUCCEEDED(dev->CreateBuffer(&bd, NULL, &vb0)) && vb0 != NULL);
      CHECK(SUCCEEDED(dev->CreateBuffer(&bd, NULL, &vb1)) && vb1 != NULL);

      rw = &render_wins[0];
      target_hwnd = h0;
      chain = &c0;
      rtv = NULL;
      fb_w = chain_w = 128;
      fb_h = chain_h = 128;
      vbuf = vb0;
      vbuf_cap = 256;

      rw = &render_wins[1];
      target_hwnd = h1;
      chain = &c1;
      rtv = NULL;
      fb_w = chain_w = 128;
      fb_h = chain_h = 128;
      vbuf = vb1;
      vbuf_cap = 256;

      // 24b. Multi-window: hide h1 while WS_VISIBLE is still TRUE (WM_SHOWWINDOW(FALSE) timing) & h0 stays visible.
      CHECK(IsWindowVisible(h0) && IsWindowVisible(h1));
      uint32_t tr1 = dxgi3_trim_count;
      CHECK((mb_render_trim_window(h1) & 3u) == 2u);  // (the windows it took to 16x16: h1 alone)
      rw = &render_wins[1];
      CHECK(vbuf == NULL && fb_w == 16 && c1.resize_calls == 1 && c1.present_calls == 1);
      rw = &render_wins[0];
      CHECK(vbuf != NULL && fb_w == 128 && c0.resize_calls == 0);
      CHECK(dxgi3_trim_count == tr1);  // h0 is still visible, so IDXGIDevice3::Trim() must not run yet.

      // 24c. Now hide h1 truly and pass h0 as hiding_hwnd while IsWindowVisible(h0) is STILL TRUE: must trim h0 & call Trim().
      ShowWindow(h1, SW_HIDE);
      CHECK(IsWindowVisible(h0) && !IsWindowVisible(h1));
      CHECK((mb_render_trim_window(h0) & 3u) == 1u);  // (h1 already 16x16: not taken again)
      rw = &render_wins[0];
      CHECK(vbuf == NULL && fb_w == 16 && c0.resize_calls == 1 && c0.present_calls == 1);
      CHECK(dxgi3_trim_count == tr1 + 1);

      // 24d. Minimize h0 (IsIconic == TRUE): must shrink chain to 16x16 and call Trim(), WITHOUT calling Present(0, 0).
      ID3D11Buffer *vb0b = NULL;
      CHECK(SUCCEEDED(dev->CreateBuffer(&bd, NULL, &vb0b)) && vb0b != NULL);
      rw = &render_wins[0];
      vbuf = vb0b;
      vbuf_cap = 256;
      fb_w = chain_w = 128;
      fb_h = chain_h = 128;
      ShowWindow(h0, SW_SHOWMINNOACTIVE);
      CHECK(IsIconic(h0));
      int pres_before = c0.present_calls;
      uint32_t tr2 = dxgi3_trim_count;
      CHECK((mb_render_trim() & 3u) == 1u);  // (minimized: its buffer taken too, a frame begun on it lost)
      rw = &render_wins[0];
      CHECK(vbuf == NULL && fb_w == 16 && c0.resize_calls == 2);
      CHECK(c0.present_calls == pres_before);  // DWM taskbar thumbnail preserved!
      CHECK(dxgi3_trim_count == tr2 + 1);

      // 24e. keepWarm: a window kept warm (mb_render_set_keep_warm) is passed by in an ordinary trim, hidden or not,
      //      alone or beside a window that is trimmed, its swap chain and buffers kept, never in the result, so the
      //      host's win_note_trimmed leaves it untrimmed and showing it again needs no cloak hold; a forced trim
      //      (mb_render_trim_all: display off, locked, suspended) still takes it, and its reshow is held as any.
      {
        ShowWindow(h0, SW_SHOWNOACTIVATE);
        ShowWindow(h1, SW_SHOWNOACTIVATE);
        CHECK(IsWindowVisible(h0) && IsWindowVisible(h1) && !IsIconic(h0));
        ID3D11Buffer *vw0 = NULL, *vw1 = NULL;
        CHECK(SUCCEEDED(dev->CreateBuffer(&bd, NULL, &vw0)) && vw0 != NULL);
        CHECK(SUCCEEDED(dev->CreateBuffer(&bd, NULL, &vw1)) && vw1 != NULL);
        rw = &render_wins[0];
        vbuf = vw0;
        vbuf_cap = 256;
        fb_w = chain_w = 128;
        fb_h = chain_h = 128;
        rw = &render_wins[1];
        vbuf = vw1;
        vbuf_cap = 256;
        fb_w = chain_w = 128;
        fb_h = chain_h = 128;
        mb_render_set_keep_warm(1, 1);
        CHECK(render_wins[1].keep_warm == 1 && render_wins[0].keep_warm == 0);
        int rs0 = c0.resize_calls, rs1 = c1.resize_calls, ps1 = c1.present_calls;
        // the host's slots as win_note_trimmed keeps them (one trimmed bit, buffer generation, hold a window)
        int tr_w[2] = {0, 0}, hd_w[2] = {0, 0};
        uint64_t gen_w[2] = {0, 0};
        auto note = [&](uint32_t bits) {
          for (int k = 0; k < 2; k++)
            if (bits & (1u << k)) mb_win_buffer_lost(0, &gen_w[k], &tr_w[k], &hd_w[k], NULL);
        };
        // its own ordinary hide (WM_SHOWWINDOW(FALSE): the host asks no trim, mb_win_should_trim_on_hide; were it
        // asked, the renderer passes it by): nothing of it taken
        CHECK(mb_win_should_trim_on_hide(0, 0, 0, 1) == 0);
        uint32_t bits = mb_render_trim_window(h1);
        note(bits);
        CHECK((bits & 3u) == 0u);
        rw = &render_wins[1];
        CHECK(vbuf == vw1 && fb_w == 128 && chain_w == 128 && c1.resize_calls == rs1 && c1.present_calls == ps1);
        rw = &render_wins[0];
        CHECK(vbuf == vw0 && fb_w == 128 && c0.resize_calls == rs0);
        ShowWindow(h1, SW_HIDE);
        CHECK(!IsWindowVisible(h1));
        bits = mb_render_trim();
        note(bits);
        CHECK((bits & 3u) == 0u);
        rw = &render_wins[1];
        CHECK(vbuf == vw1 && fb_w == 128 && c1.resize_calls == rs1);
        // shown again: not trimmed, so no cloak hold (its frame back presented at once)
        CHECK(tr_w[1] == 0 && gen_w[1] == 0);
        CHECK(mb_win_reshow_wants_hold(0, 0, 0, tr_w[1], hd_w[1]) == 0);
        // the other, ordinary window hidden beside it: trimmed as ever, the kept-warm one left as it is
        uint32_t tr3 = dxgi3_trim_count;
        bits = mb_render_trim_window(h0);
        note(bits);
        CHECK((bits & 3u) == 1u);
        rw = &render_wins[0];
        CHECK(vbuf == NULL && fb_w == 16 && c0.resize_calls == rs0 + 1);
        rw = &render_wins[1];
        CHECK(vbuf == vw1 && fb_w == 128 && c1.resize_calls == rs1);
        CHECK(dxgi3_trim_count == tr3 + 1);  // (nothing visible: the device trimmed, the kept-warm buffers kept)
        CHECK(tr_w[0] == 1 && mb_win_reshow_wants_hold(0, 0, 0, tr_w[0], hd_w[0]) == 1);
        CHECK(tr_w[1] == 0);
        // minimized and kept warm: an ordinary trim passes it by too
        ShowWindow(h1, SW_SHOWMINNOACTIVE);
        CHECK(IsIconic(h1));
        bits = mb_render_trim();
        CHECK((bits & 2u) == 0u);
        rw = &render_wins[1];
        CHECK(vbuf == vw1 && fb_w == 128 && c1.resize_calls == rs1);
        // display off / locked / suspended: the forced trim takes it, and its reshow is held
        ShowWindow(h1, SW_HIDE);
        bits = mb_render_trim_all();
        note(bits);
        CHECK((bits & 2u) == 2u);
        rw = &render_wins[1];
        CHECK(vbuf == NULL && fb_w == 16 && chain_w == 16 && c1.resize_calls == rs1 + 1);
        CHECK(tr_w[1] == 1 && gen_w[1] == 1 && mb_win_reshow_wants_hold(0, 0, 0, tr_w[1], hd_w[1]) == 1);
        // a window opened afresh in the slot is not kept warm (render_win_fresh clears it)
        mb_render_set_keep_warm(1, 0);
        CHECK(render_wins[1].keep_warm == 0);
        mb_render_set_keep_warm(-1, 1);
        mb_render_set_keep_warm(MB_WINS, 1);
        if (failed == 0) printf("win_vbuf: keepWarm trims ok\n");
      }

      // 24f. An embedded surface's visual cleared (mb_render_clear_visual: a popup hidden warm, to be shown again with
      //      other content): what it alone holds given back at once, without a frame of its own or of any other
      //      window after it (its canvas and vertex buffer, its chain's buffers taken to 16x16, cleared and presented,
      //      the pipeline unbound and flushed); the window beside it still shown keeps all of its own and the device
      //      is not trimmed under it; its next frame sizes the chain back whole; cleared with nothing else shown, the
      //      device trimmed too.
      {
        struct ClearVisual : public IDCompositionVisual {
          IUnknown *content = (IUnknown *)(uintptr_t)1;
          HRESULT STDMETHODCALLTYPE QueryInterface(REFIID, void **ppv) override {
            if (ppv) *ppv = NULL;
            return E_NOINTERFACE;
          }
          ULONG STDMETHODCALLTYPE AddRef(void) override { return 1; }
          ULONG STDMETHODCALLTYPE Release(void) override { return 1; }
          HRESULT STDMETHODCALLTYPE SetOffsetX(float) override { return S_OK; }
          HRESULT STDMETHODCALLTYPE SetOffsetX(IDCompositionAnimation *) override { return S_OK; }
          HRESULT STDMETHODCALLTYPE SetOffsetY(float) override { return S_OK; }
          HRESULT STDMETHODCALLTYPE SetOffsetY(IDCompositionAnimation *) override { return S_OK; }
          HRESULT STDMETHODCALLTYPE SetTransform(const D2D_MATRIX_3X2_F &) override { return S_OK; }
          HRESULT STDMETHODCALLTYPE SetTransform(IDCompositionTransform *) override { return S_OK; }
          HRESULT STDMETHODCALLTYPE SetTransformParent(IDCompositionVisual *) override { return S_OK; }
          HRESULT STDMETHODCALLTYPE SetEffect(IDCompositionEffect *) override { return S_OK; }
          HRESULT STDMETHODCALLTYPE SetBitmapInterpolationMode(DCOMPOSITION_BITMAP_INTERPOLATION_MODE) override {
            return S_OK;
          }
          HRESULT STDMETHODCALLTYPE SetBorderMode(DCOMPOSITION_BORDER_MODE) override { return S_OK; }
          HRESULT STDMETHODCALLTYPE SetClip(const D2D_RECT_F &) override { return S_OK; }
          HRESULT STDMETHODCALLTYPE SetClip(IDCompositionClip *) override { return S_OK; }
          HRESULT STDMETHODCALLTYPE SetContent(IUnknown *c) override {
            content = c;
            return S_OK;
          }
          HRESULT STDMETHODCALLTYPE AddVisual(IDCompositionVisual *, BOOL, IDCompositionVisual *) override {
            return S_OK;
          }
          HRESULT STDMETHODCALLTYPE RemoveVisual(IDCompositionVisual *) override { return S_OK; }
          HRESULT STDMETHODCALLTYPE RemoveAllVisuals(void) override { return S_OK; }
          HRESULT STDMETHODCALLTYPE SetCompositeMode(DCOMPOSITION_COMPOSITE_MODE) override { return S_OK; }
        };
        ClearVisual cvis;
        IDCompositionDevice *saved_dc = dcomp;
        dcomp = (IDCompositionDevice *)1;  // (its commits counted: MB_WIN_DCOMP_COMMIT)
        ShowWindow(h0, SW_SHOWNOACTIVATE);
        ShowWindow(h1, SW_SHOWNOACTIVATE);
        ID3D11Buffer *vc0 = NULL, *vc1 = NULL;
        CHECK(SUCCEEDED(dev->CreateBuffer(&bd, NULL, &vc0)) && vc0 != NULL);
        CHECK(SUCCEEDED(dev->CreateBuffer(&bd, NULL, &vc1)) && vc1 != NULL);
        rw = &render_wins[0];
        vbuf = vc0;
        vbuf_cap = 256;
        fb_w = chain_w = 128;
        fb_h = chain_h = 128;
        rw = &render_wins[1];
        vbuf = vc1;
        vbuf_cap = 256;
        fb_w = chain_w = 128;
        fb_h = chain_h = 128;
        dtarget = (IDCompositionTarget *)1;
        dcanvas = &cvis;
        ensure_canvas(128, 128);
        CHECK(canvas != NULL);
        int rs0 = c0.resize_calls, rs1 = c1.resize_calls, ps1 = c1.present_calls;
        int commits0 = dcomp_commit_calls;
        uint32_t trims0 = dxgi3_trim_count;
        rw = &render_wins[0];
        CHECK(mb_render_clear_visual(1) == 1);
        CHECK(rw == &render_wins[0]);
        CHECK(vbuf == vc0 && fb_w == 128 && chain_w == 128 && c0.resize_calls == rs0);
        rw = &render_wins[1];
        CHECK(cvis.content == NULL && rw->visual_cleared == 1 && rw->swap_needs_full == 1 && rw->shown_ok == 0);
        CHECK(canvas == NULL && vbuf == NULL && vbuf_cap == 0);
        CHECK(fb_w == 16 && fb_h == 16 && chain_w == 16 && chain_h == 16 && rtv != NULL);
        CHECK(c1.resize_calls == rs1 + 1 && c1.last_w == 16 && c1.last_h == 16 && c1.present_calls == ps1 + 1);
        CHECK(dcomp_commit_calls == commits0 + 1);
        CHECK(c1.commits_at_present == commits0 + 1);  // (the content's removal committed before that Present)
        CHECK(dxgi3_trim_count == trims0);  // (h0 still shown: the device's caches kept for it)
        // its next frame sizes it back whole, the visual still off till that frame is presented
        mb_render_set_size(128, 128, 128.0, 128.0, 1.0);
        CHECK(fb_w == 128 && chain_w == 128 && chain_h == 128 && c1.last_w == 128 && rtv != NULL);
        CHECK(rw->visual_cleared == 1 && cvis.content == NULL);
        // cleared again with nothing else shown: the device trimmed with it
        ShowWindow(h0, SW_HIDE);
        CHECK(mb_render_clear_visual(1) == 1 && fb_w == 16 && c1.resize_calls == rs1 + 3);
        CHECK(dxgi3_trim_count == trims0 + (win_other_visible(1) ? 0u : 1u));
        // a resize refused (not the device lost): its size left as it was, no buffer view, nothing presented; its next
        // frame sizes it again
        mb_render_set_size(128, 128, 128.0, 128.0, 1.0);
        CHECK(fb_w == 128 && chain_w == 128 && rtv != NULL);
        ID3D11Buffer *vc2 = NULL;
        CHECK(SUCCEEDED(dev->CreateBuffer(&bd, NULL, &vc2)) && vc2 != NULL);
        vbuf = vc2;
        vbuf_cap = 256;
        int ps2 = c1.present_calls, rs2 = c1.resize_calls;
        c1.resize_hr = E_FAIL;
        CHECK(mb_render_clear_visual(1) == 1 && rw == &render_wins[1]);
        CHECK(c1.resize_calls == rs2 + 1 && c1.present_calls == ps2);
        CHECK(fb_w == 128 && fb_h == 128 && chain_w == 128 && chain_h == 128 && rtv == NULL && vbuf == NULL);
        mb_render_set_size(128, 128, 128.0, 128.0, 1.0);
        CHECK(c1.resize_calls == rs2 + 2 && c1.last_w == 128 && rtv != NULL);
        // a window beside it shown but its own visual off too (two warm popups hidden): it does not hold the device's
        // trim back
        ShowWindow(h0, SW_SHOWNOACTIVATE);
        CHECK(win_other_visible(1) == 1);
        render_wins[0].visual_cleared = 1;
        auto others_seen = [&]() {
          RenderWin *b = rw;
          int any = 0;
          for (int k = 2; k < MB_WINS && !any; k++) {
            rw = &render_wins[k];
            any = target_hwnd && !rw->visual_cleared && IsWindowVisible(target_hwnd) && !IsIconic(target_hwnd);
          }
          rw = b;
          return any;
        };
        CHECK(win_other_visible(1) == others_seen());
        uint32_t trims1 = dxgi3_trim_count;
        CHECK(mb_render_clear_visual(1) == 1);
        CHECK(dxgi3_trim_count == trims1 + (others_seen() ? 0u : 1u));
        render_wins[0].visual_cleared = 0;

        RenderWin *side = &render_wins[0];
        side->has_glass = 1;
        CHECK(ensure_ad_tex(win_passes(), side));
        ID3D11Texture2D *adaptive = side->ad_tex[0].t;
        side->ad_cur_mask = 1;
        side->ad_settling = 1;
        mb_render_set_size(1024, 768, 1024.0, 768.0, 1.0);
        CHECK(ensure_levels(win_passes(), 1024, 768, 1024, 768) && ensure_lens_levels(win_passes(), 1024, 768));
        CHECK(ensure_blur_layer(win_passes(), 0, 1024, 768) && ensure_blur_py(win_passes(), 1024, 768));
        CHECK(SUCCEEDED(dev->CreateBuffer(&bd, NULL, &layer_vbuf)));
        layer_vbuf_cap = 256;
        rw->has_glass = 1;
        uint32_t trims2 = dxgi3_trim_count;
        CHECK(mb_render_clear_visual(1) == 1);
        CHECK(!d3d_passes.lv[0].t && !d3d_passes.lens_lv[0].t && !d3d_passes.lv_w && !d3d_passes.lens_w);
        CHECK(!d3d_passes.bl_lv[0].t && !d3d_passes.bl_py[0].t && !d3d_passes.bl_w && !d3d_passes.bl_py_w);
        CHECK(!layer_vbuf && !layer_vbuf_cap);
        CHECK(!rw->has_glass && dxgi3_trim_count == trims2 + 1);
        CHECK(side->ad_tex[0].t == adaptive && side->ad_cur_mask == 1 && side->ad_settling);
        CHECK(side->has_glass && side->visual_cleared == 0);
        CHECK(mb_render_clear_visual(1) == 1 && dxgi3_trim_count == trims2 + 1);
        mb_render_set_size(128, 128, 128.0, 128.0, 1.0);
        CHECK(ensure_levels(win_passes(), 128, 128, 128, 128));
        CHECK(ensure_blur_layer(win_passes(), 0, 128, 128) && ensure_blur_py(win_passes(), 128, 128));
        CHECK(mb_render_clear_visual(1) == 1 && dxgi3_trim_count == trims2 + 1);
        CHECK(d3d_passes.lv[0].t && d3d_passes.bl_lv[0].t && d3d_passes.bl_py[0].t);
        side->has_glass = 0;
        CHECK(mb_render_clear_visual(1) == 1 && dxgi3_trim_count == trims2 + 1);
        CHECK(!d3d_passes.lv[0].t && !d3d_passes.bl_lv[0].t && !d3d_passes.bl_py[0].t);
        mb_render_set_size(1024, 768, 1024.0, 768.0, 1.0);
        c1.resize_hr = E_FAIL;
        CHECK(mb_render_clear_visual(1) == 1 && chain_w == 1024 && dxgi3_trim_count == trims2 + 1);
        CHECK(mb_render_clear_visual(1) == 1 && chain_w == 16 && dxgi3_trim_count == trims2 + 2);
        glass_free();
        if (failed == 0) printf("win_vbuf: clear_visual releases oversized shared buffers ok\n");
        dcanvas = NULL;
        dtarget = NULL;
        rw->visual_cleared = 0;
        rw->present_unskipped = 0;
        commit_after_present = false;
        rw->commit_owed = 0;
        dcomp = saved_dc;
        rw = &render_wins[0];
        if (vbuf) vbuf->Release(), vbuf = NULL;
        vbuf_cap = 0;
        if (failed == 0) printf("win_vbuf: clear_visual trims its surface ok\n");
      }

      // Clean up temporary HWNDs and restore offscreen render_wins[0..1] state.
      rw = &render_wins[1];
      if (rtv) rtv->Release();
      chain = NULL;
      rtv = NULL;
      target_hwnd = NULL;
      render_win_fresh(&render_wins[1]);
      rw = &render_wins[0];
      if (rtv) rtv->Release();
      chain = NULL;
      rtv = saved_rtv0;
      fb_w = saved_fbw0;
      fb_h = saved_fbh0;
      chain_w = saved_cw0;
      chain_h = saved_ch0;
      target_hwnd = saved_hwnd0;
      rw = saved_rw;
      is_offscreen_mode = prev_off;
      if (t0) t0->Release();
      if (t1) t1->Release();
    }
    if (h0) DestroyWindow(h0);
    if (h1) DestroyWindow(h1);
  }

  // 25. Wave G6 regression: real win_try_recover_hardware() probe failure (preserves WARP without teardown),
  // probe success via mb_render_present_opts (tears down & rebuilds, returns 0 skipping stale pre-teardown inst,
  // then next frame renders cleanly), and mb_render_display_changed() immediate probe arming.
  {
    static int g6_probe_ret = 0;
    static int g6_probe_calls = 0;
    auto probe_cb = +[]() -> int { g6_probe_calls++; return g6_probe_ret; };
    test_hw_probe_fn = probe_cb;
    float red_inst[MB_INST];
    fill_p0_rect(red_inst, 0.0, 0.0, 16.0, 16.0, 0.0, 1.0, 0.0, 0.0, 1.0, 0.0);

    CHECK(mb_render_is_software_fallback() == 0);
    // A software adapter from the first (WARP made so, or the Basic Render Driver the system gave): said as the
    // fallback is, glass drawn solid by it; not in an offscreen run (an offscreen render's pictures, WARP whatever the machine
    // has), nor with INVAR_GLASS=liquid (CI's WARP runs that check the glass's real drawing).
    {
      int offscreen_was = is_offscreen_mode;
      is_offscreen_mode = 0;
      glass_kept = 0;
      device_is_software = 1;
      CHECK(mb_render_is_software_fallback() == 1);
      glass_kept = 1;
      CHECK(mb_render_is_software_fallback() == 0);
      glass_kept = -1;
      SetEnvironmentVariableW(L"INVAR_GLASS", L"liquid");
      CHECK(mb_render_is_software_fallback() == 0 && glass_kept == 1);
      SetEnvironmentVariableW(L"INVAR_GLASS", NULL);
      glass_kept = -1;
      CHECK(mb_render_is_software_fallback() == 1 && glass_kept == 0);
      is_offscreen_mode = 1;
      CHECK(mb_render_is_software_fallback() == 0);
      is_offscreen_mode = offscreen_was;
      device_is_software = 0;
      glass_kept = -1;
      CHECK(mb_render_is_software_fallback() == 0);
    }
    using_warp_fallback = 1;
    warp_hw_probe_at_ms = GetTickCount64() + 60000ULL;
    cached_refresh_ms = 8.33;
    CHECK(mb_render_is_software_fallback() == 1);
    mb_render_display_changed();
    CHECK(cached_refresh_ms == 0.0);
    CHECK(warp_hw_probe_at_ms == 0);

    // 25a. Probe fails: WARP device stays intact (no teardown/rebuild), next probe deferred 60s.
    g6_probe_ret = 0;
    g6_probe_calls = 0;
    uint32_t reb0 = dev_rebuild_count;
    ID3D11Device *dev0 = dev;
    CHECK(win_try_recover_hardware() == 0);
    CHECK(g6_probe_calls == 1);
    CHECK(using_warp_fallback == 1 && mb_render_is_software_fallback() == 1);
    CHECK(dev == dev0 && dev_rebuild_count == reb0);
    CHECK(warp_hw_probe_at_ms > GetTickCount64());

    // 25b. Probe succeeds inside mb_render_present_opts: tears down & rebuilds device, returns 0 so stale
    // pre-teardown atlas `inst` is NOT presented, clears using_warp_fallback, and next frame submits cleanly.
    mb_render_display_changed();
    g6_probe_ret = 1;
    CHECK(mb_render_present_opts(red_inst, 1, 0.0, 0.0, 0.0, 0) == 0);
    CHECK(g6_probe_calls == 2);
    CHECK(dev_rebuild_count == reb0 + 1);
    CHECK(using_warp_fallback == 0 && mb_render_is_software_fallback() == 0);
    CHECK(submit(red_inst, 1, 0.0, 0.0, 0.0) == 1);

    test_hw_probe_fn = NULL;
  }

  // 26. Windows display-off / session-lock / system-suspend rendering gate (win_suspend.h + mb_render_trim_all):
  //     (a) state transitions for GUID_CONSOLE_DISPLAY_STATE (off/on/dimmed), WM_WTSSESSION_CHANGE
  //         (lock/unlock/console+remote disconnect+connect), and WM_POWERBROADCAST (suspend/resume),
  //         including overlapping lock + display-off;
  //     (b) visible window away/state-bits/adaptive-step gating while suspended, minimized, or hidden;
  //     (c) dirty/paced frame deferral & restore on show, plus mb_win_paced_fallback_ms anti-spin;
  //     (d) real D3D11 WARP + visible HWND verifying mb_render_trim_all() trims VRAM & calls IDXGIDevice3::Trim()
  //         without presenting a 16x16 clear frame, while ordinary mb_render_trim() leaves visible windows intact.
  {
    // 26a. State transitions & overlapping reasons.
    MbWinSuspend s;
    memset(&s, 0, sizeof s);
    CHECK(mb_win_suspend_active(&s) == 0);
    // Display dimmed (2) stays active; display off (0) enters suspend; dimmed (2) exits; on (1) stays active.
    CHECK(mb_win_suspend_on_display_state(&s, 2) == MB_WIN_SUSPEND_UNCHANGED);
    CHECK(mb_win_suspend_active(&s) == 0);
    CHECK(mb_win_suspend_on_display_state(&s, 0) == MB_WIN_SUSPEND_ENTERED);
    CHECK(mb_win_suspend_active(&s) == 1);
    CHECK(mb_win_suspend_on_display_state(&s, 0) == MB_WIN_SUSPEND_UNCHANGED);
    CHECK(mb_win_suspend_on_display_state(&s, 2) == MB_WIN_SUSPEND_EXITED);
    CHECK(mb_win_suspend_active(&s) == 0);
    CHECK(mb_win_suspend_on_display_state(&s, 1) == MB_WIN_SUSPEND_UNCHANGED);

    // Lock + display off overlap: waking the display while still locked must stay suspended until unlock.
    CHECK(mb_win_suspend_on_wts_change(&s, MB_WIN_WTS_SESSION_LOCK) == MB_WIN_SUSPEND_ENTERED);
    CHECK(mb_win_suspend_on_display_state(&s, 0) == MB_WIN_SUSPEND_UNCHANGED);
    CHECK(mb_win_suspend_on_display_state(&s, 1) == MB_WIN_SUSPEND_UNCHANGED);
    CHECK(mb_win_suspend_active(&s) == 1);
    CHECK(mb_win_suspend_on_wts_change(&s, MB_WIN_WTS_SESSION_UNLOCK) == MB_WIN_SUSPEND_EXITED);
    CHECK(mb_win_suspend_active(&s) == 0);

    // Session disconnect / reconnect and system suspend / resume.
    CHECK(mb_win_suspend_on_wts_change(&s, MB_WIN_WTS_REMOTE_DISCONNECT) == MB_WIN_SUSPEND_ENTERED);
    CHECK(mb_win_suspend_on_power_event(&s, MB_WIN_PBT_APMSUSPEND) == MB_WIN_SUSPEND_UNCHANGED);
    CHECK(mb_win_suspend_on_power_event(&s, MB_WIN_PBT_APMRESUMEAUTOMATIC) == MB_WIN_SUSPEND_UNCHANGED);
    CHECK(mb_win_suspend_active(&s) == 1);
    CHECK(mb_win_suspend_on_wts_change(&s, MB_WIN_WTS_REMOTE_CONNECT) == MB_WIN_SUSPEND_EXITED);
    CHECK(mb_win_suspend_active(&s) == 0);
    CHECK(mb_win_suspend_on_power_event(&s, MB_WIN_PBT_APMSUSPEND) == MB_WIN_SUSPEND_ENTERED);
    CHECK(mb_win_suspend_on_power_event(&s, MB_WIN_PBT_APMRESUMESUSPEND) == MB_WIN_SUSPEND_EXITED);
    CHECK(mb_win_suspend_active(&s) == 0);

    // 26b. Visibility, app_state bits, and adaptive glass step gating.
    CHECK(mb_win_window_away(1280, 720, 1, 0, 0) == 0);
    CHECK(mb_win_window_away(1280, 720, 1, 0, 1) == 1);  // visible + non-iconic, but display/session suspended
    CHECK(mb_win_window_away(1280, 720, 0, 0, 0) == 1);  // hidden
    CHECK(mb_win_window_away(1280, 720, 1, 1, 0) == 1);  // minimized
    CHECK(mb_win_state_bits_for(1, 1, 0, 1, 0) == 3);
    CHECK(mb_win_state_bits_for(1, 1, 0, 1, 1) == 0);    // suspended => shown=0, front=0
    CHECK(mb_win_should_step_adaptive(1, 0) == 1);
    CHECK(mb_win_should_step_adaptive(1, 1) == 0);       // away/suspended => no adaptive GPU step

    // 26c. Dirty/paced frame deferral & restore + DWM timing failure anti-spin fallback.
    int wf = 0, def = 0;
    double pa = 1234.5, pm = 0.5;
    mb_win_defer_frame_on_away(&wf, &pa, &pm, &def, 0);
    CHECK(wf == 0 && pa < 0.0 && pm == 0.0 && def == 1);
    CHECK(mb_win_restore_frame_on_show(&wf, &def, 0) == 1);
    CHECK(wf == 1 && def == 0);
    // Adaptive settling alone also records deferred_frame when going away.
    wf = 0; pa = -1.0; pm = 0.0; def = 0;
    mb_win_defer_frame_on_away(&wf, &pa, &pm, &def, 1);
    CHECK(def == 1);
    CHECK(mb_win_paced_fallback_ms(10.0) == 100.0);
    CHECK(mb_win_paced_fallback_ms(60.0) == 0.0);

    // 26d. Real D3D11 WARP + visible HWND: mb_render_trim_all() trims even visible windows without presenting 16x16.
    HWND hs = CreateWindowExW(WS_EX_NOACTIVATE, L"STATIC", L"suspend_w0", WS_OVERLAPPEDWINDOW | WS_VISIBLE, 0, 0, 64, 64,
                              NULL, NULL, NULL, NULL);
    CHECK(hs != NULL);
    if (hs) {
      int prev_off = is_offscreen_mode;
      RenderWin *saved_rw = rw;
      rw = &render_wins[0];
      ID3D11RenderTargetView *saved_rtv = rtv;
      int saved_fbw = fb_w, saved_fbh = fb_h, saved_cw = chain_w, saved_ch = chain_h;
      HWND saved_hwnd = target_hwnd;
      is_offscreen_mode = 0;

      struct SuspendChain final : public IDXGISwapChain1 {
        ID3D11Texture2D *tex = NULL;
        int resize_calls = 0, present_calls = 0;
        HRESULT STDMETHODCALLTYPE QueryInterface(REFIID, void **) override { return E_NOINTERFACE; }
        ULONG STDMETHODCALLTYPE AddRef() override { return 1; }
        ULONG STDMETHODCALLTYPE Release() override { return 1; }
        HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID, UINT, const void *) override { return E_NOTIMPL; }
        HRESULT STDMETHODCALLTYPE SetPrivateDataInterface(REFGUID, const IUnknown *) override { return E_NOTIMPL; }
        HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID, UINT *, void *) override { return E_NOTIMPL; }
        HRESULT STDMETHODCALLTYPE GetParent(REFIID, void **) override { return E_NOTIMPL; }
        HRESULT STDMETHODCALLTYPE GetDevice(REFIID, void **) override { return E_NOTIMPL; }
        HRESULT STDMETHODCALLTYPE Present(UINT, UINT) override { present_calls++; return S_OK; }
        HRESULT STDMETHODCALLTYPE GetBuffer(UINT, REFIID, void **pp) override {
          if (!tex) return E_FAIL;
          tex->AddRef();
          *pp = tex;
          return S_OK;
        }
        HRESULT STDMETHODCALLTYPE SetFullscreenState(BOOL, IDXGIOutput *) override { return E_NOTIMPL; }
        HRESULT STDMETHODCALLTYPE GetFullscreenState(BOOL *, IDXGIOutput **) override { return E_NOTIMPL; }
        HRESULT STDMETHODCALLTYPE GetDesc(DXGI_SWAP_CHAIN_DESC *) override { return E_NOTIMPL; }
        HRESULT STDMETHODCALLTYPE ResizeBuffers(UINT, UINT, UINT, DXGI_FORMAT, UINT) override {
          resize_calls++;
          return S_OK;
        }
        HRESULT STDMETHODCALLTYPE ResizeTarget(const DXGI_MODE_DESC *) override { return E_NOTIMPL; }
        HRESULT STDMETHODCALLTYPE GetContainingOutput(IDXGIOutput **) override { return E_NOTIMPL; }
        HRESULT STDMETHODCALLTYPE GetFrameStatistics(DXGI_FRAME_STATISTICS *) override { return E_NOTIMPL; }
        HRESULT STDMETHODCALLTYPE GetLastPresentCount(UINT *) override { return E_NOTIMPL; }
        HRESULT STDMETHODCALLTYPE GetDesc1(DXGI_SWAP_CHAIN_DESC1 *) override { return E_NOTIMPL; }
        HRESULT STDMETHODCALLTYPE GetFullscreenDesc(DXGI_SWAP_CHAIN_FULLSCREEN_DESC *) override { return E_NOTIMPL; }
        HRESULT STDMETHODCALLTYPE GetHwnd(HWND *) override { return E_NOTIMPL; }
        HRESULT STDMETHODCALLTYPE GetCoreWindow(REFIID, void **) override { return E_NOTIMPL; }
        HRESULT STDMETHODCALLTYPE Present1(UINT, UINT, const DXGI_PRESENT_PARAMETERS *) override {
          present_calls++;
          return S_OK;
        }
        BOOL STDMETHODCALLTYPE IsTemporaryMonoSupported() override { return FALSE; }
        HRESULT STDMETHODCALLTYPE GetRestrictToOutput(IDXGIOutput **) override { return E_NOTIMPL; }
        HRESULT STDMETHODCALLTYPE SetBackgroundColor(const DXGI_RGBA *) override { return E_NOTIMPL; }
        HRESULT STDMETHODCALLTYPE GetBackgroundColor(DXGI_RGBA *) override { return E_NOTIMPL; }
        HRESULT STDMETHODCALLTYPE SetRotation(DXGI_MODE_ROTATION) override { return E_NOTIMPL; }
        HRESULT STDMETHODCALLTYPE GetRotation(DXGI_MODE_ROTATION *) override { return E_NOTIMPL; }
      };

      D3D11_TEXTURE2D_DESC td = {};
      td.Width = 16;
      td.Height = 16;
      td.MipLevels = 1;
      td.ArraySize = 1;
      td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
      td.SampleDesc.Count = 1;
      td.Usage = D3D11_USAGE_DEFAULT;
      td.BindFlags = D3D11_BIND_RENDER_TARGET;
      ID3D11Texture2D *t0 = NULL;
      CHECK(SUCCEEDED(dev->CreateTexture2D(&td, NULL, &t0)));
      SuspendChain sc;
      sc.tex = t0;
      target_hwnd = hs;
      chain = &sc;
      rtv = NULL;
      fb_w = chain_w = 128;
      fb_h = chain_h = 128;
      rw->shown_ok = 1;
      rw->swap_needs_full = 0;
      D3D11_BUFFER_DESC bd = {};
      bd.ByteWidth = 256;
      bd.Usage = D3D11_USAGE_DYNAMIC;
      bd.BindFlags = D3D11_BIND_VERTEX_BUFFER;
      bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
      if (vbuf) vbuf->Release(), vbuf = NULL;
      CHECK(SUCCEEDED(dev->CreateBuffer(&bd, NULL, &vbuf)));
      vbuf_cap = 256;

      // Ordinary mb_render_trim() must NOT trim a visible non-iconic window.
      uint32_t tr0 = dxgi3_trim_count;
      CHECK((mb_render_trim() & 1u) == 0u);
      CHECK(vbuf != NULL && fb_w == 128 && sc.resize_calls == 0 && dxgi3_trim_count == tr0);

      // Display-off / session-lock mb_render_trim_all() MUST trim transient buffers & call IDXGIDevice3::Trim(),
      // while leaving the visible window's swap chain intact (no 16x16 ResizeBuffers or Present) to prevent wake flashes.
      CHECK((mb_render_trim_all() & 1u) == 0u);  // (its buffer kept: a frame begun on it not lost)
      CHECK(vbuf == NULL && fb_w == 128 && fb_h == 128 && sc.resize_calls == 0);
      CHECK(sc.present_calls == 0);
      CHECK(rw->shown_ok == 0 && rw->swap_needs_full == 1);
      CHECK(dxgi3_trim_count == tr0 + 1);

      if (rtv) rtv->Release();
      chain = NULL;
      rtv = saved_rtv;
      fb_w = saved_fbw;
      fb_h = saved_fbh;
      chain_w = saved_cw;
      chain_h = saved_ch;
      target_hwnd = saved_hwnd;
      rw = saved_rw;
      is_offscreen_mode = prev_off;
      if (t0) t0->Release();
      DestroyWindow(hs);
    }
    // 26e. RDP connect clearing stale display_off + fail-open recovery on input and activation.
    {
      MbWinSuspend rdp;
      memset(&rdp, 0, sizeof rdp);
      // Physical console monitor off + RDP connect: display_off must clear while session_locked stays held until unlock.
      CHECK(mb_win_suspend_on_display_state(&rdp, 0) == MB_WIN_SUSPEND_ENTERED);
      CHECK(mb_win_suspend_on_wts_change(&rdp, MB_WIN_WTS_SESSION_LOCK) == MB_WIN_SUSPEND_UNCHANGED);
      CHECK(mb_win_suspend_on_wts_change(&rdp, MB_WIN_WTS_REMOTE_CONNECT) == MB_WIN_SUSPEND_UNCHANGED);
      CHECK(rdp.display_off == 0 && rdp.session_locked == 1 && mb_win_suspend_active(&rdp) == 1);
      CHECK(mb_win_suspend_on_wts_change(&rdp, MB_WIN_WTS_SESSION_UNLOCK) == MB_WIN_SUSPEND_EXITED);
      CHECK(mb_win_suspend_active(&rdp) == 0);

      // Unlocked RDP connect directly exits stale display_off.
      CHECK(mb_win_suspend_on_display_state(&rdp, 0) == MB_WIN_SUSPEND_ENTERED);
      CHECK(mb_win_suspend_on_wts_change(&rdp, MB_WIN_WTS_REMOTE_CONNECT) == MB_WIN_SUSPEND_EXITED);
      CHECK(mb_win_suspend_active(&rdp) == 0);

      // Programmatic activation while display is off (unlocked) MUST NOT clear display_off.
      CHECK(mb_win_suspend_on_display_state(&rdp, 0) == MB_WIN_SUSPEND_ENTERED);
      CHECK(mb_win_suspend_on_activate(&rdp, 0, 1) == MB_WIN_SUSPEND_UNCHANGED);
      CHECK(rdp.display_off == 1 && mb_win_suspend_active(&rdp) == 1);
      CHECK(mb_win_suspend_on_display_state(&rdp, 1) == MB_WIN_SUSPEND_EXITED);
      CHECK(mb_win_suspend_active(&rdp) == 0);

      // Activation clears system_suspended, keeps session_locked unless WTS confirms unlocked (0),
      // and keeps session_disconnected unless WTS confirms connected (1).
      CHECK(mb_win_suspend_on_power_event(&rdp, MB_WIN_PBT_APMSUSPEND) == MB_WIN_SUSPEND_ENTERED);
      CHECK(mb_win_suspend_on_wts_change(&rdp, MB_WIN_WTS_SESSION_LOCK) == MB_WIN_SUSPEND_UNCHANGED);
      CHECK(mb_win_suspend_on_wts_change(&rdp, MB_WIN_WTS_REMOTE_DISCONNECT) == MB_WIN_SUSPEND_UNCHANGED);
      CHECK(mb_win_suspend_on_activate(&rdp, 1, 0) == MB_WIN_SUSPEND_UNCHANGED);
      CHECK(rdp.system_suspended == 0 && rdp.session_locked == 1 && rdp.session_disconnected == 1);
      CHECK(mb_win_suspend_on_activate(&rdp, -1, -1) == MB_WIN_SUSPEND_UNCHANGED);
      CHECK(rdp.session_locked == 1 && rdp.session_disconnected == 1);
      CHECK(mb_win_suspend_on_activate(&rdp, 0, 0) == MB_WIN_SUSPEND_UNCHANGED);
      CHECK(rdp.session_locked == 0 && rdp.session_disconnected == 1);
      CHECK(mb_win_suspend_on_activate(&rdp, 0, 1) == MB_WIN_SUSPEND_EXITED);
      CHECK(mb_win_suspend_active(&rdp) == 0);

      // Direct user input clears display_off + system_suspended; respects explicit WTS lock/disconnect (1 / 0),
      // and fails open when WTS is unlocked/connected or unavailable (-1).
      CHECK(mb_win_suspend_on_display_state(&rdp, 0) == MB_WIN_SUSPEND_ENTERED);
      CHECK(mb_win_suspend_on_wts_change(&rdp, MB_WIN_WTS_SESSION_LOCK) == MB_WIN_SUSPEND_UNCHANGED);
      CHECK(mb_win_suspend_on_input(&rdp, 1, 1) == MB_WIN_SUSPEND_UNCHANGED);
      CHECK(rdp.display_off == 0 && rdp.session_locked == 1 && mb_win_suspend_active(&rdp) == 1);
      CHECK(mb_win_suspend_on_input(&rdp, -1, -1) == MB_WIN_SUSPEND_EXITED);
      CHECK(mb_win_suspend_active(&rdp) == 0);
      CHECK(mb_win_suspend_on_wts_change(&rdp, MB_WIN_WTS_REMOTE_DISCONNECT) == MB_WIN_SUSPEND_ENTERED);
      CHECK(mb_win_suspend_on_input(&rdp, 0, 0) == MB_WIN_SUSPEND_UNCHANGED);
      CHECK(rdp.session_disconnected == 1);
      CHECK(mb_win_suspend_on_input(&rdp, 0, 1) == MB_WIN_SUSPEND_EXITED);
      CHECK(mb_win_suspend_active(&rdp) == 0);
    }

    // 26f. Real Win32 HWND + WNDPROC wiring test: RegisterPowerSettingNotification(GUID_SESSION_DISPLAY_STATUS),
    //      LoadLibraryExW(wtsapi32.dll, LOAD_LIBRARY_SEARCH_SYSTEM32), and synthetic WM_POWERBROADCAST /
    //      WM_WTSSESSION_CHANGE / WM_ACTIVATE dispatch.
    {
      static const GUID guid_session_display = {
          0x2b84c20e, 0xad23, 0x4ddf, {0x93, 0xdb, 0x05, 0xff, 0xbd, 0x7e, 0xfc, 0xa5}};
      struct WiringCtx {
        MbWinSuspend susp;
        int enter_count;
        int exit_count;
      };
      struct WiringWnd {
        static LRESULT CALLBACK proc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
          static const GUID kGuidSessionDisplay = {
              0x2b84c20e, 0xad23, 0x4ddf, {0x93, 0xdb, 0x05, 0xff, 0xbd, 0x7e, 0xfc, 0xa5}};
          WiringCtx *c = (WiringCtx *)GetWindowLongPtrW(h, GWLP_USERDATA);
          if (c) {
            int edge = MB_WIN_SUSPEND_UNCHANGED;
            if (msg == WM_POWERBROADCAST && wp == PBT_POWERSETTINGCHANGE && lp) {
              const POWERBROADCAST_SETTING *ps = (const POWERBROADCAST_SETTING *)lp;
              if (IsEqualGUID(ps->PowerSetting, kGuidSessionDisplay) && ps->DataLength >= sizeof(DWORD)) {
                DWORD st = 1;
                memcpy(&st, ps->Data, sizeof(DWORD));
                edge = mb_win_suspend_on_display_state(&c->susp, (unsigned long)st);
              }
            } else if (msg == MB_WIN_WM_WTSSESSION_CHANGE) {
              edge = mb_win_suspend_on_wts_change(&c->susp, (unsigned long)wp);
            } else if (msg == WM_ACTIVATE && LOWORD(wp) != WA_INACTIVE && mb_win_suspend_active(&c->susp)) {
              edge = mb_win_suspend_on_activate(&c->susp, 0, 1);
            }
            if (edge == MB_WIN_SUSPEND_ENTERED) c->enter_count++;
            else if (edge == MB_WIN_SUSPEND_EXITED) c->exit_count++;
          }
          return DefWindowProcW(h, msg, wp, lp);
        }
      };
      WiringCtx wctx = {};
      WNDCLASSEXW wc = {};
      wc.cbSize = sizeof wc;
      wc.lpfnWndProc = WiringWnd::proc;
      wc.hInstance = GetModuleHandleW(NULL);
      wc.lpszClassName = L"MbWinSuspendWiringTestClass";
      ATOM cls = RegisterClassExW(&wc);
      CHECK(cls != 0);
      HWND hw = CreateWindowExW(0, wc.lpszClassName, L"suspend_wire", WS_OVERLAPPEDWINDOW, 0, 0, 64, 64,
                                NULL, NULL, wc.hInstance, NULL);
      CHECK(hw != NULL);
      if (hw) {
        SetWindowLongPtrW(hw, GWLP_USERDATA, (LONG_PTR)&wctx);
        HPOWERNOTIFY pn = RegisterPowerSettingNotification(hw, &guid_session_display, DEVICE_NOTIFY_WINDOW_HANDLE);
        CHECK(pn != NULL);
        if (pn) UnregisterPowerSettingNotification(pn);

        HMODULE wts = LoadLibraryExW(L"wtsapi32.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
        CHECK(wts != NULL);
        if (wts) {
          typedef BOOL(WINAPI *reg_fn)(HWND, DWORD);
          typedef BOOL(WINAPI *unreg_fn)(HWND);
          reg_fn rfn = (reg_fn)GetProcAddress(wts, "WTSRegisterSessionNotification");
          unreg_fn ufn = (unreg_fn)GetProcAddress(wts, "WTSUnRegisterSessionNotification");
          CHECK(rfn != NULL && ufn != NULL);
          if (rfn && ufn && rfn(hw, 0 /* NOTIFY_FOR_THIS_SESSION */)) ufn(hw);
          FreeLibrary(wts);
        }

        // Reset counters after any initial synchronous OS power notification and drive deterministic messages.
        memset(&wctx, 0, sizeof wctx);
        struct {
          GUID PowerSetting;
          DWORD DataLength;
          DWORD Data;
        } pbs = {guid_session_display, sizeof(DWORD), 0};
        SendMessageW(hw, WM_POWERBROADCAST, PBT_POWERSETTINGCHANGE, (LPARAM)&pbs);
        CHECK(mb_win_suspend_active(&wctx.susp) == 1 && wctx.enter_count == 1 && wctx.exit_count == 0);
        // Programmatic WM_ACTIVATE while display is off MUST NOT exit suspend.
        SendMessageW(hw, WM_ACTIVATE, WA_ACTIVE, 0);
        CHECK(mb_win_suspend_active(&wctx.susp) == 1 && wctx.exit_count == 0);
        // Display on exits suspend.
        pbs.Data = 1;
        SendMessageW(hw, WM_POWERBROADCAST, PBT_POWERSETTINGCHANGE, (LPARAM)&pbs);
        CHECK(mb_win_suspend_active(&wctx.susp) == 0 && wctx.exit_count == 1);
        // WTS lock -> unlock transitions cleanly.
        SendMessageW(hw, MB_WIN_WM_WTSSESSION_CHANGE, MB_WIN_WTS_SESSION_LOCK, 0);
        CHECK(mb_win_suspend_active(&wctx.susp) == 1 && wctx.enter_count == 2);
        SendMessageW(hw, MB_WIN_WM_WTSSESSION_CHANGE, MB_WIN_WTS_SESSION_UNLOCK, 0);
        CHECK(mb_win_suspend_active(&wctx.susp) == 0 && wctx.exit_count == 2);

        SetWindowLongPtrW(hw, GWLP_USERDATA, 0);
        DestroyWindow(hw);
      }
      if (cls) UnregisterClassW(wc.lpszClassName, wc.hInstance);
    }
  }

  // 27. bands.h mb_pieces D3D11 WARP bit-exact parity for filled+bordered rects (regular, translucent, cutout, thick)
  //     and tailed bubbles (pad_w=-1/-2, bordered translucent @3x, a[4]-only fallback, ts=0.55 clamp).
  {
    struct {
      float bw, ba, pad_w, rr, rc, fill_a, scale;
      float w, h;
      int only_a4;
    } cases[8] = {
      {2.0f, 0.85f, 0.0f, 18.0f, 0.0f, 1.0f, 2.0f, 320.0f, 260.0f, 0},
      {1.0f, -1.0f, 0.0f, 42.0f, 0.0f, 1.0f, 2.0f, 320.0f, 260.0f, 0},
      {3.0f, 0.75f, 0.0f, 20.0f, 0.0f, 0.65f, 3.0f, 320.0f, 260.0f, 0},
      {10.0f, 1.0f, 0.0f, 20.0f, 0.0f, 1.0f, 2.0f, 320.0f, 260.0f, 0},
      {0.0f, 0.0f, -1.0f, 18.0f, 24.0f, 1.0f, 2.0f, 320.0f, 260.0f, 0},
      {1.5f, 0.9f, -2.0f, 18.0f, 0.0f, 0.72f, 3.0f, 320.0f, 260.0f, 0},
      {0.0f, 0.0f, -1.0f, 16.0f, 0.0f, 1.0f, 2.0f, 320.0f, 260.0f, 1},
      {0.0f, 0.0f, -1.0f, 0.0f, 0.0f, 1.0f, 3.0f, 960.0f, 19.5f, 0},
    };
    int f0 = failed;
    size_t saved_out_len = test_out_bytes_len;
    for (int ci = 0; ci < 8; ci++) {
      double sc = (double)cases[ci].scale;
      double lw = (double)cases[ci].w + 80.0;
      double lh = (double)cases[ci].h + 60.0;
      int32_t pw = (int32_t)(lw * sc + 0.5);
      int32_t ph = (int32_t)(lh * sc + 0.5);
      size_t nbytes = (size_t)pw * (size_t)ph * 4u;
      uint8_t *pa = (uint8_t *)malloc(nbytes);
      uint8_t *pb = (uint8_t *)malloc(nbytes);
      CHECK(pa != NULL && pb != NULL);
      if (pa && pb) {
        float a[MB_INST], b[MB_INST];
        memset(a, 0, sizeof a);
        a[0] = 30.0f; a[1] = 20.0f; a[2] = cases[ci].w; a[3] = cases[ci].h;
        a[4] = cases[ci].rr;
        a[5] = 0.0f;
        a[6] = cases[ci].bw;
        a[8] = 0.30f; a[9] = 0.62f; a[10] = 0.88f; a[11] = cases[ci].fill_a;
        a[12] = 0.15f; a[13] = 0.25f; a[14] = 0.35f; a[15] = cases[ci].ba;
        a[16] = 0.0f; a[17] = 0.0f; a[18] = (float)lw; a[19] = (float)lh;
        a[23] = cases[ci].pad_w;
        if (!cases[ci].only_a4) { a[36] = a[37] = a[38] = a[39] = cases[ci].rr; }
        if (cases[ci].rc > 0.0f) {
          // (its rounded rect whole, 60..63; its square cut that grown by a point: scene.pion's push_box_clip)
          a[60] = 20.0f; a[61] = 10.0f; a[62] = (float)(lw - 20.0); a[63] = (float)(lh - 10.0);
          a[16] = 19.0f; a[17] = 9.0f; a[18] = (float)(lw - 19.0); a[19] = (float)(lh - 9.0);
          a[24] = a[25] = a[26] = a[27] = cases[ci].rc;
          a[28] = a[29] = a[30] = a[31] = 1.0f;
        }
        MBStrip to = mb_strip(0, 0, pw, ph);
        MBStrip st[MB_STRIPS];
        int nb = mb_bands(a, 0, 1, cases[ci].scale, to, st);
        CHECK(nb > 0);
        int flat_n = 0;
        for (int k = 0; k < nb; k++) if (st[k].flat) flat_n++;
        CHECK(flat_n > 0);
        // Offscreen negative orc bypasses mb_pieces without affecting any viewport pixel.
        memcpy(b, a, sizeof b);
        b[40] = (float)(lw + 500.0); b[41] = (float)(lh + 500.0);
        b[42] = (float)(lw + 520.0); b[43] = (float)(lh + 520.0);
        b[44] = b[45] = b[46] = b[47] = -4.0f;
        CHECK(mb_bands(b, 0, 1, cases[ci].scale, to, st) == -1);
        test_out_bytes_len = nbytes;
        CHECK(mb_render_pixels_of(a, 1, 0.95, 0.95, 0.96, sc, pw, ph, pa) == 1);
        CHECK(mb_render_pixels_of(b, 1, 0.95, 0.95, 0.96, sc, pw, ph, pb) == 1);
        CHECK(memcmp(pa, pb, nbytes) == 0);
      }
      free(pa);
      free(pb);
    }
    test_out_bytes_len = saved_out_len;
    if (failed == f0) printf("win_vbuf: bands_border_and_tail_parity ok\n");
  }

  // 23c7. Which frames wait for the compositor (frozen clock so a test thread held up changes no answer).
  {
    int f0 = failed;
    // (the pacing asks only whether there is a composition: any will do where the machine makes none)
    auto *dcomp0 = dcomp;
    if (!dcomp) dcomp = (decltype(dcomp))(uintptr_t)1;
    double time0 = test_present_time_ms;
    test_present_time_ms = 100000.0;
    pace_relock = 0;
    // On time: waited for. Late by a beat or by sixty while the frames go on: the next begun at once.
    CHECK(pace_flushes(50.0, 0.0) == 1);
    CHECK(pace_flushes(50.0, 1.2) == 0);
    CHECK(pace_flushes(50.0, 60.2) == 0);
    // Two windows in a round: what one presented owes is waited for, though the other's frame, drawn after, owes nothing.
    {
      RenderWin *back = rw;
      double was = test_dwm_period_ms;
      int flushes0 = test_dwm_flushes;
      test_dwm_period_ms = 50.0;
      mb_render_pace_stopped();
      mb_render_use(1);
      pace_owed = 1;
      mb_render_use(0);
      pace_owed = 0;
      render_pace_beats(1, 1);
      CHECK(test_dwm_flushes == flushes0 + 1);
      render_pace_beats(1, 1);
      CHECK(test_dwm_flushes == flushes0 + 1);
      test_dwm_period_ms = was;
      rw = back;
    }
    // The next counts from the beat gone by, not from when the late one was done: late in its turn where its work ends
    // past the beat after.
    LARGE_INTEGER f, now;
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&now);
    CHECK(pace_flushes(50.0, 1.8) == 0);
    double gone = win_now_qpc_ms() - pace_let_go_last();
    CHECK(gone > 35.0 && gone < 45.0);
    // The first after the frames stopped waits, however long ago the last was.
    test_present_time_ms = time0;
    double was = test_dwm_period_ms;
    double periods[2] = {50.0, 5.0};
    for (int i = 0; i < 2; i++) {
      test_dwm_period_ms = periods[i];
      QueryPerformanceCounter(&now);
      pace_let_go(win_now_qpc_ms() - 60000.0);
      mb_render_pace_stopped();
      pace_owed = 1;
      int flushes0 = test_dwm_flushes;
      QueryPerformanceCounter(&now);
      render_pace_beats(1, 1);
      // (by the compositor, or, on a fast display, timed: to the beat after, its margin past it)
      LARGE_INTEGER to;
      QueryPerformanceCounter(&to);
      double beat = periods[i] * (double)f.QuadPart / 1000.0;
      if (i == 0) CHECK(test_dwm_flushes == flushes0 + 1);
      else CHECK(test_dwm_flushes == flushes0 && floor((double)to.QuadPart / beat) > floor((double)now.QuadPart / beat));
    }
    test_dwm_period_ms = was;
    // A display of any rate up to 2000 Hz is known by its own, not taken for one of 60.
    double rates[4] = {60.0, 240.0, 500.04, 540.0};
    for (double hz : rates) {
      test_dwm_period_ms = 1000.0 / hz;
      cached_refresh_ms = 0.0;
      CHECK(fabs(win_refresh_period_ms() - 1000.0 / hz) < 0.01);
    }
    test_dwm_period_ms = was;
    cached_refresh_ms = 0.0;
    // A held or newly shown window's frame waits for the compositor, late or not.
    test_present_time_ms = 100000.0;
    pace_must_flush = 1;
    CHECK(pace_flushes(50.0, 1.2) == 1);
    test_present_time_ms = time0;
    dcomp = dcomp0;
    if (failed == f0) printf("win_vbuf: pace_idle_flush ok\n");
  }

  // 23c8. Two windows on two displays: each has as many frames as its own display shows, whichever is the primary, and
  // a window that leaves its display goes by the one it comes to. (By a clock that is played.)
  {
    int f0 = failed;
    auto *dcomp0 = dcomp;
    if (!dcomp) dcomp = (decltype(dcomp))(uintptr_t)1;
    double was = test_dwm_period_ms, time0 = test_present_time_ms, clock = 100000.0;
    RenderWin *back = rw;
    HWND hwnds[2] = {render_win_hwnd(&render_wins[0]), render_win_hwnd(&render_wins[1])};
    pace_relock = 0;
    pace_must_flush = 0;
    pace_owed_take();
    mb_render_pace_stopped();
    // As the loop goes (win_app.c): what is due let go of, each window not held back drawn, the round paced; till the
    // next is due where none drew. The frames of each over 320 ms, the first's work 1 ms and the second's 2.
    int n[2];
    auto play = [&] {
      n[0] = n[1] = 0;
      for (double to = clock + 320.0; clock < to;) {
        mb_render_pace_tick(clock);
        int any = 0;
        for (int k = 0; k < 2; k++) {
          if (mb_render_pace_holds(k)) continue;
          any = 1, n[k]++, clock += 1.0 + k;
          mb_render_use(k);
          pace_owed = 1;
        }
        test_present_time_ms = clock;
        if (any) mb_render_pace();
        double due = mb_render_pace_due_ms();
        if (due > clock) clock = due;
        else if (!any || due < 0.0) break;
      }
    };
    for (int k = 0; k < 2; k++) {
      mb_render_use(k);
      target_hwnd = (HWND)(uintptr_t)(k + 1);
      test_on_display[k] = k + 1;
    }
    struct { double primary, other; } rates[4] = {{16.0, 4.0}, {4.0, 16.0}, {16.0, 6.4}, {6.4, 16.0}};
    int flushes0 = test_dwm_flushes;
    for (auto &r : rates) {
      test_dwm_period_ms = r.primary;
      test_other_ms = r.other;
      mb_render_display_changed();
      int asked = test_rate_asked;
      play();
      CHECK(abs(n[0] - (int)(320.0 / r.primary)) <= 1 && abs(n[1] - (int)(320.0 / r.other)) <= 1);
      // (its rate asked once a display, however often a window goes over the border and back)
      for (int over = 0; over < 100; over++) {
        test_on_display[1] = 1 + over % 2;
        win_own_refresh_ms(&render_wins[1]);
      }
      CHECK(test_rate_asked == asked + 2);
    }
    CHECK(test_dwm_flushes == flushes0);
    // One's frame drawn alone, first after the frames stopped, waits for the next beat of its own display; the other,
    // which drew none, is not held back.
    test_dwm_period_ms = 4.0;
    test_other_ms = 16.0;
    mb_render_display_changed();
    mb_render_pace_tick(clock += 100.0);
    mb_render_pace_stopped();
    test_present_time_ms = clock = ceil(clock / 16.0) * 16.0 + 10.0;
    mb_render_use(1);
    pace_owed = 1;
    mb_render_pace();
    CHECK(!mb_render_pace_holds(0) && mb_render_pace_holds(1) && fabs(mb_render_pace_due_ms() - clock - 6.25) < 0.01);
    double vblank;
    CHECK(fabs(mb_render_beat_ms(&vblank) - 16.0) < 0.01);
    // The one after, its work past the beat after its own: the next begun at once.
    mb_render_pace_tick(clock += 6.25);
    test_present_time_ms = clock += 20.0;
    pace_owed = 1;
    mb_render_pace();
    CHECK(!mb_render_pace_holds(1));
    // The primary's window beside it goes by the primary's beats, where the compositor says they stand.
    test_dwm_vblank_ms = 2.0;
    pace_owed = 1;
    mb_render_use(0);
    pace_owed = 1;
    mb_render_pace();
    CHECK(fabs(fmod(render_wins[0].pace_due_ms, 4.0) - 2.2) < 0.01);
    CHECK(fabs(fmod(render_wins[1].pace_due_ms, 16.0) - 0.25) < 0.01);
    test_dwm_vblank_ms = 0.0;
    mb_render_use(1);
    // Its display's rate is the primary's to a hair (59.94 beside 60), or its display is gone and it stands on the
    // primary: the compositor's beat is waited for, none held back.
    for (int gone = 0; gone < 2; gone++) {
      mb_render_pace_tick(clock += 100.0);
      test_present_time_ms = clock;
      test_dwm_period_ms = 1000.0 / 60.0;
      test_other_ms = gone ? 4.0 : 1001.0 / 60.0;
      test_on_display[1] = gone ? 1 : 2;
      mb_render_display_changed();
      int flushes = test_dwm_flushes;
      mb_render_pace_stopped();
      pace_owed = 1;
      mb_render_pace();
      CHECK(test_dwm_flushes == flushes + 1 && !mb_render_pace_holds(1) && fabs(mb_render_beat_ms(&vblank) - test_dwm_period_ms) < 0.01);
    }
    for (int k = 0; k < 2; k++) {
      mb_render_use(k);
      target_hwnd = hwnds[k];
      test_on_display[k] = 0;
    }
    rw = back;
    test_dwm_period_ms = was;
    test_present_time_ms = time0;
    mb_render_display_changed();
    mb_render_pace_stopped();
    dcomp = dcomp0;
    if (failed == f0) printf("win_vbuf: two_displays_each_its_own ok\n");
  }

  // 23c8b. Clone-mode multi-path refresh rate: do not break on the first matching path when multiple active paths
  // share one viewGdiDeviceName (first may have Numerator==0 or a slower clone); take the shortest valid period.
  {
    int f0 = failed;
    struct FakeInfo {
      static LONG WINAPI get(DISPLAYCONFIG_DEVICE_INFO_HEADER *h) {
        auto *s = (DISPLAYCONFIG_SOURCE_DEVICE_NAME *)h;
        wcscpy(s->viewGdiDeviceName, s->header.id == 99 ? L"\\\\.\\DISPLAY_OTHER" : L"\\\\.\\DISPLAY2");
        return ERROR_SUCCESS;
      }
    };
    DISPLAYCONFIG_PATH_INFO p1[2] = {};
    p1[0].sourceInfo.id = 1; p1[0].targetInfo.refreshRate = {0, 1};       // Numerator == 0 on first clone path
    p1[1].sourceInfo.id = 2; p1[1].targetInfo.refreshRate = {120000, 1000};
    double ms1 = win_refresh_ms_from_paths(p1, 2, L"\\\\.\\DISPLAY2", FakeInfo::get);
    CHECK(fabs(ms1 - 1000.0 / 120.0) < 0.01);

    DISPLAYCONFIG_PATH_INFO p2[5] = {};
    p2[0].sourceInfo.id = 1; p2[0].targetInfo.refreshRate = {60000, 1000};   // 60 Hz (16.67 ms)
    p2[1].sourceInfo.id = 99; p2[1].targetInfo.refreshRate = {360000, 1000}; // other display (ignored)
    p2[2].sourceInfo.id = 2; p2[2].targetInfo.refreshRate = {10000, 1};      // 0.1 ms (<= 0.5, filtered)
    p2[3].sourceInfo.id = 3; p2[3].targetInfo.refreshRate = {10, 1};         // 100 ms (> 50.0, filtered)
    p2[4].sourceInfo.id = 4; p2[4].targetInfo.refreshRate = {240000, 1000};  // 240 Hz (4.167 ms, winner)
    int partial2 = -1;
    double ms2 = win_refresh_ms_from_paths(p2, 5, L"\\\\.\\DISPLAY2", FakeInfo::get, &partial2);
    CHECK(fabs(ms2 - 1000.0 / 240.0) < 0.01 && partial2 == 0);

    struct PartialInfo {
      static LONG WINAPI get(DISPLAYCONFIG_DEVICE_INFO_HEADER *h) {
        auto *s = (DISPLAYCONFIG_SOURCE_DEVICE_NAME *)h;
        if (s->header.id == 4) return ERROR_GEN_FAILURE;
        wcscpy(s->viewGdiDeviceName, L"\\\\.\\DISPLAY2");
        return ERROR_SUCCESS;
      }
    };
    DISPLAYCONFIG_PATH_INFO p3[2] = {};
    p3[0].sourceInfo.id = 1; p3[0].targetInfo.refreshRate = {120000, 1000};
    p3[1].sourceInfo.id = 4; p3[1].targetInfo.refreshRate = {240000, 1000};
    int partial3 = 0;
    double ms3 = win_refresh_ms_from_paths(p3, 2, L"\\\\.\\DISPLAY2", PartialInfo::get, &partial3);
    CHECK(fabs(ms3 - 1000.0 / 120.0) < 0.01 && partial3 == 1);
    if (failed == f0) printf("win_vbuf: clone_mode_refresh_ms ok\n");
  }

  // 23c8c. Transient secondary-display query failure (-1.0) is never cached permanently, win_present_refused clears
  // displays_asked_n, and abnormal DWM periods outside (0.5, 50.0] ms are filtered with overflow-safe `passed` clamping.
  {
    int f0 = failed;
    auto *dcomp0 = dcomp;
    if (!dcomp) dcomp = (decltype(dcomp))(uintptr_t)1;
    double was = test_dwm_period_ms, time0 = test_present_time_ms;
    RenderWin *back = rw;
    HWND hwnd1 = render_win_hwnd(&render_wins[1]);
    mb_render_use(1);
    target_hwnd = (HWND)(uintptr_t)2;
    test_on_display[1] = 2;
    test_dwm_period_ms = 1000.0 / 60.0;
    mb_render_display_changed();

    // (1) Transient failure (-1.0) falls back to compositor beat (0.0) and rate-limits retries within 1000 ms TTL.
    test_present_time_ms = 50000.0;
    test_other_ms = -1.0;
    int asked0 = test_rate_asked;
    CHECK(win_own_refresh_ms(&render_wins[1]) == 0.0);
    CHECK(test_rate_asked == asked0 + 1 && displays_asked_n == 1);
    test_present_time_ms = 50500.0;  // still inside 1000 ms TTL
    CHECK(win_own_refresh_ms(&render_wins[1]) == 0.0);
    CHECK(win_own_refresh_ms(&render_wins[1]) == 0.0);
    CHECK(test_rate_asked == asked0 + 1);

    // (2) After TTL expires WITHOUT WM_DISPLAYCHANGE, retries and recovers to 240 Hz (and caches permanently).
    test_other_ms = 1000.0 / 240.0;
    test_present_time_ms = 51001.0;  // past 1000 ms TTL
    CHECK(fabs(win_own_refresh_ms(&render_wins[1]) - 1000.0 / 240.0) < 0.01);
    CHECK(test_rate_asked == asked0 + 2 && displays_asked_n == 1);
    CHECK(fabs(win_own_refresh_ms(&render_wins[1]) - 1000.0 / 240.0) < 0.01);
    CHECK(test_rate_asked == asked0 + 2);

    // (3) mb_render_display_changed() immediately invalidates a failure TTL without waiting 1000 ms.
    mb_render_display_changed();
    test_other_ms = -1.0;
    test_present_time_ms = 60000.0;
    CHECK(win_own_refresh_ms(&render_wins[1]) == 0.0);
    CHECK(test_rate_asked == asked0 + 3);
    test_other_ms = 1000.0 / 240.0;
    mb_render_display_changed();
    test_present_time_ms = 60010.0;  // only 10 ms later, invalidated by WM_DISPLAYCHANGE
    CHECK(fabs(win_own_refresh_ms(&render_wins[1]) - 1000.0 / 240.0) < 0.01);
    CHECK(test_rate_asked == asked0 + 4 && displays_asked_n == 1);

    // (4) Partial clone-path failure (partial == 1) caches the slow result with a short 1000 ms TTL, then re-queries
    // after TTL expiry and recovers the fast 240 Hz rate permanently.
    mb_render_display_changed();
    test_other_ms = 1000.0 / 120.0;
    test_other_partial = 1;
    test_present_time_ms = 70000.0;
    CHECK(fabs(win_own_refresh_ms(&render_wins[1]) - 1000.0 / 120.0) < 0.01);
    CHECK(test_rate_asked == asked0 + 5 && displays_asked_n == 1);
    test_present_time_ms = 70500.0;  // still within 1000 ms TTL
    CHECK(fabs(win_own_refresh_ms(&render_wins[1]) - 1000.0 / 120.0) < 0.01);
    CHECK(test_rate_asked == asked0 + 5);
    test_other_ms = 1000.0 / 240.0;
    test_other_partial = 0;
    test_present_time_ms = 71001.0;  // past 1000 ms TTL -> re-queries and permanently caches 240 Hz
    CHECK(fabs(win_own_refresh_ms(&render_wins[1]) - 1000.0 / 240.0) < 0.01);
    CHECK(test_rate_asked == asked0 + 6 && displays_asked_n == 1);
    test_present_time_ms = 75000.0;
    CHECK(fabs(win_own_refresh_ms(&render_wins[1]) - 1000.0 / 240.0) < 0.01);
    CHECK(test_rate_asked == asked0 + 6);
    test_other_partial = 0;

    // win_present_refused() clears displays_asked_n too.
    win_present_refused();
    CHECK(displays_asked_n == 0);

    // Abnormal DWM periods (<= 0.5 ms or > 50.0 ms) return 0.0 from win_compositor_beat_ms and fall back to 16.67 ms.
    double bad_periods[4] = {0.1, 0.5, 50.1, 5000.0};
    for (double bp : bad_periods) {
      double vb = -1.0;
      test_dwm_period_ms = bp;
      cached_refresh_ms = 0.0;
      CHECK(win_compositor_beat_ms(&vb) == 0.0);
      CHECK(fabs(win_refresh_period_ms() - 16.67) < 0.01);
    }

    // Overflow-safe `passed` clamping in render_pace_beats when (now_ms - last_ms) / refresh_ms exceeds INT_MAX.
    test_dwm_period_ms = 10.0;
    cached_refresh_ms = 0.0;
    test_present_time_ms = 1.0e13;
    pace_let_go(1.0);
    pace_must_flush = 1;
    pace_owed = 1;
    int flushes0 = test_dwm_flushes;
    render_pace_beats(3, 1);
    // Only the initial must_flush DwmFlush runs; passed is clamped to beats (3) so 0 extra flushes run.
    CHECK(test_dwm_flushes == flushes0 + 1);

    target_hwnd = hwnd1;
    test_on_display[1] = 0;
    rw = back;
    test_dwm_period_ms = was;
    test_present_time_ms = time0;
    cached_refresh_ms = 0.0;
    mb_render_display_changed();
    mb_render_pace_stopped();
    dcomp = dcomp0;
    if (failed == f0) printf("win_vbuf: refresh_transient_and_bounds ok\n");
  }

  // 23c9. One display, or two of one rate: what is asked and waited for, in order, for one window and for two, on a slow
  // display and on a fast one (the clock held still, 3 ms past a beat: a test thread held up changes no answer).
  {
    int f0 = failed;
    auto *dcomp0 = dcomp;
    if (!dcomp) dcomp = (decltype(dcomp))(uintptr_t)1;
    double was = test_dwm_period_ms, time0 = test_present_time_ms, vblank0 = test_dwm_vblank_ms;
    test_present_time_ms = 100003.0;
    test_dwm_vblank_ms = 100000.0;
    RenderWin *back = rw;
    HWND hwnds[2] = {render_win_hwnd(&render_wins[0]), render_win_hwnd(&render_wins[1])};
    // the last let go on so many beats ago (-1: the frames stopped since); beats a frame; what else is so
    struct { double ago; int beats; char how; const char *slow, *fast; } cases[9] = {
        {-1.0, 1, ' ', "TF", "TR"}, {0.1, 1, ' ', "TF", "TR"},     {1.2, 1, ' ', "T", "T"},
        {7.2, 1, ' ', "T", "T"},    {0.1, 1, 'h', "F", "F"},       {0.1, 1, 'r', "F", "F"},
        {0.1, 2, ' ', "TFTF", "TR"}, {2.2, 2, ' ', "T", "T"},      {1.2, 0, 'n', "", ""}};
    for (int windows = 1; windows <= 3; windows++) {
      for (int fast = 0; fast < 2; fast++) {
        double period = fast ? 5.0 : 20.0;
        test_dwm_period_ms = period;
        // (three: the second's display is another, of the same rate to a hair)
        test_on_display[0] = 1;
        test_on_display[1] = windows == 3 ? 2 : 1;
        test_other_ms = period * 1.001;
        mb_render_display_changed();
        for (auto &c : cases) {
          cached_refresh_ms = period;
          cached_refresh_at_ms = GetTickCount64();
          pace_relock = c.how == 'r';
          pace_must_flush = c.how == 'h';
          mb_render_pace_stopped();
          if (c.ago >= 0.0) pace_let_go(win_now_qpc_ms() - c.ago * period);
          for (int k = 0; k < 2; k++) {
            mb_render_use(k);
            target_hwnd = (HWND)(uintptr_t)(k + 1);
            pace_owed = c.how != 'n' && (k == 0 || windows > 1);
          }
          mb_render_use(0);
          test_waits[0] = 0;
          render_pace_beats(c.beats, 1);
          CHECK(!strcmp(test_waits, fast ? c.fast : c.slow));
        }
      }
    }
    // Mixed refresh rates (60 Hz primary vs 240 Hz secondary, outside 0.5% same-rate threshold):
    // pace_relock == 1 must bypass pace_each_its_own() and force DwmFlush ('F') both when only the secondary window
    // owes a beat and when the secondary window has an unexpired pace_due_ms deadline.
    {
      test_dwm_period_ms = 1000.0 / 60.0;
      test_on_display[0] = 1;
      test_on_display[1] = 2;
      test_other_ms = 1000.0 / 240.0;
      test_other_partial = 0;
      mb_render_display_changed();
      cached_refresh_ms = test_dwm_period_ms;
      cached_refresh_at_ms = GetTickCount64();

      // (a) Only secondary window owes a beat + pace_relock == 1 -> must DwmFlush and clear pace_relock.
      mb_render_pace_stopped();
      for (int k = 0; k < 2; k++) {
        mb_render_use(k);
        target_hwnd = (HWND)(uintptr_t)(k + 1);
        pace_owed = (k == 1) ? 1 : 0;
      }
      mb_render_use(0);
      pace_must_flush = 0;
      pace_relock = 1;
      test_waits[0] = 0;
      render_pace_beats(1, 1);
      CHECK(strchr(test_waits, 'F') != NULL && pace_relock == 0);

      // (b) Secondary window has an unexpired pace_due_ms deadline while primary owes a beat + pace_relock == 1.
      mb_render_pace_stopped();
      render_wins[1].pace_due_ms = win_now_qpc_ms() + 10.0;
      for (int k = 0; k < 2; k++) {
        mb_render_use(k);
        target_hwnd = (HWND)(uintptr_t)(k + 1);
        pace_owed = (k == 0) ? 1 : 0;
      }
      mb_render_use(0);
      pace_must_flush = 0;
      pace_relock = 1;
      test_waits[0] = 0;
      render_pace_beats(1, 1);
      CHECK(strchr(test_waits, 'F') != NULL && pace_relock == 0);
    }
    for (int k = 0; k < 2; k++) {
      mb_render_use(k);
      target_hwnd = hwnds[k];
      test_on_display[k] = 0;
    }
    rw = back;
    pace_relock = 0;
    test_dwm_period_ms = was;
    test_present_time_ms = time0;
    test_dwm_vblank_ms = vblank0;
    cached_refresh_ms = 0.0;
    mb_render_pace_stopped();
    dcomp = dcomp0;
    if (failed == f0) printf("win_vbuf: one_display_the_same_waits ok\n");
  }

  // Headless DXGI shared-texture embed test: render a premultiplied magenta rect
  // over transparent clear background (`clear_bg=1`), open the exported NT handle
  // from a SECOND independent D3D11 WARP device (simulating Chromium's GPU process),
  // synchronize via IDXGIKeyedMutex key 0, read back pixels, verify resize gen bump
  // and all-3-slots-held fail-open backpressure, then forget cleanly.
  {
    int f0 = failed;
    struct TexEvt {
      int32_t wid;
      int32_t slot;
      void *handle;
      uint64_t gen;
      int32_t pw;
      int32_t ph;
      uint64_t serial;
    };
    static TexEvt last_evt = {};
    static int evt_count = 0;
    last_evt = {};
    evt_count = 0;
    auto on_ready = [](int32_t wid, int32_t slot, void *h, uint64_t gen,
                       int32_t pw, int32_t ph, uint64_t ser) {
      last_evt = {wid, slot, h, gen, pw, ph, ser};
      evt_count++;
    };
    mb_render_set_texture_ready_callback(on_ready);
    CHECK(mb_render_open_texture(1, 64, 48, 1) == 1);
    RenderWin *saved_rw = rw;
    mb_render_use(1);
    mb_render_set_size(64, 48, 64.0, 48.0, 1.0);

    // One opaque magenta rect at (8, 8, 24, 24) on transparent clear ground.
    float inst[MB_INST] = {};
    inst[0] = 8.0f; inst[1] = 8.0f; inst[2] = 24.0f; inst[3] = 24.0f;
    inst[5] = 0.0f;  // rect
    inst[8] = 1.0f; inst[9] = 0.0f; inst[10] = 0.5f; inst[11] = 1.0f;
    inst[16] = 0.0f; inst[17] = 0.0f; inst[18] = 64.0f; inst[19] = 48.0f;
    int pub1 = mb_render_present_opts(inst, 1, 0.0, 0.0, 0.0, 1);
    CHECK(pub1 == 1 && evt_count == 1 && last_evt.wid == 1 && last_evt.handle != NULL &&
          last_evt.pw == 64 && last_evt.ph == 48 && last_evt.gen == 1 && last_evt.serial == 1);

    // Open exported NT handle from a SECOND independent D3D11 WARP device and verify pixels!
    ID3D11Device *dev2 = NULL;
    ID3D11DeviceContext *ctx2 = NULL;
    D3D_FEATURE_LEVEL fl2 = D3D_FEATURE_LEVEL_11_0;
    D3D_FEATURE_LEVEL levels2[2] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
    HRESULT hr2 = D3D11CreateDevice(NULL, D3D_DRIVER_TYPE_WARP, NULL,
                                    D3D11_CREATE_DEVICE_BGRA_SUPPORT, levels2, 2,
                                    D3D11_SDK_VERSION, &dev2, &fl2, &ctx2);
    CHECK(SUCCEEDED(hr2) && dev2 != NULL && ctx2 != NULL);
    if (dev2 && ctx2 && last_evt.handle) {
      ID3D11Device1 *dev2_1 = NULL;
      CHECK(SUCCEEDED(dev2->QueryInterface(__uuidof(ID3D11Device1), (void **)&dev2_1)) && dev2_1);
      ID3D11Texture2D *shared_tex = NULL;
      if (dev2_1) {
        HRESULT hro = dev2_1->OpenSharedResource1((HANDLE)last_evt.handle,
                                                  __uuidof(ID3D11Texture2D), (void **)&shared_tex);
        CHECK(SUCCEEDED(hro) && shared_tex != NULL);
        dev2_1->Release();
      }
      if (shared_tex) {
        D3D11_TEXTURE2D_DESC sd = {};
        shared_tex->GetDesc(&sd);
        CHECK(sd.Width == 64 && sd.Height == 48 && sd.Format == DXGI_FORMAT_B8G8R8A8_UNORM);
        IDXGIKeyedMutex *km2 = NULL;
        CHECK(SUCCEEDED(shared_tex->QueryInterface(__uuidof(IDXGIKeyedMutex), (void **)&km2)) && km2);
        if (km2) {
          CHECK(km2->AcquireSync(0, 1000) == S_OK);
          D3D11_TEXTURE2D_DESC stg_desc = sd;
          stg_desc.Usage = D3D11_USAGE_STAGING;
          stg_desc.BindFlags = 0;
          stg_desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
          stg_desc.MiscFlags = 0;
          ID3D11Texture2D *stg = NULL;
          CHECK(SUCCEEDED(dev2->CreateTexture2D(&stg_desc, NULL, &stg)) && stg);
          if (stg) {
            ctx2->CopyResource(stg, shared_tex);
            D3D11_MAPPED_SUBRESOURCE map = {};
            CHECK(SUCCEEDED(ctx2->Map(stg, 0, D3D11_MAP_READ, 0, &map)));
            if (map.pData) {
              const uint8_t *base = (const uint8_t *)map.pData;
              // Outside rect (2, 2): transparent clear (0, 0, 0, 0)
              const uint8_t *px_out = base + 2 * map.RowPitch + 2 * 4;
              CHECK(px_out[0] == 0 && px_out[1] == 0 && px_out[2] == 0 && px_out[3] == 0);
              // Inside rect (16, 16): BGRA for (r=1.0, g=0.0, b=0.5, a=1.0) -> B~128, G=0, R=255, A=255
              const uint8_t *px_in = base + 16 * map.RowPitch + 16 * 4;
              CHECK(px_in[0] >= 120 && px_in[0] <= 135 && px_in[1] <= 4 &&
                    px_in[2] >= 250 && px_in[3] == 255);
              ctx2->Unmap(stg, 0);
            }
            stg->Release();
          }
          CHECK(SUCCEEDED(km2->ReleaseSync(0)));
          km2->Release();
        }
        shared_tex->Release();
      }
      ctx2->Release();
      dev2->Release();
    }

    // Identical no-op frame (must_present=0) skips copy & callback!
    int noop = mb_render_present_opts(inst, 1, 0.0, 0.0, 0.0, 0);
    CHECK(noop == 0 && evt_count == 1);

    // Same-size reuse gives a strictly new frame_serial so stale release for e1 CANNOT unlock e1_b!
    TexEvt e1 = last_evt;
    CHECK(mb_render_release_texture_slot(1, e1.slot, e1.gen, e1.serial) == 0);
    inst[0] = 9.0f;
    CHECK(mb_render_present_opts(inst, 1, 0.0, 0.0, 0.0, 1) == 1 && evt_count == 2);
    TexEvt e1_b = last_evt;
    CHECK(e1_b.slot == e1.slot && e1_b.gen == e1.gen && e1_b.serial > e1.serial);
    // Stale duplicate release with e1.serial MUST fail and leave slot 0 in-flight.
    CHECK(mb_render_release_texture_slot(1, e1.slot, e1.gen, e1.serial) == 0);
    CHECK(mb_win_shared_tex_in_flight(&render_wins[1].ext_ring) == 1);

    // Fill slots 1 and 2 without releasing -> 4th frame fails open (0, never blocks/overwrites).
    inst[0] = 10.0f;
    CHECK(mb_render_present_opts(inst, 1, 0.0, 0.0, 0.0, 1) == 1 && evt_count == 3);
    TexEvt e2 = last_evt;
    inst[0] = 12.0f;
    CHECK(mb_render_present_opts(inst, 1, 0.0, 0.0, 0.0, 1) == 1 && evt_count == 4);
    TexEvt e3 = last_evt;
    inst[0] = 14.0f;
    CHECK(mb_render_present_opts(inst, 1, 0.0, 0.0, 0.0, 1) == 0 && evt_count == 4);

    // Release slot 0 after backpressure -> signals wake (returns 1), then resize to 96x64
    // and render -> reuses slot 0 with bumped gen & 96x64 size!
    CHECK(mb_render_release_texture_slot(1, e1_b.slot, e1_b.gen, e1_b.serial) == 1);
    mb_render_set_size(96, 64, 96.0, 64.0, 1.0);
    inst[18] = 96.0f; inst[19] = 64.0f;
    CHECK(mb_render_present_opts(inst, 1, 0.0, 0.0, 0.0, 1) == 1 && evt_count == 5);
    CHECK(last_evt.slot == 0 && last_evt.pw == 96 && last_evt.ph == 64 && last_evt.gen > e3.gen);
    TexEvt e4 = last_evt;

    CHECK(mb_render_release_texture_slot(1, e2.slot, e2.gen, e2.serial) == 0);
    CHECK(mb_render_release_texture_slot(1, e3.slot, e3.gen, e3.serial) == 0);
    CHECK(mb_render_release_texture_slot(1, e4.slot, e4.gen, e4.serial) == 0);

    // Unregister callback -> 4 changing frames consume ZERO slots and leave shown_ok == 0.
    // Re-registering callback returns 1 (has ext surface) and next static frame delivers!
    mb_render_set_texture_ready_callback(NULL);
    for (int k = 0; k < 4; k++) {
      inst[0] = 20.0f + (float)k;
      CHECK(mb_render_present_opts(inst, 1, 0.0, 0.0, 0.0, 0) == 0);
    }
    CHECK(mb_win_shared_tex_in_flight(&render_wins[1].ext_ring) == 0 && evt_count == 5);
    CHECK(mb_render_set_texture_ready_callback(on_ready) == 1);
    CHECK(mb_render_present_opts(inst, 1, 0.0, 0.0, 0.0, 0) == 1 && evt_count == 6);
    CHECK(mb_render_release_texture_slot(1, last_evt.slot, last_evt.gen, last_evt.serial) == 0);

    // WAIT_ABANDONED discards & recreates the slot with a higher gen (never calls ReleaseSync on abandoned mutex).
    static int abandon_once = 0;
    abandon_once = 1;
    test_ext_acquire_override_fn = [](int, uint64_t) -> HRESULT {
      if (abandon_once) { abandon_once = 0; return WAIT_ABANDONED; }
      return S_OK;
    };
    uint64_t gen_before_abandon = last_evt.gen;
    inst[0] = 28.0f;
    CHECK(mb_render_present_opts(inst, 1, 0.0, 0.0, 0.0, 1) == 1 && evt_count == 7);
    CHECK(last_evt.gen > gen_before_abandon);
    CHECK(mb_render_release_texture_slot(1, last_evt.slot, last_evt.gen, last_evt.serial) == 0);

    // WAIT_TIMEOUT skips busy slot and tries another idle slot in the same frame; if all time out,
    // fails open and schedules wake retry.
    static int timeout_budget = 0;
    timeout_budget = 1;
    test_ext_acquire_override_fn = [](int, uint64_t) -> HRESULT {
      if (timeout_budget > 0) { timeout_budget--; return WAIT_TIMEOUT; }
      return S_OK;
    };
    inst[0] = 30.0f;
    CHECK(mb_render_present_opts(inst, 1, 0.0, 0.0, 0.0, 1) == 1 && evt_count == 8);
    CHECK(mb_render_release_texture_slot(1, last_evt.slot, last_evt.gen, last_evt.serial) == 0);
    timeout_budget = 10;
    inst[0] = 32.0f;
    CHECK(mb_render_present_opts(inst, 1, 0.0, 0.0, 0.0, 1) == 0 && evt_count == 8);
    CHECK(render_wins[1].shown_ok == 0);
    test_ext_acquire_override_fn = NULL;
    // Static retry with identical inst succeeds once mutex clears (no external input needed).
    CHECK(mb_render_present_opts(inst, 1, 0.0, 0.0, 0.0, 0) == 1 && evt_count == 9);
    CHECK(mb_render_release_texture_slot(1, last_evt.slot, last_evt.gen, last_evt.serial) == 0);

    // Re-opening same wid=1 preserves strictly monotonic gen and serial across forget/reopen.
    TexEvt prev_before_reopen = last_evt;
    mb_render_forget(1);
    CHECK(mb_render_open_texture(1, 64, 48, 1) == 1);
    mb_render_use(1);
    mb_render_set_size(64, 48, 64.0, 48.0, 1.0);
    inst[18] = 64.0f; inst[19] = 48.0f;
    CHECK(mb_render_present_opts(inst, 1, 0.0, 0.0, 0.0, 1) == 1 && evt_count == 10);
    CHECK(last_evt.gen > prev_before_reopen.gen && last_evt.serial > prev_before_reopen.serial);
    CHECK(mb_render_release_texture_slot(1, prev_before_reopen.slot, prev_before_reopen.gen, prev_before_reopen.serial) == 0);
    CHECK(mb_render_release_texture_slot(1, last_evt.slot, last_evt.gen, last_evt.serial) == 0);

    // ensure_canvas DXGI_ERROR_DEVICE_REMOVED triggers device_lost_pending and cleanly rebuilds.
    uint32_t rb_before = dev_rebuild_count;
    test_ensure_canvas_hr_override = DXGI_ERROR_DEVICE_REMOVED;
    mb_render_set_size(80, 56, 80.0, 56.0, 1.0);
    inst[18] = 80.0f; inst[19] = 56.0f;
    CHECK(mb_render_present_opts(inst, 1, 0.0, 0.0, 0.0, 1) == 0);
    CHECK(dev_rebuild_count > rb_before);
    CHECK(mb_render_present_opts(inst, 1, 0.0, 0.0, 0.0, 0) == 1 && evt_count == 11);
    CHECK(mb_render_release_texture_slot(1, last_evt.slot, last_evt.gen, last_evt.serial) == 0);

    // Device removed during shared-slot allocation MUST abort delivery immediately (zero callback
    // with wiped NULL canvas!), rebuild device, and let the next frame paint and deliver cleanly.
    uint32_t rb_alloc = dev_rebuild_count;
    int evt_before_alloc_loss = evt_count;
    test_ext_slot_alloc_hr_override = DXGI_ERROR_DEVICE_REMOVED;
    mb_render_set_size(72, 52, 72.0, 52.0, 1.0);
    inst[18] = 72.0f; inst[19] = 52.0f;
    CHECK(mb_render_present_opts(inst, 1, 0.0, 0.0, 0.0, 1) == 0 && evt_count == evt_before_alloc_loss);
    CHECK(dev_rebuild_count > rb_alloc);
    CHECK(mb_render_present_opts(inst, 1, 0.0, 0.0, 0.0, 0) == 1 && evt_count == evt_before_alloc_loss + 1);
    CHECK(mb_render_release_texture_slot(1, last_evt.slot, last_evt.gen, last_evt.serial) == 0);

    // Device removed during post-WAIT_ABANDONED reallocation MUST also abort delivery with zero
    // callback and recover cleanly on the next frame.
    uint32_t rb_ab_loss = dev_rebuild_count;
    int evt_before_ab_loss = evt_count;
    abandon_once = 1;
    test_ext_acquire_override_fn = [](int, uint64_t) -> HRESULT {
      if (abandon_once) { abandon_once = 0; return WAIT_ABANDONED; }
      return S_OK;
    };
    test_ext_slot_alloc_hr_override = DXGI_ERROR_DEVICE_REMOVED;
    inst[0] = 34.0f;
    CHECK(mb_render_present_opts(inst, 1, 0.0, 0.0, 0.0, 1) == 0 && evt_count == evt_before_ab_loss);
    CHECK(dev_rebuild_count > rb_ab_loss);
    test_ext_acquire_override_fn = NULL;
    CHECK(mb_render_present_opts(inst, 1, 0.0, 0.0, 0.0, 0) == 1 && evt_count == evt_before_ab_loss + 1);
    CHECK(mb_render_release_texture_slot(1, last_evt.slot, last_evt.gen, last_evt.serial) == 0);

    // Two concurrently attached texture surfaces receive strictly distinct process-monotonic (gen, serial).
    CHECK(mb_render_open_texture(2, 64, 48, 1) == 1);
    mb_render_use(2);
    mb_render_set_size(64, 48, 64.0, 48.0, 1.0);
    inst[18] = 64.0f; inst[19] = 48.0f;
    TexEvt w1_evt = last_evt;
    CHECK(mb_render_present_opts(inst, 1, 0.0, 0.0, 0.0, 1) == 1);
    CHECK(last_evt.wid == 2 && last_evt.gen > w1_evt.gen && last_evt.serial > w1_evt.serial);
    CHECK(mb_render_release_texture_slot(2, last_evt.slot, last_evt.gen, last_evt.serial) == 0);
    mb_render_forget(2);
    mb_render_use(1);

    // Re-entrant mb_render_forget inside callback leaves state clean with zero crash.
    int evt_before_forget = evt_count;
    mb_render_set_texture_ready_callback([](int32_t wid, int32_t, void *, uint64_t, int32_t, int32_t, uint64_t) {
      evt_count++;
      mb_render_forget(wid);
    });
    inst[0] = 36.0f;
    CHECK(mb_render_present_opts(inst, 1, 0.0, 0.0, 0.0, 1) == 1 && evt_count == evt_before_forget + 1);
    CHECK(render_wins[1].external_tex == 0);

    mb_render_set_texture_ready_callback(NULL);
    rw = saved_rw;
    if (failed == f0) printf("win_vbuf: external_dxgi_shared_texture_cross_device ok\n");
  }

  // (last: tear down the offscreen device)
  test_win_triple_buffer_headroom();
  test_render_init_no_dxgi();
  test_strict_surface_waits_for_dcomp();
  test_never_opaque_overlay_ignores_env();
  test_opaque_fallback_surface();
  test_preferred_adapter_luid();
  test_hit_rects_and_ignores_style();
  test_win_display_change_filter();
  test_reshow_after_trim();
  test_gpu_reset_notify();
  test_kinds_stop_cancel_and_recover();

  if (failed) return 1;
  printf("win_vbuf: ok\n");
  return 0;
}
