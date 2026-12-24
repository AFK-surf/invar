// The dots over the system's tab bar, end to end on a simulator (scripts/test-ios-tab-dots.sh): the real host
// (libinvar_host_ios.a) handed its bars as an app hands them (mb_host_nav_bar). A tab said with a dot has one drawn at
// its glyph's corner whatever came first, the dot or the bar: as the bar first comes, as it comes back after being put
// away (no tabs at all, or something over the whole window) with the same dots, as the tabs change places; none is
// drawn while the bar is away; a bar without dots has no view made for them. The overflow slot's menu stands ready
// the same way. Nothing but the bar is said between a step and its check, so nothing else can put the dots right.
// No screenshot: the lines it prints are the evidence, `TABDOTS PASS` last as it exits 0.
#import <UIKit/UIKit.h>
#include <math.h>
#include <stdio.h>
#include "apple.h"
#include "moonbit.h"

void mb_host_run(moonbit_string_t title, mb_frame_fn frame, mb_pointer_fn pointer, mb_wheel_fn wheel, mb_key_fn key,
                 mb_text_fn text);
void mb_host_exit(int32_t code);
int32_t mb_host_nav_bar(moonbit_string_t spec);

static int failed;

#define CHECK(c, ...)                                                      \
  do {                                                                     \
    if (!(c)) {                                                            \
      fprintf(stderr, "TABDOTS FAIL %s:%d: %s: ", __FILE__, __LINE__, #c); \
      fprintf(stderr, __VA_ARGS__);                                        \
      fprintf(stderr, "\n");                                               \
      failed = 1;                                                          \
    }                                                                      \
  } while (0)

static moonbit_string_t mstr(NSString *s) {
  moonbit_string_t m = moonbit_make_string_raw((int32_t)s.length);
  [s getCharacters:(unichar *)m range:NSMakeRange(0, s.length)];
  return m;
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

// ---- the bars, as an app says them ----

static NSString *const icon = @"M4 4H20V20H4Z";
static NSDictionary *place(NSString *name, BOOL dot) {
  return @{@"id" : [@"place/" stringByAppendingString:name], @"title" : name, @"icon" : icon, @"dot" : @(dot)};
}
static NSDictionary *bars(NSArray<NSDictionary *> *places, BOOL bare) {
  return @{@"groups" : @[ @{@"items" : places} ],
           @"selected" : places.firstObject[@"id"], @"bare" : @(bare), @"title" : @""};
}
static void say_bars(NSDictionary *b) {
  NSData *d = [NSJSONSerialization dataWithJSONObject:b options:NSJSONWritingSortedKeys error:NULL];
  mb_host_nav_bar(mstr([[NSString alloc] initWithData:d encoding:NSUTF8StringEncoding]));
}

// ---- what the host has over the bar (MBTabs' own, by its properties' names) ----

@protocol Bars
- (void)apply:(NSDictionary *)bars;
@end
static UITabBarController *tabs(void) {
  for (UIScene *sc in UIApplication.sharedApplication.connectedScenes) {
    if (![sc isKindOfClass:UIWindowScene.class]) continue;
    for (UIWindow *w in ((UIWindowScene *)sc).windows)
      if ([w.rootViewController isKindOfClass:UITabBarController.class]) return (UITabBarController *)w.rootViewController;
  }
  return nil;
}
static NSArray<UIView *> *dots_made(UITabBarController *t) {
  return [(NSDictionary *)[t valueForKey:@"moreDots"] allValues] ?: @[];
}
static NSArray<UIView *> *dots_drawn(UITabBarController *t) {
  NSMutableArray<UIView *> *out = [NSMutableArray array];
  for (UIView *d in dots_made(t))
    if (!d.hidden && d.alpha > 0.99 && d.superview == t.view && d.window) [out addObject:d];
  return out;
}
// The one dot drawn, on the upper right of `ident`'s tab.
API_AVAILABLE(ios(26.0))
static void check_dot(const char *when, NSString *ident) {
  UITabBarController *t = tabs();
  NSArray<UIView *> *drawn = dots_drawn(t);
  UITab *tab = nil;
  for (UITab *x in t.tabs)
    if ([x.identifier isEqualToString:ident]) tab = x;
  CGRect slot = tab ? [tab frameInView:t.view] : CGRectNull;
  CGRect dot = drawn.count ? drawn.firstObject.frame : CGRectNull;
  fprintf(stderr, "TABDOTS %s: %d drawn, at %s, its tab %s\n", when, (int)drawn.count, NSStringFromCGRect(dot).UTF8String,
          NSStringFromCGRect(slot).UTF8String);
  CHECK(drawn.count == 1, "%s: one dot drawn, not %d", when, (int)drawn.count);
  if (drawn.count != 1) return;
  CGPoint c = CGPointMake(CGRectGetMidX(dot), CGRectGetMidY(dot));
  CHECK(CGRectContainsPoint(slot, c) && c.x > CGRectGetMidX(slot) && c.y < CGRectGetMidY(slot),
        "%s: the dot on the upper right of its tab", when);
}
static void check_none(const char *when) {
  int n = (int)dots_drawn(tabs()).count;
  fprintf(stderr, "TABDOTS %s: %d drawn\n", when, n);
  CHECK(n == 0, "%s: no dot drawn, not %d", when, n);
}

// (a finger on the overflow slot opens its menu)
static BOOL menu_ready(void) { return [[tabs() valueForKeyPath:@"moreTakeOver.enabled"] boolValue]; }

// ---- the steps, one after another ----

static void after(double ms, dispatch_block_t b) {
  dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(ms * 1e6)), dispatch_get_main_queue(), b);
}
static void finish(void) {
  fprintf(stderr, failed ? "TABDOTS FAILED\n" : "TABDOTS PASS\n");
  mb_host_exit(failed ? 1 : 0);
}
// Each step 1.5 s after the one before was done: longer than the bar takes to come or go.
static void step(NSArray<void (^)(void)> *steps, NSUInteger i) {
  if (i >= steps.count) return;
  steps[i]();
  after(1500, ^{ step(steps, i + 1); });
}

API_AVAILABLE(ios(26.0))
static void run(void) {
  NSDictionary *dotted = bars(@[ place(@"a", NO), place(@"b", YES), place(@"c", NO) ], NO);
  NSMutableDictionary *more = [place(@"m", NO) mutableCopy];
  more[@"menu"] = @[ place(@"x", NO), place(@"y", YES) ];
  NSDictionary *slotted = bars(@[ place(@"a", NO), place(@"b", NO), more ], NO);
  NSDictionary *over = bars(@[ place(@"a", NO), place(@"b", NO), more ], YES);
  NSArray<void (^)(void)> *steps = @[
    ^{ say_bars(dotted); },
    ^{
      check_dot("first shown", @"place/b");
      say_bars(@{});
    },
    ^{
      check_none("no tabs");
      say_bars(dotted);
    },
    ^{
      check_dot("tabs back", @"place/b");
      say_bars(bars(@[ place(@"a", NO), place(@"b", YES), place(@"c", NO) ], YES));
    },
    ^{
      check_none("bar put away");
      say_bars(dotted);
    },
    ^{
      check_dot("bar back", @"place/b");
      say_bars(bars(@[ place(@"b", YES), place(@"a", NO), place(@"c", NO) ], NO));
    },
    ^{
      check_dot("tabs moved", @"place/b");
      say_bars(@{});
    },
    ^{
      // (the app's own overflow slot: its menu takes a finger from the first)
      say_bars(slotted);
    },
    ^{
      UITabBarController *t = tabs();
      CHECK([t valueForKey:@"overflowMenuView"] != nil, "the overflow slot's menu there as its bar first shows");
      CHECK(menu_ready(), "the menu takes a finger");
      check_dot("overflow slot", @"__invar_more__");
      say_bars(over);
    },
    ^{
      check_none("overflow slot put away");
      CHECK(!menu_ready(), "no menu takes a finger with the bar away");
      say_bars(slotted);
    },
    ^{
      check_dot("overflow slot back", @"__invar_more__");
      CHECK(menu_ready(), "the menu takes a finger with the bar back");
      say_bars(@{});
    },
    ^{
      check_none("no tabs again");
      CHECK(!menu_ready(), "no menu takes a finger with no tabs");
      // (a host that never had a dot)
      UIWindow *w = tabs().view.window;
      w.rootViewController = [NSClassFromString(@"MBTabs") new];
      [w layoutIfNeeded];
      NSDictionary *plain = bars(@[ place(@"a", NO), place(@"b", NO), place(@"c", NO) ], NO);
      [(id<Bars>)w.rootViewController apply:plain];
    },
    ^{
      check_none("no dots said");
      CHECK(dots_made(tabs()).count == 0, "no view made for dots: %d", (int)dots_made(tabs()).count);
      CHECK([tabs() valueForKey:@"dotLink"] == nil, "nothing follows the bar for them");
      finish();
    },
  ];
  step(steps, 0);
}

static void frame(int32_t wid, double w, double h, double scale, double at) {
  (void)wid, (void)w, (void)h, (void)scale, (void)at;
  static int frames;
  if (frames++ > 0) return;
  after(1000, ^{
    if (@available(iOS 26.0, *)) {
      run();
    } else {
      CHECK(0, "the system's tab bar takes the app's tabs from iOS 26 on");
      finish();
    }
  });
}

int main(void) {
  mb_host_run(mstr(@"tab dots"), frame, on_pointer, on_wheel, on_key, on_text);
  return 0;
}
