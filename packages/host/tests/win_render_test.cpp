// Standalone Windows D3D11 WARP shader-bake & Liquid Glass numerical smoke test driver.
// Zero Pion/MoonBit runtime dependency (uses MB_NO_MOONBIT_H).
//
// Build (MSVC Developer Command Prompt):
//   cl /nologo /O2 /EHsc /DMB_NO_MOONBIT_H /Ipackages/host/native ^
//     packages/host/tests/win_render_test.cpp packages/host/tests/win_import_fixture.cpp ^
//     packages/host/native/win_render.cpp /Fe:win_render_test.exe
//
// Modes:
//   --pass1 : expects INVAR_IGNORE_BAKED=1 + empty INVAR_SHADERS=<gen_dir>; compiles all 24
//             shaders via D3DCompile -> writes <key>.cso to <gen_dir> & runs a 1-frame sanity draw.
//   --pass2 : expects INVAR_IGNORE_BAKED unset + empty INVAR_SHADERS=<verify_dir>; asserts
//             baked_hits == 24, disk_hits == 0, runtime_compiles == 0 & runs full WARP numerical smoke.
//   --pass2-atlas : same setup and baked-shader assertions as --pass2 (meant for a small INVAR_ATLAS_SIZE, e.g.
//             1024), but runs only the atlas-bound checks (V-text-gamma atlas upload + V18-GlassOverlayDamage);
//             the rest of the numerical suite does not depend on the atlas size and runs once under --pass2.

#ifndef MB_NO_MOONBIT_H
#define MB_NO_MOONBIT_H
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <d3d11.h>
#include <fcntl.h>
#include <io.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "win_render.h"
extern "C" void mb_test_fail_layer_alloc(int n);
#include "cr_mips.h"
#include "win_v19_portable_hlsl.h"
#include "win_display_capture_stream_test.h"
#include "win_layer_import_test.h"

static size_t g_test_buf_len = 0;
static ID3D11ShaderResourceView *g_test_pic_srv = NULL;
static ID3D11ShaderResourceView *g_test_stream_srv = NULL;
static int32_t g_test_stream_backdrop = 0;

extern "C" {
int mb_render_init_offscreen(double w, double h, double scale);
int invar_win_offscreen_resize(double w, double h, double scale);
int invar_win_offscreen_read_rgba(uint8_t *out, int max_bytes);
int invar_win_last_part_rect(int *w_out, int *h_out);
void invar_win_glass_force_mixed_pressure(int miss_tid, int hit_tid);
void invar_win_reset_canvas_kept(void);
int invar_win_glass_blurs(void);
void invar_win_glass_forget(void);
int invar_win_liquid_single_kind(const float *f, int32_t start, int32_t end);
void invar_win_set_liquid_ps_override(int mode);
void mb_host_render_dirty(double x, double y, double w, double h);
void invar_win_shader_stats(int *baked_hits, int *disk_hits, int *runtime_compiles);
void invar_win_shader_stats_reset(void);
void invar_win_dump_shader_inputs(FILE *f);

size_t invar_test_array_length(const void *p) {
  (void)p;
  return g_test_buf_len;
}

const wchar_t *mb_win_env(const wchar_t *name) {
  static wchar_t buf[8][MAX_PATH * 2];
  static int slot = 0;
  wchar_t *dst = buf[(slot++) & 7];
  DWORD n = GetEnvironmentVariableW(name, dst, MAX_PATH * 2);
  if (n == 0 || n >= MAX_PATH * 2) return NULL;
  return dst;
}

const wchar_t *mb_win_app_id(void) { return L""; }
const wchar_t *mb_win_data_said(void) { return L""; }
int mb_win_data_dir_only(void) { return 0; }
void *mb_image_srv(int id) { return id == 1 ? g_test_pic_srv : NULL; }
uint64_t mb_image_generation(void) { return 0; }
uint64_t mb_image_free_generation(void) { return 0; }
int32_t mb_atlas_gen_now(void) { return 0; }
void mb_atlas_lost(void) {}
void mb_image_device_lost(void) {}
void mb_image_device_restored(void) {}
void mb_stream_device_lost(void) {}
void mb_stream_device_restored(void) {}
void mb_views_device_lost(void) {}
void mb_views_device_restored(void) {}
void *mb_stream_srv(int id) { return id == 1 ? g_test_stream_srv : NULL; }
uint64_t mb_stream_frame_seq(int id) { (void)id; return 0; }
int32_t mb_stream_is_backdrop_only(int32_t id) { return id == 1 ? g_test_stream_backdrop : 0; }
void mb_text_set_scale(double scale) { (void)scale; }
void mb_text_flush_ahead(void) {}
int mb_views_count(void) { return 0; }
int mb_views_stream_of(int vid) { (void)vid; return 0; }
void mb_views_draw_under(uint8_t *out, int w, int h, double scale) {
  (void)out; (void)w; (void)h; (void)scale;
}
double mb_app_scale(void) { return 1.0; }
void mb_host_request_frame(void) {}
void mb_host_wake_after(double) {}
void mb_host_wake_now(void) {}
void mb_host_wake_window_after(int, double) {}
}

static const int INST_SIZE = 64;
static const int EXPECTED_SHADER_KEYS = 26;

static void push_inst(
    float *buf, int *count,
    double x, double y, double w, double h,
    double radius, double kind, double p6, double p7,
    double r, double g, double b, double a,
    double c2a, double c2b, double c2c, double c2d,
    double tex_id, double pad1, double pad2, double pad3) {
  float *o = buf + (size_t)(*count) * INST_SIZE;
  memset(o, 0, sizeof(float) * INST_SIZE);
  o[0] = x; o[1] = y; o[2] = w; o[3] = h;
  o[4] = radius; o[5] = kind; o[6] = p6; o[7] = p7;
  o[8] = r; o[9] = g; o[10] = b; o[11] = a;
  o[12] = c2a; o[13] = c2b; o[14] = c2c; o[15] = c2d;
  o[16] = 0.0; o[17] = 0.0; o[18] = 1e9; o[19] = 1e9;
  o[20] = tex_id; o[21] = pad1; o[22] = pad2; o[23] = pad3;
  o[36] = radius; o[37] = radius; o[38] = radius; o[39] = radius;
  (*count)++;
}

static int render_and_sample(
    const float *inst, int count,
    double bg_r, double bg_g, double bg_b,
    int px, int py,
    int *out_r, int *out_g, int *out_b) {
  const int W = 320, H = 240;
  const double SCALE = 2.0;
  static uint8_t rgba[320 * 240 * 4];
  memset(rgba, 0, sizeof rgba);
  g_test_buf_len = sizeof rgba;
  int ok = mb_render_pixels_of(inst, count, bg_r, bg_g, bg_b, SCALE, W, H, rgba);
  if (!ok) return 0;
  size_t idx = ((size_t)py * W + (size_t)px) * 4;
  *out_r = rgba[idx + 0];
  *out_g = rgba[idx + 1];
  *out_b = rgba[idx + 2];
  return 1;
}

static int check_rgb(const char *name, int r, int g, int b, int er, int eg, int eb, int tol) {
  int dr = abs(r - er), dg = abs(g - eg), db = abs(b - eb);
  printf("  [%s] %s: got=(%d,%d,%d) expected=(%d,%d,%d) tol=+/-%d\n",
         (dr <= tol && dg <= tol && db <= tol) ? "PASS" : "FAIL",
         name, r, g, b, er, eg, eb, tol);
  return (dr <= tol && dg <= tol && db <= tol) ? 1 : 0;
}

static int render_rgba(
    const float *inst, int count,
    double bg_r, double bg_g, double bg_b,
    double scale, int w, int h, uint8_t *rgba) {
  memset(rgba, 0, (size_t)w * (size_t)h * 4);
  g_test_buf_len = (size_t)w * (size_t)h * 4;
  return mb_render_pixels_of(inst, count, bg_r, bg_g, bg_b, scale, w, h, rgba);
}

static int px_luma_of(const uint8_t *rgba, int w, int x, int y) {
  size_t idx = ((size_t)y * (size_t)w + (size_t)x) * 4;
  return (rgba[idx] * 2126 + rgba[idx + 1] * 7152 + rgba[idx + 2] * 722) / 10000;
}

static int run_v8_v9_2d_roi(void) {
  const int W3 = 480, H3 = 300;
  const double S3 = 3.0;
  static uint8_t rgba[480 * 300 * 4];
  float inst[48 * INST_SIZE];
  int ok = 1;

  // V8-A: Slider Dark 2D ROI
  {
    int n = 0;
    push_inst(inst, &n, 10.0, 47.0, 70.0, 6.0, 3.0, 0.0, 0.0, 0.0, 0.0, 136.0/255.0, 1.0, 1.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0);
    push_inst(inst, &n, 80.0, 47.0, 70.0, 6.0, 3.0, 0.0, 0.0, 0.0, 104.0/255.0, 104.0/255.0, 110.0/255.0, 1.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0);
    push_inst(inst, &n, 51.0, 31.0, 58.0, 38.0, 19.0, 6.0, 1.0, -16.0, 1.0, 1.0, 1.0, 0.0, 1.0, 9.0, 0.0, 1.0, -1.0, 9.0, 0.0, 0.0);
    if (!render_rgba(inst, n, 28.0/255.0, 28.0/255.0, 30.0/255.0, S3, W3, H3, rgba)) return 0;

    double best_blue_h = 0.0, best_grey_h = 0.0;
    double blue_peak_dx = -1.0, grey_peak_dx = -1.0;
    for (int i = 0; i <= 18; i++) {
      int xb = 153 + i, xg = 326 - i;
      double dx_pt = (i + 0.5) / S3;
      int cntB = 0, cntG = 0;
      for (int y = 93; y < 207; y++) {
        size_t ib = ((size_t)y * W3 + (size_t)xb) * 4;
        if ((int)rgba[ib + 2] - (int)rgba[ib] > 100) cntB++;
        if (px_luma_of(rgba, W3, xg, y) > 60) cntG++;
      }
      if (cntB / S3 > best_blue_h) { best_blue_h = cntB / S3; blue_peak_dx = dx_pt; }
      if (cntG / S3 > best_grey_h) { best_grey_h = cntG / S3; grey_peak_dx = dx_pt; }
    }
    int cnt55_b = 0, cnt55_g = 0;
    for (int y = 93; y < 207; y++) {
      size_t i55 = ((size_t)y * W3 + 169) * 4;
      if ((int)rgba[i55 + 2] - (int)rgba[i55] > 100) cnt55_b++;
      if (px_luma_of(rgba, W3, 310, y) > 72) cnt55_g++;
    }
    double h55_b = cnt55_b / S3, h55_g = cnt55_g / S3;
    size_t il = (150 * W3 + 237) * 4, ir = (150 * W3 + 243) * 4;
    size_t it = (105 * W3 + 156) * 4, ib = (195 * W3 + 156) * 4;
    int split_ok = ((int)rgba[il + 2] - (int)rgba[il] > 100) && ((int)rgba[ir + 2] - (int)rgba[ir] < 25);
    int zero_blue_ok = ((int)rgba[it + 2] - (int)rgba[it] < 25) && ((int)rgba[ib + 2] - (int)rgba[ib] < 25);
    int y_hair = px_luma_of(rgba, W3, 240, 93);
    int y_rim = px_luma_of(rgba, W3, 240, 95);
    int y_sh = px_luma_of(rgba, W3, 240, 99);
    int y_dome = px_luma_of(rgba, W3, 240, 120);
    int y_low = px_luma_of(rgba, W3, 240, 165);
    int v8a_ok = (best_blue_h >= 9.5 && best_blue_h <= 12.5) &&
                 (blue_peak_dx >= 0.33 && blue_peak_dx <= 1.50) &&
                 (best_grey_h >= 9.5 && best_grey_h <= 12.5) &&
                 (grey_peak_dx >= 0.33 && grey_peak_dx <= 1.50) &&
                 (h55_b >= 5.6 && h55_b <= 6.4) && (h55_g >= 5.6 && h55_g <= 6.4) &&
                 split_ok && zero_blue_ok &&
                 (y_dome < y_low) && (y_rim > y_dome) && (y_rim > y_sh) && (y_hair < y_rim);
    printf("  [%s] V8-A slider dark 2D ROI: bluePeak=%.2f@%.3f greyPeak=%.2f@%.3f h55=(%.2f,%.2f) 5pt=(%d,%d,%d,%d,%d)\n",
           v8a_ok ? "PASS" : "FAIL", best_blue_h, blue_peak_dx, best_grey_h, grey_peak_dx, h55_b, h55_g, y_hair, y_rim, y_sh, y_dome, y_low);
    ok &= v8a_ok;
  }

  // V8-B: Slider vertical monotonicity (zero folding)
  {
    int n = 0;
    for (int si = 0; si < 38; si++) {
      push_inst(inst, &n, 45.0, 31.0 + si, 70.0, 1.0, 0.0, 0.0, 0.0, 0.0, 0.0, (double)si / 37.0, 0.0, 1.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0);
    }
    push_inst(inst, &n, 51.0, 31.0, 58.0, 38.0, 19.0, 6.0, 1.0, -16.0, 1.0, 1.0, 1.0, 0.0, 1.0, 9.0, 0.0, 1.0, -1.0, 9.0, 0.0, 0.0);
    if (!render_rgba(inst, n, 0.0, 0.0, 0.0, S3, W3, H3, rgba)) return 0;
    int mono_ok = 1, prev_g = -1;
    for (int y = 138; y <= 162; y++) {
      int g = rgba[((size_t)y * W3 + 159) * 4 + 1];
      if (prev_g >= 0 && g < prev_g - 2) mono_ok = 0;
      prev_g = g;
    }
    printf("  [%s] V8-B slider vertical monotonicity (zero folding)\n", mono_ok ? "PASS" : "FAIL");
    ok &= mono_ok;
  }

  // V8-C & V8-D: Light Slider full blue/grey track + 5pt 3D thickness + 124x48 dropRole=0 + role0 zoom=1.18
  {
    int n = 0;
    push_inst(inst, &n, 10.0, 47.0, 70.0, 6.0, 3.0, 0.0, 0.0, 0.0, 0.0, 136.0/255.0, 1.0, 1.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0);
    push_inst(inst, &n, 80.0, 47.0, 70.0, 6.0, 3.0, 0.0, 0.0, 0.0, 115.0/255.0, 115.0/255.0, 122.0/255.0, 1.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0);
    push_inst(inst, &n, 51.0, 31.0, 58.0, 38.0, 19.0, 6.0, 1.0, -16.0, 1.0, 1.0, 1.0, 0.0, 1.0, 9.0, 0.0, 1.0, -1.0, 9.0, 0.0, 0.0);
    if (!render_rgba(inst, n, 1.0, 1.0, 1.0, S3, W3, H3, rgba)) return 0;
    double l_best_b = 0.0, l_best_g = 0.0, l_dx_b = -1.0, l_dx_g = -1.0;
    for (int i = 0; i <= 18; i++) {
      int xb = 153 + i, xg = 326 - i;
      double dx_pt = (i + 0.5) / S3;
      int cntB = 0, cntG = 0;
      for (int y = 93; y < 207; y++) {
        size_t ib = ((size_t)y * W3 + (size_t)xb) * 4;
        if ((int)rgba[ib + 2] - (int)rgba[ib] > 100) cntB++;
        int lg = px_luma_of(rgba, W3, xg, y);
        if (lg > 40 && lg < 175) cntG++;
      }
      if (cntB / S3 > l_best_b) { l_best_b = cntB / S3; l_dx_b = dx_pt; }
      if (cntG / S3 > l_best_g) { l_best_g = cntG / S3; l_dx_g = dx_pt; }
    }
    int lc55_b = 0, lc55_g = 0;
    for (int y = 93; y < 207; y++) {
      size_t i55 = ((size_t)y * W3 + 169) * 4;
      if ((int)rgba[i55 + 2] - (int)rgba[i55] > 100) lc55_b++;
      int lg55 = px_luma_of(rgba, W3, 310, y);
      if (lg55 > 40 && lg55 < 175) lc55_g++;
    }
    double lh55_b = lc55_b / S3, lh55_g = lc55_g / S3;
    size_t lil = (150 * W3 + 237) * 4, lir = (150 * W3 + 243) * 4;
    size_t lit = (105 * W3 + 156) * 4, lib = (195 * W3 + 156) * 4;
    int l_split_ok = ((int)rgba[lil + 2] - (int)rgba[lil] > 100) && ((int)rgba[lir + 2] - (int)rgba[lir] < 25);
    int l_zero_ok = ((int)rgba[lit + 2] - (int)rgba[lit] < 25) && ((int)rgba[lib + 2] - (int)rgba[lib] < 25);
    int y_hair = px_luma_of(rgba, W3, 240, 93), y_rim = px_luma_of(rgba, W3, 240, 95);
    int y_sh = px_luma_of(rgba, W3, 240, 99), y_dome = px_luma_of(rgba, W3, 240, 120), y_low = px_luma_of(rgba, W3, 240, 165);
    int v8c_ok = (l_best_b >= 9.5 && l_best_b <= 12.5) && (l_dx_b >= 0.33 && l_dx_b <= 1.50) &&
                 (l_best_g >= 9.5 && l_best_g <= 12.5) && (l_dx_g >= 0.33 && l_dx_g <= 1.50) &&
                 (lh55_b >= 5.6 && lh55_b <= 6.4) && (lh55_g >= 5.6 && lh55_g <= 6.4) &&
                 l_split_ok && l_zero_ok &&
                 (y_hair < y_low - 15) && (y_rim > y_hair) && (y_sh < y_low) && (y_dome < y_low);
    printf("  [%s] V8-C slider light 2D ROI: bluePeak=%.2f@%.3f greyPeak=%.2f@%.3f h55=(%.2f,%.2f) 5pt=(%d,%d,%d,%d,%d)\n",
           v8c_ok ? "PASS" : "FAIL", l_best_b, l_dx_b, l_best_g, l_dx_g, lh55_b, lh55_g, y_hair, y_rim, y_sh, y_dome, y_low);
    ok &= v8c_ok;

    n = 0;
    push_inst(inst, &n, 10.0, 47.0, 140.0, 6.0, 3.0, 0.0, 0.0, 0.0, 0.0, 136.0/255.0, 1.0, 1.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0);
    push_inst(inst, &n, 18.0, 26.0, 124.0, 48.0, 24.0, 6.0, 1.0, 0.0, 1.0, 1.0, 1.0, 0.0, 1.0, 8.0, 0.0, 1.0, -1.0, 3.0, 0.0, 0.0);
    if (!render_rgba(inst, n, 28.0/255.0, 28.0/255.0, 30.0/255.0, S3, W3, H3, rgba)) return 0;
    int cnt = 0;
    for (int y = 78; y < 222; y++) {
      size_t i = ((size_t)y * W3 + 57) * 4;
      if ((int)rgba[i + 2] - (int)rgba[i] > 100) cnt++;
    }
    double h_mag = cnt / S3;
    n = 0;
    push_inst(inst, &n, 40.0, 31.8, 80.0, 1.0, 0.0, 0.0, 0.0, 0.0, 48.0/255.0, 209.0/255.0, 88.0/255.0, 1.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0);
    push_inst(inst, &n, 40.0, 30.0, 80.0, 40.0, 20.0, 6.0, 1.0, -0.18, 1.0, 1.0, 1.0, 0.0, 1.0, 9.0, 0.0, 1.0, -1.0, 9.0, 0.0, 0.0);
    if (!render_rgba(inst, n, 28.0/255.0, 28.0/255.0, 30.0/255.0, S3, W3, H3, rgba)) return 0;
    size_t ie = (90 * W3 + 240) * 4, im = (150 * W3 + 240) * 4;
    int edge_gr = (int)rgba[ie + 1] - (int)rgba[ie];
    int mid_gr = (int)rgba[im + 1] - (int)rgba[im];
    int v8d_ok = (h_mag < 7.0) && (edge_gr > 40) && (mid_gr < 15);
    printf("  [%s] V8-D role0 magnifier h=%.2f (<7.0) & zoom=1.18 edgeGR=%d midGR=%d\n", v8d_ok ? "PASS" : "FAIL", h_mag, edge_gr, mid_gr);
    ok &= v8d_ok;
  }

  // V9-A: Switch ON 3x 2D ROI (exact 3-row TIR + pinched core + moat from y_top+2 + right outer tip)
  {
    int n = 0;
    push_inst(inst, &n, 48.5, 35.2, 63.0, 28.0, 14.0, 0.0, 0.0, 0.0, 48.0/255.0, 209.0/255.0, 88.0/255.0, 1.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0);
    push_inst(inst, &n, 61.4, 30.0, 59.2, 38.4, 19.2, 6.0, 1.0, -32.0, 1.0, 1.0, 1.0, 0.0, 1.0, 9.0, 0.0, 1.0, -1.0, 9.0, 0.0, 0.0);
    if (!render_rgba(inst, n, 28.0/255.0, 28.0/255.0, 30.0/255.0, S3, W3, H3, rgba)) return 0;
    size_t i0 = (90 * W3 + 273) * 4, i1 = (91 * W3 + 273) * 4, i2 = (92 * W3 + 273) * 4;
    int gr0 = (int)rgba[i0 + 1] - (int)rgba[i0];
    int gr1 = (int)rgba[i1 + 1] - (int)rgba[i1];
    int gr2 = (int)rgba[i2 + 1] - (int)rgba[i2];
    int core_top = -1, core_bot = -1;
    for (int y = 96; y < 199; y++) {
      size_t iy = ((size_t)y * W3 + 273) * 4;
      if ((int)rgba[iy + 1] - (int)rgba[iy] > 60) {
        if (core_top < 0) core_top = y;
        core_bot = y;
      }
    }
    double core_h = (core_bot - core_top + 1) / S3;
    double moat_pt = (core_top - 92) / S3;
    size_t itip = (148 * W3 + 360) * 4;
    int gr_tip = (int)rgba[itip + 1] - (int)rgba[itip];
    int v9a_ok = (gr0 < 15) && (gr1 > 60) && (gr2 < 15) && (core_h >= 20.0 && core_h <= 22.5) && (moat_pt >= 6.5) && (gr_tip < 15);
    printf("  [%s] V9-A switch ON 3x ROI: rows=(%d,%d,%d) core=%.2f moat=%.2f tipGR=%d\n",
           v9a_ok ? "PASS" : "FAIL", gr0, gr1, gr2, core_h, moat_pt, gr_tip);
    ok &= v9a_ok;
  }

  // V9-B: Switch ON 2x phase-shifted green mass
  {
    const double phases[2] = { 30.0, 30.25 };
    int v9b_ok = 1;
    for (int pi = 0; pi < 2; pi++) {
      int n = 0;
      push_inst(inst, &n, 48.5, phases[pi] + 5.2, 63.0, 28.0, 14.0, 0.0, 0.0, 0.0, 48.0/255.0, 209.0/255.0, 88.0/255.0, 1.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0);
      push_inst(inst, &n, 61.4, phases[pi], 59.2, 38.4, 19.2, 6.0, 1.0, -32.0, 1.0, 1.0, 1.0, 0.0, 1.0, 9.0, 0.0, 1.0, -1.0, 9.0, 0.0, 0.0);
      if (!render_rgba(inst, n, 28.0/255.0, 28.0/255.0, 30.0/255.0, 2.0, 320, 200, rgba)) return 0;
      int mass = 0;
      for (int y = 60; y <= 64; y++) {
        size_t iy = ((size_t)y * 320 + 182) * 4;
        if (rgba[iy + 1] > rgba[iy]) mass += (int)rgba[iy + 1] - (int)rgba[iy];
      }
      if (mass <= 40) v9b_ok = 0;
    }
    printf("  [%s] V9-B switch ON 2x phase-shifted integrated green mass\n", v9b_ok ? "PASS" : "FAIL");
    ok &= v9b_ok;
  }

  // V9-C: Switch OFF luminance contrast, rim profile & right end-cap inner row (dropDisp=0)
  {
    int n = 0;
    push_inst(inst, &n, 48.5, 35.2, 63.0, 28.0, 14.0, 0.0, 0.0, 0.0, 120.0/255.0, 120.0/255.0, 128.0/255.0, 173.0/255.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0);
    push_inst(inst, &n, 39.4, 30.0, 59.2, 38.4, 19.2, 6.0, 1.0, -32.0, 1.0, 1.0, 1.0, 0.0, 1.0, 9.0, 0.0, 1.0, -1.0, 9.0, 0.0, 0.0);
    if (!render_rgba(inst, n, 28.0/255.0, 28.0/255.0, 30.0/255.0, S3, W3, H3, rgba)) return 0;
    int yc = px_luma_of(rgba, W3, 10, 10), ycore = px_luma_of(rgba, W3, 207, 148);
    int yrim = px_luma_of(rgba, W3, 207, 92), ymoat = px_luma_of(rgba, W3, 207, 102);
    int rc1 = px_luma_of(rgba, W3, 291, 148), rc2 = px_luma_of(rgba, W3, 288, 148), rc3 = px_luma_of(rgba, W3, 285, 148);
    int v9c_ok = (ycore > yc + 15) && (yrim > ymoat) && (rc1 > yc + 10) && (rc2 > yc + 10) && (rc3 > yc + 10);
    printf("  [%s] V9-C switch OFF luminance & right cap: card=%d core=%d rim=%d moat=%d rcap=(%d,%d,%d)\n",
           v9c_ok ? "PASS" : "FAIL", yc, ycore, yrim, ymoat, rc1, rc2, rc3);
    ok &= v9c_ok;
  }

  // V9-D: Light Segmented Prism (45pt dropRole=3 over white card) + interior text ROI zero dispersion delta
  {
    int n = 0;
    push_inst(inst, &n, 25.0, 27.0, 110.0, 45.0, 22.5, 6.0, 1.0, -48.0, 1.0, 1.0, 1.0, 0.0, 1.0, 9.0, 0.0, 1.0, -1.0, 9.0, 0.04, 0.0);
    if (!render_rgba(inst, n, 1.0, 1.0, 1.0, S3, W3, H3, rgba)) return 0;
    size_t itop = (84 * W3 + 240) * 4, ibot = (213 * W3 + 240) * 4, icap = (148 * W3 + 78) * 4;
    int cyan_top = (int)rgba[itop + 2] - (int)rgba[itop];
    int cyan = (int)rgba[ibot + 2] - (int)rgba[ibot];
    int amber = (int)rgba[icap] - (int)rgba[icap + 2];
    static uint8_t rgba_c0[W3 * H3 * 4];
    n = 0;
    push_inst(inst, &n, 72.0, 45.0, 16.0, 9.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 1.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0);
    push_inst(inst, &n, 25.0, 27.0, 110.0, 45.0, 22.5, 6.0, 1.0, -48.0, 1.0, 1.0, 1.0, 0.0, 1.0, 9.0, 0.0, 1.0, -1.0, 9.0, 0.04, 0.0);
    if (!render_rgba(inst, n, 1.0, 1.0, 1.0, S3, W3, H3, rgba)) return 0;
    n = 0;
    push_inst(inst, &n, 72.0, 45.0, 16.0, 9.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 1.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0);
    push_inst(inst, &n, 25.0, 27.0, 110.0, 45.0, 22.5, 6.0, 1.0, -48.0, 1.0, 1.0, 1.0, 0.0, 1.0, 9.0, 0.0, 1.0, -1.0, 9.0, 0.0, 0.0);
    if (!render_rgba(inst, n, 1.0, 1.0, 1.0, S3, W3, H3, rgba_c0)) return 0;
    int max_txt_diff = 0;
    for (int ty = 132; ty <= 165; ty++) {
      for (int tx = 210; tx <= 270; tx++) {
        size_t k = ((size_t)ty * W3 + (size_t)tx) * 4;
        for (int c = 0; c < 3; c++) {
          int d = abs((int)rgba[k + c] - (int)rgba_c0[k + c]);
          if (d > max_txt_diff) max_txt_diff = d;
        }
      }
    }
    int v9d_ok = (cyan_top >= 10) && (cyan >= 10) && (amber >= 20) && (max_txt_diff == 0);
    // Role 3 Segmented text-scale (12pt stroke -> 35..37px@3x) & outer track pinch (8.0pt white ring vs 11.5pt gray track)
    n = 0;
    push_inst(inst, &n, 15.0, 32.5, 130.0, 34.0, 17.0, 0.0, 0.0, 0.0, 195.0/255.0, 195.0/255.0, 198.0/255.0, 1.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0);
    push_inst(inst, &n, 78.0, 43.5, 4.0, 12.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 1.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0);
    push_inst(inst, &n, 25.0, 27.0, 110.0, 45.0, 22.5, 6.0, 1.0, -48.0, 1.0, 1.0, 1.0, 0.0, 1.0, 9.0, 0.0, 1.0, -1.0, 9.0, 0.04, 0.0);
    if (!render_rgba(inst, n, 1.0, 1.0, 1.0, S3, W3, H3, rgba)) return 0;
    int dark_span = 0;
    for (int sy = 110; sy <= 190; sy++) {
      if (px_luma_of(rgba, W3, 240, sy) < 120) dark_span++;
    }
    int l_ring = px_luma_of(rgba, W3, 240, 105);
    int l_track = px_luma_of(rgba, W3, 240, 116);
    int seg_scale_ok = (dark_span >= 35 && dark_span <= 37) && (l_ring >= 225 && l_track <= 210 && l_ring - l_track >= 20);
    v9d_ok &= seg_scale_ok;
    printf("  [%s] V9-D light segmented prism & scale: top(B-R)=%d bot(B-R)=%d cap(R-B)=%d textDiff=%d strokeSpan=%d(35..37) ring8=%d track11.5=%d\n",
           v9d_ok ? "PASS" : "FAIL", cyan_top, cyan, amber, max_txt_diff, dark_span, l_ring, l_track);
    ok &= v9d_ok;
  }

  // V9-Tab: Role 4 Tab monotonic outer meniscus (no fake badge copy from 7pt inward; 1pt bar 1.8pt inward refracts into the 1.5pt outer lip)
  {
    static uint8_t rgba_empty[W3 * H3 * 4];
    static uint8_t rgba_lip[W3 * H3 * 4];
    int n = 0;
    push_inst(inst, &n, 10.0, 28.0, 140.0, 44.0, 22.0, 0.0, 0.0, 0.0, 42.0/255.0, 42.0/255.0, 48.0/255.0, 1.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0);
    push_inst(inst, &n, 30.0, 25.0, 88.0, 50.0, 25.0, 6.0, 1.0, -64.0, 1.0, 1.0, 1.0, 0.0, 1.0, 9.0, 0.0, 1.0, -1.0, 9.0, 0.0, 0.0);
    if (!render_rgba(inst, n, 16.0/255.0, 16.0/255.0, 20.0/255.0, S3, W3, H3, rgba_empty)) return 0;
    n = 0;
    push_inst(inst, &n, 10.0, 28.0, 140.0, 44.0, 22.0, 0.0, 0.0, 0.0, 42.0/255.0, 42.0/255.0, 48.0/255.0, 1.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0);
    push_inst(inst, &n, 109.0, 28.0, 2.0, 44.0, 1.0, 0.0, 0.0, 0.0, 1.0, 149.0/255.0, 0.0, 1.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0);
    push_inst(inst, &n, 30.0, 25.0, 88.0, 50.0, 25.0, 6.0, 1.0, -64.0, 1.0, 1.0, 1.0, 0.0, 1.0, 9.0, 0.0, 1.0, -1.0, 9.0, 0.0, 0.0);
    if (!render_rgba(inst, n, 16.0/255.0, 16.0/255.0, 20.0/255.0, S3, W3, H3, rgba)) return 0;
    n = 0;
    push_inst(inst, &n, 10.0, 28.0, 140.0, 44.0, 22.0, 0.0, 0.0, 0.0, 42.0/255.0, 42.0/255.0, 48.0/255.0, 1.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0);
    push_inst(inst, &n, 115.2, 45.0, 1.0, 10.0, 0.0, 0.0, 0.0, 0.0, 1.0, 149.0/255.0, 0.0, 1.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0);
    push_inst(inst, &n, 30.0, 25.0, 88.0, 50.0, 25.0, 6.0, 1.0, -64.0, 1.0, 1.0, 1.0, 0.0, 1.0, 9.0, 0.0, 1.0, -1.0, 9.0, 0.0, 0.0);
    if (!render_rgba(inst, n, 16.0/255.0, 16.0/255.0, 20.0/255.0, S3, W3, H3, rgba_lip)) return 0;
    size_t k_cap = ((size_t)150 * W3 + 349) * 4;
    int ghost_delta = abs((int)rgba[k_cap] - (int)rgba_empty[k_cap]) + abs((int)rgba[k_cap+1] - (int)rgba_empty[k_cap+1]) + abs((int)rgba[k_cap+2] - (int)rgba_empty[k_cap+2]);
    int lip_delta = abs((int)rgba_lip[k_cap] - (int)rgba_empty[k_cap]) + abs((int)rgba_lip[k_cap+1] - (int)rgba_empty[k_cap+1]) + abs((int)rgba_lip[k_cap+2] - (int)rgba_empty[k_cap+2]);
    size_t k_g0x = ((size_t)87 * W3 + 349) * 4;
    int gate0_same_x = abs((int)rgba[k_g0x] - (int)rgba_empty[k_g0x]) + abs((int)rgba[k_g0x+1] - (int)rgba_empty[k_g0x+1]) + abs((int)rgba[k_g0x+2] - (int)rgba_empty[k_g0x+2]);
    size_t k_g0c = ((size_t)87 * W3 + 311) * 4;
    int gate0_in_cap = abs((int)rgba[k_g0c] - (int)rgba_empty[k_g0c]) + abs((int)rgba[k_g0c+1] - (int)rgba_empty[k_g0c+1]) + abs((int)rgba[k_g0c+2] - (int)rgba_empty[k_g0c+2]);
    int v9tab_ok = (ghost_delta == 0) && (lip_delta >= 80) && (gate0_same_x == 0) && (gate0_in_cap == 0);
    printf("  [%s] V9-Tab Role 4 monotonic outer meniscus: ghostDelta=%d (==0) lipDelta=%d (>=80) gate0=(%d,%d) (==0)\n", v9tab_ok ? "PASS" : "FAIL", ghost_delta, lip_delta, gate0_same_x, gate0_in_cap);
    ok &= v9tab_ok;
  }

  // V9-Tab-No-Ghost: Role 4 strictly monotonic (empty vs bar A/B luma diff across the outer edge d=0..4pt, px_x=96..108)
  {
    static uint8_t rgba_ng0[W3 * H3 * 4];
    int n = 0;
    push_inst(inst, &n, 32.0, 18.0, 95.0, 63.5, 31.75, 6.0, 1.0, -64.0, 1.0, 1.0, 1.0, 0.0, 1.0, 9.0, 0.0, 1.0, -1.0, 9.0, 0.0, 0.0);
    if (!render_rgba(inst, n, 246.0/255.0, 244.0/255.0, 240.0/255.0, S3, W3, H3, rgba_ng0)) return 0;
    n = 0;
    push_inst(inst, &n, 37.0, 18.0, 1.5, 63.5, 0.0, 0.0, 0.0, 0.0, 90.0/255.0, 90.0/255.0, 90.0/255.0, 1.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0);
    push_inst(inst, &n, 32.0, 18.0, 95.0, 63.5, 31.75, 6.0, 1.0, -64.0, 1.0, 1.0, 1.0, 0.0, 1.0, 9.0, 0.0, 1.0, -1.0, 9.0, 0.0, 0.0);
    if (!render_rgba(inst, n, 246.0/255.0, 244.0/255.0, 240.0/255.0, S3, W3, H3, rgba)) return 0;
    int l_bar = px_luma_of(rgba, W3, 114, 149);
    int ghost_diff = 0, l_clean = 255;
    for (int gx = 96; gx <= 108; gx++) {
      int le = px_luma_of(rgba_ng0, W3, gx, 149);
      int lb = px_luma_of(rgba, W3, gx, 149);
      int gd = abs(lb - le);
      if (gd > ghost_diff) ghost_diff = gd;
      if (gx >= 99 && lb < l_clean) l_clean = lb;
    }
    int ng_ok = (l_bar < 130) && (ghost_diff <= 2) && (l_clean > 220);
    printf("  [%s] V9-Tab-No-Ghost Role 4 monotonic: barL@7pt=%d (<130) edgeGhost=%d (<=2) cleanEdgeL=%d (>220)\n", ng_ok ? "PASS" : "FAIL", l_bar, ghost_diff, l_clean);
    ok &= ng_ok;
  }

  // V9-Tab-Dark-Clarity: dark 50pt bar + 62pt Role 4 droplet (6pt overhang stays clear, no dead-black side ring)
  {
    int n = 0;
    push_inst(inst, &n, 10.0, 25.0, 140.0, 50.0, 25.0, 6.0, 1.0, 0.0, 32.0/255.0, 32.0/255.0, 32.0/255.0, 103.0/255.0, 0.6, 14.0, 0.0, 1.0, -567.0, 20.0, 0.0, 0.0);
    push_inst(inst, &n, 35.0, 19.0, 90.0, 62.0, 31.0, 6.0, 1.0, -64.0, 1.0, 1.0, 1.0, 0.0, 1.0, 9.0, 0.0, 1.0, -568.0, 9.0, 0.0, 0.0);
    if (!render_rgba(inst, n, 25.0/255.0, 27.0/255.0, 30.0/255.0, S3, W3, H3, rgba)) return 0;
    int top_l = px_luma_of(rgba, W3, 240, 66);
    int bot_l = px_luma_of(rgba, W3, 240, 234);
    int left_l = px_luma_of(rgba, W3, 106, 150);
    int right_l = px_luma_of(rgba, W3, 373, 150);
    int dk_ok = (top_l < 55) && (bot_l < 55) && (left_l >= 42) && (right_l >= 42);
    printf("  [%s] V9-Tab-Dark-Clarity Role 4: overhang top/bot=(%d,%d) (<55) sideRim=(%d,%d) (>=42)\n", dk_ok ? "PASS" : "FAIL", top_l, bot_l, left_l, right_l);
    ok &= dk_ok;
  }

  // V9-Tab-Wide-Dispersion: Role 4 over vertical dark strokes reaching under its top lip. At chroma 0.04 the lip parts
  // colours by a hair; at 0.16 (tab_lens_dispersion) it enters the lifted-lens dispersion branch: many times more
  // coloured pixels along the top lip, zero in the lens interior, zero outside the lens, and a single stroke's yellow
  // copies appear only to its left while cyan copies appear only to its right.
  {
    static uint8_t pxw[3][480 * 300 * 4];
    for (int pass = 0; pass < 3; pass++) {
      int n = 0;
      push_inst(inst, &n, 0.0, 0.0, 160.0, 100.0, 0.0, 0.0, 0.0, 0.0, 246.0/255.0, 244.0/255.0, 240.0/255.0, 1.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0);
      for (int k = 0; k < (pass < 2 ? 12 : 1); k++) {
        push_inst(inst, &n, pass < 2 ? 45.0 + k * 6.0 : 80.0, 1.5, 1.0, 10.5, 0.0, 0.0, 0.0, 0.0, 26.0/255.0, 26.0/255.0, 26.0/255.0, 1.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0);
      }
      push_inst(inst, &n, 35.0, 9.0, 90.0, 62.0, 31.0, 6.0, 1.0, -64.0, 1.0, 1.0, 1.0, 0.0, 1.0, 13.5, 0.0, 1.0, -572.0 - pass, 13.5, pass == 0 ? 0.04 : 0.16, 0.0);
      if (!render_rgba(inst, n, 246.0/255.0, 244.0/255.0, 240.0/255.0, S3, W3, H3, pxw[pass])) return 0;
    }
    int lip[2] = {0, 0}, mid[2] = {0, 0}, out_diff = 0, mid_diff = 0;
    for (int pass = 0; pass < 2; pass++) {
      for (int py = 27; py < 156; py++) {
        if (py >= 45 && py < 84) continue;
        int x0 = py < 45 ? 126 : 180, x1 = py < 45 ? 354 : 300;
        for (int px_x = x0; px_x < x1; px_x++) {
          const uint8_t *c = pxw[pass] + ((size_t)py * W3 + (size_t)px_x) * 4;
          int mx = c[0] > c[1] ? (c[0] > c[2] ? c[0] : c[2]) : (c[1] > c[2] ? c[1] : c[2]);
          int mn = c[0] < c[1] ? (c[0] < c[2] ? c[0] : c[2]) : (c[1] < c[2] ? c[1] : c[2]);
          if (mx - mn >= 48) (py < 45 ? lip : mid)[pass]++;
        }
      }
    }
    for (int py = 84; py < 156; py++)
      for (int px_x = 180; px_x < 300; px_x++)
        for (int ch = 0; ch < 3; ch++) {
          int d = abs((int)pxw[0][((size_t)py * W3 + (size_t)px_x) * 4 + ch] - (int)pxw[1][((size_t)py * W3 + (size_t)px_x) * 4 + ch]);
          if (d > mid_diff) mid_diff = d;
        }
    for (int py = 0; py < 21; py++)
      for (int px_x = 0; px_x < W3; px_x++)
        for (int ch = 0; ch < 3; ch++) {
          int d = abs((int)pxw[0][((size_t)py * W3 + (size_t)px_x) * 4 + ch] - (int)pxw[1][((size_t)py * W3 + (size_t)px_x) * 4 + ch]);
          if (d > out_diff) out_diff = d;
        }
    int side[4] = {0, 0, 0, 0};
    for (int py = 33; py < 42; py++)
      for (int px_x = 222; px_x < 261; px_x++) {
        const uint8_t *c = pxw[2] + ((size_t)py * W3 + (size_t)px_x) * 4;
        int yellow = c[2] + 30 <= (c[0] < c[1] ? c[0] : c[1]);
        int cyan = c[0] + 30 <= (c[1] < c[2] ? c[1] : c[2]);
        side[px_x < 241 ? 0 : 2] += yellow;
        side[px_x < 241 ? 1 : 3] += cyan;
      }
    int disp_ok = (lip[1] >= 150) && (lip[1] >= 3 * lip[0]) && (mid[0] == 0) && (mid[1] == 0) &&
                  (mid_diff <= 2) && (out_diff == 0) &&
                  (side[0] >= 20) && (side[1] == 0) && (side[2] == 0) && (side[3] >= 20);
    printf("  [%s] V9-Tab-Wide-Dispersion Role 4: lip=(%d,%d) mid=(%d,%d) mid_diff=%d out_diff=%d sides=(%d,%d,%d,%d)\n",
           disp_ok ? "PASS" : "FAIL", lip[0], lip[1], mid[0], mid[1], mid_diff, out_diff, side[0], side[1], side[2], side[3]);
    ok &= disp_ok;
  }

  // V9-E: Switch half-press p = 0.5 / 0.6 / 1.0 (no pinchWeight collapse at p=0.5)
  {
    const double ps[3] = { 0.5, 0.6, 1.0 };
    double hs[3] = { 0.0, 0.0, 0.0 };
    for (int pi = 0; pi < 3; pi++) {
      double p = ps[pi];
      int n = 0;
      push_inst(inst, &n, 48.5, 35.2, 63.0, 28.0, 14.0, 0.0, 0.0, 0.0, 48.0/255.0, 209.0/255.0, 88.0/255.0, 1.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0);
      push_inst(inst, &n, 61.4, 30.0, 59.2, 38.4, 19.2, 6.0, 1.0, -32.0, 1.0, 1.0, 1.0, 0.0, p, 9.0 * p, 0.0, 1.0, -1.0, 9.0 * p, 0.0, 0.0);
      if (!render_rgba(inst, n, 28.0/255.0, 28.0/255.0, 30.0/255.0, S3, W3, H3, rgba)) return 0;
      int top = -1, bot = -1;
      for (int y = 96; y < 199; y++) {
        size_t iy = ((size_t)y * W3 + 273) * 4;
        if ((int)rgba[iy + 1] - (int)rgba[iy] > 60) {
          if (top < 0) top = y;
          bot = y;
        }
      }
      hs[pi] = (bot - top + 1) / S3;
    }
    int v9e_ok = (hs[0] < 27.0) && (hs[2] < hs[1]) && (hs[1] <= hs[0]);
    printf("  [%s] V9-E switch half-press pinch: h(0.5)=%.2f h(0.6)=%.2f h(1.0)=%.2f\n", v9e_ok ? "PASS" : "FAIL", hs[0], hs[1], hs[2]);
    ok &= v9e_ok;
  }

  // V10: Regular Liquid Glass Light AA & Dark Bit-Exact Gate (@2x, R=24pt)
  {
    auto luma_f = [](const uint8_t *buf, int stride, int x, int y) -> double {
      size_t i = ((size_t)y * stride + (size_t)x) * 4;
      return 0.2126 * buf[i] + 0.7152 * buf[i + 1] + 0.0722 * buf[i + 2];
    };
    int n = 0;
    push_inst(inst, &n, 20.0, 20.0, 120.0, 80.0, 24.0, 6.0, 1.0, 2.1,
              253.0/255.0, 252.0/255.0, 253.0/255.0, 103.0/255.0,
              0.6, 14.0, 0.0, 1.0, -1.0, 18.0, 0.06, 0.0);
    if (!render_rgba(inst, n, 242.0/255.0, 240.0/255.0, 236.0/255.0, 2.0, 320, 240, rgba)) return 0;
    double masses[64];
    int nm = 0;
    const double bg_l = 0.2126 * 242.0 + 0.7152 * 240.0 + 0.0722 * 236.0;
    for (int py = 44; py <= 84; py++) {
      double mass = 0.0;
      for (int px = 200; px <= 284; px++) {
        double l = luma_f(rgba, 320, px, py);
        if (l < bg_l) mass += (bg_l - l);
      }
      masses[nm++] = mass / 2.0;
    }
    double max_d2 = 0.0;
    for (int k = 1; k < nm - 1; k++) {
      double d2 = fabs(masses[k - 1] - 2.0 * masses[k] + masses[k + 1]);
      if (d2 > max_d2) max_d2 = d2;
    }
    double side_min = 1e9;
    for (int sx = 270; sx <= 284; sx++) {
      double l = luma_f(rgba, 320, sx, 120);
      if (l < side_min) side_min = l;
    }
    double light_outer_top = luma_f(rgba, 320, 160, 39);
    double light_top = luma_f(rgba, 320, 160, 40);
    double light_mid = luma_f(rgba, 320, 160, 120);
    n = 0;
    push_inst(inst, &n, 20.0, 20.0, 120.0, 80.0, 24.0, 6.0, 1.0, 2.1,
              32.0/255.0, 32.0/255.0, 32.0/255.0, 103.0/255.0,
              0.6, 14.0, 0.0, 1.0, -1.0, 18.0, 0.06, 0.0);
    if (!render_rgba(inst, n, 28.0/255.0, 28.0/255.0, 30.0/255.0, 2.0, 320, 240, rgba)) return 0;
    double yd_mid = luma_f(rgba, 320, 160, 120), yd_top = luma_f(rgba, 320, 160, 40);
    uint32_t h1 = 2166136261u, h2 = 5381u;
    for (int ry = 38; ry <= 122; ry++) {
      for (int rx = 160; rx <= 283; rx++) {
        size_t idx = ((size_t)ry * 320 + (size_t)rx) * 4;
        for (int ch = 0; ch < 4; ch++) {
          uint32_t b = rgba[idx + ch];
          h1 = (h1 ^ b) * 16777619u;
          h2 = (h2 * 33u) ^ b;
        }
      }
    }
    int v10_hash_ok = (h1 == 2732478156u && h2 == 1261726368u);
    int v10_ok = (max_d2 <= 14.0) && (side_min >= 150.0 && side_min <= 176.0) &&
                 (light_outer_top <= light_mid - 15.0) && (light_top >= light_mid) &&
                 (yd_top > yd_mid + 5.0) && v10_hash_ok;
    printf("  [%s] V10 regular glass AA & dark ROI RGBA8 exact: light_d2=%.2f (<=14) side_min=%.1f ([150,176]) outer_top=%.1f top=%.1f mid=%.1f dark_top=%.1f>mid=%.1f roi_hash=(%u,%u)\n",
           v10_ok ? "PASS" : "FAIL", max_d2, side_min, light_outer_top, light_top, light_mid, yd_top, yd_mid, h1, h2);
    ok &= v10_ok;

    // V10-Dark-On-Bright: Dark Regular glass on #F2F3F0 bright backdrop has no dead-black contour (>= 120/255) and bright top rim.
    n = 0;
    push_inst(inst, &n, 20.0, 20.0, 120.0, 80.0, 24.0, 6.0, 1.0, 0.0,
              32.0/255.0, 32.0/255.0, 32.0/255.0, 103.0/255.0,
              0.6, 14.0, 0.0, 1.0, -72.0, 20.0, 0.0, 0.0);
    if (!render_rgba(inst, n, 242.0/255.0, 243.0/255.0, 240.0/255.0, 2.0, 320, 240, rgba)) return 0;
    size_t k_db_side = ((size_t)120 * 320 + 280) * 4;
    int db_out_min = rgba[k_db_side] < rgba[k_db_side + 1] ? rgba[k_db_side] : rgba[k_db_side + 1];
    if (rgba[k_db_side + 2] < db_out_min) db_out_min = rgba[k_db_side + 2];
    double db_l_mid = luma_f(rgba, 320, 160, 120);
    double db_l_top = luma_f(rgba, 320, 160, 40);
    int v10_dob_ok = (db_out_min >= 120) && (db_l_top > db_l_mid + 20.0);
    printf("  [%s] V10-Dark-On-Bright (#F2F3F0 @2x): out_min=%d (>=120) top=%.1f mid=%.1f\n",
           v10_dob_ok ? "PASS" : "FAIL", db_out_min, db_l_top, db_l_mid);
    ok &= v10_dob_ok;
  }

  // V11: 3D Slim Bevel Wall & Curved-Cap AA Gate (V11-AA, V11-Wall, V11-Top)
  {
    auto luma_f = [](const uint8_t *buf, int stride, int x, int y) -> double {
      size_t i = ((size_t)y * stride + (size_t)x) * 4;
      return 0.2126 * buf[i] + 0.7152 * buf[i + 1] + 0.0722 * buf[i + 2];
    };
    auto arc_d2 = [&](const uint8_t *buf, int stride, int x0, int x1, int y0, int y1) -> double {
      double mins[128];
      int nm = 0;
      for (int py = y0; py <= y1 && nm < 128; py++) {
        double rm = 1e9;
        for (int px = x0; px <= x1; px++) {
          double l = luma_f(buf, stride, px, py);
          if (l < rm) rm = l;
        }
        mins[nm++] = rm;
      }
      double max_d2 = 0.0;
      for (int k = 1; k < nm - 1; k++) {
        double d2 = fabs(mins[k - 1] - 2.0 * mins[k] + mins[k + 1]);
        if (d2 > max_d2) max_d2 = d2;
      }
      return max_d2;
    };
    int v11_ok = 1;
    for (int dark = 1; dark >= 0; dark--) {
      double bg_r = dark ? 28.0/255.0 : 1.0, bg_g = dark ? 28.0/255.0 : 1.0, bg_b = dark ? 30.0/255.0 : 1.0;
      double tr_r = dark ? 48.0/255.0 : 52.0/255.0, tr_g = dark ? 209.0/255.0 : 199.0/255.0, tr_b = dark ? 88.0/255.0 : 89.0/255.0;
      int n = 0;
      push_inst(inst, &n, 18.5, 18.0, 63.0, 28.0, 14.0, 0.0, 0.0, 0.0, tr_r, tr_g, tr_b, 1.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0);
      push_inst(inst, &n, 31.58, 12.8, 59.2, 38.4, 19.2, 6.0, 1.0, -32.0, 1.0, 1.0, 1.0, 0.0, 1.0, 9.0, 0.0, 1.0, -1.0, 9.0, 0.0, 0.0);
      if (!render_rgba(inst, n, bg_r, bg_g, bg_b, 3.0, 360, 195, rgba)) return 0;
      double d2_l3 = arc_d2(rgba, 360, 89, 109, 66, 125);
      double d2_r3 = arc_d2(rgba, 360, 259, 281, 66, 125);
      double lim3 = dark ? 10.0 : 12.0;
      int r_deep_x = 272;
      double r_deep_l = 1e9;
      for (int sx = 266; sx <= 274; sx++) {
        double l = luma_f(rgba, 360, sx, 96);
        if (l < r_deep_l) { r_deep_l = l; r_deep_x = sx; }
      }
      size_t ird = ((size_t)96 * 360 + (size_t)r_deep_x) * 4;
      int r_gr = (int)rgba[ird + 1] - (int)rgba[ird];
      double lin1 = luma_f(rgba, 360, r_deep_x - 1, 96);
      double lin2 = luma_f(rgba, 360, r_deep_x - 2, 96);
      double lin3 = luma_f(rgba, 360, r_deep_x - 3, 96);
      double lin4 = luma_f(rgba, 360, r_deep_x - 4, 96);
      int wall_ok = dark
        ? (r_deep_l <= 14.0 && r_gr <= 12 && lin1 >= r_deep_l && lin2 >= lin1 && lin3 >= lin2)
        : (r_deep_l >= 170.0 && r_deep_l <= 205.0 && lin1 >= r_deep_l && lin2 >= lin1 && lin3 >= lin2 && lin4 >= lin3 && lin4 >= 230.0);
      int horn_ok = 1;
      double prev_horn = 0.0;
      const int dxs[8] = { 6, 8, 10, 12, 14, 16, 18, 20 };
      for (int di = 0; di < 8; di++) {
        double dx = dxs[di];
        int pc = (int)((31.58 + dx) * 3.0 + 0.5);
        double rem = (19.2 - dx > 0.0) ? (19.2 - dx) : 0.0;
        double dyc = sqrt(19.2 * 19.2 - rem * rem);
        int y0 = (int)((32.0 - dyc + 1.0) * 3.0 + 0.5);
        int best = 0, cur = 0;
        for (int py = y0; py < 96; py++) {
          size_t ih = ((size_t)py * 360 + (size_t)pc) * 4;
          if ((int)rgba[ih + 1] - (int)rgba[ih] < 26) { cur++; if (cur > best) best = cur; } else cur = 0;
        }
        double moat = best / 3.0;
        if (dxs[di] == 6 || dxs[di] == 8) { if (moat != 0.0) horn_ok = 0; }
        else if (dxs[di] == 10) { if (moat < 1.5 || moat > 4.5) horn_ok = 0; }
        else { if (moat < prev_horn - 0.35 || moat > prev_horn + 3.5) horn_ok = 0; if (dxs[di] == 20 && moat < 7.0) horn_ok = 0; }
        prev_horn = moat;
      }
      int center_ok = 1;
      if (dark) {
        float inst_g[INST_SIZE];
        int ng = 0;
        push_inst(inst_g, &ng, 31.58, 12.8, 59.2, 38.4, 19.2, 6.0, 1.0, -32.0, 1.0, 1.0, 1.0, 0.0, 1.0, 9.0, 0.0, 1.0, -1.0, 9.0, 0.0, 0.0);
        if (!render_rgba(inst_g, ng, 48.0/255.0, 209.0/255.0, 88.0/255.0, 3.0, 360, 195, rgba)) return 0;
        size_t ic = (96 * 360 + 184) * 4;
        center_ok = (abs((int)rgba[ic] - 57) <= 2 && abs((int)rgba[ic+1] - 218) <= 2 && abs((int)rgba[ic+2] - 97) <= 2);
        printf("  [%s] V11 Switch ON solid green center: got=(%d,%d,%d) expected=(57,218,97)+/-2\n",
               center_ok ? "PASS" : "FAIL", rgba[ic], rgba[ic+1], rgba[ic+2]);
        if (!render_rgba(inst, n, bg_r, bg_g, bg_b, 3.0, 360, 195, rgba)) return 0;
      }
      int emerald_ok = 0;
      for (int lx = 93; lx <= 99; lx++) {
        size_t ilx = ((size_t)96 * 360 + (size_t)lx) * 4;
        int lr = rgba[ilx], lg = rgba[ilx + 1];
        if (lg - lr >= 90 && lg >= 125 && lg <= 165) emerald_ok = 1;
      }
      if (!render_rgba(inst, n, bg_r, bg_g, bg_b, 2.0, 240, 130, rgba)) return 0;
      double d2_l2 = arc_d2(rgba, 240, 58, 74, 44, 83);
      double d2_r2 = arc_d2(rgba, 240, 170, 188, 44, 83);
      double lim2 = dark ? 12.0 : 14.0;
      int sub_ok = (d2_l3 <= lim3 && d2_r3 <= lim3 && d2_l2 <= lim2 && d2_r2 <= lim2 && wall_ok && emerald_ok && horn_ok && center_ok);
      printf("  [%s] V11-AA/Wall/Horn (%s): 3x=(%.2f,%.2f) 2x=(%.2f,%.2f) rDeep=%.1f emerald=%d horn=%d\n",
             sub_ok ? "PASS" : "FAIL", dark ? "dark" : "light", d2_l3, d2_r3, d2_l2, d2_r2, r_deep_l, emerald_ok, horn_ok);
      v11_ok &= sub_ok;

      const double offs[2] = { 5.00, 5.20 };
      for (int oi = 0; oi < 2; oi++) {
        double off = offs[oi], th = 38.4 - 2.0 * off;
        n = 0;
        push_inst(inst, &n, 18.5, 21.0 + off, 63.0, th, th * 0.5, 0.0, 0.0, 0.0, tr_r, tr_g, tr_b, 1.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0);
        push_inst(inst, &n, 31.4, 21.0, 59.2, 38.4, 19.2, 6.0, 1.0, -32.0, 1.0, 1.0, 1.0, 0.0, 1.0, 9.0, 0.0, 1.0, -1.0, 9.0, 0.0, 0.0);
        if (!render_rgba(inst, n, bg_r, bg_g, bg_b, 3.0, 360, 210, rgba)) return 0;
        size_t p0 = (63 * 360 + 183) * 4, p1 = (64 * 360 + 183) * 4, p2 = (65 * 360 + 183) * 4;
        int gr0 = (int)rgba[p0 + 1] - (int)rgba[p0], gr1 = (int)rgba[p1 + 1] - (int)rgba[p1], gr2 = (int)rgba[p2 + 1] - (int)rgba[p2];
        double l0 = luma_f(rgba, 360, 183, 63), l2 = luma_f(rgba, 360, 183, 65);
        int top3_ok = dark
          ? (gr0 < 15 && l0 <= 35.0 && gr1 >= 100 && gr2 < 15 && l2 >= 75.0)
          : (gr0 < 15 && l0 >= 180.0 && l0 <= 215.0 && gr1 >= 95 && gr2 < 15 && l2 >= 245.0);
        if (!render_rgba(inst, n, bg_r, bg_g, bg_b, 2.0, 240, 140, rgba)) return 0;
        size_t q1 = (43 * 240 + 122) * 4, q2 = (44 * 240 + 122) * 4;
        int g21 = (int)rgba[q1 + 1] - (int)rgba[q1], g22 = (int)rgba[q2 + 1] - (int)rgba[q2];
        int top2_ok = (g21 >= 70 && g22 < 15);
        printf("  [%s] V11-Top (%s %.2fpt): 3x=(%+d/%+.0f, %+d, %+d/%+.0f) 2x=(%+d, %+d)\n",
               (top3_ok && top2_ok) ? "PASS" : "FAIL", dark ? "dark" : "light", off, gr0, l0, gr1, gr2, l2, g21, g22);
        v11_ok &= (top3_ok && top2_ok);
      }
    }
    // V11-Frost-Continuity: Switch ON continuous frost sweep (0.0 -> 0.0001 -> 0.00011 -> 0.01 -> 0.05 -> 0.10 -> 0.13 -> 0.30)
    {
      static uint8_t fb0[360 * 195 * 4], fb00011[360 * 195 * 4], fb10[360 * 195 * 4], fb127[360 * 195 * 4], fb128[360 * 195 * 4], fb13[360 * 195 * 4], fb30[360 * 195 * 4];
      auto draw_frost = [&](double f, uint8_t *dst) -> int {
        int active = f > 0.0001;
        double a_frac = active ? 0.94 * f : 0.0;
        double blur_slot = (a_frac <= 0.12) ? -32.0 : fmax(0.01, 14.0 * ((a_frac - 0.12) / 0.88) * 0.5);
        double refr = active ? 9.0 * (1.0 - 0.55 * f) : 9.0;
        double trgb = active ? 1.0 + (240.0 / 255.0 - 1.0) * (0.5 * f) : 1.0;
        double ta = floor(a_frac * 255.0 + 0.5) / 255.0;
        int nf = 0;
        push_inst(inst, &nf, 18.5, 18.0, 63.0, 28.0, 14.0, 0.0, 0.0, 0.0, 48.0/255.0, 209.0/255.0, 88.0/255.0, 1.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0);
        push_inst(inst, &nf, 31.58, 12.8, 59.2, 38.4, 19.2, 6.0, 1.0, blur_slot, trgb, trgb, trgb, ta, 1.0, 9.0, 0.0, 1.0, -1.0, refr, 0.0, 0.0);
        return render_rgba(inst, nf, 28.0/255.0, 28.0/255.0, 30.0/255.0, 3.0, 360, 195, dst);
      };
      auto roi_diff = [](const uint8_t *a, const uint8_t *b) -> int {
        int md = 0;
        for (int py = 38; py <= 154; py++) {
          for (int px = 95; px <= 272; px++) {
            size_t k = ((size_t)py * 360 + (size_t)px) * 4;
            for (int c = 0; c < 3; c++) {
              int d = abs((int)a[k + c] - (int)b[k + c]);
              if (d > md) md = d;
            }
          }
        }
        return md;
      };
      auto mean_l = [&](const uint8_t *buf, int x0, int x1, int y0, int y1) -> double {
        double s = 0.0;
        int cnt = 0;
        for (int py = y0; py <= y1; py++)
          for (int px = x0; px <= x1; px++) { s += luma_f(buf, 360, px, py); cnt++; }
        return s / (double)cnt;
      };
      if (!draw_frost(0.0, fb0)) return 0;
      if (!draw_frost(0.0001, rgba)) return 0;
      if (!draw_frost(0.00011, fb00011)) return 0;
      if (!draw_frost(0.01, rgba)) return 0;
      if (!draw_frost(0.05, rgba)) return 0;
      if (!draw_frost(0.10, fb10)) return 0;
      if (!draw_frost(0.127, fb127)) return 0;
      if (!draw_frost(0.128, fb128)) return 0;
      if (!draw_frost(0.13, fb13)) return 0;
      if (!draw_frost(0.30, fb30)) return 0;
      int d_eps = roi_diff(fb0, fb00011);
      int d_blur = roi_diff(fb127, fb128);
      int d_cross = roi_diff(fb10, fb13);
      double ml10 = mean_l(fb10, 95, 272, 38, 154), ml13 = mean_l(fb13, 95, 272, 38, 154);
      double ml0_roi = mean_l(fb0, 95, 272, 38, 154), ml30_roi = mean_l(fb30, 95, 272, 38, 154);
      int frost_ok = (d_eps <= 2) && (d_blur <= 8) && (d_cross <= 90) && (fabs(ml13 - ml10) < 15.0) && (ml30_roi > ml0_roi + 15.0);
      printf("  [%s] V11-Frost continuity: d_eps(0->0.00011)=%d (<=2) d_blur(0.127->0.128)=%d (<=8) d_cross(0.10->0.13)=%d (<=90, dMeanL=%.1f) fog30=%.1f>%.1f+15\n",
             frost_ok ? "PASS" : "FAIL", d_eps, d_blur, d_cross, fabs(ml13 - ml10), ml30_roi, ml0_roi);
      v11_ok &= frost_ok;
    }
    ok &= v11_ok;

    // V12-Unified-Overlay-And-Hole: v9/v11d unified overlay (0x80 light/dark, 0xFF uniformity, monotonicity)
    // and kind == 6 liquid glass over kind == 9 native-view hole translucent premultiplied alpha.
    {
      static uint8_t pbuf[320 * 240 * 4];
      int np = 0;
      // 1. Light 0x80 unified panel over sky blue (211, 232, 253): preserves blue tint & bright rim
      push_inst(inst, &np, 20.0, 20.0, 120.0, 80.0, 24.0, 6.0, 1.0, 14.0,
                253.0/255.0, 252.0/255.0, 253.0/255.0, 128.0/255.0,
                0.6, 20.0, 0.0, 1.0, -1.0, 16.0, 0.0, 0.0);
      if (!render_rgba(inst, np, 211.0/255.0, 232.0/255.0, 253.0/255.0, 2.0, 320, 240, pbuf)) return 0;
      size_t kc = (88 * 320 + 160) * 4;
      int center_chroma = (int)pbuf[kc + 2] - (int)pbuf[kc];
      double top_l = luma_f(pbuf, 320, 160, 40);
      double center_l = luma_f(pbuf, 320, 160, 88);
      int bf_ok = (center_chroma >= 12) && ((top_l - center_l) >= 4.0);

      // 2. Opaque 0xFF uniformity: |top - center| <= 3
      np = 0;
      push_inst(inst, &np, 20.0, 20.0, 120.0, 80.0, 24.0, 6.0, 1.0, 14.0,
                253.0/255.0, 252.0/255.0, 253.0/255.0, 1.0,
                0.6, 20.0, 0.0, 1.0, -1.0, 16.0, 0.0, 0.0);
      if (!render_rgba(inst, np, 211.0/255.0, 232.0/255.0, 253.0/255.0, 2.0, 320, 240, pbuf)) return 0;
      double top_ff = luma_f(pbuf, 320, 160, 40);
      double center_ff = luma_f(pbuf, 320, 160, 88);
      int ff_ok = (fabs(top_ff - center_ff) <= 3.0);

      // 3. Light monotonicity over gray 0.60 vs 0.72
      np = 0;
      push_inst(inst, &np, 20.0, 20.0, 120.0, 80.0, 24.0, 6.0, 1.0, 14.0,
                253.0/255.0, 252.0/255.0, 253.0/255.0, 128.0/255.0,
                0.6, 20.0, 0.0, 1.0, -1.0, 16.0, 0.0, 0.0);
      if (!render_rgba(inst, np, 0.60, 0.60, 0.60, 2.0, 320, 240, pbuf)) return 0;
      double l_g60 = luma_f(pbuf, 320, 160, 88);
      if (!render_rgba(inst, np, 0.72, 0.72, 0.72, 2.0, 320, 240, pbuf)) return 0;
      double l_g72 = luma_f(pbuf, 320, 160, 88);
      int mono_ok = (l_g72 >= l_g60 + 2.0);

      // 4. Kind == 6 Light liquid_panel_glass (0xFDFCFD80) over kind == 9 native-view hole:
      // translucent premultiplied output (rgb <= a, a in 132..156)
      np = 0;
      push_inst(inst, &np, 0.0, 0.0, 160.0, 120.0, 0.0, 9.0, 0.0, 0.0,
                0.0, 0.0, 0.0, 1.0, 0.0, 0.0, 0.0, 0.0, 8388608.0 + 7.0, 0.0, 0.0, 0.0);
      push_inst(inst, &np, 20.0, 20.0, 120.0, 80.0, 24.0, 6.0, 1.0, 14.0,
                253.0/255.0, 252.0/255.0, 253.0/255.0, 128.0/255.0,
                0.6, 20.0, 0.0, 1.0, -390.0, 16.0, 0.0, 0.0);
      if (!render_rgba(inst, np, 0.0, 0.0, 0.0, 2.0, 320, 240, pbuf)) return 0;
      size_t kh = (120 * 320 + 160) * 4;
      int lr = pbuf[kh], lg = pbuf[kh + 1], lb = pbuf[kh + 2], la = pbuf[kh + 3];
      int hole_light_ok = (la >= 132 && la <= 156 && lr <= la && lg <= la && lb <= la);

      // 5. Kind == 6 Dark liquid_panel_glass (0x20202080) over kind == 9 hole:
      // translucent premultiplied (a in 180..205, over-white <= 105)
      np = 0;
      push_inst(inst, &np, 0.0, 0.0, 160.0, 120.0, 0.0, 9.0, 0.0, 0.0,
                0.0, 0.0, 0.0, 1.0, 0.0, 0.0, 0.0, 0.0, 8388608.0 + 7.0, 0.0, 0.0, 0.0);
      push_inst(inst, &np, 20.0, 20.0, 120.0, 80.0, 24.0, 6.0, 1.0, 14.0,
                32.0/255.0, 32.0/255.0, 32.0/255.0, 128.0/255.0,
                0.6, 20.0, 0.0, 1.0, -391.0, 16.0, 0.0, 0.0);
      if (!render_rgba(inst, np, 0.0, 0.0, 0.0, 2.0, 320, 240, pbuf)) return 0;
      int dr = pbuf[kh], dg = pbuf[kh + 1], db = pbuf[kh + 2], da = pbuf[kh + 3];
      int over_w = dr + (255 * (255 - da) + 127) / 255;
      int hole_dark_ok = (da >= 180 && da <= 205 && dr <= da && dg <= da && db <= da && over_w <= 105);

      // 5b. Progressive kind == 5 (a bar's scroll edge) over kind == 9 hole: its veil alone, never a black band
      np = 0;
      push_inst(inst, &np, 0.0, 0.0, 160.0, 120.0, 0.0, 9.0, 0.0, 0.0,
                0.0, 0.0, 0.0, 1.0, 0.0, 0.0, 0.0, 0.0, 8388608.0 + 7.0, 0.0, 0.0, 0.0);
      push_inst(inst, &np, 0.0, 0.0, 160.0, 60.0, 0.0, 5.0, 1.0, 16.0,
                1.0, 1.0, 1.0, 0.5, 0.0, 0.0, 0.0, 1.0, -393.0, 0.0, -1.0, 0.0);
      inst[INST_SIZE + 54] = 60.0f;
      inst[INST_SIZE + 55] = 60.0f;
      if (!render_rgba(inst, np, 1.0, 1.0, 1.0, 2.0, 320, 240, pbuf)) return 0;
      const uint8_t *pt = pbuf + (size_t)(1 * 320 + 160) * 4, *pf = pbuf + (size_t)(117 * 320 + 160) * 4;
      int hole_prog_ok = pt[3] >= 120 && pt[3] <= 136 && pt[0] + 2 >= pt[3] && pt[0] <= pt[3] && pf[3] <= 8;
      printf("  [%s] progressive frost over a view's hole: top=(%d,a=%d) foot a=%d\n", hole_prog_ok ? "PASS" : "FAIL",
             pt[0], pt[3], pf[3]);

      // 6. Opaque canvas (no kind == 9 hole): stays fully opaque (a == 255)
      np = 0;
      push_inst(inst, &np, 0.0, 0.0, 160.0, 120.0, 0.0, 0.0, 0.0, 0.0,
                0.0, 0.0, 0.0, 1.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0);
      push_inst(inst, &np, 20.0, 20.0, 120.0, 80.0, 24.0, 6.0, 1.0, 14.0,
                253.0/255.0, 252.0/255.0, 253.0/255.0, 128.0/255.0,
                0.6, 20.0, 0.0, 1.0, -392.0, 16.0, 0.0, 0.0);
      if (!render_rgba(inst, np, 0.0, 0.0, 0.0, 2.0, 320, 240, pbuf)) return 0;
      int hole_opaque_ok = (pbuf[kh + 3] == 255);

      // 7. Regular controls (chroma=0.06 vs 0.0) under contrast=true (0x85) and frost=0.5 (0xAB): bit-for-bit 0-diff
      static uint8_t pbuf2[320 * 240 * 4];
      auto ctrl_max_diff = [&](double tr, double tg, double tb, double ta, double br, double bg, double bb) -> int {
        int nc = 0;
        push_inst(inst, &nc, 20.0, 20.0, 120.0, 80.0, 24.0, 6.0, 1.0, 1.2, tr, tg, tb, ta, 0.6, 14.0, 0.0, 1.0, -1.0, 20.0, 0.06, 0.0);
        if (!render_rgba(inst, nc, br, bg, bb, 2.0, 320, 240, pbuf)) return 999;
        nc = 0;
        push_inst(inst, &nc, 20.0, 20.0, 120.0, 80.0, 24.0, 6.0, 1.0, 1.2, tr, tg, tb, ta, 0.6, 14.0, 0.0, 1.0, -1.0, 20.0, 0.0, 0.0);
        if (!render_rgba(inst, nc, br, bg, bb, 2.0, 320, 240, pbuf2)) return 999;
        int md = 0;
        for (int py = 40; py <= 200; py++) {
          for (int px = 40; px <= 280; px++) {
            size_t k = ((size_t)py * 320 + (size_t)px) * 4;
            for (int c = 0; c < 4; c++) {
              int d = abs((int)pbuf[k + c] - (int)pbuf2[k + c]);
              if (d > md) md = d;
            }
          }
        }
        return md;
      };
      int d_l85 = ctrl_max_diff(253.0/255.0, 252.0/255.0, 253.0/255.0, 133.0/255.0, 211.0/255.0, 232.0/255.0, 253.0/255.0);
      int d_lab = ctrl_max_diff(253.0/255.0, 252.0/255.0, 253.0/255.0, 171.0/255.0, 211.0/255.0, 232.0/255.0, 253.0/255.0);
      int d_dab = ctrl_max_diff(32.0/255.0, 32.0/255.0, 32.0/255.0, 171.0/255.0, 60.0/255.0, 120.0/255.0, 210.0/255.0);
      int ctrl_ok = (d_l85 == 0 && d_lab == 0 && d_dab == 0);

      int v12_ok = bf_ok && ff_ok && mono_ok && hole_light_ok && hole_dark_ok && hole_prog_ok && hole_opaque_ok && ctrl_ok;
      printf("  [%s] V12-Overlay-And-Hole: 0x80 B-R=%d dRim=%.1f mono=%.1f->%.1f 0xFF |dL|=%.2f; holeL=(%d,%d,%d,a=%d) holeD=(%d,%d,%d,a=%d,ow=%d) opqA=%d ctrlDiff=(%d,%d,%d)\n",
             v12_ok ? "PASS" : "FAIL", center_chroma, top_l - center_l, l_g60, l_g72, fabs(top_ff - center_ff),
             lr, lg, lb, la, dr, dg, db, da, over_w, (int)pbuf[kh + 3], d_l85, d_lab, d_dab);
      ok &= v12_ok;
    }

    // V12-Hole-Corner-Cover: a native view's hole (kind 9) on an opaque white ground, at a fractional place at 3x, its
    // corners antialiased (alpha strictly between 0 and 255 where the curve crosses a pixel, not a 1-bit step), cut by
    // the very curve a box of its radius draws (mb_sd_box: smooth, or circular where the radius is negative), every
    // pixel erased by as much as a black box of that rect and radius covers it (blend_hole: destination-out).
    {
      static uint8_t hbuf[600 * 480 * 4], bbuf[600 * 480 * 4];
      int hc_ok = 1;
      for (int circ = 0; circ < 2; circ++) {
        double rad = circ ? -24.0 : 24.0;
        int np = 0;
        push_inst(inst, &np, 30.3, 20.6, 130.0, 110.0, rad, 9.0, 0.0, 0.0,
                  0.0, 0.0, 0.0, 1.0, 0.0, 0.0, 0.0, 0.0, 8388608.0 + 7.0, 0.0, 0.0, 0.0);
        if (!render_rgba(inst, np, 1.0, 1.0, 1.0, 3.0, 600, 480, hbuf)) return 0;
        np = 0;
        push_inst(inst, &np, 30.3, 20.6, 130.0, 110.0, rad, 0.0, 0.0, 0.0,
                  0.0, 0.0, 0.0, 1.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0);
        if (!render_rgba(inst, np, 1.0, 1.0, 1.0, 3.0, 600, 480, bbuf)) return 0;
        const uint8_t *mid = hbuf + ((size_t)225 * 600 + 285) * 4, *ground = hbuf + ((size_t)15 * 600 + 15) * 4;
        int ends_ok = mid[0] == 0 && mid[1] == 0 && mid[2] == 0 && mid[3] == 0 &&
                      ground[0] == 255 && ground[1] == 255 && ground[2] == 255 && ground[3] == 255;
        int partial = 0, worst = 0;
        for (int y = 0; y < 480; y++) {
          for (int x = 0; x < 600; x++) {
            const uint8_t *a = hbuf + ((size_t)y * 600 + x) * 4, *b = bbuf + ((size_t)y * 600 + x) * 4;
            // (the box: black over white, its cover 255 less the white left; the hole: the alpha left, premultiplied)
            int dd = abs((int)a[3] - (int)b[0]), dc = abs((int)a[0] - (int)a[3]);
            if (dd > worst) worst = dd;
            if (dc > worst) worst = dc;
            // (the top left corner's square, its straight edges' own pixels at 90.9 and 61.8 left out)
            if (x >= 94 && x < 181 && y >= 65 && y < 152 && a[3] > 0 && a[3] < 255) partial++;
          }
        }
        int one_ok = ends_ok && partial >= 40 && worst <= 2;
        printf("  [%s] V12-Hole-Corner-Cover (%s): %d partly erased pixels in its corner, at most %d/255 off a box's "
               "cover, middle a=%d, ground a=%d\n",
               one_ok ? "PASS" : "FAIL", circ ? "circular" : "smooth", partial, worst, (int)mid[3], (int)ground[3]);
        hc_ok &= one_ok;
      }
      ok &= hc_ok;
    }

    // V12-Through-Hole-Adaptive-Ink: Stateless render_rgba (ad_mode = -1) verifies unslotted same-polarity fallback
    // (light glass + dark ink over hole, stage, and 70% scrim) plus Dark Regular glass soft edge over kind == 9 hole.
    {
      static uint8_t tbuf[400 * 330 * 2 * 2 * 4];
      const int TW = 400, TH = 330, TPW = TW * 2, TPH = TH * 2;
      int nt = 0;
      push_inst(inst, &nt, 0.0, 0.0, TW, TH, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 1.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0);
      push_inst(inst, &nt, 0.0, 0.0, 200.0, TH, 0.0, 9.0, 0.0, 0.0, 0.0, 0.0, 0.0, 1.0, 0.0, 0.0, 0.0, 0.0, 8388608.0 + 7.0, 0.0, 0.0, 0.0);
      auto capsule = [&](double x, double y, double w, double h, double tid) {
        push_inst(inst, &nt, x, y, w, h, h * 0.5, 6.0, -1.0, 2.0, 253.0/255.0, 252.0/255.0, 253.0/255.0, 103.0/255.0,
                  0.0, 14.0, -1.0, 1.0, tid, 0.0, 0.0, 0.0);
      };
      auto icon = [&](double x, double y, double cx, double cy, double hr, double g) {
        push_inst(inst, &nt, x, y, 24.0, 20.0, 6.0, 10.0, 0.0, 0.0, g, g, g + 3.0/255.0, 1.0, 0.1, 0.5, 0.9, 0.5, 0.0, cx, cy, hr);
      };
      auto bar = [&](double x, double y, double cx, double cy, double hr) {
        push_inst(inst, &nt, x, y, 60.0, 16.0, 8.0, 0.0, 0.0, 0.0, 24.0/255.0, 24.0/255.0, 27.0/255.0, 1.0, 0.0, 0.0, 0.0, 0.0, 0.0, cx, cy, -hr);
      };
      // A: over the raw hole; B: over the opaque black stage; C: over a 70% black scrim on the hole
      capsule(20.0, 36.0, 160.0, 48.0, -400.0); icon(44.0, 50.0, 100.0, 60.0, 48.0, 24.0/255.0); bar(104.0, 52.0, 100.0, 60.0, 48.0);
      capsule(220.0, 36.0, 160.0, 48.0, -401.0); icon(244.0, 50.0, 300.0, 60.0, 48.0, 24.0/255.0); bar(304.0, 52.0, 300.0, 60.0, 48.0);
      push_inst(inst, &nt, 10.0, 140.0, 180.0, 70.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.70, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0);
      capsule(20.0, 150.0, 160.0, 50.0, -402.0); icon(44.0, 165.0, 100.0, 175.0, 50.0, 26.0/255.0); bar(104.0, 167.0, 100.0, 175.0, 50.0);
      // D: dark Regular glass over the raw hole
      push_inst(inst, &nt, 30.0, 236.0, 140.0, 72.0, 24.0, 6.0, 1.0, 2.1, 32.0/255.0, 32.0/255.0, 32.0/255.0, 103.0/255.0,
                0.6, 14.0, 0.0, 1.0, -403.0, 18.0, 0.06, 0.0);
      if (!render_rgba(inst, nt, 0.0, 0.0, 0.0, 2.0, TPW, TPH, tbuf)) return 0;
      auto at = [&](int x, int y) -> const uint8_t * { return tbuf + ((size_t)(y * 2) * (size_t)TPW + (size_t)(x * 2)) * 4u; };
      auto lum = [](const uint8_t *p) -> double { return (0.2126 * p[0] + 0.7152 * p[1] + 0.0722 * p[2]) / 255.0; };
      const uint8_t *a_gl = at(84, 60), *b_gl = at(284, 60);
      double a_tx = lum(at(56, 60)), a_br = lum(at(134, 60)), b_gl_l = lum(b_gl), b_tx = lum(at(256, 60)), b_br = lum(at(334, 60));
      double c_tx = lum(at(56, 175)), c_br = lum(at(134, 175));
      // D's outer edge over a white video frame: the darkest green of (canvas + white x (1 - a)) along its left side
      int d_min = 999;
      for (int y = 236 * 2; y < 308 * 2; y++)
        for (int x = 26 * 2; x < 32 * 2; x++) {
          const uint8_t *p = tbuf + ((size_t)y * (size_t)TPW + (size_t)x) * 4u;
          int ow = p[1] + (255 * (255 - p[3]) + 127) / 255;
          if (ow < d_min) d_min = ow;
        }
      int th_ok = (a_gl[3] >= 100 && a_gl[3] <= 170 && a_gl[0] >= a_gl[3] - 12) && (a_tx < 0.25 && a_br < 0.25) &&
                  (b_gl[3] == 255 && b_gl_l > 0.50) && (b_tx < 0.25 && b_br < 0.25) && (c_tx < 0.25 && c_br < 0.25) &&
                  (d_min >= 90);
      printf("  [%s] V12-Through-Hole-Adaptive-Ink (unslotted fallback): hole=(gl=%d/%d tx=%.3f br=%.3f) stage=(gl=%.3f a=%d tx=%.3f br=%.3f) scrim70=(tx=%.3f br=%.3f) darkRegEdgeOverWhite=%d (>=90)\n",
             th_ok ? "PASS" : "FAIL", a_gl[0], a_gl[3], a_tx, a_br, b_gl_l, b_gl[3], b_tx, b_br, c_tx, c_br, d_min);
      ok &= th_ok;
    }
  }

  return ok;
}

// V-text-gamma + V-text-gamma-tuned: the glyph-atlas upload (mb_atlas_upload) and text gamma checks.
// Returns 1 pass, 0 fail, -1 when a render itself failed (run_warp_smoke then stops, as before).
static int run_text_gamma_atlas_tests(void) {
  int ok = 1;
  // V-text-gamma: without Windows text tuning (the default), kind == 1 polarity-aware gamma under 125% DPI (1.0x) vs
  // exact linear blend at 1.25x and 1.5x, and kind == 7 linear.
  {
    uint8_t patch[4 * 4 * 4];
    const uint8_t col_cov[4] = {0, 128, 128, 255};
    for (int y = 0; y < 4; y++) {
      for (int x = 0; x < 4; x++) {
        uint8_t c = col_cov[x];
        uint8_t *p = patch + (y * 4 + x) * 4;
        p[0] = p[1] = p[2] = p[3] = c;
      }
    }
    mb_atlas_upload(16, 16, 4, 4, patch);

    const int GW = 64, GH = 64;
    uint8_t grgba[GW * GH * 4];
    float g_inst[INST_SIZE * 2];
    int tg_ok = 1;

    // 1.0x dark ink on white: cov=0 -> 255, cov=128/255 -> ~173 (lighter than linear 127), cov=255 -> 0
    {
      int n = 0;
      push_inst(g_inst, &n, 12.0, 12.0, 4.0, 4.0, 0.0, 1.0, 0.0, 0.0,
                0.0, 0.0, 0.0, 1.0, 16.0, 16.0, 4.0, 4.0, 0.0, 0.0, 0.0, 0.0);
      if (!render_rgba(g_inst, n, 1.0, 1.0, 1.0, 1.0, GW, GH, grgba)) return -1;
      int p0 = grgba[(13 * GW + 12) * 4 + 0];
      int pm = grgba[(13 * GW + 13) * 4 + 0];
      int p1 = grgba[(13 * GW + 15) * 4 + 0];
      int ok1 = (p0 >= 254) && (pm >= 165 && pm <= 182) && (p1 <= 1);
      printf("  [%s] V-text-gamma 1.0x dark-on-light: p0=%d pm=%d(want ~173) p1=%d\n",
             ok1 ? "PASS" : "FAIL", p0, pm, p1);
      tg_ok &= ok1;
    }

    // 1.0x light ink on black: cov=0 -> 0, cov=128/255 -> ~174 (brighter than linear 128), cov=255 -> 255
    {
      int n = 0;
      push_inst(g_inst, &n, 12.0, 12.0, 4.0, 4.0, 0.0, 1.0, 0.0, 0.0,
                1.0, 1.0, 1.0, 1.0, 16.0, 16.0, 4.0, 4.0, 0.0, 0.0, 0.0, 0.0);
      if (!render_rgba(g_inst, n, 0.0, 0.0, 0.0, 1.0, GW, GH, grgba)) return -1;
      int p0 = grgba[(13 * GW + 12) * 4 + 0];
      int pm = grgba[(13 * GW + 13) * 4 + 0];
      int p1 = grgba[(13 * GW + 15) * 4 + 0];
      int ok2 = (p0 <= 1) && (pm >= 165 && pm <= 182) && (p1 >= 254);
      printf("  [%s] V-text-gamma 1.0x light-on-dark: p0=%d pm=%d(want ~174) p1=%d\n",
             ok2 ? "PASS" : "FAIL", p0, pm, p1);
      tg_ok &= ok2;
    }

    // 1.25x & 1.5x: exact linear blend untouched (128/255 -> ~127 dark-on-light, ~128 light-on-dark)
    const double hi_scales[2] = {1.25, 1.5};
    for (int si = 0; si < 2; si++) {
      double sc = hi_scales[si];
      int px0 = (int)(12.0 * sc + 0.5);
      int py0 = (int)(12.0 * sc + 0.5);
      int n = 0;
      push_inst(g_inst, &n, 12.0, 12.0, 4.0 / sc, 4.0 / sc, 0.0, 1.0, 0.0, 0.0,
                0.0, 0.0, 0.0, 1.0, 16.0, 16.0, 4.0, 4.0, 0.0, 0.0, 0.0, 0.0);
      if (!render_rgba(g_inst, n, 1.0, 1.0, 1.0, sc, GW, GH, grgba)) return -1;
      int d_pm = grgba[((py0 + 1) * GW + (px0 + 1)) * 4 + 0];
      n = 0;
      push_inst(g_inst, &n, 12.0, 12.0, 4.0 / sc, 4.0 / sc, 0.0, 1.0, 0.0, 0.0,
                1.0, 1.0, 1.0, 1.0, 16.0, 16.0, 4.0, 4.0, 0.0, 0.0, 0.0, 0.0);
      if (!render_rgba(g_inst, n, 0.0, 0.0, 0.0, sc, GW, GH, grgba)) return -1;
      int l_pm = grgba[((py0 + 1) * GW + (px0 + 1)) * 4 + 0];
      int okh = (d_pm >= 124 && d_pm <= 130) && (l_pm >= 125 && l_pm <= 131);
      printf("  [%s] V-text-gamma %.2fx linear untouched: dark_pm=%d(want 127) light_pm=%d(want 128)\n",
             okh ? "PASS" : "FAIL", sc, d_pm, l_pm);
      tg_ok &= okh;
    }

    // kind 7 (glass text) without text tuning: the linear blend at 1.0x too (128/255 -> ~127 / ~128)
    {
      int n = 0;
      push_inst(g_inst, &n, 12.0, 12.0, 4.0, 4.0, 0.0, 7.0, 0.0, 0.0,
                0.0, 0.0, 0.0, 1.0, 16.0, 16.0, 4.0, 4.0, 0.0, 0.0, 0.0, 0.0);
      if (!render_rgba(g_inst, n, 1.0, 1.0, 1.0, 1.0, GW, GH, grgba)) return -1;
      int d_pm = grgba[(13 * GW + 13) * 4 + 0];
      n = 0;
      push_inst(g_inst, &n, 12.0, 12.0, 4.0, 4.0, 0.0, 7.0, 0.0, 0.0,
                1.0, 1.0, 1.0, 1.0, 16.0, 16.0, 4.0, 4.0, 0.0, 0.0, 0.0, 0.0);
      if (!render_rgba(g_inst, n, 0.0, 0.0, 0.0, 1.0, GW, GH, grgba)) return -1;
      int l_pm = grgba[(13 * GW + 13) * 4 + 0];
      int ok7 = (d_pm >= 124 && d_pm <= 130) && (l_pm >= 125 && l_pm <= 131);
      printf("  [%s] V-text-gamma kind 7 1.00x linear untouched: dark_pm=%d(want 127) light_pm=%d(want 128)\n",
             ok7 ? "PASS" : "FAIL", d_pm, l_pm);
      tg_ok &= ok7;
    }
    ok &= tg_ok;
  }

  // V-text-gamma-tuned: with Windows text tuning on (mb_render_set_win_text_tuning), kind == 1 and kind == 7 (glass
  // text) polarity-aware gamma at every scale: g = 1 + 0.45 * clamp(2 - scale, 0, 1), a dark ink's half cover lighter
  // and a light ink's brighter than the linear blend by the same, nothing at 2x; cover 0 and 1 exactly the ground and
  // the ink at every scale. Off again after.
  {
    mb_render_set_win_text_tuning(1);
    uint8_t patch[4 * 4 * 4];
    const uint8_t col_cov[4] = {0, 128, 128, 255};
    for (int y = 0; y < 4; y++) {
      for (int x = 0; x < 4; x++) {
        uint8_t c = col_cov[x];
        uint8_t *p = patch + (y * 4 + x) * 4;
        p[0] = p[1] = p[2] = p[3] = c;
      }
    }
    mb_atlas_upload(16, 16, 4, 4, patch);

    const int GW = 64, GH = 64;
    uint8_t grgba[GW * GH * 4];
    float g_inst[INST_SIZE * 2];
    int tg_ok = 1;
    const double scales[5] = {1.0, 1.25, 1.5, 1.75, 2.0};
    const int kinds[2] = {1, 7};
    int prev_dark[2] = {-1, -1}, prev_light[2] = {-1, -1};
    for (int ki = 0; ki < 2; ki++) {
      for (int si = 0; si < 5; si++) {
        double sc = scales[si];
        double g = 1.0 + 0.45 * (2.0 - sc > 1.0 ? 1.0 : 2.0 - sc);
        double c = 128.0 / 255.0;
        int want_dark = (int)floor(255.0 * pow(1.0 - c, 1.0 / g) + 0.5);
        int want_light = (int)floor(255.0 * pow(c, 1.0 / g) + 0.5);
        int px0 = (int)floor(12.0 * sc + 0.5), py0 = (int)floor(12.0 * sc + 0.5);
        // (dark ink on white, then light ink on black)
        int got[2][3];
        for (int pol = 0; pol < 2; pol++) {
          double ink = pol ? 1.0 : 0.0, ground = pol ? 0.0 : 1.0;
          int n = 0;
          push_inst(g_inst, &n, px0 / sc, py0 / sc, 4.0 / sc, 4.0 / sc, 0.0, (double)kinds[ki], 0.0, 0.0,
                    ink, ink, ink, 1.0, 16.0, 16.0, 4.0, 4.0, 0.0, 0.0, 0.0, 0.0);
          if (!render_rgba(g_inst, n, ground, ground, ground, sc, GW, GH, grgba)) return -1;
          got[pol][0] = grgba[((py0 + 1) * GW + px0) * 4 + 0];
          got[pol][1] = grgba[((py0 + 1) * GW + px0 + 1) * 4 + 0];
          got[pol][2] = grgba[((py0 + 1) * GW + px0 + 3) * 4 + 0];
        }
        int ends = got[0][0] == 255 && got[0][2] == 0 && got[1][0] == 0 && got[1][2] == 255;
        int mids = abs(got[0][1] - want_dark) <= 2 && abs(got[1][1] - want_light) <= 2;
        // (the correction falls as the scale rises: on white a dark ink's half cover darker each step, on black a light
        // ink's dimmer)
        int mono = (prev_dark[ki] < 0 || got[0][1] <= prev_dark[ki]) && (prev_light[ki] < 0 || got[1][1] <= prev_light[ki]);
        prev_dark[ki] = got[0][1];
        prev_light[ki] = got[1][1];
        int okv = ends && mids && mono;
        printf("  [%s] V-text-gamma-tuned kind %d %.2fx (g %.3f): dark-on-light %d/%d(want %d)/%d light-on-dark %d/%d(want %d)/%d\n",
               okv ? "PASS" : "FAIL", kinds[ki], sc, g, got[0][0], got[0][1], want_dark, got[0][2], got[1][0],
               got[1][1], want_light, got[1][2]);
        tg_ok &= okv;
      }
    }
    mb_render_set_win_text_tuning(0);
    ok &= tg_ok;
  }
  return ok;
}

  // V18-GlassOverlayDamage: partial-frame vs cold-start whole-frame pixel parity on D3D11 WARP
  // across warm hit, cold cache, eviction-pressure mixed miss+hit, and shared frosted glass with
  // middle kind-4 picture, kind-8 lens, kind-14/15 blur layer, capture-only backdrop stream, and kind-9 hole.
  // Run once on pass=2 with the tightest atlas (1024) to exercise baked shaders + max atlas_flush pressure within +3s.
static int run_v18_glass_overlay_damage(void) {
  int v18_ok = 1;
  const double W = 320.0, H = 230.0, SC = 2.0;
  const int PW = 640, PH = 460;
  const int NBYTES = PW * PH * 4;
  LARGE_INTEGER freq = {}, t0 = {}, t1 = {};
  QueryPerformanceFrequency(&freq);
  QueryPerformanceCounter(&t0);

  uint8_t *part_px = (uint8_t *)malloc((size_t)NBYTES);
  uint8_t *cold_px = (uint8_t *)malloc((size_t)NBYTES);
  if (!part_px || !cold_px || !invar_win_offscreen_resize(W, H, SC)) {
    v18_ok = 0;
  } else {
    auto add_sc = [&](float *buf, int *n, double x, double y, double w, double h, int kind,
                      double r, double g, double b, double tid) -> float * {
      float *o = buf + (size_t)(*n) * INST_SIZE;
      memset(o, 0, sizeof(float) * INST_SIZE);
      o[0] = (float)x; o[1] = (float)y; o[2] = (float)w; o[3] = (float)h;
      o[5] = (float)kind;
      o[8] = (float)r; o[9] = (float)g; o[10] = (float)b; o[11] = 1.0f;
      o[18] = (float)W; o[19] = (float)H;
      o[20] = (float)tid;
      (*n)++;
      return o;
    };
    // Right semicircle, with both round caps on the vertical diameter.
    {
      float buf[INST_SIZE];
      int count = 0;
      float *arc = add_sc(buf, &count, 0, 0, 64, 64, 10, 1, 1, 1, 0);
      arc[4] = 2.0f; arc[6] = 2.0f;
      arc[12] = arc[14] = 1.0f;
      arc[36] = arc[37] = 32.0f; arc[38] = 20.0f;
      invar_win_reset_canvas_kept();
      mb_host_render_dirty(0, 0, -1, -1);
      mb_render_present(buf, count, 0, 0, 0);
      int arc_ok = invar_win_offscreen_read_rgba(part_px, NBYTES) &&
                   part_px[4 * (64 * PW + 104)] == 255 &&
                   part_px[4 * (64 * PW + 24)] == 0 &&
                   part_px[4 * (24 * PW + 62)] == 255 &&
                   part_px[4 * (64 * PW + 64)] == 0;
      printf("  [%s] analytic semicircle and caps\n", arc_ok ? "PASS" : "FAIL");
      v18_ok &= arc_ok;
    }
    // A native view seen in part (slot 11: a fade on its way): its hole takes out as much of what is under it as the
    // view is opaque, half of it at 0.5; each step drawn again in the hole's part alone the bytes of a cold whole frame.
    {
      int fades_ok = 1;
      for (int i = 0; i < 5; i++) {
        const float al = 1.0f - 0.25f * (float)i;
        float buf[3 * INST_SIZE];
        int count = 0;
        add_sc(buf, &count, 0, 0, W, H, 0, 1, 1, 1, 0);
        float *hole = add_sc(buf, &count, 30, 20, 130, 110, 9, 1, 1, 1, (double)(MB_VIEW_TEX + 3));
        hole[4] = hole[36] = hole[37] = hole[38] = hole[39] = 24.0f;
        hole[11] = al;
        add_sc(buf, &count, 40, 100, 20, 10, 0, 0.2, 0.4, 0.8, 0);
        if (i) {
          mb_host_render_dirty(30, 20, 130, 110);
        } else {
          invar_win_reset_canvas_kept();
          mb_host_render_dirty(0, 0, -1, -1);
        }
        mb_render_present(buf, count, 1, 1, 1);
        int ok = invar_win_offscreen_read_rgba(part_px, NBYTES);
        invar_win_reset_canvas_kept();
        mb_host_render_dirty(0, 0, -1, -1);
        mb_render_present(buf, count, 1, 1, 1);
        ok = ok && invar_win_offscreen_read_rgba(cold_px, NBYTES);
        const uint8_t *mid = part_px + 4 * (140 * PW + 190), *out = part_px + 4 * (10 * PW + 10);
        const int left = (int)(255.0f * (1.0f - al) + 0.5f);
        ok = ok && abs((int)mid[0] - left) <= 1 && abs((int)mid[1] - left) <= 1 && abs((int)mid[2] - left) <= 1 &&
             out[0] == 255 && out[1] == 255 && out[2] == 255 && memcmp(part_px, cold_px, (size_t)NBYTES) == 0;
        printf("  [%s] V18-HoleFades at %.2f: %d,%d,%d left of white under it (expected %d)\n", ok ? "PASS" : "FAIL",
               al, mid[0], mid[1], mid[2], left);
        fades_ok &= ok;
      }
      v18_ok &= fades_ok;
    }
    auto build_page = [&](float *buf, int *n) {
      add_sc(buf, n, 0, 0, W, H, 0, 0.96, 0.96, 0.96, 0);
      for (int i = 0; i < 24; i++) {
        double yy = 8.0 + i * 34.0;
        if (yy > H + 40.0 || yy < -40.0) continue;
        int me = (i % 3 == 0);
        double bw = 90.0 + (i * 41) % (int)(W * 0.5);
        float *d = add_sc(buf, n, me ? W - bw - 10.0 : 10.0, yy, bw, 26.0, 0,
                          me ? 0.1 : 0.85, me ? 0.45 : 0.85, me ? 0.95 : 0.9, 0);
        d[4] = d[36] = d[37] = d[38] = d[39] = 12.0f;
      }
    };

    // 1-3: Warm hit, cold cache, and eviction-pressure mixed miss+hit
    float sc[48 * INST_SIZE];
    int sn = 0;
    build_page(sc, &sn);
    float *band = add_sc(sc, &sn, 0, 158, W, 60, 5, 0.9, 0.9, 0.95, -31);
    band[4] = band[36] = band[37] = band[38] = band[39] = 10.0f;
    band[6] = 1.0f; band[7] = 5.0f; band[11] = 0.35f; band[15] = 1.0f;
    band[22] = -1.0f; band[52] = 158.0f; band[53] = 60.0f;
    float *cap = add_sc(sc, &sn, 55, 145, 190, 40, 6, 1.0, 1.0, 1.0, -32);
    cap[4] = cap[36] = cap[37] = cap[38] = cap[39] = 20.0f;
    cap[6] = 1.0f; cap[7] = 3.0f; cap[11] = 0.404f; cap[14] = -1.0f; cap[15] = 1.0f; cap[21] = 4.0f;
    float *cursor = add_sc(sc, &sn, 90, 154, 2, 18, 0, 0.06, 0.18, 0.92, 0);

    for (int mode = 0; mode < 3; mode++) {
      invar_win_glass_forget();
      invar_win_reset_canvas_kept();
      mb_host_render_dirty(0, 0, -1, -1);
      mb_render_present(sc, sn, 0.96, 0.96, 0.96);
      if (mode == 1) invar_win_glass_forget();
      if (mode == 2) invar_win_glass_force_mixed_pressure(-31, -32);

      cursor[8] = 1.0f - cursor[8];
      int b0 = invar_win_glass_blurs();
      mb_host_render_dirty(88, 152, 6, 22);
      mb_render_present(sc, sn, 0.96, 0.96, 0.96);
      int blurred = invar_win_glass_blurs() - b0;
      int sc_w = 0, sc_h = 0;
      int np = invar_win_last_part_rect(&sc_w, &sc_h);
      int r1 = invar_win_offscreen_read_rgba(part_px, NBYTES);

      invar_win_glass_forget();
      invar_win_reset_canvas_kept();
      mb_host_render_dirty(0, 0, -1, -1);
      mb_render_present(sc, sn, 0.96, 0.96, 0.96);
      int r2 = invar_win_offscreen_read_rgba(cold_px, NBYTES);

      int diff_px = 0;
      if (r1 && r2) {
        for (int p = 0; p < PW * PH; p++) {
          if (memcmp(part_px + 4 * p, cold_px + 4 * p, 4) != 0) diff_px++;
        }
      }
      int m_ok = r1 && r2 && np == 1 && blurred == (mode == 0 ? 0 : mode == 1 ? 2 : 1) &&
                 (mode == 0 ? (sc_w == 14 && sc_h == 46) : sc_w == PW) && diff_px == 0;
      printf("  [%s] V18-GlassOverlay-%s: np=%d scissor=%dx%d blurs=%d diff=%d/%d\n",
             m_ok ? "PASS" : "FAIL", mode == 0 ? "hit" : mode == 1 ? "cold" : "mixed",
             np, sc_w, sc_h, blurred, diff_px, PW * PH);
      v18_ok &= m_ok;
    }

    // 4: Shared frosted glass (-1) with middle picture (kind 4), lens (kind 8), blur layer (kind 14/15),
    //    ready capture-only backdrop stream (kind 4, MB_STREAM_TEX+1), and kind-9 hole (MB_STREAM_TEX+1).
    ID3D11Device *dev_ptr = (ID3D11Device *)mb_render_device();
    ID3D11Texture2D *pic_tex = NULL;
    ID3D11ShaderResourceView *pic_srv = NULL;
    if (dev_ptr) {
      static const uint8_t pic_data[16] = {
        40, 180, 90, 255,  220, 110, 40, 255,
        220, 110, 40, 255, 40, 180, 90, 255,
      };
      D3D11_TEXTURE2D_DESC td = {};
      td.Width = 2; td.Height = 2; td.MipLevels = 1; td.ArraySize = 1;
      td.Format = DXGI_FORMAT_R8G8B8A8_UNORM; td.SampleDesc.Count = 1;
      td.Usage = D3D11_USAGE_IMMUTABLE; td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
      D3D11_SUBRESOURCE_DATA init = { pic_data, 8, 0 };
      if (SUCCEEDED(dev_ptr->CreateTexture2D(&td, &init, &pic_tex)) && pic_tex) {
        D3D11_SHADER_RESOURCE_VIEW_DESC sd = {};
        sd.Format = td.Format; sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        sd.Texture2D.MipLevels = 1;
        dev_ptr->CreateShaderResourceView(pic_tex, &sd, &pic_srv);
      }
    }
    if (!pic_srv) {
      v18_ok = 0;
    } else {
      g_test_pic_srv = pic_srv;
      g_test_stream_srv = pic_srv;
      // case 0: kind 4 pic, 1: kind 8 lens, 2: kind 14/15 layer, 3: kind 4 backdrop stream, 4: kind 9 hole stream
      const char *names[5] = { "pic", "lens", "layer", "backdrop-stream", "hole-stream" };
      for (int ci = 0; ci < 5; ci++) {
        g_test_stream_backdrop = (ci >= 3) ? 1 : 0;
        float sh[48 * INST_SIZE];
        int n = 0;
        build_page(sh, &n);
        float *g1 = add_sc(sh, &n, 55, 145, 190, 40, 5, 0.9, 0.9, 0.95, -1);
        g1[4] = g1[36] = g1[37] = g1[38] = g1[39] = 10.0f;
        g1[6] = 1.0f; g1[7] = 3.0f; g1[11] = 0.35f; g1[15] = 1.0f;
        if (ci == 0) {
          float *m = add_sc(sh, &n, 50, 50, 2, 2, 4, 1, 1, 1, 1);
          m[12] = 0.0f; m[13] = 0.0f; m[14] = 1.0f; m[15] = 1.0f;
        } else if (ci == 1) {
          float *m = add_sc(sh, &n, 50, 50, 2, 2, 8, 1, 1, 1, 0);
          m[12] = 1.0f;
          add_sc(sh, &n, 50, 50, 2, 2, 0, 1, 1, 1, 0);
        } else if (ci == 2) {
          float *m = add_sc(sh, &n, 50, 50, 2, 2, 14, 1, 1, 1, 0);
          m[6] = 1.0f;
          add_sc(sh, &n, 50, 50, 2, 2, 15, 1, 1, 1, 0);
        } else if (ci == 3) {
          float *m = add_sc(sh, &n, 90, 155, 80, 20, 4, 1, 1, 1, (double)(4194304 + 1));
          m[12] = 0.0f; m[13] = 0.0f; m[14] = 1.0f; m[15] = 1.0f;
        } else {
          add_sc(sh, &n, 50, 50, 2, 2, 9, 0, 0, 0, (double)(4194304 + 1));
        }
        float *cur = add_sc(sh, &n, 90, 154, 2, 18, 0, 0.1, 0.2, 0.4, 0);
        float *g2 = add_sc(sh, &n, 90, 155, 80, 20, 5, 0.9, 0.9, 0.95, -1);
        g2[4] = g2[36] = g2[37] = g2[38] = g2[39] = 10.0f;
        g2[6] = 1.0f; g2[7] = 3.0f; g2[11] = 0.35f; g2[15] = 1.0f;

        invar_win_glass_forget();
        invar_win_reset_canvas_kept();
        int b0 = invar_win_glass_blurs();
        mb_host_render_dirty(0, 0, -1, -1);
        mb_render_present(sh, n, 0.96, 0.96, 0.96);
        int warm_blurs = invar_win_glass_blurs() - b0;

        cur[8] = 0.95f;
        int b1 = invar_win_glass_blurs();
        mb_host_render_dirty(88, 152, 6, 22);
        mb_render_present(sh, n, 0.96, 0.96, 0.96);
        int part_blurs = invar_win_glass_blurs() - b1;
        int sc_w = 0, sc_h = 0;
        int np = invar_win_last_part_rect(&sc_w, &sc_h);
        int r1 = invar_win_offscreen_read_rgba(part_px, NBYTES);

        invar_win_glass_forget();
        invar_win_reset_canvas_kept();
        mb_host_render_dirty(0, 0, -1, -1);
        mb_render_present(sh, n, 0.96, 0.96, 0.96);
        int r2 = invar_win_offscreen_read_rgba(cold_px, NBYTES);

        int diff_px = 0;
        if (r1 && r2) {
          for (int p = 0; p < PW * PH; p++) {
            if (memcmp(part_px + 4 * p, cold_px + 4 * p, 4) != 0) diff_px++;
          }
        }
        int resets = (ci == 1 || ci == 2 || ci == 3);
        int c_ok = r1 && r2 && np == 1 && warm_blurs == (resets ? 2 : 1) &&
                   part_blurs == (resets ? 1 : 0) &&
                   (resets ? (sc_w == 210 && sc_h == 90) : (sc_w == 14 && sc_h == 46)) &&
                   diff_px == 0;
        printf("  [%s] V18-SharedGlass-%s: warm=%d part=%d scissor=%dx%d diff=%d/%d\n",
               c_ok ? "PASS" : "FAIL", names[ci], warm_blurs, part_blurs, sc_w, sc_h, diff_px, PW * PH);
        v18_ok &= c_ok;
      }
      g_test_stream_backdrop = 0;
      g_test_stream_srv = NULL;
      g_test_pic_srv = NULL;
      pic_srv->Release();
    }
    if (pic_tex) pic_tex->Release();
    invar_win_offscreen_resize(160.0, 120.0, 2.0);
  }
  free(part_px);
  free(cold_px);
  QueryPerformanceCounter(&t1);
  double ms = freq.QuadPart > 0 ? (double)(t1.QuadPart - t0.QuadPart) * 1000.0 / (double)freq.QuadPart : 0.0;
  printf("  [%s] V18-GlassOverlayDamage total: %.1f ms\n", v18_ok ? "PASS" : "FAIL", ms);
  return v18_ok;
}

static int run_warp_smoke(int pass) {
  float inst[16 * INST_SIZE];
  int ok = 1;
  int r = 0, g = 0, b = 0;

  // Center of glass rect (20, 20, 120, 80) at 2x scale is (80pt, 60pt) = (160px, 120px)
  const double gx = 20.0, gy = 20.0, gw = 120.0, gh = 80.0, gr = 20.0;
  const int cx = 160, cy = 120;

  // Vector 1: Dark Regular (#20202067) over #000000 -> (34, 34, 34)
  {
    int n = 0;
    push_inst(inst, &n, gx, gy, gw, gh, gr, 6.0, 1.0, 1.2,
              32.0/255.0, 32.0/255.0, 32.0/255.0, 103.0/255.0,
              0.6, 14.0, 0.0, 1.0,
              -1.0, 20.0, 0.06, 0.0);
    if (!render_and_sample(inst, n, 0.0, 0.0, 0.0, cx, cy, &r, &g, &b)) return 0;
    ok &= check_rgb("V1 dark regular on #000000", r, g, b, 34, 34, 34, 3);
  }

  // Vector 2: Dark Regular (#20202067) over #1B1C1F -> (58, 59, 62)
  {
    int n = 0;
    push_inst(inst, &n, gx, gy, gw, gh, gr, 6.0, 1.0, 1.2,
              32.0/255.0, 32.0/255.0, 32.0/255.0, 103.0/255.0,
              0.6, 14.0, 0.0, 1.0,
              -1.0, 20.0, 0.06, 0.0);
    if (!render_and_sample(inst, n, 27.0/255.0, 28.0/255.0, 31.0/255.0, cx, cy, &r, &g, &b)) return 0;
    ok &= check_rgb("V2 dark regular on #1B1C1F", r, g, b, 58, 59, 62, 3);
  }

  // Vector 3: Dark Adaptive Regular (c2.z = -1.0) over #FFFFFF -> same-polarity densified dark glass (~90, never flipped to 174)
  {
    int n = 0;
    push_inst(inst, &n, gx, gy, gw, gh, gr, 6.0, 1.0, 1.2,
              32.0/255.0, 32.0/255.0, 32.0/255.0, 103.0/255.0,
              0.6, 14.0, -1.0, 1.0,
              -1.0, 20.0, 0.06, 0.0);
    if (!render_and_sample(inst, n, 1.0, 1.0, 1.0, cx, cy, &r, &g, &b)) return 0;
    ok &= check_rgb("V3 dark adaptive regular on #FFFFFF", r, g, b, 90, 90, 90, 6);
  }

  // Vector 4: Light Regular (#FDFCFD67) over #0088FF -> (89, 206, 255), HSV S >= 0.62
  {
    int n = 0;
    push_inst(inst, &n, gx, gy, gw, gh, gr, 6.0, 1.0, 1.2,
              253.0/255.0, 252.0/255.0, 253.0/255.0, 103.0/255.0,
              0.6, 14.0, 0.0, 1.0,
              -1.0, 20.0, 0.06, 0.0);
    if (!render_and_sample(inst, n, 0.0, 136.0/255.0, 1.0, cx, cy, &r, &g, &b)) return 0;
    ok &= check_rgb("V4 light regular on #0088FF", r, g, b, 89, 206, 255, 4);
    double mx = (double)(r > g ? (r > b ? r : b) : (g > b ? g : b));
    double mn = (double)(r < g ? (r < b ? r : b) : (g < b ? g : b));
    double sat = mx > 0.0 ? (mx - mn) / mx : 0.0;
    printf("  [%s] V4 HSV saturation=%.3f (>= 0.62)\n", sat >= 0.62 ? "PASS" : "FAIL", sat);
    ok &= (sat >= 0.62);
  }

  // Vector 5: Pure Clear (regMix=0, #FFFFFF00, blur=0, rim=0) over (0, 255, 64) -> (0, 255, 64)
  {
    int n = 0;
    push_inst(inst, &n, gx, gy, gw, gh, gr, 6.0, 1.0, 0.0,
              1.0, 1.0, 1.0, 0.0,
              0.0, 8.0, 0.0, 1.0,
              -1.0, 0.0, 0.0, 0.0);
    if (!render_and_sample(inst, n, 0.0, 1.0, 64.0/255.0, cx, cy, &r, &g, &b)) return 0;
    ok &= check_rgb("V5 pure clear on (0,255,64)", r, g, b, 0, 255, 64, 2);
  }

  // Vector 6: High-density Light (#FDFCFDD9, alpha=0xD9) over saturated blue (0, 0.4, 1.0) -> R >= 184
  {
    int n = 0;
    push_inst(inst, &n, gx, gy, gw, gh, gr, 6.0, 1.0, 2.0,
              253.0/255.0, 252.0/255.0, 253.0/255.0, 217.0/255.0,
              0.6, 14.0, 0.0, 1.0,
              -1.0, 20.0, 0.06, 0.0);
    if (!render_and_sample(inst, n, 0.0, 0.4, 1.0, cx, cy, &r, &g, &b)) return 0;
    printf("  [%s] V6 high-density light 0xD9 on (0,0.4,1): got=(%d,%d,%d) expected R>=184\n",
           r >= 184 ? "PASS" : "FAIL", r, g, b);
    ok &= (r >= 184);
  }

  // Vector 7: Opaque Light (#FDFCFDFF, alpha=0xFF) over saturated blue (0, 0.4, 1.0) -> (253, 252, 253) +/- 2
  {
    int n = 0;
    push_inst(inst, &n, gx, gy, gw, gh, gr, 6.0, 1.0, 2.0,
              253.0/255.0, 252.0/255.0, 253.0/255.0, 1.0,
              0.6, 14.0, 0.0, 1.0,
              -1.0, 20.0, 0.06, 0.0);
    if (!render_and_sample(inst, n, 0.0, 0.4, 1.0, cx, cy, &r, &g, &b)) return 0;
    ok &= check_rgb("V7 opaque light 0xFF on (0,0.4,1)", r, g, b, 253, 252, 253, 2);
  }

  // Extra pipeline coverage: rect (kind 0), shadow (kind 2), frosted (kind 5), progressive frosted, merged liquid (merge > 0)
  {
    int n = 0;
    push_inst(inst, &n, 4.0, 4.0, 30.0, 30.0, 0.0, 0.0, 0.0, 0.0,
              0.2, 0.4, 0.8, 1.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0);
    push_inst(inst, &n, 10.0, 10.0, 50.0, 40.0, 8.0, 2.0, 0.0, 6.0,
              0.0, 0.0, 0.0, 0.25, 1.0, 2.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0);
    push_inst(inst, &n, 10.0, 60.0, 60.0, 40.0, 10.0, 5.0, 1.2, 6.0,
              1.0, 1.0, 1.0, 0.35, 0.0, 0.0, 0.0, 1.0, -2.0, 0.0, 0.0, 0.0);
    push_inst(inst, &n, 80.0, 60.0, 60.0, 40.0, 10.0, 5.0, 1.25, 8.0,
              1.0, 1.0, 1.0, 0.50, 0.0, 0.0, 0.0, 1.0, -3.0, 0.0, -1.0, 0.0);
    push_inst(inst, &n, 80.0, 10.0, 36.0, 36.0, 18.0, 6.0, 1.0, 2.0,
              32.0/255.0, 32.0/255.0, 32.0/255.0, 103.0/255.0,
              0.6, 14.0, 0.0, 1.0, -4.0, 20.0, 0.06, 12.0);
    push_inst(inst, &n, 110.0, 10.0, 36.0, 36.0, 18.0, 6.0, 1.0, 2.0,
              32.0/255.0, 32.0/255.0, 32.0/255.0, 103.0/255.0,
              0.6, 14.0, 0.0, 1.0, -4.0, 20.0, 0.06, 12.0);
    if (!render_and_sample(inst, n, 0.1, 0.1, 0.12, 20, 20, &r, &g, &b)) return 0;
  }

  if (!run_v8_v9_2d_roi()) ok = 0;

  // Stateful adaptive test 3: Light adaptive opacity suppresses white-on-light flip on D3D11 WARP.
  // (a) Full dark backdrop with 0x67 flips dark, raising tint_a to 0.913 on the same slot snaps immediately
  //     to light glass + dark ink with settling == 0;
  // (b) Fresh full dark capsule at 65% frost (0.752) stays light frosted glass + dark ink.
  {
    const int W = 320, H = 240;
    static uint8_t pxbuf[320 * 240 * 4];
    float ad_inst[4 * INST_SIZE];
    auto build_ad = [&](double tint_a, double sat_sign) -> int {
      int n = 0;
      push_inst(ad_inst, &n, 0.0, 0.0, 160.0, 120.0, 0.0, 0.0, 0.0, 0.0,
                0.08, 0.08, 0.08, 1.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0);
      push_inst(ad_inst, &n, 16.0, 12.0, 128.0, 96.0, 16.0, 6.0, sat_sign, 1.0,
                253.0/255.0, 252.0/255.0, 253.0/255.0, tint_a,
                0.0, 4.0, -1.0, 1.0, -50.0, 0.0, 0.0, 0.0);
      push_inst(ad_inst, &n, 64.0, 52.0, 32.0, 16.0, 6.0, 10.0, 0.0, 0.0,
                0.14, 0.15, 0.17, 1.0,
                0.1, 0.5, 0.9, 0.5, 0.0, 80.0, 60.0, 48.0);
      return n;
    };
    auto present_and_read = [&](int n) -> int {
      mb_host_render_dirty(0.0, 0.0, 160.0, 120.0);
      mb_render_present(ad_inst, n, 0.08, 0.08, 0.08);
      memset(pxbuf, 0, sizeof pxbuf);
      g_test_buf_len = sizeof pxbuf;
      return mb_render_drawn_pixels(0, 0, W, H, pxbuf);
    };

    // Reset any stale adaptive slots with an empty whole-frame present
    mb_host_render_dirty(0.0, 0.0, -1.0, -1.0);
    mb_render_present(ad_inst, 0, 0.08, 0.08, 0.08);

    // 1. Clear-invert opt-in (a[6] = -1.0) 0x67 over full dark flips dark (ink bright > 180, glass dark < 90)
    int n0 = build_ad(103.0 / 255.0, -1.0);
    if (!present_and_read(n0)) return 0;
    size_t k_ink = (120 * W + 160) * 4;
    size_t k_gl = (64 * W + 64) * 4;
    int ink0 = pxbuf[k_ink], gl0 = pxbuf[k_gl];

    // 2. Raise tint_a to 0.913 on the same slot: snaps immediately to light glass (> 215) + dark ink (< 65), settling == 0
    int n1 = build_ad(0.913, -1.0);
    if (!present_and_read(n1)) return 0;
    int ink1 = pxbuf[k_ink], gl1 = pxbuf[k_gl];
    int settling1 = mb_render_adaptive_settling(0);

    // 3. Reset slots and draw fresh 0.752 capsule over full dark: stays light glass (> 180) + dark ink (< 65)
    mb_host_render_dirty(0.0, 0.0, -1.0, -1.0);
    mb_render_present(ad_inst, 0, 0.08, 0.08, 0.08);
    int n65 = build_ad(0.752, -1.0);
    if (!present_and_read(n65)) return 0;
    int ink65 = pxbuf[k_ink], gl65 = pxbuf[k_gl];

    // 4. Default same-polarity light adaptive (a[6] = +1.0) over full dark stays bright & densified (> 155) + dark ink (< 65)
    mb_host_render_dirty(0.0, 0.0, -1.0, -1.0);
    mb_render_present(ad_inst, 0, 0.08, 0.08, 0.08);
    int nsp = build_ad(103.0 / 255.0, 1.0);
    if (!present_and_read(nsp)) return 0;
    int ink_sp = pxbuf[k_ink], gl_sp = pxbuf[k_gl];

    int ad3_ok = (ink0 > 180 && gl0 < 90) &&
                 (ink1 < 65 && gl1 > 215 && settling1 == 0) &&
                 (ink65 < 65 && gl65 > 180) &&
                 (ink_sp < 65 && gl_sp > 155);
    printf("  [%s] V13 light adaptive opacity & same-polarity: inv0x67=(ink=%d,gl=%d) 0.913=(ink=%d,gl=%d,settling=%d) 0.752=(ink=%d,gl=%d) samePol=(ink=%d,gl=%d)\n",
           ad3_ok ? "PASS" : "FAIL", ink0, gl0, ink1, gl1, settling1, ink65, gl65, ink_sp, gl_sp);
    ok &= ad3_ok;

    // V13-B: Uniform capsule ink across mixed dark/bright backdrop (no local per-glyph inversion)
    // and opaque adaptive kind==0 fill opacity preservation (pad.w < 0, alpha >= 0.75).
    {
      mb_host_render_dirty(0.0, 0.0, -1.0, -1.0);
      mb_render_present(ad_inst, 0, 1.0, 1.0, 1.0);
      float mix_inst[8 * INST_SIZE];
      int nm = 0;
      push_inst(mix_inst, &nm, 0.0, 0.0, 72.0, 120.0, 0.0, 0.0, 0.0, 0.0,
                0.05, 0.05, 0.06, 1.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0);
      push_inst(mix_inst, &nm, 10.0, 38.0, 140.0, 44.0, 22.0, 6.0, 1.0, 1.0,
                253.0/255.0, 252.0/255.0, 253.0/255.0, 103.0/255.0,
                0.0, 4.0, -1.0, 1.0, -51.0, 0.0, 0.0, 0.0);
      push_inst(mix_inst, &nm, 24.0, 52.0, 32.0, 16.0, 6.0, 10.0, 0.0, 0.0,
                0.14, 0.15, 0.17, 1.0,
                0.1, 0.5, 0.9, 0.5, 0.0, 80.0, 60.0, 48.0);
      push_inst(mix_inst, &nm, 104.0, 52.0, 32.0, 16.0, 6.0, 10.0, 0.0, 0.0,
                0.14, 0.15, 0.17, 1.0,
                0.1, 0.5, 0.9, 0.5, 0.0, 80.0, 60.0, 48.0);
      mb_host_render_dirty(0.0, 0.0, 160.0, 120.0);
      mb_render_present(mix_inst, nm, 1.0, 1.0, 1.0);
      memset(pxbuf, 0, sizeof pxbuf);
      g_test_buf_len = sizeof pxbuf;
      if (!mb_render_drawn_pixels(0, 0, W, H, pxbuf)) return 0;
      int l_left = px_luma_of(pxbuf, W, 80, 120);
      int l_right = px_luma_of(pxbuf, W, 240, 120);
      int uniform_ok = (l_left < 80) && (l_right < 80) && (abs(l_left - l_right) < 25);

      // Opaque vs translucent adaptive kind==0 fills on clear-invert dark capsule (a[6] = -1.0)
      mb_host_render_dirty(0.0, 0.0, -1.0, -1.0);
      mb_render_present(ad_inst, 0, 0.05, 0.05, 0.06);
      nm = 0;
      push_inst(mix_inst, &nm, 0.0, 0.0, 160.0, 120.0, 0.0, 0.0, 0.0, 0.0,
                0.05, 0.05, 0.06, 1.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0);
      push_inst(mix_inst, &nm, 10.0, 38.0, 140.0, 44.0, 22.0, 6.0, -1.0, 1.0,
                253.0/255.0, 252.0/255.0, 253.0/255.0, 103.0/255.0,
                0.0, 4.0, -1.0, 1.0, -52.0, 0.0, 0.0, 0.0);
      push_inst(mix_inst, &nm, 26.0, 52.0, 36.0, 16.0, 4.0, 0.0, 0.0, 0.0,
                0.10, 0.10, 0.10, 1.0,
                0.0, 0.0, 0.0, 0.0, 0.0, 80.0, 60.0, -48.0);
      push_inst(mix_inst, &nm, 98.0, 52.0, 36.0, 16.0, 4.0, 0.0, 0.0, 0.0,
                0.10, 0.10, 0.10, 0.12,
                0.0, 0.0, 0.0, 0.0, 0.0, 80.0, 60.0, -48.0);
      mb_host_render_dirty(0.0, 0.0, 160.0, 120.0);
      mb_render_present(mix_inst, nm, 0.05, 0.05, 0.06);
      memset(pxbuf, 0, sizeof pxbuf);
      g_test_buf_len = sizeof pxbuf;
      if (!mb_render_drawn_pixels(0, 0, W, H, pxbuf)) return 0;
      int opq_l = px_luma_of(pxbuf, W, 88, 120);
      int trn_l = px_luma_of(pxbuf, W, 232, 120);
      int fill_ok = (opq_l >= 235) && (trn_l < 150);

      // Dark more_contrast (tint_a = 0.52 -> is_dark == 2) over white must densify (60..112)
      mb_host_render_dirty(0.0, 0.0, -1.0, -1.0);
      mb_render_present(ad_inst, 0, 1.0, 1.0, 1.0);
      nm = 0;
      push_inst(mix_inst, &nm, 0.0, 0.0, 160.0, 120.0, 0.0, 0.0, 0.0, 0.0,
                1.0, 1.0, 1.0, 1.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0);
      push_inst(mix_inst, &nm, 16.0, 12.0, 128.0, 96.0, 16.0, 6.0, 1.0, 1.0,
                32.0/255.0, 32.0/255.0, 32.0/255.0, 0.52,
                0.0, 4.0, -1.0, 1.0, -53.0, 0.0, 0.0, 0.0);
      mb_host_render_dirty(0.0, 0.0, 160.0, 120.0);
      mb_render_present(mix_inst, nm, 1.0, 1.0, 1.0);
      memset(pxbuf, 0, sizeof pxbuf);
      g_test_buf_len = sizeof pxbuf;
      if (!mb_render_drawn_pixels(0, 0, W, H, pxbuf)) return 0;
      int mc_r = pxbuf[(120 * W + 160) * 4];
      int mc_ok = (mc_r >= 60 && mc_r <= 112);

      int v13b_ok = uniform_ok && fill_ok && mc_ok;
      printf("  [%s] V13-B uniform capsule ink, opaque adaptive fill & dark more_contrast: mix=(%d,%d) opq=%d (>=235) trn=%d (<150) dark_mc=%d (60..112)\n",
             v13b_ok ? "PASS" : "FAIL", l_left, l_right, opq_l, trn_l, mc_r);
      ok &= v13b_ok;
    }

    // Clean up adaptive slots
    mb_host_render_dirty(0.0, 0.0, -1.0, -1.0);
    mb_render_present(ad_inst, 0, 0.08, 0.08, 0.08);
  }

  // V15-Dark-Glass-Adaptive-Ink: VS adaptive-ink dark-glass contrast boost, local bright-patch scan, and ad_cur_mask overlap
  {
    const int W = 320, H = 240;
    static uint8_t pxbuf[320 * 240 * 4];
    float d_inst[5 * INST_SIZE];
    auto run_dk = [&](int n, double bgr) -> int {
      mb_host_render_dirty(0.0, 0.0, -1.0, -1.0);
      mb_render_present(d_inst, 0, bgr, bgr, bgr);
      for (int k = 0; k < 4; k++) {
        mb_host_render_dirty(0.0, 0.0, 160.0, 120.0);
        mb_render_present(d_inst, n, bgr, bgr, bgr);
      }
      memset(pxbuf, 0, sizeof pxbuf);
      g_test_buf_len = sizeof pxbuf;
      if (!mb_render_drawn_pixels(0, 0, W, H, pxbuf)) return -1;
      return (int)pxbuf[(120 * W + 160) * 4];
    };
    // Case 1: white backdrop + dark adaptive glass (10,40,140,40) + 0.68 gray icon stroke -> lifted >= 235
    int n = 0;
    push_inst(d_inst, &n, 0.0, 0.0, 160.0, 120.0, 0.0, 0.0, 0.0, 0.0,
              1.0, 1.0, 1.0, 1.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0);
    push_inst(d_inst, &n, 10.0, 40.0, 140.0, 40.0, 20.0, 6.0, 1.0, 2.0,
              0.05, 0.05, 0.06, 0.32, 0.0, 4.0, -1.0, 1.0, -60.0, 4.0, 0.0, 0.0);
    push_inst(d_inst, &n, 72.0, 52.0, 16.0, 16.0, 4.0, 10.0, 0.0, 0.0,
              0.68, 0.68, 0.68, 1.0, 0.1, 0.5, 0.9, 0.5, 0.0, 80.0, 60.0, 40.0);
    int bright_dk = run_dk(n, 1.0);
    // Case 2: dark backdrop (0.01) + same dark adaptive glass -> stays ~173
    d_inst[0 * INST_SIZE + 8] = d_inst[0 * INST_SIZE + 9] = d_inst[0 * INST_SIZE + 10] = 0.01;
    d_inst[1 * INST_SIZE + 20] = -61.0;
    int dark_dk = run_dk(n, 0.01);
    // Case 3: white backdrop + light adaptive glass -> stays ~173
    d_inst[0 * INST_SIZE + 8] = d_inst[0 * INST_SIZE + 9] = d_inst[0 * INST_SIZE + 10] = 1.0;
    d_inst[1 * INST_SIZE + 8] = d_inst[1 * INST_SIZE + 9] = d_inst[1 * INST_SIZE + 10] = 1.0;
    d_inst[1 * INST_SIZE + 11] = 0.404;
    d_inst[1 * INST_SIZE + 20] = -62.0;
    int bright_lt = run_dk(n, 1.0);
    // Case 4: dark backdrop (0.01) + small 10x10 white patch at (75,55) under dark glass -> local scan lifts >= 235
    n = 0;
    push_inst(d_inst, &n, 0.0, 0.0, 160.0, 120.0, 0.0, 0.0, 0.0, 0.0,
              0.01, 0.01, 0.01, 1.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0);
    push_inst(d_inst, &n, 75.0, 55.0, 10.0, 10.0, 0.0, 0.0, 0.0, 0.0,
              1.0, 1.0, 1.0, 1.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0);
    push_inst(d_inst, &n, 10.0, 40.0, 140.0, 40.0, 20.0, 6.0, 1.0, 2.0,
              0.05, 0.05, 0.06, 0.32, 0.0, 4.0, -1.0, 1.0, -63.0, 4.0, 0.0, 0.0);
    push_inst(d_inst, &n, 72.0, 52.0, 16.0, 16.0, 4.0, 10.0, 0.0, 0.0,
              0.68, 0.68, 0.68, 1.0, 0.1, 0.5, 0.9, 0.5, 0.0, 80.0, 60.0, 40.0);
    int patch_dk = run_dk(n, 0.01);
    // Case 4b: off-grid 10x10 white patch at (40,55) -> AD_FS <=8pt sweep lifts >= 235
    d_inst[1 * INST_SIZE + 0] = 40.0;
    d_inst[2 * INST_SIZE + 20] = -66.0;
    int patch_off_dk = run_dk(n, 0.01);
    // Case 4c: wide dark capsule (310x48, hx=155 >= 150) at scale=1.0 with 10x10 white patch at worst horizontal phase
    // swept across 5 vertical scroll positions -> every position lifts >= 235 (zero flicker)
    int patch_wide_min = 255;
    mb_render_set_top_offset(2);
    mb_render_set_size(320, 240, 320.0, 240.0, 1.0);
    {
      const double scroll_ys[5] = {98.0, 106.0, 114.0, 122.0, 130.0};
      for (int si = 0; si < 5; si++) {
        int wn = 0;
        push_inst(d_inst, &wn, 0.0, 0.0, 320.0, 240.0, 0.0, 0.0, 0.0, 0.0,
                  0.01, 0.01, 0.01, 1.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0);
        push_inst(d_inst, &wn, 190.0, scroll_ys[si], 10.0, 10.0, 0.0, 0.0, 0.0, 0.0,
                  1.0, 1.0, 1.0, 1.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0);
        push_inst(d_inst, &wn, 5.0, 96.0, 310.0, 48.0, 24.0, 6.0, 1.0, 2.0,
                  0.05, 0.05, 0.06, 0.32, 0.0, 4.0, -1.0, 1.0, -67.0 - (double)si, 4.0, 0.0, 0.0);
        push_inst(d_inst, &wn, 152.0, 112.0, 16.0, 16.0, 4.0, 10.0, 0.0, 0.0,
                  0.68, 0.68, 0.68, 1.0, 0.1, 0.5, 0.9, 0.5, 0.0, 160.0, 120.0, 48.0);
        mb_host_render_dirty(0.0, 0.0, -1.0, -1.0);
        mb_render_present(d_inst, 0, 0.01, 0.01, 0.01);
        for (int k = 0; k < 2; k++) {
          mb_host_render_dirty(0.0, 0.0, 320.0, 240.0);
          mb_render_present(d_inst, wn, 0.01, 0.01, 0.01);
        }
        memset(pxbuf, 0, sizeof pxbuf);
        g_test_buf_len = sizeof pxbuf;
        int v = mb_render_drawn_pixels(0, 0, W, H, pxbuf) ? (int)pxbuf[(120 * W + 160) * 4] : -1;
        if (v < patch_wide_min) patch_wide_min = v;
      }
    }
    mb_render_set_top_offset(0);
    mb_render_set_size(320, 240, 160.0, 120.0, 2.0);
    // Case 5: overlapping same-center dark capsule (-64) then light capsule (-65) over white -> ad_cur_mask beats prefer_dark
    n = 0;
    push_inst(d_inst, &n, 0.0, 0.0, 160.0, 120.0, 0.0, 0.0, 0.0, 0.0,
              1.0, 1.0, 1.0, 1.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0);
    push_inst(d_inst, &n, 10.0, 40.0, 140.0, 40.0, 20.0, 6.0, 1.0, 2.0,
              0.05, 0.05, 0.06, 0.32, 0.0, 4.0, -1.0, 1.0, -64.0, 4.0, 0.0, 0.0);
    push_inst(d_inst, &n, 50.0, 40.0, 60.0, 40.0, 20.0, 6.0, 1.0, 2.0,
              1.0, 1.0, 1.0, 0.404, 0.0, 4.0, -1.0, 1.0, -65.0, 4.0, 0.0, 0.0);
    push_inst(d_inst, &n, 72.0, 52.0, 16.0, 16.0, 4.0, 10.0, 0.0, 0.0,
              0.68, 0.68, 0.68, 1.0, 0.1, 0.5, 0.9, 0.5, 0.0, 80.0, 60.0, 40.0);
    int overlap_lt = run_dk(n, 1.0);
    int v15_ok = (bright_dk >= 235) &&
                 (dark_dk >= 150 && dark_dk <= 195 && dark_dk < bright_dk - 40) &&
                 (bright_lt >= 150 && bright_lt <= 195) &&
                 (patch_dk >= 235) &&
                 (patch_off_dk >= 235) &&
                 (patch_wide_min >= 235) &&
                 (overlap_lt >= 150 && overlap_lt <= 195);
    printf("  [%s] V15-Dark-Glass-Adaptive-Ink: bright_dk=%d dark_dk=%d bright_lt=%d patch_dk=%d patch_off=%d patch_wide_min=%d overlap_lt=%d\n",
           v15_ok ? "PASS" : "FAIL", bright_dk, dark_dk, bright_lt, patch_dk, patch_off_dk, patch_wide_min, overlap_lt);
    ok &= v15_ok;
    mb_host_render_dirty(0.0, 0.0, -1.0, -1.0);
    mb_render_present(d_inst, 0, 0.08, 0.08, 0.08);
  }

  // V16-Surface-Layers: D3D11 WARP pixel regression for kind == 16 linear gradient (endpoints, midpoint, rounded clip,
  // fractional-edge grow=1.0 AA fringe) and kind == 2 inset shadow (c2.x < -0.5: sharp top highlight & soft inset shadow).
  {
    const int W = 320, H = 240;
    static uint8_t sbuf[320 * 240 * 4];
    float s_inst[2 * INST_SIZE];
    auto at_px = [&](int px, int py) -> const uint8_t * {
      return sbuf + ((size_t)py * (size_t)W + (size_t)px) * 4u;
    };

    // 1a. kind == 16 vertical red->blue gradient at y=20.30 (40.6px): row py=40 checks grow=1.0 AA fringe
    int ns = 0;
    push_inst(s_inst, &ns, 20.0, 20.30, 80.0, 40.0, 0.0, 16.0, 0.0, 0.0,
              1.0, 0.0, 0.0, 1.0, 0.0, 0.0, 1.0, 1.0, 0.0, 0.0, 1.0, 0.0);
    if (!render_rgba(s_inst, ns, 0.0, 0.0, 0.0, 2.0, W, H, sbuf)) return 0;
    int g_fringe = at_px(120, 40)[0];
    int g_top_r = at_px(120, 44)[0], g_top_b = at_px(120, 44)[2];
    int g_mid_r = at_px(120, 81)[0], g_mid_b = at_px(120, 81)[2];
    int g_bot_r = at_px(120, 118)[0], g_bot_b = at_px(120, 118)[2];

    // 1b. kind == 16 rounded rect (r=12): outer corner stays black
    ns = 0;
    push_inst(s_inst, &ns, 20.0, 20.0, 80.0, 40.0, 12.0, 16.0, 0.0, 0.0,
              1.0, 0.0, 0.0, 1.0, 0.0, 0.0, 1.0, 1.0, 0.0, 0.0, 1.0, 0.0);
    if (!render_rgba(s_inst, ns, 0.0, 0.0, 0.0, 2.0, W, H, sbuf)) return 0;
    int g_corner_out = at_px(42, 42)[0];

    // 2a. kind == 2 sharp inset top highlight (c2=(-1, 0, 1.0, 0), blur=0): top lit, side & mid 0
    ns = 0;
    push_inst(s_inst, &ns, 20.0, 20.0, 80.0, 40.0, 8.0, 2.0, 0.0, 0.0,
              1.0, 1.0, 1.0, 1.0, -1.0, 0.0, 1.0, 0.0, 0.0, 0.0, 0.0, 0.0);
    if (!render_rgba(s_inst, ns, 0.0, 0.0, 0.0, 2.0, W, H, sbuf)) return 0;
    int in_sharp_top = at_px(120, 40)[0];
    int in_sharp_side = at_px(40, 80)[0];
    int in_sharp_mid = at_px(120, 80)[0];

    // 2b. kind == 2 soft inset shadow (c2=(-1, 0, 4.0, 0), sigma=2.0): inside top shaded, outside 0
    ns = 0;
    push_inst(s_inst, &ns, 20.0, 20.0, 80.0, 40.0, 8.0, 2.0, 0.0, 2.0,
              1.0, 1.0, 1.0, 1.0, -1.0, 0.0, 4.0, 0.0, 0.0, 0.0, 0.0, 0.0);
    if (!render_rgba(s_inst, ns, 0.0, 0.0, 0.0, 2.0, W, H, sbuf)) return 0;
    int in_soft_top = at_px(120, 44)[0];
    int in_soft_out = at_px(120, 36)[0];

    int v16_ok = (g_fringe >= 85 && g_fringe <= 125) &&
                 (g_top_r >= 230 && g_top_b <= 25) &&
                 (g_mid_r >= 115 && g_mid_r <= 140 && g_mid_b >= 115 && g_mid_b <= 140) &&
                 (g_bot_b >= 230 && g_bot_r <= 25) &&
                 (g_corner_out == 0) &&
                 (in_sharp_top >= 230 && in_sharp_side <= 2 && in_sharp_mid == 0) &&
                 (in_soft_top >= 100 && in_soft_out == 0);
    printf("  [%s] V16-Surface-Layers: fringe=%d topR=%d mid=(%d,%d) botB=%d corner=%d sharp=(%d,%d,%d) soft=(%d,%d)\n",
           v16_ok ? "PASS" : "FAIL", g_fringe, g_top_r, g_mid_r, g_mid_b, g_bot_b, g_corner_out,
           in_sharp_top, in_sharp_side, in_sharp_mid, in_soft_top, in_soft_out);
    ok &= v16_ok;
  }

  // V16b-Ordered-Dither: D3D11 WARP pixel regression for ordered 8x8 Bayer dither / checkerboard (kind == 16, slot 6 > 0):
  // directional ramp (pure from / strictly binary transition / pure to), uniform 2pt checkerboard, 3x non-dyadic 2px
  // shift invariance (x = 0 -> 2/3 pt across 192x48 px), and mb_host_render_dirty partial repaint == cold full frame.
  {
    const int W = 320, H = 240;
    static uint8_t dbuf[320 * 240 * 4];
    static uint8_t dbuf_b[320 * 240 * 4];
    static uint8_t dpart[240 * 96 * 4];
    static uint8_t dcold[240 * 96 * 4];
    float d_sc[2 * INST_SIZE];
    auto px_close = [](const uint8_t *p, int r, int g, int b, int tol) -> bool {
      return abs((int)p[0] - r) <= tol && abs((int)p[1] - g) <= tol && abs((int)p[2] - b) <= tol;
    };

    // 1. Directional 90deg ramp: slot 6=1.0, slot 7=0.50, slot 20=0.0, pad.yz=(0.40, 0.0).
    // Box [20..100) x [20..60) pt at 2x -> [40..200) x [40..120) px; ramp spans [120..184) px.
    int ns = 0;
    push_inst(d_sc, &ns, 20.0, 20.0, 80.0, 40.0, 0.0, 16.0, 1.0, 0.50,
              30.0 / 255.0, 100.0 / 255.0, 240.0 / 255.0, 1.0,
              245.0 / 255.0, 230.0 / 255.0, 211.0 / 255.0, 1.0,
              0.0, 0.40, 0.0, 0.0);
    if (!render_rgba(d_sc, ns, 0.0, 0.0, 0.0, 2.0, W, H, dbuf)) return 0;
    int left_bad = 0, trans_blend = 0, trans_from = 0, trans_to = 0, right_bad = 0;
    for (int py = 48; py < 112; py++) {
      for (int px = 48; px < 116; px++) {
        if (!px_close(dbuf + ((size_t)py * W + px) * 4u, 30, 100, 240, 2)) left_bad++;
      }
      for (int px = 120; px < 184; px++) {
        const uint8_t *p = dbuf + ((size_t)py * W + px) * 4u;
        bool is_f = px_close(p, 30, 100, 240, 2);
        bool is_t = px_close(p, 245, 230, 211, 2);
        if (is_f) trans_from++;
        else if (is_t) trans_to++;
        else trans_blend++;
      }
      for (int px = 188; px < 198; px++) {
        if (!px_close(dbuf + ((size_t)py * W + px) * 4u, 245, 230, 211, 2)) right_bad++;
      }
    }

    // 2. Uniform 2pt checkerboard: slot 6=2.0, slot 7=0.5, slot 20=0.0, pad.yz=(0.0, 0.0).
    ns = 0;
    push_inst(d_sc, &ns, 16.0, 16.0, 64.0, 4.0, 0.0, 16.0, 2.0, 0.5,
              1.0, 1.0, 1.0, 1.0,
              17.0 / 255.0, 24.0 / 255.0, 39.0 / 255.0, 1.0,
              0.0, 0.0, 0.0, 0.0);
    if (!render_rgba(d_sc, ns, 0.0, 0.0, 0.0, 2.0, W, H, dbuf)) return 0;
    int checker_bad = 0;
    for (int cy = 0; cy < 2; cy++) {
      for (int cx = 0; cx < 32; cx++) {
        int px = 32 + cx * 4 + 2;
        int py = 32 + cy * 4 + 2;
        const uint8_t *p = dbuf + ((size_t)py * W + px) * 4u;
        bool want_to = ((cx + cy) & 1) == 0;
        if (want_to ? !px_close(p, 17, 24, 39, 2) : !px_close(p, 255, 255, 255, 2)) checker_bad++;
      }
    }

    // 2b. cell=2.0 horizontal ramp: every 4x4 physical pixel cell (2x scale) must be 100% uniform (no vertical sliver).
    ns = 0;
    push_inst(d_sc, &ns, 20.0, 20.0, 104.0, 14.0, 0.0, 16.0, 2.0, 0.25,
              1.0, 1.0, 1.0, 1.0,
              0.0, 0.0, 0.0, 0.0,
              0.0, 0.5, 0.0, 0.0);
    if (!render_rgba(d_sc, ns, 220.0 / 255.0, 40.0 / 255.0, 80.0 / 255.0, 2.0, W, H, dbuf)) return 0;
    int cell_split = 0, cell_from = 0, cell_to = 0;
    for (int cy = 0; cy < 7; cy++) {
      for (int cx = 0; cx < 52; cx++) {
        int x0 = 40 + cx * 4;
        int y0 = 40 + cy * 4;
        const uint8_t *p0 = dbuf + ((size_t)y0 * W + x0) * 4u;
        if (px_close(p0, 255, 255, 255, 2)) cell_from++;
        else if (px_close(p0, 220, 40, 80, 2)) cell_to++;
        for (int dy = 0; dy < 4; dy++) {
          for (int dx = 0; dx < 4; dx++) {
            const uint8_t *q = dbuf + ((size_t)(y0 + dy) * W + (x0 + dx)) * 4u;
            if (q[0] != p0[0] || q[1] != p0[1] || q[2] != p0[2] || q[3] != p0[3]) cell_split++;
          }
        }
      }
    }

    // 3. 3x non-dyadic 2px shift (x = 0 -> 2/3 pt, 64x16 pt default black->white dither) across full 192x48 px.
    const int W3 = 240, H3 = 96;
    ns = 0;
    push_inst(d_sc, &ns, 0.0, 4.0, 64.0, 16.0, 0.0, 16.0, 1.0, 0.0,
              0.0, 0.0, 0.0, 1.0, 1.0, 1.0, 1.0, 1.0, 0.0, 1.0, 0.0, 0.0);
    if (!render_rgba(d_sc, ns, 24.0 / 255.0, 24.0 / 255.0, 30.0 / 255.0, 3.0, W3, H3, dbuf)) return 0;
    ns = 0;
    push_inst(d_sc, &ns, 2.0 / 3.0, 4.0, 64.0, 16.0, 0.0, 16.0, 1.0, 0.0,
              0.0, 0.0, 0.0, 1.0, 1.0, 1.0, 1.0, 1.0, 0.0, 1.0, 0.0, 0.0);
    if (!render_rgba(d_sc, ns, 24.0 / 255.0, 24.0 / 255.0, 30.0 / 255.0, 3.0, W3, H3, dbuf_b)) return 0;
    int shift3x_diff = 0, shift3x_black = 0, shift3x_white = 0;
    for (int py = 0; py < 48; py++) {
      for (int px = 0; px < 192; px++) {
        const uint8_t *a = dbuf + ((size_t)(12 + py) * W3 + px) * 4u;
        const uint8_t *b = dbuf_b + ((size_t)(12 + py) * W3 + (2 + px)) * 4u;
        if (a[0] != b[0] || a[1] != b[1] || a[2] != b[2] || a[3] != b[3]) shift3x_diff++;
        if (px_close(a, 0, 0, 0, 2)) shift3x_black++;
        else if (px_close(a, 255, 255, 255, 2)) shift3x_white++;
      }
    }

    // 4. Partial dirty repaint vs cold full frame on the shifted 3x scene.
    int dirty_diff = -1;
    int sw = 0, sh = 0, parts = 0;
    if (invar_win_offscreen_resize(80.0, 32.0, 3.0)) {
      float f0[INST_SIZE], f1[INST_SIZE];
      int n0 = 0, n1 = 0;
      push_inst(f0, &n0, 0.0, 4.0, 64.0, 16.0, 0.0, 16.0, 1.0, 0.0,
                0.0, 0.0, 0.0, 1.0, 1.0, 1.0, 1.0, 1.0, 0.0, 1.0, 0.0, 0.0);
      push_inst(f1, &n1, 2.0 / 3.0, 4.0, 64.0, 16.0, 0.0, 16.0, 1.0, 0.0,
                0.0, 0.0, 0.0, 1.0, 1.0, 1.0, 1.0, 1.0, 0.0, 1.0, 0.0, 0.0);
      invar_win_reset_canvas_kept();
      mb_host_render_dirty(0.0, 0.0, -1.0, -1.0);
      mb_render_present(f0, n0, 24.0 / 255.0, 24.0 / 255.0, 30.0 / 255.0);
      mb_host_render_dirty(0.0, 2.0, 72.0, 20.0);
      mb_render_present(f1, n1, 24.0 / 255.0, 24.0 / 255.0, 30.0 / 255.0);
      parts = invar_win_last_part_rect(&sw, &sh);
      int p_ok = invar_win_offscreen_read_rgba(dpart, sizeof dpart);
      invar_win_reset_canvas_kept();
      mb_host_render_dirty(0.0, 0.0, -1.0, -1.0);
      mb_render_present(f1, n1, 24.0 / 255.0, 24.0 / 255.0, 30.0 / 255.0);
      int c_ok = invar_win_offscreen_read_rgba(dcold, sizeof dcold);
      if (p_ok && c_ok) {
        dirty_diff = 0;
        for (int i = 0; i < (int)sizeof dpart; i += 4) {
          if (dpart[i] != dcold[i] || dpart[i + 1] != dcold[i + 1] ||
              dpart[i + 2] != dcold[i + 2] || dpart[i + 3] != dcold[i + 3]) dirty_diff++;
        }
      }
      invar_win_offscreen_resize(160.0, 120.0, 2.0);
    }

    int v16b_ok = (left_bad == 0) && (trans_blend == 0) && (trans_from > 500) && (trans_to > 500) &&
                  (right_bad == 0) && (checker_bad == 0) &&
                  (cell_split == 0 && cell_from > 20 && cell_to > 20) &&
                  (shift3x_diff == 0 && shift3x_black > 100 && shift3x_white > 100) &&
                  (parts == 1 && sw > 0 && sw < W3 && sh > 0 && sh < H3) && (dirty_diff == 0);
    printf("  [%s] V16b-Ordered-Dither: left_bad=%d trans=(from:%d,to:%d,blend:%d) right_bad=%d checker_bad=%d cell=(from:%d,to:%d,split:%d) shift3x=(diff:%d,b:%d,w:%d) parts=%d scissor=%dx%d dirty_diff=%d\n",
           v16b_ok ? "PASS" : "FAIL", left_bad, trans_from, trans_to, trans_blend,
           right_bad, checker_bad, cell_from, cell_to, cell_split,
           shift3x_diff, shift3x_black, shift3x_white, parts, sw, sh, dirty_diff);
    ok &= v16b_ok;
  }

  // V17-Frame-Snapshot: D3D11 WARP runtime pixel verification for mb_host_layer_render / MB_LAYER_TEX +
  // circular clip_out (orc < 0) eclipse transition (ground + top-left white + bottom-right green + frosted glass).
  {
    const int W = 320, H = 240;
    const int SNAP_ID = 1048576;
    static uint8_t fbuf[320 * 240 * 4];
    float snap_inst[4 * INST_SIZE];
    int ns = 0;
    // 0: opaque red ground rect
    push_inst(snap_inst, &ns, -16.0, -16.0, 192.0, 152.0, 0.0, 0.0, 0.0, 0.0,
              0.92, 0.14, 0.14, 1.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0);
    // 1: top-left white marker [8..48, 8..48]
    push_inst(snap_inst, &ns, 8.0, 8.0, 40.0, 40.0, 0.0, 0.0, 0.0, 0.0,
              1.0, 1.0, 1.0, 1.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0);
    // 2: bottom-right green marker [112..152, 72..112]
    push_inst(snap_inst, &ns, 112.0, 72.0, 40.0, 40.0, 0.0, 0.0, 0.0, 0.0,
              0.12, 0.88, 0.24, 1.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0);
    // 3: frosted glass card in top-right [100..150, 10..44] (tid = -1)
    push_inst(snap_inst, &ns, 100.0, 10.0, 50.0, 34.0, 8.0, 5.0, 1.2, 6.0,
              1.0, 1.0, 1.0, 0.35, 0.0, 0.0, 0.0, 1.0, -1.0, 0.0, 0.0, 0.0);

    int rendered = mb_host_layer_render(SNAP_ID, W, H, 2.0, snap_inst, ns);

    // Draw new blue page + snapshot kind==4 overlay with circular clip_out at center (80,60), r=30.
    float comp[2 * INST_SIZE];
    int nc = 0;
    push_inst(comp, &nc, 0.0, 0.0, 160.0, 120.0, 0.0, 0.0, 0.0, 0.0,
              0.08, 0.32, 0.94, 1.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0);
    push_inst(comp, &nc, 0.0, 0.0, 160.0, 120.0, 0.0, 4.0, 0.0, 0.0,
              1.0, 1.0, 1.0, 1.0, 0.0, 0.0, 1.0, 1.0, (double)(MB_LAYER_TEX + SNAP_ID), 0.0, 0.0, 0.0);
    float *ov = comp + INST_SIZE;
    ov[40] = 50.0; ov[41] = 30.0; ov[42] = 110.0; ov[43] = 90.0;
    ov[44] = -30.0; ov[45] = -30.0; ov[46] = -30.0; ov[47] = -30.0;

    int drew = render_rgba(comp, nc, 0.0, 0.0, 0.0, 2.0, W, H, fbuf);
    mb_host_layer_destroy(SNAP_ID);

    auto at_f = [&](int px, int py) -> const uint8_t * {
      return fbuf + ((size_t)py * (size_t)W + (size_t)px) * 4u;
    };
    const uint8_t *p_center = at_f(160, 120); // inside eclipse hole -> blue
    const uint8_t *p_tl = at_f(56, 56);       // upright top-left -> white
    const uint8_t *p_br = at_f(264, 184);     // upright bottom-right -> green
    const uint8_t *p_bl = at_f(40, 184);      // outside hole -> frozen red
    const uint8_t *p_gl = at_f(250, 54);      // frosted glass over red -> tinted brighter red/pink

    int v17_ok = rendered && drew &&
                 (p_center[2] > 210 && p_center[0] < 45) &&
                 (p_tl[0] > 235 && p_tl[1] > 235 && p_tl[2] > 235) &&
                 (p_br[1] > 200 && p_br[0] < 60 && p_br[2] < 90) &&
                 (p_bl[0] > 200 && p_bl[2] < 60) &&
                 (p_gl[0] > 210 && p_gl[1] > 80 && p_gl[2] > 80);
    printf("  [%s] V17-Frame-Snapshot: rendered=%d center=(%d,%d,%d) tl=(%d,%d,%d) br=(%d,%d,%d) bl=(%d,%d,%d) glass=(%d,%d,%d)\n",
           v17_ok ? "PASS" : "FAIL", rendered,
           p_center[0], p_center[1], p_center[2],
           p_tl[0], p_tl[1], p_tl[2],
           p_br[0], p_br[1], p_br[2],
           p_bl[0], p_bl[1], p_bl[2],
           p_gl[0], p_gl[1], p_gl[2]);
    ok &= v17_ok;
  }

  // V18-Perspective-Quad-3D: D3D11 WARP pixel regression for kind == 17 hardware perspective-correct textured quad
  // over mb_host_layer_render 2x2 checkerboard (w=(0.75, 1.25, 0.75, 1.25) -> x=82pt stays RED/BLUE vs affine x=80pt).
  {
    const int W = 320, H = 240;
    const int LID = 2097152;
    static uint8_t pbuf[320 * 240 * 4];
    float checker[4 * INST_SIZE];
    int nc = 0;
    push_inst(checker, &nc, 0.0, 0.0, 40.0, 30.0, 0.0, 0.0, 0.0, 0.0, 1.0, 0.0, 0.0, 1.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0);
    push_inst(checker, &nc, 40.0, 0.0, 40.0, 30.0, 0.0, 0.0, 0.0, 0.0, 0.0, 1.0, 0.0, 1.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0);
    push_inst(checker, &nc, 0.0, 30.0, 40.0, 30.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 1.0, 1.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0);
    push_inst(checker, &nc, 40.0, 30.0, 40.0, 30.0, 0.0, 0.0, 0.0, 0.0, 1.0, 1.0, 0.0, 1.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0);
    int l_ok = mb_host_layer_render(LID, 160, 120, 2.0, checker, nc);

    float pq[INST_SIZE];
    memset(pq, 0, sizeof pq);
    pq[0] = 40.0; pq[1] = 10.0; pq[2] = 80.0; pq[3] = 100.0;
    pq[4] = 12.0; pq[5] = 17.0; pq[6] = 80.0; pq[7] = 60.0;
    pq[8] = 1.0; pq[9] = 1.0; pq[10] = 1.0; pq[11] = 1.0;
    pq[12] = 0.0; pq[13] = 0.0; pq[14] = 1.0; pq[15] = 1.0;
    pq[16] = 0.0; pq[17] = 0.0; pq[18] = 1e9; pq[19] = 1e9;
    pq[20] = (double)(MB_LAYER_TEX + LID);
    pq[32] = 40.0; pq[33] = 10.0; pq[34] = 120.0; pq[35] = 30.0;
    pq[36] = 40.0; pq[37] = 110.0; pq[38] = 120.0; pq[39] = 90.0;
    pq[52] = 0.75; pq[53] = 1.25; pq[54] = 0.75; pq[55] = 1.25;
    int d_ok = render_rgba(pq, 1, 0.0, 0.0, 0.0, 2.0, W, H, pbuf);
    mb_host_layer_destroy(LID);

    auto at_p = [&](int px, int py) -> const uint8_t * {
      return pbuf + ((size_t)py * (size_t)W + (size_t)px) * 4u;
    };
    const uint8_t *p_tl82 = at_p(164, 90);
    const uint8_t *p_bl82 = at_p(164, 150);
    const uint8_t *p_tr98 = at_p(196, 90);
    const uint8_t *p_br98 = at_p(196, 150);
    const uint8_t *p_corner = at_p(82, 24);
    const uint8_t *p_fore_l = at_p(90, 44);
    const uint8_t *p_fore_r = at_p(230, 44);
    int v18_ok = l_ok && d_ok &&
                 (p_tl82[0] > 220 && p_tl82[1] < 30 && p_tl82[2] < 30) &&
                 (p_bl82[2] > 220 && p_bl82[0] < 30 && p_bl82[1] < 30) &&
                 (p_tr98[1] > 220 && p_tr98[0] < 30 && p_tr98[2] < 30) &&
                 (p_br98[0] > 220 && p_br98[1] > 220 && p_br98[2] < 30) &&
                 (p_corner[0] == 0 && p_corner[1] == 0 && p_corner[2] == 0) &&
                 (p_fore_l[0] > 220 && p_fore_r[0] == 0 && p_fore_r[1] == 0 && p_fore_r[2] == 0);
    printf("  [%s] V18-Perspective-Quad-3D: layer=%d tl82=(%d,%d,%d) bl82=(%d,%d,%d) tr98=(%d,%d,%d) br98=(%d,%d,%d) corner=%d foreL=(%d,%d,%d) foreR=(%d,%d,%d)\n",
           v18_ok ? "PASS" : "FAIL", l_ok,
           p_tl82[0], p_tl82[1], p_tl82[2], p_bl82[0], p_bl82[1], p_bl82[2],
           p_tr98[0], p_tr98[1], p_tr98[2], p_br98[0], p_br98[1], p_br98[2],
           p_corner[0], p_fore_l[0], p_fore_l[1], p_fore_l[2], p_fore_r[0], p_fore_r[1], p_fore_r[2]);
    ok &= v18_ok;
  }

  // V19-Custom-Shader-PingPong: D3D11 WARP runtime pixel verification for mb_host_shader_create /
  // mb_host_shader_run (RGBA16F signed round-trip + uniform + top-left UV + self-aliasing guard).
  {
    const int W = 320, H = 240;
    const int LA = 4000010, LB = 4000011;
    static uint8_t pbuf[320 * 240 * 4];
    int bad_ok = (mb_host_shader_create(10, "", "", "invalid hlsl !!!") == 0);
    // Feed real `ui::ShaderSource::portable(...).hlsl()` translator output (byte-locked in win_v19_portable_hlsl.h).
    (void)V19_PORTABLE_GLSL_1;
    (void)V19_PORTABLE_GLSL_2;
    int c1 = mb_host_shader_create(11, "", "", V19_PORTABLE_HLSL_1);
    int c2 = mb_host_shader_create(12, "", "", V19_PORTABLE_HLSL_2);
    int r1 = mb_host_shader_run(11, LA, 160, 120, NULL, 0, NULL, 0, 1);
    int32_t self_tid[1] = {MB_LAYER_TEX + LB};
    int alias_ok = (mb_host_shader_run(12, LB, 160, 120, NULL, 0, self_tid, 1, 0) == 0);
    double u2[4] = {0.25, 0.0, 0.0, 0.0};
    int32_t in_a[1] = {MB_LAYER_TEX + LA};
    int r2 = mb_host_shader_run(12, LB, 160, 120, u2, 4, in_a, 1, 0);

    float q[INST_SIZE];
    int nq = 0;
    push_inst(q, &nq, 0.0, 0.0, 80.0, 60.0, 0.0, 4.0, 0.0, 0.0,
              1.0, 1.0, 1.0, 1.0, 0.0, 0.0, 1.0, 1.0, 0.0, 0.0, 0.0, 0.0);
    q[20] = (double)(MB_LAYER_TEX + LB);
    int d_ok = render_rgba(q, 1, 0.0, 0.0, 0.0, 2.0, W, H, pbuf);

    // Direct GPU layer readback (BGRA8 -> RGBA8 on LB and RGBA16F -> clamped RGBA8 on LA).
    int rb_ok = 0;
    {
      size_t need = (size_t)160 * 120 * 4u;
      uint8_t *rb = (uint8_t *)calloc(need, 1);
      if (rb) {
        int short_rej = (mb_host_layer_read_rgba(LB, rb, (int32_t)(need - 1)) == 0);
        int b_n = mb_host_layer_read_rgba(LB, rb, (int32_t)need);
        const uint8_t *b_tl = rb + ((size_t)12 * 160u + 16u) * 4u;
        const uint8_t *b_tr = rb + ((size_t)12 * 160u + 144u) * 4u;
        const uint8_t *b_bl = rb + ((size_t)108 * 160u + 16u) * 4u;
        int b_px = (b_n == (int32_t)need) &&
                   (b_tl[0] >= 120 && b_tl[0] <= 136 && b_tl[1] >= 120 && b_tl[1] <= 136 && b_tl[2] <= 40 && b_tl[3] == 255) &&
                   (b_tr[2] >= 215 && b_bl[1] >= 215);
        int a_n = mb_host_layer_read_rgba(LA, rb, (int32_t)need);
        const uint8_t *a_tl = rb + ((size_t)12 * 160u + 16u) * 4u;
        const uint8_t *a_bl = rb + ((size_t)108 * 160u + 16u) * 4u;
        int a_px = (a_n == (int32_t)need) &&
                   (a_tl[0] == 0 && a_tl[1] >= 58 && a_tl[1] <= 70 && a_tl[2] <= 40 && a_tl[3] <= 40) &&
                   (a_bl[0] == 0 && a_bl[3] >= 215);
        rb_ok = short_rej && b_px && a_px;
        free(rb);
      }
    }

    mb_host_shader_destroy(11);
    mb_host_shader_destroy(12);
    mb_host_layer_destroy(LA);
    mb_host_layer_destroy(LB);
    {
      uint8_t tiny[4];
      rb_ok &= (mb_host_layer_read_rgba(LB, tiny, 4) == 0);
    }

    auto at_p = [&](int px, int py) -> const uint8_t * {
      return pbuf + ((size_t)py * (size_t)W + (size_t)px) * 4u;
    };
    const uint8_t *p_tl = at_p(16, 12);
    const uint8_t *p_tr = at_p(144, 12);
    const uint8_t *p_bl = at_p(16, 108);
    int v19_ok = bad_ok && c1 && c2 && r1 && alias_ok && r2 && d_ok && rb_ok &&
                 (p_tl[0] >= 120 && p_tl[0] <= 136 && p_tl[1] >= 120 && p_tl[1] <= 136 && p_tl[2] <= 40) &&
                 (p_tr[0] >= 120 && p_tr[0] <= 136 && p_tr[1] >= 120 && p_tr[1] <= 136 && p_tr[2] >= 215) &&
                 (p_bl[0] >= 120 && p_bl[0] <= 136 && p_bl[1] >= 215 && p_bl[2] <= 40);
    printf("  [%s] V19-Custom-Shader-PingPong: bad=%d c=%d/%d r=%d/%d alias=%d rb=%d tl=(%d,%d,%d) tr=(%d,%d,%d) bl=(%d,%d,%d)\n",
           v19_ok ? "PASS" : "FAIL", bad_ok, c1, c2, r1, r2, alias_ok, rb_ok,
           p_tl[0], p_tl[1], p_tl[2], p_tr[0], p_tr[1], p_tr[2], p_bl[0], p_bl[1], p_bl[2]);
    ok &= v19_ok;
  }

  // V20-Border-Over-Seam: D3D11 WARP pixel parity for 2-pass border_over / edge_after vs single-pass
  // at 1x and 2x across same-color, contrasting gray/dark borders, and fading opacity (alpha=0.5).
  {
    static uint8_t pbuf[320 * 240 * 4];
    int max_diff_1x = 0, max_diff_2x = 0, leaf_mid_1x = 0, v20_ok = 1;
    double scales[2] = {1.0, 2.0};
    for (int si = 0; si < 2; si++) {
      double sc = scales[si];
      int rw = (int)(160.0 * sc), rh_fb = (int)(120.0 * sc);
      double bg_v = 25.0 / 255.0;
      float inst[16 * INST_SIZE];
      int n = 0;
      struct { double bg, bga, oc, oca; int rclip; } cards[5] = {
        { 242.0/255.0, 1.0, 242.0/255.0, 1.0,  0 },
        { 242.0/255.0, 1.0,  40.0/255.0, 1.0,  0 },
        { 242.0/255.0, 0.5,  40.0/255.0, 1.0,  0 },
        { 242.0/255.0, 0.3, 123.0/255.0, 0.51, 0 },
        { 242.0/255.0, 0.5,  40.0/255.0, 1.0,  1 },
      };
      for (int i = 0; i < 5; i++) {
        double x = 4.0 + i * 30.0;
        int i1 = n;
        push_inst(inst, &n, x, 6.0, 26.0, 28.0, 7.0, 0.0, 1.0, 0.0,
                  cards[i].bg, cards[i].bg, cards[i].bg, cards[i].bga, 0.0, 0.0, 0.0, -cards[i].oca, 0.0, 0.0, 0.0, 0.0);
        inst[i1 * INST_SIZE + 36] = inst[i1 * INST_SIZE + 37] = inst[i1 * INST_SIZE + 38] = inst[i1 * INST_SIZE + 39] = 7.0;
        int i2 = n;
        push_inst(inst, &n, x, 6.0, 26.0, 28.0, 7.0, 0.0, 1.0, 0.0,
                  0.0, 0.0, 0.0, 0.0, cards[i].oc, cards[i].oc, cards[i].oc, cards[i].oca, 0.0, 0.0, 0.0, 0.0);
        inst[i2 * INST_SIZE + 36] = inst[i2 * INST_SIZE + 37] = inst[i2 * INST_SIZE + 38] = inst[i2 * INST_SIZE + 39] = 7.0;
        int ir = n;
        push_inst(inst, &n, x, 42.0, 26.0, 28.0, 7.0, 0.0, 1.0, 0.0,
                  cards[i].bg, cards[i].bg, cards[i].bg, cards[i].bga, cards[i].oc, cards[i].oc, cards[i].oc, cards[i].oca, 0.0, 0.0, 0.0, 0.0);
        inst[ir * INST_SIZE + 36] = inst[ir * INST_SIZE + 37] = inst[ir * INST_SIZE + 38] = inst[ir * INST_SIZE + 39] = 7.0;
        if (cards[i].rclip) {
          int idxs[3] = {i1, i2, ir};
          double ys[3] = {6.0, 6.0, 42.0};
          for (int k = 0; k < 3; k++) {
            float *b = inst + idxs[k] * INST_SIZE;
            // (its rounded rect whole, 60..63; its square cut that grown by a point: scene.pion's push_box_clip)
            b[60] = x + 0.5; b[61] = ys[k] + 0.5; b[62] = x + 25.5; b[63] = ys[k] + 27.5;
            b[16] = x - 0.5; b[17] = ys[k] - 0.5; b[18] = x + 26.5; b[19] = ys[k] + 28.5;
            b[24] = b[25] = b[26] = b[27] = 8.0;
          }
        }
      }
      int il = n;
      push_inst(inst, &n, 10.5, 80.0, 30.0, 30.0, 8.0, 0.0, 1.0, 0.0,
                242.0/255.0, 242.0/255.0, 242.0/255.0, 1.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0);
      inst[il * INST_SIZE + 36] = inst[il * INST_SIZE + 37] = inst[il * INST_SIZE + 38] = inst[il * INST_SIZE + 39] = 8.0;
      int d_ok = render_rgba(inst, n, bg_v, bg_v, bg_v, sc, rw, rh_fb, pbuf);
      int md = 0;
      if (d_ok) {
        int y_top = (int)(4.0 * sc), y_bot = (int)(40.0 * sc), bh = (int)(32.0 * sc);
        for (int dy = 0; dy < bh; dy++) {
          for (int x = 0; x < rw; x++) {
            int d = abs((int)pbuf[((y_top + dy) * rw + x) * 4] - (int)pbuf[((y_bot + dy) * rw + x) * 4]);
            if (d > md) md = d;
          }
        }
        if (si == 0) {
          leaf_mid_1x = pbuf[(95 * rw + 11) * 4];
          if (leaf_mid_1x < 120 || leaf_mid_1x > 148) v20_ok = 0;
        }
      } else {
        v20_ok = 0;
      }
      if (si == 0) max_diff_1x = md; else max_diff_2x = md;
      if (md > 2) v20_ok = 0;
    }
    printf("  [%s] V20-Border-Over-Seam: max_diff_1x=%d max_diff_2x=%d leaf_aa=%d (expected <=2, 120..148)\n",
           v20_ok ? "PASS" : "FAIL", max_diff_1x, max_diff_2x, leaf_mid_1x);
    ok &= v20_ok;
  }

  // V14-Catmull-Rom-Picture: exercise kind == 4 mb_sample_pic on 1:1, upscale (9-tap), downscale 0.5x & 0.25x (25-tap + CR mips)
  {
    ID3D11Device *d = (ID3D11Device *)mb_render_device();
    int v14_ok = 0;
    if (d) {
      const int TW = 64, TH = 64;
      int mips = mb_cr_mip_count(TW, TH);
      uint8_t *lvl[16] = {};
      D3D11_SUBRESOURCE_DATA init[16] = {};
      lvl[0] = (uint8_t *)malloc((size_t)TW * TH * 4);
      if (lvl[0]) {
        for (int y = 0; y < TH; y++) {
          for (int x = 0; x < TW; x++) {
            uint8_t *p = lvl[0] + ((size_t)y * TW + x) * 4;
            if (x < 16 && y < 16) {
              p[0] = 200; p[1] = 100; p[2] = 50; p[3] = 255;
            } else if (x == 32) {
              p[0] = 255; p[1] = 255; p[2] = 255; p[3] = 255;
            } else {
              p[0] = 16; p[1] = 16; p[2] = 16; p[3] = 255;
            }
          }
        }
        init[0].pSysMem = lvl[0];
        init[0].SysMemPitch = (UINT)(TW * 4);
        uint8_t *tmp = (uint8_t *)malloc((size_t)TW * TH * 4);
        int lw = TW, lh = TH, alloc_ok = tmp != NULL;
        for (int m = 1; m < mips && alloc_ok; m++) {
          int nw = lw > 1 ? lw / 2 : 1, nh = lh > 1 ? lh / 2 : 1;
          lvl[m] = (uint8_t *)malloc((size_t)nw * nh * 4);
          if (!lvl[m]) { alloc_ok = 0; break; }
          mb_cr_mip_step(lvl[m - 1], lw, lh, lvl[m], tmp, 1);
          init[m].pSysMem = lvl[m];
          init[m].SysMemPitch = (UINT)(nw * 4);
          lw = nw; lh = nh;
        }
        free(tmp);
        ID3D11Texture2D *tex = NULL;
        ID3D11ShaderResourceView *srv = NULL;
        if (alloc_ok) {
          D3D11_TEXTURE2D_DESC td = {};
          td.Width = TW; td.Height = TH; td.MipLevels = (UINT)mips; td.ArraySize = 1;
          td.Format = DXGI_FORMAT_R8G8B8A8_UNORM; td.SampleDesc.Count = 1;
          td.Usage = D3D11_USAGE_IMMUTABLE; td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
          if (SUCCEEDED(d->CreateTexture2D(&td, init, &tex))) {
            D3D11_SHADER_RESOURCE_VIEW_DESC sd = {};
            sd.Format = td.Format; sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
            sd.Texture2D.MipLevels = (UINT)mips;
            d->CreateShaderResourceView(tex, &sd, &srv);
          }
        }
        for (int m = 0; m < mips; m++) free(lvl[m]);
        if (srv) {
          g_test_pic_srv = srv;
          static uint8_t picbuf[320 * 240 * 4];
          float pinst[4 * INST_SIZE];
          auto draw_pic = [&](double w_pt, double h_pt) -> int {
            int np = 0;
            push_inst(pinst, &np, 10.0, 10.0, w_pt, h_pt, 0.0, 4.0, 0.0, 0.0,
                      1.0, 1.0, 1.0, 1.0, 0.0, 0.0, 1.0, 1.0, 1.0, 0.0, 0.0, 0.0);
            return render_rgba(pinst, np, 0.0, 0.0, 0.0, 2.0, 320, 240, picbuf);
          };
          auto at_px = [&](int x, int y) -> const uint8_t * {
            return picbuf + ((size_t)y * 320u + (size_t)x) * 4u;
          };
          // 1:1 (32pt @ 2x = 64px at origin 20,20): exact zero-bleed 1px line at x=20+32=52
          int p11 = draw_pic(32.0, 32.0);
          const uint8_t *b11 = at_px(24, 24);
          int v11_l = at_px(51, 52)[0], v11_c = at_px(52, 52)[0], v11_r = at_px(53, 52)[0];
          int ok11 = p11 && abs((int)b11[0] - 200) <= 1 && abs((int)b11[1] - 100) <= 1 && abs((int)b11[2] - 50) <= 1 &&
                     v11_c == 255 && v11_l == 16 && v11_r == 16;
          // 2x upscale (64pt @ 2x = 128px): 9-tap bicubic
          int pup = draw_pic(64.0, 64.0);
          const uint8_t *bup = at_px(32, 32), *lup_bg = at_px(100, 84);
          int up_peak = 0;
          for (int x = 80; x <= 90; x++) if (at_px(x, 84)[0] > up_peak) up_peak = at_px(x, 84)[0];
          int okup = pup && abs((int)bup[0] - 200) <= 2 && abs((int)bup[1] - 100) <= 2 &&
                     up_peak >= 210 && lup_bg[0] <= 20;
          // 0.5x downscale (16pt @ 2x = 32px): 25-tap Catmull-Rom on mip 0/1
          int pd2 = draw_pic(16.0, 16.0);
          const uint8_t *bd2 = at_px(23, 23), *ld2_bg = at_px(46, 36);
          int d2_peak = 0;
          for (int x = 33; x <= 39; x++) if (at_px(x, 36)[0] > d2_peak) d2_peak = at_px(x, 36)[0];
          int okd2 = pd2 && abs((int)bd2[0] - 200) <= 3 && abs((int)bd2[1] - 100) <= 3 &&
                     d2_peak >= 110 && abs((int)ld2_bg[0] - 16) <= 2;
          // 0.25x downscale (8pt @ 2x = 16px): mip level > 0
          int pd4 = draw_pic(8.0, 8.0);
          const uint8_t *bd4 = at_px(21, 21), *ld4_bg = at_px(33, 28);
          int d4_peak = 0;
          for (int x = 26; x <= 30; x++) if (at_px(x, 28)[0] > d4_peak) d4_peak = at_px(x, 28)[0];
          int okd4 = pd4 && abs((int)bd4[0] - 200) <= 4 && d4_peak >= 45 && abs((int)ld4_bg[0] - 16) <= 3;

          v14_ok = ok11 && okup && okd2 && okd4;
          printf("  [%s] V14-Catmull-Rom-Picture: 1:1=(%d,%d,%d) upPeak=%d d0.5Peak=%d d0.25Peak=%d\n",
                 v14_ok ? "PASS" : "FAIL", v11_l, v11_c, v11_r, up_peak, d2_peak, d4_peak);
          g_test_pic_srv = NULL;
          srv->Release();
        }
        if (tex) tex->Release();
      }
    }
    ok &= v14_ok;
  }

  // V15: Cross-pane progressive glass cache isolation (D3D11)
  {
    int v15_ok = 1;
    const int W = 320, H = 200;
    const double sc = 2.0, Wp = 160.0, Hp = 100.0, seam = 80.0;
    static uint8_t rgba_cached[W * H * 4], rgba_cold[W * H * 4];
    float sc0[8 * INST_SIZE], sc1[8 * INST_SIZE];
    memset(sc0, 0, sizeof sc0);
    int n = 0;
    auto add_rect = [&](double x, double y, double w, double h, double k, double r, double g, double b, double a, double tid, double cx0, double cx1) {
      float *d = sc0 + (n++) * INST_SIZE;
      d[0] = x; d[1] = y; d[2] = w; d[3] = h; d[5] = k;
      d[8] = r; d[9] = g; d[10] = b; d[11] = a;
      d[16] = cx0; d[17] = 0.0; d[18] = cx1; d[19] = Hp;
      d[20] = tid;
      return d;
    };
    add_rect(seam, 0.0, Wp - seam, Hp, 0.0, 0.94, 0.95, 0.97, 1.0, 0.0, seam, Wp);
    add_rect(seam, 8.0, Wp - seam, 32.0, 0.0, 0.25, 0.55, 0.90, 1.0, 0.0, seam, Wp);
    float *rg = add_rect(seam, 0.0, Wp - seam, 32.0, 5.0, 0.95, 0.95, 0.96, 0.2, -1.0, seam, Wp);
    rg[6] = 1.08; rg[7] = 8.0; rg[15] = 1.0; rg[22] = -1.0; rg[54] = 32.0; rg[55] = 16.0;
    add_rect(0.0, 0.0, seam, Hp, 0.0, 0.90, 0.91, 0.93, 1.0, 0.0, 0.0, seam);
    add_rect(4.0, 6.0, seam - 8.0, 24.0, 0.0, 0.85, 0.30, 0.30, 1.0, 0.0, 0.0, seam);
    float *lg = add_rect(0.0, 0.0, seam, 32.0, 5.0, 0.95, 0.95, 0.96, 0.2, -2.0, 0.0, seam);
    lg[6] = 1.08; lg[7] = 8.0; lg[15] = 1.0; lg[22] = -1.0; lg[54] = 32.0; lg[55] = 16.0;

    memcpy(sc1, sc0, (size_t)n * INST_SIZE * sizeof(float));
    sc1[1 * INST_SIZE + 1] = 18.0; // scroll right pane

    // Cold frame + right-pane scroll frame
    invar_win_glass_forget();
    int b0 = invar_win_glass_blurs();
    if (!render_rgba(sc0, n, 1.0, 1.0, 1.0, sc, W, H, rgba_cold)) v15_ok = 0;
    int d_cold = invar_win_glass_blurs() - b0;
    int b1 = invar_win_glass_blurs();
    if (!render_rgba(sc1, n, 1.0, 1.0, 1.0, sc, W, H, rgba_cached)) v15_ok = 0;
    int d_scroll = invar_win_glass_blurs() - b1;
    // Compare against true cold redraw with all glass slots invalidated
    invar_win_glass_forget();
    int b2 = invar_win_glass_blurs();
    if (!render_rgba(sc1, n, 1.0, 1.0, 1.0, sc, W, H, rgba_cold)) v15_ok = 0;
    int d_cold2 = invar_win_glass_blurs() - b2;
    int px_same = (memcmp(rgba_cached, rgba_cold, sizeof rgba_cached) == 0);

    // Safety: unclipped right-pane rect at x = seam must invalidate left pane (d_unc == 2)
    float sc_unc0[8 * INST_SIZE], sc_unc1[8 * INST_SIZE];
    memcpy(sc_unc0, sc0, (size_t)n * INST_SIZE * sizeof(float));
    sc_unc0[1 * INST_SIZE + 16] = 0.0;
    memcpy(sc_unc1, sc_unc0, (size_t)n * INST_SIZE * sizeof(float));
    sc_unc1[1 * INST_SIZE + 8] = 0.90;
    invar_win_glass_forget();
    if (!render_rgba(sc_unc0, n, 1.0, 1.0, 1.0, sc, W, H, rgba_cold)) v15_ok = 0;
    int bu = invar_win_glass_blurs();
    if (!render_rgba(sc_unc1, n, 1.0, 1.0, 1.0, sc, W, H, rgba_cold)) v15_ok = 0;
    int d_unc = invar_win_glass_blurs() - bu;

    // Safety: rounded-clipped right-pane rect at x = seam must conservatively invalidate (d_rnd == 2)
    float sc_rnd0[8 * INST_SIZE], sc_rnd1[8 * INST_SIZE];
    memcpy(sc_rnd0, sc0, (size_t)n * INST_SIZE * sizeof(float));
    sc_rnd0[1 * INST_SIZE + 24] = sc_rnd0[1 * INST_SIZE + 25] = sc_rnd0[1 * INST_SIZE + 26] = sc_rnd0[1 * INST_SIZE + 27] = 6.0;
    // (its rounded rect whole, 60..63; its square cut that grown by a point: scene.pion's push_box_clip)
    for (int j = 0; j < 4; j++) sc_rnd0[1 * INST_SIZE + 60 + j] = sc_rnd0[1 * INST_SIZE + 16 + j];
    sc_rnd0[1 * INST_SIZE + 16] -= 1.0f; sc_rnd0[1 * INST_SIZE + 17] -= 1.0f;
    sc_rnd0[1 * INST_SIZE + 18] += 1.0f; sc_rnd0[1 * INST_SIZE + 19] += 1.0f;
    memcpy(sc_rnd1, sc_rnd0, (size_t)n * INST_SIZE * sizeof(float));
    sc_rnd1[1 * INST_SIZE + 8] = 0.90;
    invar_win_glass_forget();
    if (!render_rgba(sc_rnd0, n, 1.0, 1.0, 1.0, sc, W, H, rgba_cold)) v15_ok = 0;
    int br = invar_win_glass_blurs();
    if (!render_rgba(sc_rnd1, n, 1.0, 1.0, 1.0, sc, W, H, rgba_cold)) v15_ok = 0;
    int d_rnd = invar_win_glass_blurs() - br;

    // Safety: cross-pane kind-8 content lens blurring right-clipped child into left glass
    float lens_a[3 * INST_SIZE];
    memset(lens_a, 0, sizeof lens_a);
    lens_a[0] = 0.0; lens_a[1] = 0.0; lens_a[2] = Wp; lens_a[3] = Hp; lens_a[5] = 8.0;
    lens_a[7] = 6.0; lens_a[8] = lens_a[9] = lens_a[10] = lens_a[11] = 1.0; lens_a[12] = 1.0;
    lens_a[18] = Wp; lens_a[19] = Hp;
    float *lc = lens_a + INST_SIZE;
    lc[0] = 77.0; lc[1] = 0.0; lc[2] = 42.0; lc[3] = 80.0; lc[5] = 0.0;
    lc[8] = 1.0; lc[11] = 1.0; lc[16] = seam; lc[18] = Wp; lc[19] = Hp;
    float *lg2 = lc + INST_SIZE;
    lg2[0] = 0.0; lg2[1] = 0.0; lg2[2] = seam; lg2[3] = 60.0; lg2[5] = 5.0;
    lg2[6] = 1.08; lg2[7] = 8.0; lg2[8] = lg2[9] = lg2[10] = 1.0; lg2[11] = 0.2;
    lg2[15] = 1.0; lg2[18] = seam; lg2[19] = Hp; lg2[20] = -1.0; lg2[22] = -1.0; lg2[54] = 60.0; lg2[55] = 30.0;
    invar_win_glass_forget();
    if (!render_rgba(lens_a, 3, 1.0, 1.0, 1.0, sc, W, H, rgba_cold)) v15_ok = 0;
    lc[8] = 0.0; lc[10] = 1.0;
    int bl0 = invar_win_glass_blurs();
    if (!render_rgba(lens_a, 3, 1.0, 1.0, 1.0, sc, W, H, rgba_cached)) v15_ok = 0;
    int d_lens = invar_win_glass_blurs() - bl0;
    invar_win_glass_forget();
    if (!render_rgba(lens_a, 3, 1.0, 1.0, 1.0, sc, W, H, rgba_cold)) v15_ok = 0;
    int px_lens = (memcmp(rgba_cached, rgba_cold, sizeof rgba_cached) == 0);

    // Safety: upstream progressive glass widened by bare adaptive text propagates to downstream glass
    float bare_a[4 * INST_SIZE];
    memset(bare_a, 0, sizeof bare_a);
    float *bc = bare_a;
    bc[0] = seam; bc[1] = 0.0; bc[2] = 60.0; bc[3] = 80.0; bc[5] = 0.0;
    bc[8] = 1.0; bc[11] = 1.0; bc[16] = seam; bc[18] = Wp; bc[19] = Hp;
    float *bg1 = bc + INST_SIZE;
    bg1[0] = 0.0; bg1[1] = 0.0; bg1[2] = seam; bg1[3] = 60.0; bg1[5] = 5.0;
    bg1[6] = 1.08; bg1[7] = 8.0; bg1[8] = bg1[9] = bg1[10] = 1.0; bg1[11] = 0.2;
    bg1[15] = 1.0; bg1[18] = seam; bg1[19] = Hp; bg1[20] = -1.0; bg1[22] = -1.0; bg1[54] = 60.0; bg1[55] = 30.0;
    float *bt = bg1 + INST_SIZE;
    bt[0] = 105.0; bt[1] = 20.0; bt[2] = 16.0; bt[3] = 16.0; bt[5] = 7.0;
    bt[6] = 17.0; bt[8] = bt[9] = bt[10] = bt[11] = 1.0; bt[14] = 16.0; bt[15] = 16.0;
    bt[18] = Wp; bt[19] = Hp; bt[21] = 113.0; bt[22] = 28.0; bt[23] = -(8.0 * 4096.0 + 8.0);
    float *bg2 = bt + INST_SIZE;
    memcpy(bg2, bg1, INST_SIZE * sizeof(float)); bg2[20] = -2.0;
    invar_win_glass_forget();
    if (!render_rgba(bare_a, 4, 1.0, 1.0, 1.0, sc, W, H, rgba_cold)) v15_ok = 0;
    // (to a colour of the same WCAG (linear) luminance: the words' veil, which eases over frames and holds its
    // side, keeps its state, so the frame drawn warm can be the cold one to the byte; the soft edge's sharp core
    // shows the words the change itself, so red to blue would move the veil)
    bc[8] = 0.0; bc[9] = 0.5806; bc[10] = 0.0;
    int bb0 = invar_win_glass_blurs();
    if (!render_rgba(bare_a, 4, 1.0, 1.0, 1.0, sc, W, H, rgba_cached)) v15_ok = 0;
    int d_bare = invar_win_glass_blurs() - bb0;
    invar_win_glass_forget();
    if (!render_rgba(bare_a, 4, 1.0, 1.0, 1.0, sc, W, H, rgba_cold)) v15_ok = 0;
    int px_bare = (memcmp(rgba_cached, rgba_cold, sizeof rgba_cached) == 0);

    // Safety: 6-step overlapping progressive glass chain must invalidate all 6 layers (backward scan + fail-closed)
    float chain_a[7 * INST_SIZE];
    memset(chain_a, 0, sizeof chain_a);
    float *cc = chain_a;
    cc[0] = 100.0; cc[1] = 0.0; cc[2] = 1.0; cc[3] = 80.0; cc[5] = 0.0;
    cc[8] = 1.0; cc[11] = 1.0; cc[16] = 100.0; cc[18] = 101.0; cc[19] = Hp;
    for (int j = 0; j < 6; j++) {
      float *g = chain_a + (j + 1) * INST_SIZE;
      double x = 100.0 + (double)j;
      g[0] = x; g[1] = 0.0; g[2] = 2.0; g[3] = 60.0; g[5] = 5.0;
      g[6] = 1.0; g[7] = 3.0; g[8] = g[9] = g[10] = 1.0; g[11] = 0.0; g[15] = 1.0;
      g[16] = x; g[18] = x + 2.0; g[19] = Hp; g[20] = -1.0 - (double)j;
      g[22] = -1.0; g[54] = 60.0; g[55] = 30.0;
    }
    invar_win_glass_forget();
    if (!render_rgba(chain_a, 7, 1.0, 1.0, 1.0, sc, W, H, rgba_cold)) v15_ok = 0;
    cc[8] = 0.0; cc[10] = 1.0;
    int bc0 = invar_win_glass_blurs();
    if (!render_rgba(chain_a, 7, 1.0, 1.0, 1.0, sc, W, H, rgba_cached)) v15_ok = 0;
    int d_chain = invar_win_glass_blurs() - bc0;
    invar_win_glass_forget();
    if (!render_rgba(chain_a, 7, 1.0, 1.0, 1.0, sc, W, H, rgba_cold)) v15_ok = 0;
    int px_chain = (memcmp(rgba_cached, rgba_cold, sizeof rgba_cached) == 0);

    // Safety: forward-order 6-hop glass chain converges (0 re-blurs on static redraw) and propagates far-end edits
    float fwd_a[8 * INST_SIZE];
    memset(fwd_a, 0, sizeof fwd_a);
    float *fc = fwd_a;
    fc[0] = 106.0; fc[1] = 0.0; fc[2] = 1.0; fc[3] = 80.0; fc[5] = 0.0;
    fc[8] = 1.0; fc[11] = 1.0; fc[16] = 106.0; fc[18] = 107.0; fc[19] = Hp;
    for (int j = 0; j < 6; j++) {
      float *g = fwd_a + (j + 1) * INST_SIZE;
      double x = 100.0 + (double)j;
      g[0] = x; g[1] = 0.0; g[2] = 2.0; g[3] = 60.0; g[5] = 5.0;
      g[6] = 1.0; g[7] = 3.0; g[8] = g[9] = g[10] = 1.0; g[11] = 0.0; g[15] = 1.0;
      g[16] = x; g[18] = x + 2.0; g[19] = Hp; g[20] = -1.0 - (double)j;
      g[22] = -1.0; g[54] = 60.0; g[55] = 30.0;
    }
    float *fg7 = fwd_a + 7 * INST_SIZE;
    fg7[0] = 100.0; fg7[1] = 0.0; fg7[2] = 2.0; fg7[3] = 60.0; fg7[5] = 5.0;
    fg7[6] = 1.0; fg7[7] = 3.0; fg7[8] = fg7[9] = fg7[10] = 1.0; fg7[11] = 0.0; fg7[15] = 1.0;
    fg7[16] = 100.0; fg7[18] = 102.0; fg7[19] = Hp; fg7[20] = -7.0;
    fg7[22] = -1.0; fg7[54] = 60.0; fg7[55] = 30.0;
    invar_win_glass_forget();
    if (!render_rgba(fwd_a, 8, 1.0, 1.0, 1.0, sc, W, H, rgba_cold)) v15_ok = 0;
    int bf0 = invar_win_glass_blurs();
    if (!render_rgba(fwd_a, 8, 1.0, 1.0, 1.0, sc, W, H, rgba_cached)) v15_ok = 0;
    int d_fwd_static = invar_win_glass_blurs() - bf0;
    fc[8] = 0.0; fc[10] = 1.0;
    int bf1 = invar_win_glass_blurs();
    if (!render_rgba(fwd_a, 8, 1.0, 1.0, 1.0, sc, W, H, rgba_cached)) v15_ok = 0;
    int d_fwd_edit = invar_win_glass_blurs() - bf1;
    invar_win_glass_forget();
    if (!render_rgba(fwd_a, 8, 1.0, 1.0, 1.0, sc, W, H, rgba_cold)) v15_ok = 0;
    int px_fwd = (memcmp(rgba_cached, rgba_cold, sizeof rgba_cached) == 0);

    // Safety: offscreen MB_LAYER_TEX under glass caches on static frames and invalidates on mb_host_layer_render
    float lay0[INST_SIZE];
    memset(lay0, 0, sizeof lay0);
    lay0[2] = 120.0; lay0[3] = 120.0; lay0[8] = 1.0; lay0[11] = 1.0; lay0[18] = 120.0; lay0[19] = 120.0;
    int lay_ok = (mb_host_layer_render(99, 240, 240, 2.0, lay0, 1) == 1);
    float lay_unrel[INST_SIZE];
    memset(lay_unrel, 0, sizeof lay_unrel);
    lay_unrel[2] = 4.0; lay_unrel[3] = 4.0; lay_unrel[9] = 1.0; lay_unrel[11] = 1.0; lay_unrel[18] = 4.0; lay_unrel[19] = 4.0;
    lay_ok = lay_ok && (mb_host_layer_render(100, 8, 8, 2.0, lay_unrel, 1) == 1);
    // Both lay_g (8..30) and lay_g2 (110..140) lie inside the 160pt viewport, separated by 76pt (> blur reach)
    float lay_a[3 * INST_SIZE];
    memset(lay_a, 0, sizeof lay_a);
    lay_a[0] = 4.0; lay_a[1] = 10.0; lay_a[2] = 30.0; lay_a[3] = 40.0; lay_a[5] = 4.0;
    lay_a[8] = lay_a[9] = lay_a[10] = lay_a[11] = 1.0; lay_a[14] = 1.0; lay_a[15] = 1.0;
    lay_a[18] = Wp; lay_a[19] = Hp; lay_a[20] = (double)(MB_LAYER_TEX + 99);
    float *lay_g = lay_a + INST_SIZE;
    lay_g[0] = 8.0; lay_g[1] = 14.0; lay_g[2] = 22.0; lay_g[3] = 32.0; lay_g[5] = 5.0;
    lay_g[6] = 1.0; lay_g[7] = 1.0; lay_g[8] = lay_g[9] = lay_g[10] = 1.0; lay_g[11] = 0.2; lay_g[15] = 1.0;
    lay_g[16] = 0.0; lay_g[18] = 44.0; lay_g[19] = Hp; lay_g[20] = -1.0;
    float *lay_g2 = lay_a + 2 * INST_SIZE;
    lay_g2[0] = 110.0; lay_g2[1] = 14.0; lay_g2[2] = 30.0; lay_g2[3] = 32.0; lay_g2[5] = 5.0;
    lay_g2[6] = 1.0; lay_g2[7] = 1.0; lay_g2[8] = lay_g2[9] = lay_g2[10] = 1.0; lay_g2[11] = 0.2; lay_g2[15] = 1.0;
    lay_g2[16] = 100.0; lay_g2[18] = Wp; lay_g2[19] = Hp; lay_g2[20] = -2.0;
    invar_win_glass_forget();
    int blay_cold = invar_win_glass_blurs();
    if (!render_rgba(lay_a, 3, 1.0, 1.0, 1.0, sc, W, H, rgba_cold)) v15_ok = 0;
    int d_lay_cold = invar_win_glass_blurs() - blay_cold;
    int blay0 = invar_win_glass_blurs();
    if (!render_rgba(lay_a, 3, 1.0, 1.0, 1.0, sc, W, H, rgba_cached)) v15_ok = 0;
    int d_lay_static = invar_win_glass_blurs() - blay0;
    // Unrelated layer update must not invalidate either glass slot
    lay_unrel[8] = 1.0;
    lay_ok = lay_ok && (mb_host_layer_render(100, 8, 8, 2.0, lay_unrel, 1) == 1);
    int blay_unrel = invar_win_glass_blurs();
    if (!render_rgba(lay_a, 3, 1.0, 1.0, 1.0, sc, W, H, rgba_cached)) v15_ok = 0;
    int d_lay_unrel = invar_win_glass_blurs() - blay_unrel;
    // Relevant layer update invalidates only lay_g (1 re-blur, visible lay_g2 stays cached)
    lay0[8] = 0.0; lay0[10] = 1.0;
    lay_ok = lay_ok && (mb_host_layer_render(99, 240, 240, 2.0, lay0, 1) == 1);
    int blay1 = invar_win_glass_blurs();
    if (!render_rgba(lay_a, 3, 1.0, 1.0, 1.0, sc, W, H, rgba_cached)) v15_ok = 0;
    int d_lay_edit = invar_win_glass_blurs() - blay1;
    // Unrelated layer destroy must not invalidate either glass slot
    mb_host_layer_destroy(100);
    int blay_unrel2 = invar_win_glass_blurs();
    if (!render_rgba(lay_a, 3, 1.0, 1.0, 1.0, sc, W, H, rgba_cached)) v15_ok = 0;
    int d_lay_unrel2 = invar_win_glass_blurs() - blay_unrel2;
    mb_host_layer_destroy(99);

    v15_ok = v15_ok && (d_cold == 2) && (d_scroll == 1) && (d_cold2 == 2) && px_same && (d_unc == 2) && (d_rnd == 2) &&
             (d_lens == 1) && px_lens && (d_bare == 2) && px_bare && (d_chain == 6) && px_chain &&
             (d_fwd_static == 0) && (d_fwd_edit >= 2) && px_fwd && lay_ok &&
             (d_lay_cold == 2) && (d_lay_static == 0) && (d_lay_unrel == 0) && (d_lay_edit == 1) && (d_lay_unrel2 == 0);
    printf("  [%s] V15-CrossPane-Glass-Isolation: cold=%d(==2) scroll=%d(==1) cold2=%d(==2) pxSame=%d unc=%d(==2) rnd=%d(==2) lens=%d/%d bare=%d/%d chain=%d/%d fwd=%d/%d/%d lay=%d/%d/%d/%d/%d/%d\n",
           v15_ok ? "PASS" : "FAIL", d_cold, d_scroll, d_cold2, px_same, d_unc, d_rnd, d_lens, px_lens, d_bare, px_bare, d_chain, px_chain, d_fwd_static, d_fwd_edit, px_fwd, lay_ok, d_lay_cold, d_lay_static, d_lay_unrel, d_lay_edit, d_lay_unrel2);
    ok &= v15_ok;
  }

  // V21-Kind4-Template-Tint: verify kind == 4 pad.z < -0.5 template alpha-mask tint on black premul texture
  // and pad.z == 0.0 multiply tint on white texture.
  {
    int mask_id = 410;
    int white_id = 411;
    // Render a black premul layer (left half alpha=1.0, right half alpha=0.5) and a white layer via layer_render.
    float l_mask[2 * INST_SIZE];
    memset(l_mask, 0, sizeof(l_mask));
    l_mask[0] = 0.0; l_mask[1] = 0.0; l_mask[2] = 16.0; l_mask[3] = 32.0; l_mask[5] = 0.0; l_mask[11] = 1.0;
    l_mask[18] = 32.0; l_mask[19] = 32.0;
    l_mask[INST_SIZE + 0] = 16.0; l_mask[INST_SIZE + 1] = 0.0; l_mask[INST_SIZE + 2] = 16.0; l_mask[INST_SIZE + 3] = 32.0; l_mask[INST_SIZE + 5] = 0.0; l_mask[INST_SIZE + 11] = 0.5;
    l_mask[INST_SIZE + 18] = 32.0; l_mask[INST_SIZE + 19] = 32.0;
    float l_white[INST_SIZE];
    memset(l_white, 0, sizeof(l_white));
    l_white[0] = 0.0; l_white[1] = 0.0; l_white[2] = 32.0; l_white[3] = 32.0; l_white[5] = 0.0;
    l_white[8] = 1.0; l_white[9] = 1.0; l_white[10] = 1.0; l_white[11] = 1.0;
    l_white[18] = 32.0; l_white[19] = 32.0;

    int l_ok = mb_host_layer_render(mask_id, 64, 64, 2.0, l_mask, 2) == 1 &&
               mb_host_layer_render(white_id, 64, 64, 2.0, l_white, 1) == 1;

    float scene[2 * INST_SIZE];
    memset(scene, 0, sizeof(scene));
    // Instance 0: template tint (pad.z = -1.0) turning black alpha-mask into red (240, 48, 32, 255).
    scene[0] = 10.0; scene[1] = 10.0; scene[2] = 32.0; scene[3] = 32.0; scene[5] = 4.0;
    scene[8] = 240.0 / 255.0; scene[9] = 48.0 / 255.0; scene[10] = 32.0 / 255.0; scene[11] = 1.0;
    scene[12] = 0.0; scene[13] = 0.0; scene[14] = 1.0; scene[15] = 1.0;
    scene[18] = 160.0; scene[19] = 120.0;
    scene[20] = (double)(MB_LAYER_TEX + mask_id);
    scene[22] = -1.0;
    // Instance 1: normal multiply tint (pad.z = 0.0) modulating white texture by (32, 200, 96, 128).
    float *s1 = scene + INST_SIZE;
    s1[0] = 60.0; s1[1] = 10.0; s1[2] = 32.0; s1[3] = 32.0; s1[5] = 4.0;
    s1[8] = 32.0 / 255.0; s1[9] = 200.0 / 255.0; s1[10] = 96.0 / 255.0; s1[11] = 128.0 / 255.0;
    s1[12] = 0.0; s1[13] = 0.0; s1[14] = 1.0; s1[15] = 1.0;
    s1[18] = 160.0; s1[19] = 120.0;
    s1[20] = (double)(MB_LAYER_TEX + white_id);
    s1[22] = 0.0;

    uint8_t *px = (uint8_t *)calloc(320 * 240 * 4, 1);
    int rb_ok = px && render_rgba(scene, 2, 0.0, 0.0, 0.0, 2.0, 320, 240, px);
    int t_left = ((26 * 2) * 320 + (18 * 2)) * 4;
    int t_right = ((26 * 2) * 320 + (34 * 2)) * 4;
    int m_mid = ((26 * 2) * 320 + (76 * 2)) * 4;
    int v21_ok = l_ok && rb_ok &&
      abs((int)px[t_left + 0] - 240) <= 4 && abs((int)px[t_left + 1] - 48) <= 4 && abs((int)px[t_left + 2] - 32) <= 4 &&
      abs((int)px[t_right + 0] - 120) <= 4 && abs((int)px[t_right + 1] - 24) <= 4 && abs((int)px[t_right + 2] - 16) <= 4 &&
      abs((int)px[m_mid + 0] - 16) <= 4 && abs((int)px[m_mid + 1] - 100) <= 4 && abs((int)px[m_mid + 2] - 48) <= 4;
    printf("  [%s] V21-Kind4-Template-Tint: left=(%u,%u,%u) right=(%u,%u,%u) mul=(%u,%u,%u)\n",
           v21_ok ? "PASS" : "FAIL",
           px ? px[t_left + 0] : 0u, px ? px[t_left + 1] : 0u, px ? px[t_left + 2] : 0u,
           px ? px[t_right + 0] : 0u, px ? px[t_right + 1] : 0u, px ? px[t_right + 2] : 0u,
           px ? px[m_mid + 0] : 0u, px ? px[m_mid + 1] : 0u, px ? px[m_mid + 2] : 0u);
    free(px);
    mb_host_layer_destroy(mask_id);
    mb_host_layer_destroy(white_id);
    ok &= v21_ok;
  }

  // V21b-Kind4-Picture-Takes-Ring: a dark picture with a light 0.5pt edge it took in (view_host.pion picture_take_ring:
  // p.z its width, col.rgb its colour, pad.y its alpha), on white at 2x, its 16pt squircle edge cut once: nothing from
  // the border's middle out darker than the border; the picture under a ring of its own (two passes) darker there.
  {
    int dark_id = 412;
    float l_dark[INST_SIZE];
    memset(l_dark, 0, sizeof(l_dark));
    l_dark[2] = 32.0; l_dark[3] = 32.0; l_dark[5] = 0.0;
    l_dark[8] = 40.0f / 255.0f; l_dark[9] = 44.0f / 255.0f; l_dark[10] = 47.0f / 255.0f; l_dark[11] = 1.0;
    l_dark[18] = 32.0; l_dark[19] = 32.0;
    int l_ok = mb_host_layer_render(dark_id, 64, 64, 2.0, l_dark, 1) == 1;
    auto sq_sd = [](double px, double py, double hx, double hy, double r) {
      double R = fmin(r * 1.25, fmin(hx, hy));
      double qx = fabs(px) - hx + R, qy = fabs(py) - hy + R;
      double mx = fmax(qx, 0.0), my = fmax(qy, 0.0);
      if (fmin(mx, my) <= 0.0) return sqrt(mx * mx + my * my) + fmin(fmax(qx, qy), 0.0) - R;
      double hi = fmax(mx, my), t = fmin(mx, my) / hi;
      double A = 1.0000098 + t * (-0.00106380035 + t * (0.0390446602 + t * (1.21491043 + t * (-1.49650831 + t * (1.90947795 + t * (-2.77580972 + t * (2.11536546 + t * -0.591224537)))))));
      double B = 1.00001404 + t * (-0.00136262193 + t * (0.039570688 + t * (0.648050719 + t * (-0.725922772 + t * (0.327888394 + t * (-0.914717465 + t * (1.13728689 + t * -0.403984265)))))));
      return hi * A - R * B;
    };
    const double bx = 20, by = 20, bw = 120, bh = 80, rad = 16, ew = 0.5, sc = 2.0;
    const int floor_rgb[3] = {223, 224, 226};
    int dark_n[2] = {0, 0}, lo_n[2] = {255, 255}, centre_ok = 1, rb_all = 1;
    for (int pass = 0; pass < 2; pass++) {
      float scene[3 * INST_SIZE];
      memset(scene, 0, sizeof(scene));
      scene[2] = 160.0; scene[3] = 120.0; scene[8] = 1.0; scene[9] = 1.0; scene[10] = 1.0; scene[11] = 1.0;
      scene[18] = 160.0; scene[19] = 120.0;
      float *pic = scene + INST_SIZE;
      pic[0] = (float)bx; pic[1] = (float)by; pic[2] = (float)bw; pic[3] = (float)bh; pic[5] = 4.0;
      pic[8] = 1.0; pic[9] = 1.0; pic[10] = 1.0; pic[11] = 1.0;
      pic[12] = 0.0; pic[13] = 0.0; pic[14] = 1.0; pic[15] = 1.0;
      pic[18] = 160.0; pic[19] = 120.0;
      pic[20] = (float)(MB_LAYER_TEX + dark_id);
      pic[4] = pic[36] = pic[37] = pic[38] = pic[39] = (float)rad;
      int n = 2;
      if (pass == 0) {
        float *ring = scene + 2 * INST_SIZE;
        ring[0] = (float)bx; ring[1] = (float)by; ring[2] = (float)bw; ring[3] = (float)bh; ring[5] = 0.0; ring[6] = (float)ew;
        ring[12] = 223.0f / 255.0f; ring[13] = 224.0f / 255.0f; ring[14] = 226.0f / 255.0f; ring[15] = 1.0;
        ring[18] = 160.0; ring[19] = 120.0;
        ring[4] = ring[36] = ring[37] = ring[38] = ring[39] = (float)rad;
        n = 3;
      } else {
        pic[6] = (float)ew; pic[8] = 223.0f / 255.0f; pic[9] = 224.0f / 255.0f; pic[10] = 226.0f / 255.0f; pic[21] = 1.0;
      }
      uint8_t *px = (uint8_t *)calloc(320 * 240 * 4, 1);
      int rb_ok = px && render_rgba(scene, n, 1.0, 1.0, 1.0, sc, 320, 240, px);
      rb_all &= rb_ok;
      if (rb_ok) {
        for (int y = 0; y < 240; y++)
          for (int x = 0; x < 320; x++) {
            double sd = sq_sd((x + 0.5) / sc - (bx + bw * 0.5), (y + 0.5) / sc - (by + bh * 0.5), bw * 0.5, bh * 0.5, rad) * sc;
            if (sd < -ew * sc + 0.5 || sd > 2.0) continue;
            const uint8_t *q = px + ((size_t)y * 320 + x) * 4;
            for (int c = 0; c < 3; c++) {
              if (q[c] < lo_n[pass]) lo_n[pass] = q[c];
              if (q[c] < floor_rgb[c] - 1) dark_n[pass]++;
            }
          }
        const uint8_t *m = px + ((size_t)(int)((by + bh * 0.5) * sc) * 320 + (int)((bx + bw * 0.5) * sc)) * 4;
        centre_ok &= abs((int)m[0] - 40) <= 1 && abs((int)m[1] - 44) <= 1 && abs((int)m[2] - 47) <= 1;
      }
      free(px);
    }
    int v21b_ok = l_ok && rb_all && centre_ok && dark_n[0] > 0 && dark_n[1] == 0 && lo_n[1] >= 222;
    printf("  [%s] V21b-Kind4-Picture-Takes-Ring: two passes dark=%d min=%d; one pass dark=%d min=%d\n",
           v21b_ok ? "PASS" : "FAIL", dark_n[0], lo_n[0], dark_n[1], lo_n[1]);
    mb_host_layer_destroy(dark_id);
    ok &= v21b_ok;
  }

  // V16: Group-alpha zero-blur passthrough (kind == 14/15, slot 6 = 1.0, slot 7 = 0.0):
  // overlapping opaque red + blue inside alpha=0.5 layer over white must yield zero red bleed
  // (R=128, G=128, B=255), and nested layers multiply cleanly (0.5 * 0.5 = 0.25 green over white).
  {
    const int W = 320, H = 240;
    const double sc = 2.0;
    float ga[10 * INST_SIZE];
    int n = 0;
    push_inst(ga, &n, 10.0, 10.0, 80.0, 40.0, 0.0, 14.0, 1.0, 0.0, 1.0, 1.0, 1.0, 1.0, 0, 0, 0, 0, 0, 0, 0, 0);
    push_inst(ga, &n, 10.0, 10.0, 60.0, 40.0, 0.0, 0.0, 0.0, 0.0, 1.0, 0.0, 0.0, 1.0, 0, 0, 0, 0, 0, 0, 0, 0);
    push_inst(ga, &n, 30.0, 10.0, 60.0, 40.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 1.0, 1.0, 0, 0, 0, 0, 0, 0, 0, 0);
    push_inst(ga, &n, 10.0, 10.0, 80.0, 40.0, 0.0, 15.0, 1.0, 0.0, 1.0, 1.0, 1.0, 0.5, 0, 0, 0, 0, 0, 0, 0, 0);
    push_inst(ga, &n, 105.0, 10.0, 40.0, 40.0, 0.0, 14.0, 1.0, 0.0, 1.0, 1.0, 1.0, 1.0, 0, 0, 0, 0, 0, 0, 0, 0);
    push_inst(ga, &n, 105.0, 10.0, 40.0, 40.0, 0.0, 14.0, 1.0, 0.0, 1.0, 1.0, 1.0, 1.0, 0, 0, 0, 0, 0, 0, 0, 0);
    push_inst(ga, &n, 105.0, 10.0, 40.0, 40.0, 0.0, 0.0, 0.0, 0.0, 0.0, 1.0, 0.0, 1.0, 0, 0, 0, 0, 0, 0, 0, 0);
    push_inst(ga, &n, 105.0, 10.0, 40.0, 40.0, 0.0, 15.0, 1.0, 0.0, 1.0, 1.0, 1.0, 0.5, 0, 0, 0, 0, 0, 0, 0, 0);
    push_inst(ga, &n, 105.0, 10.0, 40.0, 40.0, 0.0, 15.0, 1.0, 0.0, 1.0, 1.0, 1.0, 0.5, 0, 0, 0, 0, 0, 0, 0, 0);
    static uint8_t px[W * H * 4];
    int got = render_rgba(ga, n, 1.0, 1.0, 1.0, sc, W, H, px);
    uint8_t *p_red = px + (60 * W + 40) * 4;
    uint8_t *p_ovl = px + (60 * W + 100) * 4;
    uint8_t *p_blu = px + (60 * W + 160) * 4;
    uint8_t *p_out = px + (60 * W + 10) * 4;
    uint8_t *p_nst = px + (60 * W + 250) * 4;
    int v16_ok = got &&
                 abs((int)p_red[0] - 255) <= 2 && abs((int)p_red[1] - 128) <= 2 && abs((int)p_red[2] - 128) <= 2 &&
                 abs((int)p_ovl[0] - 128) <= 2 && abs((int)p_ovl[1] - 128) <= 2 && abs((int)p_ovl[2] - 255) <= 2 &&
                 abs((int)p_blu[0] - 128) <= 2 && abs((int)p_blu[1] - 128) <= 2 && abs((int)p_blu[2] - 255) <= 2 &&
                 p_out[0] == 255 && p_out[1] == 255 && p_out[2] == 255 &&
                 abs((int)p_nst[0] - 191) <= 3 && abs((int)p_nst[1] - 255) <= 2 && abs((int)p_nst[2] - 191) <= 3;
    printf("  [%s] V16-GroupAlpha-Passthrough: red=%d/%d/%d ovl=%d/%d/%d nested=%d/%d/%d\n",
           v16_ok ? "PASS" : "FAIL", p_red[0], p_red[1], p_red[2], p_ovl[0], p_ovl[1], p_ovl[2], p_nst[0], p_nst[1], p_nst[2]);
    ok &= v16_ok;
  }

  // V23-LayerUploadBGRA: D3D11 WARP verification of mb_render_layer_upload_bgra (padded stride) ->
  // mb_host_layer_read_rgba channel parity + mb_render_set_layer_destroy_hook firing even before upload.
  {
    static int destroy_calls = 0;
    static int32_t destroy_last = 0;
    auto on_destroy = [](int32_t lid) {
      destroy_calls++;
      destroy_last = lid;
    };
    destroy_calls = 0;
    destroy_last = 0;
    const int32_t ULID = 4000777;
    mb_render_set_layer_destroy_hook(on_destroy);
    mb_host_layer_destroy(ULID);
    int pre_hook_ok = (destroy_calls == 1 && destroy_last == ULID);

    uint8_t src[2 * 12];
    memset(src, 0xAB, sizeof src);
    src[0] = 10; src[1] = 20; src[2] = 240; src[3] = 255;
    src[4] = 230; src[5] = 30; src[6] = 15; src[7] = 255;
    src[12] = 40; src[13] = 220; src[14] = 50; src[15] = 255;
    src[16] = 200; src[17] = 190; src[18] = 180; src[19] = 255;
    int up_ok = mb_render_layer_upload_bgra(ULID, 2, 2, src, 12) == 1 &&
                mb_render_layer_upload_bgra(0, 2, 2, src, 12) == 0 &&
                mb_render_layer_upload_bgra(ULID, 2, 2, src, 4) == 0;
    uint8_t rgba[16] = {0};
    int rb_ok = mb_host_layer_read_rgba(ULID, rgba, 16) == 16 &&
                rgba[0] == 240 && rgba[1] == 20 && rgba[2] == 10 && rgba[3] == 255 &&
                rgba[4] == 15 && rgba[5] == 30 && rgba[6] == 230 && rgba[7] == 255 &&
                rgba[8] == 50 && rgba[9] == 220 && rgba[10] == 40 && rgba[11] == 255 &&
                rgba[12] == 180 && rgba[13] == 190 && rgba[14] == 200 && rgba[15] == 255;
    mb_host_layer_destroy(ULID);
    int post_hook_ok = (destroy_calls == 2 && destroy_last == ULID);
    mb_render_set_layer_destroy_hook(NULL);
    int v23_ok = pre_hook_ok && up_ok && rb_ok && post_hook_ok;
    printf("  [%s] V23-LayerUploadBGRA: pre_hook=%d up=%d rb=%d post_hook=%d\n",
           v23_ok ? "PASS" : "FAIL", pre_hook_ok, up_ok, rb_ok, post_hook_ok);
    ok &= v23_ok;
  }
  // V23b-LayerUploadRGBA: mb_host_layer_upload_rgba (top-down tightly packed premultiplied RGBA, 8-bit alpha kept)
  // -> mb_host_layer_read_rgba returns the same bytes (row and channel order), resize, guards.
  {
    const int32_t RLID = 4000778;
    const uint8_t quad[16] = {255, 0, 0, 255, 0, 255, 0, 255, 0, 0, 128, 128, 0, 0, 0, 0};
    int guard_ok = mb_host_layer_upload_rgba(0, 2, 2, quad, 16) == 0 &&
                   mb_host_layer_upload_rgba(RLID, 0, 2, quad, 16) == 0 &&
                   mb_host_layer_upload_rgba(RLID, 2, 2, quad, 15) == 0 &&
                   mb_host_layer_upload_rgba(RLID, 2, 2, NULL, 16) == 0 &&
                   mb_host_layer_upload_rgba(RLID, 16385, 1, quad, 16) == 0;
    uint8_t back[16] = {0};
    int quad_ok = mb_host_layer_upload_rgba(RLID, 2, 2, quad, 16) == 1 &&
                  mb_host_layer_read_rgba(RLID, back, 16) == 16 && memcmp(back, quad, 16) == 0;
    // a resize whose new texture cannot be made returns 0 and leaves the 2x2 layer's pixels as they were
    const uint8_t wide[12] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12};
    mb_test_fail_layer_alloc(1);
    int kept_ok = mb_host_layer_upload_rgba(RLID, 3, 1, wide, 12) == 0;
    mb_test_fail_layer_alloc(0);
    memset(back, 0, sizeof back);
    kept_ok = kept_ok && mb_host_layer_read_rgba(RLID, back, 16) == 16 && memcmp(back, quad, 16) == 0;
    const uint8_t row3[12] = {10, 20, 30, 40, 0, 0, 128, 128, 200, 100, 50, 255};
    int resize_ok = mb_host_layer_upload_rgba(RLID, 3, 1, row3, 12) == 1 &&
                    mb_host_layer_read_rgba(RLID, back, 8) == 0 &&
                    mb_host_layer_read_rgba(RLID, back, 12) == 12 && memcmp(back, row3, 12) == 0;
    mb_host_layer_destroy(RLID);
    int gone_ok = mb_host_layer_read_rgba(RLID, back, 12) == 0;
    int v23b_ok = guard_ok && quad_ok && kept_ok && resize_ok && gone_ok;
    printf("  [%s] V23b-LayerUploadRGBA: guards=%d quad=%d kept=%d resize=%d gone=%d\n", v23b_ok ? "PASS" : "FAIL",
           guard_ok, quad_ok, kept_ok, resize_ok, gone_ok);
    ok &= v23b_ok;
  }
  {
    int tg = run_text_gamma_atlas_tests();
    if (tg < 0) return 0;
    ok &= tg;
  }

  // V17: 2D indexed mesh batch pass (mask_r MAX clipping + premul draw + multiply darkening)
  {
    const int MW = 64, MH = 64;
    // Left half quad [-1..0, -1..1] (verts 0..3), full quad [-1..1, -1..1] (verts 4..7),
    // top-left quad [-1..0, -1..0] (verts 8..11) in NDC (view = 0, 0, 1, 1; y negated in VS so -1 is top).
    const float verts[12 * 4] = {
      -1.0f, -1.0f, 0.0f, 0.0f,  0.0f, -1.0f, 1.0f, 0.0f, -1.0f,  1.0f, 0.0f, 1.0f,  0.0f,  1.0f, 1.0f, 1.0f,
      -1.0f, -1.0f, 0.0f, 0.0f,  1.0f, -1.0f, 1.0f, 0.0f, -1.0f,  1.0f, 0.0f, 1.0f,  1.0f,  1.0f, 1.0f, 1.0f,
      -1.0f, -1.0f, 0.0f, 0.0f,  0.0f, -1.0f, 1.0f, 0.0f, -1.0f,  0.0f, 0.0f, 1.0f,  0.0f,  0.0f, 1.0f, 1.0f,
    };
    const int32_t idx[6] = {0, 1, 2, 1, 3, 2};
    // Pass 1: write left-half solid mask into RED channel of layer 901
    const float mask_cmd[24] = {
      0.0f, 6.0f, 0.0f, 0.0f, 0.0f, 3.0f, 2.0f, 1.0f,
      0.0f, 0.0f, 1.0f, 1.0f,
      0.0f, 0.0f, 0.0f, 0.0f,
      0.0f, 0.0f, 0.0f, 0.0f,
      1.0f, 1.0f, 1.0f, 0.0f,
    };
    int m1 = mb_host_mesh_draw_batch(901, MW, MH, 1, verts, 12, idx, 6, mask_cmd, 1);
    // Pass 2: draw full quad tinted (0.2, 0.8, 0.4) masked by layer 901 RED, then multiply top-left by 0.5
    const float main_cmds[48] = {
      0.0f, 6.0f, 4.0f, 0.0f, (float)(MB_LAYER_TEX + 901), 0.0f, 0.0f, 1.0f,
      0.0f, 0.0f, 1.0f, 1.0f,
      1.0f, 0.0f, 0.0f, 0.0f,
      0.0f, 0.0f, 0.0f, 0.0f,
      0.2f, 0.8f, 0.4f, 0.0f,
      0.0f, 6.0f, 8.0f, 0.0f, 0.0f, 1.0f, 1.0f, 1.0f,
      0.0f, 0.0f, 1.0f, 1.0f,
      0.0f, 0.0f, 0.0f, 0.0f,
      0.0f, 0.0f, 0.0f, 0.0f,
      0.5f, 0.5f, 0.5f, 0.0f,
    };
    int m2 = mb_host_mesh_draw_batch(902, MW, MH, 1, verts, 12, idx, 6, main_cmds, 2);
    uint8_t px[MW * MH * 4];
    memset(px, 0, sizeof px);
    int rb = mb_host_layer_read_rgba(902, px, (int32_t)sizeof px);
    const uint8_t *p_tl = px + (16 * MW + 16) * 4;
    const uint8_t *p_bl = px + (48 * MW + 16) * 4;
    const uint8_t *p_rt = px + (32 * MW + 48) * 4;
    int v17_ok = m1 == 1 && m2 == 1 && rb == (MW * MH * 4) &&
                 abs((int)p_bl[0] - 51) <= 2 && abs((int)p_bl[1] - 204) <= 2 && abs((int)p_bl[2] - 102) <= 2 && p_bl[3] == 255 &&
                 abs((int)p_tl[0] - 26) <= 2 && abs((int)p_tl[1] - 102) <= 2 && abs((int)p_tl[2] - 51) <= 2 && p_tl[3] == 255 &&
                 p_rt[0] == 0 && p_rt[1] == 0 && p_rt[2] == 0 && p_rt[3] == 0;
    printf("  [%s] V17-MeshDrawBatch: bl=%d/%d/%d/%d tl=%d/%d/%d/%d rt=%d/%d/%d/%d\n",
           v17_ok ? "PASS" : "FAIL",
           p_bl[0], p_bl[1], p_bl[2], p_bl[3],
           p_tl[0], p_tl[1], p_tl[2], p_tl[3],
           p_rt[0], p_rt[1], p_rt[2], p_rt[3]);
    mb_host_layer_destroy(901);
    mb_host_layer_destroy(902);
    ok &= v17_ok;
  }

  // V18-GlassOverlayDamage: once on pass=2 with the tightest atlas (1024).
  if (pass == 2 && mb_atlas_size == 1024) ok &= run_v18_glass_overlay_damage();
  return ok;
}

// Lightweight 1-frame draw + pixel readback smoke for --pass1: confirms freshly D3DCompiled
// bytecode creates pipelines and renders non-empty pixels without duplicating the full WARP
// numerical suite that --pass2 runs against the exact same baked bytecode (verified 0-diff).
static int run_pass1_sanity_smoke(void) {
  const int W = 128, H = 96;
  uint8_t rgba[128 * 96 * 4];
  float inst[4 * INST_SIZE];
  int n = 0;
  push_inst(inst, &n, 0.0, 0.0, 64.0, 48.0, 0.0, 0.0, 0.0, 0.0,
            0.12, 0.45, 0.90, 1.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0);
  push_inst(inst, &n, 16.0, 12.0, 32.0, 24.0, 12.0, 6.0, 1.0, -16.0,
            1.0, 1.0, 1.0, 0.0, 1.0, 6.0, 0.0, 1.0, -1.0, 6.0, 0.0, 0.0);
  if (!render_rgba(inst, n, 0.95, 0.95, 0.96, 2.0, W, H, rgba)) {
    fprintf(stderr, "FAIL: pass1 1-frame sanity render_rgba failed\n");
    return 0;
  }
  const uint8_t *rect_px = &rgba[(8 * W + 8) * 4];     // logical (4, 4): blue rect outside glass
  const uint8_t *glass_px = &rgba[(48 * W + 64) * 4];  // logical (32, 24): center of glass capsule
  int rect_ok = rect_px[3] > 200 && (int)rect_px[2] > (int)rect_px[0] + 80;
  int glass_ok = glass_px[3] > 200 && memcmp(glass_px, rect_px, 3) != 0;
  if (!rect_ok || !glass_ok) {
    fprintf(stderr,
            "FAIL: pass1 1-frame sanity pixel check failed: rect=(%u,%u,%u,%u) glass=(%u,%u,%u,%u)\n",
            rect_px[0], rect_px[1], rect_px[2], rect_px[3],
            glass_px[0], glass_px[1], glass_px[2], glass_px[3]);
    return 0;
  }
  printf("  [PASS] pass1 1-frame sanity draw: rect=(%u,%u,%u,%u) glass=(%u,%u,%u,%u)\n",
         rect_px[0], rect_px[1], rect_px[2], rect_px[3],
         glass_px[0], glass_px[1], glass_px[2], glass_px[3]);
  return 1;
}

// Exercise both freshly compiled and baked shaders. Only the top changes curve, the left remains linear.
static int run_smooth_fades(void) {
  const int PW = 320, PH = 240, bytes = PW * PH * 4;
  static uint8_t linear[bytes], part[bytes], cold[bytes];
  if (!invar_win_offscreen_resize(160.0, 120.0, 2.0)) return 0;
  float frame[INST_SIZE] = {};
  frame[2] = 80.0f; frame[3] = 72.0f;
  frame[8] = frame[9] = frame[10] = frame[11] = 1.0f;
  frame[18] = 160.0f; frame[19] = 120.0f;
  frame[53] = frame[57] = 15.0f;
  invar_win_reset_canvas_kept();
  mb_host_render_dirty(0, 0, -1, -1);
  mb_render_present(frame, 1, 0, 0, 0);
  if (!invar_win_offscreen_read_rgba(linear, bytes)) return 0;
  frame[53] = -15.0f;
  mb_host_render_dirty(0, 0, 80, 16);
  mb_render_present(frame, 1, 0, 0, 0);
  int sw = 0, sh = 0;
  int parts = invar_win_last_part_rect(&sw, &sh);
  if (!invar_win_offscreen_read_rgba(part, bytes)) return 0;
  invar_win_reset_canvas_kept();
  mb_host_render_dirty(0, 0, -1, -1);
  mb_render_present(frame, 1, 0, 0, 0);
  if (!invar_win_offscreen_read_rgba(cold, bytes)) return 0;
  const int q1 = 4 * (7 * PW + 48), q3 = 4 * (22 * PW + 48), corner = 4 * (7 * PW + 7);
  int diff = 0;
  for (int i = 0; i < bytes; i += 4) {
    if (memcmp(part + i, cold + i, 4) != 0) diff++;
  }
  int ok = parts == 1 && sw > 0 && sw < PW && sh > 0 && sh < PH && diff == 0 &&
           abs(linear[q1] - 64) <= 1 && abs(linear[q3] - 191) <= 1 &&
           abs(part[q1] - 67) <= 1 && abs(part[q3] - 242) <= 1 && abs(part[corner] - 17) <= 1;
  printf("  [%s] smooth fades: linear=%d,%d smooth=%d,%d corner=%d scissor=%dx%d diff=%d/%d\n",
         ok ? "PASS" : "FAIL", linear[q1], linear[q3], part[q1], part[q3], part[corner], sw, sh, diff, PW * PH);

  // A picture (kind 4, its own pixel shader) fades smoothly on the same curve as a box, dithered alike: a white
  // picture is byte for byte the white box, its levels spread across a 16px row at a quarter, whole past the fade.
  static uint8_t box_px[bytes], pic_px[bytes];
  const int white_id = 412;
  float white[INST_SIZE] = {};
  white[2] = 8.0f; white[3] = 8.0f;
  white[8] = white[9] = white[10] = white[11] = 1.0f;
  white[18] = 8.0f; white[19] = 8.0f;
  float box[INST_SIZE] = {}, pic[INST_SIZE] = {};
  box[2] = pic[2] = 80.0f; box[3] = pic[3] = 72.0f;
  box[8] = box[9] = box[10] = box[11] = 1.0f;
  pic[8] = pic[9] = pic[10] = pic[11] = 1.0f;
  box[18] = pic[18] = 160.0f; box[19] = pic[19] = 120.0f;
  pic[5] = 4.0f;
  pic[14] = pic[15] = 1.0f;
  pic[20] = (float)(MB_LAYER_TEX + white_id);
  box[53] = pic[53] = -15.0f;
  auto draw_cold = [&](const float *inst, uint8_t *out) {
    invar_win_reset_canvas_kept();
    mb_host_render_dirty(0, 0, -1, -1);
    mb_render_present(inst, 1, 0, 0, 0);
    return invar_win_offscreen_read_rgba(out, bytes);
  };
  int pic_ok = mb_host_layer_render(white_id, 16, 16, 2.0, white, 1) == 1 && draw_cold(box, box_px) &&
               draw_cold(pic, pic_px);
  mb_host_layer_destroy(white_id);
  int pic_diff = 0, pic_lo = 255, pic_hi = 0, pic_whole = 1;
  for (int y = 0; y < 60; y++) {
    for (int x = 2; x < 158; x++) {
      const int i = 4 * (y * PW + x);
      const int d = abs((int)pic_px[i] - (int)box_px[i]);
      if (d > pic_diff) pic_diff = d;
      if (y >= 30 && pic_px[i] != 255) pic_whole = 0;
    }
  }
  for (int x = 32; x < 48; x++) {
    const int v = pic_px[4 * (7 * PW + x)];
    if (v < pic_lo) pic_lo = v;
    if (v > pic_hi) pic_hi = v;
  }
  pic_ok = pic_ok && pic_diff == 0 && pic_whole && pic_lo < pic_hi && pic_lo >= 65 && pic_hi <= 68;
  printf("  [%s] smooth picture fade: box_diff=%d quarter=%d..%d whole=%d\n",
         pic_ok ? "PASS" : "FAIL", pic_diff, pic_lo, pic_hi, pic_whole);
  ok = ok && pic_ok;

  // Progressive glass already eases the ramp. Force both the canvas and the blur cache cold on each draw.
  int n = 0;
  push_inst(frame, &n, 0.0, 0.0, 160.0, 80.0, 0.0, 5.0, 1.0, 8.0,
            1.0, 1.0, 1.0, 0.8, 0.0, 0.0, 0.0, 1.0, -1.0, 0.0, -1.0, 0.0);
  frame[54] = 80.0f;
  auto draw_glass = [&](float length, uint8_t *out) {
    frame[55] = length;
    invar_win_reset_canvas_kept();
    invar_win_glass_forget();
    mb_host_render_dirty(0, 0, -1, -1);
    mb_render_present(frame, n, 0, 0, 0);
    return invar_win_offscreen_read_rgba(out, bytes);
  };
  if (!draw_glass(80.0f, linear) || !draw_glass(-80.0f, cold)) return 0;
  const int top = linear[4 * (4 * PW + 160)], mid = linear[4 * (80 * PW + 160)];
  const int edge = linear[4 * (158 * PW + 160)];
  int glass_diff = 0;
  for (int i = 0; i < bytes; i += 4) {
    if (memcmp(linear + i, cold + i, 4) != 0) glass_diff++;
  }
  int glass_ok = top > 128 && mid > 5 && mid < top && edge <= 5 && glass_diff == 0;
  printf("  [%s] progressive glass: top=%d mid=%d edge=%d diff=%d/%d\n",
         glass_ok ? "PASS" : "FAIL", top, mid, edge, glass_diff, PW * PH);
  return ok && glass_ok;
}

// A soft scroll edge in a sheet cut round (its clip's corners 38) over a dim ground: its blur takes in nothing of the
// dim around the sheet (its capture's pixels outside the cut taken from inside it, contained.h), its corners as light
// as its middle, and still the blue below the edge it fades at (its capture reaching 2 blurs past it).
static int run_soft_edge_cut_round(void) {
  const int W = 800, H = 600;
  static uint8_t rgba[800 * 600 * 4];
  float inst[4 * INST_SIZE];
  int n = 0;
  push_inst(inst, &n, 0, 0, 400, 300, 0, 0, 0, 0, 0.3, 0.3, 0.3, 1, 0, 0, 0, 0, 0, 0, 0, 0);
  push_inst(inst, &n, 20, 20, 360, 280, 0, 0, 0, 0, 0.96, 0.96, 0.96, 1, 0, 0, 0, 0, 0, 0, 0, 0);
  inst[INST_SIZE + 36] = inst[INST_SIZE + 37] = 38.0f;
  push_inst(inst, &n, 150, 100, 100, 40, 0, 0, 0, 0, 0.2, 0.4, 1.0, 1, 0, 0, 0, 0, 0, 0, 0, 0);
  push_inst(inst, &n, 20, 20, 360, 80, 0, 5, 1.0, 32.0, 1, 1, 1, 0, 0, 0, 0, 1, -1, 0, -1, 0);
  float *g = inst + 3 * INST_SIZE;
  g[54] = 100.0f; g[55] = 50.0f;
  g[16] = 20.0f; g[17] = 20.0f; g[18] = 380.0f; g[19] = 300.0f;
  g[24] = g[25] = 38.0f;
  g[60] = 20.0f; g[61] = 20.0f; g[62] = 380.0f; g[63] = 300.0f;
  invar_win_glass_forget();
  if (!render_rgba(inst, n, 0.3, 0.3, 0.3, 2.0, W, H, rgba)) return 0;
  const uint8_t *corner = rgba + ((size_t)72 * W + 76) * 4, *middle = rgba + ((size_t)72 * W + 200) * 4;
  const uint8_t *halo = rgba + ((size_t)120 * W + 400) * 4;
  int corner_ok = abs((int)corner[0] - (int)middle[0]) <= 1 && abs((int)corner[1] - (int)middle[1]) <= 1 &&
                  abs((int)corner[2] - (int)middle[2]) <= 1;
  int halo_ok = (int)halo[2] - (int)halo[0] >= 4;
  printf("  [%s] soft edge cut round: corner=(%d,%d,%d) middle=(%d,%d,%d) halo B-R=%d\n",
         corner_ok && halo_ok ? "PASS" : "FAIL", corner[0], corner[1], corner[2], middle[0], middle[1], middle[2],
         (int)halo[2] - (int)halo[0]);
  return corner_ok && halo_ok;
}

static int run_liquid_specialization_parity(void) {
  // 1) Exact endpoint + adjacent float32 dispatch checks (matching Metal liquid_single_kind).
  float rows[11 * INST_SIZE] = {};
  for (int i = 0; i < 11; i++) rows[i * INST_SIZE + 5] = 6.0f;
  rows[0 * INST_SIZE + 11] = 0.0f;
  rows[1 * INST_SIZE + 11] = 0.102f;
  rows[2 * INST_SIZE + 11] = 0.104f;
  rows[3 * INST_SIZE + 11] = nextafterf(0.104f, 1.0f);
  rows[4 * INST_SIZE + 11] = 0.105f;
  rows[5 * INST_SIZE + 11] = nextafterf(0.106f, 0.0f);
  rows[6 * INST_SIZE + 11] = 0.106f;
  rows[7 * INST_SIZE + 11] = 0.20f;
  rows[8 * INST_SIZE + 11] = 0.404f;
  rows[9 * INST_SIZE + 11] = 0.404f; rows[9 * INST_SIZE + 23] = -1.0f;
  rows[10 * INST_SIZE + 11] = 0.0f;  rows[10 * INST_SIZE + 23] = -1.0f;
  int route_ok =
      invar_win_liquid_single_kind(rows, 0, 1) == 15 &&
      invar_win_liquid_single_kind(rows, 1, 2) == 15 &&
      invar_win_liquid_single_kind(rows, 2, 3) == 15 &&
      invar_win_liquid_single_kind(rows, 0, 3) == 15 &&
      invar_win_liquid_single_kind(rows, 3, 4) == 13 &&
      invar_win_liquid_single_kind(rows, 4, 5) == 13 &&
      invar_win_liquid_single_kind(rows, 5, 6) == 13 &&
      invar_win_liquid_single_kind(rows, 6, 7) == 14 &&
      invar_win_liquid_single_kind(rows, 7, 8) == 14 &&
      invar_win_liquid_single_kind(rows, 8, 9) == 14 &&
      invar_win_liquid_single_kind(rows, 6, 9) == 14 &&
      invar_win_liquid_single_kind(rows, 0, 9) == 13 &&
      invar_win_liquid_single_kind(rows, 9, 10) == 13 &&
      invar_win_liquid_single_kind(rows, 10, 11) == 13;

  // 2) WARP 0-LSB pixel parity: specialized (kps[15], kps[14], kps[6]) vs kps[13] and uber ps.
  const double W = 240.0, H = 200.0, sc = 2.0;
  const int PW = 480, PH = 400, bytes = PW * PH * 4;
  uint8_t *px_spec = (uint8_t *)malloc(bytes);
  uint8_t *px_s13 = (uint8_t *)malloc(bytes);
  uint8_t *px_uber = (uint8_t *)malloc(bytes);
  if (!px_spec || !px_s13 || !px_uber) {
    free(px_spec); free(px_s13); free(px_uber);
    return 0;
  }
  float scene[10 * INST_SIZE] = {};
  int sn = 0;
  // High-chroma background bands so refraction, spotlight, rim, and merged tab glint differences stand out.
  push_inst(scene, &sn, 0, 0, W, H, 0, 0, 0, 0, 0.96, 0.96, 0.98, 1.0, 0, 0, 0, 0, 0, 0, 0, 0);
  push_inst(scene, &sn, 0, 10, W, 90, 0, 0, 0, 0, 0.92, 0.28, 0.14, 1.0, 0, 0, 0, 0, 0, 0, 0, 0);
  push_inst(scene, &sn, 72, 0, 36, H, 0, 0, 0, 0, 0.12, 0.30, 0.85, 1.0, 0, 0, 0, 0, 0, 0, 0, 0);
  // (a) Clear lifted tab droplet (a=0.0, blur=-18, pad_z=0.18 -> kps[15])
  push_inst(scene, &sn, 10, 12, 100, 50, 25, 6, 1.0, -18.0, 1.0, 1.0, 1.0, 0.0, 0.7, 10.0, 0.0, 1.0, -101, 0.0, 0.18, 0.0);
  // (b) Clear veil with negative adaptive+spotlight c2.z (a=0.102, spot at center (50,25) -> kps[15])
  // qx=(50+256)*2=612, qy=(25+256)*2=562 -> q=612*4096+562=2507314 -> c2.z = -(q+2) = -2507316
  push_inst(scene, &sn, 124, 12, 100, 50, 20, 6, 1.0, 2.0, 1.0, 1.0, 1.0, 0.102, 0.6, 8.0, -2507316.0, 1.0, -102, 0.0, 0.0, 0.0);
  // (c) Regular transition (a=0.20 -> kps[14]) + Regular standard (a=0.404 -> kps[14])
  push_inst(scene, &sn, 10, 74, 100, 48, 20, 6, 1.0, 4.0, 1.0, 1.0, 1.0, 0.20, 0.6, 8.0, 0.0, 1.0, -103, 0.0, 0.0, 0.0);
  push_inst(scene, &sn, 124, 74, 100, 48, 20, 6, 1.0, 6.0, 1.0, 1.0, 1.0, 0.404, 0.6, 10.0, 0.0, 1.0, -104, 0.0, 0.0, 0.0);
  // (d) Merged clear tab (pad_w=12, a=0.0, blur=-64 (dropRole=4), pad_z=0.16, c2.x=1.0 -> kps[6])
  push_inst(scene, &sn, 14, 134, 96, 48, 24, 6, 1.0, -64.0, 1.0, 1.0, 1.0, 0.0, 1.0, 10.0, 0.0, 1.0, -105, 0.0, 0.16, 12.0);
  push_inst(scene, &sn, 104, 134, 96, 48, 24, 6, 1.0, -64.0, 1.0, 1.0, 1.0, 0.0, 1.0, 10.0, 0.0, 1.0, -105, 0.0, 0.16, 12.0);
  for (int i = 0; i < sn; i++) {
    scene[i * INST_SIZE + 18] = (float)W;
    scene[i * INST_SIZE + 19] = (float)H;
  }

  auto render_mode = [&](int mode, uint8_t *out) {
    // Reset blur pyramid (lv_w/lv_h via glass_free) and adaptive state identically per mode so every pass starts clean.
    if (!invar_win_offscreen_resize(W, H, sc)) return 0;
    invar_win_set_liquid_ps_override(mode);
    mb_host_render_dirty(0, 0, -1, -1);
    mb_render_present(scene, sn, 0.96, 0.96, 0.98);
    int r_ok = invar_win_offscreen_read_rgba(out, bytes);
    invar_win_set_liquid_ps_override(0);
    return r_ok;
  };
  int rd_ok = render_mode(0, px_spec) && render_mode(1, px_s13) && render_mode(2, px_uber);
  int max_d13 = 0, max_du = 0, cnt13 = 0, cntu = 0;
  int fx13 = -1, fy13 = -1, fxu = -1, fyu = -1;
  if (rd_ok) {
    for (int y = 0; y < PH; y++) {
      for (int x = 0; x < PW; x++) {
        int off = (y * PW + x) * 4;
        int pd1 = 0, pd2 = 0;
        for (int c = 0; c < 4; c++) {
          int d1 = abs((int)px_spec[off + c] - (int)px_s13[off + c]);
          int d2 = abs((int)px_spec[off + c] - (int)px_uber[off + c]);
          if (d1 > pd1) pd1 = d1;
          if (d2 > pd2) pd2 = d2;
        }
        if (pd1 > 0) { cnt13++; if (fx13 < 0) { fx13 = x; fy13 = y; } }
        if (pd2 > 0) { cntu++;  if (fxu  < 0) { fxu  = x; fyu  = y; } }
        if (pd1 > max_d13) max_d13 = pd1;
        if (pd2 > max_du) max_du = pd2;
      }
    }
    if (max_d13 > 0 || max_du > 0) {
      if (fx13 >= 0) {
        int o = (fy13 * PW + fx13) * 4;
        printf("    first diff13 at px(%d,%d) pt(%.1f,%.1f): spec=(%d,%d,%d,%d) s13=(%d,%d,%d,%d) cnt=%d\n",
               fx13, fy13, fx13 / sc, fy13 / sc,
               px_spec[o], px_spec[o+1], px_spec[o+2], px_spec[o+3],
               px_s13[o], px_s13[o+1], px_s13[o+2], px_s13[o+3], cnt13);
      }
      if (fxu >= 0) {
        int o = (fyu * PW + fxu) * 4;
        printf("    first diff_uber at px(%d,%d) pt(%.1f,%.1f): spec=(%d,%d,%d,%d) uber=(%d,%d,%d,%d) cnt=%d\n",
               fxu, fyu, fxu / sc, fyu / sc,
               px_spec[o], px_spec[o+1], px_spec[o+2], px_spec[o+3],
               px_uber[o], px_uber[o+1], px_uber[o+2], px_uber[o+3], cntu);
      }
    }
  }
  // 3) Non-capture (tid=0, pad_w=0) single clear tab droplet must route to general ps (not merged kps[6]).
  float nc_scene[5 * INST_SIZE] = {};
  int ncn = 0;
  push_inst(nc_scene, &ncn, 0, 0, W, H, 0, 0, 0, 0, 0.96, 0.96, 0.98, 1.0, 0, 0, 0, 0, 0, 0, 0, 0);
  push_inst(nc_scene, &ncn, 0, 10, W, 90, 0, 0, 0, 0, 0.92, 0.28, 0.14, 1.0, 0, 0, 0, 0, 0, 0, 0, 0);
  push_inst(nc_scene, &ncn, 72, 0, 36, H, 0, 0, 0, 0, 0.12, 0.30, 0.85, 1.0, 0, 0, 0, 0, 0, 0, 0, 0);
  // Seed backdrop capture covering the canvas, then draw a non-capture (tid=0) single clear tab droplet over it.
  push_inst(nc_scene, &ncn, 0, 0, W, H, 0, 6, 1.0, 0.0, 1.0, 1.0, 1.0, 0.0, 0.0, 0.0, 0.0, 1.0, -110, 0.0, 0.0, 0.0);
  push_inst(nc_scene, &ncn, 20, 14, 96, 48, 24, 6, 1.0, -64.0, 1.0, 1.0, 1.0, 0.0, 1.0, 10.0, 0.0, 1.0, 0.0, 9.0, 0.16, 0.0);
  for (int i = 0; i < ncn; i++) {
    nc_scene[i * INST_SIZE + 18] = (float)W;
    nc_scene[i * INST_SIZE + 19] = (float)H;
  }
  auto render_nc = [&](int mode, uint8_t *out) {
    if (!invar_win_offscreen_resize(W, H, sc)) return 0;
    invar_win_set_liquid_ps_override(mode);
    mb_host_render_dirty(0, 0, -1, -1);
    mb_render_present(nc_scene, ncn, 0.96, 0.96, 0.98);
    int r_ok = invar_win_offscreen_read_rgba(out, bytes);
    invar_win_set_liquid_ps_override(0);
    return r_ok;
  };
  int nc_rd_ok = render_nc(0, px_spec) && render_nc(2, px_uber) && render_nc(3, px_s13);
  int nc_du = 0, nc_dk6 = 0;
  if (nc_rd_ok) {
    for (int i = 0; i < bytes; i++) {
      int du = abs((int)px_spec[i] - (int)px_uber[i]);
      int dk6 = abs((int)px_spec[i] - (int)px_s13[i]);
      if (du > nc_du) nc_du = du;
      if (dk6 > nc_dk6) nc_dk6 = dk6;
    }
  }
  free(px_spec); free(px_s13); free(px_uber);
  int ok = route_ok && rd_ok && max_d13 == 0 && max_du == 0 && nc_rd_ok && nc_du == 0 && nc_dk6 > 0;
  printf("  [%s] liquid specialization parity (clear+spot, reg, merged/non-capture clear tab): route=%d diff13=%d(%dpx) diff_uber=%d(%dpx) nc_uber=%d nc_vs_k6=%d\n",
         ok ? "PASS" : "FAIL", route_ok, max_d13, cnt13, max_du, cntu, nc_du, nc_dk6);
  return ok;
}

static int check_rgba_near(const char *label, const uint8_t got[4], int er, int eg, int eb, int ea) {
  int dr = abs((int)got[0] - er);
  int dg = abs((int)got[1] - eg);
  int db = abs((int)got[2] - eb);
  int da = abs((int)got[3] - ea);
  if (dr <= 2 && dg <= 2 && db <= 2 && da <= 2) return 1;
  fprintf(stderr, "FAIL: shader_target_mips %s got=(%u,%u,%u,%u) want=(%d,%d,%d,%d)\n",
          label, got[0], got[1], got[2], got[3], er, eg, eb, ea);
  return 0;
}

// Verifies custom shader mip generation on BGRA8 and RGBA16F targets and non-mip HDR capture.
// The 16x16 stripe pattern sets R to 1-texel columns, G to 2-texel columns, B to a 1x1 checkerboard.
// Sampling at uv=(8.5/16, 8.5/16) hits texel (8,8) at LOD 0 -> (255,255,255,255); at LOD 1 (8x8)
// it lands at 4.25, blending block 3 (G=0) and block 4 (G=1) with weights 0.25/0.75 while R and B
// average to 0.5 -> (128,191,128,255); at LOD 2 (4x4) all RGB channels average to 0.5 -> (128,128,128,255).
// For capture_source with gain=0.5, linear RGB is scaled and clamped to [0,1] then sRGB-encoded:
// (2.0, 0.5, -1.0) -> (1.0, 0.25, 0.0) -> (255, 137, 0, 255); (0.0, 0.5, -1.0) -> (0, 137, 0, 255).
static int run_shader_target_mips(void) {
  int ok = 1;
  constexpr int src_f8 = 4000040, src_f16 = 4000041, out_l = 4000044;
  constexpr int cap_m0 = 4000043;
  const char *stripes =
      "float4 invar_frag(float2 uv) {"
      "  float tx = floor(uv.x * 16.0);"
      "  float ty = floor(uv.y * 16.0);"
      "  float r = (invar_mod(tx, 2.0) < 0.5) ? 1.0 : 0.0;"
      "  float g = (invar_mod(floor(tx * 0.5), 2.0) < 0.5) ? 1.0 : 0.0;"
      "  float b = (invar_mod(tx + ty, 2.0) < 0.5) ? 1.0 : 0.0;"
      "  return float4(r, g, b, 1.0);"
      "}";
  const char *sample_lod =
      "float4 invar_frag(float2 uv) {"
      "  return invar_tex0_lod(float2(8.5 / 16.0, 8.5 / 16.0), invar_u(0).x);"
      "}";
  if (!mb_host_shader_create(41, "", "", stripes)) {
    fprintf(stderr, "FAIL: shader_target_mips create shader 41\n");
    ok = 0;
  }
  if (!mb_host_shader_create(42, "", "", sample_lod)) {
    fprintf(stderr, "FAIL: shader_target_mips create shader 42\n");
    ok = 0;
  }
  if (!mb_host_shader_run(41, src_f8, 16, 16, NULL, 0, NULL, 0, 2)) {
    fprintf(stderr, "FAIL: shader_target_mips run stripes BGRA8\n");
    ok = 0;
  }
  if (!mb_host_shader_run(41, src_f16, 16, 16, NULL, 0, NULL, 0, 3)) {
    fprintf(stderr, "FAIL: shader_target_mips run stripes RGBA16F\n");
    ok = 0;
  }
  static const int want[3][4] = {
      {255, 255, 255, 255},
      {128, 191, 128, 255},
      {128, 128, 128, 255},
  };
  uint8_t px[4] = {};
  int32_t in_f8[1] = {MB_LAYER_TEX + src_f8};
  int32_t in_f16[1] = {MB_LAYER_TEX + src_f16};
  for (int lod = 0; lod <= 2; ++lod) {
    double u[4] = {(double)lod, 0.0, 0.0, 0.0};
    char label[32];
    snprintf(label, sizeof(label), "BGRA8 lod=%d", lod);
    if (!mb_host_shader_run(42, out_l, 1, 1, u, 4, in_f8, 1, 0) ||
        mb_host_layer_read_rgba(out_l, px, 4) != 4) {
      fprintf(stderr, "FAIL: shader_target_mips %s run/read\n", label);
      ok = 0;
    } else {
      ok &= check_rgba_near(label, px, want[lod][0], want[lod][1], want[lod][2], want[lod][3]);
    }
  }
  for (int lod = 0; lod <= 2; ++lod) {
    double u[4] = {(double)lod, 0.0, 0.0, 0.0};
    char label[32];
    snprintf(label, sizeof(label), "RGBA16F lod=%d", lod);
    if (!mb_host_shader_run(42, out_l, 1, 1, u, 4, in_f16, 1, 0) ||
        mb_host_layer_read_rgba(out_l, px, 4) != 4) {
      fprintf(stderr, "FAIL: shader_target_mips %s run/read\n", label);
      ok = 0;
    } else {
      ok &= check_rgba_near(label, px, want[lod][0], want[lod][1], want[lod][2], want[lod][3]);
    }
  }

  ID3D11Device *dev = static_cast<ID3D11Device *>(mb_render_device());
  uint16_t hdr[4 * 4 * 4];
  for (int y = 0; y < 4; ++y) {
    for (int x = 0; x < 4; ++x) {
      int i = (y * 4 + x) * 4;
      hdr[i + 0] = (x < 2) ? 0x4000 : 0x0000;  // 2.0 or 0.0
      hdr[i + 1] = (y < 2) ? 0x3800 : 0x0000;  // 0.5 or 0.0
      hdr[i + 2] = 0xbc00;                     // -1.0
      hdr[i + 3] = 0x3c00;                     // 1.0
    }
  }
  D3D11_TEXTURE2D_DESC td = {};
  td.Width = 4;
  td.Height = 4;
  td.MipLevels = 1;
  td.ArraySize = 1;
  td.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
  td.SampleDesc.Count = 1;
  td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
  D3D11_SUBRESOURCE_DATA sd = {hdr, 4 * 4 * sizeof(uint16_t), 0};
  ID3D11Texture2D *tex = NULL;
  ID3D11ShaderResourceView *srv = NULL;
  if (dev && SUCCEEDED(dev->CreateTexture2D(&td, &sd, &tex)) &&
      SUCCEEDED(dev->CreateShaderResourceView(tex, NULL, &srv))) {
    int rc0 = mb_render_capture_frame(cap_m0, 4, 4, 0, 0.5, srv);
    uint8_t c0[64] = {};
    int n0 = mb_host_layer_read_rgba(cap_m0, c0, 64);
    if (rc0 != 1 || n0 != 64) {
      fprintf(stderr, "FAIL: shader_target_mips capture_mips0 rc=%d bytes=%d want=(1,64)\n", rc0, n0);
      ok = 0;
    } else {
      ok &= check_rgba_near("capture_mips0 p0", c0, 255, 137, 0, 255);
      ok &= check_rgba_near("capture_mips0 p3", c0 + 12, 0, 137, 0, 255);
    }
  } else {
    fprintf(stderr, "FAIL: shader_target_mips create HDR capture source\n");
    ok = 0;
  }
  if (srv) srv->Release();
  if (tex) tex->Release();
  mb_host_shader_destroy(41);
  mb_host_shader_destroy(42);
  mb_host_layer_destroy(src_f8);
  mb_host_layer_destroy(src_f16);
  mb_host_layer_destroy(cap_m0);
  mb_host_layer_destroy(out_l);
  return ok;
}

static void mesh_scene_fill_cmd(float *c, int io, int ic, int bv, int t0, int t1, int bm, int sm, float alpha,
                                float s1r, float s1g, float s1b, float s1a,
                                float s2r, float s2g, float s2b, float s2a,
                                float tr, float tg, float tb) {
  memset(c, 0, 24 * sizeof(float));
  c[0] = (float)io; c[1] = (float)ic; c[2] = (float)bv;
  c[3] = (float)t0; c[4] = (float)t1; c[5] = (float)bm; c[6] = (float)sm; c[7] = alpha;
  c[8] = 8.0f; c[9] = 8.0f; c[10] = 1.0f / 8.0f; c[11] = 1.0f / 8.0f;
  c[12] = s1r; c[13] = s1g; c[14] = s1b; c[15] = s1a;
  c[16] = s2r; c[17] = s2g; c[18] = s2b; c[19] = s2a;
  c[20] = tr;  c[21] = tg;  c[22] = tb;  c[23] = 0.0f;
}

static int check_mesh_rgba(const char *label, const uint8_t got[4], int er, int eg, int eb, int ea) {
  int dr = abs((int)got[0] - er);
  int dg = abs((int)got[1] - eg);
  int db = abs((int)got[2] - eb);
  int da = abs((int)got[3] - ea);
  if (dr <= 2 && dg <= 2 && db <= 2 && da <= 2) return 1;
  fprintf(stderr, "FAIL: mesh_batch_scenes %s got=(%u,%u,%u,%u) want=(%d,%d,%d,%d)\n",
          label, got[0], got[1], got[2], got[3], er, eg, eb, ea);
  return 0;
}

static void print_mesh_scene_line(int idx, const char *name, const uint8_t px[1024]) {
  uint64_t h = 0xcbf29ce484222325ULL;
  for (int k = 0; k < 1024; ++k) {
    h ^= (uint64_t)px[k];
    h *= 0x100000001b3ULL;
  }
  printf("mesh-scene %d %s fnv1a64=%016llx rgba=", idx, name, (unsigned long long)h);
  for (int k = 0; k < 1024; ++k) printf("%02x", px[k]);
  printf("\n");
}

static int check_mesh_flat_rgba(int idx, const char *name, const uint8_t px[1024],
                                int er, int eg, int eb, int ea) {
  for (int k = 0; k < 256; ++k) {
    const uint8_t *p = px + k * 4;
    if (abs((int)p[0] - er) > 2 || abs((int)p[1] - eg) > 2 ||
        abs((int)p[2] - eb) > 2 || abs((int)p[3] - ea) > 2) {
      fprintf(stderr, "FAIL: mesh_batch_scenes %d %s px(%d,%d) got=(%u,%u,%u,%u) want=(%d,%d,%d,%d)\n",
              idx, name, k % 16, k / 16, p[0], p[1], p[2], p[3], er, eg, eb, ea);
      return 0;
    }
  }
  return 1;
}

static int run_mesh_batch_scenes(void) {
  int ok = 1;
  constexpr int sh0 = 43, sh1 = 44;
  constexpr int src_l0 = 4000301, src_l1 = 4000302, dst_base = 4000310, miss_l = 4000399;
  constexpr int grow_l = 4000320, img_l = 4000321, stream_l = 4000322;
  const char *src0 = "float4 invar_frag(float2 uv) { return float4(uv.x * 0.8f, uv.y * 0.8f, (1.0f - uv.x) * 0.6f, 0.8f); }";
  const char *src1 = "float4 invar_frag(float2 uv) { return float4(uv.x, 1.0f - uv.y, 0.5f, 0.25f + 0.75f * uv.y); }";
  if (!mb_host_shader_create(sh0, "", "", src0)) {
    fprintf(stderr, "FAIL: mesh_batch_scenes create shader %d\n", sh0);
    ok = 0;
  }
  if (!mb_host_shader_create(sh1, "", "", src1)) {
    fprintf(stderr, "FAIL: mesh_batch_scenes create shader %d\n", sh1);
    ok = 0;
  }
  if (!mb_host_shader_run(sh0, src_l0, 16, 16, NULL, 0, NULL, 0, 0)) {
    fprintf(stderr, "FAIL: mesh_batch_scenes run shader %d\n", sh0);
    ok = 0;
  }
  if (!mb_host_shader_run(sh1, src_l1, 16, 16, NULL, 0, NULL, 0, 0)) {
    fprintf(stderr, "FAIL: mesh_batch_scenes run shader %d\n", sh1);
    ok = 0;
  }

  const float verts[8 * 4] = {
      0.0f,  0.0f,  0.0f, 0.0f,
      16.0f, 0.0f,  1.0f, 0.0f,
      16.0f, 16.0f, 1.0f, 1.0f,
      0.0f,  16.0f, 0.0f, 1.0f,
      1.0f,  2.0f,  0.05f, 0.1f,
      15.0f, 1.0f,  0.95f, 0.05f,
      14.0f, 15.0f, 0.9f,  0.95f,
      2.0f,  14.0f, 0.1f,  0.9f,
  };
  const int32_t indices[12] = {0, 1, 2, 0, 2, 3, 0, 1, 2, 0, 2, 3};
  const int s0 = MB_LAYER_TEX + src_l0;
  const int s1 = MB_LAYER_TEX + src_l1;
  const int smiss = MB_LAYER_TEX + miss_l;
  const struct {
    const char *name;
    int t0, t1, bm, sm;
    float alpha;
    float s1[4], s2[4], tint[3];
  } cases[10] = {
      {"bm0_sm0_tex0",        s0,    0,  0, 0, 0.85f, {0,0,0,0}, {0,0,0,0}, {0.9f, 0.8f, 1.0f}},
      {"bm0_sm0_dual",        s0,    s1, 0, 0, 0.9f,  {1,0,0,0}, {0,1,0,0}, {1.0f, 0.95f, 0.85f}},
      {"bm1_sm1_mul",         s0,    s1, 1, 1, 0.8f,  {0,0,1,0}, {0,0,0,0}, {0.9f, 0.85f, 0.8f}},
      {"bm2_sm0_add",         s0,    0,  2, 0, 0.7f,  {0,0,0,0}, {0,0,0,0}, {0.6f, 0.7f, 0.8f}},
      {"bm3_sm2_mask_r",      s0,    0,  3, 2, 0.9f,  {0,0,0,0}, {0,0,0,0}, {1.0f, 1.0f, 1.0f}},
      {"bm4_sm2_mask_g",      s0,    0,  4, 2, 0.8f,  {0,0,0,0}, {0,0,0,0}, {1.0f, 1.0f, 1.0f}},
      {"bm5_sm2_mask_b",      s0,    0,  5, 2, 0.7f,  {0,0,0,0}, {0,0,0,0}, {1.0f, 1.0f, 1.0f}},
      {"bm6_sm2_mask_a",      s0,    0,  6, 2, 0.95f, {0,0,0,0}, {0,0,0,0}, {1.0f, 1.0f, 1.0f}},
      {"bm0_sm1_notex",       0,     0,  0, 1, 0.5f,  {0,0,0,0}, {0,0,0,0}, {0.8f, 0.4f, 0.2f}},
      {"bm0_sm1_missing_src", smiss, 0,  0, 1, 0.9f,  {0,0,0,0}, {0,0,0,0}, {1.0f, 1.0f, 1.0f}},
  };
  static const int corners[4][2] = {{0, 0}, {15, 0}, {0, 15}, {15, 15}};
  static const int want_center[10][4] = {
      {100, 94,  84,  214},
      {67,  75,  75,  151},
      {43,  53,  58,  128},
      {97,  116, 116, 255},
      {184, 64,  76,  128},
      {51,  163, 76,  128},
      {51,  64,  143, 128},
      {51,  64,  76,  194},
      {230, 178, 153, 255},
      {255, 255, 255, 255},
  };

  for (int ci = 0; ci < 10; ++ci) {
    float cmds[2 * 24];
    mesh_scene_fill_cmd(cmds, 0, 6, 0, 0, 0, 0, 0, 0.5f, 0,0,0,0, 0,0,0,0, 0.4f, 0.5f, 0.6f);
    mesh_scene_fill_cmd(cmds + 24, 6, 6, 4, cases[ci].t0, cases[ci].t1, cases[ci].bm, cases[ci].sm, cases[ci].alpha,
                        cases[ci].s1[0], cases[ci].s1[1], cases[ci].s1[2], cases[ci].s1[3],
                        cases[ci].s2[0], cases[ci].s2[1], cases[ci].s2[2], cases[ci].s2[3],
                        cases[ci].tint[0], cases[ci].tint[1], cases[ci].tint[2]);
    int target_id = dst_base + ci;
    int rc = mb_host_mesh_draw_batch(target_id, 16, 16, 1, verts, 8, indices, 12, cmds, 2);
    uint8_t px[16 * 16 * 4];
    memset(px, 0, sizeof(px));
    int nb = mb_host_layer_read_rgba(target_id, px, (int32_t)sizeof(px));
    if (rc != 1 || nb != 1024) {
      fprintf(stderr, "FAIL: mesh_batch_scenes %d %s rc=%d bytes=%d want=(1,1024)\n",
              ci, cases[ci].name, rc, nb);
      ok = 0;
      continue;
    }
    print_mesh_scene_line(ci, cases[ci].name, px);
    for (int c = 0; c < 4; ++c) {
      const uint8_t *p = px + (corners[c][1] * 16 + corners[c][0]) * 4;
      char label[64];
      snprintf(label, sizeof(label), "%d_%s_corner_%d_%d", ci, cases[ci].name, corners[c][0], corners[c][1]);
      ok &= check_mesh_rgba(label, p, 51, 64, 77, 128);
    }
    const uint8_t *center = px + (8 * 16 + 8) * 4;
    char clabel[64];
    snprintf(clabel, sizeof(clabel), "%d_%s_center", ci, cases[ci].name);
    ok &= check_mesh_rgba(clabel, center, want_center[ci][0], want_center[ci][1], want_center[ci][2], want_center[ci][3]);
  }

  // Scenes 10-12: dynamic VB/IB growth (> 65536 VB bytes, > 32768 IB bytes) and reuse.
  {
    float quad_cmd[24];
    mesh_scene_fill_cmd(quad_cmd, 0, 6, 0, 0, 0, 0, 0, 0.5f, 0,0,0,0, 0,0,0,0, 0.4f, 0.5f, 0.6f);
    uint8_t px[16 * 16 * 4];
    memset(px, 0, sizeof(px));
    int rc10 = mb_host_mesh_draw_batch(grow_l, 16, 16, 1, verts, 4, indices, 6, quad_cmd, 1);
    int nb10 = mb_host_layer_read_rgba(grow_l, px, (int32_t)sizeof(px));
    if (rc10 != 1 || nb10 != 1024) {
      fprintf(stderr, "FAIL: mesh_batch_scenes 10 grow_small_a rc=%d bytes=%d want=(1,1024)\n", rc10, nb10);
      ok = 0;
    } else {
      print_mesh_scene_line(10, "grow_small_a", px);
      ok &= check_mesh_flat_rgba(10, "grow_small_a", px, 51, 64, 77, 128);
    }

    const int grid = 72;
    const int n_gv = (grid + 1) * (grid + 1);
    const int n_gi = grid * grid * 6;
    float *gverts = (float *)malloc((size_t)n_gv * 4 * sizeof(float));
    int32_t *gidx = (int32_t *)malloc((size_t)n_gi * sizeof(int32_t));
    if (!gverts || !gidx) {
      fprintf(stderr, "FAIL: mesh_batch_scenes 11 grow_large alloc\n");
      ok = 0;
    } else {
      for (int gy = 0; gy <= grid; ++gy) {
        for (int gx = 0; gx <= grid; ++gx) {
          int vi = gy * (grid + 1) + gx;
          float u = (float)gx / (float)grid;
          float v = (float)gy / (float)grid;
          gverts[vi * 4 + 0] = u * 16.0f;
          gverts[vi * 4 + 1] = v * 16.0f;
          gverts[vi * 4 + 2] = u;
          gverts[vi * 4 + 3] = v;
        }
      }
      int ii = 0;
      for (int gy = 0; gy < grid; ++gy) {
        for (int gx = 0; gx < grid; ++gx) {
          int v00 = gy * (grid + 1) + gx;
          int v10 = v00 + 1;
          int v01 = v00 + (grid + 1);
          int v11 = v01 + 1;
          gidx[ii++] = v00; gidx[ii++] = v10; gidx[ii++] = v11;
          gidx[ii++] = v00; gidx[ii++] = v11; gidx[ii++] = v01;
        }
      }
      float large_cmd[24];
      mesh_scene_fill_cmd(large_cmd, 0, n_gi, 0, 0, 0, 0, 0, 1.0f, 0,0,0,0, 0,0,0,0, 0.8f, 0.4f, 0.2f);
      memset(px, 0, sizeof(px));
      int rc11 = mb_host_mesh_draw_batch(grow_l, 16, 16, 1, gverts, n_gv, gidx, n_gi, large_cmd, 1);
      int nb11 = mb_host_layer_read_rgba(grow_l, px, (int32_t)sizeof(px));
      if (rc11 != 1 || nb11 != 1024) {
        fprintf(stderr, "FAIL: mesh_batch_scenes 11 grow_large rc=%d bytes=%d want=(1,1024)\n", rc11, nb11);
        ok = 0;
      } else {
        print_mesh_scene_line(11, "grow_large", px);
        ok &= check_mesh_flat_rgba(11, "grow_large", px, 204, 102, 51, 255);
      }
    }
    free(gverts);
    free(gidx);

    memset(px, 0, sizeof(px));
    int rc12 = mb_host_mesh_draw_batch(grow_l, 16, 16, 1, verts, 4, indices, 6, quad_cmd, 1);
    int nb12 = mb_host_layer_read_rgba(grow_l, px, (int32_t)sizeof(px));
    if (rc12 != 1 || nb12 != 1024) {
      fprintf(stderr, "FAIL: mesh_batch_scenes 12 grow_small_b rc=%d bytes=%d want=(1,1024)\n", rc12, nb12);
      ok = 0;
    } else {
      print_mesh_scene_line(12, "grow_small_b", px);
      ok &= check_mesh_flat_rgba(12, "grow_small_b", px, 51, 64, 77, 128);
    }
  }

  // Scenes 13-14: image (t0 = 1) and stream (t0 = MB_STREAM_TEX + 1) SRV resolve branches.
  {
    ID3D11Device *dev = static_cast<ID3D11Device *>(mb_render_device());
    ID3D11ShaderResourceView *saved_pic = g_test_pic_srv;
    ID3D11ShaderResourceView *saved_stream = g_test_stream_srv;
    ID3D11Texture2D *pic_tex = NULL, *stream_tex = NULL;
    ID3D11ShaderResourceView *pic_srv = NULL, *stream_srv = NULL;
    uint8_t pic_bgra[16 * 16 * 4];
    uint8_t stream_bgra[16 * 16 * 4];
    for (int k = 0; k < 256; ++k) {
      pic_bgra[k * 4 + 0] = 100; pic_bgra[k * 4 + 1] = 180; pic_bgra[k * 4 + 2] = 60;  pic_bgra[k * 4 + 3] = 255;
      stream_bgra[k * 4 + 0] = 220; stream_bgra[k * 4 + 1] = 90; stream_bgra[k * 4 + 2] = 170; stream_bgra[k * 4 + 3] = 255;
    }
    D3D11_TEXTURE2D_DESC td = {};
    td.Width = 16;
    td.Height = 16;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA sd_pic = {pic_bgra, 16 * 4, 0};
    D3D11_SUBRESOURCE_DATA sd_stream = {stream_bgra, 16 * 4, 0};
    if (!dev ||
        FAILED(dev->CreateTexture2D(&td, &sd_pic, &pic_tex)) ||
        FAILED(dev->CreateShaderResourceView(pic_tex, NULL, &pic_srv)) ||
        FAILED(dev->CreateTexture2D(&td, &sd_stream, &stream_tex)) ||
        FAILED(dev->CreateShaderResourceView(stream_tex, NULL, &stream_srv))) {
      fprintf(stderr, "FAIL: mesh_batch_scenes create image/stream test textures\n");
      ok = 0;
    } else {
      g_test_pic_srv = pic_srv;
      g_test_stream_srv = stream_srv;
      const struct {
        int idx;
        const char *name;
        int target_id;
        int t0;
        int cr, cg, cb, ca;
      } ext_cases[2] = {
          {13, "img_input",    img_l,    1,                 60,  180, 100, 255},
          {14, "stream_input", stream_l, MB_STREAM_TEX + 1, 170, 90,  220, 255},
      };
      for (int ei = 0; ei < 2; ++ei) {
        float cmds[2 * 24];
        mesh_scene_fill_cmd(cmds, 0, 6, 0, 0, 0, 0, 0, 0.5f, 0,0,0,0, 0,0,0,0, 0.4f, 0.5f, 0.6f);
        mesh_scene_fill_cmd(cmds + 24, 6, 6, 4, ext_cases[ei].t0, 0, 0, 0, 1.0f,
                            0,0,0,0, 0,0,0,0, 1.0f, 1.0f, 1.0f);
        int rc = mb_host_mesh_draw_batch(ext_cases[ei].target_id, 16, 16, 1, verts, 8, indices, 12, cmds, 2);
        uint8_t px[16 * 16 * 4];
        memset(px, 0, sizeof(px));
        int nb = mb_host_layer_read_rgba(ext_cases[ei].target_id, px, (int32_t)sizeof(px));
        if (rc != 1 || nb != 1024) {
          fprintf(stderr, "FAIL: mesh_batch_scenes %d %s rc=%d bytes=%d want=(1,1024)\n",
                  ext_cases[ei].idx, ext_cases[ei].name, rc, nb);
          ok = 0;
          continue;
        }
        print_mesh_scene_line(ext_cases[ei].idx, ext_cases[ei].name, px);
        for (int c = 0; c < 4; ++c) {
          const uint8_t *p = px + (corners[c][1] * 16 + corners[c][0]) * 4;
          char label[64];
          snprintf(label, sizeof(label), "%d_%s_corner_%d_%d",
                   ext_cases[ei].idx, ext_cases[ei].name, corners[c][0], corners[c][1]);
          ok &= check_mesh_rgba(label, p, 51, 64, 77, 128);
        }
        const uint8_t *center = px + (8 * 16 + 8) * 4;
        char clabel[64];
        snprintf(clabel, sizeof(clabel), "%d_%s_center", ext_cases[ei].idx, ext_cases[ei].name);
        ok &= check_mesh_rgba(clabel, center, ext_cases[ei].cr, ext_cases[ei].cg, ext_cases[ei].cb, ext_cases[ei].ca);
      }
    }
    g_test_pic_srv = saved_pic;
    g_test_stream_srv = saved_stream;
    if (stream_srv) stream_srv->Release();
    if (stream_tex) stream_tex->Release();
    if (pic_srv) pic_srv->Release();
    if (pic_tex) pic_tex->Release();
  }

  fflush(stdout);

  mb_host_shader_destroy(sh0);
  mb_host_shader_destroy(sh1);
  mb_host_layer_destroy(src_l0);
  mb_host_layer_destroy(src_l1);
  for (int ci = 0; ci < 10; ++ci) mb_host_layer_destroy(dst_base + ci);
  mb_host_layer_destroy(grow_l);
  mb_host_layer_destroy(img_l);
  mb_host_layer_destroy(stream_l);
  return ok;
}

int main(int argc, char **argv) {
  if (argc >= 2 && strcmp(argv[1], "--dump-shader-inputs") == 0) {
    _setmode(_fileno(stdout), _O_BINARY);
    invar_win_dump_shader_inputs(stdout);
    fflush(stdout);
    return 0;
  }
  int pass = 0;
  int atlas_only = 0;
  if (argc >= 2 && strcmp(argv[1], "--pass1") == 0) pass = 1;
  else if (argc >= 2 && strcmp(argv[1], "--pass2") == 0) pass = 2;
  else if (argc >= 2 && strcmp(argv[1], "--pass2-atlas") == 0) { pass = 2; atlas_only = 1; }
  else {
    fprintf(stderr, "usage: win_render_test --pass1 | --pass2 | --pass2-atlas | --dump-shader-inputs\n");
    return 2;
  }

  invar_win_shader_stats_reset();
  if (!mb_render_init_offscreen(160.0, 120.0, 2.0)) {
    fprintf(stderr, "FAIL: mb_render_init_offscreen failed\n");
    return 1;
  }

  int baked = 0, disk = 0, compiled = 0;
  invar_win_shader_stats(&baked, &disk, &compiled);
  printf("win_render_test pass=%d%s atlas=%d stats: baked_hits=%d disk_hits=%d runtime_compiles=%d (expected=%d)\n",
         pass, atlas_only ? " (atlas-only)" : "", mb_atlas_size, baked, disk, compiled, EXPECTED_SHADER_KEYS);

  int ok = 1;
  const wchar_t *env_atlas = mb_win_env(L"INVAR_ATLAS_SIZE");
  if (env_atlas && *env_atlas) {
    int want_atlas = (int)wcstol(env_atlas, NULL, 10);
    if (want_atlas >= 512 && want_atlas <= 4096 && (want_atlas & (want_atlas - 1)) == 0 && mb_atlas_size != want_atlas) {
      fprintf(stderr, "FAIL: expected mb_atlas_size=%d from INVAR_ATLAS_SIZE, got %d\n", want_atlas, mb_atlas_size);
      ok = 0;
    }
  }
  if (pass == 1) {
    if (baked != 0 || disk != 0 || compiled != EXPECTED_SHADER_KEYS) {
      fprintf(stderr, "FAIL: pass1 expected baked=0 disk=0 runtime_compiles=%d\n", EXPECTED_SHADER_KEYS);
      ok = 0;
    }
  } else {
    if (baked != EXPECTED_SHADER_KEYS || disk != 0 || compiled != 0) {
      fprintf(stderr, "FAIL: pass2 expected baked=%d disk=0 runtime_compiles=0\n", EXPECTED_SHADER_KEYS);
      ok = 0;
    }
  }

  if (pass == 1) {
    if (!run_pass1_sanity_smoke()) {
      fprintf(stderr, "FAIL: pass1 sanity smoke failed\n");
      ok = 0;
    }
  } else if (atlas_only) {
    // (--pass2 under the default atlas runs everything else; here only what the atlas size can change)
    int tg = run_text_gamma_atlas_tests();
    if (tg <= 0) {
      fprintf(stderr, "FAIL: WARP text gamma (atlas upload) tests failed\n");
      ok = 0;
    }
    if (!run_v18_glass_overlay_damage()) {
      fprintf(stderr, "FAIL: WARP V18 glass overlay damage failed\n");
      ok = 0;
    }
    if (!ok) return 1;
    printf("win_render_test pass=2 (atlas-only): ALL PASSED\n");
    return 0;
  } else if (!run_warp_smoke(pass)) {
    fprintf(stderr, "FAIL: WARP numerical smoke tests failed\n");
    ok = 0;
  }

  if (pass == 2 && !capture_stream_test()) {
    fprintf(stderr, "FAIL: HDR capture and explicit mip sampling\n");
    ok = 0;
  }
  if (pass == 2 && !run_shader_target_mips()) {
    fprintf(stderr, "FAIL: custom shader target mips and non-mip capture\n");
    ok = 0;
  }
  if (pass == 2 && !run_mesh_batch_scenes()) {
    fprintf(stderr, "FAIL: mesh batch scenes\n");
    ok = 0;
  }
  if (pass == 2 && !win_layer_import_test::run()) {
    fprintf(stderr, "FAIL: Windows layer import\n");
    ok = 0;
  }
  if (pass == 2 && !run_smooth_fades()) {
    fprintf(stderr, "FAIL: WARP smooth fades failed\n");
    ok = 0;
  }
  if (pass == 2 && !run_liquid_specialization_parity()) {
    fprintf(stderr, "FAIL: WARP liquid specialization parity failed\n");
    ok = 0;
  }
  if (pass == 2 && !run_soft_edge_cut_round()) {
    fprintf(stderr, "FAIL: WARP soft edge cut round failed\n");
    ok = 0;
  }
  if (!ok) return 1;
  printf("win_render_test pass=%d: ALL PASSED\n", pass);
  return 0;
}
