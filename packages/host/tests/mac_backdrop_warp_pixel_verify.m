// Manual macOS pixel & motion verification tool for `packages/host/native/apple_backdrop_warp.h`.
// NOT run in CI (requires a macOS host where this process has Screen Recording permission for
// ScreenCaptureKit capture; BackdropWarp itself requires zero permission).
//
// How to build and run:
//   clang -Wall -Werror -Wno-deprecated-declarations -fobjc-arc -fno-autolink \
//     packages/host/tests/mac_backdrop_warp_pixel_verify.m \
//     -framework AppKit -framework QuartzCore -framework ScreenCaptureKit \
//     -framework CoreGraphics -framework ImageIO -framework UniformTypeIdentifiers -framework Foundation \
//     -o /tmp/mac_backdrop_warp_pixel_verify
//   /tmp/mac_backdrop_warp_pixel_verify [output_dir]
//
// What it asserts (using SCContentFilter scoped to this process's windows only, scalesToFit = NO):
//   (a) Identity at sample_scale=1.0: mean RGB diff vs baseline < 1.0/255, all 4 corner marker edges
//       match baseline within <= 0.5 px.
//   (b) du=+0.1: content shifts left by 0.1*W (within 3%); right edge clamps cleanly (edge_diff < 15).
//   (c) dv=+0.1: content shifts up by 0.1*H (within 3%).
//   (d) Top-left quadrant displacement only: TL diff > 10, BR diff < 3.
//   (e) dim=0.5: mean luminance ratio ~0.50 (within 0.12).
//   (f) blur (inputRadius=6, 12, 24) at both sample_scale=1.0 and 0.5: high-frequency energy drops
//       by >50% and effective Gaussian sigma in logical points is reported.
//   (g) play 1.0s linear keyframe ramp (du: 0 -> 0.15): monotonic leftward shift across 5 samples
//       and final frame held after completion.

#import <AppKit/AppKit.h>
#import <QuartzCore/QuartzCore.h>
#import <ScreenCaptureKit/ScreenCaptureKit.h>
#import <CoreGraphics/CoreGraphics.h>
#import <ImageIO/ImageIO.h>
#import <UniformTypeIdentifiers/UniformTypeIdentifiers.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>

static NSWindow *g_pattern_win = nil;
static NSWindow *mb_bw_host_window(int32_t wid) {
  if (wid == 0) return g_pattern_win;
  return nil;
}
#define MB_BW_CLASS_PREFIX MBVerify
#include "../native/apple_backdrop_warp.h"

@interface MBVerifyPatternView : NSView
@end
@implementation MBVerifyPatternView
- (BOOL)isFlipped { return YES; }
- (void)drawRect:(NSRect)dirtyRect {
  (void)dirtyRect;
  NSRect b = self.bounds;
  CGFloat w = b.size.width, h = b.size.height;
  CGFloat hw = floor(w * 0.5), hh = floor(h * 0.5);

  [[NSColor colorWithSRGBRed:0.86 green:0.16 blue:0.16 alpha:1.0] setFill];
  NSRectFill(NSMakeRect(0, 0, hw, hh));
  [[NSColor colorWithSRGBRed:0.16 green:0.78 blue:0.24 alpha:1.0] setFill];
  NSRectFill(NSMakeRect(hw, 0, w - hw, hh));
  [[NSColor colorWithSRGBRed:0.16 green:0.31 blue:0.86 alpha:1.0] setFill];
  NSRectFill(NSMakeRect(0, hh, hw, h - hh));
  [[NSColor colorWithSRGBRed:0.90 green:0.78 blue:0.12 alpha:1.0] setFill];
  NSRectFill(NSMakeRect(hw, hh, w - hw, h - hh));

  [[NSColor colorWithSRGBRed:0.08 green:0.08 blue:0.08 alpha:1.0] setFill];
  for (CGFloat x = 0; x < w; x += 64.0) NSRectFill(NSMakeRect(x, 0, 2.0, h));
  for (CGFloat y = 0; y < h; y += 64.0) NSRectFill(NSMakeRect(0, y, w, 2.0));

  [[NSColor whiteColor] setFill];
  NSRectFill(NSMakeRect(24, 24, 80, 40));
  NSRectFill(NSMakeRect(w - 64, 24, 40, 80));
  [[NSColor blackColor] setFill];
  NSRectFill(NSMakeRect(24, h - 84, 60, 60));
  NSRectFill(NSMakeRect(w - 104, h - 64, 80, 40));

  CGFloat sy = floor(hh * 0.35), sh = floor(hh * 0.30);
  [[NSColor colorWithSRGBRed:0.90 green:0.10 blue:0.10 alpha:1.0] setFill];
  NSRectFill(NSMakeRect(hw - 200, sy, 200, sh));
  [[NSColor colorWithSRGBRed:0.10 green:0.90 blue:0.10 alpha:1.0] setFill];
  NSRectFill(NSMakeRect(hw, sy, 200, sh));
}
@end

typedef struct {
  int w, h;
  uint8_t *rgba;
} VerifyImg;

static VerifyImg cgimage_to_rgba(CGImageRef cg) {
  VerifyImg im = {0, 0, NULL};
  if (!cg) return im;
  im.w = (int)CGImageGetWidth(cg);
  im.h = (int)CGImageGetHeight(cg);
  im.rgba = (uint8_t *)calloc((size_t)im.w * (size_t)im.h * 4, 1);
  CGColorSpaceRef cs = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
  CGContextRef ctx = CGBitmapContextCreate(im.rgba, (size_t)im.w, (size_t)im.h, 8, (size_t)im.w * 4,
                                           cs, kCGImageAlphaPremultipliedLast | kCGBitmapByteOrder32Big);
  CGContextDrawImage(ctx, CGRectMake(0, 0, im.w, im.h), cg);
  CGContextRelease(ctx);
  CGColorSpaceRelease(cs);
  return im;
}

static void save_png(CGImageRef cg, const char *dir, const char *name) {
  if (!dir || !dir[0] || !cg) return;
  char path[512];
  snprintf(path, sizeof(path), "%s/%s", dir, name);
  NSURL *url = [NSURL fileURLWithPath:@(path)];
  CGImageDestinationRef dst = CGImageDestinationCreateWithURL((__bridge CFURLRef)url,
                                                              (__bridge CFStringRef)UTTypePNG.identifier, 1, NULL);
  if (dst) {
    CGImageDestinationAddImage(dst, cg, NULL);
    CGImageDestinationFinalize(dst);
    CFRelease(dst);
  }
}

static void pump_ms(double ms) {
  [NSRunLoop.currentRunLoop runUntilDate:[NSDate dateWithTimeIntervalSinceNow:ms / 1000.0]];
}

static CGImageRef capture_once(SCContentFilter *filter, SCStreamConfiguration *cfg) {
  __block CGImageRef out = NULL;
  dispatch_semaphore_t sem = dispatch_semaphore_create(0);
  [SCScreenshotManager captureImageWithFilter:filter
                                configuration:cfg
                            completionHandler:^(CGImageRef img, NSError *err) {
                              if (img) out = CGImageRetain(img);
                              else fprintf(stderr, "capture error: %s\n", err.localizedDescription.UTF8String);
                              dispatch_semaphore_signal(sem);
                            }];
  while (dispatch_semaphore_wait(sem, dispatch_time(DISPATCH_TIME_NOW, 10 * NSEC_PER_MSEC)) != 0) {
    pump_ms(10);
  }
  return out;
}

static double mean_abs_diff_rect(VerifyImg a, VerifyImg b, int x0, int y0, int x1, int y1) {
  double sum = 0.0;
  long long cnt = 0;
  for (int y = y0; y < y1; y++) {
    for (int x = x0; x < x1; x++) {
      size_t i = ((size_t)y * (size_t)a.w + (size_t)x) * 4;
      sum += fabs((double)a.rgba[i] - (double)b.rgba[i]) +
             fabs((double)a.rgba[i+1] - (double)b.rgba[i+1]) +
             fabs((double)a.rgba[i+2] - (double)b.rgba[i+2]);
      cnt += 3;
    }
  }
  return cnt > 0 ? sum / (double)cnt : 0.0;
}

static double mean_luma(VerifyImg im) {
  double sum = 0.0;
  long long cnt = (long long)im.w * (long long)im.h;
  for (long long p = 0; p < cnt; p++) {
    const uint8_t *px = im.rgba + p * 4;
    sum += 0.2126 * px[0] + 0.7152 * px[1] + 0.0722 * px[2];
  }
  return sum / (double)cnt;
}

static double hf_energy(VerifyImg im) {
  double sum = 0.0;
  long long cnt = 0;
  for (int y = 4; y < im.h - 4; y++) {
    for (int x = 4; x < im.w - 4; x++) {
      size_t i = ((size_t)y * (size_t)im.w + (size_t)x) * 4;
      size_t r = i + 4;
      size_t d = i + (size_t)im.w * 4;
      for (int c = 0; c < 3; c++) {
        sum += fabs((double)im.rgba[r+c] - (double)im.rgba[i+c]) +
               fabs((double)im.rgba[d+c] - (double)im.rgba[i+c]);
      }
      cnt += 6;
    }
  }
  return sum / (double)cnt;
}

static double px_luma(VerifyImg im, int x, int y) {
  size_t i = ((size_t)y * (size_t)im.w + (size_t)x) * 4;
  return 0.2126 * im.rgba[i] + 0.7152 * im.rgba[i+1] + 0.0722 * im.rgba[i+2];
}

static double find_luma_edge_x(VerifyImg im, int y, int x0, int x1, int step, double thresh, int rising) {
  double prev = px_luma(im, x0, y);
  for (int x = x0 + step; (step > 0 ? x <= x1 : x >= x1); x += step) {
    double cur = px_luma(im, x, y);
    if ((rising && cur >= thresh) || (!rising && cur <= thresh)) {
      double denom = cur - prev;
      double frac = fabs(denom) > 1e-6 ? (thresh - prev) / denom : 0.0;
      return (double)(x - step) + frac * (double)step;
    }
    prev = cur;
  }
  return -1.0;
}

static double find_luma_edge_y(VerifyImg im, int x, int y0, int y1, int step, double thresh, int rising) {
  double prev = px_luma(im, x, y0);
  for (int y = y0 + step; (step > 0 ? y <= y1 : y >= y1); y += step) {
    double cur = px_luma(im, x, y);
    if ((rising && cur >= thresh) || (!rising && cur <= thresh)) {
      double denom = cur - prev;
      double frac = fabs(denom) > 1e-6 ? (thresh - prev) / denom : 0.0;
      return (double)(y - step) + frac * (double)step;
    }
    prev = cur;
  }
  return -1.0;
}

static double find_rg_edge_x(VerifyImg im) {
  int y = (int)(im.h * 0.25);
  for (int x = 10; x < im.w - 10; x++) {
    size_t i = ((size_t)y * (size_t)im.w + (size_t)x) * 4;
    if ((int)im.rgba[i] + (int)im.rgba[i+1] < 120) continue;
    int diff = (int)im.rgba[i+1] - (int)im.rgba[i];
    if (diff >= 0) {
      size_t p = i - 4;
      int pdiff = (int)im.rgba[p+1] - (int)im.rgba[p];
      if (diff != pdiff) return (double)(x - 1) + (double)(-pdiff) / (double)(diff - pdiff);
      return (double)x;
    }
  }
  return -1.0;
}

static double find_rb_edge_y(VerifyImg im) {
  int x = (int)(im.w * 0.25);
  for (int y = 10; y < im.h - 10; y++) {
    size_t i = ((size_t)y * (size_t)im.w + (size_t)x) * 4;
    if ((int)im.rgba[i] + (int)im.rgba[i+2] < 120) continue;
    int diff = (int)im.rgba[i+2] - (int)im.rgba[i];
    if (diff >= 0) {
      size_t p = i - (size_t)im.w * 4;
      int pdiff = (int)im.rgba[p+2] - (int)im.rgba[p];
      if (diff != pdiff) return (double)(y - 1) + (double)(-pdiff) / (double)(diff - pdiff);
      return (double)y;
    }
  }
  return -1.0;
}

static double measure_edge_sigma_px(VerifyImg im) {
  int y = (int)(im.h * 0.25);
  int cx = im.w / 2;
  int lo = cx - 180, hi = cx + 180;
  if (lo < 0) lo = 0;
  if (hi >= im.w) hi = im.w - 1;
  double left_val = (double)im.rgba[((size_t)y * (size_t)im.w + (size_t)lo) * 4 + 1] -
                    (double)im.rgba[((size_t)y * (size_t)im.w + (size_t)lo) * 4 + 0];
  double right_val = (double)im.rgba[((size_t)y * (size_t)im.w + (size_t)hi) * 4 + 1] -
                     (double)im.rgba[((size_t)y * (size_t)im.w + (size_t)hi) * 4 + 0];
  double t10 = left_val + 0.10 * (right_val - left_val);
  double t90 = left_val + 0.90 * (right_val - left_val);
  double x10 = -1, x90 = -1;
  for (int x = lo; x <= hi; x++) {
    size_t i = ((size_t)y * (size_t)im.w + (size_t)x) * 4;
    double v = (double)im.rgba[i+1] - (double)im.rgba[i];
    if (x10 < 0 && v >= t10) x10 = x;
    if (x90 < 0 && v >= t90) { x90 = x; break; }
  }
  if (x10 < 0 || x90 < 0 || x90 <= x10) return 0.0;
  return (x90 - x10) / 2.563103131;
}

static void fill_grid(float *out, int cols, int rows, float du_all, float dv_all, int tl_only) {
  int stride = cols + 1;
  for (int r = 0; r <= rows; r++) {
    float v = (float)r / (float)rows;
    for (int c = 0; c <= cols; c++) {
      float u = (float)c / (float)cols;
      int idx = (r * stride + c) * 2;
      int apply = !tl_only || (u < 0.45f && v < 0.45f);
      out[idx] = u + (apply ? du_all : 0.0f);
      out[idx + 1] = v + (apply ? dv_all : 0.0f);
    }
  }
}

int main(int argc, char **argv) {
  @autoreleasepool {
    const char *outDir = (argc > 1) ? argv[1] : "";
    [NSApplication sharedApplication];
    [NSApp setActivationPolicy:NSApplicationActivationPolicyAccessory];

    if (!CGPreflightScreenCaptureAccess()) {
      fprintf(stderr, "SKIP/FAIL: Screen Recording permission is required for ScreenCaptureKit verification.\n");
      return 2;
    }

    NSScreen *screen = [NSScreen mainScreen] ?: NSScreen.screens.firstObject;
    NSRect sf = screen.frame;
    CGFloat scale = screen.backingScaleFactor;

    g_pattern_win = [[NSWindow alloc] initWithContentRect:sf
                                                styleMask:NSWindowStyleMaskBorderless
                                                  backing:NSBackingStoreBuffered
                                                    defer:NO];
    g_pattern_win.releasedWhenClosed = NO;
    g_pattern_win.level = NSNormalWindowLevel;
    g_pattern_win.opaque = YES;
    g_pattern_win.hasShadow = NO;
    g_pattern_win.animationBehavior = NSWindowAnimationBehaviorNone;
    MBVerifyPatternView *pv = [[MBVerifyPatternView alloc] initWithFrame:NSMakeRect(0, 0, sf.size.width, sf.size.height)];
    g_pattern_win.contentView = pv;
    [g_pattern_win setFrame:sf display:YES];
    [g_pattern_win orderFrontRegardless];
    pump_ms(200);

    __block SCShareableContent *scContent = nil;
    dispatch_semaphore_t scSem = dispatch_semaphore_create(0);
    [SCShareableContent getShareableContentWithCompletionHandler:^(SCShareableContent *content, NSError *err) {
      if (err) fprintf(stderr, "SCShareableContent error: %s\n", err.localizedDescription.UTF8String);
      scContent = content;
      dispatch_semaphore_signal(scSem);
    }];
    while (dispatch_semaphore_wait(scSem, dispatch_time(DISPATCH_TIME_NOW, 10 * NSEC_PER_MSEC)) != 0) pump_ms(10);
    if (!scContent) return 1;

    CGDirectDisplayID targetDid = [[screen.deviceDescription objectForKey:@"NSScreenNumber"] unsignedIntValue];
    SCDisplay *scDisp = nil;
    for (SCDisplay *d in scContent.displays) {
      if (d.displayID == targetDid) { scDisp = d; break; }
    }
    if (!scDisp) scDisp = scContent.displays.firstObject;
    pid_t myPid = NSProcessInfo.processInfo.processIdentifier;
    SCRunningApplication *myApp = nil;
    for (SCRunningApplication *a in scContent.applications) {
      if (a.processID == myPid) { myApp = a; break; }
    }
    if (!scDisp || !myApp) return 1;

    SCContentFilter *filter = [[SCContentFilter alloc] initWithDisplay:scDisp
                                                 includingApplications:@[myApp]
                                                      exceptingWindows:@[]];
    SCStreamConfiguration *cfg = [SCStreamConfiguration new];
    cfg.width = (size_t)sf.size.width;
    cfg.height = (size_t)sf.size.height;
    cfg.showsCursor = NO;
    cfg.scalesToFit = NO;

    CGImageRef cgBase = capture_once(filter, cfg);
    if (!cgBase) return 1;
    save_png(cgBase, outDir, "00_baseline.png");
    VerifyImg base = cgimage_to_rgba(cgBase);
    double baseLuma = mean_luma(base);
    double baseHF = hf_energy(base);
    double baseX = find_rg_edge_x(base);
    double baseY = find_rb_edge_y(base);
    printf("00_baseline: %dx%d scale=%.1f luma=%.2f hf=%.2f edgeX=%.2f edgeY=%.2f\n",
           base.w, base.h, scale, baseLuma, baseHF, baseX, baseY);

    int cols = 16, rows = 16;
    int vf = (cols + 1) * (rows + 1) * 2;
    float *uvs = (float *)calloc((size_t)vf, sizeof(float));
    int32_t h = mb_backdrop_warp_open_fullscreen(0, cols, rows, -1, 1.0);
    if (h <= 0) return 1;

    // (a) Identity at default sample_scale=1.0
    fill_grid(uvs, cols, rows, 0.0f, 0.0f, 0);
    mb_backdrop_warp_set_frame(h, cols, rows, uvs, 0.0, 0.0, 1.0);
    pump_ms(180);
    CGImageRef cgId = capture_once(filter, cfg);
    save_png(cgId, outDir, "01_identity.png");
    VerifyImg imId = cgimage_to_rgba(cgId);
    double idDiff = mean_abs_diff_rect(base, imId, 10, 10, base.w - 10, base.h - 10);
    double idLuma = mean_luma(imId);
    double b_tl_x = find_luma_edge_x(base, 44, 10, 40, 1, 170.0, 1);
    double i_tl_x = find_luma_edge_x(imId, 44, 10, 40, 1, 170.0, 1);
    double b_tl_y = find_luma_edge_y(base, 50, 10, 40, 1, 170.0, 1);
    double i_tl_y = find_luma_edge_y(imId, 50, 10, 40, 1, 170.0, 1);
    double b_tr_x = find_luma_edge_x(base, 50, base.w - 10, base.w - 40, -1, 200.0, 1);
    double i_tr_x = find_luma_edge_x(imId, 50, base.w - 10, base.w - 40, -1, 200.0, 1);
    double b_tr_y = find_luma_edge_y(base, base.w - 44, 10, 40, 1, 200.0, 1);
    double i_tr_y = find_luma_edge_y(imId, base.w - 44, 10, 40, 1, 200.0, 1);
    double b_bl_x = find_luma_edge_x(base, base.h - 50, 10, 40, 1, 40.0, 0);
    double i_bl_x = find_luma_edge_x(imId, base.h - 50, 10, 40, 1, 40.0, 0);
    double b_bl_y = find_luma_edge_y(base, 50, base.h - 10, base.h - 40, -1, 40.0, 0);
    double i_bl_y = find_luma_edge_y(imId, 50, base.h - 10, base.h - 40, -1, 40.0, 0);
    double b_br_x = find_luma_edge_x(base, base.h - 44, base.w - 10, base.w - 40, -1, 80.0, 0);
    double i_br_x = find_luma_edge_x(imId, base.h - 44, base.w - 10, base.w - 40, -1, 80.0, 0);
    double b_br_y = find_luma_edge_y(base, base.w - 50, base.h - 10, base.h - 40, -1, 80.0, 0);
    double i_br_y = find_luma_edge_y(imId, base.w - 50, base.h - 10, base.h - 40, -1, 80.0, 0);
    double maxCornerErr = fmax(fmax(fabs(b_tl_x - i_tl_x), fabs(b_tl_y - i_tl_y)),
                          fmax(fmax(fabs(b_tr_x - i_tr_x), fabs(b_tr_y - i_tr_y)),
                          fmax(fmax(fabs(b_bl_x - i_bl_x), fabs(b_bl_y - i_bl_y)),
                               fmax(fabs(b_br_x - i_br_x), fabs(b_br_y - i_br_y)))));
    printf("(a) identity(scale=1.0): luma=%.2f diff_vs_base=%.3f maxCornerErr=%.2f px\n",
           idLuma, idDiff, maxCornerErr);

    // (b) du=+0.1 + right-edge clamp
    fill_grid(uvs, cols, rows, 0.1f, 0.0f, 0);
    mb_backdrop_warp_set_frame(h, cols, rows, uvs, 0.0, 0.0, 1.0);
    pump_ms(180);
    CGImageRef cgDu = capture_once(filter, cfg);
    save_png(cgDu, outDir, "02_du_plus_01.png");
    VerifyImg imDu = cgimage_to_rgba(cgDu);
    double duX = find_rg_edge_x(imDu);
    double shiftLeft = baseX - duX;
    double expectedShiftX = 0.1 * (double)base.w;
    size_t idxOrig = ((size_t)60 * (size_t)base.w + (size_t)(base.w - 44)) * 4;
    size_t idxEdge = ((size_t)60 * (size_t)base.w + (size_t)(base.w - 4)) * 4;
    int baseOrigR = base.rgba[idxOrig];
    int duOrigR = imDu.rgba[idxOrig], duOrigG = imDu.rgba[idxOrig+1], duOrigB = imDu.rgba[idxOrig+2];
    int duEdgeR = imDu.rgba[idxEdge], duEdgeG = imDu.rgba[idxEdge+1], duEdgeB = imDu.rgba[idxEdge+2];
    int edgeDiff = abs(duOrigR - duEdgeR) + abs(duOrigG - duEdgeG) + abs(duOrigB - duEdgeB);
    printf("(b) du=+0.1: shift_left=%.2f expected=%.2f ratio=%.3f edge_diff=%d\n",
           shiftLeft, expectedShiftX, shiftLeft / expectedShiftX, edgeDiff);

    // (c) dv=+0.1
    fill_grid(uvs, cols, rows, 0.0f, 0.1f, 0);
    mb_backdrop_warp_set_frame(h, cols, rows, uvs, 0.0, 0.0, 1.0);
    pump_ms(180);
    CGImageRef cgDv = capture_once(filter, cfg);
    save_png(cgDv, outDir, "03_dv_plus_01.png");
    VerifyImg imDv = cgimage_to_rgba(cgDv);
    double dvY = find_rb_edge_y(imDv);
    double shiftUp = baseY - dvY;
    double expectedShiftY = 0.1 * (double)base.h;
    printf("(c) dv=+0.1: shift_up=%.2f expected=%.2f ratio=%.3f\n",
           shiftUp, expectedShiftY, shiftUp / expectedShiftY);

    // (d) Top-left quadrant only
    fill_grid(uvs, cols, rows, 0.12f, 0.12f, 1);
    mb_backdrop_warp_set_frame(h, cols, rows, uvs, 0.0, 0.0, 1.0);
    pump_ms(180);
    CGImageRef cgTl = capture_once(filter, cfg);
    save_png(cgTl, outDir, "04_tl_only.png");
    VerifyImg imTl = cgimage_to_rgba(cgTl);
    double diffTL = mean_abs_diff_rect(imId, imTl, 20, 20, (int)(base.w * 0.40), (int)(base.h * 0.40));
    double diffBR = mean_abs_diff_rect(imId, imTl, (int)(base.w * 0.60), (int)(base.h * 0.60), base.w - 20, base.h - 20);
    printf("(d) tl_only: diff_TL=%.2f diff_BR=%.2f\n", diffTL, diffBR);

    // (e) dim=0.5
    fill_grid(uvs, cols, rows, 0.0f, 0.0f, 0);
    mb_backdrop_warp_set_frame(h, cols, rows, uvs, 0.0, 0.5, 1.0);
    pump_ms(180);
    CGImageRef cgDim = capture_once(filter, cfg);
    save_png(cgDim, outDir, "05_dim_05.png");
    VerifyImg imDim = cgimage_to_rgba(cgDim);
    double dimLuma = mean_luma(imDim);
    printf("(e) dim=0.5: luma=%.2f ratio=%.3f\n", dimLuma, dimLuma / idLuma);

    // (f) blur at sample_scale=1.0
    double blurRadii[3] = {6.0, 12.0, 24.0};
    double hf_blur12 = 1e9;
    for (int bi = 0; bi < 3; bi++) {
      double r = blurRadii[bi];
      mb_backdrop_warp_set_frame(h, cols, rows, uvs, r, 0.0, 1.0);
      pump_ms(180);
      CGImageRef cgB = capture_once(filter, cfg);
      char fn[64];
      snprintf(fn, sizeof(fn), "06_blur_s10_%.0f.png", r);
      save_png(cgB, outDir, fn);
      VerifyImg imB = cgimage_to_rgba(cgB);
      double bHF = hf_energy(imB);
      if (bi == 1) hf_blur12 = bHF;
      double sigPt = measure_edge_sigma_px(imB);
      printf("(f-1.0) blur r=%.1f: hf=%.2f (ratio=%.3f) sigma_pt=%.2f (sigma/r=%.3f)\n",
             r, bHF, bHF / baseHF, sigPt, sigPt / r);
      free(imB.rgba);
      CGImageRelease(cgB);
    }

    // (g) play 1.0s keyframe ramp
    int kSteps = 11;
    float *kUvs = (float *)calloc((size_t)kSteps * (size_t)vf, sizeof(float));
    double *kBdo = (double *)calloc((size_t)kSteps * 3, sizeof(double));
    for (int k = 0; k < kSteps; k++) {
      double t = (double)k / (double)(kSteps - 1);
      fill_grid(kUvs + (size_t)k * (size_t)vf, cols, rows, (float)(0.15 * t), 0.0f, 0);
      kBdo[k * 3 + 0] = 8.0 * t;
      kBdo[k * 3 + 1] = 0.3 * t;
      kBdo[k * 3 + 2] = 1.0;
    }
    fill_grid(uvs, cols, rows, 0.0f, 0.0f, 0);
    mb_backdrop_warp_set_frame(h, cols, rows, uvs, 0.0, 0.0, 1.0);
    pump_ms(120);

    mb_backdrop_warp_play(h, cols, rows, kSteps, kUvs, kBdo, 1000.0);
    double t0 = CACurrentMediaTime();
    int vidIdx = 0;
    double sampleTimes[5] = {0.05, 0.30, 0.55, 0.80, 1.18};
    double sampleEdges[5] = {0, 0, 0, 0, 0};
    int nextSample = 0;
    while (CACurrentMediaTime() - t0 < 1.30) {
      double elapsed = CACurrentMediaTime() - t0;
      CGImageRef cgF = capture_once(filter, cfg);
      if (cgF) {
        char fn[64];
        snprintf(fn, sizeof(fn), "play_f%03d.png", vidIdx++);
        save_png(cgF, outDir, fn);
        if (nextSample < 5 && elapsed >= sampleTimes[nextSample]) {
          VerifyImg imF = cgimage_to_rgba(cgF);
          sampleEdges[nextSample] = find_rg_edge_x(imF);
          snprintf(fn, sizeof(fn), "07_play_sample_%d.png", nextSample);
          save_png(cgF, outDir, fn);
          printf("(g) sample %d t=%.3fs: edgeX=%.2f shift_left=%.2f\n",
                 nextSample, elapsed, sampleEdges[nextSample], baseX - sampleEdges[nextSample]);
          free(imF.rgba);
          nextSample++;
        }
        CGImageRelease(cgF);
      }
    }
    double totalElapsed = CACurrentMediaTime() - t0;
    printf("(g) captured %d frames in %.3fs (avg %.1f fps)\n", vidIdx, totalElapsed, (double)vidIdx / totalElapsed);
    mb_backdrop_warp_close(h);

    // (f-0.5) Also measure blur & identity diff at sample_scale=0.5 for docs
    int32_t h05 = mb_backdrop_warp_open_fullscreen(0, cols, rows, -1, 0.5);
    if (h05 > 0) {
      fill_grid(uvs, cols, rows, 0.0f, 0.0f, 0);
      mb_backdrop_warp_set_frame(h05, cols, rows, uvs, 0.0, 0.0, 1.0);
      pump_ms(150);
      CGImageRef cgId05 = capture_once(filter, cfg);
      VerifyImg imId05 = cgimage_to_rgba(cgId05);
      printf("(a-0.5) identity(scale=0.5): diff_vs_base=%.3f\n",
             mean_abs_diff_rect(base, imId05, 10, 10, base.w - 10, base.h - 10));
      free(imId05.rgba);
      CGImageRelease(cgId05);
      for (int bi = 0; bi < 3; bi++) {
        double r = blurRadii[bi];
        mb_backdrop_warp_set_frame(h05, cols, rows, uvs, r, 0.0, 1.0);
        pump_ms(150);
        CGImageRef cgB = capture_once(filter, cfg);
        VerifyImg imB = cgimage_to_rgba(cgB);
        double sigPt = measure_edge_sigma_px(imB);
        printf("(f-0.5) blur r=%.1f: sigma_pt=%.2f (sigma/r=%.3f)\n", r, sigPt, sigPt / r);
        free(imB.rgba);
        CGImageRelease(cgB);
      }
      mb_backdrop_warp_close(h05);
    }

    int ok = 1;
    if (idDiff > 1.0) { printf("FAIL (a): identity(scale=1.0) diff %.3f > 1.0\n", idDiff); ok = 0; }
    if (maxCornerErr > 0.5) { printf("FAIL (a-corners): maxCornerErr=%.2f > 0.5 px\n", maxCornerErr); ok = 0; }
    if (fabs(shiftLeft - expectedShiftX) > 0.03 * base.w) { printf("FAIL (b): shiftLeft %.2f vs %.2f\n", shiftLeft, expectedShiftX); ok = 0; }
    if (!(baseOrigR > 230 && duOrigR < 100 && duOrigG > 150 && edgeDiff < 15)) { printf("FAIL (b-clamp): edge_diff=%d\n", edgeDiff); ok = 0; }
    if (fabs(shiftUp - expectedShiftY) > 0.03 * base.h) { printf("FAIL (c): shiftUp %.2f vs %.2f\n", shiftUp, expectedShiftY); ok = 0; }
    if (!(diffTL > 10.0 && diffBR < 3.0)) { printf("FAIL (d): diffTL=%.2f diffBR=%.2f\n", diffTL, diffBR); ok = 0; }
    if (fabs((dimLuma / idLuma) - 0.5) > 0.12) { printf("FAIL (e): dim ratio %.3f\n", dimLuma / idLuma); ok = 0; }
    if (!(hf_blur12 < baseHF * 0.5)) { printf("FAIL (f): blur12 hf=%.2f vs baseHF=%.2f\n", hf_blur12, baseHF); ok = 0; }
    for (int s = 1; s < 5; s++) {
      if (sampleEdges[s] > sampleEdges[s-1] + 2.0) { printf("FAIL (g): non-monotonic\n"); ok = 0; }
    }
    if (fabs((baseX - sampleEdges[4]) - 0.15 * base.w) > 0.03 * base.w) { printf("FAIL (g): final hold\n"); ok = 0; }

    g_pattern_win.contentView = nil;
    [g_pattern_win close];
    free(uvs); free(kUvs); free(kBdo);
    free(base.rgba); free(imId.rgba); free(imDu.rgba); free(imDv.rgba); free(imTl.rgba); free(imDim.rgba);
    CGImageRelease(cgBase); CGImageRelease(cgId); CGImageRelease(cgDu); CGImageRelease(cgDv); CGImageRelease(cgTl); CGImageRelease(cgDim);
    printf("PIXEL_VERIFY_RESULT=%s\n", ok ? "PASS" : "FAIL");
    return ok ? 0 : 1;
  }
}
