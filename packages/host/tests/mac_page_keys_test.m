// The app's window-wide keys over a web page with the keyboard (native/mac_page_keys.h): a real WKWebView in the
// host's own windows, keys sent through [NSApp sendEvent:] as the system's come, who has each one first and how often.
//
//   cc -Wall -Werror -Wno-deprecated-declarations -mmacosx-version-min=13.0 -fobjc-arc \
//     -Ipackages/host/compat -Ipackages/host/native packages/host/tests/mac_page_keys_test.m \
//     -framework Cocoa -framework WebKit -framework QuartzCore -framework Metal -framework UserNotifications \
//     -framework Security -o target/mac_page_keys_test && target/mac_page_keys_test
#import <Cocoa/Cocoa.h>
#import <WebKit/WebKit.h>

#include "mac_app.m"
#include "mac_app_stubs.h"
#include "mac_page_silent.h"

static int g_failed;
#define CHECK_SAID(want)                                                                           \
  do {                                                                                             \
    NSString *want_ = (want), *got_ = [said componentsJoinedByString:@" "];                        \
    if (![got_ isEqualToString:want_]) {                                                           \
      fprintf(stderr, "%s:%d: failed: \"%s\", not \"%s\"\n", __FILE__, __LINE__, got_.UTF8String,  \
              want_.UTF8String);                                                                   \
      g_failed = 1;                                                                                \
    }                                                                                              \
  } while (0)
#define CHECK(c)                                                      \
  do {                                                                \
    if (!(c)) {                                                       \
      fprintf(stderr, "%s:%d: failed: %s\n", __FILE__, __LINE__, #c); \
      g_failed = 1;                                                   \
    }                                                                 \
  } while (0)

// What happened to a key, in order: `app<wid>:code/mods` the app asked of it, `page:key` and `page-up:key` the page
// hearing it, `canvas:code/mods` the canvas (`+` after it: told the app was asked already), `item` a menu item's action.
static NSMutableArray<NSString *> *said;
static BOOL app_takes;
static BOOL app_wants_left;  // (set_window_key_left_handler set: `left<wid>:code/mods`, which it never leaves)
static NSView *app_focuses;  // (given the keyboard as the app is asked)

static int32_t app_asked(int32_t wid, int32_t code, int32_t mods) {
  int32_t clean = mods & ~MB_KEY_REPEAT;
  const char *rep = (mods & MB_KEY_REPEAT) ? "r" : "";
  if (clean & MB_KEY_LEFT_OVER) {
    if (code && app_wants_left)
      [said addObject:[NSString stringWithFormat:@"left%d:%d/%d%s", wid, code, clean & ~MB_KEY_LEFT_OVER, rep]];
    return app_wants_left;
  }
  [said addObject:[NSString stringWithFormat:@"app%d:%d/%d%s", wid, code, clean, rep]];
  if (app_focuses) [app_focuses.window makeFirstResponder:app_focuses];
  return app_takes;
}
static void canvas_key(int32_t wid, int32_t code, int32_t mods) {
  (void)wid;
  [said addObject:[NSString stringWithFormat:@"canvas:%d/%d%s", code, mods & 0xFFFF, mods & MB_KEY_OFFERED ? "+" : ""]];
}
static void nothing_typed(int32_t wid, int32_t kind, moonbit_string_t s, int32_t a, int32_t b) {
  (void)wid, (void)kind, (void)a, (void)b;
  if (s) moonbit_decref(s);
}
// (on an unlocked screen the windows' display links run, and draw)
static void nothing_drawn(int32_t wid, double w, double h, double scale, double t) {
  (void)wid, (void)w, (void)h, (void)scale, (void)t;
}

@interface KeysHeard : NSObject <WKScriptMessageHandler>
@end
@implementation KeysHeard
- (void)userContentController:(WKUserContentController *)c didReceiveScriptMessage:(WKScriptMessage *)m {
  (void)c;
  [said addObject:m.body];
}
- (void)item:(id)sender {
  (void)sender;
  [said addObject:@"item"];
}
@end

// A session with its screen locked gives no app a key window: one is stood in for then, so AppKit routes keys as it
// does to a real one. (On an unlocked screen, as CI's, nothing here is put on.)
static NSWindow *stand_in;
@interface KeysApp : NSApplication
@end
@implementation KeysApp
- (NSWindow *)keyWindow { return stand_in ?: [super keyWindow]; }
@end
@interface NSWindow (KeysAsked)  // (AppKit's own: whether its routing asks this window for a key)
- (BOOL)_containedMenusAreEligibleForKeyEquivalents;
@end
#define STAND_IN_KEY                                                                                    \
  -(BOOL)isKeyWindow { return stand_in ? stand_in == self : [super isKeyWindow]; }                      \
  -(BOOL)_containedMenusAreEligibleForKeyEquivalents {                                                  \
    return stand_in ? stand_in == self : [super _containedMenusAreEligibleForKeyEquivalents];           \
  }
@interface KeysWindow : MBWindow
@end
@implementation KeysWindow
STAND_IN_KEY
@end
@interface KeysPanel : MBPanel
@end
@implementation KeysPanel
STAND_IN_KEY
@end
@interface PlainHostWindow : NSWindow
@end
@implementation PlainHostWindow
STAND_IN_KEY
@end

static BOOL pump_until(double max_s, BOOL (^done)(void)) {
  for (CFTimeInterval end = CACurrentMediaTime() + max_s; !done();) {
    if (CACurrentMediaTime() > end) return NO;
    NSEvent *e = [NSApp nextEventMatchingMask:NSEventMaskAny
                                    untilDate:[NSDate dateWithTimeIntervalSinceNow:0.005]
                                       inMode:NSDefaultRunLoopMode
                                      dequeue:YES];
    if (e) [NSApp sendEvent:e];
  }
  return YES;
}
static NSMapTable<WKWebView *, NSNumber *> *page_timeout_streak;
static NSHashTable<WKWebView *> *dead_pages;
static BOOL page_is_dead(WKWebView *page) {
  return page && dead_pages && [dead_pages containsObject:page];
}
static void mark_page_dead(WKWebView *page, const char *why) {
  if (!page) return;
  if (!dead_pages) dead_pages = [NSHashTable weakObjectsHashTable];
  if ([dead_pages containsObject:page]) return;
  [dead_pages addObject:page];
  g_failed = 1;
  fprintf(stderr, "mac_page_keys_test: page %p marked dead (%s); aborting remaining checks for this page\n",
          (__bridge void *)page, why);
  fflush(stderr);
}
// Runs `js` in the page: back once it has, so once the page has had every key sent before.
static id page_run(WKWebView *page, NSString *js) {
  if (page_is_dead(page)) return nil;
  __block BOOL done = NO;
  __block id got = nil;
  [page evaluateJavaScript:[js stringByAppendingString:@";0"]
         completionHandler:^(id r, NSError *e) {
           (void)e;
           got = r;
           done = YES;
         }];
  BOOL ran = pump_until(10, ^BOOL { return done; });
  if (!page_timeout_streak) page_timeout_streak = [NSMapTable weakToStrongObjectsMapTable];
  if (ran) {
    [page_timeout_streak setObject:@0 forKey:page];
    return got;
  }
  int streak = [page_timeout_streak objectForKey:page].intValue + 1;
  [page_timeout_streak setObject:@(streak) forKey:page];
  char what[160];
  snprintf(what, sizeof what, "%s, 10 s (streak %d, the page at x %.0f, %s)", js.UTF8String, streak,
           [page convertPoint:NSZeroPoint toView:nil].x, page.loading ? "loading" : "loaded");
  page_silent(page, what);
  CHECK(ran);
  if (streak >= 2) mark_page_dead(page, "2 consecutive page_run timeouts");
  return got;
}
static void make_key(NSWindow *w) {
  [w makeKeyAndOrderFront:nil];
  [NSApp activateIgnoringOtherApps:YES];
  if (!stand_in && pump_until(2, ^BOOL { return w.isKeyWindow && NSApp.isActive; })) return;
  stand_in = w;
  Ivar key = class_getInstanceVariable(NSApplication.class, "_keyWindow");
  if (key) object_setIvar(NSApp, key, w);
}

typedef struct {
  unsigned short kc;
  NSString *__unsafe_unretained chars;
  NSEventModifierFlags held;
} Key;
#define CMD NSEventModifierFlagCommand
#define CTRL NSEventModifierFlagControl
#define ALT NSEventModifierFlagOption
#define SHIFT NSEventModifierFlagShift
#define FN NSEventModifierFlagFunction
static const Key CMD_T = {17, @"t", CMD}, CMD_W = {13, @"w", CMD}, CTRL_T = {17, @"t", CTRL};
static const Key ESC = {53, @"\x1b", 0}, LEFT = {123, @"\uF702", FN};

// The key pressed and let go in window `w`, through the app; then all the page and what it leaves make of it.
static void press_as(NSWindow *w, WKWebView *page, Key k, BOOL repeat) {
  for (int up = 0; up < 2; up++) {
    if (up && (k.held & CMD)) break;  // (AppKit keeps the release of a key with ⌘ held to itself)
    NSEvent *e = [NSEvent keyEventWithType:up ? NSEventTypeKeyUp : NSEventTypeKeyDown
                                  location:NSZeroPoint
                             modifierFlags:k.held
                                 timestamp:NSProcessInfo.processInfo.systemUptime
                              windowNumber:w.windowNumber
                                   context:nil
                                characters:k.chars
               charactersIgnoringModifiers:k.chars
                                 isARepeat:!up && repeat
                                   keyCode:k.kc];
    [NSApp sendEvent:e];
    // (what the page leaves WebKit has sent on by the time a script run after it answers)
    if (page) page_run(page, @"1");
  }
}
// `keys` sent to window `w` with it the key one from the first to the last. Another program may come to the front at any
// wait (CI runs the tests side by side, some with windows): a window that is not the key one is asked about nothing, so
// all of it is done over, from the focus there was and with nothing kept of a key. Every key goes by here, and what was
// made of them is checked after.
static int key_lost;
static void with_front(NSWindow *w, void (^keys)(void)) {
  NSResponder *had = w.firstResponder;
  for (int tries = 0; tries < 10; tries++) {
    if (tries) {
      mac_held_release_all(win_slot_of(0));
      [mac_page_taken removeAllIndexes];
      mac_page_refused = NO;
    }
    if (w.firstResponder != had) [w makeFirstResponder:had];
    if (!stand_in && !(w.isKeyWindow && NSApp.isActive)) make_key(w);
    int lost = key_lost;
    [said removeAllObjects];
    keys();
    if (stand_in || (key_lost == lost && w.isKeyWindow && NSApp.isActive)) return;
    fprintf(stderr, "mac_page_keys_test: another program came to the front: pressed over\n");
    fflush(stderr);
  }
}
// Pressed, `times` its repeats counted.
static void press_times(NSWindow *w, WKWebView *page, Key k, int times) {
  with_front(w, ^{
    for (int i = 0; i < times; i++) press_as(w, page, k, i > 0);
  });
}
static void press(NSWindow *w, WKWebView *page, Key k) { press_times(w, page, k, 1); }

static NSWindow *window_open(Class of, int wid, NSString *html, KeysHeard *heard, WKWebView **page_out) {
  NSWindow *w = [[of alloc] initWithContentRect:NSMakeRect(80 + wid * 60, 80, 360, 240)
                                      styleMask:NSWindowStyleMaskTitled
                                        backing:NSBackingStoreBuffered
                                          defer:NO];
  w.releasedWhenClosed = NO;
  win_making = wid;
  MBView *v = [[MBView alloc] initWithFrame:NSMakeRect(0, 0, 360, 240)];
  win_making = 0;
  v.wid = wid;
  w.contentView = v;
  MBWinSlot *slot = [MBWinSlot new];
  slot.wid = wid;
  slot.win = w;
  slot.view = v;
  win_slot_set(wid, slot);
  WKWebViewConfiguration *c = [WKWebViewConfiguration new];
  [c.userContentController addScriptMessageHandler:heard name:@"k"];
  WKWebView *page = [[WKWebView alloc] initWithFrame:v.bounds configuration:c];
  [v addSubview:page];
  [page loadHTMLString:html baseURL:nil];
  BOOL loaded = pump_until(20, ^BOOL { return !page.loading; });
  if (!loaded) {
    page_silent(page, "initial load, 20 s");
    mark_page_dead(page, "initial load timed out");
  }
  CHECK(loaded);
  *page_out = page;
  return w;
}

// ---- the keys as the keyboard has them (native/mac_key_physical.h) ----
// `+` a key down, `-` up, then its place, `/` the modifiers, `:` what it types, `=` what it types with nothing held;
// `again`, `composing`, `made-up`; `all-up`.
static void physical_said(int32_t wid, int32_t flags, int32_t scan, int32_t native, int32_t mods, int32_t plain, int32_t ch) {
  CHECK((flags & 0xF00) == MB_KEY_PHYS_MAC && win_active == wid);
  if (flags & MB_KEY_PHYS_ALL_UP) {
    [said addObject:@"all-up"];
    return;
  }
  CHECK(native == scan || ((native == 10 || native == 50) && scan == 60 - native));
  NSMutableString *s = [NSMutableString stringWithFormat:@"%s%d/%d", flags & MB_KEY_PHYS_DOWN ? "+" : "-", native, mods];
  if (ch == MB_KEY_PHYS_DEAD) [s appendString:@":dead"];
  else if (ch) [s appendFormat:@":%C", (unichar)ch];
  if (plain) [s appendFormat:@"=%C", (unichar)plain];
  if (flags & MB_KEY_PHYS_REPEAT) [s appendString:@"again"];
  if (flags & MB_KEY_PHYS_COMPOSING) [s appendString:@"composing"];
  if (flags & MB_KEY_PHYS_MADE_UP) [s appendString:@"made-up"];
  [said addObject:s];
}
static void outside_said(int32_t kind, int32_t a, int32_t b) {
  if (kind == MB_OUTSIDE_KEY_UP) [said addObject:[NSString stringWithFormat:@"up:%d/%d", a, b]];
}
static void key_send(NSWindow *w, NSEventType t, unsigned short kc, NSString *chars, NSString *bare, NSUInteger held, BOOL again) {
  BOOL flags = t == NSEventTypeFlagsChanged;
  [NSApp sendEvent:[NSEvent keyEventWithType:t location:NSZeroPoint modifierFlags:held
                                   timestamp:NSProcessInfo.processInfo.systemUptime windowNumber:w.windowNumber context:nil
                                  characters:flags ? @"" : chars charactersIgnoringModifiers:flags ? @"" : bare
                                   isARepeat:again keyCode:kc]];
}
// Whether what is typed comes to window `w`: the system gives it to the program it has in front.
static BOOL system_front(NSWindow *w) {
  return w.isKeyWindow && NSApp.isActive &&
         NSWorkspace.sharedWorkspace.frontmostApplication.processIdentifier == getpid();
}
static void physical_keys(NSWindow *w, MBView *canvas, WKWebView *page) {
  mac_install_key_up_monitor();
  mb_host_set_key_physical(physical_said);
  mb_host_set_outside(outside_said);
  [w makeFirstResponder:canvas];
  canvas.imeActive = YES;
  __block unsigned short still_down = 0xFFFF;
  BOOL (^asks_system)(unsigned short) = mac_phys_key_is_down;
  mac_phys_key_is_down = ^BOOL(unsigned short kc) { return kc == still_down; };
  enum { DOWN = NSEventTypeKeyDown, UP = NSEventTypeKeyUp, FLAGS = NSEventTypeFlagsChanged };
  const NSUInteger LSHIFT = SHIFT | NX_DEVICELSHIFTKEYMASK, RSHIFT = SHIFT | NX_DEVICERSHIFTKEYMASK;
  const NSUInteger LCMD = CMD | NX_DEVICELCMDKEYMASK, LCTRL = CTRL | NX_DEVICELCTLKEYMASK;

  // (what of a key the canvas is told, with and without: the same)
  NSMutableArray<NSString *> *before = nil;
  for (int asks = 0; asks < 2; asks++) {
    mb_host_key_catch(asks ? 1 | MB_KEY_CATCH_PHYSICAL : 1);
    CHECK(canvas.keyCatching == 1);
    with_front(w, ^{
      key_send(w, FLAGS, 56, nil, nil, LSHIFT, NO);
      key_send(w, DOWN, 124, @"\uF703", @"\uF703", FN | LSHIFT, NO);
      key_send(w, DOWN, 124, @"\uF703", @"\uF703", FN | LSHIFT, YES);
      key_send(w, UP, 124, @"\uF703", @"\uF703", FN | LSHIFT, NO);
      key_send(w, FLAGS, 56, nil, nil, 0, NO);
    });
    if (!asks) {
      before = [said mutableCopy];
      CHECK(before.count == 5);
      continue;
    }
    CHECK_SAID(@"+56/1 canvas:0/1 +124/1 canvas:4/1 +124/1again canvas:4/1 -124/1 up:4/1 -56/0 canvas:0/0");
    NSPredicate *old = [NSPredicate predicateWithBlock:^BOOL(NSString *s, NSDictionary *b) {
      (void)b;
      return [s hasPrefix:@"canvas"] || [s hasPrefix:@"up"];
    }];
    CHECK([[said filteredArrayUsingPredicate:old] isEqual:before]);
  }
  // each Shift its own, the one still held; Caps Lock by its light
  with_front(w, ^{
    key_send(w, FLAGS, 56, nil, nil, LSHIFT, NO);
    key_send(w, FLAGS, 60, nil, nil, LSHIFT | RSHIFT, NO);
    key_send(w, FLAGS, 56, nil, nil, RSHIFT, NO);
    key_send(w, FLAGS, 60, nil, nil, 0, NO);
    key_send(w, FLAGS, 57, nil, nil, NSEventModifierFlagCapsLock, NO);
    key_send(w, FLAGS, 57, nil, nil, 0, NO);
  });
  CHECK_SAID(@"+56/1 canvas:0/1 +60/1 canvas:0/1 -56/1 canvas:0/1 -60/0 canvas:0/0 +57/16 canvas:0/0 -57/0 canvas:0/0");
  // Ctrl's character is its key's; a dead key, a keypad's
  with_front(w, ^{
    key_send(w, FLAGS, 59, nil, nil, LCTRL, NO);
    key_send(w, DOWN, 8, @"\x03", @"c", LCTRL, NO);
    key_send(w, UP, 8, @"\x03", @"c", LCTRL, NO);
    key_send(w, FLAGS, 59, nil, nil, 0, NO);
  });
  CHECK_SAID(@"+59/2 canvas:0/2 +8/2:c=c canvas:1099/2 -8/2:c=c up:1099/2 -59/0 canvas:0/0");
  [said removeAllObjects];
  // (AppKit sends on no made-up event of a dead key's: handed to the canvas)
  NSEvent *dead = [NSEvent keyEventWithType:DOWN location:NSZeroPoint modifierFlags:ALT timestamp:1
                               windowNumber:w.windowNumber context:nil characters:@"" charactersIgnoringModifiers:@""
                                  isARepeat:NO keyCode:32];
  [canvas keyDown:dead];
  CHECK(said.count > 0 && [said[0] isEqual:@"+32/4:dead=u"]);
  [canvas unmarkText];
  mac_held_release_all(win_slot_of(0));
  with_front(w, ^{
    key_send(w, DOWN, 83, @"1", @"1", NSEventModifierFlagNumericPad, NO);
    key_send(w, UP, 83, @"1", @"1", NSEventModifierFlagNumericPad, NO);
  });
  CHECK_SAID(@"+83/0:1=1 -83/0:1=1");
  // ⌘: the release the monitor hears; one nobody does, told as ⌘ is let go of; one held still, not
  with_front(w, ^{
    key_send(w, FLAGS, 55, nil, nil, LCMD, NO);
    key_send(w, DOWN, 40, @"k", @"k", LCMD, NO);
    key_send(w, UP, 40, @"k", @"k", LCMD, NO);
    key_send(w, FLAGS, 55, nil, nil, 0, NO);
  });
  CHECK_SAID(@"+55/8 canvas:0/8 +40/8:k=k canvas:1107/8 -40/8:k=k up:1107/8 -55/0 canvas:0/0");
  with_front(w, ^{
    still_down = 0xFFFF;
    key_send(w, FLAGS, 55, nil, nil, LCMD, NO);
    key_send(w, DOWN, 40, @"k", @"k", LCMD, NO);
    key_send(w, DOWN, 37, @"l", @"l", LCMD, NO);
    key_send(w, DOWN, 38, @"j", @"j", LCMD, NO);
    still_down = 37;
    [said removeAllObjects];
    key_send(w, FLAGS, 55, nil, nil, 0, NO);
    key_send(w, UP, 37, @"l", @"l", 0, NO);
  });
  CHECK_SAID(@"-38/0made-up -40/0made-up -55/0 canvas:0/0 -37/0:l=l up:1108/0");
  mac_held_release_all(win_slot_of(0));
  // composing: said so, the key the input method's still
  with_front(w, ^{
    [canvas setMarkedText:@"ni" selectedRange:NSMakeRange(2, 0) replacementRange:NSMakeRange(NSNotFound, 0)];
    [said removeAllObjects];
    key_send(w, DOWN, 122, @"\uF704", @"\uF704", FN, NO);
    key_send(w, UP, 122, @"\uF704", @"\uF704", FN, NO);
  });
  CHECK_SAID(@"+122/0composing -122/0composing");
  [canvas unmarkText];
  // the window left: all let go of, and nothing of the real release
  with_front(w, ^{
    key_send(w, DOWN, 0, @"a", @"a", 0, NO);
    [said removeAllObjects];
    window_modifiers(0, NO);
    key_send(w, UP, 0, @"a", @"a", 0, NO);
  });
  CHECK_SAID(@"all-up canvas:0/0");
  // a page with the keyboard, a field of the app's: none of their keys
  if (!page_is_dead(page)) {
    [w makeFirstResponder:page];
    with_front(w, ^{
      key_send(w, DOWN, 0, @"a", @"a", 0, NO);
      key_send(w, UP, 0, @"a", @"a", 0, NO);
      page_run(page, @"1");
    });
    if (!page_is_dead(page)) CHECK(![[said componentsJoinedByString:@" "] containsString:@"+0/"]);
  }
  [w makeFirstResponder:canvas];
  mb_host_key_catch(0);
  with_front(w, ^{
    key_send(w, FLAGS, 56, nil, nil, LSHIFT, NO);
    key_send(w, DOWN, 0, @"A", @"A", LSHIFT, NO);
    key_send(w, UP, 0, @"A", @"A", LSHIFT, NO);
    key_send(w, FLAGS, 56, nil, nil, 0, NO);
  });
  CHECK_SAID(@"canvas:0/1 canvas:0/0");
  mac_phys_key_is_down = asks_system;

  // ⌘K as the system itself sends it, where it lets a program type: its release is heard. The system gives it to the
  // program in front: where another came there meanwhile, it is typed over, as press_times presses over.
  // (Whether it is tried is settled before: a front not got back is a try gone, never a window stood in for this one.)
  const BOOL typing = !stand_in && CGPreflightPostEventAccess();
  BOOL heard = NO;
  for (int tries = 0; typing && tries < 4; tries++) {
    [w makeFirstResponder:canvas];
    mb_host_key_catch(1 | MB_KEY_CATCH_PHYSICAL);
    if (tries) pump_until(0.2, ^BOOL { return NO; });  // (what is left of the one before)
    if (!system_front(w)) {
      [w makeKeyAndOrderFront:nil];
      [NSApp activateIgnoringOtherApps:YES];
    }
    if (!pump_until(1.5, ^BOOL { return system_front(w); })) {
      fprintf(stderr, "mac_page_keys_test: system_front timed out (try %d/4)\n", tries + 1);
      fflush(stderr);
      continue;
    }
    mac_held_release_all(win_slot_of(0));
    [said removeAllObjects];
    int lost = key_lost;
    CGEventSourceRef src = CGEventSourceCreate(kCGEventSourceStateHIDSystemState);
    struct { CGKeyCode kc; bool down; CGEventFlags f; } typed[] = {
        {55, true, kCGEventFlagMaskCommand}, {40, true, kCGEventFlagMaskCommand},
        {40, false, kCGEventFlagMaskCommand}, {55, false, 0}};
    for (int i = 0; i < 4; i++) {
      CGEventRef e = CGEventCreateKeyboardEvent(src, typed[i].kc, typed[i].down);
      CGEventSetFlags(e, typed[i].f);
      CGEventPost(kCGHIDEventTap, e);
      CFRelease(e);
    }
    CFRelease(src);
    __block BOOL all = NO;
    pump_until(3.0, ^BOOL {
      all = [[said componentsJoinedByString:@" "] containsString:@"-55/"];
      return all || key_lost != lost;
    });
    printf("mac_page_keys_test: the system's own ⌘K: %s\n", [said componentsJoinedByString:@" "].UTF8String);
    heard = all && [[said componentsJoinedByString:@" "] containsString:@"-40/8:k=k"];
    if (heard || (key_lost == lost && system_front(w))) break;
    fprintf(stderr, "mac_page_keys_test: another program came to the front: typed over\n");
    fflush(stderr);
  }
  if (typing) CHECK(heard);
  else puts("mac_page_keys_test: the system's own ⌘K not tried: no typing here");
  mb_host_key_catch(0);
  canvas.imeActive = NO;
  mb_host_set_outside(NULL);
  mb_host_set_key_physical(NULL);
}

static void embed_page_keys(KeysHeard *heard, NSString *html) {
  // Clean embed session: plain NSWindow (not MBWindow / MBPanel) with two embedded surfaces + one bare WKWebView.
  NSApp.mainMenu = nil;
  win_slots = [NSMutableDictionary new];
  win_slots_reset_mirror();
  win_active = 0;
  embed_mode = NO;
  app_takes = NO;
  app_wants_left = NO;
  mb_embed_start(nothing_drawn, NULL, NULL, canvas_key, nothing_typed);
  window_key = app_asked;
  CHECK(mac_page_embed_key_monitor == nil);

  NSWindow *hostWin = [[PlainHostWindow alloc] initWithContentRect:NSMakeRect(120, 120, 640, 360)
                                                         styleMask:NSWindowStyleMaskTitled
                                                           backing:NSBackingStoreBuffered
                                                             defer:NO];
  hostWin.releasedWhenClosed = NO;
  NSView *hostContent = [[NSView alloc] initWithFrame:NSMakeRect(0, 0, 640, 360)];
  hostWin.contentView = hostContent;
  NSView *c1 = [[NSView alloc] initWithFrame:NSMakeRect(0, 0, 200, 360)];
  NSView *c2 = [[NSView alloc] initWithFrame:NSMakeRect(200, 0, 200, 360)];
  [hostContent addSubview:c1];
  [hostContent addSubview:c2];

  int32_t wid1 = mb_embed_attach_ex((__bridge void *)c1, 0, 0);
  int32_t wid2 = mb_embed_attach_ex((__bridge void *)c2, 0, 0);
  CHECK(wid1 == 1 && wid2 == 2 && mac_page_embed_key_monitor != nil);

  NSView *box1 = (__bridge NSView *)mb_embed_container(wid1);
  NSView *box2 = (__bridge NSView *)mb_embed_container(wid2);
  NSView *under1 = box1.subviews.count > 0 ? box1.subviews[0] : nil;
  NSView *under2 = box2.subviews.count > 0 ? box2.subviews[0] : nil;
  CHECK(under1 != nil && under2 != nil);

  WKWebViewConfiguration *cfg = [WKWebViewConfiguration new];
  [cfg.userContentController addScriptMessageHandler:heard name:@"k"];
  WKWebView *ep1 = [[WKWebView alloc] initWithFrame:under1.bounds configuration:cfg];
  WKWebView *ep2 = [[WKWebView alloc] initWithFrame:under2.bounds configuration:cfg];
  WKWebView *bare = [[WKWebView alloc] initWithFrame:NSMakeRect(400, 0, 240, 360) configuration:cfg];
  [under1 addSubview:ep1];
  [under2 addSubview:ep2];
  [hostContent addSubview:bare];
  for (WKWebView *p in @[ ep1, ep2, bare ]) {
    [p loadHTMLString:html baseURL:nil];
    BOOL loaded = pump_until(20, ^BOOL { return !p.loading; });
    if (!loaded) {
      page_silent(p, "embed initial load, 20 s");
      mark_page_dead(p, "embed initial load timed out");
    }
    CHECK(loaded);
  }

  make_key(hostWin);
  const Key CMD_L = {37, @"l", CMD};
  const Key LETTER_A = {0, @"a", 0};

  // (1) wid=1 WKWebView focused in plain NSWindow: Cmd+T/W/L/Esc hit window_key returning 1; page JS keydown gets 0.
  if (!page_is_dead(ep1)) {
    [hostWin makeFirstResponder:ep1];
    page_run(ep1, @"eat=1");
  }
  if (!page_is_dead(ep1)) {
    CHECK(mac_page_with_keys(hostWin) == ep1);
    app_takes = YES;
    press(hostWin, ep1, CMD_T);
    CHECK_SAID(@"app1:1116/8");
    press(hostWin, ep1, CMD_W);
    CHECK_SAID(@"app1:1119/8");
    press(hostWin, ep1, CMD_L);
    CHECK_SAID(@"app1:1108/8");
    press(hostWin, ep1, ESC);
    CHECK_SAID(@"app1:17/0");

    // (2) window_key returning 0 and plain letter typing reach the page normally.
    app_takes = NO;
    press(hostWin, ep1, CMD_T);
    CHECK_SAID(@"app1:1116/8 page:t");
    press(hostWin, ep1, CTRL_T);
    CHECK_SAID(@"app1:1116/2 page:t page-up:t");
    press(hostWin, ep1, LETTER_A);
    CHECK_SAID(@"page:a page-up:a");
  }

  // (3) Multi-surface same NSWindow: focus in wid=2 reports exact wid=2 (never wid=1).
  if (!page_is_dead(ep2)) {
    [hostWin makeFirstResponder:ep2];
    page_run(ep2, @"eat=1");
  }
  if (!page_is_dead(ep2)) {
    app_takes = YES;
    press(hostWin, ep2, CMD_T);
    CHECK_SAID(@"app2:1116/8");
    press(hostWin, ep2, ESC);
    CHECK_SAID(@"app2:17/0");
    app_takes = NO;
    press(hostWin, ep2, CMD_L);
    CHECK_SAID(@"app2:1108/8 page:l");
  }

  // (4) Non-Invar bare WKWebView in the same NSWindow: never triggers window_key.
  if (!page_is_dead(bare)) {
    [hostWin makeFirstResponder:bare];
    page_run(bare, @"eat=1");
  }
  if (!page_is_dead(bare)) {
    app_takes = YES;
    press(hostWin, bare, CMD_T);
    CHECK_SAID(@"page:t");
    press(hostWin, bare, ESC);
    CHECK_SAID(@"page:Escape page-up:Escape");
    page_run(bare, @"eat=0");
    app_wants_left = YES;
    press(hostWin, bare, CMD_T);
    CHECK_SAID(@"page:t");
    app_wants_left = NO;
  }

  // (5) set_window_key_left_handler receives unhandled keys from embedded page.
  app_takes = NO;
  app_wants_left = YES;
  if (!page_is_dead(ep1)) {
    [hostWin makeFirstResponder:ep1];
    page_run(ep1, @"eat=0");
  }
  if (!page_is_dead(ep1)) {
    press(hostWin, ep1, CMD_T);
    CHECK_SAID(@"app1:1116/8 page:t left1:1116/8");
    press(hostWin, ep1, ESC);
    CHECK_SAID(@"app1:17/0 page:Escape left1:17/0 page-up:Escape");
    // Non-left-over keys (typing, arrows, scrolling) stay intact when left handler is registered.
    press(hostWin, ep1, LETTER_A);
    CHECK_SAID(@"page:a page-up:a");
    press(hostWin, ep1, LEFT);
    CHECK_SAID(@"app1:3/0 page:ArrowLeft page-up:ArrowLeft");
    press(hostWin, ep1, (Key){121, @"\uF72D", FN});
    CHECK_SAID(@"app1:16/0 page:PageDown page-up:PageDown");
  }
  if (!page_is_dead(ep2)) {
    [hostWin makeFirstResponder:ep2];
    page_run(ep2, @"eat=0");
  }
  if (!page_is_dead(ep2)) {
    press(hostWin, ep2, CMD_T);
    CHECK_SAID(@"app2:1116/8 page:t left2:1116/8");
  }
  app_wants_left = NO;

  // (5b) KeyUp of a key taken in wid=1 is not swallowed after focus moves to bare WKWebView.
  if (!page_is_dead(ep1) && !page_is_dead(bare)) {
    app_takes = YES;
    [hostWin makeFirstResponder:ep1];
    page_run(ep1, @"eat=1");
    page_run(bare, @"eat=1");
  }
  if (!page_is_dead(ep1) && !page_is_dead(bare)) {
    with_front(hostWin, ^{
      key_send(hostWin, NSEventTypeKeyDown, 53, @"\x1b", @"\x1b", 0, NO);
      page_run(ep1, @"1");
      [hostWin makeFirstResponder:bare];
      key_send(hostWin, NSEventTypeKeyUp, 53, @"\x1b", @"\x1b", 0, NO);
      page_run(bare, @"1");
    });
    if (!page_is_dead(ep1) && !page_is_dead(bare)) CHECK_SAID(@"app1:17/0 page-up:Escape");
  }

  // (5c) embed_mode: keyUp swallowed by mac_page_key_first still emits MB_OUTSIDE_KEY_UP once.
  if (!page_is_dead(ep1)) {
    mb_host_set_outside(outside_said);
    app_takes = YES;
    [hostWin makeFirstResponder:ep1];
    page_run(ep1, @"eat=1");
  }
  if (!page_is_dead(ep1)) {
    [said removeAllObjects];
    NSEvent *dn = [NSEvent keyEventWithType:NSEventTypeKeyDown
                                   location:NSZeroPoint
                              modifierFlags:CMD
                                  timestamp:NSProcessInfo.processInfo.systemUptime
                               windowNumber:hostWin.windowNumber
                                    context:nil
                                 characters:@"k"
                charactersIgnoringModifiers:@"k"
                                  isARepeat:NO
                                    keyCode:40];
    NSEvent *up = [NSEvent keyEventWithType:NSEventTypeKeyUp
                                   location:NSZeroPoint
                              modifierFlags:CMD
                                  timestamp:NSProcessInfo.processInfo.systemUptime
                               windowNumber:hostWin.windowNumber
                                    context:nil
                                 characters:@"k"
                charactersIgnoringModifiers:@"k"
                                  isARepeat:NO
                                    keyCode:40];
    CHECK(mac_page_key_first(hostWin, dn, YES));
    CHECK(mac_page_key_first(hostWin, up, YES));
    mac_handle_key_up_event(up, hostWin);
    CHECK_SAID(@"app1:1107/8 up:1107/8");
    mb_host_set_outside(NULL);
  }

  // (6) Detaching wid=1 keeps wid=2 active; detaching wid=2 tears down monitor cleanly.
  mb_embed_detach(wid1);
  CHECK(mac_page_embed_key_monitor != nil);
  if (!page_is_dead(ep2)) {
    [hostWin makeFirstResponder:ep2];
    page_run(ep2, @"eat=1");
  }
  if (!page_is_dead(ep2)) {
    app_takes = YES;
    press(hostWin, ep2, CMD_T);
    CHECK_SAID(@"app2:1116/8");
  }
  mb_embed_detach(wid2);
  CHECK(mac_page_embed_key_monitor == nil);
  if (!page_is_dead(bare)) {
    [hostWin makeFirstResponder:bare];
    page_run(bare, @"eat=1");
  }
  if (!page_is_dead(bare)) {
    press(hostWin, bare, CMD_T);
    CHECK_SAID(@"page:t");
  }

  if (stand_in == hostWin) stand_in = nil;
  [hostWin close];
}

static void window_key_up_pairs(NSWindow *w, MBView *canvas, WKWebView *page, NSMenu *bar) {
  mac_install_key_up_monitor();
  mb_host_set_outside(outside_said);
  win_use(0);
  MBWinSlot *s0 = win_slot_of(0);
  [s0.heldKeys removeAllObjects];
  [mac_page_taken removeAllIndexes];
  mac_page_refused = NO;
  app_takes = NO;
  app_wants_left = NO;
  app_focuses = nil;
  const unsigned short KC_K = 40;
  const unsigned short KC_W = 13;
  const unsigned short KC_F11 = 103;
  NSEvent * (^mk)(NSEventType, unsigned short, NSString *, NSEventModifierFlags) =
      ^NSEvent *(NSEventType t, unsigned short kc, NSString *ch, NSEventModifierFlags fl) {
    return [NSEvent keyEventWithType:t
                            location:NSZeroPoint
                       modifierFlags:fl
                           timestamp:NSProcessInfo.processInfo.systemUptime
                        windowNumber:w.windowNumber
                             context:nil
                          characters:ch
         charactersIgnoringModifiers:ch
                           isARepeat:NO
                             keyCode:kc];
  };

  // (a) WKWebView takes Cmd+K: keyUp in WKWebView emits MB_OUTSIDE_KEY_UP once (no double fire).
  if (!page_is_dead(page)) {
    [w makeFirstResponder:page];
    page_run(page, @"eat=1");
  }
  if (!page_is_dead(page)) {
    app_takes = YES;
    [said removeAllObjects];
    NSEvent *dn = mk(NSEventTypeKeyDown, KC_K, @"k", CMD);
    NSEvent *up = mk(NSEventTypeKeyUp, KC_K, @"k", CMD);
    CHECK(mac_page_key_first(w, dn, YES));
    CHECK(mac_page_key_first(w, up, YES));
    // Re-entering mac_handle_key_up_event with the same event must not double-fire.
    mac_handle_key_up_event(up, w);
    CHECK_SAID(@"app0:1107/8 up:1107/8");
  }

  // (b) WKWebView takes Cmd+K, focus moves to canvas before keyUp: still emits MB_OUTSIDE_KEY_UP once.
  if (!page_is_dead(page)) {
    app_takes = YES;
    [w makeFirstResponder:page];
    [said removeAllObjects];
    NSEvent *dn = mk(NSEventTypeKeyDown, KC_K, @"k", CMD);
    NSEvent *up = mk(NSEventTypeKeyUp, KC_K, @"k", CMD);
    CHECK(mac_page_key_first(w, dn, YES));
    [w makeFirstResponder:canvas];
    mac_handle_key_up_event(up, w);
    CHECK_SAID(@"app0:1107/8 up:1107/8");
  }

  // (c) Untaken WKWebView key emits no MB_OUTSIDE_KEY_UP.
  if (!page_is_dead(page)) {
    app_takes = NO;
    app_wants_left = NO;
    [w makeFirstResponder:page];
    [said removeAllObjects];
    NSEvent *dn = mk(NSEventTypeKeyDown, KC_K, @"k", CMD);
    NSEvent *up = mk(NSEventTypeKeyUp, KC_K, @"k", CMD);
    CHECK(!mac_page_key_first(w, dn, YES));
    mac_handle_key_up_event(up, w);
    CHECK_SAID(@"app0:1107/8");
  }

  // (d) mac_page_key_left takes a key left over by the page: records held key without swallowing page keyUp.
  if (!page_is_dead(page)) {
    app_takes = NO;
    app_wants_left = YES;
    [w makeFirstResponder:page];
    [said removeAllObjects];
    NSEvent *dn = mk(NSEventTypeKeyDown, KC_K, @"k", CMD);
    NSEvent *up = mk(NSEventTypeKeyUp, KC_K, @"k", CMD);
    mac_key_offer(dn);
    mac_page_key_left(page, 0, dn);
    CHECK(![mac_page_taken containsIndex:KC_K]);
    CHECK(!mac_page_key_first(w, up, YES));
    mac_handle_key_up_event(up, w);
    CHECK_SAID(@"left0:1107/8 up:1107/8");
    app_wants_left = NO;
  }

  // (e) mac_canvas_key_left taken -> paired MB_OUTSIDE_KEY_UP once.
  {
    [w makeFirstResponder:canvas];
    canvas.markedLen = 0;
    app_wants_left = YES;
    [said removeAllObjects];
    NSEvent *dn = mk(NSEventTypeKeyDown, KC_F11, @"\uF70E", FN);
    NSEvent *up = mk(NSEventTypeKeyUp, KC_F11, @"\uF70E", FN);
    mac_canvas_key_left(canvas, dn, 0);
    mac_handle_key_up_event(up, w);
    CHECK_SAID(@"left0:52/0 up:52/0");
    app_wants_left = NO;
  }

  // (f) MBShownKeysMenu Cmd+W taken (direct & left-over with Close item) -> paired MB_OUTSIDE_KEY_UP once.
  {
    NSMenu *saved = NSApp.mainMenu;
    NSMenu *m = [[MBShownKeysMenu alloc] initWithTitle:@"App"];
    NSMenu *window_menu = [[NSMenu alloc] initWithTitle:@"Window"];
    NSMenuItem *window_top = [NSMenuItem new];
    NSMenuItem *close = [[NSMenuItem alloc] initWithTitle:@"Close"
                                                   action:@selector(performClose:)
                                            keyEquivalent:@"w"];
    [window_menu addItem:close];
    window_top.submenu = window_menu;
    [bar addItem:window_top];
    NSApp.mainMenu = bar;
    [w makeFirstResponder:canvas];

    app_takes = YES;
    app_wants_left = NO;
    [said removeAllObjects];
    NSEvent *dn1 = mk(NSEventTypeKeyDown, KC_W, @"w", CMD);
    NSEvent *up1 = mk(NSEventTypeKeyUp, KC_W, @"w", CMD);
    CHECK([m performKeyEquivalent:dn1]);
    mac_handle_key_up_event(up1, w);
    CHECK_SAID(@"app0:1119/8 up:1119/8");

    app_takes = NO;
    app_wants_left = YES;
    [said removeAllObjects];
    NSEvent *dn2 = mk(NSEventTypeKeyDown, KC_W, @"w", CMD);
    NSEvent *up2 = mk(NSEventTypeKeyUp, KC_W, @"w", CMD);
    CHECK([m performKeyEquivalent:dn2]);
    mac_handle_key_up_event(up2, w);
    CHECK_SAID(@"app0:1119/8 left0:1119/8 up:1119/8");

    [bar removeItem:window_top];
    NSApp.mainMenu = saved;
    app_takes = NO;
    app_wants_left = NO;
  }

  [s0.heldKeys removeAllObjects];
  [mac_page_taken removeAllIndexes];
  mac_page_refused = NO;
  mb_host_set_outside(NULL);
}

int main(int argc, char **argv) {
  (void)argc;
  pages_keep_no_shaders(argv);
  @autoreleasepool {
    said = [NSMutableArray new];
    [KeysApp sharedApplication];
    [NSApp setActivationPolicy:NSApplicationActivationPolicyRegular];
    [NSApp finishLaunching];
    KeysHeard *heard = [KeysHeard new];
    NSString *html =
        @"<input id=i><script>let eat=1;const say=(w,e)=>{webkit.messageHandlers.k.postMessage(w+e.key);"
         "if(eat)e.preventDefault()};addEventListener('keydown',e=>say('page:',e));"
         "addEventListener('keyup',e=>say('page-up:',e))</script>";
    mb_cb.frame = nothing_drawn;
    mb_cb.text = nothing_typed;
    WKWebView *page = nil, *page2 = nil;
    NSWindow *w = window_open(KeysWindow.class, 0, html, heard, &page);
    NSWindow *panel = window_open(KeysPanel.class, 1, html, heard, &page2);
    MBView *canvas = win_slot_of(0).view;
    win_use(0);
    window_key = app_asked;
    mb_cb.key = win_key;
    app_cb.key = canvas_key;
    for (NSNotificationName gone in @[ NSWindowDidResignKeyNotification, NSApplicationDidResignActiveNotification ])
      [NSNotificationCenter.defaultCenter addObserverForName:gone object:nil queue:nil usingBlock:^(NSNotification *n) {
        (void)n;
        key_lost++;
      }];
    make_key(w);
    printf("mac_page_keys_test: %s key window\n", stand_in ? "a stand-in" : "a real");

    // The app's menu bar (`"role": "actions"`), and none: the same of both.
    NSMenu *bar = [NSMenu new], *actions = [[MBShownKeysMenu alloc] initWithTitle:@"Go"];
    NSMenuItem *top = [NSMenuItem new];
    top.submenu = actions;
    [bar addItem:top];
    for (int with_menu = 0; with_menu < 2; with_menu++) {
      NSApp.mainMenu = with_menu ? bar : nil;
      if (!page_is_dead(page)) {
        [w makeFirstResponder:page];
        page_run(page, @"eat=1;document.activeElement.blur()");
        if (!page_is_dead(page)) CHECK(mac_page_with_keys(w) == page);
      }

      // the app takes it: nothing of it in the page, its release neither
      if (!page_is_dead(page)) {
        app_takes = YES;
        press(w, page, CMD_T);
        CHECK_SAID(@"app0:1116/8");
        press(w, page, CTRL_T);
        CHECK_SAID(@"app0:1116/2");
        press(w, page, ESC);
        CHECK_SAID(@"app0:17/0");
        press(w, page, LEFT);
        CHECK_SAID(@"app0:3/0");
        press_times(w, page, LEFT, 2);
        CHECK_SAID(@"app0:3/0 app0:3/0r");
      }

      // the app leaves it: the page's, asked once and first, whether the page takes it…
      if (!page_is_dead(page)) {
        app_takes = NO;
        press(w, page, CMD_T);
        CHECK_SAID(@"app0:1116/8 page:t");
        press(w, page, CTRL_T);
        CHECK_SAID(@"app0:1116/2 page:t page-up:t");
        press(w, page, ESC);
        CHECK_SAID(@"app0:17/0 page:Escape page-up:Escape");
        press(w, page, LEFT);
        CHECK_SAID(@"app0:3/0 page:ArrowLeft page-up:ArrowLeft");
        // …or leaves it: WebKit sends it through the app again, on to the canvas, said there to be asked about already
        page_run(page, @"eat=0");
        press(w, page, CTRL_T);
        CHECK_SAID(@"app0:1116/2 page:t canvas:1116/2+ page-up:t");
        press(w, page, LEFT);
        CHECK_SAID(@"app0:3/0 page:ArrowLeft canvas:3/0+ page-up:ArrowLeft");
        page_run(page, @"eat=1");
      }

      // …and where the app wants what is left: the keys WebKit keeps quiet about come to it, once, no view told of them
      if (!page_is_dead(page)) {
        app_wants_left = YES;
        page_run(page, @"eat=0");
        struct {
          Key k;
          NSString *__unsafe_unretained want;
        } lefts[] = {
            {CMD_T, @"app0:1116/8 page:t left0:1116/8"},
            {CMD_W, @"app0:1119/8 page:w left0:1119/8"},
            {{24, @"=", CMD}, @"app0:1061/8 page:= left0:1061/8"},
            {{36, @"\r", CMD}, @"app0:7/8 page:Enter left0:7/8"},
            {{96, @"\uF708", FN}, @"app0:46/0 page:F5 left0:46/0 page-up:F5"},
            {ESC, @"app0:17/0 page:Escape left0:17/0 page-up:Escape"},
            {{48, @"\t", CTRL}, @"app0:18/2 page:Tab left0:18/2 page-up:Tab"},
            // (given back to the canvas, whose ui asks of what it leaves)
            {CTRL_T, @"app0:1116/2 page:t canvas:1116/2+ page-up:t"},
            {LEFT, @"app0:3/0 page:ArrowLeft canvas:3/0+ page-up:ArrowLeft"},
            // (typed: nothing asked, before or after)
            {{0, @"a", 0}, @"page:a canvas:1097/0+ page-up:a"},
            // (the page's own scrolling)
            {{121, @"\uF72D", FN}, @"app0:16/0 page:PageDown page-up:PageDown"},
        };
        for (size_t i = 0; i < sizeof lefts / sizeof lefts[0] && !page_is_dead(page); i++) {
          press(w, page, lefts[i].k);
          if (!page_is_dead(page)) CHECK_SAID(lefts[i].want);
        }
        if (!page_is_dead(page)) {
          press_times(w, page, CMD_T, 2);
          CHECK_SAID(@"app0:1116/8 page:t left0:1116/8 app0:1116/8r page:t left0:1116/8r");
          page_run(page, @"eat=1");
          press(w, page, CMD_T);
          CHECK_SAID(@"app0:1116/8 page:t");
          press(w, page, (Key){12, @"q", CMD});
          CHECK_SAID(@"page:q");
          page_run(page, @"eat=0");
          app_takes = YES;
          press(w, page, CMD_T);
          CHECK_SAID(@"app0:1116/8");
          app_takes = NO;
          app_wants_left = NO;
          press(w, page, CMD_T);
          CHECK_SAID(@"app0:1116/8 page:t");
          page_run(page, @"eat=1");
        }
      }

      // which keys: with ⌘ or ⌃ any, else those that type nothing
      if (!page_is_dead(page)) {
        struct {
          Key k;
          NSString *__unsafe_unretained want;
        } keys[] = {
            {CMD_W, @"app0:1119/8 page:w"},
            {{37, @"l", CMD}, @"app0:1108/8 page:l"},
            {{8, @"c", CMD}, @"app0:1099/8 page:c"},
            {{36, @"\r", CMD}, @"app0:7/8 page:Enter"},
            {{48, @"\t", CTRL}, @"app0:18/2 page:Tab page-up:Tab"},
            {{126, @"\uF700", FN}, @"app0:5/0 page:ArrowUp page-up:ArrowUp"},
            {{123, @"\uF702", FN | ALT}, @"app0:3/4 page:ArrowLeft page-up:ArrowLeft"},
            {{96, @"\uF708", FN}, @"app0:46/0 page:F5 page-up:F5"},
            {{121, @"\uF72D", FN}, @"app0:16/0 page:PageDown page-up:PageDown"},
            {{0, @"a", 0}, @"page:a page-up:a"},
            {{0, @"A", SHIFT}, @"page:A page-up:A"},
            {{31, @"\u00f8", ALT}, @"page:\u00f8 page-up:\u00f8"},
            {{49, @" ", 0}, @"page:  page-up: "},
            {{36, @"\r", 0}, @"page:Enter page-up:Enter"},
            {{48, @"\t", 0}, @"page:Tab page-up:Tab"},
            {{51, @"\x7f", 0}, @"page:Backspace page-up:Backspace"},
        };
        for (size_t i = 0; i < sizeof keys / sizeof keys[0] && !page_is_dead(page); i++) {
          press(w, page, keys[i].k);
          if (!page_is_dead(page)) CHECK_SAID(keys[i].want);
        }
      }
      // the system's own: not asked about before the page
      if (!page_is_dead(page)) {
        app_takes = YES;
        Key systems[] = {{12, @"q", CMD}, {4, @"h", CMD}, {4, @"h", CMD | ALT}, {46, @"m", CMD}, {3, @"f", CMD | CTRL}};
        for (size_t i = 0; i < sizeof systems / sizeof systems[0] && !page_is_dead(page); i++) {
          press(w, page, systems[i]);
          if (!page_is_dead(page)) CHECK(said.count == 1 && [said[0] hasPrefix:@"page:"]);
        }
      }

      // an input method composing: its keys go to it; ⌘T is the app's still
      if (!page_is_dead(page)) {
        page_run(page, @"document.body.innerHTML='<input id=i>';i.focus()");
        NSRange none = NSMakeRange(NSNotFound, 0);
        id<NSTextInputClient> typing = (id<NSTextInputClient>)page;
        [typing setMarkedText:@"ni" selectedRange:NSMakeRange(2, 0) replacementRange:none];
        page_run(page, @"1");
        Key composing[] = {ESC, LEFT, CTRL_T, {36, @"\r", 0}};
        for (size_t i = 0; i < sizeof composing / sizeof composing[0] && !page_is_dead(page); i++) {
          press(w, page, composing[i]);
          if (!page_is_dead(page)) CHECK(said.count > 0 && ![[said componentsJoinedByString:@" "] containsString:@"app"]);
        }
        if (!page_is_dead(page)) {
          press(w, page, CMD_T);
          CHECK_SAID(@"app0:1116/8");
          [typing insertText:@"\u4f60" replacementRange:none];
          page_run(page, @"1");
          press(w, page, ESC);
          CHECK_SAID(@"app0:17/0");
          // (one the page ended itself: the page is asked, and the key after it is the app's)
          [typing setMarkedText:@"hao" selectedRange:NSMakeRange(3, 0) replacementRange:none];
          page_run(page, @"1");
          page_run(page, @"i.blur()");
          press(w, page, ESC);
          press(w, page, ESC);
          CHECK_SAID(@"app0:17/0");
        }
      }

      // asked, the app takes the keyboard to its canvas and leaves the key: there it is not asked again
      if (!page_is_dead(page)) {
        app_takes = NO;
        app_focuses = canvas;
        press(w, page, CMD_W);
        if (!page_is_dead(page)) CHECK_SAID(@"app0:1119/8 canvas:1119/8+");
      }
      app_focuses = nil;
      app_takes = NO;
      app_wants_left = NO;

      // the canvas with the keyboard: its own keys, the app not asked here
      [w makeFirstResponder:canvas];
      press(w, nil, CMD_T);
      CHECK_SAID(@"canvas:1116/8");
      press(w, nil, ESC);
      CHECK_SAID(@"canvas:17/0");
      // (a function key, no view told of it: what is left alone, and only where the app wants that)
      press(w, nil, (Key){103, @"\uF70E", FN});
      CHECK_SAID(@"");
      app_wants_left = YES;
      press(w, nil, (Key){103, @"\uF70E", FN});
      CHECK_SAID(@"left0:52/0");
      press(w, nil, (Key){96, @"\uF708", FN | CMD});
      CHECK_SAID(@"canvas:46/8");
      // ⌘W with no Close in the menu: a key as any other
      press(w, nil, CMD_W);
      CHECK_SAID(with_menu ? @"app0:1119/8 canvas:1119/8" : @"canvas:1119/8");
      // a field of the canvas: what it has no use for, not what it edits with, nor what composes
      canvas.imeActive = YES;
      press(w, nil, (Key){103, @"\uF70E", FN});
      CHECK_SAID(@"left0:52/0");
      press(w, nil, LEFT);
      CHECK_SAID(@"canvas:3/0");
      [canvas setMarkedText:@"ni" selectedRange:NSMakeRange(2, 0) replacementRange:NSMakeRange(NSNotFound, 0)];
      press(w, nil, (Key){103, @"\uF70E", FN});
      CHECK_SAID(@"");
      [canvas unmarkText];
      canvas.imeActive = NO;
      app_wants_left = NO;
    }

    // The system's Close: asked before it, and it closes nothing the app takes.
    NSMenu *window_menu = [[NSMenu alloc] initWithTitle:@"Window"];
    NSMenuItem *window_top = [NSMenuItem new], *close = [[NSMenuItem alloc] initWithTitle:@"Close"
                                                                                  action:@selector(performClose:)
                                                                           keyEquivalent:@"w"];
    [window_menu addItem:close];
    window_top.submenu = window_menu;
    [bar addItem:window_top];
    NSApp.mainMenu = bar;
    [w makeFirstResponder:canvas];
    app_wants_left = YES;
    press(w, nil, CMD_W);
    CHECK_SAID(@"app0:1119/8 left0:1119/8");
    CHECK(w.visible);
    app_wants_left = NO;
    [bar removeItem:window_top];

    // An item of a menu of AppKit's own with ⌘T: the app taking the key, not chosen; leaving it, once at most.
    NSMenu *plain = [[NSMenu alloc] initWithTitle:@"File"];
    NSMenuItem *item = [[NSMenuItem alloc] initWithTitle:@"New tab" action:@selector(item:) keyEquivalent:@"t"];
    item.target = heard;
    [plain addItem:item];
    top.submenu = plain;
    if (!page_is_dead(page)) {
      [w makeFirstResponder:page];
      app_takes = YES;
      press(w, page, CMD_T);
      CHECK_SAID(@"app0:1116/8");
      app_takes = NO;
      page_run(page, @"eat=0");
      if (!page_is_dead(page)) {
        press(w, page, CMD_T);
        printf("mac_page_keys_test: a menu item's key the page leaves: %s\n", [said componentsJoinedByString:@" "].UTF8String);
        CHECK([[said componentsJoinedByString:@" "] hasPrefix:@"app0:1116/8 page:t"] && said.count <= 3);
      }
    }
    top.submenu = actions;

    // Embedded in another app's window: that app's keys, not asked about.
    if (!page_is_dead(page)) {
      embed_mode = YES;
      page_run(page, @"eat=1");
      if (!page_is_dead(page)) {
        press(w, page, CTRL_T);
        CHECK_SAID(@"page:t page-up:t");
      }
      embed_mode = NO;
    }

    // The other window with the keyboard, a floating panel: asked as that window.
    if (!page_is_dead(page2)) {
      make_key(panel);
      [panel makeFirstResponder:page2];
      press(panel, page2, CMD_T);
      CHECK_SAID(@"app1:1116/8 page:t");
      app_takes = YES;
      press(panel, page2, ESC);
      CHECK_SAID(@"app1:17/0");
      CHECK(win_active == 0);
    }

    app_takes = NO;
    make_key(w);
    physical_keys(w, canvas, page);
    window_key_up_pairs(w, canvas, page, bar);
    embed_page_keys(heard, html);

    if (!g_failed) puts("mac_page_keys_test: OK");
    fflush(stdout);
    _exit(g_failed);
  }
}
