// Spinners turned by the compositor (apple_spin.h, apple_render.m's mb_render_spin_pixels):
//   cc -Wall -Werror -O2 -fobjc-arc -Ipackages/host/compat -Ipackages/host/native packages/host/tests/apple_spin_test.m \
//     -framework Foundation -framework QuartzCore -framework Metal -framework CoreGraphics -framework ImageIO -lz \
//     -o target/apple_spin_test && target/apple_spin_test
// A picture drawn by the renderer once (its texture let go of), kept by what it draws (twenty alike, one drawn); a
// CALayer turned by a CABasicAnimation on transform.rotation.z, a whole turn a period, forever, at the host clock's
// phase; moved without its animation begun again; let go of where a frame does not say it, or the window drops it.
// Drawn by Core Animation's own renderer (CARenderer) at chosen moments: upright, where the app put it, turned
// clockwise on the screen by a positive turn, under a flipped view's layer (as AppKit makes a flipped view's) and an
// unflipped one alike.
#include <stdio.h>
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
#define MB_RENDER_TEST_HOOKS 1
#import "apple_render.m"
#pragma clang diagnostic pop
#import "apple_spin.h"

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

static void turns_on_screen(id<MTLDevice> d, int flipped) {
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
  float inst[MB_INST];
  marker(inst);
  // its picture at (30, 20), 20 by 20, its pivot (40, 30), a period of 800 ms, clockwise
  const double geo[12] = {30, 20, 20, 20, 40, 30, 0, 0, 100, 100, 800, 2};
  CHECK(mb_spin_put(set, 1, 0x5157, geo, 1, inst, 1, NULL) == 1);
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
  CHECK(mb_spin_put(set, 1, 0x5157, geo2, 0, inst, 1, NULL) == 1);
  a = (CABasicAnimation *)[set.marks[@1].turn animationForKey:MB_SPIN_ANIM_KEY];
  ca_draw(d, top, a.beginTime + 0.2, px);
  CHECK(red_at(px, 32, 30));
  // cut to its clip (none of it shown past y 24)
  const double cut[12] = {30, 20, 20, 20, 40, 30, 0, 0, 100, 24, 800, 2};
  CHECK(mb_spin_put(set, 1, 0x5157, cut, 0, inst, 1, NULL) == 1);
  a = (CABasicAnimation *)[set.marks[@1].turn animationForKey:MB_SPIN_ANIM_KEY];
  ca_draw(d, top, a.beginTime + 0.0001, px);
  CHECK(red_at(px, 40, 22));
  ca_draw(d, top, a.beginTime + 0.4, px);
  CHECK(!red_at(px, 40, 38));
  mb_spin_drop(wid);
  CHECK(view.sublayers.count == 0);
}

int main(void) {
  @autoreleasepool {
    id<MTLDevice> d = MTLCreateSystemDefaultDevice();
    if (!d) {
      printf("apple_spin_test: skipped (no Metal device)\n");
      return 0;
    }
    CAMetalLayer *layer = [CAMetalLayer layer];
    mb_render_init(layer);
    layer.allowsNextDrawableTimeout = NO;
    mb_render_set_size(100, 100, 2);

    // The renderer draws the picture: the marker red, premultiplied, all else clear.
    float inst[MB_INST];
    marker(inst);
    uint8_t bgra[40 * 40 * 4];
    memset(bgra, 0x55, sizeof bgra);
    CHECK(mb_render_spin_pixels(inst, 1, 40, 40, 2.0, bgra) == 1);
    const uint8_t *mid = bgra + (4 * 40 + 20) * 4;
    CHECK(mid[2] == 255 && mid[1] == 0 && mid[0] == 0 && mid[3] == 255);
    const uint8_t *corner = bgra + (30 * 40 + 5) * 4;
    CHECK(corner[0] == 0 && corner[1] == 0 && corner[2] == 0 && corner[3] == 0);
    CHECK(mb_render_spin_pixels(inst, 0, 40, 40, 2.0, bgra) == 0);
    CHECK(mb_render_spin_pixels(inst, 1, 4096, 40, 2.0, bgra) == 0);

    // Twenty alike: one picture drawn, nineteen found; each its layer, turning forever, a period a turn.
    CALayer *view = [CALayer layer];
    view.frame = CGRectMake(0, 0, 400, 300);
    view.geometryFlipped = YES;
    MBSpinSet *set = mb_spin_set(1, view);
    mb_spin_begin(set);
    int drawn0 = mb_spin_drawn, found0 = mb_spin_found;
    for (int k = 0; k < 20; k++) {
      const double geo[12] = {10, 10 + 30 * k, 20, 20, 20, 20 + 30 * k, 0, 0, 400, 300, 800, 2};
      CHECK(mb_spin_put(set, k, 0x7777, geo, k % 2 == 0, inst, 1, NULL) == 1);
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

    // Scrolled: the same layers moved, their animations as they were; those not said let go of.
    mb_spin_begin(set);
    for (int k = 0; k < 10; k++) {
      const double geo[12] = {10, 10 + 30 * k - 25, 20, 20, 20, 20 + 30 * k - 25, 0, 0, 400, 300, 800, 2};
      CHECK(mb_spin_put(set, k, 0x7777, geo, k % 2 == 0, inst, 1, NULL) == 1);
    }
    CHECK([set.marks[@0].turn animationForKey:MB_SPIN_ANIM_KEY] == a0);
    CHECK(set.marks[@0].turn.position.y == -5.0);
    CALayer *gone = set.marks[@15].clip;
    mb_spin_end(set);
    CHECK(mb_spin_count(1) == 10 && gone.superlayer == nil);
    // A period said anew: its animation anew.
    mb_spin_begin(set);
    const double slow[12] = {10, 10, 20, 20, 20, 20, 0, 0, 400, 300, 1200, 2};
    CHECK(mb_spin_put(set, 0, 0x7777, slow, 1, inst, 1, NULL) == 1);
    CABasicAnimation *a2 = (CABasicAnimation *)[set.marks[@0].turn animationForKey:MB_SPIN_ANIM_KEY];
    CHECK(a2 != a0 && fabs(a2.duration - 1.2) < 1e-12);
    // Nothing it can show: refused, not kept.
    const double bad[12] = {10, 10, 20, 20, 20, 20, 0, 0, 0, 0, 800, 2};
    CHECK(mb_spin_put(set, 30, 0x7777, bad, 1, inst, 1, NULL) == 0);
    CHECK(set.marks[@30] == nil);
    // A picture it cannot draw (too large): refused, the app draws it.
    const double huge[12] = {0, 0, 900, 900, 450, 450, 0, 0, 400, 300, 800, 2};
    CHECK(mb_spin_put(set, 31, 0x9999, huge, 1, inst, 1, NULL) == 0);
    CHECK(set.marks[@31] == nil);
    mb_spin_end(set);
    CHECK(mb_spin_count(1) == 1);
    // A frame saying none: all let go of; the window dropped: its layer gone.
    mb_spin_begin(set);
    mb_spin_end(set);
    CHECK(mb_spin_count(1) == 0 && set.root.sublayers.count == 0);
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
      CHECK(mb_spin_put(gs, 1, 123, gb, 1, g, 1, srgb) == 1);
      CHECK(mid_alpha(gs, 1, 16) == 255);
      CHECK(mb_spin_put(gs, 3, 456, vb, 1, inst, 1, srgb) == 1);
      id vector_pic = gs.marks[@3].turn.contents;
      memset(cell, 0, sizeof cell);
      CHECK(mb_atlas_upload(0, 0, 0, 16, 16, cell));
      int drawn = mb_spin_drawn;
      CHECK(mb_spin_put(gs, 1, 123, gb, 1, g, 1, srgb) == 1);
      CHECK(mid_alpha(gs, 1, 16) == 0);
      CHECK(mb_spin_put(gs, 2, 123, gb, 1, g, 1, srgb) == 1);
      CHECK(mid_alpha(gs, 2, 16) == 0);
      CHECK(mb_spin_drawn == drawn + 1);
      CHECK(mb_spin_put(gs, 3, 456, vb, 1, inst, 1, srgb) == 1);
      CHECK(gs.marks[@3].turn.contents == vector_pic && mb_spin_drawn == drawn + 1);
      // The window on a screen of another colour space: the mark showing it tagged anew, its pixels as they were.
      CHECK(mb_spin_put(gs, 3, 456, vb, 1, inst, 1, p3) == 1);
      CHECK(CFEqual(CGImageGetColorSpace((__bridge CGImageRef)gs.marks[@3].turn.contents), p3));
      CHECK(mb_spin_drawn == drawn + 1);
      CHECK(mb_spin_put(gs, 3, 456, vb, 1, inst, 1, srgb) == 1);
      CHECK(CFEqual(CGImageGetColorSpace((__bridge CGImageRef)gs.marks[@3].turn.contents), srgb));
      CGColorSpaceRelease(srgb);
      CGColorSpaceRelease(p3);
      mb_spin_drop(6);
    }

    // As Core Animation draws them, under a flipped view's layer and an unflipped one.
    turns_on_screen(d, 1);
    turns_on_screen(d, 0);
  }
  if (failed) {
    fprintf(stderr, "apple_spin_test: %d failed\n", failed);
    return 1;
  }
  printf("apple_spin_test: ok\n");
  return 0;
}
