// Metal renderer: bare adaptive words (slot 23 below 0, glass_damage.h mb_bare_text_box) inked over what is behind
// their whole box and held over time (veil_tex, fveil), read from a donor's capture (the scroll edge before a liquid
// capsule: compute_donor_plan) rather than widening the capsule's own, and a frame drawn in parts the same as drawn
// whole:
//   cc -Wall -Werror -O2 -fobjc-arc -Ipackages/host/compat -Ipackages/host/native \
//     packages/host/tests/apple_render_veil_test.m \
//     -framework Foundation -framework QuartzCore -framework Metal -framework CoreGraphics -framework ImageIO -framework CoreVideo -framework CoreMedia -lz \
//     -o target/apple_render_veil_test && target/apple_render_veil_test
#include <stdio.h>
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
#define MB_RENDER_TEST_HOOKS 1
#import "apple_render.m"
#pragma clang diagnostic pop

id<MTLTexture> mb_image_texture(int iid) { (void)iid; return nil; }
id<MTLTexture> mb_stream_texture(int sid) { (void)sid; return nil; }
int mb_views_take_moved(void) { return 0; }
int64_t mb_views_z(int32_t vid) { return vid > 0 ? (int64_t)vid : 0; }
int mb_views_frost(int n, const double *frosts) { (void)n, (void)frosts; return 0; }
int mb_views_count(void) { return 0; }
void mb_views_draw_under(CGContextRef ctx, double scale) { (void)ctx, (void)scale; }
void mb_text_set_scale(double scale) { (void)scale; }
void mb_text_flush_ahead(void) {}
void mb_host_gpu_failed(void) {}

static int failed;

static void dump_test_why(const char *label) {
  os_unfair_lock_lock(&mb_test_why_mu);
  fprintf(stderr, "%s: mb_test_why:\n%s", label, mb_test_why_n > 0 ? mb_test_why : "  (empty)\n");
  os_unfair_lock_unlock(&mb_test_why_mu);
}

#define CHECK(c)                                                      \
  do {                                                                \
    if (!(c)) {                                                       \
      fprintf(stderr, "%s:%d: failed: %s\n", __FILE__, __LINE__, #c); \
      failed++;                                                       \
    }                                                                 \
  } while (0)

static void rect_at(float *d, double x, double y, double w, double h, int kind, double r, double g, double b,
                    double tid) {
  memset(d, 0, MB_INST * sizeof(float));
  d[0] = x;
  d[1] = y;
  d[2] = w;
  d[3] = h;
  d[5] = kind;
  d[8] = r;
  d[9] = g;
  d[10] = b;
  d[11] = 1.0;
  d[18] = 400.0;
  d[19] = 300.0;
  d[20] = tid;
}

// (the canvas's pixel at x, y points, its red, green and blue, as read back BGRA)
static void pixel_at(double x, double y, int rgb[3]) {
  int w = 0, h = 0;
  uint8_t *px = read_texture(canvas, &w, &h);
  size_t at = ((size_t)(y * 2.0) * (size_t)w + (size_t)(x * 2.0)) * 4;
  rgb[0] = px ? px[at + 2] : -1;
  rgb[1] = px ? px[at + 1] : -1;
  rgb[2] = px ? px[at] : -1;
  free(px);
}

// (the canvas's pixel at exact physical pixel coordinates px_x, px_y, as RGB)
static void pixel_at_px(int px_x, int px_y, int rgb[3]) {
  int w = 0, h = 0;
  uint8_t *px = read_texture(canvas, &w, &h);
  if (px && px_x >= 0 && px_x < w && px_y >= 0 && px_y < h) {
    size_t at = ((size_t)px_y * (size_t)w + (size_t)px_x) * 4;
    rgb[0] = px[at + 2];
    rgb[1] = px[at + 1];
    rgb[2] = px[at];
  } else {
    rgb[0] = rgb[1] = rgb[2] = -1;
  }
  free(px);
}

static int test_layer_destroy_hook_calls;
static int32_t test_layer_destroy_hook_last_id;
static void test_on_layer_destroy(int32_t lid) {
  test_layer_destroy_hook_calls++;
  test_layer_destroy_hook_last_id = lid;
}

#include "mac_display_stream_test.h"

int main(void) {
  @autoreleasepool {
    if (!MTLCreateSystemDefaultDevice()) {
      printf("apple_render_veil_test: skipped (no Metal device)\n");
      return 0;
    }
    CAMetalLayer *layer = [CAMetalLayer layer];
    mb_render_init(layer);
    // Keep drawable acquisition and in-flight frame waits deterministic without an attached window
    // under heavily loaded virtualized CI runners (production defaults remain 500ms / 150ms / 50ms / 1500ms).
    layer.allowsNextDrawableTimeout = NO;
    inflight_wait_frame_ms = 10000;
    inflight_wait_tx_ms = 10000;
    tx_drawable_wait_ms = 10000;
    inflight_wait_drain_ms = 10000;
    inflight_wait_atlas_ms = 10000;
    mb_render_set_size(400, 300, 2);
    mb_render_set_fixed_dt(1.0 / 120.0);
    // a glyph: 16 x 16 texels covered whole at the words' atlas's corner
    uint8_t cover[16 * 16];
    memset(cover, 255, sizeof cover);
    mb_atlas_upload(0, 0, 0, 16, 16, cover);
    enum { N = 7 };
    float sc[N * MB_INST];
    rect_at(sc + 0 * MB_INST, 0, 0, 400, 300, 0, 1.0, 1.0, 1.0, 0);        // white page
    rect_at(sc + 1 * MB_INST, 0, 0, 400, 90, 0, 0.02, 0.02, 0.03, 0);      // dark band under the bar
    rect_at(sc + 2 * MB_INST, 0, 0, 400, 80, 5, 0.0, 0.0, 0.0, -1);        // scroll edge: the donor
    sc[2 * MB_INST + 6] = 1.0;
    sc[2 * MB_INST + 7] = 4.0;
    sc[2 * MB_INST + 11] = 0.0;
    sc[2 * MB_INST + 15] = 1.0;
    sc[2 * MB_INST + 22] = -1.0;
    rect_at(sc + 3 * MB_INST, 300, 20, 60, 30, 6, 1.0, 1.0, 1.0, -2);      // a liquid capsule
    sc[3 * MB_INST + 4] = 15.0;
    sc[3 * MB_INST + 6] = 1.0;
    sc[3 * MB_INST + 7] = 2.0;
    sc[3 * MB_INST + 11] = 0.404;
    sc[3 * MB_INST + 15] = 1.0;
    sc[3 * MB_INST + 21] = 4.0;
    rect_at(sc + 4 * MB_INST, 40, 30, 16, 16, 7, 0.10, 0.10, 0.12, 0);     // bare adaptive words, whose 7
    sc[4 * MB_INST + 6] = 7.0;
    sc[4 * MB_INST + 14] = 16.0;
    sc[4 * MB_INST + 15] = 16.0;
    sc[4 * MB_INST + 21] = 48.0;
    sc[4 * MB_INST + 22] = 38.0;
    sc[4 * MB_INST + 23] = -(8.0 * 4096.0 + 8.0);
    rect_at(sc + 5 * MB_INST, 20, 150, 20, 20, 0, 0.9, 0.1, 0.1, 0);       // two marks far apart
    rect_at(sc + 6 * MB_INST, 300, 250, 20, 20, 0, 0.9, 0.1, 0.1, 0);

    glass_forget();
    mb_host_render_dirty(0, 0, 400, 300);
    mb_render_present(sc, N, 1.0, 1.0, 1.0);
    present_drain();
    CHECK(rw->veil_slots[0].who == 7.0f && rw->veil_tex[0] != nil && veilpipe != nil);
    // (the donor: the words served by the scroll edge's capture, the capsule's own not widened to them)
    compute_donor_plan(last_inst, last_count, 400.0f, 300.0f, 2.0f);
    const int *dof = active_donor_of();
    CHECK(dof && dof[4] == -1 && donor_delegated_count == 1 && is_donor_elig_tid(-1));
    {
      Grab own, widened;
      at_through_n = 0;
      CHECK(grab_of_with_donors(&own, last_inst, 3, 4, last_count, 800, 600, dof));
      CHECK(grab_of_with_donors(&widened, last_inst, 3, 4, last_count, 800, 600, NULL));
      CHECK(own.w < widened.w && widened.px0 <= 2 * 40);
    }
    // (dark words over the dark band: their one ink turned to the light side of grey)
    int c[3];
    pixel_at(48, 38, c);
    CHECK(c[0] > 160 && c[1] > 160 && c[2] > 160);
    // (the band turned light: the words' side of grey eased back to dark over the next frames, held, not flipped)
    sc[1 * MB_INST + 8] = sc[1 * MB_INST + 9] = sc[1 * MB_INST + 10] = 0.97;
    mb_host_render_dirty(0, 0, 400, 100);
    mb_render_present(sc, N, 1.0, 1.0, 1.0);
    present_drain();
    CHECK(mb_render_adaptive_settling());
    for (int k = 0; k < 120; k++) {
      mb_host_render_dirty(0, 0, 400, 100);
      mb_render_present(sc, N, 1.0, 1.0, 1.0);
      present_drain();
    }
    pixel_at(48, 38, c);
    CHECK(c[0] < 90 && c[1] < 90 && c[2] < 90);
    printf("apple_render_veil_test: bare_text_veil_and_donor ok\n");

    // two parts far apart drawn as parts: the canvas as when the frame is drawn whole (both live, the words' state the
    // same: a snapshot redraws the frame kept before the host gave the words their slots, read_of)
    int cw = 0, ch = 0;
    sc[5 * MB_INST + 8] = 0.1;
    sc[5 * MB_INST + 9] = 0.8;
    sc[6 * MB_INST + 8] = 0.1;
    sc[6 * MB_INST + 9] = 0.8;
    mb_host_render_dirty(0, 0, 400, 300);
    mb_render_present(sc, N, 1.0, 1.0, 1.0);
    present_drain();
    uint8_t *whole = read_texture(canvas, &cw, &ch);
    sc[5 * MB_INST + 8] = sc[6 * MB_INST + 8] = 0.9;
    sc[5 * MB_INST + 9] = sc[6 * MB_INST + 9] = 0.1;
    mb_host_render_dirty(0, 0, 400, 300);
    mb_render_present(sc, N, 1.0, 1.0, 1.0);
    present_drain();
    sc[5 * MB_INST + 8] = sc[6 * MB_INST + 8] = 0.1;
    sc[5 * MB_INST + 9] = sc[6 * MB_INST + 9] = 0.8;
    mb_host_render_dirty(18, 148, 24, 24);
    mb_host_render_dirty(298, 248, 24, 24);
    mb_render_present(sc, N, 1.0, 1.0, 1.0);
    present_drain();
    uint8_t *parts = read_texture(canvas, &cw, &ch);
    CHECK(canvas_ok == 1 && whole && parts && memcmp(whole, parts, (size_t)cw * (size_t)ch * 4) == 0);
    free(whole);
    free(parts);
    printf("apple_render_veil_test: parts_as_whole ok\n");

    // Dark adaptive liquid glass over a bright backdrop boosts light-gray ink (origL >= 0.5) toward 0.95,
    // stays neutral over a dark backdrop or light glass, and disambiguates same-center light/dark slots via ad_cur_mask.
    {
      int f0 = failed;
      float sc2[4 * MB_INST];
      // Case 1: white backdrop + dark adaptive liquid glass + 0.68 gray glyph -> boosted >= 235
      rect_at(sc2 + 0 * MB_INST, 0, 0, 400, 300, 0, 1.0, 1.0, 1.0, 0);
      rect_at(sc2 + 1 * MB_INST, 100, 100, 120, 40, 6, 0.05, 0.05, 0.06, -1);
      sc2[1 * MB_INST + 4] = 20.0;
      sc2[1 * MB_INST + 6] = 1.0;
      sc2[1 * MB_INST + 7] = 2.0;
      sc2[1 * MB_INST + 11] = 0.32;
      sc2[1 * MB_INST + 14] = -1.0;
      sc2[1 * MB_INST + 15] = 1.0;
      sc2[1 * MB_INST + 21] = 4.0;
      rect_at(sc2 + 2 * MB_INST, 152, 112, 16, 16, 7, 0.68, 0.68, 0.68, 0);
      sc2[2 * MB_INST + 14] = 16.0;
      sc2[2 * MB_INST + 15] = 16.0;
      sc2[2 * MB_INST + 21] = 160.0;
      sc2[2 * MB_INST + 22] = 120.0;
      sc2[2 * MB_INST + 23] = 40.0;

      glass_forget();
      for (int k = 0; k < 4; k++) {
        mb_host_render_dirty(0, 0, 400, 300);
        mb_render_present(sc2, 3, 1.0, 1.0, 1.0);
        present_drain();
      }
      int bright_dk[3];
      pixel_at(160, 120, bright_dk);
      CHECK(bright_dk[0] >= 235 && bright_dk[1] >= 235 && bright_dk[2] >= 235);

      // Case 2: dark backdrop + same dark adaptive glass + 0.68 gray glyph -> stays near 0.68 (no spurious boost)
      sc2[0 * MB_INST + 8] = sc2[0 * MB_INST + 9] = sc2[0 * MB_INST + 10] = 0.01;
      glass_forget();
      for (int k = 0; k < 4; k++) {
        mb_host_render_dirty(0, 0, 400, 300);
        mb_render_present(sc2, 3, 0.01, 0.01, 0.01);
        present_drain();
      }
      int dark_dk[3];
      pixel_at(160, 120, dark_dk);
      CHECK(dark_dk[0] >= 150 && dark_dk[0] <= 195 && dark_dk[0] < bright_dk[0] - 40);

      // Case 3: white backdrop + light adaptive glass + 0.68 gray glyph -> stays near 0.68 (not dark glass)
      sc2[0 * MB_INST + 8] = sc2[0 * MB_INST + 9] = sc2[0 * MB_INST + 10] = 1.0;
      sc2[1 * MB_INST + 8] = sc2[1 * MB_INST + 9] = sc2[1 * MB_INST + 10] = 1.0;
      sc2[1 * MB_INST + 11] = 0.404;
      glass_forget();
      for (int k = 0; k < 4; k++) {
        mb_host_render_dirty(0, 0, 400, 300);
        mb_render_present(sc2, 3, 1.0, 1.0, 1.0);
        present_drain();
      }
      int bright_lt[3];
      pixel_at(160, 120, bright_lt);
      CHECK(bright_lt[0] >= 150 && bright_lt[0] <= 195);

      // Case 4: same-center overlapping dark glass (tid=-1) then light glass (tid=-2) over white backdrop.
      // Glyph on top of the light glass has origL=0.68 (prefer_dark=true) and sits strictly inside both capsules;
      // ad_cur_mask (+2) must outrank prefer_dark (+1) so it resolves to the active light slot (no boost).
      float sc3[4 * MB_INST];
      rect_at(sc3 + 0 * MB_INST, 0, 0, 400, 300, 0, 1.0, 1.0, 1.0, 0);
      rect_at(sc3 + 1 * MB_INST, 90, 100, 140, 40, 6, 0.05, 0.05, 0.06, -1); // dark outer capsule, center (160,120)
      sc3[1 * MB_INST + 4] = 20.0;
      sc3[1 * MB_INST + 6] = 1.0;
      sc3[1 * MB_INST + 7] = 2.0;
      sc3[1 * MB_INST + 11] = 0.32;
      sc3[1 * MB_INST + 14] = -1.0;
      sc3[1 * MB_INST + 15] = 1.0;
      sc3[1 * MB_INST + 21] = 4.0;
      rect_at(sc3 + 2 * MB_INST, 130, 100, 60, 40, 6, 1.0, 1.0, 1.0, -2); // light inner capsule, same center (160,120)
      sc3[2 * MB_INST + 4] = 20.0;
      sc3[2 * MB_INST + 6] = 1.0;
      sc3[2 * MB_INST + 7] = 2.0;
      sc3[2 * MB_INST + 11] = 0.404;
      sc3[2 * MB_INST + 14] = -1.0;
      sc3[2 * MB_INST + 15] = 1.0;
      sc3[2 * MB_INST + 21] = 4.0;
      rect_at(sc3 + 3 * MB_INST, 152, 112, 16, 16, 7, 0.68, 0.68, 0.68, 0); // glyph on light inner capsule
      sc3[3 * MB_INST + 14] = 16.0;
      sc3[3 * MB_INST + 15] = 16.0;
      sc3[3 * MB_INST + 21] = 160.0;
      sc3[3 * MB_INST + 22] = 120.0;
      sc3[3 * MB_INST + 23] = 40.0;
      glass_forget();
      for (int k = 0; k < 4; k++) {
        mb_host_render_dirty(0, 0, 400, 300);
        mb_render_present(sc3, 4, 1.0, 1.0, 1.0);
        present_drain();
      }
      int overlap_lt[3];
      pixel_at(160, 120, overlap_lt);
      CHECK(overlap_lt[0] >= 150 && overlap_lt[0] <= 195);
      // Also verify read-only snapshot/drawn_pixels path (ad_mode == 0) preserves ad_cur_mask
      {
        int fw = 0, fh = 0;
        uint8_t *snap = read_last(&fw, &fh);
        CHECK(snap != NULL && fw == 800 && fh == 600);
        if (snap && fw == 800 && fh == 600) {
          size_t si = ((size_t)(120 * 2) * (size_t)fw + (size_t)(160 * 2)) * 4;
          int snap_r = snap[si + 2];
          CHECK(snap_r >= 150 && snap_r <= 195);
        }
        free(snap);
      }

      // Case 5: mostly dark backdrop (0.01) + small 10x10 white patch under dark adaptive glass (140x40).
      // Only 1 of 15 capsule samples (or 0 for the off-grid patch) hits the patch, so the trimmed mean
      // stays ~0.0001 (< 0.03); AD_FS's dark-glass peak-luma sweep must detect both on-center and off-grid
      // bright patches and lift the glyph ink to >= 235.
      float sc4[4 * MB_INST];
      rect_at(sc4 + 0 * MB_INST, 0, 0, 400, 300, 0, 0.01, 0.01, 0.01, 0);
      rect_at(sc4 + 1 * MB_INST, 155, 115, 10, 10, 0, 1.0, 1.0, 1.0, 0);
      rect_at(sc4 + 2 * MB_INST, 90, 100, 140, 40, 6, 0.05, 0.05, 0.06, -1);
      sc4[2 * MB_INST + 4] = 20.0;
      sc4[2 * MB_INST + 6] = 1.0;
      sc4[2 * MB_INST + 7] = 2.0;
      sc4[2 * MB_INST + 11] = 0.32;
      sc4[2 * MB_INST + 14] = -1.0;
      sc4[2 * MB_INST + 15] = 1.0;
      sc4[2 * MB_INST + 21] = 4.0;
      rect_at(sc4 + 3 * MB_INST, 152, 112, 16, 16, 7, 0.68, 0.68, 0.68, 0);
      sc4[3 * MB_INST + 14] = 16.0;
      sc4[3 * MB_INST + 15] = 16.0;
      sc4[3 * MB_INST + 21] = 160.0;
      sc4[3 * MB_INST + 22] = 120.0;
      sc4[3 * MB_INST + 23] = 40.0;
      glass_forget();
      for (int k = 0; k < 4; k++) {
        mb_host_render_dirty(0, 0, 400, 300);
        mb_render_present(sc4, 4, 0.01, 0.01, 0.01);
        present_drain();
      }
      int patch_dk[3];
      pixel_at(160, 120, patch_dk);
      CHECK(patch_dk[0] >= 235 && patch_dk[1] >= 235 && patch_dk[2] >= 235);
      // Off-grid 10x10 patch at (120, 115), between 3x5 grid columns 106.8 and 133.4
      rect_at(sc4 + 1 * MB_INST, 120, 115, 10, 10, 0, 1.0, 1.0, 1.0, 0);
      glass_forget();
      for (int k = 0; k < 4; k++) {
        mb_host_render_dirty(0, 0, 400, 300);
        mb_render_present(sc4, 4, 0.01, 0.01, 0.01);
        present_drain();
      }
      int patch_off_dk[3];
      pixel_at(160, 120, patch_off_dk);
      CHECK(patch_off_dk[0] >= 235 && patch_off_dk[1] >= 235 && patch_off_dk[2] >= 235);

      // Case 5c: wide dark capsule (340x48, hx=170 >= 150) with 10x10 white patch at worst horizontal phase
      // swept across 5 vertical scroll positions -> every position lifts >= 235 (zero flicker)
      float sc4w[4 * MB_INST];
      rect_at(sc4w + 0 * MB_INST, 0, 0, 400, 300, 0, 0.01, 0.01, 0.01, 0);
      rect_at(sc4w + 2 * MB_INST, 30, 100, 340, 48, 6, 0.05, 0.05, 0.06, -3);
      sc4w[2 * MB_INST + 4] = 24.0;
      sc4w[2 * MB_INST + 6] = 1.0;
      sc4w[2 * MB_INST + 7] = 2.0;
      sc4w[2 * MB_INST + 11] = 0.32;
      sc4w[2 * MB_INST + 14] = -1.0;
      sc4w[2 * MB_INST + 15] = 1.0;
      sc4w[2 * MB_INST + 21] = 4.0;
      rect_at(sc4w + 3 * MB_INST, 192, 116, 16, 16, 7, 0.68, 0.68, 0.68, 0);
      sc4w[3 * MB_INST + 14] = 16.0;
      sc4w[3 * MB_INST + 15] = 16.0;
      sc4w[3 * MB_INST + 21] = 200.0;
      sc4w[3 * MB_INST + 22] = 124.0;
      sc4w[3 * MB_INST + 23] = 48.0;
      const double scroll_ys[5] = {102.0, 110.0, 118.0, 126.0, 134.0};
      int patch_wide_min = 255;
      for (int si = 0; si < 5; si++) {
        rect_at(sc4w + 1 * MB_INST, 233.0, scroll_ys[si], 10.0, 10.0, 0, 1.0, 1.0, 1.0, 0);
        glass_forget();
        for (int k = 0; k < 2; k++) {
          mb_host_render_dirty(0, 0, 400, 300);
          mb_render_present(sc4w, 4, 0.01, 0.01, 0.01);
          present_drain();
        }
        int pw[3];
        pixel_at(200, 124, pw);
        if (pw[0] < patch_wide_min) patch_wide_min = pw[0];
      }
      CHECK(patch_wide_min >= 235);

      // Case 6: kind == 10 adaptive line/icon ink resolved in vertex shader (bright backdrop lifts; dark stays ~173)
      float sc5[3 * MB_INST];
      rect_at(sc5 + 0 * MB_INST, 0, 0, 400, 300, 0, 1.0, 1.0, 1.0, 0);
      rect_at(sc5 + 1 * MB_INST, 90, 100, 140, 40, 6, 0.05, 0.05, 0.06, -1);
      sc5[1 * MB_INST + 4] = 20.0;
      sc5[1 * MB_INST + 6] = 1.0;
      sc5[1 * MB_INST + 7] = 2.0;
      sc5[1 * MB_INST + 11] = 0.32;
      sc5[1 * MB_INST + 14] = -1.0;
      sc5[1 * MB_INST + 15] = 1.0;
      sc5[1 * MB_INST + 21] = 4.0;
      rect_at(sc5 + 2 * MB_INST, 152, 112, 16, 16, 10, 0.68, 0.68, 0.68, 0);
      sc5[2 * MB_INST + 4] = 4.0;
      sc5[2 * MB_INST + 12] = 0.1;
      sc5[2 * MB_INST + 13] = 0.5;
      sc5[2 * MB_INST + 14] = 0.9;
      sc5[2 * MB_INST + 15] = 0.5;
      sc5[2 * MB_INST + 21] = 160.0;
      sc5[2 * MB_INST + 22] = 120.0;
      sc5[2 * MB_INST + 23] = 40.0;
      glass_forget();
      for (int k = 0; k < 4; k++) {
        mb_host_render_dirty(0, 0, 400, 300);
        mb_render_present(sc5, 3, 1.0, 1.0, 1.0);
        present_drain();
      }
      int icon_bright[3];
      pixel_at(160, 120, icon_bright);
      CHECK(icon_bright[0] >= 235 && icon_bright[1] >= 235 && icon_bright[2] >= 235);
      sc5[0 * MB_INST + 8] = sc5[0 * MB_INST + 9] = sc5[0 * MB_INST + 10] = 0.01;
      glass_forget();
      for (int k = 0; k < 4; k++) {
        mb_host_render_dirty(0, 0, 400, 300);
        mb_render_present(sc5, 3, 0.01, 0.01, 0.01);
        present_drain();
      }
      int icon_dark[3];
      pixel_at(160, 120, icon_dark);
      CHECK(icon_dark[0] >= 150 && icon_dark[0] <= 195);

      if (failed == f0) {
        printf("apple_render_veil_test: dark_glass_adaptive_ink_and_cur_mask ok (bright_dk=%d dark_dk=%d bright_lt=%d overlap_lt=%d patch_dk=%d patch_off=%d patch_wide_min=%d icon=%d/%d)\n",
               bright_dk[0], dark_dk[0], bright_lt[0], overlap_lt[0], patch_dk[0], patch_off_dk[0], patch_wide_min, icon_bright[0], icon_dark[0]);
      }
    }

    // Surface layers: kind == 16 linear gradient (endpoints, midpoint, rounded corner clip & interior,
    // fractional-edge grow=1.0 AA fringe) and kind == 2 inset shadow (c2.x < -0.5: sharp top highlight with
    // zero side leak & soft inset shadow with zero outer leak), matching GLES3 / D3D11 / WebGL2 pixel tests.
    {
      int f0 = failed;
      float sl[MB_INST];

      // 1a. kind == 16 vertical red->blue gradient at (20, 20.30, 80, 40) @ 2x
      rect_at(sl, 20.0, 20.30, 80.0, 40.0, 16, 1.0, 0.0, 0.0, 0);
      sl[12] = 0.0;
      sl[13] = 0.0;
      sl[14] = 1.0;
      sl[15] = 1.0;
      sl[21] = 0.0;
      sl[22] = 1.0;
      glass_forget();
      mb_host_render_dirty(0, 0, 400, 300);
      mb_render_present(sl, 1, 0.0, 0.0, 0.0);
      present_drain();
      int g_fringe[3], g_top[3], g_mid[3], g_bot[3];
      pixel_at_px(120, 40, g_fringe);
      pixel_at_px(120, 44, g_top);
      pixel_at_px(120, 81, g_mid);
      pixel_at_px(120, 118, g_bot);
      CHECK(g_fringe[0] >= 85 && g_fringe[0] <= 125);
      CHECK(g_top[0] >= 230 && g_top[2] <= 25);
      CHECK(g_mid[0] >= 115 && g_mid[0] <= 140 && g_mid[2] >= 115 && g_mid[2] <= 140);
      CHECK(g_bot[2] >= 230 && g_bot[0] <= 25);

      // 1b. kind == 16 rounded rect (r=12): outer corner stays black, interior is shaded
      rect_at(sl, 20.0, 20.0, 80.0, 40.0, 16, 1.0, 0.0, 0.0, 0);
      sl[4] = 12.0;
      sl[36] = sl[37] = sl[38] = sl[39] = 12.0;
      sl[12] = 0.0;
      sl[13] = 0.0;
      sl[14] = 1.0;
      sl[15] = 1.0;
      sl[21] = 0.0;
      sl[22] = 1.0;
      glass_forget();
      mb_host_render_dirty(0, 0, 400, 300);
      mb_render_present(sl, 1, 0.0, 0.0, 0.0);
      present_drain();
      int g_corner_out[3], g_corner_in[3];
      pixel_at_px(42, 42, g_corner_out);
      pixel_at_px(120, 80, g_corner_in);
      CHECK(g_corner_out[0] == 0 && g_corner_out[1] == 0 && g_corner_out[2] == 0);
      CHECK(g_corner_in[0] >= 115 && g_corner_in[0] <= 140 && g_corner_in[2] >= 115 && g_corner_in[2] <= 140);

      // 2a. kind == 2 sharp inset top highlight (c2=(-1, 0, 1.0, 0), blur=0)
      rect_at(sl, 20.0, 20.0, 80.0, 40.0, 2, 1.0, 1.0, 1.0, 0);
      sl[4] = 8.0;
      sl[36] = sl[37] = sl[38] = sl[39] = 8.0;
      sl[12] = -1.0;
      sl[13] = 0.0;
      sl[14] = 1.0;
      sl[15] = 0.0;
      glass_forget();
      mb_host_render_dirty(0, 0, 400, 300);
      mb_render_present(sl, 1, 0.0, 0.0, 0.0);
      present_drain();
      int in_sharp_top[3], in_sharp_side[3], in_sharp_mid[3];
      pixel_at_px(120, 40, in_sharp_top);
      pixel_at_px(40, 80, in_sharp_side);
      pixel_at_px(120, 80, in_sharp_mid);
      CHECK(in_sharp_top[0] >= 230 && in_sharp_side[0] <= 2 && in_sharp_mid[0] == 0);

      // 2b. kind == 2 soft inset shadow (c2=(-1, 0, 4.0, 0), sigma=2.0)
      rect_at(sl, 20.0, 20.0, 80.0, 40.0, 2, 1.0, 1.0, 1.0, 0);
      sl[4] = 8.0;
      sl[7] = 2.0;
      sl[36] = sl[37] = sl[38] = sl[39] = 8.0;
      sl[12] = -1.0;
      sl[13] = 0.0;
      sl[14] = 4.0;
      sl[15] = 0.0;
      glass_forget();
      mb_host_render_dirty(0, 0, 400, 300);
      mb_render_present(sl, 1, 0.0, 0.0, 0.0);
      present_drain();
      int in_soft_top[3], in_soft_out[3];
      pixel_at_px(120, 44, in_soft_top);
      pixel_at_px(120, 36, in_soft_out);
      CHECK(in_soft_top[0] >= 100 && in_soft_out[0] == 0);

      if (failed == f0) {
        printf("apple_render_veil_test: surface_layers_gradient_and_inset_shadow ok (fringe=%d top=%d mid=%d/%d bot=%d corner_in=%d/%d sharp=%d/%d/%d soft=%d/%d)\n",
               g_fringe[0], g_top[0], g_mid[0], g_mid[2], g_bot[2], g_corner_in[0], g_corner_in[2],
               in_sharp_top[0], in_sharp_side[0], in_sharp_mid[0], in_soft_top[0], in_soft_out[0]);
      }
    }

    // kind == 17 hardware perspective-correct textured quad over MB_LAYER_TEX 2x2 checkerboard.
    // w=(0.75, 1.25, 0.75, 1.25) places true projective seam at x=90pt (vs affine x=80pt): x=82pt must stay RED/BLUE!
    {
      int f0 = failed;
      const int LID = 2097152;
      float checker[4 * MB_INST];
      rect_at(checker + 0 * MB_INST, 0.0, 0.0, 40.0, 30.0, 0, 1.0, 0.0, 0.0, 0);
      rect_at(checker + 1 * MB_INST, 40.0, 0.0, 40.0, 30.0, 0, 0.0, 1.0, 0.0, 0);
      rect_at(checker + 2 * MB_INST, 0.0, 30.0, 40.0, 30.0, 0, 0.0, 0.0, 1.0, 0);
      rect_at(checker + 3 * MB_INST, 40.0, 30.0, 40.0, 30.0, 0, 1.0, 1.0, 0.0, 0);
      CHECK(mb_host_layer_render(LID, 160, 120, 2.0, checker, 4) == 1);

      float pq[MB_INST];
      memset(pq, 0, sizeof pq);
      pq[0] = 40.0; pq[1] = 10.0; pq[2] = 80.0; pq[3] = 100.0;
      pq[4] = 12.0; pq[5] = 17.0; pq[6] = 80.0; pq[7] = 60.0;
      pq[8] = 1.0; pq[9] = 1.0; pq[10] = 1.0; pq[11] = 1.0;
      pq[12] = 0.0; pq[13] = 0.0; pq[14] = 1.0; pq[15] = 1.0;
      pq[16] = 0.0; pq[17] = 0.0; pq[18] = 400.0; pq[19] = 300.0;
      pq[20] = (double)(MB_LAYER_TEX + LID);
      pq[32] = 40.0; pq[33] = 10.0; pq[34] = 120.0; pq[35] = 30.0;
      pq[36] = 40.0; pq[37] = 110.0; pq[38] = 120.0; pq[39] = 90.0;
      pq[52] = 0.75; pq[53] = 1.25; pq[54] = 0.75; pq[55] = 1.25;

      glass_forget();
      mb_host_render_dirty(0, 0, 400, 300);
      mb_render_present(pq, 1, 0.0, 0.0, 0.0);
      present_drain();
      mb_host_layer_destroy(LID);

      int p_tl82[3], p_bl82[3], p_tr98[3], p_br98[3], p_corner[3], p_fore_l[3], p_fore_r[3];
      pixel_at_px(164, 90, p_tl82);   // (82, 45) -> RED (proves perspective, kills affine!)
      pixel_at_px(164, 150, p_bl82);  // (82, 75) -> BLUE
      pixel_at_px(196, 90, p_tr98);   // (98, 45) -> GREEN
      pixel_at_px(196, 150, p_br98);  // (98, 75) -> YELLOW
      pixel_at_px(82, 24, p_corner);  // (41, 12) -> BLACK (rounded r=12 clipped)
      pixel_at_px(90, 44, p_fore_l);  // (45, 22) -> RED (tall left edge)
      pixel_at_px(230, 44, p_fore_r); // (115, 22) -> BLACK (short right edge starts at y=30)
      CHECK(p_tl82[0] > 220 && p_tl82[1] < 30 && p_tl82[2] < 30);
      CHECK(p_bl82[2] > 220 && p_bl82[0] < 30 && p_bl82[1] < 30);
      CHECK(p_tr98[1] > 220 && p_tr98[0] < 30 && p_tr98[2] < 30);
      CHECK(p_br98[0] > 220 && p_br98[1] > 220 && p_br98[2] < 30);
      CHECK(p_corner[0] == 0 && p_corner[1] == 0 && p_corner[2] == 0);
      CHECK(p_fore_l[0] > 220 && p_fore_r[0] == 0 && p_fore_r[1] == 0 && p_fore_r[2] == 0);
      if (failed == f0) {
        printf("apple_render_veil_test: perspective_quad_3d_kind17 ok (tl82=%d/%d/%d bl82=%d/%d/%d tr98=%d/%d/%d br98=%d/%d/%d corner=%d fore=%d/%d)\n",
               p_tl82[0], p_tl82[1], p_tl82[2], p_bl82[0], p_bl82[1], p_bl82[2],
               p_tr98[0], p_tr98[1], p_tr98[2], p_br98[0], p_br98[1], p_br98[2],
               p_corner[0], p_fore_l[0], p_fore_r[0]);
      }
    }

    // Custom fragment shader + RGBA16F ping-pong + top-left UV + self-aliasing & invalid-shader guards.
    {
      int f0 = failed;
      const int LA = 4000010, LB = 4000011;
      CHECK(mb_host_shader_create(10, "this is not valid msl !!!", "", "") == 0);
      const char *msl1 =
          "float4 invar_frag(float2 uv) {\n"
          "  return float4(-0.5, 0.25, uv.x, uv.y);\n"
          "}\n";
      const char *msl2 =
          "float4 invar_frag(float2 uv) {\n"
          "  float4 p = invar_tex0(uv);\n"
          "  float g = uv.y < 0.5 ? (p.g + invar_u(0).x) : p.a;\n"
          "  return float4(p.r + 1.0, g, p.b, 1.0);\n"
          "}\n";
      CHECK(mb_host_shader_create(11, msl1, "", "") == 1);
      CHECK(mb_host_shader_create(12, msl2, "", "") == 1);

      // Pass 1 -> LA (RGBA16F)
      CHECK(mb_host_shader_run(11, LA, 160, 120, NULL, 0, NULL, 0, 1) == 1);
      // Self-aliasing must be rejected
      int32_t self_tid[1] = {MB_LAYER_TEX + LB};
      CHECK(mb_host_shader_run(12, LB, 160, 120, NULL, 0, self_tid, 1, 0) == 0);
      // Pass 2: LA -> LB (BGRA8) with uniform u[0].x = 0.25
      double u2[4] = {0.25, 0.0, 0.0, 0.0};
      int32_t in_a[1] = {MB_LAYER_TEX + LA};
      CHECK(mb_host_shader_run(12, LB, 160, 120, u2, 4, in_a, 1, 0) == 1);

      // Draw LB on screen via kind == 4
      float q[MB_INST];
      rect_at(q, 0.0, 0.0, 80.0, 60.0, 4, 1.0, 1.0, 1.0, (double)(MB_LAYER_TEX + LB));
      q[12] = 0.0; q[13] = 0.0; q[14] = 1.0; q[15] = 1.0;
      glass_forget();
      mb_host_render_dirty(0, 0, 400, 300);
      mb_render_present(q, 1, 0.0, 0.0, 0.0);
      present_drain();

      int p_tl[3], p_tr[3], p_bl[3];
      pixel_at_px(16, 12, p_tl);   // uv=(0.1, 0.1): R~128 (f16 -0.5+1), G~128 (0.25+0.25), B~26
      pixel_at_px(144, 12, p_tr);  // uv=(0.9, 0.1): R~128, G~128, B~230
      pixel_at_px(16, 108, p_bl);  // uv=(0.1, 0.9): R~128, G~230 (uv.y bottom), B~26
      CHECK(p_tl[0] >= 120 && p_tl[0] <= 136 && p_tl[1] >= 120 && p_tl[1] <= 136 && p_tl[2] <= 40);
      CHECK(p_tr[0] >= 120 && p_tr[0] <= 136 && p_tr[1] >= 120 && p_tr[1] <= 136 && p_tr[2] >= 215);
      CHECK(p_bl[0] >= 120 && p_bl[0] <= 136 && p_bl[1] >= 215 && p_bl[2] <= 40);
      mb_host_shader_destroy(11);
      mb_host_shader_destroy(12);
      mb_host_layer_destroy(LA);
      mb_host_layer_destroy(LB);
      if (failed == f0) {
        printf("apple_render_veil_test: custom_shader_f16_ping_pong ok (tl=%d/%d/%d tr=%d/%d/%d bl=%d/%d/%d)\n",
               p_tl[0], p_tl[1], p_tl[2], p_tr[0], p_tr[1], p_tr[2], p_bl[0], p_bl[1], p_bl[2]);
      }
    }

    // 2-pass border_over / edge_after Porter-Duff inverse compensation:
    // Pass 1 (bg, bw>0, c2.a=-ring_a) + Pass 2 (bg=0, bw>0, c2=over(bg,bc)) must match single-pass
    // at both 1x and 2x across: same-color, dark border, faded opacity, semi-transparent bg + opaque/translucent
    // border, and rounded parent clip (cover<1). Also verify unsplit leaf transparent border (c2.a==0) keeps AA.
    {
      int f0 = failed;
      int max_diff_1x = 0, max_diff_2x = 0, leaf_mid_1x = 0;
      double scales[2] = {1.0, 2.0};
      for (int si = 0; si < 2; si++) {
        double sc = scales[si];
        mb_render_set_size(400, 180, sc);
        double bg_v = 25.0 / 255.0;
        float inst[20 * MB_INST];
        int n = 0;
        // Cards 0..5: 2-pass vs single-pass parity (including semi-transparent bg, faded opacity, rounded parent clip)
        struct { double bg, bga, oc, oca; int rclip; } cards[6] = {
          { 242.0/255.0, 1.0, 242.0/255.0, 1.0,  0 }, // same-color opaque
          { 242.0/255.0, 1.0,  40.0/255.0, 1.0,  0 }, // dark border opaque
          { 242.0/255.0, 0.5,  40.0/255.0, 0.5,  0 }, // faded opacity=0.5
          { 242.0/255.0, 0.5,  40.0/255.0, 1.0,  0 }, // semi-transparent bg (0.5) + opaque border (over_a=1.0)
          { 242.0/255.0, 0.3, 123.0/255.0, 0.51, 0 }, // semi-transparent bg (0.3) + translucent border (0.3 -> over_a=0.51)
          { 242.0/255.0, 0.5,  40.0/255.0, 1.0,  1 }, // semi-transparent bg + opaque border under rounded parent clip (cover<1)
        };
        for (int i = 0; i < 6; i++) {
          double x = 8.0 + i * 54.0;
          float *p1 = inst + (n++) * MB_INST;
          rect_at(p1, x, 16.0, 46.0, 52.0, 0, cards[i].bg, cards[i].bg, cards[i].bg, 0);
          p1[4] = 12.0; p1[6] = 1.0; p1[11] = cards[i].bga; p1[15] = -cards[i].oca;
          p1[36] = p1[37] = p1[38] = p1[39] = 12.0;
          float *p2 = inst + (n++) * MB_INST;
          rect_at(p2, x, 16.0, 46.0, 52.0, 0, 0.0, 0.0, 0.0, 0);
          p2[4] = 12.0; p2[6] = 1.0; p2[11] = 0.0;
          p2[12] = cards[i].oc; p2[13] = cards[i].oc; p2[14] = cards[i].oc; p2[15] = cards[i].oca;
          p2[36] = p2[37] = p2[38] = p2[39] = 12.0;
          float *rf = inst + (n++) * MB_INST;
          rect_at(rf, x, 96.0, 46.0, 52.0, 0, cards[i].bg, cards[i].bg, cards[i].bg, 0);
          rf[4] = 12.0; rf[6] = 1.0; rf[11] = cards[i].bga;
          rf[12] = cards[i].oc; rf[13] = cards[i].oc; rf[14] = cards[i].oc; rf[15] = cards[i].oca;
          rf[36] = rf[37] = rf[38] = rf[39] = 12.0;
          if (cards[i].rclip) {
            float *arr[3] = {p1, p2, rf};
            double ys[3] = {16.0, 16.0, 96.0};
            for (int k = 0; k < 3; k++) {
              arr[k][16] = x + 0.5; arr[k][17] = ys[k] + 0.5;
              arr[k][18] = x + 45.5; arr[k][19] = ys[k] + 51.5;
              arr[k][24] = arr[k][25] = arr[k][26] = arr[k][27] = 13.0;
            }
          }
        }
        // Card 6: unsplit leaf transparent border (bw=1, c2.a=0, no Pass 2) at x=340.5 to hit inner=0.5 at 1x
        float *lf = inst + (n++) * MB_INST;
        rect_at(lf, 340.5, 16.0, 46.0, 52.0, 0, 242.0/255.0, 242.0/255.0, 242.0/255.0, 0);
        lf[4] = 12.0; lf[6] = 1.0; lf[11] = 1.0; lf[15] = 0.0;
        lf[36] = lf[37] = lf[38] = lf[39] = 12.0;

        glass_forget();
        mb_host_render_dirty(0, 0, 400, 180);
        mb_render_present(inst, n, bg_v, bg_v, bg_v);
        present_drain();
        int pw = 0, ph = 0;
        uint8_t *px = read_texture(canvas, &pw, &ph);
        CHECK(px != NULL);
        int md = 0;
        if (px) {
          int y_top = (int)(14.0 * sc), y_bot = (int)(94.0 * sc), rh = (int)(56.0 * sc);
          int max_x = (int)(336.0 * sc);
          for (int dy = 0; dy < rh; dy++) {
            for (int x = 0; x < max_x; x++) {
              int d = abs((int)px[((y_top + dy) * pw + x) * 4 + 2] - (int)px[((y_bot + dy) * pw + x) * 4 + 2]);
              if (d > md) md = d;
            }
          }
          if (si == 0) {
            // At x=340.5, bw=1.0 -> inner edge at x=341.5 -> pixel x=341 (center 341.5) has inner=0.5 -> ~133
            leaf_mid_1x = px[(42 * pw + 341) * 4 + 2];
            CHECK(leaf_mid_1x >= 120 && leaf_mid_1x <= 148);
          }
          free(px);
        }
        if (si == 0) max_diff_1x = md; else max_diff_2x = md;
        CHECK(md <= 1);
      }
      mb_render_set_size(400, 300, 2);
      if (failed == f0) {
        printf("apple_render_veil_test: border_over_2pass_parity ok (max_diff_1x=%d max_diff_2x=%d leaf_aa=%d)\n",
               max_diff_1x, max_diff_2x, leaf_mid_1x);
      }
    }

    // Cross-pane progressive glass cache isolation (Metal): scrolling right pane clipped to [seam, W]
    // must NOT invalidate stationary left pane progressive scrim clipped to [0, seam] (0 re-blurs, 0-byte diff),
    // while unclipped & rounded-clipped neighbors at x = seam MUST conservatively invalidate.
    {
      int f0 = failed;
      double scales[2] = {1.0, 2.0};
      for (int si = 0; si < 2; si++) {
        double sc = scales[si];
        double W = 400.0, H = 200.0, seam = 160.0;
        mb_render_set_size(W, H, sc);
        float sc0[8 * MB_INST], sc1[8 * MB_INST];
        int n = 0;
        // Right pane drawn BEFORE left scrim
        rect_at(sc0 + n * MB_INST, seam, 0.0, W - seam, H, 0, 0.94, 0.95, 0.97, 0);
        sc0[n * MB_INST + 16] = seam; sc0[n * MB_INST + 18] = W; n++;
        rect_at(sc0 + n * MB_INST, seam, 8.0, W - seam, 36.0, 0, 0.25, 0.55, 0.90, 0);
        sc0[n * MB_INST + 16] = seam; sc0[n * MB_INST + 18] = W; n++;
        rect_at(sc0 + n * MB_INST, seam, 0.0, W - seam, 36.0, 5, 0.95, 0.95, 0.96, -1);
        sc0[n * MB_INST + 6] = 1.08; sc0[n * MB_INST + 7] = 8.0; sc0[n * MB_INST + 11] = 0.2;
        sc0[n * MB_INST + 15] = 1.0; sc0[n * MB_INST + 16] = seam; sc0[n * MB_INST + 18] = W;
        sc0[n * MB_INST + 22] = -1.0; sc0[n * MB_INST + 54] = 36.0; sc0[n * MB_INST + 55] = 18.0; n++;
        // Left pane (stationary content + progressive scrim tid=-2)
        rect_at(sc0 + n * MB_INST, 0.0, 0.0, seam, H, 0, 0.90, 0.91, 0.93, 0);
        sc0[n * MB_INST + 16] = 0.0; sc0[n * MB_INST + 18] = seam; n++;
        rect_at(sc0 + n * MB_INST, 6.0, 6.0, seam - 12.0, 24.0, 0, 0.85, 0.30, 0.30, 0);
        sc0[n * MB_INST + 16] = 0.0; sc0[n * MB_INST + 18] = seam; n++;
        rect_at(sc0 + n * MB_INST, 0.0, 0.0, seam, 36.0, 5, 0.95, 0.95, 0.96, -2);
        sc0[n * MB_INST + 6] = 1.08; sc0[n * MB_INST + 7] = 8.0; sc0[n * MB_INST + 11] = 0.2;
        sc0[n * MB_INST + 15] = 1.0; sc0[n * MB_INST + 16] = 0.0; sc0[n * MB_INST + 18] = seam;
        sc0[n * MB_INST + 22] = -1.0; sc0[n * MB_INST + 54] = 36.0; sc0[n * MB_INST + 55] = 18.0; n++;

        memcpy(sc1, sc0, (size_t)n * MB_INST * sizeof(float));
        sc1[1 * MB_INST + 1] = 18.0;

        glass_forget();
        mb_host_render_dirty(0, 0, W, H);
        int b0 = blurs_made;
        mb_render_present(sc0, n, 1.0, 1.0, 1.0);
        present_drain();
        CHECK(blurs_made - b0 == 2);

        mb_host_render_dirty(0, 0, W, H);
        int b1 = blurs_made;
        mb_render_present(sc1, n, 1.0, 1.0, 1.0);
        present_drain();
        CHECK(blurs_made - b1 == 1);
        int pw1 = 0, ph1 = 0;
        uint8_t *px_cached = read_texture(canvas, &pw1, &ph1);

        glass_forget();
        shown_ok = 0;
        canvas_ok = 0;
        mb_host_render_dirty(0, 0, W, H);
        int b_cold = blurs_made;
        mb_render_present(sc1, n, 1.0, 1.0, 1.0);
        present_drain();
        CHECK(blurs_made - b_cold == 2);
        int pw2 = 0, ph2 = 0;
        uint8_t *px_cold = read_texture(canvas, &pw2, &ph2);
        CHECK(px_cached && px_cold && pw1 == pw2 && ph1 == ph2 &&
              memcmp(px_cached, px_cold, (size_t)pw1 * (size_t)ph1 * 4u) == 0);
        free(px_cached);
        free(px_cold);

        // Safety A: unclipped right-pane rect at x = seam MUST invalidate left pane (2 blurs)
        float sc_unc0[8 * MB_INST], sc_unc1[8 * MB_INST];
        memcpy(sc_unc0, sc0, (size_t)n * MB_INST * sizeof(float));
        sc_unc0[1 * MB_INST + 16] = 0.0;
        memcpy(sc_unc1, sc_unc0, (size_t)n * MB_INST * sizeof(float));
        sc_unc1[1 * MB_INST + 8] = 0.90;
        glass_forget(); shown_ok = 0; canvas_ok = 0;
        mb_host_render_dirty(0, 0, W, H);
        mb_render_present(sc_unc0, n, 1.0, 1.0, 1.0);
        present_drain();
        mb_host_render_dirty(0, 0, W, H);
        int bu = blurs_made;
        mb_render_present(sc_unc1, n, 1.0, 1.0, 1.0);
        present_drain();
        CHECK(blurs_made - bu == 2);

        // Safety B: rounded-clipped right-pane rect at x = seam MUST conservatively invalidate (2 blurs)
        float sc_rnd0[8 * MB_INST], sc_rnd1[8 * MB_INST];
        memcpy(sc_rnd0, sc0, (size_t)n * MB_INST * sizeof(float));
        sc_rnd0[1 * MB_INST + 24] = sc_rnd0[1 * MB_INST + 25] = sc_rnd0[1 * MB_INST + 26] = sc_rnd0[1 * MB_INST + 27] = 6.0;
        // (its rounded shape its clip's rect whole, its square cut that grown by a point: scene.pion's push_box_clip)
        for (int j = 0; j < 4; j++) {
          sc_rnd0[1 * MB_INST + 60 + j] = sc_rnd0[1 * MB_INST + 16 + j];
          sc_rnd0[1 * MB_INST + 16 + j] += j < 2 ? -1.0f : 1.0f;
        }
        memcpy(sc_rnd1, sc_rnd0, (size_t)n * MB_INST * sizeof(float));
        sc_rnd1[1 * MB_INST + 8] = 0.90;
        glass_forget(); shown_ok = 0; canvas_ok = 0;
        mb_host_render_dirty(0, 0, W, H);
        mb_render_present(sc_rnd0, n, 1.0, 1.0, 1.0);
        present_drain();
        mb_host_render_dirty(0, 0, W, H);
        int br = blurs_made;
        mb_render_present(sc_rnd1, n, 1.0, 1.0, 1.0);
        present_drain();
        CHECK(blurs_made - br == 2);
      }

      // Safety C: cross-pane kind-8 content lens blurring a right-clipped child into the left glass
      {
        mb_render_set_size(400, 200, 2);
        float a[3 * MB_INST];
        rect_at(a, 0, 0, 320, 180, 8, 1, 1, 1, 0); a[7] = 6.0; a[12] = 1.0;
        float *c = a + MB_INST;
        rect_at(c, 157, 0, 42, 100, 0, 1, 0, 0, 0); c[16] = 160.0;
        float *g = c + MB_INST;
        rect_at(g, 0, 0, 160, 90, 5, 1, 1, 1, -1);
        g[6] = 1.08; g[7] = 8.0; g[11] = 0.2; g[15] = 1.0; g[18] = 160.0;
        g[22] = -1.0; g[54] = 90.0; g[55] = 45.0;
        glass_forget(); shown_ok = 0; canvas_ok = 0;
        mb_host_render_dirty(0, 0, 400, 200);
        mb_render_present(a, 3, 1, 1, 1); present_drain();
        c[8] = 0.0; c[10] = 1.0;
        int bl0 = blurs_made;
        mb_host_render_dirty(0, 0, 400, 200);
        mb_render_present(a, 3, 1, 1, 1); present_drain();
        CHECK(blurs_made - bl0 == 1);
        int pw1 = 0, ph1 = 0;
        uint8_t *warm = read_texture(canvas, &pw1, &ph1);
        glass_forget(); shown_ok = 0; canvas_ok = 0;
        int bl1 = blurs_made;
        mb_host_render_dirty(0, 0, 400, 200);
        mb_render_present(a, 3, 1, 1, 1); present_drain();
        CHECK(blurs_made - bl1 == 1);
        int pw2 = 0, ph2 = 0;
        uint8_t *cold = read_texture(canvas, &pw2, &ph2);
        CHECK(warm && cold && pw1 == pw2 && ph1 == ph2 &&
              memcmp(warm, cold, (size_t)pw1 * (size_t)ph1 * 4u) == 0);
        free(warm); free(cold);
      }

      // Safety D: upstream progressive glass widened by bare adaptive text must propagate dependency to downstream glass
      {
        mb_render_set_size(400, 200, 2);
        float a[4 * MB_INST];
        float *c = a;
        rect_at(c, 160, 0, 120, 100, 0, 1, 0, 0, 0); c[16] = 160.0;
        float *g = c + MB_INST;
        rect_at(g, 0, 0, 160, 90, 5, 1, 1, 1, -1);
        g[6] = 1.08; g[7] = 8.0; g[11] = 0.2; g[15] = 1.0; g[18] = 160.0;
        g[22] = -1.0; g[54] = 90.0; g[55] = 45.0;
        float *t = g + MB_INST;
        rect_at(t, 210, 30, 16, 16, 7, 1, 1, 1, 0);
        t[6] = 17.0; t[14] = 16.0; t[15] = 16.0; t[21] = 218.0; t[22] = 38.0; t[23] = -(8.0 * 4096.0 + 8.0);
        float *gg = t + MB_INST;
        memcpy(gg, g, MB_INST * sizeof(float)); gg[20] = -2.0;
        glass_forget(); shown_ok = 0; canvas_ok = 0;
        mb_host_render_dirty(0, 0, 400, 200);
        mb_render_present(a, 4, 1, 1, 1); present_drain();
        // (to a colour of the same WCAG (linear) luminance: the words' veil, which eases over frames and holds its
        // side, keeps its state, so the frame drawn warm can be the cold one to the byte; the soft edge's sharp core
        // shows the words the change itself, so red to blue would move the veil)
        c[8] = 0.0; c[9] = 0.5806; c[10] = 0.0;
        int bb0 = blurs_made;
        mb_host_render_dirty(0, 0, 400, 200);
        mb_render_present(a, 4, 1, 1, 1); present_drain();
        CHECK(blurs_made - bb0 == 2);
        int pw1 = 0, ph1 = 0;
        uint8_t *warm = read_texture(canvas, &pw1, &ph1);
        glass_forget(); shown_ok = 0; canvas_ok = 0;
        int bb1 = blurs_made;
        mb_host_render_dirty(0, 0, 400, 200);
        mb_render_present(a, 4, 1, 1, 1); present_drain();
        CHECK(blurs_made - bb1 == 2);
        int pw2 = 0, ph2 = 0;
        uint8_t *cold = read_texture(canvas, &pw2, &ph2);
        CHECK(warm && cold && pw1 == pw2 && ph1 == ph2 &&
              memcmp(warm, cold, (size_t)pw1 * (size_t)ph1 * 4u) == 0);
        free(warm); free(cold);
      }

      // Safety E: 6-step overlapping progressive glass chain must invalidate all 6 layers (backward scan + fail-closed)
      {
        mb_render_set_size(400, 200, 2);
        float a[7 * MB_INST];
        float *c = a;
        rect_at(c, 100, 0, 1, 100, 0, 1, 0, 0, 0);
        c[16] = 100.0; c[18] = 101.0;
        for (int j = 0; j < 6; j++) {
          float *g = a + (j + 1) * MB_INST;
          double x = 100.0 + (double)j;
          rect_at(g, x, 0, 2, 90, 5, 1, 1, 1, -1.0 - (double)j);
          g[6] = 1.0; g[7] = 3.0; g[11] = 0.0; g[15] = 1.0;
          g[16] = x; g[18] = x + 2.0; g[22] = -1.0; g[54] = 90.0; g[55] = 45.0;
        }
        glass_forget(); shown_ok = 0; canvas_ok = 0;
        mb_host_render_dirty(0, 0, 400, 200);
        mb_render_present(a, 7, 1, 1, 1); present_drain();
        c[8] = 0.0; c[10] = 1.0;
        int bc0 = blurs_made;
        mb_host_render_dirty(0, 0, 400, 200);
        mb_render_present(a, 7, 1, 1, 1); present_drain();
        CHECK(blurs_made - bc0 == 6);
        int pw1 = 0, ph1 = 0;
        uint8_t *warm = read_texture(canvas, &pw1, &ph1);
        glass_forget(); shown_ok = 0; canvas_ok = 0;
        int bc1 = blurs_made;
        mb_host_render_dirty(0, 0, 400, 200);
        mb_render_present(a, 7, 1, 1, 1); present_drain();
        CHECK(blurs_made - bc1 == 6);
        int pw2 = 0, ph2 = 0;
        uint8_t *cold = read_texture(canvas, &pw2, &ph2);
        CHECK(warm && cold && pw1 == pw2 && ph1 == ph2 &&
              memcmp(warm, cold, (size_t)pw1 * (size_t)ph1 * 4u) == 0);
        free(warm); free(cold);
      }

      // Safety F: forward-order 6-hop glass chain converges (0 re-blurs on static redraw) and still propagates far-end edits
      {
        mb_render_set_size(400, 200, 2);
        float a[8 * MB_INST];
        float *c = a;
        rect_at(c, 106, 0, 1, 100, 0, 1, 0, 0, 0);
        c[16] = 106.0; c[18] = 107.0;
        for (int j = 0; j < 6; j++) {
          float *g = a + (j + 1) * MB_INST;
          double x = 100.0 + (double)j;
          rect_at(g, x, 0, 2, 90, 5, 1, 1, 1, -1.0 - (double)j);
          g[6] = 1.0; g[7] = 3.0; g[11] = 0.0; g[15] = 1.0;
          g[16] = x; g[18] = x + 2.0; g[22] = -1.0; g[54] = 90.0; g[55] = 45.0;
        }
        float *g7 = a + 7 * MB_INST;
        rect_at(g7, 100.0, 0, 2, 90, 5, 1, 1, 1, -7.0);
        g7[6] = 1.0; g7[7] = 3.0; g7[11] = 0.0; g7[15] = 1.0;
        g7[16] = 100.0; g7[18] = 102.0; g7[22] = -1.0; g7[54] = 90.0; g7[55] = 45.0;
        glass_forget(); shown_ok = 0; canvas_ok = 0;
        mb_host_render_dirty(0, 0, 400, 200);
        mb_render_present(a, 8, 1, 1, 1); present_drain();
        int bc0 = blurs_made;
        mb_host_render_dirty(0, 0, 400, 200);
        mb_render_present(a, 8, 1, 1, 1); present_drain();
        CHECK(blurs_made - bc0 == 0);
        c[8] = 0.0; c[10] = 1.0;
        int bc1 = blurs_made;
        mb_host_render_dirty(0, 0, 400, 200);
        mb_render_present(a, 8, 1, 1, 1); present_drain();
        CHECK(blurs_made - bc1 >= 2);
        int pw1 = 0, ph1 = 0;
        uint8_t *warm = read_texture(canvas, &pw1, &ph1);
        glass_forget(); shown_ok = 0; canvas_ok = 0;
        mb_host_render_dirty(0, 0, 400, 200);
        mb_render_present(a, 8, 1, 1, 1); present_drain();
        int pw2 = 0, ph2 = 0;
        uint8_t *cold = read_texture(canvas, &pw2, &ph2);
        CHECK(warm && cold && pw1 == pw2 && ph1 == ph2 &&
              memcmp(warm, cold, (size_t)pw1 * (size_t)ph1 * 4u) == 0);
        free(warm); free(cold);
      }

      // Safety G: offscreen MB_LAYER_TEX under glass caches on static frames, ignores unrelated layers,
      // and selectively invalidates only glass referencing the updated layer
      {
        mb_render_set_size(400, 200, 2);
        float l0[MB_INST];
        rect_at(l0, 0, 0, 120, 120, 0, 1, 0, 0, 0);
        CHECK(mb_host_layer_render(99, 240, 240, 2.0, l0, 1) == 1);
        float l_unrel[MB_INST];
        rect_at(l_unrel, 0, 0, 4, 4, 0, 0, 1, 0, 0);
        CHECK(mb_host_layer_render(100, 8, 8, 2.0, l_unrel, 1) == 1);
        float a[3 * MB_INST];
        rect_at(a, 10, 10, 100, 100, 4, 1, 1, 1, (double)(MB_LAYER_TEX + 99));
        a[12] = 0.0; a[13] = 0.0; a[14] = 1.0; a[15] = 1.0;
        float *g1 = a + MB_INST;
        rect_at(g1, 20, 20, 80, 80, 5, 1, 1, 1, -1.0);
        g1[6] = 1.0; g1[7] = 4.0; g1[11] = 0.2; g1[15] = 1.0;
        float *g2 = a + 2 * MB_INST;
        rect_at(g2, 220, 20, 80, 80, 5, 1, 1, 1, -2.0);
        g2[6] = 1.0; g2[7] = 4.0; g2[11] = 0.2; g2[15] = 1.0;
        glass_forget(); shown_ok = 0; canvas_ok = 0;
        int bc_cold = blurs_made;
        mb_host_render_dirty(0, 0, 400, 200);
        mb_render_present(a, 3, 1, 1, 1); present_drain();
        CHECK(blurs_made - bc_cold == 2);
        int bc0 = blurs_made;
        mb_host_render_dirty(0, 0, 400, 200);
        mb_render_present(a, 3, 1, 1, 1); present_drain();
        CHECK(blurs_made - bc0 == 0);
        // Unrelated layer update must not invalidate either glass slot
        l_unrel[8] = 1.0;
        CHECK(mb_host_layer_render(100, 8, 8, 2.0, l_unrel, 1) == 1);
        int bc_unrel = blurs_made;
        mb_host_render_dirty(0, 0, 400, 200);
        mb_render_present(a, 3, 1, 1, 1); present_drain();
        CHECK(blurs_made - bc_unrel == 0);
        // Relevant layer update invalidates only g1 (1 re-blur, g2 remains cached)
        l0[8] = 0.0; l0[10] = 1.0;
        CHECK(mb_host_layer_render(99, 240, 240, 2.0, l0, 1) == 1);
        int bc1 = blurs_made;
        mb_host_render_dirty(0, 0, 400, 200);
        mb_render_present(a, 3, 1, 1, 1); present_drain();
        CHECK(blurs_made - bc1 == 1);
        // Unrelated layer destroy must not invalidate either glass slot
        mb_host_layer_destroy(100);
        int bc_unrel2 = blurs_made;
        mb_host_render_dirty(0, 0, 400, 200);
        mb_render_present(a, 3, 1, 1, 1); present_drain();
        CHECK(blurs_made - bc_unrel2 == 0);
        mb_host_layer_destroy(99);
      }

      mb_render_set_size(400, 300, 2);
      if (failed == f0) {
        printf("apple_render_veil_test: cross_pane_glass_isolation ok (1x/2x + unclipped/rounded/lens/bare-text/chain safety)\n");
      }
    }

    // A soft scroll edge in a sheet cut round (its clip's corners 38): its blur takes in nothing of the dim around the
    // sheet (its capture's pixels outside the cut taken from inside it, contained.h), its corners as light as its middle,
    // and still the blue below the edge it fades at (its capture reaching 2 blurs past it, the cut's box its capture's)
    {
      int f0 = failed;
      mb_render_set_size(400, 300, 2);
      float a[4 * MB_INST];
      rect_at(a, 0, 0, 400, 300, 0, 0.3, 0.3, 0.3, 0);
      float *sh = a + MB_INST;
      rect_at(sh, 20, 20, 360, 280, 0, 0.96, 0.96, 0.96, 0);
      sh[36] = sh[37] = 38.0f;
      float *bub = a + 2 * MB_INST;
      rect_at(bub, 150, 100, 100, 40, 0, 0.2, 0.4, 1.0, 0);
      float *g = a + 3 * MB_INST;
      rect_at(g, 20, 20, 360, 80, 5, 1, 1, 1, -1);
      g[6] = 1.0; g[7] = 32.0; g[11] = 0.0; g[15] = 1.0; g[22] = -1.0; g[54] = 100.0; g[55] = 50.0;
      g[16] = 20.0; g[17] = 20.0; g[18] = 380.0; g[19] = 300.0;
      g[24] = g[25] = 38.0f;
      g[60] = 20.0; g[61] = 20.0; g[62] = 380.0; g[63] = 300.0;
      glass_forget(); shown_ok = 0; canvas_ok = 0;
      mb_host_render_dirty(0, 0, 400, 300);
      mb_render_present(a, 4, 1, 1, 1); present_drain();
      int corner[3], middle[3], halo[3];
      pixel_at(38, 36, corner);
      pixel_at(100, 36, middle);
      pixel_at(200, 60, halo);
      CHECK(abs(corner[0] - middle[0]) <= 1 && abs(corner[1] - middle[1]) <= 1 && abs(corner[2] - middle[2]) <= 1);
      CHECK(halo[2] - halo[0] >= 4);
      if (failed == f0)
        printf("apple_render_veil_test: soft_edge_cut_round ok (corner=%d/%d/%d middle=%d/%d/%d halo B-R=%d)\n", corner[0],
               corner[1], corner[2], middle[0], middle[1], middle[2], halo[2] - halo[0]);
      else
        fprintf(stderr, "soft_edge_cut_round: corner=%d/%d/%d middle=%d/%d/%d halo B-R=%d\n", corner[0], corner[1],
                corner[2], middle[0], middle[1], middle[2], halo[2] - halo[0]);
      mb_render_set_size(400, 300, 2);
    }

    // Group-alpha zero-blur passthrough (kind == 14/15, slot 6 = 1.0, slot 7 = 0.0):
    // overlapping opaque red + blue inside alpha=0.5 layer over white must produce zero red bleed
    // (R=128, G=128, B=255, NOT per-leaf R=128, G=64, B=191), and nested layers multiply cleanly.
    {
      int f0 = failed;
      mb_render_set_size(160, 80, 2);
      float a[10 * MB_INST];
      int n = 0;
      // Outer group layer (alpha=0.5) at (10, 10, 80, 40)
      rect_at(a + n * MB_INST, 10, 10, 80, 40, 14, 1, 1, 1, 0);
      a[n * MB_INST + 6] = 1.0; a[n * MB_INST + 7] = 0.0; n++;
      // Opaque red (10..70) + overlapping opaque blue (30..90)
      rect_at(a + n * MB_INST, 10, 10, 60, 40, 0, 1, 0, 0, 0); n++;
      rect_at(a + n * MB_INST, 30, 10, 60, 40, 0, 0, 0, 1, 0); n++;
      // Pop outer group layer with alpha=0.5
      rect_at(a + n * MB_INST, 10, 10, 80, 40, 15, 1, 1, 1, 0);
      a[n * MB_INST + 6] = 1.0; a[n * MB_INST + 7] = 0.0; a[n * MB_INST + 11] = 0.5; n++;
      // Nested group layers (0.5 * 0.5 = 0.25) with opaque green at (105, 10, 40, 40)
      rect_at(a + n * MB_INST, 105, 10, 40, 40, 14, 1, 1, 1, 0);
      a[n * MB_INST + 6] = 1.0; a[n * MB_INST + 7] = 0.0; n++;
      rect_at(a + n * MB_INST, 105, 10, 40, 40, 14, 1, 1, 1, 0);
      a[n * MB_INST + 6] = 1.0; a[n * MB_INST + 7] = 0.0; n++;
      rect_at(a + n * MB_INST, 105, 10, 40, 40, 0, 0, 1, 0, 0); n++;
      rect_at(a + n * MB_INST, 105, 10, 40, 40, 15, 1, 1, 1, 0);
      a[n * MB_INST + 6] = 1.0; a[n * MB_INST + 7] = 0.0; a[n * MB_INST + 11] = 0.5; n++;
      rect_at(a + n * MB_INST, 105, 10, 40, 40, 15, 1, 1, 1, 0);
      a[n * MB_INST + 6] = 1.0; a[n * MB_INST + 7] = 0.0; a[n * MB_INST + 11] = 0.5; n++;

      glass_forget(); shown_ok = 0; canvas_ok = 0;
      os_unfair_lock_lock(&mb_test_why_mu);
      mb_test_why_n = 0;
      mb_test_why[0] = 0;
      os_unfair_lock_unlock(&mb_test_why_mu);
      mb_host_render_dirty(0, 0, 160, 80);
      mb_render_present(a, n, 1, 1, 1); present_drain();
      int pw = 0, ph = 0;
      uint8_t *px = read_texture(canvas, &pw, &ph);
      if (!(px != NULL && pw == 320 && ph == 160)) {
        fprintf(stderr, "group_alpha_passthrough: px=%p pw=%d ph=%d\n", (void *)px, pw, ph);
        dump_test_why("group_alpha_passthrough");
      }
      CHECK(px != NULL && pw == 320 && ph == 160);
      if (px) {
        // Metal BGRA8Unorm: byte 0=B, 1=G, 2=R
        uint8_t *p_red = px + (60 * pw + 40) * 4;
        uint8_t *p_ovl = px + (60 * pw + 100) * 4;
        uint8_t *p_blu = px + (60 * pw + 160) * 4;
        uint8_t *p_out = px + (60 * pw + 10) * 4;
        uint8_t *p_nst = px + (60 * pw + 250) * 4;
        CHECK(abs((int)p_red[2] - 255) <= 2 && abs((int)p_red[1] - 128) <= 2 && abs((int)p_red[0] - 128) <= 2);
        CHECK(abs((int)p_ovl[2] - 128) <= 2 && abs((int)p_ovl[1] - 128) <= 2 && abs((int)p_ovl[0] - 255) <= 2);
        CHECK(abs((int)p_blu[2] - 128) <= 2 && abs((int)p_blu[1] - 128) <= 2 && abs((int)p_blu[0] - 255) <= 2);
        CHECK(p_out[2] == 255 && p_out[1] == 255 && p_out[0] == 255);
        CHECK(abs((int)p_nst[2] - 191) <= 3 && abs((int)p_nst[1] - 255) <= 2 && abs((int)p_nst[0] - 191) <= 3);
        if (failed == f0) {
          printf("apple_render_veil_test: group_alpha_passthrough ok (red=%d/%d/%d ovl=%d/%d/%d nested=%d/%d/%d)\n",
                 p_red[2], p_red[1], p_red[0], p_ovl[2], p_ovl[1], p_ovl[0], p_nst[2], p_nst[1], p_nst[0]);
        }
        free(px);
      }
      mb_render_set_size(400, 300, 2);
    }

    // Whole-aperture convex-dome liquid refraction (kind == 6, bezel < 0 -> disp = +surfaceNormal * domeMag):
    // A circular droplet centered at (80, 80, r=40) straddling a blue/red vertical boundary at x=110 must pull
    // red INWARD to x=105 (left of x=110), whereas standard positive bezel (+24) pushes blue OUTWARD to x=114.
    {
      int f0 = failed;
      mb_render_set_size(160, 160, 2);
      float a[3 * MB_INST];
      for (int mode = 0; mode < 2; mode++) {
        rect_at(a + 0 * MB_INST, 0, 0, 110, 160, 0, 0.0f, 0.2f, 1.0f, 0);
        rect_at(a + 1 * MB_INST, 110, 0, 50, 160, 0, 1.0f, 0.1f, 0.1f, 0);
        rect_at(a + 2 * MB_INST, 40, 40, 80, 80, 6, 1.0f, 1.0f, 1.0f, -1);
        a[2 * MB_INST + 4] = 40.0f;       // radius
        a[2 * MB_INST + 6] = 1.0f;        // saturation
        a[2 * MB_INST + 7] = 0.0f;        // blur = 0 for sharp refraction verification
        a[2 * MB_INST + 11] = 48.0f / 255.0f; // tint alpha = 0x30
        a[2 * MB_INST + 12] = 0.5f;       // rim
        a[2 * MB_INST + 13] = (mode == 0) ? -24.0f : 24.0f; // bezel (<0 convex dome, >0 standard edge bevel)
        a[2 * MB_INST + 14] = 0.0f;       // spot
        a[2 * MB_INST + 15] = 1.0f;       // alpha
        a[2 * MB_INST + 21] = 20.0f;      // refraction
        a[2 * MB_INST + 22] = 0.0f;       // chroma
        a[2 * MB_INST + 23] = 0.0f;       // merge (single droplet)
        a[2 * MB_INST + 36] = 40.0f; a[2 * MB_INST + 37] = 40.0f;
        a[2 * MB_INST + 38] = 40.0f; a[2 * MB_INST + 39] = 40.0f;
        glass_forget(); shown_ok = 0; canvas_ok = 0;
        mb_host_render_dirty(0, 0, 160, 160);
        mb_render_present(a, 3, 1, 1, 1); present_drain();
        int pw = 0, ph = 0;
        uint8_t *px = read_texture(canvas, &pw, &ph);
        CHECK(px != NULL && pw == 320 && ph == 320);
        if (px) {
          // BGRA8Unorm at y=80pt (160px): x=105pt (210px, left of x=110) and x=114pt (228px, right of x=110)
          uint8_t *p_left = px + (160 * pw + 210) * 4;
          uint8_t *p_right = px + (160 * pw + 228) * 4;
          if (mode == 0) {
            // Convex dome pulls exterior red INWARD across x=110 to x=105pt
            CHECK((int)p_left[2] > (int)p_left[0] + 50);
          } else {
            // Standard positive bezel samples inward, pulling blue OUTWARD across x=110 to x=114pt
            CHECK((int)p_right[0] > (int)p_right[2] + 50);
          }
          free(px);
        }
      }
      mb_render_set_size(400, 300, 2);
      if (failed == f0) {
        printf("apple_render_veil_test: convex_dome_minification ok (bezel<0 pulls inward, bezel>0 pushes outward)\n");
      }
    }

    // Non-capsule rounded rectangle (240x220, r=16) with convex-dome refraction (bezel=-24, refraction=20)
    // over a smooth horizontal red->blue ramp: straddling the 45-deg top-left medial diagonal (x-x0 == y-y0)
    // must show continuous medial-spine color with ZERO X-shaped normal-jump tear (max_diag_diff <= 14/255).
    {
      int f0 = failed;
      mb_render_set_size(280, 260, 2);
      float a[29 * MB_INST];
      int n = 0;
      // 28 vertical 10pt gradient bands from pure red (left) to pure blue (right)
      for (int b = 0; b < 28; b++) {
        float t = (float)b / 27.0f;
        rect_at(a + n * MB_INST, (float)(b * 10), 0, 10, 260, 0, 1.0f - t, 0.2f, t, 0);
        n++;
      }
      rect_at(a + n * MB_INST, 20, 20, 240, 220, 6, 1.0f, 1.0f, 1.0f, -1);
      a[n * MB_INST + 4] = 16.0f;
      a[n * MB_INST + 6] = 1.0f;
      a[n * MB_INST + 7] = 0.0f;
      a[n * MB_INST + 11] = 48.0f / 255.0f;
      a[n * MB_INST + 12] = 0.5f;
      a[n * MB_INST + 13] = -24.0f;
      a[n * MB_INST + 14] = 0.0f;
      a[n * MB_INST + 15] = 1.0f;
      a[n * MB_INST + 21] = 20.0f;
      a[n * MB_INST + 22] = 0.0f;
      a[n * MB_INST + 23] = 0.0f;
      a[n * MB_INST + 36] = 16.0f; a[n * MB_INST + 37] = 16.0f;
      a[n * MB_INST + 38] = 16.0f; a[n * MB_INST + 39] = 16.0f;
      n++;
      glass_forget(); shown_ok = 0; canvas_ok = 0;
      mb_host_render_dirty(0, 0, 280, 260);
      mb_render_present(a, n, 1, 1, 1); present_drain();
      int pw = 0, ph = 0;
      uint8_t *px = read_texture(canvas, &pw, &ph);
      CHECK(px != NULL && pw == 560 && ph == 520);
      int max_diag_diff = 0;
      if (px) {
        // Sample pairs 2pt apart across the top-left diagonal d in [24, 96]pt
        for (int d = 24; d <= 96; d += 8) {
          int x1 = (20 + d + 1) * 2, y1 = (20 + d - 1) * 2;
          int x2 = (20 + d - 1) * 2, y2 = (20 + d + 1) * 2;
          uint8_t *p1 = px + (y1 * pw + x1) * 4;
          uint8_t *p2 = px + (y2 * pw + x2) * 4;
          for (int c = 0; c < 3; c++) {
            int df = abs((int)p1[c] - (int)p2[c]);
            if (df > max_diag_diff) max_diag_diff = df;
          }
        }
        CHECK(max_diag_diff <= 14);
        free(px);
      }
      mb_render_set_size(400, 300, 2);
      if (failed == f0) {
        printf("apple_render_veil_test: convex_dome_rect_no_diagonal_seam ok (240x220 r=16 max_diag_diff=%d/255)\n", max_diag_diff);
      }
    }

    // Wide capsule (186x44, r=22) with medial-spine convex-dome refraction (bezel=-24, refraction=16):
    // 1) A horizontal color boundary across the vertical midline (x=120 +/- 2pt and [90..150]pt) must stay
    //    straight with < 1pt V-kink (<= 2px @ 2x) — catches pure-radial center V-creases.
    // 2) A vertical color boundary on the straight midsection (x=96pt, y in [36..64]pt) must stay straight
    //    with < 1pt horizontal bow (<= 2px @ 2x) — catches pure-radial barrel distortion.
    {
      int f0 = failed;
      mb_render_set_size(240, 100, 2);
      int max_h_kink_px = 0, max_v_bow_px = 0;
      for (int pass = 0; pass < 2; pass++) {
        float a[3 * MB_INST];
        if (pass == 0) {
          // Horizontal red/blue boundary at y=36pt (14pt above capsule horizontal spine y=50pt)
          rect_at(a + 0 * MB_INST, 0, 0, 240, 36, 0, 1.0f, 0.0f, 0.0f, 0);
          rect_at(a + 1 * MB_INST, 0, 36, 240, 64, 0, 0.0f, 0.0f, 1.0f, 0);
        } else {
          // Vertical red/blue boundary at x=96pt (24pt left of center on the straight midsection)
          rect_at(a + 0 * MB_INST, 0, 0, 96, 100, 0, 1.0f, 0.0f, 0.0f, 0);
          rect_at(a + 1 * MB_INST, 96, 0, 144, 100, 0, 0.0f, 0.0f, 1.0f, 0);
        }
        rect_at(a + 2 * MB_INST, 27, 28, 186, 44, 6, 1.0f, 1.0f, 1.0f, -1);
        a[2 * MB_INST + 4] = 22.0f;
        a[2 * MB_INST + 6] = 1.0f;
        a[2 * MB_INST + 7] = 0.0f;
        a[2 * MB_INST + 11] = 48.0f / 255.0f;
        a[2 * MB_INST + 12] = 0.5f;
        a[2 * MB_INST + 13] = -24.0f;
        a[2 * MB_INST + 14] = 0.0f;
        a[2 * MB_INST + 15] = 1.0f;
        a[2 * MB_INST + 21] = 16.0f;
        a[2 * MB_INST + 22] = 0.0f;
        a[2 * MB_INST + 23] = 0.0f;
        a[2 * MB_INST + 36] = 22.0f; a[2 * MB_INST + 37] = 22.0f;
        a[2 * MB_INST + 38] = 22.0f; a[2 * MB_INST + 39] = 22.0f;
        glass_forget(); shown_ok = 0; canvas_ok = 0;
        mb_host_render_dirty(0, 0, 240, 100);
        mb_render_present(a, 3, 1, 1, 1); present_drain();
        int pw = 0, ph = 0;
        uint8_t *px = read_texture(canvas, &pw, &ph);
        CHECK(px != NULL && pw == 480 && ph == 200);
        if (px) {
          if (pass == 0) {
            int min_y = 9999, max_y = -1;
            int xs[5] = { 90, 118, 120, 122, 150 };
            for (int i = 0; i < 5; i++) {
              int xpx = xs[i] * 2;
              int edge_y = -1;
              for (int ypx = 60; ypx <= 130; ypx++) {
                uint8_t *p = px + (ypx * pw + xpx) * 4;
                if (p[0] > p[2]) { edge_y = ypx; break; }
              }
              CHECK(edge_y >= 60);
              if (edge_y < min_y) min_y = edge_y;
              if (edge_y > max_y) max_y = edge_y;
            }
            max_h_kink_px = max_y - min_y;
            CHECK(max_h_kink_px <= 2);
          } else {
            int min_x = 9999, max_x = -1;
            int ys[5] = { 36, 43, 50, 57, 64 };
            for (int i = 0; i < 5; i++) {
              int ypx = ys[i] * 2;
              int edge_x = -1;
              for (int xpx = 140; xpx <= 240; xpx++) {
                uint8_t *p = px + (ypx * pw + xpx) * 4;
                if (p[0] > p[2]) { edge_x = xpx; break; }
              }
              CHECK(edge_x >= 140);
              if (edge_x < min_x) min_x = edge_x;
              if (edge_x > max_x) max_x = edge_x;
            }
            max_v_bow_px = max_x - min_x;
            CHECK(max_v_bow_px <= 2);
          }
          free(px);
        }
      }
      mb_render_set_size(400, 300, 2);
      if (failed == f0) {
        printf("apple_render_veil_test: convex_dome_wide_capsule_no_kink ok (186x44 h_kink=%dpx v_bow=%dpx @2x)\n",
               max_h_kink_px, max_v_bow_px);
      }
    }

    test_display_stream();
    test_display_stream_kept();
    test_display_stream_refilter();

    // Display backdrop GPU upload path: mb_render_layer_upload_bgra (tight & padded stride) ->
    // mb_host_layer_read_rgba channel parity + mb_render_set_layer_destroy_hook on mb_host_layer_destroy.
    {
      int f0 = failed;
      const int32_t ULID = 4000777;
      test_layer_destroy_hook_calls = 0;
      test_layer_destroy_hook_last_id = 0;
      mb_render_set_layer_destroy_hook(test_on_layer_destroy);
      // Destroying an uncreated layer_id still fires the destroy hook (cancels first-capture races).
      mb_host_layer_destroy(ULID);
      CHECK(test_layer_destroy_hook_calls == 1 && test_layer_destroy_hook_last_id == ULID);

      // Padded stride (2x2 BGRA with stride=12): top-left=(B=10,G=20,R=240,A=255), top-right=(B=230,G=30,R=15,A=255),
      // bottom-left=(B=40,G=220,R=50,A=255), bottom-right=(B=200,G=190,R=180,A=255).
      uint8_t src[2 * 12];
      memset(src, 0xAB, sizeof src);
      src[0] = 10; src[1] = 20; src[2] = 240; src[3] = 255;
      src[4] = 230; src[5] = 30; src[6] = 15; src[7] = 255;
      src[12] = 40; src[13] = 220; src[14] = 50; src[15] = 255;
      src[16] = 200; src[17] = 190; src[18] = 180; src[19] = 255;
      CHECK(mb_render_layer_upload_bgra(ULID, 2, 2, src, 12) == 1);
      CHECK(mb_render_layer_upload_bgra(0, 2, 2, src, 12) == 0);
      CHECK(mb_render_layer_upload_bgra(ULID, 2, 2, src, 4) == 0);  // row_bytes < pw * 4 rejected

      uint8_t rgba[2 * 2 * 4] = {0};
      CHECK(mb_host_layer_read_rgba(ULID, rgba, (int32_t)sizeof rgba) == (int32_t)sizeof rgba);
      // RGBA readback must match R,G,B,A in exact top-down order.
      CHECK(rgba[0] == 240 && rgba[1] == 20 && rgba[2] == 10 && rgba[3] == 255);
      CHECK(rgba[4] == 15 && rgba[5] == 30 && rgba[6] == 230 && rgba[7] == 255);
      CHECK(rgba[8] == 50 && rgba[9] == 220 && rgba[10] == 40 && rgba[11] == 255);
      CHECK(rgba[12] == 180 && rgba[13] == 190 && rgba[14] == 200 && rgba[15] == 255);

      mb_host_layer_destroy(ULID);
      CHECK(test_layer_destroy_hook_calls == 2 && test_layer_destroy_hook_last_id == ULID);
      mb_render_set_layer_destroy_hook(NULL);
      if (failed == f0) {
        printf("apple_render_veil_test: layer_upload_bgra ok\n");
      }
    }

    // mb_host_layer_upload_rgba: top-down tightly packed premultiplied RGBA in, the same bytes back out of
    // mb_host_layer_read_rgba (row and channel order, 8-bit alpha kept), resize, guards.
    {
      int f0 = failed;
      const int32_t RLID = 4000778;
      // top-left red, top-right green, bottom-left half-transparent blue (premultiplied), bottom-right clear
      const uint8_t quad[16] = {255, 0, 0, 255, 0, 255, 0, 255, 0, 0, 128, 128, 0, 0, 0, 0};
      CHECK(mb_host_layer_upload_rgba(0, 2, 2, quad, 16) == 0);
      CHECK(mb_host_layer_upload_rgba(RLID, 0, 2, quad, 16) == 0);
      CHECK(mb_host_layer_upload_rgba(RLID, 2, 2, quad, 15) == 0);
      CHECK(mb_host_layer_upload_rgba(RLID, 2, 2, NULL, 16) == 0);
      CHECK(mb_host_layer_upload_rgba(RLID, 16385, 1, quad, 16) == 0);
      CHECK(mb_host_layer_upload_rgba(RLID, 2, 2, quad, 16) == 1);
      uint8_t back[16] = {0};
      CHECK(mb_host_layer_read_rgba(RLID, back, (int32_t)sizeof back) == (int32_t)sizeof back);
      CHECK(memcmp(back, quad, sizeof quad) == 0);
      // a resize whose new texture cannot be made returns 0 and leaves the 2x2 layer's pixels as they were
      const uint8_t wide[12] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12};
      mb_test_fail_alloc = 1;
      CHECK(mb_host_layer_upload_rgba(RLID, 3, 1, wide, 12) == 0);
      mb_test_fail_alloc = 0;
      memset(back, 0, sizeof back);
      CHECK(mb_host_layer_read_rgba(RLID, back, (int32_t)sizeof back) == (int32_t)sizeof back);
      CHECK(memcmp(back, quad, sizeof quad) == 0);
      const uint8_t row3[12] = {10, 20, 30, 40, 0, 0, 128, 128, 200, 100, 50, 255};
      CHECK(mb_host_layer_upload_rgba(RLID, 3, 1, row3, 12) == 1);
      CHECK(mb_host_layer_read_rgba(RLID, back, 8) == 0);
      CHECK(mb_host_layer_read_rgba(RLID, back, 12) == 12);
      CHECK(memcmp(back, row3, sizeof row3) == 0);
      mb_host_layer_destroy(RLID);
      CHECK(mb_host_layer_read_rgba(RLID, back, 12) == 0);
      if (failed == f0) {
        printf("apple_render_veil_test: layer_upload_rgba ok\n");
      }
    }
  }
  if (failed) dump_test_why("apple_render_veil_test");
  else printf("apple_render_veil_test: OK\n");
  return failed ? 1 : 0;
}
