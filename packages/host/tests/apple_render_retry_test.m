// Metal renderer: a frame of one window that failed, and the windows beside it.
//   1. No drawable, commands that failed, memory out: that window's frame is asked again, no other's; every window's
//      once the GPU has been healthy a while (glass back).
//   2. Memory out lets go of the glass's state in every window: one whose glass was easing out is asked one frame, which
//      shows it eased, however many times in a row memory is out.
//   3. A blur whose commands failed is never shown by another window drawing the same; one window alone keeps its blurs
//      from frame to frame as it did, as many textures held.
//   4. The atlas started over: what another window shows stays, no frame of it asked; its next is drawn whole.
//   cc -Wall -Werror -O2 -fobjc-arc -Ipackages/host/compat -Ipackages/host/native \
//     packages/host/tests/apple_render_retry_test.m \
//     -framework Foundation -framework QuartzCore -framework Metal -framework CoreGraphics -framework ImageIO -lz \
//     -o target/apple_render_retry_test && target/apple_render_retry_test
#include <stdio.h>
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

// The frames asked: of every window, and of each alone.
static int asked_all, asked[4];
void mb_host_gpu_failed(void) { asked_all++; }
static void ask_window(int wid) {
  if (wid >= 0 && wid < 4) asked[wid]++;
}

static int failed;
#define CHECK(c)                                                      \
  do {                                                                \
    if (!(c)) {                                                       \
      fprintf(stderr, "%s:%d: failed: %s\n", __FILE__, __LINE__, #c); \
      failed++;                                                       \
    }                                                                 \
  } while (0)

enum { W = 400, H = 300 };
typedef struct {
  float d[16 * MB_INST];
  int n;
} Scene;

static float *add(Scene *s, double x, double y, double w, double h, int kind, double r, double g, double b) {
  float *d = s->d + (size_t)s->n++ * MB_INST;
  memset(d, 0, MB_INST * sizeof(float));
  d[0] = x; d[1] = y; d[2] = w; d[3] = h; d[5] = kind;
  d[8] = r; d[9] = g; d[10] = b; d[11] = 1;
  d[18] = W; d[19] = H;
  return d;
}

static void capsule(Scene *s, double x, double y) {
  float *c = add(s, x, y, 120, 40, 6, 1, 1, 1);
  c[20] = -1; c[4] = 20; c[6] = 1; c[7] = 2; c[11] = 0.404; c[14] = -1; c[15] = 1; c[21] = 4;
}

// A capsule of adaptive glass over a strip of grey `strip`, and a mark at `mark_x` away from it.
static Scene glass_scene(double strip, double mark_x) {
  Scene s = {.n = 0};
  add(&s, 0, 0, W, H, 0, 0.9, 0.9, 0.9);
  add(&s, 104, 32, 112, 36, 0, strip, strip, strip);
  add(&s, mark_x, 200, 20, 20, 0, 0.9, 0.1, 0.1);
  capsule(&s, 100, 30);
  return s;
}

static void present(int wid, const Scene *s) {
  mb_render_use(wid);
  mb_render_present(s->d, s->n, 1, 1, 1);
  present_drain();
}
static void present_whole(int wid, const Scene *s) {
  mb_render_use(wid);
  mb_host_render_dirty(0, 0, -1, -1);
  present(wid, s);
}

static uint8_t *drawn_px(int wid) {
  int w = 0, h = 0;
  uint8_t *px = read_texture(render_wins[wid].cv, &w, &h);
  CHECK(px && w == W * 2 && h == H * 2);
  return px;
}
static int same(const uint8_t *a, const uint8_t *b) { return a && b && memcmp(a, b, (size_t)W * 2 * H * 2 * 4) == 0; }

static void pump(double secs) {
  double end = CACurrentMediaTime() + secs;
  while (CACurrentMediaTime() < end) CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.005, false);
}
static void pump_until(double secs, BOOL (^met)(void)) {
  double end = CACurrentMediaTime() + secs;
  while (!met() && CACurrentMediaTime() < end) CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.005, false);
}

static void out_of_memory(int wid) {
  dispatch_sync(present_q, ^{ drop_frame(&render_wins[wid], 0, 1, DROP_RESOURCE); });
}

// Every frame handed over drawn, and what its completed handler does done.
static void frames_done(void) {
  present_drain();
  id<MTLCommandBuffer> last = [queue commandBuffer];
  [last commit];
  [last waitUntilCompleted];
  usleep(20000);
}

static CAMetalLayer *layers[2];
// Both windows as just opened, nothing of the frames before kept.
static void open_windows(void) {
  frames_done();
  mb_render_background();
  mb_render_foreground();
  mb_render_forget(1);
  glass_free();
  for (int i = 0; i < 2; i++) {
    mb_render_use(i);
    mb_render_init(layers[i]);
    mb_render_set_size(W, H, 2);
    layers[i].drawableSize = CGSizeMake(W * 2, H * 2);
    mb_render_adaptive_reset();
    render_wins[i].cv_ok = 0;
    render_wins[i].win_shown_ok = 0;
    atomic_store(&render_wins[i].missed, 0);
  }
  pump(0.02);
  asked_all = 0;
  memset(asked, 0, sizeof asked);
  os_unfair_lock_lock(&mb_test_why_mu);
  mb_test_why_n = 0;
  mb_test_why[0] = 0;
  os_unfair_lock_unlock(&mb_test_why_mu);
}

static void test_failed_window_alone(void) {
  int f0 = failed;
  static const char *const what[] = {"no drawable", "commands failed", "memory out"};
  gpu_unhealthy_window_us = 400000;
  for (int k = 0; k < 3; k++) {
    for (int wid = 0; wid < 2; wid++) {
      open_windows();
      Scene s = glass_scene(0.85, 20);
      for (int i = 0; i < 2; i++) present(i, &s);
      frames_done();
      s = glass_scene(0.85, 60);
      if (k == 0) atomic_store(&mb_test_no_drawable, 1);
      if (k == 1) atomic_store(&mb_test_cb_fail, 1);
      if (k == 2) out_of_memory(wid);
      else present(wid, &s);
      pump_until(5, ^BOOL { return asked[wid] > 0 || asked_all > 0; });
      pump(0.1);
      if (asked_all || asked[1 - wid] || asked[wid] != 1) {
        os_unfair_lock_lock(&mb_test_why_mu);
        fprintf(stderr, "%s in window %d: it was asked %d times, every window %d, the other alone %d; since both opened:\n%s",
                what[k], wid, asked[wid], asked_all, asked[1 - wid], mb_test_why);
        os_unfair_lock_unlock(&mb_test_why_mu);
      }
      CHECK(asked[wid] == 1 && asked[1 - wid] == 0 && asked_all == 0);
      // (glass back in every window; a drawable alone says nothing of the GPU's health)
      if (k == 0) continue;
      pump_until(5, ^BOOL { return asked_all > 0; });
      CHECK(asked_all == 1);
    }
  }
  if (failed == f0) printf("apple_render_retry_test: failed_window_alone ok\n");
}

static void test_easing_glass_ends(void) {
  int f0 = failed;
  gpu_unhealthy_window_us = 1500000;
  mb_render_set_fixed_dt(1.0 / 60.0);
  open_windows();
  Scene from = glass_scene(0.85, 20), to = glass_scene(0.1, 20);
  present_whole(0, &to);
  CHECK(!mb_render_adaptive_settling_of(0));
  uint8_t *eased = drawn_px(0);
  open_windows();
  present_whole(0, &from);
  present_whole(0, &to);
  CHECK(atomic_load(&render_wins[0].ad_settling));
  uint8_t *part = drawn_px(0);
  CHECK(eased && part && !same(eased, part));
  free(part);
  // the other window out of memory: one frame of this asked; the app says the same again, nothing said changed
  out_of_memory(1);
  pump_until(5, ^BOOL { return asked[0] > 0; });
  CHECK(asked[0] == 1 && asked_all == 0);
  mb_render_use(0);
  mb_host_render_dirty(0, 0, 0, 0);
  present(0, &to);
  uint8_t *now = drawn_px(0);
  if (!same(eased, now)) fprintf(stderr, "a window easing as another ran out of memory: left part way\n");
  CHECK(same(eased, now) && !atomic_load(&render_wins[0].ad_settling));
  free(now);
  // again and again, its glass easing each time: no frame of it asked for them, till the GPU is healthy again
  for (int k = 0; k < 12; k++) {
    present_whole(0, &from);
    present_whole(0, &to);
    CHECK(atomic_load(&render_wins[0].ad_settling));
    out_of_memory(1);
    pump(0.06);
  }
  if (asked[0] != 1) fprintf(stderr, "memory out 13 times in the other window asked %d frames\n", asked[0]);
  CHECK(asked[0] == 1 && asked[1] <= 13 && asked_all == 0);
  pump_until(5, ^BOOL { return asked_all > 0; });
  CHECK(asked_all == 1);
  mb_render_use(0);
  mb_host_render_dirty(0, 0, 0, 0);
  present(0, &to);
  now = drawn_px(0);
  CHECK(same(eased, now));
  free(now);
  // (the next time memory runs out it is asked again)
  present_whole(0, &from);
  present_whole(0, &to);
  out_of_memory(1);
  pump_until(5, ^BOOL { return asked[0] > 1; });
  CHECK(asked[0] == 2);
  free(eased);
  mb_render_set_fixed_dt(0);
  if (failed == f0) printf("apple_render_retry_test: easing_glass_ends ok\n");
}

static int blurs_held(void) {
  int n = 0;
  for (int i = 0; i < MB_GLASS_SLOTS; i++) n += slot_bt[i] != nil;
  return n;
}

static void test_failed_blur_not_shared(void) {
  int f0 = failed;
  Scene s = glass_scene(0.3, 20), moved = glass_scene(0.3, 60);
  // one window: its blur kept from frame to frame, one texture held
  open_windows();
  present_whole(1, &s);
  int made = blurs_made;
  for (int k = 0; k < 6; k++) present_whole(1, k & 1 ? &s : &moved);
  if (blurs_made != made || blurs_held() != 1)
    fprintf(stderr, "one window: %d blurs made again, %d held\n", blurs_made - made, blurs_held());
  CHECK(blurs_made == made && blurs_held() == 1);
  uint8_t *right = drawn_px(1);
  // the same drawn by both, the first's commands failed: what its blurs hold is anything
  open_windows();
  atomic_store(&mb_test_cb_fail, 1);
  present_whole(0, &s);
  frames_done();
  CHECK(atomic_load(&render_wins[0].gpu_failed));
  id<MTLCommandBuffer> cb = [queue commandBuffer];
  for (int i = 0; i < MB_GLASS_SLOTS; i++) {
    if (!slot_bt[i]) continue;
    MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
    rp.colorAttachments[0].texture = slot_bt[i];
    rp.colorAttachments[0].loadAction = MTLLoadActionClear;
    rp.colorAttachments[0].storeAction = MTLStoreActionStore;
    rp.colorAttachments[0].clearColor = MTLClearColorMake(1, 0, 1, 1);
    [[cb renderCommandEncoderWithDescriptor:rp] endEncoding];
  }
  [cb commit];
  [cb waitUntilCompleted];
  present_whole(1, &s);
  uint8_t *beside = drawn_px(1);
  if (!same(right, beside)) fprintf(stderr, "a window shows the blur another's failed commands were to make\n");
  CHECK(same(right, beside));
  free(right);
  free(beside);
  if (failed == f0) printf("apple_render_retry_test: failed_blur_not_shared ok\n");
}

static void glyph_scene(Scene *s, int cell, double mark_x) {
  s->n = 0;
  add(s, 0, 0, W, H, 0, 1, 1, 1);
  float *g = add(s, 40, 40, 16, 16, 1, 0, 0, 0);
  g[12] = cell * 40; g[13] = 0; g[14] = 32; g[15] = 32;
  add(s, mark_x, 200, 20, 20, 0, 0.9, 0.1, 0.1);
  // (glass: drawn into the canvas, which is read back)
  float *c = add(s, 240, 40, 120, 40, 5, 0.9, 0.9, 0.95);
  c[20] = -1; c[4] = 10; c[6] = 1; c[7] = 6; c[11] = 0.35; c[15] = 1;
}

static void test_atlas_started_over(void) {
  int f0 = failed;
  static uint8_t a[32 * 32], b[32 * 32];
  for (int i = 0; i < 32 * 32; i++) {
    a[i] = i % 32 < 16 ? 255 : 0;
    b[i] = i / 32 < 16 ? 255 : 0;
  }
  open_windows();
  mb_atlas_upload(0, 0, 0, 32, 32, a);
  mb_atlas_upload(0, 40, 0, 32, 32, b);
  Scene s;
  glyph_scene(&s, 0, 20);
  for (int i = 0; i < 2; i++) present_whole(i, &s);
  uint8_t *before = drawn_px(1);
  // started over by the first window's frame, each glyph where the other was
  mb_render_use(0);
  mb_render_atlas_reset();
  mb_atlas_upload(0, 0, 0, 32, 32, b);
  mb_atlas_upload(0, 40, 0, 32, 32, a);
  glyph_scene(&s, 1, 20);
  present(0, &s);
  pump(0.15);
  uint8_t *first = drawn_px(0), *beside = drawn_px(1);
  CHECK(same(first, before) && same(beside, before));
  CHECK(asked_all == 0 && asked[0] == 0 && asked[1] == 0);
  free(beside);
  // the second's next frame, only its mark said to differ: drawn whole
  int drawn = present_drawn;
  glyph_scene(&s, 1, 60);
  mb_render_use(1);
  mb_host_render_dirty(20, 200, 60, 20);
  present(1, &s);
  beside = drawn_px(1);
  int w = 0, h = 0;
  uint8_t *cold = read_last(&w, &h);
  CHECK(present_drawn == drawn + 1 && !same(beside, before) && same(beside, cold));
  free(beside);
  free(cold);
  // started over again, the glyph another at the same place: the same numbers, never let go of as the frame shown
  mb_render_atlas_reset();
  mb_atlas_upload(0, 40, 0, 32, 32, b);
  drawn = present_drawn;
  mb_host_render_dirty(0, 0, 0, 0);
  present(1, &s);
  beside = drawn_px(1);
  cold = read_last(&w, &h);
  CHECK(present_drawn == drawn + 1 && same(beside, cold));
  free(beside);
  free(cold);
  free(first);
  free(before);
  if (failed == f0) printf("apple_render_retry_test: atlas_started_over ok\n");
}

int main(void) {
  @autoreleasepool {
    if (!MTLCreateSystemDefaultDevice()) {
      printf("apple_render_retry_test: skipped (no Metal device)\n");
      return 0;
    }
    for (int i = 0; i < 2; i++) {
      layers[i] = [CAMetalLayer layer];
      layers[i].allowsNextDrawableTimeout = NO;
    }
    mb_render_init(layers[0]);
    inflight_wait_frame_ms = inflight_wait_tx_ms = inflight_wait_drain_ms = inflight_wait_atlas_ms = 10000;
    mb_render_set_retry_hook(ask_window);
    test_failed_window_alone();
    test_easing_glass_ends();
    test_failed_blur_not_shared();
    test_atlas_started_over();
  }
  if (failed) {
    fprintf(stderr, "apple_render_retry_test: %d failed\n", failed);
    return 1;
  }
  printf("apple_render_retry_test: OK\n");
  return 0;
}
