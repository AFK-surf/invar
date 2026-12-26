// macOS native host test for system glass pieces (kind 8, NSGlassEffectView):
//   - mb_host_system_glass_supported() matches runtime availability of NSGlassEffectView (macOS 26+)
//   - mb_host_view_open(8, "regular" / "clear") opens a non-hit-testing NSGlassEffectView subclass;
//     invalid args and unsupported kinds (kind 6 on macOS) return 0
//   - mb_host_view_place places the piece inside views_root (above backdrop, below canvas), sets
//     NSGlassEffectView's own cornerRadius (no CAShapeLayer mask), caps cornerRadius to min(w,h)/2,
//     takes fabs() of negative continuous-corner radii, and unmasks v.box when unclipped while
//     masking v.box when clipped by an ancestor
//   - mb_host_view_control handles op 50 (alphaValue), op 51 (appearance: system/light/dark),
//     and op 52 (tintColor: packed 0xRRGGBBAA / 0 = nil)
//   - mb_host_view_close removes v.box from its superview and removes the entry from views
//
// Build & run:
//   cc -Wall -Werror -Wno-deprecated-declarations -mmacosx-version-min=13.0 -fobjc-arc -Ipackages/host/compat -Ipackages/host/native \
//     packages/host/tests/mac_glass_view_test.m -framework Cocoa -framework QuartzCore -framework Metal \
//     -framework AVFoundation -framework CoreMedia -framework CoreVideo -framework WebKit \
//     -framework UniformTypeIdentifiers -framework Network -framework ImageIO -framework CoreText \
//     -framework VideoToolbox -o target/mac_glass_view_test && target/mac_glass_view_test

#import <Cocoa/Cocoa.h>
#import <QuartzCore/QuartzCore.h>
#import <objc/runtime.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// Minimal stubs for symbols apple_views.m references from mac_app.m / apple_stream.m / apple_text.m.
#include "moonbit.h"

void mb_host_request_frame(void) {}
void mb_host_wake_now(void) {}
void mb_post(const char *channel, const char *json, size_t len, const uint8_t *bytes, size_t blen) {
  (void)channel; (void)json; (void)len; (void)bytes; (void)blen;
}
void mb_host_outside(int32_t kind, int32_t id, int32_t state) { (void)kind; (void)id; (void)state; }
void mb_host_outside_frame(void) {}
void mb_host_outside_frame_in(int32_t wid) { (void)wid; }
void mb_app_sync_canvas_hover(int wid) { (void)wid; }
void mb_stream_attach_layer(int sid, CALayer *layer) { (void)sid; (void)layer; }
void mb_stream_layout(int sid, double w, double h) { (void)sid; (void)w; (void)h; }
CGImageRef mb_stream_copy_image(int sid) { (void)sid; return NULL; }
int mb_render_wid(void) { return 0; }
int mb_render_clear_of(int wid) { (void)wid; return 0; }
double mb_render_held_till(int wid) { (void)wid; return 0; }
double mb_now_ms(void) { return 0.0; }
CTFontRef mb_platform_font(double size, int weight, int mono) {
  (void)weight; (void)mono;
  return CTFontCreateWithName(CFSTR("Helvetica"), (CGFloat)size, NULL);
}

moonbit_string_t moonbit_make_string_raw(int32_t len) {
  uint32_t *hdr = (uint32_t *)calloc(1, 8 + (size_t)(len > 0 ? len : 0) * sizeof(uint16_t) + 2);
  hdr[0] = (uint32_t)(len > 0 ? len : 0);
  hdr[1] = 1;
  return (moonbit_string_t)(hdr + 2);
}

moonbit_bytes_t moonbit_make_bytes(int32_t len, int fill) {
  uint32_t *hdr = (uint32_t *)calloc(1, 8 + (size_t)(len > 0 ? len : 0) + 1);
  hdr[0] = (uint32_t)(len > 0 ? len : 0);
  hdr[1] = 1;
  uint8_t *p = (uint8_t *)(hdr + 2);
  if (len > 0 && fill) memset(p, fill, (size_t)len);
  return p;
}

static moonbit_string_t make_mb_str(const char *utf8) {
  size_t n = strlen(utf8);
  moonbit_string_t s = moonbit_make_string_raw((int32_t)n);
  for (size_t i = 0; i < n; i++) s[i] = (uint16_t)(unsigned char)utf8[i];
  return s;
}

moonbit_string_t mb_string_from_ns(NSString *s) {
  if (!s) return moonbit_make_string_raw(0);
  NSUInteger n = s.length;
  moonbit_string_t out = moonbit_make_string_raw((int32_t)n);
  if (n) [s getCharacters:out range:NSMakeRange(0, n)];
  return out;
}

NSString *mb_ns_from_string(moonbit_string_t s) {
  if (!s) return @"";
  int32_t n = Moonbit_array_length(s);
  return [[NSString alloc] initWithCharacters:s length:(NSUInteger)n];
}

#import "../native/apple_views.m"

static int g_failures = 0;
#define CHECK(cond, fmt, ...)                                                      \
  do {                                                                             \
    if (!(cond)) {                                                                 \
      fprintf(stderr, "FAIL [%s:%d]: " fmt "\n", __FILE__, __LINE__, ##__VA_ARGS__); \
      g_failures++;                                                                \
    }                                                                              \
  } while (0)

int main(void) {
  @autoreleasepool {
    [NSApplication sharedApplication];

    int has_glass_cls = NSClassFromString(@"NSGlassEffectView") != Nil ? 1 : 0;
    CHECK(mb_host_system_glass_supported() == has_glass_cls,
          "mb_host_system_glass_supported()=%d expected %d",
          mb_host_system_glass_supported(), has_glass_cls);

    // Invalid args and unsupported kinds must return 0.
    moonbit_string_t s_bad = make_mb_str("frosted");
    moonbit_string_t s_empty = make_mb_str("");
    moonbit_string_t s_front = make_mb_str("front");
    moonbit_string_t s_regular = make_mb_str("regular");
    moonbit_string_t s_clear = make_mb_str("clear");

    CHECK(mb_host_view_open(8, s_bad) == 0, "bad style arg must return 0");
    CHECK(mb_host_view_open(8, s_empty) == 0, "empty style arg must return 0");
    CHECK(mb_host_view_open(6, s_front) == 0, "camera kind 6 must return 0 on macOS");
    CHECK(mb_host_view_open(9, s_regular) == 0, "unknown kind 9 must return 0");

    if (!has_glass_cls) {
      CHECK(mb_host_view_open(8, s_regular) == 0, "pre-macOS 26 must return 0");
      printf("SKIP macOS 26+ NSGlassEffectView runtime checks (class not present on this OS)\n");
      return g_failures ? 1 : 0;
    }

    // Build window content box hierarchy: [backdrop, views_root, canvas]
    NSRect frame = NSMakeRect(0, 0, 340, 127);
    NSView *container = [[NSView alloc] initWithFrame:frame];
    container.wantsLayer = YES;
    NSView *root = (NSView *)mb_views_root(NSRectToCGRect(frame));
    mb_views_use(0);
    NSView *canvas = [[NSView alloc] initWithFrame:frame];
    canvas.wantsLayer = YES;
    [container addSubview:root];
    [container addSubview:canvas];

    Class glassCls = mb_mac_glass_effect_class();
    NSView *backdrop = [[glassCls alloc] initWithFrame:frame];
    [container addSubview:backdrop positioned:NSWindowBelow relativeTo:nil];

    // Verify backdrop < views_root < canvas ordering in container.
    NSUInteger idxBackdrop = [container.subviews indexOfObject:backdrop];
    NSUInteger idxRoot = [container.subviews indexOfObject:root];
    NSUInteger idxCanvas = [container.subviews indexOfObject:canvas];
    CHECK(idxBackdrop < idxRoot && idxRoot < idxCanvas,
          "expected backdrop(%lu) < views_root(%lu) < canvas(%lu)",
          (unsigned long)idxBackdrop, (unsigned long)idxRoot, (unsigned long)idxCanvas);

    // Open regular & clear pieces.
    int32_t vid = mb_host_view_open(8, s_regular);
    CHECK(vid > 0, "open kind 8 regular failed");
    int32_t vid_clear = mb_host_view_open(8, s_clear);
    CHECK(vid_clear > 0 && vid_clear != vid, "open kind 8 clear failed");

    MBNative *v = views[@(vid)];
    CHECK(v != nil && v.content != nil && v.box != nil, "MBNative entry created");
    CHECK([v.content isKindOfClass:NSClassFromString(@"NSGlassEffectView")],
          "content must be NSGlassEffectView subclass");
    if ([v.content respondsToSelector:NSSelectorFromString(@"style")]) {
      CHECK([[v.content valueForKey:@"style"] integerValue] == 0, "regular style == 0");
    }
    MBNative *vc = views[@(vid_clear)];
    if ([vc.content respondsToSelector:NSSelectorFromString(@"style")]) {
      CHECK([[vc.content valueForKey:@"style"] integerValue] == 1, "clear style == 1");
    }

    // Unmounted piece (opened, not yet placed): control ops must not mark views_moved.
    (void)mb_views_take_moved();
    mb_host_view_control(vid_clear, 50, 0.5);
    mb_host_view_control(vid_clear, 51, 2.0);
    mb_host_view_control(vid_clear, 52, (double)0x11223344U);
    CHECK(mb_views_take_moved() == 0, "unmounted glass control must not mark views_moved");

    // Place unclipped with negative (continuous-corner) radii, max = 18.5.
    mb_host_view_place(vid, 10, 80, 320, 37, 10, 80, 330, 117, -18.5, -18.5, -18.5, -18.5, 1);
    CHECK(v.box.superview == root, "v.box must be inside views_root");
    CHECK(!v.box.hidden, "v.box must be visible when shown=1");
    CHECK(v.box.layer.masksToBounds == NO, "unclipped glass box must not maskToBounds");
    if (@available(macOS 14.0, *)) {
      CHECK(v.box.clipsToBounds == NO, "unclipped glass box must not clipsToBounds");
    }
    CHECK(v.content.layer.mask == nil, "glass piece must not have CAShapeLayer round_layer mask");
    if ([v.content respondsToSelector:NSSelectorFromString(@"cornerRadius")]) {
      double cr = [[v.content valueForKey:@"cornerRadius"] doubleValue];
      CHECK(fabs(cr - 18.5) < 1e-6, "cornerRadius expected 18.5 got %f", cr);
    }

    // hitTest: (takes superview coordinates) on both content and box must return nil.
    CHECK([v.content hitTest:NSMakePoint(20, 10)] == nil, "glass content hitTest must be nil");
    CHECK([v.box hitTest:NSMakePoint(20, 90)] == nil, "glass box hitTest must be nil");

    // Place clipped by ancestor (cx0=20 > x=10) with oversized radius (99 -> capped to min(320, 37)/2 = 18.5).
    mb_host_view_place(vid, 10, 80, 320, 37, 20, 80, 300, 117, 99, 10, 10, 10, 1);
    CHECK(v.box.layer.masksToBounds == YES, "clipped glass box must maskToBounds");
    if (@available(macOS 14.0, *)) {
      CHECK(v.box.clipsToBounds == YES, "clipped glass box must clipsToBounds");
    }
    if ([v.content respondsToSelector:NSSelectorFromString(@"cornerRadius")]) {
      double cr = [[v.content valueForKey:@"cornerRadius"] doubleValue];
      CHECK(fabs(cr - 18.5) < 1e-6, "oversized cornerRadius must cap to 18.5, got %f", cr);
    }

    // Controls: alpha (50), appearance (51), tint (52) — and mb_views_take_moved() frame-sync contract.
    (void)mb_views_take_moved();  // drain place mark
    mb_host_view_control(vid, 50, 0.42);
    CHECK(fabs(v.content.alphaValue - 0.42) < 1e-4, "alphaValue expected 0.42 got %f", v.content.alphaValue);
    CHECK(mb_views_take_moved() == 1, "op 50 new value must mark views_moved");
    CHECK(mb_views_take_moved() == 0, "mb_views_take_moved drains to 0");
    mb_host_view_control(vid, 50, 0.42);
    CHECK(mb_views_take_moved() == 0, "op 50 unchanged value must not mark views_moved");
    mb_host_view_control(vid, 50, 2.5);
    CHECK(fabs(v.content.alphaValue - 1.0) < 1e-4, "alphaValue clamped to 1.0");
    CHECK(mb_views_take_moved() == 1, "op 50 clamped new value marks views_moved");
    mb_host_view_control(vid, 50, -0.5);
    CHECK(fabs(v.content.alphaValue - 0.0) < 1e-4, "alphaValue clamped to 0.0");
    CHECK(mb_views_take_moved() == 1, "op 50 clamped 0.0 marks views_moved");
    mb_host_view_control(vid, 50, -0.5);
    CHECK(mb_views_take_moved() == 0, "op 50 repeated clamped 0.0 must not mark views_moved");

    // op 51: 0 -> 2 -> 2 -> 0 (plus 1)
    mb_host_view_control(vid, 51, 2.0);
    CHECK([v.content.appearance.name isEqualToString:NSAppearanceNameDarkAqua], "appearance dark");
    CHECK(mb_views_take_moved() == 1, "op 51 0->2 must mark views_moved");
    CHECK(mb_views_take_moved() == 0, "op 51 take_moved drains to 0");
    mb_host_view_control(vid, 51, 2.0);
    CHECK(mb_views_take_moved() == 0, "op 51 2->2 must not mark views_moved");
    mb_host_view_control(vid, 51, 1.0);
    CHECK([v.content.appearance.name isEqualToString:NSAppearanceNameAqua], "appearance light");
    CHECK(mb_views_take_moved() == 1, "op 51 2->1 must mark views_moved");
    mb_host_view_control(vid, 51, 0.0);
    CHECK(v.content.appearance == nil, "appearance system -> nil");
    CHECK(mb_views_take_moved() == 1, "op 51 1->0 must mark views_moved");
    mb_host_view_control(vid, 51, 0.0);
    CHECK(mb_views_take_moved() == 0, "op 51 0->0 must not mark views_moved");

    // op 52: 0 -> color -> same color -> 0
    mb_host_view_control(vid, 52, (double)0xFF804080U);
    if ([v.content respondsToSelector:NSSelectorFromString(@"tintColor")]) {
      NSColor *tc = [v.content valueForKey:@"tintColor"];
      CHECK(tc != nil, "tintColor set");
      NSColor *srgb = [tc colorUsingColorSpace:[NSColorSpace sRGBColorSpace]];
      CHECK(fabs(srgb.redComponent - 1.0) < 0.01 &&
            fabs(srgb.greenComponent - (128.0 / 255.0)) < 0.01 &&
            fabs(srgb.blueComponent - (64.0 / 255.0)) < 0.01 &&
            fabs(srgb.alphaComponent - (128.0 / 255.0)) < 0.01,
            "tintColor RGBA mismatch: %.3f %.3f %.3f %.3f",
            srgb.redComponent, srgb.greenComponent, srgb.blueComponent, srgb.alphaComponent);
    }
    CHECK(mb_views_take_moved() == 1, "op 52 0->color must mark views_moved");
    CHECK(mb_views_take_moved() == 0, "op 52 take_moved drains to 0");
    mb_host_view_control(vid, 52, (double)0xFF804080U);
    CHECK(mb_views_take_moved() == 0, "op 52 same color must not mark views_moved");
    mb_host_view_control(vid, 52, 0.0);
    if ([v.content respondsToSelector:NSSelectorFromString(@"tintColor")]) {
      CHECK([v.content valueForKey:@"tintColor"] == nil, "tintColor cleared to nil");
    }
    CHECK(mb_views_take_moved() == 1, "op 52 color->0 must mark views_moved");
    mb_host_view_control(vid, 52, 0.0);
    CHECK(mb_views_take_moved() == 0, "op 52 0->0 must not mark views_moved");

    // Hidden piece (placed with shown=0 -> v.box.hidden = YES): control ops must not mark views_moved.
    mb_host_view_place(vid, 10, 80, 320, 37, 10, 80, 330, 117, 18.5, 18.5, 18.5, 18.5, 0);
    CHECK(v.box.hidden == YES, "shown=0 hides glass box");
    (void)mb_views_take_moved();
    mb_host_view_control(vid, 50, 0.77);
    mb_host_view_control(vid, 51, 2.0);
    mb_host_view_control(vid, 52, (double)0x11223344U);
    CHECK(mb_views_take_moved() == 0, "hidden glass control must not mark views_moved");

    // Close both views: removed from superview and views map, and further place/control calls are no-ops.
    mb_host_view_close(vid);
    CHECK(v.box.superview == nil, "closed box removed from superview");
    CHECK(views[@(vid)] == nil, "closed view removed from views dictionary");
    mb_host_view_place(vid, 10, 80, 320, 37, 10, 80, 330, 117, 18.5, 18.5, 18.5, 18.5, 1);
    mb_host_view_control(vid, 50, 0.5);
    mb_host_view_control(vid, 51, 2.0);
    mb_host_view_control(vid, 52, (double)0xFFFFFFFFU);
    CHECK(v.box.superview == nil, "place after close must not re-attach box");
    CHECK(views[@(vid)] == nil, "place/control after close must not re-insert view");
    mb_host_view_close(vid_clear);
    CHECK(views[@(vid_clear)] == nil, "closed clear view removed from views dictionary");

    if (g_failures == 0) {
      printf("PASS mac_glass_view_test (NSGlassEffectView present=%d)\n", has_glass_cls);
    }
    return g_failures ? 1 : 0;
  }
}
