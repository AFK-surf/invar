// A tab of the system's bar pressed, end to end on a simulator (scripts/test-ios-tab-again.sh): the real host
// (libinvar_host_ios.a) handed its bars as an app hands them (mb_host_nav_bar), a finger put on the tabs as the system
// puts one there (HID events through UIApplication, so UIKit's own gesture on the bar decides what is asked of the
// host), and what the host posts on the system channel read as a frame reads it. Every press is told once: the tab the
// app says it is on, with `again`; another, or one still lit while the app is elsewhere, without; what the app chooses
// itself is not told. The overflow slot's rows are the same; the slot itself, and what is done and not gone to (`act/`,
// `menu/`), never say `again`. No screenshot: the lines it prints are the evidence, `TABAGAIN PASS` last as it exits 0.
#import <UIKit/UIKit.h>
#include <dlfcn.h>
#include <mach/mach_time.h>
#include <stdio.h>
#include "apple.h"
#include "moonbit.h"

void mb_host_run(moonbit_string_t title, mb_frame_fn frame, mb_pointer_fn pointer, mb_wheel_fn wheel, mb_key_fn key,
                 mb_text_fn text);
void mb_host_exit(int32_t code);
int32_t mb_host_nav_bar(moonbit_string_t spec);
int32_t mb_host_post_take(void);
moonbit_string_t mb_host_post_next(void);
moonbit_string_t mb_host_post_json(void);

static int failed;

#define CHECK(c, ...)                                                       \
  do {                                                                      \
    if (!(c)) {                                                             \
      fprintf(stderr, "TABAGAIN FAIL %s:%d: %s: ", __FILE__, __LINE__, #c); \
      fprintf(stderr, __VA_ARGS__);                                         \
      fprintf(stderr, "\n");                                                \
      failed = 1;                                                           \
    }                                                                       \
  } while (0)

static moonbit_string_t mstr(NSString *s) {
  moonbit_string_t m = moonbit_make_string_raw((int32_t)s.length);
  [s getCharacters:(unichar *)m range:NSMakeRange(0, s.length)];
  return m;
}
static NSString *nstr(moonbit_string_t s) {
  return [NSString stringWithCharacters:(const unichar *)s length:(NSUInteger)Moonbit_array_length(s)];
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

// ---- a finger on the glass: UIKit's own touch and event, their setters not in its headers ----

typedef CFTypeRef Hid;
typedef Hid (*HandFn)(CFAllocatorRef, uint64_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, double, double, double,
                      double, double, Boolean, Boolean, uint32_t);
typedef Hid (*FingerFn)(CFAllocatorRef, uint64_t, uint32_t, uint32_t, uint32_t, double, double, double, double, double,
                        double, double, double, double, double, Boolean, Boolean, uint32_t);
@interface UIApplication (Finger)
- (UIEvent *)_touchesEvent;
@end
@interface UIEvent (Finger)
- (void)_clearTouches;
- (void)_addTouch:(UITouch *)t forDelayedDelivery:(BOOL)d;
- (void)_setHIDEvent:(Hid)e;
@end
@interface UITouch (Finger)
- (void)setWindow:(UIWindow *)w;
- (void)setView:(UIView *)v;
- (void)setTapCount:(NSUInteger)n;
- (void)setPhase:(UITouchPhase)p;
- (void)setTimestamp:(NSTimeInterval)t;
- (void)_setLocationInWindow:(CGPoint)p resetPrevious:(BOOL)r;
- (void)_setIsFirstTouchForView:(BOOL)b;
- (void)_setHidEvent:(Hid)e;
@end

static void after(double ms, dispatch_block_t b) {
  dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(ms * 1e6)), dispatch_get_main_queue(), b);
}

static void finger(UITouch *t, CGPoint p, BOOL down) {
  static HandFn hand;
  static FingerFn tip;
  static void (*set)(Hid, uint32_t, int);
  static void (*append)(Hid, Hid);
  if (!hand) {
    void *h = dlopen("/System/Library/Frameworks/IOKit.framework/IOKit", RTLD_NOW);
    hand = (HandFn)dlsym(h, "IOHIDEventCreateDigitizerEvent");
    tip = (FingerFn)dlsym(h, "IOHIDEventCreateDigitizerFingerEventWithQuality");
    set = (void (*)(Hid, uint32_t, int))dlsym(h, "IOHIDEventSetIntegerValue");
    append = (void (*)(Hid, Hid))dlsym(h, "IOHIDEventAppendEvent");
  }
  // (a hand's event, 3, with one finger's in it, in range and touching or not; both the screen's own)
  const uint32_t on_screen = 0xB0019;
  uint64_t now = mach_absolute_time();
  Hid h = hand(NULL, now, 3, 0, 0, 2, 0, 0, 0, 0, 0, 0, 0, 1, 0);
  Hid f = tip(NULL, now, 1, 2, 3, p.x, p.y, 0, 0, 0, 5, 5, 1, 1, 1, down, down, 0);
  set(h, on_screen, 1);
  set(f, on_screen, 1);
  append(h, f);
  [t _setLocationInWindow:p resetPrevious:down];
  [t setPhase:down ? UITouchPhaseBegan : UITouchPhaseEnded];
  [t setTimestamp:NSProcessInfo.processInfo.systemUptime];
  [t _setHidEvent:h];
  UIEvent *e = [UIApplication.sharedApplication _touchesEvent];
  [e _clearTouches];
  [e _setHIDEvent:h];
  [e _addTouch:t forDelayedDelivery:NO];
  [UIApplication.sharedApplication sendEvent:e];
  CFRelease(f);
  CFRelease(h);
}

// ---- the bars, as an app says them, and what the host tells of them ----

@protocol Bars
- (void)handleOverflowPick:(NSString *)ident;
@end
static UITabBarController *tabs(void) {
  for (UIScene *sc in UIApplication.sharedApplication.connectedScenes) {
    if (![sc isKindOfClass:UIWindowScene.class]) continue;
    for (UIWindow *w in ((UIWindowScene *)sc).windows)
      if ([w.rootViewController isKindOfClass:UITabBarController.class]) return (UITabBarController *)w.rootViewController;
  }
  return nil;
}
static NSMutableDictionary *item(NSString *ident) {
  return [@{@"id" : ident, @"title" : ident, @"icon" : @"M4 4H20V20H4Z"} mutableCopy];
}
static void say_bars(NSArray<NSDictionary *> *items, NSString *selected) {
  NSDictionary *b = @{@"groups" : @[ @{@"items" : items} ], @"selected" : selected, @"title" : @""};
  NSData *d = [NSJSONSerialization dataWithJSONObject:b options:NSJSONWritingSortedKeys error:NULL];
  mb_host_nav_bar(mstr([[NSString alloc] initWithData:d encoding:NSUTF8StringEncoding]));
}

API_AVAILABLE(ios(26.0))
static void press(NSString *ident) {
  UITabBarController *t = tabs();
  for (UITab *tab in t.tabs) {
    if (![tab.identifier isEqualToString:ident]) continue;
    UIWindow *w = t.view.window;
    CGRect r = [t.view convertRect:[tab frameInView:t.view] toView:w];
    CGPoint p = CGPointMake(CGRectGetMidX(r), CGRectGetMidY(r));
    UITouch *u = [UITouch new];
    [u setWindow:w];
    [u setView:[w hitTest:p withEvent:nil]];
    [u setTapCount:1];
    [u _setIsFirstTouchForView:YES];
    finger(u, p, YES);
    after(80, ^{ finger(u, p, NO); });
    return;
  }
  CHECK(0, "no tab %s", ident.UTF8String);
}

// (every `nav` told since the last look, as `id` or `id again`)
static NSMutableArray<NSString *> *told;
static void hear(void) {
  mb_host_post_take();
  for (;;) {
    NSString *channel = nstr(mb_host_post_next());
    if (!channel.length) return;
    NSData *d = [nstr(mb_host_post_json()) dataUsingEncoding:NSUTF8StringEncoding];
    if (![channel isEqualToString:@"system"]) continue;
    NSDictionary *m = [NSJSONSerialization JSONObjectWithData:d options:0 error:NULL];
    if (m[@"nav"]) [told addObject:[m[@"again"] isEqual:@YES] ? [m[@"nav"] stringByAppendingString:@" again"] : m[@"nav"]];
  }
}

// ---- the steps, one after another ----

static void finish(void) {
  fprintf(stderr, failed ? "TABAGAIN FAILED\n" : "TABAGAIN PASS\n");
  mb_host_exit(failed ? 1 : 0);
}

// (`steps`: what is done in words, the doing, and what the host is to tell of it)
static void step(NSArray *steps, NSUInteger i) {
  if (i >= steps.count) {
    finish();
    return;
  }
  hear();
  [told removeAllObjects];
  ((void (^)(void))steps[i][1])();
  after(900, ^{
    hear();
    const char *what = [steps[i][0] UTF8String];
    fprintf(stderr, "TABAGAIN %s: told [%s]\n", what, [told componentsJoinedByString:@", "].UTF8String);
    CHECK([told isEqual:steps[i][2]], "%s: to be told [%s]", what, [steps[i][2] componentsJoinedByString:@", "].UTF8String);
    step(steps, i + 1);
  });
}

API_AVAILABLE(ios(26.0))
static void run(void) {
  NSMutableDictionary *more = item(@"place/m");
  more[@"menu"] = @[ item(@"place/x"), item(@"place/y") ];
  NSArray *two = @[ item(@"place/a"), item(@"place/b"), item(@"menu/m") ];
  NSArray *slotted = @[ item(@"place/a"), item(@"place/b"), more ];
  NSArray *steps = @[
    @[ @"the bars said", ^{ say_bars(two, @"place/a"); }, @[] ],
    @[ @"the tab on screen pressed", ^{ press(@"place/a"); }, @[ @"place/a again" ] ],
    @[ @"pressed once more", ^{ press(@"place/a"); }, @[ @"place/a again" ] ],
    @[ @"another pressed", ^{ press(@"place/b"); }, @[ @"place/b" ] ],
    @[ @"the app goes there", ^{ say_bars(two, @"place/b"); }, @[] ],
    @[ @"that one pressed", ^{ press(@"place/b"); }, @[ @"place/b again" ] ],
    @[ @"the app goes back by itself", ^{ say_bars(two, @"place/a"); }, @[] ],
    @[ @"the app goes where no tab is", ^{ say_bars(two, @""); }, @[] ],
    @[ @"the tab still lit pressed", ^{ press(@"place/a"); }, @[ @"place/a" ] ],
    @[ @"what opens beside its tab pressed", ^{ press(@"menu/m"); }, @[ @"menu/m" ] ],
    @[ @"and once more", ^{ press(@"menu/m"); }, @[ @"menu/m" ] ],
    @[ @"an overflow slot", ^{ say_bars(slotted, @"place/a"); }, @[] ],
    @[ @"the tab on screen pressed beside it", ^{ press(@"place/a"); }, @[ @"place/a again" ] ],
    @[ @"a row chosen", ^{ [(id<Bars>)tabs() handleOverflowPick:@"place/x"]; }, @[ @"place/x" ] ],
    @[ @"the app goes to it", ^{ say_bars(slotted, @"place/x"); }, @[] ],
    @[ @"the same row chosen", ^{ [(id<Bars>)tabs() handleOverflowPick:@"place/x"]; }, @[ @"place/x again" ] ],
    @[ @"the slot pressed", ^{ press(@"__invar_more__"); }, @[] ],
  ];
  told = [NSMutableArray array];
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
  mb_host_run(mstr(@"tab again"), frame, on_pointer, on_wheel, on_key, on_text);
  return 0;
}
