// Spinners turned by the compositor (apple_spin.h, apple_render.m's mb_render_spin_pixels):
//   cc -Wall -Werror -O2 -fobjc-arc -Ipackages/host/compat -Ipackages/host/native packages/host/tests/apple_spin_test.m \
//     -framework Foundation -framework QuartzCore -framework Metal -framework CoreGraphics -framework ImageIO -lz \
//     -o target/apple_spin_test && target/apple_spin_test
// A picture drawn by the renderer once (its texture let go of), kept by what it draws (twenty alike, one drawn); a
// CALayer turned by a CABasicAnimation on transform.rotation.z, a whole turn a period, forever, at the host clock's
// phase; moved without its animation begun again; let go of where a frame does not say it, or the window drops it.
// Drawn by Core Animation's own renderer (CARenderer) at chosen moments: upright, where the app put it, turned
// clockwise on the screen by a positive turn, under a flipped view's layer (as AppKit makes a flipped view's) and an
// unflipped one alike. A picture's mark (kind 4) drawn from its decoded texture (plain and template-tinted), none drawn
// (nor kept) for a texture not decoded yet, a stream's or a layer's.
#include <stdio.h>
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
#define MB_RENDER_TEST_HOOKS 1
#import "apple_render.m"
#pragma clang diagnostic pop
// Instrument only the layer factories and explicit transactions in the header under test.
static int added, inserted, removed, transactions, commits;
static BOOL removedWithActions;
@interface SpinTestLayer : CALayer
@end
@implementation SpinTestLayer
- (void)addSublayer:(CALayer *)layer {
  added++;
  [super addSublayer:layer];
}
- (void)insertSublayer:(CALayer *)layer atIndex:(unsigned)index {
  inserted++;
  [super insertSublayer:layer atIndex:index];
}
- (void)removeFromSuperlayer {
  removed++;
  if (![CATransaction disableActions]) removedWithActions = YES;
  [super removeFromSuperlayer];
}
@end

@interface CALayer (SpinTestFactory)
+ (CALayer *)spinTestLayer;
@end
@implementation CALayer (SpinTestFactory)
+ (CALayer *)spinTestLayer { return [SpinTestLayer layer]; }
@end

@interface SpinTestTransaction : NSObject
+ (void)begin;
+ (void)setDisableActions:(BOOL)disable;
+ (void)commit;
@end
@implementation SpinTestTransaction
+ (void)begin { transactions++; [CATransaction begin]; }
+ (void)setDisableActions:(BOOL)disable { [CATransaction setDisableActions:disable]; }
+ (void)commit { commits++; [CATransaction commit]; }
@end

#define layer spinTestLayer
#define CATransaction SpinTestTransaction
#import "apple_spin.h"
#undef CATransaction
#undef layer

// The test's decoded pictures, by id (1..7): nil, not decoded (yet).
static id<MTLTexture> test_images[8];
id<MTLTexture> mb_image_texture(int iid) { return iid > 0 && iid < 8 ? test_images[iid] : nil; }
id<MTLTexture> mb_stream_texture(int sid) { (void)sid; return nil; }
// Each window's native views: how many it has, and whether a frame put one elsewhere (taken by the window's frame that
// shows it).
static int test_views[MB_WINS], test_views_moved[MB_WINS];
int mb_views_take_moved(void) {
  int *moved = &test_views_moved[rw - render_wins], was = *moved;
  *moved = 0;
  return was;
}
int64_t mb_views_z(int32_t vid) { return vid > 0 ? (int64_t)vid : 0; }
int mb_views_frost(int n, const double *frosts) { (void)n, (void)frosts; return 0; }
// (those of every window)
int mb_views_count(void) {
  int n = 0;
  for (int i = 0; i < MB_WINS; i++) n += test_views[i];
  return n;
}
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

// A red square 4 by 4 at the top middle of a 20 by 20 picture (its pivot the middle): what is turned.
static void marker(float *d) {
  memset(d, 0, MB_INST * sizeof(float));
  d[0] = 8;
  d[1] = 0;
  d[2] = 4;
  d[3] = 4;
  d[5] = 0;
  d[8] = 1;
  d[11] = 1;
  // (cut by nothing: a cut holding everything, as the app hands it)
  d[16] = -1e9f;
  d[17] = -1e9f;
  d[18] = 1e9f;
  d[19] = 1e9f;
}

// A picture as apple_image.m decodes one: `side` by `side`, premultiplied RGBA, each pixel `rgba`.
static id<MTLTexture> picture(id<MTLDevice> d, int side, const uint8_t rgba[4]) {
  MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                width:(NSUInteger)side
                                                                               height:(NSUInteger)side
                                                                            mipmapped:NO];
  td.usage = MTLTextureUsageShaderRead;
  id<MTLTexture> t = [d newTextureWithDescriptor:td];
  uint8_t *px = malloc((size_t)side * side * 4);
  for (int i = 0; i < side * side; i++) memcpy(px + i * 4, rgba, 4);
  [t replaceRegion:MTLRegionMake2D(0, 0, (NSUInteger)side, (NSUInteger)side) mipmapLevel:0 withBytes:px bytesPerRow:(NSUInteger)side * 4];
  free(px);
  return t;
}

// Picture `tid` drawn at (x, y), w by h, whole, tinted by (r, g, b) (`tmpl`: as a template, its alpha the tint's mask).
static void picture_mark(float *d, int tid, float x, float y, float w, float h, float r, float g, float b, int tmpl) {
  memset(d, 0, MB_INST * sizeof(float));
  d[0] = x;
  d[1] = y;
  d[2] = w;
  d[3] = h;
  d[5] = 4;
  d[8] = r;
  d[9] = g;
  d[10] = b;
  d[11] = 1;
  d[14] = 1;
  d[15] = 1;
  d[16] = -1e9f;
  d[17] = -1e9f;
  d[18] = 1e9f;
  d[19] = 1e9f;
  d[20] = (float)tid;
  if (tmpl) d[22] = -1;
}

// Root `root` (its parent's bounds 100 by 100) drawn by Core Animation at media time `t` into `px` (100 by 100 BGRA,
// rows from the top of the screen).
static void ca_draw(id<MTLDevice> d, CALayer *top, double t, uint8_t *px) {
  MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                width:100
                                                                               height:100
                                                                            mipmapped:NO];
  td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
  td.storageMode = MTLStorageModeShared;
  id<MTLTexture> tex = [d newTextureWithDescriptor:td];
  CGColorSpaceRef cs = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
  // (its work on a queue of the test's, waited for after it)
  id<MTLCommandQueue> q = [d newCommandQueue];
  CARenderer *r = [CARenderer rendererWithMTLTexture:tex
                                             options:@{
                                               kCARendererColorSpace : (__bridge id)cs,
                                               kCARendererMetalCommandQueue : q
                                             }];
  CGColorSpaceRelease(cs);
  r.layer = top;
  r.bounds = top.bounds;
  [CATransaction flush];
  [r beginFrameAtTime:t timeStamp:NULL];
  [r addUpdateRect:r.bounds];
  [r render];
  [r endFrame];
  id<MTLCommandBuffer> cb = [q commandBuffer];
  [cb commit];
  [cb waitUntilCompleted];
  // (the renderer's rows from the bottom: turned to the screen's)
  uint8_t *raw = malloc(100 * 100 * 4);
  [tex getBytes:raw bytesPerRow:400 fromRegion:MTLRegionMake2D(0, 0, 100, 100) mipmapLevel:0];
  for (int y = 0; y < 100; y++) memcpy(px + y * 400, raw + (99 - y) * 400, 400);
  free(raw);
}

// Whether the screen's pixel (x, y) is red.
static int red_at(const uint8_t *px, int x, int y) {
  const uint8_t *p = px + y * 400 + x * 4;
  return p[2] > 200 && p[1] < 60 && p[0] < 60;
}

// The alpha at the middle of the picture mark `k` of `set` shows.
static int mid_alpha(MBSpinSet *set, int k, int side) {
  CGImageRef im = (__bridge CGImageRef)set.marks[@(k)].turn.contents;
  if (!im) return -1;
  CFDataRef data = CGDataProviderCopyData(CGImageGetDataProvider(im));
  int a = CFDataGetBytePtr(data)[((side / 2) * side + side / 2) * 4 + 3];
  CFRelease(data);
  return a;
}

static double fake_spin_now;
static double test_spin_now(void) { return fake_spin_now; }

static void turns_on_screen(id<MTLDevice> d, int flipped, const float *inst, int64_t hash) {
  CALayer *top = [CALayer layer];
  top.frame = CGRectMake(0, 0, 100, 100);
  top.backgroundColor = CGColorGetConstantColor(kCGColorBlack);
  CALayer *view = [CALayer layer];
  view.frame = top.bounds;
  view.geometryFlipped = flipped;
  [top addSublayer:view];
  const int wid = 7 + flipped;
  MBSpinSet *set = mb_spin_set(wid, view);
  CHECK(set != nil);
  // its picture at (30, 20), 20 by 20, its pivot (40, 30), a period of 800 ms, clockwise
  const double geo[12] = {30, 20, 20, 20, 40, 30, 0, 0, 100, 100, 800, 2};
  CHECK(mb_spin_put(set, 1, hash, geo, 1, inst, 1, NULL, 0) == 1);
  CHECK(mb_spin_npics > 0 && mb_spin_pics[0].hash == hash);
  CABasicAnimation *a = (CABasicAnimation *)[set.marks[@1].turn animationForKey:MB_SPIN_ANIM_KEY];
  double t0 = a.beginTime;
  uint8_t px[100 * 100 * 4];
  // at the turn's start: upright, the marker at the top middle (38..42, 20..24)
  ca_draw(d, top, t0 + 0.0001, px);
  CHECK(red_at(px, 40, 22));
  CHECK(!red_at(px, 40, 38) && !red_at(px, 48, 30) && !red_at(px, 32, 30));
  // a quarter of it on: clockwise on the screen, the marker at the right middle (46..50, 28..32)
  ca_draw(d, top, t0 + 0.2, px);
  CHECK(red_at(px, 48, 30));
  CHECK(!red_at(px, 40, 22) && !red_at(px, 32, 30));
  // half: the bottom middle
  ca_draw(d, top, t0 + 0.4, px);
  CHECK(red_at(px, 40, 38));
  // counter-clockwise: a quarter on, the left middle
  const double geo2[12] = {30, 20, 20, 20, 40, 30, 0, 0, 100, 100, 800, 2};
  CHECK(mb_spin_put(set, 1, hash, geo2, 0, inst, 1, NULL, 0) == 1);
  a = (CABasicAnimation *)[set.marks[@1].turn animationForKey:MB_SPIN_ANIM_KEY];
  ca_draw(d, top, a.beginTime + 0.2, px);
  CHECK(red_at(px, 32, 30));
  // cut to its clip (none of it shown past y 24): falls back on the clip-resize frame, promotes once settled
  const double cut[12] = {30, 20, 20, 20, 40, 30, 0, 0, 100, 24, 800, 2};
  CHECK(mb_spin_put(set, 1, hash, cut, 0, inst, 1, NULL, 0) == 0);
  CHECK(set.marks[@1] == nil);
  fake_spin_now += MB_SPIN_SETTLE_SEC;
  CHECK(mb_spin_put(set, 1, hash, cut, 0, inst, 1, NULL, 0) == 1);
  a = (CABasicAnimation *)[set.marks[@1].turn animationForKey:MB_SPIN_ANIM_KEY];
  ca_draw(d, top, a.beginTime + 0.0001, px);
  CHECK(red_at(px, 40, 22));
  ca_draw(d, top, a.beginTime + 0.4, px);
  CHECK(!red_at(px, 40, 38));
  mb_spin_drop(wid);
  CHECK(view.sublayers.count == 0);
}

static void reset_counts(void) {
  added = inserted = removed = transactions = commits = 0;
  removedWithActions = NO;
}

static void layer_order(const float *inst) {
  CALayer *host = [CALayer layer];
  host.bounds = CGRectMake(0, 0, 100, 100);
  MBSpinSet *set = mb_spin_set(10, host);
  double geo[12] = {0, 0, 20, 20, 10, 10, 0, 0, 100, 100, 800, 2};
  NSMutableArray<CALayer *> *clips = [NSMutableArray new];
  CAAnimation *animations[6];
  double start[6];
  mb_spin_begin(set);
  for (int i = 0; i < 6; i++) {
    CHECK(mb_spin_put(set, i, 12345, geo, 1, inst, 1, NULL, 0));
    MBSpinMark *mark = set.marks[@(i)];
    [clips addObject:mark.clip];
    animations[i] = [mark.turn animationForKey:MB_SPIN_ANIM_KEY];
    CHECK([animations[i] isKindOfClass:[CABasicAnimation class]]);
    start[i] = animations[i].beginTime;
  }
  mb_spin_end(set);
  reset_counts();
  for (int frame = 0; frame < 12; frame++) {
    mb_spin_begin(set);
    for (int i = 0; i < 6; i++) {
      CHECK(mb_spin_put(set, i, 12345, geo, 1, inst, 1, NULL, 0));
      CAAnimation *a = [set.marks[@(i)].turn animationForKey:MB_SPIN_ANIM_KEY];
      CHECK(a == animations[i] && a.beginTime == start[i]);
    }
    mb_spin_end(set);
    CHECK([set.root.sublayers isEqualToArray:clips]);
  }
  CHECK(added == 0 && inserted == 0 && removed == 0 && transactions == 0);

  // The front of the declaration list disappears. Only its own clip is detached.
  reset_counts();
  mb_spin_begin(set);
  for (int i = 1; i < 6; i++) CHECK(mb_spin_put(set, i, 12345, geo, 1, inst, 1, NULL, 0));
  mb_spin_end(set);
  CHECK(!clips[0].superlayer && !set.marks[@0]);
  CHECK([set.root.sublayers isEqualToArray:[clips subarrayWithRange:NSMakeRange(1, 5)]]);
  CHECK(removed == 1 && !removedWithActions && added == 0 && inserted == 0 && transactions == 1);

  // A second declaration that changes key 1's pivot falls back immediately instead of moving the CALayer mid-frame.
  mb_spin_begin(set);
  for (int i = 1; i < 6; i++) CHECK(mb_spin_put(set, i, 12345, geo, 1, inst, 1, NULL, 0));
  reset_counts();
  double moved_geo[12];
  memcpy(moved_geo, geo, sizeof moved_geo);
  moved_geo[4] += 0.25;
  CHECK(mb_spin_put(set, 1, 12345, moved_geo, 1, inst, 1, NULL, 0) == 0);
  CHECK(!clips[1].superlayer && !set.marks[@1]);
  CHECK(transactions == 1 && added == 0 && inserted == 0 && removed == 1 && !removedWithActions);
  mb_spin_end(set);
  CHECK(([set.root.sublayers isEqualToArray:@[clips[2], clips[3], clips[4], clips[5]]]));

  // After settling, key 1 re-promotes behind the rest with its updated pivot.
  fake_spin_now += MB_SPIN_SETTLE_SEC;
  mb_spin_begin(set);
  for (int i = 2; i < 6; i++) CHECK(mb_spin_put(set, i, 12345, geo, 1, inst, 1, NULL, 0));
  CHECK(mb_spin_put(set, 1, 12345, moved_geo, 1, inst, 1, NULL, 0) == 1);
  CHECK(set.marks[@1].turn.position.x == moved_geo[4] && set.marks[@1].turn.anchorPoint.x == moved_geo[4] / moved_geo[2]);
  clips[1] = set.marks[@1].clip;
  mb_spin_end(set);
  CHECK(([set.root.sublayers isEqualToArray:@[clips[2], clips[3], clips[4], clips[5], clips[1]]]));

  // Two surviving marks swap while a newly declared clip goes between them.
  mb_spin_begin(set);
  CHECK(mb_spin_put(set, 1, 12345, moved_geo, 1, inst, 1, NULL, 0));
  CHECK(mb_spin_put(set, 6, 12345, geo, 1, inst, 1, NULL, 0));
  CHECK(mb_spin_put(set, 2, 12345, geo, 1, inst, 1, NULL, 0));
  mb_spin_end(set);
  CHECK(([set.root.sublayers isEqualToArray:@[clips[1], set.marks[@6].clip, clips[2]]]));
  mb_spin_begin(set);
  CHECK(mb_spin_put(set, 2, 12345, geo, 1, inst, 1, NULL, 0));
  CHECK(mb_spin_put(set, 1, 12345, moved_geo, 1, inst, 1, NULL, 0));
  mb_spin_end(set);
  CHECK(([set.root.sublayers isEqualToArray:@[clips[2], clips[1]]]));

  reset_counts();
  mb_spin_begin(set);
  CHECK(mb_spin_put(set, 1, 12345, moved_geo, 1, inst, 1, NULL, 0));
  CHECK(mb_spin_put(set, 2, 12345, geo, 1, inst, 1, NULL, 0));
  CHECK(transactions == 0 && added == 0 && inserted == 0 && removed == 0);
  mb_spin_end(set);
  CHECK(([set.root.sublayers isEqualToArray:@[clips[1], clips[2]]]));
  CHECK(transactions == 1 && inserted == 1 && added == 0 && removed == 0);

  // A later declaration cannot be drawn (pixel size exceeds MB_SPIN_MOST_PX via scale). Its earlier handoff is revoked immediately.
  mb_spin_begin(set);
  CHECK(mb_spin_put(set, 2, 12345, geo, 1, inst, 1, NULL, 0));
  geo[11] = 64.0;
  reset_counts();
  CHECK(!mb_spin_put(set, 2, 12345, geo, 1, inst, 1, NULL, 0));
  CHECK(!clips[2].superlayer && !set.marks[@2] && set.order.count == 0);
  CHECK(removed == 1 && !removedWithActions && transactions == 1);
  mb_spin_end(set);
  CHECK(set.root.sublayers.count == 0);
  mb_spin_drop(10);
}

// Observe the real Metal path without a window. The drawable must be presented on the
// main thread in the still-open transaction that changed the layers, even with identical
// pixels (acquisition runs on `tx_drawable_q` for bounded waits).
@interface SpinMetalLayer : CAMetalLayer
@property(nonatomic) int synchronizedDraws;
@property(nonatomic) int transactionDraws;  // presented on the main thread, shown with its transaction
@end
static void spin_tx_present_hook(CAMetalLayer *layer, int wid) {
  (void)wid;
  if ([layer isKindOfClass:[SpinMetalLayer class]] && layer.presentsWithTransaction && [NSThread isMainThread]) {
    SpinMetalLayer *sl = (SpinMetalLayer *)layer;
    sl.transactionDraws++;
    if ([CATransaction disableActions] && transactions == 1 && commits == 0) sl.synchronizedDraws++;
  }
}
@implementation SpinMetalLayer
- (id<CAMetalDrawable>)nextDrawable {
  // (the layer waits for one as long as it takes, see main; none all the same where the system cannot make one, as on a
  // Mac short of memory: asked for again, 5 s in all. Frames meant to have none: mb_test_no_drawable)
  static atomic_int more = 500;
  id<CAMetalDrawable> drawable = [super nextDrawable];
  if (!drawable) fprintf(stderr, "apple_spin_test: no drawable from the system, asked for again\n");
  while (!drawable && atomic_fetch_sub(&more, 1) > 0) {
    usleep(10000);
    drawable = [super nextDrawable];
  }
  return drawable;
}
@end

// The GPU is done with the frames so far and, where it failed one (as a virtual Mac's may), which is told, the back-off
// after it is over: a frame the queue is given sooner is not drawn, but asked for again (gpu_record_frame). So what the
// GPU makes of one frame decides nothing of the next one's way to the screen.
static void frames_over(void) {
  present_drain();
  CHECK(inflight_drain_bounded(3, 10000));
  for (int i = 0; i < 2; i++)
    while (atomic_load(&render_wins[i].gpu_backoff_until_us) > (uint64_t)(CACurrentMediaTime() * 1e6)) usleep(1000);
  os_unfair_lock_lock(&mb_test_why_mu);
  if (strstr(mb_test_why, "commands failed"))
    fprintf(stderr, "apple_spin_test: the GPU failed a frame:\n%s", mb_test_why);
  mb_test_why_n = 0;
  mb_test_why[0] = 0;
  os_unfair_lock_unlock(&mb_test_why_mu);
}

// Why frames were not shown since then, as the renderer says it.
static void say_why(void) {
  os_unfair_lock_lock(&mb_test_why_mu);
  fprintf(stderr, "%s", mb_test_why_n ? mb_test_why : "  nothing said\n");
  os_unfair_lock_unlock(&mb_test_why_mu);
}

static void handoff(SpinMetalLayer *host, const float *inst) {
  double geo[] = {0, 0, 20, 20, 10, 10, 0, 0, 100, 100, 800, 2};
  for (int step = 0; step < 8; step++) {
    @autoreleasepool {
      frames_over();
      reset_counts();
      MBSpinFrame outer = mb_spin_frame_begin(9);
      MBSpinSet *set = mb_spin_set(9, host);
      mb_spin_begin(set);
      if (step == 2) geo[0] = 2;
      if (step == 3) fake_spin_now += MB_SPIN_SETTLE_SEC;
      if (step == 4) {
        CHECK(!mb_spin_fallback(set, @1));
      } else if (step < 6) {
        // step 2 moves geo: falls back to Metal atomically (returns 0, still sets txChanged once).
        CHECK(mb_spin_put(set, 1, step < 3 ? 71 : 72, geo, 1, inst, 1, NULL, 0) == (step != 2));
      }
      mb_spin_end(set);
      // Mount, steady, move (atomic fallback), settle + replace image, fall back, mount, omit, steady.
      BOOL txChanged = step != 1 && step != 7;
      CHECK(mb_spin_tx_dirty(9) == txChanged && !mb_spin_tx_dirty(0));
      CHECK(transactions == txChanged && commits == 0);
      MBSpinFrame nested = mb_spin_frame_begin(0);
      CHECK(!mb_spin_tx_dirty(0) && !mb_spin_tx_dirty(9));
      mb_spin_frame_end(nested);
      int before = host.synchronizedDraws;
      // (one the same as the last is drawn only where the GPU failed the last)
      const int again = atomic_load(&rw->gpu_failed);
      CHECK(mb_render_present_frame(inst, 1, 0, 0, 0, 0, mb_spin_tx_dirty(9)) == (txChanged || again));
      CHECK(host.synchronizedDraws == before + txChanged && commits == 0);
      CHECK(!host.presentsWithTransaction);
      mb_spin_frame_end(outer);
      CHECK(!mb_spin_tx_dirty(9) && commits == txChanged);
      [CATransaction flush];
    }
  }
  mb_spin_drop(9);
}

static void sync_no_drawable_retry(SpinMetalLayer *host, const float *inst) {
  // A synchronous host-layer present (last arg == 1) returns 0 when nextDrawable fails, consumes
  // mb_test_no_drawable, restores presentsWithTransaction to NO, and succeeds on the next identical
  // synchronous present.
  frames_over();
  @autoreleasepool {
    [CATransaction begin];
    [CATransaction setDisableActions:YES];
    atomic_store(&mb_test_no_drawable, 1);
    CHECK(mb_render_present_frame(inst, 1, 0, 0, 0, 0, 1) == 0);
    CHECK(atomic_load(&mb_test_no_drawable) == 0);
    CHECK(!host.presentsWithTransaction);
    [CATransaction commit];
    [CATransaction flush];
  }
  @autoreleasepool {
    [CATransaction begin];
    [CATransaction setDisableActions:YES];
    CHECK(mb_render_present_frame(inst, 1, 0, 0, 0, 0, 1) == 1);
    CHECK(!host.presentsWithTransaction);
    [CATransaction commit];
    [CATransaction flush];
  }
  CFTimeInterval end = CACurrentMediaTime() + 5.0;
  while (gpu_retry_state[0].due_us != 0 && CACurrentMediaTime() < end)
    CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.005, false);
  CHECK(gpu_retry_state[0].due_us == 0);
}

// The frame that puts a native view elsewhere is shown with the main thread's transaction, and so are the next ones for
// a while, nothing moved in them (a window sized step by step: what is drawn between two steps keeps its place among
// them). Once that while is over a frame is the queue's, and so is one that shows no native view: the window's is
// behind the edge of what holds it (OUT_OF_SIGHT), or it has none (NO_VIEW). So are those of the window beside it
// (BESIDE), which has none, whatever the first one shows: only the frame of its own new size is shown with the
// transaction.
static void frames_after_a_move(SpinMetalLayer *host, const float *inst) {
  enum { MOVED = 1, SIZED = 2, RESTED = 4, NO_VIEW = 8, OUT_OF_SIGHT = 16, BESIDE = 32 };
  const struct {
    int how, tx;
  } steps[] = {
      {RESTED, 0}, {0, 0}, {MOVED, 1}, {0, 1}, {0, 1}, {RESTED, 0}, {0, 0}, {MOVED, 1}, {OUT_OF_SIGHT, 0}, {0, 1},
      {RESTED, 0}, {SIZED, 1}, {0, 1}, {RESTED, 0},
      {BESIDE | RESTED, 0}, {BESIDE | SIZED, 1}, {BESIDE, 0}, {0, 0}, {MOVED, 1}, {BESIDE, 0}, {0, 1}, {RESTED, 0},
      {SIZED | NO_VIEW, 1}, {NO_VIEW, 0}, {NO_VIEW, 0},
  };
  SpinMetalLayer *beside = [SpinMetalLayer layer];
  mb_render_use(1);
  mb_render_init(beside);
  beside.allowsNextDrawableTimeout = NO;
  mb_render_set_size(100, 100, 2);
  mb_render_use(0);
  // (no clock waited for: the while is an hour, and over when the test says so)
  const double rest = tx_rest_s;
  tx_rest_s = 3600;
  // (the canvas clear all along: a view that comes into sight or goes makes no layer opaque or clear, which is shown
  // with the transaction for its own sake)
  const int clear = rw->clear;
  const BOOL opaque = host.opaque;
  rw->clear = 1;
  host.opaque = NO;
  // what is drawn, and before it the hole through which the window's view is seen
  float f[2 * MB_INST];
  memcpy(f, inst, MB_INST * sizeof *f);
  memcpy(f + MB_INST, inst, MB_INST * sizeof *f);
  f[5] = 9;
  f[20] = MB_VIEW_TEX + 1;
  for (int i = 0; i < (int)(sizeof steps / sizeof steps[0]); i++) {
    @autoreleasepool {
      const int how = steps[i].how, bare = (how & (NO_VIEW | BESIDE)) != 0;
      SpinMetalLayer *l = how & BESIDE ? beside : host;
      mb_render_use(how & BESIDE ? 1 : 0);
      test_views[0] = !(how & NO_VIEW);
      test_views_moved[0] = (how & MOVED) != 0;
      f[18] = how & OUT_OF_SIGHT ? 0 : 1e9f;
      if (how & RESTED) rw->with_tx_at = -1e9;
      f[MB_INST + 1] = (float)(i % 4 + 1);
      int before = l.transactionDraws;
      [CATransaction begin];
      if (how & SIZED) {
        // (as mac_app.m has it while it draws a window of a new size)
        l.presentsWithTransaction = YES;
        mb_render_set_size(100 + i, 100, 2);
      }
      int ok = mb_render_present_frame(f + bare * MB_INST, 2 - bare, 0, 0, 0, 0, 0);
      if (ok != 1) {
        fprintf(stderr, "frame %d: mb_render_present_frame returned %d\n", i, ok);
        say_why();
        failed++;
      }
      present_drain();
      if (l.transactionDraws != before + steps[i].tx) {
        fprintf(stderr, "frame %d: %d shown with the transaction\n", i, l.transactionDraws - before);
        say_why();
        failed++;
      }
      CHECK(l.presentsWithTransaction == ((how & SIZED) != 0));
      l.presentsWithTransaction = NO;
      [CATransaction commit];
      [CATransaction flush];
    }
  }
  mb_render_use(0);
  mb_render_forget(1);
  mb_render_set_size(100, 100, 2);
  test_views[0] = 0;
  rw->clear = clear;
  host.opaque = opaque;
  tx_rest_s = rest;
}

// What the command buffers are told of when a drawable is shown: `presented_from` the time (s), 0 as soon as it is drawn.
// It goes at once here, whatever the time: no window shows it.
static int presented;
static double presented_from;
static void (*present_drawable)(id self, SEL _cmd, id<MTLDrawable> drawable);
static void test_present(id self, SEL _cmd, id<MTLDrawable> drawable) {
  presented++, presented_from = 0;
  present_drawable(self, _cmd, drawable);
}
static void test_present_at(id self, SEL _cmd, id<MTLDrawable> drawable, CFTimeInterval at) {
  (void)_cmd;
  presented++, presented_from = at;
  present_drawable(self, @selector(presentDrawable:), drawable);
}

// A window is held for whole refreshes after the time it is to be, the fewest by which a busy Mac has drawn its frame, a
// refresh as long as its display's or a sixtieth of a second; and never less than it is already.
static void how_long_held(void) {
  const double hz[] = {60, 120, 90, 75, 144, 24, 0};
  CHECK(!mb_render_hold(-1, 1e9) && !mb_render_hold(MB_WINS, 1e9) && !mb_render_hold(1, 1e9));  // (no such window)
  CHECK(!mb_render_held_till(-1) && !mb_render_held_till(MB_WINS) && !mb_render_held_till(0));
  for (int i = 0; i < (int)(sizeof hz / sizeof hz[0]); i++) {
    const double refresh = 1 / (hz[i] > 0 ? hz[i] : 60);
    rw->ps_top_hz = hz[i];
    for (double in = -0.01; in < 0.06; in += 0.003) {
      rw->held_till = 0;
      const double before = CACurrentMediaTime(), at = before + in, till = mb_render_hold(0, at), after = CACurrentMediaTime();
      const double n = (till - at) / refresh;
      CHECK(n > -1e-4 && fabs(n - round(n)) < 1e-4);
      CHECK(till > before + FRAME_READY_S - 1e-6 && (n < 0.5 || till - refresh < after + FRAME_READY_S + 1e-6));
      CHECK(mb_render_held_till(0) == till || CACurrentMediaTime() >= till);
    }
  }
  const double far = CACurrentMediaTime() + 3600;
  CHECK(mb_render_hold(0, far) == far && mb_render_hold(0, far - 1) == far && mb_render_held_till(0) == far);
  rw->held_till = CACurrentMediaTime();
  CHECK(!mb_render_held_till(0));
}

// Of a window that is held (mb_render_hold) no frame is shown with the transaction, a view put elsewhere for it or not: the
// first the layer has a drawable for is presented for the time it is held till, and those after it as they are drawn. Then
// they are shown with the transaction for a while. A window is not held while it is being sized; a frame whose canvas a
// layer is put over with the transaction (SPUN), or that shows no view any more or one again (GROUND), is shown with it all
// the same, and is not the one for that time. Each row is a frame, of window 0 or the one BESIDE it, that comes after what
// becomes of window 0: held till a time (HELD), or that time is OVER.
static void frames_while_held(SpinMetalLayer *host, const float *inst) {
  enum { NONE, HELD, OVER };
  enum {
    MOVED = 1, SIZED = 2, SPUN = 4, GROUND = 8, BESIDE = 16, SETTLES = 32, RESTED = 64,  // (how it is made)
    LOST = 128,    // (no drawable for it)
    WAITS = 256,   // (not drawn yet as the next comes, which takes its place)
    TX = 512, TIMED = 1024,  // (shown with the transaction, for that time; else as it is drawn)
  };
  const struct {
    int told, how;
  } rows[] = {
      {NONE, RESTED}, {NONE, BESIDE | TX}, {NONE, MOVED | TX}, {NONE, TX},
      // the first of three, in which views are put elsewhere, that beside it, one drawn again, and those after them
      {HELD, MOVED | TIMED}, {NONE, MOVED}, {NONE, 0}, {NONE, BESIDE}, {NONE, BESIDE | MOVED | TX}, {NONE, SETTLES},
      {OVER, TX}, {NONE, TX}, {NONE, RESTED},
      // held twice before the first time is over
      {HELD, TIMED}, {HELD, TIMED}, {NONE, 0}, {OVER, SETTLES}, {NONE, TX}, {NONE, RESTED},
      // one that is not shown leaves the time to the next
      {HELD, LOST}, {NONE, TIMED}, {NONE, 0}, {HELD, MOVED | WAITS}, {NONE, TIMED}, {NONE, 0}, {OVER, TX}, {NONE, RESTED},
      {HELD, SPUN | TX}, {NONE, TIMED}, {NONE, SPUN | TX}, {NONE, 0}, {HELD, GROUND | TX}, {NONE, TX}, {NONE, TIMED}, {OVER, TX},
      {HELD, SIZED | TX}, {NONE, TX}, {NONE, RESTED}, {HELD, TIMED}, {NONE, SIZED | TX}, {NONE, 0}, {OVER, TX}, {NONE, RESTED},
  };
  Class buffers = object_getClass([queue commandBuffer]);
  Method plain = class_getInstanceMethod(buffers, @selector(presentDrawable:)), timed = class_getInstanceMethod(buffers, @selector(presentDrawable:atTime:));
  present_drawable = (void (*)(id, SEL, id<MTLDrawable>))method_getImplementation(plain);
  IMP present_at = method_getImplementation(timed);
  class_replaceMethod(buffers, @selector(presentDrawable:), (IMP)test_present, method_getTypeEncoding(plain));
  class_replaceMethod(buffers, @selector(presentDrawable:atTime:), (IMP)test_present_at, method_getTypeEncoding(timed));
  how_long_held();
  SpinMetalLayer *beside = [SpinMetalLayer layer];
  mb_render_use(1);
  mb_render_init(beside);
  beside.allowsNextDrawableTimeout = NO;
  mb_render_set_size(100, 100, 2);
  mb_render_use(0);
  // (no clock is waited for: each time is an hour away and over when its row says so, and so does a window rest)
  const double rest = tx_rest_s, start = CACurrentMediaTime();
  tx_rest_s = 3600;
  const int clear = rw->clear;
  const BOOL opaque = host.opaque;
  rw->clear = 1;
  host.opaque = NO;
  float f[2 * MB_INST];
  memcpy(f, inst, MB_INST * sizeof *f);
  memcpy(f + MB_INST, inst, MB_INST * sizeof *f);
  f[5] = 9;
  f[18] = 1e9f;
  f[20] = MB_VIEW_TEX + 1;
  test_views[0] = 1;
  double till = 0;
  int with_tx = 0, by_queue = 0, tracked = 0;
  for (int i = 0; i < (int)(sizeof rows / sizeof rows[0]); i++) {
    @autoreleasepool {
      const int how = rows[i].how, wid = (how & BESIDE) != 0;
      const BOOL took_place = i > 0 && (rows[i - 1].how & WAITS);
      if (!took_place) frames_over();
      SpinMetalLayer *l = wid ? beside : host;
      mb_render_use(wid);
      [CATransaction begin];
      l.presentsWithTransaction = (how & SIZED) != 0;
      if (how & RESTED) rw->with_tx_at = -1e9;
      if (rows[i].told == HELD) {
        const double at = start + 3600 + i, got = mb_render_hold(0, at);
        CHECK(got == (how & SIZED ? 0 : at));
        till = got;
      } else if (rows[i].told == OVER) {
        // (an hour gone by for all it goes by, and a millisecond: the next look may find the clock where this one does)
        const double gone = till - CACurrentMediaTime() + 0.001;
        rw->held_till -= gone;
        rw->with_tx_at -= gone;
        till = 0;
      }
      CHECK(mb_render_held_till(0) == (how & SIZED ? 0 : till) && mb_render_held_till(1) == 0);
      test_views_moved[wid] = (how & MOVED) != 0;
      rw->clear = !(how & GROUND);
      f[MB_INST + 1] = (float)(i % 4 + 1);
      if (!took_place) with_tx = l.transactionDraws, by_queue = presented, tracked = atomic_load(&ps_test_submitted);
      if (how & WAITS) dispatch_suspend(present_q);
      if (how & LOST) atomic_store(&mb_test_no_drawable, 1);
      if (how & SETTLES) {
        os_unfair_lock_lock(&present_mu);
        rw->ad_settle_dirty = (MBDirty){.told = 1, .whole = 1};
        os_unfair_lock_unlock(&present_mu);
        atomic_store(&rw->ad_settling, 1);
        CHECK(mb_render_adaptive_step(0) == 1);
      } else {
        // (as on a display of 120 Hz, where it is kept when each is shown; a picture alone where no view is seen through it)
        rw->ps_top_hz = 120;
        const int alone = (how & (GROUND | BESIDE)) != 0;
        CHECK(mb_render_present_frame(f + alone * MB_INST, 2 - alone, 0, 0, 0, 0, (how & SPUN) != 0) == 1);
      }
      if (took_place) dispatch_resume(present_q);
      if (!(how & WAITS)) {
        present_drain();
        atomic_store(&rw->ad_settling, 0);
        const int tx = (how & TX) != 0, shown = !(how & LOST);
        const int txs = l.transactionDraws - with_tx, queued = presented - by_queue, kept = atomic_load(&ps_test_submitted) - tracked;
        const double from = how & TIMED ? till : 0;
        if (txs != tx || queued != (!tx && shown) || (queued && presented_from != from) || (!(how & SETTLES) && kept != (!tx && shown && (wid || till == 0)))) {
          fprintf(stderr, "frame %d: %d shown with the transaction, %d by the queue from %.3f on, %d kept\n", i, txs, queued, queued && presented_from > 0 ? presented_from - start : 0, kept);
          say_why();
          failed++;
        }
      }
      l.presentsWithTransaction = NO;
      [CATransaction commit];
      [CATransaction flush];
    }
  }
  // (the one that was given no drawable asks for another frame)
  for (const double end = CACurrentMediaTime() + 5; gpu_retry_state[0].due_us && CACurrentMediaTime() < end;)
    CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.005, false);

  // P2-1: A retry_with_tx leftover from a dropped tx frame must NOT bypass timed async
  // presentation while held (no immediate sync tx, uses presentDrawable:atTime:, clears
  // retry_with_tx on enqueue), and must still preserve tx follow on the first OVER frame.
  {
    frames_over();
    tx_rest_s = 0.1;
    rw->clear = 1;
    host.opaque = NO;
    test_views[0] = 1;
    const double hold_till = mb_render_hold(0, start + 3600.0 + 100.0);
    CHECK(hold_till > CACurrentMediaTime() + 100.0 && hold_till > rw->presented_for);
    retry_with_tx[0] = 1;
    f[MB_INST + 1] = 11.0f;
    with_tx = host.transactionDraws, by_queue = presented;
    presented_from = 0;
    [CATransaction begin];
    CHECK(mb_render_present_frame(f, 2, 0, 0, 0, 0, 0) == 1);
    present_drain();
    [CATransaction commit];
    [CATransaction flush];
    CHECK(host.transactionDraws == with_tx);
    CHECK(presented - by_queue == 1 && presented_from == hold_till);
    CHECK(retry_with_tx[0] == 0 && rw->with_tx_at >= hold_till);

    const double gone = hold_till - CACurrentMediaTime() + 0.001;
    rw->held_till -= gone;
    rw->with_tx_at -= gone;
    with_tx = host.transactionDraws;
    f[MB_INST + 1] = 12.0f;
    [CATransaction begin];
    CHECK(mb_render_present_frame(f, 2, 0, 0, 0, 0, 0) == 1);
    present_drain();
    [CATransaction commit];
    [CATransaction flush];
    CHECK(host.transactionDraws == with_tx + 1 && !host.presentsWithTransaction);
    rw->held_till = 0;
    rw->with_tx_at = 0;

    // R5 P2: HELD + retry_with_tx -> first frame LOST (no drawable) -> SETTLES frame while still
    // held must carry fr->held_till and present atTime: hold_till, then OVER still follows with tx.
    frames_over();
    const double hold2 = mb_render_hold(0, start + 3600.0 + 200.0);
    CHECK(hold2 > CACurrentMediaTime() + 100.0 && hold2 > rw->presented_for);
    retry_with_tx[0] = 1;
    f[MB_INST + 1] = 13.0f;
    with_tx = host.transactionDraws, by_queue = presented;
    presented_from = 0;
    atomic_store(&mb_test_no_drawable, 1);
    [CATransaction begin];
    CHECK(mb_render_present_frame(f, 2, 0, 0, 0, 0, 0) == 1);
    present_drain();
    [CATransaction commit];
    [CATransaction flush];
    CHECK(host.transactionDraws == with_tx && presented == by_queue);
    CHECK(retry_with_tx[0] == 0 && rw->presented_for < hold2);

    os_unfair_lock_lock(&present_mu);
    rw->ad_settle_dirty = (MBDirty){.told = 1, .whole = 1};
    os_unfair_lock_unlock(&present_mu);
    atomic_store(&rw->ad_settling, 1);
    with_tx = host.transactionDraws, by_queue = presented;
    presented_from = 0;
    CHECK(mb_render_adaptive_step(0) == 1);
    present_drain();
    atomic_store(&rw->ad_settling, 0);
    CHECK(host.transactionDraws == with_tx);
    CHECK(presented - by_queue == 1 && presented_from == hold2);
    CHECK(rw->presented_for == hold2);

    const double gone2 = hold2 - CACurrentMediaTime() + 0.001;
    rw->held_till -= gone2;
    rw->with_tx_at -= gone2;
    with_tx = host.transactionDraws;
    f[MB_INST + 1] = 14.0f;
    [CATransaction begin];
    CHECK(mb_render_present_frame(f, 2, 0, 0, 0, 0, 0) == 1);
    present_drain();
    [CATransaction commit];
    [CATransaction flush];
    CHECK(host.transactionDraws == with_tx + 1 && !host.presentsWithTransaction);
    for (const double end = CACurrentMediaTime() + 5; gpu_retry_state[0].due_us && CACurrentMediaTime() < end;)
      CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.005, false);
    rw->held_till = 0;
    rw->with_tx_at = 0;
  }

  mb_render_forget(1);
  mb_render_use(0);
  test_views[0] = 0;
  rw->clear = clear;
  rw->ps_top_hz = 0;
  host.opaque = opaque;
  tx_rest_s = rest;
  class_replaceMethod(buffers, @selector(presentDrawable:), (IMP)present_drawable, method_getTypeEncoding(plain));
  class_replaceMethod(buffers, @selector(presentDrawable:atTime:), present_at, method_getTypeEncoding(timed));
}

// A retry succeeding while a window is held must preserve the future `held_till` follow timestamp
// rather than clamping `with_tx_at` back to `now` (which would drop tx follow on the first OVER frame).
static void held_retry_preserves_follow(SpinMetalLayer *host, const float *inst) {
  frames_over();
  const double rest = tx_rest_s;
  const int clear = rw->clear;
  const BOOL opaque = host.opaque;
  tx_rest_s = 0.1;
  rw->clear = 1;
  host.opaque = NO;
  test_views[0] = 1;
  float f[2 * MB_INST];
  memcpy(f, inst, MB_INST * sizeof *f);
  memcpy(f + MB_INST, inst, MB_INST * sizeof *f);
  f[5] = 9;
  f[18] = 1e9f;
  f[20] = MB_VIEW_TEX + 1;

  // Explicit tx retry (e.g. opaque_changed / spin_changed) while held still preserves held_till via fmax.
  const double till = mb_render_hold(0, CACurrentMediaTime() + 3600.0);
  CHECK(till > CACurrentMediaTime() + 100.0);
  retry_with_tx[0] = 1;
  f[MB_INST + 1] = 1.0f;
  [CATransaction begin];
  CHECK(mb_render_present_frame(f, 2, 0, 0, 0, 0, 1) == 1);
  [CATransaction commit];
  [CATransaction flush];
  CHECK(retry_with_tx[0] == 0);
  CHECK(rw->with_tx_at >= till);

  // Move straight past held_till into OVER; first hole-content change must still follow with tx.
  const double gone = till - CACurrentMediaTime() + 0.001;
  rw->held_till -= gone;
  rw->with_tx_at -= gone;
  const int before = host.transactionDraws;
  f[MB_INST + 1] = 2.0f;
  [CATransaction begin];
  CHECK(mb_render_present_frame(f, 2, 0, 0, 0, 0, 0) == 1);
  [CATransaction commit];
  [CATransaction flush];
  CHECK(host.transactionDraws == before + 1);
  CHECK(!host.presentsWithTransaction);

  rw->held_till = 0;
  rw->with_tx_at = 0;
  test_views[0] = 0;
  rw->clear = clear;
  host.opaque = opaque;
  tx_rest_s = rest;
}

// Regression tests for moving/scrolling fallback to async Metal and settle-delay re-promotion.
static void scroll_fallback(SpinMetalLayer *host, const float *inst) {
  double geo[12] = {10, 10, 20, 20, 20, 20, 0, 0, 400, 300, 800, 2};
  fake_spin_now = 100.0;

  // (a) Stationary spinner promotes to CALayer on mount, then steady frames leave mb_spin_tx_dirty == 0.
  {
    reset_counts();
    MBSpinFrame outer = mb_spin_frame_begin(11);
    MBSpinSet *set = mb_spin_set(11, host);
    mb_spin_begin(set);
    CHECK(mb_spin_put(set, 1, 0xA001, geo, 1, inst, 1, NULL, 0) == 1);
    mb_spin_end(set);
    CHECK(mb_spin_tx_dirty(11) == YES && transactions == 1 && commits == 0);
    int syncBefore = host.synchronizedDraws;
    CHECK(mb_render_present_frame(inst, 1, 0, 0, 0, 0, mb_spin_tx_dirty(11)) == 1);
    CHECK(host.synchronizedDraws == syncBefore + 1);
    mb_spin_frame_end(outer);
    CHECK(mb_spin_count(11) == 1 && set.geos.count == 1);
    [CATransaction flush];
  }
  for (int i = 0; i < 3; i++) {
    fake_spin_now += 0.016;
    reset_counts();
    MBSpinFrame outer = mb_spin_frame_begin(11);
    MBSpinSet *set = mb_spin_set(11, host);
    mb_spin_begin(set);
    CHECK(mb_spin_put(set, 1, 0xA001, geo, 1, inst, 1, NULL, 0) == 1);
    mb_spin_end(set);
    CHECK(mb_spin_tx_dirty(11) == NO && transactions == 0 && commits == 0);
    mb_spin_frame_end(outer);
  }

  // (b) Continuous scrolling frames: frame 1 atomically detaches the CALayer (dirty == 1),
  // frames 2..N stay on Metal with mb_spin_tx_dirty == 0 and zero synchronous presents.
  for (int f = 1; f <= 10; f++) {
    fake_spin_now += 0.016;
    geo[1] -= 4.0;
    geo[5] -= 4.0;
    reset_counts();
    MBSpinFrame outer = mb_spin_frame_begin(11);
    MBSpinSet *set = mb_spin_set(11, host);
    mb_spin_begin(set);
    CHECK(mb_spin_put(set, 1, 0xA001, geo, 1, inst, 1, NULL, 0) == 0);
    mb_spin_end(set);
    BOOL expectDirty = (f == 1);
    CHECK(mb_spin_tx_dirty(11) == expectDirty && transactions == expectDirty && commits == 0);
    int syncBefore = host.synchronizedDraws;
    float scrollInst[MB_INST];
    memcpy(scrollInst, inst, sizeof scrollInst);
    scrollInst[1] = (float)f;
    CHECK(mb_render_present_frame(scrollInst, 1, 0, 0, 0, 0, mb_spin_tx_dirty(11)) == 1);
    CHECK(host.synchronizedDraws == syncBefore + expectDirty);
    mb_spin_frame_end(outer);
    CHECK(mb_spin_count(11) == 0 && set.geos.count == 1);
    if (f == 1) [CATransaction flush];
  }
  present_drain();

  // (c) Scrolling stops: stay on Metal throughout cooldown (< MB_SPIN_SETTLE_SEC),
  // promote back once >= MB_SPIN_SETTLE_SEC (dirty == 1 once), then steady (dirty == 0).
  const double stoppedAt = fake_spin_now;
  const double cooldownSteps[3] = {0.016, 0.10, MB_SPIN_SETTLE_SEC - 0.005};
  for (int i = 0; i < 3; i++) {
    fake_spin_now = stoppedAt + cooldownSteps[i];
    reset_counts();
    MBSpinFrame outer = mb_spin_frame_begin(11);
    MBSpinSet *set = mb_spin_set(11, host);
    mb_spin_begin(set);
    CHECK(mb_spin_put(set, 1, 0xA001, geo, 1, inst, 1, NULL, 0) == 0);
    mb_spin_end(set);
    CHECK(mb_spin_tx_dirty(11) == NO && transactions == 0 && commits == 0 && mb_spin_count(11) == 0);
    mb_spin_frame_end(outer);
  }
  fake_spin_now = stoppedAt + MB_SPIN_SETTLE_SEC;
  {
    reset_counts();
    MBSpinFrame outer = mb_spin_frame_begin(11);
    MBSpinSet *set = mb_spin_set(11, host);
    mb_spin_begin(set);
    CHECK(mb_spin_put(set, 1, 0xA001, geo, 1, inst, 1, NULL, 0) == 1);
    mb_spin_end(set);
    CHECK(mb_spin_tx_dirty(11) == YES && transactions == 1 && commits == 0 && mb_spin_count(11) == 0);
    mb_spin_frame_end(outer);
    CHECK(mb_spin_count(11) == 1);
    [CATransaction flush];
  }
  for (int i = 0; i < 2; i++) {
    fake_spin_now += 0.016;
    reset_counts();
    MBSpinFrame outer = mb_spin_frame_begin(11);
    MBSpinSet *set = mb_spin_set(11, host);
    mb_spin_begin(set);
    CHECK(mb_spin_put(set, 1, 0xA001, geo, 1, inst, 1, NULL, 0) == 1);
    mb_spin_end(set);
    CHECK(mb_spin_tx_dirty(11) == NO && transactions == 0 && commits == 0 && mb_spin_count(11) == 1);
    mb_spin_frame_end(outer);
  }

  // Disappearing keys are purged from tracking state (both promoted and Metal-fallback keys).
  {
    fake_spin_now += 0.016;
    MBSpinSet *set = mb_spin_set(11, host);
    double geo2[12] = {50, 50, 20, 20, 60, 60, 0, 0, 400, 300, 800, 2};
    mb_spin_begin(set);
    CHECK(mb_spin_put(set, 1, 0xA001, geo, 1, inst, 1, NULL, 0) == 1);
    CHECK(mb_spin_put(set, 2, 0xA001, geo2, 1, inst, 1, NULL, 0) == 1);
    mb_spin_end(set);
    CHECK(set.geos.count == 2 && set.marks.count == 2);
    // Move key 2 into Metal fallback, keep key 1 stationary.
    fake_spin_now += 0.016;
    geo2[0] += 3.0;
    geo2[4] += 3.0;
    mb_spin_begin(set);
    CHECK(mb_spin_put(set, 1, 0xA001, geo, 1, inst, 1, NULL, 0) == 1);
    CHECK(mb_spin_put(set, 2, 0xA001, geo2, 1, inst, 1, NULL, 0) == 0);
    mb_spin_end(set);
    CHECK(set.geos.count == 2 && set.marks.count == 1 && set.geos[@2] != nil && set.marks[@2] == nil);
    // Omit key 2: tracking state removed with zero CALayer transaction.
    reset_counts();
    mb_spin_begin(set);
    CHECK(mb_spin_put(set, 1, 0xA001, geo, 1, inst, 1, NULL, 0) == 1);
    mb_spin_end(set);
    CHECK(set.geos.count == 1 && set.geos[@2] == nil && set.marks.count == 1 && transactions == 0);
    // Omit key 1: both mark and tracking state removed.
    mb_spin_begin(set);
    mb_spin_end(set);
    CHECK(set.geos.count == 0 && set.marks.count == 0);
  }

  // Geometry changes across clip position, clip size, element size, and pivot all trigger fallback.
  for (int field = 0; field < 10; field++) {
    double base[12] = {20, 20, 20, 20, 30, 30, 0, 0, 400, 300, 800, 2};
    MBSpinSet *set = mb_spin_set(11, host);
    mb_spin_begin(set);
    CHECK(mb_spin_put(set, 10 + field, 0xA002, base, 1, inst, 1, NULL, 0) == 1);
    mb_spin_end(set);
    base[field] += 1.0;
    mb_spin_begin(set);
    CHECK(mb_spin_put(set, 10 + field, 0xA002, base, 1, inst, 1, NULL, 0) == 0);
    mb_spin_end(set);
    CHECK(set.marks[@(10 + field)] == nil && set.geos[@(10 + field)] != nil);
    // Clean up for next iteration.
    mb_spin_begin(set);
    mb_spin_end(set);
    CHECK(set.geos.count == 0);
  }
  mb_spin_drop(11);
  CHECK(mb_spin_sets[@11] == nil);
}

static void present_failure_staging(SpinMetalLayer *hostLayer, const float *inst) {
  CALayer *host = [CALayer layer];
  host.bounds = CGRectMake(0, 0, 100, 100);
  double g1[] = {0, 0, 20, 20, 10, 10, 0, 0, 100, 100, 800, 2};
  double g2[] = {30, 0, 20, 20, 40, 10, 0, 0, 100, 100, 800, 2};

  // Frame 1: mount key 1 staged; zero CALayer/root mutation before mb_spin_on_present(11, 1) (P3).
  MBSpinFrame f1 = mb_spin_frame_begin(11);
  MBSpinSet *set = mb_spin_set(11, host);
  mb_spin_begin(set);
  CHECK(mb_spin_put(set, 1, 9001, g1, 1, inst, 1, NULL, 0) == 1);
  mb_spin_end(set);
  CHECK(set.root.superlayer == nil && host.sublayers.count == 0);
  CHECK(set.marks[@1] == nil && set.root.sublayers.count == 0);
  CHECK(mb_spin_tx_dirty(11) == YES);
  mb_spin_on_present(11, 1);
  MBSpinMark *m1 = set.marks[@1];
  CHECK(set.root.superlayer == host && host.sublayers.count == 1);
  CHECK(m1 && m1.clip.superlayer == set.root && set.root.sublayers.count == 1);
  mb_spin_frame_end(f1);
  CHECK(set.deferredWants == nil);

  // Frame 2: omit key 1 and add key 2, then fail present (0) -> zero CALayer mutation.
  MBSpinFrame f2 = mb_spin_frame_begin(11);
  mb_spin_begin(set);
  CHECK(mb_spin_put(set, 2, 9002, g2, 1, inst, 1, NULL, 0) == 1);
  mb_spin_end(set);
  CHECK(set.marks[@1] == m1 && set.marks[@2] == nil && m1.clip.superlayer == set.root);
  mb_spin_on_present(11, 0);
  CHECK(set.marks[@1] == m1 && set.marks[@2] == nil && m1.clip.superlayer == set.root);
  CHECK(set.deferredWants != nil && mb_spin_tx_dirty(11));
  mb_spin_frame_end(f2);

  // Frame 3: retry succeeds (present == 1): key 1 removed, key 2 added.
  MBSpinFrame f3 = mb_spin_frame_begin(11);
  mb_spin_begin(set);
  CHECK(mb_spin_put(set, 2, 9002, g2, 1, inst, 1, NULL, 0) == 1);
  mb_spin_end(set);
  CHECK(set.marks[@1] == m1 && set.marks[@2] == nil);
  mb_spin_on_present(11, 1);
  CHECK(m1.clip.superlayer == nil && set.marks[@1] == nil);
  CHECK(set.marks[@2] != nil && set.marks[@2].clip.superlayer == set.root);
  CHECK(set.deferredWants == nil);
  mb_spin_frame_end(f3);
  mb_spin_drop(11);

  // (a) Deleting the last spinner fails present -> next frame skips begin/end entirely,
  //     yet mb_spin_on_present(12, 1) still removes A cleanly.
  {
    MBSpinSet *s = mb_spin_set(12, host);
    MBSpinFrame fa = mb_spin_frame_begin(12);
    mb_spin_begin(s);
    CHECK(mb_spin_put(s, 1, 9101, g1, 1, inst, 1, NULL, 0) == 1);
    mb_spin_end(s);
    mb_spin_on_present(12, 1);
    mb_spin_frame_end(fa);
    MBSpinMark *a = s.marks[@1];
    CHECK(a && a.clip.superlayer == s.root);

    // Declare empty list and fail present.
    MBSpinFrame fb = mb_spin_frame_begin(12);
    mb_spin_begin(s);
    mb_spin_end(s);
    CHECK(mb_spin_tx_dirty(12) == YES);
    mb_spin_on_present(12, 0);
    CHECK(s.marks[@1] == a && a.clip.superlayer == s.root);
    CHECK(s.deferredWants != nil);
    mb_spin_frame_end(fb);
    CHECK(mb_spin_tx_dirty(12) == YES);

    // Retry frame does NOT call mb_spin_begin/end at all.
    MBSpinFrame fc = mb_spin_frame_begin(12);
    CHECK(mb_spin_tx_dirty(12) == YES);
    mb_spin_on_present(12, 1);
    CHECK(s.marks.count == 0 && s.root.sublayers.count == 0 && a.clip.superlayer == nil);
    CHECK(s.deferredWants == nil);
    mb_spin_frame_end(fc);
    CHECK(!mb_spin_tx_dirty(12));
    mb_spin_drop(12);
  }

  // (b) Existing A & B: image change, move/period change, and reorder fail present ->
  //     original image/position/order stay intact until retry succeeds.
  {
    float inst2[MB_INST];
    memcpy(inst2, inst, sizeof inst2);
    inst2[8] = 0.0f;
    inst2[10] = 1.0f;
    MBSpinSet *s = mb_spin_set(13, host);
    MBSpinFrame fa = mb_spin_frame_begin(13);
    mb_spin_begin(s);
    CHECK(mb_spin_put(s, 1, 9201, g1, 1, inst, 1, NULL, 0) == 1);
    CHECK(mb_spin_put(s, 2, 9202, g2, 1, inst, 1, NULL, 0) == 1);
    mb_spin_end(s);
    mb_spin_on_present(13, 1);
    mb_spin_frame_end(fa);
    MBSpinMark *a = s.marks[@1], *b = s.marks[@2];
    id origImg = a.turn.contents;
    int64_t origHash = a.drawn;
    double origPeriod = a.period;
    CGPoint origPos = a.clip.position;
    CHECK(([s.root.sublayers isEqualToArray:@[a.clip, b.clip]]));

    // Swap order (B before A), change A's hash/image and period, then fail present.
    double g1_period[12];
    memcpy(g1_period, g1, sizeof g1_period);
    g1_period[10] = 1200.0;
    MBSpinFrame fb = mb_spin_frame_begin(13);
    mb_spin_begin(s);
    CHECK(mb_spin_put(s, 2, 9202, g2, 1, inst, 1, NULL, 0) == 1);
    CHECK(mb_spin_put(s, 1, 9203, g1_period, 1, inst2, 1, NULL, 0) == 1);
    mb_spin_end(s);
    CHECK(mb_spin_tx_dirty(13) == YES);
    mb_spin_on_present(13, 0);
    CHECK(a.turn.contents == origImg && a.drawn == origHash && a.period == origPeriod);
    CHECK(CGPointEqualToPoint(a.clip.position, origPos));
    CHECK(([s.root.sublayers isEqualToArray:@[a.clip, b.clip]]));
    mb_spin_frame_end(fb);

    // Retry succeeds -> updates image, period, and order together.
    MBSpinFrame fc = mb_spin_frame_begin(13);
    mb_spin_begin(s);
    CHECK(mb_spin_put(s, 2, 9202, g2, 1, inst, 1, NULL, 0) == 1);
    CHECK(mb_spin_put(s, 1, 9203, g1_period, 1, inst2, 1, NULL, 0) == 1);
    mb_spin_end(s);
    mb_spin_on_present(13, 1);
    CHECK(a.drawn == 9203 && a.turn.contents != origImg && a.period == 1200.0);
    CHECK(([s.root.sublayers isEqualToArray:@[b.clip, a.clip]]));
    mb_spin_frame_end(fc);

    // Also verify geometry move fallback failing present leaves A intact at original position.
    double g1_moved[12];
    memcpy(g1_moved, g1_period, sizeof g1_moved);
    g1_moved[0] += 8.0;
    g1_moved[4] += 8.0;
    MBSpinFrame fd = mb_spin_frame_begin(13);
    mb_spin_begin(s);
    CHECK(mb_spin_put(s, 2, 9202, g2, 1, inst, 1, NULL, 0) == 1);
    CHECK(mb_spin_put(s, 1, 9203, g1_moved, 1, inst2, 1, NULL, 0) == 0);
    mb_spin_end(s);
    mb_spin_on_present(13, 0);
    CHECK(s.marks[@1] == a && a.clip.superlayer == s.root);
    CHECK(CGPointEqualToPoint(a.clip.position, origPos));
    mb_spin_frame_end(fd);

    MBSpinFrame fe = mb_spin_frame_begin(13);
    mb_spin_on_present(13, 1);
    CHECK(s.marks[@1] == nil && a.clip.superlayer == nil && s.marks[@2] == b);
    mb_spin_frame_end(fe);
    mb_spin_drop(13);
  }

  // (c) Nested same-wid frames: outer declares A, inner only runs begin/end (empty) with no present ->
  //     must not prematurely reveal A or clear outer staging; outer failing present keeps A absent
  //     and leaves root unattached (P3).
  {
    MBSpinFrame outer = mb_spin_frame_begin(14);
    MBSpinSet *s = mb_spin_set(14, host);
    mb_spin_begin(s);
    CHECK(mb_spin_put(s, 1, 9301, g1, 1, inst, 1, NULL, 0) == 1);
    mb_spin_end(s);
    CHECK(s.marks.count == 0 && s.root.superlayer == nil && mb_spin_tx_dirty(14) == YES);

    MBSpinFrame inner = mb_spin_frame_begin(14);
    mb_spin_begin(s);
    mb_spin_end(s);
    mb_spin_frame_end(inner);

    CHECK(s.marks.count == 0 && s.root.sublayers.count == 0 && s.root.superlayer == nil);
    CHECK(mb_spin_tx_dirty(14) == YES);
    mb_spin_on_present(14, 0);
    CHECK(s.marks.count == 0 && s.root.sublayers.count == 0 && s.root.superlayer == nil && s.deferredWants != nil);
    mb_spin_frame_end(outer);
    mb_spin_drop(14);
  }

  // (e) P1-1: Add A fails -> next frame declares empty list with NO present ->
  //     third frame with no declarations succeeds; A must NOT resurrect.
  {
    MBSpinFrame f_add = mb_spin_frame_begin(16);
    MBSpinSet *s = mb_spin_set(16, host);
    mb_spin_begin(s);
    CHECK(mb_spin_put(s, 1, 9501, g1, 1, inst, 1, NULL, 0) == 1);
    mb_spin_end(s);
    mb_spin_on_present(16, 0);
    CHECK(s.deferredWants != nil && s.marks.count == 0 && s.root.superlayer == nil);
    mb_spin_frame_end(f_add);

    MBSpinFrame f_empty = mb_spin_frame_begin(16);
    mb_spin_begin(s);
    mb_spin_end(s);
    mb_spin_frame_end(f_empty);
    CHECK(s.deferredWants == nil && s.marks.count == 0 && s.root.superlayer == nil);

    MBSpinFrame f_none = mb_spin_frame_begin(16);
    CHECK(mb_spin_tx_dirty(16) == NO);
    mb_spin_on_present(16, 1);
    CHECK(s.marks.count == 0 && s.root.sublayers.count == 0 && s.deferredWants == nil);
    mb_spin_frame_end(f_none);
    mb_spin_drop(16);
  }

  // (f) P1-2: A is shown -> outer declares A (clean) -> inner same-wid switches to B and succeeds ->
  //     outer resumes, mb_spin_tx_dirty diffs live [B] vs [A], opens tx, and switches atomically back to A.
  {
    frames_over();
    MBSpinSet *s = mb_spin_set(17, hostLayer);
    MBSpinFrame f_init = mb_spin_frame_begin(17);
    mb_spin_begin(s);
    CHECK(mb_spin_put(s, 1, 9601, g1, 1, inst, 1, NULL, 0) == 1);
    mb_spin_end(s);
    mb_spin_on_present(17, 1);
    mb_spin_frame_end(f_init);
    CHECK(s.marks[@1] != nil && s.marks[@2] == nil);

    reset_counts();
    MBSpinFrame outer = mb_spin_frame_begin(17);
    mb_spin_begin(s);
    CHECK(mb_spin_put(s, 1, 9601, g1, 1, inst, 1, NULL, 0) == 1);
    mb_spin_end(s);
    CHECK(mb_spin_tx_dirty(17) == NO && transactions == 0);

    MBSpinFrame inner = mb_spin_frame_begin(17);
    mb_spin_begin(s);
    CHECK(mb_spin_put(s, 2, 9602, g2, 1, inst, 1, NULL, 0) == 1);
    mb_spin_end(s);
    CHECK(mb_spin_tx_dirty(17) == YES);
    mb_spin_on_present(17, 1);
    mb_spin_frame_end(inner);
    CHECK(s.marks[@1] == nil && s.marks[@2] != nil);

    reset_counts();
    int syncBefore = hostLayer.synchronizedDraws;
    BOOL txDirty = mb_spin_tx_dirty(17);
    CHECK(txDirty == YES && transactions == 1 && commits == 0);
    float f_a[MB_INST];
    memcpy(f_a, inst, sizeof f_a);
    f_a[1] = 3.0f;
    int ok = mb_render_present_frame(f_a, 1, 0, 0, 0, 0, txDirty);
    CHECK(ok == 1 && hostLayer.synchronizedDraws == syncBefore + 1);
    mb_spin_on_present(17, ok);
    mb_spin_frame_end(outer);
    CHECK(s.marks[@1] != nil && s.marks[@2] == nil && s.deferredWants == nil);
    [CATransaction flush];
    mb_spin_drop(17);
  }

  // (g) P2-1: Three consecutive identical skipped frames (presented == 0 with zero layer diff)
  //     must never set deferredWants or trigger sync tx on frames 2 and 3.
  {
    MBSpinSet *s = mb_spin_set(18, host);
    MBSpinFrame f_init = mb_spin_frame_begin(18);
    mb_spin_begin(s);
    CHECK(mb_spin_put(s, 1, 9701, g1, 1, inst, 1, NULL, 0) == 1);
    mb_spin_end(s);
    mb_spin_on_present(18, 1);
    mb_spin_frame_end(f_init);

    for (int i = 0; i < 3; i++) {
      reset_counts();
      MBSpinFrame fs = mb_spin_frame_begin(18);
      mb_spin_begin(s);
      CHECK(mb_spin_put(s, 1, 9701, g1, 1, inst, 1, NULL, 0) == 1);
      mb_spin_end(s);
      CHECK(mb_spin_tx_dirty(18) == NO && transactions == 0);
      mb_spin_on_present(18, 0);
      CHECK(s.deferredWants == nil);
      mb_spin_frame_end(fs);
    }
    mb_spin_drop(18);
  }

  // (h) P3: Reparenting an existing root layer on a failing frame keeps original superlayer.
  {
    CALayer *host2 = [CALayer layer];
    host2.bounds = CGRectMake(0, 0, 100, 100);
    MBSpinSet *s = mb_spin_set(19, host);
    MBSpinFrame f_init = mb_spin_frame_begin(19);
    mb_spin_begin(s);
    CHECK(mb_spin_put(s, 1, 9801, g1, 1, inst, 1, NULL, 0) == 1);
    mb_spin_end(s);
    mb_spin_on_present(19, 1);
    mb_spin_frame_end(f_init);
    CHECK(s.root.superlayer == host);

    MBSpinFrame f_reparent = mb_spin_frame_begin(19);
    mb_spin_set(19, host2);
    CHECK(s.root.superlayer == host && host2.sublayers.count == 0);
    mb_spin_begin(s);
    CHECK(mb_spin_put(s, 1, 9801, g1, 1, inst, 1, NULL, 0) == 1);
    mb_spin_end(s);
    CHECK(mb_spin_tx_dirty(19) == YES);
    mb_spin_on_present(19, 0);
    CHECK(s.root.superlayer == host && host2.sublayers.count == 0 && s.deferredWants != nil);
    mb_spin_frame_end(f_reparent);

    MBSpinFrame f_retry = mb_spin_frame_begin(19);
    mb_spin_on_present(19, 1);
    CHECK(s.root.superlayer == host2 && host2.sublayers.count == 1 && host.sublayers.count == 0);
    mb_spin_frame_end(f_retry);
    mb_spin_drop(19);
  }

  // (d) Single-frame pixel drain timeout budget (P1-5): once the first uncached spinner hits a busy
  //     present_q drain timeout (-1), subsequent uncached misses in the same frame skip in < 5 ms.
  {
    int sv_wait = tx_drawable_wait_ms;
    tx_drawable_wait_ms = 20;
    present_drain();
    dispatch_semaphore_t entered = dispatch_semaphore_create(0);
    dispatch_semaphore_t release = dispatch_semaphore_create(0);
    present_q_run_async(^{
      dispatch_semaphore_signal(entered);
      (void)dispatch_semaphore_wait(release, dispatch_time(DISPATCH_TIME_NOW, 5000 * NSEC_PER_MSEC));
    });
    dispatch_semaphore_wait(entered, dispatch_time(DISPATCH_TIME_NOW, 5000 * NSEC_PER_MSEC));
    MBSpinSet *s = mb_spin_set(15, host);
    MBSpinFrame fb = mb_spin_frame_begin(15);
    mb_spin_begin(s);
    CHECK(mb_spin_put(s, 1, 9401, g1, 1, inst, 1, NULL, 0) == 0);
    CHECK(mb_spin_frame.pixelsTimedOut == YES);
    double t0 = CACurrentMediaTime();
    CHECK(mb_spin_put(s, 2, 9402, g2, 1, inst, 1, NULL, 0) == 0);
    double dt_ms = (CACurrentMediaTime() - t0) * 1000.0;
    CHECK(dt_ms < 5.0);
    mb_spin_end(s);
    mb_spin_frame_end(fb);
    dispatch_semaphore_signal(release);
    present_drain();
    tx_drawable_wait_ms = sv_wait;
    mb_spin_drop(15);
  }
}

int main(void) {
  @autoreleasepool {
    id<MTLDevice> d = MTLCreateSystemDefaultDevice();
    if (!d) {
      printf("apple_spin_test: skipped (no Metal device)\n");
      return 0;
    }
    SpinMetalLayer *layer = [SpinMetalLayer layer];
    mb_render_init(layer);
    layer.allowsNextDrawableTimeout = NO;
    // Keep drawable acquisition and in-flight frame waits deterministic without an attached window
    // under heavily loaded virtualized CI runners (production defaults remain 500ms / 150ms / 50ms / 1500ms).
    inflight_wait_frame_ms = 10000;
    inflight_wait_tx_ms = 10000;
    tx_drawable_wait_ms = 10000;
    inflight_wait_drain_ms = 10000;
    inflight_wait_atlas_ms = 10000;
    mb_render_set_size(100, 100, 2);

    // The renderer draws the picture: the marker red, premultiplied, all else clear.
    float inst[MB_INST];
    marker(inst);
    fake_spin_now = 10.0;
    mb_spin_now_fn = test_spin_now;
    atomic_store_explicit(&mb_test_tx_present, spin_tx_present_hook, memory_order_release);
    handoff(layer, inst);
    sync_no_drawable_retry(layer, inst);
    frames_after_a_move(layer, inst);
    frames_while_held(layer, inst);
    held_retry_preserves_follow(layer, inst);
    layer_order(inst);
    scroll_fallback(layer, inst);
    present_failure_staging(layer, inst);
    atomic_store_explicit(&mb_test_tx_present, NULL, memory_order_release);
    uint8_t bgra[40 * 40 * 4];
    memset(bgra, 0x55, sizeof bgra);
    CHECK(mb_render_spin_pixels(inst, 1, 40, 40, 2.0, bgra) == 1);
    const uint8_t *mid = bgra + (4 * 40 + 20) * 4;
    CHECK(mid[2] == 255 && mid[1] == 0 && mid[0] == 0 && mid[3] == 255);
    const uint8_t *corner = bgra + (30 * 40 + 5) * 4;
    CHECK(corner[0] == 0 && corner[1] == 0 && corner[2] == 0 && corner[3] == 0);
    CHECK(mb_render_spin_pixels(inst, 0, 40, 40, 2.0, bgra) == 0);
    CHECK(mb_render_spin_pixels(inst, 1, 4096, 40, 2.0, bgra) == 0);

    // A window drawn at 1/8 (a pixel 8pt wide): a hollow edge 1pt wide at 8.75 and a rounded rect cut out at 0..9.75
    // both reach the pixel at (8..16, 56..64), more than 2pt from them (cycle_spin.pion's spin_aa: half a pixel).
    {
      float r[MB_INST] = {0};
      r[0] = 8.75f, r[2] = 128, r[3] = 128;
      r[6] = 1, r[12] = 1, r[15] = 1, r[18] = r[19] = 512;
      uint8_t out[32 * 32 * 4] = {0};
      CHECK(mb_render_spin_pixels(r, 1, 32, 32, 0.125, out) == 1);
      CHECK(out[(7 * 32 + 1) * 4 + 3] > 0);
      r[0] = 0, r[6] = 0, r[8] = r[11] = 1;
      r[40] = 0, r[41] = 0, r[42] = 9.75f, r[43] = 128, r[44] = -1;
      CHECK(mb_render_spin_pixels(r, 1, 32, 32, 0.125, out) == 1);
      // (the box's fill, 255 where nothing is cut out: less there)
      uint8_t full = out[(7 * 32 + 10) * 4 + 3];
      CHECK(full == 255 && out[(7 * 32 + 1) * 4 + 3] < full);
    }

    // A bar 80 by 10 in a card cut round, a quarter turn on about (150, 100), and a rounded rect cut out at (135..165)
    // below it: at 2x where it turns into it, and at 1/8 within half a pixel of it (143.5 down), cut out there.
    for (int low = 0; low < 2; low++) {
      float row[MB_INST] = {0};
      row[0] = 110, row[1] = 95, row[2] = 80, row[3] = 10;
      row[8] = row[11] = 1, row[18] = 300, row[19] = 200;
      row[24] = row[25] = row[26] = row[27] = 12;
      row[62] = 300, row[63] = 200;
      row[32] = (float)M_PI_2, row[33] = 150, row[34] = 100, row[35] = 1;
      row[40] = 135, row[41] = low ? 143.5f : 113, row[42] = 165, row[43] = row[41] + 30;
      int side = low ? 40 : 600;
      double scale = low ? 0.125 : 2;
      int at = low ? 17 * side + 18 : 240 * side + 300;
      uint8_t *out = calloc((size_t)side * side, 4);
      CHECK(mb_render_spin_pixels(row, 1, side, side, scale, out) == 1);
      int plain = out[at * 4 + 3];
      row[44] = row[45] = row[46] = row[47] = -2;
      CHECK(mb_render_spin_pixels(row, 1, side, side, scale, out) == 1);
      CHECK(plain > out[at * 4 + 3]);
      free(out);
    }

    // Twenty alike: one picture drawn, nineteen found; each its layer, turning forever, a period a turn.
    CALayer *view = [CALayer layer];
    view.frame = CGRectMake(0, 0, 400, 300);
    view.geometryFlipped = YES;
    MBSpinSet *set = mb_spin_set(1, view);
    mb_spin_begin(set);
    int drawn0 = mb_spin_drawn, found0 = mb_spin_found;
    for (int k = 0; k < 20; k++) {
      const double geo[12] = {10, 10 + 30 * k, 20, 20, 20, 20 + 30 * k, 0, 0, 400, 300, 800, 2};
      CHECK(mb_spin_put(set, k, 0x7777, geo, k % 2 == 0, inst, 1, NULL, 0) == 1);
    }
    CHECK(mb_spin_drawn == drawn0 + 1 && mb_spin_found == found0 + 19);
    CHECK(mb_spin_count(1) == 20 && mb_spin_npics >= 1);
    CHECK(CGImageGetWidth((__bridge CGImageRef)set.marks[@0].turn.contents) == 40);
    CHECK(set.marks[@0].turn.contents == set.marks[@19].turn.contents);
    CHECK(set.root.superlayer == view && set.root.zPosition > 0);
    CABasicAnimation *a0 = (CABasicAnimation *)[set.marks[@0].turn animationForKey:MB_SPIN_ANIM_KEY];
    CABasicAnimation *a1 = (CABasicAnimation *)[set.marks[@1].turn animationForKey:MB_SPIN_ANIM_KEY];
    CHECK([a0.keyPath isEqualToString:@"transform.rotation.z"]);
    CHECK([a0.fromValue doubleValue] == 0.0 && fabs([a0.toValue doubleValue] - 2.0 * M_PI) < 1e-12);
    CHECK(fabs([a1.toValue doubleValue] + 2.0 * M_PI) < 1e-12);
    CHECK(fabs(a0.duration - 0.8) < 1e-12 && a0.repeatCount == HUGE_VALF && !a0.removedOnCompletion);
    // (the host clock's phase: begun at a whole period of media time, at most one period ago)
    double now = CACurrentMediaTime();
    CHECK(a0.beginTime <= now && now - a0.beginTime < 0.8 + 1e-6);
    CHECK(fabs(fmod(a0.beginTime, 0.8)) < 1e-6 || fabs(fmod(a0.beginTime, 0.8) - 0.8) < 1e-6);
    CHECK(set.marks[@0].turn.contentsScale == 2.0);
    CHECK(fabs(set.marks[@0].turn.anchorPoint.x - 0.5) < 1e-12 && fabs(set.marks[@0].turn.anchorPoint.y - 0.5) < 1e-12);
    mb_spin_end(set);
    CHECK(mb_spin_count(1) == 20);

    // Scrolled: moved spinners fall back to Metal (layers detached) and omitted ones are cleaned up.
    mb_spin_begin(set);
    for (int k = 0; k < 10; k++) {
      const double geo[12] = {10, 10 + 30 * k - 25, 20, 20, 20, 20 + 30 * k - 25, 0, 0, 400, 300, 800, 2};
      CHECK(mb_spin_put(set, k, 0x7777, geo, k % 2 == 0, inst, 1, NULL, 0) == 0);
    }
    CALayer *gone = set.marks[@15].clip;
    mb_spin_end(set);
    CHECK(mb_spin_count(1) == 0 && set.geos.count == 10 && gone.superlayer == nil);
    // Settled at the new position, then period said anew: its animation anew.
    fake_spin_now += MB_SPIN_SETTLE_SEC;
    mb_spin_begin(set);
    const double settled0[12] = {10, -15, 20, 20, 20, -5, 0, 0, 400, 300, 800, 2};
    CHECK(mb_spin_put(set, 0, 0x7777, settled0, 1, inst, 1, NULL, 0) == 1);
    CABasicAnimation *a0_settled = (CABasicAnimation *)[set.marks[@0].turn animationForKey:MB_SPIN_ANIM_KEY];
    const double slow[12] = {10, -15, 20, 20, 20, -5, 0, 0, 400, 300, 1200, 2};
    CHECK(mb_spin_put(set, 0, 0x7777, slow, 1, inst, 1, NULL, 0) == 1);
    CABasicAnimation *a2 = (CABasicAnimation *)[set.marks[@0].turn animationForKey:MB_SPIN_ANIM_KEY];
    CHECK(a2 != a0_settled && fabs(a2.duration - 1.2) < 1e-12);
    // Nothing it can show: refused, not kept.
    const double bad[12] = {10, 10, 20, 20, 20, 20, 0, 0, 0, 0, 800, 2};
    CHECK(mb_spin_put(set, 30, 0x7777, bad, 1, inst, 1, NULL, 0) == 0);
    CHECK(set.marks[@30] == nil && set.geos[@30] == nil);
    // A picture it cannot draw (too large): refused, the app draws it.
    const double huge[12] = {0, 0, 900, 900, 450, 450, 0, 0, 400, 300, 800, 2};
    CHECK(mb_spin_put(set, 31, 0x9999, huge, 1, inst, 1, NULL, 0) == 0);
    CHECK(set.marks[@31] == nil);
    mb_spin_end(set);
    CHECK(mb_spin_count(1) == 1 && set.geos.count == 2 && set.geos[@31] != nil);
    // A frame saying none: all let go of; the window dropped: its layer gone.
    mb_spin_begin(set);
    mb_spin_end(set);
    CHECK(mb_spin_count(1) == 0 && set.geos.count == 0 && set.root.sublayers.count == 0);
    mb_spin_drop(1);
    CHECK(view.sublayers.count == 0 && mb_spin_sets[@1] == nil);
    mb_spin_pics_trim();
    CHECK(mb_spin_npics == 0);

    // A glyph's cell put again (the same instance, size and scale): the mark showing it and a new one alike drawn
    // anew from the atlas as it is now; a mark of its own (no glyph) not drawn again for it.
    {
      float g[MB_INST] = {0};
      g[2] = g[3] = g[14] = g[15] = 16;
      g[5] = 1;
      g[8] = g[9] = g[10] = g[11] = 1;
      g[18] = g[19] = 100;
      uint8_t cell[256];
      memset(cell, 255, sizeof cell);
      CHECK(mb_atlas_upload(0, 0, 0, 16, 16, cell));
      const double gb[12] = {0, 0, 16, 16, 8, 8, 0, 0, 100, 100, 800, 1};
      const double vb[12] = {0, 0, 20, 20, 10, 10, 0, 0, 100, 100, 800, 1};
      CALayer *host = [CALayer layer];
      host.frame = CGRectMake(0, 0, 100, 100);
      MBSpinSet *gs = mb_spin_set(6, host);
      CGColorSpaceRef srgb = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
      CGColorSpaceRef p3 = CGColorSpaceCreateWithName(kCGColorSpaceDisplayP3);
      CHECK(mb_spin_put(gs, 1, 123, gb, 1, g, 1, srgb, 0) == 1);
      CHECK(mid_alpha(gs, 1, 16) == 255);
      CHECK(mb_spin_put(gs, 3, 456, vb, 1, inst, 1, srgb, 0) == 1);
      id vector_pic = gs.marks[@3].turn.contents;
      memset(cell, 0, sizeof cell);
      CHECK(mb_atlas_upload(0, 0, 0, 16, 16, cell));
      int drawn = mb_spin_drawn;
      CHECK(mb_spin_put(gs, 1, 123, gb, 1, g, 1, srgb, 0) == 1);
      CHECK(mid_alpha(gs, 1, 16) == 0);
      CHECK(mb_spin_put(gs, 2, 123, gb, 1, g, 1, srgb, 0) == 1);
      CHECK(mid_alpha(gs, 2, 16) == 0);
      CHECK(mb_spin_drawn == drawn + 1);
      CHECK(mb_spin_put(gs, 3, 456, vb, 1, inst, 1, srgb, 0) == 1);
      CHECK(gs.marks[@3].turn.contents == vector_pic && mb_spin_drawn == drawn + 1);
      // Same gamut (0) on a screen of another colour space profile: the mark showing it tagged anew, pixels unchanged.
      CHECK(mb_spin_put(gs, 3, 456, vb, 1, inst, 1, p3, 0) == 1);
      CHECK(CFEqual(CGImageGetColorSpace((__bridge CGImageRef)gs.marks[@3].turn.contents), p3));
      CHECK(mb_spin_drawn == drawn + 1);
      CHECK(mb_spin_put(gs, 3, 456, vb, 1, inst, 1, srgb, 0) == 1);
      CHECK(CFEqual(CGImageGetColorSpace((__bridge CGImageRef)gs.marks[@3].turn.contents), srgb));

      // Cross-gamut (sRGB gamut_p3=0 vs Display P3 gamut_p3=1) with identical hash MUST NOT reuse or retag pixels:
      // an untagged sRGB red picture (kind 4) renders (255,0,0) in sRGB and ~(234,51,35) in Display P3.
      {
        const uint8_t red_srgb[4] = {255, 0, 0, 255};
        test_images[5] = picture(d, 8, red_srgb);
        float pmark[MB_INST];
        picture_mark(pmark, 5, 2, 2, 16, 16, 1, 1, 1, 0);
        const double pgeo[12] = {0, 0, 20, 20, 10, 10, 0, 0, 100, 100, 800, 2};
        int d0 = mb_spin_drawn;
        mb_render_set_offscreen_gamut(0);
        CHECK(mb_spin_put(gs, 4, 0x55AA, pgeo, 1, pmark, 1, srgb, 0) == 1);
        CHECK(mb_spin_drawn == d0 + 1);
        CGImageRef im_srgb = (__bridge CGImageRef)gs.marks[@4].turn.contents;
        CHECK(CFEqual(CGImageGetColorSpace(im_srgb), srgb));
        CFDataRef ds = CGDataProviderCopyData(CGImageGetDataProvider(im_srgb));
        const uint8_t *ps = CFDataGetBytePtr(ds) + (20 * 40 + 20) * 4;
        CHECK(ps[2] == 255 && ps[1] == 0 && ps[0] == 0);
        CFRelease(ds);

        mb_render_set_offscreen_gamut(1);
        CHECK(mb_spin_put(gs, 4, 0x55AA, pgeo, 1, pmark, 1, p3, 1) == 1);
        CHECK(mb_spin_drawn == d0 + 2);  // MUST re-render for P3, never retag sRGB pixels
        CGImageRef im_p3 = (__bridge CGImageRef)gs.marks[@4].turn.contents;
        CHECK(CFEqual(CGImageGetColorSpace(im_p3), p3));
        CFDataRef dp = CGDataProviderCopyData(CGImageGetDataProvider(im_p3));
        const uint8_t *pp = CFDataGetBytePtr(dp) + (20 * 40 + 20) * 4;
        CHECK(abs((int)pp[2] - 234) <= 2 && abs((int)pp[1] - 51) <= 2 && abs((int)pp[0] - 35) <= 2);
        CFRelease(dp);

        // Switching back to gamut_p3=0 hits the sRGB cache entry cleanly without contaminating either gamut.
        mb_render_set_offscreen_gamut(0);
        CHECK(mb_spin_put(gs, 4, 0x55AA, pgeo, 1, pmark, 1, srgb, 0) == 1);
        CHECK(mb_spin_drawn == d0 + 2);
        CGImageRef im_back = (__bridge CGImageRef)gs.marks[@4].turn.contents;
        CHECK(CFEqual(CGImageGetColorSpace(im_back), srgb));
        CFDataRef db = CGDataProviderCopyData(CGImageGetDataProvider(im_back));
        const uint8_t *pb2 = CFDataGetBytePtr(db) + (20 * 40 + 20) * 4;
        CHECK(pb2[2] == 255 && pb2[1] == 0 && pb2[0] == 0);
        CFRelease(db);

        mb_render_set_offscreen_gamut(-1);
        test_images[5] = nil;
      }

      CGColorSpaceRelease(srgb);
      CGColorSpaceRelease(p3);
      mb_spin_drop(6);
    }

    // As Core Animation draws them, under a flipped view's layer and an unflipped one.
    turns_on_screen(d, 1, inst, 0x5157);
    turns_on_screen(d, 0, inst, 0x5157);

    // A picture's mark (kind 4): drawn from its decoded texture, plain (its pixels times white) and as a template (the
    // tint where it is opaque); not decoded yet, a stream's or a layer's: none drawn, nothing kept, the app draws it.
    {
      const uint8_t green[4] = {0, 255, 0, 255};
      const uint8_t white[4] = {255, 255, 255, 255};
      float pm[MB_INST];
      // (a stream's or a layer's, and a picture not decoded: nothing written that can be shown)
      for (int k = 0; k < 4; k++) {
        const int tids[4] = {1, MB_STREAM_TEX + 1, MB_LAYER_TEX + 1, 0};
        picture_mark(pm, tids[k], 2, 2, 16, 16, 1, 1, 1, 0);
        CHECK(mb_render_spin_pixels(pm, 1, 40, 40, 2.0, bgra) == 0);
      }
      CALayer *host = [CALayer layer];
      host.frame = CGRectMake(0, 0, 100, 100);
      MBSpinSet *ps = mb_spin_set(9, host);
      CGColorSpaceRef srgb = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
      const double pb[12] = {0, 0, 20, 20, 10, 10, 0, 0, 100, 100, 800, 2};
      int drawn = mb_spin_drawn, kept = mb_spin_npics;
      picture_mark(pm, 1, 2, 2, 16, 16, 1, 1, 1, 0);
      mb_spin_begin(ps);
      CHECK(mb_spin_put(ps, 1, 0x4401, pb, 1, pm, 1, srgb, 0) == 0);
      CHECK(ps.marks[@1] == nil && mb_spin_drawn == drawn && mb_spin_npics == kept);
      // decoded since: drawn, opaque green where it is, clear past its edge
      test_images[1] = picture(d, 8, green);
      CHECK(mb_render_spin_pixels(pm, 1, 40, 40, 2.0, bgra) == 1);
      const uint8_t *pmid = bgra + (20 * 40 + 20) * 4;
      CHECK(pmid[0] == 0 && pmid[1] == 255 && pmid[2] == 0 && pmid[3] == 255);
      const uint8_t *pout = bgra + (1 * 40 + 1) * 4;
      CHECK(pout[3] == 0);
      CHECK(mb_spin_put(ps, 1, 0x4401, pb, 1, pm, 1, srgb, 0) == 1);
      CHECK(mb_spin_drawn == drawn + 1);
      {
        CGImageRef im = (__bridge CGImageRef)ps.marks[@1].turn.contents;
        CFDataRef data = CGDataProviderCopyData(CGImageGetDataProvider(im));
        const uint8_t *c = CFDataGetBytePtr(data) + (20 * 40 + 20) * 4;
        // (the layer's picture: the renderer's pixels as drawn)
        CHECK(c[0] == pmid[0] && c[1] == pmid[1] && c[2] == pmid[2] && c[3] == pmid[3]);
        CFRelease(data);
      }
      // a white picture as a template, tinted red: red where it is opaque
      test_images[2] = picture(d, 8, white);
      picture_mark(pm, 2, 2, 2, 16, 16, 1, 0, 0, 1);
      CHECK(mb_render_spin_pixels(pm, 1, 40, 40, 2.0, bgra) == 1);
      CHECK(pmid[0] == 0 && pmid[1] == 0 && pmid[2] == 255 && pmid[3] == 255);
      CHECK(mb_spin_put(ps, 2, 0x4402, pb, 1, pm, 1, srgb, 0) == 1);
      CHECK(mid_alpha(ps, 2, 40) == 255 && mb_spin_drawn == drawn + 2);
      // its texture let go of (the picture freed): the mark that would be drawn anew is not, nor kept
      test_images[2] = nil;
      CHECK(mb_render_spin_pixels(pm, 1, 40, 40, 2.0, bgra) == 0);
      // (neither the mark showing it, its key and hash as they were, nor another finding its picture kept)
      CHECK(mb_spin_put(ps, 2, 0x4402, pb, 1, pm, 1, srgb, 0) == 0);
      CHECK(ps.marks[@2] == nil && ps.order.count == 1 && ps.order.firstObject == ps.marks[@1].clip);
      CHECK(mb_spin_put(ps, 3, 0x4402, pb, 1, pm, 1, srgb, 0) == 0);
      CHECK(ps.marks[@3] == nil && mb_spin_drawn == drawn + 2);
      picture_mark(pm, 2, 2, 2, 16, 16, 0, 0, 1, 1);
      CHECK(mb_spin_put(ps, 2, 0x4403, pb, 1, pm, 1, srgb, 0) == 0);
      CHECK(ps.marks[@2] == nil && mb_spin_drawn == drawn + 2);
      mb_spin_end(ps);
      CGColorSpaceRelease(srgb);
      mb_spin_drop(9);
      // As Core Animation turns it: a red picture at the top middle, as the marker.
      const uint8_t red[4] = {255, 0, 0, 255};
      test_images[3] = picture(d, 4, red);
      picture_mark(pm, 3, 8, 0, 4, 4, 1, 1, 1, 0);
      turns_on_screen(d, 1, pm, 0x4404);
      turns_on_screen(d, 0, pm, 0x4404);
    }

    // A mark in a card cut round, or by a rounded rect cut out of what holds it, handed over (cycle_spin.pion): its
    // picture's instances moved to the picture's top left. The card's rounded shapes said in the window's points would
    // cut it there, to nothing (its picture drawn as the window's top left, far from the card); said none, as the app
    // hands it, it is drawn as a mark cut by none, to the byte, its own and a picture's (kind 4) alike.
    {
      const uint8_t red[4] = {255, 0, 0, 255};
      test_images[4] = picture(d, 4, red);
      for (int k = 0; k < 2; k++) {
        float plain[MB_INST], cut[MB_INST];
        if (k == 0) {
          marker(plain);
        } else {
          picture_mark(plain, 4, 8, 0, 4, 4, 1, 1, 1, 0);
        }
        uint8_t want[40 * 40 * 4], got[40 * 40 * 4];
        CHECK(mb_render_spin_pixels(plain, 1, 40, 40, 2.0, want) == 1);
        int seen = 0;
        for (int i = 0; i < 40 * 40; i++) seen += want[i * 4 + 3] != 0;
        CHECK(seen > 0);
        for (int c = 0; c < 3; c++) {
          memcpy(cut, plain, sizeof cut);
          if (c == 0 || c == 2) {
            // the card's: rect (300, 200, 600, 400) in the window, its corners 12, smooth
            cut[60] = 300, cut[61] = 200, cut[62] = 600, cut[63] = 400;
            for (int j = 0; j < 4; j++) cut[24 + j] = 12, cut[28 + j] = 1;
          }
          if (c == 1 || c == 2) {
            // a rounded rect (0, 0, 30, 30) cut out of what holds it, in the window's points: over the picture's place
            cut[40] = 0, cut[41] = 0, cut[42] = 30, cut[43] = 30;
            for (int j = 0; j < 4; j++) cut[44 + j] = -8, cut[48 + j] = 1;
          }
          memset(got, 0x55, sizeof got);
          CHECK(mb_render_spin_pixels(cut, 1, 40, 40, 2.0, got) == 1);
          int left = 0;
          for (int i = 0; i < 40 * 40; i++) left += got[i * 4 + 3] != 0;
          CHECK(left < seen);
          // (as the app hands it: its rounded shapes none)
          memset(cut + 24, 0, 8 * sizeof(float));
          memset(cut + 40, 0, 12 * sizeof(float));
          memset(cut + 60, 0, 4 * sizeof(float));
          memset(got, 0x55, sizeof got);
          CHECK(mb_render_spin_pixels(cut, 1, 40, 40, 2.0, got) == 1);
          CHECK(memcmp(got, want, sizeof got) == 0);
        }
      }
    }
    mb_spin_now_fn = NULL;
  }
  if (failed) {
    fprintf(stderr, "apple_spin_test: %d failed\n", failed);
    return 1;
  }
  printf("apple_spin_test: ok\n");
  return 0;
}
