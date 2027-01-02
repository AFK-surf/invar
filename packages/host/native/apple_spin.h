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
// period` as the app's), so a mark handed over or taken back never jumps. Moving a CALayer every scrolling frame forces
// a synchronous Core Animation transaction that stalls the async Metal present queue, so a mark whose geometry (rect,
// pivot or clip) changes falls back to the renderer immediately (atomic swap on the first frame, zero transactions on
// subsequent moving frames) and promotes back to a CALayer once its geometry stays unchanged for MB_SPIN_SETTLE_SEC.
// Inside a host frame (mb_spin_frame_begin/end), declarations are staged per-frame on a stack and committed to CALayers
// in one shot once mb_spin_on_present(wid, 1) confirms the Metal frame presented; a failed present leaves CALayers and
// root attachment untouched and retains the target list only when it differs from live layers so the next successful
// present delivers it even if the app stops calling begin/end. Outside a host frame, declarations apply immediately.
// What a frame does not say again is let go of (mb_spin_end), and all a window had as it closes, is detached or cleared.

#import <Foundation/Foundation.h>
#import <QuartzCore/QuartzCore.h>
#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

// Returns 1 on success, 0 on general failure, or -1 if the renderer queue drain timed out.
int32_t mb_render_spin_pixels(const float *inst, int32_t count, int32_t pw, int32_t ph, double scale, uint8_t *bgra);
uint64_t mb_render_spin_atlas_epoch(void);
int32_t mb_render_spin_ready(const float *inst, int32_t count);

// The most pictures kept, and the longest side of one (pixels).
#define MB_SPIN_KEPT 64
#define MB_SPIN_MOST_PX 1024
#define MB_SPIN_ANIM_KEY @"invar.spin"
// (the numbers of an instance, as the renderer's MB_INST)
#define MB_SPIN_INST 64
// How long a mark's geometry must stay unchanged after moving before promoting back to a CALayer (seconds).
#define MB_SPIN_SETTLE_SEC 0.25

// Monotonic clock source (overridable in tests).
static double (*mb_spin_now_fn)(void);
static double mb_spin_now(void) { return mb_spin_now_fn ? mb_spin_now_fn() : CACurrentMediaTime(); }

// Last geometry seen for a key and when it last moved.
@interface MBSpinGeo : NSObject {
@public
  double x, y, w, h, px, py, cx0, cy0, cx1, cy1;
  double movedAt;
  BOOL hasMoved;
}
@end
@implementation MBSpinGeo
@end

// One mark shown: its layers and what they were made of.
@interface MBSpinMark : NSObject
@property(nonatomic, strong) CALayer *clip;
@property(nonatomic, strong) CALayer *turn;
@property(nonatomic) int64_t drawn;
@property(nonatomic) uint64_t epoch;
@property(nonatomic) int32_t pw, ph;
@property(nonatomic) int gamut_p3;
@property(nonatomic) double period;
@property(nonatomic) int clockwise;
@end
@implementation MBSpinMark
@end

// Staged target specification for a single spinner mark within a host frame.
@interface MBSpinWant : NSObject {
@public
  NSNumber *key;
  int64_t hash;
  uint64_t epoch;
  int32_t pw, ph;
  int gamut_p3;
  int clockwise;
  double x, y, w, h, px, py, cx0, cy0, cx1, cy1, period, scale;
  CGImageRef image; // +1 retained
}
@end
@implementation MBSpinWant
- (void)dealloc {
  if (image) CGImageRelease(image);
}
@end

// A window's marks.
@interface MBSpinSet : NSObject
@property(nonatomic, strong) CALayer *root;
@property(nonatomic, weak) CALayer *pendingParent;
@property(nonatomic, strong) NSMutableDictionary<NSNumber *, MBSpinMark *> *marks;
@property(nonatomic, strong) NSMutableOrderedSet<CALayer *> *order; // clips declared this frame, back to front
@property(nonatomic, strong) NSMutableDictionary<NSNumber *, MBSpinGeo *> *geos;
@property(nonatomic, strong) NSMutableSet<NSNumber *> *seen; // keys put this frame (including fallbacks)
@property(nonatomic, strong) NSMutableArray<MBSpinWant *> *deferredWants;
@property(nonatomic, strong) NSMutableDictionary<NSNumber *, MBSpinGeo *> *deferredGeos;
@end
@implementation MBSpinSet
@end

// Per-frame staging kept on a stack so nested frames (even for the same wid) stay completely isolated.
@interface MBSpinStaging : NSObject
@property(nonatomic, strong) MBSpinSet *set;
@property(nonatomic, strong) NSMutableArray<MBSpinWant *> *wants;
@property(nonatomic, strong) NSMutableOrderedSet<NSNumber *> *wantKeys;
@property(nonatomic, strong) NSMutableDictionary<NSNumber *, MBSpinGeo *> *nextGeos;
@property(nonatomic, strong) NSMutableSet<NSNumber *> *seen;
@property(nonatomic) BOOL began;
@property(nonatomic) BOOL ended;
@end
@implementation MBSpinStaging
@end

// A picture kept: what drew it, the picture.
typedef struct {
  int64_t hash;
  uint64_t epoch;
  int32_t pw, ph;
  int gamut_p3;
  CGImageRef image;
} MBSpinPic;

static MBSpinPic mb_spin_pics[MB_SPIN_KEPT];
static int mb_spin_npics;
// (for the tests: pictures drawn, and found kept)
static int mb_spin_drawn, mb_spin_found;
static NSMutableDictionary<NSNumber *, MBSpinSet *> *mb_spin_sets;
static NSMutableArray<MBSpinStaging *> *mb_spin_stage_stack;

// A frame may re-enter the host (even for the same window). Save the caller's state on
// its stack. Open the transaction lazily once mb_spin_tx_dirty or commit finds a live diff,
// and keep it open through Metal presentation. A frame with no present still balances it.
typedef struct {
  int wid;
  BOOL active, txChanged, presentAttempted, pixelsTimedOut;
} MBSpinFrame;
static MBSpinFrame mb_spin_frame;

static void mb_spin_change(void);
static void mb_spin_changed(void);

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

// The picture of what `hash` names (drawn with the atlases at `epoch` and gamut `gamut_p3`), `pw` by `ph`,
// in colour space `cs`: kept, else drawn (and kept, the least recently used let go of).
// Cross-gamut (sRGB vs Display P3) never reuses or retags cached pixels; it re-renders in the target gamut.
// +1 retained, NULL where it could not be drawn (or skipped after a frame-wide drain timeout).
static CGImageRef mb_spin_picture(int64_t hash, uint64_t epoch, int32_t pw, int32_t ph, double scale, const float *inst,
                                  int32_t count, CGColorSpaceRef cs, int gamut_p3) {
  gamut_p3 = gamut_p3 ? 1 : 0;
  for (int i = 0; i < mb_spin_npics; i++) {
    MBSpinPic p = mb_spin_pics[i];
    if (p.hash != hash || p.epoch != epoch || p.pw != pw || p.ph != ph || p.gamut_p3 != gamut_p3) continue;
    // (most recently used first)
    memmove(&mb_spin_pics[1], &mb_spin_pics[0], (size_t)i * sizeof(MBSpinPic));
    // (same gamut on a screen with another display profile: the same pixels, tagged anew)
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
  if (mb_spin_frame.active && mb_spin_frame.pixelsTimedOut) return NULL;
  if (pw <= 0 || ph <= 0 || pw > MB_SPIN_MOST_PX || ph > MB_SPIN_MOST_PX) return NULL;
  size_t bpr = (size_t)pw * 4u;
  CFMutableDataRef data = CFDataCreateMutable(NULL, (CFIndex)(bpr * (size_t)ph));
  if (!data) return NULL;
  CFDataSetLength(data, (CFIndex)(bpr * (size_t)ph));
  int32_t rc = mb_render_spin_pixels(inst, count, pw, ph, scale, CFDataGetMutableBytePtr(data));
  if (rc <= 0) {
    if (rc < 0 && mb_spin_frame.active) mb_spin_frame.pixelsTimedOut = YES;
    CFRelease(data);
    return NULL;
  }
  mb_spin_drawn++;
  CGDataProviderRef dp = CGDataProviderCreateWithCFData(data);
  CFRelease(data);
  CGColorSpaceRef own = cs ? NULL : CGColorSpaceCreateWithName(gamut_p3 ? kCGColorSpaceDisplayP3 : kCGColorSpaceSRGB);
  CGImageRef img = dp ? CGImageCreate((size_t)pw, (size_t)ph, 8, 32, bpr, cs ? cs : own,
                                      kCGImageAlphaPremultipliedFirst | kCGBitmapByteOrder32Little, dp, NULL, false,
                                      kCGRenderingIntentDefault)
                      : NULL;
  if (own) CGColorSpaceRelease(own);
  if (dp) CGDataProviderRelease(dp);
  if (!img) return NULL;
  if (mb_spin_npics == MB_SPIN_KEPT) CGImageRelease(mb_spin_pics[--mb_spin_npics].image);
  memmove(&mb_spin_pics[1], &mb_spin_pics[0], (size_t)mb_spin_npics * sizeof(MBSpinPic));
  mb_spin_pics[0] = (MBSpinPic){hash, epoch, pw, ph, gamut_p3, CGImageRetain(img)};
  mb_spin_npics++;
  return img;
}

static void mb_spin_reorder(MBSpinSet *set) {
  NSArray<CALayer *> *actual = set.root.sublayers;
  NSArray<CALayer *> *wanted = set.order.array;
  if (!wanted.count || [wanted isEqualToArray:actual]) return;

  // Keep the longest common subsequence attached. Place each moved layer just before its
  // already ordered successor, working back from the top of the stack.
  NSOrderedCollectionDifference *diff = [wanted differenceFromArray:actual];
  mb_spin_change();
  for (NSOrderedCollectionChange *move in diff.insertions.reverseObjectEnumerator) {
    NSUInteger next = move.index + 1;
    NSUInteger index = next == wanted.count ? wanted.count : [set.root.sublayers indexOfObjectIdenticalTo:wanted[next]];
    [set.root insertSublayer:wanted[move.index] atIndex:(unsigned)index];
  }
  mb_spin_changed();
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

static MBSpinStaging *mb_spin_cur_stage(void) {
  return (mb_spin_frame.active && mb_spin_stage_stack.count) ? mb_spin_stage_stack.lastObject : nil;
}

static void mb_spin_stage_remove(MBSpinStaging *st, NSNumber *key) {
  if (!st || !st.wantKeys || ![st.wantKeys containsObject:key]) return;
  NSUInteger idx = [st.wantKeys indexOfObject:key];
  if (idx != NSNotFound) {
    [st.wantKeys removeObjectAtIndex:idx];
    [st.wants removeObjectAtIndex:idx];
  }
}

static void mb_spin_stage_ensure(MBSpinStaging *st, MBSpinSet *set) {
  if (!st) return;
  if (!st.wants) st.wants = [NSMutableArray new];
  if (!st.wantKeys) st.wantKeys = [NSMutableOrderedSet new];
  if (!st.seen) st.seen = [NSMutableSet new];
  if (!st.nextGeos) st.nextGeos = set.geos ? [set.geos mutableCopy] : [NSMutableDictionary new];
  if (!st.set) st.set = set;
}

static void mb_spin_attach_root(MBSpinSet *set, CALayer *parent) {
  if (!set || !parent || set.root.superlayer == parent) return;
  mb_spin_change();
  if (set.root.superlayer) {
    [set.root removeFromSuperlayer];
    set.root.geometryFlipped = NO;
  }
  [parent addSublayer:set.root];
#if TARGET_OS_OSX
  // (y down, as a flipped view's layer has it: AppKit flips a flipped view's own; a layer not flipped flipped here)
  if (!set.root.contentsAreFlipped) set.root.geometryFlipped = YES;
#endif
  mb_spin_changed();
}

static BOOL mb_spin_mark_apply(MBSpinSet *set, NSNumber *k, MBSpinMark *m, BOOL fresh, CGImageRef img, int64_t hash,
                               uint64_t epoch, int32_t pw, int32_t ph, int gamut_p3, double x, double y, double w,
                               double h, double px, double py, double cx0, double cy0, double cx1, double cy1,
                               double period, int clockwise, double scale, CGRect whole, BOOL *mutated) {
  CGRect clipBounds = CGRectMake(0, 0, cx1 - cx0, cy1 - cy0);
  CGPoint clipPosition = CGPointMake(cx0, cy0);
  CGRect turnBounds = CGRectMake(0, 0, w, h);
  CGPoint anchor = CGPointMake((px - x) / w, (py - y) / h);
  CGPoint turnPosition = CGPointMake(px - cx0, py - cy0);
  BOOL rootChanged = !CGRectEqualToRect(set.root.frame, whole);
  BOOL imgChanged = img != NULL && (img != (__bridge CGImageRef)m.turn.contents || m.drawn != hash ||
                                    m.epoch != epoch || m.pw != pw || m.ph != ph || m.gamut_p3 != gamut_p3);
  BOOL scaleChanged = m.turn.contentsScale != scale;
  BOOL clipResized = !CGRectEqualToRect(m.clip.bounds, clipBounds);
  BOOL clipMoved = !CGPointEqualToPoint(m.clip.position, clipPosition);
  BOOL turnResized = !CGRectEqualToRect(m.turn.bounds, turnBounds);
  BOOL pivotChanged = !CGPointEqualToPoint(m.turn.anchorPoint, anchor);
  BOOL turnMoved = !CGPointEqualToPoint(m.turn.position, turnPosition);
  BOOL needsAnim =
      ![m.turn animationForKey:MB_SPIN_ANIM_KEY] || m.period != period || m.clockwise != (clockwise != 0);
  if (!fresh && !imgChanged && !rootChanged && !scaleChanged && !clipResized && !clipMoved && !turnResized &&
      !pivotChanged && !turnMoved && !needsAnim)
    return NO;
  if (!*mutated) {
    mb_spin_change();
    *mutated = YES;
  }
  if (rootChanged) set.root.frame = whole;
  if (fresh) {
    m.clip.masksToBounds = YES;
    m.clip.anchorPoint = CGPointZero;
    m.turn.contentsGravity = kCAGravityResize;
    [m.clip addSublayer:m.turn];
    [set.root addSublayer:m.clip];
    set.marks[k] = m;
  }
  if (imgChanged) {
    m.turn.contents = (__bridge id)img;
    m.drawn = hash;
    m.epoch = epoch;
    m.pw = pw;
    m.ph = ph;
    m.gamut_p3 = gamut_p3;
  }
  if (scaleChanged) m.turn.contentsScale = scale;
  if (clipMoved) m.clip.position = clipPosition;
  if (clipResized) m.clip.bounds = clipBounds;
  if (turnResized) m.turn.bounds = turnBounds;
  if (pivotChanged) m.turn.anchorPoint = anchor;
  if (turnMoved) m.turn.position = turnPosition;
  if (needsAnim) {
    m.period = period;
    m.clockwise = clockwise != 0;
    mb_spin_animate(m.turn, period, m.clockwise);
  }
  return YES;
}

static BOOL mb_spin_wants_differ_from_live(MBSpinSet *set, NSArray<MBSpinWant *> *wants) {
  if (!set) return NO;
  NSUInteger count = wants ? wants.count : 0;
  CALayer *parent = set.pendingParent ?: set.root.superlayer;
  if (count > 0 && parent && set.root.superlayer != parent) return YES;
  if (set.marks.count != count) return YES;
  CGRect whole = parent ? parent.bounds : CGRectZero;
  if (count > 0 && !CGRectEqualToRect(set.root.frame, whole)) return YES;
  NSArray<CALayer *> *actual = set.root.sublayers;
  if (count > 0 && actual.count != count) return YES;
  for (NSUInteger i = 0; i < count; i++) {
    MBSpinWant *wt = wants[i];
    MBSpinMark *m = set.marks[wt->key];
    if (!m || actual[i] != m.clip) return YES;
    CGImageRef shown = (__bridge CGImageRef)m.turn.contents;
    if (m.drawn != wt->hash || m.epoch != wt->epoch || m.pw != wt->pw || m.ph != wt->ph || m.gamut_p3 != wt->gamut_p3)
      return YES;
    if (wt->image && wt->image != shown) return YES;
    if (m.turn.contentsScale != wt->scale) return YES;
    if (!CGRectEqualToRect(m.clip.bounds, CGRectMake(0, 0, wt->cx1 - wt->cx0, wt->cy1 - wt->cy0))) return YES;
    if (!CGPointEqualToPoint(m.clip.position, CGPointMake(wt->cx0, wt->cy0))) return YES;
    if (!CGRectEqualToRect(m.turn.bounds, CGRectMake(0, 0, wt->w, wt->h))) return YES;
    if (!CGPointEqualToPoint(m.turn.anchorPoint, CGPointMake((wt->px - wt->x) / wt->w, (wt->py - wt->y) / wt->h)))
      return YES;
    if (!CGPointEqualToPoint(m.turn.position, CGPointMake(wt->px - wt->cx0, wt->py - wt->cy0))) return YES;
    if (![m.turn animationForKey:MB_SPIN_ANIM_KEY] || m.period != wt->period || m.clockwise != (wt->clockwise != 0))
      return YES;
  }
  return NO;
}

static void mb_spin_commit_set(MBSpinSet *set, NSArray<MBSpinWant *> *wants,
                               NSMutableDictionary<NSNumber *, MBSpinGeo *> *nextGeos) {
  if (!set) return;
  NSArray<MBSpinWant *> *target = wants ?: @[];
  NSMutableDictionary<NSNumber *, MBSpinGeo *> *geos = nextGeos ? [nextGeos mutableCopy] : [NSMutableDictionary new];
  set.deferredWants = nil;
  set.deferredGeos = nil;
  set.geos = geos;
  NSUInteger count = target.count;
  CALayer *parent = set.pendingParent;
  if (parent && (count > 0 || set.root.superlayer != nil) && set.root.superlayer != parent)
    mb_spin_attach_root(set, parent);
  NSMutableOrderedSet<CALayer *> *newOrder = [NSMutableOrderedSet orderedSetWithCapacity:count];
  NSMutableSet<NSNumber *> *keptKeys = [NSMutableSet setWithCapacity:count];
  CGRect whole = set.root.superlayer ? set.root.superlayer.bounds : CGRectZero;
  BOOL mutated = NO;

  for (NSUInteger i = 0; i < count; i++) {
    MBSpinWant *wt = target[i];
    MBSpinMark *m = set.marks[wt->key];
    BOOL fresh = !m;
    if (fresh) {
      m = [MBSpinMark new];
      m.clip = [CALayer layer];
      m.turn = [CALayer layer];
    }
    [keptKeys addObject:wt->key];
    [newOrder addObject:m.clip];
    mb_spin_mark_apply(set, wt->key, m, fresh, wt->image, wt->hash, wt->epoch, wt->pw, wt->ph, wt->gamut_p3, wt->x,
                       wt->y, wt->w, wt->h, wt->px, wt->py, wt->cx0, wt->cy0, wt->cx1, wt->cy1, wt->period,
                       wt->clockwise, wt->scale, whole, &mutated);
  }
  if (set.marks.count != keptKeys.count) {
    for (NSNumber *k in set.marks.allKeys) {
      if ([keptKeys containsObject:k]) continue;
      if (!mutated) {
        mb_spin_change();
        mutated = YES;
      }
      [set.marks[k].clip removeFromSuperlayer];
      [set.marks removeObjectForKey:k];
    }
  }
  if (mutated) mb_spin_changed();
  set.order = newOrder;
  mb_spin_reorder(set);
}

static void mb_spin_on_present(int wid, int presented) {
  MBSpinSet *set = mb_spin_sets[@(wid)];
  if (mb_spin_frame.active && mb_spin_frame.wid == wid) {
    mb_spin_frame.presentAttempted = YES;
    MBSpinStaging *st = mb_spin_cur_stage();
    if (presented) {
      if (st && st.ended && st.set && mb_spin_sets[@(wid)] == st.set) {
        mb_spin_commit_set(st.set, st.wants, st.nextGeos);
      } else if (set && set.deferredWants) {
        mb_spin_commit_set(set, set.deferredWants, set.deferredGeos);
      }
    } else if (st && st.ended && st.set && mb_spin_sets[@(wid)] == st.set) {
      if (mb_spin_wants_differ_from_live(st.set, st.wants)) {
        st.set.deferredWants = st.wants ?: [NSMutableArray new];
        st.set.deferredGeos = st.nextGeos ?: [NSMutableDictionary new];
      } else {
        st.set.geos = st.nextGeos ? [st.nextGeos mutableCopy] : [NSMutableDictionary new];
        st.set.deferredWants = nil;
        st.set.deferredGeos = nil;
      }
    }
    return;
  }
  if (presented && set && set.deferredWants) mb_spin_commit_set(set, set.deferredWants, set.deferredGeos);
}

static MBSpinFrame mb_spin_frame_begin(int wid) {
  if (!mb_spin_stage_stack) mb_spin_stage_stack = [NSMutableArray new];
  MBSpinFrame outer = mb_spin_frame;
  [mb_spin_stage_stack addObject:[MBSpinStaging new]];
  mb_spin_frame = (MBSpinFrame){.wid = wid, .active = YES};
  return outer;
}

static BOOL mb_spin_tx_dirty(int wid) {
  MBSpinSet *set = mb_spin_sets[@(wid)];
  if (!set) return NO;
  NSArray<MBSpinWant *> *target = nil;
  if (mb_spin_frame.active && mb_spin_frame.wid == wid) {
    MBSpinStaging *st = mb_spin_cur_stage();
    if (st && st.ended && st.set == set) target = st.wants;
  }
  if (!target) target = set.deferredWants;
  if (!target || !mb_spin_wants_differ_from_live(set, target)) return NO;
  if (mb_spin_frame.active && mb_spin_frame.wid == wid) mb_spin_change();
  return YES;
}

static void mb_spin_frame_end(MBSpinFrame outer) {
  MBSpinStaging *st = mb_spin_cur_stage();
  if (mb_spin_frame.active && !mb_spin_frame.presentAttempted && st && st.ended && st.set &&
      mb_spin_sets[@(mb_spin_frame.wid)] == st.set) {
    mb_spin_commit_set(st.set, st.wants, st.nextGeos);
  }
  if (mb_spin_stage_stack.count) [mb_spin_stage_stack removeLastObject];
  BOOL commit = mb_spin_frame.txChanged;
  mb_spin_frame = outer;
  if (commit) [CATransaction commit];
}

static void mb_spin_change(void) {
  if (mb_spin_frame.txChanged) return;
  [CATransaction begin];
  [CATransaction setDisableActions:YES];
  mb_spin_frame.txChanged = mb_spin_frame.active;
}

// Standalone layer operations outside the host frame have no drawable to wait for.
static void mb_spin_changed(void) {
  if (!mb_spin_frame.active) [CATransaction commit];
}

// Window `wid`'s marks, over `parent` (its view's layer), made where it had none (NULL where neither).
static MBSpinSet *mb_spin_set(int wid, CALayer *parent) {
  if (!mb_spin_sets) mb_spin_sets = [NSMutableDictionary new];
  MBSpinSet *set = mb_spin_sets[@(wid)];
  if (!set && !parent) return nil;
  if (!set) {
    set = [MBSpinSet new];
    set.marks = [NSMutableDictionary new];
    set.order = [NSMutableOrderedSet new];
    set.geos = [NSMutableDictionary new];
    set.seen = [NSMutableSet new];
    CALayer *root = [CALayer layer];
    root.anchorPoint = CGPointZero;
    root.masksToBounds = NO;
    // (over everything of the view's own)
    root.zPosition = 10000.0;
    root.actions = @{@"sublayers" : [NSNull null], @"position" : [NSNull null], @"bounds" : [NSNull null]};
    set.root = root;
    mb_spin_sets[@(wid)] = set;
  }
  if (parent) {
    set.pendingParent = parent;
    if (!mb_spin_frame.active) mb_spin_attach_root(set, parent);
  }
  return set;
}

// The frame's marks begin to be said.
static void mb_spin_begin(MBSpinSet *set) {
  MBSpinStaging *st = mb_spin_cur_stage();
  if (st) {
    st.set = set;
    st.wants = [NSMutableArray new];
    st.wantKeys = [NSMutableOrderedSet new];
    st.seen = [NSMutableSet new];
    st.nextGeos = (set && set.geos) ? [set.geos mutableCopy] : [NSMutableDictionary new];
    st.began = YES;
    st.ended = NO;
    return;
  }
  [set.order removeAllObjects];
  [set.seen removeAllObjects];
}

// The app will draw this key instead, even if it was already handed over earlier this frame.
static int mb_spin_fallback(MBSpinSet *set, NSNumber *key) {
  MBSpinStaging *st = mb_spin_cur_stage();
  if (st) {
    mb_spin_stage_remove(st, key);
    return 0;
  }
  MBSpinMark *m = set.marks[key];
  if (m) {
    mb_spin_change();
    [m.clip removeFromSuperlayer];
    mb_spin_changed();
    [set.order removeObject:m.clip];
    [set.marks removeObjectForKey:key];
  }
  return 0;
}

// Mark `key` shown this frame (geo: x y w h of its picture, px py its pivot, cx0 cy0 cx1 cy1 its clip, all in the
// window's points; period ms; scale), its picture of `count` instances: whether it is (else the app draws it).
static int mb_spin_put(MBSpinSet *set, int32_t key, int64_t hash, const double *geo, int clockwise, const float *inst,
                       int32_t count, CGColorSpaceRef cs, int gamut_p3) {
  gamut_p3 = gamut_p3 ? 1 : 0;
  if (!set) return 0;
  MBSpinStaging *st = mb_spin_cur_stage();
  if (st) mb_spin_stage_ensure(st, set);
  NSMutableDictionary<NSNumber *, MBSpinGeo *> *geos = st ? st.nextGeos : set.geos;
  NSMutableSet<NSNumber *> *seen = st ? st.seen : set.seen;
  NSNumber *k = @(key);
  if (!geo || !inst || count <= 0) {
    [geos removeObjectForKey:k];
    [seen removeObject:k];
    return mb_spin_fallback(set, k);
  }
  double x = geo[0], y = geo[1], w = geo[2], h = geo[3], px = geo[4], py = geo[5];
  double cx0 = geo[6], cy0 = geo[7], cx1 = geo[8], cy1 = geo[9], period = geo[10], scale = geo[11];
  if (!(w > 0) || !(h > 0) || !(period > 0) || !(scale > 0) || !(cx1 > cx0) || !(cy1 > cy0)) {
    [geos removeObjectForKey:k];
    [seen removeObject:k];
    return mb_spin_fallback(set, k);
  }
  double now = mb_spin_now();
  [seen addObject:k];
  MBSpinGeo *prev = geos[k];
  if (!prev) {
    MBSpinGeo *g = [MBSpinGeo new];
    g->x = x;
    g->y = y;
    g->w = w;
    g->h = h;
    g->px = px;
    g->py = py;
    g->cx0 = cx0;
    g->cy0 = cy0;
    g->cx1 = cx1;
    g->cy1 = cy1;
    g->movedAt = now;
    g->hasMoved = NO;
    geos[k] = g;
  } else {
    BOOL geoChanged = (prev->x != x || prev->y != y || prev->w != w || prev->h != h || prev->px != px ||
                       prev->py != py || prev->cx0 != cx0 || prev->cy0 != cy0 || prev->cx1 != cx1 || prev->cy1 != cy1);
    if (geoChanged) {
      MBSpinGeo *g = [MBSpinGeo new];
      g->x = x;
      g->y = y;
      g->w = w;
      g->h = h;
      g->px = px;
      g->py = py;
      g->cx0 = cx0;
      g->cy0 = cy0;
      g->cx1 = cx1;
      g->cy1 = cy1;
      g->movedAt = now;
      g->hasMoved = YES;
      geos[k] = g;
      return mb_spin_fallback(set, k);
    }
    if (prev->hasMoved && now - prev->movedAt < MB_SPIN_SETTLE_SEC) {
      return mb_spin_fallback(set, k);
    }
    if (prev->hasMoved) {
      MBSpinGeo *g = [MBSpinGeo new];
      g->x = prev->x;
      g->y = prev->y;
      g->w = prev->w;
      g->h = prev->h;
      g->px = prev->px;
      g->py = prev->py;
      g->cx0 = prev->cx0;
      g->cy0 = prev->cy0;
      g->cx1 = prev->cx1;
      g->cy1 = prev->cy1;
      g->movedAt = prev->movedAt;
      g->hasMoved = NO;
      geos[k] = g;
    }
  }
  int32_t pw = (int32_t)lround(w * scale), ph = (int32_t)lround(h * scale);
  MBSpinMark *m = set.marks[k];
  // (a picture's texture let go of, or not decoded: neither the mark showing it nor a picture kept of it shown again)
  if (!mb_render_spin_ready(inst, count)) return mb_spin_fallback(set, k);
  CGImageRef img = NULL;
  uint64_t epoch = mb_spin_epoch_of(inst, count);
  // (drawn anew where what it draws, the atlases it read, the gamut, or the colour space of the screen it is on changed)
  CGImageRef shown = m ? (__bridge CGImageRef)m.turn.contents : NULL;
  int recolour = cs && shown && !CFEqual(CGImageGetColorSpace(shown), cs);
  if (!m || m.drawn != hash || m.epoch != epoch || m.pw != pw || m.ph != ph || m.gamut_p3 != gamut_p3 || recolour) {
    img = mb_spin_picture(hash, epoch, pw, ph, scale, inst, count, cs, gamut_p3);
    if (!img) return mb_spin_fallback(set, k);
  }
  if (st) {
    MBSpinWant *wt = [MBSpinWant new];
    wt->key = k;
    wt->hash = hash;
    wt->epoch = epoch;
    wt->pw = pw;
    wt->ph = ph;
    wt->gamut_p3 = gamut_p3;
    wt->clockwise = clockwise != 0;
    wt->x = x;
    wt->y = y;
    wt->w = w;
    wt->h = h;
    wt->px = px;
    wt->py = py;
    wt->cx0 = cx0;
    wt->cy0 = cy0;
    wt->cx1 = cx1;
    wt->cy1 = cy1;
    wt->period = period;
    wt->scale = scale;
    wt->image = img ? img : CGImageRetain(shown);
    mb_spin_stage_remove(st, k);
    [st.wantKeys addObject:k];
    [st.wants addObject:wt];
    return 1;
  }

  BOOL fresh = !m;
  if (fresh) {
    m = [MBSpinMark new];
    m.clip = [CALayer layer];
    m.turn = [CALayer layer];
  }
  if ([set.order containsObject:m.clip]) [set.order removeObject:m.clip];
  [set.order addObject:m.clip];
  CGRect whole = set.root.superlayer ? set.root.superlayer.bounds : CGRectZero;
  BOOL mutated = NO;
  mb_spin_mark_apply(set, k, m, fresh, img, hash, epoch, pw, ph, gamut_p3, x, y, w, h, px, py, cx0, cy0, cx1, cy1,
                     period, clockwise, scale, whole, &mutated);
  if (img) CGImageRelease(img);
  if (mutated) mb_spin_changed();
  return 1;
}

// The frame's marks said: those it did not say let go of.
static void mb_spin_end(MBSpinSet *set) {
  if (!set) return;
  MBSpinStaging *st = mb_spin_cur_stage();
  if (st) {
    if (st.began && st.set == set) {
      if (st.nextGeos.count != st.seen.count) {
        for (NSNumber *k in st.nextGeos.allKeys) {
          if (![st.seen containsObject:k]) [st.nextGeos removeObjectForKey:k];
        }
      }
      st.ended = YES;
    }
    return;
  }
  if (set.geos.count != set.seen.count) {
    for (NSNumber *k in set.geos.allKeys) {
      if (![set.seen containsObject:k]) [set.geos removeObjectForKey:k];
    }
  }
  if (set.marks.count != set.order.count) {
    mb_spin_change();
    for (NSNumber *k in set.marks.allKeys) {
      MBSpinMark *m = set.marks[k];
      CALayer *clip = m.clip;
      if ([set.order containsObject:clip]) continue;
      [clip removeFromSuperlayer];
      [set.marks removeObjectForKey:k];
    }
    mb_spin_changed();
  }
  mb_spin_reorder(set);
}

// All window `wid` showed let go of (it closed, was detached or cleared).
__attribute__((unused)) static void mb_spin_drop(int wid) {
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
