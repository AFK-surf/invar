// Metal renderer sleep/background lifecycle & aborted GPU command buffer recovery regression test:
//   cc -Wall -Werror -O2 -fobjc-arc -Ipackages/host/compat -Ipackages/host/native \
//     packages/host/tests/apple_render_sleep_test.m \
//     -framework Foundation -framework QuartzCore -framework Metal -framework CoreGraphics -framework ImageIO -lz \
//     -o target/apple_render_sleep_test && target/apple_render_sleep_test
#include <stdio.h>
#include <unistd.h>
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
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

static int failed;

#define CHECK(c)                                                      \
  do {                                                                \
    if (!(c)) {                                                       \
      fprintf(stderr, "%s:%d: failed: %s\n", __FILE__, __LINE__, #c); \
      failed = 1;                                                     \
    }                                                                 \
  } while (0)

static void rect_at(double *d, double x, double y, double w, double h, int kind, double r, double g, double b,
                    double tid) {
  memset(d, 0, MB_INST * sizeof(double));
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

int main(void) {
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
    double sc[5 * MB_INST];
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
        dispatch_semaphore_wait(gate, DISPATCH_TIME_FOREVER);
      });
      dispatch_semaphore_wait(entered, DISPATCH_TIME_FOREVER);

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
      CHECK(any_pool == 0);
      CHECK(any_slot == 0);
      CHECK(any_bl == 0 && bl_w == 0 && bl_h == 0);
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
  }
  if (!failed) printf("apple_render_sleep_test: OK\n");
  return failed;
}
