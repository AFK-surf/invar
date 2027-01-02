// Metal renderer sleep/background lifecycle & aborted GPU command buffer recovery regression test:
//   cc -Wall -Werror -O2 -fobjc-arc -Ipackages/host/compat -Ipackages/host/native \
//     packages/host/tests/apple_render_sleep_test.m \
//     -framework Foundation -framework QuartzCore -framework Metal -framework CoreGraphics -framework ImageIO -lz \
//     -o target/apple_render_sleep_test && target/apple_render_sleep_test
#include <stdio.h>
#include <unistd.h>
#define MB_RENDER_TEST_HOOKS 1
#define MB_TEST_LATENCY_OVERRIDES 1
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
#import "apple_render.m"
#pragma clang diagnostic pop

// (a frame's command buffer failed, as its completed handler records it for the window in its slot now)
static void record_failure(MBRenderWin *w) {
  int wid = (int)(w - render_wins);
  gpu_record_frame(wid, atomic_load(&win_forget_epoch[wid]), 1);
}

static atomic_int gpu_retry_calls;
void mb_host_gpu_failed(void) { atomic_fetch_add(&gpu_retry_calls, 1); }

static const double kWedgedWaitBoundMs = 3000.0;  // 25-35ms injected wait vs 10000ms default; absorbs 3-core CI GCD jitter

static void pump_main_ms(double ms) {
  double end = CACurrentMediaTime() + ms / 1000.0;
  while (CACurrentMediaTime() < end) CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.005, false);
}

// The main queue run until `cond` holds, for at most `ms`: whether it came to hold. For what a timer brings about,
// waited for as long as a loaded machine may take to run it (never a fixed time it is assumed to fit in).
static int pump_main_until(int (^cond)(void), double ms) {
  double end = CACurrentMediaTime() + ms / 1000.0;
  while (!cond() && CACurrentMediaTime() < end) CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.005, false);
  return cond();
}

id<MTLTexture> mb_image_texture(int iid) { (void)iid; return nil; }
id<MTLTexture> mb_stream_texture(int sid) { (void)sid; return nil; }
static int test_views_moved;
int mb_views_take_moved(void) { int m = test_views_moved; test_views_moved = 0; return m; }
int64_t mb_views_z(int32_t vid) { return vid > 0 ? (int64_t)vid : 0; }
int mb_views_frost(int n, const double *frosts) { (void)n, (void)frosts; return 0; }
int mb_views_count(void) { return 0; }
void mb_views_draw_under(CGContextRef ctx, double scale) { (void)ctx, (void)scale; }
void mb_text_set_scale(double scale) { (void)scale; }
void mb_text_flush_ahead(void) {}

static int failed;
static const int kSemWaitMs = 10000;

static void sem_wait_or_die(dispatch_semaphore_t s, int ms, const char *where, int line) {
  if (dispatch_semaphore_wait(s, dispatch_time(DISPATCH_TIME_NOW, (int64_t)ms * NSEC_PER_MSEC)) != 0) {
    fprintf(stderr, "apple_render_sleep_test: TIMEOUT waiting for %s after %d ms (line %d)\n", where, ms, line);
    exit(1);
  }
}

#define CHECK(c)                                                      \
  do {                                                                \
    if (!(c)) {                                                       \
      fprintf(stderr, "%s:%d: failed: %s\n", __FILE__, __LINE__, #c); \
      failed = 1;                                                     \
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
  d[16] = 0.0;
  d[17] = 0.0;
  d[18] = 400.0;
  d[19] = 300.0;
  d[20] = tid;
}

static int canvas_as_whole(void) {
  int cw = 0, ch = 0, ww = 0, wh = 0;
  uint8_t *drawn = read_texture(canvas, &cw, &ch);
  uint8_t *whole = read_last(&ww, &wh);
  int same = drawn && whole && cw == ww && ch == wh && memcmp(drawn, whole, (size_t)cw * (size_t)ch * 4) == 0;
  free(drawn);
  free(whole);
  return same;
}

static dispatch_semaphore_t sleep_draw_entered, sleep_draw_release;
static atomic_int sleep_draw_point;
static void sleep_draw_gate(int at) {
  int want = at;
  if (!atomic_compare_exchange_strong(&sleep_draw_point, &want, -1)) return;
  dispatch_semaphore_signal(sleep_draw_entered);
  (void)dispatch_semaphore_wait(sleep_draw_release, dispatch_time(DISPATCH_TIME_NOW, 5000 * NSEC_PER_MSEC));
}

static dispatch_semaphore_t sleep_job_entered, sleep_job_release;
static atomic_int sleep_job_wid = -1;
static void sleep_job_gate(int wid) {
  int want = wid;
  if (!atomic_compare_exchange_strong(&sleep_job_wid, &want, -1)) return;
  dispatch_semaphore_signal(sleep_job_entered);
  (void)dispatch_semaphore_wait(sleep_job_release, dispatch_time(DISPATCH_TIME_NOW, 5000 * NSEC_PER_MSEC));
}

static dispatch_semaphore_t sleep_rec_at, sleep_rec_go, sleep_rec_done;
static atomic_int sleep_rec_armed;
static int sleep_rec_gate(int wid, int done) {
  if (done) {
    dispatch_semaphore_signal(sleep_rec_done);
    return 0;
  }
  if (wid != 0 || !atomic_exchange(&sleep_rec_armed, 0)) return 0;
  dispatch_semaphore_signal(sleep_rec_at);
  (void)dispatch_semaphore_wait(sleep_rec_go, dispatch_time(DISPATCH_TIME_NOW, 5000 * NSEC_PER_MSEC));
  return 1;
}

typedef struct {
  atomic_int called;
  atomic_int on_main;
  atomic_int seen_after_release;
  atomic_int *release_flag;
} AfterPresentTestCtx;

static void after_present_test_cb(void *raw) {
  AfterPresentTestCtx *ctx = (AfterPresentTestCtx *)raw;
  atomic_store(&ctx->on_main, NSThread.isMainThread ? 1 : 0);
  atomic_store(&ctx->seen_after_release, ctx->release_flag ? atomic_load(ctx->release_flag) : 1);
  atomic_store(&ctx->called, 1);
}

static dispatch_semaphore_t tx_hook_entered, tx_hook_release;
static dispatch_semaphore_t tx_start_entered, tx_start_release;
static atomic_int tx_hook_block_armed;
static atomic_int tx_start_block_armed;
static atomic_int tx_worker_start_calls;
static void *tx_hook_block_layer;
static id<CAMetalDrawable> tx_next_drawable_test_hook(CAMetalLayer *layer, int wid) {
  (void)wid;
  if (layer && (__bridge void *)layer == tx_hook_block_layer && atomic_exchange(&tx_hook_block_armed, 0)) {
    dispatch_semaphore_signal(tx_hook_entered);
    (void)dispatch_semaphore_wait(tx_hook_release, dispatch_time(DISPATCH_TIME_NOW, 5000 * NSEC_PER_MSEC));
  }
  return [layer nextDrawable];
}
static void tx_worker_start_test_hook(int wid) {
  (void)wid;
  atomic_fetch_add(&tx_worker_start_calls, 1);
  if (atomic_exchange(&tx_start_block_armed, 0)) {
    dispatch_semaphore_signal(tx_start_entered);
    (void)dispatch_semaphore_wait(tx_start_release, dispatch_time(DISPATCH_TIME_NOW, 5000 * NSEC_PER_MSEC));
  }
}
static void tx_after_dispatch_wait_hook(int wid) {
  (void)wid;
  sem_wait_or_die(tx_hook_entered, kSemWaitMs, "tx nextDrawable hook entered (barrier)", __LINE__);
}
static void tx_after_dispatch_wait_start(int wid) {
  (void)wid;
  sem_wait_or_die(tx_start_entered, kSemWaitMs, "tx worker start hook entered (barrier)", __LINE__);
}
static uint64_t tx_frozen_now_ns(void) { return 1000000000ULL; }
static dispatch_semaphore_t pcb_defer_entered;
static void (^pcb_defer_finish)(void);
static int pcb_defer_once(int wid, void (^finish_ccb)(void)) {
  (void)wid;
  pcb_defer_finish = [finish_ccb copy];
  dispatch_semaphore_signal(pcb_defer_entered);
  return 1;
}

static atomic_int test_lat_next = -1;
static int test_lat_merged_count;
static int test_lat_last_merged_from = -1;
static int test_lat_last_merged_to = -1;
static atomic_int test_lat_presented_count;
static atomic_int test_lat_last_presented = -1;
int mb_latency_built(void) { return atomic_exchange(&test_lat_next, -1); }
void mb_latency_merged(int from, int to) {
  test_lat_merged_count++;
  test_lat_last_merged_from = from;
  test_lat_last_merged_to = to;
}
void mb_latency_presenting(id<CAMetalDrawable> d, int k, double p0, double p1, double p2, double p3) {
  (void)d, (void)p0, (void)p1, (void)p2, (void)p3;
  if (k >= 0) {
    atomic_store(&test_lat_last_presented, k);
    atomic_fetch_add(&test_lat_presented_count, 1);
  }
}
static atomic_int test_receipt_count;
static atomic_ullong test_receipt_last;
static void test_presented_receipt_hook(int wid, uint64_t ticket) {
  (void)wid;
  atomic_store(&test_receipt_last, ticket);
  atomic_fetch_add(&test_receipt_count, 1);
}

int main(void) {
  setvbuf(stdout, NULL, _IONBF, 0);
  setvbuf(stderr, NULL, _IONBF, 0);
  @autoreleasepool {
    // Cold-start / pre-init background lifecycle: inflight is created synchronously in prepare() before any GPU work,
    // so calling mb_render_background/foreground before mb_render_init is race-free and safe.
    CHECK(inflight != nil);
    mb_render_background();
    CHECK(atomic_load(&render_bg) == 1);
    mb_render_foreground();
    CHECK(atomic_load(&render_bg) == 0);

    if (!MTLCreateSystemDefaultDevice()) {
      printf("apple_render_sleep_test: skipped (no Metal device)\n");
      return 0;
    }
    CAMetalLayer *layer = [CAMetalLayer layer];
    mb_render_init(layer);
    // Keep normal (non-timeout-injection) sections deterministic without an attached window under
    // heavily loaded virtualized CI runners; wedged-GPU and bounded-tx test blocks explicitly override
    // their timeouts and restore them (production tx_drawable_wait_ms default remains 50ms).
    layer.allowsNextDrawableTimeout = NO;
    inflight_wait_frame_ms = 10000;
    inflight_wait_tx_ms = 10000;
    tx_drawable_wait_ms = 10000;
    inflight_wait_drain_ms = 10000;
    inflight_wait_atlas_ms = 10000;
    CHECK(mlayer == layer);
    CHECK(mlayer.framebufferOnly == YES);
    CHECK(mlayer.opaque == YES);

    // Defense-in-depth check (single-threaded after mb_render_init): nil inflight guard does not crash.
    {
      dispatch_semaphore_t saved = inflight;
      inflight = nil;
      mb_render_background();
      CHECK(atomic_load(&render_bg) == 1);
      mb_render_foreground();
      CHECK(atomic_load(&render_bg) == 0);
      inflight = saved;
    }

    // Post-sleep iOS background/foreground lifecycle & aborted GPU command buffer recovery:
    // 1) Poisoning RGBA16Float slot_bt[] with NaN (0x7E00, as an aborted background MTLCommandBuffer leaves unrendered
    //    private textures swapped into slot_bt[] with slots[].valid == 1) turns kind-5 progressive scrim and kind-6
    //    0xFDFCFD67 liquid glass black (0,0,0) while valid == 1; flagging gpu_failed + missed recovers on the very next
    //    stationary frame without requiring any scroll (under_now unchanged).
    // 2) mb_render_background() preserves CAMetalLayer.drawableSize (never shrinking to 1x1 or acquiring a background
    //    drawable that SpringBoard would snapshot as #FF00FF magenta), frees offscreen caches, blocks background
    //    presents, and mb_render_foreground() redraws whole on the first stationary frame.
    mb_render_set_size(400, 300, 2);
    CHECK(CGSizeEqualToSize(mlayer.drawableSize, CGSizeMake(800, 600)));
    const double bg[3] = {245.0 / 255.0, 241.0 / 255.0, 237.0 / 255.0};
    float sc[5 * MB_INST];
    // Stationary list ground + row stripe
    rect_at(sc + 0 * MB_INST, 0, 0, 400, 300, 0, bg[0], bg[1], bg[2], 0);
    rect_at(sc + 1 * MB_INST, 24, 36, 352, 24, 0, 0.25, 0.27, 0.30, 0);
    // Top progressive blur scrim (kind == 5, progressive, col = paper ground @ 0.93)
    rect_at(sc + 2 * MB_INST, 0, 0, 400, 80, 5, bg[0], bg[1], bg[2], -501);
    sc[2 * MB_INST + 6] = 1.0;
    sc[2 * MB_INST + 7] = 10.0;
    sc[2 * MB_INST + 11] = 0.93;
    sc[2 * MB_INST + 15] = 1.0;
    sc[2 * MB_INST + 54] = 80.0;
    sc[2 * MB_INST + 55] = 80.0;
    // Bottom Regular Liquid Glass pill (kind == 6, 0xFDFCFD67, non-adaptive)
    rect_at(sc + 3 * MB_INST, 120, 220, 160, 48, 6, 253.0 / 255.0, 252.0 / 255.0, 253.0 / 255.0, -502);
    sc[3 * MB_INST + 4] = 24.0;
    sc[3 * MB_INST + 6] = 1.35;
    sc[3 * MB_INST + 7] = 9.0;
    sc[3 * MB_INST + 11] = (double)0x67 / 255.0;
    sc[3 * MB_INST + 13] = 14.0;
    sc[3 * MB_INST + 15] = 1.0;
    sc[3 * MB_INST + 21] = 16.0;
    // Foreground icon drawn on top of the glass pill
    rect_at(sc + 4 * MB_INST, 192, 236, 16, 16, 0, 0.12, 0.12, 0.14, 0);

    glass_forget();
    mb_host_render_dirty(0, 0, 400, 300);
    mb_render_present(sc, 5, bg[0], bg[1], bg[2]);
    present_drain();
    CHECK(canvas_ok == 1);
    CHECK(canvas_as_whole());
    int aw = 0, ah = 0;
    uint8_t *clean_px = read_texture(canvas, &aw, &ah);
    // Sample inside top scrim (x=200pt->400px, y=10pt->20px) and inside bottom pill away from icon (x=150pt->300px, y=244pt->488px)
    int scrim_clean_r = clean_px[(20 * aw + 400) * 4 + 2];
    int pill_clean_r = clean_px[(488 * aw + 300) * 4 + 2];
    CHECK(scrim_clean_r >= 220);
    CHECK(pill_clean_r >= 220);
    free(clean_px);

    // Poison all live RGBA16Float slot_bt[] textures with IEEE-754 half-float quiet NaN (0x7E00) via a GPU blit while
    // leaving slots[].valid == 1, reproducing an aborted background command buffer's uninitialized private textures.
    {
      id<MTLCommandBuffer> pcb = [queue commandBuffer];
      id<MTLBlitCommandEncoder> bl = [pcb blitCommandEncoder];
      int poisoned = 0;
      for (int i = 0; i < MB_GLASS_SLOTS; i++) {
        if (!slots[i].valid || !slot_bt[i] || slot_bt[i].pixelFormat != MTLPixelFormatRGBA16Float) continue;
        NSUInteger tw = slot_bt[i].width, th = slot_bt[i].height;
        size_t cnt = (size_t)tw * (size_t)th * 4;
        id<MTLBuffer> nan_buf = [dev newBufferWithLength:cnt * sizeof(uint16_t) options:MTLResourceStorageModeShared];
        uint16_t *hp = (uint16_t *)nan_buf.contents;
        for (size_t k = 0; k < cnt; k++) hp[k] = 0x7E00u;
        [bl copyFromBuffer:nan_buf sourceOffset:0 sourceBytesPerRow:tw * 8 sourceBytesPerImage:tw * th * 8
                sourceSize:MTLSizeMake(tw, th, 1) toTexture:slot_bt[i] destinationSlice:0 destinationLevel:0
         destinationOrigin:MTLOriginMake(0, 0, 0)];
        poisoned++;
      }
      [bl endEncoding];
      [pcb commit];
      [pcb waitUntilCompleted];
      CHECK(poisoned >= 2);
    }
    // Without gpu_failed, a partial redraw over the pill hits the poisoned valid slot and turns the pill pitch black (0,0,0)
    sc[4 * MB_INST + 8] = 0.15;
    mb_host_render_dirty(120, 220, 160, 48);
    mb_render_present(sc, 5, bg[0], bg[1], bg[2]);
    present_drain();
    uint8_t *bad_px = read_texture(canvas, &aw, &ah);
    int pill_nan_r = bad_px[(488 * aw + 300) * 4 + 2];
    int pill_nan_g = bad_px[(488 * aw + 300) * 4 + 1];
    int pill_nan_b = bad_px[(488 * aw + 300) * 4 + 0];
    CHECK(pill_nan_r == 0 && pill_nan_g == 0 && pill_nan_b == 0);
    free(bad_px);

    // Flagging gpu_failed + missed (as addCompletedHandler: does when iOS rejects a background command buffer) must
    // recover on the very next stationary frame with identical instances and zero dirty rects (no scroll needed).
    atomic_store(&rw->gpu_failed, 1);
    atomic_store(&rw->missed, 1);
    int made_before = blurs_made;
    int drawn_before = present_drawn;
    mb_render_present(sc, 5, bg[0], bg[1], bg[2]);
    present_drain();
    CHECK(present_drawn == drawn_before + 1);
    CHECK(blurs_made >= made_before + 2);
    CHECK(canvas_as_whole());
    uint8_t *rec_px = read_texture(canvas, &aw, &ah);
    CHECK(rec_px[(20 * aw + 400) * 4 + 2] >= 220);
    CHECK(rec_px[(488 * aw + 300) * 4 + 2] >= 220);
    free(rec_px);

    // Background lifecycle: drawableSize stays 800x600 (preserving App Switcher snapshot), offscreen caches are freed,
    // background presents are blocked (present_drawn unchanged), and foreground resume redraws whole without scrolling.
    mb_render_background();
    CHECK(CGSizeEqualToSize(mlayer.drawableSize, CGSizeMake(800, 600)));
    CHECK(lv[0] == nil && ltmp == nil && canvas == nil && canvas_ok == 0 && shown_ok == 0);
    for (int i = 0; i < MB_GLASS_SLOTS; i++) CHECK(slot_bt[i] == nil && slots[i].valid == 0);
    drawn_before = present_drawn;
    mb_render_present(sc, 5, bg[0], bg[1], bg[2]);
    CHECK(mb_render_adaptive_step(0) == 0);
    present_drain();
    CHECK(present_drawn == drawn_before);

    mb_render_foreground();
    made_before = blurs_made;
    mb_render_present(sc, 5, bg[0], bg[1], bg[2]);
    present_drain();
    CHECK(present_drawn == drawn_before + 1);
    CHECK(blurs_made >= made_before + 2);
    CHECK(canvas_ok == 1);
    CHECK(canvas_as_whole());

    // Pending frame overwrite & drop under -fobjc-arc -O2: replacing pending in mb_render_present() /
    // mb_render_adaptive_step() and dropping pending in mb_render_background() must release the displaced MBFrame
    // outside present_mu (guarded by objc_precise_lifetime) so -[MBFrame dealloc] -> pool_give() never recursively
    // re-locks present_mu.
    {
      dispatch_semaphore_t entered = dispatch_semaphore_create(0);
      dispatch_semaphore_t gate = dispatch_semaphore_create(0);
      dispatch_async(present_q, ^{
        dispatch_semaphore_signal(entered);
        sem_wait_or_die(gate, kSemWaitMs, "gate", __LINE__);
      });
      sem_wait_or_die(entered, kSemWaitMs, "entered", __LINE__);

      sc[4 * MB_INST + 8] = 0.22;
      mb_host_render_dirty(192, 236, 16, 16);
      mb_render_present(sc, 5, bg[0], bg[1], bg[2]);
      os_unfair_lock_lock(&present_mu);
      int had_pending = rw->pending != nil;
      os_unfair_lock_unlock(&present_mu);
      CHECK(had_pending == 1);

      // Overwrite the sole-owner pending MBFrame via mb_render_present() while present_q is still blocked.
      sc[4 * MB_INST + 8] = 0.24;
      mb_host_render_dirty(192, 236, 16, 16);
      mb_render_present(sc, 5, bg[0], bg[1], bg[2]);
      os_unfair_lock_lock(&present_mu);
      int still_pending_after_present = rw->pending != nil;
      rw->ad_settle_dirty.told = 1;
      rw->ad_settle_dirty.whole = 1;
      os_unfair_lock_unlock(&present_mu);
      CHECK(still_pending_after_present == 1);

      // Overwrite the sole-owner pending MBFrame via mb_render_adaptive_step() while present_q is still blocked.
      atomic_store(&rw->ad_settling, 1);
      CHECK(mb_render_adaptive_step(0) == 1);
      atomic_store(&rw->ad_settling, 0);
      os_unfair_lock_lock(&present_mu);
      int still_pending_after_adaptive = rw->pending != nil;
      os_unfair_lock_unlock(&present_mu);
      CHECK(still_pending_after_adaptive == 1);

      // Unblock present_q once mb_render_background() clears pending so present_drain() can finish.
      dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        for (;;) {
          os_unfair_lock_lock(&present_mu);
          int still_pending = rw->pending != nil;
          os_unfair_lock_unlock(&present_mu);
          if (!still_pending) break;
          usleep(1000);
        }
        dispatch_semaphore_signal(gate);
      });

      mb_render_background();
      CHECK(atomic_load(&render_bg) == 1);
      CHECK(canvas == nil && canvas_ok == 0 && shown_ok == 0);
      for (int i = 0; i < 3; i++) {
        CHECK(bufs[i] == nil && buf_cap[i] == 0);
      }
      for (int i = 0; i < MB_WINS; i++) {
        for (int j = 0; j < MB_AD_RB_N; j++) CHECK(render_wins[i].ad_rb[j] == nil);
      }

      mb_render_foreground();
      drawn_before = present_drawn;
      made_before = blurs_made;
      mb_render_present(sc, 5, bg[0], bg[1], bg[2]);
      present_drain();
      CHECK(present_drawn == drawn_before + 1);
      CHECK(blurs_made >= made_before + 2);
      CHECK(canvas_ok == 1);
      CHECK(canvas_as_whole());
    }
    printf("apple_render_sleep_test: ios_sleep_lifecycle_and_aborted_cb_recovery ok\n");

    // Memory warning + lazy ltmp + portrait<->landscape rotation level reset:
    {
      // Verify mb_render_memory_warning drops pool_bufs, ltmp, bl_tex, read_tex, and slot_bt, then recovers cleanly.
      ensure_blur_layer(0, 64, 64);
      CHECK(bl_tex[0] != nil);
      mb_render_memory_warning();
      int any_pool = 0, any_slot = 0, any_bl = 0;
      os_unfair_lock_lock(&present_mu);
      for (int i = 0; i < MB_POOL; i++) {
        if (pool_bufs[i] != NULL || pool_caps[i] != 0) any_pool = 1;
      }
      os_unfair_lock_unlock(&present_mu);
      for (int i = 0; i < MB_GLASS_SLOTS; i++) {
        if (slot_bt[i] != nil || slots[i].valid) any_slot = 1;
      }
      for (int i = 0; i < MB_BLUR_LAYERS; i++) {
        if (bl_tex[i] != nil) any_bl = 1;
      }
      int any_ring = 0;
      for (int i = 0; i < 3; i++) {
        if (bufs[i] != nil || buf_cap[i] != 0) any_ring = 1;
      }
      CHECK(any_pool == 0);
      CHECK(any_ring == 0);
      CHECK(any_slot == 0);
      CHECK(any_bl == 0 && bl_w == 0 && bl_h == 0);
      CHECK(lv[0] == nil && lv_w == 0 && lv_h == 0);
      CHECK(ltmp == nil && read_tex == nil);

      // Subsequent frame after memory warning re-renders glass cleanly.
      mb_render_present(sc, 5, bg[0], bg[1], bg[2]);
      present_drain();
      CHECK(canvas_ok == 1);
      CHECK(canvas_as_whole());

      // Portrait -> landscape rotation must reset obsolete height rather than growing to square max(W,H)^2,
      // and ensure_levels must keep ltmp nil until ensure_ltmp allocates only the needed dimensions.
      glass_free();
      at_w = 400.0; at_h = 800.0; at_scale = 1.0;
      ensure_levels(400, 800, 400, 800);
      CHECK(lv_w == 400 && lv_h == 800);
      CHECK(ltmp == nil);
      at_w = 800.0; at_h = 400.0; at_scale = 1.0;
      ensure_levels(800, 200, 800, 400);
      CHECK(lv_w == 800 && lv_h <= 400);
      CHECK(ltmp == nil);
      ensure_ltmp(200, 100);
      CHECK(ltmp != nil && (int)ltmp.width == 200 && (int)ltmp.height == 100);
      glass_free();
    }
    printf("apple_render_sleep_test: memory_warning_and_rotation_levels ok\n");

    // 3. Wedged-GPU bounded waits: when all 3 inflight permits are held by a saturated/wedged GPU,
    //    draw_frame (async & tx), mb_render_background, mb_render_trim, and overwrite atlas_flush must
    //    all return within their bounded timeouts without deadlocking, losing queued atlas ops, or
    //    leaking/over-signaling semaphore permits.
    {
      int sv_frame = inflight_wait_frame_ms, sv_tx = inflight_wait_tx_ms;
      int sv_drain = inflight_wait_drain_ms, sv_atlas = inflight_wait_atlas_ms;
      inflight_wait_frame_ms = 30;
      inflight_wait_tx_ms = 25;
      inflight_wait_drain_ms = 35;
      inflight_wait_atlas_ms = 30;

      // Ensure a clean baseline frame first.
      mb_render_set_size(400, 300, 2);
      mb_render_present(sc, 5, bg[0], bg[1], bg[2]);
      present_drain();
      CHECK(inflight_drain_bounded(3, 3000) == 1);

      // Hold all 3 inflight permits to simulate a completely wedged GPU.
      for (int i = 0; i < 3; i++) sem_wait_or_die(inflight, kSemWaitMs, "inflight (wedged)", __LINE__);

      // (a) Async draw_frame times out cleanly without deadlocking present_drain().
      int drawn_b = present_drawn;
      int32_t drop_b = mb_host_frames_dropped();
      int32_t busy_b = atomic_load(&present_busy), repl_b = atomic_load(&present_replaced),
              res_b = atomic_load(&present_resource_failed);
      double t0 = CACurrentMediaTime();
      sc[4 * MB_INST + 8] = 0.31;
      mb_host_render_dirty(0, 0, 400, 300);
      mb_render_present(sc, 5, bg[0], bg[1], bg[2]);
      present_drain();
      double dt_frame = (CACurrentMediaTime() - t0) * 1000.0;
      CHECK(dt_frame < kWedgedWaitBoundMs);
      CHECK(present_drawn == drawn_b);
      CHECK(mb_host_frames_dropped() > drop_b);
      CHECK(atomic_load(&rw->missed) == 1);
      // (skipped on a wedged GPU: busy, not replaced; the classes add up to the old count's rise)
      CHECK(atomic_load(&present_busy) > busy_b && atomic_load(&present_replaced) == repl_b);
      CHECK(mb_host_frames_dropped() - drop_b == (atomic_load(&present_busy) - busy_b) +
                                                  (atomic_load(&present_replaced) - repl_b) +
                                                  (atomic_load(&present_resource_failed) - res_b));

      // (b) Transaction draw_frame (tx == 1) also bounds its wait on the main thread.
      drop_b = mb_host_frames_dropped();
      busy_b = atomic_load(&present_busy);
      t0 = CACurrentMediaTime();
      mlayer.presentsWithTransaction = YES;
      sc[4 * MB_INST + 8] = 0.33;
      mb_render_present(sc, 5, bg[0], bg[1], bg[2]);
      mlayer.presentsWithTransaction = NO;
      double dt_tx = (CACurrentMediaTime() - t0) * 1000.0;
      CHECK(dt_tx < kWedgedWaitBoundMs);
      CHECK(present_drawn == drawn_b);
      CHECK(mb_host_frames_dropped() > drop_b);
      CHECK(atomic_load(&present_busy) > busy_b);

      // (c) mb_render_background() returns quickly without Watchdog hang and frees caches.
      t0 = CACurrentMediaTime();
      mb_render_background();
      double dt_bg = (CACurrentMediaTime() - t0) * 1000.0;
      CHECK(dt_bg < kWedgedWaitBoundMs);
      CHECK(atomic_load(&render_bg) == 1);
      CHECK(canvas == nil && lv[0] == nil);
      mb_render_foreground();

      // (d) mb_render_trim() returns quickly without deadlock and shrinks drawableSize to 1x1.
      t0 = CACurrentMediaTime();
      mb_render_trim();
      double dt_trim = (CACurrentMediaTime() - t0) * 1000.0;
      CHECK(dt_trim < kWedgedWaitBoundMs);
      CHECK(CGSizeEqualToSize(mlayer.drawableSize, CGSizeMake(1, 1)));
      mb_render_set_size(400, 300, 2);

      // (e) Overwrite atlas_flush times out cleanly without popping the op or corrupting atlas/slots.
      uint8_t glyph_a[16 * 16];
      uint8_t glyph_b[16 * 16];
      memset(glyph_a, 0xAA, sizeof glyph_a);
      memset(glyph_b, 0x55, sizeof glyph_b);
      mb_atlas_upload(0, 0, 0, 16, 16, glyph_a);
      CHECK(atlas_flush(atlas_seq, 0) == 1);  // non-overwrite succeeds immediately even while GPU is wedged
      slots[0].valid = 1;
      mb_atlas_upload(0, 0, 0, 16, 16, glyph_b);  // overwrites (0,0,16,16)
      uint64_t ow_seq = atlas_seq;
      t0 = CACurrentMediaTime();
      int flushed = atlas_flush(ow_seq, 0);
      double dt_atlas = (CACurrentMediaTime() - t0) * 1000.0;
      CHECK(flushed == 0);
      CHECK(dt_atlas < kWedgedWaitBoundMs);
      CHECK(slots[0].valid == 1);  // not invalidated before drain succeeded

      // Release all 3 simulated GPU permits -> verify exact permit conservation (3 available, not 2 or 4).
      for (int i = 0; i < 3; i++) dispatch_semaphore_signal(inflight);
      int got_permits = 0;
      for (int i = 0; i < 4; i++) {
        if (dispatch_semaphore_wait(inflight, DISPATCH_TIME_NOW) == 0) got_permits++;
      }
      for (int i = 0; i < got_permits; i++) dispatch_semaphore_signal(inflight);
      CHECK(got_permits == 3);

      // Now the previously deferred overwrite op must still be queued and succeed immediately.
      CHECK(atlas_flush(ow_seq, 0) == 1);
      CHECK(slots[0].valid == 0);

      inflight_wait_frame_ms = sv_frame;
      inflight_wait_tx_ms = sv_tx;
      inflight_wait_drain_ms = sv_drain;
      inflight_wait_atlas_ms = sv_atlas;
    }
    printf("apple_render_sleep_test: wedged_gpu_bounded_waits ok\n");

    // 4. Metal allocation nil guards (OOM / unified-memory pressure) across ring_put, ensure_canvas,
    //    blur levels, ltmp, glass slots, adaptive/veil textures, blur layers (kind 14/15), and
    //    foreground lens (kind 8), followed by clean full recovery once allocations succeed again.
    {
      // (a) ring_put allocation failure must not crash or corrupt buf_cap[].
      present_drain();
      for (int i = 0; i < 3; i++) {
        bufs[i] = nil;
        buf_cap[i] = 0;
      }
      int32_t drop_b = mb_host_frames_dropped();
      mb_test_fail_alloc = 1;
      sc[4 * MB_INST + 8] = 0.41;
      mb_render_present(sc, 5, bg[0], bg[1], bg[2]);
      present_drain();
      CHECK(mb_test_fail_alloc == 0);
      CHECK(mb_host_frames_dropped() > drop_b);
      CHECK(bufs[buf_i] == nil && buf_cap[buf_i] == 0);
      CHECK(inflight_drain_bounded(3, 3000) == 1);

      // (b) ensure_canvas failure on a glass frame must skip cleanly (never blit from framebufferOnly drawable).
      canvas = nil;
      canvas_ok = 0;
      drop_b = mb_host_frames_dropped();
      // First call inside draw_frame allocates ring buffer (succeeds), then ensure_canvas fails.
      // Pre-allocate ring buffers so mb_test_fail_alloc = 1 deterministically hits ensure_canvas.
      mb_render_present(sc, 5, bg[0], bg[1], bg[2]);
      present_drain();
      CHECK(canvas != nil);
      canvas = nil;
      canvas_ok = 0;
      mb_test_fail_alloc = 1;
      sc[4 * MB_INST + 8] = 0.43;
      mb_render_present(sc, 5, bg[0], bg[1], bg[2]);
      present_drain();
      CHECK(mb_test_fail_alloc == 0);
      CHECK(canvas == nil);
      CHECK(mb_host_frames_dropped() > drop_b);
      CHECK(inflight_drain_bounded(3, 3000) == 1);

      // (c) ensure_canvas failure on a non-glass frame falls back to direct drawable render cleanly.
      float solid_sc[2 * MB_INST];
      rect_at(solid_sc + 0 * MB_INST, 0, 0, 400, 300, 0, bg[0], bg[1], bg[2], 0);
      rect_at(solid_sc + 1 * MB_INST, 20, 20, 120, 40, 0, 0.2, 0.4, 0.8, 0);
      mb_host_render_dirty(20, 20, 120, 40);
      mb_test_fail_alloc = 1;
      mb_render_present(solid_sc, 2, bg[0], bg[1], bg[2]);
      present_drain();
      CHECK(mb_test_fail_alloc == 0);
      CHECK(inflight_drain_bounded(3, 3000) == 1);

      // (d) Persistent OOM on glass/blur/adaptive/veil/blur-layer/lens allocations while canvas exists:
      //     must not crash or trigger Metal validation abort.
      mb_render_present(sc, 5, bg[0], bg[1], bg[2]);
      present_drain();
      CHECK(canvas != nil);
      glass_free();
      float complex_sc[10 * MB_INST];
      memcpy(complex_sc, sc, 5 * MB_INST * sizeof(float));
      // Add blur layer push (kind 14) + child + pop (kind 15)
      rect_at(complex_sc + 5 * MB_INST, 10, 10, 100, 60, 14, 1, 1, 1, 0);
      complex_sc[5 * MB_INST + 7] = 6.0f;
      rect_at(complex_sc + 6 * MB_INST, 20, 20, 40, 20, 0, 0.8, 0.2, 0.2, 0);
      rect_at(complex_sc + 7 * MB_INST, 10, 10, 100, 60, 15, 1, 1, 1, 0);
      // Add foreground lens (kind 8) + 1 child
      rect_at(complex_sc + 8 * MB_INST, 150, 100, 80, 40, 8, 1, 1, 1, 0);
      complex_sc[8 * MB_INST + 12] = 1.0f;
      complex_sc[8 * MB_INST + 7] = 4.0f;
      rect_at(complex_sc + 9 * MB_INST, 160, 110, 40, 20, 0, 0.2, 0.7, 0.3, 0);
      // Make glass pill adaptive to exercise ensure_ad_tex / ad_rb nil guards too.
      complex_sc[3 * MB_INST + 14] = -1.0f;

      mb_test_fail_alloc = -1;
      mb_host_render_dirty(0, 0, 400, 300);
      mb_render_present(complex_sc, 10, bg[0], bg[1], bg[2]);
      present_drain();
      mb_test_fail_alloc = 0;
      CHECK(inflight_drain_bounded(3, 3000) == 1);

      // (e) Full recovery once memory pressure clears.
      mb_host_render_dirty(0, 0, 400, 300);
      mb_render_present(sc, 5, bg[0], bg[1], bg[2]);
      present_drain();
      CHECK(canvas_ok == 1);
      CHECK(canvas_as_whole());
    }
    printf("apple_render_sleep_test: metal_alloc_nil_guards_and_recovery ok\n");

    // 5. GPU command buffer error exponential backoff: consecutive failures throttle retries instead of
    //    flooding a wedged GPU, deduplicate retry timers, and reset streak immediately on success or foreground.
    {
      int sv_base = gpu_backoff_base_ms, sv_max = gpu_backoff_max_ms;
      gpu_backoff_base_ms = 25;
      gpu_backoff_max_ms = 100;
      CHECK(gpu_backoff_delay_ms(0) == 0);
      CHECK(gpu_backoff_delay_ms(1) == 25);
      CHECK(gpu_backoff_delay_ms(2) == 50);
      CHECK(gpu_backoff_delay_ms(3) == 100);
      CHECK(gpu_backoff_delay_ms(4) == 100);
      CHECK(gpu_backoff_delay_ms(10) == 100);

      // The windows a failure opens made a minute long: the frame presented in one is presented in it however long
      // the machine takes to get there (a 25ms one was missed on a loaded CI runner, and the frame drawn); the window
      // then ends when the test says, not when a sleep is assumed to have outlasted it.
      gpu_backoff_base_ms = 60000;
      gpu_backoff_max_ms = 240000;
      uint64_t fail_at_us = (uint64_t)(CACurrentMediaTime() * 1e6);
      record_failure(rw);
      CHECK(atomic_load(&rw->gpu_failed) == 1);
      CHECK(atomic_load(&rw->gpu_fail_streak) == 1);
      CHECK(atomic_load(&rw->gpu_backoff_until_us) >= fail_at_us + 60000000ULL);
      os_unfair_lock_lock(&gpu_retry_mu);
      uint64_t due0 = gpu_retry_state[0].due_us;
      os_unfair_lock_unlock(&gpu_retry_mu);
      CHECK(due0 > 0);

      // Presenting during the backoff window must drop cleanly instead of submitting to the GPU.
      int drawn_b = present_drawn;
      int32_t drop_b = mb_host_frames_dropped();
      sc[4 * MB_INST + 8] = 0.51;
      mb_render_present(sc, 5, bg[0], bg[1], bg[2]);
      present_drain();
      CHECK(present_drawn == drawn_b);
      CHECK(mb_host_frames_dropped() > drop_b);
      CHECK(canvas_ok == 0);

      // Second consecutive failure escalates streak to 2 (twice the base) and pushes retry deadline out past the new
      // window.
      os_unfair_lock_lock(&gpu_retry_mu);
      uint64_t due1 = gpu_retry_state[0].due_us;
      os_unfair_lock_unlock(&gpu_retry_mu);
      record_failure(rw);
      CHECK(atomic_load(&rw->gpu_fail_streak) == 2);
      os_unfair_lock_lock(&gpu_retry_mu);
      uint64_t due2 = gpu_retry_state[0].due_us;
      os_unfair_lock_unlock(&gpu_retry_mu);
      CHECK(due2 >= due1);

      // After backoff expires, a successful Metal frame resets streak and backoff to 0. (Expired here: its deadline
      // put in the past, as the clock would have it once the window had gone by.)
      atomic_store(&rw->gpu_backoff_until_us, 1);
      sc[4 * MB_INST + 8] = 0.53;
      mb_render_present(sc, 5, bg[0], bg[1], bg[2]);
      present_drain();
      CHECK(inflight_drain_bounded(3, 3000) == 1);
      CHECK(present_drawn == drawn_b + 1);
      CHECK(atomic_load(&rw->gpu_fail_streak) == 0);
      CHECK(atomic_load(&rw->drop_streak) == 0);
      CHECK(atomic_load(&rw->gpu_backoff_until_us) == 0);
      CHECK(canvas_ok == 1);
      CHECK(canvas_as_whole());

      // Foreground resume clears any pending backoff and supersedes any queued retry timer immediately.
      record_failure(rw);
      CHECK(atomic_load(&rw->gpu_fail_streak) == 1);
      mb_render_background();
      mb_render_foreground();
      CHECK(atomic_load(&rw->gpu_fail_streak) == 0);
      CHECK(atomic_load(&rw->drop_streak) == 0);
      CHECK(atomic_load(&rw->gpu_backoff_until_us) == 0);
      os_unfair_lock_lock(&gpu_retry_mu);
      uint64_t due_fg = gpu_retry_state[0].due_us;
      os_unfair_lock_unlock(&gpu_retry_mu);
      CHECK(due_fg == 0);

      // mb_render_forget() on a secondary window cancels its queued retry and bumps generation without touching the lock.
      gpu_schedule_retry(&render_wins[1], 40);
      os_unfair_lock_lock(&gpu_retry_mu);
      uint32_t gen_before = gpu_retry_state[1].gen;
      uint64_t due_w1 = gpu_retry_state[1].due_us;
      os_unfair_lock_unlock(&gpu_retry_mu);
      CHECK(due_w1 > 0);
      mb_render_forget(1);
      os_unfair_lock_lock(&gpu_retry_mu);
      uint32_t gen_after = gpu_retry_state[1].gen;
      uint64_t due_w1_after = gpu_retry_state[1].due_us;
      os_unfair_lock_unlock(&gpu_retry_mu);
      CHECK(gen_after == gen_before + 1);
      CHECK(due_w1_after == 0);
      CHECK(render_wins[1].ad_rb_cur == -1);

      gpu_backoff_base_ms = sv_base;
      gpu_backoff_max_ms = sv_max;
    }
    printf("apple_render_sleep_test: gpu_error_exponential_backoff ok\n");

    // 6. Dropped frame partial-dirty consistency (P0 regression):
    //    Dropping a frame that updated rect A (either by inflight timeout or ring_put OOM) MUST invalidate `cv_ok`
    //    so a subsequent frame with only dirty rect B redraws the whole canvas and never leaves rect A stale.
    {
      int sv_frame = inflight_wait_frame_ms;
      for (int mode = 0; mode < 2; mode++) {
        float sc3[3 * MB_INST];
        rect_at(sc3 + 0 * MB_INST, 0, 0, 400, 300, 0, bg[0], bg[1], bg[2], 0);
        rect_at(sc3 + 1 * MB_INST, 20, 20, 100, 40, 0, 0.2, 0.3, 0.4, 0);
        rect_at(sc3 + 2 * MB_INST, 200, 200, 100, 40, 0, 0.2, 0.3, 0.4, 0);
        // Frame 0: whole frame, Frame 1: partial dirty change so non-glass scene populates retained `canvas` (`cv_ok=1`).
        mb_host_render_dirty(0, 0, 400, 300);
        mb_render_present(sc3, 3, bg[0], bg[1], bg[2]);
        present_drain();
        sc3[1 * MB_INST + 9] = 0.35f;
        mb_host_render_dirty(20, 20, 100, 40);
        mb_render_present(sc3, 3, bg[0], bg[1], bg[2]);
        present_drain();
        CHECK(inflight_drain_bounded(3, 3000) == 1);
        CHECK(canvas_ok == 1 && canvas_as_whole());

        // Frame 2: change rect A only (dirty A) -> dropped.
        sc3[1 * MB_INST + 8] = 0.95f;
        mb_host_render_dirty(20, 20, 100, 40);
        int d0 = present_drawn;
        if (mode == 0) {
          inflight_wait_frame_ms = 30;
          for (int i = 0; i < 3; i++) sem_wait_or_die(inflight, kSemWaitMs, "inflight (dirty drop)", __LINE__);
          mb_render_present(sc3, 3, bg[0], bg[1], bg[2]);
          present_drain();
          for (int i = 0; i < 3; i++) dispatch_semaphore_signal(inflight);
          inflight_wait_frame_ms = sv_frame;
        } else {
          present_drain();
          for (int i = 0; i < 3; i++) {
            bufs[i] = nil;
            buf_cap[i] = 0;
          }
          mb_test_fail_alloc = 1;
          mb_render_present(sc3, 3, bg[0], bg[1], bg[2]);
          present_drain();
          mb_test_fail_alloc = 0;
        }
        CHECK(present_drawn == d0);
        CHECK(canvas_ok == 0);

        // Frame 3: change rect B only (dirty B) -> must redraw whole canvas so rect A's update is never lost.
        sc3[2 * MB_INST + 9] = 0.95f;
        mb_host_render_dirty(200, 200, 100, 40);
        mb_render_present(sc3, 3, bg[0], bg[1], bg[2]);
        present_drain();
        CHECK(inflight_drain_bounded(3, 3000) == 1);
        CHECK(canvas_ok == 1);
        CHECK(canvas_as_whole());
      }
      inflight_wait_frame_ms = sv_frame;
    }
    printf("apple_render_sleep_test: dropped_frame_partial_dirty_consistency ok\n");

    // 7. Dropped-frame & stretched-backoff automatic host retry (P1 regression):
    //    (A) A wedged GPU drops the app's final change before idle -> retry timer fires `mb_host_gpu_failed` automatically.
    //    (B) Two rapid failures stretch backoff (`25ms -> 50ms`) -> earlier 25ms timer is superseded so the retry fires
    //        AFTER the 50ms backoff window, drawing the frame and clearing `gpu_fail_streak` on every iteration.
    {
      int sv_frame = inflight_wait_frame_ms, sv_base = gpu_backoff_base_ms, sv_max = gpu_backoff_max_ms;
      gpu_backoff_base_ms = 25;
      gpu_backoff_max_ms = 1000;
      pump_main_ms(120);  // flush any earlier test timers

      // (A) Wedged GPU drops last frame before app goes idle -> host retry callback fires after recovery.
      inflight_wait_frame_ms = 30;
      for (int i = 0; i < 3; i++) sem_wait_or_die(inflight, kSemWaitMs, "inflight (retry backoff)", __LINE__);
      int calls0 = atomic_load(&gpu_retry_calls);
      sc[4 * MB_INST + 8] = 0.61f;
      mb_host_render_dirty(0, 0, 400, 300);
      mb_render_present(sc, 5, bg[0], bg[1], bg[2]);
      present_drain();
      for (int i = 0; i < 3; i++) dispatch_semaphore_signal(inflight);
      inflight_wait_frame_ms = sv_frame;
      CHECK(pump_main_until(^{ return atomic_load(&gpu_retry_calls) > calls0; }, 3000));

      // (B) Two consecutive failures 5ms apart: run 5 trials to verify zero lost-retry race.
      for (int trial = 0; trial < 5; trial++) {
        pump_main_ms(80);
        int handled = atomic_load(&gpu_retry_calls);
        int drawn0 = present_drawn;
        record_failure(rw);
        pump_main_ms(5);
        record_failure(rw);
        double t0 = CACurrentMediaTime();
        // (as long as a loaded machine may take to run the retry: what it asserts is that one comes and draws)
        while (CACurrentMediaTime() - t0 < 3.0 && present_drawn == drawn0) {
          CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.005, false);
          int now_calls = atomic_load(&gpu_retry_calls);
          if (now_calls > handled) {
            handled = now_calls;
            sc[4 * MB_INST + 8] = 0.15f + 0.02f * trial;
            mb_render_present(sc, 5, bg[0], bg[1], bg[2]);
            present_drain();
          }
        }
        CHECK(inflight_drain_bounded(3, 3000) == 1);
        CHECK(present_drawn > drawn0);
        CHECK(atomic_load(&rw->gpu_fail_streak) == 0);
      }

      gpu_backoff_base_ms = sv_base;
      gpu_backoff_max_ms = sv_max;
      inflight_wait_frame_ms = sv_frame;
    }
    printf("apple_render_sleep_test: dropped_frame_and_backoff_retry_scheduling ok\n");

    // 8. Transient OOM degraded glass recovery & `read_of` NULL zero-init safety (P1 regressions):
    //    (A) OOM while content under liquid glass changes blue->red must mark the frame degraded (`cv_ok=0`, slots
    //        invalidated, retry scheduled) so subsequent unrelated partial redraws produce pixel-exact output (0 diff).
    //    (B) `read_of` / `read_texture` returning NULL on OOM always zero `*pw`/`*ph` so callers never dereference NULL.
    {
      glass_forget();
      float sc8[5 * MB_INST];
      memcpy(sc8, sc, sizeof sc8);
      rect_at(sc8 + 1 * MB_INST, 100, 210, 200, 60, 0, 0.10, 0.10, 0.60, 0);
      for (int k = 0; k < 2; k++) {
        mb_host_render_dirty(0, 0, 400, 300);
        mb_render_present(sc8, 5, bg[0], bg[1], bg[2]);
        present_drain();
      }
      CHECK(inflight_drain_bounded(3, 3000) == 1);
      CHECK(canvas_as_whole());

      // Transient OOM while content under glass pill changes blue -> red.
      for (int j = 0; j < 4; j++) lv[j] = nil;
      lv_w = lv_h = 0;
      ltmp = nil;
      sc8[1 * MB_INST + 8] = 0.90f;
      sc8[1 * MB_INST + 9] = 0.10f;
      sc8[1 * MB_INST + 10] = 0.10f;
      int calls_oom = atomic_load(&gpu_retry_calls);
      mb_test_fail_alloc = -1;
      mb_host_render_dirty(100, 210, 200, 60);
      mb_render_present(sc8, 5, bg[0], bg[1], bg[2]);
      present_drain();
      mb_test_fail_alloc = 0;
      CHECK(inflight_drain_bounded(3, 3000) == 1);
      CHECK(canvas_ok == 0);
      for (int i = 0; i < MB_GLASS_SLOTS; i++) CHECK(slots[i].valid == 0);

      // Memory recovers; unrelated partial dirty redraw must redraw whole canvas with 0 bytes difference.
      for (int k = 0; k < 3; k++) {
        sc8[4 * MB_INST + 8] = 0.12f + 0.05f * k;
        mb_host_render_dirty(192, 236, 16, 16);
        mb_render_present(sc8, 5, bg[0], bg[1], bg[2]);
        present_drain();
      }
      CHECK(inflight_drain_bounded(3, 3000) == 1);
      CHECK(canvas_ok == 1);
      CHECK(canvas_as_whole());
      CHECK(pump_main_until(^{ return atomic_load(&gpu_retry_calls) > calls_oom; }, 3000));

      // (B) read_of & read_texture NULL return zero-init *pw/*ph even when caller passes uninitialized sentinel values.
      int rw_out = 9999, rh_out = 9999;
      read_tex = nil;
      mb_test_fail_alloc = -1;
      uint8_t *px_ro = read_of(sc8, 5, bg, 1.0, 400, 300, 2.0, 0, &rw_out, &rh_out);
      CHECK(px_ro == NULL && rw_out == 0 && rh_out == 0);
      rw_out = 9999;
      rh_out = 9999;
      uint8_t *px_rt = read_texture(canvas, &rw_out, &rh_out);
      CHECK(px_rt == NULL && rw_out == 0 && rh_out == 0);
      mb_test_fail_alloc = 0;

      // (C) mb_render_draw_timed bounds inflight wait when GPU is wedged.
      int sv_atlas = inflight_wait_atlas_ms;
      inflight_wait_atlas_ms = 30;
      for (int i = 0; i < 3; i++) sem_wait_or_die(inflight, kSemWaitMs, "inflight (draw_timed)", __LINE__);
      double timed[2] = {99.0, 99.0};
      double t0 = CACurrentMediaTime();
      mb_render_draw_timed(sc8, 5, bg[0], bg[1], bg[2], timed);
      double dt_timed = (CACurrentMediaTime() - t0) * 1000.0;
      for (int i = 0; i < 3; i++) dispatch_semaphore_signal(inflight);
      inflight_wait_atlas_ms = sv_atlas;
      CHECK(dt_timed < kWedgedWaitBoundMs);
      CHECK(timed[0] == 0.0 && timed[1] == 0.0);
    }
    printf("apple_render_sleep_test: transient_oom_degraded_glass_recovery_and_read_null_safety ok\n");

    // 9. Persistent OOM exponential backoff (R2 P1 regression):
    //    When allocations fail continuously while an idle app only presents on host retries, `drop_streak` backs off
    //    exponentially (base -> 2x -> 4x -> ... -> cap) instead of spinning at a fixed 50ms interval, then resets to 0
    //    as soon as a clean frame draws after memory recovers.
    {
      int sv_base = gpu_backoff_base_ms, sv_max = gpu_backoff_max_ms;
      gpu_backoff_base_ms = 50;
      gpu_backoff_max_ms = 1000;
      pump_main_ms(120);
      canvas = nil;
      canvas_ok = 0;
      glass_free();
      atomic_store(&rw->drop_streak, 0);
      int calls0 = atomic_load(&gpu_retry_calls);
      int handled = calls0;
      mb_test_fail_alloc = -1;
      mb_host_render_dirty(0, 0, 400, 300);
      mb_render_present(sc, 5, bg[0], bg[1], bg[2]);
      present_drain();
      // Run 1.5s of persistent OOM driving host retries: exponential backoff (50+100+200+400+800 = 1550ms)
      // must keep host retries <= 6 (vs ~25+ without backoff).
      double t0 = CACurrentMediaTime();
      while (CACurrentMediaTime() - t0 < 1.5) {
        CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.005, false);
        int now_calls = atomic_load(&gpu_retry_calls);
        if (now_calls > handled) {
          handled = now_calls;
          mb_render_present(sc, 5, bg[0], bg[1], bg[2]);
          present_drain();
        }
      }
      int oom_retries = atomic_load(&gpu_retry_calls) - calls0;
      CHECK(oom_retries >= 2 && oom_retries <= 6);
      CHECK(atomic_load(&rw->drop_streak) >= 3);
      mb_test_fail_alloc = 0;

      // Once memory recovers, a clean frame resets drop_streak to 0 and matches whole redraw.
      mb_host_render_dirty(0, 0, 400, 300);
      mb_render_present(sc, 5, bg[0], bg[1], bg[2]);
      present_drain();
      CHECK(inflight_drain_bounded(3, 3000) == 1);
      CHECK(atomic_load(&rw->drop_streak) == 0);
      CHECK(canvas_ok == 1 && canvas_as_whole());

      gpu_backoff_base_ms = sv_base;
      gpu_backoff_max_ms = sv_max;
    }
    printf("apple_render_sleep_test: persistent_oom_exponential_backoff ok\n");

    // 10. Wave G5 zero GPU residency on trim + mb_render_forget() monotonic win_ad_rb_epoch:
    {
      shown_ok = 0;
      mb_render_set_size(400, 300, 2.0);
      mb_host_render_dirty(0, 0, 400, 300);
      mb_render_present(sc, 5, bg[0], bg[1], bg[2]);
      present_drain();
      size_t gpu_before = 0;
      if (canvas) gpu_before += (size_t)canvas.allocatedSize;
      for (int i = 0; i < 3; i++) if (bufs[i]) gpu_before += (size_t)bufs[i].allocatedSize;
      for (int i = 0; i < 4; i++) if (lv[i]) gpu_before += (size_t)lv[i].allocatedSize;
      for (int i = 0; i < MB_GLASS_SLOTS; i++) if (slot_bt[i]) gpu_before += (size_t)slot_bt[i].allocatedSize;
      CHECK(bufs[0] != nil || bufs[1] != nil || bufs[2] != nil);
      CHECK(gpu_before > 0);
      mb_render_trim();
      size_t gpu_after = 0;
      if (canvas) gpu_after += (size_t)canvas.allocatedSize;
      for (int i = 0; i < 3; i++) {
        CHECK(bufs[i] == nil && buf_cap[i] == 0);
        if (bufs[i]) gpu_after += (size_t)bufs[i].allocatedSize;
      }
      for (int i = 0; i < 4; i++) if (lv[i]) gpu_after += (size_t)lv[i].allocatedSize;
      for (int i = 0; i < MB_GLASS_SLOTS; i++) if (slot_bt[i]) gpu_after += (size_t)slot_bt[i].allocatedSize;
      CHECK(gpu_after == 0);
      int any_pool = 0;
      os_unfair_lock_lock(&present_mu);
      for (int i = 0; i < MB_POOL; i++) {
        if (pool_bufs[i] != NULL || pool_caps[i] != 0) any_pool = 1;
      }
      os_unfair_lock_unlock(&present_mu);
      CHECK(any_pool == 0);
      mb_render_set_size(400, 300, 2.0);
      mb_host_render_dirty(0, 0, 400, 300);
      mb_render_present(sc, 5, bg[0], bg[1], bg[2]);
      present_drain();
      CHECK(inflight_drain_bounded(3, 3000) == 1);
      CHECK(canvas_ok == 1 && canvas_as_whole());

      // mb_render_forget() keeps win_ad_rb_epoch monotonic outside MBRenderWin so late handlers never match.
      unsigned ep_captured = atomic_load(&win_ad_rb_epoch[1]);
      atomic_store(&win_ad_rb_epoch[1], ep_captured + 7);
      unsigned ep_before_forget = atomic_load(&win_ad_rb_epoch[1]);
      mb_render_forget(1);
      CHECK(atomic_load(&win_ad_rb_epoch[1]) == ep_before_forget + 1);
      CHECK(atomic_load(&win_ad_rb_epoch[1]) != ep_captured);
      CHECK(atomic_load(&win_ad_rb_epoch[1]) != ep_before_forget);
      printf("apple_render_sleep_test: wave_g5_trim_and_forget_ad_rb_epoch ok (reclaimed=%.1f KB -> 0 KB)\n",
             (double)gpu_before / 1024.0);
    }

    // 11. Wave G6 emergency solid-glass keep-alive (no solid<->glass oscillation, bounded expiry + wake, forget safety):
    {
      uint64_t sv_win_us = gpu_unhealthy_window_us;
      int sv_base_ms = gpu_backoff_base_ms;
      // 11a. P1-1 regression: once OOM arms keep-alive, subsequent clean Metal frames must NOT clear it prematurely
      // (preventing glass->OOM->solid->glass oscillation). Use a 10s window so slow CI VMs never expire mid-loop.
      gpu_unhealthy_window_us = 10000000ULL;
      gpu_backoff_base_ms = 5;
      atomic_store(&gpu_unhealthy_until_us, 0);
      CHECK(mb_render_gpu_unhealthy() == 0);

      mb_render_trim();
      shown_ok = 0;
      mb_test_fail_alloc = -1;
      mb_host_render_dirty(0, 0, 400, 300);
      mb_render_present(sc, 5, bg[0], bg[1], bg[2]);
      present_drain();
      CHECK(mb_render_gpu_unhealthy() == 1);
      mb_test_fail_alloc = 0;

      // Simulate 5 real Metal-completed clean frames while window is active: unhealthy must stay 1 with 0 flips!
      int flips = 0;
      int prev_u = mb_render_gpu_unhealthy();
      int drawn_before = present_drawn;
      for (int f = 0; f < 5; f++) {
        shown_ok = 0;
        mb_host_render_dirty(0, 0, 400, 300);
        mb_render_present(sc, 5, bg[0], bg[1], bg[2]);
        present_drain();
        CHECK(inflight_drain_bounded(3, 3000) == 1);
        int cur_u = mb_render_gpu_unhealthy();
        if (cur_u != prev_u) flips++;
        prev_u = cur_u;
      }
      CHECK(present_drawn == drawn_before + 5);
      CHECK(flips == 0 && mb_render_gpu_unhealthy() == 1);

      // 11b. Bounded expiry clears unhealthy=0 and its own coalesced timer wakes an idle host to restore glass.
      pump_main_ms(30);  // drain any earlier 5ms OOM backoff retry first
      atomic_store(&gpu_unhealthy_until_us, 0);
      atomic_fetch_add(&gpu_unhealthy_timer_gen, 1);
      gpu_unhealthy_window_us = 120000ULL;  // 120ms expiry window
      int calls_before_exp = atomic_load(&gpu_retry_calls);
      gpu_mark_unhealthy();
      CHECK(mb_render_gpu_unhealthy() == 1);
      // (past 120ms + 50ms grace, however long a loaded machine takes to run its timer)
      pump_main_until(^{ return mb_render_gpu_unhealthy() == 0 && atomic_load(&gpu_retry_calls) > calls_before_exp; },
                      5000);
      CHECK(mb_render_gpu_unhealthy() == 0);
      CHECK(atomic_load(&gpu_retry_calls) > calls_before_exp);

      // 11c. P1-2 regression: closed slot's stale gpu_fail_streak after mb_render_forget(1) must NEVER permanently
      // keep the app in unhealthy=1 once the timed window expires, and win_forget_epoch[1] bumps strictly on forget.
      unsigned fep1_before = atomic_load(&win_forget_epoch[1]);
      unsigned fep0_before = atomic_load(&win_forget_epoch[0]);
      mb_render_forget(1);
      CHECK(atomic_load(&win_forget_epoch[1]) == fep1_before + 1);
      CHECK(atomic_load(&win_forget_epoch[0]) == fep0_before);
      atomic_store(&render_wins[1].gpu_fail_streak, 1);
      CHECK(mb_render_gpu_unhealthy() == 0);
      atomic_store(&render_wins[1].gpu_fail_streak, 0);

      // 11d. R2 P1-1 regression: memory_warning() increments win_ad_rb_epoch[0] via glass_free(), but MUST NOT bump
      // win_forget_epoch[0] or drop the Metal completion handler of an open window!
      unsigned adep0_before = atomic_load(&win_ad_rb_epoch[0]);
      fep0_before = atomic_load(&win_forget_epoch[0]);
      atomic_store(&render_wins[0].gpu_fail_streak, 2);
      shown_ok = 0;
      mb_host_render_dirty(0, 0, 400, 300);
      mb_render_present(sc, 5, bg[0], bg[1], bg[2]);
      mb_render_memory_warning();
      present_drain();
      CHECK(inflight_drain_bounded(3, 3000) == 1);
      CHECK(atomic_load(&win_ad_rb_epoch[0]) > adep0_before);
      CHECK(atomic_load(&win_forget_epoch[0]) == fep0_before);
      CHECK(atomic_load(&render_wins[0].gpu_fail_streak) == 0);

      // 11e. Non-OOM frame drop / in-flight timeout streak retries with backoff WITHOUT marking GPU unhealthy
      // (solid-glass fallback is reserved for OOM / Metal command-buffer errors, never compositor/frame stutter).
      {
        int sv_wait_ms = inflight_wait_frame_ms;
        inflight_wait_frame_ms = 5;
        gpu_unhealthy_window_us = 10000000ULL;
        atomic_store(&gpu_unhealthy_until_us, 0);
        atomic_store(&render_wins[0].drop_streak, 0);
        atomic_store(&render_wins[0].gpu_backoff_until_us, 0);
        int dropped_before = atomic_load(&present_dropped);
        int retry_before = atomic_load(&gpu_retry_calls);
        for (int k = 0; k < 3; k++) sem_wait_or_die(inflight, kSemWaitMs, "inflight (drop_streak)", __LINE__);
        for (int attempt = 0; attempt < 3; attempt++) {
          atomic_store(&render_wins[0].gpu_backoff_until_us, 0);
          shown_ok = 0;
          mb_host_render_dirty(0, 0, 400, 300);
          mb_render_present(sc, 5, bg[0], bg[1], bg[2]);
          present_drain();
        }
        for (int k = 0; k < 3; k++) dispatch_semaphore_signal(inflight);
        inflight_wait_frame_ms = sv_wait_ms;
        pump_main_until(^{ return atomic_load(&gpu_retry_calls) > retry_before; }, 3000);
        CHECK(atomic_load(&present_dropped) >= dropped_before + 3);
        CHECK(atomic_load(&render_wins[0].drop_streak) >= 3);
        CHECK(atomic_load(&gpu_retry_calls) > retry_before);
        CHECK(mb_render_gpu_unhealthy() == 0);
        atomic_store(&render_wins[0].gpu_backoff_until_us, 0);
        shown_ok = 0;
        mb_host_render_dirty(0, 0, 400, 300);
        mb_render_present(sc, 5, bg[0], bg[1], bg[2]);
        present_drain();
        CHECK(inflight_drain_bounded(3, 3000) == 1);
        CHECK(atomic_load(&render_wins[0].drop_streak) == 0);
        CHECK(mb_render_gpu_unhealthy() == 0);
      }

      gpu_backoff_base_ms = sv_base_ms;
      gpu_unhealthy_window_us = sv_win_us;
      atomic_store(&gpu_unhealthy_until_us, 0);
      atomic_fetch_add(&gpu_unhealthy_timer_gen, 1);
    }
    printf("apple_render_sleep_test: wave_g6_gpu_unhealthy_keepalive_and_recovery ok\n");

    // 12. mb_render_skip_hidden(): invalidates active window's shown_ok and marks whole redraw without submitting to
    //     present_q or incrementing present_dropped/present_drawn, so an occluded window recovers cleanly for @damage.
    {
      mb_render_use(0);
      mb_render_set_size(400, 300, 2.0);
      shown_ok = 0;
      mb_host_render_dirty(0, 0, 400, 300);
      mb_render_present(sc, 5, bg[0], bg[1], bg[2]);
      present_drain();
      CHECK(inflight_drain_bounded(3, 3000) == 1);
      CHECK(shown_ok == 1);
      int drawn_before = present_drawn;
      int32_t drop_before = mb_host_frames_dropped();

      // Simulate partial dirty rect + through-hole state followed by hidden-window skip:
      mb_host_render_dirty(10, 10, 40, 40);
      through_n = 1;
      mb_render_skip_hidden();
      CHECK(shown_ok == 0);
      CHECK(rw->said.told == 1 && rw->said.whole == 1);
      CHECK(through_n == 0);
      CHECK(present_drawn == drawn_before);
      CHECK(mb_host_frames_dropped() == drop_before);

      // Next present with identical instances must NOT be skipped by same_as_shown and must redraw whole:
      mb_render_present(sc, 5, bg[0], bg[1], bg[2]);
      present_drain();
      CHECK(inflight_drain_bounded(3, 3000) == 1);
      CHECK(present_drawn == drawn_before + 1);
      CHECK(mb_host_frames_dropped() == drop_before);
      CHECK(shown_ok == 1);
      CHECK(canvas_as_whole());
    }
    printf("apple_render_sleep_test: mb_render_skip_hidden_damage_invalidation ok\n");

    // 13. One window hidden while another stays shown (mac_app.m finish_window_hide -> mb_render_trim_window): the
    //     hidden window's canvas, drawables and adaptive textures go, while the shown window's adaptive glass, easing
    //     from a light band to a dark one, keeps easing: every frame of it the same to the byte as when nothing was
    //     hidden (mb_render_trim's glass_free would reset every window's adaptive state and cut it short).
    {
      CAMetalLayer *layer1 = [CAMetalLayer layer];
      int sv_rb = ad_rb_force_off;
      ad_rb_force_off = 1;  // (settled by time alone: the same frames each run)
      mb_render_set_fixed_dt(1.0 / 120.0);
      enum { STEPS = 160 };
      static uint8_t *eased[2][STEPS];
      int n_eased[2] = {0, 0}, settling_after[2] = {0, 0};
      int fw = 0, fh = 0;
      float ws[3 * MB_INST];
      for (int hide = 0; hide < 2; hide++) {
        mb_render_use(0);
        glass_free();
        mb_render_use(1);
        mb_render_init(layer1);
        layer1.allowsNextDrawableTimeout = NO;
        mb_render_set_size(400, 300, 2.0);
        shown_ok = 0;
        mb_render_adaptive_reset();
        mb_render_use(0);
        mb_render_set_size(400, 300, 2.0);
        shown_ok = 0;
        mb_render_adaptive_reset();
        // window 0: an adaptive capsule over a light band, then over a dark one: it starts easing
        for (int f = 0; f < 2; f++) {
          double band = f == 0 ? 1.0 : 0.02;
          rect_at(ws, 0, 0, 400, 300, 0, 0.97, 0.97, 0.97, 0);
          rect_at(ws + MB_INST, 0, 0, 400, 110, 0, band, band, band, 0);
          float *g = ws + 2 * MB_INST;
          rect_at(g, 120, 30, 160, 48, 6, 1, 1, 1, -1);
          g[4] = 24.0f; g[6] = 1.0f; g[7] = 2.0f; g[11] = 0.404f; g[14] = -1.0f; g[15] = 1.0f; g[21] = 4.0f;
          mb_host_render_dirty(0, 0, 400, 300);
          mb_render_present(ws, 3, 1, 1, 1);
          present_drain();
          CHECK(inflight_drain_bounded(3, 3000) == 1);
        }
        CHECK(mb_render_adaptive_settling_of(0) == 1);
        // window 1: a frame of its own (adaptive glass over a dark page), then hidden, or (the control) left shown
        mb_render_use(1);
        rect_at(ws, 0, 0, 400, 300, 0, 0.05, 0.05, 0.08, 0);
        rect_at(ws + MB_INST, 0, 0, 400, 110, 0, 0.9, 0.9, 0.9, 0);
        {
          float *g = ws + 2 * MB_INST;
          rect_at(g, 40, 160, 200, 48, 6, 1, 1, 1, -1);
          g[4] = 24.0f; g[6] = 1.0f; g[7] = 2.0f; g[11] = 0.404f; g[14] = -1.0f; g[15] = 1.0f; g[21] = 4.0f;
        }
        mb_host_render_dirty(0, 0, 400, 300);
        mb_render_present(ws, 3, 0.05, 0.05, 0.08);
        present_drain();
        CHECK(inflight_drain_bounded(3, 3000) == 1);
        CHECK(render_wins[1].cv != nil);
        if (hide) {
          mb_render_trim_window();
          CHECK(render_wins[1].cv == nil && render_wins[1].cv_ok == 0);
          CHECK(CGSizeEqualToSize(layer1.drawableSize, CGSizeMake(1, 1)));
          CHECK(render_wins[1].ad_tex[0] == nil && render_wins[1].ad_tex[1] == nil);
          CHECK(render_wins[0].cv != nil);
          CHECK(!CGSizeEqualToSize(layer.drawableSize, CGSizeMake(1, 1)));
        }
        mb_render_use(0);
        settling_after[hide] = mb_render_adaptive_settling_of(0);
        int k = 0;
        while (k < STEPS && mb_render_adaptive_settling_of(0)) {
          mb_render_adaptive_step(0);
          present_drain();
          CHECK(inflight_drain_bounded(3, 3000) == 1);
          eased[hide][k++] = read_texture(render_wins[0].cv, &fw, &fh);
        }
        n_eased[hide] = k;
      }
      CHECK(settling_after[0] == 1 && settling_after[1] == 1);
      CHECK(n_eased[0] > 1 && n_eased[0] < STEPS && n_eased[1] == n_eased[0]);
      long differ = 0;
      int n = n_eased[0] < n_eased[1] ? n_eased[0] : n_eased[1];
      for (int k = 0; k < n; k++) {
        size_t bytes = (size_t)fw * (size_t)fh * 4;
        if (!eased[0][k] || !eased[1][k]) {
          differ += 1;
          continue;
        }
        for (size_t i = 0; i < bytes; i++) differ += eased[0][k][i] != eased[1][k][i];
      }
      CHECK(differ == 0);
      // (and the eased frames really move: the first unlike the last)
      CHECK(n > 1 && eased[0][0] && eased[0][n - 1] &&
            memcmp(eased[0][0], eased[0][n - 1], (size_t)fw * (size_t)fh * 4) != 0);
      for (int hide = 0; hide < 2; hide++)
        for (int k = 0; k < n_eased[hide]; k++) free(eased[hide][k]);
      // The last window shown hidden too (mac_app.m finish_window_hide trims it alone, then tell_state, nothing shown,
      // trims all): what windows share given back though its layer was already trimmed to a pixel.
      mb_render_use(1);
      mb_render_trim_window();
      CHECK(lv_w > 0);  // (window 0 still shown: the shared levels kept)
      mb_render_use(0);
      mb_render_trim_window();
      CHECK(CGSizeEqualToSize(layer.drawableSize, CGSizeMake(1, 1)));
      mb_render_trim();
      CHECK(lv_w == 0 && !ltmp && !gtex && !bufs[0] && !bufs[1] && !bufs[2] && !read_tex && slots_total_bytes() == 0);
      mb_render_set_size(400, 300, 2.0);
      // A window trimmed alone and drawn again (mac_app.m mb_embed_clear_visual, then its next frame): its drawable
      // back at its whole size as the frame sets it, the frame drawn whole into a canvas made again.
      mb_render_use(1);
      CHECK(CGSizeEqualToSize(layer1.drawableSize, CGSizeMake(1, 1)) && render_wins[1].cv == nil);
      mb_render_set_size(400, 300, 2.0);
      CHECK(CGSizeEqualToSize(layer1.drawableSize, CGSizeMake(800, 600)));
      rect_at(ws, 0, 0, 400, 300, 0, 0.05, 0.05, 0.08, 0);
      mb_host_render_dirty(0, 0, 400, 300);
      mb_render_present(ws, 1, 0.05, 0.05, 0.08);
      present_drain();
      CHECK(inflight_drain_bounded(3, 3000) == 1);
      CHECK(render_wins[1].cv != nil && render_wins[1].cv_ok == 1);
      mb_render_use(0);
      ad_rb_force_off = sv_rb;
      mb_render_set_fixed_dt(0.0);
      printf("apple_render_sleep_test: sibling_window_hide_keeps_adaptive_easing ok (%d eased frames, %ld bytes "
             "differ, hidden canvas freed)\n",
             n_eased[1], differ);
    }

    // 13b. A full-window overlay trimmed alone (mb_render_trim_window) while a narrower non-adaptive sibling
    //      stays shown (e.g. browser overlay hiding over a static sidebar): shared glass scratch pyramids and
    //      transient ring buffers go immediately instead of staying pinned at the overlay's size at 0 Hz.
    {
      CAMetalLayer *layer1 = [CAMetalLayer layer];
      mb_render_use(0);
      glass_free();
      mb_render_set_size(235, 840, 1.0);
      shown_ok = 0;
      mb_render_adaptive_reset();
      float ws[3 * MB_INST];
      rect_at(ws, 0, 0, 235, 840, 0, 0.12, 0.12, 0.14, 0);
      mb_host_render_dirty(0, 0, 235, 840);
      mb_render_present(ws, 1, 0.12, 0.12, 0.14);
      present_drain();
      CHECK(inflight_drain_bounded(3, 3000) == 1);

      mb_render_use(1);
      mb_render_init(layer1);
      layer1.allowsNextDrawableTimeout = NO;
      mb_render_set_size(1440, 840, 1.0);
      shown_ok = 0;
      mb_render_adaptive_reset();
      rect_at(ws, 0, 0, 1440, 840, 0, 0.08, 0.08, 0.10, 0);
      rect_at(ws + MB_INST, 0, 0, 1440, 420, 0, 0.90, 0.90, 0.92, 0);
      {
        float *g = ws + 2 * MB_INST;
        rect_at(g, 120, 80, 960, 560, 6, 1, 1, 1, -1);
        g[4] = 24.0f; g[6] = 1.0f; g[7] = 2.0f; g[11] = 0.404f; g[14] = -1.0f; g[15] = 1.0f; g[21] = 4.0f;
      }
      mb_host_render_dirty(0, 0, 1440, 840);
      mb_render_present(ws, 3, 0.08, 0.08, 0.10);
      present_drain();
      CHECK(inflight_drain_bounded(3, 3000) == 1);
      CHECK(lv_w > 235 && render_wins[1].cv != nil);

      mb_render_trim_window();
      CHECK(render_wins[1].cv == nil && CGSizeEqualToSize(layer1.drawableSize, CGSizeMake(1, 1)));
      CHECK(lv_w == 0 && !ltmp && !gtex && bl_w == 0 && slots_total_bytes() == 0);
      CHECK(!bufs[0] && !bufs[1] && !bufs[2] && !read_tex);
      CHECK(render_wins[0].cv != nil && !CGSizeEqualToSize(layer.drawableSize, CGSizeMake(1, 1)));

      // Sibling window 0 keeps rendering cleanly after shared scratch release.
      mb_render_use(0);
      rect_at(ws, 0, 0, 235, 840, 0, 0.16, 0.16, 0.18, 0);
      mb_host_render_dirty(0, 0, 235, 840);
      mb_render_present(ws, 1, 0.16, 0.16, 0.18);
      present_drain();
      CHECK(inflight_drain_bounded(3, 3000) == 1);
      CHECK(render_wins[0].cv != nil && render_wins[0].cv_ok == 1);
      printf("apple_render_sleep_test: overlay_trim_releases_oversized_shared_glass ok\n");
    }

    // 14. All windows hidden (mac_app.m tell_state -> mb_render_trim, after the app was told): the glyph atlases (all
    //     their pages), the window's last frame and the next frame's room given back with the rest, the pages asked
    //     for and the glyphs not yet put in let go of (the pages' count kept), the generation moved on; trimmed again,
    //     nothing more (no second generation). Shown again, the app's glyphs put in anew draw the same pixels as
    //     before it was hidden, byte for byte, into atlases made again with as many pages.
    {
      mb_render_use(0);
      mb_render_set_size(200, 120, 2.0);
      present_drain();
      CHECK(inflight_drain_bounded(3, 3000) == 1);
      // two pages of the words' atlas, a glyph on each, and a colour glyph
      CHECK(mb_host_atlas_pages(0, 2) == 1);
      uint8_t mono[24 * 24], mono2[24 * 24], col[24 * 24 * 4];
      for (int i = 0; i < 24 * 24; i++) {
        mono[i] = (uint8_t)(i * 7 + 13);
        mono2[i] = (uint8_t)(255 - i * 3);
      }
      for (int i = 0; i < 24 * 24 * 4; i++) col[i] = (uint8_t)((i * 11) ^ 0x5A);
      for (int i = 0; i < 24 * 24; i++) col[i * 4 + 3] = 255;
      mb_atlas_upload(0, 40, 8, 24, 24, mono);
      mb_atlas_upload(0, 8, MB_ATLAS_SIDE + 16, 24, 24, mono2);
      mb_atlas_upload(1, 32, 32, 24, 24, col);
      float gi[3 * MB_INST];
      float *g0 = gi, *g1 = gi + MB_INST, *g2 = gi + 2 * MB_INST;
      memset(gi, 0, sizeof gi);
      for (int k = 0; k < 3; k++) {
        float *d = gi + k * MB_INST;
        d[2] = 12.0f;
        d[3] = 12.0f;
        d[8] = 0.9f;
        d[9] = 0.8f;
        d[10] = 0.3f;
        d[11] = 1.0f;
        d[14] = 24.0f;
        d[15] = 24.0f;
        d[16] = -1e4f;
        d[17] = -1e4f;
        d[18] = 1e4f;
        d[19] = 1e4f;
      }
      g0[0] = 10.0f; g0[1] = 10.0f; g0[5] = 1.0f; g0[12] = 40.0f; g0[13] = 8.0f;
      g1[0] = 40.0f; g1[1] = 30.0f; g1[5] = 1.0f; g1[12] = 8.0f; g1[13] = (float)MB_ATLAS_SIDE + 16.0f;
      g2[0] = 80.0f; g2[1] = 50.0f; g2[5] = 3.0f; g2[12] = (float)MB_ATLAS_COLOR_U + 32.0f; g2[13] = 32.0f;
      double gbg[3] = {0.12, 0.14, 0.18};
      shown_ok = 0;
      mb_host_render_dirty(0, 0, 200, 120);
      mb_render_present(gi, 3, gbg[0], gbg[1], gbg[2]);
      present_drain();
      CHECK(inflight_drain_bounded(3, 3000) == 1);
      int bw = 0, bh = 0;
      uint8_t *before = mb_render_read(gi, 3, gbg[0], gbg[1], gbg[2], &bw, &bh);
      CHECK(before != NULL && bw == 400 && bh == 240);
      // (the glyphs really drawn: not the ground alone)
      long lit = 0;
      for (long i = 0; before && i < (long)bw * bh; i++) lit += before[i * 4] != before[0] || before[i * 4 + 1] != before[1];
      CHECK(lit > 100);
      CHECK(atlas != nil && catlas != nil && atlas.arrayLength == 2 && catlas.arrayLength == 1);
      CHECK(last_inst != NULL && next_inst != NULL);
      // a page asked for the colour atlas and not yet put in as the window is hidden: let go of, its count kept
      CHECK(mb_host_atlas_pages(1, 2) == 1);
      uint8_t late[8 * 8];
      memset(late, 77, sizeof late);
      mb_atlas_upload(0, 200, 200, 8, 8, late);
      size_t atlas_bytes = (size_t)atlas.allocatedSize + (size_t)catlas.allocatedSize;
      int32_t gen_before = mb_render_atlas_lost_bumps();
      size_t dev_before = 0, dev_after = 0;
      @autoreleasepool {
        dev_before = (size_t)dev.currentAllocatedSize;
        mb_render_trim();
      }
      dev_after = (size_t)dev.currentAllocatedSize;
      CHECK(atlas == nil && catlas == nil);
      CHECK(last_inst == NULL && last_count == 0 && last_cap == 0);
      CHECK(next_inst == NULL && next_cap == 0);
      CHECK(atlas_puts == NULL && atlas_puts_n == 0 && atlas_ops_owed == 0);
      CHECK(atomic_load(&atlas_held[0]) == 2 && atomic_load(&atlas_held[1]) == 2);
      CHECK(atlas_occ[0][0] == NULL && atlas_occ[0][1] == NULL && atlas_occ[1][0] == NULL);
      CHECK(mb_render_atlas_lost_bumps() == gen_before + 1);
      CHECK(shared_trimmed());
      CHECK(mb_render_atlas_pages_held(0) == 0 && mb_render_atlas_pages_held(1) == 0);
      // Two full R8 pages and the initial 512-square RGBA texture.
      CHECK(atlas_bytes >= (size_t)2 * MB_ATLAS_SIDE * MB_ATLAS_SIDE + (size_t)4 * 512 * 512);
      CHECK(dev_before > dev_after && dev_before - dev_after >= atlas_bytes);
      CHECK(dev_before - dev_after >= (size_t)20 << 20);
      // trimmed again (another hidden window's notice): nothing more, the generation as it is
      mb_render_trim();
      CHECK(mb_render_atlas_lost_bumps() == gen_before + 1);
      // the adaptive glass's settle steps draw nothing of a frame given back
      CHECK(mb_render_adaptive_step(0) == 0);
      // Shown again: the app reads the generation as its first frame starts (mb_host_atlas_generation ->
      // mb_render_atlas_reset) and places and puts in its glyphs anew.
      mb_render_atlas_reset();
      mb_render_set_size(200, 120, 2.0);
      mb_atlas_upload(0, 40, 8, 24, 24, mono);
      mb_atlas_upload(0, 8, MB_ATLAS_SIDE + 16, 24, 24, mono2);
      // (the words put in and drawn alone make the words' atlas, not the colour glyphs': that waits for one of its own)
      shown_ok = 0;
      mb_host_render_dirty(0, 0, 200, 120);
      mb_render_present(gi, 3, gbg[0], gbg[1], gbg[2]);
      present_drain();
      CHECK(inflight_drain_bounded(3, 3000) == 1);
      CHECK(atlas != nil && atlas.arrayLength == 2 && catlas == nil && mb_render_atlas_pages_held(1) == 0);
      mb_atlas_upload(1, 32, 32, 24, 24, col);
      CHECK(catlas == nil);
      shown_ok = 0;
      mb_host_render_dirty(0, 0, 200, 120);
      mb_render_present(gi, 3, gbg[0], gbg[1], gbg[2]);
      present_drain();
      CHECK(inflight_drain_bounded(3, 3000) == 1);
      CHECK(atlas != nil && catlas != nil && atlas.arrayLength == 2 && catlas.arrayLength == 2);
      CHECK(present_drawn > 0 && last_inst != NULL && last_count == 3);
      int aw = 0, ah = 0;
      uint8_t *after = mb_render_read(gi, 3, gbg[0], gbg[1], gbg[2], &aw, &ah);
      CHECK(after != NULL && aw == bw && ah == bh);
      long differ = 0;
      if (before && after && aw == bw && ah == bh)
        for (long i = 0; i < (long)bw * bh * 4; i++) differ += before[i] != after[i];
      else
        differ = -1;
      CHECK(differ == 0);
      free(before);
      free(after);
      printf("apple_render_sleep_test: hidden_trim_atlases_and_last_frame ok (atlases %.1f MiB, device %.1f -> %.1f MiB, "
             "-%.1f MiB; shown again %ld bytes differ)\n",
             (double)atlas_bytes / 1048576.0, (double)dev_before / 1048576.0, (double)dev_after / 1048576.0,
             (double)(dev_before - dev_after) / 1048576.0, differ);
    }

    // 15. Embedded mode has no layer on slot 0. Forgetting the last surface drops its canvas but leaves the
    //     run's atlas, glass and buffers for the trim through slot 0. A second trim must not bump the generation.
    {
      mb_render_use(0);
      mb_render_trim();
      mb_render_init(nil);
      mb_render_use(1);
      mb_render_init([CAMetalLayer layer]);
      mlayer.allowsNextDrawableTimeout = NO;
      mb_render_set_size(400, 300, 2.0);
      uint8_t glyph[8 * 8] = {255};
      CHECK(mb_atlas_upload(0, 0, 0, 8, 8, glyph));
      mb_host_render_dirty(0, 0, 400, 300);
      mb_render_present(sc, 5, bg[0], bg[1], bg[2]);
      present_drain();
      CHECK(inflight_drain_bounded(3, 3000) == 1);
      CHECK(canvas && atlas && lv_w > 0 && (bufs[0] || bufs[1] || bufs[2]));
      mb_render_use(0);
      mb_render_forget(1);
      CHECK(!mlayer && !render_wins[1].layer && !render_wins[1].cv && !shared_trimmed());
      int32_t gen = mb_render_atlas_lost_bumps();
      mb_render_trim();
      CHECK(shared_trimmed() && !atlas && !catlas && lv_w == 0 && !bufs[0] && !bufs[1] && !bufs[2]);
      CHECK(mb_render_atlas_lost_bumps() == gen + 1);
      mb_render_trim();
      CHECK(shared_trimmed() && mb_render_atlas_lost_bumps() == gen + 1);
      printf("apple_render_sleep_test: last surface trimmed through layerless slot 0 ok\n");
    }

    // 16. mb_render_after_present returns immediately while present_q is blocked and runs on the main queue
    //     only after queued present_q work completes (also safe with NULL callback or nil present_q).
    {
      mb_render_after_present(NULL, NULL);
      atomic_int release_flag = 0;
      atomic_int blocker_done = 0;
      atomic_int *blocker_done_p = &blocker_done;
      AfterPresentTestCtx ctx = {.release_flag = &release_flag};
      AfterPresentTestCtx *ctxp = &ctx;
      dispatch_semaphore_t entered = dispatch_semaphore_create(0);
      dispatch_semaphore_t release = dispatch_semaphore_create(0);
      dispatch_async(present_q, ^{
        dispatch_semaphore_signal(entered);
        (void)dispatch_semaphore_wait(release, dispatch_time(DISPATCH_TIME_NOW, 5000 * NSEC_PER_MSEC));
        atomic_store_explicit(blocker_done_p, 1, memory_order_release);
      });
      sem_wait_or_die(entered, kSemWaitMs, "present_q blocker entered", __LINE__);
      double t0 = CACurrentMediaTime();
      mb_render_after_present(after_present_test_cb, ctxp);
      double call_ms = (CACurrentMediaTime() - t0) * 1000.0;
      CHECK(call_ms < 50.0);
      // Pump the main queue while present_q is still blocked: the callback must NOT bypass present_q.
      pump_main_ms(20.0);
      CHECK(atomic_load_explicit(&blocker_done, memory_order_acquire) == 0);
      CHECK(atomic_load(&ctx.called) == 0);
      atomic_store(&release_flag, 1);
      dispatch_semaphore_signal(release);
      CHECK(pump_main_until(^{ return atomic_load(&ctxp->called) == 1; }, 5000.0));
      CHECK(atomic_load(&ctx.on_main) == 1 && atomic_load(&ctx.seen_after_release) == 1);

      AfterPresentTestCtx nil_ctx = {0};
      AfterPresentTestCtx *nil_ctxp = &nil_ctx;
      dispatch_queue_t saved_q = present_q;
      present_q = nil;
      mb_render_after_present(after_present_test_cb, nil_ctxp);
      present_q = saved_q;
      CHECK(pump_main_until(^{ return atomic_load(&nil_ctxp->called) == 1; }, 5000.0));
      CHECK(atomic_load(&nil_ctx.on_main) == 1);
      printf("apple_render_sleep_test: mb_render_after_present ok\n");
    }

    // 17. Cross-window busy retry: when window A is held on present_q (both before dequeuing in present_job_test_gate
    //     and inside draw_frame at MB_TEST_DRAWABLE), mb_render_try_trim_window() on window B returns 0 without
    //     blocking or shrinking B, and succeeds once A finishes draining present_q.
    {
      CAMetalLayer *layerA = [CAMetalLayer layer];
      CAMetalLayer *layerB = [CAMetalLayer layer];
      mb_render_use(0);
      mb_render_init(layerA);
      layerA.allowsNextDrawableTimeout = NO;
      mb_render_set_size(400, 300, 2.0);
      mb_render_use(1);
      mb_render_init(layerB);
      layerB.allowsNextDrawableTimeout = NO;
      mb_render_set_size(400, 300, 2.0);
      float fa[2 * MB_INST], fb[2 * MB_INST];
      rect_at(fa, 0, 0, 400, 300, 0, 0.2, 0.3, 0.4, 0);
      rect_at(fa + MB_INST, 40, 40, 120, 48, 6, 1, 1, 1, -1);
      fa[MB_INST + 4] = 24.0f; fa[MB_INST + 6] = 1.0f; fa[MB_INST + 7] = 2.0f; fa[MB_INST + 11] = 0.404f;
      rect_at(fb, 0, 0, 400, 300, 0, 0.4, 0.3, 0.2, 0);
      rect_at(fb + MB_INST, 40, 40, 120, 48, 6, 1, 1, 1, -1);
      fb[MB_INST + 4] = 24.0f; fb[MB_INST + 6] = 1.0f; fb[MB_INST + 7] = 2.0f; fb[MB_INST + 11] = 0.404f;
      mb_render_use(0);
      shown_ok = 0;
      mb_host_render_dirty(0, 0, 400, 300);
      mb_render_present(fa, 2, 0.2, 0.3, 0.4);
      mb_render_use(1);
      shown_ok = 0;
      mb_host_render_dirty(0, 0, 400, 300);
      mb_render_present(fb, 2, 0.4, 0.3, 0.2);
      present_drain();
      CHECK(inflight_drain_bounded(3, 3000) == 1);
      CHECK(CGSizeEqualToSize(layerB.drawableSize, CGSizeMake(800, 600)) && render_wins[1].cv != nil);

      // (a) Window A queued in present_job_test_gate (w->queued == 1, present_drawing_wid == -1).
      sleep_job_entered = dispatch_semaphore_create(0);
      sleep_job_release = dispatch_semaphore_create(0);
      atomic_store(&sleep_job_wid, 0);
      present_job_test_gate = sleep_job_gate;
      rect_at(fa, 0, 0, 400, 300, 0, 0.6, 0.2, 0.2, 0);
      mb_render_use(0);
      mb_host_render_dirty(0, 0, 400, 300);
      mb_render_present(fa, 1, 0.6, 0.2, 0.2);
      sem_wait_or_die(sleep_job_entered, kSemWaitMs, "window A present_job_test_gate entered", __LINE__);
      mb_render_use(1);
      double t0 = CACurrentMediaTime();
      int got_q = mb_render_try_trim_window();
      double ms_q = (CACurrentMediaTime() - t0) * 1000.0;
      CHECK(got_q == 0 && ms_q < 50.0);
      CHECK(CGSizeEqualToSize(layerB.drawableSize, CGSizeMake(800, 600)) && render_wins[1].cv != nil);
      dispatch_semaphore_signal(sleep_job_release);
      present_drain();
      present_job_test_gate = NULL;
      CHECK(inflight_drain_bounded(3, 3000) == 1);

      // (b) Window A actively drawing at MB_TEST_DRAWABLE (w->queued == 0, present_drawing_wid == 0).
      sleep_draw_entered = dispatch_semaphore_create(0);
      sleep_draw_release = dispatch_semaphore_create(0);
      atomic_store(&sleep_draw_point, MB_TEST_DRAWABLE);
      atomic_store(&mb_test_draw_gate, sleep_draw_gate);
      rect_at(fa, 0, 0, 400, 300, 0, 0.1, 0.7, 0.3, 0);
      mb_render_use(0);
      mb_host_render_dirty(0, 0, 400, 300);
      mb_render_present(fa, 1, 0.1, 0.7, 0.3);
      sem_wait_or_die(sleep_draw_entered, kSemWaitMs, "window A MB_TEST_DRAWABLE entered", __LINE__);
      mb_render_use(1);
      t0 = CACurrentMediaTime();
      int got_d = mb_render_try_trim_window();
      double ms_d = (CACurrentMediaTime() - t0) * 1000.0;
      CHECK(got_d == 0 && ms_d < 50.0);
      CHECK(CGSizeEqualToSize(layerB.drawableSize, CGSizeMake(800, 600)) && render_wins[1].cv != nil);
      AfterPresentTestCtx retry_ctx = {0};
      AfterPresentTestCtx *retry_ctxp = &retry_ctx;
      mb_render_after_present(after_present_test_cb, retry_ctxp);
      pump_main_ms(20.0);
      CHECK(atomic_load(&retry_ctx.called) == 0);
      dispatch_semaphore_signal(sleep_draw_release);
      CHECK(pump_main_until(^{ return atomic_load(&retry_ctxp->called) == 1; }, 5000.0));
      atomic_store(&mb_test_draw_gate, NULL);
      CHECK(inflight_drain_bounded(3, 3000) == 1);
      CHECK(pump_main_until(^{ return atomic_load_explicit(&inflight_out, memory_order_acquire) == 0; }, 5000.0));
      CHECK(mb_render_try_trim_window() == 1);
      CHECK(CGSizeEqualToSize(layerB.drawableSize, CGSizeMake(1, 1)) && render_wins[1].cv == nil);
      // Idempotent once already shrunk to 1x1.
      CHECK(mb_render_try_trim_window() == 1);
      mb_render_use(0);
      mb_render_trim();
      printf("apple_render_sleep_test: cross_window_try_trim_window ok\n");
    }

    // 18. Cross-window inflight GPU permit guard: after window A's frame drains off present_q (queued == 0 and
    //     present_drawing_wid == -1) while A's completion handler still holds an inflight permit,
    //     mb_render_try_trim_window() on window B must return 0 in <50ms without waiting in inflight_drain_bounded
    //     (500ms) or shrinking B, and succeed once A's completion handler returns the permit.
    {
      CAMetalLayer *layerA = [CAMetalLayer layer];
      CAMetalLayer *layerB = [CAMetalLayer layer];
      mb_render_use(0);
      mb_render_init(layerA);
      layerA.allowsNextDrawableTimeout = NO;
      mb_render_set_size(400, 300, 2.0);
      mb_render_use(1);
      mb_render_init(layerB);
      layerB.allowsNextDrawableTimeout = NO;
      mb_render_set_size(400, 300, 2.0);
      float fa[2 * MB_INST], fb[2 * MB_INST];
      rect_at(fa, 0, 0, 400, 300, 0, 0.1, 0.2, 0.5, 0);
      rect_at(fa + MB_INST, 40, 40, 120, 48, 6, 1, 1, 1, -1);
      fa[MB_INST + 4] = 24.0f; fa[MB_INST + 6] = 1.0f; fa[MB_INST + 7] = 2.0f; fa[MB_INST + 11] = 0.404f;
      rect_at(fb, 0, 0, 400, 300, 0, 0.5, 0.2, 0.1, 0);
      rect_at(fb + MB_INST, 40, 40, 120, 48, 6, 1, 1, 1, -1);
      fb[MB_INST + 4] = 24.0f; fb[MB_INST + 6] = 1.0f; fb[MB_INST + 7] = 2.0f; fb[MB_INST + 11] = 0.404f;
      mb_render_use(0);
      shown_ok = 0;
      mb_host_render_dirty(0, 0, 400, 300);
      mb_render_present(fa, 2, 0.1, 0.2, 0.5);
      mb_render_use(1);
      shown_ok = 0;
      mb_host_render_dirty(0, 0, 400, 300);
      mb_render_present(fb, 2, 0.5, 0.2, 0.1);
      present_drain();
      CHECK(inflight_drain_bounded(3, 3000) == 1);
      CHECK(pump_main_until(^{ return atomic_load_explicit(&inflight_out, memory_order_acquire) == 0; }, 5000.0));
      CHECK(CGSizeEqualToSize(layerB.drawableSize, CGSizeMake(800, 600)) && render_wins[1].cv != nil);

      sleep_rec_at = dispatch_semaphore_create(0);
      sleep_rec_go = dispatch_semaphore_create(0);
      sleep_rec_done = dispatch_semaphore_create(0);
      atomic_store(&sleep_rec_armed, 1);
      atomic_store_explicit(&cb_record_test_gate, sleep_rec_gate, memory_order_release);
      rect_at(fa, 0, 0, 400, 300, 0, 0.8, 0.1, 0.2, 0);
      mb_render_use(0);
      shown_ok = 0;
      mb_host_render_dirty(0, 0, 400, 300);
      mb_render_present(fa, 2, 0.8, 0.1, 0.2);
      sem_wait_or_die(sleep_rec_at, kSemWaitMs, "window A completion gate entered", __LINE__);
      // Ensure present_q itself has drained while A's completion handler still holds an inflight permit.
      present_drain();
      CHECK(present_frames_busy() == 0);
      CHECK(atomic_load_explicit(&inflight_out, memory_order_acquire) > 0);
      mb_render_use(1);
      double t0 = CACurrentMediaTime();
      int got_busy = mb_render_try_trim_window();
      double ms_busy = (CACurrentMediaTime() - t0) * 1000.0;
      CHECK(got_busy == 0 && ms_busy < 50.0);
      CHECK(CGSizeEqualToSize(layerB.drawableSize, CGSizeMake(800, 600)) && render_wins[1].cv != nil);
      AfterPresentTestCtx retry_ctx = {0};
      AfterPresentTestCtx *retry_ctxp = &retry_ctx;
      mb_render_after_present(after_present_test_cb, retry_ctxp);
      dispatch_semaphore_signal(sleep_rec_go);
      sem_wait_or_die(sleep_rec_done, kSemWaitMs, "window A completion gate done", __LINE__);
      atomic_store_explicit(&cb_record_test_gate, NULL, memory_order_release);
      CHECK(pump_main_until(^{ return atomic_load_explicit(&inflight_out, memory_order_acquire) == 0; }, 5000.0));
      CHECK(pump_main_until(^{ return atomic_load(&retry_ctxp->called) == 1; }, 5000.0));
      CHECK(mb_render_try_trim_window() == 1);
      CHECK(CGSizeEqualToSize(layerB.drawableSize, CGSizeMake(1, 1)) && render_wins[1].cv == nil);
      mb_render_use(0);
      mb_render_trim();
      printf("apple_render_sleep_test: cross_window_inflight_try_trim_window ok\n");
    }

    // 19. Bounded main-thread transaction `nextDrawable` & `present_drain`:
    //     Prevents CAMetalLayer's 1 s nextDrawable stall from freezing the main thread on `tx` frames (normal frames
    //     still commit synchronously in the same transaction; timeouts drop cleanly within tx_drawable_wait_ms, reject
    //     subsequent tx/async frames in <5 ms while busy, bound present_drain, survive mb_render_forget slot reuse,
    //     and defer mb_render_try_trim_window).
    {
      int sv_tx_wait = tx_drawable_wait_ms;
      int sv_base = gpu_backoff_base_ms;
      tx_drawable_wait_ms = 70;
      gpu_backoff_base_ms = 25;

      CAMetalLayer *tx_layer0 = [CAMetalLayer layer];
      mb_render_use(0);
      mb_render_init(tx_layer0);
      tx_layer0.allowsNextDrawableTimeout = NO;
      mb_render_set_size(400, 300, 2.0);
      mb_render_present(sc, 5, bg[0], bg[1], bg[2]);
      present_drain();
      CHECK(inflight_drain_bounded(3, 3000) == 1);

      tx_hook_entered = dispatch_semaphore_create(0);
      tx_hook_release = dispatch_semaphore_create(0);
      tx_hook_block_layer = (__bridge void *)tx_layer0;
      atomic_store(&tx_hook_block_armed, 0);
      atomic_store_explicit(&mb_test_tx_next_drawable, tx_next_drawable_test_hook, memory_order_release);

      // Case 1: Normal tx frame fast path returns drawable synchronously in same transaction (had == 1).
      int calls0 = atomic_load(&mb_test_drawable_calls);
      tx_layer0.presentsWithTransaction = YES;
      sc[4 * MB_INST + 8] = 0.71f;
      mb_host_render_dirty(0, 0, 400, 300);
      int had_ok = mb_render_present_frame(sc, 5, bg[0], bg[1], bg[2], 0, 0);
      tx_layer0.presentsWithTransaction = NO;
      CHECK(had_ok == 1);
      CHECK(atomic_load(&mb_test_drawable_calls) == calls0 + 1);
      CHECK(tx_gate_busy(0) == 0);
      CHECK(inflight_drain_bounded(3, 3000) == 1);
      CHECK(canvas_as_whole());

      // Case 2: Hung tx nextDrawable times out within bound, drops cleanly, returns inflight permit, schedules retry.
      // Main thread must return well under CAMetalLayer's 1 s timeout while the hook is still blocked on tx_hook_release.
      // (500 ms bound absorbs Utility-QoS / virtualized-CI timer coalescing while staying strictly below 1 s.)
      static const double kTxWaitBoundMs = 500.0;
      int retry0 = atomic_load(&gpu_retry_calls);
      int late0 = atomic_load(&mb_test_tx_late_dropped);
      atomic_store(&rw->missed, 0);
      os_unfair_lock_lock(&gpu_retry_mu);
      gpu_retry_state[0].due_us = 0;
      os_unfair_lock_unlock(&gpu_retry_mu);
      calls0 = atomic_load(&mb_test_drawable_calls);
      atomic_store(&tx_hook_block_armed, 1);
      atomic_store_explicit(&mb_test_tx_after_dispatch, tx_after_dispatch_wait_hook, memory_order_release);
      tx_layer0.presentsWithTransaction = YES;
      sc[4 * MB_INST + 8] = 0.72f;
      mb_host_render_dirty(0, 0, 400, 300);
      double t0 = CACurrentMediaTime();
      int had_to = mb_render_present_frame(sc, 5, bg[0], bg[1], bg[2], 0, 0);
      double dt_to = (CACurrentMediaTime() - t0) * 1000.0;
      atomic_store_explicit(&mb_test_tx_after_dispatch, NULL, memory_order_release);
      tx_layer0.presentsWithTransaction = NO;
      CHECK(had_to == 0);
      CHECK(dt_to < kTxWaitBoundMs);
      CHECK(atomic_load(&rw->missed) == 1);
      CHECK(rw->cv_ok == 0);
      CHECK(atomic_load(&rw->waiting_drawable) == 0);
      CHECK(tx_gate_busy(0) == 1);
      CHECK(mb_render_present_busy_of(-1) == 0);
      CHECK(mb_render_present_busy_of(MB_WINS) == 0);
      CHECK(mb_render_present_busy_of(0) == 1);
      CHECK(mb_render_present_busy_of(1) == 0);
      CHECK(atomic_load(&mb_test_drawable_calls) == calls0 + 1);
      os_unfair_lock_lock(&gpu_retry_mu);
      uint64_t retry_due = gpu_retry_state[0].due_us;
      os_unfair_lock_unlock(&gpu_retry_mu);
      CHECK(retry_due > 0);
      CHECK(inflight_drain_bounded(3, 3000) == 1);

      // Case 3: While gate->busy == 1, another tx frame AND an async present_q frame both fast-fail without calling
      // nextDrawable a second time.
      calls0 = atomic_load(&mb_test_drawable_calls);
      tx_layer0.presentsWithTransaction = YES;
      sc[4 * MB_INST + 8] = 0.73f;
      mb_host_render_dirty(0, 0, 400, 300);
      t0 = CACurrentMediaTime();
      int had_fast_tx = mb_render_present_frame(sc, 5, bg[0], bg[1], bg[2], 0, 0);
      double dt_fast_tx = (CACurrentMediaTime() - t0) * 1000.0;
      tx_layer0.presentsWithTransaction = NO;
      CHECK(had_fast_tx == 0 && dt_fast_tx < 5.0);
      CHECK(atomic_load(&mb_test_drawable_calls) == calls0);

      // Clear retry_with_tx so this frame takes the async present_q path instead of the tx path.
      retry_with_tx[0] = 0;
      atomic_store(&rw->gpu_backoff_until_us, 0);
      sc[4 * MB_INST + 8] = 0.74f;
      mb_host_render_dirty(0, 0, 400, 300);
      t0 = CACurrentMediaTime();
      mb_render_present(sc, 5, bg[0], bg[1], bg[2]);
      present_drain();
      double dt_fast_async = (CACurrentMediaTime() - t0) * 1000.0;
      CHECK(dt_fast_async < 5.0);
      CHECK(atomic_load(&mb_test_drawable_calls) == calls0);
      CHECK(atomic_load(&rw->missed) == 1);

      // Case 6: mb_render_try_trim_window() returns 0 while this window's tx gate is busy.
      t0 = CACurrentMediaTime();
      int trim_busy = mb_render_try_trim_window();
      double dt_trim_busy = (CACurrentMediaTime() - t0) * 1000.0;
      CHECK(trim_busy == 0 && dt_trim_busy < 5.0);
      CHECK(CGSizeEqualToSize(tx_layer0.drawableSize, CGSizeMake(800, 600)));

      // Unblock worker -> late drawable discarded, gate->busy returns to 0, retry fires, normal tx frame recovers.
      dispatch_semaphore_signal(tx_hook_release);
      CHECK(pump_main_until(^{ return tx_gate_busy(0) == 0; }, 5000.0));
      CHECK(mb_render_present_busy_of(0) == 0);
      CHECK(atomic_load(&mb_test_tx_late_dropped) == late0 + 1);
      CHECK(pump_main_until(^{ return atomic_load(&gpu_retry_calls) > retry0; }, 3000.0));
      tx_layer0.presentsWithTransaction = YES;
      sc[4 * MB_INST + 8] = 0.75f;
      mb_host_render_dirty(0, 0, 400, 300);
      int had_rec = mb_render_present_frame(sc, 5, bg[0], bg[1], bg[2], 0, 0);
      tx_layer0.presentsWithTransaction = NO;
      CHECK(had_rec == 1);
      CHECK(inflight_drain_bounded(3, 3000) == 1);
      CHECK(canvas_as_whole());
      CHECK(pump_main_until(^{ return atomic_load_explicit(&inflight_out, memory_order_acquire) == 0; }, 5000.0));
      CHECK(mb_render_try_trim_window() == 1);

      // Case 4: When present_q is blocked in MB_TEST_DRAWABLE, a tx frame bounds present_drain and drops cleanly.
      mb_render_set_size(400, 300, 2.0);
      sleep_draw_entered = dispatch_semaphore_create(0);
      sleep_draw_release = dispatch_semaphore_create(0);
      atomic_store(&sleep_draw_point, MB_TEST_DRAWABLE);
      atomic_store(&mb_test_draw_gate, sleep_draw_gate);
      sc[4 * MB_INST + 8] = 0.76f;
      mb_host_render_dirty(0, 0, 400, 300);
      mb_render_present(sc, 5, bg[0], bg[1], bg[2]);
      sem_wait_or_die(sleep_draw_entered, kSemWaitMs, "case4 MB_TEST_DRAWABLE entered", __LINE__);
      atomic_store(&rw->missed, 0);
      tx_layer0.presentsWithTransaction = YES;
      sc[4 * MB_INST + 8] = 0.77f;
      mb_host_render_dirty(0, 0, 400, 300);
      t0 = CACurrentMediaTime();
      int had_drain_to = mb_render_present_frame(sc, 5, bg[0], bg[1], bg[2], 0, 0);
      double dt_drain_to = (CACurrentMediaTime() - t0) * 1000.0;
      tx_layer0.presentsWithTransaction = NO;
      CHECK(had_drain_to == 0);
      CHECK(dt_drain_to < kTxWaitBoundMs);
      CHECK(atomic_load(&rw->missed) == 1);
      dispatch_semaphore_signal(sleep_draw_release);
      present_drain();
      atomic_store(&mb_test_draw_gate, NULL);
      CHECK(inflight_drain_bounded(3, 3000) == 1);

      // Case 5: mb_render_forget(1) while slot 1's tx_drawable_q worker is blocked; reused slot 1 renders independently
      // with a new gate, then unblocking the old worker discards the late drawable cleanly with zero UAF.
      CAMetalLayer *tx_layer1_old = [CAMetalLayer layer];
      CAMetalLayer *tx_layer1_new = [CAMetalLayer layer];
      mb_render_use(1);
      mb_render_init(tx_layer1_old);
      tx_layer1_old.allowsNextDrawableTimeout = NO;
      mb_render_set_size(400, 300, 2.0);
      mb_render_present(sc, 5, bg[0], bg[1], bg[2]);
      present_drain();
      CHECK(inflight_drain_bounded(3, 3000) == 1);
      MBTxDrawableGate *old_gate = tx_gate_for(1);
      late0 = atomic_load(&mb_test_tx_late_dropped);
      tx_hook_entered = dispatch_semaphore_create(0);
      tx_hook_release = dispatch_semaphore_create(0);
      tx_hook_block_layer = (__bridge void *)tx_layer1_old;
      atomic_store(&tx_hook_block_armed, 1);
      atomic_store_explicit(&mb_test_tx_after_dispatch, tx_after_dispatch_wait_hook, memory_order_release);
      tx_layer1_old.presentsWithTransaction = YES;
      sc[4 * MB_INST + 8] = 0.78f;
      mb_host_render_dirty(0, 0, 400, 300);
      int had_old = mb_render_present_frame(sc, 5, bg[0], bg[1], bg[2], 0, 0);
      atomic_store_explicit(&mb_test_tx_after_dispatch, NULL, memory_order_release);
      tx_layer1_old.presentsWithTransaction = NO;
      CHECK(had_old == 0 && atomic_load(&old_gate->busy) == 1);

      mb_render_forget(1);
      mb_render_use(1);
      mb_render_init(tx_layer1_new);
      tx_layer1_new.allowsNextDrawableTimeout = NO;
      mb_render_set_size(400, 300, 2.0);
      CHECK(tx_gate_busy(1) == 0);
      tx_layer1_new.presentsWithTransaction = YES;
      sc[4 * MB_INST + 8] = 0.79f;
      mb_host_render_dirty(0, 0, 400, 300);
      int had_new = mb_render_present_frame(sc, 5, bg[0], bg[1], bg[2], 0, 0);
      tx_layer1_new.presentsWithTransaction = NO;
      CHECK(had_new == 1);
      CHECK(tx_gate_for(1) != old_gate);
      CHECK(atomic_load(&old_gate->busy) == 1);

      dispatch_semaphore_signal(tx_hook_release);
      CHECK(pump_main_until(^{ return atomic_load(&old_gate->busy) == 0; }, 5000.0));
      CHECK(atomic_load(&mb_test_tx_late_dropped) == late0 + 1);
      CHECK(inflight_drain_bounded(3, 3000) == 1);

      // Case 7a (P2-4): Expired BEFORE dispatch (tx_drawable_wait_ms == 0) never dispatches worker
      // and leaves gate->busy == 0 immediately.
      mb_render_use(0);
      mb_render_set_size(400, 300, 2.0);
      present_drain();
      atomic_store(&tx_worker_start_calls, 0);
      atomic_store_explicit(&mb_test_tx_worker_start, tx_worker_start_test_hook, memory_order_release);
      calls0 = atomic_load(&mb_test_drawable_calls);
      tx_drawable_wait_ms = 0;
      tx_layer0.presentsWithTransaction = YES;
      sc[4 * MB_INST + 8] = 0.795f;
      mb_host_render_dirty(0, 0, 400, 300);
      int had_predisp = mb_render_present_frame(sc, 5, bg[0], bg[1], bg[2], 0, 0);
      tx_layer0.presentsWithTransaction = NO;
      tx_drawable_wait_ms = 70;
      CHECK(had_predisp == 0 && tx_gate_busy(0) == 0);
      CHECK(atomic_load(&tx_worker_start_calls) == 0 && atomic_load(&mb_test_drawable_calls) == calls0);

      // Case 7b (P2-3): Freeze the test clock prior to dispatch so slow hosts cannot trip the
      // pre-dispatch expiry check before dispatching the worker; then hold the worker before
      // checking req->state (via dispatch barrier), let the real 70 ms wait time out, and verify
      // nextDrawable is skipped entirely.
      tx_start_entered = dispatch_semaphore_create(0);
      tx_start_release = dispatch_semaphore_create(0);
      calls0 = atomic_load(&mb_test_drawable_calls);
      atomic_store(&tx_worker_start_calls, 0);
      atomic_store(&tx_start_block_armed, 1);
      atomic_store_explicit(&mb_test_tx_now_ns, tx_frozen_now_ns, memory_order_release);
      atomic_store_explicit(&mb_test_tx_after_dispatch, tx_after_dispatch_wait_start, memory_order_release);
      tx_layer0.presentsWithTransaction = YES;
      sc[4 * MB_INST + 8] = 0.80f;
      mb_host_render_dirty(0, 0, 400, 300);
      int had_cancel = mb_render_present_frame(sc, 5, bg[0], bg[1], bg[2], 0, 0);
      atomic_store_explicit(&mb_test_tx_after_dispatch, NULL, memory_order_release);
      atomic_store_explicit(&mb_test_tx_now_ns, NULL, memory_order_release);
      tx_layer0.presentsWithTransaction = NO;
      CHECK(had_cancel == 0 && tx_gate_busy(0) == 1 && atomic_load(&tx_worker_start_calls) == 1);
      dispatch_semaphore_signal(tx_start_release);
      CHECK(pump_main_until(^{ return tx_gate_busy(0) == 0; }, 5000.0));
      CHECK(atomic_load(&mb_test_drawable_calls) == calls0);
      atomic_store_explicit(&mb_test_tx_worker_start, NULL, memory_order_release);
      // Recover retry_with_tx[0] via a normal tx frame before Case 8 queues an async frame onto present_q.
      tx_layer0.presentsWithTransaction = YES;
      sc[4 * MB_INST + 8] = 0.805f;
      mb_host_render_dirty(0, 0, 400, 300);
      CHECK(mb_render_present_frame(sc, 5, bg[0], bg[1], bg[2], 0, 0) == 1);
      tx_layer0.presentsWithTransaction = NO;
      CHECK(retry_with_tx[0] == 0);
      CHECK(inflight_drain_bounded(3, 3000) == 1);

      // Case 8 (P1-1): mb_render_set_size is bounded under BOTH present_q blocked AND tx_drawable_q blocked;
      // deferred drawableSize is applied only once idle (neither async nor tx draws on stale size).
      mb_render_use(0);
      mb_render_set_size(400, 300, 2.0);
      present_drain();
      CHECK(CGSizeEqualToSize(tx_layer0.drawableSize, CGSizeMake(800, 600)));
      sleep_draw_entered = dispatch_semaphore_create(0);
      sleep_draw_release = dispatch_semaphore_create(0);
      atomic_store(&sleep_draw_point, MB_TEST_DRAWABLE);
      atomic_store(&mb_test_draw_gate, sleep_draw_gate);
      sc[4 * MB_INST + 8] = 0.81f;
      mb_host_render_dirty(0, 0, 400, 300);
      mb_render_present(sc, 5, bg[0], bg[1], bg[2]);
      sem_wait_or_die(sleep_draw_entered, kSemWaitMs, "case8 present_q blocked", __LINE__);
      t0 = CACurrentMediaTime();
      mb_render_set_size(500, 350, 2.0);
      double dt_sz_pq = (CACurrentMediaTime() - t0) * 1000.0;
      CHECK(dt_sz_pq < kTxWaitBoundMs);
      CHECK(win_drawable_size_pending[0] == 1);
      CHECK(CGSizeEqualToSize(tx_layer0.drawableSize, CGSizeMake(800, 600)));
      // Async frame while pending size cannot drain fast-drops cleanly without drawing stale size.
      sc[4 * MB_INST + 8] = 0.82f;
      mb_host_render_dirty(0, 0, 400, 300);
      int had_async_stale = mb_render_present_frame(sc, 5, bg[0], bg[1], bg[2], 0, 0);
      CHECK(had_async_stale == 0 && win_drawable_size_pending[0] == 1);
      CHECK(CGSizeEqualToSize(tx_layer0.drawableSize, CGSizeMake(800, 600)));
      dispatch_semaphore_signal(sleep_draw_release);
      present_drain();
      atomic_store(&mb_test_draw_gate, NULL);
      CHECK(inflight_drain_bounded(3, 3000) == 1);
      // Next frame applies deferred (1000, 700) before drawing.
      sc[4 * MB_INST + 8] = 0.83f;
      mb_host_render_dirty(0, 0, 500, 350);
      CHECK(mb_render_present_frame(sc, 5, bg[0], bg[1], bg[2], 0, 0) == 1);
      present_drain();
      CHECK(win_drawable_size_pending[0] == 0);
      CHECK(CGSizeEqualToSize(tx_layer0.drawableSize, CGSizeMake(1000, 700)));
      CHECK(inflight_drain_bounded(3, 3000) == 1);

      // Now block tx_drawable_q and call mb_render_set_size -> <5 ms, deferred, zero concurrent drawableSize write.
      tx_hook_entered = dispatch_semaphore_create(0);
      tx_hook_release = dispatch_semaphore_create(0);
      tx_hook_block_layer = (__bridge void *)tx_layer0;
      atomic_store(&tx_hook_block_armed, 1);
      atomic_store_explicit(&mb_test_tx_after_dispatch, tx_after_dispatch_wait_hook, memory_order_release);
      tx_layer0.presentsWithTransaction = YES;
      sc[4 * MB_INST + 8] = 0.84f;
      mb_host_render_dirty(0, 0, 500, 350);
      CHECK(mb_render_present_frame(sc, 5, bg[0], bg[1], bg[2], 0, 0) == 0);
      atomic_store_explicit(&mb_test_tx_after_dispatch, NULL, memory_order_release);
      tx_layer0.presentsWithTransaction = NO;
      t0 = CACurrentMediaTime();
      mb_render_set_size(450, 320, 2.0);
      double dt_sz_tx = (CACurrentMediaTime() - t0) * 1000.0;
      CHECK(dt_sz_tx < 5.0 && win_drawable_size_pending[0] == 1);
      CHECK(CGSizeEqualToSize(tx_layer0.drawableSize, CGSizeMake(1000, 700)));
      // Case 10 (P2-1): mb_render_after_present while tx_gate_busy uses 16 ms backoff instead of spinning immediately.
      AfterPresentTestCtx ap_ctx = {0};
      AfterPresentTestCtx *ap_ctxp = &ap_ctx;
      CHECK(present_frames_busy() == 0);
      CHECK(pump_main_until(^{ return atomic_load_explicit(&inflight_out, memory_order_acquire) == 0; }, 5000.0));
      double ap_t0 = CACurrentMediaTime();
      mb_render_after_present(after_present_test_cb, ap_ctxp);
      CHECK(pump_main_until(^{ return atomic_load(&ap_ctxp->called) == 1; }, 3000.0));
      double ap_dt_ms = (CACurrentMediaTime() - ap_t0) * 1000.0;
      CHECK(ap_dt_ms >= 12.0);
      dispatch_semaphore_signal(tx_hook_release);
      CHECK(pump_main_until(^{ return tx_gate_busy(0) == 0; }, 5000.0));
      sc[4 * MB_INST + 8] = 0.85f;
      mb_host_render_dirty(0, 0, 450, 320);
      CHECK(mb_render_present_frame(sc, 5, bg[0], bg[1], bg[2], 0, 0) == 1);
      present_drain();
      CHECK(win_drawable_size_pending[0] == 0);
      CHECK(CGSizeEqualToSize(tx_layer0.drawableSize, CGSizeMake(900, 640)));
      CHECK(inflight_drain_bounded(3, 3000) == 1);

      // Case 9 (P1-2): With a real adaptive-glass scene actively settling (`ad_settling == 1`), block `present_q`
      // via another window so window 0's tx frame hits `tx_busy_drop_frame`; verify `mb_render_adaptive_step(0) == 0`
      // while `ad_settling == 1`, and retrying with identical content + small dirty rect draws whole.
      {
        CAMetalLayer *blocker_layer = [CAMetalLayer layer];
        mb_render_use(1);
        mb_render_init(blocker_layer);
        blocker_layer.allowsNextDrawableTimeout = NO;
        mb_render_set_size(400, 300, 2.0);
        mb_render_use(0);
        mb_render_set_size(400, 300, 2.0);
        mb_render_adaptive_reset();
        float ad_ws[4 * MB_INST];
        for (int f = 0; f < 2; f++) {
          double band = f == 0 ? 1.0 : 0.02;
          rect_at(ad_ws, 0, 0, 400, 300, 0, 0.97, 0.97, 0.97, 0);
          rect_at(ad_ws + MB_INST, 0, 0, 400, 110, 0, band, band, band, 0);
          float *g = ad_ws + 2 * MB_INST;
          rect_at(g, 120, 30, 160, 48, 6, 1, 1, 1, -1);
          g[4] = 24.0f; g[6] = 1.0f; g[7] = 2.0f; g[11] = 0.404f; g[14] = -1.0f; g[15] = 1.0f; g[21] = 4.0f;
          // Patch outside both the tiny dirty rect (0,0,4,4) and the gradient band (0,0,400,110).
          rect_at(ad_ws + 3 * MB_INST, 350, 250, 20, 20, 0, 0.97, 0.97, 0.97, 0);
          mb_host_render_dirty(0, 0, 400, 300);
          mb_render_present(ad_ws, 4, 1, 1, 1);
          present_drain();
          CHECK(inflight_drain_bounded(3, 3000) == 1);
        }
        CHECK(mb_render_adaptive_settling_of(0) == 1);

        // Hold present_q using sibling window 1 so window 0's tx frame hits present_drain timeout.
        sleep_draw_entered = dispatch_semaphore_create(0);
        sleep_draw_release = dispatch_semaphore_create(0);
        atomic_store(&sleep_draw_point, MB_TEST_DRAWABLE);
        atomic_store(&mb_test_draw_gate, sleep_draw_gate);
        mb_render_use(1);
        mb_host_render_dirty(0, 0, 400, 300);
        mb_render_present(ad_ws, 1, 1, 1, 1);
        sem_wait_or_die(sleep_draw_entered, kSemWaitMs, "case9 sibling present_q blocked", __LINE__);

        // Mutate patch at (350, 250) to bright red while reporting only tiny dirty rect (0, 0, 4, 4).
        rect_at(ad_ws + 3 * MB_INST, 350, 250, 20, 20, 0, 1.0, 0.0, 0.0, 0);
        mb_render_use(0);
        tx_layer0.presentsWithTransaction = YES;
        mb_host_render_dirty(0, 0, 4, 4);
        CHECK(mb_render_present_frame(ad_ws, 4, 1, 1, 1, 0, 0) == 0);
        tx_layer0.presentsWithTransaction = NO;
        CHECK(rw->win_shown_ok == 0);
        CHECK(rw->said.told == 1 && rw->said.whole == 1);
        CHECK(mb_render_adaptive_settling_of(0) == 1);
        CHECK(mb_render_adaptive_step(0) == 0);

        dispatch_semaphore_signal(sleep_draw_release);
        present_drain();
        atomic_store(&mb_test_draw_gate, NULL);
        mb_render_forget(1);
        mb_render_use(0);
        CHECK(inflight_drain_bounded(3, 3000) == 1);
        // Retry with identical content and tiny dirty rect: must draw whole including red patch at (360, 260).
        mb_host_render_dirty(0, 0, 4, 4);
        CHECK(mb_render_present_frame(ad_ws, 4, 1, 1, 1, 0, 0) == 1);
        CHECK(inflight_drain_bounded(3, 3000) == 1);
        CHECK(canvas_as_whole());
        int cw = 0, ch = 0;
        uint8_t *cpx = read_texture(canvas, &cw, &ch);
        CHECK(cpx && cw == 800 && ch == 600);
        if (cpx && cw == 800 && ch == 600) {
          const uint8_t *p = cpx + (520 * cw + 720) * 4;
          CHECK(p[2] > 200 && p[1] < 40 && p[0] < 40);
        }
        free(cpx);
        mb_render_adaptive_reset();
      }

      // Case 9b (P2-2): `!pcb` error abort releases adaptive readback slot safely in BOTH completion orders
      // (order 0: cb finishes first, order 1: join finishes first) and stays safe when `mb_render_forget(1)`
      // reuses the slot with a fresh token before the old deferred callback runs (order 2).
      {
        double sv_fixed_dt = ad_fixed_dt;
        int sv_rb_off = ad_rb_force_off;
        mb_render_set_fixed_dt(1.0 / 60.0);
        ad_rb_force_off = 0;

        float ad_ws[3 * MB_INST];
        for (int order = 0; order < 3; order++) {
          int wid = (order == 2) ? 1 : 0;
          CAMetalLayer *case_layer = tx_layer0;
          if (wid == 1) {
            case_layer = [CAMetalLayer layer];
            mb_render_use(1);
            mb_render_init(case_layer);
            case_layer.allowsNextDrawableTimeout = NO;
          } else {
            mb_render_use(0);
          }
          mb_render_set_size(400, 300, 2.0);
          present_drain();
          CHECK(inflight_drain_bounded(3, 3000) == 1);
          CHECK(pump_main_until(^{ return atomic_load_explicit(&inflight_out, memory_order_acquire) == 0; }, 5000.0));
          mb_render_adaptive_reset();

          // Warmup frame 1 creates the active adaptive slot so frame 2 arms readback (`ad_rb_cur >= 0`).
          rect_at(ad_ws, 0, 0, 400, 300, 0, 0.97, 0.97, 0.97, 0);
          rect_at(ad_ws + MB_INST, 0, 0, 400, 110, 0, 1.0, 1.0, 1.0, 0);
          float *g = ad_ws + 2 * MB_INST;
          rect_at(g, 120, 30, 160, 48, 6, 1, 1, 1, -1);
          g[4] = 24.0f; g[6] = 1.0f; g[7] = 2.0f; g[11] = 0.404f; g[14] = -1.0f; g[15] = 1.0f; g[21] = 4.0f;
          mb_host_render_dirty(0, 0, 400, 300);
          mb_render_present(ad_ws, 3, 1, 1, 1);
          present_drain();
          CHECK(inflight_drain_bounded(3, 3000) == 1);
          CHECK(pump_main_until(^{ return atomic_load_explicit(&inflight_out, memory_order_acquire) == 0; }, 5000.0));

          // Frame 2 mutates the band under glass and aborts with `pcb = nil`.
          rect_at(ad_ws + MB_INST, 0, 0, 400, 110, 0, 0.02, 0.02, 0.02, 0);
          pcb_defer_entered = dispatch_semaphore_create(0);
          pcb_defer_finish = nil;
          atomic_store_explicit(&mb_test_ccb_defer, pcb_defer_once, memory_order_release);
          sleep_draw_entered = dispatch_semaphore_create(0);
          sleep_draw_release = dispatch_semaphore_create(0);
          atomic_store(&sleep_draw_point, MB_TEST_DRAWABLE);
          atomic_store(&mb_test_draw_gate, sleep_draw_gate);
          atomic_store(&mb_test_pcb_nil, 1);

          mb_host_render_dirty(0, 0, 400, 300);
          mb_render_present(ad_ws, 3, 1, 1, 1);
          sem_wait_or_die(sleep_draw_entered, kSemWaitMs, "case9b MB_TEST_DRAWABLE entered", __LINE__);
          int rb_slot = render_wins[wid].ad_rb_cur;
          unsigned rb_tok = render_wins[wid].ad_rb_cur_tok;
          CHECK(rb_slot >= 0 && rb_tok != 0);
          if (rb_slot >= 0) CHECK(atomic_load(&win_ad_rb_busy[wid][rb_slot]) == rb_tok);

          if (order == 0) {
            // Order A: canvas cb finishes BEFORE record_pcb runs.
            sem_wait_or_die(pcb_defer_entered, kSemWaitMs, "case9b orderA ccb finished", __LINE__);
            void (^fin)(void) = pcb_defer_finish;
            pcb_defer_finish = nil;
            fin();
            dispatch_semaphore_signal(sleep_draw_release);
            present_drain();
            CHECK(render_wins[wid].ad_rb_cur == -1 && render_wins[wid].ad_rb_cur_tok == 0);
            CHECK(render_wins[wid].ad_track_mask == 0);
            CHECK(pump_main_until(^{ return atomic_load_explicit(&inflight_out, memory_order_acquire) == 0; }, 5000.0));
            if (rb_slot >= 0) CHECK(atomic_load(&win_ad_rb_busy[wid][rb_slot]) == 0);
          } else if (order == 1) {
            // Order B: record_pcb runs BEFORE canvas cb completes; slot must remain busy until cb finishes.
            dispatch_semaphore_signal(sleep_draw_release);
            present_drain();
            CHECK(render_wins[wid].ad_rb_cur == -1 && render_wins[wid].ad_rb_cur_tok == 0);
            CHECK(render_wins[wid].ad_track_mask == 0);
            sem_wait_or_die(pcb_defer_entered, kSemWaitMs, "case9b orderB ccb deferred", __LINE__);
            if (rb_slot >= 0) CHECK(atomic_load(&win_ad_rb_busy[wid][rb_slot]) == rb_tok);
            void (^fin)(void) = pcb_defer_finish;
            pcb_defer_finish = nil;
            fin();
            CHECK(pump_main_until(^{ return atomic_load_explicit(&inflight_out, memory_order_acquire) == 0; }, 5000.0));
            if (rb_slot >= 0) CHECK(atomic_load(&win_ad_rb_busy[wid][rb_slot]) == 0);
          } else {
            // Order B + forget/reuse on wid=1: old deferred callback must NOT clear a reused slot token.
            dispatch_semaphore_signal(sleep_draw_release);
            present_drain();
            CHECK(render_wins[1].ad_rb_cur == -1 && render_wins[1].ad_rb_cur_tok == 0);
            CHECK(render_wins[1].ad_track_mask == 0);
            sem_wait_or_die(pcb_defer_entered, kSemWaitMs, "case9b order2 ccb deferred", __LINE__);
            if (rb_slot >= 0) CHECK(atomic_load(&win_ad_rb_busy[1][rb_slot]) == rb_tok);
            mb_render_forget(1);
            if (rb_slot >= 0) CHECK(atomic_load(&win_ad_rb_busy[1][rb_slot]) == 0);
            unsigned new_tok = (rb_slot >= 0) ? ad_rb_take(&win_ad_rb_busy[1][rb_slot]) : 0;
            CHECK(new_tok != 0 && new_tok != rb_tok);
            void (^fin)(void) = pcb_defer_finish;
            pcb_defer_finish = nil;
            fin();
            CHECK(pump_main_until(^{ return atomic_load_explicit(&inflight_out, memory_order_acquire) == 0; }, 5000.0));
            if (rb_slot >= 0) {
              CHECK(atomic_load(&win_ad_rb_busy[1][rb_slot]) == new_tok);
              ad_rb_give(&win_ad_rb_busy[1][rb_slot], new_tok);
              CHECK(atomic_load(&win_ad_rb_busy[1][rb_slot]) == 0);
            }
          }
          atomic_store(&mb_test_draw_gate, NULL);
          atomic_store_explicit(&mb_test_ccb_defer, NULL, memory_order_release);
          if (wid == 1) {
            mb_render_forget(1);
          } else {
            mb_render_trim_window();
            mb_render_set_size(400, 300, 2.0);
          }
        }
        mb_render_use(0);
        mb_render_adaptive_reset();
        ad_rb_force_off = sv_rb_off;
        mb_render_set_fixed_dt(sv_fixed_dt);
      }

      // Case 11 (P1-4 & P2-3): Dropped tx frame keeps opaque unchanged, keeps retry_with_tx armed, does not emit
      // receipt, merges/preserves pending_drop_lat, and delivers receipt + latency once on retry.
      // (Uses wid = 1 because presented_say() only emits receipts for embedded windows wid > 0.)
      CAMetalLayer *tx_layer1_rc = [CAMetalLayer layer];
      mb_render_use(1);
      mb_render_init(tx_layer1_rc);
      tx_layer1_rc.allowsNextDrawableTimeout = NO;
      mb_render_set_size(400, 300, 2.0);
      mb_render_set_presented_hook(test_presented_receipt_hook);
      atomic_store(&test_receipt_count, 0);
      atomic_store(&test_receipt_last, 0);
      atomic_store(&test_lat_presented_count, 0);
      atomic_store(&test_lat_last_presented, -1);
      test_lat_merged_count = 0;
      tx_layer1_rc.opaque = YES;
      float ad_sc[5 * MB_INST];
      memcpy(ad_sc, sc, sizeof ad_sc);
      ad_sc[4 * MB_INST + 8] = 0.88f;
      // Enable clear window briefly to trigger opaque_changed (YES -> NO) on this frame.
      mb_render_set_clear(1, 1);
      tx_hook_entered = dispatch_semaphore_create(0);
      tx_hook_release = dispatch_semaphore_create(0);
      tx_hook_block_layer = (__bridge void *)tx_layer1_rc;
      atomic_store(&tx_hook_block_armed, 1);
      atomic_store_explicit(&mb_test_tx_after_dispatch, tx_after_dispatch_wait_hook, memory_order_release);
      atomic_store(&test_lat_next, 11);
      mb_host_render_dirty(0, 0, 400, 300);
      CHECK(mb_render_present_frame(ad_sc, 5, bg[0], bg[1], bg[2], 0xABCDULL, 0) == 0);
      atomic_store_explicit(&mb_test_tx_after_dispatch, NULL, memory_order_release);
      CHECK(tx_layer1_rc.opaque == YES);
      CHECK(retry_with_tx[1] == 1);
      CHECK(pending_drop_lat_has[1] == 1 && pending_drop_lat[1] == 11);
      CHECK(atomic_load(&test_receipt_count) == 0);
      // Second dropped frame with lat 22 merges (11, 22) and keeps 22.
      atomic_store(&test_lat_next, 22);
      mb_host_render_dirty(0, 0, 400, 300);
      CHECK(mb_render_present_frame(ad_sc, 5, bg[0], bg[1], bg[2], 0xABCDULL, 0) == 0);
      CHECK(test_lat_merged_count == 1 && test_lat_last_merged_from == 11 && test_lat_last_merged_to == 22);
      CHECK(pending_drop_lat_has[1] == 1 && pending_drop_lat[1] == 22);
      dispatch_semaphore_signal(tx_hook_release);
      CHECK(pump_main_until(^{ return tx_gate_busy(1) == 0; }, 5000.0));
      // Retry with lat -1 (no new input): must deliver preserved lat 22, flip opaque -> NO, emit receipt once,
      // and refresh with_tx_at (P1-4).
      render_wins[1].with_tx_at = 0.0;
      double before_retry_tx = CACurrentMediaTime();
      atomic_store(&test_lat_next, -1);
      mb_host_render_dirty(0, 0, 400, 300);
      CHECK(mb_render_present_frame(ad_sc, 5, bg[0], bg[1], bg[2], 0xABCDULL, 0) == 1);
      CHECK(tx_layer1_rc.opaque == NO);
      CHECK(retry_with_tx[1] == 0);
      CHECK(render_wins[1].with_tx_at >= before_retry_tx);
      CHECK(pending_drop_lat_has[1] == 0);
      CHECK(pump_main_until(^{ return atomic_load(&test_receipt_count) == 1; }, 5000.0));
      CHECK(atomic_load(&test_receipt_last) == 0xABCDULL);
      CHECK(atomic_load(&test_lat_presented_count) == 1 && atomic_load(&test_lat_last_presented) == 22);
      mb_render_set_clear(1, 0);
      mb_render_set_presented_hook(NULL);
      mb_render_forget(1);

      // Case 12 (P1-3): Replacing CAMetalLayer via mb_render_init(fresh) WITHOUT mb_render_forget does not inherit
      // the old layer's busy gate or pending size.
      mb_render_use(0);
      mb_render_init(tx_layer0);
      mb_render_set_size(400, 300, 2.0);
      present_drain();
      CHECK(inflight_drain_bounded(3, 3000) == 1);
      MBTxDrawableGate *old_g0 = tx_gate_for(0);
      CHECK(tx_gate_busy(0) == 0);
      tx_hook_entered = dispatch_semaphore_create(0);
      tx_hook_release = dispatch_semaphore_create(0);
      tx_hook_block_layer = (__bridge void *)tx_layer0;
      atomic_store(&tx_hook_block_armed, 1);
      atomic_store_explicit(&mb_test_tx_after_dispatch, tx_after_dispatch_wait_hook, memory_order_release);
      tx_layer0.presentsWithTransaction = YES;
      ad_sc[4 * MB_INST + 8] = 0.89f;
      mb_host_render_dirty(0, 0, 400, 300);
      CHECK(mb_render_present_frame(ad_sc, 5, bg[0], bg[1], bg[2], 0, 0) == 0);
      atomic_store_explicit(&mb_test_tx_after_dispatch, NULL, memory_order_release);
      tx_layer0.presentsWithTransaction = NO;
      CHECK(atomic_load(&old_g0->busy) == 1);
      win_drawable_size_pending[0] = 1;
      retry_with_tx[0] = 1;
      CAMetalLayer *tx_layer0_fresh = [CAMetalLayer layer];
      mb_render_init(tx_layer0_fresh);
      // Assert cleared immediately by mb_render_init BEFORE mb_render_set_size.
      CHECK(tx_gate_busy(0) == 0 && win_drawable_size_pending[0] == 0 && retry_with_tx[0] == 0);
      tx_layer0_fresh.allowsNextDrawableTimeout = NO;
      mb_render_set_size(400, 300, 2.0);
      tx_layer0_fresh.presentsWithTransaction = YES;
      ad_sc[4 * MB_INST + 8] = 0.90f;
      mb_host_render_dirty(0, 0, 400, 300);
      CHECK(mb_render_present_frame(ad_sc, 5, bg[0], bg[1], bg[2], 0, 0) == 1);
      tx_layer0_fresh.presentsWithTransaction = NO;
      dispatch_semaphore_signal(tx_hook_release);
      CHECK(pump_main_until(^{ return atomic_load(&old_g0->busy) == 0; }, 5000.0));
      CHECK(inflight_drain_bounded(3, 3000) == 1);

      // Case 11: Non-tx async frame (!tx) uses bounded tx_acquire_drawable on present_q so a 1 s nextDrawable
      // stall cannot wedge present_q, main-thread present_drain(), mb_host_layer_render/destroy, or window 1's tx frame.
      {
        mb_render_use(0);
        mb_render_init(tx_layer0);
        mb_render_set_size(400, 300, 2.0);
        present_drain();
        CHECK(inflight_drain_bounded(3, 3000) == 1);

        // Warm up window 1 on tx_layer1 with normal drawable delivery.
        CAMetalLayer *tx_layer1 = [CAMetalLayer layer];
        tx_layer1.allowsNextDrawableTimeout = NO;
        mb_render_use(1);
        mb_render_init(tx_layer1);
        mb_render_set_size(400, 300, 2.0);
        mb_render_use(0);

        tx_drawable_wait_ms = 50;
        tx_hook_entered = dispatch_semaphore_create(0);
        tx_hook_release = dispatch_semaphore_create(0);
        tx_hook_block_layer = (__bridge void *)tx_layer0;
        int async_late0 = atomic_load(&mb_test_tx_late_dropped);
        int async_calls0 = atomic_load(&mb_test_drawable_calls);
        atomic_store(&render_wins[0].missed, 0);
        atomic_store(&tx_hook_block_armed, 1);

        // Submit non-tx frame on window 0; wait until tx_drawable_q enters the blocked nextDrawable hook.
        ad_sc[4 * MB_INST + 8] = 0.91f;
        mb_host_render_dirty(0, 0, 400, 300);
        mb_render_present(ad_sc, 5, bg[0], bg[1], bg[2]);
        sem_wait_or_die(tx_hook_entered, kSemWaitMs, "case11 async nextDrawable entered", __LINE__);

        // present_q releases window 0 within ~tx_drawable_wait_ms (not 1 s) even while tx_drawable_q stays blocked.
        double t_drain = CACurrentMediaTime();
        present_drain();
        double dt_async_drain = (CACurrentMediaTime() - t_drain) * 1000.0;
        CHECK(dt_async_drain < kTxWaitBoundMs);
        CHECK(atomic_load(&render_wins[0].missed) == 1);
        CHECK(atomic_load(&render_wins[0].waiting_drawable) == 0);
        CHECK(tx_gate_busy(0) == 1);
        CHECK(mb_render_present_busy_of(-1) == 0);
        CHECK(mb_render_present_busy_of(MB_WINS) == 0);
        CHECK(mb_render_present_busy_of(0) == 1);
        CHECK(mb_render_present_busy_of(1) == 0);
        CHECK(atomic_load(&mb_test_drawable_calls) == async_calls0 + 1);

        // While window 0's tx_drawable_q worker is still blocked (gate->busy == 1):
        // - a second async frame on window 0 fast-drops immediately without calling nextDrawable;
        // - window 1's with_views=1 transaction frame succeeds without head-of-line starvation.
        int calls_before_fast = atomic_load(&mb_test_drawable_calls);
        uint64_t busy_before_fast = atomic_load(&present_busy);
        atomic_store(&render_wins[0].gpu_backoff_until_us, 0);
        ad_sc[4 * MB_INST + 8] = 0.93f;
        mb_host_render_dirty(0, 0, 400, 300);
        double t_fast = CACurrentMediaTime();
        mb_render_present(ad_sc, 5, bg[0], bg[1], bg[2]);
        present_drain();
        double dt_fast_drop = (CACurrentMediaTime() - t_fast) * 1000.0;
        CHECK(dt_fast_drop < 20.0);
        CHECK(atomic_load(&mb_test_drawable_calls) == calls_before_fast);
        CHECK(atomic_load(&present_busy) > busy_before_fast);

        mb_render_use(1);
        tx_layer1.presentsWithTransaction = YES;
        ad_sc[4 * MB_INST + 8] = 0.92f;
        mb_host_render_dirty(0, 0, 400, 300);
        double t_w1 = CACurrentMediaTime();
        int w1_ok = mb_render_present_frame(ad_sc, 5, bg[0], bg[1], bg[2], 0, 1);
        double dt_w1 = (CACurrentMediaTime() - t_w1) * 1000.0;
        tx_layer1.presentsWithTransaction = NO;
        mb_render_use(0);
        CHECK(w1_ok == 1 && dt_w1 < 100.0);

        // Main-thread present_drain(), mb_host_layer_render(), and mb_host_layer_destroy() finish in <100 ms.
        double t_ops = CACurrentMediaTime();
        present_drain();
        int32_t l_ok = mb_host_layer_render(777, 16, 16, 1.0, ad_sc, 1);
        mb_host_layer_destroy(777);
        double dt_ops = (CACurrentMediaTime() - t_ops) * 1000.0;
        CHECK(l_ok == 1 && dt_ops < 100.0);

        // Unblock worker -> late drawable discarded, gate->busy clears, next async frame recovers cleanly.
        dispatch_semaphore_signal(tx_hook_release);
        CHECK(pump_main_until(^{ return tx_gate_busy(0) == 0; }, 5000.0));
        CHECK(mb_render_present_busy_of(0) == 0);
        CHECK(atomic_load(&mb_test_tx_late_dropped) == async_late0 + 1);
        atomic_store(&render_wins[0].gpu_backoff_until_us, 0);
        atomic_store(&render_wins[0].missed, 0);
        ad_sc[4 * MB_INST + 8] = 0.94f;
        mb_host_render_dirty(0, 0, 400, 300);
        mb_render_present(ad_sc, 5, bg[0], bg[1], bg[2]);
        present_drain();
        CHECK(atomic_load(&render_wins[0].missed) == 0);
        CHECK(inflight_drain_bounded(3, 3000) == 1);

        // Identical canvas + views_moved == 1 must bypass same_as_shown_tx and return 1 so staged native view
        // changes (e.g. glass look/tint) commit; the following identical frame with views_moved == 0 still exits 0.
        test_views_moved = 0;
        ad_sc[4 * MB_INST + 8] = 0.95f;
        mb_host_render_dirty(0, 0, 400, 300);
        CHECK(mb_render_present_frame(ad_sc, 5, bg[0], bg[1], bg[2], 0, 0) == 1);
        present_drain();
        CHECK(inflight_drain_bounded(3, 3000) == 1);
        CHECK(mb_render_present_frame(ad_sc, 5, bg[0], bg[1], bg[2], 0, 0) == 0);
        test_views_moved = 1;
        int moved_ok = mb_render_present_frame(ad_sc, 5, bg[0], bg[1], bg[2], 0, 0);
        CHECK(moved_ok == 1);
        present_drain();
        CHECK(inflight_drain_bounded(3, 3000) == 1);
        test_views_moved = 0;
        CHECK(mb_render_present_frame(ad_sc, 5, bg[0], bg[1], bg[2], 0, 0) == 0);
      }

      atomic_store_explicit(&mb_test_tx_next_drawable, NULL, memory_order_release);
      tx_hook_block_layer = NULL;
      mb_render_forget(1);
      mb_render_use(0);
      mb_render_trim();
      tx_drawable_wait_ms = sv_tx_wait;
      gpu_backoff_base_ms = sv_base;
      printf("apple_render_sleep_test: bounded_tx_drawable_and_drain ok (dt_to=%.1f ms, dt_fast_tx=%.2f ms, "
             "dt_fast_async=%.2f ms, dt_drain_to=%.1f ms, dt_trim_busy=%.2f ms, dt_sz_pq=%.1f ms, dt_sz_tx=%.2f ms, "
             "ap_dt=%.1f ms)\n",
             dt_to, dt_fast_tx, dt_fast_async, dt_drain_to, dt_trim_busy, dt_sz_pq, dt_sz_tx, ap_dt_ms);
    }
  }
  if (!failed) printf("apple_render_sleep_test: OK\n");
  return failed;
}
