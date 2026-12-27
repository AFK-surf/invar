// The room the soft keyboard leaves the app, end to end on a simulator: the real host (libinvar_host_ios.a) in a
// stand-in app that types and hands the system its bars as an app does. Under each of its bars, handed over before the
// keyboard comes or while it is up, the app's foot goes up with it, through places in between, to rest at its top, and
// down with it to where it was; an iPhone turned on its side and back while it is up, the foot is at its top again. Run
// by scripts/test-ios-edit-menu.sh, INVAR_IOS_TEST_SRC this file, INVAR_IOS_TEST_NAME=KeyboardRoomTest and
// INVAR_IOS_TEST_MARK=KBROOM: once as it is, laid out in the safe area, and once with INVAR_IOS_TEST_EDGE=true, edge to
// edge (INVAR_IOS_SIM_TYPE for an iPad). No screenshot: the lines it prints are the evidence, `KBROOM PASS` last as it
// exits 0.
#import <QuartzCore/QuartzCore.h>
#import <UIKit/UIKit.h>
#include <math.h>
#include <stdio.h>
#include "apple.h"
#include "moonbit.h"

void mb_host_run(moonbit_string_t title, mb_frame_fn frame, mb_pointer_fn pointer, mb_wheel_fn wheel, mb_key_fn key,
                 mb_text_fn text);
void mb_host_exit(int32_t code);
int32_t mb_host_nav_bar(moonbit_string_t spec);
void mb_host_set_sideways(int32_t on);
void mb_host_ime_action(int32_t kind);
void mb_host_set_ime(int32_t active, double x, double y, double w, double h, moonbit_string_t text, int32_t a,
                     int32_t b);

static int failed;

#define CHECK(c, ...)                                                     \
  do {                                                                    \
    if (!(c)) {                                                           \
      fprintf(stderr, "KBROOM FAIL %s:%d: %s: ", __FILE__, __LINE__, #c); \
      fprintf(stderr, __VA_ARGS__);                                       \
      fprintf(stderr, "\n");                                              \
      failed = 1;                                                         \
    }                                                                     \
  } while (0)

static moonbit_string_t mstr(NSString *s) {
  moonbit_string_t m = moonbit_make_string_raw((int32_t)s.length);
  [s getCharacters:(unichar *)m range:NSMakeRange(0, s.length)];
  return m;
}
static void after(double ms, dispatch_block_t b) {
  dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(ms * 1e6)), dispatch_get_main_queue(), b);
}
static void on_text(int32_t wid, int32_t kind, moonbit_string_t s, int32_t a, int32_t b) {
  (void)wid, (void)kind, (void)s, (void)a, (void)b;
}
static void on_key(int32_t wid, int32_t code, int32_t mods) { (void)wid, (void)code, (void)mods; }
static void on_pointer(int32_t wid, int32_t k, double x, double y, int32_t id) {
  (void)wid, (void)k, (void)x, (void)y, (void)id;
}
static void on_wheel(int32_t wid, double a, double b, double c, double d, int32_t e) {
  (void)wid, (void)a, (void)b, (void)c, (void)d, (void)e;
}

// ---- where the app's foot is, and where it is to be, both from the screen's top ----

static UIViewController *app_controller(UIViewController *from) {
  if ([from isKindOfClass:NSClassFromString(@"MBController")]) return from;
  for (UIViewController *c in from.childViewControllers) {
    UIViewController *f = app_controller(c);
    if (f) return f;
  }
  return nil;
}
static UIView *page(void) {
  for (UIScene *sc in UIApplication.sharedApplication.connectedScenes) {
    if (![sc isKindOfClass:UIWindowScene.class]) continue;
    for (UIWindow *w in ((UIWindowScene *)sc).windows) {
      UIViewController *c = app_controller(w.rootViewController);
      if (c) return c.view;
    }
  }
  return nil;
}
static UIView *app_view(void) {
  for (UIView *v in page().subviews)
    if ([v isKindOfClass:NSClassFromString(@"MBView")]) return v;
  return nil;
}
static BOOL edge;
static double told_h;  // the room the app was last asked to draw in
// Edge to edge the view fills the screen and the app is told less room; else it is the view that ends above the
// keyboard, moved in the keyboard's own animation: where that has it in this frame.
static double foot(void) {
  if (edge) return told_h;
  CALayer *l = app_view().layer;
  return CGRectGetMaxY((l.presentationLayer ?: l).frame);
}
static double high(void) { return edge ? told_h : app_view().bounds.size.height; }
static double whole(void) { return page().bounds.size.height - (edge ? 0 : page().safeAreaInsets.bottom); }

static double keyboard = -1;  // its top as the system says it came to rest; -1 down
static NSMutableOrderedSet<NSNumber *> *seen;  // where the foot was, frame by frame
@interface Eye : NSObject
@end
@implementation Eye
- (void)look:(CADisplayLink *)l {
  (void)l;
  [seen addObject:@(round(foot()))];
}
@end
static int between(double a, double b) {
  int n = 0;
  for (NSNumber *at in seen) n += at.doubleValue > MIN(a, b) + 2 && at.doubleValue < MAX(a, b) - 2;
  return n;
}

// ---- the steps, one after another ----

static NSDictionary *place(NSString *name) {
  return @{@"id" : [@"place/" stringByAppendingString:name], @"title" : name, @"icon" : @"M4 4H20V20H4Z"};
}
static void say_bars(NSArray<NSString *> *places, NSString *chosen, BOOL bare) {
  if (!places.count) return (void)mb_host_nav_bar(mstr(@""));
  NSMutableArray *items = [NSMutableArray array];
  for (NSString *p in places) [items addObject:place(p)];
  NSDictionary *b = @{@"groups" : @[ @{@"items" : items} ],
                      @"selected" : [@"place/" stringByAppendingString:chosen], @"bare" : @(bare), @"title" : @""};
  NSData *d = [NSJSONSerialization dataWithJSONObject:b options:0 error:NULL];
  mb_host_nav_bar(mstr([[NSString alloc] initWithData:d encoding:NSUTF8StringEncoding]));
}
static void type(BOOL on) {
  mb_host_ime_action(0);
  mb_host_set_ime(on, 20, 120, 2, 22, mstr(@"hello"), 5, 5);
}
// `then`, once `there` has held and the app's foot has been still for a quarter of a second; ten seconds on all the same,
// for the checks to say what is amiss.
static void at_rest(BOOL (^there)(void), dispatch_block_t then) {
  __block double was = foot();
  __block int still = 0, left = 200;
  [NSTimer scheduledTimerWithTimeInterval:0.05 repeats:YES block:^(NSTimer *t) {
    double is = foot();
    still = there() && fabs(is - was) < 0.5 ? still + 1 : 0;
    was = is;
    if (still < 5 && --left) return;
    [t invalidate];
    then();
  }];
}
static NSMutableArray<NSArray *> *steps;
static void step(NSString *what, NSArray<NSString *> *places, NSString *chosen, BOOL bare) {
  [steps addObject:@[ what, places, chosen, @(bare) ]];
}
// The keyboard brought up, or put away; as it comes to rest the app's foot is at `to`, gone there from place to place.
static void keys(BOOL up, NSString *what, dispatch_block_t then) {
  double from = foot();
  [seen removeAllObjects];
  type(up);
  at_rest(^{ return (BOOL)((keyboard >= 0) == up); }, ^{
    double at = foot(), to = up ? keyboard : whole();
    int n = between(from, to);
    fprintf(stderr, "KBROOM %s, the keyboard %s: the app's foot from %g through %d places to %g, the app %g high\n",
            what.UTF8String, up ? "up" : "gone", from, n, at, high());
    CHECK((keyboard >= 0) == up && fabs(at - to) < 1.5, "its foot to be at %g", to);
    CHECK(n >= 2, "its foot to go with the keyboard");
    then();
  });
}
// Up already, and the bars or the screen another since (the keyboard may go and come back as another place is chosen).
static BOOL sideways(void) { return page().bounds.size.width > page().bounds.size.height; }
static BOOL at_its_top(void) { return keyboard > 0 && fabs(foot() - keyboard) < 1.5; }
static void still_up(NSString *what, BOOL side, dispatch_block_t then) {
  at_rest(^{ return (BOOL)(at_its_top() && sideways() == side); }, ^{
    fprintf(stderr, "KBROOM %s, the keyboard up at %g: the app's foot at %g of %g\n", what.UTF8String, keyboard, foot(),
            page().bounds.size.height);
    CHECK(at_its_top(), "its foot to be at the keyboard's top");
    CHECK(sideways() == side, "the screen to be turned");
    then();
  });
}
// (the simulator's own word for it: an iPhone's app on an iPad is told it is on a phone)
static const char *device(void) { return getenv("SIMULATOR_MODEL_IDENTIFIER") ?: ""; }
static void finish(void) {
  fprintf(stderr, failed ? "KBROOM FAILED\n" : "KBROOM PASS\n");
  mb_host_exit(failed ? 1 : 0);
}
static void turn(void) {
  // (an iPad does not turn for an app that asks it to: it shows the app in a smaller window, clear of the keyboard)
  if (!strncmp(device(), "iPad", 4)) return finish();
  keys(YES, @"about to be turned", ^{
    mb_host_set_sideways(1);
    still_up(@"on its side", YES, ^{
      mb_host_set_sideways(0);
      still_up(@"upright again", NO, ^{ keys(NO, @"upright again", ^{ finish(); }); });
    });
  });
}
// Each of the bars handed over with the keyboard down, then each again while it is up.
static void go(NSUInteger i) {
  if (i >= 2 * steps.count) return turn();
  NSArray *s = steps[i % steps.count];
  dispatch_block_t bars = ^{ say_bars(s[1], s[2], [s[3] boolValue]); };
  if (i < steps.count) {
    bars();
    after(600, ^{ keys(YES, s[0], ^{ keys(NO, s[0], ^{ go(i + 1); }); }); });
    return;
  }
  keys(YES, [@"before " stringByAppendingString:s[0]], ^{
    bars();
    after(600, ^{ still_up(s[0], NO, ^{ keys(NO, s[0], ^{ go(i + 1); }); }); });
  });
}

static void start(void) {
  edge = [[NSBundle.mainBundle objectForInfoDictionaryKey:@"InvarEdge"] boolValue];
  fprintf(stderr, "KBROOM iOS %s, %s, %s\n", UIDevice.currentDevice.systemVersion.UTF8String, device(),
          edge ? "edge to edge" : "in the safe area");
  NSNotificationCenter *nc = NSNotificationCenter.defaultCenter;
  void (^rested)(NSNotification *) = ^(NSNotification *n) {
    double top = [page() convertRect:[n.userInfo[UIKeyboardFrameEndUserInfoKey] CGRectValue]
                 fromCoordinateSpace:page().window.screen.coordinateSpace].origin.y;
    keyboard = [n.name isEqualToString:UIKeyboardDidHideNotification] || top >= page().bounds.size.height ? -1 : top;
  };
  for (NSString *name in @[ UIKeyboardDidShowNotification, UIKeyboardDidChangeFrameNotification, UIKeyboardDidHideNotification ])
    [nc addObserverForName:name object:nil queue:NSOperationQueue.mainQueue usingBlock:rested];
  seen = [NSMutableOrderedSet orderedSet];
  [[CADisplayLink displayLinkWithTarget:[Eye new] selector:@selector(look:)] addToRunLoop:NSRunLoop.mainRunLoop
                                                                                forMode:NSRunLoopCommonModes];
  steps = [NSMutableArray array];
  step(@"no bars", @[], @"", NO);
  step(@"two places", @[ @"a", @"b" ], @"a", NO);
  step(@"a third place, the same chosen", @[ @"a", @"b", @"c" ], @"a", NO);
  step(@"the same places, the bar away", @[ @"a", @"b", @"c" ], @"a", YES);
  step(@"another place chosen", @[ @"a", @"b", @"c" ], @"b", NO);
  step(@"one place gone, the same chosen", @[ @"a", @"b" ], @"b", NO);
  step(@"one place left, the bar away", @[ @"b" ], @"b", YES);
  step(@"no bars again", @[], @"", NO);
  go(0);
}
static void on_frame(int32_t wid, double w, double h, double scale, double at) {
  (void)wid, (void)w, (void)scale, (void)at;
  static BOOL began;
  told_h = h;
  if (began) return;
  began = YES;
  after(1000, ^{ start(); });
}

int main(void) {
  mb_host_run(mstr(@"keyboard room"), on_frame, on_pointer, on_wheel, on_key, on_text);
  return 0;
}
