// Native macOS host test: hidden embedded surface drag continuation via local event monitor,
// window_state_id bit 4 (16) capture contract, and resignKey / app-hide cancellation.
#import <Cocoa/Cocoa.h>
#import <QuartzCore/QuartzCore.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#define MB_APP_IS_ACTIVE() (1)
#include "mac_app.m"
#include "mac_app_stubs.h"

@interface HiddenDragHostWindow : NSWindow
@property(nonatomic) BOOL fakeKey;
@end
@implementation HiddenDragHostWindow
- (BOOL)isKeyWindow { return self.fakeKey; }
- (BOOL)canBecomeKeyWindow { return YES; }
- (NSWindowOcclusionState)occlusionState { return NSWindowOcclusionStateVisible; }
@end

static void on_frame(int32_t wid, double w, double h, double s, double t) { (void)wid, (void)w, (void)h, (void)s, (void)t; }
static NSMutableString *told;
static NSPoint told_move, told_up;
static NSView *reopen_on_up = nil;
static NSView *reopen_on_move = nil;
static NSView *hide_on_move = nil;
static int cancel_action_mode = 0; // 1=detach+reattach B, 2=hide B, 3=click-through B, 4=reparent B to other window, 5=close window
static NSView *cancel_target_parent = nil;
static NSWindow *cancel_other_win = nil;
static int32_t cancel_target_wid = 0;
static void on_pointer(int32_t wid, int32_t kind, double x, double y, int32_t button) {
  static const char *n[] = {"down", "move", "UP", "CANCEL"};
  if (kind >= 0 && kind <= 3) [told appendFormat:@" %s(%d)", n[kind], wid];
  if (kind == 1) {
    told_move = NSMakePoint(x, y);
    if (reopen_on_move && wid == 1) { reopen_on_move.hidden = NO; reopen_on_move = nil; }
    if (hide_on_move && wid == 1) { hide_on_move.hidden = YES; hide_on_move = nil; }
  }
  if (kind == 2) {
    told_up = NSMakePoint(x, y);
    if (reopen_on_up && wid == 1) { reopen_on_up.hidden = NO; reopen_on_up = nil; }
  }
  if (kind == 3 && wid == 1 && cancel_action_mode != 0) {
    int mode = cancel_action_mode;
    cancel_action_mode = 0;
    if (mode == 1) {
      mb_embed_detach(cancel_target_wid);
      cancel_target_wid = mb_embed_attach((__bridge void *)cancel_target_parent, 0);
    } else if (mode == 2) {
      cancel_target_parent.hidden = YES;
    } else if (mode == 3) {
      mb_embed_set_flags(cancel_target_wid, MB_EMBED_CLICK_THROUGH);
    } else if (mode == 4 && cancel_other_win) {
      [cancel_other_win.contentView addSubview:cancel_target_parent];
    } else if (mode == 5) {
      [cancel_target_parent.window close];
    }
  }
  (void)button;
}
static void on_state(int32_t s) { (void)s; }

static NSEvent *make_ev_num(NSWindow *w, NSEventType t, double x, double y, NSInteger ev_num) {
  return [NSEvent mouseEventWithType:t
                            location:NSMakePoint(x, y)
                       modifierFlags:0
                           timestamp:NSProcessInfo.processInfo.systemUptime
                        windowNumber:w.windowNumber
                             context:nil
                         eventNumber:ev_num
                          clickCount:1
                            pressure:t == NSEventTypeLeftMouseUp ? 0 : 1];
}

static NSEvent *make_ev(NSWindow *w, NSEventType t, double x, double y) {
  static NSInteger n = 0;
  return make_ev_num(w, t, x, y, ++n);
}

static void pump_events(void) {
  for (;;) {
    NSEvent *e = [NSApp nextEventMatchingMask:NSEventMaskAny
                                    untilDate:[NSDate dateWithTimeIntervalSinceNow:0.004]
                                       inMode:NSDefaultRunLoopMode
                                      dequeue:YES];
    if (!e) return;
    [NSApp sendEvent:e];
  }
}

static int failed = 0;
#define CHECK(cond, msg) do { if (!(cond)) { fprintf(stderr, "FAIL: %s (told:%s)\n", msg, told.UTF8String); failed++; } } while (0)

int main(void) {
  alarm(20);
  @autoreleasepool {
    [NSApplication sharedApplication];
    [NSApp setActivationPolicy:NSApplicationActivationPolicyAccessory];
    [NSApp finishLaunching];
    mb_host_set_app_state(on_state);

    // Case 1: Embedded surface hidden mid-drag -> local monitor forwards drag + UP, bit 4 (16) set while hidden.
    told = [NSMutableString string];
    HiddenDragHostWindow *w = [[HiddenDragHostWindow alloc]
        initWithContentRect:NSMakeRect(-20000, -20000, 400, 300)
                  styleMask:NSWindowStyleMaskBorderless
                    backing:NSBackingStoreBuffered
                      defer:NO];
    w.releasedWhenClosed = NO;
    w.alphaValue = 0;
    w.fakeKey = YES;
    w.contentView = [[NSView alloc] initWithFrame:NSMakeRect(0, 0, 400, 300)];
    NSView *pa = [[NSView alloc] initWithFrame:NSMakeRect(0, 0, 150, 300)];
    NSView *pb = [[NSView alloc] initWithFrame:NSMakeRect(150, 0, 250, 300)];
    [w.contentView addSubview:pa];
    [w.contentView addSubview:pb];
    mb_embed_start(on_frame, on_pointer, NULL, NULL, NULL);
    int side = mb_embed_attach((__bridge void *)pa, 0);
    int mainw = mb_embed_attach((__bridge void *)pb, 0);
    [w orderFrontRegardless];
    pump_events();
    [told setString:@""];

    // Case 0: Paired AppKit mouseDown/mouseDragged/mouseUp share the same eventNumber on visible views.
    [NSApp postEvent:make_ev_num(w, NSEventTypeLeftMouseDown, 60, 60, 60) atStart:NO];
    [NSApp postEvent:make_ev_num(w, NSEventTypeLeftMouseUp, 60, 60, 60) atStart:NO];
    pump_events();
    CHECK([told isEqualToString:@" down(1) UP(1)"], "visible paired down/up with same eventNumber");

    [told setString:@""];
    [NSApp postEvent:make_ev_num(w, NSEventTypeLeftMouseDown, 60, 60, 70) atStart:NO];
    [NSApp postEvent:make_ev_num(w, NSEventTypeLeftMouseDragged, 90, 60, 70) atStart:NO];
    [NSApp postEvent:make_ev_num(w, NSEventTypeLeftMouseUp, 110, 60, 70) atStart:NO];
    pump_events();
    CHECK([told isEqualToString:@" down(1) move(1) UP(1)"], "visible paired down/drag/up with same eventNumber");

    // Case 1: Embedded surface hidden mid-drag with shared eventNumber -> local monitor forwards drag + UP, bit 4 (16) set while hidden.
    [told setString:@""];
    [NSApp postEvent:make_ev_num(w, NSEventTypeLeftMouseDown, 60, 60, 90) atStart:NO];
    [NSApp postEvent:make_ev_num(w, NSEventTypeLeftMouseDragged, 90, 60, 90) atStart:NO];
    pump_events();
    CHECK((mb_host_windows(8, side, NULL) & 1) != 0, "side visible before hide");
    CHECK((mb_host_windows(8, side, NULL) & 16) == 0, "bit 4 clear while visible");

    pa.hidden = YES;
    pump_events();
    int ws_hidden = mb_host_windows(8, side, NULL);
    CHECK((ws_hidden & 1) == 0 && (ws_hidden & 16) != 0, "bit 4 set while hidden with active drag monitor");

    [NSApp postEvent:make_ev_num(w, NSEventTypeLeftMouseDragged, 200, 60, 90) atStart:NO];
    [NSApp postEvent:make_ev_num(w, NSEventTypeLeftMouseUp, 240, 60, 90) atStart:NO];
    pump_events();
    int ws_after_up = mb_host_windows(8, side, NULL);
    CHECK((ws_after_up & 16) == 0, "bit 4 cleared after UP");
    CHECK([told isEqualToString:@" down(1) move(1) move(1) UP(1)"], "hidden drag forwarded move + UP cleanly without duplicates");

    // Case 1b: External embedder forwarding the same NSEvent to MBView does not double-deliver drag or UP.
    pa.hidden = NO;
    pump_events();
    [told setString:@""];
    [NSApp postEvent:make_ev_num(w, NSEventTypeLeftMouseDown, 60, 60, 95) atStart:NO];
    [NSApp postEvent:make_ev_num(w, NSEventTypeLeftMouseDragged, 90, 60, 95) atStart:NO];
    pump_events();
    pa.hidden = YES;
    pump_events();
    MBView *sideView = win_slot_of(side).view;
    id extMon = [NSEvent addLocalMonitorForEventsMatchingMask:(NSEventMaskLeftMouseDragged | NSEventMaskLeftMouseUp)
                                                      handler:^NSEvent *(NSEvent *ev) {
      if (ev.window == w && sideView) {
        if (ev.type == NSEventTypeLeftMouseDragged) [sideView mouseDragged:ev];
        else if (ev.type == NSEventTypeLeftMouseUp) [sideView mouseUp:ev];
      }
      return ev;
    }];
    [NSApp postEvent:make_ev_num(w, NSEventTypeLeftMouseDragged, 210, 60, 95) atStart:NO];
    [NSApp postEvent:make_ev_num(w, NSEventTypeLeftMouseUp, 250, 60, 95) atStart:NO];
    pump_events();
    [NSEvent removeMonitor:extMon];
    CHECK([told isEqualToString:@" down(1) move(1) move(1) UP(1)"], "external forwarder same-NSEvent dedup");

    // Case 2: Window resigns key while hidden drag is active -> monitor removed, bit 4 cleared, CANCEL sent.
    pa.hidden = NO;
    pump_events();
    [told setString:@""];
    [NSApp postEvent:make_ev(w, NSEventTypeLeftMouseDown, 60, 60) atStart:NO];
    [NSApp postEvent:make_ev(w, NSEventTypeLeftMouseDragged, 90, 60) atStart:NO];
    pump_events();
    pa.hidden = YES;
    pump_events();
    CHECK((mb_host_windows(8, side, NULL) & 16) != 0, "case 2 bit 4 set while hidden");
    w.fakeKey = NO;
    [NSNotificationCenter.defaultCenter postNotificationName:NSWindowDidResignKeyNotification object:w];
    pump_events();
    CHECK((mb_host_windows(8, side, NULL) & 16) == 0, "case 2 bit 4 cleared on resignKey");
    CHECK([told containsString:@" CANCEL(1)"], "case 2 CANCEL sent on resignKey");

    // Case 3: draggingSession ended clears leftDown so hiding and dragging sibling does not steal events.
    w.fakeKey = YES;
    pa.hidden = NO;
    pump_events();
    [told setString:@""];
    [NSApp postEvent:make_ev_num(w, NSEventTypeLeftMouseDown, 60, 60, 110) atStart:NO];
    [NSApp postEvent:make_ev_num(w, NSEventTypeLeftMouseDragged, 90, 60, 110) atStart:NO];
    pump_events();
    NSDraggingSession *nilSession = nil;
    [win_slot_of(side).view draggingSession:nilSession endedAtPoint:NSZeroPoint operation:NSDragOperationNone];
    pa.hidden = YES;
    pump_events();
    CHECK((mb_host_windows(8, side, NULL) & 16) == 0, "case 3 bit 4 clear after draggingSession end");
    [NSApp postEvent:make_ev_num(w, NSEventTypeLeftMouseDown, 200, 60, 115) atStart:NO];
    [NSApp postEvent:make_ev_num(w, NSEventTypeLeftMouseDragged, 230, 60, 115) atStart:NO];
    [NSApp postEvent:make_ev_num(w, NSEventTypeLeftMouseUp, 240, 60, 115) atStart:NO];
    pump_events();
    CHECK([told isEqualToString:@" down(1) move(1) CANCEL(1) down(2) move(2) UP(2)"],
          "case 3 sibling drag unaffected after draggingSession end");

    // Case 4: Removing parent view from window mid-drag cancels capture and does not linger after re-adding.
    pa.hidden = NO;
    pump_events();
    [told setString:@""];
    [NSApp postEvent:make_ev_num(w, NSEventTypeLeftMouseDown, 60, 60, 120) atStart:NO];
    [NSApp postEvent:make_ev_num(w, NSEventTypeLeftMouseDragged, 90, 60, 120) atStart:NO];
    pump_events();
    [pa removeFromSuperview];
    pump_events();
    CHECK((mb_host_windows(8, side, NULL) & 16) == 0, "case 4 bit 4 clear after removeFromSuperview");
    CHECK([told containsString:@" CANCEL(1)"], "case 4 CANCEL sent on removeFromSuperview");
    [NSApp postEvent:make_ev_num(w, NSEventTypeLeftMouseDragged, 210, 60, 120) atStart:NO];
    [NSApp postEvent:make_ev_num(w, NSEventTypeLeftMouseUp, 240, 60, 120) atStart:NO];
    pump_events();
    [w.contentView addSubview:pa];
    pump_events();
    CHECK((mb_host_windows(8, side, NULL) & 16) == 0, "case 4 bit 4 stays clear after re-add");

    // Case 5: The embedder folds or moves the surface's box as it hides it (a collapsed sidebar): what comes meanwhile is
    // told where the surface was seen last, not by the frame it has by then.
    static const char *folds[] = {"case 5 hidden, then folded", "case 5 folded, then hidden", "case 5 hidden and moved aside"};
    for (int how = 0; how < 3; ++how) {
      NSRect was = pa.frame;
      pa.hidden = NO;
      pump_events();
      [told setString:@""];
      [NSApp postEvent:make_ev_num(w, NSEventTypeLeftMouseDown, 60, 60, 130 + how) atStart:NO];
      [NSApp postEvent:make_ev_num(w, NSEventTypeLeftMouseDragged, 90, 60, 130 + how) atStart:NO];
      pump_events();
      if (how == 1) pa.frame = NSZeroRect;
      pa.hidden = YES;
      if (how == 0) pa.frame = NSZeroRect;
      if (how == 2) [pa setFrameOrigin:NSMakePoint(-150, 0)];
      pump_events();
      [NSApp postEvent:make_ev_num(w, NSEventTypeLeftMouseDragged, 200, 60, 130 + how) atStart:NO];
      [NSApp postEvent:make_ev_num(w, NSEventTypeLeftMouseUp, 240, 60, 130 + how) atStart:NO];
      pump_events();
      [told appendFormat:@" move at %g,%g up at %g,%g", told_move.x, told_move.y, told_up.x, told_up.y];
      CHECK([told isEqualToString:@" down(1) move(1) move(1) UP(1) move at 200,240 up at 240,240"], folds[how]);
      pa.frame = was;
    }

    // Case 6: A drag on a surface that is shown goes on as the window loses the keys.
    pa.hidden = NO;
    pump_events();
    [told setString:@""];
    [NSApp postEvent:make_ev_num(w, NSEventTypeLeftMouseDown, 60, 60, 140) atStart:NO];
    [NSApp postEvent:make_ev_num(w, NSEventTypeLeftMouseDragged, 90, 60, 140) atStart:NO];
    pump_events();
    w.fakeKey = NO;
    [NSNotificationCenter.defaultCenter postNotificationName:NSWindowDidResignKeyNotification object:w];
    [NSApp postEvent:make_ev_num(w, NSEventTypeLeftMouseDragged, 100, 60, 140) atStart:NO];
    [NSApp postEvent:make_ev_num(w, NSEventTypeLeftMouseUp, 110, 60, 140) atStart:NO];
    pump_events();
    CHECK([told isEqualToString:@" down(1) move(1) move(1) UP(1)"], "case 6 visible drag kept as the window loses key");
    w.fakeKey = YES;

    // Case 7: The embedder's own relay hands the hidden view a copy of each event: told once each.
    [told setString:@""];
    [NSApp postEvent:make_ev_num(w, NSEventTypeLeftMouseDown, 60, 60, 150) atStart:NO];
    [NSApp postEvent:make_ev_num(w, NSEventTypeLeftMouseDragged, 90, 60, 150) atStart:NO];
    pump_events();
    pa.hidden = YES;
    pump_events();
    extMon = [NSEvent addLocalMonitorForEventsMatchingMask:(NSEventMaskLeftMouseDragged | NSEventMaskLeftMouseUp)
                                                   handler:^NSEvent *(NSEvent *ev) {
      NSEvent *copy = [NSEvent mouseEventWithType:ev.type location:ev.locationInWindow modifierFlags:0 timestamp:ev.timestamp
                                     windowNumber:ev.windowNumber context:nil eventNumber:ev.eventNumber clickCount:1 pressure:1];
      if (ev.type == NSEventTypeLeftMouseDragged) [sideView mouseDragged:copy];
      else [sideView mouseUp:copy];
      return ev;
    }];
    [NSApp postEvent:make_ev_num(w, NSEventTypeLeftMouseDragged, 210, 60, 150) atStart:NO];
    [NSApp postEvent:make_ev_num(w, NSEventTypeLeftMouseUp, 250, 60, 150) atStart:NO];
    pump_events();
    [NSEvent removeMonitor:extMon];
    CHECK([told isEqualToString:@" down(1) move(1) move(1) UP(1)"], "case 7 a relay's copies told once");

    // Case 8: The up never came (a menu's loop took it) and a neighbour is pressed: the old press is called off, nothing
    // of the neighbour's told to the hidden surface.
    pa.hidden = NO;
    pump_events();
    [told setString:@""];
    [NSApp postEvent:make_ev_num(w, NSEventTypeLeftMouseDown, 60, 60, 160) atStart:NO];
    [NSApp postEvent:make_ev_num(w, NSEventTypeLeftMouseDragged, 90, 60, 160) atStart:NO];
    pump_events();
    pa.hidden = YES;
    pump_events();
    [NSApp postEvent:make_ev_num(w, NSEventTypeLeftMouseDown, 200, 60, 161) atStart:NO];
    [NSApp postEvent:make_ev_num(w, NSEventTypeLeftMouseDragged, 230, 60, 161) atStart:NO];
    [NSApp postEvent:make_ev_num(w, NSEventTypeLeftMouseUp, 240, 60, 161) atStart:NO];
    pump_events();
    CHECK([told isEqualToString:@" down(1) move(1) CANCEL(1) down(2) move(2) UP(2)"], "case 8 a neighbour's drag its own");

    // Case 9: Sibling press invalidates stale visible leftDown; cancel clears primary hitButtonMask.
    pa.hidden = NO;
    pump_events();
    double hitRect[] = {0, 0, 80, 280};
    mb_host_window_set_hit_rects(side, hitRect, 1);
    [told setString:@""];
    [NSApp postEvent:make_ev_num(w, NSEventTypeLeftMouseDown, 40, 60, 170) atStart:NO];
    [NSApp postEvent:make_ev_num(w, NSEventTypeLeftMouseDragged, 65, 60, 170) atStart:NO];
    pump_events();
    pa.hidden = YES; pump_events(); pa.hidden = NO; pump_events();
    [NSApp postEvent:make_ev_num(w, NSEventTypeLeftMouseDown, 200, 60, 171) atStart:NO];
    pa.hidden = YES; pump_events();
    [NSApp postEvent:make_ev_num(w, NSEventTypeLeftMouseDragged, 230, 60, 171) atStart:NO];
    [NSApp postEvent:make_ev_num(w, NSEventTypeLeftMouseUp, 240, 60, 171) atStart:NO];
    pump_events();
    CHECK([told isEqualToString:@" down(1) move(1) CANCEL(1) down(2) move(2) UP(2)"], "case 9 sibling press cancels stale visible owner");
    CHECK(win_slot_of(side).hitButtonMask == 0 && !win_slot_of(side).hitDragActive, "case 9 primary hit mask cleared on cancel");
    mb_host_window_set_hit_rects(side, NULL, 0);

    // Case 10: Scaled parent folded to NSZeroRect preserves full 2D window->view affine transform.
    pa.hidden = NO;
    NSRect origFrame = pa.frame;
    pa.bounds = NSMakeRect(0, 0, 75, 150);
    pump_events();
    NSPoint expectMove = [sideView convertPoint:NSMakePoint(200, 60) fromView:nil];
    NSPoint expectUp = [sideView convertPoint:NSMakePoint(240, 60) fromView:nil];
    [told setString:@""];
    [NSApp postEvent:make_ev_num(w, NSEventTypeLeftMouseDown, 60, 60, 180) atStart:NO];
    [NSApp postEvent:make_ev_num(w, NSEventTypeLeftMouseDragged, 90, 60, 180) atStart:NO];
    pump_events();
    pa.hidden = YES; pa.frame = NSZeroRect; pump_events();
    [NSApp postEvent:make_ev_num(w, NSEventTypeLeftMouseDragged, 200, 60, 180) atStart:NO];
    [NSApp postEvent:make_ev_num(w, NSEventTypeLeftMouseUp, 240, 60, 180) atStart:NO];
    pump_events();
    CHECK(fabs(told_move.x - expectMove.x) < 0.01 && fabs(told_move.y - expectMove.y) < 0.01 &&
          fabs(told_up.x - expectUp.x) < 0.01 && fabs(told_up.y - expectUp.y) < 0.01,
          "case 10 scaled parent transform preserved");
    pa.frame = origFrame; pa.bounds = NSMakeRect(0, 0, origFrame.size.width, origFrame.size.height);

    // Case 11: Visible view keeps same-timestamp distinct MOVEs; hidden timestamp==0 relay deduplicates to 1M+1U.
    pa.hidden = NO; pump_events();
    [told setString:@""];
    NSTimeInterval sameTs = NSProcessInfo.processInfo.systemUptime;
    [sideView mouseDown:[NSEvent mouseEventWithType:NSEventTypeLeftMouseDown location:NSMakePoint(60, 60) modifierFlags:0 timestamp:sameTs windowNumber:w.windowNumber context:nil eventNumber:190 clickCount:1 pressure:1]];
    [sideView mouseDragged:[NSEvent mouseEventWithType:NSEventTypeLeftMouseDragged location:NSMakePoint(80, 60) modifierFlags:0 timestamp:sameTs + 0.01 windowNumber:w.windowNumber context:nil eventNumber:190 clickCount:1 pressure:1]];
    [sideView mouseDragged:[NSEvent mouseEventWithType:NSEventTypeLeftMouseDragged location:NSMakePoint(110, 60) modifierFlags:0 timestamp:sameTs + 0.01 windowNumber:w.windowNumber context:nil eventNumber:190 clickCount:1 pressure:1]];
    [sideView mouseUp:[NSEvent mouseEventWithType:NSEventTypeLeftMouseUp location:NSMakePoint(120, 60) modifierFlags:0 timestamp:sameTs + 0.01 windowNumber:w.windowNumber context:nil eventNumber:190 clickCount:1 pressure:0]];
    CHECK([told isEqualToString:@" down(1) move(1) move(1) UP(1)"], "case 11a visible same-timestamp distinct moves preserved");

    [told setString:@""];
    [NSApp postEvent:make_ev_num(w, NSEventTypeLeftMouseDown, 60, 60, 195) atStart:NO];
    [NSApp postEvent:make_ev_num(w, NSEventTypeLeftMouseDragged, 90, 60, 195) atStart:NO];
    pump_events();
    pa.hidden = YES; pump_events();
    extMon = [NSEvent addLocalMonitorForEventsMatchingMask:(NSEventMaskLeftMouseDragged | NSEventMaskLeftMouseUp)
                                                   handler:^NSEvent *(NSEvent *ev) {
      NSEvent *copy = [NSEvent mouseEventWithType:ev.type location:ev.locationInWindow modifierFlags:0 timestamp:0
                                     windowNumber:ev.windowNumber context:nil eventNumber:ev.eventNumber clickCount:1 pressure:1];
      if (ev.type == NSEventTypeLeftMouseDragged) [sideView mouseDragged:copy];
      else [sideView mouseUp:copy];
      return ev;
    }];
    [NSApp postEvent:[NSEvent mouseEventWithType:NSEventTypeLeftMouseDragged location:NSMakePoint(200, 60) modifierFlags:0 timestamp:0 windowNumber:w.windowNumber context:nil eventNumber:195 clickCount:1 pressure:1] atStart:NO];
    [NSApp postEvent:[NSEvent mouseEventWithType:NSEventTypeLeftMouseUp location:NSMakePoint(240, 60) modifierFlags:0 timestamp:0 windowNumber:w.windowNumber context:nil eventNumber:195 clickCount:1 pressure:0] atStart:NO];
    pump_events();
    [NSEvent removeMonitor:extMon];
    CHECK([told isEqualToString:@" down(1) move(1) move(1) UP(1)"], "case 11b hidden timestamp==0 relay deduplicated");

    // Case 12: Window loses key before hide -> hide cancels immediately (aligned with remote host).
    pa.hidden = NO; pump_events();
    [told setString:@""];
    [NSApp postEvent:make_ev_num(w, NSEventTypeLeftMouseDown, 60, 60, 200) atStart:NO];
    [NSApp postEvent:make_ev_num(w, NSEventTypeLeftMouseDragged, 90, 60, 200) atStart:NO];
    pump_events();
    w.fakeKey = NO;
    pa.hidden = YES; pump_events();
    CHECK((mb_host_windows(8, side, NULL) & 16) == 0 && [told containsString:@" CANCEL(1)"], "case 12 key lost before hide cancels");
    w.fakeKey = YES;

    // Case 13: Stale visible press on A cancelled before ctrl-click on sibling B hides A.
    pa.hidden = NO; pump_events();
    [told setString:@""];
    [NSApp postEvent:make_ev_num(w, NSEventTypeLeftMouseDown, 60, 60, 210) atStart:NO];
    [NSApp postEvent:make_ev_num(w, NSEventTypeLeftMouseDragged, 90, 60, 210) atStart:NO];
    pump_events();
    [NSApp postEvent:[NSEvent mouseEventWithType:NSEventTypeLeftMouseDown location:NSMakePoint(220, 60) modifierFlags:NSEventModifierFlagControl
                                       timestamp:NSProcessInfo.processInfo.systemUptime windowNumber:w.windowNumber context:nil eventNumber:211 clickCount:1 pressure:1] atStart:NO];
    pump_events();
    pa.hidden = YES; pump_events();
    [NSApp postEvent:[NSEvent mouseEventWithType:NSEventTypeLeftMouseDragged location:NSMakePoint(240, 60) modifierFlags:NSEventModifierFlagControl
                                       timestamp:NSProcessInfo.processInfo.systemUptime windowNumber:w.windowNumber context:nil eventNumber:211 clickCount:1 pressure:1] atStart:NO];
    [NSApp postEvent:[NSEvent mouseEventWithType:NSEventTypeLeftMouseUp location:NSMakePoint(260, 60) modifierFlags:NSEventModifierFlagControl
                                       timestamp:NSProcessInfo.processInfo.systemUptime windowNumber:w.windowNumber context:nil eventNumber:211 clickCount:1 pressure:0] atStart:NO];
    pump_events();
    CHECK([told isEqualToString:@" down(1) move(1) CANCEL(1) down(2) move(2) UP(2)"], "case 13 ctrl-click on sibling cancels stale press before hide");

    // Case 14: UP callback re-shows surface while relay also forwards UP -> UP delivered once.
    pa.hidden = NO; pump_events();
    [told setString:@""];
    [NSApp postEvent:make_ev_num(w, NSEventTypeLeftMouseDown, 60, 60, 220) atStart:NO];
    [NSApp postEvent:make_ev_num(w, NSEventTypeLeftMouseDragged, 90, 60, 220) atStart:NO];
    pump_events();
    pa.hidden = YES; pump_events();
    reopen_on_up = pa;
    NSEvent *upEv = make_ev_num(w, NSEventTypeLeftMouseUp, 240, 60, 220);
    [NSApp postEvent:upEv atStart:NO]; pump_events();
    [sideView mouseUp:upEv];
    CHECK([told isEqualToString:@" down(1) move(1) UP(1)"], "case 14 reopen-on-up with relay delivers UP once");

    // Case 15: Space change keeps drag when visible, cancels when hidden.
    pa.hidden = NO; pump_events();
    [told setString:@""];
    [NSApp postEvent:make_ev_num(w, NSEventTypeLeftMouseDown, 60, 60, 230) atStart:NO];
    [NSApp postEvent:make_ev_num(w, NSEventTypeLeftMouseDragged, 90, 60, 230) atStart:NO];
    pump_events();
    [NSWorkspace.sharedWorkspace.notificationCenter postNotificationName:NSWorkspaceActiveSpaceDidChangeNotification object:NSWorkspace.sharedWorkspace];
    pump_events();
    [NSApp postEvent:make_ev_num(w, NSEventTypeLeftMouseDragged, 110, 60, 230) atStart:NO];
    [NSApp postEvent:make_ev_num(w, NSEventTypeLeftMouseUp, 120, 60, 230) atStart:NO];
    pump_events();
    CHECK([told isEqualToString:@" down(1) move(1) move(1) UP(1)"], "case 15a space change keeps visible drag");

    [told setString:@""];
    [NSApp postEvent:make_ev_num(w, NSEventTypeLeftMouseDown, 60, 60, 235) atStart:NO];
    [NSApp postEvent:make_ev_num(w, NSEventTypeLeftMouseDragged, 90, 60, 235) atStart:NO];
    pump_events();
    pa.hidden = YES; pump_events();
    [NSWorkspace.sharedWorkspace.notificationCenter postNotificationName:NSWorkspaceActiveSpaceDidChangeNotification object:NSWorkspace.sharedWorkspace];
    pump_events();
    [NSApp postEvent:make_ev_num(w, NSEventTypeLeftMouseDragged, 110, 60, 235) atStart:NO];
    [NSApp postEvent:make_ev_num(w, NSEventTypeLeftMouseUp, 120, 60, 235) atStart:NO];
    pump_events();
    CHECK([told isEqualToString:@" down(1) move(1) CANCEL(1)"], "case 15b space change cancels hidden drag");

    // Case 16: Direct [window sendEvent:downOnB] while A holds stale press; A's cancel callback mutates B
    // (1=detach+reattach reusing wid, 2=hide B, 3=click-through B) -> no dangling down(2) delivered to B.
    for (int mode = 1; mode <= 3; mode++) {
      pa.hidden = NO; pb.hidden = NO;
      mb_embed_set_flags(mainw, 0);
      pump_events();
      [told setString:@""];
      [NSApp postEvent:make_ev_num(w, NSEventTypeLeftMouseDown, 60, 60, 240 + mode * 3) atStart:NO];
      [NSApp postEvent:make_ev_num(w, NSEventTypeLeftMouseDragged, 90, 60, 240 + mode * 3) atStart:NO];
      pump_events();
      pa.hidden = YES; pump_events();
      cancel_action_mode = mode;
      cancel_target_parent = pb;
      cancel_target_wid = mainw;
      NSEvent *downB = make_ev_num(w, NSEventTypeLeftMouseDown, 225, 60, 241 + mode * 3);
      [w sendEvent:downB];
      mainw = cancel_target_wid;
      [w sendEvent:make_ev_num(w, NSEventTypeLeftMouseDragged, 245, 60, 241 + mode * 3)];
      [w sendEvent:make_ev_num(w, NSEventTypeLeftMouseUp, 265, 60, 241 + mode * 3)];
      pump_events();
      CHECK(mode == 2 ? [told isEqualToString:@" down(1) move(1) CANCEL(1)"] : ![told containsString:@" down(2)"],
            "case 16 direct window sendEvent re-validates B after cancel");
    }
    pb.hidden = NO; mb_embed_set_flags(mainw, 0);

    // Case 17: Hidden move callback re-shows A while parent shifted -270pt; AppKit/relay mouseDragged must not double-send.
    pa.hidden = NO; pa.frame = NSMakeRect(0, 0, 150, 300); pump_events();
    [told setString:@""];
    [NSApp postEvent:make_ev_num(w, NSEventTypeLeftMouseDown, 60, 60, 260) atStart:NO];
    [NSApp postEvent:make_ev_num(w, NSEventTypeLeftMouseDragged, 75, 60, 260) atStart:NO];
    pump_events();
    pa.hidden = YES;
    [pa setFrameOrigin:NSMakePoint(-270, 0)];
    pump_events();
    reopen_on_move = pa;
    NSEvent *mv17 = make_ev_num(w, NSEventTypeLeftMouseDragged, 90, 60, 260);
    [NSApp postEvent:mv17 atStart:NO]; pump_events();
    [sideView mouseDragged:mv17];
    [NSApp postEvent:make_ev_num(w, NSEventTypeLeftMouseUp, 100, 60, 260) atStart:NO];
    pump_events();
    CHECK([told isEqualToString:@" down(1) move(1) move(1) UP(1)"] && told_move.x == 90.0,
          "case 17 reopen-on-move with shifted parent delivers single frozen move");
    pa.frame = NSMakeRect(0, 0, 150, 300);

    // Case 18: Exact event identity: same-point ts=0/num=0 and 50us distinct LeftMouseDown cancel stale A;
    // three distinct ts=0/num=0 hidden moves are all preserved.
    pa.hidden = NO; pump_events();
    [told setString:@""];
    NSEvent *d0 = [NSEvent mouseEventWithType:NSEventTypeLeftMouseDown location:NSMakePoint(60, 60) modifierFlags:0
                                    timestamp:0 windowNumber:w.windowNumber context:nil eventNumber:0 clickCount:1 pressure:1];
    [NSApp postEvent:d0 atStart:NO]; pump_events();
    pa.hidden = YES; pump_events();
    for (int k = 0; k < 3; k++) {
      NSEvent *mk = [NSEvent mouseEventWithType:NSEventTypeLeftMouseDragged location:NSMakePoint(90, 60) modifierFlags:0
                                      timestamp:0 windowNumber:w.windowNumber context:nil eventNumber:0 clickCount:1 pressure:1];
      [NSApp postEvent:mk atStart:NO];
    }
    pump_events();
    NSEvent *d0_next = [NSEvent mouseEventWithType:NSEventTypeLeftMouseDown location:NSMakePoint(60, 60) modifierFlags:0
                                         timestamp:0 windowNumber:w.windowNumber context:nil eventNumber:0 clickCount:1 pressure:1];
    [NSApp postEvent:d0_next atStart:NO]; pump_events();
    CHECK([told isEqualToString:@" down(1) move(1) move(1) move(1) CANCEL(1)"],
          "case 18a distinct ts=0/num=0 moves preserved and new ts=0/num=0 press cancels stale A");

    pa.hidden = NO; pump_events();
    [told setString:@""];
    NSTimeInterval baseTs = NSProcessInfo.processInfo.systemUptime;
    [NSApp postEvent:[NSEvent mouseEventWithType:NSEventTypeLeftMouseDown location:NSMakePoint(60, 60) modifierFlags:0
                                       timestamp:baseTs windowNumber:w.windowNumber context:nil eventNumber:0 clickCount:1 pressure:1] atStart:NO];
    pump_events();
    [NSApp postEvent:[NSEvent mouseEventWithType:NSEventTypeLeftMouseDown location:NSMakePoint(60, 60) modifierFlags:0
                                       timestamp:baseTs + 50e-6 windowNumber:w.windowNumber context:nil eventNumber:0 clickCount:1 pressure:1] atStart:NO];
    pump_events();
    [NSApp postEvent:[NSEvent mouseEventWithType:NSEventTypeLeftMouseUp location:NSMakePoint(60, 60) modifierFlags:0
                                       timestamp:baseTs + 100e-6 windowNumber:w.windowNumber context:nil eventNumber:0 clickCount:1 pressure:0] atStart:NO];
    pump_events();
    CHECK([told isEqualToString:@" down(1) CANCEL(1) down(1) UP(1)"],
          "case 18b 50us-apart distinct LeftMouseDown cancels stale A");

    // Case 19: A's cancel callback reparents B to another window -> no dangling down(2).
    HiddenDragHostWindow *w2 = [[HiddenDragHostWindow alloc]
        initWithContentRect:NSMakeRect(-20000, -20000, 400, 300) styleMask:NSWindowStyleMaskBorderless
                    backing:NSBackingStoreBuffered defer:NO];
    w2.releasedWhenClosed = NO; w2.alphaValue = 0; w2.fakeKey = YES;
    w2.contentView = [[NSView alloc] initWithFrame:NSMakeRect(0, 0, 400, 300)];
    [w2 orderFrontRegardless];
    pa.hidden = NO; pb.hidden = NO; pump_events();
    [told setString:@""];
    [NSApp postEvent:make_ev_num(w, NSEventTypeLeftMouseDown, 60, 60, 270) atStart:NO];
    [NSApp postEvent:make_ev_num(w, NSEventTypeLeftMouseDragged, 90, 60, 270) atStart:NO];
    pump_events();
    pa.hidden = YES; pump_events();
    cancel_action_mode = 4; cancel_target_parent = pb; cancel_other_win = w2;
    [w sendEvent:make_ev_num(w, NSEventTypeLeftMouseDown, 225, 60, 271)];
    pump_events();
    CHECK([told isEqualToString:@" down(1) move(1) CANCEL(1)"], "case 19 cancel reparenting B to another window drops down(2)");
    [w.contentView addSubview:pb];
    [w2 orderOut:nil];
    cancel_other_win = nil;

    // Case 20: Visible mouseDragged callback hides A & installs monitor, then NSApp sendEvent delivers same event -> single move.
    pa.hidden = NO; pump_events();
    [told setString:@""];
    [NSApp postEvent:make_ev_num(w, NSEventTypeLeftMouseDown, 60, 60, 280) atStart:NO];
    pump_events();
    hide_on_move = pa;
    NSEvent *mv20 = make_ev_num(w, NSEventTypeLeftMouseDragged, 95, 60, 280);
    [sideView mouseDragged:mv20];
    [NSApp sendEvent:mv20];
    [NSApp postEvent:make_ev_num(w, NSEventTypeLeftMouseUp, 105, 60, 280) atStart:NO];
    pump_events();
    CHECK([told isEqualToString:@" down(1) move(1) UP(1)"], "case 20 visible drag hiding surface deduplicates subsequent monitor hit");

    // Case 21: A's cancel callback closes w -> no dangling down(2).
    pa.hidden = NO; pb.hidden = NO; pump_events();
    [told setString:@""];
    [NSApp postEvent:make_ev_num(w, NSEventTypeLeftMouseDown, 60, 60, 290) atStart:NO];
    [NSApp postEvent:make_ev_num(w, NSEventTypeLeftMouseDragged, 90, 60, 290) atStart:NO];
    pump_events();
    pa.hidden = YES; pump_events();
    cancel_action_mode = 5; cancel_target_parent = pb;
    [w sendEvent:make_ev_num(w, NSEventTypeLeftMouseDown, 225, 60, 291)];
    pump_events();
    CHECK([told isEqualToString:@" down(1) move(1) CANCEL(1)"], "case 21 cancel closing window drops down(2)");

    mb_embed_detach(side);
    mb_embed_detach(mainw);
    [w orderOut:nil];
    pump_events();
  }
  if (failed) {
    fprintf(stderr, "mac_hidden_embed_drag_test: %d failed\n", failed);
    return 1;
  }
  printf("mac_hidden_embed_drag_test: ok\n");
  return 0;
}
