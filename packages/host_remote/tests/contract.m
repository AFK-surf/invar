#import <AppKit/AppKit.h>
#import <objc/runtime.h>
#include "../native/iv_remote.h"

@interface DragWindow : NSWindow
@property(nonatomic, strong) NSEvent *drag;
@end
@implementation DragWindow
- (void)performWindowDragWithEvent:(NSEvent *)event { self.drag = event; }
@end

extern void ivr_window_drag(void);
extern int ivr_platform(void);
extern void ivr_request_all(void);
extern void ivr_request_surface(int wid);
extern void ivr_test_request_frame_on(int wid);
extern void ivr_test_request_frame_here(int wid);
extern void ivr_test_request_frame_for(int wid);
extern void ivr_test_haptic(int kind);
extern void ivr_test_reset_frame_trace(void);

@interface TestHapticPerformer : NSObject <NSHapticFeedbackPerformer> {
 @public
  int count;
  NSHapticFeedbackPattern patterns[8];
  NSHapticFeedbackPerformanceTime times[8];
}
@end
@implementation TestHapticPerformer
- (void)performFeedbackPattern:(NSHapticFeedbackPattern)pattern
               performanceTime:(NSHapticFeedbackPerformanceTime)performanceTime {
  if (count < 8) {
    patterns[count] = pattern;
    times[count] = performanceTime;
  }
  ++count;
}
@end

static int haptics(void) {
  Method m = class_getClassMethod(NSHapticFeedbackManager.class, @selector(defaultPerformer));
  if (!m) return 0;
  TestHapticPerformer *perf = [TestHapticPerformer new];
  IMP orig = method_setImplementation(m, imp_implementationWithBlock(^id(id _self) {
    (void)_self;
    return perf;
  }));
  ivr_test_haptic(-1);
  for (int k = 0; k <= 7; ++k) ivr_test_haptic(k);
  ivr_test_haptic(8);
  IMP fake = method_setImplementation(m, orig);
  imp_removeBlock(fake);
  if (perf->count != 8) return 0;
  static const NSHapticFeedbackPattern want[8] = {
    NSHapticFeedbackPatternLevelChange,
    NSHapticFeedbackPatternGeneric,
    NSHapticFeedbackPatternAlignment,
    NSHapticFeedbackPatternLevelChange,
    NSHapticFeedbackPatternGeneric,
    NSHapticFeedbackPatternGeneric,
    NSHapticFeedbackPatternGeneric,
    NSHapticFeedbackPatternLevelChange,
  };
  for (int i = 0; i < 8; ++i) {
    if (perf->patterns[i] != want[i] || perf->times[i] != NSHapticFeedbackPerformanceTimeNow) return 0;
  }
  return 1;
}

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

static int handler_calls, handler_surface, handler_hardware, handler_modifiers, handler_return;
static void *handler_context;
static int unhandled_handler(int id, int key, int mods, void *ctx) {
  ++handler_calls;
  handler_surface = id;
  handler_hardware = key;
  handler_modifiers = mods;
  handler_context = ctx;
  return handler_return;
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

  // Consuming unhandled-key handler: returns YES when handler consumes (nonzero),
  // NO when handler returns 0, respects imeActive editing shortcuts, and is mutually
  // exclusive with legacy iv_remote_set_unhandled_key.
  int ctx_tag = 42;
  handler_calls = 0;
  handler_surface = handler_hardware = handler_modifiers = 0;
  handler_context = NULL;
  handler_return = 1;
  iv_mac_ime((__bridge void *)v, NULL, 0, 0, 0, 0, 0, 0, 0);
  iv_remote_set_unhandled_key_handler(2, unhandled_handler, &ctx_tag);
  if (!equivalent(v, @"z", 6, cmd) || handler_calls != 1 || handler_surface != 2 ||
      handler_hardware != 6 || handler_modifiers != 8 || handler_context != &ctx_tag || calls != 2)
    return 0;
  handler_return = 0;
  if (equivalent(v, @"w", 13, cmd | NSEventModifierFlagShift) || handler_calls != 2 ||
      handler_surface != 2 || handler_hardware != 13 || handler_modifiers != 9 ||
      handler_context != &ctx_tag || calls != 2)
    return 0;
  // While IME is active, field-editing Cmd shortcuts stay in the view without invoking handler.
  handler_return = 1;
  iv_mac_ime((__bridge void *)v, "", 0, 0, 0, 0, 0, 1, 1);
  if (!equivalent(v, @"z", 6, cmd) || !equivalent(v, @"Z", 6, cmd | NSEventModifierFlagShift) ||
      !equivalent(v, @"a", 0, cmd) || !equivalent(v, @"", 123, cmd) || handler_calls != 2)
    return 0;
  // Non-editing Cmd shortcuts still reach the handler while IME is active.
  if (!equivalent(v, @"w", 13, cmd) || handler_calls != 3 || handler_hardware != 13 || handler_modifiers != 8)
    return 0;
  // Clearing with NULL stops dispatching.
  iv_remote_set_unhandled_key_handler(2, NULL, &ctx_tag);
  if (equivalent(v, @"w", 13, cmd) || handler_calls != 3 || calls != 2) return 0;
  // Mutual exclusion: switching from handler to legacy clears handler and returns NO.
  iv_remote_set_unhandled_key_handler(2, unhandled_handler, &ctx_tag);
  iv_remote_set_unhandled_key(2, unhandled);
  if (equivalent(v, @"w", 13, cmd) || calls != 3 || handler_calls != 3) return 0;
  // Switching from legacy back to handler clears legacy and returns YES when consumed.
  iv_remote_set_unhandled_key_handler(2, unhandled_handler, &ctx_tag);
  if (!equivalent(v, @"z", 6, cmd | NSEventModifierFlagOption) || calls != 3 ||
      handler_calls != 4 || handler_hardware != 6 || handler_modifiers != 12)
    return 0;
  // Detach clears handler on both the detached view and any reused surface slot.
  iv_remote_detach(2);
  if (iv_remote_attach(p, "Reused", 0) != 2) return 0;
  NSView *next = (__bridge NSView *)iv_remote_view(2);
  if (![window makeFirstResponder:next] || equivalent(next, @"w", 13, cmd) ||
      calls != 3 || handler_calls != 4)
    return 0;
  [parent addSubview:v];
  if (![window makeFirstResponder:v] || equivalent(v, @"w", 13, cmd) ||
      calls != 3 || handler_calls != 4)
    return 0;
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

static int starvation;
static void diagnostic(void *ctx, int id, int kind, int detail, double elapsed) {
  if (kind == IV_DIAG_SLOT_STARVATION) ++starvation;
}

static int paused_surface(void *parent, double t) {
  count = 0;
  if (iv_remote_attach(parent, "First", 0) != 1) return 30;
  iv_remote_set_diagnostic(diagnostic, NULL);
  for (int i = 0; i < IV_SLOTS; ++i) {
    iv_remote_invalidate(1);
    if (iv_remote_tick(t++) != IV_OK || count != i + 1) return 31;
  }
  iv_remote_invalidate(1);  // Start a starvation interval before parking.
  int before = wakes;
  iv_remote_set_paused(999, 1);
  iv_remote_set_paused(1, -1);
  iv_remote_set_paused(1, 1);
  ivr_request_all();
  t += 200;
  if (iv_remote_tick(t++) != IV_OK || starvation || wakes != before) return 32;
  iv_remote_retire(&leases[0], IV_HIDDEN);
  iv_remote_invalidate(1);
  uint64_t ticket = iv_remote_request(1);
  if (!ticket || wakes != before || iv_remote_tick(t++) != IV_OK || count != IV_SLOTS) return 33;

  if (iv_remote_attach(parent, "Second", 0) != 2) return 34;
  ivr_request_all();
  if (iv_remote_tick(t++) != IV_OK || count != IV_SLOTS + 1 || leases[count - 1].surface != 2) return 35;
  iv_remote_retire(&leases[count - 1], IV_RELEASED);
  // The second view can request a follow-up frame during its first tick.
  // Park it so only the resumed view can contribute to this packet count.
  iv_remote_set_paused(2, 1);
  before = wakes;
  iv_remote_set_paused(1, 0);
  if (wakes != before + 1) return 36;
  if (iv_remote_tick(t++) != IV_OK) return 43;
  if (count != IV_SLOTS + 2) return 44;
  iv_gpu_lease *resumed = &leases[count - 1];
  if (resumed->surface != 1 || resumed->slot != leases[0].slot) return 37;
  before = wakes;
  iv_remote_set_paused(1, 0);
  if (wakes != before) return 38;
  iv_remote_presented(resumed);
  iv_remote_retire(resumed, IV_RELEASED);
  if (iv_remote_take(1) != ticket || iv_remote_take(1)) return 39;
  for (int i = 1; i < IV_SLOTS; ++i) iv_remote_retire(&leases[i], IV_HIDDEN);
  iv_remote_detach(2);

  int at = count;
  before = wakes;
  iv_remote_set_paused(1, 1);
  if (iv_remote_resize(1, 160, 80, 2) != IV_OK || iv_remote_restart(2) != IV_OK) return 40;
  if (iv_remote_tick(t++) != IV_OK || count != at || wakes != before || starvation) return 41;
  iv_remote_set_paused(1, 0);
  if (wakes != before + 1 || iv_remote_tick(t++) != IV_OK || count != at + 1 || leases[at].epoch != 2) return 42;
  iv_remote_retire(&leases[at], IV_RELEASED);
  iv_remote_set_diagnostic(NULL, NULL);
  iv_remote_detach(1);
  return 1;
}

static int capture_remote_trace(void *parent, double *t, int enabled, char *buf, size_t cap) {
  const char *orig_env = getenv("INVAR_MAC_FRAME_TRACE");
  char saved_env[64] = {0};
  int had_env = orig_env != NULL;
  if (had_env) strlcpy(saved_env, orig_env, sizeof saved_env);

  char path[] = "/tmp/iv_remote_trace.XXXXXX";
  int fd = mkstemp(path);
  if (fd < 0) return 0;
  fflush(stderr);
  int saved_err = dup(STDERR_FILENO);
  if (saved_err < 0 || dup2(fd, STDERR_FILENO) < 0) {
    if (saved_err >= 0) close(saved_err);
    close(fd);
    unlink(path);
    return 0;
  }
  close(fd);

  if (enabled)
    setenv("INVAR_MAC_FRAME_TRACE", "1", 1);
  else
    unsetenv("INVAR_MAC_FRAME_TRACE");
  ivr_test_reset_frame_trace();

  int ok = 1;
  int at = count;
  if (iv_remote_attach(parent, "Trace", 0) != 1) {
    ok = 0;
  } else {
    for (int i = 0; i < IV_SLOTS; ++i) {
      iv_remote_invalidate(1);
      if (iv_remote_tick((*t)++) != IV_OK || count != at + i + 1) ok = 0;
    }
    iv_remote_invalidate(1);
    if (iv_remote_tick((*t)++) != IV_OK || count != at + IV_SLOTS) ok = 0;
    if (count > at) {
      iv_remote_presented(&leases[at]);
      iv_remote_retire(&leases[at], IV_CANCELED);
    }
    for (int i = 1; i < IV_SLOTS && at + i < count; ++i) iv_remote_retire(&leases[at + i], IV_RELEASED);
    iv_remote_detach(1);
  }

  fflush(stderr);
  dup2(saved_err, STDERR_FILENO);
  close(saved_err);

  if (had_env)
    setenv("INVAR_MAC_FRAME_TRACE", saved_env, 1);
  else
    unsetenv("INVAR_MAC_FRAME_TRACE");
  ivr_test_reset_frame_trace();

  FILE *f = fopen(path, "r");
  size_t n = 0;
  if (f) {
    n = fread(buf, 1, cap - 1, f);
    fclose(f);
  }
  buf[n] = '\0';
  unlink(path);
  return ok;
}

static int frame_trace_contract(void *parent, double *t) {
  char buf[8192];
  if (!capture_remote_trace(parent, t, 0, buf, sizeof buf)) return 50;
  if (strstr(buf, "invar.trace ") != NULL) return 51;
  if (!capture_remote_trace(parent, t, 1, buf, sizeof buf)) return 52;
  if (strstr(buf, "invar.trace defer wid=1 reason=slot_busy ms=") == NULL) return 53;
  if (strstr(buf, "invar.trace tick wid=1 slot=0 ms=") == NULL) return 54;
  if (strstr(buf, "invar.trace submitted wid=1 slot=0 serial=") == NULL) return 55;
  if (strstr(buf, "invar.trace presented wid=1 slot=0 serial=") == NULL) return 56;
  if (strstr(buf, "invar.trace retired wid=1 slot=0 serial=") == NULL) return 57;
  if (strstr(buf, "outcome=2") == NULL) return 58;
  return 1;
}

int ivr_exercise(void) {
  @autoreleasepool {
    if (ivr_platform() != 0) return 0;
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
    if (!drags(parent) || !haptics()) return 0;
    iv_remote_detach(2);
    if (parent.subviews.count != 0 || !shortcuts(parent)) return 0;
    int rc = targeted_and_urgent_wake(parent, &t);
    if (rc != 1) return rc;
    rc = paused_surface(p, t);
    return rc == 1 ? frame_trace_contract(p, &t) : rc;
  }
}
