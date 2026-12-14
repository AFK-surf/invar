// Metal renderer glyph-atlas overwrite synchronization & cache invalidation regression test:
//   cc -Wall -Werror -O2 -fobjc-arc -Ipackages/host/compat -Ipackages/host/native \
//     packages/host/tests/apple_render_atlas_test.m \
//     -framework Foundation -framework QuartzCore -framework Metal -framework CoreGraphics -framework ImageIO -lz \
//     -o target/apple_render_atlas_test && target/apple_render_atlas_test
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

static void glyph_at(float *d, float x, float y, float w, float h, float u, float v, float gw, float gh,
                     float r, float g, float b) {
  memset(d, 0, MB_INST * sizeof(float));
  d[0] = x;
  d[1] = y;
  d[2] = w;
  d[3] = h;
  d[5] = 1.0f;  // mono glyph
  d[8] = r;
  d[9] = g;
  d[10] = b;
  d[11] = 1.0f;
  d[12] = u;
  d[13] = v;
  d[14] = gw;
  d[15] = gh;
  d[16] = 0.0f;
  d[17] = 0.0f;
  d[18] = 200.0f;
  d[19] = 200.0f;
}

static void check_glyph_pixels(int count) {
  int w, h;
  uint8_t *px = read_texture(off_target, &w, &h);
  CHECK(px && w == 200 && h == 200);
  if (px && w == 200 && h == 200) {
    const uint8_t bgra[4][4] = {{255, 255, 255, 255}, {0, 0, 255, 255}, {0, 255, 0, 255}, {0, 0, 255, 255}};
    const uint8_t black[4] = {0, 0, 0, 255};
    for (int i = 0; i < 4; i++) CHECK(!memcmp(px + (28 * w + 32 + 20 * i) * 4, i < count ? bgra[i] : black, 4));
  }
  free(px);
}

// A glyph ending at the small texture's edge and one crossing it, on each atlas.
// Keep the original glyphs through promotion and sample all four again after giving the textures back.
static void check_first_page(void) {
  CHECK(mb_host_atlas_initial_size(0) == atlas_initial_side(MB_ATLAS_SIDE, 1));
  CHECK(mb_host_atlas_initial_size(1) == atlas_initial_side(MB_ATLAS_COLOR_SIDE, 1));
#if TARGET_OS_OSX
  CHECK(mb_host_atlas_initial_size(0) == 2048 && mb_host_atlas_initial_size(1) == 512);
#else
  CHECK(mb_host_atlas_initial_size(0) == MB_ATLAS_SIDE && mb_host_atlas_initial_size(1) == MB_ATLAS_COLOR_SIDE);
#endif
  uint8_t white[16 * 16], red[16 * 16 * 4];
  memset(white, 255, sizeof white);
  for (int i = 0; i < 16 * 16; i++) {
    red[i * 4] = red[i * 4 + 3] = 255;
    red[i * 4 + 1] = red[i * 4 + 2] = 0;
  }
  float g[4 * MB_INST];
  glyph_at(g, 20, 20, 16, 16, 2032, 2032, 16, 16, 1, 1, 1);
  glyph_at(g + MB_INST, 40, 20, 16, 16, MB_ATLAS_COLOR_U + 496, 496, 16, 16, 1, 1, 1);
  glyph_at(g + 2 * MB_INST, 60, 20, 16, 16, 2040, 0, 16, 16, 0, 1, 0);
  glyph_at(g + 3 * MB_INST, 80, 20, 16, 16, MB_ATLAS_COLOR_U, 504, 16, 16, 1, 1, 1);
  g[MB_INST + 5] = g[3 * MB_INST + 5] = 3;
  double ms[2];
  CHECK(mb_atlas_upload(0, 2032, 2032, 16, 16, white));
  CHECK(mb_atlas_upload(1, 496, 496, 16, 16, red));
  mb_render_draw_timed(g, 2, 0, 0, 0, ms);
  CHECK(atlas.width == 2048 && atlas.height == 2048);
  CHECK(catlas.width == 512 && catlas.height == 512);
  check_glyph_pixels(2);
  uint64_t before = atlas_seq;
  mb_test_fail_alloc = 2;
  CHECK(!mb_atlas_upload(0, 2040, 0, 16, 16, white));
  CHECK(!mb_atlas_upload(1, 0, 504, 16, 16, red));
  CHECK(mb_test_fail_alloc == 0);
  mb_test_fail_alloc = 0;
  // Even with memory available again, no repeated allocations within the failed frame.
  CHECK(!mb_atlas_upload(0, 2040, 0, 16, 16, white));
  CHECK(atlas_seq == before);
  float saved[4 * MB_INST];
  memcpy(saved, g, sizeof g);
  mb_render_draw_timed(g, 4, 0, 0, 0, ms);
  CHECK(!memcmp(saved, g, sizeof g));
  CHECK(last_count == 4 && last_inst[2 * MB_INST + 5] == 0 && last_inst[3 * MB_INST + 5] == 0);
  check_glyph_pixels(2);
  // Retry with the identical stream, now with both uploads accepted.
  CHECK(mb_atlas_upload(0, 2040, 0, 16, 16, white));
  CHECK(mb_atlas_upload(1, 0, 504, 16, 16, red));
  CHECK(atlas_flush(before, 0));
  CHECK(atlas.width == 2048 && catlas.width == 512);
  mb_render_draw_timed(g, 4, 0, 0, 0, ms);
  CHECK(atlas.width == 4096 && atlas.arrayLength == 1);
  CHECK(catlas.width == 1024 && catlas.arrayLength == 1);
  check_glyph_pixels(4);
  int w, h, fw, fh;
  uint8_t *drawn = read_texture(off_target, &w, &h);
  uint8_t *full = mb_render_read(g, 4, 0, 0, 0, &fw, &fh);
  CHECK(drawn && full && fw == w && fh == h && !memcmp(drawn, full, (size_t)w * h * 4));
  free(drawn);
  free(full);
}

// The same four glyphs whether growth happens once, twice, or on opposite sides of a
// frame boundary. A byte on the intermediate texture reveals whether it was used.
enum Growth { Direct, Together, SeparateFrames, Overwrite, Shrink };

static void check_growth(enum Growth mode) {
  present_drain();
  atlas_give_back();
  uint8_t white[16 * 16], red[16 * 16 * 4] = {0};
  memset(white, 255, sizeof white);
  for (int i = 0; i < 16 * 16; i++) red[4 * i] = red[4 * i + 3] = 255;
  CHECK(mb_atlas_upload(0, 0, 0, 16, 16, white));
  CHECK(mb_atlas_upload(1, 0, 0, 16, 16, red));
  CHECK(atlas_flush(UINT64_MAX, 0));
  CHECK(atlas.width == 2048 && catlas.width == 512);
  CHECK(mb_atlas_upload(0, 2040, 0, 16, 16, white));
  id<MTLTexture> middle = nil;
  MTLRegion pixel = MTLRegionMake2D(0, 0, 1, 1);
  uint8_t marker = 37;
  if (mode != Direct) {
    CHECK(mb_host_atlas_pages(0, 2));
    middle = (__bridge id<MTLTexture>)atlas_puts[atlas_puts_n - 1].tex;
    [middle replaceRegion:pixel mipmapLevel:0 slice:1 withBytes:&marker bytesPerRow:1 bytesPerImage:0];
    CHECK(mb_atlas_upload(0, 0, MB_ATLAS_SIDE, 16, 16, white));
  }
  CHECK(mb_atlas_upload(1, 0, 504, 16, 16, red));
  uint64_t cut = atlas_seq;
  if (mode == Overwrite) CHECK(mb_atlas_upload(1, 0, 0, 16, 16, red));
  // Keep the shrink's asynchronous kick behind this synchronous flush.
  if (mode == Shrink) {
    dispatch_suspend(present_q);
    CHECK(mb_host_atlas_pages(0, 1));
  }
  CHECK(mb_host_atlas_pages(0, 4));
  if (mode == Direct || mode == Shrink) CHECK(mb_atlas_upload(0, 0, MB_ATLAS_SIDE, 16, 16, white));
  CHECK(mb_atlas_upload(0, 0, 3 * MB_ATLAS_SIDE, 16, 16, white));
  if (mode == SeparateFrames) {
    CHECK(atlas_flush(cut, 0));
    CHECK(atlas == middle && atlas.arrayLength == 2 && atlas_ops_owed == 1);
    CHECK(atlas_puts[atlas_puts_head].seq == cut + 1);
  }
  CHECK(atlas_flush(UINT64_MAX, 0));
  if (mode == Shrink) {
    dispatch_resume(present_q);
    present_drain();
  }
  CHECK(atlas.arrayLength == 4 && catlas.arrayLength == 1 && catlas.width == 1024);
  CHECK(atlas_ops_owed == 0 && atlas_puts_head == atlas_puts_n);
  if (middle) {
    uint8_t value = 0;
    [middle getBytes:&value bytesPerRow:1 bytesPerImage:0 fromRegion:pixel mipmapLevel:0 slice:1];
    CHECK(value == (mode == Together ? marker : 255));
  }
  float g[4 * MB_INST];
  glyph_at(g, 20, 20, 16, 16, 0, 0, 16, 16, 1, 1, 1);
  glyph_at(g + MB_INST, 40, 20, 16, 16, MB_ATLAS_COLOR_U, 504, 16, 16, 1, 1, 1);
  g[MB_INST + 5] = 3;
  glyph_at(g + 2 * MB_INST, 60, 20, 16, 16, 0, MB_ATLAS_SIDE, 16, 16, 0, 1, 0);
  glyph_at(g + 3 * MB_INST, 80, 20, 16, 16, 0, 3 * MB_ATLAS_SIDE, 16, 16, 1, 0, 0);
  double ms[2];
  mb_render_draw_timed(g, 4, 0, 0, 0, ms);
  check_glyph_pixels(4);
  glyph_at(g, 20, 20, 16, 16, 2040, 0, 16, 16, 1, 1, 1);
  g[MB_INST + 13] = 0;
  mb_render_draw_timed(g, 4, 0, 0, 0, ms);
  check_glyph_pixels(4);
  CHECK(mb_host_atlas_pages(0, 1));
  present_drain();
}

// The colour glyphs' atlas made only as the first colour glyph is put in or its pages are asked for: given back, words
// put in and drawn make the words' alone, a colour glyph drawn from none yet draws what an empty page would (nothing,
// the clear stand-in), and the first colour glyph put in makes it at its first size, drawn as any frame reads it.
static void check_lazy_colour_atlas(void) {
  present_drain();
  atlas_give_back();
  CHECK(!atlas && !catlas);
  CHECK(stand_catlas && stand_catlas.textureType == MTLTextureType2DArray && stand_catlas.width == 1 &&
        stand_catlas.arrayLength == 1);
  mb_render_use(1);
  uint8_t white[16 * 16], red[16 * 16 * 4] = {0};
  memset(white, 255, sizeof white);
  for (int i = 0; i < 16 * 16; i++) red[4 * i] = red[4 * i + 3] = 255;
  float g[2 * MB_INST];
  glyph_at(g, 20, 20, 16, 16, 0, 0, 16, 16, 1, 1, 1);
  glyph_at(g + MB_INST, 40, 20, 16, 16, MB_ATLAS_COLOR_U, 0, 16, 16, 1, 1, 1);
  g[MB_INST + 5] = 3;
  double ms[2];
  int w = 0, h = 0, w2 = 0, h2 = 0, fw = 0, fh = 0;
  CHECK(mb_atlas_upload(0, 0, 0, 16, 16, white));
  mb_render_draw_timed(g, 1, 0, 0, 0, ms);
  CHECK(atlas != nil && catlas == nil && mb_render_atlas_pages_held(1) == 0);
  uint8_t *words = read_texture(off_target, &w, &h);
  mb_render_draw_timed(g, 2, 0, 0, 0, ms);
  CHECK(catlas == nil);
  uint8_t *none = read_texture(off_target, &w2, &h2);
  CHECK(words && none && w == 200 && h == 200 && w2 == w && h2 == h && !memcmp(words, none, (size_t)w * h * 4));
  const uint8_t lit[4] = {255, 255, 255, 255}, black[4] = {0, 0, 0, 255}, bgra_red[4] = {0, 0, 255, 255};
  if (none && w2 == 200 && h2 == 200)
    CHECK(!memcmp(none + (28 * w2 + 32) * 4, lit, 4) && !memcmp(none + (28 * w2 + 52) * 4, black, 4));
  free(words);
  free(none);
  CHECK(mb_atlas_upload(1, 0, 0, 16, 16, red));
  CHECK(catlas == nil);
  mb_render_draw_timed(g, 2, 0, 0, 0, ms);
  CHECK(catlas != nil && (int)catlas.width == mb_host_atlas_initial_size(1) && catlas.arrayLength == 1);
  CHECK(mb_render_atlas_pages_held(1) == 1);
  uint8_t *drawn = read_texture(off_target, &w, &h);
  uint8_t *full = mb_render_read(g, 2, 0, 0, 0, &fw, &fh);
  CHECK(drawn && full && w == 200 && h == 200 && fw == w && fh == h && !memcmp(drawn, full, (size_t)w * h * 4));
  if (drawn && w == 200 && h == 200)
    CHECK(!memcmp(drawn + (28 * w + 32) * 4, lit, 4) && !memcmp(drawn + (28 * w + 52) * 4, bgra_red, 4));
  free(drawn);
  free(full);
  // (its pages asked for before any colour glyph: made at once as the queue puts them in)
  if (mb_host_atlas_pages_most(1) >= 2) {
    present_drain();
    atlas_give_back();
    CHECK(!catlas);
    CHECK(mb_host_atlas_pages(1, 2));
    CHECK(atlas_flush(UINT64_MAX, 0));
    CHECK(catlas != nil && catlas.arrayLength == 2 && (int)catlas.width == MB_ATLAS_COLOR_SIDE);
    CHECK(mb_host_atlas_pages(1, 1));
    CHECK(atlas_flush(UINT64_MAX, 0));
    present_drain();
  }
  mb_render_use(0);
}

static void check_kind11_linear_gradient(void) {
  uint8_t a8[32 * 32];
  memset(a8, 255, sizeof a8);
  CHECK(mb_atlas_upload(0, 128, 128, 32, 32, a8));
  float inst[3 * MB_INST];
  // 0: solid red kind 11 (regression: must stay solid red)
  glyph_at(inst, 10, 10, 32, 32, 128, 128, 32, 32, 1, 0, 0);
  inst[5] = 11.0f;
  // 1: vertical linear gradient kind 11: red -> blue
  glyph_at(inst + MB_INST, 60, 10, 32, 32, 128, 128, 32, 32, 1, 0, 0);
  inst[MB_INST + 5] = 11.0f;
  inst[MB_INST + 20] = 0.0f;
  inst[MB_INST + 21] = 0.0f;
  inst[MB_INST + 22] = 1.0f;
  inst[MB_INST + 23] = 0.0f;
  inst[MB_INST + 36] = 0.0f;
  inst[MB_INST + 37] = 0.0f;
  inst[MB_INST + 38] = 1.0f;
  inst[MB_INST + 39] = 1.0f;
  // 2: vertical linear gradient kind 11: blue (a=1) -> blue (a=0) over white background
  glyph_at(inst + 2 * MB_INST, 110, 10, 32, 32, 128, 128, 32, 32, 0, 0, 1);
  inst[2 * MB_INST + 5] = 11.0f;
  inst[2 * MB_INST + 20] = 0.0f;
  inst[2 * MB_INST + 21] = 0.0f;
  inst[2 * MB_INST + 22] = 1.0f;
  inst[2 * MB_INST + 23] = 0.0f;
  inst[2 * MB_INST + 36] = 0.0f;
  inst[2 * MB_INST + 37] = 0.0f;
  inst[2 * MB_INST + 38] = 1.0f;
  inst[2 * MB_INST + 39] = 0.0f;
  double ms[2];
  mb_render_draw_timed(inst, 3, 1, 1, 1, ms);
  int w, h;
  uint8_t *px = read_texture(off_target, &w, &h);
  CHECK(px && w == 200 && h == 200);
  if (px && w == 200 && h == 200) {
    // Metal off_target is BGRA8
    const uint8_t *solid = px + (26 * w + 26) * 4;
    CHECK(solid[2] > 245 && solid[1] < 10 && solid[0] < 10);
    const uint8_t *g_top = px + (12 * w + 76) * 4;
    const uint8_t *g_mid = px + (26 * w + 76) * 4;
    const uint8_t *g_bot = px + (40 * w + 76) * 4;
    CHECK(g_top[2] > 220 && g_top[1] < 10 && g_top[0] < 35);
    CHECK(g_mid[2] >= 110 && g_mid[2] <= 145 && g_mid[1] < 10 && g_mid[0] >= 110 && g_mid[0] <= 145);
    CHECK(g_bot[2] < 35 && g_bot[1] < 10 && g_bot[0] > 220);
    const uint8_t *f_top = px + (12 * w + 126) * 4;
    const uint8_t *f_mid = px + (26 * w + 126) * 4;
    const uint8_t *f_bot = px + (40 * w + 126) * 4;
    CHECK(f_top[0] > 240 && f_top[2] < 35 && f_top[1] < 35);
    CHECK(f_mid[0] > 240 && f_mid[2] >= 110 && f_mid[2] <= 145 && f_mid[1] >= 110 && f_mid[1] <= 145);
    CHECK(f_bot[0] > 240 && f_bot[2] > 220 && f_bot[1] > 220);
  }
  free(px);
}

int main(void) {
  @autoreleasepool {
    if (!MTLCreateSystemDefaultDevice()) {
      printf("apple_render_atlas_test: skipped (no Metal device)\n");
      return 0;
    }

    CAMetalLayer *layer = [CAMetalLayer layer];
    mb_render_init(layer);
    mb_render_set_size(200.0, 200.0, 1.0);
    // 0. No colour glyph put in yet: no colour atlas, the clear stand-in in its slot.
    CHECK(atlas != nil && catlas == nil && stand_catlas != nil && mb_render_atlas_pages_held(1) == 0);
    // No kind's own pipeline made before a run of it is drawn; a picture read back waits for those it draws (read_of:
    // the same bytes whenever it is read), the rest still not made.
    for (int k = 0; k < MB_KINDS; k++) CHECK(atomic_load(&kpipe_state[k]) == 0 && kpipe[k] == nil);
    {
      float one[MB_INST];
      glyph_at(one, 20.0f, 20.0f, 16.0f, 16.0f, 0.0f, 0.0f, 16.0f, 16.0f, 1.0f, 1.0f, 1.0f);
      int rw0 = 0, rh0 = 0;
      free(mb_render_read(one, 1, 0.0, 0.0, 0.0, &rw0, &rh0));
      CHECK(rw0 == 200 && rh0 == 200);
      CHECK(atomic_load(&kpipe_state[1]) == 2 && kpipe[1] != nil && kind_pipe(mpipe, 1) == kpipe[1]);
      CHECK(atomic_load(&kpipe_state[4]) == 0 && kpipe[4] == nil);
    }
    // Keep drawable acquisition and atlas-overwrite drain deterministic without an attached window
    // under heavily loaded virtualized CI runners (production defaults remain 500ms / 1500ms).
    layer.allowsNextDrawableTimeout = NO;
    inflight_wait_frame_ms = 10000;
    inflight_wait_atlas_ms = 10000;

    // 1. Fresh disjoint uploads must not bump atlas_overwrite_seq or break same_as_shown.
    uint8_t px_a[16 * 16];
    memset(px_a, 255, sizeof px_a);
    mb_atlas_upload(0, 0, 0, 16, 16, px_a);
    CHECK(atomic_load(&atlas_overwrite_seq) == 0);

    float inst[MB_INST];
    glyph_at(inst, 20.0f, 20.0f, 16.0f, 16.0f, 0.0f, 0.0f, 16.0f, 16.0f, 1.0f, 1.0f, 1.0f);
    mb_render_present(inst, 1, 0.0, 0.0, 0.0);
    present_drain();
    CHECK(shown_ok == 1);
    CHECK(rw->shown_atlas_overwrite_seq == 0);
    CHECK(same_as_shown(inst, 1, 0.0, 0.0, 0.0) == 1);

    // Disjoint append on mono atlas and fresh upload on colour atlas: no overwrite bump.
    uint8_t px_b[16 * 16];
    memset(px_b, 128, sizeof px_b);
    mb_atlas_upload(0, 32, 0, 16, 16, px_b);
    uint8_t px_c_col[16 * 16 * 4];
    memset(px_c_col, 200, sizeof px_c_col);
    mb_atlas_upload(1, 0, 0, 16, 16, px_c_col);
    CHECK(atomic_load(&atlas_overwrite_seq) == 0);
    CHECK(same_as_shown(inst, 1, 0.0, 0.0, 0.0) == 1);

    // 2. Overlapping upload (evicted shelf reuse) bumps atlas_overwrite_seq, breaks same_as_shown,
    // invalidates glass slots, and forces whole redraw in mb_render_present.
    uint8_t px_zero[16 * 16];
    memset(px_zero, 0, sizeof px_zero);
    slots[0].valid = 1;
    kept_ok = 1;
    mb_atlas_upload(0, 8, 8, 16, 16, px_zero);
    CHECK(atomic_load(&atlas_overwrite_seq) == 1);
    CHECK(same_as_shown(inst, 1, 0.0, 0.0, 0.0) == 0);

    // Present identical instances with only a tiny partial dirty rect outside (20,20):
    // mb_render_present must upgrade to whole redraw and update shown_atlas_overwrite_seq.
    mb_host_render_dirty(0.0, 0.0, 4.0, 4.0);
    mb_render_present(inst, 1, 0.0, 0.0, 0.0);
    present_drain();
    CHECK(atomic_load(&rw->missed) == 0);
    CHECK(rw->shown_atlas_overwrite_seq == 1);
    CHECK(slots[0].valid == 0);
    CHECK(kept_ok == 0);
    CHECK(same_as_shown(inst, 1, 0.0, 0.0, 0.0) == 1);

    // 2b. If an overwrite drain times out and drops a frame, drop_frame() must still invalidate
    //     glass slots/kept_ok and mark missed so same_as_shown() returns 0 (retry will redraw).
    {
      int saved_atlas_ms = inflight_wait_atlas_ms;
      inflight_wait_atlas_ms = 1;
      // Hold one inflight permit so atlas_flush_budget(upto, 1, 1ms) deterministically times out.
      dispatch_semaphore_wait(inflight, DISPATCH_TIME_FOREVER);
      slots[0].valid = 1;
      kept_ok = 1;
      mb_atlas_upload(0, 8, 8, 16, 16, px_a);
      mb_render_present(inst, 1, 0.0, 0.0, 0.0);
      present_drain();
      dispatch_semaphore_signal(inflight);
      inflight_wait_atlas_ms = saved_atlas_ms;
      CHECK(atomic_load(&rw->missed) == 1);
      CHECK(slots[0].valid == 0);
      CHECK(kept_ok == 0);
      CHECK(same_as_shown(inst, 1, 0.0, 0.0, 0.0) == 0);
      // Subsequent present clears missed and restores normal same_as_shown once flushed.
      mb_render_present(inst, 1, 0.0, 0.0, 0.0);
      present_drain();
      CHECK(atomic_load(&rw->missed) == 0);
      CHECK(same_as_shown(inst, 1, 0.0, 0.0, 0.0) == 1);
    }

    // End-to-end GPU pixel proof via offscreen timed canvas (draw_parts + off_ok) on window 1
    // (leaving window 0's CAMetalLayer intact):
    // Frame A draws white glyph at (20,20) into off_target; then overwrite (0,0,16,16) with 0s
    // and mark only (0,0,4,4) dirty. mb_render_draw_timed must upgrade to whole redraw so (24,24)
    // becomes black (0) instead of retaining stale white pixels from off_target.
    mb_render_use(1);
    CHECK(mb_render_init_offscreen(200.0, 200.0, 1.0) == 1);
    mb_atlas_upload(0, 0, 0, 16, 16, px_a);
    double timed_ms[2] = {0, 0};
    mb_render_draw_timed(inst, 1, 0.0, 0.0, 0.0, timed_ms);
    {
      int ow_w = 0, ow_h = 0;
      uint8_t *px1 = read_texture(off_target, &ow_w, &ow_h);
      CHECK(px1 != NULL && ow_w == 200 && ow_h == 200);
      if (px1) {
        uint8_t *p = px1 + (24 * ow_w + 24) * 4;
        CHECK(p[0] > 200 && p[1] > 200 && p[2] > 200);
        free(px1);
      }
    }
    mb_atlas_upload(0, 0, 0, 16, 16, px_zero);
    mb_host_render_dirty(0.0, 0.0, 4.0, 4.0);
    mb_render_draw_timed(inst, 1, 0.0, 0.0, 0.0, timed_ms);
    {
      int ow_w = 0, ow_h = 0;
      uint8_t *px2 = read_texture(off_target, &ow_w, &ow_h);
      CHECK(px2 != NULL && ow_w == 200 && ow_h == 200);
      if (px2) {
        uint8_t *p = px2 + (24 * ow_w + 24) * 4;
        CHECK(p[0] == 0 && p[1] == 0 && p[2] == 0);
        free(px2);
      }
    }
    mb_render_use(0);

    // Overlapping upload on colour atlas also bumps atlas_overwrite_seq.
    uint64_t ow_before_col = atomic_load(&atlas_overwrite_seq);
    mb_atlas_upload(1, 4, 4, 8, 8, px_c_col);
    CHECK(atomic_load(&atlas_overwrite_seq) == ow_before_col + 1);
    CHECK(same_as_shown(inst, 1, 0.0, 0.0, 0.0) == 0);
    mb_render_present(inst, 1, 0.0, 0.0, 0.0);
    present_drain();
    CHECK(rw->shown_atlas_overwrite_seq == ow_before_col + 1);

    // 3. In-flight GPU synchronization:
    // - Non-overlapping upload must NOT block on an in-flight GPU command buffer permit.
    // - Overlapping upload MUST wait until the held in-flight permit is released before replaceRegion.
    dispatch_semaphore_wait(inflight, DISPATCH_TIME_FOREVER);  // simulate 1 in-flight GPU frame
    {
      mb_atlas_upload(0, 64, 0, 16, 16, px_b);  // fresh disjoint rect
      dispatch_semaphore_t done = dispatch_semaphore_create(0);
      uint64_t upto = atlas_seq;
      dispatch_async(present_q, ^{
        atlas_flush(upto, 0);
        dispatch_semaphore_signal(done);
      });
      long timed_out = dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 200 * NSEC_PER_MSEC));
      CHECK(timed_out == 0);
    }
    {
      slots[0].valid = 1;
      kept_ok = 1;
      mb_atlas_upload(0, 64, 0, 16, 16, px_a);  // overlaps the rect just uploaded above
      dispatch_semaphore_t done = dispatch_semaphore_create(0);
      uint64_t upto = atlas_seq;
      dispatch_async(present_q, ^{
        atlas_flush(upto, 0);
        dispatch_semaphore_signal(done);
      });
      // While the simulated GPU frame holds its inflight permit, overwriting atlas_flush must wait.
      long still_blocked = dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 60 * NSEC_PER_MSEC));
      CHECK(still_blocked != 0);
      // Release the simulated GPU frame permit -> atlas_flush finishes and invalidates glass slots.
      dispatch_semaphore_signal(inflight);
      long after_release = dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC));
      CHECK(after_release == 0);
      CHECK(slots[0].valid == 0);
      CHECK(kept_ok == 0);
    }

    // 4. mb_render_adaptive_step must use w->last_atlas_seq, not global atlas_seq, so a settle redraw of an
    // older window frame never prematurely flushes newer overlapping uploads queued after it.
    mb_render_present(inst, 1, 0.0, 0.0, 0.0);
    present_drain();
    uint64_t win_seq = rw->last_atlas_seq;
    mb_atlas_upload(0, 0, 0, 16, 16, px_a);  // newer overlapping put at seq = win_seq + 1
    uint64_t newer_seq = atlas_seq;
    CHECK(newer_seq > win_seq);

    MBDirty sd = {0};
    dirty_add(&sd, 0.0, 0.0, 40.0, 40.0);
    sd.glass_closure = 1;
    os_unfair_lock_lock(&present_mu);
    rw->ad_settle_dirty = sd;
    os_unfair_lock_unlock(&present_mu);
    atomic_store(&rw->ad_settling, 1);
    rw->ad_slots[0].active = 1;
    rw->ad_slots[0].settle_left = 0.2;
    rw->ad_slots[0].settle_serial = rw->ad_frame_serial + 100;

    int stepped = mb_render_adaptive_step(0);
    CHECK(stepped == 1);
    present_drain();
    os_unfair_lock_lock(&present_mu);
    int pending_kept = (atlas_puts_head < atlas_puts_n && atlas_puts[atlas_puts_head].seq == newer_seq);
    os_unfair_lock_unlock(&present_mu);
    CHECK(pending_kept == 1);
    // Clean up settling state and flush the queued upload.
    atomic_store(&rw->ad_settling, 0);
    rw->ad_slots[0].active = 0;
    rw->ad_slots[0].settle_left = 0.0;
    present_drain();
    atlas_flush(UINT64_MAX, 0);

    mb_render_use(1);
    check_first_page();
    mb_render_use(0);

    // 5. Atlas page grow & shrink occupancy tracking.
    if (mb_atlas_pages_env() <= 0) CHECK(mb_host_atlas_pages_most(0) == 8);
    if (mb_host_atlas_pages_most(0) >= 2) {
      uint64_t ow0 = atomic_load(&atlas_overwrite_seq);
      CHECK(mb_host_atlas_pages(0, 2) == 1);
      CHECK(atomic_load(&atlas_overwrite_seq) == ow0);
      // Fresh upload to page 1 must not bump atlas_overwrite_seq.
      mb_atlas_upload(0, 0, MB_ATLAS_SIDE, 16, 16, px_a);
      CHECK(atomic_load(&atlas_overwrite_seq) == ow0);
      // Same coordinates on two pages: keep page 0 white and replace only page 1.
      mb_render_use(1);
      float pair[2 * MB_INST];
      memcpy(pair, inst, sizeof inst);
      glyph_at(pair + MB_INST, 40, 20, 16, 16, 0, MB_ATLAS_SIDE, 16, 16, 1, 1, 1);
      for (int replace = 0; replace <= 1; replace++) {
        if (replace) {
          CHECK(mb_atlas_upload(0, 0, MB_ATLAS_SIDE, 16, 16, px_zero));
          CHECK(atomic_load(&atlas_overwrite_seq) == ow0 + 1);
          mb_host_render_dirty(0, 0, 4, 4);
        }
        mb_render_draw_timed(pair, 2, 0, 0, 0, timed_ms);
        CHECK(atlas.arrayLength == 2 && atlas.width == 4096);
        int w = 0, h = 0;
        uint8_t *pixels = read_texture(off_target, &w, &h);
        CHECK(pixels && w == 200 && h == 200 && pixels[(24 * w + 24) * 4] == 255 &&
              pixels[(24 * w + 44) * 4] == (replace ? 0 : 255));
        free(pixels);
      }
      mb_render_use(0);
      ow0++;
      // Shrinking back to 1 page drops page 1's occupancy and bumps atlas_overwrite_seq.
      CHECK(mb_host_atlas_pages(0, 1) == 1);
      CHECK(atomic_load(&atlas_overwrite_seq) == ow0 + 1);
      CHECK(mb_render_atlas_pages_held(0) == 1);
      // Re-growing to 2 pages gives a fresh page 1: uploading to (0, MB_ATLAS_SIDE) must not count as overwrite.
      CHECK(mb_host_atlas_pages(0, 2) == 1);
      mb_atlas_upload(0, 0, MB_ATLAS_SIDE, 16, 16, px_a);
      CHECK(atomic_load(&atlas_overwrite_seq) == ow0 + 1);
      CHECK(mb_host_atlas_pages(0, 1) == 1);
      CHECK(mb_render_atlas_pages_held(0) == 1);
    }

    // 6. mb_render_present upgrades partial dirty rects to whole redraw when atlas_overwrite_seq advances,
    // even when instances changed (so same_as_shown is already false).
    {
      float inst_alt[MB_INST];
      glyph_at(inst_alt, 40.0f, 20.0f, 16.0f, 16.0f, 0.0f, 0.0f, 16.0f, 16.0f, 1.0f, 1.0f, 1.0f);
      mb_render_present(inst, 1, 0.0, 0.0, 0.0);
      present_drain();
      mb_atlas_upload(0, 0, 0, 16, 16, px_a);  // overlapping -> bumps atlas_overwrite_seq
      dispatch_semaphore_t hold_q = dispatch_semaphore_create(0);
      dispatch_semaphore_t in_q = dispatch_semaphore_create(0);
      dispatch_async(present_q, ^{
        dispatch_semaphore_signal(in_q);
        dispatch_semaphore_wait(hold_q, DISPATCH_TIME_FOREVER);
      });
      dispatch_semaphore_wait(in_q, DISPATCH_TIME_FOREVER);
      mb_host_render_dirty(0.0, 0.0, 4.0, 4.0);
      mb_render_present(inst_alt, 1, 0.0, 0.0, 0.0);
      os_unfair_lock_lock(&present_mu);
      int whole_set = (rw->pending && rw->pending->parts.told == 1 && rw->pending->parts.whole == 1);
      os_unfair_lock_unlock(&present_mu);
      dispatch_semaphore_signal(hold_q);
      present_drain();
      CHECK(whole_set == 1);
    }

    // 7. mb_render_atlas_reset clears occupied-texel tracking so post-reset disjoint appends stay non-blocking,
    // while bumping atlas_overwrite_seq and draining inflight GPU work exactly once on the first post-reset upload.
    {
      mb_atlas_upload(0, 128, 0, 16, 16, px_a);
      mb_atlas_upload(0, 160, 0, 16, 16, px_b);
      mb_render_present(inst, 1, 0.0, 0.0, 0.0);
      present_drain();
      CHECK(same_as_shown(inst, 1, 0.0, 0.0, 0.0) == 1);

      uint64_t ow_pre = atomic_load(&atlas_overwrite_seq);
      mb_render_atlas_reset();
      CHECK(atomic_load(&atlas_overwrite_seq) == ow_pre + 1);
      CHECK(same_as_shown(inst, 1, 0.0, 0.0, 0.0) == 0);

      // Hold 1 simulated in-flight GPU permit: first post-reset upload MUST drain it (ow=1).
      dispatch_semaphore_wait(inflight, DISPATCH_TIME_FOREVER);
      mb_atlas_upload(0, 128, 0, 16, 16, px_a);
      CHECK(atomic_load(&atlas_overwrite_seq) == ow_pre + 2);
      {
        dispatch_semaphore_t done = dispatch_semaphore_create(0);
        uint64_t upto = atlas_seq;
        dispatch_async(present_q, ^{
          atlas_flush(upto, 0);
          dispatch_semaphore_signal(done);
        });
        long blocked = dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 60 * NSEC_PER_MSEC));
        CHECK(blocked != 0);
        dispatch_semaphore_signal(inflight);
        long unblocked = dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC));
        CHECK(unblocked == 0);
      }

      // Second post-reset upload at previously occupied (160, 0) is now fresh in the reset occupancy map:
      // must NOT bump atlas_overwrite_seq or block on an in-flight GPU permit.
      dispatch_semaphore_wait(inflight, DISPATCH_TIME_FOREVER);
      mb_atlas_upload(0, 160, 0, 16, 16, px_b);
      CHECK(atomic_load(&atlas_overwrite_seq) == ow_pre + 2);
      {
        dispatch_semaphore_t done = dispatch_semaphore_create(0);
        uint64_t upto = atlas_seq;
        dispatch_async(present_q, ^{
          atlas_flush(upto, 0);
          dispatch_semaphore_signal(done);
        });
        long non_blocking = dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC));
        CHECK(non_blocking == 0);
      }
      dispatch_semaphore_signal(inflight);
    }

    // 8. A single page starts small again on wake.
    present_drain();
    mb_render_trim();
    CHECK(!atlas && !catlas);
    mb_render_use(1);
    check_first_page();

    // 9. Growth never skips uploads, crosses a cut or a drain, or consumes a refused texture.
    if (mb_host_atlas_pages_most(0) >= 4) {
      for (enum Growth mode = Direct; mode <= Shrink; mode++) {
        @autoreleasepool { check_growth(mode); }
      }
      CHECK(mb_host_atlas_pages(0, 2));
      mb_test_fail_alloc = 1;
      CHECK(!mb_host_atlas_pages(0, 4));
      CHECK(atlas_ops_owed == 1 && mb_host_atlas_pages_now(0) == 2);
      CHECK(atlas_flush(UINT64_MAX, 0));
      CHECK(atlas.arrayLength == 2 && atlas_ops_owed == 0);
      CHECK(mb_host_atlas_pages(0, 4));
      atlas_give_back();
      CHECK(atlas_ops_owed == 0 && !atlas);
      atlas_ensure();
      CHECK(atlas.arrayLength == 4 && atlas.width == 4096);
    }

    // 10. kind 11 GPU linear gradient fill (opaque red->blue, blue->transparent fade, solid regression).
    check_kind11_linear_gradient();

    // 11. The colour glyphs' atlas made only as a colour glyph is put in or its pages are asked for.
    check_lazy_colour_atlas();

    if (failed) {
      fprintf(stderr, "apple_render_atlas_test: %d failed\n", failed);
      return 1;
    }
    printf("apple_render_atlas_test: OK\n");
    return 0;
  }
}
