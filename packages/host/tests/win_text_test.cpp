// packages/host/native/win_text.cpp's DirectWrite rasterization and drawing-ahead tests on Windows (MSVC Developer
// Command Prompt):
//   cl /nologo /EHsc /W3 /WX /utf-8 /D_CRT_SECURE_NO_WARNINGS /Ipackages\host\native /Ipackages\host\compat ^
//     packages\host\tests\win_text_test.cpp /Fe:win_text_test.exe ^
//     /link dwrite.lib d2d1.lib windowscodecs.lib user32.lib ole32.lib
//   win_text_test.exe
// Verifies:
// 1. fine_cover_from_sum / fine_downsample_nogrow match float rounding for all 0..4080 sums.
// 2. draw_fine grows (grow > 0) straight from the locked bitmap: bit-exact with the reference, no buffer kept.
// 3. drawn_ahead never blocks when drawing_mask has the requested phase set; it marks skip_mask and the worker frees
//    its picture safely.
// 4. mb_host_glyphs_ahead and rasterize ask for one phase only on first sight, and for the remaining ones only on a
//    second distinct subpixel phase.
// 5. ColorProbe tells colour and weight as an unconditional probe does.
// 6. Target::rt is made only when draw_fine is not taken, and its failure zeroes Drawn.
// 7. All 4 subpixel phases draw the same bytes from a reused ClusterBounds as from a fresh one.
// 8. Diagonal fractions (style & 128): a typography of their own with frac, apart from tabular's and with it; keys apart
//    from style 0's; "1/2" shaped with it no wider than without.
// 9. Windows text tuning (mb_host_set_win_text_tuning): off by default (125%+ < 15 px/em on params_gray_small); on,
//    every scale and size on the 4x fine gray path, no step at 15 px/em, small CJK aligned; each change moves the atlas
//    generation on, tells the renderer and draws the glyph the new way at once. The grow path timed against the old
//    float-buffer one.
// 10. A put the atlas refuses (no atlas or device) says so: mb_host_atlas_put 0; mb_host_glyph_put moves the generation
//    on and asks one frame, none more while each frame refuses, each window its own (mb_text_window).
// 11. Words shaped off the frames' thread (mb_host_shape_detached): a new process's first text shaped there is drawn on
//    the frames' thread (detached_first); the same clusters, advances, keys and full-width marks set solid to the bit
//    as mb_host_shape's, off it first and here first, cold and warm (detached_parity); nothing made and -1 where asked
//    wrongly or in a generation, faces or keys gone (detached_edges) or out of memory (detached_oom); keys found again
//    taking no lock on the frames' thread, a thread off it keeping at most LOCAL_KEYS_MOST of its own
//    (detached_local_keys); the pool's room, a text past a page keyed on its own (detached_pool_room); short-lived
//    threads at once against this one shaping, drawing, changing faces and sweeping: no key torn, every thread's
//    tables let go of as it ends (detached_stress).
// 12. A cluster that is one glyph drawn from it alone (draw_solo: DirectWrite's alpha texture, no Direct2D or WIC):
//    the hinted small path Direct2D's own picture to the byte; the 4x fine path the same outline at the same place
//    with finer edges (DirectWrite's 17 levels a fine pixel, Direct2D 1.0's software target 5: parity_fine_same) at
//    100%-200%, Regular, Medium (grown), Bold, text tuning and a title's size; every cold glyph found one glyph; its measures and glyph kept by key for every thread and phase in its
//    epoch alone, drawn again with no layout; a phase a thread at normal priority draws waited for within the frame's
//    share rather than drawn again (memo_and_wait); each stage of 1000 cold Han timed before and after, threads scaled,
//    and a page's first frame end to end (bench_cold_cjk_buckets).
// The threads ahead are not started (MB_WIN_AHEAD_NO_THREADS): the queues are read and drained here.
#define MB_WIN_AHEAD_NO_THREADS 1
#define MB_WIN_TEXT_TEST 1
#ifndef _CRT_SECURE_NO_WARNINGS
#define _CRT_SECURE_NO_WARNINGS
#endif
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

#include "moonbit.h"

extern "C" {
// A string with its length in the 8-byte header Moonbit_array_length reads.
moonbit_string_t moonbit_make_string_raw(int32_t len) {
  uint32_t *p = (uint32_t *)calloc(1, 8 + sizeof(uint16_t) * ((size_t)len + 1));
  if (!p) abort();
  p[0] = (uint32_t)len;
  p[1] = 1;
  return (moonbit_string_t)(p + 2);
}
int mb_atlas_size = 4096;
// (what was uploaded last, as win_render.cpp's queue would take it: RGBA; refused while up_refuse is set, as it is
// with no atlas or device)
static int up_n, up_x, up_y, up_w, up_h, up_refuse;
static uint8_t up_px[4 * 64];
int mb_atlas_upload(int x, int y, int w, int h, const void *px) {
  if (up_refuse) return 0;
  up_n++;
  up_x = x, up_y = y, up_w = w, up_h = h;
  if ((size_t)w * h * 4 <= sizeof up_px) memcpy(up_px, px, (size_t)w * h * 4);
  return 1;
}
int mb_atlas_fits(int x, int y, int w, int h) { return w > 0 && h > 0 && x >= 0 && y >= 0 && x + w <= 4096 && y + h <= 4096; }
int mb_render_snapshot(const wchar_t *) { return 0; }
int32_t mb_render_atlas_lost_bumps(void) { return 0; }
void mb_render_atlas_reset(void) {}
static int request_frame_n;
void mb_host_request_frame(void) { request_frame_n++; }
int mb_app_call(void (*fn)(void *), void *arg) { if (fn) fn(arg); return 1; }
static int render_tuning_calls, render_tuning_last = -1;
void mb_render_set_win_text_tuning(int on) {
  render_tuning_calls++;
  render_tuning_last = on;
}
}

// win_text.cpp's allocations failed on purpose (memory out) while test_text_oom is set
static int test_text_oom = 0;
#define MB_TEXT_REALLOC(p, n) (test_text_oom ? NULL : realloc((p), (n)))
#define MB_TEXT_CALLOC(n, sz) (test_text_oom ? NULL : calloc((n), (sz)))
#define MB_TEXT_MALLOC(n) (test_text_oom ? NULL : malloc((n)))
// DirectWrite's factory refused on purpose (its first `test_dwrite_fail` asks)
static int test_dwrite_fail = 0;
#define MB_TEXT_CREATE_DWRITE(type, iid, out) \
  (test_dwrite_fail > 0 ? (test_dwrite_fail--, E_FAIL) : DWriteCreateFactory((type), (iid), (out)))
// QPC intervals are elapsed time on each thread, including preemption. Measure actual CPU separately
// over the thread's whole run (GetThreadTimes has coarse resolution on short runs).
struct ColdTimes {
  LONGLONG layout, measure, raster, take, queue, grow;
  LONGLONG metrics, lines, set_max, overhang, probe_draw;
  LONGLONG analysis, texture_bounds, texture, clear_copy, downsample;
  ULONGLONG cpu;
};
static thread_local ColdTimes *cold_times;
struct ColdStage {
  LONGLONG *ticks;
  LARGE_INTEGER start;
  explicit ColdStage(LONGLONG *dst) : ticks(dst) {
    if (ticks) QueryPerformanceCounter(&start);
  }
  ~ColdStage() {
    if (!ticks) return;
    LARGE_INTEGER end;
    QueryPerformanceCounter(&end);
    *ticks += end.QuadPart - start.QuadPart;
  }
};
#define MB_TEXT_STAGE(field) ColdStage stage_##field(cold_times ? &cold_times->field : NULL)
#include "win_text.cpp"

// Reference from #1593. Keep the old rectangle, allocation, clipping and row copies independent.
static bool copy_solo_cover(const SoloRun *r, double k, double ox, double oy, bool hinted, uint8_t *a8, int w, int h,
                            Target *t, RECT *cover) {
  {
    MB_TEXT_STAGE(clear_copy);
    memset(a8, 0, (size_t)w * h);
  }
  *cover = {0, 0, 0, 0};
  DWRITE_GLYPH_RUN run = {};
  run.fontFace = r->face;
  run.fontEmSize = r->em;
  run.glyphCount = 1;
  run.glyphIndices = &r->gid;
  run.glyphAdvances = &r->adv;
  run.glyphOffsets = &r->off;
  run.isSideways = r->sideways;
  run.bidiLevel = r->bidi;
  DWRITE_MATRIX m = {(FLOAT)k, 0.0f, 0.0f, (FLOAT)k, 0.0f, 0.0f};
  // (the baseline origin as Direct2D's DrawTextLayout gives it: the layout's origin plus the run's, in floats)
  FLOAT bx = (FLOAT)ox + r->bx, by = (FLOAT)oy + r->by;
  IDWriteGlyphRunAnalysis *ga = NULL;
  {
    MB_TEXT_STAGE(analysis);
    if (FAILED(dw->CreateGlyphRunAnalysis(&run, &m, DWRITE_RENDERING_MODE_NATURAL_SYMMETRIC, r->mode,
                                          hinted ? DWRITE_GRID_FIT_MODE_DEFAULT : DWRITE_GRID_FIT_MODE_DISABLED,
                                          DWRITE_TEXT_ANTIALIAS_MODE_GRAYSCALE, bx, by, &ga)) ||
        !ga)
      return false;
  }
  RECT b = {};
  bool ok;
  {
    MB_TEXT_STAGE(texture_bounds);
    ok = SUCCEEDED(ga->GetAlphaTextureBounds(DWRITE_TEXTURE_ALIASED_1x1, &b));
  }
  if (ok && b.right > b.left && b.bottom > b.top) {
    int tw = b.right - b.left, th = b.bottom - b.top;
    size_t n = (size_t)tw * (size_t)th;
    // (a texture no picture here could hold: not drawn so, Direct2D's way taken)
    if (tw > RT_SIZE * FINE * 2 || th > RT_SIZE * FINE * 2 || n > UINT32_MAX) {
      ga->Release();
      return false;
    }
    {
      MB_TEXT_STAGE(texture);
      ok = scratch_room(&t->tex, &t->tex_cap, n) &&
           SUCCEEDED(ga->CreateAlphaTexture(DWRITE_TEXTURE_ALIASED_1x1, &b, t->tex, (UINT32)n));
    }
    if (ok) {
      MB_TEXT_STAGE(clear_copy);
      // (what falls outside the picture clipped, as Direct2D's clip does)
      int x0 = b.left < 0 ? 0 : (int)b.left, y0 = b.top < 0 ? 0 : (int)b.top;
      int x1 = b.right > w ? w : (int)b.right, y1 = b.bottom > h ? h : (int)b.bottom;
      if (x1 > x0 && y1 > y0) {
        for (int y = y0; y < y1; y++)
          memcpy(a8 + (size_t)y * w + x0, t->tex + (size_t)(y - b.top) * tw + (x0 - b.left), (size_t)(x1 - x0));
        *cover = {x0, y0, x1, y1};
      }
    }
  }
  ga->Release();
  return ok;
}

static int failed = 0;
#define CHECK(c)                                                         \
  do {                                                                   \
    if (!(c)) {                                                          \
      printf("%s:%d: failed: %s\n", __FILE__, __LINE__, #c);             \
      fflush(stdout);                                                    \
      failed = 1;                                                        \
    }                                                                    \
  } while (0)

static int32_t text_key(const wchar_t *text, double size, int32_t weight, int32_t style) {
  int32_t len = (int32_t)wcslen(text);
  moonbit_string_t s = moonbit_make_string_raw(len);
  memcpy(s, text, sizeof(wchar_t) * (size_t)len);
  int32_t k = mb_host_text_key(s, size, weight, style);
  free((uint32_t *)s - 2);
  return k;
}

static void test_fine_math_and_reuse(void) {
  // 1. Exhaustive 0..4080 equivalence between fine_cover_from_sum and original float formula.
  for (int sum = 0; sum <= 255 * FINE * FINE; sum++) {
    uint8_t got = fine_cover_from_sum(sum);
    float fsum = (float)sum / 255.0f;
    int fc = (int)(fsum * (255.0f / (FINE * FINE)) + 0.5f);
    uint8_t want = (uint8_t)(fc > 255 ? 255 : fc);
    CHECK(got == want);
  }

  // 2. fine_downsample_nogrow direct check on synthetic 4x4 fine BGRA blocks for all 0..4080 sums.
  uint8_t src[FINE * FINE * 4];
  uint8_t px[4];
  for (int sum = 0; sum <= 255 * FINE * FINE; sum++) {
    int rem = sum;
    for (int i = 0; i < FINE * FINE; i++) {
      int cover = rem > 255 ? 255 : rem;
      rem -= cover;
      uint8_t g = (uint8_t)(255 - cover);
      src[i * 4 + 0] = g;
      src[i * 4 + 1] = g;
      src[i * 4 + 2] = g;
      src[i * 4 + 3] = 255;
    }
    fine_downsample_nogrow(src, FINE * 4, 1, 1, px);
    uint8_t want = fine_cover_from_sum(sum);
    CHECK(px[0] == want && px[1] == want && px[2] == want && px[3] == want);
  }

  // 3. Real DirectWrite draw_fine with grow == 0 (no float buffers allocated) and grow > 0 (reused buffers).
  init();
  CHECK(dw != NULL && d2d != NULL && wic != NULL);
  if (!dw || !d2d || !wic) return;
  text_scale = 2.0;
  int k = text_key(L"H", 16.0, 400, 0);
  CHECK(k >= 0);
  IDWriteTextLayout *l = main_layout_for(k);
  CHECK(l != NULL);
  ClusterBounds cb = {};
  measure_bounds(l, 400, &cb);
  int pw = 24, ph = 32;
  uint8_t *out = (uint8_t *)calloc((size_t)pw * ph, 4);
  CHECK(draw_fine(l, 2.0, cb.x0, cb.y0, 0.0, pw, ph, 0.0, &main_target, out));
  int nonzero = 0;
  for (int i = 0; i < pw * ph; i++) {
    if (out[i * 4 + 3] > 0) nonzero++;
  }
  CHECK(nonzero > 0);

  // Now with grow > 0: more ink than without, the same picture for the same draw (nothing held between draws).
  long ink0 = 0, ink1 = 0;
  for (int i = 0; i < pw * ph; i++) ink0 += out[i * 4 + 3];
  CHECK(draw_fine(l, 2.0, cb.x0, cb.y0, 0.0, pw, ph, 0.5, &main_target, out));
  for (int i = 0; i < pw * ph; i++) ink1 += out[i * 4 + 3];
  CHECK(ink1 > ink0);
  uint8_t *again = (uint8_t *)calloc((size_t)pw * ph, 4);
  CHECK(draw_fine(l, 2.0, cb.x0, cb.y0, 0.0, pw, ph, 0.5, &main_target, again));
  CHECK(memcmp(out, again, (size_t)pw * ph * 4) == 0);
  free(again);
  free(out);
}

static void ref_fine_downsample_grow(const uint8_t *src, UINT stride, int pw, int ph, double grow, uint8_t *px) {
  int fw = pw * FINE, fh = ph * FINE;
  size_t need = (size_t)fw * (size_t)fh;
  float *a = (float *)malloc(sizeof(float) * need);
  float *g = (float *)malloc(sizeof(float) * need);
  for (int y = 0; y < fh; y++) {
    const uint8_t *s = src + (size_t)y * stride;
    for (int x = 0; x < fw; x++) a[(size_t)y * fw + x] = (255 - s[x * 4 + 1]) / 255.0f;
  }
  float delta = (float)(2.0 * grow);
  for (int y = 0; y < fh; y++) {
    for (int x = 0; x < fw; x++) {
      size_t i = (size_t)y * fw + x;
      float gx = ((x + 1 < fw ? a[i + 1] : 0.0f) - (x > 0 ? a[i - 1] : 0.0f)) * 0.5f;
      float gy = ((y + 1 < fh ? a[i + fw] : 0.0f) - (y > 0 ? a[i - fw] : 0.0f)) * 0.5f;
      float v = a[i] + delta * sqrtf(gx * gx + gy * gy);
      g[i] = v > 1.0f ? 1.0f : v;
    }
  }
  for (int y = 0; y < ph; y++) {
    for (int x = 0; x < pw; x++) {
      float sum = 0;
      for (int j = 0; j < FINE; j++) {
        const float *row = g + (size_t)(y * FINE + j) * fw + x * FINE;
        for (int k = 0; k < FINE; k++) sum += row[k];
      }
      int c = (int)(sum * (255.0f / (FINE * FINE)) + 0.5f);
      uint8_t *o = px + ((size_t)y * pw + x) * 4;
      o[0] = o[1] = o[2] = o[3] = (uint8_t)(c > 255 ? 255 : c);
    }
  }
  free(a);
  free(g);
}

// The cover of a locked bitmap's green (black on white) as DirectWrite's own (a byte a fine pixel, 255 less it), and
// the box any is in (fine pixels, end exclusive; empty where none).
static uint8_t *a8_of_green(const uint8_t *src, UINT stride, int fw, int fh, int box[4]) {
  uint8_t *a8 = (uint8_t *)malloc((size_t)fw * fh);
  box[0] = fw, box[1] = fh, box[2] = 0, box[3] = 0;
  for (int y = 0; y < fh; y++) {
    for (int x = 0; x < fw; x++) {
      uint8_t a = (uint8_t)(255 - src[(size_t)y * stride + (size_t)x * 4 + 1]);
      a8[(size_t)y * fw + x] = a;
      if (a) {
        if (x < box[0]) box[0] = x;
        if (y < box[1]) box[1] = y;
        if (x + 1 > box[2]) box[2] = x + 1;
        if (y + 1 > box[3]) box[3] = y + 1;
      }
    }
  }
  if (box[2] <= box[0]) box[0] = box[1] = box[2] = box[3] = 0;
  return a8;
}

static void check_fine_grow_pair(const uint8_t *src, UINT stride, int pw, int ph, double grow) {
  size_t out_bytes = (size_t)pw * (size_t)ph * 4;
  uint8_t *got = (uint8_t *)calloc(out_bytes, 1);
  uint8_t *want = (uint8_t *)calloc(out_bytes, 1);
  uint8_t *got_a8 = (uint8_t *)calloc(out_bytes, 1);
  fine_downsample_grow(src, stride, pw, ph, grow, got);
  ref_fine_downsample_grow(src, stride, pw, ph, grow, want);
  CHECK(memcmp(got, want, out_bytes) == 0);
  // DirectWrite's own cover (solo_canvas), worked out only round where any is: the same bytes
  int box[4];
  uint8_t *a8 = a8_of_green(src, stride, pw * FINE, ph * FINE, box);
  memset(got_a8, 0xAB, out_bytes);
  fine_downsample_grow_a8(a8, pw, ph, grow, got_a8, box[0], box[2], box[1], box[3]);
  CHECK(memcmp(got_a8, want, out_bytes) == 0);
  free(a8);
  free(got);
  free(want);
  free(got_a8);
}

static void test_fine_downsample_grow_bit_exact(void) {

  // 1. 1x1 cell (4x4 fine) with mixed gray levels.
  {
    uint8_t src[FINE * FINE * 4];
    for (int i = 0; i < FINE * FINE; i++) {
      uint8_t g = (uint8_t)((i * 17) & 0xFF);
      src[i * 4 + 0] = g;
      src[i * 4 + 1] = g;
      src[i * 4 + 2] = g;
      src[i * 4 + 3] = 255;
    }
    check_fine_grow_pair(src, FINE * 4, 1, 1, 0.35);
  }

  // 2. All-white (empty) and all-black (solid) 8x8 pixel cells.
  {
    int pw = 8, ph = 8;
    int fw = pw * FINE, fh = ph * FINE;
    UINT stride = (UINT)(fw * 4);
    uint8_t *src = (uint8_t *)malloc((size_t)fh * stride);
    memset(src, 255, (size_t)fh * stride);
    check_fine_grow_pair(src, stride, pw, ph, 0.5);
    memset(src, 0, (size_t)fh * stride);
    check_fine_grow_pair(src, stride, pw, ph, 0.5);

    // 3. Thin diagonal line (edge pixels with gradients).
    memset(src, 255, (size_t)fh * stride);
    for (int y = 0; y < fh; y++) {
      for (int x = 0; x < fw; x++) {
        int d = x - y;
        if (d < 0) d = -d;
        uint8_t g = d == 0 ? 0 : (d == 1 ? 128 : 255);
        uint8_t *p = src + (size_t)y * stride + (size_t)x * 4;
        p[0] = p[1] = p[2] = g;
        p[3] = 255;
      }
    }
    check_fine_grow_pair(src, stride, pw, ph, 0.45);
    free(src);
  }

  // Arbitrary A8 coverage, partial boxes and single-row/column glyphs. An isolated dot also
  // exercises the one-sample halo at both sides of a four-sample boundary.
  uint32_t seed = 73;
  for (int i = 0; i < 256; i++) {
    int w = 1 + i % 17, h = 1 + i / 17;
    UINT stride = (UINT)(w * FINE * 4);
    uint8_t src[17 * 16 * FINE * FINE * 4];
    memset(src, 255, sizeof src);
    for (int j = 0; j < w * h * FINE * FINE; j++) {
      seed = seed * 1664525u + 1013904223u;
      if (i % 3 || j == i % (w * FINE)) src[j * 4 + 1] = (uint8_t)(seed >> 24);
    }
    check_fine_grow_pair(src, stride, w, h, i == 0 ? 0.63 : i * 0.0075);
  }

  // 4. Real DirectWrite Medium (weight=500) CJK, Latin, and punctuation at 1.5x and 2.0x.
  if (dw && d2d && wic) {
    const WCHAR s_cjk[] = {0x4E2D, 0};
    const WCHAR s_lat[] = {L'M', 0};
    const WCHAR s_punc[] = {L'%', 0};
    const WCHAR *samples[3] = {s_cjk, s_lat, s_punc};
    const double scales[2] = {1.5, 2.0};
    int dw_checked = 0;
    for (int si = 0; si < 3; si++) {
      for (int sci = 0; sci < 2; sci++) {
        double sc = scales[sci];
        IDWriteTextLayout *l = make_layout(samples[si], 1, 16.0, 500, 0);
        CHECK(l != NULL);
        if (!l) continue;
        ClusterBounds cb = {};
        measure_bounds(l, 500, &cb);
        int px0 = (int)floor(cb.x0 * sc) - 1, px1 = (int)ceil(cb.x1 * sc) + 1;
        int py0 = (int)floor((cb.y0 - cb.base) * sc) - 1, py1 = (int)ceil((cb.y1 - cb.base) * sc) + 1;
        int pw = px1 - px0, ph = py1 - py0;
        double grow = grown_fine(&cb, 16.0, 500, sc);
        if (grow <= 0.0) grow = 0.35;
        if (pw > 0 && ph > 0 && pw <= RT_SIZE && ph <= RT_SIZE) {
          int fw = pw * FINE, fh = ph * FINE;
          CHECK(fine_ensure(&main_target, sc, fw + 1, fh + 1));
          ID2D1RenderTarget *rt = main_target.fine_rt;
          rt->BeginDraw();
          rt->PushAxisAlignedClip(
              D2D1::RectF(0.0f, 0.0f, (FLOAT)((fw + 1) / (sc * FINE)), (FLOAT)((fh + 1) / (sc * FINE))),
              D2D1_ANTIALIAS_MODE_ALIASED);
          rt->Clear(D2D1::ColorF(1, 1, 1, 1));
          rt->DrawTextLayout(D2D1::Point2F((FLOAT)(-px0 / sc), (FLOAT)-(cb.base + py0 / sc)), l,
                             main_target.fine_black, D2D1_DRAW_TEXT_OPTIONS_NO_SNAP);
          rt->PopAxisAlignedClip();
          CHECK(SUCCEEDED(rt->EndDraw()));
          WICRect r = {0, 0, fw, fh};
          IWICBitmapLock *lock = NULL;
          if (SUCCEEDED(main_target.fine_bitmap->Lock(&r, WICBitmapLockRead, &lock))) {
            UINT stride = 0, bytes = 0;
            BYTE *src = NULL;
            lock->GetStride(&stride);
            lock->GetDataPointer(&bytes, &src);
            check_fine_grow_pair(src, stride, pw, ph, grow);
            dw_checked++;
            lock->Release();
          }
        }
        l->Release();
      }
    }
    CHECK(dw_checked == 6);
  }
}

// The grow path as it was (a float copy of the whole fine cover first, kept in a buffer), for the timing beside it.
static bool old_fine_downsample_grow(const uint8_t *src, UINT stride, int pw, int ph, double grow, float **fine_a_buf,
                                 size_t *fine_cap, uint8_t *px) {
  int fw = pw * FINE, fh = ph * FINE;
  size_t need = (size_t)fw * (size_t)fh;
  if (need > *fine_cap) {
    float *na = (float *)realloc(*fine_a_buf, sizeof(float) * need);
    if (!na) return false;
    *fine_a_buf = na;
    *fine_cap = need;
  }
  // the cover, 0..1 (black on white at linear gamma: 255 less the green)
  float *a = *fine_a_buf;
  for (int y = 0; y < fh; y++) {
    const uint8_t *s = src + (size_t)y * stride;
    float *arow = a + (size_t)y * fw;
    for (int x = 0; x < fw; x++) arow[x] = (255 - s[x * 4 + 1]) / 255.0f;
  }
  // (the step: an edge's cover goes from 0 to 1 within a fine pixel, where a central difference is a half; δ twice
  // the distance moved)
  float delta = (float)(2.0 * grow);
  for (int y = 0; y < ph; y++) {
    for (int x = 0; x < pw; x++) {
      float sum = 0.0f;
      int fy0 = y * FINE;
      int fx0 = x * FINE;
      for (int j = 0; j < FINE; j++) {
        int fy = fy0 + j;
        const float *row = a + (size_t)fy * fw;
        const float *row_u = fy > 0 ? row - fw : NULL;
        const float *row_d = fy + 1 < fh ? row + fw : NULL;
        for (int k = 0; k < FINE; k++) {
          int fx = fx0 + k;
          float a_c = row[fx];
          if (a_c >= 1.0f) {
            sum += 1.0f;
            continue;
          }
          float xl = fx > 0 ? row[fx - 1] : 0.0f;
          float xr = fx + 1 < fw ? row[fx + 1] : 0.0f;
          float yu = row_u ? row_u[fx] : 0.0f;
          float yd = row_d ? row_d[fx] : 0.0f;
          if (xr == xl && yd == yu) {
            sum += a_c;
            continue;
          }
          float gx = (xr - xl) * 0.5f;
          float gy = (yd - yu) * 0.5f;
          float v = a_c + delta * sqrtf(gx * gx + gy * gy);
          sum += v > 1.0f ? 1.0f : v;
        }
      }
      int c = (int)(sum * (255.0f / (FINE * FINE)) + 0.5f);
      uint8_t *o = px + ((size_t)y * pw + x) * 4;
      o[0] = o[1] = o[2] = o[3] = (uint8_t)(c > 255 ? 255 : c);
    }
  }
  return true;
}

// Times fine_downsample_grow against the old float-buffer version on a 48 x 40 px cluster of real glyph-like strokes.
static bool win_text_bench_enabled(void) {
  const char *v = getenv("INVAR_WIN_TEXT_BENCH");
  return v && v[0] && strcmp(v, "0") != 0;
}

static void bench_fine_downsample_grow(void) {
  const int pw = 48, ph = 40, fw = pw * FINE, fh = ph * FINE;
  UINT stride = (UINT)(fw * 4);
  uint8_t *src = (uint8_t *)malloc((size_t)fh * stride);
  for (int y = 0; y < fh; y++) {
    for (int x = 0; x < fw; x++) {
      // vertical and horizontal stems with soft edges, a diagonal, white between
      int g = 255;
      int sx = x % 40, sy = y % 36;
      if (sx >= 10 && sx < 22) g = 0;
      else if (sx == 9 || sx == 22) g = 128;
      if (sy >= 6 && sy < 14) g = 0;
      int dd = (x - y + 400) % 50;
      if (dd < 6) g = 0;
      uint8_t *p = src + (size_t)y * stride + (size_t)x * 4;
      p[0] = p[1] = p[2] = (uint8_t)g;
      p[3] = 255;
    }
  }
  uint8_t *out_new = (uint8_t *)malloc((size_t)pw * ph * 4), *out_old = (uint8_t *)malloc((size_t)pw * ph * 4);
  float *buf = NULL;
  size_t cap = 0;
  const int N = win_text_bench_enabled() ? 400 : 1;
  LARGE_INTEGER f, t0, t1, t2;
  QueryPerformanceFrequency(&f);
  old_fine_downsample_grow(src, stride, pw, ph, 0.3, &buf, &cap, out_old);
  fine_downsample_grow(src, stride, pw, ph, 0.3, out_new);
  CHECK(memcmp(out_new, out_old, (size_t)pw * ph * 4) == 0);
  QueryPerformanceCounter(&t0);
  for (int i = 0; i < N; i++) old_fine_downsample_grow(src, stride, pw, ph, 0.3, &buf, &cap, out_old);
  QueryPerformanceCounter(&t1);
  for (int i = 0; i < N; i++) fine_downsample_grow(src, stride, pw, ph, 0.3, out_new);
  QueryPerformanceCounter(&t2);
  double us_old = (t1.QuadPart - t0.QuadPart) * 1e6 / f.QuadPart / N;
  double us_new = (t2.QuadPart - t1.QuadPart) * 1e6 / f.QuadPart / N;
  printf("win_text: fine_downsample_grow 48x40 px: old %.1f us (float buffer %zu KB), new %.1f us (no buffer), x%.2f\n",
         us_old, cap * sizeof(float) / 1024, us_new, us_old / us_new);
  // from DirectWrite's own cover (solo_canvas: a byte a fine pixel, only round where any is)
  int box[4];
  uint8_t *a8 = a8_of_green(src, stride, fw, fh, box);
  uint8_t *out_a8 = (uint8_t *)malloc((size_t)pw * ph * 4);
  fine_downsample_grow_a8(a8, pw, ph, 0.3, out_a8, box[0], box[2], box[1], box[3]);
  CHECK(memcmp(out_a8, out_old, (size_t)pw * ph * 4) == 0);
  LARGE_INTEGER t3;
  QueryPerformanceCounter(&t2);
  for (int i = 0; i < N; i++) fine_downsample_grow_a8(a8, pw, ph, 0.3, out_a8, box[0], box[2], box[1], box[3]);
  QueryPerformanceCounter(&t3);
  double us_a8 = (t3.QuadPart - t2.QuadPart) * 1e6 / f.QuadPart / N;
  printf("win_text: fine_downsample_grow_a8 48x40 px (DirectWrite cover): %.1f us, x%.2f against the bitmap's\n", us_a8,
         us_new / us_a8);
  free(a8);
  free(out_a8);
  free(buf);
  free(src);
  free(out_new);
  free(out_old);
}

static void drain_ahead_queues_test(void) {
  for (;;) {
    Ahead *a = NULL;
    bool free_it = false;
    EnterCriticalSection(&ahead_lock);
    if (ahead_paint.n > 0) {
      a = queue_pop(&ahead_paint).a;
      free_it = ahead_unref(a);
    } else if (ahead_first.n > 0) {
      a = queue_pop(&ahead_first).a;
      free_it = ahead_unref(a);
    } else if (ahead_rest.n > 0) {
      a = queue_pop(&ahead_rest).a;
      free_it = ahead_unref(a);
    }
    LeaveCriticalSection(&ahead_lock);
    if (!a) break;
    if (free_it) ahead_free(a);
  }
}

static void test_ahead_single_phase_and_nonblocking(void) {
  ahead_forget();
  text_scale = 2.0;
  int k1 = text_key(L"A", 16.0, 400, 0);
  CHECK(k1 >= 0);

  // 1. First mb_host_glyphs_ahead queues ONLY the requested phase (sub = 0), nothing in ahead_rest.
  int32_t keys1[1] = {k1 | (0 << 26)};
  mb_host_glyphs_ahead(keys1, 1);
  CHECK(entry_at(k1)->subs_queued == 0x01);
  Ahead *a1 = k1 < ahead_of_cap ? ahead_of[k1] : NULL;
  CHECK(a1 != NULL);
  if (!a1) return;
  CHECK(a1->want_mask == 0x01);
  CHECK(a1->first_mask == 0x01);
  CHECK(ahead_first.n == 1);
  CHECK(ahead_rest.n == 0);

  // 2. Requesting the same phase again still does NOT enqueue phases 1..3.
  mb_host_glyphs_ahead(keys1, 1);
  CHECK(entry_at(k1)->subs_queued == 0x01);
  CHECK(a1->want_mask == 0x01);
  CHECK(ahead_rest.n == 0);

  // 3. Requesting a 2nd distinct phase (sub = 2) enqueues remaining phases {1, 2, 3}, with sub = 2 in first_mask.
  int32_t keys2[1] = {k1 | (2 << 26)};
  mb_host_glyphs_ahead(keys2, 1);
  CHECK(entry_at(k1)->subs_queued == 0x0F);
  CHECK(a1->want_mask == 0x0F);
  CHECK(a1->first_mask == (uint8_t)((1 << 0) | (1 << 2)));
  CHECK(ahead_first.n == 2);
  CHECK(ahead_rest.n == 1);

  // 4. drawn_ahead when drawing_mask has bit 0 set: MUST return false immediately (no block!), mark skip_mask |= 1.
  EnterCriticalSection(&ahead_lock);
  a1->want_mask &= (uint8_t)~0x01;
  a1->first_mask &= (uint8_t)~0x01;
  a1->drawing_mask |= 0x01;
  LeaveCriticalSection(&ahead_lock);

  Drawn d = {};
  CHECK(!drawn_ahead(k1, 0, &d));
  CHECK(d.px == NULL);
  CHECK(ahead_of[k1] == a1);
  EnterCriticalSection(&ahead_lock);
  CHECK((a1->skip_mask & 0x01) != 0);
  CHECK((a1->drawing_mask & 0x01) != 0);
  LeaveCriticalSection(&ahead_lock);

  // Simulate worker finishing phase 0: must discard and free d.px without setting have_mask.
  Drawn worker_d = {};
  worker_d.pw = 4;
  worker_d.ph = 4;
  worker_d.px = (uint8_t *)malloc(4 * 4 * 4);
  ahead_finish_phase(a1, 0, true, worker_d);
  EnterCriticalSection(&ahead_lock);
  CHECK((a1->drawing_mask & 0x01) == 0);
  CHECK((a1->skip_mask & 0x01) == 0);
  CHECK((a1->have_mask & 0x01) == 0);
  CHECK(a1->drawn[0].px == NULL);
  LeaveCriticalSection(&ahead_lock);

  // 5. rasterize() on a fresh glyph at phase 1: draws phase 1 and does NOT enqueue other phases.
  int rest_before = ahead_rest.n;
  int k2 = text_key(L"B", 16.0, 400, 0);
  CHECK(k2 >= 0);
  rasterize(k2 | (1 << 26));
  CHECK(entry_at(k2)->subs_queued == (1 << 1));
  CHECK(k2 >= ahead_of_cap || ahead_of[k2] == NULL);
  CHECK(ahead_rest.n == rest_before);

  // 6. rasterize() on the same glyph at a 2nd distinct phase (phase 3): records into fg_pending without touching
  //    ahead_rest mid-paint and sets ahead_in_paint; mb_text_flush_ahead() enqueues {0, 2} into ahead_rest and clears
  //    ahead_in_paint.
  rasterize(k2 | (3 << 26));
  CHECK(entry_at(k2)->subs_queued == (uint8_t)((1 << 1) | (1 << 3)));
  CHECK(ahead_in_paint_local);
  CHECK(ahead_in_paint);
  CHECK(n_fg_pending == 1);
  CHECK(ahead_rest.n == rest_before);
  mb_text_flush_ahead();
  CHECK(!ahead_in_paint_local);
  CHECK(!ahead_in_paint);
  CHECK(n_fg_pending == 0);
  CHECK(entry_at(k2)->subs_queued == 0x0F);
  Ahead *a2 = k2 < ahead_of_cap ? ahead_of[k2] : NULL;
  CHECK(a2 != NULL);
  if (a2) {
    CHECK(a2->want_mask == (uint8_t)((1 << 0) | (1 << 2)));
    CHECK(a2->first_mask == 0);
  }
  CHECK(ahead_rest.n == rest_before + 1);

  ahead_forget();
  drain_ahead_queues_test();
  free(held_px);
  held_px = NULL;
  held_key = -1;
}

// Reference probe that unconditionally runs TranslateColorGlyphRun + HasVariations.
struct RefColorProbe : public IDWriteTextRenderer {
  int color = 0;
  int static_weight = 0;
  STDMETHOD(QueryInterface)(REFIID iid, void **o) override {
    if (iid == __uuidof(IUnknown) || iid == __uuidof(IDWritePixelSnapping) ||
        iid == __uuidof(IDWriteTextRenderer)) {
      *o = this;
      return S_OK;
    }
    *o = NULL;
    return E_NOINTERFACE;
  }
  STDMETHOD_(ULONG, AddRef)() override { return 1; }
  STDMETHOD_(ULONG, Release)() override { return 1; }
  STDMETHOD(IsPixelSnappingDisabled)(void *, BOOL *d) override {
    *d = TRUE;
    return S_OK;
  }
  STDMETHOD(GetCurrentTransform)(void *, DWRITE_MATRIX *m) override {
    *m = {1, 0, 0, 1, 0, 0};
    return S_OK;
  }
  STDMETHOD(GetPixelsPerDip)(void *, FLOAT *p) override {
    *p = 1;
    return S_OK;
  }
  STDMETHOD(DrawGlyphRun)(void *, FLOAT x, FLOAT y, DWRITE_MEASURING_MODE mode, DWRITE_GLYPH_RUN const *run,
                          DWRITE_GLYPH_RUN_DESCRIPTION const *desc, IUnknown *) override {
    IDWriteColorGlyphRunEnumerator *runs = NULL;
    if (SUCCEEDED(dw->TranslateColorGlyphRun(x, y, run, desc, mode, NULL, 0, &runs))) {
      color = 1;
      runs->Release();
    }
    IDWriteFontFace5 *f5 = NULL;
    if (run->fontFace && SUCCEEDED(run->fontFace->QueryInterface(__uuidof(IDWriteFontFace5), (void **)&f5))) {
      if (!f5->HasVariations()) {
        int w = (int)f5->GetWeight();
        if (static_weight == 0 || w < static_weight) static_weight = w;
      }
      f5->Release();
    }
    return S_OK;
  }
  STDMETHOD(DrawUnderline)(void *, FLOAT, FLOAT, DWRITE_UNDERLINE const *, IUnknown *) override { return S_OK; }
  STDMETHOD(DrawStrikethrough)(void *, FLOAT, FLOAT, DWRITE_STRIKETHROUGH const *, IUnknown *) override { return S_OK; }
  STDMETHOD(DrawInlineObject)(void *, FLOAT, FLOAT, IDWriteInlineObject *, BOOL, BOOL, IUnknown *) override {
    return S_OK;
  }
};

static void target_release_test(Target *t) {
  if (t->white) t->white->Release();
  if (t->black) t->black->Release();
  if (t->rt) t->rt->Release();
  if (t->bitmap) t->bitmap->Release();
  if (t->fine_black) t->fine_black->Release();
  if (t->fine_rt) t->fine_rt->Release();
  if (t->fine_bitmap) t->fine_bitmap->Release();
  target_scratch_free(t);
  *t = {};
}

static void test_color_probe_and_weight(void) {
  if (!dw || !d2d || !wic) return;
  const WCHAR s_ascii[] = {L'A', 0};
  const WCHAR s_cjk[] = {0x4E2D, 0};
  const WCHAR s_emoji[] = {0xD83D, 0xDE00, 0};
  const WCHAR *samples[3] = {s_ascii, s_cjk, s_emoji};
  const int lens[3] = {1, 1, 2};
  const int weights[3] = {400, 500, 700};
  for (int si = 0; si < 3; si++) {
    for (int wi = 0; wi < 3; wi++) {
      int w = weights[wi];
      IDWriteTextLayout *l1 = make_layout(samples[si], lens[si], 16.0, w, 0);
      IDWriteTextLayout *l2 = make_layout(samples[si], lens[si], 16.0, w, 0);
      CHECK(l1 != NULL && l2 != NULL);
      if (!l1 || !l2) {
        if (l1) l1->Release();
        if (l2) l2->Release();
        continue;
      }
      ClusterBounds cb = {};
      measure_bounds(l1, w, &cb);
      RefColorProbe ref;
      l2->Draw(NULL, &ref, 0, 0);
      CHECK(cb.valid);
      CHECK(cb.color == ref.color);
      if (w > 400 && w < 700) {
        CHECK(cb.static_weight == ref.static_weight);
      } else {
        CHECK(cb.static_weight == 0);
      }
      ClusterBounds ref_cb = cb;
      ref_cb.static_weight = ref.static_weight;
      CHECK(grown_fine(&cb, 16.0, w, 2.0) == grown_fine(&ref_cb, 16.0, w, 2.0));
      l1->Release();
      l2->Release();
    }
  }
}

static void test_lazy_target_and_failure_zero(void) {
  if (!dw || !d2d || !wic) return;
  text_scale = 2.0;
  const WCHAR sM[] = {L'M', 0};
  IDWriteTextLayout *l = make_layout(sM, 1, 16.0, 400, 0);
  CHECK(l != NULL);
  if (!l) return;
  ClusterBounds cb = {};
  measure_bounds(l, 400, &cb);

  // 1. draw_fine path (2.0x >= 15px and all 1.0x sizes) must NOT initialize t.rt or t.bitmap.
  Target t = {};
  t.d2d = d2d;
  t.wic = wic;
  Drawn d = {};
  draw_cluster(l, &cb, 2.0, 0.0, 16.0, 400, &t, &d);
  CHECK(d.px != NULL && d.pw > 0 && d.ph > 0);
  CHECK(t.rt == NULL && t.bitmap == NULL);
  CHECK(t.fine_rt != NULL);
  CHECK(d.bounds.valid && d.bounds.box_w == cb.box_w && d.bounds.box_h == cb.box_h);
  free(d.px);
  Drawn d_1x = {};
  draw_cluster(l, &cb, 1.0, 0.0, 12.0, 400, &t, &d_1x);
  CHECK(d_1x.px != NULL && d_1x.pw > 0 && d_1x.ph > 0);
  CHECK(t.rt == NULL && t.bitmap == NULL);
  free(d_1x.px);
  // At 1.25x with < 15px (10pt = 12.5px), small-gray direct target path stays untouched.
  Drawn d_hi_small = {};
  draw_cluster(l, &cb, 1.25, 0.0, 10.0, 400, &t, &d_hi_small);
  CHECK(d_hi_small.px != NULL && d_hi_small.pw > 0 && d_hi_small.ph > 0);
  CHECK(t.rt != NULL && t.bitmap != NULL);
  free(d_hi_small.px);
  target_release_test(&t);

  // 2. Forced target_ensure failure on non-fine path (1.25x, 10pt -> 12.5px < 15.0, t.d2d == NULL) must zero *d.
  Target t_fail = {};
  t_fail.d2d = NULL;
  t_fail.wic = wic;
  Drawn d_fail = {};
  draw_cluster(l, &cb, 1.25, 0.0, 10.0, 400, &t_fail, &d_fail);
  CHECK(d_fail.w == 0.0 && d_fail.h == 0.0 && d_fail.ox == 0.0 && d_fail.oy == 0.0);
  CHECK(d_fail.pw == 0 && d_fail.ph == 0 && d_fail.px == NULL && d_fail.color == 0);
  CHECK(!d_fail.bounds.valid);
  target_release_test(&t_fail);

  // 3. Forced draw_fine failure falling back to target_ensure failure (t.d2d == NULL) must also zero *d completely.
  Target t_fail2 = {};
  t_fail2.d2d = NULL;
  t_fail2.wic = wic;
  Drawn d_fail2 = {};
  draw_cluster(l, &cb, 2.0, 0.0, 16.0, 400, &t_fail2, &d_fail2);
  CHECK(d_fail2.w == 0.0 && d_fail2.h == 0.0 && d_fail2.ox == 0.0 && d_fail2.oy == 0.0);
  CHECK(d_fail2.pw == 0 && d_fail2.ph == 0 && d_fail2.px == NULL && d_fail2.color == 0);
  CHECK(!d_fail2.bounds.valid);
  target_release_test(&t_fail2);
  l->Release();
}

static void test_cross_phase_bounds_reuse(void) {
  if (!dw || !d2d || !wic) return;
  ahead_forget();
  text_scale = 2.0;
  int k = text_key(L"R", 16.0, 500, 0);
  CHECK(k >= 0);
  if (k < 0) return;

  // 1. Worker finishes phase 0 and produces Drawn::bounds; rasterize() backfills entry_at(k)->bounds from d.bounds.
  entry_at(k)->bounds = {};
  entry_at(k)->subs_queued = 0;
  int32_t keys0[1] = {k | (0 << 26)};
  mb_host_glyphs_ahead(keys0, 1);
  Ahead *a = k < ahead_of_cap ? ahead_of[k] : NULL;
  CHECK(a != NULL);
  if (!a) return;
  CHECK(!a->bounds.valid);
  IDWriteTextLayout *wl = layout_with(a->text, a->len, a->format, a->typography);
  CHECK(wl != NULL);
  if (!wl) return;
  ClusterBounds wcb = a->bounds;
  measure_bounds(wl, a->weight, &wcb);
  CHECK(wcb.valid && wcb.box_w > 0.0 && wcb.box_h > 0.0);
  Target wt = {};
  wt.d2d = d2d;
  wt.wic = wic;
  Drawn wd = {};
  draw_cluster(wl, &wcb, a->scale, sub_dx(0) / a->scale, a->size, a->weight, &wt, &wd);
  CHECK(wd.px != NULL && wd.bounds.valid);
  EnterCriticalSection(&ahead_lock);
  a->want_mask &= (uint8_t)~0x01;
  a->first_mask &= (uint8_t)~0x01;
  a->drawing_mask |= 0x01;
  LeaveCriticalSection(&ahead_lock);
  ahead_finish_phase(a, 0, true, wd);
  wl->Release();

  CHECK(!entry_at(k)->bounds.valid);
  rasterize(k | (0 << 26));
  CHECK(entry_at(k)->bounds.valid);
  CHECK(entry_at(k)->bounds.box_w == wcb.box_w && entry_at(k)->bounds.box_h == wcb.box_h);
  CHECK(entry_at(k)->bounds.x0 == wcb.x0 && entry_at(k)->bounds.y0 == wcb.y0);
  CHECK(entry_at(k)->bounds.x1 == wcb.x1 && entry_at(k)->bounds.y1 == wcb.y1);
  CHECK(entry_at(k)->bounds.base == wcb.base && entry_at(k)->bounds.static_weight == wcb.static_weight);

  // 2. Next ahead_enqueue_one copies valid e->bounds into a2->bounds by value.
  int32_t keys1[1] = {k | (1 << 26)};
  mb_host_glyphs_ahead(keys1, 1);
  Ahead *a2 = k < ahead_of_cap ? ahead_of[k] : NULL;
  CHECK(a2 != NULL);
  if (a2) {
    CHECK(a2->bounds.valid);
    CHECK(a2->bounds.box_w == wcb.box_w && a2->bounds.box_h == wcb.box_h);
  }

  // 3. All 4 subpixel phases produce byte-identical RGBA and geometry when reusing ClusterBounds + SetMaxWidth/Height.
  Target t_ref = {};
  t_ref.d2d = d2d;
  t_ref.wic = wic;
  for (int s = 0; s < SUB_COUNT; s++) {
    IDWriteTextLayout *l_ref = layout_with(entry_at(k)->len ? entry_text(entry_at(k)) : L"", entry_at(k)->len,
                                           format_for(entry_at(k)->size, entry_at(k)->weight, entry_at(k)->style),
                                           typography_for(entry_at(k)->style));
    IDWriteTextLayout *l_reuse = layout_with(entry_at(k)->len ? entry_text(entry_at(k)) : L"", entry_at(k)->len,
                                             format_for(entry_at(k)->size, entry_at(k)->weight, entry_at(k)->style),
                                             typography_for(entry_at(k)->style));
    CHECK(l_ref != NULL && l_reuse != NULL);
    if (!l_ref || !l_reuse) {
      if (l_ref) l_ref->Release();
      if (l_reuse) l_reuse->Release();
      continue;
    }
    ClusterBounds cb_ref = {};
    measure_bounds(l_ref, entry_at(k)->weight, &cb_ref);
    ClusterBounds cb_reuse = entry_at(k)->bounds;
    measure_bounds(l_reuse, entry_at(k)->weight, &cb_reuse);
    CHECK(l_reuse->GetMaxWidth() == (FLOAT)cb_reuse.box_w && l_reuse->GetMaxHeight() == (FLOAT)cb_reuse.box_h);
    Drawn d_ref = {}, d_reuse = {};
    draw_cluster(l_ref, &cb_ref, text_scale, sub_dx(s) / text_scale, entry_at(k)->size, entry_at(k)->weight, &t_ref, &d_ref);
    draw_cluster(l_reuse, &cb_reuse, text_scale, sub_dx(s) / text_scale, entry_at(k)->size, entry_at(k)->weight, &wt,
                 &d_reuse);
    CHECK(d_ref.pw == d_reuse.pw && d_ref.ph == d_reuse.ph);
    CHECK(d_ref.w == d_reuse.w && d_ref.h == d_reuse.h && d_ref.ox == d_reuse.ox && d_ref.oy == d_reuse.oy);
    CHECK(d_ref.color == d_reuse.color);
    CHECK(d_ref.px != NULL && d_reuse.px != NULL);
    if (d_ref.px && d_reuse.px && d_ref.pw == d_reuse.pw && d_ref.ph == d_reuse.ph) {
      CHECK(memcmp(d_ref.px, d_reuse.px, (size_t)d_ref.pw * (size_t)d_ref.ph * 4) == 0);
    }
    free(d_ref.px);
    free(d_reuse.px);
    l_ref->Release();
    l_reuse->Release();
  }
  target_release_test(&t_ref);
  target_release_test(&wt);
  ahead_forget();
  drain_ahead_queues_test();
  free(held_px);
  held_px = NULL;
  held_key = -1;
}

static void test_ahead_reenqueue_after_eviction(void) {
  ahead_forget();
  drain_ahead_queues_test();
  text_scale = 2.0;
  int k = text_key(L"E", 16.0, 400, 0);
  CHECK(k >= 0);
  if (k < 0) return;

  // 1. Enqueue phase 0, consume & free Ahead (ahead_of[k] == NULL), then re-request phase 0: must re-enqueue and keep subs_queued.
  int32_t k_sub0[1] = {k | (0 << 26)};
  mb_host_glyphs_ahead(k_sub0, 1);
  CHECK(entry_at(k)->subs_queued == 0x01);
  Ahead *a = k < ahead_of_cap ? ahead_of[k] : NULL;
  CHECK(a != NULL);
  if (!a) return;
  Drawn wd = {};
  wd.pw = 2;
  wd.ph = 2;
  wd.px = (uint8_t *)calloc(2 * 2, 4);
  EnterCriticalSection(&ahead_lock);
  a->want_mask = 0;
  a->first_mask = 0;
  a->drawing_mask = 0x01;
  LeaveCriticalSection(&ahead_lock);
  CHECK(ahead_begin_phase(a, 0));
  ahead_finish_phase(a, 0, true, wd);
  Drawn taken = {};
  CHECK(drawn_ahead(k, 0, &taken));
  free(taken.px);
  CHECK(ahead_of[k] == NULL);
  CHECK(entry_at(k)->subs_queued == 0x01);

  mb_host_glyphs_ahead(k_sub0, 1);
  Ahead *a2 = k < ahead_of_cap ? ahead_of[k] : NULL;
  CHECK(a2 != NULL);
  CHECK(entry_at(k)->subs_queued == 0x01);
  if (a2) {
    CHECK(a2->want_mask == 0x01);
    CHECK(a2->first_mask == 0x01);
  }

  // 2. Same Ahead with multiple phases: take phase 0 while other phases remain, then re-request phase 0.
  int32_t k_sub2[1] = {k | (2 << 26)};
  mb_host_glyphs_ahead(k_sub2, 1);
  CHECK(entry_at(k)->subs_queued == 0x0F);
  CHECK(ahead_of[k] == a2);
  if (a2) {
    Drawn wd0 = {};
    wd0.pw = 2;
    wd0.ph = 2;
    wd0.px = (uint8_t *)calloc(2 * 2, 4);
    EnterCriticalSection(&ahead_lock);
    a2->want_mask &= (uint8_t)~0x01;
    a2->first_mask &= (uint8_t)~0x01;
    a2->drawing_mask |= 0x01;
    LeaveCriticalSection(&ahead_lock);
    CHECK(ahead_begin_phase(a2, 0));
    ahead_finish_phase(a2, 0, true, wd0);
    Drawn t0 = {};
    CHECK(drawn_ahead(k, 0, &t0));
    free(t0.px);
    CHECK(ahead_of[k] == a2);
    CHECK((a2->want_mask & 0x01) == 0 && (a2->have_mask & 0x01) == 0);

    // Re-request phase 0 on the still-alive Ahead: bit 0 must be added back to want_mask & first_mask.
    mb_host_glyphs_ahead(k_sub0, 1);
    CHECK((a2->want_mask & 0x01) != 0);
    CHECK((a2->first_mask & 0x01) != 0);

    // 3a. Race Order 1: foreground marks skip_mask -> re-request clears skip_mask BEFORE worker calls ahead_begin_phase ->
    //     ahead_begin_phase returns true -> ahead_finish_phase retains bitmap in have_mask -> drawn_ahead retrieves it.
    EnterCriticalSection(&ahead_lock);
    a2->want_mask &= (uint8_t)~0x01;
    a2->first_mask &= (uint8_t)~0x01;
    a2->drawing_mask |= 0x01;
    LeaveCriticalSection(&ahead_lock);
    Drawn miss1 = {};
    CHECK(!drawn_ahead(k, 0, &miss1));
    EnterCriticalSection(&ahead_lock);
    CHECK((a2->drawing_mask & 0x01) != 0 && (a2->skip_mask & 0x01) != 0);
    LeaveCriticalSection(&ahead_lock);

    mb_host_glyphs_ahead(k_sub0, 1);
    EnterCriticalSection(&ahead_lock);
    CHECK((a2->skip_mask & 0x01) == 0 && (a2->drawing_mask & 0x01) != 0);
    LeaveCriticalSection(&ahead_lock);

    CHECK(ahead_begin_phase(a2, 0));
    Drawn wd_keep1 = {};
    wd_keep1.pw = 3;
    wd_keep1.ph = 3;
    wd_keep1.px = (uint8_t *)malloc(3 * 3 * 4);
    memset(wd_keep1.px, 0x5A, 3 * 3 * 4);
    ahead_finish_phase(a2, 0, true, wd_keep1);
    EnterCriticalSection(&ahead_lock);
    CHECK((a2->have_mask & 0x01) != 0);
    LeaveCriticalSection(&ahead_lock);
    Drawn got1 = {};
    CHECK(drawn_ahead(k, 0, &got1));
    CHECK(got1.pw == 3 && got1.ph == 3 && got1.px != NULL && got1.px[0] == 0x5A);
    free(got1.px);

    // 3b. Race Order 2: foreground marks skip_mask -> worker calls ahead_begin_phase first (returns false and atomically
    //     clears drawing_mask & skip_mask) -> re-request re-adds bit 0 to want_mask & first_mask -> next worker claims
    //     bit 0, ahead_begin_phase returns true, ahead_finish_phase stores bitmap -> drawn_ahead retrieves it.
    mb_host_glyphs_ahead(k_sub0, 1);
    EnterCriticalSection(&ahead_lock);
    a2->want_mask &= (uint8_t)~0x01;
    a2->first_mask &= (uint8_t)~0x01;
    a2->drawing_mask |= 0x01;
    LeaveCriticalSection(&ahead_lock);
    Drawn miss2 = {};
    CHECK(!drawn_ahead(k, 0, &miss2));
    EnterCriticalSection(&ahead_lock);
    CHECK((a2->drawing_mask & 0x01) != 0 && (a2->skip_mask & 0x01) != 0);
    LeaveCriticalSection(&ahead_lock);

    CHECK(!ahead_begin_phase(a2, 0));
    EnterCriticalSection(&ahead_lock);
    CHECK((a2->drawing_mask & 0x01) == 0 && (a2->skip_mask & 0x01) == 0);
    LeaveCriticalSection(&ahead_lock);

    mb_host_glyphs_ahead(k_sub0, 1);
    EnterCriticalSection(&ahead_lock);
    CHECK((a2->want_mask & 0x01) != 0 && (a2->first_mask & 0x01) != 0);
    a2->want_mask &= (uint8_t)~0x01;
    a2->first_mask &= (uint8_t)~0x01;
    a2->drawing_mask |= 0x01;
    LeaveCriticalSection(&ahead_lock);

    CHECK(ahead_begin_phase(a2, 0));
    Drawn wd_keep2 = {};
    wd_keep2.pw = 4;
    wd_keep2.ph = 4;
    wd_keep2.px = (uint8_t *)malloc(4 * 4 * 4);
    memset(wd_keep2.px, 0xA5, 4 * 4 * 4);
    ahead_finish_phase(a2, 0, true, wd_keep2);
    Drawn got2 = {};
    CHECK(drawn_ahead(k, 0, &got2));
    CHECK(got2.pw == 4 && got2.ph == 4 && got2.px != NULL && got2.px[0] == 0xA5);
    free(got2.px);
  }

  // 4. After ahead_forget(), re-requesting phase 0 starts cleanly again.
  ahead_forget();
  drain_ahead_queues_test();
  CHECK(entry_at(k)->subs_queued == 0);
  mb_host_glyphs_ahead(k_sub0, 1);
  CHECK(entry_at(k)->subs_queued == 0x01);
  CHECK(ahead_of[k] != NULL && ahead_of[k]->want_mask == 0x01 && ahead_of[k]->first_mask == 0x01);

  ahead_forget();
  drain_ahead_queues_test();
}

static void test_order_slot_o1_cleanup(void) {
  ahead_forget();
  drain_ahead_queues_test();
  text_scale = 2.0;

  // 1. Enqueue 300 distinct glyphs (> 256 initial order_cap) to exercise ahead_order growth and order_slot reindexing.
  const int N = 300;
  int keys[N];
  for (int i = 0; i < N; i++) {
    WCHAR ch[3] = {(WCHAR)(0x4E00 + i), (WCHAR)(L'A' + (i % 26)), 0};
    keys[i] = text_key(ch, 16.0, 400, 0);
    CHECK(keys[i] >= 0);
    int32_t req = keys[i] | (0 << 26);
    mb_host_glyphs_ahead(&req, 1);
  }
  CHECK(order_cap >= 512);
  CHECK(order_n == N);
  for (int i = 0; i < N; i++) {
    Ahead *a = ahead_of[keys[i]];
    CHECK(a != NULL);
    if (a) {
      CHECK(a->order_slot >= 0 && a->order_slot < order_cap);
      CHECK(ahead_order[a->order_slot] == a);
    }
  }

  // 2. Out-of-order drawn_ahead removal (middle, back, front) clears exact slot in O(1) with no dangling pointers.
  int remove_idx[5] = {150, N - 1, 0, 255, 77};
  for (int r = 0; r < 5; r++) {
    int k = keys[remove_idx[r]];
    Ahead *a = ahead_of[k];
    CHECK(a != NULL);
    if (!a) continue;
    int old_slot = a->order_slot;
    Drawn d = {};
    CHECK(!drawn_ahead(k, 0, &d));
    CHECK(ahead_of[k] == NULL);
    CHECK(ahead_order[old_slot] == NULL);
  }
  // Remaining live entries must still point to their exact slot.
  for (int i = 0; i < N; i++) {
    Ahead *a = ahead_of[keys[i]];
    if (!a) continue;
    CHECK(a->order_slot >= 0 && a->order_slot < order_cap);
    CHECK(ahead_order[a->order_slot] == a);
  }

  // 3. Evict via drop_oldest_drawn() and verify front slot cleared cleanly.
  int live_before = 0;
  for (int i = 0; i < N; i++)
    if (ahead_of[keys[i]]) live_before++;
  CHECK(drop_oldest_drawn());
  int live_after = 0;
  for (int i = 0; i < N; i++) {
    Ahead *a = ahead_of[keys[i]];
    if (!a) continue;
    live_after++;
    CHECK(a->order_slot >= 0 && a->order_slot < order_cap);
    CHECK(ahead_order[a->order_slot] == a);
  }
  CHECK(live_after == live_before - 1);

  // 4. ahead_forget() clears all remaining slots cleanly.
  ahead_forget();
  drain_ahead_queues_test();
  CHECK(order_n == 0);
  for (int i = 0; i < N; i++) CHECK(ahead_of[keys[i]] == NULL);
  for (int i = 0; i < order_cap; i++) CHECK(ahead_order[i] == NULL);
}

static bool has_feature(IDWriteTypography *t, DWRITE_FONT_FEATURE_TAG tag) {
  if (!t) return false;
  UINT32 n = t->GetFontFeatureCount();
  for (UINT32 i = 0; i < n; i++) {
    DWRITE_FONT_FEATURE f;
    if (SUCCEEDED(t->GetFontFeature(i, &f)) && f.nameTag == tag && f.parameter == 1) return true;
  }
  return false;
}

// `text` shaped as mb_host_shape shapes it: its clusters' advances summed, how many clusters in `clusters`
static double shaped_width(const wchar_t *text, int32_t style, int32_t *clusters) {
  int32_t len = (int32_t)wcslen(text);
  moonbit_string_t s = moonbit_make_string_raw(len);
  memcpy(s, text, sizeof(wchar_t) * (size_t)len);
  const int32_t cap = 64;
  uint32_t *mem = (uint32_t *)calloc(1, 8 + sizeof(double) * 4 * cap);
  if (!mem) abort();
  mem[0] = (uint32_t)(4 * cap);
  double *out = (double *)(mem + 2);
  int32_t k = mb_host_shape(s, 15.0, 400, style, out);
  double w = 0;
  for (int32_t i = 0; i < k; i++) w += out[i * 4 + 2];
  *clusters = k;
  free(mem);
  free((uint32_t *)s - 2);
  return w;
}

static void test_diagonal_fractions(void) {
  int32_t n0 = 0, n1 = 0;
  double w0 = shaped_width(L"1/2", 0, &n0);
  double w1 = shaped_width(L"1/2", 128, &n1);
  if (!dw) return;
  IDWriteTypography *frac = typography_for(128);
  IDWriteTypography *tab = typography_for(32);
  IDWriteTypography *both = typography_for(32 | 128);
  CHECK(frac != NULL && frac != tab && both != frac && both != tab);
  CHECK(has_feature(frac, DWRITE_FONT_FEATURE_TAG_FRACTIONS));
  CHECK(!has_feature(frac, DWRITE_FONT_FEATURE_TAG_TABULAR_FIGURES));
  CHECK(has_feature(both, DWRITE_FONT_FEATURE_TAG_FRACTIONS) && has_feature(both, DWRITE_FONT_FEATURE_TAG_TABULAR_FIGURES));
  CHECK(!has_feature(tab, DWRITE_FONT_FEATURE_TAG_FRACTIONS));
  CHECK(typography_for(0) == NULL);
  CHECK(text_key(L"1", 15.0, 400, 128) != text_key(L"1", 15.0, 400, 0));
  CHECK(n0 > 0 && n1 > 0);
  CHECK(w1 <= w0 + 1e-6);
  printf("diagonal_fractions: 1/2 %.3f unset, %.3f with frac\n", w0, w1);
}

static void test_face_slots_32_and_ligatures(void) {
  init();
  if (!dw) return;
  const wchar_t *fam = L"Segoe UI";
  int32_t flen = (int32_t)wcslen(fam);
  moonbit_string_t sfam = moonbit_make_string_raw(flen);
  memcpy(sfam, fam, sizeof(wchar_t) * (size_t)flen);

  // 1. Slot 30 (< MB_FACES = 32): register system family, toggle ligatures, then clear.
  int32_t ok30 = mb_host_face_add_family(30, sfam);
  CHECK(ok30 == 1);
  CHECK(face_id(30 << 8) == 30);
  int gen_before = face_gen[30];
  mb_host_face_set_ligatures(30, 0);
  CHECK(faces[30].no_lig == true);
  CHECK(face_gen[30] == gen_before + 1);
  mb_host_face_clear(30);
  CHECK(faces[30].no_lig == false);
  CHECK(face_id(30 << 8) == 0);

  // 2. Slot 31 (face_sys_default): even when slot 1 is registered, slot 31 resolves back to 0 (system default).
  int32_t ok1 = mb_host_face_add_family(1, sfam);
  CHECK(ok1 == 1);
  CHECK(face_id(0) == 1);
  CHECK(face_id(31 << 8) == 0);
  mb_host_face_clear(1);
  CHECK(face_id(0) == 0);

  // 3. Out-of-bounds slot 32: safely ignored.
  CHECK(mb_host_face_add_family(32, sfam) == 0);
  mb_host_face_set_ligatures(32, 0);
  mb_host_face_clear(32);

  free((uint32_t *)sfam - 2);
}

// (the system's family `name` has code point `cp`)
static bool family_has(const WCHAR *name, UINT32 cp) {
  IDWriteFontCollection *fc = NULL;
  IDWriteFontFamily *fam = NULL;
  IDWriteFont *font = NULL;
  UINT32 at = 0;
  BOOL there = FALSE, has = FALSE;
  if (SUCCEEDED(dw->GetSystemFontCollection(&fc, FALSE)) && fc && SUCCEEDED(fc->FindFamilyName(name, &at, &there)) &&
      there && SUCCEEDED(fc->GetFontFamily(at, &fam)) &&
      SUCCEEDED(fam->GetFirstMatchingFont(DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STRETCH_NORMAL, DWRITE_FONT_STYLE_NORMAL,
                                          &font)))
    font->HasCharacter(cp, &has);
  if (font) font->Release();
  if (fam) fam->Release();
  if (fc) fc->Release();
  return has != FALSE;
}

// The family the one character `cp` is drawn in, laid out in `style` (make_layout: its fallback), "" where it is not
// drawn alone from one font face
static void drawn_family(UINT32 cp, int style, WCHAR *out, UINT32 cap) {
  out[0] = 0;
  WCHAR s[2] = {(WCHAR)cp, 0};
  IDWriteTextLayout *l = make_layout(s, 1, 15.0, 400, style);
  if (!l) return;
  ClusterBounds cb = {};
  SoloRun solo = {};
  if (measure_bounds(l, 400, &cb, &solo) && solo.face) {
    IDWriteFontCollection *fc = NULL;
    IDWriteFont *font = NULL;
    IDWriteFontFamily *fam = NULL;
    IDWriteLocalizedStrings *names = NULL;
    if (SUCCEEDED(dw->GetSystemFontCollection(&fc, FALSE)) && fc && SUCCEEDED(fc->GetFontFromFontFace(solo.face, &font)) &&
        SUCCEEDED(font->GetFontFamily(&fam)) && SUCCEEDED(fam->GetFamilyNames(&names)))
      names->GetString(0, out, cap);
    if (names) names->Release();
    if (fam) fam->Release();
    if (font) font->Release();
    if (fc) fc->Release();
  }
  solo_release(&solo);
  l->Release();
}

static moonbit_string_t wide_str(const wchar_t *w) {
  int32_t n = (int32_t)wcslen(w);
  moonbit_string_t s = moonbit_make_string_raw(n);
  memcpy(s, w, sizeof(wchar_t) * (size_t)n);
  return s;
}

// What a face falls back to (mb_host_face_set_fallback): the code face in Consolas falling back to face 9 (a system
// family that has a symbol Consolas lacks, and the system's own fallback draws in another): the symbol drawn in face 9,
// Consolas' own letters in Consolas, its lines measured in Consolas alone; set again, to itself or out of range,
// nothing changes; what falls back to a face changes with it; cleared, the system's fallback again. Fallbacks held
// and let go of in balance (fallback_for_locked AddRef'd, the face's own let go of as it is cleared).
static void test_face_fallback_chain(void) {
  init();
  if (!dw || !system_family(L"Consolas")) return;
  static const UINT32 cps[] = {0x25CB, 0x25A0, 0x2605, 0x2606, 0x25CF};
  static const WCHAR *fbs[] = {L"Courier New", L"Lucida Console", L"Segoe UI Symbol", L"Cambria Math", L"Arial"};
  moonbit_string_t consolas = wide_str(L"Consolas");
  CHECK(mb_host_face_add_family(3, consolas) == 1);
  UINT32 cp = 0;
  const WCHAR *fb_name = NULL;
  WCHAR sys_drawn[128];
  for (size_t i = 0; i < sizeof cps / sizeof cps[0] && !fb_name; i++) {
    if (family_has(L"Consolas", cps[i])) continue;
    drawn_family(cps[i], 2, sys_drawn, 128);
    for (size_t j = 0; j < sizeof fbs / sizeof fbs[0]; j++) {
      if (system_family(fbs[j]) && family_has(fbs[j], cps[i]) && wcscmp(sys_drawn, fbs[j]) != 0) {
        cp = cps[i];
        fb_name = fbs[j];
        break;
      }
    }
  }
  if (!fb_name) {
    printf("face_fallback_chain: skipped (no symbol Consolas lacks that another family has)\n");
    mb_host_face_clear(3);
    return;
  }
  moonbit_string_t fbfam = wide_str(fb_name);
  CHECK(mb_host_face_add_family(9, fbfam) == 1);
  double m0[6], m1[6];
  mb_host_font_metrics_base(15.0, 400, 2, m0);
  int32_t gen = generation;
  mb_host_face_set_fallback(3, 9);
  CHECK(faces[3].fallback == 9);
  CHECK(faces[9].as_fallback != NULL);
  CHECK(generation != gen);
  IDWriteFontFallback *got = fallback_for_locked(2);
  CHECK(got == faces[9].as_fallback);
  if (got) got->Release();
  got = fallback_for_locked(0);
  CHECK(got == fallback);
  if (got) got->Release();
  WCHAR drawn[128];
  drawn_family(cp, 2, drawn, 128);
  CHECK(wcscmp(drawn, fb_name) == 0);
  drawn_family('a', 2, drawn, 128);
  CHECK(wcscmp(drawn, L"Consolas") == 0);
  mb_host_font_metrics_base(15.0, 400, 2, m1);
  for (int i = 0; i < 3; i++) CHECK(m0[i] == m1[i]);

  // (set again, to itself, out of range: nothing changes)
  gen = generation;
  int epoch = face_epoch.load();
  mb_host_face_set_fallback(3, 9);
  mb_host_face_set_fallback(0, 9);
  mb_host_face_set_fallback(32, 9);
  CHECK(generation == gen && face_epoch.load() == epoch);
  mb_host_face_set_fallback(3, 3);
  CHECK(faces[3].fallback == 0);
  mb_host_face_set_fallback(3, 9);

  // what falls back to face 9 changes with it: face 12 (tried out) alone where only it does
  CHECK(mb_host_face_add_family(12, consolas) == 1);
  mb_host_face_set_fallback(12, 9);
  int fg12 = face_gen[12];
  gen = generation;
  mb_host_face_set_ligatures(9, 0);
  CHECK(face_gen[12] == fg12 + 1);
  CHECK(generation != gen);
  mb_host_face_set_fallback(3, 0);
  fg12 = face_gen[12];
  int fg13 = face_gen[13];
  gen = generation;
  mb_host_face_set_ligatures(9, 1);
  CHECK(face_gen[12] == fg12 + 1 && face_gen[13] == fg13);
  CHECK(generation == gen);
  drawn_family(cp, 12 << 8, drawn, 128);
  CHECK(wcscmp(drawn, fb_name) == 0);

  // the face fallen back to given up: its fallback let go of, the system's again
  mb_host_face_set_fallback(3, 9);
  mb_host_face_clear(9);
  CHECK(faces[9].as_fallback == NULL);
  got = fallback_for_locked(2);
  CHECK(got == fallback);
  if (got) got->Release();
  drawn_family(cp, 2, drawn, 128);
  CHECK(wcscmp(drawn, fb_name) != 0);
  // given again: its fallback made anew as it is given, what falls back to it set in it again
  CHECK(mb_host_face_add_family(9, fbfam) == 1);
  CHECK(faces[9].as_fallback != NULL);
  drawn_family(cp, 2, drawn, 128);
  CHECK(wcscmp(drawn, fb_name) == 0);
  mb_host_face_clear(12);
  CHECK(faces[12].fallback == 0);
  mb_host_face_set_fallback(14, 9);
  int fg14 = face_gen[14];
  mb_host_face_clear(14);
  CHECK(faces[14].fallback == 0 && face_gen[14] == fg14 + 1);
  mb_host_face_clear(3);
  mb_host_face_clear(9);
  CHECK(faces[3].fallback == 0 && faces[9].as_fallback == NULL);
  free((uint32_t *)consolas - 2);
  free((uint32_t *)fbfam - 2);
  printf("face_fallback_chain: ok\n");
}

static void test_ahead_lookahead_pop_and_fg_flush(void) {
  ahead_forget();
  drain_ahead_queues_test();
  text_scale = 2.0;

  // 1. queue_pop_at preserves exact order across offset 0, middle, back, and circular buffer wrap-around.
  AheadQueue q = {};
  Ahead dummy[8] = {};
  for (int i = 0; i < 8; i++) dummy[i].key = i;
  for (int i = 0; i < 6; i++) queue_push(&q, &dummy[i], 1);  // [0, 1, 2, 3, 4, 5]
  CHECK(queue_pop_at(&q, 2).a == &dummy[2]);                 // -> [0, 1, 3, 4, 5]
  CHECK(queue_pop_at(&q, 0).a == &dummy[0]);                 // -> [1, 3, 4, 5]
  CHECK(queue_pop_at(&q, 3).a == &dummy[5]);                 // -> [1, 3, 4]
  CHECK(queue_pop(&q).a == &dummy[1]);                       // -> [3, 4]
  CHECK(queue_pop(&q).a == &dummy[3]);                       // -> [4]
  CHECK(queue_pop(&q).a == &dummy[4]);                       // -> []
  CHECK(q.n == 0);
  // Advance head near end of cap to exercise wrap-around.
  q.head = q.cap - 2;
  queue_push(&q, &dummy[0], 1);
  queue_push(&q, &dummy[1], 1);
  queue_push(&q, &dummy[2], 1);
  queue_push(&q, &dummy[3], 1);
  queue_push(&q, &dummy[4], 1);  // wraps around cap boundary: [0, 1, 2, 3, 4]
  CHECK(queue_pop_at(&q, 3).a == &dummy[3]);  // -> [0, 1, 2, 4]
  CHECK(queue_pop(&q).a == &dummy[0]);
  CHECK(queue_pop(&q).a == &dummy[1]);
  CHECK(queue_pop(&q).a == &dummy[2]);
  CHECK(queue_pop(&q).a == &dummy[4]);
  CHECK(q.n == 0);
  free(q.at);

  // 2. If a 3rd distinct phase is also rasterized mid-paint before mb_text_flush_ahead(), only the 4th phase is queued.
  int kt = text_key(L"T", 16.0, 400, 0);
  CHECK(kt >= 0);
  rasterize(kt | (0 << 26));
  CHECK(ahead_in_paint_local && n_fg_pending == 0);

  // 2b. While ahead_in_paint_local is true, mb_host_glyphs_ahead routes new items to ahead_paint (not ahead_first).
  int kp = text_key(L"P", 16.0, 400, 0);
  CHECK(kp >= 0);
  int32_t req_p[1] = {kp | (0 << 26)};
  int first_before = ahead_first.n;
  int paint_before = ahead_paint.n;
  mb_host_glyphs_ahead(req_p, 1);
  CHECK(ahead_paint.n == paint_before + 1);
  CHECK(ahead_first.n == first_before);

  rasterize(kt | (1 << 26));
  CHECK(n_fg_pending == 1);
  rasterize(kt | (2 << 26));
  CHECK(n_fg_pending == 2);
  CHECK(entry_at(kt)->subs_queued == 0x07);
  mb_text_flush_ahead();
  CHECK(!ahead_in_paint_local && !ahead_in_paint && n_fg_pending == 0);
  CHECK(entry_at(kt)->subs_queued == 0x0F);
  Ahead *at = kt < ahead_of_cap ? ahead_of[kt] : NULL;
  CHECK(at != NULL);
  if (at) {
    CHECK(at->want_mask == (1 << 3));
    CHECK(at->first_mask == 0);
  }

  // 3. mb_host_atlas_generation() acts as frame-start fallback flush if rasterize() ran outside present.
  int kg = text_key(L"G", 16.0, 400, 0);
  CHECK(kg >= 0);
  rasterize(kg | (0 << 26));
  rasterize(kg | (1 << 26));
  CHECK(ahead_in_paint_local && n_fg_pending == 1);
  (void)mb_host_atlas_generation();
  CHECK(!ahead_in_paint_local && !ahead_in_paint && n_fg_pending == 0);
  CHECK(entry_at(kg)->subs_queued == 0x0F);

  // 4. ahead_finish_phase_ex propagates d.bounds into a->bounds and supports fused unref.
  if (at) {
    EnterCriticalSection(&ahead_lock);
    at->want_mask = 0;
    at->drawing_mask = (1 << 3);
    at->bounds = {};
    int refs_before = at->refs;
    at->refs++;
    LeaveCriticalSection(&ahead_lock);
    Drawn d = {};
    d.pw = 2;
    d.ph = 2;
    d.px = (uint8_t *)calloc(2 * 2, 4);
    d.bounds.valid = true;
    d.bounds.box_w = 12.5;
    d.bounds.box_h = 18.0;
    bool free_it = false;
    ahead_finish_phase_ex(at, 3, true, d, true, &free_it);
    CHECK(!free_it);
    EnterCriticalSection(&ahead_lock);
    CHECK(at->refs == refs_before);
    CHECK(at->bounds.valid && at->bounds.box_w == 12.5 && at->bounds.box_h == 18.0);
    CHECK((at->have_mask & (1 << 3)) != 0);
    LeaveCriticalSection(&ahead_lock);
  }

  // 5. ahead_forget() clears ahead_in_paint and pending fg_pending cleanly.
  rasterize(kt | (3 << 26));
  ahead_forget();
  drain_ahead_queues_test();
  CHECK(!ahead_in_paint_local && !ahead_in_paint && n_fg_pending == 0);
  free(held_px);
  held_px = NULL;
  held_key = -1;
}

static bool pop_one_worker_claim_test(Ahead **out_a, uint8_t *out_claim, int *out_prio) {
  EnterCriticalSection(&ahead_lock);
  for (;;) {
    Ahead *a = NULL;
    uint8_t claim = 0;
    int prio = THREAD_PRIORITY_BELOW_NORMAL;
    Ahead *to_free = NULL;
    if (ahead_try_claim_locked(&a, &claim, &prio, &to_free)) {
      LeaveCriticalSection(&ahead_lock);
      *out_a = a;
      *out_claim = claim;
      if (out_prio) *out_prio = prio;
      return true;
    }
    if (to_free) {
      LeaveCriticalSection(&ahead_lock);
      ahead_free(to_free);
      EnterCriticalSection(&ahead_lock);
      continue;
    }
    LeaveCriticalSection(&ahead_lock);
    return false;
  }
}

static void release_worker_claim_test(Ahead *a, uint8_t claim) {
  EnterCriticalSection(&ahead_lock);
  a->drawing_mask &= (uint8_t)~claim;
  bool free_it = ahead_unref(a);
  LeaveCriticalSection(&ahead_lock);
  if (free_it) ahead_free(a);
}

static void test_paint_mask_dual_queue_and_first_block_priority(void) {
  ahead_forget();
  drain_ahead_queues_test();
  text_scale = 2.0;

  // 1. Same glyph key in both ahead_first (phase 0) and ahead_paint (phase 2 via MB_AHEAD_PAINT_BIT):
  //    ahead_paint must claim phase 2 (0x04), NOT phase 0 (0x01); then ahead_first claims phase 0 (0x01).
  int k1 = text_key(L"Q", 16.0, 400, 0);
  CHECK(k1 >= 0);
  int32_t lay_req[1] = {k1 | (0 << 26)};
  mb_host_glyphs_ahead(lay_req, 1);
  CHECK(ahead_first.n == 1 && ahead_paint.n == 0);
  CHECK(!ahead_in_paint_local && !ahead_in_paint);

  int32_t paint_req[1] = {k1 | (2 << 26) | MB_AHEAD_PAINT_BIT};
  mb_host_glyphs_ahead(paint_req, 1);
  CHECK(ahead_paint.n == 1);
  CHECK(ahead_in_paint_local && ahead_in_paint);
  Ahead *a1 = k1 < ahead_of_cap ? ahead_of[k1] : NULL;
  CHECK(a1 != NULL);
  if (a1) {
    CHECK(a1->first_mask == (1 << 0));
    CHECK(a1->paint_mask == (1 << 2));
  }

  Ahead *got = NULL;
  uint8_t claim = 0;
  int prio = 0;
  CHECK(pop_one_worker_claim_test(&got, &claim, &prio));
  CHECK(got == a1 && prio == THREAD_PRIORITY_NORMAL && claim == (uint8_t)(1 << 2) && ahead_paint.n == 0 && ahead_first.n == 1);
  release_worker_claim_test(got, claim);

  CHECK(pop_one_worker_claim_test(&got, &claim, &prio));
  CHECK(got == a1 && prio == THREAD_PRIORITY_NORMAL && claim == (uint8_t)(1 << 0) && ahead_first.n == 0);
  release_worker_claim_test(got, claim);

  // 2. Promote an already-queued ahead_first phase 0 into ahead_paint via MB_AHEAD_PAINT_BIT:
  //    ahead_paint claims phase 0 (0x01) and stale ahead_first slot is skipped/unreffed cleanly with zero leak.
  ahead_forget();
  drain_ahead_queues_test();
  int k2 = text_key(L"R", 16.0, 400, 0);
  CHECK(k2 >= 0);
  int32_t lay2[1] = {k2 | (0 << 26)};
  mb_host_glyphs_ahead(lay2, 1);
  Ahead *a2 = k2 < ahead_of_cap ? ahead_of[k2] : NULL;
  CHECK(a2 != NULL);
  int32_t promote2[1] = {k2 | (0 << 26) | MB_AHEAD_PAINT_BIT};
  mb_host_glyphs_ahead(promote2, 1);
  CHECK(ahead_paint.n == 1 && ahead_first.n == 1);
  if (a2) {
    CHECK(a2->paint_mask == (1 << 0));
    CHECK(a2->first_mask == 0);
  }
  CHECK(pop_one_worker_claim_test(&got, &claim, &prio));
  CHECK(got == a2 && prio == THREAD_PRIORITY_NORMAL && claim == (uint8_t)(1 << 0));
  release_worker_claim_test(got, claim);
  // Stale ahead_first entry must be skipped and unreffed cleanly (no remaining claimable items).
  CHECK(!pop_one_worker_claim_test(&got, &claim, &prio));
  CHECK(ahead_first.n == 0);
  if (a2) CHECK(a2->refs == 1);

  // 3. First missing paint block with layout backlog and ZERO foreground rasterize() misses:
  //    after mb_text_flush_ahead() resets ahead_in_paint, dispatching MB_AHEAD_PAINT_BIT routes straight to
  //    ahead_paint, sets ahead_in_paint = true, and is popped before layout backlog in ahead_first.
  ahead_forget();
  drain_ahead_queues_test();
  mb_text_flush_ahead();
  CHECK(!ahead_in_paint_local && !ahead_in_paint);
  int kb0 = text_key(L"X", 16.0, 400, 0);
  int kb1 = text_key(L"Y", 16.0, 400, 0);
  int kp0 = text_key(L"Z", 16.0, 400, 0);
  CHECK(kb0 >= 0 && kb1 >= 0 && kp0 >= 0);
  int32_t backlog[2] = {kb0 | (0 << 26), kb1 | (0 << 26)};
  mb_host_glyphs_ahead(backlog, 2);
  CHECK(ahead_first.n == 2 && ahead_paint.n == 0);
  CHECK(!ahead_in_paint_local && !ahead_in_paint);

  int32_t first_block[1] = {kp0 | (1 << 26) | MB_AHEAD_PAINT_BIT};
  mb_host_glyphs_ahead(first_block, 1);
  CHECK(ahead_paint.n == 1 && ahead_first.n == 2);
  CHECK(ahead_in_paint_local && ahead_in_paint);

  CHECK(pop_one_worker_claim_test(&got, &claim, &prio));
  CHECK(got != NULL && got->key == kp0 && prio == THREAD_PRIORITY_NORMAL && claim == (uint8_t)(1 << 1));
  release_worker_claim_test(got, claim);

  // 4. Interleaved same-glyph reverse-order paint batch [A_2, B_0, A_0, C_0]:
  //    AheadSlot::phase_bit must preserve exact dispatch order (A, 1<<2) -> (B, 1<<0) -> (A, 1<<0) -> (C, 1<<0)
  //    instead of claiming lower bit (1<<0) of A prematurely on the first slot.
  ahead_forget();
  drain_ahead_queues_test();
  mb_text_flush_ahead();
  int kA = text_key(L"M", 16.0, 400, 0);
  int kB = text_key(L"N", 16.0, 400, 0);
  int kC = text_key(L"O", 16.0, 400, 0);
  CHECK(kA >= 0 && kB >= 0 && kC >= 0);
  int32_t interleaved[4] = {
      kA | (2 << 26) | MB_AHEAD_PAINT_BIT,
      kB | (0 << 26) | MB_AHEAD_PAINT_BIT,
      kA | (0 << 26) | MB_AHEAD_PAINT_BIT,
      kC | (0 << 26) | MB_AHEAD_PAINT_BIT,
  };
  mb_host_glyphs_ahead(interleaved, 4);
  CHECK(ahead_paint.n == 4);

  const int want_keys[4] = {kA, kB, kA, kC};
  const uint8_t want_bits[4] = {(uint8_t)(1 << 2), (uint8_t)(1 << 0), (uint8_t)(1 << 0), (uint8_t)(1 << 0)};
  for (int i = 0; i < 4; i++) {
    CHECK(pop_one_worker_claim_test(&got, &claim, &prio));
    CHECK(got != NULL && got->key == want_keys[i] && claim == want_bits[i] && prio == THREAD_PRIORITY_NORMAL);
    if (got) release_worker_claim_test(got, claim);
  }
  CHECK(ahead_paint.n == 0);

  mb_text_flush_ahead();
  CHECK(!ahead_in_paint_local && !ahead_in_paint);
  ahead_forget();
  drain_ahead_queues_test();
}

// Reference pre-Perf-70 measure_bounds (Draw with RefColorProbe BEFORE GetMetrics/SetMaxWidth/SetMaxHeight).
static void ref_measure_bounds_old(IDWriteTextLayout *l, int weight, ClusterBounds *cb) {
  RefColorProbe probe;
  l->Draw(NULL, &probe, 0, 0);
  DWRITE_TEXT_METRICS tm;
  l->GetMetrics(&tm);
  CHECK(first_line_baseline(l, &cb->base));
  l->SetMaxWidth(tm.widthIncludingTrailingWhitespace);
  l->SetMaxHeight(tm.height);
  DWRITE_OVERHANG_METRICS om;
  l->GetOverhangMetrics(&om);
  double x0 = -om.left, y0 = -om.top;
  double x1 = tm.widthIncludingTrailingWhitespace + om.right, y1 = tm.height + om.bottom;
  if (x1 - x0 <= 0 || y1 - y0 <= 0) {
    x0 = 0;
    y0 = 0;
    x1 = tm.widthIncludingTrailingWhitespace;
    y1 = tm.height;
  } else if (probe.color) {
    x0 = fmin(0, x0);
    y0 = fmin(0, y0);
    x1 = fmax(tm.widthIncludingTrailingWhitespace, x1);
    y1 = fmax(tm.height, y1);
  }
  cb->x0 = x0;
  cb->y0 = y0;
  cb->x1 = x1;
  cb->y1 = y1;
  cb->box_w = tm.widthIncludingTrailingWhitespace;
  cb->box_h = tm.height;
  cb->color = probe.color;
  cb->static_weight = (weight > 400 && weight < 700) ? probe.static_weight : 0;
  cb->ink_bounds = true;
  cb->valid = true;
}

static void ref_fine_downsample_nogrow_old(const uint8_t *src, UINT stride, int pw, int ph, uint8_t *px) {
  for (int y = 0; y < ph; y++) {
    const uint8_t *row0 = src + (size_t)(y * FINE) * stride;
    for (int x = 0; x < pw; x++) {
      int inv = 0;
      const uint8_t *cell = row0 + (size_t)(x * FINE) * 4;
      for (int j = 0; j < FINE; j++) {
        const uint8_t *s = cell + (size_t)j * stride;
        for (int k = 0; k < FINE; k++) inv += s[k * 4 + 1];
      }
      uint8_t c = fine_cover_from_sum(255 * FINE * FINE - inv);
      uint8_t *o = px + ((size_t)y * pw + x) * 4;
      o[0] = o[1] = o[2] = o[3] = c;
    }
  }
}

static void test_measure_bounds_reorder_and_nogrow_parity(void) {
  init();
  if (!dw || !d2d || !wic) return;

  // 1. Multi-pixel fine_downsample_nogrow with non-tight padded stride must be byte-exact against old loop.
  {
    const int pw = 7, ph = 5;
    const int fw = pw * FINE, fh = ph * FINE;
    const UINT stride = (UINT)(fw * 4 + 28);
    uint8_t *src = (uint8_t *)malloc((size_t)fh * stride);
    for (int y = 0; y < fh; y++) {
      uint8_t *row = src + (size_t)y * stride;
      for (UINT b = 0; b < stride; b++) row[b] = (uint8_t)((y * 73 + (int)b * 31) & 0xFF);
    }
    uint8_t *got = (uint8_t *)calloc((size_t)pw * ph, 4);
    uint8_t *want = (uint8_t *)calloc((size_t)pw * ph, 4);
    fine_downsample_nogrow(src, stride, pw, ph, got);
    ref_fine_downsample_nogrow_old(src, stride, pw, ph, want);
    CHECK(memcmp(got, want, (size_t)pw * ph * 4) == 0);
    // (from DirectWrite's own cover, 255 less the green: the same bytes)
    int box[4];
    uint8_t *a8 = a8_of_green(src, stride, fw, fh, box);
    memset(got, 0, (size_t)pw * ph * 4);
    fine_downsample_nogrow_a8(a8, pw, ph, got);
    CHECK(memcmp(got, want, (size_t)pw * ph * 4) == 0);
    free(a8);
    free(src);
    free(got);
    free(want);
  }

  // 2. Verify reordered measure_bounds (SetMax before Draw) is bit-exact against old Draw-first RefColorProbe across
  //    1.0x fine gray, 1.25x small gray (<15px), 2.0x fine gray (>=15px), styles (regular/italic/mono/serif), weights, emoji.
  const WCHAR s_a[] = {L'A', 0};
  const WCHAR s_han[] = {0x4E2D, 0};
  const WCHAR s_emoji[] = {0xD83D, 0xDE00, 0};
  const WCHAR s_keycap[] = {L'1', 0xFE0F, 0x20E3, 0};
  const WCHAR *samples[4] = {s_a, s_han, s_emoji, s_keycap};
  const int lens[4] = {1, 1, 2, 3};
  const double sizes[3] = {14.0, 10.0, 15.0};
  const double scales[3] = {1.0, 1.25, 2.0};
  const int styles[4] = {0, 1, 2, 4};
  const int weights[3] = {400, 500, 700};

  Target t1 = {}, t2 = {};
  t1.d2d = d2d;
  t1.wic = wic;
  t2.d2d = d2d;
  t2.wic = wic;
  for (int mode = 0; mode < 3; mode++) {
    double sz = sizes[mode], sc = scales[mode];
    for (int st_i = 0; st_i < 4; st_i++) {
      int st = styles[st_i];
      for (int si = 0; si < 4; si++) {
        for (int wi = 0; wi < 3; wi++) {
          int w = weights[wi];
          IDWriteTextLayout *l1 = make_layout(samples[si], lens[si], sz, w, st);
          IDWriteTextLayout *l2 = make_layout(samples[si], lens[si], sz, w, st);
          CHECK(l1 != NULL && l2 != NULL);
          if (!l1 || !l2) {
            if (l1) l1->Release();
            if (l2) l2->Release();
            continue;
          }
          ClusterBounds cb_new = {}, cb_old = {};
          measure_bounds(l1, w, &cb_new);
          ref_measure_bounds_old(l2, w, &cb_old);
          CHECK(cb_new.valid && cb_old.valid);
          CHECK(cb_new.color == cb_old.color);
          CHECK(cb_new.static_weight == cb_old.static_weight);
          CHECK(cb_new.x0 == cb_old.x0 && cb_new.y0 == cb_old.y0);
          CHECK(cb_new.x1 == cb_old.x1 && cb_new.y1 == cb_old.y1);
          CHECK(cb_new.box_w == cb_old.box_w && cb_new.box_h == cb_old.box_h);
          Drawn d1 = {}, d2 = {};
          draw_cluster(l1, &cb_new, sc, 0.0, sz, w, &t1, &d1);
          draw_cluster(l2, &cb_old, sc, 0.0, sz, w, &t2, &d2);
          CHECK(d1.pw == d2.pw && d1.ph == d2.ph && d1.color == d2.color);
          if (d1.px && d2.px && d1.pw == d2.pw && d1.ph == d2.ph) {
            CHECK(memcmp(d1.px, d2.px, (size_t)d1.pw * (size_t)d1.ph * 4) == 0);
          }
          free(d1.px);
          free(d2.px);
          l1->Release();
          l2->Release();
        }
      }
    }
  }
  target_release_test(&t1);
  target_release_test(&t2);
}

struct BenchWorkerCfg {
  bool use_perf70;
  bool stop;
  int expected_workers;
  LONG workers_ready;
  HANDLE ready_evt;
  LONG worker_drawn;
  LONG worker_skipped;
};

static BenchWorkerCfg g_bench_cfg;

static DWORD WINAPI bench_worker_thread(void *) {
  CoInitializeEx(NULL, COINIT_MULTITHREADED);
  Target t = {};
  D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, __uuidof(ID2D1Factory), NULL, (void **)&t.d2d);
  CoCreateInstance(CLSID_WICImagingFactory, NULL, CLSCTX_INPROC_SERVER, __uuidof(IWICImagingFactory), (void **)&t.wic);
  if (InterlockedIncrement(&g_bench_cfg.workers_ready) == g_bench_cfg.expected_workers && g_bench_cfg.ready_evt) {
    SetEvent(g_bench_cfg.ready_evt);
  }
  for (;;) {
    EnterCriticalSection(&ahead_lock);
    Ahead *a = NULL;
    uint8_t claim = 0;
    for (;;) {
      while (!g_bench_cfg.stop && ahead_paint.n == 0 && ahead_first.n == 0 &&
             ((g_bench_cfg.use_perf70 && ahead_in_paint) || ahead_rest.n == 0)) {
        SleepConditionVariableCS(&ahead_more, &ahead_lock, INFINITE);
      }
      if (g_bench_cfg.stop) {
        LeaveCriticalSection(&ahead_lock);
        ID2D1Factory *d2d_local = t.d2d;
        IWICImagingFactory *wic_local = t.wic;
        target_release_test(&t);
        if (d2d_local) d2d_local->Release();
        if (wic_local) wic_local->Release();
        CoUninitialize();
        return 0;
      }
      if (g_bench_cfg.use_perf70) {
        int want_prio = THREAD_PRIORITY_BELOW_NORMAL;
        Ahead *to_free = NULL;
        if (ahead_try_claim_locked(&a, &claim, &want_prio, &to_free)) break;
        if (to_free) {
          LeaveCriticalSection(&ahead_lock);
          ahead_free(to_free);
          EnterCriticalSection(&ahead_lock);
        }
        continue;
      }
      if (ahead_first.n) {
        AheadSlot slot = queue_pop(&ahead_first);
        a = slot.a;
        claim = a->dropped ? 0 : (uint8_t)(a->want_mask & a->first_mask & slot.phase_bit);
      } else {
        AheadSlot slot = queue_pop(&ahead_rest);
        a = slot.a;
        claim = a->dropped ? 0 : (uint8_t)(a->want_mask & ~(a->first_mask | a->paint_mask));
      }
      if (claim) {
        a->want_mask &= (uint8_t)~claim;
        a->first_mask &= (uint8_t)~claim;
        a->paint_mask &= (uint8_t)~claim;
        a->drawing_mask |= claim;
        break;
      }
      if (ahead_unref(a)) {
        LeaveCriticalSection(&ahead_lock);
        ahead_free(a);
        EnterCriticalSection(&ahead_lock);
      }
    }
    ClusterBounds cb = a->bounds;
    LeaveCriticalSection(&ahead_lock);
    IDWriteTextLayout *l = t.d2d && t.wic ? layout_with(a->text, a->len, a->format, a->typography) : NULL;
    if (l) measure_bounds(l, a->weight, &cb);
    int last_s = -1;
    for (int s = 0; s < SUB_COUNT; s++) {
      if (claim & (1 << s)) last_s = s;
    }
    bool unreffed = false;
    bool free_it = false;
    for (int s = 0; s < SUB_COUNT; s++) {
      uint8_t bit = (uint8_t)(1 << s);
      if (!(claim & bit)) continue;
      if (!ahead_begin_phase(a, s)) {
        InterlockedIncrement(&g_bench_cfg.worker_skipped);
        continue;
      }
      Drawn d = {};
      bool built = l != NULL;
      if (built) draw_cluster(l, &cb, a->scale, sub_dx(s) / a->scale, a->size, a->weight, &t, &d);
      bool do_unref = (s == last_s);
      EnterCriticalSection(&ahead_lock);
      a->drawing_mask &= (uint8_t)~bit;
      bool skipped = (a->skip_mask & bit) != 0;
      a->skip_mask &= (uint8_t)~bit;
      if (built && !a->dropped && !skipped) {
        if (g_bench_cfg.use_perf70 && d.bounds.valid && !a->bounds.valid) a->bounds = d.bounds;
        a->drawn[s] = d;
        a->have_mask |= bit;
        InterlockedIncrement(&g_bench_cfg.worker_drawn);
      } else {
        free(d.px);
        if (skipped) InterlockedIncrement(&g_bench_cfg.worker_skipped);
      }
      if (do_unref) {
        free_it = ahead_unref(a);
        unreffed = true;
      }
      LeaveCriticalSection(&ahead_lock);
    }
    if (l) l->Release();
    if (!unreffed) {
      EnterCriticalSection(&ahead_lock);
      free_it = ahead_unref(a);
      LeaveCriticalSection(&ahead_lock);
    }
    if (free_it) ahead_free(a);
  }
}

static double now_ms(LARGE_INTEGER freq) {
  LARGE_INTEGER t;
  QueryPerformanceCounter(&t);
  return (double)t.QuadPart * 1000.0 / (double)freq.QuadPart;
}

static int cmp_double(const void *a, const void *b) {
  double da = *(const double *)a, db = *(const double *)b;
  return da < db ? -1 : (da > db ? 1 : 0);
}

static double median_of(double *v, int n) {
  double tmp[16];
  for (int i = 0; i < n; i++) tmp[i] = v[i];
  qsort(tmp, (size_t)n, sizeof(double), cmp_double);
  return tmp[n / 2];
}

// Simulates baseline (pre-Perf-70) foreground rasterize() on a single glyph: immediate mid-paint ahead_rest wake on
// moved, without setting ahead_in_paint.
static bool rasterize_baseline_bench(int full_key) {
  int key = full_key & 0x03FFFFFF;
  int sub = (full_key >> 26) & 7;
  if (sub >= SUB_COUNT) sub = 0;
  free(held_px);
  held_px = NULL;
  held_key = -1;
  Drawn d = {};
  uint8_t bit = (uint8_t)(1 << sub);
  glyph_entry *e = entry_at(key);
  bool moved = e->subs_queued != 0 && (e->subs_queued & bit) == 0;
  bool hit = drawn_ahead(key, sub, &d);
  if (!hit) {
    IDWriteTextLayout *l = main_layout_for(key);
    measure_bounds(l, e->weight, &e->bounds);
    draw_cluster(l, &e->bounds, text_scale, sub_dx(sub) / text_scale, e->size, e->weight, &main_target, &d);
  } else if (!e->bounds.valid && d.bounds.valid) {
    e->bounds = d.bounds;
  }
  e->subs_queued |= bit;
  if (moved) {
    uint8_t rem = (uint8_t)(SUB_ALL & ~e->subs_queued);
    if (rem && ahead_enqueue_phases(key, rem, 0)) WakeAllConditionVariable(&ahead_more);
  }
  free(d.px);
  return hit;
}

static bool rasterize_perf70_bench(int full_key) {
  int key = full_key & 0x03FFFFFF;
  int sub = (full_key >> 26) & 7;
  if (sub >= SUB_COUNT) sub = 0;
  free(held_px);
  held_px = NULL;
  held_key = -1;
  Drawn d = {};
  uint8_t bit = (uint8_t)(1 << sub);
  glyph_entry *e = entry_at(key);
  bool moved = e->subs_queued != 0 && (e->subs_queued & bit) == 0;
  bool hit = drawn_ahead(key, sub, &d);
  if (!hit) {
    if (!ahead_in_paint_local) {
      ahead_in_paint_local = true;
      if (ahead_started) {
        EnterCriticalSection(&ahead_lock);
        ahead_in_paint = true;
        LeaveCriticalSection(&ahead_lock);
      }
    }
    IDWriteTextLayout *l = main_layout_for(key);
    measure_bounds(l, e->weight, &e->bounds);
    draw_cluster(l, &e->bounds, text_scale, sub_dx(sub) / text_scale, e->size, e->weight, &main_target, &d);
  } else if (!e->bounds.valid && d.bounds.valid) {
    e->bounds = d.bounds;
  }
  e->subs_queued |= bit;
  if (moved) {
    uint8_t rem = (uint8_t)(SUB_ALL & ~e->subs_queued);
    if (rem) fg_pending_push(key);
  }
  free(d.px);
  return hit;
}

static void start_bench_workers(HANDLE *th, int nt, bool opt) {
  g_bench_cfg = {};
  g_bench_cfg.use_perf70 = opt;
  g_bench_cfg.expected_workers = nt;
  g_bench_cfg.ready_evt = CreateEventW(NULL, TRUE, FALSE, NULL);
  for (int w = 0; w < nt; w++) th[w] = CreateThread(NULL, 0, bench_worker_thread, NULL, 0, NULL);
  if (g_bench_cfg.ready_evt) {
    WaitForSingleObject(g_bench_cfg.ready_evt, INFINITE);
    CloseHandle(g_bench_cfg.ready_evt);
    g_bench_cfg.ready_evt = NULL;
  }
}

static void stop_bench_workers(HANDLE *th, int nt) {
  EnterCriticalSection(&ahead_lock);
  g_bench_cfg.stop = true;
  WakeAllConditionVariable(&ahead_more);
  LeaveCriticalSection(&ahead_lock);
  WaitForMultipleObjects((DWORD)nt, th, TRUE, INFINITE);
  for (int w = 0; w < nt; w++) CloseHandle(th[w]);
}

static void test_perf70_ab_bench(void) {
  init();
  if (!dw || !d2d || !wic) return;
  ahead_ensure_started();
  text_scale = 2.0;
  LARGE_INTEGER freq;
  QueryPerformanceFrequency(&freq);

  SYSTEM_INFO si;
  GetSystemInfo(&si);
  int n_workers = (int)si.dwNumberOfProcessors - 1;
  if (n_workers < 1) n_workers = 1;
  if (n_workers > 4) n_workers = 4;

  // Build 240 genuinely distinct CJK + ASCII glyphs (verified unique).
  const int TOTAL = 240;
  const int N = 160;
  const int V = 120;
  const int M = 120;
  int keys[TOTAL];
  int32_t req0[TOTAL];
  int32_t req1[M];
  int32_t req1_rev[M];
  int ascii_i = 0;
  for (int i = 0; i < TOTAL; i++) {
    WCHAR ch[2] = {0, 0};
    if (i % 4 == 0 && ascii_i < 60) {
      ch[0] = (WCHAR)(L'!' + ascii_i);
      ascii_i++;
    } else {
      ch[0] = (WCHAR)(0x4E00 + i * 7);
    }
    keys[i] = text_key(ch, 15.0, 400, 0);
    CHECK(keys[i] >= 0);
    for (int j = 0; j < i; j++) CHECK(keys[i] != keys[j]);
    req0[i] = keys[i] | ((i & 3) << 26);
  }
  for (int i = 0; i < M; i++) {
    req1[i] = keys[i] | (((i + 1) & 3) << 26);
    req1_rev[M - 1 - i] = req1[i] | MB_AHEAD_PAINT_BIT;
  }

  constexpr int MAX_PAIRS = 7;
  const int PAIRS = win_text_bench_enabled() ? MAX_PAIRS : 1;

  // --- Bench 1a: Prewarmed batch (O=0, 160 visible glyphs) ---
  double b1_base[MAX_PAIRS], b1_opt[MAX_PAIRS];
  long b1_base_hits = 0, b1_opt_hits = 0, b1_base_skip = 0, b1_opt_skip = 0;
  for (int p = 0; p < PAIRS; p++) {
    for (int mode = 0; mode < 2; mode++) {
      bool opt = ((p + mode) & 1) != 0;
      ahead_forget();
      drain_ahead_queues_test();
      layout_cache_clear();
      for (int i = 0; i < N; i++) {
        entry_at(keys[i])->bounds = {};
        entry_at(keys[i])->subs_queued = 0;
      }
      HANDLE th[4] = {};
      start_bench_workers(th, n_workers, opt);

      mb_host_glyphs_ahead(req0, N);
      double t0 = now_ms(freq);
      int hits = 0;
      for (int i = 0; i < N; i++) {
        if (opt ? rasterize_perf70_bench(req0[i]) : rasterize_baseline_bench(req0[i])) hits++;
      }
      if (opt) mb_text_flush_ahead();
      double elapsed = now_ms(freq) - t0;

      stop_bench_workers(th, n_workers);
      ahead_forget();
      drain_ahead_queues_test();

      if (opt) {
        b1_opt[p] = elapsed;
        b1_opt_hits += hits;
        b1_opt_skip += g_bench_cfg.worker_skipped;
      } else {
        b1_base[p] = elapsed;
        b1_base_hits += hits;
        b1_base_skip += g_bench_cfg.worker_skipped;
      }
    }
  }

  // --- Bench 1b: Mixed queue [120 visible V ... 120 offscreen O] (P1-1 regression guard) ---
  double b1m_base[MAX_PAIRS], b1m_opt[MAX_PAIRS];
  long b1m_base_hits = 0, b1m_opt_hits = 0, b1m_base_skip = 0, b1m_opt_skip = 0;
  long b1m_base_off = 0, b1m_opt_off = 0;
  for (int p = 0; p < PAIRS; p++) {
    for (int mode = 0; mode < 2; mode++) {
      bool opt = ((p + mode) & 1) != 0;
      ahead_forget();
      drain_ahead_queues_test();
      layout_cache_clear();
      for (int i = 0; i < TOTAL; i++) {
        entry_at(keys[i])->bounds = {};
        entry_at(keys[i])->subs_queued = 0;
      }
      HANDLE th[4] = {};
      start_bench_workers(th, n_workers, opt);

      mb_host_glyphs_ahead(req0, TOTAL);
      double t0 = now_ms(freq);
      int hits = 0;
      for (int i = 0; i < V; i++) {
        if (opt ? rasterize_perf70_bench(req0[i]) : rasterize_baseline_bench(req0[i])) hits++;
      }
      if (opt) mb_text_flush_ahead();
      double elapsed = now_ms(freq) - t0;

      stop_bench_workers(th, n_workers);
      int off_done = 0;
      for (int i = V; i < TOTAL; i++) {
        Ahead *a = keys[i] < ahead_of_cap ? ahead_of[keys[i]] : NULL;
        if (a && a->have_mask != 0) off_done++;
      }
      ahead_forget();
      drain_ahead_queues_test();

      if (opt) {
        b1m_opt[p] = elapsed;
        b1m_opt_hits += hits;
        b1m_opt_skip += g_bench_cfg.worker_skipped;
        b1m_opt_off += off_done;
      } else {
        b1m_base[p] = elapsed;
        b1m_base_hits += hits;
        b1m_base_skip += g_bench_cfg.worker_skipped;
        b1m_base_off += off_done;
      }
    }
  }

  // --- Bench 2: Unprewarmed 2nd-phase view_rephase block (120 glyphs, reversed mid-paint prewarm) ---
  double b2_base[MAX_PAIRS], b2_opt[MAX_PAIRS];
  long b2_opt_hits = 0, b2_opt_skip = 0;
  for (int p = 0; p < PAIRS; p++) {
    for (int mode = 0; mode < 2; mode++) {
      bool opt = ((p + mode) & 1) != 0;
      ahead_forget();
      drain_ahead_queues_test();
      layout_cache_clear();
      for (int i = 0; i < M; i++) {
        entry_at(keys[i])->bounds = {};
        // Simulate phase already drawn previously so phase 2 triggers `moved == true`.
        entry_at(keys[i])->subs_queued = (uint8_t)(1 << (i & 3));
      }
      HANDLE th[4] = {};
      start_bench_workers(th, n_workers, opt);

      double t0 = now_ms(freq);
      if (opt) mb_host_glyphs_ahead(req1_rev, M);
      int hits = 0;
      for (int i = 0; i < M; i++) {
        if (opt ? rasterize_perf70_bench(req1[i]) : rasterize_baseline_bench(req1[i])) hits++;
      }
      if (opt) mb_text_flush_ahead();
      double elapsed = now_ms(freq) - t0;

      stop_bench_workers(th, n_workers);
      ahead_forget();
      drain_ahead_queues_test();

      if (opt) {
        b2_opt[p] = elapsed;
        b2_opt_hits += hits;
        b2_opt_skip += g_bench_cfg.worker_skipped;
      } else {
        b2_base[p] = elapsed;
      }
    }
  }

  double m1_b = median_of(b1_base, PAIRS), m1_o = median_of(b1_opt, PAIRS);
  double m1m_b = median_of(b1m_base, PAIRS), m1m_o = median_of(b1m_opt, PAIRS);
  double m2_b = median_of(b2_base, PAIRS), m2_o = median_of(b2_opt, PAIRS);
  printf(
      "perf70-bench (cpus=%lu, workers=%d, pairs=%d, distinct=%d):\n"
      "  prewarmed_paint_160: base=%.2fms opt=%.2fms delta=%+.2fms (%+.1f%%) hits=%ld->%ld/%d skips=%ld->%ld\n"
      "  mixed_vis120_off120: base=%.2fms opt=%.2fms delta=%+.2fms (%+.1f%%) vis_hits=%ld->%ld/%d off_done=%ld->%ld skips=%ld->%ld\n"
      "  rephase_block_120:   base=%.2fms opt=%.2fms delta=%+.2fms (%+.1f%%) opt_hits=%ld/%d opt_skips=%ld\n",
      (unsigned long)si.dwNumberOfProcessors, n_workers, PAIRS, TOTAL,
      m1_b, m1_o, m1_o - m1_b, (m1_o - m1_b) * 100.0 / m1_b, b1_base_hits, b1_opt_hits, N * PAIRS,
      b1_base_skip, b1_opt_skip,
      m1m_b, m1m_o, m1m_o - m1m_b, (m1m_o - m1m_b) * 100.0 / m1m_b, b1m_base_hits, b1m_opt_hits, V * PAIRS,
      b1m_base_off, b1m_opt_off, b1m_base_skip, b1m_opt_skip,
      m2_b, m2_o, m2_o - m2_b, (m2_o - m2_b) * 100.0 / m2_b, b2_opt_hits, M * PAIRS, b2_opt_skip);
  fflush(stdout);
}

// ---- cold CJK glyphs, the way before (text_legacy: Direct2D's software target, no glyph kept) and drawn from the glyph
// alone (draw_solo): each stage timed, the pictures compared, threads scaled, and the frames' thread's whole time for
// 1000 glyphs asked ahead as a page's first frame asks them (bench_cold_cjk_buckets) ----

static double qpc_us(LARGE_INTEGER a, LARGE_INTEGER b, LARGE_INTEGER f) {
  return (double)(b.QuadPart - a.QuadPart) * 1e6 / (double)f.QuadPart;
}

struct Bucket {
  double *v;
  int n;
};

static void bucket_init(Bucket *b, int cap) {
  b->v = (double *)calloc((size_t)cap, sizeof(double));
  b->n = 0;
}

static void bucket_add(Bucket *b, double us) { b->v[b->n++] = us; }

// p50 / p95 / mean / total of a bucket (sorted in place)
static void bucket_print(const char *name, Bucket *b) {
  if (b->n == 0) {
    printf("    %-22s n=0\n", name);
    return;
  }
  qsort(b->v, (size_t)b->n, sizeof(double), cmp_double);
  double sum = 0;
  for (int i = 0; i < b->n; i++) sum += b->v[i];
  int p95 = (b->n * 95) / 100;
  if (p95 >= b->n) p95 = b->n - 1;
  printf("    %-22s n=%4d p50=%7.1fus p95=%7.1fus mean=%7.1fus total=%8.2fms\n", name, b->n, b->v[b->n / 2], b->v[p95],
         sum / b->n, sum / 1000.0);
}

static void bucket_free(Bucket *b) {
  free(b->v);
  b->v = NULL;
  b->n = 0;
}

// The cold set: 1000 Han (a step of 13 from U+4E00) and 88 ASCII marks and letters, each its own key.
#define COLD_HAN 1000
#define COLD_ASCII 88
#define COLD_N (COLD_HAN + COLD_ASCII)
static WCHAR cold_char(int i) { return i < COLD_HAN ? (WCHAR)(0x4E00 + i * 13) : (WCHAR)(L'!' + (i - COLD_HAN)); }
// (the `i`th of `n` of the set: the whole set in order; fewer, its first Han and its last 32 ASCII)
static int cold_pick(int i, int n) { return n >= COLD_N || i < n - 32 ? i : COLD_N - (n - i); }

// Pixel parity of two pictures of a glyph drawn at `sc`, each where its own box puts it (absolute pixels: a picture
// trimmed one pixel apart for an edge's 0 against 1 is still the same glyph): the most any channel differs, how many
// pixels differ at all and by more than 1, of how many; and the glyphs one drew and the other did not.
struct Parity {
  int maxdiff;
  long diff0, diff1, px;
  int geom;
  // the levels apart summed (cover), each side's ink summed, the pairs compared, their ink centres apart summed (pixels,
  // b less a), the most their boxes' edges are apart (pixels), and the most cover either has where the other's box is not
  long long abs_sum, ink_a, ink_b;
  long pairs;
  double cdx_abs, cdy_abs;
  int box_off;
  int outside_max;
};

static void parity_add(Parity *p, const Drawn *a, const Drawn *b, double sc) {
  if (!a->px || !b->px) {
    if ((a->px != NULL) != (b->px != NULL)) p->geom++;
    return;
  }
  int ax = (int)floor(a->ox * sc + 0.5), ay = (int)floor(a->oy * sc + 0.5);
  int bx = (int)floor(b->ox * sc + 0.5), by = (int)floor(b->oy * sc + 0.5);
  int x0 = ax < bx ? ax : bx, y0 = ay < by ? ay : by;
  int x1 = ax + a->pw > bx + b->pw ? ax + a->pw : bx + b->pw;
  int y1 = ay + a->ph > by + b->ph ? ay + a->ph : by + b->ph;
  int edges[4] = {ax - bx, ay - by, (ax + a->pw) - (bx + b->pw), (ay + a->ph) - (by + b->ph)};
  for (int e = 0; e < 4; e++) {
    int d = edges[e] < 0 ? -edges[e] : edges[e];
    if (d > p->box_off) p->box_off = d;
  }
  double sa = 0, sb = 0, xa = 0, ya = 0, xb = 0, yb = 0;
  for (int y = y0; y < y1; y++) {
    for (int x = x0; x < x1; x++) {
      bool differs0 = false, differs1 = false;
      bool in_a = x >= ax && x < ax + a->pw && y >= ay && y < ay + a->ph;
      bool in_b = x >= bx && x < bx + b->pw && y >= by && y < by + b->ph;
      for (int c = 0; c < 4; c++) {
        int va = 0, vb = 0;
        if (in_a) va = a->px[((size_t)(y - ay) * a->pw + (x - ax)) * 4 + c];
        if (in_b) vb = b->px[((size_t)(y - by) * b->pw + (x - bx)) * 4 + c];
        int dd = va > vb ? va - vb : vb - va;
        if (dd > p->maxdiff) p->maxdiff = dd;
        if (dd > 0) differs0 = true;
        if (dd > 1) differs1 = true;
        if (c == 3) {
          p->abs_sum += dd;
          p->ink_a += va;
          p->ink_b += vb;
          sa += va, xa += (double)va * x, ya += (double)va * y;
          sb += vb, xb += (double)vb * x, yb += (double)vb * y;
          if (!in_a && vb > p->outside_max) p->outside_max = vb;
          if (!in_b && va > p->outside_max) p->outside_max = va;
        }
      }
      p->px++;
      if (differs0) p->diff0++;
      if (differs1) p->diff1++;
    }
  }
  if (sa > 0 && sb > 0) {
    p->pairs++;
    p->cdx_abs += fabs(xb / sb - xa / sa);
    p->cdy_abs += fabs(yb / sb - ya / sa);
  }
}

// Whether `p`, DirectWrite's 4x cover against Direct2D's (5 levels a fine pixel against 17), is the same glyph: no picture
// one has and the other not, edges within a level or two of cover (`most`), within 2.5 levels on average, the same ink
// within 2%, its centre within a tenth of a pixel, and boxes within a pixel (a faint edge one side keeps and the other
// trims) where only so little cover lies outside the other's.
static bool parity_fine_same(const Parity *p, int most) {
  double mean = p->px ? (double)p->abs_sum / p->px : 0;
  double ink = p->ink_a ? fabs((double)(p->ink_b - p->ink_a)) / (double)p->ink_a : 0;
  double cdx = p->pairs ? p->cdx_abs / p->pairs : 0, cdy = p->pairs ? p->cdy_abs / p->pairs : 0;
  printf("   fine parity: mean |diff| %.3f, ink %+.4f%%, centre |dx| %.4f |dy| %.4f px, box edges within %d px, cover "
         "outside the other's box %d (most allowed: diff %d)\n",
         mean, p->ink_a ? (double)(p->ink_b - p->ink_a) * 100.0 / (double)p->ink_a : 0.0, cdx, cdy, p->box_off,
         p->outside_max, most);
  return p->geom == 0 && p->maxdiff <= most && mean <= 2.5 && ink <= 0.02 && cdx <= 0.10 && cdy <= 0.10 &&
         p->box_off <= 1 && p->outside_max <= 32;
}

// The picture's place for a cluster as draw_cluster works it out.
static bool cluster_box(const ClusterBounds *cb, double sc, double dx, double *x0, double *y0, int *pw, int *ph) {
  double base = cb->base;
  int px0 = (int)floor((cb->x0 + dx) * sc) - 1, px1 = (int)ceil((cb->x1 + dx) * sc) + 1;
  int py0 = (int)floor((cb->y0 - base) * sc) - 1, py1 = (int)ceil((cb->y1 - base) * sc) + 1;
  *x0 = px0 / sc;
  *y0 = base + py0 / sc;
  *pw = px1 - px0;
  *ph = py1 - py0;
  return *pw > 0 && *ph > 0 && *pw <= RT_SIZE && *ph <= RT_SIZE;
}

// draw_fine's steps apart (the way before for a gray glyph), timed: Direct2D's drawing (BeginDraw .. EndDraw), WIC's
// lock, the cover averaged back.
static void legacy_fine_steps(IDWriteTextLayout *l, const ClusterBounds *cb, double sc, double dx, double grow,
                              Target *t, double *us_d2d, double *us_lock, double *us_down, LARGE_INTEGER f) {
  *us_d2d = *us_lock = *us_down = 0;
  double x0, y0;
  int pw, ph;
  if (!cluster_box(cb, sc, dx, &x0, &y0, &pw, &ph)) return;
  int fw = pw * FINE, fh = ph * FINE;
  LARGE_INTEGER a, b, c, d;
  QueryPerformanceCounter(&a);
  if (!fine_ensure(t, sc, fw + 1, fh + 1)) return;
  ID2D1RenderTarget *rt = t->fine_rt;
  rt->BeginDraw();
  rt->PushAxisAlignedClip(D2D1::RectF(0.0f, 0.0f, (FLOAT)((fw + 1) / (sc * FINE)), (FLOAT)((fh + 1) / (sc * FINE))),
                          D2D1_ANTIALIAS_MODE_ALIASED);
  rt->Clear(D2D1::ColorF(1, 1, 1, 1));
  rt->DrawTextLayout(D2D1::Point2F((FLOAT)(-x0 + dx), (FLOAT)-y0), l, t->fine_black, D2D1_DRAW_TEXT_OPTIONS_NO_SNAP);
  rt->PopAxisAlignedClip();
  rt->EndDraw();
  QueryPerformanceCounter(&b);
  WICRect r = {0, 0, fw, fh};
  IWICBitmapLock *lock = NULL;
  if (FAILED(t->fine_bitmap->Lock(&r, WICBitmapLockRead, &lock))) return;
  UINT stride = 0, bytes = 0;
  BYTE *src = NULL;
  lock->GetStride(&stride);
  lock->GetDataPointer(&bytes, &src);
  QueryPerformanceCounter(&c);
  uint8_t *px = (uint8_t *)malloc((size_t)pw * ph * 4);
  if (px) {
    if (grow <= 0.0)
      fine_downsample_nogrow(src, stride, pw, ph, px);
    else
      fine_downsample_grow(src, stride, pw, ph, grow, px);
  }
  QueryPerformanceCounter(&d);
  lock->Release();
  free(px);
  *us_d2d = qpc_us(a, b, f);
  *us_lock = qpc_us(b, c, f);
  *us_down = qpc_us(c, d, f);
}

// Time the production analysis and canvas, then its actual downsampler.
static void solo_fine_steps(const SoloRun *r, const ClusterBounds *cb, double sc, double dx, double grow, Target *t,
                            double *us_cover, double *us_down, LARGE_INTEGER f) {
  *us_cover = *us_down = 0;
  LARGE_INTEGER a, b, c;
  RECT box = {};
  Drawn d = {};
  QueryPerformanceCounter(&a);
  bool ok = solo_canvas(r, cb, sc, dx, false, t, &d, &box);
  QueryPerformanceCounter(&b);
  if (!ok || !d.pw) return;
  uint8_t *px = (uint8_t *)malloc((size_t)d.pw * d.ph * 4);
  if (px) solo_pixels(t, box, false, grow, d.pw, d.ph, px);
  QueryPerformanceCounter(&c);
  free(px);
  *us_cover = qpc_us(a, b, f);
  *us_down = qpc_us(b, c, f);
}

// One size, weight and scale: the first `n` glyphs of the cold set made, measured and drawn the way before and from the
// glyph alone, cold, at the phase its line put it at and the next (`all_phases`: all four), each stage timed (`steps`:
// the raster's own steps apart besides), the pictures compared: their levels (the returned parity), their place and
// size to the pixel (`geom_off`: how many were not the same); `all_solo` the glyphs found to be one glyph. Fewer than
// the whole set: its first Han and its last 32 ASCII (cold_pick).
static Parity cold_config(double size, int weight, double sc, int n, bool steps, bool all_phases, int *all_solo,
                          int *geom_off, LARGE_INTEGER f) {
  Parity par = {};
  *all_solo = 0;
  *geom_off = 0;
  Target tl = {}, tn = {};
  tl.d2d = tn.d2d = d2d;
  tl.wic = tn.wic = wic;
  Bucket b_layout, b_measure, b_raster, b_total, n_layout, n_measure, n_raster, n_total, n_warm;
  Bucket s_d2d, s_lock, s_down, s_cover, s_down_a8;
  Bucket *all[] = {&b_layout, &b_measure, &b_raster, &b_total, &n_layout, &n_measure, &n_raster,
                   &n_total,  &n_warm,    &s_d2d,    &s_lock,  &s_down,   &s_cover,   &s_down_a8};
  for (size_t i = 0; i < sizeof all / sizeof all[0]; i++) bucket_init(all[i], n * SUB_COUNT);
  bool small_path = !text_tuned() && sc >= 1.25 && size * sc < 15.0;
  int np = all_phases ? SUB_COUNT : 2;
  long compared = 0, inked_both = 0;
  for (int i = 0; i < n; i++) {
    WCHAR ch[2] = {cold_char(cold_pick(i, n)), 0};
    // the phases drawn: all four, or the one its line put it at and the next (that one warm, from the kept glyph)
    int phases[SUB_COUNT];
    for (int p = 0; p < np; p++) phases[p] = (i + p) & 3;
    Drawn d_old[SUB_COUNT] = {}, d_new[SUB_COUNT] = {};
    ClusterBounds cb = {}, cb2 = {};
    SoloRun solo = {};
    bool old_ok = false, new_ok = false;
    // the way before (its layout kept for each phase's picture, as the frames' thread keeps it)
    auto before = [&]() {
      LARGE_INTEGER t0, t1, t2, t3 = {};
      text_legacy = true;
      QueryPerformanceCounter(&t0);
      IDWriteTextLayout *l = make_layout(ch, 1, size, weight, 0);
      QueryPerformanceCounter(&t1);
      if (!l) return;
      old_ok = measure_bounds(l, weight, &cb);
      QueryPerformanceCounter(&t2);
      for (int p = 0; old_ok && p < np; p++) {
        LARGE_INTEGER r0, r1;
        QueryPerformanceCounter(&r0);
        draw_cluster(l, &cb, sc, sub_dx(phases[p]) / sc, size, weight, &tl, &d_old[p]);
        QueryPerformanceCounter(&r1);
        bucket_add(&b_raster, qpc_us(r0, r1, f));
        if (p == 0) t3 = r1;
      }
      if (old_ok) {
        bucket_add(&b_layout, qpc_us(t0, t1, f));
        bucket_add(&b_measure, qpc_us(t1, t2, f));
        bucket_add(&b_total, qpc_us(t0, t3, f));
      }
      if (old_ok && steps && !cb.color && !small_path) {
        double a, b, c;
        legacy_fine_steps(l, &cb, sc, sub_dx(phases[0]) / sc, grown_fine(&cb, size, weight, sc), &tl, &a, &b, &c, f);
        bucket_add(&s_d2d, a);
        bucket_add(&s_lock, b);
        bucket_add(&s_down, c);
      }
      l->Release();
      text_legacy = false;
    };
    // from the glyph alone: its layout made and measured, the glyph found (cold), the layout let go of, then every
    // phase drawn from the glyph with no layout at all (draw_cluster(NULL, ...): never Direct2D's way unseen)
    auto after = [&]() {
      LARGE_INTEGER t0, t1, t2;
      text_legacy = false;
      QueryPerformanceCounter(&t0);
      IDWriteTextLayout *l2 = make_layout(ch, 1, size, weight, 0);
      QueryPerformanceCounter(&t1);
      if (!l2) return;
      new_ok = measure_bounds(l2, weight, &cb2, &solo);
      QueryPerformanceCounter(&t2);
      l2->Release();
      if (!new_ok || !solo.face) return;
      bucket_add(&n_layout, qpc_us(t0, t1, f));
      bucket_add(&n_measure, qpc_us(t1, t2, f));
      for (int p = 0; p < np; p++) {
        LARGE_INTEGER r0, r1;
        QueryPerformanceCounter(&r0);
        bool drawn = draw_cluster(NULL, &cb2, sc, sub_dx(phases[p]) / sc, size, weight, &tn, &d_new[p], &solo);
        QueryPerformanceCounter(&r1);
        CHECK(drawn);
        if (p == 0) {
          bucket_add(&n_raster, qpc_us(r0, r1, f));
          bucket_add(&n_total, qpc_us(t0, r1, f));
        } else {
          bucket_add(&n_warm, qpc_us(r0, r1, f));
        }
      }
      if (steps && !cb2.color && !small_path) {
        double a, b;
        solo_fine_steps(&solo, &cb2, sc, sub_dx(phases[0]) / sc, grown_fine(&cb2, size, weight, sc), &tn, &a, &b, f);
        bucket_add(&s_cover, a);
        bucket_add(&s_down_a8, b);
      }
    };
    // (before then after for even glyphs, after then before for odd: neither always the one finding DirectWrite warm)
    if (i & 1) {
      after();
      before();
    } else {
      before();
      after();
    }
    CHECK(old_ok && new_ok && cb.valid && cb2.valid);
    // every glyph of the set (Han and ASCII marks and letters) is one glyph with ink
    CHECK(solo.face != NULL);
    if (solo.face) (*all_solo)++;
    for (int p = 0; p < np; p++) {
      if (!solo.face) break;
      compared++;
      bool ink_old = false, ink_new = false;
      for (size_t q = 0; d_old[p].px && q < (size_t)d_old[p].pw * d_old[p].ph * 4 && !ink_old; q++)
        ink_old = d_old[p].px[q] != 0;
      for (size_t q = 0; d_new[p].px && q < (size_t)d_new[p].pw * d_new[p].ph * 4 && !ink_new; q++)
        ink_new = d_new[p].px[q] != 0;
      CHECK(ink_old && ink_new);
      if (ink_old && ink_new) inked_both++;
      // (the same picture's place and size as the way before, to the pixel, besides its levels)
      if (!d_old[p].px || !d_new[p].px || d_new[p].pw != d_old[p].pw || d_new[p].ph != d_old[p].ph ||
          floor(d_new[p].ox * sc + 0.5) != floor(d_old[p].ox * sc + 0.5) ||
          floor(d_new[p].oy * sc + 0.5) != floor(d_old[p].oy * sc + 0.5))
        (*geom_off)++;
      parity_add(&par, &d_old[p], &d_new[p], sc);
      // Compare actual DirectWrite A8 output with the scalar kernel outside the timed buckets.
      if (!small_path && grown_fine(&cb2, size, weight, sc) > 0.0) {
        Drawn ref = {};
        test_scalar_grow = true;
        bool ok = draw_cluster(NULL, &cb2, sc, sub_dx(phases[p]) / sc, size, weight, &tn, &ref, &solo);
        test_scalar_grow = false;
        CHECK(ok && ref.px && d_new[p].px && ref.pw == d_new[p].pw && ref.ph == d_new[p].ph &&
              ref.ox == d_new[p].ox && ref.oy == d_new[p].oy &&
              memcmp(ref.px, d_new[p].px, (size_t)ref.pw * ref.ph * 4) == 0);
        free(ref.px);
      }
    }
    solo_release(&solo);
    for (int p = 0; p < SUB_COUNT; p++) {
      free(d_old[p].px);
      free(d_new[p].px);
    }
  }
  text_legacy = false;
  // (every glyph at every phase compared, each with ink on both sides: none passed for being empty on both)
  CHECK(compared == (long)n * np);
  CHECK(inked_both == compared);
  printf("  cold %.1fpt w%d @%.2fx tuning=%d (%d glyphs x %d phases, one glyph %d, compared %ld, inked both %ld)%s:\n",
         size, weight, sc, text_tuned() ? 1 : 0, n, np, *all_solo, compared, inked_both,
         small_path ? " [small hinted]" : "");
  printf("   before (Direct2D):\n");
  bucket_print("layout", &b_layout);
  bucket_print("measure", &b_measure);
  bucket_print("raster (each phase)", &b_raster);
  bucket_print("total first phase", &b_total);
  if (steps) {
    bucket_print("raster/d2d draw", &s_d2d);
    bucket_print("raster/wic lock", &s_lock);
    bucket_print("raster/downsample", &s_down);
  }
  printf("   after (glyph alone):\n");
  bucket_print("layout", &n_layout);
  bucket_print("measure+glyph", &n_measure);
  bucket_print("raster first phase", &n_raster);
  bucket_print("total first phase", &n_total);
  bucket_print("raster warm (kept)", &n_warm);
  if (steps) {
    bucket_print("raster/dwrite cover", &s_cover);
    bucket_print("raster/downsample a8", &s_down_a8);
  }
  printf("   parity: maxdiff=%d diff>0=%ld/%ld px (%.4f%%) diff>1=%ld, drawn by one alone=%d, place or size off=%d\n",
         par.maxdiff, par.diff0, par.px, par.px ? par.diff0 * 100.0 / par.px : 0.0, par.diff1, par.geom, *geom_off);
  for (size_t i = 0; i < sizeof all / sizeof all[0]; i++) bucket_free(all[i]);
  target_release_test(&tl);
  target_release_test(&tn);
  return par;
}

// Threads drawing the cold set at once (layout, measure and raster each), each its own target as the threads ahead
// have, the way before or from the glyph alone: wall ms.
struct ScaleCfg {
  volatile LONG next;
  int n;
  double size, sc;
  int weight;
  bool legacy;
  // (the frames' thread's, made before the threads start: theirs to read, as the threads ahead read an Ahead's)
  IDWriteTextFormat *format;
  IDWriteTypography *typography;
  volatile LONG failed;  // (a thread's target, layout or measure not made: less drawn is no faster)
};
static ScaleCfg g_scale;

static void thread_target_make(Target *t) {
  *t = {};
  D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, __uuidof(ID2D1Factory), NULL, (void **)&t->d2d);
  CoCreateInstance(CLSID_WICImagingFactory, NULL, CLSCTX_INPROC_SERVER, __uuidof(IWICImagingFactory),
                   (void **)&t->wic);
}

static void thread_target_free(Target *t) {
  ID2D1Factory *f = t->d2d;
  IWICImagingFactory *w = t->wic;
  target_release_test(t);
  if (f) f->Release();
  if (w) w->Release();
}

static ColdTimes cold_workers[4];

static ULONGLONG cold_cpu(void) {
  FILETIME created, ended, kernel, user;
  if (!GetThreadTimes(GetCurrentThread(), &created, &ended, &kernel, &user)) abort();
  return ((ULONGLONG)kernel.dwHighDateTime << 32) + kernel.dwLowDateTime +
         ((ULONGLONG)user.dwHighDateTime << 32) + user.dwLowDateTime;
}

struct ColdThread {
  ULONGLONG start;
  explicit ColdThread(void *arg) : start(cold_cpu()) {
    cold_times = (ColdTimes *)arg;
    *cold_times = {};
  }
  ~ColdThread() {
    cold_times->cpu = cold_cpu() - start;
    cold_times = NULL;
  }
};

// Only read after join. Queue includes idle sleep, take includes the frame's bounded wait.
// Neither the sum of workers' elapsed intervals nor their CPU times is the wall time.
static void cold_report(const char *kind, int n, LARGE_INTEGER f, double wall, const ColdTimes *frame = NULL) {
  double ms = 1000.0 / (double)f.QuadPart;
  double cpu = 0;
  for (int i = frame ? -1 : 0; i < n; i++) {
    const ColdTimes &v = i < 0 ? *frame : cold_workers[i];
    cpu += (double)v.cpu / 10000.0;
    printf("    %s %s%d ms: layout %.3f measure %.3f raster %.3f queue %.3f take %.3f cpu %.3f A8-grow(in raster) %.3f\n",
           kind, i < 0 ? "frame" : "worker", i < 0 ? 0 : i, v.layout * ms, v.measure * ms, v.raster * ms,
           v.queue * ms, v.take * ms, (double)v.cpu / 10000.0, v.grow * ms);
  }
  // The fractions are of the enclosing elapsed intervals summed over all participating threads.
  // clear+copy includes clipping on both paths. The direct path has no row copies.
  auto sum = [&](LONGLONG ColdTimes::*field) {
    LONGLONG ticks = frame ? frame->*field : 0;
    for (int i = 0; i < n; i++) ticks += cold_workers[i].*field;
    return ticks * ms;
  };
  auto part = [&](const char *label, LONGLONG ColdTimes::*field, double total) {
    double value = sum(field);
    printf(" %s %.3f (%.1f%%)", label, value, total ? 100.0 * value / total : 0.0);
  };
  double measure = sum(&ColdTimes::measure), raster = sum(&ColdTimes::raster);
  printf("    measure %.3f ms:", measure);
  part("GetMetrics", &ColdTimes::metrics, measure);
  part("GetLineMetrics", &ColdTimes::lines, measure);
  part("SetMax", &ColdTimes::set_max, measure);
  part("Overhang", &ColdTimes::overhang, measure);
  part("Draw", &ColdTimes::probe_draw, measure);
  if (!text_legacy) {
    printf("\n    raster %.3f ms:", raster);
    part("GA", &ColdTimes::analysis, raster);
    part("Bounds", &ColdTimes::texture_bounds, raster);
    part("Texture", &ColdTimes::texture, raster);
    part("clear+copy", &ColdTimes::clear_copy, raster);
    part("downsample", &ColdTimes::downsample, raster);
  }
  printf("\n");
  const char *path = text_legacy ? "legacy" : test_scalar_grow ? "scalar" :
                     test_use_overhang ? "overhang" : "texture-bounds";
  printf("    %s %s workers=%d wall %.3f ms, total thread CPU %.3f ms\n", kind, path, n, wall, cpu);
}

static DWORD WINAPI scale_thread(void *arg) {
  ColdThread profile(arg);
  CoInitializeEx(NULL, COINIT_MULTITHREADED);
  Target t;
  thread_target_make(&t);
  if (!t.d2d || !t.wic) InterlockedIncrement(&g_scale.failed);
  for (;;) {
    LONG i = InterlockedIncrement(&g_scale.next) - 1;
    if (i >= g_scale.n) break;
    WCHAR ch[2] = {cold_char((int)i), 0};
    // (as the threads ahead make theirs: layout_with, of a format the frames' thread made)
    IDWriteTextLayout *l = layout_with(ch, 1, g_scale.format, g_scale.typography);
    if (!l) {
      InterlockedIncrement(&g_scale.failed);
      continue;
    }
    ClusterBounds cb = {};
    SoloRun solo = {};
    if (!measure_bounds(l, g_scale.weight, &cb, g_scale.legacy ? NULL : &solo)) InterlockedIncrement(&g_scale.failed);
    Drawn d = {};
    draw_cluster(l, &cb, g_scale.sc, sub_dx((int)i & 3) / g_scale.sc, g_scale.size, g_scale.weight, &t, &d, &solo);
    // (every glyph of the set has ink: one drawn as nothing would be less work, not less time)
    if (!d.px) InterlockedIncrement(&g_scale.failed);
    solo_release(&solo);
    free(d.px);
    l->Release();
  }
  thread_target_free(&t);
  CoUninitialize();
  return 0;
}

// (the threads made, `made` of them: false where any could not be, those made waited for)
static bool threads_run(LPTHREAD_START_ROUTINE fn, int threads, HANDLE *th, int *made) {
  *made = 0;
  for (int i = 0; i < threads; i++) {
    th[i] = CreateThread(NULL, 0, fn, &cold_workers[i], 0, NULL);
    if (!th[i]) break;
    (*made)++;
  }
  return *made == threads;
}

// (the threads ended, their handles closed; where they could not be waited for, the test ends here: none of what they
// share is let go of while they may run)
static void threads_join(HANDLE *th, int made) {
  if (made > 0 && WaitForMultipleObjects((DWORD)made, th, TRUE, INFINITE) >= WAIT_OBJECT_0 + (DWORD)made) {
    printf("%s:%d: failed: threads not waited for (%lu)\n", __FILE__, __LINE__, GetLastError());
    fflush(stdout);
    abort();
  }
  for (int i = 0; i < made; i++) CloseHandle(th[i]);
}

// (-1: the threads could not all be made)
static double scale_run(int threads, bool legacy, double size, LARGE_INTEGER f, int weight = 400, int n = COLD_N) {
  text_legacy = legacy;
  g_scale.next = 0;
  g_scale.n = n;
  g_scale.size = size;
  g_scale.sc = 1.5;
  g_scale.weight = weight;
  g_scale.legacy = legacy;
  g_scale.format = format_for(size, weight, 0);
  g_scale.typography = typography_for(0);
  g_scale.failed = 0;
  CHECK(g_scale.format != NULL);
  HANDLE th[4] = {};
  int made = 0;
  LARGE_INTEGER t0, t1;
  QueryPerformanceCounter(&t0);
  bool all = g_scale.format && threads_run(scale_thread, threads, th, &made);
  threads_join(th, made);
  QueryPerformanceCounter(&t1);
  CHECK(all);
  CHECK(g_scale.failed == 0);
  cold_report(weight == 500 ? "scale-w500" : "scale-w400", made, f, qpc_us(t0, t1, f) / 1000.0);
  text_legacy = false;
  return all ? qpc_us(t0, t1, f) / 1000.0 : -1.0;
}

// The threads ahead as they run (ahead_try_claim_locked, ahead_draw_claimed), here started and stopped.
static volatile LONG e2e_stop, e2e_failed;
static DWORD WINAPI e2e_thread(void *arg) {
  ColdThread profile(arg);
  CoInitializeEx(NULL, COINIT_MULTITHREADED);
  Target t;
  thread_target_make(&t);
  if (!t.d2d || !t.wic) InterlockedIncrement(&e2e_failed);
  for (;;) {
    LARGE_INTEGER queued, claimed;
    QueryPerformanceCounter(&queued);
    EnterCriticalSection(&ahead_lock);
    Ahead *a = NULL;
    uint8_t claim = 0;
    bool stop = false;
    for (;;) {
      if (e2e_stop) {
        stop = true;
        break;
      }
      int prio = THREAD_PRIORITY_NORMAL;
      Ahead *to_free = NULL;
      if (ahead_try_claim_locked(&a, &claim, &prio, &to_free)) break;
      if (to_free) {
        LeaveCriticalSection(&ahead_lock);
        ahead_free(to_free);
        EnterCriticalSection(&ahead_lock);
        continue;
      }
      SleepConditionVariableCS(&ahead_more, &ahead_lock, INFINITE);
    }
    LeaveCriticalSection(&ahead_lock);
    QueryPerformanceCounter(&claimed);
    cold_times->queue += claimed.QuadPart - queued.QuadPart;
    if (stop) break;
    ahead_draw_claimed(a, claim, &t);
  }
  thread_target_free(&t);
  CoUninitialize();
  return 0;
}

// A page's first frame: 1000 cold Han asked ahead bottom first with paint priority (as the frame's pre-scan asks
// them), then each asked of mb_host_glyph top first on this thread, `workers` threads ahead: the ms this thread took,
// and what its glyphs came of.
static void e2e_run(int workers, bool legacy, double size, LARGE_INTEGER f, int weight = 400, int n = COLD_HAN) {
  ahead_forget();
  drain_ahead_queues_test();
  // (every key, glyph, layout and kept measure let go of: cold as a page never drawn)
  keys_stale = 1;
  keys_sweep();
  text_legacy = legacy;
  double saved_scale = text_scale;
  text_scale = 1.5;
  int32_t *keys = (int32_t *)malloc(sizeof(int32_t) * (size_t)n);
  int32_t *rev = (int32_t *)malloc(sizeof(int32_t) * (size_t)n);
  if (!keys || !rev) abort();
  for (int i = 0; i < n; i++) {
    WCHAR ch[2] = {cold_char(i), 0};
    int k = text_key(ch, size, weight, 0);
    CHECK(k >= 0);
    if (k < 0) {
      text_legacy = false;
      text_scale = saved_scale;
      free(keys);
      free(rev);
      return;
    }
    entry_at(k)->bounds = {};
    entry_at(k)->subs_queued = 0;
    keys[i] = k | ((i & 3) << 26);
  }
  for (int i = 0; i < n; i++) rev[i] = keys[n - 1 - i] | MB_AHEAD_PAINT_BIT;
  e2e_stop = 0;
  e2e_failed = 0;
  HANDLE th[4] = {};
  int made = 0;
  bool all = threads_run(e2e_thread, workers, th, &made);
  CHECK(all);
  ahead_threads = made;
  text_stats = {};
  ahead_waited_ms = 0;
  LARGE_INTEGER t0, t1, dispatched;
  int up0 = up_n;
  ColdTimes frame = {};
  {
    ColdThread profile(&frame);
    QueryPerformanceCounter(&t0);
    mb_host_glyphs_ahead(rev, n);
    QueryPerformanceCounter(&dispatched);
    double out[7];
    for (int i = 0; i < n; i++) {
      mb_host_glyph(keys[i], out);
      mb_host_glyph_put(keys[i], 0, 0);
    }
    QueryPerformanceCounter(&t1);
  }
  mb_text_flush_ahead();
  EnterCriticalSection(&ahead_lock);
  e2e_stop = 1;
  WakeAllConditionVariable(&ahead_more);
  LeaveCriticalSection(&ahead_lock);
  threads_join(th, made);
  ahead_threads = 0;
  printf("  e2e %s workers=%d (made %d): frames' thread %.2f ms for %d glyphs; taken %ld, drawn here %ld (waited %ld, found %ld, "
         "%.2f ms), drawn again though begun %ld\n",
         legacy ? "before" : "after ", workers, made, qpc_us(t0, t1, f) / 1000.0, n, text_stats.taken,
         text_stats.drawn, text_stats.waited, text_stats.waited_found, text_stats.wait_ms, text_stats.skipped);
  printf("    w%d dispatch %.3f ms, consume %.3f ms\n", weight, qpc_us(t0, dispatched, f) / 1000.0,
         qpc_us(dispatched, t1, f) / 1000.0);
  cold_report("e2e", made, f, qpc_us(t0, t1, f) / 1000.0, &frame);
  CHECK(text_stats.taken + text_stats.drawn == n);
  // (each glyph drawn with ink, put in the atlas)
  CHECK(up_n - up0 == n);
  CHECK(e2e_failed == 0);
  text_legacy = false;
  text_scale = saved_scale;
  ahead_forget();
  drain_ahead_queues_test();
  free(keys);
  free(rev);
}

// A phase a thread at normal priority is drawing, finished by it a moment later (wait_finisher).
struct WaitFinish {
  Ahead *a;
  int sub;
};

static DWORD WINAPI wait_finisher(void *p) {
  WaitFinish *w = (WaitFinish *)p;
  // (once the frames' thread waits for it: counted under ahead_lock as it begins to, the lock let go only as it sleeps;
  // given up after 5 s, the test's checks then failing rather than hanging)
  ULONGLONG until = GetTickCount64() + 5000;
  for (;;) {
    EnterCriticalSection(&ahead_lock);
    long waiting = text_stats.waited;
    LeaveCriticalSection(&ahead_lock);
    if (waiting || GetTickCount64() > until) break;
    SwitchToThread();
  }
  Drawn d = {};
  d.pw = d.ph = 2;
  d.px = (uint8_t *)calloc(2 * 2 * 4, 1);
  d.w = d.h = 1.0;
  ahead_finish_phase(w->a, w->sub, true, d);
  return 0;
}

static bool same_bounds(const ClusterBounds &a, const ClusterBounds &b) {
  return a.valid == b.valid && a.ink_bounds == b.ink_bounds && a.x0 == b.x0 && a.y0 == b.y0 && a.x1 == b.x1 && a.y1 == b.y1 &&
         a.base == b.base && a.box_w == b.box_w && a.box_h == b.box_h && a.color == b.color &&
         a.static_weight == b.static_weight;
}

static bool same_run(const SoloRun &a, const SoloRun &b) {
  if (a.face != b.face) {
    IDWriteFontFace5 *face = NULL;
    if (!a.face || !b.face || FAILED(a.face->QueryInterface(__uuidof(IDWriteFontFace5), (void **)&face))) return false;
    BOOL equal = face->Equals(b.face);
    face->Release();
    if (!equal) return false;
  }
  return a.gid == b.gid && a.em == b.em && a.adv == b.adv && a.off.advanceOffset == b.off.advanceOffset &&
         a.off.ascenderOffset == b.off.ascenderOffset && a.bx == b.bx && a.by == b.by &&
         a.sideways == b.sideways && a.bidi == b.bidi && a.mode == b.mode;
}

static bool same_picture(const Drawn &a, const Drawn &b) {
  return a.pw == b.pw && a.ph == b.ph && a.w == b.w && a.h == b.h && a.ox == b.ox && a.oy == b.oy &&
         a.color == b.color && same_bounds(a.bounds, b.bounds) &&
         ((!a.px && !b.px) || (a.px && b.px && memcmp(a.px, b.px, (size_t)a.pw * a.ph * 4) == 0));
}

// What is measured of a key is kept for every thread and phase (memo_get / memo_put), in its epoch alone; a glyph
// kept so is drawn again with no layout made; the frames' thread waits for a phase a thread at normal priority draws
// rather than draw it again, within the frame's share of waiting.
static void test_memo_and_wait(void) {
  init();
  if (!dw || !d2d || !wic) return;
  ahead_forget();
  drain_ahead_queues_test();
  memo_clear();
  layout_cache_clear();
  text_scale = 2.0;
  const WCHAR han[2] = {0x6C38, 0};
  int k = text_key(han, 15.0, 400, 0);
  CHECK(k >= 0);
  if (k < 0) return;
  entry_at(k)->bounds = {};
  entry_at(k)->subs_queued = 0;

  // 1. Drawn on the frames' thread: measured once, kept with its one glyph.
  double out[7];
  mb_host_glyph(k, out);
  CHECK(out[2] > 0 && out[3] > 0);
  mb_host_glyph_put(k, 0, 0);
  RunMemo m;
  CHECK(memo_get(k, memo_epoch, &m));
  CHECK(m.cb.valid && !m.cb.ink_bounds && m.solo.face != NULL && !m.cb.color);

  // 2. Another phase with its layout let go of: drawn from the kept glyph, no layout made again, the same picture as
  //    its layout gives (the way before, within a level).
  layout_cache_clear();
  mb_host_glyph(k | (1 << 26), out);
  CHECK(layout_cache[k & (LAYOUT_CACHE_CAP - 1)].l == NULL);
  CHECK(held_px != NULL);
  Drawn kept_d = {};
  kept_d.pw = held_w;
  kept_d.ph = held_h;
  kept_d.px = held_px;
  kept_d.ox = out[4];
  kept_d.oy = out[5];
  kept_d.w = out[2];
  kept_d.h = out[3];
  kept_d.color = (int)out[6];
  kept_d.bounds = entry_at(k)->bounds;
  // A memo hit must use the same baseline even when no layout is available.
  Target replay = {};
  Drawn copied = {}, retry = {};
  CHECK(draw_cluster(NULL, &m.cb, 2.0, sub_dx(1) / 2.0, 15.0, 400, &replay, &copied, &m.solo));
  CHECK(same_picture(kept_d, copied));
  free(copied.px);
  test_fail_texture = true;
  CHECK(!draw_cluster(NULL, &m.cb, 2.0, sub_dx(1) / 2.0, 15.0, 400, &replay, &retry, &m.solo));
  CHECK(!retry.px && !retry.bounds.valid);
  free(retry.px);
  retry = {};
  test_fail_texture = false;
  target_release_test(&replay);
  text_legacy = true;
  IDWriteTextLayout *l = make_layout(han, 1, 15.0, 400, 0);
  CHECK(l != NULL);
  Drawn before = {};
  if (l) {
    ClusterBounds cb = {};
    measure_bounds(l, 400, &cb);
    Target t = {};
    t.d2d = d2d;
    t.wic = wic;
    draw_cluster(l, &cb, 2.0, sub_dx(1) / 2.0, 15.0, 400, &t, &before);
    // With a layout the failed texture must fall back to the same D2D picture.
    text_legacy = false;
    test_fail_texture = true;
    CHECK(draw_cluster(l, &m.cb, 2.0, sub_dx(1) / 2.0, 15.0, 400, &t, &retry, &m.solo));
    test_fail_texture = false;
    CHECK(!m.cb.ink_bounds && retry.bounds.ink_bounds && retry.px && same_picture(before, retry));
    // Rebuilding after a failed memo hit also completes the deferred box on a valid cache entry.
    ClusterBounds rebuilt = m.cb;
    CHECK(measure_bounds(l, 400, &rebuilt) && same_bounds(rebuilt, cb));
    // A cached ink box does not imply that a fresh layout has already been fitted.
    IDWriteTextLayout *fresh = make_layout(han, 1, 15.0, 400, 0);
    CHECK(fresh != NULL);
    if (fresh) {
      SoloRun cached = {};
      CHECK(measure_bounds(fresh, 400, &rebuilt, &cached) && cached.face);
      CHECK(fresh->GetMaxWidth() == 1e6f && fresh->GetMaxHeight() == 1e6f);
      Drawn fallback_draw = {};
      test_fail_texture = true;
      CHECK(draw_cluster(fresh, &rebuilt, 2.0, sub_dx(1) / 2.0, 15.0, 400, &t, &fallback_draw, &cached));
      test_fail_texture = false;
      CHECK(fresh->GetMaxWidth() == (FLOAT)cb.box_w && fresh->GetMaxHeight() == (FLOAT)cb.box_h);
      CHECK(same_picture(before, fallback_draw));
      free(fallback_draw.px);
      solo_release(&cached);
      fresh->Release();
    }
    Drawn from_full = {};
    CHECK(draw_cluster(NULL, &rebuilt, 2.0, sub_dx(1) / 2.0, 15.0, 400, &t, &from_full, &m.solo));
    CHECK(from_full.px && from_full.pw == kept_d.pw && from_full.ph == kept_d.ph && kept_d.px &&
          from_full.ox == kept_d.ox && from_full.oy == kept_d.oy &&
          memcmp(from_full.px, kept_d.px, (size_t)kept_d.pw * kept_d.ph * 4) == 0);
    free(from_full.px);
    // Compare the memo hit with the former fixed origin and copied texture, too.
    Drawn old = {};
    test_use_overhang = test_copy_texture = true;
    CHECK(draw_cluster(NULL, &rebuilt, 2.0, sub_dx(1) / 2.0, 15.0, 400, &t, &old, &m.solo));
    test_use_overhang = test_copy_texture = false;
    Drawn expected = kept_d;
    expected.bounds = rebuilt;
    CHECK(same_picture(expected, old));
    free(old.px);
    free(retry.px);
    target_release_test(&t);
    l->Release();
  }
  text_legacy = false;
  solo_release(&m.solo);
  Parity p = {};
  parity_add(&p, &before, &kept_d, 2.0);
  CHECK(parity_fine_same(&p, 28));
  free(before.px);
  mb_host_glyph_put(k | (1 << 26), 0, 0);

  // 3. Kept only in its epoch: what a thread measured before the keys were let go of is not kept after.
  int old_epoch = memo_epoch;
  memo_clear();
  CHECK(memo_epoch != old_epoch);
  CHECK(!memo_get(k, memo_epoch, &m));
  ClusterBounds cb_any = {};
  cb_any.valid = true;
  memo_put(k, old_epoch, &cb_any, NULL);
  CHECK(!memo_get(k, memo_epoch, &m));
  CHECK(!memo_get(k, old_epoch, &m));

  // 4. A phase a thread at normal priority draws: waited for and taken, not drawn again.
  int k2 = text_key(L"Q", 15.0, 400, 0);
  CHECK(k2 >= 0);
  if (k2 < 0) return;
  entry_at(k2)->subs_queued = 0;
  int32_t ask[1] = {k2 | MB_AHEAD_PAINT_BIT};
  mb_host_glyphs_ahead(ask, 1);
  Ahead *a = k2 < ahead_of_cap ? ahead_of[k2] : NULL;
  CHECK(a != NULL);
  if (!a) return;
  EnterCriticalSection(&ahead_lock);
  a->want_mask &= (uint8_t)~0x01;
  a->paint_mask &= (uint8_t)~0x01;
  a->drawing_mask |= 0x01;
  a->normal_mask |= 0x01;
  LeaveCriticalSection(&ahead_lock);
  ahead_threads = 1;
  ahead_waited_ms = 0;
  text_stats = {};
  // (the share made long for this wait: the thread finishes it only once this one waits, under the lock, so however
  // busy the machine the wait ends by the thread, never by the clock)
  ahead_wait_frame_ms = 10000.0;
  WaitFinish wf = {a, 0};
  HANDLE th = CreateThread(NULL, 0, wait_finisher, &wf, 0, NULL);
  CHECK(th != NULL);
  Drawn d = {};
  if (th) {
    CHECK(drawn_ahead(k2, 0, &d));
    CHECK(d.px != NULL);
    CHECK(text_stats.waited == 1 && text_stats.waited_found == 1 && text_stats.skipped == 0);
    free(d.px);
    CHECK(WaitForSingleObject(th, INFINITE) == WAIT_OBJECT_0);
    CloseHandle(th);
  }
  ahead_wait_frame_ms = AHEAD_WAIT_FRAME_MS;

  // 5. Past the frame's share of waiting: not waited for, drawn again (skip_mask) as before.
  int k3 = text_key(L"R", 15.0, 400, 0);
  CHECK(k3 >= 0);
  if (k3 < 0) return;
  entry_at(k3)->subs_queued = 0;
  int32_t ask3[1] = {k3 | MB_AHEAD_PAINT_BIT};
  mb_host_glyphs_ahead(ask3, 1);
  Ahead *a3 = k3 < ahead_of_cap ? ahead_of[k3] : NULL;
  CHECK(a3 != NULL);
  if (a3) {
    EnterCriticalSection(&ahead_lock);
    a3->want_mask &= (uint8_t)~0x01;
    a3->paint_mask &= (uint8_t)~0x01;
    a3->drawing_mask |= 0x01;
    a3->normal_mask |= 0x01;
    LeaveCriticalSection(&ahead_lock);
    ahead_waited_ms = ahead_wait_frame_ms;
    Drawn d3 = {};
    CHECK(!drawn_ahead(k3, 0, &d3));
    EnterCriticalSection(&ahead_lock);
    CHECK((a3->skip_mask & 0x01) != 0);
    LeaveCriticalSection(&ahead_lock);
    CHECK(text_stats.skipped == 1);
    Drawn wd = {};
    ahead_finish_phase(a3, 0, true, wd);
    // the frame's share comes back as the next frame begins
    mb_text_flush_ahead();
    CHECK(ahead_waited_ms == 0);
  }
  ahead_threads = 0;
  ahead_forget();
  drain_ahead_queues_test();

  // 6. A layout's drawing that fails part way (the probe's run refused): nothing measured, no glyph taken of what came
  //    before, nothing kept; measured again once it does not.
  {
    IDWriteTextLayout *lf = make_layout(han, 1, 15.0, 400, 0);
    CHECK(lf != NULL);
    if (lf) {
      ClusterBounds cbf = {};
      SoloRun sf = {};
      test_probe_runs = 0;
      test_probe_fail_run = 1;
      measure_bounds(lf, 400, &cbf, &sf);
      CHECK(!cbf.valid && sf.face == NULL);
      test_probe_fail_run = 0;
      measure_bounds(lf, 400, &cbf, NULL);
      CHECK(cbf.valid);
      // (measured, its glyph looked for again: the drawing failing, none)
      test_probe_runs = 0;
      test_probe_fail_run = 1;
      CHECK(!solo_of(lf, &sf) && sf.face == NULL);
      test_probe_fail_run = 0;
      CHECK(solo_of(lf, &sf) && sf.face != NULL);
      solo_release(&sf);
      lf->Release();
    }
    // two runs (a Latin letter, then a Han in another face): failing at the second, after the first's glyph was seen
    const WCHAR two[3] = {L'A', 0x6C38, 0};
    IDWriteTextLayout *l2r = make_layout(two, 2, 15.0, 400, 0);
    CHECK(l2r != NULL);
    if (l2r) {
      ClusterBounds c2 = {};
      SoloRun s2 = {};
      test_probe_runs = 0;
      test_probe_fail_run = 2;
      measure_bounds(l2r, 400, &c2, &s2);
      CHECK(!c2.valid && s2.face == NULL);
      test_probe_runs = 0;
      CHECK(!solo_of(l2r, &s2) && s2.face == NULL);
      test_probe_fail_run = 0;
      l2r->Release();
    }
    // on the frames' thread: nothing drawn or kept, every glyph asked for again (the generation moved on, a frame
    // asked for); asked again at the same phase, measured, drawn and kept
    memo_clear();
    layout_cache_clear();
    entry_at(k)->bounds = {};
    int gen0 = generation, frames0 = request_frame_n;
    mb_text_window(NULL);
  own_refusals = {};
    test_probe_runs = 0;
    test_probe_fail_run = 1;
    mb_host_glyph(k, out);
    test_probe_fail_run = 0;
    CHECK(held_px == NULL && out[2] == 0 && out[3] == 0);
    CHECK(generation != gen0 && request_frame_n == frames0 + 1);
    RunMemo mf;
    CHECK(!memo_get(k, memo_epoch, &mf));
    CHECK(!entry_at(k)->bounds.valid);
    mb_text_set_scale(text_scale);
    mb_host_glyph(k, out);
    CHECK(held_px != NULL && out[2] > 0 && out[3] > 0);
    mb_host_glyph_put(k, 0, 0);
    CHECK(entry_at(k)->bounds.valid);
    CHECK(memo_get(k, memo_epoch, &mf) && mf.solo.face != NULL);
    solo_release(&mf.solo);
  }

  // 7. A thread ahead that cannot measure its glyph: no phase drawn or put down as drawn, nothing kept; the frames'
  //    thread draws it as it asks.
  {
    int k4 = text_key(L"S", 15.0, 400, 0);
    CHECK(k4 >= 0);
    if (k4 >= 0) {
      ahead_forget();
      drain_ahead_queues_test();
      entry_at(k4)->bounds = {};
      entry_at(k4)->subs_queued = 0;
      int32_t ask4[1] = {k4 | MB_AHEAD_PAINT_BIT};
      mb_host_glyphs_ahead(ask4, 1);
      Ahead *a4 = k4 < ahead_of_cap ? ahead_of[k4] : NULL;
      CHECK(a4 != NULL);
      Ahead *got = NULL, *to_free = NULL;
      uint8_t claim = 0;
      int prio = THREAD_PRIORITY_NORMAL;
      EnterCriticalSection(&ahead_lock);
      bool claimed = ahead_try_claim_locked(&got, &claim, &prio, &to_free);
      LeaveCriticalSection(&ahead_lock);
      CHECK(claimed && got == a4 && claim == 0x01);
      if (claimed && got == a4) {
        Target t = {};
        t.d2d = d2d;
        t.wic = wic;
        test_probe_runs = 0;
        test_probe_fail_run = 1;
        ahead_draw_claimed(a4, claim, &t);
        test_probe_fail_run = 0;
        target_release_test(&t);
        EnterCriticalSection(&ahead_lock);
        CHECK(a4->have_mask == 0 && a4->drawing_mask == 0 && a4->drawn[0].px == NULL);
        LeaveCriticalSection(&ahead_lock);
        RunMemo m4;
        CHECK(!memo_get(k4, memo_epoch, &m4));
        Drawn d4 = {};
        CHECK(!drawn_ahead(k4, 0, &d4));
      }
      ahead_forget();
      drain_ahead_queues_test();
    }
  }
}


// Alternate independent layouts. Draw first is diagnostic only: it may pay for deferred shaping.
// Neither that run nor its coordinates feed the strict overhang vs texture-bounds comparison below.
static void bench_first_draw(double size, int weight, int n, LARGE_INTEGER f) {
  ColdTimes times = {};
  LONGLONG first = 0;
  int different = 0;
  for (int i = 0; i < n; i++) {
    WCHAR ch[] = {cold_char(cold_pick(i, n)), 0};
    SoloRun raw = {}, measured = {};
    ClusterBounds cb = {};
    ColorProbe probe;
    probe.want_solo = true;
    probe.check_weight = weight > 400 && weight < 700;
    for (int j = 0; j < 2; j++) {
      IDWriteTextLayout *l = make_layout(ch, 1, size, weight, 0);
      CHECK(l != NULL);
      if (!l) continue;
      if (j == (i & 1)) {
        HRESULT hr;
        {
          ColdStage timer(&first);
          hr = l->Draw(NULL, &probe, 0, 0);
        }
        CHECK(SUCCEEDED(hr) && !probe.failed);
        probe.take_solo(&raw);
      } else {
        cold_times = &times;
        CHECK(measure_bounds(l, weight, &cb, &measured));
        cold_times = NULL;
      }
      l->Release();
    }
    if (!raw.face || !same_run(raw, measured) || raw.by != cb.base || probe.color != cb.color ||
        probe.static_weight != cb.static_weight) different++;
    solo_release(&raw);
    solo_release(&measured);
  }
  double ms = 1000.0 / (double)f.QuadPart;
  CHECK(times.set_max == 0 && times.overhang == 0);
  printf("  fresh layouts w%d n=%d ms: Draw-first %.3f, GetMetrics-first %.3f, Draw after metrics (no SetMax) %.3f, "
         "full measure %.3f, run/base differences %d\n", weight, n, first * ms, times.metrics * ms,
         times.probe_draw * ms, times.measure * ms, different);
}

// Independent fresh layouts for the previous overhang path and the texture-bounds path.
// The internal canvas may differ. Compare every output byte and the external geometry after trim.
static void check_solo_bounds(double size, int weight, double sc, bool all_phases) {
  const int n = 96;  // 64 Han and 32 ASCII
  int np = all_phases ? SUB_COUNT : 2;
  const WCHAR *extra[] = {L"A\nB", L" ", L"\xD83D\xDE00", L"\x05D0", L"\nA", L"A\x6C38"};
  Target targets[2] = {};
  for (Target &t : targets) {
    t.d2d = d2d;
    t.wic = wic;
  }
  // Equivalent integer pixel translations can round differently in double after trim.
  // Count even those residuals separately. No tolerance on bytes or dimensions.
  const double offset_limit_px = 1e-10;
  int pairs = 0, pixels = 0, geometry = 0, rounding = 0, maxdiff = 0;
  double max_offset = 0;
  for (int i = 0; i < n + (int)(sizeof extra / sizeof extra[0]); i++) {
    WCHAR ch[] = {i < n ? cold_char(cold_pick(i, n)) : (WCHAR)0, 0};
    const WCHAR *s = i < n ? ch : extra[i - n];
    IDWriteTextLayout *l[2] = {};
    ClusterBounds cb[2] = {};
    SoloRun run[2] = {};
    bool ready = true;
    for (int j = 0; j < 2; j++) {
      test_use_overhang = j == 0;
      l[j] = make_layout(s, (int)wcslen(s), size, weight, 0);
      if (!l[j] || !measure_bounds(l[j], weight, &cb[j], &run[j])) ready = false;
    }
    CHECK(ready && cb[0].valid && cb[1].valid && cb[0].ink_bounds && same_run(run[0], run[1]));
    if (run[1].face) CHECK(!cb[1].ink_bounds && cb[1].x0 == 0 && cb[1].y0 == 0 &&
                           cb[1].x1 == cb[1].box_w && cb[1].y1 == cb[1].box_h);
    CHECK(cb[0].base == cb[1].base && cb[0].box_w == cb[1].box_w && cb[0].box_h == cb[1].box_h &&
          cb[0].color == cb[1].color && cb[0].static_weight == cb[1].static_weight);
    if (i < n) CHECK(run[1].face && !cb[1].ink_bounds);
    if (ready && run[1].face) {
      CHECK(l[1]->GetMaxWidth() == 1e6f && l[1]->GetMaxHeight() == 1e6f);
      CHECK(l[0]->GetMaxWidth() == (FLOAT)cb[0].box_w && l[0]->GetMaxHeight() == (FLOAT)cb[0].box_h);
    }
    if (ready && wcschr(s, L'\n')) {
      DWRITE_LINE_METRICS lines[2] = {};
      UINT32 count = 0;
      CHECK(SUCCEEDED(l[1]->GetLineMetrics(lines, 2, &count)) && count == 2);
      CHECK(cb[0].base > 0 && cb[0].base == lines[0].baseline && cb[1].base == lines[0].baseline);
      ClusterBounds refused = {};
      SoloRun missing = {};
      test_text_oom = 1;
      CHECK(!measure_bounds(l[1], weight, &refused, &missing));
      test_text_oom = 0;
      CHECK(!refused.valid && !missing.face);
      solo_release(&missing);
    }
    if (!run[1].face) CHECK(same_bounds(cb[0], cb[1]));
    for (int p = 0; ready && p < np; p++) {
      int phase = (i + p) & 3;
      double dx = sub_dx(phase) / sc;
      Drawn d[2] = {};
      for (int j = 0; j < 2; j++) {
        test_use_overhang = j == 0;
        CHECK(draw_cluster(run[j].face ? NULL : l[j], &cb[j], sc, dx, size, weight, &targets[j], &d[j], &run[j]));
        if (i < n) CHECK(d[j].px != NULL);
      }
      const Drawn &a = d[0], &b = d[1];
      double offset = fmax(fabs(a.ox - b.ox), fabs(a.oy - b.oy)) * sc;
      if (offset > max_offset) max_offset = offset;
      if (offset > 0) rounding++;
      bool shape = a.pw == b.pw && a.ph == b.ph && a.w == b.w && a.h == b.h &&
                   floor(a.ox * sc + 0.5) == floor(b.ox * sc + 0.5) &&
                   floor(a.oy * sc + 0.5) == floor(b.oy * sc + 0.5) &&
                   a.color == b.color && (a.px != NULL) == (b.px != NULL);
      if (!shape || offset > offset_limit_px) geometry++;
      int diff = 0;
      if (shape && a.px) {
        for (size_t k = 0; k < (size_t)a.pw * a.ph * 4; k++) {
          int delta = abs((int)a.px[k] - b.px[k]);
          if (delta > diff) diff = delta;
        }
      }
      if (diff) pixels++;
      if (diff > maxdiff) maxdiff = diff;
      if ((!shape || offset > offset_limit_px || diff) && geometry + pixels <= 3)
        printf("  U+%04X phase %d old %dx%d at %.17g %.17g new %dx%d at %.17g %.17g maxdiff %d\n",
               (unsigned)s[0], phase, a.pw, a.ph, a.ox, a.oy, b.pw, b.ph, b.ox, b.oy, diff);
      if (i < n) pairs++;
      free(d[0].px);
      free(d[1].px);
    }
    for (int j = 0; j < 2; j++) {
      solo_release(&run[j]);
      if (l[j]) l[j]->Release();
    }
  }
  printf("  overhang vs texture-bounds w%d %.1f@%.2f tuned=%d %d phase pairs + extras, "
         "RGBA mismatches %d maxdiff %d geometry mismatches %d nonidentical offsets %d peak %.12g px\n",
         weight, size, sc, (int)text_tuned(), pairs, pixels, maxdiff, geometry, rounding, max_offset);
  CHECK(pairs == n * np && pixels == 0 && geometry == 0);
  for (Target &t : targets) target_release_test(&t);
}

// Derive a smaller canvas from the reference bounds so clipping is exercised across font versions.
static void check_cover_clip(void) {
  IDWriteTextLayout *l = make_layout(L"H", 1, 16.0, 400, 0);
  CHECK(l != NULL);
  if (!l) return;
  ClusterBounds cb = {};
  SoloRun run = {};
  bool ready = measure_bounds(l, 400, &cb, &run) && run.face;
  l->Release();
  CHECK(ready);
  if (!ready) return;
  Target t = {};
  uint8_t ref[128 * 128], direct[128 * 128];
  RECT full = {};
  CHECK(!solo_cover(&run, 4, 0, 0, false, direct, 0, 128, &t, &full));
  CHECK(!solo_cover(&run, 4, 0, 0, false, direct, 128, -1, &t, &full));
  CHECK(!solo_cover(&run, 4, 0, 0, false, direct, 65536, 65536, &t, &full));
  CHECK(copy_solo_cover(&run, 4, 0, 0, false, ref, 128, 128, &t, &full));
  int w = (full.left + full.right) / 2, h = (full.top + full.bottom) / 2;
  CHECK(w > full.left && h > full.top && w < full.right && h < full.bottom);
  for (int off = 0; off < 2 && w > 0 && h > 0; off++) {
    double shift = off ? 64.0 : 0.0;
    RECT a = {}, b = {}, expected = {full.left, full.top, w, h};
    if (off) expected = {0, 0, 0, 0};
    memset(direct, 0xff, sizeof direct);
    CHECK(copy_solo_cover(&run, 4, shift, shift, false, ref, w, h, &t, &a));
    // If the disjoint case even tries to make a texture, the injected failure makes the test fail.
    test_fail_texture = off != 0;
    CHECK(solo_cover(&run, 4, shift, shift, false, direct, w, h, &t, &b));
    test_fail_texture = false;
    CHECK(EqualRect(&a, &expected) && EqualRect(&a, &b));
    CHECK(memcmp(ref, direct, (size_t)w * h) == 0);
  }
  target_release_test(&t);
  solo_release(&run);
}

static void bench_cold_cjk_buckets(void) {
  init();
  if (!dw || !d2d || !wic) return;
  LARGE_INTEGER f;
  QueryPerformanceFrequency(&f);
  SYSTEM_INFO si;
  GetSystemInfo(&si);
  printf("cold-cjk-bench (cpus=%lu):\n", (unsigned long)si.dwNumberOfProcessors);
  check_cover_clip();
  // (text tuning off, the default: < 15 px/em at 125%+ takes the hinted small path)
  mb_host_set_win_text_tuning(0);
  const bool full_bench = win_text_bench_enabled();
  const int primary_n = full_bench ? COLD_N : 160;
  struct {
    double size;
    int weight;
    double sc;
    int n;
    bool steps;
    bool first_draw;
    bool all_phases;
    int tuning;
  } cfgs[] = {
      // the whole cold set in bench mode, or a representative 160-glyph slice in unit-test mode
      {14.0, 400, 1.5, primary_n, full_bench, true, false, 0},
      {14.0, 500, 1.5, primary_n, full_bench, true, false, 0},
      {14.0, 400, 2.0, primary_n, full_bench, true, false, 0},
      // parity at all four phases besides: 100%, the hinted small path, Bold, a title's size, and text tuning on (the
      // small size on the fine path at 125%, Medium at 150%)
      {14.0, 400, 1.0, 160, false, false, true, 0},
      {10.0, 400, 1.25, 160, false, false, true, 0},
      {14.0, 700, 1.25, 160, false, false, true, 0},
      {32.0, 400, 2.0, 160, false, false, true, 0},
      {10.0, 400, 1.25, 160, false, false, true, 1},
      {14.0, 500, 1.5, 160, false, false, true, 1},
  };
  for (size_t c = 0; c < sizeof cfgs / sizeof cfgs[0]; c++) {
    mb_host_set_win_text_tuning(cfgs[c].tuning);
    int all_solo = 0, geom_off = 0;
    Parity p = cold_config(cfgs[c].size, cfgs[c].weight, cfgs[c].sc, cfgs[c].n, cfgs[c].steps, cfgs[c].all_phases,
                           &all_solo, &geom_off, f);
    // (gate: the hinted small path drawn at its size is Direct2D's own to the byte; the 4x fine path is DirectWrite's
    // 17 levels a fine pixel where Direct2D 1.0's software target gives 5 (0, 64, 128, 191, 255): the same outline at
    // the same place, its edges finer, parity_fine_same; every glyph found one glyph)
    bool small_path = !text_tuned() && cfgs[c].sc >= 1.25 && cfgs[c].size * cfgs[c].sc < 15.0;
    if (small_path) {
      CHECK(p.maxdiff == 0 && p.diff0 == 0 && p.geom == 0 && geom_off == 0);
    } else {
      bool grown = cfgs[c].weight > 400 && cfgs[c].weight < 700;
      CHECK(parity_fine_same(&p, grown ? 32 : 28));
    }
    CHECK(all_solo == cfgs[c].n);
    bool first = cfgs[c].first_draw;
    for (size_t k = 0; k < c; k++)
      if (cfgs[k].first_draw && cfgs[k].size == cfgs[c].size && cfgs[k].weight == cfgs[c].weight) first = false;
    if (first) bench_first_draw(cfgs[c].size, cfgs[c].weight, cfgs[c].n, f);
    check_solo_bounds(cfgs[c].size, cfgs[c].weight, cfgs[c].sc, cfgs[c].all_phases);
  }
  mb_host_set_win_text_tuning(0);
  if (full_bench) {
    // threads at once (layout, measure and raster each), the way before and after at the same size: a run first thrown
    // away (DirectWrite's fonts loaded), then before, after, after, before (the mean of each pair)
    const int counts[2] = {1, 4};
    scale_run(2, false, 14.0, f);
    double before[2], after[2];
    for (int ci = 0; ci < 2; ci++) {
      double b1 = scale_run(counts[ci], true, 14.0, f);
      double a1 = scale_run(counts[ci], false, 14.0, f);
      double a2 = scale_run(counts[ci], false, 14.0, f);
      double b2 = scale_run(counts[ci], true, 14.0, f);
      before[ci] = (b1 + b2) / 2;
      after[ci] = (a1 + a2) / 2;
    }
    for (int li = 0; li < 2; li++) {
      double *ms = li == 0 ? before : after;
      printf("  scaling %s (%d glyphs @1.5x, mean of an ABBA pair): 1 thread %.2f ms, 4 %.2f ms (x%.2f)\n",
             li == 0 ? "before" : "after ", COLD_N, ms[0], ms[1], ms[0] / ms[1]);
    }
    // a page's first frame, end to end, at one size, every key let go of before each run: a run thrown away, then
    // before, after, after, before for each count of threads. (Glyphs are put through the tests' upload stand-in: what
    // this times is drawing and taking them; the program's wGlyph is what a real window's frame measures.)
    e2e_run(2, false, 13.0, f);
    for (int ci = 0; ci < 2; ci++) {
      e2e_run(counts[ci], true, 13.0, f);
      e2e_run(counts[ci], false, 13.0, f);
      e2e_run(counts[ci], false, 13.0, f);
      e2e_run(counts[ci], true, 13.0, f);
    }
    // Same DirectWrite path on both sides. Only the Medium A8 grow kernel changes.
    for (int i = 0; i < 4; i++) {
      test_scalar_grow = i == 0 || i == 3;
      scale_run(4, false, 14.0, f, 500);
      e2e_run(4, false, 14.0, f, 500);
    }
    test_scalar_grow = false;
    // Overhang/texture bounds at 400, texture bounds/overhang at 500. Each run joins before the switch.
    for (int i = 0; i < 4; i++) {
      test_use_overhang = i == 0 || i == 3;
      e2e_run(4, false, 14.0, f, i < 2 ? 400 : 500);
    }
    test_use_overhang = false;
  } else {
    // Unit-test mode: exercise every concurrency/kernel/bounds path once with 160 glyphs instead of repeated ABBA timing loops.
    const int n = 160;
    scale_run(1, false, 14.0, f, 400, n);
    scale_run(4, true, 14.0, f, 400, n);
    scale_run(4, false, 14.0, f, 400, n);
    e2e_run(4, true, 13.0, f, 400, n);
    e2e_run(4, false, 13.0, f, 400, n);
    test_scalar_grow = true;
    scale_run(4, false, 14.0, f, 500, n);
    e2e_run(4, false, 14.0, f, 500, n);
    test_scalar_grow = false;
    scale_run(4, false, 14.0, f, 500, n);
    e2e_run(4, false, 14.0, f, 500, n);
    test_use_overhang = true;
    e2e_run(4, false, 14.0, f, 400, n);
    e2e_run(4, false, 14.0, f, 500, n);
    test_use_overhang = false;
  }
  fflush(stdout);
}

// Reference unaccelerated DirectWrite mb_host_shape for 0-ULP parity verification.
static int32_t ref_mb_host_shape_dw(moonbit_string_t text, double size, int32_t weight, int32_t style, double *out) {
  init();
  int32_t len = Moonbit_array_length(text);
  int32_t cap = Moonbit_array_length(out) / 4;
  if (len <= 0 || cap <= 0) return 0;
  const WCHAR *s = (const WCHAR *)text;
  IDWriteTextLayout *l = make_layout(s, len, size, weight, style);
  if (!l) return 0;
  static DWRITE_CLUSTER_METRICS *rcm;
  static UINT32 rcm_cap;
  UINT32 n = 0;
  if (l->GetClusterMetrics(rcm, rcm_cap, &n) == E_NOT_SUFFICIENT_BUFFER) {
    rcm_cap = n * 2;
    rcm = (DWRITE_CLUSTER_METRICS *)realloc(rcm, rcm_cap * sizeof *rcm);
    l->GetClusterMetrics(rcm, rcm_cap, &n);
  }
  int32_t k = 0, pos = 0;
  for (UINT32 i = 0; i < n && k < cap; i++) {
    int clen = rcm[i].length;
    WCHAR c = s[pos];
    double adv = rcm[i].width;
    int key;
    if (c == '\n' || rcm[i].isNewline) {
      adv = 0;
      key = -1;
    } else if (c == ' ' || c == '\t') {
      key = -1;
    } else {
      key = intern(s + pos, clen, size, weight, style);
    }
    out[k * 4] = pos;
    out[k * 4 + 1] = clen;
    out[k * 4 + 2] = adv < 0 ? 0 : adv;
    out[k * 4 + 3] = key;
    k++;
    pos += clen;
  }
  l->Release();
  punct_solid(s, size, out, k);
  return k;
}

static void check_shape_pair(const WCHAR *ws, double size, int weight, int style, int cap_override) {
  int max_cl = cap_override > 0 ? cap_override : 1024;
  int32_t len = (int32_t)wcslen(ws);
  if (len > 511) len = 511;
  moonbit_string_t ms = moonbit_make_string_raw(len);
  if (len > 0) memcpy(ms, ws, (size_t)len * sizeof(WCHAR));
  uint32_t *mem_ref = (uint32_t *)calloc(1, 8 + sizeof(double) * 4 * (size_t)max_cl);
  uint32_t *mem_opt = (uint32_t *)calloc(1, 8 + sizeof(double) * 4 * (size_t)max_cl);
  if (!mem_ref || !mem_opt) abort();
  mem_ref[0] = (uint32_t)(4 * max_cl);
  mem_opt[0] = (uint32_t)(4 * max_cl);
  double *out_ref = (double *)(mem_ref + 2);
  double *out_opt = (double *)(mem_opt + 2);

  int32_t k_ref = ref_mb_host_shape_dw(ms, size, weight, style, out_ref);
  int32_t k_opt = mb_host_shape(ms, size, weight, style, out_opt);
  CHECK(k_opt == k_ref);
  if (k_opt == k_ref) {
    for (int32_t i = 0; i < k_opt * 4; i++) {
      if (out_opt[i] != out_ref[i]) {
        printf("shape mismatch (sz=%.1f w=%d st=%d cap=%d idx=%d): got=%.10g ref=%.10g\n",
               size, weight, style, cap_override, i, out_opt[i], out_ref[i]);
        failed = 1;
        break;
      }
    }
  }
  free(mem_ref);
  free(mem_opt);
  free((uint32_t *)ms - 2);
}

static void test_shape_cache_parity(void) {
  init();
  if (!dw) return;
  static const WCHAR *const corpus[] = {
      L"",
      L" ",
      L"AVATAR To Wa fi fl ff ffi ffl Typography, \"Quoted\" (Test) - 100%.",
      L"if (a != b && c === d) return fn->val <= 42; // TODO: /* ok */\n  let x = 0;",
      L"\x4F60\x597D\xFF0C\x4ECA\x5929\x600E\x4E48\x6837\xFF1F\xFF08\x6D4B\x8BD5\xFF09\xFF0C\x8FD9\x662F\x4E2D\x6587\x6392\x7248\x3002\x4E00\x4E8C\x4E09\x56DB\x4E94\x516D\x4E03\x516B\x4E5D\x5341\xFF01",
      L"2m ago \x00B7 Workstation-2 \x2014 \x4FEE\x590D Windows \x5361\x987F\xFF08" L"Case-79\xFF09\xFF0C\x9884\x8BA1\x8017\x65F6\x2026",
      L"2m ago \x00B7 Workstation-2 \x2014 \x4FEE\x590D Windows \x5361\x987F\xFF08" L"Case-80\xFF09\xFF0C\x9884\x8BA1\x8017\x65F6\x2026",
      L"https://example.com/very/long/unbroken/path/segment/0123456789abcdef",
      L"line1\r\nline2\tTabbed\nline3",
      L"Hi \xD83D\xDE00 1\xFE0F\x20E3 \x2764\xFE0F\x200D\xD83D\xDD25 ok",
      L"e\x0301 a\x0308 \x0645\x0631\x062D\x0628\x0627 \x3053\x3093\x306B\x3061\x306F \x041F\x0440\x0438\x0432\x0435\x0442",
      L"1/2 3/4 24/7 5/8 cup",
  };
  const int nc = (int)(sizeof corpus / sizeof corpus[0]);
  const double sizes[] = {10.0, 14.0, 15.3, 20.0};
  const int weights[] = {400, 500, 700};
  const int styles[] = {0, 1, 2, 4, 8, 32, 64, 96, 128};

  for (int si = 0; si < 4; si++) {
    for (int wi = 0; wi < 3; wi++) {
      for (int sti = 0; sti < 9; sti++) {
        // Pass 1 (cold unprobed), Pass 2 (triggers probe at >= 16 calls + populate), Pass 3 (100% warm cached fast path).
        for (int pass = 0; pass < 3; pass++) {
          for (int ci = 0; ci < nc; ci++) {
            check_shape_pair(corpus[ci], sizes[si], weights[wi], styles[sti], 0);
          }
        }
      }
    }
  }
  // Truncated cap checks (cap=1, cap=3) on ligatures, mono, CJK, mixed.
  check_shape_pair(L"office official fi fl", 15.0, 400, 0, 1);
  check_shape_pair(L"office official fi fl", 15.0, 400, 0, 3);
  check_shape_pair(L"const x = 42;", 14.0, 400, 2, 3);
  check_shape_pair(L"\x4F60\x597D\xFF0C\x4E16\x754C\x3002", 15.0, 400, 0, 3);

  static const WCHAR *const fuzz_tokens[] = {
      L"AV", L"To", L"Wa", L"fi", L"fl", L"ffi", L"->", L"!=", L"===", L"0123", L":42;", L"(!?)", L"\"q\"", L"'s'",
      L"case-79", L"Windows", L"DirectWrite", L"hello", L"world", L",", L".", L"-", L" ", L"\n",
      L"\x4E2D", L"\x56FD", L"\x4E00", L"\x4F60", L"\x597D", L"\x6D4B", L"\x8BD5",
      L"\xFF0C", L"\x3002", L"\xFF08", L"\xFF09", L"\xFF1A", L"\xFF01", L"\xFF1F", L"\x00B7", L"\x2014", L"\x2026",
      L"don\x2019" L"t", L"\x2018" L"a\x2019", L"\x201C" L"q\x201D", L"1\x2013" L"2",
  };
  const int ntok = (int)(sizeof fuzz_tokens / sizeof fuzz_tokens[0]);
  uint32_t rng = 0x5EED79u;
  auto next_rng = [&rng]() -> uint32_t {
    rng = rng * 1664525u + 1013904223u;
    return rng;
  };
  auto run_shape_fuzz = [&](int count) {
    const int fuzz_styles[] = {0, 1, 2, 4, 8, 32, 64};
    const double fuzz_sizes[] = {12.0, 15.0, 20.0};
    for (int iter = 0; iter < count && !failed; iter++) {
      WCHAR fbuf[256];
      int pos = 0;
      int parts = 1 + (int)(next_rng() % 14);
      for (int p = 0; p < parts && pos < 200; p++) {
        const WCHAR *tk = fuzz_tokens[next_rng() % (uint32_t)ntok];
        size_t tl = wcslen(tk);
        if (pos + (int)tl >= 240) break;
        memcpy(fbuf + pos, tk, tl * sizeof(WCHAR));
        pos += (int)tl;
      }
      fbuf[pos] = 0;
      double sz = fuzz_sizes[iter % 3];
      int wt = (iter % 3 == 0) ? 700 : 400;
      int st = fuzz_styles[iter % 7];
      check_shape_pair(fbuf, sz, wt, st, 0);
    }
  };

  // Multi-font parity + 300-string differential fuzz per installed system family.
  static const WCHAR *const extra_families[] = {
      L"Calibri", L"Times New Roman", L"Georgia", L"Cambria", L"Consolas", L"Cascadia Code", L"Cascadia Mono",
  };
  const int nfam = (int)(sizeof extra_families / sizeof extra_families[0]);
  int tested_extra = 0;
  for (int fi = 0; fi < nfam; fi++) {
    int32_t flen = (int32_t)wcslen(extra_families[fi]);
    moonbit_string_t sfam = moonbit_make_string_raw(flen);
    memcpy(sfam, extra_families[fi], (size_t)flen * sizeof(WCHAR));
    int32_t ok_add = mb_host_face_add_family(1, sfam);
    free((uint32_t *)sfam - 2);
    if (!ok_add) continue;
    tested_extra++;
    for (int pass = 0; pass < 3; pass++) {
      for (int ci = 0; ci < nc; ci++) {
        check_shape_pair(corpus[ci], 15.0, 400, 0, 0);
        check_shape_pair(corpus[ci], 15.0, 700, 64, 0);
      }
    }
    run_shape_fuzz(300);
  }
  CHECK(n_shape_fonts > 0);
  mb_host_face_clear(1);
  CHECK(n_shape_fonts == 0);
  CHECK(tested_extra >= 2);

  // Cache invalidation checks: keys_sweep and face_changed.
  check_shape_pair(corpus[2], 15.0, 400, 0, 0);
  CHECK(n_shape_fonts > 0);
  keys_stale = 1;
  keys_sweep();
  CHECK(n_shape_fonts == 0);
  check_shape_pair(corpus[2], 15.0, 400, 0, 0);
  check_shape_pair(corpus[4], 15.0, 400, 0, 0);
  CHECK(n_shape_fonts > 0);
  mb_host_face_set_ligatures(1, 0);
  CHECK(n_shape_fonts == 0);
  check_shape_pair(corpus[2], 15.0, 400, 0, 0);
  mb_host_face_set_ligatures(1, 1);

  // 1,500-string randomized differential fuzz on default font set (0-ULP vs ref_mb_host_shape_dw).
  run_shape_fuzz(1500);
  printf("shape_cache_parity: ok (extra_families=%d)\n", tested_extra);
}

// Memory out: intern gives no key (-1) and leaves every key given before as it was; a glyph drawn with no room for
// its pixels gives an empty picture (the fine path falls back to the target); queue_push holds nothing it has no room
// for; ahead_enqueue_one asks nothing; then, with memory again, all as before.
// (keys made until the next asks for a new page of entries: memory then asked, refused while test_text_oom is set)
static int oom_fill_n;
static void fill_to_key_page_end(void) {
  while (entries_n() % KEY_PAGE_SIZE != 0) {
    WCHAR f[2] = {(WCHAR)(0xE000 + (oom_fill_n & 0x7FF)), (WCHAR)(0xE800 + ((oom_fill_n >> 11) & 0x7FF))};
    oom_fill_n++;
    if (intern(f, 2, 13.5, 400, 0) < 0) break;
  }
}

static void test_text_oom_paths(void) {
  if (!dw) return;
  const WCHAR a[] = {L'O', L'o', L'm'};
  int k0 = intern(a, 1, 13.0, 400, 0);
  CHECK(k0 >= 0);
  // (an entry not seen yet, its page made: refused)
  fill_to_key_page_end();
  int n0 = entries_n();
  size_t pool0 = pool_len;
  test_text_oom = 1;
  CHECK(intern(a + 1, 2, 13.0, 400, 0) == -1);
  test_text_oom = 0;
  CHECK(entries_n() == n0 && pool_len == pool0);
  CHECK(intern(a, 1, 13.0, 400, 0) == k0);  // (still found, the table as it was)
  // a page of the pool refused (the text of the next entry past the one it is in), the entry's page made
  {
    size_t room = POOL_PAGE_SIZE - (pool_len & (POOL_PAGE_SIZE - 1));
    WCHAR *fill = (WCHAR *)malloc(sizeof(WCHAR) * room);
    for (size_t i = 0; i < room; i++) fill[i] = (WCHAR)(0x4E00 + (i * 7 + 3) % 20000);
    CHECK(intern(fill, (int)room, 13.0, 400, 0) >= 0);
    free(fill);
    CHECK((pool_len & (POOL_PAGE_SIZE - 1)) == 0);
  }
  n0 = entries_n();
  pool0 = pool_len;
  test_text_oom = 1;
  CHECK(intern(a + 1, 2, 13.0, 400, 0) == -1);
  test_text_oom = 0;
  CHECK(entries_n() == n0 && pool_len == pool0);
  int k1 = intern(a + 1, 2, 13.0, 400, 0);
  CHECK(k1 == n0 && intern(a, 1, 13.0, 400, 0) == k0 && intern(a + 1, 2, 13.0, 400, 0) == k1);
  // a piece shaped while intern has no room: not kept with a key of none, kept with real keys once memory is back
  {
    WinShapeFont *sf = win_shape_font_get(13.25, 400, 0);  // (a size not shaped before: its glyphs new)
    const WCHAR qz[] = {L'Q', L'Z'};
    DWRITE_CLUSTER_METRICS *cm = NULL;
    UINT32 cm_cap = 0;
    if (sf) {
      fill_to_key_page_end();
      test_text_oom = 1;
      CHECK(piece_cache_fill(sf, qz, 2, &cm, &cm_cap) == NULL);
      test_text_oom = 0;
      CHECK(piece_cache_find(sf, qz, 2) == NULL);
      const WinShapePiece *p = piece_cache_fill(sf, qz, 2, &cm, &cm_cap);
      CHECK(p != NULL && p->keys[0] >= 0 && p->keys[1] >= 0);
      CHECK(piece_cache_find(sf, qz, 2) == p);
    }
    free(cm);
  }
  // a key of none: no glyph, nothing read past the entries
  double g[7] = {1, 1, 1, 1, 1, 1, 1};
  mb_host_glyph(-1, g);
  CHECK(g[0] == 0 && g[2] == 0);

  // queue_push with no room: false, nothing held
  AheadQueue q = {};
  Ahead fake = {};
  test_text_oom = 1;
  CHECK(!queue_push(&q, &fake, 1));
  test_text_oom = 0;
  CHECK(q.n == 0 && q.at == NULL && fake.refs == 0);
  CHECK(queue_push(&q, &fake, 1));
  CHECK(q.n == 1 && fake.refs == 1);
  free(q.at);

  // ahead_enqueue_one with no room for its Ahead: not asked, the glyph's queued phases untouched
  if (k1 >= 0 && (k1 >= ahead_of_cap || !ahead_of[k1])) {
    uint8_t subs = entry_at(k1)->subs_queued;
    test_text_oom = 1;
    CHECK(!ahead_enqueue_one(k1, 1, 1));
    test_text_oom = 0;
    CHECK(entry_at(k1)->subs_queued == subs);
    CHECK(k1 >= ahead_of_cap || ahead_of[k1] == NULL);
  }

  // draw_cluster with no room for its pixels: the fine path refused, then the target's copy: an empty picture
  text_scale = 2.0;
  const WCHAR sM[] = {L'M', 0};
  IDWriteTextLayout *l = make_layout(sM, 1, 16.0, 400, 0);
  if (l && d2d && wic) {
    ClusterBounds cb = {};
    measure_bounds(l, 400, &cb);
    Target t = {};
    t.d2d = d2d;
    t.wic = wic;
    Drawn d = {};
    test_text_oom = 1;
    draw_cluster(l, &cb, 2.0, 0.0, 16.0, 400, &t, &d);
    test_text_oom = 0;
    CHECK(d.px == NULL && d.pw == 0 && d.ph == 0);
    draw_cluster(l, &cb, 2.0, 0.0, 16.0, 400, &t, &d);
    CHECK(d.px != NULL && d.pw > 0);
    free(d.px);
    target_release_test(&t);
  }
  printf("win_text: out-of-memory paths ok\n");
}


// 100% DPI (sc = 1.0) monochrome rendering: unified 4x unhinted grayscale (zero ClearType RGB chroma fringing),
// Medium (500) synthetic weight works at 100% DPI too, and full-box CJK glyphs at 14pt bold keep aligned vertical ink
// bounds without TrueType vertical-hinting bounce (while 125%+ <15px retains params_gray_small bit-exact).
static void test_100pct_unhinted_grayscale_and_baseline_alignment(void) {
  init();
  if (!dw || !d2d || !wic) return;
  Target t = {};
  t.d2d = d2d;
  t.wic = wic;

  // 1. Zero RGB chroma fringing across 12pt/14pt/15pt Regular & Bold CJK + Latin at 1.0x via draw_fine.
  const WCHAR sample_chars[] = {
      0x4F60, 0x773C, 0x5149, 0x5F88, 0x6BD2, 0x4ECE, 0x7B2C, 0x6027,
      0x539F, 0x7406, 0x770B, 0x8FD9, 0x786E, 0x5B9E, 0x662F, 0x574F,
      0x5473, 0x9053, L'A', L'g', L'M',
  };
  const double sizes[3] = {12.0, 14.0, 15.0};
  const int weights[2] = {400, 700};
  int min_top = 999, max_top = -999, min_bot = 999, max_bot = -999;
  int cjk_checked = 0;

  for (int si = 0; si < 3; si++) {
    for (int wi = 0; wi < 2; wi++) {
      for (size_t ci = 0; ci < sizeof sample_chars / sizeof sample_chars[0]; ci++) {
        WCHAR ch[2] = {sample_chars[ci], 0};
        IDWriteTextLayout *l = make_layout(ch, 1, sizes[si], weights[wi], 0);
        CHECK(l != NULL);
        if (!l) continue;
        ClusterBounds cb = {};
        measure_bounds(l, weights[wi], &cb);
        Drawn d = {};
        draw_cluster(l, &cb, 1.0, 0.0, sizes[si], weights[wi], &t, &d);
        CHECK(d.px != NULL && d.pw > 0 && d.ph > 0 && !d.color);
        CHECK(t.rt == NULL && t.bitmap == NULL);
        if (d.px) {
          int g_top = 999, g_bot = -999;
          int oy_px = (int)floor(d.oy + 0.5);
          for (int y = 0; y < d.ph; y++) {
            for (int x = 0; x < d.pw; x++) {
              const uint8_t *p = d.px + ((size_t)y * d.pw + x) * 4;
              // Pure grayscale mask (catches any regression back to RGB ClearType subpixel masks)
              CHECK(p[0] == p[1] && p[1] == p[2] && p[2] == p[3]);
              if (p[3] >= 64) {
                int rel_y = oy_px + y;
                if (rel_y < g_top) g_top = rel_y;
                if (rel_y > g_bot) g_bot = rel_y;
              }
            }
          }
          if (sizes[si] == 14.0 && weights[wi] == 700 && sample_chars[ci] >= 0x4E00 && g_top <= g_bot) {
            if (g_top < min_top) min_top = g_top;
            if (g_top > max_top) max_top = g_top;
            if (g_bot < min_bot) min_bot = g_bot;
            if (g_bot > max_bot) max_bot = g_bot;
            cjk_checked++;
          }
          free(d.px);
        }
        l->Release();
      }
    }
  }
  CHECK(cjk_checked == 18);
  CHECK(max_top - min_top <= 1);
  CHECK(max_bot - min_bot <= 1);

  // 2. Medium (500) synthetic weight dilation now runs at 100% DPI too (strictly more ink than Regular 400).
  const WCHAR sHan[] = {0x4E2D, 0};
  IDWriteTextLayout *l400 = make_layout(sHan, 1, 14.0, 400, 0);
  IDWriteTextLayout *l500 = make_layout(sHan, 1, 14.0, 500, 0);
  if (l400 && l500) {
    ClusterBounds cb4 = {}, cb5 = {};
    measure_bounds(l400, 400, &cb4);
    measure_bounds(l500, 500, &cb5);
    Drawn d4 = {}, d5 = {};
    draw_cluster(l400, &cb4, 1.0, 0.0, 14.0, 400, &t, &d4);
    draw_cluster(l500, &cb5, 1.0, 0.0, 14.0, 500, &t, &d5);
    long sum4 = 0, sum5 = 0;
    if (d4.px) {
      for (int i = 0; i < d4.pw * d4.ph; i++) sum4 += d4.px[i * 4 + 3];
    }
    if (d5.px) {
      for (int i = 0; i < d5.pw * d5.ph; i++) sum5 += d5.px[i * 4 + 3];
    }
    if (cb5.static_weight > 0 && cb5.static_weight <= 400) {
      CHECK(sum5 > sum4);
    }
    free(d4.px);
    free(d5.px);
  }
  if (l400) l400->Release();
  if (l500) l500->Release();
  target_release_test(&t);
  printf("win_text: 100pct unhinted grayscale & baseline alignment ok (cjk=%d top=%d..%d bot=%d..%d)\n",
         cjk_checked, min_top, max_top, min_bot, max_bot);
}

// Draws one glyph at `sc` (its size `size`) on a target of its own: its picture (malloc'd, NULL none) and whether the
// direct target (params_gray_small's) was made for it.
static uint8_t *tuning_draw(WCHAR c, double size, double sc, int *pw, int *ph, bool *made_rt) {
  WCHAR ch[2] = {c, 0};
  IDWriteTextLayout *l = make_layout(ch, 1, size, 400, 0);
  if (!l) return NULL;
  ClusterBounds cb = {};
  measure_bounds(l, 400, &cb);
  Target t = {};
  t.d2d = d2d;
  t.wic = wic;
  Drawn d = {};
  draw_cluster(l, &cb, sc, 0.0, size, 400, &t, &d);
  *pw = d.pw;
  *ph = d.ph;
  *made_rt = t.rt != NULL;
  target_release_test(&t);
  l->Release();
  return d.px;
}

// Windows text tuning: off by default (a small glyph at 125% on the hinted direct target, as before); each change moves
// the atlas generation on and tells the renderer once (the same value again: nothing), and the same glyph is drawn the
// new way at once. On, every scale (1.25x to 2x) and every size, small ones included, takes the 4x fine unhinted gray
// path: gray masks only, no direct target made, the ink of a size just under 15 px/em and just over it the same for its
// size (no step where the hinted small path begins), and full-box CJK glyphs at small sizes aligned without hinting's
// vertical bounce. Left off at the end.
static void test_win_text_tuning(void) {
  init();
  if (!dw || !d2d || !wic) return;
  CHECK(!text_tuned());
  int pw0 = 0, ph0 = 0, pw1 = 0, ph1 = 0;
  bool rt0 = false, rt1 = false;
  uint8_t *off_px = tuning_draw(0x4E2D, 10.0, 1.25, &pw0, &ph0, &rt0);
  CHECK(off_px != NULL && rt0);
  int gen0 = generation, calls0 = render_tuning_calls;
  mb_host_set_win_text_tuning(1);
  CHECK(text_tuned() && generation == gen0 + 1 && render_tuning_calls == calls0 + 1 && render_tuning_last == 1);
  mb_host_set_win_text_tuning(1);
  CHECK(generation == gen0 + 1 && render_tuning_calls == calls0 + 1);
  uint8_t *on_px = tuning_draw(0x4E2D, 10.0, 1.25, &pw1, &ph1, &rt1);
  CHECK(on_px != NULL && !rt1);
  CHECK(pw0 != pw1 || ph0 != ph1 || memcmp(off_px, on_px, (size_t)pw0 * ph0 * 4) != 0);
  free(off_px);
  free(on_px);
  Target t = {};
  t.d2d = d2d;
  t.wic = wic;
  const double scales[4] = {1.25, 1.5, 1.75, 2.0};
  const double sizes[5] = {9.0, 10.0, 11.0, 12.0, 13.0};
  const WCHAR chars[4] = {L'H', L'g', 0x4E2D, 0x6C38};
  int drawn = 0;
  for (int si = 0; si < 4; si++) {
    for (int zi = 0; zi < 5; zi++) {
      for (int ci = 0; ci < 4; ci++) {
        WCHAR ch[2] = {chars[ci], 0};
        IDWriteTextLayout *l = make_layout(ch, 1, sizes[zi], 400, 0);
        CHECK(l != NULL);
        if (!l) continue;
        ClusterBounds cb = {};
        measure_bounds(l, 400, &cb);
        Drawn d = {};
        draw_cluster(l, &cb, scales[si], 0.0, sizes[zi], 400, &t, &d);
        CHECK(d.px != NULL && !d.color);
        CHECK(t.rt == NULL && t.bitmap == NULL);
        if (d.px) {
          for (int i = 0; i < d.pw * d.ph; i++) {
            const uint8_t *p = d.px + (size_t)i * 4;
            CHECK(p[0] == p[1] && p[1] == p[2] && p[2] == p[3]);
          }
          drawn++;
        }
        free(d.px);
        l->Release();
      }
    }
  }
  CHECK(drawn == 4 * 5 * 4);

  // No step at the old 15 px/em line (1.25x: 11.9pt = 14.9 px, 12.1pt = 15.1 px): ink a pt^2 within 4%.
  const WCHAR line[] = {0x4E2D, 0x6587, 0x6392, 0x7248, L'H', L'a', L'm', L'b', L'u', L'r', L'g', 0};
  double per_pt2[2] = {0, 0};
  const double around[2] = {11.9, 12.1};
  for (int k = 0; k < 2; k++) {
    long ink = 0;
    for (int ci = 0; line[ci]; ci++) {
      WCHAR ch[2] = {line[ci], 0};
      IDWriteTextLayout *l = make_layout(ch, 1, around[k], 400, 0);
      if (!l) continue;
      ClusterBounds cb = {};
      measure_bounds(l, 400, &cb);
      Drawn d = {};
      draw_cluster(l, &cb, 1.25, 0.0, around[k], 400, &t, &d);
      if (d.px) {
        for (int i = 0; i < d.pw * d.ph; i++) ink += d.px[i * 4 + 3];
      }
      free(d.px);
      l->Release();
    }
    per_pt2[k] = ink / (around[k] * around[k]);
  }
  double step = per_pt2[1] / per_pt2[0];
  CHECK(step > 0.96 && step < 1.04);

  // Full-box CJK at 11pt Bold, 1.25x and 1.5x: ink tops and bottoms within a pixel of one another.
  const WCHAR han[] = {0x4F60, 0x773C, 0x5149, 0x5F88, 0x6BD2, 0x4ECE, 0x7B2C, 0x539F, 0x7406, 0x770B};
  const double small_scales[2] = {1.25, 1.5};
  int spread_ok = 0;
  for (int si = 0; si < 2; si++) {
    int min_top = 999, max_top = -999, min_bot = 999, max_bot = -999;
    for (size_t ci = 0; ci < sizeof han / sizeof han[0]; ci++) {
      WCHAR ch[2] = {han[ci], 0};
      IDWriteTextLayout *l = make_layout(ch, 1, 11.0, 700, 0);
      if (!l) continue;
      ClusterBounds cb = {};
      measure_bounds(l, 700, &cb);
      Drawn d = {};
      draw_cluster(l, &cb, small_scales[si], 0.0, 11.0, 700, &t, &d);
      if (d.px) {
        int oy_px = (int)floor(d.oy * small_scales[si] + 0.5);
        int top = 999, bot = -999;
        for (int y = 0; y < d.ph; y++) {
          for (int x = 0; x < d.pw; x++) {
            if (d.px[((size_t)y * d.pw + x) * 4 + 3] >= 64) {
              if (oy_px + y < top) top = oy_px + y;
              if (oy_px + y > bot) bot = oy_px + y;
            }
          }
        }
        if (top <= bot) {
          if (top < min_top) min_top = top;
          if (top > max_top) max_top = top;
          if (bot < min_bot) min_bot = bot;
          if (bot > max_bot) max_bot = bot;
        }
      }
      free(d.px);
      l->Release();
    }
    if (max_top - min_top <= 1 && max_bot - min_bot <= 1) spread_ok++;
  }
  CHECK(spread_ok == 2);
  target_release_test(&t);

  // Off again: the generation on once more, the renderer told, the small glyph on the hinted target again.
  int gen1 = generation;
  mb_host_set_win_text_tuning(0);
  CHECK(!text_tuned() && generation == gen1 + 1 && render_tuning_last == 0);
  uint8_t *back_px = tuning_draw(0x4E2D, 10.0, 1.25, &pw1, &ph1, &rt1);
  CHECK(back_px != NULL && rt1);
  free(back_px);
  printf("win_text: text tuning ok (on: drawn=%d, 14.9/15.1 px/em ink step=%.3f)\n", drawn, step);
}

// A halo's cover (A8) put in the RGBA atlas as a glyph's mask is (its cover in all four); none where it lies outside
// the atlas or its bytes are short.
static void test_atlas_put_a8(void) {
  uint32_t *mem = (uint32_t *)calloc(1, 8 + 24 + 1);
  mem[0] = 24;
  uint8_t *px = (uint8_t *)(mem + 2);
  for (int i = 0; i < 24; i++) px[i] = (uint8_t)(10 + i);
  up_n = 0;
  CHECK(mb_host_atlas_put(5, 7, 6, 4, px) == 1);
  CHECK(up_n == 1 && up_x == 5 && up_y == 7 && up_w == 6 && up_h == 4);
  int same = 1;
  for (int i = 0; i < 24; i++)
    for (int c = 0; c < 4; c++) same &= up_px[i * 4 + c] == px[i];
  CHECK(same);
  up_n = 0;
  CHECK(mb_host_atlas_put(4093, 0, 6, 4, px) == 0);
  CHECK(mb_host_atlas_put(0, 0, 6, 5, px) == 0);
  CHECK(up_n == 0);
  // (the atlas refusing it, no atlas or device: none said put, #990)
  up_refuse = 1;
  CHECK(mb_host_atlas_put(5, 7, 6, 4, px) == 0);
  up_refuse = 0;
  CHECK(up_n == 0);
  free(mem);
}

// A glyph the atlas refused (no atlas or device): the generation moves on, so every glyph is put again, and a frame is
// asked for: once however many in a frame, none more while each frame refuses, again after one with none refused; each
// window its own (mb_text_window). As apple_text.m and linux_text.c (#990).
static void put_glyph(int refuse, int x) {
  // (a glyph held as mb_host_glyph holds one, 2 × 2 RGBA)
  free(held_px);
  held_key = 7;
  held_w = held_h = 2;
  held_px = (uint8_t *)calloc(16, 1);
  up_refuse = refuse;
  mb_host_glyph_put(7, x, 0);
  up_refuse = 0;
  CHECK(held_px == NULL && held_key == -1);
}
static void test_glyph_put_refused(void) {
  mb_text_refusals one = {0, 0}, two = {0, 0};
  mb_text_window(&one);
  mb_text_set_scale(1.0);
  int gen = mb_atlas_gen_now();
  int asked = request_frame_n;
  put_glyph(0, 0);
  CHECK(mb_atlas_gen_now() == gen);
  CHECK(request_frame_n == asked);
  // refused: the generation moved on, one frame asked for however many are refused in the frame
  put_glyph(1, 20);
  CHECK(mb_atlas_gen_now() > gen);
  CHECK(request_frame_n == asked + 1);
  put_glyph(1, 40);
  CHECK(request_frame_n == asked + 1);
  // the frame drawn for them refused too: nothing more asked
  mb_text_set_scale(1.0);
  gen = mb_atlas_gen_now();
  put_glyph(1, 0);
  CHECK(mb_atlas_gen_now() > gen);
  CHECK(request_frame_n == asked + 1);
  // another window's first refusal is asked for, though this one's waits
  mb_text_window(&two);
  mb_text_set_scale(1.0);
  put_glyph(1, 0);
  CHECK(request_frame_n == asked + 2);
  // a frame of the first with none refused, then one refused: asked again
  mb_text_window(&one);
  mb_text_set_scale(1.0);
  put_glyph(0, 0);
  mb_text_set_scale(1.0);
  put_glyph(1, 0);
  CHECK(request_frame_n == asked + 3);
  mb_text_window(NULL);
  printf("win_text: glyph put refused ok\n");
}

// mb_host_font_cap_height: Segoe UI's own cap height (0.7 em), below its ascent, twice as high at twice the size.
static void test_cap_height(void) {
  double m[6];
  mb_host_font_metrics(16.0, 400, 0, m);
  double cap = mb_host_font_cap_height(16.0, 400, 0);
  CHECK(cap > 0.6 * 16.0 && cap < 0.8 * 16.0);
  CHECK(cap < m[0]);
  double cap32 = mb_host_font_cap_height(32.0, 400, 0);
  CHECK(fabs(cap32 - 2.0 * cap) < 0.01);
  double semi = mb_host_font_cap_height(11.0, 600, 0);
  CHECK(semi > 0.6 * 11.0 && semi < 0.8 * 11.0);
}

// mb_host_font_metrics_base: the face's own ascent, descent, line and sixth number as mb_host_font_metrics says them,
// to the bit, without the face Han is drawn in (Microsoft YaHei UI not opened): its ascent and descent -1.
static void test_metrics_base(void) {
  static const double sz[3] = {15.0, 17.0, 12.5};
  static const int wt[3] = {400, 600, 400}, st[3] = {0, 1, 2};
  for (int i = 0; i < 3; i++) {
    double b[6], m[6];
    mb_host_font_metrics_base(sz[i], wt[i], st[i], b);
    mb_host_font_metrics(sz[i], wt[i], st[i], m);
    CHECK(b[0] == m[0] && b[1] == m[1] && b[2] == m[2] && b[5] == m[5]);
    CHECK(b[3] == -1.0 && b[4] == -1.0);
    CHECK(m[3] > 0 && m[4] > 0);
  }
}

// ---- text shaped off the frames' thread (mb_host_shape_detached) ----

// A MoonBit string of `text` and a MoonBit array of `n` doubles (their lengths in the header Moonbit_array_length
// reads), let go of by mfree.
static moonbit_string_t mstr(const wchar_t *text) {
  int32_t len = (int32_t)wcslen(text);
  moonbit_string_t s = moonbit_make_string_raw(len);
  memcpy(s, text, sizeof(wchar_t) * (size_t)len);
  return s;
}
static double *marr(int32_t n) {
  uint32_t *p = (uint32_t *)calloc(1, 8 + sizeof(double) * (size_t)n);
  if (!p) abort();
  p[0] = (uint32_t)n;
  p[1] = 1;
  return (double *)(p + 2);
}
static void mfree(void *p) {
  if (p) free((uint32_t *)p - 2);
}

static double now_s(void) {
  LARGE_INTEGER f, t;
  QueryPerformanceFrequency(&f);
  QueryPerformanceCounter(&t);
  return (double)t.QuadPart / (double)f.QuadPart;
}

// `fn(arg)` on a thread of its own, waited for (its fiber-local tables let go of as it ends).
static void on_thread(LPTHREAD_START_ROUTINE fn, void *arg) {
  HANDLE h = CreateThread(NULL, 0, fn, arg, 0, NULL);
  CHECK(h != NULL);
  if (!h) return;
  WaitForSingleObject(h, INFINITE);
  CloseHandle(h);
}

// A family installed here for faces 1, 5 and 7, other than the words' own.
static const wchar_t *detached_family(void) {
  static const wchar_t *const fams[] = {L"Georgia", L"Times New Roman", L"Cambria", L"Calibri", L"Consolas"};
  init();
  for (int i = 0; i < (int)(sizeof fams / sizeof fams[0]); i++)
    if (system_family(fams[i])) return fams[i];
  return NULL;
}

// The words, sizes and styles held to the same shapes on and off the frames' thread: Latin kerned and with ligatures,
// Han, full-width marks two in a row (set solid), Han beside Latin, emoji (a skin tone, a flag, a joined one, a keycap),
// right to left and both ways, code, digits, fractions, marks over letters, line breaks, a tab and spaces alone; in the
// code face (2), the serif face (4), slanted (1), bold, no ligatures (8), the words' second face (16), tabular digits
// (32), narrow CJK marks (64), diagonal fractions (128), a face given (face 1) and a face tried (face 7).
struct detached_case {
  const wchar_t *s;
  double size;
  int weight, style;
};
#define DETACHED_MOST 256
#define DETACHED_UNITS 128
static int detached_cases(detached_case *out, int cap) {
  static const wchar_t *const named[] = {L"fail hover AVATAR To Wa",
                                         L"office fifty ffi fl",
                                         L"中文字体测试",
                                         L"「测试」，（中文）",
                                         L"“「中文」”，（测试）。、：；",
                                         L"你是Owner，好的",
                                         L"emoji 👍🏽 ok 🇯🇵 👩‍💻 1️⃣ ❤️‍🔥",
                                         L"שלום עולם مرحبا",
                                         L"abc שלום 123 def",
                                         L"let x = a->b; // ok != 3",
                                         L"$84,611.20+3.88%-#10217",
                                         L"1/2 3/4 7/8",
                                         L"Àe\x0301 n\x0303 c\x0327 Ａ全角",
                                         L"line\nbreak\there\r\n",
                                         L"   "};
  static const int styles[] = {0, 2, 4, 1, 8, 16, 32, 64, 128, 1 << 8, 7 << 8, 2 | 32, 1 | 8, (7 << 8) | 8};
  int n = 0;
  for (size_t w = 0; w < sizeof named / sizeof named[0]; w++) {
    for (size_t si = 0; si < sizeof styles / sizeof styles[0] && n < cap; si++) {
      detached_case c = {named[w], si % 2 ? 13.0 : 17.0, si % 5 == 3 ? 700 : 400, styles[si]};
      out[n++] = c;
    }
  }
  return n;
}

struct detached_run {
  const detached_case *cases;
  int n, rounds;
  int32_t gen;
  int32_t k[DETACHED_MOST];
  double out[DETACHED_MOST][4 * DETACHED_UNITS];
};

// (a thread of its own: each case shaped `rounds` times, the last kept)
static DWORD WINAPI detached_thread(LPVOID p) {
  detached_run *r = (detached_run *)p;
  for (int round = 0; round < r->rounds; round++) {
    for (int i = 0; i < r->n; i++) {
      moonbit_string_t s = mstr(r->cases[i].s);
      r->k[i] = mb_host_shape_detached(s, r->cases[i].size, r->cases[i].weight, r->cases[i].style, r->out[i],
                                       4 * DETACHED_UNITS, r->gen);
      mfree(s);
    }
  }
  return 0;
}

// Whether key `key` is of the text of `s` from `at`, `n` long, at this size, weight and style (the shared table's).
static bool key_of(int key, const WCHAR *s, int at, int n, double size, int weight, int style) {
  if (key < 0 || key >= entries_n()) return false;
  glyph_entry *e = entry_at(key);
  return e->len == n && e->size == size && e->weight == weight && e->style == style &&
         memcmp(entry_text(e), s + at, (size_t)n * sizeof(WCHAR)) == 0;
}

// Case `i` of `r` shaped here (mb_host_shape) and held to what the thread gave: every cluster, advance and key the
// same to the bit; each key of the cluster it is given for, drawn here (mb_host_glyph). Whether it was.
static bool detached_same_here(const detached_run *r, int i, double *here, int *drawn) {
  const detached_case *dc = &r->cases[i];
  moonbit_string_t s = mstr(dc->s);
  int32_t k = mb_host_shape(s, dc->size, dc->weight, dc->style, here);
  bool same = r->k[i] == k && k > 0 && memcmp(r->out[i], here, sizeof(double) * 4 * (size_t)k) == 0;
  if (!same) {
    printf("detached: \"%ls\" (size %g, weight %d, style %d): %d clusters off the frames' thread, %d on it\n", dc->s,
           dc->size, dc->weight, dc->style, r->k[i], k);
    for (int c = 0; c < k && c < r->k[i]; c++)
      if (memcmp(&r->out[i][c * 4], &here[c * 4], sizeof(double) * 4) != 0)
        printf("  cluster %d: (%g %g %.17g %g) off it, (%g %g %.17g %g) on it\n", c, r->out[i][c * 4],
               r->out[i][c * 4 + 1], r->out[i][c * 4 + 2], r->out[i][c * 4 + 3], here[c * 4], here[c * 4 + 1],
               here[c * 4 + 2], here[c * 4 + 3]);
    failed = 1;
  }
  for (int c = 0; same && c < k; c++) {
    int key = (int)here[c * 4 + 3];
    if (key < 0) continue;
    if (!key_of(key, (const WCHAR *)s, (int)here[c * 4], (int)here[c * 4 + 1], dc->size, dc->weight, dc->style)) {
      printf("detached: \"%ls\": key %d not of cluster %d\n", dc->s, key, c);
      failed = 1;
      same = false;
      break;
    }
    if ((c & 3) == 0) {
      double g[7];
      mb_host_glyph(key, g);
      CHECK(held_key == key || (g[2] == 0 && g[3] == 0));
      (*drawn)++;
    }
  }
  mfree(s);
  return same;
}

// A new process's first text shaped off the frames' thread: DirectWrite made there (init_once); the frames' thread,
// which has made nothing of its own (no Direct2D, WIC or target), draws the key it was given (mb_host_glyph): ink, not
// a crash. First of all the tests, so nothing was made before it.
static DWORD WINAPI first_shape_thread(LPVOID p) {
  int32_t *res = (int32_t *)p;
  moonbit_string_t s = mstr(L"A");
  double out[4 * 4];
  res[1] = mb_host_shape_detached(s, 24.0, 400, 0, out, 4 * 4, res[0]);
  res[2] = res[1] == 1 ? (int32_t)out[3] : -1;
  mfree(s);
  return 0;
}

static void test_detached_first(void) {
  CHECK(!dw_made() && !main_made && d2d == NULL && wic == NULL);
  int32_t res[3] = {mb_host_atlas_generation(), 0, -1};
  int live0 = shape_ctx_live.load();
  // (DirectWrite refused as the thread first asks: -1, nothing made or kept as made; refused again as this thread asks
  // for a font's metrics: its defaults, no crash; made at last by a thread off this one, which shapes)
  test_dwrite_fail = 2;
  on_thread(first_shape_thread, res);
  CHECK(res[1] == -1 && test_dwrite_fail == 1);
  CHECK(!dw_made() && dw == NULL && fallback == NULL && params == NULL);
  double m[6] = {-1, -1, -1, -1, -1, -1};
  mb_host_font_metrics(15.0, 400, 0, m);
  CHECK(test_dwrite_fail == 0 && !dw_made() && dw == NULL);
  CHECK(m[0] > 0 && m[1] > 0 && m[2] > 0 && m[3] > 0 && m[4] > 0);
  res[1] = 0;
  on_thread(first_shape_thread, res);
  CHECK(dw_made() && dw != NULL && fallback != NULL && params_gray != NULL);
  CHECK(shape_ctx_live.load() == live0);
  CHECK(res[1] == 1 && res[2] >= 0);
  double g[7] = {0};
  if (res[2] >= 0) mb_host_glyph(res[2], g);
  CHECK(g[2] > 0 && g[3] > 0 && held_key == res[2]);
  printf("detached_first: %s (key %d drawn %gx%g on the frames' thread)\n", failed ? "FAILED" : "ok", res[2], g[2],
         g[3]);
}

// Every case shaped on a thread of its own (mb_host_shape_detached) and here (mb_host_shape): off it first (its keys
// made and its marks' ink worked out there, found here; then each ink worked out again here) and here first (made
// here, found there), cold and warm (the frames' thread's quicker ways taken once its fonts are probed): every cluster,
// advance and key the same to the bit; the thread's tables let go of as it ends.
static void test_detached_parity(void) {
  int before = failed;
  failed = 0;
  CHECK(mb_host_shape_detached_able() == 1);
  const wchar_t *fam = detached_family();
  CHECK(fam != NULL);
  if (!fam) return;
  moonbit_string_t mf = mstr(fam);
  CHECK(mb_host_face_add_family(1, mf) && mb_host_face_add_family(7, mf));
  mfree(mf);
  mb_host_face_set_ligatures(7, 0);
  static detached_case cases[DETACHED_MOST];
  int n = detached_cases(cases, DETACHED_MOST);
  static detached_run run;
  double *here = marr(4 * DETACHED_UNITS);
  int same = 0, total = 0, drawn = 0;
  for (int order = 0; order < 2; order++) {
    keys_stale = 1;  // (a table of nothing: the keys made anew by whichever shapes first)
    mb_host_atlas_generation();
    run.cases = cases;
    run.n = n;
    run.rounds = 2;
    run.gen = mb_host_atlas_generation();
    int live0 = shape_ctx_live.load();
    if (order == 1)
      for (int i = 0; i < n; i++) {
        moonbit_string_t s = mstr(cases[i].s);
        mb_host_shape(s, cases[i].size, cases[i].weight, cases[i].style, here);
        mfree(s);
      }
    on_thread(detached_thread, &run);
    CHECK(shape_ctx_live.load() == live0);
    // (here three rounds and more: cold, then the fonts probed and their quicker ways taken)
    for (int round = 0; round < 3; round++)
      for (int i = 0; i < n; i++) {
        total++;
        same += detached_same_here(&run, i, here, &drawn) ? 1 : 0;
      }
    if (order == 0) {
      // (each mark's ink the frames' thread's own again, not the one the thread kept: the same figures)
      for (int i = 0, ne = entries_n(); i < ne; i++) InterlockedExchange(&entry_at(i)->ink_known, 0);
      for (int i = 0; i < n; i++) {
        total++;
        same += detached_same_here(&run, i, here, &drawn) ? 1 : 0;
      }
    }
  }
  CHECK(same == total);
  mfree(here);
  mb_host_face_set_ligatures(7, 1);
  mb_host_face_clear(7);
  mb_host_face_clear(1);
  mb_host_atlas_generation();
  printf("detached_parity: %s (%d of %d shapes the same to the bit on and off the frames' thread, %d keys drawn here)\n",
         failed ? "FAILED" : "ok", same, total, drawn);
  failed |= before;
}

// What is asked wrongly, or in what is gone: nothing made (no key), -1; no text, 0; `out` filled no further than it is.
static DWORD WINAPI detached_edges_thread(LPVOID p) {
  int32_t *res = (int32_t *)p;
  moonbit_string_t s = mstr(L"edge words 中文");
  double out[4 * 32];
  int32_t g = res[0];
  AcquireSRWLockShared(&key_lock);
  int n0 = entries_n();
  size_t pool0 = pool_len;
  ReleaseSRWLockShared(&key_lock);
  res[1] = mb_host_shape_detached(s, 15.5, 400, 0, out, 4 * 32, g + 1);
  AcquireSRWLockShared(&key_lock);
  res[2] = entries_n() == n0 && pool_len == pool0;
  ReleaseSRWLockShared(&key_lock);
  res[3] = mb_host_shape_detached(s, 15.5, 400, 0, out, 3, g);
  res[4] = mb_host_shape_detached(s, 15.5, 400, 0, NULL, 4 * 32, g);
  moonbit_string_t e = mstr(L"");
  res[5] = mb_host_shape_detached(e, 15.5, 400, 0, out, 4 * 32, g);
  res[8] = mb_host_shape_detached(NULL, 15.5, 400, 0, out, 4 * 32, g);
  // (nine doubles: two clusters, the ninth never written)
  for (int i = 0; i < 32 * 4; i++) out[i] = -7.0;
  res[6] = mb_host_shape_detached(s, 15.5, 400, 0, out, 9, g);
  res[7] = out[8] == -7.0 && out[9] == -7.0 && out[7] != -7.0;
  // (spaces alone: clusters with no key, as mb_host_shape gives them)
  moonbit_string_t sp = mstr(L"  ");
  res[9] = mb_host_shape_detached(sp, 15.5, 400, 0, out, 4 * 32, g);
  res[10] = res[9] == 2 && out[3] == -1 && out[7] == -1 && out[2] > 0;
  mfree(sp);
  mfree(e);
  mfree(s);
  return 0;
}

// (as mb_host_shape_detached shapes, on this thread under guard `g` in a thread's own tables `c`, in a format made
// under it beforehand `cf`)
static int32_t shape_guarded(ShapeCtx *c, const shape_guard *g, const CtxFormat *cf, moonbit_string_t text, double size,
                             int weight, int style, double *out, int32_t cap) {
  c->guard = g;
  c->aborted = 0;
  int32_t k = shape_detached_ctx(c, cf, (const WCHAR *)text, Moonbit_array_length(text), size, weight, style, out, cap);
  c->guard = NULL;
  return k;
}

// (ink_of_fn) a mark's ink not to be had, the pair left; given up; the ink of a closing mark's first half
static int ink_none(void *, int, WCHAR, double *, double *) { return 0; }
static int ink_give_up(void *, int, WCHAR, double *, double *) { return -1; }
static int ink_first_half(void *, int, WCHAR, double *ink_l, double *ink_r) {
  *ink_l = 1.0;
  *ink_r = 7.0;
  return 1;
}

static void test_detached_edges(void) {
  int before = failed;
  failed = 0;
  int32_t res[11] = {mb_host_atlas_generation()};
  on_thread(detached_edges_thread, res);
  CHECK(res[1] == -1);  // (a generation gone)
  CHECK(res[2]);        // (and no key made)
  CHECK(res[3] == -1);  // (out_cap 3)
  CHECK(res[4] == -1);  // (no out)
  CHECK(res[5] == 0 && res[8] == 0);  // (no text; NULL)
  CHECK(res[6] == 2 && res[7]);       // (out_cap 9: two clusters, nothing past them)
  CHECK(res[10]);                     // (spaces alone)
  // (no layout: no ink figures, none kept; a pair whose mark has none left as it is)
  {
    double il = -5, ir = -5;
    CHECK(!layout_ink(NULL, &il, &ir) && il == -5 && ir == -5);
    const WCHAR pair[] = {0x300D, 0xFF0C};
    double o[8] = {0, 1, 16.0, 0, 1, 1, 16.0, 0};
    CHECK(punct_solid_by(pair, 16.0, o, 2, ink_none, NULL) && o[2] == 16.0);
    CHECK(!punct_solid_by(pair, 16.0, o, 2, ink_give_up, NULL) && o[2] == 16.0);
    CHECK(punct_solid_by(pair, 16.0, o, 2, ink_first_half, NULL) && o[2] == 8.0);
  }

  // Each thing that moves the generation, the faces or the keys on while a shape is under way: what it shapes next
  // makes no key and answers -1; a format asked after it is not made.
  const wchar_t *fam = detached_family();
  moonbit_string_t mf = mstr(fam ? fam : L"Segoe UI");
  CHECK(mb_host_face_add_family(7, mf));
  ShapeCtx c = {};
  moonbit_string_t w = mstr(L"Quixotic zephyr 测试，（好）");
  double out[4 * 64];
  static const char *const what_names[] = {"a try face's ligatures", "the scale",       "the keys swept",
                                           "a face given",           "the atlas lost",  "a glyph refused",
                                           "text tuning"};
  for (int what = 0; what < 7; what++) {
    shape_guard g = {mb_host_atlas_generation(), face_epoch.load(), sweep_epoch.load()};
    const CtxFormat *cf = ctx_format(&c, &g, 15.0, 400, 7 << 8);
    int32_t k = cf ? shape_guarded(&c, &g, cf, w, 15.0, 400, 7 << 8, out, 64) : -9;
    if (!(k > 0 && !c.aborted)) printf("detached_edges (%s): under a guard that holds: %d\n", what_names[what], k);
    CHECK(k > 0 && !c.aborted);
    // (new words at a new size, its format made while the guard holds: every key made anew)
    double fresh = 21.5 + what;
    const CtxFormat *cf2 = ctx_format(&c, &g, fresh, 400, 7 << 8);
    CHECK(cf2 != NULL);
    switch (what) {
      case 0: mb_host_face_set_ligatures(7, 0); break;
      case 1: mb_text_set_scale(text_scale + 1.0); break;
      case 2:
        keys_stale = 1;
        keys_sweep();
        break;
      case 3: CHECK(mb_host_face_add_family(5, mf)); break;
      case 4: mb_atlas_lost(); break;
      case 5: put_refused(); break;
      default: mb_host_set_win_text_tuning(1); break;
    }
    int n0 = entries_n();
    k = cf2 ? shape_guarded(&c, &g, cf2, w, fresh, 400, 7 << 8, out, 64) : -9;
    if (!(k == -1 && c.aborted)) printf("detached_edges (%s): a guard no longer holding shaped %d\n", what_names[what], k);
    CHECK(k == -1 && c.aborted);
    CHECK(entries_n() == n0);
    CHECK(ctx_format(&c, &g, fresh + 0.25, 400, 7 << 8) == NULL);
    if (what == 0) mb_host_face_set_ligatures(7, 1);
    if (what == 1) mb_text_set_scale(text_scale - 1.0);
    if (what == 3) mb_host_face_clear(5);
    if (what == 5) {
      mb_text_set_scale(text_scale);
      mb_text_set_scale(text_scale);
    }
    if (what == 6) mb_host_set_win_text_tuning(0);
    ctx_formats_free(&c);
    local_clear(&c);
  }
  // (and a whole shape off the frames' thread asked after the faces moved on: -1, nothing made)
  {
    int32_t r[11] = {mb_host_atlas_generation()};
    mb_host_face_set_ligatures(1, 0);  // (a face not tried: the generation moves on too)
    r[0] = r[0] - 1;                   // (the thread asks in r[0] + 1: the generation before)
    on_thread(detached_edges_thread, r);
    CHECK(r[1] == -1 && r[2]);
    mb_host_face_set_ligatures(1, 1);
  }
  shape_ctx_free(&c);
  mfree(w);
  mfree(mf);
  mb_host_face_clear(7);
  mb_host_atlas_generation();
  printf("detached_edges: %s\n", failed ? "FAILED" : "ok");
  failed |= before;
}

// Out of memory off the frames' thread: no tables of its own made, -1; a key whose entries' page there is no memory
// for, -1 with nothing made; with memory again, shaped. (test_text_oom set while this thread alone runs.)
static DWORD WINAPI detached_oom_thread(LPVOID p) {
  int32_t *res = (int32_t *)p;
  double out[4 * 32];
  moonbit_string_t warm = mstr(L"warm");
  moonbit_string_t s = mstr(L"Oom Zq");
  if (res[1]) {
    // (no tables of its own: nothing made, -1)
    test_text_oom = 1;
    res[2] = mb_host_shape_detached(s, 13.75, 400, 0, out, 4 * 32, res[0]);
    res[3] = FlsGetValue(shape_ctx_slot) == NULL;
    test_text_oom = 0;
  } else {
    res[2] = mb_host_shape_detached(warm, 13.75, 400, 0, out, 4 * 32, res[0]);
    fill_to_key_page_end();
    int n0 = entries_n();
    size_t pool0 = pool_len;
    test_text_oom = 1;
    res[3] = mb_host_shape_detached(s, 13.75, 400, 0, out, 4 * 32, res[0]);
    test_text_oom = 0;
    res[4] = entries_n() == n0 && pool_len == pool0;
    res[5] = mb_host_shape_detached(s, 13.75, 400, 0, out, 4 * 32, res[0]);
  }
  mfree(warm);
  mfree(s);
  return 0;
}

static void test_detached_oom(void) {
  int before = failed;
  failed = 0;
  int live0 = shape_ctx_live.load();
  int32_t r0[6] = {mb_host_atlas_generation(), 1};
  on_thread(detached_oom_thread, r0);
  CHECK(r0[2] == -1 && r0[3]);
  CHECK(shape_ctx_live.load() == live0);
  int32_t r1[6] = {mb_host_atlas_generation(), 0};
  on_thread(detached_oom_thread, r1);
  CHECK(r1[2] == 4 && r1[3] == -1 && r1[4] && r1[5] == 6);
  CHECK(shape_ctx_live.load() == live0);
  printf("detached_oom: %s\n", failed ? "FAILED" : "ok");
  failed |= before;
}

// Keys found again on the frames' thread take no lock (main_ctx's own keys): words shaped once and then a hundred
// times more take key_lock not once; nor do 5 200 clusters (Han ideographs) keyed again, past what a thread off it
// keeps; a sweep empties them with the table. A thread off it keeps at most LOCAL_KEYS_MOST of its own, its keys those
// of the frames' thread.
#define MARKED_MOST 5200
struct marked_run {
  moonbit_string_t *marked;
  int n;
  int32_t gen;
  int32_t keys[2][MARKED_MOST];
  int most_kept, kept_end;
};

static DWORD WINAPI marked_thread(LPVOID p) {
  marked_run *r = (marked_run *)p;
  double out[4 * 4];
  for (int round = 0; round < 2; round++) {
    for (int i = 0; i < r->n; i++) {
      int32_t k = mb_host_shape_detached(r->marked[i], 15.0, 400, 0, out, 4 * 4, r->gen);
      r->keys[round][i] = k == 1 ? (int32_t)out[3] : -100 - k;
      ShapeCtx *c = shape_ctx_mine();
      if (c && c->n_lk > r->most_kept) r->most_kept = c->n_lk;
    }
  }
  ShapeCtx *c = shape_ctx_mine();
  r->kept_end = c ? c->n_lk : -1;
  return 0;
}

static void test_detached_local_keys(void) {
  int before = failed;
  failed = 0;
  mb_host_atlas_generation();
  static const wchar_t *const words[] = {L"ABC", L"😀", L"é", L"👩‍💻", L"“「中文」”，（测试）", L"fail hover"};
  const int nw = (int)(sizeof words / sizeof words[0]);
  moonbit_string_t ws[8];
  for (int i = 0; i < nw; i++) ws[i] = mstr(words[i]);
  double *out = marr(4 * 64);
  for (int i = 0; i < nw; i++) mb_host_shape(ws[i], 15, 400, 0, out);
  long takes = key_lock_main_takes;
  int n0 = entries_n();
  for (int round = 0; round < 100; round++)
    for (int i = 0; i < nw; i++) mb_host_shape(ws[i], 15, 400, 0, out);
  CHECK(key_lock_main_takes == takes);
  CHECK(entries_n() == n0);

  // (a working set past what a thread off the frames' one keeps: the frames' thread keeps all of it until the keys are
  // swept, no lock taken for any of it again; shaped, and keyed whole as a word is)
  static moonbit_string_t marked[MARKED_MOST];
  const int nm = MARKED_MOST;
  for (int i = 0; i < nm; i++) {
    marked[i] = moonbit_make_string_raw(1);
    ((uint16_t *)marked[i])[0] = (uint16_t)(0x4E00 + i);
  }
  CHECK(nm > LOCAL_KEYS_MOST + 1000);
  double *one = marr(4 * 4);
  int32_t *main_keys = (int32_t *)calloc((size_t)nm, sizeof(int32_t));
  for (int round = 0; round < 3; round++) {
    long t0 = key_lock_main_takes;
    int e0 = entries_n();
    for (int i = 0; i < nm; i++) {
      int32_t k = mb_host_shape(marked[i], 15, 400, 0, one);
      int32_t key = k == 1 ? (int32_t)one[3] : -100 - k;
      int32_t whole = mb_host_text_key(marked[i], 15, 400, 0);
      if (round == 0) main_keys[i] = key;
      else CHECK(key == main_keys[i]);
      CHECK(whole == key);
    }
    if (round > 0) {
      if (key_lock_main_takes != t0 || entries_n() != e0)
        printf("detached_local_keys: round %d of %d clusters: %ld locks, %d keys made\n", round, nm,
               key_lock_main_takes - t0, entries_n() - e0);
      CHECK(key_lock_main_takes == t0 && entries_n() == e0);
    }
  }
  // (a thread off it: its own kept no more than LOCAL_KEYS_MOST, let go of past it and made again; each key the frames'
  // thread's)
  static marked_run mr;
  memset(&mr, 0, sizeof mr);
  mr.marked = marked;
  mr.n = nm;
  mr.gen = mb_host_atlas_generation();
  int live0 = shape_ctx_live.load();
  on_thread(marked_thread, &mr);
  CHECK(shape_ctx_live.load() == live0);
  CHECK(mr.most_kept <= LOCAL_KEYS_MOST && mr.most_kept > LOCAL_KEYS_MOST / 2);
  CHECK(mr.kept_end < nm);
  int differ = 0;
  for (int round = 0; round < 2; round++)
    for (int i = 0; i < nm; i++) differ += mr.keys[round][i] != main_keys[i] ? 1 : 0;
  CHECK(differ == 0);

  // (a sweep empties them with the table: the words' keys made anew, the lock taken for them)
  keys_stale = 1;
  mb_host_atlas_generation();
  CHECK(main_ctx.n_lk == 0);
  takes = key_lock_main_takes;
  for (int i = 0; i < nw; i++) mb_host_shape(ws[i], 15, 400, 0, out);
  CHECK(key_lock_main_takes > takes);
  CHECK(main_ctx.n_lk > 0 && main_ctx.n_lk < 64);
  for (int i = 0; i < nm; i++) mfree(marked[i]);
  for (int i = 0; i < nw; i++) mfree(ws[i]);
  free(main_keys);
  mfree(one);
  mfree(out);
  mb_host_atlas_generation();
  printf("detached_local_keys: %s (0 locks in %d lookups of known words and in 2 rounds of %d ideographs; a thread off "
         "it kept at most %d)\n",
         failed ? "FAILED" : "ok", 100 * nw, nm, mr.most_kept);
  failed |= before;
}

// The pool of the keys' texts: past half of it (long words drawn whole) the keys are let go of as the next frame starts,
// though fewer than KEYS_MOST; a key that could not be made for want of room lets them go too, and is made again after;
// a text longer than a pool page is keyed on its own, found again, not kept a second time in the frames' thread's own
// keys, and let go of with the rest.
static void test_detached_pool_room(void) {
  int before = failed;
  failed = 0;
  mb_host_atlas_generation();
  keys_stale = 1;
  int g0 = mb_host_atlas_generation();
  // (a text past a page: 70 000 units)
  const int big_n = POOL_PAGE_SIZE + 4464;
  moonbit_string_t big = moonbit_make_string_raw(big_n);
  for (int i = 0; i < big_n; i++) ((uint16_t *)big)[i] = (uint16_t)(0x4E00 + i % 5000);
  size_t lk_pool0 = main_ctx.lk_pool_len;
  int32_t kb = mb_host_text_key(big, 15.0, 400, 0);
  CHECK(kb >= 0 && entry_at(kb)->big != NULL && entry_at(kb)->len == big_n);
  CHECK(mb_host_text_key(big, 15.0, 400, 0) == kb);
  CHECK(key_of(kb, (const WCHAR *)big, 0, big_n, 15.0, 400, 0));
  CHECK(main_ctx.lk_pool_len == lk_pool0);
  CHECK(mb_host_atlas_generation() == g0);
  // (long words to past half the pool: let go of as the next frame starts, at fewer than KEYS_MOST keys)
  const int word_n = POOL_PAGE_SIZE / 2;
  moonbit_string_t w = moonbit_make_string_raw(word_n);
  int made = 0;
  for (; pool_used.load() <= POOL_MOST && made < 1000; made++) {
    for (int i = 0; i < word_n; i++) ((uint16_t *)w)[i] = (uint16_t)(0x4E00 + (i + made * 7) % 20000);
    if (mb_host_text_key(w, 15.0, 400, 0) < 0) break;
  }
  CHECK(pool_used.load() > POOL_MOST && entries_n() < KEYS_MOST);
  int g1 = mb_host_atlas_generation();
  CHECK(g1 != g0 && entries_n() == 0 && pool_used.load() == 0 && main_ctx.n_lk == 0);
  // (no room at all: the key not made, the keys let go of as the next frame starts, then made)
  AcquireSRWLockExclusive(&key_lock);
  pool_len = (size_t)POOL_PAGES * POOL_PAGE_SIZE - 3;
  ReleaseSRWLockExclusive(&key_lock);
  moonbit_string_t s = mstr(L"room");
  CHECK(mb_host_text_key(s, 15.0, 400, 0) == -1);
  CHECK(keys_full.load() != 0);
  int g2 = mb_host_atlas_generation();
  CHECK(g2 != g1 && keys_full.load() == 0 && pool_len == 0);
  int32_t kr = mb_host_text_key(s, 15.0, 400, 0);
  CHECK(kr >= 0 && key_of(kr, (const WCHAR *)s, 0, 4, 15.0, 400, 0));
  double *out = marr(4 * 8);
  CHECK(mb_host_shape(s, 15.0, 400, 0, out) == 4);
  mfree(out);
  // (texts each longer than a page, kept on their own, counted with the pool: 128 of 70 000 units past half of it let
  // the keys go as the next frame starts, and none kept a second time in the frames' thread's own keys)
  int g3 = mb_host_atlas_generation();
  lk_pool0 = main_ctx.lk_pool_len;
  int n_lk0 = main_ctx.n_lk;
  int bigs = 0;
  for (; bigs < 128; bigs++) {
    for (int i = 0; i < big_n; i++) ((uint16_t *)big)[i] = (uint16_t)(0x4E00 + (i + bigs * 13) % 20000);
    if (mb_host_text_key(big, 15.0, 400, 0) < 0) break;
  }
  CHECK(bigs == 128 && pool_used.load() > POOL_MOST);
  CHECK(main_ctx.lk_pool_len == lk_pool0 && main_ctx.n_lk == n_lk0);
  int g4 = mb_host_atlas_generation();
  CHECK(g4 != g3 && entries_n() == 0 && pool_used.load() == 0 && big_used == 0);
  mfree(s);
  mfree(w);
  mfree(big);
  keys_stale = 1;
  mb_host_atlas_generation();
  printf("detached_pool_room: %s (%d long words to past half the pool, a text of %d units on its own, %d of them past "
         "it)\n",
         failed ? "FAILED" : "ok", made, big_n, bigs);
  failed |= before;
}

// Many threads shaping off the frames' one at once, each short-lived, while this thread shapes, draws, changes faces
// (ligatures of a given and a tried face, a face given and cleared), the scale and text tuning, loses the atlas, sweeps
// the keys and reads the generation: no crash or stall; every shape answered in a generation still current here has
// each of its keys of its own cluster (none torn or of a table let go), drawn here; the same words in the same
// generation and faces have the same keys on every thread; and every thread's tables let go of as it ends.
#define STRESS_THREADS 6
#define STRESS_SLOTS 4096
#define STRESS_ANS 64
static std::atomic<int32_t> stress_gen;
static std::atomic<int> stress_stop;
static std::atomic<long> stress_shaped, stress_refused, stress_mismatch, stress_threads_done;
static SRWLOCK stress_mu = SRWLOCK_INIT;
struct stress_slot {
  int used;
  int32_t gen;
  int face_epoch, kase, k;
  int32_t keys[DETACHED_UNITS];
};
static stress_slot stress_slots[STRESS_SLOTS];
struct stress_ans {
  int32_t gen;
  int kase, k;
  double out[4 * DETACHED_UNITS];
};
static stress_ans stress_answers[STRESS_ANS];
static int stress_n_ans;
static detached_case stress_cases[DETACHED_MOST + 16];
static int stress_n_cases;

static DWORD WINAPI stress_thread(LPVOID p) {
  unsigned seed = (unsigned)(uintptr_t)p * 2654435761u;
  double *out = (double *)malloc(sizeof(double) * 4 * DETACHED_UNITS);
  for (int it = 0; it < 40 && !stress_stop.load(); it++) {
    seed = seed * 1103515245u + 12345u;
    int kase = (int)((seed >> 8) % (unsigned)stress_n_cases);
    const detached_case *dc = &stress_cases[kase];
    moonbit_string_t s = mstr(dc->s);
    int32_t g = stress_gen.load();
    int fe0 = face_epoch.load();
    int32_t k = mb_host_shape_detached(s, dc->size, dc->weight, dc->style, out, 4 * DETACHED_UNITS, g);
    int fe1 = face_epoch.load();
    mfree(s);
    if (k < 0) {
      stress_refused++;
      continue;
    }
    stress_shaped++;
    AcquireSRWLockExclusive(&stress_mu);
    if (fe0 == fe1) {
      stress_slot *sl = &stress_slots[(((unsigned)g * 31u + (unsigned)fe0) * 131u + (unsigned)kase) % STRESS_SLOTS];
      if (sl->used && sl->gen == g && sl->face_epoch == fe0 && sl->kase == kase) {
        bool same = sl->k == k;
        for (int c = 0; same && c < k; c++) same = sl->keys[c] == (int32_t)out[c * 4 + 3];
        if (!same) stress_mismatch++;
      } else {
        sl->used = 1;
        sl->gen = g;
        sl->face_epoch = fe0;
        sl->kase = kase;
        sl->k = k;
        for (int c = 0; c < k; c++) sl->keys[c] = (int32_t)out[c * 4 + 3];
      }
    }
    if (stress_n_ans < STRESS_ANS) {
      stress_ans *a = &stress_answers[stress_n_ans++];
      a->gen = g;
      a->kase = kase;
      a->k = k;
      memcpy(a->out, out, sizeof(double) * 4 * (size_t)k);
    }
    ReleaseSRWLockExclusive(&stress_mu);
  }
  free(out);
  stress_threads_done++;
  return 0;
}

static void test_detached_stress_round(int round, double secs, const wchar_t *fam) {
  int before = failed;
  failed = 0;
  moonbit_string_t mf = mstr(fam);
  CHECK(mb_host_face_add_family(1, mf) && mb_host_face_add_family(7, mf));
  stress_n_cases = detached_cases(stress_cases, DETACHED_MOST);
  // (and the words in face 5, the one given and cleared while the threads shape)
  for (int i = 0; i < 12 && stress_n_cases < DETACHED_MOST + 16; i++) {
    detached_case c5 = {stress_cases[i * 14].s, 15.0, 400, 5 << 8};
    stress_cases[stress_n_cases++] = c5;
  }
  memset(stress_slots, 0, sizeof stress_slots);
  stress_n_ans = 0;
  stress_stop = 0;
  stress_shaped = 0;
  stress_refused = 0;
  stress_mismatch = 0;
  stress_threads_done = 0;
  stress_gen = mb_host_atlas_generation();
  int live0 = shape_ctx_live.load();
  double scale0 = text_scale;
  HANDLE th[STRESS_THREADS];
  int spawned = 0, checked = 0, drawn = 0, torn = 0, steps = 0;
  // (only threads made waited for: one not made counted as done, and said)
  DWORD n_th = 0;
  for (int i = 0; i < STRESS_THREADS; i++) {
    HANDLE h = CreateThread(NULL, 0, stress_thread, (LPVOID)(uintptr_t)(++spawned), 0, NULL);
    CHECK(h != NULL);
    if (h) th[n_th++] = h;
    else stress_threads_done++;
  }
  double *here = marr(4 * DETACHED_UNITS);
  static stress_ans got[STRESS_ANS];
  double until = now_s() + secs;
  for (int step = 0; now_s() < until; step++, steps++) {
    // (a frame: the scale said, the generation read, words shaped and drawn)
    mb_text_set_scale(text_scale);
    stress_gen = mb_host_atlas_generation();
    const detached_case *dc = &stress_cases[step % stress_n_cases];
    moonbit_string_t s = mstr(dc->s);
    int32_t k = mb_host_shape(s, dc->size, dc->weight, dc->style, here);
    for (int c = 0; c < k; c += 3) {
      int key = (int)here[c * 4 + 3];
      if (key < 0) continue;
      double g[7];
      mb_host_glyph(key | ((c & 3) << 26), g);
    }
    mfree(s);
    // (what the threads shaped, checked in the generation it is still)
    AcquireSRWLockExclusive(&stress_mu);
    int n_got = stress_n_ans;
    memcpy(got, stress_answers, sizeof(stress_ans) * (size_t)n_got);
    stress_n_ans = 0;
    ReleaseSRWLockExclusive(&stress_mu);
    for (int i = 0; i < n_got; i++) {
      if (got[i].gen != generation) continue;
      checked++;
      const detached_case *gc = &stress_cases[got[i].kase];
      for (int c = 0; c < got[i].k; c++) {
        int key = (int)got[i].out[c * 4 + 3];
        if (key < 0) continue;
        if (!key_of(key, gc->s, (int)got[i].out[c * 4], (int)got[i].out[c * 4 + 1], gc->size, gc->weight,
                    gc->style)) {
          torn++;
          continue;
        }
        if ((c & 7) == 0) {
          double g[7];
          mb_host_glyph(key, g);
          drawn++;
        }
      }
    }
    // (the faces, the scale, text tuning, the atlas and the keys changing under the threads)
    switch (step % 29) {
      case 3: mb_host_face_set_ligatures(7, step & 1); break;
      case 7: mb_text_set_scale(step & 1 ? scale0 * 2 : scale0); break;
      case 11: keys_stale = 1; break;
      case 13: mb_host_set_win_text_tuning(step & 1); break;
      case 17: mb_atlas_lost(); break;
      case 19: mb_host_face_set_ligatures(1, step & 1); break;
      case 23: mb_host_face_add_family(5, mf); break;
      case 27: mb_host_face_clear(5); break;
      default: break;
    }
    // (threads short-lived: once all have ended, as many again)
    if (stress_threads_done.load() >= STRESS_THREADS) {
      if (n_th) CHECK(WaitForMultipleObjects(n_th, th, TRUE, INFINITE) < WAIT_OBJECT_0 + n_th);
      for (DWORD i = 0; i < n_th; i++) CloseHandle(th[i]);
      n_th = 0;
      stress_threads_done = 0;
      for (int i = 0; i < STRESS_THREADS; i++) {
        HANDLE h = CreateThread(NULL, 0, stress_thread, (LPVOID)(uintptr_t)(++spawned), 0, NULL);
        CHECK(h != NULL);
        if (h) th[n_th++] = h;
        else stress_threads_done++;
      }
    }
  }
  stress_stop = 1;
  if (n_th) CHECK(WaitForMultipleObjects(n_th, th, TRUE, INFINITE) < WAIT_OBJECT_0 + n_th);
  for (DWORD i = 0; i < n_th; i++) CloseHandle(th[i]);
  CHECK(torn == 0);
  CHECK(stress_mismatch.load() == 0);
  CHECK(stress_shaped.load() > 0);
  CHECK(checked > 0);
  CHECK(shape_ctx_live.load() == live0);
  mfree(here);
  mb_text_set_scale(scale0);
  mb_host_set_win_text_tuning(0);
  mb_host_face_set_ligatures(7, 1);
  mb_host_face_set_ligatures(1, 1);
  mb_host_face_clear(5);
  mb_host_face_clear(7);
  mb_host_face_clear(1);
  mb_text_set_scale(text_scale);
  mb_text_set_scale(text_scale);
  mb_host_atlas_generation();
  mfree(mf);
  printf("detached_stress round %d: %s (%d threads, %d frames, %ld shaped, %ld refused as the faces or keys moved, %d "
         "checked, %d keys drawn, %d torn)\n",
         round, failed ? "FAILED" : "ok", spawned, steps, stress_shaped.load(), stress_refused.load(), checked, drawn,
         torn);
  failed |= before;
}

static void test_detached_stress(void) {
  const wchar_t *fam = detached_family();
  CHECK(fam != NULL);
  for (int i = 0; fam && i < 2; i++) test_detached_stress_round(i, 0.5, fam);
}


// Compare with the same layout drawn on a generously enlarged canvas. A clean
// gutter alone cannot catch clipping: trim can add it after ink was lost.
static void test_color_glyph_bounds(void) {
  const WCHAR *glyphs[] = {L"🔴", L"🟢", L"🔥", L"✅", L"👍"};
  const double scales[] = {1, 1.5, 2};
  Target target = {};
  target.d2d = d2d;
  target.wic = wic;
  for (const WCHAR *glyph : glyphs)
    for (int weight = 400; weight <= 700; weight += 300)
      for (int size = 13; size <= 16; size++)
        for (double sc : scales) {
          IDWriteTextLayout *layout = make_layout(glyph, (int)wcslen(glyph), size, weight, 0);
          CHECK(layout != NULL);
          if (!layout) continue;
          ClusterBounds box = {};
          CHECK(measure_bounds(layout, weight, &box) && box.color);
          ClusterBounds roomy = box;
          // 24 DIPs is an integral pixel displacement at every scale tested.
          roomy.x0 -= 24;
          roomy.y0 -= 24;
          roomy.x1 += 24;
          roomy.y1 += 24;
          Drawn d = {}, ref = {};
          CHECK(draw_cluster(layout, &box, sc, 0, size, weight, &target, &d));
          CHECK(draw_cluster(layout, &roomy, sc, 0, size, weight, &target, &ref));
          CHECK(d.px && d.color && ref.px && d.pw == ref.pw && d.ph == ref.ph);
          if (d.px && ref.px && d.pw == ref.pw && d.ph == ref.ph) {
            CHECK(fabs(d.ox - ref.ox) < 1e-6 && fabs(d.oy - ref.oy) < 1e-6);
            CHECK(memcmp(d.px, ref.px, (size_t)d.pw * d.ph * 4) == 0);
            for (int y = 0; y < d.ph; y++)
              for (int x = 0; x < d.pw; x++)
                if (!x || !y || x == d.pw - 1 || y == d.ph - 1)
                  CHECK(!d.px[((size_t)y * d.pw + x) * 4 + 3]);
            if (glyph == glyphs[0]) CHECK(abs(d.pw - d.ph) <= 1);
          }
          free(d.px);
          free(ref.px);
          layout->Release();
        }
  target_release_test(&target);
}

typedef struct {
  moonbit_string_t text;
  int32_t gen, count;
  double out[42];
} ink_case;

static DWORD WINAPI ink_thread(LPVOID arg) {
  ink_case *c = (ink_case *)arg;
  c->count = mb_host_glyph_ink_bbox_detached(c->text, 24, 400, 0, c->out, 42, c->gen);
  return 0;
}

static void glyph_ink_boxes(void) {
  ink_case c = {0};
  c.text = mstr(L"Ag 「」。");
  c.gen = mb_host_atlas_generation();
  double out[42];
  int n = mb_host_glyph_ink_bbox(c.text, 24, 400, 0, out, 42);
  CHECK(n == 6);
  if (n == 6) {
    CHECK(out[4] < 0 && out[13] > 0);
    CHECK(out[16] > 0 && out[17] == 0 && out[18] == 0 && out[19] == 0 && out[20] == 0);
    CHECK(out[24] > out[23] - out[26]);
    CHECK(out[30] - out[33] > out[31]);
    CHECK(out[40] > out[38] && out[41] > out[39]);
  }
  CHECK(mb_host_glyph_ink_bbox(c.text, 24, 400, 0, out, 7) == -1);
  CHECK(mb_host_glyph_ink_bbox_detached(NULL, 24, 400, 0, out, 7, c.gen+1) == -1);
  CHECK(mb_host_glyph_ink_bbox_detached(NULL, 24, 400, 0, out, 7, c.gen) == 0);
  n = mb_host_glyph_ink_bbox(c.text, 24, 400, 0, out, 42);
  HANDLE thread = CreateThread(NULL, 0, ink_thread, &c, 0, NULL);
  WaitForSingleObject(thread, INFINITE);
  CloseHandle(thread);
  CHECK(n == 6 && c.count == n && memcmp(c.out, out, sizeof out) == 0);
  mfree(c.text);
}

#include <d2d1_3.h>
static uint16_t be16(const uint8_t *p) { return (uint16_t)((p[0] << 8) | p[1]); }
static int16_t bes16(const uint8_t *p) { return (int16_t)be16(p); }
static uint32_t be24(const uint8_t *p) {
  return ((uint32_t)p[0] << 16) | ((uint32_t)p[1] << 8) | (uint32_t)p[2];
}
static uint32_t be32(const uint8_t *p) {
  return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}
static int32_t bes32(const uint8_t *p) { return (int32_t)be32(p); }
static double f2dot14(const uint8_t *p) { return (double)bes16(p) / 16384.0; }
static double fixed16(const uint8_t *p) { return (double)bes32(p) / 65536.0; }
static uint32_t tag4(const char s[4]) {
  return (uint32_t)(uint8_t)s[0] | ((uint32_t)(uint8_t)s[1] << 8) |
         ((uint32_t)(uint8_t)s[2] << 16) | ((uint32_t)(uint8_t)s[3] << 24);
}

static void print_file_ver(const WCHAR *path) {
  DWORD dummy = 0;
  typedef DWORD (WINAPI *GetSizeFn)(LPCWSTR, LPDWORD);
  typedef BOOL (WINAPI *GetInfoFn)(LPCWSTR, DWORD, DWORD, LPVOID);
  typedef BOOL (WINAPI *QueryFn)(LPCVOID, LPCWSTR, LPVOID *, PUINT);
  HMODULE ver = LoadLibraryW(L"version.dll");
  if (!ver) return;
  GetSizeFn gsz = (GetSizeFn)GetProcAddress(ver, "GetFileVersionInfoSizeW");
  GetInfoFn gin = (GetInfoFn)GetProcAddress(ver, "GetFileVersionInfoW");
  QueryFn qry = (QueryFn)GetProcAddress(ver, "VerQueryValueW");
  if (gsz && gin && qry) {
    DWORD sz = gsz(path, &dummy);
    if (sz) {
      void *buf = malloc(sz);
      if (buf && gin(path, 0, sz, buf)) {
        VS_FIXEDFILEINFO *ffi = NULL;
        UINT len = 0;
        if (qry(buf, L"\\", (LPVOID *)&ffi, &len) && ffi) {
          printf("VER %ls = %u.%u.%u.%u\n", path,
                 (unsigned)HIWORD(ffi->dwFileVersionMS), (unsigned)LOWORD(ffi->dwFileVersionMS),
                 (unsigned)HIWORD(ffi->dwFileVersionLS), (unsigned)LOWORD(ffi->dwFileVersionLS));
        }
      }
      free(buf);
    }
  }
  FreeLibrary(ver);
}

static void print_os_ver(void) {
  HMODULE nt = GetModuleHandleW(L"ntdll.dll");
  if (!nt) return;
  typedef LONG (WINAPI *RtlGetVerFn)(PRTL_OSVERSIONINFOW);
  RtlGetVerFn fn = (RtlGetVerFn)GetProcAddress(nt, "RtlGetVersion");
  if (!fn) return;
  RTL_OSVERSIONINFOW vi = {};
  vi.dwOSVersionInfoSize = sizeof(vi);
  if (fn(&vi) == 0) {
    printf("OS Windows %u.%u build %u\n", (unsigned)vi.dwMajorVersion, (unsigned)vi.dwMinorVersion, (unsigned)vi.dwBuildNumber);
  }
}

struct GlyfInfo {
  const uint8_t *head, *loca, *glyf;
  uint32_t loca_sz, glyf_sz;
  int16_t idx_to_loc;
};

static void print_glyf_bbox(const GlyfInfo *gi, uint16_t gid, const char *pfx) {
  if (!gi->head || !gi->loca || !gi->glyf) return;
  uint32_t off0 = 0, off1 = 0;
  if (gi->idx_to_loc == 0) {
    if ((uint32_t)(gid + 1) * 2 + 2 > gi->loca_sz) return;
    off0 = (uint32_t)be16(gi->loca + (size_t)gid * 2) * 2;
    off1 = (uint32_t)be16(gi->loca + (size_t)(gid + 1) * 2) * 2;
  } else {
    if ((uint32_t)(gid + 1) * 4 + 4 > gi->loca_sz) return;
    off0 = be32(gi->loca + (size_t)gid * 4);
    off1 = be32(gi->loca + (size_t)(gid + 1) * 4);
  }
  if (off0 == off1 || off0 + 10 > gi->glyf_sz) {
    printf("%sglyf[%u] EMPTY\n", pfx, (unsigned)gid);
    return;
  }
  const uint8_t *gp = gi->glyf + off0;
  printf("%sglyf[%u] nc=%d bbox=(%d,%d)-(%d,%d) wh=%dx%d\n", pfx, (unsigned)gid,
         (int)bes16(gp), (int)bes16(gp + 2), (int)bes16(gp + 4),
         (int)bes16(gp + 6), (int)bes16(gp + 8),
         (int)(bes16(gp + 6) - bes16(gp + 2)), (int)(bes16(gp + 8) - bes16(gp + 4)));
}

static void dump_color_line(const uint8_t *colr, uint32_t csz, uint32_t off, const char *pad) {
  if (off + 4 > csz) return;
  uint8_t extend = colr[off];
  uint16_t nstops = be16(colr + off + 1);
  printf("%s  ColorLine extend=%u stops=%u:", pad, (unsigned)extend, (unsigned)nstops);
  for (uint16_t i = 0; i < nstops && i < 6; i++) {
    uint32_t so = off + 3 + (uint32_t)i * 6;
    if (so + 6 > csz) break;
    printf(" [%.3f pal=%u a=%.2f]", f2dot14(colr + so), (unsigned)be16(colr + so + 2), f2dot14(colr + so + 4));
  }
  printf("\n");
}

static void dump_paint(const uint8_t *colr, uint32_t csz, uint32_t layer_list_off,
                       const GlyfInfo *gi, uint32_t off, int depth) {
  if (depth > 10 || off >= csz) return;
  char pad[32];
  int pn = depth * 2; if (pn > 24) pn = 24;
  memset(pad, ' ', (size_t)pn); pad[pn] = 0;
  uint8_t fmt = colr[off];
  if (fmt == 1 && off + 6 <= csz) {
    uint8_t n = colr[off + 1];
    uint32_t first = be32(colr + off + 2);
    printf("%sPaintColrLayers n=%u first=%u\n", pad, (unsigned)n, (unsigned)first);
    if (layer_list_off && layer_list_off + 4 <= csz) {
      uint32_t ln = be32(colr + layer_list_off);
      for (uint8_t i = 0; i < n && first + i < ln; i++) {
        uint32_t rec = layer_list_off + 4 + (first + i) * 4;
        if (rec + 4 > csz) break;
        dump_paint(colr, csz, layer_list_off, gi, layer_list_off + be32(colr + rec), depth + 1);
      }
    }
  } else if (fmt == 2 && off + 5 <= csz) {
    printf("%sPaintSolid pal=%u alpha=%.3f\n", pad, (unsigned)be16(colr + off + 1), f2dot14(colr + off + 3));
  } else if (fmt == 4 && off + 16 <= csz) {
    uint32_t cl = off + be24(colr + off + 1);
    printf("%sPaintLinearGradient p0=(%d,%d) p1=(%d,%d) p2=(%d,%d)\n", pad,
           (int)bes16(colr + off + 4), (int)bes16(colr + off + 6),
           (int)bes16(colr + off + 8), (int)bes16(colr + off + 10),
           (int)bes16(colr + off + 12), (int)bes16(colr + off + 14));
    dump_color_line(colr, csz, cl, pad);
  } else if (fmt == 6 && off + 16 <= csz) {
    uint32_t cl = off + be24(colr + off + 1);
    printf("%sPaintRadialGradient c0=(%d,%d) r0=%u c1=(%d,%d) r1=%u\n", pad,
           (int)bes16(colr + off + 4), (int)bes16(colr + off + 6), (unsigned)be16(colr + off + 8),
           (int)bes16(colr + off + 10), (int)bes16(colr + off + 12), (unsigned)be16(colr + off + 14));
    dump_color_line(colr, csz, cl, pad);
  } else if (fmt == 10 && off + 6 <= csz) {
    uint32_t child = off + be24(colr + off + 1);
    uint16_t gid = be16(colr + off + 4);
    printf("%sPaintGlyph gid=%u\n", pad, (unsigned)gid);
    char pad2[40]; snprintf(pad2, sizeof(pad2), "%s  ", pad);
    print_glyf_bbox(gi, gid, pad2);
    dump_paint(colr, csz, layer_list_off, gi, child, depth + 1);
  } else if (fmt == 11 && off + 3 <= csz) {
    printf("%sPaintColrGlyph gid=%u\n", pad, (unsigned)be16(colr + off + 1));
  } else if (fmt == 12 && off + 7 <= csz) {
    uint32_t child = off + be24(colr + off + 1);
    uint32_t moff = off + be24(colr + off + 4);
    if (moff + 24 <= csz) {
      printf("%sPaintTransform [%.4f %.4f %.4f %.4f %.2f %.2f]\n", pad,
             fixed16(colr + moff), fixed16(colr + moff + 4),
             fixed16(colr + moff + 8), fixed16(colr + moff + 12),
             fixed16(colr + moff + 16), fixed16(colr + moff + 20));
    } else {
      printf("%sPaintTransform (short)\n", pad);
    }
    dump_paint(colr, csz, layer_list_off, gi, child, depth + 1);
  } else if (fmt == 14 && off + 8 <= csz) {
    uint32_t child = off + be24(colr + off + 1);
    printf("%sPaintTranslate dx=%d dy=%d\n", pad, (int)bes16(colr + off + 4), (int)bes16(colr + off + 6));
    dump_paint(colr, csz, layer_list_off, gi, child, depth + 1);
  } else if (fmt == 16 && off + 8 <= csz) {
    uint32_t child = off + be24(colr + off + 1);
    printf("%sPaintScale sx=%.4f sy=%.4f\n", pad, f2dot14(colr + off + 4), f2dot14(colr + off + 6));
    dump_paint(colr, csz, layer_list_off, gi, child, depth + 1);
  } else if (fmt == 18 && off + 12 <= csz) {
    uint32_t child = off + be24(colr + off + 1);
    printf("%sPaintScaleAroundCenter sx=%.4f sy=%.4f c=(%d,%d)\n", pad,
           f2dot14(colr + off + 4), f2dot14(colr + off + 6),
           (int)bes16(colr + off + 8), (int)bes16(colr + off + 10));
    dump_paint(colr, csz, layer_list_off, gi, child, depth + 1);
  } else if (fmt == 32 && off + 8 <= csz) {
    uint32_t src_off = off + be24(colr + off + 1);
    uint8_t mode = colr[off + 4];
    uint32_t backdrop_off = off + be24(colr + off + 5);
    printf("%sPaintComposite mode=%u\n", pad, (unsigned)mode);
    printf("%s  SRC:\n", pad);
    dump_paint(colr, csz, layer_list_off, gi, src_off, depth + 2);
    printf("%s  BACKDROP:\n", pad);
    dump_paint(colr, csz, layer_list_off, gi, backdrop_off, depth + 2);
  } else {
    printf("%sPaint fmt=%u off=%u\n", pad, (unsigned)fmt, (unsigned)off);
  }
}

struct EdgeInfo { int nz, hi, mx; };
static EdgeInfo get_edge_info(const uint8_t *rgba, int w, bool horiz, int pos, int a0, int a1) {
  EdgeInfo ei = {0, 0, 0};
  for (int i = a0; i <= a1; i++) {
    int a = horiz ? rgba[((size_t)pos * w + i) * 4 + 3] : rgba[((size_t)i * w + pos) * 4 + 3];
    if (a > 0) ei.nz++;
    if (a >= 200) ei.hi++;
    if (a > ei.mx) ei.mx = a;
  }
  return ei;
}

static void dump_stats(const char *label, const uint8_t *rgba, int w, int h, bool map, bool rgb) {
  int x0 = w, y0 = h, x1 = -1, y1 = -1;
  for (int y = 0; y < h; y++) {
    for (int x = 0; x < w; x++) {
      const uint8_t *p = rgba + ((size_t)y * w + x) * 4;
      if (p[3]) {
        if (x < x0) x0 = x;
        if (x > x1) x1 = x;
        if (y < y0) y0 = y;
        if (y > y1) y1 = y;
      }
    }
  }
  if (x1 < 0) {
    printf("  [%s] %dx%d EMPTY\n", label, w, h);
    return;
  }
  EdgeInfo te = get_edge_info(rgba, w, true, y0, x0, x1);
  EdgeInfo be = get_edge_info(rgba, w, true, y1, x0, x1);
  EdgeInfo le = get_edge_info(rgba, w, false, x0, y0, y1);
  EdgeInfo re = get_edge_info(rgba, w, false, x1, y0, y1);
  printf("  [%s] %dx%d ink=(%d..%d,%d..%d) %dx%d T=%d/%d(%d) B=%d/%d(%d) L=%d/%d(%d) R=%d/%d(%d)\n",
         label, w, h, x0, x1, y0, y1, x1 - x0 + 1, y1 - y0 + 1,
         te.nz, te.hi, te.mx, be.nz, be.hi, be.mx, le.nz, le.hi, le.mx, re.nz, re.hi, re.mx);
  if (rgb) {
    int cy = (y0 + y1) / 2;
    printf("    ROW cy=%d:", cy - y0);
    for (int x = x0; x <= x1; x++) {
      const uint8_t *p = rgba + ((size_t)cy * w + x) * 4;
      printf(" %u,%u,%u", p[0], p[1], p[3]);
    }
    printf("\n");
  }
  if (map) {
    for (int y = y0; y <= y1; y++) {
      printf("    %02d:", y);
      for (int x = x0; x <= x1; x++) {
        int a = rgba[((size_t)y * w + x) * 4 + 3];
        putchar(a == 0 ? '.' : a < 48 ? ':' : a < 112 ? '-' : a < 176 ? '+' : '#');
      }
      putchar('\n');
    }
  }
}

static void probe_emoji_clip3(void) {
  printf("=== EMOJI PROBE 3 START ===\n");
  init();
  print_os_ver();
  print_file_ver(L"C:\\Windows\\System32\\d2d1.dll");
  print_file_ver(L"C:\\Windows\\System32\\dwrite.dll");
  print_file_ver(L"C:\\Windows\\Fonts\\seguiemj.ttf");

  // 1. Grab font face & run for U+1F534
  IDWriteTextLayout *l0 = make_layout(L"\U0001F534", 2, 14, 400, 0);
  struct Grab : IDWriteTextRenderer {
    IDWriteFontFace *face = NULL;
    UINT16 gid = 0; float em = 0, adv = 0, bx = 0, by = 0;
    DWRITE_GLYPH_OFFSET off = {};
    DWRITE_MEASURING_MODE mode = DWRITE_MEASURING_MODE_NATURAL;
    STDMETHOD(QueryInterface)(REFIID iid, void **o) override {
      if (iid == __uuidof(IUnknown) || iid == __uuidof(IDWritePixelSnapping) || iid == __uuidof(IDWriteTextRenderer)) { *o = this; return S_OK; }
      *o = NULL; return E_NOINTERFACE;
    }
    STDMETHOD_(ULONG, AddRef)() override { return 1; }
    STDMETHOD_(ULONG, Release)() override { return 1; }
    STDMETHOD(IsPixelSnappingDisabled)(void *, BOOL *d) override { *d = TRUE; return S_OK; }
    STDMETHOD(GetCurrentTransform)(void *, DWRITE_MATRIX *m) override { *m = {1,0,0,1,0,0}; return S_OK; }
    STDMETHOD(GetPixelsPerDip)(void *, FLOAT *p) override { *p = 1; return S_OK; }
    STDMETHOD(DrawGlyphRun)(void *, FLOAT x, FLOAT y, DWRITE_MEASURING_MODE m, DWRITE_GLYPH_RUN const *run, DWRITE_GLYPH_RUN_DESCRIPTION const *, IUnknown *) override {
      if (!face && run->fontFace && run->glyphCount > 0) {
        face = run->fontFace; face->AddRef(); gid = run->glyphIndices[0]; em = run->fontEmSize;
        adv = run->glyphAdvances ? run->glyphAdvances[0] : 0; if (run->glyphOffsets) off = run->glyphOffsets[0];
        bx = x; by = y; mode = m;
      }
      return S_OK;
    }
    STDMETHOD(DrawUnderline)(void *, FLOAT, FLOAT, DWRITE_UNDERLINE const *, IUnknown *) override { return S_OK; }
    STDMETHOD(DrawStrikethrough)(void *, FLOAT, FLOAT, DWRITE_STRIKETHROUGH const *, IUnknown *) override { return S_OK; }
    STDMETHOD(DrawInlineObject)(void *, FLOAT, FLOAT, IDWriteInlineObject *, BOOL, BOOL, IUnknown *) override { return S_OK; }
  } g;
  if (l0) {
    DWRITE_TEXT_METRICS tm = {}; l0->GetMetrics(&tm);
    l0->SetMaxWidth(tm.widthIncludingTrailingWhitespace);
    l0->SetMaxHeight(tm.height);
    DWRITE_OVERHANG_METRICS om = {}; l0->GetOverhangMetrics(&om);
    printf("L14 tm=(%.3f,%.3f) overhang=(l=%.3f,t=%.3f,r=%.3f,b=%.3f)\n",
           tm.widthIncludingTrailingWhitespace, tm.height, om.left, om.top, om.right, om.bottom);
    l0->Draw(NULL, &g, 0, 0);
  }
  if (g.face) {
    // Dump COLRv1 paint tree & glyf bboxes
    const void *cp = NULL, *hp = NULL, *lp = NULL, *gp = NULL;
    UINT32 csz = 0, hsz = 0, lsz = 0, gsz = 0;
    void *cctx = NULL, *hctx = NULL, *lctx = NULL, *gctx = NULL;
    BOOL ce = FALSE, he = FALSE, le = FALSE, ge = FALSE;
    g.face->TryGetFontTable(tag4("COLR"), &cp, &csz, &cctx, &ce);
    g.face->TryGetFontTable(tag4("head"), &hp, &hsz, &hctx, &he);
    g.face->TryGetFontTable(tag4("loca"), &lp, &lsz, &lctx, &le);
    g.face->TryGetFontTable(tag4("glyf"), &gp, &gsz, &gctx, &ge);
    GlyfInfo gi = {(const uint8_t *)hp, (const uint8_t *)lp, (const uint8_t *)gp, lsz, gsz, 0};
    if (hp && hsz >= 52) gi.idx_to_loc = bes16((const uint8_t *)hp + 50);
    if (hp && hsz >= 52) {
      printf("HEAD upem=%u fontRev=0x%08x idxToLoc=%d bbox=(%d,%d)-(%d,%d)\n",
             (unsigned)be16((const uint8_t *)hp + 18), (unsigned)be32((const uint8_t *)hp + 4),
             (int)gi.idx_to_loc,
             (int)bes16((const uint8_t *)hp + 36), (int)bes16((const uint8_t *)hp + 38),
             (int)bes16((const uint8_t *)hp + 40), (int)bes16((const uint8_t *)hp + 42));
    }
    print_glyf_bbox(&gi, g.gid, "BASE ");
    if (cp && csz >= 34) {
      const uint8_t *colr = (const uint8_t *)cp;
      uint16_t ver = be16(colr);
      printf("COLR ver=%u sz=%u\n", (unsigned)ver, (unsigned)csz);
      if (ver >= 1) {
        uint32_t base_list_off = be32(colr + 14);
        uint32_t layer_list_off = be32(colr + 18);
        uint32_t clip_list_off = be32(colr + 22);
        printf("COLRv1 baseList=%u layerList=%u clipList=%u\n",
               (unsigned)base_list_off, (unsigned)layer_list_off, (unsigned)clip_list_off);
        if (base_list_off + 4 <= csz) {
          uint32_t nbase = be32(colr + base_list_off);
          for (uint32_t i = 0; i < nbase; i++) {
            uint32_t rec = base_list_off + 4 + i * 6;
            if (rec + 6 > csz) break;
            if (be16(colr + rec) == g.gid) {
              uint32_t poff = base_list_off + be32(colr + rec + 2);
              printf("COLRv1 paint for gid=%u (off=%u):\n", (unsigned)g.gid, (unsigned)poff);
              dump_paint(colr, csz, layer_list_off, &gi, poff, 1);
              break;
            }
          }
        }
      }
      // Also check COLRv0 layer glyph bbox
      uint16_t nbase0 = be16(colr + 2);
      uint32_t b0_off = be32(colr + 4);
      uint32_t l0_off = be32(colr + 8);
      for (uint16_t i = 0; i < nbase0; i++) {
        uint32_t rec = b0_off + (uint32_t)i * 6;
        if (rec + 6 > csz) break;
        if (be16(colr + rec) == g.gid) {
          uint16_t fl = be16(colr + rec + 2), nl = be16(colr + rec + 4);
          for (uint16_t k = 0; k < nl; k++) {
            uint32_t lrec = l0_off + (uint32_t)(fl + k) * 4;
            if (lrec + 4 <= csz) {
              uint16_t lg = be16(colr + lrec);
              printf("COLRv0 layer %u: gid=%u pal=%u\n", (unsigned)k, (unsigned)lg, (unsigned)be16(colr + lrec + 2));
              print_glyf_bbox(&gi, lg, "  V0 ");
            }
          }
          break;
        }
      }
    }
    if (ce) g.face->ReleaseFontTable(cctx);
    if (he) g.face->ReleaseFontTable(hctx);
    if (le) g.face->ReleaseFontTable(lctx);
    if (ge) g.face->ReleaseFontTable(gctx);

    // 2. Test Factory4 TranslateColorGlyphRun with various flags
    IDWriteFactory4 *dw4 = NULL;
    if (SUCCEEDED(dw->QueryInterface(__uuidof(IDWriteFactory4), (void **)&dw4))) {
      UINT32 flags_list[] = {0xFF, 0x7F, 0x80, 0x04};
      DWRITE_GLYPH_RUN gr = {};
      gr.fontFace = g.face;
      gr.fontEmSize = g.em;
      gr.glyphCount = 1;
      UINT16 gids[1] = {g.gid};
      FLOAT advs[1] = {g.adv};
      DWRITE_GLYPH_OFFSET offs[1] = {g.off};
      gr.glyphIndices = gids;
      gr.glyphAdvances = advs;
      gr.glyphOffsets = offs;
      for (size_t fi = 0; fi < sizeof(flags_list) / sizeof(flags_list[0]); fi++) {
        IDWriteColorGlyphRunEnumerator1 *en = NULL;
        HRESULT hr = dw4->TranslateColorGlyphRun(D2D1::Point2F(0, 0), &gr, NULL,
                                                 (DWRITE_GLYPH_IMAGE_FORMATS)flags_list[fi],
                                                 g.mode, NULL, 0, &en);
        printf("Factory4(0x%02X) hr=0x%08x\n", (unsigned)flags_list[fi], (unsigned)hr);
        if (SUCCEEDED(hr) && en) {
          BOOL has = FALSE; int idx = 0;
          while (SUCCEEDED(en->MoveNext(&has)) && has && idx < 10) {
            DWRITE_COLOR_GLYPH_RUN1 const *crun = NULL;
            if (SUCCEEDED(en->GetCurrentRun(&crun)) && crun) {
              printf("  run[%d] fmt=0x%X orig=(%.3f,%.3f) em=%.3f gid=%u\n", idx,
                     (unsigned)crun->glyphImageFormat, crun->baselineOriginX, crun->baselineOriginY,
                     crun->glyphRun.fontEmSize,
                     crun->glyphRun.glyphCount ? (unsigned)crun->glyphRun.glyphIndices[0] : 0);
            }
            idx++;
          }
          en->Release();
        }
      }
      dw4->Release();
    }
    g.face->Release();
  }

  // 3. Test sizes 14.0, 14.5, 15.0, 15.5 at 1.5x with ASCII + RGB + overhang
  Target t = {};
  if (SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, NULL, CLSCTX_INPROC_SERVER, IID_IWICImagingFactory, (void **)&t.wic)))
    D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, &t.d2d);
  target_ensure(&t, 1.5);
  double sizes[] = {14.0, 14.5, 15.0, 15.5};
  for (size_t si = 0; si < sizeof(sizes) / sizeof(sizes[0]); si++) {
    double sz = sizes[si];
    IDWriteTextLayout *l = make_layout(L"\U0001F534", 2, sz, 400, 0);
    if (!l) continue;
    DWRITE_TEXT_METRICS tm = {}; l->GetMetrics(&tm);
    l->SetMaxWidth(tm.widthIncludingTrailingWhitespace);
    l->SetMaxHeight(tm.height);
    DWRITE_OVERHANG_METRICS om = {}; l->GetOverhangMetrics(&om);
    ClusterBounds cb = {}; measure_bounds(l, 400, &cb);
    printf("SZ=%.1f@1.5 tm=(%.3f,%.3f) om=(%.3f,%.3f,%.3f,%.3f) cb=(%.3f,%.3f)-(%.3f,%.3f) base=%.3f\n",
           sz, tm.widthIncludingTrailingWhitespace, tm.height, om.left, om.top, om.right, om.bottom,
           cb.x0, cb.y0, cb.x1, cb.y1, cb.base);
    Drawn d = {}; draw_cluster(l, &cb, 1.5, 0, sz, 400, &t, &d);
    char lbl[32]; snprintf(lbl, sizeof(lbl), "WIN-%.1f@1.5", sz);
    if (d.px) { dump_stats(lbl, d.px, d.pw, d.ph, sz == 14.0 || sz == 15.0, sz == 14.0 || sz == 15.0); free(d.px); }
    l->Release();
  }

  // 4. Test DrawTextLayout option flags on 128x128 bitmap (no clip)
  if (l0 && t.rt) {
    struct OptCase { const char *name; D2D1_DRAW_TEXT_OPTIONS opts; } cases[] = {
      {"OPT-SNAP", D2D1_DRAW_TEXT_OPTIONS_ENABLE_COLOR_FONT},
      {"OPT-NOSNAP", D2D1_DRAW_TEXT_OPTIONS_ENABLE_COLOR_FONT | D2D1_DRAW_TEXT_OPTIONS_NO_SNAP},
      {"OPT-NOBMSNAP", D2D1_DRAW_TEXT_OPTIONS_ENABLE_COLOR_FONT | D2D1_DRAW_TEXT_OPTIONS_NO_SNAP | D2D1_DRAW_TEXT_OPTIONS_DISABLE_COLOR_BITMAP_SNAPPING},
    };
    for (size_t ci = 0; ci < sizeof(cases) / sizeof(cases[0]); ci++) {
      t.rt->BeginDraw();
      t.rt->Clear(D2D1::ColorF(0, 0, 0, 0));
      t.rt->DrawTextLayout(D2D1::Point2F(32, 32), l0, t.white, cases[ci].opts);
      t.rt->EndDraw();
      WICRect r = {0, 0, 128, 128};
      IWICBitmapLock *lk = NULL;
      if (SUCCEEDED(t.bitmap->Lock(&r, WICBitmapLockRead, &lk))) {
        UINT st = 0, by = 0; BYTE *s0 = NULL; lk->GetStride(&st); lk->GetDataPointer(&by, &s0);
        uint8_t *px = (uint8_t *)calloc(128 * 128, 4);
        if (px) {
          for (int y = 0; y < 128; y++) for (int x = 0; x < 128; x++) {
            const BYTE *s = s0 + (size_t)y * st + x * 4;
            uint8_t *o = px + ((size_t)y * 128 + x) * 4;
            o[0] = s[2]; o[1] = s[1]; o[2] = s[0]; o[3] = s[3];
          }
          dump_stats(cases[ci].name, px, 128, 128, false, false);
          free(px);
        }
        lk->Release();
      }
    }
  }

  // 5. Full mb_host_shape + mb_host_glyph for "1. 🔴 U" with tuning=0,1 and style=0,32
  for (int tuning = 0; tuning <= 1; tuning++) {
    mb_host_set_win_text_tuning(tuning);
    mb_text_set_scale(1.5);
    int styles[] = {0, 32};
    for (size_t sti = 0; sti < 2; sti++) {
      moonbit_string_t s = mstr(L"1. \U0001F534 U");
      uint32_t *smem = (uint32_t *)calloc(2 + 16 * 4 * 2, sizeof(uint32_t));
      smem[0] = 16 * 4;
      double *sout = (double *)(smem + 2);
      int32_t n = mb_host_shape(s, 14, 400, styles[sti], sout);
      printf("FULL tuning=%d style=%d n=%d:\n", tuning, styles[sti], (int)n);
      for (int i = 0; i < n; i++) {
        int32_t k = (int32_t)sout[i * 4 + 3];
        if (k < 0) continue;
        double out[7] = {};
        mb_host_glyph(k, out);
        printf("  i=%d ch=%d adv=%.3f k=%d w=%.3f h=%.3f ox=%.3f oy=%.3f col=%.0f\n",
               i, (int)sout[i * 4], sout[i * 4 + 1], (int)k, out[2], out[3], out[4], out[5], out[6]);
        if (out[6] > 0 && held_px) dump_stats("FULL-RED", held_px, held_w, held_h, false, false);
        free(held_px); held_px = NULL; held_key = -1;
      }
      free(smem); mfree(s);
    }
  }
  mb_host_set_win_text_tuning(0);
  if (l0) l0->Release();
  target_release_test(&t);
  printf("=== EMOJI PROBE 3 END ===\n");
  fflush(stdout);
  failed = 1;
}

int main(void) {
  // (first: a new process's first text shaped off the frames' thread, nothing made here before it)
  test_detached_first();
  test_fine_math_and_reuse();
  test_fine_downsample_grow_bit_exact();
  bench_fine_downsample_grow();
  test_ahead_single_phase_and_nonblocking();
  test_ahead_lookahead_pop_and_fg_flush();
  test_paint_mask_dual_queue_and_first_block_priority();
  test_ahead_reenqueue_after_eviction();
  test_order_slot_o1_cleanup();
  test_color_probe_and_weight();
  probe_emoji_clip3();
  return 1;
  test_color_glyph_bounds();
  test_measure_bounds_reorder_and_nogrow_parity();
  test_lazy_target_and_failure_zero();
  test_cross_phase_bounds_reuse();
  test_diagonal_fractions();
  test_cap_height();
  test_metrics_base();
  test_face_slots_32_and_ligatures();
  test_face_fallback_chain();
  test_shape_cache_parity();
  test_perf70_ab_bench();
  test_memo_and_wait();
  bench_cold_cjk_buckets();
  test_text_oom_paths();
  test_100pct_unhinted_grayscale_and_baseline_alignment();
  test_win_text_tuning();
  test_atlas_put_a8();
  test_glyph_put_refused();
  test_detached_parity();
  test_detached_edges();
  test_detached_oom();
  test_detached_local_keys();
  test_detached_pool_room();
  test_detached_stress();
  glyph_ink_boxes();
  if (failed) return 1;
  printf("win_text: ok\n");
  return 0;
}
