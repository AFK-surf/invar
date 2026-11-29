// packages/host/native/win_render.cpp's per-window vertex-buffer, allocation-failure and dropped-frame tests on
// Windows (MSVC Developer Command Prompt, D3D11 WARP):
//   cl /nologo /EHsc /W3 /WX /D_CRT_SECURE_NO_WARNINGS /Ipackages\host\native packages\host\tests\win_vbuf_test.cpp ^
//     /Fe:win_vbuf_test.exe /link d3d11.lib d3dcompiler.lib dcomp.lib dwmapi.lib gdi32.lib user32.lib ^
//     windowscodecs.lib ole32.lib
//   win_vbuf_test.exe
// Verifies that D3D11 dynamic vertex buffer growth handles UINT_MAX overflow and CreateBuffer failures without
// leaving a dangling/NULL `vbuf` dereferenced by `ctx->Map` (0xC0000005), recovers cleanly on the next frame,
// isolates per-window vertex buffers across partial redraws (such as `mb_render_adaptive_step`) and
// `mb_render_pixels_of`, keeps shared glass caches alive while another open window still renders glass, and that
// win_stats_step() / win_stats_on_present() count drops from PresentRefreshCount in frames of `beats` refreshes,
// that frame_late.h breaks a window's chain of frames as soon as it asks for no next one, and that a partial redraw
// leaves out on the CPU what cannot reach its parts yet draws exactly the pixels of a whole-frame redraw.
#define MB_NO_MOONBIT_H 1
#ifndef _CRT_SECURE_NO_WARNINGS
#define _CRT_SECURE_NO_WARNINGS
#endif
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d11.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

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
static int map_vbuf_calls = 0;
static HRESULT test_map_vbuf(ID3D11DeviceContext *c, ID3D11Buffer *b, D3D11_MAPPED_SUBRESOURCE *m) {
  map_vbuf_calls++;
  if (fail_map_vbuf_count > 0) {
    fail_map_vbuf_count--;
    return E_OUTOFMEMORY;
  }
  return c->Map(b, 0, D3D11_MAP_WRITE_DISCARD, 0, m);
}
#define MB_WIN_MAP_VBUF(c, b, m) test_map_vbuf((c), (b), (m))

static int dcomp_commit_calls = 0;
static HRESULT test_dcomp_commit(void *) {
  dcomp_commit_calls++;
  return S_OK;
}
#define MB_WIN_DCOMP_COMMIT(dc) test_dcomp_commit((dc))

static int32_t test_atlas_gen = 0;
static uint64_t test_image_gen = 0;
static uint64_t test_image_free_gen = 0;

extern "C" {
size_t invar_test_array_length(const void *) { return test_out_bytes_len; }
const wchar_t *mb_win_env(const wchar_t *name) {
  static wchar_t buf[8][MAX_PATH * 2];
  static int slot = 0;
  wchar_t *dst = buf[(slot++) & 7];
  DWORD n = GetEnvironmentVariableW(name, dst, MAX_PATH * 2);
  if (n == 0 || n >= MAX_PATH * 2) return NULL;
  return dst;
}
const wchar_t *mb_win_app_id(void) { return L""; }
void mb_host_request_frame(void) {}
void *mb_image_srv(int) { return NULL; }
uint64_t mb_image_generation(void) { return test_image_gen; }
uint64_t mb_image_free_generation(void) { return test_image_free_gen; }
void *mb_stream_srv(int) { return NULL; }
void mb_text_set_scale(double) {}
void mb_text_flush_ahead(void) {}
int32_t mb_atlas_gen_now(void) { return test_atlas_gen; }
void mb_atlas_lost(void) { test_atlas_gen++; }
int mb_views_count(void) { return 0; }
void mb_views_draw_under(uint8_t *, int, int, double) {}
double mb_app_scale(void) { return 1.0; }
}

#include "win_reveal.h"
#include "win_render.cpp"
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

static void fill_rect_instances(double *inst, int count) {
  memset(inst, 0, (size_t)count * MB_INST * sizeof(double));
  for (int i = 0; i < count; i++) {
    double *p = inst + (size_t)i * MB_INST;
    p[0] = (double)(i % 32);
    p[1] = (double)(i / 32);
    p[2] = 8.0;
    p[3] = 8.0;
    p[8] = 0.2;
    p[9] = 0.4;
    p[10] = 0.8;
    p[11] = 1.0;
    p[16] = -1e9;
    p[17] = -1e9;
    p[18] = 1e9;
    p[19] = 1e9;
  }
}

// WinDropStats: drops during continuous presentation only (PresentRefreshCount deltas within 2.5 * period), counted in
// frames of `beats` refreshes, 32-bit wrap safe, none across a gap in a window's frames, monotonic across its windows.
static void test_dropped_step_logic(void) {
  const int64_t freq = 10000000;  // 10 MHz QPC (10000 ticks = 1 ms)
  const double p60 = 1000.0 / 60.0;
  const double p120 = 1000.0 / 120.0;

  // 1. Continuous 60Hz, drops, idle >= 2.5*period, clamp, non-monotonic QPC, missing time.
  WinDropStats st = {};
  CHECK(win_stats_step(&st, 1, 0, 10, 100, 100000, freq, p60, 1) == 0);  // first sample
  CHECK(win_stats_step(&st, 1, 0, 11, 101, 266700, freq, p60, 1) == 0);  // normal 60Hz
  CHECK(win_stats_step(&st, 1, 0, 12, 104, 599700, freq, p60, 1) == 2);  // 2 refreshes missed
  CHECK(win_stats_step(&st, 1, 0, 13, 108, 1099700, freq, p60, 1) == 0); // idle 50ms >= 2.5*16.67ms
  CHECK(win_stats_step(&st, 1, 0, 14, 158, 1299700, freq, p60, 1) == MB_WIN_DROPPED_CLAMP);
  CHECK(win_stats_step(&st, 1, 0, 15, 162, 1200000, freq, p60, 1) == 0); // non-monotonic QPC
  CHECK(win_stats_step(&st, 1, 0, 15, 165, 1400000, freq, p60, 1) == 0); // duplicate PresentCount

  // 2. 120Hz / 240Hz (beats=2) / 360Hz (beats=3).
  memset(&st, 0, sizeof st);
  CHECK(win_stats_step(&st, 1, 0, 1, 10, 100000, freq, p120, 2) == 0);
  CHECK(win_stats_step(&st, 1, 0, 2, 12, 183300, freq, p120, 2) == 0);   // normal 240Hz->120fps
  CHECK(win_stats_step(&st, 1, 0, 3, 15, 225000, freq, p120, 2) == 0);   // 1-beat phase jitter
  CHECK(win_stats_step(&st, 1, 0, 4, 19, 391700, freq, p120, 2) == 1);   // 1 frame dropped
  CHECK(win_stats_step(&st, 1, 0, 5, 25, 558400, freq, p120, 2) == 2);   // 2 frames dropped
  memset(&st, 0, sizeof st);
  CHECK(win_stats_step(&st, 1, 0, 1, 10, 100000, freq, p120, 3) == 0);
  CHECK(win_stats_step(&st, 1, 0, 2, 13, 183300, freq, p120, 3) == 0);
  CHECK(win_stats_step(&st, 1, 0, 3, 19, 350000, freq, p120, 3) == 1);

  // 3. Old-segment lagging sample preserved (101->102 counts!), cross-gap (102->103) suppressed, new-segment (103->104) counts.
  memset(&st, 0, sizeof st);
  CHECK(win_stats_step(&st, 1, 0, 101, 500, 100000, freq, p60, 1) == 0);
  st.gap_owed = 1;  // idle gap after submitting 102
  win_stats_on_present(&st, 1, 1, 103);  // new segment starts at 103
  CHECK(win_stats_step(&st, 1, 0, 102, 503, 433000, freq, p60, 1) == 2);  // lagging 101->102 real drop NOT lost!
  CHECK(win_stats_step(&st, 1, 0, 103, 508, 633000, freq, p60, 1) == 0);  // cross-gap 102->103 suppressed!
  CHECK(win_stats_step(&st, 1, 0, 104, 510, 966000, freq, p60, 1) == 1);  // new segment 103->104 real drop counts!

  // 4. Lagging jump sequence 97 -> 97 -> 99 -> 101 -> 102 with gap boundary 100.
  memset(&st, 0, sizeof st);
  st.gap_owed = 1;
  win_stats_on_present(&st, 1, 1, 100);
  CHECK(win_stats_step(&st, 1, 0, 97, 500, 100000, freq, p60, 1) == 0);
  CHECK(win_stats_step(&st, 1, 0, 97, 500, 100000, freq, p60, 1) == 0);
  CHECK(win_stats_step(&st, 1, 0, 99, 502, 300000, freq, p60, 1) == 0);
  CHECK(win_stats_step(&st, 1, 0, 101, 508, 500000, freq, p60, 1) == 0);  // crosses 100 -> suppressed
  CHECK(win_stats_step(&st, 1, 0, 102, 511, 833000, freq, p60, 1) == 2);  // post-gap 101->102 counts 2

  // 5. 32-bit wrap-around through production win_stats_step: 0xFFFFFFFF -> 0 must NOT be dropped as invalid.
  memset(&st, 0, sizeof st);
  CHECK(win_stats_step(&st, 1, 0, 0xFFFFFFFFu, 0xFFFFFFFEu, 100000, freq, p60, 1) == 0);
  CHECK(win_stats_step(&st, 1, 0, 0x00000000u, 0x00000001u, 300000, freq, p60, 1) == 2);

  // 6. DISJOINT, OCCLUDED, GetLastPresentCount failure -> unknown_until sealing, and gap_starts overflow recovery.
  memset(&st, 0, sizeof st);
  CHECK(win_stats_step(&st, 1, 0, 50, 100, 100000, freq, p60, 1) == 0);
  st.gap_owed = 1;
  win_stats_on_present(&st, 1, 0, 0);  // GetLastPresentCount failed -> gap_unknown_open=1
  // Next present seals unknown gap at pc=52: lagging 50->51 and 51->52 must be suppressed, then 52->53 counts!
  win_stats_on_present(&st, 1, 1, 52);
  CHECK(win_stats_step(&st, 1, 0, 51, 104, 300000, freq, p60, 1) == 0);
  CHECK(win_stats_step(&st, 1, 0, 52, 108, 500000, freq, p60, 1) == 0);
  CHECK(win_stats_step(&st, 1, 0, 53, 111, 800000, freq, p60, 1) == 2);
  // OCCLUDED & DISJOINT reset history and open unknown gap.
  win_stats_on_present(&st, 0, 0, 0);
  CHECK(st.has_frame_stats == 0 && st.gap_unknown_open == 1);
  win_stats_on_present(&st, 1, 1, 54);
  CHECK(win_stats_step(&st, 1, 0, 54, 112, 900000, freq, p60, 1) == 0);
  CHECK(win_stats_step(&st, 1, 1, 55, 116, 1100000, freq, p60, 1) == 0);  // DISJOINT
  CHECK(st.has_frame_stats == 0 && st.gap_unknown_open == 1);

  // 6b. 5 consecutive gap_owed calls overflow gap_starts (last pc=120): suppressed up to 120, then 120->121 recovers!
  memset(&st, 0, sizeof st);
  CHECK(win_stats_step(&st, 1, 0, 100, 200, 100000, freq, p60, 1) == 0);
  UINT gap_pcs[5] = {104, 108, 112, 116, 120};
  for (int i = 0; i < 5; i++) {
    st.gap_owed = 1;
    win_stats_on_present(&st, 1, 1, gap_pcs[i]);
  }
  CHECK(win_stats_step(&st, 1, 0, 120, 230, 300000, freq, p60, 1) == 0);  // crosses unknown_until=120 -> 0
  CHECK(win_stats_step(&st, 1, 0, 121, 233, 600000, freq, p60, 1) == 2);  // post-overflow 120->121 recovers!

  // 6c. DISJOINT recovery landing right on 32-bit wrap pc == 0: cold sample 0 is accepted and 0->1 counts drops!
  memset(&st, 0, sizeof st);
  CHECK(win_stats_step(&st, 1, 1, 0xFFFFFFFFu, 100, 100000, freq, p60, 1) == 0);  // DISJOINT
  win_stats_on_present(&st, 1, 1, 0u);  // seals unknown_until == 0
  CHECK(win_stats_step(&st, 1, 0, 0u, 105, 200000, freq, p60, 1) == 0);
  CHECK(st.has_frame_stats == 1 && st.has_unknown_until == 0);
  CHECK(win_stats_step(&st, 1, 0, 1u, 108, 500000, freq, p60, 1) == 2);

  // 7. Dual-window interleaved reporting + secondary window close/reopen: mb_host_frames_dropped() stays monotonic.
  present_dropped_total = 0;
  render_win_fresh(&render_wins[0]);
  render_win_fresh(&render_wins[1]);
  win_stats_on_present(&render_wins[0].drop_stats, 1, 1, 1);
  win_stats_on_present(&render_wins[1].drop_stats, 1, 1, 1);
  present_dropped_total += win_stats_step(&render_wins[0].drop_stats, 1, 0, 1, 10, 100000, freq, p60, 1);
  present_dropped_total += win_stats_step(&render_wins[1].drop_stats, 1, 0, 1, 20, 100000, freq, p60, 1);
  present_dropped_total += win_stats_step(&render_wins[0].drop_stats, 1, 0, 2, 12, 300000, freq, p60, 1);  // +1
  present_dropped_total += win_stats_step(&render_wins[1].drop_stats, 1, 0, 2, 23, 300000, freq, p60, 1);  // +2
  CHECK(mb_host_frames_dropped() == 3);
  // Close & reopen window 1: total must NOT regress
  render_win_fresh(&render_wins[1]);
  CHECK(mb_host_frames_dropped() == 3);
  present_dropped_total = 0;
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
}

static void fill_p0_rect(double *p, double x, double y, double w, double h, double kind, double r, double g, double b,
                         double a, double grp) {
  memset(p, 0, MB_INST * sizeof(double));
  p[0] = x;
  p[1] = y;
  p[2] = w;
  p[3] = h;
  p[5] = kind;
  p[8] = r;
  p[9] = g;
  p[10] = b;
  p[11] = a;
  p[16] = -1e9;
  p[17] = -1e9;
  p[18] = 1e9;
  p[19] = 1e9;
  p[20] = grp;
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
  double *sc = (double *)calloc((size_t)TOTAL * MB_INST, sizeof(double));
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
  double *sd = sc + (size_t)seg_idx * MB_INST;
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
  int full_submitted = encode_inst_submitted;
  CHECK(full_submitted >= N_GRID);
  CHECK(encode_lens_drawn == 1);

  // The path's color changed; two parts drawn again: the glass panel's whole capture (a part meeting glass holds
  // it whole, @damage) and the path. The lens and the right-hand rects are outside both.
  sc[(size_t)path_idx * MB_INST + 8] = 0.20;
  sc[(size_t)path_idx * MB_INST + 9] = 0.90;
  sc[(size_t)path_idx * MB_INST + 10] = 0.45;
  int segs_before = segs_upload_calls;
  mb_host_render_dirty(0.0, 0.0, 96.0, 40.0);
  mb_host_render_dirty(12.0, 84.0, 32.0, 32.0);
  int np = 0;
  CHECK(submit(sc, TOTAL, 0.10, 0.15, 0.20, &np) == 1);
  CHECK(np == 2);
  int partial_submitted = encode_inst_submitted;
  int segs_delta = segs_upload_calls - segs_before;
  int lens_after_cull = encode_lens_drawn;
  uint8_t *px_partial = read_offscreen_bgra(W, H);

  // The same scene drawn whole, the reference.
  off_ok = 0;
  dirty_told = dirty_whole = dirty_n = 0;
  CHECK(submit(sc, TOTAL, 0.10, 0.15, 0.20) == 1);
  CHECK(encode_inst_submitted == full_submitted);
  uint8_t *px_ref = read_offscreen_bgra(W, H);
  CHECK(px_partial != NULL && px_ref != NULL);
  int diff_bytes = bgra_diff_bytes(px_partial, px_ref, W, H);
  printf("win_vbuf: partial redraw full_sub=%d part_sub=%d lens_drawn=%d segs_delta=%d diff_bytes=%d\n",
         full_submitted, partial_submitted, lens_after_cull, segs_delta, diff_bytes);
  CHECK(segs_delta == 1);
  CHECK(lens_after_cull == 0);
  // Not culled, two parts would submit about twice the whole frame's instances; culled, fewer than it once.
  CHECK(partial_submitted < full_submitted);
  CHECK(diff_bytes == 0);
  free(px_partial);

  // Three parts, one of them over the lens: the lens drawn (once), one segs upload, the same pixels.
  mb_host_render_dirty(100.0, 4.0, 20.0, 20.0);
  mb_host_render_dirty(80.0, 80.0, 44.0, 44.0);
  mb_host_render_dirty(40.0, 50.0, 16.0, 16.0);
  segs_before = segs_upload_calls;
  CHECK(submit(sc, TOTAL, 0.10, 0.15, 0.20, &np) == 1);
  CHECK(np == 3);
  int three_segs = segs_upload_calls - segs_before;
  int three_lens = encode_lens_drawn;
  int three_submitted = encode_inst_submitted;
  uint8_t *px_three = read_offscreen_bgra(W, H);
  int diff_three = bgra_diff_bytes(px_three, px_ref, W, H);
  printf("win_vbuf: partial redraw 3 parts part_sub=%d lens_drawn=%d segs_delta=%d diff_bytes=%d\n",
         three_submitted, three_lens, three_segs, diff_three);
  CHECK(three_segs == 1);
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
    double *lc = (double *)calloc((size_t)LT * MB_INST, sizeof(double));
    CHECK(lc != NULL);
    if (lc) {
      // 0: frosted glass at the top, outside every part (its capture [3, 43] x [-1, 21])
      fill_p0_rect(lc, 8.0, 4.0, 30.0, 12.0, 5.0, 0.9, 0.9, 0.95, 0.35, -591.0);
      lc[6] = 1.0;
      lc[7] = 1.0;
      lc[15] = 1.0;
      // 1-2: lens A, head (40, 40, 30, 30), child (-3000, 45, 3020, 10)
      fill_p0_rect(lc + 1 * MB_INST, 40.0, 40.0, 30.0, 30.0, 8.0, 1.0, 1.0, 1.0, 1.0, 0.0);
      lc[1 * MB_INST + 7] = 2.0;
      lc[1 * MB_INST + 12] = 1.0;
      lc[1 * MB_INST + 14] = 1.0;
      lc[1 * MB_INST + 15] = 1.0;
      fill_p0_rect(lc + 2 * MB_INST, -3000.0, 45.0, 3020.0, 10.0, 0.0, 0.95, 0.35, 0.15, 1.0, 0.0);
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
      CHECK(encode_lens_drawn == 2);
      lc[6 * MB_INST + 9] = 0.75;
      mb_host_render_dirty(30.0, 30.0, 50.0, 50.0);
      mb_host_render_dirty(14.0, 100.0, 48.0, 16.0);
      int lnp = 0;
      CHECK(submit(lc, LT, 0.60, 0.62, 0.66, &lnp) == 1);
      CHECK(lnp == 2);
      int lens_partial = encode_lens_drawn;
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

int main(void) {
  CHECK(mb_host_frames_dropped() == 0);
  test_dropped_step_logic();
  test_frame_late_logic();
  mb_render_init_offscreen(128.0, 128.0, 1.0);
  CHECK(dev != NULL && ctx != NULL && rtv != NULL);
  if (!dev || !ctx || !rtv) return 1;

  static double inst[128 * MB_INST];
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
  static double win0_inst[32 * MB_INST];
  memset(win0_inst, 0, sizeof win0_inst);
  for (int i = 0; i < 32; i++) {
    double *p = win0_inst + (size_t)i * MB_INST;
    p[16] = -1e9; p[17] = -1e9; p[18] = 1e9; p[19] = 1e9;
  }
  {
    // Place a bright green quad at slot 24 (well past window 1's instance count).
    double *g = win0_inst + (size_t)24 * MB_INST;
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
  static double win1_inst[2 * MB_INST];
  memset(win1_inst, 0, sizeof win1_inst);
  for (int i = 0; i < 2; i++) {
    double *p = win1_inst + (size_t)i * MB_INST;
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
  CHECK(ensure_levels(16, 16, 16, 16) == 1 && lv_w >= 16);
  render_wins[0].has_glass = 1;
  glass_idle_frames = 0;
  for (int i = 0; i < MB_GLASS_IDLE + 10; i++) {
    glass_drawn = 0;
    glass_idle_tick();
  }
  CHECK(lv_w >= 16);
  render_wins[0].has_glass = 0;
  for (int i = 0; i < MB_GLASS_IDLE; i++) {
    glass_drawn = 0;
    glass_idle_tick();
  }
  CHECK(lv_w == 0);

  if (failed) return 1;

  // Lightweight mock IDXGISwapChain1 to exercise flip+DComp same_as_shown, Present/Present1, occlusion, and glass.
  struct FakeSwapChain1 : public IDXGISwapChain1 {
    ULONG refs = 1;
    HRESULT next_hr = S_OK;
    int present_full_calls = 0;
    int present1_calls = 0;
    UINT last_dirty_count = 0;
    UINT present_count = 0;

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
    HRESULT STDMETHODCALLTYPE Present(UINT, UINT) override {
      present_full_calls++;
      HRESULT hr = next_hr;
      next_hr = S_OK;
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
    HRESULT STDMETHODCALLTYPE ResizeBuffers(UINT, UINT, UINT, DXGI_FORMAT, UINT) override { return S_OK; }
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
    HRESULT STDMETHODCALLTYPE Present1(UINT, UINT, const DXGI_PRESENT_PARAMETERS *pp) override {
      present1_calls++;
      last_dirty_count = pp ? pp->DirtyRectsCount : 0;
      HRESULT hr = next_hr;
      next_hr = S_OK;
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
  static double glass_scene[3 * MB_INST];
  memset(glass_scene, 0, sizeof glass_scene);
  {
    // [0]: atlas color quad on the left, sampling atlas texels (0, 0, 16, 16)
    double *a = glass_scene + 0 * MB_INST;
    a[0] = 8.0; a[1] = 8.0; a[2] = 48.0; a[3] = 48.0;
    a[5] = 3.0;
    a[8] = 1.0; a[9] = 1.0; a[10] = 1.0; a[11] = 1.0;
    a[12] = 0.0; a[13] = 0.0; a[14] = 16.0; a[15] = 16.0;
    a[16] = -1e9; a[17] = -1e9; a[18] = 1e9; a[19] = 1e9;
    // [1]: right-side cursor rect (x in [112..120], strictly outside glass blur dependency x <= 84 + 14 = 98)
    double *c = glass_scene + 1 * MB_INST;
    c[0] = 112.0; c[1] = 16.0; c[2] = 8.0; c[3] = 16.0;
    c[5] = 0.0;
    c[8] = 1.0; c[9] = 1.0; c[10] = 0.0; c[11] = 1.0;
    c[16] = -1e9; c[17] = -1e9; c[18] = 1e9; c[19] = 1e9;
    // [2]: opaque frosted glass (g[6]=sat 1.0, g[15]=opacity 1.0) covering left atlas quad [12..56] and bare bg [56..84]
    double *g = glass_scene + 2 * MB_INST;
    g[0] = 12.0; g[1] = 12.0; g[2] = 72.0; g[3] = 40.0;
    g[4] = 4.0; g[5] = 5.0; g[6] = 1.0; g[7] = 4.0;
    g[8] = 1.0; g[9] = 1.0; g[10] = 1.0; g[11] = 0.15;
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
  chain = &fake_sc0;
  rw->shown_ok = 0;
  rw->swap_needs_full = 0;
  rw->commit_owed = 0;
  canvas_ok = 0;

  // 10. same_as_shown skip hit: identical frame skips Map(vbuf), Present1, and ad_frame_serial increment.
  CHECK(mb_render_present_opts(glass_scene, 3, 0.1, 0.1, 0.1, 0) == 1);
  CHECK(rw->shown_ok == 1 && mb_render_last_presented(0) == 1);
  CHECK(fake_sc0.present_full_calls == 1 && fake_sc0.present1_calls == 0);
  int map_before = map_vbuf_calls;
  uint64_t serial_before = rw->ad_frame_serial;
  mb_host_render_dirty(112.0, 16.0, 8.0, 16.0);
  CHECK(mb_render_present_opts(glass_scene, 3, 0.1, 0.1, 0.1, 0) == 0);
  CHECK(mb_render_last_presented(0) == 0);
  CHECK(map_vbuf_calls == map_before);
  CHECK(fake_sc0.present_full_calls == 1 && fake_sc0.present1_calls == 0);
  CHECK(dirty_told == 0 && dirty_whole == 0 && dirty_n == 0);
  CHECK(rw->ad_frame_serial == serial_before);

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
    CHECK(!mb_atlas_fits(0, side, 16, 16) && mb_atlas_fits(0, 0, 16, 16));
    static double pages_scene[2 * MB_INST];
    memset(pages_scene, 0, sizeof pages_scene);
    for (int i = 0; i < 2; i++) {
      double *q = pages_scene + i * MB_INST;
      q[0] = 8.0 + 56.0 * i; q[1] = 8.0; q[2] = 48.0; q[3] = 48.0;
      q[5] = 3.0;
      q[8] = 1.0; q[9] = 1.0; q[10] = 1.0; q[11] = 1.0;
      q[12] = 0.0; q[13] = i == 0 ? 0.0 : (double)side; q[14] = 16.0; q[15] = 16.0;
      q[16] = -1e9; q[17] = -1e9; q[18] = 1e9; q[19] = 1e9;
    }
    uint8_t p0_before[4] = {}, p0[4] = {}, p1[4] = {};
    CHECK(mb_render_present_opts(pages_scene, 1, 0.0, 0.0, 0.0, 1) == 1);
    CHECK(read_tex_bgra(off_target, 32, 32, p0_before) == 1);
    uint64_t seq0 = g_atlas_overwrite_seq;
    CHECK(mb_host_atlas_pages(0, 2) == 1 && atlas_pages_n == 2 && mb_host_atlas_pages_now(0) == 2);
    CHECK(g_atlas_overwrite_seq == seq0);  // a page added: nothing overwritten
    CHECK(mb_atlas_fits(0, side, 16, 16) && !mb_atlas_fits(0, 2 * side, 16, 16) && !mb_atlas_fits(side - 8, side, 16, 16));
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

  // Clean up mock swapchain/dcomp before mb_render_forget(1).
  mb_render_use(1);
  chain = NULL;
  dcomp = saved_dcomp;
  flip_chain = saved_flip;
  mb_render_forget(1);
  if (w1_tex) w1_tex->Release();
  mb_render_use(0);
  chain = NULL;

  // 19. Partial redraws cull on the CPU what cannot reach their parts and draw the same pixels as a whole frame.
  test_partial_redraw_cull();

  if (failed) return 1;
  printf("win_vbuf: ok\n");
  return 0;
}
