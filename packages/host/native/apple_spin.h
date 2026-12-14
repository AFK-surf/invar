// Spinners turned by the system's compositor (@hostapi.spin_layers_*, @ui.cycle_spin), for mac_app.m and ios_app.m
// (one of them in a program: this is included by it alone, and by its test).
//
// A mark the app hands over is drawn once into a picture (apple_render.m's mb_render_spin_pixels: a texture of its
// own, read back and let go of) and shown in a CALayer over the window's Metal layer, turned by a CABasicAnimation on
// `transform.rotation.z`: the compositor turns it, and the app draws no frame for it, so where nothing else moves no
// Metal work is submitted at all (and the GPU lets go of the memory a frame drawn kept). Pictures are kept by what they
// draw (the app's hash of its instances and scale, and their size), a few dozen at most: twenty alike rows share one.
//
// Each window has a layer of its own over everything of its view's (`root`, y down as the app's points are, turned
// clockwise by a positive angle as the renderer turns them), and in it a layer cutting each mark to its clip, holding
// the mark's layer, turned about its pivot. Its phase is the host clock's (the start of the current turn, `now /
// period` as the app's), so a mark handed over or taken back never jumps, and moving it (a list scrolled) moves the
// layers alone, the animation going on. What a frame does not say again is let go of (mb_spin_end), and all a window
// had as it closes, is detached or cleared.

#import <Foundation/Foundation.h>
#import <QuartzCore/QuartzCore.h>
#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

int32_t mb_render_spin_pixels(const float *inst, int32_t count, int32_t pw, int32_t ph, double scale, uint8_t *bgra);
uint64_t mb_render_spin_atlas_epoch(void);
int32_t mb_render_spin_ready(const float *inst, int32_t count);

// The most pictures kept, and the longest side of one (pixels).
#define MB_SPIN_KEPT 64
#define MB_SPIN_MOST_PX 1024
#define MB_SPIN_ANIM_KEY @"invar.spin"
// (the numbers of an instance, as the renderer's MB_INST)
#define MB_SPIN_INST 64

// One mark shown: its layers and what they were made of.
@interface MBSpinMark : NSObject
@property(nonatomic, strong) CALayer *clip;
@property(nonatomic, strong) CALayer *turn;
@property(nonatomic) int64_t drawn;
@property(nonatomic) uint64_t epoch;
@property(nonatomic) int32_t pw, ph;
@property(nonatomic) double period;
@property(nonatomic) int clockwise;
@end
@implementation MBSpinMark
@end

// A window's marks.
@interface MBSpinSet : NSObject
@property(nonatomic, strong) CALayer *root;
@property(nonatomic, strong) NSMutableDictionary<NSNumber *, MBSpinMark *> *marks;
@property(nonatomic, strong) NSMutableSet<NSNumber *> *said;
@end
@implementation MBSpinSet
@end

// A picture kept: what drew it, the picture.
typedef struct {
  int64_t hash;
  uint64_t epoch;
  int32_t pw, ph;
  CGImageRef image;
} MBSpinPic;

static MBSpinPic mb_spin_pics[MB_SPIN_KEPT];
static int mb_spin_npics;
// (for the tests: pictures drawn, and found kept)
static int mb_spin_drawn, mb_spin_found;
static NSMutableDictionary<NSNumber *, MBSpinSet *> *mb_spin_sets;

// The pictures kept let go of (the renderer trimmed, the app quitting): those shown are kept by their layers.
static void mb_spin_pics_trim(void) {
  for (int i = 0; i < mb_spin_npics; i++) CGImageRelease(mb_spin_pics[i].image);
  mb_spin_npics = 0;
}

// What the atlases held as `count` instances of `inst` were drawn: 0 for marks of their own (rects, shadows, lines,
// gradients) and pictures (kind 4: a decoded image's texture, never written again nor its id given again, is in the
// hash as its id), which no glyph put anew changes; else the renderer's atlas epoch (glyphs and shapes, kinds 1, 3, 11, read
// their cells).
static uint64_t mb_spin_epoch_of(const float *inst, int32_t count) {
  for (int32_t i = 0; i < count; i++) {
    float kind = inst[(size_t)i * MB_SPIN_INST + 5];
    if (kind == 1.0f || kind == 3.0f || kind == 11.0f) return mb_render_spin_atlas_epoch() + 1;
  }
  return 0;
}

// The picture of what `hash` names (drawn with the atlases at `epoch`), `pw` by `ph`, in colour space `cs`: kept, else
// drawn (and kept, the least recently
// used let go of). +1 retained, NULL where it could not be drawn.
static CGImageRef mb_spin_picture(int64_t hash, uint64_t epoch, int32_t pw, int32_t ph, double scale, const float *inst,
                                  int32_t count, CGColorSpaceRef cs) {
  for (int i = 0; i < mb_spin_npics; i++) {
    MBSpinPic p = mb_spin_pics[i];
    if (p.hash != hash || p.epoch != epoch || p.pw != pw || p.ph != ph) continue;
    // (most recently used first)
    memmove(&mb_spin_pics[1], &mb_spin_pics[0], (size_t)i * sizeof(MBSpinPic));
    // (the window's colour space since changed, a screen of another: the same pixels, tagged anew)
    if (cs && !CFEqual(CGImageGetColorSpace(p.image), cs)) {
      CGImageRef re = CGImageCreateCopyWithColorSpace(p.image, cs);
      if (re) {
        CGImageRelease(p.image);
        p.image = re;
      }
    }
    mb_spin_pics[0] = p;
    mb_spin_found++;
    return CGImageRetain(p.image);
  }
  if (pw <= 0 || ph <= 0 || pw > MB_SPIN_MOST_PX || ph > MB_SPIN_MOST_PX) return NULL;
  size_t bpr = (size_t)pw * 4u;
  CFMutableDataRef data = CFDataCreateMutable(NULL, (CFIndex)(bpr * (size_t)ph));
  if (!data) return NULL;
  CFDataSetLength(data, (CFIndex)(bpr * (size_t)ph));
  if (!mb_render_spin_pixels(inst, count, pw, ph, scale, CFDataGetMutableBytePtr(data))) {
    CFRelease(data);
    return NULL;
  }
  mb_spin_drawn++;
  CGDataProviderRef dp = CGDataProviderCreateWithCFData(data);
  CFRelease(data);
  CGColorSpaceRef own = cs ? NULL : CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
  CGImageRef img = dp ? CGImageCreate((size_t)pw, (size_t)ph, 8, 32, bpr, cs ? cs : own,
                                      kCGImageAlphaPremultipliedFirst | kCGBitmapByteOrder32Little, dp, NULL, false,
                                      kCGRenderingIntentDefault)
                      : NULL;
  if (own) CGColorSpaceRelease(own);
  if (dp) CGDataProviderRelease(dp);
  if (!img) return NULL;
  if (mb_spin_npics == MB_SPIN_KEPT) CGImageRelease(mb_spin_pics[--mb_spin_npics].image);
  memmove(&mb_spin_pics[1], &mb_spin_pics[0], (size_t)mb_spin_npics * sizeof(MBSpinPic));
  mb_spin_pics[0] = (MBSpinPic){hash, epoch, pw, ph, CGImageRetain(img)};
  mb_spin_npics++;
  return img;
}

// Window `wid`'s marks, over `parent` (its view's layer), made where it had none (NULL where neither).
static MBSpinSet *mb_spin_set(int wid, CALayer *parent) {
  if (!mb_spin_sets) mb_spin_sets = [NSMutableDictionary new];
  MBSpinSet *set = mb_spin_sets[@(wid)];
  if (set && parent && set.root.superlayer != parent) {
    [set.root removeFromSuperlayer];
    set.root.geometryFlipped = NO;
    [parent addSublayer:set.root];
#if TARGET_OS_OSX
    if (!set.root.contentsAreFlipped) set.root.geometryFlipped = YES;
#endif
  }
  if (set || !parent) return set;
  set = [MBSpinSet new];
  set.marks = [NSMutableDictionary new];
  set.said = [NSMutableSet new];
  CALayer *root = [CALayer layer];
  root.anchorPoint = CGPointZero;
  root.masksToBounds = NO;
  // (over everything of the view's own)
  root.zPosition = 10000.0;
  root.actions = @{@"sublayers" : [NSNull null], @"position" : [NSNull null], @"bounds" : [NSNull null]};
  [parent addSublayer:root];
#if TARGET_OS_OSX
  // (y down, as a flipped view's layer has it: AppKit flips a flipped view's own; a layer not flipped flipped here)
  if (!root.contentsAreFlipped) root.geometryFlipped = YES;
#endif
  set.root = root;
  mb_spin_sets[@(wid)] = set;
  return set;
}

// Layer `l` turning a whole turn each `period` ms, clockwise on the screen or not, at the phase the host clock gives.
static void mb_spin_animate(CALayer *l, double period_ms, int clockwise) {
  double period_s = period_ms / 1000.0;
  CABasicAnimation *a = [CABasicAnimation animationWithKeyPath:@"transform.rotation.z"];
  a.fromValue = @0.0;
  a.toValue = @(clockwise ? 2.0 * M_PI : -2.0 * M_PI);
  a.duration = period_s;
  a.repeatCount = HUGE_VALF;
  a.removedOnCompletion = NO;
  a.timingFunction = [CAMediaTimingFunction functionWithName:kCAMediaTimingFunctionLinear];
  // (the turn begun at the last whole period of the host clock: CACurrentMediaTime's, the app's `now` in seconds)
  double now = CACurrentMediaTime();
  double start = floor(now / period_s) * period_s;
  a.beginTime = [l convertTime:start fromLayer:nil];
  [l addAnimation:a forKey:MB_SPIN_ANIM_KEY];
}

// The frame's marks begin to be said.
static void mb_spin_begin(MBSpinSet *set) {
  if (set) [set.said removeAllObjects];
}

// Mark `key` shown this frame (geo: x y w h of its picture, px py its pivot, cx0 cy0 cx1 cy1 its clip, all in the
// window's points; period ms; scale), its picture of `count` instances: whether it is (else the app draws it).
static int mb_spin_put(MBSpinSet *set, int32_t key, int64_t hash, const double *geo, int clockwise, const float *inst,
                       int32_t count, CGColorSpaceRef cs) {
  if (!set || !geo || !inst || count <= 0) return 0;
  double x = geo[0], y = geo[1], w = geo[2], h = geo[3], px = geo[4], py = geo[5];
  double cx0 = geo[6], cy0 = geo[7], cx1 = geo[8], cy1 = geo[9], period = geo[10], scale = geo[11];
  if (!(w > 0) || !(h > 0) || !(period > 0) || !(scale > 0) || !(cx1 > cx0) || !(cy1 > cy0)) return 0;
  int32_t pw = (int32_t)lround(w * scale), ph = (int32_t)lround(h * scale);
  NSNumber *k = @(key);
  MBSpinMark *m = set.marks[k];
  // (a picture's texture let go of, or not decoded: neither the mark showing it nor a picture kept of it shown again)
  if (!mb_render_spin_ready(inst, count)) {
    if (m) {
      [CATransaction begin];
      [CATransaction setDisableActions:YES];
      [m.clip removeFromSuperlayer];
      [CATransaction commit];
      [set.marks removeObjectForKey:k];
    }
    return 0;
  }
  CGImageRef img = NULL;
  uint64_t epoch = mb_spin_epoch_of(inst, count);
  // (drawn anew where what it draws, the atlases it read, or the colour space of the screen it is on changed)
  CGImageRef shown = m ? (__bridge CGImageRef)m.turn.contents : NULL;
  int recolour = cs && shown && !CFEqual(CGImageGetColorSpace(shown), cs);
  if (!m || m.drawn != hash || m.epoch != epoch || m.pw != pw || m.ph != ph || recolour) {
    img = mb_spin_picture(hash, epoch, pw, ph, scale, inst, count, cs);
    if (!img) {
      // (one it cannot draw anew is the app's to draw: not shown here over it)
      if (m) {
        [m.clip removeFromSuperlayer];
        [set.marks removeObjectForKey:k];
      }
      return 0;
    }
  }
  [CATransaction begin];
  [CATransaction setDisableActions:YES];
  // (the view's whole: what a flip is about)
  CGRect whole = set.root.superlayer ? set.root.superlayer.bounds : CGRectZero;
  if (!CGRectEqualToRect(set.root.frame, whole)) set.root.frame = whole;
  if (!m) {
    m = [MBSpinMark new];
    m.clip = [CALayer layer];
    m.clip.masksToBounds = YES;
    m.clip.anchorPoint = CGPointZero;
    m.turn = [CALayer layer];
    m.turn.contentsGravity = kCAGravityResize;
    [m.clip addSublayer:m.turn];
    [set.root addSublayer:m.clip];
    set.marks[k] = m;
  }
  if (img) {
    m.turn.contents = (__bridge id)img;
    m.drawn = hash;
    m.epoch = epoch;
    m.pw = pw;
    m.ph = ph;
    CGImageRelease(img);
  }
  m.turn.contentsScale = scale;
  m.clip.position = CGPointMake(cx0, cy0);
  m.clip.bounds = CGRectMake(0, 0, cx1 - cx0, cy1 - cy0);
  m.turn.bounds = CGRectMake(0, 0, w, h);
  m.turn.anchorPoint = CGPointMake((px - x) / w, (py - y) / h);
  m.turn.position = CGPointMake(px - cx0, py - cy0);
  if (![m.turn animationForKey:MB_SPIN_ANIM_KEY] || m.period != period || m.clockwise != (clockwise != 0)) {
    m.period = period;
    m.clockwise = clockwise != 0;
    mb_spin_animate(m.turn, period, m.clockwise);
  }
  // (in the order the frame said them, as it drew them: a later one over an earlier)
  if (set.root.sublayers.lastObject != m.clip) {
    [m.clip removeFromSuperlayer];
    [set.root addSublayer:m.clip];
  }
  [CATransaction commit];
  [set.said addObject:k];
  return 1;
}

// The frame's marks said: those it did not say let go of.
static void mb_spin_end(MBSpinSet *set) {
  if (!set) return;
  NSMutableArray<NSNumber *> *gone = [NSMutableArray new];
  for (NSNumber *k in set.marks)
    if (![set.said containsObject:k]) [gone addObject:k];
  if (gone.count == 0) return;
  [CATransaction begin];
  [CATransaction setDisableActions:YES];
  for (NSNumber *k in gone) {
    [set.marks[k].clip removeFromSuperlayer];
    [set.marks removeObjectForKey:k];
  }
  [CATransaction commit];
}

// All window `wid` showed let go of (it closed, was detached or cleared).
static void mb_spin_drop(int wid) {
  MBSpinSet *set = mb_spin_sets[@(wid)];
  if (!set) return;
  [CATransaction begin];
  [CATransaction setDisableActions:YES];
  [set.root removeFromSuperlayer];
  [CATransaction commit];
  [mb_spin_sets removeObjectForKey:@(wid)];
}

// How many marks window `wid` shows (for the tests).
__attribute__((unused)) static int mb_spin_count(int wid) {
  MBSpinSet *set = mb_spin_sets[@(wid)];
  return set ? (int)set.marks.count : 0;
}
