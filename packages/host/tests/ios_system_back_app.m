// The system's back, end to end on a simulator (scripts/test-ios-system-back.sh): the real host (libinvar_host_ios.a) in
// a stand-in app, asked to go back from beside it as AssistiveTouch's Back asks (ios_system_back.h), with each thing an
// app can have on screen, and who took it: the app, told once by its back callback; the system, or the host for what of
// the system's it has up over the page, the app not told; none, where the app has nothing to go back from. The view the
// host has the system find is there only while nothing reads the app out: VoiceOver and Switch Control turned on and off
// as it runs. It takes no touch, says it responds to none, and nothing asks for it as the app draws or is typed in. No
// screenshot: the lines it prints are the evidence, `SYSBACK PASS` last as it exits 0.
#import <QuartzCore/QuartzCore.h>
#import <UIKit/UIKit.h>
#import <objc/runtime.h>
#include <stdio.h>
#include "apple.h"
#include "ios_system_back.h"
#include "moonbit.h"

void mb_host_run(moonbit_string_t title, mb_frame_fn frame, mb_pointer_fn pointer, mb_wheel_fn wheel, mb_key_fn key,
                 mb_text_fn text);
void mb_host_exit(int32_t code);
void mb_host_set_back(mb_back_fn f);
void mb_host_back_enabled(int32_t on);
void mb_host_request_frame(void);
int32_t mb_host_nav_bar(moonbit_string_t spec);
int32_t mb_host_post_take(void);
moonbit_string_t mb_host_post_next(void);
moonbit_string_t mb_host_post_json(void);
int32_t mb_host_view_open(int32_t kind, moonbit_string_t arg);
void mb_host_view_place(int32_t vid, double x, double y, double w, double h, double cx0, double cy0, double cx1,
                        double cy1, double r0, double r1, double r2, double r3, int32_t shown);
void mb_host_view_close(int32_t vid);
void mb_host_ime_action(int32_t kind);
void mb_host_set_ime(int32_t active, double x, double y, double w, double h, moonbit_string_t text, int32_t a,
                     int32_t b);
int32_t mb_host_share(moonbit_string_t text, moonbit_string_t name, moonbit_string_t mime, moonbit_bytes_t data);
void mb_host_a11y_tree(moonbit_string_t s);
int32_t mb_host_a11y_on(void);

static int failed;

#define CHECK(c, ...)                                                      \
  do {                                                                     \
    if (!(c)) {                                                            \
      fprintf(stderr, "SYSBACK FAIL %s:%d: %s: ", __FILE__, __LINE__, #c); \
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
static void after(double ms, dispatch_block_t b) {
  dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(ms * 1e6)), dispatch_get_main_queue(), b);
}

static int typed, points;
static void on_text(int32_t wid, int32_t kind, moonbit_string_t s, int32_t a, int32_t b) {
  (void)wid, (void)kind, (void)s, (void)a, (void)b;
  typed++;
}
static void on_key(int32_t wid, int32_t code, int32_t mods) { (void)wid, (void)code, (void)mods; }
static void on_pointer(int32_t wid, int32_t k, double x, double y, int32_t id) {
  (void)wid, (void)k, (void)x, (void)y, (void)id;
  points++;
}
static void on_wheel(int32_t wid, double a, double b, double c, double d, int32_t e) {
  (void)wid, (void)a, (void)b, (void)c, (void)d, (void)e;
}
// (what the host told the app to go back, since the last look: `app` each, one with no gesture, or `widget` and its number,
// one asked of a widget read out)
static NSMutableArray<NSString *> *backs;
static void on_back(int32_t wid, int32_t kind, double x, double progress, int32_t edge) {
  BOOL plain = wid == 0 && x == 0 && progress == 1;
  [backs addObject:plain && kind == 2 && edge == 0 ? @"app"
                   : plain && kind == 4            ? [NSString stringWithFormat:@"widget %d", edge]
                                                   : [NSString stringWithFormat:@"app %d %d %g %g %d", wid, kind, x, progress, edge]];
}

// ---- what is on screen ----

static UITabBarController *tabs(void) {
  for (UIScene *sc in UIApplication.sharedApplication.connectedScenes) {
    if (![sc isKindOfClass:UIWindowScene.class]) continue;
    for (UIWindow *w in ((UIWindowScene *)sc).windows)
      if ([w.rootViewController isKindOfClass:UITabBarController.class]) return (UITabBarController *)w.rootViewController;
  }
  return nil;
}
static UIViewController *app_controller(UIViewController *from) {
  if ([from isKindOfClass:NSClassFromString(@"MBController")]) return from;
  for (UIViewController *c in from.childViewControllers) {
    UIViewController *f = app_controller(c);
    if (f) return f;
  }
  return nil;
}
static UIView *view_of(NSString *kind) {
  for (UIView *v in app_controller(tabs()).view.subviews)
    if ([v isKindOfClass:NSClassFromString(kind)]) return v;
  return nil;
}
static UIView *spot(void) { return view_of(@"MBBackSpot"); }

static NSDictionary *item(NSString *ident) {
  return @{@"id" : ident, @"title" : ident, @"icon" : @"M4 4H20V20H4Z"};
}
static void bars(NSDictionary *more) {
  NSMutableDictionary *b =
      [@{@"groups" : @[ @{@"items" : @[ item(@"place/a"), item(@"place/b") ]} ], @"selected" : @"place/a", @"title" : @""} mutableCopy];
  [b addEntriesFromDictionary:more];
  NSData *d = [NSJSONSerialization dataWithJSONObject:b options:0 error:NULL];
  mb_host_nav_bar(mstr([[NSString alloc] initWithData:d encoding:NSUTF8StringEncoding]));
}

// The app's widgets told as a11y.pion tells them: a sheet that can be dismissed with a button in it, words alone, or
// nothing to read (a page that is a picture, or still loading).
static NSArray *widget(int n, NSString *role, NSString *flags, NSString *label, NSString *can, NSString *kids) {
  return @[ @"N", @(n), role, flags, @"10", @"100", @"200", @"60", label, @"", @"", @"", @"", @"", can, @(n), kids ];
}
static void tell(NSArray<NSArray *> *told) {
  NSMutableArray *lines = [NSMutableArray array];
  for (NSArray *f in [@[ @[ @"T", @"1", @"0" ] ] arrayByAddingObjectsFromArray:told])
    [lines addObject:[f componentsJoinedByString:@"\x1f"]];
  mb_host_a11y_tree(mstr([lines componentsJoinedByString:@"\n"]));
}
static void sheet(void) {
  tell(@[ widget(0, @"Window", @"", @"", @"", @"1"), widget(1, @"Dialog", @"m", @"sheet", @"x", @"2"),
          widget(2, @"Button", @"", @"in the sheet", @"a", @"") ]);
}
static void sheet_no_widget(void) {
  NSArray *dlg = @[ @"N", @(1), @"Dialog", @"m", @"10", @"100", @"200", @"60", @"sheet", @"", @"", @"", @"", @"", @"x", @(0), @"2" ];
  tell(@[ widget(0, @"Window", @"", @"", @"", @"1"), dlg, widget(2, @"Button", @"", @"in the sheet", @"a", @"") ]);
}
static void words(void) { tell(@[ widget(0, @"Window", @"", @"", @"", @"3"), widget(3, @"Text", @"", @"words", @"", @"") ]); }
static void nothing(void) { tell(@[ widget(0, @"Window", @"", @"", @"", @"") ]); }
static NSArray *told(void) { return view_of(@"MBView").accessibilityElements; }
static BOOL has_back;
static void set_back(mb_back_fn f) {
  has_back = f != NULL;
  mb_host_set_back(f);
}
// (what the host asked of a widget since this was last asked: `"<action> <id>"`)
static NSArray<NSString *> *asked_of_widgets(void) {
  NSMutableArray *out = [NSMutableArray array];
  mb_host_post_take();
  for (NSString *ch; (ch = mb_ns_from_string(mb_host_post_next())).length;) {
    NSData *d = [mb_ns_from_string(mb_host_post_json()) dataUsingEncoding:NSUTF8StringEncoding];
    if (![ch isEqualToString:@"a11y"]) continue;
    NSDictionary *j = [NSJSONSerialization JSONObjectWithData:d options:0 error:NULL];
    [out addObject:[NSString stringWithFormat:@"%@ %d", j[@"action"] ?: @"", [j[@"id"] intValue]]];
  }
  return out;
}

// ---- the looks, one after another ----

typedef void (^Then)(NSDictionary *said);
static NSMutableArray<NSArray *> *looks;
// `what` as `put` puts it there, `ms` for it to come, then back asked for from beside the app: who `took` it ("" none
// asked for). What more there is to see, `then`, given what was asked and all there was to ask.
// (`asks` what is asked for instead, for that look: an element pressed, or tapped twice, the first of them at what is
// named `first_of`)
static NSArray<NSString *> *asks;
static NSString *first_of;
static void twice(NSString *first) {
  asks = @[ @"--system-back", @"2" ];
  first_of = first;
}
static void look(NSString *what, dispatch_block_t put, double ms, NSString *took, Then then) {
  [looks addObject:@[ what, put ?: ^{}, @(ms), took, then ?: ^(NSDictionary *said) { (void)said; } ]];
}
static NSArray<NSString *> *labels(NSDictionary *said) { return [said[@"all"] valueForKey:@"label"]; }

static void finish(void) {
  fprintf(stderr, failed ? "SYSBACK FAILED\n" : "SYSBACK PASS\n");
  mb_host_exit(failed ? 1 : 0);
}
// (what a look waits for besides its time, 30 s at most: a process begun beside the app is slow to come on a loaded
// machine)
static BOOL (^there)(void);
static void once_there(int tries, dispatch_block_t then) {
  if (there && !there() && tries) return after(100, ^{ once_there(tries - 1, then); });
  there = nil;
  then();
}
// (what has to be so to a look's end, where the system may undo it meanwhile: put there and looked at again then, 3 times
// at most; two taps too, or a back after a row chosen, where a loaded machine had them further apart than a double tap's.
// Of two taps both have to be taken all the same. Not so the last time either, it failed: nothing is known of what it is for)
static BOOL (^still)(void);
static int again;
static void go(NSUInteger i) {
  if (i >= looks.count) return finish();
  NSArray *l = looks[i];
  NSString *what = l[0], *took = l[3];
  ((dispatch_block_t)l[1])();
  after([l[2] doubleValue], ^{ once_there(300, ^{
    [backs removeAllObjects];
    asked_of_widgets();
    NSArray *ask = asks ?: @[ @"--system-back" ];
    NSString *first = first_of;
    asks = nil;
    first_of = nil;
    Then done = ^(NSDictionary *said) {
      BOOL undone = still && !still(), late = [said[@"apart"] doubleValue] > 280;
      const char *why = undone ? "undone by the system meanwhile" : late ? "tapped too late" : NULL;
      still = nil;
      if (first && !undone)
        CHECK([said[@"first"][@"label"] hasPrefix:first] && [said[@"went"] intValue] == 2, "%s: not both taken, the first by %s: %s",
              what.UTF8String, first.UTF8String, [said description].UTF8String);
      if (why && again++ < 3) {
        fprintf(stderr, "SYSBACK %s: %s (%d ms), looked at again\n", what.UTF8String, why, [said[@"apart"] intValue]);
        return after(1500, ^{ go(i); });
      }
      CHECK(!why, "%s: %s each time (%d ms), nothing known of it", what.UTF8String, why, [said[@"apart"] intValue]);
      again = 0;
      if (took.length) {
        NSString *who = backs.count ? [backs componentsJoinedByString:@" + "] : [said[@"went"] boolValue] ? @"system" : @"none";
        fprintf(stderr, "SYSBACK %s: %s, asked of [%s] at %s", what.UTF8String, who.UTF8String,
                [said[@"asked"][@"label"] ?: @"" UTF8String], [said[@"asked"][@"frame"] ?: @"nowhere" UTF8String]);
        if ([said[@"apart"] intValue])
          fprintf(stderr, ", %d ms after [%s]\n", [said[@"apart"] intValue], [said[@"first"][@"label"] ?: @"" UTF8String]);
        else
          fprintf(stderr, ", %d tries, %d ms, %lu to ask\n", [said[@"tries"] intValue], [said[@"ms"] intValue], (unsigned long)[said[@"all"] count]);
        CHECK(!said[@"error"], "%s: %s", what.UTF8String, [said[@"error"] UTF8String]);
        CHECK([who isEqualToString:took], "%s: taken by %s, not %s", what.UTF8String, who.UTF8String, took.UTF8String);
        CHECK(!backs.count || [said[@"went"] boolValue], "%s: the system told it was not taken", what.UTF8String);
        if (has_back) {
          NSArray *asked = asked_of_widgets();
          CHECK(!asked.count, "%s: widget asked beside back callback: %s", what.UTF8String,
                [asked componentsJoinedByString:@", "].UTF8String);
        }
      }
      ((Then)l[4])(said);
      if (has_back) {
        NSArray *asked = asked_of_widgets();
        CHECK(!asked.count, "%s (after): widget asked beside back callback: %s", what.UTF8String,
              [asked componentsJoinedByString:@", "].UTF8String);
      }
      after(100, ^{ go(i + 1); });
    };
    if (took.length) sb_run(ask, done);
    else done(@{});
  }); });
}

// ---- how often the system asks for elements ----

static int spot_asked, view_asked;
static void count_asking(void) {
  Class c = NSClassFromString(@"MBBackSpot"), v = NSClassFromString(@"MBView");
  Method one = class_getInstanceMethod(c, @selector(isAccessibilityElement));
  BOOL (*was_one)(id, SEL) = (void *)method_getImplementation(one);
  method_setImplementation(one, imp_implementationWithBlock(^BOOL(id me) {
    spot_asked++;
    return was_one(me, @selector(isAccessibilityElement));
  }));
  Method all = class_getInstanceMethod(v, @selector(accessibilityElements));
  id (*was_all)(id, SEL) = (void *)method_getImplementation(all);
  method_setImplementation(all, imp_implementationWithBlock(^id(id me) {
    view_asked++;
    return was_all(me, @selector(accessibilityElements));
  }));
}

// (a menu of the system's up over the page, and for as long as it takes to come: what a look waits for that opens one)
static BOOL (^menu_shown(void))(void) {
  __block double up = 0;
  return ^{
    if (!up && app_controller(tabs()).presentedViewController) up = CACurrentMediaTime();
    return (BOOL)(up && CACurrentMediaTime() - up > 0.8);
  };
}

static UIAlertController *alert(void) {
  UIAlertController *a = [UIAlertController alertControllerWithTitle:@"alert" message:@"words" preferredStyle:UIAlertControllerStyleAlert];
  [a addAction:[UIAlertAction actionWithTitle:@"Cancel" style:UIAlertActionStyleCancel handler:nil]];
  return a;
}

@protocol Overflow
- (void)openOverflowFromTab;
- (BOOL)overflowMenuActive;
@end

static int drawn, frames_left;
static void run(void) {
  UIViewController *app = app_controller(tabs());
  static int32_t page;
  set_back(on_back);
  mb_host_back_enabled(1);

  // (a simulator of its own, where nothing turned accessibility on yet: as a person's first press of it is)
  look(@"a page alone", nil, 0, @"app", ^(NSDictionary *said) {
    CHECK(![said[@"was_on"] boolValue], "the first press turns accessibility on");
    CHECK([said[@"asked"] isEqual:(@{@"label" : @"", @"frame" : @"0 0 1 1", @"responds" : @NO})], "the host's own view: %s",
          [said[@"asked"] description].UTF8String);
    CHECK(!mb_host_a11y_on(), "nothing reads the app out for it");
  });
  look(@"nothing to go back from", ^{ mb_host_back_enabled(0); }, 0, @"none", ^(NSDictionary *said) { mb_host_back_enabled(1); });
  look(@"the system's tab bar", ^{ bars(@{}); }, 1200, @"app", ^(NSDictionary *said) {
    CHECK([labels(said) containsObject:@"place/a"] && [labels(said) containsObject:@"place/b"], "its tabs still there to ask: %s",
          [labels(said) componentsJoinedByString:@", "].UTF8String);
  });
  look(@"the bar put away", ^{ bars(@{@"bare" : @YES, @"title" : @"x"}); }, 1200, @"app", nil);
  look(@"buttons at the top", ^{
    bars(@{@"bare" : @YES, @"groups" : @[ @{@"items" : @[ item(@"place/a") ]}, @{@"foldable" : @YES, @"items" : @[ item(@"page/more") ]} ]});
  }, 1200, @"app", ^(NSDictionary *said) {
    CHECK([labels(said) containsObject:@"page/more"], "the button still there to ask: %s", [labels(said) componentsJoinedByString:@", "].UTF8String);
  });
  look(@"a button over the page", ^{
    bars(@{@"floating" : @[ @{@"item" : item(@"float/a"), @"x" : @20, @"y" : @400, @"w" : @60, @"h" : @60} ]});
  }, 1200, @"app", ^(NSDictionary *said) {
    CHECK([labels(said) containsObject:@"float/a"], "still there to ask: %s", [labels(said) componentsJoinedByString:@", "].UTF8String);
    bars(@{});
  });
  look(@"a web page", ^{
    CGSize s = app.view.bounds.size;
    page = mb_host_view_open(2, mstr(@"<h1>page</h1><button>press</button>"));
    mb_host_view_place(page, 0, 0, s.width, s.height, 0, 0, s.width, s.height, 0, 0, 0, 0, 1);
  }, 2000, @"app", ^(NSDictionary *said) { mb_host_view_close(page); });
  look(@"a field typed in", ^{
    mb_host_ime_action(0);
    mb_host_set_ime(1, 20, 120, 2, 22, mstr(@"words"), 5, 5);
  }, 1500, @"app", nil);

  // Nothing asks for the view or the app's widgets as it draws, a finger moves on it and it is typed in, accessibility
  // on since the first press. (With the field above still typed in.)
  look(@"drawing, a finger, typing", ^{
    count_asking();
    frames_left = 60;
    drawn = typed = 0;
    mb_host_request_frame();
    UIView *v = view_of(@"MBView");
    for (int i = 0; i < 20; i++) after(i * 40, ^{ [(id<UIKeyInput>)v insertText:@"a"]; });
  }, 2000, @"", ^(NSDictionary *said) {
    fprintf(stderr, "SYSBACK %d frames, %d typed: the view asked for %d times, the app's widgets %d\n", drawn, typed, spot_asked, view_asked);
    CHECK(drawn >= 60 && typed >= 20, "drawn %d, typed %d", drawn, typed);
    CHECK(spot_asked == 0 && view_asked == 0, "asked for %d and %d times", spot_asked, view_asked);
    mb_host_set_ime(0, 0, 0, 0, 0, mstr(@""), 0, 0);
  });
  look(@"a touch", nil, 600, @"", ^(NSDictionary *said) {
    UIWindow *w = app.view.window;
    UIView *s = spot();
    int differ = 0, seen = 0;
    for (double y = 0.5; y < w.bounds.size.height; y += y < 4 ? 0.5 : 20)
      for (double x = 0.5; x < w.bounds.size.width; x += x < 4 ? 0.5 : 20) {
        s.hidden = NO;
        UIView *with = [w hitTest:CGPointMake(x, y) withEvent:nil];
        s.hidden = YES;
        differ += with != [w hitTest:CGPointMake(x, y) withEvent:nil];
        seen++;
      }
    s.hidden = NO;
    CHECK(s && seen > 500 && differ == 0, "%d of %d places touched differ for the view", differ, seen);
  });

  // What is up over the page goes first, and the page stays.
  look(@"the system's alert", ^{ [app presentViewController:alert() animated:NO completion:nil]; }, 600, @"system", nil);
  look(@"the alert gone", nil, 900, @"app", ^(NSDictionary *said) { CHECK(!app.presentedViewController, "closed by the back before"); });
  look(@"back twice, an alert up", ^{
    UIAlertController *a = alert();
    [backs removeAllObjects];
    [tabs() presentViewController:a animated:NO completion:^{
      CHECK(![app accessibilityPerformEscape] && !backs.count, "under an alert: not the page's");
      [a dismissViewControllerAnimated:YES completion:nil];
      after(50, ^{ CHECK(a.isBeingDismissed && [app accessibilityPerformEscape] && !backs.count, "one more as it closes: that same back's"); });
    }];
  }, 1500, @"app", nil);
  look(@"the share sheet", ^{ mb_host_share(mstr(@"words"), mstr(@""), mstr(@""), moonbit_make_bytes(0, 0)); }, 2500, @"system", nil);
  look(@"the sheet gone", nil, 1500, @"app", ^(NSDictionary *said) { CHECK(!app.presentedViewController, "closed by the back before"); });
  // (what else leaves the window took no back: the next is the app's at once)
  look(@"views of the app's over the page go, and an alert under one", ^{
    __block BOOL looked = NO;
    there = ^{ return looked; };
    UIView *line = [[UIView alloc] initWithFrame:CGRectMake(60, 110, 200, 1)], *toast = [[UIView alloc] initWithFrame:CGRectMake(60, 120, 200, 25)];
    void (^at_once)(const char *) = ^(const char *what) {
      [backs removeAllObjects];
      CHECK([app accessibilityPerformEscape] && [backs isEqual:@[ @"app" ]], "%s: not the app's", what);
      mb_host_back_enabled(0);
      CHECK(![app accessibilityPerformEscape] && backs.count == 1, "%s, nothing to go back from: taken", what);
      mb_host_back_enabled(1);
    };
    [app.view.window addSubview:line];
    [app.view.window addSubview:toast];
    after(300, ^{
      [line removeFromSuperview];
      [toast removeFromSuperview];
      at_once("two views gone");
      UIAlertController *a = alert();
      [tabs() presentViewController:a animated:NO completion:^{
        [app.view.window addSubview:toast];
        [a dismissViewControllerAnimated:YES completion:^{
          at_once("an alert gone");
          [toast removeFromSuperview];
          looked = YES;
        }];
      }];
    });
  }, 900, @"app", nil);
  // (a menu of the system's, opened as a finger's tap on its button opens it, shuts by itself for the first tap of two,
  // the app not told; the second finds the page, the menu fading over it yet)
  NSMutableDictionary *opens = [item(@"page/more") mutableCopy];
  opens[@"menu"] = @[ item(@"row/a"), item(@"row/b") ];
  NSDictionary *floats = @{@"floating" : @[ @{@"item" : opens, @"x" : @20, @"y" : @400, @"w" : @60, @"h" : @60} ]};
  if (@available(iOS 26.0, *)) {
    NSMutableArray *many = [NSMutableArray array];
    for (int i = 0; i < 8; i++) [many addObject:item([NSString stringWithFormat:@"row/%d", i])];
    NSDictionary *place = @{@"items" : @[ item(@"place/a") ]};
    NSArray *menus = @[
      @[ @"a floating button's menu", @"page/more", floats, @"row/b" ],
      @[ @"a top button's menu", @"page/more", @{@"bare" : @YES, @"groups" : @[ place, @{@"foldable" : @YES, @"items" : @[ opens ]} ]}, @"row/b" ],
      @[ @"the menu of the top's own", @"More", @{@"bare" : @YES, @"groups" : @[ place, @{@"foldable" : @YES, @"items" : many} ]}, @"row/7" ],
    ];
    for (NSArray *m in menus) {
      dispatch_block_t open = ^{
        there = menu_shown();
        bars(m[2]);
        after(1200, ^{ sb_run(@[ @"--system-press", m[1] ], ^(NSDictionary *said) {
          CHECK([said[@"went"] boolValue], "%s to open: %s", [m[1] UTF8String], [said description].UTF8String);
        }); });
      };
      look([m[0] stringByAppendingString:@", back tapped twice"], ^{
        open();
        twice(@"row/");
      }, 1300, @"system", nil);
      look(@"that menu gone", nil, 1500, @"app", nil);
      // (shut by a row chosen it is no back's: one right after goes to the page)
      look([m[0] stringByAppendingString:@", a row chosen, then back"], ^{
        open();
        asks = @[ @"--system-choose", m[3], @"100" ];
      }, 1300, @"app", ^(NSDictionary *said) {
        CHECK([said[@"chosen"] boolValue], "%s to choose: %s", [m[3] UTF8String], [said description].UTF8String);
      });
    }
  }
  if (@available(iOS 26.0, *)) {
    id<Overflow> bar = (id<Overflow>)tabs();
    look(@"the bar's menu open", ^{
      NSMutableDictionary *more = [item(@"place/m") mutableCopy];
      more[@"menu"] = @[ item(@"place/x"), item(@"place/y") ];
      bars(@{@"groups" : @[ @{@"items" : @[ item(@"place/a"), item(@"place/b"), more ]} ]});
      after(1000, ^{ [bar openOverflowFromTab]; });
    }, 2200, @"system", nil);
    look(@"the menu gone", nil, 1200, @"app", ^(NSDictionary *said) { CHECK(!bar.overflowMenuActive, "closed by the back before"); });
    look(@"back twice, the menu open", ^{ [bar openOverflowFromTab]; }, 1200, @"", ^(NSDictionary *said) {
      CHECK(bar.overflowMenuActive, "open");
      CHECK([app accessibilityPerformEscape] && bar.overflowMenuActive && !backs.count, "the menu closes");
      CHECK([app accessibilityPerformEscape] && !backs.count, "one more as it closes: that same back's");
    });
    look(@"the menu gone again", nil, 1200, @"app", nil);
  }

  // VoiceOver's and Switch Control's: the app's own widgets, while either runs, whenever it was turned on.
  // (the tab bar put away: its tabs would be asked first)
  look(@"widgets told, nothing reading them now", ^{
    bars(@{@"bare" : @YES, @"title" : @""});
    sheet();
  }, 1200, @"app", ^(NSDictionary *said) { CHECK(![labels(said) containsObject:@"in the sheet"], "not there to ask"); });
  for (NSString *reader in @[ @"VoiceOverTouch", @"AssistiveTouchScanner" ]) {
    // (turned from beside the app: looked at once that is done and the app is told. The first time each is turned on,
    // the system asks in an alert of its own whether one is sure. VoiceOver's, which nobody answers, may still be up as
    // Switch Control comes: the system puts it away and turns Switch Control off again. Then it is turned on once more)
    void (^turn)(BOOL) = ^(BOOL on) {
      __block BOOL turned = NO;
      BOOL (^so)(void) = ^{ return (BOOL)((UIAccessibilityIsVoiceOverRunning() || UIAccessibilityIsSwitchControlRunning()) == on); };
      there = ^{ return (BOOL)(turned && so()); };
      still = so;
      sb_run(@[ @"--system-turn", reader, on ? @"1" : @"0" ], ^(NSDictionary *said) {
        CHECK(said[@"on"] && [said[@"on"] boolValue] == on, "%s to be %d: %s", reader.UTF8String, on, [said description].UTF8String);
        turned = YES;
      });
    };
    look([reader stringByAppendingString:@" turned on"], ^{ turn(YES); }, 2500, @"widget 1", ^(NSDictionary *said) {
      CHECK(mb_host_a11y_on() && !spot().isAccessibilityElement, "read out, the view no element");
      CHECK([said[@"asked"][@"label"] isEqual:@"in the sheet"], "the app's own asked: %s", [said[@"asked"] description].UTF8String);
      // (what one tap does may have the next ask another: a page's back opens the sheet, which the next two are asked of. The
      // app is told of each, at once and in their order: which of them is the last one said again is its alone to say)
      [backs removeAllObjects];
      asked_of_widgets();
      words();
      BOOL took = [app accessibilityPerformEscape];
      sheet();
      for (int i = 0; i < 2; i++) {
        usleep(170000);
        took = [told().firstObject accessibilityPerformEscape] && took;
      }
      NSArray *direct_asked = asked_of_widgets();
      CHECK(took && [backs isEqual:(@[ @"app", @"widget 1", @"widget 1" ])] && !direct_asked.count,
            "told of %s, a11y: %s", [backs componentsJoinedByString:@" + "].UTF8String,
            [direct_asked componentsJoinedByString:@", "].UTF8String);
    });
    // (a menu over the sheet shuts by itself for the first tap of two; the second finds the sheet read out under it, which
    // is not asked to go for it. Of two once that is over the app is told both)
    if (@available(iOS 26.0, *)) {
      look([reader stringByAppendingString:@": a menu over the sheet, back tapped twice"], ^{
        turn(YES);
        BOOL (^reads)(void) = there, (^shown)(void) = menu_shown();
        there = ^{ return (BOOL)(reads() && shown()); };
        twice(@"row/");
        bars(floats);
        after(1200, ^{
          for (UIButton *b in view_of(@"MBView").subviews)
            if ([b.accessibilityIdentifier isEqual:@"page/more"]) [b performPrimaryAction];
        });
      }, 1300, @"system", ^(NSDictionary *said) {
        CHECK([said[@"asked"][@"label"] isEqual:@"in the sheet"], "the sheet not asked: %s", [said[@"asked"] description].UTF8String);
      });
      look([reader stringByAppendingString:@": that menu gone, back tapped twice"], ^{
        turn(YES);
        twice(@"in the sheet");
      }, 1500, @"widget 1 + widget 1", ^(NSDictionary *said) { bars(@{@"bare" : @YES, @"title" : @""}); });
    }
    // (nor as the system's alert over it is closing: nothing is asked of it then but here)
    look([reader stringByAppendingString:@": an alert over the sheet closing"], ^{
      __block BOOL looked = NO;
      turn(YES);
      BOOL (^reads)(void) = there;
      there = ^{ return (BOOL)(reads() && looked); };
      UIAlertController *a = alert();
      after(400, ^{ [tabs() presentViewController:a animated:NO completion:^{
        [a dismissViewControllerAnimated:YES completion:^{ looked = YES; }];
        after(50, ^{
          [backs removeAllObjects];
          asked_of_widgets();
          CHECK(a.isBeingDismissed && [told().firstObject accessibilityPerformEscape] && !backs.count && !asked_of_widgets().count,
                "the sheet told to go too");
        });
      }]; });
    }, 500, @"widget 1", nil);
    // (an app that takes no back is asked of its widget as for any other action of it, once for two taps)
    look([reader stringByAppendingString:@": an app that takes no back, tapped twice"], ^{
      turn(YES);
      set_back(NULL);
      twice(@"in the sheet");
    }, 500, @"system", ^(NSDictionary *said) {
      set_back(on_back);
      NSArray *asked = asked_of_widgets();
      CHECK([asked isEqual:@[ @"dismiss 1" ]], "the sheet told to go, once (id 1): %s", [asked componentsJoinedByString:@", "].UTF8String);
    });
    // (a legacy dismissable dialog with widget id 0: consumed without delivering kind 4 or a message, and without
    // falling through to page back)
    look([reader stringByAppendingString:@": a sheet with widget 0"], ^{
      turn(YES);
      sheet_no_widget();
    }, 300, @"system", ^(NSDictionary *said) {
      CHECK([said[@"asked"][@"label"] isEqual:@"in the sheet"], "the sheet asked: %s", [said[@"asked"] description].UTF8String);
      CHECK(!asked_of_widgets().count, "no dismiss message for widget 0");
      sheet();
    });
    look([reader stringByAppendingString:@": words alone"], ^{
      turn(YES);
      words();
    }, 300, @"app", ^(NSDictionary *said) {
      CHECK([said[@"asked"][@"label"] isEqual:@"words"], "the app's own asked: %s", [said[@"asked"] description].UTF8String);
    });
    look([reader stringByAppendingString:@": nothing to read"], ^{
      turn(YES);
      nothing();
    }, 300, @"app", ^(NSDictionary *said) {
      CHECK([labels(said) isEqual:@[ @"Back" ]] && [said[@"asked"][@"responds"] boolValue], "a way back alone there: %s", [said description].UTF8String);
      mb_host_back_enabled(0);
      CHECK(!told().count, "none where there is nothing to go back from");
      mb_host_back_enabled(1);
    });
    look([reader stringByAppendingString:@": that way back pressed"], ^{
      turn(YES);
      asks = @[ @"--system-press", @"Back" ];
    }, 300, @"app", ^(NSDictionary *said) {
      words();
      CHECK([[told() valueForKey:@"accessibilityLabel"] isEqual:@[ @"words" ]], "none once there is something to read");
      sheet();
    });
    look([reader stringByAppendingString:@" turned off"], ^{ turn(NO); }, 2500, @"app", ^(NSDictionary *said) {
      CHECK(!mb_host_a11y_on() && spot().isAccessibilityElement, "not read out, the view there again");
      CHECK([said[@"asked"][@"label"] isEqual:@""] && ![labels(said) containsObject:@"in the sheet"], "the view asked: %s", [said[@"asked"] description].UTF8String);
    });
  }
  go(0);
}

static void frame(int32_t wid, double w, double h, double scale, double at) {
  (void)wid, (void)w, (void)h, (void)scale, (void)at;
  static int frames;
  drawn++;
  if (frames_left > 0) {
    frames_left--;
    mb_host_request_frame();
  }
  if (frames++ > 0) return;
  after(1000, ^{
    CHECK(tabs() && app_controller(tabs()) && spot(), "the app's window up");
    if (failed) finish();
    else run();
  });
}

int main(void) {
  backs = [NSMutableArray array];
  looks = [NSMutableArray array];
  mb_host_run(mstr(@"system back"), frame, on_pointer, on_wheel, on_key, on_text);
  return 0;
}
