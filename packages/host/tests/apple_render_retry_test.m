// Metal renderer: a frame of one window that failed, and the windows beside it.
//   1. No drawable, commands that failed, memory out: that window's frame is asked again, no other's; every window's
//      once the GPU has been healthy a while (glass back).
//   2. Memory out lets go of the glass's state in every window: one whose glass was easing out is asked one frame, which
//      shows it eased, however many times in a row memory is out.
//   3. A blur whose commands failed is never shown by another window drawing the same; one window alone keeps its blurs
//      from frame to frame as it did, as many textures held.
//   4. The atlas started over: what another window shows stays, no frame of it asked; its next is drawn whole.
//   5. A picture of one window: that window's native views under its canvas, whichever window is being drawn.
//   cc -Wall -Werror -O2 -fobjc-arc -Ipackages/host/compat -Ipackages/host/native \
//     packages/host/tests/apple_render_retry_test.m \
//     -framework Foundation -framework QuartzCore -framework Metal -framework CoreGraphics -framework ImageIO -lz \
//     -o target/apple_render_retry_test && target/apple_render_retry_test
#include <stdio.h>
#import <objc/runtime.h>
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
// (the native views under a window's canvas, while there are some: red all over in the first window, green in the second)
static int views_open;
int mb_views_count(void) { return views_open; }
void mb_views_draw_under(CGContextRef ctx, double scale) {
  (void)scale;
  CGContextSetRGBFillColor(ctx, mb_render_wid() == 0, mb_render_wid() == 1, 0, 1);
  CGContextFillRect(ctx, CGRectMake(0, 0, CGBitmapContextGetWidth(ctx), CGBitmapContextGetHeight(ctx)));
}
void mb_text_set_scale(double scale) { (void)scale; }
void mb_text_flush_ahead(void) {}

// The frames asked: of every window, and of each alone.
static int asked_all, asked[4];
static double asked_all_at;
void mb_host_gpu_failed(void) { asked_all++; asked_all_at = CACurrentMediaTime(); }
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
  gpu_unhealthy_window_us = 350000;
  for (int k = 0; k < 3; k++) {
    for (int wid = 0; wid < 2; wid++) {
      open_windows();
      Scene s = glass_scene(0.85, 20);
      for (int i = 0; i < 2; i++) present(i, &s);
      frames_done();
      s = glass_scene(0.85, 60);
      const double failed_at = CACurrentMediaTime();
      if (k == 0) atomic_store(&mb_test_no_drawable, 1);
      if (k == 1) atomic_store(&mb_test_cb_fail, 1);
      if (k == 2) out_of_memory(wid);
      else present(wid, &s);
      pump_until(5, ^BOOL { return asked[wid] > 0 || asked_all > 0; });
      pump(0.1);
      // (every window's, before the GPU was healthy that long; a slow machine may be past it by now)
      const int early = asked_all && asked_all_at - failed_at < gpu_unhealthy_window_us / 1e6;
      if (early || asked[1 - wid] || asked[wid] != 1) {
        os_unfair_lock_lock(&mb_test_why_mu);
        fprintf(stderr, "%s in window %d: it was asked %d times, every window %d, the other alone %d; since both opened:\n%s",
                what[k], wid, asked[wid], asked_all, asked[1 - wid], mb_test_why);
        os_unfair_lock_unlock(&mb_test_why_mu);
      }
      CHECK(asked[wid] == 1 && asked[1 - wid] == 0 && !early);
      // (glass back in every window; a drawable alone says nothing of the GPU's health)
      if (k == 0) {
        CHECK(asked_all == 0);
        continue;
      }
      pump_until(5, ^BOOL { return asked_all > 0; });
      CHECK(asked_all == 1);
    }
  }
  if (failed == f0) printf("apple_render_retry_test: failed_window_alone ok\n");
}

static void test_easing_glass_ends(void) {
  int f0 = failed;
  gpu_unhealthy_window_us = 750000;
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
    pump(0.025);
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

static os_unfair_lock join_test_mu = OS_UNFAIR_LOCK_INIT;
static void (^join_test_ccb_finish)(void);
static atomic_int join_test_ccb_deferred;
static atomic_int join_test_pcb_arrived;
static int join_test_watch_wid;

static int join_test_defer_ccb(int wid, void (^finish_ccb)(void)) {
  if (wid != join_test_watch_wid) return 0;
  os_unfair_lock_lock(&join_test_mu);
  join_test_ccb_finish = [finish_ccb copy];
  os_unfair_lock_unlock(&join_test_mu);
  atomic_fetch_add(&join_test_ccb_deferred, 1);
  return 1;
}

static void join_test_on_pcb(int wid) {
  if (wid == join_test_watch_wid) atomic_fetch_add(&join_test_pcb_arrived, 1);
}

static void join_test_release_ccb(void) {
  void (^finish)(void) = nil;
  os_unfair_lock_lock(&join_test_mu);
  finish = join_test_ccb_finish;
  join_test_ccb_finish = nil;
  os_unfair_lock_unlock(&join_test_mu);
  CHECK(finish != nil);
  if (finish) finish();
}

static BOOL wait_atomic_ge(atomic_int *var, int target, double secs) {
  double end = CACurrentMediaTime() + secs;
  while (atomic_load(var) < target && CACurrentMediaTime() < end) usleep(1000);
  return atomic_load(var) >= target;
}

static void ad_rb_test_arm_zeroed(MBRenderWin *w, int idx) {
  ensure_ad_tex(w);
  id<MTLCommandBuffer> zcb = [queue commandBuffer];
  if (ad_rb_uses_shared_tex()) {
    MTLTextureDescriptor *rtd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                   width:MB_ADAPTIVE_MAX
                                                                                  height:2
                                                                               mipmapped:NO];
    rtd.usage = MTLTextureUsageRenderTarget;
    rtd.storageMode = MTLStorageModeShared;
    w->ad_rb_tex[idx] = mb_new_tex(rtd);
    MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
    rp.colorAttachments[0].texture = w->ad_tex[w->ad_cur];
    rp.colorAttachments[0].loadAction = MTLLoadActionClear;
    rp.colorAttachments[0].storeAction = MTLStoreActionStore;
    rp.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 0);
    [[zcb renderCommandEncoderWithDescriptor:rp] endEncoding];
    rp.colorAttachments[0].texture = w->ad_rb_tex[idx];
    [[zcb renderCommandEncoderWithDescriptor:rp] endEncoding];
  } else {
    w->ad_rb[idx] = mb_new_buf(MB_ADAPTIVE_MAX * 4 * 2, MTLResourceStorageModeShared);
    memset(w->ad_rb[idx].contents, 0, MB_ADAPTIVE_MAX * 4 * 2);
    id<MTLBlitCommandEncoder> bl = [zcb blitCommandEncoder];
    [bl fillBuffer:w->ad_rb[idx] range:NSMakeRange(0, MB_ADAPTIVE_MAX * 4 * 2) value:0];
    [bl endEncoding];
    MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
    rp.colorAttachments[0].texture = w->ad_tex[w->ad_cur];
    rp.colorAttachments[0].loadAction = MTLLoadActionClear;
    rp.colorAttachments[0].storeAction = MTLStoreActionStore;
    rp.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 0);
    [[zcb renderCommandEncoderWithDescriptor:rp] endEncoding];
  }
  [zcb commit];
  [zcb waitUntilCompleted];
  CHECK(zcb.status == MTLCommandBufferStatusCompleted);
  w->ad_rb_cur = idx;
  w->ad_rb_cur_tok = ad_rb_take(ad_rb_busy_slot(w, idx));
  w->ad_track_mask = 1;
}

static void test_ccb_pcb_completion_order(void) {
  int f0 = failed;
  const int wid = 0;
  gpu_unhealthy_window_us = 5000000;
  mb_render_set_fixed_dt(1.0 / 60.0);

  // 1. pcb completion arrives before ccb (Completed): no false gpu_failed, no backoff, no retry; inflight held until both finish.
  open_windows();
  Scene s = glass_scene(0.85, 20);
  present_whole(wid, &s);
  present_whole(1 - wid, &s);
  frames_done();
  // Drain 2 of 3 inflight permits so draw_frame holds the single remaining permit until joined completion runs.
  CHECK(dispatch_semaphore_wait(inflight, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC)) == 0);
  CHECK(dispatch_semaphore_wait(inflight, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC)) == 0);
  join_test_watch_wid = wid;
  atomic_store(&join_test_ccb_deferred, 0);
  atomic_store(&join_test_pcb_arrived, 0);
  atomic_store(&mb_test_ccb_fail, 0);
  atomic_store_explicit(&mb_test_ccb_defer, join_test_defer_ccb, memory_order_release);
  atomic_store_explicit(&mb_test_pcb_arrived, join_test_on_pcb, memory_order_release);
  s = glass_scene(0.85, 60);
  present_whole(wid, &s);
  CHECK(wait_atomic_ge(&join_test_ccb_deferred, 1, 5.0));
  CHECK(wait_atomic_ge(&join_test_pcb_arrived, 1, 5.0));
  CHECK(dispatch_semaphore_wait(inflight, DISPATCH_TIME_NOW) != 0);
  CHECK(atomic_load(&render_wins[wid].gpu_failed) == 0);
  CHECK(atomic_load(&render_wins[wid].gpu_backoff_until_us) == 0);
  CHECK(asked[wid] == 0 && asked[1 - wid] == 0 && asked_all == 0);
  join_test_release_ccb();
  CHECK(dispatch_semaphore_wait(inflight, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC)) == 0);
  dispatch_semaphore_signal(inflight);
  dispatch_semaphore_signal(inflight);
  dispatch_semaphore_signal(inflight);
  atomic_store_explicit(&mb_test_ccb_defer, NULL, memory_order_release);
  atomic_store_explicit(&mb_test_pcb_arrived, NULL, memory_order_release);
  pump(0.15);
  CHECK(atomic_load(&render_wins[wid].gpu_failed) == 0);
  CHECK(atomic_load(&render_wins[wid].gpu_fail_streak) == 0);
  CHECK(atomic_load(&render_wins[wid].gpu_backoff_until_us) == 0);
  CHECK(asked[wid] == 0 && asked[1 - wid] == 0 && asked_all == 0);

  // 2. pcb completion arrives before ccb (real failure): gpu_failed and single-window retry still fire once ccb arrives.
  open_windows();
  s = glass_scene(0.85, 20);
  present_whole(wid, &s);
  present_whole(1 - wid, &s);
  frames_done();
  CHECK(dispatch_semaphore_wait(inflight, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC)) == 0);
  CHECK(dispatch_semaphore_wait(inflight, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC)) == 0);
  join_test_watch_wid = wid;
  atomic_store(&join_test_ccb_deferred, 0);
  atomic_store(&join_test_pcb_arrived, 0);
  atomic_store(&mb_test_ccb_fail, 1);
  atomic_store_explicit(&mb_test_ccb_defer, join_test_defer_ccb, memory_order_release);
  atomic_store_explicit(&mb_test_pcb_arrived, join_test_on_pcb, memory_order_release);
  s = glass_scene(0.85, 60);
  present_whole(wid, &s);
  CHECK(wait_atomic_ge(&join_test_ccb_deferred, 1, 5.0));
  CHECK(wait_atomic_ge(&join_test_pcb_arrived, 1, 5.0));
  CHECK(dispatch_semaphore_wait(inflight, DISPATCH_TIME_NOW) != 0);
  CHECK(atomic_load(&render_wins[wid].gpu_failed) == 0);
  CHECK(asked[wid] == 0 && asked[1 - wid] == 0 && asked_all == 0);
  join_test_release_ccb();
  CHECK(dispatch_semaphore_wait(inflight, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC)) == 0);
  dispatch_semaphore_signal(inflight);
  dispatch_semaphore_signal(inflight);
  dispatch_semaphore_signal(inflight);
  atomic_store_explicit(&mb_test_ccb_defer, NULL, memory_order_release);
  atomic_store_explicit(&mb_test_pcb_arrived, NULL, memory_order_release);
  CHECK(atomic_load(&render_wins[wid].gpu_failed) == 1);
  CHECK(atomic_load(&render_wins[wid].gpu_fail_streak) == 1);
  CHECK(atomic_load(&render_wins[wid].gpu_backoff_until_us) > 0);
  pump_until(5.0, ^BOOL { return asked[wid] > 0 || asked_all > 0; });
  pump(0.1);
  if (asked[wid] != 1 || asked[1 - wid] != 0 || asked_all != 0) {
    os_unfair_lock_lock(&mb_test_why_mu);
    fprintf(stderr, "ccb fail out-of-order: asked[%d]=%d asked[%d]=%d all=%d:\n%s",
            wid, asked[wid], 1 - wid, asked[1 - wid], asked_all, mb_test_why);
    os_unfair_lock_unlock(&mb_test_why_mu);
  }
  CHECK(asked[wid] == 1 && asked[1 - wid] == 0 && asked_all == 0);
  {
    os_unfair_lock_lock(&mb_test_why_mu);
    int saw_ccb_err = strstr(mb_test_why, "its canvas's 5") != NULL;
    os_unfair_lock_unlock(&mb_test_why_mu);
    CHECK(saw_ccb_err);
  }

  // 3a. Direct ad_rb_finish join: pcb completes while paired ccb has not completed yet; readback waits for join
  // instead of reading ccb.status, accepts valid readback on ccb Completed, and drops it on ccb Error.
  open_windows();
  MBRenderWin *w = &render_wins[wid];
  for (int ccb_ok = 1; ccb_ok >= 0; ccb_ok--) {
    atomic_store(&ad_conv(w)[0], 0);
    ad_rb_test_arm_zeroed(w, 0);
    atomic_uint *busy = ad_rb_busy_slot(w, 0);
    unsigned tok = atomic_load(busy);
    CHECK(tok != 0);
    uint64_t serial = ++w->ad_frame_serial;
    MBFrameJoin *join = mb_frame_join_new();
    id<MTLCommandBuffer> pcb = [queue commandBuffer];
    ad_rb_finish(pcb, join, w, serial);
    dispatch_semaphore_t pcb_done = dispatch_semaphore_create(0);
    [pcb addCompletedHandler:^(id<MTLCommandBuffer> done) {
      mb_frame_join_record_pcb(join, (int)done.status, nil, 0.0, 0, 0.0);
      dispatch_semaphore_signal(pcb_done);
    }];
    [pcb commit];
    CHECK(dispatch_semaphore_wait(pcb_done, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC)) == 0);
    CHECK(atomic_load(busy) == tok);
    CHECK(atomic_load(&ad_conv(w)[0]) == 0);
    mb_frame_join_record_ccb(join, ccb_ok ? MTLCommandBufferStatusCompleted : MTLCommandBufferStatusError,
                             ccb_ok ? nil : @"simulated ccb error", 0.0, 0);
    CHECK(atomic_load(busy) == 0);
    CHECK(atomic_load(&ad_conv(w)[0]) == (ccb_ok ? serial : 0));
  }

  // 3b. End-to-end dual-CB frame with adaptive readback armed while pcb arrives before ccb (Completed).
  open_windows();
  int saved_ad_rb_off = ad_rb_force_off;
  ad_rb_force_off = 0;
  atomic_store(&ad_rb_test_hold, 0);
  mb_render_set_fixed_dt(0.065);
  s = glass_scene(0.85, 20);
  present_whole(wid, &s);
  frames_done();
  // Invalidate cached blur slots without forgetting adaptive state so the next frame recaptures the same
  // 0.85 backdrop (backdrop_changed=1) and ad_rb_at_change tracks the already-settled adaptive glass slot.
  slots_invalidate();
  atomic_store(&ad_rb_test_starts, 0);
  atomic_store(&ad_conv(w)[0], 0);
  join_test_watch_wid = wid;
  atomic_store(&join_test_ccb_deferred, 0);
  atomic_store(&join_test_pcb_arrived, 0);
  atomic_store(&mb_test_ccb_fail, 0);
  atomic_store_explicit(&mb_test_ccb_defer, join_test_defer_ccb, memory_order_release);
  atomic_store_explicit(&mb_test_pcb_arrived, join_test_on_pcb, memory_order_release);
  s = glass_scene(0.85, 60);
  present_whole(wid, &s);
  CHECK(atomic_load(&ad_rb_test_starts) >= 1);
  CHECK(wait_atomic_ge(&join_test_ccb_deferred, 1, 5.0));
  CHECK(wait_atomic_ge(&join_test_pcb_arrived, 1, 5.0));
  int any_busy = 0;
  for (int i = 0; i < MB_AD_RB_N; i++) any_busy |= (atomic_load(ad_rb_busy_slot(w, i)) != 0);
  CHECK(any_busy);
  CHECK(atomic_load(&ad_conv(w)[0]) == 0);
  join_test_release_ccb();
  atomic_store_explicit(&mb_test_ccb_defer, NULL, memory_order_release);
  atomic_store_explicit(&mb_test_pcb_arrived, NULL, memory_order_release);
  any_busy = 0;
  for (int i = 0; i < MB_AD_RB_N; i++) any_busy |= (atomic_load(ad_rb_busy_slot(w, i)) != 0);
  CHECK(!any_busy);
  CHECK(atomic_load(&ad_conv(w)[0]) == w->ad_frame_serial);
  ad_rb_force_off = saved_ad_rb_off;

  mb_render_set_fixed_dt(0);
  if (failed == f0) printf("apple_render_retry_test: ccb_pcb_completion_order ok\n");
}

static _Atomic int rb_test_done_get_bytes;
static _Atomic int rb_test_done_buf_contents;
static void (*orig_tex_get_bytes)(id, SEL, void *, NSUInteger, MTLRegion, NSUInteger);
static void *(*orig_buf_contents)(id, SEL);

static void hooked_tex_get_bytes(id self, SEL _cmd, void *bytes, NSUInteger bpr, MTLRegion region, NSUInteger level) {
  if (atomic_load(&ad_rb_test_in_done) > 0) atomic_fetch_add(&rb_test_done_get_bytes, 1);
  orig_tex_get_bytes(self, _cmd, bytes, bpr, region, level);
}

static void *hooked_buf_contents(id self, SEL _cmd) {
  if (atomic_load(&ad_rb_test_in_done) > 0) atomic_fetch_add(&rb_test_done_buf_contents, 1);
  return orig_buf_contents(self, _cmd);
}

static void test_ad_rb_buffer_no_sync_readback(void) {
  int f0 = failed;
  const int wid = 0;
#if TARGET_OS_SIMULATOR
  CHECK(!ad_rb_uses_shared_tex());
#endif
  int saved_force_buf = atomic_load(&ad_rb_test_force_buffer);
  int saved_ad_rb_off = ad_rb_force_off;
  atomic_store(&ad_rb_test_force_buffer, 1);
  ad_rb_force_off = 0;
  CHECK(!ad_rb_uses_shared_tex());

  open_windows();
  MBRenderWin *w = &render_wins[wid];
  w->ad_rb_tex[0] = nil;
  atomic_store(&ad_conv(w)[0], 0);
  ad_rb_test_arm_zeroed(w, 0);
  CHECK(w->ad_rb_tex[0] == nil);
  CHECK(w->ad_rb[0] != nil);

  atomic_store(&rb_test_done_get_bytes, 0);
  atomic_store(&rb_test_done_buf_contents, 0);
  Method m_contents = class_getInstanceMethod(object_getClass(w->ad_rb[0]), @selector(contents));
  Method m_get_bytes =
      class_getInstanceMethod(object_getClass(w->ad_tex[w->ad_cur]),
                              @selector(getBytes:bytesPerRow:fromRegion:mipmapLevel:));
  CHECK(m_contents != NULL);
  CHECK(m_get_bytes != NULL);
  if (m_contents && m_get_bytes) {
    orig_buf_contents = (void *(*)(id, SEL))method_setImplementation(m_contents, (IMP)hooked_buf_contents);
    orig_tex_get_bytes = (void (*)(id, SEL, void *, NSUInteger, MTLRegion, NSUInteger))
        method_setImplementation(m_get_bytes, (IMP)hooked_tex_get_bytes);
  }

  atomic_uint *busy = ad_rb_busy_slot(w, 0);
  unsigned tok = atomic_load(busy);
  CHECK(tok != 0);
  uint64_t serial = ++w->ad_frame_serial;
  id<MTLCommandBuffer> cb = [queue commandBuffer];
  dispatch_semaphore_t done = dispatch_semaphore_create(0);
  ad_rb_finish(cb, nil, w, serial);
  [cb addCompletedHandler:^(id<MTLCommandBuffer> b) {
    (void)b;
    dispatch_semaphore_signal(done);
  }];
  [cb commit];
  CHECK(dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC)) == 0);
  CHECK(cb.status == MTLCommandBufferStatusCompleted);

  if (m_contents && m_get_bytes) {
    method_setImplementation(m_contents, (IMP)orig_buf_contents);
    method_setImplementation(m_get_bytes, (IMP)orig_tex_get_bytes);
  }
  atomic_store(&ad_rb_test_force_buffer, saved_force_buf);
  ad_rb_force_off = saved_ad_rb_off;

  CHECK(atomic_load(&rb_test_done_get_bytes) == 0);
  CHECK(atomic_load(&rb_test_done_buf_contents) == 0);
  CHECK(atomic_load(busy) == 0);
  CHECK(atomic_load(&ad_conv(w)[0]) == serial);
  CHECK(w->ad_rb_tex[0] == nil);
  if (failed == f0) printf("apple_render_retry_test: ad_rb_buffer_no_sync_readback ok\n");
}

// The colour in the middle of the picture at `path`: 'r' red, 'g' green, 'w' white, '?' any other or no picture.
static char middle_of(NSString *path) {
  CGImageSourceRef src = CGImageSourceCreateWithURL((__bridge CFURLRef)[NSURL fileURLWithPath:path], NULL);
  CGImageRef img = src ? CGImageSourceCreateImageAtIndex(src, 0, NULL) : NULL;
  uint8_t c[4] = {0};
  if (img) {
    CGColorSpaceRef cs = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    CGContextRef ctx = CGBitmapContextCreate(c, 1, 1, 8, 4, cs, (CGBitmapInfo)kCGImageAlphaPremultipliedLast);
    CGContextDrawImage(ctx, CGRectMake(-W, -H, W * 2, H * 2), img);
    CGContextRelease(ctx);
    CGColorSpaceRelease(cs);
    CGImageRelease(img);
  }
  if (src) CFRelease(src);
  int r = c[0] > 200, g = c[1] > 200, b = c[2] > 200, all = c[0] + c[1] + c[2];
  return r && g && b ? 'w' : r && all < 300 ? 'r' : g && all < 300 ? 'g' : '?';
}

// What a window's picture has in the middle, where its canvas has a hole for a native view or is plain.
static void test_picture_of_one_window(void) {
  int f0 = failed;
  open_windows();
  Scene hole = {.n = 0}, plain = {.n = 0};
  add(&hole, 0, 0, W, H, 0, 1, 1, 1);
  add(&hole, 100, 100, 200, 100, 9, 0, 0, 0);
  add(&plain, 0, 0, W, H, 0, 1, 1, 1);
  NSString *path = [NSTemporaryDirectory() stringByAppendingPathComponent:[NSUUID.UUID.UUIDString stringByAppendingString:@".png"]];
  views_open = 1;
  present_whole(0, &hole);
  present_whole(1, &hole);
  for (int drawn = 0; drawn < 2; drawn++) {
    mb_render_use(drawn);
    CHECK(mb_render_snapshot(path.fileSystemRepresentation) == 1 && middle_of(path) == "rg"[drawn]);
    for (int wid = 0; wid < 2; wid++)
      CHECK(mb_render_snap_win(wid, path.fileSystemRepresentation) == 1 && middle_of(path) == "rg"[wid]);
    CHECK(rw == &render_wins[drawn]);
  }
  // no hole, nothing of what lies under it
  present_whole(1, &plain);
  CHECK(mb_render_snap_win(1, path.fileSystemRepresentation) == 1 && middle_of(path) == 'w');
  CHECK(mb_render_snap_win(0, path.fileSystemRepresentation) == 1 && middle_of(path) == 'r');
  views_open = 0;
  [NSFileManager.defaultManager removeItemAtPath:path error:NULL];
  if (failed == f0) printf("apple_render_retry_test: picture_of_one_window ok\n");
}

static void test_gpu_log_on_read_of_failure(void) {
  int f0 = failed;
  NSString *log_path = [NSTemporaryDirectory() stringByAppendingPathComponent:
      [NSString stringWithFormat:@"invar_gpu_log_retry_%@.log", NSUUID.UUID.UUIDString]];
  NSFileManager *fm = NSFileManager.defaultManager;
  [fm removeItemAtPath:log_path error:NULL];
  const char *prev_env = getenv("INVAR_GPU_LOG_FILE");
  NSString *saved_env = prev_env ? [NSString stringWithUTF8String:prev_env] : nil;
  setenv("INVAR_GPU_LOG_FILE", log_path.fileSystemRepresentation, 1);

  Scene plain = {.n = 0};
  add(&plain, 0, 0, 60, 60, 0, 1, 0, 0);
  double bg[3] = {1.0, 1.0, 1.0};
  int pw = 0, ph = 0;

  // Normal path must write nothing to INVAR_GPU_LOG_FILE.
  uint8_t *ok_px = read_of(plain.d, plain.n, bg, 1.0, 60.0, 60.0, 1.0, 0, &pw, &ph);
  CHECK(ok_px != NULL && pw == 60 && ph == 60);
  free(ok_px);
  CHECK(![fm fileExistsAtPath:log_path]);

  // Forced allocation failure in read_of must return NULL and record a diagnostic line.
  atomic_store(&mb_test_fail_alloc, 1);
  uint8_t *fail_px = read_of(plain.d, plain.n, bg, 1.0, 60.0, 60.0, 1.0, 0, &pw, &ph);
  atomic_store(&mb_test_fail_alloc, 0);
  CHECK(fail_px == NULL);
  NSString *logged = [NSString stringWithContentsOfFile:log_path encoding:NSUTF8StringEncoding error:NULL];
  CHECK(logged != nil && [logged rangeOfString:@"apple_render: read_of failed:"].location != NSNotFound);
  CHECK(logged != nil && [logged rangeOfString:@"buf=0"].location != NSNotFound);

  // Clean up and restore environment.
  [fm removeItemAtPath:log_path error:NULL];
  if (saved_env) setenv("INVAR_GPU_LOG_FILE", saved_env.UTF8String, 1);
  else unsetenv("INVAR_GPU_LOG_FILE");
  if (failed == f0) printf("apple_render_retry_test: gpu_log_on_read_of_failure ok\n");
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
    // Keep drawable acquisition and in-flight frame waits deterministic without an attached window
    // under heavily loaded virtualized CI runners (production tx_drawable_wait_ms default remains 50ms).
    inflight_wait_frame_ms = inflight_wait_tx_ms = inflight_wait_drain_ms = inflight_wait_atlas_ms = 10000;
    tx_drawable_wait_ms = 10000;
    mb_render_set_retry_hook(ask_window);
    test_failed_window_alone();
    test_easing_glass_ends();
    test_failed_blur_not_shared();
    test_atlas_started_over();
    test_picture_of_one_window();
    test_ccb_pcb_completion_order();
    test_ad_rb_buffer_no_sync_readback();
    test_gpu_log_on_read_of_failure();
  }
  if (failed) {
    fprintf(stderr, "apple_render_retry_test: %d failed\n", failed);
    return 1;
  }
  printf("apple_render_retry_test: OK\n");
  return 0;
}
