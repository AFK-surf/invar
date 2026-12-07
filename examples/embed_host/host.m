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

typedef int (*init_fn)(void);
typedef int (*attach_fn)(void *parent_view, const char *label, int clear_bg);
typedef void (*detach_fn)(int wid);
typedef void *(*view_fn)(int wid);
typedef int (*frames_fn)(int wid);
typedef int (*has_ime_fn)(int wid, const char *expected);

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

static void pump_runloop_ms(double ms) {
  NSDate *until = [NSDate dateWithTimeIntervalSinceNow:ms / 1000.0];
  while ([until timeIntervalSinceNow] > 0) {
    [[NSRunLoop mainRunLoop] runMode:NSDefaultRunLoopMode beforeDate:[NSDate dateWithTimeIntervalSinceNow:0.01]];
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
    if (!guest_init || !guest_attach || !guest_detach || !guest_view || !guest_frames || !guest_has_ime || !guest_has_submitted) {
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
    NSWindow *winA = [[NSWindow alloc] initWithContentRect:NSMakeRect(100, 100, 300, 500)
                                                 styleMask:style
                                                   backing:NSBackingStoreBuffered
                                                     defer:NO];
    winA.releasedWhenClosed = NO;
    winA.title = @"Host Window A";
    [winA orderFront:nil];

    NSWindow *winB = [[NSWindow alloc] initWithContentRect:NSMakeRect(440, 100, 300, 500)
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
    pump_runloop_ms(300);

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

    // Gate 3: Focus TextField in Surface A and commit Chinese IME text via NSTextInputClient.
    NSView *viewA = (__bridge NSView *)guest_view(widA);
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
    [imeA insertText:@"你好Zan" replacementRange:NSMakeRange(NSNotFound, 0)];
    pump_runloop_ms(120);
    int imeOk = guest_has_ime(widA, "你好Zan");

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
    pump_runloop_ms(100);
    int submitOk = guest_has_submitted(widA, "你好Zan");
    if (!submitOk) {
      fprintf(stderr, "FAIL: Gate 3a — lg::TextField on_submit did not fire on Return!\n");
      return 1;
    }

    // Gate 3c: Verify per-window macOS Accessibility (AX) trees are populated & distinct for widA vs widB!
    NSView *viewB = (__bridge NSView *)guest_view(widB);
    (void)[viewA accessibilityChildren];
    (void)[viewB accessibilityChildren];
    pump_runloop_ms(150);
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

    // Gate 4: Detach FIRST surface (widA) and verify surface B keeps rendering fresh frames!
    guest_detach(widA);
    int fB_before = guest_frames(widB);
    // Trigger resize on winB to force fresh frame on Surface B.
    [winB setContentSize:NSMakeSize(340, 520)];
    pump_runloop_ms(200);
    int fB_after = guest_frames(widB);
    if (fB_after <= fB_before) {
      fprintf(stderr, "FAIL: Gate 4 — Surface B stopped rendering after Surface A detached (%d -> %d)\n",
              fB_before, fB_after);
      return 1;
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
    // Note: intentionally do not dlclose (Objective-C classes live for process lifetime).
    return imeOk ? 0 : 1;
  }
}
