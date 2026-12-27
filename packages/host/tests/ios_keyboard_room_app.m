// The room the soft keyboard leaves the app, end to end on a simulator: the real host (libinvar_host_ios.a) in a
// stand-in app that types and hands the system its bars as an app does. Under each of its bars, handed over before
// the keyboard comes or while it is up, the app's foot goes up with it, through places in between, to rest at its
// top, and down with it to where it was; so it does with a keyboard put away again before the host handles another
// display tick (up_and_away). An iPhone turned on its side and back while it is up, the foot is at its top again, and
// on the way the app is told of no less room than at either end (turn; in the safe area on the way back alone). At
// every rest the app was last told of the size it has, and the system has its places. Run by
// scripts/test-ios-edit-menu.sh, INVAR_IOS_TEST_SRC this file, INVAR_IOS_TEST_NAME=KeyboardRoomTest and
// INVAR_IOS_TEST_MARK=KBROOM: once as it is, laid out in the safe area, and once with INVAR_IOS_TEST_EDGE=true, edge to
// edge (INVAR_IOS_SIM_TYPE for an iPad). No screenshot: the lines it prints are the evidence, `KBROOM PASS` last as it
// exits 0.
#import <QuartzCore/QuartzCore.h>
#import <UIKit/UIKit.h>
#import <objc/runtime.h>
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
static double told_w, told_h, least_h;  // the room the app was last asked to draw in, the least since it was set (turn)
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

static NSString *ident(NSString *name) { return [@"place/" stringByAppendingString:name]; }
static NSDictionary *place(NSString *name) {
  return @{@"id" : ident(name), @"title" : name, @"icon" : @"M4 4H20V20H4Z"};
}
static NSArray *given;  // what was last handed over: the places, the one chosen of them, the bar put away
static BOOL taken;      // and that the host said the system has them
static void say_bars(NSArray<NSString *> *places, NSString *chosen, BOOL bare) {
  given = @[ places, chosen, @(bare) ];
  if (!places.count) return (void)(taken = mb_host_nav_bar(mstr(@"")) != 0);
  NSMutableArray *items = [NSMutableArray array];
  for (NSString *p in places) [items addObject:place(p)];
  NSDictionary *b = @{@"groups" : @[ @{@"items" : items} ],
                      @"selected" : ident(chosen), @"bare" : @(bare), @"title" : @""};
  NSData *d = [NSJSONSerialization dataWithJSONObject:b options:0 error:NULL];
  taken = mb_host_nav_bar(mstr([[NSString alloc] initWithData:d encoding:NSUTF8StringEncoding])) != 0;
}
// On an iPhone (iOS 26 on) the places last handed over are the system's tabs, they alone, with the right one chosen and
// their bar shown, unless it was put away; with none there is one tab of no name, its bar away. An iPad's app draws its
// own.
static void check_bars(NSString *what) {
  if (@available(iOS 26.0, *)) {
    if (page().traitCollection.userInterfaceIdiom != UIUserInterfaceIdiomPhone) return;
    UITabBarController *bar = (UITabBarController *)page().window.rootViewController;
    NSArray<NSString *> *places = given[0];
    BOOL any = places.count > 0, away = !any || [given[2] boolValue];
    NSString *chosen = any ? ident(given[1]) : @"";
    NSMutableArray<NSString *> *want = [NSMutableArray array], *have = [NSMutableArray array];
    for (NSString *p in places) [want addObject:ident(p)];
    if (!any) [want addObject:@""];
    for (UITab *tab in bar.tabs) [have addObject:tab.identifier];
    BOOL right = taken == any && [have isEqualToArray:want] && [bar.selectedTab.identifier isEqualToString:chosen] &&
                 bar.tabBarHidden == away;
    CHECK(right, "%s: the system has the tabs [%s], [%s] chosen, their bar %s", what.UTF8String,
          [have componentsJoinedByString:@" "].UTF8String, bar.selectedTab.identifier.UTF8String,
          bar.tabBarHidden ? "away" : "shown");
  }
}
// At rest the app was last asked to draw as large as it is now, and the system has its places.
static void check_rest(NSString *what) {
  double wide = app_view().bounds.size.width;
  CHECK(fabs(told_w - wide) < 1.5 && fabs(told_h - high()) < 1.5, "%s: the app was last told of %gx%g, and has %gx%g",
        what.UTF8String, told_w, told_h, wide, high());
  check_bars(what);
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
    check_rest(what);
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
    check_rest(what);
    then();
  });
}
// (the simulator's own word for it: an iPhone's app on an iPad is told it is on a phone)
static const char *device(void) { return getenv("SIMULATOR_MODEL_IDENTIFIER") ?: ""; }
static void finish(void) {
  fprintf(stderr, failed ? "KBROOM FAILED\n" : "KBROOM PASS\n");
  mb_host_exit(failed ? 1 : 0);
}
// Turned on its side and back with the keyboard up; on the way the app is told of no less room than at either end (in the
// safe area on the way back alone: the system says for a moment that the keyboard is as high on the side as upright).
static void turn(NSString *bars, dispatch_block_t then) {
  NSString *(^as)(NSString *) = ^(NSString *how) { return [NSString stringWithFormat:@"%@, %@", bars, how]; };
  keys(YES, as(@"about to be turned"), ^{
    double upright = least_h = high();
    mb_host_set_sideways(1);
    still_up(as(@"on its side"), YES, ^{
      double side = high();
      CHECK(!edge || least_h > MIN(upright, side) - 1.5, "from %g to %g by %g", upright, side, least_h);
      least_h = side;
      mb_host_set_sideways(0);
      still_up(as(@"upright again"), NO, ^{
        CHECK(least_h > MIN(side, high()) - 1.5, "from %g to %g by %g", side, high(), least_h);
        keys(NO, as(@"upright again"), then);
      });
    });
  });
}
static UIView *mark;  // the host's own, whose top is the keyboard's
static double low;    // where that is with the keyboard down
static double past;   // the most the app's foot was past it in a frame
static int asked;     // how many frames the app was asked for with it sent up
static dispatch_block_t as_it_goes;  // done once, as the system next says the keyboard is on its way
static BOOL busy;                    // the host handles no display tick
static IMP tick;
static void tick_unless_busy(id view, SEL said, CADisplayLink *link) {
  if (!busy) ((void (*)(id, SEL, CADisplayLink *))tick)(view, said, link);
}
// Brought up and put away again a tenth of a second later, before the host handles another display tick: the app's
// foot goes with the keyboard all the same. Edge to edge the app is asked for no frame while the keyboard is sent up;
// in the safe area it may be, as its view is laid out smaller. Up to `more` times over, where the keyboard had not set
// out by then.
static void up_and_away(int more, dispatch_block_t then) {
  for (UIView *v in page().window.rootViewController.view.subviews)
    if ([v isKindOfClass:NSClassFromString(@"MBKeyboardPlace")]) mark = v.subviews.firstObject;
  low = mark.frame.origin.y, past = asked = 0;
  [seen removeAllObjects];
  as_it_goes = ^{
    busy = YES;
    // (as the run loop next waits, what sent the keyboard up is on the screen)
    CFRunLoopObserverRef sent = CFRunLoopObserverCreateWithHandler(
        NULL, kCFRunLoopBeforeWaiting, false, LONG_MAX, ^(CFRunLoopObserverRef o, CFRunLoopActivity a) {
          (void)o, (void)a;
          [NSThread sleepForTimeInterval:0.1];
          double at = mark.layer.presentationLayer.frame.origin.y, to = mark.frame.origin.y;
          BOOL going = at > to + 2 && at < low - 2;
          int frames = asked;
          type(NO);
          busy = NO;
          after(600, ^{
            at_rest(^{ return (BOOL)(keyboard < 0); }, ^{
              int n = between(0, whole());
              fprintf(stderr, "KBROOM put away at %g, sent from %g to %g, the app asked for %d frames by then: its "
                      "foot through %d places to %g, %g past the keyboard's top at most\n",
                      at, low, to, frames, n, foot(), past);
              if (!going && more) return up_and_away(more - 1, then);
              CHECK(going && !(edge && frames), "the keyboard to be on its way, and edge to edge no frame yet");
              CHECK(n >= 2 && past < 20 && fabs(foot() - whole()) < 1.5, "its foot to go with the keyboard");
              check_rest(@"up and away at once");
              then();
            });
          });
        });
    CFRunLoopAddObserver(CFRunLoopGetMain(), sent, kCFRunLoopCommonModes);
    CFRelease(sent);
  };
  type(YES);
}
// Each of the bars handed over with the keyboard down, then each again while it is up.
static void go(NSUInteger i) {
  if (i >= 2 * steps.count) {
    return up_and_away(9, ^{
      // (an iPad does not turn for an app that asks it to: it shows the app in a smaller window, clear of the keyboard)
      if (!strncmp(device(), "iPad", 4)) return finish();
      turn(@"no bars", ^{
        say_bars(@[ @"a", @"b", @"c" ], @"a", NO);
        after(600, ^{ turn(@"three places", ^{ finish(); }); });
      });
    });
  }
  NSArray *s = steps[i % steps.count];
  dispatch_block_t bars = ^{ say_bars(s[1], s[2], [s[3] boolValue]); };
  dispatch_block_t away = ^{ keys(NO, s[0], ^{ go(i + 1); }); };
  if (i < steps.count) {
    bars();
    after(600, ^{ keys(YES, s[0], away); });
    return;
  }
  keys(YES, [@"before " stringByAppendingString:s[0]], ^{
    bars();
    after(600, ^{ still_up(s[0], NO, away); });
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
  [nc addObserverForName:UIKeyboardWillChangeFrameNotification object:nil queue:nil usingBlock:^(NSNotification *n) {
    (void)n;
    dispatch_block_t now = as_it_goes;
    as_it_goes = nil;
    if (now) now();
  }];
  tick = method_setImplementation(class_getInstanceMethod(NSClassFromString(@"MBView"), @selector(tick:)),
                                  (IMP)tick_unless_busy);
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
  (void)wid, (void)scale, (void)at;
  static BOOL began;
  told_w = w, told_h = h;
  least_h = MIN(least_h, h);
  asked += mark && mark.frame.origin.y < low - 2;
  if (mark) past = MAX(past, foot() - (mark.layer.presentationLayer ?: mark.layer).frame.origin.y);
  if (began) return;
  began = YES;
  after(1000, ^{ start(); });
}

int main(void) {
  mb_host_run(mstr(@"keyboard room"), on_frame, on_pointer, on_wheel, on_key, on_text);
  return 0;
}
