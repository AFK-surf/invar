// Metal renderer, a group header's rounded clip in frames drawn in part: a frame that draws only what was said to
// differ from the frame before (a finite part, smaller than the target) leaves the target the pixels of the same
// frame drawn whole from nothing, flat, none of them a header's.
//   cc -Wall -Werror -O2 -fobjc-arc -Ipackages/host/compat -Ipackages/host/native \
//     packages/host/tests/apple_render_group_clip_test.m \
//     -framework Foundation -framework QuartzCore -framework Metal -framework CoreGraphics -framework ImageIO -lz \
//     -o target/apple_render_group_clip_test && target/apple_render_group_clip_test
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
#define MB_RENDER_TEST_HOOKS 1
#import "apple_render.m"
#pragma clang diagnostic pop

id<MTLTexture> mb_image_texture(int iid) { (void)iid; return nil; }
id<MTLTexture> mb_stream_texture(int sid) { (void)sid; return nil; }
int mb_views_take_moved(void) { return 0; }
int mb_views_frost(int n, const double *frosts) { (void)n, (void)frosts; return 0; }
int mb_views_count(void) { return 0; }
void mb_views_draw_under(CGContextRef ctx, double scale) { (void)ctx, (void)scale; }
void mb_text_set_scale(double scale) { (void)scale; }
void mb_text_flush_ahead(void) {}
void mb_host_gpu_failed(void) {}

static int failed;

#define CHECK(c)                                                      \
  do {                                                                \
    if (!(c)) {                                                       \
      fprintf(stderr, "%s:%d: failed: %s\n", __FILE__, __LINE__, #c); \
      failed++;                                                       \
    }                                                                 \
  } while (0)

// The window: 200 x 160 points at two pixels a point; the viewport a rounded box 10 in from each side.
#define GC_W 200.0
#define GC_H 160.0
#define GC_PW 400
#define GC_PH 320
static const double gc_ground[3] = {0.96, 0.96, 0.96};

// A rect, in no clip (`cw` 1e9) or cut to (0, 0)-(cw, ch).
static void rect_at(float *d, float x, float y, float w, float h, float r, float g, float b, float cw, float ch) {
  memset(d, 0, MB_INST * sizeof(float));
  d[0] = x;
  d[1] = y;
  d[2] = w;
  d[3] = h;
  d[8] = r;
  d[9] = g;
  d[10] = b;
  d[11] = 1.0f;
  d[18] = cw;
  d[19] = ch;
}

// Instance `d` cut to the viewport, its corners `radius` round and `smooth` smooth.
static void in_viewport(float *d, float radius, float smooth) {
  d[16] = 10.0f;
  d[17] = 10.0f;
  d[18] = 190.0f;
  d[19] = 150.0f;
  for (int j = 0; j < 4; j++) {
    d[24 + j] = radius;
    d[28 + j] = smooth;
  }
}

// A header of group `id`'s `n` instances moved down `dy`, cut to the viewport; the room after it unwritten.
static void head_at(float *d, int id, int n, float dy, float radius, float smooth) {
  memset(d, 0, (size_t)n * MB_INST * sizeof(float));
  d[1] = dy;
  d[5] = 13.0f;
  d[12] = (float)id;
  d[14] = (float)n;
  in_viewport(d, radius, smooth);
}

// The frame drawn into the offscreen target as a window's is and the target read back (BGRA, GC_PW x GC_PH): whole
// from nothing (`part` NULL: the target said to hold no frame), or only the part said (points: x, y, w, h), which
// must be one scissor smaller than the target. NULL where it could not be read.
static uint8_t *drawn(const float *inst, int count, const double *part) {
  if (part) {
    CHECK(off_ok == 1);
    mb_host_render_dirty(part[0], part[1], part[2], part[3]);
    // (the scissor the frame is about to be drawn in: the renderer's own, of what was just said)
    MBDirty said = rw->said;
    MTLScissorRect rects[MB_PARTS];
    int n = take_parts(&said, GC_PW, GC_PH, off_ok, rects);
    CHECK(n == 1);
    if (n == 1) {
      CHECK(rects[0].width > 0 && rects[0].height > 0);
      CHECK(rects[0].width * rects[0].height < (NSUInteger)GC_PW * GC_PH);
      CHECK(rects[0].width < GC_PW && rects[0].height < GC_PH);
    }
  } else {
    off_ok = 0;
    mb_host_render_dirty(0, 0, -1, -1);
  }
  double ms[2] = {0, 0};
  mb_render_draw_timed(inst, count, gc_ground[0], gc_ground[1], gc_ground[2], ms);
  int w = 0, h = 0;
  uint8_t *px = read_texture(off_target, &w, &h);
  CHECK(px != NULL && w == GC_PW && h == GC_PH);
  if (px && (w != GC_PW || h != GC_PH)) {
    free(px);
    px = NULL;
  }
  return px;
}

// How many pixels of two targets read back differ (all of them where either could not be read).
static int apart(const uint8_t *a, const uint8_t *b) {
  if (!a || !b) return GC_PW * GC_PH;
  int n = 0;
  for (int p = 0; p < GC_PW * GC_PH; p++)
    if (memcmp(a + 4 * p, b + 4 * p, 4) != 0) n++;
  return n;
}

// Four rows of a list kept as one group under a rounded viewport, scrolled: each frame after the first draws only
// the viewport's box, where the rows were and where they are.
static void test_rounded_group_moves_in_part(void) {
  static const float cols[4][3] = {{0.85f, 0.25f, 0.20f}, {0.20f, 0.65f, 0.30f}, {0.20f, 0.45f, 0.90f}, {0.85f, 0.60f, 0.15f}};
  static const double viewport[4] = {10.0, 10.0, 180.0, 140.0};
  float mem[4 * MB_INST];
  double moves[4] = {0, 0, 0, 0};
  for (int i = 0; i < 4; i++) {
    rect_at(mem + i * MB_INST, 10.0f, 10.0f + i * 42.0f, 180.0f, 34.0f, cols[i][0], cols[i][1], cols[i][2], 1e9f, 1e9f);
    mem[i * MB_INST + 16] = -1e9f;
    mem[i * MB_INST + 17] = -1e9f;
  }
  mb_host_group_set(9201, mem, moves, 4);
  // (scrolled to each in turn, the first drawn whole; off the pixel grid, and back)
  static const float dys[4] = {0.0f, -23.5f, -8.0f, -41.25f};
  uint8_t *before = NULL;
  for (int k = 0; k < 4; k++) {
    float head[4 * MB_INST];
    head_at(head, 9201, 4, dys[k], 26.0f, 0.6f);
    uint8_t *kept = drawn(head, 4, k == 0 ? NULL : viewport);
    // The same rows drawn flat, each cut to the viewport itself, whole from nothing.
    float flat[4 * MB_INST];
    for (int i = 0; i < 4; i++) {
      rect_at(flat + i * MB_INST, 10.0f, 10.0f + i * 42.0f + dys[k], 180.0f, 34.0f, cols[i][0], cols[i][1], cols[i][2], 190.0f, 150.0f);
      in_viewport(flat + i * MB_INST, 26.0f, 0.6f);
    }
    uint8_t *cold = drawn(flat, 4, NULL);
    int differ = apart(kept, cold);
    if (differ) fprintf(stderr, "rounded group at %.2f: %d pixels not the flat frame's\n", dys[k], differ);
    CHECK(differ == 0);
    // (and it moved: a frame drawn in part that drew nothing would be the frame before)
    if (before) CHECK(apart(before, cold) > 2000);
    // (the corner of the viewport is clear of the rows: 11 points in is outside a corner 26 round)
    if (kept) {
      const uint8_t *corner = kept + (22 * GC_PW + 22) * 4;
      CHECK(corner[0] > 240 && corner[1] > 240 && corner[2] > 240);
    }
    free(before);
    before = cold;
    free(kept);
    // The target holds the flat frame now: the group's frame over it again, whole, for the next to be drawn in part.
    uint8_t *again = drawn(head, 4, NULL);
    CHECK(apart(again, before) == 0);
    free(again);
  }
  free(before);
  mb_host_group_drop(9201);
}

// A list kept as one group while a sticky badge rides with it, then drawn flat in the frame the badge stops at its
// top, then kept again once its holder's foot pushes it on: each of the two changes drawn in part.
static void test_sticky_fallback_in_part(void) {
  static const double viewport[4] = {10.0, 10.0, 180.0, 140.0};
  float mem[3 * MB_INST];
  double moves[3] = {0, 0, 0};
  rect_at(mem + 0 * MB_INST, 18.0f, 20.0f, 40.0f, 24.0f, 0.15f, 0.75f, 0.35f, 1e9f, 1e9f);
  rect_at(mem + 1 * MB_INST, 66.0f, 20.0f, 116.0f, 100.0f, 0.90f, 0.50f, 0.15f, 1e9f, 1e9f);
  rect_at(mem + 2 * MB_INST, 18.0f, 128.0f, 164.0f, 36.0f, 0.25f, 0.45f, 0.88f, 1e9f, 1e9f);
  for (int i = 0; i < 3; i++) {
    mem[i * MB_INST + 16] = -1e9f;
    mem[i * MB_INST + 17] = -1e9f;
  }
  mb_host_group_set(9203, mem, moves, 3);

  // A: scrolled 4, the badge at 16, under its top of 14: the group, whole.
  float head[3 * MB_INST];
  head_at(head, 9203, 3, -4.0f, 20.0f, 0.0f);
  uint8_t *a = drawn(head, 3, NULL);

  // B: scrolled 24, the badge held at 14: flat, in part.
  float flat_b[3 * MB_INST];
  rect_at(flat_b + 0 * MB_INST, 18.0f, 14.0f, 40.0f, 24.0f, 0.15f, 0.75f, 0.35f, 190.0f, 150.0f);
  rect_at(flat_b + 1 * MB_INST, 66.0f, -4.0f, 116.0f, 100.0f, 0.90f, 0.50f, 0.15f, 190.0f, 150.0f);
  rect_at(flat_b + 2 * MB_INST, 18.0f, 104.0f, 164.0f, 36.0f, 0.25f, 0.45f, 0.88f, 190.0f, 150.0f);
  for (int i = 0; i < 3; i++) in_viewport(flat_b + i * MB_INST, 20.0f, 0.0f);
  uint8_t *b = drawn(flat_b, 3, viewport);
  uint8_t *b_cold = drawn(flat_b, 3, NULL);
  int differ = apart(b, b_cold);
  if (differ) fprintf(stderr, "sticky fallback: %d pixels not the flat frame's drawn whole\n", differ);
  CHECK(differ == 0);
  CHECK(apart(a, b_cold) > 2000);
  // (the group moved as far with the badge riding on is another picture: the badge 10 higher)
  head_at(head, 9203, 3, -24.0f, 20.0f, 0.0f);
  uint8_t *stale = drawn(head, 3, NULL);
  CHECK(apart(stale, b_cold) > 200);
  free(stale);

  // C: scrolled 110, the card's foot (at 120) pushing the badge up to -14: kept again, a group of the three as they
  // lie now, drawn in part over B.
  free(drawn(flat_b, 3, NULL));
  mem[0 * MB_INST + 1] = 96.0f;
  mb_host_group_set(9203, mem, moves, 3);
  head_at(head, 9203, 3, -110.0f, 20.0f, 0.0f);
  uint8_t *c = drawn(head, 3, viewport);
  float flat_c[3 * MB_INST];
  rect_at(flat_c + 0 * MB_INST, 18.0f, -14.0f, 40.0f, 24.0f, 0.15f, 0.75f, 0.35f, 190.0f, 150.0f);
  rect_at(flat_c + 1 * MB_INST, 66.0f, -90.0f, 116.0f, 100.0f, 0.90f, 0.50f, 0.15f, 190.0f, 150.0f);
  rect_at(flat_c + 2 * MB_INST, 18.0f, 18.0f, 164.0f, 36.0f, 0.25f, 0.45f, 0.88f, 190.0f, 150.0f);
  for (int i = 0; i < 3; i++) in_viewport(flat_c + i * MB_INST, 20.0f, 0.0f);
  uint8_t *c_cold = drawn(flat_c, 3, NULL);
  differ = apart(c, c_cold);
  if (differ) fprintf(stderr, "sticky kept again: %d pixels not the flat frame's drawn whole\n", differ);
  CHECK(differ == 0);
  CHECK(apart(b_cold, c_cold) > 2000);

  free(a);
  free(b);
  free(b_cold);
  free(c);
  free(c_cold);
  mb_host_group_drop(9203);
}

int main(void) {
  @autoreleasepool {
    if (!MTLCreateSystemDefaultDevice()) {
      printf("apple_render_group_clip_test: skipped (no Metal device)\n");
      return 0;
    }
    CAMetalLayer *layer = [CAMetalLayer layer];
    mb_render_init(layer);
    mb_render_set_size(GC_W, GC_H, 2.0);
    layer.allowsNextDrawableTimeout = NO;
    inflight_wait_frame_ms = 10000;
    inflight_wait_atlas_ms = 10000;
    // (the offscreen target of window 1, kept across frames as a window's canvas is: window 0's layer left alone)
    mb_render_use(1);
    CHECK(mb_render_init_offscreen(GC_W, GC_H, 2.0) == 1);

    test_rounded_group_moves_in_part();
    test_sticky_fallback_in_part();

    mb_render_use(0);
    if (failed) {
      fprintf(stderr, "apple_render_group_clip_test: %d failed\n", failed);
      return 1;
    }
    printf("apple_render_group_clip_test: OK\n");
    return 0;
  }
}
