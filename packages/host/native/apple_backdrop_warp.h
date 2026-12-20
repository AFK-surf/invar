// Shared macOS compositor-backed desktop backdrop mesh warp (AppKit + QuartzCore only, zero Metal).
// Included by both `packages/host/native/mac_app.m` (standalone host) and
// `packages/host_remote/native/remote.m` (embedded remote host).
//
// Host includers must define a unique `MB_BW_CLASS_PREFIX` (e.g. `MBHost` or `MBRemote`) so ObjC
// runtime class names and CABackdropLayer group names do not collide if both images are loaded into
// one process, and provide:
//   static NSWindow *mb_bw_host_window(int32_t wid);

#ifndef INVAR_APPLE_BACKDROP_WARP_H
#define INVAR_APPLE_BACKDROP_WARP_H

#import <AppKit/AppKit.h>
#import <QuartzCore/QuartzCore.h>
#import <objc/message.h>
#import <objc/runtime.h>
#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "apple_overlay_panel.h"

#ifndef MB_BW_CLASS_PREFIX
#define MB_BW_CLASS_PREFIX MBHost
#endif
#define MB_BW_PASTE2(a, b) a##b
#define MB_BW_PASTE(a, b) MB_BW_PASTE2(a, b)
#define MB_BW_STR2(x) #x
#define MB_BW_STR(x) MB_BW_STR2(x)
#define MB_BW_PANEL_CLS MB_BW_PASTE(MB_BW_CLASS_PREFIX, BackdropWarpPanel)
#define MB_BW_VIEW_CLS  MB_BW_PASTE(MB_BW_CLASS_PREFIX, BackdropWarpHostView)
#define MB_BW_SLOT_CLS  MB_BW_PASTE(MB_BW_CLASS_PREFIX, BackdropWarpSlot)
#define MB_BW_DELEGATE_CLS MB_BW_PASTE(MB_BW_CLASS_PREFIX, BackdropWarpAnimDelegate)

enum {
  MB_BW_MAX_GRID = 256,
  MB_BW_MAX_FRAMES = 1024,
  MB_BW_MAX_TOTAL_VERTS = 1000000,
};

#define MB_BW_HIDE_EPS (1.0 / 512.0)

typedef struct {
  CGPoint from;
  struct {
    CGFloat x, y, z;
  } to;
} MBBWMeshVertex;

typedef struct {
  unsigned int indices[4];
  float w[4];
} MBBWMeshFace;

@interface MB_BW_PANEL_CLS : NSPanel
@end
@implementation MB_BW_PANEL_CLS
- (BOOL)canBecomeKeyWindow { return NO; }
- (BOOL)canBecomeMainWindow { return NO; }
@end

@interface MB_BW_VIEW_CLS : NSView
@end
@implementation MB_BW_VIEW_CLS
- (NSView *)hitTest:(NSPoint)point {
  (void)point;
  return nil;
}
@end

@interface MB_BW_SLOT_CLS : NSObject {
 @public
  int32_t handle;
  int32_t wid;
  int32_t cols;
  int32_t rows;
  double sampleScale;
  uint64_t hideGen;
  BOOL hasChroma;
}
@property(nonatomic, strong) MB_BW_PANEL_CLS *panel;
@property(nonatomic, strong) MB_BW_VIEW_CLS *hostView;
@property(nonatomic, strong) CATransformLayer *container;
@property(nonatomic, strong) CALayer *backdrop;
@property(nonatomic, strong) CALayer *dimLayer;
@end
@implementation MB_BW_SLOT_CLS
@end

@interface MB_BW_DELEGATE_CLS : NSObject <CAAnimationDelegate> {
 @public
  __weak MB_BW_SLOT_CLS *slot;
  uint64_t gen;
  BOOL hideBackdrop;
  BOOL hideDim;
}
@end
@implementation MB_BW_DELEGATE_CLS
- (void)animationDidStop:(CAAnimation *)anim finished:(BOOL)flag {
  (void)anim;
  MB_BW_SLOT_CLS *s = slot;
  if (!s || !flag || s->hideGen != gen) return;
  if (hideBackdrop) s.backdrop.hidden = YES;
  if (hideDim) s.dimLayer.hidden = YES;
  [CATransaction flush];
}
@end

static Class mb_bw_backdrop_cls = Nil;
static Class mb_bw_mesh_cls = Nil;
static Class mb_bw_filter_cls = Nil;
static int mb_bw_cap_state = -1;
static BOOL mb_bw_force_missing_for_test = NO;
static uint64_t mb_bw_group_seq = 0;
static int32_t mb_bw_next_handle = 1;
static NSMutableDictionary<NSNumber *, MB_BW_SLOT_CLS *> *mb_bw_slots = nil;

static Class mb_bw_lookup_class(NSString *name) {
  if (mb_bw_force_missing_for_test) return Nil;
  return NSClassFromString(name);
}

static NSDictionary<NSString *, id<CAAction>> *mb_bw_no_actions(void) {
  static NSDictionary<NSString *, id<CAAction>> *acts = nil;
  if (!acts) {
    NSNull *n = [NSNull null];
    acts = @{
      @"bounds": n,
      @"position": n,
      @"frame": n,
      @"opacity": n,
      @"meshTransform": n,
      @"filters": n,
      @"filters.gaussianBlur.inputRadius": n,
      @"filters.chromaticAberration.inputRedOffset": n,
      @"filters.chromaticAberration.inputGreenOffset": n,
      @"filters.chromaticAberration.inputBlueOffset": n,
      @"sublayers": n,
      @"hidden": n,
      @"backgroundColor": n,
    };
  }
  return acts;
}

static void mb_bw_probe_caps(void) {
  if (mb_bw_cap_state >= 0) return;
  mb_bw_backdrop_cls = mb_bw_lookup_class(@"CABackdropLayer");
  mb_bw_mesh_cls = mb_bw_lookup_class(@"CAMeshTransform");
  mb_bw_filter_cls = mb_bw_lookup_class(@"CAFilter");
  SEL meshSel = NSSelectorFromString(@"meshTransformWithVertexCount:vertices:faceCount:faces:depthNormalization:");
  SEL filtSel = NSSelectorFromString(@"filterWithType:");
  SEL hostSel = NSSelectorFromString(@"setCanHostLayersInWindowServer:");
  BOOL sigOk = NO;
  if (mb_bw_mesh_cls != Nil && [mb_bw_mesh_cls respondsToSelector:meshSel]) {
    Method m = class_getClassMethod(mb_bw_mesh_cls, meshSel);
    const char *enc = m ? method_getTypeEncoding(m) : NULL;
    if (enc && enc[0] == '@' &&
        strstr(enc, "CAMeshVertex={CGPoint=dd}") != NULL &&
        strstr(enc, "CAMeshFace=[4I][4f]") != NULL) {
      sigOk = YES;
    }
  }
  BOOL ok = mb_bw_backdrop_cls != Nil &&
            mb_bw_mesh_cls != Nil &&
            mb_bw_filter_cls != Nil &&
            sigOk &&
            [mb_bw_filter_cls respondsToSelector:filtSel] &&
            [NSPanel instancesRespondToSelector:hostSel] &&
            [mb_bw_backdrop_cls instancesRespondToSelector:NSSelectorFromString(@"setGroupName:")] &&
            [mb_bw_backdrop_cls instancesRespondToSelector:NSSelectorFromString(@"setWindowServerAware:")] &&
            [mb_bw_backdrop_cls instancesRespondToSelector:NSSelectorFromString(@"setAllowsGroupBlending:")] &&
            [mb_bw_backdrop_cls instancesRespondToSelector:NSSelectorFromString(@"setMeshTransform:")];
  mb_bw_cap_state = ok ? 1 : 0;
}

#ifdef MB_BACKDROP_WARP_TESTING
static void mb_backdrop_warp_set_force_missing_for_test(int missing) {
  mb_bw_force_missing_for_test = missing ? YES : NO;
  mb_bw_cap_state = -1;
}

static MB_BW_SLOT_CLS *mb_backdrop_warp_slot_for_test(int32_t handle) {
  return mb_bw_slots ? mb_bw_slots[@(handle)] : nil;
}
#endif

static double mb_bw_clamp01(double x) {
  if (!isfinite(x) || x < 0.0) return 0.0;
  if (x > 1.0) return 1.0;
  return x;
}

static double mb_bw_clamp_scale(double s) {
  if (!isfinite(s)) return 1.0;
  if (s < 0.25) return 0.25;
  if (s > 1.0) return 1.0;
  return s;
}

static double mb_bw_sanitize_blur(double x) {
  if (!isfinite(x) || x < 0.0) return 0.0;
  return x;
}

static BOOL mb_bw_valid_grid(int32_t cols, int32_t rows) {
  return cols >= 1 && cols <= MB_BW_MAX_GRID && rows >= 1 && rows <= MB_BW_MAX_GRID;
}

// Builds a CAMeshTransform in standard unflipped Core Animation unit coordinates (y-up, rows bottom-to-top,
// CCW quad winding). `src_uvs` uses the cross-platform top-left origin API convention (row 0 at top, v down);
// boundary conversion maps API row `r` <-> mesh row `rows - r` and `from.y = 1.0 - v`.
// Coordinates already inside [0, 1] (including exact 0 and 1) are preserved verbatim so identity is exact;
// out-of-range coordinates clamp to half a sampled backdrop texel inside [0, 1]
// (eps = 0.5 / (size * sample_scale)) so stretched edge quads sample the outermost opaque texel center.
static id mb_bw_make_mesh(
    int32_t cols, int32_t rows, const float *src_uvs, CGSize layer_size, double sample_scale) {
  if (!mb_bw_mesh_cls || !mb_bw_valid_grid(cols, rows)) return nil;
  size_t stride = (size_t)cols + 1;
  size_t vcount = stride * ((size_t)rows + 1);
  size_t fcount = (size_t)cols * (size_t)rows;
  MBBWMeshVertex *verts = (MBBWMeshVertex *)calloc(vcount, sizeof(MBBWMeshVertex));
  MBBWMeshFace *faces = (MBBWMeshFace *)calloc(fcount, sizeof(MBBWMeshFace));
  if (!verts || !faces) {
    free(verts);
    free(faces);
    return nil;
  }
  double sc = mb_bw_clamp_scale(sample_scale);
  double eps_x = 0.5 / fmax(2.0, (double)layer_size.width * sc);
  double eps_y = 0.5 / fmax(2.0, (double)layer_size.height * sc);
  double fc = (double)cols;
  double fr = (double)rows;
  for (int32_t mr = 0; mr <= rows; mr++) {
    double ty = (double)mr / fr;
    int32_t api_r = rows - mr;
    for (int32_t c = 0; c <= cols; c++) {
      size_t mesh_idx = (size_t)mr * stride + (size_t)c;
      size_t api_idx = (size_t)api_r * stride + (size_t)c;
      double tx = (double)c / fc;
      double fu = tx;
      double fv = ty;
      if (src_uvs) {
        float su = src_uvs[api_idx * 2];
        float sv = src_uvs[api_idx * 2 + 1];
        if (isfinite(su)) fu = (double)su;
        if (isfinite(sv)) fv = 1.0 - (double)sv;
      }
      if (fu < 0.0) fu = eps_x;
      else if (fu > 1.0) fu = 1.0 - eps_x;
      if (fv < 0.0) fv = eps_y;
      else if (fv > 1.0) fv = 1.0 - eps_y;
      verts[mesh_idx].from = CGPointMake((CGFloat)fu, (CGFloat)fv);
      verts[mesh_idx].to.x = (CGFloat)tx;
      verts[mesh_idx].to.y = (CGFloat)ty;
      verts[mesh_idx].to.z = 0.0;
    }
  }
  size_t fi = 0;
  for (int32_t mr = 0; mr < rows; mr++) {
    for (int32_t c = 0; c < cols; c++) {
      unsigned int corner = (unsigned int)((size_t)mr * stride + (size_t)c);
      faces[fi].indices[0] = corner;
      faces[fi].indices[1] = corner + 1;
      faces[fi].indices[2] = corner + (unsigned int)cols + 2;
      faces[fi].indices[3] = corner + (unsigned int)cols + 1;
      faces[fi].w[0] = 0.0f;
      faces[fi].w[1] = 0.0f;
      faces[fi].w[2] = 0.0f;
      faces[fi].w[3] = 0.0f;
      fi++;
    }
  }
  SEL meshSel = NSSelectorFromString(@"meshTransformWithVertexCount:vertices:faceCount:faces:depthNormalization:");
  id mesh = ((id (*)(id, SEL, size_t, const MBBWMeshVertex *, size_t, const MBBWMeshFace *, NSString *))objc_msgSend)(
      mb_bw_mesh_cls, meshSel, vcount, verts, fcount, faces, @"none");
  free(verts);
  free(faces);
  return mesh;
}

static id mb_bw_make_blur_filter(double radius) {
  SEL filtSel = NSSelectorFromString(@"filterWithType:");
  id f = ((id (*)(id, SEL, id))objc_msgSend)(mb_bw_filter_cls, filtSel, @"gaussianBlur");
  if (f) {
    [f setValue:@(radius) forKey:@"inputRadius"];
    [f setValue:@YES forKey:@"inputNormalizeEdges"];
  }
  return f;
}

static id mb_bw_make_chroma_filter(void) {
  SEL filtSel = NSSelectorFromString(@"filterWithType:");
  id f = ((id (*)(id, SEL, id))objc_msgSend)(mb_bw_filter_cls, filtSel, @"chromaticAberration");
  if (f) {
    NSValue *zero = [NSValue valueWithPoint:NSZeroPoint];
    [f setValue:zero forKey:@"inputRedOffset"];
    [f setValue:zero forKey:@"inputGreenOffset"];
    [f setValue:zero forKey:@"inputBlueOffset"];
    [f setValue:@YES forKey:@"inputExtendEdges"];
  }
  return f;
}

static NSValue *mb_bw_chroma_point(double dx, double dy) {
  double x = isfinite(dx) ? dx : 0.0;
  // Convert top-left logical points (+y down) to Core Animation y-up (+y up).
  double y = isfinite(dy) ? -dy : 0.0;
  return [NSValue valueWithPoint:NSMakePoint((CGFloat)x, (CGFloat)y)];
}

static BOOL mb_bw_setup_layers(MB_BW_SLOT_CLS *slot, CGRect bounds) {
  NSDictionary<NSString *, id<CAAction>> *noActs = mb_bw_no_actions();
  CATransformLayer *container = [CATransformLayer layer];
  container.frame = bounds;
  container.autoresizingMask = kCALayerWidthSizable | kCALayerHeightSizable;
  container.actions = noActs;

  CALayer *bd = [mb_bw_backdrop_cls layer];
  if (!bd) return NO;
  bd.frame = container.bounds;
  bd.autoresizingMask = kCALayerWidthSizable | kCALayerHeightSizable;
  bd.actions = noActs;
  NSString *groupName = [NSString stringWithFormat:@"invar.backdrop_warp.%s.%llu",
                                                   MB_BW_STR(MB_BW_CLASS_PREFIX), ++mb_bw_group_seq];
  [bd setValue:groupName forKey:@"groupName"];
  [bd setValue:@YES forKey:@"windowServerAware"];
  [bd setValue:@YES forKey:@"allowsGroupBlending"];
  if ([bd respondsToSelector:NSSelectorFromString(@"setScale:")]) {
    [bd setValue:@(slot->sampleScale) forKey:@"scale"];
  }
  id blur = mb_bw_make_blur_filter(0.0);
  if (blur) bd.filters = @[blur];
  id idMesh = mb_bw_make_mesh(slot->cols, slot->rows, NULL, bd.bounds.size, slot->sampleScale);
  if (idMesh) [bd setValue:idMesh forKey:@"meshTransform"];
  bd.opacity = 1.0f;

  CALayer *dim = [CALayer layer];
  dim.frame = container.bounds;
  dim.autoresizingMask = kCALayerWidthSizable | kCALayerHeightSizable;
  dim.actions = noActs;
  dim.backgroundColor = CGColorGetConstantColor(kCGColorBlack);
  dim.opacity = 0.0f;
  dim.hidden = YES;

  [container addSublayer:bd];
  [container addSublayer:dim];
  [slot.hostView.layer addSublayer:container];
  slot.container = container;
  slot.backdrop = bd;
  slot.dimLayer = dim;
  return YES;
}

static void mb_bw_remove_anims(MB_BW_SLOT_CLS *slot) {
  slot->hideGen++;
  [slot.backdrop removeAnimationForKey:@"mb.warp.mesh"];
  [slot.backdrop removeAnimationForKey:@"mb.warp.blur"];
  [slot.backdrop removeAnimationForKey:@"mb.warp.opacity"];
  if (slot->hasChroma) {
    [slot.backdrop removeAnimationForKey:@"mb.warp.chroma.r"];
    [slot.backdrop removeAnimationForKey:@"mb.warp.chroma.g"];
    [slot.backdrop removeAnimationForKey:@"mb.warp.chroma.b"];
  }
  [slot.dimLayer removeAnimationForKey:@"mb.warp.dim"];
}

#ifdef MB_BACKDROP_WARP_TESTING
static BOOL mb_bw_has_chroma_filter(CALayer *backdrop) {
  return backdrop && [backdrop valueForKeyPath:@"filters.chromaticAberration"] != nil;
}
#endif

static BOOL mb_bw_rgb_has_nonzero(const double *rgb, int32_t frame_count) {
  if (!rgb || frame_count < 1) return NO;
  size_t n = (size_t)frame_count * 6;
  for (size_t i = 0; i < n; i++) {
    double v = rgb[i];
    if (isfinite(v) && v != 0.0) return YES;
  }
  return NO;
}

int32_t mb_backdrop_warp_supported(void) {
  mb_bw_probe_caps();
  return mb_bw_cap_state == 1 ? 1 : 0;
}

int32_t mb_backdrop_warp_open_fullscreen(
    int32_t at_window, int32_t cols, int32_t rows, int32_t below_wid, double sample_scale) {
  if (![NSThread isMainThread]) return 0;
  if (!mb_backdrop_warp_supported() || !mb_bw_valid_grid(cols, rows)) return 0;
  NSWindow *anchor = mb_bw_host_window(at_window);
  if (!anchor) return 0;
  NSWindow *belowWin = nil;
  if (below_wid >= 0) {
    belowWin = mb_bw_host_window(below_wid);
    if (!belowWin) return 0;
  }
  NSRect frame = mb_apple_overlay_screen_frame(anchor);

  NSWindowStyleMask style = NSWindowStyleMaskBorderless | NSWindowStyleMaskNonactivatingPanel;
  MB_BW_PANEL_CLS *panel = [[MB_BW_PANEL_CLS alloc] initWithContentRect:frame
                                                              styleMask:style
                                                                backing:NSBackingStoreBuffered
                                                                  defer:NO];
  if (!panel) return 0;
  mb_apple_overlay_configure_panel(panel, belowWin != nil);
  ((void (*)(id, SEL, BOOL))objc_msgSend)(panel, NSSelectorFromString(@"setCanHostLayersInWindowServer:"), YES);

  NSRect bounds = NSMakeRect(0, 0, frame.size.width, frame.size.height);
  MB_BW_VIEW_CLS *hostView = [[MB_BW_VIEW_CLS alloc] initWithFrame:bounds];
  hostView.wantsLayer = YES;
  hostView.layer.opaque = NO;
  hostView.layer.backgroundColor = NULL;
  hostView.layer.actions = mb_bw_no_actions();
  hostView.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
  panel.contentView = hostView;

  MB_BW_SLOT_CLS *slot = [MB_BW_SLOT_CLS new];
  slot->handle = mb_bw_next_handle++;
  slot->wid = at_window;
  slot->cols = cols;
  slot->rows = rows;
  slot->sampleScale = mb_bw_clamp_scale(sample_scale);
  slot->hideGen = 0;
  slot->hasChroma = NO;
  slot.panel = panel;
  slot.hostView = hostView;

  if (!mb_bw_setup_layers(slot, NSRectToCGRect(bounds))) {
    panel.contentView = nil;
    [panel close];
    return 0;
  }

  mb_apple_overlay_order_panel(panel, frame, belowWin);

  if (!mb_bw_slots) mb_bw_slots = [NSMutableDictionary new];
  mb_bw_slots[@(slot->handle)] = slot;
  return slot->handle;
}

void mb_backdrop_warp_set_rect(int32_t handle, double x, double y, double w, double h) {
  if (![NSThread isMainThread]) return;
  MB_BW_SLOT_CLS *slot = mb_bw_slots ? mb_bw_slots[@(handle)] : nil;
  if (!slot || !slot.container || !slot.hostView) return;
  if (!isfinite(x) || !isfinite(y) || !isfinite(w) || !isfinite(h)) return;
  double cw = w < 0.0 ? 0.0 : w;
  double ch = h < 0.0 ? 0.0 : h;
  // Convert top-left logical points to unflipped bottom-left Cocoa coordinates.
  double vh = (double)slot.hostView.bounds.size.height;
  double cy = vh - y - ch;
  slot.container.frame = CGRectMake((CGFloat)x, (CGFloat)cy, (CGFloat)cw, (CGFloat)ch);
  CGRect sub = CGRectMake(0.0, 0.0, (CGFloat)cw, (CGFloat)ch);
  slot.backdrop.frame = sub;
  slot.dimLayer.frame = sub;
}

static BOOL mb_bw_ensure_chroma_filter(MB_BW_SLOT_CLS *slot) {
  if (!slot || !slot.backdrop) return NO;
  if (slot->hasChroma) return YES;
  id chroma = mb_bw_make_chroma_filter();
  if (!chroma) return NO;
  NSMutableArray *filters = slot.backdrop.filters ? [slot.backdrop.filters mutableCopy] : [NSMutableArray arrayWithCapacity:1];
  [filters addObject:chroma];
  slot.backdrop.filters = filters;
  slot->hasChroma = YES;
  return YES;
}

static void mb_bw_remove_chroma_filter(MB_BW_SLOT_CLS *slot) {
  if (!slot || !slot->hasChroma || !slot.backdrop) return;
  [slot.backdrop removeAnimationForKey:@"mb.warp.chroma.r"];
  [slot.backdrop removeAnimationForKey:@"mb.warp.chroma.g"];
  [slot.backdrop removeAnimationForKey:@"mb.warp.chroma.b"];
  NSArray *cur = slot.backdrop.filters;
  if (cur.count > 0) {
    NSMutableArray *kept = [NSMutableArray arrayWithCapacity:cur.count];
    for (id f in cur) {
      NSString *name = [f respondsToSelector:@selector(name)] ? [f name] : nil;
      if (![name isEqualToString:@"chromaticAberration"]) {
        [kept addObject:f];
      }
    }
    slot.backdrop.filters = kept;
  }
  slot->hasChroma = NO;
}

int32_t mb_backdrop_warp_set_frame_rgb(
    int32_t handle,
    int32_t cols,
    int32_t rows,
    const float *src_uvs,
    double blur,
    double dim,
    double opacity,
    const double *rgb_offsets) {
  if (![NSThread isMainThread]) return 0;
  MB_BW_SLOT_CLS *slot = mb_bw_slots ? mb_bw_slots[@(handle)] : nil;
  if (!slot || !slot.backdrop || !src_uvs || cols != slot->cols || rows != slot->rows) return 0;
  id mesh = mb_bw_make_mesh(cols, rows, src_uvs, slot.backdrop.bounds.size, slot->sampleScale);
  if (!mesh) return 0;
  double b = mb_bw_sanitize_blur(blur);
  double d = mb_bw_clamp01(dim);
  double o = mb_bw_clamp01(opacity);
  double dimOp = d * o;
  BOOL wantChroma = mb_bw_rgb_has_nonzero(rgb_offsets, 1);
  mb_bw_remove_anims(slot);
  [slot.backdrop setValue:mesh forKey:@"meshTransform"];
  [slot.backdrop setValue:@(b) forKeyPath:@"filters.gaussianBlur.inputRadius"];
  if (wantChroma) {
    if (mb_bw_ensure_chroma_filter(slot)) {
      NSValue *rOff = mb_bw_chroma_point(rgb_offsets[0], rgb_offsets[1]);
      NSValue *gOff = mb_bw_chroma_point(rgb_offsets[2], rgb_offsets[3]);
      NSValue *bOff = mb_bw_chroma_point(rgb_offsets[4], rgb_offsets[5]);
      [slot.backdrop setValue:rOff forKeyPath:@"filters.chromaticAberration.inputRedOffset"];
      [slot.backdrop setValue:gOff forKeyPath:@"filters.chromaticAberration.inputGreenOffset"];
      [slot.backdrop setValue:bOff forKeyPath:@"filters.chromaticAberration.inputBlueOffset"];
    }
  } else {
    mb_bw_remove_chroma_filter(slot);
  }
  slot.backdrop.opacity = (float)o;
  slot.dimLayer.opacity = (float)dimOp;
  BOOL hideAll = (o < MB_BW_HIDE_EPS);
  slot.backdrop.hidden = hideAll;
  slot.dimLayer.hidden = (hideAll || dimOp < MB_BW_HIDE_EPS);
  [CATransaction flush];
  return 1;
}

int32_t mb_backdrop_warp_set_frame(
    int32_t handle,
    int32_t cols,
    int32_t rows,
    const float *src_uvs,
    double blur,
    double dim,
    double opacity) {
  return mb_backdrop_warp_set_frame_rgb(handle, cols, rows, src_uvs, blur, dim, opacity, NULL);
}

int32_t mb_backdrop_warp_play_rgb(
    int32_t handle,
    int32_t cols,
    int32_t rows,
    int32_t frame_count,
    const float *src_uvs,
    const double *bdo,
    const double *rgb_offsets,
    double duration_ms) {
  if (![NSThread isMainThread]) return 0;
  MB_BW_SLOT_CLS *slot = mb_bw_slots ? mb_bw_slots[@(handle)] : nil;
  if (!slot || !slot.backdrop || !src_uvs || !bdo) return 0;
  if (cols != slot->cols || rows != slot->rows ||
      frame_count < 1 || frame_count > MB_BW_MAX_FRAMES ||
      !isfinite(duration_ms) || duration_ms <= 0.0) {
    return 0;
  }
  uint64_t total_verts = (uint64_t)frame_count * ((uint64_t)cols + 1) * ((uint64_t)rows + 1);
  if (total_verts > MB_BW_MAX_TOTAL_VERTS) return 0;
  if (frame_count == 1) {
    return mb_backdrop_warp_set_frame_rgb(handle, cols, rows, src_uvs, bdo[0], bdo[1], bdo[2], rgb_offsets);
  }
  size_t vert_floats = ((size_t)cols + 1) * ((size_t)rows + 1) * 2;
  NSMutableArray *meshes = [NSMutableArray arrayWithCapacity:(NSUInteger)frame_count];
  NSMutableArray<NSNumber *> *blurs = [NSMutableArray arrayWithCapacity:(NSUInteger)frame_count];
  NSMutableArray<NSNumber *> *opacities = [NSMutableArray arrayWithCapacity:(NSUInteger)frame_count];
  NSMutableArray<NSNumber *> *dims = [NSMutableArray arrayWithCapacity:(NSUInteger)frame_count];
  NSMutableArray<NSNumber *> *keyTimes = [NSMutableArray arrayWithCapacity:(NSUInteger)frame_count];
  BOOL wantChroma = mb_bw_rgb_has_nonzero(rgb_offsets, frame_count);
  NSMutableArray<NSValue *> *rOffs = wantChroma ? [NSMutableArray arrayWithCapacity:(NSUInteger)frame_count] : nil;
  NSMutableArray<NSValue *> *gOffs = wantChroma ? [NSMutableArray arrayWithCapacity:(NSUInteger)frame_count] : nil;
  NSMutableArray<NSValue *> *bOffs = wantChroma ? [NSMutableArray arrayWithCapacity:(NSUInteger)frame_count] : nil;
  double denom = (double)(frame_count - 1);
  for (int32_t i = 0; i < frame_count; i++) {
    id mesh = mb_bw_make_mesh(cols, rows, src_uvs + (size_t)i * vert_floats,
                              slot.backdrop.bounds.size, slot->sampleScale);
    if (!mesh) return 0;
    double b = mb_bw_sanitize_blur(bdo[i * 3 + 0]);
    double d = mb_bw_clamp01(bdo[i * 3 + 1]);
    double o = mb_bw_clamp01(bdo[i * 3 + 2]);
    [meshes addObject:mesh];
    [blurs addObject:@(b)];
    [opacities addObject:@(o)];
    [dims addObject:@(d * o)];
    [keyTimes addObject:@((double)i / denom)];
    if (rOffs) {
      const double *ro = rgb_offsets + (size_t)i * 6;
      [rOffs addObject:mb_bw_chroma_point(ro[0], ro[1])];
      [gOffs addObject:mb_bw_chroma_point(ro[2], ro[3])];
      [bOffs addObject:mb_bw_chroma_point(ro[4], ro[5])];
    }
  }
  // All meshes built successfully; now mutate layers atomically before flushing the implicit transaction.
  // Using kCAFillModeBoth + aligned beginTime prevents a 1-frame flash of the model layer (last frame)
  // before the new keyframes start sampling, and addAnimation:forKey: replaces existing keys without
  // an intermediate un-animated remove gap. All layers install mb_bw_no_actions() so implicit actions
  // are already suppressed without calling [CATransaction commit] (forbidden by host_remote audit).
  slot->hideGen++;
  slot.backdrop.hidden = NO;
  slot.dimLayer.hidden = NO;

  // Set model layer to final frame so it holds on completion.
  double lastOp = opacities.lastObject.doubleValue;
  double lastDim = dims.lastObject.doubleValue;
  [slot.backdrop setValue:meshes.lastObject forKey:@"meshTransform"];
  [slot.backdrop setValue:blurs.lastObject forKeyPath:@"filters.gaussianBlur.inputRadius"];
  BOOL attachChromaAnims = NO;
  if (wantChroma) {
    if (mb_bw_ensure_chroma_filter(slot)) {
      [slot.backdrop setValue:rOffs.lastObject forKeyPath:@"filters.chromaticAberration.inputRedOffset"];
      [slot.backdrop setValue:gOffs.lastObject forKeyPath:@"filters.chromaticAberration.inputGreenOffset"];
      [slot.backdrop setValue:bOffs.lastObject forKeyPath:@"filters.chromaticAberration.inputBlueOffset"];
      attachChromaAnims = YES;
    }
  } else {
    mb_bw_remove_chroma_filter(slot);
  }
  slot.backdrop.opacity = (float)lastOp;
  slot.dimLayer.opacity = (float)lastDim;

  CFTimeInterval mediaNow = CACurrentMediaTime();
  CFTimeInterval bdBegin = [slot.backdrop convertTime:mediaNow fromLayer:nil];
  CFTimeInterval dimBegin = [slot.dimLayer convertTime:mediaNow fromLayer:nil];
  CFTimeInterval dur = duration_ms / 1000.0;

  CAKeyframeAnimation *meshAnim = [CAKeyframeAnimation animationWithKeyPath:@"meshTransform"];
  meshAnim.values = meshes;
  meshAnim.keyTimes = keyTimes;
  meshAnim.calculationMode = kCAAnimationLinear;
  meshAnim.beginTime = bdBegin;
  meshAnim.duration = dur;
  meshAnim.removedOnCompletion = NO;
  meshAnim.fillMode = kCAFillModeBoth;

  CAKeyframeAnimation *blurAnim = [CAKeyframeAnimation animationWithKeyPath:@"filters.gaussianBlur.inputRadius"];
  blurAnim.values = blurs;
  blurAnim.keyTimes = keyTimes;
  blurAnim.calculationMode = kCAAnimationLinear;
  blurAnim.beginTime = bdBegin;
  blurAnim.duration = dur;
  blurAnim.removedOnCompletion = NO;
  blurAnim.fillMode = kCAFillModeBoth;

  CAKeyframeAnimation *opAnim = [CAKeyframeAnimation animationWithKeyPath:@"opacity"];
  opAnim.values = opacities;
  opAnim.keyTimes = keyTimes;
  opAnim.calculationMode = kCAAnimationLinear;
  opAnim.beginTime = bdBegin;
  opAnim.duration = dur;
  opAnim.removedOnCompletion = NO;
  opAnim.fillMode = kCAFillModeBoth;

  CAKeyframeAnimation *dimAnim = [CAKeyframeAnimation animationWithKeyPath:@"opacity"];
  dimAnim.values = dims;
  dimAnim.keyTimes = keyTimes;
  dimAnim.calculationMode = kCAAnimationLinear;
  dimAnim.beginTime = dimBegin;
  dimAnim.duration = dur;
  dimAnim.removedOnCompletion = NO;
  dimAnim.fillMode = kCAFillModeBoth;

  // If the final frame settles at near-zero opacity, hide layers via CAAnimationDelegate on completion
  // (only when finished == YES and hideGen still matches) so backdrop stops sampling without timer races.
  if (lastOp < MB_BW_HIDE_EPS || lastDim < MB_BW_HIDE_EPS) {
    MB_BW_DELEGATE_CLS *del = [MB_BW_DELEGATE_CLS new];
    del->slot = slot;
    del->gen = slot->hideGen;
    del->hideBackdrop = (lastOp < MB_BW_HIDE_EPS);
    del->hideDim = (del->hideBackdrop || lastDim < MB_BW_HIDE_EPS);
    opAnim.delegate = del;
  }

  [slot.backdrop addAnimation:meshAnim forKey:@"mb.warp.mesh"];
  [slot.backdrop addAnimation:blurAnim forKey:@"mb.warp.blur"];
  [slot.backdrop addAnimation:opAnim forKey:@"mb.warp.opacity"];
  if (attachChromaAnims) {
    CAKeyframeAnimation *rAnim = [CAKeyframeAnimation animationWithKeyPath:@"filters.chromaticAberration.inputRedOffset"];
    rAnim.values = rOffs;
    rAnim.keyTimes = keyTimes;
    rAnim.calculationMode = kCAAnimationLinear;
    rAnim.beginTime = bdBegin;
    rAnim.duration = dur;
    rAnim.removedOnCompletion = NO;
    rAnim.fillMode = kCAFillModeBoth;

    CAKeyframeAnimation *gAnim = [CAKeyframeAnimation animationWithKeyPath:@"filters.chromaticAberration.inputGreenOffset"];
    gAnim.values = gOffs;
    gAnim.keyTimes = keyTimes;
    gAnim.calculationMode = kCAAnimationLinear;
    gAnim.beginTime = bdBegin;
    gAnim.duration = dur;
    gAnim.removedOnCompletion = NO;
    gAnim.fillMode = kCAFillModeBoth;

    CAKeyframeAnimation *bAnim = [CAKeyframeAnimation animationWithKeyPath:@"filters.chromaticAberration.inputBlueOffset"];
    bAnim.values = bOffs;
    bAnim.keyTimes = keyTimes;
    bAnim.calculationMode = kCAAnimationLinear;
    bAnim.beginTime = bdBegin;
    bAnim.duration = dur;
    bAnim.removedOnCompletion = NO;
    bAnim.fillMode = kCAFillModeBoth;

    [slot.backdrop addAnimation:rAnim forKey:@"mb.warp.chroma.r"];
    [slot.backdrop addAnimation:gAnim forKey:@"mb.warp.chroma.g"];
    [slot.backdrop addAnimation:bAnim forKey:@"mb.warp.chroma.b"];
  }
  [slot.dimLayer addAnimation:dimAnim forKey:@"mb.warp.dim"];
  [CATransaction flush];
  return 1;
}

int32_t mb_backdrop_warp_play(
    int32_t handle,
    int32_t cols,
    int32_t rows,
    int32_t frame_count,
    const float *src_uvs,
    const double *bdo,
    double duration_ms) {
  return mb_backdrop_warp_play_rgb(handle, cols, rows, frame_count, src_uvs, bdo, NULL, duration_ms);
}

void mb_backdrop_warp_stop(int32_t handle) {
  if (![NSThread isMainThread]) return;
  MB_BW_SLOT_CLS *slot = mb_bw_slots ? mb_bw_slots[@(handle)] : nil;
  if (!slot || !slot.backdrop) return;
  CALayer *bp = slot.backdrop.presentationLayer;
  if (bp) {
    id curMesh = [bp valueForKey:@"meshTransform"];
    if (curMesh) [slot.backdrop setValue:curMesh forKey:@"meshTransform"];
    id curBlur = [bp valueForKeyPath:@"filters.gaussianBlur.inputRadius"];
    if (curBlur) [slot.backdrop setValue:curBlur forKeyPath:@"filters.gaussianBlur.inputRadius"];
    if (slot->hasChroma) {
      id curR = [bp valueForKeyPath:@"filters.chromaticAberration.inputRedOffset"];
      id curG = [bp valueForKeyPath:@"filters.chromaticAberration.inputGreenOffset"];
      id curB = [bp valueForKeyPath:@"filters.chromaticAberration.inputBlueOffset"];
      if (curR) [slot.backdrop setValue:curR forKeyPath:@"filters.chromaticAberration.inputRedOffset"];
      if (curG) [slot.backdrop setValue:curG forKeyPath:@"filters.chromaticAberration.inputGreenOffset"];
      if (curB) [slot.backdrop setValue:curB forKeyPath:@"filters.chromaticAberration.inputBlueOffset"];
    }
    slot.backdrop.opacity = bp.opacity;
  }
  CALayer *dp = slot.dimLayer.presentationLayer;
  if (dp) {
    slot.dimLayer.opacity = dp.opacity;
  }
  mb_bw_remove_anims(slot);
  BOOL hideAll = ((double)slot.backdrop.opacity < MB_BW_HIDE_EPS);
  slot.backdrop.hidden = hideAll;
  slot.dimLayer.hidden = (hideAll || (double)slot.dimLayer.opacity < MB_BW_HIDE_EPS);
  [CATransaction flush];
}

void mb_backdrop_warp_close(int32_t handle) {
  if (![NSThread isMainThread]) return;
  if (!mb_bw_slots) return;
  MB_BW_SLOT_CLS *slot = mb_bw_slots[@(handle)];
  if (!slot) return;
  [mb_bw_slots removeObjectForKey:@(handle)];
  mb_bw_remove_anims(slot);
  [slot.dimLayer removeFromSuperlayer];
  [slot.backdrop removeFromSuperlayer];
  [slot.container removeFromSuperlayer];
  [slot.hostView removeFromSuperview];
  if (slot.panel) {
    [slot.panel orderOut:nil];
    slot.panel.contentView = nil;
    [slot.panel close];
    slot.panel = nil;
  }
  slot.dimLayer = nil;
  slot.backdrop = nil;
  slot.container = nil;
  slot.hostView = nil;
}

#endif // INVAR_APPLE_BACKDROP_WARP_H
