// packages/host/native/apple_views.m's windows, on AppKit and Core Animation themselves: each window's frosts of glass over its
// views kept in its own root, a window's frame never taking another's out or moving them between roots (where the
// backdrops of both were torn down and made again each time either presented); a frame that puts them as they were
// moving nothing; a window let go of taking its frosts and what it had moved with it, its slot made again starting
// clean; what moved said to the window it moved in (and, gone to another, to both), never to another; the first
// window's root its own while another's is in place, made after it or before; a view placed before any root was made
// put in the first's when told the same again; a view raised kept in its own window's root, whichever is in place, and
// one of a window let go of put in none; a window let go of while another is in place taking its views and frosts with
// it, the other's left as they were; several frosts over one view, each just over the one before, as the views under
// them are raised in turn; a frost over a view gone from the window put nowhere, those after it put as told; and
// frosts asked for with no window in place, or with no numbers, putting nothing. And a camera's preview (apple_camera.h),
// its frames and interruptions made here: a frame of brightness copied only where one is asked for, packed, never
// mirrored, taken once, and dropped as the camera is lost, turned or closed.
//   cc -Wall -Werror -fobjc-arc -Ipackages/host/compat -Ipackages/host/native packages/host/tests/apple_views_test.m -framework Cocoa \
//     -framework QuartzCore -framework CoreGraphics -framework CoreText -framework ImageIO -framework CoreVideo \
//     -framework AVFoundation -framework CoreMedia -framework WebKit -framework VideoToolbox -framework JavaScriptCore \
//     -o target/apple_views_test && target/apple_views_test
#import <JavaScriptCore/JavaScriptCore.h>
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <pthread.h>
#include <signal.h>
#include <sys/socket.h>
#include <stdio.h>
#include <unistd.h>
// (a camera's view, iOS's, built here too: run_camera)
#define MB_CAMERA 1
#import "../native/apple_camera_luma.h"
static int luma_copies;  // how many frames' brightness were copied (counted on the camera's queue, read once it is done)
#define mb_luma_copy(...) (luma_copies++, mb_luma_copy(__VA_ARGS__))
#import "../native/apple_views.m"
#include "media_tap_page.h"
#include "mac_page_silent.h"

// (what apple_views.m asks of the rest of the host: none of it asked of here but strings, read as the test writes
// them: ended by a 0, where MoonBit's carry their length)
NSString *mb_ns_from_string(moonbit_string_t s) {
  NSUInteger n = 0;
  while (s && s[n]) n++;
  return [NSString stringWithCharacters:s length:n];
}
moonbit_string_t mb_string_from_ns(NSString *s) {
  static uint16_t *buf;
  NSUInteger n = s ? s.length : 0;
  buf = realloc(buf, (n + 1) * sizeof(uint16_t));
  if (n) [s getCharacters:buf range:NSMakeRange(0, n)];
  buf[n] = 0;
  return (moonbit_string_t)buf;
}
moonbit_string_t moonbit_make_string_raw(int32_t n) {
  (void)n;
  return NULL;
}
moonbit_bytes_t moonbit_make_bytes(int32_t n, int value) {
  // (the last one made, as large as asked)
  static uint8_t *made;
  made = realloc(made, (size_t)n + 1);
  memset(made, value, (size_t)n + 1);
  return (moonbit_bytes_t)made;
}
CTFontRef mb_platform_font(double size, int weight, int mono) {
  (void)weight, (void)mono;
  return (CTFontRef)CFBridgingRetain([NSFont systemFontOfSize:size]);
}
void mb_stream_attach_layer(int sid, CALayer *layer) { (void)sid, (void)layer; }
void mb_stream_layout(int sid, double w, double h) { (void)sid, (void)w, (void)h; }
// (what a stream shows: stream 1 red all over, stream 2 green)
CGImageRef mb_stream_copy_image(int sid) {
  CGColorSpaceRef cs = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
  CGContextRef c = CGBitmapContextCreate(NULL, 1, 1, 8, 4, cs, (CGBitmapInfo)kCGImageAlphaPremultipliedFirst | kCGBitmapByteOrder32Little);
  *(uint32_t *)CGBitmapContextGetData(c) = sid == 1 ? 0xFFFF0000 : sid == 2 ? 0xFF00FF00 : 0xFF0000FF;
  CGImageRef img = CGBitmapContextCreateImage(c);
  CGContextRelease(c);
  CGColorSpaceRelease(cs);
  return img;
}
static int drawn_wid;  // the window drawn now
int mb_render_wid(void) { return drawn_wid; }
static int clear_wid = -1;  // the window drawn on transparent ground, if one is
int mb_render_clear_of(int wid) { return wid == clear_wid; }
static double held_till;  // till when window 7 is held (s), 0: it is not
double mb_render_held_till(int wid) { return wid == 7 ? held_till : 0; }
static int outside_count, outside_last_kind, outside_last_id, outside_last_state;
static int stood_lost;  // how often a view was said to be lost (MB_OUTSIDE_STOOD, -1)
static int request_frame_count;
static int canvas_hover_sync_calls, canvas_hover_sync_last_wid = -1;
void mb_host_outside(int32_t kind, int32_t id, int32_t state) {
  outside_count++;
  outside_last_kind = kind;
  outside_last_id = id;
  outside_last_state = state;
  if (kind == MB_OUTSIDE_STOOD && state == -1) stood_lost++;
}
void mb_host_request_frame(void) { request_frame_count++; }
void mb_host_wake_now(void) { request_frame_count++; }
// (what came from outside: a frame asked as any, mac_app.m builds it off the screen too)
void mb_host_outside_frame(void) { mb_host_request_frame(); }
void mb_host_outside_frame_in(int32_t wid) { (void)wid, mb_host_request_frame(); }
void mb_app_sync_canvas_hover(int wid) {
  canvas_hover_sync_calls++;
  canvas_hover_sync_last_wid = wid;
}

static NSMutableArray<NSDictionary *> *posted_system_events;
void mb_post(const char *channel, const char *json, size_t len, const uint8_t *bytes, size_t blen) {
  (void)bytes, (void)blen;
  if (!channel || strcmp(channel, "system") != 0 || !json || len == 0) return;
  if (!posted_system_events) posted_system_events = [NSMutableArray new];
  NSData *d = [NSData dataWithBytes:json length:len];
  id obj = [NSJSONSerialization JSONObjectWithData:d options:0 error:nil];
  if ([obj isKindOfClass:NSDictionary.class]) [posted_system_events addObject:(NSDictionary *)obj];
}

// Recheck the response after handling each source. Waiting out every
// 20 ms turn costs much more than the request itself, especially under load.
static NSDictionary *system_event_until(NSString *kind, int32_t request, double end) {
  while (CACurrentMediaTime() < end) {
    for (NSDictionary *ev in posted_system_events) {
      if ([ev[kind][@"id"] intValue] == request) return ev[kind];
    }
    CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.02, true);
  }
  return nil;
}

// Poll run loop sources immediately (returnAfterSourceHandled=true) up to a wall-clock
// deadline so completed WebKit/dispatch callbacks never stall behind coalesced timer ticks.
static void views_pump_until(BOOL (^done)(void), double secs) {
  CFAbsoluteTime end = CFAbsoluteTimeGetCurrent() + secs;
  while (!done() && CFAbsoluteTimeGetCurrent() < end) {
    CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.02, true);
  }
}

@interface MBFakeSnapshotWeb : NSObject
@property(nonatomic, strong) NSMutableArray<void (^)(PImage *, NSError *)> *handlers;
@end
@implementation MBFakeSnapshotWeb
- (instancetype)init {
  if (!(self = [super init])) return nil;
  _handlers = [NSMutableArray new];
  return self;
}
- (void)takeSnapshotWithConfiguration:(WKSnapshotConfiguration *)cfg
                    completionHandler:(void (^)(PImage *, NSError *))handler {
  (void)cfg;
  if (handler) [self.handlers addObject:[handler copy]];
}
- (void)setAllMediaPlaybackSuspended:(BOOL)s completionHandler:(void (^)(void))h { (void)s, (void)h; }
- (void)stopLoading {}
- (void)setNavigationDelegate:(id)d { (void)d; }
- (void)setUIDelegate:(id)d { (void)d; }
- (id)configuration { return nil; }
- (void)loadHTMLString:(NSString *)s baseURL:(NSURL *)u { (void)s, (void)u; }
- (void)evaluateJavaScript:(NSString *)js completionHandler:(void (^)(id, NSError *))h { (void)js, (void)h; }
@end

static NSImage *make_1x1_image(void) {
  uint32_t px = 0xFF336699;
  CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
  CGContextRef ctx = CGBitmapContextCreate(&px, 1, 1, 8, 4, cs,
                                           kCGImageAlphaPremultipliedLast | kCGBitmapByteOrder32Big);
  CGImageRef cg = CGBitmapContextCreateImage(ctx);
  NSImage *img = [[NSImage alloc] initWithCGImage:cg size:NSMakeSize(1, 1)];
  CGImageRelease(cg);
  CGContextRelease(ctx);
  CGColorSpaceRelease(cs);
  return img;
}

static int failed;

#define CHECK(c)                                                      \
  do {                                                                \
    if (!(c)) {                                                       \
      fprintf(stderr, "%s:%d: failed: %s\n", __FILE__, __LINE__, #c); \
      failed = 1;                                                     \
    }                                                                 \
  } while (0)

// Stream `sid`'s picture (kind 4: no player, no page), opened in the window in place.
static int32_t open_stream_of(int sid) {
  uint16_t s[] = {(uint16_t)('0' + sid), 0};
  return mb_host_view_open(4, s);
}
static int32_t open_stream(void) { return open_stream_of(1); }

static PView *box_of(int32_t vid) { return views[@(vid)].box; }

static void place(int32_t vid, double x, double y) {
  mb_host_view_place(vid, x, y, 200, 100, x, y, x + 200, y + 100, 0, 0, 0, 0, 1);
}

// What frosts view vid: over its whole rect, round, blurred and saturated as glass is (apple.h MB_FROST_N).
static void frost_of(double *e, int32_t vid, double x, double y) {
  double d[MB_FROST_N] = {x, y, x + 120, y + 40, x, y, 120, 40, 12, 12, 12, 12, 10, 1.5, 1, vid};
  memcpy(e, d, sizeof d);
}

// The frost just over view box `under` in root `root`, if one is.
static PView *frost_over(PView *root, PView *under) {
  NSArray<PView *> *sv = root.subviews;
  NSUInteger k = [sv indexOfObjectIdenticalTo:under];
  if (k == NSNotFound || k + 1 >= sv.count || ![sv[k + 1] isKindOfClass:MBFrostView.class]) return nil;
  return sv[k + 1];
}

// Whether frost box f is in root just over view box under.
static BOOL over(PView *root, PView *f, PView *under) {
  NSArray<PView *> *sv = root.subviews;
  NSUInteger k = f ? [sv indexOfObjectIdenticalTo:f] : NSNotFound;
  return k != NSNotFound && k > 0 && sv[k - 1] == under;
}

static int frosts_in(PView *root) {
  int n = 0;
  for (PView *s in root.subviews) n += [s isKindOfClass:MBFrostView.class];
  return n;
}

// Root's boxes, the lowest first: each a view's ("v") or a frost's ("f"), by its x (where it was placed or frosts from).
static NSString *order_of(PView *root) {
  NSMutableArray<NSString *> *s = [NSMutableArray new];
  for (PView *o in root.subviews)
    [s addObject:[NSString stringWithFormat:@"%@%g", [o isKindOfClass:MBFrostView.class] ? @"f" : @"v",
                                            o.frame.origin.x]];
  return [s componentsJoinedByString:@" "];
}

#define CHECK_ORDER(root, want)                                                                        \
  do {                                                                                                 \
    NSString *got = order_of(root);                                                                    \
    if (![got isEqualToString:(want)]) {                                                               \
      fprintf(stderr, "%s:%d: failed: %s is \"%s\", not \"%s\"\n", __FILE__, __LINE__, #root, got.UTF8String, \
              (want).UTF8String);                                                                      \
      failed = 1;                                                                                      \
    }                                                                                                  \
  } while (0)

static int moved(int wid) {
  mb_views_use(wid);
  return mb_views_take_moved();
}

static void run(void) {
  CGRect fr = CGRectMake(0, 0, 800, 600);
  double e[MB_FROST_N];

  // Core Animation's backdrop and its filters are there to test (else every frost below would be none, and pass)
  CHECK(frost_able() == 1);

  // no window in place: no frost, nothing moved, whatever is asked
  frost_of(e, 1, 0, 0);
  CHECK(mb_views_frost(1, e) == 0);
  CHECK(mb_views_frost(-1, NULL) == 0);
  CHECK(mb_views_take_moved() == 0);

  // a view placed before any root is made: in none, nothing said (no window in place to say it to)
  int32_t pre = open_stream();
  place(pre, 0, 0);
  PView *vpre = box_of(pre);
  CHECK(vpre.superview == nil);
  CHECK(mb_views_take_moved() == 0);

  // another window's root made before the first's, and put in place; the first's made after it its own, that one
  // left in place
  PView *r1 = mb_views_root_of(1, fr);
  CHECK(r1 && views_root == nil);
  mb_views_use(1);
  CHECK(views_root == r1);
  PView *r0 = mb_views_root(fr);
  CHECK(r0 && r0 != r1);
  CHECK(views_root == r1);
  CHECK(mb_views_root(fr) == r0);
  CHECK(mb_views_root_of(0, fr) == r0);
  CHECK(mb_views_root_of(1, fr) == r1);
  CHECK(views_root == r1);
  CHECK(vpre.superview == nil && r1.subviews.count == 0);

  // the view placed before, told the same again with the first window's in place: put in its root
  mb_views_use(0);
  place(pre, 0, 0);
  CHECK(vpre.superview == r0);
  CHECK(moved(0) == 1);
  mb_host_view_close(pre);
  CHECK(vpre.superview == nil && r0.subviews.count == 0);
  CHECK(moved(0) == 1);
  CHECK(moved(1) == 0);

  // a view in the first window, frosted
  mb_views_use(0);
  int32_t a = open_stream();
  place(a, 10, 10);
  PView *va = box_of(a);
  CHECK(va.superview == r0);
  double d0[MB_FROST_N];
  frost_of(d0, a, 10, 10);
  CHECK(mb_views_frost(1, d0) == 1);
  PView *f0 = frost_over(r0, va);
  CHECK(f0 != nil);
  CHECK(over(r0, f0, va));

  // the second window's frame, frosting none: the first's frost stays where it is
  mb_views_use(1);
  CHECK(mb_views_frost(0, NULL) == 1);
  CHECK(f0.superview == r0);
  CHECK(over(r0, f0, va));
  CHECK(r1.subviews.count == 0);

  // a view in the second window, frosted too: the two windows presenting in turn, each frost kept in its own root
  // over its own view, never moved to the other's or made again
  mb_views_use(1);
  int32_t b = open_stream();
  place(b, 30, 30);
  PView *vb = box_of(b);
  CHECK(vb.superview == r1);
  double d1[MB_FROST_N];
  frost_of(d1, b, 30, 30);
  PView *f1 = nil;
  for (int frame = 0; frame < 3; frame++) {
    mb_views_use(0);
    CHECK(mb_views_frost(1, d0) == 1);
    CHECK(frost_over(r0, va) == f0);
    CHECK(over(r0, f0, va));
    mb_views_use(1);
    CHECK(mb_views_frost(1, d1) == 1);
    PView *f = frost_over(r1, vb);
    CHECK(f != nil && f != f0);
    if (frame > 0) CHECK(f == f1);
    f1 = f;
    CHECK(over(r1, f1, vb));
    CHECK(f0.superview == r0);
    CHECK(frosts_in(r0) == 1 && frosts_in(r1) == 1);
  }
  // (what moved said, then the same frame again: nothing moved in either)
  moved(0);
  moved(1);
  mb_views_use(0);
  CHECK(mb_views_frost(1, d0) == 1);
  mb_views_use(1);
  CHECK(mb_views_frost(1, d1) == 1);
  CHECK(moved(0) == 0);
  CHECK(moved(1) == 0);

  // frosts asked for with no numbers: none, said as able, nothing read
  mb_views_use(1);
  CHECK(mb_views_frost(1, NULL) == 1);
  CHECK(f1.superview == nil && frosts_in(r1) == 0);
  CHECK(moved(1) == 1);
  CHECK(mb_views_frost(1, d1) == 1);
  f1 = frost_over(r1, vb);
  CHECK(over(r1, f1, vb));
  CHECK(mb_views_frost(-1, NULL) == 1);
  CHECK(f1.superview == nil && frosts_in(r1) == 0);
  CHECK(mb_views_frost(1, d1) == 1);
  f1 = frost_over(r1, vb);
  CHECK(over(r1, f1, vb));
  CHECK(f0.superview == r0 && over(r0, f0, va));
  moved(0);
  moved(1);

  // a view moved in the first window: said to the first, never the second
  mb_views_use(0);
  place(a, 12, 10);
  CHECK(moved(1) == 0);
  CHECK(moved(0) == 1);
  CHECK(moved(0) == 0);
  // one raised in the second: said to the second alone
  mb_views_use(1);
  mb_host_view_tell(b, 5, NULL);
  CHECK(moved(0) == 0);
  CHECK(moved(1) == 1);
  // and raised again with the first's in place: kept in the second's root, never taken into the first's, said to the
  // second alone
  mb_views_use(0);
  mb_host_view_tell(b, 5, NULL);
  CHECK(vb.superview == r1);
  CHECK(views_root == r0 && frosts_in(r0) == 1 && over(r0, f0, va));
  CHECK(moved(0) == 0);
  CHECK(moved(1) == 1);

  // the second window let go of, in place as it goes, something moved in it not yet said: its view and frost gone with
  // it, the first's as they were, the first's root put in place
  mb_views_use(1);
  place(b, 32, 30);
  mb_views_forget(1);
  CHECK(f1.superview == nil);
  CHECK(vb.superview == nil);
  CHECK(views_root == r0);
  CHECK(f0.superview == r0 && over(r0, f0, va));
  CHECK(frosts_in(r0) == 1);
  // its view raised, the window it was in gone: put in no root (nor the one in place), said to none
  mb_host_view_tell(b, 5, NULL);
  CHECK(vb.superview == nil);
  CHECK(views_root == r0);
  CHECK(moved(0) == 0);
  // its slot made again: a root of its own, nothing moved in it, a view and its frost put in it anew
  PView *r1b = mb_views_root_of(1, fr);
  CHECK(r1b && r1b != r1);
  CHECK(r1b.subviews.count == 0);
  CHECK(moved(1) == 0);
  mb_views_use(1);
  place(b, 30, 30);
  CHECK(vb.superview == r1b);
  CHECK(mb_views_frost(1, d1) == 1);
  PView *f1b = frost_over(r1b, vb);
  CHECK(f1b != nil && f1b != f1);
  CHECK(over(r1b, f1b, vb));
  CHECK(frosts_in(r1) == 0);
  CHECK(f0.superview == r0 && over(r0, f0, va));
  moved(0);
  moved(1);

  // a third window, a view in it frosted, let go of while the first's is in place: its view and frost gone with it,
  // the first's root left in place, the first's and second's frosts as they were, nothing said to either
  PView *r2 = mb_views_root_of(2, fr);
  CHECK(r2 && r2 != r0 && r2 != r1b);
  mb_views_use(2);
  int32_t c = open_stream();
  place(c, 70, 70);
  PView *vc = box_of(c);
  CHECK(vc.superview == r2);
  double d2[MB_FROST_N];
  frost_of(d2, c, 70, 70);
  CHECK(mb_views_frost(1, d2) == 1);
  PView *f2 = frost_over(r2, vc);
  CHECK(f2 != nil && over(r2, f2, vc));
  mb_views_use(0);
  mb_views_forget(2);
  CHECK(f2.superview == nil && vc.superview == nil);
  CHECK(views_root == r0);
  CHECK(f0.superview == r0 && over(r0, f0, va));
  CHECK(over(r1b, f1b, vb));
  CHECK(moved(0) == 0);
  CHECK(moved(1) == 0);
  // its slot made again: a root of its own, empty, nothing moved in it; its view, closed, said to none
  PView *r2b = mb_views_root_of(2, fr);
  CHECK(r2b && r2b != r2 && r2b.subviews.count == 0);
  CHECK(moved(2) == 0);
  mb_host_view_close(c);
  CHECK(moved(2) == 0);
  mb_views_forget(2);
  CHECK(views_root == r0);

  // a view gone from the first window to the second: said to each, once
  mb_views_use(1);
  place(a, 50, 50);
  CHECK(va.superview == r1b);
  CHECK(moved(0) == 1);
  CHECK(moved(0) == 0);
  CHECK(moved(1) == 1);
  CHECK(moved(1) == 0);
  // the first window's frame takes its frost of it out; the second's puts one over it in its own root
  mb_views_use(0);
  CHECK(mb_views_frost(1, d0) == 1);
  CHECK(f0.superview == nil && frosts_in(r0) == 0);
  CHECK(moved(0) == 1);
  double both[2 * MB_FROST_N];
  memcpy(both, d1, sizeof d1);
  frost_of(both + MB_FROST_N, a, 50, 50);
  mb_views_use(1);
  CHECK(mb_views_frost(2, both) == 1);
  CHECK(over(r1b, f1b, vb));
  CHECK(over(r1b, frost_over(r1b, va), va));
  CHECK(frosts_in(r1b) == 2 && frosts_in(r0) == 0);
  CHECK_ORDER(r1b, @"v50 f50 v30 f30");
  moved(0);
  moved(1);

  // the second window's views raised in turn, each frame frosting them as painted (two over one, one over the other):
  // each frost just over the view it frosts, over that view's before it; the same frame again moving nothing
  double a_then_b[3 * MB_FROST_N], b_then_a[3 * MB_FROST_N];
  frost_of(a_then_b, a, 50, 50);
  frost_of(a_then_b + MB_FROST_N, a, 60, 60);
  memcpy(a_then_b + 2 * MB_FROST_N, d1, sizeof d1);
  memcpy(b_then_a, d1, sizeof d1);
  memcpy(b_then_a + MB_FROST_N, a_then_b, 2 * sizeof d1);
  mb_views_use(1);
  mb_host_view_tell(b, 5, NULL);
  CHECK_ORDER(r1b, @"v50 f50 f30 v30");
  CHECK(mb_views_frost(3, a_then_b) == 1);
  CHECK_ORDER(r1b, @"v50 f50 f60 v30 f30");
  CHECK(moved(1) == 1);
  CHECK(mb_views_frost(3, a_then_b) == 1);
  CHECK_ORDER(r1b, @"v50 f50 f60 v30 f30");
  CHECK(moved(1) == 0);
  mb_host_view_tell(a, 5, NULL);
  CHECK_ORDER(r1b, @"f50 f60 v30 f30 v50");
  CHECK(mb_views_frost(3, b_then_a) == 1);
  CHECK_ORDER(r1b, @"v30 f30 v50 f50 f60");
  CHECK(moved(1) == 1);
  CHECK(mb_views_frost(3, b_then_a) == 1);
  CHECK_ORDER(r1b, @"v30 f30 v50 f50 f60");
  CHECK(moved(1) == 0);
  CHECK(frosts_in(r0) == 0);
  CHECK(moved(0) == 0);

  // the first window's frame frosting a view gone from it before one in it: that frost put nowhere, the next just over
  // its view in the first's root; and the other way round; the second's left as they were
  mb_views_use(0);
  int32_t g = open_stream();
  place(g, 90, 90);
  PView *vg = box_of(g);
  CHECK(vg.superview == r0);
  double gone_first[2 * MB_FROST_N], gone_last[2 * MB_FROST_N];
  memcpy(gone_first, d1, sizeof d1);
  frost_of(gone_first + MB_FROST_N, g, 90, 90);
  memcpy(gone_last, gone_first + MB_FROST_N, sizeof d1);
  memcpy(gone_last + MB_FROST_N, d1, sizeof d1);
  CHECK(mb_views_frost(2, gone_first) == 1);
  CHECK_ORDER(r0, @"v90 f90");
  CHECK(f0.superview == nil);
  mb_views_use(0);
  CHECK(mb_views_frost(2, gone_last) == 1);
  CHECK_ORDER(r0, @"v90 f90");
  CHECK(over(r0, f0, vg));
  CHECK_ORDER(r1b, @"v30 f30 v50 f50 f60");
  CHECK(moved(1) == 0);
  // closed, and the first's frame frosting none: its root left empty
  mb_host_view_close(g);
  CHECK(vg.superview == nil);
  mb_views_use(0);
  CHECK(mb_views_frost(0, NULL) == 1);
  CHECK(r0.subviews.count == 0);
  CHECK(moved(0) == 1);
  CHECK(moved(1) == 0);

  // closed: said to the window each was in, and the frosts let go of
  mb_views_use(0);
  mb_host_view_close(a);
  mb_host_view_close(b);
  CHECK(va.superview == nil && vb.superview == nil);
  CHECK(moved(0) == 0);
  CHECK(moved(1) == 1);
  mb_views_use(1);
  CHECK(mb_views_frost(0, NULL) == 1);
  CHECK(frosts_in(r1b) == 0 && r1b.subviews.count == 0);
  CHECK(mb_views_count() == 0);
  mb_views_forget(1);
  // (left as made: the first's root alone, in place and empty)
  CHECK(views_root == r0 && r0.subviews.count == 0);
  for (int w = 1; w < MB_WINS; w++) CHECK(views_roots[w] == nil);

  // Full-window frost backdrop geometry, resize/translate sync, duplicate-frame stability, and macOS CABackdropLayer setup.
  {
    mb_views_use(0);
    int32_t fv = open_stream();
    place(fv, 0, 0);
    double big[MB_FROST_N] = {0, 0, 1400, 900, 0, 0, 1400, 900, 0, 0, 0, 0, 12, 1.5, 1, fv};
    CHECK(mb_views_frost(1, big) == 1);
    CHECK(views_frosts[0].count == 1);
    MBFrost *mf = views_frosts[0][0];
    CGRect wantBig = CGRectInset(CGRectMake(0, 0, 1400, 900), -36, -36);
    CHECK(CGRectEqualToRect(mf.backdrop.frame, wantBig));
    CHECK(CGRectEqualToRect(mf.content.frame, CGRectMake(0, 0, 1400, 900)));
    CHECK(moved(0) == 1);
    // Identical frame skips put_frost and reports nothing moved.
    CHECK(mb_views_frost(1, big) == 1);
    CHECK(moved(0) == 0);
    CHECK(CGRectEqualToRect(mf.backdrop.frame, wantBig));
#if TARGET_OS_OSX
    NSNumber *sc = [mf.backdrop valueForKey:@"scale"];
    CHECK(sc && fabs(sc.doubleValue - 0.25) < 1e-6);
    if ([mf.backdrop respondsToSelector:NSSelectorFromString(@"setWindowServerAware:")]) {
      NSNumber *wsa = [mf.backdrop valueForKey:@"windowServerAware"];
      CHECK(wsa && wsa.boolValue);
    }
    if ([mf.backdrop respondsToSelector:NSSelectorFromString(@"setAllowsGroupBlending:")]) {
      NSNumber *agb = [mf.backdrop valueForKey:@"allowsGroupBlending"];
      CHECK(agb && agb.boolValue);
    }
    NSDictionary *acts = mf.backdrop.actions;
    NSNull *no_action = [NSNull null];
    CHECK(acts && acts[@"position"] == no_action && acts[@"bounds"] == no_action &&
          acts[@"frame"] == no_action && acts[@"filters"] == no_action);
#endif
    NSArray *flts12 = mf.backdrop.filters;
    CHECK(flts12.count >= 1);
    NSNumber *rad12 = [flts12[0] valueForKey:@"inputRadius"];
    CHECK(rad12 && fabs(rad12.doubleValue - 12.0) < 1e-6);

    // Resize and translate with clipped box: backdrop.frame tracks content size + reach immediately.
    double movedRect[MB_FROST_N] = {100, 50, 900, 650, 80, 40, 840, 620, 0, 0, 0, 0, 8, 1.0, 1, fv};
    CHECK(mb_views_frost(1, movedRect) == 1);
    CGRect wantMoved = CGRectInset(CGRectMake(0, 0, 840, 620), -24, -24);
    CHECK(CGRectEqualToRect(mf.content.frame, CGRectMake(-20, -10, 840, 620)));
    CHECK(CGRectEqualToRect(mf.backdrop.frame, wantMoved));
    CHECK(moved(0) == 1);
    NSArray *flts8 = mf.backdrop.filters;
    CHECK(flts8.count == 1);
    NSNumber *rad8 = [flts8[0] valueForKey:@"inputRadius"];
    CHECK(rad8 && fabs(rad8.doubleValue - 8.0) < 1e-6);
    CHECK(mb_views_frost(1, movedRect) == 1);
    CHECK(moved(0) == 0);

    // Cleanup so following checks start with an empty root.
    mb_host_view_close(fv);
    CHECK(mb_views_frost(0, NULL) == 1);
    CHECK(r0.subviews.count == 0);
    moved(0);
  }

  // Interleaved frost order [f0(va), f1(vb), f2(va)]: preserves draw order per vid and stays idle on repeat frames.
  {
    mb_views_use(0);
    int32_t va_i = open_stream();
    int32_t vb_i = open_stream();
    place(va_i, 10, 10);
    place(vb_i, 30, 30);
    double aba[3 * MB_FROST_N];
    frost_of(aba, va_i, 10, 10);
    frost_of(aba + MB_FROST_N, vb_i, 30, 30);
    frost_of(aba + 2 * MB_FROST_N, va_i, 20, 20);
    CHECK(mb_views_frost(3, aba) == 1);
    CHECK_ORDER(r0, @"v10 f10 f20 v30 f30");
    moved(0);
    CHECK(mb_views_frost(3, aba) == 1);
    CHECK(moved(0) == 0);
    CHECK_ORDER(r0, @"v10 f10 f20 v30 f30");
    CHECK(mb_views_frost(3, aba) == 1);
    CHECK(moved(0) == 0);
    CHECK_ORDER(r0, @"v10 f10 f20 v30 f30");
    mb_host_view_close(va_i);
    mb_host_view_close(vb_i);
    CHECK(mb_views_frost(0, NULL) == 1);
    CHECK(r0.subviews.count == 0);
    moved(0);
  }

  // mb_views_z tracks live mounted z-order across creation, mb_host_view_tell(..., 5) raise, window scope, and close.
  {
    mb_views_use(0);
    int32_t v_old = open_stream();
    int32_t v_new = open_stream();
    CHECK(v_new > v_old);
    CHECK(mb_views_z(v_old) == 0 && mb_views_z(v_new) == 0);  // unmounted -> 0
    place(v_old, 40, 40);
    place(v_new, 10, 10);
    CHECK(mb_views_z(v_new) > mb_views_z(v_old));
    // Prepending v_new before v_old in paint order raises v_old above v_new (what == 5 / VIEWSTACK):
    // full-window frost placed over the higher-z view sits above both native subviews.
    mb_host_view_tell(v_new, 5, NULL);
    mb_host_view_tell(v_old, 5, NULL);
    CHECK(mb_views_z(v_old) > mb_views_z(v_new));
    int32_t top_vid = mb_views_z(v_old) >= mb_views_z(v_new) ? v_old : v_new;
    double full_f[MB_FROST_N];
    frost_of(full_f, top_vid, 100, 100);
    CHECK(mb_views_frost(1, full_f) == 1);
    CHECK_ORDER(r0, @"v10 v40 f100");
    PView *r1_z = mb_views_root_of(1, fr);
    CHECK(r1_z != nil);
    mb_views_use(1);
    CHECK(current_wid() == 1);
    CHECK(mb_views_z(v_old) == 0 && mb_views_z(v_new) == 0);  // scoped to current_wid()
    mb_views_use(0);
    CHECK(current_wid() == 0);
    mb_views_forget(1);
    CHECK(views_roots[1] == nil);
    mb_host_view_close(v_old);
    CHECK(mb_views_z(v_old) == 0 && mb_views_z(v_new) > 0);
    mb_host_view_close(v_new);
    CHECK(mb_views_frost(0, NULL) == 1);
    CHECK(r0.subviews.count == 0);
    moved(0);
  }

  // apple_webm.h: execute the real embedded <script> in JavaScriptCore to verify `waiting` clears whenever
  // the player is paused, ended, or in quiet-seek mode (never leaving a stuck buffering spinner).
  NSRange s0 = [kWebVideoHTML rangeOfString:@"<script>"];
  NSRange s1 = [kWebVideoHTML rangeOfString:@"</script>"];
  CHECK(s0.location != NSNotFound && s1.location != NSNotFound && s1.location > NSMaxRange(s0));
  if (s0.location != NSNotFound && s1.location != NSNotFound && s1.location > NSMaxRange(s0)) {
    NSString *script = [kWebVideoHTML substringWithRange:NSMakeRange(NSMaxRange(s0), s1.location - NSMaxRange(s0))];
    JSContext *ctx = [JSContext new];
    __block NSString *jsErr = nil;
    ctx.exceptionHandler = ^(JSContext *c, JSValue *e) {
      (void)c;
      jsErr = [e toString];
    };
    [ctx evaluateScript:
             @"var __posted = [], __listeners = {};\n"
              "var __v = {\n"
              "  duration: 10, currentTime: 2, paused: false, ended: false, seeking: false,\n"
              "  muted: false, playbackRate: 1, videoWidth: 640, videoHeight: 360, readyState: 4,\n"
              "  error: null, buffered: { length: 1, start: function(){return 0;}, end: function(){return 5;} },\n"
              "  addEventListener: function(e, fn){ (__listeners[e] = __listeners[e] || []).push(fn); },\n"
              "  removeEventListener: function(){},\n"
              "  pause: function(){ this.paused = true; },\n"
              "  play: function(){ this.paused = false; return { catch: function(){} }; },\n"
              "  load: function(){}\n"
              "};\n"
              "var document = { getElementById: function(){ return __v; } };\n"
              "var window = { webkit: { messageHandlers: { mbvideo: { postMessage: function(o){ __posted.push(o); } } } } };\n"
              "function requestAnimationFrame() {}\n"
              "function __emit(e){ (__listeners[e] || []).forEach(function(fn){ fn(); }); }\n"];
    [ctx evaluateScript:script];
    CHECK(jsErr == nil);
    // 1. Actively playing & stalled -> waiting == true, playing == true.
    [ctx evaluateScript:@"__posted.length = 0; __v.paused = false; __v.ended = false; __emit('waiting');"];
    CHECK([[ctx evaluateScript:@"__posted[__posted.length - 1].waiting"] toBool] == YES);
    CHECK([[ctx evaluateScript:@"__posted[__posted.length - 1].playing"] toBool] == YES);
    // 2. Paused while waiting -> waiting MUST become false (not stuck true).
    [ctx evaluateScript:@"__posted.length = 0; __v.paused = true; __emit('pause');"];
    CHECK([[ctx evaluateScript:@"__posted[__posted.length - 1].waiting"] toBool] == NO);
    CHECK([[ctx evaluateScript:@"__posted[__posted.length - 1].playing"] toBool] == NO);
    // 3. Resumed & stalled, then ended -> waiting MUST become false.
    [ctx evaluateScript:@"__posted.length = 0; __v.paused = false; __emit('waiting');"];
    CHECK([[ctx evaluateScript:@"__posted[__posted.length - 1].waiting"] toBool] == YES);
    [ctx evaluateScript:@"__posted.length = 0; __v.ended = true; __emit('ended');"];
    CHECK([[ctx evaluateScript:@"__posted[__posted.length - 1].waiting"] toBool] == NO);
    CHECK([[ctx evaluateScript:@"__posted[__posted.length - 1].playing"] toBool] == NO);
    // 4. Quiet-seek mode while stalled -> waiting MUST be false.
    [ctx evaluateScript:@"__posted.length = 0; __v.paused = false; __v.ended = false; quiet = {muted:false,rate:1}; __emit('waiting');"];
    CHECK([[ctx evaluateScript:@"__posted[__posted.length - 1].waiting"] toBool] == NO);
    CHECK([[ctx evaluateScript:@"__posted[__posted.length - 1].playing"] toBool] == NO);
    // 5. Normal playback resumes and canplay clears waiting.
    [ctx evaluateScript:@"__posted.length = 0; quiet = null; __emit('canplay');"];
    CHECK([[ctx evaluateScript:@"__posted[__posted.length - 1].waiting"] toBool] == NO);
    CHECK([[ctx evaluateScript:@"__posted[__posted.length - 1].playing"] toBool] == YES);
    CHECK(jsErr == nil);
  }

  // grabPage: grabGen stale suppression, op 23 (give_up_grab) cancel + retry, fail-open, and close suppression
  // across both Page (kind == 2) and Site (kind == 3) views.
  NSImage *img1x1 = make_1x1_image();
  int kinds[2] = {2, 3};
  for (int ki = 0; ki < 2; ki++) {
    int32_t vid = 9000 + ki;
    MBNative *v = [MBNative new];
    v.vid = vid;
    v.kind = kinds[ki];
    v.w = 200;
    v.h = 100;
    MBFakeSnapshotWeb *fake = [MBFakeSnapshotWeb new];
    v.web = (WKWebView *)fake;
    views[@(vid)] = v;

    // 1. op 21 -> op 23 cancel -> stale completion must NOT overwrite still/stillState or emit MB_OUTSIDE_GRAB.
    outside_count = 0;
    request_frame_count = 0;
    mb_host_view_control(vid, 21, 0);
    CHECK(v.stillState == 1);
    CHECK(fake.handlers.count == 1);
    int gen_after_first = v.grabGen;
    mb_host_view_control(vid, 23, 0);
    CHECK(v.stillState == 0);
    CHECK(v.grabGen == gen_after_first + 1);
    // op 23 when stillState != 1 is a no-op.
    int gen_after_cancel = v.grabGen;
    mb_host_view_control(vid, 23, 0);
    CHECK(v.stillState == 0 && v.grabGen == gen_after_cancel);
    fake.handlers[0](img1x1, nil);
    CHECK(v.stillState == 0);
    CHECK(v.still == nil);
    CHECK(outside_count == 0);

    // 2. Cancel + immediate retry: stale callback dropped, second callback commits PNG & emits OUTSIDE_GRAB +1.
    [fake.handlers removeAllObjects];
    outside_count = 0;
    request_frame_count = 0;
    mb_host_view_control(vid, 21, 0);
    mb_host_view_control(vid, 23, 0);
    mb_host_view_control(vid, 21, 0);
    CHECK(fake.handlers.count == 2);
    CHECK(v.stillState == 1);
    fake.handlers[0](img1x1, nil);
    CHECK(v.stillState == 1 && v.still == nil && outside_count == 0);
    fake.handlers[1](img1x1, nil);
    CHECK(v.stillState == 2 && v.still.length > 0);
    CHECK(outside_count == 1 && outside_last_kind == MB_OUTSIDE_GRAB && outside_last_id == vid && outside_last_state == 1);
    CHECK(request_frame_count == 1);
    // op 23 after completion (stillState == 2) must leave completed grab intact.
    int gen_done = v.grabGen;
    mb_host_view_control(vid, 23, 0);
    CHECK(v.stillState == 2 && v.still.length > 0 && v.grabGen == gen_done);

    // 3. Fail-open on zero size bumps grabGen so an earlier pending snapshot cannot clobber the -1 state.
    [fake.handlers removeAllObjects];
    outside_count = 0;
    request_frame_count = 0;
    mb_host_view_control(vid, 21, 0);
    CHECK(fake.handlers.count == 1);
    v.w = 0;
    mb_host_view_control(vid, 21, 0);
    CHECK(v.stillState == -1 && v.still == nil);
    CHECK(outside_count == 1 && outside_last_kind == MB_OUTSIDE_GRAB && outside_last_id == vid && outside_last_state == -1);
    CHECK(request_frame_count == 1);
    fake.handlers[0](img1x1, nil);
    CHECK(v.stillState == -1 && v.still == nil && outside_count == 1);

    // 4. Closing the view suppresses any in-flight grabPage completion.
    v.w = 200;
    [fake.handlers removeAllObjects];
    outside_count = 0;
    request_frame_count = 0;
    mb_host_view_control(vid, 21, 0);
    CHECK(fake.handlers.count == 1 && v.stillState == 1);
    mb_host_view_close(vid);
    CHECK(v.closed == YES);
    fake.handlers[0](img1x1, nil);
    CHECK(v.still == nil && outside_count == 0);
  }
}

// A NUL-ended UTF-16 copy of `s` for the host's calls (kept: the test's strings live as long as it runs).
static uint16_t *u16(NSString *s) {
  NSUInteger n = s.length;
  uint16_t *out = calloc(n + 1, sizeof(uint16_t));
  [s getCharacters:out range:NSMakeRange(0, n)];
  return out;
}

// A navigation as WebKit would decide it (its own are made by WebKit alone): its request, its type, its frame the main
// one (none said).
@interface MBFakeNavAction : WKNavigationAction
@property(nonatomic, copy) NSURLRequest *fakeRequest;
@property(nonatomic) WKNavigationType fakeType;
@end
@implementation MBFakeNavAction
- (NSURLRequest *)request {
  return self.fakeRequest;
}
- (WKNavigationType)navigationType {
  return self.fakeType;
}
- (WKFrameInfo *)targetFrame {
  return nil;
}
@end

// What browser `v` decides of its main frame going to `url` by a navigation of `type`: allowed or not.
static BOOL decide_nav(MBNative *v, NSString *url, WKNavigationType type) {
  MBFakeNavAction *a = [MBFakeNavAction new];
  a.fakeRequest = [NSURLRequest requestWithURL:[NSURL URLWithString:url]];
  a.fakeType = type;
  __block int got = -1;
  [v webView:v.web
      decidePolicyForNavigationAction:a
                      decisionHandler:^(WKNavigationActionPolicy p) {
                        got = p == WKNavigationActionPolicyAllow;
                      }];
  CHECK(got >= 0);
  return got == 1;
}

// The last thing browser `v` said to the app, as JSON, taken.
static NSDictionary *last_said(MBNative *v) {
  NSString *s = v.said.lastObject;
  [v.said removeAllObjects];
  return s ? [NSJSONSerialization JSONObjectWithData:[s dataUsingEncoding:NSUTF8StringEncoding] options:0 error:nil] : nil;
}

// A browser's partitions (each its own data store, made anew once dropped), its zones to leave by and whether a
// person's gesture set a link left by off.
static void run_browser_partitions(void) {
  // zones as the hosts match them (url_parts.h)
  const char *zs[] = {"app.example", "[::1]", "10.0.0.1", "Upper.Example."};
  CHECK(mb_url_in_zones("https://app.example/x", zs, 4));
  CHECK(mb_url_in_zones("HTTPS://A.B.APP.EXAMPLE.:8443/cb?code=1", zs, 4));
  CHECK(mb_url_in_zones("https://user:pw@app.example@evil.example/", zs, 4) == 0);
  CHECK(mb_url_in_zones("https://evil.example/@app.example", zs, 4) == 0);
  CHECK(mb_url_in_zones("https://notapp.example/", zs, 4) == 0);
  CHECK(mb_url_in_zones("https://app.example.evil.example/", zs, 4) == 0);
  CHECK(mb_url_in_zones("http://[::1]:8080/", zs, 4));
  CHECK(mb_url_in_zones("http://10.0.0.1/", zs, 4));
  CHECK(mb_url_in_zones("http://110.0.0.1/", zs, 4) == 0);
  CHECK(mb_url_in_zones("https://x.upper.example/", zs, 4));
  CHECK(mb_url_in_zones("mailto:a@app.example", zs, 4) == 0);
  // an IPv6 address in any of its forms, an IP zone only itself (never a name ending in it)
  CHECK(mb_url_in_zones("http://[0:0::1]/", zs, 4) && mb_url_in_zones("http://[0:0:0:0:0:0:0:1]:8080/", zs, 4));
  CHECK(mb_url_in_zones("http://[::2]/", zs, 4) == 0);
  const char *ipz[] = {"10.0.0.2", "[0:0::1]", "::ffff:10.0.0.1", "0.0.1", "b\303\274cher.example"};
  CHECK(mb_url_in_zones("http://a.10.0.0.2/", ipz, 5) == 0 && mb_url_in_zones("http://10.0.0.2/", ipz, 5));
  CHECK(mb_url_in_zones("http://0.0.1/", ipz, 5) == 0 && mb_url_in_zones("https://xn--bcher-kva.example/", ipz, 5) == 0);
  CHECK(mb_url_in_zones("http://[::1]/", ipz, 3) && mb_url_in_zones("http://[::FFFF:a00:1]/", ipz, 3));
  char c6[64];
  CHECK(mb_ip6_canon("::1", 3, c6, sizeof c6) && !strcmp(c6, "0:0:0:0:0:0:0:1"));
  CHECK(mb_ip6_canon("::ffff:1.2.3.4", 14, c6, sizeof c6) && !strcmp(c6, "0:0:0:0:0:ffff:102:304"));
  for (NSString *bad6 in @[ @":::", @"1:", @"1:2:3:4:5:6:7:8:9", @"::1.2.3.04", @"g::1", @"1::2::3", @"fe80::1%eth0" ])
    CHECK(mb_ip6_canon(bad6.UTF8String, strlen(bad6.UTF8String), c6, sizeof c6) == 0);
  // what a log says of an address: its scheme, its host and port as checked, nothing else
  char said[128];
  CHECK(!strcmp(mb_url_said("https://u:p@Example.com:8443/p?code=secret#f", said, sizeof said), "https://example.com:8443"));
  CHECK(!strcmp(mb_url_said("myapp://return/path?token=secret", said, sizeof said), "myapp://return"));
  CHECK(!strcmp(mb_url_said("mailto:someone@example.com?subject=x", said, sizeof said), "mailto:"));
  CHECK(!strcmp(mb_url_said("no scheme here", said, sizeof said), "-"));
  CHECK(!strcmp(mb_url_said("https://ex%41mple.com/x", said, sizeof said), "https://-"));
  CHECK(!strcmp(mb_url_said("https://a.example:80x/", said, sizeof said), "https://-"));
  CHECK(!strcmp(mb_url_said("https://[0:0::1]:8080/p?q", said, sizeof said), "https://[0:0:0:0:0:0:0:1]:8080"));
  // control characters, raw or escaped, in what the app sends
  CHECK(mb_text_has_control("{\"partition\":\"a\\u0000b\"}") && mb_text_has_control("{\"partition\":\"a\\u001F\"}"));
  CHECK(mb_text_has_control("{\"partition\":\"a\\u007f\"}") && mb_text_has_control("{\"partition\":\"a\\n\"}"));
  CHECK(!mb_text_has_control("{\"partition\":\"a\\\\u0000\"}") && !mb_text_has_control("{\"partition\":\"caf\\u00e9\"}"));
  // partitions: one store each, the same for the same; the default's none of theirs
  int32_t a1 = mb_host_view_open(5, u16(@"https://example.invalid/\n{\"partition\":\"alice\"}"));
  int32_t a2 = mb_host_view_open(5, u16(@"https://example.invalid/\n{\"partition\":\"alice\"}"));
  int32_t b1 = mb_host_view_open(5, u16(@"https://example.invalid/\n{\"partition\":\"bob\",\"leave_zones\":[\"app.example\"]}"));
  int32_t d = mb_host_view_open(5, u16(@"https://example.invalid/"));
  CHECK(a1 > 0 && a2 > 0 && b1 > 0 && d > 0);
  // settings a host cannot keep as asked: none opened (not one JSON object, something after it, a field of another
  // type, a partition with a control character in it)
  for (NSString *bad in @[
         @"not json", @"{\"partition\":\"alice\"} x", @"{\"partition\":\"alice\"}{}", @"[\"alice\"]",
         @"{\"partition\":1}", @"{\"partition\":null}", @"{\"leave_zones\":\"app.example\"}",
         @"{\"leave_zones\":[\"a.example\",2]}", @"{\"partition\":\"a\\u0000b\"}", @"{\"partition\":\"a\\u007fb\"}",
         @"{\"partition\":\"a\\nb\"}"
       ])
    CHECK(mb_host_view_open(5, u16([@"https://example.invalid/\n" stringByAppendingString:bad])) == 0);
  MBNative *va1 = views[@(a1)], *va2 = views[@(a2)], *vb = views[@(b1)], *vd = views[@(d)];
  WKWebsiteDataStore *alice = va1.web.configuration.websiteDataStore;
  CHECK(alice == va2.web.configuration.websiteDataStore && alice == browser_store(@"alice", NO));
  CHECK(alice != vb.web.configuration.websiteDataStore && alice != vd.web.configuration.websiteDataStore);
  CHECK(vb.web.configuration.websiteDataStore != vd.web.configuration.websiteDataStore);
  CHECK(!alice.persistent && !vb.web.configuration.websiteDataStore.persistent);
  CHECK([vb.partition isEqualToString:@"bob"] && vb.zones.count == 1 && va1.zones.count == 0);
  // dropped: a browser of it opened after has a new store; the others' kept
  WKWebsiteDataStore *bob = browser_store(@"bob", NO);
  mb_host_browser_drop_partition(u16(@"alice"));
  int32_t a3 = mb_host_view_open(5, u16(@"https://example.invalid/\n{\"partition\":\"alice\"}"));
  CHECK(a3 > 0 && views[@(a3)].web.configuration.websiteDataStore != alice);
  CHECK(browser_store(@"bob", NO) == bob);
  // its zones: a main frame going into one (a link, a script, a redirect) left by, not loaded; another followed
  CHECK(!decide_nav(vb, @"https://login.app.example/cb?code=1", WKNavigationTypeLinkActivated));
  NSDictionary *e = last_said(vb);
  // (no gesture said, a link activated included: WebKit gives no word of a person's input, a script's a.click() alike)
  CHECK([e[@"leave"] isEqualToString:@"https://login.app.example/cb?code=1"] && e[@"gesture"] && ![e[@"gesture"] boolValue]);
  CHECK(!decide_nav(vb, @"https://app.example/", WKNavigationTypeOther));
  e = last_said(vb);
  CHECK(e[@"leave"] && ![e[@"gesture"] boolValue]);
  CHECK(decide_nav(vb, @"https://other.example/", WKNavigationTypeOther));
  CHECK(last_said(vb) == nil);
  // another scheme left by: no gesture, a link activated or not
  CHECK(!decide_nav(vb, @"myapp://open", WKNavigationTypeOther));
  CHECK(![last_said(vb)[@"gesture"] boolValue]);
  CHECK(!decide_nav(vb, @"myapp://open", WKNavigationTypeLinkActivated));
  CHECK(![last_said(vb)[@"gesture"] boolValue]);
  // a form sent is no gesture WebKit vouches for (a script's form.submit() is one too)
  CHECK(!decide_nav(vb, @"https://app.example/form", WKNavigationTypeFormSubmitted));
  CHECK(![last_said(vb)[@"gesture"] boolValue]);
  CHECK(!decide_nav(vb, @"https://app.example/form", WKNavigationTypeFormResubmitted));
  CHECK(![last_said(vb)[@"gesture"] boolValue]);
  // a redirect (WebKit's Other) is no person's gesture, even right after a person's link: none taken over
  CHECK(decide_nav(vb, @"https://other.example/start", WKNavigationTypeLinkActivated));
  CHECK(!decide_nav(vb, @"https://app.example/after-302", WKNavigationTypeOther));
  CHECK(![last_said(vb)[@"gesture"] boolValue]);
  // zones past any fixed count all kept
  NSMutableString *many = [NSMutableString stringWithString:@"{\"leave_zones\":["];
  for (int i = 0; i < 100; i++) [many appendFormat:@"%@\"z%d.example\"", i ? @"," : @"", i];
  [many appendString:@"]}"];
  int32_t mz = mb_host_view_open(5, u16([@"https://example.invalid/\n" stringByAppendingString:many]));
  CHECK(mz > 0 && views[@(mz)].zones.count == 100);
  CHECK(!decide_nav(views[@(mz)], @"https://a.z99.example/", WKNavigationTypeLinkActivated));
  mb_host_view_close(mz);
  // a partition dropped that no browser may have: ignored, the others' stores kept
  NSUInteger stores = browser_stores.count;
  mb_host_browser_drop_partition(u16(@"bob\n"));
  CHECK(browser_stores.count == stores && browser_store(@"bob", NO) == bob);
  // the default's (no zones) follows them
  CHECK(decide_nav(vd, @"https://app.example/", WKNavigationTypeLinkActivated));
  for (NSNumber *id_ in @[ @(a1), @(a2), @(a3), @(b1), @(d) ]) mb_host_view_close(id_.intValue);
}

// A browser's view (kind 5): http(s) only, nothing of the app's in its page, its data its own, and the same web view as
// it moves between windows.
static void run_browser(void) {
  CGRect fr = CGRectMake(0, 0, 800, 600);
  // its rule for where its page may go
  CHECK([mb_browser_rule([NSURL URLWithString:@"https://example.com/x"]) isEqualToString:@"go"]);
  CHECK([mb_browser_rule([NSURL URLWithString:@"HTTP://example.com"]) isEqualToString:@"go"]);
  CHECK([mb_browser_rule([NSURL URLWithString:@"about:blank"]) isEqualToString:@"go"]);
  CHECK([mb_browser_rule([NSURL URLWithString:@"about:config"]) isEqualToString:@"stop"]);
  CHECK([mb_browser_rule([NSURL URLWithString:@"file:///etc/passwd"]) isEqualToString:@"file"]);
  CHECK([mb_browser_rule([NSURL URLWithString:@"javascript:alert(1)"]) isEqualToString:@"stop"]);
  CHECK([mb_browser_rule([NSURL URLWithString:@"data:text/html,x"]) isEqualToString:@"stop"]);
  CHECK([mb_browser_rule([NSURL URLWithString:@"blob:https://example.com/1"]) isEqualToString:@"stop"]);
  CHECK([mb_browser_rule([NSURL URLWithString:@"https:///nohost"]) isEqualToString:@"stop"]);
  CHECK([mb_browser_rule([NSURL URLWithString:@"mailto:a@example.com"]) isEqualToString:@"leave"]);
  CHECK([mb_browser_rule([NSURL URLWithString:@"tel:+15550100"]) isEqualToString:@"leave"]);
  // a first address not http(s): none opened
  for (NSString *bad in @[ @"file:///etc/passwd", @"javascript:alert(1)", @"data:text/html,x", @"about:blank", @"mailto:a@b.c",
                           @"https://:443/", @"https://user:pass@example.com/", @"https:///x", @"https://::443/",
                           @"https://a:b:443/", @"https://example.com:80x/" ])
    CHECK(mb_host_view_open(5, u16(bad)) == 0);
  for (NSString *good in @[ @"https://[::1]:8080/", @"https://example.com:/", @"http://127.0.0.1:8443/x?y#z" ]) {
    int32_t g = mb_host_view_open(5, u16(good));
    CHECK(g > 0);
    mb_host_view_close(g);
  }
  int32_t b = mb_host_view_open(5, u16(@"https://example.invalid/"));
  CHECK(b > 0);
  MBNative *v = views[@(b)];
  CHECK(v && v.kind == 5 && v.web);
  // nothing of the app's in its page: no host script, no audio hook; its own data store, kept nowhere
  CHECK(v.web.configuration.userContentController.userScripts.count == 0);
  CHECK(v.audioTok.length == 0);
  CHECK(v.web.UIDelegate == v && v.web.navigationDelegate == v);
  CHECK(v.web.configuration.websiteDataStore == browser_store(@"", NO));
  CHECK(browser_store(@"", NO) != page_store() && !browser_store(@"", NO).persistent);
  // a script for its page refused
  mb_host_view_tell(b, 1, u16(@"window.webkit.messageHandlers.invar.postMessage(document.cookie)"));
  CHECK(v.scripts.count == 0);
  // its page's process gone: said
  [v webViewWebContentProcessDidTerminate:v.web];
  CHECK([v.pageError isEqualToString:@"the page's process ended"]);
  // moved window 0 -> 2 -> 0: the same web view, in each window's root in turn
  PView *w0 = mb_views_root_of(0, fr), *w2 = mb_views_root_of(2, fr);
  WKWebView *web = v.web;
  mb_views_use(0);
  place(b, 10, 10);
  CHECK(v.box.superview == w0 && v.wid == 0 && v.web == web);
  mb_views_use(2);
  place(b, 20, 20);
  CHECK(v.box.superview == w2 && v.wid == 2 && v.web == web && v.content == web);
  mb_views_use(0);
  place(b, 30, 30);
  CHECK(v.box.superview == w0 && v.wid == 0 && v.web == web);
  CHECK(w2.subviews.count == 0 || ![w2.subviews containsObject:v.box]);
  mb_host_view_close(b);
  CHECK(v.closed && !v.browserWatched && v.web == nil);
  mb_views_forget(2);
}

// A cookie set in `store` (for example.invalid), waited on.
static void set_cookie(WKWebsiteDataStore *store, NSString *name, NSString *value) {
  NSHTTPCookie *c = [NSHTTPCookie cookieWithProperties:@{
    NSHTTPCookieName : name,
    NSHTTPCookieValue : value,
    NSHTTPCookieDomain : @"example.invalid",
    NSHTTPCookiePath : @"/",
    NSHTTPCookieExpires : [NSDate dateWithTimeIntervalSinceNow:3600]
  }];
  __block BOOL done = NO;
  [store.httpCookieStore setCookie:c completionHandler:^{
    done = YES;
  }];
  views_pump_until(^BOOL { return done; }, 10.0);
  CHECK(done);
}

// How many cookies `store` has, waited on (-1: not told).
static int cookies_of(WKWebsiteDataStore *store) {
  __block int n = -1;
  [store.httpCookieStore getAllCookies:^(NSArray<NSHTTPCookie *> *all) {
    n = (int)all.count;
  }];
  views_pump_until(^BOOL { return n >= 0; }, 10.0);
  return n;
}

// A new window its page asks for, as WebKit would hand it to the UI delegate: its request (`method`), the main frame.
static void new_window(MBNative *v, NSString *url, NSString *method) {
  MBFakeNavAction *a = [MBFakeNavAction new];
  NSMutableURLRequest *r = [NSMutableURLRequest requestWithURL:[NSURL URLWithString:url]];
  r.HTTPMethod = method;
  a.fakeRequest = r;
  a.fakeType = WKNavigationTypeLinkActivated;
  WKWebViewConfiguration *c = [WKWebViewConfiguration new];
  WKWindowFeatures *f = nil;
  CHECK([v webView:v.web createWebViewWithConfiguration:c forNavigationAction:a windowFeatures:f] == nil);
}

// What a browser asks beyond its partition and zones: read as browser_settings.h reads it, its partition kept on the
// device in a store of a hash's identifier, deleted when dropped (at once, or as its last browser closes), its new
// windows told to the app (http(s) alone), its background, its load stopped, its progress said, find in its page.
// Whether `partition`'s store kept on the device is being deleted (this run's word of it).
static BOOL deleting(NSString *partition) { return [browser_deleting containsObject:browser_store_id(partition).UUIDString]; }

static void run_browser_more(void) {
  // (no tombstone of a run of this test before: what is checked is this run's)
  // (this test's partitions' tombstones of a run of it before alone: never another program's)
  NSArray<NSString *> *mine = @[ @"carol", @"dave", @"erin", @"frank", @"gina" ];
  for (NSString *p in mine) browser_tombstone(browser_store_id(p).UUIDString, NO);
  // (in a pool of its own: what WebKit hands back is let go of with it, as an app's run loop lets it go each turn,
  // so the store deleted is no longer held when its deletion is waited on)
  int32_t p1 = 0, p2 = 0, p3 = 0, p4 = 0, p6 = 0;
  __block MBNative *v2 = nil, *v4 = nil;
  @autoreleasepool {
    for (NSString *bad in @[
           @"{\"partition\":\"a\",\"persistent\":1}", @"{\"persistent\":\"true\"}", @"{\"open_tab\":null}",
           @"{\"hover\":[]}", @"{\"bg\":-1}", @"{\"bg\":1.5}", @"{\"bg\":4294967296}", @"{\"bg\":\"#fff\"}",
           @"{\"bg\":true}"
         ])
      CHECK(mb_host_view_open(5, u16([@"https://example.invalid/\n" stringByAppendingString:bad])) == 0);
    // the identifier: a hash's (version 8, RFC 9562 variant), the same for the same partition, never another's
    NSUUID *ia = browser_store_id(@"alice"), *ib = browser_store_id(@"bob");
    uuid_t ua;
    [ia getUUIDBytes:ua];
    CHECK([ia isEqual:browser_store_id(@"alice")] && ![ia isEqual:ib]);
    CHECK((ua[6] >> 4) == 8 && (ua[8] & 0xC0) == 0x80);
    CHECK([ia.UUIDString rangeOfString:@"alice"].location == NSNotFound);
    // persistent: a named partition's alone; its store not the run's one of the same partition
    p1 = mb_host_view_open(5, u16(@"https://example.invalid/\n{\"partition\":\"carol\",\"persistent\":true,\"open_tab\":true,\"bg\":255}"));
    p2 = mb_host_view_open(5, u16(@"https://example.invalid/\n{\"partition\":\"carol\"}"));
    p3 = mb_host_view_open(5, u16(@"https://example.invalid/\n{\"persistent\":true}"));
    CHECK(p1 > 0 && p2 > 0 && p3 > 0);
    MBNative *v1 = views[@(p1)], *v3 = views[@(p3)];
    v2 = views[@(p2)];
    CHECK(v1.persistent && !v2.persistent && !v3.persistent && v1.openTab && !v2.openTab);
    CHECK(v1.web.configuration.websiteDataStore != v2.web.configuration.websiteDataStore);
    CHECK(!v2.web.configuration.websiteDataStore.persistent && !v3.web.configuration.websiteDataStore.persistent);
    if (@available(macOS 14.0, *)) {
      CHECK(v1.web.configuration.websiteDataStore.persistent);
      CHECK([v1.web.configuration.websiteDataStore.identifier isEqual:browser_store_id(@"carol")]);
    }
    CHECK(v1.web.allowsBackForwardNavigationGestures);
    // its new windows: http(s) told as tabs (with no gesture: WebKit says none), nothing loaded here; the rest never
    new_window(v1, @"https://tab.example/x?y=1", @"GET");
    NSDictionary *e = last_said(v1);
    CHECK([e[@"open_tab"] isEqualToString:@"https://tab.example/x?y=1"] && e[@"gesture"] && ![e[@"gesture"] boolValue]);
    for (NSString *bad in @[ @"about:blank", @"javascript:alert(1)", @"file:///etc/passwd", @"data:text/html,x" ]) {
      new_window(v1, bad, @"GET");
      CHECK(last_said(v1) == nil);
    }
    // (a form sent to a new window whose data WebKit does not hand over: not told, said why, as before)
    new_window(v1, @"https://tab.example/form", @"POST");
    CHECK(last_said(v1) == nil && v1.pageError.length > 0);
    // a browser that asked for none: its new window in this view, as before (nothing told)
    new_window(v2, @"https://tab.example/", @"GET");
    CHECK(last_said(v2) == nil);
    // its progress said with where it is; its load stopped; its background; find: none of them crash or run a script
    // (its progress watched as its title is: a change of it a frame, read into its state; the test's strings carry none
    // back to read)
    CHECK([browser_watched() containsObject:@"estimatedProgress"]);
    mb_host_view_control(p1, 12, 0);
    mb_host_view_tell(p1, 8, u16(@"471604991"));
  #if TARGET_OS_OSX
    NSColor *set = v1.web.underPageBackgroundColor;
    CHECK(set && fabs(set.alphaComponent - 1.0) < 1e-6 && fabs(set.redComponent - 0x1C / 255.0) < 1e-3);
    // (words that are no colour change nothing: not black, not transparent)
    for (NSString *bad in @[ @"-1", @"", @"garbage", @"123abc", @"4294967296", @"+5", @" 5", @"1.0", @"12345678901" ]) {
      mb_host_view_tell(p1, 8, u16(bad));
      CHECK([v1.web.underPageBackgroundColor isEqual:set]);
    }
  #endif
    mb_host_view_tell(p1, 9, u16(@"fneedle"));
    mb_host_view_tell(p1, 9, u16(@"bneedle"));
    mb_host_view_tell(p1, 9, u16(@""));
    CHECK(v1.scripts.count == 0 && v1.web.configuration.userContentController.userScripts.count == 0);
    // a cookie in carol's store kept on the device: another browser of carol's (kept) has it, the run's store of carol
    // and another partition's none
    int32_t p5 = mb_host_view_open(5, u16(@"https://example.invalid/\n{\"partition\":\"carol\",\"persistent\":true}"));
    p6 = mb_host_view_open(5, u16(@"https://example.invalid/\n{\"partition\":\"erin\",\"persistent\":true}"));
    CHECK(p5 > 0 && p6 > 0);
    WKWebsiteDataStore *carol = v1.web.configuration.websiteDataStore;
    CHECK(views[@(p5)].web.configuration.websiteDataStore == carol);
    set_cookie(carol, @"sid", @"carol-1");
    CHECK(cookies_of(views[@(p5)].web.configuration.websiteDataStore) == 1);
    CHECK(cookies_of(v2.web.configuration.websiteDataStore) == 0 && cookies_of(views[@(p6)].web.configuration.websiteDataStore) == 0);
    // (erin's before carol's drop: kept whole by it)
    set_cookie(views[@(p6)].web.configuration.websiteDataStore, @"sid", @"erin");
    // dropped while its browsers are open: their data cleared at once, its store being deleted till the last closes
    mb_host_browser_drop_partition(u16(@"carol"));
    CHECK([browser_tombstones() containsObject:browser_store_id(@"carol").UUIDString]);
    // (a file on the device, there before the drop returned)
    CHECK(access(browser_tombstone_path(browser_store_id(@"carol").UUIDString).fileSystemRepresentation, F_OK) == 0);
    CHECK(deleting(@"carol"));
    // removeDataOfTypes: completes asynchronously in WebKit's NetworkProcess; wait for cookies to drain.
    int carol_left = cookies_of(carol);
    for (CFAbsoluteTime end = CFAbsoluteTimeGetCurrent() + 10.0; carol_left > 0 && CFAbsoluteTimeGetCurrent() < end;) {
      CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.02, true);
      carol_left = cookies_of(carol);
    }
    CHECK(carol_left == 0);
    // a new sign-in meanwhile: the run's store of carol, never the one being deleted; its deletion goes on
    p4 = mb_host_view_open(5, u16(@"https://example.invalid/\n{\"partition\":\"carol\",\"persistent\":true}"));
    v4 = views[@(p4)];
    CHECK(p4 > 0 && !v4.persistent && v4.web.configuration.websiteDataStore != carol);
    CHECK(!v4.web.configuration.websiteDataStore.persistent && deleting(@"carol"));
    set_cookie(v4.web.configuration.websiteDataStore, @"sid", @"carol-2");
    // (the old browser's late writes stay in the old store, never the new sign-in's)
    set_cookie(carol, @"late", @"old");
    CHECK(cookies_of(v4.web.configuration.websiteDataStore) == 1);
    mb_host_view_close(p1);
    CHECK(deleting(@"carol"));
    mb_host_view_close(p5);
  }
  // (deleted once WebKit has let go of it: waited on, not guessed)
  views_pump_until(^BOOL { return !deleting(@"carol"); }, 10.0);
  CHECK(!deleting(@"carol") && browser_stores[browser_store_key(@"carol", YES)] == nil);
  @autoreleasepool {
    // deleted: kept on the device anew, with nothing of the old sign-in's, the run's store of the new one untouched
    int32_t p7 = mb_host_view_open(5, u16(@"https://example.invalid/\n{\"partition\":\"carol\",\"persistent\":true}"));
    CHECK(p7 > 0 && views[@(p7)].persistent);
    if (@available(macOS 14.0, *)) CHECK(views[@(p7)].web.configuration.websiteDataStore.persistent);
    CHECK(cookies_of(views[@(p7)].web.configuration.websiteDataStore) == 0);
    CHECK(cookies_of(v4.web.configuration.websiteDataStore) == 1);
    // erin's (another partition) untouched by carol's drop and deletion
    CHECK(cookies_of(views[@(p6)].web.configuration.websiteDataStore) == 1);
    CHECK(![browser_tombstones() containsObject:browser_store_id(@"carol").UUIDString]);
    CHECK(access(browser_tombstone_path(browser_store_id(@"carol").UUIDString).fileSystemRepresentation, F_OK) != 0);
    for (NSNumber *id_ in @[ @(p4), @(p6), @(p7) ]) mb_host_view_close(id_.intValue);
  }
  // none open: deleted at once (none there is none to delete), WebKit's store of identifiers never touched before
  // in this process aside
  mb_host_browser_drop_partition(u16(@"dave"));
  CHECK(deleting(@"dave"));
  views_pump_until(^BOOL { return !deleting(@"dave"); }, 10.0);
  CHECK(!deleting(@"dave"));
  // dropped again while its deletion is under way: one deletion at a time, done again after (what it did may be what
  // was before the second drop), then no longer being deleted
  mb_host_browser_drop_partition(u16(@"frank"));
  mb_host_browser_drop_partition(u16(@"frank"));
  NSString *frank = browser_store_id(@"frank").UUIDString;
  if (@available(macOS 14.0, *)) CHECK([browser_deleting_now containsObject:frank] && browser_drops_of[frank].intValue == 2);
  views_pump_until(^BOOL { return !deleting(@"frank"); }, 10.0);
  CHECK(!deleting(@"frank") && ![browser_deleting_now containsObject:frank] && ![browser_tombstones() containsObject:frank]);
  // a run that ended before its deletion was done (its tombstone left, a cookie still in the store): the next run
  // never takes it up again, deletes it as it starts using browsers, and keeps it anew once that is done
  if (@available(macOS 14.0, *)) {
    NSString *gina = browser_store_id(@"gina").UUIDString;
    @autoreleasepool {
      set_cookie([WKWebsiteDataStore dataStoreForIdentifier:browser_store_id(@"gina")], @"sid", @"gina-old");
    }
    browser_tombstone(gina, YES);
    browser_swept = NO;  // (a new run, as far as the tombstones go)
    int32_t g1 = mb_host_view_open(5, u16(@"https://example.invalid/\n{\"partition\":\"gina\",\"persistent\":true}"));
    CHECK(g1 > 0 && !views[@(g1)].persistent && deleting(@"gina"));
    mb_host_view_close(g1);
    views_pump_until(^BOOL { return !deleting(@"gina"); }, 10.0);
    CHECK(!deleting(@"gina") && ![browser_tombstones() containsObject:gina]);
    @autoreleasepool {
      int32_t g2 = mb_host_view_open(5, u16(@"https://example.invalid/\n{\"partition\":\"gina\",\"persistent\":true}"));
      CHECK(g2 > 0 && views[@(g2)].persistent && cookies_of(views[@(g2)].web.configuration.websiteDataStore) == 0);
      mb_host_view_close(g2);
    }
  }
  for (NSString *p in @[ @"carol", @"erin", @"gina" ]) mb_host_browser_drop_partition(u16(p));
  views_pump_until(^BOOL { return browser_deleting.count == 0; }, 10.0);
  CHECK(browser_deleting.count == 0);
  for (NSString *p in mine) CHECK(![browser_tombstones() containsObject:browser_store_id(p).UUIDString]);
  mb_host_view_close(p2);
  mb_host_view_close(p3);
}

// ---- a browser's downloads: a server of the test's own on the loopback, its pages setting downloads off as the open
// web's do (a link with `download`, a blob's, an attachment, a type no web view shows); none written, each told only
// where the app asked and only for an http(s) address, its name made safe ----

static int dl_server_fd, dl_server_port;
static char dl_tag[64];  // (in every name the server suggests: looked for on the disk after)

static void dl_reply(int c, const char *type, const char *extra, const char *body) {
  char head[1024];
  int n = snprintf(head, sizeof head,
                   "HTTP/1.1 200 OK\r\nContent-Type: %s\r\nContent-Length: %zu\r\n%sConnection: close\r\n\r\n", type,
                   strlen(body), extra);
  if (n > 0) (void)!write(c, head, (size_t)n);
  (void)!write(c, body, strlen(body));
}

// How often /cached and the script in it were asked for, and what the last request of each said of caches: `fresh` that
// none may answer (Cache-Control: no-cache), `known` that only a change is wanted (If-None-Match).
typedef struct {
  int asked, fresh, known;
} CacheAsk;
static CacheAsk cache_asks[2];
static pthread_mutex_t cache_lock = PTHREAD_MUTEX_INITIALIZER;
static CacheAsk cache_ask(int script) {
  pthread_mutex_lock(&cache_lock);
  CacheAsk a = cache_asks[script];
  pthread_mutex_unlock(&cache_lock);
  return a;
}

static void *dl_serve(void *arg) {
  (void)arg;
  for (;;) {
    int c = accept(dl_server_fd, NULL, NULL);
    if (c < 0) {
      // (a connection let go of before it was taken, a signal: the next one still served)
      if (errno == EINTR || errno == ECONNABORTED) continue;
      return NULL;
    }
    // (a web view lets go of a download it turned down while the reply is written: a write that fails, not a SIGPIPE
    // that ends the test; a connection it opened ahead and sent nothing on (a preconnect) let go of after a second, not
    // waited on for good with every load after it)
    int one = 1;
    (void)setsockopt(c, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
    struct timeval rt = {.tv_sec = 1, .tv_usec = 0};
    (void)setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, &rt, sizeof rt);
    char req[4096];
    ssize_t n = read(c, req, sizeof req - 1);
    if (n <= 0) {
      // (closed, or nothing asked within the second: no reply to a connection nobody reads)
      close(c);
      continue;
    }
    req[n] = 0;
    char path[512] = "";
    sscanf(req, "GET %511s", path);
    char extra[512], body[2048];
    if (!strcmp(path, "/link")) {
      // (a link with `download`, clicked by its page's script as soon as it is read)
      snprintf(body, sizeof body,
               "<html><body><a id=a href='/file/%s.bin' download='../../.%s.bin'>x</a>"
               "<script>document.getElementById('a').click()</script></body></html>", dl_tag, dl_tag);
      dl_reply(c, "text/html", "", body);
    } else if (!strcmp(path, "/blob")) {
      snprintf(body, sizeof body,
               "<html><body><script>var a=document.createElement('a');"
               "a.href=URL.createObjectURL(new Blob(['secret'],{type:'application/octet-stream'}));"
               "a.download='%s-blob.bin';document.body.appendChild(a);a.click()</script></body></html>", dl_tag);
      dl_reply(c, "text/html", "", body);
    } else if (!strcmp(path, "/data")) {
      dl_reply(c, "text/html", "", "<a id=a href='data:application/octet-stream,secret' download='data.bin'>x</a>"
                                 "<script>document.getElementById('a').click()</script>");
    } else if (!strncmp(path, "/att", 4)) {
      // (text a web view could show, sent as an attachment with a name that climbs out of its folder)
      snprintf(extra, sizeof extra, "Content-Disposition: attachment; filename=\"../../..\\\\%s-att.txt\"\r\n", dl_tag);
      dl_reply(c, "text/plain", extra, "secret");
    } else if (!strcmp(path, "/empty")) {
      // (no content at all: nothing to download, nothing told)
      static const char nc[] = "HTTP/1.1 204 No Content\r\nConnection: close\r\n\r\n";
      (void)!write(c, nc, sizeof nc - 1);
    } else if (!strncmp(path, "/bin", 4)) {
      dl_reply(c, "application/x-invar-test-unknown", "", "secret");
    } else if (!strcmp(path, "/cached") || !strcmp(path, "/cached.js")) {
      // (a page and its script, both to be kept for an hour)
      int script = path[7] == '.';
      pthread_mutex_lock(&cache_lock);
      cache_asks[script] = (CacheAsk){cache_asks[script].asked + 1, strcasestr(req, "\r\nCache-Control: no-cache") != NULL,
                                      strcasestr(req, "\r\nIf-None-Match:") != NULL};
      pthread_mutex_unlock(&cache_lock);
      dl_reply(c, script ? "text/javascript" : "text/html", "Cache-Control: max-age=3600\r\nETag: \"1\"\r\n",
               script ? "window.ran=1" : "<html><head><script src='/cached.js'></script></head><body>ok</body></html>");
    } else if (!strncmp(path, "/held", 5)) {
      // (never answered, its connection left open: a page asking for it goes on loading)
      continue;
    } else if (!strcmp(path, "/slow") || !strcmp(path, "/slow-app")) {
      // (a page drawn and at work while one of its pictures never comes; the second gives itself another address)
      snprintf(body, sizeof body, "<html><body><img src='/held.png'>%s</body></html>",
               path[5] ? "<script>history.replaceState({},'','/app')</script>" : "");
      dl_reply(c, "text/html", "", body);
    } else if (!strncmp(path, "/redir-down?", 12)) {
      // (to a port of this machine, the one asked: one that refuses)
      snprintf(body, sizeof body,
               "HTTP/1.1 302 Found\r\nLocation: http://127.0.0.1:%d/redirected\r\nContent-Length: 0\r\n"
               "Connection: close\r\n\r\n", atoi(path + 12));
      (void)!write(c, body, strlen(body));
    } else if (!strcmp(path, "/redir")) {
      static const char to[] = "HTTP/1.1 302 Found\r\nLocation: /two\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
      (void)!write(c, to, sizeof to - 1);
    } else if (!strcmp(path, "/bridge")) {
      // (a bridged browser's page: what it saw of the preload and of invarHost before any script of its own, said by
      // the preload's kept post; a frame of another origin (localhost, not 127.0.0.1) in it)
      snprintf(body, sizeof body,
               "<html><head><script>window.__pageSaw=(typeof window.__preloadRan)+'|'+(typeof window.invarHost)+'|'+"
               "window.__hostAtPreload;if(window.__post)window.__post('main:'+window.__pageSaw);</script></head>"
               "<body><iframe src='http://localhost:%d/bridge-frame'></iframe></body></html>", dl_server_port);
      dl_reply(c, "text/html", "", body);
    } else if (!strcmp(path, "/bridge-frame")) {
      dl_reply(c, "text/html", "",
               "<html><body><script>if(window.__post)window.__post('frame:'+(typeof window.__preloadRan)+'|'+"
               "(typeof window.invarHost));</script></body></html>");
    } else if (!strcmp(path, "/find") || !strncmp(path, "/find?", 6)) {
      dl_reply(c, "text/html; charset=utf-8", "",
               "<!doctype html><html><body style='margin:0'>"
               "<div style='position:absolute;top:100px'>alpha first Needle x1</div>"
               "<div style='position:absolute;top:780px'>&#65535;&#65534;</div>"
               "<div style='position:absolute;top:1400px'>second NEEDLE beta x2</div>"
               "<div style='position:absolute;top:2700px'>third needle gamma x3</div>"
               "<div style='height:3200px'></div></body></html>");
    } else if (!strcmp(path, "/find2")) {
      dl_reply(c, "text/html; charset=utf-8", "",
               "<!doctype html><html><body><div>second page needle</div></body></html>");
    } else {
      dl_reply(c, "text/html", "", "<html><body>ok</body></html>");
    }
    close(c);
  }
  return NULL;
}

// The loopback server started (its port), once.
static int dl_server(void) {
  static int port;
  if (port) return port;
  signal(SIGPIPE, SIG_IGN);
  dl_server_fd = socket(AF_INET, SOCK_STREAM, 0);
  struct sockaddr_in a = {0};
  a.sin_family = AF_INET;
  a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  socklen_t al = sizeof a;
  if (dl_server_fd < 0 || bind(dl_server_fd, (struct sockaddr *)&a, sizeof a) || listen(dl_server_fd, 16) ||
      getsockname(dl_server_fd, (struct sockaddr *)&a, &al))
    return 0;
  port = ntohs(a.sin_port);
  dl_server_port = port;
  pthread_t t;
  pthread_create(&t, NULL, dl_serve, NULL);
  pthread_detach(t);
  return port;
}

// Browser `v` loads `path` of the loopback server; what it says (its first event) waited on:
// - when `expect_event` is YES: wait until an event arrives or `secs` elapses (never break early on idle,
//   so a slow cold-start WebContent process keeps the full `secs` budget while fast runs exit immediately);
// - when `expect_event` is NO: once loading has been observed (or 2.0s have elapsed), break after 0.5s idle.
static NSDictionary *dl_load(MBNative *v, int port, NSString *path, double secs, BOOL expect_event) {
  [v.said removeAllObjects];
  NSString *u = [NSString stringWithFormat:@"http://127.0.0.1:%d%@", port, path];
  [v.web loadRequest:[NSURLRequest requestWithURL:[NSURL URLWithString:u]]];
  CFAbsoluteTime start = CFAbsoluteTimeGetCurrent(), idle = 0;
  BOOL saw_loading = v.web.loading;
  while (v.said.count == 0 && CFAbsoluteTimeGetCurrent() - start < secs) {
    CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.02, true);
    if (v.web.loading) {
      saw_loading = YES;
      idle = 0;
    } else if (!expect_event) {
      CFAbsoluteTime now = CFAbsoluteTimeGetCurrent();
      if (!idle) idle = now;
      else if (!v.downloads && (saw_loading || now - start >= 2.0) && now - idle > 0.5) break;
    }
  }
  // (a little longer: anything else it would say said too)
  for (CFAbsoluteTime t = CFAbsoluteTimeGetCurrent(); CFAbsoluteTimeGetCurrent() - t < 0.2;)
    CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.02, false);
  NSString *s = v.said.firstObject;
  return s ? [NSJSONSerialization JSONObjectWithData:[s dataUsingEncoding:NSUTF8StringEncoding] options:0 error:nil] : nil;
}

// Whether a file with the test's tag in its name is in `dir` (or a folder under it, two deep).
static BOOL dl_on_disk(NSURL *dir) {
  if (!dir) return NO;
  NSDirectoryEnumerator *e = [NSFileManager.defaultManager enumeratorAtURL:dir includingPropertiesForKeys:nil
                                                                  options:0 errorHandler:nil];
  for (NSURL *f in e) {
    if (e.level > 2) [e skipDescendants];
    if ([f.lastPathComponent rangeOfString:@(dl_tag)].location != NSNotFound) return YES;
  }
  return NO;
}

// A name as the app is told it: made safe (mb_download_name_clean leaves it as it is), the tag's, no part of a path.
static BOOL dl_name_safe(NSString *name) {
  const char *n = name.UTF8String;
  char again[MB_DOWNLOAD_NAME_MAX + 1];
  if (!n || !*n) return NO;
  mb_download_name_clean(n, again, sizeof again);
  return !strcmp(n, again) && strstr(n, dl_tag) && !strchr(n, '/') && !strchr(n, '\\') && n[0] != '.';
}

static void run_download_choices(int port, NSString *home) {
  // The system temporary directory may be under the /var symlink.
  char physical[PATH_MAX];
  if (!realpath(NSTemporaryDirectory().fileSystemRepresentation, physical)) { CHECK(0); return; }
  NSString *dir = [@(physical) stringByAppendingPathComponent:@(dl_tag)];
  NSFileManager *fm = NSFileManager.defaultManager;
  BOOL created = [fm createDirectoryAtPath:dir withIntermediateDirectories:NO attributes:nil error:nil];
  CHECK(created);
  if (!created) return;
  int32_t vid = mb_host_view_open(5, u16([home stringByAppendingString:@"\n{\"download_ask\":true}"]));
  MBNative *v = views[@(vid)];
  CHECK(vid > 0 && v.downloads);
  views_pump_until(^BOOL { return !v.web.loading; }, 5.0);
  for (NSString *path in @[ @"/att", @"/blob", @"/data" ]) {
    NSDictionary *ask = dl_load(v, port, path, 10, YES);
    NSNumber *key = ask[@"download_ask"];
    NSString *scheme = [path isEqualToString:@"/att"] ? @"http" : [path substringFromIndex:1];
    CHECK(key.intValue > 0 && [ask[@"scheme"] isEqualToString:scheme] && !ask[@"url"]);
    if (!key) break;
    CHECK([fm contentsOfDirectoryAtPath:dir error:nil].count == 0);
    mb_host_view_tell(vid, 11, u16([NSString stringWithFormat:@"%@\n%@\nitem.bin", key, dir]));
    BOOL completed = NO, terminal = NO;
    for (CFAbsoluteTime start = CFAbsoluteTimeGetCurrent(); CFAbsoluteTimeGetCurrent() - start < 8;) {
      CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.02, true);
      for (NSString *line in v.said) {
        NSDictionary *e = [NSJSONSerialization JSONObjectWithData:[line dataUsingEncoding:NSUTF8StringEncoding]
                                                         options:0 error:nil];
        if (![e[@"download_event"] isEqual:key] || [e[@"state"] isEqual:@"progress"]) continue;
        terminal = YES;
        completed = [e[@"state"] isEqual:@"completed"];
        if (!completed) NSLog(@"download %@ failed: %@", scheme, e[@"reason"]);
      }
      if (terminal) break;
    }
    NSString *file = [dir stringByAppendingPathComponent:@"item.bin"];
    CHECK(completed && [[fm contentsAtPath:file] isEqualToData:[@"secret" dataUsingEncoding:NSUTF8StringEncoding]]);
    CHECK([fm removeItemAtPath:file error:nil]);
  }
  NSNumber *cancel = dl_load(v, port, @"/att", 10, YES)[@"download_ask"];
  CHECK(cancel.intValue > 0);
  if (cancel) mb_host_view_tell(vid, 11, u16(cancel.stringValue));
  CHECK(!v.downloads.count);
  mb_host_view_close(vid);
  CHECK(!rmdir(dir.fileSystemRepresentation));
}

static void run_browser_downloads(void) {
  snprintf(dl_tag, sizeof dl_tag, "invar-dl-test-%d-%u", (int)getpid(), arc4random());
  int port = dl_server();
  CHECK(port > 0);
  if (!port) return;
  // (a setting not true or false refuses the view, as the others)
  CHECK(mb_host_view_open(5, u16(@"https://example.invalid/\n{\"download\":1}")) == 0);
  NSString *home = [NSString stringWithFormat:@"http://127.0.0.1:%d/home", port];
  int32_t told = mb_host_view_open(5, u16([home stringByAppendingString:@"\n{\"download\":true}"]));
  int32_t quiet = mb_host_view_open(5, u16(home));
  CHECK(told > 0 && quiet > 0);
  MBNative *vt = views[@(told)], *vq = views[@(quiet)];
  CHECK(vt.downloadTold && !vq.downloadTold);
  views_pump_until(^BOOL { return !vt.web.loading && !vq.web.loading; }, 5.0);
  // an attachment, a type no web view shows, a link with `download`: cancelled, told with its http(s) address and a
  // safe name
  NSDictionary *e = dl_load(vt, port, @"/att", 10, YES);
  NSString *want = [NSString stringWithFormat:@"http://127.0.0.1:%d/att", port];
  CHECK([e[@"download"] isEqualToString:want] && dl_name_safe(e[@"name"]));
  CHECK(vt.said.count <= 1);
  e = dl_load(vt, port, [NSString stringWithFormat:@"/bin/%s.bin", dl_tag], 10, YES);
  NSString *bin = [NSString stringWithFormat:@"%s.bin", dl_tag];
  CHECK([e[@"download"] hasSuffix:bin] && [e[@"name"] isEqualToString:bin]);
  // a 204 (no content): never told
  CHECK(dl_load(vt, port, @"/empty", 10, NO) == nil);
  if (@available(macOS 11.3, *)) {
    e = dl_load(vt, port, @"/link", 10, YES);
    NSString *file = [NSString stringWithFormat:@"http://127.0.0.1:%d/file/%s.bin", port, dl_tag];
    CHECK([e[@"download"] isEqualToString:file]);
    CHECK(dl_name_safe(e[@"name"]));
    // a blob's: cancelled, never told (no http(s) address)
    e = dl_load(vt, port, @"/blob", 10, NO);
    CHECK(e == nil);
  }
  // a browser that asked for none: each cancelled all the same, nothing told
  NSString *quietBin = [NSString stringWithFormat:@"/bin/%s-quiet.bin", dl_tag];
  for (NSString *path in @[ @"/att", quietBin, @"/link", @"/blob" ]) CHECK(dl_load(vq, port, path, 10, NO) == nil);
  // none written: not in the user's downloads folder (where a download WebKit is let go on with no destination of
  // the app's would land)
  NSURL *downloads = [NSFileManager.defaultManager URLsForDirectory:NSDownloadsDirectory inDomains:NSUserDomainMask].firstObject;
  CHECK(!dl_on_disk(downloads));
  mb_host_view_close(told);
  mb_host_view_close(quiet);
  if (@available(macOS 11.3, *)) run_download_choices(port, home);
}

static NSArray<NSHTTPCookie *> *all_cookies_of(WKWebsiteDataStore *store) {
  __block NSArray<NSHTTPCookie *> *got = nil;
  __block BOOL done = NO;
  [store.httpCookieStore getAllCookies:^(NSArray<NSHTTPCookie *> *cs) {
    got = [cs copy];
    done = YES;
  }];
  views_pump_until(^BOOL { return done; }, 5.0);
  return got ?: @[];
}

static void run_browser_set_cookies(void) {
  // 1. Pre-open injection into ephemeral partition "cookie-inj" with Secure, HttpOnly, Strict, and future expiry.
  NSString *json1 = @"[{\"name\":\"sid\",\"value\":\"v1\",\"domain\":\"example.invalid\",\"path\":\"/app\","
                    @"\"secure\":true,\"httpOnly\":true,\"expires\":1900000000,\"sameSite\":\"strict\"},"
                    @"{\"name\":\"prefs\",\"value\":\"dark\",\"domain\":\"example.invalid\",\"path\":\"/\","
                    @"\"secure\":false,\"httpOnly\":false,\"sameSite\":\"lax\"}]";
  CHECK(mb_host_browser_set_cookies(u16(@"cookie-inj"), 0, u16(json1)) == 1);

  int32_t b1 = mb_host_view_open(5, u16(@"https://example.invalid/\n{\"partition\":\"cookie-inj\"}"));
  int32_t b2 = mb_host_view_open(5, u16(@"https://example.invalid/\n{\"partition\":\"cookie-other\"}"));
  CHECK(b1 > 0 && b2 > 0);
  WKWebsiteDataStore *s1 = views[@(b1)].web.configuration.websiteDataStore;
  WKWebsiteDataStore *s2 = views[@(b2)].web.configuration.websiteDataStore;
  NSArray<NSHTTPCookie *> *c1 = nil;
  CFAbsoluteTime c1_end = CFAbsoluteTimeGetCurrent() + 2.0;
  for (int tries = 0; tries < 2 || (tries < 2000 && CFAbsoluteTimeGetCurrent() < c1_end); tries++) {
    c1 = all_cookies_of(s1);
    if (c1.count >= 2) break;
    CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.02, true);
  }
  CHECK(c1.count == 2);
  CHECK(all_cookies_of(s2).count == 0);
  BOOL sawSid = NO, sawPrefs = NO;
  for (NSHTTPCookie *c in c1) {
    if ([c.name isEqualToString:@"sid"]) {
      sawSid = [c.value isEqualToString:@"v1"] && [c.domain isEqualToString:@"example.invalid"] &&
               [c.path isEqualToString:@"/app"] && c.isSecure && c.isHTTPOnly && c.expiresDate != nil;
      if (@available(macOS 10.15, *)) sawSid = sawSid && [c.sameSitePolicy isEqualToString:NSHTTPCookieSameSiteStrict];
    } else if ([c.name isEqualToString:@"prefs"]) {
      sawPrefs = [c.value isEqualToString:@"dark"] && !c.isSecure && !c.isHTTPOnly && c.expiresDate == nil;
    }
  }
  CHECK(sawSid && sawPrefs);

  // 2. Live update while browser is open replaces cookie value.
  NSString *json2 = @"[{\"name\":\"sid\",\"value\":\"v2\",\"domain\":\"example.invalid\",\"path\":\"/app\","
                    @"\"secure\":true,\"httpOnly\":true,\"sameSite\":\"strict\"}]";
  CHECK(mb_host_browser_set_cookies(u16(@"cookie-inj"), 0, u16(json2)) == 1);
  BOOL updated = NO;
  CFAbsoluteTime upd_end = CFAbsoluteTimeGetCurrent() + 2.0;
  for (int tries = 0; !updated && (tries < 2 || (tries < 2000 && CFAbsoluteTimeGetCurrent() < upd_end)); tries++) {
    for (NSHTTPCookie *c in all_cookies_of(s1)) {
      if ([c.name isEqualToString:@"sid"] && [c.value isEqualToString:@"v2"]) updated = YES;
    }
    if (!updated) CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.02, true);
  }
  CHECK(updated);

  // 3. Server-side deletion/logout is never resurrected when a second browser opens in the same partition.
  NSHTTPCookie *sidCookie = nil;
  for (NSHTTPCookie *c in all_cookies_of(s1)) {
    if ([c.name isEqualToString:@"sid"]) sidCookie = c;
  }
  CHECK(sidCookie != nil);
  __block BOOL deleted = NO;
  [s1.httpCookieStore deleteCookie:sidCookie completionHandler:^{ deleted = YES; }];
  views_pump_until(^BOOL { return deleted; }, 2.0);
  CHECK(deleted);
  int32_t b1b = mb_host_view_open(5, u16(@"https://example.invalid/\n{\"partition\":\"cookie-inj\"}"));
  CHECK(b1b > 0);
  WKWebsiteDataStore *s1b = views[@(b1b)].web.configuration.websiteDataStore;
  CHECK(s1b == s1);
  BOOL sidResurrected = NO;
  for (NSHTTPCookie *c in all_cookies_of(s1b)) {
    if ([c.name isEqualToString:@"sid"]) sidResurrected = YES;
  }
  CHECK(!sidResurrected);
  mb_host_view_close(b1b);

  // 4. Fail-closed validation rejects bad partition, bad JSON, out-of-range expires, empty sameSite, and SameSite=None without Secure.
  CHECK(mb_host_browser_set_cookies(u16(@"bad\npart"), 0, u16(json2)) == 0);
  CHECK(mb_host_browser_set_cookies(u16(@"cookie-inj"), 0, u16(@"not-json")) == 0);
  NSString *badExp = @"[{\"name\":\"sid\",\"value\":\"v\",\"domain\":\"example.invalid\",\"path\":\"/\",\"expires\":1e20}]";
  CHECK(mb_host_browser_set_cookies(u16(@"cookie-other"), 0, u16(badExp)) == 0);
  NSString *badSS = @"[{\"name\":\"sid\",\"value\":\"v\",\"domain\":\"example.invalid\",\"path\":\"/\",\"sameSite\":\"\"}]";
  CHECK(mb_host_browser_set_cookies(u16(@"cookie-other"), 0, u16(badSS)) == 0);
  NSString *nullSS = @"[{\"name\":\"sid\",\"value\":\"v\",\"domain\":\"example.invalid\",\"path\":\"/\",\"sameSite\":null}]";
  CHECK(mb_host_browser_set_cookies(u16(@"cookie-other"), 0, u16(nullSS)) == 0);
  NSString *badPartial = @"[{\"name\":\"good\",\"value\":\"1\",\"domain\":\"example.invalid\",\"path\":\"/\"},"
                         @"{\"name\":\"bad\",\"value\":\"2\",\"domain\":\"example.invalid\",\"path\":\"/\","
                         @"\"secure\":false,\"sameSite\":\"none\"}]";
  CHECK(mb_host_browser_set_cookies(u16(@"cookie-other"), 0, u16(badPartial)) == 0);
  CHECK(all_cookies_of(s2).count == 0);

  // 5. browser_drop_partition wipes injected cookies cleanly.
  mb_host_browser_drop_partition(u16(@"cookie-inj"));
  int left = (int)all_cookies_of(s1).count;
  for (CFAbsoluteTime end = CFAbsoluteTimeGetCurrent() + 10.0; left > 0 && CFAbsoluteTimeGetCurrent() < end;) {
    CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.02, true);
    left = (int)all_cookies_of(s1).count;
  }
  CHECK(left == 0);
  mb_host_view_close(b1);
  mb_host_view_close(b2);

  // 6. Persistent partition pre-open injection + non-resurrection after delete + clean drop.
  NSString *ppart = [NSString stringWithFormat:@"cookie-persist-%d", (int)getpid()];
  NSString *pjson = @"[{\"name\":\"psid\",\"value\":\"pv1\",\"domain\":\"example.invalid\",\"path\":\"/\","
                    @"\"secure\":true,\"httpOnly\":true,\"sameSite\":\"lax\"}]";
  CHECK(mb_host_browser_set_cookies(u16(ppart), 1, u16(pjson)) == 1);
  NSString *parg = [NSString stringWithFormat:@"https://example.invalid/\n{\"partition\":\"%@\",\"persistent\":true}", ppart];
  int32_t pb = mb_host_view_open(5, u16(parg));
  CHECK(pb > 0);
  WKWebsiteDataStore *ps = views[@(pb)].web.configuration.websiteDataStore;
  BOOL sawPsid = NO;
  CFAbsoluteTime psid_end = CFAbsoluteTimeGetCurrent() + 2.0;
  for (int tries = 0; !sawPsid && (tries < 2 || (tries < 2000 && CFAbsoluteTimeGetCurrent() < psid_end)); tries++) {
    for (NSHTTPCookie *c in all_cookies_of(ps)) {
      if ([c.name isEqualToString:@"psid"] && [c.value isEqualToString:@"pv1"]) sawPsid = YES;
    }
    if (!sawPsid) CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.02, true);
  }
  CHECK(sawPsid);
  mb_host_browser_drop_partition(u16(ppart));
  mb_host_view_close(pb);

  // 7. Async browser_set_cookies_async + browser_get_cookies with 0 open WKWebViews:
  //    real completion receipt, metadata-only (no value), skip_existing protection, hostOnly vs .domain,
  //    per-item failure isolation, and fail-closed on deleting persistent partition.
  if (@available(macOS 14.0, *)) {
    // 7a. Read-only browser_get_cookies on a nonexistent 0-tab persistent partition returns empty
    //     without creating an on-disk WKWebsiteDataStore identifier.
    NSString *noexist = [NSString stringWithFormat:@"cookie-noexist-%d", (int)getpid()];
    [posted_system_events removeAllObjects];
    int32_t get0 = mb_host_browser_get_cookies(u16(noexist), 1);
    CHECK(get0 > 0);
    NSDictionary *get0_ev = system_event_until(@"browser_cookies_get", get0, CACurrentMediaTime() + 5);
    CHECK(get0_ev != nil && [get0_ev[@"ok"] boolValue] && ((NSArray *)get0_ev[@"cookies"]).count == 0);
    __block BOOL fetched_ids = NO;
    __block BOOL created_noexist = NO;
    NSUUID *noexist_uuid = browser_store_id(noexist);
    [WKWebsiteDataStore fetchAllDataStoreIdentifiers:^(NSArray<NSUUID *> *ids) {
      created_noexist = [ids containsObject:noexist_uuid];
      fetched_ids = YES;
    }];
    views_pump_until(^BOOL { return fetched_ids; }, 5.0);
    CHECK(fetched_ids && !created_noexist);

    // 7b. Unspecified SameSite policy reports "unspecified" rather than silently claiming "lax".
    NSHTTPCookie *unsetSS = [NSHTTPCookie cookieWithProperties:@{
      NSHTTPCookieName : @"u",
      NSHTTPCookieValue : @"1",
      NSHTTPCookieDomain : @"example.invalid",
      NSHTTPCookiePath : @"/",
    }];
    CHECK(unsetSS != nil && [apple_cookie_same_site_str(unsetSS) isEqualToString:@"unspecified"]);

    NSString *apart = [NSString stringWithFormat:@"cookie-async-%d", (int)getpid()];
    [posted_system_events removeAllObjects];
    NSString *seed_json =
        @"[{\"i\":0,\"name\":\"sess\",\"value\":\"orig-secret\",\"domain\":\"example.invalid\",\"path\":\"/\","
        @"\"secure\":true,\"httpOnly\":true,\"expires\":1900000000,\"sameSite\":\"strict\"}]";
    int32_t set1 = mb_host_browser_set_cookies_async(u16(apart), 1, 0, u16(seed_json));
    CHECK(set1 > 0);
    NSDictionary *set1_ev = system_event_until(@"browser_cookies_set", set1, CACurrentMediaTime() + 5);
    CHECK(set1_ev != nil && [set1_ev[@"ok"] boolValue] && [set1_ev[@"written"] intValue] == 1 &&
          [set1_ev[@"skipped"] intValue] == 0 && [set1_ev[@"failed"] intValue] == 0);

    // Query with 0 open views: returns metadata (no value) with hostOnly=true.
    int32_t get1 = mb_host_browser_get_cookies(u16(apart), 1);
    CHECK(get1 > 0);
    NSDictionary *get1_ev = system_event_until(@"browser_cookies_get", get1, CACurrentMediaTime() + 5);
    CHECK(get1_ev != nil && [get1_ev[@"ok"] boolValue]);
    NSArray *got_list = get1_ev[@"cookies"];
    CHECK(got_list.count == 1);
    NSDictionary *gm = got_list[0];
    CHECK([gm[@"name"] isEqualToString:@"sess"] && [gm[@"domain"] isEqualToString:@"example.invalid"] &&
          [gm[@"path"] isEqualToString:@"/"] && [gm[@"hostOnly"] boolValue] && [gm[@"secure"] boolValue] &&
          [gm[@"httpOnly"] boolValue] && [gm[@"sameSite"] isEqualToString:@"strict"] && gm[@"value"] == nil);

    // skip_existing=1 mixed batch:
    //  i=0 existing host-only cookie (uppercase domain) -> skipped (orig-secret preserved!)
    //  i=1 domain cookie ".example.invalid" (distinct from host-only) -> written
    //  i=2 invalid pre-errored cookie -> failed (does not abort siblings)
    //  i=3 new cookie -> written
    NSString *mix_json =
        @"[{\"i\":0,\"name\":\"sess\",\"value\":\"OVERWRITE\",\"domain\":\"EXAMPLE.INVALID\",\"path\":\"/\","
        @"\"secure\":true,\"httpOnly\":true,\"sameSite\":\"strict\"},"
        @"{\"i\":1,\"name\":\"sess\",\"value\":\"dom-v1\",\"domain\":\".example.invalid\",\"path\":\"/\","
        @"\"secure\":true,\"httpOnly\":true,\"sameSite\":\"lax\"},"
        @"{\"i\":2,\"name\":\"bad\",\"domain\":\"example.invalid\",\"path\":\"/\",\"err\":\"SameSite=None requires Secure\"},"
        @"{\"i\":3,\"name\":\"fresh\",\"value\":\"f1\",\"domain\":\"example.invalid\",\"path\":\"/\","
        @"\"secure\":false,\"httpOnly\":false,\"sameSite\":\"lax\"}]";
    int32_t set2 = mb_host_browser_set_cookies_async(u16(apart), 1, 1, u16(mix_json));
    CHECK(set2 > 0);
    NSDictionary *set2_ev = system_event_until(@"browser_cookies_set", set2, CACurrentMediaTime() + 5);
    CHECK(set2_ev != nil && [set2_ev[@"ok"] boolValue] && [set2_ev[@"written"] intValue] == 2 &&
          [set2_ev[@"skipped"] intValue] == 1 && [set2_ev[@"failed"] intValue] == 1);
    NSArray *its = set2_ev[@"items"];
    CHECK(its.count == 4 && [its[0][@"status"] isEqualToString:@"skipped"] &&
          [its[1][@"status"] isEqualToString:@"written"] && [its[2][@"status"] isEqualToString:@"failed"] &&
          [its[3][@"status"] isEqualToString:@"written"]);

    // Verify directly in WKHTTPCookieStore that host-only "sess" kept "orig-secret" and ".example.invalid" has "dom-v1".
    WKWebsiteDataStore *as = browser_store(apart, YES);
    BOOL keptOrig = NO, hasDom = NO, hasFresh = NO;
    for (NSHTTPCookie *c in all_cookies_of(as)) {
      if ([c.name isEqualToString:@"sess"] && [c.domain isEqualToString:@"example.invalid"] &&
          [c.value isEqualToString:@"orig-secret"])
        keptOrig = YES;
      if ([c.name isEqualToString:@"sess"] && [c.domain isEqualToString:@".example.invalid"] &&
          [c.value isEqualToString:@"dom-v1"])
        hasDom = YES;
      if ([c.name isEqualToString:@"fresh"] && [c.value isEqualToString:@"f1"]) hasFresh = YES;
    }
    CHECK(keptOrig && hasDom && hasFresh);

    // Query again: hostOnly=false for ".example.invalid", hostOnly=true for "example.invalid".
    int32_t get2 = mb_host_browser_get_cookies(u16(apart), 1);
    NSDictionary *get2_ev = system_event_until(@"browser_cookies_get", get2, CACurrentMediaTime() + 5);
    CHECK(get2_ev != nil && [get2_ev[@"ok"] boolValue]);
    BOOL sawHostOnly = NO, sawDomain = NO;
    for (NSDictionary *m in (NSArray *)get2_ev[@"cookies"]) {
      CHECK(m[@"value"] == nil);
      if ([m[@"name"] isEqualToString:@"sess"] && [m[@"domain"] isEqualToString:@"example.invalid"] &&
          [m[@"hostOnly"] boolValue])
        sawHostOnly = YES;
      if ([m[@"name"] isEqualToString:@"sess"] && [m[@"domain"] isEqualToString:@".example.invalid"] &&
          ![m[@"hostOnly"] boolValue])
        sawDomain = YES;
    }
    CHECK(sawHostOnly && sawDomain);

    // 7c. Two overlapping skip_existing=1 calls on the same partition must serialize FIFO:
    //     first writes, second skips (never double-reports Written).
    NSString *race_json =
        @"[{\"i\":0,\"name\":\"pref\",\"value\":\"p1\",\"domain\":\"example.invalid\",\"path\":\"/\","
        @"\"secure\":false,\"httpOnly\":false,\"sameSite\":\"lax\"}]";
    int32_t race1 = mb_host_browser_set_cookies_async(u16(apart), 1, 1, u16(race_json));
    int32_t race2 = mb_host_browser_set_cookies_async(u16(apart), 1, 1, u16(race_json));
    CHECK(race1 > 0 && race2 > 0 && race1 != race2);
    double race_end = CACurrentMediaTime() + 6;
    NSDictionary *race1_ev = system_event_until(@"browser_cookies_set", race1, race_end);
    NSDictionary *race2_ev = system_event_until(@"browser_cookies_set", race2, race_end);
    CHECK(race1_ev != nil && [race1_ev[@"ok"] boolValue] && [race1_ev[@"written"] intValue] == 1 &&
          [race1_ev[@"skipped"] intValue] == 0);
    CHECK(race2_ev != nil && [race2_ev[@"ok"] boolValue] && [race2_ev[@"written"] intValue] == 0 &&
          [race2_ev[@"skipped"] intValue] == 1);

    // 7d. Same-batch duplicate keys apply in order (last write wins): both report written=2, failed=0.
    NSString *dup_json =
        @"[{\"i\":0,\"name\":\"theme\",\"value\":\"light\",\"domain\":\"example.invalid\",\"path\":\"/\","
        @"\"secure\":false,\"httpOnly\":false,\"sameSite\":\"lax\"},"
        @"{\"i\":1,\"name\":\"theme\",\"value\":\"dark\",\"domain\":\"example.invalid\",\"path\":\"/\","
        @"\"secure\":false,\"httpOnly\":false,\"sameSite\":\"lax\"}]";
    int32_t dup_req = mb_host_browser_set_cookies_async(u16(apart), 1, 0, u16(dup_json));
    CHECK(dup_req > 0);
    NSDictionary *dup_ev = system_event_until(@"browser_cookies_set", dup_req, CACurrentMediaTime() + 5);
    CHECK(dup_ev != nil && [dup_ev[@"ok"] boolValue] && [dup_ev[@"written"] intValue] == 2 &&
          [dup_ev[@"failed"] intValue] == 0);
    BOOL sawDarkTheme = NO;
    for (NSHTTPCookie *c in all_cookies_of(as)) {
      if ([c.name isEqualToString:@"theme"] && [c.value isEqualToString:@"dark"]) sawDarkTheme = YES;
    }
    CHECK(sawDarkTheme);

    // Dropping persistent partition makes subsequent persistent async op fail closed while deletion runs.
    mb_host_browser_drop_partition(u16(apart));
    int32_t set3 = mb_host_browser_set_cookies_async(u16(apart), 1, 0, u16(seed_json));
    CHECK(set3 > 0);
    NSDictionary *set3_ev = system_event_until(@"browser_cookies_set", set3, CACurrentMediaTime() + 5);
    CHECK(set3_ev != nil && ![set3_ev[@"ok"] boolValue]);

    // 7e. mb_host_browser_get_cookies_for_url: RFC 6265 matching, value + HttpOnly + Secure + SameSite
    //     ("unspecified" round-trip) + explicit hostOnly, default partition "", and 0-tab missing store.
    CHECK(mb_host_browser_cookies_for_url_supported() == 1);
    CHECK(mb_host_browser_get_cookies_for_url(u16(noexist), 1, u16(@"https://example.invalid/")) > 0);
    CHECK(mb_host_browser_get_cookies_for_url(u16(@""), 0, u16(@"ftp://example.invalid/")) == 0);
    CHECK(mb_host_browser_get_cookies_for_url(u16(@""), 0, u16(@"https://user:pass@example.invalid/")) == 0);

    NSString *upart = [NSString stringWithFormat:@"cookie-url-%d", (int)getpid()];
    long long exp30d = (long long)[NSDate date].timeIntervalSince1970 + 86400LL * 30LL;
    NSString *useed = [NSString stringWithFormat:
        @"[{\"i\":0,\"name\":\"h\",\"value\":\"hv=1\",\"domain\":\"example.invalid\",\"hostOnly\":true,\"path\":\"/app\","
        @"\"secure\":true,\"httpOnly\":true,\"expires\":%lld,\"sameSite\":\"strict\"},"
        @"{\"i\":1,\"name\":\"d\",\"value\":\"dv\",\"domain\":\"example.invalid\",\"hostOnly\":false,\"path\":\"/\","
        @"\"secure\":false,\"httpOnly\":false,\"sameSite\":\"unspecified\"},"
        @"{\"i\":2,\"name\":\"badho\",\"value\":\"x\",\"domain\":\".example.invalid\",\"hostOnly\":true,\"path\":\"/\","
        @"\"secure\":false,\"httpOnly\":false,\"sameSite\":\"lax\"},"
        @"{\"i\":3,\"name\":\"ip\",\"value\":\"iv\",\"domain\":\"127.0.0.1\",\"hostOnly\":false,\"path\":\"/\","
        @"\"secure\":false,\"httpOnly\":false,\"sameSite\":\"lax\"},"
        @"{\"i\":4,\"name\":\"exp\",\"value\":\"ev\",\"domain\":\"example.invalid\",\"hostOnly\":true,\"path\":\"/\","
        @"\"secure\":true,\"httpOnly\":false,\"expires\":1,\"sameSite\":\"lax\"}]",
        exp30d];
    int32_t uset = mb_host_browser_set_cookies_async(u16(upart), 1, 0, u16(useed));
    CHECK(uset > 0);
    NSDictionary *uset_ev = system_event_until(@"browser_cookies_set", uset, CACurrentMediaTime() + 5);
    CHECK(uset_ev != nil && [uset_ev[@"ok"] boolValue] && [uset_ev[@"written"] intValue] == 4 &&
          [uset_ev[@"failed"] intValue] == 1);

    int32_t uget1 = mb_host_browser_get_cookies_for_url(u16(upart), 1, u16(@"https://example.invalid/app/item?q=1"));
    int32_t uget2 = mb_host_browser_get_cookies_for_url(u16(upart), 1, u16(@"http://sub.example.invalid/apple"));
    CHECK(uget1 > 0 && uget2 > 0);
    double uget_end = CACurrentMediaTime() + 5;
    NSDictionary *uget1_ev = system_event_until(@"browser_cookies_for_url", uget1, uget_end);
    NSDictionary *uget2_ev = system_event_until(@"browser_cookies_for_url", uget2, uget_end);
    CHECK(uget1_ev != nil && [uget1_ev[@"ok"] boolValue]);
    BOOL sawH = NO, sawD = NO;
    for (NSDictionary *m in (NSArray *)uget1_ev[@"cookies"]) {
      if ([m[@"name"] isEqualToString:@"h"]) {
        sawH = [m[@"value"] isEqualToString:@"hv=1"] && [m[@"hostOnly"] boolValue] && [m[@"secure"] boolValue] &&
               [m[@"httpOnly"] boolValue] && [m[@"sameSite"] isEqualToString:@"strict"] &&
               fabs([m[@"expires"] doubleValue] - (double)exp30d) < 5.0;
      } else if ([m[@"name"] isEqualToString:@"d"]) {
        sawD = [m[@"value"] isEqualToString:@"dv"] && ![m[@"hostOnly"] boolValue] &&
               [m[@"domain"] isEqualToString:@".example.invalid"] &&
               [m[@"sameSite"] isEqualToString:@"unspecified"] && [m[@"expires"] doubleValue] == 0.0;
      } else {
        CHECK(false);
      }
    }
    CHECK(sawH && sawD);
    CHECK(uget2_ev != nil && [uget2_ev[@"ok"] boolValue]);
    NSArray *u2list = uget2_ev[@"cookies"];
    CHECK(u2list.count == 1 && [u2list[0][@"name"] isEqualToString:@"d"]);
    // Direct unit check on IPv4 exact-only domain rule and path boundary.
    NSHTTPCookie *ipCk = [NSHTTPCookie cookieWithProperties:@{
      NSHTTPCookieName : @"ip",
      NSHTTPCookieValue : @"iv",
      NSHTTPCookieDomain : @".127.0.0.1",
      NSHTTPCookiePath : @"/",
    }];
    CHECK(ipCk != nil);
    CHECK(apple_cookie_matches_url(ipCk, NO, @"127.0.0.1", @"/", 100.0));
    CHECK(!apple_cookie_matches_url(ipCk, NO, @"sub.127.0.0.1", @"/", 100.0));
    // Path normalization (dot segments, encoded slash, Unicode vs escaped) and IDN host matching.
    {
      BOOL https = NO;
      NSString *ph = nil, *pp = nil;
      CHECK(apple_cookie_parse_url(@"https://example.invalid/a/../b", &https, &ph, &pp) &&
            https && [ph isEqualToString:@"example.invalid"] && [pp isEqualToString:@"/b"]);
      NSHTTPCookie *ckA = [NSHTTPCookie cookieWithProperties:@{
        NSHTTPCookieName : @"pa", NSHTTPCookieValue : @"1", NSHTTPCookieDomain : @"example.invalid",
        NSHTTPCookiePath : @"/a"
      }];
      NSHTTPCookie *ckB = [NSHTTPCookie cookieWithProperties:@{
        NSHTTPCookieName : @"pb", NSHTTPCookieValue : @"1", NSHTTPCookieDomain : @"example.invalid",
        NSHTTPCookiePath : @"/b"
      }];
      CHECK(!apple_cookie_matches_url(ckA, https, ph, pp, 100.0));
      CHECK(apple_cookie_matches_url(ckB, https, ph, pp, 100.0));

      CHECK(apple_cookie_parse_url(@"https://example.invalid/a/%2F/b", &https, &ph, &pp) &&
            [pp isEqualToString:@"/a/%2F/b"]);
      NSHTTPCookie *ckEnc = [NSHTTPCookie cookieWithProperties:@{
        NSHTTPCookieName : @"pe", NSHTTPCookieValue : @"1", NSHTTPCookieDomain : @"example.invalid",
        NSHTTPCookiePath : @"/a/%2F"
      }];
      CHECK(apple_cookie_matches_url(ckEnc, https, ph, pp, 100.0));
      CHECK(!apple_cookie_matches_url(ckB, https, ph, pp, 100.0));

      NSString *pu1 = nil, *pu2 = nil;
      CHECK(apple_cookie_parse_url(@"https://example.invalid/caf\u00e9/x", &https, &ph, &pu1));
      CHECK(apple_cookie_parse_url(@"https://example.invalid/caf%C3%A9/x", &https, &ph, &pu2));
      CHECK([pu1 isEqualToString:@"/caf%C3%A9/x"] && [pu1 isEqualToString:pu2]);

      NSString *ih1 = nil, *ih2 = nil;
      CHECK(apple_cookie_parse_url(@"https://b\u00fccher.example/x", &https, &ih1, &pp));
      CHECK(apple_cookie_parse_url(@"https://xn--bcher-kva.example/x", &https, &ih2, &pp));
      CHECK([ih1 isEqualToString:@"xn--bcher-kva.example"] && [ih1 isEqualToString:ih2]);
      NSHTTPCookie *ckIdn = [NSHTTPCookie cookieWithProperties:@{
        NSHTTPCookieName : @"idn", NSHTTPCookieValue : @"1", NSHTTPCookieDomain : @"xn--bcher-kva.example",
        NSHTTPCookiePath : @"/"
      }];
      CHECK(apple_cookie_matches_url(ckIdn, https, ih1, pp, 100.0));
    }
    // Default partition "" write & read with 0 views.
    // Note: WKHTTPCookieStore erases nil sameSitePolicy to @"none" on Secure cookies (still valid on
    // write-back), while non-Secure @"none" is reported back as @"unspecified" (tested via "d" above).
    int32_t dset = mb_host_browser_set_cookies_async(
        u16(@""), 0, 0,
        u16(@"[{\"i\":0,\"name\":\"def\",\"value\":\"dv0\",\"domain\":\"example.invalid\",\"path\":\"/\","
            @"\"secure\":true,\"httpOnly\":true,\"sameSite\":\"unspecified\"}]"));
    int32_t dget = mb_host_browser_get_cookies_for_url(u16(@""), 0, u16(@"https://example.invalid/"));
    CHECK(dset > 0 && dget > 0);
    NSDictionary *dget_ev = system_event_until(@"browser_cookies_for_url", dget, CACurrentMediaTime() + 5);
    CHECK(dget_ev != nil && [dget_ev[@"ok"] boolValue]);
    NSArray *dlist = dget_ev[@"cookies"];
    CHECK(dlist.count == 1 && [dlist[0][@"name"] isEqualToString:@"def"] &&
          [dlist[0][@"value"] isEqualToString:@"dv0"] &&
          ([dlist[0][@"sameSite"] isEqualToString:@"unspecified"] || [dlist[0][@"sameSite"] isEqualToString:@"none"]));
    mb_host_browser_drop_partition(u16(upart));
    mb_host_browser_drop_partition(u16(@""));

    // 7f. RFC 6265bis §4.1.3.1 cookie name prefixes (__Secure- / __Host-, ASCII case-insensitive).
    NSString *pfx_part = [NSString stringWithFormat:@"cookie-prefix-%d", (int)getpid()];
    [posted_system_events removeAllObjects];
    NSString *pfx_json =
        @"[{\"i\":0,\"name\":\"__Host-refused\",\"value\":\"x\",\"domain\":\"example.invalid\",\"path\":\"/\","
        @"\"secure\":false,\"httpOnly\":false,\"sameSite\":\"lax\"},"
        @"{\"i\":1,\"name\":\"__HOST-nosec\",\"value\":\"x\",\"domain\":\"example.invalid\",\"path\":\"/\","
        @"\"secure\":false,\"httpOnly\":false,\"sameSite\":\"lax\"},"
        @"{\"i\":2,\"name\":\"__Host-dotdom\",\"value\":\"x\",\"domain\":\".example.invalid\",\"path\":\"/\","
        @"\"secure\":true,\"httpOnly\":false,\"sameSite\":\"lax\"},"
        @"{\"i\":3,\"name\":\"__Host-noho\",\"value\":\"x\",\"domain\":\"example.invalid\",\"hostOnly\":false,\"path\":\"/\","
        @"\"secure\":true,\"httpOnly\":false,\"sameSite\":\"lax\"},"
        @"{\"i\":4,\"name\":\"__Host-subpath\",\"value\":\"x\",\"domain\":\"example.invalid\",\"path\":\"/sub\","
        @"\"secure\":true,\"httpOnly\":false,\"sameSite\":\"lax\"},"
        @"{\"i\":5,\"name\":\"__Secure-refused\",\"value\":\"x\",\"domain\":\"example.invalid\",\"path\":\"/\","
        @"\"secure\":false,\"httpOnly\":false,\"sameSite\":\"lax\"},"
        @"{\"i\":6,\"name\":\"__SECURE-nosec\",\"value\":\"x\",\"domain\":\".example.invalid\",\"path\":\"/sub\","
        @"\"secure\":false,\"httpOnly\":false,\"sameSite\":\"lax\"},"
        @"{\"i\":7,\"name\":\"__Host-ok\",\"value\":\"hv1\",\"domain\":\"example.invalid\",\"path\":\"/\","
        @"\"secure\":true,\"httpOnly\":true,\"sameSite\":\"lax\"},"
        @"{\"i\":8,\"name\":\"__Host-ok-ho\",\"value\":\"hv2\",\"domain\":\"example.invalid\",\"hostOnly\":true,\"path\":\"/\","
        @"\"secure\":true,\"httpOnly\":false,\"sameSite\":\"lax\"},"
        @"{\"i\":9,\"name\":\"__Secure-ok\",\"value\":\"sv1\",\"domain\":\".example.invalid\",\"path\":\"/sub\","
        @"\"secure\":true,\"httpOnly\":false,\"sameSite\":\"lax\"}]";
    int32_t pset = mb_host_browser_set_cookies_async(u16(pfx_part), 0, 0, u16(pfx_json));
    CHECK(pset > 0);
    NSDictionary *pset_ev = system_event_until(@"browser_cookies_set", pset, CACurrentMediaTime() + 5);
    CHECK(pset_ev != nil && [pset_ev[@"ok"] boolValue]);
    CHECK([pset_ev[@"written"] intValue] == 3 && [pset_ev[@"skipped"] intValue] == 0 &&
          [pset_ev[@"failed"] intValue] == 7);
    NSArray *pits = pset_ev[@"items"];
    CHECK(pits.count == 10);
    for (int i = 0; i < 7; i++) {
      CHECK([pits[i][@"status"] isEqualToString:@"failed"] &&
            [pits[i][@"error"] isKindOfClass:NSString.class] && [pits[i][@"error"] length] > 0);
    }
    for (int i = 7; i < 10; i++) {
      CHECK([pits[i][@"status"] isEqualToString:@"written"]);
    }
    int32_t pget = mb_host_browser_get_cookies(u16(pfx_part), 0);
    CHECK(pget > 0);
    NSDictionary *pget_ev = system_event_until(@"browser_cookies_get", pget, CACurrentMediaTime() + 5);
    CHECK(pget_ev != nil && [pget_ev[@"ok"] boolValue]);
    NSArray *plist = pget_ev[@"cookies"];
    CHECK(plist.count == 3);
    BOOL sawHostOk = NO, sawHostOkHo = NO, sawSecOk = NO;
    for (NSDictionary *m in plist) {
      NSString *nm = m[@"name"];
      if ([nm isEqualToString:@"__Host-ok"]) {
        sawHostOk = [m[@"hostOnly"] boolValue] && [m[@"secure"] boolValue] && [m[@"path"] isEqualToString:@"/"];
      } else if ([nm isEqualToString:@"__Host-ok-ho"]) {
        sawHostOkHo = [m[@"hostOnly"] boolValue] && [m[@"secure"] boolValue] && [m[@"path"] isEqualToString:@"/"];
      } else if ([nm isEqualToString:@"__Secure-ok"]) {
        sawSecOk = ![m[@"hostOnly"] boolValue] && [m[@"secure"] boolValue] && [m[@"path"] isEqualToString:@"/sub"];
      } else {
        CHECK(false);
      }
    }
    CHECK(sawHostOk && sawHostOkHo && sawSecOk);
    mb_host_browser_drop_partition(u16(pfx_part));
  }
}

// A stream the canvas draws from now on: its view stays where it was a little longer, under every other, and goes then.
// Placed again meanwhile it is as it was, and stays.
static void run_stream_leaves(void) {
  mb_views_forget(7);
  CHECK(mb_views_root_of(7, NSMakeRect(0, 0, 800, 600)) != nil);
  mb_views_use(7);
  int32_t a = open_stream(), b = open_stream();
  place(a, 10, 10);
  place(b, 300, 10);
  PView *va = box_of(a), *vb = box_of(b);
  CHECK(!va.hidden && !vb.hidden);
  NSRect at = vb.frame;
  moved(7);
  mb_host_view_place(b, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0);
  // (said to its window: the frame without its hole goes with this transaction)
  CHECK(moved(7) == 1);
  CHECK(!views[@(b)].shown && !vb.hidden && NSEqualRects(vb.frame, at) && vb.layer.zPosition < va.layer.zPosition);
  place(b, 320, 10);
  CHECK(!vb.hidden && vb.frame.origin.x == 320 && vb.layer.zPosition == va.layer.zPosition);
  double until = CFAbsoluteTimeGetCurrent() + 3 * STREAM_LEAVES_S;
  while (CFAbsoluteTimeGetCurrent() < until) CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.02, false);
  CHECK(!vb.hidden);
  mb_host_view_place(b, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0);
  CHECK(!vb.hidden);
  views_pump_until(^BOOL { return vb.hidden; }, 4.0);
  CHECK(vb.hidden && !va.hidden);
  // its corners round, then gone, then back square: square, whatever it was told on its way out
  for (int round = 1; round >= 0; round--) {
    mb_host_view_place(b, 0, 0, 200, 100, 0, 0, 200, 100, 10 * round, 10 * round, 10 * round, 10 * round, 1);
    CHECK((views[@(b)].content.layer.mask != nil) == (round != 0));
    mb_host_view_place(b, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0);
  }
  // in a window that is seen through it leaves with its frame, as the others do: nothing there hides it
  place(b, 320, 10);
  clear_wid = 7;
  mb_host_view_place(b, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0);
  CHECK(vb.hidden && !va.hidden);
  place(b, 320, 10);
  CHECK(!vb.hidden && vb.layer.zPosition == va.layer.zPosition);
  clear_wid = 0;
  mb_host_view_place(b, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0);
  CHECK(!vb.hidden);
  clear_wid = -1;
  mb_host_view_close(a);
  mb_host_view_close(b);
  mb_views_forget(7);
  mb_views_use(0);
}

// Where view vid lies in its window by its layers, its box's with the transform `look`. (AppKit puts them together as the
// window is drawn, and these windows never are: here they are put together as it will.)
static CGRect lies_at(int32_t vid, CATransform3D look) {
  CALayer *l = box_of(vid).layer, *root = [CALayer layer], *box = [CALayer layer], *content = [CALayer layer];
  box.anchorPoint = l.anchorPoint;
  box.bounds = l.bounds;
  box.position = l.position;
  box.transform = look;
  content.frame = views[@(vid)].content.layer.frame;
  [root addSublayer:box];
  [box addSublayer:content];
  return [content convertRect:content.bounds toLayer:root];
}

static BOOL near(CGRect a, CGRect b) {
  return fabs(a.origin.x - b.origin.x) + fabs(a.origin.y - b.origin.y) + fabs(a.size.width - b.size.width) + fabs(a.size.height - b.size.height) < 0.001;
}

// While a window is held (window 7), what is put elsewhere in it looks as it did before, of whatever size and however cut,
// but what was not seen in that window; put elsewhere once more before that time is over, it looks as before the first.
// Placed again once the window is not held, a view is seen there at once.
static void run_held_look(void) {
  enum { NOW, HELD, AGAIN, OTHER = 6 };
  for (int i = OTHER; i <= 7; i++) {
    mb_views_forget(i);
    CHECK(mb_views_root_of(i, CGRectMake(0, 0, 800, 600)) != nil);
  }
  mb_views_use(7);
  CHECK(mb_views_stream_window(1) == -1);
  const int32_t a = open_stream_of(1), b = open_stream_of(2);
  place(b, 0, 0);
  const struct {
    double x, y, w, h, left, top;  // (so much of it cut off)
    int wid, look;                 // (AGAIN: as before the last one)
    double in;                     // the window held till so long from now, s (no clock waited for); -1: as it is already
  } steps[] = {
      {0, 0, 800, 450, 0, 0, 7, NOW, 5},  // (the first time)
      {0, 57, 800, 335, 0, 0, 7, HELD, 5},
      {120, 40, 200, 500, 60, 90, 7, HELD, 6},
      {125, 45, 210, 480, 0, 30, 7, AGAIN, -1},
      {125, 40, 200, 500, 60, 90, 7, NOW, 0},
      {130, 40, 200, 480, 10, 0, 7, HELD, 5},
      {135, 40, 220, 470, 0, 20, 7, HELD, 7},  // (held once more before that)
      {10, 45, 200, 0, 0, 0, 7, NOW, 5},
      {10, 50, 200, 100, 0, 0, 7, NOW, 5},
      {10, 50, 0, 100, 0, 0, 7, NOW, 5},
      {10, 60, 200, 100, 0, 0, 7, NOW, 5},
      {10, 60, 200, 110, 0, 0, OTHER, NOW, 5},  // (to a window that is not held, and back)
      {20, 60, 210, 100, 0, 0, OTHER, NOW, 5},
      {30, 60, 210, 100, 0, 0, 7, NOW, 5},
      {30, 65, 211, 110, 0, 0, 7, HELD, 5},
  };
  CGRect was = CGRectZero, before = CGRectZero;
  for (int i = 0; i < (int)(sizeof steps / sizeof steps[0]); i++) {
    const double now = CACurrentMediaTime();
    const int wid = steps[i].wid;
    const CGRect is = CGRectMake(steps[i].x, steps[i].y, steps[i].w, steps[i].h);
    if (steps[i].in >= 0) held_till = steps[i].in > 0 ? now + steps[i].in : 0;
    if (steps[i].look != AGAIN) before = was;
    mb_views_use(wid);
    mb_host_view_place(a, is.origin.x, is.origin.y, is.size.width, is.size.height, is.origin.x + steps[i].left, is.origin.y + steps[i].top, CGRectGetMaxX(is),
                       CGRectGetMaxY(is), 0, 0, 0, 0, 1);
    CHECK(mb_views_stream_window(1) == wid && mb_views_stream_window(2) == 7);
    // (its layer about its corner, as AppKit has it, and about its middle, as UIKit does)
    CALayer *l = box_of(a).layer;
    const CGRect box = l.frame;
    const CGPoint anchor = l.anchorPoint;
    for (int middle = 0; middle < 2; middle++) {
      if (middle) l.anchorPoint = CGPointMake(0.5, 0.5), l.frame = box, looks_as_it_was(views[@(a)]);
      CABasicAnimation *look = (CABasicAnimation *)[l animationForKey:@"invar.look"];
      CGRect at = lies_at(a, CATransform3DIdentity), looks = CGRectZero;
      if (look) {
        CHECK([look.keyPath isEqual:@"transform"] && [look.fromValue isEqual:look.toValue]);
        CHECK(look.beginTime < now && fabs(look.beginTime + look.duration - held_till) < 1e-6);
        looks = lies_at(a, [look.toValue CATransform3DValue]);
      }
      if (!near(at, is) || (steps[i].look == NOW ? look != nil : !look || !near(looks, before))) {
        fprintf(stderr, "%s:%d: failed: step %d, %s: at %s, looks as at %s till then\n", __FILE__, __LINE__, i, middle ? "about its middle" : "as it is", NSStringFromRect(at).UTF8String, look ? NSStringFromRect(looks).UTF8String : "none");
        failed++;
      }
    }
    l.anchorPoint = anchor, l.frame = box;
    was = is;
  }
  // one that was hidden comes back
  box_of(a).hidden = YES;
  held_till = CACurrentMediaTime() + 5;
  mb_host_view_place(a, 10, 10, 200, 100, 10, 10, 210, 110, 0, 0, 0, 0, 1);
  CHECK(!box_of(a).hidden && ![box_of(a).layer animationForKey:@"invar.look"]);
  held_till = 0;
  mb_host_view_close(a);
  mb_host_view_close(b);
  CHECK(mb_views_stream_window(1) == -1);
  mb_views_use(0);
  for (int i = OTHER; i <= 7; i++) mb_views_forget(i);
}

// The colour (ARGB) in the middle of what lies under window `wid`'s canvas in its picture, 0 where nothing does.
static uint32_t under_canvas(int wid) {
  enum { W = 200, H = 100 };
  static uint32_t px[W * H];
  memset(px, 0, sizeof px);
  CGColorSpaceRef cs = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
  CGContextRef c = CGBitmapContextCreate(px, W, H, 8, W * 4, cs, (CGBitmapInfo)kCGImageAlphaPremultipliedFirst | kCGBitmapByteOrder32Little);
  drawn_wid = wid;
  mb_views_draw_under(c, 1);
  drawn_wid = 0;
  CGContextRelease(c);
  CGColorSpaceRelease(cs);
  return px[H / 2 * W + W / 2];
}

// Two windows, a stream's view in each at the same place: the picture of each has its own view and never the other's,
// whether that window is shown, hidden or gone, its view seen or not.
static void run_picture_of_one_window(void) {
  enum { RED = 0xFFFF0000, GREEN = 0xFF00FF00 };
  mb_views_forget(7);
  NSWindow *w[2];
  for (int i = 0; i < 2; i++) {
    w[i] = [[NSWindow alloc] initWithContentRect:NSMakeRect(0, 0, 200, 100)
                                       styleMask:NSWindowStyleMaskTitled
                                         backing:NSBackingStoreBuffered
                                           defer:NO];
    w[i].releasedWhenClosed = NO;
  }
  PView *first = mb_views_root(CGRectMake(0, 0, 200, 100)), *second = mb_views_root_of(7, CGRectMake(0, 0, 200, 100));
  CHECK(!first.superview);
  [w[0].contentView addSubview:first];
  [w[1].contentView addSubview:second];
  mb_views_use(0);
  int32_t a = open_stream_of(1);
  place(a, 0, 0);
  CHECK(under_canvas(0) == RED && under_canvas(7) == 0);
  mb_views_use(7);
  int32_t b = open_stream_of(2);
  place(b, 0, 0);
  CHECK(box_of(a).window == w[0] && box_of(b).window == w[1]);
  CHECK(under_canvas(0) == RED && under_canvas(7) == GREEN);
  // (a window that is not there)
  CHECK(under_canvas(3) == 0);
  mb_views_set_window_visible(7, 0);
  CHECK(under_canvas(0) == RED && under_canvas(7) == GREEN);
  mb_views_set_window_visible(7, 1);
  // out of sight, its box still there for the moment (run_stream_leaves), and put back
  mb_views_use(0);
  mb_host_view_place(a, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0);
  CHECK(!box_of(a).hidden && under_canvas(0) == 0 && under_canvas(7) == GREEN);
  place(a, 0, 0);
  CHECK(under_canvas(0) == RED);
  // handed to the other window: gone from its own, and under the view there, which was opened after it
  mb_views_use(7);
  place(a, 0, 0);
  CHECK(under_canvas(0) == 0 && under_canvas(7) == GREEN);
  mb_host_view_place(b, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0);
  CHECK(under_canvas(0) == 0 && under_canvas(7) == RED);
  place(b, 0, 0);
  mb_views_use(0);
  place(a, 0, 0);
  CHECK(under_canvas(0) == RED && under_canvas(7) == GREEN);
  // the other window gone, its view not closed yet
  mb_views_forget(7);
  CHECK(views[@(b)] && under_canvas(0) == RED && under_canvas(7) == 0);
  mb_host_view_close(a);
  CHECK(under_canvas(0) == 0);
  mb_host_view_close(b);
  mb_views_use(0);
  [first removeFromSuperview];
  for (int i = 0; i < 2; i++) [w[i] close];
}

static void run_canvas_hover_sync(void) {
  // Verify sync_hover_for_window signals mb_app_sync_canvas_hover(wid) when a page view is placed or
  // updated in an off-top / pass-through window so the host can clear stale canvas hover outside frames.
  mb_views_forget(7);
  NSWindow *w = [[NSWindow alloc] initWithContentRect:NSMakeRect(0, 0, 320, 240)
                                            styleMask:NSWindowStyleMaskTitled
                                              backing:NSBackingStoreBuffered
                                                defer:NO];
  NSView *root = mb_views_root_of(7, NSMakeRect(0, 0, 320, 240));
  [w.contentView addSubview:root];
  mb_views_use(7);
  canvas_hover_sync_calls = 0;
  canvas_hover_sync_last_wid = -1;
  sync_hover_for_window(7);
  CHECK(canvas_hover_sync_calls == 1);
  CHECK(canvas_hover_sync_last_wid == 7);
  mb_views_forget(7);
  mb_views_use(0);
}

// Whether `c` is the sRGB colour 0xRRGGBBAA `rgba` (each part within a step of 8 bits).
static BOOL is_srgb(CGColorRef c, uint32_t rgba) {
  if (!c) return NO;
  CGColorSpaceRef srgb = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
  CGColorRef m = CGColorCreateCopyByMatchingToColorSpace(srgb, kCGRenderingIntentDefault, c, NULL);
  CGColorSpaceRelease(srgb);
  if (!m) return NO;
  BOOL ok = CGColorGetNumberOfComponents(m) == 4;
  const CGFloat *k = CGColorGetComponents(m);
  for (int i = 0; ok && i < 4; i++) ok = fabs(k[i] - (rgba >> (24 - 8 * i) & 255) / 255.0) < 0.6 / 255.0;
  CGColorRelease(m);
  return ok;
}

// A web view's backing (kinds 2, 3, 5): a view of its page's background colour under its web view in its box from its
// open, taking no input, at its content's rect and cut to its corners as it is placed, recoloured as the app asks.
static void check_bg_view(int32_t vid, uint32_t want, const char *label) {
  MBNative *v = views[@(vid)];
  CHECK(v && v.bg && v.content && v.box);
  if (!v || !v.bg) {
    fprintf(stderr, "apple_views_test: backing %s: none\n", label);
    return;
  }
  CHECK([v.bg isKindOfClass:MBBackingView.class]);
  CHECK(v.bg.superview == v.box && v.content.superview == v.box);
  NSUInteger bi = [v.box.subviews indexOfObject:v.bg], ci = [v.box.subviews indexOfObject:v.content];
  CHECK(bi != NSNotFound && ci != NSNotFound && bi < ci);  // under its web view
  CHECK([v.bg hitTest:NSMakePoint(1, 1)] == nil);
  CHECK(v.bg.wantsLayer && v.bg.layer);
  CHECK(v.bgRgba == want);
  if ((want & 255) == 0) {
    CHECK(v.bg.hidden && v.bg.layer.backgroundColor == NULL);
  } else {
    CHECK(!v.bg.hidden && is_srgb(v.bg.layer.backgroundColor, want));
  }
}

static void run_native_view_backing(void) {
  CGRect fr = CGRectMake(0, 0, 800, 600);
  PView *root = mb_views_root_of(0, fr);
  mb_views_use(0);
  int32_t white = mb_host_view_open(5, u16(@"https://example.invalid/"));
  int32_t dark = mb_host_view_open(5, u16(@"https://example.invalid/\n{\"bg\":505290495}"));  // 0x1E1E1EFF
  int32_t clear = mb_host_view_open(5, u16(@"https://example.invalid/\n{\"bg\":0}"));
  int32_t page = mb_host_view_open(2, u16(@"<p>hi</p>"));
  int32_t stream = open_stream();
  CHECK(white > 0 && dark > 0 && clear > 0 && page > 0 && stream > 0);
  check_bg_view(white, 0xFFFFFFFFu, "browser default");
  check_bg_view(dark, 0x1E1E1EFFu, "browser dark");
  check_bg_view(clear, 0, "browser transparent");
  check_bg_view(page, 0xFFFFFFFFu, "page");
  CHECK(views[@(stream)].bg == nil);  // (a stream's picture has none)

  // placed: at its content's rect, its corners cut as its content's are; square again: no mask
  MBNative *v = views[@(dark)];
  mb_host_view_place(dark, 30, 40, 300, 200, 20, 30, 500, 400, 12, 12, 12, 12, 1);
  CHECK(v.box.superview == root && !v.box.hidden);
  CHECK(CGRectEqualToRect(v.bg.frame, v.content.frame));
  CHECK(CGRectEqualToRect(v.bg.frame, CGRectMake(10, 10, 300, 200)));
  CHECK([v.bg.layer.mask isKindOfClass:CAShapeLayer.class] && [v.content.layer.mask isKindOfClass:CAShapeLayer.class]);
  if ([v.bg.layer.mask isKindOfClass:CAShapeLayer.class] && [v.content.layer.mask isKindOfClass:CAShapeLayer.class])
    CHECK(CGPathEqualToPath(((CAShapeLayer *)v.bg.layer.mask).path, ((CAShapeLayer *)v.content.layer.mask).path));
  mb_host_view_place(dark, 30, 40, 400, 250, 20, 30, 500, 400, 12, 12, 12, 12, 1);
  CHECK(CGRectEqualToRect(v.bg.frame, CGRectMake(10, 10, 400, 250)));
  mb_host_view_place(dark, 30, 40, 400, 250, 20, 30, 500, 400, 0, 0, 0, 0, 1);
  CHECK(v.bg.layer.mask == nil && v.content.layer.mask == nil);
  check_bg_view(dark, 0x1E1E1EFFu, "browser dark, placed");

  // circular corners (negative radii): first show installs circular mask, mode toggle changes path, zero clears mask
  int32_t circ_v = mb_host_view_open(5, u16(@"https://example.invalid/\n{\"bg\":505290495}"));
  CHECK(circ_v > 0);
  MBNative *cv = views[@(circ_v)];
  mb_host_view_place(circ_v, 30, 40, 200, 120, 20, 30, 500, 400, -24, 0, -12, 0, 1);
  CHECK([cv.bg.layer.mask isKindOfClass:CAShapeLayer.class] && [cv.content.layer.mask isKindOfClass:CAShapeLayer.class]);
  CGPathRef circ_path = [cv.content.layer.mask isKindOfClass:CAShapeLayer.class]
                            ? CGPathCreateCopy(((CAShapeLayer *)cv.content.layer.mask).path)
                            : NULL;
  CHECK(circ_path != NULL);
  if ([cv.bg.layer.mask isKindOfClass:CAShapeLayer.class] && circ_path)
    CHECK(CGPathEqualToPath(((CAShapeLayer *)cv.bg.layer.mask).path, circ_path));
  mb_host_view_place(circ_v, 30, 40, 200, 120, 20, 30, 500, 400, 24, 0, 12, 0, 1);
  CHECK([cv.content.layer.mask isKindOfClass:CAShapeLayer.class]);
  if ([cv.content.layer.mask isKindOfClass:CAShapeLayer.class] && circ_path)
    CHECK(!CGPathEqualToPath(((CAShapeLayer *)cv.content.layer.mask).path, circ_path));
  mb_host_view_place(circ_v, 30, 40, 200, 120, 20, 30, 500, 400, -24, 0, -12, 0, 1);
  CHECK([cv.content.layer.mask isKindOfClass:CAShapeLayer.class]);
  if ([cv.content.layer.mask isKindOfClass:CAShapeLayer.class] && circ_path)
    CHECK(CGPathEqualToPath(((CAShapeLayer *)cv.content.layer.mask).path, circ_path));
  mb_host_view_place(circ_v, 30, 40, 200, 120, 20, 30, 500, 400, 0, 0, 0, 0, 1);
  CHECK(cv.bg.layer.mask == nil && cv.content.layer.mask == nil);
  if (circ_path) CGPathRelease(circ_path);
  mb_host_view_close(circ_v);

  // its colour as the app asks (view_tell 8): another, transparent (hidden), back; words that are no colour change it
  // not; a page's (no browser's) stays
  mb_host_view_tell(dark, 8, u16(@"4278190335"));  // 0xFF0000FF
  check_bg_view(dark, 0xFF0000FFu, "browser red");
  mb_host_view_tell(dark, 8, u16(@"0"));
  check_bg_view(dark, 0, "browser made transparent");
  mb_host_view_tell(dark, 8, u16(@"16711808"));  // 0x00FF0080: half transparent, shown so
  check_bg_view(dark, 0x00FF0080u, "browser half green");
  mb_host_view_tell(dark, 8, u16(@"garbage"));
  check_bg_view(dark, 0x00FF0080u, "browser after no colour");
  mb_host_view_tell(clear, 8, u16(@"4294967295"));
  check_bg_view(clear, 0xFFFFFFFFu, "browser transparent made white");
  mb_host_view_tell(page, 8, u16(@"4278190335"));
  check_bg_view(page, 0xFFFFFFFFu, "page after a browser's colour");

  // closed: let go of with its box
  for (NSNumber *n in @[ @(white), @(dark), @(clear), @(page), @(stream) ]) {
    MBNative *o = views[n];
    mb_host_view_close(n.intValue);
    CHECK(o.bg == nil && o.box.superview == nil);
  }
}

// A media capture request's origin and frame as WebKit would give them (WebKit makes its own alone): duck-typed
// stand-ins, the delegate asking only these of them.
@interface MBFakeOrigin : NSObject
@property(nonatomic, copy) NSString *protocol, *host;
@property(nonatomic) NSInteger port;
@end
@implementation MBFakeOrigin
@end
@interface MBFakeFrame : NSObject
@property(nonatomic, strong) NSURLRequest *request;
@property(nonatomic, strong) MBFakeOrigin *securityOrigin;
@property(nonatomic) BOOL mainFrame;
@end
@implementation MBFakeFrame
- (BOOL)isMainFrame {
  return self.mainFrame;
}
@end
// What a page's script posts (WebKit makes its own alone): its body.
@interface MBFakeScriptMessage : WKScriptMessage
@property(nonatomic, strong) id fakeBody;
@end
@implementation MBFakeScriptMessage
- (id)body {
  return self.fakeBody;
}
@end

// A navigation as WebKit would decide it in a frame of the page (not its main frame).
@interface MBFakeFrameNavAction : MBFakeNavAction
@property(nonatomic, strong) MBFakeFrame *fakeFrame;
@end
@implementation MBFakeFrameNavAction
- (WKFrameInfo *)targetFrame {
  return (WKFrameInfo *)self.fakeFrame;
}
@end

// What view `v` (a page's or a site's) said to the app on its main frame going to `url` (a navigation decided: allowed
// or not, `*allowed`), or a new window's to it (`window`, a GET): the leave said, nil where none.
static NSDictionary *left_by(MBNative *v, NSString *url, BOOL window, BOOL *allowed) {
  [v.said removeAllObjects];
  if (window) new_window(v, url, @"GET");
  else {
    BOOL ok = decide_nav(v, url, WKNavigationTypeLinkActivated);
    if (allowed) *allowed = ok;
  }
  NSDictionary *e = last_said(v);
  return e[@"leave"] ? e : nil;
}

// A page's (kind 2) and a site's (kind 3) links left by: told to the app (leave, gesture never: WebKit gives no word
// of a person's), a new window's too (target="_blank", window.open), none about:, data:, blob:, javascript:, file:
// (any case) nor a site's own; a frame's not; a site's own new window followed in its view, not told.
static void run_page_site_leave(void) {
  // (as a host of the app reads them: url_parts.h)
  CHECK(mb_url_leave_ok("https://example.com/", NULL) && !mb_url_leave_ok("FILE:///etc/passwd", NULL));
  CHECK(!mb_url_leave_ok("demo-preview://svc/x", "demo-preview:"));
  int32_t page = mb_host_view_open(2, u16(@"<a href=\"https://example.com/\" target=\"_blank\">x</a>"));
  int32_t site = mb_host_view_open(3, u16(@"/"));
  CHECK(page > 0 && site > 0);
  MBNative *vp = views[@(page)], *vs = views[@(site)];
  // (its UI delegate: a script's window.open is handed to it alone, asked of no navigation policy)
  CHECK(vp.web.UIDelegate == vp && vs.web.UIDelegate == vs);
  // a real web view's script opening a window, as WebKit hands it over: told as a link left by, none opened
  int32_t opener = mb_host_view_open(2, u16(@"<script>window.open('https://example.com/wo?x=1')</script>"));
  CHECK(opener > 0);
  MBNative *vo = views[@(opener)];
  NSDictionary *opened = nil;
  for (CFAbsoluteTime end = CFAbsoluteTimeGetCurrent() + 10.0; !opened && CFAbsoluteTimeGetCurrent() < end;) {
    CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.02, true);
    for (NSString *said in vo.said) {
      NSDictionary *e = [NSJSONSerialization JSONObjectWithData:[said dataUsingEncoding:NSUTF8StringEncoding] options:0 error:nil];
      if (e[@"leave"]) opened = e;
    }
  }
  CHECK([opened[@"leave"] isEqualToString:@"https://example.com/wo?x=1"] && ![opened[@"gesture"] boolValue]);
  mb_host_view_close(opener);
  NSArray<NSString *> *refused = @[
    @"file:///etc/passwd", @"FILE:///etc/passwd", @"javascript:alert(1)", @"JavaScript:alert(1)", @"data:text/html,x",
    @"DATA:,x", @"blob:https://example.com/1", @"about:blank", @"ABOUT:srcdoc"
  ];
  for (MBNative *v in @[ vp, vs ]) {
    BOOL ok = YES;
    NSDictionary *e = left_by(v, @"https://example.com/a?b=1", NO, &ok);
    CHECK(!ok && [e[@"leave"] isEqualToString:@"https://example.com/a?b=1"] && e[@"gesture"] && ![e[@"gesture"] boolValue]);
    e = left_by(v, @"mailto:a@example.com", NO, &ok);
    CHECK(!ok && [e[@"leave"] isEqualToString:@"mailto:a@example.com"]);
    for (NSString *u in refused) CHECK(left_by(v, u, NO, NULL) == nil);
    // (a new window's, as WebKit hands it to the UI delegate where its policy let it through)
    e = left_by(v, @"https://example.com/new", YES, NULL);
    CHECK([e[@"leave"] isEqualToString:@"https://example.com/new"] && ![e[@"gesture"] boolValue]);
    for (NSString *u in refused) CHECK(left_by(v, u, YES, NULL) == nil);
    // (a frame's own navigation: never told)
    MBFakeFrameNavAction *a = [MBFakeFrameNavAction new];
    a.fakeFrame = [MBFakeFrame new];
    a.fakeFrame.mainFrame = NO;
    a.fakeRequest = [NSURLRequest requestWithURL:[NSURL URLWithString:@"https://example.com/frame"]];
    a.fakeType = WKNavigationTypeLinkActivated;
    [v.said removeAllObjects];
    [v webView:v.web decidePolicyForNavigationAction:a decisionHandler:^(WKNavigationActionPolicy p) { (void)p; }];
    CHECK(last_said(v)[@"leave"] == nil);
  }
  // a page's about:blank stays; a site's own scheme goes, any case, and is never told (its new window's neither)
  BOOL ok = NO;
  CHECK(left_by(vp, @"about:blank", NO, &ok) == nil && ok);
  NSString *own = [kSiteScheme stringByAppendingString:@"://svc/next"];
  CHECK(left_by(vs, own, NO, &ok) == nil && ok);
  CHECK(left_by(vs, own.uppercaseString, NO, &ok) == nil && ok);
  CHECK(left_by(vs, own, YES, NULL) == nil);
  CHECK(left_by(vs, [kSiteScheme stringByAppendingString:@"://other/"], YES, NULL) == nil);
  mb_host_view_close(page);
  mb_host_view_close(site);
}

// A frame's navigation in view `v` to `url` (not its main frame), decided: whether it is allowed.
static BOOL decide_frame_nav(MBNative *v, NSString *url) {
  MBFakeFrameNavAction *a = [MBFakeFrameNavAction new];
  a.fakeFrame = [MBFakeFrame new];
  a.fakeFrame.mainFrame = NO;
  a.fakeRequest = [NSURLRequest requestWithURL:[NSURL URLWithString:url]];
  a.fakeType = WKNavigationTypeOther;
  __block int got = -1;
  [v webView:v.web decidePolicyForNavigationAction:a decisionHandler:^(WKNavigationActionPolicy p) {
    got = p == WKNavigationActionPolicyAllow;
  }];
  CHECK(got >= 0);
  return got == 1;
}

// An unbridged site's (an untrusted offline preview) frames go only to its own scheme, about:blank, about:srcdoc and
// blob:, anything else stopped and never told; its main frame's link elsewhere told as before, about: ones not; a
// bridged site's frames as before (anywhere).
static void run_unbridged_site_frames(void) {
  int32_t un = mb_host_view_open(3, u16(@"/\n{\"bridged\":false}"));
  int32_t br = mb_host_view_open(3, u16(@"/"));
  CHECK(un > 0 && br > 0);
  MBNative *vu = views[@(un)], *vb = views[@(br)];
  CHECK(vu.unbridged && !vb.unbridged);
  NSString *own = [kSiteScheme stringByAppendingString:@"://svc/document"];
  // (about:'s ?query and #fragment forms are mb_site_unbridged_local_url's, browser_settings_test.c: macOS 15's
  // Foundation and CFURL encode an opaque about:'s "#" as "%23", which is refused)
  NSArray<NSString *> *fine = @[ own, own.uppercaseString, @"about:blank", @"about:srcdoc", @"blob:null/1234" ];
  for (NSString *u in fine) {
    [vu.said removeAllObjects];
    CHECK(decide_frame_nav(vu, u));
    CHECK(vu.said.count == 0);
  }
  NSArray<NSString *> *stopped = @[
    @"https://attacker.example/?leak=1", @"http://attacker.example/", @"file:///etc/passwd", @"data:text/html,x",
    @"javascript:alert(1)", @"about:settings", @"about:blank2", @"about:blank%23x", @"blob:", @"mailto:a@example.com"
  ];
  for (NSString *u in stopped) {
    [vu.said removeAllObjects];
    CHECK(!decide_frame_nav(vu, u));
    CHECK(vu.said.count == 0);
  }
  // (its main frame: a link elsewhere told, cancelled; about:settings cancelled, not told)
  BOOL ok = YES;
  NSDictionary *e = left_by(vu, @"https://attacker.example/", NO, &ok);
  CHECK(!ok && [e[@"leave"] isEqualToString:@"https://attacker.example/"]);
  ok = YES;
  CHECK(left_by(vu, @"about:settings", NO, &ok) == nil && !ok && vu.said.count == 0);
  CHECK(left_by(vu, own, NO, &ok) == nil && ok);
  CHECK(left_by(vu, @"about:blank", NO, &ok) == nil && ok);
  // a bridged site's frames: as before, anywhere
  [vb.said removeAllObjects];
  CHECK(decide_frame_nav(vb, @"https://example.com/frame") && vb.said.count == 0);
  CHECK(left_by(vb, @"about:settings", NO, &ok) == nil && ok);
  mb_host_view_close(un);
  mb_host_view_close(br);
}

// Site `v` asked for `type` capture from `protocol://host:port`: the decision WebKit had now (-1 none yet), its
// handler kept in `*handler`'s place for a later one (decided writes to the int `*out`).
static NSInteger site_media_port;  // (the next request's origin's port: 0 none)
static void site_media_request(MBNative *v, NSString *protocol, NSString *host, BOOL main, WKMediaCaptureType type,
                               int *out) API_AVAILABLE(macos(12.0)) {
  MBFakeOrigin *o = [MBFakeOrigin new];
  o.protocol = protocol;
  o.host = host;
  o.port = site_media_port;
  MBFakeFrame *f = [MBFakeFrame new];
  f.securityOrigin = o;
  f.mainFrame = main;
  *out = -1;
  [v webView:v.web
      requestMediaCapturePermissionForOrigin:(WKSecurityOrigin *)o
                            initiatedByFrame:(WKFrameInfo *)f
                                        type:type
                             decisionHandler:^(WKPermissionDecision d) {
                               *out = d == WKPermissionDecisionGrant ? 1 : 0;
                             }];
}

static void run_browser_dialogs(void) {
  CHECK(!mb_host_view_open(5, u16(@"https://example.invalid/\n{\"dialog_ask\":1}")));
  int vid = mb_host_view_open(5, u16(@"https://example.invalid/\n{\"dialog_ask\":true}"));
  MBNative *v = views[@(vid)];
  MBFakeFrame *f = [MBFakeFrame new];
  f.mainFrame = YES;
  f.request = [NSURLRequest requestWithURL:[NSURL URLWithString:@"https://example.invalid/"]];
  WKFrameInfo *frame = (WKFrameInfo *)f;
  __block int calls = 0;
  NSString *answer = @"{\"ask\":1,\"accept\":true,\"text\":\"雪:\\\"\\n🚀\"}";
  [v webView:v.web runJavaScriptTextInputPanelWithPrompt:@"name" defaultText:@"default"
      initiatedByFrame:frame completionHandler:^(NSString *text) {
        calls++;
        CHECK([text isEqual:@"雪:\"\n🚀"]);
        mb_host_view_tell(vid, 12, u16(answer));
      }];
  NSDictionary *ask = last_said(v);
  CHECK([ask[@"dialog_ask"] intValue] == 1 && [ask[@"main_frame"] boolValue] && [ask[@"default"] isEqual:@"default"]);
  mb_host_view_tell(vid, 12, u16(answer));
  CHECK(calls == 1 && !v.dialogs.count);
  [v webView:v.web runJavaScriptConfirmPanelWithMessage:@"continue?" initiatedByFrame:frame completionHandler:^(BOOL ok) {
    CHECK(!ok);
    calls++;
    [v webView:v.web runJavaScriptAlertPanelWithMessage:@"new" initiatedByFrame:frame completionHandler:^{ calls++; }];
  }];
  [v webView:v.web didCommitNavigation:nil];
  CHECK(calls == 2 && v.dialogs.count == 1 && [last_said(v)[@"dialog_ask"] intValue] == 3);
  [v webViewWebContentProcessDidTerminate:v.web];
  CHECK(calls == 3 && !v.dialogs.count && [last_said(v)[@"dialog_gone"] isEqual:@0]);
  for (int i = 0; i < 65; ++i)
    [v webView:v.web runJavaScriptAlertPanelWithMessage:@"alert" initiatedByFrame:frame completionHandler:^{ calls++; }];
  CHECK(calls == 4 && v.dialogs.count == 64);
  mb_host_view_close(vid);
  CHECK(calls == 68 && !v.dialogs.count);
}

// A site's media capture requests: its own origin alone (its scheme's host `svc`), told as `site://svc`, only where
// the app asked (`media_ask`, its settings past its start read whole or refused); answered once, withdrawn on a new
// page and denied as it closes. And a person's own input on a page (mb_views_note_input) told with what it says next
// (`input_age_ms`, -1 before any).
static void run_site_media_and_input(void) {
  CGRect fr = CGRectMake(0, 0, 800, 600);
  mb_views_root_of(0, fr);
  mb_views_use(0);
  // settings refused: not true or false, a field of another kind, not an object, not JSON, a second line
  for (NSString *bad in @[ @"/\n{\"media_ask\":1}", @"/\n{\"media_ask\":true,\"partition\":\"x\"}", @"/\n[true]",
                           @"/\n{bad", @"/\n{\"media_ask\":true}\n{}", @"/a\r\n{\"media_ask\":true}" ])
    CHECK(mb_host_view_open(3, u16(bad)) == 0);
  int32_t plain = mb_host_view_open(3, u16(@"/"));
  int32_t off = mb_host_view_open(3, u16(@"/\n{\"media_ask\":false}"));
  int32_t on = mb_host_view_open(3, u16(@"/call\n{\"media_ask\":true}"));
  int32_t unbridged = mb_host_view_open(3, u16(@"/\n{\"bridged\":false}"));
  CHECK(plain > 0 && off > 0 && on > 0 && unbridged > 0);
  MBNative *vp = views[@(plain)], *vf = views[@(off)], *vo = views[@(on)], *vu = views[@(unbridged)];
  CHECK(!vp.mediaAsk && !vf.mediaAsk && vo.mediaAsk && !vu.mediaAsk);
  CHECK(!vp.unbridged && !vf.unbridged && !vo.unbridged && vu.unbridged);
  CHECK(vp.web.configuration.userContentController.userScripts.count > 0);
  CHECK(vu.web.configuration.userContentController.userScripts.count == 0);
  mb_host_view_tell(unbridged, 1, u16(@"window.__nope=1"));
  CHECK(vu.scripts.count == 0);
  mb_host_view_close(unbridged);
  CHECK(mb_host_view_open(3, u16(@"/\n{\"bridged\":0}")) == 0);
  CHECK(vp.web.UIDelegate == vp && vo.web.UIDelegate == vo);
  // (its start alone loaded, its settings never in its address)
  CHECK([vo.web.URL.path isEqualToString:@"/call"] || vo.web.URL == nil);
  if (@available(macOS 12.0, *)) {
    int d = -1;
    // without media_ask: denied at once, nothing said
    [vp.said removeAllObjects];
    site_media_request(vp, kSiteScheme, @"svc", YES, WKMediaCaptureTypeCamera, &d);
    CHECK(d == 0 && vp.said.count == 0);
    site_media_request(vf, kSiteScheme, @"svc", YES, WKMediaCaptureTypeCamera, &d);
    CHECK(d == 0);
    // another origin, a frame of another site, the scheme's other host, another scheme's svc: denied, nothing said
    [vo.said removeAllObjects];
    site_media_request(vo, @"https", @"evil.example", NO, WKMediaCaptureTypeMicrophone, &d);
    CHECK(d == 0);
    site_media_request(vo, kSiteScheme, @"svc2", YES, WKMediaCaptureTypeMicrophone, &d);
    CHECK(d == 0);
    site_media_request(vo, @"demo-other", @"svc", YES, WKMediaCaptureTypeMicrophone, &d);
    CHECK(d == 0);
    site_media_port = 8080;  // (its own scheme and host on a port: not its own origin)
    site_media_request(vo, kSiteScheme, @"svc", YES, WKMediaCaptureTypeMicrophone, &d);
    site_media_port = 0;
    CHECK(d == 0);
    CHECK(vo.said.count == 0 && vo.mediaAsks.count == 0);
    // its own: told as site://svc, pending till answered
    int d1 = -1, d2 = -1, d3 = -1;
    site_media_request(vo, kSiteScheme.uppercaseString, @"SVC", YES, WKMediaCaptureTypeCameraAndMicrophone, &d1);
    NSDictionary *e = last_said(vo);
    CHECK(d1 == -1 && [e[@"media_ask"] intValue] == 1 && [e[@"url"] isEqualToString:@"site://svc"]);
    CHECK([e[@"main_frame"] boolValue] && [e[@"kinds"] isEqual:(@[ @"audio", @"video" ])]);
    site_media_request(vo, kSiteScheme, @"svc", NO, WKMediaCaptureTypeMicrophone, &d2);
    e = last_said(vo);
    CHECK(d2 == -1 && [e[@"media_ask"] intValue] == 2 && ![e[@"main_frame"] boolValue] && [e[@"kinds"] isEqual:@[ @"audio" ]]);
    mb_host_view_tell(on, 10, u16(@"1:1"));
    CHECK(d1 == 1);
    mb_host_view_tell(on, 10, u16(@"1:0"));  // (answered once)
    CHECK(d1 == 1);
    mb_host_view_tell(on, 10, u16(@"2:0"));
    CHECK(d2 == 0 && vo.mediaAsks.count == 0);
    // a new page: pending ones denied, withdrawn (media_gone 0)
    site_media_request(vo, kSiteScheme, @"svc", YES, WKMediaCaptureTypeCamera, &d3);
    CHECK(d3 == -1 && vo.mediaAsks.count == 1);
    [vo.said removeAllObjects];
    [vo webView:vo.web didCommitNavigation:nil];
    CHECK(d3 == 0 && vo.mediaAsks.count == 0);
    CHECK([last_said(vo)[@"media_gone"] intValue] == 0);
    // its process gone: the same
    site_media_request(vo, kSiteScheme, @"svc", YES, WKMediaCaptureTypeCamera, &d3);
    CHECK(d3 == -1);
    [vo webViewWebContentProcessDidTerminate:vo.web];
    CHECK(d3 == 0 && vo.mediaAsks.count == 0);
    // closed: denied
    site_media_request(vo, kSiteScheme, @"svc", YES, WKMediaCaptureTypeMicrophone, &d3);
    CHECK(d3 == -1);
    mb_host_view_close(on);
    CHECK(d3 == 0 && vo.web.UIDelegate == nil);
    // a browser's answer path unchanged: a site's answer never reaches a closed one
    mb_host_view_tell(on, 10, u16(@"5:1"));
  }
  mb_host_view_close(off);

  // a person's input: none yet (-1); a mouse down on the page, then what it says carries how long ago (>= 0)
  NSWindow *w = [[NSWindow alloc] initWithContentRect:NSMakeRect(0, 0, 800, 600)
                                            styleMask:NSWindowStyleMaskTitled
                                              backing:NSBackingStoreBuffered
                                                defer:NO];
  mb_views_forget(6);
  PView *root = mb_views_root_of(6, fr);
  [w.contentView addSubview:root];
  mb_views_use(6);
  int32_t site = mb_host_view_open(3, u16(@"/"));
  MBNative *vs = views[@(site)];
  place(site, 100, 100);
  CHECK(vs.box.superview == root && vs.shown);
  MBPageSays *says = [MBPageSays new];
  says.view = vs;
  MBFakeScriptMessage *m = [MBFakeScriptMessage new];
  m.fakeBody = @"hi";
  [vs.said removeAllObjects];
  [says userContentController:vs.web.configuration.userContentController didReceiveScriptMessage:m];
  NSDictionary *e = last_said(vs);
  CHECK([e[@"said"] isEqualToString:@"hi"] && [e[@"input_age_ms"] doubleValue] == -1);
  // (a press off the page, and a mouse move over it: none)
  NSPoint off_page = [root convertPoint:NSMakePoint(20, 20) toView:nil];
  NSPoint on_page = [root convertPoint:NSMakePoint(150, 140) toView:nil];
  NSEvent *(^mouse)(NSEventType, NSPoint) = ^NSEvent *(NSEventType t, NSPoint p) {
    return [NSEvent mouseEventWithType:t location:p modifierFlags:0 timestamp:0 windowNumber:w.windowNumber
                               context:nil eventNumber:0 clickCount:1 pressure:1];
  };
  mb_views_note_input(6, mouse(NSEventTypeLeftMouseDown, off_page));
  mb_views_note_input(6, mouse(NSEventTypeMouseMoved, on_page));
  mb_views_note_input(5, mouse(NSEventTypeLeftMouseDown, on_page));  // (another window's)
  CHECK(!vs.hasInput);
  // (a page that lets every press through, or under what the app draws over it: none)
  vs.touchMode = @"through";
  mb_views_note_input(6, mouse(NSEventTypeLeftMouseDown, on_page));
  CHECK(!vs.hasInput);
  vs.touchMode = @"all";
  vs.covers = @[ @140, @130, @160, @150 ];
  mb_views_note_input(6, mouse(NSEventTypeRightMouseDown, on_page));
  CHECK(!vs.hasInput);
  vs.covers = @[];
  mb_views_note_input(6, mouse(NSEventTypeLeftMouseDown, on_page));
  CHECK(vs.hasInput);
  [says userContentController:vs.web.configuration.userContentController didReceiveScriptMessage:m];
  double age = [last_said(vs)[@"input_age_ms"] doubleValue];
  CHECK(age >= 0 && age < 2000);
  // (its age as the host counts it: from the press to the word)
  vs.lastInputMs = CACurrentMediaTime() * 1000.0 - 1234;
  [says userContentController:vs.web.configuration.userContentController didReceiveScriptMessage:m];
  age = [last_said(vs)[@"input_age_ms"] doubleValue];
  CHECK(age >= 1234 && age < 1234 + 1000);
  // a key down with the window's first responder in the page: noted
  vs.hasInput = NO;
  [w makeFirstResponder:vs.web];
  NSEvent *key = [NSEvent keyEventWithType:NSEventTypeKeyDown location:NSZeroPoint modifierFlags:0 timestamp:0
                              windowNumber:w.windowNumber context:nil characters:@"a" charactersIgnoringModifiers:@"a"
                                 isARepeat:NO keyCode:0];
  CHECK([w.firstResponder isKindOfClass:NSView.class] && [(NSView *)w.firstResponder isDescendantOf:vs.box]);
  mb_views_note_input(6, key);
  CHECK(vs.hasInput);
  // (a key down with the first responder elsewhere: none)
  vs.hasInput = NO;
  [w makeFirstResponder:nil];
  mb_views_note_input(6, key);
  CHECK(!vs.hasInput);
  mb_host_view_close(site);
  mb_host_view_close(plain);
  mb_views_forget(6);
  mb_views_use(0);
}

// Way 4 (@hostapi.pick_save_path) in a scripted run (INVAR_DOWNLOADS_DIR): the path there at once, its name made
// safe; nothing made, opened or written at it (a file there left as it was), no part file under invar-keeping; append
// and finish refused; end lets go. (iOS: 0, not built here.)
static NSUInteger keeping_count(void) {
  NSString *dir = [NSTemporaryDirectory() stringByAppendingPathComponent:@"invar-keeping"];
  return [NSFileManager.defaultManager contentsOfDirectoryAtPath:dir error:nil].count;
}

static void run_keep_save_path(void) {
  NSFileManager *fm = NSFileManager.defaultManager;
  NSString *dir = [NSTemporaryDirectory() stringByAppendingPathComponent:
                                              [NSString stringWithFormat:@"invar-save-path-%@", NSUUID.UUID.UUIDString]];
  CHECK([fm createDirectoryAtPath:dir withIntermediateDirectories:YES attributes:nil error:nil]);
  const char *was = getenv("INVAR_DOWNLOADS_DIR");
  NSString *before = was ? @(was) : nil;
  setenv("INVAR_DOWNLOADS_DIR", dir.UTF8String, 1);
  NSUInteger parts = keeping_count();
  int frames = request_frame_count;
  static uint16_t empty[] = {0};

  uint16_t *name = u16(@"../re:port.txt");
  int32_t kid = mb_host_keep_begin(name, empty, 4);
  free(name);
  CHECK(kid > 0);
  CHECK(mb_host_keep_state(kid) == 1);
  NSString *want = [dir stringByAppendingPathComponent:@"re_port.txt"];
  CHECK([keeps[@(kid)].where isEqualToString:want]);
  CHECK(keeps[@(kid)].out == nil && keeps[@(kid)].part == nil);
  CHECK(request_frame_count > frames);
  CHECK(![fm fileExistsAtPath:want]);
  CHECK(keeping_count() == parts);
  // (its bytes refused, finish nothing: still no file, still picked)
  static uint8_t bytes[16];
  CHECK(mb_host_keep_append(kid, bytes) == 0);
  mb_host_keep_finish(kid);
  CHECK(mb_host_keep_state(kid) == 1);
  CHECK(![fm fileExistsAtPath:want]);
  CHECK(keeping_count() == parts);
  mb_host_keep_end(kid);
  CHECK(keeps[@(kid)] == nil);
  CHECK(mb_host_keep_state(kid) == -1);

  // a file already at the name: picked as it is (the panel would have asked), never truncated or replaced
  NSString *taken = [dir stringByAppendingPathComponent:@"taken.txt"];
  CHECK([@"kept as it was" writeToFile:taken atomically:NO encoding:NSUTF8StringEncoding error:nil]);
  uint16_t *tname = u16(@"taken.txt");
  int32_t tid = mb_host_keep_begin(tname, empty, 4);
  free(tname);
  CHECK(tid > 0 && tid != kid);
  CHECK(mb_host_keep_state(tid) == 1);
  CHECK([keeps[@(tid)].where isEqualToString:taken]);
  CHECK([[NSString stringWithContentsOfFile:taken encoding:NSUTF8StringEncoding error:nil]
      isEqualToString:@"kept as it was"]);
  mb_host_keep_end(tid);
  NSArray *left = [fm contentsOfDirectoryAtPath:dir error:nil];
  CHECK(left.count == 1 && [left.firstObject isEqualToString:@"taken.txt"]);
  CHECK(keeping_count() == parts);

  if (before) setenv("INVAR_DOWNLOADS_DIR", before.UTF8String, 1);
  else unsetenv("INVAR_DOWNLOADS_DIR");
  [fm removeItemAtPath:dir error:nil];
}

// What `js` gives back in `v`'s page (its main frame), as a string ("" none), waited on: the test's own look into the
// page, past the host.
static NSString *page_eval(MBNative *v, NSString *js) {
  __block NSString *out = nil;
  __block BOOL done = NO;
  [v.web evaluateJavaScript:js
          completionHandler:^(id r, NSError *e) {
            (void)e;
            out = [r isKindOfClass:NSString.class] ? r : @"";
            done = YES;
          }];
  views_pump_until(^BOOL { return done; }, 10.0);
  return out ?: @"";
}

// What browser `v` said, each as JSON, once at least `n` came or `secs` went by.
static NSArray<NSDictionary *> *said_wait(MBNative *v, NSUInteger n, double secs) {
  views_pump_until(^BOOL { return v.said.count >= n; }, secs);
  NSMutableArray<NSDictionary *> *out = [NSMutableArray new];
  for (NSString *s in v.said) {
    id o = [NSJSONSerialization JSONObjectWithData:[s dataUsingEncoding:NSUTF8StringEncoding] options:0 error:nil];
    if ([o isKindOfClass:NSDictionary.class]) [out addObject:o];
  }
  return out;
}

// The first of `all` that said `prefix…`, or nil.
static NSDictionary *said_starting(NSArray<NSDictionary *> *all, NSString *prefix) {
  for (NSDictionary *d in all)
    if ([d[@"said"] isKindOfClass:NSString.class] && [d[@"said"] hasPrefix:prefix]) return d;
  return nil;
}

// A browser's opt-in bridge on a real WKWebView: none by default (no invarHost, no handler, no script of the app's);
// asked, its preload runs at document start before its page's scripts (in its frames too) after invarHost is made, its
// page's words told with the origin and main frame WebKit gives the frame that posted them (an iframe of another origin
// told apart), and the app's script run in its page to answer it.
static void run_browser_bridge(void) {
  int port = dl_server();
  CHECK(port > 0);
  if (!port) return;
  NSString *page = [NSString stringWithFormat:@"http://127.0.0.1:%d/bridge", port];
  // by default: nothing of the app's in its page
  int32_t d = mb_host_view_open(5, u16(page));
  CHECK(d > 0);
  MBNative *dv = views[@(d)];
  CHECK(dv && !dv.browserBridge && !dv.browserBridged && dv.web.configuration.userContentController.userScripts.count == 0);
  views_pump_until(^BOOL { return !dv.web.loading && dv.there; }, 15.0);
  CHECK([page_eval(dv, @"(typeof window.invarHost)+'|'+(typeof (window.webkit&&window.webkit.messageHandlers&&"
                       @"window.webkit.messageHandlers.invar))+'|'+window.__pageSaw") isEqualToString:@"undefined|undefined|undefined|undefined|undefined"]);
  mb_host_view_tell(d, 1, u16(@"document.title='ran'"));
  CHECK(dv.scripts.count == 0 && ![page_eval(dv, @"document.title") isEqualToString:@"ran"]);
  CHECK(dv.said.count == 0);
  mb_host_view_close(d);
  // asked: preload (any character in it) and bridge
  NSString *preload = @"window.__preloadRan=true;window.__hostAtPreload=typeof window.invarHost;"
                      @"window.__post=window.invarHost&&window.invarHost.post;delete window.invarHost;"
                      @"window.__answer=function(x){window.__post('answer:'+x)};\n\t// é—𝄞 \"q\" 'q' \\\n";
  NSData *pd = [preload dataUsingEncoding:NSUTF8StringEncoding];
  NSString *arg = [NSString stringWithFormat:@"%@\n{\"bridge\":true,\"preload_b64\":\"%@\"}", page,
                                             [pd base64EncodedStringWithOptions:0]];
  int32_t b = mb_host_view_open(5, u16(arg));
  CHECK(b > 0);
  MBNative *v = views[@(b)];
  CHECK(v && v.browserBridge && v.browserBridged && v.audioTok.length == 0);
  NSArray<WKUserScript *> *us = v.web.configuration.userContentController.userScripts;
  CHECK(us.count == 2 && [us[0].source containsString:@"w.invarHost="] && [us[1].source isEqualToString:preload]);
  CHECK(us.count == 2 && us[1].injectionTime == WKUserScriptInjectionTimeAtDocumentStart && !us[1].forMainFrameOnly);
  NSArray<NSDictionary *> *all = said_wait(v, 2, 20);
  NSDictionary *m = said_starting(all, @"main:"), *f = said_starting(all, @"frame:");
  NSString *own = [NSString stringWithFormat:@"http://127.0.0.1:%d", port];
  NSString *other = [NSString stringWithFormat:@"http://localhost:%d", port];
  // (the preload ran before the page's own script, invarHost there for it and gone by the page's)
  CHECK([m[@"said"] isEqualToString:@"main:boolean|undefined|object"]);
  CHECK([m[@"origin"] isEqualToString:own] && [m[@"main_frame"] isEqual:@YES] && m[@"input_age_ms"] != nil);
  CHECK([f[@"said"] isEqualToString:@"frame:boolean|undefined"]);
  CHECK([f[@"origin"] isEqualToString:other] && [f[@"main_frame"] isEqual:@NO]);
  if (!m || !f) fprintf(stderr, "bridge said: %s\n", all.description.UTF8String);
  // the app answers its page: its script run in the page there
  [v.said removeAllObjects];
  mb_host_view_tell(b, 1, u16(@"window.__answer('pong')"));
  all = said_wait(v, 1, 10);
  NSDictionary *a = said_starting(all, @"answer:");
  CHECK([a[@"said"] isEqualToString:@"answer:pong"] && [a[@"origin"] isEqualToString:own] && [a[@"main_frame"] isEqual:@YES]);
  mb_host_view_close(b);
  CHECK(v.closed && v.web == nil);
  // preload alone: scripts of the app's run, no handler and no invarHost
  arg = [NSString stringWithFormat:@"%@\n{\"preload_b64\":\"%@\"}", page,
                                   [[@"window.__preloadRan=1;" dataUsingEncoding:NSUTF8StringEncoding] base64EncodedStringWithOptions:0]];
  int32_t p = mb_host_view_open(5, u16(arg));
  MBNative *pv = views[@(p)];
  CHECK(p > 0 && pv && !pv.browserBridge && pv.browserBridged && pv.web.configuration.userContentController.userScripts.count == 1);
  views_pump_until(^BOOL { return !pv.web.loading && pv.there; }, 15.0);
  CHECK([page_eval(pv, @"(typeof window.__preloadRan)+'|'+(typeof window.invarHost)") isEqualToString:@"number|undefined"]);
  mb_host_view_tell(p, 1, u16(@"document.title='ran'"));
  for (CFAbsoluteTime end = CFAbsoluteTimeGetCurrent() + 2.0;
       ![page_eval(pv, @"document.title") isEqualToString:@"ran"] && CFAbsoluteTimeGetCurrent() < end;)
    CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.02, true);
  CHECK([page_eval(pv, @"document.title") isEqualToString:@"ran"]);
  mb_host_view_close(p);
  // settings no host reads: refused, none opened
  for (NSString *bad in @[ @"{\"bridge\":1}", @"{\"preload_b64\":\"YQ\"}", @"{\"preload_b64\":\"AA==\"}",
                           @"{\"preload_b64\":\"/w==\"}", @"{\"preload_b64\":\"YR==\"}", @"{\"preload_b64\":true}" ])
    CHECK(mb_host_view_open(5, u16([NSString stringWithFormat:@"%@\n%@", page, bad])) == 0);
  // the origin a frame is told with, as WebKit's security origin has it
  CHECK([frame_origin(nil) isEqualToString:@"null"]);
}
// ---- an unbridged site's network: nothing reaches the network, preconnects and DNS included ----

// A loopback listener that counts the TCP connections made to it (accepted on the main queue, closed at once).
typedef struct {
  int fd, port, conns;
  dispatch_source_t src;
} EgressProbe;

static BOOL egress_open(EgressProbe *p) {
  p->port = p->conns = 0;
  p->src = nil;
  p->fd = socket(AF_INET, SOCK_STREAM, 0);
  struct sockaddr_in a = {0};
  a.sin_family = AF_INET;
  a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  socklen_t al = sizeof a;
  if (p->fd < 0 || bind(p->fd, (struct sockaddr *)&a, sizeof a) || listen(p->fd, 64) ||
      getsockname(p->fd, (struct sockaddr *)&a, &al) || fcntl(p->fd, F_SETFL, O_NONBLOCK)) {
    if (p->fd >= 0) close(p->fd);
    p->fd = -1;
    return NO;
  }
  p->port = ntohs(a.sin_port);
  p->src = dispatch_source_create(DISPATCH_SOURCE_TYPE_READ, (uintptr_t)p->fd, 0, dispatch_get_main_queue());
  int fd = p->fd;
  int *conns = &p->conns;
  dispatch_source_set_event_handler(p->src, ^{
    for (int c; (c = accept(fd, NULL, NULL)) >= 0;) {
      (*conns)++;
      close(c);
    }
  });
  dispatch_source_set_cancel_handler(p->src, ^{
    close(fd);
  });
  dispatch_resume(p->src);
  return YES;
}

// Its connections, those still in its backlog counted too; the listener closed (by its source's cancel handler, as
// libdispatch asks: never while the source may still read it).
static int egress_close(EgressProbe *p) {
  if (p->fd < 0) return 0;
  for (int c; (c = accept(p->fd, NULL, NULL)) >= 0;) {
    p->conns++;
    close(c);
  }
  dispatch_source_cancel(p->src);
  p->src = nil;
  p->fd = -1;
  CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.01, false);
  return p->conns;
}

// Site `v`'s requests answered from `pages` (path → HTML; any other 404), its said events taken, until `until` says
// so or `secs` went by.
static void site_serve(MBNative *v, NSDictionary<NSString *, NSString *> *pages, double secs, BOOL (^until)(void)) {
  for (CFAbsoluteTime t = CFAbsoluteTimeGetCurrent(); CFAbsoluteTimeGetCurrent() - t < secs;) {
    CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.02, true);
    NSArray<NSString *> *said = [v.said copy];
    [v.said removeAllObjects];
    for (NSString *s in said) {
      NSDictionary *e = [NSJSONSerialization JSONObjectWithData:[s dataUsingEncoding:NSUTF8StringEncoding] options:0 error:nil];
      if (![e isKindOfClass:NSDictionary.class] || !e[@"req"]) continue;
      MBSiteReq *q = v.reqs[e[@"req"]];
      if (!q || q.gone) continue;
      [v.reqs removeObjectForKey:e[@"req"]];
      NSString *path = [e[@"path"] componentsSeparatedByString:@"?"].firstObject;
      NSString *body = pages[path];
      q.headed = YES;
      [q.task didReceiveResponse:[[NSHTTPURLResponse alloc] initWithURL:q.url statusCode:body ? 200 : 404
                                                             HTTPVersion:@"HTTP/1.1"
                                                            headerFields:@{@"Content-Type" : @"text/html; charset=utf-8"}]];
      [q.task didReceiveData:[(body ?: @"") dataUsingEncoding:NSUTF8StringEncoding]];
      [q.task didFinish];
    }
    if (until && until()) return;
  }
}

// Every navigation the views' own delegate method decided meanwhile: "<address> go" or "<address> stop".
static NSMutableArray<NSString *> *nav_decided;
static void (*nav_decide_was)(id, SEL, WKWebView *, WKNavigationAction *, void (^)(WKNavigationActionPolicy));
static void nav_decide_seen(id self, SEL cmd, WKWebView *web, WKNavigationAction *a, void (^decide)(WKNavigationActionPolicy)) {
  NSString *to = a.request.URL.absoluteString;
  nav_decide_was(self, cmd, web, a, ^(WKNavigationActionPolicy p) {
    [nav_decided addObject:[to stringByAppendingString:p == WKNavigationActionPolicyAllow ? @" go" : @" stop"]];
    decide(p);
  });
}

// Whether a navigation to the loopback's `what` was tried and stopped, and none let go.
static BOOL nav_stopped(int port, NSString *what) {
  NSString *to = [NSString stringWithFormat:@"http://127.0.0.1:%d/%@", port, what];
  return [nav_decided containsObject:[to stringByAppendingString:@" stop"]] &&
         ![nav_decided containsObject:[to stringByAppendingString:@" go"]];
}

// An unbridged site (an untrusted offline preview, no CSP of its own) on a real WKWebView: its page's preconnects
// (static, http and https, and one its script adds), its image, fetch and frame elsewhere (loopback too), a frame's
// own refresh and script's navigation elsewhere open no connection at all, each of those four seen tried and stopped; its own document, a frame of its own, its scripts and blob: all work. A bridged site's network as
// before: no proxy set on its store.
static void run_unbridged_site_offline(void) {
  EgressProbe pre, tls, dyn, sub;
  CHECK(egress_open(&pre) && egress_open(&tls) && egress_open(&dyn) && egress_open(&sub));
  NSString *shell = [NSString stringWithFormat:
      @"<!doctype html><html><head>"
      @"<link rel=preconnect href='http://127.0.0.1:%d/preconnect'>"
      @"<link rel=preconnect href='https://127.0.0.1:%d/preconnect-tls'>"
      @"</head><body><img src='http://127.0.0.1:%d/img'><iframe src='http://127.0.0.1:%d/frame'></iframe>"
      @"<iframe src='/document'></iframe><iframe src='/refreshes'></iframe><iframe src='/goes'></iframe><script>"
      @"window.addEventListener('message',function(e){window.__doc=String(e.data)});"
      @"var l=document.createElement('link');l.rel='preconnect';l.href='http://127.0.0.1:%d/dyn';"
      @"document.head.appendChild(l);"
      @"fetch('http://127.0.0.1:%d/fetch').then(function(){window.__fetch='open'},function(){window.__fetch='stopped'});"
      @"fetch(URL.createObjectURL(new Blob(['blob-ok']))).then(function(r){return r.text()})"
      @".then(function(t){window.__blob=t});window.__js='ran';"
      @"</script></body></html>",
      pre.port, tls.port, sub.port, sub.port, dyn.port, sub.port];
  NSDictionary *pages = @{
    @"/" : shell,
    @"/document" : @"<!doctype html><script>parent.postMessage('doc-ok','*')</script>",
    @"/refreshes" : [NSString stringWithFormat:@"<!doctype html><meta http-equiv=refresh content='0;url=http://127.0.0.1:%d/refresh'>", sub.port],
    @"/goes" : [NSString stringWithFormat:@"<!doctype html><script>location.href='http://127.0.0.1:%d/script'</script>", sub.port],
  };
  Method decides = class_getInstanceMethod(MBNative.class, @selector(webView:decidePolicyForNavigationAction:decisionHandler:));
  nav_decided = [NSMutableArray array];
  nav_decide_was = (void *)method_setImplementation(decides, (IMP)nav_decide_seen);
  int32_t un = mb_host_view_open(3, u16(@"/\n{\"bridged\":false}"));
  int32_t br = mb_host_view_open(3, u16(@"/"));
  MBNative *vu = views[@(un)], *vb = views[@(br)];
  CHECK(un > 0 && br > 0 && vu.unbridged && !vb.unbridged);
  if (@available(macOS 14.0, iOS 17.0, *)) {
    CHECK(vu.web.configuration.websiteDataStore.proxyConfigurations.count == 1);
    CHECK(vb.web.configuration.websiteDataStore.proxyConfigurations.count == 0);
  }
  mb_host_view_close(br);
  __block NSString *state = @"";
  site_serve(vu, pages, 15, ^BOOL {
    state = page_eval(vu, @"[window.__js,window.__blob,window.__doc,window.__fetch].join('|')");
    return [state isEqualToString:@"ran|blob-ok|doc-ok|stopped"] && nav_stopped(sub.port, @"frame") &&
           nav_stopped(sub.port, @"refresh") && nav_stopped(sub.port, @"script");
  });
  CHECK([state isEqualToString:@"ran|blob-ok|doc-ok|stopped"]);
  for (NSString *what in @[ @"frame", @"refresh", @"script" ])
    if (!nav_stopped(sub.port, what)) {
      fprintf(stderr, "unbridged site: %s not seen tried and stopped (%s)\n", what.UTF8String, [nav_decided componentsJoinedByString:@", "].UTF8String);
      CHECK(NO);
    }
  // (what WebKit would still open meanwhile: given its while)
  site_serve(vu, pages, 0.8, nil);
  mb_host_view_close(un);
  method_setImplementation(decides, (IMP)nav_decide_was);
  int n_pre = egress_close(&pre), n_tls = egress_close(&tls), n_dyn = egress_close(&dyn), n_sub = egress_close(&sub);
  CHECK(n_pre == 0 && n_tls == 0 && n_dyn == 0 && n_sub == 0);
  if (n_pre + n_tls + n_dyn + n_sub || getenv("INVAR_EGRESS_VERBOSE"))
    fprintf(stderr, "unbridged site egress_conns=%d (preconnect=%d preconnect_tls=%d dynamic=%d subresources=%d) page=%s\n",
            n_pre + n_tls + n_dyn + n_sub, n_pre, n_tls, n_dyn, n_sub, state.UTF8String);
}

// ---- a camera's preview (kind 6, apple_camera.h) ----

// what a camera's frames come from
@interface MBFakeConnection : NSObject
@property(nonatomic, getter=isEnabled) BOOL enabled;
@property(nonatomic, getter=isVideoOrientationSupported) BOOL supportsVideoOrientation;
@property(nonatomic) NSInteger videoOrientation;  // 1 upright, 3 on its side (AVCaptureVideoOrientation)
@end
@implementation MBFakeConnection
@end
// a preview layer's: only its connection
@interface MBFakeLayer : NSObject
@property(nonatomic, strong) id connection, session;
@end
@implementation MBFakeLayer
@end

// the camera asked for, its permission and its session left out: how often, and the last ask's generation
static int cam_permits, cam_gen;
static void cam_permit(id self, SEL cmd, int gen) {
  (void)self, (void)cmd;
  cam_permits++;
  cam_gen = gen;
}

static void cam_turn_loop(void) {
  // FIFO barrier: drain every block already queued on the main queue without coalesced idle sleeps.
  __block BOOL drained = NO;
  dispatch_async(dispatch_get_main_queue(), ^{ drained = YES; });
  double end = CFAbsoluteTimeGetCurrent() + 1.0;
  while (!drained && CFAbsoluteTimeGetCurrent() < end) {
    CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.005, true);
  }
}

static void cam_wait_still_done(MBNative *v) {
  double end = CFAbsoluteTimeGetCurrent() + 4.0;
  while (v.stillState == 1 && CFAbsoluteTimeGetCurrent() < end) {
    CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.005, true);
  }
}

static void cam_rest(double secs) {
  double end = CFAbsoluteTimeGetCurrent() + secs;
  while (CFAbsoluteTimeGetCurrent() < end) {
    CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.02, true);
  }
}

static MBFakeConnection *cam_conn(void) {
  MBFakeConnection *conn = [MBFakeConnection new];
  conn.enabled = conn.supportsVideoOrientation = YES;
  conn.videoOrientation = 1;
  return conn;
}

// The camera got: its frames count from now on.
static MBFakeConnection *cam_got(MBCamera *c, BOOL mirrored) {
  MBFakeConnection *conn = cam_conn();
  int turn = [c orient:(AVCaptureConnection *)conn];
  CHECK([c take:(AVCaptureConnection *)conn mirrored:mirrored turn:turn gen:cam_gen]);
  return conn;
}

// A frame of w x h from `conn` put on the camera's own queue: brightness x + 10 y, its rows padded.
static void cam_send(MBCamera *c, MBFakeConnection *conn, size_t w, size_t h) {
  CVPixelBufferRef pb = NULL;
  NSDictionary *opts = @{(__bridge NSString *)kCVPixelBufferBytesPerRowAlignmentKey : @64};
  CHECK(CVPixelBufferCreate(NULL, w, h, kCVPixelFormatType_420YpCbCr8BiPlanarFullRange, (__bridge CFDictionaryRef)opts,
                            &pb) == kCVReturnSuccess);
  CVPixelBufferLockBaseAddress(pb, 0);
  uint8_t *y = CVPixelBufferGetBaseAddressOfPlane(pb, 0), *uv = CVPixelBufferGetBaseAddressOfPlane(pb, 1);
  size_t ys = CVPixelBufferGetBytesPerRowOfPlane(pb, 0), uvs = CVPixelBufferGetBytesPerRowOfPlane(pb, 1);
  CHECK(ys > w);
  memset(y, 0xEE, ys * h);
  for (size_t j = 0; j < h; j++)
    for (size_t i = 0; i < w; i++) y[j * ys + i] = (uint8_t)(i + 10 * j);
  memset(uv, 128, uvs * CVPixelBufferGetHeightOfPlane(pb, 1));
  CVPixelBufferUnlockBaseAddress(pb, 0);
  CMVideoFormatDescriptionRef fmt = NULL;
  CMVideoFormatDescriptionCreateForImageBuffer(NULL, pb, &fmt);
  CMSampleTimingInfo at = {kCMTimeInvalid, kCMTimeZero, kCMTimeInvalid};
  CMSampleBufferRef sb = NULL;
  CHECK(CMSampleBufferCreateReadyWithImageBuffer(NULL, pb, fmt, &at, &sb) == noErr);
  dispatch_async(c.fq, ^{
    [c captureOutput:c.output didOutputSampleBuffer:sb fromConnection:(AVCaptureConnection *)conn];
    CFRelease(sb);
  });
  CFRelease(fmt);
  CVPixelBufferRelease(pb);
}

// ... and heard by the main thread.
static void cam_frame(MBCamera *c, MBFakeConnection *conn, size_t w, size_t h) {
  cam_send(c, conn, w, h);
  dispatch_sync(c.fq, ^{});
  cam_turn_loop();
}

static void cam_note(MBCamera *c, NSNotificationName name) {
  [NSNotificationCenter.defaultCenter postNotificationName:name object:c.session];
  cam_turn_loop();
}

// Its frame of brightness taken: its size, 0 none.
static int cam_take(int32_t id, const uint8_t **data) {
  int32_t dims[2] = {7, 7};
  const uint8_t *d = (const uint8_t *)mb_host_view_luma(id, dims);
  if (data) *data = d;
  CHECK((dims[0] == 0) == (dims[1] == 0));
  return dims[0] * 10000 + dims[1];
}

static void run_camera_luma(void) {
  size_t w, h;
  const struct { size_t sw, sh; int32_t max; size_t w, h; } sizes[] = {
      {1920, 1080, 640, 640, 360}, {1080, 1920, 640, 360, 640}, {640, 480, 1000, 640, 480}, {640, 480, 0, 640, 480},
      {640, 480, -5, 640, 480},    {4000, 2, 100, 100, 1},      {640, 480, 1, 1, 1},        {640, 480, INT32_MAX, 640, 480}};
  for (size_t i = 0; i < sizeof sizes / sizeof *sizes; i++) {
    mb_luma_size(sizes[i].sw, sizes[i].sh, sizes[i].max, &w, &h);
    CHECK(w == sizes[i].w && h == sizes[i].h);
  }
  // each the mean of what it stands for, the bytes past a row's end never read
  const uint8_t src[] = {0, 10, 20, 30, 250, 250, 20, 30, 40, 50, 250, 250};
  uint8_t out[9];
  memset(out, 9, sizeof out);
  CHECK(mb_luma_copy(src, 6, 4, 2, out, 2, 1) && out[0] == 15 && out[1] == 35 && out[2] == 9);
  CHECK(mb_luma_copy(src, 6, 4, 2, out, 4, 2) && out[3] == 30 && out[4] == 20 && out[7] == 50 && out[8] == 9);
  // (never larger, never past its rows)
  CHECK(!mb_luma_copy(src, 6, 4, 2, out, 5, 1) && !mb_luma_copy(src, 3, 4, 2, out, 4, 2) && !mb_luma_copy(NULL, 6, 4, 2, out, 2, 1));
}

static void run_camera(void) {
  Method permit = class_getInstanceMethod(MBCamera.class, @selector(permit:));
  IMP was = method_setImplementation(permit, (IMP)cam_permit);
  double info[10];
  const uint8_t *d = NULL;
  CHECK([MB_MEDIA_VIDEO isEqualToString:AVMediaTypeVideo]);  // (apple.h)
  CHECK(mb_host_view_open(6, u16(@"sideways")) == 0 && mb_host_view_open(6, u16(@"")) == 0);

  int32_t id = mb_host_view_open(6, u16(@"front"));
  MBNative *v = views[@(id)];
  MBCamera *c = v.camera;
  CHECK(id > 0 && c && mb_host_view_info(id, info) == 0 && info[3] == 0 && info[6] == 0 && info[7] == 0);
  // asked for before the camera is even asked for: its first frame
  mb_host_view_control(id, 31, 3);
  cam_turn_loop();
  CHECK(cam_permits == 1);
  MBFakeConnection *conn = cam_got(c, YES);
  CHECK(v.content && c.preview.hidden && cam_take(id, NULL) == 0);
  cam_frame(c, conn, 6, 4);
  CHECK(mb_host_view_info(id, info) == 1 && info[3] == 6 && info[4] == 4 && info[6] == 1 && !c.preview.hidden);
  // (6 x 4 at most 3: 3 x 2, each of 2 x 2; the front camera's, from its left all the same)
  CHECK(cam_take(id, &d) == 30002 && d[0] == 6 && d[1] == 8 && d[2] == 10 && d[3] == 26);
  CHECK(cam_take(id, NULL) == 0);

  // none asked for: nothing copied, the app not woken, and its frames turned off once none was for a while
  int wakes = request_frame_count, copies = luma_copies;
  cam_frame(c, conn, 6, 4);
  CHECK(luma_copies == copies && !c.luma && request_frame_count == wakes && conn.enabled);
  [c setValue:@0 forKey:@"askedAt"];
  cam_frame(c, conn, 6, 4);
  dispatch_sync(c.cq, ^{});
  CHECK(!conn.enabled && request_frame_count == wakes);
  mb_host_view_control(id, 31, 0);
  dispatch_sync(c.cq, ^{});
  CHECK(conn.enabled);
  cam_frame(c, conn, 6, 4);
  CHECK(request_frame_count > wakes && luma_copies == copies + 1);
  CHECK(cam_take(id, &d) == 60004 && d[0] == 0 && d[5] == 5 && d[6] == 10 && d[23] == 35);
  // (one ask, one frame; asked again, the one ready goes)
  cam_frame(c, conn, 6, 4);
  CHECK(cam_take(id, NULL) == 0);
  mb_host_view_control(id, 31, 0);
  cam_frame(c, conn, 6, 4);
  mb_host_view_control(id, 31, 2);
  CHECK(cam_take(id, NULL) == 0);
  cam_frame(c, conn, 6, 4);
  CHECK(cam_take(id, NULL) == 20001);
  const struct { double asked; int most; } mosts[] = {
      {INFINITY, INT32_MAX}, {1e18, INT32_MAX}, {640.9, 640}, {0.5, 1}, {0, 0}, {-3, 0}, {NAN, 0}};
  for (size_t i = 0; i < sizeof mosts / sizeof *mosts; i++) {
    mb_host_view_control(id, 31, mosts[i].asked);
    CHECK([[c valueForKey:@"lumaMax"] intValue] == mosts[i].most);
  }

  // interrupted and back before the app's next frame: said to be lost, what was asked for or ready dropped
  for (int ready = 0; ready < 2; ready++) {
    mb_host_view_control(id, 31, 0);
    if (ready) cam_frame(c, conn, 6, 4);
    CHECK((c.luma != nil) == ready);
    int lost = stood_lost, permits = cam_permits;
    cam_note(c, AVCaptureSessionWasInterruptedNotification);
    CHECK(stood_lost == lost + 1 && mb_host_view_info(id, info) == -6 && info[3] == 0 && info[6] == 0 && c.preview.hidden);
    CHECK(cam_take(id, NULL) == 0);
    // (none asked of a camera that is lost; a frame it still had counts for nothing)
    mb_host_view_control(id, 31, 0);
    cam_frame(c, conn, 6, 4);
    CHECK(!c.luma && mb_host_view_info(id, info) == -6);
    cam_note(c, AVCaptureSessionInterruptionEndedNotification);
    CHECK(cam_permits == permits + 1 && mb_host_view_info(id, info) == 0 && stood_lost == lost + 1);
    conn = cam_got(c, YES);
    cam_frame(c, conn, 6, 4);
    CHECK(mb_host_view_info(id, info) == 1 && cam_take(id, NULL) == 0);
  }
  // failed under it
  mb_host_view_control(id, 31, 0);
  int lost = stood_lost;
  cam_note(c, AVCaptureSessionRuntimeErrorNotification);
  CHECK(stood_lost == lost + 1 && mb_host_view_info(id, info) == -6 && cam_take(id, NULL) == 0);
  // an interruption's end while it is asked for already: what was asked of it meanwhile goes, and the app is told
  cam_note(c, AVCaptureSessionInterruptionEndedNotification);
  mb_host_view_control(id, 31, 0);
  lost = stood_lost;
  cam_note(c, AVCaptureSessionInterruptionEndedNotification);
  CHECK(stood_lost == lost + 1 && mb_host_view_info(id, info) == 0);
  conn = cam_got(c, YES);
  cam_frame(c, conn, 6, 4);
  CHECK(mb_host_view_info(id, info) == 1 && cam_take(id, NULL) == 0);

  // a frame grabbed as it shows: the front camera's mirrored
  mb_host_view_control(id, 21, 0);
  CHECK(v.stillState == 1);
  cam_frame(c, conn, 200, 2);
  cam_wait_still_done(v);
  CHECK(v.stillState == 2 && v.still.length > 0);
  NSBitmapImageRep *rep = v.still ? [NSBitmapImageRep imageRepWithData:v.still] : nil;
  CHECK(rep.pixelsWide == 200 && [rep colorAtX:2 y:0].redComponent > [rep colorAtX:197 y:0].redComponent + 0.3);

  // turned: the one it showed counts no more, neither its frame ready nor one of its that comes late
  mb_host_view_control(id, 31, 0);
  cam_frame(c, conn, 6, 4);
  int permits = cam_permits;
  mb_host_view_control(id, 30, 1);
  CHECK(cam_permits == permits && c.luma);  // (the front one already: nothing)
  mb_host_view_control(id, 30, 0);
  CHECK(cam_permits == permits + 1 && !c.front && cam_take(id, NULL) == 0 && mb_host_view_info(id, info) == 0);
  mb_host_view_control(id, 31, 0);
  MBFakeConnection *back = cam_got(c, NO);
  cam_frame(c, conn, 6, 4);
  CHECK(!c.luma && mb_host_view_info(id, info) == 0);
  cam_frame(c, back, 4, 6);
  CHECK(mb_host_view_info(id, info) == 1 && info[3] == 4 && info[4] == 6 && cam_take(id, NULL) == 40006);

  // closed: nothing of it left, no frame of it counts
  mb_host_view_control(id, 31, 0);
  mb_host_view_close(id);
  cam_frame(c, back, 6, 4);
  CHECK(!c.luma && cam_take(id, NULL) == 0 && c.closed);
  lost = stood_lost;
  cam_note(c, AVCaptureSessionWasInterruptedNotification);
  CHECK(stood_lost == lost);

  // turned before it was asked for: asked for once, of the other camera
  permits = cam_permits;
  id = mb_host_view_open(6, u16(@"back"));
  mb_host_view_control(id, 30, 1);
  cam_turn_loop();
  CHECK(cam_permits == permits + 1 && views[@(id)].camera.front);
  mb_host_view_close(id);
  method_setImplementation(permit, was);
}

// The camera's preview, its size, a frame of brightness and one grabbed all lie the same way: 6 x 4 where on its side.
static void cam_agrees(MBNative *v, MBFakeConnection *conn, BOOL side) {
  MBCamera *c = v.camera;
  double info[10];
  CHECK(conn.videoOrientation == (side ? 3 : 1));
  CHECK(((MBFakeConnection *)((MBFakeLayer *)(id)c.layer).connection).videoOrientation == conn.videoOrientation);
  CHECK(mb_host_view_info(v.vid, info) == 1 && info[3] == (side ? 6 : 4) && info[4] == (side ? 4 : 6));
  CHECK(cam_take(v.vid, NULL) == (side ? 60004 : 40006));
  cam_wait_still_done(v);
  NSBitmapImageRep *rep = v.still ? [NSBitmapImageRep imageRepWithData:v.still] : nil;
  CHECK(v.stillState == 2 && rep.pixelsWide == (side ? 6 : 4) && rep.pixelsHigh == (side ? 4 : 6));
}

// The window turned, the camera turned and its session lost while one is being opened.
static void run_camera_races(void) {
  Method permit = class_getInstanceMethod(MBCamera.class, @selector(permit:));
  IMP was = method_setImplementation(permit, (IMP)cam_permit);
  double info[10];
  int32_t vid = mb_host_view_open(6, u16(@"back"));
  MBNative *v = views[@(vid)];
  MBCamera *c = v.camera;
  MBFakeLayer *layer = [MBFakeLayer new];
  layer.connection = cam_conn();
  c.layer = (AVCaptureVideoPreviewLayer *)(id)layer;
  cam_turn_loop();

  // the window turned after the connection was set and before its frames count: set again as they do
  mb_host_view_control(vid, 31, 0);
  MBFakeConnection *conn = cam_conn();
  int turn = [c orient:(AVCaptureConnection *)conn];
  [c turnTo:3];
  CHECK(conn.videoOrientation == 1);
  CHECK([c take:(AVCaptureConnection *)conn mirrored:NO turn:turn gen:cam_gen]);
  CHECK(conn.videoOrientation == 3);
  cam_frame(c, conn, 6, 4);
  mb_host_view_control(vid, 21, 0);
  cam_frame(c, conn, 6, 4);
  cam_agrees(v, conn, YES);

  // turned with the first frame on its way: that one shows nothing, answers nothing. First as it is not heard yet, then
  // as it comes before the connection is set
  mb_host_view_control(vid, 30, 1);
  mb_host_view_control(vid, 31, 0);
  conn = cam_got(c, NO);
  cam_send(c, conn, 6, 4);
  dispatch_sync(c.fq, ^{});
  dispatch_suspend(c.cq);
  [c turnTo:1];
  cam_turn_loop();
  CHECK(mb_host_view_info(vid, info) == 0 && info[3] == 0 && !c.luma);
  cam_frame(c, conn, 6, 4);
  CHECK(conn.videoOrientation == 3 && mb_host_view_info(vid, info) == 0 && !c.luma);
  dispatch_resume(c.cq);
  dispatch_sync(c.cq, ^{});
  cam_frame(c, conn, 4, 6);
  mb_host_view_control(vid, 21, 0);
  cam_frame(c, conn, 4, 6);
  cam_agrees(v, conn, NO);

  // turned while it shows, a frame asked for and one grabbed, both answered by one of before that was not heard yet
  mb_host_view_control(vid, 31, 0);
  mb_host_view_control(vid, 21, 0);
  cam_send(c, conn, 4, 6);
  dispatch_sync(c.fq, ^{});
  [c turnTo:3];
  dispatch_sync(c.cq, ^{});
  cam_rest(0.4);
  CHECK(!c.luma && v.stillState == 1 && mb_host_view_info(vid, info) == 1 && info[3] == 6 && info[4] == 4);
  cam_frame(c, conn, 6, 4);
  cam_agrees(v, conn, YES);
  // frames of before that come even after the connection was set: none answers what was asked since
  [c turnTo:1];
  dispatch_sync(c.cq, ^{});
  mb_host_view_control(vid, 31, 0);
  mb_host_view_control(vid, 21, 0);
  cam_frame(c, conn, 6, 4);
  cam_frame(c, conn, 6, 4);
  cam_rest(0.4);
  CHECK(!c.luma && v.stillState == 1 && mb_host_view_info(vid, info) == 1 && info[3] == 4 && info[4] == 6);
  cam_frame(c, conn, 4, 6);
  cam_agrees(v, conn, NO);
  // (turned and back before any frame: as large as before is as it is to be, one made in between is not)
  [c turnTo:3];
  dispatch_sync(c.cq, ^{});
  [c turnTo:1];
  dispatch_sync(c.cq, ^{});
  mb_host_view_control(vid, 31, 0);
  mb_host_view_control(vid, 21, 0);
  cam_frame(c, conn, 6, 4);
  cam_rest(0.4);
  CHECK(!c.luma && v.stillState == 1 && mb_host_view_info(vid, info) == 1 && info[3] == 4 && info[4] == 6);
  cam_frame(c, conn, 4, 6);
  cam_agrees(v, conn, NO);
  // (one counted: none is late any more, whatever its size)
  mb_host_view_control(vid, 31, 0);
  cam_frame(c, conn, 6, 4);
  CHECK(cam_take(vid, NULL) == 60004);
  cam_frame(c, conn, 4, 6);
  CHECK(mb_host_view_info(vid, info) == 1 && info[3] == 4 && info[4] == 6);
  // (frames that do not turn with the window: waited for about a second, then taken as they are)
  [c turnTo:3];
  dispatch_sync(c.cq, ^{});
  mb_host_view_control(vid, 31, 0);
  for (int i = 0; i < kCameraLate; i++) cam_send(c, conn, 4, 6);
  dispatch_sync(c.fq, ^{});
  cam_turn_loop();
  CHECK(!c.luma);
  cam_frame(c, conn, 4, 6);
  CHECK(cam_take(vid, NULL) == 40006 && mb_host_view_info(vid, info) == 1 && info[3] == 4 && info[4] == 6);
  cam_frame(c, conn, 6, 4);
  CHECK(mb_host_view_info(vid, info) == 1 && info[3] == 6 && info[4] == 4);
  // (its frames off: on again, so that the size is one of a frame)
  [c setValue:@0 forKey:@"askedAt"];
  cam_frame(c, conn, 6, 4);
  dispatch_sync(c.cq, ^{});
  CHECK(!conn.enabled);
  [c turnTo:1];
  dispatch_sync(c.cq, ^{});
  CHECK(conn.enabled && conn.videoOrientation == 1);
  cam_frame(c, conn, 4, 6);

  // turned upside down with the first frame on its way: the next, as large as it, shows all the same
  mb_host_view_control(vid, 30, 0);
  conn = cam_got(c, NO);
  cam_send(c, conn, 4, 6);
  dispatch_sync(c.fq, ^{});
  dispatch_suspend(c.cq);
  [c turnTo:2];
  cam_turn_loop();
  CHECK(mb_host_view_info(vid, info) == 0);
  // (nor one that comes before its connection is set, which no size tells)
  cam_frame(c, conn, 4, 6);
  CHECK(conn.videoOrientation == 1 && mb_host_view_info(vid, info) == 0);
  dispatch_resume(c.cq);
  dispatch_sync(c.cq, ^{});
  cam_frame(c, conn, 4, 6);
  CHECK(conn.videoOrientation == 2 && mb_host_view_info(vid, info) == 1 && info[3] == 4 && info[4] == 6);
  mb_host_view_control(vid, 30, 1);

  // turned to the other camera and back, the first one's connection used again: a frame of it from before is not heard
  dispatch_suspend(c.fq);
  cam_send(c, conn, 4, 6);
  mb_host_view_control(vid, 30, 0);
  mb_host_view_control(vid, 30, 1);
  mb_host_view_control(vid, 31, 0);
  turn = [c orient:(AVCaptureConnection *)conn];
  dispatch_semaphore_t took = dispatch_semaphore_create(0);
  int gen = cam_gen;
  dispatch_async(c.cq, ^{
    [c take:(AVCaptureConnection *)conn mirrored:YES turn:turn gen:gen];
    dispatch_semaphore_signal(took);
  });
  dispatch_semaphore_wait(took, dispatch_time(DISPATCH_TIME_NOW, 100 * NSEC_PER_MSEC));
  dispatch_resume(c.fq);
  dispatch_sync(c.cq, ^{});
  dispatch_sync(c.fq, ^{});
  cam_turn_loop();
  CHECK(mb_host_view_info(vid, info) == 0 && !c.luma);
  cam_frame(c, conn, 4, 6);
  CHECK(mb_host_view_info(vid, info) == 1 && cam_take(vid, NULL) == 40006);

  // an interruption's end heard after the camera was turned: the new one opens once, what was asked of it kept
  int said0 = stood_lost, permits0 = cam_permits;
  [NSNotificationCenter.defaultCenter postNotificationName:AVCaptureSessionInterruptionEndedNotification object:c.session];
  mb_host_view_control(vid, 30, 0);
  mb_host_view_control(vid, 31, 0);
  cam_turn_loop();
  CHECK(stood_lost == said0 && cam_permits == permits0 + 1 && mb_host_view_info(vid, info) == 0);
  // (and what the one before gave says nothing of its frames, as large as those though the window turned)
  [c turnTo:3];
  cam_frame(c, cam_got(c, NO), 4, 6);
  CHECK(mb_host_view_info(vid, info) == 1 && cam_take(vid, NULL) == 40006);
  [c turnTo:1];
  mb_host_view_control(vid, 30, 1);

  // its session failed or interrupted, and the camera turned before the main thread heard: the new one opens all the same
  NSNotificationName lost[] = {AVCaptureSessionRuntimeErrorNotification, AVCaptureSessionWasInterruptedNotification};
  for (int i = 0; i < 2; i++) {
    int said = stood_lost, permits = cam_permits;
    [NSNotificationCenter.defaultCenter postNotificationName:lost[i] object:c.session];
    mb_host_view_control(vid, 30, i);
    mb_host_view_control(vid, 31, 0);
    cam_turn_loop();
    CHECK(stood_lost == said && cam_permits == permits + 1 && mb_host_view_info(vid, info) == 0);
    conn = cam_got(c, NO);
    cam_frame(c, conn, 4, 6);
    CHECK(mb_host_view_info(vid, info) == 1 && cam_take(vid, NULL) == 40006);
    // (its own is heard, and it is back once an interruption ends)
    cam_note(c, lost[i]);
    CHECK(stood_lost == said + 1 && mb_host_view_info(vid, info) == -6);
    cam_note(c, AVCaptureSessionInterruptionEndedNotification);
    CHECK(cam_permits == permits + 2 && mb_host_view_info(vid, info) == 0);
    cam_frame(c, cam_got(c, NO), 4, 6);
    CHECK(mb_host_view_info(vid, info) == 1);
  }
  mb_host_view_close(vid);
  dispatch_sync(c.cq, ^{});
  cam_turn_loop();
  method_setImplementation(permit, was);
}

static NSDictionary *json_of(moonbit_string_t ms) {
  NSString *s = mb_ns_from_string(ms);
  return s ? [NSJSONSerialization JSONObjectWithData:[s dataUsingEncoding:NSUTF8StringEncoding] options:0 error:nil] : nil;
}

// A port of this machine nothing listens on (one just let go of): a connection to it is refused at once. (One taken and
// not listened on would do no such thing: macOS leaves the connection waiting.)
static int refusing_port(void) {
  int fd = socket(AF_INET, SOCK_STREAM, 0);
  struct sockaddr_in a = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
  socklen_t al = sizeof a;
  if (fd < 0 || bind(fd, (struct sockaddr *)&a, sizeof a) || getsockname(fd, (struct sockaddr *)&a, &al)) return 0;
  close(fd);
  return ntohs(a.sin_port);
}

static NSString *address_of(int32_t vid) { return json_of(mb_host_view_site_state(vid))[@"path"]; }

// Browser `vid` told at `want` within `secs`, its state read all along as frames read it.
static BOOL address_until(int32_t vid, NSString *want, double secs) {
  for (CFAbsoluteTime t = CFAbsoluteTimeGetCurrent(); CFAbsoluteTimeGetCurrent() - t < secs;) {
    if ([address_of(vid) isEqualToString:want]) return YES;
    CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.02, true);
  }
  fprintf(stderr, "  wanted %s, told %s\n", want.UTF8String, json_of(mb_host_view_site_state(vid)).description.UTF8String);
  return NO;
}

// `secs` gone by with browser `vid` told at `want` at every frame of them.
static BOOL address_stays(int32_t vid, NSString *want, double secs) {
  for (CFAbsoluteTime t = CFAbsoluteTimeGetCurrent(); CFAbsoluteTimeGetCurrent() - t < secs;) {
    if (![address_of(vid) isEqualToString:want]) {
      fprintf(stderr, "  wanted %s kept, told %s\n", want.UTF8String,
              json_of(mb_host_view_site_state(vid)).description.UTF8String);
      return NO;
    }
    CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.02, true);
  }
  return YES;
}

// The address told is that of the document on screen, whatever its load or another navigation is at: with WebKit's own
// committed address (macOS), and by the public rule every other system follows (`public_only`).
static void run_browser_address(BOOL public_only) {
  address_public_only = public_only;
  int port = dl_server();
  NSString *(^at)(NSString *) = ^(NSString *p) { return [NSString stringWithFormat:@"http://127.0.0.1:%d%@", port, p]; };
  int32_t vid = mb_host_view_open(
      5, u16([at(@"/one") stringByAppendingString:@"\n{\"partition\":\"\",\"leave_zones\":[\"zone.example\"]}"]));
  MBNative *v = views[@(vid)];
  CHECK(v != nil);
  void (^js)(NSString *) = ^(NSString *code) { [v.web evaluateJavaScript:code completionHandler:nil]; };
  void (^load)(NSString *) = ^(NSString *u) { mb_host_view_site_load(vid, u16(u)); };
  CHECK([address_of(vid) isEqualToString:@""]);
  CHECK(address_until(vid, at(@"/one"), 10));
  js(@"history.pushState({},'','/pushed')");
  CHECK(address_until(vid, at(@"/pushed"), 5));

  // Committed and drawn, still loading: its address at once, not the page's before; its own changes too, then as its
  // load is stopped.
  load(at(@"/slow-app"));
  CHECK([address_of(vid) isEqualToString:at(@"/pushed")]);
  CHECK(address_until(vid, at(@"/app"), 5) && v.web.isLoading);
  mb_host_view_control(vid, 12, 0);
  CHECK(address_stays(vid, at(@"/app"), 0.2));
  {
    double stop_end = CFAbsoluteTimeGetCurrent() + 5.0;
    while (v.web.isLoading && [address_of(vid) isEqualToString:at(@"/app")] && CFAbsoluteTimeGetCurrent() < stop_end)
      CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.02, true);
    CHECK(!v.web.isLoading && [address_of(vid) isEqualToString:at(@"/app")]);
  }

  // A load refused by policy (one of its zones, which WebKit tells the delegate nothing more of): the page stays, and
  // its next changes are seen, whether it had loaded whole or loads still.
  load(@"https://zone.example/x");
  CHECK(address_stays(vid, at(@"/app"), 0.3));
  js(@"location.hash='h'");
  CHECK(address_until(vid, at(@"/app#h"), 5));
  load(at(@"/slow"));
  CHECK(address_until(vid, at(@"/slow"), 5) && v.web.isLoading);
  load(@"https://zone.example/y");
  CHECK(address_stays(vid, at(@"/slow"), 0.3) && v.web.isLoading);
  js(@"history.replaceState({},'','/slow-2')");
  CHECK(address_until(vid, at(@"/slow-2"), 5) && v.web.isLoading);

  // Away from a page still loading by its own script, to one that never answers: never told before it commits; what the
  // page calls itself meanwhile known once that is stopped (at once with WebKit's own word).
  js(@"location.href='/held-page'");
  CHECK(address_stays(vid, at(@"/slow-2"), 0.4));
  js(@"history.pushState({},'','/slow-3')");
  if (!public_only) CHECK(address_until(vid, at(@"/slow-3"), 5));
  for (CFAbsoluteTime end = CFAbsoluteTimeGetCurrent() + 0.2; CFAbsoluteTimeGetCurrent() < end;)
    CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.02, false);
  mb_host_view_control(vid, 12, 0);
  CHECK(address_until(vid, at(@"/slow-3"), 5));

  // A redirect: only where it ends. A load that fails: nothing. The history walked: as it commits.
  load(at(@"/redir"));
  for (CFAbsoluteTime end = CFAbsoluteTimeGetCurrent() + 5.0;
       ![address_of(vid) isEqualToString:at(@"/two")] && CFAbsoluteTimeGetCurrent() < end;) {
    CHECK([address_of(vid) isEqualToString:at(@"/slow-3")]);
    CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.01, true);
  }
  CHECK([address_of(vid) isEqualToString:at(@"/two")]);
  // (a refused connection, not a port WebKit itself lets nobody load, as 1: macOS 15 shows about:blank in its place, a
  // document of its own and no error)
  NSString *down = [NSString stringWithFormat:@"http://127.0.0.1:%d/fail", refusing_port()];
  NSString *(^failed_at)(void) = ^{ return (NSString *)json_of(mb_host_view_site_state(vid))[@"error_url"]; };
  CHECK([failed_at() isEqualToString:@""]);
  load(down);
  for (CFAbsoluteTime end = CFAbsoluteTimeGetCurrent() + 5.0;
       v.pageErrorKind != 1 && CFAbsoluteTimeGetCurrent() < end;) {
    if (![address_of(vid) isEqualToString:at(@"/two")]) break;
    CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.02, true);
  }
  CHECK(v.pageErrorKind == 1 && address_stays(vid, at(@"/two"), 0.3));
  // (which address that was, told with the error)
  CHECK([failed_at() isEqualToString:down]);
  // (a redirect to one that fails: that one, not the one asked for)
  load(at([@"/redir-down?" stringByAppendingString:[down componentsSeparatedByString:@":"][2]]));
  views_pump_until(^BOOL { return [failed_at() hasSuffix:@"/redirected"]; }, 5.0);
  CHECK([failed_at() isEqualToString:[down stringByReplacingOccurrencesOfString:@"/fail" withString:@"/redirected"]] &&
        [address_of(vid) isEqualToString:at(@"/two")]);
  js(@"history.pushState({},'','/three')");
  CHECK(address_until(vid, at(@"/three"), 5));
  mb_host_view_control(vid, 5, 0);
  CHECK(address_until(vid, at(@"/two"), 5));
  load(at(@"/one"));
  CHECK(address_until(vid, at(@"/one"), 5));
  CHECK(v.pageErrorKind == 0 && [failed_at() isEqualToString:@""]);
  // Its process gone: still where it was, the error about that page.
  [v webViewWebContentProcessDidTerminate:v.web];
  CHECK([address_of(vid) isEqualToString:at(@"/one")] && [failed_at() isEqualToString:at(@"/one")]);
  mb_host_view_close(vid);
  address_public_only = NO;
}

// Fullscreen left while another window draws: back in its own window's root, not in the one in place; its window closed
// meanwhile: in none.
static void run_browser_fullscreen_windows(void) {
  PView *mine = mb_views_root_of(7, NSMakeRect(0, 0, 400, 300)), *other = mb_views_root_of(8, NSMakeRect(0, 0, 400, 300));
  mb_views_use(7);
  int32_t vid = mb_host_view_open(5, u16(@"https://example.invalid/start"));
  MBNative *v = views[@(vid)];
  mb_host_view_place(vid, 10, 10, 200, 150, 10, 10, 210, 160, 0, 0, 0, 0, 1);
  CHECK(v.wid == 7 && v.box.superview == mine);
  v.browserFullscreen = YES;
  mb_views_use(8);
  [v webViewWebContentProcessDidTerminate:v.web];
  CHECK(!v.browserFullscreen && v.wid == 7 && v.box.superview == mine && !v.box.hidden);

  v.browserFullscreen = YES;
  mb_views_forget(7);
  mb_views_use(8);
  [v webViewWebContentProcessDidTerminate:v.web];
  CHECK(!v.browserFullscreen && v.wid == -1 && v.box.superview == nil && v.box.hidden && other.subviews.count == 0);
  // (placed again by the app, in the window it says: shown there)
  mb_host_view_place(vid, 10, 10, 200, 150, 10, 10, 210, 160, 0, 0, 0, 0, 1);
  CHECK(v.wid == 8 && v.box.superview == other && !v.box.hidden);
  mb_host_view_close(vid);
  mb_views_forget(8);
  mb_views_use(0);
}

// What the system says of request `id` under `kind`, waited for.
static NSDictionary *system_said(NSString *kind, int32_t id) {
  return system_event_until(kind, id, CACurrentMediaTime() + 8);
}

// Cookies deleted by name, domain, path and partition key, and no other: read back, each as it became.
static void run_browser_delete_cookies(void) {
  NSString *part = @"cookie-del", *site = @"https://shop.invalid", *other = @"https://news.invalid";
  NSArray *(^one)(NSString *, NSString *, NSString *) = ^(NSString *domain, NSString *path, NSString *key) {
    NSMutableDictionary *d = [@{@"name" : @"sid", @"domain" : domain, @"path" : path} mutableCopy];
    if (key) d[@"partitionKey"] = @{@"site" : key, @"cross" : @NO};
    return @[ d ];
  };
  NSString *(^json)(NSArray *) = ^(NSArray *a) {
    return [[NSString alloc] initWithData:[NSJSONSerialization dataWithJSONObject:a options:0 error:nil]
                                 encoding:NSUTF8StringEncoding];
  };
  NSArray *all = @[
    one(@"example.invalid", @"/", nil)[0], one(@".example.invalid", @"/", nil)[0],
    one(@"example.invalid", @"/app", nil)[0], one(@"example.invalid", @"/", site)[0],
    one(@"example.invalid", @"/", other)[0]
  ];
  NSMutableArray *seed = [NSMutableArray array];
  for (NSDictionary *d in all) {
    NSMutableDictionary *m = [d mutableCopy];
    [m addEntriesFromDictionary:@{@"value" : @"v", @"secure" : @YES, @"httpOnly" : @YES, @"expires" : @1900000000,
                                  @"sameSite" : @"none"}];
    // (whether a page of another site was between: taken, and not told again)
    if ([d[@"partitionKey"][@"site"] isEqual:other]) m[@"partitionKey"] = @{@"site" : other, @"cross" : @YES};
    [seed addObject:m];
  }
  [posted_system_events removeAllObjects];
  // (a partition never opened: none there)
  NSDictionary *none = system_said(@"browser_cookies_delete", mb_host_browser_delete_cookies(u16(part), 0, u16(json(all))));
  CHECK([none[@"ok"] boolValue] && [none[@"items"] count] == 5);
  for (NSDictionary *it in none[@"items"]) CHECK([it[@"status"] isEqual:@"not_found"]);
  int32_t b = mb_host_view_open(5, u16([NSString stringWithFormat:@"https://example.invalid/\n{\"partition\":\"%@\"}", part]));
  NSDictionary *set = system_said(@"browser_cookies_set", mb_host_browser_set_cookies_async(u16(part), 0, 0, u16(json(seed))));
  int written = [set[@"written"] intValue];
  // (a system whose WebKit has no partitioned cookies says so of the two, and writes them as nothing else)
  fprintf(stderr, "apple_views_test: %d cookies of 5 written, two of them partitioned\n", written);
  CHECK([set[@"ok"] boolValue] && (written == 5 || (written == 3 && [set[@"failed"] intValue] == 2)));
  if (@available(macOS 27.0, *)) CHECK(written == 5);
  NSArray *(^left)(void) = ^NSArray * {
    return system_said(@"browser_cookies_get", mb_host_browser_get_cookies(u16(part), 0))[@"cookies"];
  };
  CHECK((int)left().count == written);
  // What names one is told alike by both queries.
  NSSet *(^ids)(NSArray *) = ^NSSet *(NSArray *cookies) {
    NSMutableSet *out = [NSMutableSet set];
    for (NSDictionary *c in cookies) [out addObject:[c dictionaryWithValuesForKeys:@[ @"name", @"domain", @"path", @"hostOnly", @"partitionKey" ]]];
    return out;
  };
  NSArray *at = system_said(@"browser_cookies_for_url", mb_host_browser_get_cookies_for_url(
                                                            u16(part), 0, u16(@"https://example.invalid/app")))[@"cookies"];
  CHECK((int)at.count == written && [ids(at) isEqual:ids(left())]);
  // Each in turn, handed back as it is read: it alone gone.
  for (int n = written; n > 0; n--) {
    NSArray *now = left();
    if ((int)now.count != n) {
      CHECK((int)now.count == n);
      break;
    }
    NSDictionary *c = now[0];
    NSMutableDictionary *named = [c mutableCopy];
    if ([c[@"partitionKey"][@"site"] isEqual:site]) named[@"partitionKey"] = @{@"site" : site, @"cross" : @YES};
    NSArray *ask = @[ named, one(@"example.invalid", @"/none", nil)[0] ];
    NSArray *items =
        system_said(@"browser_cookies_delete", mb_host_browser_delete_cookies(u16(part), 0, u16(json(ask))))[@"items"];
    CHECK(items.count == 2 && [items[0][@"status"] isEqual:@"deleted"] && [items[1][@"status"] isEqual:@"not_found"]);
    CHECK(c[@"partitionKey"] == nil || [items[0][@"partitionKey"] isEqual:named[@"partitionKey"]]);
    NSArray *then = left();
    NSMutableArray *want = [now mutableCopy];
    [want removeObjectAtIndex:0];
    CHECK([[NSSet setWithArray:then] isEqual:[NSSet setWithArray:want]]);
  }
  // A write is told as the store became too: WebKit calls back alike for one it refused.
  NSDictionary *(^write)(NSString *, BOOL, int) = ^(NSString *value, BOOL http_only, int expires) {
    NSArray *w = @[ @{@"name" : @"sid", @"domain" : @"example.invalid", @"path" : @"/", @"value" : value, @"secure" : @YES,
                      @"httpOnly" : @(http_only), @"expires" : @(expires), @"sameSite" : @"lax"} ];
    return system_said(@"browser_cookies_set", mb_host_browser_set_cookies_async(u16(part), 0, 0, u16(json(w))));
  };
  CHECK([write(@"kept", YES, 1900000000)[@"written"] intValue] == 1 && left().count == 1);
  for (int expires = 1; expires < 1900000001; expires += 1900000000 - 1) {
    NSDictionary *r = write(@"other", NO, expires);
    CHECK([r[@"ok"] boolValue] && [r[@"written"] intValue] == 0 && [r[@"failed"] intValue] == 1);
    CHECK([r[@"items"][0][@"status"] isEqual:@"failed"] && [r[@"items"][0][@"error"] length] > 0 && left().count == 1);
  }
  // One the store keeps though asked to delete it: told as there still, beside one that never was.
  Method del = class_getInstanceMethod(WKHTTPCookieStore.class, @selector(deleteCookie:completionHandler:));
  IMP was = method_setImplementation(del, imp_implementationWithBlock(^(id store, NSHTTPCookie *c, void (^done)(void)) {
    if (done) dispatch_async(dispatch_get_main_queue(), done);
  }));
  NSArray *kept = @[ one(@"example.invalid", @"/", nil)[0], one(@"example.invalid", @"/none", nil)[0] ];
  NSDictionary *said = system_said(@"browser_cookies_delete", mb_host_browser_delete_cookies(u16(part), 0, u16(json(kept))));
  imp_removeBlock(method_setImplementation(del, was));
  CHECK([said[@"ok"] boolValue] && [said[@"items"] count] == 2 && [said[@"items"][0][@"status"] isEqual:@"still_there"] &&
        [said[@"items"][1][@"status"] isEqual:@"not_found"] && left().count == 1);
  CHECK([write(@"", YES, 1)[@"written"] intValue] == 1 && left().count == 0);
  // All of them in one call.
  set = system_said(@"browser_cookies_set", mb_host_browser_set_cookies_async(u16(part), 0, 0, u16(json(seed))));
  CHECK([set[@"written"] intValue] == written);
  said = system_said(@"browser_cookies_delete", mb_host_browser_delete_cookies(u16(part), 0, u16(json(left()))));
  CHECK((int)[said[@"items"] count] == written && left().count == 0);
  for (NSDictionary *it in said[@"items"]) CHECK([it[@"status"] isEqual:@"deleted"]);
  mb_host_view_close(b);
  mb_host_browser_drop_partition(u16(part));
}

static void run_browser_focus_fullscreen_error(void) {
  mb_views_forget(8);
  CHECK((mb_host_browser_caps() & 1) != 0);
  if (@available(macOS 13.0, *)) CHECK((mb_host_browser_caps() & 2) != 0);

  NSWindow *w = [[NSWindow alloc] initWithContentRect:NSMakeRect(0, 0, 400, 300)
                                            styleMask:NSWindowStyleMaskTitled
                                              backing:NSBackingStoreBuffered
                                                defer:NO];
  w.releasedWhenClosed = NO;
  NSView *root = mb_views_root_of(8, NSMakeRect(0, 0, 400, 300));
  [w.contentView addSubview:root];
  mb_views_use(8);
  [w makeKeyAndOrderFront:nil];

  int32_t vid = mb_host_view_open(5, u16(@"https://example.invalid/start"));
  CHECK(vid > 0);
  MBNative *v = views[@(vid)];
  CHECK(v != nil);
  // Before first commit: error_kind is "none" and committed path is empty (not provisional URL).
  NSDictionary *st0 = json_of(mb_host_view_site_state(vid));
  CHECK([st0[@"error"] isEqualToString:@""] && [st0[@"error_kind"] isEqualToString:@"none"]);
  CHECK([st0[@"path"] isEqualToString:@""]);

  // Call focus() before placement: queued as pendingFocus, applied once placed visible.
  mb_host_view_control(vid, 40, 0);
  CHECK(v.pendingFocus);
  mb_host_view_place(vid, 0, 0, 320, 240, 0, 0, 320, 240, 0, 0, 0, 0, 1);
  CHECK(!v.pendingFocus);
  CHECK(v.box.window == w);

  // A press on the window's canvas lets go of a focus still queued; so does the app's own focus come to a field.
  NSEvent *press = [NSEvent mouseEventWithType:NSEventTypeLeftMouseDown location:NSMakePoint(390, 5) modifierFlags:0
                                     timestamp:0 windowNumber:w.windowNumber context:nil eventNumber:0 clickCount:1
                                      pressure:1];
  v.pendingFocus = YES;
  mb_views_note_input(8, press);
  CHECK(!v.pendingFocus);
  v.pendingFocus = YES;
  mb_host_view_control(vid, 40, 1);
  CHECK(!v.pendingFocus);

  // Simulate committed load and verify provisional bad load does NOT overwrite committedURL.
  [v.web loadHTMLString:@"<title>one</title>" baseURL:[NSURL URLWithString:@"https://example.invalid/one"]];
  CHECK(address_until(vid, @"https://example.invalid/one", 3));
  // Same-document pushState updates committedURL once finished/not provisional.
  __block BOOL pushed = NO;
  [v.web evaluateJavaScript:@"history.pushState({}, '', '/two');" completionHandler:^(id r, NSError *e) {
    (void)r; (void)e; pushed = YES;
  }];
  views_pump_until(^BOOL { return pushed; }, 2.0);
  for (CFAbsoluteTime end = CFAbsoluteTimeGetCurrent() + 0.05; CFAbsoluteTimeGetCurrent() < end;)
    CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.02, false);
  NSDictionary *st1 = json_of(mb_host_view_site_state(vid));
  CHECK([st1[@"path"] isEqualToString:@"https://example.invalid/two"]);

  // Provisional navigation start does NOT change committedURL.
  mb_host_view_site_load(vid, u16(@"http://127.0.0.1:1/fail"));
  NSDictionary *st_prov = json_of(mb_host_view_site_state(vid));
  CHECK([st_prov[@"path"] isEqualToString:@"https://example.invalid/two"]);
  // Error + error_kind update atomically (LoadFailed and RendererExited).
  [v setBrowserError:@"offline" kind:1];
  NSDictionary *st_lf = json_of(mb_host_view_site_state(vid));
  CHECK([st_lf[@"error"] isEqualToString:@"offline"] && [st_lf[@"error_kind"] isEqualToString:@"load_failed"]);
  [v webViewWebContentProcessDidTerminate:v.web];
  NSDictionary *st_re = json_of(mb_host_view_site_state(vid));
  CHECK([st_re[@"error"] isEqualToString:@"the page's process ended"] &&
        [st_re[@"error_kind"] isEqualToString:@"renderer_exited"]);

  // Fullscreen defer/restore: placement updates during fullscreen are cached and applied only on exit.
  mb_host_view_place(vid, 10, 12, 200, 150, 0, 0, 200, 150, 12, 12, 12, 12, 1);
  CGRect pre_fs = v.content.frame;
  v.browserFullscreen = YES;
  mb_host_view_place(vid, 20, 24, 300, 220, 5, 6, 305, 226, 8, 8, 8, 8, 1);
  CHECK(NSEqualRects(v.content.frame, pre_fs) && v.fullscreenNeedsRestore);
  // Renderer termination while fullscreen clears the latch, restores cached geometry, and emits fullscreen:false.
  [v.said removeAllObjects];
  [v webViewWebContentProcessDidTerminate:v.web];
  CHECK(!v.browserFullscreen && !v.fullscreenNeedsRestore);
  CHECK(fabs(v.content.frame.size.width - 300.0) < 0.5 && fabs(v.content.frame.size.height - 220.0) < 0.5);
  CHECK(fabs(v.box.frame.origin.x - 5.0) < 0.5 && fabs(v.box.frame.origin.y - 6.0) < 0.5);
  CHECK(v.said.count == 1 && [v.said[0] containsString:@"\"fullscreen\":false"]);
  CHECK(v.box.window == w);

  // Hidden focus() is a no-op and emits no focus:true callback.
  mb_host_view_place(vid, 0, 0, 320, 240, 0, 0, 320, 240, 0, 0, 0, 0, 0);
  [v.said removeAllObjects];
  mb_host_view_control(vid, 40, 0);
  CHECK(!v.pendingFocus && v.said.count == 0);

  // Close removes focus observers and emits no callback afterwards.
  mb_host_view_close(vid);
  CHECK(v.closed && v.watchedWindow == nil);
  [w close];
  mb_views_forget(8);
  mb_views_use(0);
}

// A page's number read from it (NAN: it said none in 5 s).
static double page_number(MBNative *v, NSString *js) {
  __block double got = NAN;
  __block BOOL done = NO;
  [v.web evaluateJavaScript:js completionHandler:^(id r, NSError *e) {
    if ([r isKindOfClass:NSNumber.class]) got = [r doubleValue];
    // (gone, for one: a page that has none yet is asked again and again, and says no more than that)
    if (e && e.code != WKErrorJavaScriptResultTypeIsUnsupported) fprintf(stderr, "page: no number: %s\n", e.localizedDescription.UTF8String);
    done = YES;
  }];
  views_pump_until(^BOOL { return done; }, 5.0);
  if (!done) page_silent(v.web, "a number asked of it, 5 s");
  return got;
}
// A browser's page loaded again (view_control 7): plainly, as its cache lets it; past the cache (1), the page and its
// script both asked of the server anew, saying that no cache may answer.
static void run_browser_reload_past_cache(void) {
  int port = dl_server();
  int32_t vid = mb_host_view_open(5, u16([NSString stringWithFormat:@"http://127.0.0.1:%d/cached", port]));
  MBNative *v = views[@(vid)];
  CHECK(port && v);
  BOOL (^loaded)(int) = ^BOOL(int asked) {
    views_pump_until(^BOOL { return cache_ask(0).asked >= asked && !v.web.loading; }, 10.0);
    return cache_ask(0).asked == asked && !v.web.loading && page_number(v, @"window.ran") == 1;
  };
  CHECK(loaded(1) && cache_ask(1).asked == 1);
  mb_host_view_control(vid, 7, 0);
  CHECK(loaded(2) && !cache_ask(0).fresh && !cache_ask(1).fresh);
  int script_asked = cache_ask(1).asked;
  mb_host_view_control(vid, 7, 1);
  CHECK(loaded(3) && cache_ask(1).asked == script_asked + 1);
  for (int i = 0; i < 2; i++) {
    CacheAsk a = cache_ask(i);
    fprintf(stderr, "reload past the cache: %s asked %d times, the last no-cache %d, if-none-match %d\n",
            i ? "script" : "page", a.asked, a.fresh, a.known);
    CHECK(a.fresh && !a.known);
  }
  mb_host_view_close(vid);
}
static void pump_for(double s) {
  for (double t0 = CFAbsoluteTimeGetCurrent(); CFAbsoluteTimeGetCurrent() - t0 < s;)
    CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.02, false);
}
// How far a page's audio clock goes from here: asked until it is 0.2 s on, 8 s at most (one just started, or started
// again, stands a while first, longer on a slow machine). Its first reading is behind whatever the host told the page
// before it.
static double page_clock_goes(MBNative *v) {
  double from = page_number(v, @"c.currentTime"), on = 0;
  for (double t0 = CFAbsoluteTimeGetCurrent(); !(on >= 0.2) && CFAbsoluteTimeGetCurrent() - t0 < 8; pump_for(0.05))
    on = page_number(v, @"c.currentTime") - from;
  return on;
}
// How far it goes in half a second once it has stopped (two readings 0.1 s apart the same, 8 s at most for that).
static double page_clock_rests(MBNative *v) {
  double last = NAN, now = page_number(v, @"c.currentTime");
  for (double t0 = CFAbsoluteTimeGetCurrent(); now != last && CFAbsoluteTimeGetCurrent() - t0 < 8;) {
    last = now;
    pump_for(0.1);
    now = page_number(v, @"c.currentTime");
  }
  pump_for(0.5);
  return page_number(v, @"c.currentTime") - now;
}
// A page's sound: out of sight with its window (minimized, hidden, the app hidden) it plays on, nothing muted, paused or
// suspended; put away by the app, it is. (Its audio clock read, at no volume.)
static void run_page_sound_out_of_sight(void) {
  mb_views_forget(9);
  NSWindow *w = [[NSWindow alloc] initWithContentRect:NSMakeRect(0, 0, 400, 300)
                                            styleMask:NSWindowStyleMaskTitled | NSWindowStyleMaskMiniaturizable
                                              backing:NSBackingStoreBuffered
                                                defer:NO];
  w.releasedWhenClosed = NO;
  [w.contentView addSubview:mb_views_root_of(9, NSMakeRect(0, 0, 400, 300))];
  mb_views_use(9);
  [w orderFront:nil];
  int port = dl_server();
  NSString *site = [NSString stringWithFormat:@"http://127.0.0.1:%d/one", port];
  const char *kinds[] = {"page", "browser"};
  MBNative *v[2];
  for (int k = 0; k < 2; k++) {
    int32_t vid = k ? mb_host_view_open(5, u16(site)) : mb_host_view_open(2, u16(@"<!doctype html><title>s</title>"));
    v[k] = views[@(vid)];
    CHECK(v[k] != nil);
    mb_host_view_place(vid, 160 * k, 0, 160, 240, 160 * k, 0, 160 * k + 160, 240, 0, 0, 0, 0, 1);
    MBNative *vk = v[k];
    views_pump_until(^BOOL { return vk.there; }, 10.0);
    CHECK(v[k].there);
    page_number(v[k], @"window.c=new AudioContext();{const o=c.createOscillator(),g=c.createGain();g.gain.value=0;"
                       "o.connect(g);g.connect(c.destination);o.start();c.resume();}0");
    for (CFAbsoluteTime end = CFAbsoluteTimeGetCurrent() + 2.0;
         page_number(v[k], @"c.state=='running'?1:0") != 1 && CFAbsoluteTimeGetCurrent() < end;)
      CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.02, true);
  }
  enum { SHOWN, MINIMIZED, HIDDEN, APP_HIDDEN, PUT_AWAY, BACK, CASES };
  const char *said[] = {"shown", "window minimized", "window hidden", "app hidden", "put away by the app", "shown again"};
  for (int c = 0; c < CASES; c++) {
    if (c == MINIMIZED) [w miniaturize:nil];
    if (c == HIDDEN) [w orderOut:nil];
    if (c == MINIMIZED || c == HIDDEN) mb_views_set_window_visible(9, 0);
    if (c == APP_HIDDEN) mb_views_set_app_hidden(1);
    for (int k = 0; k < 2 && c >= PUT_AWAY; k++)
      mb_host_view_place(v[k].vid, 160 * k, 0, 160, 240, 160 * k, 0, 160 * k + 160, 240, 0, 0, 0, 0, c == BACK);
    CHECK(win_visible(9) == (c != MINIMIZED && c != HIDDEN && c != APP_HIDDEN));
    BOOL quiet = c == PUT_AWAY;
    for (int k = 0; k < 2; k++) {
      CHECK(v[k].effectiveMuted == quiet && v[k].mediaSuspended == quiet);
      double t0 = CFAbsoluteTimeGetCurrent(), on = quiet ? page_clock_rests(v[k]) : page_clock_goes(v[k]);
      fprintf(stderr, "page sound: %s, %s: clock %.2f s on in %.2f s, muted %d, suspended %d\n", kinds[k], said[c], on,
              CFAbsoluteTimeGetCurrent() - t0, v[k].effectiveMuted, v[k].mediaSuspended);
      CHECK(quiet ? on == 0 : on >= 0.2);
      CHECK(v[k].effectiveMuted == quiet && v[k].mediaSuspended == quiet);
    }
    if (c == MINIMIZED) [w deminiaturize:nil];
    if (c == HIDDEN) [w orderFront:nil];
    if (c == MINIMIZED || c == HIDDEN) mb_views_set_window_visible(9, 1);
    if (c == APP_HIDDEN) mb_views_set_app_hidden(0);
  }
  for (int k = 0; k < 2; k++) mb_host_view_close(v[k].vid);
  [w close];
  mb_views_forget(9);
  mb_views_use(0);
}

// A page's `media_needs_tap` (NativeView::page) in a real WKWebView: with it an <audio>, a <video> with sound and Web
// Audio are all held back till the page is pressed, and sound as its press's handler starts them; a muted video plays all
// the same. Without it (a page opened as before, and one said false) all three sound with no press, as they did.
// (what the page itself says: a script asked of it just after a press would be a press of its own to WebKit)
static int tap_until(MBNative *v, int n, int all) {
  for (double t0 = CFAbsoluteTimeGetCurrent();; pump_for(0.02)) {
    for (NSString *e in v.said) {
      NSRange at = [e rangeOfString:@"\"tap "];
      if (at.location != NSNotFound) n = [e substringFromIndex:NSMaxRange(at)].intValue;
    }
    [v.said removeAllObjects];
    if ((n & all) == all) return n;
    if (CFAbsoluteTimeGetCurrent() - t0 > 20) {
      page_silent(v.web, "what a press or its start does, 20 s");
      return n;
    }
  }
}
// (a press as the window hands one to its web view)
static void tap_press(MBNative *v, NSWindow *w) {
  NSPoint at = [v.web convertPoint:NSMakePoint(80, 100) toView:nil];
  for (int up = 0; up < 2; up++) {
    NSEvent *e = [NSEvent mouseEventWithType:up ? NSEventTypeLeftMouseUp : NSEventTypeLeftMouseDown
                                    location:at modifierFlags:0 timestamp:NSProcessInfo.processInfo.systemUptime
                                windowNumber:w.windowNumber context:nil eventNumber:1 clickCount:1 pressure:1];
    if (up) [v.web mouseUp:e];
    else [v.web mouseDown:e];
  }
}
// A page's number read without granting WebKit a user gesture (for media_needs_tap checks, where plain
// evaluateJavaScript: would otherwise unlock media as if a person had pressed the page). Never falls back to
// evaluateJavaScript:, which would pollute userActivation state on subsequent checks.
static double page_number_no_gesture(MBNative *v, NSString *js) {
  SEL sel = NSSelectorFromString(@"_evaluateJavaScriptWithoutUserGesture:completionHandler:");
  BOOL has = [v.web respondsToSelector:sel];
  CHECK(has);
  if (!has) {
    fprintf(stderr, "page: missing _evaluateJavaScriptWithoutUserGesture:completionHandler:\n");
    return NAN;
  }
  __block double got = NAN;
  __block BOOL done = NO;
  void (^cb)(id, NSError *) = ^(id r, NSError *e) {
    if ([r isKindOfClass:NSNumber.class]) got = [r doubleValue];
    if (e && e.code != WKErrorJavaScriptResultTypeIsUnsupported)
      fprintf(stderr, "page: no number: %s\n", e.localizedDescription.UTF8String);
    done = YES;
  };
  ((void (*)(id, SEL, NSString *, void (^)(id, NSError *)))objc_msgSend)(v.web, sel, js, cb);
  views_pump_until(^BOOL { return done; }, 5.0);
  if (!done) page_silent(v.web, "a number asked of it without a gesture, 5 s");
  return got;
}
static BOOL page_no_gesture_reaches(MBNative *v, NSString *js) {
  for (double t0 = CFAbsoluteTimeGetCurrent(); CFAbsoluteTimeGetCurrent() - t0 < 8; pump_for(0.02))
    if (page_number_no_gesture(v, js) == 1) return YES;
  return NO;
}
static void run_page_needs_tap(void) {
  mb_views_forget(9);
  NSWindow *w = [[NSWindow alloc] initWithContentRect:NSMakeRect(0, 0, 160, 200)
                                            styleMask:NSWindowStyleMaskTitled
                                              backing:NSBackingStoreBuffered
                                                defer:NO];
  w.releasedWhenClosed = NO;
  [w.contentView addSubview:mb_views_root_of(9, NSMakeRect(0, 0, 160, 200))];
  mb_views_use(9);
  [w orderFront:nil];
  enum { PLAIN, SAID_NO, NEEDS_TAP, AWAY, CASES };
  const char *said[] = {"no settings", "media_needs_tap false", "media_needs_tap true", "media_needs_tap true, put away"};
  NSString *page = @MEDIA_TAP_PAGE;
  // Probe injected only for AWAY: wraps a's native paused and muted getters (forwarded unchanged) and a.play.
  // In web_audio_hook.h, `suspend` reads a.paused; the verified second go() under S === true adds a to M; and only
  // `unheard` (not `suspend`, `resume`, or the 2 s hold) reads M elements' `muted`. Any non-false (active or missing)
  // navigator.userActivation.isActive during either host call sets susBad/unhBad.
  NSString *const away_probe =
      @"<script>(function(){"
       "const P={armed:1,sus:0,unh:0,goA:0,susBad:0,unhBad:0,ready:0};"
       "window.__tapProbe=P;"
       "const gd=(o,k)=>{for(let p=o;p;p=Object.getPrototypeOf(p)){"
       "const d=Object.getOwnPropertyDescriptor(p,k);if(d&&d.get)return d.get;}return null;};"
       "const ua=()=>navigator.userActivation&&typeof navigator.userActivation.isActive==='boolean'"
       "?(navigator.userActivation.isActive?1:0):-1;"
       "const ap=gd(a,'paused'),am=gd(a,'muted');"
       "if(ap&&am){"
       "Object.defineProperty(a,'paused',{get(){if(P.armed){P.sus++;if(ua()!==0)P.susBad=1;}"
       "return ap.call(this);}});"
       "Object.defineProperty(a,'muted',{get(){if(P.armed){P.unh++;if(ua()!==0)P.unhBad=1;}"
       "return am.call(this);}});"
       "const op=a.play.bind(a);a.play=function(){P.goA++;return op();};"
       "P.ready=1;}"
       "})()</script>";
  NSString *const quiet = @"c.state=='suspended'&&c.currentTime==0&&a.paused&&document.getElementById('v').paused?1:0";
  NSString *const ever_js = @"navigator.userActivation&&typeof navigator.userActivation.hasBeenActive==='boolean'"
                             "?(navigator.userActivation.hasBeenActive?1:0):-1";
  for (int k = 0; k < CASES; k++) {
    BOOL tap = k >= NEEDS_TAP;
    NSString *body = k == AWAY ? [page stringByAppendingString:away_probe] : page;
    NSString *arg = k == PLAIN ? body : [NSString stringWithFormat:@"{\"media_needs_tap\":%@}\n%@", tap ? @"true" : @"false", body];
    int32_t vid = mb_host_view_open(k == PLAIN ? 2 : 7, u16(arg));
    MBNative *v = views[@(vid)];
    CHECK(v != nil && v.kind == 2 && v.htmlLen == (int)body.length);
    mb_host_view_place(vid, 0, 0, 160, 200, 0, 0, 160, 200, 0, 0, 0, 0, k != AWAY);
    views_pump_until(^BOOL { return v.there; }, 20.0);
    CHECK(v.there);
    if (k == AWAY) {
      // put away before anyone pressed it: confirm JS actually observed `suspend` with isActive === false, run a
      // second go() without a person's gesture (and verify it ran), then show it and confirm JS actually observed
      // `unheard` with isActive === false.
      CHECK(v.mediaSuspended && !v.hasInput);
      CHECK(page_no_gesture_reaches(v, @"window.__tapProbe&&window.__tapProbe.ready===1&&window.__tapProbe.sus>=1?1:0"));
      CHECK(page_number_no_gesture(v, @"window.__tapProbe.susBad") == 0);
      CHECK(page_number_no_gesture(v, @"window.__tapProbe.goA") == 0);
      CHECK(page_number_no_gesture(v, @"go();1") == 1);
      CHECK(page_number_no_gesture(v, @"window.__tapProbe.goA") == 1);
      CHECK(page_number_no_gesture(v, @"window.__tapProbe.unh") == 0);
      mb_host_view_place(vid, 0, 0, 160, 200, 0, 0, 160, 200, 0, 0, 0, 0, 1);
      CHECK(!v.mediaSuspended);
      CHECK(page_no_gesture_reaches(v, @"window.__tapProbe.unh>=1?1:0"));
      CHECK(page_number_no_gesture(v, @"window.__tapProbe.susBad") == 0);
      CHECK(page_number_no_gesture(v, @"window.__tapProbe.unhBad") == 0);
      CHECK(page_number_no_gesture(v, @"window.__tapProbe.armed=0;1") == 1);
    }
    int want = (tap ? TAP_REFUSED : TAP_SOUNDS) | (k == AWAY ? 0 : TAP_MUTED_PLAYS), n = tap_until(v, 0, want);
    fprintf(stderr, "page needs a tap: %s: %d before a press\n", said[k], n);
    CHECK((n & want) == want && !(n & (tap ? TAP_SOUNDS : TAP_REFUSED)));
    if (tap) {
      if (k == AWAY) {
        pump_for(0.5);
        CHECK(page_number_no_gesture(v, ever_js) == 0);
      }
      CHECK(page_number_no_gesture(v, quiet) == 1);
      tap_press(v, w);
      n = tap_until(v, n, TAP_PRESSED | TAP_SOUNDS);
      fprintf(stderr, "page needs a tap: %s: %d after it\n", said[k], n);
      CHECK((n & (TAP_PRESSED | TAP_SOUNDS)) == (TAP_PRESSED | TAP_SOUNDS) && !(n & TAP_EARLY));
      if (k == AWAY) CHECK(page_number_no_gesture(v, ever_js) == 1);
      CHECK(page_clock_goes(v) >= 0.2);
    }
    mb_host_view_close(vid);
  }
  // settings that are not one: no view
  for (NSString *bad in @[ @"<p>no settings", @"{\"media_needs_tap\":1}\n<p>", @"{\"x\":true}\n<p>", @"[true]\n<p>", @"\n<p>" ])
    CHECK(mb_host_view_open(7, u16(bad)) == 0);
  [w close];
  mb_views_forget(9);
  mb_views_use(0);
}

// A window that says itself whether it is seen, whatever is over it on the screen (locked, on some machines).
@interface CoveredWindow : NSWindow
@property(nonatomic) BOOL covered;
@end
@implementation CoveredWindow
- (NSWindowOcclusionState)occlusionState { return self.covered ? 0 : NSWindowOcclusionStateVisible; }
@end
// Whether the page comes to say `js` (8 s at most).
static BOOL page_comes_to(MBNative *v, NSString *js) {
  NSString *ask = [NSString stringWithFormat:@"%@?1:0", js];
  for (double t0 = CFAbsoluteTimeGetCurrent(); CFAbsoluteTimeGetCurrent() - t0 < 8; pump_for(0.02))
    if (page_number(v, ask) == 1) return YES;
  return NO;
}
// A page that sounds, put away by the app and shown again, its window seen or covered (by another, say) at either
// moment: it is still while away, and plays on once shown, in a covered window as well. (Not its muted video: WebKit
// itself keeps one still where the page is not seen.)
static void run_page_sound_covered(void) {
  mb_views_forget(9);
  CoveredWindow *w = [[CoveredWindow alloc] initWithContentRect:NSMakeRect(0, 0, 160, 200)
                                                      styleMask:NSWindowStyleMaskTitled
                                                        backing:NSBackingStoreBuffered
                                                          defer:NO];
  w.releasedWhenClosed = NO;
  [w.contentView addSubview:mb_views_root_of(9, NSMakeRect(0, 0, 160, 200))];
  mb_views_use(9);
  [w orderFront:nil];
  // (told as AppKit tells it)
  void (^cover)(BOOL) = ^(BOOL covered) {
    w.covered = covered;
    [NSNotificationCenter.defaultCenter postNotificationName:NSWindowDidChangeOcclusionStateNotification object:w];
  };
  int32_t vid = mb_host_view_open(2, u16(@MEDIA_TAP_PAGE));
  MBNative *v = views[@(vid)];
  CHECK(v != nil);
  void (^show)(int) = ^(int s) { mb_host_view_place(vid, 0, 0, 160, 200, 0, 0, 160, 200, 0, 0, 0, 0, s); };
  show(1);
  int all = TAP_SOUNDS | TAP_MUTED_PLAYS;
  CHECK((tap_until(v, 0, all) & all) == all);
  const char *said[] = {"seen", "covered"};
  for (int k = 0; k < 4; k++) {
    BOOL as_away = k & 1, as_shown = k >> 1;
    cover(NO);
    CHECK(page_comes_to(v, @"!document.hidden&&!a.paused&&!v.paused&&!m.paused&&c.state=='running'"));
    cover(as_away);
    CHECK(page_comes_to(v, as_away ? @"document.hidden" : @"!document.hidden"));
    show(0);
    CHECK(v.mediaSuspended && page_comes_to(v, @"document.hidden&&a.paused&&v.paused&&m.paused&&c.state!='running'"));
    cover(as_shown);
    show(1);
    double t0 = CFAbsoluteTimeGetCurrent();
    CHECK(!v.mediaSuspended);
    // (not the elements' time: a sound this short, begun again at its end, WebKit now and then leaves standing there)
    BOOL on = page_comes_to(v, @"!a.paused&&!v.paused&&c.state=='running'") && page_clock_goes(v) >= 0.2;
    BOOL told = page_comes_to(v, as_shown ? @"document.hidden" : @"!document.hidden");
    int now = page_number(v, @"(a.paused?1:0)+(v.paused?2:0)+(c.state=='running'?4:0)+(document.hidden?8:0)");
    fprintf(stderr, "page sound: its window %s as it was put away, %s as it was shown again: goes on %d in %.2f s, "
                    "<audio> paused %d, <video> paused %d, Web Audio runs %d, page hidden %d\n",
            said[as_away], said[as_shown], on, CFAbsoluteTimeGetCurrent() - t0, now & 1, now >> 1 & 1, now >> 2 & 1,
            now >> 3 & 1);
    CHECK(on && told);
  }
  mb_host_view_close(vid);
  [w close];
  mb_views_forget(9);
  mb_views_use(0);
}

// VoiceOver's press on a page that needs a tap: by the accessibility client's calls (AXUIElement) to the page's own
// process, where the system sends it, with no event of the app's; and a script's presses (its click(), a label's passed
// on, events it makes). The first is a person's: the page's word after it is told with its age, and the page, put away and
// shown again, sounds on; heard too, before the page hears it, in one that has written itself anew. The second are not.
@interface NSObject (MBRemoteElement)
- (AXUIElementRef)AXUIElement;
@end
typedef struct {
  AXUIElementRef page;
  _Atomic int done;  // 0 not yet, 1 pressed, -1 not to be had
  AXError err;
} ReaderPress;
static int reader_press_in(ReaderPress *r, AXUIElementRef e, int deep) {
  CFTypeRef role = NULL, kids = NULL;
  AXError err = AXUIElementCopyAttributeValue(e, kAXRoleAttribute, &role);
  if (err) r->err = err;
  int done = 0;
  if (role && CFEqual(role, kAXButtonRole)) {
    r->err = AXUIElementPerformAction(e, kAXPressAction);
    done = r->err == kAXErrorSuccess;
  } else if (deep < 8 && !AXUIElementCopyAttributeValue(e, kAXChildrenAttribute, &kids)) {
    for (id k in (__bridge NSArray *)kids)
      if ((done = reader_press_in(r, (__bridge AXUIElementRef)k, deep + 1))) break;
  }
  if (role) CFRelease(role);
  if (kids) CFRelease(kids);
  return done;
}
// (a thread's, as another program's: the page's process may ask this one's main loop meanwhile)
static void *reader_press_thread(void *data) {
  ReaderPress *r = data;
  int done = 0;
  for (double t0 = CFAbsoluteTimeGetCurrent(); !done && CFAbsoluteTimeGetCurrent() - t0 < 15; usleep(20000))
    done = reader_press_in(r, r->page, 0);
  r->done = done ? 1 : -1;
  return NULL;
}
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
static AXError reader_press(MBNative *v) {
  ReaderPress r = {.err = kAXErrorNoValue};
  // (asked of what is at a point, the web view has its page's process give its tree)
  for (double t0 = CFAbsoluteTimeGetCurrent(); !r.page && CFAbsoluteTimeGetCurrent() - t0 < 15; pump_for(0.02)) {
    [v.web accessibilityHitTest:NSMakePoint(80, 100)];
    id page = [[v.web accessibilityAttributeValue:NSAccessibilityChildrenAttribute] firstObject];
    if ([page respondsToSelector:@selector(AXUIElement)]) r.page = (AXUIElementRef)CFRetain([page AXUIElement]);
  }
  if (!r.page) return r.err;
  pthread_t t;
  pthread_create(&t, NULL, reader_press_thread, &r);
  while (!r.done) pump_for(0.02);
  pthread_join(t, NULL);
  CFRelease(r.page);
  return r.done > 0 ? kAXErrorSuccess : r.err;
}
#pragma clang diagnostic pop
static void run_page_reader_press(void) {
  mb_views_forget(9);
  NSWindow *w = [[NSWindow alloc] initWithContentRect:NSMakeRect(0, 0, 160, 200)
                                            styleMask:NSWindowStyleMaskTitled
                                              backing:NSBackingStoreBuffered
                                                defer:NO];
  w.releasedWhenClosed = NO;
  [w.contentView addSubview:mb_views_root_of(9, NSMakeRect(0, 0, 160, 200))];
  mb_views_use(9);
  [w orderFront:nil];
  enum { SCRIPTS, READER, WRITTEN_ANEW, CASES };
  const char *said[] = {"scripts", "a reader", "a reader, written anew"};
  NSString *const tap_page = [NSString stringWithFormat:@"%s<label id=l for=b>l</label>", MEDIA_TAP_PAGE];
  NSString *const anew = @"<!doctype html><script>onload=()=>setTimeout(()=>{document.open();"
                          "document.write('<button onmousedown=invarHost.post(\"after\")>new</button>');"
                          "document.close();invarHost.post('tap 256')})</script>";
  for (int k = 0; k < CASES; k++) {
    NSString *page = k == WRITTEN_ANEW ? anew : tap_page;
    int32_t vid = mb_host_view_open(7, u16([@"{\"media_needs_tap\":true}\n" stringByAppendingString:page]));
    MBNative *v = views[@(vid)];
    CHECK(v != nil);
    mb_host_view_place(vid, 0, 0, 160, 200, 0, 0, 160, 200, 0, 0, 0, 0, 1);
    int first = k == WRITTEN_ANEW ? 256 : TAP_REFUSED, n = tap_until(v, 0, first);
    CHECK((n & first) == first && !v.hasInput);
    if (k == SCRIPTS) {
      // (its last word after whatever its presses sent)
      page_number(v, @"for(const t of ['mousedown','mouseup','click'])b.dispatchEvent(new MouseEvent(t,{bubbles:true}));"
                      "b.click();l.click();setTimeout(()=>{b.click();l.click();on(256)});1");
      n = tap_until(v, n, 256);
      CHECK(n & 256);
    } else {
      AXError err = reader_press(v);
      if (err) fprintf(stderr, "page pressed by %s: not pressed (%d), trusted %d\n", said[k], err, AXIsProcessTrusted());
      CHECK(err == kAXErrorSuccess);
    }
    if (k == READER) {
      n = tap_until(v, n, TAP_SOUNDS);
      CHECK((n & TAP_SOUNDS) == TAP_SOUNDS);
    }
    // (the page written anew says it itself, as it hears the press)
    if (k != WRITTEN_ANEW) page_number(v, @"invarHost.post('after');1");
    double age = NAN;
    for (double t0 = CFAbsoluteTimeGetCurrent(); isnan(age) && CFAbsoluteTimeGetCurrent() - t0 < 8; pump_for(0.02))
      for (NSString *e in v.said) {
        NSDictionary *d = [NSJSONSerialization JSONObjectWithData:[e dataUsingEncoding:NSUTF8StringEncoding] options:0 error:nil];
        if ([d[@"said"] isEqual:@"after"]) age = [d[@"input_age_ms"] doubleValue];
      }
    fprintf(stderr, "page pressed by %s: %d, a person's %d, its word %.0f ms after\n", said[k], n, v.hasInput, age);
    CHECK(v.hasInput == (k != SCRIPTS) && (k == SCRIPTS ? age == -1 : age >= 0 && age < 30000));
    if (k == READER) {
      mb_host_view_place(vid, 0, 0, 160, 200, 0, 0, 160, 200, 0, 0, 0, 0, 0);
      CHECK(v.mediaSuspended && page_clock_rests(v) == 0);
      mb_host_view_place(vid, 0, 0, 160, 200, 0, 0, 160, 200, 0, 0, 0, 0, 1);
      CHECK(!v.mediaSuspended);
      double on = page_clock_goes(v);
      int paused = page_number(v, @"a.paused?1:0");
      fprintf(stderr, "page pressed by %s: shown again: clock %.2f s on, <audio> paused %d\n", said[k], on, paused);
      CHECK(on >= 0.2 && !paused);
    }
    mb_host_view_close(vid);
  }
  [w close];
  mb_views_forget(9);
  mb_views_use(0);
}

static void run_browser_background_playback_mute(void) {
  mb_views_forget(9);
  int32_t caps = mb_host_browser_caps();
  CHECK((caps & 4) != 0);
  if ([WKWebView instancesRespondToSelector:NSSelectorFromString(@"_setPageMuted:")]) CHECK((caps & 8) != 0);
  if ([WKWebView instancesRespondToSelector:NSSelectorFromString(@"_isPlayingAudio")]) CHECK((caps & 16) != 0);

  NSWindow *w = [[NSWindow alloc] initWithContentRect:NSMakeRect(0, 0, 400, 300)
                                            styleMask:NSWindowStyleMaskTitled
                                              backing:NSBackingStoreBuffered
                                                defer:NO];
  w.releasedWhenClosed = NO;
  NSView *root = mb_views_root_of(9, NSMakeRect(0, 0, 400, 300));
  [w.contentView addSubview:root];
  mb_views_use(9);
  [w makeKeyAndOrderFront:nil];

  // 1. Initial muted=true + background_playback=true applied before navigation.
  int32_t va = mb_host_view_open(5, u16(@"https://example.invalid/a\n{\"background_playback\":true,\"muted\":true}"));
  CHECK(va > 0);
  MBNative *na = views[@(va)];
  CHECK(na != nil && na.backgroundPlayback && na.userMuted && na.effectiveMuted);
  if ([WKWebView instancesRespondToSelector:NSSelectorFromString(@"_isPlayingAudio")]) CHECK(na.audioPlayingWatched);

  // Hiding keeps background_playback unsuspended and preserves user mute.
  mb_host_view_place(va, 0, 0, 320, 240, 0, 0, 320, 240, 0, 0, 0, 0, 0);
  CHECK(!na.mediaSuspended && na.userMuted && na.effectiveMuted);

  // Clearing user mute while hidden leaves background_playback unmuted.
  mb_host_view_control(va, 41, 0);
  CHECK(!na.userMuted && !na.effectiveMuted && !na.mediaSuspended);

  // Setting user mute while hidden persists after showing.
  mb_host_view_control(va, 41, 1);
  mb_host_view_place(va, 0, 0, 320, 240, 0, 0, 320, 240, 0, 0, 0, 0, 1);
  CHECK(na.userMuted && na.effectiveMuted && !na.mediaSuspended);

  // 2. Default browser (background_playback=false) starts hide-muted/suspended before placement, unmutes when shown,
  //    suspends & hide-mutes on hide, and restores unmuted on show.
  int32_t vb = mb_host_view_open(5, u16(@"https://example.invalid/b"));
  CHECK(vb > 0);
  MBNative *nb = views[@(vb)];
  CHECK(nb != nil && !nb.backgroundPlayback && !nb.userMuted && nb.effectiveMuted && nb.mediaSuspended);
  mb_host_view_place(vb, 0, 0, 320, 240, 0, 0, 320, 240, 0, 0, 0, 0, 1);
  CHECK(!nb.mediaSuspended && !nb.userMuted && !nb.effectiveMuted);
  mb_host_view_place(vb, 0, 0, 320, 240, 0, 0, 320, 240, 0, 0, 0, 0, 0);
  CHECK(nb.mediaSuspended && !nb.userMuted && nb.effectiveMuted);
  mb_host_view_place(vb, 0, 0, 320, 240, 0, 0, 320, 240, 0, 0, 0, 0, 1);
  CHECK(!nb.mediaSuspended && !nb.userMuted && !nb.effectiveMuted);

  // 3. Synchronous mute on close() and observer cleanup; audioPlaying resets on process termination (no stale latch).
  mb_host_view_control(vb, 41, 0);
  CHECK(!nb.effectiveMuted);
  if ([WKWebView instancesRespondToSelector:NSSelectorFromString(@"_isPlayingAudio")]) {
    // Exercise observeValueForKeyPath -> webViewWebContentProcessDidTerminate -> late NO -> recovery YES -> close.
    static BOOL g_fake_audio = NO;
    SEL audio_sel = NSSelectorFromString(@"_isPlayingAudio");
    Method orig_m = class_getInstanceMethod([WKWebView class], audio_sel);
    IMP orig_imp = orig_m ? method_getImplementation(orig_m) : NULL;
    if (orig_m && orig_imp) {
      IMP fake_imp = imp_implementationWithBlock(^BOOL(id self) {
        (void)self;
        return g_fake_audio;
      });
      method_setImplementation(orig_m, fake_imp);
      [nb.said removeAllObjects];
      g_fake_audio = YES;
      [nb observeValueForKeyPath:@"_isPlayingAudio" ofObject:nb.web change:nil context:kBrowserAudio];
      CHECK(nb.audioPlaying && nb.said.count == 1 && [nb.said[0] isEqualToString:@"{\"audio_playing\":true}"]);

      [nb.said removeAllObjects];
      [nb webViewWebContentProcessDidTerminate:nb.web];
      CHECK(!nb.audioPlaying && nb.said.count == 1 && [nb.said[0] isEqualToString:@"{\"audio_playing\":false}"]);

      // Late false KVO update after termination is deduplicated.
      [nb.said removeAllObjects];
      g_fake_audio = NO;
      [nb observeValueForKeyPath:@"_isPlayingAudio" ofObject:nb.web change:nil context:kBrowserAudio];
      CHECK(!nb.audioPlaying && nb.said.count == 0);

      // Playback resuming after recovery emits true again.
      g_fake_audio = YES;
      [nb observeValueForKeyPath:@"_isPlayingAudio" ofObject:nb.web change:nil context:kBrowserAudio];
      CHECK(nb.audioPlaying && nb.said.count == 1 && [nb.said[0] isEqualToString:@"{\"audio_playing\":true}"]);

      method_setImplementation(orig_m, orig_imp);
      imp_removeBlock(fake_imp);
    }
  }
  [nb.said removeAllObjects];
  mb_host_view_close(vb);
  CHECK(nb.closed && nb.effectiveMuted && nb.mediaSuspended && !nb.audioPlayingWatched && !nb.audioPlaying);
  CHECK(nb.said.count == 0);
  // Late KVO/termination after close emits nothing.
  [nb observeValueForKeyPath:@"_isPlayingAudio" ofObject:nb.web change:nil context:kBrowserAudio];
  [nb webViewWebContentProcessDidTerminate:nb.web];
  CHECK(nb.said.count == 0);
  mb_host_view_close(va);
  CHECK(na.closed && na.effectiveMuted && na.mediaSuspended && !na.audioPlayingWatched);

  // 4. WebKit's own word of a page playing (muted by the app, so nothing is heard), then of its end.
  if (wk_supports_is_playing_audio()) {
    int port = dl_server();
    int32_t vp = mb_host_view_open(
        5, u16([NSString stringWithFormat:@"http://127.0.0.1:%d/one\n{\"background_playback\":true,\"muted\":true}", port]));
    MBNative *np = views[@(vp)];
    mb_host_view_place(vp, 0, 0, 320, 240, 0, 0, 320, 240, 0, 0, 0, 0, 1);
    CHECK(address_until(vp, [NSString stringWithFormat:@"http://127.0.0.1:%d/one", port], 10));
    BOOL (^told)(NSString *) = ^BOOL(NSString *want) {
      views_pump_until(^BOOL { return [np.said containsObject:want]; }, 10.0);
      return [np.said containsObject:want];
    };
    [np.web evaluateJavaScript:@"window.c=new AudioContext();const o=c.createOscillator();o.connect(c.destination);"
                                "o.start();c.resume();0"
             completionHandler:nil];
    CHECK(told(@"{\"audio_playing\":true}") && np.audioPlaying);
    [np.web evaluateJavaScript:@"c.close();0" completionHandler:nil];
    CHECK(told(@"{\"audio_playing\":false}") && !np.audioPlaying);
    mb_host_view_close(vp);
  }

  // 5. Invalid flag types refused.
  CHECK(mb_host_view_open(5, u16(@"https://example.invalid/bad\n{\"background_playback\":1}")) <= 0);
  CHECK(mb_host_view_open(5, u16(@"https://example.invalid/bad\n{\"muted\":\"yes\"}")) <= 0);

  [w close];
  mb_views_forget(9);
  mb_views_use(0);
}

// ---- a browser's popups, on WebKit itself (browser_popup_test.h's steps) ----
typedef int pt_socket;
#define PT_CHECK CHECK
static void pt_turn(void) {
  @autoreleasepool {
    CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.005, true);
  }
}
static double pt_now(void) { return CFAbsoluteTimeGetCurrent(); }
static void pt_show(int32_t vid, int on) {
  @autoreleasepool {
    mb_host_view_place(vid, 0, 0, 200, 100, 0, 0, 200, 100, 0, 0, 0, 0, on);
  }
}
// (each in a pool of its own, as an app's run loop has it: a view closed is let go of, and WebKit's page with it)
static int32_t pt_open(const char *arg) {
  int32_t vid = 0;
  @autoreleasepool {
    vid = mb_host_view_open(5, u16(@(arg)));
  }
  if (vid > 0) pt_show(vid, 1);
  return vid;
}
static void pt_close(int32_t vid) {
  @autoreleasepool {
    mb_host_view_close(vid);
  }
}
static void pt_tell(int32_t vid, const char *js) {
  @autoreleasepool {
    mb_host_view_tell(vid, 1, u16(@(js)));
  }
}
static int pt_said(int32_t vid, const char *what) {
  int n = 0;
  @autoreleasepool {
    for (NSString *s in views[@(vid)].said)
      n += [[s stringByReplacingOccurrencesOfString:@"\\/" withString:@"/"] containsString:@(what)];
  }
  return n;
}
static int pt_there(int32_t vid) {
  @autoreleasepool {
    return views[@(vid)] != nil;
  }
}
static int pt_muted(int32_t vid) {
  @autoreleasepool {
    return views[@(vid)].userMuted && views[@(vid)].effectiveMuted;
  }
}
static void pt_mute(int32_t vid) { mb_host_view_control(vid, 41, 1); }
static void pt_press(int32_t vid) {
  @autoreleasepool {
    MBNative *v = views[@(vid)];
    NSWindow *w = v.box.window;
    NSPoint at = [v.box.superview convertPoint:NSMakePoint(NSMidX(v.box.frame), NSMidY(v.box.frame)) toView:nil];
    mb_views_note_input(9, [NSEvent mouseEventWithType:NSEventTypeLeftMouseDown location:at modifierFlags:0 timestamp:0
                                          windowNumber:w.windowNumber context:nil eventNumber:0 clickCount:1 pressure:1]);
  }
}
static void pt_own_preload(int32_t vid, const char *js) {
  @autoreleasepool {
    mb_host_view_tell(vid, 14, u16(@(js)));
  }
}
static void pt_load(int32_t vid, const char *url) { mb_host_view_site_load(vid, u16(@(url))); }
static void pt_control(int32_t vid, int32_t op, double val) { mb_host_view_control(vid, op, val); }
static void pt_iso(int32_t vid, int op, const char *text) {
  @autoreleasepool {
    mb_host_view_tell(vid, op, u16(@(text)));
  }
}
static int pt_pending(int32_t vid) { return (int)views[@(vid)].isoScripts.count; }
static int pt_enabled(int32_t vid) { return views[@(vid)].isoScripts != nil; }
static void pt_drop(const char *partition) { mb_host_browser_drop_partition(u16(@(partition))); }
#include "browser_popup_test.h"

static void *pt_conn(void *arg) {
  int c = (int)(intptr_t)arg, one = 1;
  struct timeval rt = {.tv_sec = 5, .tv_usec = 0};
  (void)setsockopt(c, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
  (void)setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, &rt, sizeof rt);
  pt_reply(c);
  close(c);
  return NULL;
}
static void *pt_serve(void *arg) {
  for (int c; (c = accept((int)(intptr_t)arg, NULL, NULL)) >= 0 || errno == EINTR || errno == ECONNABORTED;) {
    pthread_t t;
    if (c < 0 || pthread_create(&t, NULL, pt_conn, (void *)(intptr_t)c)) continue;
    pthread_detach(t);
  }
  return NULL;
}

// Keep two real windows alive together. Their world names match but each document has its own
// JavaScript global, queue and callback. Closing the first leaves the second's bridge usable.
static void isolated_windows(int port) {
  NSWindow *other = [[NSWindow alloc] initWithContentRect:NSMakeRect(400, 0, 400, 300)
                                                styleMask:NSWindowStyleMaskTitled
                                                  backing:NSBackingStoreBuffered defer:NO];
  other.releasedWhenClosed = NO;
  mb_views_forget(10);
  [other.contentView addSubview:mb_views_root_of(10, NSMakeRect(0, 0, 400, 300))];
  [other orderFront:nil];
  char arg[1024];
  snprintf(arg, sizeof arg, "%s\n{" PT_ISOLATED "}", pt_url(port, "127.0.0.1", "/private"));
  int32_t a = pt_open(arg);
  mb_views_use(10);
  int32_t b = pt_open(arg);
  MBNative *va = views[@(a)], *vb = views[@(b)];
  CHECK(a && b && va.wid == 9 && vb.wid == 10 && va.box.window != vb.box.window && vb.box.window == other);
  pt_iso(a, 15, "window.number=17;invarHost.post('first '+number)");
  pt_iso(b, 15, "window.number=29;invarHost.post('second '+number)");
  PT_WAIT(pt_said(a, PT_APP_WORD "first 17") && pt_said(b, PT_APP_WORD "second 29"));
  CHECK(!pt_said(a, "second 29") && !pt_said(b, "first 17"));
  NSArray<WKUserScript *> *scripts = va.web.configuration.userContentController.userScripts;
  CHECK(scripts.count == 2 && scripts[0].forMainFrameOnly && scripts[1].forMainFrameOnly &&
        scripts[0].injectionTime == WKUserScriptInjectionTimeAtDocumentStart &&
        scripts[1].injectionTime == WKUserScriptInjectionTimeAtDocumentStart);
  NSString *origin = [NSString stringWithFormat:@"http://127.0.0.1:%d", port];
  BOOL seen = NO;
  for (NSDictionary *e in said_wait(va, 1, 2)) {
    if (![e[@"isolated_said"] isEqualToString:@"first 17"]) continue;
    seen = YES;
    CHECK(!e[@"said"] && [e[@"main_frame"] isEqual:@YES] && [e[@"origin"] isEqualToString:origin] && e[@"input_age_ms"]);
  }
  CHECK(seen);
  pt_close(a);
  pt_iso(b, 15, "invarHost.post('still '+window.number)");
  PT_WAIT(pt_said(b, PT_APP_WORD "still 29"));
  pt_close(b);
  mb_views_use(9);
  [other close];
  mb_views_forget(10);
}

static void run_popup_server(BOOL isolated) {
  CHECK(mb_host_browser_caps() & 32);
  CHECK(mb_host_view_open(5, u16(@"https://example.invalid/\n{\"window_open\":1}")) == 0);
  int fd = socket(AF_INET, SOCK_STREAM, 0);
  struct sockaddr_in a = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
  socklen_t al = sizeof a;
  BOOL up = fd >= 0 && !bind(fd, (struct sockaddr *)&a, sizeof a) && !listen(fd, 16) &&
            !getsockname(fd, (struct sockaddr *)&a, &al);
  pthread_t t;
  CHECK(up && !pthread_create(&t, NULL, pt_serve, (void *)(intptr_t)fd));
  if (!up) return;
  pthread_detach(t);
  NSWindow *w = [[NSWindow alloc] initWithContentRect:NSMakeRect(0, 0, 400, 300)
                                            styleMask:NSWindowStyleMaskTitled
                                              backing:NSBackingStoreBuffered
                                                defer:NO];
  w.releasedWhenClosed = NO;
  mb_views_forget(9);
  [w.contentView addSubview:mb_views_root_of(9, NSMakeRect(0, 0, 400, 300))];
  mb_views_use(9);
  [w orderFront:nil];
  mb_host_set_browser_popup(pt_app);
  if (isolated) {
    pt_isolated_run(ntohs(a.sin_port));
    isolated_windows(ntohs(a.sin_port));
  } else {
    pt_run(ntohs(a.sin_port));
  }
  // (nobody to ask: none opened)
  mb_host_set_browser_popup(NULL);
  [w close];
  mb_views_forget(9);
  mb_views_use(0);
}

static void run_browser_popups(void) { run_popup_server(NO); }
static void run_browser_isolated(void) {
  if (@available(macOS 11.0, *)) {
    CHECK(mb_host_browser_caps() & 64);
    WKUserContentController *uc = [WKUserContentController new];
    MBNative *v = [MBNative new];
    CHECK(browser_isolated_scripts(v, uc, YES, nil));
    CHECK(!browser_isolated_scripts(v, uc, YES, nil));  // duplicate handler, installation refused
    CHECK(!mb_host_view_open(5, u16(@"https://example.invalid/\n{\"isolated_preload_b64\":\"AA==\"}")));
    CHECK(!mb_host_view_open(5, u16(@"https://example.invalid/\n{\"isolated_bridge\":1}")));
    run_popup_server(YES);
  }
}

static void run_browser_address_anywhere(void) { run_browser_address(NO); }
static void run_browser_address_public(void) { run_browser_address(YES); }

static NSString *find_eval_str(WKWebView *wv, NSString *js) {
  __block NSString *res = nil;
  __block BOOL done = NO;
  [wv evaluateJavaScript:js
       completionHandler:^(id val, NSError *err) {
         (void)err;
         res = val ? [NSString stringWithFormat:@"%@", val] : @"";
         done = YES;
       }];
  CFAbsoluteTime end = CFAbsoluteTimeGetCurrent() + 5.0;
  while (!done && CFAbsoluteTimeGetCurrent() < end) {
    CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.01, true);
  }
  return res ?: @"";
}

static BOOL find_wait_sel(WKWebView *wv, NSString *wantSel, NSString *wantCtxSub, double secs) {
  NSString *js = @"JSON.stringify({sel:window.getSelection().toString(),"
                 @"ctx:(window.getSelection().anchorNode&&window.getSelection().anchorNode.textContent)||''})";
  CFAbsoluteTime end = CFAbsoluteTimeGetCurrent() + secs;
  while (CFAbsoluteTimeGetCurrent() < end) {
    NSString *raw = find_eval_str(wv, js);
    NSData *d = [raw dataUsingEncoding:NSUTF8StringEncoding];
    NSDictionary *o = d ? [NSJSONSerialization JSONObjectWithData:d options:0 error:nil] : nil;
    if ([o isKindOfClass:NSDictionary.class]) {
      NSString *sel = o[@"sel"] ?: @"";
      NSString *ctx = o[@"ctx"] ?: @"";
      BOOL selOk = wantSel ? [sel isEqualToString:wantSel] : YES;
      BOOL ctxOk = wantCtxSub ? [ctx containsString:wantCtxSub] : YES;
      if (selOk && ctxOk) return YES;
    }
    CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.02, true);
  }
  return NO;
}

static void run_browser_find_in_page(void) {
  int port = dl_server();
  CHECK(port > 0);
  NSWindow *w = [[NSWindow alloc] initWithContentRect:NSMakeRect(0, 0, 400, 300)
                                            styleMask:NSWindowStyleMaskTitled
                                              backing:NSBackingStoreBuffered
                                                defer:NO];
  w.releasedWhenClosed = NO;
  mb_views_forget(9);
  [w.contentView addSubview:mb_views_root_of(9, NSMakeRect(0, 0, 400, 300))];
  mb_views_use(9);
  [w orderFront:nil];

  NSString *u1 = [NSString stringWithFormat:@"http://127.0.0.1:%d/find", port];
  NSString *u2 = [NSString stringWithFormat:@"http://127.0.0.1:%d/find2", port];
  int32_t vid = mb_host_view_open(5, u16(u1));
  CHECK(vid > 0);
  mb_host_view_place(vid, 0, 0, 400, 300, 0, 0, 400, 300, 0, 0, 0, 0, 1);
  MBNative *v = views[@(vid)];
  CHECK(v != nil && v.web != nil);
  CHECK(address_until(vid, u1, 10));
  views_pump_until(^BOOL { return v.loaded; }, 4.0);
  CHECK(v.loaded);

  // 1. Malformed payloads (length 1 or invalid direction) are ignored and leave state untouched.
  uint64_t g0 = v.findGen;
  mb_host_view_tell(vid, 9, u16(@"f"));
  mb_host_view_tell(vid, 9, u16(@"zneedle"));
  CHECK(v.findQuery == nil && v.findGen == g0);

  // 2. Single-character query (t.length == 2: "fx") tracks findQuery and finds the match.
  mb_host_view_tell(vid, 9, u16(@"fx"));
  CHECK([v.findQuery isEqualToString:@"x"] && v.findGen > g0);
  CHECK(find_wait_sel(v.web, @"x", @"alpha first Needle x1", 5.0));

  // 3. Query transition (falpha -> fneedle) on a page containing U+FFFF/U+FFFE lands on match #1 (not #2),
  //    then steps forward (#1 -> #2 -> #3) and backward (#3 -> #2 -> #1).
  mb_host_view_tell(vid, 9, u16(@"falpha"));
  CHECK([v.findQuery isEqualToString:@"alpha"]);
  CHECK(find_wait_sel(v.web, @"alpha", @"alpha first Needle x1", 5.0));
  uint64_t g1 = v.findGen;
  mb_host_view_tell(vid, 9, u16(@"fneedle"));
  CHECK([v.findQuery isEqualToString:@"needle"] && v.findGen > g1);
  CHECK(find_wait_sel(v.web, @"Needle", @"alpha first Needle x1", 5.0));
  mb_host_view_tell(vid, 9, u16(@"fneedle"));
  CHECK(find_wait_sel(v.web, @"NEEDLE", @"second NEEDLE beta", 5.0));
  mb_host_view_tell(vid, 9, u16(@"fneedle"));
  CHECK(find_wait_sel(v.web, @"needle", @"third needle gamma", 5.0));
  mb_host_view_tell(vid, 9, u16(@"bneedle"));
  CHECK(find_wait_sel(v.web, @"NEEDLE", @"second NEEDLE beta", 5.0));
  mb_host_view_tell(vid, 9, u16(@"bneedle"));
  CHECK(find_wait_sel(v.web, @"Needle", @"alpha first Needle x1", 5.0));

  // 4. Fresh page: zero-hit search followed by empty-string clear resets findQuery/findGen without matching
  //    U+FFFF/U+FFFE or scrolling the viewport, and subsequent fneedle lands on #1.
  NSString *u1b = [NSString stringWithFormat:@"http://127.0.0.1:%d/find?fresh=1", port];
  mb_host_view_site_load(vid, u16(u1b));
  CHECK(address_until(vid, u1b, 10));
  views_pump_until(^BOOL { return v.loaded; }, 4.0);
  CHECK(v.loaded && v.findQuery == nil);
  mb_host_view_tell(vid, 9, u16(@"fno-such-hit"));
  CHECK([v.findQuery isEqualToString:@"no-such-hit"]);
  uint64_t g2 = v.findGen;
  mb_host_view_tell(vid, 9, u16(@""));
  CHECK(v.findQuery == nil && v.findGen > g2);
  for (CFAbsoluteTime end = CFAbsoluteTimeGetCurrent() + 0.30; CFAbsoluteTimeGetCurrent() < end;)
    CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.02, false);
  CHECK([find_eval_str(v.web, @"window.getSelection().toString()") isEqualToString:@""]);
  CHECK([find_eval_str(v.web, @"String(Math.round(window.scrollY))") isEqualToString:@"0"]);
  mb_host_view_tell(vid, 9, u16(@"fneedle"));
  CHECK([v.findQuery isEqualToString:@"needle"]);
  CHECK(find_wait_sel(v.web, @"Needle", @"alpha first Needle x1", 5.0));

  // 5. Fresh page initial backward search ("bneedle") starts at the last match (#3).
  NSString *u1c = [NSString stringWithFormat:@"http://127.0.0.1:%d/find?back=1", port];
  mb_host_view_site_load(vid, u16(u1c));
  CHECK(address_until(vid, u1c, 10));
  views_pump_until(^BOOL { return v.loaded; }, 4.0);
  CHECK(v.loaded && v.findQuery == nil);
  mb_host_view_tell(vid, 9, u16(@"bneedle"));
  CHECK([v.findQuery isEqualToString:@"needle"]);
  CHECK(find_wait_sel(v.web, @"needle", @"third needle gamma", 5.0));

  // 6. Navigation commit clears findQuery and bumps findGen.
  uint64_t g3 = v.findGen;
  mb_host_view_site_load(vid, u16(u2));
  CHECK(address_until(vid, u2, 10));
  CHECK(v.findQuery == nil && v.findGen > g3);

  // 7. WebContent process termination clears findQuery and bumps findGen.
  mb_host_view_tell(vid, 9, u16(@"fneedle"));
  CHECK([v.findQuery isEqualToString:@"needle"]);
  uint64_t g4 = v.findGen;
  [v webViewWebContentProcessDidTerminate:v.web];
  CHECK(v.findQuery == nil && v.findGen > g4);

  // 8. Zero JS injection and clean close reset.
  mb_host_view_tell(vid, 9, u16(@"fx"));
  CHECK([v.findQuery isEqualToString:@"x"]);
  CHECK(v.scripts.count == 0 && v.web.configuration.userContentController.userScripts.count == 0);
  uint64_t g5 = v.findGen;
  mb_host_view_close(vid);
  CHECK(v.closed && v.findQuery == nil && v.findGen > g5);

  [w close];
  mb_views_forget(9);
  mb_views_use(0);
}

static void run_web_resize_snap_and_mask(void) {
  CGRect fr = CGRectMake(0, 0, 1200, 800);
  PView *root = mb_views_root_of(0, fr);
  mb_views_use(0);
  if (!views) views = [NSMutableDictionary new];

  int32_t vid = 9100;
  MBNative *v = [MBNative new];
  v.vid = vid;
  v.kind = 2;
  v.wid = -1;
  v.box = new_box();
  v.bg = new_bg_view();
  v.content = new_box();
  [v.box addSubview:v.bg];
  [v.box addSubview:v.content];
  MBFakeSnapshotWeb *fake = [MBFakeSnapshotWeb new];
  v.web = (WKWebView *)fake;
  v.loaded = YES;
  views[@(vid)] = v;

  NSImage *img1 = make_1x1_image();
  NSImage *img2 = make_1x1_image();
  CHECK(img1 != img2);

  // 1. Loaded while hidden: refreshSnap records needsSnap, first visible place immediately captures once.
  mb_host_view_place(vid, 10, 20, 440, 300, 0, 0, 1200, 800, 12, 12, 12, 12, 0);
  [v refreshSnap];
  CHECK(fake.handlers.count == 0);
  CHECK(v.needsSnap == YES);
  CHECK(v.snap == nil);

  mb_host_view_place(vid, 10, 20, 440, 300, 0, 0, 1200, 800, 12, 12, 12, 12, 1);
  CHECK(v.box.superview == root && !v.box.hidden);
  CHECK(fake.handlers.count == 1);
  CHECK(mb_views_snapping() == 1);
  fake.handlers[0](img1, nil);
  CHECK(v.snap == img1);
  CHECK(mb_views_snapping() == 0);
  CHECK(v.needsSnap == NO);

  // 2. Repeated interactive resizes with existing snap: 0 snapshots during drag, pure translation does not reset
  // debounce, and 1 coalesced snapshot fires after 250ms settle.
  request_frame_count = 0;
  mb_host_view_place(vid, 10, 20, 560, 300, 0, 0, 1200, 800, 12, 12, 12, 12, 1);
  mb_host_view_place(vid, 10, 20, 640, 330, 0, 0, 1200, 800, 12, 12, 12, 12, 1);
  mb_host_view_place(vid, 10, 20, 720, 360, 0, 0, 1200, 800, 12, 12, 12, 12, 1);
  CHECK(fake.handlers.count == 1);
  CHECK(v.needsSnap == YES);
  CHECK(mb_views_snapping() == 0);
  CHECK(request_frame_count == 0);

  NSUInteger debounceGen = v.snapTimerGen;
  mb_host_view_place(vid, 14, 24, 720, 360, 0, 0, 1200, 800, 12, 12, 12, 12, 1);
  mb_host_view_place(vid, 10, 20, 720, 360, 0, 0, 1200, 800, 12, 12, 12, 12, 1);
  CHECK(v.snapTimerGen == debounceGen);

  double end = CACurrentMediaTime() + 1.5;
  while (CACurrentMediaTime() < end && fake.handlers.count < 2) {
    CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.02, true);
  }
  CHECK(fake.handlers.count == 2);
  CHECK(mb_views_snapping() == 1);
  CHECK(v.needsSnap == NO);
  fake.handlers[1](img2, nil);
  CHECK(v.snap == img2);
  CHECK(mb_views_snapping() == 0);

  // 3. Explicit mb_views_snap_all coalesces via snapAgain, preserves old snap on nil/error, and terminates if hidden.
  mb_views_snap_all();
  CHECK(fake.handlers.count == 3);
  CHECK(mb_views_snapping() == 1);
  CHECK(v.snapAgain == NO);

  mb_views_snap_all();
  CHECK(fake.handlers.count == 3);
  CHECK(mb_views_snapping() == 1);
  CHECK(v.snapAgain == YES);

  NSError *snapErr = [NSError errorWithDomain:@"test" code:1 userInfo:nil];
  fake.handlers[2](nil, snapErr);
  CHECK(v.snap == img2);  // nil/error preserves previous snapshot
  CHECK(fake.handlers.count == 4);
  CHECK(mb_views_snapping() == 1);
  CHECK(v.snapAgain == NO);

  request_frame_count = 0;
  fake.handlers[3](img1, nil);
  CHECK(mb_views_snapping() == 0);
  CHECK(v.snapAgain == NO);
  CHECK(v.snap == img1);
  CHECK(request_frame_count == 1);

  // snapAgain queued then view hidden before completion: ends cleanly with snapping == 0 and no loop.
  mb_views_snap_all();
  mb_views_snap_all();
  CHECK(fake.handlers.count == 5);
  CHECK(v.snapping == YES && v.snapAgain == YES);
  mb_host_view_place(vid, 10, 20, 720, 360, 0, 0, 1200, 800, 12, 12, 12, 12, 0);
  fake.handlers[4](img2, nil);
  CHECK(v.snap == img2);
  CHECK(mb_views_snapping() == 0);
  CHECK(v.snapAgain == NO);
  CHECK(v.needsSnap == YES);
  CHECK(fake.handlers.count == 5);

  // Restore visible: becameReady && needsSnap triggers an immediate refreshSnap; complete it before testing
  // snapAgain queued then zero-sized before completion.
  mb_host_view_place(vid, 10, 20, 720, 360, 0, 0, 1200, 800, 12, 12, 12, 12, 1);
  CHECK(fake.handlers.count == 6);
  fake.handlers[5](img2, nil);
  CHECK(mb_views_snapping() == 0);
  v.needsSnap = NO;
  v.snapTimerGen++;
  mb_views_snap_all();
  mb_views_snap_all();
  CHECK(fake.handlers.count == 7);
  CHECK(v.snapping == YES && v.snapAgain == YES);
  mb_host_view_place(vid, 10, 20, 0, 0, 0, 0, 1200, 800, 12, 12, 12, 12, 1);
  fake.handlers[6](img2, nil);
  CHECK(mb_views_snapping() == 0);
  CHECK(v.snapAgain == NO);
  CHECK(fake.handlers.count == 7);

  // Restore visible size: becameReady && needsSnap triggers an immediate refreshSnap; complete it and clear
  // pending debounce so subsequent translation checks stay quiet.
  mb_host_view_place(vid, 10, 20, 720, 360, 0, 0, 1200, 800, 12, 12, 12, 12, 1);
  CHECK(fake.handlers.count == 8);
  fake.handlers[7](img2, nil);
  CHECK(mb_views_snapping() == 0);
  v.needsSnap = NO;
  v.snapTimerGen++;

  // 4. Pure (x, y) translation preserves CAShapeLayer mask object/path; bgMismatch, resize, or corner change updates it.
  CAShapeLayer *contentMask = [v.content.layer.mask isKindOfClass:CAShapeLayer.class]
                                  ? (CAShapeLayer *)v.content.layer.mask
                                  : nil;
  CAShapeLayer *bgMask = [v.bg.layer.mask isKindOfClass:CAShapeLayer.class]
                             ? (CAShapeLayer *)v.bg.layer.mask
                             : nil;
  CHECK(contentMask != nil && bgMask != nil);
  CGPathRef contentPathBefore = contentMask.path;
  CGPathRef bgPathBefore = bgMask.path;
  CHECK(contentPathBefore != NULL && bgPathBefore != NULL);

  mb_host_view_place(vid, 40, 50, 720, 360, 0, 0, 1200, 800, 12, 12, 12, 12, 1);
  CHECK(v.content.layer.mask == contentMask);
  CHECK(v.bg.layer.mask == bgMask);
  CHECK(contentMask.path == contentPathBefore);
  CHECK(bgMask.path == bgPathBefore);

  // bgMismatch: dropping v.bg.layer.mask alone triggers repair on next place with same size & corners.
  v.bg.layer.mask = nil;
  mb_host_view_place(vid, 41, 50, 720, 360, 0, 0, 1200, 800, 12, 12, 12, 12, 1);
  CHECK([v.bg.layer.mask isKindOfClass:CAShapeLayer.class]);
  if ([v.bg.layer.mask isKindOfClass:CAShapeLayer.class] && [v.content.layer.mask isKindOfClass:CAShapeLayer.class]) {
    CGRect bgBox = CGPathGetBoundingBox(((CAShapeLayer *)v.bg.layer.mask).path);
    CGRect ctBox = CGPathGetBoundingBox(((CAShapeLayer *)v.content.layer.mask).path);
    CHECK(CGRectEqualToRect(bgBox, ctBox));
  }

  // wantMask != hasMask: so does the content's own mask gone alone.
  v.content.layer.mask = nil;
  mb_host_view_place(vid, 42, 50, 720, 360, 0, 0, 1200, 800, 12, 12, 12, 12, 1);
  CHECK([v.content.layer.mask isKindOfClass:CAShapeLayer.class]);

  CGPathRef savedPath = CGPathCreateCopy(((CAShapeLayer *)v.content.layer.mask).path);
  mb_host_view_place(vid, 41, 50, 500, 360, 0, 0, 1200, 800, 12, 12, 12, 12, 1);
  CHECK([v.content.layer.mask isKindOfClass:CAShapeLayer.class]);
  CHECK([v.bg.layer.mask isKindOfClass:CAShapeLayer.class]);
  CHECK(!CGPathEqualToPath(((CAShapeLayer *)v.content.layer.mask).path, savedPath));
  CHECK(CGPathEqualToPath(((CAShapeLayer *)v.content.layer.mask).path,
                          ((CAShapeLayer *)v.bg.layer.mask).path));

  CGPathRelease(savedPath);
  savedPath = CGPathCreateCopy(((CAShapeLayer *)v.content.layer.mask).path);
  mb_host_view_place(vid, 41, 50, 500, 360, 0, 0, 1200, 800, 24, 24, 24, 24, 1);
  CHECK([v.content.layer.mask isKindOfClass:CAShapeLayer.class]);
  CHECK([v.bg.layer.mask isKindOfClass:CAShapeLayer.class]);
  CHECK(!CGPathEqualToPath(((CAShapeLayer *)v.content.layer.mask).path, savedPath));
  CHECK(CGPathEqualToPath(((CAShapeLayer *)v.content.layer.mask).path,
                          ((CAShapeLayer *)v.bg.layer.mask).path));
  CGPathRelease(savedPath);

  // 5. Closing while a snapshot and coalesced snapAgain are pending clears snapAgain and ignores stale callback.
  mb_views_snap_all();
  mb_views_snap_all();
  CHECK(fake.handlers.count == 9);
  CHECK(v.snapping == YES && v.snapAgain == YES);
  mb_host_view_close(vid);
  CHECK(v.closed == YES && v.snapAgain == NO);
  CHECK(mb_views_snapping() == 0);
  fake.handlers[8](img1, nil);
  CHECK(fake.handlers.count == 9);
  CHECK(v.snap == img2);

  // 6. Failed initial snapshot sets snapTried so subsequent interactive resizes stay debounced (0 immediate IPCs).
  int32_t fvid = 9101;
  MBNative *fv = [MBNative new];
  fv.vid = fvid;
  fv.kind = 2;
  fv.wid = -1;
  fv.box = new_box();
  fv.bg = new_bg_view();
  fv.content = new_box();
  [fv.box addSubview:fv.bg];
  [fv.box addSubview:fv.content];
  MBFakeSnapshotWeb *ffake = [MBFakeSnapshotWeb new];
  fv.web = (WKWebView *)ffake;
  fv.loaded = YES;
  views[@(fvid)] = fv;
  mb_host_view_place(fvid, 10, 20, 440, 300, 0, 0, 1200, 800, 0, 0, 0, 0, 1);
  CHECK(ffake.handlers.count == 1);
  CHECK(fv.snapTried == YES);
  ffake.handlers[0](nil, snapErr);
  CHECK(fv.snap == nil && fv.snapTried == YES && mb_views_snapping() == 0);
  mb_host_view_place(fvid, 10, 20, 560, 300, 0, 0, 1200, 800, 0, 0, 0, 0, 1);
  mb_host_view_place(fvid, 10, 20, 640, 320, 0, 0, 1200, 800, 0, 0, 0, 0, 1);
  mb_host_view_place(fvid, 10, 20, 720, 360, 0, 0, 1200, 800, 0, 0, 0, 0, 1);
  CHECK(ffake.handlers.count == 1);
  mb_host_view_close(fvid);

  // 7. Stream view (kind 4) deferred hide via stream_leaves with changed size/corners updates mask on same-rect restore.
  int32_t svid = open_stream();
  CHECK(svid > 0);
  MBNative *sv = views[@(svid)];
  mb_host_view_place(svid, 10, 20, 200, 100, 0, 0, 1200, 800, 10, 10, 10, 10, 1);
  CHECK([sv.content.layer.mask isKindOfClass:CAShapeLayer.class]);
  if ([sv.content.layer.mask isKindOfClass:CAShapeLayer.class]) {
    CHECK(fabs(CGPathGetBoundingBox(((CAShapeLayer *)sv.content.layer.mask).path).size.width - 200.0) < 0.5);
  }
  mb_host_view_place(svid, 10, 20, 300, 100, 0, 0, 1200, 800, 20, 20, 20, 20, 0);
  CHECK(sv.maskDirty == YES);
  mb_host_view_place(svid, 10, 20, 300, 100, 0, 0, 1200, 800, 20, 20, 20, 20, 1);
  CHECK(sv.maskDirty == NO);
  CHECK([sv.content.layer.mask isKindOfClass:CAShapeLayer.class]);
  if ([sv.content.layer.mask isKindOfClass:CAShapeLayer.class]) {
    CHECK(fabs(CGPathGetBoundingBox(((CAShapeLayer *)sv.content.layer.mask).path).size.width - 300.0) < 0.5);
  }
  mb_host_view_close(svid);

  // 8. INVAR_RECORD=1 mode: resizing an already-snapped page requests an immediate snapshot (single-flight coalesced
  // via snapAgain) and preserves the owed at-rest debounce capture after the coalesced snapshot completes.
  const char *prevRecord = getenv("INVAR_RECORD");
  NSString *savedRecord = prevRecord ? @(prevRecord) : nil;
  setenv("INVAR_RECORD", "1", 1);
  @try {
    int32_t rvid = 9102;
    MBNative *rv = [MBNative new];
    rv.vid = rvid;
    rv.kind = 2;
    rv.wid = -1;
    rv.box = new_box();
    rv.bg = new_bg_view();
    rv.content = new_box();
    [rv.box addSubview:rv.bg];
    [rv.box addSubview:rv.content];
    MBFakeSnapshotWeb *rfake = [MBFakeSnapshotWeb new];
    rv.web = (WKWebView *)rfake;
    rv.loaded = YES;
    views[@(rvid)] = rv;

    mb_host_view_place(rvid, 10, 20, 440, 300, 0, 0, 1200, 800, 0, 0, 0, 0, 1);
    CHECK(rfake.handlers.count == 1);
    rfake.handlers[0](img1, nil);
    CHECK(rv.snap == img1 && rv.snapTried == YES && rv.needsSnap == NO && mb_views_snapping() == 0);

    // Resize #1 fires immediately; Resize #2 while in flight coalesces into snapAgain (concurrency stays 1).
    mb_host_view_place(rvid, 10, 20, 560, 300, 0, 0, 1200, 800, 0, 0, 0, 0, 1);
    CHECK(rfake.handlers.count == 2);
    CHECK(rv.snapping == YES && rv.snapAgain == NO && rv.needsSnap == YES && mb_views_snapping() == 1);

    mb_host_view_place(rvid, 10, 20, 680, 340, 0, 0, 1200, 800, 0, 0, 0, 0, 1);
    CHECK(rfake.handlers.count == 2);
    CHECK(rv.snapping == YES && rv.snapAgain == YES && rv.needsSnap == YES && mb_views_snapping() == 1);

    // Resize #1 finishes -> launches coalesced Resize #2 and keeps needsSnap == YES for the at-rest capture.
    rfake.handlers[1](img2, nil);
    CHECK(rfake.handlers.count == 3);
    CHECK(rv.snapping == YES && rv.snapAgain == NO && rv.needsSnap == YES && mb_views_snapping() == 1);

    // Resize #2 finishes -> still owes the at-rest debounce capture.
    rfake.handlers[2](img1, nil);
    CHECK(rv.snapping == NO && rv.needsSnap == YES && mb_views_snapping() == 0);

    double restEnd = CACurrentMediaTime() + 1.5;
    while (CACurrentMediaTime() < restEnd && rfake.handlers.count < 4) {
      CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.02, true);
    }
    CHECK(rfake.handlers.count == 4);
    CHECK(rv.snapping == YES && rv.needsSnap == NO);
    rfake.handlers[3](img2, nil);
    CHECK(rv.snap == img2 && mb_views_snapping() == 0);
    mb_host_view_close(rvid);
  } @finally {
    if (savedRecord) {
      setenv("INVAR_RECORD", savedRecord.UTF8String, 1);
    } else {
      unsetenv("INVAR_RECORD");
    }
  }

  // 9. Stale debounce timer cancellation (snapTimerGen != gen) across repeated resizes, snap_all, and hide.
  int32_t gvid = 9103;
  MBNative *gv = [MBNative new];
  gv.vid = gvid;
  gv.kind = 2;
  gv.wid = -1;
  gv.box = new_box();
  gv.bg = new_bg_view();
  gv.content = new_box();
  [gv.box addSubview:gv.bg];
  [gv.box addSubview:gv.content];
  MBFakeSnapshotWeb *gfake = [MBFakeSnapshotWeb new];
  gv.web = (WKWebView *)gfake;
  gv.loaded = YES;
  views[@(gvid)] = gv;

  mb_host_view_place(gvid, 10, 20, 440, 300, 0, 0, 1200, 800, 0, 0, 0, 0, 1);
  CHECK(gfake.handlers.count == 1);
  gfake.handlers[0](img1, nil);

  // A drag longer than the wait at rest: each step puts the picture off, none is asked till it ends (a step held up as
  // long as the wait is a rest, and right to ask).
  BOOL heldUp = NO;
  for (int i = 1; i <= 5; i++) {
    double at = CACurrentMediaTime();
    mb_host_view_place(gvid, 10, 20, 440 + i * 16, 300, 0, 0, 1200, 800, 0, 0, 0, 0, 1);
    while (CACurrentMediaTime() < at + 0.12) CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.02, true);
    if (CACurrentMediaTime() - at > 0.2) heldUp = YES;
    if (!heldUp) CHECK(gfake.handlers.count == 1);
  }
  [gfake.handlers removeAllObjects];
  [gfake.handlers addObject:^(PImage *i, NSError *e) { (void)i, (void)e; }];
  gv.snapping = gv.snapAgain = NO;

  mb_host_view_place(gvid, 10, 20, 520, 300, 0, 0, 1200, 800, 0, 0, 0, 0, 1);
  NSUInteger gen1 = gv.snapTimerGen;
  mb_host_view_place(gvid, 10, 20, 600, 320, 0, 0, 1200, 800, 0, 0, 0, 0, 1);
  NSUInteger gen2 = gv.snapTimerGen;
  CHECK(gen2 != gen1);

  mb_views_snap_all();
  NSUInteger gen3 = gv.snapTimerGen;
  CHECK(gen3 != gen2);
  CHECK(gfake.handlers.count == 2);
  gfake.handlers[1](img2, nil);
  CHECK(gv.needsSnap == NO);

  // Another resize followed by hide invalidates the pending debounce timer too.
  mb_host_view_place(gvid, 10, 20, 640, 320, 0, 0, 1200, 800, 0, 0, 0, 0, 1);
  NSUInteger gen4 = gv.snapTimerGen;
  CHECK(gen4 != gen3);
  mb_host_view_place(gvid, 10, 20, 640, 320, 0, 0, 1200, 800, 0, 0, 0, 0, 0);
  CHECK(gv.snapTimerGen != gen4);

  double quietEnd = CACurrentMediaTime() + 0.35;
  while (CACurrentMediaTime() < quietEnd) {
    CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.02, true);
  }
  CHECK(gfake.handlers.count == 2);
  mb_host_view_close(gvid);

  // 10. wantMask != hasMask: corner radius toggling 0 -> >0 -> 0 installs and clears CAShapeLayer masks on content & bg.
  int32_t mvid = 9104;
  MBNative *mv = [MBNative new];
  mv.vid = mvid;
  mv.kind = 2;
  mv.wid = -1;
  mv.box = new_box();
  mv.bg = new_bg_view();
  mv.content = new_box();
  [mv.box addSubview:mv.bg];
  [mv.box addSubview:mv.content];
  MBFakeSnapshotWeb *mfake = [MBFakeSnapshotWeb new];
  mv.web = (WKWebView *)mfake;
  mv.loaded = YES;
  views[@(mvid)] = mv;

  mb_host_view_place(mvid, 10, 20, 440, 300, 0, 0, 1200, 800, 0, 0, 0, 0, 1);
  CHECK(mv.content.layer.mask == nil);
  CHECK(mv.bg.layer.mask == nil);

  mb_host_view_place(mvid, 10, 20, 440, 300, 0, 0, 1200, 800, 12, 12, 12, 12, 1);
  CHECK([mv.content.layer.mask isKindOfClass:CAShapeLayer.class]);
  CHECK([mv.bg.layer.mask isKindOfClass:CAShapeLayer.class]);

  mb_host_view_place(mvid, 10, 20, 440, 300, 0, 0, 1200, 800, 0, 0, 0, 0, 1);
  CHECK(mv.content.layer.mask == nil);
  CHECK(mv.bg.layer.mask == nil);
  mb_host_view_close(mvid);
}

// A page is owed a picture for snapshots by what changed out of sight (the page it is at, its size): asked as it is
// shown again, as nothing is being dragged there, and mb_host_drive's 4, INVAR_RECORD, iOS's shot() and host::snapshot
// draw the one kept as it is.
static void run_web_shown_again_snap(void) {
  mb_views_root_of(0, CGRectMake(0, 0, 1200, 800));
  mb_views_use(0);
  if (!views) views = [NSMutableDictionary new];
  int32_t vid = 9110;
  MBNative *v = [MBNative new];
  v.vid = vid;
  v.kind = 2;
  v.wid = -1;
  v.box = new_box();
  v.bg = new_bg_view();
  v.content = new_box();
  [v.box addSubview:v.bg];
  [v.box addSubview:v.content];
  MBFakeSnapshotWeb *fake = [MBFakeSnapshotWeb new];
  v.web = (WKWebView *)fake;
  v.loaded = YES;
  views[@(vid)] = v;
  NSImage *first = make_1x1_image(), *second = make_1x1_image();

  mb_host_view_place(vid, 10, 20, 440, 300, 0, 0, 1200, 800, 0, 0, 0, 0, 1);
  CHECK(fake.handlers.count == 1);
  fake.handlers.lastObject(first, nil);
  CHECK(v.snap == first);

  // At another page since it was hidden.
  mb_host_view_place(vid, 10, 20, 440, 300, 0, 0, 1200, 800, 0, 0, 0, 0, 0);
  [v refreshSnap];
  CHECK(fake.handlers.count == 1 && v.needsSnap);
  mb_host_view_place(vid, 10, 20, 440, 300, 0, 0, 1200, 800, 0, 0, 0, 0, 1);
  CHECK(fake.handlers.count == 2);
  fake.handlers.lastObject(second, nil);
  CHECK(v.snap == second);

  // Of another size since it was hidden.
  NSUInteger asked = fake.handlers.count;
  mb_host_view_place(vid, 10, 20, 640, 360, 0, 0, 1200, 800, 0, 0, 0, 0, 0);
  CHECK(fake.handlers.count == asked);
  mb_host_view_place(vid, 10, 20, 640, 360, 0, 0, 1200, 800, 0, 0, 0, 0, 1);
  CHECK(fake.handlers.count == asked + 1);
  mb_host_view_close(vid);
}

// A page slow to take a picture of (each longer than the wait at rest): as nothing changes any more the asks end.
static void run_web_slow_snap_ends(void) {
  mb_views_root_of(0, CGRectMake(0, 0, 1200, 800));
  mb_views_use(0);
  if (!views) views = [NSMutableDictionary new];
  int32_t vid = 9111;
  MBNative *v = [MBNative new];
  v.vid = vid;
  v.kind = 2;
  v.wid = -1;
  v.box = new_box();
  v.bg = new_bg_view();
  v.content = new_box();
  [v.box addSubview:v.bg];
  [v.box addSubview:v.content];
  MBFakeSnapshotWeb *fake = [MBFakeSnapshotWeb new];
  v.web = (WKWebView *)fake;
  v.loaded = YES;
  views[@(vid)] = v;
  NSImage *img = make_1x1_image();

  mb_host_view_place(vid, 10, 20, 440, 300, 0, 0, 1200, 800, 0, 0, 0, 0, 1);
  CHECK(fake.handlers.count == 1);
  fake.handlers[0](img, nil);

  // Of another size since it was hidden, then shown and left alone; each picture asked is there 0.3 s later.
  mb_host_view_place(vid, 10, 20, 640, 360, 0, 0, 1200, 800, 0, 0, 0, 0, 0);
  mb_host_view_place(vid, 10, 20, 640, 360, 0, 0, 1200, 800, 0, 0, 0, 0, 1);
  NSUInteger answered = 1;
  for (int i = 0; i < 3; i++) {
    double end = CACurrentMediaTime() + 0.3;
    while (CACurrentMediaTime() < end) CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.02, true);
    if (answered < fake.handlers.count) fake.handlers[answered++](img, nil);
  }
  CHECK(fake.handlers.count <= 3);  // the first, the one as it is shown, the one at rest
  CHECK(mb_views_snapping() == 0);
  mb_host_view_close(vid);
}

// Every check, once, in order, and the part (--part 1..5) that runs it: parts 1..4 hold the WebKit checks in
// LPT wave order: Wave 1 (part 1 and part 2) carries the two heaviest groups while WebGL shader checks run
// (keeping total WebKit processes including mac_page_keys_test at <= 2), and Wave 2 (part 3 and part 4) carries
// the two lightest balanced groups starting as soon as WebGL finishes (<= 4 total); in single-lane CI, parts 1..3
// start immediately and part 4 waits for whichever lane mac_page_keys_test or part 2 frees first.
// part 5 holds the pure camera/stream/look and fake-WebView snapshot/mask checks that never spawn WebKit (gated behind
// WebGL in dual-lane CI so AVFoundation/IOSurface/NSWindow work stays out of the Chrome window, and running immediately
// in single-lane CI).
// (One not in here does not compile: a static function unused.) A part goes by a name of its own, so what the app
// and WebKit keep on the device under the program's is the other's no more than another app's: the first browser a
// program opens deletes every partition it finds left to delete. The checks that count or make files in the one
// temporary folder (run_browser_downloads, run_keep_save_path) stay together in part 4.
static void run_web_audio_hook(void);
static void run_views_tx_staging(void);
enum { PARTS = 5 };
static const struct {
  const char *name;
  void (*run)(void);
  int part;
} checks[] = {
#define C(part, name) {#name, name, part}
    C(1, run),
    C(1, run_views_tx_staging),
    C(1, run_web_audio_hook),
    C(5, run_stream_leaves),
    C(5, run_held_look),
    C(5, run_picture_of_one_window),
    C(5, run_canvas_hover_sync),
    C(4, run_browser),
    C(4, run_browser_partitions),
    C(2, run_browser_more),
    C(4, run_browser_downloads),
    C(4, run_browser_bridge),
    C(4, run_browser_set_cookies),
    C(1, run_browser_delete_cookies),
    C(4, run_browser_popups),
    C(2, run_browser_isolated),
    C(4, run_browser_focus_fullscreen_error),
    C(3, run_browser_address_anywhere),
    C(3, run_browser_address_public),
    C(4, run_browser_fullscreen_windows),
    C(4, run_browser_background_playback_mute),
    C(1, run_page_sound_out_of_sight),
    C(4, run_browser_reload_past_cache),
    C(3, run_page_needs_tap),
    C(1, run_page_sound_covered),
    C(1, run_page_reader_press),
    C(1, run_native_view_backing),
    C(1, run_browser_dialogs),
    C(1, run_site_media_and_input),
    C(4, run_browser_find_in_page),
    C(4, run_page_site_leave),
    C(4, run_unbridged_site_frames),
    C(3, run_unbridged_site_offline),
    C(4, run_keep_save_path),
    C(5, run_camera_luma),
    C(5, run_camera),
    C(5, run_camera_races),
    C(5, run_web_shown_again_snap),
    C(5, run_web_resize_snap_and_mask),
    C(5, run_web_slow_snap_ends),
#undef C
};

static void run_web_audio_hook(void) {
  NSString *hookSrc = [NSString stringWithFormat:@"%s('tok1');", MB_WEB_AUDIO_HOOK_JS];
  JSContext *ctx = [JSContext new];
  __block NSString *jsErr = nil;
  ctx.exceptionHandler = ^(JSContext *c, JSValue *e) {
    (void)c;
    jsErr = [e toString];
  };
  [ctx evaluateScript:
           @"var __timers = [], __nextTimer = 1, __iframes = [];\n"
            "function setTimeout(fn, ms) { var id = __nextTimer++; __timers.push({id:id, fn:fn, ms:ms}); return id; }\n"
            "function clearTimeout(id) { __timers = __timers.filter(function(t){ return t.id !== id; }); }\n"
            "function __fireTimers() { var q = __timers.slice(); __timers.length = 0; q.forEach(function(t){ t.fn(); }); }\n"
            "function Document() {}\n"
            "Document.prototype.querySelectorAll = function(sel) { return sel === 'iframe' ? __iframes : []; };\n"
            "var document = new Document();\n"
            "function HTMLIFrameElement() {}\n"
            "Object.defineProperty(HTMLIFrameElement.prototype, 'contentWindow', {\n"
            "  get: function() { return this._cw || null; }, configurable: true\n"
            "});\n"
            "function AudioContext() { this.state = 'running'; this.susCalls = 0; this.resCalls = 0; this.holdSus = false; this.holdRes = false; }\n"
            "AudioContext.prototype.suspend = function() {\n"
            "  var self = this; self.susCalls++;\n"
            "  if (self.holdSus) return new Promise(function(){});\n"
            "  self.state = 'suspended'; return Promise.resolve();\n"
            "};\n"
            "AudioContext.prototype.resume = function() {\n"
            "  var self = this; self.resCalls++;\n"
            "  if (self.holdRes) return new Promise(function(){});\n"
            "  self.state = 'running'; return Promise.resolve();\n"
            "};\n"
            "var window = { AudioContext: AudioContext };\n"];
  [ctx evaluateScript:hookSrc];
  CHECK(jsErr == nil);

  // 1a. With a pre-suspend resume held by hold(2000ms), two synchronous suspend calls only invoke raw suspend once
  //     (no stacked second Z entry), and unheard + user resume runs right after the single suspend finishes.
  [ctx evaluateScript:
           @"var c1 = new window.AudioContext();\n"
            "c1.holdRes = true;\n"
            "c1.resume();\n"
            "c1.holdRes = false;\n"
            "window.__invarAudio('suspend', 'tok1');\n"
            "window.__invarAudio('suspend', 'tok1');\n"];
  CHECK(jsErr == nil);
  [ctx evaluateScript:@"__fireTimers();"];
  CHECK(jsErr == nil);
  CHECK([[ctx evaluateScript:@"c1.susCalls"] toInt32] == 1);
  CHECK([[[ctx evaluateScript:@"c1.state"] toString] isEqualToString:@"suspended"]);
  [ctx evaluateScript:
           @"window.__invarAudio('unheard', 'tok1');\n"
            "c1.resume();\n"];
  CHECK(jsErr == nil);
  CHECK([[ctx evaluateScript:@"c1.resCalls"] toInt32] == 2);
  CHECK([[[ctx evaluateScript:@"c1.state"] toString] isEqualToString:@"running"]);

  // 1b. After the first suspend completes, a second suspend does not re-enqueue rawSus / Z, so unheard + resume
  //     runs immediately without waiting on hold(2000ms).
  [ctx evaluateScript:
           @"__timers.length = 0;\n"
            "var c2 = new window.AudioContext();\n"
            "window.__invarAudio('suspend', 'tok1');\n"];
  CHECK([[ctx evaluateScript:@"c2.susCalls"] toInt32] == 1);
  CHECK([[[ctx evaluateScript:@"c2.state"] toString] isEqualToString:@"suspended"]);
  [ctx evaluateScript:
           @"c2.holdSus = true;\n"
            "window.__invarAudio('suspend', 'tok1');\n"];
  CHECK([[ctx evaluateScript:@"c2.susCalls"] toInt32] == 1);
  CHECK([[ctx evaluateScript:@"__timers.length"] toInt32] == 0);
  [ctx evaluateScript:
           @"window.__invarAudio('unheard', 'tok1');\n"
            "c2.resume();\n"];
  CHECK([[ctx evaluateScript:@"c2.susCalls"] toInt32] == 1);
  CHECK([[ctx evaluateScript:@"c2.resCalls"] toInt32] == 1);
  CHECK([[[ctx evaluateScript:@"c2.state"] toString] isEqualToString:@"running"]);

  // 1c. A late-inserted same-origin iframe (whose own S === false) is still suspended on the parent's second suspend.
  [ctx evaluateScript:
           @"__timers.length = 0;\n"
            "var c3 = new window.AudioContext();\n"
            "window.__invarAudio('suspend', 'tok1');\n"];
  CHECK([[ctx evaluateScript:@"c3.susCalls"] toInt32] == 1);
  JSContext *childCtx = [[JSContext alloc] initWithVirtualMachine:ctx.virtualMachine];
  childCtx.exceptionHandler = ^(JSContext *c, JSValue *e) {
    (void)c;
    jsErr = [e toString];
  };
  [childCtx evaluateScript:
                @"var __timers = [], __nextTimer = 1;\n"
                 "function setTimeout(fn, ms) { var id = __nextTimer++; __timers.push({id:id, fn:fn, ms:ms}); return id; }\n"
                 "function clearTimeout(id) {}\n"
                 "function AudioContext() { this.state = 'running'; this.susCalls = 0; this.resCalls = 0; }\n"
                 "AudioContext.prototype.suspend = function() { this.susCalls++; this.state = 'suspended'; return Promise.resolve(); };\n"
                 "AudioContext.prototype.resume = function() { this.resCalls++; this.state = 'running'; return Promise.resolve(); };\n"
                 "var window = { AudioContext: AudioContext };\n"];
  [childCtx evaluateScript:hookSrc];
  [childCtx evaluateScript:@"var ic = new window.AudioContext();"];
  CHECK(jsErr == nil);
  CHECK([[childCtx evaluateScript:@"ic.susCalls"] toInt32] == 0);
  JSValue *childWin = [childCtx evaluateScript:@"window"];
  JSValue *iframe = [ctx evaluateScript:@"var f = new HTMLIFrameElement(); __iframes.push(f); f;"];
  iframe[@"_cw"] = childWin;
  [ctx evaluateScript:@"window.__invarAudio('suspend', 'tok1');"];
  CHECK(jsErr == nil);
  CHECK([[ctx evaluateScript:@"c3.susCalls"] toInt32] == 1);
  CHECK([[childCtx evaluateScript:@"ic.susCalls"] toInt32] == 1);
  CHECK([[[childCtx evaluateScript:@"ic.state"] toString] isEqualToString:@"suspended"]);

  // 1d. State transitions: suspend -> suspend -> resume, suspend -> new AudioContext -> suspend,
  //     and suspend -> explicit c.suspend() -> suspend.
  [ctx evaluateScript:
           @"__iframes.length = 0;\n"
            "__timers.length = 0;\n"
            "window.__invarAudio('resume', 'tok1');\n"];
  CHECK([[ctx evaluateScript:@"c3.resCalls"] toInt32] == 1);
  CHECK([[[ctx evaluateScript:@"c3.state"] toString] isEqualToString:@"running"]);
  [ctx evaluateScript:
           @"window.__invarAudio('suspend', 'tok1');\n"
            "var c4 = new window.AudioContext();\n"];
  CHECK([[ctx evaluateScript:@"c4.susCalls"] toInt32] == 1);
  [ctx evaluateScript:@"window.__invarAudio('suspend', 'tok1');"];
  CHECK([[ctx evaluateScript:@"c4.susCalls"] toInt32] == 1);
  CHECK([[[ctx evaluateScript:@"c4.state"] toString] isEqualToString:@"suspended"]);
  [ctx evaluateScript:
           @"var c5 = new window.AudioContext();\n"
            "c5.suspend();\n"];
  int32_t c5Pre = [[ctx evaluateScript:@"c5.susCalls"] toInt32];
  [ctx evaluateScript:@"window.__invarAudio('suspend', 'tok1');"];
  [ctx evaluateScript:@"window.__invarAudio('resume', 'tok1');"];
  CHECK([[ctx evaluateScript:@"c5.susCalls"] toInt32] == c5Pre);
  CHECK([[ctx evaluateScript:@"c5.resCalls"] toInt32] == 0);
  CHECK([[[ctx evaluateScript:@"c5.state"] toString] isEqualToString:@"suspended"]);
  // Cleanly leave the hook un-suspended and assert no JS exceptions.
  CHECK(jsErr == nil);
}

static void run_views_tx_staging(void) {
  CGRect fr = CGRectMake(0, 0, 800, 600);
  PView *r0 = mb_views_root_of(0, fr);
  PView *r1 = mb_views_root_of(1, fr);
  mb_views_use(0);
  (void)mb_views_take_moved();

  // Helper view (kind 8 glass box; falls back to plain NSView content if running on macOS < 26).
  int32_t gid = mb_host_view_open(8, NULL);
  MBNative *gv = nil;
  if (gid > 0) {
    gv = views[@(gid)];
  } else {
    if (!views) views = [NSMutableDictionary new];
    gid = 9500;
    gv = [MBNative new];
    gv.vid = gid;
    gv.kind = 8;
    gv.wid = -1;
    gv.z = ++next_z;
    gv.box = new_glass_box();
    gv.content = [[NSView alloc] initWithFrame:NSZeroRect];
    gv.glassAlpha = 1.0;
    gv.glassLook = 0;
    gv.glassTint = 0;
    [gv.box addSubview:gv.content];
    views[@(gid)] = gv;
  }
  CHECK(gv != nil);

  // 1. Outside a host frame: place + glass controls + frost apply immediately.
  mb_host_view_place(gid, 10, 20, 100, 40, 0, 0, 800, 600, 8, 8, 8, 8, 1);
  mb_host_view_control(gid, 50, 0.8);
  mb_host_view_control(gid, 51, 2.0);
  uint32_t tint1 = 0x112233FFu;
  mb_host_view_control(gid, 52, (double)tint1);
  CHECK(gv.box.superview == r0 && !gv.box.hidden);
  CHECK(fabs(gv.content.frame.size.width - 100.0) < 1e-4);
  CHECK(fabs(gv.content.alphaValue - 0.8) < 1e-4);
  CHECK(gv.glassLook == 2 && gv.glassTint == tint1);
  CHECK(mb_views_tx_dirty(0) == 0);
  CHECK(mb_views_take_moved() == 1);

  int32_t sid = open_stream();
  mb_host_view_place(sid, 20, 30, 120, 80, 0, 0, 800, 600, 0, 0, 0, 0, 1);
  double f0[MB_FROST_N], f1[MB_FROST_N];
  frost_of(f0, sid, 0, 0);
  frost_of(f1, sid, 40, 20);
  CHECK(mb_views_frost(1, f0) == 1);
  CHECK(views_frosts[0].count == 1);
  CHECK(fabs(views_frosts[0][0].box.frame.origin.x - f0[0]) < 1e-4);
  (void)mb_views_take_moved();

  // 2. Inside a host frame: place + glass controls + frost stay staged until presented != 0.
  MBViewsFrame outer = mb_views_frame_begin(0);
  mb_host_view_place(gid, 50, 60, 160, 50, 0, 0, 800, 600, 12, 12, 12, 12, 1);
  mb_host_view_control(gid, 50, 0.25);
  mb_host_view_control(gid, 51, 1.0);
  uint32_t tint2 = 0xAABBCCDDu;
  mb_host_view_control(gid, 52, (double)tint2);
  CHECK(mb_views_frost(1, f1) == 1);
  CHECK(mb_views_tx_dirty(0) == 1);
  CHECK(mb_views_z(gid) == gv.z);
  // Live views MUST remain untouched before mb_views_on_present.
  CHECK(fabs(gv.x - 10.0) < 1e-4 && fabs(gv.w - 100.0) < 1e-4);
  CHECK(fabs(gv.content.frame.size.width - 100.0) < 1e-4);
  CHECK(fabs(gv.content.alphaValue - 0.8) < 1e-4);
  CHECK(gv.glassLook == 2 && gv.glassTint == tint1);
  CHECK(fabs(views_frosts[0][0].box.frame.origin.x - f0[0]) < 1e-4);

  // Consume views_moved as mb_render_present_frame does, then simulate presented == 0.
  CHECK(mb_views_take_moved() == 1);
  mb_views_on_present(0, 0);
  mb_views_frame_end(outer);
  CHECK(mb_views_tx_dirty(0) == 1);
  CHECK(mb_views_take_moved() == 1);
  CHECK(fabs(gv.x - 10.0) < 1e-4 && fabs(gv.w - 100.0) < 1e-4);
  CHECK(fabs(gv.content.alphaValue - 0.8) < 1e-4);
  CHECK(gv.glassLook == 2 && gv.glassTint == tint1);
  CHECK(fabs(views_frosts[0][0].box.frame.origin.x - f0[0]) < 1e-4);

  // 3. Next frame succeeds (presented == 1): all staged updates commit atomically and clear dirty/moved.
  outer = mb_views_frame_begin(0);
  mb_host_view_place(gid, 70, 80, 180, 56, 0, 0, 800, 600, 14, 14, 14, 14, 1);
  mb_host_view_control(gid, 50, 0.5);
  CHECK(mb_views_take_moved() == 1);
  mb_views_on_present(0, 1);
  mb_views_frame_end(outer);
  CHECK(mb_views_tx_dirty(0) == 0);
  CHECK(mb_views_take_moved() == 0);
  CHECK(fabs(gv.x - 70.0) < 1e-4 && fabs(gv.w - 180.0) < 1e-4);
  CHECK(fabs(gv.content.frame.size.width - 180.0) < 1e-4);
  CHECK(fabs(gv.content.alphaValue - 0.5) < 1e-4);
  CHECK(gv.glassLook == 1 && gv.glassTint == tint2);
  CHECK(fabs(views_frosts[0][0].box.frame.origin.x - f1[0]) < 1e-4);

  // 4. Frame that never calls mb_host_present flushes on mb_views_frame_end.
  outer = mb_views_frame_begin(0);
  mb_host_view_place(gid, 24, 28, 140, 44, 0, 0, 800, 600, 8, 8, 8, 8, 1);
  CHECK(mb_views_tx_dirty(0) == 1);
  mb_views_frame_end(outer);
  CHECK(mb_views_tx_dirty(0) == 0);
  CHECK(fabs(gv.x - 24.0) < 1e-4 && fabs(gv.w - 140.0) < 1e-4);

  // 5. Revert-to-live inside a frame clears pending state cleanly.
  outer = mb_views_frame_begin(0);
  mb_host_view_place(gid, 90, 90, 200, 60, 0, 0, 800, 600, 8, 8, 8, 8, 1);
  mb_host_view_control(gid, 50, 0.1);
  CHECK(mb_views_tx_dirty(0) == 1);
  mb_host_view_place(gid, 24, 28, 140, 44, 0, 0, 800, 600, 8, 8, 8, 8, 1);
  mb_host_view_control(gid, 50, 0.5);
  CHECK(mb_views_tx_dirty(0) == 0);
  mb_views_on_present(0, 1);
  mb_views_frame_end(outer);

  // 5b. Outside-frame direct writes clear stale staged values so a later present cannot revert them.
  double f2[MB_FROST_N];
  frost_of(f2, sid, 72, 36);
  uint32_t tint3 = 0x445566FFu;
  outer = mb_views_frame_begin(0);
  mb_host_view_place(gid, 99, 88, 150, 48, 0, 0, 800, 600, 10, 10, 10, 10, 1);
  mb_host_view_control(gid, 50, 0.15);
  mb_host_view_control(gid, 51, 2.0);
  mb_host_view_control(gid, 52, (double)0xDEADBEEFu);
  CHECK(mb_views_frost(1, f0) == 1);
  CHECK(mb_views_tx_dirty(0) == 1);
  mb_views_on_present(0, 0);
  mb_views_frame_end(outer);
  CHECK(mb_views_tx_dirty(0) == 1);
  mb_host_view_place(gid, 32, 36, 128, 46, 0, 0, 800, 600, 9, 9, 9, 9, 1);
  mb_host_view_control(gid, 50, 0.72);
  mb_host_view_control(gid, 51, 0.0);
  mb_host_view_control(gid, 52, (double)tint3);
  CHECK(mb_views_frost(1, f2) == 1);
  CHECK(mb_views_tx_dirty(0) == 0);
  mb_views_on_present(0, 1);
  CHECK(fabs(gv.x - 32.0) < 1e-4 && fabs(gv.w - 128.0) < 1e-4);
  CHECK(fabs(gv.content.alphaValue - 0.72) < 1e-4);
  CHECK(gv.glassLook == 0 && gv.glassTint == tint3);
  CHECK(fabs(views_frosts[0][0].box.frame.origin.x - f2[0]) < 1e-4);

  // 6. Nested begin/end + cross-window move + detach on old window + mb_views_forget.
  MBViewsFrame o0 = mb_views_frame_begin(0);
  mb_views_use(1);
  MBViewsFrame o1 = mb_views_frame_begin(1);
  mb_host_view_place(gid, 12, 16, 110, 42, 0, 0, 800, 600, 6, 6, 6, 6, 1);
  CHECK(mb_views_tx_dirty(0) == 1 && mb_views_tx_dirty(1) == 1);
  CHECK(mb_views_z(gid) == gv.z);
  mb_views_use(0);
  CHECK(mb_views_z(gid) == 0);
  mb_views_use(1);
  // Old window 0 presents first -> detaches gid from r0, leaves pending move to window 1 intact.
  mb_views_on_present(0, 1);
  CHECK(gv.box.superview == nil && mb_views_tx_dirty(0) == 0 && mb_views_tx_dirty(1) == 1);
  // Updating the pending place on window 1 after window 0 already detached MUST NOT re-dirty window 0.
  mb_host_view_place(gid, 18, 22, 112, 44, 0, 0, 800, 600, 6, 6, 6, 6, 1);
  CHECK(gv.box.superview == nil && mb_views_tx_dirty(0) == 0 && mb_views_tx_dirty(1) == 1);
  // Window 1 forgets before presenting -> clears pending state without leaking.
  mb_views_forget(1);
  CHECK(mb_views_tx_dirty(1) == 0 && !gv.hasPendingPlace);
  mb_views_on_present(1, 0);
  mb_views_frame_end(o1);
  mb_views_on_present(0, 1);
  mb_views_frame_end(o0);
  (void)r1;

  // 7. Close while staged clears pending place and glass state cleanly.
  mb_views_use(0);
  outer = mb_views_frame_begin(0);
  mb_host_view_place(sid, 4, 8, 90, 70, 0, 0, 800, 600, 0, 0, 0, 0, 1);
  mb_host_view_control(gid, 50, 0.2);
  mb_host_view_close(sid);
  mb_host_view_close(gid);
  CHECK(mb_views_tx_dirty(0) == 0);
  mb_views_on_present(0, 0);
  mb_views_frame_end(outer);
  CHECK(mb_views_tx_dirty(0) == 0);
  mb_views_frost(0, NULL);
  (void)mb_views_take_moved();

  // 8. Held window (mb_render_hold / held_till > 0): staging inside frame and committing on presented == 1
  //    installs the invar.look animation per held_till and clears mb_views_tx_dirty(7).
  (void)mb_views_root_of(7, fr);
  int32_t hsid = open_stream();
  mb_views_use(7);
  held_till = 0;
  mb_host_view_place(hsid, 10, 20, 120, 60, 0, 0, 800, 600, 0, 0, 0, 0, 1);
  (void)mb_views_take_moved();
  double now7 = CACurrentMediaTime();
  held_till = now7 + 5.0;
  outer = mb_views_frame_begin(7);
  mb_host_view_place(hsid, 40, 50, 160, 80, 0, 0, 800, 600, 0, 0, 0, 0, 1);
  CHECK(mb_views_tx_dirty(7) == 1);
  CHECK(![box_of(hsid).layer animationForKey:@"invar.look"]);
  mb_views_on_present(7, 1);
  mb_views_frame_end(outer);
  CHECK(mb_views_tx_dirty(7) == 0);
  CABasicAnimation *look7 = (CABasicAnimation *)[box_of(hsid).layer animationForKey:@"invar.look"];
  CHECK(look7 != nil);
  if (look7) {
    CHECK([look7.keyPath isEqual:@"transform"] && [look7.fromValue isEqual:look7.toValue]);
    CHECK(look7.beginTime < now7 && fabs(look7.beginTime + look7.duration - held_till) < 1e-6);
  }
  held_till = 0;
  mb_host_view_close(hsid);
  mb_views_forget(7);
  mb_views_use(0);
}

// apple_views_test [--part 1|2|3|4|5]: every check without it
int main(int argc, char **argv) {
  int part = argc == 3 && !strcmp(argv[1], "--part") ? atoi(argv[2]) : 0;
  if (argc != 1 && (part < 1 || part > PARTS)) {
    fprintf(stderr, "usage: apple_views_test [--part 1..%d]\n", PARTS);
    return 2;
  }
  pages_keep_no_shaders(argv);
  if (part) NSProcessInfo.processInfo.processName = [NSString stringWithFormat:@"apple_views_test_%d", part];
  int ran = 0;
  @autoreleasepool {
    // (the views' own lines, vlog's on stdout, kept out of the check's)
    fflush(stdout);
    int out = dup(1), null = open("/dev/null", O_WRONLY);
    dup2(null, 1);
    close(null);
    for (size_t i = 0; i < sizeof checks / sizeof *checks; i++) {
      if (part && checks[i].part != part) continue;
      double t0 = CFAbsoluteTimeGetCurrent();
      checks[i].run();
      ran++;
      fprintf(stderr, "apple_views_test: %s %.1f s\n", checks[i].name, CFAbsoluteTimeGetCurrent() - t0);
    }
    fflush(stdout);
    dup2(out, 1);
    close(out);
  }
  if (failed) return 1;
  printf("apple_views_test: ok (%d of %d checks)\n", ran, (int)(sizeof checks / sizeof *checks));
  return 0;
}
