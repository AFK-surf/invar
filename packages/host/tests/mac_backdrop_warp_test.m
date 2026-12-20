// Native macOS test for `packages/host/native/apple_backdrop_warp.h`.
// Exercises real AppKit + QuartzCore (`NSPanel`, `CATransformLayer`, `CABackdropLayer`, `CAMeshTransform`,
// `CAFilter`, `CAKeyframeAnimation`) and verifies exact vertex geometry via `-vertexAtIndex:` without
// requiring an unlocked screen or screen-recording permission.

#import <AppKit/AppKit.h>
#import <QuartzCore/QuartzCore.h>
#import <objc/message.h>
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

static NSWindow *g_test_main_win = nil;
static NSWindow *g_test_below_win = nil;

static NSWindow *mb_bw_host_window(int32_t wid) {
  if (wid == 0) return g_test_main_win;
  if (wid == 7) return g_test_below_win;
  return nil;
}

#define MB_BW_CLASS_PREFIX MBTest
#define MB_BACKDROP_WARP_TESTING 1

#include "../native/apple_backdrop_warp.h"

static void fill_identity(float *out, int cols, int rows) {
  int stride = cols + 1;
  for (int r = 0; r <= rows; r++) {
    float v = (float)r / (float)rows;
    for (int c = 0; c <= cols; c++) {
      int idx = (r * stride + c) * 2;
      out[idx] = (float)c / (float)cols;
      out[idx + 1] = v;
    }
  }
}

static void fill_wave(float *out, int cols, int rows, float amp) {
  int stride = cols + 1;
  for (int r = 0; r <= rows; r++) {
    float v = (float)r / (float)rows;
    for (int c = 0; c <= cols; c++) {
      float u = (float)c / (float)cols;
      int idx = (r * stride + c) * 2;
      out[idx] = u + amp * sinf(v * 6.2831853f);
      out[idx + 1] = v + amp * cosf(u * 6.2831853f);
    }
  }
}

static BOOL can_read_mesh_vertex(id mesh) {
  SEL sel = NSSelectorFromString(@"vertexAtIndex:");
  if (!mesh || ![mesh respondsToSelector:sel]) return NO;
  Method m = class_getInstanceMethod([mesh class], sel);
  const char *enc = m ? method_getTypeEncoding(m) : NULL;
  return enc && strstr(enc, "CAMeshVertex={CGPoint=dd}") != NULL;
}

static MBBWMeshVertex read_mesh_vertex(id mesh, NSUInteger idx) {
  SEL sel = NSSelectorFromString(@"vertexAtIndex:");
  return ((MBBWMeshVertex (*)(id, SEL, NSUInteger))objc_msgSend)(mesh, sel, idx);
}

int main(void) {
  @autoreleasepool {
    [NSApplication sharedApplication];
    [NSApp setActivationPolicy:NSApplicationActivationPolicyAccessory];

    g_test_main_win = [[NSWindow alloc] initWithContentRect:NSMakeRect(100, 100, 400, 300)
                                                  styleMask:NSWindowStyleMaskTitled
                                                    backing:NSBackingStoreBuffered
                                                      defer:NO];
    g_test_main_win.releasedWhenClosed = NO;

    g_test_below_win = [[NSWindow alloc] initWithContentRect:NSMakeRect(120, 120, 400, 300)
                                                   styleMask:NSWindowStyleMaskTitled
                                                     backing:NSBackingStoreBuffered
                                                       defer:NO];
    g_test_below_win.releasedWhenClosed = NO;
    g_test_below_win.level = NSFloatingWindowLevel;

    // 1. Supported capability check (includes method_getTypeEncoding check).
    assert(mb_backdrop_warp_supported() == 1);

    // 2. Invalid window ids rejected; never silently fall back.
    assert(mb_backdrop_warp_open_fullscreen(99, 4, 3, -1, 1.0) == 0);
    assert(mb_backdrop_warp_open_fullscreen(0, 4, 3, 99, 1.0) == 0);

    // 3. Background thread calls rejected safely without touching AppKit.
    __block int32_t bg_handle = -1;
    dispatch_semaphore_t bg_sem = dispatch_semaphore_create(0);
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
      bg_handle = mb_backdrop_warp_open_fullscreen(0, 4, 3, -1, 1.0);
      dispatch_semaphore_signal(bg_sem);
    });
    dispatch_semaphore_wait(bg_sem, DISPATCH_TIME_FOREVER);
    assert(bg_handle == 0);

    // 4. Open fullscreen overlay above all windows (default sample_scale=1.0) and inspect panel + layers.
    __weak NSPanel *weakPanel = nil;
    __weak CALayer *weakContainer = nil;
    __weak CALayer *weakBackdrop = nil;
    __weak CALayer *weakDim = nil;

    @autoreleasepool {
      int32_t h = mb_backdrop_warp_open_fullscreen(0, 4, 3, -1, 1.0);
      assert(h > 0);
      MBTestBackdropWarpSlot *slot = mb_backdrop_warp_slot_for_test(h);
      assert(slot != nil);
      assert(slot.panel != nil);
      assert([NSStringFromClass([slot.panel class]) isEqualToString:@"MBTestBackdropWarpPanel"]);
      assert(slot.panel.level == NSPopUpMenuWindowLevel);
      assert((slot.panel.collectionBehavior & NSWindowCollectionBehaviorStationary) != 0);
      assert((slot.panel.collectionBehavior & NSWindowCollectionBehaviorCanJoinAllSpaces) != 0);
      assert((slot.panel.collectionBehavior & NSWindowCollectionBehaviorTransient) == 0);
      assert(slot.panel.ignoresMouseEvents == YES);
      assert(slot.panel.canBecomeKeyWindow == NO);
      assert(slot.panel.canBecomeMainWindow == NO);
      assert(slot.panel.opaque == NO);
      assert(slot.panel.sharingType == NSWindowSharingReadOnly);
      {
        NSPanel *plainPanel = [[NSPanel alloc] initWithContentRect:NSMakeRect(0, 0, 10, 10)
                                                         styleMask:NSWindowStyleMaskBorderless | NSWindowStyleMaskNonactivatingPanel
                                                           backing:NSBackingStoreBuffered
                                                             defer:NO];
        assert(slot.panel.isAccessibilityElement == plainPanel.isAccessibilityElement);
        [plainPanel close];
      }
      assert(slot.hostView.isFlipped == NO);

      assert([slot.container isKindOfClass:[CATransformLayer class]]);
      assert([NSStringFromClass([slot.backdrop class]) isEqualToString:@"CABackdropLayer"]);
      assert(slot.dimLayer != nil);
      assert(fabsf(slot.container.opacity - 1.0f) < 1e-6f);

      NSString *gname = [slot.backdrop valueForKey:@"groupName"];
      assert(gname != nil && [gname containsString:@"MBTest"]);
      NSNumber *scNum = [slot.backdrop valueForKey:@"scale"];
      assert(scNum != nil && fabs(scNum.doubleValue - 1.0) < 1e-4);

      id mesh0 = [slot.backdrop valueForKey:@"meshTransform"];
      assert(mesh0 != nil);
      NSUInteger vc0 = ((NSUInteger (*)(id, SEL))objc_msgSend)(mesh0, NSSelectorFromString(@"vertexCount"));
      NSUInteger fc0 = ((NSUInteger (*)(id, SEL))objc_msgSend)(mesh0, NSSelectorFromString(@"faceCount"));
      assert(vc0 == 20); // (4+1)*(3+1)
      assert(fc0 == 12); // 4*3

      // 5. Verify exact vertex geometry contract via -vertexAtIndex: (mandatory when supported == 1,
      //    guards against row-order, v-flip, displacement sign, and out-of-bounds clamping regressions).
      assert(can_read_mesh_vertex(mesh0));
      {
        // Identity mesh: corners must be exact 0.0 / 1.0 (zero inset on in-bounds coordinates).
        MBBWMeshVertex bl = read_mesh_vertex(mesh0, 0);          // mr=0, c=0 (bottom-left)
        MBBWMeshVertex tr = read_mesh_vertex(mesh0, 3 * 5 + 4);  // mr=3, c=4 (top-right)
        assert(fabs(bl.to.x - 0.0) < 1e-6 && fabs(bl.to.y - 0.0) < 1e-6);
        assert(fabs(bl.from.x - 0.0) < 1e-6 && fabs(bl.from.y - 0.0) < 1e-6);
        assert(fabs(tr.to.x - 1.0) < 1e-6 && fabs(tr.to.y - 1.0) < 1e-6);
        assert(fabs(tr.from.x - 1.0) < 1e-6 && fabs(tr.from.y - 1.0) < 1e-6);

        // Asymmetric displacement + out-of-bounds clamping check:
        // Set API row 0 (top) col 0 to u=-0.2 (out-of-bounds left), v=0.25 (in-bounds, -> from.y = 0.75).
        // Set API row 3 (bottom) col 4 to u=1.3 (out-of-bounds right), v=1.2 (out-of-bounds bottom -> fv=-0.2 -> eps_y).
        // Set API row 1 col 2 (u=0.5, v=1/3) to u=0.6 (du=+0.1), v=0.45.
        float uvs_geo[40];
        fill_identity(uvs_geo, 4, 3);
        uvs_geo[0] = -0.2f; uvs_geo[1] = 0.25f;                 // API (r=0, c=0) -> mesh (mr=3, c=0) idx 15
        uvs_geo[(3 * 5 + 4) * 2] = 1.3f;
        uvs_geo[(3 * 5 + 4) * 2 + 1] = 1.2f;                    // API (r=3, c=4) -> mesh (mr=0, c=4) idx 4
        uvs_geo[(1 * 5 + 2) * 2] = 0.6f;
        uvs_geo[(1 * 5 + 2) * 2 + 1] = 0.45f;                   // API (r=1, c=2) -> mesh (mr=2, c=2) idx 12
        assert(mb_backdrop_warp_set_frame(h, 4, 3, uvs_geo, 0.0, 0.0, 1.0) == 1);

        id meshG = [slot.backdrop valueForKey:@"meshTransform"];
        CGSize sz = slot.backdrop.bounds.size;
        double eps_x = 0.5 / fmax(2.0, (double)sz.width * 1.0);
        double eps_y = 0.5 / fmax(2.0, (double)sz.height * 1.0);

        MBBWMeshVertex vTopLeft = read_mesh_vertex(meshG, 3 * 5 + 0); // API r=0, c=0
        assert(fabs(vTopLeft.to.x - 0.0) < 1e-6 && fabs(vTopLeft.to.y - 1.0) < 1e-6);
        assert(fabs(vTopLeft.from.x - eps_x) < 1e-6);
        assert(fabs(vTopLeft.from.y - 0.75) < 1e-5);

        MBBWMeshVertex vBotRight = read_mesh_vertex(meshG, 0 * 5 + 4); // API r=3, c=4
        assert(fabs(vBotRight.to.x - 1.0) < 1e-6 && fabs(vBotRight.to.y - 0.0) < 1e-6);
        assert(fabs(vBotRight.from.x - (1.0 - eps_x)) < 1e-6);
        assert(fabs(vBotRight.from.y - eps_y) < 1e-6);

        MBBWMeshVertex vMid = read_mesh_vertex(meshG, 2 * 5 + 2); // API r=1, c=2
        assert(fabs(vMid.to.x - 0.5) < 1e-6 && fabs(vMid.to.y - (2.0 / 3.0)) < 1e-5);
        assert(fabs(vMid.from.x - 0.6) < 1e-5);
        assert(fabs(vMid.from.y - 0.55) < 1e-5);
      }

      // 6. set_rect (top-left API converted to unflipped bottom-left Cocoa coords)
      double vh = (double)slot.hostView.bounds.size.height;
      mb_backdrop_warp_set_rect(h, 12.0, 24.0, 320.0, 180.0);
      assert(fabs(slot.container.frame.origin.x - 12.0) < 1e-4);
      assert(fabs(slot.container.frame.origin.y - (vh - 24.0 - 180.0)) < 1e-4);
      assert(fabs(slot.container.frame.size.width - 320.0) < 1e-4);
      assert(fabs(slot.container.frame.size.height - 180.0) < 1e-4);

      // 7. set_frame + near-zero opacity hide/show
      float uvs[40];
      fill_wave(uvs, 4, 3, 0.03f);
      assert(mb_backdrop_warp_set_frame(h, 4, 3, uvs, 14.5, 0.4, 0.8) == 1);
      NSNumber *blurVal = [slot.backdrop valueForKeyPath:@"filters.gaussianBlur.inputRadius"];
      assert(blurVal != nil && fabs(blurVal.doubleValue - 14.5) < 1e-4);
      assert(fabsf(slot.backdrop.opacity - 0.8f) < 1e-4f);
      assert(fabsf(slot.dimLayer.opacity - 0.32f) < 1e-4f);
      assert(slot.backdrop.hidden == NO && slot.dimLayer.hidden == NO);
      assert(fabsf(slot.container.opacity - 1.0f) < 1e-6f);

      assert(mb_backdrop_warp_set_frame(h, 4, 3, uvs, 0.0, 0.0, 0.0001) == 1);
      assert(slot.backdrop.hidden == YES && slot.dimLayer.hidden == YES);
      assert(mb_backdrop_warp_set_frame(h, 4, 3, uvs, 0.0, 0.0, 1.0) == 1);
      assert(slot.backdrop.hidden == NO && slot.dimLayer.hidden == YES);

      // Mismatched grid rejected
      assert(mb_backdrop_warp_set_frame(h, 2, 2, uvs, 1.0, 0.0, 1.0) == 0);

      // 8. play with 3 keyframes + stop
      float kf_uvs[3 * 40];
      fill_identity(kf_uvs + 0, 4, 3);
      fill_wave(kf_uvs + 40, 4, 3, 0.05f);
      fill_identity(kf_uvs + 80, 4, 3);
      double bdo[9] = {
        0.0, 0.0, 0.0,
        18.0, 0.45, 1.0,
        6.0, 0.2, 0.9,
      };
      assert(mb_backdrop_warp_play(h, 4, 3, 3, kf_uvs, bdo, 500.0) == 1);

      CAAnimation *aMesh = [slot.backdrop animationForKey:@"mb.warp.mesh"];
      CAAnimation *aBlur = [slot.backdrop animationForKey:@"mb.warp.blur"];
      CAAnimation *aOp = [slot.backdrop animationForKey:@"mb.warp.opacity"];
      CAAnimation *aDim = [slot.dimLayer animationForKey:@"mb.warp.dim"];
      assert([aMesh isKindOfClass:[CAKeyframeAnimation class]]);
      assert([aBlur isKindOfClass:[CAKeyframeAnimation class]]);
      assert([aOp isKindOfClass:[CAKeyframeAnimation class]]);
      assert([aDim isKindOfClass:[CAKeyframeAnimation class]]);
      assert(((CAKeyframeAnimation *)aMesh).values.count == 3);
      assert(((CAKeyframeAnimation *)aBlur).values.count == 3);
      assert(((CAKeyframeAnimation *)aOp).values.count == 3);
      assert(((CAKeyframeAnimation *)aDim).values.count == 3);
      assert(fabs(aMesh.duration - 0.5) < 1e-4);
      assert([aMesh.fillMode isEqualToString:kCAFillModeBoth]);
      assert([aBlur.fillMode isEqualToString:kCAFillModeBoth]);
      assert([aOp.fillMode isEqualToString:kCAFillModeBoth]);
      assert([aDim.fillMode isEqualToString:kCAFillModeBoth]);
      assert(aMesh.beginTime > 0.0);
      assert(fabs(aMesh.beginTime - aBlur.beginTime) < 1e-6);
      assert(fabs(aMesh.beginTime - aOp.beginTime) < 1e-6);
      assert(fabs(aMesh.beginTime - aDim.beginTime) < 1e-3);

      // Re-entering play mid-flight atomically replaces animations with aligned beginTime and kCAFillModeBoth
      // without exposing an un-animated gap or flashing the final model frame.
      uint64_t genBeforeReentry = slot->hideGen;
      CFTimeInterval beginBeforeReentry = aMesh.beginTime;
      CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.02, false);
      assert(mb_backdrop_warp_play(h, 4, 3, 3, kf_uvs, bdo, 300.0) == 1);
      assert(slot->hideGen == genBeforeReentry + 1);
      assert(slot.backdrop.hidden == NO && slot.dimLayer.hidden == NO);
      CAAnimation *aMesh2 = [slot.backdrop animationForKey:@"mb.warp.mesh"];
      CAAnimation *aBlur2 = [slot.backdrop animationForKey:@"mb.warp.blur"];
      CAAnimation *aOp2 = [slot.backdrop animationForKey:@"mb.warp.opacity"];
      CAAnimation *aDim2 = [slot.dimLayer animationForKey:@"mb.warp.dim"];
      assert(aMesh2 != nil && aBlur2 != nil && aOp2 != nil && aDim2 != nil);
      assert(fabs(aMesh2.duration - 0.3) < 1e-4);
      assert([aMesh2.fillMode isEqualToString:kCAFillModeBoth]);
      assert(aMesh2.beginTime >= beginBeforeReentry);
      assert(fabs(aMesh2.beginTime - aBlur2.beginTime) < 1e-6);
      assert(fabs(aMesh2.beginTime - aOp2.beginTime) < 1e-6);

      mb_backdrop_warp_stop(h);
      assert([slot.backdrop animationForKey:@"mb.warp.mesh"] == nil);
      assert([slot.backdrop animationForKey:@"mb.warp.blur"] == nil);
      assert([slot.backdrop animationForKey:@"mb.warp.opacity"] == nil);
      assert([slot.dimLayer animationForKey:@"mb.warp.dim"] == nil);

      // 8b. per-channel RGB offsets (chromaticAberration): lazy attach, sanitize, set_frame_rgb, play_rgb, detach
      BOOL osHasChroma = (mb_bw_make_chroma_filter() != nil);
      assert(!mb_bw_has_chroma_filter(slot.backdrop));
      // All-zero and all-NaN/Inf rgb_offsets must NOT attach the filter or chroma animations.
      double zeroRgb[6] = { 0.0, 0.0, 0.0, 0.0, 0.0, 0.0 };
      assert(mb_backdrop_warp_set_frame_rgb(h, 4, 3, uvs, 1.0, 0.0, 1.0, zeroRgb) == 1);
      assert(!mb_bw_has_chroma_filter(slot.backdrop));
      double nanRgb[6] = { NAN, INFINITY, -INFINITY, NAN, 0.0, -0.0 };
      assert(mb_backdrop_warp_set_frame_rgb(h, 4, 3, uvs, 1.0, 0.0, 1.0, nanRgb) == 1);
      assert(!mb_bw_has_chroma_filter(slot.backdrop));
      double kf_zero_rgb[18] = { 0 };
      kf_zero_rgb[0] = NAN;
      kf_zero_rgb[6] = INFINITY;
      assert(mb_backdrop_warp_play_rgb(h, 4, 3, 3, kf_uvs, bdo, kf_zero_rgb, 200.0) == 1);
      assert(!mb_bw_has_chroma_filter(slot.backdrop));
      assert([slot.backdrop animationForKey:@"mb.warp.chroma.r"] == nil);
      assert([slot.backdrop animationForKey:@"mb.warp.chroma.g"] == nil);
      assert([slot.backdrop animationForKey:@"mb.warp.chroma.b"] == nil);
      mb_backdrop_warp_stop(h);

      double rgb[6] = { 6.0, 2.0, 0.0, -1.0, -6.0, 3.0 };
      assert(mb_backdrop_warp_set_frame_rgb(h, 4, 3, uvs, 2.0, 0.1, 1.0, rgb) == 1);
      assert(mb_bw_has_chroma_filter(slot.backdrop) == osHasChroma);
      if (osHasChroma) {
        NSPoint rPt = [[slot.backdrop valueForKeyPath:@"filters.chromaticAberration.inputRedOffset"] pointValue];
        NSPoint gPt = [[slot.backdrop valueForKeyPath:@"filters.chromaticAberration.inputGreenOffset"] pointValue];
        NSPoint bPt = [[slot.backdrop valueForKeyPath:@"filters.chromaticAberration.inputBlueOffset"] pointValue];
        assert(fabs(rPt.x - 6.0) < 1e-4 && fabs(rPt.y - (-2.0)) < 1e-4);
        assert(fabs(gPt.x - 0.0) < 1e-4 && fabs(gPt.y - 1.0) < 1e-4);
        assert(fabs(bPt.x - (-6.0)) < 1e-4 && fabs(bPt.y - (-3.0)) < 1e-4);

        double kf_rgb[18] = {
          0.0, 0.0, 0.0, 0.0, 0.0, 0.0,
          8.0, 0.0, 0.0, 0.0, -8.0, 0.0,
          2.0, 1.0, 0.0, 0.0, -2.0, -1.0,
        };
        assert(mb_backdrop_warp_play_rgb(h, 4, 3, 3, kf_uvs, bdo, kf_rgb, 400.0) == 1);
        CAAnimation *aR = [slot.backdrop animationForKey:@"mb.warp.chroma.r"];
        CAAnimation *aG = [slot.backdrop animationForKey:@"mb.warp.chroma.g"];
        CAAnimation *aB = [slot.backdrop animationForKey:@"mb.warp.chroma.b"];
        assert([aR isKindOfClass:[CAKeyframeAnimation class]] && ((CAKeyframeAnimation *)aR).values.count == 3);
        assert([aG isKindOfClass:[CAKeyframeAnimation class]] && ((CAKeyframeAnimation *)aG).values.count == 3);
        assert([aB isKindOfClass:[CAKeyframeAnimation class]] && ((CAKeyframeAnimation *)aB).values.count == 3);

        // Plain play after play_rgb detaches chromaticAberration and clears chroma animation keys.
        assert(mb_backdrop_warp_play(h, 4, 3, 3, kf_uvs, bdo, 200.0) == 1);
        assert(!mb_bw_has_chroma_filter(slot.backdrop));
        assert([slot.backdrop animationForKey:@"mb.warp.chroma.r"] == nil);
        assert([slot.backdrop animationForKey:@"mb.warp.chroma.g"] == nil);
        assert([slot.backdrop animationForKey:@"mb.warp.chroma.b"] == nil);
        mb_backdrop_warp_stop(h);

        // Re-attach via set_frame_rgb, then verify plain set_frame and all-zero set_frame_rgb detach it.
        assert(mb_backdrop_warp_set_frame_rgb(h, 4, 3, uvs, 2.0, 0.1, 1.0, rgb) == 1);
        assert(mb_bw_has_chroma_filter(slot.backdrop));
        assert(mb_backdrop_warp_set_frame(h, 4, 3, uvs, 0.0, 0.0, 1.0) == 1);
        assert(!mb_bw_has_chroma_filter(slot.backdrop));

        assert(mb_backdrop_warp_set_frame_rgb(h, 4, 3, uvs, 2.0, 0.1, 1.0, rgb) == 1);
        assert(mb_bw_has_chroma_filter(slot.backdrop));
        assert(mb_backdrop_warp_set_frame_rgb(h, 4, 3, uvs, 0.0, 0.0, 1.0, zeroRgb) == 1);
        assert(!mb_bw_has_chroma_filter(slot.backdrop));
      }

      // play ending at opacity=0 hides backdrop via CAAnimationDelegate (2s cap, exits early once hidden)
      double bdoFadeOut[9] = { 0.0, 0.0, 1.0, 4.0, 0.2, 0.5, 0.0, 0.0, 0.0 };
      assert(mb_backdrop_warp_play(h, 4, 3, 3, kf_uvs, bdoFadeOut, 40.0) == 1);
      double tEnd = CACurrentMediaTime() + 2.0;
      while (CACurrentMediaTime() < tEnd && !slot.backdrop.hidden) {
        CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.01, false);
      }
      assert(slot.backdrop.hidden == YES && slot.dimLayer.hidden == YES);

      // R1 race: play(fade-out) then set_frame(opacity=1) before completion; both natural delegate delivery
      // and a stale queued animationDidStop:finished:YES must NOT hide the newly visible backdrop.
      assert(mb_backdrop_warp_play(h, 4, 3, 3, kf_uvs, bdoFadeOut, 100.0) == 1);
      CAAnimation *fadeAnim = [slot.backdrop animationForKey:@"mb.warp.opacity"];
      id<CAAnimationDelegate> fadeDel = fadeAnim.delegate;
      assert(fadeDel != nil);
      CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.02, false);
      assert(mb_backdrop_warp_set_frame(h, 4, 3, uvs, 0.0, 0.0, 1.0) == 1);
      // Simulate stale completion callback arriving after set_frame bumped hideGen:
      [fadeDel animationDidStop:fadeAnim finished:YES];
      assert(slot.backdrop.hidden == NO);
      double tR1 = CACurrentMediaTime() + 0.2;
      while (CACurrentMediaTime() < tR1) {
        CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.01, false);
      }
      assert(slot.backdrop.hidden == NO);

      // R2 race: play(fade-out) interrupted by play(fade-in) must end visible.
      double bdoFadeIn[9] = { 0.0, 0.0, 0.0, 4.0, 0.1, 0.5, 0.0, 0.0, 1.0 };
      assert(mb_backdrop_warp_play(h, 4, 3, 3, kf_uvs, bdoFadeOut, 100.0) == 1);
      CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.02, false);
      assert(mb_backdrop_warp_play(h, 4, 3, 3, kf_uvs, bdoFadeIn, 60.0) == 1);
      double tR2 = CACurrentMediaTime() + 0.2;
      while (CACurrentMediaTime() < tR2) {
        CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.01, false);
      }
      assert(slot.backdrop.hidden == NO);

      // R3 race: play(fade-out) stopped mid-way stays visible at intermediate opacity.
      assert(mb_backdrop_warp_play(h, 4, 3, 3, kf_uvs, bdoFadeOut, 400.0) == 1);
      CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.03, false);
      mb_backdrop_warp_stop(h);
      double tR3 = CACurrentMediaTime() + 0.15;
      while (CACurrentMediaTime() < tR3) {
        CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.01, false);
      }
      assert(slot.backdrop.hidden == NO);

      weakPanel = slot.panel;
      weakContainer = slot.container;
      weakBackdrop = slot.backdrop;
      weakDim = slot.dimLayer;

      mb_backdrop_warp_close(h);
      assert(mb_backdrop_warp_slot_for_test(h) == nil);
    }
    [NSRunLoop.currentRunLoop runUntilDate:[NSDate dateWithTimeIntervalSinceNow:0.02]];
    assert(weakPanel == nil);
    assert(weakContainer == nil);
    assert(weakBackdrop == nil);
    assert(weakDim == nil);

    // 9. Fullscreen ordered below a target window + custom sample_scale=0.5 + Space behavior.
    @autoreleasepool {
      int32_t hb = mb_backdrop_warp_open_fullscreen(0, 2, 2, 7, 0.5);
      assert(hb > 0);
      MBTestBackdropWarpSlot *sb = mb_backdrop_warp_slot_for_test(hb);
      assert(sb.panel.level == NSFloatingWindowLevel);
      assert((sb.panel.collectionBehavior & NSWindowCollectionBehaviorCanJoinAllSpaces) == 0);
      assert((sb.panel.collectionBehavior & NSWindowCollectionBehaviorStationary) != 0);
      NSNumber *sc = [sb.backdrop valueForKey:@"scale"];
      assert(sc != nil && fabs(sc.doubleValue - 0.5) < 1e-4);
      mb_backdrop_warp_close(hb);

      // Upper bounds check
      assert(mb_backdrop_warp_open_fullscreen(0, 257, 4, -1, 1.0) == 0);
      int32_t hBig = mb_backdrop_warp_open_fullscreen(0, 64, 64, -1, 1.0);
      assert(hBig > 0);
      float dummyUv[2] = {0.0f, 0.0f};
      double dummyBdo[3] = {0.0, 0.0, 1.0};
      assert(mb_backdrop_warp_play(hBig, 64, 64, 240, dummyUv, dummyBdo, 500.0) == 0);
      mb_backdrop_warp_close(hBig);
    }

    // 10. Simulated missing private CA classes: capability false, open fails safely without crashing.
    mb_backdrop_warp_set_force_missing_for_test(1);
    assert(mb_backdrop_warp_supported() == 0);
    assert(mb_backdrop_warp_open_fullscreen(0, 4, 4, -1, 1.0) == 0);
    mb_backdrop_warp_set_force_missing_for_test(0);
    assert(mb_backdrop_warp_supported() == 1);

    [g_test_below_win close];
    [g_test_main_win close];
    g_test_below_win = nil;
    g_test_main_win = nil;

    printf("mac_backdrop_warp_test: PASS (all assertions ok)\n");
  }
  return 0;
}
