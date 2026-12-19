#import <AppKit/AppKit.h>
#include "../native/iv_remote.h"

@interface DragWindow : NSWindow
@property(nonatomic, strong) NSEvent *drag;
@end
@implementation DragWindow
- (void)performWindowDragWithEvent:(NSEvent *)event { self.drag = event; }
@end

extern void ivr_window_drag(void);
extern void ivr_request_surface(int wid);
extern void ivr_test_request_frame_on(int wid);
extern void ivr_test_request_frame_here(int wid);
extern void ivr_test_request_frame_for(int wid);

static int drags(NSView *parent) {
  [NSApplication sharedApplication];
  DragWindow *w = [[DragWindow alloc] initWithContentRect:parent.bounds styleMask:NSWindowStyleMaskBorderless
                                                  backing:NSBackingStoreBuffered defer:YES];
  w.contentView = parent;
  NSView *v = (__bridge NSView *)iv_remote_view(2);
  for (int i = 0; i < 3; ++i) {
    NSPoint at = [v convertPoint:NSMakePoint(i == 0 ? 20 : 100, 20) toView:nil];
    NSEventModifierFlags flags = i == 1 ? NSEventModifierFlagControl : 0;
    NSEvent *down = [NSEvent mouseEventWithType:NSEventTypeLeftMouseDown location:at modifierFlags:flags
        timestamp:0 windowNumber:w.windowNumber context:nil eventNumber:1 clickCount:1 pressure:1];
    [v mouseDown:down];
    if (w.drag != (i == 2 ? down : nil)) return 0;
    w.drag = nil;
    [v mouseUp:[NSEvent mouseEventWithType:NSEventTypeLeftMouseUp location:at modifierFlags:flags
        timestamp:0 windowNumber:w.windowNumber context:nil eventNumber:2 clickCount:1 pressure:0]];
    ivr_window_drag();
    if (w.drag) return 0;
  }
  return 1;
}

static iv_gpu_lease leases[32];
static int count, wakes;
static void wake(void *ctx) { ++wakes; }
static int packet(void *ctx, const iv_gpu_lease *lease, const uint8_t *data, size_t size) {
  if (count >= 32 || !size) return 0;
  leases[count++] = *lease;
  return 1;
}

static int calls, surface, hardware, modifiers;
static void unhandled(int id, int key, int mods) {
  ++calls;
  surface = id;
  hardware = key;
  modifiers = mods;
}

static BOOL equivalent(NSView *v, NSString *text, unsigned short key, NSEventModifierFlags flags) {
  NSEvent *e = [NSEvent keyEventWithType:NSEventTypeKeyDown location:NSZeroPoint modifierFlags:flags
      timestamp:0 windowNumber:v.window.windowNumber context:nil characters:text
      charactersIgnoringModifiers:text isARepeat:NO keyCode:key];
  return [v performKeyEquivalent:e];
}

static int shortcuts(NSView *parent) {
  [NSApplication sharedApplication];
  NSWindow *window = [[NSWindow alloc] initWithContentRect:parent.bounds styleMask:NSWindowStyleMaskBorderless
                                                  backing:NSBackingStoreBuffered defer:YES];
  window.contentView = parent;
  void *p = (__bridge void *)parent;
  if (iv_remote_attach(p, "Keys", 0) != 1 || iv_remote_attach(p, "Other", 0) != 2) return 0;
  NSView *v = (__bridge NSView *)iv_remote_view(2);
  NSEventModifierFlags cmd = NSEventModifierFlagCommand;
  iv_remote_set_unhandled_key(2, unhandled);
  if (![window makeFirstResponder:(__bridge NSView *)iv_remote_view(1)] ||
      equivalent(v, @"w", 13, cmd) || calls) return 0;
  if (![window makeFirstResponder:v] || equivalent(v, @"w", 13, 0) || calls) return 0;
  if (equivalent(v, @"w", 13, cmd) || calls != 1 || surface != 2 || hardware != 13 || modifiers != 8) return 0;
  iv_mac_ime((__bridge void *)v, "", 0, 0, 0, 0, 0, 1, 1);
  if (!equivalent(v, @"a", 0, cmd) || !equivalent(v, @"Z", 6, cmd | NSEventModifierFlagShift) ||
      !equivalent(v, @"", 123, cmd) || calls != 1) return 0;
  if (equivalent(v, @"O", 31, cmd | NSEventModifierFlagOption | NSEventModifierFlagControl |
                 NSEventModifierFlagShift | NSEventModifierFlagCapsLock) ||
      calls != 2 || hardware != 31 || modifiers != 15) return 0;
  iv_remote_set_unhandled_key(2, NULL);
  if (equivalent(v, @"w", 13, cmd) || calls != 2) return 0;
  iv_remote_set_unhandled_key(2, unhandled);
  iv_remote_detach(2);
  if (iv_remote_attach(p, "Reused", 0) != 2) return 0;
  NSView *next = (__bridge NSView *)iv_remote_view(2);
  if (![window makeFirstResponder:next] || equivalent(next, @"w", 13, cmd) || calls != 2) return 0;
  [parent addSubview:v];
  if (![window makeFirstResponder:v] || equivalent(v, @"w", 13, cmd) || calls != 2) return 0;
  [v removeFromSuperview];
  iv_remote_detach(2);
  iv_remote_detach(1);
  return parent.subviews.count == 0;
}

static int targeted_and_urgent_wake(NSView *parent, double *t) {
  void *p = (__bridge void *)parent;
  if (iv_remote_attach(p, "First", 0) != 1 || iv_remote_attach(p, "Second", 0) != 2) return 10;
  int at = count;
  if (iv_remote_tick((*t)++) != IV_OK || count != at + 2) return 11;
  iv_remote_retire(&leases[at], IV_RELEASED);
  iv_remote_retire(&leases[at + 1], IV_RELEASED);

  // Requesting frame_on / frame_here for surface 2 outside a frame must not tick surface 1.
  at = count;
  ivr_test_request_frame_on(2);
  if (iv_remote_tick((*t)++) != IV_OK || count != at + 1 || leases[at].surface != 2) return 12;
  iv_remote_retire(&leases[at], IV_RELEASED);

  at = count;
  ivr_test_request_frame_here(2);
  if (iv_remote_tick((*t)++) != IV_OK || count != at + 1 || leases[at].surface != 2) return 13;
  iv_remote_retire(&leases[at], IV_RELEASED);

  // Requesting frame_for(2) directly (without switching current_window_id) must only tick surface 2.
  at = count;
  ivr_test_request_frame_for(2);
  if (iv_remote_tick((*t)++) != IV_OK || count != at + 1 || leases[at].surface != 2) return 22;
  iv_remote_retire(&leases[at], IV_RELEASED);

  // Unknown positive window id must not broadcast to mounted surfaces.
  at = count;
  ivr_request_surface(999);
  if (iv_remote_tick((*t)++) != IV_OK || count != at) return 14;

  // An in-tick animation schedule must not swallow a subsequent external wake.
  iv_remote_detach(2);
  if (iv_remote_attach(p, "Animated", 0) != 2) return 15;
  at = count;
  int wakes_before = wakes;
  if (iv_remote_tick((*t)++) != IV_OK || count <= at) return 16;
  for (int i = at; i < count; i++) iv_remote_retire(&leases[i], IV_RELEASED);
  if (wakes != wakes_before + 1) return 17;

  int wakes_after_tick = wakes;
  iv_remote_invalidate(2);
  if (wakes != wakes_after_tick + 1) return 18;
  // Repeated external invalidations before the next tick must coalesce.
  iv_remote_invalidate(2);
  iv_remote_invalidate(2);
  if (wakes != wakes_after_tick + 1) return 19;

  at = count;
  if (iv_remote_tick((*t)++) != IV_OK || count != at + 1 || leases[at].surface != 2) return 20;
  iv_remote_retire(&leases[at], IV_RELEASED);

  iv_remote_detach(2);
  iv_remote_detach(1);
  return parent.subviews.count == 0 ? 1 : 21;
}

int ivr_exercise(void) {
  @autoreleasepool {
    iv_remote_sink config = {sizeof(config), IV_WIRE_V1, NULL, wake, packet, NULL};
    NSView *parent = [[NSView alloc] initWithFrame:NSMakeRect(0, 0, 200, 80)];
    void *p = (__bridge void *)parent;
    if (iv_remote_configure(&config, 1) != IV_OK || iv_remote_attach(p, "First", 0) != 1) return 0;
    double t = NSProcessInfo.processInfo.systemUptime * 1000;
    for (int i = 0; i < IV_SLOTS; i++) {
      iv_remote_request(1);
      if (iv_remote_tick(t++) != IV_OK || count != i + 1 || leases[i].slot != i) return 0;
    }
    uint64_t ticket = iv_remote_request(1);
    if (!ticket || iv_remote_tick(t++) != IV_OK || count != IV_SLOTS) return 0;
    int before = wakes;
    iv_remote_retire(&leases[0], IV_HIDDEN);
    if (wakes == before || iv_remote_tick(t++) != IV_OK || count != IV_SLOTS + 1) return 0;
    iv_remote_presented(&leases[0]);
    if (iv_remote_take(1)) return 0;
    iv_remote_presented(&leases[IV_SLOTS]);
    if (iv_remote_take(1) != ticket || iv_remote_take(1)) return 0;
    iv_remote_retire(&leases[1], IV_RELEASED);
    iv_remote_retire(&leases[2], IV_RELEASED);
    iv_remote_retire(&leases[IV_SLOTS], IV_RELEASED);
    ticket = iv_remote_request(1);
    if (iv_remote_tick(t++) != IV_OK) return 0;
    iv_remote_invalidate(1);
    if (iv_remote_tick(t++) != IV_OK || count != IV_SLOTS + 3) return 0;
    iv_remote_retire(&leases[count - 2], IV_CANCELED);
    iv_remote_presented(&leases[count - 1]);
    if (iv_remote_take(1)) return 0;
    iv_remote_retire(&leases[count - 1], IV_HIDDEN);
    if (iv_remote_tick(t++) != IV_OK || count != IV_SLOTS + 4) return 0;
    iv_remote_presented(&leases[count - 1]);
    if (iv_remote_take(1) != ticket) return 0;
    iv_remote_detach(1);
    if (iv_remote_attach(p, "Again", 1) != 1 || iv_remote_attach(p, "Second", 0) != 2) return 0;
    int at = count;
    if (iv_remote_tick(t++) != IV_OK || count != at + 2 || leases[at].surface == leases[at + 1].surface) return 0;
    iv_remote_detach(1);
    iv_remote_retire(&leases[1], IV_CANCELED);
    iv_remote_request(2);
    if (iv_remote_tick(t++) != IV_OK || leases[count - 1].surface != 2) return 0;
    if (!drags(parent)) return 0;
    iv_remote_detach(2);
    if (parent.subviews.count != 0 || !shortcuts(parent)) return 0;
    return targeted_and_urgent_wake(parent, &t);
  }
}
