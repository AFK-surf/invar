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
int64_t mb_views_z(int32_t vid) { return vid > 0 ? (int64_t)vid : 0; }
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
  CHECK(mb_host_atlas_initial_size(0) == 1024 && mb_host_atlas_initial_size(1) == 512);
#else
  CHECK(mb_host_atlas_initial_size(0) == MB_ATLAS_SIDE && mb_host_atlas_initial_size(1) == MB_ATLAS_COLOR_SIDE);
#endif
  uint8_t white[16 * 16], red[16 * 16 * 4];
  memset(white, 255, sizeof white);
  for (int i = 0; i < 16 * 16; i++) {
    red[i * 4] = red[i * 4 + 3] = 255;
    red[i * 4 + 1] = red[i * 4 + 2] = 0;
  }
  const int s = mb_host_atlas_initial_size(0);
  float g[4 * MB_INST];
  glyph_at(g, 20, 20, 16, 16, s - 16, s - 16, 16, 16, 1, 1, 1);
  glyph_at(g + MB_INST, 40, 20, 16, 16, MB_ATLAS_COLOR_U + 496, 496, 16, 16, 1, 1, 1);
  glyph_at(g + 2 * MB_INST, 60, 20, 16, 16, s - 8, 0, 16, 16, 0, 1, 0);
  glyph_at(g + 3 * MB_INST, 80, 20, 16, 16, MB_ATLAS_COLOR_U, 504, 16, 16, 1, 1, 1);
  g[MB_INST + 5] = g[3 * MB_INST + 5] = 3;
  double ms[2];
  CHECK(mb_atlas_upload(0, s - 16, s - 16, 16, 16, white));
  CHECK(mb_atlas_upload(1, 496, 496, 16, 16, red));
  mb_render_draw_timed(g, 2, 0, 0, 0, ms);
  CHECK((int)atlas.width == s && (int)atlas.height == s);
  CHECK(catlas.width == 512 && catlas.height == 512);
  check_glyph_pixels(2);
  uint64_t before = atlas_seq;
  mb_test_fail_alloc = 2;
  CHECK(!mb_atlas_upload(0, s - 8, 0, 16, 16, white));
  CHECK(!mb_atlas_upload(1, 0, 504, 16, 16, red));
  CHECK(mb_test_fail_alloc == 0);
  mb_test_fail_alloc = 0;
  // Even with memory available again, no repeated allocations within the failed frame.
  CHECK(!mb_atlas_upload(0, s - 8, 0, 16, 16, white));
  CHECK(atlas_seq == before);
  float saved[4 * MB_INST];
  memcpy(saved, g, sizeof g);
  mb_render_draw_timed(g, 4, 0, 0, 0, ms);
  CHECK(!memcmp(saved, g, sizeof g));
  CHECK(last_count == 4 && last_inst[2 * MB_INST + 5] == 0 && last_inst[3 * MB_INST + 5] == 0);
  check_glyph_pixels(2);
  // Retry with the identical stream, now with both uploads accepted.
  CHECK(mb_atlas_upload(0, s - 8, 0, 16, 16, white));
  CHECK(mb_atlas_upload(1, 0, 504, 16, 16, red));
  CHECK(atlas_flush(before, 0));
  CHECK((int)atlas.width == s && catlas.width == 512);
  mb_render_draw_timed(g, 4, 0, 0, 0, ms);
  // (doubled: just past the initial side asks for twice it, not the full 4096)
  CHECK((int)atlas.width == 2 * s && atlas.arrayLength == 1);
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
  CHECK((int)atlas.width == mb_host_atlas_initial_size(0) && catlas.width == 512);
  // (past twice the initial side: straight to the full one)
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
    present_drain();
    CHECK(atlas_flush(UINT64_MAX, 0));
    present_drain();
  }
  mb_render_use(0);
}

#if TARGET_OS_OSX
static double now_ms(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return ts.tv_sec * 1e3 + ts.tv_nsec / 1e6;
}

// A 16 x 16 words' glyph of its own bytes (never 0 or 255: told apart from an empty texel and a stand-in white).
static void pattern(uint8_t *px, int seed) {
  for (int i = 0; i < 16 * 16; i++) px[i] = (uint8_t)(1 + (i * 7 + seed * 31) % 253);
}

static int texels_are(id<MTLTexture> t, int x, int y, const uint8_t *want) {
  uint8_t got[16 * 16];
  if (!t || x + 16 > (int)t.width || y + 16 > (int)t.height) return 0;
  [t getBytes:got bytesPerRow:16 bytesPerImage:0 fromRegion:MTLRegionMake2D(x, y, 16, 16) mipmapLevel:0 slice:0];
  return !memcmp(got, want, sizeof got);
}

// Puts the queue's ops in, timed (the queue idle: the main thread does it, as a test may).
static double flush_ms(void) {
  double t0 = now_ms();
  CHECK(atlas_flush(UINT64_MAX, 0));
  return now_ms() - t0;
}

// A single words' page grows by doubling, 1024, 2048, 4096, or straight to the side a glyph reaches: every glyph put
// in before kept byte for byte, no generation lost, a refused growth leaving the smaller texture whole, and a page
// given back starting small again (or at the full side where it had pages).
static void check_progressive_growth(void) {
  const int s = mb_host_atlas_initial_size(0), full = MB_ATLAS_SIDE;
  CHECK(s == 1024 && full == 4096);
  uint8_t a[256], b[256], c[256], d[256], e[256];
  pattern(a, 1), pattern(b, 2), pattern(c, 3), pattern(d, 4), pattern(e, 5);
  // (from a single page: given back with more, it would be made again with them)
  CHECK(mb_host_atlas_pages(0, 1));
  present_drain();
  CHECK(atlas_flush(UINT64_MAX, 0));
  present_drain();
  atlas_give_back();
  CHECK(atlas_side_now[0] == 0 && atlas_side_at(0) == s);
  int lost = mb_render_atlas_lost_bumps();
  // 1024: three glyphs, one at its far corner.
  CHECK(mb_atlas_upload(0, 0, 0, 16, 16, a));
  CHECK(mb_atlas_upload(0, s - 16, s - 16, 16, 16, b));
  CHECK(mb_atlas_upload(0, 500, 700, 16, 16, c));
  flush_ms();
  CHECK((int)atlas.width == s && atlas.arrayLength == 1);
  NSUInteger bytes_1024 = atlas.allocatedSize;
  // 1024 -> 2048: the glyph just past it.
  CHECK(mb_atlas_upload(0, s, 0, 16, 16, d));
  CHECK(atlas_side_at(0) == 2 * s && atlas_ops_owed == 1);
  double ms_2048 = flush_ms();
  CHECK((int)atlas.width == 2 * s && atlas.arrayLength == 1 && atlas_ops_owed == 0);
  NSUInteger bytes_2048 = atlas.allocatedSize;
  CHECK(texels_are(atlas, 0, 0, a) && texels_are(atlas, s - 16, s - 16, b) && texels_are(atlas, 500, 700, c) &&
        texels_are(atlas, s, 0, d));
  CHECK(mb_render_atlas_lost_bumps() == lost);
  // 2048 -> 4096.
  CHECK(mb_atlas_upload(0, 2 * s, 2 * s, 16, 16, e));
  CHECK(atlas_side_at(0) == full);
  double ms_4096 = flush_ms();
  CHECK((int)atlas.width == full && atlas.arrayLength == 1);
  NSUInteger bytes_4096 = atlas.allocatedSize;
  CHECK(texels_are(atlas, 0, 0, a) && texels_are(atlas, s - 16, s - 16, b) && texels_are(atlas, 500, 700, c) &&
        texels_are(atlas, s, 0, d) && texels_are(atlas, 2 * s, 2 * s, e));
  CHECK(mb_render_atlas_lost_bumps() == lost);
  // (full: no further growth asked for)
  uint64_t seq = atlas_seq;
  CHECK(mb_atlas_upload(0, full - 16, full - 16, 16, 16, a) && atlas_seq == seq + 1 && atlas_ops_owed == 0);
  flush_ms();
  printf("apple_render_atlas_test: words' page 1024 %.2f MB, 2048 %.2f MB, 4096 %.2f MB; grow 1024->2048 %.3f ms, "
         "2048->4096 %.3f ms\n",
         bytes_1024 / 1048576.0, bytes_2048 / 1048576.0, bytes_4096 / 1048576.0, ms_2048, ms_4096);

  // Given back from a single page: made again at the initial side, growing as before.
  present_drain();
  atlas_give_back();
  CHECK(atlas_side_now[0] == 0 && atlas_side_at(0) == s);
  lost = mb_render_atlas_lost_bumps();
  // 1024 -> 4096 at once: one op, one copy, the glyphs kept.
  CHECK(mb_atlas_upload(0, 0, 0, 16, 16, a));
  CHECK(mb_atlas_upload(0, s - 16, s - 16, 16, 16, b));
  flush_ms();
  CHECK((int)atlas.width == s);
  CHECK(mb_atlas_upload(0, 3000, 3000, 16, 16, e));
  CHECK(atlas_side_at(0) == full && atlas_ops_owed == 1);
  double ms_direct = flush_ms();
  CHECK((int)atlas.width == full && atlas.arrayLength == 1);
  CHECK(texels_are(atlas, 0, 0, a) && texels_are(atlas, s - 16, s - 16, b) && texels_are(atlas, 3000, 3000, e));
  CHECK(mb_render_atlas_lost_bumps() == lost);
  printf("apple_render_atlas_test: grow 1024->4096 %.3f ms\n", ms_direct);

  // Two growths queued in one frame: the larger borrowed, the 2048 one never copied into.
  present_drain();
  atlas_give_back();
  lost = mb_render_atlas_lost_bumps();
  CHECK(mb_atlas_upload(0, 0, 0, 16, 16, a));
  flush_ms();
  CHECK(mb_atlas_upload(0, s, 0, 16, 16, d));
  id<MTLTexture> middle = (__bridge id<MTLTexture>)atlas_puts[atlas_puts_n - 2].tex;
  CHECK(middle && (int)middle.width == 2 * s);
  CHECK(mb_atlas_upload(0, 2 * s, 0, 16, 16, e));
  CHECK(atlas_ops_owed == 2);
  flush_ms();
  CHECK((int)atlas.width == full && atlas != middle && atlas_ops_owed == 0 && atlas_puts_head == atlas_puts_n);
  CHECK(texels_are(atlas, 0, 0, a) && texels_are(atlas, s, 0, d) && texels_are(atlas, 2 * s, 0, e));
  CHECK(mb_render_atlas_lost_bumps() == lost);

  // Refused growths: 1024 -> 2048 with no memory leaves the 1024 texture whole and the glyph refused, its instance
  // emptied; the next frame's growth to 2048 keeps a glyph refused past 2048 emptied, and only the full side drops it.
  present_drain();
  atlas_give_back();
  lost = mb_render_atlas_lost_bumps();
  CHECK(mb_atlas_upload(0, 0, 0, 16, 16, a));
  flush_ms();
  id<MTLTexture> small = atlas;
  mb_test_fail_alloc = 1;
  CHECK(!mb_atlas_upload(0, s + 100, 0, 16, 16, d));
  mb_test_fail_alloc = 0;
  CHECK(!mb_atlas_upload(0, 3000, 0, 16, 16, e));
  CHECK((atlas_refused & 1u) && (atlas_blocked & 1u) && atlas_side_at(0) == s && atlas_ops_owed == 0);
  float g[3 * MB_INST];
  glyph_at(g, 20, 20, 16, 16, 0, 0, 16, 16, 1, 1, 1);
  glyph_at(g + MB_INST, 40, 20, 16, 16, s + 100, 0, 16, 16, 1, 1, 1);
  glyph_at(g + 2 * MB_INST, 60, 20, 16, 16, 3000, 0, 16, 16, 1, 1, 1);
  double ms[2];
  mb_render_draw_timed(g, 3, 0, 0, 0, ms);
  CHECK(atlas == small && (int)atlas.width == s && texels_are(atlas, 0, 0, a));
  CHECK(last_count == 3 && last_inst[5] == 1 && last_inst[MB_INST + 5] == 0 && last_inst[2 * MB_INST + 5] == 0);
  CHECK(!(atlas_blocked & 1u));
  // (asked again: the nearer one grows to 2048 alone)
  CHECK(mb_atlas_upload(0, s + 100, 0, 16, 16, d));
  CHECK(atlas_side_at(0) == 2 * s && (atlas_refused & 1u));
  mb_render_draw_timed(g, 3, 0, 0, 0, ms);
  CHECK((int)atlas.width == 2 * s && texels_are(atlas, 0, 0, a) && texels_are(atlas, s + 100, 0, d));
  CHECK(last_inst[5] == 1 && last_inst[MB_INST + 5] == 1 && last_inst[2 * MB_INST + 5] == 0);
  // 2048 -> 4096 refused too: the 2048 texture stays whole.
  mb_test_fail_alloc = 1;
  CHECK(!mb_atlas_upload(0, 3000, 0, 16, 16, e));
  mb_test_fail_alloc = 0;
  mb_render_draw_timed(g, 3, 0, 0, 0, ms);
  CHECK((int)atlas.width == 2 * s && texels_are(atlas, 0, 0, a) && texels_are(atlas, s + 100, 0, d));
  CHECK(mb_atlas_upload(0, 3000, 0, 16, 16, e));
  CHECK(atlas_side_at(0) == full && !(atlas_refused & 1u));
  mb_render_draw_timed(g, 3, 0, 0, 0, ms);
  CHECK((int)atlas.width == full && texels_are(atlas, 0, 0, a) && texels_are(atlas, s + 100, 0, d) &&
        texels_are(atlas, 3000, 0, e));
  CHECK(last_inst[5] == 1 && last_inst[MB_INST + 5] == 1 && last_inst[2 * MB_INST + 5] == 1);
  CHECK(mb_render_atlas_lost_bumps() == lost);

  // Given back from pages: made again at the full side with as many pages; back to one page, the full side kept.
  if (mb_host_atlas_pages_most(0) >= 2) {
    CHECK(mb_host_atlas_pages(0, 2));
    flush_ms();
    present_drain();
    atlas_give_back();
    CHECK(atlas_side_now[0] == full && atlas_side_at(0) == full);
    atlas_ensure();
    CHECK((int)atlas.width == full && atlas.arrayLength == 2);
    CHECK(mb_host_atlas_pages(0, 1));
    present_drain();
    flush_ms();
    CHECK((int)atlas.width == full && atlas.arrayLength == 1 && atlas_side_at(0) == full);
    present_drain();
    atlas_give_back();
    CHECK(atlas_side_now[0] == 0 && atlas_side_at(0) == s);
    atlas_ensure();
    CHECK((int)atlas.width == s && atlas.arrayLength == 1);
  }
  present_drain();
}

static uint8_t texel_at(id<MTLTexture> t, int x, int y, int slice) {
  uint8_t v = 0;
  [t getBytes:&v bytesPerRow:1 bytesPerImage:0 fromRegion:MTLRegionMake2D(x, y, 1, 1) mipmapLevel:0 slice:slice];
  return v;
}

// A grown page copies only the 512 x 512 plots a glyph was put into: one across four plots kept byte for byte through
// 1024 -> 2048 -> 4096 and more pages, a texel of a plot no glyph wrote left uncopied, the plots forgotten as the
// texture is given back or its pages shrink.
static void check_plot_copy(void) {
  const int s = mb_host_atlas_initial_size(0), full = MB_ATLAS_SIDE;
  uint8_t a[256], x4[256];
  pattern(a, 6), pattern(x4, 7);
  CHECK(mb_host_atlas_pages(0, 1));
  present_drain();
  CHECK(atlas_flush(UINT64_MAX, 0));
  present_drain();
  atlas_give_back();
  for (int p = 0; p < MB_ATLAS_PAGES_MOST; p++) CHECK(atlas_written_plots[0][p] == 0 && atlas_written_plots[1][p] == 0);
  int lost = mb_render_atlas_lost_bumps();
  CHECK(mb_atlas_upload(0, 0, 0, 16, 16, a));
  flush_ms();
  CHECK((int)atlas.width == s && atlas_written_plots[0][0] == 1ULL);
  // (a texel of plot (1, 0), never put in by a glyph: written behind the tracking's back, it must not be copied)
  uint8_t marker = 91;
  [atlas replaceRegion:MTLRegionMake2D(600, 100, 1, 1) mipmapLevel:0 slice:0 withBytes:&marker bytesPerRow:1
         bytesPerImage:0];
  CHECK(texel_at(atlas, 600, 100, 0) == marker);
  // One glyph across the four plots round (512, 512).
  CHECK(mb_atlas_upload(0, 504, 504, 16, 16, x4));
  flush_ms();
  const uint64_t four = 1ULL | 2ULL | (1ULL << 8) | (1ULL << 9);
  CHECK(atlas_written_plots[0][0] == four);
  // 1024 -> 2048: plots 0, 1, 8, 9 copied (the marker's plot 1 too, now that a glyph wrote it).
  CHECK(mb_atlas_upload(0, s, 0, 16, 16, a));
  double ms_2048 = flush_ms();
  CHECK((int)atlas.width == 2 * s && texels_are(atlas, 0, 0, a) && texels_are(atlas, 504, 504, x4) &&
        texels_are(atlas, s, 0, a));
  CHECK(atlas_written_plots[0][0] == (four | (1ULL << 2)));
  // A plot no glyph wrote: plot (0, 2) at y 1024, marked on the old texture directly, stays uncopied.
  [atlas replaceRegion:MTLRegionMake2D(100, 1100, 1, 1) mipmapLevel:0 slice:0 withBytes:&marker bytesPerRow:1
         bytesPerImage:0];
  // 2048 -> 4096.
  CHECK(mb_atlas_upload(0, 2 * s, 2 * s, 16, 16, a));
  double ms_4096 = flush_ms();
  CHECK((int)atlas.width == full && texels_are(atlas, 0, 0, a) && texels_are(atlas, 504, 504, x4) &&
        texels_are(atlas, s, 0, a) && texels_are(atlas, 2 * s, 2 * s, a));
  CHECK(texel_at(atlas, 100, 1100, 0) == 0);
  CHECK(!(atlas_written_plots[0][0] & (1ULL << 16)));
  CHECK(atlas_written_plots[0][0] == (four | (1ULL << 2) | (1ULL << (4 * 8 + 4))));
  printf("apple_render_atlas_test: written plots alone: grow 1024->2048 %.3f ms, 2048->4096 %.3f ms\n", ms_2048,
         ms_4096);
  // More pages: page 0 kept, page 1's plots written as glyphs reach it; back to one page, page 1 forgotten.
  if (mb_host_atlas_pages_most(0) >= 2) {
    CHECK(mb_host_atlas_pages(0, 2));
    CHECK(mb_atlas_upload(0, 504, full + 504, 16, 16, x4));
    flush_ms();
    CHECK(atlas.arrayLength == 2 && texels_are(atlas, 504, 504, x4) && texels_are(atlas, 2 * s, 2 * s, a));
    CHECK(atlas_written_plots[0][1] == four);
    uint8_t got[256];
    [atlas getBytes:got bytesPerRow:16 bytesPerImage:0 fromRegion:MTLRegionMake2D(504, 504, 16, 16) mipmapLevel:0
              slice:1];
    CHECK(!memcmp(got, x4, sizeof got));
    CHECK(mb_host_atlas_pages(0, 1));
    present_drain();
    flush_ms();
    CHECK(atlas.arrayLength == 1 && atlas_written_plots[0][1] == 0 && atlas_written_plots[0][0] != 0);
    CHECK(texels_are(atlas, 504, 504, x4));
  }
  CHECK(mb_render_atlas_lost_bumps() == lost);
  present_drain();
  atlas_give_back();
  CHECK(atlas_written_plots[0][0] == 0 && atlas_written_plots[0][1] == 0);
  present_drain();
}
#endif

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

// A diagonal gradient well below the scroll edge must neither take its capture (-1)
// before the black stripe is drawn nor request a missing image on the reverse ramp.
static void check_gradient_and_glass(void) {
  float f[3 * MB_INST], *stripe = f + MB_INST, *glass = stripe + MB_INST;
  glyph_at(f, 40, 140, 32, 32, 128, 128, 32, 32, 1, 0, 0);
  f[5] = 11;
  f[38] = f[39] = 1;
  glyph_at(stripe, 96, 0, 8, 60, 0, 0, 0, 0, 0, 0, 0);
  stripe[5] = 0;
  glyph_at(glass, 0, 0, 200, 60, 0, 0, 0, 1, 1, 1, 1);
  glass[5] = 5; glass[6] = 1; glass[7] = 8; glass[11] = 0;
  glass[20] = -1; glass[22] = -1; glass[54] = 60; glass[55] = 36;
  int w, h;
  uint8_t *ref = mb_render_read(stripe, 2, 1, 1, 1, &w, &h);
  CHECK(ref && w == 200 && h == 200 && !encode_missing);
  if (!ref || w != 200 || h != 200) { free(ref); return; }
  int blurred = ref[(12 * w + 100) * 4];
  CHECK(blurred > 0 && blurred < 255);
  const float offsets[] = {-0.125f, -1, -1.25f, 1, 1.125f};
  for (size_t i = 0; i < sizeof offsets / sizeof offsets[0]; ++i) {
    f[20] = offsets[i];
    f[21] = f[22] = 0.5f - f[20];
    glass_forget();
    uint8_t *px = mb_render_read(f, 3, 1, 1, 1, &w, &h);
    CHECK(px && w == 200 && h == 200 && !encode_missing);
    if (px && w == 200 && h == 200) {
      int diff = 0;
      for (int p = 0; p < w * 60; ++p) diff += memcmp(px + p * 4, ref + p * 4, 4) != 0;
      printf("gradient t0=%g: top pixels changed=%d, missing=%d\n", f[20], diff, encode_missing);
      CHECK(diff == 0);
      // The gradient itself must still run from red to blue (or back).
      int a = px[(142 * w + 42) * 4], b = px[(169 * w + 69) * 4];
      CHECK(f[20] < 0 ? a < 32 && b > 223 : a > 223 && b < 32);
    }
    free(px);
  }
  free(ref);
}

// What the GPU makes of a frame is no part of these checks: the outcome of window 0's next frame is held back, in its
// completed handler, until frames_over().
static dispatch_semaphore_t outcome_at, outcome_go;
static atomic_int outcome_hold;
static int outcome_gate(int wid, int done) {
  if (wid != 0 || done || !atomic_exchange(&outcome_hold, 0)) return 0;
  dispatch_semaphore_signal(outcome_at);
  dispatch_semaphore_wait(outcome_go, dispatch_time(DISPATCH_TIME_NOW, 10 * NSEC_PER_SEC));
  return 0;
}
static void hold_outcome(void) {
  outcome_at = dispatch_semaphore_create(0);
  outcome_go = dispatch_semaphore_create(0);
  atomic_store(&outcome_hold, 1);
  atomic_store_explicit(&cb_record_test_gate, outcome_gate, memory_order_release);
}

// The GPU is done with window 0's frames so far and, where it failed one, the back-off after it is over: a frame asked
// for sooner is dropped, to be asked for again (gpu_record_frame). What the renderer said of them is told where one was
// not shown and the test did not ask for that (its commands failed, it had no drawable) or a check failed.
static void frames_over(const char *frames) {
  static int told;
  atomic_store(&outcome_hold, 0);
  if (outcome_go) dispatch_semaphore_signal(outcome_go);
  present_drain();
  CHECK(inflight_drain_bounded(3, 10000));
  while (atomic_load(&rw->gpu_backoff_until_us) > (uint64_t)(CACurrentMediaTime() * 1e6)) usleep(1000);
  os_unfair_lock_lock(&mb_test_why_mu);
  if (failed > told || strstr(mb_test_why, "commands failed,") || strstr(mb_test_why, "no drawable"))
    fprintf(stderr, "apple_render_atlas_test: %s:\n%s", frames, mb_test_why_n ? mb_test_why : "  nothing said\n");
  told = failed;
  mb_test_why_n = 0;
  mb_test_why[0] = 0;
  os_unfair_lock_unlock(&mb_test_why_mu);
}

// A frame whose upload overwrites texels waits for the frame before it, which the GPU ends well or, `fails`, does not:
// either way this one is shown, drawn whole after a failure.
static void check_waited_for(int fails) {
  uint8_t px[16 * 16];
  memset(px, 255, sizeof px);
  float one[MB_INST], two[MB_INST];
  glyph_at(one, 20.0f, 60.0f, 16.0f, 16.0f, 0.0f, 0.0f, 16.0f, 16.0f, 1.0f, 1.0f, 1.0f);
  glyph_at(two, 60.0f, 60.0f, 16.0f, 16.0f, 0.0f, 0.0f, 16.0f, 16.0f, 1.0f, 1.0f, 1.0f);
  hold_outcome();
  atomic_store(&mb_test_cb_fail, fails);
  mb_render_present(one, 1, 0.0, 0.0, 0.0);
  CHECK(dispatch_semaphore_wait(outcome_at, dispatch_time(DISPATCH_TIME_NOW, 10 * NSEC_PER_SEC)) == 0);
  CHECK(atomic_load(&rw->gpu_failed) == 0);
  // (two uploads: the frame has begun, and waits, once the first is written and the second, over texels in use, is not)
  mb_atlas_upload(0, 224, fails * 16, 16, 16, px);
  mb_atlas_upload(0, 0, 0, 16, 16, px);
  mb_render_present(two, 1, 0.0, 0.0, 0.0);
  int waits = 0;
  for (double t0 = CACurrentMediaTime(); !waits && CACurrentMediaTime() - t0 < 10.0; usleep(200)) {
    os_unfair_lock_lock(&present_mu);
    waits = atlas_puts_head < atlas_puts_n && atlas_puts[atlas_puts_head].overwrite;
    os_unfair_lock_unlock(&present_mu);
  }
  CHECK(waits);
  atomic_store(&outcome_hold, 1);  // (its own, once the first is let go of)
  dispatch_semaphore_signal(outcome_go);
  present_drain();
  CHECK(atomic_load(&rw->gpu_failed) == 0);
  CHECK(atomic_load(&rw->missed) == 0);
  CHECK(same_as_shown(two, 1, 0.0, 0.0, 0.0) == 1);
  frames_over(fails ? "a frame waited for, which failed" : "a frame waited for");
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
      // (a plain glyph drawn by rpipe_ui, made with the rest at start: the glyphs' own pipeline not asked for yet; a
      // gradient glyph is drawn by it, and the picture read back waits for it)
      CHECK(rpipe_ui != nil && atomic_load(&kpipe_state[1]) == 0 && kpipe[1] == nil);
      one[4] = 1.0f;
      one[39] = 1.0f;
      free(mb_render_read(one, 1, 0.0, 0.0, 0.0, &rw0, &rh0));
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
    hold_outcome();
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
    frames_over("fresh uploads");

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
    hold_outcome();
    mb_host_render_dirty(0.0, 0.0, 4.0, 4.0);
    mb_render_present(inst, 1, 0.0, 0.0, 0.0);
    present_drain();
    CHECK(atomic_load(&rw->missed) == 0);
    CHECK(rw->shown_atlas_overwrite_seq == 1);
    CHECK(slots[0].valid == 0);
    CHECK(kept_ok == 0);
    CHECK(same_as_shown(inst, 1, 0.0, 0.0, 0.0) == 1);
    frames_over("an overlapping upload");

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
      hold_outcome();
      mb_render_present(inst, 1, 0.0, 0.0, 0.0);
      present_drain();
      CHECK(atomic_load(&rw->missed) == 0);
      CHECK(same_as_shown(inst, 1, 0.0, 0.0, 0.0) == 1);
      frames_over("a drain that timed out, and the frame after");
    }

    // 2c. The frame an overwrite drain waits for ends meanwhile, well or not.
    for (int fails = 0; fails <= 1; fails++) check_waited_for(fails);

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
      frames_over("overlapping uploads and settling");
    }

    // 7. mb_render_atlas_reset clears occupied-texel tracking so post-reset disjoint appends stay non-blocking,
    // while bumping atlas_overwrite_seq and draining inflight GPU work exactly once on the first post-reset upload.
    {
      mb_atlas_upload(0, 128, 0, 16, 16, px_a);
      mb_atlas_upload(0, 160, 0, 16, 16, px_b);
      hold_outcome();
      mb_render_present(inst, 1, 0.0, 0.0, 0.0);
      present_drain();
      CHECK(same_as_shown(inst, 1, 0.0, 0.0, 0.0) == 1);
      frames_over("the frame before an atlas reset");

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

#if TARGET_OS_OSX
    // 9b. A single words' page grows by doubling, keeping every glyph.
    @autoreleasepool { check_progressive_growth(); }
    @autoreleasepool { check_plot_copy(); }
#endif

    // 10. kind 11 GPU linear gradient fill (opaque red->blue, blue->transparent fade, solid regression).
    check_kind11_linear_gradient();
    check_gradient_and_glass();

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
