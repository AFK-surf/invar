// Stage 0.5 Standalone AppKit Host Spike (`examples/embed_host/host.m`):
// Proves an ordinary macOS AppKit host (owning its own NSApplication, delegate,
// main menu, and NSWindows — NEVER calling mb_host_run) can dlopen a Pion+Invar
// cdylib and pass all 5 Stage 0.5 acceptance gates:
//   1. NSApp.delegate & NSApp.mainMenu remain untouched (zero NSApp hijack)
//   2. Two independent surfaces render real Metal frames in two host NSWindows
//   3. Chinese IME commit (NSTextInputClient insertText:) updates Pion state
//   4. Detaching surface #1 leaves surface #2 alive & rendering fresh frames
//   5. 100 consecutive attach/detach cycles succeed with zero crashes/exhaustion

#import <Cocoa/Cocoa.h>
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>

typedef int (*init_fn)(void);
typedef int (*attach_fn)(void *parent_view, const char *label, int clear_bg);
typedef void (*detach_fn)(int wid);
typedef void *(*view_fn)(int wid);
typedef int (*frames_fn0)(void);
typedef int (*frames_fn)(int wid);
typedef int (*has_ime_fn)(int wid, const char *expected);
typedef void (*focus_fn)(int wid, int on);
typedef void (*poke_fn)(int wid);
// the host's receipt of a surface's next frame presented (mac_embed.h mb_embed_request_presented), the library's own calls
typedef void (*presented_fn)(int32_t wid, uint64_t ticket);
typedef void (*set_presented_fn)(presented_fn fn);
typedef uint64_t (*request_presented_fn)(int32_t wid);
typedef void (*cancel_presented_fn)(int32_t wid, uint64_t ticket);
typedef int32_t (*present_now_fn)(int32_t wid);

// What the receipts told: each (wid, ticket) in order, how many came inside a call of the host's into the library
// (none of the calls the gate makes runs the run loop, so none may: the receipt comes from a main-queue block of its
// own, as the host's run loop runs it), and a surface to detach from inside its own receipt.
#define RC_MAX 64
static int rc_n, rc_in_call, rc_told_in_call, rc_detach_wid;
static int rc_wids[RC_MAX];
static uint64_t rc_ts[RC_MAX];
static detach_fn rc_detach;
static void rc_told(int32_t wid, uint64_t ticket) {
  if (rc_n < RC_MAX) {
    rc_wids[rc_n] = wid;
    rc_ts[rc_n] = ticket;
  }
  rc_n++;
  if (rc_in_call) rc_told_in_call++;
  if (rc_detach_wid == wid) {
    rc_detach_wid = 0;
    rc_detach(wid);
  }
}
// How many times (wid, ticket) was told since rc_n was last set to 0.
static int rc_count(int wid, uint64_t ticket) {
  int c = 0;
  for (int i = 0; i < rc_n && i < RC_MAX; i++)
    if (rc_wids[i] == wid && rc_ts[i] == ticket) c++;
  return c;
}

static BOOL ax_tree_contains(id root, NSString *needle) {
  if (!root) return NO;
  if ([root respondsToSelector:@selector(accessibilityLabel)]) {
    NSString *lbl = [root accessibilityLabel];
    if ([lbl isKindOfClass:NSString.class] && [lbl containsString:needle]) return YES;
  }
  if ([root respondsToSelector:@selector(accessibilityValue)]) {
    id val = [root accessibilityValue];
    if ([val isKindOfClass:NSString.class] && [(NSString *)val containsString:needle]) return YES;
  }
  if ([root respondsToSelector:@selector(accessibilityChildren)]) {
    for (id child in [root accessibilityChildren]) {
      if (ax_tree_contains(child, needle)) return YES;
    }
  }
  return NO;
}

@interface HostAppDelegate : NSObject <NSApplicationDelegate>
@end
@implementation HostAppDelegate
@end

// A window of the host's. On a screen that shows none (locked) the window server has every window covered, and nothing
// is drawn in a covered one: it stands for one that is seen then.
static BOOL none_shown;
@interface HostWindow : NSWindow
@end
@implementation HostWindow
- (NSWindowOcclusionState)occlusionState {
  return none_shown ? NSWindowOcclusionStateVisible : super.occlusionState;
}
@end

static void pump_runloop_ms(double ms) {
  NSDate *until = [NSDate dateWithTimeIntervalSinceNow:ms / 1000.0];
  while ([until timeIntervalSinceNow] > 0) {
    [[NSRunLoop mainRunLoop] runMode:NSDefaultRunLoopMode beforeDate:[NSDate dateWithTimeIntervalSinceNow:0.01]];
  }
}

static BOOL pump_until(double max_ms, BOOL (^cond)(void)) {
  NSDate *until = [NSDate dateWithTimeIntervalSinceNow:max_ms / 1000.0];
  while (YES) {
    if (cond()) return YES;
    if ([until timeIntervalSinceNow] <= 0) return NO;
    [[NSRunLoop mainRunLoop] runMode:NSDefaultRunLoopMode beforeDate:[NSDate dateWithTimeIntervalSinceNow:0.01]];
  }
}

// A receipt, or a new surface's first frame, waited for in Gate 4e: as long as a loaded runner can take (a 3-core CI
// VM: nextDrawable's 1 s timeout leaving the receipt's frame without a drawable, the retry's back-off, the retried
// frame's commands 2+ s on the GPU: over 3 s seen), returning as soon as it comes, so a quick machine waits no longer.
// How long it took is said with any failure, to tell a slow runner (near RC_WAIT_MS) from a receipt lost.
#define RC_WAIT_MS 8000.0
#define RC_WAITED " (waited %.0f of %.0f ms)"
static double rc_waited_ms;
static BOOL rc_wait(BOOL (^cond)(void)) {
  NSTimeInterval t0 = NSProcessInfo.processInfo.systemUptime;
  BOOL ok = pump_until(RC_WAIT_MS, cond);
  rc_waited_ms = (NSProcessInfo.processInfo.systemUptime - t0) * 1000.0;
  return ok;
}

// `n` keys typed into `win`, each pressed and let go, through the window's own event dispatch; nothing turns the run
// loop between them.
static void type_keys(NSWindow *win, const char *chars, const unsigned short *codes, int n) {
  for (int k = 0; k < n; k++) {
    NSString *ch = [NSString stringWithFormat:@"%c", chars[k]];
    for (int up = 0; up < 2; up++) {
      [win sendEvent:[NSEvent keyEventWithType:up ? NSEventTypeKeyUp : NSEventTypeKeyDown
                                      location:NSZeroPoint
                                 modifierFlags:0
                                     timestamp:NSProcessInfo.processInfo.systemUptime
                                  windowNumber:win.windowNumber
                                       context:nil
                                    characters:ch
                   charactersIgnoringModifiers:ch
                                     isARepeat:NO
                                       keyCode:codes[k]]];
    }
  }
}

int main(int argc, const char **argv) {
  if (argc < 2) {
    fprintf(stderr, "Usage: %s <path/to/libembed_guest.dylib>\n", argv[0]);
    return 2;
  }

  @autoreleasepool {
    // 1. Host owns NSApplication, custom delegate, and custom main menu.
    [NSApplication sharedApplication];
    [NSApp setActivationPolicy:NSApplicationActivationPolicyAccessory];
    HostAppDelegate *hostDelegate = [HostAppDelegate new];
    NSApp.delegate = hostDelegate;
    NSMenu *hostMenu = [[NSMenu alloc] initWithTitle:@"HostMainMenu"];
    NSApp.mainMenu = hostMenu;

    void *lib = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
    if (!lib) {
      fprintf(stderr, "FAIL: dlopen(%s): %s\n", argv[1], dlerror());
      return 1;
    }

    init_fn guest_init = (init_fn)dlsym(lib, "guest_embed_init");
    attach_fn guest_attach = (attach_fn)dlsym(lib, "guest_embed_attach");
    detach_fn guest_detach = (detach_fn)dlsym(lib, "guest_embed_detach");
    view_fn guest_view = (view_fn)dlsym(lib, "guest_embed_view");
    frames_fn guest_frames = (frames_fn)dlsym(lib, "guest_embed_frames");
    has_ime_fn guest_has_ime = (has_ime_fn)dlsym(lib, "guest_embed_has_ime_text");
    has_ime_fn guest_has_submitted = (has_ime_fn)dlsym(lib, "guest_embed_has_submitted_text");
    frames_fn guest_key_down = (frames_fn)dlsym(lib, "guest_embed_key_down_count");
    frames_fn guest_key_up = (frames_fn)dlsym(lib, "guest_embed_key_up_count");
    frames_fn guest_space_on = (frames_fn)dlsym(lib, "guest_embed_space_on_count");
    frames_fn guest_space_off = (frames_fn)dlsym(lib, "guest_embed_space_off_count");
    focus_fn guest_focus = (focus_fn)dlsym(lib, "guest_embed_focus");
    poke_fn guest_poke = (poke_fn)dlsym(lib, "guest_embed_poke");
    set_presented_fn set_presented = (set_presented_fn)dlsym(lib, "mb_embed_set_presented_callback");
    request_presented_fn request_presented = (request_presented_fn)dlsym(lib, "mb_embed_request_presented");
    cancel_presented_fn cancel_presented = (cancel_presented_fn)dlsym(lib, "mb_embed_cancel_presented");
    present_now_fn present_now = (present_now_fn)dlsym(lib, "mb_embed_present_now");
    if (!set_presented || !request_presented || !cancel_presented || !present_now) {
      fprintf(stderr, "FAIL: missing mb_embed_*_presented or mb_embed_present_now symbols\n");
      return 1;
    }
    if (!guest_init || !guest_attach || !guest_detach || !guest_view || !guest_frames ||
        !guest_has_ime || !guest_has_submitted || !guest_key_down || !guest_key_up ||
        !guest_space_on || !guest_space_off || !guest_focus || !guest_poke) {
      fprintf(stderr, "FAIL: missing guest_embed_* symbols\n");
      return 1;
    }

    if (guest_init() != 1) {
      fprintf(stderr, "FAIL: guest_embed_init failed\n");
      return 1;
    }

    // Gate 1: Verify Invar did NOT touch NSApp.delegate or NSApp.mainMenu!
    if (NSApp.delegate != hostDelegate || NSApp.mainMenu != hostMenu) {
      fprintf(stderr, "FAIL: Gate 1 — Invar mutated NSApp.delegate or NSApp.mainMenu!\n");
      return 1;
    }

    NSWindowStyleMask style = NSWindowStyleMaskTitled | NSWindowStyleMaskClosable | NSWindowStyleMaskResizable;
    NSWindow *asked = [[HostWindow alloc] initWithContentRect:NSMakeRect(100, 100, 300, 500)
                                                    styleMask:style
                                                      backing:NSBackingStoreBuffered
                                                        defer:NO];
    asked.releasedWhenClosed = NO;
    [asked orderFront:nil];
    none_shown = !pump_until(3000.0, ^BOOL { return (asked.occlusionState & NSWindowOcclusionStateVisible) != 0; });
    [asked close];
    if (none_shown) printf("no window is seen on this screen: the host's stand for ones that are\n");

    NSWindow *winA = [[HostWindow alloc] initWithContentRect:NSMakeRect(100, 100, 300, 500)
                                                 styleMask:style
                                                   backing:NSBackingStoreBuffered
                                                     defer:NO];
    winA.releasedWhenClosed = NO;
    winA.title = @"Host Window A";
    [winA orderFront:nil];

    NSWindow *winB = [[HostWindow alloc] initWithContentRect:NSMakeRect(440, 100, 300, 500)
                                                 styleMask:style
                                                   backing:NSBackingStoreBuffered
                                                     defer:NO];
    winB.releasedWhenClosed = NO;
    winB.title = @"Host Window B";
    [winB orderFront:nil];

    // Gate 2: Attach two independent Invar surfaces into ordinary host NSWindows.
    int widA = guest_attach((__bridge void *)winA.contentView, "Sidebar-A", 0);
    int widB = guest_attach((__bridge void *)winB.contentView, "Sidebar-B", 0);
    if (widA <= 0 || widB <= 0 || widA == widB) {
      fprintf(stderr, "FAIL: Gate 2 — bad surface wids: A=%d B=%d\n", widA, widB);
      return 1;
    }

    // Pump host's own NSRunLoop so Metal frames render under host control.
    // Bounded deadline avoids transient CI flakes under parallel macOS job load.
    (void)pump_until(3000.0, ^BOOL {
      return guest_frames(widA) > 0 && guest_frames(widB) > 0;
    });

    // Re-check Gate 1 after rendering frames.
    if (NSApp.delegate != hostDelegate || NSApp.mainMenu != hostMenu) {
      fprintf(stderr, "FAIL: Gate 1 (post-render) — NSApp hijacked!\n");
      return 1;
    }

    int fA = guest_frames(widA);
    int fB = guest_frames(widB);
    if (fA <= 0 || fB <= 0) {
      fprintf(stderr, "FAIL: Gate 2 — frames did not render (fA=%d, fB=%d)\n", fA, fB);
      return 1;
    }

    // Gate 2b: Idle surfaces MUST stop ticking once settled (zero 60fps spin on slot 0 sentinel),
    // and then wake on demand when resized!
    pump_runloop_ms(300);
    int fA_idle0 = guest_frames(widA);
    int fB_idle0 = guest_frames(widB);
    pump_runloop_ms(600);
    int fA_idle_delta = guest_frames(widA) - fA_idle0;
    int fB_idle_delta = guest_frames(widB) - fB_idle0;
    if (fA_idle_delta > 1 || fB_idle_delta > 1) {
      fprintf(stderr, "FAIL: Gate 2b — idle surfaces kept spinning (deltaA=%d deltaB=%d)\n",
              fA_idle_delta, fB_idle_delta);
      return 1;
    }
    int fA_before_wake = fA_idle0 + fA_idle_delta;
    [winA setContentSize:NSMakeSize(310, 500)];
    if (!pump_until(2000.0, ^BOOL { return guest_frames(widA) > fA_before_wake; })) {
      fprintf(stderr, "FAIL: Gate 2b — surface A did not wake on demand after idle\n");
      return 1;
    }

    // Gate 2c: Space press + release through host NSWindow event dispatch on embedded MBView as
    // firstResponder MUST deliver both keyDown/keyUp and space_on/space_off once each (no stuck hold state)!
    NSView *viewA = (__bridge NSView *)guest_view(widA);
    if (!viewA || ![winA makeFirstResponder:viewA] || winA.firstResponder != viewA) {
      fprintf(stderr, "FAIL: Gate 2c — could not make viewA firstResponder\n");
      return 1;
    }
    NSEvent *spDown = [NSEvent keyEventWithType:NSEventTypeKeyDown
                                       location:NSZeroPoint
                                  modifierFlags:0
                                      timestamp:0.05
                                   windowNumber:winA.windowNumber
                                        context:nil
                                     characters:@" "
                    charactersIgnoringModifiers:@" "
                                      isARepeat:NO
                                        keyCode:49];
    NSEvent *spUp = [NSEvent keyEventWithType:NSEventTypeKeyUp
                                     location:NSZeroPoint
                                modifierFlags:0
                                    timestamp:0.08
                                 windowNumber:winA.windowNumber
                                      context:nil
                                   characters:@" "
                  charactersIgnoringModifiers:@" "
                                    isARepeat:NO
                                      keyCode:49];
    [winA sendEvent:spDown];
    [winA sendEvent:spUp];
    NSDate *gate2cStart = [NSDate date];
    (void)pump_until(2000.0, ^BOOL {
      return guest_key_down(widA) >= 1 && guest_key_up(widA) >= 1 &&
             guest_space_on(widA) >= 1 && guest_space_off(widA) >= 1;
    });
    double rem2c = 80.0 - (-[gate2cStart timeIntervalSinceNow] * 1000.0);
    pump_runloop_ms(rem2c > 20.0 ? rem2c : 20.0);
    int spKd = guest_key_down(widA);
    int spKu = guest_key_up(widA);
    int spOn = guest_space_on(widA);
    int spOff = guest_space_off(widA);
    if (spKd != 1 || spKu != 1 || spOn != 1 || spOff != 1) {
      fprintf(stderr, "FAIL: Gate 2c — Space key/release mismatch (kd=%d ku=%d on=%d off=%d)\n",
              spKd, spKu, spOn, spOff);
      return 1;
    }

    // Gate 2d: Two embedded surfaces in the SAME host NSWindow — switch firstResponder from
    // surface S1 to surface S2 BETWEEN Space keyDown and keyUp: S1 MUST still receive its
    // paired keyUp + space_off (1/1/1/1) while S2 stays 0/0/0/0!
    int widS1 = guest_attach((__bridge void *)winA.contentView, "SameWin-S1", 0);
    int widS2 = guest_attach((__bridge void *)winA.contentView, "SameWin-S2", 0);
    if (!pump_until(2000.0, ^BOOL {
          return guest_frames(widS1) > 0 && guest_frames(widS2) > 0;
        })) {
      fprintf(stderr, "FAIL: Gate 2d — same-window surfaces did not render (fS1=%d fS2=%d)\n",
              guest_frames(widS1), guest_frames(widS2));
      return 1;
    }
    NSView *viewS1 = (__bridge NSView *)guest_view(widS1);
    NSView *viewS2 = (__bridge NSView *)guest_view(widS2);
    if (!viewS1 || !viewS2 || viewS1 == viewS2) {
      fprintf(stderr, "FAIL: Gate 2d — bad same-window views (viewS1=%p viewS2=%p)\n",
              (__bridge void *)viewS1, (__bridge void *)viewS2);
      return 1;
    }
    if (![winA makeFirstResponder:viewS1] || winA.firstResponder != viewS1) {
      fprintf(stderr, "FAIL: Gate 2d — could not make viewS1 firstResponder\n");
      return 1;
    }
    NSEvent *spDown2 = [NSEvent keyEventWithType:NSEventTypeKeyDown
                                        location:NSZeroPoint
                                   modifierFlags:0
                                       timestamp:0.09
                                    windowNumber:winA.windowNumber
                                         context:nil
                                      characters:@" "
                     charactersIgnoringModifiers:@" "
                                       isARepeat:NO
                                         keyCode:49];
    NSEvent *spUp2 = [NSEvent keyEventWithType:NSEventTypeKeyUp
                                      location:NSZeroPoint
                                 modifierFlags:0
                                     timestamp:0.10
                                  windowNumber:winA.windowNumber
                                       context:nil
                                    characters:@" "
                   charactersIgnoringModifiers:@" "
                                     isARepeat:NO
                                       keyCode:49];
    [winA sendEvent:spDown2];
    if (![winA makeFirstResponder:viewS2] || winA.firstResponder != viewS2) {
      fprintf(stderr, "FAIL: Gate 2d — could not switch firstResponder to viewS2\n");
      return 1;
    }
    [winA sendEvent:spUp2];
    NSDate *gate2dStart = [NSDate date];
    (void)pump_until(2000.0, ^BOOL {
      return guest_key_down(widS1) >= 1 && guest_key_up(widS1) >= 1 &&
             guest_space_on(widS1) >= 1 && guest_space_off(widS1) >= 1;
    });
    double rem2d = 80.0 - (-[gate2dStart timeIntervalSinceNow] * 1000.0);
    pump_runloop_ms(rem2d > 30.0 ? rem2d : 30.0);
    int s1Kd = guest_key_down(widS1), s1Ku = guest_key_up(widS1);
    int s1On = guest_space_on(widS1), s1Off = guest_space_off(widS1);
    int s2Kd = guest_key_down(widS2), s2Ku = guest_key_up(widS2);
    int s2On = guest_space_on(widS2), s2Off = guest_space_off(widS2);
    guest_detach(widS1);
    guest_detach(widS2);
    if (s1Kd != 1 || s1Ku != 1 || s1On != 1 || s1Off != 1 ||
        s2Kd != 0 || s2Ku != 0 || s2On != 0 || s2Off != 0) {
      fprintf(stderr, "FAIL: Gate 2d — same-window focus-switch Space release mismatch (S1=%d/%d/%d/%d S2=%d/%d/%d/%d)\n",
              s1Kd, s1Ku, s1On, s1Off, s2Kd, s2Ku, s2On, s2Off);
      return 1;
    }

    // Gate 3: Focus TextField in Surface A and commit Chinese IME text via NSTextInputClient.
    if (!viewA || ![viewA conformsToProtocol:@protocol(NSTextInputClient)]) {
      fprintf(stderr, "FAIL: Gate 3 — embedded view does not conform to NSTextInputClient\n");
      return 1;
    }
    // Click on the TextField area (~x=150, y=95 in flipped coords -> AppKit y=500-95=405)
    NSEvent *down = [NSEvent mouseEventWithType:NSEventTypeLeftMouseDown
                                       location:NSMakePoint(150, 405)
                                  modifierFlags:0
                                      timestamp:0.1
                                   windowNumber:winA.windowNumber
                                        context:nil
                                    eventNumber:1
                                     clickCount:1
                                       pressure:1.0];
    NSEvent *up = [NSEvent mouseEventWithType:NSEventTypeLeftMouseUp
                                     location:NSMakePoint(150, 405)
                                modifierFlags:0
                                    timestamp:0.12
                                 windowNumber:winA.windowNumber
                                      context:nil
                                  eventNumber:2
                                   clickCount:1
                                     pressure:0.0];
    [viewA mouseDown:down];
    [viewA mouseUp:up];
    pump_runloop_ms(80);
    id<NSTextInputClient> imeA = (id<NSTextInputClient>)viewA;
    [imeA setMarkedText:@"nihao" selectedRange:NSMakeRange(5, 0) replacementRange:NSMakeRange(NSNotFound, 0)];
    pump_runloop_ms(40);
    [imeA insertText:@"你好Invar" replacementRange:NSMakeRange(NSNotFound, 0)];
    (void)pump_until(2000.0, ^BOOL { return guest_has_ime(widA, "你好Invar") != 0; });
    int imeOk = guest_has_ime(widA, "你好Invar");

    // Gate 3a: Press Return while focused and verify lg::TextField on_submit fires!
    NSEvent *retEv = [NSEvent keyEventWithType:NSEventTypeKeyDown
                                      location:NSZeroPoint
                                 modifierFlags:0
                                     timestamp:0.18
                                  windowNumber:winA.windowNumber
                                       context:nil
                                    characters:@"\r"
                   charactersIgnoringModifiers:@"\r"
                                     isARepeat:NO
                                       keyCode:36];
    [viewA keyDown:retEv];
    (void)pump_until(2000.0, ^BOOL { return guest_has_submitted(widA, "你好Invar") != 0; });
    int submitOk = guest_has_submitted(widA, "你好Invar");
    if (!submitOk) {
      fprintf(stderr, "FAIL: Gate 3a — lg::TextField on_submit did not fire on Return!\n");
      return 1;
    }

    // Gate 3c: Verify per-window macOS Accessibility (AX) trees are populated & distinct for widA vs widB!
    NSView *viewB = (__bridge NSView *)guest_view(widB);
    (void)[viewA accessibilityChildren];
    (void)[viewB accessibilityChildren];
    (void)pump_until(2000.0, ^BOOL {
      return [viewA accessibilityChildren].count > 0 && [viewB accessibilityChildren].count > 0 &&
             ax_tree_contains(viewA, @"Sidebar-A") && ax_tree_contains(viewB, @"Sidebar-B");
    });
    NSArray *axKidsA = [viewA accessibilityChildren];
    NSArray *axKidsB = [viewB accessibilityChildren];
    BOOL axHasA = ax_tree_contains(viewA, @"Sidebar-A") && !ax_tree_contains(viewA, @"Sidebar-B");
    BOOL axHasB = ax_tree_contains(viewB, @"Sidebar-B") && !ax_tree_contains(viewB, @"Sidebar-A");
    if (axKidsA.count == 0 || axKidsB.count == 0 || !axHasA || !axHasB) {
      fprintf(stderr, "FAIL: Gate 3c — per-window AX broken (kidsA=%lu kidsB=%lu hasA=%d hasB=%d)\n",
              (unsigned long)axKidsA.count, (unsigned long)axKidsB.count, axHasA, axHasB);
      return 1;
    }

    // Gate 3b: Verify host Cmd shortcuts (Cmd+T) are NOT swallowed by embedded MBView!
    NSEvent *cmdT = [NSEvent keyEventWithType:NSEventTypeKeyDown
                                     location:NSZeroPoint
                                modifierFlags:NSEventModifierFlagCommand
                                    timestamp:0.2
                                 windowNumber:winA.windowNumber
                                      context:nil
                                   characters:@"t"
                  charactersIgnoringModifiers:@"t"
                                    isARepeat:NO
                                      keyCode:17];
    BOOL cmdTSwallowed = [viewA performKeyEquivalent:cmdT];
    if (cmdTSwallowed) {
      fprintf(stderr, "FAIL: Gate 3b — embedded MBView swallowed host shortcut Cmd+T!\n");
      return 1;
    }

    // Gate 4: Detach FIRST surface (widA), verify stale AX element is isolated across slot reuse,
    // and verify surface B keeps rendering fresh frames!
    id staleAxA = axKidsA.firstObject;
    guest_detach(widA);
    int widA2 = guest_attach((__bridge void *)winA.contentView, "Recycled-A", 0);
    NSView *viewA2 = (__bridge NSView *)guest_view(widA2);
    (void)pump_until(2000.0, ^BOOL { return guest_frames(widA2) > 0; });
    (void)[viewA2 accessibilityChildren];
    if (!pump_until(2000.0, ^BOOL {
          return [viewA2 accessibilityChildren].count > 0 && ax_tree_contains(viewA2, @"Recycled-A");
        })) {
      fprintf(stderr, "FAIL: Gate 4a — recycled surface AX tree did not populate!\n");
      return 1;
    }
    if (ax_tree_contains(staleAxA, @"Recycled-A") || ax_tree_contains(staleAxA, @"Sidebar-A")) {
      fprintf(stderr, "FAIL: Gate 4a — stale AX element leaked across slot reuse!\n");
      return 1;
    }
    guest_detach(widA2);
    int fB_before = guest_frames(widB);
    // Trigger resize on winB to force fresh frame on Surface B.
    [winB setContentSize:NSMakeSize(340, 520)];
    (void)pump_until(2000.0, ^BOOL { return guest_frames(widB) > fB_before; });
    int fB_after = guest_frames(widB);
    if (fB_after <= fB_before) {
      fprintf(stderr, "FAIL: Gate 4 — Surface B stopped rendering after Surface A detached (%d -> %d)\n",
              fB_before, fB_after);
      return 1;
    }

    // Gate 4c: a surface whose window the host shows only after the app gave its field the focus (a palette opened
    // by a shortcut: what it shows handed over first, its window shown after), twice over, the window hidden between.
    // The frame asked for while the window was out of sight MUST be drawn once it is shown, with no input to wake it,
    // and every key typed then MUST reach the field (the first was lost: the host had not been told of the field).
    {
      NSWindow *winC = [[HostWindow alloc] initWithContentRect:NSMakeRect(780, 100, 300, 500)
                                                   styleMask:style
                                                     backing:NSBackingStoreBuffered
                                                       defer:NO];
      winC.releasedWhenClosed = NO;
      int widC = guest_attach((__bridge void *)winC.contentView, "Late", 0);
      NSView *viewC = widC > 0 ? (__bridge NSView *)guest_view(widC) : nil;
      if (!viewC) {
        fprintf(stderr, "FAIL: Gate 4c — attach into a hidden window failed (wid=%d)\n", widC);
        return 1;
      }
      const char *typed[2] = {"ab", "abcd"};
      unsigned short codes[2][2] = {{0, 11}, {8, 2}};
      for (int round = 0; round < 2; round++) {
        const char *want = typed[round];
        guest_focus(widC, 0);
        guest_focus(widC, 1);
        pump_runloop_ms(60);
        int before = guest_frames(widC);
        [winC orderFront:nil];
        [winC makeFirstResponder:viewC];
        if (!pump_until(2000.0, ^BOOL { return guest_frames(widC) > before; })) {
          fprintf(stderr, "FAIL: Gate 4c — round %d: the frame asked for while hidden was not drawn once shown\n", round);
          return 1;
        }
        type_keys(winC, want + round * 2, codes[round], 2);
        if (!pump_until(2000.0, ^BOOL { return guest_has_ime(widC, want) != 0; })) {
          fprintf(stderr, "FAIL: Gate 4c — round %d: keys typed after the window was shown did not all reach the field (want \"%s\")\n",
                  round, want);
          return 1;
        }
        [winC orderOut:nil];
        pump_runloop_ms(60);
      }
      guest_detach(widC);
      [winC close];
    }

    // Gate 4d: the keys that come before the frame owed has been drawn. As Gate 4c, but nothing turns the run loop
    // between the field being given the focus from outside and the keys: the frame that tells the host of the field
    // has not been drawn when they come. Each MUST still reach the field (the frame owed is drawn before the key is
    // handled): once with the window shown after the focus was given, once with the window already shown.
    {
      NSWindow *winD = [[HostWindow alloc] initWithContentRect:NSMakeRect(780, 100, 300, 500)
                                                   styleMask:style
                                                     backing:NSBackingStoreBuffered
                                                       defer:NO];
      winD.releasedWhenClosed = NO;
      int widD = guest_attach((__bridge void *)winD.contentView, "Early", 0);
      NSView *viewD = widD > 0 ? (__bridge NSView *)guest_view(widD) : nil;
      if (!viewD) {
        fprintf(stderr, "FAIL: Gate 4d — attach into a hidden window failed (wid=%d)\n", widD);
        return 1;
      }
      const unsigned short ab[2] = {0, 11}, cd[2] = {8, 2};
      guest_focus(widD, 1);
      [winD orderFront:nil];
      [winD makeFirstResponder:viewD];
      type_keys(winD, "ab", ab, 2);
      if (!pump_until(2000.0, ^BOOL { return guest_has_ime(widD, "ab") != 0; })) {
        fprintf(stderr, "FAIL: Gate 4d — keys typed as the window was shown, before its first frame, did not all reach the field (want \"ab\")\n");
        return 1;
      }
      guest_focus(widD, 0);
      if (!pump_until(2000.0, ^BOOL { return ![[viewD valueForKey:@"imeActive"] boolValue]; })) {
        fprintf(stderr, "FAIL: Gate 4d — the field let go of from outside was never told the host\n");
        return 1;
      }
      guest_focus(widD, 1);
      type_keys(winD, "cd", cd, 2);
      if (!pump_until(2000.0, ^BOOL { return guest_has_ime(widD, "abcd") != 0; })) {
        fprintf(stderr, "FAIL: Gate 4d — keys typed right after the field was given the focus from outside did not all reach it (want \"abcd\")\n");
        return 1;
      }
      // And the other way: a frame owed for something else (what the surface shows changed from outside, nothing of
      // the keyboard's with it; a motion under way is the same) is the display's next as ever. A key that comes
      // then MUST draw none of its own.
      if (!pump_until(2000.0, ^BOOL { return ![[viewD valueForKey:@"wantFrame"] boolValue]; })) {
        fprintf(stderr, "FAIL: Gate 4d — the surface never came to rest\n");
        return 1;
      }
      guest_poke(widD);
      int owedAt = guest_frames(widD);
      if (![[viewD valueForKey:@"wantFrame"] boolValue]) {
        fprintf(stderr, "FAIL: Gate 4d — a change handed over from outside asked for no frame\n");
        return 1;
      }
      const unsigned short ef[2] = {14, 3};
      type_keys(winD, "ef", ef, 2);
      int drawnByKeys = guest_frames(widD) - owedAt;
      if (drawnByKeys != 0 || !pump_until(2000.0, ^BOOL { return guest_has_ime(widD, "abcdef") != 0; })) {
        fprintf(stderr, "FAIL: Gate 4d — keys with nothing of the input method owed drew %d frame(s) of their own (want 0, and \"abcdef\" typed)\n",
                drawnByKeys);
        return 1;
      }
      guest_detach(widD);
      [winD close];
    }

    // Gate 4e: the host's receipt of a surface's next frame presented (mb_embed_request_presented), as a host that
    // keeps a control of its own over a surface till its content is presented uses it. Each (wid, ticket) told exactly
    // once where it is told: (1) at rest, content unchanged, by the frame the ask asked, no frames asked after it; (2)
    // withdrawn at once: never; (3) withdrawn and asked again: only the new one; (4) its window put away: not while
    // away, once shown; (4b) the host's view holding it hidden: not while hidden, once shown; (5) continuous changes:
    // once; (6) two surfaces, one detached from inside its own receipt: each its own ticket once; (7) a surface
    // detached and its slot given to another: the old ticket never, the new surface's own once. None comes inside a
    // call of the host's into the library (none of them runs the run loop). (A GPU failure's frame and its retry:
    // packages/host/tests/apple_render_batch_test.m presented_receipt.)
    {
      rc_detach = guest_detach;
      set_presented(rc_told);
      // (each step's time said as it begins, flushed: where a slow runner spends the gate)
      NSTimeInterval rc_t0 = NSProcessInfo.processInfo.systemUptime;
#define RC_STEP(name) \
  printf("Gate 4e %s at %.0f ms\n", name, (NSProcessInfo.processInfo.systemUptime - rc_t0) * 1000.0), fflush(stdout)
      pump_runloop_ms(150);
      // (1) (twice: at rest, and with a frame asked before the ticket 0.3 s overdue, as a runner stalled for so long
      // leaves one: the ask itself draws that frame (requestFrame's wedged link), begun after it and so the ticket's.
      // The frames are counted from before the ask, then)
      for (int overdue = 0; overdue < 2; overdue++) {
        RC_STEP(overdue ? "(1) overdue" : "(1)");
        if (overdue) {
          guest_poke(widB);
          usleep(300 * 1000);
        }
        rc_n = 0;
        int fB0 = guest_frames(widB);
        rc_in_call = 1;
        uint64_t t1 = request_presented(widB);
        rc_in_call = 0;
        int in_call = guest_frames(widB) - fB0;
        (void)rc_wait(^BOOL { return rc_n > 0; });
        int fB1 = guest_frames(widB);
        pump_runloop_ms(250);
        if (t1 == 0 || request_presented(0) != 0 || request_presented(9999) != 0 || rc_n != 1 ||
            rc_count(widB, t1) != 1 || fB1 <= fB0 || guest_frames(widB) - fB1 > 1 || (overdue && in_call != 1)) {
          fprintf(stderr, "FAIL: Gate 4e(1) — %s: ticket %llu told %d of %d, frames %d (+%d in the ask) -> %d -> %d"
                  RC_WAITED "\n", overdue ? "a frame overdue" : "at rest", (unsigned long long)t1, rc_count(widB, t1),
                  rc_n, fB0, in_call, fB1, guest_frames(widB), rc_waited_ms, RC_WAIT_MS);
          return 1;
        }
      }
      // (2)
      RC_STEP("(2)");
      rc_n = 0;
      uint64_t t2 = request_presented(widB);
      cancel_presented(widB, t2);
      pump_runloop_ms(250);
      if (t2 == 0 || rc_n != 0) {
        fprintf(stderr, "FAIL: Gate 4e(2) — a withdrawn ticket was told (%d)\n", rc_n);
        return 1;
      }
      // (3)
      RC_STEP("(3)");
      uint64_t t3a = request_presented(widB);
      cancel_presented(widB, t3a);
      uint64_t t3b = request_presented(widB);
      (void)rc_wait(^BOOL { return rc_n > 0; });
      pump_runloop_ms(150);
      if (rc_n != 1 || rc_count(widB, t3b) != 1 || rc_count(widB, t3a) != 0) {
        fprintf(stderr, "FAIL: Gate 4e(3) — asked again after a withdrawal: told %d, new %d, old %d (want 1, 1, 0)"
                RC_WAITED "\n", rc_n, rc_count(widB, t3b), rc_count(widB, t3a), rc_waited_ms, RC_WAIT_MS);
        return 1;
      }
      // (4)
      RC_STEP("(4)");
      rc_n = 0;
      [winB orderOut:nil];
      pump_runloop_ms(50);
      uint64_t t4 = request_presented(widB);
      pump_runloop_ms(250);
      int told_hidden = rc_n;
      [winB orderFront:nil];
      (void)rc_wait(^BOOL { return rc_n > 0; });
      pump_runloop_ms(150);
      if (told_hidden != 0 || rc_n != 1 || rc_count(widB, t4) != 1) {
        fprintf(stderr, "FAIL: Gate 4e(4) — put away: told %d while away, %d after shown, its ticket %d" RC_WAITED "\n",
                told_hidden, rc_n, rc_count(widB, t4), rc_waited_ms, RC_WAIT_MS);
        return 1;
      }
      // (4b) the host's own view holding the surface hidden (an ancestor of it): its frames carry no receipt, none
      // told; shown again, told once with nothing else asked
      RC_STEP("(4b)");
      rc_n = 0;
      NSView *hostView = winB.contentView;
      hostView.hidden = YES;
      pump_runloop_ms(50);
      uint64_t t4b = request_presented(widB);
      pump_runloop_ms(300);
      int told_hid = rc_n;
      hostView.hidden = NO;
      (void)rc_wait(^BOOL { return rc_n > 0; });
      pump_runloop_ms(150);
      if (told_hid != 0 || rc_n != 1 || rc_count(widB, t4b) != 1) {
        fprintf(stderr, "FAIL: Gate 4e(4b) — host view hidden: told %d while hidden (want 0), %d after shown, its ticket "
                "%d (want 1, 1)" RC_WAITED "\n", told_hid, rc_n, rc_count(widB, t4b), rc_waited_ms, RC_WAIT_MS);
        return 1;
      }
      // (5)
      RC_STEP("(5)");
      rc_n = 0;
      uint64_t t5 = request_presented(widB);
      for (int k = 0; k < 12; k++) {
        guest_poke(widB);
        pump_runloop_ms(16);
      }
      (void)rc_wait(^BOOL { return rc_n > 0; });
      pump_runloop_ms(150);
      if (rc_n != 1 || rc_count(widB, t5) != 1) {
        fprintf(stderr, "FAIL: Gate 4e(5) — continuous changes: told %d, its ticket %d (want 1, 1)" RC_WAITED "\n",
                rc_n, rc_count(widB, t5), rc_waited_ms, RC_WAIT_MS);
        return 1;
      }
      // (6)
      RC_STEP("(6)");
      NSWindow *winE = [[HostWindow alloc] initWithContentRect:NSMakeRect(780, 100, 260, 300)
                                                   styleMask:style
                                                     backing:NSBackingStoreBuffered
                                                       defer:NO];
      winE.releasedWhenClosed = NO;
      [winE orderFront:nil];
      int widE = guest_attach((__bridge void *)winE.contentView, "Receipt-E", 0);
      (void)rc_wait(^BOOL { return widE > 0 && guest_frames(widE) > 0; });
      if (widE <= 0 || widE == widB || guest_frames(widE) <= 0) {
        fprintf(stderr, "FAIL: Gate 4e(6) — surface E not attached or drew nothing (wid %d)" RC_WAITED "\n", widE,
                rc_waited_ms, RC_WAIT_MS);
        return 1;
      }
      rc_n = 0;
      uint64_t tE = request_presented(widE);
      uint64_t tB = request_presented(widB);
      rc_detach_wid = widE;
      (void)rc_wait(^BOOL { return rc_n >= 2; });
      pump_runloop_ms(150);
      if (tE == 0 || tB == 0 || tE == tB || rc_n != 2 || rc_count(widE, tE) != 1 || rc_count(widB, tB) != 1 ||
          rc_detach_wid != 0 || request_presented(widE) != 0) {
        fprintf(stderr, "FAIL: Gate 4e(6) — two surfaces: told %d, E's %d, B's %d (want 2, 1, 1), E detached in its "
                "receipt %d" RC_WAITED "\n", rc_n, rc_count(widE, tE), rc_count(widB, tB), rc_detach_wid == 0,
                rc_waited_ms, RC_WAIT_MS);
        return 1;
      }
      // (7)
      RC_STEP("(7)");
      int widF = guest_attach((__bridge void *)winE.contentView, "Receipt-F", 0);
      (void)rc_wait(^BOOL { return widF > 0 && guest_frames(widF) > 0; });
      if (widF <= 0 || guest_frames(widF) <= 0) {
        fprintf(stderr, "FAIL: Gate 4e(7) — surface F not attached or drew nothing (wid %d)" RC_WAITED "\n", widF,
                rc_waited_ms, RC_WAIT_MS);
        return 1;
      }
      rc_n = 0;
      uint64_t tF = request_presented(widF);
      rc_in_call = 1;
      guest_detach(widF);
      int widG = guest_attach((__bridge void *)winE.contentView, "Receipt-G", 0);
      rc_in_call = 0;
      (void)rc_wait(^BOOL { return widG > 0 && guest_frames(widG) > 0; });
      pump_runloop_ms(200);
      if (tF == 0 || widG != widF || guest_frames(widG) <= 0 || rc_n != 0) {
        fprintf(stderr, "FAIL: Gate 4e(7) — ticket %llu of detached wid %d: given to %d (want the same), G drew %d, "
                "told %d (want 0)" RC_WAITED "\n", (unsigned long long)tF, widF, widG, guest_frames(widG), rc_n,
                rc_waited_ms, RC_WAIT_MS);
        return 1;
      }
      uint64_t tG = request_presented(widG);
      (void)rc_wait(^BOOL { return rc_n > 0; });
      pump_runloop_ms(150);
      if (tG == 0 || tG == tF || rc_n != 1 || rc_count(widG, tG) != 1 || rc_count(widF, tF) != 0) {
        fprintf(stderr, "FAIL: Gate 4e(7) — G's own ticket: told %d, G's %d, F's old %d (want 1, 1, 0)" RC_WAITED "\n",
                rc_n, rc_count(widG, tG), rc_count(widF, tF), rc_waited_ms, RC_WAIT_MS);
        return 1;
      }
      guest_detach(widG);
      [winE close];
      if (rc_told_in_call != 0) {
        fprintf(stderr, "FAIL: Gate 4e — %d receipt(s) told inside a call into the library\n", rc_told_in_call);
        return 1;
      }
      set_presented(NULL);
      RC_STEP("end");
#undef RC_STEP
      printf("Gate 4e receipts ok (at rest, withdrawn, asked again, put away, continuous, two surfaces + detach in "
             "receipt, slot reused)\n");
    }

    // Gate 4f: mb_embed_present_now synchronously renders & commits a fresh frame on a warm-hidden
    // NSWindow (!winB.isVisible) before orderFront, and rejects invalid wids with 0.
    {
      if (present_now(0) != 0 || present_now(-1) != 0 || present_now(999) != 0) {
        fprintf(stderr, "FAIL: Gate 4f — invalid wids must return 0 (0=%d -1=%d 999=%d)\n",
                present_now(0), present_now(-1), present_now(999));
        return 1;
      }
      [winB orderOut:nil];
      pump_runloop_ms(50);
      if (winB.isVisible) {
        fprintf(stderr, "FAIL: Gate 4f — winB should be hidden after orderOut\n");
        return 1;
      }
      guest_poke(widB);
      int fB_pre = guest_frames(widB);
      int32_t pn_ok = present_now(widB);
      int fB_post = guest_frames(widB);
      if (pn_ok != 1 || fB_post <= fB_pre) {
        fprintf(stderr, "FAIL: Gate 4f — mb_embed_present_now on warm-hidden window failed (ret=%d frames %d -> %d)\n",
                pn_ok, fB_pre, fB_post);
        return 1;
      }
      [winB orderFront:nil];
      pump_runloop_ms(50);
      printf("Gate 4f present_now ok (invalid wids -> 0, warm-hidden orderOut -> 1, frames %d -> %d)\n",
             fB_pre, fB_post);
    }

    // Gate 4g: app_visible follows the host's window, as it does a window of the app's own: minimized, hidden, the
    // surface's view hidden in it. Told with no word from the host, and drawn again once back.
    {
      frames_fn0 guest_app_visible = (frames_fn0)dlsym(lib, "guest_embed_app_visible");
      if (!guest_app_visible) {
        fprintf(stderr, "FAIL: Gate 4g — missing guest_embed_app_visible\n");
        return 1;
      }
      [winA orderOut:nil];
      winB.styleMask |= NSWindowStyleMaskMiniaturizable;
      [winB makeKeyAndOrderFront:nil];
      // (covered by another program's window: only what hides it is asked then)
      for (int i = 0; i < 100 && !(winB.occlusionState & NSWindowOcclusionStateVisible); i++) pump_runloop_ms(20);
      int seen = (winB.occlusionState & NSWindowOcclusionStateVisible) != 0;
      NSView *viewB = (__bridge NSView *)guest_view(widB);
      const char *said[] = {"minimized", "hidden", "its view hidden"};
      int bad = 0;
      for (int c = 0; c < 3; c++) {
        for (int i = 0; i < 100 && guest_app_visible() != seen; i++) pump_runloop_ms(20);
        int before = guest_app_visible();
        if (c == 0) [winB miniaturize:nil];
        else if (c == 1) [winB orderOut:nil];
        else viewB.hidden = YES;
        for (int i = 0; i < 100 && guest_app_visible() != 0; i++) pump_runloop_ms(20);
        int away = guest_app_visible(), f = guest_frames(widB);
        if (c == 0) [winB deminiaturize:nil];
        else if (c == 1) [winB orderFront:nil];
        else viewB.hidden = NO;
        for (int i = 0; i < 100 && (guest_app_visible() != seen || guest_frames(widB) <= f); i++) pump_runloop_ms(20);
        int back = guest_app_visible();
        printf("Gate 4g app_visible, window %s: %d -> %d -> %d (want %d, 0, %d), %d frame(s) once back\n", said[c], before,
               away, back, seen, seen, guest_frames(widB) - f);
        // (its view back in a window said covered all along: nothing changed for the app, no frame asked)
        bad |= before != seen || away != 0 || back != seen || ((seen || c < 2) && guest_frames(widB) <= f);
      }
      if (bad) {
        fprintf(stderr, "FAIL: Gate 4g — app_visible did not follow the host's window\n");
        return 1;
      }
      [winA orderFront:nil];
    }

    // Gate 4h: a surface its host keeps out of sight from the start, a web page in it: its tree made and the page up,
    // sized and heard with nothing asking, nothing presented and nothing built at rest; a page that does not stop
    // talking building no more often than away_frames.h has it; what it shows changed there, its size too, then shown:
    // its first frame presented whole, the page told its size. In a window not shown, and in one of no size.
    {
      frames_fn guest_made = (frames_fn)dlsym(lib, "guest_embed_made");
      frames_fn guest_page_width = (frames_fn)dlsym(lib, "guest_embed_page_width");
      frames_fn guest_page_said = (frames_fn)dlsym(lib, "guest_embed_page_said");
      focus_fn guest_page_chat = (focus_fn)dlsym(lib, "guest_embed_page_chat");
      frames_fn guest_presents = (frames_fn)dlsym(lib, "guest_embed_presents");
      frames_fn guest_first_whole = (frames_fn)dlsym(lib, "guest_embed_first_whole");
      if (!guest_made || !guest_page_width || !guest_page_said || !guest_page_chat || !guest_presents || !guest_first_whole) {
        fprintf(stderr, "FAIL: Gate 4h — missing guest_embed_page_* symbols\n");
        return 1;
      }
      NSWindow *winH = [[HostWindow alloc] initWithContentRect:NSMakeRect(780, 100, 320, 400) styleMask:style
                                                     backing:NSBackingStoreBuffered defer:NO];
      winH.releasedWhenClosed = NO;
      NSView *none = [[NSView alloc] initWithFrame:NSZeroRect];
      int widH = guest_attach((__bridge void *)winH.contentView, "HiddenPage", 0);
      int widN = guest_attach((__bridge void *)none, "HiddenPage", 0);
      if (widH <= 0 || widN <= 0) {
        fprintf(stderr, "FAIL: Gate 4h — attach out of sight failed (%d, %d)\n", widH, widN);
        return 1;
      }
      BOOL up = pump_until(15000.0, ^BOOL { return guest_page_width(widH) == 320 && guest_page_width(widN) == 240; });
      if (!up || guest_made(widH) != 1 || guest_made(widN) != 1 || guest_presents(widH) + guest_presents(widN) != 0) {
        fprintf(stderr, "FAIL: Gate 4h — out of sight: trees made %d, %d (want 1, 1), pages %d, %d wide (want 320, 240), "
                "frames %d, %d, presented %d, %d (want 0)\n", guest_made(widH), guest_made(widN), guest_page_width(widH),
                guest_page_width(widN), guest_frames(widH), guest_frames(widN), guest_presents(widH), guest_presents(widN));
        return 1;
      }
      pump_runloop_ms(300);
      int restH = guest_frames(widH), restN = guest_frames(widN);
      pump_runloop_ms(300);
      if (guest_frames(widH) != restH || guest_frames(widN) != restN) {
        fprintf(stderr, "FAIL: Gate 4h — at rest out of sight, built %d and %d frames more (want 0)\n",
                guest_frames(widH) - restH, guest_frames(widN) - restN);
        return 1;
      }
      int saidH = guest_page_said(widH);
      NSTimeInterval talk0 = NSProcessInfo.processInfo.systemUptime;
      guest_page_chat(widH, 2000);
      pump_runloop_ms(2300);
      double talked = NSProcessInfo.processInfo.systemUptime - talk0;
      int builtH = guest_frames(widH) - restH, wordsH = guest_page_said(widH) - saidH;
      if (wordsH < 100 || builtH > 62 + (int)(10.0 * talked) || guest_frames(widN) != restN ||
          guest_presents(widH) != 0) {
        fprintf(stderr, "FAIL: Gate 4h — a page talking for %.1f s: %d words heard (want 100 at least), %d frames built "
                "(at most %d), %d of the other surface's (want 0), %d presented (want 0)\n", talked, wordsH, builtH,
                62 + (int)(10.0 * talked), guest_frames(widN) - restN, guest_presents(widH));
        return 1;
      }
      guest_poke(widH);
      [winH setContentSize:NSMakeSize(420, 460)];
      pump_runloop_ms(60);
      [winH orderFront:nil];
      BOOL shown = pump_until(8000.0, ^BOOL { return guest_presents(widH) > 0 && guest_page_width(widH) == 420; });
      if (!shown || !guest_first_whole(widH)) {
        fprintf(stderr, "FAIL: Gate 4h — shown: %d presented (want 1 at least), the first %s, the page %d wide (want 420)\n",
                guest_presents(widH), guest_first_whole(widH) ? "whole" : "a part only", guest_page_width(widH));
        return 1;
      }
      guest_detach(widN);
      guest_detach(widH);
      [winH close];
      printf("Gate 4h out of sight ok (pages 320 and 240 wide, %d words in %d frames, first presented whole at 420)\n",
             wordsH, builtH);
    }

    // Gate 5: 100 consecutive attach/detach cycles in a loop (slot recycling + leak/crash check).
    for (int i = 0; i < 100; i++) {
      int w = guest_attach((__bridge void *)winA.contentView, "Cycle", i % 2);
      if (w <= 0) {
        fprintf(stderr, "FAIL: Gate 5 — attach failed on cycle %d\n", i);
        return 1;
      }
      if (i % 10 == 0) {
        pump_runloop_ms(20);
      }
      guest_detach(w);
    }

    guest_detach(widB);
    [winA close];
    [winB close];

    printf("{\"ok\":true,\"nsAppUntouched\":true,\"widA\":%d,\"widB\":%d,\"framesA\":%d,\"framesBInitial\":%d,\"framesBAfterDetachA\":%d,\"imeChineseOk\":%s,\"submitOnReturnOk\":%s,\"axKidsA\":%lu,\"axKidsB\":%lu,\"axDistinct\":true,\"cycles100\":true}\n",
           widA, widB, fA, fB_before, fB_after, imeOk ? "true" : "false", submitOk ? "true" : "false",
           (unsigned long)axKidsA.count, (unsigned long)axKidsB.count);
    fflush(stdout);
    // INVAR_EMBED_HOLD_EXIT=1: every surface detached and window closed, stay alive until stdin reaches end of file, so
    // the process's exit (its GPU contexts torn down) comes when the caller says (CI: after the Metal GPU tests that
    // share the runner's paravirtual GPU).
    const char *hold = getenv("INVAR_EMBED_HOLD_EXIT");
    if (hold && hold[0] && strcmp(hold, "0") != 0) {
      char sink[256];
      for (;;) {
        ssize_t n = read(STDIN_FILENO, sink, sizeof(sink));
        if (n == 0 || (n < 0 && errno != EINTR)) break;
      }
    }
    // Note: intentionally do not dlclose (Objective-C classes live for process lifetime).
    return imeOk ? 0 : 1;
  }
}
