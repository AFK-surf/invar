// packages/host/native/mac_app.m desktop Menubar / Tray Popover host primitive tests (G1a + G1b + G1c):
//   - G1a: menu_setup({"role":"tray","macos":true,"left":"event",...}) detaches tray_item.menu, binds
//     trayClicked:, posts {"tray_activate":{...}} on system_channel in unified top-left screen coords,
//     preserves menu_setup_again reuse, and restores native menu binding when "left" is omitted;
//   - G1b: window_open_id({"panel":true,"visible":false,"x":...,"y":...,"w":...,"h":...}) creates an
//     MBPanel (NSPanel) with Borderless | NonactivatingPanel, canBecomeKeyWindow=YES, canBecomeMainWindow=NO,
//     hidesOnDeactivate=NO, NSStatusWindowLevel, CanJoinAllSpaces | FullScreenAuxiliary, transparent clear
//     backing; window_set_frame updates exact top-left <-> Cocoa frame and ignores invalid args;
//     window_set_visible(wid, false/true) hides and re-shows preserving the exact NSWindow* and GPU slot
//     with zero mb_render_forget calls;
//   - G1c: NSWindowDidResignKeyNotification on secondary panel posts {"window_blur": wid} unconditionally
//     without destroying or hiding the panel.
//
//   cc -Wall -Werror -Wno-deprecated-declarations -fobjc-arc -Ipackages/host/compat -Ipackages/host/native \
//     packages/host/tests/mac_tray_panel_test.m -framework Cocoa -framework QuartzCore -framework Metal \
//     -framework UserNotifications -framework Security -o target/mac_tray_panel_test && target/mac_tray_panel_test
#import <Cocoa/Cocoa.h>
#import <ApplicationServices/ApplicationServices.h>
#import <QuartzCore/QuartzCore.h>
#import <objc/message.h>
#import <objc/runtime.h>
#include <execinfo.h>
#include <math.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>
#include "mac_pasteboard_lock.h"
extern char **environ;

static volatile sig_atomic_t crash_stage;

static void write_dec_stderr(int val) {
  char buf[16];
  int n = 0;
  if (val <= 0) {
    buf[n++] = '0';
  } else {
    char rev[16];
    int rn = 0;
    while (val > 0 && rn < 15) {
      rev[rn++] = (char)('0' + (val % 10));
      val /= 10;
    }
    while (rn > 0) buf[n++] = rev[--rn];
  }
  (void)write(STDERR_FILENO, buf, (size_t)n);
}

static void crash_signal_handler(int sig) {
  static const char p1[] = "mac_tray_panel_test: fatal signal sig=";
  static const char p2[] = " stage=";
  static const char p3[] = "\n";
  (void)write(STDERR_FILENO, p1, sizeof(p1) - 1);
  write_dec_stderr(sig);
  (void)write(STDERR_FILENO, p2, sizeof(p2) - 1);
  write_dec_stderr((int)crash_stage);
  (void)write(STDERR_FILENO, p3, sizeof(p3) - 1);
  void *frames[64];
  int nf = backtrace(frames, 64);
  if (nf > 0) backtrace_symbols_fd(frames, nf, STDERR_FILENO);
  signal(sig, SIG_DFL);
  raise(sig);
}

static void install_crash_handlers(void) {
  // Pre-warm libunwind/dyld outside signal context so backtrace() is safe inside the handler.
  void *warm[1];
  (void)backtrace(warm, 1);
  signal(SIGSEGV, crash_signal_handler);
  signal(SIGBUS, crash_signal_handler);
  signal(SIGABRT, crash_signal_handler);
  signal(SIGILL, crash_signal_handler);
  signal(SIGTRAP, crash_signal_handler);
}

static int render_forget_calls;
static int render_clear_calls;
static int render_clear_last_wid = -1;
static int render_clear_last_on = -1;
static int views_visible_calls;
static int views_visible_last_wid = -1;
static int views_visible_last_on = -1;
static int keyup_space_releases;
static int keyup_events;
static int keyup_last_code;
static int keyup_last_mods;
static void test_outside_cb(int32_t kind, int32_t id, int32_t state) {
  if (kind == 18 && state == 0) keyup_space_releases++;
  if (kind == 19) {
    keyup_events++;
    keyup_last_code = id;
    keyup_last_mods = state;
  }
}
static BOOL fake_in_bundle = NO;
#define MB_MAC_IN_BUNDLE() (fake_in_bundle)
// (-1: the system's NSApp.isActive; 0 or 1: as a test says, for what window_state_bits tells of the key window)
static int fake_app_active = -1;
#define MB_APP_IS_ACTIVE() (fake_app_active >= 0 ? fake_app_active != 0 : NSApp.isActive)
static int test_low_power_mode = -1;
#define MB_MAC_LOW_POWER_MODE() (test_low_power_mode >= 0 ? test_low_power_mode : (NSProcessInfo.processInfo.lowPowerModeEnabled ? 1 : 0))
static BOOL test_use_fake_mouse = NO;
static NSPoint test_fake_mouse = {0, 0};
#define MB_MAC_MOUSE_LOCATION() (test_use_fake_mouse ? test_fake_mouse : [NSEvent mouseLocation])

// The host's media clock (display links, the wedged-link watchdog: requestFrame), held still where a test asserts what
// a call leaves behind before anything has had time to happen: a main thread stalled 0.25 s inside that call (a loaded
// runner) would otherwise let the watchdog draw the frame the test expects still asked for. -1: the real clock.
static CFTimeInterval test_media_held = -1;
#define MB_HOST_MEDIA_TIME() (test_media_held >= 0 ? test_media_held : CACurrentMediaTime())
// (the run's wake timer's fires, and the wake the last was for: wave 8's one timer)
static double test_wake_delay = -1;
#define MB_HOST_WAKE_ARMED(ms) ((void)(test_wake_delay = (ms)))
static int test_wake_fires;
static double test_wake_last_due = -1;
#define MB_HOST_WAKE_FIRED(due) ((void)(test_wake_fires++), (void)(test_wake_last_due = (due)))
// (the display link ticks come for one view a test watches: wakeups of a paced surface)
static void *test_tick_view;
static int test_ticks;
#define MB_HOST_LINK_TICKED(v) ((void)((__bridge void *)(v) == test_tick_view ? test_ticks++ : 0))
// A private port exercises the real run-loop attach/detach path without
// installing a system-wide listener or depending on the runner's grants.
static int test_tap_creations;
static BOOL test_listen_allowed;
static void test_port_callback(CFMachPortRef port, void *msg, CFIndex size, void *info) {}
static CFMachPortRef test_tap_create(CGEventMask mask, CGEventTapCallBack callback) {
  if (!NSThread.isMainThread || !mask || !callback) abort();
  test_tap_creations++;
  CFMachPortContext ctx = {0};
  return CFMachPortCreate(NULL, test_port_callback, &ctx, NULL);
}
#define CGEventTapCreate(a, b, c, mask, cb, ctx) test_tap_create(mask, cb)
#define CGEventTapEnable(port, enable) ((void)(port))
static BOOL test_listen_access(void) {
  if (NSThread.isMainThread) abort();
  return test_listen_allowed;
}
#define CGPreflightListenEventAccess() test_listen_access()
#define AXIsProcessTrusted() false
#define MB_TEST_AUTO_LAUNCH 1
static id test_auto_launch_service;
// What is said to the system's accessibility, kept here instead: "<notification> <window | the element's number>".
static NSMutableArray<NSString *> *test_ax_said;
static void test_ax_say(id e, NSAccessibilityNotificationName what) {
  if (!test_ax_said) test_ax_said = [NSMutableArray array];
  NSString *who = [e isKindOfClass:NSWindow.class] ? @"window"
                  : [e isKindOfClass:NSView.class] ? @"view" : [[e valueForKey:@"nid"] stringValue];
  [test_ax_said addObject:[NSString stringWithFormat:@"%@ %@", what, who]];
}
#define NSAccessibilityPostNotification test_ax_say
// Whether the display is on (0: not yet, the Mac just awake).
static BOOL test_display_on = YES;
#ifndef MB_HOST_DISPLAY_ACTIVE
#define MB_HOST_DISPLAY_ACTIVE(w) ((void)(w), test_display_on)
#endif
// Display mode nominal refresh rate fixture (CGDisplayModeGetRefreshRate; 0 for ProMotion).
static double test_display_mode_hz = 120.0;
static int test_display_mode_hz_calls = 0;
static double test_read_display_mode_hz(NSScreen *s) {
  (void)s;
  test_display_mode_hz_calls++;
  return test_display_mode_hz;
}
#ifndef MB_HOST_DISPLAY_MODE_HZ
#define MB_HOST_DISPLAY_MODE_HZ(s) test_read_display_mode_hz(s)
#endif
// What was done with each embedded canvas's timer (embed_fallback_sync, embed_fallback_come): "<timer> set", "stopped",
// "put off" (16 ms on, for what was under way as it came), "come".
static NSCountedSet<NSString *> *test_timers;
// Drive the registered one-shot and pressure handlers without waiting or loading the machine.
static void test_source_handler(dispatch_source_t source, dispatch_block_t handler) __attribute__((unused));
#ifndef dispatch_source_set_timer
static void test_timer_said(dispatch_source_t s, const char *what) {
  if (!test_timers) test_timers = [NSCountedSet new];
  [test_timers addObject:[NSString stringWithFormat:@"%p %s", s, what]];
}
static void test_set_timer(const char *by, dispatch_source_t s, dispatch_time_t at, uint64_t every, uint64_t leeway) {
  if (!strcmp(by, "embed_fallback_sync")) test_timer_said(s, at == DISPATCH_TIME_FOREVER ? "stopped" : "set");
  if (!strcmp(by, "embed_fallback_come")) test_timer_said(s, "put off");
  dispatch_source_set_timer(s, at, every, leeway);
}
static void test_set_handler(const char *by, dispatch_source_t s, dispatch_block_t come) {
  if (strcmp(by, "embed_fallback_sync")) {
    test_source_handler(s, come);
    return;
  }
  __weak dispatch_source_t weak = s;
  dispatch_source_set_event_handler(s, ^{
    test_timer_said(weak, "come");
    come();
  });
}
#define dispatch_source_set_timer(...) test_set_timer(__func__, __VA_ARGS__)
#define dispatch_source_set_event_handler(...) test_set_handler(__func__, __VA_ARGS__)
#endif
#import "../native/mac_app.m"
#undef dispatch_source_set_event_handler
#undef AXIsProcessTrusted
#undef CGPreflightListenEventAccess
#undef CGEventTapEnable
#undef CGEventTapCreate

static dispatch_block_t trim_timeout, trim_pressure;
static void test_source_handler(dispatch_source_t source, dispatch_block_t handler) {
  if (source == hidden_trim_timer) trim_timeout = handler;
  if (source == hidden_trim_pressure) trim_pressure = handler;
  dispatch_source_set_event_handler(source, handler);
}

// Synthetic media times must not leak into the next test's display link.
typedef struct {
  double media, lead, frame;
} TestClock;
static TestClock save_clock(void) {
  return (TestClock){test_media_held, display_lead_ms, display_frame_ms};
}
static void restore_clock(TestClock clock) {
  test_media_held = clock.media;
  display_lead_ms = clock.lead;
  display_frame_ms = clock.frame;
}

@interface MockFullScreenWindow : NSWindow
@property(nonatomic) BOOL mockFullScreen;
@property(nonatomic) BOOL mockVisible;
@property(nonatomic) int toggleFullScreenCalls;
@property(nonatomic) int orderOutCalls;
@property(nonatomic) int closeCalls;
@end

@implementation MockFullScreenWindow
- (NSWindowStyleMask)styleMask {
  NSWindowStyleMask base = [super styleMask];
  return self.mockFullScreen ? (base | NSWindowStyleMaskFullScreen) : (base & ~NSWindowStyleMaskFullScreen);
}
- (BOOL)isVisible { return self.mockVisible; }
- (void)toggleFullScreen:(id)sender {
  (void)sender;
  self.toggleFullScreenCalls++;
}
- (void)orderOut:(id)sender {
  (void)sender;
  self.orderOutCalls++;
  self.mockVisible = NO;
}
- (void)orderFront:(id)sender { self.mockVisible = YES; }
- (void)makeKeyAndOrderFront:(id)sender {
  (void)sender;
  self.mockVisible = YES;
}
- (void)close {
  self.closeCalls++;
  self.mockVisible = NO;
}
@end

// A window whose state on the screen a test says (shown, minimized, covered, the key window), the window server's
// own not asked: what window_state_bits and tell_state read of it.
@interface MockStateWindow : NSWindow
@property(nonatomic) BOOL mockVisible;
@property(nonatomic) BOOL mockMini;
@property(nonatomic) BOOL mockCovered;
@property(nonatomic) BOOL mockKey;
@end
@implementation MockStateWindow
- (BOOL)isVisible { return self.mockVisible; }
- (BOOL)isMiniaturized { return self.mockMini; }
- (NSWindowOcclusionState)occlusionState { return self.mockCovered ? 0 : NSWindowOcclusionStateVisible; }
- (BOOL)isKeyWindow { return self.mockKey; }
- (void)makeKeyAndOrderFront:(id)sender {
  (void)sender;
  self.mockVisible = YES;
}
- (void)orderOut:(id)sender {
  (void)sender;
  self.mockVisible = NO;
}
@end

// (what the window's own buttons do, counted: window_act's)
@interface MockActWindow : MockStateWindow
@property(nonatomic) int minis, zooms, closes;
@end
@implementation MockActWindow
- (void)miniaturize:(id)sender {
  (void)sender;
  self.minis++;
}
- (void)zoom:(id)sender {
  (void)sender;
  self.zooms++;
}
- (void)performClose:(id)sender {
  (void)sender;
  self.closes++;
}
@end

// The first window as hide to tray sees it (an MBWindow: its miniaturize: is the host's), shown or minimized as a test
// says, ordered out and front without the window server.
@interface MockTrayWindow : MBWindow
@property(nonatomic) BOOL mockVisible;
@property(nonatomic) BOOL mockMini;
@property(nonatomic) int orderOutCalls;
@property(nonatomic) int makeKeyCalls;
// (what its going tells first, as AppKit's resign-key notification does inside orderOut:, the window still visible)
@property(nonatomic) BOOL tellBeforeOut;
@end
@implementation MockTrayWindow
- (BOOL)isVisible { return self.mockVisible; }
- (BOOL)isMiniaturized { return self.mockMini; }
- (NSWindowOcclusionState)occlusionState { return self.mockVisible ? NSWindowOcclusionStateVisible : 0; }
- (void)makeKeyAndOrderFront:(id)sender {
  (void)sender;
  self.makeKeyCalls++;
  self.mockVisible = YES;
}
- (void)orderOut:(id)sender {
  (void)sender;
  self.orderOutCalls++;
  if (self.tellBeforeOut) tell_state();
  self.mockVisible = NO;
}
- (void)deminiaturize:(id)sender {
  (void)sender;
  self.mockMini = NO;
}
@end

@interface MockReentryView : MBView
@property(nonatomic) int requestFrameCalls;
@property(nonatomic) int drawFrameCalls;
@end
@implementation MockReentryView
- (void)requestFrame {
  self.requestFrameCalls++;
  [super requestFrame];
}
- (void)drawFrame {
  self.drawFrameCalls++;
  [super drawFrame];
}
@end

// A layer that counts its displays: one left dirty under a host's views shows whether a call laid out, displayed and
// committed the window's layer tree at once ([CATransaction flush]) or left it to the run loop's own commit.
@interface MBDisplayCountLayer : CALayer
@property(nonatomic) int displays;
@end
@implementation MBDisplayCountLayer
- (void)display {
  self.displays++;
}
@end

// Minimal runtime and renderer/views stubs for linking mac_app.m without the Pion runtime or GPU swapchain.
moonbit_string_t moonbit_make_string_raw(int32_t size) {
  int32_t n = size > 0 ? size : 0;
  uint32_t *hdr = calloc(1, 2 * sizeof(uint32_t) + (size_t)(n + 1) * sizeof(uint16_t));
  hdr[0] = (uint32_t)n;
  hdr[1] = 1u;
  return (moonbit_string_t)(hdr + 2);
}

moonbit_string_t moonbit_make_string(int32_t size, uint16_t value) {
  moonbit_string_t s = moonbit_make_string_raw(size);
  for (int32_t i = 0; i < size; i++) s[i] = value;
  return s;
}

moonbit_bytes_t moonbit_make_bytes(int32_t size, int value) {
  int32_t n = size > 0 ? size : 0;
  uint32_t *hdr = calloc(1, 2 * sizeof(uint32_t) + (size_t)(n + 1));
  hdr[0] = (uint32_t)n;
  hdr[1] = 1u;
  moonbit_bytes_t b = (moonbit_bytes_t)(hdr + 2);
  if (n > 0) memset(b, value, (size_t)n);
  return b;
}

void moonbit_incref(void *p) { (void)p; }
void moonbit_decref(void *p) { (void)p; }

moonbit_string_t mb_string_from_ns(NSString *s) {
  if (!s.length) return moonbit_make_string_raw(0);
  NSUInteger len = s.length;
  moonbit_string_t out = moonbit_make_string_raw((int32_t)len);
  [s getCharacters:out range:NSMakeRange(0, len)];
  return out;
}

NSString *mb_ns_from_string(moonbit_string_t s) {
  if (!s) return @"";
  int32_t len = Moonbit_array_length(s);
  return len > 0 ? [NSString stringWithCharacters:s length:(NSUInteger)len] : @"";
}

void mb_render_init(CAMetalLayer *layer) { (void)layer; }
static int trim_wid;
static unsigned trims_by_window[MB_WINS];
void mb_render_use(int wid) { trim_wid = wid; }
void mb_render_forget(int wid) {
  (void)wid;
  render_forget_calls++;
}
static int render_present_calls;
static int render_skip_hidden_calls;
static int render_set_size_calls;
static int render_adaptive_step_calls;
static int render_adaptive_settling_result;
void mb_render_set_size(double w, double h, double scale) {
  (void)w, (void)h, (void)scale;
  render_set_size_calls++;
}
void mb_render_present(const float *inst, int32_t count, double r, double g, double b) {
  (void)inst, (void)count, (void)r, (void)g, (void)b;
  render_present_calls++;
}
void mb_render_skip_hidden(void) { render_skip_hidden_calls++; }
// (the receipt the frame last presented carried: mac_app.m's mb_host_present)
static uint64_t render_last_receipt;
// (nonzero: the renderer fails the next presents, none counted as presented)
static int render_present_fail;
static int render_last_layers_changed;
int mb_render_present_frame(const float *inst, int32_t count, double r, double g, double b, uint64_t receipt,
                            int spin_changed) {
  render_last_layers_changed = spin_changed;
  render_last_receipt = receipt;
  mb_render_present(inst, count, r, g, b);
  return render_present_fail ? 0 : 1;
}
void mb_render_set_presented_hook(mb_render_presented_fn fn) { (void)fn; }
void mb_render_set_retry_hook(void (*fn)(int wid)) { (void)fn; }
// (what is told and given back as no window is shown, in order: S the app told, R a window's drawing trimmed, T the
// glyphs' tables)
static char trim_log[64];
static int trim_log_n;
static void trim_log_add(char c) {
  if (trim_log_n < (int)sizeof trim_log - 1) trim_log[trim_log_n++] = c;
  trim_log[trim_log_n] = 0;
}
int32_t mb_render_spin_pixels(const float *inst, int32_t count, int32_t pw, int32_t ph, double scale, uint8_t *bgra) {
  (void)inst, (void)count, (void)pw, (void)ph, (void)scale, (void)bgra;
  return 0;
}
uint64_t mb_render_spin_atlas_epoch(void) { return 0; }
int32_t mb_render_spin_ready(const float *inst, int32_t count) {
  (void)inst, (void)count;
  return 1;
}
void mb_render_trim(void) {
  if (trim_wid >= 0 && trim_wid < MB_WINS) trims_by_window[trim_wid]++;
  trim_log_add('R');
}
static int render_trim_window_calls;
// (the window drawing was put in place for, mb_render_use, as the last mb_render_trim_window came)
static int render_trim_window_last_wid = -1;
void mb_render_trim_window(void) {
  render_trim_window_calls++;
  render_trim_window_last_wid = trim_wid;
}
static int render_try_trim_window_calls;
static int render_try_trim_busy_left;
static void (^on_render_try_trim_busy)(void);
int mb_render_try_trim_window(void) {
  render_try_trim_window_calls++;
  if (render_try_trim_busy_left > 0) {
    render_try_trim_busy_left--;
    if (on_render_try_trim_busy) {
      void (^hook)(void) = on_render_try_trim_busy;
      on_render_try_trim_busy = nil;
      hook();
    }
    return 0;
  }
  mb_render_trim_window();
  return 1;
}
static dispatch_queue_t test_present_q;
static void test_ensure_present_q(void) {
  if (!test_present_q) {
    test_present_q = dispatch_queue_create("invar.test.present", DISPATCH_QUEUE_SERIAL);
  }
}
void mb_render_after_present(void (*cb)(void *), void *ctx) {
  if (!cb) return;
  test_ensure_present_q();
  dispatch_async(test_present_q, ^{
    dispatch_async(dispatch_get_main_queue(), ^{
      cb(ctx);
    });
  });
}
static void drain_present_and_main(void);
static CFTimeInterval main_text_trim_at;
void mb_text_trim(void) {
  main_text_trim_at = NSThread.isMainThread ? CACurrentMediaTime() : 0;
  trim_log_add('T');
}
int mb_render_gpu_unhealthy(void) { return 0; }
void mb_render_set_clear(int wid, int on) {
  render_clear_calls++;
  render_clear_last_wid = wid;
  render_clear_last_on = on;
}
int mb_render_set_window_screen_p3(int wid, int screen_p3) { (void)wid, (void)screen_p3; return 0; }
int32_t mb_host_surface_gamut(void) { return 0; }
void mb_render_set_bands(double top, double bottom, uint32_t ground) { (void)top, (void)bottom, (void)ground; }
int mb_render_adaptive_settling_of(int wid) {
  (void)wid;
  return render_adaptive_settling_result;
}
int mb_render_adaptive_step(int wid) {
  (void)wid;
  render_adaptive_step_calls++;
  return render_adaptive_settling_result;
}
static int render_frame_motion_calls;
// (the last frame motion told: its window, the display's top rate, whether it followed the frame before)
static int render_frame_motion_last_wid = -1, render_frame_motion_last_follows = -1;
static double render_frame_motion_last_top_hz = -1;
static MBFrameLink render_frame_last_link;
void mb_render_frame_motion(int wid, double period_s, double top_hz, int follows, int paced, int fallback,
                            MBFrameLink link) {
  (void)period_s, (void)paced, (void)fallback;
  render_frame_motion_calls++;
  render_frame_motion_last_wid = wid;
  render_frame_motion_last_follows = follows;
  render_frame_motion_last_top_hz = top_hz;
  render_frame_last_link = link;
}
// (each window's presenting busy as the test sets it: mb_render_present_busy_of, asked by each tick that would build)
static int render_present_busy[MB_WINS];
static int render_present_busy_calls;
int mb_render_present_busy_of(int wid) {
  render_present_busy_calls++;
  return wid >= 0 && wid < MB_WINS ? render_present_busy[wid] : 0;
}
void mb_render_frame_end(int wid) { (void)wid; }
void mb_render_said_windows(int windows, int screens) { (void)windows, (void)screens; }
int mb_render_snapshot(const char *path) {
  (void)path;
  return 1;
}
int32_t mb_host_layer_supported(void) { return 1; }
int32_t mb_render_layer_upload_bgra(int32_t layer_id, int32_t phys_w, int32_t phys_h, const uint8_t *bgra,
                                    int32_t row_bytes) {
  (void)layer_id; (void)phys_w; (void)phys_h; (void)bgra; (void)row_bytes;
  return 1;
}
static void (*test_mac_layer_destroy_hook)(int32_t);
BOOL mb_render_capture_surface(int32_t layer, IOSurfaceRef surface, int w, int h, BOOL mips, void (^done)(BOOL)) {
  (void)layer, (void)surface, (void)w, (void)h, (void)mips, (void)done;
  return NO;
}
void mb_render_set_layer_destroy_hook(void (*fn)(int32_t)) { test_mac_layer_destroy_hook = fn; }
void mb_text_set_scale(double scale) { (void)scale; }
void mb_text_window(mb_text_refusals *r) { (void)r; }

NSView *mb_views_root(CGRect frame) { return [[NSView alloc] initWithFrame:NSRectFromCGRect(frame)]; }
NSView *mb_views_root_of(int wid, CGRect frame) {
  (void)wid;
  return [[NSView alloc] initWithFrame:NSRectFromCGRect(frame)];
}
void mb_views_use(int wid) { (void)wid; }
void mb_views_forget(int wid) { (void)wid; }
static int test_views_pass_through_override;
static int test_views_point_in_page_override;
static int test_views_page_tracking_override;
static NSView *test_views_owned_view;
static int test_views_sync_hover_calls;
static int test_views_clear_hover_calls;

int mb_views_pass_through(double x, double y) {
  (void)x, (void)y;
  return test_views_pass_through_override;
}
int mb_views_point_in_page(double x, double y) {
  (void)x, (void)y;
  return test_views_point_in_page_override;
}
int mb_views_page_tracking(id ta) {
  (void)ta;
  return test_views_page_tracking_override;
}
int mb_views_owns_view(id view) {
  return test_views_owned_view != nil && view == test_views_owned_view ? 1 : 0;
}
void mb_views_sync_hover(double x, double y, id event) {
  (void)x, (void)y, (void)event;
  test_views_sync_hover_calls++;
}
void mb_views_clear_hover(id event) {
  (void)event;
  test_views_clear_hover_calls++;
}
void mb_views_note_input(int wid, id event) { (void)wid, (void)event; }
void mb_views_set_window_visible(int wid, int visible) {
  views_visible_calls++;
  views_visible_last_wid = wid;
  views_visible_last_on = visible;
}
void mb_views_set_app_hidden(int hidden) { (void)hidden; }
const char *mb_views_touch_at(double x, double y, double *slop) {
  (void)x, (void)y, (void)slop;
  return NULL;
}
void mb_views_snap_all(void) {}
int mb_views_snapping(void) { return 0; }
// (how many native views the run has, as apple_views.m counts them: none unless a test says)
static int test_views_count;
int mb_views_count(void) { return test_views_count; }
static int test_views_said;
int mb_views_said_count(int32_t wid) { return (void)wid, test_views_said; }
static int test_views_tx_dirty_override;
static int test_views_on_present_calls;
static int test_views_on_present_last_wid;
static int test_views_on_present_last_presented;
MBViewsFrame mb_views_frame_begin(int wid) { return (MBViewsFrame){.active = 1, .wid = wid, .present_attempted = 0}; }
int mb_views_tx_dirty(int wid) { return (void)wid, test_views_tx_dirty_override; }
void mb_views_on_present(int wid, int presented) {
  test_views_on_present_calls++;
  test_views_on_present_last_wid = wid;
  test_views_on_present_last_presented = presented;
}
void mb_views_frame_end(MBViewsFrame outer) { (void)outer; }

static int frame_calls;
static int close_cb_calls;
static int32_t dummy_window_close(int32_t wid) {
  (void)wid;
  close_cb_calls++;
  return 1;
}
// (keeps every window; which window it was asked in)
static int close_asked_in = -1;
static int32_t keep_window_close(int32_t wid) {
  close_asked_in = win_active == wid ? win_active : -2;
  return 0;
}
static void dummy_frame(int32_t wid, double w, double h, double scale, double t) {
  (void)wid, (void)w, (void)h, (void)scale, (void)t;
  frame_calls++;
}
static void dummy_key(int32_t wid, int32_t k, int32_t m) { (void)wid, (void)k, (void)m; }

static NSMutableArray<NSDictionary *> *drain_posts_on(NSString *want_ch) {
  NSMutableArray<NSDictionary *> *out = [NSMutableArray array];
  while (mb_host_post_take()) {
    NSString *ch = mb_ns_from_string(mb_host_post_next());
    NSString *js = mb_ns_from_string(mb_host_post_json());
    if ([ch isEqualToString:want_ch]) {
      NSData *d = [js dataUsingEncoding:NSUTF8StringEncoding];
      id parsed = d ? [NSJSONSerialization JSONObjectWithData:d options:0 error:NULL] : nil;
      if ([parsed isKindOfClass:NSDictionary.class]) [out addObject:parsed];
    }
  }
  return out;
}

static NSMutableArray<NSDictionary *> *drain_system_posts(void) { return drain_posts_on(@"system"); }

static int failed;
#define CHECK(c)                                                      \
  do {                                                                \
    if (!(c)) {                                                       \
      fprintf(stderr, "%s:%d: failed: %s\n", __FILE__, __LINE__, #c); \
      failed = 1;                                                     \
    }                                                                 \
  } while (0)

static void drain_main_queue(void) {
  __block BOOL drained = NO;
  dispatch_async(dispatch_get_main_queue(), ^{
    drained = YES;
  });
  for (double deadline = CACurrentMediaTime() + 5.0; !drained && CACurrentMediaTime() < deadline;)
    CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.005, true);
  CHECK(drained);
}

static void drain_present_and_main(void) {
  test_ensure_present_q();
  __block BOOL done = NO;
  dispatch_async(test_present_q, ^{
    dispatch_async(dispatch_get_main_queue(), ^{
      done = YES;
    });
  });
  for (double deadline = CACurrentMediaTime() + 5.0; !done && CACurrentMediaTime() < deadline;)
    CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.005, true);
  CHECK(done);
}

static void pump_until(BOOL (^cond)(void), double timeoutSec);
static BOOL wait_until(BOOL (^cond)(void), double most, const char *what, NSString *(^left)(void));
// (how long a wait for what is on its way may take at most: long, as it ends the moment the condition holds)
#define MB_TEST_WAIT_MOST 10.0
static int state_cb_calls, state_cb_last = -1;
static void count_state(int32_t st) {
  state_cb_calls++;
  state_cb_last = st;
}
// (an app that asks for a frame as it is told, whatever it is told: ui's app_state_taken did, not shown too)
static void log_state_asking(int32_t st) {
  count_state(st);
  trim_log_add('S');
  mb_host_request_frame();
}

// Use AppKit's actual window ordering and isVisible. Only the WindowServer's asynchronous
// occlusion bit is fixed so this also runs on a locked desktop.
@interface TrimWindow : NSWindow
@end
@implementation TrimWindow
- (NSWindowOcclusionState)occlusionState { return NSWindowOcclusionStateVisible; }
@end

static NSWindow *trim_window(int wid) {
  NSWindow *w = [[TrimWindow alloc] initWithContentRect:NSMakeRect(40 + wid * 100, 100, 80, 60)
                                             styleMask:NSWindowStyleMaskBorderless
                                               backing:NSBackingStoreBuffered defer:NO];
  w.releasedWhenClosed = NO;
  MBWinSlot *slot = [MBWinSlot new];
  slot.wid = wid;
  slot.win = w;
  win_slot_set(wid, slot);
  [w orderFrontRegardless];
  return w;
}

static void fire_trim(dispatch_block_t handler) {
  CHECK(handler != nil);
  if (handler) handler();
}
static void expire_hidden_trim(void) {
  CHECK(hidden_trim_timer && hidden_trim_pressure && hidden_trimmed_level == 0);
  fire_trim(trim_timeout);
  CHECK(!hidden_trim_timer && !hidden_trim_pressure && hidden_trimmed_level == 1);
}

static void pressure_in_frame(int32_t wid, double w, double h, double scale, double t) {
  (void)wid, (void)w, (void)h, (void)scale, (void)t;
  CHECK(in_app_frame && hidden_trim_pressure);
  fire_trim(trim_pressure);
  fire_trim(trim_timeout);
  CHECK(hidden_trim_after_frame && !strcmp(trim_log, "S"));
}

static void test_hidden_trim_timer(NSWindow *a) {
  // Let dispatch deliver the real one-shot on the main run loop. No call to the captured block here.
  [a orderFrontRegardless];
  tell_state();
  trim_log_n = 0;
  trim_log[0] = 0;
  main_text_trim_at = 0;
  [a orderOut:nil];
  double saved_grace = hidden_trim_grace;
  uint64_t saved_leeway = hidden_trim_leeway;
  hidden_trim_grace = 0.03;
  hidden_trim_leeway = 0;
  CFTimeInterval armed = CACurrentMediaTime();
  tell_state();
  hidden_trim_grace = saved_grace;
  hidden_trim_leeway = saved_leeway;
  CHECK(hidden_trim_timer && hidden_trim_pressure && !trim_log_n);
  CHECK(wait_until(^BOOL { return main_text_trim_at != 0; }, MB_TEST_WAIT_MOST, "hidden trim on main queue", nil));
  CHECK(main_text_trim_at - armed >= 0.029);
  CHECK(!hidden_trim_timer && !hidden_trim_pressure && hidden_trimmed_level == 1);
  tell_state();
  CHECK(!strcmp(trim_log, "RT"));
  printf("mac_tray_panel: 30 ms dispatch timer fired on main in %.1f ms\n", (main_text_trim_at - armed) * 1000);
}

static void asleep_frame(int32_t wid, double w, double h, double scale, double t) {
  (void)w, (void)h, (void)scale, (void)t;
  if (wid == 1 && displays_off()) trim_log_add('F');
}

static void held_retry_frame(int32_t wid, double w, double h, double scale, double t) {
  (void)wid, (void)w, (void)h, (void)scale, (void)t;
  static float retry_inst[64];
  frame_calls++;
  mb_host_present(retry_inst, 1, 0, 0, 0);
}

// A surface can leave while its host's visibility notice is still queued, or after that notice has started
// the wait. In either case the run still owns the shared resources through its layerless slot 0.
static void test_last_surface_trim(NSWindow *w) {
  embed_mode = YES;
  MBWinSlot *sentinel = [MBWinSlot new];
  sentinel.embedded = YES;
  sentinel.zoom = 1;
  win_slot_set(0, sentinel);
  mb_cb.frame = dummy_frame;
  for (int same_turn = 0; same_turn <= 1; same_turn++) {
    int32_t wid = mb_embed_attach_ex((__bridge void *)w.contentView, 0, 0);
    CHECK(wid > 0);
    [w orderFrontRegardless];
    drain_main_queue();
    CHECK(window_seen && !hidden_trim_timer && !hidden_trimmed_level);
    trim_log_n = 0;
    trim_log[0] = 0;
    [w orderOut:nil];
    if (!same_turn) {
      drain_main_queue();
      CHECK(!window_seen && hidden_trim_timer && hidden_trim_pressure && !trim_log_n);
    }
    dispatch_source_t old_timer = hidden_trim_timer, old_pressure = hidden_trim_pressure;
    dispatch_block_t old_due = trim_timeout;
    mb_embed_detach(wid);
    drain_main_queue();
    CHECK(win_slots.count == 1 && win_slot_of(0) == sentinel);
    CHECK(hidden_trim_timer && hidden_trim_pressure && !hidden_trimmed_level && !trim_log_n);
    if (old_timer) {
      CHECK(dispatch_source_testcancel(old_timer) && old_pressure && dispatch_source_testcancel(old_pressure));
      fire_trim(old_due);
      CHECK(!trim_log_n);
    }
    unsigned before = trims_by_window[0];
    fire_trim(same_turn ? trim_pressure : trim_timeout);
    tell_state();
    CHECK(!hidden_trim_timer && !hidden_trim_pressure && hidden_trimmed_level == 1);
    CHECK(trims_by_window[0] == before + 1 && !strcmp(trim_log, "RT"));
  }
  embed_mode = NO;
  printf("mac_tray_panel: last surface detached before and after the hide notification ok\n");
}

static void test_hidden_trim(void) {
  CFTimeInterval start = CACurrentMediaTime();
  CHECK(!win_slots && !state_cb);
  CHECK(MB_HIDDEN_TRIM_GRACE == 60.0);
  CHECK(hidden_trim_grace == 60.0 && hidden_trim_leeway == 5 * NSEC_PER_SEC);
  BOOL saved_outside = outside_frame_asked;
  int saved_seen = window_seen, saved_frames = frame_calls;
  mb_callbacks saved_cb = mb_cb;
  NSWindow *a = trim_window(0);
  tell_state();
  CHECK(window_seen && a.isVisible);
  trim_log_n = 0;
  trim_log[0] = 0;
  [a orderOut:nil];
  tell_state();
  CHECK(!window_seen && !a.isVisible);
  dispatch_source_t timer = hidden_trim_timer, pressure = hidden_trim_pressure;
  CHECK(timer && pressure && hidden_trimmed_level == 0);
  dispatch_block_t stale = trim_timeout;
  [a orderFrontRegardless];
  tell_state();
  CHECK(window_seen && a.isVisible);
  CHECK(trim_log_n == 0);
  printf("mac_tray_panel: short hide and show: trims='%s' (R render, T text)\n", trim_log);
  CHECK(!hidden_trim_timer && !hidden_trim_pressure && !hidden_trimmed_level);
  CHECK(timer && dispatch_source_testcancel(timer));
  CHECK(pressure && dispatch_source_testcancel(pressure));
  fire_trim(trim_pressure);
  CHECK(trim_log_n == 0);

  // A late fire from the previous hide cannot shorten this one. Repeated tells neither
  // move the deadline nor start another wait once it has fired.
  [a orderOut:nil];
  tell_state();
  CHECK(hidden_trim_timer && timer != hidden_trim_timer);
  timer = hidden_trim_timer;
  fire_trim(stale);
  tell_state();
  CHECK(hidden_trim_timer == timer && trim_log_n == 0);
  expire_hidden_trim();
  fire_trim(trim_timeout);
  tell_state();
  CHECK(!hidden_trim_timer && hidden_trimmed_level == 1 && !strcmp(trim_log, "RT"));

  // Sleep takes even a kept-warm window immediately, and supersedes both sources.
  trim_log_n = 0;
  trim_log[0] = 0;
  [a orderFrontRegardless];
  tell_state();
  win_slot_of(0).keepWarm = YES;
  [a orderOut:nil];
  tell_state();
  CHECK(hidden_trim_timer && !trim_log_n);
  screens_asleep = 1;
  tell_state();
  CHECK(!hidden_trim_timer && !hidden_trim_pressure && hidden_trimmed_level == 2 && !strcmp(trim_log, "RT"));
  fire_trim(trim_timeout);
  fire_trim(trim_pressure);
  tell_state();
  CHECK(hidden_trimmed_level == 2 && !strcmp(trim_log, "RT"));
  screens_asleep = 0;
  win_slot_of(0).keepWarm = NO;

  // Pressure and the deadline race for the same single trim.
  trim_log_n = 0;
  trim_log[0] = 0;
  [a orderFrontRegardless];
  tell_state();
  [a orderOut:nil];
  tell_state();
  CHECK(hidden_trim_pressure && dispatch_source_get_mask(hidden_trim_pressure) ==
        (DISPATCH_MEMORYPRESSURE_WARN | DISPATCH_MEMORYPRESSURE_CRITICAL));
  fire_trim(trim_pressure);
  CHECK(!hidden_trim_timer && !hidden_trim_pressure && hidden_trimmed_level == 1 && !strcmp(trim_log, "RT"));
  fire_trim(trim_pressure);
  fire_trim(trim_timeout);
  tell_state();
  CHECK(!hidden_trim_timer && !strcmp(trim_log, "RT"));

  // Two distinct ordered windows share the atlas. Only the last one out can start
  // the grace, and either can stop it, even before the host receives its notification.
  trim_log_n = 0;
  trim_log[0] = 0;
  [a orderFrontRegardless];
  NSWindow *b = trim_window(1);
  tell_state();
  CHECK(a.isVisible && b.isVisible && a.windowNumber > 0 && b.windowNumber > 0 && a.windowNumber != b.windowNumber);
  [a orderOut:nil];
  tell_state();
  CHECK(!a.isVisible && b.isVisible && window_seen && !hidden_trim_timer && !hidden_trimmed_level && !trim_log_n);
  [b orderOut:nil];
  tell_state();
  CHECK(!window_seen && hidden_trim_timer && !trim_log_n);
  [a orderFrontRegardless];
  tell_state();
  CHECK(window_seen && !hidden_trim_timer && !hidden_trimmed_level && !trim_log_n);
  [a orderOut:nil];
  tell_state();
  CHECK(hidden_trim_timer && !trim_log_n);
  [b orderFrontRegardless];
  fire_trim(trim_timeout);
  CHECK(!hidden_trim_timer && !hidden_trimmed_level && !trim_log_n);
  tell_state();
  CHECK(window_seen && !trim_log_n);

  printf("mac_tray_panel: deterministic hidden trim and two windows in %.1f ms\n", (CACurrentMediaTime() - start) * 1000);

  // A window brought back asleep draws its held first frame. Trim what it just made, once, after drawing.
  [b orderOut:nil];
  MBWinSlot *slot = win_slot_of(1);
  slot.noActivate = YES;
  slot.view = [[MBView alloc] initWithFrame:b.contentView.bounds];
  slot.view.wid = 1;
  mb_cb.frame = asleep_frame;
  [b.contentView addSubview:slot.view];
  screens_asleep = 1;
  tell_state();
  CHECK(hidden_trimmed_level == 2 && !hidden_trim_timer && strchr(trim_log, 'T'));
  trim_log_n = 0;
  trim_log[0] = 0;
  mb_host_window_set_visible(1, 1);
  drain_main_queue();
  CHECK(!slot.view.held && displays_off() && hidden_trimmed_level == 2 && !hidden_trim_timer);
  const char *frame = strrchr(trim_log, 'F');
  CHECK(frame && !strcmp(frame, "FRRT"));
  int asleep_trims = trim_log_n;
  tell_state();
  CHECK(trim_log_n == asleep_trims);
  printf("mac_tray_panel: reveal asleep (F frame) '%s'\n", trim_log);
  [slot.view.link invalidate];
  [slot.view removeFromSuperview];
  win_slot_remove(1);
  [b close];
  screens_asleep = 0;
  test_hidden_trim_timer(a);
  test_last_surface_trim(a);
  [a close];
  win_slots = nil;
  win_slots_reset_mirror();
  reset_hidden_trim();
  mb_cb = saved_cb;
  frame_calls = saved_frames;
  window_seen = saved_seen;
  outside_frame_asked = saved_outside;
  printf("mac_tray_panel: hidden trim including dispatch, sleep and detach in %.1f ms\n", (CACurrentMediaTime() - start) * 1000);
}

static void frame_asks_wake(int32_t wid, double w, double h, double scale, double t) {
  (void)wid, (void)w, (void)h, (void)scale, (void)t;
  frame_calls++;
  mb_host_wake_after(9000);
}

// 8. Multi-window: each window's own wake kept while another's frame draws (the first's at_moment never lost
// to a window beside it), each window's state told apart (op 8, tell_state told as focus moves between windows), a
// menu's item said with the key window's id, the first window brought back (Dock, bring_back) no longer hidden.
static void test_multiwindow_phase2a(MBView *v0, MBWinSlot *s0) {
  NSRect r = NSMakeRect(0, 0, 400, 300);
  MBView *v5 = [[MBView alloc] initWithFrame:r];
  v5.wid = 5;
  MockStateWindow *m5 = [[MockStateWindow alloc] initWithContentRect:r styleMask:NSWindowStyleMaskTitled
                                                             backing:NSBackingStoreBuffered defer:YES];
  MBWinSlot *s5 = [MBWinSlot new];
  s5.wid = 5;
  s5.win = m5;
  s5.view = v5;
  s5.a11yNodes = [NSMutableDictionary new];
  s5.a11yElements = [NSMutableDictionary new];
  win_slot_set(5, s5);
  CHECK(v5.wakeFor == -1);

  // 8a. The first's frame asks a wake (its tree's at_moment); the window beside it draws a frame asking none: the
  // first's wake is the run's still (it was set back to none by that frame, and the first drew no frame for it).
  mb_frame_fn saved_frame = mb_cb.frame;
  MBView *saved_view = the_view;
  wake_met();
  CHECK(wake_for == -1);
  the_view = v0;
  mb_host_wake_after(5000);
  double at0 = v0.wakeFor;
  CHECK(at0 > 0 && wake_for == at0);
  the_view = v5;
  [v5 drawFrameHere];
  CHECK(v0.wakeFor == at0);
  CHECK(wake_for == at0);
  // (its frame asking one later: the earliest is the run's, each window's its own)
  mb_cb.frame = frame_asks_wake;
  [v5 drawFrameHere];
  CHECK(v5.wakeFor > at0);
  CHECK(wake_for == at0);
  // (the first's frame asking none now: the one beside it is the run's)
  mb_cb.frame = dummy_frame;
  the_view = v0;
  [v0 drawFrameHere];
  CHECK(v0.wakeFor == -1);
  CHECK(wake_for == v5.wakeFor && wake_for > 0);
  // (met: every window's let go of, each frame asking its own again)
  wake_met();
  CHECK(wake_for == -1 && v0.wakeFor == -1 && v5.wakeFor == -1);
  // (a later wake of one window's, never the earliest as it was asked, armed as it becomes the run's: the window
  // whose wake was earlier drawing without it)
  the_view = v5;
  mb_host_wake_after(50);
  double at5 = v5.wakeFor;
  CHECK(wake_armed_for == at5);
  the_view = v0;
  mb_host_wake_after(200);
  double at0b = v0.wakeFor;
  CHECK(wake_for == at5 && wake_armed_for == at5);
  the_view = v5;
  [v5 drawFrameHere];
  CHECK(wake_for == at0b);
  CHECK(wake_armed_for == at0b);
  // (its dispatch comes: the links woken for it, nothing left armed)
  wait_until(^BOOL { return wake_armed_for < 0; }, MB_TEST_WAIT_MOST, "the armed wake's dispatch",
             ^NSString * { return [NSString stringWithFormat:@"wake armed for %.1f", wake_armed_for]; });
  CHECK(wake_armed_for < 0);
  wake_met();
  mb_cb.frame = saved_frame;
  the_view = saved_view;

  // 8b. Each window's state (op 8) and tell_state told as focus moves between windows, the app's as a whole the same.
  NSWindow *saved_w0 = s0.win;
  MockStateWindow *m0 = [[MockStateWindow alloc] initWithContentRect:r styleMask:NSWindowStyleMaskTitled
                                                             backing:NSBackingStoreBuffered defer:YES];
  s0.win = m0;
  fake_app_active = 1;
  uint64_t saved_asleep = asleep_at;
  int saved_screens = screens_asleep;
  asleep_at = 0;
  screens_asleep = 0;
  m0.mockVisible = YES;
  m0.mockKey = YES;
  m5.mockVisible = YES;
  m5.mockKey = NO;
  told_state = -1;
  told_windows = UINT64_MAX;
  state_cb_calls = 0;
  mb_host_set_app_state(count_state);
  tell_state();
  CHECK(state_cb_calls == 1 && state_cb_last == 3);
  CHECK(mb_host_windows(8, 0, NULL) == (8 | 3));
  CHECK(mb_host_windows(8, 5, NULL) == (8 | 1));
  CHECK(mb_host_windows(8, 9, NULL) == 0);
  CHECK(mb_host_windows(8, -1, NULL) == 0);
  // (the key window now the one beside the first: the app still shown and in front, told all the same)
  m0.mockKey = NO;
  m5.mockKey = YES;
  tell_state();
  CHECK(state_cb_calls == 2 && state_cb_last == 3);
  CHECK(mb_host_windows(8, 0, NULL) == (8 | 1));
  CHECK(mb_host_windows(8, 5, NULL) == (8 | 3));
  // (nothing changed: nothing told)
  tell_state();
  CHECK(state_cb_calls == 2);
  // (the first minimized, then covered: shown no more, told)
  m0.mockMini = YES;
  tell_state();
  CHECK(state_cb_calls == 3 && mb_host_windows(8, 0, NULL) == 8);
  m0.mockMini = NO;
  m0.mockCovered = YES;
  tell_state();
  CHECK(mb_host_windows(8, 0, NULL) == 8);
  m0.mockCovered = NO;
  // (the app behind another: no window of it in front)
  fake_app_active = 0;
  tell_state();
  CHECK(state_cb_last == 1 && mb_host_windows(8, 5, NULL) == (8 | 1));
  fake_app_active = 1;

  // 8c. A menu's item chosen says the key window's id with its action (the one beside the first), -1 with none.
  (void)drain_system_posts();
  MBAppDelegate *del = [MBAppDelegate new];
  NSMenuItem *item = [[NSMenuItem alloc] initWithTitle:@"New Tab" action:@selector(menuChosen:) keyEquivalent:@""];
  item.representedObject = @"newTab";
  [del menuChosen:item];
  NSArray<NSDictionary *> *said = drain_system_posts();
  BOOL found = NO;
  for (NSDictionary *d in said)
    if ([d[@"menu"] isEqual:@"newTab"]) {
      found = YES;
      CHECK([d[@"wid"] isEqual:@5]);
    }
  CHECK(found);
  m5.mockKey = NO;
  if (NSApp.keyWindow == nil || win_of(NSApp.keyWindow) < 0) {
    [del menuChosen:item];
    said = drain_system_posts();
    found = NO;
    for (NSDictionary *d in said)
      if ([d[@"menu"] isEqual:@"newTab"]) {
        found = YES;
        CHECK([d[@"wid"] isEqual:@(-1)]);
      }
    CHECK(found);
  }

  // 8d. The first hidden by the app (window_hide) while the one beside it is open: the run goes on; brought back by
  // the Dock (no reopen hook of the app's), shown and no longer said hidden.
  m0.mockVisible = NO;
  window_hidden = 1;
  [del applicationShouldHandleReopen:NSApp hasVisibleWindows:YES];
  CHECK(m0.mockVisible == YES);
  CHECK(window_hidden == 0);
  CHECK(mb_host_windows(8, 0, NULL) & 1);

  // 8e. Multi-window occlusion/minimization/hidden gating: an occluded/minimized/hidden window in a multi-window run
  // (even while window_seen == 1 from the other visible window) must skip mb_render_present (calling
  // mb_render_skip_hidden instead), skip mb_render_set_size & mb_render_adaptive_step, and NEVER fire the >0.25s
  // wedged-display-link rebind_all_links() watchdog that would tear down the visible window's display link.
  {
    int saved_active = win_active;
    MBWinSlot *s5 = win_slots[@5];
    MBView *v0 = s0.view;
    MBView *v5 = s5.view;
    // Attach v0 to m0 and v5 to m5 so v.window reflects mockVisible/mockMini/mockCovered accurately.
    NSView *saved_v0_super = v0.superview;
    NSView *saved_v5_super = v5.superview;
    m0.contentView = [[NSView alloc] initWithFrame:m0.contentLayoutRect];
    [m0.contentView addSubview:v0];
    m5.contentView = [[NSView alloc] initWithFrame:m5.contentLayoutRect];
    [m5.contentView addSubview:v5];
    s0.revealing = NO;
    s5.revealing = NO;
    m0.mockVisible = YES; m0.mockMini = NO; m0.mockCovered = NO;
    m5.mockVisible = YES; m5.mockMini = NO; m5.mockCovered = NO;
    tell_state();
    CHECK(window_seen == 1);

    // Give both views live fallback links so we can verify rebind_all_links() is NOT triggered.
    v0.link = [[MBFallbackDisplayLink alloc] initWithView:v0 target:v0 selector:@selector(tick:)];
    v5.link = [[MBFallbackDisplayLink alloc] initWithView:v5 target:v5 selector:@selector(tick:)];
    id<MBDisplayLink> saved_l0 = v0.link;
    id<MBDisplayLink> saved_l5 = v5.link;

    // Secondary window m5 occluded while primary m0 visible:
    m5.mockCovered = YES;
    tell_state();
    CHECK(window_seen == 1);
    float dummy_inst[60] = {0};
    render_present_calls = 0;
    render_skip_hidden_calls = 0;
    render_set_size_calls = 0;
    render_adaptive_step_calls = 0;
    render_adaptive_settling_result = 1;
    frame_calls = 0;

    win_use(5);
    mb_host_present(dummy_inst, 1, 0.0, 0.0, 0.0);
    CHECK(render_present_calls == 0);
    CHECK(render_skip_hidden_calls == 1);
    win_use(0);
    mb_host_present(dummy_inst, 1, 0.0, 0.0, 0.0);
    CHECK(render_present_calls == 1);
    CHECK(render_skip_hidden_calls == 1);

    v5.linkAskedAt = CACurrentMediaTime() - 0.5;
    [v5 requestFrame];
    CHECK(frame_calls == 0);
    CHECK(v0.link == saved_l0);
    v5.linkAskedAt = CACurrentMediaTime() - 0.5;
    wake_view_link(v5);
    CHECK(frame_calls == 0);
    CHECK(v0.link == saved_l0);

    win_use(5);
    [v5 drawFrameHere];
    CHECK(render_set_size_calls == 0);
    v5.wantFrame = NO;
    v5.lastSettleMs = -1.0;
    v5.link.paused = NO;
    [v5 tick:v5.link];
    CHECK(render_adaptive_step_calls == 0);
    CHECK(v5.link.paused == YES);

    // Held first-frame reveal on an occluded window must still present so held_shown() can run.
    v5.held = YES;
    render_present_calls = 0;
    render_skip_hidden_calls = 0;
    win_use(5);
    mb_host_present(dummy_inst, 1, 0.0, 0.0, 0.0);
    CHECK(render_present_calls == 1);
    CHECK(render_skip_hidden_calls == 0);
    v5.held = NO;

    // P1-4: When mb_host_present returns 0 (timed out / busy), a held window stays hidden and click-through and
    // requests a retry, and slot.revealing stays armed; once retry succeeds, held_shown() reveals and clears revealing.
    {
      __typeof__(mb_cb) saved_held_cb = mb_cb;
      int saved_held_calls = frame_calls;
      CGFloat saved_alpha = v5.window.alphaValue;
      BOOL saved_ignores = v5.window.ignoresMouseEvents;
      BOOL saved_hidden = s5.hiddenByApp;
      mb_cb.frame = held_retry_frame;
      frame_calls = 0;
      s5.hiddenByApp = NO;
      v5.held = YES;
      v5.window.alphaValue = 0.0;
      v5.window.ignoresMouseEvents = YES;
      v5.wantFrame = NO;
      s5.revealing = YES;
      render_present_fail = 1;
      [v5 drawFrame];
      CHECK(frame_calls == 1);
      CHECK(v5.held == YES);
      CHECK(v5.window.alphaValue == 0.0);
      CHECK(v5.window.ignoresMouseEvents == YES);
      CHECK(v5.wantFrame == YES);
      CHECK(s5.revealing == YES);
      render_present_fail = 0;
      [v5 drawFrame];
      CHECK(frame_calls == 2);
      CHECK(v5.held == NO);
      CHECK(v5.window.alphaValue == 1.0);
      CHECK(s5.revealing == NO);
      v5.window.alphaValue = saved_alpha;
      v5.window.ignoresMouseEvents = saved_ignores;
      s5.hiddenByApp = saved_hidden;
      mb_cb = saved_held_cb;
      frame_calls = saved_held_calls;
    }

    // One-shot slot.revealing allows presenting before WindowServer posts async occlusionState, forces spin_changed == 1
    // (avoiding same_as_shown_tx short-circuit on an already-shown static window), and clears after drawFrameHere.
    {
      __typeof__(mb_cb) saved_rev_cb = mb_cb;
      mb_cb.frame = held_retry_frame;
      render_present_calls = 0;
      render_skip_hidden_calls = 0;
      render_last_layers_changed = 0;
      render_present_fail = 0;
      s5.revealing = YES;
      win_use(5);
      mb_host_present(dummy_inst, 1, 0.0, 0.0, 0.0);
      CHECK(render_present_calls == 1 && render_skip_hidden_calls == 0 && render_last_layers_changed == 1);
      render_last_layers_changed = 0;
      [v5 drawFrameHere];
      CHECK(render_last_layers_changed == 1 && s5.revealing == NO);
      mb_cb = saved_rev_cb;
    }

    // rebind_all_links() must only arm linkAskedAt on visible windows, leaving occluded v5 with linkAskedAt == 0.
    v0.wantFrame = YES;
    v5.wantFrame = YES;
    rebind_all_links();
    CHECK(v0.linkAskedAt > 0);
    CHECK(v5.linkAskedAt == 0);
    [v0.link invalidate];
    [v5.link invalidate];
    v0.link = [[MBFallbackDisplayLink alloc] initWithView:v0 target:v0 selector:@selector(tick:)];
    v5.link = [[MBFallbackDisplayLink alloc] initWithView:v5 target:v5 selector:@selector(tick:)];
    saved_l0 = v0.link;
    saved_l5 = v5.link;

    // Minimized and hidden secondary window also skip present & watchdog:
    m5.mockCovered = NO;
    m5.mockMini = YES;
    render_present_calls = 0;
    render_skip_hidden_calls = 0;
    frame_calls = 0;
    win_use(5);
    mb_host_present(dummy_inst, 1, 0.0, 0.0, 0.0);
    CHECK(render_present_calls == 0 && render_skip_hidden_calls == 1);
    v5.linkAskedAt = CACurrentMediaTime() - 0.5;
    [v5 requestFrame];
    CHECK(frame_calls == 0 && v0.link == saved_l0);
    m5.mockMini = NO;
    m5.mockVisible = NO;
    render_present_calls = 0;
    render_skip_hidden_calls = 0;
    win_use(5);
    mb_host_present(dummy_inst, 1, 0.0, 0.0, 0.0);
    CHECK(render_present_calls == 0 && render_skip_hidden_calls == 1);

    // Primary window m0 occluded while secondary m5 visible (window_seen == 1!):
    m5.mockVisible = YES;
    m0.mockCovered = YES;
    tell_state();
    CHECK(window_seen == 1);
    render_present_calls = 0;
    render_skip_hidden_calls = 0;
    render_set_size_calls = 0;
    frame_calls = 0;
    win_use(0);
    mb_host_present(dummy_inst, 1, 0.0, 0.0, 0.0);
    CHECK(render_present_calls == 0 && render_skip_hidden_calls == 1);
    win_use(5);
    mb_host_present(dummy_inst, 1, 0.0, 0.0, 0.0);
    CHECK(render_present_calls == 1 && render_skip_hidden_calls == 1);
    v0.linkAskedAt = CACurrentMediaTime() - 0.5;
    [v0 requestFrame];
    CHECK(frame_calls == 0 && v5.link == saved_l5);
    win_use(0);
    [v0 drawFrameHere];
    CHECK(render_set_size_calls == 0);

    // Uncovering m0 restores normal rendering, set_size, and adaptive settling:
    m0.mockCovered = NO;
    tell_state();
    render_present_calls = 0;
    render_skip_hidden_calls = 0;
    render_set_size_calls = 0;
    render_adaptive_step_calls = 0;
    win_use(0);
    mb_host_present(dummy_inst, 1, 0.0, 0.0, 0.0);
    CHECK(render_present_calls == 1 && render_skip_hidden_calls == 0);
    [v0 drawFrameHere];
    CHECK(render_set_size_calls == 1);
    v0.wantFrame = NO;
    v0.lastSettleMs = -1.0;
    v0.link.paused = NO;
    [v0 tick:v0.link];
    CHECK(render_adaptive_step_calls == 1);
    CHECK(v0.link.paused == NO);

    // 8f. Every window hidden: the app told first, after the grace each window's drawing given back and the glyphs'
    // tables last, so nothing the app does as it is told makes again what was given back; a frame asked for while no
    // window is shown (the app's as it is told, or any after) wakes no link (no frame drawn after the trim), the frame
    // kept asked for; shown again, the shown window's link woken for it, the one still covered left paused.
    m0.mockCovered = YES;
    m5.mockCovered = YES;
    // (the window server's word that both are covered: what brought them out before (8d) no longer holds, 8h)
    s0.revealUntil = 0;
    s5.revealUntil = 0;
    v0.wantFrame = NO;
    v5.wantFrame = NO;
    v0.link.paused = YES;
    v5.link.paused = YES;
    trim_log_n = 0;
    trim_log[0] = 0;
    state_cb_calls = 0;
    mb_host_set_app_state(log_state_asking);
    tell_state();
    CHECK(window_seen == 0);
    CHECK(state_cb_calls == 1 && (state_cb_last & 1) == 0);
    CHECK(!strcmp(trim_log, "S"));
    expire_hidden_trim();
    CHECK(trim_log_n >= 3 && trim_log[0] == 'S' && strchr(trim_log, 'R') && trim_log[trim_log_n - 1] == 'T');
    CHECK(strchr(trim_log + 1, 'S') == NULL);
    CHECK(v0.wantFrame == YES && v5.wantFrame == YES);
    CHECK(v0.link.paused == YES && v5.link.paused == YES);
    [v0 requestFrame];
    mb_host_request_frame();
    CHECK(v0.link.paused == YES && v5.link.paused == YES);
    CHECK(v0.linkAskedAt == 0 && v5.linkAskedAt == 0);
    // (told again with nothing changed: not given back again, the app not told)
    CHECK(hidden_trimmed_level == 1);
    trim_log_n = 0;
    trim_log[0] = 0;
    tell_state();
    CHECK(state_cb_calls == 1 && trim_log_n == 0);
    // (told again and again while it stays hidden, a Space switched, another app's focus, occlusion, frames built
    // away meanwhile: never given back again, so what that gives back never asks for the frame that tells it again)
    for (int i = 0; i < 5; i++) {
      away_frame(YES);
      [v0 requestFrame];
      mb_host_request_frame();
      tell_state();
    }
    CHECK(state_cb_calls == 1 && trim_log_n == 0 && hidden_trimmed_level == 1);
    // (the displays off while hidden: given back once more, the kept-warm window too; then not again, asleep or awake)
    {
      BOOL saved_warm5 = s5.keepWarm;
      s5.keepWarm = YES;
      unsigned warm5 = trims_by_window[5];
      screens_asleep = 1;
      tell_state();
      CHECK(state_cb_calls == 1 && hidden_trimmed_level == 2);
      CHECK(strchr(trim_log, 'R') && strchr(trim_log, 'T') && trims_by_window[5] == warm5 + 1);
      trim_log_n = 0;
      trim_log[0] = 0;
      tell_state();
      CHECK(trim_log_n == 0 && trims_by_window[5] == warm5 + 1);
      screens_asleep = 0;
      tell_state();
      CHECK(state_cb_calls == 1 && trim_log_n == 0 && hidden_trimmed_level == 2);
      s5.keepWarm = saved_warm5;
    }
    // (shown again: links made again, the shown window's woken for the frame it kept asked for)
    m0.mockCovered = NO;
    trim_log_n = 0;
    trim_log[0] = 0;
    tell_state();
    CHECK(window_seen == 1 && state_cb_calls == 2 && (state_cb_last & 1) == 1);
    CHECK(trim_log_n == 1 && trim_log[0] == 'S');
    CHECK(v0.link != nil && v0.link.paused == NO);
    CHECK(v5.link != nil && v5.link.paused == YES);
    CHECK(hidden_trimmed_level == 0);
    // (hidden again: pressure delivered by a nested event loop waits for the frame to finish)
    m0.mockCovered = YES;
    s0.revealUntil = 0;
    trim_log_n = 0;
    trim_log[0] = 0;
    tell_state();
    CHECK(!strcmp(trim_log, "S"));
    mb_cb.frame = pressure_in_frame;
    [v0 drawFrameHere];
    mb_cb.frame = saved_frame;
    CHECK(!hidden_trim_after_frame && !hidden_trim_timer && !hidden_trim_pressure);
    CHECK(window_seen == 0 && state_cb_calls == 3 && hidden_trimmed_level == 1);
    CHECK(trim_log[0] == 'S' && strchr(trim_log, 'R') && trim_log[trim_log_n - 1] == 'T');
    trim_log_n = 0;
    trim_log[0] = 0;
    tell_state();
    CHECK(state_cb_calls == 3 && trim_log_n == 0);
    m0.mockCovered = NO;
    tell_state();
    CHECK(window_seen == 1 && hidden_trimmed_level == 0);
    m5.mockCovered = NO;
    mb_host_set_app_state(count_state);

    // 8g. Hidden while its link runs for a frame asked for (the link not stopped by hand first): the app's own hide
    // (mb_host_window_hide) stops the link, the frame kept asked for; no tick draws while it is out, not even one that
    // comes for it anyway (a tick already on its way, fired by hand: the main queue is this test's, its timers wait);
    // shown again, the frame drawn.
    {
      m5.mockCovered = YES;
      m0.mockVisible = YES;
      m0.mockCovered = NO;
      window_hidden = 0;
      tell_state();
      CHECK(window_seen == 1);
      [v0.link invalidate];
      MBFallbackDisplayLink *hl = [[MBFallbackDisplayLink alloc] initWithView:v0 target:v0 selector:@selector(tick:)];
      hl.preferredFrameRateRange = CAFrameRateRangeMake(120, 120, 120);
      v0.link = hl;
      [hl addToRunLoop:NSRunLoop.mainRunLoop forMode:NSRunLoopCommonModes];
      hl.paused = YES;
      v0.wantFrame = NO;
      v0.drawnWithWindowAt = 0;
      v0.linkAskedAt = 0;
      [v0 requestFrame];
      CHECK(hl.isPaused == NO && v0.wantFrame == YES);
      int drawn_before_hide = frames_drawn;
      mb_host_window_hide();
      CHECK(m0.mockVisible == NO && window_seen == 0);
      CHECK(hl.isPaused == YES && v0.wantFrame == YES);
      // (a tick on its way all the same: nothing drawn, the link stopped again, the frame still asked for)
      hl.paused = NO;
      [v0 tick:hl];
      CHECK(frames_drawn == drawn_before_hide);
      CHECK(hl.isPaused == YES && v0.wantFrame == YES);
      // (shown again: its link woken for the frame it kept asked for, and that frame drawn. The clock held still from
      // here to that frame: showing it makes its links again (rebind_all_links), which arms the wedged-link watchdog
      // then, and every request after (tell_state's own mb_host_request_frame, the one below) checks it, so a main
      // thread stalled 0.25 s anywhere between draws the frame at once, rightly (drawn, not lost), and the frame this
      // case asserts still asked for, and then drawn by its tick, is gone)
      m0.mockVisible = YES;
      window_hidden = 0;
      TestClock saved_clock = save_clock();
      test_media_held = CACurrentMediaTime();
      tell_state();
      CHECK(window_seen == 1 && v0.wantFrame == YES);
      CHECK(v0.link != nil && v0.link.paused == NO);
      [hl invalidate];
      [v0.link invalidate];
      MBFallbackDisplayLink *sl = [[MBFallbackDisplayLink alloc] initWithView:v0 target:v0 selector:@selector(tick:)];
      sl.preferredFrameRateRange = CAFrameRateRangeMake(120, 120, 120);
      v0.link = sl;
      [sl addToRunLoop:NSRunLoop.mainRunLoop forMode:NSRunLoopCommonModes];
      sl.paused = YES;
      [v0 requestFrame];
      CHECK(sl.isPaused == NO);
      [v0 tick:sl];
      restore_clock(saved_clock);
      CHECK(frames_drawn == drawn_before_hide + 1);
      m5.mockCovered = NO;
      tell_state();
    }

    // 8h. Brought back (bring_back, as the Dock or the app brings the first window out) before the window server says it
    // is uncovered (occlusion still 0): its link woken for a frame at once, and what it draws not given back by the
    // tell_state that follows, nor once its first frame is drawn within the reveal grace. Hidden by the app or still
    // covered after the reveal grace, it starts the separate wait to give back shared resources.
    // Also verify tell_state() disarms stale linkAskedAt when a window becomes hidden/occluded so a >250ms
    // occlusion/hide never falsely trips the wedged-display-link synchronous drawFrame watchdog on bring_back().
    {
      // Secondary occluded while primary stays visible and state is unchanged on tell_state():
      // tell_state() itself (not only mb_host_request_frame()) disarms only the occluded window's linkAskedAt.
      m5.mockCovered = YES;
      tell_state();
      v0.linkAskedAt = CACurrentMediaTime();
      v5.linkAskedAt = CACurrentMediaTime() - 1.0;
      tell_state();
      CHECK(window_seen == 1);
      CHECK(v5.linkAskedAt == 0);
      CHECK(v0.linkAskedAt > 0);
      // Primary becomes hidden/occluded after an earlier requestFrame armed linkAskedAt (>250ms ago):
      // tell_state() must disarm linkAskedAt so bring_back() never falsely trips the wedged-link watchdog.
      v0.linkAskedAt = CACurrentMediaTime() - 1.0;
      m0.mockVisible = NO;
      m0.mockCovered = YES;
      s0.revealing = NO;
      tell_state();
      CHECK(window_seen == 0);
      CHECK(v0.linkAskedAt == 0);
      v0.link.paused = YES;
      v0.wantFrame = NO;
      trim_log_n = 0;
      trim_log[0] = 0;
      tell_state_again_owed = NO;
      bring_back();
      CHECK(m0.mockVisible == YES && s0.revealing == YES);
      CHECK(!hidden_trim_timer && !hidden_trimmed_level);
      CHECK(s0.revealUntil > 0);
      // Extend the 500 ms reveal grace past scheduler preemption under heavy CI load.
      s0.revealUntil = CACurrentMediaTime() + 60.0;
      // (looked at again as its grace ends, nothing else telling of it: its first frame drawn, left covered)
      CHECK(tell_state_again_owed == YES);
      CHECK(v0.link.paused == NO && v0.wantFrame == YES);
      CHECK(strchr(trim_log, 'R') == NULL);
      s0.revealing = NO;  // (its first frame drawn: drawFrameHere clears it)
      tell_state();
      CHECK(strchr(trim_log, 'R') == NULL);
      mb_host_window_hide();
      CHECK(!strchr(trim_log, 'R') && !strchr(trim_log, 'T'));
      expire_hidden_trim();
      CHECK(m0.mockVisible == NO && strchr(trim_log, 'R') != NULL);
      // (told again while it stays hidden: not given back again)
      trim_log_n = 0;
      trim_log[0] = 0;
      tell_state();
      CHECK(trim_log_n == 0);
      // (brought out by the app and left covered: given back once the grace is over)
      trim_log_n = 0;
      trim_log[0] = 0;
      bring_back();
      CHECK(s0.revealUntil > 0);
      s0.revealUntil = CACurrentMediaTime() + 60.0;
      s0.revealing = NO;
      tell_state();
      CHECK(strchr(trim_log, 'R') == NULL);
      s0.revealUntil = CACurrentMediaTime() - 1.0;
      tell_state();
      CHECK(!strchr(trim_log, 'R') && !strchr(trim_log, 'T'));
      expire_hidden_trim();
      CHECK(strchr(trim_log, 'R') != NULL && strchr(trim_log, 'T') != NULL);
      trim_log_n = 0;
      trim_log[0] = 0;
      tell_state();
      CHECK(trim_log_n == 0);
      m0.mockCovered = NO;
      m0.mockVisible = YES;
      m5.mockCovered = NO;
      window_hidden = 0;
      tell_state();
      CHECK(window_seen == 1);
    }

    // Hiding the last visible panel reaches the global hidden-window trim through tell_state.
    mb_host_set_app_state(NULL);
    s5.panel = YES;
    s5.keepWarm = YES;
    s0.revealUntil = s5.revealUntil = 0;
    m0.mockVisible = NO;
    m5.mockVisible = YES;
    m5.mockCovered = NO;
    tell_state();
    CHECK(window_seen == 1);
    unsigned normal = trims_by_window[0], warm = trims_by_window[5];
    m5.mockVisible = NO;
    tell_state();
    CHECK(trims_by_window[0] == normal && trims_by_window[5] == warm);
    expire_hidden_trim();
    CHECK(window_seen == 0 && trims_by_window[0] > normal && trims_by_window[5] == warm);
    trim_all_renders(YES);
    CHECK(trims_by_window[5] == warm + 1);
    screens_asleep = 1;
    trim_hidden();
    CHECK(trims_by_window[5] == warm + 2);
    screens_asleep = 0;
    win_slot_remove(0);
    trim_hidden();
    CHECK(trims_by_window[5] == warm + 2);
    win_slot_set(0, s0);
    m0.mockVisible = m5.mockVisible = YES;
    printf("mac_tray_panel: last visible and single kept-warm panel retained, forced and sleep trims checked\n");
    render_adaptive_settling_result = 0;
    [v0.link invalidate]; v0.link = nil;
    [v5.link invalidate]; v5.link = nil;
    [saved_v0_super addSubview:v0];
    if (saved_v5_super) [saved_v5_super addSubview:v5];
    win_use(saved_active);
  }

  mb_host_set_app_state(NULL);
  fake_app_active = -1;
  asleep_at = saved_asleep;
  screens_asleep = saved_screens;
  s0.win = saved_w0;
  win_slot_remove(5);
  told_state = -1;
  told_windows = UINT64_MAX;
}

@interface MBFallbackLinkProbe : NSObject
@property(nonatomic) int ticks;
@property(nonatomic) CFTimeInterval lastTs;
@property(nonatomic) CFTimeInterval lastTargetTs;
@property(nonatomic) BOOL invalidateOnTick;
@end
@implementation MBFallbackLinkProbe
- (void)onTick:(id<MBDisplayLink>)l {
  self.ticks++;
  self.lastTs = l.timestamp;
  self.lastTargetTs = l.targetTimestamp;
  if (self.invalidateOnTick) [l invalidate];
}
@end

static void pump_until(BOOL (^cond)(void), double timeoutSec) {
  if (cond()) return;
  CFTimeInterval deadline = CACurrentMediaTime() + timeoutSec;
  do {
    CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.01, true);
  } while (!cond() && CACurrentMediaTime() < deadline);
}
// The main run loop run till `cond` holds, `most` seconds at most: YES as soon as it does (a loaded runner waits as
// long as it takes, a quick one no longer than that), NO past `most`, said on stderr with how long it waited and what
// it waited for (`what`) and what still stood (`left`, asked then).
static BOOL wait_until(BOOL (^cond)(void), double most, const char *what, NSString *(^left)(void)) {
  CFTimeInterval t0 = CACurrentMediaTime();
  pump_until(cond, most);
  if (cond()) return YES;
  fprintf(stderr, "mac_tray_panel_test: waited %.2f s for %s, not there: %s\n", CACurrentMediaTime() - t0, what,
          left ? left().UTF8String : "");
  return NO;
}
// (which of these windows' slots are still there, for wait_until's `left`)
static NSString *slots_left(NSArray<NSNumber *> *wids) {
  NSMutableArray *out = [NSMutableArray new];
  for (NSNumber *w in wids) {
    MBWinSlot *s = win_slots[w];
    if (s) [out addObject:[NSString stringWithFormat:@"window %d (visible %d)", w.intValue, s.win.isVisible ? 1 : 0]];
  }
  return out.count ? [out componentsJoinedByString:@", "] : @"none";
}

static int stale_consume_calls;
static int stale_consume_repost;
static int stale_consume_taken;
static void consume_without_frame(int32_t kind, int32_t id, int32_t state) {
  (void)id, (void)state;
  if (kind != MB_OUTSIDE_POSTED) return;
  stale_consume_calls++;
  stale_consume_taken += (int)drain_system_posts().count;
  if (stale_consume_repost > 0) {
    stale_consume_repost--;
    say_system(@{@"signal_only_second" : @YES});
  }
}

// 9. No window of the run on the screen (the first put away, its panel not opened yet): what is posted still has the
// frame that hands it on, built off the display link, one for each telling; with a window shown the frame is the
// link's, a consumed post without a frame request must not drive pre-existing animation wantFrame, and a frame that
// asked for nothing is not drawn again.
static void test_away_frame(MBView *v0, MBWinSlot *s0) {
  mb_frame_fn saved_frame = mb_cb.frame;
  MBView *saved_view = the_view;
  NSWindow *saved_w0 = s0.win;
  mb_outside_fn saved_outside = outside_cb;
  int saved_seen = window_seen;
  NSRect r = NSMakeRect(0, 0, 400, 300);
  MockStateWindow *m0 = [[MockStateWindow alloc] initWithContentRect:r styleMask:NSWindowStyleMaskTitled
                                                             backing:NSBackingStoreBuffered defer:YES];
  m0.mockVisible = NO;
  s0.win = m0;
  the_view = v0;
  mb_cb.frame = dummy_frame;
  outside_cb = NULL;
  // (the view's own window off the screen too: its display link draws nothing meanwhile)
  NSWindow *real = v0.window;
  BOOL was_on = real.isVisible;
  [real orderOut:nil];
  pump_until(^BOOL { return NO; }, 0.3);
  (void)drain_system_posts();

  window_seen = 0;
  v0.wantFrame = NO;
  frame_calls = 0;
  say_system(@{@"tray_activate" : @{@"kind" : @"primary"}});
  wait_until(^BOOL { return frame_calls > 0; }, MB_TEST_WAIT_MOST, "the frame asked from outside",
             ^NSString * { return [NSString stringWithFormat:@"frame calls %d", frame_calls]; });
  CHECK(frame_calls == 1);
  CHECK(v0.wantFrame == NO);
  CHECK(drain_system_posts().count == 1);
  // (nothing asked for: nothing built)
  away_frame(NO);
  CHECK(frame_calls == 1);
  away_frame(YES);
  CHECK(frame_calls == 1);
  // (already-consumed post with pre-existing animation wantFrame must NOT drive a background frame and must keep wantFrame)
  outside_cb = consume_without_frame;
  stale_consume_calls = 0;
  stale_consume_repost = 0;
  stale_consume_taken = 0;
  v0.wantFrame = YES;
  say_system(@{@"signal_only" : @YES});
  wait_until(^BOOL { return stale_consume_calls > 0; }, MB_TEST_WAIT_MOST, "the posted telling taken",
             ^NSString * { return [NSString stringWithFormat:@"taken %d", stale_consume_calls]; });
  pump_until(^BOOL { return NO; }, 0.05);
  CHECK(stale_consume_calls == 1);
  CHECK(stale_consume_taken == 1);
  CHECK(frame_calls == 1);
  CHECK(v0.wantFrame == YES);
  // (overlapping second signal-only post queued during first outside_cb must be handled by its own wake with 0 frames)
  stale_consume_calls = 0;
  stale_consume_repost = 1;
  stale_consume_taken = 0;
  v0.wantFrame = NO;
  say_system(@{@"signal_only_first" : @YES});
  wait_until(^BOOL { return stale_consume_calls >= 2; }, MB_TEST_WAIT_MOST, "the posted telling taken",
             ^NSString * { return [NSString stringWithFormat:@"taken %d", stale_consume_calls]; });
  pump_until(^BOOL { return NO; }, 0.05);
  CHECK(stale_consume_calls == 2);
  CHECK(stale_consume_taken == 2);
  CHECK(frame_calls == 1);
  CHECK(v0.wantFrame == NO);
  outside_cb = NULL;
  // (a window shown: the frame is its display link's)
  window_seen = 1;
  v0.wantFrame = YES;
  away_frame(YES);
  CHECK(frame_calls == 1);
  // (the app's own frame being built: not built again inside it)
  window_seen = 0;
  in_app_frame = YES;
  away_frame(YES);
  in_app_frame = NO;
  CHECK(frame_calls == 1);
  // (kept for once that frame is done: drawFrameHere's end builds it)
  CHECK(away_frame_after == YES);
  away_frame_after = NO;
  // (embedded host mode: never falls back to an embedded view as wid 0)
  embed_mode = YES;
  v0.wantFrame = YES;
  away_frame(YES);
  embed_mode = NO;
  CHECK(frame_calls == 1);

  v0.wantFrame = NO;
  if (was_on) [real orderFront:nil];
  window_seen = saved_seen;
  outside_cb = saved_outside;
  mb_cb.frame = saved_frame;
  the_view = saved_view;
  s0.win = saved_w0;
}

// 9b. No window of the run on the screen: what comes from outside has its frame built at once, nothing presented
// (hostapi::frame_unpresented, op 11, says so to the app), as win_app.c's outside_asked: a worker's wake
// (mb_host_wake_now, from another thread; a burst of them one frame), a native view's page's word or a microphone's
// input (mb_host_outside_frame; a burst of them in one turn one frame), and a telling the app asks a frame for
// (mb_host_outside). What the app asks of itself (requestFrame: a motion, a timer's wake) and a telling that asks for
// nothing build no frame till a window is shown.
static int away_unpresented, away_presents_in_frame, away_ask_own, away_ask_timer;
// (a frame that runs a nested run loop, as a sheet it opens does, a wake coming meanwhile)
static int away_nest, away_depth, away_depth_most, away_unseen_after_nest = -1;
static void away_counting_frame(int32_t wid, double w, double h, double scale, double t) {
  (void)wid, (void)w, (void)h, (void)scale, (void)t;
  frame_calls++;
  if (++away_depth > away_depth_most) away_depth_most = away_depth;
  if (away_nest) {
    away_nest = 0;
    mb_host_wake_now();
    CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.15, false);
    away_unseen_after_nest = mb_host_windows(11, 0, NULL);
  }
  if (mb_host_windows(11, 0, NULL)) away_unpresented++;
  // (the frame hands the host what it drew, as an app that does not read op 11 would: not put on the screen)
  int before = render_present_calls;
  mb_host_present(NULL, 0, 0, 0, 0);
  away_presents_in_frame += render_present_calls - before;
  // (a motion under way: it asks for the next frame itself)
  if (away_ask_own) mb_host_request_frame();
  // (a timer of its own: the next step of a cycle, a toast's end)
  if (away_ask_timer) mb_host_wake_after(30);
  away_depth--;
}
static int away_told_asks;
static void away_outside_cb(int32_t kind, int32_t id, int32_t state) {
  (void)kind, (void)id, (void)state;
  if (away_told_asks) mb_host_request_frame();
}
static void test_away_outside_wakes(MBView *v0, MBWinSlot *s0) {
  mb_frame_fn saved_frame = mb_cb.frame;
  MBView *saved_view = the_view;
  NSWindow *saved_w0 = s0.win;
  mb_outside_fn saved_outside = outside_cb;
  int saved_seen = window_seen;
  NSRect r = NSMakeRect(0, 0, 400, 300);
  MockStateWindow *m0 = [[MockStateWindow alloc] initWithContentRect:r styleMask:NSWindowStyleMaskTitled
                                                             backing:NSBackingStoreBuffered defer:YES];
  m0.mockVisible = NO;
  s0.win = m0;
  the_view = v0;
  mb_cb.frame = away_counting_frame;
  outside_cb = away_outside_cb;
  NSWindow *real = v0.window;
  BOOL was_on = real.isVisible;
  [real orderOut:nil];
  pump_until(^BOOL { return NO; }, 0.3);
  (void)drain_system_posts();
  window_seen = 0;
  v0.wantFrame = NO;
  frame_calls = 0;
  away_unpresented = away_presents_in_frame = away_ask_own = away_told_asks = 0;
  int skipped0 = render_skip_hidden_calls;

  // (a worker's wake from its own thread: one frame, built and not presented)
  dispatch_async(dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0), ^{ mb_host_wake_now(); });
  wait_until(^BOOL { return frame_calls > 0; }, MB_TEST_WAIT_MOST, "the frame asked from outside",
             ^NSString * { return [NSString stringWithFormat:@"frame calls %d", frame_calls]; });
  pump_until(^BOOL { return NO; }, 0.05);
  CHECK(frame_calls == 1);
  CHECK(away_unpresented == 1);
  CHECK(away_presents_in_frame == 0);
  CHECK(render_skip_hidden_calls == skipped0 + 1);
  CHECK(v0.wantFrame == NO);
  // (a burst of wakes before the main thread takes them: one frame)
  dispatch_sync(dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0), ^{
    for (int i = 0; i < 20; i++) mb_host_wake_now();
  });
  wait_until(^BOOL { return frame_calls > 1; }, MB_TEST_WAIT_MOST, "the frame asked from outside",
             ^NSString * { return [NSString stringWithFormat:@"frame calls %d", frame_calls]; });
  pump_until(^BOOL { return NO; }, 0.05);
  CHECK(frame_calls == 2);
  // (a page's words, a dozen in one turn of the main queue: one frame, which takes them all)
  for (int i = 0; i < 12; i++) mb_host_outside_frame();
  wait_until(^BOOL { return frame_calls > 2; }, MB_TEST_WAIT_MOST, "the frame asked from outside",
             ^NSString * { return [NSString stringWithFormat:@"frame calls %d", frame_calls]; });
  pump_until(^BOOL { return NO; }, 0.05);
  CHECK(frame_calls == 3);
  // (a telling the app asks a frame for: built; one it asks nothing for: none)
  away_told_asks = 1;
  mb_host_outside(MB_OUTSIDE_VIEW, 7, 0);
  wait_until(^BOOL { return frame_calls > 3; }, MB_TEST_WAIT_MOST, "the frame asked from outside",
             ^NSString * { return [NSString stringWithFormat:@"frame calls %d", frame_calls]; });
  pump_until(^BOOL { return NO; }, 0.05);
  CHECK(frame_calls == 4);
  away_told_asks = 0;
  mb_host_outside(MB_OUTSIDE_IMAGE, 7, 1);
  pump_until(^BOOL { return NO; }, 0.1);
  CHECK(frame_calls == 4);
  CHECK(away_unpresented == 4);
  CHECK(away_presents_in_frame == 0);
  // (a timer the app asks for in a frame built out of sight: its time comes and goes with nothing built; met by the
  // first frame the window draws once it is shown)
  away_ask_timer = 1;
  mb_host_wake_now();
  wait_until(^BOOL { return frame_calls > 4; }, MB_TEST_WAIT_MOST, "the timer's frame",
             ^NSString * { return [NSString stringWithFormat:@"frame calls %d", frame_calls]; });
  away_ask_timer = 0;
  CHECK(frame_calls == 5);
  CHECK(wake_for >= 0);
  pump_until(^BOOL { return NO; }, 0.3);
  CHECK(frame_calls == 5);
  CHECK(wake_for >= 0 && mb_now_ms() > wake_for);
  {
    [real orderFront:nil];
    s0.revealing = YES;
    id<MBDisplayLink> was_link = v0.link;
    MBFallbackDisplayLink *tl = [[MBFallbackDisplayLink alloc] initWithView:v0 target:v0 selector:@selector(tick:)];
    tl.paused = NO;
    v0.link = tl;
    v0.drawnWithWindowAt = 0;
    CHECK(view_window_shown(v0));
    [v0 tick:tl];
    CHECK(frame_calls == 6);
    CHECK(wake_for < 0);
    v0.link = was_link;
    [tl invalidate];
    s0.revealing = NO;
    [real orderOut:nil];
    pump_until(^BOOL { return NO; }, 0.1);
    v0.wantFrame = NO;
  }
  // (what the app asks of itself: nothing built, the frame kept asked for till a window is shown)
  mb_host_request_frame();
  pump_until(^BOOL { return NO; }, 0.1);
  CHECK(frame_calls == 6);
  CHECK(v0.wantFrame == YES);
  // (a motion under way as an outside frame is built: that frame alone, the next waits)
  away_ask_own = 1;
  mb_host_wake_now();
  wait_until(^BOOL { return frame_calls > 6; }, MB_TEST_WAIT_MOST, "the frame asked from outside",
             ^NSString * { return [NSString stringWithFormat:@"frame calls %d", frame_calls]; });
  pump_until(^BOOL { return NO; }, 0.2);
  CHECK(frame_calls == 7);
  CHECK(v0.wantFrame == YES);
  away_ask_own = 0;
  // (a wake while such a frame runs a nested run loop: no frame inside it, that frame still unpresented after it, the
  // wake's frame built once it is done)
  v0.wantFrame = NO;
  away_depth_most = 0;
  away_nest = 1;
  mb_host_wake_now();
  wait_until(^BOOL { return frame_calls > 8; }, MB_TEST_WAIT_MOST, "the frame asked from outside",
             ^NSString * { return [NSString stringWithFormat:@"frame calls %d", frame_calls]; });
  pump_until(^BOOL { return NO; }, 0.2);
  CHECK(frame_calls == 9);
  CHECK(away_depth_most == 1);
  CHECK(away_unseen_after_nest == 1);
  CHECK(away_frame_after == NO);
  // (a window shown: the outside's frame is the display link's, none built here)
  window_seen = 1;
  mb_host_wake_now();
  mb_host_outside_frame();
  pump_until(^BOOL { return NO; }, 0.1);
  CHECK(frame_calls == 9);

  v0.wantFrame = NO;
  if (was_on) [real orderFront:nil];
  window_seen = saved_seen;
  outside_cb = saved_outside;
  mb_cb.frame = saved_frame;
  the_view = saved_view;
  s0.win = saved_w0;
}

// 9b2. An embedded surface nobody sees (attached into no window): built once with nothing asked, at the size it was
// attached at, nothing presented; then for what comes from outside for it alone, however little the others are asked;
// never for what the app asks of itself; and for a page that does not stop, no more often than away_frames.h has it,
// its last word taken all the same.
static int embed_frames[MB_WINS], embed_presents, embed_seen, embed_ask_own;
static double embed_w[MB_WINS], embed_h[MB_WINS];
static void embed_counting_frame(int32_t wid, double w, double h, double scale, double t) {
  (void)scale, (void)t;
  embed_frames[wid]++;
  embed_w[wid] = w, embed_h[wid] = h;
  if (!mb_host_windows(11, 0, NULL)) embed_seen++;
  int before = render_present_calls;
  mb_host_present(NULL, 0, 0, 0, 0);
  embed_presents += render_present_calls - before;
  if (test_views_said > 0) test_views_said = test_views_said > 64 ? test_views_said - 64 : 0;
  if (embed_ask_own) mb_host_request_frame();
}
static void test_embed_away_frames(void) {
  mb_frame_fn saved_frame = mb_cb.frame;
  mb_outside_fn saved_outside = outside_cb;
  BOOL saved_embed = embed_mode;
  mb_cb.frame = embed_counting_frame;
  outside_cb = away_outside_cb;
  away_told_asks = 0;
  embed_mode = YES;
  int a = mb_embed_attach_ex(NULL, 0, 0), b = mb_embed_attach_ex(NULL, 0, 0);
  CHECK(a > 0 && b > 0 && a != b);
  if (a > 0 && b > 0) {
    // (not inside the host's call; then each once, nothing having asked)
    CHECK(embed_frames[a] == 0 && embed_frames[b] == 0);
    wait_until(^BOOL { return embed_frames[a] > 0 && embed_frames[b] > 0; }, MB_TEST_WAIT_MOST, "the first frames unseen",
               ^NSString * { return [NSString stringWithFormat:@"%d, %d", embed_frames[a], embed_frames[b]]; });
    pump_until(^BOOL { return NO; }, 0.3);
    CHECK(embed_frames[a] == 1 && embed_frames[b] == 1);
    CHECK(embed_w[a] == 240 && embed_h[a] == 600);
    // (one page's word: its own surface's frame; what is everyone's: each one)
    mb_host_outside_frame_in(a);
    pump_until(^BOOL { return embed_frames[a] > 1; }, 2.0);
    pump_until(^BOOL { return NO; }, 0.1);
    CHECK(embed_frames[a] == 2 && embed_frames[b] == 1);
    dispatch_sync(dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0), ^{ mb_host_wake_now(); });
    pump_until(^BOOL { return embed_frames[a] > 2 && embed_frames[b] > 1; }, 2.0);
    pump_until(^BOOL { return NO; }, 0.1);
    CHECK(embed_frames[a] == 3 && embed_frames[b] == 2);
    // (a telling that asks a frame: built; one that asks none, and the app's own asking: not)
    away_told_asks = 1;
    mb_host_outside(MB_OUTSIDE_VIEW, 7, 0);
    pump_until(^BOOL { return embed_frames[a] > 3 && embed_frames[b] > 2; }, 2.0);
    CHECK(embed_frames[a] == 4 && embed_frames[b] == 3);
    away_told_asks = 0;
    mb_host_outside(MB_OUTSIDE_VIEW, 7, 0);
    mb_host_request_frame();
    pump_until(^BOOL { return NO; }, 0.2);
    CHECK(embed_frames[a] == 4 && embed_frames[b] == 3);
    // (a motion going as one is built: that one alone)
    embed_ask_own = 1;
    mb_host_outside_frame_in(a);
    pump_until(^BOOL { return NO; }, 0.2);
    embed_ask_own = 0;
    CHECK(embed_frames[a] == 5);
    // (more words than a frame takes: as many frames as take them; words nobody takes, none)
    test_views_said = 150;
    mb_host_outside_frame_in(a);
    pump_until(^BOOL { return test_views_said == 0; }, 2.0);
    pump_until(^BOOL { return NO; }, 0.1);
    CHECK(test_views_said == 0 && embed_frames[a] == 8);
    // (squeezed to nothing by its host: built at the size it last had)
    win_slot_of(a).box.frame = NSZeroRect;
    mb_host_outside_frame_in(a);
    pump_until(^BOOL { return embed_frames[a] > 8; }, 2.0);
    CHECK(embed_frames[a] == 9 && embed_w[a] == 240 && embed_h[a] == 600);
    // (a page that says something every few milliseconds)
    int was = embed_frames[a];
    double t0 = mb_now_ms();
    pump_until(^BOOL {
      mb_host_outside_frame_in(a);
      return NO;
    }, 1.5);
    double took = mb_now_ms() - t0;
    int most = MB_AWAY_FRAMES_AT_ONCE + (int)(MB_AWAY_FRAMES_A_SECOND * took / 1000.0) + 1;
    int built = embed_frames[a] - was;
    if (built > most || built < 10) fprintf(stderr, "embed away: %d frames in %.0f ms (at most %d)\n", built, took, most);
    CHECK(built <= most && built >= 10);
    pump_until(^BOOL { return !win_slot_of(a).outsideOwed; }, 2.0);
    CHECK(!win_slot_of(a).outsideOwed);
    int rest = embed_frames[a];
    pump_until(^BOOL { return NO; }, 0.3);
    CHECK(embed_frames[a] == rest && embed_frames[b] == 3);
    CHECK(embed_presents == 0 && embed_seen == 0);
  }
  if (a > 0) mb_embed_detach(a);
  if (b > 0) mb_embed_detach(b);
  pump_until(^BOOL { return NO; }, 0.1);
  embed_mode = saved_embed;
  outside_cb = saved_outside;
  mb_cb.frame = saved_frame;
}

// 9c. The window's own buttons asked by the app (hostapi::window_act): minimized, zoomed, closed as its close button
// closes it, each once the frame or handler that asked it is done (never in the middle of drawing it); anything else,
// nothing.
static void test_window_act(MBWinSlot *s0) {
  NSWindow *saved_w0 = s0.win;
  int back = win_active;
  win_use(0);
  MockActWindow *m = [[MockActWindow alloc] initWithContentRect:NSMakeRect(0, 0, 200, 100)
                                                      styleMask:NSWindowStyleMaskTitled
                                                        backing:NSBackingStoreBuffered
                                                          defer:YES];
  s0.win = m;
  mb_host_window_act(1);
  mb_host_window_act(2);
  mb_host_window_act(3);
  mb_host_window_act(0);
  mb_host_window_act(4);
  CHECK(m.minis == 0 && m.zooms == 0 && m.closes == 0);
  wait_until(^BOOL { return m.closes > 0; }, MB_TEST_WAIT_MOST, "the close asked",
             ^NSString * {
               return [NSString stringWithFormat:@"minis %d zooms %d closes %d", m.minis, m.zooms, m.closes];
             });
  CHECK(m.minis == 1 && m.zooms == 1 && m.closes == 1);
  s0.win = saved_w0;
  win_use(back);
}

// 9d. The app run again (hostapi::relaunch, window op 14): nothing done where it cannot be (embedded, asked once
// already); its arguments without the link; the shell's words starting the program once the run before is gone, its
// arguments as they were.
static void test_relaunch(void) {
  BOOL saved_embed = embed_mode, saved_asked = relaunch_asked, saved_quitting = mac_quitting,
       saved_reopens = update_reopens;
  embed_mode = YES;
  CHECK(mb_host_windows(14, 0, NULL) == 0);
  embed_mode = saved_embed;
  relaunch_asked = YES;
  CHECK(mb_host_windows(14, 0, NULL) == 0);
  relaunch_asked = saved_asked;
  // (quitting already: nothing; an update's helper reopening it: true, once)
  mac_quitting = YES;
  CHECK(mb_host_windows(14, 0, NULL) == 0);
  mac_quitting = saved_quitting;
  update_reopens = YES;
  CHECK(mb_host_windows(14, 0, NULL) == 1);
  CHECK(mb_host_windows(14, 0, NULL) == 0);
  update_reopens = saved_reopens;
  relaunch_asked = saved_asked;
  // (its standard input closed: the shell still started, what is open of them alone handed on)
  {
    int in_was = dup(0);
    close(0);
    char *sh[] = {"/bin/sh", "-c", "exit 0", NULL};
    int rc = mac_relaunch_spawn(sh);
    dup2(in_was, 0);
    close(in_was);
    CHECK(rc == 0);
  }

  char *argv[] = {"/app", "--x", "myapp://a", "--y"};
  const char *out[5];
  CHECK(mb_relaunch_argv(argv, 4, 2, out) == 3);
  CHECK(!strcmp(out[1], "--x") && !strcmp(out[2], "--y") && out[3] == NULL);
  CHECK(mb_relaunch_argv(argv, 4, 0, out) == 4);
  // (a process that ends after 300 ms and is not reaped yet: what starts after it, with its arguments as they were)
  pid_t sleeper = 0;
  char *sl[] = {"/bin/sleep", "0.3", NULL};
  CHECK(posix_spawn(&sleeper, "/bin/sleep", NULL, NULL, sl, *_NSGetEnviron()) == 0);
  char script[512];
  CHECK(mb_relaunch_wait_script(script, sizeof script, (long)sleeper, 100, 0));
  NSTask *t = [NSTask new];
  t.executableURL = [NSURL fileURLWithPath:@"/bin/sh"];
  t.arguments = @[ @"-c", @(script), @"/bin/echo", @"a b", @"c" ];
  NSPipe *p = [NSPipe pipe];
  t.standardOutput = p;
  double t0 = mb_now_ms();
  CHECK([t launchAndReturnError:nil]);
  NSData *said = [p.fileHandleForReading readDataToEndOfFile];
  [t waitUntilExit];
  double ms = mb_now_ms() - t0;
  CHECK([[[NSString alloc] initWithData:said encoding:NSUTF8StringEncoding] isEqualToString:@"a b c\n"]);
  CHECK(ms >= 250.0 && ms < 3000.0);
  int st = 0;
  waitpid(sleeper, &st, 0);
  // (the bundle's: opened through LaunchServices, its arguments after --args)
  CHECK(mb_relaunch_wait_script(script, sizeof script, 1, 100, 1));
  CHECK(strstr(script, "exec /usr/bin/open \"$0\" --args \"$@\"") != NULL);
}

// 10b. What is selected (a11y.pion's `selection` / `selected` fields, @hostapi.selected_text): the focused element's
// AXSelectedText / range / character count, words picked away from the focus handed out as the focused element, the
// app's words selected before the widgets are told, and the system's Services handed them.
static void test_mac_a11y_selection(MBView *v0, MBWinSlot *s0) {
  BOOL saved_asked = a11y_asked;
  BOOL saved_embed = embed_mode;
  NSString *saved_sel = s0.selectedText;
  embed_mode = NO;
  a11y_asked = NO;
  win_use(0);
  [a11y_nodes removeAllObjects];
  [a11y_elements removeAllObjects];
  a11y_focus = 0;

  // 1. Nothing told yet: the focused element asked for tells the app something reads (a frame asked for) and hands
  // out the app's words selected; the Services take them as words, nothing given back.
  mb_host_selected_text(mb_string_from_ns(@"picked words"));
  CHECK([s0.selectedText isEqualToString:@"picked words"]);
  // (a link asked long ago by an earlier case that never ticked here: its 0.25 s watchdog would draw at once on the
  // next ask and take the frame asked for back; each ask below a fresh one)
  v0.linkAskedAt = 0;
  v0.wantFrame = NO;
  // (as another process reads it: the element asked for first, read after what handed it out let go of it)
  __weak id early_weak = nil;
  @autoreleasepool {
    id e = [v0 accessibilityFocusedUIElement];
    early_weak = e;
  }
  id early = early_weak;
  CHECK(a11y_asked == YES);
  CHECK(v0.wantFrame == YES);
  CHECK(early != nil && early != v0 && [early respondsToSelector:@selector(accessibilitySelectedText)]);
  CHECK([[early accessibilitySelectedText] isEqualToString:@"picked words"]);
  CHECK([early accessibilityNumberOfCharacters] == 12);
  CHECK([[early accessibilityValue] isEqualToString:@"picked words"]);
  CHECK(NSEqualRanges([early accessibilitySelectedTextRange], NSMakeRange(0, 12)));
  CHECK(NSEqualRanges([early accessibilityVisibleCharacterRange], NSMakeRange(0, 12)));
  CHECK([early accessibilityParent] == (id)v0.window);
  CHECK([v0 accessibilityFocusedUIElement] == early);
  early = nil;
  // (a window asked again before it was told anything: a frame asked for again)
  v0.linkAskedAt = 0;
  v0.wantFrame = NO;
  (void)[v0 accessibilityFocusedUIElement];
  CHECK(v0.wantFrame == YES);
  CHECK([v0 validRequestorForSendType:NSPasteboardTypeString returnType:nil] == v0);
  CHECK([v0 validRequestorForSendType:NSPasteboardTypeString returnType:NSPasteboardTypeString] != v0);
  NSPasteboard *pb = [NSPasteboard pasteboardWithUniqueName];
  CHECK([v0 writeSelectionToPasteboard:pb types:@[ NSPasteboardTypeString ]] == YES);
  CHECK([[pb stringForType:NSPasteboardTypeString] isEqualToString:@"picked words"]);
  [pb releaseGlobally];

  // 2. A focused field told with its words picked (UTF-16: the emoji two units): its element is the focused one.
  NSString *wire =
      @"T\x1f" "1\x1f" "5\n"
      @"N\x1f" "0\x1f" "Group\x1f" "\x1f" "0\x1f" "0\x1f" "400\x1f" "300\x1f" "\x1f" "\x1f" "\x1f" "\x1f" "\x1f" "\x1f" "\x1f" "0\x1f" "5\n"
      @"N\x1f" "5\x1f" "TextField\x1f" "\x1f" "10\x1f" "10\x1f" "200\x1f" "24\x1f" "Name\x1f" "a\U0001F600bc\x1f" "\x1f" "\x1f" "\x1f" "\x1f" "taf\x1f" "505\x1f" "\x1f" "\x1f" "\x1f" "\x1f" "\x1f" "\x1f" "\x1f" "1,2\x1f" "\U0001F600";
  mb_host_selected_text(mb_string_from_ns(@"\U0001F600"));
  mb_host_a11y_tree(mb_string_from_ns(wire));
  MBA11yElement *fieldEl = [v0 accessibilityFocusedUIElement];
  CHECK([fieldEl isKindOfClass:MBA11yElement.class] && fieldEl.nid == 5);
  CHECK([fieldEl.accessibilitySelectedText isEqualToString:@"\U0001F600"]);
  CHECK(NSEqualRanges(fieldEl.accessibilitySelectedTextRange, NSMakeRange(1, 2)));
  CHECK(fieldEl.accessibilityNumberOfCharacters == 5);
  // (how far it is scrolled is not told: which of its words show is not known)
  CHECK([fieldEl isAccessibilitySelectorAllowed:@selector(accessibilityVisibleCharacterRange)] == NO);
  CHECK([fieldEl isAccessibilitySelectorAllowed:@selector(accessibilitySelectedText)] == YES);
  CHECK([fieldEl isAccessibilitySelectorAllowed:@selector(accessibilitySelectedTextRange)] == YES);

  // 3. Words picked on the page while the field keeps the focus (told with the view itself, where not known, a line's
  // end escaped): the field no longer has them, the view's element is handed out as the focused one.
  NSString *moved =
      @"T\x1f" "0\x1f" "5\n"
      @"N\x1f" "0\x1f" "Group\x1f" "\x1f" "0\x1f" "0\x1f" "400\x1f" "300\x1f" "\x1f" "\x1f" "\x1f" "\x1f" "\x1f" "\x1f" "\x1f" "0\x1f" "5\x1f" "\x1f" "\x1f" "\x1f" "\x1f" "\x1f" "\x1f" "\x1f" "one\\ntwo\n"
      @"N\x1f" "5\x1f" "TextField\x1f" "\x1f" "10\x1f" "10\x1f" "200\x1f" "24\x1f" "Name\x1f" "a\U0001F600bc\x1f" "\x1f" "\x1f" "\x1f" "\x1f" "taf\x1f" "505\x1f" "";
  mb_host_a11y_tree(mb_string_from_ns(moved));
  CHECK(a11y_sel_node() == 0);
  CHECK(fieldEl.accessibilitySelectedText == nil);
  CHECK(fieldEl.accessibilitySelectedTextRange.location == NSNotFound);
  MBA11yElement *viewEl = [v0 accessibilityFocusedUIElement];
  CHECK([viewEl isKindOfClass:MBA11yElement.class] && viewEl.nid == 0);
  CHECK([viewEl.accessibilitySelectedText isEqualToString:@"one\ntwo"]);
  // (where not known: no range offered, the words alone)
  CHECK(viewEl.accessibilitySelectedTextRange.location == NSNotFound);
  CHECK([viewEl isAccessibilitySelectorAllowed:@selector(accessibilitySelectedTextRange)] == NO);
  CHECK([viewEl isAccessibilitySelectorAllowed:@selector(accessibilitySelectedText)] == YES);
  CHECK([fieldEl isAccessibilitySelectorAllowed:@selector(accessibilitySelectedTextRange)] == NO);

  // 3b. The same words with nothing focused: the view's element still handed out as the focused one.
  NSString *unfocused =
      @"T\x1f" "0\x1f" "0\n"
      @"N\x1f" "0\x1f" "Group\x1f" "\x1f" "0\x1f" "0\x1f" "400\x1f" "300\x1f" "\x1f" "\x1f" "\x1f" "\x1f" "\x1f" "\x1f" "\x1f" "0\x1f" "5\x1f" "\x1f" "\x1f" "\x1f" "\x1f" "\x1f" "\x1f" "\x1f" "one\\ntwo\n"
      @"N\x1f" "5\x1f" "TextField\x1f" "\x1f" "10\x1f" "10\x1f" "200\x1f" "24\x1f" "Name\x1f" "a\U0001F600bc\x1f" "\x1f" "\x1f" "\x1f" "\x1f" "taf\x1f" "505\x1f" "";
  mb_host_a11y_tree(mb_string_from_ns(unfocused));
  MBA11yElement *viewEl2 = [v0 accessibilityFocusedUIElement];
  CHECK([viewEl2 isKindOfClass:MBA11yElement.class] && viewEl2.nid == 0);
  CHECK([viewEl2.accessibilitySelectedText isEqualToString:@"one\ntwo"]);
  CHECK(fieldEl.accessibilitySelectedText == nil);

  // 4. Nothing selected: nothing of it said, the focus the focused element, nothing for the Services.
  NSString *none =
      @"T\x1f" "0\x1f" "5\n"
      @"N\x1f" "0\x1f" "Group\x1f" "\x1f" "0\x1f" "0\x1f" "400\x1f" "300\x1f" "\x1f" "\x1f" "\x1f" "\x1f" "\x1f" "\x1f" "\x1f" "0\x1f" "5\n"
      @"N\x1f" "5\x1f" "TextField\x1f" "\x1f" "10\x1f" "10\x1f" "200\x1f" "24\x1f" "Name\x1f" "a\U0001F600bc\x1f" "\x1f" "\x1f" "\x1f" "\x1f" "taf\x1f" "505\x1f" "";
  mb_host_a11y_tree(mb_string_from_ns(none));
  mb_host_selected_text(mb_string_from_ns(@""));
  MBA11yElement *focusEl = [v0 accessibilityFocusedUIElement];
  CHECK([focusEl isKindOfClass:MBA11yElement.class] && focusEl.nid == 5);
  CHECK(focusEl.accessibilitySelectedText == nil);
  CHECK([focusEl isAccessibilitySelectorAllowed:@selector(accessibilitySelectedText)] == NO);
  CHECK([v0 validRequestorForSendType:NSPasteboardTypeString returnType:nil] != v0);

  win_use(0);
  [a11y_nodes removeAllObjects];
  [a11y_elements removeAllObjects];
  a11y_focus = 0;
  s0.selectedText = saved_sel;
  a11y_asked = saved_asked;
  embed_mode = saved_embed;
}

// 10c. The first thing asked of the widgets is answered at once: the app tells them as it is asked, before a frame. What
// holds the view is the parent of the topmost, and what a change of layout is said on: AppKit passes the view over.
static NSString *a11y_now_wire(NSString *title, BOOL more) {
  NSString *w = [NSString stringWithFormat:
      @"T\x1f" "1\x1f" "0\n"
      @"N\x1f" "0\x1f" "Group\x1f" "\x1f" "0\x1f" "0\x1f" "400\x1f" "300\x1f" "\x1f" "\x1f" "\x1f" "\x1f" "\x1f" "\x1f" "\x1f" "0\x1f" "%@\n"
      @"N\x1f" "1\x1f" "Button\x1f" "\x1f" "10\x1f" "10\x1f" "100\x1f" "32\x1f" "%@\x1f" "\x1f" "\x1f" "\x1f" "\x1f" "\x1f" "a\x1f" "101\x1f" "",
      more ? @"1,2" : @"1", title];
  return more ? [w stringByAppendingString:
      @"\nN\x1f" "2\x1f" "Button\x1f" "\x1f" "10\x1f" "60\x1f" "100\x1f" "32\x1f" "Two\x1f" "\x1f" "\x1f" "\x1f" "\x1f" "\x1f" "a\x1f" "102\x1f" ""] : w;
}
static int a11y_now_asked, a11y_now_wid;
static void a11y_now_outside(int32_t kind, int32_t id, int32_t state) {
  (void)state;
  if (kind != MB_OUTSIDE_A11Y) return;
  a11y_now_asked++;
  a11y_now_wid = id;
  mb_host_a11y_tree(mb_string_from_ns(a11y_now_wire(@"One", NO)));
}
static void test_mac_a11y_first_query(MBView *v0) {
  BOOL saved_asked = a11y_asked;
  BOOL saved_embed = embed_mode;
  mb_outside_fn saved_outside = outside_cb;
  embed_mode = NO;
  a11y_asked = NO;
  win_use(0);
  [a11y_nodes removeAllObjects];
  [a11y_elements removeAllObjects];
  a11y_focus = 0;
  outside_cb = a11y_now_outside;
  a11y_now_asked = 0;
  a11y_now_wid = -1;
  [test_ax_said removeAllObjects];

  NSArray *kids = [v0 accessibilityChildren];
  CHECK(kids.count == 1);
  CHECK(a11y_now_asked == 1 && a11y_now_wid == 0);
  // (what asked has its answer: nothing said to have changed)
  CHECK(test_ax_said.count == 0);
  MBA11yElement *one = kids.firstObject;
  CHECK([one.accessibilityParent isEqual:v0.window]);
  CHECK([[v0 accessibilityFocusedUIElement] isEqual:v0.window]);
  CHECK([v0 accessibilityChildren].firstObject == one);
  CHECK(a11y_now_asked == 1);

  // The frame after tells all again: the element held stays the widget's, only what changed is said.
  mb_host_a11y_tree(mb_string_from_ns(a11y_now_wire(@"One", NO)));
  CHECK([v0 accessibilityChildren].firstObject == one);
  CHECK(test_ax_said.count == 0);
  mb_host_a11y_tree(mb_string_from_ns(a11y_now_wire(@"Renamed", NO)));
  CHECK([test_ax_said isEqualToArray:@[ [NSAccessibilityTitleChangedNotification stringByAppendingString:@" 1"] ]]);
  [test_ax_said removeAllObjects];
  mb_host_a11y_tree(mb_string_from_ns(a11y_now_wire(@"Renamed", YES)));
  CHECK([test_ax_said isEqualToArray:@[ [NSAccessibilityLayoutChangedNotification stringByAppendingString:@" window"] ]]);
  CHECK([v0 accessibilityChildren].count == 2 && [v0 accessibilityChildren].firstObject == one);
  // (one no longer told: no element)
  MBA11yElement *two = [v0 accessibilityChildren].lastObject;
  mb_host_a11y_tree(mb_string_from_ns(a11y_now_wire(@"Renamed", NO)));
  CHECK(two.isAccessibilityElement == NO && a11y_elements[@2] == nil);

  // Moved, and cut otherwise: a change of layout. Static text is its value; a cleared field has no words, never its label.
  NSString *(^row)(NSString *) = ^NSString *(NSString *r) {
    return [[@"T|0|1\nN|" stringByAppendingString:r] stringByReplacingOccurrencesOfString:@"|" withString:@"\x1f"];
  };
  NSArray *layout = @[ [NSAccessibilityLayoutChangedNotification stringByAppendingString:@" window"] ];
  NSArray *value = @[ [NSAccessibilityValueChangedNotification stringByAppendingString:@" 1"] ];
  mb_host_a11y_tree(mb_string_from_ns(row(@"1|Text||10|10|100|32|Loading|hidden||||||101|")));
  [test_ax_said removeAllObjects];
  mb_host_a11y_tree(mb_string_from_ns(row(@"1|Text||10|20|100|32|Loading|hidden||||||101|")));
  CHECK([test_ax_said isEqualToArray:layout]);
  [test_ax_said removeAllObjects];
  mb_host_a11y_tree(mb_string_from_ns(row(@"1|Text||10|20|100|32|Loading|hidden||||||101||||0,0,50,50")));
  CHECK([test_ax_said isEqualToArray:layout]);
  [test_ax_said removeAllObjects];
  mb_host_a11y_tree(mb_string_from_ns(row(@"1|Text||10|20|100|32|Ready|hidden||||||101||||0,0,50,50")));
  CHECK([test_ax_said isEqualToArray:value] && [one.accessibilityValue isEqualToString:@"Ready"]);
  [test_ax_said removeAllObjects];
  mb_host_a11y_tree(mb_string_from_ns(row(@"1|Text||10|20|100|32|Ready|other||||||101||||0,0,50,50")));
  CHECK(test_ax_said.count == 0);
  mb_host_a11y_tree(mb_string_from_ns(row(@"1|TextField||10|20|100|32|Edit|||||||101||||||||0,0|")));
  CHECK(one.accessibilityNumberOfCharacters == 0 && NSEqualRanges(one.accessibilitySelectedTextRange, NSMakeRange(0, 0)));
  mb_host_a11y_tree(mb_string_from_ns(row(@"1|TextField||10|20|100|32|Edit|a\\\\n\\nb||||||101||||||||5,0|")));
  CHECK([one.accessibilityValue isEqualToString:@"a\\n\nb"] && one.accessibilityNumberOfCharacters == 5);

  // The first asked by a point, or for the focus: answered at once too.
  [a11y_nodes removeAllObjects];
  [a11y_elements removeAllObjects];
  NSPoint at = [v0.window convertPointToScreen:[v0 convertPoint:NSMakePoint(20, 20) toView:nil]];
  id hit = [v0 accessibilityHitTest:at];
  CHECK([hit isKindOfClass:MBA11yElement.class] && ((MBA11yElement *)hit).nid == 1);

  outside_cb = saved_outside;
  win_use(0);
  [a11y_nodes removeAllObjects];
  [a11y_elements removeAllObjects];
  a11y_asked = saved_asked;
  embed_mode = saved_embed;
}

// 10d. An element held by what reads it is its widget's alone: let go, or its number another widget's, it never answers
// or is pressed again. One that comes to be of no use of its own, or is no longer, is a change of layout.
static NSString *a11y_lines(NSString *lines) {
  return [lines stringByReplacingOccurrencesOfString:@"|" withString:@"\x1f"];
}
static void a11y_tell(NSString *lines) {
  [test_ax_said removeAllObjects];
  mb_host_a11y_tree(mb_string_from_ns(a11y_lines(lines)));
}
static BOOL a11y_said(NSString *what) {
  NSString *said = [test_ax_said componentsJoinedByString:@", "] ?: @"";
  said = [said stringByReplacingOccurrencesOfString:NSAccessibilityLayoutChangedNotification withString:@"layout"];
  said = [said stringByReplacingOccurrencesOfString:NSAccessibilityFocusedUIElementChangedNotification withString:@"focus"];
  if (![said isEqualToString:what]) fprintf(stderr, "said: %s\n", said.UTF8String);
  return [said isEqualToString:what];
}
static BOOL a11y_inert(MBA11yElement *e) {
  return !e.isAccessibilityElement && e.accessibilityRole == nil && e.accessibilityParent == nil &&
         e.accessibilityChildren.count == 0 && e.accessibilityLabel == nil && !e.accessibilityPerformPress &&
         ![e isAccessibilitySelectorAllowed:@selector(accessibilityPerformPress)] && !e.isAccessibilityFocused &&
         NSIsEmptyRect(e.accessibilityFrame);
}
static void test_mac_a11y_held_elements(MBView *v0) {
  BOOL saved_asked = a11y_asked;
  BOOL saved_embed = embed_mode;
  embed_mode = NO;
  a11y_asked = YES;
  win_use(0);
  [a11y_nodes removeAllObjects];
  [a11y_elements removeAllObjects];
  a11y_focus = 0;

  NSString *root = @"N|0|Group||0|0|400|300||||||||0|%@\n";
  NSString *top1 = [NSString stringWithFormat:root, @"1"], *top12 = [NSString stringWithFormat:root, @"1,2"];
  NSString *one = @"N|1|Button||10|10|100|32|One||||||a|101|\n", *two = @"N|2|Button||10|60|100|32|Two||||||a|102|\n";
  NSString *(^told)(BOOL, NSArray *) = ^NSString *(BOOL full, NSArray *nodes) {
    return [[NSString stringWithFormat:@"T|%d|0\n", full] stringByAppendingString:[nodes componentsJoinedByString:@""]];
  };
  for (int full = 0; full < 2; full++) {
    a11y_tell(told(YES, @[ top12, one, two ]));
    MBA11yElement *kept = [v0 accessibilityChildren].firstObject, *old = [v0 accessibilityChildren].lastObject;
    CHECK(old.nid == 2 && old.accessibilityPerformPress);
    a11y_tell(told(full, full ? @[ top1, one ] : @[ top1 ]));
    CHECK(a11y_inert(old) && a11y_said(@"layout window"));
    // its number given again: another's, before and after that one is asked for
    a11y_tell(told(full, full ? @[ top12, one, two ] : @[ top12, two ]));
    CHECK(a11y_inert(old) && a11y_said(@"layout window"));
    MBA11yElement *now = [v0 accessibilityChildren].lastObject;
    CHECK(now != old && now.nid == 2 && now.accessibilityPerformPress && a11y_inert(old));
    CHECK([v0 accessibilityChildren].firstObject == kept);
    // told the same: the same elements, nothing said
    a11y_tell(told(full, @[ top12, one, two ]));
    CHECK([v0 accessibilityChildren].lastObject == now && [v0 accessibilityChildren].firstObject == kept && a11y_said(@""));
    // its number another widget's in one update
    NSString *other = @"N|2|Button||10|60|100|32|Two||||||a|202|\n";
    a11y_tell(told(full, full ? @[ top12, one, other ] : @[ other ]));
    CHECK(a11y_inert(now) && a11y_said(@"layout window"));
    MBA11yElement *third = [v0 accessibilityChildren].lastObject;
    CHECK(third != now && third.node.widget == 202 && third.accessibilityPerformPress);
    CHECK([v0 accessibilityChildren].firstObject == kept && kept.accessibilityPerformPress);
  }

  // 1 scrolls 2: shown, of no use of its own, shown again.
  NSString *shown = @"N|1|ScrollArea||0|0|200|200|List|||||||101|2\n", *passed = @"N|1|ScrollArea|v|0|0|200|200|List|||||||101|2\n";
  for (int full = 0; full < 2; full++) {
    a11y_tell(told(YES, @[ top1, shown, two ]));
    MBA11yElement *list = [v0 accessibilityChildren].firstObject;
    MBA11yElement *held = list.accessibilityChildren.firstObject;
    CHECK(list.nid == 1 && held.nid == 2 && held.accessibilityParent == list);
    a11y_tell(told(full, full ? @[ top1, passed, two ] : @[ passed ]));
    CHECK(a11y_said(@"layout window"));
    CHECK(a11y_inert(list) && a11y_element(1) == nil);
    CHECK([v0 accessibilityChildren].count == 1 && [v0 accessibilityChildren].firstObject == held);
    CHECK([held.accessibilityParent isEqual:v0.window]);
    // (nothing said of it while it is none)
    a11y_tell(told(full, full ? @[ top1, [passed stringByReplacingOccurrencesOfString:@"List" withString:@"Rows"], two ]
                              : @[ [passed stringByReplacingOccurrencesOfString:@"List" withString:@"Rows"] ]));
    CHECK(a11y_said(@""));
    a11y_tell(told(full, full ? @[ top1, shown, two ] : @[ shown ]));
    CHECK(a11y_said(@"layout window"));
    MBA11yElement *again = [v0 accessibilityChildren].firstObject;
    CHECK(again.nid == 1 && again != list && a11y_inert(list) && held.accessibilityParent == again);
    CHECK(again.accessibilityChildren.firstObject == held);
  }
  // What is selected told with it while it is none: said of nothing.
  a11y_tell(told(YES, @[ top1, passed, two ]));
  a11y_tell(told(NO, @[ @"N|1|ScrollArea|v|0|0|200|200|List|||||||101|2|||||||0,2|Li\n" ]));
  CHECK(a11y_said(@""));
  a11y_tell(told(NO, @[ passed ]));
  CHECK(a11y_said(@""));
  // The focus on it all the while: said again once it is an element again.
  a11y_tell([@"T|1|1\n" stringByAppendingString:[@[ top1, passed, two ] componentsJoinedByString:@""]]);
  CHECK([[v0 accessibilityFocusedUIElement] isEqual:v0.window]);
  a11y_tell([@"T|0|1\n" stringByAppendingString:shown]);
  CHECK(a11y_said(@"layout window, focus 1") && ((MBA11yElement *)[v0 accessibilityFocusedUIElement]).nid == 1);

  win_use(0);
  [a11y_nodes removeAllObjects];
  [a11y_elements removeAllObjects];
  a11y_focus = 0;
  a11y_asked = saved_asked;
  embed_mode = saved_embed;
}

static void test_mac_a11y_clip_and_hit_test(MBView *v0, MBWinSlot *s0) {
  (void)s0;
  BOOL saved_asked = a11y_asked;
  BOOL saved_embed = embed_mode;
  embed_mode = NO;
  a11y_asked = NO;
  win_use(0);
  [a11y_nodes removeAllObjects];
  [a11y_elements removeAllObjects];
  a11y_focus = 0;

  // Helper: convert a view-local point (flipped: top-left origin) to screen coordinates for accessibilityHitTest:.
  NSPoint (^toScreen)(double, double) = ^NSPoint(double vx, double vy) {
    NSPoint winPt = [v0 convertPoint:NSMakePoint(vx, vy) toView:nil];
    return [v0.window convertPointToScreen:winPt];
  };
  NSRect (^frameInView)(MBA11yElement *) = ^NSRect(MBA11yElement *el) {
    NSRect scr = el.accessibilityFrame;
    if (NSIsEmptyRect(scr)) return NSZeroRect;
    return [v0 convertRect:[v0.window convertRectFromScreen:scr] fromView:nil];
  };

  // 1. First accessibilityHitTest: before any tree is published activates a11y and requests a frame.
  v0.linkAskedAt = 0;
  v0.wantFrame = NO;
  id emptyHit = [v0 accessibilityHitTest:toScreen(50, 50)];
  CHECK(emptyHit == (id)v0.window);
  CHECK(a11y_asked == YES);
  CHECK(v0.wantFrame == YES);

  // 2. Clipped virtual scroll container (f[19] clip = 0,100,200,100) + reverse paint-order overlay:
  //    - Node 1: Group (0,0,400,300) background container holding Node 2 (virtual scroller) and Node 6 (front overlay).
  //    - Node 2: virtual ScrollArea (flags="v", rel=(0,0,200,400), clip=(0,100,200,100)):
  //        - Node 3: Button "OffscreenImg" at (20,20,80,60) -> completely above clip y=[100,200).
  //        - Node 4: Button "PartialBtn" at (20,80,80,60) -> visible only in y=[100,140).
  //        - Node 5: Button "BackSmall" at (120,120,30,30) -> inside clip, but covered by larger front sibling Node 6.
  //    - Node 6: Group "FrontCard" at (110,110,160,80) -> painted after Node 2, covers Node 5 despite larger area.
  NSString *wire =
      @"T\x1f" "1\x1f" "0\n"
      @"N\x1f" "0\x1f" "Group\x1f" "\x1f" "0\x1f" "0\x1f" "400\x1f" "300\x1f" "\x1f" "\x1f" "\x1f" "\x1f" "\x1f" "\x1f" "\x1f" "0\x1f" "1\n"
      @"N\x1f" "1\x1f" "Group\x1f" "\x1f" "0\x1f" "0\x1f" "400\x1f" "300\x1f" "Canvas\x1f" "\x1f" "\x1f" "\x1f" "\x1f" "\x1f" "\x1f" "0\x1f" "2,6\n"
      @"N\x1f" "2\x1f" "ScrollArea\x1f" "v\x1f" "0\x1f" "0\x1f" "200\x1f" "400\x1f" "\x1f" "\x1f" "\x1f" "\x1f" "\x1f" "\x1f" "\x1f" "0\x1f" "3,4,5\x1f" "\x1f" "\x1f" "0,100,200,100\n"
      @"N\x1f" "3\x1f" "Button\x1f" "\x1f" "20\x1f" "20\x1f" "80\x1f" "60\x1f" "OffscreenImg\x1f" "\x1f" "\x1f" "\x1f" "\x1f" "\x1f" "a\x1f" "303\x1f" "\n"
      @"N\x1f" "4\x1f" "Button\x1f" "\x1f" "20\x1f" "80\x1f" "80\x1f" "60\x1f" "PartialBtn\x1f" "\x1f" "\x1f" "\x1f" "\x1f" "\x1f" "a\x1f" "304\x1f" "\n"
      @"N\x1f" "5\x1f" "Button\x1f" "\x1f" "120\x1f" "120\x1f" "30\x1f" "30\x1f" "BackSmall\x1f" "\x1f" "\x1f" "\x1f" "\x1f" "\x1f" "a\x1f" "305\x1f" "\n"
      @"N\x1f" "6\x1f" "Group\x1f" "\x1f" "110\x1f" "110\x1f" "160\x1f" "80\x1f" "FrontCard\x1f" "\x1f" "\x1f" "\x1f" "\x1f" "\x1f" "\x1f" "306\x1f" "";
  mb_host_a11y_tree(mb_string_from_ns(wire));

  // Clipped-out Node 3 must NOT be hit at (50, 50); hits background Node 1 instead, and its frame is empty.
  MBA11yElement *hitOff = [v0 accessibilityHitTest:toScreen(50, 50)];
  CHECK([hitOff isKindOfClass:MBA11yElement.class] && hitOff.nid == 1);
  CHECK(NSIsEmptyRect(a11y_element(3).accessibilityFrame));

  // Partially clipped Node 4: clipped top (50, 90) hits Node 1; visible bottom (50, 120) hits Node 4.
  MBA11yElement *hitClipTop = [v0 accessibilityHitTest:toScreen(50, 90)];
  CHECK([hitClipTop isKindOfClass:MBA11yElement.class] && hitClipTop.nid == 1);
  MBA11yElement *hitVis = [v0 accessibilityHitTest:toScreen(50, 120)];
  CHECK([hitVis isKindOfClass:MBA11yElement.class] && hitVis.nid == 4);
  NSRect f4 = frameInView(a11y_element(4));
  CHECK(fabs(f4.origin.x - 20.0) < 0.5 && fabs(f4.origin.y - 100.0) < 0.5 &&
        fabs(f4.size.width - 80.0) < 0.5 && fabs(f4.size.height - 40.0) < 0.5);

  // Reverse paint-order: larger front sibling Node 6 wins over smaller occluded Node 5 at (130, 130).
  MBA11yElement *hitFront = [v0 accessibilityHitTest:toScreen(130, 130)];
  CHECK([hitFront isKindOfClass:MBA11yElement.class] && hitFront.nid == 6);

  // 3. Non-virtual ScrollArea without explicit f[19] clips its children to its own rect (0,50,150,100).
  NSString *scrollWire =
      @"T\x1f" "1\x1f" "0\n"
      @"N\x1f" "0\x1f" "Group\x1f" "\x1f" "0\x1f" "0\x1f" "400\x1f" "300\x1f" "\x1f" "\x1f" "\x1f" "\x1f" "\x1f" "\x1f" "\x1f" "0\x1f" "10\n"
      @"N\x1f" "10\x1f" "ScrollArea\x1f" "\x1f" "0\x1f" "50\x1f" "150\x1f" "100\x1f" "List\x1f" "\x1f" "\x1f" "\x1f" "\x1f" "\x1f" "\x1f" "0\x1f" "11\n"
      @"N\x1f" "11\x1f" "Button\x1f" "\x1f" "10\x1f" "120\x1f" "80\x1f" "30\x1f" "BelowFold\x1f" "\x1f" "\x1f" "\x1f" "\x1f" "\x1f" "a\x1f" "311\x1f" "";
  mb_host_a11y_tree(mb_string_from_ns(scrollWire));
  id hitBelow = [v0 accessibilityHitTest:toScreen(30, 180)];
  CHECK(hitBelow == (id)v0.window);
  CHECK(NSIsEmptyRect(a11y_element(11).accessibilityFrame));

  // 4. Orphaned node (unreachable from root 0) is neither hit nor given a non-empty frame.
  MBA11yNode *orphan = [MBA11yNode new];
  orphan.nid = 99;
  orphan.parent = 999;
  orphan.role = @"Button";
  orphan.flags = @"";
  orphan.rel = NSMakeRect(10, 10, 40, 40);
  orphan.label = @"Orphan";
  orphan.kids = [NSMutableArray array];
  a11y_nodes[@99] = orphan;
  id hitOrphan = [v0 accessibilityHitTest:toScreen(20, 20)];
  CHECK(hitOrphan == (id)v0.window);
  CHECK(NSIsEmptyRect(a11y_element(99).accessibilityFrame));

  win_use(0);
  [a11y_nodes removeAllObjects];
  [a11y_elements removeAllObjects];
  a11y_focus = 0;
  a11y_asked = saved_asked;
  embed_mode = saved_embed;
}

// 10. Non-embedded tray MBPanel AX tree stays isolated per wid, requests a frame when queried empty even after
// primary window already set a11y_asked, routes actions with panel wid, and invalidates stale elements on close.
static void test_panel_a11y_isolation(MBView *v0, MBWinSlot *s0) {
  (void)s0;
  BOOL saved_asked = a11y_asked;
  BOOL saved_embed = embed_mode;
  embed_mode = NO;
  a11y_asked = NO;
  win_use(0);
  NSString *mainWire =
      @"T\x1f" "1\x1f" "0\n"
      @"N\x1f" "0\x1f" "Group\x1f" "\x1f" "0\x1f" "0\x1f" "400\x1f" "300\x1f" "\x1f" "\x1f" "\x1f" "\x1f" "\x1f" "\x1f" "\x1f" "0\x1f" "1\n"
      @"N\x1f" "1\x1f" "Button\x1f" "\x1f" "10\x1f" "10\x1f" "100\x1f" "32\x1f" "MainWinBtn\x1f" "\x1f" "\x1f" "\x1f" "\x1f" "\x1f" "a\x1f" "101\x1f" "";
  mb_host_a11y_tree(mb_string_from_ns(mainWire));
  NSArray *mainKids = [v0 accessibilityChildren];
  CHECK(a11y_asked == YES);
  CHECK(mainKids.count == 1);
  CHECK([((NSAccessibilityElement *)mainKids.firstObject).accessibilityLabel isEqualToString:@"MainWinBtn"]);

  // Open a visible tray MBPanel while a11y_asked is already YES and embed_mode is NO.
  int pwid = mb_host_windows(1, 0, mb_string_from_ns(@"{\"panel\":true,\"visible\":true,\"w\":360,\"h\":470}"));
  CHECK(pwid > 0);
  MBWinSlot *ps = win_slots[@(pwid)];
  CHECK(ps != nil && ps.view != nil && ps.panel == YES);
  ps.view.linkAskedAt = 0;
  ps.view.wantFrame = NO;
  // Querying panel AX before its first AX frame must NOT return wid=0's children and MUST request a panel frame.
  NSArray *emptyPanelKids = [ps.view accessibilityChildren];
  CHECK(emptyPanelKids.count == 0);
  CHECK(ps.view.wantFrame == YES);

  // Hidden panel queried empty must NOT spuriously request frames while hiddenByApp.
  ps.hiddenByApp = YES;
  ps.view.wantFrame = NO;
  CHECK([ps.view accessibilityChildren].count == 0);
  CHECK(ps.view.wantFrame == NO);
  ps.hiddenByApp = NO;

  // Populate panel's own AX tree under win_use(pwid), then restore wid=0.
  win_use(pwid);
  NSString *panelWire =
      @"T\x1f" "1\x1f" "0\n"
      @"N\x1f" "0\x1f" "Group\x1f" "\x1f" "0\x1f" "0\x1f" "360\x1f" "470\x1f" "\x1f" "\x1f" "\x1f" "\x1f" "\x1f" "\x1f" "\x1f" "0\x1f" "1\n"
      @"N\x1f" "1\x1f" "Button\x1f" "\x1f" "12\x1f" "12\x1f" "120\x1f" "36\x1f" "TrayPanelBtn\x1f" "\x1f" "\x1f" "\x1f" "\x1f" "\x1f" "a\x1f" "202\x1f" "";
  mb_host_a11y_tree(mb_string_from_ns(panelWire));
  win_use(0);

  NSArray *mainKidsAfter = [v0 accessibilityChildren];
  NSArray *panelKidsAfter = [ps.view accessibilityChildren];
  CHECK(mainKidsAfter.count == 1);
  CHECK([((NSAccessibilityElement *)mainKidsAfter.firstObject).accessibilityLabel isEqualToString:@"MainWinBtn"]);
  CHECK(panelKidsAfter.count == 1);
  MBA11yElement *panelBtn = panelKidsAfter.firstObject;
  CHECK([panelBtn.accessibilityLabel isEqualToString:@"TrayPanelBtn"]);
  CHECK(panelBtn.wid == pwid);

  // Triggering an AX press on the panel button must emit an "a11y" post carrying wid=pwid and id=202.
  (void)drain_posts_on(@"a11y");
  CHECK([panelBtn accessibilityPerformPress] == YES);
  NSArray<NSDictionary *> *a11yPosts = drain_posts_on(@"a11y");
  CHECK(a11yPosts.count == 1);
  NSDictionary *ap = a11yPosts.firstObject;
  CHECK([ap[@"id"] intValue] == 202);
  CHECK([ap[@"wid"] intValue] == pwid);
  CHECK([ap[@"action"] isEqualToString:@"activate"]);

  // Closing the panel invalidates stale panel AX elements and keeps main window AX intact.
  mb_host_windows(3, pwid, mb_string_from_ns(@""));
  CHECK(wait_until(^BOOL { return win_slots[@(pwid)] == nil; }, MB_TEST_WAIT_MOST, "the panel's slot gone as it closes",
                   ^NSString * { return slots_left(@[ @(pwid) ]); }));
  CHECK(panelBtn.isAccessibilityElement == NO);
  CHECK(panelBtn.accessibilityLabel == nil);
  NSArray *mainKidsStill = [v0 accessibilityChildren];
  CHECK(mainKidsStill.count == 1);
  CHECK([((NSAccessibilityElement *)mainKidsStill.firstObject).accessibilityLabel isEqualToString:@"MainWinBtn"]);

  // Restore clean AX state.
  win_use(0);
  [a11y_nodes removeAllObjects];
  [a11y_elements removeAllObjects];
  a11y_asked = saved_asked;
  embed_mode = saved_embed;
}

// Whether AppKit lets a window whose sharing is none be read only again (macOS 27.3 keeps it none): tried once on a
// window of its own, closed after.
static BOOL mac_sharing_type_can_restore(void) {
  static BOOL can = YES;
  static dispatch_once_t once;
  dispatch_once(&once, ^{
    NSWindow *w = [[NSWindow alloc] initWithContentRect:NSMakeRect(0, 0, 40, 30)
                                              styleMask:NSWindowStyleMaskBorderless
                                                backing:NSBackingStoreBuffered
                                                  defer:NO];
    w.releasedWhenClosed = NO;
    w.sharingType = NSWindowSharingNone;
    w.sharingType = NSWindowSharingReadOnly;
    can = w.sharingType == NSWindowSharingReadOnly;
    [w close];
    printf("mac_tray_panel: window sharing none restorable: %s\n", can ? "yes" : "no");
  });
  return can;
}

static void test_desktop_overlay_primitives(MBView *v0, MBWinSlot *s0) {
  (void)v0;
  (void)s0;
  int saved_fake_active = fake_app_active;
  fake_app_active = 1;

  // 1. screen_work_area & screen_full_bounds: valid for wid=0, rejects negative, NULL, and unknown secondary wid.
  double wa0[4] = {-1.0, -1.0, -1.0, -1.0};
  double fb0[4] = {-1.0, -1.0, -1.0, -1.0};
  CHECK(mb_host_screen_work_area(0, wa0) == 1);
  CHECK(mb_host_screen_full_bounds(0, fb0) == 1);
  CHECK(isfinite(wa0[0]) && isfinite(wa0[1]) && wa0[2] > 0.0 && wa0[3] > 0.0);
  CHECK(isfinite(fb0[0]) && isfinite(fb0[1]) && fb0[2] >= wa0[2] - 0.5 && fb0[3] >= wa0[3] - 0.5);
  NSScreen *scr0 = (s0 && s0.win && s0.win.screen) ? s0.win.screen : (NSScreen.mainScreen ?: NSScreen.screens.firstObject);
  if (scr0) {
    NSRect exp = cocoa_to_top_left(scr0.visibleFrame);
    CHECK(fabs(wa0[0] - exp.origin.x) < 0.5 && fabs(wa0[1] - exp.origin.y) < 0.5);
    CHECK(fabs(wa0[2] - exp.size.width) < 0.5 && fabs(wa0[3] - exp.size.height) < 0.5);
    NSRect exp_full = cocoa_to_top_left(scr0.frame);
    CHECK(fabs(fb0[0] - exp_full.origin.x) < 0.5 && fabs(fb0[1] - exp_full.origin.y) < 0.5);
    CHECK(fabs(fb0[2] - exp_full.size.width) < 0.5 && fabs(fb0[3] - exp_full.size.height) < 0.5);
  }
  double waBad[4] = {1.0, 2.0, 3.0, 4.0};
  CHECK(mb_host_screen_work_area(-1, waBad) == 0);
  CHECK(mb_host_screen_work_area(99, waBad) == 0);
  CHECK(mb_host_screen_work_area(0, NULL) == 0);
  CHECK(mb_host_screen_full_bounds(-1, waBad) == 0);
  CHECK(mb_host_screen_full_bounds(99, waBad) == 0);
  CHECK(mb_host_screen_full_bounds(0, NULL) == 0);

  // 2. Activatable borderless transparent overlay window with MainMenu level, stepDownOnResign, ignoresMouseEvents, and excludeFromCapture.
  NSString *spec = [NSString stringWithFormat:
      @"{\"borderless\":true,\"clear\":true,\"level\":\"main_menu\",\"stepDownOnResign\":true,"
      @"\"ignoresMouseEvents\":true,\"excludeFromCapture\":true,\"visible\":true,\"x\":%.1f,\"y\":%.1f,\"w\":%.1f,\"h\":%.1f}",
      wa0[0], wa0[1], wa0[2], wa0[3]];
  int owid = mb_host_windows(1, 0, mb_string_from_ns(spec));
  CHECK(owid > 0);
  MBWinSlot *os = win_slots[@(owid)];
  CHECK(os != nil && os.win != nil);
  CHECK([os.win isKindOfClass:MBWindow.class]);
  CHECK(![os.win isKindOfClass:NSPanel.class]);
  CHECK(os.panel == NO && os.borderless == YES && os.clearWindow == YES && os.stepDownOnResign == YES);
  CHECK(os.desiredLevel == 2);
  CHECK(os.win.styleMask == NSWindowStyleMaskBorderless);
  CHECK(os.win.canBecomeKeyWindow == YES);
  CHECK(os.win.canBecomeMainWindow == YES);
  CHECK(os.win.isOpaque == NO && os.win.hasShadow == NO);
  CHECK(os.win.level == NSMainMenuWindowLevel);
  CHECK(os.win.ignoresMouseEvents == YES);
  CHECK(os.win.sharingType == NSWindowSharingNone);
  CHECK(os.excludeFromCapture == YES);

  // Display capture fail-closed guards (invalid args and scripted run never touch ScreenCaptureKit).
  CHECK(mb_host_display_capture(-1, 4000001, 0) == 0);
  CHECK(mb_host_display_capture(0, 0, 0) == 0);
  CHECK(mb_host_display_capture(0, 4000001, -1) == 0);
  CHECK(mb_host_display_capture(99, 4000001, 0) == 0);
  {
    const char *prev_sc_raw = getenv("INVAR_SCRIPT");
    char *prev_sc = prev_sc_raw ? strdup(prev_sc_raw) : NULL;
    setenv("INVAR_SCRIPT", "1", 1);
    CHECK(mb_host_display_capture(0, 4000001, 1280) == 0);
    if (prev_sc) {
      setenv("INVAR_SCRIPT", prev_sc, 1);
      free(prev_sc);
    } else {
      unsetenv("INVAR_SCRIPT");
    }
  }
  // Reveal `owid` first so runtime `ignoresMouseEvents` toggle applies live to the shown window.
  held_shown(os.view);
  CHECK(os.view.held == NO && os.win.ignoresMouseEvents == YES);
  // Runtime toggle of ignoresMouseEvents (plus embedded guard & invalid wid no-op).
  mb_host_window_set_ignores_mouse(owid, 0);
  CHECK(os.win.ignoresMouseEvents == NO);
  mb_host_window_set_ignores_mouse(owid, 1);
  CHECK(os.win.ignoresMouseEvents == YES);
  mb_host_window_set_ignores_mouse(-1, 0);
  mb_host_window_set_ignores_mouse(99, 0);
  os.embedded = YES;
  mb_host_window_set_ignores_mouse(owid, 0);
  CHECK(os.win.ignoresMouseEvents == YES);
  os.embedded = NO;
  mb_host_window_set_ignores_mouse(owid, 0);
  CHECK(os.win.ignoresMouseEvents == NO);
  // Runtime toggle of excludeFromCapture (window_set_exclude_from_capture): NSWindowSharingNone <-> ReadOnly, with
  // display_capture's excludeFromCapture following; embedded views and unknown or negative wids refused (0). Where
  // AppKit keeps a window whose sharing was none at none (macOS 27.3), the release is refused (0) and
  // excludeFromCapture stays as AppKit kept it.
  if (mac_sharing_type_can_restore()) {
    CHECK(mb_host_window_set_exclude_from_capture(owid, 0) == 1);
    CHECK(os.win.sharingType == NSWindowSharingReadOnly && os.excludeFromCapture == NO);
    CHECK(mb_host_window_set_exclude_from_capture(owid, 1) == 1);
    CHECK(os.win.sharingType == NSWindowSharingNone && os.excludeFromCapture == YES);
    CHECK(mb_host_window_set_exclude_from_capture(-1, 1) == 0);
    CHECK(mb_host_window_set_exclude_from_capture(99, 1) == 0);
    os.embedded = YES;
    CHECK(mb_host_window_set_exclude_from_capture(owid, 0) == 0);
    CHECK(os.win.sharingType == NSWindowSharingNone && os.excludeFromCapture == YES);
    os.embedded = NO;
    CHECK(mb_host_window_set_exclude_from_capture(owid, 0) == 1);
    CHECK(os.win.sharingType == NSWindowSharingReadOnly && os.excludeFromCapture == NO);
    if (s0 && s0.win) {
      NSWindowSharingType was0 = s0.win.sharingType;
      BOOL wasEx0 = s0.excludeFromCapture;
      CHECK(mb_host_window_set_exclude_from_capture(0, 1) == 1);
      CHECK(s0.win.sharingType == NSWindowSharingNone && s0.excludeFromCapture == YES);
      CHECK(mb_host_window_set_exclude_from_capture(0, 0) == 1);
      CHECK(s0.win.sharingType == NSWindowSharingReadOnly && s0.excludeFromCapture == NO);
      s0.win.sharingType = was0;
      s0.excludeFromCapture = wasEx0;
    }
  } else {
    CHECK(mb_host_window_set_exclude_from_capture(owid, 0) == 0);
    CHECK(os.win.sharingType == NSWindowSharingNone && os.excludeFromCapture == YES);
    CHECK(mb_host_window_set_exclude_from_capture(owid, 1) == 1);
    CHECK(os.win.sharingType == NSWindowSharingNone && os.excludeFromCapture == YES);
    CHECK(mb_host_window_set_exclude_from_capture(-1, 1) == 0);
    CHECK(mb_host_window_set_exclude_from_capture(99, 1) == 0);
    os.embedded = YES;
    CHECK(mb_host_window_set_exclude_from_capture(owid, 0) == 0);
    CHECK(os.win.sharingType == NSWindowSharingNone && os.excludeFromCapture == YES);
    os.embedded = NO;
    // (a window of its own, the first window left read only for what follows)
    int tw = mb_host_windows(1, 0, mb_string_from_ns(@"{\"visible\":false,\"w\":120,\"h\":80}"));
    MBWinSlot *ts = win_slots[@(tw)];
    CHECK(tw > 0 && ts != nil && ts.win != nil);
    if (ts && ts.win) {
      CHECK(ts.win.sharingType == NSWindowSharingReadOnly && ts.excludeFromCapture == NO);
      CHECK(mb_host_window_set_exclude_from_capture(tw, 0) == 1);
      CHECK(ts.win.sharingType == NSWindowSharingReadOnly && ts.excludeFromCapture == NO);
      CHECK(mb_host_window_set_exclude_from_capture(tw, 1) == 1);
      CHECK(ts.win.sharingType == NSWindowSharingNone && ts.excludeFromCapture == YES);
      CHECK(mb_host_window_set_exclude_from_capture(tw, 0) == 0);
      CHECK(ts.win.sharingType == NSWindowSharingNone && ts.excludeFromCapture == YES);
    }
    if (tw > 0) {
      mb_host_windows(3, tw, mb_string_from_ns(@""));
      CHECK(wait_until(^BOOL { return win_slots[@(tw)] == nil; }, MB_TEST_WAIT_MOST, "the sharing test window closed",
                       ^NSString * { return slots_left(@[ @(tw) ]); }));
    }
  }
  // constrainFrameRect:toScreen: must preserve exact coordinates for borderless overlay windows.
  NSRect exactReq = NSMakeRect(wa0[0], 0.0, wa0[2] + 40.0, wa0[3] + 60.0);
  NSRect constrained = [os.win constrainFrameRect:exactReq toScreen:scr0];
  CHECK(NSEqualRects(constrained, exactReq));

  double waO[4] = {0};
  double fbO[4] = {0};
  CHECK(mb_host_screen_work_area(owid, waO) == 1);
  CHECK(waO[2] > 0.0 && waO[3] > 0.0);
  CHECK(mb_host_screen_full_bounds(owid, fbO) == 1);
  CHECK(fbO[2] >= waO[2] - 0.5 && fbO[3] >= waO[3] - 0.5);

  // 3. Dynamic window_set_level transitions + invalid level rejection.
  mb_host_window_set_level(owid, 1);
  CHECK(os.win.level == NSFloatingWindowLevel && os.desiredLevel == 1);
  mb_host_window_set_level(owid, 3);
  CHECK(os.win.level == NSStatusWindowLevel && os.desiredLevel == 3);
  mb_host_window_set_level(owid, 0);
  CHECK(os.win.level == NSNormalWindowLevel && os.desiredLevel == 0);
  mb_host_window_set_level(owid, 2);
  CHECK(os.win.level == NSMainMenuWindowLevel && os.desiredLevel == 2);
  mb_host_window_set_level(owid, -1);
  mb_host_window_set_level(owid, 4);
  CHECK(os.win.level == NSMainMenuWindowLevel && os.desiredLevel == 2);

  // 4. Open a regular panel (stepDownOnResign == NO) to prove step-down is strictly opt-in.
  int pwid = mb_host_windows(1, 0, mb_string_from_ns(@"{\"panel\":true,\"visible\":true,\"w\":320,\"h\":240}"));
  CHECK(pwid > 0);
  MBWinSlot *ps = win_slots[@(pwid)];
  CHECK(ps != nil && ps.panel == YES && ps.stepDownOnResign == NO);
  CHECK(ps.win.level == NSStatusWindowLevel);

  // 5. Resign-active notification steps down overlay to Normal while leaving regular panel at Status;
  //    updating level while inactive records desiredLevel without elevating above Normal.
  fake_app_active = 0;
  [[NSNotificationCenter defaultCenter] postNotificationName:NSApplicationDidResignActiveNotification object:NSApp];
  CHECK(os.win.level == NSNormalWindowLevel);
  CHECK(ps.win.level == NSStatusWindowLevel);
  mb_host_window_set_level(owid, 3);
  CHECK(os.desiredLevel == 3);
  CHECK(os.win.level == NSNormalWindowLevel);

  // 6. Become-active notification restores overlay to its latest desiredLevel (Status).
  fake_app_active = 1;
  [[NSNotificationCenter defaultCenter] postNotificationName:NSApplicationDidBecomeActiveNotification object:NSApp];
  CHECK(os.win.level == NSStatusWindowLevel);
  CHECK(ps.win.level == NSStatusWindowLevel);

  // 7. Close both windows and confirm closed wid returns 0 from screen_work_area and screen_full_bounds.
  mb_host_windows(3, owid, mb_string_from_ns(@""));
  mb_host_windows(3, pwid, mb_string_from_ns(@""));
  CHECK(wait_until(^BOOL { return win_slots[@(owid)] == nil && win_slots[@(pwid)] == nil; }, MB_TEST_WAIT_MOST,
                   "both windows' slots gone as they close",
                   ^NSString * { return slots_left(@[ @(owid), @(pwid) ]); }));
  CHECK(mb_host_screen_work_area(owid, waBad) == 0);
  CHECK(mb_host_screen_full_bounds(owid, waBad) == 0);

  // 8. Regression: macOS first-frame reveal (`held_shown`) MUST preserve `ignoresMouseEvents: true`
  //    (both visible reveal and hiddenByApp reveal), and runtime toggle before reveal must stick!
  {
    int igWid = mb_host_windows(1, 0, mb_string_from_ns(
        @"{\"borderless\":true,\"clear\":true,\"level\":\"main_menu\",\"ignoresMouseEvents\":true,\"visible\":true,\"w\":320,\"h\":200}"));
    CHECK(igWid > 0);
    MBWinSlot *igSlot = win_slots[@(igWid)];
    CHECK(igSlot != nil && igSlot.ignoresMouseEvents == YES && igSlot.view.held == YES);
    held_shown(igSlot.view);
    CHECK(igSlot.view.held == NO);
    CHECK(igSlot.win.ignoresMouseEvents == YES);  // MUST NOT reset to NO!

    // hiddenByApp reveal also preserves ignoresMouseEvents=YES.
    int igHidWid = mb_host_windows(1, 0, mb_string_from_ns(
        @"{\"borderless\":true,\"clear\":true,\"ignoresMouseEvents\":true,\"visible\":false,\"w\":240,\"h\":160}"));
    CHECK(igHidWid > 0);
    MBWinSlot *igHidSlot = win_slots[@(igHidWid)];
    CHECK(igHidSlot != nil && igHidSlot.hiddenByApp == YES && igHidSlot.ignoresMouseEvents == YES && igHidSlot.view.held == YES);
    held_shown(igHidSlot.view);
    CHECK(igHidSlot.view.held == NO && igHidSlot.win.ignoresMouseEvents == YES);

    // Runtime toggle from YES -> NO while held keeps invisible alpha=0 window click-through until held_shown reveals it.
    int igTogWid = mb_host_windows(1, 0, mb_string_from_ns(
        @"{\"borderless\":true,\"clear\":true,\"ignoresMouseEvents\":true,\"visible\":true,\"w\":240,\"h\":160}"));
    CHECK(igTogWid > 0);
    MBWinSlot *igTogSlot = win_slots[@(igTogWid)];
    CHECK(igTogSlot != nil && igTogSlot.view.held == YES);
    mb_host_window_set_ignores_mouse(igTogWid, 0);
    CHECK(igTogSlot.ignoresMouseEvents == NO && igTogSlot.win.ignoresMouseEvents == YES);
    held_shown(igTogSlot.view);
    CHECK(igTogSlot.view.held == NO && igTogSlot.win.ignoresMouseEvents == NO);

    // Primary window (wid=0): window_hold() + window_set_ignores_mouse(0, 1) + mb_host_window_show() held branch
    // (mac_app.m:2332) MUST preserve slot0.ignoresMouseEvents instead of hardcoding NO.
    BOOL saved_held = window_held, saved_shown = window_shown, saved_to_show = window_to_show;
    int saved_hidden = window_hidden;
    BOOL saved_ig0 = s0.ignoresMouseEvents;
    BOOL saved_win_ig0 = s0.win.ignoresMouseEvents;
    CGFloat saved_alpha0 = s0.win.alphaValue;
    window_held = YES;
    window_shown = NO;
    window_to_show = NO;
    window_hidden = 1;
    s0.win.ignoresMouseEvents = YES;
    s0.win.alphaValue = 0;
    mb_host_window_set_ignores_mouse(0, 1);
    CHECK(s0.ignoresMouseEvents == YES && s0.win.ignoresMouseEvents == YES);
    mb_host_window_show();
    CHECK(window_shown == YES && s0.win.ignoresMouseEvents == YES && s0.win.alphaValue == 1);
    s0.ignoresMouseEvents = saved_ig0;
    s0.win.ignoresMouseEvents = saved_win_ig0;
    s0.win.alphaValue = saved_alpha0;
    window_held = saved_held;
    window_shown = saved_shown;
    window_to_show = saved_to_show;
    window_hidden = saved_hidden;

    mb_host_windows(3, igWid, mb_string_from_ns(@""));
    mb_host_windows(3, igHidWid, mb_string_from_ns(@""));
    mb_host_windows(3, igTogWid, mb_string_from_ns(@""));
    CHECK(wait_until(
        ^BOOL { return win_slots[@(igWid)] == nil && win_slots[@(igHidWid)] == nil && win_slots[@(igTogWid)] == nil; },
        MB_TEST_WAIT_MOST, "the three windows' slots gone as they close",
        ^NSString * { return slots_left(@[ @(igWid), @(igHidWid), @(igTogWid) ]); }));

    // Declarative per-region mouse passthrough (hit_rects.h + macOS NSWindow + monitors):
    {
      // Pure math & half-open [x, x+w) x [y, y+h) boundaries
      MbHitRects hr;
      memset(&hr, 0, sizeof hr);
      double mixed[16] = {
          24.0, 24.0, 100.0, 60.0,     // valid [24, 124) x [24, 84)
          NAN, 0.0, 10.0, 10.0,        // filtered: NaN
          0.0, 0.0, 0.0, 10.0,         // filtered: zero width
          0.0, 0.0, 10.0, -5.0         // filtered: negative height
      };
      CHECK(mb_hit_rects_set(&hr, mixed, 4) == 1 && hr.active == 1 && hr.n == 1);
      CHECK(mb_hit_rects_contains(&hr, 24.0, 24.0) == 1);
      CHECK(mb_hit_rects_contains(&hr, 123.99, 83.99) == 1);
      CHECK(mb_hit_rects_contains(&hr, 124.0, 24.0) == 0);
      CHECK(mb_hit_rects_contains(&hr, 24.0, 84.0) == 0);
      CHECK(mb_hit_rects_contains(&hr, 10.0, 10.0) == 0);
      CHECK(mb_hit_rects_contains(&hr, NAN, 30.0) == 0);
      // All-invalid non-empty array stays in region mode with 0 valid rects (full pass-through)
      double all_bad[8] = {0.0, 0.0, 0.0, 10.0, INFINITY, 0.0, 10.0, 10.0};
      CHECK(mb_hit_rects_set(&hr, all_bad, 2) == 1 && hr.active == 1 && hr.n == 0);
      CHECK(mb_hit_rects_contains(&hr, 5.0, 5.0) == 0);
      CHECK(mb_hit_rects_effective_ignores(0, hr.active, 0, 0) == 1);
      CHECK(mb_hit_rects_effective_ignores(0, hr.active, 0, 1) == 0);
      CHECK(mb_hit_rects_effective_ignores(1, hr.active, 1, 1) == 1);
      // Empty clears region mode
      CHECK(mb_hit_rects_set(&hr, NULL, 0) == 1 && hr.active == 0 && hr.n == 0);
      CHECK(mb_hit_rects_effective_ignores(0, hr.active, 0, 0) == 0);
      mb_hit_rects_free(&hr);

      // Real NSWindow region passthrough, drag preservation, explicit override, clear & close cleanup
      int hrWid = mb_host_windows(1, 0, mb_string_from_ns(
          @"{\"borderless\":true,\"clear\":true,\"visible\":true,\"w\":240,\"h\":160}"));
      CHECK(hrWid > 0);
      MBWinSlot *hrSlot = win_slots[@(hrWid)];
      CHECK(hrSlot != nil && hrSlot.win != nil && hrSlot.view != nil);
      held_shown(hrSlot.view);
      CHECK(hrSlot.view.held == NO);
      CHECK(mac_hit_global_monitor == nil && mac_hit_local_monitor == nil);

      double r1[4] = {24.0, 24.0, 100.0, 60.0};
      mb_host_window_set_hit_rects(hrWid, r1, 1);
      CHECK(hrSlot->hitRects.active == 1 && hrSlot->hitRects.n == 1);
      CHECK(mac_hit_global_monitor != nil && mac_hit_local_monitor != nil);

      NSPoint insideWin = [hrSlot.view convertPoint:NSMakePoint(50.0, 40.0) toView:nil];
      NSPoint insideScr = [hrSlot.win convertPointToScreen:insideWin];
      NSPoint outsideWin = [hrSlot.view convertPoint:NSMakePoint(8.0, 8.0) toView:nil];
      NSPoint outsideScr = [hrSlot.win convertPointToScreen:outsideWin];

      mac_apply_slot_mouse_passthrough(hrSlot, outsideScr);
      CHECK(hrSlot.win.ignoresMouseEvents == YES);
      mac_apply_slot_mouse_passthrough(hrSlot, insideScr);
      CHECK(hrSlot.win.ignoresMouseEvents == NO);

      // Active drag keeps window clickable even after cursor leaves the rect
      hrSlot.hitDragActive = YES;
      mac_apply_slot_mouse_passthrough(hrSlot, outsideScr);
      CHECK(hrSlot.win.ignoresMouseEvents == NO);
      hrSlot.hitDragActive = NO;
      mac_apply_slot_mouse_passthrough(hrSlot, outsideScr);
      CHECK(hrSlot.win.ignoresMouseEvents == YES);

      // Explicit window_set_ignores_mouse(true) overrides inside cursor and active drag, and unmounts monitors
      hrSlot.hitDragActive = YES;
      mb_host_window_set_ignores_mouse(hrWid, 1);
      CHECK(hrSlot.hitDragActive == NO && hrSlot.win.ignoresMouseEvents == YES);
      CHECK(mac_hit_global_monitor == nil && mac_hit_local_monitor == nil);
      mac_apply_slot_mouse_passthrough(hrSlot, insideScr);
      CHECK(hrSlot.win.ignoresMouseEvents == YES);
      // Clearing explicit ignores restores region mode and remounts monitors
      mb_host_window_set_ignores_mouse(hrWid, 0);
      CHECK(mac_hit_global_monitor != nil && mac_hit_local_monitor != nil);
      mac_apply_slot_mouse_passthrough(hrSlot, insideScr);
      CHECK(hrSlot.win.ignoresMouseEvents == NO);
      mac_apply_slot_mouse_passthrough(hrSlot, outsideScr);
      CHECK(hrSlot.win.ignoresMouseEvents == YES);

      // Hiding the window unmounts monitors; showing it again remounts them
      mb_host_window_set_visible(hrWid, 0);
      CHECK(hrSlot.hiddenByApp == YES);
      CHECK(mac_hit_global_monitor == nil && mac_hit_local_monitor == nil);
      mb_host_window_set_visible(hrWid, 1);
      [hrSlot.view drawFrame];
      CHECK(hrSlot.hiddenByApp == NO);
      CHECK(mac_hit_global_monitor != nil && mac_hit_local_monitor != nil);

      // Empty array clears region mode and removes monitors
      mb_host_window_set_hit_rects(hrWid, NULL, 0);
      CHECK(hrSlot->hitRects.active == 0 && hrSlot.win.ignoresMouseEvents == NO);
      CHECK(mac_hit_global_monitor == nil && mac_hit_local_monitor == nil);

      // Re-enabling then closing window removes monitors cleanly
      mb_host_window_set_hit_rects(hrWid, r1, 1);
      CHECK(mac_hit_global_monitor != nil && mac_hit_local_monitor != nil);
      mb_host_windows(3, hrWid, mb_string_from_ns(@""));
      CHECK(wait_until(
          ^BOOL { return win_slots[@(hrWid)] == nil; },
          MB_TEST_WAIT_MOST, "hit-rect window slot gone on close",
          ^NSString * { return slots_left(@[ @(hrWid) ]); }));
      CHECK(mac_hit_global_monitor == nil && mac_hit_local_monitor == nil);
    }
  }

  // 9. Regression: non-activating MBPanel keyboard focus (op=9) works while app is inactive,
  //    sets wantsKeyNoActivate while held, op=10 moves to cursor screen, and window_state_bits reports key panel focused.
  {
    int npWid = mb_host_windows(1, 0, mb_string_from_ns(
        @"{\"panel\":true,\"noActivate\":true,\"visible\":false,\"w\":360,\"h\":64}"));
    CHECK(npWid > 0);
    MBWinSlot *npSlot = win_slots[@(npWid)];
    CHECK(npSlot != nil && npSlot.panel == YES && npSlot.noActivate == YES && npSlot.view.held == YES);
    fake_app_active = 0;
    CHECK(mb_host_windows(9, npWid, NULL) == 1);
    CHECK(npSlot.hiddenByApp == NO && npSlot.wantsKeyNoActivate == YES);
    held_shown(npSlot.view);
    CHECK(npSlot.view.held == NO && npSlot.wantsKeyNoActivate == NO);
    CHECK(npSlot.win.firstResponder == npSlot.view);
    // Steady-state op=9 succeeds without requiring app activation; op=10 moves to cursor screen.
    CHECK(mb_host_windows(9, npWid, NULL) == 1);
    CHECK(mb_host_windows(9, 0, NULL) == 0);
    CHECK(mb_host_windows(9, -1, NULL) == 0);
    CHECK(mb_host_windows(9, 99, NULL) == 0);
    CHECK(mb_host_windows(10, npWid, NULL) == 1);
    CHECK(mb_host_windows(10, 0, NULL) == 0);
    CHECK(mb_host_windows(10, -1, NULL) == 0);
    CHECK(mb_host_windows(10, 99, NULL) == 0);
    // Something not saved (@hostapi.window_set_unsaved): the dot in that window's close button, gone again as it is saved.
    CHECK(mb_host_windows(20, npWid, mb_string_from_ns(@"1")) == 1 && npSlot.win.documentEdited);
    CHECK(mb_host_windows(20, npWid, mb_string_from_ns(@"")) == 1 && !npSlot.win.documentEdited);
    CHECK(mb_host_windows(20, 99, mb_string_from_ns(@"1")) == 0);
    npSlot.embedded = YES;
    CHECK(mb_host_windows(10, npWid, NULL) == 0);
    npSlot.embedded = NO;

    // MockStateWindow on a panel slot verifies window_state_bits reports focused (| 2) while app inactive.
    MockStateWindow *mp = [[MockStateWindow alloc] initWithContentRect:NSMakeRect(0, 0, 300, 60)
                                                             styleMask:NSWindowStyleMaskBorderless
                                                               backing:NSBackingStoreBuffered
                                                                 defer:YES];
    mp.mockVisible = YES;
    mp.mockKey = YES;
    NSWindow *savedNpWin = npSlot.win;
    npSlot.win = mp;
    CHECK(mb_host_windows(8, npWid, NULL) == (8 | 3));  // visible (1) | panel key while inactive (2)
    mp.mockKey = NO;
    CHECK(mb_host_windows(8, npWid, NULL) == (8 | 1));
    npSlot.win = savedNpWin;

    mb_host_windows(3, npWid, mb_string_from_ns(@""));
    CHECK(wait_until(^BOOL { return win_slots[@(npWid)] == nil; }, MB_TEST_WAIT_MOST,
                     "the panel's slot gone as it closes",
                     ^NSString * { return slots_left(@[ @(npWid) ]); }));
  }

  // 10. Cursor-display queries (`mb_host_screen_*_at_cursor`, `mb_host_display_capture_at_cursor`) + multi-monitor point selection.
  {
    double cwa[4] = {-1.0, -1.0, -1.0, -1.0};
    double cfb[4] = {-1.0, -1.0, -1.0, -1.0};
    CHECK(mb_host_screen_work_area_at_cursor(NULL) == 0);
    CHECK(mb_host_screen_full_bounds_at_cursor(NULL) == 0);
    CHECK(mb_host_screen_work_area_at_cursor(cwa) == 1);
    CHECK(mb_host_screen_full_bounds_at_cursor(cfb) == 1);
    CHECK(isfinite(cwa[0]) && isfinite(cwa[1]) && cwa[2] > 0.0 && cwa[3] > 0.0);
    CHECK(isfinite(cfb[0]) && isfinite(cfb[1]) && cfb[2] >= cwa[2] - 0.5 && cfb[3] >= cwa[3] - 0.5);
    CHECK(mb_host_display_capture_at_cursor(0, 0) == 0);
    CHECK(mb_host_display_capture_at_cursor(4000001, -1) == 0);
    const char *prev_sc_raw = getenv("INVAR_SCRIPT");
    char *prev_sc = prev_sc_raw ? strdup(prev_sc_raw) : NULL;
    setenv("INVAR_SCRIPT", "1", 1);
    CHECK(mb_host_display_capture_at_cursor(4000001, 1280) == 0);
    if (prev_sc) {
      setenv("INVAR_SCRIPT", prev_sc, 1);
      free(prev_sc);
    } else {
      unsetenv("INVAR_SCRIPT");
    }

    // Pure multi-monitor resolution across horizontal + stacked Cocoa displays (y_upper_inclusive=1).
    const double monitors[3 * 4] = {
      0.0, 0.0, 1920.0, 1080.0,
      1920.0, 0.0, 2560.0, 1440.0,
      -1440.0, 0.0, 1440.0, 900.0,
    };
    CHECK(mb_screen_index_for_point(500.0, 500.0, monitors, 3, 1) == 0);
    CHECK(mb_screen_index_for_point(2500.0, 700.0, monitors, 3, 1) == 1);
    CHECK(mb_screen_index_for_point(-200.0, 300.0, monitors, 3, 1) == 2);
    CHECK(mb_screen_index_for_point(4480.0, 1440.0, monitors, 3, 1) == 1);  // exact right/top edge stays on right monitor
    CHECK(mb_screen_index_for_point(-1440.0, 900.0, monitors, 3, 1) == 2);  // exact left/top edge stays on left monitor
    CHECK(mb_screen_index_for_point(0.0, 0.0, NULL, 3, 1) == -1);
    CHECK(mb_screen_index_for_point(0.0, 0.0, monitors, 0, 1) == -1);

    // Vertically stacked Cocoa screens: Quartz top row y=0 maps to Cocoa y=1080 (maxY of primary),
    // which MUST belong to primary screen 0 (not upper screen 1).
    const double stacked[3 * 4] = {
      0.0, 0.0, 1920.0, 1080.0,      // primary
      0.0, 1080.0, 1920.0, 1080.0,   // upper
      0.0, -1080.0, 1920.0, 1080.0,  // lower
    };
    CHECK(mb_screen_index_for_point(100.0, 1080.0, stacked, 3, 1) == 0);  // primary menu bar top row
    CHECK(mb_screen_index_for_point(100.0, 1081.0, stacked, 3, 1) == 1);  // upper screen bottom row
    CHECK(mb_screen_index_for_point(100.0, 2160.0, stacked, 3, 1) == 1);  // upper screen top row
    CHECK(mb_screen_index_for_point(100.0, 1.0, stacked, 3, 1) == 0);     // primary bottom row
    CHECK(mb_screen_index_for_point(100.0, 0.0, stacked, 3, 1) == 2);     // lower screen top row
  }

  fake_app_active = saved_fake_active;
}

static void test_double_tap_hotkeys(void) {
  // 1. Save/restore INVAR_SCRIPT; scripted runs fail open without touching system CGEventTap or clobbering existing combos.
  const char *prev_script_raw = getenv("INVAR_SCRIPT");
  char *prev_script = prev_script_raw ? strdup(prev_script_raw) : NULL;
  setenv("INVAR_SCRIPT", "1", 1);
  CHECK(mb_host_hotkey_set(mb_string_from_ns(@"qc"), mb_string_from_ns(@"DoubleMeta")) == 0);
  CHECK(mac_dt_tap == NULL);
  CHECK(mb_host_hotkey_set(mb_string_from_ns(@"qc"), mb_string_from_ns(@"DoubleUnknown")) == 0);
  CHECK(mb_host_hotkey_set(mb_string_from_ns(@"qc"), mb_string_from_ns(@"DoubleMeta+K")) == 0);

  // Register a standard Carbon chord, verify replacing with unavailable DoubleMeta fails atomically keeping chord intact,
  // and verify re-registering the identical chord succeeds as a no-op.
  int chord_ok = mb_host_hotkey_set(mb_string_from_ns(@"qc"), mb_string_from_ns(@"Cmd+Alt+Shift+F12"));
  if (chord_ok) {
    CHECK(mb_host_hotkey_set(mb_string_from_ns(@"qc"), mb_string_from_ns(@"DoubleMeta")) == 0);
    int found_chord = 0;
    for (int i = 0; i < MB_HOTKEY_MAX; i++) {
      if (mac_hotkeys[i].used && !mac_hotkeys[i].is_double_tap && mac_hotkeys[i].id &&
          strcmp(mac_hotkeys[i].id, "qc") == 0) {
        found_chord = 1;
        break;
      }
    }
    CHECK(found_chord == 1);
    CHECK(mb_host_hotkey_set(mb_string_from_ns(@"qc"), mb_string_from_ns(@"Cmd+Alt+Shift+F12")) == 1);
    mb_host_hotkey_clear(mb_string_from_ns(@"qc"));
  }
  if (prev_script) {
    setenv("INVAR_SCRIPT", prev_script, 1);
    free(prev_script);
  } else {
    unsetenv("INVAR_SCRIPT");
  }

  // 2. End-to-end dispatch through mac_dt_process_mods / mac_dt_cancel_all -> invar.hotkey JSON posts.
  (void)drain_posts_on(@"invar.hotkey");
  int s0 = -1, s1 = -1;
  for (int i = 0; i < MB_HOTKEY_MAX; i++) {
    if (!mac_hotkeys[i].used) {
      if (s0 < 0) s0 = i;
      else if (s1 < 0) { s1 = i; break; }
    }
  }
  CHECK(s0 >= 0 && s1 >= 0);
  mac_hotkeys[s0].used = 1;
  mac_hotkeys[s0].is_double_tap = 1;
  mac_hotkeys[s0].dt_mask = MB_DT_META;
  mb_dt_reset(&mac_hotkeys[s0].dt);
  mac_hotkeys[s0].id = strdup("quick_chat");

  mac_hotkeys[s1].used = 1;
  mac_hotkeys[s1].is_double_tap = 1;
  mac_hotkeys[s1].dt_mask = MB_DT_SHIFT;
  mb_dt_reset(&mac_hotkeys[s1].dt);
  mac_hotkeys[s1].id = strdup("shift_action");

  // Clean DoubleMeta fires only "quick_chat".
  mac_dt_process_mods(MB_DT_META, 1000);
  mac_dt_process_mods(0, 1060);
  mac_dt_process_mods(MB_DT_META, 1180);
  mac_dt_process_mods(0, 1240);
  NSMutableArray<NSDictionary *> *hk = drain_posts_on(@"invar.hotkey");
  CHECK(hk.count == 1 && [hk[0][@"id"] isEqualToString:@"quick_chat"]);

  // Intervening cancel (key/click/scroll/secure-input) suppresses fire.
  mac_dt_process_mods(MB_DT_SHIFT, 2000);
  mac_dt_process_mods(0, 2050);
  mac_dt_cancel_all();
  mac_dt_process_mods(MB_DT_SHIFT, 2150);
  mac_dt_process_mods(0, 2200);
  hk = drain_posts_on(@"invar.hotkey");
  CHECK(hk.count == 0);

  // Second tap right after completes fresh DoubleShift pair and fires "shift_action".
  mac_dt_process_mods(MB_DT_SHIFT, 2320);
  mac_dt_process_mods(0, 2380);
  hk = drain_posts_on(@"invar.hotkey");
  CHECK(hk.count == 1 && [hk[0][@"id"] isEqualToString:@"shift_action"]);

  // Replacing a double-tap slot with a Carbon chord clears the double-tap flag and preserves slot cleanliness.
  if (mb_host_hotkey_set(mb_string_from_ns(@"quick_chat"), mb_string_from_ns(@"Cmd+Alt+Shift+F11"))) {
    CHECK(mac_hotkeys[s0].used == 1 && mac_hotkeys[s0].is_double_tap == 0 && mac_hotkeys[s0].ref != NULL);
  }
  // Clearing removes both slots cleanly and leaves no lingering event tap.
  mb_host_hotkey_clear(mb_string_from_ns(@"quick_chat"));
  mb_host_hotkey_clear(mb_string_from_ns(@"shift_action"));
  CHECK(mac_hotkeys[s0].used == 0 && mac_hotkeys[s1].used == 0);
  CHECK(mac_dt_tap == NULL);
}

static void wait_for_status_reads(void) {
  CHECK(wait_until(^BOOL {
    for (int i = 0; i < 4; i++) if (mac_perm_inflight[i]) return NO;
    return !mac_auto_launch_inflight && !mac_dt_perm_inflight;
  }, MB_TEST_WAIT_MOST, "background status reads", nil));
}

@interface MBTestLoginService : NSObject
@property NSInteger current, post;
@property BOOL ok;
@property int registrations, removals, reads;
@property(strong) dispatch_semaphore_t started, resume;
@end

@implementation MBTestLoginService
- (NSInteger)status {
  NSInteger snapshot = self.current;
  if (!NSThread.isMainThread && ++self.reads == 1) {
    if (self.started) dispatch_semaphore_signal(self.started);
    if (self.resume) dispatch_semaphore_wait(self.resume, DISPATCH_TIME_FOREVER);
  }
  return snapshot;
}
- (BOOL)registerAndReturnError:(NSError **)err {
  self.registrations++;
  self.current = self.post;
  return self.ok;
}
- (BOOL)unregisterAndReturnError:(NSError **)err {
  self.removals++;
  self.current = self.post;
  return self.ok;
}
@end

static void test_auto_launch(void) {
  MBTestLoginService *svc = [MBTestLoginService new];
  test_auto_launch_service = svc;
  svc.current = 1;
  CHECK(mb_host_set_auto_launch(1) && mb_host_auto_launch() == 1 && !svc.registrations);
  svc.current = 0;
  CHECK(mb_host_set_auto_launch(0) && !mb_host_auto_launch() && !svc.removals);
  svc.current = 3;
  CHECK(mb_host_set_auto_launch(0) && !mb_host_auto_launch() && !svc.removals);
  svc.post = 2;
  svc.ok = YES;
  CHECK(!mb_host_set_auto_launch(1) && !mb_host_auto_launch() && svc.registrations == 1);
  svc.ok = NO;
  CHECK(!mb_host_set_auto_launch(1) && !mb_host_auto_launch() && svc.registrations == 2);
  CHECK(!mb_host_set_auto_launch(0) && !mb_host_auto_launch() && svc.removals == 1);
  // A refused register that still reads back Enabled succeeds, as unregister is judged by its read back.
  svc.current = 0;
  svc.post = 1;
  CHECK(mb_host_set_auto_launch(1) && mb_host_auto_launch() == 1 && svc.registrations == 3);

  svc.current = 0;
  svc.started = dispatch_semaphore_create(0);
  svc.resume = dispatch_semaphore_create(0);
  mac_auto_launch_refresh_async();
  dispatch_time_t deadline = dispatch_time(DISPATCH_TIME_NOW, (int64_t)(MB_TEST_WAIT_MOST * NSEC_PER_SEC));
  CHECK(dispatch_semaphore_wait(svc.started, deadline) == 0);
  svc.ok = YES;
  svc.post = 1;
  CHECK(mb_host_set_auto_launch(1) && mac_auto_launch_inflight == ProbeAgain);
  // Coalesce an activation into the pending retry. Only a publish restores the timestamp.
  mac_refresh_active_permissions();
  CHECK(mac_auto_launch_ts == 0 && mac_auto_launch_val == 1);
  dispatch_semaphore_signal(svc.resume);
  wait_for_status_reads();
  CHECK(svc.reads == 2 && mac_auto_launch_ts != 0 && mb_host_auto_launch() == 1);

  svc.current = 0;
  mac_refresh_active_permissions();
  wait_for_status_reads();
  CHECK(svc.reads == 3 && mac_auto_launch_ts != 0 && !mb_host_auto_launch());
  svc.current = 1;
  svc.post = 0;
  CHECK(mb_host_set_auto_launch(0) && !mb_host_auto_launch() && svc.removals == 2);
  svc.current = 1;
  svc.post = 1;
  CHECK(!mb_host_set_auto_launch(0) && mb_host_auto_launch() == 1 && svc.removals == 3);
  svc.current = 2;
  svc.post = 0;
  CHECK(mb_host_set_auto_launch(0) && !mb_host_auto_launch() && svc.removals == 4);
  svc.current = 1;
  svc.ok = NO;
  CHECK(mb_host_set_auto_launch(0) && !mb_host_auto_launch() && svc.removals == 5);
  svc.current = 3;
  svc.ok = YES;
  svc.post = 1;
  CHECK(mb_host_set_auto_launch(1) && mb_host_auto_launch() == 1 && svc.registrations == 5);
  CHECK(mac_auto_launch_inflight == ProbeIdle);
  svc.post = 0;
  CHECK(mb_host_set_auto_launch(0));
  test_auto_launch_service = nil;
}

static void test_deferred_double_tap(void) {
  moonbit_string_t key = mb_string_from_ns(@"deferred");
  moonbit_string_t accel = mb_string_from_ns(@"DoubleMeta");
  CHECK(!mac_dt_perm_known && !mac_dt_perm_inflight);
  test_listen_allowed = YES;
  CHECK(mb_host_hotkey_set(key, accel) == 1);
  CHECK(mac_dt_perm_inflight && !mac_dt_tap);
  mb_host_hotkey_clear(key);
  wait_for_status_reads();
  CHECK(!mac_dt_tap && test_tap_creations == 0);
  mac_dt_perm_known = NO;
  CHECK(mb_host_hotkey_set(key, accel) == 1);
  CHECK(!mac_dt_tap);
  wait_for_status_reads();
  CHECK(mac_dt_tap && test_tap_creations == 1);
  mb_host_hotkey_clear(key);
  CHECK(!mac_dt_tap);
  test_listen_allowed = NO;
  mac_dt_perm_refresh_async();
  wait_for_status_reads();
  CHECK(mac_dt_perm_known && !mac_dt_perm_val);
  CHECK(mb_host_hotkey_set(key, accel) == 0 && !mac_dt_perm_inflight);
  mac_dt_perm_ts -= 2000;
  CHECK(mb_host_hotkey_set(key, accel) == 0 && mac_dt_perm_inflight);
  wait_for_status_reads();
  CHECK(!mac_dt_tap && test_tap_creations == 1);
}

static int permission_posts(void) {
  int mask = 0;
  for (NSDictionary *post in drain_system_posts()) {
    NSNumber *kind = post[@"permission_changed"];
    if (kind && kind.intValue >= 0 && kind.intValue < 4) mask |= 1 << kind.intValue;
  }
  return mask;
}

static void test_desktop_dock_and_permissions(void) {
  int saved_embed = embed_mode;
  int saved_pending = dock_visible_pending;
  BOOL saved_started = host_run_started;
  NSApplicationActivationPolicy saved_policy = NSApp.activationPolicy;
  // (what asks for a frame before the Automation probes below are sent: put back once they have all answered)
  BOOL saved_outside_asked = outside_frame_asked;
  BOOL saved_want = the_view.wantFrame;
  NSMutableDictionary<NSNumber *, NSNumber *> *saved_slot_want = [NSMutableDictionary new];
  for (NSNumber *k in win_slots) saved_slot_want[k] = @(win_slots[k].view.wantFrame);

  // 1a. Before mb_host_run() starts (host_run_started == NO), set_dock_visible only records pending
  //     and MUST NOT mutate an embedding host's NSApp.activationPolicy.
  embed_mode = 0;
  host_run_started = NO;
  [NSApp setActivationPolicy:NSApplicationActivationPolicyRegular];
  mb_host_set_dock_visible(0);
  CHECK(dock_visible_pending == 0);
  CHECK(NSApp.activationPolicy == NSApplicationActivationPolicyRegular);

  // 1b. Once host_run_started == YES, Dock visibility toggles Regular <-> Accessory; no-op in embed_mode.
  host_run_started = YES;
  mb_host_set_dock_visible(0);
  CHECK(dock_visible_pending == 0);
  CHECK(NSApp.activationPolicy == NSApplicationActivationPolicyAccessory);
  mb_host_set_dock_visible(1);
  CHECK(dock_visible_pending == 1);
  CHECK(NSApp.activationPolicy == NSApplicationActivationPolicyRegular);

  embed_mode = 1;
  mb_host_set_dock_visible(0);
  CHECK(NSApp.activationPolicy == NSApplicationActivationPolicyRegular);
  embed_mode = saved_embed;
  host_run_started = saved_started;
  [NSApp setActivationPolicy:saved_policy];
  dock_visible_pending = saved_pending;

  // 2. Permission status queries for all 5 kinds return valid wire codes (0..4) without blocking the main thread;
  //    Automation query for com.apple.Safari MUST return immediately (< 250 ms) via async background cache.
  moonbit_string_t empty = mb_string_from_ns(@"");
  test_deferred_double_tap();
  (void)drain_system_posts();
  CHECK(!mac_auto_launch_known && mb_host_auto_launch() == 0 && mac_auto_launch_inflight);
  for (int k = 0; k < 4; k++) {
    CHECK(mb_host_permission_status(k, empty) == 0 && mac_perm_inflight[k] == ProbeReading);
    CHECK(mb_host_permission_status(k, empty) == 0 && mac_perm_inflight[k] == ProbeReading);
  }
  wait_for_status_reads();
  CHECK(permission_posts() == 15);
  CHECK(mac_auto_launch_known && mb_host_auto_launch() == 0 && !mac_auto_launch_inflight);
  CHECK(mac_av_status_code(AVAuthorizationStatusNotDetermined) == 1);
  CHECK(mac_av_status_code(AVAuthorizationStatusDenied) == 2);
  CHECK(mac_av_status_code(AVAuthorizationStatusRestricted) == 3);
  CHECK(mac_av_status_code(AVAuthorizationStatusAuthorized) == 4);
  for (int k = 0; k < 4; k++) {
    int code = mb_host_permission_status(k, empty);
    CHECK(code >= 1 && code <= 4 && !mac_perm_inflight[k]);
    mac_perm_ts[k] -= 2000;
    CHECK(mb_host_permission_status(k, empty) == code && mac_perm_inflight[k]);
  }
  mac_auto_launch_ts -= 2000;
  CHECK(mb_host_auto_launch() == 0 && mac_auto_launch_inflight);
  mac_refresh_active_permissions();
  CHECK(mac_auto_launch_inflight == ProbeAgain && mac_dt_perm_inflight);
  for (int k = 0; k < 4; k++) CHECK(mac_perm_inflight[k] == ProbeAgain);
  wait_for_status_reads();
  test_auto_launch();
  CHECK(permission_posts() == 0);
  CHECK(mb_host_permission_status(4, empty) >= 0);
  double t0 = mb_now_ms();
  int32_t autoSt = mb_host_permission_status(4, mb_string_from_ns(@"com.apple.Safari"));
  double elapsedMs = mb_now_ms() - t0;
  CHECK(autoSt >= 0 && autoSt <= 4);
  // (well under a blocking AppleEvent prompt's timeout; room for a busy CI runner's scheduling)
  CHECK(elapsedMs < 250.0);
  CHECK(mb_host_permission_status(-1, empty) == 0);
  CHECK(mb_host_permission_status(5, empty) == 0);
  CHECK(mb_host_permission_status(4, mb_string_from_ns(@"bad\nbundle")) == 0);

  // 2b. ScreenRecording & Accessibility distinguish NotDetermined (1) vs Denied (2) via NSUserDefaults when ungranted.
  NSUserDefaults *ud = NSUserDefaults.standardUserDefaults;
  id savedSR = [ud objectForKey:@"invar.perm_asked.screen_recording"];
  id savedAX = [ud objectForKey:@"invar.perm_asked.accessibility"];
  for (int k = 2; k <= 3; k++) {
    if (mac_perm_cache[k] == 4) continue;
    [ud removeObjectForKey:mac_perm_asked_key(k)];
    mac_perm_requested(k);
    wait_for_status_reads();
    CHECK(mb_host_permission_status(k, empty) == 1);
    (void)drain_system_posts();
    [ud setBool:YES forKey:mac_perm_asked_key(k)];
    mac_perm_requested(k);
    CHECK(mb_host_permission_status(k, empty) == 1);
    wait_for_status_reads();
    CHECK(mb_host_permission_status(k, empty) == 2);
    CHECK(permission_posts() == (1 << k));
  }
  if (savedSR) [ud setObject:savedSR forKey:@"invar.perm_asked.screen_recording"];
  else [ud removeObjectForKey:@"invar.perm_asked.screen_recording"];
  if (savedAX) [ud setObject:savedAX forKey:@"invar.perm_asked.accessibility"];
  else [ud removeObjectForKey:@"invar.perm_asked.accessibility"];

  // 3. Under INVAR_SCRIPT=1, permission_status deterministically returns 0 (Unsupported), while
  //    permission_open_settings and permission_request return 1 for 0..4 and 0 for invalid kinds/targets
  //    without launching System Settings or popping modal OS consent dialogs.
  const char *saved_script_env = getenv("INVAR_SCRIPT");
  char *saved_script_copy = saved_script_env ? strdup(saved_script_env) : NULL;
  setenv("INVAR_SCRIPT", "1", 1);
  for (int32_t k = 0; k <= 4; k++) {
    CHECK(mb_host_permission_status(k, empty) == 0);
    CHECK(mb_host_permission_open_settings(k) == 1);
    CHECK(mb_host_permission_request(k, empty) == 1);
  }
  CHECK(mb_host_permission_open_settings(-1) == 0);
  CHECK(mb_host_permission_open_settings(5) == 0);
  CHECK(mb_host_permission_request(-1, empty) == 0);
  CHECK(mb_host_permission_request(5, empty) == 0);
  CHECK(mb_host_permission_request(4, mb_string_from_ns(@"bad\nbundle")) == 0);
  if (saved_script_copy) {
    setenv("INVAR_SCRIPT", saved_script_copy, 1);
    free(saved_script_copy);
  } else {
    unsetenv("INVAR_SCRIPT");
  }

  // 4. The Automation probes step 2 sent answer on the main queue (mac_auto_perm_refresh_async): every one of them
  //    answered here, its `permission_changed` post taken and the frame it asked for let go, so none lands in a later
  //    test (a frame asked for waking a display link that test expects to have paused itself). Their posts' own wake
  //    (mb_post_wake, queued on the main queue behind each answer) run too.
  CHECK(wait_until(
      ^BOOL {
        return mac_auto_perm_inflight.count == 0 && atomic_load_explicit(&post_woken, memory_order_acquire) == 0;
      },
      MB_TEST_WAIT_MOST, "the Automation probes answered and their posts' wakes run",
      ^NSString * {
        return [NSString stringWithFormat:@"probes in flight %lu, post wake pending %d",
                                          (unsigned long)mac_auto_perm_inflight.count,
                                          atomic_load_explicit(&post_woken, memory_order_acquire)];
      }));
  CHECK(mac_auto_perm_inflight.count == 0);
  CHECK(atomic_load_explicit(&post_woken, memory_order_acquire) == 0);
  (void)drain_system_posts();
  outside_frame_asked = saved_outside_asked;
  the_view.wantFrame = saved_want;
  for (NSNumber *k in win_slots) {
    NSNumber *was = saved_slot_want[k];
    if (was) win_slots[k].view.wantFrame = was.boolValue;
  }
}

static void test_fallback_display_link(MBView *v0) {
  __weak MBFallbackLinkProbe *weakProbe = nil;
  @autoreleasepool {
    MBFallbackLinkProbe *probe = [MBFallbackLinkProbe new];
    weakProbe = probe;
    MBFallbackDisplayLink *dl = [[MBFallbackDisplayLink alloc] initWithView:v0 target:probe selector:@selector(onTick:)];
    [dl addToRunLoop:NSRunLoop.mainRunLoop forMode:NSRunLoopCommonModes];
    dl.paused = YES;
    CHECK(dl.isPaused == YES);
    [[NSRunLoop mainRunLoop] runUntilDate:[NSDate dateWithTimeIntervalSinceNow:0.03]];
    CHECK(probe.ticks == 0);

    // Unpause at 120Hz preferred -> ticks fire with positive timestamp & targetTimestamp > timestamp
    dl.preferredFrameRateRange = CAFrameRateRangeMake(120, 120, 120);
    dl.paused = NO;
    CHECK(dl.isPaused == NO);
    wait_until(^BOOL { return probe.ticks >= 2; }, MB_TEST_WAIT_MOST, "two ticks of the link",
               ^NSString * { return [NSString stringWithFormat:@"ticks %d", probe.ticks]; });
    CHECK(probe.ticks >= 2);
    CHECK(probe.lastTs > 0.0);
    CHECK(probe.lastTargetTs > probe.lastTs);
    double dt120 = probe.lastTargetTs - probe.lastTs;
    CHECK(dt120 > 0.004 && dt120 < 0.015);

    // Switching to 20Hz paced updates timer period to ~50ms
    dl.preferredFrameRateRange = CAFrameRateRangeMake(20, 20, 20);
    int before20 = probe.ticks;
    wait_until(^BOOL { return probe.ticks > before20; }, MB_TEST_WAIT_MOST, "a tick at 20 Hz",
               ^NSString * { return [NSString stringWithFormat:@"ticks %d", probe.ticks]; });
    CHECK(probe.ticks > before20);
    double dt20 = probe.lastTargetTs - probe.lastTs;
    CHECK(dt20 > 0.04 && dt20 < 0.06);

    // Reverting to CAFrameRateRangeDefault restores screen refresh cadence
    dl.preferredFrameRateRange = CAFrameRateRangeDefault;
    int beforeDef = probe.ticks;
    wait_until(^BOOL { return probe.ticks > beforeDef; }, MB_TEST_WAIT_MOST, "a tick at the default rate",
               ^NSString * { return [NSString stringWithFormat:@"ticks %d", probe.ticks]; });
    CHECK(probe.ticks > beforeDef);
    double dtDef = probe.lastTargetTs - probe.lastTs;
    CHECK(dtDef > 0.003 && dtDef <= 1.0 / 24.0);

    // Re-pausing stops all wakeups immediately
    dl.paused = YES;
    int pausedCount = probe.ticks;
    [[NSRunLoop mainRunLoop] runUntilDate:[NSDate dateWithTimeIntervalSinceNow:0.04]];
    CHECK(probe.ticks == pausedCount);

    // Pausing BEFORE addToRunLoop: also produces zero wakeups
    MBFallbackLinkProbe *prePaused = [MBFallbackLinkProbe new];
    MBFallbackDisplayLink *dl2 =
        [[MBFallbackDisplayLink alloc] initWithView:v0 target:prePaused selector:@selector(onTick:)];
    dl2.paused = YES;
    [dl2 addToRunLoop:NSRunLoop.mainRunLoop forMode:NSRunLoopCommonModes];
    [[NSRunLoop mainRunLoop] runUntilDate:[NSDate dateWithTimeIntervalSinceNow:0.03]];
    CHECK(prePaused.ticks == 0);
    [dl2 invalidate];

    // Self-invalidation inside tick: completes safely and drops strong target reference
    probe.invalidateOnTick = YES;
    dl.preferredFrameRateRange = CAFrameRateRangeMake(120, 120, 120);
    dl.paused = NO;
    wait_until(^BOOL { return probe.ticks >= pausedCount + 1; }, MB_TEST_WAIT_MOST, "a tick once unpaused",
               ^NSString * { return [NSString stringWithFormat:@"ticks %d", probe.ticks]; });
    CHECK(probe.ticks == pausedCount + 1);
    // Once invalidated, unpausing is a no-op
    dl.paused = NO;
    [[NSRunLoop mainRunLoop] runUntilDate:[NSDate dateWithTimeIntervalSinceNow:0.03]];
    CHECK(probe.ticks == pausedCount + 1);
    probe = nil;
    dl = nil;

    // Live MBView integration: attaching MBFallbackDisplayLink to v0 drives tick: -> drawFrame and auto-pauses.
    id<MBDisplayLink> savedLink = v0.link;
    int framesBefore = frames_drawn;
    MBFallbackDisplayLink *viewDl =
        [[MBFallbackDisplayLink alloc] initWithView:v0 target:v0 selector:@selector(tick:)];
    viewDl.preferredFrameRateRange = CAFrameRateRangeMake(120, 120, 120);
    v0.link = viewDl;
    [viewDl addToRunLoop:NSRunLoop.mainRunLoop forMode:NSRunLoopCommonModes];
    viewDl.paused = YES;
    v0.drawnWithWindowAt = 0;
    v0.linkAskedAt = 0;
    // (its window seen, whatever this runner makes of it: a run someone looks at; a window nobody sees wakes no link
    // for a frame asked, 8f)
    setenv("INVAR_WIN", "1", 1);
    [v0 requestFrame];
    CHECK(viewDl.isPaused == NO);
    wait_until(^BOOL { return frames_drawn > framesBefore; }, MB_TEST_WAIT_MOST, "the view's frame drawn by its link",
               ^NSString * { return [NSString stringWithFormat:@"frames drawn %d", frames_drawn]; });
    CHECK(frames_drawn > framesBefore);
    CHECK(viewDl.isPaused == YES);
    unsetenv("INVAR_WIN");
    [viewDl invalidate];
    v0.link = savedLink;
  }
  CHECK(weakProbe == nil);
}

static int lat_ptr_count;
static int32_t lat_ptr_kinds[8];
static double lat_ptr_xs[8], lat_ptr_ys[8];
static void lat_test_pointer_cb(int32_t wid, int32_t kind, double x, double y, int32_t btn) {
  (void)wid, (void)btn;
  if (lat_ptr_count < 8) {
    lat_ptr_kinds[lat_ptr_count] = kind;
    lat_ptr_xs[lat_ptr_count] = x;
    lat_ptr_ys[lat_ptr_count] = y;
  }
  lat_ptr_count++;
}

static void test_mac_low_power_effective_hz(MBView *v0) {
  // 1. Helper boundary cases.
  CHECK(mb_apple_effective_max_hz(0, 0) == 0 && mb_apple_effective_max_hz(0, 1) == 0);
  CHECK(mb_apple_effective_max_hz(60, 0) == 60 && mb_apple_effective_max_hz(60, 1) == 60);
  CHECK(mb_apple_effective_max_hz(120, 0) == 120 && mb_apple_effective_max_hz(120, 1) == 60);
  CHECK(mb_apple_effective_max_hz(144, 0) == 144 && mb_apple_effective_max_hz(144, 1) == 60);

  // 2. Power-state observer is idempotent and invalidates cachedScreenMaxHz + refreshes link rate on main queue.
  mac_install_power_state_observer();
  id obs1 = mac_power_state_observer;
  CHECK(obs1 != nil);
  mac_install_power_state_observer();
  CHECK(mac_power_state_observer == obs1);

  MBFallbackLinkProbe *probe = [MBFallbackLinkProbe new];
  id<MBDisplayLink> saved_link = v0.link;
  double saved_paced = v0.pacedHz;
  double saved_ap = v0.linkAppliedPacedHz;
  NSInteger saved_am = v0.linkAppliedMaxHz;
  NSInteger saved_ar = v0.linkAppliedRawMaxHz;
  int saved_alp = v0.linkAppliedLowPower;
  NSInteger saved_cached = v0.cachedScreenMaxHz;
  NSInteger saved_raw = v0.cachedRawScreenMaxHz;
  int saved_lp = v0.cachedLowPower;

  MBFallbackDisplayLink *fb = [[MBFallbackDisplayLink alloc] initWithView:v0 target:probe selector:@selector(onTick:)];
  v0.link = fb;
  v0.pacedHz = 0.0;
  v0.cachedScreenMaxHz = 120;
  v0.linkAppliedPacedHz = 0.0;
  v0.linkAppliedMaxHz = 120;
  fb.preferredFrameRateRange = CAFrameRateRangeMake(102.0f, 120.0f, 120.0f);

  NSScreen *scr = v0.window.screen ?: NSScreen.mainScreen;
  NSInteger rawHz = scr ? scr.maximumFramesPerSecond : 0;

  test_low_power_mode = 1;
  [NSNotificationCenter.defaultCenter postNotificationName:NSProcessInfoPowerStateDidChangeNotification object:nil];
  drain_main_queue();
  NSInteger expLow = mb_apple_effective_max_hz(rawHz, 1);
  CHECK(v0.cachedScreenMaxHz == expLow);
  CHECK(v0.linkAppliedMaxHz == expLow);
  CAFrameRateRange expRangeLow = mb_mac_desired_frame_rate_range(0.0, rawHz, 1);
  CHECK(fb.preferredFrameRateRange.minimum == expRangeLow.minimum &&
        fb.preferredFrameRateRange.maximum == expRangeLow.maximum &&
        fb.preferredFrameRateRange.preferred == expRangeLow.preferred);
  double expectedPeriodLow = 1.0 / (double)(expLow > 0 ? expLow : 60);
  CHECK(fabs([fb currentPeriod] - expectedPeriodLow) < 1e-6);
  CHECK(fabs(mb_host_display_hz() - (double)(expLow > 0 ? expLow : 0)) < 1e-6);

  test_low_power_mode = 0;
  [NSNotificationCenter.defaultCenter postNotificationName:NSProcessInfoPowerStateDidChangeNotification object:nil];
  drain_main_queue();
  NSInteger expNorm = mb_apple_effective_max_hz(rawHz, 0);
  CHECK(v0.cachedScreenMaxHz == expNorm);
  CHECK(v0.linkAppliedMaxHz == expNorm);
  CHECK(fabs(mb_host_display_hz() - (double)(expNorm > 0 ? expNorm : 0)) < 1e-6);

  test_low_power_mode = -1;
  [fb invalidate];
  v0.link = saved_link;
  v0.pacedHz = saved_paced;
  v0.linkAppliedPacedHz = saved_ap;
  v0.linkAppliedMaxHz = saved_am;
  v0.linkAppliedRawMaxHz = saved_ar;
  v0.linkAppliedLowPower = saved_alp;
  v0.cachedScreenMaxHz = saved_cached;
  v0.cachedRawScreenMaxHz = saved_raw;
  v0.cachedLowPower = saved_lp;
}

static void test_mac_latency_type_and_looked_at(MBView *v0) {
  MBView *saved_view = the_view;
  mb_pointer_fn saved_ptr = mb_cb.pointer;
  BOOL saved_ime = v0.imeActive;
  double saved_lx = lat_x, saved_ly = lat_y;
  int saved_asleep = screens_asleep;
  int saved_seen = window_seen;
  int saved_win_active = win_active;
  const char *saved_script = script;
  int saved_settle = settle;
  const char *saved_record = record_dir;
  const char *saved_shot = shot_path;
  bool saved_down_dragged = down_dragged;
  bool saved_last_down_dragged = last_down_dragged;

  the_view = v0;
  mb_cb.pointer = lat_test_pointer_cb;

  // 1. Unfocused field (`imeActive == NO`): `lat_focus_for_type` makes `the_view` first responder
  //    and dispatches move + down + up at `(lat_x, lat_y)` so `latency type <target>` focuses the field.
  [v0.window makeFirstResponder:nil];
  v0.imeActive = NO;
  lat_x = 123.5;
  lat_y = 45.25;
  lat_ptr_count = 0;
  lat_focus_for_type();
  CHECK(v0.window.firstResponder == v0);
  CHECK(lat_ptr_count >= 2);
  // Down (kind 0) strictly before Up (kind 2) at the target point.
  int down_idx = -1, up_idx = -1;
  for (int i = 0; i < lat_ptr_count && i < 8; i++) {
    if (down_idx < 0 && lat_ptr_kinds[i] == 0 && fabs(lat_ptr_xs[i] - 123.5) < 0.01 && fabs(lat_ptr_ys[i] - 45.25) < 0.01)
      down_idx = i;
    if (lat_ptr_kinds[i] == 2 && fabs(lat_ptr_xs[i] - 123.5) < 0.01 && fabs(lat_ptr_ys[i] - 45.25) < 0.01) up_idx = i;
  }
  CHECK(down_idx >= 0 && up_idx > down_idx);

  // 2. Already-focused field (`imeActive == YES`): `lat_focus_for_type` ensures first responder
  //    without clicking `(lat_x, lat_y)` (prevents bare `latency type` from clicking window center and blurring).
  [v0.window makeFirstResponder:nil];
  v0.imeActive = YES;
  lat_x = 300.0;
  lat_y = 200.0;
  lat_ptr_count = 0;
  lat_focus_for_type();
  CHECK(v0.window.firstResponder == v0);
  CHECK(lat_ptr_count == 0);

  // 3. `INVAR_LATENCY=1` alone counts as `looked_at_run()` so frames still present on a locked screen.
  const char *env_keys[] = {
      "INVAR_DRIVE", "INVAR_DRIVE_B64", "INVAR_BENCH", "INVAR_SHOT_DIR", "INVAR_WIN", "INVAR_RECORD", "INVAR_LATENCY",
      "INVAR_SCRIPT",
  };
  NSString *saved_env[8];
  for (int i = 0; i < 8; i++) {
    const char *v = getenv(env_keys[i]);
    saved_env[i] = v ? [NSString stringWithUTF8String:v] : nil;
    unsetenv(env_keys[i]);
  }
  script = NULL;
  settle = 0;
  record_dir = NULL;
  shot_path = NULL;
  screens_asleep = 1;
  window_seen = 0;
  win_active = 0;
  CHECK(looked_at_run() == 0);
  CHECK(sleep_holds_links() == YES);
  CHECK(active_window_hidden() == 1);

  setenv("INVAR_LATENCY", "1", 1);
  CHECK(!latency_driven_run() && mb_host_windows(0, 0, NULL));
  for (NSString *key in @[@"INVAR_SCRIPT", @"INVAR_DRIVE", @"INVAR_DRIVE_B64"]) {
    setenv(key.UTF8String, "1", 1);
    CHECK(latency_driven_run() && !mb_host_windows(0, 0, NULL));
    CHECK(!mac_dt_has_permission() && !mac_dt_perm_inflight);
    CHECK(mb_host_permission_status(3, NULL) == 0);
    unsetenv(key.UTF8String);
  }
  script = "latency";
  CHECK(!mb_host_windows(0, 0, NULL));
  script = NULL;
  atomic_store_explicit(&lat_running, 1, memory_order_release);
  CHECK(!mb_host_windows(0, 0, NULL));
  atomic_store_explicit(&lat_running, 0, memory_order_release);
  record_dir = "record";
  CHECK(!mb_host_windows(0, 0, NULL));
  record_dir = NULL;
  CHECK(looked_at_run() != 0);
  CHECK(sleep_holds_links() == NO);
  CHECK(active_window_hidden() == 0);

  for (int i = 0; i < 8; i++) {
    if (saved_env[i]) setenv(env_keys[i], saved_env[i].UTF8String, 1);
    else unsetenv(env_keys[i]);
  }
  script = saved_script;
  settle = saved_settle;
  record_dir = saved_record;
  shot_path = saved_shot;
  down_dragged = saved_down_dragged;
  last_down_dragged = saved_last_down_dragged;
  screens_asleep = saved_asleep;
  window_seen = saved_seen;
  win_active = saved_win_active;
  lat_x = saved_lx;
  lat_y = saved_ly;
  v0.imeActive = saved_ime;
  mb_cb.pointer = saved_ptr;
  the_view = saved_view;
}

@interface MockLatencyDrawable : NSObject
@property(nonatomic) int handlerCalls;
@property(nonatomic, copy) MTLDrawablePresentedHandler lastHandler;
@property(nonatomic) CFTimeInterval presentedTime;
@end

@implementation MockLatencyDrawable
- (void)addPresentedHandler:(MTLDrawablePresentedHandler)block {
  self.handlerCalls++;
  self.lastHandler = block;
}
@end

static void test_mac_latency_atomics_and_bounds(void) {
  int saved_running = atomic_load_explicit(&lat_running, memory_order_acquire);
  int saved_measuring = atomic_load_explicit(&lat_measuring, memory_order_relaxed);
  pthread_mutex_lock(&lat_mu);
  int saved_nfr = lat_nfr;
  int saved_nev = lat_nev;
  int saved_pending0 = lat_pending0;
  double saved_frame_start = lat_frame_start;
  lat_nfr = 0;
  lat_nev = 0;
  lat_pending0 = 0;
  lat_frame_start = -1;
  pthread_mutex_unlock(&lat_mu);

  atomic_store_explicit(&lat_running, 1, memory_order_release);
  atomic_store_explicit(&lat_measuring, 1, memory_order_relaxed);

  // 1. mb_latency_built() with lat_frame_start < 0 falls back to CACurrentMediaTime() (never -1)
  //    and leaves lat_frame_start == -1.
  double t_before = CACurrentMediaTime();
  int f0 = mb_latency_built();
  double t_after = CACurrentMediaTime();
  CHECK(f0 == 0);
  CHECK(lat_nfr == 1);
  CHECK(lat_frames[0].start >= t_before && lat_frames[0].start <= t_after);
  CHECK(lat_frames[0].measured == 1);
  CHECK(lat_frame_start == -1);

  // 2. When lat_frame_begins() sets lat_frame_start >= 0, mb_latency_built() consumes it and resets to -1;
  //    a subsequent synchronous mb_latency_built() without lat_frame_begins() does not reuse the stale timestamp.
  lat_frame_begins();
  double begun = lat_frame_start;
  CHECK(begun > 0);
  int f1 = mb_latency_built();
  CHECK(f1 == 1);
  CHECK(lat_frames[1].start == begun);
  CHECK(lat_frame_start == -1);

  double t_sync_before = CACurrentMediaTime();
  int f2 = mb_latency_built();
  double t_sync_after = CACurrentMediaTime();
  CHECK(f2 == 2);
  CHECK(lat_frames[2].start >= t_sync_before && lat_frames[2].start <= t_sync_after);
  CHECK(lat_frame_start == -1);

  // 3. mb_latency_merged() safely no-ops on out-of-bounds from/to (< 0 or >= lat_nfr).
  pthread_mutex_lock(&lat_mu);
  lat_events[0] = (lat_event){1.0, 1.1, 1.2, f0, 1};
  lat_nev = 1;
  lat_pending0 = 1;
  pthread_mutex_unlock(&lat_mu);

  mb_latency_merged(-1, f1);
  mb_latency_merged(f0, -1);
  mb_latency_merged(lat_nfr, f1);
  mb_latency_merged(f0, lat_nfr);
  mb_latency_merged(LAT_MAX + 10, f1);
  mb_latency_merged(f0, LAT_MAX + 10);
  CHECK(lat_events[0].frame == f0);
  CHECK(lat_frames[f0].measured == 1);

  // Valid merge still transfers events and clears `from`'s measured flag.
  mb_latency_merged(f0, f1);
  CHECK(lat_events[0].frame == f1);
  CHECK(lat_frames[f0].measured == 0);

  // 4. mb_latency_presenting() safely no-ops on out-of-bounds k (< 0 or >= lat_nfr)
  //    and does not attach a presented handler.
  MockLatencyDrawable *mock = [MockLatencyDrawable new];
  mb_latency_presenting((id<CAMetalDrawable>)mock, -1, 1.0, 2.0, 3.0, 4.0);
  mb_latency_presenting((id<CAMetalDrawable>)mock, lat_nfr, 1.0, 2.0, 3.0, 4.0);
  mb_latency_presenting((id<CAMetalDrawable>)mock, LAT_MAX + 5, 1.0, 2.0, 3.0, 4.0);
  CHECK(mock.handlerCalls == 0);

  // Valid k records timestamps and attaches the presented handler.
  mb_latency_presenting((id<CAMetalDrawable>)mock, f1, 10.0, 11.0, 12.0, 13.0);
  CHECK(mock.handlerCalls == 1);
  CHECK(lat_frames[f1].p0 == 10.0 && lat_frames[f1].p1 == 11.0 && lat_frames[f1].p2 == 12.0 && lat_frames[f1].p3 == 13.0);
  CHECK(lat_frames[f1].presented > 0);
  mock.presentedTime = 42.5;
  if (mock.lastHandler) mock.lastHandler((id<MTLDrawable>)mock);
  CHECK(lat_frames[f1].shown == 42.5);
  CHECK(lat_frames[f1].told > 0);

  // Restore all latency harness state so other tests are unaffected.
  pthread_mutex_lock(&lat_mu);
  lat_nfr = saved_nfr;
  lat_nev = saved_nev;
  lat_pending0 = saved_pending0;
  lat_frame_start = saved_frame_start;
  pthread_mutex_unlock(&lat_mu);
  atomic_store_explicit(&lat_measuring, saved_measuring, memory_order_relaxed);
  atomic_store_explicit(&lat_running, saved_running, memory_order_release);
}

// What mb_host_notice_show says on stdout for `title` and `body` (a bare executable: kept, shown by no center).
static NSString *notice_said(NSString *title, NSString *body) {
  fflush(stdout);
  FILE *f = tmpfile();
  if (!f) return @"";
  int saved = dup(fileno(stdout));
  dup2(fileno(f), fileno(stdout));
  mb_host_notice_show(mb_string_from_ns(@""), mb_string_from_ns(@"chat-7"), mb_string_from_ns(title),
                      mb_string_from_ns(body), mb_string_from_ns(@"/o/chat-7"), 0);
  fflush(stdout);
  dup2(saved, fileno(stdout));
  close(saved);
  rewind(f);
  char buf[512];
  size_t n = fread(buf, 1, sizeof buf - 1, f);
  buf[n] = 0;
  fclose(f);
  notice_drop(@"chat-7");
  return [NSString stringWithUTF8String:buf] ?: @"";
}

// What mb_host_reveal_file says on stdout for an existing file `path` (the Finder told nothing: its call swapped out).
static int reveals_asked;
static NSString *reveal_said(NSString *path) {
  Method m = class_getInstanceMethod(NSWorkspace.class, @selector(activateFileViewerSelectingURLs:));
  IMP was = method_setImplementation(m, imp_implementationWithBlock(^(id ws, NSArray *urls) {
                                        (void)ws, (void)urls;
                                        reveals_asked++;
                                      }));
  fflush(stdout);
  FILE *f = tmpfile();
  int saved = dup(fileno(stdout));
  dup2(fileno(f), fileno(stdout));
  int32_t ok = mb_host_reveal_file(mb_string_from_ns(path), 1);
  fflush(stdout);
  dup2(saved, fileno(stdout));
  close(saved);
  method_setImplementation(m, was);
  rewind(f);
  char buf[1024];
  size_t n = fread(buf, 1, sizeof buf - 1, f);
  buf[n] = 0;
  fclose(f);
  CHECK(ok == 1);
  return [NSString stringWithUTF8String:buf] ?: @"";
}

// What the app is and where it keeps its data (apple_app_info.h): an absolute folder's path (never made), the person's languages as
// BCP-47 tags (NSLocale's, each once), WKWebView there, the bundle's version people read ("" for this bare program).
static void test_mac_app_info(void) {
  // (never made by the host: there after only where it was there before)
  NSString *want = [NSSearchPathForDirectoriesInDomains(NSApplicationSupportDirectory, NSUserDomainMask, YES).firstObject
      stringByAppendingPathComponent:(NSBundle.mainBundle.bundleIdentifier.length ? NSBundle.mainBundle.bundleIdentifier
                                                                                   : NSProcessInfo.processInfo.processName)];
  BOOL there_before = [NSFileManager.defaultManager fileExistsAtPath:want];
  char *root = mb_host_data_root();
  CHECK(root != NULL && [want isEqualToString:[NSString stringWithUTF8String:root ?: ""]]);
  CHECK([NSFileManager.defaultManager fileExistsAtPath:want] == there_before);
  CHECK(root != NULL && root[0] == '/');
  if (root) {
    NSString *r = [NSString stringWithUTF8String:root];
    NSString *app = NSBundle.mainBundle.bundleIdentifier.length ? NSBundle.mainBundle.bundleIdentifier
                                                                : NSProcessInfo.processInfo.processName;
    CHECK([r.lastPathComponent isEqualToString:app]);
    CHECK([r.stringByDeletingLastPathComponent.lastPathComponent isEqualToString:@"Application Support"]);
    char *again = mb_host_data_root();
    CHECK(again && strcmp(root, again) == 0);
    free(again);
  }
  free(root);
  CHECK(mb_host_locale_compare("阿", 3, "北", 3, "zh-Hans-CN", 10) == -1);
  CHECK(mb_host_locale_compare("北", 3, "中", 3, "zh-Hans-CN", 10) == -1);
  CHECK(mb_host_locale_compare("apple", 5, "Banana", 6, "en-US", 5) == -1);
  CHECK(mb_host_locale_compare("cherry", 6, "Banana", 6, "en-US", 5) == 1);
  CHECK(mb_host_locale_compare("a\0b", 3, "a\0c", 3, "en-US", 5) == -1);
  CHECK(mb_host_locale_compare(NULL, 0, NULL, 0, NULL, 0) == 0);
  CHECK(mb_host_locale_compare(NULL, 0, "x", 1, NULL, 0) == -1);
  char *langs = mb_host_preferred_languages();
  CHECK(langs != NULL);
  if (langs) {
    char want[MB_LOCALE_LIST_MOST] = "";
    for (NSString *tag in NSLocale.preferredLanguages) mb_locale_list_add(want, sizeof want, tag.UTF8String, strlen(tag.UTF8String));
    CHECK(strcmp(langs, want) == 0);
    CHECK(NSLocale.preferredLanguages.count == 0 || langs[0] != 0);
    CHECK(strstr(langs, "_") == NULL && strstr(langs, "\n\n") == NULL);
  }
  free(langs);
  CHECK(mb_host_web_view_available() == 1);
  char *ver = mb_host_app_version_string();
  id said = [NSBundle.mainBundle objectForInfoDictionaryKey:@"CFBundleShortVersionString"];
  CHECK(ver != NULL && strcmp(ver, [said isKindOfClass:NSString.class] ? [(NSString *)said UTF8String] : "") == 0);
  free(ver);
}

// A file's name is the person's: on the log only in a scripted run, else how long its path is (UTF-16 code units).
static void test_reveal_log_path(void) {
  NSString *path = [NSTemporaryDirectory() stringByAppendingPathComponent:@"Tax return 2026 caf\u00e9.pdf"];
  [@"x" writeToFile:path atomically:YES encoding:NSUTF8StringEncoding error:nil];
  const char *keys[] = {"INVAR_SCRIPT", "INVAR_DRIVE", "INVAR_DRIVE_B64"};
  NSString *saved_env[3];
  for (int i = 0; i < 3; i++) {
    const char *v = getenv(keys[i]);
    saved_env[i] = v ? [NSString stringWithUTF8String:v] : nil;
    unsetenv(keys[i]);
  }
  reveals_asked = 0;
  NSString *said = reveal_said(path);
  NSString *want = [NSString stringWithFormat:@"reveal-file: path=%lu\n", (unsigned long)path.length];
  CHECK([said isEqualToString:want] && ![said containsString:@"Tax"] && reveals_asked == 1);
  if (![said isEqualToString:want]) fprintf(stderr, "  said: %s", said.UTF8String);

  setenv("INVAR_DRIVE", "reveal", 1);
  reveals_asked = 0;
  said = reveal_said(path);
  want = [NSString stringWithFormat:@"reveal-file: %@\n", path];
  CHECK([said isEqualToString:want] && reveals_asked == 0);
  if (![said isEqualToString:want]) fprintf(stderr, "  said: %s", said.UTF8String);

  for (int i = 0; i < 3; i++) {
    if (saved_env[i]) setenv(keys[i], saved_env[i].UTF8String, 1);
    else unsetenv(keys[i]);
  }
  [NSFileManager.defaultManager removeItemAtPath:path error:nil];
}

// A notification's words are the person's: on the log only in a run someone stands for (looked_at_run), else its tag
// and how long its title and body are (UTF-16 code units).
static void test_notice_log_words(void) {
  const char *env_keys[] = {
      "INVAR_DRIVE", "INVAR_DRIVE_B64", "INVAR_BENCH", "INVAR_SHOT_DIR", "INVAR_WIN", "INVAR_RECORD", "INVAR_LATENCY",
      "INVAR_SCRIPT",
  };
  NSString *saved_env[8];
  for (int i = 0; i < 8; i++) {
    const char *v = getenv(env_keys[i]);
    saved_env[i] = v ? [NSString stringWithUTF8String:v] : nil;
    unsetenv(env_keys[i]);
  }
  const char *saved_script = script;
  int saved_settle = settle;
  const char *saved_record = record_dir;
  const char *saved_shot = shot_path;
  script = NULL;
  settle = 0;
  record_dir = NULL;
  shot_path = NULL;
  CHECK(!notice_system());
  NSString *title = @"Lunch at noon?", *body = @"Sam: the usual place, caf\u00e9 by the river \U0001F35C";

  CHECK(looked_at_run() == 0);
  CHECK([notice_content(title, body, @"open", 0).sound isEqual:UNNotificationSound.defaultSound]);
  CHECK(notice_content(title, body, @"open", 1).sound == nil);
  NSString *said = notice_said(title, body);
  CHECK([said isEqualToString:@"NOTICE chat-7\ttitle=14\tbody=42\n"]);
  CHECK(![said containsString:@"Lunch"] && ![said containsString:@"river"]);
  if (![said isEqualToString:@"NOTICE chat-7\ttitle=14\tbody=42\n"]) fprintf(stderr, "  said: %s", said.UTF8String);

  setenv("INVAR_DRIVE", "notice Lunch", 1);
  CHECK(looked_at_run() != 0);
  said = notice_said(title, body);
  NSString *words = @"NOTICE chat-7\tLunch at noon?\tSam: the usual place, caf\u00e9 by the river \U0001F35C\n";
  CHECK([said isEqualToString:words]);
  if (![said isEqualToString:words]) fprintf(stderr, "  said: %s", said.UTF8String);
  unsetenv("INVAR_DRIVE");

  for (int i = 0; i < 8; i++) {
    if (saved_env[i]) setenv(env_keys[i], saved_env[i].UTF8String, 1);
    else unsetenv(env_keys[i]);
  }
  script = saved_script;
  settle = saved_settle;
  record_dir = saved_record;
  shot_path = saved_shot;
}

static void test_desktop_zero_copy_pick(void) {
  char tmpl[] = "/tmp/invar_mac_pick_XXXXXX";
  char *dir = mkdtemp(tmpl);
  CHECK(dir != NULL);
  if (!dir) return;

  NSString *base = @(dir);
  NSString *smallPath = [base stringByAppendingPathComponent:@"hello.txt"];
  NSString *tabPath = [base stringByAppendingPathComponent:@"a\tb.bin"];
  NSString *sparsePath = [base stringByAppendingPathComponent:@"sparse_1_5g.bin"];
  NSString *subDir = [base stringByAppendingPathComponent:@"subdir"];
  NSString *noReadPath = [base stringByAppendingPathComponent:@"secret_000.bin"];
  NSString *missingPath = [base stringByAppendingPathComponent:@"does_not_exist.bin"];

  NSData *smallData = [@"hello-zero-copy" dataUsingEncoding:NSUTF8StringEncoding];
  CHECK([smallData writeToFile:smallPath atomically:YES]);
  NSData *tabData = [@"tab-payload" dataUsingEncoding:NSUTF8StringEncoding];
  CHECK([tabData writeToFile:tabPath atomically:YES]);
  CHECK([[NSFileManager defaultManager] createDirectoryAtPath:subDir withIntermediateDirectories:YES attributes:nil error:nil]);
  CHECK([smallData writeToFile:noReadPath atomically:YES]);
  CHECK(chmod(noReadPath.fileSystemRepresentation, 0000) == 0);

  // Create a 1.5 GiB sparse file (0 disk blocks allocated): proves hold=true never reads into RAM
  // and does NOT reject files > 1 GiB, while hold=false rejects > 1 GiB.
  const off_t sparseSize = (off_t)(1536ULL * 1024ULL * 1024ULL);
  int sfd = open(sparsePath.fileSystemRepresentation, O_CREAT | O_RDWR | O_TRUNC, 0600);
  CHECK(sfd >= 0);
  if (sfd >= 0) {
    CHECK(ftruncate(sfd, sparseSize) == 0);
    close(sfd);
  }

  NSString *canned = [@[ smallPath, tabPath, sparsePath, subDir, noReadPath, missingPath ] componentsJoinedByString:@"|"];
  setenv("INVAR_PICK_FILES", canned.UTF8String, 1);

  // 1. by_path=true (Files=2 | 16 | 32 = 50, and Files=2 | 32 = 34): zero-copy metadata + path via
  //    mb_host_pick_info, 0 bytes read into RAM (even for 1.5 GiB sparse file!).
  int32_t zc_kinds[2] = { 2 + 16 + 32, 2 + 32 };
  for (int k = 0; k < 2; k++) {
    int32_t pid = mb_host_pick_start(zc_kinds[k]);
    CHECK(pid > 0);
    wait_until(^BOOL { return mb_host_pick_state(pid) != 0; }, MB_TEST_WAIT_MOST, "the pick's files read", nil);
    CHECK(mb_host_pick_state(pid) == 1);
    // Note: if running as root, chmod 000 may still be readable; non-root skips noReadPath.
    int expectMin = (geteuid() == 0) ? 4 : 3;
    int cnt = mb_host_pick_count(pid);
    CHECK(cnt == expectMin);
    if (cnt >= 3) {
      NSString *n0 = mb_ns_from_string(mb_host_pick_name(pid, 0));
      NSString *i0 = mb_ns_from_string(mb_host_pick_info(pid, 0));
      moonbit_bytes_t b0 = mb_host_pick_bytes(pid, 0);
      NSString *want0 = [NSString stringWithFormat:@"0\t%lu\t%@", (unsigned long)smallData.length, smallPath];
      CHECK([n0 isEqualToString:@"hello.txt"]);
      CHECK(Moonbit_array_length(b0) == 0);
      CHECK([i0 isEqualToString:want0]);

      NSString *n1 = mb_ns_from_string(mb_host_pick_name(pid, 1));
      NSString *i1 = mb_ns_from_string(mb_host_pick_info(pid, 1));
      moonbit_bytes_t b1 = mb_host_pick_bytes(pid, 1);
      NSString *want1 = [NSString stringWithFormat:@"0\t%lu\t%@", (unsigned long)tabData.length, tabPath];
      CHECK([n1 isEqualToString:@"a\tb.bin"]);
      CHECK(Moonbit_array_length(b1) == 0);
      CHECK([i1 isEqualToString:want1]);

      NSString *n2 = mb_ns_from_string(mb_host_pick_name(pid, 2));
      NSString *i2 = mb_ns_from_string(mb_host_pick_info(pid, 2));
      moonbit_bytes_t b2 = mb_host_pick_bytes(pid, 2);
      NSString *want2 = [NSString stringWithFormat:@"0\t%llu\t%@", (unsigned long long)sparseSize, sparsePath];
      CHECK([n2 isEqualToString:@"sparse_1_5g.bin"]);
      CHECK(Moonbit_array_length(b2) == 0);
      CHECK([i2 isEqualToString:want2]);
    }
    mb_host_pick_end(pid);
    CHECK(mb_host_pick_state(pid) == -1);
  }

  // 2. by_path=false — BOTH hold=true (2+16=18) AND hold=false (2): backward-compatible whole-file
  //    read into bytes, empty pk_info, >1 GiB skipped (protects existing hold=true desktop callers).
  int32_t whole_kinds[2] = { 2 + 16, 2 };
  for (int k = 0; k < 2; k++) {
    int32_t pid2 = mb_host_pick_start(whole_kinds[k]);
    CHECK(pid2 > 0);
    wait_until(^BOOL { return mb_host_pick_state(pid2) != 0; }, MB_TEST_WAIT_MOST, "the pick's files read", nil);
    CHECK(mb_host_pick_state(pid2) == 1);
    int cnt2 = mb_host_pick_count(pid2);
    CHECK(cnt2 == (geteuid() == 0 ? 3 : 2));  // smallPath + tabPath (sparse 1.5 GiB skipped!)
    if (cnt2 >= 1) {
      NSString *i0 = mb_ns_from_string(mb_host_pick_info(pid2, 0));
      moonbit_bytes_t b0 = mb_host_pick_bytes(pid2, 0);
      CHECK(i0.length == 0);
      CHECK(Moonbit_array_length(b0) == (int32_t)smallData.length);
      CHECK(memcmp(b0, smallData.bytes, smallData.length) == 0);
    }
    mb_host_pick_end(pid2);
  }

  // 3. PickKind::Folder (4): ALWAYS returns O(1) directory metadata/path across all flag combinations
  //    (4, 4+16, 4+32, 4+16+32), never reading nested files into RAM and skipping non-dirs/missing paths.
  NSString *nestedFile = [subDir stringByAppendingPathComponent:@"nested.txt"];
  CHECK([@"nested-mac" writeToFile:nestedFile atomically:YES encoding:NSUTF8StringEncoding error:nil]);
  NSString *subDirTrailing = [subDir stringByAppendingString:@"/"];
  NSString *folderCanned = [@[ smallPath, subDirTrailing, missingPath ] componentsJoinedByString:@"|"];
  setenv("INVAR_PICK_FILES", folderCanned.UTF8String, 1);
  int32_t f_kinds[4] = { 4, 4 + 16, 4 + 32, 4 + 16 + 32 };
  for (int k = 0; k < 4; k++) {
    int32_t fpid = mb_host_pick_start(f_kinds[k]);
    CHECK(fpid > 0);
    wait_until(^BOOL { return mb_host_pick_state(fpid) != 0; }, MB_TEST_WAIT_MOST, "the pick's files read", nil);
    CHECK(mb_host_pick_state(fpid) == 1);
    CHECK(mb_host_pick_count(fpid) == 1);
    if (mb_host_pick_count(fpid) == 1) {
      NSString *fn = mb_ns_from_string(mb_host_pick_name(fpid, 0));
      NSString *fi = mb_ns_from_string(mb_host_pick_info(fpid, 0));
      moonbit_bytes_t fb = mb_host_pick_bytes(fpid, 0);
      CHECK([fn isEqualToString:@"subdir"]);
      CHECK(Moonbit_array_length(fb) == 0);
      NSString *wantFi = [NSString stringWithFormat:@"0\t0\t%@", subDir];
      CHECK([fi isEqualToString:wantFi]);
    }
    mb_host_pick_end(fpid);
  }

  unsetenv("INVAR_PICK_FILES");
  chmod(noReadPath.fileSystemRepresentation, 0600);
  [[NSFileManager defaultManager] removeItemAtPath:base error:nil];
}

static const char *g_self_exe_path = NULL;
static NSString *g_exit_delegate_sentinel = nil;

@interface MBTestExitDelegate : MBAppDelegate
@end
@implementation MBTestExitDelegate
- (void)applicationWillTerminate:(NSNotification *)n {
  if (g_exit_delegate_sentinel) {
    [@"delegate\n" writeToFile:g_exit_delegate_sentinel atomically:YES encoding:NSUTF8StringEncoding error:nil];
  }
  [super applicationWillTerminate:n];
}
@end

static int run_exit_child_mode(const char *mode, const char *sentinel_path) {
  @autoreleasepool {
    if (!strcmp(mode, "--child-exit-0-no-runloop")) {
      // Do NOT call [NSApp run]: mb_host_exit(0) must still exit(0) cleanly without hanging.
      mb_host_exit(0);
      return 99;
    }
    [NSApplication sharedApplication];
    [NSApp setActivationPolicy:NSApplicationActivationPolicyProhibited];
    NSString *spath = [NSString stringWithUTF8String:sentinel_path];
    g_exit_delegate_sentinel = [spath stringByAppendingString:@".delegate"];
    MBTestExitDelegate *del = [[MBTestExitDelegate alloc] init];
    [NSApp setDelegate:del];
    [[NSNotificationCenter defaultCenter]
        addObserverForName:NSApplicationWillTerminateNotification
                    object:NSApp
                     queue:nil
                usingBlock:^(NSNotification *n) {
                  (void)n;
                  [@"terminated\n" writeToFile:spath atomically:YES encoding:NSUTF8StringEncoding error:nil];
                }];
    if (!strcmp(mode, "--child-exit-0-panel")) {
      // Open a non-activating MBPanel (simulating tray popover while app is inactive) and quit via mb_host_exit(0).
      MBPanel *p = [[MBPanel alloc]
          initWithContentRect:NSMakeRect(100, 100, 260, 200)
                    styleMask:NSWindowStyleMaskBorderless | NSWindowStyleMaskNonactivatingPanel
                      backing:NSBackingStoreBuffered
                        defer:NO];
      [p orderFrontRegardless];
    }
    dispatch_async(dispatch_get_main_queue(), ^{
      if (!strcmp(mode, "--child-exit-0") || !strcmp(mode, "--child-exit-0-panel")) {
        mb_host_exit(0);
      } else if (!strcmp(mode, "--child-exit-0-bg")) {
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
          mb_host_exit(0);
        });
      } else if (!strcmp(mode, "--child-exit-42")) {
        mb_host_exit(42);
      }
    });
    // Safety watchdog so a broken non-terminating build cannot hang CI.
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(4 * NSEC_PER_SEC)), dispatch_get_main_queue(), ^{
      _exit(98);
    });
    [NSApp run];
    return 97;
  }
}

static int spawn_exit_probe(const char *mode, const char *sentinel_path, int *out_exit_code) {
  if (!g_self_exe_path) return 0;
  unlink(sentinel_path);
  char *argv_c[] = {(char *)g_self_exe_path, (char *)mode, (char *)sentinel_path, NULL};
  pid_t pid = 0;
  int rc = posix_spawn(&pid, g_self_exe_path, NULL, NULL, argv_c, environ);
  if (rc != 0 || pid <= 0) return 0;
  int st = 0;
  pid_t w = waitpid(pid, &st, 0);
  if (w != pid || !WIFEXITED(st)) return 0;
  *out_exit_code = WEXITSTATUS(st);
  return 1;
}

static void test_mac_host_exit_lifecycle(void) {
  char tmpl[] = "/tmp/invar_mac_exit_test_XXXXXX";
  char *dir = mkdtemp(tmpl);
  CHECK(dir != NULL);
  if (!dir) return;

  char p0[512], p1[512], p2[512], p3[512], p4[512];
  char d0[540], d1[540], d2[540], d3[540];
  snprintf(p0, sizeof p0, "%s/exit0.txt", dir);
  snprintf(p1, sizeof p1, "%s/exit0_bg.txt", dir);
  snprintf(p2, sizeof p2, "%s/exit0_panel.txt", dir);
  snprintf(p3, sizeof p3, "%s/exit42.txt", dir);
  snprintf(p4, sizeof p4, "%s/exit0_norun.txt", dir);
  snprintf(d0, sizeof d0, "%s.delegate", p0);
  snprintf(d1, sizeof d1, "%s.delegate", p1);
  snprintf(d2, sizeof d2, "%s.delegate", p2);
  snprintf(d3, sizeof d3, "%s.delegate", p3);

  int ec = -1;
  // 1. Main-thread mb_host_exit(0) during [NSApp run] invokes [NSApp terminate:nil] -> MBAppDelegate applicationWillTerminate:.
  CHECK(spawn_exit_probe("--child-exit-0", p0, &ec) && ec == 0);
  CHECK(access(p0, F_OK) == 0 && access(d0, F_OK) == 0);

  // 2. Background-thread mb_host_exit(0) dispatches safely to main thread and triggers applicationWillTerminate:.
  CHECK(spawn_exit_probe("--child-exit-0-bg", p1, &ec) && ec == 0);
  CHECK(access(p1, F_OK) == 0 && access(d1, F_OK) == 0);

  // 3. Inactive non-activating MBPanel open -> mb_host_exit(0) triggers applicationWillTerminate: and exits 0.
  CHECK(spawn_exit_probe("--child-exit-0-panel", p2, &ec) && ec == 0);
  CHECK(access(p2, F_OK) == 0 && access(d2, F_OK) == 0);

  // 4. Non-zero mb_host_exit(42) bypasses [NSApp terminate:nil] and exits immediately with code 42.
  CHECK(spawn_exit_probe("--child-exit-42", p3, &ec) && ec == 42);
  CHECK(access(p3, F_OK) != 0 && access(d3, F_OK) != 0);

  // 5. Headless / pre-runloop mb_host_exit(0) (isRunning == NO) exits 0 cleanly without hanging.
  CHECK(spawn_exit_probe("--child-exit-0-no-runloop", p4, &ec) && ec == 0);

  unlink(p0);
  unlink(p1);
  unlink(p2);
  unlink(p3);
  unlink(p4);
  unlink(d0);
  unlink(d1);
  unlink(d2);
  unlink(d3);
  rmdir(dir);
}

static int non_mod_key_cb_calls;
static int32_t non_mod_key_cb_last_code;
static int32_t non_mod_key_cb_last_mods;
static int32_t non_mod_key_cb_observed_held;
static int non_mod_text_cb_calls;

static void non_mod_test_key_cb(int32_t wid, int32_t code, int32_t mods) {
  (void)wid;
  non_mod_key_cb_calls++;
  non_mod_key_cb_last_code = code;
  non_mod_key_cb_last_mods = mods;
  non_mod_key_cb_observed_held = mb_host_non_mod_keys_held();
}

static void non_mod_test_text_cb(int32_t wid, int32_t kind, moonbit_string_t s, int32_t a, int32_t b) {
  (void)wid; (void)kind; (void)s; (void)a; (void)b;
  non_mod_text_cb_calls++;
}

static void test_promotion_frame_rate_range(MBView *v0) {
  // 1. Pure range mapping: >60 Hz active always lifts minimum to 0.85 * top (floored at max(61, top - 1)) regardless
  //    of fixed vs VRR refresh intervals; Low Power Mode keeps (30, 60, 60); <=60 Hz keeps default; paced keeps
  //    (p, p, p).
#define RANGE_IS(r, lo, hi, pref) \
  (fabsf((r).minimum - (lo)) < 1e-4f && (r).maximum == (hi) && (r).preferred == (pref))
#define RANGE_DEFAULT(r) \
  ((r).minimum == CAFrameRateRangeDefault.minimum && (r).maximum == CAFrameRateRangeDefault.maximum && \
   (r).preferred == CAFrameRateRangeDefault.preferred)
#define CHECK_ACTIVE_HIGH_HZ(hz, exp_lo)                                                                    \
  do {                                                                                                      \
    CAFrameRateRange _r = mb_mac_desired_frame_rate_range(0.0, (hz), 0);                                    \
    float _top = (float)(hz);                                                                               \
    CHECK(RANGE_IS(_r, (exp_lo), _top, _top));                                                              \
    CHECK(_r.minimum > 60.0f && _r.minimum > _top / 2.0f && _r.minimum < _top * 0.99f);                    \
  } while (0)
  CHECK_ACTIVE_HIGH_HZ(65, 64.0f);
  CHECK_ACTIVE_HIGH_HZ(75, 63.75f);
  CHECK_ACTIVE_HIGH_HZ(120, 102.0f);
  CHECK_ACTIVE_HIGH_HZ(144, 122.4f);
  CHECK_ACTIVE_HIGH_HZ(180, 153.0f);
  CHECK_ACTIVE_HIGH_HZ(240, 204.0f);
  CHECK(RANGE_IS(mb_mac_desired_frame_rate_range(0.0, 65, 1), 30.0f, 60.0f, 60.0f));
  CHECK(RANGE_IS(mb_mac_desired_frame_rate_range(0.0, 75, 1), 30.0f, 60.0f, 60.0f));
  CHECK(RANGE_IS(mb_mac_desired_frame_rate_range(0.0, 120, 1), 30.0f, 60.0f, 60.0f));
  CHECK(RANGE_IS(mb_mac_desired_frame_rate_range(0.0, 144, 1), 30.0f, 60.0f, 60.0f));
  CHECK(RANGE_IS(mb_mac_desired_frame_rate_range(0.0, 180, 1), 30.0f, 60.0f, 60.0f));
  CHECK(RANGE_IS(mb_mac_desired_frame_rate_range(0.0, 240, 1), 30.0f, 60.0f, 60.0f));
  CHECK(RANGE_DEFAULT(mb_mac_desired_frame_rate_range(0.0, 60, 0)));
  CHECK(RANGE_DEFAULT(mb_mac_desired_frame_rate_range(0.0, 60, 1)));
  CHECK(RANGE_DEFAULT(mb_mac_desired_frame_rate_range(0.0, 0, 0)));
  CHECK(RANGE_DEFAULT(mb_mac_desired_frame_rate_range(0.0, 0, 1)));
  CHECK(RANGE_IS(mb_mac_desired_frame_rate_range(30.0, 120, 0), 30.0f, 30.0f, 30.0f));
  CHECK(RANGE_IS(mb_mac_desired_frame_rate_range(30.0, 120, 1), 30.0f, 30.0f, 30.0f));
  CHECK(RANGE_IS(mb_mac_desired_frame_rate_range(30.0, 180, 0), 30.0f, 30.0f, 30.0f));
  CHECK(RANGE_IS(mb_mac_desired_frame_rate_range(10.0, 120, 0), 10.0f, 10.0f, 10.0f));
  CHECK(RANGE_IS(mb_mac_desired_frame_rate_range(10.0, 180, 1), 10.0f, 10.0f, 10.0f));

  // 2. Per-view apply_link_rate updates EVERY window's link when its pacedHz changes (regression for old global link_hz
  //    that updated only the first view to tick and left secondary views stuck on the previous range).
  MBFallbackLinkProbe *probe = [MBFallbackLinkProbe new];
  double saved_paced = v0.pacedHz;
  id<MBDisplayLink> saved_link = v0.link;
  double saved_ap = v0.linkAppliedPacedHz;
  NSInteger saved_am = v0.linkAppliedMaxHz;
  NSInteger saved_ar = v0.linkAppliedRawMaxHz;
  int saved_alp = v0.linkAppliedLowPower;
  NSInteger saved_cm = v0.cachedScreenMaxHz;
  NSInteger saved_cr = v0.cachedRawScreenMaxHz;
  int saved_clp = v0.cachedLowPower;
  MBView *v1 = [[MBView alloc] initWithFrame:NSMakeRect(0, 0, 100, 100)];
  id<MBDisplayLink> link0 = [[MBFallbackDisplayLink alloc] initWithView:v0 target:probe selector:@selector(onTick:)];
  id<MBDisplayLink> link1 = [[MBFallbackDisplayLink alloc] initWithView:v1 target:probe selector:@selector(onTick:)];
  v0.link = link0;
  v1.link = link1;
  v0.linkAppliedPacedHz = -1.0;
  v0.linkAppliedMaxHz = -1;
  v0.linkAppliedRawMaxHz = -1;
  v0.linkAppliedLowPower = -1;
  v1.linkAppliedPacedHz = -1.0;
  v1.linkAppliedMaxHz = -1;
  v1.linkAppliedRawMaxHz = -1;
  v1.linkAppliedLowPower = -1;
  v0.pacedHz = v1.pacedHz = 24.0;
  apply_link_rate(v0);
  apply_link_rate(v1);
  CHECK(link0.preferredFrameRateRange.preferred == 24.0f && v0.linkAppliedPacedHz == 24.0);
  CHECK(link1.preferredFrameRateRange.preferred == 24.0f && v1.linkAppliedPacedHz == 24.0);
  v0.pacedHz = v1.pacedHz = 0.0;
  apply_link_rate(v0);
  apply_link_rate(v1);
  NSScreen *s0 = v0.window.screen ?: NSScreen.mainScreen;
  NSScreen *s1 = v1.window.screen ?: NSScreen.mainScreen;
  CAFrameRateRange exp0 =
      mb_mac_desired_frame_rate_range(0.0, s0 ? s0.maximumFramesPerSecond : 0, MB_MAC_LOW_POWER_MODE());
  CAFrameRateRange exp1 =
      mb_mac_desired_frame_rate_range(0.0, s1 ? s1.maximumFramesPerSecond : 0, MB_MAC_LOW_POWER_MODE());
  CHECK(link0.preferredFrameRateRange.minimum == exp0.minimum &&
        link0.preferredFrameRateRange.maximum == exp0.maximum &&
        link0.preferredFrameRateRange.preferred == exp0.preferred);
  CHECK(link1.preferredFrameRateRange.minimum == exp1.minimum &&
        link1.preferredFrameRateRange.maximum == exp1.maximum &&
        link1.preferredFrameRateRange.preferred == exp1.preferred);

  // 2b. Switching cached screen Hz across 120 / 180 / 60 / 144 updates preferredFrameRateRange, and
  //     invalidate_screen_max_hz_for_window clears all three cached rate fields.
  v0.pacedHz = 0.0;
  v0.cachedScreenMaxHz = 120;
  v0.cachedRawScreenMaxHz = 120;
  v0.cachedLowPower = 0;
  v0.linkAppliedPacedHz = -1.0;
  v0.linkAppliedMaxHz = -1;
  v0.linkAppliedRawMaxHz = -1;
  v0.linkAppliedLowPower = -1;
  apply_link_rate(v0);
  CHECK(RANGE_IS(link0.preferredFrameRateRange, 102.0f, 120.0f, 120.0f));
  v0.cachedScreenMaxHz = 180;
  v0.cachedRawScreenMaxHz = 180;
  apply_link_rate(v0);
  CHECK(RANGE_IS(link0.preferredFrameRateRange, 153.0f, 180.0f, 180.0f));
  v0.cachedScreenMaxHz = 60;
  v0.cachedRawScreenMaxHz = 60;
  apply_link_rate(v0);
  CHECK(RANGE_DEFAULT(link0.preferredFrameRateRange));
  v0.cachedScreenMaxHz = 144;
  v0.cachedRawScreenMaxHz = 144;
  apply_link_rate(v0);
  CHECK(RANGE_IS(link0.preferredFrameRateRange, 122.4f, 144.0f, 144.0f));
  invalidate_screen_max_hz_for_window(v0.window);
  CHECK(v0.cachedScreenMaxHz == -1 && v0.cachedRawScreenMaxHz == -1 && v0.cachedLowPower == -1);
  v0.cachedScreenMaxHz = 180;
  v0.cachedRawScreenMaxHz = 180;
  v0.cachedLowPower = 0;
  invalidate_screen_max_hz_for_window(nil);
  CHECK(v0.cachedScreenMaxHz == -1 && v0.cachedRawScreenMaxHz == -1 && v0.cachedLowPower == -1);
#undef CHECK_ACTIVE_HIGH_HZ
#undef RANGE_IS
#undef RANGE_DEFAULT

  [link0 invalidate];
  [link1 invalidate];
  v1.link = nil;
  v0.link = saved_link;
  v0.linkAppliedPacedHz = saved_ap;
  v0.linkAppliedMaxHz = saved_am;
  v0.linkAppliedRawMaxHz = saved_ar;
  v0.linkAppliedLowPower = saved_alp;
  v0.cachedScreenMaxHz = saved_cm;
  v0.cachedRawScreenMaxHz = saved_cr;
  v0.cachedLowPower = saved_clp;

  // 3. Real rebind_all_links() recreates the view's link, applies the current rate range immediately before
  //    adding to the run loop, and keeps idle views paused (0 FPS).
  BOOL saved_want = v0.wantFrame;
  int saved_wake_for = wake_for;
  v0.wantFrame = NO;
  wake_for = -1;
  v0.pacedHz = 24.0;
  rebind_all_links();
  CHECK(v0.link != nil);
  CHECK(v0.link.preferredFrameRateRange.preferred == 24.0f);
  CHECK(v0.linkAppliedPacedHz == 24.0);
  CHECK(v0.link.paused == YES);
  v0.pacedHz = 0.0;
  rebind_all_links();
  CHECK(v0.link != nil);
  CHECK(v0.link.preferredFrameRateRange.minimum == exp0.minimum &&
        v0.link.preferredFrameRateRange.maximum == exp0.maximum &&
        v0.link.preferredFrameRateRange.preferred == exp0.preferred);
  CHECK(v0.linkAppliedPacedHz == 0.0);
  CHECK(v0.link.paused == YES);
  v0.wantFrame = saved_want;
  wake_for = saved_wake_for;
  v0.pacedHz = saved_paced;
  rebind_all_links();
}

static void test_mac_non_mod_keys_held(MBView *v0, MBWinSlot *s0) {
  mb_key_fn saved_key = mb_cb.key;
  mb_key_fn saved_app_key = app_cb.key;
  mb_text_fn saved_text = mb_cb.text;
  BOOL saved_ime = v0.imeActive;
  NSUInteger saved_marked = v0.markedLen;
  int saved_hidden = window_hidden;

  mb_cb.key = non_mod_test_key_cb;
  app_cb.key = non_mod_test_key_cb;
  mb_cb.text = non_mod_test_text_cb;
  mb_non_mod_keys_clear(&s0->physNonModKeys);
  mb_non_mod_keys_clear(&mac_orphan_non_mod_keys);

  NSWindow *w0 = s0.win;
  v0.imeActive = YES;
  v0.markedLen = 0;
  CHECK(mb_host_non_mod_keys_held() == 0);

  // Sequence 1: Focused text field — hold 'A' (kVK_ANSI_A == 0, consumed by interpretKeyEvents:/insertText:),
  // auto-repeat 'A', tap+release Shift (flagsChanged:), then release 'A'.
  non_mod_key_cb_calls = 0;
  non_mod_text_cb_calls = 0;
  NSEvent *e_a_dn = [NSEvent keyEventWithType:NSEventTypeKeyDown
                                     location:NSZeroPoint
                                modifierFlags:0
                                    timestamp:10.01
                                 windowNumber:w0.windowNumber
                                      context:nil
                                   characters:@"a"
                  charactersIgnoringModifiers:@"a"
                                    isARepeat:NO
                                      keyCode:0];
  NSEvent *e_a_rep = [NSEvent keyEventWithType:NSEventTypeKeyDown
                                      location:NSZeroPoint
                                 modifierFlags:0
                                     timestamp:10.02
                                  windowNumber:w0.windowNumber
                                       context:nil
                                    characters:@"a"
                   charactersIgnoringModifiers:@"a"
                                     isARepeat:YES
                                       keyCode:0];
  NSEvent *e_shift_dn = [NSEvent keyEventWithType:NSEventTypeFlagsChanged
                                         location:NSZeroPoint
                                    modifierFlags:NSEventModifierFlagShift
                                        timestamp:10.03
                                     windowNumber:w0.windowNumber
                                          context:nil
                                       characters:@""
                      charactersIgnoringModifiers:@""
                                        isARepeat:NO
                                          keyCode:56];
  NSEvent *e_shift_up = [NSEvent keyEventWithType:NSEventTypeFlagsChanged
                                         location:NSZeroPoint
                                    modifierFlags:0
                                        timestamp:10.04
                                     windowNumber:w0.windowNumber
                                          context:nil
                                       characters:@""
                      charactersIgnoringModifiers:@""
                                        isARepeat:NO
                                          keyCode:56];
  NSEvent *e_a_up = [NSEvent keyEventWithType:NSEventTypeKeyUp
                                     location:NSZeroPoint
                                modifierFlags:0
                                    timestamp:10.05
                                 windowNumber:w0.windowNumber
                                      context:nil
                                   characters:@"a"
                  charactersIgnoringModifiers:@"a"
                                    isARepeat:NO
                                      keyCode:0];

  [v0 keyDown:e_a_dn];
  CHECK(non_mod_key_cb_calls == 0);  // 'A' consumed by IME text input, not emitted as logical key
  CHECK(mb_host_non_mod_keys_held() == 1);
  [v0 keyDown:e_a_rep];
  CHECK(mb_host_non_mod_keys_held() == 1);  // auto-repeat deduplicated
  [v0 flagsChanged:e_shift_dn];
  CHECK(non_mod_key_cb_calls == 1 && non_mod_key_cb_last_code == 0 && non_mod_key_cb_last_mods == 1);
  CHECK(non_mod_key_cb_observed_held == 1);  // Shift tap while 'A' is held sees 1
  [v0 flagsChanged:e_shift_up];
  CHECK(non_mod_key_cb_calls == 2 && non_mod_key_cb_last_code == 0 && non_mod_key_cb_last_mods == 0);
  CHECK(non_mod_key_cb_observed_held == 1);  // Shift release while 'A' is still held sees 1
  [v0 keyUp:e_a_up];
  CHECK(mb_host_non_mod_keys_held() == 0);

  // Sequence 2: Focused text field — press+release 'A', then standalone Shift tap+release.
  NSEvent *e_a_dn2 = [NSEvent keyEventWithType:NSEventTypeKeyDown
                                      location:NSZeroPoint
                                 modifierFlags:0
                                     timestamp:10.10
                                  windowNumber:w0.windowNumber
                                       context:nil
                                    characters:@"a"
                   charactersIgnoringModifiers:@"a"
                                     isARepeat:NO
                                       keyCode:0];
  NSEvent *e_a_up2 = [NSEvent keyEventWithType:NSEventTypeKeyUp
                                      location:NSZeroPoint
                                 modifierFlags:0
                                     timestamp:10.11
                                  windowNumber:w0.windowNumber
                                       context:nil
                                    characters:@"a"
                   charactersIgnoringModifiers:@"a"
                                     isARepeat:NO
                                       keyCode:0];
  [v0 keyDown:e_a_dn2];
  CHECK(mb_host_non_mod_keys_held() == 1);
  [v0 keyUp:e_a_up2];
  CHECK(mb_host_non_mod_keys_held() == 0);
  [v0 flagsChanged:e_shift_dn];
  CHECK(non_mod_key_cb_observed_held == 0);  // Standalone Shift tap sees 0
  [v0 flagsChanged:e_shift_up];
  CHECK(non_mod_key_cb_observed_held == 0);

  // Multi-key chord ('A' + 'B') and out-of-order release.
  NSEvent *e_b_dn = [NSEvent keyEventWithType:NSEventTypeKeyDown
                                     location:NSZeroPoint
                                modifierFlags:0
                                    timestamp:10.20
                                 windowNumber:w0.windowNumber
                                      context:nil
                                   characters:@"b"
                  charactersIgnoringModifiers:@"b"
                                    isARepeat:NO
                                      keyCode:11];
  NSEvent *e_b_up = [NSEvent keyEventWithType:NSEventTypeKeyUp
                                     location:NSZeroPoint
                                modifierFlags:0
                                    timestamp:10.21
                                 windowNumber:w0.windowNumber
                                      context:nil
                                   characters:@"b"
                  charactersIgnoringModifiers:@"b"
                                    isARepeat:NO
                                      keyCode:11];
  [v0 keyDown:e_a_dn];
  [v0 keyDown:e_b_dn];
  CHECK(mb_host_non_mod_keys_held() == 2);
  NSEvent *e_a_up3 = [NSEvent keyEventWithType:NSEventTypeKeyUp
                                      location:NSZeroPoint
                                 modifierFlags:0
                                     timestamp:10.22
                                  windowNumber:w0.windowNumber
                                       context:nil
                                    characters:@"a"
                   charactersIgnoringModifiers:@"a"
                                     isARepeat:NO
                                       keyCode:0];
  [v0 keyUp:e_a_up3];
  CHECK(mb_host_non_mod_keys_held() == 1);
  [v0 keyUp:e_b_up];
  CHECK(mb_host_non_mod_keys_held() == 0);

  // Synthetic modifier keyDown is ignored (neither held count nor down_seq advances).
  int32_t seq_before_mod = mb_host_non_mod_key_down_seq();
  NSEvent *e_mod_dn = [NSEvent keyEventWithType:NSEventTypeKeyDown
                                       location:NSZeroPoint
                                  modifierFlags:NSEventModifierFlagShift
                                      timestamp:10.25
                                   windowNumber:w0.windowNumber
                                        context:nil
                                     characters:@""
                    charactersIgnoringModifiers:@""
                                      isARepeat:NO
                                        keyCode:56];
  [v0 keyDown:e_mod_dn];
  CHECK(mb_host_non_mod_keys_held() == 0);
  CHECK(mb_host_non_mod_key_down_seq() == seq_before_mod);

  // Empty-clipboard Cmd+V chord entirely inside Cmd hold:
  // Cmd down -> performKeyEquivalent:(Cmd+V) -> V up -> Cmd up.
  // Even when paste_from emits no key/text callback and non_mod_keys_held() returns to 0 before Cmd up,
  // non_mod_key_down_seq() advances by exactly +1 (not +2) so modifier-tap detection rejects the chord.
  int clip = pasteboard_lock();  // (apple_webview_test copies and pastes too, at the same time)
  CHECK(clip >= 0);
  if (clip >= 0) {
    NSPasteboard *pb = [NSPasteboard generalPasteboard];
    NSString *saved_pb_str = [pb stringForType:NSPasteboardTypeString];
    [pb clearContents];
    [w0 makeKeyAndOrderFront:nil];
    [w0 makeFirstResponder:v0];

    NSEvent *e_cmd_dn = [NSEvent keyEventWithType:NSEventTypeFlagsChanged
                                         location:NSZeroPoint
                                    modifierFlags:NSEventModifierFlagCommand
                                        timestamp:10.26
                                     windowNumber:w0.windowNumber
                                          context:nil
                                       characters:@""
                      charactersIgnoringModifiers:@""
                                        isARepeat:NO
                                          keyCode:55];
    NSEvent *e_cmd_v_dn = [NSEvent keyEventWithType:NSEventTypeKeyDown
                                           location:NSZeroPoint
                                      modifierFlags:NSEventModifierFlagCommand
                                          timestamp:10.27
                                       windowNumber:w0.windowNumber
                                            context:nil
                                         characters:@"v"
                        charactersIgnoringModifiers:@"v"
                                          isARepeat:NO
                                            keyCode:9];
    NSEvent *e_cmd_v_up = [NSEvent keyEventWithType:NSEventTypeKeyUp
                                           location:NSZeroPoint
                                      modifierFlags:NSEventModifierFlagCommand
                                          timestamp:10.28
                                       windowNumber:w0.windowNumber
                                            context:nil
                                         characters:@"v"
                        charactersIgnoringModifiers:@"v"
                                          isARepeat:NO
                                            keyCode:9];
    NSEvent *e_cmd_up = [NSEvent keyEventWithType:NSEventTypeFlagsChanged
                                         location:NSZeroPoint
                                    modifierFlags:0
                                        timestamp:10.29
                                     windowNumber:w0.windowNumber
                                          context:nil
                                       characters:@""
                      charactersIgnoringModifiers:@""
                                        isARepeat:NO
                                          keyCode:55];
    [v0 flagsChanged:e_cmd_dn];
    int32_t seq_at_cmd_dn = mb_host_non_mod_key_down_seq();
    CHECK(mb_host_non_mod_keys_held() == 0);
    int key_calls_before_v = non_mod_key_cb_calls;
    int text_calls_before_v = non_mod_text_cb_calls;
    BOOL handled = [v0 performKeyEquivalent:e_cmd_v_dn];
    CHECK(handled == YES);
    CHECK(non_mod_key_cb_calls == key_calls_before_v);    // empty clipboard: no key callback
    CHECK(non_mod_text_cb_calls == text_calls_before_v);  // empty clipboard: no text callback
    CHECK(mb_host_non_mod_keys_held() == 1);
    CHECK(mb_host_non_mod_key_down_seq() == seq_at_cmd_dn + 1);  // exact +1, no double bump
    [v0 keyUp:e_cmd_v_up];
    CHECK(mb_host_non_mod_keys_held() == 0);
    CHECK(mb_host_non_mod_key_down_seq() == seq_at_cmd_dn + 1);  // never decrements on keyUp
    [v0 flagsChanged:e_cmd_up];
    CHECK(mb_host_non_mod_keys_held() == 0);
    CHECK(mb_host_non_mod_key_down_seq() != seq_at_cmd_dn);      // chord detected at Cmd release

    // Standalone Cmd tap with no intervening non-modifier key keeps down_seq unchanged.
    [v0 flagsChanged:e_cmd_dn];
    int32_t seq_standalone = mb_host_non_mod_key_down_seq();
    [v0 flagsChanged:e_cmd_up];
    CHECK(mb_host_non_mod_keys_held() == 0);
    CHECK(mb_host_non_mod_key_down_seq() == seq_standalone);

    // Embedded host-routed Cmd shortcut returning NO from performKeyEquivalent: still advances down_seq by +1.
    BOOL saved_embed = embed_mode;
    embed_mode = YES;
    NSEvent *e_cmd_t_dn = [NSEvent keyEventWithType:NSEventTypeKeyDown
                                           location:NSZeroPoint
                                      modifierFlags:NSEventModifierFlagCommand
                                          timestamp:10.295
                                       windowNumber:w0.windowNumber
                                            context:nil
                                         characters:@"t"
                        charactersIgnoringModifiers:@"t"
                                          isARepeat:NO
                                            keyCode:17];
    int32_t seq_before_embed_t = mb_host_non_mod_key_down_seq();
    CHECK([v0 performKeyEquivalent:e_cmd_t_dn] == NO);
    CHECK(mb_host_non_mod_key_down_seq() == seq_before_embed_t + 1);
    embed_mode = saved_embed;

    if (saved_pb_str) {
      [pb clearContents];
      [pb setString:saved_pb_str forType:NSPasteboardTypeString];
    }
    pasteboard_unlock(clip);
  }

  // Focus loss (window_modifiers active=NO) clears stuck physical held keys without resetting down_seq.
  int32_t seq_before_blur = mb_host_non_mod_key_down_seq();
  [v0 keyDown:e_a_dn];
  CHECK(mb_host_non_mod_keys_held() == 1);
  CHECK(mb_host_non_mod_key_down_seq() == seq_before_blur + 1);
  window_modifiers(0, NO);
  CHECK(mb_host_non_mod_keys_held() == 0);
  CHECK(mb_host_non_mod_key_down_seq() == seq_before_blur + 1);

  // Programmatic window hide clears stuck physical held keys without resetting down_seq.
  int32_t seq_before_hide = mb_host_non_mod_key_down_seq();
  [v0 keyDown:e_a_dn];
  CHECK(mb_host_non_mod_keys_held() == 1);
  mb_host_window_hide();
  CHECK(mb_host_non_mod_keys_held() == 0);
  CHECK(mb_host_non_mod_key_down_seq() == seq_before_hide + 1);
  window_hidden = saved_hidden;

  // Orphan MBView without a win_slots entry tracks keyDown/keyUp safely.
  MBView *orphan = [[MBView alloc] initWithFrame:NSMakeRect(0, 0, 100, 100)];
  orphan.wid = 999;
  orphan.imeActive = YES;
  NSEvent *e_o_dn = [NSEvent keyEventWithType:NSEventTypeKeyDown
                                     location:NSZeroPoint
                                modifierFlags:0
                                    timestamp:10.30
                                 windowNumber:0
                                      context:nil
                                   characters:@"x"
                  charactersIgnoringModifiers:@"x"
                                    isARepeat:NO
                                      keyCode:7];
  NSEvent *e_o_up = [NSEvent keyEventWithType:NSEventTypeKeyUp
                                     location:NSZeroPoint
                                modifierFlags:0
                                    timestamp:10.31
                                 windowNumber:0
                                      context:nil
                                   characters:@"x"
                  charactersIgnoringModifiers:@"x"
                                    isARepeat:NO
                                      keyCode:7];
  [orphan keyDown:e_o_dn];
  CHECK(mb_host_non_mod_keys_held() == 1);
  [orphan keyUp:e_o_up];
  CHECK(mb_host_non_mod_keys_held() == 0);

  v0.imeActive = saved_ime;
  v0.markedLen = saved_marked;
  mb_cb.key = saved_key;
  app_cb.key = saved_app_key;
  mb_cb.text = saved_text;
}

static int nav_ptr_events;
static int nav_ptr_move_count;
static int nav_ptr_leave_count;
static int nav_ptr_last_kind;
static double nav_ptr_last_x, nav_ptr_last_y;

@interface MBFakeTrackingEvent : NSObject
@property(nonatomic) NSEventType type;
@property(nonatomic) NSPoint locationInWindow;
@property(nonatomic, strong) NSTrackingArea *trackingArea;
@end
@implementation MBFakeTrackingEvent
@end

static void nav_test_pointer_cb(int32_t wid, int32_t kind, double x, double y, int32_t button) {
  (void)wid, (void)button;
  nav_ptr_events++;
  nav_ptr_last_kind = kind;
  nav_ptr_last_x = x;
  nav_ptr_last_y = y;
  if (kind == 1) {
    nav_ptr_move_count++;
  } else if (kind == 7) {
    nav_ptr_leave_count++;
    // Simulate pointer_left resetting canvas cursor to arrow during kind==7.
    mb_host_set_cursor(0);
  }
}

// An event of a window beside the first that comes after it closed (a key's release, the pointer's, a click, the
// modifiers' change, the focus leaving it) is handed to the app as no window: never as the first's, which is the window
// in place once the closed one's slot is gone (late_event.h). What it held goes with it: the physical keys counted
// are the open windows' only.
static int late_calls, late_calls_first;
static void late_rec(void) {
  late_calls++;
  if (win_active == 0) late_calls_first++;
}
static void late_pointer(int32_t wid, int32_t k, double x, double y, int32_t b) { (void)wid, (void)k, (void)x, (void)y, (void)b; late_rec(); }
static void late_wheel(int32_t wid, double x, double y, double dx, double dy, int32_t ph) {
  (void)wid, (void)x, (void)y, (void)dx, (void)dy, (void)ph;
  late_rec();
}
static void late_key(int32_t wid, int32_t c, int32_t m) { (void)wid, (void)c, (void)m; late_rec(); }
static void late_text(int32_t wid, int32_t k, moonbit_string_t s, int32_t a, int32_t b) { (void)wid, (void)k, (void)s, (void)a, (void)b; late_rec(); }

static NSEvent *late_key_event(NSEventType t, NSWindow *w, NSString *ch, unsigned short code, NSEventModifierFlags f,
                               double ts) {
  return [NSEvent keyEventWithType:t
                          location:NSZeroPoint
                     modifierFlags:f
                         timestamp:ts
                      windowNumber:w.windowNumber
                           context:nil
                        characters:ch
       charactersIgnoringModifiers:ch
                         isARepeat:NO
                           keyCode:code];
}
static NSEvent *late_mouse_event(NSEventType t, NSWindow *w, double ts) {
  return [NSEvent mouseEventWithType:t
                            location:NSMakePoint(40, 40)
                       modifierFlags:0
                           timestamp:ts
                        windowNumber:w.windowNumber
                             context:nil
                         eventNumber:0
                          clickCount:1
                            pressure:t == NSEventTypeLeftMouseDown ? 1.0f : 0.0f];
}

static void test_mac_late_events_of_closed_window(void) {
  mb_callbacks saved_mb = mb_cb, saved_app = app_cb;
  int saved_active = win_active;
  mb_cb = (mb_callbacks){saved_mb.frame, win_pointer, win_wheel, win_key, win_text};
  app_cb = (mb_callbacks){saved_app.frame, late_pointer, late_wheel, late_key, late_text};
  win_use(0);
  // (a window of the run beside the first, wid 7, and another, wid 8, so the run goes on as 7 closes)
  NSRect r = NSMakeRect(0, 0, 200, 160);
  NSWindow *w1 = [[MBWindow alloc] initWithContentRect:r
                                             styleMask:NSWindowStyleMaskTitled | NSWindowStyleMaskClosable
                                               backing:NSBackingStoreBuffered
                                                 defer:NO];
  NSView *box1 = [[NSView alloc] initWithFrame:r];
  box1.wantsLayer = YES;
  MBView *v1 = [[MBView alloc] initWithFrame:r];
  v1.wid = 7;
  v1.imeActive = NO;
  [box1 addSubview:v1];
  w1.contentView = box1;
  MBWinSlot *s1 = [MBWinSlot new];
  s1.wid = 7;
  s1.win = w1;
  s1.box = box1;
  s1.view = v1;
  s1.a11yNodes = [NSMutableDictionary new];
  s1.a11yElements = [NSMutableDictionary new];
  win_slot_set(7, s1);
  MBWinSlot *s2 = [MBWinSlot new];
  s2.wid = 8;
  s2.win = [[MBWindow alloc] initWithContentRect:r styleMask:NSWindowStyleMaskTitled backing:NSBackingStoreBuffered defer:YES];
  win_slot_set(8, s2);
  mb_non_mod_keys_clear(&mac_orphan_non_mod_keys);

  // (open: a key and a press handed to the app as window 7, the key counted held)
  late_calls = late_calls_first = 0;
  [v1 keyDown:late_key_event(NSEventTypeKeyDown, w1, @"a", 0, 0, 20.01)];
  [v1 flagsChanged:late_key_event(NSEventTypeFlagsChanged, w1, @"", 56, NSEventModifierFlagShift, 20.02)];
  [v1 mouseDown:late_mouse_event(NSEventTypeLeftMouseDown, w1, 20.03)];
  CHECK(late_calls > 0 && late_calls_first == 0);
  CHECK(mb_host_non_mod_keys_held() == 1);

  // Closed, the key, Shift and the button still down.
  win_closed(7);
  CHECK(win_slots[@7] == nil);
  int before = late_calls;
  late_calls_first = 0;
  [v1 keyUp:late_key_event(NSEventTypeKeyUp, w1, @"a", 0, 0, 20.04)];
  [v1 flagsChanged:late_key_event(NSEventTypeFlagsChanged, w1, @"", 56, 0, 20.05)];
  [v1 mouseUp:late_mouse_event(NSEventTypeLeftMouseUp, w1, 20.06)];
  [v1 mouseDown:late_mouse_event(NSEventTypeLeftMouseDown, w1, 20.07)];
  [v1 mouseUp:late_mouse_event(NSEventTypeLeftMouseUp, w1, 20.08)];
  [v1 keyDown:late_key_event(NSEventTypeKeyDown, w1, @"b", 11, 0, 20.09)];
  [v1 keyUp:late_key_event(NSEventTypeKeyUp, w1, @"b", 11, 0, 20.10)];
  [v1 insertText:@"x" replacementRange:NSMakeRange(NSNotFound, 0)];
  window_modifiers(7, NO);  // (its focus leaving as it goes)
  CHECK(late_calls == before);  // none handed to the app
  CHECK(late_calls_first == 0);  // above all, none as the first window's
  CHECK(mb_host_non_mod_keys_held() == 0);  // what it held went with it
  CHECK(win_active == 0);

  win_slot_remove(8);
  mb_non_mod_keys_clear(&mac_orphan_non_mod_keys);
  mb_cb = saved_mb;
  app_cb = saved_app;
  win_use(saved_active);
}

// A window beside the first closed, and another opened under its number (win_open takes the least free): what still
// comes to the closed one's view (a key, the modifiers, a click, an input method's words, the edit menu's actions, a
// frame of its link) reaches the app as no window: not as the one opened under its number, nor as the first. The view
// is known by what it is (view_wid: the view its number's slot holds now), not by its number.
static int late_outside;
static void late_outside_cb(int32_t kind, int32_t id, int32_t state) {
  (void)kind, (void)id, (void)state;
  late_outside++;
  late_rec();
}
static int late_frames;
static void late_frame(int32_t wid, double w, double h, double scale, double begins) {
  (void)wid, (void)w, (void)h, (void)scale, (void)begins;
  late_frames++;
}
static MBView *late_window(int wid, NSRect r, NSWindow **out_w, MBWinSlot **out_s) {
  NSWindow *w = [[MBWindow alloc] initWithContentRect:r
                                            styleMask:NSWindowStyleMaskTitled | NSWindowStyleMaskClosable
                                              backing:NSBackingStoreBuffered
                                                defer:NO];
  NSView *box = [[NSView alloc] initWithFrame:r];
  box.wantsLayer = YES;
  MBView *v = [[MBView alloc] initWithFrame:r];
  v.wid = wid;
  v.imeActive = NO;
  [box addSubview:v];
  w.contentView = box;
  MBWinSlot *s = [MBWinSlot new];
  s.wid = wid;
  s.win = w;
  s.box = box;
  s.view = v;
  s.a11yNodes = [NSMutableDictionary new];
  s.a11yElements = [NSMutableDictionary new];
  win_slot_set(wid, s);
  *out_w = w;
  *out_s = s;
  return v;
}
static void test_mac_late_events_number_reused(void) {
  mb_callbacks saved_mb = mb_cb, saved_app = app_cb;
  mb_outside_fn saved_outside = outside_cb;
  int saved_active = win_active;
  mb_cb = (mb_callbacks){late_frame, win_pointer, win_wheel, win_key, win_text};
  app_cb = (mb_callbacks){late_frame, late_pointer, late_wheel, late_key, late_text};
  outside_cb = late_outside_cb;
  win_use(0);
  NSRect r = NSMakeRect(0, 0, 200, 160);
  NSWindow *wa = nil, *wb = nil, *wk = nil;
  MBWinSlot *sa = nil, *sb = nil, *sk = nil;
  MBView *va = late_window(7, r, &wa, &sa);
  late_window(9, r, &wk, &sk);  // (one more beside the first: the run goes on as 7 closes)
  mb_non_mod_keys_clear(&mac_orphan_non_mod_keys);
  // A, window 7, closed; B opened as window 7.
  win_closed(7);
  CHECK(win_slots[@7] == nil);
  MBView *vb = late_window(7, r, &wb, &sb);
  CHECK(win_slots[@7].view == vb && vb != va);
  late_calls = late_calls_first = late_outside = late_frames = 0;
  int held_b = mb_non_mod_keys_count(&sb->physNonModKeys);
  // (1) keys, the modifiers, a click, words to A's view: none to B, none to the first, B's held keys untouched
  [va keyDown:late_key_event(NSEventTypeKeyDown, wa, @"a", 0, 0, 30.01)];
  [va flagsChanged:late_key_event(NSEventTypeFlagsChanged, wa, @"", 56, NSEventModifierFlagShift, 30.02)];
  [va mouseDown:late_mouse_event(NSEventTypeLeftMouseDown, wa, 30.03)];
  [va insertText:@"x" replacementRange:NSMakeRange(NSNotFound, 0)];
  CHECK(late_calls == 0 && late_calls_first == 0);
  CHECK(mb_non_mod_keys_count(&sb->physNonModKeys) == held_b);
  // (2) the edit menu's actions to A's view: none to anyone
  [va cut:nil];
  [va copy:nil];
  [va paste:nil];
  [va selectAll:nil];
  [va undo:nil];
  [va redo:nil];
  CHECK(late_calls == 0 && late_outside == 0);
  // (3) a frame of A's link: none built, as B nor as the first
  [va drawFrame];
  CHECK(late_frames == 0);
  CHECK(win_active == 0);
  // (and A's key let go of: the key it held counted no window's, gone)
  [va keyUp:late_key_event(NSEventTypeKeyUp, wa, @"a", 0, 0, 30.04)];
  CHECK(mb_host_non_mod_keys_held() == 0);
  CHECK(late_calls == 0);
  // B's own: handed to the app as window 7 (the gate shuts the closed view out, not the number)
  [vb keyDown:late_key_event(NSEventTypeKeyDown, wb, @"a", 0, 0, 30.05)];
  CHECK(late_calls > 0 && late_calls_first == 0);
  [vb keyUp:late_key_event(NSEventTypeKeyUp, wb, @"a", 0, 0, 30.06)];

  win_slot_remove(7);
  win_slot_remove(9);
  mb_non_mod_keys_clear(&mac_orphan_non_mod_keys);
  mb_cb = saved_mb;
  app_cb = saved_app;
  outside_cb = saved_outside;
  win_use(saved_active);
}

// An embedded view's receipt of its next frame on the screen (mb_embed_request_presented), as mac_app.m keeps it: the
// ticket carried by the frames begun after the ask (none by the one it was asked in), to the renderer (stubbed here:
// render_last_receipt); the renderer's word (embed_presented) telling it once, outside the app's frame, cleared first;
// none told for one withdrawn, replaced, or of a surface detached or another in its wid; a callback that detaches its
// surface leaves the other told.
static int rc_n;
static int rc_wid[8];
static uint64_t rc_t[8];
static int rc_detach_in_told;
static int rc_frame_mode;
static uint64_t rc_in_frame_ticket, rc_say7, rc_say9;
static void rc_told(int32_t wid, uint64_t t) {
  if (rc_n < 8) {
    rc_wid[rc_n] = wid;
    rc_t[rc_n] = t;
  }
  rc_n++;
  if (rc_detach_in_told == wid) {
    rc_detach_in_told = 0;
    mb_embed_detach(wid);
  }
}
static MBView *rc_nest_v9, *rc_nest_v7;
static uint64_t rc_nest_receipt7, rc_nest_receipt9;
static int rc_nest_told_in_outer = -1;
static void rc_frame(int32_t wid, double w, double h, double scale, double begins) {
  (void)wid, (void)w, (void)h, (void)scale, (void)begins;
  // (3: 7's frame draws 9's inside it before presenting; 4: that inner frame, its word said inside the outer frame)
  if (rc_frame_mode == 3 && win_active == 7) {
    rc_frame_mode = 4;
    [rc_nest_v9 drawFrame];
    rc_frame_mode = 3;
    mb_host_present(NULL, 0, 0, 0, 0);
    rc_nest_receipt7 = render_last_receipt;
    rc_nest_told_in_outer = rc_n;
    return;
  }
  if (rc_frame_mode == 4) {
    mb_host_present(NULL, 0, 0, 0, 0);
    rc_nest_receipt9 = render_last_receipt;
    embed_presented(9, rc_say9);
    return;
  }
  // (5: 7's frame draws 7's own inside it before presenting (6: that inner frame))
  if (rc_frame_mode == 5 && win_active == 7) {
    rc_frame_mode = 6;
    [rc_nest_v7 drawFrame];
    rc_frame_mode = 5;
    mb_host_present(NULL, 0, 0, 0, 0);
    rc_nest_receipt7 = render_last_receipt;
    return;
  }
  if (rc_frame_mode == 6) {
    mb_host_present(NULL, 0, 0, 0, 0);
    rc_nest_receipt9 = render_last_receipt;
    return;
  }
  if (rc_frame_mode == 1) rc_in_frame_ticket = mb_embed_request_presented(win_active);
  mb_host_present(NULL, 0, 0, 0, 0);
  if (rc_frame_mode == 2) {
    embed_presented(7, rc_say7);
    embed_presented(9, rc_say9);
  }
}
static MBView *rc_window(int wid, MockStateWindow **out_w, MBWinSlot **out_s) {
  NSRect r = NSMakeRect(0, 0, 200, 160);
  MockStateWindow *w = [[MockStateWindow alloc] initWithContentRect:r
                                                          styleMask:NSWindowStyleMaskBorderless
                                                            backing:NSBackingStoreBuffered
                                                              defer:NO];
  w.mockVisible = YES;
  NSView *box = [[NSView alloc] initWithFrame:r];
  box.wantsLayer = YES;
  MBView *v = [[MBView alloc] initWithFrame:r];
  v.wid = wid;
  [box addSubview:v];
  w.contentView = box;
  MBWinSlot *s = [MBWinSlot new];
  s.wid = wid;
  s.win = w;
  s.box = box;
  s.view = v;
  s.embedded = YES;
  s.zoom = 1.0;
  s.observers = [NSMutableArray new];
  win_slot_set(wid, s);
  *out_w = w;
  *out_s = s;
  return v;
}
static void test_mac_embed_presented_receipt(void) {
  mb_callbacks saved_mb = mb_cb;
  int saved_active = win_active;
  BOOL saved_embed = embed_mode;
  embed_mode = YES;
  win_use(0);
  mb_cb = (mb_callbacks){rc_frame, win_pointer, win_wheel, win_key, win_text};
  mb_embed_set_presented_callback(rc_told);
  MockStateWindow *w7 = nil, *w9 = nil;
  MBWinSlot *s7 = nil, *s9 = nil;
  MBView *v7 = rc_window(7, &w7, &s7);
  MBView *v9 = rc_window(9, &w9, &s9);
  // 0. nothing asked: no frame carries one
  render_present_calls = 0;
  [v7 drawFrame];
  CHECK(render_present_calls == 1 && render_last_receipt == 0);
  CHECK(mb_embed_request_presented(0) == 0 && mb_embed_request_presented(5) == 0);
  // 1. asked: the next frame carries it; the renderer's word tells it once
  uint64_t t = mb_embed_request_presented(7);
  CHECK(t != 0);
  [v7 drawFrame];
  CHECK(render_last_receipt == t && rc_n == 0);
  embed_presented(7, t);
  CHECK(rc_n == 1 && rc_wid[0] == 7 && rc_t[0] == t);
  embed_presented(7, t);
  CHECK(rc_n == 1);
  [v7 drawFrame];
  CHECK(render_last_receipt == 0);
  // 2. a frame not presented (no word), the next presented: told once, by it
  rc_n = 0;
  t = mb_embed_request_presented(7);
  [v7 drawFrame];
  CHECK(render_last_receipt == t);
  [v7 drawFrame];
  CHECK(render_last_receipt == t && rc_n == 0);
  embed_presented(7, t);
  CHECK(rc_n == 1 && rc_t[0] == t);
  // 3. hidden: nothing presented; shown again, its frame carries it
  rc_n = 0;
  t = mb_embed_request_presented(7);
  w7.mockVisible = NO;
  render_present_calls = 0;
  render_last_receipt = 0;
  [v7 drawFrame];
  CHECK(render_present_calls == 0 && render_last_receipt == 0);
  w7.mockVisible = YES;
  [v7 drawFrame];
  CHECK(render_present_calls == 1 && render_last_receipt == t);
  embed_presented(7, t);
  CHECK(rc_n == 1);
  // 4. asked in a frame: not that frame's, the next's
  rc_n = 0;
  rc_frame_mode = 1;
  [v7 drawFrame];
  rc_frame_mode = 0;
  CHECK(rc_in_frame_ticket != 0 && render_last_receipt == 0);
  [v7 drawFrame];
  CHECK(render_last_receipt == rc_in_frame_ticket);
  embed_presented(7, rc_in_frame_ticket);
  CHECK(rc_n == 1 && rc_t[0] == rc_in_frame_ticket);
  // 5. continuous frames: each carries the one ticket; the words of several (replaced, in flight) tell it once
  rc_n = 0;
  t = mb_embed_request_presented(7);
  for (int k = 0; k < 4; k++) {
    [v7 drawFrame];
    CHECK(render_last_receipt == t);
  }
  for (int k = 0; k < 3; k++) embed_presented(7, t);
  CHECK(rc_n == 1);
  // 6. withdrawn (the layout empty again): no frame carries it, its word tells nothing; asked again, the old word late
  rc_n = 0;
  uint64_t t1 = mb_embed_request_presented(7);
  [v7 drawFrame];
  CHECK(render_last_receipt == t1);
  mb_embed_cancel_presented(7, t1);
  [v7 drawFrame];
  CHECK(render_last_receipt == 0);
  uint64_t t2 = mb_embed_request_presented(7);
  CHECK(t2 != t1);
  embed_presented(7, t1);
  CHECK(rc_n == 0);
  [v7 drawFrame];
  CHECK(render_last_receipt == t2);
  embed_presented(7, t2);
  CHECK(rc_n == 1 && rc_t[0] == t2);
  // 6b. 9's frame drawn inside 7's (a link's tick run in the app's frame): 7's frame still carries its own ticket as
  // 9's ends (the outer frame's state put back, not cleared), 9's frame its own; 9's word said inside the outer frame
  // is told only once the outermost frame has ended
  rc_n = 0;
  rc_say7 = mb_embed_request_presented(7);
  rc_say9 = mb_embed_request_presented(9);
  rc_nest_v9 = v9;
  rc_frame_mode = 3;
  [v7 drawFrame];
  rc_frame_mode = 0;
  CHECK(rc_nest_receipt9 == rc_say9 && rc_nest_receipt7 == rc_say7);
  CHECK(rc_nest_told_in_outer == 0 && rc_n == 0);
  CHECK(wait_until(^BOOL { return rc_n >= 1; }, MB_TEST_WAIT_MOST, "9's receipt told after the outer frame", nil));
  CHECK(rc_n == 1 && rc_wid[0] == 9 && rc_t[0] == rc_say9);
  embed_presented(7, rc_say7);
  CHECK(rc_n == 2 && rc_wid[1] == 7 && rc_t[1] == rc_say7);
  // 6b'. 7's own frame drawn inside 7's: the inner frame carries the ticket, and the outer frame still carries it as
  // the inner ends (its armed ticket put back, not cleared); the ticket told once
  rc_n = 0;
  rc_say7 = mb_embed_request_presented(7);
  rc_nest_v7 = v7;
  rc_nest_receipt7 = rc_nest_receipt9 = 0;
  rc_frame_mode = 5;
  [v7 drawFrame];
  rc_frame_mode = 0;
  CHECK(rc_nest_receipt9 == rc_say7 && rc_nest_receipt7 == rc_say7);
  embed_presented(7, rc_say7);
  embed_presented(7, rc_say7);
  CHECK(rc_n == 1 && rc_t[0] == rc_say7);
  // 6c. the view hidden, or an ancestor of it (the host's box): its frames presented as before but carrying none;
  // shown again, its frame asked (viewDidUnhide), carrying the ticket
  for (int ancestor = 0; ancestor < 2; ancestor++) {
    rc_n = 0;
    NSView *hid = ancestor ? s7.box : v7;
    t = mb_embed_request_presented(7);
    hid.hidden = YES;
    render_present_calls = 0;
    render_last_receipt = 0;
    [v7 drawFrame];
    CHECK(render_present_calls == 1 && render_last_receipt == 0);
    v7.wantFrame = NO;
    hid.hidden = NO;
    CHECK(v7.wantFrame);
    [v7 drawFrame];
    CHECK(render_last_receipt == t);
    embed_presented(7, t);
    CHECK(rc_n == 1 && rc_t[0] == t);
  }
  // 7. two surfaces' words in the app's frame (a loop run inside it): told after it, on the main queue; the first's
  // callback detaches its surface, the second still told
  rc_n = 0;
  rc_say7 = mb_embed_request_presented(7);
  rc_say9 = mb_embed_request_presented(9);
  [v7 drawFrame];
  CHECK(render_last_receipt == rc_say7);
  rc_frame_mode = 2;
  [v9 drawFrame];
  rc_frame_mode = 0;
  CHECK(render_last_receipt == rc_say9 && rc_n == 0);
  rc_detach_in_told = 7;
  CHECK(wait_until(^BOOL { return rc_n == 2; }, MB_TEST_WAIT_MOST, "both receipts told", nil));
  CHECK(rc_wid[0] == 7 && rc_t[0] == rc_say7 && rc_wid[1] == 9 && rc_t[1] == rc_say9);
  CHECK(win_slots[@7] == nil);
  // 8. the same wid given to another surface: the old ticket's word tells nothing, the new one's frames carry none
  rc_n = 0;
  t = mb_embed_request_presented(9);
  [v9 drawFrame];
  CHECK(render_last_receipt == t);
  mb_embed_detach(9);
  v9 = rc_window(9, &w9, &s9);
  embed_presented(9, t);
  CHECK(rc_n == 0);
  [v9 drawFrame];
  CHECK(render_last_receipt == 0);
  mb_embed_cancel_presented(9, t);
  CHECK(mb_embed_request_presented(7) == 0);

  mb_embed_detach(9);
  mb_embed_set_presented_callback(NULL);
  embed_mode = saved_embed;
  mb_cb = saved_mb;
  win_use(saved_active);
}

static int embed_uk_legacy_calls, embed_uk_legacy_wid, embed_uk_legacy_kc, embed_uk_legacy_mods;
static void embed_uk_legacy_cb(int32_t wid, int32_t keycode, int32_t mods) {
  embed_uk_legacy_calls++;
  embed_uk_legacy_wid = wid;
  embed_uk_legacy_kc = keycode;
  embed_uk_legacy_mods = mods;
}

static int embed_uk_handler_calls, embed_uk_handler_wid, embed_uk_handler_kc, embed_uk_handler_mods, embed_uk_handler_ret;
static void *embed_uk_handler_ctx;
static int32_t embed_uk_handler_cb(int32_t wid, int32_t keycode, int32_t mods, void *context) {
  embed_uk_handler_calls++;
  embed_uk_handler_wid = wid;
  embed_uk_handler_kc = keycode;
  embed_uk_handler_mods = mods;
  embed_uk_handler_ctx = context;
  return embed_uk_handler_ret;
}

static void test_mac_embed_unhandled_key_handler(void) {
  mb_callbacks saved_mb = mb_cb;
  int saved_active = win_active;
  BOOL saved_embed = embed_mode;
  embed_mode = YES;
  win_use(0);
  mb_cb = (mb_callbacks){rc_frame, win_pointer, win_wheel, win_key, win_text};
  MockStateWindow *w = nil;
  MBWinSlot *s = nil;
  MBView *v = rc_window(11, &w, &s);
  CHECK([w makeFirstResponder:v]);

  NSEventModifierFlags cmd = NSEventModifierFlagCommand;
  NSEvent *cmd_z = [NSEvent keyEventWithType:NSEventTypeKeyDown location:NSZeroPoint modifierFlags:cmd
      timestamp:0 windowNumber:w.windowNumber context:nil characters:@"z"
      charactersIgnoringModifiers:@"z" isARepeat:NO keyCode:6];
  NSEvent *cmd_shift_z = [NSEvent keyEventWithType:NSEventTypeKeyDown location:NSZeroPoint
      modifierFlags:(cmd | NSEventModifierFlagShift) timestamp:0 windowNumber:w.windowNumber
      context:nil characters:@"Z" charactersIgnoringModifiers:@"Z" isARepeat:NO keyCode:6];
  NSEvent *cmd_w = [NSEvent keyEventWithType:NSEventTypeKeyDown location:NSZeroPoint modifierFlags:cmd
      timestamp:0 windowNumber:w.windowNumber context:nil characters:@"w"
      charactersIgnoringModifiers:@"w" isARepeat:NO keyCode:13];
  NSEvent *cmd_left = [NSEvent keyEventWithType:NSEventTypeKeyDown location:NSZeroPoint modifierFlags:cmd
      timestamp:0 windowNumber:w.windowNumber context:nil characters:@""
      charactersIgnoringModifiers:@"" isARepeat:NO keyCode:123];

  int ctx_tag = 77;
  embed_uk_legacy_calls = embed_uk_handler_calls = 0;
  embed_uk_handler_wid = embed_uk_handler_kc = embed_uk_handler_mods = 0;
  embed_uk_handler_ctx = NULL;
  embed_uk_handler_ret = 1;
  v.imeActive = NO;

  // 1. Handler consumes Cmd+Z (returns 1 -> performKeyEquivalent: returns YES).
  mb_embed_set_unhandled_key_handler(embed_uk_handler_cb, &ctx_tag);
  CHECK([v performKeyEquivalent:cmd_z] == YES);
  CHECK(embed_uk_handler_calls == 1 && embed_uk_handler_wid == 11 && embed_uk_handler_kc == 6 &&
        embed_uk_handler_mods == 8 && embed_uk_handler_ctx == &ctx_tag && embed_uk_legacy_calls == 0);

  // 2. Handler passes through Cmd+W (returns 0 -> performKeyEquivalent: returns NO).
  embed_uk_handler_ret = 0;
  CHECK([v performKeyEquivalent:cmd_w] == NO);
  CHECK(embed_uk_handler_calls == 2 && embed_uk_handler_wid == 11 && embed_uk_handler_kc == 13 &&
        embed_uk_handler_mods == 8 && embed_uk_handler_ctx == &ctx_tag);

  // 3. With imeActive, field-editing shortcuts stay in the view (YES) without calling handler.
  embed_uk_handler_ret = 1;
  v.imeActive = YES;
  CHECK([v performKeyEquivalent:cmd_z] == YES);
  CHECK([v performKeyEquivalent:cmd_shift_z] == YES);
  CHECK([v performKeyEquivalent:cmd_left] == YES);
  CHECK(embed_uk_handler_calls == 2);
  // Non-editing Cmd+W still reaches the handler while imeActive.
  CHECK([v performKeyEquivalent:cmd_w] == YES);
  CHECK(embed_uk_handler_calls == 3 && embed_uk_handler_kc == 13);

  // 4. Mutual exclusion with legacy mb_embed_set_unhandled_key and NULL clear.
  v.imeActive = NO;
  mb_embed_set_unhandled_key(embed_uk_legacy_cb);
  CHECK([v performKeyEquivalent:cmd_z] == NO);
  CHECK(embed_uk_legacy_calls == 1 && embed_uk_legacy_wid == 11 && embed_uk_legacy_kc == 6 &&
        embed_uk_legacy_mods == 8 && embed_uk_handler_calls == 3);
  mb_embed_set_unhandled_key_handler(NULL, &ctx_tag);
  CHECK([v performKeyEquivalent:cmd_z] == NO);
  CHECK(embed_uk_legacy_calls == 1 && embed_uk_handler_calls == 3);

  mb_embed_detach(11);
  mb_embed_set_unhandled_key_handler(NULL, NULL);
  embed_mode = saved_embed;
  mb_cb = saved_mb;
  win_use(saved_active);
}

// A surface's detach put off till the main queue gets to it (mb_host_windows' 3, embedded) detaches that surface, never
// one attached under its number meanwhile (the container may detach it first and the number go to another).
static void test_mac_deferred_detach(void) {
  mb_callbacks saved_mb = mb_cb, saved_app = app_cb;
  mb_outside_fn saved_outside = outside_cb;
  int saved_active = win_active;
  BOOL saved_embed = embed_mode;
  mb_cb = (mb_callbacks){late_frame, win_pointer, win_wheel, win_key, win_text};
  app_cb = (mb_callbacks){late_frame, late_pointer, late_wheel, late_key, late_text};
  outside_cb = late_outside_cb;
  win_use(0);
  NSRect r = NSMakeRect(0, 0, 200, 160);
  NSWindow *wb = nil, *wk = nil;
  MBWinSlot *sb = nil, *sk = nil;
  late_window(9, r, &wk, &sk);
  mb_non_mod_keys_clear(&mac_orphan_non_mod_keys);

  // B embedded as 7, closed by the app (its detach put off), but the container detaches it first and C is attached
  // under its number: the put-off detach leaves C alone.
  late_window(7, r, &wb, &sb);
  embed_mode = YES;
  sb.embedded = YES;
  mb_host_windows(3, 7, NULL);
  mb_embed_detach(7);
  CHECK(win_slots[@7] == nil);
  NSWindow *wc = nil;
  MBWinSlot *sc = nil;
  late_window(7, r, &wc, &sc);
  sc.embedded = YES;
  __block BOOL drained = NO;
  dispatch_async(dispatch_get_main_queue(), ^{ drained = YES; });
  CHECK(wait_until(^BOOL { return drained; }, MB_TEST_WAIT_MOST, "the main queue drained", nil));
  CHECK(win_slots[@7] == sc);
  embed_mode = saved_embed;
  win_slot_remove(7);

  win_slot_remove(9);
  mb_non_mod_keys_clear(&mac_orphan_non_mod_keys);
  mb_cb = saved_mb;
  app_cb = saved_app;
  outside_cb = saved_outside;
  win_use(saved_active);
}

// A warm-hidden embedded surface presented before it is shown (mac_embed.h mb_embed_set_bounds, mb_embed_present_now_ex,
// mb_embed_clear_visual, mb_embed_set_root_cloaked), on real AppKit views in a window never ordered in: its bounds set
// while hidden and the next present drawn at that size, nothing shown; SYNC_PARENT sizing it to its superview first;
// a cleared canvas hidden at once and shown again only by a present that succeeds (a failed one, or a frame the app
// presents nothing in, leaves it hidden); inside the app's frame, a present and a clear refused (0) and a bounds set
// taken; a frame change inside a present drawing no second frame; the root cloak nothing on macOS; a detached surface
// refused.
static int pp_frames, pp_mode, pp_present;
static BOOL pp_tick_wanted;
static double pp_w, pp_h;
static int32_t pp_wid, pp_nested_present = -1, pp_nested_bounds = -1, pp_nested_clear = -1;
static void pp_frame(int32_t wid, double w, double h, double scale, double begins) {
  (void)scale, (void)begins;
  pp_frames++;
  pp_w = w;
  pp_h = h;
  if (pp_mode == 1 && wid == pp_wid) {
    pp_nested_present = mb_embed_present_now_ex(wid, 0);
    pp_nested_clear = mb_embed_clear_visual(wid);
    pp_nested_bounds = mb_embed_set_bounds(wid, 0, 0, 150, 100);
  }
  // (3: the present's frame asks the next and the view's link ticks inside it, the frame itself presenting nothing)
  if (pp_mode == 3 && wid == pp_wid) {
    pp_mode = 0;
    MBView *pv = win_slot_of(wid).view;
    [pv requestFrame];
    pp_tick_wanted = pv.wantFrame;
    if (pv.link) [pv tick:pv.link];
    return;
  }
  if (pp_present) mb_host_present(NULL, 0, 0, 0, 0);
}

static void test_mac_embed_prepresent(void) {
  mb_callbacks saved_mb = mb_cb;
  int saved_active = win_active;
  BOOL saved_embed = embed_mode;
  embed_mode = YES;
  win_use(0);
  mb_cb = (mb_callbacks){pp_frame, win_pointer, win_wheel, win_key, win_text};
  pp_present = 1;
  pp_mode = 0;
  render_present_fail = 0;

  NSRect r = NSMakeRect(0, 0, 300, 200);
  MockStateWindow *hw = [[MockStateWindow alloc] initWithContentRect:r
                                                           styleMask:NSWindowStyleMaskBorderless
                                                             backing:NSBackingStoreBuffered
                                                               defer:NO];
  hw.releasedWhenClosed = NO;
  hw.mockVisible = NO;  // (ordered out: a warm-hidden popup's window)
  NSView *content = [[NSView alloc] initWithFrame:r];
  hw.contentView = content;
  NSView *parent = [[NSView alloc] initWithFrame:r];
  [content addSubview:parent];

  int32_t wid = mb_embed_attach_ex((__bridge void *)parent, 0, 0);
  CHECK(wid > 0 && wid < MB_WINS);
  MBWinSlot *slot = wid > 0 ? win_slot_of(wid) : nil;
  MBView *v = slot.view;
  NSView *box = slot.box;
  CHECK(slot && v && box && v.window == hw && !hw.isVisible);
  pp_wid = wid;

  // 0. what is no embedded surface, or a size not taken: refused
  CHECK(mb_embed_present_now_ex(0, 0) == 0 && mb_embed_present_now_ex(-1, MB_EMBED_PRESENT_SYNC_PARENT) == 0 &&
        mb_embed_present_now_ex(999, 0) == 0);
  CHECK(mb_embed_clear_visual(0) == 0 && mb_embed_clear_visual(999) == 0);
  CHECK(mb_embed_set_bounds(0, 0, 0, 10, 10) == 0 && mb_embed_set_bounds(999, 0, 0, 10, 10) == 0);
  CHECK(mb_embed_set_bounds(wid, 0, 0, -1, 10) == 0 && mb_embed_set_bounds(wid, 0, 0, 10, -1) == 0);
  CHECK(NSEqualRects(box.frame, r));

  // 1. bounds set while hidden: the box and the view at once, nothing shown
  CHECK(mb_embed_set_bounds(wid, 10, 20, 120, 80) == 1);
  CHECK(NSEqualRects(box.frame, NSMakeRect(10, 20, 120, 80)));
  CHECK(v.bounds.size.width == 120 && v.bounds.size.height == 80);
  CHECK(!hw.isVisible && !box.hidden && !v.hidden);

  // 2. presented at that size before it is shown; NO_DWM_FLUSH nothing here; unknown bits ignored
  pp_frames = 0;
  render_present_calls = 0;
  CHECK(mb_embed_present_now_ex(wid, MB_EMBED_PRESENT_NO_DWM_FLUSH | 0x100u) == 1);
  CHECK(pp_frames == 1 && render_present_calls == 1 && pp_w == 120 && pp_h == 80);
  CHECK(!hw.isVisible && !slot.presentNow);
  CHECK(mb_embed_present_now(wid) == 1 && pp_frames == 2);

  // 3. SYNC_PARENT: sized to its superview first, then drawn at that size
  pp_frames = 0;
  CHECK(mb_embed_present_now_ex(wid, MB_EMBED_PRESENT_SYNC_PARENT) == 1);
  CHECK(NSEqualRects(box.frame, parent.bounds) && pp_frames == 1 && pp_w == 300 && pp_h == 200);
  CHECK(!hw.isVisible);
  // (a superview of no size: left as it is)
  CHECK(mb_embed_set_bounds(wid, 0, 0, 200, 100) == 1);
  parent.autoresizesSubviews = NO;
  [parent setFrameSize:NSMakeSize(0, 0)];
  (void)mb_embed_present_now_ex(wid, MB_EMBED_PRESENT_SYNC_PARENT);
  CHECK(NSEqualRects(box.frame, NSMakeRect(0, 0, 200, 100)));
  [parent setFrameSize:r.size];
  parent.autoresizesSubviews = YES;

  // 4. cleared: the canvas hidden at once, and what drawing this surface alone holds given back with it (its drawable
  // shrunk, its canvas: mb_render_trim_window for it, put in place for that alone and the window in place put back)
  int trims0 = render_trim_window_calls;
  int active0 = win_active;
  CHECK(mb_embed_clear_visual(wid) == 1);
  CHECK(v.layer.hidden && slot.visualCleared);
  CHECK(!v.hidden);  // (the view itself as it was: only its drawn layer)
  CHECK(render_trim_window_calls == trims0 + 1 && render_trim_window_last_wid == wid);
  CHECK(win_active == active0 && trim_wid == active0);
  // (refused: nothing given back)
  CHECK(mb_embed_clear_visual(999) == 0 && render_trim_window_calls == trims0 + 1);

  // 5. a present that fails, or a frame the app presents nothing in, leaves it hidden
  render_present_fail = 1;
  CHECK(mb_embed_present_now_ex(wid, 0) == 0);
  CHECK(v.layer.hidden && slot.visualCleared);
  render_present_fail = 0;
  pp_present = 0;
  CHECK(mb_embed_present_now_ex(wid, 0) == 0);
  CHECK(v.layer.hidden && slot.visualCleared);
  pp_present = 1;

  // 6. the next present that succeeds shows it again, with that frame, drawn at the surface's whole size (the
  // drawable sized again as the frame begins: mb_render_set_size)
  pp_frames = 0;
  int sizes0 = render_set_size_calls;
  CHECK(mb_embed_present_now_ex(wid, MB_EMBED_PRESENT_SYNC_PARENT | MB_EMBED_PRESENT_NO_DWM_FLUSH) == 1);
  CHECK(pp_frames == 1 && !v.layer.hidden && !slot.visualCleared);
  CHECK(render_set_size_calls > sizes0 && pp_w == 300 && pp_h == 200);

  // 6b. cleared, then a frame of its own (not a present): shown again with it too, that frame presented with its
  // transaction
  CHECK(mb_embed_clear_visual(wid) == 1 && v.layer.hidden);
  [v drawFrame];  // (its window ordered out: not presented, still hidden)
  CHECK(v.layer.hidden && slot.visualCleared);
  hw.mockVisible = YES;
  CAMetalLayer *ml = (CAMetalLayer *)v.layer;
  CHECK(!ml.presentsWithTransaction);
  [v drawFrame];
  CHECK(!v.layer.hidden && !slot.visualCleared && !ml.presentsWithTransaction);
  hw.mockVisible = NO;
  // 6c. drawn CAMetalLayer replaced on clear_visual so Core Animation drops the front IOSurface immediately,
  //     preserving corner/opacity properties and tracking view resize afterwards.
  {
    CAMetalLayer *drawn_ml = (CAMetalLayer *)v.layer;
    drawn_ml.drawableSize = CGSizeMake(1440, 840);
    drawn_ml.opaque = NO;
    drawn_ml.cornerRadius = 12.0;
    drawn_ml.masksToBounds = YES;
    CHECK(mb_embed_clear_visual(wid) == 1);
    CAMetalLayer *fresh_ml = (CAMetalLayer *)v.layer;
    CHECK(fresh_ml != drawn_ml && fresh_ml.hidden);
    CHECK(CGSizeEqualToSize(fresh_ml.drawableSize, CGSizeMake(1, 1)));
    CHECK(!fresh_ml.opaque && fresh_ml.cornerRadius == 12.0 && fresh_ml.masksToBounds);
    NSSize prev_sz = v.frame.size;
    [v setFrameSize:NSMakeSize(320, 220)];
    CHECK(NSEqualRects(NSRectFromCGRect(fresh_ml.frame), v.bounds));
    [v setFrameSize:prev_sz];
    CHECK(mb_embed_present_now_ex(wid, 0) == 1 && !fresh_ml.hidden && !slot.visualCleared);
  }
  // 6d. a clear flushes nothing: a host clears its surface as it tears its views and window down, and a flush there
  // would lay out, display and commit that half-torn window's whole layer tree at once. A layer left dirty under the
  // host's view is not displayed by the clear (its drawn layer still swapped and hidden), only by a commit of its own
  // (the probe's control: a flush displays it).
  {
    CALayer *host_layer = box.layer ?: v.layer.superlayer;
    CHECK(host_layer != nil);
    MBDisplayCountLayer *probe = [MBDisplayCountLayer layer];
    probe.frame = CGRectMake(0, 0, 10, 10);
    [CATransaction begin];
    [CATransaction setDisableActions:YES];
    [host_layer addSublayer:probe];
    [CATransaction commit];
    [CATransaction flush];
    probe.displays = 0;
    [probe setNeedsDisplay];
    CHECK(probe.needsDisplay && probe.displays == 0);
    CAMetalLayer *drawn_ml = (CAMetalLayer *)v.layer;
    drawn_ml.drawableSize = CGSizeMake(600, 400);
    CHECK(mb_embed_clear_visual(wid) == 1);
    CHECK(probe.displays == 0 && probe.needsDisplay);
    CHECK(v.layer != drawn_ml && v.layer.hidden && slot.visualCleared);
    [CATransaction flush];
    CHECK(probe.displays == 1);
    [probe removeFromSuperlayer];
    CHECK(mb_embed_present_now_ex(wid, 0) == 1 && !v.layer.hidden && !slot.visualCleared);
  }

  // 7. inside the app's frame: a present and a clear refused, a bounds set taken; the outer present's own result kept
  pp_mode = 1;
  pp_frames = 0;
  CHECK(mb_embed_present_now_ex(wid, 0) == 1);
  pp_mode = 0;
  CHECK(pp_frames == 1);
  CHECK(pp_nested_present == 0 && pp_nested_clear == 0 && pp_nested_bounds == 1);
  CHECK(NSEqualRects(box.frame, NSMakeRect(0, 0, 150, 100)) && !v.layer.hidden && !slot.presentNow);

  // 8. a window shown: the frame change SYNC_PARENT makes draws no frame of its own inside the present
  hw.mockVisible = YES;
  pp_frames = 0;
  CHECK(mb_embed_present_now_ex(wid, MB_EMBED_PRESENT_SYNC_PARENT) == 1);
  CHECK(NSEqualRects(box.frame, parent.bounds) && pp_frames == 1);
  // 8b. its link asked a frame long ago (the 0.25 s watchdog past): the frame change inside the present still draws
  // no frame of its own, the app's frame built once
  CHECK(mb_embed_set_bounds(wid, 0, 0, 100, 60) == 1);
  v.linkAskedAt = MB_HOST_MEDIA_TIME() - 1.0;
  CHECK(v.link != nil);
  pp_frames = 0;
  CHECK(mb_embed_present_now_ex(wid, MB_EMBED_PRESENT_SYNC_PARENT) == 1);
  CHECK(NSEqualRects(box.frame, parent.bounds) && pp_frames == 1);
  // 8c. an input method's frame owed, drawn before a key (frameBeforeKey) by what the frame change tells, inside the
  // present: none drawn of its own there, the app's frame built once
  CHECK(mb_embed_set_bounds(wid, 0, 0, 100, 60) == 1);
  v.imeOwed = YES;
  [v requestFrame];
  CHECK(v.wantFrame);
  __block int pp_keys = 0;
  id pp_obs = [NSNotificationCenter.defaultCenter addObserverForName:NSViewFrameDidChangeNotification
                                                              object:box
                                                               queue:nil
                                                          usingBlock:^(NSNotification *n) {
                                                            (void)n;
                                                            pp_keys++;
                                                            [v frameBeforeKey];
                                                          }];
  pp_frames = 0;
  CHECK(mb_embed_present_now_ex(wid, MB_EMBED_PRESENT_SYNC_PARENT) == 1);
  CHECK(pp_keys >= 1 && NSEqualRects(box.frame, parent.bounds) && pp_frames == 1);
  [NSNotificationCenter.defaultCenter removeObserver:pp_obs];
  v.imeOwed = NO;
  // 8d. the present's frame asks the next and a tick: of the same view runs inside it, the present's frame itself
  // presenting nothing: that tick draws nothing there (one app frame), the present not counted as presented (0), the
  // next frame still asked
  CHECK(v.link != nil);
  pp_mode = 3;
  pp_frames = 0;
  render_present_calls = 0;
  pp_tick_wanted = NO;
  CHECK(mb_embed_present_now_ex(wid, 0) == 0);
  CHECK(pp_tick_wanted && pp_frames == 1 && render_present_calls == 0 && v.wantFrame && !slot.presentNow);
  pp_mode = 0;
  // (outside a present, the same change draws with the window, as before)
  pp_frames = 0;
  CHECK(mb_embed_set_bounds(wid, 0, 0, 160, 120) == 1);
  CHECK(pp_frames == 1);
  hw.mockVisible = NO;

  // 9. the root cloak: nothing on macOS
  CHECK(mb_embed_set_root_cloaked(wid, 1) == 0 && mb_embed_set_root_cloaked(wid, 0) == 0);
  CHECK(mb_embed_set_root_cloaked(0, 1) == 0);

  // 10. detached: refused
  mb_embed_detach(wid);
  CHECK(mb_embed_present_now_ex(wid, 0) == 0 && mb_embed_clear_visual(wid) == 0);
  CHECK(mb_embed_set_bounds(wid, 0, 0, 10, 10) == 0);

  [hw close];
  render_present_fail = 0;
  embed_mode = saved_embed;
  mb_cb = saved_mb;
  win_use(saved_active);
}

// An embedded surface's flags (mb_embed_attach_ex, mb_embed_set_flags; embed_flags.h), on real AppKit views:
// click-through, its box and canvas hit by no press (the host's view under it hit instead), back to 0 hit again;
// non-activating, its view never the first responder (a press the app's, the host's field keeping the keys), the first
// press taken, and turned on while it has the keys, the window taking them; flags beyond the mask dropped; a wid not an
// embedded surface, or outside embed mode, left alone; mb_embed_attach a surface with none.
@interface MBTestHostField : NSView
@end
@implementation MBTestHostField
- (BOOL)acceptsFirstResponder { return YES; }
@end

static NSEvent *embed_flags_mouse(NSEventType type, NSWindow *w, NSPoint at, NSInteger n) {
  return [NSEvent mouseEventWithType:type
                            location:at
                       modifierFlags:0
                           timestamp:(NSTimeInterval)n
                        windowNumber:w.windowNumber
                             context:nil
                         eventNumber:n
                          clickCount:1
                            pressure:type == NSEventTypeLeftMouseDown ? 1.0f : 0.0f];
}

static void test_mac_embed_flags(void) {
  mb_callbacks saved_mb = mb_cb;
  int saved_active = win_active;
  BOOL saved_embed = embed_mode;
  int saved_pass = test_views_pass_through_override;
  embed_mode = YES;
  win_use(0);
  mb_cb.pointer = nav_test_pointer_cb;
  test_views_pass_through_override = 0;

  NSRect r = NSMakeRect(0, 0, 300, 200);
  NSWindow *hw = [[NSWindow alloc] initWithContentRect:r
                                             styleMask:NSWindowStyleMaskTitled | NSWindowStyleMaskClosable
                                               backing:NSBackingStoreBuffered
                                                 defer:NO];
  hw.releasedWhenClosed = NO;
  NSView *content = [[NSView alloc] initWithFrame:r];
  hw.contentView = content;
  MBTestHostField *field = [[MBTestHostField alloc] initWithFrame:NSMakeRect(0, 0, 300, 20)];
  [content addSubview:field];
  NSView *parent = [[NSView alloc] initWithFrame:NSMakeRect(0, 40, 300, 160)];
  [content addSubview:parent];
  NSPoint mid = NSMakePoint(150, 80);  // (in the parent's and the box's coordinates: the box fills the parent)
  NSEvent *ask = embed_flags_mouse(NSEventTypeLeftMouseDown, hw, NSMakePoint(150, 120), 100);

  // 1. click-through from the start, an unknown bit dropped
  int32_t wid = mb_embed_attach_ex((__bridge void *)parent, 0, MB_EMBED_CLICK_THROUGH | 0x100);
  CHECK(wid > 0 && wid < MB_WINS);
  MBWinSlot *slot = wid > 0 ? win_slot_of(wid) : nil;
  CHECK(slot && slot.embedded && slot.embedFlags == MB_EMBED_CLICK_THROUGH);
  MBView *v = slot.view;
  NSView *box = slot.box;
  CHECK([box isKindOfClass:[MBEmbedBox class]] && ((MBEmbedBox *)box).clickThrough);
  CHECK(box.superview == parent && v.superview == box && v.window == hw);
  CHECK(mac_view_embed_flags(v) == MB_EMBED_CLICK_THROUGH);
  CHECK([box hitTest:mid] == nil);
  CHECK([v hitTest:mid] == nil);
  CHECK([parent hitTest:[parent convertPoint:mid toView:content]] == parent);  // the press the host's view's
  CHECK(v.acceptsFirstResponder && ![v acceptsFirstMouse:ask] && ![v shouldDelayWindowOrderingForEvent:ask]);

  // 2. back to 0 at run time: hit again
  mb_embed_set_flags(wid, 0);
  CHECK(slot.embedFlags == 0 && !((MBEmbedBox *)box).clickThrough);
  CHECK([box hitTest:mid] == v);
  CHECK([v hitTest:mid] == v);

  // 3. non-activating: the host's field keeps the keys through a press the app takes
  CHECK([hw makeFirstResponder:field] && hw.firstResponder == field);
  mb_embed_set_flags(wid, MB_EMBED_NON_ACTIVATING);
  CHECK(slot.embedFlags == MB_EMBED_NON_ACTIVATING && hw.firstResponder == field);
  CHECK(!v.acceptsFirstResponder);
  CHECK([v acceptsFirstMouse:ask]);  // (a titled window: a plain surface's answer NO)
  CHECK([v shouldDelayWindowOrderingForEvent:ask]);
  CHECK([box hitTest:mid] == v);  // (a press still the app's)
  NSPoint inWin = [parent convertPoint:mid toView:nil];
  nav_ptr_events = 0;
  nav_ptr_last_kind = -1;
  [v mouseDown:embed_flags_mouse(NSEventTypeLeftMouseDown, hw, inWin, 101)];
  CHECK(nav_ptr_events >= 1 && nav_ptr_last_kind == 0);
  CHECK(hw.firstResponder == field);
  [v mouseUp:embed_flags_mouse(NSEventTypeLeftMouseUp, hw, inWin, 102)];
  CHECK(hw.firstResponder == field);

  // 3b. a host's real text field being edited (its field editor the first responder, words still marked by an input
  // method): a press and moves over the non-activating surface are the app's, the field editor keeps the keys and
  // the marked words stay
  NSTextField *tf = [[NSTextField alloc] initWithFrame:NSMakeRect(0, 20, 300, 20)];
  [content addSubview:tf];
  CHECK([hw makeFirstResponder:tf]);
  NSText *fe = [hw fieldEditor:NO forObject:tf];
  CHECK(fe != nil && hw.firstResponder == fe && [fe isKindOfClass:[NSTextView class]]);
  NSTextView *tv = (NSTextView *)fe;
  [tv insertText:@"ab" replacementRange:NSMakeRange(NSNotFound, 0)];
  [tv setMarkedText:@"ka" selectedRange:NSMakeRange(2, 0) replacementRange:NSMakeRange(NSNotFound, 0)];
  CHECK(tv.hasMarkedText && NSEqualRanges(tv.markedRange, NSMakeRange(2, 2)));
  nav_ptr_events = 0;
  nav_ptr_move_count = 0;
  nav_ptr_last_kind = -1;
  NSPoint inWin2 = [parent convertPoint:NSMakePoint(120, 60) toView:nil];
  [v mouseMoved:embed_flags_mouse(NSEventTypeMouseMoved, hw, inWin2, 111)];
  CHECK(nav_ptr_move_count >= 1);
  [v mouseDown:embed_flags_mouse(NSEventTypeLeftMouseDown, hw, inWin2, 112)];
  CHECK(nav_ptr_last_kind == 0);
  [v mouseDragged:embed_flags_mouse(NSEventTypeLeftMouseDragged, hw, inWin, 113)];
  [v mouseUp:embed_flags_mouse(NSEventTypeLeftMouseUp, hw, inWin, 114)];
  CHECK(nav_ptr_last_kind == 2);
  [v mouseMoved:embed_flags_mouse(NSEventTypeMouseMoved, hw, inWin2, 115)];
  CHECK(nav_ptr_move_count >= 2);
  CHECK(hw.firstResponder == fe);
  CHECK(tv.hasMarkedText && NSEqualRanges(tv.markedRange, NSMakeRange(2, 2)));
  CHECK([tv.string isEqualToString:@"abka"]);
  [tv unmarkText];
  [hw makeFirstResponder:field];
  [tf removeFromSuperview];

  // 4. off again: a press gives the surface the keys as before
  mb_embed_set_flags(wid, 0);
  CHECK(v.acceptsFirstResponder && ![v acceptsFirstMouse:ask]);
  [v mouseDown:embed_flags_mouse(NSEventTypeLeftMouseDown, hw, inWin, 103)];
  [v mouseUp:embed_flags_mouse(NSEventTypeLeftMouseUp, hw, inWin, 104)];
  CHECK(hw.firstResponder == v);

  // 5. non-activating turned on while it has the keys: the window takes them; both flags at once
  mb_embed_set_flags(wid, MB_EMBED_NON_ACTIVATING | MB_EMBED_CLICK_THROUGH);
  CHECK(slot.embedFlags == (MB_EMBED_NON_ACTIVATING | MB_EMBED_CLICK_THROUGH));
  CHECK(hw.firstResponder != v && hw.firstResponder == hw);
  CHECK([box hitTest:mid] == nil && [v hitTest:mid] == nil && !v.acceptsFirstResponder);
  // (click-through only, from both: the keys not given back by it)
  mb_embed_set_flags(wid, MB_EMBED_CLICK_THROUGH);
  CHECK(v.acceptsFirstResponder && hw.firstResponder == hw && [box hitTest:mid] == nil);
  // (all bits: the known ones)
  mb_embed_set_flags(wid, -1);
  CHECK(slot.embedFlags == MB_EMBED_FLAGS_MASK);

  // 6. left alone: no surface (0, negative, out of range, free), outside embed mode
  mb_embed_set_flags(wid, 0);
  mb_embed_set_flags(0, MB_EMBED_FLAGS_MASK);
  mb_embed_set_flags(-1, MB_EMBED_FLAGS_MASK);
  mb_embed_set_flags(MB_WINS, MB_EMBED_FLAGS_MASK);
  mb_embed_set_flags(MB_WINS - 1, MB_EMBED_FLAGS_MASK);
  CHECK(slot.embedFlags == 0 && win_slot_of(0).embedFlags == 0);
  embed_mode = NO;
  mb_embed_set_flags(wid, MB_EMBED_CLICK_THROUGH);
  CHECK(slot.embedFlags == 0 && [box hitTest:mid] == v);
  embed_mode = YES;

  // 7. mb_embed_attach: a surface with no flags
  NSView *parent2 = [[NSView alloc] initWithFrame:NSMakeRect(0, 40, 300, 160)];
  [content addSubview:parent2];
  int32_t wid2 = mb_embed_attach((__bridge void *)parent2, 0);
  CHECK(wid2 > 0 && wid2 != wid);
  MBWinSlot *slot2 = wid2 > 0 ? win_slot_of(wid2) : nil;
  CHECK(slot2 && slot2.embedFlags == 0 && [slot2.box isKindOfClass:[MBEmbedBox class]] &&
        !((MBEmbedBox *)slot2.box).clickThrough);
  CHECK([slot2.box hitTest:mid] == slot2.view && slot2.view.acceptsFirstResponder);

  if (wid2 > 0) mb_embed_detach(wid2);
  if (wid > 0) mb_embed_detach(wid);
  CHECK(wid <= 0 || win_slot_of(wid) == nil);
  // (a detached view asks no slot: no flags)
  CHECK(mac_view_embed_flags(v) == 0 && v.acceptsFirstResponder);
  [hw close];
  test_views_pass_through_override = saved_pass;
  embed_mode = saved_embed;
  mb_cb = saved_mb;
  win_use(saved_active);
}

@interface MBTestFlippedHostView : NSView
@end
@implementation MBTestFlippedHostView
- (BOOL)isFlipped { return YES; }
@end

static void test_mac_embed_hit_rects(void) {
  mb_pointer_fn saved_ptr = mb_cb.pointer;
  BOOL saved_embed = embed_mode;
  int saved_pass = test_views_pass_through_override;
  int saved_active = win_active;
  mb_cb.pointer = nav_test_pointer_cb;
  test_views_pass_through_override = 0;
  embed_mode = YES;

  // 1. Cached before attaching to an NSWindow (no crash, no window-level monitors)
  int32_t widPre = mb_embed_attach_ex(NULL, 1, 0);
  CHECK(widPre > 0 && widPre < MB_WINS);
  MBWinSlot *slotPre = win_slot_of(widPre);
  CHECK(slotPre && slotPre.embedded && slotPre.win == nil);
  double r1[4] = {24.0, 20.0, 80.0, 40.0};
  mb_host_window_set_hit_rects(widPre, r1, 1);
  CHECK(slotPre->hitRects.active == 1 && slotPre->hitRects.n == 1);
  CHECK(mac_hit_global_monitor == nil && mac_hit_local_monitor == nil);
  mb_embed_detach(widPre);

  // 2. Non-flipped parent with a sibling host NSView below the embedded surface
  NSWindow *hw = [[NSWindow alloc] initWithContentRect:NSMakeRect(0, 0, 240, 160)
                                             styleMask:NSWindowStyleMaskTitled
                                               backing:NSBackingStoreBuffered
                                                 defer:NO];
  hw.releasedWhenClosed = NO;
  NSView *parent = hw.contentView;
  NSView *sibling = [[NSView alloc] initWithFrame:parent.bounds];
  [parent addSubview:sibling];
  int32_t wid = mb_embed_attach_ex((__bridge void *)parent, 1, 0);
  CHECK(wid > 0 && wid < MB_WINS);
  MBWinSlot *slot = win_slot_of(wid);
  CHECK(slot && slot.embedded && slot.view && slot.box);
  MBView *v = slot.view;
  NSView *box = slot.box;

  mb_host_window_set_hit_rects(wid, r1, 1);
  CHECK(slot->hitRects.active == 1 && slot->hitRects.n == 1);
  CHECK(hw.ignoresMouseEvents == NO);
  CHECK(mac_hit_global_monitor == nil && mac_hit_local_monitor == nil);
  // Non-flipped 240x160: logical y_top in [20, 60) -> y_bottom in (100, 140].
  CHECK([box hitTest:NSMakePoint(50.0, 120.0)] == v);
  CHECK([parent hitTest:NSMakePoint(50.0, 120.0)] == v);
  CHECK([box hitTest:NSMakePoint(50.0, 40.0)] == nil);
  CHECK([parent hitTest:NSMakePoint(50.0, 40.0)] == sibling);
  // Half-open edges x == 104 and y_top == 60 (y_bottom == 100) pass through.
  CHECK([box hitTest:NSMakePoint(104.0, 120.0)] == nil);
  CHECK([box hitTest:NSMakePoint(50.0, 100.0)] == nil);
  // Active press via real mouse events keeps embedded surface clickable outside the rect until release.
  NSEvent *leftDown = [NSEvent mouseEventWithType:NSEventTypeLeftMouseDown
                                         location:NSMakePoint(50.0, 120.0)
                                    modifierFlags:0
                                        timestamp:1.0
                                     windowNumber:hw.windowNumber
                                          context:nil
                                      eventNumber:1
                                       clickCount:1
                                         pressure:1.0];
  NSEvent *leftUp = [NSEvent mouseEventWithType:NSEventTypeLeftMouseUp
                                       location:NSMakePoint(50.0, 40.0)
                                  modifierFlags:0
                                      timestamp:1.1
                                   windowNumber:hw.windowNumber
                                        context:nil
                                    eventNumber:2
                                     clickCount:1
                                       pressure:0.0];
  [v mouseDown:leftDown];
  CHECK([box hitTest:NSMakePoint(50.0, 40.0)] == v);
  [v mouseUp:leftUp];
  CHECK([box hitTest:NSMakePoint(50.0, 40.0)] == nil);
  // Right button press/release and windowDidResignKey reset also clear drag state.
  NSEvent *rightDown = [NSEvent mouseEventWithType:NSEventTypeRightMouseDown
                                          location:NSMakePoint(50.0, 120.0)
                                     modifierFlags:0
                                         timestamp:1.2
                                      windowNumber:hw.windowNumber
                                           context:nil
                                       eventNumber:3
                                        clickCount:1
                                          pressure:1.0];
  NSEvent *rightUp = [NSEvent mouseEventWithType:NSEventTypeRightMouseUp
                                        location:NSMakePoint(50.0, 40.0)
                                   modifierFlags:0
                                       timestamp:1.3
                                    windowNumber:hw.windowNumber
                                         context:nil
                                     eventNumber:4
                                      clickCount:1
                                        pressure:0.0];
  [v rightMouseDown:rightDown];
  CHECK([box hitTest:NSMakePoint(50.0, 40.0)] == v);
  [v rightMouseUp:rightUp];
  CHECK([box hitTest:NSMakePoint(50.0, 40.0)] == nil);
  [v mouseDown:leftDown];
  CHECK([box hitTest:NSMakePoint(50.0, 40.0)] == v);
  [NSNotificationCenter.defaultCenter postNotificationName:NSWindowDidResignKeyNotification object:hw];
  CHECK([box hitTest:NSMakePoint(50.0, 40.0)] == nil);
  // Click-through enabled while pressed clears drag state.
  [v mouseDown:leftDown];
  CHECK([box hitTest:NSMakePoint(50.0, 40.0)] == v);
  mb_embed_set_flags(wid, MB_EMBED_CLICK_THROUGH);
  CHECK([box hitTest:NSMakePoint(50.0, 40.0)] == nil);
  mb_embed_set_flags(wid, 0);
  CHECK([box hitTest:NSMakePoint(50.0, 40.0)] == nil);
  // Dynamic update shifts hit rect to a new region.
  double r2[4] = {120.0, 80.0, 60.0, 40.0};
  mb_host_window_set_hit_rects(wid, r2, 1);
  CHECK([parent hitTest:NSMakePoint(50.0, 120.0)] == sibling);
  CHECK([parent hitTest:NSMakePoint(140.0, 60.0)] == v);
  CHECK(hw.ignoresMouseEvents == NO);
  // Empty array restores full-surface hit-testing.
  mb_host_window_set_hit_rects(wid, NULL, 0);
  CHECK(slot->hitRects.active == 0);
  CHECK([parent hitTest:NSMakePoint(50.0, 40.0)] == v);
  mb_embed_detach(wid);
  [hw close];

  // 3. Flipped parent with a sibling host NSView below the embedded surface
  NSWindow *hwF = [[NSWindow alloc] initWithContentRect:NSMakeRect(0, 0, 240, 160)
                                              styleMask:NSWindowStyleMaskTitled
                                                backing:NSBackingStoreBuffered
                                                  defer:NO];
  hwF.releasedWhenClosed = NO;
  MBTestFlippedHostView *fParent = [[MBTestFlippedHostView alloc] initWithFrame:hwF.contentView.bounds];
  NSView *fSibling = [[NSView alloc] initWithFrame:fParent.bounds];
  [fParent addSubview:fSibling];
  [hwF.contentView addSubview:fParent];
  int32_t widF = mb_embed_attach_ex((__bridge void *)fParent, 1, 0);
  CHECK(widF > 0 && widF < MB_WINS);
  MBWinSlot *slotF = win_slot_of(widF);
  mb_host_window_set_hit_rects(widF, r1, 1);
  CHECK(hwF.ignoresMouseEvents == NO);
  CHECK(mac_hit_global_monitor == nil && mac_hit_local_monitor == nil);
  // Flipped 240x160: logical [24, 20, 80, 40] -> inside (50, 40), outside (50, 120) in fParent coords.
  // NSView -hitTest: takes points in the receiver's superview (hwF.contentView) coordinate space.
  NSPoint fIn = [fParent convertPoint:NSMakePoint(50.0, 40.0) toView:fParent.superview];
  NSPoint fOut = [fParent convertPoint:NSMakePoint(50.0, 120.0) toView:fParent.superview];
  CHECK([fParent hitTest:fIn] == slotF.view);
  CHECK([fParent hitTest:fOut] == fSibling);
  mb_host_window_set_hit_rects(widF, NULL, 0);
  CHECK([fParent hitTest:fOut] == slotF.view);
  mb_embed_detach(widF);
  [hwF close];

  test_views_pass_through_override = saved_pass;
  embed_mode = saved_embed;
  mb_cb.pointer = saved_ptr;
  win_use(saved_active);
}

static void test_mac_native_view_canvas_leave(MBView *v0, MBWinSlot *s0) {
  mb_pointer_fn saved_ptr = mb_cb.pointer;
  int saved_pass = test_views_pass_through_override;
  int saved_in_page = test_views_point_in_page_override;
  int saved_page_ta = test_views_page_tracking_override;
  NSView *saved_owned = test_views_owned_view;
  int saved_cursor = s0.cursorKind;
  BOOL saved_hovered = v0.canvasHovered;
  BOOL saved_pending = v0.hoverSyncPending;

  NSWindow *w0 = v0.window;
  BOOL saved_accepts = w0.acceptsMouseMovedEvents;
  w0.acceptsMouseMovedEvents = YES;
  NSView *fakePage = [[NSView alloc] initWithFrame:v0.bounds];
  [w0.contentView addSubview:fakePage positioned:NSWindowBelow relativeTo:v0];
  test_views_owned_view = fakePage;
  test_views_pass_through_override = 0;
  test_views_point_in_page_override = 0;
  test_views_page_tracking_override = 0;
  test_views_sync_hover_calls = 0;
  test_views_clear_hover_calls = 0;
  nav_ptr_events = 0;
  nav_ptr_move_count = 0;
  nav_ptr_leave_count = 0;
  nav_ptr_last_kind = -1;
  v0.canvasHovered = NO;
  v0.hoverSyncPending = NO;
  s0.cursorKind = 0;
  mb_cb.pointer = nav_test_pointer_cb;

  // Keep MBView as firstResponder (the default state before clicking inside a web view) and drive
  // real AppKit -[MBWindow sendEvent:] dispatch so _routeMouseMovedEvent -> firstResponder is exercised.
  [w0 makeFirstResponder:v0];
  CHECK(w0.firstResponder == v0);

  NSPoint inside = NSMakePoint(40, 40);
  NSPoint outside = NSMakePoint(-50, -50);
  NSEvent *moveInside = [NSEvent mouseEventWithType:NSEventTypeMouseMoved
                                           location:inside
                                      modifierFlags:0
                                          timestamp:1.0
                                       windowNumber:w0.windowNumber
                                            context:nil
                                        eventNumber:1
                                         clickCount:0
                                           pressure:0];

  // 1. Real sendEvent: move on canvas -> canvasHovered becomes YES and pointer(1) fires once.
  [w0 sendEvent:moveInside];
  CHECK(v0.canvasHovered == YES);
  CHECK(nav_ptr_move_count == 1 && nav_ptr_last_kind == 1 && nav_ptr_leave_count == 0);
  mb_host_set_cursor(3);
  CHECK(s0.cursorKind == 3);

  // 2. Real sendEvent: move onto embedded native view while v0 is STILL firstResponder:
  //    MUST fire pointer(7, -1, -1, 0) ONCE, reset stale cursor to 0, keep canvasHovered==NO,
  //    and emit ZERO stray pointer(1) moves even though AppKit routes mouseMoved: to firstResponder.
  test_views_pass_through_override = 1;
  test_views_point_in_page_override = 1;
  int syncBefore = test_views_sync_hover_calls;
  [w0 sendEvent:moveInside];
  CHECK(nav_ptr_leave_count == 1);
  CHECK(nav_ptr_move_count == 1);
  CHECK(nav_ptr_last_kind == 7 && nav_ptr_last_x == -1.0 && nav_ptr_last_y == -1.0);
  CHECK(v0.canvasHovered == NO);
  CHECK(s0.cursorKind == 0);
  CHECK(test_views_sync_hover_calls == syncBefore + 1);

  // 3. Subsequent real sendEvent: moves inside embedded native view while v0 is firstResponder MUST NOT
  //    re-fire pointer(7), MUST NOT re-enter canvasHovered, and MUST NOT emit pointer(1).
  [w0 sendEvent:moveInside];
  [w0 sendEvent:moveInside];
  CHECK(nav_ptr_leave_count == 1);
  CHECK(nav_ptr_move_count == 1);
  CHECK(v0.canvasHovered == NO);

  // 4. Leaving the window after already leaving to the native view MUST NOT double-fire pointer(7).
  NSEvent *exitEv = [NSEvent enterExitEventWithType:NSEventTypeMouseExited
                                           location:outside
                                      modifierFlags:0
                                          timestamp:1.5
                                       windowNumber:w0.windowNumber
                                            context:nil
                                        eventNumber:10
                                     trackingNumber:0
                                           userData:NULL];
  [v0 mouseExited:exitEv];
  CHECK(nav_ptr_leave_count == 1);

  // 5. Move back onto canvas overlay covering the native view (in_page=1, pass_through=0):
  //    real sendEvent: dispatches [v0 mouseMoved:], sets canvasHovered=YES, and emits pointer(1).
  test_views_pass_through_override = 0;
  test_views_point_in_page_override = 1;
  [w0 sendEvent:moveInside];
  CHECK(v0.canvasHovered == YES);
  CHECK(nav_ptr_move_count == 2 && nav_ptr_last_kind == 1);

  // 6. Real sendEvent: move onto non-canvas chrome (!on_canvas_or_page, e.g. titlebar / outside v0.bounds)
  //    while v0 is firstResponder: clears page hover, fires pointer(7) once, zero stray pointer(1).
  test_views_pass_through_override = 0;
  test_views_point_in_page_override = 0;
  NSEvent *moveOutside = [NSEvent mouseEventWithType:NSEventTypeMouseMoved
                                            location:outside
                                       modifierFlags:0
                                           timestamp:2.0
                                        windowNumber:w0.windowNumber
                                             context:nil
                                         eventNumber:2
                                          clickCount:0
                                            pressure:0];
  int clearBefore = test_views_clear_hover_calls;
  [w0 sendEvent:moveOutside];
  CHECK(test_views_clear_hover_calls == clearBefore + 1);
  CHECK(nav_ptr_leave_count == 2);
  CHECK(nav_ptr_move_count == 2);
  CHECK(v0.canvasHovered == NO);

  // 7. When another view (embedded web view) holds firstResponder and pointer moves back onto plain
  //    canvas (!in_page, !through), real sendEvent: still delivers mouseMoved: to v0 and re-enters canvas.
  [w0 makeFirstResponder:fakePage];
  test_views_pass_through_override = 0;
  test_views_point_in_page_override = 0;
  [w0 sendEvent:moveInside];
  CHECK(v0.canvasHovered == YES);
  CHECK(nav_ptr_move_count == 3 && nav_ptr_last_kind == 1);
  // Moving back into pass-through web view while fakePage is firstResponder emits pointer(7) once.
  test_views_pass_through_override = 1;
  test_views_point_in_page_override = 1;
  [w0 sendEvent:moveInside];
  CHECK(nav_ptr_leave_count == 3);
  CHECK(nav_ptr_move_count == 3);
  CHECK(v0.canvasHovered == NO);
  [w0 makeFirstResponder:v0];

  // 8. Direct mouseDown onto pass-through native view while canvasHovered==YES fires pointer(7) once.
  test_views_pass_through_override = 0;
  test_views_point_in_page_override = 0;
  [w0 sendEvent:moveInside];
  CHECK(v0.canvasHovered == YES);
  CHECK(nav_ptr_move_count == 4);
  test_views_pass_through_override = 1;
  test_views_point_in_page_override = 1;
  NSEvent *downPage = [NSEvent mouseEventWithType:NSEventTypeLeftMouseDown
                                         location:inside
                                    modifierFlags:0
                                        timestamp:3.0
                                     windowNumber:w0.windowNumber
                                          context:nil
                                      eventNumber:3
                                       clickCount:1
                                         pressure:1.0];
  CHECK(mb_window_send_event_pre(w0, downPage) == NO);
  CHECK(nav_ptr_leave_count == 4);
  CHECK(v0.canvasHovered == NO);

  // 9. Canvas drag releasing (mouseUp:) over a pass-through native view fires pointer(2) then pointer(7).
  test_views_pass_through_override = 0;
  test_views_point_in_page_override = 0;
  [v0 mouseDown:downPage];
  CHECK(v0.canvasHovered == YES);
  test_views_pass_through_override = 1;
  test_views_point_in_page_override = 1;
  NSEvent *upOverPage = [NSEvent mouseEventWithType:NSEventTypeLeftMouseUp
                                           location:inside
                                      modifierFlags:0
                                          timestamp:4.0
                                       windowNumber:w0.windowNumber
                                            context:nil
                                        eventNumber:4
                                         clickCount:1
                                           pressure:0];
  int syncBeforeUp = test_views_sync_hover_calls;
  [v0 mouseUp:upOverPage];
  CHECK(nav_ptr_leave_count == 5);
  CHECK(nav_ptr_last_kind == 7);
  CHECK(v0.canvasHovered == NO);
  CHECK(test_views_sync_hover_calls == syncBeforeUp + 1);

  // 10. Page tracking area mouseEntered while canvasHovered==YES fires pointer(7) once.
  test_views_pass_through_override = 0;
  test_views_point_in_page_override = 0;
  [w0 sendEvent:moveInside];
  CHECK(v0.canvasHovered == YES);
  test_views_pass_through_override = 1;
  test_views_point_in_page_override = 1;
  test_views_page_tracking_override = 1;
  NSTrackingArea *pageTA = [[NSTrackingArea alloc] initWithRect:v0.bounds
                                                        options:NSTrackingMouseEnteredAndExited | NSTrackingActiveAlways
                                                          owner:fakePage
                                                       userInfo:nil];
  MBFakeTrackingEvent *enterPage = [MBFakeTrackingEvent new];
  enterPage.type = NSEventTypeMouseEntered;
  enterPage.locationInWindow = inside;
  enterPage.trackingArea = pageTA;
  CHECK(mb_window_send_event_pre(w0, (NSEvent *)enterPage) == NO);
  CHECK(nav_ptr_leave_count == 6);
  CHECK(v0.canvasHovered == NO);
  test_views_page_tracking_override = 0;

  // 11. Async stationary-cursor hover sync (mb_app_sync_canvas_hover) coalesces pending calls and leaves
  //     canvas when window is not top / pointer is over a pass-through view.
  test_views_pass_through_override = 0;
  test_views_point_in_page_override = 0;
  [w0 sendEvent:moveInside];
  CHECK(v0.canvasHovered == YES);
  test_views_pass_through_override = 1;
  mb_app_sync_canvas_hover(0);
  CHECK(v0.hoverSyncPending == YES);
  mb_app_sync_canvas_hover(0);  // coalesced
  wait_until(^BOOL { return !v0.hoverSyncPending; }, MB_TEST_WAIT_MOST, "the hover sync's dispatch",
             ^NSString * {
               return [NSString stringWithFormat:@"pending %d, leaves %d", v0.hoverSyncPending, nav_ptr_leave_count];
             });
  CHECK(v0.hoverSyncPending == NO);
  CHECK(nav_ptr_leave_count == 7);
  CHECK(v0.canvasHovered == NO);

  // 12. Normal canvas -> window exit fires pointer(7) once.
  test_views_pass_through_override = 0;
  test_views_point_in_page_override = 0;
  [w0 sendEvent:moveInside];
  CHECK(v0.canvasHovered == YES);
  [v0 mouseExited:exitEv];
  CHECK(nav_ptr_leave_count == 8);
  CHECK(v0.canvasHovered == NO);

  // Restore clean state.
  w0.acceptsMouseMovedEvents = saved_accepts;
  [fakePage removeFromSuperview];
  test_views_owned_view = saved_owned;
  test_views_pass_through_override = saved_pass;
  test_views_point_in_page_override = saved_in_page;
  test_views_page_tracking_override = saved_page_ta;
  s0.cursorKind = saved_cursor;
  v0.canvasHovered = saved_hovered;
  v0.hoverSyncPending = saved_pending;
  mb_cb.pointer = saved_ptr;
}

// 20. The system's own hover tip (mb_host_system_tip, @hostapi.system_tip): AppKit's tool tip of the window's view,
// the same code the app runs. (a) What AppKit holds, always: one tool tip of the box, its words the owner's, the same
// said again nothing new, the box or words changed a new one, none none, each window its own. (b) Shown, where this
// session hands a real moved mouse to the view (the app's pointer callback called for it): the tip shown over the box
// the pointer rests in, the box beside it, the words changed under a still pointer, taken away as none is said and as
// the pointer leaves. The app not the active one there, this test's own window alone set to show tips while inactive
// (allowsToolTipsWhenApplicationIsInactive), to see the mechanism; the app's code never sets it. Where no real move
// reaches the view, it says why on one line (with what it saw) and checks no showing.
@interface MBTipProbe : NSResponder
@property(nonatomic) int entered;
@end
@implementation MBTipProbe
- (void)mouseEntered:(NSEvent *)e {
  (void)e;
  self.entered++;
}
@end

static void tip_pump(BOOL (^cond)(void), double timeoutSec) {
  CFTimeInterval deadline = CACurrentMediaTime() + timeoutSec;
  while (!cond() && CACurrentMediaTime() < deadline) {
    NSEvent *e = [NSApp nextEventMatchingMask:NSEventMaskAny
                                    untilDate:[NSDate dateWithTimeIntervalSinceNow:0.01]
                                       inMode:NSDefaultRunLoopMode
                                      dequeue:YES];
    if (e) [NSApp sendEvent:e];
  }
}

// (the words of a view or of what it holds, as shown)
static NSString *tip_words_in(NSView *v) {
  if ([v isKindOfClass:NSTextField.class]) return ((NSTextField *)v).stringValue;
  if ([v isKindOfClass:NSTextView.class]) return ((NSTextView *)v).string;
  for (NSView *c in v.subviews) {
    NSString *w = tip_words_in(c);
    if (w.length) return w;
  }
  id a = v.accessibilityValue ?: v.accessibilityLabel;
  return [a isKindOfClass:NSString.class] ? a : nil;
}

// (the tool tip window AppKit shows now, in this process, and its words; nil none)
static NSWindow *tip_shown(NSString **words) {
  for (NSWindow *w in NSApp.windows) {
    if (!w.isVisible || w.alphaValue <= 0.01) continue;
    if ([NSStringFromClass(w.class) rangeOfString:@"ToolTip"].location == NSNotFound) continue;
    if (words) *words = tip_words_in(w.contentView);
    return w;
  }
  if (words) *words = nil;
  return nil;
}

// (the pointer put at `p` in view `v` and a move there handed to the window server, as a person's)
static void tip_point(MBView *v, NSPoint p) {
  NSPoint s = [v.window convertPointToScreen:[v convertPoint:p toView:nil]];
  CGFloat top = NSScreen.screens.firstObject.frame.size.height;
  CGPoint q = CGPointMake(s.x, top - s.y);
  CGWarpMouseCursorPosition(q);
  CGEventRef ev = CGEventCreateMouseEvent(NULL, kCGEventMouseMoved, q, kCGMouseButtonLeft);
  if (ev) {
    CGEventPost(kCGHIDEventTap, ev);
    CFRelease(ev);
  }
}

static void tip_say(NSString *words, NSRect box) {
  const char *u = words.UTF8String;
  mb_host_system_tip(u, (int64_t)strlen(u), box.origin.x, box.origin.y, box.size.width, box.size.height);
}

static int tip_pointer_calls;
static void tip_pointer_cb(int32_t wid, int32_t kind, double x, double y, int32_t button) {
  (void)wid, (void)kind, (void)x, (void)y, (void)button;
  tip_pointer_calls++;
}
static void tip_wheel_cb(int32_t wid, double x, double y, double dx, double dy, int32_t phase) {
  (void)wid, (void)x, (void)y, (void)dx, (void)dy, (void)phase;
}
static void tip_text_cb(int32_t wid, int32_t kind, moonbit_string_t s, int32_t a, int32_t b) { (void)wid, (void)kind, (void)s, (void)a, (void)b; }

static void test_mac_system_tip(MBView *v0, MBWinSlot *s0) {
  int back = win_active;
  // (what a real mouse over the window hands the app: the app's own callbacks, as a run has them; put back after)
  mb_callbacks saved_cb = mb_cb;
  mb_cb.pointer = tip_pointer_cb;
  mb_cb.wheel = tip_wheel_cb;
  mb_cb.text = tip_text_cb;
  if (!mb_cb.key) mb_cb.key = dummy_key;
  if (!mb_cb.frame) mb_cb.frame = dummy_frame;
  win_use(0);
  // (a) what AppKit holds
  NSRect a = NSMakeRect(10, 20, 80, 40);
  tip_say(@"Alice 张", a);
  NSToolTipTag tag = s0.tipTag;
  MBTipOwner *owner = s0.tipOwner;
  CHECK(tag != 0 && owner != nil);
  CHECK(NSEqualRects(owner.box, a));
  CHECK([[owner view:v0 stringForToolTip:tag point:NSMakePoint(20, 30) userData:NULL] isEqualToString:@"Alice 张"]);
  tip_say(@"Alice 张", a);
  CHECK(s0.tipTag == tag && s0.tipOwner == owner);
  tip_say(@"Alice 张", NSMakeRect(90, 20, 80, 40));
  CHECK(s0.tipTag != 0 && s0.tipOwner != owner && NSEqualRects(s0.tipOwner.box, NSMakeRect(90, 20, 80, 40)));
  owner = s0.tipOwner;
  tip_say(@"Bob", NSMakeRect(90, 20, 80, 40));
  CHECK(s0.tipOwner != owner && [s0.tipOwner.text isEqualToString:@"Bob"]);
  mb_host_system_tip("", 0, 0, 0, 0, 0);
  CHECK(s0.tipTag == 0 && s0.tipOwner == nil);
  mb_host_system_tip("x", 1, 0, 0, 0, 10);
  CHECK(s0.tipTag == 0 && s0.tipOwner == nil);

  // (b) shown: its own window, in front
  NSRect frame = NSMakeRect(200, 200, 400, 200);
  MBWindow *w = [[MBWindow alloc] initWithContentRect:frame
                                            styleMask:NSWindowStyleMaskTitled
                                              backing:NSBackingStoreBuffered
                                                defer:NO];
  NSView *box = [[NSView alloc] initWithFrame:NSMakeRect(0, 0, 400, 200)];
  MBView *v = [[MBView alloc] initWithFrame:NSMakeRect(0, 0, 400, 200)];
  v.wid = 9;
  [box addSubview:v];
  w.contentView = box;
  MBWinSlot *s = [MBWinSlot new];
  s.wid = 9;
  s.win = w;
  s.box = box;
  s.view = v;
  s.a11yNodes = [NSMutableDictionary new];
  s.a11yElements = [NSMutableDictionary new];
  win_slot_set(9, s);
  win_use(9);
  // (each window its own: the first's none, this one's its own)
  tip_say(@"Ninth", NSMakeRect(0, 0, 10, 10));
  CHECK(s.tipTag != 0 && s0.tipTag == 0);
  mb_host_system_tip("", 0, 0, 0, 0, 0);
  CHECK(s.tipTag == 0);

  [NSApp setActivationPolicy:NSApplicationActivationPolicyRegular];
  [w makeKeyAndOrderFront:nil];
  [NSApp activateIgnoringOtherApps:YES];
  // (a mouse's move over the view handed to it as AppKit hands one, here and on a runner alike: the app's callbacks
  // take it, nothing in the test left unset)
  NSEvent *moved = [NSEvent mouseEventWithType:NSEventTypeMouseMoved location:NSMakePoint(60, 130) modifierFlags:0
                                     timestamp:NSProcessInfo.processInfo.systemUptime windowNumber:w.windowNumber
                                       context:nil eventNumber:0 clickCount:0 pressure:0];
  [v mouseEntered:moved];
  [v mouseMoved:moved];
  [v mouseExited:moved];
  CHECK(tip_pointer_calls > 0);
  MBTipProbe *probe = [MBTipProbe new];
  int real_calls = 0;
  // Without Accessibility permission, CGEventPost(kCGHIDEventTap, ...) cannot deliver real events,
  // so avoid waiting through two 2s timeouts before taking the existing SKIP path below.
  if (AXIsProcessTrusted()) {
    // (activated as a run is, waited for: AppKit shows no tool tip for an app not active)
    tip_pump(^BOOL { return NSApp.isActive; }, 2.0);
    NSTrackingArea *ta = [[NSTrackingArea alloc]
        initWithRect:NSMakeRect(300, 100, 60, 60)
             options:NSTrackingMouseEnteredAndExited | NSTrackingActiveAlways
               owner:probe
            userInfo:nil];
    [v addTrackingArea:ta];
    tip_pump(^BOOL { return NO; }, 0.3);
    // (whether a person's move reaches this view: the app's pointer callback called by AppKit for a real event)
    int calls_before = tip_pointer_calls;
    tip_point(v, NSMakePoint(330, 130));
    tip_pump(^BOOL { return tip_pointer_calls > calls_before; }, 2.0);
    real_calls = tip_pointer_calls - calls_before;
    [v removeTrackingArea:ta];
  }
  void (^diag)(const char *) = ^(const char *at) {
    NSDictionary *sd = CFBridgingRelease(CGSessionCopyCurrentDictionary());
    NSPoint m = NSEvent.mouseLocation;
    NSMutableArray *classes = [NSMutableArray array];
    for (NSWindow *x in NSApp.windows)
      [classes addObject:[NSString stringWithFormat:@"%@%s", NSStringFromClass(x.class), x.isVisible ? "(visible)" : ""]];
    printf("mac_system_tip: diag[%s]: real pointer events=%d (all %d), tracking entered=%d, app active=%d, window key=%d "
           "visible=%d, mouse=(%.0f,%.0f) window frame=%s, screen locked=%s, may post events=%d, windows=%s\n",
           at, real_calls, tip_pointer_calls, probe.entered, (int)NSApp.isActive, (int)w.isKeyWindow, (int)w.isVisible,
           m.x, m.y, NSStringFromRect(w.frame).UTF8String,
           [[sd[@"CGSSessionScreenIsLocked"] description] UTF8String] ?: "(none)", (int)AXIsProcessTrusted(),
           [classes componentsJoinedByString:@", "].UTF8String);
  };
  diag("probe");
  if (real_calls == 0) {
    printf("mac_system_tip: SKIP shown checks: no real mouse event reached the view (see diag[probe])\n");
  } else {
    // (an app a runner does not let come to the front: this test's own window alone shows tips while inactive, so the
    // mechanism under test is seen; the app's code never sets it: the system's way)
    BOOL active = NSApp.isActive;
    if (!active) w.allowsToolTipsWhenApplicationIsInactive = YES;
    printf("mac_system_tip: shown checks under %s\n",
           active ? "the app active" : "the app inactive + the test window's allowsToolTipsWhenApplicationIsInactive");
    NSRect ra = NSMakeRect(20, 40, 100, 60), rb = NSMakeRect(120, 40, 100, 60);
    __block NSString *seen = nil;
    BOOL (^shows)(NSString *) = ^BOOL(NSString *want) {
      NSString *t = nil;
      NSWindow *tw = tip_shown(&t);
      seen = t;
      return tw && [t isEqualToString:want];
    };
    // (resting in A: shown at the system's own delay, measured as it is)
    tip_point(v, NSMakePoint(60, 70));
    tip_say(@"Tip A", ra);
    CFTimeInterval t0 = CACurrentMediaTime();
    tip_pump(^BOOL { return shows(@"Tip A"); }, 3.0);
    CFTimeInterval waited = CACurrentMediaTime() - t0;
    printf("mac_system_tip: A: %s after %.0f ms (AppKit's own initial delay, unchanged)\n", seen.UTF8String ?: "(nothing)",
           waited * 1000);
    if (!shows(@"Tip A")) diag("A");
    CHECK(shows(@"Tip A"));
    // (the rest at a short delay, said in this process's own defaults only)
    [[NSUserDefaults standardUserDefaults] registerDefaults:@{@"NSInitialToolTipDelay" : @150}];
    // (straight on to B beside it)
    tip_point(v, NSMakePoint(160, 70));
    tip_say(@"Tip B", rb);
    t0 = CACurrentMediaTime();
    tip_pump(^BOOL { return shows(@"Tip B"); }, 2.0);
    printf("mac_system_tip: A to B: %s after %.0f ms\n", seen.UTF8String ?: "(nothing)", (CACurrentMediaTime() - t0) * 1000);
    if (!shows(@"Tip B")) diag("A to B");
    CHECK(shows(@"Tip B"));
    // (its words changed under the still pointer)
    tip_say(@"Tip B (changed)", rb);
    t0 = CACurrentMediaTime();
    tip_pump(^BOOL { return shows(@"Tip B (changed)"); }, 2.0);
    printf("mac_system_tip: words changed: %s after %.0f ms\n", seen.UTF8String ?: "(nothing)",
           (CACurrentMediaTime() - t0) * 1000);
    if (!shows(@"Tip B (changed)")) diag("words changed");
    CHECK(shows(@"Tip B (changed)"));
    // (none said: taken away)
    mb_host_system_tip("", 0, 0, 0, 0, 0);
    tip_pump(^BOOL { return tip_shown(NULL) == nil; }, 2.0);
    if (tip_shown(NULL)) diag("none said");
    CHECK(tip_shown(NULL) == nil);
    // (said again, then the pointer gone out of the window: taken away by AppKit itself)
    tip_say(@"Tip B", rb);
    tip_pump(^BOOL { return shows(@"Tip B"); }, 2.0);
    if (!shows(@"Tip B")) diag("said again");
    CHECK(shows(@"Tip B"));
    tip_point(v, NSMakePoint(-60, 70));
    tip_pump(^BOOL { return tip_shown(NULL) == nil; }, 2.0);
    if (tip_shown(NULL)) diag("pointer out");
    CHECK(tip_shown(NULL) == nil);
    printf("mac_system_tip: shown checks ran (%d pointer events handed to the app)\n", tip_pointer_calls);
  }
  mb_host_system_tip("", 0, 0, 0, 0, 0);
  [w orderOut:nil];
  win_slot_remove(9);
  win_use(back);
  mb_cb = saved_cb;
}

// Hide to tray (@hostapi.set_hide_to_tray): the first window minimized goes to the tray (no Genie), the app out of the
// Dock only once the window is ordered out (after a full-screen exit), back in it as the window is brought back; the
// tray's panel keeps it out; never without a tray icon; only the Dock exit it made is undone.
// (each telling of the app's state, f3: how many said the first put away, op 8's | 4)
static int put_away_tells;
static void count_put_away_tells(int32_t s) {
  (void)s;
  if (mb_host_windows(8, 0, mb_string_from_ns(@"")) & 4) put_away_tells++;
}

static void test_hide_to_tray(MBView *v0, MBWinSlot *s0) {
  NSWindow *saved_win = s0.win;
  BOOL saved_started = host_run_started;
  int saved_embed = embed_mode;
  int saved_pending = dock_visible_pending;
  NSApplicationActivationPolicy saved_policy = NSApp.activationPolicy;
  BOOL saved_bundle = fake_in_bundle;
  BOOL had_tray = tray_item != nil;
  if (!had_tray)
    mb_host_menu_setup(mb_string_from_ns(
        @"[{\"role\":\"tray\",\"macos\":true,\"title\":\"T\",\"items\":[{\"title\":\"Quit\",\"role\":\"quit\"}]}]"));
  CHECK(tray_item != nil);
  embed_mode = 0;
  host_run_started = YES;
  dock_visible_pending = -1;
  fake_in_bundle = YES;
  hide_to_tray_enabled = 0;
  tray_demoted = NO;
  [NSApp setActivationPolicy:NSApplicationActivationPolicyRegular];

  MockTrayWindow *mw = [[MockTrayWindow alloc] initWithContentRect:NSMakeRect(0, 0, 400, 300)
                                                         styleMask:NSWindowStyleMaskTitled | NSWindowStyleMaskClosable |
                                                                   NSWindowStyleMaskMiniaturizable
                                                           backing:NSBackingStoreBuffered
                                                             defer:YES];
  mw.delegate = app_delegate;
  s0.win = mw;
  void (^reset)(void) = ^{
    mw.mockVisible = YES;
    mw.mockMini = NO;
    mw.orderOutCalls = 0;
    cancel_pending_hide(s0);
    window_hidden = 0;
    put_away_at = 0;
    first_put_away = 0;
  };

  // a. Off (the default): minimize is the system's; nothing leaves the Dock.
  reset();
  CHECK(mac_minimize_to_tray(mw) == NO);
  CHECK(NSApp.activationPolicy == NSApplicationActivationPolicyRegular);

  // b. Turned on with the window shown: nothing changes yet.
  mb_host_set_hide_to_tray(1);
  CHECK(hide_to_tray_enabled == 1);
  CHECK(NSApp.activationPolicy == NSApplicationActivationPolicyRegular && tray_demoted == NO);

  // c. Minimized (MBWindow miniaturize:): ordered out instead, then Accessory.
  [mw miniaturize:nil];
  CHECK(mw.orderOutCalls == 1 && mw.mockVisible == NO && mw.mockMini == NO);
  CHECK(window_hidden == 1);
  CHECK(NSApp.activationPolicy == NSApplicationActivationPolicyAccessory && tray_demoted == YES);
  // only the first window: another window of the run minimizes as before
  {
    MockStateWindow *ow = [[MockStateWindow alloc] initWithContentRect:NSMakeRect(0, 0, 100, 100)
                                                             styleMask:NSWindowStyleMaskTitled
                                                               backing:NSBackingStoreBuffered
                                                                 defer:YES];
    CHECK(mac_minimize_to_tray(ow) == NO);
  }

  // d. The tray's panel brought front keeps the app out of the Dock.
  MBWinSlot *ps = [MBWinSlot new];
  ps.wid = 7;
  ps.panel = YES;
  MockFullScreenWindow *pw = [[MockFullScreenWindow alloc] initWithContentRect:NSMakeRect(0, 0, 200, 200)
                                                                     styleMask:NSWindowStyleMaskBorderless
                                                                       backing:NSBackingStoreBuffered
                                                                         defer:YES];
  ps.win = pw;
  ps.view = v0;
  win_slot_set(7, ps);
  bring_slot_front(ps);
  CHECK(pw.mockVisible == YES);
  CHECK(NSApp.activationPolicy == NSApplicationActivationPolicyAccessory && tray_demoted == YES);
  win_slot_remove(7);

  // e. Brought back (tray, notification, link): Regular before ordered front, window_hidden cleared, and the
  // activation asked again on the next turn of the run loop.
  bring_back();
  CHECK(NSApp.activationPolicy == NSApplicationActivationPolicyRegular && tray_demoted == NO);
  CHECK(mw.mockVisible == YES && window_hidden == 0);
  drain_main_queue();
  CHECK(mw.mockVisible == YES);

  // f. Closed (an app bundle's put away): ordered out, then Accessory; a regular window beside it shown keeps the Dock.
  reset();
  MBWinSlot *rs = [MBWinSlot new];
  rs.wid = 8;
  MockFullScreenWindow *rw = [[MockFullScreenWindow alloc] initWithContentRect:NSMakeRect(0, 0, 200, 200)
                                                                     styleMask:NSWindowStyleMaskTitled
                                                                       backing:NSBackingStoreBuffered
                                                                         defer:YES];
  rw.mockVisible = YES;
  rs.win = rw;
  rs.view = v0;
  win_slot_set(8, rs);
  // (the window beside it asked with itself in place, the first in place again after)
  mb_host_set_window_close(keep_window_close);
  CHECK([app_delegate windowShouldClose:rw] == NO && close_asked_in == 8 && win_active == 0);
  mb_host_set_window_close(NULL);
  CHECK([app_delegate windowShouldClose:rw] == YES);
  CHECK([app_delegate windowShouldClose:mw] == NO);
  CHECK(mw.orderOutCalls == 1 && put_away_at != 0);
  CHECK(NSApp.activationPolicy == NSApplicationActivationPolicyRegular && tray_demoted == NO);
  win_slot_remove(8);
  bring_back();
  reset();
  CHECK([app_delegate windowShouldClose:mw] == NO);
  CHECK(mw.orderOutCalls == 1);
  CHECK(NSApp.activationPolicy == NSApplicationActivationPolicyAccessory && tray_demoted == YES);
  // f2. Put away by its person: window_state_id's | 4, kept as a window beside it (the tray's panel) comes front with
  // no window of the run seen before it (which lets go of put_away_at's time), gone only as the first is brought back.
  CHECK((mb_host_windows(8, 0, mb_string_from_ns(@"")) & 4) != 0);
  {
    MBWinSlot *fs = [MBWinSlot new];
    fs.wid = 7;
    fs.panel = YES;
    MockFullScreenWindow *fw = [[MockFullScreenWindow alloc] initWithContentRect:NSMakeRect(0, 0, 200, 200)
                                                                       styleMask:NSWindowStyleMaskBorderless
                                                                         backing:NSBackingStoreBuffered
                                                                           defer:YES];
    fs.win = fw;
    fs.view = v0;
    win_slot_set(7, fs);
    window_seen = 0;
    bring_slot_front(fs);
    CHECK(fw.mockVisible == YES && put_away_at == 0);
    CHECK((mb_host_windows(8, 0, mb_string_from_ns(@"")) & 4) != 0);
    win_slot_remove(7);
  }
  // f3. Its going told first, the window still visible (a resign-key notification inside orderOut:): put away all the
  // same, and told with | 4 once.
  bring_back();
  reset();
  {
    void (*saved_cb)(int32_t) = state_cb;
    put_away_tells = 0;
    state_cb = count_put_away_tells;
    mw.tellBeforeOut = YES;
    CHECK([app_delegate windowShouldClose:mw] == NO);
    mw.tellBeforeOut = NO;
    state_cb = saved_cb;
    CHECK(mw.orderOutCalls == 1);
    CHECK((mb_host_windows(8, 0, mb_string_from_ns(@"")) & 4) != 0);
    CHECK(put_away_tells == 1);
  }

  // g. Turned off while in the tray: back in the Dock at once, the window left hidden.
  mb_host_set_hide_to_tray(0);
  CHECK(NSApp.activationPolicy == NSApplicationActivationPolicyRegular && tray_demoted == NO);
  CHECK(mw.mockVisible == NO);
  CHECK(mac_minimize_to_tray(mw) == NO);

  // h. Turned on with the window already hidden: to the tray now. set_dock_visible(false) then makes Accessory the
  // app's own: brought back, it stays out of the Dock.
  mb_host_set_hide_to_tray(1);
  CHECK(NSApp.activationPolicy == NSApplicationActivationPolicyAccessory && tray_demoted == YES);
  mb_host_set_dock_visible(0);
  CHECK(tray_demoted == NO);
  bring_back();
  CHECK(NSApp.activationPolicy == NSApplicationActivationPolicyAccessory);
  mb_host_set_dock_visible(1);
  CHECK(NSApp.activationPolicy == NSApplicationActivationPolicyRegular);
  dock_visible_pending = -1;

  // i. Turned on with the window minimized: out of the Dock's minimized windows (ordered out), then Accessory.
  reset();
  mb_host_set_hide_to_tray(0);
  mw.mockMini = YES;
  mb_host_set_hide_to_tray(1);
  CHECK(mw.orderOutCalls == 1 && window_hidden == 1);
  CHECK(NSApp.activationPolicy == NSApplicationActivationPolicyAccessory && tray_demoted == YES);
  bring_back();
  CHECK(NSApp.activationPolicy == NSApplicationActivationPolicyRegular && mw.mockMini == NO && mw.mockVisible == YES);

  // j. No tray icon: minimize stays the system's, a hidden window keeps the Dock (never out of reach).
  reset();
  NSStatusItem *saved_tray = tray_item;
  tray_item = nil;
  CHECK(mac_minimize_to_tray(mw) == NO);
  mb_host_window_hide();
  CHECK(mw.orderOutCalls == 1);
  CHECK(NSApp.activationPolicy == NSApplicationActivationPolicyRegular && tray_demoted == NO);
  tray_item = saved_tray;
  bring_back();

  // k. Full screen: closed, the Dock left only after the window has left its Space and is ordered out.
  reset();
  MockFullScreenWindow *fw = [[MockFullScreenWindow alloc]
      initWithContentRect:NSMakeRect(0, 0, 400, 300)
                styleMask:NSWindowStyleMaskTitled | NSWindowStyleMaskClosable | NSWindowStyleMaskResizable
                  backing:NSBackingStoreBuffered
                    defer:YES];
  fw.delegate = app_delegate;
  fw.mockVisible = YES;
  fw.mockFullScreen = YES;
  s0.win = fw;
  s0.fullScreenOn = YES;
  s0.fullScreenEntering = NO;
  s0.fullScreenExiting = NO;
  CHECK([app_delegate windowShouldClose:fw] == NO);
  CHECK(fw.toggleFullScreenCalls == 1 && fw.orderOutCalls == 0);
  CHECK(NSApp.activationPolicy == NSApplicationActivationPolicyRegular && tray_demoted == NO);
  // (a turn on mid-exit waits for it too)
  mb_host_set_hide_to_tray(1);
  CHECK(NSApp.activationPolicy == NSApplicationActivationPolicyRegular);
  fw.mockFullScreen = NO;
  [[NSNotificationCenter defaultCenter] postNotificationName:NSWindowDidExitFullScreenNotification object:fw];
  CHECK(fw.orderOutCalls == 1);
  CHECK(NSApp.activationPolicy == NSApplicationActivationPolicyAccessory && tray_demoted == YES);
  bring_back();
  CHECK(NSApp.activationPolicy == NSApplicationActivationPolicyRegular && tray_demoted == NO);
  drain_main_queue();

  // m. A regular window of the run shown while the first is in the tray (window_set_visible): the Dock back first; the
  // last such hidden again: out of it again. A panel shown so leaves the app out of the Dock.
  reset();
  s0.win = mw;
  s0.fullScreenOn = NO;
  mb_host_window_hide();
  CHECK(NSApp.activationPolicy == NSApplicationActivationPolicyAccessory && tray_demoted == YES);
  {
    MBWinSlot *ms = [MBWinSlot new];
    ms.wid = 9;
    MockFullScreenWindow *mwin = [[MockFullScreenWindow alloc] initWithContentRect:NSMakeRect(0, 0, 200, 200)
                                                                         styleMask:NSWindowStyleMaskTitled
                                                                           backing:NSBackingStoreBuffered
                                                                             defer:YES];
    ms.win = mwin;
    ms.view = [MBView new];
    win_slot_set(9, ms);
    MBWinSlot *pp = [MBWinSlot new];
    pp.wid = 10;
    pp.panel = YES;
    MockFullScreenWindow *pwin = [[MockFullScreenWindow alloc] initWithContentRect:NSMakeRect(0, 0, 200, 200)
                                                                         styleMask:NSWindowStyleMaskBorderless
                                                                           backing:NSBackingStoreBuffered
                                                                             defer:YES];
    pp.win = pwin;
    pp.view = [MBView new];
    win_slot_set(10, pp);
    mb_host_window_set_visible(10, 1);
    CHECK(pwin.mockVisible == YES);
    CHECK(NSApp.activationPolicy == NSApplicationActivationPolicyAccessory && tray_demoted == YES);
    mb_host_window_set_visible(9, 1);
    CHECK(mwin.mockVisible == YES);
    CHECK(NSApp.activationPolicy == NSApplicationActivationPolicyRegular && tray_demoted == NO);
    mb_host_window_set_visible(9, 0);
    CHECK(mwin.mockVisible == NO);
    CHECK(NSApp.activationPolicy == NSApplicationActivationPolicyAccessory && tray_demoted == YES);
    // (closed instead: the same)
    mb_host_window_set_visible(9, 1);
    CHECK(NSApp.activationPolicy == NSApplicationActivationPolicyRegular);
    mwin.mockVisible = NO;
    win_closed(9);
    CHECK(NSApp.activationPolicy == NSApplicationActivationPolicyAccessory && tray_demoted == YES);
    mb_host_window_set_visible(10, 0);
    win_slot_remove(10);

    // n. Brought back from the tray: the second activation a turn later fronts the first again, unless another window
    // was brought front after it (front_gen).
    mw.makeKeyCalls = 0;
    // (a block queued after bring_back's has run once this one has: the main queue is FIFO)
    void (^drain_main)(void) = ^{
      __block BOOL drained = NO;
      dispatch_async(dispatch_get_main_queue(), ^{ drained = YES; });
      wait_until(^BOOL { return drained; }, MB_TEST_WAIT_MOST, "the main queue drained", nil);
      CHECK(drained);
    };
    bring_back();
    CHECK(mw.makeKeyCalls == 1);
    drain_main();
    CHECK(mw.makeKeyCalls == 2);
    mb_host_window_hide();
    CHECK(tray_demoted == YES);
    win_slot_set(9, ms);
    mwin.mockVisible = NO;
    mw.makeKeyCalls = 0;
    bring_back();
    mb_host_window_set_visible(9, 1);
    drain_main();
    CHECK(mw.makeKeyCalls == 1);
    mwin.mockVisible = NO;
    win_slot_remove(9);
  }

  // o. window_show on a minimized first window: deminiaturized and fronted.
  reset();
  mb_host_set_hide_to_tray(0);
  mw.mockMini = YES;
  mb_host_window_show();
  CHECK(mw.mockMini == NO && mw.mockVisible == YES);
  mb_host_set_hide_to_tray(1);

  // l. The tray icon taken away while the window is in the tray: back in the Dock, whose icon brings it back.
  if (!had_tray) {
    reset();
    s0.win = mw;
    mb_host_window_hide();
    CHECK(NSApp.activationPolicy == NSApplicationActivationPolicyAccessory && tray_demoted == YES);
    mb_host_menu_setup(mb_string_from_ns(@"[]"));
    CHECK(tray_item == nil);
    CHECK(NSApp.activationPolicy == NSApplicationActivationPolicyRegular && tray_demoted == NO);
    bring_back();
  }

  fw.delegate = nil;
  mw.delegate = nil;
  s0.win = saved_win;
  s0.fullScreenOn = NO;
  cancel_pending_hide(s0);
  window_hidden = 0;
  put_away_at = 0;
  hide_to_tray_enabled = 0;
  tray_demoted = NO;
  host_run_started = saved_started;
  embed_mode = saved_embed;
  dock_visible_pending = saved_pending;
  fake_in_bundle = saved_bundle;
  [NSApp setActivationPolicy:saved_policy];
  // (the app left inactive as it was found: bring_back activates it, and the tests after this one read whether real
  // pointer events reach a window, mac_system_tip's probe, by that)
  [NSApp deactivate];
  CHECK(wait_until(^BOOL { return !NSApp.isActive; }, MB_TEST_WAIT_MOST, "the app inactive as it was found", nil));
}

// Re-entrant window close during multi-window win_slots enumeration (wedged >0.25s display-link watchdog):
// Closing a secondary window inside a synchronous drawFrame callback must not throw NSGenericException
// ("was mutated while being enumerated") and must not dispatch requestFrame/drawFrame to the closed slot.
static BOOL g_reentry_did_close;
static int g_reentry_wid1;
static int g_reentry_wid2;
static int g_reentry_closed_wid;
static int g_reentry_main_draws;
static int g_reentry_closed_req_at_close;
static int g_reentry_closed_draw_at_close;
static MockReentryView *g_reentry_v1;
static MockReentryView *g_reentry_v2;

static void reentry_win_closed(int wid) {
  const char *prev = getenv("INVAR_WINDOW");
  char *saved = prev ? strdup(prev) : NULL;
  setenv("INVAR_WINDOW", "1", 1);
  win_closed(wid);
  if (saved) {
    setenv("INVAR_WINDOW", saved, 1);
    free(saved);
  } else {
    unsetenv("INVAR_WINDOW");
  }
}

static void reentry_close_panel_frame(int32_t wid, double w, double h, double scale, double t) {
  (void)wid, (void)w, (void)h, (void)scale, (void)t;
  if (win_active == 0) g_reentry_main_draws++;
  if (!g_reentry_did_close) {
    g_reentry_did_close = YES;
    // Close a panel that has not been drawn yet regardless of NSDictionary hash order.
    int victim = (win_active == g_reentry_wid1) ? g_reentry_wid2 : g_reentry_wid1;
    g_reentry_closed_wid = victim;
    MockReentryView *vv = (victim == g_reentry_wid1) ? g_reentry_v1 : g_reentry_v2;
    g_reentry_closed_req_at_close = vv.requestFrameCalls;
    g_reentry_closed_draw_at_close = vv.drawFrameCalls;
    reentry_win_closed(victim);
    // Advance held media clock past 0.25s so if window 0 has not drawn yet, its subsequent
    // requestFrame after rebind_all_links() also enters synchronous drawFrame cleanly.
    if (test_media_held >= 0) test_media_held += 0.5;
  }
}

static MBWinSlot *make_reentry_slot(int wid, NSRect r, MockReentryView **out_view) {
  MockStateWindow *mw = [[MockStateWindow alloc] initWithContentRect:r styleMask:NSWindowStyleMaskTitled
                                                             backing:NSBackingStoreBuffered defer:YES];
  mw.mockVisible = YES;
  mw.mockMini = NO;
  mw.mockCovered = NO;
  mw.mockKey = NO;
  MockReentryView *rv = [[MockReentryView alloc] initWithFrame:r];
  rv.wid = wid;
  mw.contentView = rv;
  MBWinSlot *slot = [MBWinSlot new];
  slot.wid = wid;
  slot.win = mw;
  slot.view = rv;
  slot.a11yNodes = [NSMutableDictionary new];
  slot.a11yElements = [NSMutableDictionary new];
  if (out_view) *out_view = rv;
  return slot;
}

// What a query asks the app for and does not get, or gets with its window closed under it: no elements, and the window
// that was in place in place. A window never asked is told of itself.
static enum { AskNothing, AskTell, AskClose, AskReopen } a11y_ask_does;
static int a11y_ask_wid, a11y_ask_active;
static void a11y_ask_outside(int32_t kind, int32_t id, int32_t state) {
  (void)state;
  if (kind != MB_OUTSIDE_A11Y) return;
  a11y_ask_wid = id;
  a11y_ask_active = win_active;
  if (a11y_ask_does != AskNothing) mb_host_a11y_tree(mb_string_from_ns(a11y_now_wire(@"Beside", NO)));
  if (a11y_ask_does == AskClose || a11y_ask_does == AskReopen) reentry_win_closed(id);
  if (a11y_ask_does == AskReopen) {
    win_slot_set(id, make_reentry_slot(id, NSMakeRect(0, 0, 200, 200), NULL));
    win_use(id);
    mb_host_a11y_tree(mb_string_from_ns(a11y_now_wire(@"Another", NO)));
    CHECK(a11y_nodes.count == 2);
    win_use(0);
  }
}
static void test_mac_a11y_query_of_window(MBView *v0) {
  BOOL saved_asked = a11y_asked;
  BOOL saved_embed = embed_mode;
  mb_outside_fn saved_outside = outside_cb;
  embed_mode = NO;
  a11y_asked = YES;
  win_use(0);
  [a11y_nodes removeAllObjects];
  [a11y_elements removeAllObjects];
  a11y_focus = 0;
  outside_cb = a11y_ask_outside;

  a11y_ask_does = AskNothing;
  a11y_ask_wid = -1;
  v0.linkAskedAt = 0;
  v0.wantFrame = NO;
  CHECK([v0 accessibilityChildren].count == 0 && a11y_ask_wid == 0 && !a11y_answering);
  // (the frame asked for answers it, and says so)
  CHECK(v0.wantFrame == YES);
  a11y_tell([a11y_now_wire(@"Main", NO) stringByReplacingOccurrencesOfString:@"\x1f" withString:@"|"]);
  CHECK(a11y_said(@"layout window") && [v0 accessibilityChildren].count == 1);

  for (int does = AskTell; does <= AskReopen; does++) {
    MockReentryView *beside = nil;
    win_slot_set(71, make_reentry_slot(71, NSMakeRect(0, 0, 200, 200), &beside));
    a11y_ask_does = does;
    a11y_ask_wid = -1;
    NSArray *kids = [beside accessibilityChildren];
    CHECK(a11y_ask_wid == 71 && a11y_ask_active == 71 && win_active == 0 && !a11y_answering);
    CHECK(kids.count == (does == AskTell ? 1 : 0));
    if (does == AskTell) {
      MBA11yElement *e = kids.firstObject;
      CHECK(e.wid == 71 && [e.accessibilityLabel isEqualToString:@"Beside"]);
      CHECK([((MBA11yElement *)[v0 accessibilityChildren].firstObject).accessibilityLabel isEqualToString:@"Main"]);
      reentry_win_closed(71);
      CHECK(a11y_inert(e));
    }
    if (does == AskReopen) reentry_win_closed(71);
    CHECK(win_slot_of(71) == nil && win_active == 0);
  }

  // What is focused, or under a point, asked of a window first: never the first window's, which is the one left in
  // place when the app closes the window asked, though a widget of its own is focused and under that point.
  a11y_tell([[a11y_now_wire(@"Main", NO) stringByReplacingOccurrencesOfString:@"\x1f" withString:@"|"]
      stringByReplacingOccurrencesOfString:@"T|1|0" withString:@"T|1|1"]);
  NSPoint over = [v0.window convertPointToScreen:[v0 convertPoint:NSMakePoint(20, 20) toView:nil]];
  CHECK(((MBA11yElement *)[v0 accessibilityFocusedUIElement]).nid == 1);
  CHECK(((MBA11yElement *)[v0 accessibilityHitTest:over]).nid == 1);
  for (int does = AskNothing; does <= AskReopen; does++) {
    for (int hit = 0; hit < 2; hit++) {
      MockReentryView *beside = nil;
      win_slot_set(71, make_reentry_slot(71, NSMakeRect(0, 0, 200, 200), &beside));
      NSWindow *held = beside.window;
      CHECK(held != nil);
      NSPoint at = does >= AskClose ? over : [held convertPointToScreen:[beside convertPoint:NSMakePoint(20, 20) toView:nil]];
      a11y_ask_does = does;
      a11y_ask_wid = -1;
      id got = hit ? [beside accessibilityHitTest:at] : [beside accessibilityFocusedUIElement];
      CHECK(a11y_ask_wid == 71 && a11y_ask_active == 71 && win_active == 0 && !a11y_answering);
      if (does >= AskClose) CHECK(got == nil);
      else if (does == AskTell && hit) CHECK([((MBA11yElement *)got).accessibilityLabel isEqualToString:@"Beside"]);
      else CHECK([got isEqual:held]);
      CHECK([((MBA11yElement *)[v0 accessibilityFocusedUIElement]).accessibilityLabel isEqualToString:@"Main"]);
      if (win_slot_of(71)) reentry_win_closed(71);
      CHECK(win_slot_of(71) == nil && win_active == 0);
    }
  }

  outside_cb = saved_outside;
  win_use(0);
  [a11y_nodes removeAllObjects];
  [a11y_elements removeAllObjects];
  a11y_asked = saved_asked;
  embed_mode = saved_embed;
}

static int g_reentry_space_down_wid;
static int g_reentry_space_up_wid;
static int g_reentry_space_keyup_wid;
static NSRect g_reentry_slot_rect;

static void reentry_space_key_cb(int32_t wid, int32_t code, int32_t mods) {
  (void)wid, (void)mods;
  if (code == 1032) g_reentry_space_down_wid = win_active;
}

static void reentry_space_outside_cb(int32_t kind, int32_t id, int32_t state) {
  if (kind == MB_OUTSIDE_SPACE && state == 0) {
    g_reentry_space_up_wid = win_active;
    reentry_win_closed(g_reentry_space_up_wid);
    win_slot_set(g_reentry_space_up_wid, make_reentry_slot(g_reentry_space_up_wid, g_reentry_slot_rect, NULL));
  }
  if (kind == MB_OUTSIDE_KEY_UP && id == 1032) {
    g_reentry_space_keyup_wid = win_active;
  }
}

static int g_reentry_sibling_trigger_wid;
static int g_reentry_sibling_victim_wid;
static BOOL g_reentry_sibling_replace_victim;

static void reentry_sibling_close_frame(int32_t wid, double w, double h, double scale, double t) {
  (void)wid, (void)w, (void)h, (void)scale, (void)t;
  if (win_active == g_reentry_sibling_trigger_wid && g_reentry_sibling_victim_wid >= 0) {
    int victim = g_reentry_sibling_victim_wid;
    g_reentry_sibling_victim_wid = -1;
    reentry_win_closed(victim);
    if (g_reentry_sibling_replace_victim) {
      win_slot_set(victim, make_reentry_slot(victim, g_reentry_slot_rect, NULL));
    }
  }
}

static void test_mac_reentrant_win_slots_close(MBView *v0, MBWinSlot *s0) {
  NSRect r = NSMakeRect(0, 0, 320, 240);
  g_reentry_slot_rect = r;
  NSWindow *saved_w0 = s0.win;
  MBView *saved_v0 = s0.view;
  MBView *saved_the_view = the_view;
  int saved_win_active = win_active;
  mb_frame_fn saved_frame = mb_cb.frame;
  TestClock saved_clock = save_clock();
  uint64_t saved_asleep = asleep_at;
  int saved_screens = screens_asleep;
  BOOL saved_window_seen = window_seen;
  BOOL saved_settle = settle;
  int saved_fake_active = fake_app_active;

  asleep_at = 0;
  screens_asleep = 0;
  window_seen = YES;
  settle = NO;
  fake_app_active = 1;

  MockStateWindow *m0 = [[MockStateWindow alloc] initWithContentRect:r styleMask:NSWindowStyleMaskTitled
                                                             backing:NSBackingStoreBuffered defer:YES];
  m0.mockVisible = YES;
  m0.mockMini = NO;
  m0.mockCovered = NO;
  m0.mockKey = YES;
  MockReentryView *rv0 = [[MockReentryView alloc] initWithFrame:r];
  rv0.wid = 0;
  m0.contentView = rv0;
  s0.win = m0;
  s0.view = rv0;
  the_view = rv0;
  win_active = 0;
  mb_cb.frame = reentry_close_panel_frame;

  // Case 1: wake_after_due -> wake_view_link (>0.25s) -> requestFrame -> drawFrame closes a panel.
  {
    MockReentryView *rv1 = nil;
    MockReentryView *rv2 = nil;
    win_slot_set(61, make_reentry_slot(61, r, &rv1));
    win_slot_set(62, make_reentry_slot(62, r, &rv2));

    test_media_held = 100.0;
    rebind_all_links();
    rv0.linkAskedAt = test_media_held - 0.5;
    rv1.linkAskedAt = test_media_held - 0.5;
    rv2.linkAskedAt = test_media_held - 0.5;
    rv0.requestFrameCalls = rv0.drawFrameCalls = 0;
    rv1.requestFrameCalls = rv1.drawFrameCalls = 0;
    rv2.requestFrameCalls = rv2.drawFrameCalls = 0;

    g_reentry_did_close = NO;
    g_reentry_wid1 = 61;
    g_reentry_wid2 = 62;
    g_reentry_closed_wid = -1;
    g_reentry_main_draws = 0;
    g_reentry_closed_req_at_close = 0;
    g_reentry_closed_draw_at_close = 0;
    g_reentry_v1 = rv1;
    g_reentry_v2 = rv2;

    double due = 54321.0;
    wake_for = due;
    wake_armed_for = due;

    NSException *caught = nil;
    @try {
      wake_after_due(due);
    } @catch (NSException *ex) {
      caught = ex;
    }
    if (caught) {
      fprintf(stderr, "FAIL wake_after_due re-entrant close threw %s: %s\n",
              caught.name.UTF8String, caught.reason.UTF8String);
    }
    CHECK(caught == nil);
    CHECK(g_reentry_did_close == YES);
    CHECK(g_reentry_closed_wid == 61 || g_reentry_closed_wid == 62);
    CHECK(win_slots[@(g_reentry_closed_wid)] == nil);
    MockReentryView *closed_v = (g_reentry_closed_wid == 61) ? rv1 : rv2;
    CHECK(closed_v.requestFrameCalls == g_reentry_closed_req_at_close);
    CHECK(closed_v.drawFrameCalls == g_reentry_closed_draw_at_close);
    CHECK(g_reentry_main_draws >= 1);

    // Clean up any surviving panel from Case 1.
    if (win_slots[@61]) reentry_win_closed(61);
    if (win_slots[@62]) reentry_win_closed(62);
    g_reentry_v1 = nil;
    g_reentry_v2 = nil;
  }

  // Case 2: mb_host_request_frame() -> requestFrame (>0.25s) -> drawFrame closes a panel.
  {
    MockReentryView *rv1 = nil;
    MockReentryView *rv2 = nil;
    win_slot_set(63, make_reentry_slot(63, r, &rv1));
    win_slot_set(64, make_reentry_slot(64, r, &rv2));

    test_media_held = 200.0;
    rebind_all_links();
    rv0.linkAskedAt = test_media_held - 0.5;
    rv1.linkAskedAt = test_media_held - 0.5;
    rv2.linkAskedAt = test_media_held - 0.5;
    rv0.requestFrameCalls = rv0.drawFrameCalls = 0;
    rv1.requestFrameCalls = rv1.drawFrameCalls = 0;
    rv2.requestFrameCalls = rv2.drawFrameCalls = 0;

    g_reentry_did_close = NO;
    g_reentry_wid1 = 63;
    g_reentry_wid2 = 64;
    g_reentry_closed_wid = -1;
    g_reentry_main_draws = 0;
    g_reentry_closed_req_at_close = 0;
    g_reentry_closed_draw_at_close = 0;
    g_reentry_v1 = rv1;
    g_reentry_v2 = rv2;

    NSException *caught = nil;
    @try {
      mb_host_request_frame();
    } @catch (NSException *ex) {
      caught = ex;
    }
    if (caught) {
      fprintf(stderr, "FAIL mb_host_request_frame re-entrant close threw %s: %s\n",
              caught.name.UTF8String, caught.reason.UTF8String);
    }
    CHECK(caught == nil);
    CHECK(g_reentry_did_close == YES);
    CHECK(g_reentry_closed_wid == 63 || g_reentry_closed_wid == 64);
    CHECK(win_slots[@(g_reentry_closed_wid)] == nil);
    MockReentryView *closed_v = (g_reentry_closed_wid == 63) ? rv1 : rv2;
    CHECK(closed_v.requestFrameCalls == g_reentry_closed_req_at_close);
    CHECK(closed_v.drawFrameCalls == g_reentry_closed_draw_at_close);
    CHECK(g_reentry_main_draws >= 1);

    if (win_slots[@63]) reentry_win_closed(63);
    if (win_slots[@64]) reentry_win_closed(64);
    g_reentry_v1 = nil;
    g_reentry_v2 = nil;
  }

  // Case 3: finish_buttons_move() -> buttons_tile() -> NSViewFrameDidChangeNotification closes another slot.
  {
    int wid = mb_host_windows(1, 0, mb_string_from_ns(@"{\"inset\":true,\"visible\":false,\"w\":360,\"h\":300}"));
    MBWinSlot *s = win_slots[@(wid)];
    CHECK(s && s.inset && wid > 0);
    int victim = (wid == 65) ? 66 : 65;
    win_slot_set(victim, make_reentry_slot(victim, r, NULL));
    NSButton *btn = [s.win standardWindowButton:NSWindowCloseButton];
    BOOL saved_posts = btn.postsFrameChangedNotifications;
    btn.postsFrameChangedNotifications = YES;
    __block int notices = 0;
    id obs = [NSNotificationCenter.defaultCenter addObserverForName:NSViewFrameDidChangeNotification
                                                             object:btn
                                                              queue:nil
                                                         usingBlock:^(NSNotification *n) {
                                                           (void)n;
                                                           if (notices++ == 0) reentry_win_closed(victim);
                                                         }];
    s.buttonsTo = 32.0;
    s.buttonsLink = [[MBFallbackDisplayLink alloc] initWithView:s.view target:s.view selector:@selector(tick:)];
    NSException *caught = nil;
    @try {
      rebind_all_links();
    } @catch (NSException *ex) {
      caught = ex;
    }
    [NSNotificationCenter.defaultCenter removeObserver:obs];
    btn.postsFrameChangedNotifications = saved_posts;
    if (caught) {
      fprintf(stderr, "FAIL finish_buttons_move re-entrant close threw %s: %s\n",
              caught.name.UTF8String, caught.reason.UTF8String);
    }
    CHECK(caught == nil);
    CHECK(notices > 0 && win_slots[@(victim)] == nil);
    CHECK(s.buttonsLink == nil);
    if (win_slots[@(victim)]) reentry_win_closed(victim);
    if (win_slots[@(wid)]) reentry_win_closed(wid);
  }

  // Case 4: Space keyUp dual callback (MB_OUTSIDE_SPACE closes and reuses slot) must not dispatch KEY_UP to wid 0.
  {
    mb_key_fn saved_mb_key = mb_cb.key;
    mb_key_fn saved_app_key = app_cb.key;
    mb_outside_fn saved_outside = outside_cb;
    mb_cb.key = win_key;
    app_cb.key = reentry_space_key_cb;
    outside_cb = reentry_space_outside_cb;
    g_reentry_space_down_wid = -1;
    g_reentry_space_up_wid = -1;
    g_reentry_space_keyup_wid = -1;

    MockReentryView *origin = nil;
    MBWinSlot *slot = make_reentry_slot(67, r, &origin);
    win_slot_set(67, slot);
    [origin keyDown:late_key_event(NSEventTypeKeyDown, slot.win, @" ", 49, 0, 40.0)];
    CHECK(g_reentry_space_down_wid == 67 && slot.spaceHeld == YES);
    [origin keyUp:late_key_event(NSEventTypeKeyUp, slot.win, @" ", 49, 0, 40.1)];
    CHECK(g_reentry_space_up_wid == 67 && win_slots[@67] != slot);
    CHECK(g_reentry_space_keyup_wid == -1);

    if (win_slots[@67]) reentry_win_closed(67);
    outside_cb = saved_outside;
    mb_cb.key = saved_mb_key;
    app_cb.key = saved_app_key;
  }

  // Case 5: accessibilityChildren() broadcast closes originating view; must return @[] instead of sibling's nodes.
  {
    BOOL saved_a11y_asked = a11y_asked;
    NSMutableDictionary *saved_a11y_nodes = s0.a11yNodes;
    NSMutableDictionary *saved_a11y_elems = s0.a11yElements;
    s0.a11yNodes = [NSMutableDictionary new];
    s0.a11yElements = [NSMutableDictionary new];
    win_use(0);
    NSString *mainWire =
        @"T\x1f" "1\x1f" "0\n"
        @"N\x1f" "0\x1f" "Group\x1f" "\x1f" "0\x1f" "0\x1f" "400\x1f" "300\x1f" "\x1f" "\x1f" "\x1f" "\x1f" "\x1f" "\x1f" "\x1f" "0\x1f" "1\n"
        @"N\x1f" "1\x1f" "Button\x1f" "\x1f" "10\x1f" "10\x1f" "100\x1f" "32\x1f" "MainWinBtn\x1f" "\x1f" "\x1f" "\x1f" "\x1f" "\x1f" "a\x1f" "101\x1f" "";
    mb_host_a11y_tree(mb_string_from_ns(mainWire));

    MockReentryView *origin = nil;
    MockReentryView *trigger = nil;
    MBWinSlot *old = make_reentry_slot(68, r, &origin);
    win_slot_set(68, old);
    win_slot_set(69, make_reentry_slot(69, r, &trigger));
    test_media_held = 300.0;
    rebind_all_links();
    trigger.linkAskedAt = test_media_held - 0.5;
    win_use(69);
    mb_host_a11y_tree(mb_string_from_ns([mainWire stringByReplacingOccurrencesOfString:@"MainWinBtn"
                                                                            withString:@"SiblingBtn"]));
    win_use(0);
    g_reentry_sibling_trigger_wid = 69;
    g_reentry_sibling_victim_wid = 68;
    g_reentry_sibling_replace_victim = NO;
    mb_cb.frame = reentry_sibling_close_frame;
    a11y_asked = NO;

    NSArray *kids = [origin accessibilityChildren];
    CHECK(win_slots[@68] != old && win_slots[@68] == nil);
    CHECK(kids.count == 0);

    if (win_slots[@68]) reentry_win_closed(68);
    if (win_slots[@69]) reentry_win_closed(69);
    mb_cb.frame = reentry_close_panel_frame;
    s0.a11yNodes = saved_a11y_nodes;
    s0.a11yElements = saved_a11y_elems;
    win_use(0);
    a11y_asked = saved_a11y_asked;
  }

  // Case 6: tick: wake broadcast closes and reuses ticking view's wid; old tick must not render or bump frames_drawn.
  {
    MockReentryView *origin = nil;
    MockReentryView *trigger = nil;
    MBWinSlot *old = make_reentry_slot(70, r, &origin);
    win_slot_set(70, old);
    win_slot_set(71, make_reentry_slot(71, r, &trigger));
    test_media_held = 400.0;
    rebind_all_links();
    trigger.linkAskedAt = test_media_held - 0.5;
    g_reentry_sibling_trigger_wid = 71;
    g_reentry_sibling_victim_wid = 70;
    g_reentry_sibling_replace_victim = YES;
    mb_cb.frame = reentry_sibling_close_frame;
    origin.wantFrame = NO;
    origin.drawnWithWindowAt = 0;
    MBFallbackDisplayLink *link = [[MBFallbackDisplayLink alloc] initWithView:origin
                                                                       target:origin
                                                                     selector:@selector(tick:)];
    origin.link = link;
    wake_for = 0;
    int motion_before = render_frame_motion_calls;
    int frames_before = frames_drawn;

    [origin tick:link];
    CHECK(win_slots[@70] != old);
    CHECK(render_frame_motion_calls == motion_before && frames_drawn == frames_before);
    CHECK(link.paused == YES && origin.linkAskedAt == 0 && origin.lastTick == -1.0);

    [link invalidate];
    origin.link = nil;
    wake_met();
    if (win_slots[@70]) reentry_win_closed(70);
    if (win_slots[@71]) reentry_win_closed(71);
    mb_cb.frame = reentry_close_panel_frame;
  }

  // Case 7: reentry_win_closed preserves pre-existing INVAR_WINDOW (both set and unset).
  {
    const char *orig_env = getenv("INVAR_WINDOW");
    char *saved_env = orig_env ? strdup(orig_env) : NULL;

    setenv("INVAR_WINDOW", "reentry-sentinel", 1);
    win_slot_set(72, make_reentry_slot(72, r, NULL));
    reentry_win_closed(72);
    const char *after_set = getenv("INVAR_WINDOW");
    CHECK(after_set && strcmp(after_set, "reentry-sentinel") == 0);

    unsetenv("INVAR_WINDOW");
    win_slot_set(73, make_reentry_slot(73, r, NULL));
    reentry_win_closed(73);
    CHECK(getenv("INVAR_WINDOW") == NULL);

    if (saved_env) {
      setenv("INVAR_WINDOW", saved_env, 1);
      free(saved_env);
    } else {
      unsetenv("INVAR_WINDOW");
    }
  }

  [rv0.link invalidate];
  rv0.link = nil;
  wake_met();
  s0.win = saved_w0;
  s0.view = saved_v0;
  the_view = saved_the_view;
  win_active = saved_win_active;
  mb_cb.frame = saved_frame;
  restore_clock(saved_clock);
  asleep_at = saved_asleep;
  screens_asleep = saved_screens;
  window_seen = saved_window_seen;
  settle = saved_settle;
  fake_app_active = saved_fake_active;
  (void)v0;
}

static int aba_close_events;
static int aba_close_wids[16];
static int aba_reenter_armed;
static int aba_reenter_wid;
static void aba_test_outside_cb(int32_t kind, int32_t id, int32_t state) {
  (void)state;
  if (kind == MB_OUTSIDE_WINDOW) {
    if (aba_close_events < 16) aba_close_wids[aba_close_events] = id;
    aba_close_events++;
  }
}
static void aba_reenter_state_cb(int32_t st) {
  (void)st;
  if (aba_reenter_armed) {
    aba_reenter_armed = 0;
    aba_reenter_wid = win_open(@"{\"w\":200,\"h\":150,\"visible\":false}");
  }
}

static void drain_main_queue_once(void) {
  __block BOOL drained = NO;
  dispatch_async(dispatch_get_main_queue(), ^{
    drained = YES;
  });
  pump_until(^BOOL { return drained; }, 2.0);
  CHECK(drained);
}

static void check_secondary_full_screen(NSString *fields, NSWindowLevel level, NSWindowCollectionBehavior expected) {
  int wid = win_open([NSString stringWithFormat:@"{\"visible\":false,\"w\":320,\"h\":220,%@}", fields]);
  CHECK(wid > 0);
  if (wid <= 0) return;
  NSWindow *w = win_slots[@(wid)].win;
  NSWindowCollectionBehavior mask =
      NSWindowCollectionBehaviorFullScreenPrimary | NSWindowCollectionBehaviorFullScreenAuxiliary;
  CHECK(w.level == level);
  CHECK((w.collectionBehavior & mask) == expected);
  if (expected == NSWindowCollectionBehaviorFullScreenPrimary) {
    CHECK((w.styleMask & NSWindowStyleMaskTitled) && (w.styleMask & NSWindowStyleMaskResizable));
    mb_host_window_set_level(wid, 1);
    CHECK(w.level == NSFloatingWindowLevel);
    CHECK((w.collectionBehavior & mask) == expected);
    mb_host_window_set_level(wid, 0);
    CHECK(w.level == NSNormalWindowLevel);
    CHECK((w.collectionBehavior & mask) == expected);
  }
  mb_host_windows(3, wid, NULL);
  drain_main_queue_once();
  CHECK(win_slots[@(wid)] == nil);
}

static void test_secondary_full_screen_behavior(void) {
  BOOL saved_in_bundle = fake_in_bundle;
  fake_in_bundle = YES;
  check_secondary_full_screen(@"\"inset\":false", NSNormalWindowLevel, NSWindowCollectionBehaviorFullScreenPrimary);
  check_secondary_full_screen(@"\"inset\":true", NSNormalWindowLevel, NSWindowCollectionBehaviorFullScreenPrimary);
  check_secondary_full_screen(@"\"level\":\"floating\"", NSFloatingWindowLevel, NSWindowCollectionBehaviorFullScreenPrimary);
  check_secondary_full_screen(@"\"panel\":true", NSStatusWindowLevel, NSWindowCollectionBehaviorFullScreenAuxiliary);
  check_secondary_full_screen(@"\"borderless\":true", NSNormalWindowLevel, NSWindowCollectionBehaviorDefault);
  fake_in_bundle = saved_in_bundle;
}

// Whether the first press on a window that is not key is the app's (acceptsFirstMouse:), or only makes it key.
static void check_first_press(NSString *fields, BOOL panel, BOOL taken) {
  int wid = win_open([NSString stringWithFormat:@"{\"visible\":false,\"w\":320,\"h\":220%@}", fields]);
  CHECK(wid > 0);
  if (wid <= 0) return;
  MBWinSlot *slot = win_slots[@(wid)];
  CHECK([slot.win isKindOfClass:NSPanel.class] == panel);
  NSEvent *press = embed_flags_mouse(NSEventTypeLeftMouseDown, slot.win, NSMakePoint(160, 110), 120);
  CHECK([slot.view acceptsFirstMouse:press] == taken);
  mb_host_windows(3, wid, NULL);
  drain_main_queue_once();
  CHECK(win_slots[@(wid)] == nil);
}

static void test_first_press_by_window(void) {
  // (a bare run's process ends as its last window shown closes)
  BOOL saved_in_bundle = fake_in_bundle;
  fake_in_bundle = YES;
  check_first_press(@",\"panel\":true", YES, YES);
  check_first_press(@",\"panel\":true,\"noActivate\":true,\"borderless\":true,\"clear\":true", YES, YES);
  check_first_press(@",\"borderless\":true", NO, YES);
  // (a framed window: the first press only brings it forward, as the system's own)
  check_first_press(@"", NO, NO);
  check_first_press(@",\"inset\":true", NO, NO);
  check_first_press(@",\"level\":\"floating\"", NO, NO);
  fake_in_bundle = saved_in_bundle;
}

static void test_mac_window_close_aba_guard(void) {
  void (*saved_outside)(int32_t, int32_t, int32_t) = outside_cb;
  BOOL saved_in_bundle = fake_in_bundle;
  fake_in_bundle = YES;
  mb_host_set_outside(aba_test_outside_cb);
  drain_main_queue_once();

  // (a) App-initiated close (op=3) + immediate slot reuse must never fire a late MB_OUTSIDE_WINDOW.
  aba_close_events = 0;
  int wid1 = win_open(@"{\"w\":200,\"h\":150,\"visible\":false}");
  CHECK(wid1 > 0 && win_slots[@(wid1)] != nil);
  mb_host_windows(3, wid1, NULL);
  drain_main_queue_once();
  CHECK(win_slots[@(wid1)] == nil);
  CHECK(win_close_pending[wid1] == 0);
  CHECK(aba_close_events == 0);

  int wid2 = win_open(@"{\"w\":200,\"h\":150,\"visible\":false}");
  CHECK(wid2 == wid1 && win_slots[@(wid2)] != nil);
  drain_main_queue_once();
  CHECK(aba_close_events == 0);
  CHECK(win_slots[@(wid2)] != nil);

  // Also cover closing synchronously while op=3's async close block is still queued, then immediately reopening
  // on the same slot: neither the stale op=3 block nor win_closed may disturb the new window.
  mb_host_windows(3, wid2, NULL);
  [win_slots[@(wid2)].win close];
  CHECK(win_slots[@(wid2)] == nil && win_close_pending[wid2] == 0);
  int wid3 = win_open(@"{\"w\":200,\"h\":150,\"visible\":false}");
  CHECK(wid3 == wid2 && win_slots[@(wid3)] != nil);
  drain_main_queue_once();
  CHECK(aba_close_events == 0);
  CHECK(win_slots[@(wid3)] != nil);
  mb_host_windows(3, wid3, NULL);
  drain_main_queue_once();
  CHECK(win_slots[@(wid3)] == nil && aba_close_events == 0);

  // (b) External close holds the slot un-reusable until MB_OUTSIDE_WINDOW drains, delivers exactly once for the
  // old wid, and makes the slot reusable again immediately afterward.
  aba_close_events = 0;
  int wid_a = win_open(@"{\"w\":200,\"h\":150,\"visible\":false}");
  CHECK(wid_a > 0 && win_slots[@(wid_a)] != nil);
  [win_slots[@(wid_a)].win close];
  CHECK(win_slots[@(wid_a)] == nil);
  CHECK(win_close_pending[wid_a] == 1);
  CHECK(aba_close_events == 0);

  int wid_b = win_open(@"{\"w\":200,\"h\":150,\"visible\":false}");
  CHECK(wid_b > 0 && wid_b != wid_a && win_slots[@(wid_b)] != nil);
  drain_main_queue_once();
  CHECK(aba_close_events == 1 && aba_close_wids[0] == wid_a);
  CHECK(win_close_pending[wid_a] == 0);
  CHECK(win_slots[@(wid_b)] != nil);

  int wid_c = win_open(@"{\"w\":200,\"h\":150,\"visible\":false}");
  CHECK(wid_c == wid_a && win_slots[@(wid_c)] != nil);
  mb_host_windows(3, wid_b, NULL);
  mb_host_windows(3, wid_c, NULL);
  drain_main_queue_once();
  CHECK(win_slots[@(wid_b)] == nil && win_slots[@(wid_c)] == nil);
  CHECK(aba_close_events == 1);

  // (c) External close followed by app op=3 before main-queue drain clears pending, lets the slot be reused
  // immediately, and suppresses the queued stale MB_OUTSIDE_WINDOW block when it later runs.
  aba_close_events = 0;
  int wid_x = win_open(@"{\"w\":200,\"h\":150,\"visible\":false}");
  CHECK(wid_x > 0 && win_slots[@(wid_x)] != nil);
  [win_slots[@(wid_x)].win close];
  CHECK(win_slots[@(wid_x)] == nil && win_close_pending[wid_x] == 1);
  mb_host_windows(3, wid_x, NULL);
  CHECK(win_close_pending[wid_x] == 0);

  int wid_y = win_open(@"{\"w\":200,\"h\":150,\"visible\":false}");
  CHECK(wid_y == wid_x && win_slots[@(wid_y)] != nil);
  drain_main_queue_once();
  CHECK(aba_close_events == 0);
  CHECK(win_slots[@(wid_y)] != nil);

  mb_host_windows(3, wid_y, NULL);
  drain_main_queue_once();
  CHECK(win_slots[@(wid_y)] == nil && aba_close_events == 0);

  // (d) Re-entrant win_open() triggered synchronously from state_cb inside tell_state() during external close
  // must see win_close_pending[wid_r] == 1 already set, allocate a different slot, deliver MB_OUTSIDE_WINDOW for
  // wid_r once, and never leak win_close_pending when the re-entered window is later closed via op=3.
  {
    void (*saved_state_cb)(int32_t) = state_cb;
    uint64_t saved_told_windows = told_windows;
    aba_close_events = 0;
    aba_reenter_wid = 0;
    aba_reenter_armed = 0;
    int wid_r = win_open(@"{\"w\":200,\"h\":150,\"visible\":false}");
    CHECK(wid_r > 0 && win_slots[@(wid_r)] != nil);
    mb_host_set_app_state(aba_reenter_state_cb);
    told_windows = ~0ULL;
    aba_reenter_armed = 1;
    [win_slots[@(wid_r)].win close];
    CHECK(aba_reenter_armed == 0);
    CHECK(aba_reenter_wid > 0 && aba_reenter_wid != wid_r);
    CHECK(win_slots[@(wid_r)] == nil && win_close_pending[wid_r] == 1);
    CHECK(win_slots[@(aba_reenter_wid)] != nil && win_close_pending[aba_reenter_wid] == 0);

    drain_main_queue_once();
    CHECK(aba_close_events == 1 && aba_close_wids[0] == wid_r);
    CHECK(win_close_pending[wid_r] == 0);
    CHECK(win_slots[@(aba_reenter_wid)] != nil);

    mb_host_windows(3, aba_reenter_wid, NULL);
    drain_main_queue_once();
    CHECK(win_slots[@(aba_reenter_wid)] == nil && win_close_pending[aba_reenter_wid] == 0);
    CHECK(aba_close_events == 1);

    mb_host_set_app_state(saved_state_cb);
    told_windows = saved_told_windows;
  }

  mb_host_set_outside(saved_outside);
  fake_in_bundle = saved_in_bundle;
}

// Exercise old AppKit preferences without changing the preference used by the quit test.
static void role_legacy(NSWindow *zoom, NSString *role) {
  NSString *old = [role stringByAppendingString:@"-legacy"];
  NSString *name = [@"MBWindow_" stringByAppendingString:old];
  NSString *spec = [NSString stringWithFormat:@"{\"role\":\"%@\",\"w\":320,\"h\":220,\"inset\":true}", old];
  [zoom saveFrameUsingName:name];
  int a = win_open(spec);
  NSWindow *one = win_slots[@(a)].win;
  int b = win_open(spec);
  NSWindow *two = win_slots[@(b)].win;
  NSLog(@"legacy zoom %@ -> %@ (zoom %d), snapshot %@, next %@", NSStringFromRect(zoom.frame),
        NSStringFromRect(one.frame), one.isZoomed, NSStringFromRect(win_slots[@(a)].normalFrame), NSStringFromRect(two.frame));
  CHECK(a && b && !one.isZoomed && NSEqualSizes(one.frame.size, NSMakeSize(320, 220)));
  CHECK(!NSIsEmptyRect(win_slots[@(a)].normalFrame));
  CHECK(NSEqualSizes(two.frame.size, one.frame.size) && NSMinX(two.frame) == NSMinX(one.frame) + 28);
  [two close];
  [one close];
  drain_main_queue_once();

  // A titled window's ordinary content excludes the title bar, even when its current style no longer does.
  NSString *titled = [NSString stringWithFormat:@"{\"role\":\"%@\",\"inset\":false,\"minW\":440,\"minH\":330}", old];
  NSWindow *source = win_slots[@(win_open(titled))].win;
  CHECK(NSEqualSizes(source.contentMinSize, NSMakeSize(440, 330)));
  [source setContentSize:NSMakeSize(510, 360)];
  full_screen_will_enter(source);
  source.styleMask |= NSWindowStyleMaskFullSizeContentView;
  NSWindow *next = win_slots[@(win_open(titled))].win;
  NSSize inherited = [next contentRectForFrameRect:next.frame].size;
  NSLog(@"titled normal content 510x360, inherited %@", NSStringFromSize(inherited));
  CHECK(NSEqualSizes(inherited, NSMakeSize(510, 360)));
  [source close];
  [next close];
  drain_main_queue_once();

  NSRect work = zoom.screen.visibleFrame;
  NSString *large = [NSString stringWithFormat:@"{\"role\":\"%@\",\"inset\":false,\"minW\":%.0f,\"minH\":%.0f}",
                                              old, work.size.width + 100, work.size.height + 100];
  NSWindow *limited = win_slots[@(win_open(large))].win;
  NSLog(@"minimum %@, frame %@, work %@", NSStringFromSize(limited.minSize), NSStringFromRect(limited.frame),
        NSStringFromRect(work));
  CHECK(NSEqualSizes(limited.minSize, work.size) && NSEqualRects(limited.frame, work));
  [limited close];

  // A normal frame from a larger display can fill this screen after fitting.
  NSWindow *wide = [[NSWindow alloc] initWithContentRect:NSInsetRect(work, -50, -50)
                                              styleMask:NSWindowStyleMaskBorderless
                                                backing:NSBackingStoreBuffered defer:NO];
  CHECK(NSWidth(wide.frame) > NSWidth(work) && NSHeight(wide.frame) > NSHeight(work));
  [wide saveFrameUsingName:name];
  NSWindow *fitted = win_slots[@(win_open(spec))].win;
  NSLog(@"larger frame %@ -> %@", NSStringFromRect(wide.frame), NSStringFromRect(fitted.frame));
  CHECK(NSEqualRects(fitted.frame, work));
  [fitted close];
  [NSWindow removeFrameUsingName:name];
  drain_main_queue_once();
}

// AppKit -> host -> AppKit, including a fresh process reading the ordinary size saved at quit.
// A unique preference name in this test executable's domain, removed by the parent.
static int role_child(NSString *phase, NSString *role) {
  fake_in_bundle = YES;
  app_delegate = [MBAppDelegate new];
  NSApp.delegate = app_delegate;
  NSString *name = [@"MBWindow_" stringByAppendingString:role];
  NSString *spec = [NSString stringWithFormat:@"{\"role\":\"%@\",\"w\":320,\"h\":220,\"inset\":true}", role];
  NSWindow *probe = [[NSWindow alloc] initWithContentRect:NSMakeRect(40, 100, 470, 340)
                                               styleMask:NSWindowStyleMaskTitled | NSWindowStyleMaskResizable |
                                                         NSWindowStyleMaskFullSizeContentView
                                                 backing:NSBackingStoreBuffered defer:NO];
  if ([phase isEqualToString:@"--role-read"]) {
    CHECK([probe setFrameUsingName:name]);
    CHECK(probe.frame.size.width == 540 && probe.frame.size.height == 390);
    int wid = win_open(spec);
    CHECK(wid > 0 && NSEqualSizes(win_slots[@(wid)].win.frame.size, probe.frame.size));
    return failed;
  }

  [probe saveFrameUsingName:name];
  int a = win_open(spec);
  NSWindow *one = win_slots[@(a)].win;
  CHECK(a > 0 && NSEqualSizes(one.frame.size, probe.frame.size));
  [one setContentSize:NSMakeSize(510, 360)];
  int b = win_open(spec);
  NSWindow *two = win_slots[@(b)].win;
  CHECK(b > 0 && NSEqualSizes(one.frame.size, two.frame.size));
  [two setContentSize:NSMakeSize(520, 370)];
  NSRect before = two.frame;
  [one close];
  CHECK(NSEqualRects(two.frame, before));
  for (NSString *field in @[ @"\"x\":100", @"\"y\":100", @"\"panel\":true", @"\"borderless\":true" ]) {
    int other = win_open([NSString stringWithFormat:@"{\"role\":\"%@\",\"w\":320,\"h\":220,\"inset\":true,%@}", role, field]);
    CHECK(other > 0 && win_slots[@(other)].win.frame.size.width == 320);
    [win_slots[@(other)].win close];
  }
  int c = win_open(spec);
  CHECK(c > 0 && NSEqualSizes(win_slots[@(c)].win.frame.size, before.size));
  [win_slots[@(c)].win close];
  [two close];
  CHECK([probe setFrameUsingName:name] && NSEqualSizes(probe.frame.size, before.size));
  drain_main_queue_once();
  int d = win_open(spec);
  NSWindow *zoom = win_slots[@(d)].win;
  [zoom setContentSize:NSMakeSize(530, 380)];
  [zoom zoom:nil];
  pump_until(^BOOL { return !zoom.inLiveResize && zoom.isZoomed; }, 3);
  CHECK(zoom.isZoomed);
  role_legacy(zoom, role);
  [zoom close];
  CHECK([probe setFrameUsingName:name] && probe.frame.size.width == 530 && probe.frame.size.height == 380);
  int e = win_open(spec);
  NSWindow *last = win_slots[@(e)].win;
  CHECK(e > 0 && NSEqualSizes(last.frame.size, probe.frame.size));
  [last setContentSize:NSMakeSize(540, 390)];
  // Simulate a full-screen transition with an intermediate allocation before application termination.
  full_screen_will_enter(last);
  [last setContentSize:NSMakeSize(750, 550)];
  if (failed) return 1;
  dispatch_async(dispatch_get_main_queue(), ^{ mb_host_exit(0); });
  [NSApp run];
  return 1;
}

static BOOL reveal_transaction;
static void reveal_frame(int32_t wid, double w, double h, double scale, double t) {
  reveal_transaction = ((CAMetalLayer *)win_slot_of(wid).view.layer).presentsWithTransaction;
}

static void test_warm_reopen(void) {
  int wid = win_open(@"{\"panel\":true,\"noActivate\":true,\"keepWarm\":true,\"visible\":true}");
  int normal = win_open(@"{\"visible\":true}");
  MBWinSlot *ps = win_slot_of(wid), *ns = win_slot_of(normal);
  CHECK(wid > 0 && normal > 0 && ps.panel && ps.keepWarm && !ns.panel);
  ps.win.appearance = [NSAppearance appearanceNamed:NSAppearanceNameAqua];
  drain_main_queue_once();
  CHECK(!ps.view.held && ps.win.alphaValue == 1 && ps.win.visible);
  mb_host_window_set_visible(wid, 0);
  CHECK(!ps.win.visible && !ps.outsideArmed);
  ps.win.appearance = [NSAppearance appearanceNamed:NSAppearanceNameDarkAqua];
  mb_host_window_set_visible(wid, 1);
  CHECK(ps.view.held && ps.win.alphaValue == 0 && ps.win.ignoresMouseEvents);
  CHECK(!ps.outsideArmed && views_visible_last_wid == wid && views_visible_last_on == 0);
  mb_frame_fn saved = mb_cb.frame;
  reveal_transaction = NO;
  mb_cb.frame = reveal_frame;
  [ps.view drawFrame];
  mb_cb.frame = saved;
  CHECK(reveal_transaction);
  CHECK(!ps.view.held && ps.win.alphaValue == 1 && !ps.win.ignoresMouseEvents);
  CHECK(ps.outsideArmed && views_visible_last_wid == wid && views_visible_last_on == 1);
  mb_host_window_set_visible(wid, 1);
  CHECK(!ps.view.held && ps.win.alphaValue == 1);

  mb_host_window_set_visible(wid, 0);
  mb_host_window_set_visible(wid, 1);
  CHECK(ps.view.held);
  mb_host_window_set_visible(wid, 0);
  CHECK(!ps.view.held && ps.win.alphaValue == 1 && ps.hiddenByApp && !ps.win.ignoresMouseEvents);
  drain_main_queue_once();
  CHECK(!ps.win.visible && !ps.outsideArmed && ps.hiddenByApp);

  // An empty draw cannot reveal the old drawable. The resize supplies the first usable frame.
  NSSize size = ps.view.frame.size;
  mb_host_window_set_visible(wid, 1);
  [ps.view setFrameSize:NSZeroSize];
  drain_main_queue_once();
  CHECK(ps.view.held && ps.win.alphaValue == 0);
  [ps.view setFrameSize:size];
  CHECK(!ps.view.held && ps.win.alphaValue == 1);

  mb_host_window_set_visible(normal, 0);
  mb_host_window_set_visible(normal, 1);
  CHECK(ns.view.held && ns.win.alphaValue == 0 && ns.activateOnReveal);
  mb_host_window_set_visible(normal, 1);
  CHECK(ns.activateOnReveal);
  drain_main_queue_once();
  CHECK(!ns.view.held && ns.win.alphaValue == 1 && ns.win.visible && !ns.activateOnReveal);

  setenv("INVAR_WINDOW", "1", 1);
  mb_host_windows(3, wid, mb_string_from_ns(@""));
  mb_host_windows(3, normal, mb_string_from_ns(@""));
  CHECK(wait_until(^BOOL { return !win_slot_of(wid) && !win_slot_of(normal); },
                   MB_TEST_WAIT_MOST, "reopened windows closed", nil));
  unsetenv("INVAR_WINDOW");
}

// A rounded borderless floating panel ("cornerRadius") and one kept warm while hidden ("keepWarm"): its layers cut to
// the radius with the continuous curve, the backdrop material allowed behind its transparent ground and cut alike,
// window_corner its own radius (a panel or borderless window without one square), and its hide trimming nothing.
static void rounded_layer_ok(CALayer *l, double r, const char *what) {
  int ok = l && fabs(l.cornerRadius - r) < 1e-9 && [l.cornerCurve isEqualToString:kCACornerCurveContinuous] &&
           l.masksToBounds;
  if (!ok) fprintf(stderr, "rounded layer %s: radius %.2f, expected %.2f\n", what, l ? l.cornerRadius : -1.0, r);
  CHECK(ok);
}
static void test_rounded_keep_warm_panel(void) {
  int back = win_active;
  NSString *rounded = @"{\"panel\":true,\"borderless\":true,\"clear\":true,\"cornerRadius\":12,\"keepWarm\":true,"
                      @"\"visible\":true,\"x\":40,\"y\":40,\"w\":240,\"h\":120}";
  int rw = mb_host_windows(1, 0, mb_string_from_ns(rounded));
  CHECK(rw > 0);
  MBWinSlot *rs = win_slots[@(rw)];
  CHECK(rs != nil && rs.panel && rs.clearWindow && rs.keepWarm && rs.cornerRadius == 12.0);
  if (rs) {
    rounded_layer_ok(rs.box.layer, 12.0, "box");
    rounded_layer_ok(rs.view.layer, 12.0, "view");
    // the backdrop material behind a transparent ground: allowed for a rounded panel, cut to its corners
    CHECK(mac_apply_backdrop(rw, 1) == 1);
    CHECK(rs.backdropView != nil && rs.backdrop == 1);
    rounded_layer_ok(rs.backdropView.layer, 12.0, "backdrop");
    CHECK(render_clear_last_wid == rw && render_clear_last_on == 1 && rs.win.isOpaque == NO);
    // taken away: still transparent (never made opaque)
    CHECK(mac_apply_backdrop(rw, 0) == 1);
    CHECK(rs.backdropView == nil && rs.backdrop == 0);
    CHECK(render_clear_last_wid == rw && render_clear_last_on == 1);
    CHECK(rs.win.isOpaque == NO && [rs.win.backgroundColor isEqual:NSColor.clearColor]);
    rounded_layer_ok(rs.box.layer, 12.0, "box after backdrop");
    win_use(rw);
    CHECK(mb_host_window_corner() == 12.0 && mb_host_window_corner_at(2) == 12.0);
    win_use(back);
    // kept warm: hidden and shown again with nothing of its drawing given back
    int trims = render_trim_window_calls;
    mb_host_window_set_visible(rw, 0);
    CHECK(rs.hiddenByApp == YES && !rs.win.isVisible);
    drain_present_and_main();
    CHECK(render_trim_window_calls == trims);
    mb_host_window_set_visible(rw, 1);
    CHECK(rs.hiddenByApp == NO);
  }

  // an ordinary transparent panel: square, no backdrop behind its transparent ground, its hide trims asynchronously
  NSString *plain = @"{\"panel\":true,\"visible\":true,\"x\":60,\"y\":60,\"w\":200,\"h\":100}";
  int pw = mb_host_windows(1, 0, mb_string_from_ns(plain));
  CHECK(pw > 0 && pw != rw);
  MBWinSlot *ps = win_slots[@(pw)];
  CHECK(ps != nil && ps.panel && ps.clearWindow && !ps.keepWarm && ps.cornerRadius == 0.0);
  if (ps) {
    CHECK(ps.box.layer.cornerRadius == 0.0);
    CHECK(mac_apply_backdrop(pw, 1) == 0 && ps.backdropView == nil);
    win_use(pw);
    CHECK(mb_host_window_corner() == 0.0);
    win_use(back);
    int trims = render_trim_window_calls;
    mb_host_window_set_visible(pw, 0);
    CHECK(render_trim_window_calls == trims);
    drain_present_and_main();
    CHECK(render_trim_window_calls == trims + 1);
    mb_host_window_set_visible(pw, 1);
  }

  // a borderless window with a small radius, one with a negative radius (square), and a framed window's own frame
  int bw = mb_host_windows(1, 0, mb_string_from_ns(@"{\"borderless\":true,\"cornerRadius\":5,\"visible\":true}"));
  int nw = mb_host_windows(1, 0, mb_string_from_ns(@"{\"borderless\":true,\"cornerRadius\":-5,\"visible\":true}"));
  int fw = mb_host_windows(1, 0, mb_string_from_ns(@"{\"cornerRadius\":9,\"visible\":true,\"w\":300,\"h\":200}"));
  CHECK(bw > 0 && nw > 0 && fw > 0);
  MBWinSlot *bs = win_slots[@(bw)], *ns = win_slots[@(nw)], *fs = win_slots[@(fw)];
  CHECK(bs && bs.cornerRadius == 5.0 && !bs.keepWarm);
  if (bs) {
    rounded_layer_ok(bs.box.layer, 5.0, "borderless box");
    CHECK(!bs.clearWindow && !bs.win.isOpaque && [bs.win.backgroundColor isEqual:NSColor.clearColor]);
    CHECK(bs.box.layer.backgroundColor && CGColorGetAlpha(bs.box.layer.backgroundColor) == 1.0);
    CHECK(mac_apply_backdrop(bw, 1) == 1 && !bs.win.isOpaque);
    CHECK([bs.win.backgroundColor isEqual:NSColor.clearColor] && !bs.box.layer.backgroundColor);
    CHECK(mac_apply_backdrop(bw, 0) == 1 && !bs.win.isOpaque);
    CHECK([bs.win.backgroundColor isEqual:NSColor.clearColor]);
    CHECK(bs.box.layer.backgroundColor && CGColorGetAlpha(bs.box.layer.backgroundColor) == 1.0);
    // its ground follows the window's appearance, light to dark and back, the material off as on
    CGColorRef grounds[2] = {NULL, NULL};
    NSAppearanceName names[2] = {NSAppearanceNameAqua, NSAppearanceNameDarkAqua};
    for (int i = 0; i < 2; i++) {
      __block CGColorRef g = NULL;
      [[NSAppearance appearanceNamed:names[i]] performAsCurrentDrawingAppearance:^{
        g = CGColorRetain(NSColor.windowBackgroundColor.CGColor);
      }];
      grounds[i] = g;
    }
    CHECK(grounds[0] && grounds[1] && !CGColorEqualToColor(grounds[0], grounds[1]));
    for (int step = 0; step < 4; step++) {
      int dark = step & 1;
      bs.win.appearance = [NSAppearance appearanceNamed:names[dark]];
      [[NSRunLoop currentRunLoop] runUntilDate:[NSDate dateWithTimeIntervalSinceNow:0.05]];
      if (step == 2) CHECK(mac_apply_backdrop(bw, 2) == 1 && mac_apply_backdrop(bw, 0) == 1);
      int same = bs.box.layer.backgroundColor && CGColorEqualToColor(bs.box.layer.backgroundColor, grounds[dark]);
      if (!same) fprintf(stderr, "rounded ground at step %d (%s) not the appearance's\n", step, dark ? "dark" : "light");
      CHECK(same);
    }
    bs.win.appearance = nil;
    CGColorRelease(grounds[0]);
    CGColorRelease(grounds[1]);
  }
  printf("mac_tray_panel: rounded transparent panel and borderless opaque ground with backdrop on/off and appearance checked\n");
  CHECK(ns && ns.cornerRadius == 0.0 && ns.box.layer.cornerRadius == 0.0);
  CHECK(fs && fs.cornerRadius == 0.0 && fs.box.layer.cornerRadius == 0.0);
  win_use(bw);
  CHECK(mb_host_window_corner() == 5.0);
  win_use(nw);
  CHECK(mb_host_window_corner() == 0.0);
  win_use(fw);
  CHECK(mb_host_window_corner() > 0.0);
  win_use(back);

  // (closed as a run of windows does, so the last of them closing does not end this bare run)
  setenv("INVAR_WINDOW", "1", 1);
  NSArray *opened = @[ @(fw), @(nw), @(bw), @(pw), @(rw) ];
  for (NSNumber *k in opened) mb_host_windows(3, k.intValue, mb_string_from_ns(@""));
  CHECK(wait_until(^BOOL {
          for (NSNumber *k in opened)
            if (win_slots[k] != nil) return NO;
          return YES;
        }, MB_TEST_WAIT_MOST, "rounded and kept-warm windows' slots gone as they close",
        ^NSString * { return slots_left(opened); }));
  unsetenv("INVAR_WINDOW");
}

static void (^backdrop_rect_before_present)(void);
static void (^backdrop_rect_after_present)(void);
static BOOL backdrop_rect_do_present;

static void backdrop_rect_frame_cb(int32_t wid, double w, double h, double scale, double t) {
  (void)wid, (void)w, (void)h, (void)scale, (void)t;
  if (backdrop_rect_before_present) backdrop_rect_before_present();
  if (backdrop_rect_do_present) mb_host_present(NULL, 0, 0.0, 0.0, 0.0);
  if (backdrop_rect_after_present) backdrop_rect_after_present();
}

static void run_backdrop_rect_frame_ex(MBWinSlot *slot, BOOL do_present, BOOL force_visible,
                                       void (^before_present)(void), void (^after_present)(void)) {
  mb_frame_fn saved = mb_cb.frame;
  BOOL saved_has_occ = slot.hasOccObserver;
  int saved_occ = slot.cachedOccVisible;
  backdrop_rect_before_present = before_present;
  backdrop_rect_after_present = after_present;
  backdrop_rect_do_present = do_present;
  render_last_layers_changed = -1;
  // Simulate an already-visible, non-revealing window on headless runners without tripping slot.revealing's
  // one-shot spin_changed=1 force flag.
  if (force_visible) {
    slot.hasOccObserver = YES;
    slot.cachedOccVisible = 1;
  }
  mb_cb.frame = backdrop_rect_frame_cb;
  [slot.view drawFrame];
  mb_cb.frame = saved;
  slot.hasOccObserver = saved_has_occ;
  slot.cachedOccVisible = saved_occ;
  backdrop_rect_before_present = nil;
  backdrop_rect_after_present = nil;
}

static void run_backdrop_rect_frame(MBWinSlot *slot, BOOL do_present, void (^before_present)(void),
                                    void (^after_present)(void)) {
  run_backdrop_rect_frame_ex(slot, do_present, YES, before_present, after_present);
}

static void test_backdrop_rect_material_and_sync(void) {
  int back = win_active;
  NSString *clearSpec = @"{\"panel\":true,\"borderless\":true,\"clear\":true,\"visible\":true,"
                        @"\"x\":40,\"y\":40,\"w\":300,\"h\":200}";
  int pw = mb_host_windows(1, 0, mb_string_from_ns(clearSpec));
  CHECK(pw > 0);
  MBWinSlot *ps = win_slots[@(pw)];
  CHECK(ps != nil && ps.clearWindow && ps.box != nil && ps.view != nil);
  if (!ps) {
    win_use(back);
    return;
  }

  CGFloat boxH = ps.box.bounds.size.height;
  Class glassCls = NSClassFromString(@"NSGlassEffectView");

  // 1. In own frame before present: setter only records (no view created yet); after frame ends, view is created
  //    at box.subviews[0] with expected frame/radius/alpha/appearance and renderer saw layers_changed == 1.
  win_use(pw);
  CHECK(mb_host_set_window_backdrop_appearance(-2) == 0);
  CHECK(mb_host_set_window_backdrop_appearance(2) == 0);
  CHECK(mb_host_set_window_backdrop_appearance(1) == 1);
  CHECK(mb_host_set_window_backdrop_opacity(0.65) == 1);
  CHECK(ps.backdropRectView == nil);

  __block BOOL viewNilRightAfterSetter = NO;
  run_backdrop_rect_frame(ps, YES, ^{
    CHECK(mb_host_set_window_backdrop_rect(20.0, 30.0, 160.0, 80.0, 16.0) == 1);
    viewNilRightAfterSetter = (ps.backdropRectView == nil);
  }, nil);
  CHECK(viewNilRightAfterSetter);
  CHECK(render_last_layers_changed == 1);
  CHECK(ps.backdropRectView != nil);
  CHECK(ps.box.subviews.count >= 2 && ps.box.subviews[0] == ps.backdropRectView);
  CGFloat wantY1 = ps.box.isFlipped ? 30.0 : (boxH - 30.0 - 80.0);
  NSRect wantFrame1 = NSMakeRect(20.0, wantY1, 160.0, 80.0);
  CHECK(NSEqualRects(ps.backdropRectView.frame, wantFrame1));
  if (glassCls) {
    CHECK([ps.backdropRectView isKindOfClass:glassCls]);
    CHECK(fabs([[ps.backdropRectView valueForKey:@"cornerRadius"] doubleValue] - 16.0) < 1e-4);
  } else {
    CHECK([ps.backdropRectView isKindOfClass:[NSVisualEffectView class]]);
    CHECK(((NSVisualEffectView *)ps.backdropRectView).maskImage != nil);
  }
  NSPoint insideBox = NSMakePoint(wantFrame1.origin.x + wantFrame1.size.width * 0.5,
                                  wantFrame1.origin.y + wantFrame1.size.height * 0.5);
  CHECK([ps.box hitTest:insideBox] != ps.backdropRectView);
  CHECK([ps.backdropRectView hitTest:NSMakePoint(40.0, 40.0)] == nil);
  CHECK(fabs(ps.backdropRectView.alphaValue - 0.65) < 1e-4);
  CHECK([ps.backdropRectView.appearance.name isEqualToString:NSAppearanceNameDarkAqua]);

  // 9. Consecutive frames with identical rect: renderer receives layers_changed == 0.
  for (int i = 0; i < 4; i++) {
    run_backdrop_rect_frame(ps, YES, ^{
      CHECK(mb_host_set_window_backdrop_rect(20.0, 30.0, 160.0, 80.0, 16.0) == 1);
    }, nil);
    CHECK(render_last_layers_changed == 0);
  }

  // 2. Outside frame: setter leaves view frame unchanged and requests a frame; next presented frame applies it.
  win_use(pw);
  ps.view.wantFrame = NO;
  CHECK(mb_host_set_window_backdrop_rect(30.0, 40.0, 150.0, 70.0, 12.0) == 1);
  CHECK(NSEqualRects(ps.backdropRectView.frame, wantFrame1));
  CHECK(ps.view.wantFrame == YES);
  run_backdrop_rect_frame(ps, YES, nil, nil);
  CGFloat wantY2 = ps.box.isFlipped ? 40.0 : (boxH - 40.0 - 70.0);
  NSRect wantFrame2 = NSMakeRect(30.0, wantY2, 150.0, 70.0);
  CHECK(render_last_layers_changed == 1);
  CHECK(NSEqualRects(ps.backdropRectView.frame, wantFrame2));

  // 3. Inside another window's frame callback, win_use(pw) sets a new rect for pw:
  //    after that other window's frame ends, pw's view is still unchanged and pw requested a frame;
  //    pw's own frame then applies it.
  int ow = mb_host_windows(1, 0, mb_string_from_ns(@"{\"visible\":true,\"w\":240,\"h\":160}"));
  CHECK(ow > 0);
  MBWinSlot *os = win_slots[@(ow)];
  CHECK(os != nil && !os.clearWindow);
  ps.view.wantFrame = NO;
  run_backdrop_rect_frame(os, YES, ^{
    win_use(pw);
    CHECK(mb_host_set_window_backdrop_rect(36.0, 44.0, 140.0, 64.0, 10.0) == 1);
    win_use(ow);
  }, nil);
  CHECK(NSEqualRects(ps.backdropRectView.frame, wantFrame2));
  CHECK(ps.view.wantFrame == YES);
  run_backdrop_rect_frame(ps, YES, nil, nil);
  CGFloat wantY3 = ps.box.isFlipped ? 44.0 : (boxH - 44.0 - 64.0);
  NSRect wantFrame3 = NSMakeRect(36.0, wantY3, 140.0, 64.0);
  CHECK(render_last_layers_changed == 1);
  CHECK(NSEqualRects(ps.backdropRectView.frame, wantFrame3));

  // 4. Failed present (render_present_fail = 1): does not apply; clearing fail and running next frame applies it.
  render_present_fail = 1;
  run_backdrop_rect_frame(ps, YES, ^{
    CHECK(mb_host_set_window_backdrop_rect(42.0, 48.0, 130.0, 60.0, 10.0) == 1);
  }, nil);
  CHECK(render_last_layers_changed == 1);
  CHECK(NSEqualRects(ps.backdropRectView.frame, wantFrame3));
  render_present_fail = 0;
  run_backdrop_rect_frame(ps, YES, nil, nil);
  CGFloat wantY4 = ps.box.isFlipped ? 48.0 : (boxH - 48.0 - 60.0);
  NSRect wantFrame4 = NSMakeRect(42.0, wantY4, 130.0, 60.0);
  CHECK(render_last_layers_changed == 1);
  CHECK(NSEqualRects(ps.backdropRectView.frame, wantFrame4));

  // 5. Present first, then set new rect in the same frame callback: not applied this frame, requests next frame;
  //    next frame applies it.
  ps.view.wantFrame = NO;
  run_backdrop_rect_frame(ps, YES, nil, ^{
    CHECK(mb_host_set_window_backdrop_rect(48.0, 52.0, 120.0, 56.0, 8.0) == 1);
  });
  CHECK(render_last_layers_changed == 0);
  CHECK(NSEqualRects(ps.backdropRectView.frame, wantFrame4));
  CHECK(ps.view.wantFrame == YES);
  run_backdrop_rect_frame(ps, YES, nil, nil);
  CGFloat wantY5 = ps.box.isFlipped ? 52.0 : (boxH - 52.0 - 56.0);
  NSRect wantFrame5 = NSMakeRect(48.0, wantY5, 120.0, 56.0);
  CHECK(render_last_layers_changed == 1);
  CHECK(NSEqualRects(ps.backdropRectView.frame, wantFrame5));

  // 6. Frame callback sets rect and does not call mb_host_present across consecutive frames:
  //    stays owed without self-waking (wantFrame stays NO); next presented frame applies it.
  ps.view.wantFrame = NO;
  run_backdrop_rect_frame(ps, NO, ^{
    CHECK(mb_host_set_window_backdrop_rect(10.0, 15.0, 60.0, 40.0, 8.0) == 1);
  }, nil);
  CHECK(render_last_layers_changed == -1);
  CHECK(NSEqualRects(ps.backdropRectView.frame, wantFrame5));
  CHECK(mac_backdrop_rect_owed(ps) == YES);
  CHECK(ps.view.wantFrame == NO);
  for (int i = 0; i < 3; i++) {
    ps.view.wantFrame = NO;
    run_backdrop_rect_frame(ps, NO, i == 1 ? ^{
      CHECK(mb_host_set_window_backdrop_rect(10.0, 15.0, 60.0, 40.0, 8.0) == 1);
    } : nil, nil);
    CHECK(render_last_layers_changed == -1);
    CHECK(NSEqualRects(ps.backdropRectView.frame, wantFrame5));
    CHECK(mac_backdrop_rect_owed(ps) == YES);
    CHECK(ps.view.wantFrame == NO);
  }
  run_backdrop_rect_frame(ps, YES, nil, nil);
  CGFloat wantY6 = ps.box.isFlipped ? 15.0 : (boxH - 15.0 - 40.0);
  NSRect wantFrame6 = NSMakeRect(10.0, wantY6, 60.0, 40.0);
  CHECK(render_last_layers_changed == 1);
  CHECK(NSEqualRects(ps.backdropRectView.frame, wantFrame6));

  // 6c. Outside-frame set wakes at most once; consecutive non-presenting frames do not re-wake.
  win_use(pw);
  ps.view.wantFrame = NO;
  CHECK(mb_host_set_window_backdrop_rect(12.0, 16.0, 64.0, 42.0, 8.0) == 1);
  CHECK(ps.view.wantFrame == YES);
  for (int i = 0; i < 3; i++) {
    ps.view.wantFrame = NO;
    run_backdrop_rect_frame(ps, NO, nil, nil);
    CHECK(render_last_layers_changed == -1);
    CHECK(NSEqualRects(ps.backdropRectView.frame, wantFrame6));
    CHECK(mac_backdrop_rect_owed(ps) == YES);
    CHECK(ps.view.wantFrame == NO);
  }
  run_backdrop_rect_frame(ps, YES, nil, nil);
  CGFloat wantY6c = ps.box.isFlipped ? 16.0 : (boxH - 16.0 - 42.0);
  NSRect wantFrame6c = NSMakeRect(12.0, wantY6c, 64.0, 42.0);
  CHECK(render_last_layers_changed == 1);
  CHECK(NSEqualRects(ps.backdropRectView.frame, wantFrame6c));
  run_backdrop_rect_frame(ps, YES, ^{
    CHECK(mb_host_set_window_backdrop_rect(10.0, 15.0, 60.0, 40.0, 8.0) == 1);
  }, nil);
  CHECK(NSEqualRects(ps.backdropRectView.frame, wantFrame6));

  // 6b. Invisible window frame: mb_host_present returns early without invoking the renderer;
  //     material stays unchanged and owed without requesting a frame; re-showing holds/schedules a frame.
  win_use(pw);
  mb_host_window_set_visible(pw, 0);
  ps.revealing = NO;
  ps.view.wantFrame = NO;
  run_backdrop_rect_frame_ex(ps, YES, NO, ^{
    CHECK(mb_host_set_window_backdrop_rect(14.0, 18.0, 70.0, 44.0, 9.0) == 1);
  }, nil);
  CHECK(render_last_layers_changed == -1);
  CHECK(NSEqualRects(ps.backdropRectView.frame, wantFrame6));
  CHECK(mac_backdrop_rect_owed(ps) == YES);
  CHECK(ps.view.wantFrame == NO);
  CHECK(ps.view.held == NO);
  mb_host_window_set_visible(pw, 1);
  CHECK(ps.view.held == YES);
  run_backdrop_rect_frame(ps, YES, nil, nil);
  CGFloat wantY6b = ps.box.isFlipped ? 18.0 : (boxH - 18.0 - 44.0);
  NSRect wantFrame6b = NSMakeRect(14.0, wantY6b, 70.0, 44.0);
  CHECK(render_last_layers_changed == 1);
  CHECK(NSEqualRects(ps.backdropRectView.frame, wantFrame6b));
  // Restore wantFrame6 for steps 7-8 below.
  run_backdrop_rect_frame(ps, YES, ^{
    CHECK(mb_host_set_window_backdrop_rect(10.0, 15.0, 60.0, 40.0, 8.0) == 1);
  }, nil);
  CHECK(NSEqualRects(ps.backdropRectView.frame, wantFrame6));

  // 7. Changing only window zoom (without re-calling setter) recomputes frame & radius on the next frame,
  //    and restores when zoom returns to 1.0.
  win_use(pw);
  mb_host_set_window_zoom(2.0);
  run_backdrop_rect_frame(ps, YES, nil, nil);
  CGFloat zoomY = ps.box.isFlipped ? 30.0 : (boxH - 30.0 - 80.0);
  NSRect zoomFrame = NSMakeRect(20.0, zoomY, 120.0, 80.0);
  CHECK(render_last_layers_changed == 1);
  CHECK(NSEqualRects(ps.backdropRectView.frame, zoomFrame));
  CHECK(fabs(ps.backdropRectRadius - 16.0) < 1e-4);

  // 8. Overflowing coordinate under zoom 2.0 returns 0 and leaves both view and desired rect untouched.
  CHECK(mb_host_set_window_backdrop_rect(1e308, 10.0, 100.0, 50.0, 8.0) == 0);
  CHECK(NSEqualRects(ps.backdropRectView.frame, zoomFrame));
  CHECK(ps.backdropRectX == 10.0 && ps.backdropRectW == 60.0);
  mb_host_set_window_zoom(1.0);
  run_backdrop_rect_frame(ps, YES, nil, nil);
  CHECK(NSEqualRects(ps.backdropRectView.frame, wantFrame6));
  CHECK(mac_backdrop_rect_owed(ps) == NO);

  // 9. Native view staging sync in mb_host_present:
  //    - views_dirty == 1 with owed == NO MUST NOT pollute spin_changed (preserves mb_render_hold contract),
  //      while still calling mb_views_on_present(pw, 0/1);
  //    - with owed == YES, spin_changed == 1 and failed present does not apply backdrop rect;
  //    - hidden early return commits via mb_views_on_present(pw, 1) without calling renderer.
  win_use(pw);
  test_views_tx_dirty_override = 1;
  test_views_on_present_calls = 0;
  test_views_on_present_last_wid = -1;
  test_views_on_present_last_presented = -1;
  render_present_fail = 1;
  run_backdrop_rect_frame(ps, YES, nil, nil);
  CHECK(render_last_layers_changed == 0);
  CHECK(test_views_on_present_calls == 1 && test_views_on_present_last_wid == pw &&
        test_views_on_present_last_presented == 0);

  render_present_fail = 0;
  test_views_on_present_calls = 0;
  run_backdrop_rect_frame(ps, YES, nil, nil);
  CHECK(render_last_layers_changed == 0);
  CHECK(test_views_on_present_calls == 1 && test_views_on_present_last_wid == pw &&
        test_views_on_present_last_presented == 1);

  test_views_on_present_calls = 0;
  test_views_on_present_last_wid = -1;
  test_views_on_present_last_presented = -1;
  render_present_fail = 1;
  run_backdrop_rect_frame(ps, YES, ^{
    CHECK(mb_host_set_window_backdrop_rect(22.0, 26.0, 80.0, 48.0, 10.0) == 1);
  }, nil);
  CHECK(render_last_layers_changed == 1);
  CHECK(test_views_on_present_calls == 1 && test_views_on_present_last_wid == pw &&
        test_views_on_present_last_presented == 0);
  CHECK(mac_backdrop_rect_owed(ps) == YES);

  render_present_fail = 0;
  test_views_on_present_calls = 0;
  run_backdrop_rect_frame(ps, YES, nil, nil);
  CGFloat wantY9 = ps.box.isFlipped ? 26.0 : (boxH - 26.0 - 48.0);
  NSRect wantFrame9 = NSMakeRect(22.0, wantY9, 80.0, 48.0);
  CHECK(render_last_layers_changed == 1);
  CHECK(test_views_on_present_calls == 1 && test_views_on_present_last_wid == pw &&
        test_views_on_present_last_presented == 1);
  CHECK(NSEqualRects(ps.backdropRectView.frame, wantFrame9));

  mb_host_window_set_visible(pw, 0);
  test_views_on_present_calls = 0;
  test_views_on_present_last_presented = -1;
  run_backdrop_rect_frame_ex(ps, YES, NO, nil, nil);
  CHECK(render_last_layers_changed == -1);
  CHECK(test_views_on_present_calls == 1 && test_views_on_present_last_wid == pw &&
        test_views_on_present_last_presented == 1);
  mb_host_window_set_visible(pw, 1);
  test_views_tx_dirty_override = 0;
  // Restore wantFrame6 for checks 14-15 below.
  CHECK(mb_host_set_window_backdrop_rect(10.0, 15.0, 60.0, 40.0, 8.0) == 1);
  run_backdrop_rect_frame(ps, YES, nil, nil);
  CHECK(render_last_layers_changed == 1);
  CHECK(NSEqualRects(ps.backdropRectView.frame, wantFrame6));
  CHECK(fabs(ps.backdropRectRadius - 8.0) < 1e-4);

  // 14. Far-edge overflow at zoom 1.0 returns 0 and leaves desired state and view untouched.
  CHECK(mb_host_set_window_backdrop_rect(1e308, 10.0, 1e308, 50.0, 8.0) == 0);
  CHECK(mb_host_set_window_backdrop_rect(10.0, 1e308, 50.0, 1e308, 8.0) == 0);
  CHECK(NSEqualRects(ps.backdropRectView.frame, wantFrame6));
  CHECK(ps.backdropRectX == 10.0 && ps.backdropRectY == 15.0 && ps.backdropRectW == 60.0 && ps.backdropRectH == 40.0);

  // 15. Derived owed: applied A -> set B (no present) -> set back to A -> not owed, next frame layers_changed == 0.
  CHECK(mb_host_set_window_backdrop_rect(22.0, 25.0, 72.0, 42.0, 10.0) == 1);
  CHECK(mac_backdrop_rect_owed(ps) == YES);
  CHECK(mb_host_set_window_backdrop_rect(10.0, 15.0, 60.0, 40.0, 8.0) == 1);
  CHECK(mac_backdrop_rect_owed(ps) == NO);
  run_backdrop_rect_frame(ps, YES, nil, nil);
  CHECK(render_last_layers_changed == 0);

  // 11. Present outside any frame (frame_view == nil): applies on success; leaves owed on failure.
  CHECK(frame_view == nil);
  win_use(pw);
  CHECK(mb_host_set_window_backdrop_rect(16.0, 20.0, 80.0, 48.0, 10.0) == 1);
  CGFloat wantY11a = ps.box.isFlipped ? 20.0 : (boxH - 20.0 - 48.0);
  NSRect wantFrame11a = NSMakeRect(16.0, wantY11a, 80.0, 48.0);
  render_last_layers_changed = -1;
  ps.revealing = YES;
  mb_host_present(NULL, 0, 0.0, 0.0, 0.0);
  CHECK(render_last_layers_changed == 1);
  CHECK(NSEqualRects(ps.backdropRectView.frame, wantFrame11a));
  CHECK(mac_backdrop_rect_owed(ps) == NO);

  render_present_fail = 1;
  CHECK(mb_host_set_window_backdrop_rect(20.0, 24.0, 84.0, 50.0, 10.0) == 1);
  render_last_layers_changed = -1;
  ps.revealing = YES;
  mb_host_present(NULL, 0, 0.0, 0.0, 0.0);
  CHECK(render_last_layers_changed == 1);
  CHECK(NSEqualRects(ps.backdropRectView.frame, wantFrame11a));
  CHECK(mac_backdrop_rect_owed(ps) == YES);
  render_present_fail = 0;
  ps.revealing = YES;
  mb_host_present(NULL, 0, 0.0, 0.0, 0.0);
  CGFloat wantY11b = ps.box.isFlipped ? 24.0 : (boxH - 24.0 - 50.0);
  NSRect wantFrame11b = NSMakeRect(20.0, wantY11b, 84.0, 50.0);
  CHECK(NSEqualRects(ps.backdropRectView.frame, wantFrame11b));

  // 12. Embedded surface clear: mb_embed_clear_visual removes backdropRectView with the canvas while keeping
  //     desired state; failed present leaves both cleared/hidden; succeeded present restores both in one call.
  {
    BOOL saved_embed = embed_mode;
    embed_mode = YES;
    NSRect er = NSMakeRect(0, 0, 300, 200);
    MockStateWindow *hw = [[MockStateWindow alloc] initWithContentRect:er
                                                             styleMask:NSWindowStyleMaskBorderless
                                                               backing:NSBackingStoreBuffered
                                                                 defer:NO];
    hw.releasedWhenClosed = NO;
    hw.mockVisible = YES;
    NSView *content = [[NSView alloc] initWithFrame:er];
    hw.contentView = content;
    NSView *parent = [[NSView alloc] initWithFrame:er];
    [content addSubview:parent];
    int32_t ewid = mb_embed_attach_ex((__bridge void *)parent, 1, 0);
    CHECK(ewid > 0);
    MBWinSlot *es = win_slot_of(ewid);
    CHECK(es != nil && es.clearWindow && es.box != nil && es.view != nil);
    if (es) {
      win_use(ewid);
      run_backdrop_rect_frame(es, YES, ^{
        CHECK(mb_host_set_window_backdrop_rect(12.0, 16.0, 120.0, 64.0, 10.0) == 1);
      }, nil);
      CGFloat eboxH = es.box.bounds.size.height;
      CGFloat ewantY = es.box.isFlipped ? 16.0 : (eboxH - 16.0 - 64.0);
      NSRect ewantFrame = NSMakeRect(12.0, ewantY, 120.0, 64.0);
      CHECK(es.backdropRectView != nil && NSEqualRects(es.backdropRectView.frame, ewantFrame));
      CHECK(mb_embed_clear_visual(ewid) == 1);
      CHECK(es.backdropRectView == nil);
      CHECK(es.backdropRectOn == YES);
      CHECK(es.view.layer.hidden == YES);
      CHECK(mac_backdrop_rect_owed(es) == YES);

      render_present_fail = 1;
      run_backdrop_rect_frame(es, YES, nil, nil);
      CHECK(es.backdropRectView == nil);
      CHECK(es.view.layer.hidden == YES);

      render_present_fail = 0;
      run_backdrop_rect_frame(es, YES, nil, nil);
      CHECK(render_last_layers_changed == 1);
      CHECK(es.backdropRectView != nil && NSEqualRects(es.backdropRectView.frame, ewantFrame));
      CHECK(es.view.layer.hidden == NO);
      mb_embed_detach(ewid);
    }
    [hw close];
    embed_mode = saved_embed;
    win_use(pw);
  }

  // 13. Whole-window backdrop coexistence (both orders) on a clear window with cornerRadius.
  {
    NSString *bwSpec = @"{\"panel\":true,\"borderless\":true,\"clear\":true,\"visible\":true,"
                       @"\"cornerRadius\":12,\"x\":60,\"y\":60,\"w\":280,\"h\":180}";
    int bw = mb_host_windows(1, 0, mb_string_from_ns(bwSpec));
    CHECK(bw > 0);
    MBWinSlot *bs = win_slots[@(bw)];
    CHECK(bs != nil && bs.clearWindow);
    if (bs) {
      win_use(bw);
      // Order A: whole-window backdrop first, then rect.
      CHECK(mb_host_set_window_backdrop(1) == 1);
      CHECK(bs.backdropView != nil && bs.backdropView.hidden == NO);
      render_present_fail = 1;
      run_backdrop_rect_frame(bs, YES, ^{
        CHECK(mb_host_set_window_backdrop_rect(10.0, 10.0, 100.0, 60.0, 8.0) == 1);
      }, nil);
      CHECK(bs.backdropView.hidden == NO && bs.backdropRectView == nil);
      render_present_fail = 0;
      run_backdrop_rect_frame(bs, YES, nil, nil);
      CHECK(render_last_layers_changed == 1);
      CHECK(bs.backdropView.hidden == YES && bs.backdropRectView != nil);

      // Failed present on clear does not unhide whole-window backdrop early.
      render_present_fail = 1;
      run_backdrop_rect_frame(bs, YES, ^{
        CHECK(mb_host_set_window_backdrop_rect(0.0, 0.0, 0.0, 0.0, 0.0) == 1);
      }, nil);
      CHECK(bs.backdropView.hidden == YES && bs.backdropRectView != nil);
      render_present_fail = 0;
      run_backdrop_rect_frame(bs, YES, nil, nil);
      CHECK(render_last_layers_changed == 1);
      CHECK(bs.backdropView.hidden == NO && bs.backdropRectView == nil);

      // Order B: rect applied first, then whole-window backdrop -> newly created backdropView starts hidden;
      // clearing rect unhides it on the next presented frame.
      CHECK(mb_host_set_window_backdrop(0) == 1);
      CHECK(bs.backdropView == nil);
      run_backdrop_rect_frame(bs, YES, ^{
        CHECK(mb_host_set_window_backdrop_rect(12.0, 12.0, 90.0, 50.0, 8.0) == 1);
      }, nil);
      CHECK(bs.backdropRectView != nil);
      CHECK(mb_host_set_window_backdrop(1) == 1);
      CHECK(bs.backdropView != nil && bs.backdropView.hidden == YES);
      run_backdrop_rect_frame(bs, YES, ^{
        CHECK(mb_host_set_window_backdrop_rect(0.0, 0.0, 0.0, 0.0, 0.0) == 1);
      }, nil);
      CHECK(bs.backdropRectView == nil && bs.backdropView.hidden == NO);

      setenv("INVAR_WINDOW", "1", 1);
      mb_host_windows(3, bw, mb_string_from_ns(@""));
      CHECK(wait_until(^BOOL { return win_slots[@(bw)] == nil; }, MB_TEST_WAIT_MOST,
                       "coexistence backdrop test window slot gone", ^NSString * {
                         return slots_left(@[ @(bw) ]);
                       }));
      unsetenv("INVAR_WINDOW");
    }
    win_use(pw);
  }

  // 10. Radius clamping, non-finite coordinate rejection, non-finite radius -> 0, opacity/appearance, clear,
  //     opaque & overlay rejection, and window-close cleanup.
  run_backdrop_rect_frame(ps, YES, ^{
    CHECK(mb_host_set_window_backdrop_rect(24.0, 34.0, 160.0, 80.0, 999.0) == 1);
  }, nil);
  CHECK(fabs(ps.backdropRectRadius - 40.0) < 1e-4);

  NSView *kept = ps.backdropRectView;
  NSRect keptFrame = kept.frame;
  CHECK(mb_host_set_window_backdrop_rect(NAN, 10.0, 100.0, 50.0, 8.0) == 0);
  run_backdrop_rect_frame(ps, YES, nil, nil);
  CHECK(render_last_layers_changed == 0);
  CHECK(ps.backdropRectView == kept && NSEqualRects(ps.backdropRectView.frame, keptFrame));

  run_backdrop_rect_frame(ps, YES, ^{
    CHECK(mb_host_set_window_backdrop_rect(10.0, 10.0, 100.0, 50.0, NAN) == 1);
  }, nil);
  CHECK(ps.backdropRectView != nil && fabs(ps.backdropRectRadius - 0.0) < 1e-4);
  if (glassCls) {
    CHECK(fabs([[ps.backdropRectView valueForKey:@"cornerRadius"] doubleValue] - 0.0) < 1e-4);
  } else {
    CHECK(((NSVisualEffectView *)ps.backdropRectView).maskImage == nil);
  }
  run_backdrop_rect_frame(ps, YES, ^{
    CHECK(mb_host_set_window_backdrop_rect(12.0, 10.0, 100.0, 50.0, INFINITY) == 1);
  }, nil);
  CHECK(ps.backdropRectView != nil && fabs(ps.backdropRectRadius - 0.0) < 1e-4);
  if (glassCls) {
    CHECK(fabs([[ps.backdropRectView valueForKey:@"cornerRadius"] doubleValue] - 0.0) < 1e-4);
  } else {
    CHECK(((NSVisualEffectView *)ps.backdropRectView).maskImage == nil);
  }

  run_backdrop_rect_frame(ps, YES, ^{
    CHECK(mb_host_set_window_backdrop_opacity(0.35) == 1);
  }, nil);
  CHECK(fabs(ps.backdropRectView.alphaValue - 0.35) < 1e-4);
  run_backdrop_rect_frame(ps, YES, ^{
    CHECK(mb_host_set_window_backdrop_opacity(-0.5) == 1);
  }, nil);
  CHECK(fabs(ps.backdropRectView.alphaValue - 0.0) < 1e-4);
  run_backdrop_rect_frame(ps, YES, ^{
    CHECK(mb_host_set_window_backdrop_opacity(2.0) == 1);
  }, nil);
  CHECK(fabs(ps.backdropRectView.alphaValue - 1.0) < 1e-4);
  CHECK(mb_host_set_window_backdrop_opacity(NAN) == 0);
  CHECK(mb_host_set_window_backdrop_opacity(INFINITY) == 0);

  run_backdrop_rect_frame(ps, YES, ^{
    CHECK(mb_host_set_window_backdrop_appearance(0) == 1);
  }, nil);
  CHECK([ps.backdropRectView.appearance.name isEqualToString:NSAppearanceNameAqua]);
  run_backdrop_rect_frame(ps, YES, ^{
    CHECK(mb_host_set_window_backdrop_appearance(-1) == 1);
  }, nil);
  CHECK(ps.backdropRectView.appearance == nil);
  CHECK(mb_host_set_window_backdrop_appearance(99) == 0);

  // Clear ignores non-finite radius; repeated clear does not trigger layers_changed.
  run_backdrop_rect_frame(ps, YES, ^{
    CHECK(mb_host_set_window_backdrop_rect(0.0, 0.0, 0.0, 0.0, NAN) == 1);
  }, nil);
  CHECK(render_last_layers_changed == 1);
  CHECK(ps.backdropRectView == nil);
  run_backdrop_rect_frame(ps, YES, ^{
    CHECK(mb_host_set_window_backdrop_rect(0.0, 0.0, 0.0, 0.0, 0.0) == 1);
  }, nil);
  CHECK(render_last_layers_changed == 0);

  // Opaque window rejects non-empty rect/appearance/opacity, accepts clear.
  win_use(ow);
  CHECK(mb_host_set_window_backdrop_rect(10.0, 10.0, 100.0, 50.0, 8.0) == 0);
  CHECK(os.backdropRectView == nil);
  CHECK(mb_host_set_window_backdrop_appearance(0) == 0);
  CHECK(mb_host_set_window_backdrop_opacity(0.5) == 0);
  CHECK(mb_host_set_window_backdrop_rect(0.0, 0.0, 0.0, 0.0, 0.0) == 1);

  // Overlay window rejects non-empty rect/appearance/opacity, accepts clear.
  win_use(pw);
  ps.overlay = YES;
  CHECK(mb_host_set_window_backdrop_rect(10.0, 10.0, 100.0, 50.0, 8.0) == 0);
  CHECK(mb_host_set_window_backdrop_appearance(0) == 0);
  CHECK(mb_host_set_window_backdrop_opacity(0.5) == 0);
  CHECK(mb_host_set_window_backdrop_rect(0.0, 0.0, 0.0, 0.0, 0.0) == 1);
  ps.overlay = NO;

  // Closing the window immediately clears the material view and all desired/applied slot state.
  run_backdrop_rect_frame(ps, YES, ^{
    CHECK(mb_host_set_window_backdrop_rect(12.0, 12.0, 90.0, 50.0, 10.0) == 1);
    CHECK(mb_host_set_window_backdrop_appearance(1) == 1);
    CHECK(mb_host_set_window_backdrop_opacity(0.5) == 1);
  }, nil);
  CHECK(ps.backdropRectView != nil);
  setenv("INVAR_WINDOW", "1", 1);
  NSArray *opened = @[ @(ow), @(pw) ];
  for (NSNumber *k in opened) mb_host_windows(3, k.intValue, mb_string_from_ns(@""));
  CHECK(wait_until(^BOOL {
          for (NSNumber *k in opened)
            if (win_slots[k] != nil) return NO;
          return YES;
        }, MB_TEST_WAIT_MOST, "backdrop rect test windows' slots gone as they close",
        ^NSString * { return slots_left(opened); }));
  unsetenv("INVAR_WINDOW");
  CHECK(ps.backdropRectView == nil);
  CHECK(ps.backdropRectOn == NO);
  CHECK(ps.backdropRectHasFrame == NO);
  CHECK(fabs(ps.backdropRectOpacity - 1.0) < 1e-4);
  CHECK(ps.backdropRectAppearance == -1);
  win_use(back);
  printf("mac_tray_panel: backdrop rect material, appearance, opacity, sync and cleanup checked\n");
}

static void test_role_sizes(void) {
  NSString *role = NSUUID.UUID.UUIDString;
  for (NSString *phase in @[ @"--role-save", @"--role-read" ]) {
    NSTask *task = [NSTask new];
    task.executableURL = [NSURL fileURLWithPath:@(g_self_exe_path)];
    task.arguments = @[ phase, role ];
    CHECK([task launchAndReturnError:NULL]);
    [task waitUntilExit];
    CHECK(task.terminationStatus == 0);
    if (task.terminationStatus) break;
  }
  [NSWindow removeFrameUsingName:[@"MBWindow_" stringByAppendingString:role]];
}

@interface MockPrimaryWindow : MBWindow
@property(nonatomic) BOOL mockVisible;
@property(nonatomic) BOOL mockZoomed;
@property(nonatomic) BOOL mockMini;
@property(nonatomic) BOOL mockInLiveResize;
@property(nonatomic) BOOL mockFullScreen;
@property(nonatomic) NSRect mockScreenFrame;
@property(nonatomic) BOOL useMockScreenFrame;
@property(nonatomic) int orderOutCalls;
@property(nonatomic) double maxSetFrameWidth;
@property(nonatomic, copy) void (^onOrderFront)(void);
@end

@implementation MockPrimaryWindow
- (BOOL)isVisible { return self.mockVisible; }
- (BOOL)isZoomed { return self.mockZoomed; }
- (BOOL)isMiniaturized { return self.mockMini; }
- (BOOL)inLiveResize { return self.mockInLiveResize; }
- (NSWindowStyleMask)styleMask {
  NSWindowStyleMask base = [super styleMask];
  return self.mockFullScreen ? (base | NSWindowStyleMaskFullScreen) : (base & ~NSWindowStyleMaskFullScreen);
}
- (NSRect)constrainFrameRect:(NSRect)frameRect toScreen:(NSScreen *)screen {
  (void)screen;
  return frameRect;
}
- (void)setFrame:(NSRect)frameRect display:(BOOL)flag {
  if (frameRect.size.width > self.maxSetFrameWidth) self.maxSetFrameWidth = frameRect.size.width;
  [super setFrame:frameRect display:flag];
}
- (void)orderOut:(id)sender {
  (void)sender;
  self.orderOutCalls++;
  self.mockVisible = NO;
}
- (void)makeKeyAndOrderFront:(id)sender {
  (void)sender;
  self.mockVisible = YES;
  if (self.onOrderFront) self.onOrderFront();
}
- (void)orderFront:(id)sender {
  (void)sender;
  self.mockVisible = YES;
}
- (void)orderBack:(id)sender { (void)sender; }
- (NSString *)stringWithSavedFrame {
  NSRect f = self.frame;
  NSRect s = self.useMockScreenFrame ? self.mockScreenFrame : (self.screen ? self.screen.frame : NSMakeRect(0, 0, 1920, 1080));
  return [NSString stringWithFormat:@"%.0f %.0f %.0f %.0f %.0f %.0f %.0f %.0f ",
                                    f.origin.x, f.origin.y, f.size.width, f.size.height,
                                    s.origin.x, s.origin.y, s.size.width, s.size.height];
}
@end

static NSString *test_primary_state_n(NSUserDefaults *ud, NSString *stateKey) {
  NSDictionary *d = [ud dictionaryForKey:stateKey];
  id v = d[@"n"];
  return [v isKindOfClass:NSString.class] ? (NSString *)v : nil;
}

static NSString *test_primary_state_z(NSUserDefaults *ud, NSString *stateKey) {
  NSDictionary *d = [ud dictionaryForKey:stateKey];
  id v = d[@"z"];
  return [v isKindOfClass:NSString.class] ? (NSString *)v : nil;
}

static BOOL test_primary_state_no_z(NSUserDefaults *ud, NSString *stateKey) {
  NSDictionary *d = [ud dictionaryForKey:stateKey];
  return d != nil && d[@"z"] == nil;
}

static NSSet<NSString *> *g_primary_spy_keys = nil;
static NSMutableArray<NSDictionary *> *g_primary_spy_writes = nil;

@interface NSUserDefaults (MBPrimaryTestWriteSpy)
- (void)mb_test_spy_setObject:(id)value forKey:(NSString *)defaultName;
@end

@implementation NSUserDefaults (MBPrimaryTestWriteSpy)
- (void)mb_test_spy_setObject:(id)value forKey:(NSString *)defaultName {
  @synchronized([NSUserDefaults class]) {
    if (g_primary_spy_keys && defaultName && [g_primary_spy_keys containsObject:defaultName]) {
      id valCopy = (value && [value conformsToProtocol:@protocol(NSCopying)]) ? [value copy] : (value ?: NSNull.null);
      [g_primary_spy_writes addObject:@{ @"key" : [defaultName copy], @"value" : valCopy }];
    }
  }
  [self mb_test_spy_setObject:value forKey:defaultName];
}
@end

static int primary_child(NSString *phase, NSString *tag) {
  [NSApp setActivationPolicy:NSApplicationActivationPolicyProhibited];
  fake_in_bundle = YES;
  embed_mode = 0;
  window_held = NO;
  window_shown = YES;
  window_hidden = 0;
  first_put_away = 0;
  first_putting_away = 0;
  mac_quitting = NO;
  unsetenv("INVAR_WINDOW");
  unsetenv("INVAR_SCRIPT");
  looked_at_env_ready = NO;
  app_delegate = [MBAppDelegate new];
  NSApp.delegate = app_delegate;

  NSString *normalKey = [@"NSWindow Frame TestPrimary_" stringByAppendingString:tag];
  NSString *stateKey = [@"MBWindowPlacement_TestPrimary_" stringByAppendingString:tag];
  mac_primary_reset_state(normalKey, stateKey);

  MbPlaceRect bounds[3] = {
      {0, 0, 1920, 1080},
      {-1312, 232, 1312, 848},
      {-2392, -247, 1080, 1920},
  };
  MbPlaceRect works[3] = {
      {0, 0, 1920, 1055},
      {-1312, 232, 1312, 823},
      {-2392, -247, 1080, 1895},
  };

  MockPrimaryWindow *w = [[MockPrimaryWindow alloc] initWithContentRect:NSMakeRect(100, 100, 900, 720)
                                                              styleMask:NSWindowStyleMaskTitled |
                                                                        NSWindowStyleMaskClosable |
                                                                        NSWindowStyleMaskResizable
                                                                backing:NSBackingStoreBuffered
                                                                  defer:NO];
  w.releasedWhenClosed = NO;
  w.alphaValue = 0.0;
  w.ignoresMouseEvents = YES;
  w.mockVisible = YES;
  w.useMockScreenFrame = YES;
  w.mockScreenFrame = NSMakeRect(-2392, -247, 1080, 1920);
  MBWinSlot *s0 = win_slot_of(0);
  s0.win = w;
  s0.wid = 0;
  s0.closing = NO;
  s0.fullScreenOn = NO;
  s0.fullScreenEntering = NO;
  s0.fullScreenExiting = NO;
  s0.hideAfterFullScreenExit = NO;

  NSUserDefaults *ud = NSUserDefaults.standardUserDefaults;
  if ([phase isEqualToString:@"--primary-save"]) {
    [w setFrame:NSMakeRect(-2200, -100, 820, 1500) display:NO];
    mac_primary_schedule_save(s0);
    // Not written yet before 200ms debounce, then synchronously flushed by Cmd+W hide_window_safely.
    CHECK([ud objectForKey:stateKey] == nil && [ud stringForKey:normalKey] == nil);
    hide_window_safely(w, s0, YES);
    NSString *savedNormal = test_primary_state_n(ud, stateKey);
    CHECK(savedNormal.length > 0 && [savedNormal hasPrefix:@"-2200 -100 820 1500 "]);
    CHECK(test_primary_state_no_z(ud, stateKey));
    CHECK([[ud stringForKey:normalKey] isEqualToString:savedNormal]);
    // Zoomed state saves atomically in stateKey without clobbering normal frame.
    w.mockVisible = YES;
    first_put_away = 0;
    window_hidden = 0;
    w.mockZoomed = YES;
    [w setFrame:NSMakeRect(-2392, -247, 1080, 1895) display:NO];
    mac_primary_flush(s0);
    CHECK([test_primary_state_n(ud, stateKey) isEqualToString:savedNormal]);
    CHECK([test_primary_state_z(ud, stateKey) hasPrefix:@"-2392 -247 1080 1895 "]);
    CHECK([[ud stringForKey:normalKey] isEqualToString:savedNormal]);
    // Simulate quitting after hide: must preserve both normal and zoomed state.
    hide_window_safely(w, s0, YES);
    [app_delegate applicationWillTerminate:[NSNotification notificationWithName:NSApplicationWillTerminateNotification
                                                                         object:NSApp]];
    CHECK([test_primary_state_n(ud, stateKey) isEqualToString:savedNormal]);
    CHECK([test_primary_state_z(ud, stateKey) hasPrefix:@"-2392 -247 1080 1895 "]);
    [w orderOut:nil];
    [w close];
    return failed;
  }

  // --primary-read: fresh process restores zoomed frame on screen 2, then unzoomed normal frame on screen 2.
  int howZoom = mac_primary_restore_window_with_screens(s0, bounds, works, 3, bounds[0], works[0], 0, 0, normalKey,
                                                        stateKey);
  CHECK(howZoom == 2);
  CHECK(NSEqualRects(w.frame, NSMakeRect(-2392, -247, 1080, 1895)));
  CHECK([s0.savedFrame hasPrefix:@"-2200 -100 820 1500 "]);
  CHECK(primary_is_zoomed == YES);
  [ud removeObjectForKey:stateKey];
  mac_primary_reset_state(normalKey, stateKey);
  int howNormal = mac_primary_restore_window_with_screens(s0, bounds, works, 3, bounds[0], works[0], 0, 0, normalKey,
                                                          stateKey);
  CHECK(howNormal == 1);
  CHECK(NSEqualRects(w.frame, NSMakeRect(-2200, -100, 820, 1500)));
  [w orderOut:nil];
  [w close];
  return failed;
}

// The save on its way (mac_primary_schedule_save's timer) waited for until the timer itself has gone off, however late a
// loaded runner is. NO when none is on its way: what was to start one never did, or something took it back.
static BOOL primary_save_ran(void) {
  NSTimer *timer = primary_save_timer;
  return timer && wait_until(^BOOL { return !timer.valid; }, MB_TEST_WAIT_MOST, "the window's place to be saved", nil);
}
// What decides a save, said beside a red one.
static void say_primary_state(int line, NSWindow *w) {
  NSScreen *live = w.screen ?: NSScreen.screens.firstObject;
  fprintf(stderr, "mac_tray_panel_test:%d: timer %d, frame %s, kept %d at %s, awaiting %d for %.2f s, moved %d, screen known %d "
                  "live %d work (%g %g %g %g), now %s\n",
          line, primary_save_timer != nil, NSStringFromRect(w.frame).UTF8String, primary_preserve_unmoved,
          NSStringFromRect(primary_fallback_frame).UTF8String, primary_awaiting_relocation,
          primary_reloc_deadline > 0 ? primary_reloc_deadline - CACurrentMediaTime() : 0.0, primary_local_moved,
          primary_last_screen_valid, primary_last_screen_from_live, primary_last_screen_work.x, primary_last_screen_work.y,
          primary_last_screen_work.w, primary_last_screen_work.h, NSStringFromRect(live.visibleFrame).UTF8String);
}
#define CHECK_SAVED(w, was)                                                            \
  do {                                                                                 \
    BOOL _ran = primary_save_ran();                                                    \
    BOOL _saved = [test_primary_state_n(ud, stateKey) hasPrefix:(was)];                \
    if (!_ran || !_saved) say_primary_state(__LINE__, (w));                            \
    CHECK(_ran);                                                                       \
    CHECK(_saved);                                                                     \
  } while (0)

static void test_primary_window_placement(void) {
  BOOL saved_in_bundle = fake_in_bundle;
  int saved_embed = embed_mode;
  BOOL saved_held = window_held;
  BOOL saved_shown = window_shown;
  int saved_hidden = window_hidden;
  int saved_put_away = first_put_away;
  int saved_putting_away = first_putting_away;
  BOOL saved_quitting = mac_quitting;
  BOOL saved_terminated = mac_terminated;
  uint64_t saved_put_away_at = put_away_at;
  int saved_center_pending = window_center_pending;
  BOOL saved_env_ready = looked_at_env_ready;
  int saved_env_cached = looked_at_env_cached;
  MBAppDelegate *saved_delegate = app_delegate;
  MBWinSlot *s0 = win_slot_of(0);
  NSWindow *saved_w0 = s0.win;
  NSString *saved_slot_frame = s0.savedFrame;
  NSRect saved_normal_rect = s0.normalFrame;
  NSSize saved_normal_content = s0.normalContentSize;
  BOOL saved_closing = s0.closing;
  BOOL saved_fs_on = s0.fullScreenOn;
  BOOL saved_fs_enter = s0.fullScreenEntering;
  BOOL saved_fs_exit = s0.fullScreenExiting;
  BOOL saved_hide_after_fs = s0.hideAfterFullScreenExit;
  BOOL saved_revealing = s0.revealing;
  double saved_reveal_until = s0.revealUntil;
  int saved_cached_occ = s0.cachedOccVisible;
  NSMutableArray *saved_obs = s0.observers;
  NSString *saved_env_script = invar_getenv("INVAR_SCRIPT") ? @(invar_getenv("INVAR_SCRIPT")) : nil;
  NSString *saved_env_window = invar_getenv("INVAR_WINDOW") ? @(invar_getenv("INVAR_WINDOW")) : nil;
  NSString *saved_env_frame = invar_getenv("INVAR_FRAME") ? @(invar_getenv("INVAR_FRAME")) : nil;
  NSString *saved_env_win = invar_getenv("INVAR_WIN") ? @(invar_getenv("INVAR_WIN")) : nil;
  NSString *saved_primary_frame_key = [primary_frame_key_override copy];
  NSString *saved_primary_state_key = [primary_state_key_override copy];

  NSString *tag = NSUUID.UUID.UUIDString;
  NSString *normalKey = [@"NSWindow Frame TestPrimary_" stringByAppendingString:tag];
  NSString *stateKey = [@"MBWindowPlacement_TestPrimary_" stringByAppendingString:tag];
  NSUserDefaults *ud = NSUserDefaults.standardUserDefaults;
  [ud removeObjectForKey:normalKey];
  [ud removeObjectForKey:stateKey];

  MbPlaceRect bounds[3] = {
      {0, 0, 1920, 1080},
      {-1312, 232, 1312, 848},
      {-2392, -247, 1080, 1920},
  };
  MbPlaceRect works[3] = {
      {0, 0, 1920, 1055},
      {-1312, 232, 1312, 823},
      {-2392, -247, 1080, 1895},
  };

  fake_in_bundle = YES;
  embed_mode = 0;
  window_held = NO;
  window_shown = YES;
  window_hidden = 0;
  first_put_away = 0;
  first_putting_away = 0;
  mac_quitting = NO;
  mac_terminated = NO;
  put_away_at = 0;
  window_center_pending = 0;
  unsetenv("INVAR_SCRIPT");
  unsetenv("INVAR_WINDOW");
  unsetenv("INVAR_FRAME");
  unsetenv("INVAR_WIN");
  looked_at_env_ready = NO;
  if (!app_delegate) app_delegate = [MBAppDelegate new];

  MockPrimaryWindow *w = [[MockPrimaryWindow alloc] initWithContentRect:NSMakeRect(100, 100, 900, 720)
                                                              styleMask:NSWindowStyleMaskTitled |
                                                                        NSWindowStyleMaskClosable |
                                                                        NSWindowStyleMaskResizable
                                                                backing:NSBackingStoreBuffered
                                                                  defer:NO];
  w.releasedWhenClosed = NO;
  w.alphaValue = 0.0;
  w.ignoresMouseEvents = YES;
  w.mockVisible = YES;
  w.useMockScreenFrame = YES;
  w.mockScreenFrame = NSMakeRect(-2392, -247, 1080, 1920);
  s0.win = w;
  s0.wid = 0;
  s0.closing = NO;
  s0.fullScreenOn = NO;
  s0.fullScreenEntering = NO;
  s0.fullScreenExiting = NO;
  s0.hideAfterFullScreenExit = NO;
  s0.savedFrame = nil;
  s0.normalFrame = NSZeroRect;
  s0.normalContentSize = NSZeroSize;
  s0.observers = [NSMutableArray new];

  // (a) Contrast with AppKit's setFrameFromString: on a tall negative-coordinate vertical monitor (diagnostic log only).
  NSString *tallSaved = @"-2200 -100 800 1500 -2392 -247 1080 1920 ";
  NSWindow *appkitWin = [[NSWindow alloc] initWithContentRect:NSMakeRect(100, 100, 900, 720)
                                                    styleMask:NSWindowStyleMaskTitled | NSWindowStyleMaskClosable |
                                                              NSWindowStyleMaskResizable
                                                      backing:NSBackingStoreBuffered
                                                        defer:NO];
  appkitWin.releasedWhenClosed = NO;
  [appkitWin setFrameFromString:tallSaved];
  BOOL appkitMatchesTall = NSEqualRects(appkitWin.frame, NSMakeRect(-2200, -100, 800, 1500));
  NSLog(@"primary restore vs AppKit: saved=(-2200 -100 800 1500), AppKit got %@ (exact=%d)",
        NSStringFromRect(appkitWin.frame), appkitMatchesTall);
  [appkitWin orderOut:nil];
  [appkitWin close];

  mac_primary_reset_state(normalKey, stateKey);
  [ud setObject:tallSaved forKey:normalKey];
  int how = mac_primary_restore_window_with_screens(s0, bounds, works, 3, bounds[0], works[0], 0, 0, normalKey,
                                                    stateKey);
  CHECK(how == 1);
  CHECK(NSEqualRects(w.frame, NSMakeRect(-2200, -100, 800, 1500)));
  CHECK([s0.savedFrame isEqualToString:tallSaved]);
  CHECK(primary_is_zoomed == NO && primary_written_init == YES);

  // (b) 200ms debounce timer + synchronous flush on hide_window_safely (Cmd+W) + quit while hidden.
  mac_primary_reset_state(normalKey, stateKey);
  [ud removeObjectForKey:normalKey];
  [ud removeObjectForKey:stateKey];
  s0.savedFrame = nil;
  [w setFrame:NSMakeRect(-1200, 300, 900, 650) display:NO];
  w.mockScreenFrame = NSMakeRect(-1312, 232, 1312, 848);
  mac_primary_schedule_save(s0);
  CHECK([ud objectForKey:stateKey] == nil && [ud stringForKey:normalKey] == nil);
  CHECK_SAVED(w, @"-1200 300 900 650 ");
  CHECK(test_primary_state_no_z(ud, stateKey));
  CHECK([[ud stringForKey:normalKey] hasPrefix:@"-1200 300 900 650 "]);

  [w setFrame:NSMakeRect(-1150, 310, 920, 660) display:NO];
  mac_primary_schedule_save(s0);
  CHECK([test_primary_state_n(ud, stateKey) hasPrefix:@"-1200 300 900 650 "]);  // still debounced
  hide_window_safely(w, s0, YES);
  NSString *flushed = test_primary_state_n(ud, stateKey);
  CHECK([flushed hasPrefix:@"-1150 310 920 660 "]);
  CHECK([[ud stringForKey:normalKey] isEqualToString:flushed]);
  // Waiting past 200ms and quitting while hidden must not lose or overwrite the flushed frame.
  [[NSRunLoop currentRunLoop] runUntilDate:[NSDate dateWithTimeIntervalSinceNow:0.25]];
  [app_delegate applicationWillTerminate:[NSNotification notificationWithName:NSApplicationWillTerminateNotification
                                                                       object:NSApp]];
  CHECK([test_primary_state_n(ud, stateKey) isEqualToString:flushed]);
  CHECK([[ud stringForKey:normalKey] isEqualToString:flushed]);
  mac_quitting = NO;
  w.mockVisible = YES;
  first_put_away = 0;
  window_hidden = 0;

  // (c) Zoom saves atomically inside stateKey without overwriting normal frame; unzoom removes "z" and updates "n".
  w.mockZoomed = YES;
  [w setFrame:NSMakeRect(-1312, 232, 1312, 823) display:NO];
  mac_primary_flush(s0);
  CHECK([test_primary_state_n(ud, stateKey) isEqualToString:flushed]);
  CHECK([test_primary_state_z(ud, stateKey) hasPrefix:@"-1312 232 1312 823 "]);
  CHECK([[ud stringForKey:normalKey] isEqualToString:flushed]);
  // Restoring how==2 and quitting without moving/resizing (even if mockZoomed reports NO) preserves both fields.
  NSString *savedZoom = test_primary_state_z(ud, stateKey);
  w.mockZoomed = NO;
  mac_primary_reset_state(normalKey, stateKey);
  int howZoom = mac_primary_restore_window_with_screens(s0, bounds, works, 3, bounds[0], works[0], 0, 0, normalKey,
                                                        stateKey);
  CHECK(howZoom == 2 && NSEqualRects(w.frame, NSMakeRect(-1312, 232, 1312, 823)));
  CHECK([s0.savedFrame isEqualToString:flushed]);
  mac_primary_flush(s0);
  CHECK([test_primary_state_n(ud, stateKey) isEqualToString:flushed]);
  CHECK([test_primary_state_z(ud, stateKey) isEqualToString:savedZoom]);
  // Unzooming to a new normal frame clears "z" and updates "n" atomically.
  [w setFrame:NSMakeRect(-1100, 320, 880, 640) display:NO];
  mac_primary_flush(s0);
  CHECK([test_primary_state_n(ud, stateKey) hasPrefix:@"-1100 320 880 640 "]);
  CHECK(test_primary_state_no_z(ud, stateKey));
  CHECK([[ud stringForKey:normalKey] hasPrefix:@"-1100 320 880 640 "]);
  NSString *normalBeforeGuards = test_primary_state_n(ud, stateKey);

  // (d) State guards: full screen, transitions, hideAfterFullScreenExit, minimized, live resize, hidden, held.
  [w setFrame:NSMakeRect(10, 10, 500, 400) display:NO];
  s0.fullScreenOn = YES; mac_primary_flush(s0); s0.fullScreenOn = NO;
  CHECK([test_primary_state_n(ud, stateKey) isEqualToString:normalBeforeGuards]);
  s0.fullScreenEntering = YES; mac_primary_flush(s0); s0.fullScreenEntering = NO;
  CHECK([test_primary_state_n(ud, stateKey) isEqualToString:normalBeforeGuards]);
  s0.fullScreenExiting = YES; mac_primary_flush(s0); s0.fullScreenExiting = NO;
  CHECK([test_primary_state_n(ud, stateKey) isEqualToString:normalBeforeGuards]);
  s0.hideAfterFullScreenExit = YES; mac_primary_flush(s0); s0.hideAfterFullScreenExit = NO;
  CHECK([test_primary_state_n(ud, stateKey) isEqualToString:normalBeforeGuards]);
  w.mockFullScreen = YES; mac_primary_flush(s0); w.mockFullScreen = NO;
  CHECK([test_primary_state_n(ud, stateKey) isEqualToString:normalBeforeGuards]);
  w.mockMini = YES; mac_primary_flush(s0); w.mockMini = NO;
  CHECK([test_primary_state_n(ud, stateKey) isEqualToString:normalBeforeGuards]);
  w.mockInLiveResize = YES; mac_primary_flush(s0); w.mockInLiveResize = NO;
  CHECK([test_primary_state_n(ud, stateKey) isEqualToString:normalBeforeGuards]);
  w.mockVisible = NO; mac_primary_flush(s0); w.mockVisible = YES;
  CHECK([test_primary_state_n(ud, stateKey) isEqualToString:normalBeforeGuards]);
  first_put_away = 1; mac_primary_flush(s0); first_put_away = 0;
  CHECK([test_primary_state_n(ud, stateKey) isEqualToString:normalBeforeGuards]);
  window_hidden = 1; mac_primary_flush(s0); window_hidden = 0;
  CHECK([test_primary_state_n(ud, stateKey) isEqualToString:normalBeforeGuards]);
  window_held = YES; window_shown = NO; mac_primary_flush(s0); window_held = NO; window_shown = YES;
  CHECK([test_primary_state_n(ud, stateKey) isEqualToString:normalBeforeGuards]);

  // (e) Disconnected monitor fallback keeps original disk value until user manually moves/resizes.
  [ud setObject:tallSaved forKey:normalKey];
  [ud setObject:@{ @"n" : tallSaved } forKey:stateKey];
  mac_primary_reset_state(normalKey, stateKey);
  int howGone = mac_primary_restore_window_with_screens(s0, bounds, works, 1, bounds[0], works[0], 0, 0, normalKey,
                                                        stateKey);
  CHECK(howGone == 3);
  CHECK(s0.savedFrame == nil);
  CHECK(NSEqualRects(w.frame, NSMakeRect(560, 0, 800, 1055)));
  mac_primary_flush(s0);
  CHECK([test_primary_state_n(ud, stateKey) isEqualToString:tallSaved]);
  // User manually moves window on fallback screen -> now persists the new frame.
  [w setFrame:NSMakeRect(400, 120, 820, 700) display:NO];
  w.mockScreenFrame = NSMakeRect(0, 0, 1920, 1080);
  mac_primary_flush(s0);
  CHECK([test_primary_state_n(ud, stateKey) hasPrefix:@"400 120 820 700 "]);
  CHECK([[ud stringForKey:normalKey] hasPrefix:@"400 120 820 700 "]);

  // (e2) Observer integration: stray move at fallback rect does not clobber; real move/resize/end-live-resize saves.
  [ud setObject:tallSaved forKey:normalKey];
  [ud setObject:@{ @"n" : tallSaved } forKey:stateKey];
  mac_primary_reset_state(normalKey, stateKey);
  mac_primary_install_observers(s0);
  CHECK(mac_primary_restore_window_with_screens(s0, bounds, works, 1, bounds[0], works[0], 0, 0, normalKey,
                                                stateKey) == 3);
  [[NSNotificationCenter defaultCenter] postNotificationName:NSWindowDidMoveNotification object:w];
  [[NSRunLoop currentRunLoop] runUntilDate:[NSDate dateWithTimeIntervalSinceNow:0.25]];
  CHECK([test_primary_state_n(ud, stateKey) isEqualToString:tallSaved]);
  [w setFrame:NSMakeRect(300, 150, 850, 680) display:NO];
  [[NSNotificationCenter defaultCenter] postNotificationName:NSWindowDidMoveNotification object:w];
  CHECK_SAVED(w, @"300 150 850 680 ");
  [w setFrame:NSMakeRect(300, 150, 910, 710) display:NO];
  [[NSNotificationCenter defaultCenter] postNotificationName:NSWindowDidResizeNotification object:w];
  CHECK_SAVED(w, @"300 150 910 710 ");
  [w setFrame:NSMakeRect(320, 160, 930, 720) display:NO];
  [[NSNotificationCenter defaultCenter] postNotificationName:NSWindowDidEndLiveResizeNotification object:w];
  CHECK_SAVED(w, @"320 160 930 720 ");
  // The Dock takes a point of the work area (an app opened) while a resize waits to be saved: told of by the save's own
  // look at the screens first, then by the system first. The window had no cause to be moved: the resize is saved.
  Method visible = class_getInstanceMethod(NSScreen.class, @selector(visibleFrame));
  IMP visibleWas = method_getImplementation(visible);
  __block double dock = 0.0;
  method_setImplementation(visible, imp_implementationWithBlock(^NSRect(NSScreen *scr) {
    NSRect r = ((NSRect(*)(id, SEL))visibleWas)(scr, @selector(visibleFrame));
    return NSMakeRect(NSMinX(r), NSMinY(r) + dock, NSWidth(r), NSHeight(r) - dock);
  }));
  [w setFrame:NSMakeRect(320, 160, 940, 730) display:NO];
  [[NSNotificationCenter defaultCenter] postNotificationName:NSWindowDidResizeNotification object:w];
  dock = 1.0;
  CHECK_SAVED(w, @"320 160 940 730 ");
  [w setFrame:NSMakeRect(320, 160, 950, 740) display:NO];
  [[NSNotificationCenter defaultCenter] postNotificationName:NSWindowDidResizeNotification object:w];
  dock = 2.0;
  mac_primary_handle_screen_parameters_changed(s0);
  CHECK_SAVED(w, @"320 160 950 740 ");
  method_setImplementation(visible, visibleWas);
  for (id obs in s0.observers) [[NSNotificationCenter defaultCenter] removeObserver:obs];
  [s0.observers removeAllObjects];

  // (e3) Minimum size clamped to target screen work area on restore.
  [ud setObject:tallSaved forKey:normalKey];
  [ud setObject:@{ @"n" : tallSaved } forKey:stateKey];
  mac_primary_reset_state(normalKey, stateKey);
  MbPlaceRect small_b[1] = {{0, 0, 640, 480}};
  MbPlaceRect small_w[1] = {{0, 0, 640, 455}};
  CHECK(mac_primary_restore_window_with_screens(s0, small_b, small_w, 1, small_b[0], small_w[0], 900, 700, normalKey,
                                                stateKey) == 3);
  CHECK(NSEqualRects(w.frame, NSMakeRect(0, 0, 640, 455)));
  w.contentMinSize = NSZeroSize;
  w.minSize = NSZeroSize;

  // (f) Corrupt / invalid / overflow frame strings and invalid double fallback safely return 0 without touching w.frame.
  NSRect keepFrame = w.frame;
  for (NSString *bad in @[ @"garbage", @"100 200 0 500", @"100 200 -50 500", @"nan 0 800 600",
                           @"inf 0 800 600", @"-inf 0 800 600", @"100 200",
                           @"1.5e308 0 1e308 100", @"1e308 0 1.7e308 1080" ]) {
    [ud setObject:bad forKey:normalKey];
    [ud removeObjectForKey:stateKey];
    mac_primary_reset_state(normalKey, stateKey);
    CHECK(mac_primary_restore_window_with_screens(s0, bounds, works, 3, bounds[0], works[0], 0, 0, normalKey,
                                                  stateKey) == 0);
    CHECK(NSEqualRects(w.frame, keepFrame));
    CHECK([[ud stringForKey:normalKey] isEqualToString:bad]);
    [ud setObject:@{ @"n" : bad } forKey:stateKey];
    mac_primary_reset_state(normalKey, stateKey);
    CHECK(mac_primary_restore_window_with_screens(s0, bounds, works, 3, bounds[0], works[0], 0, 0, normalKey,
                                                  stateKey) == 0);
    CHECK(NSEqualRects(w.frame, keepFrame));
    CHECK([test_primary_state_n(ud, stateKey) isEqualToString:bad]);
  }
  // Non-dict or typed-wrong stateKey is ignored without crashing and never mixes in legacy normalKey.
  [ud setObject:tallSaved forKey:normalKey];
  for (id badState in @[ @"garbage", @{}, @{ @"n" : @123, @"z" : @[ @1 ] } ]) {
    [ud setObject:badState forKey:stateKey];
    mac_primary_reset_state(normalKey, stateKey);
    CHECK(mac_primary_restore_window_with_screens(s0, bounds, works, 3, bounds[0], works[0], 0, 0, normalKey,
                                                  stateKey) == 0);
    CHECK(NSEqualRects(w.frame, keepFrame));
  }
  // Partial corrupt dicts: invalid "n" with valid "z" restores how == 2 without leaking bad normal;
  // valid "n" with non-string "z" restores how == 1; moving after corrupt stateKey heals defaults cleanly.
  NSString *validZOn0 = @"0 0 1920 1055 0 0 1920 1080 ";
  [ud setObject:@{ @"n" : @"garbage", @"z" : validZOn0 } forKey:stateKey];
  mac_primary_reset_state(normalKey, stateKey);
  CHECK(mac_primary_restore_window_with_screens(s0, bounds, works, 3, bounds[0], works[0], 0, 0, normalKey,
                                                stateKey) == 2);
  CHECK(s0.savedFrame == nil && primary_written_normal == nil);
  [ud setObject:@{ @"n" : tallSaved, @"z" : @123 } forKey:stateKey];
  mac_primary_reset_state(normalKey, stateKey);
  CHECK(mac_primary_restore_window_with_screens(s0, bounds, works, 3, bounds[0], works[0], 0, 0, normalKey,
                                                stateKey) == 1);
  CHECK(NSEqualRects(w.frame, NSMakeRect(-2200, -100, 800, 1500)));
  [ud setObject:@"garbage" forKey:stateKey];
  [w setFrame:keepFrame display:NO];
  mac_primary_reset_state(normalKey, stateKey);
  CHECK(mac_primary_restore_window_with_screens(s0, bounds, works, 3, bounds[0], works[0], 0, 0, normalKey,
                                                stateKey) == 0);
  [w setFrame:NSMakeRect(260, 180, 840, 620) display:NO];
  mac_primary_flush(s0);
  CHECK([test_primary_state_n(ud, stateKey) hasPrefix:@"260 180 840 620 "]);
  CHECK(test_primary_state_no_z(ud, stateKey));
  [w setFrame:keepFrame display:NO];
  [ud setObject:tallSaved forKey:normalKey];
  [ud setObject:@{ @"n" : tallSaved } forKey:stateKey];
  mac_primary_reset_state(normalKey, stateKey);
  CHECK(mac_primary_restore_window_with_screens(s0, bounds, works, 1, (MbPlaceRect){0, 0, 0, 0},
                                                (MbPlaceRect){0, 0, 0, 0}, 0, 0, normalKey, stateKey) == 0);
  CHECK(NSEqualRects(w.frame, keepFrame));
  mac_primary_flush(s0);
  CHECK([test_primary_state_n(ud, stateKey) isEqualToString:tallSaved]);

  // (g) Non-persistent runs (!in_bundle, INVAR_SCRIPT, INVAR_WINDOW, embed_mode, INVAR_FRAME=none, INVAR_WIN) never read/write.
  [ud setObject:tallSaved forKey:normalKey];
  [ud setObject:@{ @"n" : tallSaved } forKey:stateKey];
  for (int mode = 0; mode < 6; mode++) {
    fake_in_bundle = (mode != 0);
    embed_mode = (mode == 3) ? 1 : 0;
    if (mode == 1) setenv("INVAR_SCRIPT", "/tmp/none", 1);
    else unsetenv("INVAR_SCRIPT");
    if (mode == 2) setenv("INVAR_WINDOW", "1", 1);
    else unsetenv("INVAR_WINDOW");
    if (mode == 4) setenv("INVAR_FRAME", "none", 1);
    else unsetenv("INVAR_FRAME");
    if (mode == 5) setenv("INVAR_WIN", "800x600", 1);
    else unsetenv("INVAR_WIN");
    looked_at_env_ready = NO;
    mac_primary_reset_state(normalKey, stateKey);
    CHECK(!mac_primary_persistent());
    CHECK(mac_primary_restore_window_with_screens(s0, bounds, works, 3, bounds[0], works[0], 0, 0, normalKey,
                                                  stateKey) == 0);
    CHECK(NSEqualRects(w.frame, keepFrame));
    [w setFrame:NSMakeRect(50, 50, 600, 400) display:NO];
    mac_primary_schedule_save(s0);
    mac_primary_flush(s0);
    CHECK([test_primary_state_n(ud, stateKey) isEqualToString:tallSaved]);
    CHECK(test_primary_state_no_z(ud, stateKey));
    CHECK([[ud stringForKey:normalKey] isEqualToString:tallSaved]);
    [w setFrame:keepFrame display:NO];
  }
  unsetenv("INVAR_SCRIPT");
  unsetenv("INVAR_WINDOW");
  unsetenv("INVAR_FRAME");
  unsetenv("INVAR_WIN");
  fake_in_bundle = YES;
  embed_mode = 0;
  looked_at_env_ready = NO;

  // (i) R1 regression 1: Real MBWindow how==2 -> real [w zoom:nil] restores exact normal frame (same-screen & cross-screen).
  NSScreen *realScr = NSScreen.screens.firstObject ?: NSScreen.mainScreen;
  if (realScr) {
    NSRect rb = realScr.frame;
    NSRect rw = realScr.visibleFrame;
    MBWindow *realWin = [[MBWindow alloc] initWithContentRect:NSMakeRect(NSMinX(rw) + 80, NSMinY(rw) + 60, 500, 360)
                                                    styleMask:NSWindowStyleMaskTitled | NSWindowStyleMaskClosable |
                                                              NSWindowStyleMaskResizable
                                                      backing:NSBackingStoreBuffered
                                                        defer:NO];
    realWin.releasedWhenClosed = NO;
    realWin.alphaValue = 0.0;
    realWin.ignoresMouseEvents = YES;
    realWin.delegate = app_delegate;
    s0.win = realWin;
    s0.wid = 0;
    s0.savedFrame = nil;
    s0.closing = NO;
    s0.fullScreenOn = NO;
    s0.fullScreenEntering = NO;
    s0.fullScreenExiting = NO;
    s0.hideAfterFullScreenExit = NO;
    NSRect origNormal = NSMakeRect(round(NSMinX(rw) + 90), round(NSMinY(rw) + 70), 520, 380);
    NSString *rnStr = [NSString stringWithFormat:@"%.0f %.0f %.0f %.0f %.0f %.0f %.0f %.0f ",
                                                 origNormal.origin.x, origNormal.origin.y, origNormal.size.width,
                                                 origNormal.size.height, rb.origin.x, rb.origin.y, rb.size.width,
                                                 rb.size.height];
    NSString *rzStr = [NSString stringWithFormat:@"%.0f %.0f %.0f %.0f %.0f %.0f %.0f %.0f ",
                                                 rw.origin.x, rw.origin.y, rw.size.width, rw.size.height,
                                                 rb.origin.x, rb.origin.y, rb.size.width, rb.size.height];
    MbPlaceRect rbounds[2] = {mac_place_rect(rb), {-2392, -247, 1080, 1920}};
    MbPlaceRect rworks[2] = {mac_place_rect(rw), {-2392, -247, 1080, 1895}};
    // Same-screen N and Z:
    [ud setObject:rnStr forKey:normalKey];
    [ud setObject:@{ @"n" : rnStr, @"z" : rzStr } forKey:stateKey];
    mac_primary_reset_state(normalKey, stateKey);
    CHECK(mac_primary_restore_window_with_screens(s0, rbounds, rworks, 1, rbounds[0], rworks[0], 0, 0, normalKey,
                                                  stateKey) == 2);
    CHECK(NSEqualRects(realWin.frame, rw) && primary_zoom_restore_normal == YES);
    [realWin orderBack:nil];
    [realWin zoom:nil];
    pump_until(^BOOL { return !realWin.isZoomed && NSEqualRects(realWin.frame, origNormal); }, 1.5);
    CHECK(!realWin.isZoomed && NSEqualRects(realWin.frame, origNormal));
    mac_primary_flush(s0);
    NSString *wantPrefix = [NSString stringWithFormat:@"%.0f %.0f %.0f %.0f ", origNormal.origin.x, origNormal.origin.y,
                                                      origNormal.size.width, origNormal.size.height];
    CHECK([test_primary_state_n(ud, stateKey) hasPrefix:wantPrefix]);
    CHECK(test_primary_state_no_z(ud, stateKey));
    // Re-zoom round-trip works natively after primary_zoom_restore_normal cleared:
    [realWin zoom:nil];
    pump_until(^BOOL { return realWin.isZoomed; }, 1.5);
    CHECK(realWin.isZoomed);
    [realWin zoom:nil];
    pump_until(^BOOL { return !realWin.isZoomed && NSEqualRects(realWin.frame, origNormal); }, 1.5);
    CHECK(!realWin.isZoomed && NSEqualRects(realWin.frame, origNormal));
    [realWin orderOut:nil];

    // Cross-screen N (screen 1) and Z (real screen 0): real MBWindow + same-frame mb_host_window_set_frame(0, ...)
    // must keep primary_zoom_restore_normal intact so native [realWin zoom:nil] restores exact N on screen 1.
    NSRect crossTarget = (NSScreen.screens.count > 1)
                             ? NSMakeRect(round(NSMinX(NSScreen.screens[1].visibleFrame) + 60),
                                          round(NSMinY(NSScreen.screens[1].visibleFrame) + 60),
                                          fmin(640.0, NSScreen.screens[1].visibleFrame.size.width - 120.0),
                                          fmin(480.0, NSScreen.screens[1].visibleFrame.size.height - 120.0))
                             : NSMakeRect(-2200, -100, 800, 1500);
    NSRect crossBounds = (NSScreen.screens.count > 1) ? NSScreen.screens[1].frame : NSMakeRect(-2392, -247, 1080, 1920);
    NSRect crossWork = (NSScreen.screens.count > 1) ? NSScreen.screens[1].visibleFrame : NSMakeRect(-2392, -247, 1080, 1895);
    MbPlaceRect xbounds[2] = {mac_place_rect(rb), mac_place_rect(crossBounds)};
    MbPlaceRect xworks[2] = {mac_place_rect(rw), mac_place_rect(crossWork)};
    NSString *crossN = [NSString stringWithFormat:@"%.0f %.0f %.0f %.0f %.0f %.0f %.0f %.0f ",
                                                  crossTarget.origin.x, crossTarget.origin.y, crossTarget.size.width,
                                                  crossTarget.size.height, crossBounds.origin.x, crossBounds.origin.y,
                                                  crossBounds.size.width, crossBounds.size.height];
    [ud setObject:crossN forKey:normalKey];
    [ud setObject:@{ @"n" : crossN, @"z" : rzStr } forKey:stateKey];
    mac_primary_reset_state(normalKey, stateKey);
    CHECK(mac_primary_restore_window_with_screens(s0, xbounds, xworks, 2, xbounds[0], xworks[0], 0, 0, normalKey,
                                                  stateKey) == 2);
    CHECK(NSEqualRects(s0.normalFrame, crossTarget) && primary_zoom_restore_normal == YES);
    [realWin orderBack:nil];
    // Re-applying the exact same zoomed frame via mb_host_window_set_frame(0, ...) must NOT clear restore flag.
    NSRect tlZoom = cocoa_to_top_left(realWin.frame);
    mb_host_window_set_frame(0, tlZoom.origin.x, tlZoom.origin.y, tlZoom.size.width, tlZoom.size.height);
    CHECK(primary_preserve_unmoved == YES && primary_zoom_restore_normal == YES);
    if (NSScreen.screens.count > 1) {
      [realWin zoom:nil];
      pump_until(^BOOL { return !realWin.isZoomed && NSEqualRects(realWin.frame, crossTarget); }, 1.5);
      CHECK(!realWin.isZoomed && NSEqualRects(realWin.frame, crossTarget));
      mac_primary_flush(s0);
      NSString *crossPrefix = [NSString stringWithFormat:@"%.0f %.0f %.0f %.0f ", crossTarget.origin.x,
                                                         crossTarget.origin.y, crossTarget.size.width,
                                                         crossTarget.size.height];
      CHECK([test_primary_state_n(ud, stateKey) hasPrefix:crossPrefix]);
      CHECK(test_primary_state_no_z(ud, stateKey));
    } else {
      [w setFrame:rw display:NO];
      w.mockVisible = NO;
      w.mockZoomed = YES;
      s0.win = w;
      BOOL allowDefault = mac_primary_should_zoom_with_screens(s0, w, NSInsetRect(rw, 20, 20), xbounds, xworks, 2,
                                                               xbounds[0], xworks[0]);
      CHECK(allowDefault == NO && NSEqualRects(w.frame, crossTarget));
      CHECK(primary_zoom_restore_normal == NO);
      s0.win = realWin;
    }
    [realWin orderOut:nil];

    // Oversized offline N whose clamped normalFrame equals rw: single [realWin zoom:nil] must unzoom immediately.
    NSString *hugeOfflineN = @"4000 300 4000 3000 4000 0 4000 3000 ";
    [ud setObject:hugeOfflineN forKey:normalKey];
    [ud setObject:@{ @"n" : hugeOfflineN, @"z" : rzStr } forKey:stateKey];
    mac_primary_reset_state(normalKey, stateKey);
    CHECK(mac_primary_restore_window_with_screens(s0, rbounds, rworks, 1, rbounds[0], rworks[0], 0, 0, normalKey,
                                                  stateKey) == 2);
    CHECK(NSEqualRects(s0.normalFrame, rw) && NSEqualRects(realWin.frame, rw));
    [realWin orderBack:nil];
    [realWin zoom:nil];
    pump_until(^BOOL { return !realWin.isZoomed; }, 1.5);
    CHECK(!realWin.isZoomed && !NSEqualRects(realWin.frame, rw));
    mac_primary_flush(s0);
    CHECK(test_primary_state_no_z(ud, stateKey));
    [realWin orderOut:nil];
    [realWin close];
  }

  // (j) R1 regression 2: First launch (how==0) direct Zoom persists both initial normal N and zoomed Z.
  s0.win = w;
  s0.savedFrame = nil;
  w.mockVisible = YES;
  w.mockZoomed = NO;
  w.mockScreenFrame = NSMakeRect(0, 0, 1920, 1080);
  [ud removeObjectForKey:normalKey];
  [ud removeObjectForKey:stateKey];
  [w setFrame:NSMakeRect(200, 180, 900, 700) display:NO];
  mac_primary_reset_state(normalKey, stateKey);
  CHECK(mac_primary_restore_window_with_screens(s0, bounds, works, 3, bounds[0], works[0], 0, 0, normalKey,
                                                stateKey) == 0);
  mac_primary_capture_initial_normal(s0);
  CHECK([primary_initial_normal_frame hasPrefix:@"200 180 900 700 "]);
  CHECK([ud objectForKey:stateKey] == nil && [ud stringForKey:normalKey] == nil);
  w.mockZoomed = YES;
  [w setFrame:NSMakeRect(0, 0, 1920, 1055) display:NO];
  mac_primary_flush(s0);
  CHECK([test_primary_state_n(ud, stateKey) hasPrefix:@"200 180 900 700 "]);
  CHECK([test_primary_state_z(ud, stateKey) hasPrefix:@"0 0 1920 1055 "]);
  CHECK([[ud stringForKey:normalKey] hasPrefix:@"200 180 900 700 "]);

  // (k) R1 regression 3: True debounced sampling (multi-step tiling intermediate frame does not pollute N).
  w.mockZoomed = NO;
  s0.savedFrame = nil;
  [ud setObject:tallSaved forKey:normalKey];
  [ud setObject:@{ @"n" : tallSaved } forKey:stateKey];
  mac_primary_reset_state(normalKey, stateKey);
  CHECK(mac_primary_restore_window_with_screens(s0, bounds, works, 3, bounds[0], works[0], 0, 0, normalKey,
                                                stateKey) == 1);
  // Step 1: intermediate resize to full screen size (not yet zoomed).
  [w setFrame:NSMakeRect(-2200, -100, 1080, 1895) display:NO];
  mac_primary_schedule_save(s0);
  // Step 2: final move to origin with isZoomed == YES within same debounce window.
  w.mockZoomed = YES;
  [w setFrame:NSMakeRect(-2392, -247, 1080, 1895) display:NO];
  mac_primary_schedule_save(s0);
  CHECK(primary_save_ran());
  CHECK([test_primary_state_n(ud, stateKey) isEqualToString:tallSaved]);
  CHECK([test_primary_state_z(ud, stateKey) hasPrefix:@"-2392 -247 1080 1895 "]);

  // (l) R1 regression 4: Offline Z with online N (how==1) and offline Z only (how==0) preserve Z until moved.
  NSString *offlineZ = @"4000 0 2560 1415 4000 0 2560 1440 ";
  [ud setObject:tallSaved forKey:normalKey];
  [ud setObject:@{ @"n" : tallSaved, @"z" : offlineZ } forKey:stateKey];
  w.mockZoomed = NO;
  mac_primary_reset_state(normalKey, stateKey);
  CHECK(mac_primary_restore_window_with_screens(s0, bounds, works, 3, bounds[0], works[0], 0, 0, normalKey,
                                                stateKey) == 1);
  CHECK(primary_preserve_unmoved == YES);
  mac_primary_flush(s0);
  CHECK([test_primary_state_n(ud, stateKey) isEqualToString:tallSaved]);
  CHECK([test_primary_state_z(ud, stateKey) isEqualToString:offlineZ]);
  w.mockVisible = NO;
  mac_primary_flush(s0);
  CHECK([test_primary_state_z(ud, stateKey) isEqualToString:offlineZ]);
  w.mockVisible = YES;
  [w setFrame:NSMakeRect(-2100, -50, 820, 1400) display:NO];
  mac_primary_flush(s0);
  CHECK([test_primary_state_n(ud, stateKey) hasPrefix:@"-2100 -50 820 1400 "]);
  CHECK(test_primary_state_no_z(ud, stateKey));

  [ud removeObjectForKey:normalKey];
  [ud setObject:@{ @"z" : offlineZ } forKey:stateKey];
  s0.savedFrame = nil;
  mac_primary_reset_state(normalKey, stateKey);
  CHECK(mac_primary_restore_window_with_screens(s0, bounds, works, 3, bounds[0], works[0], 0, 0, normalKey,
                                                stateKey) == 0);
  CHECK(primary_preserve_unmoved == YES);
  mac_primary_flush(s0);
  CHECK([test_primary_state_z(ud, stateKey) isEqualToString:offlineZ]);
  [w setFrame:NSMakeRect(-2050, -40, 830, 1300) display:NO];
  mac_primary_flush(s0);
  CHECK([test_primary_state_n(ud, stateKey) hasPrefix:@"-2050 -40 830 1300 "]);
  CHECK(test_primary_state_no_z(ud, stateKey));

  // (m) R1 regression 5: Work-area change flips isZoomed 1->0 while frame unchanged -> preserves N and Z.
  [ud setObject:tallSaved forKey:normalKey];
  [ud setObject:@{ @"n" : tallSaved } forKey:stateKey];
  mac_primary_reset_state(normalKey, stateKey);
  CHECK(mac_primary_restore_window_with_screens(s0, bounds, works, 3, bounds[0], works[0], 0, 0, normalKey,
                                                stateKey) == 1);
  w.mockZoomed = YES;
  [w setFrame:NSMakeRect(-2392, -247, 1080, 1895) display:NO];
  mac_primary_flush(s0);
  NSString *zSavedM = test_primary_state_z(ud, stateKey);
  CHECK(zSavedM.length > 0 && [test_primary_state_n(ud, stateKey) isEqualToString:tallSaved]);
  w.mockZoomed = NO;  // frame unchanged!
  mac_primary_flush(s0);
  CHECK([test_primary_state_n(ud, stateKey) isEqualToString:tallSaved]);
  CHECK([test_primary_state_z(ud, stateKey) isEqualToString:zSavedM]);

  // (n) R1 regression 6: window_center_pending startup keeps saved normal size (never zoomed size) & protects N/Z.
  if (realScr) {
    NSRect rb = realScr.frame;
    NSRect rw = realScr.visibleFrame;
    NSString *savedSizeN = @"100 100 1100 700 0 0 1920 1080 ";
    NSString *zOnReal = [NSString stringWithFormat:@"%.0f %.0f %.0f %.0f %.0f %.0f %.0f %.0f ",
                                                   rw.origin.x, rw.origin.y, rw.size.width, rw.size.height,
                                                   rb.origin.x, rb.origin.y, rb.size.width, rb.size.height];
    [ud setObject:savedSizeN forKey:normalKey];
    [ud setObject:@{ @"n" : savedSizeN, @"z" : zOnReal } forKey:stateKey];
    [w setFrame:NSMakeRect(0, 0, 700, 500) display:NO];
    mac_primary_reset_state(normalKey, stateKey);
    window_center_pending = 1;
    CHECK(mac_primary_prepare_startup(s0, 0, 0) == 0);
    CHECK(window_center_pending == 0);
    NSScreen *fbScr = mac_place_fallback_screen() ?: realScr;
    NSRect fbW = fbScr.visibleFrame;
    CHECK(NSEqualSizes(w.frame.size, NSMakeSize(fmin(1100.0, fbW.size.width), fmin(700.0, fbW.size.height))));
    CHECK(primary_preserve_unmoved == YES);
    mac_primary_flush(s0);
    CHECK([test_primary_state_n(ud, stateKey) isEqualToString:savedSizeN]);
    CHECK([test_primary_state_z(ud, stateKey) isEqualToString:zOnReal]);
    // Manual move after window_center_pending clears preserve protection and updates prefs.
    [w setFrame:NSMakeRect(NSMinX(w.frame) + 50, NSMinY(w.frame) + 40, 720, 520) display:NO];
    mac_primary_flush(s0);
    CHECK(primary_preserve_unmoved == NO);
    CHECK(![test_primary_state_n(ud, stateKey) isEqualToString:savedSizeN]);
    CHECK(test_primary_state_no_z(ud, stateKey));
  }
  // Pending 200ms debounce timer flushes cleanly on applicationWillHide: (Cmd+H).
  [ud removeObjectForKey:normalKey];
  [ud removeObjectForKey:stateKey];
  s0.savedFrame = nil;
  w.mockVisible = YES;
  w.mockZoomed = NO;
  mac_primary_reset_state(normalKey, stateKey);
  [w setFrame:NSMakeRect(333, 244, 860, 630) display:NO];
  mac_primary_schedule_save(s0);
  CHECK([ud objectForKey:stateKey] == nil && [ud stringForKey:normalKey] == nil);
  [app_delegate applicationWillHide:[NSNotification notificationWithName:NSApplicationWillHideNotification
                                                                  object:NSApp]];
  CHECK([test_primary_state_n(ud, stateKey) hasPrefix:@"333 244 860 630 "]);
  CHECK([[ud stringForKey:normalKey] hasPrefix:@"333 244 860 630 "]);
  // Under how==3, programmatic mb_host_window_set_frame(0, ...) and mb_host_window_center() keep protection.
  [ud setObject:tallSaved forKey:normalKey];
  [ud setObject:@{ @"n" : tallSaved } forKey:stateKey];
  mac_primary_reset_state(normalKey, stateKey);
  CHECK(mac_primary_restore_window_with_screens(s0, bounds, works, 1, bounds[0], works[0], 0, 0, normalKey,
                                                stateKey) == 3);
  CHECK(primary_preserve_unmoved == YES);
  mb_host_window_set_frame(0, 120, 140, 810, 620);
  CHECK(primary_preserve_unmoved == YES);
  mac_primary_flush(s0);
  CHECK([test_primary_state_n(ud, stateKey) isEqualToString:tallSaved]);
  mb_host_window_center();
  CHECK(primary_preserve_unmoved == YES);
  mac_primary_flush(s0);
  CHECK([test_primary_state_n(ud, stateKey) isEqualToString:tallSaved]);
  // Manual move away from new fallback baseline persists.
  [w setFrame:NSMakeRect(NSMinX(w.frame) + 40, NSMinY(w.frame) + 30, 810, 620) display:NO];
  mac_primary_flush(s0);
  CHECK(![test_primary_state_n(ud, stateKey) isEqualToString:tallSaved]);

  // (o) R1 regression 7: Real mb_host_window_hide() flushes newly moved visible frame before setting window_hidden=1.
  [ud removeObjectForKey:normalKey];
  [ud removeObjectForKey:stateKey];
  s0.savedFrame = nil;
  window_hidden = 0;
  w.mockVisible = YES;
  w.mockZoomed = NO;
  mac_primary_reset_state(normalKey, stateKey);
  [w setFrame:NSMakeRect(222, 233, 840, 610) display:NO];
  mb_host_window_hide();
  CHECK(window_hidden == 1);
  CHECK([test_primary_state_n(ud, stateKey) hasPrefix:@"222 233 840 610 "]);
  CHECK([[ud stringForKey:normalKey] hasPrefix:@"222 233 840 610 "]);
  window_hidden = 0;
  w.mockVisible = YES;

  // (p) Blocking #1 regression: runtime external monitor disconnect preserves saved external frame.
  // Order 1: AppKit moves window onto screen 0 and schedules save, then DidChangeScreenParameters arrives.
  s0.win = w;
  s0.savedFrame = nil;
  w.mockVisible = YES;
  w.mockZoomed = NO;
  w.minSize = NSZeroSize;
  w.maxSize = NSMakeSize(FLT_MAX, FLT_MAX);
  w.mockScreenFrame = NSMakeRect(-2392, -247, 1080, 1920);
  [ud setObject:tallSaved forKey:normalKey];
  [ud setObject:@{ @"n" : tallSaved } forKey:stateKey];
  mac_primary_reset_state(normalKey, stateKey);
  CHECK(mac_primary_restore_window_with_screens(s0, bounds, works, 3, bounds[0], works[0], 0, 0, normalKey,
                                                stateKey) == 1);
  CHECK(primary_preserve_unmoved == NO);
  [w setFrame:NSMakeRect(560, 0, 800, 1055) display:NO];
  w.mockScreenFrame = NSMakeRect(0, 0, 1920, 1080);
  mac_primary_schedule_save(s0);
  mac_primary_handle_screen_parameters_changed_with_screens(s0, bounds, works, 1);
  CHECK(primary_save_timer == nil);
  CHECK(primary_preserve_unmoved == YES);
  [[NSRunLoop currentRunLoop] runUntilDate:[NSDate dateWithTimeIntervalSinceNow:0.28]];
  mac_primary_flush(s0);
  CHECK([test_primary_state_n(ud, stateKey) isEqualToString:tallSaved]);
  // Reconnecting screen 2 on relaunch restores the exact original external monitor frame.
  mac_primary_reset_state(normalKey, stateKey);
  CHECK(mac_primary_restore_window_with_screens(s0, bounds, works, 3, bounds[0], works[0], 0, 0, normalKey,
                                                stateKey) == 1);
  CHECK(NSEqualRects(w.frame, NSMakeRect(-2200, -100, 800, 1500)));

  // Order 2: DidChangeScreenParameters arrives while w.frame is still on offline screen 2, followed by 2-step move.
  CHECK(primary_preserve_unmoved == NO);
  mac_primary_handle_screen_parameters_changed_with_screens(s0, bounds, works, 1);
  CHECK(primary_preserve_unmoved == YES && primary_awaiting_relocation == YES);
  // Step 1: intermediate resize at offline coordinates.
  [w setFrame:NSMakeRect(-2200, -100, 800, 1055) display:NO];
  mac_primary_schedule_save(s0);
  CHECK(primary_awaiting_relocation == YES && primary_save_timer == nil);
  // Step 2: relocate onto built-in screen 0.
  [w setFrame:NSMakeRect(560, 0, 800, 1055) display:NO];
  w.mockScreenFrame = NSMakeRect(0, 0, 1920, 1080);
  mac_primary_schedule_save(s0);
  CHECK(primary_awaiting_relocation == NO && primary_preserve_unmoved == YES && primary_save_timer == nil);
  [[NSRunLoop currentRunLoop] runUntilDate:[NSDate dateWithTimeIntervalSinceNow:0.28]];
  mac_primary_flush(s0);
  CHECK([test_primary_state_n(ud, stateKey) isEqualToString:tallSaved]);
  // Explicit user drag after relocation clears protection and persists new frame.
  [w setFrame:NSMakeRect(420, 110, 820, 700) display:NO];
  mac_primary_flush(s0);
  CHECK(primary_preserve_unmoved == NO);
  CHECK([test_primary_state_n(ud, stateKey) hasPrefix:@"420 110 820 700 "]);

  // (q) Blocking #2 regression: cross-screen Zoom restore re-checks live screens before unzooming.
  // Screen B (index 0) holds Z; screen A (index 1) holds N.
  MbPlaceRect baBounds[2] = {{0, 0, 1920, 1080}, {-2392, -247, 1080, 1920}};
  MbPlaceRect baWorks[2] = {{0, 0, 1920, 1055}, {-2392, -247, 1080, 1895}};
  NSString *zOnB = @"0 0 1920 1055 0 0 1920 1080 ";
  [ud setObject:tallSaved forKey:normalKey];
  [ud setObject:@{ @"n" : tallSaved, @"z" : zOnB } forKey:stateKey];
  w.mockVisible = NO;
  w.mockZoomed = YES;
  w.mockScreenFrame = NSMakeRect(0, 0, 1920, 1080);
  mac_primary_reset_state(normalKey, stateKey);
  CHECK(mac_primary_restore_window_with_screens(s0, baBounds, baWorks, 2, baBounds[0], baWorks[0], 0, 0, normalKey,
                                                stateKey) == 2);
  CHECK(NSEqualRects(w.frame, NSMakeRect(0, 0, 1920, 1055)));
  CHECK(primary_zoom_restore_normal == YES);
  // Case 1: screen A unplugged while window stays zoomed on screen B.
  mac_primary_handle_screen_parameters_changed_with_screens(s0, baBounds, baWorks, 1);
  CHECK(primary_zoom_restore_normal == YES && primary_awaiting_relocation == YES);
  BOOL allowUnzoomOffline = mac_primary_should_zoom_with_screens(
      s0, w, NSInsetRect(NSMakeRect(0, 0, 1920, 1055), 20, 20), baBounds, baWorks, 1, baBounds[0], baWorks[0]);
  CHECK(allowUnzoomOffline == NO && primary_awaiting_relocation == NO);
  CHECK(NSEqualRects(w.frame, NSMakeRect(560, 0, 800, 1055)));
  CHECK(test_primary_state_no_z(ud, stateKey));
  CHECK([test_primary_state_n(ud, stateKey) isEqualToString:tallSaved]);
  CHECK(primary_is_zoomed == NO && primary_zoom_restore_normal == NO && primary_preserve_unmoved == YES);
  w.mockVisible = YES;
  mac_primary_flush(s0);
  CHECK([test_primary_state_n(ud, stateKey) isEqualToString:tallSaved]);
  // Explicit user drag after fallback unzoom updates stateKey.
  w.mockZoomed = NO;
  [w setFrame:NSMakeRect(300, 120, 820, 700) display:NO];
  mac_primary_flush(s0);
  CHECK(primary_preserve_unmoved == NO);
  CHECK([test_primary_state_n(ud, stateKey) hasPrefix:@"300 120 820 700 "]);
  CHECK(test_primary_state_no_z(ud, stateKey));

  // Case 2: screen A remains online, but its work area shrinks -> unzoom re-clamps inside live visibleFrame.
  MbPlaceRect shrunkBounds[2] = {{0, 0, 1920, 1080}, {-2392, -247, 1080, 1000}};
  MbPlaceRect shrunkWorks[2] = {{0, 0, 1920, 1055}, {-2392, -247, 1080, 975}};
  [ud setObject:tallSaved forKey:normalKey];
  [ud setObject:@{ @"n" : tallSaved, @"z" : zOnB } forKey:stateKey];
  w.mockVisible = NO;
  w.mockZoomed = YES;
  w.mockScreenFrame = NSMakeRect(0, 0, 1920, 1080);
  mac_primary_reset_state(normalKey, stateKey);
  CHECK(mac_primary_restore_window_with_screens(s0, baBounds, baWorks, 2, baBounds[0], baWorks[0], 0, 0, normalKey,
                                                stateKey) == 2);
  BOOL allowUnzoomShrunk = mac_primary_should_zoom_with_screens(
      s0, w, NSInsetRect(NSMakeRect(0, 0, 1920, 1055), 20, 20), shrunkBounds, shrunkWorks, 2, shrunkBounds[0],
      shrunkWorks[0]);
  CHECK(allowUnzoomShrunk == NO);
  CHECK(NSEqualRects(w.frame, NSMakeRect(-2200, -247, 800, 975)));
  CHECK(primary_zoom_restore_normal == NO);
  w.mockVisible = YES;

  // (r) Polish #1 regression: huge finite saved size (1e100) is clamped before setFrame: on window_center_pending.
  if (realScr) {
    NSString *hugeFiniteN = @"0 0 1e100 600 0 0 1920 1080 ";
    [ud setObject:hugeFiniteN forKey:normalKey];
    [ud setObject:@{ @"n" : hugeFiniteN } forKey:stateKey];
    [w setFrame:NSMakeRect(100, 100, 700, 500) display:NO];
    w.maxSetFrameWidth = 0;
    w.mockZoomed = NO;
    mac_primary_reset_state(normalKey, stateKey);
    window_center_pending = 1;
    CHECK(mac_primary_prepare_startup(s0, 0, 0) == 0);
    CHECK(window_center_pending == 0);
    NSScreen *fbScr = mac_place_fallback_screen() ?: realScr;
    NSRect fbW = fbScr.visibleFrame;
    CHECK(w.maxSetFrameWidth <= fbW.size.width + 0.5);
    CHECK(NSEqualSizes(w.frame.size, NSMakeSize(fbW.size.width, fmin(600.0, fbW.size.height))));
    CHECK(fabs(NSMidX(w.frame) - NSMidX(fbW)) <= 1.0);
    CHECK(fabs(NSMidY(w.frame) - NSMidY(fbW)) <= 1.0);
  }

  // (s) Polish #2 regression: offline zoomed key alone (no normal key) centers on fallback screen and preserves key.
  [ud removeObjectForKey:normalKey];
  [ud setObject:@{ @"z" : offlineZ } forKey:stateKey];
  s0.savedFrame = nil;
  w.mockZoomed = NO;
  [w setFrame:NSMakeRect(120, 120, 900, 720) display:NO];
  mac_primary_reset_state(normalKey, stateKey);
  CHECK(mac_primary_restore_window_with_screens(s0, bounds, works, 3, bounds[0], works[0], 0, 0, normalKey,
                                                stateKey) == 0);
  CHECK(NSEqualRects(w.frame, NSMakeRect(510, 168, 900, 720)));
  CHECK(primary_preserve_unmoved == YES);
  mac_primary_flush(s0);
  CHECK([test_primary_state_z(ud, stateKey) isEqualToString:offlineZ]);

  // (t) R1 #1: origin swap on main unplug, right/top-edge-only shrink, 2-step top overflow, and unplug/replug.
  w.mockVisible = YES;
  w.mockZoomed = NO;
  w.mockMini = NO;
  w.minSize = NSZeroSize;
  w.maxSize = NSMakeSize(FLT_MAX, FLT_MAX);
  // External main display (0,0,1920,1080) unplugged -> built-in (1920,0,1440,900) becomes origin (0,0,1440,900).
  MbPlaceRect twoMainB[2] = {{0, 0, 1920, 1080}, {1920, 0, 1440, 900}};
  MbPlaceRect twoMainW[2] = {{0, 0, 1920, 1055}, {1920, 0, 1440, 875}};
  MbPlaceRect builtInOnlyB[1] = {{0, 0, 1440, 900}};
  MbPlaceRect builtInOnlyW[1] = {{0, 0, 1440, 875}};
  NSString *onBuiltInOrig = @"2020 120 800 600 1920 0 1440 900 ";
  [ud setObject:onBuiltInOrig forKey:normalKey];
  [ud setObject:@{ @"n" : onBuiltInOrig } forKey:stateKey];
  mac_primary_reset_state(normalKey, stateKey);
  CHECK(mac_primary_restore_window_with_screens(s0, twoMainB, twoMainW, 2, twoMainB[0], twoMainW[0], 0, 0, normalKey,
                                                stateKey) == 1);
  mac_primary_handle_screen_parameters_changed_with_screens(s0, builtInOnlyB, builtInOnlyW, 1);
  CHECK(primary_preserve_unmoved == YES && primary_awaiting_relocation == YES);
  [w setFrame:NSMakeRect(100, 120, 800, 600) display:NO];
  w.mockScreenFrame = NSMakeRect(0, 0, 1440, 900);
  mac_primary_schedule_save(s0);
  CHECK(primary_awaiting_relocation == NO && primary_preserve_unmoved == YES);
  mac_primary_flush(s0);
  CHECK([test_primary_state_n(ud, stateKey) isEqualToString:onBuiltInOrig]);

  // Resolution shrink: width/height fit, ONLY right & top edges overflow -> awaiting until all 4 edges fit.
  NSString *edgeOverflowN = @"1200 400 700 600 0 0 1920 1080 ";
  MbPlaceRect orig1B[1] = {{0, 0, 1920, 1080}};
  MbPlaceRect orig1W[1] = {{0, 0, 1920, 1055}};
  MbPlaceRect shrink1B[1] = {{0, 0, 1600, 900}};
  MbPlaceRect shrink1W[1] = {{0, 0, 1600, 875}};
  [ud setObject:edgeOverflowN forKey:normalKey];
  [ud setObject:@{ @"n" : edgeOverflowN } forKey:stateKey];
  mac_primary_reset_state(normalKey, stateKey);
  CHECK(mac_primary_restore_window_with_screens(s0, orig1B, orig1W, 1, orig1B[0], orig1W[0], 0, 0, normalKey,
                                                stateKey) == 1);
  mac_primary_handle_screen_parameters_changed_with_screens(s0, shrink1B, shrink1W, 1);
  CHECK(primary_preserve_unmoved == YES && primary_awaiting_relocation == YES);
  // Step 1: center now inside shrink1W, but top edge (350+600=950 > 875) still overflows.
  [w setFrame:NSMakeRect(850, 350, 700, 600) display:NO];
  mac_primary_schedule_save(s0);
  CHECK(primary_awaiting_relocation == YES);
  // Step 2: all 4 edges fit inside shrink1W -> awaiting clears, preserve stays YES.
  [w setFrame:NSMakeRect(850, 275, 700, 600) display:NO];
  mac_primary_schedule_save(s0);
  CHECK(primary_awaiting_relocation == NO && primary_preserve_unmoved == YES);
  mac_primary_flush(s0);
  CHECK([test_primary_state_n(ud, stateKey) isEqualToString:edgeOverflowN]);

  // 2-step move where step 1 center is inside screen 0 but top overflows (100+1055=1155 > 1055).
  [ud setObject:tallSaved forKey:normalKey];
  [ud setObject:@{ @"n" : tallSaved } forKey:stateKey];
  mac_primary_reset_state(normalKey, stateKey);
  CHECK(mac_primary_restore_window_with_screens(s0, bounds, works, 3, bounds[0], works[0], 0, 0, normalKey,
                                                stateKey) == 1);
  mac_primary_handle_screen_parameters_changed_with_screens(s0, bounds, works, 1);
  [w setFrame:NSMakeRect(560, 100, 800, 1055) display:NO];
  mac_primary_schedule_save(s0);
  CHECK(primary_awaiting_relocation == YES);
  [w setFrame:NSMakeRect(560, 0, 800, 1055) display:NO];
  mac_primary_schedule_save(s0);
  CHECK(primary_awaiting_relocation == NO && primary_preserve_unmoved == YES);
  mac_primary_flush(s0);
  CHECK([test_primary_state_n(ud, stateKey) isEqualToString:tallSaved]);
  // Replug screen 2 while preserved -> still awaits and absorbs move back without clobbering tallSaved.
  mac_primary_handle_screen_parameters_changed_with_screens(s0, bounds, works, 3);
  CHECK(primary_preserve_unmoved == YES && primary_awaiting_relocation == YES);
  [w setFrame:NSMakeRect(-2200, -100, 800, 1500) display:NO];
  mac_primary_schedule_save(s0);
  CHECK(primary_awaiting_relocation == NO && primary_preserve_unmoved == YES);
  mac_primary_flush(s0);
  CHECK([test_primary_state_n(ud, stateKey) isEqualToString:tallSaved]);

  // (u) R1 #2: hidden / minimized / fullscreen during topology change + WillMove/WillStartLiveResize + deadline.
  // Hidden during screen change -> schedule_save absorbs -> mb_host_window_show syncs baseline -> first drag saves.
  [ud setObject:tallSaved forKey:normalKey];
  [ud setObject:@{ @"n" : tallSaved } forKey:stateKey];
  mac_primary_reset_state(normalKey, stateKey);
  CHECK(mac_primary_restore_window_with_screens(s0, bounds, works, 3, bounds[0], works[0], 0, 0, normalKey,
                                                stateKey) == 1);
  window_hidden = 1;
  w.mockVisible = NO;
  mac_primary_handle_screen_parameters_changed_with_screens(s0, bounds, works, 1);
  CHECK(primary_awaiting_relocation == YES);
  [w setFrame:NSMakeRect(560, 0, 800, 1055) display:NO];
  mac_primary_schedule_save(s0);
  CHECK(primary_awaiting_relocation == NO && NSEqualRects(primary_fallback_frame, NSMakeRect(560, 0, 800, 1055)));
  mb_host_window_show();
  w.mockVisible = YES;
  window_hidden = 0;
  CHECK(primary_awaiting_relocation == NO);
  [w setFrame:NSMakeRect(400, 100, 800, 700) display:NO];
  mac_primary_flush(s0);
  CHECK([test_primary_state_n(ud, stateKey) hasPrefix:@"400 100 800 700 "]);

  // Minimized during screen change -> deminiaturize baseline sync clears awaiting -> first resize saves.
  [ud setObject:tallSaved forKey:normalKey];
  [ud setObject:@{ @"n" : tallSaved } forKey:stateKey];
  mac_primary_reset_state(normalKey, stateKey);
  CHECK(mac_primary_restore_window_with_screens(s0, bounds, works, 3, bounds[0], works[0], 0, 0, normalKey,
                                                stateKey) == 1);
  w.mockMini = YES;
  mac_primary_handle_screen_parameters_changed_with_screens(s0, bounds, works, 1);
  CHECK(primary_awaiting_relocation == YES);
  [w setFrame:NSMakeRect(560, 0, 800, 1055) display:NO];
  w.mockMini = NO;
  mac_primary_sync_baseline_on_reveal(s0);
  CHECK(primary_awaiting_relocation == NO && NSEqualRects(primary_fallback_frame, NSMakeRect(560, 0, 800, 1055)));
  [w setFrame:NSMakeRect(560, 0, 840, 900) display:NO];
  mac_primary_flush(s0);
  CHECK([test_primary_state_n(ud, stateKey) hasPrefix:@"560 0 840 900 "]);

  // Native full screen on online screen during resolution change: does NOT set awaiting_relocation; exit syncs.
  [ud setObject:tallSaved forKey:normalKey];
  [ud setObject:@{ @"n" : tallSaved } forKey:stateKey];
  mac_primary_reset_state(normalKey, stateKey);
  CHECK(mac_primary_restore_window_with_screens(s0, bounds, works, 3, bounds[0], works[0], 0, 0, normalKey,
                                                stateKey) == 1);
  // Set the full-screen frame before enabling NSWindowStyleMaskFullScreen so macOS 15 does not rewrite an offscreen
  // mock window's frame to NSZeroRect when w.screen == nil.
  [w setFrame:NSMakeRect(-2392, -247, 1080, 1920) display:NO];
  CHECK(NSEqualRects(w.frame, NSMakeRect(-2392, -247, 1080, 1920)));
  s0.fullScreenOn = YES;
  w.mockFullScreen = YES;
  MbPlaceRect fsShrunkB[3] = {bounds[0], bounds[1], {-2392, -247, 1080, 1600}};
  MbPlaceRect fsShrunkW[3] = {works[0], works[1], {-2392, -247, 1080, 1575}};
  mac_primary_handle_screen_parameters_changed_with_screens(s0, fsShrunkB, fsShrunkW, 3);
  CHECK(primary_awaiting_relocation == NO && primary_preserve_unmoved == YES);
  s0.fullScreenOn = NO;
  w.mockFullScreen = NO;
  [w setFrame:NSMakeRect(-2200, -100, 800, 1200) display:NO];
  full_screen_did_exit(w);
  CHECK(primary_awaiting_relocation == NO && NSEqualRects(primary_fallback_frame, NSMakeRect(-2200, -100, 800, 1200)));
  [w setFrame:NSMakeRect(-2150, -80, 820, 1180) display:NO];
  mac_primary_flush(s0);
  CHECK([test_primary_state_n(ud, stateKey) hasPrefix:@"-2150 -80 820 1180 "]);

  // WillMove / WillStartLiveResize immediately clear awaiting_relocation; expired deadline clears without sleep.
  [ud setObject:tallSaved forKey:normalKey];
  [ud setObject:@{ @"n" : tallSaved } forKey:stateKey];
  mac_primary_reset_state(normalKey, stateKey);
  mac_primary_install_observers(s0);
  CHECK(mac_primary_restore_window_with_screens(s0, bounds, works, 3, bounds[0], works[0], 0, 0, normalKey,
                                                stateKey) == 1);
  mac_primary_handle_screen_parameters_changed_with_screens(s0, bounds, works, 1);
  CHECK(primary_awaiting_relocation == YES);
  [[NSNotificationCenter defaultCenter] postNotificationName:NSWindowWillMoveNotification object:w];
  CHECK(primary_awaiting_relocation == NO);
  mac_primary_handle_screen_parameters_changed_with_screens(s0, bounds, works, 1);
  CHECK(primary_awaiting_relocation == YES);
  [[NSNotificationCenter defaultCenter] postNotificationName:NSWindowWillStartLiveResizeNotification object:w];
  CHECK(primary_awaiting_relocation == NO);
  mac_primary_handle_screen_parameters_changed_with_screens(s0, bounds, works, 1);
  CHECK(primary_awaiting_relocation == YES);
  primary_reloc_deadline = CACurrentMediaTime() - 1.0;
  CHECK(mac_primary_absorb_pending_relocation(s0) == NO && primary_awaiting_relocation == NO);
  for (id obs in s0.observers) [[NSNotificationCenter defaultCenter] removeObserver:obs];
  [s0.observers removeAllObjects];

  // Preserve mode + visible user move (<200ms timer pending) + bring_back: flushes pre-reveal user drag.
  [ud setObject:tallSaved forKey:normalKey];
  [ud setObject:@{ @"n" : tallSaved } forKey:stateKey];
  mac_primary_reset_state(normalKey, stateKey);
  CHECK(mac_primary_restore_window_with_screens(s0, bounds, works, 3, bounds[0], works[0], 0, 0, normalKey,
                                                stateKey) == 1);
  mac_primary_handle_screen_parameters_changed_with_screens(s0, bounds, works, 1);
  [w setFrame:NSMakeRect(560, 0, 800, 1055) display:NO];
  mac_primary_schedule_save(s0);
  CHECK(primary_awaiting_relocation == NO && primary_preserve_unmoved == YES);
  [w setFrame:NSMakeRect(430, 140, 820, 700) display:NO];
  mac_primary_schedule_save(s0);
  CHECK(primary_save_timer != nil);
  bring_back();
  CHECK(primary_save_timer == nil && primary_preserve_unmoved == NO);
  CHECK([test_primary_state_n(ud, stateKey) hasPrefix:@"430 140 820 700 "]);

  // Hidden -> unplug -> >1s (awaiting deadline expired) -> reveal moves window on orderFront: preserves offline N.
  [ud setObject:tallSaved forKey:normalKey];
  [ud setObject:@{ @"n" : tallSaved } forKey:stateKey];
  mac_primary_reset_state(normalKey, stateKey);
  CHECK(mac_primary_restore_window_with_screens(s0, bounds, works, 3, bounds[0], works[0], 0, 0, normalKey,
                                                stateKey) == 1);
  window_hidden = 1;
  w.mockVisible = NO;
  mac_primary_handle_screen_parameters_changed_with_screens(s0, bounds, works, 1);
  CHECK(primary_awaiting_relocation == YES && primary_preserve_unmoved == YES);
  primary_reloc_deadline = CACurrentMediaTime() - 1.0;
  __weak MockPrimaryWindow *weakW = w;
  w.onOrderFront = ^{
    MockPrimaryWindow *sw = weakW;
    if (!sw) return;
    [sw setFrame:NSMakeRect(560, 0, 800, 900) display:NO];
    mac_primary_schedule_save(s0);
  };
  mb_host_window_show();
  w.onOrderFront = nil;
  CHECK(primary_save_timer == nil && primary_preserve_unmoved == YES && primary_awaiting_relocation == NO);
  CHECK(NSEqualRects(primary_fallback_frame, NSMakeRect(560, 0, 800, 900)));
  mac_primary_flush(s0);
  CHECK([test_primary_state_n(ud, stateKey) isEqualToString:tallSaved]);

  // Minimized -> unplug -> >1s (awaiting deadline expired) -> deminiaturize moves window: preserves offline N.
  [ud setObject:tallSaved forKey:normalKey];
  [ud setObject:@{ @"n" : tallSaved } forKey:stateKey];
  mac_primary_reset_state(normalKey, stateKey);
  CHECK(mac_primary_restore_window_with_screens(s0, bounds, works, 3, bounds[0], works[0], 0, 0, normalKey,
                                                stateKey) == 1);
  w.mockMini = YES;
  mac_primary_handle_screen_parameters_changed_with_screens(s0, bounds, works, 1);
  CHECK(primary_awaiting_relocation == YES && primary_preserve_unmoved == YES);
  primary_reloc_deadline = CACurrentMediaTime() - 1.0;
  w.mockMini = NO;
  [w setFrame:NSMakeRect(560, 0, 800, 900) display:NO];
  mac_primary_schedule_save(s0);
  CHECK(primary_save_timer != nil);
  mac_primary_sync_baseline_on_reveal(s0);
  CHECK(primary_save_timer == nil && primary_preserve_unmoved == YES && primary_awaiting_relocation == NO);
  CHECK(NSEqualRects(primary_fallback_frame, NSMakeRect(560, 0, 800, 900)));
  mac_primary_flush(s0);
  CHECK([test_primary_state_n(ud, stateKey) isEqualToString:tallSaved]);

  // (v) R1 #3: unrelated monitor plug/unplug preserves pending 200ms timer and does not swallow subsequent drag.
  [ud setObject:tallSaved forKey:normalKey];
  [ud setObject:@{ @"n" : tallSaved } forKey:stateKey];
  mac_primary_reset_state(normalKey, stateKey);
  CHECK(mac_primary_restore_window_with_screens(s0, bounds, works, 3, bounds[0], works[0], 0, 0, normalKey,
                                                stateKey) == 1);
  [w setFrame:NSMakeRect(-2180, -90, 810, 1480) display:NO];
  mac_primary_schedule_save(s0);
  CHECK(primary_save_timer != nil);
  MbPlaceRect withExtraB[4] = {bounds[0], bounds[1], bounds[2], {1920, 0, 1440, 900}};
  MbPlaceRect withExtraW[4] = {works[0], works[1], works[2], {1920, 0, 1440, 875}};
  mac_primary_handle_screen_parameters_changed_with_screens(s0, withExtraB, withExtraW, 4);
  CHECK(primary_save_timer != nil && primary_preserve_unmoved == NO && primary_awaiting_relocation == NO);
  CHECK_SAVED(w, @"-2180 -90 810 1480 ");

  // (v2) The work area alone shrinks over the saved frame: AppKit moves the window up before it says so, and where it
  // put it is not saved for the person's.
  [ud setObject:tallSaved forKey:normalKey];
  [ud setObject:@{ @"n" : tallSaved } forKey:stateKey];
  mac_primary_reset_state(normalKey, stateKey);
  CHECK(mac_primary_restore_window_with_screens(s0, bounds, works, 3, bounds[0], works[0], 0, 0, normalKey,
                                                stateKey) == 1);
  MbPlaceRect dockW[3] = {works[0], works[1], {-2392, -50, 1080, 1698}};
  [w setFrame:NSMakeRect(-2200, -50, 800, 1500) display:NO];
  mac_primary_schedule_save(s0);
  mac_primary_handle_screen_parameters_changed_with_screens(s0, bounds, dockW, 3);
  CHECK(primary_save_timer == nil && primary_preserve_unmoved == YES);
  mac_primary_flush(s0);
  CHECK([test_primary_state_n(ud, stateKey) isEqualToString:tallSaved]);

  // (w) R1 #4: cross-screen Zoom when main screen A disconnects causing screen B origin shift (both orders).
  // Place N on the right half of A (1360..1860) so shifted B (0..1440) has center outside and overlap 80 < 120.
  NSString *nOnA = @"1360 200 500 600 0 0 1920 1080 ";
  NSString *zOnShiftB = @"1920 0 1440 875 1920 0 1440 900 ";
  for (int order = 0; order < 2; order++) {
    [ud setObject:nOnA forKey:normalKey];
    [ud setObject:@{ @"n" : nOnA, @"z" : zOnShiftB } forKey:stateKey];
    w.mockVisible = NO;
    w.mockZoomed = YES;
    w.mockScreenFrame = NSMakeRect(1920, 0, 1440, 900);
    mac_primary_reset_state(normalKey, stateKey);
    CHECK(mac_primary_restore_window_with_screens(s0, twoMainB, twoMainW, 2, twoMainB[0], twoMainW[0], 0, 0,
                                                  normalKey, stateKey) == 2);
    CHECK(NSEqualRects(w.frame, NSMakeRect(1920, 0, 1440, 875)) && primary_zoom_restore_normal == YES);
    if (order == 0) {
      // Order 0: AppKit shifts zoomed window to new origin BEFORE DidChangeScreenParameters arrives.
      [w setFrame:NSMakeRect(0, 0, 1440, 875) display:NO];
      w.mockScreenFrame = NSMakeRect(0, 0, 1440, 900);
      mac_primary_handle_screen_parameters_changed_with_screens(s0, builtInOnlyB, builtInOnlyW, 1);
    } else {
      // Order 1: DidChangeScreenParameters arrives FIRST, then AppKit shifts zoomed window to new origin.
      mac_primary_handle_screen_parameters_changed_with_screens(s0, builtInOnlyB, builtInOnlyW, 1);
      [w setFrame:NSMakeRect(0, 0, 1440, 875) display:NO];
      w.mockScreenFrame = NSMakeRect(0, 0, 1440, 900);
      mac_primary_schedule_save(s0);
    }
    CHECK(primary_zoom_restore_normal == YES && NSEqualRects(primary_zoomed_rect, NSMakeRect(0, 0, 1440, 875)));
    BOOL allowShiftUnzoom = mac_primary_should_zoom_with_screens(
        s0, w, NSMakeRect(100, 100, 900, 600), builtInOnlyB, builtInOnlyW, 1, builtInOnlyB[0], builtInOnlyW[0]);
    CHECK(allowShiftUnzoom == NO && primary_awaiting_relocation == NO);
    CHECK(NSEqualRects(w.frame, NSMakeRect(470, 138, 500, 600)));
    CHECK(test_primary_state_no_z(ud, stateKey) && primary_preserve_unmoved == YES);
    w.mockVisible = YES;
    mac_primary_flush(s0);
    CHECK([test_primary_state_n(ud, stateKey) isEqualToString:nOnA]);
  }

  // (w2) R2 P1-3a: primary A (display ID 101) holds N in the middle of A whose coordinates overlap shifted B
  // (display ID 202) after A disconnects. Display ID tracking must keep A classified as offline and preserve N.
  MbPlaceRect abDispB[2] = {{0, 0, 1920, 1080}, {1920, 0, 1512, 982}};
  MbPlaceRect abDispW[2] = {{0, 0, 1920, 1055}, {1920, 0, 1512, 944}};
  uint32_t abIds[2] = {101, 202};
  MbPlaceRect bOnlyDispB[1] = {{0, 0, 1512, 982}};
  MbPlaceRect bOnlyDispW[1] = {{0, 0, 1512, 944}};
  uint32_t bOnlyIds[1] = {202};
  NSString *nMidA = @"900 300 900 700 0 0 1920 1080 ";
  NSString *zOnB2 = @"1920 0 1512 944 1920 0 1512 982 ";
  for (int order = 0; order < 2; order++) {
    [ud setObject:nMidA forKey:normalKey];
    [ud setObject:@{ @"n" : nMidA, @"z" : zOnB2 } forKey:stateKey];
    w.mockVisible = NO;
    w.mockZoomed = YES;
    w.mockScreenFrame = NSMakeRect(1920, 0, 1512, 982);
    mac_primary_reset_state(normalKey, stateKey);
    CHECK(mac_primary_restore_window_with_screens_ids(s0, abDispB, abDispW, abIds, 2, abDispB[0], abDispW[0], 0, 0,
                                                      normalKey, stateKey) == 2);
    CHECK(primary_normal_display_id == 101 && primary_zoom_restore_normal == YES);
    if (order == 0) {
      [w setFrame:NSMakeRect(0, 0, 1512, 944) display:NO];
      w.mockScreenFrame = NSMakeRect(0, 0, 1512, 982);
      mac_primary_handle_screen_parameters_changed_with_screens_ids(s0, bOnlyDispB, bOnlyDispW, bOnlyIds, 1);
    } else {
      mac_primary_handle_screen_parameters_changed_with_screens_ids(s0, bOnlyDispB, bOnlyDispW, bOnlyIds, 1);
      [w setFrame:NSMakeRect(0, 0, 1512, 944) display:NO];
      w.mockScreenFrame = NSMakeRect(0, 0, 1512, 982);
      mac_primary_schedule_save(s0);
    }
    BOOL allowMidOff = mac_primary_should_zoom_with_screens_ids(
        s0, w, NSMakeRect(100, 100, 900, 700), bOnlyDispB, bOnlyDispW, bOnlyIds, 1, bOnlyDispB[0], bOnlyDispW[0]);
    CHECK(allowMidOff == NO && primary_awaiting_relocation == NO);
    CHECK(NSEqualRects(w.frame, NSMakeRect(306, 122, 900, 700)));
    CHECK(test_primary_state_no_z(ud, stateKey) && primary_preserve_unmoved == YES);
    w.mockVisible = YES;
    mac_primary_flush(s0);
    CHECK([test_primary_state_n(ud, stateKey) isEqualToString:nMidA]);
  }
  // Contrast: A (display ID 101) stays online and shrinks -> display ID matches A and clamps N inside A.
  MbPlaceRect abShrunkB[2] = {{0, 0, 1440, 900}, {1440, 0, 1512, 982}};
  MbPlaceRect abShrunkW[2] = {{0, 0, 1440, 875}, {1440, 0, 1512, 944}};
  [ud setObject:nMidA forKey:normalKey];
  [ud setObject:@{ @"n" : nMidA, @"z" : zOnB2 } forKey:stateKey];
  w.mockVisible = NO;
  w.mockZoomed = YES;
  w.mockScreenFrame = NSMakeRect(1920, 0, 1512, 982);
  mac_primary_reset_state(normalKey, stateKey);
  CHECK(mac_primary_restore_window_with_screens_ids(s0, abDispB, abDispW, abIds, 2, abDispB[0], abDispW[0], 0, 0,
                                                    normalKey, stateKey) == 2);
  mac_primary_handle_screen_parameters_changed_with_screens_ids(s0, abShrunkB, abShrunkW, abIds, 2);
  [w setFrame:NSMakeRect(1440, 0, 1512, 944) display:NO];
  w.mockScreenFrame = NSMakeRect(1440, 0, 1512, 982);
  mac_primary_schedule_save(s0);
  BOOL allowOnlineShrink = mac_primary_should_zoom_with_screens_ids(
      s0, w, NSMakeRect(1500, 100, 900, 700), abShrunkB, abShrunkW, abIds, 2, abShrunkB[1], abShrunkW[1]);
  CHECK(allowOnlineShrink == NO);
  CHECK(NSEqualRects(w.frame, NSMakeRect(540, 175, 900, 700)));

  // (w3) R2 P1-3b: 2-step zoomed relocation when A disconnects and Dock moves to B (shrinking B's work area).
  // Step 1 translates to (0,0,1512,944) with isZoomed == NO; Step 2 shrinks to (0,70,1512,874) with isZoomed == YES.
  MbPlaceRect bDockW[1] = {{0, 70, 1512, 874}};
  for (int order = 0; order < 2; order++) {
    [ud setObject:nMidA forKey:normalKey];
    [ud setObject:@{ @"n" : nMidA, @"z" : zOnB2 } forKey:stateKey];
    w.mockVisible = NO;
    w.mockZoomed = YES;
    w.mockScreenFrame = NSMakeRect(1920, 0, 1512, 982);
    mac_primary_reset_state(normalKey, stateKey);
    CHECK(mac_primary_restore_window_with_screens_ids(s0, abDispB, abDispW, abIds, 2, abDispB[0], abDispW[0], 0, 0,
                                                      normalKey, stateKey) == 2);
    if (order == 0) {
      // Order 0: Step 1 fires before DidChangeScreenParameters, then notification, then Step 2.
      w.mockZoomed = NO;
      [w setFrame:NSMakeRect(0, 0, 1512, 944) display:NO];
      w.mockScreenFrame = NSMakeRect(0, 0, 1512, 982);
      mac_primary_handle_screen_parameters_changed_with_screens_ids(s0, bOnlyDispB, bDockW, bOnlyIds, 1);
      CHECK(primary_awaiting_relocation == YES && primary_zoom_restore_normal == YES);
      w.mockZoomed = YES;
      [w setFrame:NSMakeRect(0, 70, 1512, 874) display:NO];
      mac_primary_schedule_save(s0);
    } else {
      // Order 1: DidChangeScreenParameters arrives first, then Step 1 (isZoomed == NO), then Step 2 (isZoomed == YES).
      mac_primary_handle_screen_parameters_changed_with_screens_ids(s0, bOnlyDispB, bDockW, bOnlyIds, 1);
      CHECK(primary_awaiting_relocation == YES && primary_zoom_restore_normal == YES);
      w.mockZoomed = NO;
      [w setFrame:NSMakeRect(0, 0, 1512, 944) display:NO];
      w.mockScreenFrame = NSMakeRect(0, 0, 1512, 982);
      mac_primary_schedule_save(s0);
      CHECK(primary_awaiting_relocation == YES && primary_zoom_restore_normal == YES);
      w.mockZoomed = YES;
      [w setFrame:NSMakeRect(0, 70, 1512, 874) display:NO];
      mac_primary_schedule_save(s0);
    }
    CHECK(primary_awaiting_relocation == NO && primary_zoom_restore_normal == YES);
    CHECK(NSEqualRects(primary_zoomed_rect, NSMakeRect(0, 70, 1512, 874)));
    BOOL allowTwoStep = mac_primary_should_zoom_with_screens_ids(
        s0, w, NSMakeRect(100, 100, 900, 700), bOnlyDispB, bDockW, bOnlyIds, 1, bOnlyDispB[0], bDockW[0]);
    CHECK(allowTwoStep == NO && primary_awaiting_relocation == NO);
    CHECK(NSEqualRects(w.frame, NSMakeRect(306, 157, 900, 700)));
    CHECK(test_primary_state_no_z(ud, stateKey) && primary_preserve_unmoved == YES);
    w.mockVisible = YES;
    mac_primary_flush(s0);
    CHECK([test_primary_state_n(ud, stateKey) isEqualToString:nMidA]);
  }

  // (x) R1 #5: offline large N clamping exactly to B's Zoom frame must clear "z" & preserve offline N.
  NSString *hugeOffA = @"-2200 -100 2000 1200 -2392 -247 2400 1400 ";
  [ud setObject:hugeOffA forKey:normalKey];
  [ud setObject:@{ @"n" : hugeOffA, @"z" : zOnB } forKey:stateKey];
  w.mockVisible = NO;
  w.mockZoomed = YES;
  w.mockScreenFrame = NSMakeRect(0, 0, 1920, 1080);
  mac_primary_reset_state(normalKey, stateKey);
  CHECK(mac_primary_restore_window_with_screens(s0, baBounds, baWorks, 2, baBounds[0], baWorks[0], 0, 0, normalKey,
                                                stateKey) == 2);
  NSRect fallbackUnzoom = NSMakeRect(200, 100, 1200, 800);
  BOOL allowHugeOff = mac_primary_should_zoom_with_screens(
      s0, w, fallbackUnzoom, baBounds, baWorks, 1, baBounds[0], baWorks[0]);
  CHECK(allowHugeOff == NO);
  CHECK(NSEqualRects(w.frame, fallbackUnzoom));
  CHECK(test_primary_state_no_z(ud, stateKey) && primary_preserve_unmoved == YES);
  w.mockVisible = YES;
  mac_primary_flush(s0);
  CHECK([test_primary_state_n(ud, stateKey) isEqualToString:hugeOffA]);

  // (y) R1 #6: how==2 on online Z screen whose work area shrinks -> unzoom clears awaiting_relocation & "z".
  NSString *nOnB = @"200 120 900 620 0 0 1920 1080 ";
  [ud setObject:nOnB forKey:normalKey];
  [ud setObject:@{ @"n" : nOnB, @"z" : zOnB } forKey:stateKey];
  w.mockVisible = NO;
  w.mockZoomed = YES;
  w.mockScreenFrame = NSMakeRect(0, 0, 1920, 1080);
  mac_primary_reset_state(normalKey, stateKey);
  CHECK(mac_primary_restore_window_with_screens(s0, orig1B, orig1W, 1, orig1B[0], orig1W[0], 0, 0, normalKey,
                                                stateKey) == 2);
  MbPlaceRect shorterB[1] = {{0, 0, 1920, 925}};
  MbPlaceRect shorterW[1] = {{0, 0, 1920, 900}};
  mac_primary_handle_screen_parameters_changed_with_screens(s0, shorterB, shorterW, 1);
  CHECK(primary_awaiting_relocation == YES);
  BOOL allowOnlineUnzoom = mac_primary_should_zoom_with_screens(
      s0, w, NSMakeRect(200, 120, 900, 620), shorterB, shorterW, 1, shorterB[0], shorterW[0]);
  CHECK(allowOnlineUnzoom == YES && primary_awaiting_relocation == NO);
  w.mockZoomed = NO;
  [w setFrame:NSMakeRect(200, 120, 900, 620) display:NO];
  w.mockVisible = YES;
  mac_primary_flush(s0);
  CHECK(test_primary_state_no_z(ud, stateKey));
  CHECK([test_primary_state_n(ud, stateKey) hasPrefix:@"200 120 900 620 "]);

  // (z1) R2 P1 #1: dragging to screen B and clicking Zoom within 200ms flushes B's normal frame before zoom.
  [ud setObject:tallSaved forKey:normalKey];
  [ud setObject:@{ @"n" : tallSaved } forKey:stateKey];
  w.mockVisible = YES;
  w.mockZoomed = NO;
  w.mockScreenFrame = NSMakeRect(-2392, -247, 1080, 1920);
  mac_primary_reset_state(normalKey, stateKey);
  CHECK(mac_primary_restore_window_with_screens(s0, bounds, works, 3, bounds[0], works[0], 0, 0, normalKey,
                                                stateKey) == 1);
  // Drag to screen 0 within debounce window (<200ms), then immediately invoke windowShouldZoom: before timer fires.
  [w setFrame:NSMakeRect(240, 180, 900, 680) display:NO];
  w.mockScreenFrame = NSMakeRect(0, 0, 1920, 1080);
  mac_primary_schedule_save(s0);
  CHECK(primary_save_timer != nil);
  CHECK([test_primary_state_n(ud, stateKey) isEqualToString:tallSaved]);
  CHECK([app_delegate windowShouldZoom:w toFrame:NSMakeRect(0, 0, 1920, 1055)] == YES);
  CHECK(primary_save_timer == nil);
  CHECK([test_primary_state_n(ud, stateKey) hasPrefix:@"240 180 900 680 "]);
  // AppKit now zooms on screen 0: stateKey pairs screen 0's zoomed frame with screen 0's normal frame.
  w.mockZoomed = YES;
  [w setFrame:NSMakeRect(0, 0, 1920, 1055) display:NO];
  mac_primary_flush(s0);
  CHECK([test_primary_state_n(ud, stateKey) hasPrefix:@"240 180 900 680 "]);
  CHECK([test_primary_state_z(ud, stateKey) hasPrefix:@"0 0 1920 1055 "]);
  // Relaunch + unzoom lands on screen 0 (240, 180), never jumping back to old screen 2.
  w.mockVisible = NO;
  w.mockZoomed = YES;
  mac_primary_reset_state(normalKey, stateKey);
  CHECK(mac_primary_restore_window_with_screens(s0, bounds, works, 3, bounds[0], works[0], 0, 0, normalKey,
                                                stateKey) == 2);
  CHECK(NSEqualRects(s0.normalFrame, NSMakeRect(240, 180, 900, 680)));
  CHECK(mac_primary_should_zoom_with_screens(s0, w, NSMakeRect(100, 100, 900, 680), bounds, works, 3, bounds[0],
                                             works[0]) == NO);
  CHECK(NSEqualRects(w.frame, NSMakeRect(240, 180, 900, 680)));
  w.mockVisible = YES;
  w.mockZoomed = NO;

  // (z2) R2/R3 P1: two overlapping live instances sharing defaults stay coherent via atomic single-key state.
  // Case A: Both A and B start without "z"; A zooms -> unmoved B preserves A; moved B atomically clears A's "z".
  NSString *sharedBaseN = @"200 120 900 620 0 0 1920 1080 ";
  [ud setObject:sharedBaseN forKey:normalKey];
  [ud setObject:@{ @"n" : sharedBaseN } forKey:stateKey];
  w.mockVisible = YES;
  w.mockZoomed = NO;
  w.mockScreenFrame = NSMakeRect(0, 0, 1920, 1080);
  mac_primary_reset_state(normalKey, stateKey);
  CHECK(mac_primary_restore_window_with_screens(s0, bounds, works, 3, bounds[0], works[0], 0, 0, normalKey,
                                                stateKey) == 1);
  // Simulate live Instance A zooming while Instance B (this state) still caches unzoomed state.
  NSString *instANormal = @"-2200 -100 800 1500 -2392 -247 1080 1920 ";
  NSString *instAZoomed = @"-2392 -247 1080 1895 -2392 -247 1080 1920 ";
  NSDictionary *instAState = @{ @"n" : instANormal, @"z" : instAZoomed };
  [ud setObject:instANormal forKey:normalKey];
  [ud setObject:instAState forKey:stateKey];
  // If Instance B quits WITHOUT moving, B's unchanged flush must leave Instance A's coherent {N_A, Z_A} intact.
  mac_primary_flush(s0);
  CHECK([[ud dictionaryForKey:stateKey] isEqualToDictionary:instAState]);
  // If Instance B DOES move its normal window and flushes, B atomically writes {n: N_B} without "z".
  [w setFrame:NSMakeRect(320, 160, 880, 640) display:NO];
  mac_primary_flush(s0);
  CHECK([test_primary_state_n(ud, stateKey) hasPrefix:@"320 160 880 640 "]);
  CHECK(test_primary_state_no_z(ud, stateKey));
  // Previously moved but now idle Instance B must NOT overwrite Instance A's newer {N_A, Z_A} on visible flush,
  // Cmd+W hide, or hidden quit.
  [ud setObject:instANormal forKey:normalKey];
  [ud setObject:instAState forKey:stateKey];
  mac_primary_flush(s0);
  CHECK([[ud dictionaryForKey:stateKey] isEqualToDictionary:instAState]);
  CHECK([[ud stringForKey:normalKey] isEqualToString:instANormal]);
  hide_window_safely(w, s0, YES);
  [app_delegate applicationWillTerminate:[NSNotification notificationWithName:NSApplicationWillTerminateNotification
                                                                       object:NSApp]];
  CHECK([[ud dictionaryForKey:stateKey] isEqualToDictionary:instAState]);
  CHECK([[ud stringForKey:normalKey] isEqualToString:instANormal]);
  mac_quitting = NO;
  w.mockVisible = YES;
  first_put_away = 0;
  window_hidden = 0;
  // Reverse: previously zoomed but now idle Instance B must NOT overwrite Instance A's newer unzoomed {N_A}.
  w.mockZoomed = YES;
  [w setFrame:NSMakeRect(0, 0, 1920, 1055) display:NO];
  mac_primary_flush(s0);
  CHECK([test_primary_state_z(ud, stateKey) hasPrefix:@"0 0 1920 1055 "]);
  NSDictionary *instAUnzoomed = @{ @"n" : instANormal };
  [ud setObject:instANormal forKey:normalKey];
  [ud setObject:instAUnzoomed forKey:stateKey];
  mac_primary_flush(s0);
  CHECK([[ud dictionaryForKey:stateKey] isEqualToDictionary:instAUnzoomed]);
  CHECK([[ud stringForKey:normalKey] isEqualToString:instANormal]);
  w.mockZoomed = NO;

  // Case A2: Unmoved B started with empty defaults, clamped N, 4-field N, trailing-screen-rect mismatch, or N
  // clamped to fill the whole work area (where AppKit already reports isZoomed == YES at launch) must still leave
  // Instance A's {N_A, Z_A} completely intact when B quits without moving.
  NSString *unmovedCases[5] = {
      nil,                                      // empty defaults (how == 0)
      @"1500 200 900 620 0 0 1920 1080 ",       // clamped from x=1500 to x=1020 on restore (how == 1)
      @"200 120 900 620",                       // legacy 4-field string re-encoded to 8 fields (how == 1)
      @"200 120 900 620 0 0 1920 1050 ",        // trailing screen rect changed 1050 -> 1080 (how == 1)
      @"-50 -20 2020 1120 0 0 1920 1080 ",      // clamped to full work area (0,0,1920,1055) with isZoomed == YES
  };
  for (int ci = 0; ci < 5; ci++) {
    if (unmovedCases[ci]) [ud setObject:unmovedCases[ci] forKey:normalKey];
    else [ud removeObjectForKey:normalKey];
    [ud removeObjectForKey:stateKey];
    w.mockVisible = YES;
    w.mockZoomed = (ci == 4);
    w.mockScreenFrame = NSMakeRect(0, 0, 1920, 1080);
    [w setFrame:NSMakeRect(160, 140, 880, 640) display:NO];
    mac_primary_reset_state(normalKey, stateKey);
    int h = mac_primary_restore_window_with_screens(s0, bounds, works, 3, bounds[0], works[0], 0, 0, normalKey,
                                                    stateKey);
    CHECK(h == (ci == 0 ? 0 : 1));
    if (h == 0) mac_primary_capture_initial_normal(s0);
    // Instance A writes a coherent {N_A, Z_A} while B stays untouched, then B quits (flush).
    [ud setObject:instANormal forKey:normalKey];
    [ud setObject:instAState forKey:stateKey];
    mac_primary_flush(s0);
    CHECK([[ud dictionaryForKey:stateKey] isEqualToDictionary:instAState]);
    CHECK([[ud stringForKey:normalKey] isEqualToString:instANormal]);
  }
  w.mockZoomed = NO;

  // Production write-order and single-write atomicity check via scoped NSUserDefaults spy:
  // normalKey mirror must be written before stateKey, and stateKey must receive exactly one complete dict per flush.
  {
    Method origSetObj = class_getInstanceMethod([NSUserDefaults class], @selector(setObject:forKey:));
    Method spySetObj = class_getInstanceMethod([NSUserDefaults class], @selector(mb_test_spy_setObject:forKey:));
    [ud removeObjectForKey:normalKey];
    [ud removeObjectForKey:stateKey];
    s0.savedFrame = nil;
    w.mockVisible = YES;
    w.mockZoomed = NO;
    w.mockScreenFrame = NSMakeRect(0, 0, 1920, 1080);
    [w setFrame:NSMakeRect(200, 180, 900, 700) display:NO];
    mac_primary_reset_state(normalKey, stateKey);
    CHECK(mac_primary_restore_window_with_screens(s0, bounds, works, 3, bounds[0], works[0], 0, 0, normalKey,
                                                  stateKey) == 0);
    mac_primary_capture_initial_normal(s0);
    @synchronized([NSUserDefaults class]) {
      g_primary_spy_keys = [NSSet setWithObjects:normalKey, stateKey, nil];
      g_primary_spy_writes = [NSMutableArray new];
    }
    method_exchangeImplementations(origSetObj, spySetObj);
    // 1. Direct zoom writes normalKey mirror first, then one complete {n, z} dictionary to stateKey.
    w.mockZoomed = YES;
    [w setFrame:NSMakeRect(0, 0, 1920, 1055) display:NO];
    mac_primary_flush(s0);
    NSArray<NSDictionary *> *zoomWrites = nil;
    @synchronized([NSUserDefaults class]) {
      zoomWrites = [g_primary_spy_writes copy];
      [g_primary_spy_writes removeAllObjects];
    }
    // 2. Unzoom to new normal writes normalKey mirror first, then one complete {n} dictionary (no "z") to stateKey.
    w.mockZoomed = NO;
    [w setFrame:NSMakeRect(340, 170, 860, 620) display:NO];
    mac_primary_flush(s0);
    NSArray<NSDictionary *> *unzoomWrites = nil;
    @synchronized([NSUserDefaults class]) {
      unzoomWrites = [g_primary_spy_writes copy];
      g_primary_spy_keys = nil;
      g_primary_spy_writes = nil;
    }
    method_exchangeImplementations(origSetObj, spySetObj);
    CHECK(zoomWrites.count == 2);
    if (zoomWrites.count == 2) {
      CHECK([zoomWrites[0][@"key"] isEqualToString:normalKey]);
      CHECK([zoomWrites[1][@"key"] isEqualToString:stateKey]);
      NSDictionary *zv = [zoomWrites[1][@"value"] isKindOfClass:NSDictionary.class] ? zoomWrites[1][@"value"] : nil;
      CHECK(zv != nil && zv.count == 2 && [zv[@"n"] hasPrefix:@"200 180 900 700 "] &&
            [zv[@"z"] hasPrefix:@"0 0 1920 1055 "]);
    }
    CHECK(unzoomWrites.count == 2);
    if (unzoomWrites.count == 2) {
      CHECK([unzoomWrites[0][@"key"] isEqualToString:normalKey]);
      CHECK([unzoomWrites[1][@"key"] isEqualToString:stateKey]);
      NSDictionary *uv = [unzoomWrites[1][@"value"] isKindOfClass:NSDictionary.class] ? unzoomWrites[1][@"value"] : nil;
      CHECK(uv != nil && uv.count == 1 && [uv[@"n"] hasPrefix:@"340 170 860 620 "] && uv[@"z"] == nil);
    }
  }

  // Case B: Two live maximized instances A and B interleave mirror + authoritative writes in worst-case order:
  // (1) A mirrors N_A to normalKey, (2) B mirrors N_B to normalKey, (3) B writes {N_B, Z_B} to stateKey,
  // (4) A writes {N_A, Z_A} to stateKey. Relaunch must restore complete maximized A (never dropping zoom to N_B).
  NSString *instBNormal = @"250 140 900 650 0 0 1920 1080 ";
  NSString *instBZoomed = @"-1312 232 1312 823 -1312 232 1312 848 ";
  NSDictionary *instBState = @{ @"n" : instBNormal, @"z" : instBZoomed };
  [ud setObject:instANormal forKey:normalKey];  // (1) A mirrors N_A
  [ud setObject:instBNormal forKey:normalKey];  // (2) B mirrors N_B
  [ud setObject:instBState forKey:stateKey];    // (3) B commits {N_B, Z_B}
  [ud setObject:instAState forKey:stateKey];    // (4) A commits {N_A, Z_A}
  w.mockVisible = NO;
  w.mockZoomed = YES;
  mac_primary_reset_state(normalKey, stateKey);
  CHECK(mac_primary_restore_window_with_screens(s0, bounds, works, 3, bounds[0], works[0], 0, 0, normalKey,
                                                stateKey) == 2);
  CHECK(NSEqualRects(w.frame, NSMakeRect(-2392, -247, 1080, 1895)));
  CHECK([s0.savedFrame isEqualToString:instANormal]);
  CHECK(NSEqualRects(s0.normalFrame, NSMakeRect(-2200, -100, 800, 1500)));
  CHECK(mac_primary_should_zoom_with_screens(s0, w, NSMakeRect(100, 100, 800, 600), bounds, works, 3, bounds[0],
                                             works[0]) == NO);
  CHECK(NSEqualRects(w.frame, NSMakeRect(-2200, -100, 800, 1500)));
  // Reverse final stateKey commit (B wins stateKey while normalKey holds A): relaunch restores complete maximized B.
  [ud setObject:instANormal forKey:normalKey];
  [ud setObject:instBState forKey:stateKey];
  w.mockZoomed = YES;
  mac_primary_reset_state(normalKey, stateKey);
  CHECK(mac_primary_restore_window_with_screens(s0, bounds, works, 3, bounds[0], works[0], 0, 0, normalKey,
                                                stateKey) == 2);
  CHECK(NSEqualRects(w.frame, NSMakeRect(-1312, 232, 1312, 823)));
  CHECK([s0.savedFrame isEqualToString:instBNormal]);
  CHECK(mac_primary_should_zoom_with_screens(s0, w, NSMakeRect(100, 100, 800, 600), bounds, works, 3, bounds[0],
                                             works[0]) == NO);
  CHECK(NSEqualRects(w.frame, NSMakeRect(250, 140, 900, 650)));

  // Case C: Instance A performs offline unzoom after live Instance B already wrote a newer {N_B, Z_B} state.
  // Instance A must NOT overwrite Instance B's freshly written stateKey.
  NSDictionary *instAOldState = @{ @"n" : tallSaved, @"z" : zOnB };
  [ud setObject:tallSaved forKey:normalKey];
  [ud setObject:instAOldState forKey:stateKey];
  w.mockVisible = NO;
  w.mockZoomed = YES;
  w.mockScreenFrame = NSMakeRect(0, 0, 1920, 1080);
  mac_primary_reset_state(normalKey, stateKey);
  CHECK(mac_primary_restore_window_with_screens(s0, baBounds, baWorks, 2, baBounds[0], baWorks[0], 0, 0, normalKey,
                                                stateKey) == 2);
  // Instance B writes a newer coherent {N_B, Z_B} state before Instance A unzooms offline.
  [ud setObject:instBNormal forKey:normalKey];
  [ud setObject:instBState forKey:stateKey];
  BOOL allowOffOther = mac_primary_should_zoom_with_screens(
      s0, w, NSMakeRect(100, 100, 900, 600), baBounds, baWorks, 1, baBounds[0], baWorks[0]);
  CHECK(allowOffOther == NO);
  CHECK([[ud dictionaryForKey:stateKey] isEqualToDictionary:instBState]);

  // Case D: how == 3 (offline N_off) direct Zoom preserves N_off in single-instance mode (both migrated legacy and
  // stateKey) and skips clobbering B's newer {N_B, Z_B} in two-instance mode; zoomed-only state ignores legacy normal.
  for (int fromLegacy = 0; fromLegacy < 2; fromLegacy++) {
    [ud setObject:tallSaved forKey:normalKey];
    if (fromLegacy) [ud removeObjectForKey:stateKey];
    else [ud setObject:@{ @"n" : tallSaved } forKey:stateKey];
    w.mockVisible = YES;
    w.mockZoomed = NO;
    w.mockScreenFrame = NSMakeRect(0, 0, 1920, 1080);
    mac_primary_reset_state(normalKey, stateKey);
    CHECK(mac_primary_restore_window_with_screens(s0, bounds, works, 1, bounds[0], works[0], 0, 0, normalKey,
                                                  stateKey) == 3);
    w.mockZoomed = YES;
    [w setFrame:NSMakeRect(0, 0, 1920, 1055) display:NO];
    mac_primary_flush(s0);
    CHECK([test_primary_state_n(ud, stateKey) isEqualToString:tallSaved]);
    CHECK([test_primary_state_z(ud, stateKey) isEqualToString:zOnB]);
    mac_primary_reset_state(normalKey, stateKey);
    CHECK(mac_primary_restore_window_with_screens(s0, bounds, works, 1, bounds[0], works[0], 0, 0, normalKey,
                                                  stateKey) == 2);
    CHECK([s0.savedFrame isEqualToString:tallSaved]);
  }
  // Two-instance how == 3 direct Zoom (both from stateKey and from legacy normalKey): B overwrote disk with
  // {N_B, Z_B}, so A must NOT clobber B's stateKey.
  for (int fromLegacy = 0; fromLegacy < 2; fromLegacy++) {
    [ud setObject:tallSaved forKey:normalKey];
    if (fromLegacy) [ud removeObjectForKey:stateKey];
    else [ud setObject:@{ @"n" : tallSaved } forKey:stateKey];
    w.mockVisible = YES;
    w.mockZoomed = NO;
    mac_primary_reset_state(normalKey, stateKey);
    CHECK(mac_primary_restore_window_with_screens(s0, bounds, works, 1, bounds[0], works[0], 0, 0, normalKey,
                                                  stateKey) == 3);
    [ud setObject:instBNormal forKey:normalKey];
    [ud setObject:instBState forKey:stateKey];
    w.mockZoomed = YES;
    [w setFrame:NSMakeRect(0, 0, 1920, 1055) display:NO];
    mac_primary_flush(s0);
    CHECK([[ud dictionaryForKey:stateKey] isEqualToDictionary:instBState]);
  }
  // Zoomed-only stateKey ({"z": zOnB}) restores how == 2 and never mixes in a stale legacy normalKey.
  [ud setObject:instBNormal forKey:normalKey];
  [ud setObject:@{ @"z" : zOnB } forKey:stateKey];
  mac_primary_reset_state(normalKey, stateKey);
  CHECK(mac_primary_restore_window_with_screens(s0, bounds, works, 1, bounds[0], works[0], 0, 0, normalKey,
                                                stateKey) == 2);
  CHECK(NSEqualRects(w.frame, NSMakeRect(0, 0, 1920, 1055)));
  CHECK(s0.savedFrame == nil);

  // (h) Cross-process round-trip (--primary-save -> --primary-read).
  NSString *rtTag = NSUUID.UUID.UUIDString;
  NSString *rtNormal = [@"NSWindow Frame TestPrimary_" stringByAppendingString:rtTag];
  NSString *rtState = [@"MBWindowPlacement_TestPrimary_" stringByAppendingString:rtTag];
  for (NSString *phase in @[ @"--primary-save", @"--primary-read" ]) {
    NSTask *task = [NSTask new];
    task.executableURL = [NSURL fileURLWithPath:@(g_self_exe_path)];
    task.arguments = @[ phase, rtTag ];
    NSError *launchErr = nil;
    BOOL launched = [task launchAndReturnError:&launchErr];
    CHECK(launched);
    if (!launched) {
      fprintf(stderr, "primary child %s failed to launch: %s\n", phase.UTF8String,
              launchErr.localizedDescription.UTF8String ?: "unknown error");
      break;
    }
    NSDate *deadline = [NSDate dateWithTimeIntervalSinceNow:15.0];
    while (task.isRunning && [deadline timeIntervalSinceNow] > 0) {
      [[NSRunLoop currentRunLoop] runMode:NSDefaultRunLoopMode
                               beforeDate:[NSDate dateWithTimeIntervalSinceNow:0.02]];
    }
    if (task.isRunning) {
      fprintf(stderr, "primary child %s timed out after 15s\n", phase.UTF8String);
      pid_t childPid = task.processIdentifier;
      [task terminate];
      NSDate *termDeadline = [NSDate dateWithTimeIntervalSinceNow:1.5];
      while (task.isRunning && [termDeadline timeIntervalSinceNow] > 0) {
        [[NSRunLoop currentRunLoop] runMode:NSDefaultRunLoopMode
                                 beforeDate:[NSDate dateWithTimeIntervalSinceNow:0.02]];
      }
      if (task.isRunning && childPid > 0) {
        kill(childPid, SIGKILL);
        NSDate *killDeadline = [NSDate dateWithTimeIntervalSinceNow:2.0];
        while (task.isRunning && [killDeadline timeIntervalSinceNow] > 0) {
          [[NSRunLoop currentRunLoop] runMode:NSDefaultRunLoopMode
                                   beforeDate:[NSDate dateWithTimeIntervalSinceNow:0.02]];
        }
      }
      if (!task.isRunning) [task waitUntilExit];
      CHECK(0);
      break;
    }
    [task waitUntilExit];
    CHECK(task.terminationStatus == 0);
    if (task.terminationStatus) break;
  }
  [ud removeObjectForKey:rtNormal];
  [ud removeObjectForKey:rtState];

  // Clean up test keys and restore all globals/slot0 state.
  for (id obs in s0.observers) [[NSNotificationCenter defaultCenter] removeObserver:obs];
  [w orderOut:nil];
  [w close];
  [ud removeObjectForKey:normalKey];
  [ud removeObjectForKey:stateKey];
  mac_primary_reset_state(saved_primary_frame_key, saved_primary_state_key);
  s0.win = saved_w0;
  s0.savedFrame = saved_slot_frame;
  s0.normalFrame = saved_normal_rect;
  s0.normalContentSize = saved_normal_content;
  s0.closing = saved_closing;
  s0.fullScreenOn = saved_fs_on;
  s0.fullScreenEntering = saved_fs_enter;
  s0.fullScreenExiting = saved_fs_exit;
  s0.hideAfterFullScreenExit = saved_hide_after_fs;
  s0.revealing = saved_revealing;
  s0.revealUntil = saved_reveal_until;
  s0.cachedOccVisible = saved_cached_occ;
  s0.observers = saved_obs;
  fake_in_bundle = saved_in_bundle;
  embed_mode = saved_embed;
  window_held = saved_held;
  window_shown = saved_shown;
  window_hidden = saved_hidden;
  first_put_away = saved_put_away;
  first_putting_away = saved_putting_away;
  mac_quitting = saved_quitting;
  mac_terminated = saved_terminated;
  put_away_at = saved_put_away_at;
  window_center_pending = saved_center_pending;
  looked_at_env_ready = saved_env_ready;
  looked_at_env_cached = saved_env_cached;
  app_delegate = saved_delegate;
  if (saved_env_script) setenv("INVAR_SCRIPT", saved_env_script.UTF8String, 1);
  else unsetenv("INVAR_SCRIPT");
  if (saved_env_window) setenv("INVAR_WINDOW", saved_env_window.UTF8String, 1);
  else unsetenv("INVAR_WINDOW");
  if (saved_env_frame) setenv("INVAR_FRAME", saved_env_frame.UTF8String, 1);
  else unsetenv("INVAR_FRAME");
  if (saved_env_win) setenv("INVAR_WIN", saved_env_win.UTF8String, 1);
  else unsetenv("INVAR_WIN");
  printf("mac_tray_panel: primary window placement, debounce/flush, zoom/FS guards, and round-trip ok\n");
}

static void test_secondary_window_restore_screen(void) {
  // Strict JSON boolean parsing matches Windows/Linux kind == 't' (rejects numeric 1).
  CHECK(mac_spec_strict_bool(@YES) == YES);
  CHECK(mac_spec_strict_bool(@NO) == NO);
  CHECK(mac_spec_strict_bool(@1) == NO);
  CHECK(mac_spec_strict_bool(@0) == NO);
  CHECK(mac_spec_strict_bool(@"true") == NO);
  CHECK(mac_spec_strict_bool(NSNull.null) == NO);
  CHECK(mac_spec_strict_bool(nil) == NO);

  NSString *role = [@"RestoreScreenTest_" stringByAppendingString:NSUUID.UUID.UUIDString];
  NSString *defaultsKey = [@"NSWindow Frame MBWindow_" stringByAppendingString:role];
  NSUserDefaults *ud = NSUserDefaults.standardUserDefaults;
  [ud removeObjectForKey:defaultsKey];

  MbPlaceRect bounds[3] = {
      {0, 0, 1920, 1080},
      {-1312, 232, 1312, 848},
      {-2392, -247, 1080, 1920},
  };
  MbPlaceRect works[3] = {
      {0, 0, 1920, 1055},
      {-1312, 232, 1312, 823},
      {-2392, -247, 1080, 1895},
  };

  MockPrimaryWindow *w = [[MockPrimaryWindow alloc] initWithContentRect:NSMakeRect(0, 0, 600, 400)
                                                              styleMask:NSWindowStyleMaskTitled | NSWindowStyleMaskResizable
                                                                backing:NSBackingStoreBuffered
                                                                  defer:NO];
  w.releasedWhenClosed = NO;
  w.alphaValue = 0.0;
  w.ignoresMouseEvents = YES;

  MockPrimaryWindow *sibWin = [[MockPrimaryWindow alloc] initWithContentRect:NSMakeRect(200, 200, 720, 520)
                                                                   styleMask:NSWindowStyleMaskTitled | NSWindowStyleMaskResizable
                                                                     backing:NSBackingStoreBuffered
                                                                       defer:NO];
  sibWin.releasedWhenClosed = NO;
  sibWin.alphaValue = 0.0;
  sibWin.ignoresMouseEvents = YES;
  MBWinSlot *sib = [MBWinSlot new];
  sib.win = sibWin;
  sib.role = role;
  sib.normalFrame = NSMakeRect(200, 200, 720, 520);
  sib.normalContentSize = [sibWin contentRectForFrameRect:sib.normalFrame].size;

  // Read saved frame via mac_role_saved_frame (on screen 2, tall).
  [ud setObject:@"-2300 -100 900 1500 0 0 1920 1080 " forKey:defaultsKey];
  NSRect saved = NSZeroRect;
  CHECK(mac_role_saved_frame(role, &saved) == YES);
  CHECK(NSEqualRects(saved, NSMakeRect(-2300, -100, 900, 1500)));

  // Reject a saved frame matching a live screen's exact visibleFrame (legacy zoomed record).
  NSScreen *firstScreen = NSScreen.screens.firstObject;
  if (firstScreen) {
    NSRect vf = firstScreen.visibleFrame;
    NSString *zoomStr = [NSString stringWithFormat:@"%.17g %.17g %.17g %.17g 0 0 1920 1080 ",
                                                   vf.origin.x, vf.origin.y, vf.size.width, vf.size.height];
    [ud setObject:zoomStr forKey:defaultsKey];
    NSRect ignored = NSZeroRect;
    CHECK(mac_role_saved_frame(role, &ignored) == NO);
  }
  [ud removeObjectForKey:defaultsKey];

  int screenIdx = -1;
  BOOL matched = NO;

  // (1) restoreScreen=NO stays on default_idx (screen 0), inherits size only (clamped to work[0]).
  [w setFrame:NSMakeRect(0, 0, 600, 400) display:NO];
  int how = mac_secondary_place_with_screens(w, role, NO, NO, NO, NO, nil, YES, saved, nil, nil, 1, 200, 150,
                                             bounds, works, 3, 0, &screenIdx, &matched);
  CHECK(how == MB_PLACE_CENTER && screenIdx == 0 && matched == NO);
  CHECK(w.frame.size.width == 900 && w.frame.size.height == 1055);
  CHECK(NSMinX(w.frame) >= works[0].x && NSMaxX(w.frame) <= works[0].x + works[0].w);
  CHECK(NSMinY(w.frame) >= works[0].y && NSMaxY(w.frame) <= works[0].y + works[0].h);

  // (2) restoreScreen=YES jumps back to screen 2 with exact frame.
  how = mac_secondary_place_with_screens(w, role, NO, NO, NO, YES, nil, YES, saved, nil, nil, 1, 200, 150,
                                         bounds, works, 3, 0, &screenIdx, &matched);
  CHECK(how == MB_PLACE_SAVED && screenIdx == 2 && matched == YES);
  CHECK(NSEqualRects(w.frame, saved));

  // (3) atCursor=YES overrides restoreScreen=YES.
  how = mac_secondary_place_with_screens(w, role, NO, NO, YES, YES, nil, YES, saved, nil, nil, 1, 200, 150,
                                         bounds, works, 3, 1, &screenIdx, &matched);
  CHECK(how == MB_PLACE_CENTER && screenIdx == 1 && matched == NO);
  CHECK(NSMinX(w.frame) >= works[1].x && NSMaxX(w.frame) <= works[1].x + works[1].w);

  // (4) Live sibling of same role suppresses restoreScreen=YES, inherits sibling size, and cascades on default_idx.
  how = mac_secondary_place_with_screens(w, role, NO, NO, NO, YES, sib, YES, saved, sib, nil, 1, 200, 150,
                                         bounds, works, 3, 0, &screenIdx, &matched);
  CHECK(how == MB_PLACE_SAME && screenIdx == 0 && matched == NO);
  CHECK(w.frame.origin.x == 228);
  CHECK(NSEqualSizes(w.frame.size, sib.normalFrame.size));
  // Even when the live sibling is on another screen (near_same == nil) and saved lies on screen 0, saved is ignored.
  NSRect savedOn0 = NSMakeRect(100, 100, 900, 600);
  how = mac_secondary_place_with_screens(w, role, NO, NO, NO, YES, sib, YES, savedOn0, nil, nil, 1, 200, 150,
                                         bounds, works, 3, 0, &screenIdx, &matched);
  CHECK(how == MB_PLACE_CENTER && screenIdx == 0 && matched == NO);
  CHECK(NSEqualSizes(w.frame.size, sib.normalFrame.size));

  // (5) Pass-2 shrunk screen (centre outside all screens, overlap 400x155 with works[1]).
  NSRect shrunk = NSMakeRect(-1000, 900, 400, 400);
  CHECK(!mb_place_on_target(bounds[1], mac_place_rect(shrunk)));
  how = mac_secondary_place_with_screens(w, role, NO, NO, NO, YES, nil, YES, shrunk, nil, nil, 1, 200, 150,
                                         bounds, works, 3, 0, &screenIdx, &matched);
  CHECK(how == MB_PLACE_SAVED && screenIdx == 1 && matched == YES);
  CHECK(NSMinX(w.frame) >= works[1].x && NSMaxX(w.frame) <= works[1].x + works[1].w);
  CHECK(NSMinY(w.frame) >= works[1].y && NSMaxY(w.frame) <= works[1].y + works[1].h);
  CHECK(NSEqualSizes(w.frame.size, NSMakeSize(400, 400)));

  // (6) Disconnected screen falls back to default_idx, inheriting saved size only.
  NSRect gone = NSMakeRect(4000, 100, 700, 500);
  how = mac_secondary_place_with_screens(w, role, NO, NO, NO, YES, nil, YES, gone, nil, nil, 1, 200, 150,
                                         bounds, works, 3, 0, &screenIdx, &matched);
  CHECK(how == MB_PLACE_CENTER && screenIdx == 0 && matched == NO);
  CHECK(NSEqualRects(w.frame, NSMakeRect(610, 278, 700, 500)));

  // (7) panel and borderless never restore saved screen or saved frame.
  [w setFrame:NSMakeRect(0, 0, 500, 300) display:NO];
  how = mac_secondary_place_with_screens(w, role, YES, NO, NO, YES, nil, YES, saved, nil, nil, 1, 200, 150,
                                         bounds, works, 3, 0, &screenIdx, &matched);
  CHECK(how == MB_PLACE_CENTER && screenIdx == 0 && matched == NO);
  CHECK(NSEqualSizes(w.frame.size, NSMakeSize(500, 300)));

  [w setFrame:NSMakeRect(0, 0, 500, 300) display:NO];
  how = mac_secondary_place_with_screens(w, role, NO, YES, NO, YES, nil, YES, saved, nil, nil, 1, 200, 150,
                                         bounds, works, 3, 0, &screenIdx, &matched);
  CHECK(how == MB_PLACE_CENTER && screenIdx == 0 && matched == NO);
  CHECK(NSEqualSizes(w.frame.size, NSMakeSize(500, 300)));

  [sibWin orderOut:nil];
  [sibWin close];
  [w orderOut:nil];
  [w close];
  [ud removeObjectForKey:defaultsKey];
  printf("mac_tray_panel: secondary window restoreScreen ok\n");
}

// This test uses a private pasteboard even when run in a logged-in desktop session.
static void test_clip_files(void) {
  NSPasteboard *pb = [NSPasteboard pasteboardWithUniqueName];
  NSString *dir = [NSTemporaryDirectory() stringByAppendingPathComponent:NSUUID.UUID.UUIDString];
  NSFileManager *fm = NSFileManager.defaultManager;
  CHECK([fm createDirectoryAtPath:dir withIntermediateDirectories:NO attributes:nil error:nil]);
  NSString *first = [dir stringByAppendingPathComponent:@"one #.mp4"];
  NSString *second = [dir stringByAppendingPathComponent:@"二.mov"];
  NSData *contents = [@"sample" dataUsingEncoding:NSUTF8StringEncoding];
  CHECK([contents writeToFile:first atomically:YES] && [contents writeToFile:second atomically:YES]);
  NSMutableData *paths = [NSMutableData data];
  [paths appendBytes:first.UTF8String length:strlen(first.UTF8String) + 1];
  [paths appendBytes:second.UTF8String length:strlen(second.UTF8String) + 1];
  [paths appendBytes:"" length:1];
  int32_t len = (int32_t)paths.length - 1;
  CHECK(!mb_host_start_file_drag(paths.bytes, len, 2, NULL, 0));  // no active press
  NSArray<NSDraggingItem *> *items = mac_drag_items(paths.bytes, 2, (const uint8_t *)"bad", 3, NSMakePoint(20, 30));
  CHECK(items.count == 2);
  if (items.count == 2) {
    CHECK([[(NSURL *)items[0].item path] isEqualToString:first]);
    CHECK([[(NSURL *)items[1].item path] isEqualToString:second]);
    CHECK(NSMidX(items[0].draggingFrame) == 20 && NSMidY(items[0].draggingFrame) == 30);
  }
  void *files = mb_host_clipboard_files_prepare(paths.bytes);
  CHECK(files != NULL);
  NSInteger old = pb.changeCount;
  [pb clearContents];
  CHECK([pb setString:@"new" forType:NSPasteboardTypeString]);
  CHECK(!mac_publish_files(pb, files, old));
  CHECK([[pb stringForType:NSPasteboardTypeString] isEqualToString:@"new"]);
  CHECK(mac_publish_files(pb, files, pb.changeCount));
  NSArray<NSURL *> *urls = [pb readObjectsForClasses:@[[NSURL class]] options:@{NSPasteboardURLReadingFileURLsOnlyKey:@YES}];
  CHECK(urls.count == 2);
  if (urls.count == 2) {
    CHECK([urls[0].lastPathComponent isEqualToString:first.lastPathComponent]);
    CHECK([urls[1].lastPathComponent isEqualToString:second.lastPathComponent]);
    CHECK([[NSData dataWithContentsOfURL:urls[0]] isEqualToData:contents]);
  }
  if (files) mb_host_clipboard_files_free(files);
  NSInteger generation = pb.changeCount;
  CHECK([fm removeItemAtPath:second error:nil]);
  CHECK(mac_drag_items(paths.bytes, 2, NULL, 0, NSZeroPoint).count == 1);
  CHECK(!mb_host_clipboard_files_prepare(paths.bytes));
  CHECK(!mb_host_clipboard_files_prepare(dir.UTF8String));
  CHECK(pb.changeCount == generation);
  CHECK([fm removeItemAtPath:dir error:nil]);
  [pb releaseGlobally];
}

// A folder copied in Finder is said by its path, unread, beside the files read whole (a private pasteboard).
static void test_clip_folders(void) {
  NSPasteboard *pb = [NSPasteboard pasteboardWithUniqueName];
  NSString *dir = [NSTemporaryDirectory() stringByAppendingPathComponent:NSUUID.UUID.UUIDString];
  NSString *folder = [dir stringByAppendingPathComponent:@"项目 #1"], *file = [dir stringByAppendingPathComponent:@"a.txt"];
  NSFileManager *fm = NSFileManager.defaultManager;
  CHECK([fm createDirectoryAtPath:folder withIntermediateDirectories:YES attributes:nil error:nil]);
  CHECK([[@"a" dataUsingEncoding:NSUTF8StringEncoding] writeToFile:file atomically:YES]);
  [pb clearContents];
  CHECK(([pb writeObjects:@[ [NSURL fileURLWithPath:folder isDirectory:YES], [NSURL fileURLWithPath:file] ]]));
  int32_t id = clip_read_of(pb);
  CHECK(wait_until(^BOOL { return mb_host_clip_state(id) == 1; }, MB_TEST_WAIT_MOST, "the clipboard's folder read",
                   ^NSString * { return @""; }));
  CHECK(mb_host_clip_files(id) == 1);
  CHECK([clip_reads[@(id)][@"names"] isEqual:@[ @"a.txt" ]]);
  NSString *said = mb_ns_from_string(mb_host_clip_folder(id, 0));
  CHECK([said.stringByResolvingSymlinksInPath isEqualToString:folder.stringByResolvingSymlinksInPath]);
  CHECK(mb_ns_from_string(mb_host_clip_folder(id, 1)).length == 0);
  CHECK(mb_ns_from_string(mb_host_clip_folder(id, -1)).length == 0);
  mb_host_clip_end(id);
  CHECK(mb_ns_from_string(mb_host_clip_folder(id, 0)).length == 0);
  CHECK([fm removeItemAtPath:dir error:nil]);
  [pb releaseGlobally];
}

// HTML written and read back beside its words, as another program put it there, and what is none (private pasteboards).
static void test_clip_html(void) {
  NSPasteboard *pb = [NSPasteboard pasteboardWithUniqueName];
  NSString *page = @"<meta charset=\"utf-8\"><b onclick=\"x()\">café 你好 😀</b>\r\n";
  NSData *utf8 = [page dataUsingEncoding:NSUTF8StringEncoding];
  NSMutableData *marked = [NSMutableData dataWithBytes:"\xEF\xBB\xBF" length:3], *ended = [utf8 mutableCopy];
  [marked appendData:utf8];
  [ended appendBytes:"\0" length:1];
  NSMutableData *le = [NSMutableData dataWithBytes:"\xFF\xFE" length:2], *be = [NSMutableData dataWithBytes:"\xFE\xFF" length:2];
  [le appendData:[page dataUsingEncoding:NSUTF16LittleEndianStringEncoding]];
  [be appendData:[page dataUsingEncoding:NSUTF16BigEndianStringEncoding]];
  NSMutableData *most = [NSMutableData dataWithLength:clip_source_max];
  memset(most.mutableBytes, 'a', most.length);
  NSMutableData *over = [most mutableCopy];
  [over appendBytes:"a" length:1];
  struct {
    NSData *html;
    NSString *words, *want;
  } cases[] = {
      {utf8, @"café", page},
      {utf8, nil, page},
      {marked, @"w", page},
      {ended, @"w", page},
      {le, @"w", page},
      {be, @"w", page},
      {nil, @"w", @""},
      {[NSData dataWithBytes:"<b>\xC3" length:4], @"w", @""},
      {most, @"w", nil},
      {over, @"w", @""},
  };
  for (size_t i = 0; i < sizeof cases / sizeof *cases; i++) {
    [pb clearContents];
    NSPasteboardItem *item = [NSPasteboardItem new];
    if (cases[i].words) [item setString:cases[i].words forType:NSPasteboardTypeString];
    if (cases[i].html) [item setData:cases[i].html forType:NSPasteboardTypeHTML];
    CHECK([pb writeObjects:@[ item ]]);
    int32_t id = clip_read_of(pb);
    CHECK(wait_until(^BOOL { return mb_host_clip_state(id) == 1; }, MB_TEST_WAIT_MOST, "the clipboard's HTML read",
                     ^NSString * { return @""; }));
    NSString *html = mb_ns_from_string(mb_host_clip_html(id)), *words = mb_ns_from_string(mb_host_clip_text(id));
    if (cases[i].want ? ![html isEqualToString:cases[i].want] : html.length != clip_source_max) {
      fprintf(stderr, "FAIL clipboard HTML case %zu: %lu characters\n", i, (unsigned long)html.length);
      failed = 1;
    }
    CHECK([words isEqualToString:cases[i].words ?: @""]);
    mb_host_clip_end(id);
    CHECK(mb_ns_from_string(mb_host_clip_html(id)).length == 0);
  }
  [pb releaseGlobally];
}

static NSMutableArray<NSString *> *paste_told;
static void paste_told_key(int32_t wid, int32_t code, int32_t mods) {
  [paste_told addObject:[NSString stringWithFormat:@"%d key %d %d", wid, code, mods]];
}
static void paste_told_text(int32_t wid, int32_t kind, moonbit_string_t s, int32_t a, int32_t b) {
  (void)a, (void)b;
  [paste_told addObject:[NSString stringWithFormat:@"%d text %d %@", wid, kind, mb_ns_from_string(s)]];
}

// ⌘V with HTML on the clipboard: the app's key in the window whose focus is a document's that takes it, words at once
// in the other, whichever said its field last.
static void test_mac_paste_html_per_window(MBView *v0) {
  int saved_active = win_active;
  mb_callbacks saved_cb = mb_cb;
  BOOL saved_ime = v0.imeActive;
  NSRect r = NSMakeRect(0, 0, 240, 180);
  MBView *v1 = [[MBView alloc] initWithFrame:r];
  v1.wid = 11;
  MBWinSlot *s1 = [MBWinSlot new];
  s1.wid = 11;
  s1.view = v1;
  s1.a11yNodes = [NSMutableDictionary new];
  s1.a11yElements = [NSMutableDictionary new];
  win_slot_set(11, s1);
  mb_cb.key = paste_told_key;
  mb_cb.text = paste_told_text;
  v0.imeActive = v1.imeActive = YES;

  NSPasteboard *pb = [NSPasteboard pasteboardWithUniqueName], *only = [NSPasteboard pasteboardWithUniqueName],
               *plain = [NSPasteboard pasteboardWithUniqueName];
  NSPasteboardItem *both = [NSPasteboardItem new], *alone = [NSPasteboardItem new];
  [both setString:@"w" forType:NSPasteboardTypeString];
  [both setString:@"<b>w</b>" forType:NSPasteboardTypeHTML];
  [alone setString:@"<b>w</b>" forType:NSPasteboardTypeHTML];
  [pb clearContents], [only clearContents], [plain clearContents];
  CHECK([pb writeObjects:@[ both ]] && [only writeObjects:@[ alone ]]);
  CHECK([plain setString:@"p" forType:NSPasteboardTypeString]);
  NSArray<NSString *> * (^paste)(MBView *, int, NSPasteboard *, int) = ^(MBView *v, int wid, NSPasteboard *from, int mods) {
    paste_told = [NSMutableArray new];
    paste_from(v, wid, from, mods);
    return [paste_told copy];
  };
  NSString *key0 = [NSString stringWithFormat:@"0 key %d 8", 1000 + 'v'], *key1 = [NSString stringWithFormat:@"11 key %d 8", 1000 + 'v'];
  // the document in one window, an ordinary field in the other; then the other way round
  for (int turn = 0; turn < 2; turn++) {
    win_use(turn ? 0 : 11);
    mb_host_ime_action(8);
    win_use(turn ? 11 : 0);
    mb_host_ime_action(0);
    MBView *doc = turn ? v0 : v1, *field = turn ? v1 : v0;
    int dw = turn ? 0 : 11, fw = turn ? 11 : 0;
    NSArray *key = @[ turn ? key0 : key1 ];
    CHECK([paste(doc, dw, pb, 8) isEqual:key] && [paste(doc, dw, only, 8) isEqual:key]);
    // an ordinary field's words at once; none for HTML alone
    CHECK([paste(field, fw, pb, 8) isEqual:@[ ([NSString stringWithFormat:@"%d text 8 w", fw]) ]]);
    CHECK(paste(field, fw, only, 8).count == 0);
    // in the document too: words alone on the clipboard, and ⇧⌘V (as plain text)
    CHECK([paste(doc, dw, plain, 8) isEqual:@[ ([NSString stringWithFormat:@"%d text 8 p", dw]) ]]);
    CHECK([paste(doc, dw, pb, 9) isEqual:@[ ([NSString stringWithFormat:@"%d text 8 w", dw]) ]]);
  }
  // its field let go of, not said of the window any more
  win_use(0);
  mb_host_ime_action(0);
  CHECK([paste(v0, 0, pb, 8) isEqual:@[ @"0 text 8 w" ]]);

  mb_cb = saved_cb;
  v0.imeActive = saved_ime;
  win_slot_remove(11);
  win_use(saved_active);
  [pb releaseGlobally], [only releaseGlobally], [plain releaseGlobally];
}

static void test_mac_edit_can_and_fullscreen_level_restore(MBView *v0, MBWinSlot *s0) {
  int saved_active = win_active;
  int32_t saved_can0 = s0.editCan;

  // 1. Per-window MBWinSlot.editCan isolation: Window 0 writing edit_can(0) must not clobber Window 1's editCan.
  NSRect r = NSMakeRect(0, 0, 240, 180);
  NSWindow *w1 = [[MBWindow alloc] initWithContentRect:r
                                             styleMask:NSWindowStyleMaskTitled | NSWindowStyleMaskClosable
                                               backing:NSBackingStoreBuffered
                                                 defer:NO];
  NSView *box1 = [[NSView alloc] initWithFrame:r];
  box1.wantsLayer = YES;
  MBView *v1 = [[MBView alloc] initWithFrame:r];
  v1.wid = 11;
  [box1 addSubview:v1];
  w1.contentView = box1;
  MBWinSlot *s1 = [MBWinSlot new];
  s1.wid = 11;
  s1.win = w1;
  s1.box = box1;
  s1.view = v1;
  s1.a11yNodes = [NSMutableDictionary new];
  s1.a11yElements = [NSMutableDictionary new];
  win_slot_set(11, s1);

  NSMenuItem *copyItem = [[NSMenuItem alloc] initWithTitle:@"Copy" action:@selector(copy:) keyEquivalent:@"c"];
  NSMenuItem *pasteItem = [[NSMenuItem alloc] initWithTitle:@"Paste" action:@selector(paste:) keyEquivalent:@"v"];

  // Default editCan is -1 (enabled until app sets).
  CHECK(s1.editCan == -1);
  CHECK([v1 validateMenuItem:copyItem] == YES);

  // Secondary window enables Copy (bit 2), disables Paste (bit 4).
  win_use(11);
  mb_host_edit_can(2);
  // Primary window background frame sets edit_can(4) (Paste only, no Copy).
  win_use(0);
  mb_host_edit_can(4);

  CHECK(s0.editCan == 4 && s1.editCan == 2);
  CHECK([v0 validateMenuItem:copyItem] == NO && [v0 validateMenuItem:pasteItem] == YES);
  CHECK([v1 validateMenuItem:copyItem] == YES && [v1 validateMenuItem:pasteItem] == NO);

  // 2. full_screen_did_exit restores desiredLevel when not hideAfterFullScreenExit.
  s1.desiredLevel = 1;  // floating
  s1.stepDownOnResign = NO;
  s1.hideAfterFullScreenExit = NO;
  w1.level = NSNormalWindowLevel;
  full_screen_did_exit(w1);
  CHECK(w1.level == NSFloatingWindowLevel);

  win_slot_remove(11);
  s0.editCan = saved_can0;
  win_use(saved_active);
}

@interface MockCornerWindow : NSWindow
@property(nonatomic) CGFloat mockCornerRadius;
@property(nonatomic) int cornerRadiusCalls;
@end
@implementation MockCornerWindow
- (CGFloat)_cornerRadius {
  self.cornerRadiusCalls++;
  return self.mockCornerRadius;
}
@end

static void test_mac_host_settings_and_corner_caches(MBView *v0, MBWinSlot *s0) {
  (void)s0;
  int saved_active = win_active;
  NSRect r = NSMakeRect(0, 0, 320, 240);

  // 1. mb_host_window_corner() per-slot cache and invalidation on fullscreen / round / window swap.
  MockCornerWindow *wc1 = [[MockCornerWindow alloc] initWithContentRect:r
                                                              styleMask:NSWindowStyleMaskTitled
                                                                backing:NSBackingStoreBuffered
                                                                  defer:YES];
  wc1.mockCornerRadius = 16.0;
  MBWinSlot *sc = [MBWinSlot new];
  sc.wid = 12;
  sc.win = wc1;
  sc.view = v0;
  sc.a11yNodes = [NSMutableDictionary new];
  sc.a11yElements = [NSMutableDictionary new];
  win_slot_set(12, sc);
  win_use(12);

  CHECK(sc.cachedWindowCornerValid == NO);
  CHECK(mb_host_window_corner() == 16.0);
  CHECK(sc.cachedWindowCornerValid == YES);
  CHECK(sc.cachedWindowCorner == 16.0);
  CHECK(wc1.cornerRadiusCalls == 1);
  // Repeated per-frame calls hit the cache without re-invoking _cornerRadius.
  for (int i = 0; i < 5; i++) CHECK(mb_host_window_corner() == 16.0);
  CHECK(wc1.cornerRadiusCalls == 1);

  // Fullscreen enter invalidates the cache and returns 0 without querying _cornerRadius.
  wc1.mockCornerRadius = 12.0;
  full_screen_going(wc1, true);
  CHECK(sc.cachedWindowCornerValid == NO);
  CHECK(mb_host_window_corner() == 0.0);
  CHECK(wc1.cornerRadiusCalls == 1);
  full_screen_did_enter(wc1);
  CHECK(sc.cachedWindowCornerValid == NO);

  // Fullscreen exit invalidates the cache and re-reads the updated corner radius once.
  full_screen_going(wc1, false);
  CHECK(sc.cachedWindowCornerValid == NO);
  CHECK(mb_host_window_corner() == 12.0);
  CHECK(sc.cachedWindowCornerValid == YES);
  CHECK(wc1.cornerRadiusCalls == 2);
  full_screen_did_exit(wc1);
  CHECK(sc.cachedWindowCornerValid == NO);
  CHECK(mb_host_window_corner() == 12.0);
  CHECK(wc1.cornerRadiusCalls == 3);

  // mac_apply_slot_round and replacing slot.win both invalidate the cache.
  mac_apply_slot_round(sc);
  CHECK(sc.cachedWindowCornerValid == NO);
  CHECK(mb_host_window_corner() == 12.0);
  CHECK(wc1.cornerRadiusCalls == 4);

  MockCornerWindow *wc2 = [[MockCornerWindow alloc] initWithContentRect:r
                                                              styleMask:NSWindowStyleMaskTitled
                                                                backing:NSBackingStoreBuffered
                                                                  defer:YES];
  wc2.mockCornerRadius = 20.0;
  sc.win = wc2;
  CHECK(sc.cachedWindowCornerValid == NO);
  CHECK(mb_host_window_corner() == 20.0);
  CHECK(wc2.cornerRadiusCalls == 1);
  CHECK(sc.cachedWindowCornerValid == YES);

  win_slot_remove(12);
  win_use(saved_active);

  // 2. mb_host_system_dark() cache + KVO on NSApp.effectiveAppearance + viewDidChangeEffectiveAppearance + active notification.
  NSAppearance *saved_appearance = NSApp.appearance;
  NSApp.appearance = [NSAppearance appearanceNamed:NSAppearanceNameDarkAqua];
  atomic_store(&cached_system_dark, -1);
  CHECK(mb_host_system_dark() == 1);
  CHECK(atomic_load(&cached_system_dark) == 1);
  CHECK(appearance_observer != nil);
  CHECK(mb_host_system_dark() == 1);

  // Switching NSApp.appearance must invalidate immediately via KVO (never stale).
  NSApp.appearance = [NSAppearance appearanceNamed:NSAppearanceNameAqua];
  CHECK(atomic_load(&cached_system_dark) == -1);
  CHECK(mb_host_system_dark() == 0);
  CHECK(atomic_load(&cached_system_dark) == 0);

  NSApp.appearance = [NSAppearance appearanceNamed:NSAppearanceNameDarkAqua];
  CHECK(atomic_load(&cached_system_dark) == -1);
  CHECK(mb_host_system_dark() == 1);
  CHECK(atomic_load(&cached_system_dark) == 1);

  // MBView -viewDidChangeEffectiveAppearance also invalidates cached_system_dark.
  [v0 viewDidChangeEffectiveAppearance];
  CHECK(atomic_load(&cached_system_dark) == -1);
  CHECK(mb_host_system_dark() == 1);
  CHECK(atomic_load(&cached_system_dark) == 1);

  // NSApplicationDidBecomeActiveNotification invalidates all settings caches as a fallback.
  [[NSNotificationCenter defaultCenter] postNotificationName:NSApplicationDidBecomeActiveNotification object:NSApp];
  CHECK(atomic_load(&cached_system_dark) == -1);
  NSApp.appearance = saved_appearance;
  atomic_store(&cached_system_dark, -1);

  // 3. reduce_motion / reduce_transparency / increase_contrast shared cache + notification invalidation.
  atomic_store(&cached_a11y_display_valid, 0);
  NSWorkspace *ws = [NSWorkspace sharedWorkspace];
  int32_t want_rm = ws.accessibilityDisplayShouldReduceMotion ? 1 : 0;
  int32_t want_rt = ws.accessibilityDisplayShouldReduceTransparency ? 1 : 0;
  int32_t want_ic = ws.accessibilityDisplayShouldIncreaseContrast ? 1 : 0;
  CHECK(mb_host_reduce_motion() == want_rm);
  CHECK(atomic_load(&cached_a11y_display_valid) == 1);
  CHECK(mb_host_reduce_transparency() == want_rt);
  CHECK(mb_host_increase_contrast() == want_ic);
  // Sentinel proves hot path serves from cache without re-querying NSWorkspace.
  cached_reduce_motion = 7;
  cached_reduce_transparency = 8;
  cached_increase_contrast = 9;
  CHECK(mb_host_reduce_motion() == 7);
  CHECK(mb_host_reduce_transparency() == 8);
  CHECK(mb_host_increase_contrast() == 9);
  // Workspace notification invalidates the cache immediately and forces a refresh.
  [[ws notificationCenter] postNotificationName:NSWorkspaceAccessibilityDisplayOptionsDidChangeNotification object:ws];
  CHECK(atomic_load(&cached_a11y_display_valid) == 0);
  CHECK(mb_host_reduce_motion() == want_rm);
  CHECK(mb_host_reduce_transparency() == want_rt);
  CHECK(mb_host_increase_contrast() == want_ic);
  CHECK(atomic_load(&cached_a11y_display_valid) == 1);

  // 4. mb_host_screen_reader_on() cache + MBVoiceOverObserver KVO invalidation.
  atomic_store(&cached_voiceover, -1);
  int32_t want_vo = [ws isVoiceOverEnabled] ? 1 : 0;
  CHECK(mb_host_screen_reader_on() == want_vo);
  CHECK(voiceover_observer != nil);
  CHECK(atomic_load(&cached_voiceover) == want_vo);
  atomic_store(&cached_voiceover, 42);
  CHECK(mb_host_screen_reader_on() == 42);
  [voiceover_observer observeValueForKeyPath:@"voiceOverEnabled" ofObject:ws change:nil context:NULL];
  CHECK(atomic_load(&cached_voiceover) == -1);
  CHECK(mb_host_screen_reader_on() == want_vo);
  CHECK(atomic_load(&cached_voiceover) == want_vo);

  // 5. looked_at_run() env cache: dynamic before mb_host_run (looked_at_env_ready == NO), cached once latched.
  {
    BOOL saved_ready = looked_at_env_ready;
    int saved_cached = looked_at_env_cached;
    const char *orig_bench = getenv("INVAR_BENCH");
    char *saved_bench = orig_bench ? strdup(orig_bench) : NULL;

    looked_at_env_ready = NO;
    looked_at_env_cached = 0;
    unsetenv("INVAR_BENCH");
    CHECK(looked_at_run() == 0);
    setenv("INVAR_BENCH", "1", 1);
    CHECK(looked_at_run() != 0);
    unsetenv("INVAR_BENCH");
    CHECK(looked_at_run() == 0);

    // Once latched (as in mb_host_run), looked_at_run() serves looked_at_env_cached without re-scanning getenv().
    looked_at_env_cached = 0;
    looked_at_env_ready = YES;
    setenv("INVAR_BENCH", "1", 1);
    CHECK(looked_at_run() == 0);
    looked_at_env_cached = 1;
    unsetenv("INVAR_BENCH");
    CHECK(looked_at_run() != 0);

    // Restore original state so subsequent tests are unaffected.
    looked_at_env_ready = saved_ready;
    looked_at_env_cached = saved_cached;
    if (saved_bench) {
      setenv("INVAR_BENCH", saved_bench, 1);
      free(saved_bench);
    } else {
      unsetenv("INVAR_BENCH");
    }
  }

  mac_invalidate_system_settings_caches();
}

@interface MockHzScreen : NSObject
@property(nonatomic) NSInteger mockHz;
@property(nonatomic) int hzCalls;
@property(nonatomic) NSTimeInterval mockMinRefreshInterval;
@property(nonatomic) NSTimeInterval mockMaxRefreshInterval;
@property(nonatomic) int refreshIntervalCalls;
- (NSInteger)maximumFramesPerSecond;
- (NSTimeInterval)minimumRefreshInterval;
- (NSTimeInterval)maximumRefreshInterval;
@end
@implementation MockHzScreen
- (NSInteger)maximumFramesPerSecond {
  self.hzCalls++;
  return self.mockHz;
}
- (NSTimeInterval)minimumRefreshInterval {
  self.refreshIntervalCalls++;
  return self.mockMinRefreshInterval;
}
- (NSTimeInterval)maximumRefreshInterval {
  self.refreshIntervalCalls++;
  return self.mockMaxRefreshInterval;
}
- (id)forwardingTargetForSelector:(SEL)aSelector {
  (void)aSelector;
  return NSScreen.mainScreen;
}
- (BOOL)respondsToSelector:(SEL)aSelector {
  return [super respondsToSelector:aSelector] || [NSScreen.mainScreen respondsToSelector:aSelector];
}
@end

@interface MockCountingOccAndScreenWindow : MockStateWindow
@property(nonatomic) int occStateCalls;
@property(nonatomic, strong) MockHzScreen *mockScreen;
@end
@implementation MockCountingOccAndScreenWindow
- (NSWindowOcclusionState)occlusionState {
  self.occStateCalls++;
  return [super occlusionState];
}
- (NSScreen *)screen {
  return self.mockScreen ? (NSScreen *)self.mockScreen : [super screen];
}
@end

static void test_mac_wave5_caches_and_fast_paths(MBView *v0, MBWinSlot *s0) {
  (void)v0;
  (void)s0;
  int saved_active = win_active;
  uint64_t saved_asleep = asleep_at;
  int saved_screens = screens_asleep;
  int saved_seen = window_seen;
  asleep_at = 0;
  screens_asleep = 0;
  window_seen = 1;

  NSRect r = NSMakeRect(0, 0, 320, 240);
  MockHzScreen *scr = [MockHzScreen new];
  scr.mockHz = 120;
  MockCountingOccAndScreenWindow *mw =
      [[MockCountingOccAndScreenWindow alloc] initWithContentRect:r
                                                        styleMask:NSWindowStyleMaskTitled
                                                          backing:NSBackingStoreBuffered
                                                            defer:YES];
  mw.mockVisible = YES;
  mw.mockMini = NO;
  mw.mockCovered = NO;
  mw.mockScreen = scr;
  mw.contentView = [[NSView alloc] initWithFrame:r];

  MBView *mv = [[MBView alloc] initWithFrame:r];
  mv.wid = 14;
  CHECK(mv.cachedScreenMaxHz == -1);
  // Detached view (window == nil) must NOT lock fallback screen max Hz in cachedScreenMaxHz.
  (void)view_screen_max_hz(mv);
  CHECK(mv.cachedScreenMaxHz == -1);

  [mw.contentView addSubview:mv];
  MBWinSlot *ms = [MBWinSlot new];
  ms.wid = 14;
  ms.win = mw;
  ms.view = mv;
  ms.a11yNodes = [NSMutableDictionary new];
  ms.a11yElements = [NSMutableDictionary new];
  ms.observers = [NSMutableArray new];
  win_slot_set(14, ms);
  win_use(14);

  // 1. mac_window_occ_visible + view_window_shown / active_window_hidden:
  //    (a) hasOccObserver == NO -> reads w.occlusionState directly every time (preserving mock tests).
  CHECK(ms.hasOccObserver == NO);
  CHECK(ms.cachedOccVisible == -1);
  mw.occStateCalls = 0;
  CHECK(mac_window_occ_visible(mw, ms) == YES);
  CHECK(view_window_shown(mv) == YES);
  CHECK(active_window_hidden() == 0);
  CHECK(mw.occStateCalls == 3);
  CHECK(ms.cachedOccVisible == -1);

  //    (b) hasOccObserver == YES -> caches after 1 read, serves subsequent calls from cache,
  //        and refreshes immediately on NSWindowDidChangeOcclusionStateNotification or cachedOccVisible = -1.
  id occObs = [[NSNotificationCenter defaultCenter]
      addObserverForName:NSWindowDidChangeOcclusionStateNotification
                  object:mw
                   queue:nil
              usingBlock:^(NSNotification *n) {
                (void)n;
                BOOL vis = (mw.occlusionState & NSWindowOcclusionStateVisible) != 0;
                ms.cachedOccVisible = vis ? 1 : 0;
              }];
  ms.hasOccObserver = YES;
  ms.cachedOccVisible = -1;
  mw.occStateCalls = 0;
  CHECK(view_window_shown(mv) == YES);
  CHECK(mw.occStateCalls == 1);
  CHECK(ms.cachedOccVisible == 1);
  for (int i = 0; i < 5; i++) {
    CHECK(view_window_shown(mv) == YES);
    CHECK(active_window_hidden() == 0);
  }
  CHECK(mw.occStateCalls == 1);

  // Notification updates cachedOccVisible to occluded without polling.
  mw.mockCovered = YES;
  [[NSNotificationCenter defaultCenter] postNotificationName:NSWindowDidChangeOcclusionStateNotification object:mw];
  CHECK(ms.cachedOccVisible == 0);
  // (once by the observer above; once more for the window's own word, in a program that embeds: window_looked_at)
  const int occ_told = [window_words objectForKey:mw] ? 3 : 2;
  CHECK(mw.occStateCalls == occ_told);
  CHECK(view_window_shown(mv) == NO);
  CHECK(active_window_hidden() == 1);
  CHECK(mw.occStateCalls == occ_told);

  // slot_revealed / cachedOccVisible = -1 invalidates cache and refreshes on next query.
  mw.mockCovered = NO;
  slot_revealed(ms);
  CHECK(ms.cachedOccVisible == -1);
  CHECK(view_window_shown(mv) == YES);
  CHECK(ms.cachedOccVisible == 1);
  CHECK(mw.occStateCalls == occ_told + 1);
  [[NSNotificationCenter defaultCenter] removeObserver:occObs];
  ms.hasOccObserver = NO;
  ms.cachedOccVisible = -1;

  // 2. view_screen_max_hz / apply_link_rate caching & invalidation across screen_changed,
  //    rebind_all_links, and viewDidChangeBackingProperties.
  mv.cachedScreenMaxHz = -1;
  scr.hzCalls = 0;
  scr.mockHz = 120;
  MBFallbackLinkProbe *probe = [MBFallbackLinkProbe new];
  id<MBDisplayLink> link = [[MBFallbackDisplayLink alloc] initWithView:mv target:probe selector:@selector(onTick:)];
  mv.link = link;
  mv.linkAppliedPacedHz = -1.0;
  mv.linkAppliedMaxHz = -1;
  mv.pacedHz = 0.0;

  CHECK(view_screen_max_hz(mv) == 120);
  CHECK(mv.cachedScreenMaxHz == 120);
  CHECK(scr.hzCalls == 1);
  apply_link_rate(mv);
  apply_link_rate(mv);
  CHECK(view_screen_max_hz(mv) == 120);
  CHECK(scr.hzCalls == 1);
  CHECK(mv.linkAppliedMaxHz == 120);

  // screen_changed invalidates cachedScreenMaxHz and rebind_all_links picks up new Hz.
  scr.mockHz = 60;
  screen_changed(mw);
  CHECK(mv.cachedScreenMaxHz == 60);
  CHECK(scr.hzCalls >= 2);
  int callsAfterScreenChanged = scr.hzCalls;
  CHECK(view_screen_max_hz(mv) == 60);
  CHECK(scr.hzCalls == callsAfterScreenChanged);

  // rebind_all_links invalidates and refreshes cachedScreenMaxHz.
  scr.mockHz = 144;
  rebind_all_links();
  CHECK(mv.cachedScreenMaxHz == 144);
  CHECK(scr.hzCalls > callsAfterScreenChanged);

  // viewDidChangeBackingProperties invalidates cachedScreenMaxHz = -1.
  scr.mockHz = 120;
  int callsBeforeBacking = scr.hzCalls;
  [mv viewDidChangeBackingProperties];
  CHECK(view_screen_max_hz(mv) == 120);
  CHECK(mv.cachedScreenMaxHz == 120);
  CHECK(scr.hzCalls > callsBeforeBacking);

  [mv.link invalidate];
  mv.link = nil;
  [mv removeFromSuperview];
  win_slot_remove(14);
  win_use(saved_active);
  asleep_at = saved_asleep;
  screens_asleep = saved_screens;
  window_seen = saved_seen;

  // 3. mb_host_notice_text(0): fast empty return and single-consumption of non-empty notice_opened.
  {
    NSString *saved_notice = notice_opened;
    notice_opened = @"";
    moonbit_string_t e0 = mb_host_notice_text(0);
    CHECK(e0 != NULL && Moonbit_array_length(e0) == 0);
    moonbit_string_t e1 = mb_host_notice_text(1);
    CHECK(e1 != NULL && Moonbit_array_length(e1) == 0);

    notice_opened = nil;
    moonbit_string_t e2 = mb_host_notice_text(0);
    CHECK(e2 != NULL && Moonbit_array_length(e2) == 0);

    notice_opened = @"room:wave5";
    moonbit_string_t got = mb_host_notice_text(0);
    CHECK([mb_ns_from_string(got) isEqualToString:@"room:wave5"]);
    moonbit_string_t after = mb_host_notice_text(0);
    CHECK(after != NULL && Moonbit_array_length(after) == 0);
    notice_opened = saved_notice;
  }

  // 4. mb_host_env: ASCII fast path (unset, set, empty) + long (>255) & non-ASCII fallback.
  {
    unsetenv("INVAR_WAVE5_TEST_UNSET");
    moonbit_string_t k_unset = mb_string_from_ns(@"INVAR_WAVE5_TEST_UNSET");
    moonbit_string_t v_unset = mb_host_env(k_unset);
    CHECK(v_unset != NULL && Moonbit_array_length(v_unset) == 0);

    setenv("INVAR_WAVE5_TEST_ASCII", "fast_path_ok", 1);
    moonbit_string_t k_set = mb_string_from_ns(@"INVAR_WAVE5_TEST_ASCII");
    moonbit_string_t v_set = mb_host_env(k_set);
    CHECK([mb_ns_from_string(v_set) isEqualToString:@"fast_path_ok"]);
    unsetenv("INVAR_WAVE5_TEST_ASCII");

    setenv("INVAR_WAVE5_TEST_EMPTY", "", 1);
    moonbit_string_t k_empty = mb_string_from_ns(@"INVAR_WAVE5_TEST_EMPTY");
    moonbit_string_t v_empty = mb_host_env(k_empty);
    CHECK(v_empty != NULL && Moonbit_array_length(v_empty) == 0);
    unsetenv("INVAR_WAVE5_TEST_EMPTY");

    // Empty key -> empty result.
    moonbit_string_t v_zero = mb_host_env(moonbit_make_string_raw(0));
    CHECK(v_zero != NULL && Moonbit_array_length(v_zero) == 0);

    // Long (>255) ASCII key fallback.
    NSMutableString *longKey = [NSMutableString stringWithCapacity:300];
    for (int i = 0; i < 300; i++) [longKey appendString:@"A"];
    moonbit_string_t v_long = mb_host_env(mb_string_from_ns(longKey));
    CHECK(v_long != NULL && Moonbit_array_length(v_long) == 0);

    // Non-ASCII key fallback.
    moonbit_string_t v_nonascii = mb_host_env(mb_string_from_ns(@"INVAR_WAVE5_测试"));
    CHECK(v_nonascii != NULL && Moonbit_array_length(v_nonascii) == 0);
  }
}

// A display link that never ticks, its rate's settings counted: what requestFrame leaves of it, nothing drawn behind
// the test's back.
@interface MockQuietLink : NSObject <MBDisplayLink>
@property(nonatomic) CFTimeInterval timestamp, targetTimestamp;
- (int)rangeSets;
@end
@implementation MockQuietLink {
  BOOL _paused;
  CAFrameRateRange _range;
  int _rangeSets;
}
- (BOOL)isPaused { return _paused; }
- (void)setPaused:(BOOL)paused { _paused = paused; }
- (CAFrameRateRange)preferredFrameRateRange { return _range; }
- (void)setPreferredFrameRateRange:(CAFrameRateRange)range {
  _range = range;
  _rangeSets++;
}
- (void)addToRunLoop:(NSRunLoop *)runloop forMode:(NSRunLoopMode)mode { (void)runloop, (void)mode; }
- (void)invalidate {}
- (int)rangeSets { return _rangeSets; }
@end

// Embedded surfaces' paced frames (mb_host_frames_paced) and the run's wake, as an embedded run has them: window 0 the
// sentinel with no view, so between frames no view is in place (the_view nil) and one surface makes win_slots two.
static int pw_frames[MB_WINS];
static double pw_hz[MB_WINS], pw_time[MB_WINS];
static NSSize pw_size[MB_WINS];
static MBView *pw_nested;
static void pw_frame(int32_t wid, double w, double h, double scale, double t) {
  (void)scale;
  if (wid < 0 || wid >= MB_WINS) return;
  pw_frames[wid]++;
  pw_time[wid] = t;
  pw_size[wid] = NSMakeSize(w, h);
  if (pw_nested) {
    MBView *other = pw_nested;
    pw_nested = nil;
    [other drawFrame];
    CHECK(building_for == t);
  }
  if (pw_hz[wid] > 0) mb_host_frames_paced(pw_hz[wid]);
  if (pw_hz[wid] < 0) mb_host_wake_after(-pw_hz[wid]);  // (a wake alone, that far on: an at_moment of its tree)
}
static MBView *pw_surface(int wid, MockStateWindow **w, MBWinSlot **s, MockQuietLink **ql) {
  MBView *v = rc_window(wid, w, s);
  MockQuietLink *l = [MockQuietLink new];
  v.link = l;
  v.cachedScreenMaxHz = 120;  // (a ProMotion screen: 20 Hz is every 6th of its frames)
  v.cachedRawScreenMaxHz = 120;
  v.cachedLowPower = 0;
  l.paused = YES;
  *ql = l;
  return v;
}
static void test_mac_embed_paced_wake(void) {
  TestClock saved_clock = save_clock();
  mb_callbacks saved_mb = mb_cb;
  int saved_active = win_active;
  MBView *saved_view = the_view;
  BOOL saved_embed = embed_mode;
  uint64_t saved_asleep = asleep_at;
  int saved_screens = screens_asleep;
  NSMutableDictionary<NSNumber *, MBWinSlot *> *saved_slots = win_slots;
  win_slots = [NSMutableDictionary new];
  win_slots_reset_mirror();
  MBWinSlot *sentinel = [MBWinSlot new];
  sentinel.wid = 0;
  sentinel.embedded = YES;
  sentinel.zoom = 1.0;
  win_slot_set(0, sentinel);
  win_active = 0;
  the_view = nil;
  embed_mode = YES;
  asleep_at = 0;
  screens_asleep = 0;
  mb_cb = (mb_callbacks){pw_frame, win_pointer, win_wheel, win_key, win_text};
  memset(pw_frames, 0, sizeof pw_frames);
  memset(pw_hz, 0, sizeof pw_hz);
  wake_met();

  MockStateWindow *wa = nil, *wb = nil;
  MBWinSlot *sa = nil, *sb = nil;
  MockQuietLink *la = nil, *lb = nil;
  MBView *a = pw_surface(3, &wa, &sa, &la);
  CHECK(win_slots.count == 2 && the_view == nil);

  test_media_held = 60;
  // 1. One surface's frame (its link's tick) paced at 20 Hz: its own rate, its wake the run's, and its link left
  // running at that rate, its next tick the wake's frame (the timer only a backstop after it): one wakeup a frame
  pw_hz[3] = 20.0;
  a.wantFrame = YES;
  la.paused = NO;
  [a tick:la];
  CHECK(pw_frames[3] == 1 && the_view == nil && pw_time[3] == 60000);
  CHECK(a.pacedHz == 20.0);
  CHECK(a.wakeFor > 0 && wake_for == a.wakeFor);
  CHECK(!la.isPaused && la.preferredFrameRateRange.preferred == 20.0f);
  CHECK(wake_armed_for == wake_for && wake_armed_late > 0);
  CHECK(display_frame_ms > 8.0 && display_frame_ms < 8.5);  // (the display's frame at 120 Hz, not the link's 50 ms)
  // (a tick well before the wake: nothing drawn, the link left running)
  [a tick:la];
  CHECK(pw_frames[3] == 1 && !la.isPaused);
  // (the wake's timer come with no view in place (the_view nil): the surface's link woken, never left asleep)
  la.paused = YES;
  double due = wake_for;
  wake_after_due(due);
  CHECK(!la.isPaused);
  // (a tick half a paced step short of it, come a little early: the wake's frame, not one a whole step late)
  test_media_held = (due - 20.0) / 1000.0;
  [a tick:la];
  CHECK(pw_frames[3] == 2 && a.pacedHz == 20.0 && a.wakeFor > due && wake_for == a.wakeFor);
  test_media_held = -1;

  // 2. A second surface asking frames of its own: the first's paced rate its own still, never taken back by them
  MBView *b = pw_surface(4, &wb, &sb, &lb);
  [b requestFrame];
  CHECK(b.wantFrame && !lb.isPaused && b.pacedHz == 0.0);
  CHECK(a.pacedHz == 20.0);
  apply_link_rate(a);
  CHECK(la.preferredFrameRateRange.preferred == 20.0f);
  [b tick:lb];
  CHECK(pw_frames[4] == 1 && a.pacedHz == 20.0 && wake_for == a.wakeFor);
  apply_link_rate(a);
  CHECK(la.preferredFrameRateRange.preferred == 20.0f);
  // (and the first asking a frame: its own rate back to the display's every frame, the second's as it was)
  pw_hz[4] = 20.0;
  b.wantFrame = YES;
  [b tick:lb];
  CHECK(b.pacedHz == 20.0);
  [a requestFrame];
  CHECK(a.pacedHz == 0.0 && b.pacedHz == 20.0);
  apply_link_rate(b);
  CHECK(lb.preferredFrameRateRange.preferred == 20.0f);

  // 3. A wake asked with no view in place (outside every frame): the run's own, kept as a surface's frame lets go of
  // its own wake (wake_recount), till it is met
  wake_met();
  pw_hz[3] = pw_hz[4] = 0;
  CHECK(the_view == nil);
  mb_host_wake_after(1000);
  double loose = wake_for;
  CHECK(loose > 0 && wake_armed_for == loose);
  a.wakeFor = loose - 500;
  wake_for = a.wakeFor;
  [a drawFrame];  // (its frame asking none: its own wake let go of, the loose one the run's again)
  CHECK(a.wakeFor == -1 && wake_for == loose && wake_armed_for == loose);
  // (met itself, a little ahead of its time: gone, never armed again for a time within the timer's lead)
  test_media_held = (loose - 20.0) / 1000.0;
  wake_met();
  CHECK(wake_for == -1 && loose_wake == -1 && wake_armed_for == -1);
  // (its timer come two display frames ahead of it with the displays asleep: met as let go of, nothing armed again)
  test_media_held = 50000.0;
  mb_host_wake_after(100);
  double sleeper = loose_wake;
  CHECK(sleeper == 50000100.0 && wake_for == sleeper && wake_armed_for == sleeper);
  asleep_at = 1;
  test_media_held = 50000.067;
  wake_after_due(sleeper);
  CHECK(loose_wake == -1 && wake_for == -1 && wake_armed_for == -1);
  asleep_at = 0;
  test_media_held = -1;

  // 4. A wake no window says again, a second on, and a surface's own 100 ms on: the surface's met at its time (its
  // link's tick drawing for it) leaves the later one the run's, armed, never lost with it
  // Independent synthetic clocks below can start before the window's last target.
  a.drawnFor = b.drawnFor = -1;
  test_media_held = 10000.0;
  mb_host_wake_after(1000);
  double later = loose_wake;
  CHECK(later == 10001000.0 && wake_for == later);
  pw_hz[4] = -100;
  b.wantFrame = YES;
  [b tick:lb];
  double earlier = b.wakeFor;
  CHECK(earlier == 10000100.0 && wake_for == earlier && wake_armed_for == earlier);
  pw_hz[4] = 0;
  wake_after_due(earlier);
  test_media_held = 10000.101;
  [b tick:lb];
  [a tick:la];
  CHECK(b.wakeFor == -1 && loose_wake == later && wake_for == later && wake_armed_for == later);
  loose_wake = -1;
  wake_met();

  // 5. A paced surface's backstop kept as a surface beside it draws a frame of its own (no wake of its own): the
  // run's wake still the paced one's, its timer still after it, not turned back into one ahead of it
  test_media_held = 20000.0;
  pw_hz[3] = 20.0;
  a.wantFrame = YES;
  la.paused = NO;
  [a tick:la];
  double own = a.wakeFor;
  CHECK(own > 0 && wake_for == own && !la.isPaused && wake_armed_for == own && wake_armed_late == 50.0);
  pw_hz[4] = 0;
  b.wantFrame = YES;
  lb.paused = NO;
  [b tick:lb];
  CHECK(pw_frames[4] > 0 && wake_for == own && wake_armed_for == own && wake_armed_late == 50.0);
  // (its link stopped since (hidden, a frame drawn outside a tick): the timer ahead of the wake again, as any)
  la.paused = YES;
  [b drawFrame];
  CHECK(wake_armed_for == own && wake_armed_late == 0);
  la.paused = NO;
  wake_met();

  // 5b. A paced surface's backstop (50 ms after its wake) and a wake of the surface beside it 60 ms on, asked as that
  // one waits (no frame of it drawn after): the timer brought ahead of that wake, so should the paced link stop with
  // no tick to say so it is not missed; the paced surface hidden as a tick of its comes: the timer ahead of its own
  // wake again
  test_media_held = 60000.0;
  pw_hz[3] = 20.0;
  a.wantFrame = YES;
  la.paused = NO;
  [a tick:la];
  double paced_due = a.wakeFor;
  CHECK(wake_for == paced_due && wake_armed_late == 50.0 && wake_backstop_at == paced_due + 50.0);
  lb.paused = YES;
  // (the surface beside it waiting on the very same time: the timer ahead of that time, not 50 ms after it)
  the_view = b;
  mb_host_wake_after(paced_due - 60000000.0);
  the_view = nil;
  CHECK(b.wakeFor == paced_due && wake_for == paced_due && !la.isPaused);
  CHECK(wake_armed_for == paced_due && wake_backstop_at == wake_link_at(paced_due));
  b.wakeFor = -1;
  wake_rearm();
  CHECK(wake_armed_late == 50.0 && wake_backstop_at == paced_due + 50.0);
  the_view = b;
  mb_host_wake_after(60);
  the_view = nil;
  double b_due = b.wakeFor;
  CHECK(b_due == 60000060.0 && wake_for == paced_due && !la.isPaused);
  CHECK(wake_armed_for == paced_due && wake_armed_late == 50.0 && wake_backstop_at == wake_link_at(b_due));
  CHECK(wake_backstop_at < b_due);
  test_media_held = 60000.045;
  wa.mockVisible = NO;
  [a tick:la];
  CHECK(la.isPaused && wake_armed_for == paced_due && wake_armed_late == 0 && wake_backstop_at == -1);
  wa.mockVisible = YES;
  pw_hz[3] = 0;
  wake_met();

  // 6. A paced cycle ended, the frame after it asking only a wake a minute on: the surface's rate back to none and
  // its link stopped as that frame ends, not left ticking at 20 Hz for the minute
  a.drawnFor = b.drawnFor = -1;
  test_media_held = 30000.0;
  pw_hz[3] = 20.0;
  a.wantFrame = YES;
  la.paused = NO;
  [a tick:la];
  CHECK(a.pacedHz == 20.0 && !la.isPaused);
  test_media_held += 0.050;
  pw_hz[3] = -60000;
  int f0 = pw_frames[3];
  [a tick:la];
  CHECK(pw_frames[3] == f0 + 1 && a.pacedHz == 0.0 && la.isPaused);
  CHECK(wake_for == a.wakeFor && wake_armed_for == wake_for && wake_armed_late == 0);
  test_media_held = -1;
  pw_hz[3] = 0;
  wake_met();

  // 7. Two frames of lead at 60 Hz. A synchronous draw cannot rewind the window's clock; another window's tick draws
  // for its own display's target, never held to this one's. A wake is due on the target tick even with the CPU still
  // behind.
  a.cachedScreenMaxHz = 60;
  test_media_held = la.timestamp = 70000.0;
  la.targetTimestamp = la.timestamp + 0.033333;
  double target = la.targetTimestamp * 1000.0;
  a.wantFrame = YES;
  [a tick:la];
  printf("presentation target %.3f ms, frame %.3f ms\n", target, pw_time[3]);
  CHECK(pw_time[3] == target);
  pw_hz[3] = -100;
  pw_nested = b;
  [a drawFrame];
  CHECK(!pw_nested && building_for == -1);
  CHECK(wake_armed_for == target + 100 && wake_armed_late == 0);
  CHECK(fabs(test_wake_delay - (100.0 - 2 * 1000.0 / 60)) < 1e-5);
  CHECK(pw_time[3] == target && a.wakeFor == target + 100);
  pw_hz[3] = 0;
  lb.timestamp = test_media_held;
  lb.targetTimestamp = lb.timestamp + 0.016667;
  b.wantFrame = YES;
  [b tick:lb];
  CHECK(pw_time[4] == lb.targetTimestamp * 1000.0 && pw_time[4] < target && a.drawnFor == target);
  wake_after_due(a.wakeFor);
  int before = pw_frames[3];
  la.targetTimestamp = (target + 100) / 1000.0 - 1.0 / 60;
  test_media_held = la.timestamp = la.targetTimestamp - 0.033333;
  [a tick:la];
  CHECK(pw_frames[3] == before && wake_for == target + 100);
  la.targetTimestamp = (target + 100) / 1000.0;
  test_media_held = la.timestamp = la.targetTimestamp - 0.033333;
  [a tick:la];
  CHECK(pw_frames[3] == before + 1 && pw_time[3] == target + 100 && wake_for == -1);
  // One tick crosses both a window deadline and a later loose wake. Neither should rearm.
  pw_hz[3] = -10;
  [a drawFrame];
  pw_hz[3] = 0;
  mb_host_wake_after(a.wakeFor + 5 - mb_now_ms());
  CHECK(loose_wake > a.wakeFor);
  wake_after_due(a.wakeFor);
  la.targetTimestamp += 1.0 / 60;
  test_media_held = la.timestamp = la.targetTimestamp - 0.033333;
  [a tick:la];
  CHECK(pw_frames[3] == before + 3 && wake_for == -1 && loose_wake == -1);

  // An unusable prediction never advances the run beyond the CPU clock.
  test_media_held = 70001;
  la.timestamp = test_media_held + 0.01;
  double bad[] = {0, NAN, la.timestamp, la.timestamp - 0.005, test_media_held + 10};
  for (int i = 0; i < sizeof bad / sizeof bad[0]; i++) {
    la.targetTimestamp = bad[i];
    a.wantFrame = YES;
    [a tick:la];
    CHECK(!a.wantFrame && pw_time[3] == mb_now_ms());
  }

  // A missing previous timestamp still permits a sane target, but supplies no interval.
  la.timestamp = 0;
  la.targetTimestamp = test_media_held + 0.016;
  a.drawnWithWindowAt = test_media_held - 0.050;
  a.wantFrame = YES;
  [a tick:la];
  CHECK(!a.wantFrame && pw_time[3] == la.targetTimestamp * 1000.0);

  // The resize starts late in one refresh. Two milliseconds later the next refresh
  // must advance the animation, even though less than a full period has elapsed.
  la.targetTimestamp = 70002;
  la.timestamp = la.targetTimestamp - 1.0 / 60;
  test_media_held = la.targetTimestamp - 0.001;
  [a drawWithWindow];
  CHECK(pw_time[3] == la.targetTimestamp * 1000.0);
  la.timestamp = la.targetTimestamp;
  la.targetTimestamp += 1.0 / 60;
  test_media_held = la.timestamp + 0.001;
  a.wantFrame = YES;
  [a tick:la];
  CHECK(!a.wantFrame && pw_time[3] == la.targetTimestamp * 1000.0);

  // A size change already drawn for this target leaves the link's request for the next.
  [a drawWithWindow];
  a.wantFrame = YES;
  before = pw_frames[3];
  [a tick:la];
  CHECK(a.wantFrame && pw_frames[3] == before);
  la.timestamp = la.targetTimestamp;
  la.targetTimestamp += 1.0 / 60;
  test_media_held = la.timestamp + 0.001;
  a.imeOwed = YES;
  [a frameBeforeKey];
  CHECK(pw_frames[3] == before + 1 && pw_time[3] == la.targetTimestamp * 1000.0);

  // A paused link has an expired prediction. Only its tick covering the resize is consumed.
  test_media_held = la.targetTimestamp + 0.002;
  [a drawWithWindow];
  CHECK(a.drawnWithWindowTarget == 0 && a.drawnWithWindowAt == test_media_held);
  la.timestamp = la.targetTimestamp;
  la.targetTimestamp += 1.0 / 60;
  a.wantFrame = YES;
  before = pw_frames[3];
  [a tick:la];
  CHECK(a.wantFrame && pw_frames[3] == before);
  test_media_held = la.timestamp = la.targetTimestamp;
  la.targetTimestamp += 1.0 / 60;
  [a tick:la];
  CHECK(!a.wantFrame && pw_frames[3] == before + 1 && pw_time[3] == la.targetTimestamp * 1000.0);

  // 8. Two windows on displays at different rates (120 Hz beside 59.94 Hz), their ticks coming in turn: each window's
  // frames drawn for its own display's targets, never held to the other's later one (a 120 Hz window's frames 8.33 ms
  // apart, none of them put on to the 60 Hz window's target); a window moved from a 60 Hz display to a 120 Hz one
  // never draws for a time before one it drew for.
  pw_hz[3] = pw_hz[4] = 0;
  wake_met();
  a.cachedScreenMaxHz = 120;
  b.cachedScreenMaxHz = 60;
  {
    double fast = 1.0 / 120.0, slow = 1.0 / 59.94, base = 80000.0;
    int ai = 0, bi = 0, a_clamped = 0, b_clamped = 0;
    double prev_a = -1, prev_b = -1;
    for (int k = 0; k < 36; k++) {
      double ta = base + ai * fast, tb = base + 0.004 + bi * slow;
      if (ta <= tb) {
        test_media_held = la.timestamp = ta;
        la.targetTimestamp = ta + fast;
        la.paused = NO;
        a.wantFrame = YES;
        [a tick:la];
        if (pw_time[3] != la.targetTimestamp * 1000.0) a_clamped++;
        if (prev_a >= 0) CHECK(fabs(pw_time[3] - prev_a - fast * 1000.0) < 1e-5);
        prev_a = pw_time[3];
        ai++;
      } else {
        test_media_held = lb.timestamp = tb;
        lb.targetTimestamp = tb + slow;
        lb.paused = NO;
        b.wantFrame = YES;
        [b tick:lb];
        if (pw_time[4] != lb.targetTimestamp * 1000.0) b_clamped++;
        if (prev_b >= 0) CHECK(fabs(pw_time[4] - prev_b - slow * 1000.0) < 1e-5);
        prev_b = pw_time[4];
        bi++;
      }
    }
    printf("two rates: 120 Hz frames %d (held back %d), 59.94 Hz frames %d (held back %d)\n", ai, a_clamped, bi,
           b_clamped);
    CHECK(ai >= 20 && bi >= 10 && a_clamped == 0 && b_clamped == 0);
    // (window 3 moved to the 60 Hz display, two frames of lead, then back to the 120 Hz one: its own time never put back)
    double t60 = base + 1.0;
    test_media_held = la.timestamp = t60;
    la.targetTimestamp = t60 + 2 * slow;
    la.paused = NO;
    a.wantFrame = YES;
    [a tick:la];
    double last = pw_time[3];
    CHECK(last == la.targetTimestamp * 1000.0 && a.drawnFor == last);
    test_media_held = la.timestamp = t60 + fast;
    la.targetTimestamp = la.timestamp + fast;
    la.paused = NO;
    a.wantFrame = YES;
    [a tick:la];
    CHECK(pw_time[3] == last && a.drawnFor == last);
    // (and window 4's own time where it was, never put on by window 3's)
    CHECK(b.drawnFor == prev_b);
  }
  test_media_held = -1;
  wake_met();

  mb_embed_detach(4);
  mb_embed_detach(3);
  wa.releasedWhenClosed = NO;
  wb.releasedWhenClosed = NO;
  [wa close];
  [wb close];
  wake_met();
  win_slots = saved_slots;
  win_slots_reset_mirror();
  win_active = saved_active;
  the_view = saved_view;
  embed_mode = saved_embed;
  asleep_at = saved_asleep;
  screens_asleep = saved_screens;
  mb_cb = saved_mb;
  restore_clock(saved_clock);
}

// The same on the system's own display link, a surface in a window on the screen paced at 20 Hz: one tick a frame, no
// wake timer coming between them (before, the timer was armed two link periods (100 ms) ahead of a 42 ms wait, so it
// came at once after every frame and woke the link again: two wakeups a frame, and early ticks dropped frames). A run
// whose display link never ticks (no screen) is passed by.
static int prl_wid, prl_frames;
static void prl_frame(int32_t wid, double w, double h, double scale, double t) {
  (void)w, (void)h, (void)scale, (void)t;
  if (wid != prl_wid) return;
  prl_frames++;
  mb_host_frames_paced(20.0);
}
static void test_mac_key_down_watchdog_reentry(void) {
  TestClock saved_clock = save_clock();
  mb_callbacks saved_mb = mb_cb;
  int saved_active = win_active;
  MBView *saved_view = the_view;
  BOOL saved_embed = embed_mode;
  BOOL saved_key_active = cur_key_down_active;
  int saved_present_depth = present_now_depth;
  uint64_t saved_asleep = asleep_at;
  int saved_screens = screens_asleep;
  NSMutableDictionary<NSNumber *, MBWinSlot *> *saved_slots = win_slots;
  win_slots = [NSMutableDictionary new];
  win_slots_reset_mirror();
  MBWinSlot *sentinel = [MBWinSlot new];
  sentinel.wid = 0;
  sentinel.embedded = YES;
  sentinel.zoom = 1.0;
  win_slot_set(0, sentinel);
  win_active = 0;
  the_view = nil;
  embed_mode = YES;
  cur_key_down_active = NO;
  present_now_depth = 0;
  asleep_at = 0;
  screens_asleep = 0;
  mb_cb = (mb_callbacks){pw_frame, win_pointer, win_wheel, win_key, win_text};
  memset(pw_frames, 0, sizeof pw_frames);
  memset(pw_hz, 0, sizeof pw_hz);
  wake_met();

  MockStateWindow *wa = nil;
  MBWinSlot *sa = nil;
  MockQuietLink *la = nil;
  MBView *a = pw_surface(5, &wa, &sa, &la);
  test_media_held = 60.0;

  // (a) Overdue frame (0.5s > 0.25s watchdog) during keyDown must draw 0 synchronous frames.
  a.wantFrame = YES;
  a.imeOwed = NO;
  a.linkAskedAt = 59.5;
  cur_key_down_active = YES;
  int before = pw_frames[5];
  [a requestFrame];
  if (pw_frames[5] != before) {
    fprintf(stderr, "FAIL: overdue requestFrame during keyDown drew %d frame(s) synchronously\n",
            pw_frames[5] - before);
    failed = 1;
  }
  wake_view_link(a);
  if (pw_frames[5] != before) {
    fprintf(stderr, "FAIL: overdue wake_view_link during keyDown drew %d frame(s) synchronously\n",
            pw_frames[5] - before);
    failed = 1;
  }

  // (b) After keyDown unwinds, deferred embed recovery draws the overdue frame asynchronously.
  cur_key_down_active = NO;
  CFTimeInterval deadline = CACurrentMediaTime() + 0.5;
  while (pw_frames[5] == before && CACurrentMediaTime() < deadline) {
    [NSRunLoop.mainRunLoop runUntilDate:[NSDate dateWithTimeIntervalSinceNow:0.01]];
  }
  CHECK(pw_frames[5] == before + 1);

  // (c) Embed 100ms dispatch_after fallback firing during keyDown must defer, not draw synchronously.
  // Replace the link rebound by step (b) with a quiet mock so only the 100ms fallback can draw.
  [a.link invalidate];
  MockQuietLink *lc = [MockQuietLink new];
  lc.paused = YES;
  a.link = lc;
  a.wantFrame = NO;
  a.linkAskedAt = 0;
  before = pw_frames[5];
  [a requestFrame];
  cur_key_down_active = YES;
  [NSRunLoop.mainRunLoop runUntilDate:[NSDate dateWithTimeIntervalSinceNow:0.15]];
  if (pw_frames[5] != before) {
    fprintf(stderr, "FAIL: embed 100ms fallback during keyDown drew %d frame(s) synchronously\n",
            pw_frames[5] - before);
    failed = 1;
  }
  CHECK(a.wantFrame);
  cur_key_down_active = NO;
  deadline = CACurrentMediaTime() + 0.5;
  while (pw_frames[5] == before && CACurrentMediaTime() < deadline) {
    [NSRunLoop.mainRunLoop runUntilDate:[NSDate dateWithTimeIntervalSinceNow:0.01]];
  }
  CHECK(pw_frames[5] == before + 1);

  // (d) Standalone watchdog firing during keyDown must re-arm without drawing synchronously.
  [a.link invalidate];
  MockQuietLink *ld = [MockQuietLink new];
  ld.paused = YES;
  a.link = ld;
  embed_mode = NO;
  the_view = a;
  a.wantFrame = YES;
  a.linkAskedAt = 59.5;
  a.standaloneWatchdogArmed = NO;
  before = pw_frames[5];
  cur_key_down_active = YES;
  arm_standalone_link_watchdog(a, 5.0);
  [NSRunLoop.mainRunLoop runUntilDate:[NSDate dateWithTimeIntervalSinceNow:0.04]];
  if (pw_frames[5] != before) {
    fprintf(stderr, "FAIL: standalone watchdog during keyDown drew %d frame(s) synchronously\n",
            pw_frames[5] - before);
    failed = 1;
  }
  CHECK(a.standaloneWatchdogArmed);
  cur_key_down_active = NO;

  // (e) imeOwed == YES keeps frameBeforeKey drawing 1 synchronous frame before cur_key_down_active.
  embed_mode = YES;
  the_view = nil;
  a.wantFrame = YES;
  a.imeOwed = YES;
  a.linkAskedAt = 59.9;
  before = pw_frames[5];
  [a frameBeforeKey];
  CHECK(pw_frames[5] == before + 1);

  // (f) wake_view_link must not synchronously call requestFrame inside present_now_depth > 0.
  a.wantFrame = YES;
  a.imeOwed = NO;
  a.linkAskedAt = 59.5;
  before = pw_frames[5];
  present_now_depth = 1;
  wake_view_link(a);
  if (pw_frames[5] != before) {
    fprintf(stderr, "FAIL: overdue wake_view_link during present_now drew %d frame(s) synchronously\n",
            pw_frames[5] - before);
    failed = 1;
  }
  present_now_depth = 0;

  // Tear down synthetic view before restoring win_slots so delayed watchdogs are no-ops.
  a.wantFrame = NO;
  a.linkAskedAt = 0;
  [a.link invalidate];
  a.link = nil;
  wa.releasedWhenClosed = NO;
  [wa close];
  win_slots = saved_slots;
  win_slots_reset_mirror();
  win_active = saved_active;
  the_view = saved_view;
  embed_mode = saved_embed;
  cur_key_down_active = saved_key_active;
  present_now_depth = saved_present_depth;
  asleep_at = saved_asleep;
  screens_asleep = saved_screens;
  mb_cb = saved_mb;
  restore_clock(saved_clock);
  wake_met();
}

static void test_mac_embed_paced_real_link(void) {
  mb_callbacks saved_mb = mb_cb;
  int saved_active = win_active;
  MBView *saved_view = the_view;
  BOOL saved_embed = embed_mode;
  NSMutableDictionary<NSNumber *, MBWinSlot *> *saved_slots = win_slots;
  win_slots = [NSMutableDictionary new];
  win_slots_reset_mirror();
  MBWinSlot *sentinel = [MBWinSlot new];
  sentinel.wid = 0;
  sentinel.embedded = YES;
  sentinel.zoom = 1.0;
  win_slot_set(0, sentinel);
  win_active = 0;
  the_view = nil;
  embed_mode = YES;
  mb_cb = (mb_callbacks){prl_frame, win_pointer, win_wheel, win_key, win_text};
  wake_met();
  NSWindow *w = [[NSWindow alloc] initWithContentRect:NSMakeRect(40, 40, 200, 160)
                                            styleMask:NSWindowStyleMaskBorderless
                                              backing:NSBackingStoreBuffered
                                                defer:NO];
  w.releasedWhenClosed = NO;
  NSView *parent = [[NSView alloc] initWithFrame:NSMakeRect(0, 0, 200, 160)];
  w.contentView = parent;
  [w orderFrontRegardless];
  int32_t wid = mb_embed_attach_ex((__bridge void *)parent, 0, 0);
  CHECK(wid > 0);
  MBView *v = wid > 0 ? win_slot_of(wid).view : nil;
  prl_wid = wid;
  test_tick_view = (__bridge void *)v;
  test_ticks = 0;
  [v requestFrame];
  pump_until(^BOOL { return NO; }, 0.3);
  if (test_ticks == 0) {
    printf("mac_tray_panel_test: paced real link passed by (no display link ticks)\n");
  } else {
    prl_frames = 0;
    test_ticks = 0;
    int fires0 = test_wake_fires;
    pump_until(^BOOL { return NO; }, 1.0);
    int fires = test_wake_fires - fires0;
    printf("mac_tray_panel_test: paced real link at 20 Hz on a %ld Hz screen: %d frames, %d ticks, %d wake timers in 1 s\n",
           (long)view_screen_max_hz(v), prl_frames, test_ticks, fires);
    // At nice -n 15, concurrent CI builds can leave fewer than 12 frames in this one-second window.
    CHECK(prl_frames >= 8);
    // (ticks drawing no frame, a few: a runner busy with other tests' work (nice'd, as CI runs this) misses a frame
    // now and then; still paced, a 60 Hz link would tick about 60 times)
    CHECK(test_ticks <= prl_frames + 5 && test_ticks <= 28);
    CHECK(fires <= 2);
  }
  test_tick_view = NULL;
  wake_met();
  if (wid > 0) mb_embed_detach(wid);
  [w orderOut:nil];
  [w close];
  // (what the window server says of the window's going (its occlusion, the screens') taken while the run is still
  // this test's, not by the windows of the tests after it)
  pump_until(^BOOL { return NO; }, 0.3);
  win_slots = saved_slots;
  win_slots_reset_mirror();
  win_active = saved_active;
  the_view = saved_view;
  embed_mode = saved_embed;
  mb_cb = saved_mb;
}

// An embedder's own delegate of its window (mb_embed_attach leaves it there): how often it heard of full screen.
@interface HostDelegate : NSObject <NSWindowDelegate>
@property(nonatomic) int heard;
@end
@implementation HostDelegate
- (void)windowWillEnterFullScreen:(NSNotification *)n { self.heard++; }
- (void)windowDidEnterFullScreen:(NSNotification *)n { self.heard++; }
- (void)windowWillExitFullScreen:(NSNotification *)n { self.heard++; }
- (void)windowDidExitFullScreen:(NSNotification *)n { self.heard++; }
@end
static void full_screen_said(NSWindow *w, BOOL out, BOOL there) {
  NSNotificationName in = there ? NSWindowDidEnterFullScreenNotification : NSWindowWillEnterFullScreenNotification;
  NSNotificationName off = there ? NSWindowDidExitFullScreenNotification : NSWindowWillExitFullScreenNotification;
  [NSNotificationCenter.defaultCenter postNotificationName:out ? off : in object:w];
}
static MockStateWindow *hosts_window(id<NSWindowDelegate> delegate) {
  NSRect r = NSMakeRect(0, 0, 480, 180);
  MockStateWindow *w = [[MockStateWindow alloc] initWithContentRect:r
                                                          styleMask:NSWindowStyleMaskBorderless
                                                            backing:NSBackingStoreBuffered
                                                              defer:NO];
  w.releasedWhenClosed = NO;
  w.mockVisible = YES;
  w.contentView = [[NSView alloc] initWithFrame:r];
  w.delegate = delegate;
  return w;
}
// (a canvas as an embedder puts it into its window, in a view of its own that it gives a size, drawn once)
static MBView *hosts_canvas(NSWindow *w) {
  NSView *parent = [[NSView alloc] initWithFrame:NSMakeRect(0, 0, 240, 160)];
  [w.contentView addSubview:parent];
  int32_t wid = mb_embed_attach((__bridge void *)parent, 0);
  MBView *v = (__bridge MBView *)mb_embed_view(wid);
  CHECK(wid > 0 && v.window == w);
  [v drawFrame];
  return v;
}
static NSView *hosts_parent(MBView *v) { return embed_mode ? v.superview.superview : v; }
// Whether canvas `v`, given the size `w` x `h`, has one frame of it at once, or none, only asked for.
static BOOL sized_drawn(MBView *v, double w, double h) {
  int before = pw_frames[v.wid];
  [hosts_parent(v) setFrameSize:NSMakeSize(w, h)];
  return pw_frames[v.wid] == before + 1 && !v.wantFrame && NSEqualSizes(pw_size[v.wid], NSMakeSize(w, h));
}
static BOOL sized_asked(MBView *v, double w, double h) {
  int before = pw_frames[v.wid];
  [hosts_parent(v) setFrameSize:NSMakeSize(w, h)];
  return pw_frames[v.wid] == before && v.wantFrame && !v.link.paused && NSEqualSizes(v.frame.size, NSMakeSize(w, h));
}
// Canvas `v`'s link, silent but for the ticks a test gives it.
static MockQuietLink *quiet_link(MBView *v) {
  [v.link invalidate];
  MockQuietLink *l = [MockQuietLink new];
  v.link = l;
  return l;
}
// Window `w` out of sight or back in it, as the system says each: covered whole (`how` 0), minimized (1), ordered out
// (2); the displays asleep (3) or the Mac (4), which is every window's.
static void unseen_said(MockStateWindow *w, int how, BOOL unseen) {
  NSNotificationCenter *told = NSNotificationCenter.defaultCenter;
  NSNotificationCenter *mac = NSWorkspace.sharedWorkspace.notificationCenter;
  if (how == 0) {
    w.mockCovered = unseen;
    [told postNotificationName:NSWindowDidChangeOcclusionStateNotification object:w];
  } else if (how == 1) {
    w.mockMini = unseen;
    [told postNotificationName:unseen ? NSWindowDidMiniaturizeNotification : NSWindowDidDeminiaturizeNotification
                        object:w];
  } else if (how == 2) {
    [w willChangeValueForKey:@"visible"];
    w.mockVisible = !unseen;
    [w didChangeValueForKey:@"visible"];
  } else if (how == 3) {
    [mac postNotificationName:unseen ? NSWorkspaceScreensDidSleepNotification : NSWorkspaceScreensDidWakeNotification
                       object:nil];
  } else {
    [mac postNotificationName:unseen ? NSWorkspaceWillSleepNotification : NSWorkspaceDidWakeNotification object:nil];
  }
}
static int timer_did(MBView *v, const char *what) {
  return (int)[test_timers countForObject:[NSString stringWithFormat:@"%p %s", v.embedFallback, what]];
}
// (a frame as an app has it: another asked for in it, a loop of its own run in it, presented, and its receipt's ticket)
static int unseen_presents[MB_WINS], unseen_asking;
static uint64_t unseen_ticket[MB_WINS];
static BOOL (^unseen_loop)(void);
static void unseen_frame(int32_t wid, double w, double h, double scale, double t) {
  pw_frame(wid, w, h, scale, t);
  if (unseen_asking == wid) {
    unseen_asking = 0;
    [win_slot_of(wid).view requestFrame];
  }
  BOOL (^loop)(void) = unseen_loop;
  unseen_loop = nil;
  if (loop) pump_until(loop, 5.0);
  const int before = render_present_calls;
  mb_host_present(NULL, 0, 0, 0, 0);
  unseen_presents[wid] += render_present_calls - before;
  if (render_present_calls > before) unseen_ticket[wid] = render_last_receipt;
}
// An embedded canvas nobody sees is not drawn by itself, whatever hides it: the frame it waits for is kept, its timer
// stopped at once, never set nor put off meanwhile, and drawn once as it is seen again, though nothing asks for one
// anew. mb_embed_start alone hears of the displays' sleep.
static void test_mac_embed_unseen(id<NSWindowDelegate> host) {
  mb_cb.frame = unseen_frame;
  void (*const no_state)(int32_t) = state_cb;
  const int was_told = told_state;
  const uint64_t was_windows = told_windows;
  enum { N = 5, WAITING = 3, PRESENTED = 4 };
  // The windows of canvases 0 to 2 hidden, each in its way, two others beside them seen; then all of them by the
  // displays' sleep; then by the Mac's, the displays awake a moment after it.
  for (int round = 0; round < 3; round++) {
    const int hid = round ? N : WAITING;
    MockStateWindow *w[N];
    MBView *v[N];
    int drawn[N], shown[N];
    int *const drew = drawn, *const showed = shown;
    MBView *__strong *const each = v;
    void (^count)(void) = ^{
      for (int i = 0; i < N; i++) drew[i] = pw_frames[each[i].wid], showed[i] = unseen_presents[each[i].wid];
    };
    for (int i = 0; i < N; i++) v[i] = hosts_canvas(w[i] = hosts_window(host));
    drain_main_queue();
    for (int i = 0; i < N; i++) {
      [v[i] drawFrame];
      quiet_link(v[i]);
      [v[i] requestFrame];
      // (a tick of its link that draws none: the frame before still waits for its drawable)
      render_present_busy[v[i].wid] = 1;
      [v[i] tick:v[i].link];
      render_present_busy[v[i].wid] = 0;
      CHECK(v[i].wantFrame && v[i].embedFallbackSet);
    }
    count();
    [test_timers removeAllObjects];
    state_cb_calls = 0;
    told_state = -1;
    state_cb = round ? count_state : no_state;
    (void)drain_system_posts();
    if (round) test_display_on = NO;
    if (round == 2) unseen_said(nil, 4, YES);
    if (round) unseen_said(nil, 3, YES);
    else for (int i = 0; i < hid; i++) unseen_said(w[i], i, YES);
    for (int i = 0; i < hid; i++)
      CHECK(v[i].wantFrame && !v[i].embedFallbackSet && timer_did(v[i], "stopped") == 1);
    CHECK(!round || (state_cb_calls == 1 && state_cb_last == 0));

    // Asked for again and again, a tick come for it all the same, a key held down, a loop run inside another canvas's
    // present for longer than the timer of the one that waits beside it.
    for (int i = 0; i < 6; i++) mb_host_request_frame();
    for (int i = 0; i < hid; i++) [v[i] tick:v[i].link];
    if (round) {
      cur_key_down_active = YES;
      CHECK(mb_embed_present_now(v[PRESENTED].wid) == 0);
      pump_until(^BOOL { return NO; }, 0.12);
      cur_key_down_active = NO;
    } else {
      unseen_loop = ^BOOL { return timer_did(each[WAITING], "put off") > 1; };
      CHECK(mb_embed_present_now(v[PRESENTED].wid) == 1);
      CHECK(timer_did(v[WAITING], "put off") > 1 && pw_frames[v[WAITING].wid] == drawn[WAITING]);
      pump_until(^BOOL { return !each[WAITING].wantFrame; }, 5.0);
      for (int i = hid; i < N; i++)
        CHECK(pw_frames[v[i].wid] == drawn[i] + 1 && unseen_presents[v[i].wid] == shown[i] + 1);
    }
    for (int i = 0; i < hid; i++) {
      CHECK(v[i].wantFrame && pw_frames[v[i].wid] == drawn[i] && unseen_presents[v[i].wid] == shown[i]);
      CHECK(!timer_did(v[i], "set") && !timer_did(v[i], "put off") && !timer_did(v[i], "come"));
    }
    if (round) {
      // Regression: in embedded mode slot 0 has no NSWindow and the_view is nil. Calling
      // clear_stale_sleep_if_active(nil) (as NSApplicationDidBecomeActiveNotification does),
      // posting DidBecomeActive, or receiving an occlusion update while displays are asleep
      // must keep sleep active without firing state callbacks, timers, or draws.
      CHECK(win_slot_of(0).win == nil && the_view.window == nil);
      clear_stale_sleep_if_active(nil);
      [NSNotificationCenter.defaultCenter postNotificationName:NSApplicationDidBecomeActiveNotification object:NSApp];
      unseen_said(w[0], 0, NO);
      CHECK(displays_off() && state_cb_calls == 1);
      CHECK(!v[0].embedSeenFrame);
      for (int i = 0; i < N; i++) {
        CHECK(v[i].wantFrame && !v[i].embedFallbackSet && pw_frames[v[i].wid] == drawn[i] &&
              unseen_presents[v[i].wid] == shown[i]);
        CHECK(!timer_did(v[i], "set") && !timer_did(v[i], "put off") && !timer_did(v[i], "come"));
      }
    }

    // What its host has drawn there and then is, covered or ordered out, a frame asked for in it left waiting; what
    // comes from outside is built, nothing presented.
    for (int i = 0; i < hid && !round; i++) {
      const int32_t wid = unseen_asking = v[i].wid;
      const int can = i != 1;
      CHECK(mb_embed_present_now(wid) == can && unseen_presents[wid] == shown[i] + can && v[i].wantFrame);
      unseen_asking = 0;
      mb_host_outside_frame_in(wid);
      pump_until(^BOOL { return pw_frames[wid] > drew[i] + can; }, 5.0);
      CHECK(pw_frames[wid] == drawn[i] + can + 1 && unseen_presents[wid] == shown[i] + can);
      [v[i] requestFrame];
      CHECK(!v[i].embedFallbackSet && !timer_did(v[i], "set"));
    }
    for (int i = hid; i < N; i++) [v[i] drawFrame];

    // Seen again: one frame each, asked of its link as well, the app told once, each window's drawing given back once.
    for (int i = 0; i < N; i++) quiet_link(v[i]).paused = i < hid;
    count();
    if (round == 2) {
      unseen_said(nil, 4, NO);
      CHECK(displays_off() && state_cb_calls == 1);
      for (int i = 0; i < N; i++) CHECK(v[i].wantFrame && !v[i].embedFallbackSet && pw_frames[v[i].wid] == drawn[i]);
    }
    const unsigned trims = trims_by_window[v[0].wid];
    if (round == 2) watch_displays();
    if (round) test_display_on = YES;
    if (round) unseen_said(nil, 3, NO);
    else for (int i = 0; i < hid; i++) unseen_said(w[i], i, NO);
    CHECK(trims_by_window[v[0].wid] == trims + (round > 0) && !displays_off());
    CHECK(!round || (state_cb_calls == 2 && (state_cb_last & 1)));
    // (nor told how long it was away: its host's to say)
    for (NSDictionary *post in drain_system_posts()) CHECK(!post[@"shown"]);
    for (int i = 0; i < hid; i++) CHECK(v[i].embedFallbackSet);
    if (round) [v[0] tick:v[0].link];
    pump_until(^BOOL {
      for (int i = 0; i < hid; i++)
        if (each[i].wantFrame) return NO;
      return YES;
    }, 5.0);
    pump_until(^BOOL { return NO; }, 0.12);
    for (int i = 0; i < N; i++) {
      CHECK(pw_frames[v[i].wid] == drawn[i] + (i < hid) && unseen_presents[v[i].wid] == shown[i] + (i < hid));
      CHECK(!v[i].wantFrame && !v[i].embedFallbackSet && (round || !v[i].link.paused));
    }
    state_cb = no_state;

    // Each step that may hide a canvas or show it goes by what is so then, whatever was said of it before: what the app
    // is told, the links stopped and made again, its host moving it into another window. The displays' waking never
    // said, they are awake as a canvas is looked at again, if the system has them so.
    if (round == 1) {
      MBView *a = v[0];
      [a requestFrame];
      w[0].mockMini = YES;
      tell_state();
      CHECK(a.wantFrame && !a.embedFallbackSet);
      w[0].mockMini = NO;
      tell_state();
      CHECK(a.embedFallbackSet);
      screens_asleep = 1;
      pause_all_links();
      CHECK(a.wantFrame && !a.embedFallbackSet);
      screens_asleep = 0;
      rebind_all_links();
      CHECK(a.embedFallbackSet);
      NSView *const put = hosts_parent(a);
      for (int by = 0; by < 12; by++) {
        // (looked at: its window covered and seen again (0), what was said of it forgotten between (1); ordered in and
        // said seen (2); the canvas pressed (3); put into its window again just before that is said seen (4), or into
        // another, none left in the one it is said of (5))
        const int way = by / 2;
        test_display_on = !(by & 1);
        unseen_said(nil, 3, YES);
        unseen_said(w[0], 0, NO);  // (as it was: nothing new)
        if (way == 2) unseen_said(w[0], 2, YES), w[0].mockCovered = YES, unseen_said(w[0], 2, NO);
        else if (way != 3) unseen_said(w[0], 0, YES);
        if (way == 1) mac_invalidate_all_occ_caches();
        if (way > 3) {
          w[0].mockCovered = NO;
          [put removeFromSuperview];
          [w[way - 4].contentView addSubview:put];
        }
        CHECK(a.wantFrame && !a.embedFallbackSet && displays_off());
        if (way == 3) clear_stale_sleep_if_active(w[0]);
        else unseen_said(w[0], 0, NO);
        CHECK(a.wantFrame && a.embedFallbackSet == test_display_on && displays_off() != test_display_on);
        if (way == 5) [w[0].contentView addSubview:put];
      }
      test_display_on = YES;
      unseen_said(nil, 3, NO);
      w[1].mockMini = YES;
      [w[1].contentView addSubview:put];
      CHECK(a.wantFrame && !a.embedFallbackSet);
      [w[2].contentView addSubview:put];
      CHECK(a.wantFrame && a.embedFallbackSet);
    }
    for (int i = 0; i < N; i++) {
      mb_embed_detach(v[i].wid);
      [w[i] close];
    }
  }

  // Of a window just ordered in nothing is said yet, which reads as covered: the canvas in it is seen till it is said
  // (0), a second at most (1). One whose view alone is hidden in its window, or its host's view with it, is drawn as
  // ever (2).
  MockStateWindow *w[3];
  MBView *v[3];
  int drawn[3];
  // Hold cur_key_down_active across setup so v[1]'s 100 ms embedFallback timer cannot fire
  // during drain_main_queue() on a saturated runner before test_media_held advances past occWordBy.
  cur_key_down_active = YES;
  for (int i = 0; i < 3; i++) {
    v[i] = hosts_canvas(w[i] = hosts_window(host));
    if (i < 2) {
      unseen_said(w[i], 2, YES);
      w[i].mockCovered = YES;
      unseen_said(w[i], 2, NO);
      [window_words objectForKey:w[i]].occWordBy += 0.001;  // (the second by the test's clock alone)
    } else {
      hosts_parent(v[i]).hidden = YES;
    }
    drain_main_queue();
    [v[i] drawFrame];
    quiet_link(v[i]);
    [v[i] requestFrame];
    CHECK(v[i].embedFallbackSet);
    drawn[i] = pw_frames[v[i].wid];
  }
  [v[0] tick:v[0].link];
  CHECK(!v[0].wantFrame && pw_frames[v[0].wid] == drawn[0] + 1);
  [v[0] requestFrame];
  CHECK(v[0].embedFallbackSet);
  unseen_said(w[0], 0, YES);
  CHECK(v[0].wantFrame && !v[0].embedFallbackSet);
  drain_main_queue();  // (what is told of that window over with: nothing but its own timer goes by the next one)
  // (the second over while its timer runs, a key held down, its link overdue: neither its timer nor the link's recovery
  // waits for the key to be let go)
  MBView *late = v[1], *hidden = v[2];
  late.linkAskedAt = test_media_held - 0.3;
  [late requestFrame];
  test_media_held += 1.01;
  pump_until(^BOOL { return !late.embedFallbackSet; }, 5.0);
  CHECK(late.wantFrame && !late.embedFallbackSet);
  cur_key_down_active = NO;
  pump_until(^BOOL { return !hidden.wantFrame; }, 5.0);
  pump_until(^BOOL { return NO; }, 0.05);
  CHECK(pw_frames[late.wid] == drawn[1]);
  CHECK(!hidden.wantFrame && pw_frames[hidden.wid] == drawn[2] + 1 && pw_frames[v[0].wid] == drawn[0] + 1);
  for (int i = 0; i < 3; i++) {
    mb_embed_detach(v[i].wid);
    [w[i] close];
  }
  // Regression: when an occluded embedded canvas already wants a frame and is uncovered, a display-link tick running
  // before the queued embedSeenSoon block draws the single frame and consumes embedSeenFrame so embedSeenSoon does not
  // request a second frame. With wantFrame == NO, uncover still draws one frame via embedSeenSoon; uncover immediately
  // followed by occlusion in the same turn draws none.
  {
    // Keep a visible sibling window so window_seen stays 1 and tell_state() does not call mb_host_request_frame()
    // on a 0 -> 1 transition; this isolates the embedSeenFrame set/consume/clear contract in (b), (c1), and (c2).
    MockStateWindow *rw_seen = hosts_window(host);
    MBView *rv_seen = hosts_canvas(rw_seen);
    MockStateWindow *rw = hosts_window(host);
    MBView *rv = hosts_canvas(rw);
    drain_main_queue();
    quiet_link(rv_seen);
    quiet_link(rv);
    // (b) Occluded with wantFrame == YES, uncovered, link ticks before embedSeenSoon drains.
    unseen_said(rw, 0, YES);
    drain_main_queue();
    [rv requestFrame];
    CHECK(rv.wantFrame && !rv.embedFallbackSet);
    int rdrawn = pw_frames[rv.wid], rshown = unseen_presents[rv.wid];
    unseen_said(rw, 0, NO);
    [rv tick:rv.link];
    CHECK(!rv.wantFrame && !rv.embedSeenFrame && pw_frames[rv.wid] == rdrawn + 1 &&
          unseen_presents[rv.wid] == rshown + 1);
    drain_main_queue();
    pump_until(^BOOL { return NO; }, 0.12);
    CHECK(!rv.wantFrame && pw_frames[rv.wid] == rdrawn + 1 && unseen_presents[rv.wid] == rshown + 1);
    // (c1) Occluded with wantFrame == NO, uncovered -> embedSeenSoon draws 1 frame.
    unseen_said(rw, 0, YES);
    drain_main_queue();
    CHECK(!rv.wantFrame);
    rdrawn = pw_frames[rv.wid], rshown = unseen_presents[rv.wid];
    unseen_said(rw, 0, NO);
    drain_main_queue();
    pump_until(^BOOL { return !rv.wantFrame; }, 5.0);
    pump_until(^BOOL { return NO; }, 0.12);
    CHECK(!rv.wantFrame && pw_frames[rv.wid] == rdrawn + 1 && unseen_presents[rv.wid] == rshown + 1);
    // (c2) Occluded with wantFrame == NO, uncovered then re-occluded in the same turn -> 0 frames.
    unseen_said(rw, 0, YES);
    drain_main_queue();
    CHECK(!rv.wantFrame);
    rdrawn = pw_frames[rv.wid], rshown = unseen_presents[rv.wid];
    unseen_said(rw, 0, NO);
    unseen_said(rw, 0, YES);
    CHECK(!rv.embedSeenFrame);
    drain_main_queue();
    pump_until(^BOOL { return NO; }, 0.12);
    CHECK(!rv.wantFrame && pw_frames[rv.wid] == rdrawn && unseen_presents[rv.wid] == rshown);
    // (c3) Covered window still inside the occWordBy grace period queues embedSeenFrame = YES; when the grace expires
    //      before embedSeenSoon drains, window_is_seen(v.window) is NO so embedSeenSoon must not call requestFrame.
    double saved_held = test_media_held;
    [rv drawFrame];
    quiet_link(rv);
    CHECK(!rv.wantFrame);
    rdrawn = pw_frames[rv.wid], rshown = unseen_presents[rv.wid];
    unseen_said(rw, 2, YES);
    rw.mockCovered = YES;
    unseen_said(rw, 2, NO);
    [window_words objectForKey:rw].occWordBy += 0.001;
    CHECK(rv.embedSeenFrame && !rv.wantFrame);
    test_media_held += 1.01;
    drain_main_queue();
    CHECK(!rv.embedSeenFrame && !rv.wantFrame);
    pump_until(^BOOL { return NO; }, 0.12);
    CHECK(!rv.wantFrame && pw_frames[rv.wid] == rdrawn && unseen_presents[rv.wid] == rshown);
    test_media_held = saved_held;
    mb_embed_detach(rv.wid);
    [rw close];
    mb_embed_detach(rv_seen.wid);
    [rw_seen close];
  }
  test_display_on = YES;
  told_state = was_told;
  told_windows = was_windows;
  mb_cb.frame = pw_frame;
}

// (a canvas put into a window, nothing of it drawn by the test, in a view of the host's own)
static MBView *hosts_new_canvas(NSWindow *w) {
  NSView *parent = [[NSView alloc] initWithFrame:NSMakeRect(0, 0, 240, 160)];
  [w.contentView addSubview:parent];
  return (__bridge MBView *)mb_embed_view(mb_embed_attach((__bridge void *)parent, 0));
}
static BOOL told_seen(MBView *v) { return (told_windows >> (2 * v.wid) & 1) != 0; }
// What the window server says of a window holds for every canvas in it, whenever each was put there. In a window that
// is covered, as it said (`how` 0), as it said nothing for a second (1), or as it said while no canvas was in it (2), a
// canvas taken out and put in again, once and over and over, and one attached then are out of sight with the one that
// stayed: none is drawn or presented, no receipt told, the app told nothing, and what drawing holds given back in its
// time. Seen again, each has its one frame.
static void test_mac_embed_window_word(id<NSWindowDelegate> host) {
  mb_cb.frame = unseen_frame;
  void (*const no_state)(int32_t) = state_cb;
  const int was_told = told_state;
  const uint64_t was_windows = told_windows;
  enum { STAYS, MOVED, ADDED, N };
  state_cb = count_state;
  for (int how = 0; how < 3; how++) {
    MockStateWindow *w = hosts_window(host);
    MBView *v[N] = {hosts_canvas(w), hosts_canvas(w)};
    MBView *__strong *const each = v;
    NSView *const parent[2] = {hosts_parent(v[STAYS]), hosts_parent(v[MOVED])};
    drain_main_queue();
    CHECK(told_seen(v[STAYS]) && told_seen(v[MOVED]));
    for (int i = 0; i < ADDED; i++) quiet_link(v[i]);
    if (how == 0) {
      unseen_said(w, 0, YES);
    } else {
      unseen_said(w, 2, YES);
      w.mockCovered = YES;
      unseen_said(w, 2, NO);
      for (int i = 0; i < ADDED; i++) CHECK(view_window_shown(v[i]));
    }
    if (how == 1) {
      // (over by itself, for both, though nothing else is said or asked, a key held down so that both still wait)
      cur_key_down_active = YES;
      for (int i = 0; i < ADDED; i++) [v[i] requestFrame];
      CHECK(v[STAYS].embedFallbackSet && v[MOVED].embedFallbackSet);
      pump_until(^BOOL { return !each[STAYS].embedFallbackSet && !each[MOVED].embedFallbackSet; }, 5.0);
      cur_key_down_active = NO;
    } else if (how == 2) {
      for (int i = 0; i < ADDED; i++) [parent[i] removeFromSuperview];
      unseen_said(w, 0, YES);
      for (int i = 0; i < ADDED; i++) [w.contentView addSubview:parent[i]];
    }
    uint64_t ticket[N];
    int drawn[N], shown[N];
    int *const showed = shown;
    for (int i = 0; i < ADDED; i++) {
      ticket[i] = mb_embed_request_presented(v[i].wid);
      drawn[i] = pw_frames[v[i].wid];
      shown[i] = unseen_presents[v[i].wid];
    }
    drain_main_queue();
    CHECK(state_cb_last == 0 && !told_windows && hidden_trim_timer);
    dispatch_source_t given_back = hidden_trim_timer;
    state_cb_calls = 0;

    for (int n = 0; n < 7; n++) {
      if (n < 6) {
        [parent[MOVED] removeFromSuperview];
        [w.contentView addSubview:parent[MOVED]];
      } else {
        v[ADDED] = hosts_new_canvas(w);
        ticket[ADDED] = mb_embed_request_presented(v[ADDED].wid);
        drawn[ADDED] = pw_frames[v[ADDED].wid];
        shown[ADDED] = unseen_presents[v[ADDED].wid];
      }
      for (int i = 0; i < (n < 6 ? ADDED : N); i++) {
        CHECK(!view_window_shown(v[i]) && v[i].wantFrame && !v[i].embedFallbackSet);
        [v[i] tick:v[i].link];  // (one come all the same)
      }
      if (n != 1) drain_main_queue();
    }
    pump_until(^BOOL { return NO; }, 0.15);
    for (int i = 0; i < N; i++) {
      // (of the one attached the first frame is built, as of any that is out of sight then, and not presented)
      CHECK(pw_frames[v[i].wid] == drawn[i] + (i == ADDED) && unseen_presents[v[i].wid] == shown[i]);
      CHECK(!view_window_shown(v[i]) && !v[i].embedFallbackSet && !told_seen(v[i]));
    }
    CHECK(!state_cb_calls && hidden_trim_timer == given_back);

    for (int i = 0; i < N; i++) quiet_link(v[i]).paused = YES;
    unseen_said(w, 0, NO);
    for (int i = 0; i < N; i++) CHECK(view_window_shown(v[i]));
    pump_until(^BOOL {
      for (int i = 0; i < N; i++)
        if (unseen_presents[each[i].wid] == showed[i]) return NO;
      return YES;
    }, 5.0);
    pump_until(^BOOL { return NO; }, 0.12);
    for (int i = 0; i < N; i++) {
      CHECK(pw_frames[v[i].wid] == drawn[i] + 1 + (i == ADDED) && unseen_presents[v[i].wid] == shown[i] + 1);
      CHECK(ticket[i] && unseen_ticket[v[i].wid] == ticket[i] && told_seen(v[i]));
    }
    CHECK(state_cb_calls == 1 && (state_cb_last & 1) && !hidden_trim_timer);
    for (int i = 0; i < N; i++) mb_embed_detach(v[i].wid);
    [w close];
  }

  // A window that comes to the screen again is waited for anew: one second for every canvas in it, not more for one put
  // in later, and nothing for one in the covered window beside it.
  MockStateWindow *w = hosts_window(host), *beside = hosts_window(host);
  MBView *a = hosts_canvas(w), *b = hosts_canvas(w), *c = hosts_canvas(beside);
  unseen_said(beside, 0, YES);
  unseen_said(w, 0, YES);
  CHECK(!view_window_shown(a) && !view_window_shown(b) && !view_window_shown(c));
  unseen_said(w, 2, YES);
  test_media_held += 5;
  const double from = test_media_held;
  unseen_said(w, 2, NO);
  CHECK(view_window_shown(a) && view_window_shown(b) && !view_window_shown(c));
  test_media_held = from + 0.6;
  [beside.contentView addSubview:hosts_parent(b)];
  CHECK(view_window_shown(a) && !view_window_shown(b));
  [w.contentView addSubview:hosts_parent(b)];
  MBView *d = hosts_new_canvas(w);
  test_media_held = from + 0.99;
  CHECK(view_window_shown(a) && view_window_shown(b) && view_window_shown(d) && !view_window_shown(c));
  test_media_held = from + 1.01;
  CHECK(!view_window_shown(a) && !view_window_shown(b) && !view_window_shown(d));
  for (MBView *v in @[ a, b, c, d ]) mb_embed_detach(v.wid);
  [w close];
  [beside close];

  // So is one that was hidden while no canvas was in it, as the window server says (0), or closed (1).
  for (int closed = 0; closed < 2; closed++) {
    MockStateWindow *again = hosts_window(host);
    MBView *v = hosts_canvas(again);
    NSView *parent = hosts_parent(v);
    unseen_said(again, 0, YES);
    unseen_said(again, 0, NO);
    [parent removeFromSuperview];
    if (closed) {
      [again close];
    } else {
      again.mockVisible = NO;
      unseen_said(again, 0, YES);
    }
    again.mockVisible = again.mockCovered = YES;
    [again.contentView addSubview:parent];
    CHECK(view_window_shown(v));
    unseen_said(again, 0, YES);
    CHECK(!view_window_shown(v));
    mb_embed_detach(v.wid);
    [again close];
  }
  drain_main_queue();
  state_cb = no_state;
  told_state = was_told;
  told_windows = was_windows;
  mb_cb.frame = pw_frame;
}

// Into full screen and out of it, each window as its own notifications say, whoever its delegate is and however many
// canvases are in it: what is in the window changes its size first, the window itself still as large as it was. A frame
// is asked for, none drawn, nor where the one asked for as the window set out has waited over 0.25 s for a tick
// (`late`: the main thread held up meanwhile, or the link's display gone), the links then made again; the window's own
// change, in the same transaction, is drawn at once: one frame a canvas.
static void test_mac_half_way_to_full_screen(void) {
  TestClock saved_clock = save_clock();
  mb_callbacks saved_mb = mb_cb, saved_app = app_cb;
  int saved_active = win_active;
  MBView *saved_view = the_view;
  BOOL saved_embed = embed_mode;
  double saved_zoom = window_content_zoom;
  uint64_t saved_asleep = asleep_at;
  int saved_screens = screens_asleep;
  id saved_keys = mac_key_up_monitor;
  int saved_seen = window_seen;
  void (*saved_state)(int32_t) = state_cb;
  NSMutableDictionary<NSNumber *, MBWinSlot *> *saved_slots = win_slots;
  state_cb = NULL;
  win_slots = nil;
  win_slots_reset_mirror();
  the_view = nil;
  asleep_at = 0;
  screens_asleep = 0;
  test_media_held = 100;
  memset(pw_hz, 0, sizeof pw_hz);
  wake_met();
  mb_embed_start(pw_frame, NULL, NULL, NULL, NULL);

  HostDelegate *host = [HostDelegate new];
  MBAppDelegate *app = [MBAppDelegate new];
  // An embedder's window with one canvas, with two; the same with the app's delegate; a window of the app's own.
  for (int kind = 0; kind < 4; kind++) {
    const BOOL theirs = kind < 2, own = kind == 3;
    const int n = kind == 1 || kind == 2 ? 2 : 1;
    MockStateWindow *w = nil;
    MBView *v[2] = {nil, nil};
    if (own) {
      MBWinSlot *slot = nil;
      MockQuietLink *link = nil;
      v[0] = pw_surface(5, &w, &slot, &link);
      w.releasedWhenClosed = NO;
      w.delegate = app;
      embed_mode = slot.embedded = NO;
    } else {
      w = hosts_window(theirs ? host : app);
      for (int k = 0; k < n; k++) v[k] = hosts_canvas(w);
    }
    CHECK(w.delegate == (theirs ? (id)host : (id)app));

    for (int i = 0; i < 4; i++) {
      const BOOL out = i & 1, late = i >> 1;
      const NSSize from = w.frame.size, to = NSMakeSize(out ? 480 : 600, out ? 180 : 270);
      const int heard = host.heard;
      const double asked = test_media_held += 1;
      for (int k = 0; k < n; k++) [v[k] requestFrame];
      full_screen_said(w, out, NO);
      test_media_held += late ? 0.251 : 0.249;
      id<MBDisplayLink> link[2] = {v[0].link, v[1].link};
      for (int k = 0; k < n; k++) CHECK(v[k].wantFrame && v[k].linkAskedAt == asked);
      v[0].standaloneWatchdogArmed = NO;
      for (int k = 0; k < n; k++) {
        CHECK(sized_asked(v[k], from.width / n, from.height + 28));
        CHECK((v[k].link != link[k]) == late && v[k].linkAskedAt == (late ? test_media_held : asked));
      }
      CHECK(!own || v[0].standaloneWatchdogArmed);
      [w setFrame:NSMakeRect(0, 0, to.width, to.height) display:NO];
      for (int k = 0; k < n; k++) CHECK(sized_drawn(v[k], to.width / n, to.height));
      full_screen_said(w, out, YES);
      CHECK(host.heard == heard + (theirs ? 2 : 0));
    }

    // Its move over, the window as large as it set out: a size is drawn at once again. It is there (as large as the
    // screen before it went); or it did not go, which its delegate alone hears: an embedder's window is taken to stay
    // as it was after three seconds, the frames asked for till then its link's; or it has closed.
    for (int i = 0; i < 5; i++) {
      const BOOL out = i & 1;
      const int end = i >> 1;
      const double from = test_media_held += 1;
      full_screen_said(w, out, NO);
      for (int k = 0; k < n; k++) CHECK(sized_asked(v[k], 100, 100 + i));
      if (end == 0) {
        full_screen_said(w, out, YES);
      } else if (end == 2) {
        [w close];
        w.mockVisible = YES;
      } else if (theirs) {
        test_media_held = from + 2.9;
        for (int k = 0; k < n; k++) CHECK(sized_asked(v[k], 100, 110 + i));
        [v[0] tick:v[0].link];
        CHECK(!v[0].wantFrame && pw_size[v[0].wid].height == 110 + i);
        test_media_held = from + 3.1;
      } else {
        if (out) [app windowDidFailToExitFullScreen:w];
        else [app windowDidFailToEnterFullScreen:w];
        CHECK(v[0].wantFrame);
        // (the frame asked for, its link not come for over 0.25 s, drawn as the next is asked for)
        test_media_held += 0.251;
        [v[0] requestFrame];
        CHECK(!v[0].wantFrame);
      }
      for (int k = 0; k < n; k++) CHECK(sized_drawn(v[k], 120, 120 + i));
    }

    embed_mode = YES;
    for (int k = 0; k < n; k++) mb_embed_detach(v[k].wid);
    [w close];
  }

  // A window that does not go after all, its links made again on the way for canvas `a` and none of them come since:
  // each canvas in it has its frame all the same, once, as large as it is. Canvas `b` waited for one of its own as they
  // were made again, or for none, its link running for the run's wake alone (`woken`).
  for (int i = 0; i < 8; i++) {
    const BOOL out = i & 1, second = (i >> 1) & 1, woken = i >> 2;
    MockStateWindow *w = hosts_window(host);
    MBView *x = hosts_canvas(w), *y = hosts_canvas(w), *a = second ? y : x, *b = second ? x : y;
    test_media_held += 1;
    [a requestFrame];
    if (woken) mb_host_wake_after(60000);
    else [b requestFrame];
    full_screen_said(w, out, NO);
    test_media_held += 0.251;
    id<MBDisplayLink> was[2] = {a.link, b.link};
    CHECK(sized_asked(a, 230, 170 + i) && sized_asked(b, 231, 170 + i));
    CHECK(a.link != was[0] && b.link != was[1]);
    quiet_link(a);
    quiet_link(b);
    const int before[2] = {pw_frames[a.wid], pw_frames[b.wid]};
    pump_until(^BOOL { return !a.wantFrame && !b.wantFrame; }, 5.0);
    pump_until(^BOOL { return NO; }, 0.15);
    CHECK(pw_frames[a.wid] == before[0] + 1 && NSEqualSizes(pw_size[a.wid], NSMakeSize(230, 170 + i)));
    CHECK(pw_frames[b.wid] == before[1] + 1 && NSEqualSizes(pw_size[b.wid], NSMakeSize(231, 170 + i)));
    wake_met();
    mb_embed_detach(a.wid);
    mb_embed_detach(b.wid);
    [w close];
  }

  // A canvas whose link comes while it waits for a frame and draws none: this refresh's was drawn already, with the
  // window (`why` 0); the one before still waits for its drawable (1), so it does for the run's wake (2); a present is
  // under way (3). Its frame is drawn all the same, once, by the timer set as it began to wait: the link comes no more,
  // or comes again and again like that and never puts it off. Where the link drew it (4) the timer draws none.
  for (int why = 0; why < 5; why++) {
    NSMutableArray<MockStateWindow *> *w = [NSMutableArray new];
    NSMutableArray<MBView *> *v = [NSMutableArray new];
    int before[4];
    void (^tick)(MBView *) = ^(MBView *c) {
      render_present_busy[c.wid] = why == 1 || why == 2;
      present_now_depth += why == 3;
      [c tick:c.link];
      present_now_depth -= why == 3;
      render_present_busy[c.wid] = 0;
    };
    test_media_held += 1;
    for (int i = 0; i < 4; i++) {
      [w addObject:hosts_window(host)];
      [v addObject:hosts_canvas(w[i])];
    }
    for (int i = 0; i < 4; i++) {
      MockQuietLink *l = quiet_link(v[i]);
      l.timestamp = test_media_held;
      l.targetTimestamp = test_media_held + 1 / 60.0;
      CHECK(sized_drawn(v[i], 230, 150 + i) && v[i].drawnWithWindowTarget == l.targetTimestamp);
      before[i] = pw_frames[v[i].wid];
      full_screen_said(w[i], i & 1, NO);
      if (why != 2) CHECK(sized_asked(v[i], 231, 150 + i));
      if (why) l.timestamp += 1 / 60.0, l.targetTimestamp += 1 / 60.0;
    }
    if (why == 2) mb_host_wake_after(1);
    for (int i = 0; i < 4; i++) {
      tick(v[i]);
      CHECK(pw_frames[v[i].wid] == before[i] + (why == 4) && v[i].wantFrame == (why != 4));
    }
    pump_until(^BOOL {
      for (int i = 2; i < 4; i++)
        if (v[i].wantFrame) tick(v[i]);
      return !v[0].wantFrame && !v[1].wantFrame && !v[2].wantFrame && !v[3].wantFrame;
    }, 5.0);
    for (MBView *c in v) CHECK(!c.wantFrame);
    pump_until(^BOOL { return NO; }, 0.15);
    for (int i = 0; i < 4; i++) {
      CHECK(pw_frames[v[i].wid] == before[i] + 1 && NSEqualSizes(pw_size[v[i].wid], v[i].frame.size));
      mb_embed_detach(v[i].wid);
      [w[i] close];
    }
  }

  test_mac_embed_unseen(host);
  test_mac_embed_window_word(host);

  // A canvas goes by the window it is in: one taken out of a window half way there, one brought into it, one made in
  // it, and one made elsewhere under the number of one let go half way.
  MockStateWindow *going = hosts_window(host), *still = hosts_window(host);
  MBView *a = hosts_canvas(going), *b = hosts_canvas(still);
  test_media_held += 1;
  full_screen_said(going, NO, NO);
  CHECK(sized_asked(a, 200, 100) && sized_drawn(b, 200, 100));
  [still.contentView addSubview:hosts_parent(a)];
  [going.contentView addSubview:hosts_parent(b)];
  MBView *c = hosts_canvas(going);
  CHECK(sized_drawn(a, 210, 100) && sized_asked(b, 210, 100) && sized_asked(c, 210, 100));
  const int32_t number = b.wid;
  CHECK(b.embedFallbackSet);
  mb_embed_detach(number);
  CHECK(!b.wantFrame && !b.embedFallbackSet);
  b = hosts_canvas(still);
  CHECK(b.wid == number && sized_drawn(b, 220, 100) && sized_asked(c, 220, 100));
  full_screen_said(going, NO, YES);
  CHECK(sized_drawn(c, 230, 100));
  mb_embed_detach(a.wid);
  mb_embed_detach(b.wid);
  mb_embed_detach(c.wid);
  [going close];
  [still close];

  wake_met();
  if (!saved_keys) {
    [NSEvent removeMonitor:mac_key_up_monitor];
    mac_key_up_monitor = nil;
  }
  win_slots = saved_slots;
  win_slots_reset_mirror();
  win_active = saved_active;
  the_view = saved_view;
  embed_mode = saved_embed;
  window_content_zoom = saved_zoom;
  asleep_at = saved_asleep;
  screens_asleep = saved_screens;
  mb_cb = saved_mb;
  app_cb = saved_app;
  window_seen = saved_seen;
  state_cb = saved_state;
  restore_clock(saved_clock);
}

// Wave 8: the run's one wake timer, moved as a wake is put off frame after frame and come once, for the last; stopped
// by a frame that asks no wake. A frame asked again while the link already runs for it (a wheel's events, 240 a
// second) taken at once, nothing of the window asked; the long way still where anything would change (the screen's
// rate forgotten, a paced rate, the link stopped, the displays asleep, the 0.25 s watchdog). And whether a view's link
// is the macOS 13 timer, kept as the link is set.
static void test_mac_wave8_wake_timer_and_request_fast_path(MBView *v0, MBWinSlot *s0) {
  (void)s0;
  int saved_active = win_active;
  uint64_t saved_asleep = asleep_at;
  int saved_screens = screens_asleep;
  int saved_seen = window_seen;
  double saved_paced = v0.pacedHz;
  BOOL saved_embed = embed_mode;
  MBView *saved_view = the_view;
  mb_frame_fn saved_frame = mb_cb.frame;
  BOOL saved_v0_want = v0.wantFrame;
  asleep_at = 0;
  screens_asleep = 0;
  window_seen = 1;
  embed_mode = NO;
  mb_cb.frame = dummy_frame;
  wake_met();

  NSRect r = NSMakeRect(0, 0, 320, 240);
  MockHzScreen *scr = [MockHzScreen new];
  scr.mockHz = 120;
  MockCountingOccAndScreenWindow *mw =
      [[MockCountingOccAndScreenWindow alloc] initWithContentRect:r
                                                        styleMask:NSWindowStyleMaskTitled
                                                          backing:NSBackingStoreBuffered
                                                            defer:YES];
  mw.mockVisible = YES;
  mw.mockMini = NO;
  mw.mockCovered = NO;
  mw.mockScreen = scr;
  mw.contentView = [[NSView alloc] initWithFrame:r];
  MBView *mv = [[MBView alloc] initWithFrame:r];
  mv.wid = 15;
  [mw.contentView addSubview:mv];
  MBWinSlot *ms = [MBWinSlot new];
  ms.wid = 15;
  ms.win = mw;
  ms.view = mv;
  ms.a11yNodes = [NSMutableDictionary new];
  ms.a11yElements = [NSMutableDictionary new];
  ms.observers = [NSMutableArray new];
  win_slot_set(15, ms);
  win_use(15);
  MockQuietLink *ql = [MockQuietLink new];
  [mv.link invalidate];

  // 1. setLink: keeps linkIsFallback as the link is (MBFallbackDisplayLink or not, none).
  MBFallbackDisplayLink *fb = [[MBFallbackDisplayLink alloc] initWithView:mv target:mv selector:@selector(tick:)];
  mv.link = fb;
  CHECK(mv.link == fb && mv.linkIsFallback == YES);
  mv.link = ql;
  CHECK(mv.link == ql && mv.linkIsFallback == NO);
  mv.link = nil;
  CHECK(mv.linkIsFallback == NO);
  mv.link = fb;
  CHECK(mv.linkIsFallback == YES);
  [fb invalidate];
  mv.link = ql;
  CHECK(mv.linkIsFallback == NO);
  ql.paused = YES;

  // 2. A wake put off 20 times (as a frame asks it later each time): the one timer moved, never one made for each;
  // it comes once, for the last.
  {
    mv.linkAskedAt = 0;
    v0.wantFrame = NO;
    int fires0 = test_wake_fires;
    double base = mb_now_ms() + 80.0 + display_lead_ms, last = base;
    dispatch_source_t timer = NULL;
    for (int i = 0; i < 20; i++) {
      last = base + i * 4.0;
      // (as drawFrameHere does it: the window's own wake, the run's the earliest, armed)
      mv.wakeFor = last;
      wake_for = last;
      wake_arm(last);
      if (i == 0) timer = wake_timer;
      CHECK(timer != NULL && wake_timer == timer && wake_armed_for == last);
    }
    // (the same time again: nothing)
    wake_arm(last);
    CHECK(wake_timer == timer && wake_armed_for == last);
    CHECK(test_wake_fires == fires0);
    CHECK(wait_until(^BOOL { return test_wake_fires > fires0; }, MB_TEST_WAIT_MOST, "the put-off wake's one fire",
                     ^NSString * { return [NSString stringWithFormat:@"wake armed for %.1f", wake_armed_for]; }));
    CHECK(test_wake_fires == fires0 + 1);
    CHECK(test_wake_last_due == last);
    // Allow 2 ms of timer tolerance before the link wake, including presentation lead.
    CHECK(mb_now_ms() >= wake_link_at(last) - 2.0);
    CHECK(wake_armed_for == -1 && wake_timer == timer);
    wake_met();
    CHECK(wake_for == -1 && wake_armed_for == -1 && mv.wakeFor == -1);
  }

  // 3. A frame that asks no wake: the timer stopped as it ends, no wake left armed.
  {
    the_view = mv;
    mb_host_wake_after(5000);
    double at = mv.wakeFor;
    CHECK(at > 0 && wake_for == at && wake_armed_for == at);
    [mv drawFrameHere];
    CHECK(mv.wakeFor == -1 && wake_for == -1 && wake_armed_for == -1);
    // (asked again and let go of by the frame after, as often as that goes: the same timer)
    dispatch_source_t timer = wake_timer;
    for (int i = 0; i < 5; i++) {
      mb_host_wake_after(5000 + i);
      CHECK(wake_armed_for == mv.wakeFor && wake_armed_for > 0);
      [mv drawFrameHere];
      CHECK(wake_armed_for == -1 && wake_timer == timer);
    }
    the_view = saved_view;
    win_use(15);
  }

  // 4. requestFrame asked again while the link already runs for it: taken at once.
  {
    // (the run pumped in 2. may have made every link again since (a display or the Mac woken, a screen changed:
    // rebind_all_links), this view's a real one in place of the quiet one, and said the displays awake or asleep:
    // the quiet link back, held, the displays awake and no wake left, so what follows starts where it says it does)
    if (mv.link != ql) {
      [mv.link invalidate];
      mv.link = ql;
    }
    ql.paused = YES;
    asleep_at = 0;
    screens_asleep = 0;
    wake_met();
    CHECK(mv.link == ql && mv.linkIsFallback == NO);
    mv.pacedHz = 0.0;
    mv.wantFrame = NO;
    mv.linkAskedAt = 0;
    mv.linkAppliedPacedHz = -1.0;
    mv.linkAppliedMaxHz = -1;
    mv.cachedScreenMaxHz = -1;
    TestClock saved_clock = save_clock();
    test_media_held = 1000.0;
    int rs0 = ql.rangeSets;
    [mv requestFrame];
    // (the long way the first time: asked now, the rate applied, the link woken)
    CHECK(mv.wantFrame == YES && ql.isPaused == NO && mv.linkAskedAt == 1000.0);
    CHECK(mv.linkAppliedPacedHz == 0.0 && mv.cachedScreenMaxHz == 120 && mv.linkAppliedMaxHz == 120);
    CHECK(ql.rangeSets == rs0 + 1);
    int occ0 = mw.occStateCalls;
    int hz0 = scr.hzCalls;
    int fc0 = frame_calls;
    test_media_held = 1000.2;
    for (int i = 0; i < 240; i++) [mv requestFrame];
    // (nothing of the window or its screen asked, nothing changed, nothing drawn)
    CHECK(mw.occStateCalls == occ0 && scr.hzCalls == hz0);
    CHECK(mv.wantFrame == YES && ql.isPaused == NO && mv.linkAskedAt == 1000.0 && ql.rangeSets == rs0 + 1);
    CHECK(frame_calls == fc0);

    // (the screen's rate forgotten, a screen changed: the long way, the rate applied anew)
    scr.mockHz = 60;
    mv.cachedScreenMaxHz = -1;
    [mv requestFrame];
    CHECK(mv.cachedScreenMaxHz == 60 && mv.linkAppliedMaxHz == 60 && ql.rangeSets == rs0 + 2);
    CHECK(mv.linkAskedAt == 1000.0 && frame_calls == fc0);
    // (a paced frame's rate: the long way, back to the display's every frame)
    mv.pacedHz = 30.0;
    [mv requestFrame];
    CHECK(mv.pacedHz == 0.0);
    mv.linkAppliedPacedHz = 30.0;
    [mv requestFrame];
    CHECK(mv.linkAppliedPacedHz == 0.0 && ql.rangeSets == rs0 + 3);
    // (the link stopped since, a tick that drew nothing: woken again)
    ql.paused = YES;
    [mv requestFrame];
    CHECK(ql.isPaused == NO && mv.linkAskedAt == 1000.0);
    // (the displays asleep: the link held, the frame kept asked for)
    asleep_at = 1;
    if (sleep_holds_links()) {
      [mv requestFrame];
      CHECK(ql.isPaused == YES && mv.linkAskedAt == 0 && mv.wantFrame == YES);
      asleep_at = 0;
      [mv requestFrame];
      CHECK(ql.isPaused == NO && mv.linkAskedAt == 1000.2);
    }
    asleep_at = 0;
    // (past the wedged-link watchdog's 0.25 s since it was asked: the links made again, the frame drawn now)
    CFTimeInterval asked = mv.linkAskedAt;
    test_media_held = asked + 0.3;
    [mv requestFrame];
    CHECK(frame_calls > fc0);
    CHECK(mv.link != ql && mv.wantFrame == NO && mv.linkAskedAt == 0);
    CHECK(mv.linkIsFallback == [(id)mv.link isKindOfClass:MBFallbackDisplayLink.class]);
    restore_clock(saved_clock);
  }

  [mv.link invalidate];
  mv.link = nil;
  [mv removeFromSuperview];
  win_slot_remove(15);
  wake_met();
  win_use(saved_active);
  the_view = saved_view;
  mb_cb.frame = saved_frame;
  asleep_at = saved_asleep;
  screens_asleep = saved_screens;
  window_seen = saved_seen;
  v0.pacedHz = saved_paced;
  embed_mode = saved_embed;
  v0.wantFrame = saved_v0_want;
  if (saved_v0_want) [v0 requestFrame];
}

// Closed-loop presenting and Low Power Mode on a ProMotion screen (a mock 120 Hz one, whatever this Mac's is):
//   1. the link's range told (60, 120, 120), and (30, 60, 60) in Low Power Mode as its notification comes (the display
//      link woken at the 60 Hz the window server then scans out at), the frames' rate (mb_host_display_hz) 60 with
//      it; requestFrame's fast path never keeps a range told for another power state or screen;
//   2. a tick whose window's presenting is busy (mb_render_present_busy_of) builds no frame: the frame kept asked for,
//      the link running, its watchdog fed, the motion's chain (lastTick) kept, so the next tick builds at once and
//      says it follows; a settled run, a recording and a script build every frame regardless, and a frame drawn with
//      the window's resize (drawWithWindow) never asks.
static MBView *cl_view;
static int cl_frames;
static void cl_frame(int32_t wid, double w, double h, double scale, double t) {
  (void)wid, (void)w, (void)h, (void)scale, (void)t;
  cl_frames++;
  // (a motion going on: each frame asks for the next)
  [cl_view requestFrame];
}
static BOOL cl_range_is(id<MBDisplayLink> l, float lo, float hi, float pref) {
  CAFrameRateRange r = l.preferredFrameRateRange;
  return r.minimum == lo && r.maximum == hi && r.preferred == pref;
}
static void cl_power(int low) {
  test_low_power_mode = low;
  [NSNotificationCenter.defaultCenter postNotificationName:NSProcessInfoPowerStateDidChangeNotification object:nil];
  // (the observer hands the refresh to the main queue: a block queued after it runs after it, however late a loaded
  // machine gets to either; never a fixed wait)
  drain_main_queue();
}
static void cl_tick(MBView *v, MockQuietLink *l, double at) {
  test_media_held = at;
  l.timestamp = at;
  l.targetTimestamp = at + 1.0 / 120.0;
  [v tick:l];
}
static void test_mac_closed_loop_present(MBView *v0, MBWinSlot *s0) {
  (void)s0;
  int saved_active = win_active;
  int saved_frames_drawn = frames_drawn;
  uint64_t saved_asleep = asleep_at;
  int saved_screens = screens_asleep;
  int saved_seen = window_seen;
  BOOL saved_embed = embed_mode;
  MBView *saved_view = the_view;
  mb_frame_fn saved_frame = mb_cb.frame;
  BOOL saved_v0_want = v0.wantFrame;
  int saved_settle = settle;
  const char *saved_record = record_dir, *saved_script = script;
  int saved_record_n = record_n;
  double saved_record_t0 = record_t0;
  BOOL saved_app_wants = app_wants;
  TestClock saved_clock = save_clock();
  asleep_at = 0;
  screens_asleep = 0;
  window_seen = 1;
  embed_mode = NO;
  v0.wantFrame = NO;
  wake_met();
  mac_install_power_state_observer();
  NSRect r = NSMakeRect(0, 0, 320, 240);
  MockHzScreen *scr = [MockHzScreen new];
  scr.mockHz = 120;
  MockCountingOccAndScreenWindow *mw =
      [[MockCountingOccAndScreenWindow alloc] initWithContentRect:r
                                                        styleMask:NSWindowStyleMaskTitled
                                                          backing:NSBackingStoreBuffered
                                                            defer:YES];
  mw.mockVisible = YES;
  mw.mockMini = NO;
  mw.mockCovered = NO;
  mw.mockScreen = scr;
  mw.contentView = [[NSView alloc] initWithFrame:r];
  MBView *mv = [[MBView alloc] initWithFrame:r];
  mv.wid = 16;
  [mw.contentView addSubview:mv];
  MBWinSlot *ms = [MBWinSlot new];
  ms.wid = 16;
  ms.win = mw;
  ms.view = mv;
  ms.a11yNodes = [NSMutableDictionary new];
  ms.a11yElements = [NSMutableDictionary new];
  ms.observers = [NSMutableArray new];
  win_slot_set(16, ms);
  win_use(16);
  [mv.link invalidate];
  MockQuietLink *ql = [MockQuietLink new];
  mv.link = ql;
  ql.paused = YES;
  memset(render_present_busy, 0, sizeof render_present_busy);

  // 1. Low Power Mode on a 120 Hz screen
  {
    test_low_power_mode = 0;
    test_media_held = 3000.0;
    mv.pacedHz = 0.0;
    mv.wantFrame = NO;
    mv.linkAskedAt = 0;
    mv.cachedScreenMaxHz = -1;
    mv.linkAppliedMaxHz = -1;
    int rs0 = ql.rangeSets;
    [mv requestFrame];
    CHECK(cl_range_is(ql, 102.0f, 120.0f, 120.0f) && ql.rangeSets == rs0 + 1);
    CHECK(mv.cachedScreenMaxHz == 120 && mv.cachedRawScreenMaxHz == 120 && mv.cachedLowPower == 0);
    CHECK(mv.linkAppliedMaxHz == 120 && mv.linkAppliedRawMaxHz == 120 && mv.linkAppliedLowPower == 0);
    CHECK(win_active == 16 && mb_host_display_hz() == 120.0);
    // (into Low Power Mode: told at once, the frames' rate 60 with it)
    cl_power(1);
    CHECK(cl_range_is(ql, 30.0f, 60.0f, 60.0f) && ql.rangeSets == rs0 + 2);
    CHECK(mv.cachedScreenMaxHz == 60 && mv.cachedRawScreenMaxHz == 120 && mv.cachedLowPower == 1);
    CHECK(mv.linkAppliedMaxHz == 60 && mv.linkAppliedRawMaxHz == 120 && mv.linkAppliedLowPower == 1);
    CHECK(mb_host_display_hz() == 60.0 && view_screen_max_hz(mv) == 60);
    // (asked again and again meanwhile: the fast path, the range as it is, nothing of the screen asked)
    int hz0 = scr.hzCalls;
    for (int i = 0; i < 20; i++) [mv requestFrame];
    CHECK(ql.rangeSets == rs0 + 2 && scr.hzCalls == hz0);
    // (a range told for another power state than the one kept: never the fast path, told again)
    mv.linkAppliedLowPower = 0;
    [mv requestFrame];
    CHECK(ql.rangeSets == rs0 + 3 && cl_range_is(ql, 30.0f, 60.0f, 60.0f) && mv.linkAppliedLowPower == 1);
    // (the screen 60 Hz in Low Power Mode: the default range; back to 120 Hz, still in it: (30, 60, 60) again, the
    // frames' rate 60 all along)
    scr.mockHz = 60;
    mac_refresh_all_link_rates();
    CHECK(mv.cachedScreenMaxHz == 60 && mv.cachedRawScreenMaxHz == 60);
    CHECK(cl_range_is(ql, CAFrameRateRangeDefault.minimum, CAFrameRateRangeDefault.maximum,
                      CAFrameRateRangeDefault.preferred));
    scr.mockHz = 120;
    mac_refresh_all_link_rates();
    CHECK(mv.cachedScreenMaxHz == 60 && mv.cachedRawScreenMaxHz == 120);
    CHECK(cl_range_is(ql, 30.0f, 60.0f, 60.0f));
    // (out of Low Power Mode: (102, 120, 120) at once, the frames' rate 120)
    cl_power(0);
    CHECK(cl_range_is(ql, 102.0f, 120.0f, 120.0f));
    CHECK(mv.cachedScreenMaxHz == 120 && mv.linkAppliedLowPower == 0 && mb_host_display_hz() == 120.0);
    // (and a 144 Hz screen in Low Power Mode: (30, 60, 60) too)
    scr.mockHz = 144;
    cl_power(1);
    CHECK(cl_range_is(ql, 30.0f, 60.0f, 60.0f) && mb_host_display_hz() == 60.0);
    // (both fixed and VRR 120 / 180 Hz screens lift minimum above 60 Hz without querying refresh intervals, and
    // cross-screen invalidation recomputes the range cleanly)
    int ri0 = scr.refreshIntervalCalls;
    scr.mockHz = 120;
    scr.mockMinRefreshInterval = 1.0 / 120.0;
    scr.mockMaxRefreshInterval = 1.0 / 120.0;
    invalidate_screen_max_hz_for_window(mw);
    CHECK(mv.cachedScreenMaxHz == -1 && mv.cachedRawScreenMaxHz == -1 && mv.cachedLowPower == -1);
    apply_link_rate(mv);
    CHECK(cl_range_is(ql, 30.0f, 60.0f, 60.0f) && mb_host_display_hz() == 60.0);
    int rsFx = ql.rangeSets;
    cl_power(0);
    CHECK(ql.rangeSets == rsFx + 1 && cl_range_is(ql, 102.0f, 120.0f, 120.0f));
    CHECK(mb_host_display_hz() == 120.0 && scr.refreshIntervalCalls == ri0);
    // (fast path skips both Hz and refresh-interval queries when matched)
    int hzFx = scr.hzCalls;
    for (int i = 0; i < 20; i++) [mv requestFrame];
    CHECK(ql.rangeSets == rsFx + 1 && scr.hzCalls == hzFx && scr.refreshIntervalCalls == ri0);
    // (switching to VRR 120 Hz at the same Hz keeps (102, 120, 120) without a redundant range update)
    scr.mockMinRefreshInterval = 1.0 / 120.0;
    scr.mockMaxRefreshInterval = 1.0 / 24.0;
    invalidate_screen_max_hz_for_window(mw);
    CHECK(mv.cachedScreenMaxHz == -1 && mv.cachedRawScreenMaxHz == -1 && mv.cachedLowPower == -1);
    apply_link_rate(mv);
    CHECK(ql.rangeSets == rsFx + 1 && cl_range_is(ql, 102.0f, 120.0f, 120.0f) && scr.refreshIntervalCalls == ri0);
    // (switching to VRR 180 Hz updates to (153, 180, 180), and fixed 180 Hz matches identically)
    scr.mockHz = 180;
    scr.mockMinRefreshInterval = 1.0 / 180.0;
    scr.mockMaxRefreshInterval = 1.0 / 48.0;
    invalidate_screen_max_hz_for_window(mw);
    apply_link_rate(mv);
    CHECK(ql.rangeSets == rsFx + 2 && cl_range_is(ql, 153.0f, 180.0f, 180.0f));
    CHECK(ql.preferredFrameRateRange.minimum > 60.0f && mb_host_display_hz() == 180.0);
    scr.mockMinRefreshInterval = 1.0 / 180.0;
    scr.mockMaxRefreshInterval = 1.0 / 180.0;
    invalidate_screen_max_hz_for_window(mw);
    apply_link_rate(mv);
    CHECK(ql.rangeSets == rsFx + 2 && cl_range_is(ql, 153.0f, 180.0f, 180.0f) && scr.refreshIntervalCalls == ri0);
    scr.mockHz = 120;
    scr.mockMinRefreshInterval = 0.0;
    scr.mockMaxRefreshInterval = 0.0;
    test_low_power_mode = -1;
  }

  // 2. Closed-loop presenting
  {
    test_low_power_mode = 0;
    double saved_mode_hz = test_display_mode_hz;
    test_display_mode_hz = 120.0;
    mv.cachedScreenMaxHz = -1;
    mv.cachedDisplayModeHz = -1.0;
    cl_view = mv;
    mb_cb.frame = cl_frame;
    cl_frames = 0;
    settle = 0;
    record_dir = NULL;
    script = NULL;
    mv.drawnWithWindowTarget = 0;
    mv.drawnWithWindowAt = 0;
    mv.drawnFor = -1;
    mv.lastTick = -1.0;
    mv.wantFrame = YES;
    ql.paused = NO;
    double t = 4000.0, step = 1.0 / 120.0;
    // (busy nowhere: built, the first of a motion)
    cl_tick(mv, ql, t);
    CHECK(cl_frames == 1 && render_frame_motion_last_wid == 16 && render_frame_motion_last_follows == 0);
    CHECK(render_frame_last_link.vsync_s == t && render_frame_last_link.target_s == t + step &&
          render_frame_last_link.mode_hz == 120);
    CHECK(mv.wantFrame == YES && mv.lastTick >= 0 && !ql.isPaused);
    // (another window's presenting busy: this one's built all the same)
    render_present_busy[3] = 1;
    t += step;
    cl_tick(mv, ql, t);
    CHECK(cl_frames == 2 && render_frame_motion_last_follows == 1);
    render_present_busy[3] = 0;
    // (its own busy: nothing built, the frame kept asked for, the link running, its watchdog fed, the chain kept)
    render_present_busy[16] = 1;
    int motion0 = render_frame_motion_calls, busy0 = render_present_busy_calls, drawn0 = frames_drawn;
    double chain = mv.lastTick;
    t += step;
    cl_tick(mv, ql, t);
    CHECK(cl_frames == 2 && render_frame_motion_calls == motion0 && frames_drawn == drawn0);
    CHECK(render_present_busy_calls == busy0 + 1);
    CHECK(mv.wantFrame == YES && !ql.isPaused && mv.linkAskedAt == t && mv.lastTick == chain);
    // (still busy a refresh on: none again)
    t += step;
    cl_tick(mv, ql, t);
    CHECK(cl_frames == 2 && mv.linkAskedAt == t && mv.lastTick == chain && !ql.isPaused);
    // (its frame drawn: the next tick builds at once, the motion's next, its lateness counted over the refreshes held)
    render_present_busy[16] = 0;
    t += step;
    cl_tick(mv, ql, t);
    CHECK(cl_frames == 3 && render_frame_motion_calls == motion0 + 1 && render_frame_motion_last_follows == 1);
    CHECK(render_frame_last_link.vsync_s == t && render_frame_last_link.target_s == t + step);
    CHECK(frames_drawn == drawn0 + 1 && mv.wantFrame == YES && mv.lastTick >= 0);
    // (a settled run, a recording, a script: each builds its frame busy or not, never asking)
    render_present_busy[16] = 1;
    for (int k = 0; k < 3; k++) {
      if (k == 0) settle = 1;
      if (k == 1) {
        record_dir = "/nonexistent-closed-loop-record";
        record_t0 = t * 1000.0;  // (its clock begun: nothing said of it)
      }
      if (k == 2) script = "closed-loop-none";
      int f0 = cl_frames;
      busy0 = render_present_busy_calls;
      mv.wantFrame = YES;
      ql.paused = NO;
      t += step;
      cl_tick(mv, ql, t);
      CHECK(cl_frames == f0 + 1 && render_present_busy_calls == busy0);
      // (what a settled run's frame asks goes to its pump: nothing of it left for the runs after)
      app_wants = NO;
      settle = 0;
      record_dir = NULL;
      script = NULL;
    }
    // (a frame drawn with the window's resize: drawn at once, never asking)
    {
      int f0 = cl_frames;
      busy0 = render_present_busy_calls;
      t += step;
      test_media_held = t;
      [mv drawWithWindow];
      CHECK(cl_frames == f0 + 1 && render_present_busy_calls == busy0);
    }
    render_present_busy[16] = 0;
    cl_view = nil;
    test_low_power_mode = -1;
    test_display_mode_hz = saved_mode_hz;
  }

  // 3. Display mode Hz telemetry, caching, clamping, and zero scheduling impact
  {
    double saved_mode_hz = test_display_mode_hz;
    test_low_power_mode = 0;
    // Detached view does not populate cachedDisplayModeHz.
    MBView *detached = [[MBView alloc] initWithFrame:NSMakeRect(0, 0, 100, 100)];
    CHECK(detached.cachedDisplayModeHz == -1.0);
    test_display_mode_hz = 60.0;
    int dm0 = test_display_mode_hz_calls;
    CHECK(view_display_mode_hz(detached) == 60.0 && test_display_mode_hz_calls == dm0 + 1);
    CHECK(detached.cachedDisplayModeHz == -1.0);
    CHECK(view_display_mode_hz(nil) == 0.0);

    // Attached view caches once and serves hits without re-querying.
    mv.cachedDisplayModeHz = -1.0;
    test_display_mode_hz = 60.0;
    dm0 = test_display_mode_hz_calls;
    CHECK(view_display_mode_hz(mv) == 60.0 && test_display_mode_hz_calls == dm0 + 1);
    CHECK(mv.cachedDisplayModeHz == 60.0);
    for (int i = 0; i < 20; i++) {
      CHECK(view_display_mode_hz(mv) == 60.0);
    }
    CHECK(test_display_mode_hz_calls == dm0 + 1);

    // invalidate_view_screen_rate_cache clears cachedDisplayModeHz and next read re-queries.
    invalidate_view_screen_rate_cache(mv);
    CHECK(mv.cachedDisplayModeHz == -1.0);
    test_display_mode_hz = 75.0;
    CHECK(view_display_mode_hz(mv) == 75.0 && test_display_mode_hz_calls == dm0 + 2);
    CHECK(mv.cachedDisplayModeHz == 75.0);

    // invalidate_screen_max_hz_for_window clears cachedDisplayModeHz.
    invalidate_screen_max_hz_for_window(mw);
    CHECK(mv.cachedDisplayModeHz == -1.0);
    test_display_mode_hz = 60.0;
    CHECK(view_display_mode_hz(mv) == 60.0 && test_display_mode_hz_calls == dm0 + 3);

    // screen_changed clears cachedDisplayModeHz and re-queries.
    screen_changed(mw);
    CHECK(mv.cachedDisplayModeHz == -1.0);
    test_display_mode_hz = 120.0;
    CHECK(view_display_mode_hz(mv) == 120.0 && test_display_mode_hz_calls == dm0 + 4);
    if (mv.link != ql) {
      [mv.link invalidate];
      mv.link = ql;
      mv.linkAppliedMaxHz = -1;
    }

    // Clamping: 0, negative, NaN, +Inf, -Inf all clamp to 0.0 and cache as 0.0.
    double clamp_inputs[] = {0.0, -60.0, NAN, INFINITY, -INFINITY};
    for (size_t i = 0; i < sizeof(clamp_inputs) / sizeof(clamp_inputs[0]); i++) {
      invalidate_view_screen_rate_cache(mv);
      test_display_mode_hz = clamp_inputs[i];
      int c0 = test_display_mode_hz_calls;
      CHECK(view_display_mode_hz(mv) == 0.0 && mv.cachedDisplayModeHz == 0.0);
      CHECK(test_display_mode_hz_calls == c0 + 1);
      CHECK(view_display_mode_hz(mv) == 0.0 && test_display_mode_hz_calls == c0 + 1);
    }

    // tick: passes real display mode Hz in MBFrameLink.mode_hz while top_hz & apply_link_rate stay unchanged.
    scr.mockHz = 144;
    test_display_mode_hz = 60.0;
    invalidate_screen_max_hz_for_window(mw);
    mv.pacedHz = 0.0;
    mv.linkAppliedMaxHz = -1;
    apply_link_rate(mv);
    CHECK(cl_range_is(ql, 144.0f * 0.85f, 144.0f, 144.0f));
    cl_view = mv;
    mb_cb.frame = cl_frame;
    cl_frames = 0;
    mv.wantFrame = YES;
    ql.paused = NO;
    double t = 5000.0;
    cl_tick(mv, ql, t);
    CHECK(render_frame_motion_last_top_hz == 144.0);
    CHECK(render_frame_last_link.mode_hz == 60.0);
    CHECK(cl_range_is(ql, 144.0f * 0.85f, 144.0f, 144.0f));

    // ProMotion (mode_hz = 0.0) stays 0.0 in telemetry while top_hz and range remain 120 Hz.
    scr.mockHz = 120;
    test_display_mode_hz = 0.0;
    invalidate_screen_max_hz_for_window(mw);
    apply_link_rate(mv);
    CHECK(cl_range_is(ql, 102.0f, 120.0f, 120.0f));
    mv.wantFrame = YES;
    ql.paused = NO;
    cl_tick(mv, ql, t + 1.0 / 120.0);
    CHECK(render_frame_motion_last_top_hz == 120.0);
    CHECK(render_frame_last_link.mode_hz == 0.0);
    CHECK(cl_range_is(ql, 102.0f, 120.0f, 120.0f));

    // Variable refresh-rate screens (ProMotion / Adaptive Sync) always normalize to 0.0; fixed and unknown keep hz.
    CHECK(mb_normalize_display_mode_hz(60.0, 1.0 / 60.0, 1.0 / 60.0) == 60.0);
    CHECK(mb_normalize_display_mode_hz(144.0, 1.0 / 144.0, 1.0 / 144.0) == 144.0);
    CHECK(mb_normalize_display_mode_hz(120.0, 1.0 / 120.0, 1.0 / 24.0) == 0.0);
    CHECK(mb_normalize_display_mode_hz(0.0, 1.0 / 120.0, 1.0 / 24.0) == 0.0);
    CHECK(mb_normalize_display_mode_hz(144.0, 1.0 / 144.0, 1.0 / 48.0) == 0.0);
    CHECK(mb_normalize_display_mode_hz(60.0, 0.0, 0.0) == 60.0);
    CHECK(mb_normalize_display_mode_hz(-60.0, 0.0, 0.0) == 0.0);
    CHECK(mb_normalize_display_mode_hz(NAN, 0.0, 0.0) == 0.0);
    CHECK(mb_normalize_display_mode_hz(INFINITY, 0.0, 0.0) == 0.0);
    CHECK(mb_normalize_display_mode_hz(-INFINITY, 0.0, 0.0) == 0.0);

    cl_view = nil;
    test_low_power_mode = -1;
    test_display_mode_hz = saved_mode_hz;
  }

  [mv.link invalidate];
  mv.link = nil;
  [mv removeFromSuperview];
  win_slot_remove(16);
  wake_met();
  settle = saved_settle;
  record_dir = saved_record;
  script = saved_script;
  record_n = saved_record_n;
  record_t0 = saved_record_t0;
  app_wants = saved_app_wants;
  restore_clock(saved_clock);
  win_use(saved_active);
  the_view = saved_view;
  mb_cb.frame = saved_frame;
  asleep_at = saved_asleep;
  screens_asleep = saved_screens;
  window_seen = saved_seen;
  embed_mode = saved_embed;
  frames_drawn = saved_frames_drawn;
  v0.wantFrame = saved_v0_want;
  if (saved_v0_want) [v0 requestFrame];
  printf("mac_tray_panel_test: closed-loop present + low power range ok\n");
}

// Wave 10: the windows of the run mirrored by number (win_slot_of) as win_slots holds them, every change through
// win_slot_set / win_slot_remove; notice_system asked once; a frame of a window that asked for no wake leaves the run's.
static BOOL win_slot_mirror_matches(void) {
  if (!win_slots || win_slots != win_slots_mirror_owner) return NO;
  int max = -1, overflow = 0;
  for (int k = 0; k < MB_WINS; k++) {
    if (win_slot_by_wid[k] != win_slots[@(k)]) return NO;
    if (win_slot_by_wid[k]) max = k;
  }
  for (NSNumber *k in win_slots)
    if (k.intValue < 0 || k.intValue >= MB_WINS) overflow++;
  return max == win_slot_max_wid && overflow == win_slot_overflow_count;
}
static MBWinSlot *wave10_slot(int wid, NSWindow *w, MBView *v) {
  MBWinSlot *s = [MBWinSlot new];
  s.wid = wid;
  s.win = w;
  s.view = v;
  s.a11yNodes = [NSMutableDictionary new];
  s.a11yElements = [NSMutableDictionary new];
  s.observers = [NSMutableArray new];
  return s;
}
static void test_mac_wave10_slot_mirror_and_notice_cache(MBView *v0, MBWinSlot *s0) {
  int saved_active = win_active;
  uint64_t saved_asleep = asleep_at;
  int saved_screens = screens_asleep;
  int saved_seen = window_seen;
  BOOL saved_embed = embed_mode;
  MBView *saved_view = the_view;
  mb_frame_fn saved_frame = mb_cb.frame;
  BOOL saved_v0_want = v0.wantFrame;
  asleep_at = 0;
  screens_asleep = 0;
  window_seen = 1;
  embed_mode = NO;
  mb_cb.frame = dummy_frame;
  wake_met();
  win_use(0);

  // 1. The mirror as win_slots: set, replaced, a number past MB_WINS (win_slots' alone), removed, made again.
  CHECK(win_slot_mirror_matches());
  CHECK(win_slot_of(0) == s0 && win_slot_by_wid[0] == s0);
  CHECK(win_slot_of(15) == nil && win_slot_of(16) == nil && win_slot_of(65) == nil && win_slot_of(-1) == nil);
  int max0 = win_slot_max_wid, overflow0 = win_slot_overflow_count;
  NSUInteger count0 = win_slots.count;
  {
    MBWinSlot *a = wave10_slot(15, nil, nil), *b = wave10_slot(15, nil, nil);
    win_slot_set(15, a);
    CHECK(win_slot_of(15) == a && win_slots[@15] == a && win_slot_max_wid == MAX(max0, 15));
    CHECK(win_slot_mirror_matches() && win_slots.count == count0 + 1);
    win_slot_set(15, b);
    CHECK(win_slot_of(15) == b && win_slots[@15] == b && win_slots.count == count0 + 1);
    CHECK(win_slot_mirror_matches());
    // (the one it replaced let go of by win_slots, the mirror never holding it)
    __weak MBWinSlot *gone = nil;
    @autoreleasepool {
      MBWinSlot *t = wave10_slot(16, nil, nil);
      gone = t;
      win_slot_set(16, t);
      CHECK(win_slot_of(16) == t && win_slot_max_wid == MAX(max0, 16));
      t = nil;
      win_slot_remove(16);
    }
    CHECK(gone == nil && win_slot_by_wid[16] == nil && win_slot_of(16) == nil);
    CHECK(win_slot_max_wid == MAX(max0, 15) && win_slot_mirror_matches());

    // (wid 0 replaced and put back)
    MBWinSlot *z = wave10_slot(0, nil, nil);
    win_slot_set(0, z);
    CHECK(win_slot_of(0) == z && win_slots[@0] == z);
    win_slot_set(0, s0);
    CHECK(win_slot_of(0) == s0 && win_slot_mirror_matches());

    // (a number past MB_WINS: win_slots' alone, read through it, the enumerations walking win_slots)
    CHECK(win_slot_mirror_complete() == (overflow0 == 0));
    MBWinSlot *c = wave10_slot(65, nil, nil), *d = wave10_slot(65, nil, nil);
    win_slot_set(65, c);
    CHECK(win_slot_of(65) == c && win_slot_overflow_count == overflow0 + 1 && !win_slot_mirror_complete());
    win_slot_set(65, d);
    CHECK(win_slot_of(65) == d && win_slot_overflow_count == overflow0 + 1 && win_slot_mirror_matches());
    win_slot_remove(65);
    CHECK(win_slot_of(65) == nil && win_slot_overflow_count == overflow0);
    win_slot_remove(65);
    CHECK(win_slot_overflow_count == overflow0 && win_slot_mirror_complete() == (overflow0 == 0));

    // (a slot set as nil: removed)
    win_slot_set(15, nil);
    CHECK(win_slot_of(15) == nil && win_slots[@15] == nil && win_slot_max_wid == max0);
    CHECK(win_slots.count == count0 && win_slot_mirror_matches());

    // (win_slots made again elsewhere: read through it until the mirror is made again of it, by the next change)
    NSMutableDictionary<NSNumber *, MBWinSlot *> *kept = win_slots;
    NSMutableDictionary<NSNumber *, MBWinSlot *> *other = [kept mutableCopy];
    other[@15] = a;
    win_slots = other;
    CHECK(!win_slot_mirror_complete() && win_slot_of(15) == a && win_slot_of(0) == s0);
    MBWinSlot *e = wave10_slot(16, nil, nil);
    win_slot_set(16, e);
    CHECK(win_slots_mirror_owner == win_slots && win_slot_of(15) == a && win_slot_of(16) == e);
    CHECK(win_slot_mirror_matches());
    win_slots = kept;
    win_slots_reset_mirror();
    CHECK(win_slot_of(15) == nil && win_slot_of(16) == nil && win_slot_of(0) == s0 && win_slot_mirror_matches());
    CHECK(win_slot_max_wid == max0 && win_slots.count == count0);
  }

  // 2. view_window_shown / active_window_hidden through the mirror: as through win_slots.
  NSRect r = NSMakeRect(0, 0, 320, 240);
  MockStateWindow *mw = [[MockStateWindow alloc] initWithContentRect:r
                                                            styleMask:NSWindowStyleMaskTitled
                                                              backing:NSBackingStoreBuffered
                                                                defer:YES];
  mw.mockVisible = YES;
  mw.contentView = [[NSView alloc] initWithFrame:r];
  MBView *mv = [[MBView alloc] initWithFrame:r];
  mv.wid = 15;
  [mw.contentView addSubview:mv];
  [mv.link invalidate];
  mv.link = [MockQuietLink new];
  MBWinSlot *ms = wave10_slot(15, mw, mv);
  win_slot_set(15, ms);
  MockStateWindow *ow = [[MockStateWindow alloc] initWithContentRect:r
                                                            styleMask:NSWindowStyleMaskTitled
                                                              backing:NSBackingStoreBuffered
                                                                defer:YES];
  ow.mockVisible = YES;
  ow.contentView = [[NSView alloc] initWithFrame:r];
  MBView *ov = [[MBView alloc] initWithFrame:r];
  ov.wid = 66;
  [ow.contentView addSubview:ov];
  [ov.link invalidate];
  ov.link = [MockQuietLink new];
  MBWinSlot *os = wave10_slot(66, ow, ov);
  {
    BOOL looked = looked_at_run() != 0;
    for (int i = 0; i < 4; i++) {
      mw.mockVisible = (i & 1) == 0;
      mw.mockCovered = (i & 2) != 0;
      BOOL shown = view_window_shown(mv);
      CHECK(shown == view_window_shown_slot(mv, win_slots[@15]));
      if (!looked) CHECK(shown == (mw.mockVisible && !mw.mockCovered));
      win_use(15);
      int hidden = active_window_hidden();
      win_use(0);
      if (!looked) CHECK(hidden == ((mw.mockVisible && !mw.mockCovered) ? 0 : 1));
    }
    mw.mockVisible = YES;
    mw.mockCovered = NO;
    // (a window past MB_WINS: through win_slots, the same answers)
    win_slot_set(66, os);
    for (int i = 0; i < 2; i++) {
      ow.mockVisible = i == 0;
      CHECK(view_window_shown(ov) == view_window_shown_slot(ov, win_slots[@66]));
      if (!looked) CHECK(view_window_shown(ov) == ow.mockVisible);
      CHECK(view_window_shown(mv) == view_window_shown_slot(mv, win_slots[@15]));
    }
    ow.mockVisible = YES;
    win_slot_remove(66);
    CHECK(win_slot_mirror_matches());
  }

  // 3. notice_system asked once, the same answer each time; the notice opened looked at once, then none (nil).
  {
    BOOL sys = NSBundle.mainBundle.bundleIdentifier != nil;
    for (int i = 0; i < 3; i++) CHECK(notice_system() == sys);
    NSString *saved_notice = notice_opened;
    notice_opened = @"room:wave10";
    moonbit_string_t got = mb_host_notice_text(0);
    CHECK([mb_ns_from_string(got) isEqualToString:@"room:wave10"]);
    CHECK(notice_opened == nil);
    for (int i = 0; i < 3; i++) {
      moonbit_string_t again = mb_host_notice_text(0);
      CHECK(again != NULL && Moonbit_array_length(again) == 0 && notice_opened == nil);
    }
    notice_opened = saved_notice;
  }

  // 4. wake_recount: the earliest of the windows' wakes, through the mirror and through win_slots alike; a frame of a
  // window that asked for none leaves the run's as it is, one that asked takes its own back.
  {
    double base = mb_now_ms() + 600000.0;
    MBView *xv = [[MBView alloc] initWithFrame:r];
    xv.wid = 16;
    MBWinSlot *xs = wave10_slot(16, nil, xv);
    win_slot_set(16, xs);
    v0.wakeFor = -1;
    mv.wakeFor = base + 300;
    xv.wakeFor = base + 200;
    CHECK(win_slot_mirror_complete() == (overflow0 == 0));
    wake_recount();
    CHECK(wake_for == base + 200);
    // (one past MB_WINS asking the earliest: walked through win_slots)
    ov.wakeFor = base + 100;
    win_slot_set(66, os);
    CHECK(!win_slot_mirror_complete());
    wake_recount();
    CHECK(wake_for == base + 100);
    win_slot_remove(66);
    ov.wakeFor = -1;
    wake_recount();
    CHECK(wake_for == base + 200);
    xv.wakeFor = -1;
    wake_recount();
    CHECK(wake_for == base + 300);
    // (wake_met lets go of every window's, through the mirror)
    xv.wakeFor = base + 50;
    wake_met();
    CHECK(wake_for == -1 && mv.wakeFor == -1 && xv.wakeFor == -1 && v0.wakeFor == -1);

    // (a frame of mv, which asked for no wake: xv's, the run's, kept and armed)
    the_view = mv;
    xv.wakeFor = base + 200;
    wake_recount();
    CHECK(wake_for == base + 200);
    win_use(15);
    [mv drawFrameHere];
    CHECK(mv.wakeFor == -1 && wake_for == base + 200 && wake_armed_for == base + 200);
    // (mv's own asked: let go of by its next frame, xv's the run's again)
    mb_host_wake_after(1000);
    CHECK(mv.wakeFor >= 0 && mv.wakeFor < base && wake_for == mv.wakeFor);
    [mv drawFrameHere];
    CHECK(mv.wakeFor == -1 && wake_for == base + 200 && wake_armed_for == base + 200);
    win_use(0);
    the_view = saved_view;
    // (its window closed: its wake gone with it)
    win_slot_remove(16);
    wake_recount();
    CHECK(wake_for == -1);
    wake_met();
    CHECK(wake_armed_for == -1);
  }

  [mv.link invalidate];
  mv.link = nil;
  [ov.link invalidate];
  ov.link = nil;
  [mv removeFromSuperview];
  [ov removeFromSuperview];
  win_slot_remove(15);
  CHECK(win_slot_mirror_matches() && win_slot_max_wid == max0 && win_slots.count == count0);
  wake_met();
  win_use(saved_active);
  the_view = saved_view;
  mb_cb.frame = saved_frame;
  asleep_at = saved_asleep;
  screens_asleep = saved_screens;
  window_seen = saved_seen;
  embed_mode = saved_embed;
  v0.wantFrame = saved_v0_want;
  if (saved_v0_want) [v0 requestFrame];
}

// A w x h PNG (opaque white, every pixel), base64: a tray icon as an app gives it ("icon_png").
static NSData *test_png(int w, int h) {
  NSBitmapImageRep *rep = [[NSBitmapImageRep alloc] initWithBitmapDataPlanes:NULL pixelsWide:w pixelsHigh:h
                                                                bitsPerSample:8 samplesPerPixel:4 hasAlpha:YES
                                                                     isPlanar:NO colorSpaceName:NSDeviceRGBColorSpace
                                                                  bytesPerRow:0 bitsPerPixel:0];
  memset(rep.bitmapData, 0xff, (size_t)rep.bytesPerRow * (size_t)h);
  return [rep representationUsingType:NSBitmapImageFileTypePNG properties:@{}];
}
static NSString *test_png_b64(int w, int h) { return [test_png(w, h) base64EncodedStringWithOptions:0]; }

static void test_tray_menu(NSString *fields) {
  NSString *json = [NSString stringWithFormat:@"[{\"role\":\"tray\",\"macos\":true,%@,\"items\":["
                                              @"{\"title\":\"Quit\",\"role\":\"quit\"}]}]", fields];
  mb_host_menu_setup(mb_string_from_ns(json));
}

// The tray given with an "icon_path": read off the main thread each time (not back yet as the tray is given), its
// icon shown once the read comes back.
static void test_tray_wait_read(void) {
  uint64_t gen = tray_gen;
  CHECK(tray_path_settled != gen);
  CHECK(wait_until(^BOOL { return tray_path_settled == gen; }, MB_TEST_WAIT_MOST, "tray icon file read",
                   ^NSString * { return @"not back"; }));
}
static void test_tray_menu_read(NSString *fields) {
  test_tray_menu(fields);
  test_tray_wait_read();
}

// The tray's own picture ("icon_png" / "icon_path"): 18 points high, its pixels kept (2x / 3x), a template unless
// "template": false, no words beside it unless a title is given (and "show_title" is not false); whatever cannot be
// made into an image falls back to "symbol", then "title", then the app's icon.
static void test_mac_tray_custom_icon(void) {
  int before = failed;
  NSString *b2 = test_png_b64(36, 36), *b3 = test_png_b64(54, 54);
  mb_host_tray_set_lines("", 0, "", 0);

  // a 2x icon, a template by default, nothing written beside it
  test_tray_menu([NSString stringWithFormat:@"\"icon_png\":\"%@\",\"tooltip\":\"Sync\"", b2]);
  NSStatusBarButton *b = tray_item.button;
  NSImage *img = b.image;
  CHECK(img != nil && NSEqualSizes(img.size, NSMakeSize(18, 18)) && img.isTemplate);
  NSImageRep *rep = img.representations.firstObject;
  CHECK(img.representations.count == 1 && rep.pixelsWide == 36 && rep.pixelsHigh == 36);
  CHECK(NSEqualSizes(rep.size, NSMakeSize(18, 18)));
  CHECK(b.title.length == 0 && tray_base_title.length == 0 && tray_base_image == img);
  CHECK([b.toolTip isEqualToString:@"Sync"] && [img.accessibilityDescription isEqualToString:@"Sync"]);

  // a 3x icon in its own colours; the lines beside it not tinted either, the icon itself again once they are gone
  test_tray_menu([NSString stringWithFormat:@"\"icon_png\":\"%@\",\"template\":false", b3]);
  img = tray_item.button.image;
  rep = img.representations.firstObject;
  CHECK(img != nil && !img.isTemplate && NSEqualSizes(img.size, NSMakeSize(18, 18)));
  CHECK(rep.pixelsWide == 54 && rep.pixelsHigh == 54 && tray_item.button.title.length == 0);
  mb_host_tray_set_lines("1", 1, "2", 1);
  CHECK(tray_item.button.image != img && !tray_item.button.image.isTemplate && tray_item.button.title.length == 0);
  CHECK(tray_item.button.image.size.height == 22.0 && tray_item.button.image.size.width == 18.0 + 3.0 + 56.0);
  mb_host_tray_set_lines("", 0, "", 0);
  CHECK(tray_item.button.image == img && tray_item.button.title.length == 0);
  // (and with a template icon the lines' picture is a template, as ever)
  test_tray_menu([NSString stringWithFormat:@"\"icon_png\":\"%@\",\"template\":true", b2]);
  mb_host_tray_set_lines("1", 1, "2", 1);
  CHECK(tray_item.button.image.isTemplate);
  mb_host_tray_set_lines("", 0, "", 0);

  // a data: URL's prefix; a wide icon keeps its proportions, 18 points high
  test_tray_menu([NSString stringWithFormat:@"\"icon_png\":\"data:image/png;base64,%@\"", test_png_b64(72, 36)]);
  img = tray_item.button.image;
  CHECK(NSEqualSizes(img.size, NSMakeSize(36, 18)) && img.representations.firstObject.pixelsWide == 72);

  // a title given beside the icon: written (as beside a symbol); "show_title": false keeps it for the menu only
  test_tray_menu([NSString stringWithFormat:@"\"icon_png\":\"%@\",\"title\":\"T\"", b2]);
  CHECK(tray_item.button.image.representations.firstObject.pixelsWide == 36);
  CHECK([tray_item.button.title isEqualToString:@"T"] && [made_tray_menu.title isEqualToString:@"T"]);
  test_tray_menu([NSString stringWithFormat:@"\"icon_png\":\"%@\",\"title\":\"T\",\"show_title\":false", b2]);
  CHECK(tray_item.button.image != nil && tray_item.button.title.length == 0 && [made_tray_menu.title isEqualToString:@"T"]);
  test_tray_menu([NSString stringWithFormat:@"\"icon_png\":\"%@\",\"title\":\"\"", b2]);
  CHECK(tray_item.button.image != nil && tray_item.button.title.length == 0);

  // not base64 of an image: the symbol, else the title (no image), else the app's icon
  NSImage *bolt = [NSImage imageWithSystemSymbolName:@"bolt" accessibilityDescription:nil];
  test_tray_menu(@"\"icon_png\":\"%%% not a png %%%\",\"symbol\":\"bolt\"");
  img = tray_item.button.image;
  CHECK(img != nil && img.isTemplate && bolt && NSEqualSizes(img.size, bolt.size) && tray_item.button.title.length == 0);
  test_tray_menu(@"\"icon_png\":\"aGVsbG8=\",\"title\":\"X\"");
  CHECK(tray_item.button.image == nil && [tray_item.button.title isEqualToString:@"X"]);
  test_tray_menu(@"\"icon_png\":\"aGVsbG8=\",\"tooltip\":\"Only\"");
  CHECK(tray_item.button.image != nil || tray_item.button.title.length == 1);
  if (tray_item.button.image) CHECK(NSEqualSizes(tray_item.button.image.size, NSMakeSize(18, 18)));

  // what is no whole image of a sensible size makes none: a cut file, no pixels, too thin or too wide, too many pixels
  NSData *whole = test_png(54, 54);
  NSString *cut = [[whole subdataWithRange:NSMakeRange(0, whole.length - 30)] base64EncodedStringWithOptions:0];
  NSArray *none = @[
    @"data:", @"data:image/png;base64,", @"data:image/png;base64",
    @"iVBORw0KGgoAAAANSUhEUgAAAAAAAAAACAYAAAA7iH5WAAAAAElFTkSuQmCC", cut, test_png_b64(1, 100),
    test_png_b64(4096, 1), test_png_b64(72, 18), test_png_b64(3000, 3000)
  ];
  for (NSString *src in none) CHECK(tray_png_image(@{@"icon_png" : src}) == nil);
  // (the widest kept: 64 points; and one whole again makes one)
  CHECK(NSEqualSizes(tray_png_image(@{@"icon_png" : test_png_b64(64, 18)}).size, NSMakeSize(64, 18)));
  CHECK(tray_png_image(@{@"icon_png" : [whole base64EncodedStringWithOptions:0]}) != nil);
  // (its chunks whole but its compressed rows damaged: decoded, none)
  NSMutableData *bad = [whole mutableCopy];
  NSRange idat = [bad rangeOfData:[NSData dataWithBytes:"IDAT" length:4] options:0 range:NSMakeRange(0, bad.length)];
  CHECK(idat.location != NSNotFound);
  if (idat.location != NSNotFound) memset((uint8_t *)bad.mutableBytes + idat.location + 4, 0, 8);
  CHECK(tray_icon_image(bad) == nil && tray_icon_image(whole) != nil);
  // (a JPEG too: whole, made; its end cut, none)
  NSBitmapImageRep *jrep = [NSBitmapImageRep imageRepWithData:whole];
  NSData *jpeg = [jrep representationUsingType:NSBitmapImageFileTypeJPEG properties:@{}];
  CHECK(jpeg.length > 4 && tray_png_image(@{@"icon_png" : [jpeg base64EncodedStringWithOptions:0]}) != nil);
  NSData *jcut = [jpeg subdataWithRange:NSMakeRange(0, jpeg.length - 2)];
  CHECK(tray_png_image(@{@"icon_png" : [jcut base64EncodedStringWithOptions:0]}) == nil);
  // (none made of it: the symbol, then the title)
  test_tray_menu([NSString stringWithFormat:@"\"icon_png\":\"%@\",\"symbol\":\"bolt\"", cut]);
  CHECK(tray_item.button.image != nil && NSEqualSizes(tray_item.button.image.size, bolt.size));
  test_tray_menu([NSString stringWithFormat:@"\"icon_png\":\"%@\",\"title\":\"W\"", test_png_b64(4096, 1)]);
  CHECK(tray_item.button.image == nil && [tray_item.button.title isEqualToString:@"W"]);

  // a file: read; the PNG given first wins over it; a PNG that is none falls to it; a file that is not there falls back
  NSString *path = [NSTemporaryDirectory()
      stringByAppendingPathComponent:[NSString stringWithFormat:@"mac_tray_icon_%d.png", (int)getpid()]];
  CHECK([test_png(36, 36) writeToFile:path atomically:YES]);
  test_tray_menu_read([NSString stringWithFormat:@"\"icon_path\":\"%@\"", path]);
  img = tray_item.button.image;
  CHECK(img && img.isTemplate && NSEqualSizes(img.size, NSMakeSize(18, 18)) &&
        img.representations.firstObject.pixelsWide == 36 && tray_item.button.title.length == 0);
  test_tray_menu([NSString stringWithFormat:@"\"icon_png\":\"%@\",\"icon_path\":\"%@\"", b3, path]);
  CHECK(tray_item.button.image.representations.firstObject.pixelsWide == 54);
  test_tray_menu_read([NSString stringWithFormat:@"\"icon_png\":\"!!\",\"icon_path\":\"%@\",\"template\":false", path]);
  img = tray_item.button.image;
  CHECK(img.representations.firstObject.pixelsWide == 36 && !img.isTemplate);
  test_tray_menu_read([NSString stringWithFormat:@"\"icon_png\":\"%@\",\"icon_path\":\"%@\"", cut, path]);
  CHECK(tray_item.button.image.representations.firstObject.pixelsWide == 36);
  // (a cut file: none, on to the symbol)
  NSString *cut_path = [path stringByAppendingString:@".cut.png"];
  CHECK([[whole subdataWithRange:NSMakeRange(0, whole.length - 30)] writeToFile:cut_path atomically:YES]);
  test_tray_menu_read([NSString stringWithFormat:@"\"icon_path\":\"%@\",\"symbol\":\"bolt\"", cut_path]);
  CHECK(tray_item.button.image != nil && NSEqualSizes(tray_item.button.image.size, bolt.size));
  [[NSFileManager defaultManager] removeItemAtPath:cut_path error:NULL];
  [[NSFileManager defaultManager] removeItemAtPath:path error:NULL];
  // (a file not there: none)
  NSString *gone = [path stringByAppendingString:@".gone.png"];
  test_tray_menu_read([NSString stringWithFormat:@"\"icon_path\":\"%@\",\"symbol\":\"bolt\"", gone]);
  img = tray_item.button.image;
  CHECK(img != nil && img.isTemplate && NSEqualSizes(img.size, bolt.size));

  // the file read again each time the tray is given: the image read before shown meanwhile, then the file as it is
  // now; given again alike (nothing made again of the menu) read again too; gone, the fallback
  NSString *fields = [NSString stringWithFormat:@"\"icon_path\":\"%@\",\"title\":\"X\",\"show_title\":false", path];
  CHECK([test_png(36, 36) writeToFile:path atomically:YES]);
  test_tray_menu_read(fields);
  CHECK(tray_item.button.image.representations.firstObject.pixelsWide == 36 && tray_item.button.title.length == 0);
  CHECK([test_png(54, 54) writeToFile:path atomically:YES]);
  test_tray_menu([fields stringByAppendingString:@",\"tooltip\":\"changed\""]);
  CHECK(tray_item.button.image.representations.firstObject.pixelsWide == 36);
  test_tray_wait_read();
  CHECK(tray_item.button.image.representations.firstObject.pixelsWide == 54);
  NSImage *same = tray_item.button.image;
  test_tray_menu_read([fields stringByAppendingString:@",\"tooltip\":\"changed\""]);
  CHECK(tray_item.button.image == same);
  CHECK([test_png(36, 36) writeToFile:path atomically:YES]);
  test_tray_menu_read([fields stringByAppendingString:@",\"tooltip\":\"changed\""]);
  CHECK(tray_item.button.image.representations.firstObject.pixelsWide == 36);
  [[NSFileManager defaultManager] removeItemAtPath:path error:NULL];
  test_tray_menu_read(fields);
  CHECK(tray_item.button.image == nil && [tray_item.button.title isEqualToString:@"X"]);
  // (a read for a tray given before comes too late: the tray given since wins)
  CHECK([test_png(54, 54) writeToFile:path atomically:YES]);
  uint64_t settled = tray_path_settled;
  test_tray_menu(fields);
  test_tray_menu(@"\"symbol\":\"bolt\"");
  pump_until(^BOOL { return NO; }, 0.3);
  CHECK(tray_path_settled == settled && NSEqualSizes(tray_item.button.image.size, bolt.size));
  [[NSFileManager defaultManager] removeItemAtPath:path error:NULL];

  mb_host_menu_setup(mb_string_from_ns(@"[]"));
  CHECK(tray_item == nil);
  if (before == failed) printf("mac_tray_panel: tray icon_png / icon_path / template / title fallbacks ok\n");
}

static uint64_t test_tray_place_clock_ns = 0;
static uint64_t test_tray_place_now_ns(void) { return test_tray_place_clock_ns; }

@interface MockTrayPlaceScreen : NSObject
@property(nonatomic) NSRect frame;
@property(nonatomic) NSRect visibleFrame;
@property(nonatomic) CGFloat backingScaleFactor;
@end
@implementation MockTrayPlaceScreen
- (NSScreen *)realFallbackScreen {
  return [NSScreen mainScreen] ?: NSScreen.screens.firstObject;
}
- (id)forwardingTargetForSelector:(SEL)sel {
  NSScreen *real = [self realFallbackScreen];
  if (real && [real respondsToSelector:sel]) return real;
  return [super forwardingTargetForSelector:sel];
}
- (BOOL)respondsToSelector:(SEL)sel {
  NSScreen *real = [self realFallbackScreen];
  return [super respondsToSelector:sel] || (real != nil && [real respondsToSelector:sel]);
}
@end

@interface MockTrayPlaceWindow : NSWindow
@property(nonatomic) NSRect mockFrame;
@property(nonatomic, strong) id mockScreen;
@end
@implementation MockTrayPlaceWindow
- (NSRect)frame { return self.mockFrame; }
- (NSScreen *)screen { return self.mockScreen ? (NSScreen *)self.mockScreen : [super screen]; }
- (NSRect)convertRectToScreen:(NSRect)rect {
  return NSOffsetRect(rect, self.mockFrame.origin.x, self.mockFrame.origin.y);
}
@end

static void test_mac_tray_place_resize_anchor(void) {
  int before = failed;
  uint64_t (*saved_now)(void) = tray_place_now_ns_fn;
  tray_place_now_ns_fn = test_tray_place_now_ns;
  tray_resize_clear();

  MockTrayPlaceScreen *sc = [MockTrayPlaceScreen new];
  sc.frame = NSMakeRect(0, 0, 1920, 1080);
  sc.visibleFrame = NSMakeRect(0, 0, 1920, 1056);
  sc.backingScaleFactor = 2.0;

  MockTrayPlaceWindow *win =
      [[MockTrayPlaceWindow alloc] initWithContentRect:NSMakeRect(0, 0, 34, 24)
                                             styleMask:NSWindowStyleMaskBorderless
                                               backing:NSBackingStoreBuffered
                                                 defer:NO];
  win.releasedWhenClosed = NO;
  win.mockScreen = sc;
  NSStatusBarButton *btn = [[NSStatusBarButton alloc] initWithFrame:NSMakeRect(0, 0, 34, 24)];
  [win.contentView addSubview:btn];

  CGFloat anchor = 0.0;
  NSWindow *begin_win = nil;
  NSRect begin_frame = NSZeroRect;
  BOOL begin_had_pending = NO;
  MBTrayPlace p;

  // 1. Widening keeps the original right edge (1663) anchored until WindowServer moves the window.
  test_tray_place_clock_ns = 10ULL * NSEC_PER_SEC;
  win.mockFrame = NSMakeRect(1629, 1056, 34, 24);
  btn.frame = NSMakeRect(0, 0, 34, 24);
  BOOL ok = tray_resize_begin(btn, &anchor, &begin_win, &begin_frame, &begin_had_pending);
  CHECK(ok && begin_win == win && !begin_had_pending && fabs(anchor - 1663.0) < 0.01);
  win.mockFrame = NSMakeRect(1629, 1056, 98, 24);
  btn.frame = NSMakeRect(8, 0, 82, 24);
  tray_resize_end(btn, ok, anchor, begin_win, begin_frame, begin_had_pending);
  CHECK(tray_resize_pending && tray_read_place(btn, &p, YES));
  CHECK(fabs(p.sr.origin.x - 1573.0) < 0.01 && fabs(p.sr.size.width - 82.0) < 0.01);
  CHECK(tray_resize_pending);

  // 2. Narrowing keeps the original right edge (1663) anchored while still left-aligned.
  tray_resize_clear();
  test_tray_place_clock_ns = 20ULL * NSEC_PER_SEC;
  win.mockFrame = NSMakeRect(1565, 1056, 98, 24);
  btn.frame = NSMakeRect(8, 0, 82, 24);
  ok = tray_resize_begin(btn, &anchor, &begin_win, &begin_frame, &begin_had_pending);
  CHECK(ok && begin_win == win && !begin_had_pending && fabs(anchor - 1663.0) < 0.01);
  win.mockFrame = NSMakeRect(1565, 1056, 34, 24);
  btn.frame = NSMakeRect(0, 0, 34, 24);
  tray_resize_end(btn, ok, anchor, begin_win, begin_frame, begin_had_pending);
  CHECK(tray_resize_pending && tray_read_place(btn, &p, YES));
  CHECK(fabs(p.sr.origin.x - 1629.0) < 0.01 && fabs(p.sr.size.width - 34.0) < 0.01);

  // 3. Chained resizes (34 -> 58 -> 98) before WindowServer settles reuse the initial anchor.
  tray_resize_clear();
  test_tray_place_clock_ns = 30ULL * NSEC_PER_SEC;
  win.mockFrame = NSMakeRect(1629, 1056, 34, 24);
  btn.frame = NSMakeRect(0, 0, 34, 24);
  ok = tray_resize_begin(btn, &anchor, &begin_win, &begin_frame, &begin_had_pending);
  CHECK(ok && begin_win == win && !begin_had_pending && fabs(anchor - 1663.0) < 0.01);
  win.mockFrame = NSMakeRect(1629, 1056, 58, 24);
  btn.frame = NSMakeRect(4, 0, 50, 24);
  tray_resize_end(btn, ok, anchor, begin_win, begin_frame, begin_had_pending);
  test_tray_place_clock_ns += 50ULL * NSEC_PER_MSEC;
  ok = tray_resize_begin(btn, &anchor, &begin_win, &begin_frame, &begin_had_pending);
  CHECK(ok && begin_win == win && begin_had_pending && fabs(anchor - 1663.0) < 0.01);
  win.mockFrame = NSMakeRect(1629, 1056, 98, 24);
  btn.frame = NSMakeRect(8, 0, 82, 24);
  tray_resize_end(btn, ok, anchor, begin_win, begin_frame, begin_had_pending);
  CHECK(tray_resize_pending && tray_read_place(btn, &p, YES));
  CHECK(fabs(p.sr.origin.x - 1573.0) < 0.01 && fabs(p.sr.size.width - 82.0) < 0.01);

  // 4. Once WindowServer moves the window, pending clears immediately without double shifting.
  win.mockFrame = NSMakeRect(1565, 1056, 98, 24);
  btn.frame = NSMakeRect(8, 0, 82, 24);
  CHECK(tray_read_place(btn, &p, YES));
  CHECK(!tray_resize_pending);
  CHECK(fabs(p.sr.origin.x - 1573.0) < 0.01 && fabs(p.sr.size.width - 82.0) < 0.01);

  // 5. After the 1s TTL expires, pending clears and the raw frame is returned.
  test_tray_place_clock_ns = 40ULL * NSEC_PER_SEC;
  win.mockFrame = NSMakeRect(1629, 1056, 34, 24);
  btn.frame = NSMakeRect(0, 0, 34, 24);
  ok = tray_resize_begin(btn, &anchor, &begin_win, &begin_frame, &begin_had_pending);
  CHECK(ok && begin_win == win && fabs(anchor - 1663.0) < 0.01);
  win.mockFrame = NSMakeRect(1629, 1056, 98, 24);
  btn.frame = NSMakeRect(8, 0, 82, 24);
  tray_resize_end(btn, ok, anchor, begin_win, begin_frame, begin_had_pending);
  CHECK(tray_resize_pending);
  test_tray_place_clock_ns += 1001ULL * NSEC_PER_MSEC;
  CHECK(tray_read_place(btn, &p, YES));
  CHECK(!tray_resize_pending);
  CHECK(fabs(p.sr.origin.x - 1637.0) < 0.01 && fabs(p.sr.size.width - 82.0) < 0.01);

  // 6. Unplaced initial window (origin.x at screen minX) is not anchored; tray_resize_clear() drops pending.
  test_tray_place_clock_ns = 50ULL * NSEC_PER_SEC;
  win.mockFrame = NSMakeRect(0, 1056, 34, 24);
  btn.frame = NSMakeRect(0, 0, 34, 24);
  ok = tray_resize_begin(btn, &anchor, &begin_win, &begin_frame, &begin_had_pending);
  CHECK(!ok && begin_win == nil);
  win.mockFrame = NSMakeRect(0, 1056, 98, 24);
  btn.frame = NSMakeRect(8, 0, 82, 24);
  tray_resize_end(btn, ok, anchor, begin_win, begin_frame, begin_had_pending);
  CHECK(!tray_resize_pending && tray_read_place(btn, &p, YES));
  CHECK(fabs(p.sr.origin.x - 8.0) < 0.01 && fabs(p.sr.size.width - 82.0) < 0.01);

  win.mockFrame = NSMakeRect(1629, 1056, 34, 24);
  btn.frame = NSMakeRect(0, 0, 34, 24);
  ok = tray_resize_begin(btn, &anchor, &begin_win, &begin_frame, &begin_had_pending);
  CHECK(ok && begin_win == win);
  win.mockFrame = NSMakeRect(1629, 1056, 98, 24);
  btn.frame = NSMakeRect(8, 0, 82, 24);
  tray_resize_end(btn, ok, anchor, begin_win, begin_frame, begin_had_pending);
  CHECK(tray_resize_pending);
  tray_resize_clear();
  CHECK(!tray_resize_pending && tray_read_place(btn, &p, YES));
  CHECK(fabs(p.sr.origin.x - 1637.0) < 0.01 && fabs(p.sr.size.width - 82.0) < 0.01);

  // 7. Unchanged frame with the same window and anchor does not refresh the 1s TTL.
  tray_resize_clear();
  test_tray_place_clock_ns = 60ULL * NSEC_PER_SEC;
  win.mockFrame = NSMakeRect(1629, 1056, 34, 24);
  btn.frame = NSMakeRect(0, 0, 34, 24);
  ok = tray_resize_begin(btn, &anchor, &begin_win, &begin_frame, &begin_had_pending);
  CHECK(ok && begin_win == win && fabs(anchor - 1663.0) < 0.01);
  win.mockFrame = NSMakeRect(1629, 1056, 98, 24);
  btn.frame = NSMakeRect(8, 0, 82, 24);
  tray_resize_end(btn, ok, anchor, begin_win, begin_frame, begin_had_pending);
  CHECK(tray_resize_pending && tray_resize_pending_ns == 60ULL * NSEC_PER_SEC);
  test_tray_place_clock_ns += 600ULL * NSEC_PER_MSEC;
  ok = tray_resize_begin(btn, &anchor, &begin_win, &begin_frame, &begin_had_pending);
  CHECK(ok && begin_win == win && begin_had_pending && fabs(anchor - 1663.0) < 0.01);
  tray_resize_end(btn, ok, anchor, begin_win, begin_frame, begin_had_pending);
  CHECK(tray_resize_pending && tray_resize_pending_ns == 60ULL * NSEC_PER_SEC);
  // Advance past 1s from the original resize (only 401ms after the unchanged update).
  test_tray_place_clock_ns += 401ULL * NSEC_PER_MSEC;
  CHECK(tray_read_place(btn, &p, YES));
  CHECK(!tray_resize_pending);
  CHECK(fabs(p.sr.origin.x - 1637.0) < 0.01 && fabs(p.sr.size.width - 82.0) < 0.01);

  // 8. Crossing TTL expiry between begin (+999ms) and end (+1001ms) with unchanged frame clears instead of renewing,
  //    even if a mid-update tray_read_place() already cleared the expired entry.
  tray_resize_clear();
  test_tray_place_clock_ns = 70ULL * NSEC_PER_SEC;
  win.mockFrame = NSMakeRect(1629, 1056, 34, 24);
  btn.frame = NSMakeRect(0, 0, 34, 24);
  ok = tray_resize_begin(btn, &anchor, &begin_win, &begin_frame, &begin_had_pending);
  CHECK(ok && begin_win == win && fabs(anchor - 1663.0) < 0.01);
  win.mockFrame = NSMakeRect(1629, 1056, 98, 24);
  btn.frame = NSMakeRect(8, 0, 82, 24);
  tray_resize_end(btn, ok, anchor, begin_win, begin_frame, begin_had_pending);
  CHECK(tray_resize_pending && tray_resize_pending_ns == 70ULL * NSEC_PER_SEC);
  test_tray_place_clock_ns += 999ULL * NSEC_PER_MSEC;
  ok = tray_resize_begin(btn, &anchor, &begin_win, &begin_frame, &begin_had_pending);
  CHECK(ok && begin_win == win && begin_had_pending && fabs(anchor - 1663.0) < 0.01);
  test_tray_place_clock_ns += 2ULL * NSEC_PER_MSEC;
  CHECK(tray_read_place(btn, &p, YES));
  CHECK(!tray_resize_pending);
  CHECK(fabs(p.sr.origin.x - 1637.0) < 0.01 && fabs(p.sr.size.width - 82.0) < 0.01);
  tray_resize_end(btn, ok, anchor, begin_win, begin_frame, begin_had_pending);
  CHECK(!tray_resize_pending);
  CHECK(tray_read_place(btn, &p, YES));
  CHECK(fabs(p.sr.origin.x - 1637.0) < 0.01 && fabs(p.sr.size.width - 82.0) < 0.01);

  // 9. Changing button window between begin and end clears pending rather than carrying anchor across windows.
  MockTrayPlaceWindow *win2 =
      [[MockTrayPlaceWindow alloc] initWithContentRect:NSMakeRect(0, 0, 34, 24)
                                             styleMask:NSWindowStyleMaskBorderless
                                               backing:NSBackingStoreBuffered
                                                 defer:NO];
  win2.releasedWhenClosed = NO;
  win2.mockScreen = sc;
  win2.mockFrame = NSMakeRect(900, 1056, 98, 24);
  test_tray_place_clock_ns = 80ULL * NSEC_PER_SEC;
  win.mockFrame = NSMakeRect(1629, 1056, 34, 24);
  btn.frame = NSMakeRect(0, 0, 34, 24);
  ok = tray_resize_begin(btn, &anchor, &begin_win, &begin_frame, &begin_had_pending);
  CHECK(ok && begin_win == win);
  [btn removeFromSuperview];
  [win2.contentView addSubview:btn];
  tray_resize_end(btn, ok, anchor, begin_win, begin_frame, begin_had_pending);
  CHECK(!tray_resize_pending && tray_resize_in_progress == 0);
  [btn removeFromSuperview];
  [win.contentView addSubview:btn];
  win2.mockScreen = nil;
  [win2 close];

  // 10. AppKit screen-change notifications (e.g., _reactToDockChanged -> _screenChanged:) query private
  //     NSScreen selectors such as _screenNumber on win.screen; mockScreen must forward safely.
  NSScreen *real_sc = [NSScreen mainScreen] ?: NSScreen.screens.firstObject;
  SEL screen_changed_sel = NSSelectorFromString(@"_screenChanged:");
  SEL screen_number_sel = NSSelectorFromString(@"_screenNumber");
  if ((real_sc && [real_sc respondsToSelector:screen_number_sel]) ||
      [win respondsToSelector:screen_changed_sel]) {
    NSException *caught = nil;
    @try {
      if ([win respondsToSelector:screen_changed_sel]) {
        ((void (*)(id, SEL, id))objc_msgSend)(win, screen_changed_sel, nil);
      }
      if (real_sc && [real_sc respondsToSelector:screen_number_sel]) {
        ((NSInteger (*)(id, SEL))objc_msgSend)(win.screen, screen_number_sel);
      }
    } @catch (NSException *ex) {
      caught = ex;
    }
    if (caught) {
      fprintf(stderr, "mac_tray_panel: screen change raised %s: %s\n",
              caught.name.UTF8String, caught.reason.UTF8String);
    }
    CHECK(caught == nil);
  }

  tray_resize_clear();
  tray_place_now_ns_fn = saved_now;
  [btn removeFromSuperview];
  win.mockScreen = nil;
  [win close];
  if (before == failed) printf("mac_tray_panel: tray_read_place resize anchor ok\n");
}

static int test_blurs_of(NSArray<NSDictionary *> *posts, int wid) {
  int n = 0;
  for (NSDictionary *p in posts)
    if ([p[@"window_blur"] isKindOfClass:NSNumber.class] && [p[@"window_blur"] intValue] == wid) n++;
  return n;
}

// (window_blur posts of any window: what else a host says meanwhile, as {"shown": {"away": ...}} where the last window
// seen is hidden on an unlocked desktop, left aside)
static int test_any_blurs(NSArray<NSDictionary *> *posts) {
  int n = 0;
  for (NSDictionary *p in posts)
    if (p[@"window_blur"]) n++;
  return n;
}

static void test_focus_panel(MBWinSlot *s) {
  CHECK(mb_host_windows(9, s.wid, mb_string_from_ns(@"")) == 1);
  if (s.view.held) held_shown(s.view);
}

// A focused non-activating panel's click outside: its blur said once (none again for AppKit's resign key after), a
// click in it, a window of its own or the tray icon none; the monitors there only while some panel is watched.
static void test_mac_panel_outside_click(void) {
  int before = failed;
  CHECK(mac_outside_global_monitor == nil && mac_outside_local_monitor == nil);
  NSString *spec = @"{\"panel\":true,\"noActivate\":true,\"visible\":false,\"x\":100,\"y\":120,\"w\":200,\"h\":150}";
  int a = mb_host_windows(1, 0, mb_string_from_ns(spec));
  MBWinSlot *as = win_slots[@(a)];
  CHECK(a > 0 && as && as.outsideDismiss == -1 && !as.outsideArmed && !as.blurSaid);
  CHECK(mac_outside_global_monitor == nil && mac_outside_local_monitor == nil);
  if (!as) return;
  // shown, never made key: watched all the same
  mb_host_window_set_visible(a, 1);
  if (as.view.held) held_shown(as.view);
  CHECK(as.win.isVisible && as.outsideArmed && mac_outside_global_monitor != nil && mac_outside_local_monitor != nil);
  test_focus_panel(as);
  CHECK(as.win.isVisible && as.outsideArmed && !as.blurSaid);
  CHECK(mac_outside_global_monitor != nil && mac_outside_local_monitor != nil);
  NSRect f = as.win.frame;
  NSPoint in = NSMakePoint(NSMidX(f), NSMidY(f)), out = NSMakePoint(NSMaxX(f) + 40, NSMidY(f));

  drain_system_posts();
  mac_outside_click(in, as.win, NO);
  mac_outside_click(in, nil, NO);
  CHECK(test_any_blurs(drain_system_posts()) == 0 && as.outsideArmed);
  // (the tray icon, which opens and closes the panel itself: not outside)
  test_tray_menu(@"\"left\":\"event\",\"symbol\":\"bolt\"");
  NSWindow *tray_win = mac_tray_button_window();
  if (tray_win) {
    mac_outside_click(out, tray_win, NO);
    CHECK(test_blurs_of(drain_system_posts(), a) == 0 && as.outsideArmed);
  }
  mb_host_menu_setup(mb_string_from_ns(@"[]"));

  // outside: one blur; AppKit's resign key after, and more clicks outside, none more
  mac_outside_click(out, nil, YES);
  CHECK(test_blurs_of(drain_system_posts(), a) == 1 && !as.outsideArmed && as.blurSaid);
  CHECK(as.win.isVisible && !as.hiddenByApp && win_slots[@(a)] == as);
  [[NSNotificationCenter defaultCenter] postNotificationName:NSWindowDidResignKeyNotification object:as.win];
  mac_outside_click(out, nil, YES);
  CHECK(test_blurs_of(drain_system_posts(), a) == 0);
  // (still shown, the app keeping it: watched, so a click in it focuses it again)
  CHECK(mac_outside_global_monitor != nil && mac_outside_local_monitor != nil);
  mac_outside_click(in, as.win, NO);
  CHECK(as.outsideArmed && !as.blurSaid && test_any_blurs(drain_system_posts()) == 0);
  mac_outside_click(out, nil, YES);
  CHECK(test_blurs_of(drain_system_posts(), a) == 1);

  // AppKit's own key changes: made key arms it; resigned says the blur (once) and watches no more
  [[NSNotificationCenter defaultCenter] postNotificationName:NSWindowDidBecomeKeyNotification object:as.win];
  CHECK(as.outsideArmed && !as.blurSaid);
  [[NSNotificationCenter defaultCenter] postNotificationName:NSWindowDidResignKeyNotification object:as.win];
  [[NSNotificationCenter defaultCenter] postNotificationName:NSWindowDidResignKeyNotification object:as.win];
  CHECK(test_blurs_of(drain_system_posts(), a) == 1 && !as.outsideArmed && as.blurSaid);
  mac_outside_click(out, nil, YES);
  CHECK(test_blurs_of(drain_system_posts(), a) == 0);
  // (still shown, its blur said: watched for a click in it, focusing it again)
  CHECK(mac_outside_global_monitor != nil && mac_outside_local_monitor != nil);

  // click regions: a click in one reaches the panel (its own); one in its frame they let through is outside
  test_focus_panel(as);
  double region[4] = {0, 0, 40, 40};
  mb_host_window_set_hit_rects(a, region, 1);
  NSPoint corner = [as.win convertPointToScreen:[as.view convertPoint:NSMakePoint(10, 10) toView:nil]];
  mac_outside_click(corner, as.win, NO);
  CHECK(test_blurs_of(drain_system_posts(), a) == 0 && as.outsideArmed);
  mac_outside_click(in, nil, NO);
  CHECK(test_blurs_of(drain_system_posts(), a) == 1);
  mb_host_window_set_hit_rects(a, NULL, 0);
  // clicks let through (window_set_ignores_mouse): outside, wherever
  test_focus_panel(as);
  mb_host_window_set_ignores_mouse(a, 1);
  mac_outside_click(in, nil, NO);
  CHECK(test_blurs_of(drain_system_posts(), a) == 1);
  mb_host_window_set_ignores_mouse(a, 0);
  // another window of the app's over its frame: outside
  test_focus_panel(as);
  NSWindow *over = [[NSWindow alloc] initWithContentRect:f styleMask:NSWindowStyleMaskBorderless
                                                 backing:NSBackingStoreBuffered defer:NO];
  over.releasedWhenClosed = NO;
  mac_outside_click(in, over, NO);
  CHECK(test_blurs_of(drain_system_posts(), a) == 1 && !as.outsideArmed);
  // another app's window over its frame (the global monitor's click, there): outside
  test_focus_panel(as);
  mac_outside_click(in, nil, YES);
  CHECK(test_blurs_of(drain_system_posts(), a) == 1 && !as.outsideArmed);

  // a click outside, the app hiding the panel on it, AppKit's resign key late: one blur only; shown again, watched
  // again, its blur to be said again
  test_focus_panel(as);
  mac_outside_click(out, nil, YES);
  mb_host_window_set_visible(a, 0);
  [[NSNotificationCenter defaultCenter] postNotificationName:NSWindowDidResignKeyNotification object:as.win];
  CHECK(test_blurs_of(drain_system_posts(), a) == 1 && !as.outsideArmed && as.blurSaid);
  CHECK(mac_outside_global_monitor == nil && mac_outside_local_monitor == nil);
  mb_host_window_set_visible(a, 1);
  CHECK(!as.outsideArmed);
  [as.view drawFrame];
  CHECK(as.outsideArmed && !as.blurSaid);
  mac_outside_click(out, nil, YES);
  CHECK(test_blurs_of(drain_system_posts(), a) == 1);

  // two panels: a click in one is outside the other only
  NSString *spec_b = @"{\"panel\":true,\"noActivate\":true,\"visible\":false,\"x\":420,\"y\":120,\"w\":160,\"h\":100}";
  int bw = mb_host_windows(1, 0, mb_string_from_ns(spec_b));
  MBWinSlot *bs = win_slots[@(bw)];
  CHECK(bw > 0 && bs);
  test_focus_panel(as);
  if (bs) test_focus_panel(bs);
  NSRect fb = bs.win.frame;
  mac_outside_click(NSMakePoint(NSMidX(fb), NSMidY(fb)), bs.win, NO);
  NSArray *posts = drain_system_posts();
  CHECK(test_blurs_of(posts, a) == 1 && test_blurs_of(posts, bw) == 0 && bs.outsideArmed);
  // a child window of a panel's is the panel's own
  NSWindow *child = [[NSWindow alloc] initWithContentRect:NSMakeRect(0, 0, 40, 40) styleMask:NSWindowStyleMaskBorderless
                                                  backing:NSBackingStoreBuffered defer:NO];
  child.releasedWhenClosed = NO;
  [bs.win addChildWindow:child ordered:NSWindowAbove];
  mac_outside_click(out, child, NO);
  CHECK(test_blurs_of(drain_system_posts(), bw) == 0 && bs.outsideArmed);
  [bs.win removeChildWindow:child];
  [child orderOut:nil];

  // hidden: watched no more, the monitors gone with the last
  mb_host_window_set_visible(bw, 0);
  // (on an unlocked desktop it is the real key window: AppKit resigns its key as it is hidden, its blur said once)
  CHECK(!bs.outsideArmed);
  CHECK(mac_outside_global_monitor != nil);  // (a: its blur said, still shown)
  mb_host_window_set_visible(a, 0);
  CHECK(!as.outsideArmed && as.blurSaid);
  CHECK(mac_outside_global_monitor == nil && mac_outside_local_monitor == nil);
  NSArray *hide_posts = drain_system_posts();
  CHECK(test_blurs_of(hide_posts, a) == 0);  // (its blur said by the click outside before: not again as it hides)
  CHECK(test_blurs_of(hide_posts, bw) == (bs.blurSaid ? 1 : 0));
  mac_outside_click(out, nil, YES);
  CHECK(test_any_blurs(drain_system_posts()) == 0);

  // "dismissOnOutsideClick": false never watched; true on an activating panel, shown, watched
  int c = mb_host_windows(1, 0, mb_string_from_ns(
      @"{\"panel\":true,\"noActivate\":true,\"dismissOnOutsideClick\":false,\"visible\":false,\"w\":100,\"h\":80}"));
  MBWinSlot *cs = win_slots[@(c)];
  CHECK(c > 0 && cs && cs.outsideDismiss == 0);
  if (cs) test_focus_panel(cs);
  CHECK(!cs.outsideArmed && mac_outside_global_monitor == nil && mac_outside_local_monitor == nil);
  mac_outside_click(NSMakePoint(NSMaxX(cs.win.frame) + 40, 10), nil, YES);
  CHECK(test_blurs_of(drain_system_posts(), c) == 0);
  int d = mb_host_windows(1, 0, mb_string_from_ns(
      @"{\"panel\":true,\"dismissOnOutsideClick\":true,\"visible\":false,\"x\":700,\"y\":120,\"w\":100,\"h\":80}"));
  MBWinSlot *ds = win_slots[@(d)];
  CHECK(d > 0 && ds && ds.outsideDismiss == 1);
  mb_host_window_set_visible(d, 1);
  if (ds.view.held) held_shown(ds.view);
  CHECK(ds.outsideArmed && mac_outside_global_monitor != nil && mac_outside_local_monitor != nil);
  mac_outside_click(out, nil, YES);
  CHECK(test_blurs_of(drain_system_posts(), d) == 1);

  // closed: nothing of them watched, the monitors gone
  mb_host_window_set_visible(a, 1);
  test_focus_panel(as);
  CHECK(mac_outside_global_monitor != nil);
  setenv("INVAR_WINDOW", "1", 1);
  NSArray *opened = @[ @(a), @(bw), @(c), @(d) ];
  for (NSNumber *k in opened) mb_host_windows(3, k.intValue, mb_string_from_ns(@""));
  CHECK(wait_until(^BOOL {
          for (NSNumber *k in opened)
            if (win_slots[k] != nil) return NO;
          return YES;
        }, MB_TEST_WAIT_MOST, "outside-click panels' slots gone as they close", ^NSString * { return slots_left(opened); }));
  unsetenv("INVAR_WINDOW");
  CHECK(mac_outside_global_monitor == nil && mac_outside_local_monitor == nil);
  drain_system_posts();
  mac_outside_click(out, nil, YES);
  CHECK(test_any_blurs(drain_system_posts()) == 0);
  if (before == failed) printf("mac_tray_panel: non-activating panel blur on a click outside ok\n");
}

@interface MockOutsideClickWindow : NSWindow
@property(nonatomic) BOOL mockVisible;
@property(nonatomic) BOOL mockKey;
@property(nonatomic) BOOL mockCanBecomeKey;
@property(nonatomic, weak) NSWindow *mockSheetParent;
@end
@implementation MockOutsideClickWindow
- (BOOL)isVisible { return self.mockVisible; }
- (BOOL)isKeyWindow { return self.mockKey; }
- (BOOL)canBecomeKeyWindow { return self.mockCanBecomeKey; }
- (NSWindow *)sheetParent { return self.mockSheetParent; }
- (void)resignKeyWindow { self.mockKey = NO; }
@end

@interface MockOutsideClickPanel : NSPanel
@property(nonatomic) BOOL mockVisible;
@property(nonatomic) BOOL mockKey;
@property(nonatomic) BOOL mockCanBecomeKey;
@property(nonatomic, weak) NSWindow *mockSheetParent;
@end
@implementation MockOutsideClickPanel
- (BOOL)isVisible { return self.mockVisible; }
- (BOOL)isKeyWindow { return self.mockKey; }
- (BOOL)canBecomeKeyWindow { return self.mockCanBecomeKey; }
- (NSWindow *)sheetParent { return self.mockSheetParent; }
- (void)resignKeyWindow { self.mockKey = NO; }
@end

// Clicking an in-process unparented NSPanel above NSFloatingWindowLevel with no windowController that cannot become key
// and does not belong to any host window (such as the system's input-method candidate bar) while a panel is key, takes
// clicks, and holds active marked text is not outside the panel; failing any single precondition blurs the panel.
// Sheets attached to a panel count as its own window, while sheets attached to another host window count as outside.
static void test_mac_panel_outside_click_ime_candidate(void) {
  int before = failed;
  NSMutableSet<NSNumber *> *created_win_nums = [NSMutableSet set];
  @autoreleasepool {
    mb_text_fn saved_text = mb_cb.text;
    mb_cb.text = non_mod_test_text_cb;
    CHECK(mac_outside_global_monitor == nil && mac_outside_local_monitor == nil);
    NSString *spec_a = @"{\"panel\":true,\"noActivate\":true,\"visible\":false,\"x\":100,\"y\":120,\"w\":200,\"h\":150}";
    NSString *spec_b = @"{\"panel\":true,\"noActivate\":true,\"visible\":false,\"x\":420,\"y\":120,\"w\":160,\"h\":100}";
    int a = mb_host_windows(1, 0, mb_string_from_ns(spec_a));
    int bw = mb_host_windows(1, 0, mb_string_from_ns(spec_b));
    MBWinSlot *as = a > 0 ? win_slots[@(a)] : nil;
    MBWinSlot *bs = bw > 0 ? win_slots[@(bw)] : nil;
    NSWindow *orig_a_win = as ? as.win : nil;
    NSWindow *orig_b_win = bs ? bs.win : nil;
    NSMutableArray<NSWindow *> *mock_wins = [NSMutableArray array];
    NSWindowController *cand_wc = nil;
    NSWindowController *tool_wc = nil;

    void (^track_win)(NSWindow *) = ^(NSWindow *w) {
      if (!w) return;
      [mock_wins addObject:w];
      if (w.windowNumber > 0) [created_win_nums addObject:@(w.windowNumber)];
    };

    CHECK(a > 0 && bw > 0 && as && bs);
    if (!as || !bs) goto cleanup;

    {
      MockOutsideClickWindow *panel_win =
          [[MockOutsideClickWindow alloc] initWithContentRect:NSMakeRect(100, 120, 200, 150)
                                                    styleMask:NSWindowStyleMaskBorderless
                                                      backing:NSBackingStoreBuffered
                                                        defer:NO];
      panel_win.releasedWhenClosed = NO;
      panel_win.mockVisible = YES;
      panel_win.mockCanBecomeKey = YES;
      track_win(panel_win);
      as.win = panel_win;
      as.hiddenByApp = NO;

      // Positive candidate fixture: in-process NSPanel above NSFloatingWindowLevel, no parentWindow, no sheetParent,
      // no windowController, cannot become key, not in win_slots.
      MockOutsideClickPanel *cand =
          [[MockOutsideClickPanel alloc] initWithContentRect:NSMakeRect(340, 180, 220, 28)
                                                   styleMask:NSWindowStyleMaskBorderless
                                                     backing:NSBackingStoreBuffered
                                                       defer:NO];
      cand.releasedWhenClosed = NO;
      cand.mockVisible = YES;
      cand.mockCanBecomeKey = NO;
      cand.level = NSStatusWindowLevel + 1;
      track_win(cand);

      MockOutsideClickPanel *cand_keyable =
          [[MockOutsideClickPanel alloc] initWithContentRect:NSMakeRect(340, 220, 160, 80)
                                                   styleMask:NSWindowStyleMaskBorderless
                                                     backing:NSBackingStoreBuffered
                                                       defer:NO];
      cand_keyable.releasedWhenClosed = NO;
      cand_keyable.mockVisible = YES;
      cand_keyable.mockCanBecomeKey = YES;
      cand_keyable.level = NSStatusWindowLevel + 1;
      track_win(cand_keyable);

      MockOutsideClickWindow *plain_high =
          [[MockOutsideClickWindow alloc] initWithContentRect:NSMakeRect(340, 180, 220, 28)
                                                    styleMask:NSWindowStyleMaskBorderless
                                                      backing:NSBackingStoreBuffered
                                                        defer:NO];
      plain_high.releasedWhenClosed = NO;
      plain_high.mockVisible = YES;
      plain_high.mockCanBecomeKey = NO;
      plain_high.level = NSStatusWindowLevel + 1;
      track_win(plain_high);

      MockOutsideClickWindow *nonhost_root =
          [[MockOutsideClickWindow alloc] initWithContentRect:NSMakeRect(560, 180, 160, 80)
                                                    styleMask:NSWindowStyleMaskBorderless
                                                      backing:NSBackingStoreBuffered
                                                        defer:NO];
      nonhost_root.releasedWhenClosed = NO;
      nonhost_root.mockVisible = YES;
      nonhost_root.mockCanBecomeKey = NO;
      nonhost_root.level = NSNormalWindowLevel;
      track_win(nonhost_root);

      MockOutsideClickWindow *nonhost_child =
          [[MockOutsideClickWindow alloc] initWithContentRect:NSMakeRect(580, 190, 100, 40)
                                                    styleMask:NSWindowStyleMaskBorderless
                                                      backing:NSBackingStoreBuffered
                                                        defer:NO];
      nonhost_child.releasedWhenClosed = NO;
      nonhost_child.mockVisible = YES;
      nonhost_child.mockCanBecomeKey = NO;
      nonhost_child.level = NSNormalWindowLevel;
      track_win(nonhost_child);

      MockOutsideClickPanel *host_panel =
          [[MockOutsideClickPanel alloc] initWithContentRect:NSMakeRect(420, 120, 160, 100)
                                                   styleMask:NSWindowStyleMaskBorderless
                                                     backing:NSBackingStoreBuffered
                                                       defer:NO];
      host_panel.releasedWhenClosed = NO;
      host_panel.mockVisible = YES;
      host_panel.mockCanBecomeKey = NO;
      host_panel.level = NSStatusWindowLevel + 1;
      track_win(host_panel);

      MockOutsideClickWindow *host_child =
          [[MockOutsideClickWindow alloc] initWithContentRect:NSMakeRect(430, 130, 80, 40)
                                                    styleMask:NSWindowStyleMaskBorderless
                                                      backing:NSBackingStoreBuffered
                                                        defer:NO];
      host_child.releasedWhenClosed = NO;
      host_child.mockVisible = YES;
      host_child.mockCanBecomeKey = NO;
      track_win(host_child);

      MockOutsideClickWindow *host_grandchild =
          [[MockOutsideClickWindow alloc] initWithContentRect:NSMakeRect(440, 140, 60, 30)
                                                    styleMask:NSWindowStyleMaskBorderless
                                                      backing:NSBackingStoreBuffered
                                                        defer:NO];
      host_grandchild.releasedWhenClosed = NO;
      host_grandchild.mockVisible = YES;
      host_grandchild.mockCanBecomeKey = NO;
      track_win(host_grandchild);

      MockOutsideClickPanel *own_sheet =
          [[MockOutsideClickPanel alloc] initWithContentRect:NSMakeRect(120, 140, 140, 60)
                                                   styleMask:NSWindowStyleMaskBorderless
                                                     backing:NSBackingStoreBuffered
                                                       defer:NO];
      own_sheet.releasedWhenClosed = NO;
      own_sheet.mockVisible = YES;
      own_sheet.mockCanBecomeKey = NO;
      own_sheet.mockSheetParent = as.win;
      track_win(own_sheet);

      MockOutsideClickWindow *other_host_sheet_win =
          [[MockOutsideClickWindow alloc] initWithContentRect:NSMakeRect(430, 130, 120, 60)
                                                    styleMask:NSWindowStyleMaskBorderless
                                                      backing:NSBackingStoreBuffered
                                                        defer:NO];
      other_host_sheet_win.releasedWhenClosed = NO;
      other_host_sheet_win.mockVisible = YES;
      other_host_sheet_win.mockCanBecomeKey = NO;
      other_host_sheet_win.mockSheetParent = bs.win;
      track_win(other_host_sheet_win);

      MockOutsideClickPanel *other_host_sheet_panel =
          [[MockOutsideClickPanel alloc] initWithContentRect:NSMakeRect(430, 130, 120, 60)
                                                   styleMask:NSWindowStyleMaskBorderless
                                                     backing:NSBackingStoreBuffered
                                                       defer:NO];
      other_host_sheet_panel.releasedWhenClosed = NO;
      other_host_sheet_panel.mockVisible = YES;
      other_host_sheet_panel.mockCanBecomeKey = NO;
      other_host_sheet_panel.level = NSStatusWindowLevel + 1;
      other_host_sheet_panel.mockSheetParent = bs.win;
      track_win(other_host_sheet_panel);

      NSPanel *tool_palette =
          [[NSPanel alloc] initWithContentRect:NSMakeRect(640, 660, 210, 90)
                                     styleMask:NSWindowStyleMaskBorderless
                                       backing:NSBackingStoreBuffered
                                         defer:NO];
      tool_palette.releasedWhenClosed = NO;
      tool_palette.hidesOnDeactivate = NO;
      tool_palette.floatingPanel = YES;
      tool_palette.level = NSFloatingWindowLevel;
      tool_wc = [[NSWindowController alloc] initWithWindow:tool_palette];
      track_win(tool_palette);

      NSPoint out = NSMakePoint(360, 194);
      void (^arm_panel)(void) = ^{
        panel_win.mockKey = YES;
        as.outsideArmed = YES;
        as.blurSaid = NO;
        mac_outside_sync_monitors();
        drain_system_posts();
      };

      // P1: positive fixture (key, composing, takes clicks, unparented NSPanel above NSFloatingWindowLevel,
      // no windowController, cannot become key).
      arm_panel();
      [as.view setMarkedText:@"ni" selectedRange:NSMakeRange(2, 0) replacementRange:NSMakeRange(NSNotFound, 0)];
      CHECK(!as.ignoresMouseEvents && as.win.isKeyWindow && [as.view hasMarkedText]);
      CHECK([cand isKindOfClass:[NSPanel class]] && !cand.parentWindow && !cand.sheetParent &&
            !cand.canBecomeKeyWindow && cand.level > NSFloatingWindowLevel && !cand.windowController);
      mac_outside_click(out, cand, NO);
      CHECK(test_blurs_of(drain_system_posts(), a) == 0 && as.win.isKeyWindow && as.outsideArmed && !as.blurSaid);

      // P2: hit_rects active with pointer outside regions (as.win.ignoresMouseEvents == YES, as.ignoresMouseEvents == NO).
      double region[4] = {0, 0, 5, 5};
      mb_host_window_set_hit_rects(a, region, 1);
      mac_apply_slot_mouse_passthrough(as, out);
      arm_panel();
      CHECK(!as.ignoresMouseEvents && as.win.ignoresMouseEvents && as.win.isKeyWindow && [as.view hasMarkedText]);
      mac_outside_click(out, cand, NO);
      CHECK(test_blurs_of(drain_system_posts(), a) == 0 && as.win.isKeyWindow && as.outsideArmed && !as.blurSaid);
      mb_host_window_set_hit_rects(a, NULL, 0);
      as.win.ignoresMouseEvents = NO;

      // P3: candidate NSPanel at level 20 (lowest level observed across normal/floating/status panels with or without
      // -windowLevel on macOS 27.2.1 Simplified Pinyin) -> inside (no blur).
      cand.level = 20;
      arm_panel();
      CHECK(cand.level == 20 && cand.level > NSFloatingWindowLevel && !cand.windowController);
      mac_outside_click(out, cand, NO);
      CHECK(test_blurs_of(drain_system_posts(), a) == 0 && as.win.isKeyWindow && as.outsideArmed && !as.blurSaid);
      cand.level = NSStatusWindowLevel + 1;

      // N1: same candidate window, not composing -> blur.
      [as.view unmarkText];
      CHECK(![as.view hasMarkedText]);
      arm_panel();
      mac_outside_click(out, cand, NO);
      CHECK(test_blurs_of(drain_system_posts(), a) == 1 && !as.win.isKeyWindow && !as.outsideArmed && as.blurSaid);

      // Restore marked text for the remaining composing checks.
      [as.view setMarkedText:@"ni" selectedRange:NSMakeRange(2, 0) replacementRange:NSMakeRange(NSNotFound, 0)];
      CHECK([as.view hasMarkedText]);

      // N2: marked text present, panel is not the key window -> blur.
      arm_panel();
      panel_win.mockKey = NO;
      CHECK(!as.win.isKeyWindow && [as.view hasMarkedText]);
      mac_outside_click(out, cand, NO);
      CHECK(test_blurs_of(drain_system_posts(), a) == 1 && !as.outsideArmed && as.blurSaid);

      // N3: panel explicitly ignores mouse (window_set_ignores_mouse) -> blur.
      mb_host_window_set_ignores_mouse(a, 1);
      arm_panel();
      CHECK(as.ignoresMouseEvents && as.win.isKeyWindow && [as.view hasMarkedText]);
      mac_outside_click(out, cand, NO);
      CHECK(test_blurs_of(drain_system_posts(), a) == 1 && !as.win.isKeyWindow && !as.outsideArmed && as.blurSaid);
      mb_host_window_set_ignores_mouse(a, 0);

      // N4: ordinary NSWindow (not NSPanel) at level 26, unparented, cannot become key -> blur.
      arm_panel();
      CHECK(![plain_high isKindOfClass:[NSPanel class]] && !plain_high.parentWindow && !plain_high.sheetParent &&
            !plain_high.canBecomeKeyWindow && plain_high.level > NSFloatingWindowLevel && !plain_high.windowController);
      mac_outside_click(out, plain_high, NO);
      CHECK(test_blurs_of(drain_system_posts(), a) == 1 && !as.win.isKeyWindow && !as.outsideArmed && as.blurSaid);

      // N5: candidate NSPanel has a non-host parentWindow -> blur.
      [plain_high addChildWindow:cand ordered:NSWindowAbove];
      cand.level = NSStatusWindowLevel + 1;
      arm_panel();
      CHECK([cand isKindOfClass:[NSPanel class]] && cand.parentWindow == plain_high && !cand.sheetParent &&
            !cand.canBecomeKeyWindow && cand.level > NSFloatingWindowLevel && !cand.windowController);
      mac_outside_click(out, cand, NO);
      CHECK(test_blurs_of(drain_system_posts(), a) == 1 && !as.win.isKeyWindow && !as.outsideArmed && as.blurSaid);
      [plain_high removeChildWindow:cand];
      cand.level = NSStatusWindowLevel + 1;

      // N6: candidate NSPanel has a non-host sheetParent -> blur.
      cand.mockSheetParent = plain_high;
      arm_panel();
      CHECK([cand isKindOfClass:[NSPanel class]] && !cand.parentWindow && cand.sheetParent == plain_high &&
            !cand.canBecomeKeyWindow && cand.level > NSFloatingWindowLevel && !cand.windowController);
      mac_outside_click(out, cand, NO);
      CHECK(test_blurs_of(drain_system_posts(), a) == 1 && !as.win.isKeyWindow && !as.outsideArmed && as.blurSaid);
      cand.mockSheetParent = nil;

      // N7: NSPanel at level 26 that can become key -> blur.
      arm_panel();
      CHECK([cand_keyable isKindOfClass:[NSPanel class]] && cand_keyable.canBecomeKeyWindow &&
            cand_keyable.level > NSFloatingWindowLevel && !cand_keyable.windowController);
      mac_outside_click(out, cand_keyable, NO);
      CHECK(test_blurs_of(drain_system_posts(), a) == 1 && !as.win.isKeyWindow && !as.outsideArmed && as.blurSaid);

      // N8: candidate NSPanel at NSFloatingWindowLevel (on the threshold) -> blur.
      cand.level = NSFloatingWindowLevel;
      arm_panel();
      CHECK(cand.level == NSFloatingWindowLevel && !cand.canBecomeKeyWindow && !cand.windowController);
      mac_outside_click(out, cand, NO);
      CHECK(test_blurs_of(drain_system_posts(), a) == 1 && !as.win.isKeyWindow && !as.outsideArmed && as.blurSaid);
      cand.level = NSStatusWindowLevel + 1;

      // N9: another host slot's root window is an NSPanel at level 26 that cannot become key -> blur.
      bs.win = host_panel;
      arm_panel();
      CHECK([bs.win isKindOfClass:[NSPanel class]] && !bs.win.parentWindow && !bs.win.sheetParent &&
            !bs.win.canBecomeKeyWindow && bs.win.level > NSFloatingWindowLevel && !bs.win.windowController);
      mac_outside_click(out, bs.win, NO);
      CHECK(test_blurs_of(drain_system_posts(), a) == 1 && !as.win.isKeyWindow && !as.outsideArmed && as.blurSaid);
      bs.win = orig_b_win;

      // N10: ewin == nil outside the panel frame -> blur.
      arm_panel();
      CHECK(!NSPointInRect(out, as.win.frame));
      mac_outside_click(out, nil, NO);
      CHECK(test_blurs_of(drain_system_posts(), a) == 1 && !as.win.isKeyWindow && !as.outsideArmed && as.blurSaid);

      // N11: candidate NSPanel at level 26 owned by an NSWindowController -> blur.
      cand_wc = [[NSWindowController alloc] initWithWindow:cand];
      arm_panel();
      CHECK([cand isKindOfClass:[NSPanel class]] && !cand.parentWindow && !cand.sheetParent &&
            !cand.canBecomeKeyWindow && cand.level > NSFloatingWindowLevel && cand.windowController != nil);
      mac_outside_click(out, cand, NO);
      CHECK(test_blurs_of(drain_system_posts(), a) == 1 && !as.win.isKeyWindow && !as.outsideArmed && as.blurSaid);
      cand_wc.window = nil;
      cand_wc = nil;

      // C1: sheet attached to the panel itself, not composing -> inside (no blur).
      [as.view unmarkText];
      arm_panel();
      CHECK(![as.view hasMarkedText] && own_sheet.sheetParent == as.win && !own_sheet.parentWindow);
      mac_outside_click(out, own_sheet, NO);
      CHECK(test_blurs_of(drain_system_posts(), a) == 0 && as.win.isKeyWindow && as.outsideArmed && !as.blurSaid);

      // Restore marked text for C2..C5.
      [as.view setMarkedText:@"ni" selectedRange:NSMakeRange(2, 0) replacementRange:NSMakeRange(NSNotFound, 0)];

      // C2: borderless sheet attached to another host window (ordinary NSWindow and level-26 NSPanel) -> both blur.
      arm_panel();
      CHECK(other_host_sheet_win.sheetParent == bs.win && !other_host_sheet_win.parentWindow &&
            !other_host_sheet_win.canBecomeKeyWindow);
      mac_outside_click(out, other_host_sheet_win, NO);
      CHECK(test_blurs_of(drain_system_posts(), a) == 1 && !as.win.isKeyWindow && !as.outsideArmed && as.blurSaid);

      arm_panel();
      CHECK(other_host_sheet_panel.sheetParent == bs.win && !other_host_sheet_panel.parentWindow &&
            [other_host_sheet_panel isKindOfClass:[NSPanel class]] && !other_host_sheet_panel.canBecomeKeyWindow &&
            other_host_sheet_panel.level > NSFloatingWindowLevel && !other_host_sheet_panel.windowController);
      mac_outside_click(out, other_host_sheet_panel, NO);
      CHECK(test_blurs_of(drain_system_posts(), a) == 1 && !as.win.isKeyWindow && !as.outsideArmed && as.blurSaid);

      // C3: another host window itself, its 1-level child, and its 2-level grandchild (cannot become key) -> all blur.
      arm_panel();
      mac_outside_click(out, bs.win, NO);
      CHECK(test_blurs_of(drain_system_posts(), a) == 1 && !as.win.isKeyWindow && !as.outsideArmed && as.blurSaid);

      [bs.win addChildWindow:host_child ordered:NSWindowAbove];
      [host_child addChildWindow:host_grandchild ordered:NSWindowAbove];
      arm_panel();
      CHECK(host_child.parentWindow == bs.win && !host_child.canBecomeKeyWindow);
      mac_outside_click(out, host_child, NO);
      CHECK(test_blurs_of(drain_system_posts(), a) == 1 && !as.win.isKeyWindow && !as.outsideArmed && as.blurSaid);

      arm_panel();
      CHECK(host_grandchild.parentWindow == host_child && host_child.parentWindow == bs.win &&
            !host_grandchild.canBecomeKeyWindow);
      mac_outside_click(out, host_grandchild, NO);
      CHECK(test_blurs_of(drain_system_posts(), a) == 1 && !as.win.isKeyWindow && !as.outsideArmed && as.blurSaid);
      [host_child removeChildWindow:host_grandchild];
      [bs.win removeChildWindow:host_child];

      // C4: non-host ordinary borderless NSWindow at normal level and a borderless child under it -> both blur.
      arm_panel();
      CHECK(![nonhost_root isKindOfClass:[NSPanel class]] && nonhost_root.level == NSNormalWindowLevel &&
            !nonhost_root.canBecomeKeyWindow);
      mac_outside_click(out, nonhost_root, NO);
      CHECK(test_blurs_of(drain_system_posts(), a) == 1 && !as.win.isKeyWindow && !as.outsideArmed && as.blurSaid);

      [nonhost_root addChildWindow:nonhost_child ordered:NSWindowAbove];
      arm_panel();
      CHECK(nonhost_child.parentWindow == nonhost_root && !nonhost_child.canBecomeKeyWindow);
      mac_outside_click(out, nonhost_child, NO);
      CHECK(test_blurs_of(drain_system_posts(), a) == 1 && !as.win.isKeyWindow && !as.outsideArmed && as.blurSaid);
      [nonhost_root removeChildWindow:nonhost_child];

      // C5: standalone borderless floating tool NSPanel with an NSWindowController -> blur.
      arm_panel();
      CHECK([tool_palette isKindOfClass:[NSPanel class]] && tool_palette.floatingPanel &&
            tool_palette.level == NSFloatingWindowLevel && tool_palette.windowController == tool_wc &&
            !tool_palette.canBecomeKeyWindow && !tool_palette.parentWindow && !tool_palette.sheetParent);
      mac_outside_click(out, tool_palette, NO);
      CHECK(test_blurs_of(drain_system_posts(), a) == 1 && !as.win.isKeyWindow && !as.outsideArmed && as.blurSaid);
    }

  cleanup:
    if (cand_wc) {
      cand_wc.window = nil;
      cand_wc = nil;
    }
    if (tool_wc) {
      tool_wc.window = nil;
      tool_wc = nil;
    }
    if (as) {
      [as.view unmarkText];
      if (orig_a_win) as.win = orig_a_win;
      as.outsideArmed = NO;
      as.blurSaid = NO;
    }
    if (bs && orig_b_win) bs.win = orig_b_win;
    mac_outside_sync_monitors();

    for (NSWindow *mw in mock_wins) {
      if (mw.parentWindow) [mw.parentWindow removeChildWindow:mw];
      for (NSWindow *ch in [mw.childWindows copy]) [mw removeChildWindow:ch];
      if (mw.windowNumber > 0) [created_win_nums addObject:@(mw.windowNumber)];
      [mw orderOut:nil];
      [mw close];
      if ([mw isKindOfClass:[MockOutsideClickWindow class]]) {
        MockOutsideClickWindow *w = (MockOutsideClickWindow *)mw;
        w.mockSheetParent = nil;
        w.mockVisible = NO;
      } else if ([mw isKindOfClass:[MockOutsideClickPanel class]]) {
        MockOutsideClickPanel *p = (MockOutsideClickPanel *)mw;
        p.mockSheetParent = nil;
        p.mockVisible = NO;
      }
    }
    [mock_wins removeAllObjects];

    NSMutableArray<NSNumber *> *opened = [NSMutableArray array];
    if (a > 0) [opened addObject:@(a)];
    if (bw > 0) [opened addObject:@(bw)];
    if (opened.count > 0) {
      setenv("INVAR_WINDOW", "1", 1);
      for (NSNumber *k in opened) mb_host_windows(3, k.intValue, mb_string_from_ns(@""));
      CHECK(wait_until(^BOOL {
              for (NSNumber *k in opened)
                if (win_slots[k] != nil) return NO;
              return YES;
            }, MB_TEST_WAIT_MOST, "ime outside-click panels' slots gone as they close", ^NSString * { return slots_left(opened); }));
      unsetenv("INVAR_WINDOW");
    }
    CHECK(mac_outside_global_monitor == nil && mac_outside_local_monitor == nil);
    drain_system_posts();
    mb_cb.text = saved_text;
  }

  drain_main_queue();
  NSSet *kept = mac_stream_kept_windows(-1);
  int leaked = 0;
  for (NSNumber *wn in created_win_nums)
    if ([kept containsObject:wn]) leaked++;
  CHECK(leaked == 0);
  if (before == failed) printf("mac_tray_panel: outside click on IME candidate window ok\n");
}

@interface MockOutsideClickEvent : NSObject
@property(nonatomic, strong) NSWindow *window;
@property(nonatomic) NSInteger windowNumber;
@property(nonatomic) NSPoint locationInWindow;
@end
@implementation MockOutsideClickEvent
@end

@interface MockOutsideClickOcclusionPanel : MockOutsideClickPanel
@property(nonatomic) NSWindowOcclusionState mockOcclusionState;
@end
@implementation MockOutsideClickOcclusionPanel
- (NSWindowOcclusionState)occlusionState { return self.mockOcclusionState; }
@end

static uint64_t test_outside_fake_clock_ns = 0;
static uint64_t test_outside_read_clock_ns(void) { return test_outside_fake_clock_ns; }

// Global mouse-down events carrying e.window == nil and a windowNumber belonging to one of NSApp's own windows (as seen
// for ViewBridge NSRemoteView panels on macOS 26) must be ignored by the global monitor path even before any local event
// arrives or ~12 ms after insertText: has already closed a remembered candidate panel, while foreign or zero window
// numbers still blur immediately. mac_outside_event_point must also convert window-local coordinates to screen
// coordinates via the resolved windowNumber when e.window == nil.
static void test_mac_panel_outside_click_global_own_window(void) {
  int before = failed;
  NSMutableSet<NSNumber *> *created_win_nums = [NSMutableSet set];
  @autoreleasepool {
    mb_text_fn saved_text = mb_cb.text;
    uint64_t (*saved_clock)(void) = mac_outside_now_ns_fn;
    test_outside_fake_clock_ns = 100ULL * NSEC_PER_SEC;
    mac_outside_now_ns_fn = test_outside_read_clock_ns;
    mb_cb.text = non_mod_test_text_cb;
    CHECK(mac_outside_global_monitor == nil && mac_outside_local_monitor == nil &&
          mac_outside_occlusion_observer == nil);
    NSString *spec_a = @"{\"panel\":true,\"noActivate\":true,\"visible\":false,\"x\":100,\"y\":120,\"w\":200,\"h\":150}";
    int a = mb_host_windows(1, 0, mb_string_from_ns(spec_a));
    MBWinSlot *as = a > 0 ? win_slots[@(a)] : nil;
    NSWindow *orig_a_win = as ? as.win : nil;
    NSMutableArray<NSWindow *> *mock_wins = [NSMutableArray array];
    Method wwn_method = class_getInstanceMethod([NSApplication class], @selector(windowWithWindowNumber:));
    IMP saved_wwn = NULL;
    IMP fake_wwn = NULL;

    void (^track_win)(NSWindow *) = ^(NSWindow *w) {
      if (!w) return;
      [mock_wins addObject:w];
      if (w.windowNumber > 0) [created_win_nums addObject:@(w.windowNumber)];
    };

    CHECK(a > 0 && as && wwn_method != NULL);
    if (!as || !wwn_method) goto cleanup;

    {
      MockOutsideClickWindow *panel_win =
          [[MockOutsideClickWindow alloc] initWithContentRect:NSMakeRect(100, 120, 200, 150)
                                                    styleMask:NSWindowStyleMaskBorderless
                                                      backing:NSBackingStoreBuffered
                                                        defer:NO];
      panel_win.releasedWhenClosed = NO;
      panel_win.mockVisible = YES;
      panel_win.mockCanBecomeKey = YES;
      track_win(panel_win);
      as.win = panel_win;
      as.hiddenByApp = NO;

      MockOutsideClickOcclusionPanel *cand =
          [[MockOutsideClickOcclusionPanel alloc] initWithContentRect:NSMakeRect(340, 180, 220, 28)
                                                            styleMask:NSWindowStyleMaskBorderless
                                                              backing:NSBackingStoreBuffered
                                                                defer:NO];
      cand.releasedWhenClosed = NO;
      cand.mockVisible = YES;
      cand.mockCanBecomeKey = NO;
      cand.mockOcclusionState = NSWindowOcclusionStateVisible;
      cand.level = NSStatusWindowLevel + 1;
      track_win(cand);

      MockOutsideClickOcclusionPanel *non_cand =
          [[MockOutsideClickOcclusionPanel alloc] initWithContentRect:NSMakeRect(360, 240, 180, 40)
                                                            styleMask:NSWindowStyleMaskBorderless
                                                              backing:NSBackingStoreBuffered
                                                                defer:NO];
      non_cand.releasedWhenClosed = NO;
      non_cand.mockVisible = YES;
      non_cand.mockCanBecomeKey = YES;
      non_cand.mockOcclusionState = NSWindowOcclusionStateVisible;
      non_cand.level = NSStatusWindowLevel + 1;
      track_win(non_cand);

      NSInteger cand_wn = cand.windowNumber;
      NSInteger non_cand_wn = non_cand.windowNumber;
      CHECK(cand_wn > 0 && non_cand_wn > 0 && cand_wn != non_cand_wn);
      if (cand_wn <= 0 || non_cand_wn <= 0) goto cleanup;

      __block BOOL cand_alive = YES;
      NSWindow *(*orig_wwn)(id, SEL, NSInteger) = (NSWindow *(*)(id, SEL, NSInteger))method_getImplementation(wwn_method);
      NSInteger foreign_wn = MAX(cand_wn, non_cand_wn) + 100000;
      while (orig_wwn(NSApp, @selector(windowWithWindowNumber:), foreign_wn) != nil) foreign_wn++;

      fake_wwn = imp_implementationWithBlock(^NSWindow *(id app, NSInteger wn) {
        if (wn == cand_wn) return cand_alive ? cand : nil;
        if (wn == non_cand_wn) return nil;
        return orig_wwn(app, @selector(windowWithWindowNumber:), wn);
      });
      saved_wwn = method_setImplementation(wwn_method, fake_wwn);

      void (^arm_panel)(void) = ^{
        panel_win.mockKey = YES;
        as.outsideArmed = YES;
        as.blurSaid = NO;
        mac_outside_sync_monitors();
        drain_system_posts();
      };

      NSPoint local_pt = NSMakePoint(20, 14);
      NSPoint expected_screen_pt = [cand convertPointToScreen:local_pt];
      CHECK(!NSEqualPoints(expected_screen_pt, local_pt));

      MockOutsideClickEvent *own_ev = [[MockOutsideClickEvent alloc] init];
      own_ev.window = nil;
      own_ev.windowNumber = cand_wn;
      own_ev.locationInWindow = local_pt;

      // 1. Coordinate conversion resolves windowNumber when e.window == nil.
      NSPoint got_own_pt = mac_outside_event_point((NSEvent *)own_ev);
      CHECK(NSEqualPoints(got_own_pt, expected_screen_pt));

      MockOutsideClickEvent *direct_ev = [[MockOutsideClickEvent alloc] init];
      direct_ev.window = cand;
      direct_ev.windowNumber = 0;
      direct_ev.locationInWindow = local_pt;
      CHECK(NSEqualPoints(mac_outside_event_point((NSEvent *)direct_ev), expected_screen_pt));

      MockOutsideClickEvent *foreign_ev = [[MockOutsideClickEvent alloc] init];
      foreign_ev.window = nil;
      foreign_ev.windowNumber = foreign_wn;
      foreign_ev.locationInWindow = local_pt;
      CHECK(NSEqualPoints(mac_outside_event_point((NSEvent *)foreign_ev), local_pt));

      MockOutsideClickEvent *zero_ev = [[MockOutsideClickEvent alloc] init];
      zero_ev.window = nil;
      zero_ev.windowNumber = 0;
      zero_ev.locationInWindow = local_pt;
      CHECK(NSEqualPoints(mac_outside_event_point((NSEvent *)zero_ev), local_pt));

      MockOutsideClickEvent *non_cand_ev = [[MockOutsideClickEvent alloc] init];
      non_cand_ev.window = nil;
      non_cand_ev.windowNumber = non_cand_wn;
      non_cand_ev.locationInWindow = local_pt;

      // 2. Global event with e.window == nil and a live in-process windowNumber is ignored (no blur, no
      //    resignKeyWindow), even before any local monitor event arrives.
      arm_panel();
      CHECK(mac_outside_occlusion_observer != nil);
      [as.view setMarkedText:@"ni" selectedRange:NSMakeRange(2, 0) replacementRange:NSMakeRange(NSNotFound, 0)];
      CHECK(mac_outside_event_window((NSEvent *)own_ev) == cand);
      mac_outside_handle_global_event((NSEvent *)own_ev);
      CHECK(test_blurs_of(drain_system_posts(), a) == 0 && as.win.isKeyWindow && as.outsideArmed && !as.blurSaid);

      // 3. Even when not composing, the global handler skips live in-process windowNumber events and leaves the final
      //    inside/outside verdict to the local monitor path.
      [as.view unmarkText];
      arm_panel();
      mac_outside_handle_global_event((NSEvent *)own_ev);
      CHECK(test_blurs_of(drain_system_posts(), a) == 0 && as.win.isKeyWindow && as.outsideArmed && !as.blurSaid);
      mac_outside_click(mac_outside_event_point((NSEvent *)own_ev), cand, NO);
      CHECK(test_blurs_of(drain_system_posts(), a) == 1 && !as.win.isKeyWindow && !as.outsideArmed && as.blurSaid);

      // 4. Global events with windowNumber == 0 or a foreign positive windowNumber still blur and resign key.
      arm_panel();
      CHECK(mac_outside_event_window((NSEvent *)zero_ev) == nil);
      mac_outside_handle_global_event((NSEvent *)zero_ev);
      CHECK(test_blurs_of(drain_system_posts(), a) == 1 && !as.win.isKeyWindow && !as.outsideArmed && as.blurSaid);

      arm_panel();
      CHECK(mac_outside_event_window((NSEvent *)foreign_ev) == nil);
      mac_outside_handle_global_event((NSEvent *)foreign_ev);
      CHECK(test_blurs_of(drain_system_posts(), a) == 1 && !as.win.isKeyWindow && !as.outsideArmed && as.blurSaid);

      // 5. Occlusion remembers candidate window -> 10 s later insertText: commits and destroys candidate -> late
      //    global event 12 ms later with the same windowNumber does not blur; a foreign event 50 ms after commit blurs
      //    immediately.
      arm_panel();
      mac_outside_clear_recent_ime();
      cand_alive = YES;
      [as.view setMarkedText:@"ni" selectedRange:NSMakeRange(2, 0) replacementRange:NSMakeRange(NSNotFound, 0)];
      [[NSNotificationCenter defaultCenter] postNotificationName:NSWindowDidChangeOcclusionStateNotification
                                                          object:cand];
      CHECK(mac_outside_is_recent_ime_window(cand_wn, mac_outside_now_ns()));
      test_outside_fake_clock_ns += 10ULL * NSEC_PER_SEC;
      CHECK(!mac_outside_is_recent_ime_window(cand_wn, mac_outside_now_ns()));
      [as.view insertText:@"你" replacementRange:NSMakeRange(NSNotFound, 0)];
      CHECK(![as.view hasMarkedText]);
      cand_alive = NO;
      test_outside_fake_clock_ns += 12ULL * NSEC_PER_MSEC;
      CHECK(mac_outside_event_window((NSEvent *)own_ev) == nil);
      mac_outside_handle_global_event((NSEvent *)own_ev);
      CHECK(test_blurs_of(drain_system_posts(), a) == 0 && as.win.isKeyWindow && as.outsideArmed && !as.blurSaid);

      test_outside_fake_clock_ns += 38ULL * NSEC_PER_MSEC;
      mac_outside_handle_global_event((NSEvent *)foreign_ev);
      CHECK(test_blurs_of(drain_system_posts(), a) == 1 && !as.win.isKeyWindow && !as.outsideArmed && as.blurSaid);

      // 6. Explicit event_win_num refresh on commit refreshes only the matching entry when present.
      arm_panel();
      mac_outside_clear_recent_ime();
      NSInteger other_cand_wn = cand_wn + 1;
      mac_outside_remember_ime_window(cand_wn, mac_outside_now_ns());
      mac_outside_remember_ime_window(other_cand_wn, mac_outside_now_ns());
      test_outside_fake_clock_ns += 10ULL * NSEC_PER_SEC;
      mac_outside_note_ime_commit(cand_wn);
      CHECK(mac_outside_is_recent_ime_window(cand_wn, mac_outside_now_ns()));
      CHECK(!mac_outside_is_recent_ime_window(other_cand_wn, mac_outside_now_ns()));

      // 6b. Partial-overlap insertText:replacementRange: clears marked state inside prepareReplacement:, yet still
      //     refreshes the remembered candidate windowNumber.
      arm_panel();
      mac_outside_clear_recent_ime();
      cand_alive = YES;
      [as.view setMarkedText:@"abcd" selectedRange:NSMakeRange(4, 0) replacementRange:NSMakeRange(NSNotFound, 0)];
      [[NSNotificationCenter defaultCenter] postNotificationName:NSWindowDidChangeOcclusionStateNotification
                                                          object:cand];
      CHECK(mac_outside_is_recent_ime_window(cand_wn, mac_outside_now_ns()));
      test_outside_fake_clock_ns += 10ULL * NSEC_PER_SEC;
      CHECK(!mac_outside_is_recent_ime_window(cand_wn, mac_outside_now_ns()));
      [as.view insertText:@"X" replacementRange:NSMakeRange(0, 2)];
      CHECK(![as.view hasMarkedText]);
      CHECK(mac_outside_is_recent_ime_window(cand_wn, mac_outside_now_ns()));

      // 7. After the 2 s TTL expires with no refresh, the old candidate windowNumber blurs normally.
      arm_panel();
      mac_outside_clear_recent_ime();
      cand_alive = YES;
      [as.view setMarkedText:@"ni" selectedRange:NSMakeRange(2, 0) replacementRange:NSMakeRange(NSNotFound, 0)];
      [[NSNotificationCenter defaultCenter] postNotificationName:NSWindowDidChangeOcclusionStateNotification
                                                          object:cand];
      CHECK(mac_outside_is_recent_ime_window(cand_wn, mac_outside_now_ns()));
      [as.view unmarkText];
      cand_alive = NO;
      test_outside_fake_clock_ns += 2ULL * NSEC_PER_SEC + 1ULL;
      CHECK(!mac_outside_is_recent_ime_window(cand_wn, mac_outside_now_ns()));
      mac_outside_handle_global_event((NSEvent *)own_ev);
      CHECK(test_blurs_of(drain_system_posts(), a) == 1 && !as.win.isKeyWindow && !as.outsideArmed && as.blurSaid);

      // 8. Monitor teardown clears the ring table so a previously remembered windowNumber no longer matches after
      //    re-arming.
      arm_panel();
      cand_alive = YES;
      [as.view setMarkedText:@"ni" selectedRange:NSMakeRange(2, 0) replacementRange:NSMakeRange(NSNotFound, 0)];
      [[NSNotificationCenter defaultCenter] postNotificationName:NSWindowDidChangeOcclusionStateNotification
                                                          object:cand];
      CHECK(mac_outside_is_recent_ime_window(cand_wn, mac_outside_now_ns()));
      as.outsideArmed = NO;
      as.blurSaid = NO;
      mac_outside_sync_monitors();
      CHECK(mac_outside_global_monitor == nil && mac_outside_local_monitor == nil &&
            mac_outside_occlusion_observer == nil);
      cand_alive = NO;
      arm_panel();
      CHECK(!mac_outside_is_recent_ime_window(cand_wn, mac_outside_now_ns()));
      mac_outside_handle_global_event((NSEvent *)own_ev);
      CHECK(test_blurs_of(drain_system_posts(), a) == 1 && !as.win.isKeyWindow && !as.outsideArmed && as.blurSaid);

      // 9. Non-candidate windows (e.g. a keyable panel) are never recorded in the candidate ring table.
      arm_panel();
      mac_outside_clear_recent_ime();
      [as.view setMarkedText:@"ni" selectedRange:NSMakeRange(2, 0) replacementRange:NSMakeRange(NSNotFound, 0)];
      [[NSNotificationCenter defaultCenter] postNotificationName:NSWindowDidChangeOcclusionStateNotification
                                                          object:non_cand];
      CHECK(!mac_outside_is_recent_ime_window(non_cand_wn, mac_outside_now_ns()));
      mac_outside_handle_global_event((NSEvent *)non_cand_ev);
      CHECK(test_blurs_of(drain_system_posts(), a) == 1 && !as.win.isKeyWindow && !as.outsideArmed && as.blurSaid);
      [as.view unmarkText];
    }

  cleanup:
    mac_outside_now_ns_fn = saved_clock;
    if (wwn_method && saved_wwn) {
      method_setImplementation(wwn_method, saved_wwn);
      saved_wwn = NULL;
    }
    if (fake_wwn) {
      imp_removeBlock(fake_wwn);
      fake_wwn = NULL;
    }
    if (as) {
      [as.view unmarkText];
      if (orig_a_win) as.win = orig_a_win;
      as.outsideArmed = NO;
      as.blurSaid = NO;
    }
    mac_outside_sync_monitors();

    for (NSWindow *mw in mock_wins) {
      if (mw.windowNumber > 0) [created_win_nums addObject:@(mw.windowNumber)];
      [mw orderOut:nil];
      [mw close];
      if ([mw isKindOfClass:[MockOutsideClickWindow class]]) {
        ((MockOutsideClickWindow *)mw).mockVisible = NO;
      } else if ([mw isKindOfClass:[MockOutsideClickPanel class]]) {
        ((MockOutsideClickPanel *)mw).mockVisible = NO;
      }
    }
    [mock_wins removeAllObjects];

    NSMutableArray<NSNumber *> *opened = [NSMutableArray array];
    if (a > 0) [opened addObject:@(a)];
    if (opened.count > 0) {
      setenv("INVAR_WINDOW", "1", 1);
      for (NSNumber *k in opened) mb_host_windows(3, k.intValue, mb_string_from_ns(@""));
      CHECK(wait_until(^BOOL {
              for (NSNumber *k in opened)
                if (win_slots[k] != nil) return NO;
              return YES;
            }, MB_TEST_WAIT_MOST, "global own-window panel slot gone as it closes", ^NSString * { return slots_left(opened); }));
      unsetenv("INVAR_WINDOW");
    }
    CHECK(mac_outside_global_monitor == nil && mac_outside_local_monitor == nil &&
          mac_outside_occlusion_observer == nil);
    drain_system_posts();
    mb_cb.text = saved_text;
  }

  drain_main_queue();
  NSSet *kept = mac_stream_kept_windows(-1);
  int leaked = 0;
  for (NSNumber *wn in created_win_nums)
    if ([kept containsObject:wn]) leaked++;
  CHECK(leaked == 0);
  if (before == failed) printf("mac_tray_panel: global monitor ignores own windowNumber ok\n");
}

static NSArray<NSDictionary *> *test_ext_ime_cg_windows = nil;
static NSString *test_ext_ime_active_bid = nil;
static CGFloat test_ext_ime_main_h = 1080.0;
static pid_t test_ext_ime_self_pid = 4242;
static NSDictionary<NSNumber *, NSDictionary<NSString *, NSString *> *> *test_ext_ime_pids = nil;

static CFArrayRef test_ext_ime_copy_cg_windows(CGWindowListOption option, CGWindowID window_id) {
  if (!test_ext_ime_cg_windows) return NULL;
  if (option & kCGWindowListOptionIncludingWindow) {
    for (NSDictionary *d in test_ext_ime_cg_windows) {
      if ([d[(__bridge NSString *)kCGWindowNumber] unsignedIntValue] == window_id) {
        return (__bridge_retained CFArrayRef)@[d];
      }
    }
    return NULL;
  }
  return (__bridge_retained CFArrayRef)[test_ext_ime_cg_windows copy];
}

static CGFloat test_ext_ime_read_main_h(void) { return test_ext_ime_main_h; }
static NSString *test_ext_ime_read_active_bid(void) { return test_ext_ime_active_bid; }
static pid_t test_ext_ime_read_self_pid(void) { return test_ext_ime_self_pid; }
static BOOL test_ext_ime_read_pid_is_ime(pid_t pid, NSString *active_bid) {
  NSDictionary<NSString *, NSString *> *app = test_ext_ime_pids[@(pid)];
  if (!app) return NO;
  return mac_outside_app_is_input_method(app[@"bid"], app[@"path"], active_bid);
}

static NSDictionary *test_ext_ime_win_dict(NSInteger wn, pid_t pid, int32_t layer, CGRect cg_rect, BOOL onscreen,
                                           double alpha) {
  CFDictionaryRef bounds_ref = CGRectCreateDictionaryRepresentation(cg_rect);
  NSDictionary *d = @{
    (__bridge NSString *)kCGWindowNumber : @(wn),
    (__bridge NSString *)kCGWindowOwnerPID : @(pid),
    (__bridge NSString *)kCGWindowLayer : @(layer),
    (__bridge NSString *)kCGWindowBounds : CFBridgingRelease(bounds_ref),
    (__bridge NSString *)kCGWindowIsOnscreen : @(onscreen),
    (__bridge NSString *)kCGWindowAlpha : @(alpha),
  };
  return d;
}

static void test_mac_panel_outside_click_third_party_ime(void) {
  int before = failed;
  @autoreleasepool {
    mb_text_fn saved_text = mb_cb.text;
    uint64_t (*saved_clock)(void) = mac_outside_now_ns_fn;
    CFArrayRef (*saved_cg)(CGWindowListOption, CGWindowID) = mac_outside_cg_window_info_fn;
    CGFloat (*saved_h)(void) = mac_outside_main_display_height_fn;
    NSString *(*saved_bid)(void) = mac_outside_current_input_source_bundle_id_fn;
    BOOL (*saved_pid)(pid_t, NSString *) = mac_outside_pid_is_input_method_fn;
    pid_t (*saved_self)(void) = mac_outside_self_pid_fn;

    test_outside_fake_clock_ns = 200ULL * NSEC_PER_SEC;
    test_ext_ime_main_h = 1080.0;
    test_ext_ime_self_pid = 4242;
    test_ext_ime_active_bid = @"im.rime.inputmethod.Squirrel";
    test_ext_ime_pids = @{
      @(5001) : @{@"bid" : @"im.rime.inputmethod.Squirrel", @"path" : @"/Library/Input Methods/Squirrel.app"},
      @(5002) : @{@"bid" : @"com.example.other-ime", @"path" : @"/Users/test/Library/Input Methods/OtherIME.app"},
      @(5003) : @{@"bid" : @"com.apple.inputmethod.SCIM", @"path" : @"/System/Library/Input Methods/SCIM.app"},
      @(6001) : @{@"bid" : @"com.apple.finder", @"path" : @"/System/Library/CoreServices/Finder.app"},
      @(6002) : @{@"bid" : @"com.apple.Terminal", @"path" : @"/System/Applications/Utilities/Terminal.app"},
      @(4242) : @{@"bid" : @"im.rime.inputmethod.Squirrel", @"path" : @"/Library/Input Methods/Squirrel.app"},
    };
    test_ext_ime_cg_windows = @[];

    mac_outside_now_ns_fn = test_outside_read_clock_ns;
    mac_outside_cg_window_info_fn = test_ext_ime_copy_cg_windows;
    mac_outside_main_display_height_fn = test_ext_ime_read_main_h;
    mac_outside_current_input_source_bundle_id_fn = test_ext_ime_read_active_bid;
    mac_outside_pid_is_input_method_fn = test_ext_ime_read_pid_is_ime;
    mac_outside_self_pid_fn = test_ext_ime_read_self_pid;
    mb_cb.text = non_mod_test_text_cb;

    CHECK(mac_outside_app_is_input_method(@"im.rime.inputmethod.Squirrel", @"/Applications/Helper.app",
                                          @"im.rime.inputmethod.Squirrel"));
    CHECK(mac_outside_app_is_input_method(@"com.example.ime", @"/Library/Input Methods/Foo.app",
                                          @"im.rime.inputmethod.Squirrel"));
    CHECK(mac_outside_app_is_input_method(@"com.example.ime", @"/Users/test/Library/Input Methods/Foo.app",
                                          @"im.rime.inputmethod.Squirrel"));
    CHECK(mac_outside_app_is_input_method(@"com.apple.inputmethod.SCIM", @"/System/Library/Input Methods/SCIM.app",
                                          @"im.rime.inputmethod.Squirrel"));
    CHECK(!mac_outside_app_is_input_method(@"com.apple.finder", @"/System/Library/CoreServices/Finder.app",
                                           @"im.rime.inputmethod.Squirrel"));

    NSString *spec_a = @"{\"panel\":true,\"noActivate\":true,\"visible\":false,\"x\":100,\"y\":120,\"w\":200,\"h\":150}";
    NSString *spec_b = @"{\"panel\":true,\"noActivate\":true,\"visible\":false,\"x\":420,\"y\":120,\"w\":180,\"h\":120}";
    int a = mb_host_windows(1, 0, mb_string_from_ns(spec_a));
    int b = mb_host_windows(1, 0, mb_string_from_ns(spec_b));
    MBWinSlot *as = a > 0 ? win_slots[@(a)] : nil;
    MBWinSlot *bs = b > 0 ? win_slots[@(b)] : nil;
    NSWindow *orig_a_win = as ? as.win : nil;
    NSWindow *orig_b_win = bs ? bs.win : nil;
    MockOutsideClickWindow *panel_win = nil;
    MockOutsideClickWindow *panel_b_win = nil;

    CHECK(a > 0 && as && b > 0 && bs);
    if (!as || !bs) goto cleanup_ext;

    panel_win = [[MockOutsideClickWindow alloc] initWithContentRect:NSMakeRect(100, 120, 200, 150)
                                                          styleMask:NSWindowStyleMaskBorderless
                                                            backing:NSBackingStoreBuffered
                                                              defer:NO];
    panel_win.releasedWhenClosed = NO;
    panel_win.mockVisible = YES;
    panel_win.mockCanBecomeKey = YES;
    as.win = panel_win;
    as.hiddenByApp = NO;

    panel_b_win = [[MockOutsideClickWindow alloc] initWithContentRect:NSMakeRect(420, 120, 180, 120)
                                                            styleMask:NSWindowStyleMaskBorderless
                                                              backing:NSBackingStoreBuffered
                                                                defer:NO];
    panel_b_win.releasedWhenClosed = NO;
    panel_b_win.mockVisible = YES;
    panel_b_win.mockCanBecomeKey = YES;
    panel_b_win.mockKey = NO;
    bs.win = panel_b_win;
    bs.hiddenByApp = NO;
    bs.outsideArmed = NO;
    bs.blurSaid = NO;

    {
      int32_t floating = CGWindowLevelForKey(kCGFloatingWindowLevelKey);
      int32_t desktop_layer = CGWindowLevelForKey(kCGDesktopWindowLevelKey);
      // Main display height = 1080.
      // Candidate on main display: CG rect (300, 680, 240, 40) -> Cocoa rect (300, 360, 240, 40).
      CGRect cand_cg = CGRectMake(300, 680, 240, 40);
      NSPoint cand_pt = NSMakePoint(350, 380);
      // Candidate on upper secondary display: CG rect (200, -252, 220, 32) -> Cocoa rect (200, 1300, 220, 32).
      CGRect upper_cg = CGRectMake(200, -252, 220, 32);
      // Candidate on lower secondary display: CG rect (100, 1350, 200, 30) -> Cocoa rect (100, -300, 200, 30).
      CGRect lower_cg = CGRectMake(100, 1350, 200, 30);

      NSDictionary *ext_cand = test_ext_ime_win_dict(9101, 5001, floating + 1, cand_cg, YES, 1.0);
      NSDictionary *ext_user_ime = test_ext_ime_win_dict(9102, 5002, floating + 1, cand_cg, YES, 1.0);
      NSDictionary *ext_sys_ime = test_ext_ime_win_dict(9103, 5003, floating + 1, cand_cg, YES, 1.0);
      NSDictionary *ext_floating = test_ext_ime_win_dict(9110, 5001, floating, cand_cg, YES, 1.0);
      NSDictionary *ime_prefs_normal = test_ext_ime_win_dict(9111, 5001, 0, cand_cg, YES, 1.0);
      NSDictionary *ext_floating_offscreen = test_ext_ime_win_dict(9112, 5001, floating, cand_cg, NO, 1.0);
      NSDictionary *ext_floating_offscreen_zero = test_ext_ime_win_dict(9113, 5001, floating, CGRectZero, NO, 0.0);
      NSDictionary *ext_status_bar =
          test_ext_ime_win_dict(9120, 5001, floating, CGRectMake(900, 900, 120, 28), YES, 1.0);
      NSDictionary *finder_normal = test_ext_ime_win_dict(9201, 6001, 0, cand_cg, YES, 1.0);
      NSDictionary *finder_desktop =
          test_ext_ime_win_dict(9206, 6001, desktop_layer, CGRectMake(0, 0, 1920, 1080), YES, 1.0);
      NSDictionary *terminal_high = test_ext_ime_win_dict(9202, 6002, floating + 2, cand_cg, YES, 1.0);
      NSDictionary *self_high = test_ext_ime_win_dict(9203, 4242, floating + 2, cand_cg, YES, 1.0);
      NSDictionary *ext_alpha0 = test_ext_ime_win_dict(9204, 5001, floating + 1, cand_cg, YES, 0.0);
      NSDictionary *ext_offscreen = test_ext_ime_win_dict(9205, 5001, floating + 1, cand_cg, NO, 1.0);
      NSDictionary *ext_upper = test_ext_ime_win_dict(9301, 5001, floating + 1, upper_cg, YES, 1.0);
      NSDictionary *ext_lower = test_ext_ime_win_dict(9302, 5001, floating + 1, lower_cg, YES, 1.0);

      void (^arm_panel)(void) = ^{
        panel_win.mockKey = YES;
        as.ignoresMouseEvents = NO;
        as.outsideArmed = YES;
        as.blurSaid = NO;
        mac_outside_sync_monitors();
        drain_system_posts();
      };
      MockOutsideClickEvent *(^make_ev)(NSInteger, NSPoint) = ^MockOutsideClickEvent *(NSInteger wn, NSPoint pt) {
        MockOutsideClickEvent *ev = [[MockOutsideClickEvent alloc] init];
        ev.window = nil;
        ev.windowNumber = wn;
        ev.locationInWindow = pt;
        return ev;
      };

      // 1. Order A (hasMarkedText == YES): live external IME candidate allowed for windowNumber > 0 and == 0,
      //    matching active bundle ID as well as user/system "/Input Methods/" paths.
      arm_panel();
      mac_outside_clear_recent_ime();
      test_ext_ime_cg_windows = @[ext_cand];
      [as.view setMarkedText:@"ni" selectedRange:NSMakeRange(2, 0) replacementRange:NSMakeRange(NSNotFound, 0)];
      mac_outside_handle_global_event((NSEvent *)make_ev(9101, cand_pt));
      CHECK(test_blurs_of(drain_system_posts(), a) == 0 && as.win.isKeyWindow && as.outsideArmed && !as.blurSaid);

      mac_outside_clear_recent_ime();
      mac_outside_handle_global_event((NSEvent *)make_ev(0, cand_pt));
      CHECK(test_blurs_of(drain_system_posts(), a) == 0 && as.win.isKeyWindow && as.outsideArmed && !as.blurSaid);
      CHECK(mac_outside_is_recent_ext_ime_window(9101, mac_outside_now_ns()));

      mac_outside_clear_recent_ime();
      test_ext_ime_cg_windows = @[ext_user_ime];
      mac_outside_handle_global_event((NSEvent *)make_ev(9102, cand_pt));
      CHECK(test_blurs_of(drain_system_posts(), a) == 0 && as.outsideArmed);

      mac_outside_clear_recent_ime();
      test_ext_ime_cg_windows = @[ext_sys_ime];
      mac_outside_handle_global_event((NSEvent *)make_ev(0, cand_pt));
      CHECK(test_blurs_of(drain_system_posts(), a) == 0 && as.outsideArmed);

      // 2. Order B (snapshot at setMarkedText:, candidate closes, insertText: commits, mouseDown arrives 10 ms later):
      //    allowed for both remembered windowNumber > 0, unseen windowNumber > 0 (CG nil), and windowNumber == 0.
      arm_panel();
      mac_outside_clear_recent_ime();
      test_ext_ime_cg_windows = @[ext_cand];
      [as.view setMarkedText:@"nihao" selectedRange:NSMakeRange(5, 0) replacementRange:NSMakeRange(NSNotFound, 0)];
      CHECK(mac_outside_is_recent_ext_ime_window(9101, mac_outside_now_ns()));
      test_ext_ime_cg_windows = @[finder_normal];
      test_outside_fake_clock_ns += 5ULL * NSEC_PER_SEC;  // user paused > 2 s reading candidates before clicking
      [as.view insertText:@"\u4f60\u597d" replacementRange:NSMakeRange(NSNotFound, 0)];
      CHECK(![as.view hasMarkedText]);
      test_outside_fake_clock_ns += 10ULL * NSEC_PER_MSEC;
      mac_outside_handle_global_event((NSEvent *)make_ev(9101, cand_pt));
      CHECK(test_blurs_of(drain_system_posts(), a) == 0 && as.outsideArmed && !as.blurSaid);

      mac_outside_handle_global_event((NSEvent *)make_ev(0, cand_pt));
      CHECK(test_blurs_of(drain_system_posts(), a) == 0 && as.outsideArmed && !as.blurSaid);

      mac_outside_handle_global_event((NSEvent *)make_ev(9999, cand_pt));
      CHECK(test_blurs_of(drain_system_posts(), a) == 0 && as.outsideArmed && !as.blurSaid);

      // Second click of a double-click 120 ms after commit still stays open.
      test_outside_fake_clock_ns += 110ULL * NSEC_PER_MSEC;
      mac_outside_handle_global_event((NSEvent *)make_ev(0, cand_pt));
      CHECK(test_blurs_of(drain_system_posts(), a) == 0 && as.outsideArmed && !as.blurSaid);

      // Exact 250 ms commit grace boundary passes; 251 ms blurs.
      test_outside_fake_clock_ns += 130ULL * NSEC_PER_MSEC;
      mac_outside_handle_global_event((NSEvent *)make_ev(0, cand_pt));
      CHECK(test_blurs_of(drain_system_posts(), a) == 0 && as.outsideArmed && !as.blurSaid);

      test_outside_fake_clock_ns += 1ULL;
      mac_outside_handle_global_event((NSEvent *)make_ev(0, cand_pt));
      CHECK(test_blurs_of(drain_system_posts(), a) == 1 && !as.win.isKeyWindow && !as.outsideArmed && as.blurSaid);

      // 3. Order B snapshot taken at insertText: (candidate window appeared after first setMarkedText:).
      arm_panel();
      mac_outside_clear_recent_ime();
      test_ext_ime_cg_windows = @[];
      [as.view setMarkedText:@"a" selectedRange:NSMakeRange(1, 0) replacementRange:NSMakeRange(NSNotFound, 0)];
      test_ext_ime_cg_windows = @[ext_cand];
      [as.view insertText:@"\u554a" replacementRange:NSMakeRange(NSNotFound, 0)];
      test_ext_ime_cg_windows = @[];
      test_outside_fake_clock_ns += 10ULL * NSEC_PER_MSEC;
      mac_outside_handle_global_event((NSEvent *)make_ev(0, cand_pt));
      CHECK(test_blurs_of(drain_system_posts(), a) == 0 && as.outsideArmed && !as.blurSaid);

      // Click outside candidate rect 10 ms after commit blurs immediately.
      mac_outside_handle_global_event((NSEvent *)make_ev(0, NSMakePoint(50, 50)));
      CHECK(test_blurs_of(drain_system_posts(), a) == 1 && !as.win.isKeyWindow && !as.outsideArmed && as.blurSaid);

      // 3b. Order B with empty snapshot (async-shown candidate ordered out before insertText:):
      //     windowNumber > 0 returning kCGWindowIsOnscreen == NO (or alpha == 0 with zeroed bounds) at
      //     kCGFloatingWindowLevel is allowed inside recent_commit, remembering only win_num when bounds are empty.
      arm_panel();
      mac_outside_clear_recent_ime();
      test_ext_ime_cg_windows = @[];
      [as.view setMarkedText:@"y" selectedRange:NSMakeRange(1, 0) replacementRange:NSMakeRange(NSNotFound, 0)];
      [as.view insertText:@"\u6709" replacementRange:NSMakeRange(NSNotFound, 0)];
      test_ext_ime_cg_windows = @[ext_floating_offscreen];
      test_outside_fake_clock_ns += 10ULL * NSEC_PER_MSEC;
      mac_outside_handle_global_event((NSEvent *)make_ev(9112, cand_pt));
      CHECK(test_blurs_of(drain_system_posts(), a) == 0 && as.outsideArmed && !as.blurSaid);
      CHECK(mac_outside_is_recent_ext_ime_window(9112, mac_outside_now_ns()));

      mac_outside_clear_recent_ime();
      test_ext_ime_cg_windows = @[];
      [as.view setMarkedText:@"z" selectedRange:NSMakeRange(1, 0) replacementRange:NSMakeRange(NSNotFound, 0)];
      [as.view insertText:@"\u5728" replacementRange:NSMakeRange(NSNotFound, 0)];
      test_ext_ime_cg_windows = @[ext_floating_offscreen_zero];
      test_outside_fake_clock_ns += 10ULL * NSEC_PER_MSEC;
      mac_outside_handle_global_event((NSEvent *)make_ev(9113, cand_pt));
      CHECK(test_blurs_of(drain_system_posts(), a) == 0 && as.outsideArmed && !as.blurSaid);
      CHECK(mac_outside_is_recent_ext_ime_window(9113, mac_outside_now_ns()));
      CHECK(!mac_outside_point_in_recent_ext_ime(cand_pt, mac_outside_now_ns()));

      // 3c. Double-click second click <= 250 ms landing on desktop wallpaper (kCGDesktopWindowLevel, win_num > 0):
      //     allowed at the remembered candidate point, blurs outside the candidate rect, and blurs on a normal-layer
      //     application window at the same point.
      arm_panel();
      mac_outside_clear_recent_ime();
      test_ext_ime_cg_windows = @[ext_floating];
      [as.view setMarkedText:@"d" selectedRange:NSMakeRange(1, 0) replacementRange:NSMakeRange(NSNotFound, 0)];
      [as.view insertText:@"\u7684" replacementRange:NSMakeRange(NSNotFound, 0)];
      test_ext_ime_cg_windows = @[finder_desktop, finder_normal];
      test_outside_fake_clock_ns += 80ULL * NSEC_PER_MSEC;
      mac_outside_handle_global_event((NSEvent *)make_ev(9206, cand_pt));
      CHECK(test_blurs_of(drain_system_posts(), a) == 0 && as.outsideArmed && !as.blurSaid);

      mac_outside_handle_global_event((NSEvent *)make_ev(9206, NSMakePoint(50, 50)));
      CHECK(test_blurs_of(drain_system_posts(), a) == 1 && !as.win.isKeyWindow && !as.outsideArmed && as.blurSaid);

      arm_panel();
      mac_outside_clear_recent_ime();
      test_ext_ime_cg_windows = @[ext_floating];
      [as.view setMarkedText:@"d" selectedRange:NSMakeRange(1, 0) replacementRange:NSMakeRange(NSNotFound, 0)];
      [as.view insertText:@"\u7684" replacementRange:NSMakeRange(NSNotFound, 0)];
      test_ext_ime_cg_windows = @[finder_normal];
      test_outside_fake_clock_ns += 80ULL * NSEC_PER_MSEC;
      mac_outside_handle_global_event((NSEvent *)make_ev(9201, cand_pt));
      CHECK(test_blurs_of(drain_system_posts(), a) == 1 && !as.win.isKeyWindow && !as.outsideArmed && as.blurSaid);

      // 3d. Order B with a persistent floating IME status bar (9120) still on screen when candidate (9101) closes:
      //     commit must merge rather than wiping 9101, and refresh seen_ns even past the 2 s TTL so both wn == 0 (in
      //     candidate rect) and wn == 9101 (already removed from CG list) keep the panel open 10 ms later.
      arm_panel();
      mac_outside_clear_recent_ime();
      test_ext_ime_cg_windows = @[ext_cand, ext_status_bar];
      [as.view setMarkedText:@"s" selectedRange:NSMakeRange(1, 0) replacementRange:NSMakeRange(NSNotFound, 0)];
      CHECK(mac_outside_is_recent_ext_ime_window(9101, mac_outside_now_ns()));
      CHECK(mac_outside_is_recent_ext_ime_window(9120, mac_outside_now_ns()));
      test_ext_ime_cg_windows = @[ext_status_bar, finder_normal];
      test_outside_fake_clock_ns += 5ULL * NSEC_PER_SEC;
      [as.view insertText:@"\u662f" replacementRange:NSMakeRange(NSNotFound, 0)];
      test_outside_fake_clock_ns += 10ULL * NSEC_PER_MSEC;
      CHECK(mac_outside_is_recent_ext_ime_window(9101, mac_outside_now_ns()));
      mac_outside_handle_global_event((NSEvent *)make_ev(0, cand_pt));
      CHECK(test_blurs_of(drain_system_posts(), a) == 0 && as.outsideArmed && !as.blurSaid);
      mac_outside_handle_global_event((NSEvent *)make_ev(9101, cand_pt));
      CHECK(test_blurs_of(drain_system_posts(), a) == 0 && as.outsideArmed && !as.blurSaid);

      // 4. Level threshold and negative cases:
      //    kCGFloatingWindowLevel (3) candidate windows are allowed in Order A (wn > 0 and == 0), while
      //    normal-layer (0) IME preferences windows blur even within 250 ms post-commit grace on overlapping rect.
      arm_panel();
      mac_outside_clear_recent_ime();
      test_ext_ime_cg_windows = @[ext_floating];
      [as.view setMarkedText:@"f" selectedRange:NSMakeRange(1, 0) replacementRange:NSMakeRange(NSNotFound, 0)];
      mac_outside_handle_global_event((NSEvent *)make_ev(9110, cand_pt));
      CHECK(test_blurs_of(drain_system_posts(), a) == 0 && as.outsideArmed && !as.blurSaid);
      mac_outside_clear_recent_ime();
      mac_outside_handle_global_event((NSEvent *)make_ev(0, cand_pt));
      CHECK(test_blurs_of(drain_system_posts(), a) == 0 && as.outsideArmed && !as.blurSaid);

      arm_panel();
      mac_outside_clear_recent_ime();
      test_ext_ime_cg_windows = @[ext_cand];
      [as.view setMarkedText:@"b" selectedRange:NSMakeRange(1, 0) replacementRange:NSMakeRange(NSNotFound, 0)];
      test_ext_ime_cg_windows = @[ime_prefs_normal];
      [as.view insertText:@"\u4e0d" replacementRange:NSMakeRange(NSNotFound, 0)];
      test_outside_fake_clock_ns += 10ULL * NSEC_PER_MSEC;
      mac_outside_handle_global_event((NSEvent *)make_ev(9111, cand_pt));
      CHECK(test_blurs_of(drain_system_posts(), a) == 1 && !as.outsideArmed && as.blurSaid);

      arm_panel();
      mac_outside_clear_recent_ime();
      [as.view setMarkedText:@"c" selectedRange:NSMakeRange(1, 0) replacementRange:NSMakeRange(NSNotFound, 0)];
      test_ext_ime_cg_windows = @[ime_prefs_normal];
      mac_outside_handle_global_event((NSEvent *)make_ev(9111, cand_pt));
      CHECK(test_blurs_of(drain_system_posts(), a) == 1 && !as.outsideArmed && as.blurSaid);

      arm_panel();
      mac_outside_clear_recent_ime();
      [as.view setMarkedText:@"c" selectedRange:NSMakeRange(1, 0) replacementRange:NSMakeRange(NSNotFound, 0)];
      test_ext_ime_cg_windows = @[ime_prefs_normal];
      mac_outside_handle_global_event((NSEvent *)make_ev(0, cand_pt));
      CHECK(test_blurs_of(drain_system_posts(), a) == 1 && !as.outsideArmed && as.blurSaid);

      arm_panel();
      mac_outside_clear_recent_ime();
      [as.view setMarkedText:@"d" selectedRange:NSMakeRange(1, 0) replacementRange:NSMakeRange(NSNotFound, 0)];
      test_ext_ime_cg_windows = @[finder_normal];
      mac_outside_handle_global_event((NSEvent *)make_ev(9201, cand_pt));
      CHECK(test_blurs_of(drain_system_posts(), a) == 1 && !as.outsideArmed && as.blurSaid);

      arm_panel();
      mac_outside_clear_recent_ime();
      [as.view setMarkedText:@"e" selectedRange:NSMakeRange(1, 0) replacementRange:NSMakeRange(NSNotFound, 0)];
      test_ext_ime_cg_windows = @[terminal_high];
      mac_outside_handle_global_event((NSEvent *)make_ev(9202, cand_pt));
      CHECK(test_blurs_of(drain_system_posts(), a) == 1 && !as.outsideArmed && as.blurSaid);

      arm_panel();
      mac_outside_clear_recent_ime();
      [as.view setMarkedText:@"f" selectedRange:NSMakeRange(1, 0) replacementRange:NSMakeRange(NSNotFound, 0)];
      test_ext_ime_cg_windows = @[terminal_high];
      mac_outside_handle_global_event((NSEvent *)make_ev(0, cand_pt));
      CHECK(test_blurs_of(drain_system_posts(), a) == 1 && !as.outsideArmed && as.blurSaid);

      // Self PID must never match even with high layer and matching bundle ID.
      arm_panel();
      mac_outside_clear_recent_ime();
      [as.view setMarkedText:@"g" selectedRange:NSMakeRange(1, 0) replacementRange:NSMakeRange(NSNotFound, 0)];
      test_ext_ime_cg_windows = @[self_high];
      mac_outside_handle_global_event((NSEvent *)make_ev(9203, cand_pt));
      CHECK(test_blurs_of(drain_system_posts(), a) == 1 && !as.outsideArmed && as.blurSaid);

      // Invisible / offscreen candidate windows must blur in Order A.
      arm_panel();
      mac_outside_clear_recent_ime();
      [as.view setMarkedText:@"h" selectedRange:NSMakeRange(1, 0) replacementRange:NSMakeRange(NSNotFound, 0)];
      test_ext_ime_cg_windows = @[ext_alpha0];
      mac_outside_handle_global_event((NSEvent *)make_ev(9204, cand_pt));
      CHECK(test_blurs_of(drain_system_posts(), a) == 1 && !as.outsideArmed && as.blurSaid);

      arm_panel();
      mac_outside_clear_recent_ime();
      [as.view setMarkedText:@"h" selectedRange:NSMakeRange(1, 0) replacementRange:NSMakeRange(NSNotFound, 0)];
      test_ext_ime_cg_windows = @[ext_offscreen];
      mac_outside_handle_global_event((NSEvent *)make_ev(9205, cand_pt));
      CHECK(test_blurs_of(drain_system_posts(), a) == 1 && !as.outsideArmed && as.blurSaid);

      // Offscreen floating IME candidate must also blur when !recent_commit even with hasMarkedText == YES.
      arm_panel();
      mac_outside_clear_recent_ime();
      [as.view setMarkedText:@"h" selectedRange:NSMakeRange(1, 0) replacementRange:NSMakeRange(NSNotFound, 0)];
      test_ext_ime_cg_windows = @[ext_floating_offscreen];
      mac_outside_handle_global_event((NSEvent *)make_ev(9112, cand_pt));
      CHECK(test_blurs_of(drain_system_posts(), a) == 1 && !as.outsideArmed && as.blurSaid);

      // Front-to-back hit-testing stops at Finder on top of the candidate window.
      arm_panel();
      mac_outside_clear_recent_ime();
      [as.view setMarkedText:@"i" selectedRange:NSMakeRange(1, 0) replacementRange:NSMakeRange(NSNotFound, 0)];
      test_ext_ime_cg_windows = @[finder_normal, ext_cand];
      mac_outside_handle_global_event((NSEvent *)make_ev(0, cand_pt));
      CHECK(test_blurs_of(drain_system_posts(), a) == 1 && !as.outsideArmed && as.blurSaid);

      // 5. Negative: non-key or ignoresMouseEvents=YES panel disables external IME allowance (Order A and Order B).
      arm_panel();
      mac_outside_clear_recent_ime();
      test_ext_ime_cg_windows = @[ext_cand];
      [as.view setMarkedText:@"j" selectedRange:NSMakeRange(1, 0) replacementRange:NSMakeRange(NSNotFound, 0)];
      panel_win.mockKey = NO;
      mac_outside_handle_global_event((NSEvent *)make_ev(9101, cand_pt));
      CHECK(test_blurs_of(drain_system_posts(), a) == 1 && !as.outsideArmed && as.blurSaid);

      arm_panel();
      mac_outside_clear_recent_ime();
      [as.view setMarkedText:@"k" selectedRange:NSMakeRange(1, 0) replacementRange:NSMakeRange(NSNotFound, 0)];
      as.ignoresMouseEvents = YES;
      mac_outside_handle_global_event((NSEvent *)make_ev(9101, cand_pt));
      CHECK(test_blurs_of(drain_system_posts(), a) == 1 && !as.outsideArmed && as.blurSaid);

      arm_panel();
      mac_outside_clear_recent_ime();
      test_ext_ime_cg_windows = @[ext_cand];
      [as.view setMarkedText:@"l" selectedRange:NSMakeRange(1, 0) replacementRange:NSMakeRange(NSNotFound, 0)];
      [as.view insertText:@"\u4e86" replacementRange:NSMakeRange(NSNotFound, 0)];
      test_ext_ime_cg_windows = @[];
      test_outside_fake_clock_ns += 10ULL * NSEC_PER_MSEC;
      as.ignoresMouseEvents = YES;
      mac_outside_handle_global_event((NSEvent *)make_ev(0, cand_pt));
      CHECK(test_blurs_of(drain_system_posts(), a) == 1 && !as.outsideArmed && as.blurSaid);

      // 6. Disarm clears snapshot and commit grace timestamp, including when a second non-key panel keeps monitors live.
      arm_panel();
      mac_outside_clear_recent_ime();
      test_ext_ime_cg_windows = @[ext_cand];
      [as.view setMarkedText:@"m" selectedRange:NSMakeRange(1, 0) replacementRange:NSMakeRange(NSNotFound, 0)];
      [as.view insertText:@"\u5417" replacementRange:NSMakeRange(NSNotFound, 0)];
      CHECK(mac_outside_is_recent_ext_ime_window(9101, mac_outside_now_ns()));
      CHECK(mac_outside_has_recent_ime_commit(mac_outside_now_ns()));
      mac_outside_disarm(as);
      CHECK(!mac_outside_is_recent_ext_ime_window(9101, mac_outside_now_ns()));
      CHECK(!mac_outside_has_recent_ime_commit(mac_outside_now_ns()));
      test_ext_ime_cg_windows = @[];
      arm_panel();
      test_outside_fake_clock_ns += 10ULL * NSEC_PER_MSEC;
      mac_outside_handle_global_event((NSEvent *)make_ev(0, cand_pt));
      CHECK(test_blurs_of(drain_system_posts(), a) == 1 && !as.outsideArmed && as.blurSaid);

      // Two-panel disarm: A is key, B is non-key and stays watched so monitors are not torn down.
      arm_panel();
      bs.outsideArmed = YES;
      bs.blurSaid = NO;
      panel_b_win.mockKey = NO;
      mac_outside_sync_monitors();
      mac_outside_clear_recent_ime();
      test_ext_ime_cg_windows = @[ext_cand];
      [as.view setMarkedText:@"n" selectedRange:NSMakeRange(1, 0) replacementRange:NSMakeRange(NSNotFound, 0)];
      [as.view insertText:@"\u5462" replacementRange:NSMakeRange(NSNotFound, 0)];
      CHECK(mac_outside_is_recent_ext_ime_window(9101, mac_outside_now_ns()));
      CHECK(mac_outside_has_recent_ime_commit(mac_outside_now_ns()));
      mac_outside_disarm(as);
      CHECK(mac_outside_global_monitor != nil);
      CHECK(!mac_outside_is_recent_ext_ime_window(9101, mac_outside_now_ns()));
      CHECK(!mac_outside_has_recent_ime_commit(mac_outside_now_ns()));
      bs.outsideArmed = NO;
      bs.blurSaid = NO;
      mac_outside_sync_monitors();
      CHECK(mac_outside_global_monitor == nil);

      // 7. Multi-display Y-axis conversion boundaries (above & below main display).
      // Upper display: CG (200, -252, 220, 32) <-> Cocoa (200, 1300, 220, 32), half-open [1300, 1332).
      arm_panel();
      mac_outside_clear_recent_ime();
      test_ext_ime_cg_windows = @[ext_upper];
      [as.view setMarkedText:@"u" selectedRange:NSMakeRange(1, 0) replacementRange:NSMakeRange(NSNotFound, 0)];
      mac_outside_handle_global_event((NSEvent *)make_ev(0, NSMakePoint(200, 1300)));
      CHECK(test_blurs_of(drain_system_posts(), a) == 0 && as.outsideArmed);
      mac_outside_handle_global_event((NSEvent *)make_ev(0, NSMakePoint(419, 1331)));
      CHECK(test_blurs_of(drain_system_posts(), a) == 0 && as.outsideArmed);
      // 1 pt below bottom edge blurs in Order A.
      mac_outside_handle_global_event((NSEvent *)make_ev(0, NSMakePoint(250, 1299)));
      CHECK(test_blurs_of(drain_system_posts(), a) == 1 && !as.outsideArmed && as.blurSaid);

      // Top exclusive boundary (y = 1332) blurs in Order A.
      arm_panel();
      mac_outside_handle_global_event((NSEvent *)make_ev(0, NSMakePoint(250, 1332)));
      CHECK(test_blurs_of(drain_system_posts(), a) == 1 && !as.outsideArmed && as.blurSaid);

      // Order B on upper display using remembered Cocoa rect [1300, 1332).
      arm_panel();
      mac_outside_clear_recent_ime();
      test_ext_ime_cg_windows = @[ext_upper];
      [as.view setMarkedText:@"u" selectedRange:NSMakeRange(1, 0) replacementRange:NSMakeRange(NSNotFound, 0)];
      [as.view insertText:@"\u4e0a" replacementRange:NSMakeRange(NSNotFound, 0)];
      test_ext_ime_cg_windows = @[];
      test_outside_fake_clock_ns += 10ULL * NSEC_PER_MSEC;
      mac_outside_handle_global_event((NSEvent *)make_ev(0, NSMakePoint(200, 1300)));
      CHECK(test_blurs_of(drain_system_posts(), a) == 0 && as.outsideArmed);
      mac_outside_handle_global_event((NSEvent *)make_ev(0, NSMakePoint(419, 1331)));
      CHECK(test_blurs_of(drain_system_posts(), a) == 0 && as.outsideArmed);
      mac_outside_handle_global_event((NSEvent *)make_ev(0, NSMakePoint(200, 1332)));
      CHECK(test_blurs_of(drain_system_posts(), a) == 1 && !as.outsideArmed && as.blurSaid);

      // Lower display: CG (100, 1350, 200, 30) <-> Cocoa (100, -300, 200, 30).
      arm_panel();
      mac_outside_clear_recent_ime();
      test_ext_ime_cg_windows = @[ext_lower];
      [as.view setMarkedText:@"l" selectedRange:NSMakeRange(1, 0) replacementRange:NSMakeRange(NSNotFound, 0)];
      mac_outside_handle_global_event((NSEvent *)make_ev(0, NSMakePoint(150, -285)));
      CHECK(test_blurs_of(drain_system_posts(), a) == 0 && as.outsideArmed);
      mac_outside_handle_global_event((NSEvent *)make_ev(0, NSMakePoint(150, -301)));
      CHECK(test_blurs_of(drain_system_posts(), a) == 1 && !as.outsideArmed && as.blurSaid);
      [as.view unmarkText];
    }

  cleanup_ext:
    mac_outside_now_ns_fn = saved_clock;
    mac_outside_cg_window_info_fn = saved_cg;
    mac_outside_main_display_height_fn = saved_h;
    mac_outside_current_input_source_bundle_id_fn = saved_bid;
    mac_outside_pid_is_input_method_fn = saved_pid;
    mac_outside_self_pid_fn = saved_self;
    test_ext_ime_cg_windows = nil;
    test_ext_ime_active_bid = nil;
    test_ext_ime_pids = nil;

    if (as) {
      [as.view unmarkText];
      if (orig_a_win) as.win = orig_a_win;
      as.ignoresMouseEvents = NO;
      as.outsideArmed = NO;
      as.blurSaid = NO;
    }
    if (bs) {
      if (orig_b_win) bs.win = orig_b_win;
      bs.ignoresMouseEvents = NO;
      bs.outsideArmed = NO;
      bs.blurSaid = NO;
    }
    mac_outside_sync_monitors();
    if (panel_win) {
      [panel_win orderOut:nil];
      [panel_win close];
      panel_win.mockVisible = NO;
    }
    if (panel_b_win) {
      [panel_b_win orderOut:nil];
      [panel_b_win close];
      panel_b_win.mockVisible = NO;
    }
    NSMutableArray<NSNumber *> *opened = [NSMutableArray array];
    if (a > 0) [opened addObject:@(a)];
    if (b > 0) [opened addObject:@(b)];
    if (opened.count > 0) {
      setenv("INVAR_WINDOW", "1", 1);
      for (NSNumber *k in opened) mb_host_windows(3, k.intValue, mb_string_from_ns(@""));
      CHECK(wait_until(^BOOL {
              for (NSNumber *k in opened)
                if (win_slots[k] != nil) return NO;
              return YES;
            }, MB_TEST_WAIT_MOST, "third-party IME panel slots gone as they close",
            ^NSString * { return slots_left(opened); }));
      unsetenv("INVAR_WINDOW");
    }
    CHECK(mac_outside_global_monitor == nil && mac_outside_local_monitor == nil &&
          mac_outside_occlusion_observer == nil);
    drain_system_posts();
    mb_cb.text = saved_text;
  }
  drain_main_queue();
  if (before == failed) printf("mac_tray_panel: outside click on third-party IME candidate window ok\n");
}

// What a display stream still sees of the app: every window but those kept out of capture and the owner's own,
// given to the running streams again as windows open, close or are kept out or no longer.
static NSDictionary *test_mc_win(id owner, id pid, id layer, double x, double y, double w, double h) {
  NSMutableDictionary *d = [NSMutableDictionary dictionary];
  if (owner) d[(__bridge NSString *)kCGWindowOwnerName] = owner;
  if (pid) d[(__bridge NSString *)kCGWindowOwnerPID] = pid;
  if (layer) d[(__bridge NSString *)kCGWindowLayer] = layer;
  NSDictionary *bounds = (__bridge_transfer NSDictionary *)CGRectCreateDictionaryRepresentation(CGRectMake(x, y, w, h));
  d[(__bridge NSString *)kCGWindowBounds] = bounds;
  return d;
}

static NSArray *test_mc_posts(NSArray<NSDictionary *> *posts) {
  NSMutableArray *out = [NSMutableArray array];
  for (NSDictionary *p in posts) {
    id mc = p[@"mission_control"];
    if ([mc isKindOfClass:NSDictionary.class]) [out addObject:mc];
  }
  return out;
}

static int test_mc_cg_calls = 0;
static NSArray *test_mc_cg_snapshot = nil;
static BOOL test_mc_cg_return_null = NO;
static pid_t test_mc_dock_pid = 4242;

static BOOL test_mc_app_hidden = NO;
static BOOL test_mc_get_app_hidden(void) { return test_mc_app_hidden; }
static BOOL test_mc_bump_gen_in_read = NO;

static BOOL test_mc_classify(NSArray *windows, pid_t dock_pid) {
  BOOL active = NO;
  BOOL ok = mac_mission_control_classify_windows(windows, dock_pid, &active);
  CHECK(ok);
  return ok && active;
}

static CFArrayRef test_mc_cg_info(CGWindowListOption option, CGWindowID window_id) {
  if (option != kCGWindowListOptionOnScreenOnly || window_id != kCGNullWindowID) abort();
  test_mc_cg_calls++;
  if (test_mc_bump_gen_in_read) mac_mission_control_generation++;
  if (test_mc_cg_return_null) return NULL;
  NSArray *snap = test_mc_cg_snapshot ?: @[];
  return (__bridge_retained CFArrayRef)[snap copy];
}

static pid_t test_mc_get_dock_pid(void) { return test_mc_dock_pid; }

static NSArray *test_mc_idle_single(void) {
  return @[
    test_mc_win(@"Dock", @4242, @(-2147483624), 0, 0, 1920, 1080),
    test_mc_win(@"Dock", @4242, @20, 0, 0, 1920, 1080),
  ];
}

static NSArray *test_mc_active_single(void) {
  return @[
    test_mc_win(@"Dock", @4242, @(-2147483624), 0, 0, 1920, 1080),
    test_mc_win(@"Dock", @4242, @20, 0, 0, 1920, 1080),
    test_mc_win(@"Dock", @4242, @18, 0, 0, 1920, 1080),
    test_mc_win(@"Dock", @4242, @20, 0, 0, 1920, 1080),
  ];
}

static void test_mac_mission_control(void) {
  int before = failed;
  drain_system_posts();

  // ---- Pure classifier tests ----
  CHECK(!test_mc_classify(nil, 4242));
  CHECK(!test_mc_classify(@[], 4242));
  CHECK(!test_mc_classify(test_mc_idle_single(), 4242));
  CHECK(test_mc_classify(test_mc_active_single(), 4242));

  // Order-independence: A is L18 center, B and C are each <= 4 pt from A but 5 pt apart from each other.
  // All 6 permutations must return YES.
  NSDictionary *perm_a = test_mc_win(@"Dock", @4242, @18, 0, 0, 1920, 1080);
  NSDictionary *perm_b = test_mc_win(@"Dock", @4242, @20, 4, 0, 1920, 1080);
  NSDictionary *perm_c = test_mc_win(@"Dock", @4242, @20, -1, 0, 1920, 1080);
  NSDictionary *items[3] = {perm_a, perm_b, perm_c};
  const int perms[6][3] = {
    {0, 1, 2}, {0, 2, 1}, {1, 0, 2}, {1, 2, 0}, {2, 0, 1}, {2, 1, 0},
  };
  for (int i = 0; i < 6; i++) {
    NSArray *arr = @[ items[perms[i][0]], items[perms[i][1]], items[perms[i][2]] ];
    CHECK(test_mc_classify(arr, 4242));
  }

  // Tolerance > 4 pt from L18 center must return NO.
  NSArray *jitter_too_far = @[
    test_mc_win(@"Dock", @4242, @20, 0, 0, 1920, 1080),
    test_mc_win(@"Dock", @4242, @18, 0, 0, 1920, 1080),
    test_mc_win(@"Dock", @4242, @20, 5, 0, 1920, 1080),
  ];
  CHECK(!test_mc_classify(jitter_too_far, 4242));

  // Exact size boundaries with all 3 windows at the same size.
  NSArray *size_319x200 = @[
    test_mc_win(@"Dock", @4242, @18, 0, 0, 319, 200),
    test_mc_win(@"Dock", @4242, @20, 0, 0, 319, 200),
    test_mc_win(@"Dock", @4242, @20, 0, 0, 319, 200),
  ];
  NSArray *size_320x199 = @[
    test_mc_win(@"Dock", @4242, @18, 0, 0, 320, 199),
    test_mc_win(@"Dock", @4242, @20, 0, 0, 320, 199),
    test_mc_win(@"Dock", @4242, @20, 0, 0, 320, 199),
  ];
  NSArray *size_320x200 = @[
    test_mc_win(@"Dock", @4242, @18, 0, 0, 320, 200),
    test_mc_win(@"Dock", @4242, @20, 0, 0, 320, 200),
    test_mc_win(@"Dock", @4242, @20, 0, 0, 320, 200),
  ];
  CHECK(!test_mc_classify(size_319x200, 4242));
  CHECK(!test_mc_classify(size_320x199, 4242));
  CHECK(test_mc_classify(size_320x200, 4242));

  // App Expose / Show Desktop (single screen): idle + L18 (only one L20) -> NO.
  NSArray *single_expose = @[
    test_mc_win(@"Dock", @4242, @(-2147483624), 0, 0, 1920, 1080),
    test_mc_win(@"Dock", @4242, @20, 0, 0, 1920, 1080),
    test_mc_win(@"Dock", @4242, @18, 0, 0, 1920, 1080),
  ];
  CHECK(!test_mc_classify(single_expose, 4242));

  // Space switch transition (10 windows, no L18) -> NO.
  NSMutableArray *space_switch = [NSMutableArray array];
  for (int i = 0; i < 6; i++)
    [space_switch addObject:test_mc_win(@"Dock", @4242, @20, 0, 0, 1920, 1080)];
  for (int i = 0; i < 4; i++)
    [space_switch addObject:test_mc_win(@"Dock", @4242, @(-2147483624), 0, 0, 1920, 1080)];
  CHECK(!test_mc_classify(space_switch, 4242));

  // Exit transition (second L20 still present, L18 already gone) -> NO.
  NSArray *exit_transition = @[
    test_mc_win(@"Dock", @4242, @(-2147483624), 0, 0, 1920, 1080),
    test_mc_win(@"Dock", @4242, @20, 0, 0, 1920, 1080),
    test_mc_win(@"Dock", @4242, @20, 0, 0, 1920, 1080),
  ];
  CHECK(!test_mc_classify(exit_transition, 4242));

  // Dual-screen idle -> NO.
  NSArray *dual_idle = @[
    test_mc_win(@"Dock", @4242, @(-2147483624), 0, 0, 1920, 1080),
    test_mc_win(@"Dock", @4242, @20, 0, 0, 1920, 1080),
    test_mc_win(@"Dock", @4242, @(-2147483624), 1920, 0, 1920, 1080),
    test_mc_win(@"Dock", @4242, @20, 1920, 0, 1920, 1080),
  ];
  CHECK(!test_mc_classify(dual_idle, 4242));

  // Dual-screen Expose / Show Desktop: global L20 == 2, L18 == 1, but each screen has only 1 L20 -> MUST be NO.
  NSArray *dual_expose = @[
    test_mc_win(@"Dock", @4242, @(-2147483624), 0, 0, 1920, 1080),
    test_mc_win(@"Dock", @4242, @20, 0, 0, 1920, 1080),
    test_mc_win(@"Dock", @4242, @18, 0, 0, 1920, 1080),
    test_mc_win(@"Dock", @4242, @(-2147483624), 1920, 0, 1920, 1080),
    test_mc_win(@"Dock", @4242, @20, 1920, 0, 1920, 1080),
  ];
  CHECK(!test_mc_classify(dual_expose, 4242));

  // Dual-screen Mission Control: Screen B has L18 + 2x L20 -> YES.
  NSArray *dual_active = @[
    test_mc_win(@"Dock", @4242, @(-2147483624), 0, 0, 1920, 1080),
    test_mc_win(@"Dock", @4242, @20, 0, 0, 1920, 1080),
    test_mc_win(@"Dock", @4242, @(-2147483624), 1920, 0, 1920, 1080),
    test_mc_win(@"Dock", @4242, @20, 1920, 0, 1920, 1080),
    test_mc_win(@"Dock", @4242, @18, 1920, 0, 1920, 1080),
    test_mc_win(@"Dock", @4242, @20, 1920, 0, 1920, 1080),
  ];
  CHECK(test_mc_classify(dual_active, 4242));

  // Non-Dock interference and spoofed ownerName with wrong positive PID -> NO.
  NSArray *non_dock = @[
    test_mc_win(@"Dock", @4242, @20, 0, 0, 1920, 1080),
    test_mc_win(@"Finder", @100, @18, 0, 0, 1920, 1080),
    test_mc_win(@"Finder", @100, @20, 0, 0, 1920, 1080),
    test_mc_win(@"Dock", @999, @18, 0, 0, 1920, 1080),
    test_mc_win(@"Dock", @999, @20, 0, 0, 1920, 1080),
  ];
  CHECK(!test_mc_classify(non_dock, 4242));

  // Localized Dock ownerName matched via PID -> YES.
  NSArray *localized_dock = @[
    test_mc_win(@"DockLocalized", @4242, @20, 0, 0, 1920, 1080),
    test_mc_win(@"DockLocalized", @4242, @18, 0, 0, 1920, 1080),
    test_mc_win(@"DockLocalized", @4242, @20, 0, 0, 1920, 1080),
  ];
  CHECK(test_mc_classify(localized_dock, 4242));

  // Fallback to ownerName == "Dock" when dock_pid == 0 or PID is omitted.
  NSArray *name_only = @[
    test_mc_win(@"Dock", nil, @20, 0, 0, 1920, 1080),
    test_mc_win(@"Dock", nil, @18, 0, 0, 1920, 1080),
    test_mc_win(@"Dock", nil, @20, 0, 0, 1920, 1080),
  ];
  CHECK(test_mc_classify(name_only, 0));
  CHECK(test_mc_classify(name_only, 4242));

  // Name-fallback mode (dock_pid == 0) must not stitch entries with differing or mixed PIDs.
  NSArray *fallback_mixed_pids = @[
    test_mc_win(@"Dock", @100, @18, 0, 0, 1920, 1080),
    test_mc_win(@"Dock", @100, @20, 0, 0, 1920, 1080),
    test_mc_win(@"Dock", @200, @20, 0, 0, 1920, 1080),
  ];
  NSArray *fallback_nil_and_pid = @[
    test_mc_win(@"Dock", nil, @18, 0, 0, 1920, 1080),
    test_mc_win(@"Dock", @100, @20, 0, 0, 1920, 1080),
    test_mc_win(@"Dock", @100, @20, 0, 0, 1920, 1080),
  ];
  NSArray *fallback_same_pid = @[
    test_mc_win(@"Dock", @100, @18, 0, 0, 1920, 1080),
    test_mc_win(@"Dock", @100, @20, 0, 0, 1920, 1080),
    test_mc_win(@"Dock", @100, @20, 0, 0, 1920, 1080),
  ];
  CHECK(!test_mc_classify(fallback_mixed_pids, 0));
  CHECK(!test_mc_classify(fallback_nil_and_pid, 0));
  CHECK(!test_mc_classify(fallback_nil_and_pid, 100));
  CHECK(test_mc_classify(fallback_same_pid, 0));

  // Malformed non-missing PIDs (including NSNull) must be rejected and never fall back to ownerName.
  long long overflow_pid = (1LL << 32) + 4242LL;
  NSArray *bad_pids = @[ [NSNull null], @4242.5, @YES, @0, @(-1), @"4242", @(overflow_pid) ];
  for (id bad_pid in bad_pids) {
    NSArray *arr = @[
      test_mc_win(@"Dock", @4242, @20, 0, 0, 1920, 1080),
      test_mc_win(@"Dock", bad_pid, @18, 0, 0, 1920, 1080),
      test_mc_win(@"Dock", bad_pid, @20, 0, 0, 1920, 1080),
    ];
    CHECK(!test_mc_classify(arr, 4242));
    CHECK(!test_mc_classify(arr, 0));
  }

  // Three entries all having NSNull PID must be rejected and never fall back to ownerName.
  NSArray *all_null_pids = @[
    test_mc_win(@"Dock", [NSNull null], @18, 0, 0, 1920, 1080),
    test_mc_win(@"Dock", [NSNull null], @20, 0, 0, 1920, 1080),
    test_mc_win(@"Dock", [NSNull null], @20, 0, 0, 1920, 1080),
  ];
  CHECK(!test_mc_classify(all_null_pids, 4242));
  CHECK(!test_mc_classify(all_null_pids, 0));

  // Invalid bounds / layers / offscreen / zero alpha.
  NSMutableDictionary *missing_bounds = [test_mc_win(@"Dock", @4242, @18, 0, 0, 1920, 1080) mutableCopy];
  [missing_bounds removeObjectForKey:(__bridge NSString *)kCGWindowBounds];
  NSMutableDictionary *offscreen_l18 = [test_mc_win(@"Dock", @4242, @18, 0, 0, 1920, 1080) mutableCopy];
  offscreen_l18[(__bridge NSString *)kCGWindowIsOnscreen] = @NO;
  NSMutableDictionary *alpha0_l18 = [test_mc_win(@"Dock", @4242, @18, 0, 0, 1920, 1080) mutableCopy];
  alpha0_l18[(__bridge NSString *)kCGWindowAlpha] = @0.0;
  NSArray *invalid = @[
    test_mc_win(@"Dock", @4242, @20, 0, 0, 1920, 1080),
    test_mc_win(@"Dock", @4242, @20, 0, 0, 1920, 1080),
    test_mc_win(@"Dock", @4242, @18.5, 0, 0, 1920, 1080),
    test_mc_win(@"Dock", @4242, @YES, 0, 0, 1920, 1080),
    test_mc_win(@"Dock", @4242, @"18", 0, 0, 1920, 1080),
    missing_bounds,
    offscreen_l18,
    alpha0_l18,
    @"not-a-dict",
  ];
  CHECK(!test_mc_classify(invalid, 4242));

  // 33+ entries (exercises both malloc beyond 16 and realloc beyond 32).
  NSMutableArray *many = [NSMutableArray array];
  for (int i = 0; i < 36; i++) {
    [many addObject:test_mc_win(@"Dock", @4242, @20, i * 1920, 0, 1920, 1080)];
  }
  for (int i = 0; i < 35; i++) {
    [many addObject:test_mc_win(@"Dock", @4242, @18, i * 1920, 0, 1920, 1080)];
  }
  CHECK(!test_mc_classify(many, 4242));
  [many addObject:test_mc_win(@"Dock", @4242, @20, 35 * 1920, 0, 1920, 1080)];
  [many addObject:test_mc_win(@"Dock", @4242, @18, 35 * 1920, 0, 1920, 1080)];
  CHECK(test_mc_classify(many, 4242));

  // ---- Lifecycle and edge-triggered state machine tests ----
  CFArrayRef (*saved_cg_fn)(CGWindowListOption, CGWindowID) = mac_mission_control_cg_window_info_fn;
  pid_t (*saved_pid_fn)(void) = mac_mission_control_dock_pid_fn;
  BOOL (*saved_hidden_fn)(void) = mac_mission_control_app_hidden_fn;
  BOOL saved_terminated = mac_terminated;
  BOOL saved_quitting = mac_quitting;
  BOOL saved_in_bundle = fake_in_bundle;
  fake_in_bundle = YES;
  mac_mission_control_stop_timer();
  mac_mission_control_cg_window_info_fn = test_mc_cg_info;
  mac_mission_control_dock_pid_fn = test_mc_get_dock_pid;
  mac_mission_control_app_hidden_fn = test_mc_get_app_hidden;
  test_mc_cg_calls = 0;
  test_mc_cg_return_null = NO;
  test_mc_app_hidden = NO;
  test_mc_bump_gen_in_read = NO;
  test_mc_dock_pid = 4242;
  test_mc_cg_snapshot = test_mc_idle_single();

  // No panel open (main window only): timer stays stopped, zero CG calls.
  mac_mission_control_sync_timer();
  CHECK(mac_mission_control_timer == nil && test_mc_cg_calls == 0);

  // Normal secondary window alone must not start polling.
  NSString *normal_spec = @"{\"visible\":false,\"x\":100,\"y\":100,\"w\":240,\"h\":180}";
  int norm_wid = mb_host_windows(1, 0, mb_string_from_ns(normal_spec));
  MBWinSlot *norm_slot = win_slots[@(norm_wid)];
  CHECK(norm_wid > 0 && norm_slot);
  mb_host_window_set_visible(norm_wid, 1);
  if (norm_slot.view.held) held_shown(norm_slot.view);
  CHECK(mac_mission_control_timer == nil && test_mc_cg_calls == 0);
  mb_host_windows(3, norm_wid, mb_string_from_ns(@""));
  drain_main_queue();

  // Panel with dismissOnOutsideClick=false (independent of outside-click monitors), hidden initially.
  NSString *panel_spec = @"{\"panel\":true,\"noActivate\":true,\"dismissOnOutsideClick\":false,\"visible\":false,\"x\":120,\"y\":120,\"w\":200,\"h\":150}";
  int pw = mb_host_windows(1, 0, mb_string_from_ns(panel_spec));
  MBWinSlot *ps = win_slots[@(pw)];
  CHECK(pw > 0 && ps && ps.outsideDismiss == 0);
  CHECK(mac_mission_control_timer == nil && test_mc_cg_calls == 0);

  // Showing while still held must not start polling until held_shown reveals it.
  mb_host_window_set_visible(pw, 1);
  CHECK(ps.view.held && mac_mission_control_timer == nil);
  held_shown(ps.view);
  // Synchronous initial baseline runs immediately on start with 0 emitted messages.
  CHECK(ps.win.isVisible && !ps.view.held && mac_mission_control_timer != nil);
  CHECK(test_mc_cg_calls == 1 && mac_mission_control_baseline_set && !mac_mission_control_active);
  CHECK(test_mc_posts(drain_system_posts()).count == 0);

  // Verify repeating 80 ms cadence actually ticks again on real GCD timer.
  CHECK(wait_until(^BOOL { return test_mc_cg_calls >= 2; }, 1.0, "mission_control repeat tick", nil));

  // Deterministic edge sequence: false -> true -> true -> NULL -> false -> false.
  uint64_t gen = mac_mission_control_generation;
  test_mc_cg_snapshot = test_mc_active_single();
  mac_mission_control_poll_tick(gen);
  NSArray *msgs = test_mc_posts(drain_system_posts());
  CHECK(msgs.count == 1 && [msgs[0][@"active"] isEqual:@YES]);

  mac_mission_control_poll_tick(gen);
  CHECK(test_mc_posts(drain_system_posts()).count == 0);

  test_mc_cg_return_null = YES;
  mac_mission_control_poll_tick(gen);
  CHECK(mac_mission_control_active && test_mc_posts(drain_system_posts()).count == 0);
  test_mc_cg_return_null = NO;

  // Stale generation injected directly is ignored without calling CG.
  int calls_before_stale = test_mc_cg_calls;
  test_mc_cg_snapshot = test_mc_idle_single();
  mac_mission_control_poll_tick(gen - 1);
  CHECK(test_mc_cg_calls == calls_before_stale && mac_mission_control_active);
  CHECK(test_mc_posts(drain_system_posts()).count == 0);

  // Mid-read generation change discards the stale sample before apply_sample.
  uint64_t pre_bump_gen = mac_mission_control_generation;
  test_mc_bump_gen_in_read = YES;
  mac_mission_control_poll_tick(pre_bump_gen);
  test_mc_bump_gen_in_read = NO;
  CHECK(mac_mission_control_active && test_mc_posts(drain_system_posts()).count == 0);
  // Restore live generation by restarting timer cleanly via hide/show.
  dispatch_source_t old_timer = mac_mission_control_timer;
  mb_host_window_set_visible(pw, 0);
  CHECK(mac_mission_control_timer == nil && old_timer != nil && dispatch_source_testcancel(old_timer));
  CHECK(!mac_mission_control_baseline_set && !mac_mission_control_active);
  CHECK(test_mc_posts(drain_system_posts()).count == 0);
  int calls_after_hide = test_mc_cg_calls;
  drain_main_queue();
  CHECK(test_mc_cg_calls == calls_after_hide);

  // Start while already in Mission Control: synchronous baseline silently syncs to YES, then exit emits NO.
  test_mc_cg_snapshot = test_mc_active_single();
  mb_host_window_set_visible(pw, 1);
  if (ps.view.held) held_shown(ps.view);
  CHECK(mac_mission_control_timer != nil && mac_mission_control_baseline_set && mac_mission_control_active);
  CHECK(test_mc_posts(drain_system_posts()).count == 0);
  test_mc_cg_snapshot = test_mc_idle_single();
  mac_mission_control_poll_tick(mac_mission_control_generation);
  msgs = test_mc_posts(drain_system_posts());
  CHECK(msgs.count == 1 && [msgs[0][@"active"] isEqual:@NO]);

  // App hide/unhide/reactivation notifications (installed on demand without mb_host_run) stop/restart polling.
  NSNotificationCenter *nc = NSNotificationCenter.defaultCenter;
  CHECK(mac_mission_control_app_observers != nil);
  old_timer = mac_mission_control_timer;
  test_mc_app_hidden = YES;
  [nc postNotificationName:NSApplicationDidHideNotification object:NSApp];
  CHECK(mac_mission_control_timer == nil && old_timer != nil && dispatch_source_testcancel(old_timer));
  mac_mission_control_sync_timer();
  CHECK(mac_mission_control_timer == nil);
  test_mc_app_hidden = NO;
  [nc postNotificationName:NSApplicationDidUnhideNotification object:NSApp];
  CHECK(mac_mission_control_timer != nil);
  old_timer = mac_mission_control_timer;
  [nc postNotificationName:NSApplicationDidHideNotification object:NSApp];
  CHECK(mac_mission_control_timer == nil && old_timer != nil && dispatch_source_testcancel(old_timer));
  [nc postNotificationName:NSApplicationDidBecomeActiveNotification object:NSApp];
  CHECK(mac_mission_control_timer != nil);

  // External [w orderOut:nil] -> [w orderFrontRegardless] (without hiding app) stops and restarts polling via KVO.
  test_mc_cg_snapshot = test_mc_idle_single();
  mb_host_window_set_visible(pw, 0);
  mb_host_window_set_visible(pw, 1);
  if (ps.view.held) held_shown(ps.view);
  CHECK(mac_mission_control_timer != nil && !mac_mission_control_active);
  drain_system_posts();
  old_timer = mac_mission_control_timer;
  [ps.win orderOut:nil];
  CHECK(!ps.win.isVisible && mac_mission_control_timer == nil && old_timer != nil &&
        dispatch_source_testcancel(old_timer));
  int calls_while_ordered_out = test_mc_cg_calls;
  drain_main_queue();
  CHECK(test_mc_cg_calls == calls_while_ordered_out);
  [ps.win orderFrontRegardless];
  CHECK(ps.win.isVisible && mac_mission_control_timer != nil);
  test_mc_cg_snapshot = test_mc_active_single();
  mac_mission_control_poll_tick(mac_mission_control_generation);
  msgs = test_mc_posts(drain_system_posts());
  CHECK(msgs.count == 1 && [msgs[0][@"active"] isEqual:@YES]);
  test_mc_cg_snapshot = test_mc_idle_single();
  mac_mission_control_poll_tick(mac_mission_control_generation);
  drain_system_posts();

  // set_visible(0) followed by op 2 (bring_slot_front) clears hiddenByApp and restarts timer.
  mb_host_window_set_visible(pw, 0);
  CHECK(ps.hiddenByApp && mac_mission_control_timer == nil);
  mb_host_windows(2, pw, mb_string_from_ns(@""));
  CHECK(!ps.hiddenByApp && mac_mission_control_timer != nil);

  // Fullscreen exit failure recovery (window stayed visible while hide was deferred) clears hiddenByApp and restarts.
  ps.hiddenByApp = YES;
  ps.hideAfterFullScreenExit = YES;
  ps.fullScreenExiting = YES;
  mac_mission_control_sync_timer();
  CHECK(ps.win.isVisible && ps.hiddenByApp && mac_mission_control_timer == nil);
  full_screen_did_fail_exit(ps.win);
  CHECK(!ps.hiddenByApp && mac_mission_control_timer != nil);

  // pending_hide -> op 2 (bring_slot_front) -> DidExit keeps the window visible and timer alive.
  ps.fullScreenExiting = YES;
  mb_host_window_set_visible(pw, 0);
  CHECK(ps.hideAfterFullScreenExit && ps.hiddenByApp && ps.win.isVisible && mac_mission_control_timer == nil);
  mb_host_windows(2, pw, mb_string_from_ns(@""));
  CHECK(!ps.hideAfterFullScreenExit && !ps.hiddenByApp && ps.win.isVisible && mac_mission_control_timer != nil);
  full_screen_did_exit(ps.win);
  CHECK(ps.win.isVisible && !ps.hiddenByApp && mac_mission_control_timer != nil);

  // mb_app_manage_window clears held and starts the Mission Control timer for a visible eligible panel.
  mb_host_window_set_visible(pw, 0);
  CHECK(mac_mission_control_timer == nil);
  mb_host_window_set_visible(pw, 1);
  CHECK(ps.view.held && mac_mission_control_timer == nil);
  mb_app_manage_window(pw);
  CHECK(!ps.view.held && ps.win.isVisible && mac_mission_control_timer != nil);

  // Pure panel (noActivate:false) keeps timer alive when noActivate-only window closes; stops when both gone.
  NSString *pure_panel_spec = @"{\"panel\":true,\"noActivate\":false,\"visible\":false,\"x\":260,\"y\":120,\"w\":180,\"h\":140}";
  int ppw = mb_host_windows(1, 0, mb_string_from_ns(pure_panel_spec));
  MBWinSlot *pps = win_slots[@(ppw)];
  CHECK(ppw > 0 && pps && pps.panel && !pps.noActivate);
  mb_host_window_set_visible(ppw, 1);
  if (pps.view.held) held_shown(pps.view);
  mb_host_window_set_visible(pw, 0);
  CHECK(mac_mission_control_timer != nil);

  // Second non-activating window (panel:false) keeps timer alive after pure panel hides.
  NSString *noact_spec = @"{\"noActivate\":true,\"visible\":false,\"x\":360,\"y\":120,\"w\":180,\"h\":140}";
  int nw = mb_host_windows(1, 0, mb_string_from_ns(noact_spec));
  MBWinSlot *ns = win_slots[@(nw)];
  CHECK(nw > 0 && ns && !ns.panel && ns.noActivate);
  mb_host_window_set_visible(nw, 1);
  if (ns.view.held) held_shown(ns.view);
  mb_host_window_set_visible(ppw, 0);
  CHECK(mac_mission_control_timer != nil);

  // Closing last eligible window via mb_host_windows(3, ...) stops immediately.
  old_timer = mac_mission_control_timer;
  mb_host_windows(3, nw, mb_string_from_ns(@""));
  CHECK(mac_mission_control_timer == nil && old_timer != nil && dispatch_source_testcancel(old_timer));
  drain_main_queue();

  // applicationWillTerminate: stops timer even with a visible eligible panel, and blocks restart.
  mb_host_window_set_visible(pw, 1);
  if (ps.view.held) held_shown(ps.view);
  CHECK(mac_mission_control_timer != nil);
  old_timer = mac_mission_control_timer;
  [app_delegate applicationWillTerminate:[NSNotification notificationWithName:NSApplicationWillTerminateNotification
                                                                       object:NSApp]];
  CHECK(mac_mission_control_timer == nil && old_timer != nil && dispatch_source_testcancel(old_timer));
  CHECK(mac_mission_control_app_observers == nil);
  mac_mission_control_sync_timer();
  CHECK(mac_mission_control_timer == nil && mac_mission_control_app_observers == nil);
  mac_terminated = saved_terminated;
  mac_quitting = saved_quitting;

  // Close via [win close] -> win_closed stops timer and removes app observers once last eligible panel closes.
  mac_mission_control_sync_timer();
  CHECK(mac_mission_control_timer != nil && mac_mission_control_app_observers != nil);
  old_timer = mac_mission_control_timer;
  [ps.win close];
  CHECK(mac_mission_control_timer == nil && old_timer != nil && dispatch_source_testcancel(old_timer));
  CHECK(mac_mission_control_app_observers != nil);
  [pps.win close];
  CHECK(mac_mission_control_app_observers == nil);

  // Miniaturize / deminiaturize stops / starts polling for an eligible panel.
  int mw = mb_host_windows(1, 0, mb_string_from_ns(panel_spec));
  MBWinSlot *ms = win_slots[@(mw)];
  CHECK(mw > 0 && ms);
  if (ms) {
    MockStateWindow *mock_panel = [[MockStateWindow alloc] initWithContentRect:NSMakeRect(120, 120, 160, 120)
                                                                     styleMask:NSWindowStyleMaskBorderless
                                                                       backing:NSBackingStoreBuffered
                                                                         defer:NO];
    mock_panel.releasedWhenClosed = NO;
    mock_panel.mockVisible = YES;
    mock_panel.mockMini = NO;
    NSWindow *orig_win = ms.win;
    ms.win = mock_panel;
    ms.hiddenByApp = NO;
    ms.view.held = NO;
    mac_mission_control_sync_timer();
    CHECK(mac_mission_control_timer != nil);
    mock_panel.mockMini = YES;
    [[NSNotificationCenter defaultCenter] postNotificationName:NSWindowDidMiniaturizeNotification object:orig_win];
    CHECK(mac_mission_control_timer == nil);
    mock_panel.mockMini = NO;
    [[NSNotificationCenter defaultCenter] postNotificationName:NSWindowDidDeminiaturizeNotification object:orig_win];
    CHECK(mac_mission_control_timer != nil);
    ms.win = orig_win;
    [orig_win close];
    [mock_panel close];
    drain_main_queue();
  }

  // Overlay and embedded slots must not start polling.
  NSWindow *ov_win = [[NSWindow alloc] initWithContentRect:NSMakeRect(0, 0, 100, 100)
                                                 styleMask:NSWindowStyleMaskBorderless
                                                   backing:NSBackingStoreBuffered
                                                     defer:NO];
  ov_win.releasedWhenClosed = NO;
  [ov_win orderFrontRegardless];
  MBWinSlot *ov_slot = [MBWinSlot new];
  ov_slot.wid = 15;
  ov_slot.win = ov_win;
  ov_slot.overlay = YES;
  ov_slot.panel = YES;
  ov_slot.noActivate = YES;
  win_slot_set(15, ov_slot);
  mac_mission_control_sync_timer();
  CHECK(mac_mission_control_timer == nil);
  ov_slot.overlay = NO;
  ov_slot.embedded = YES;
  mac_mission_control_sync_timer();
  CHECK(mac_mission_control_timer == nil);
  win_slot_remove(15);
  [ov_win close];

  mac_terminated = saved_terminated;
  mac_quitting = saved_quitting;
  fake_in_bundle = saved_in_bundle;
  mac_mission_control_cg_window_info_fn = saved_cg_fn;
  mac_mission_control_dock_pid_fn = saved_pid_fn;
  mac_mission_control_app_hidden_fn = saved_hidden_fn;
  test_mc_cg_snapshot = nil;
  test_mc_cg_return_null = NO;
  test_mc_app_hidden = NO;
  test_mc_bump_gen_in_read = NO;
  mac_mission_control_stop_timer();
  drain_system_posts();
  printf("mac_tray_panel: mission_control classifier + lifecycle %s\n", failed == before ? "ok" : "FAILED");
}

static void test_mac_stream_kept_windows(void) {
  int before = failed;
  int n = mb_host_windows(1, 0, mb_string_from_ns(@"{\"title\":\"Main\",\"visible\":false,\"w\":300,\"h\":200}"));
  int x = mb_host_windows(1, 0, mb_string_from_ns(
      @"{\"panel\":true,\"excludeFromCapture\":true,\"visible\":false,\"w\":100,\"h\":80}"));
  int o = mb_host_windows(1, 0, mb_string_from_ns(@"{\"borderless\":true,\"visible\":false,\"w\":100,\"h\":80}"));
  MBWinSlot *ns = win_slots[@(n)], *xs = win_slots[@(x)], *os = win_slots[@(o)];
  CHECK(ns && xs && os && ns.win.windowNumber > 0 && xs.win.windowNumber > 0 && os.win.windowNumber > 0);
  NSNumber *nn = @(ns.win.windowNumber), *xn = @(xs.win.windowNumber), *on = @(os.win.windowNumber);
  CHECK(xs.win.sharingType == NSWindowSharingNone);
  NSSet *kept = mac_stream_kept_windows(o);
  CHECK([kept containsObject:nn] && ![kept containsObject:xn] && ![kept containsObject:on]);
  CHECK([kept containsObject:@(win_slot_of(0).win.windowNumber)]);
  // (another owner: the first owner's window seen by it)
  CHECK([mac_stream_kept_windows(n) containsObject:on] && ![mac_stream_kept_windows(n) containsObject:nn]);

  // a running stream given its windows again as they change
  NSSet *(*saved_keep)(int32_t) = mac_stream_keep;
  mac_stream_keep = mac_stream_kept_windows;
  int at = -1;
  for (int i = 0; i < MB_CAPTURE_MAX_INFLIGHT && at < 0; i++)
    if (!mac_streams[i]) at = i;
  CHECK(at >= 0);
  if (at >= 0) {
    MBDisplayStream *s = [MBDisplayStream new];
    s.samples = dispatch_queue_create("test.kept", DISPATCH_QUEUE_SERIAL);
    s.handle = ++mac_stream_serial;
    s.layer = 4100077;
    s.owner = o;
    s.kept = kept;
    mac_streams[at] = s;
    __block NSSet *seen = nil;
    void (^now)(void) = ^{ dispatch_sync(s.samples, ^{ seen = s.kept; }); };
    int own = mb_host_windows(1, 0, mb_string_from_ns(
        @"{\"excludeFromOwnCapture\":true,\"visible\":false,\"w\":100,\"h\":80}"));
    MBWinSlot *own_slot = win_slots[@(own)];
    CHECK(own > 0 && own_slot.win.windowNumber > 0);
    NSNumber *own_number = @(own_slot.win.windowNumber);
    CHECK(own_slot.excludeFromOwnCapture && !own_slot.excludeFromCapture);
    CHECK(own_slot.win.sharingType == NSWindowSharingReadOnly);
    now();
    CHECK([seen containsObject:nn] && ![seen containsObject:own_number]);
    NSSet *other_kept = mac_stream_kept_windows(n);
    CHECK([other_kept containsObject:on] && ![other_kept containsObject:own_number]);
    // (where AppKit keeps a window whose sharing was none at none, macOS 27.3: the release refused, it stays out)
    BOOL restores = mac_sharing_type_can_restore();
    CHECK(mb_host_window_set_exclude_from_capture(own, 1) == 1);
    now();
    CHECK(own_slot.win.sharingType == NSWindowSharingNone && ![seen containsObject:own_number]);
    if (restores) {
      CHECK(mb_host_window_set_exclude_from_capture(own, 0) == 1);
      now();
      CHECK(own_slot.win.sharingType == NSWindowSharingReadOnly && ![seen containsObject:own_number]);
    } else {
      CHECK(mb_host_window_set_exclude_from_capture(own, 0) == 0);
      now();
      CHECK(own_slot.win.sharingType == NSWindowSharingNone && own_slot.excludeFromCapture == YES &&
            ![seen containsObject:own_number]);
    }
    CHECK(mb_host_window_set_exclude_from_capture(n, 1) == 1);
    now();
    CHECK(![seen containsObject:nn] && ![seen containsObject:xn] && ![seen containsObject:on]);
    if (restores) {
      CHECK(mb_host_window_set_exclude_from_capture(n, 0) == 1 && mb_host_window_set_exclude_from_capture(x, 0) == 1);
      now();
      CHECK([seen containsObject:nn] && [seen containsObject:xn] && ![seen containsObject:on]);
    } else {
      CHECK(mb_host_window_set_exclude_from_capture(n, 0) == 0 && mb_host_window_set_exclude_from_capture(x, 0) == 0);
      now();
      CHECK(![seen containsObject:nn] && ![seen containsObject:xn] && ![seen containsObject:on]);
    }
    CHECK(mb_host_window_set_exclude_from_capture(x, 1) == 1);
    int m = mb_host_windows(1, 0, mb_string_from_ns(@"{\"title\":\"Later\",\"visible\":false,\"w\":200,\"h\":100}"));
    MBWinSlot *ms = win_slots[@(m)];
    NSNumber *mn = @(ms.win.windowNumber);
    now();
    CHECK(m > 0 && [seen containsObject:mn] && ![seen containsObject:xn]);
    setenv("INVAR_WINDOW", "1", 1);
    mb_host_windows(3, own, mb_string_from_ns(@""));
    CHECK(wait_until(^BOOL { return win_slots[@(own)] == nil; }, MB_TEST_WAIT_MOST, "own-excluded window closed",
                     ^NSString * { return slots_left(@[ @(own) ]); }));
    now();
    CHECK([seen containsObject:mn] && [seen containsObject:nn] == restores && ![seen containsObject:own_number]);
    mb_host_windows(3, n, mb_string_from_ns(@""));
    CHECK(wait_until(^BOOL { return win_slots[@(n)] == nil; }, MB_TEST_WAIT_MOST, "kept window closed",
                     ^NSString * { return slots_left(@[ @(n) ]); }));
    now();
    CHECK(![seen containsObject:nn] && [seen containsObject:mn]);

    // a window kept the running filter left out (not in its content yet): looked for again as any window is shown by
    // whatever way (the first window shown again, brought back or to the front, revealed at last), the same windows
    // kept; nothing asked once all of them are in
    __block uint64_t wanted = 0;
    void (^gen_now)(void) = ^{ dispatch_sync(s.samples, ^{ wanted = s.filterWanted; }); };
    void (^matched_none)(void) = ^{ dispatch_sync(s.samples, ^{ [s setValue:[NSSet set] forKey:@"matched"]; }); };
    void (^matched_all)(void) = ^{ dispatch_sync(s.samples, ^{ [s setValue:s.kept forKey:@"matched"]; }); };
    dispatch_sync(s.samples, ^{ [s setValue:@(s.filterWanted) forKey:@"made"]; });
    gen_now();
    uint64_t w0 = wanted;
    matched_none();
    mb_host_window_hide();
    mb_host_window_set_visible(0, 1);
    gen_now();
    CHECK(wanted == w0 + 1);
    // (the filter made again since, standing in: made == wanted, all of them in)
    dispatch_sync(s.samples, ^{ [s setValue:@(s.filterWanted) forKey:@"made"]; });
    matched_all();
    mb_host_window_hide();
    mb_host_window_set_visible(0, 1);
    gen_now();
    CHECK(wanted == w0 + 1);
    matched_none();
    bring_back();
    gen_now();
    CHECK(wanted == w0 + 2);
    dispatch_sync(s.samples, ^{ [s setValue:@(s.filterWanted) forKey:@"made"]; });
    matched_none();
    bring_slot_front(ms);
    gen_now();
    CHECK(wanted == w0 + 3);
    dispatch_sync(s.samples, ^{ [s setValue:@(s.filterWanted) forKey:@"made"]; });
    matched_none();
    BOOL was_shown = window_shown, was_to_show = window_to_show;
    window_shown = NO;
    window_to_show = YES;
    window_shown_now();
    window_shown = was_shown;
    window_to_show = was_to_show;
    gen_now();
    CHECK(wanted == w0 + 4);
    mac_streams[at] = nil;
    NSArray *opened = @[ @(x), @(o), @(m) ];
    for (NSNumber *k in opened) mb_host_windows(3, k.intValue, mb_string_from_ns(@""));
    CHECK(wait_until(^BOOL {
            for (NSNumber *k in opened)
              if (win_slots[k] != nil) return NO;
            return YES;
          }, MB_TEST_WAIT_MOST, "stream windows' slots gone as they close", ^NSString * { return slots_left(opened); }));
    unsetenv("INVAR_WINDOW");
  }
  mac_stream_keep = saved_keep;
  if (before == failed) printf("mac_tray_panel: display stream keeps the app's own windows but excluded and owner ok\n");
}

static void setup_checked_menu(BOOL flip) {
  NSString *items = [NSString stringWithFormat:
      @"[{\"title\":\"One\",\"action\":\"one\",\"checked\":%@},"
       "{\"title\":\"Two\",\"action\":\"two\",\"checked\":%@},"
       "{\"title\":\"Three\",\"action\":\"three\"}]",
      flip ? @"false" : @"true", flip ? @"true" : @"false"];
  NSString *json = [NSString stringWithFormat:
      @"[{\"title\":\"App\",\"items\":[]},{\"title\":\"View\",\"items\":%@},"
       "{\"role\":\"tray\",\"macos\":true,\"items\":%@}]", items, items];
  mb_host_menu_setup(mb_string_from_ns(json));
}

static void test_checked_menu(void) {
  setup_checked_menu(NO);
  NSMenu *bar = NSApp.mainMenu;
  NSMenu *view = [bar itemWithTitle:@"View"].submenu;
  NSMenu *tray = tray_item.menu;
  CHECK(view && tray);
  NSArray *viewItems = view.itemArray;
  NSArray *trayItems = tray.itemArray;
  for (NSArray<NSMenuItem *> *items in @[viewItems, trayItems]) {
    CHECK(items[0].state == NSControlStateValueOn);
    CHECK(items[1].state == NSControlStateValueOff);
    CHECK(items[2].state == NSControlStateValueOff);
  }
  setup_checked_menu(YES);
  CHECK(NSApp.mainMenu == bar && [NSApp.mainMenu itemWithTitle:@"View"].submenu == view);
  CHECK(tray_item.menu == tray);
  for (NSUInteger i = 0; i < 3; i++) {
    CHECK([view itemAtIndex:i] == viewItems[i] && [tray itemAtIndex:i] == trayItems[i]);
    NSControlStateValue expected = i == 1 ? NSControlStateValueOn : NSControlStateValueOff;
    CHECK([view itemAtIndex:i].state == expected && [tray itemAtIndex:i].state == expected);
  }
  mb_host_menu_setup(mb_string_from_ns(@"[]"));
}

// Run last: an inherited soft limit may exceed the value Darwin lets us restore.
static void test_mac_nofile(void) {
  struct rlimit rl = {0};
  CHECK(getrlimit(RLIMIT_NOFILE, &rl) == 0);
  rlim_t hard = rl.rlim_max;
  rlim_t high = rl.rlim_cur;
  if (high > OPEN_MAX) {
    mac_raise_nofile_limit();
    CHECK(getrlimit(RLIMIT_NOFILE, &rl) == 0 && rl.rlim_cur == high && rl.rlim_max == hard);
  }
  rlim_t expected = MIN(hard, (rlim_t)OPEN_MAX);
  int cap;
  size_t size = sizeof cap;
  if (sysctlbyname("kern.maxfilesperproc", &cap, &size, NULL, 0) == 0 && cap > 0)
    expected = MIN(expected, (rlim_t)cap);
  rl.rlim_cur = MIN(expected, (rlim_t)256);
  CHECK(setrlimit(RLIMIT_NOFILE, &rl) == 0);
  mac_raise_nofile_limit();
  CHECK(getrlimit(RLIMIT_NOFILE, &rl) == 0);
  CHECK(rl.rlim_cur == expected && rl.rlim_max == hard);
}

// Supply the event AppKit would expose during target/action dispatch without
// posting mouse input to the desktop. Check the installed mask before dispatch.
static void check_tray_press(NSEventType type, NSEventModifierFlags flags, NSString *kind) {
  NSStatusBarButton *button = tray_item.button;
  CHECK(button.enabled && tray_item.menu == nil && button.target == app_delegate && button.action == @selector(trayClicked:));
  NSEventMask down = NSEventMaskLeftMouseDown | NSEventMaskRightMouseDown;
  CHECK([button sendActionOn:down] == down);
  NSEvent *event = [NSEvent mouseEventWithType:type location:NSZeroPoint modifierFlags:flags timestamp:0
                                 windowNumber:button.window.windowNumber context:nil eventNumber:1 clickCount:1 pressure:1];
  Method method = class_getInstanceMethod(NSApp.class, @selector(currentEvent));
  IMP fake = imp_implementationWithBlock(^NSEvent *(id app) { return event; });
  IMP original = method_setImplementation(method, fake);
  CHECK([button sendAction:button.action to:button.target]);
  method_setImplementation(method, original);
  imp_removeBlock(fake);
  NSArray<NSDictionary *> *posts = drain_system_posts();
  CHECK(posts.count == 1 && [posts[0][@"tray_activate"][@"kind"] isEqual:kind]);
}

// The tray button left pressed (lit, on) as AppKit leaves it when the mouse up of the press never reaches it.
static void tray_button_press_look(NSStatusBarButton *b) {
  [b highlight:YES];
  b.state = NSControlStateValueOn;
}
static BOOL tray_button_released(NSStatusBarButton *b) {
  return !b.highlighted && !b.cell.highlighted && b.state == NSControlStateValueOff;
}

// A press dispatched on mouse down ("left": "event") lets go of the button's pressed look: at once, again after AppKit's
// mouseDown: returns (lighting it after the action), safely once the tray is gone, and as the tray's panel comes front.
static void test_tray_press_releases_button(void) {
  NSString *both = @"\"left\":\"event\",\"right\":\"event\",\"title\":\"T\"";
  test_tray_menu(both);
  NSStatusBarButton *button = tray_item.button;
  CHECK(button != nil);
  NSEventType types[] = {NSEventTypeLeftMouseDown, NSEventTypeRightMouseDown};
  NSString *kinds[] = {@"primary", @"secondary"};
  for (int i = 0; i < 2; i++) {
    // 1. Cleared as the action returns.
    tray_button_press_look(button);
    CHECK(!tray_button_released(button));
    check_tray_press(types[i], 0, kinds[i]);
    CHECK(tray_button_released(button));
    // 2. Lit again by AppKit after the action: cleared on the next turn of the main queue.
    tray_button_press_look(button);
    drain_main_queue_once();
    CHECK(tray_button_released(button));
  }

  // 3. The tray taken away before the deferred clear runs: nothing touched, nothing crashes.
  check_tray_press(NSEventTypeLeftMouseDown, 0, @"primary");
  tray_button_press_look(button);
  mb_host_menu_setup(mb_string_from_ns(@"[]"));
  CHECK(tray_item == nil);
  drain_main_queue_once();
  CHECK(tray_item == nil && !tray_button_released(button));
  [button highlight:NO];
  button.state = NSControlStateValueOff;

  // 4. The tray's panel shown (held first frame drawn, or shown again while visible) releases the button.
  test_tray_menu(both);
  button = tray_item.button;
  CHECK(tray_left_event && button != nil);
  int wid = win_open(@"{\"panel\":true,\"visible\":false,\"x\":140,\"y\":36,\"w\":200,\"h\":160}");
  MBWinSlot *slot = win_slots[@(wid)];
  CHECK(wid > 0 && slot.panel);
  if (slot) {
    held_shown(slot.view);
    tray_button_press_look(button);
    mb_host_window_set_visible(wid, 1);
    CHECK(slot.view.held);
    held_shown(slot.view);
    CHECK(!slot.view.held && slot.win.visible);
    CHECK(tray_button_released(button));
    tray_button_press_look(button);
    mb_host_window_set_visible(wid, 1);
    CHECK(tray_button_released(button));
    // (brought front by the run: to the front, and focused without activating)
    tray_button_press_look(button);
    mb_host_windows(2, wid, NULL);
    CHECK(tray_button_released(button));
    tray_button_press_look(button);
    mb_host_windows(9, wid, NULL);
    CHECK(tray_button_released(button));
    // (closed as a bundled app's: no window left is no exit of the test)
    BOOL saved_in_bundle = fake_in_bundle;
    fake_in_bundle = YES;
    mb_host_windows(3, wid, NULL);
    drain_main_queue_once();
    fake_in_bundle = saved_in_bundle;
    CHECK(win_slots[@(wid)] == nil);
  }
  drain_system_posts();
  mb_host_menu_setup(mb_string_from_ns(@"[]"));
  CHECK(tray_item == nil && tray_left_event == NO);
}

static int32_t test_tray_update_ns(NSString *json) {
  NSData *d = [json dataUsingEncoding:NSUTF8StringEncoding];
  return mb_host_tray_update((const char *)d.bytes, (int64_t)d.length);
}

static NSDictionary *test_tray_place_dict(void) {
  moonbit_string_t ms = mb_host_tray_place();
  NSString *s = mb_ns_from_string(ms);
  moonbit_decref(ms);
  if (!s.length) return nil;
  NSData *d = [s dataUsingEncoding:NSUTF8StringEncoding];
  id parsed = d ? [NSJSONSerialization JSONObjectWithData:d options:0 error:NULL] : nil;
  return [parsed isKindOfClass:NSDictionary.class] ? (NSDictionary *)parsed : nil;
}

static BOOL tray_button_pressed(NSStatusBarButton *b) {
  return b && b.highlighted && b.cell.highlighted && b.state == NSControlStateValueOn;
}

// AppKit's own tracking of the tray's system menu, as a click on the status item starts it: opened by the button's
// performClick:, ended from inside the tracking. The held look is there again a turn after AppKit ends it. Where this
// session lets AppKit track no menu, it says so on one line and checks nothing.
static void test_tray_pressed_over_menu_tracking(NSStatusBarButton *btn) {
  NSMenu *menu = tray_item.menu;
  CHECK(menu != nil && tray_pressed_hold);
  if (!menu) return;
  __block int began = 0, ended = 0;
  __block BOOL live = YES;
  NSNotificationCenter *nc = NSNotificationCenter.defaultCenter;
  id ob = [nc addObserverForName:NSMenuDidBeginTrackingNotification object:nil queue:nil
                      usingBlock:^(NSNotification *n) { (void)n; began++; }];
  id oe = [nc addObserverForName:NSMenuDidEndTrackingNotification object:nil queue:nil
                      usingBlock:^(NSNotification *n) { (void)n; ended++; }];
  void (^cancel)(void) = ^{ if (live) [menu cancelTrackingWithoutAnimation]; };
  dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(0.3 * NSEC_PER_SEC)), dispatch_get_main_queue(), cancel);
  // (the same again each second while the menu is up: the tracking always ends)
  NSTimer *again = [NSTimer timerWithTimeInterval:1.0 repeats:YES block:^(NSTimer *t) { (void)t; cancel(); }];
  [NSRunLoop.mainRunLoop addTimer:again forMode:NSRunLoopCommonModes];
  CFTimeInterval t0 = CACurrentMediaTime();
  [btn performClick:nil];
  double ms = (CACurrentMediaTime() - t0) * 1000;
  live = NO;
  [again invalidate];
  [nc removeObserver:ob];
  [nc removeObserver:oe];
  if (began == 0 && ms < 200.0) {
    printf("mac_tray_menu_tracking: SKIP: AppKit tracked no menu from the status item here (performClick: back after "
           "%.0f ms, app active=%d)\n", ms, (int)NSApp.isActive);
    return;
  }
  drain_main_queue_once();
  printf("mac_tray_menu_tracking: AppKit tracked the tray's menu for %.0f ms (began %d, ended %d), held look after it=%d\n",
         ms, began, ended, (int)tray_button_pressed(btn));
  CHECK(ended > 0);
  CHECK(tray_button_pressed(btn));
}

// A real left click posted to the HID tap over the status bar button while pressed hold is active.
// Skips without moving the pointer or asserting where the session lacks post-event permission or the
// status item does not settle in the menu bar within 2 s.
static void test_tray_pressed_over_real_click(NSStatusBarButton *btn) {
  BOOL may_post = CGPreflightPostEventAccess();
  __block NSWindow *bw = nil;
  __block NSRect sr = NSZeroRect;
  __block NSPoint center_cocoa = NSZeroPoint;
  __block BOOL on_screen = NO;
  BOOL (^probe)(void) = ^BOOL {
    bw = btn.window;
    sr = bw ? [bw convertRectToScreen:[btn convertRect:btn.bounds toView:nil]] : NSZeroRect;
    on_screen = NO;
    if (bw && bw.isVisible && sr.size.width > 0 && sr.size.height > 0) {
      center_cocoa = NSMakePoint(NSMidX(sr), NSMidY(sr));
      for (NSScreen *sc in NSScreen.screens) {
        // (in the menu bar: wholly on this screen and above what the screen leaves to windows)
        if (NSContainsRect(sc.frame, sr) && NSMinY(sr) >= NSMaxY(sc.visibleFrame) - 1.0) {
          on_screen = YES;
          break;
        }
      }
    }
    return on_screen;
  };
  if (may_post) {
    if (!probe()) tip_pump(probe, 2.0);
  } else {
    probe();
  }
  if (!may_post || !on_screen) {
    printf("mac_tray_real_click: SKIP: no real click handed over (may post events=%d, status item in the menu bar=%d, "
           "window=%d visible=%d frame=%.0f,%.0f %.0fx%.0f screens=%d active=%d)\n",
           (int)may_post, (int)on_screen, (int)(bw != nil), (int)(bw ? bw.isVisible : NO),
           sr.origin.x, sr.origin.y, sr.size.width, sr.size.height, (int)NSScreen.screens.count, (int)NSApp.isActive);
    return;
  }
  CGFloat top = NSScreen.screens.firstObject.frame.size.height;
  CGPoint q = CGPointMake(center_cocoa.x, top - center_cocoa.y);
  CGEventRef down = CGEventCreateMouseEvent(NULL, kCGEventLeftMouseDown, q, kCGMouseButtonLeft);
  CGEventRef up = CGEventCreateMouseEvent(NULL, kCGEventLeftMouseUp, q, kCGMouseButtonLeft);
  if (!down || !up) {
    if (down) CFRelease(down);
    if (up) CFRelease(up);
    printf("mac_tray_real_click: SKIP: could not make the mouse events\n");
    return;
  }
  drain_system_posts();
  NSPoint saved_cocoa = NSEvent.mouseLocation;
  CGPoint saved_q = CGPointMake(saved_cocoa.x, top - saved_cocoa.y);
  CGWarpMouseCursorPosition(q);
  CGEventPost(kCGHIDEventTap, down);
  CGEventPost(kCGHIDEventTap, up);
  CFRelease(down);
  CFRelease(up);
  // Safety net on a global concurrent queue: if mouseUp was dropped while AppKit tracks mouseDown on
  // the main thread, post a second mouseUp after ~1 s so tracking always finishes.
  static atomic_bool click_pump_done;
  atomic_store(&click_pump_done, false);
  dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(1.0 * NSEC_PER_SEC)),
                 dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
                   if (atomic_load(&click_pump_done)) return;
                   CGEventRef fallback = CGEventCreateMouseEvent(NULL, kCGEventLeftMouseUp, q, kCGMouseButtonLeft);
                   if (fallback) {
                     CGEventPost(kCGHIDEventTap, fallback);
                     CFRelease(fallback);
                   }
                 });
  NSMutableArray<NSDictionary *> *got = [NSMutableArray array];
  tip_pump(^BOOL {
    for (NSDictionary *p in drain_system_posts()) {
      if (p[@"tray_activate"]) [got addObject:p];
    }
    return got.count > 0;
  }, 2.0);
  tip_pump(^BOOL { return NO; }, 0.3);
  atomic_store(&click_pump_done, true);
  for (NSDictionary *p in drain_system_posts()) {
    if (p[@"tray_activate"]) [got addObject:p];
  }
  CGWarpMouseCursorPosition(saved_q);
  if (got.count == 0) {
    printf("mac_tray_real_click: SKIP: the posted click did not reach the status item (may post events=1, app active=%d)\n",
           (int)NSApp.isActive);
    return;
  }
  int activations = (int)got.count;
  NSString *kind = activations > 0 ? got[0][@"tray_activate"][@"kind"] : nil;
  // The local event monitor, trayClicked:, and the default-mode run loop observer restore
  // the held pressed look on kCFRunLoopDefaultMode after tracking ends; drain that turn first.
  drain_main_queue_once();
  BOOL held = tray_button_pressed(btn);
  printf("mac_tray_real_click: delivered: activations=%d kind=%s held after mouse up=%d\n", activations,
         kind.UTF8String ?: "none", (int)held);
  if (!held) {
    fprintf(stderr, "diag mac_tray_real_click: hold=%d btn=%p highlighted=%d cell.highlighted=%d state=%ld\n",
            (int)tray_pressed_hold, (__bridge void *)btn, (int)btn.highlighted,
            (int)(btn ? btn.cell.highlighted : NO), (long)(btn ? btn.state : -1));
  }
  CHECK(activations == 1 && [kind isEqual:@"primary"]);
  CHECK(held);
}

static void test_tray_pressed_hold_runloop_and_updates(void) {
  NSString *base_b64 = test_png_b64(36, 36);
  NSString *ov_b64 = test_png_b64(72, 36);
  NSString *both = [NSString stringWithFormat:@"\"left\":\"event\",\"right\":\"event\",\"hover\":\"event\",\"icon_png\":\"%@\",\"title\":\"Base\"", base_b64];
  test_tray_menu(both);
  NSStatusBarButton *btn = tray_item.button;
  CHECK(btn != nil && tray_left_event && tray_hover_event);

  // 1. RunLoop-mode restoration across realistic click hold durations (120 ms and 335 ms):
  //    - pressed=true set during NSEventTrackingRunLoopMode schedules restoration on kCFRunLoopDefaultMode
  //      only (must not fire prematurely while tracking is still active);
  //    - once tracking ends and clears the button highlight, entering NSDefaultRunLoopMode immediately
  //      restores highlighted == YES, cell.highlighted == YES, state == NSControlStateValueOn.
  const double hold_secs[] = {0.120, 0.335};
  for (int i = 0; i < 2; i++) {
    CHECK(test_tray_update_ns(@"{\"pressed\":false}") == 1);
    drain_main_queue_once();
    CHECK(!tray_pressed_hold && tray_pressed_runloop_observer == NULL && !tray_pressed_restore_pending);

    CFTimeInterval end_at = CACurrentMediaTime() + hold_secs[i];
    __block BOOL saw_tracking_deferred = NO;
    // Simulate AppKit's nested NSEventTrackingRunLoopMode loop while mouse is held down.
    if (i == 0) {
      // Fresh click: pressed=false at mouseDown, app sets pressed=true inside tracking.
      CFRunLoopPerformBlock(CFRunLoopGetMain(), (__bridge CFStringRef)NSEventTrackingRunLoopMode, ^{
        check_tray_press(NSEventTypeLeftMouseDown, 0, @"primary");
        CHECK(test_tray_update_ns(@"{\"pressed\":true}") == 1);
        CHECK(tray_pressed_hold && tray_pressed_runloop_observer != NULL && tray_pressed_restore_pending);
      });
    } else {
      // Already-held click: trayClicked: runs while pressed=true inside tracking.
      CHECK(test_tray_update_ns(@"{\"pressed\":true}") == 1);
      drain_main_queue_once();
      CHECK(!tray_pressed_restore_pending);
      CFRunLoopPerformBlock(CFRunLoopGetMain(), (__bridge CFStringRef)NSEventTrackingRunLoopMode, ^{
        check_tray_press(NSEventTypeLeftMouseDown, 0, @"primary");
        CHECK(tray_pressed_hold && tray_pressed_runloop_observer != NULL && tray_pressed_restore_pending);
      });
    }
    while (CACurrentMediaTime() < end_at) {
      CFRunLoopRunInMode((__bridge CFStringRef)NSEventTrackingRunLoopMode, 0.02, false);
    }
    // Simulate AppKit clearing the highlight on mouseUp just before leaving tracking.
    [btn highlight:NO];
    btn.cell.highlighted = NO;
    btn.state = NSControlStateValueOff;
    CHECK(tray_button_released(btn));
    // Pumping NSEventTrackingRunLoopMode must NOT fire the default-mode restore prematurely.
    CFRunLoopRunInMode((__bridge CFStringRef)NSEventTrackingRunLoopMode, 0.01, false);
    saw_tracking_deferred = (tray_pressed_restore_pending && tray_button_released(btn));
    CHECK(saw_tracking_deferred);

    // Exiting tracking to NSDefaultRunLoopMode restores the pressed look immediately with no delay.
    CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.01, false);
    CHECK(tray_button_pressed(btn) && !tray_pressed_restore_pending);
  }

  // 1a. Block-only path: without tray_pressed_runloop_observer, CFRunLoopPerformBlock on
  //     kCFRunLoopDefaultMode alone waits out NSEventTrackingRunLoopMode and restores highlight.
  CHECK(tray_pressed_hold && tray_pressed_runloop_observer != NULL && !tray_pressed_restore_pending);
  CFRunLoopObserverInvalidate(tray_pressed_runloop_observer);
  CFRelease(tray_pressed_runloop_observer);
  tray_pressed_runloop_observer = NULL;
  tray_schedule_pressed_restore();
  CHECK(tray_pressed_restore_pending);
  [btn highlight:NO];
  btn.cell.highlighted = NO;
  btn.state = NSControlStateValueOff;
  CHECK(tray_button_released(btn));
  CFRunLoopRunInMode((__bridge CFStringRef)NSEventTrackingRunLoopMode, 0.01, false);
  CHECK(tray_pressed_restore_pending && tray_button_released(btn));
  CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.01, false);
  CHECK(tray_button_pressed(btn) && !tray_pressed_restore_pending);
  tray_install_pressed_monitor();
  CHECK(tray_pressed_runloop_observer != NULL);

  // 1b. Observer-only path: with no queued restore block, verify tray_pressed_runloop_observer
  //     (order 0) restores highlight specifically during kCFRunLoopBeforeWaiting (before an
  //     order 1 probe observer, not merely on kCFRunLoopExit).
  CHECK(tray_pressed_hold && tray_pressed_runloop_observer != NULL && !tray_pressed_restore_pending);
  __block BOOL probe_saw_before_waiting = NO;
  __block BOOL probe_saw_pressed = NO;
  CFRunLoopObserverRef probe = CFRunLoopObserverCreateWithHandler(
      kCFAllocatorDefault,
      kCFRunLoopBeforeWaiting,
      true,
      1,
      ^(CFRunLoopObserverRef observer, CFRunLoopActivity activity) {
        (void)observer;
        (void)activity;
        probe_saw_before_waiting = YES;
        probe_saw_pressed = tray_button_pressed(btn);
      });
  CHECK(probe != NULL);
  CFRunLoopAddObserver(CFRunLoopGetMain(), probe, kCFRunLoopDefaultMode);
  [btn highlight:NO];
  btn.cell.highlighted = NO;
  btn.state = NSControlStateValueOff;
  CHECK(tray_button_released(btn));
  CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.01, false);
  CFRunLoopObserverInvalidate(probe);
  CFRelease(probe);
  CHECK(probe_saw_before_waiting && probe_saw_pressed && tray_button_pressed(btn));

  // 1c. No-op update `{}` while already lit must not schedule a restore or wake up the run loop.
  drain_main_queue_once();
  CHECK(tray_pressed_hold && tray_button_pressed(btn) && !tray_pressed_restore_pending);
  CHECK(test_tray_update_ns(@"{}") == 1);
  CHECK(tray_pressed_hold && tray_button_pressed(btn) && !tray_pressed_restore_pending);
  // No-op template update on an overlay with the same template value must also skip scheduling.
  NSString *tpl_on = [NSString stringWithFormat:@"{\"icon_png\":\"%@\"}", ov_b64];
  CHECK(test_tray_update_ns(tpl_on) == 1);
  drain_main_queue_once();
  CHECK(tray_overlay_image != nil && tray_overlay_image.isTemplate == YES && !tray_pressed_restore_pending);
  CHECK(test_tray_update_ns(@"{\"template\":true}") == 1);
  CHECK(tray_button_pressed(btn) && !tray_pressed_restore_pending);
  CHECK(test_tray_update_ns(@"{\"icon_png\":\"\"}") == 1);
  drain_main_queue_once();
  CHECK(tray_overlay_image == nil && !tray_pressed_restore_pending);
  // Empty `{}` still restores if the button had lost highlight.
  [btn highlight:NO];
  btn.cell.highlighted = NO;
  btn.state = NSControlStateValueOff;
  CHECK(test_tray_update_ns(@"{}") == 1);
  CHECK(tray_pressed_hold && tray_button_pressed(btn));
  drain_main_queue_once();
  CHECK(!tray_pressed_restore_pending);

  // 1d. P1 regression: pressed=true -> left click -> pressed=false -> AppKit re-lights after
  //     trayClicked: returns -> deferred clear must release the button.
  check_tray_press(NSEventTypeLeftMouseDown, 0, @"primary");
  CHECK(test_tray_update_ns(@"{\"pressed\":false}") == 1);
  CHECK(!tray_pressed_hold && tray_pressed_runloop_observer == NULL);
  tray_button_press_look(btn);
  CHECK(!tray_button_released(btn));
  drain_main_queue_once();
  CHECK(!tray_pressed_hold && tray_button_released(btn));
  CHECK(test_tray_update_ns(@"{\"pressed\":true}") == 1);
  drain_main_queue_once();
  CHECK(tray_pressed_hold && tray_button_pressed(btn) && !tray_pressed_restore_pending);

  // 2. Updates without a `pressed` field must keep/re-apply highlight while tray_pressed_hold == YES.
  NSString *ov_json = [NSString stringWithFormat:@"{\"icon_png\":\"%@\"}", ov_b64];
  NSString *updates[] = {
    @"{\"length\":44}",
    @"{\"length\":0}",
    ov_json,
    @"{\"template\":false}",
    @"{\"icon_png\":\"\"}",
  };
  for (int i = 0; i < 5; i++) {
    [btn highlight:NO];
    btn.cell.highlighted = NO;
    btn.state = NSControlStateValueOff;
    CHECK(test_tray_update_ns(updates[i]) == 1);
    CHECK(tray_pressed_hold && tray_button_pressed(btn));
    drain_main_queue_once();
    CHECK(tray_button_pressed(btn));
  }
  CHECK(tray_overlay_image == nil && tray_item.length == NSVariableStatusItemLength);

  // tray_set_lines preserves pressed hold.
  [btn highlight:NO];
  btn.cell.highlighted = NO;
  btn.state = NSControlStateValueOff;
  mb_host_tray_set_lines("12", 2, "34", 2);
  CHECK(tray_pressed_hold && tray_button_pressed(btn));
  [btn highlight:NO];
  btn.cell.highlighted = NO;
  btn.state = NSControlStateValueOff;
  mb_host_tray_set_lines("", 0, "", 0);
  CHECK(tray_pressed_hold && tray_button_pressed(btn));

  // Re-running menu_setup with a new shape preserves pressed hold on the button.
  [btn highlight:NO];
  btn.cell.highlighted = NO;
  btn.state = NSControlStateValueOff;
  NSString *rebuilt = [NSString stringWithFormat:@"\"left\":\"event\",\"right\":\"event\",\"hover\":\"event\",\"icon_png\":\"%@\",\"title\":\"Base2\"", base_b64];
  test_tray_menu(rebuilt);
  btn = tray_item.button;
  CHECK(btn != nil && tray_pressed_hold && tray_button_pressed(btn));

  // Delayed status-item window move notification preserves pressed hold.
  if (btn.window) {
    [btn highlight:NO];
    btn.cell.highlighted = NO;
    btn.state = NSControlStateValueOff;
    [NSNotificationCenter.defaultCenter postNotificationName:NSWindowDidMoveNotification object:btn.window];
    CHECK(tray_pressed_hold && tray_button_pressed(btn));
  }

  // 3. pressed:false clears highlight and unregisters monitor + menu observer + run-loop observer.
  CHECK(test_tray_update_ns(@"{\"pressed\":false}") == 1);
  CHECK(!tray_pressed_hold && tray_button_released(btn));
  CHECK(tray_pressed_monitor == nil && tray_pressed_menu_observer == nil && tray_pressed_runloop_observer == NULL);
  CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.01, false);
  drain_main_queue_once();
  CHECK(tray_button_released(btn) && !tray_pressed_restore_pending);

  // Removing tray item while held also cleans up all observers/monitors.
  CHECK(test_tray_update_ns(@"{\"pressed\":true}") == 1);
  CHECK(tray_pressed_hold && tray_pressed_monitor != nil && tray_pressed_menu_observer != nil &&
        tray_pressed_runloop_observer != NULL);
  mb_host_menu_setup(mb_string_from_ns(@"[]"));
  CHECK(tray_item == nil && !tray_pressed_hold);
  CHECK(tray_pressed_monitor == nil && tray_pressed_menu_observer == nil && tray_pressed_runloop_observer == NULL);
  CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.01, false);
  drain_main_queue_once();
  CHECK(!tray_pressed_restore_pending);
  printf("mac_tray_panel: pressed hold runloop tracking (120/335ms), keep-on-update, and teardown ok\n");
}

static void test_tray_update_and_place(void) {
  // 0. Without a tray item, tray_update returns false and tray_place returns empty string.
  mb_host_menu_setup(mb_string_from_ns(@"[]"));
  CHECK(tray_item == nil);
  CHECK(test_tray_update_ns(@"{\"length\":48}") == 0);
  CHECK(test_tray_place_dict() == nil);

  NSString *base_b64 = test_png_b64(36, 36);
  NSString *ov_b64 = test_png_b64(72, 36);
  NSString *pill_b64 = test_png_b64(144, 54);
  NSData *full_png = test_png(36, 36);
  NSString *cut_b64 = [[full_png subdataWithRange:NSMakeRange(0, full_png.length / 2)] base64EncodedStringWithOptions:0];

  NSString *both = [NSString stringWithFormat:@"\"left\":\"event\",\"right\":\"event\",\"icon_png\":\"%@\",\"title\":\"Base\"", base_b64];
  test_tray_menu(both);
  NSStatusBarButton *btn = tray_item.button;
  CHECK(btn != nil && tray_base_image != nil);
  NSImage *orig_base = tray_base_image;

  // 1. Overlay image: default 18pt height, data: prefix, template default true, pixel reps unscaled.
  NSString *ov_json = [NSString stringWithFormat:@"{\"icon_png\":\"data:image/png;base64,%@\"}", ov_b64];
  CHECK(test_tray_update_ns(ov_json) == 1);
  CHECK(btn.image != orig_base && btn.image == tray_overlay_image);
  CHECK(btn.title.length == 0);
  CHECK(fabs(btn.image.size.height - 18.0) < 0.01 && fabs(btn.image.size.width - 36.0) < 0.01);
  CHECK(btn.image.isTemplate == YES);
  NSBitmapImageRep *rep = (NSBitmapImageRep *)btn.image.representations.firstObject;
  CHECK([rep isKindOfClass:NSBitmapImageRep.class] && rep.pixelsWide == 72 && rep.pixelsHigh == 36);

  // Custom height 21.6pt, template: false, proportional width, pixel reps unscaled.
  NSString *pill_json = [NSString stringWithFormat:@"{\"icon_png\":\"%@\",\"height\":21.6,\"template\":false}", pill_b64];
  CHECK(test_tray_update_ns(pill_json) == 1);
  CHECK(btn.image == tray_overlay_image);
  CHECK(fabs(btn.image.size.height - 21.6) < 0.01);
  double expect_w = round(21.6 * 144.0 / 54.0 * 2.0) / 2.0;
  CHECK(fabs(btn.image.size.width - expect_w) < 0.01);
  CHECK(btn.image.isTemplate == NO);
  rep = (NSBitmapImageRep *)btn.image.representations.firstObject;
  CHECK([rep isKindOfClass:NSBitmapImageRep.class] && rep.pixelsWide == 144 && rep.pixelsHigh == 54);

  // During overlay, tray_set_lines and re-running menu_setup update underlying base without replacing the overlay.
  NSImage *active_overlay = btn.image;
  mb_host_tray_set_lines("12", 2, "34", 2);
  CHECK(btn.image == active_overlay && btn.title.length == 0);
  NSString *new_base_b64 = test_png_b64(54, 54);
  NSString *updated_both = [NSString stringWithFormat:@"\"left\":\"event\",\"right\":\"event\",\"icon_png\":\"%@\",\"title\":\"Base2\"", new_base_b64];
  test_tray_menu(updated_both);
  CHECK(btn.image == active_overlay && btn.title.length == 0);
  CHECK(tray_base_image != orig_base && [tray_base_title isEqualToString:@"Base2"]);
  // Removing overlay restores the latest lines (since tray_set_lines is active).
  CHECK(test_tray_update_ns(@"{\"icon_png\":\"\"}") == 1);
  CHECK(tray_overlay_image == nil);
  CHECK(btn.image != active_overlay && btn.image != tray_base_image && btn.title.length == 0);
  // Clearing lines restores the latest base image and title.
  mb_host_tray_set_lines("", 0, "", 0);
  CHECK(btn.image == tray_base_image && [btn.title isEqualToString:@"Base2"]);
  // Overlay -> clear without lines restores button.image == tray_base_image directly.
  CHECK(test_tray_update_ns(ov_json) == 1);
  CHECK(btn.image == tray_overlay_image);
  CHECK(test_tray_update_ns(@"{\"icon_png\":\"\"}") == 1);
  CHECK(btn.image == tray_base_image && [btn.title isEqualToString:@"Base2"]);

  // 2. Length: 48 -> 48; 0 -> NSVariableStatusItemLength.
  CHECK(test_tray_update_ns(@"{\"length\":48}") == 1);
  CHECK(fabs(tray_item.length - 48.0) < 0.01);
  CHECK(test_tray_update_ns(@"{\"length\":0}") == 1);
  CHECK(tray_item.length == NSVariableStatusItemLength);

  // 3. Atomicity: invalid PNG with valid length and pressed -> returns 0 and nothing changes.
  NSImage *before_img = btn.image;
  CGFloat before_len = tray_item.length;
  BOOL before_pressed = tray_pressed_hold;
  NSString *bad_png = [NSString stringWithFormat:@"{\"icon_png\":\"%@\",\"length\":60,\"pressed\":true}", cut_b64];
  CHECK(test_tray_update_ns(bad_png) == 0);
  CHECK(btn.image == before_img && tray_item.length == before_len && tray_pressed_hold == before_pressed);
  CHECK(tray_button_released(btn));
  // Non-object JSON, over-height, over-width, negative length -> returns 0 and nothing changes.
  CHECK(test_tray_update_ns(@"[]") == 0);
  CHECK(test_tray_update_ns(@"not-json") == 0);
  NSString *over_h = [NSString stringWithFormat:@"{\"icon_png\":\"%@\",\"height\":99,\"length\":60,\"pressed\":true}", ov_b64];
  CHECK(test_tray_update_ns(over_h) == 0);
  CHECK(btn.image == before_img && tray_item.length == before_len && !tray_pressed_hold);
  NSString *over_w = [NSString stringWithFormat:@"{\"icon_png\":\"%@\",\"height\":18,\"length\":60,\"pressed\":true}", test_png_b64(400, 18)];
  CHECK(test_tray_update_ns(over_w) == 0);
  CHECK(btn.image == before_img && tray_item.length == before_len && !tray_pressed_hold);
  // Half-point width rounding boundary: 890x100 @ 18pt -> 160.2 -> 160.0 (accepted);
  // 892x100 @ 18pt -> 160.56 -> 160.5 (rejected atomically with length and pressed).
  NSString *edge_ok = [NSString stringWithFormat:@"{\"icon_png\":\"%@\",\"height\":18}", test_png_b64(890, 100)];
  CHECK(test_tray_update_ns(edge_ok) == 1);
  CHECK(fabs(btn.image.size.width - 160.0) < 0.01 && fabs(btn.image.size.height - 18.0) < 0.01);
  NSImage *edge_img = btn.image;
  NSString *edge_bad = [NSString stringWithFormat:@"{\"icon_png\":\"%@\",\"height\":18,\"length\":64,\"pressed\":true}", test_png_b64(892, 100)];
  CHECK(test_tray_update_ns(edge_bad) == 0);
  CHECK(btn.image == edge_img && tray_item.length == before_len && !tray_pressed_hold);
  CHECK(test_tray_update_ns(@"{\"icon_png\":\"\"}") == 1);
  CHECK(btn.image == before_img);
  CHECK(test_tray_update_ns(@"{\"length\":-5,\"pressed\":true}") == 0);
  CHECK(tray_item.length == before_len && !tray_pressed_hold);
  CHECK(test_tray_update_ns(@"{\"height\":0,\"pressed\":true}") == 0);
  CHECK(!tray_pressed_hold);

  // 4. Pressed hold: stays pressed across clicks, main queue drain, panel reveal, and menu tracking.
  CHECK(test_tray_update_ns(@"{\"pressed\":true}") == 1);
  CHECK(tray_pressed_hold && tray_button_pressed(btn));
  NSEventType types[] = {NSEventTypeLeftMouseDown, NSEventTypeRightMouseDown};
  NSString *kinds[] = {@"primary", @"secondary"};
  for (int i = 0; i < 2; i++) {
    check_tray_press(types[i], 0, kinds[i]);
    CHECK(tray_button_pressed(btn));
    [btn highlight:NO];
    btn.state = NSControlStateValueOff;
    drain_main_queue_once();
    CHECK(tray_button_pressed(btn));
  }
  int wid = win_open(@"{\"panel\":true,\"visible\":false,\"x\":140,\"y\":36,\"w\":200,\"h\":160}");
  MBWinSlot *slot = win_slots[@(wid)];
  CHECK(wid > 0 && slot.panel);
  if (slot) {
    held_shown(slot.view);
    mb_host_window_set_visible(wid, 1);
    held_shown(slot.view);
    CHECK(tray_button_pressed(btn));
    mb_host_window_set_visible(wid, 1);
    CHECK(tray_button_pressed(btn));
    BOOL saved_in_bundle = fake_in_bundle;
    fake_in_bundle = YES;
    mb_host_windows(3, wid, NULL);
    drain_main_queue_once();
    fake_in_bundle = saved_in_bundle;
    CHECK(win_slots[@(wid)] == nil);
  }
  test_tray_pressed_over_real_click(btn);
  // pressed: false immediately clears pressed look.
  CHECK(test_tray_update_ns(@"{\"pressed\":false}") == 1);
  CHECK(!tray_pressed_hold && tray_button_released(btn));

  // System-menu mode (no "left":"event"): NSMenuDidEndTrackingNotification re-applies pressed hold on next turn,
  // stops doing so after pressed: false, and removes observer cleanly when tray item is removed.
  test_tray_menu(@"\"title\":\"MenuOnly\"");
  btn = tray_item.button;
  NSMenu *sys_menu = tray_item.menu;
  CHECK(btn != nil && sys_menu != nil && !tray_left_event);
  CHECK(test_tray_update_ns(@"{\"pressed\":true}") == 1);
  CHECK(tray_pressed_hold && tray_pressed_menu_observer != nil && tray_button_pressed(btn));
  [btn highlight:NO];
  btn.state = NSControlStateValueOff;
  [NSNotificationCenter.defaultCenter postNotificationName:NSMenuDidEndTrackingNotification object:sys_menu];
  drain_main_queue_once();
  CHECK(tray_button_pressed(btn));
  // The menu given anew while the one before is still tracked: the old menu's end brings the held look back too.
  NSMenu *old_menu = sys_menu;
  test_tray_menu(@"\"title\":\"MenuOnly2\"");
  CHECK(tray_item.button == btn && tray_item.menu != nil && tray_item.menu != old_menu && tray_pressed_hold);
  [btn highlight:NO];
  btn.state = NSControlStateValueOff;
  [NSNotificationCenter.defaultCenter postNotificationName:NSMenuDidEndTrackingNotification object:old_menu];
  drain_main_queue_once();
  CHECK(tray_button_pressed(btn));
  sys_menu = tray_item.menu;
  test_tray_pressed_over_menu_tracking(btn);
  CHECK(test_tray_update_ns(@"{\"pressed\":false}") == 1);
  CHECK(!tray_pressed_hold && tray_pressed_menu_observer == nil && tray_button_released(btn));
  [NSNotificationCenter.defaultCenter postNotificationName:NSMenuDidEndTrackingNotification object:sys_menu];
  drain_main_queue_once();
  CHECK(tray_button_released(btn));
  CHECK(test_tray_update_ns(@"{\"pressed\":true}") == 1);
  CHECK(tray_pressed_menu_observer != nil);
  mb_host_menu_setup(mb_string_from_ns(@"[]"));
  CHECK(tray_item == nil && !tray_pressed_hold && tray_pressed_menu_observer == nil);
  [NSNotificationCenter.defaultCenter postNotificationName:NSMenuDidEndTrackingNotification object:sys_menu];
  drain_main_queue_once();
  CHECK(tray_pressed_menu_observer == nil);
  test_tray_menu(both);
  btn = tray_item.button;
  CHECK(btn != nil);

  // Removing tray item clears pressed hold, overlay, and length.
  CHECK(test_tray_update_ns([NSString stringWithFormat:@"{\"icon_png\":\"%@\",\"length\":52,\"pressed\":true}", ov_b64]) == 1);
  CHECK(tray_pressed_hold && tray_overlay_image != nil && fabs(tray_item.length - 52.0) < 0.01);
  mb_host_menu_setup(mb_string_from_ns(@"[]"));
  CHECK(tray_item == nil && !tray_pressed_hold && tray_overlay_image == nil && tray_explicit_length == 0);
  test_tray_menu(both);
  btn = tray_item.button;
  CHECK(btn != nil && !tray_pressed_hold && tray_button_released(btn) && tray_item.length == NSVariableStatusItemLength);

  // 5. Placement: matches tray_activate coordinates and tracks appearance dark/light.
  NSDictionary *place = test_tray_place_dict();
  CHECK(place != nil);
  NSEvent *ev = [NSEvent mouseEventWithType:NSEventTypeLeftMouseDown location:NSZeroPoint modifierFlags:0 timestamp:0
                               windowNumber:btn.window.windowNumber context:nil eventNumber:1 clickCount:1 pressure:1];
  Method method = class_getInstanceMethod(NSApp.class, @selector(currentEvent));
  IMP fake = imp_implementationWithBlock(^NSEvent *(id app) { return ev; });
  IMP original = method_setImplementation(method, fake);
  CHECK([btn sendAction:btn.action to:btn.target]);
  method_setImplementation(method, original);
  imp_removeBlock(fake);
  NSArray<NSDictionary *> *posts = drain_system_posts();
  CHECK(posts.count == 1);
  NSDictionary *act = posts[0][@"tray_activate"];
  CHECK(act != nil);
  NSArray<NSString *> *keys = @[ @"x", @"y", @"w", @"h", @"work_x", @"work_y", @"work_w", @"work_h", @"scale" ];
  for (NSString *k in keys) {
    CHECK(fabs([place[k] doubleValue] - [act[k] doubleValue]) < 0.01);
  }
  btn.appearance = [NSAppearance appearanceNamed:NSAppearanceNameDarkAqua];
  NSDictionary *dark_place = test_tray_place_dict();
  CHECK(dark_place != nil && [dark_place[@"dark"] boolValue] == YES);
  btn.appearance = [NSAppearance appearanceNamed:NSAppearanceNameAqua];
  NSDictionary *light_place = test_tray_place_dict();
  CHECK(light_place != nil && [light_place[@"dark"] boolValue] == NO);
  btn.appearance = nil;

  drain_system_posts();
  mb_host_menu_setup(mb_string_from_ns(@"[]"));
  CHECK(tray_item == nil && test_tray_place_dict() == nil);
}

static void check_tray_hover_payload(NSDictionary *post, BOOL want_entered, MBTrayPlace want_place) {
  NSDictionary *h = post[@"tray_hover"];
  CHECK([h isKindOfClass:NSDictionary.class]);
  id raw_entered = h[@"entered"];
  CHECK(raw_entered != nil && CFGetTypeID((__bridge CFTypeRef)raw_entered) == CFBooleanGetTypeID());
  CHECK([raw_entered boolValue] == want_entered);
  CHECK(fabs([h[@"x"] doubleValue] - want_place.sr.origin.x) < 0.01);
  CHECK(fabs([h[@"y"] doubleValue] - want_place.sr.origin.y) < 0.01);
  CHECK(fabs([h[@"w"] doubleValue] - want_place.sr.size.width) < 0.01);
  CHECK(fabs([h[@"h"] doubleValue] - want_place.sr.size.height) < 0.01);
  CHECK(fabs([h[@"work_x"] doubleValue] - want_place.vf.origin.x) < 0.01);
  CHECK(fabs([h[@"work_y"] doubleValue] - want_place.vf.origin.y) < 0.01);
  CHECK(fabs([h[@"work_w"] doubleValue] - want_place.vf.size.width) < 0.01);
  CHECK(fabs([h[@"work_h"] doubleValue] - want_place.vf.size.height) < 0.01);
  CHECK(fabs([h[@"scale"] doubleValue] - want_place.scale) < 0.001);
}

static void check_tray_ax_help(NSStatusBarButton *btn, NSString *want_tip, NSString *want_help) {
  if (want_tip) {
    CHECK([btn.toolTip isEqualToString:want_tip]);
  } else {
    CHECK(btn.toolTip == nil);
  }
  id ax = NSAccessibilityUnignoredDescendant(btn);
  CHECK(ax != nil);
  NSString *btn_help = btn.accessibilityHelp;
  NSString *ax_help = [ax accessibilityHelp];
  NSString *ax_attr = [ax accessibilityAttributeValue:NSAccessibilityHelpAttribute];
  if (want_help) {
    CHECK([btn_help isEqualToString:want_help]);
    CHECK([ax_help isEqualToString:want_help]);
    CHECK([ax_attr isEqualToString:want_help]);
  } else {
    CHECK(btn_help == nil);
    CHECK(ax_help == nil);
    CHECK(ax_attr == nil);
  }
}

@interface MBFakeTrayHoverItem : NSObject
@property(nonatomic, strong) NSStatusBarButton *button;
@property(nonatomic) CGFloat length;
@property(nonatomic) BOOL resizeWindowFrame;
@property(nonatomic) BOOL postResizeInSetLength;
@end
@interface MBFakeTrayHoverWindow : MockTrayWindow
@property(nonatomic, strong) id mockScreen;
@property(nonatomic) NSRect mockFrame;
@end
@implementation MBFakeTrayHoverWindow
- (NSRect)frame {
  return self.mockScreen ? self.mockFrame : [super frame];
}
- (NSScreen *)screen {
  return self.mockScreen ? (NSScreen *)self.mockScreen : [super screen];
}
- (NSRect)convertRectToScreen:(NSRect)rect {
  return self.mockScreen ? NSOffsetRect(rect, self.mockFrame.origin.x, self.mockFrame.origin.y)
                         : [super convertRectToScreen:rect];
}
- (NSPoint)convertPointFromScreen:(NSPoint)point {
  return self.mockScreen ? NSMakePoint(point.x - self.mockFrame.origin.x, point.y - self.mockFrame.origin.y)
                         : [super convertPointFromScreen:point];
}
- (NSRect)constrainFrameRect:(NSRect)r toScreen:(NSScreen *)s {
  (void)s;
  return r;
}
@end
@implementation MBFakeTrayHoverItem
- (void)setLength:(CGFloat)length {
  _length = length;
  if (self.button && length > 0) {
    NSRect f = self.button.frame;
    f.size.width = length;
    self.button.frame = f;
    if (self.resizeWindowFrame) {
      NSView *sup = self.button.superview;
      if (sup) {
        NSRect sf = sup.frame;
        sf.size.width = length;
        sup.frame = sf;
      }
      if ([self.button.window isKindOfClass:MBFakeTrayHoverWindow.class]) {
        MBFakeTrayHoverWindow *fw = (MBFakeTrayHoverWindow *)self.button.window;
        if (fw.mockScreen) {
          NSRect wf = fw.mockFrame;
          wf.size.width = length;
          fw.mockFrame = wf;
          id saved_screen = fw.mockScreen;
          fw.mockScreen = nil;
          [fw setContentSize:NSMakeSize(length, wf.size.height)];
          fw.mockScreen = saved_screen;
          if (self.postResizeInSetLength) {
            [NSNotificationCenter.defaultCenter postNotificationName:NSWindowDidResizeNotification object:fw];
          }
        }
      }
    }
  }
}
@end

static BOOL test_fake_screen_active = NO;
static NSRect test_fake_visible_frame = {0};
static CGFloat test_fake_scale = 2.0;
static NSRect (*orig_screen_visible_frame)(id, SEL) = NULL;
static CGFloat (*orig_screen_backing_scale)(id, SEL) = NULL;

static NSRect swizzled_screen_visible_frame(id self, SEL _cmd) {
  if (test_fake_screen_active) return test_fake_visible_frame;
  return orig_screen_visible_frame(self, _cmd);
}

static CGFloat swizzled_screen_backing_scale(id self, SEL _cmd) {
  if (test_fake_screen_active) return test_fake_scale;
  return orig_screen_backing_scale(self, _cmd);
}

static void test_mac_tray_hover_and_a11y_help(void) {
  mb_host_menu_setup(mb_string_from_ns(@"[]"));
  drain_system_posts();
  test_use_fake_mouse = NO;
  test_fake_mouse = NSZeroPoint;

  // 1. Default without "hover": zero tracking areas, zero observer, zero owner; no toolTip when omitted.
  test_tray_menu(@"\"title\":\"Plain\"");
  NSStatusBarButton *btn = tray_item.button;
  CHECK(btn != nil);
  CHECK(!tray_hover_event && !tray_hovered);
  CHECK(tray_hover_area == nil && tray_hover_screen_observer == nil && tray_hover_owner == nil);
  CHECK(btn.trackingAreas.count == 0);
  check_tray_ax_help(btn, nil, nil);

  // 2. Three-state "accessibility_help" checked on both button and unignored AXButton cell:
  //    (a) omitted with "tooltip" keeps/restores toolTip-derived help (legacy compat);
  //    (b) non-empty sets custom accessibilityHelp without setting toolTip;
  //    (c) explicit "" clears accessibilityHelp even when toolTip is present;
  //    re-running mb_host_menu_setup updates all transitions (not skipped by menu_setup_again).
  test_tray_menu(@"\"title\":\"Plain\",\"tooltip\":\"Sync\"");
  btn = tray_item.button;
  check_tray_ax_help(btn, @"Sync", @"Sync");
  test_tray_menu(@"\"title\":\"Plain\",\"accessibility_help\":\"Open status popover\"");
  btn = tray_item.button;
  check_tray_ax_help(btn, nil, @"Open status popover");
  test_tray_menu(@"\"title\":\"Plain\",\"tooltip\":\"Tip\",\"accessibility_help\":\"Read me\"");
  check_tray_ax_help(btn, @"Tip", @"Read me");
  test_tray_menu(@"\"title\":\"Plain\",\"accessibility_help\":\"Show quick actions\"");
  check_tray_ax_help(btn, nil, @"Show quick actions");
  // Removing accessibility_help and reverting to tooltip-only restores toolTip-derived help.
  test_tray_menu(@"\"title\":\"Plain\",\"tooltip\":\"Reset\"");
  check_tray_ax_help(btn, @"Reset", @"Reset");
  // Explicit empty string clears accessibilityHelp even with tooltip set.
  test_tray_menu(@"\"title\":\"Plain\",\"tooltip\":\"Fallback\",\"accessibility_help\":\"\"");
  check_tray_ax_help(btn, @"Fallback", nil);
  test_tray_menu(@"\"title\":\"Plain\",\"accessibility_help\":\"\"");
  check_tray_ax_help(btn, nil, nil);
  test_tray_menu(@"\"title\":\"Plain\",\"accessibility_help\":\"Back\"");
  check_tray_ax_help(btn, nil, @"Back");
  test_tray_menu(@"\"title\":\"Plain\"");
  check_tray_ax_help(btn, nil, nil);

  // 3. "hover": "event" is independent of "left": "event" and installs exact NSTrackingArea on MBTrayHoverOwner.
  test_tray_menu(@"\"title\":\"HoverOnly\",\"hover\":\"event\",\"accessibility_help\":\"Hover me\"");
  btn = tray_item.button;
  CHECK(btn != nil && !tray_left_event && tray_item.menu != nil);
  CHECK(tray_hover_event && !tray_hovered);
  CHECK(tray_hover_area != nil && tray_hover_screen_observer != nil && tray_hover_owner != nil);
  CHECK([tray_hover_owner class] == [MBTrayHoverOwner class]);
  CHECK([btn class] == [NSStatusBarButton class]);
  CHECK(btn.trackingAreas.count == 1 && btn.trackingAreas.firstObject == tray_hover_area);
  NSTrackingArea *area = tray_hover_area;
  NSTrackingAreaOptions want_opts =
      NSTrackingMouseEnteredAndExited | NSTrackingActiveAlways | NSTrackingInVisibleRect;
  CHECK(NSEqualRects(area.rect, NSZeroRect));
  CHECK(area.options == want_opts);
  CHECK((area.options & NSTrackingMouseMoved) == 0);
  CHECK(area.owner == tray_hover_owner);
  CHECK(btn.toolTip == nil && [btn.accessibilityHelp isEqualToString:@"Hover me"]);

  // Edge deduplication + exact payload matching tray_read_place(btn, &place, NO).
  MBTrayHoverOwner *owner = (MBTrayHoverOwner *)tray_hover_owner;
  NSEvent *fake_ev = nil;
  [owner mouseExited:fake_ev];
  CHECK(!tray_hovered && drain_system_posts().count == 0);

  MBTrayPlace enter_place = {0};
  CHECK(tray_read_place(btn, &enter_place, NO));
  [owner mouseEntered:fake_ev];
  CHECK(tray_hovered);
  NSArray<NSDictionary *> *posts = drain_system_posts();
  CHECK(posts.count == 1);
  if (posts.count == 1) check_tray_hover_payload(posts[0], YES, enter_place);

  // Duplicate enter ignored.
  [owner mouseEntered:fake_ev];
  CHECK(tray_hovered && drain_system_posts().count == 0);

  MBTrayPlace exit_place = {0};
  CHECK(tray_read_place(btn, &exit_place, YES) || tray_read_place(btn, &exit_place, NO));
  [owner mouseExited:fake_ev];
  CHECK(!tray_hovered);
  posts = drain_system_posts();
  CHECK(posts.count == 1);
  if (posts.count == 1) check_tray_hover_payload(posts[0], NO, exit_place);

  // Duplicate exit ignored.
  [owner mouseExited:fake_ev];
  CHECK(!tray_hovered && drain_system_posts().count == 0);

  // 4a. Anti-stick: removing tray while hovered emits entered:false with last recorded MBTrayPlace.
  CHECK(tray_read_place(btn, &enter_place, NO));
  [owner mouseEntered:fake_ev];
  CHECK(tray_hovered && drain_system_posts().count == 1);
  mb_host_menu_setup(mb_string_from_ns(@"[]"));
  CHECK(tray_item == nil && !tray_hovered && !tray_hover_event);
  CHECK(tray_hover_area == nil && tray_hover_screen_observer == nil && tray_hover_owner == nil);
  posts = drain_system_posts();
  CHECK(posts.count == 1);
  if (posts.count == 1) check_tray_hover_payload(posts[0], NO, enter_place);

  // 4b. Anti-stick: disabling "hover" via mb_host_menu_setup while hovered emits entered:false.
  test_tray_menu(@"\"title\":\"HoverToggle\",\"hover\":\"event\"");
  btn = tray_item.button;
  owner = (MBTrayHoverOwner *)tray_hover_owner;
  CHECK(btn != nil && owner != nil && btn.trackingAreas.count == 1);
  CHECK(tray_read_place(btn, &enter_place, NO));
  [owner mouseEntered:fake_ev];
  CHECK(tray_hovered && drain_system_posts().count == 1);
  test_tray_menu(@"\"title\":\"HoverToggle\"");
  CHECK(!tray_hovered && !tray_hover_event);
  CHECK(tray_hover_area == nil && tray_hover_screen_observer == nil && tray_hover_owner == nil);
  CHECK(btn.trackingAreas.count == 0);
  posts = drain_system_posts();
  CHECK(posts.count == 1);
  if (posts.count == 1) check_tray_hover_payload(posts[0], NO, enter_place);

  // 4c. Anti-stick: mb_host_tray_update keeps hovered when mouse is inside, clears when outside.
  tray_resize_clear();
  test_tray_menu(@"\"title\":\"HoverResize\",\"hover\":\"event\"");
  btn = tray_item.button;
  owner = (MBTrayHoverOwner *)tray_hover_owner;
  CHECK(btn != nil && btn.window != nil && owner != nil);
  CHECK(test_tray_update_ns(@"{\"length\":60}") == 1);
  NSRect sr_cocoa = [btn.window convertRectToScreen:[btn convertRect:btn.bounds toView:nil]];
  test_use_fake_mouse = YES;
  if (btn.window.isVisible && sr_cocoa.size.width > 0 && sr_cocoa.size.height > 0) {
    // Near right edge stays inside after growing from 60 -> 64 pt; if geometry changed, tray_hover_reconcile()
    // says "in" again with the new place, and hover goes on.
    test_fake_mouse = NSMakePoint(NSMaxX(sr_cocoa) - 4.0, NSMidY(sr_cocoa));
    [owner mouseEntered:fake_ev];
    CHECK(tray_hovered && drain_system_posts().count == 1);
    MBTrayPlace before_grow = tray_hover_last_place;
    CHECK(test_tray_update_ns(@"{\"length\":64}") == 1);
    MBTrayPlace after_grow = {0};
    BOOL read_grow = tray_read_place(btn, &after_grow, YES);
    NSPoint local_after = [btn convertPoint:[btn.window convertPointFromScreen:test_fake_mouse] fromView:nil];
    BOOL inside_after = [btn mouse:local_after inRect:btn.visibleRect];
    BOOL geom_changed = !read_grow || !NSEqualRects(after_grow.sr, before_grow.sr) ||
                        !NSEqualRects(after_grow.vf, before_grow.vf) || after_grow.scale != before_grow.scale;
    posts = drain_system_posts();
    if (inside_after && !geom_changed) {
      CHECK(tray_hovered && posts.count == 0);
    } else if (inside_after) {
      CHECK(tray_hovered && posts.count == 1);
      if (posts.count == 1 && read_grow) check_tray_hover_payload(posts[0], YES, after_grow);
    } else {
      CHECK(!tray_hovered && posts.count == 1);
      if (posts.count == 1 && read_grow) check_tray_hover_payload(posts[0], NO, after_grow);
      [owner mouseEntered:fake_ev];
      CHECK(tray_hovered && drain_system_posts().count == 1);
    }
    NSRect sr_after = [btn.window convertRectToScreen:[btn convertRect:btn.bounds toView:nil]];

    // Move mouse outside and resize again -> emits entered:false.
    test_fake_mouse = NSMakePoint(NSMaxX(sr_after) + 200.0, NSMidY(sr_after));
    CHECK(test_tray_update_ns(@"{\"length\":40}") == 1);
    CHECK(!tray_hovered);
    posts = drain_system_posts();
    CHECK(posts.count == 1);
    if (posts.count == 1) {
      MBTrayPlace now_place = {0};
      CHECK(tray_read_place(btn, &now_place, YES));
      check_tray_hover_payload(posts[0], NO, now_place);
    }
  } else {
    // Headless fallback: ensure window-not-visible path emits entered:false using fallback place.
    CHECK(tray_read_place(btn, &enter_place, NO));
    [owner mouseEntered:fake_ev];
    CHECK(tray_hovered && drain_system_posts().count == 1);
    CHECK(test_tray_update_ns(@"{\"length\":40}") == 1);
    CHECK(!tray_hovered);
    posts = drain_system_posts();
    CHECK(posts.count == 1);
    if (posts.count == 1) check_tray_hover_payload(posts[0], NO, enter_place);
  }

  // 4d. Anti-stick: NSApplicationDidChangeScreenParametersNotification clears hovered when mouse outside.
  tray_resize_clear();
  [owner mouseEntered:fake_ev];
  CHECK(tray_hovered && drain_system_posts().count == 1);
  sr_cocoa = [btn.window convertRectToScreen:[btn convertRect:btn.bounds toView:nil]];
  test_fake_mouse = NSMakePoint(NSMaxX(sr_cocoa) + 300.0, NSMidY(sr_cocoa));
  [NSNotificationCenter.defaultCenter
      postNotificationName:NSApplicationDidChangeScreenParametersNotification
                    object:nil];
  CHECK(!tray_hovered);
  posts = drain_system_posts();
  CHECK(posts.count == 1);
  if (posts.count == 1) {
    MBTrayPlace cur_place = {0};
    if (tray_read_place(btn, &cur_place, YES)) {
      check_tray_hover_payload(posts[0], NO, cur_place);
    } else {
      CHECK([posts[0][@"tray_hover"][@"entered"] boolValue] == NO);
    }
  }

  // 4e. Anti-stick: button instance switch clears area and emits entered:false with last recorded place.
  CHECK(tray_read_place(btn, &enter_place, NO));
  [owner mouseEntered:fake_ev];
  CHECK(tray_hovered && drain_system_posts().count == 1);
  NSStatusBarButton *other_btn = [NSStatusBarButton new];
  tray_hover_switch_button(other_btn);
  CHECK(!tray_hovered && tray_hover_area == nil && tray_hover_button == nil);
  posts = drain_system_posts();
  CHECK(posts.count == 1);
  if (posts.count == 1) check_tray_hover_payload(posts[0], NO, enter_place);

  // 4f. Fallback zero place with scale: 1.0 when cleared with no recorded place.
  tray_hover_has_place = NO;
  tray_hover_last_place = (MBTrayPlace){0};
  tray_hovered = YES;
  tray_hover_clear();
  MBTrayPlace zero = {0};
  zero.scale = 1.0;
  posts = drain_system_posts();
  CHECK(posts.count == 1);
  if (posts.count == 1) check_tray_hover_payload(posts[0], NO, zero);

  // Clean up real status item before synthetic visibleRect boundary regression.
  test_use_fake_mouse = NO;
  test_fake_mouse = NSZeroPoint;
  mb_host_menu_setup(mb_string_from_ns(@"[]"));
  drain_system_posts();

  // 4f2. Overlay accessibilityDescription fallback: omitted tooltip + show_title:false falls back to title,
  //      stays in sync across tray_set_button updates while overlay is active, and restores base image cleanly.
  NSString *base_png = test_png_b64(36, 36);
  NSString *ov_png = test_png_b64(72, 36);
  test_tray_menu([NSString stringWithFormat:@"\"title\":\"StatusIcon\",\"hover\":\"event\",\"show_title\":false,\"icon_png\":\"%@\"",
                                            base_png]);
  btn = tray_item.button;
  CHECK(btn != nil && btn.toolTip == nil && tray_base_title.length == 0);
  CHECK([tray_base_a11y_desc isEqualToString:@"StatusIcon"]);
  CHECK([btn.image.accessibilityDescription isEqualToString:@"StatusIcon"]);

  CHECK(test_tray_update_ns([NSString stringWithFormat:@"{\"icon_png\":\"%@\"}", ov_png]) == 1);
  CHECK(tray_overlay_image != nil && btn.image == tray_overlay_image);
  CHECK([btn.image.accessibilityDescription isEqualToString:@"StatusIcon"]);

  // Updating menu_setup title while overlay is in place refreshes overlay accessibilityDescription.
  test_tray_menu([NSString stringWithFormat:@"\"title\":\"StatusRenamed\",\"hover\":\"event\",\"show_title\":false,\"icon_png\":\"%@\"",
                                            base_png]);
  CHECK(tray_overlay_image != nil && btn.image == tray_overlay_image);
  CHECK([tray_base_a11y_desc isEqualToString:@"StatusRenamed"]);
  CHECK([btn.image.accessibilityDescription isEqualToString:@"StatusRenamed"]);

  // Explicit tooltip takes precedence while overlay is active; empty tooltip falls back to title.
  test_tray_menu([NSString stringWithFormat:@"\"title\":\"StatusRenamed\",\"tooltip\":\"HoverTip\",\"hover\":\"event\",\"show_title\":false,\"icon_png\":\"%@\"",
                                            base_png]);
  CHECK(btn.image == tray_overlay_image && [btn.image.accessibilityDescription isEqualToString:@"HoverTip"]);
  test_tray_menu([NSString stringWithFormat:@"\"title\":\"AfterEmptyTip\",\"tooltip\":\"\",\"hover\":\"event\",\"show_title\":false,\"icon_png\":\"%@\"",
                                            base_png]);
  CHECK(btn.image == tray_overlay_image && [btn.image.accessibilityDescription isEqualToString:@"AfterEmptyTip"]);

  // Omitting both tooltip and title clears overlay accessibilityDescription.
  test_tray_menu([NSString stringWithFormat:@"\"hover\":\"event\",\"show_title\":false,\"icon_png\":\"%@\"", base_png]);
  CHECK(btn.image == tray_overlay_image && tray_base_a11y_desc == nil && btn.image.accessibilityDescription == nil);

  // Restore title and clear overlay -> base image still carries title as accessibilityDescription.
  test_tray_menu([NSString stringWithFormat:@"\"title\":\"Restored\",\"hover\":\"event\",\"show_title\":false,\"icon_png\":\"%@\"",
                                            base_png]);
  CHECK(btn.image == tray_overlay_image && [btn.image.accessibilityDescription isEqualToString:@"Restored"]);
  CHECK(test_tray_update_ns(@"{\"icon_png\":\"\"}") == 1);
  CHECK(tray_overlay_image == nil && btn.image == tray_base_image);
  CHECK([btn.image.accessibilityDescription isEqualToString:@"Restored"]);

  // An empty tooltip leaves the title as the name of the item's own picture and of its symbol too.
  test_tray_menu([NSString stringWithFormat:@"\"title\":\"OwnPicture\",\"tooltip\":\"\",\"show_title\":false,\"icon_png\":\"%@\"", base_png]);
  CHECK(tray_overlay_image == nil && [tray_item.button.image.accessibilityDescription isEqualToString:@"OwnPicture"]);
  test_tray_menu(@"\"title\":\"OwnSymbol\",\"tooltip\":\"\",\"show_title\":false,\"symbol\":\"star\"");
  CHECK(tray_overlay_image == nil && [tray_item.button.image.accessibilityDescription isEqualToString:@"OwnSymbol"]);

  // Removing tray clears tray_base_a11y_desc.
  mb_host_menu_setup(mb_string_from_ns(@"[]"));
  CHECK(tray_item == nil && tray_base_a11y_desc == nil);
  drain_system_posts();

  // 4g. Boundary & clipping parity with AppKit [btn mouse:local inRect:btn.visibleRect] (7/7 cases):
  //     top edge, bottom edge, top-0.5, bottom-0.5, left edge, right edge, and clipped superview.
  CGFloat screen_h = NSScreen.screens.firstObject ? NSScreen.screens.firstObject.frame.size.height : 1080.0;
  NSRect wr = NSMakeRect(30.0, screen_h - 24.0, 24.0, 24.0);
  MBFakeTrayHoverWindow *hw =
      [[MBFakeTrayHoverWindow alloc] initWithContentRect:wr
                                               styleMask:NSWindowStyleMaskBorderless
                                                 backing:NSBackingStoreBuffered
                                                   defer:NO];
  hw.releasedWhenClosed = NO;
  hw.mockVisible = YES;
  [hw setFrame:wr display:NO];
  NSStatusBarButton *hb = [[NSStatusBarButton alloc] initWithFrame:NSMakeRect(0.0, 0.0, 24.0, 24.0)];
  NSView *clip = [[NSView alloc] initWithFrame:NSMakeRect(0.0, 0.0, 24.0, 24.0)];
  hw.contentView = clip;
  [clip addSubview:hb];
  MBFakeTrayHoverItem *fake_item = [MBFakeTrayHoverItem new];
  fake_item.button = hb;
  tray_item = (NSStatusItem *)fake_item;
  NSRect hsr = [hw convertRectToScreen:[hb convertRect:hb.bounds toView:nil]];
  CHECK(hw.isVisible && !NSIsEmptyRect(hsr) && !NSIsEmptyRect(hb.visibleRect));

  tray_hover_install(hb);
  test_use_fake_mouse = YES;
  CHECK(tray_hover_button == hb && tray_hover_area != nil);
  NSTrackingArea *harea = hb.trackingAreas.firstObject;
  id howner = harea.owner;
  MBFakeTrackingEvent *hev = [MBFakeTrackingEvent new];
  hev.trackingArea = harea;

  NSPoint edge_cases[] = {
      {NSMidX(hsr), NSMaxY(hsr)},        // top edge: hit (unflipped AppKit includes maxY)
      {NSMidX(hsr), NSMinY(hsr)},        // bottom edge: miss (unflipped AppKit excludes minY)
      {NSMidX(hsr), NSMaxY(hsr) - 0.5},  // just inside top
      {NSMidX(hsr), NSMinY(hsr) - 0.5},  // just outside bottom
      {NSMinX(hsr), NSMidY(hsr)},        // left edge: hit
      {NSMaxX(hsr), NSMidY(hsr)},        // right edge: miss
  };
  for (int i = 0; i < 6; i++) {
    NSPoint mouse = edge_cases[i];
    hev.type = NSEventTypeMouseExited;
    [howner mouseExited:(NSEvent *)hev];
    drain_system_posts();
    hev.type = NSEventTypeMouseEntered;
    [howner mouseEntered:(NSEvent *)hev];
    CHECK(drain_system_posts().count == 1);
    NSPoint local = [hb convertPoint:[hw convertPointFromScreen:mouse] fromView:nil];
    BOOL hit = [hb mouse:local inRect:hb.visibleRect];
    CHECK(hit == NSMouseInRect(mouse, hsr, NO));
    test_fake_mouse = mouse;
    CHECK(test_tray_update_ns(@"{\"pressed\":false}") == 1);
    NSArray<NSDictionary *> *after = drain_system_posts();
    BOOL exited = after.count == 1 && [after[0][@"tray_hover"][@"entered"] isEqual:@NO];
    CHECK(exited == !hit);
    CHECK(tray_hovered == hit);
  }
  // Clipped visibleRect: button widened to 48 pt while superview shows only the first 24 pt.
  hev.type = NSEventTypeMouseExited;
  [howner mouseExited:(NSEvent *)hev];
  drain_system_posts();
  hev.type = NSEventTypeMouseEntered;
  [howner mouseEntered:(NSEvent *)hev];
  CHECK(drain_system_posts().count == 1);
  [hb setFrameSize:NSMakeSize(48.0, 24.0)];
  NSPoint clipped_pt = NSMakePoint(NSMaxX(hsr) + 12.0, NSMidY(hsr));
  NSPoint clipped_local = [hb convertPoint:[hw convertPointFromScreen:clipped_pt] fromView:nil];
  CHECK(![hb mouse:clipped_local inRect:hb.visibleRect] && [hb mouse:clipped_local inRect:hb.bounds]);
  test_fake_mouse = clipped_pt;
  CHECK(test_tray_update_ns(@"{\"pressed\":false}") == 1);
  posts = drain_system_posts();
  CHECK(posts.count == 1 && [posts[0][@"tray_hover"][@"entered"] isEqual:@NO]);
  CHECK(!tray_hovered);

  // 4h. Geometry change while mouse remains inside btn.visibleRect says "in" again with the new geometry, never "out", and hover goes on.
  Method vf_method = class_getInstanceMethod(NSScreen.class, @selector(visibleFrame));
  Method scale_method = class_getInstanceMethod(NSScreen.class, @selector(backingScaleFactor));
  CHECK(vf_method != NULL && scale_method != NULL);
  orig_screen_visible_frame = (NSRect (*)(id, SEL))method_setImplementation(vf_method, (IMP)swizzled_screen_visible_frame);
  orig_screen_backing_scale = (CGFloat (*)(id, SEL))method_setImplementation(scale_method, (IMP)swizzled_screen_backing_scale);
  test_fake_visible_frame = NSMakeRect(0.0, 0.0, 1440.0, 900.0);
  test_fake_scale = 2.0;
  test_fake_screen_active = YES;

  [clip setFrameSize:NSMakeSize(64.0, 24.0)];
  [hb setFrameSize:NSMakeSize(24.0, 24.0)];
  NSRect g_wr = NSMakeRect(30.0, screen_h - 24.0, 64.0, 24.0);
  [hw setFrame:g_wr display:NO];
  NSRect g_sr = [hw convertRectToScreen:[hb convertRect:hb.bounds toView:nil]];
  NSPoint inside_pt = NSMakePoint(NSMinX(g_sr) + 8.0, NSMidY(g_sr));
  test_fake_mouse = inside_pt;

  // Unchanged geometry: tray_hover_reconcile() and mb_host_tray_update do not emit.
  hev.type = NSEventTypeMouseExited;
  [howner mouseExited:(NSEvent *)hev];
  drain_system_posts();
  hev.type = NSEventTypeMouseEntered;
  [howner mouseEntered:(NSEvent *)hev];
  CHECK(tray_hovered && drain_system_posts().count == 1);
  tray_hover_reconcile();
  CHECK(tray_hovered && drain_system_posts().count == 0);
  CHECK(test_tray_update_ns(@"{\"pressed\":false}") == 1);
  CHECK(tray_hovered && drain_system_posts().count == 0);

  // Screen work area (visibleFrame) changes while pointer stays inside visibleRect.
  test_fake_visible_frame = NSMakeRect(0.0, 40.0, 1440.0, 860.0);
  [NSNotificationCenter.defaultCenter
      postNotificationName:NSApplicationDidChangeScreenParametersNotification
                    object:nil];
  CHECK(tray_hovered);
  posts = drain_system_posts();
  CHECK(posts.count == 1);
  if (posts.count == 1) {
    MBTrayPlace want = {0};
    CHECK(tray_read_place(hb, &want, YES));
    check_tray_hover_payload(posts[0], YES, want);
  }

  // Backing scale changes while pointer stays inside visibleRect.
  test_fake_scale = 1.0;
  tray_hover_reconcile();
  CHECK(tray_hovered);
  posts = drain_system_posts();
  CHECK(posts.count == 1);
  if (posts.count == 1) {
    MBTrayPlace want = {0};
    CHECK(tray_read_place(hb, &want, YES));
    check_tray_hover_payload(posts[0], YES, want);
  }

  // Button geometry (width) changes via tray_hover_reconcile() while pointer stays inside visibleRect.
  [hb setFrameSize:NSMakeSize(36.0, 24.0)];
  NSPoint inside_local = [hb convertPoint:[hw convertPointFromScreen:inside_pt] fromView:nil];
  CHECK([hb mouse:inside_local inRect:hb.visibleRect]);
  tray_hover_reconcile();
  CHECK(tray_hovered);
  posts = drain_system_posts();
  CHECK(posts.count == 1);
  if (posts.count == 1) {
    MBTrayPlace want = {0};
    CHECK(tray_read_place(hb, &want, YES));
    check_tray_hover_payload(posts[0], YES, want);
  }

  // Button width changes via mb_host_tray_update while pointer stays inside visibleRect.
  CHECK(test_tray_update_ns(@"{\"length\":48}") == 1);
  CHECK([hb mouse:[hb convertPoint:[hw convertPointFromScreen:inside_pt] fromView:nil] inRect:hb.visibleRect]);
  CHECK(tray_hovered);
  posts = drain_system_posts();
  CHECK(posts.count == 1);
  if (posts.count == 1) {
    MBTrayPlace want = {0};
    CHECK(tray_read_place(hb, &want, YES));
    check_tray_hover_payload(posts[0], YES, want);
  }

  // And when the pointer does leave, that is said, once.
  hev.type = NSEventTypeMouseExited;
  [howner mouseExited:(NSEvent *)hev];
  CHECK(!tray_hovered && drain_system_posts().count == 1);

  // 4i. Window move/resize notifications trigger tray_hover_reconcile() for the tray window only,
  //     and remain symmetrically registered across remove_observer + install and full clear + install cycles.
  CHECK(tray_hover_window_observed);
  NSWindow *other_win = [[NSWindow alloc] initWithContentRect:NSMakeRect(0.0, 0.0, 10.0, 10.0)
                                                    styleMask:NSWindowStyleMaskBorderless
                                                      backing:NSBackingStoreBuffered
                                                        defer:NO];
  other_win.releasedWhenClosed = NO;
  test_fake_mouse = inside_pt;
  hev.type = NSEventTypeMouseEntered;
  [howner mouseEntered:(NSEvent *)hev];
  CHECK(tray_hovered && drain_system_posts().count == 1);

  // Unrelated window move/resize is ignored even if tray button geometry changed.
  [hb setFrameSize:NSMakeSize(30.0, 24.0)];
  [NSNotificationCenter.defaultCenter postNotificationName:NSWindowDidMoveNotification object:other_win];
  [NSNotificationCenter.defaultCenter postNotificationName:NSWindowDidResizeNotification object:other_win];
  CHECK(tray_hovered && drain_system_posts().count == 0);

  // Resize notification on the tray window reconciles geometry and keeps hover alive.
  [NSNotificationCenter.defaultCenter postNotificationName:NSWindowDidResizeNotification object:hw];
  CHECK(tray_hovered);
  posts = drain_system_posts();
  CHECK(posts.count == 1);
  if (posts.count == 1) {
    MBTrayPlace want = {0};
    CHECK(tray_read_place(hb, &want, YES));
    check_tray_hover_payload(posts[0], YES, want);
  }

  // Standalone remove_observer + re-install (with tray_hover_owner still set) re-subscribes window notifications.
  tray_hover_remove_observer();
  CHECK(!tray_hover_window_observed && tray_hover_owner != nil);
  test_fake_mouse = NSMakePoint(34.0 + 8.0, NSMidY(g_sr));
  [hw setFrameOrigin:NSMakePoint(34.0, screen_h - 24.0)];
  CHECK(tray_hovered && drain_system_posts().count == 0);
  tray_hover_install(hb);
  CHECK(tray_hover_window_observed);
  test_fake_mouse = NSMakePoint(38.0 + 8.0, NSMidY(g_sr));
  [hw setFrameOrigin:NSMakePoint(38.0, screen_h - 24.0)];
  CHECK(tray_hovered);
  posts = drain_system_posts();
  CHECK(posts.count == 1);
  if (posts.count == 1) {
    MBTrayPlace want = {0};
    CHECK(tray_read_place(hb, &want, YES));
    check_tray_hover_payload(posts[0], YES, want);
  }

  // Full clear + re-install (disabling and re-enabling "hover":"event") re-subscribes window notifications.
  tray_hover_clear();
  CHECK(!tray_hovered && !tray_hover_event && !tray_hover_window_observed && tray_hover_owner == nil);
  CHECK(drain_system_posts().count == 1);
  tray_hover_install(hb);
  CHECK(tray_hover_event && tray_hover_window_observed && tray_hover_owner != nil);
  harea = hb.trackingAreas.firstObject;
  howner = harea.owner;
  hev.trackingArea = harea;
  hev.type = NSEventTypeMouseEntered;
  [howner mouseEntered:(NSEvent *)hev];
  CHECK(tray_hovered && drain_system_posts().count == 1);
  test_fake_mouse = NSMakePoint(42.0 + 8.0, NSMidY(g_sr));
  [hw setFrameOrigin:NSMakePoint(42.0, screen_h - 24.0)];
  CHECK(tray_hovered);
  posts = drain_system_posts();
  CHECK(posts.count == 1);
  if (posts.count == 1) {
    MBTrayPlace want = {0};
    CHECK(tray_read_place(hb, &want, YES));
    check_tray_hover_payload(posts[0], YES, want);
  }
  [other_win close];

  // 4j. An app that shows a wider icon while hovered. The pointer rests in it throughout, so the app hears once that it is
  //     in and widens the icon once; what the new width then says must not make it change the icon again. (Told that the
  //     pointer left, which it did not, the app narrows the icon, and is told again: two for each, twice as many each turn.)
  hev.type = NSEventTypeMouseExited;
  [howner mouseExited:(NSEvent *)hev];
  CHECK(test_tray_update_ns(@"{\"length\":24}") == 1);
  drain_system_posts();
  g_sr = [hw convertRectToScreen:[hb convertRect:hb.bounds toView:nil]];
  test_fake_mouse = NSMakePoint(NSMinX(g_sr) + 8.0, NSMidY(g_sr));
  hev.type = NSEventTypeMouseEntered;
  [howner mouseEntered:(NSEvent *)hev];
  BOOL app_in = NO;
  int app_changes = 0, app_turns = 0;
  for (; app_turns < 8 && (posts = drain_system_posts()).count > 0; app_turns++) {
    for (NSDictionary *p in posts) {
      BOOL in = [p[@"tray_hover"][@"entered"] boolValue];
      if (in == app_in) continue;
      app_in = in;
      app_changes++;
      CHECK(test_tray_update_ns(in ? @"{\"length\":48}" : @"{\"length\":24}") == 1);
    }
  }
  CHECK(app_in && app_changes == 1 && app_turns < 8);
  CHECK(tray_hovered && hb.frame.size.width == 48.0);

  // 4k. Right-edge anchored resize hover regressions (wide -> narrow before WindowServer moves bw):
  uint64_t (*saved_now)(void) = tray_place_now_ns_fn;
  tray_place_now_ns_fn = test_tray_place_now_ns;
  test_tray_place_clock_ns = 100ULL * NSEC_PER_SEC;
  tray_resize_clear();
  MockTrayPlaceScreen *anchor_sc = [MockTrayPlaceScreen new];
  anchor_sc.frame = NSMakeRect(0.0, 0.0, 1920.0, 1080.0);
  anchor_sc.visibleFrame = NSMakeRect(0.0, 0.0, 1920.0, 1056.0);
  anchor_sc.backingScaleFactor = 2.0;
  hw.mockScreen = anchor_sc;
  fake_item.resizeWindowFrame = YES;

  // 4k-1. Pointer stays inside right-edge anchored narrowed button (with synchronous NSWindowDidResizeNotification
  //       firing inside setLength:, plus a nested non-resizing update inside a resize observer):
  //       mb_host_tray_update does NOT emit entered:false, keeps tray_hovered=YES,
  //       ignores AppKit's spurious mouseExited:, and WindowServer move emits zero duplicate entered:true.
  fake_item.postResizeInSetLength = YES;
  hev.type = NSEventTypeMouseExited;
  [howner mouseExited:(NSEvent *)hev];
  tray_resize_clear();
  drain_system_posts();
  hw.mockFrame = NSMakeRect(1565.0, 1056.0, 98.0, 24.0);
  [clip setFrameSize:NSMakeSize(98.0, 24.0)];
  [hb setFrame:NSMakeRect(0.0, 0.0, 98.0, 24.0)];
  test_fake_mouse = NSMakePoint(1645.0, 1068.0);
  hev.type = NSEventTypeMouseEntered;
  [howner mouseEntered:(NSEvent *)hev];
  CHECK(tray_hovered && drain_system_posts().count == 1);

  __block BOOL nested_update_ran = NO;
  id nested_resize_obs = [NSNotificationCenter.defaultCenter
      addObserverForName:NSWindowDidResizeNotification
                  object:hw
                   queue:nil
              usingBlock:^(NSNotification *note) {
                (void)note;
                if (nested_update_ran) return;
                nested_update_ran = YES;
                CHECK(tray_resize_in_progress > 0);
                CHECK(test_tray_update_ns(@"{\"pressed\":false}") == 1);
                CHECK(tray_hover_reconcile_deferred && tray_hovered);
                CHECK(drain_system_posts().count == 0);
              }];
  CHECK(test_tray_update_ns(@"{\"length\":34}") == 1);
  [NSNotificationCenter.defaultCenter removeObserver:nested_resize_obs];
  CHECK(nested_update_ran);
  CHECK(tray_resize_in_progress == 0 && !tray_hover_reconcile_deferred);
  CHECK(tray_resize_pending && fabs(hw.mockFrame.origin.x - 1565.0) < 0.01 &&
        fabs(hw.mockFrame.size.width - 34.0) < 0.01);
  CHECK(tray_hovered);
  posts = drain_system_posts();
  CHECK(posts.count == 1);
  if (posts.count == 1) {
    MBTrayPlace want = {0};
    CHECK(tray_read_place(hb, &want, YES));
    CHECK(fabs(want.sr.origin.x - 1629.0) < 0.01 && fabs(want.sr.size.width - 34.0) < 0.01);
    check_tray_hover_payload(posts[0], YES, want);
  }
  fake_item.postResizeInSetLength = NO;

  // Spurious mouseExited: from AppKit's unshifted tracking area is ignored and arms the one-shot fallback.
  hev.type = NSEventTypeMouseExited;
  [howner mouseExited:(NSEvent *)hev];
  CHECK(tray_hovered && drain_system_posts().count == 0);
  dispatch_source_t armed_timer = tray_hover_exit_recheck_timer;
  CHECK(armed_timer != nil);

  // WindowServer shifts bw to the anchored position and notifies: pending clears, fallback cancels, zero duplicate entered:true.
  hw.mockFrame = NSMakeRect(1629.0, 1056.0, 34.0, 24.0);
  [NSNotificationCenter.defaultCenter postNotificationName:NSWindowDidMoveNotification object:hw];
  CHECK(!tray_resize_pending);
  CHECK(tray_hover_exit_recheck_timer == nil && dispatch_source_testcancel(armed_timer));
  CHECK(tray_hovered && drain_system_posts().count == 0);

  // 4k-2. Pointer on the left half (1580) stays inside the unshifted visual rect during the resize transition,
  //       then emits entered:false once WindowServer moves bw to [1629,1663); a pointer outside both rects exits immediately.
  hev.type = NSEventTypeMouseExited;
  [howner mouseExited:(NSEvent *)hev];
  drain_system_posts();
  hw.mockFrame = NSMakeRect(1565.0, 1056.0, 98.0, 24.0);
  [clip setFrameSize:NSMakeSize(98.0, 24.0)];
  [hb setFrame:NSMakeRect(0.0, 0.0, 98.0, 24.0)];
  test_fake_mouse = NSMakePoint(1580.0, 1068.0);
  hev.type = NSEventTypeMouseEntered;
  [howner mouseEntered:(NSEvent *)hev];
  CHECK(tray_hovered && drain_system_posts().count == 1);

  CHECK(test_tray_update_ns(@"{\"length\":34}") == 1);
  CHECK(tray_resize_pending && tray_hovered);
  drain_system_posts();
  hw.mockFrame = NSMakeRect(1629.0, 1056.0, 34.0, 24.0);
  [NSNotificationCenter.defaultCenter postNotificationName:NSWindowDidMoveNotification object:hw];
  CHECK(!tray_resize_pending && !tray_hovered);
  posts = drain_system_posts();
  CHECK(posts.count == 1);
  if (posts.count == 1) {
    MBTrayPlace want = {0};
    CHECK(tray_read_place(hb, &want, YES));
    CHECK(fabs(want.sr.origin.x - 1629.0) < 0.01 && fabs(want.sr.size.width - 34.0) < 0.01);
    check_tray_hover_payload(posts[0], NO, want);
  }

  // Pointer in the same-height gap (1610, 1068) between raw [1565,1599) and anchored [1629,1663) exits immediately.
  hw.mockFrame = NSMakeRect(1565.0, 1056.0, 98.0, 24.0);
  [clip setFrameSize:NSMakeSize(98.0, 24.0)];
  [hb setFrame:NSMakeRect(0.0, 0.0, 98.0, 24.0)];
  test_fake_mouse = NSMakePoint(1580.0, 1068.0);
  hev.type = NSEventTypeMouseEntered;
  [howner mouseEntered:(NSEvent *)hev];
  CHECK(tray_hovered && drain_system_posts().count == 1);
  test_fake_mouse = NSMakePoint(1610.0, 1068.0);
  CHECK(test_tray_update_ns(@"{\"length\":34}") == 1);
  CHECK(!tray_hovered && tray_hover_exit_recheck_timer == nil);
  posts = drain_system_posts();
  CHECK(posts.count == 1);
  if (posts.count == 1) {
    MBTrayPlace want = {0};
    CHECK(tray_read_place(hb, &want, YES));
    CHECK(fabs(want.sr.origin.x - 1629.0) < 0.01 && fabs(want.sr.size.width - 34.0) < 0.01);
    check_tray_hover_payload(posts[0], NO, want);
  }

  // Pointer outside both anchored and raw rects exits immediately on mb_host_tray_update.
  hw.mockFrame = NSMakeRect(1565.0, 1056.0, 98.0, 24.0);
  [clip setFrameSize:NSMakeSize(98.0, 24.0)];
  [hb setFrame:NSMakeRect(0.0, 0.0, 98.0, 24.0)];
  test_fake_mouse = NSMakePoint(1580.0, 1068.0);
  hev.type = NSEventTypeMouseEntered;
  [howner mouseEntered:(NSEvent *)hev];
  CHECK(tray_hovered && drain_system_posts().count == 1);
  test_fake_mouse = NSMakePoint(1580.0, 1000.0);
  CHECK(test_tray_update_ns(@"{\"length\":34}") == 1);
  CHECK(!tray_hovered && tray_hover_exit_recheck_timer == nil);
  posts = drain_system_posts();
  CHECK(posts.count == 1 && [posts[0][@"tray_hover"][@"entered"] isEqual:@NO]);

  // 4k-3. P1 regression: read-time TTL expiry (test_tray_place_dict()) clears geometry anchor
  //       WITHOUT canceling the armed exit-recheck timer; real timer firing emits entered:false.
  tray_resize_clear();
  test_tray_place_clock_ns = 110ULL * NSEC_PER_SEC;
  hw.mockFrame = NSMakeRect(1565.0, 1056.0, 98.0, 24.0);
  [clip setFrameSize:NSMakeSize(98.0, 24.0)];
  [hb setFrame:NSMakeRect(0.0, 0.0, 98.0, 24.0)];
  test_fake_mouse = NSMakePoint(1645.0, 1068.0);
  hev.type = NSEventTypeMouseEntered;
  [howner mouseEntered:(NSEvent *)hev];
  CHECK(tray_hovered && drain_system_posts().count == 1);
  CHECK(test_tray_update_ns(@"{\"length\":34}") == 1);
  drain_system_posts();
  hev.type = NSEventTypeMouseExited;
  [howner mouseExited:(NSEvent *)hev];
  CHECK(tray_hovered && tray_hover_exit_recheck_timer != nil);
  armed_timer = tray_hover_exit_recheck_timer;
  uint64_t armed_gen = tray_hover_exit_recheck_gen;
  test_fake_mouse = NSMakePoint(1645.0, 1000.0);
  test_tray_place_clock_ns += 1001ULL * NSEC_PER_MSEC;
  CHECK(test_tray_place_dict() != nil);
  CHECK(!tray_resize_pending);
  CHECK(tray_hover_exit_recheck_timer == armed_timer && !dispatch_source_testcancel(armed_timer));
  CHECK(wait_until(^BOOL { return !tray_hovered && tray_hover_exit_recheck_timer == nil; }, 2.0,
                   "tray_hover exit recheck fallback", nil));
  CHECK(dispatch_source_testcancel(armed_timer));
  posts = drain_system_posts();
  CHECK(posts.count == 1 && [posts[0][@"tray_hover"][@"entered"] isEqual:@NO]);

  // 4k-4. tray_hover_clear and tray_hover_teardown cancel armed fallback with no late callback.
  for (int use_teardown = 0; use_teardown <= 1; use_teardown++) {
    tray_hover_install(hb);
    harea = hb.trackingAreas.firstObject;
    howner = harea.owner;
    hev.trackingArea = harea;
    tray_resize_clear();
    test_tray_place_clock_ns = (120ULL + (uint64_t)use_teardown * 10ULL) * NSEC_PER_SEC;
    hw.mockFrame = NSMakeRect(1565.0, 1056.0, 98.0, 24.0);
    [clip setFrameSize:NSMakeSize(98.0, 24.0)];
    [hb setFrame:NSMakeRect(0.0, 0.0, 98.0, 24.0)];
    test_fake_mouse = NSMakePoint(1645.0, 1068.0);
    hev.type = NSEventTypeMouseEntered;
    [howner mouseEntered:(NSEvent *)hev];
    CHECK(test_tray_update_ns(@"{\"length\":34}") == 1);
    drain_system_posts();
    hev.type = NSEventTypeMouseExited;
    [howner mouseExited:(NSEvent *)hev];
    armed_timer = tray_hover_exit_recheck_timer;
    armed_gen = tray_hover_exit_recheck_gen;
    CHECK(armed_timer != nil);
    if (use_teardown) {
      tray_hover_teardown();
      CHECK(drain_system_posts().count == 0);
    } else {
      tray_hover_clear();
      posts = drain_system_posts();
      CHECK(posts.count == 1 && [posts[0][@"tray_hover"][@"entered"] isEqual:@NO]);
    }
    CHECK(tray_hover_exit_recheck_timer == nil && dispatch_source_testcancel(armed_timer));
    tray_hover_exit_recheck_fire(armed_gen);
    CHECK(!tray_hovered && drain_system_posts().count == 0);
  }

  // 4k-5. Generation guard: resizing to a new width (+600ms, 34 -> 46) re-arms a new timer;
  //       replaying the old generation does not cancel the new timer, and expiry emits entered:false once.
  tray_hover_install(hb);
  harea = hb.trackingAreas.firstObject;
  howner = harea.owner;
  hev.trackingArea = harea;
  tray_resize_clear();
  test_tray_place_clock_ns = 140ULL * NSEC_PER_SEC;
  hw.mockFrame = NSMakeRect(1565.0, 1056.0, 98.0, 24.0);
  [clip setFrameSize:NSMakeSize(98.0, 24.0)];
  [hb setFrame:NSMakeRect(0.0, 0.0, 98.0, 24.0)];
  test_fake_mouse = NSMakePoint(1645.0, 1068.0);
  hev.type = NSEventTypeMouseEntered;
  [howner mouseEntered:(NSEvent *)hev];
  CHECK(test_tray_update_ns(@"{\"length\":34}") == 1);
  drain_system_posts();
  hev.type = NSEventTypeMouseExited;
  [howner mouseExited:(NSEvent *)hev];
  dispatch_source_t old_recheck = tray_hover_exit_recheck_timer;
  uint64_t old_gen = tray_hover_exit_recheck_gen;
  CHECK(old_recheck != nil);
  test_tray_place_clock_ns += 600ULL * NSEC_PER_MSEC;
  CHECK(test_tray_update_ns(@"{\"length\":46}") == 1);
  dispatch_source_t new_recheck = tray_hover_exit_recheck_timer;
  uint64_t new_gen = tray_hover_exit_recheck_gen;
  CHECK(new_recheck != nil && new_recheck != old_recheck && new_gen != old_gen);
  CHECK(dispatch_source_testcancel(old_recheck) && !dispatch_source_testcancel(new_recheck));
  drain_system_posts();
  tray_hover_exit_recheck_fire(old_gen);
  CHECK(tray_hover_exit_recheck_timer == new_recheck && !dispatch_source_testcancel(new_recheck));
  CHECK(tray_hovered && drain_system_posts().count == 0);
  test_fake_mouse = NSMakePoint(1645.0, 1000.0);
  test_tray_place_clock_ns += 1001ULL * NSEC_PER_MSEC;
  tray_hover_exit_recheck_fire(new_gen);
  CHECK(!tray_hovered && !tray_resize_pending);
  CHECK(tray_hover_exit_recheck_timer == nil && dispatch_source_testcancel(new_recheck));
  posts = drain_system_posts();
  CHECK(posts.count == 1 && [posts[0][@"tray_hover"][@"entered"] isEqual:@NO]);
  tray_hover_exit_recheck_fire(new_gen);
  CHECK(drain_system_posts().count == 0);

  // 4k-6. Hidden tray window does not suppress mouseExited: even while anchored.
  tray_resize_clear();
  test_tray_place_clock_ns = 150ULL * NSEC_PER_SEC;
  hw.mockFrame = NSMakeRect(1565.0, 1056.0, 98.0, 24.0);
  [clip setFrameSize:NSMakeSize(98.0, 24.0)];
  [hb setFrame:NSMakeRect(0.0, 0.0, 98.0, 24.0)];
  test_fake_mouse = NSMakePoint(1645.0, 1068.0);
  hev.type = NSEventTypeMouseEntered;
  [howner mouseEntered:(NSEvent *)hev];
  CHECK(test_tray_update_ns(@"{\"length\":34}") == 1);
  drain_system_posts();
  hw.mockVisible = NO;
  hev.type = NSEventTypeMouseExited;
  [howner mouseExited:(NSEvent *)hev];
  CHECK(!tray_hovered && tray_hover_exit_recheck_timer == nil);
  posts = drain_system_posts();
  CHECK(posts.count == 1 && [posts[0][@"tray_hover"][@"entered"] isEqual:@NO]);
  hw.mockVisible = YES;

  // 4k-7. Narrowing 2pt slide does not drop hover: hovered wide [1617,1663) at 1628 -> shrink to 34
  //       (raw [1617,1651), anchored [1629,1663)) -> slide 2pt to 1630 -> settle to [1629,1663): stays hovered, zero false.
  tray_resize_clear();
  test_tray_place_clock_ns = 160ULL * NSEC_PER_SEC;
  hw.mockFrame = NSMakeRect(1617.0, 1056.0, 46.0, 24.0);
  [clip setFrameSize:NSMakeSize(46.0, 24.0)];
  [hb setFrame:NSMakeRect(0.0, 0.0, 46.0, 24.0)];
  test_fake_mouse = NSMakePoint(1628.0, 1068.0);
  hev.type = NSEventTypeMouseEntered;
  [howner mouseEntered:(NSEvent *)hev];
  CHECK(tray_hovered && drain_system_posts().count == 1);
  CHECK(test_tray_update_ns(@"{\"length\":34}") == 1);
  CHECK(tray_hovered && tray_resize_pending);
  posts = drain_system_posts();
  CHECK(posts.count == 1);
  if (posts.count == 1) {
    MBTrayPlace want = {0};
    CHECK(tray_read_place(hb, &want, YES));
    CHECK(fabs(want.sr.origin.x - 1629.0) < 0.01 && fabs(want.sr.size.width - 34.0) < 0.01);
    check_tray_hover_payload(posts[0], YES, want);
  }
  test_fake_mouse = NSMakePoint(1630.0, 1068.0);
  hw.mockFrame = NSMakeRect(1629.0, 1056.0, 34.0, 24.0);
  [NSNotificationCenter.defaultCenter postNotificationName:NSWindowDidMoveNotification object:hw];
  CHECK(!tray_resize_pending && tray_hovered);
  CHECK(drain_system_posts().count == 0);

  // 4k-8. Reverse-resize oscillation regression: fixed mouse (1628, 1068) while app toggles
  //       true -> length 34 / false -> length 46 converges with zero sustained oscillation.
  hev.type = NSEventTypeMouseExited;
  [howner mouseExited:(NSEvent *)hev];
  drain_system_posts();
  tray_resize_clear();
  test_tray_place_clock_ns = 170ULL * NSEC_PER_SEC;
  hw.mockFrame = NSMakeRect(1617.0, 1056.0, 46.0, 24.0);
  [clip setFrameSize:NSMakeSize(46.0, 24.0)];
  [hb setFrame:NSMakeRect(0.0, 0.0, 46.0, 24.0)];
  test_fake_mouse = NSMakePoint(1628.0, 1068.0);
  hev.type = NSEventTypeMouseEntered;
  [howner mouseEntered:(NSEvent *)hev];
  BOOL rev_in = NO;
  int rev_changes = 0, rev_turns = 0;
  for (; rev_turns < 8 && (posts = drain_system_posts()).count > 0; rev_turns++) {
    for (NSDictionary *p in posts) {
      BOOL in = [p[@"tray_hover"][@"entered"] boolValue];
      if (in == rev_in) continue;
      rev_in = in;
      rev_changes++;
      CHECK(test_tray_update_ns(in ? @"{\"length\":34}" : @"{\"length\":46}") == 1);
    }
  }
  CHECK(rev_in && rev_changes == 1 && rev_turns < 8);
  CHECK(tray_hovered && fabs(hw.mockFrame.size.width - 34.0) < 0.01);
  // After WindowServer moves bw to [1629,1663), pointer at 1628 exits once and widening never synthesizes true.
  hw.mockFrame = NSMakeRect(1629.0, 1056.0, 34.0, 24.0);
  [NSNotificationCenter.defaultCenter postNotificationName:NSWindowDidMoveNotification object:hw];
  for (int t = 0; t < 8 && (posts = drain_system_posts()).count > 0; t++) {
    for (NSDictionary *p in posts) {
      BOOL in = [p[@"tray_hover"][@"entered"] boolValue];
      if (in == rev_in) continue;
      rev_in = in;
      rev_changes++;
      CHECK(test_tray_update_ns(in ? @"{\"length\":34}" : @"{\"length\":46}") == 1);
    }
  }
  CHECK(!rev_in && rev_changes == 2 && !tray_hovered);

  // 4k-9. Widening 34 -> 46: first enter in raw-only zone [1663,1675) at (1668, 1068) stays hovered
  //       on a non-resizing update, then slides into anchored [1617,1663) at (1640, 1068) and settles cleanly.
  tray_resize_clear();
  test_tray_place_clock_ns = 180ULL * NSEC_PER_SEC;
  hw.mockFrame = NSMakeRect(1629.0, 1056.0, 34.0, 24.0);
  [clip setFrameSize:NSMakeSize(34.0, 24.0)];
  [hb setFrame:NSMakeRect(0.0, 0.0, 34.0, 24.0)];
  test_fake_mouse = NSMakePoint(1668.0, 1068.0);
  CHECK(test_tray_update_ns(@"{\"length\":46}") == 1);
  CHECK(tray_resize_pending && !tray_hovered);
  CHECK(fabs(hw.mockFrame.origin.x - 1629.0) < 0.01 && fabs(hw.mockFrame.size.width - 46.0) < 0.01);
  drain_system_posts();
  hev.type = NSEventTypeMouseEntered;
  [howner mouseEntered:(NSEvent *)hev];
  CHECK(tray_hovered);
  posts = drain_system_posts();
  CHECK(posts.count == 1);
  if (posts.count == 1) {
    MBTrayPlace want = {0};
    CHECK(tray_read_place(hb, &want, YES));
    CHECK(fabs(want.sr.origin.x - 1617.0) < 0.01 && fabs(want.sr.size.width - 46.0) < 0.01);
    check_tray_hover_payload(posts[0], YES, want);
  }
  CHECK(test_tray_update_ns(@"{\"pressed\":false}") == 1);
  CHECK(tray_hovered && tray_resize_pending && drain_system_posts().count == 0);
  test_fake_mouse = NSMakePoint(1640.0, 1068.0);
  hw.mockFrame = NSMakeRect(1617.0, 1056.0, 46.0, 24.0);
  [NSNotificationCenter.defaultCenter postNotificationName:NSWindowDidMoveNotification object:hw];
  CHECK(!tray_resize_pending && tray_hovered && drain_system_posts().count == 0);

  fake_item.postResizeInSetLength = NO;
  fake_item.resizeWindowFrame = NO;
  hw.mockScreen = nil;
  tray_resize_clear();
  tray_place_now_ns_fn = saved_now;

  // Clean up completely so subsequent tests see pristine state.
  test_fake_screen_active = NO;
  if (vf_method && orig_screen_visible_frame) method_setImplementation(vf_method, (IMP)orig_screen_visible_frame);
  if (scale_method && orig_screen_backing_scale) method_setImplementation(scale_method, (IMP)orig_screen_backing_scale);
  tray_hover_teardown();
  tray_item = nil;
  hw.mockVisible = NO;
  [hw close];
  test_use_fake_mouse = NO;
  test_fake_mouse = NSZeroPoint;
  mb_host_menu_setup(mb_string_from_ns(@"[]"));
  drain_system_posts();
  CHECK(tray_item == nil && !tray_hovered && !tray_hover_event);
  CHECK(tray_hover_area == nil && tray_hover_screen_observer == nil && tray_hover_owner == nil);
  CHECK(!tray_hover_window_observed);
}

static BOOL show_in_startup_frame, skip_startup_present;
static void startup_frame(int32_t wid, double w, double h, double scale, double t) {
  CHECK(((CAMetalLayer *)the_view.layer).presentsWithTransaction);
  CHECK(the_view.window.alphaValue == 0);
  if (show_in_startup_frame) mb_host_window_show();
  if (skip_startup_present) return;
  mb_host_present(NULL, 0, 0, 0, 0);
}

static void test_main_reveal(MBView *v) {
  mb_frame_fn saved = mb_cb.frame;
  mb_cb.frame = startup_frame;
  enum { hiddenShow, hiddenReopen, heldPresent, heldSkipPresent };
  for (int scenario = hiddenShow; scenario <= heldSkipPresent; scenario++) {
    BOOL held = scenario == heldPresent || scenario == heldSkipPresent;
    if (held) mb_host_window_hold();
    open_main_window(v.window, YES);
    CHECK(v.window.alphaValue == 0 && v.window.ignoresMouseEvents);
    if (held) {
      skip_startup_present = scenario == heldSkipPresent;
      [v drawFrame];
      CHECK(v.window.alphaValue == 0 && !v.wantFrame);
      show_in_startup_frame = YES;
      if (skip_startup_present) {
        [v drawFrame];
        CHECK(v.window.alphaValue == 0 && v.wantFrame);
        skip_startup_present = NO;
      }
    } else {
      mb_host_window_hide();
      [v drawFrame];
      CHECK(!v.window.visible && v.window.alphaValue == 0);
      if (scenario == hiddenReopen) {
        bring_back();
        CHECK(window_to_show && win_slot_of(0).activateOnReveal);
      } else {
        mb_host_window_show();
      }
      CHECK(v.window.visible && v.window.alphaValue == 0 && v.window.ignoresMouseEvents);
    }
    mb_host_window_set_ignores_mouse(0, held);
    render_present_fail = 1;
    [v drawFrame];
    CHECK(v.window.alphaValue == 0);
    CHECK(v.wantFrame);
    render_present_fail = 0;
    if (scenario == heldSkipPresent) {
      CHECK(v.link && !v.link.paused);
      [v tick:v.link];
    } else {
      [v drawFrame];
    }
    CHECK(v.window.alphaValue == 1 && v.window.firstResponder == v);
    CHECK(v.window.ignoresMouseEvents == held);
    [v.window orderOut:nil];
    show_in_startup_frame = NO;
    window_held = window_to_show = window_shown = NO;
  }
  mb_host_window_set_ignores_mouse(0, 0);
  mb_cb.frame = saved;
}

@interface MockOverlayScreen : NSScreen
@property(nonatomic) NSRect mockFrame;
@end
@implementation MockOverlayScreen
- (NSRect)frame { return self.mockFrame; }
- (NSRect)visibleFrame { return self.mockFrame; }
- (CGFloat)backingScaleFactor { return 1.0; }
- (NSColorSpace *)colorSpace { return [NSColorSpace sRGBColorSpace]; }
- (NSDictionary<NSDeviceDescriptionKey, id> *)deviceDescription { return @{}; }
@end

@interface MockOverlayCoverWindow : NSWindow
@property(nonatomic, strong) NSScreen *mockScreen;
@end
@implementation MockOverlayCoverWindow
- (NSScreen *)screen { return self.mockScreen; }
@end

static int overlay_drawn_frames = 0;
static void overlay_count_frame(int32_t kind, double w, double h, double s, double t) {
  (void)kind; (void)w; (void)h; (void)s; (void)t;
  overlay_drawn_frames++;
}
static void overlay_noop_state_cb(int32_t s) { (void)s; }

static void test_mac_framework_overlay_window(void) {
  MBWinSlot *s0 = win_slot_of(0);
  CHECK(s0 != nil && s0.win != nil);
  NSUInteger slots_before = win_slots.count;

  // 0. Capability query (op 19): true in standalone mode, false in embedded mode.
  CHECK(mb_host_windows(19, 0, NULL) == 1);
  {
    BOOL saved_embed = embed_mode;
    embed_mode = YES;
    CHECK(mb_host_windows(19, 0, NULL) == 0);
    CHECK(mb_host_windows(1, 0, mb_string_from_ns(@"{\"overlay\":true,\"coverOf\":0}")) == 0);
    embed_mode = saved_embed;
  }

  // 1. Open overlay without `below`: extra keys ignored, recipe matches `apple_overlay_panel.h`.
  NSRect expected_s0_frame = (s0.win.screen ?: [NSScreen mainScreen] ?: NSScreen.screens.firstObject).frame;
  int ov1 = mb_host_windows(
      1, 0,
      mb_string_from_ns(@"{\"overlay\":true,\"coverOf\":0,\"title\":\"ignored\",\"w\":10,\"h\":10,\"ignoresMouseEvents\":false,\"excludeFromCapture\":false}"));
  CHECK(ov1 > 0);
  MBWinSlot *ov1s = win_slot_of(ov1);
  CHECK(ov1s != nil && ov1s.overlay && ov1s.panel && ov1s.excludeFromCapture && ov1s.win != nil);
  CHECK([ov1s.win isKindOfClass:[MBOverlayPanel class]]);
  CHECK([ov1s.win isKindOfClass:[NSPanel class]]);
  CHECK(!ov1s.win.canBecomeKeyWindow);
  CHECK(!ov1s.win.canBecomeMainWindow);
  CHECK(ov1s.win.level == NSPopUpMenuWindowLevel);
  CHECK((ov1s.win.collectionBehavior & NSWindowCollectionBehaviorStationary) != 0);
  CHECK((ov1s.win.collectionBehavior & NSWindowCollectionBehaviorIgnoresCycle) != 0);
  CHECK((ov1s.win.collectionBehavior & NSWindowCollectionBehaviorFullScreenAuxiliary) != 0);
  CHECK((ov1s.win.collectionBehavior & NSWindowCollectionBehaviorCanJoinAllSpaces) != 0);
  CHECK(NSEqualRects(ov1s.win.frame, expected_s0_frame));
  CHECK(ov1s.win.ignoresMouseEvents == YES);
  CHECK(ov1s.win.sharingType == NSWindowSharingNone);
  CHECK(![mac_stream_kept_windows(0) containsObject:@(ov1s.win.windowNumber)]);
  CHECK(ov1s.view.registeredDraggedTypes.count == 0);
  CHECK(!ov1s.win.isAccessibilityElement);
  CHECK([ov1s.win accessibilityChildren].count == 0);
  CHECK(ov1s.win.alphaValue == 0.0);

  // Populate an AX tree on the overlay slot; MBView must still short-circuit accessibility queries (m08).
  {
    int saved_active = win_active;
    win_use(ov1);
    NSString *ovWire =
        @"T\x1f" "1\x1f" "0\n"
        @"N\x1f" "0\x1f" "Group\x1f" "\x1f" "0\x1f" "0\x1f" "400\x1f" "300\x1f" "\x1f" "\x1f" "\x1f" "\x1f" "\x1f" "\x1f" "\x1f" "0\x1f" "1\n"
        @"N\x1f" "1\x1f" "Button\x1f" "\x1f" "10\x1f" "10\x1f" "100\x1f" "32\x1f" "OverlayBtn\x1f" "\x1f" "\x1f" "\x1f" "\x1f" "\x1f" "a\x1f" "301\x1f" "";
    mb_host_a11y_tree(mb_string_from_ns(ovWire));
    win_use(saved_active);
    CHECK(ov1s.a11yNodes.count > 0);
    CHECK([ov1s.view accessibilityChildren].count == 0);
    CHECK([ov1s.view accessibilityHitTest:NSMakePoint(20, 20)] == nil);
    CHECK([ov1s.view accessibilityFocusedUIElement] == nil);
  }

  // First-frame reveal must set alphaValue = 1 (m01) and preserve click-through & level.
  held_shown(ov1s.view);
  CHECK(fabs(ov1s.win.alphaValue - 1.0) < 1e-6);
  CHECK(ov1s.win.ignoresMouseEvents == YES);
  CHECK(ov1s.win.level == NSPopUpMenuWindowLevel);

  // Level guard (m04) and click-through guard (m10) must hold against direct helpers and generic window APIs.
  mac_apply_slot_level(ov1s);
  CHECK(ov1s.win.level == NSPopUpMenuWindowLevel);
  ov1s.ignoresMouseEvents = NO;
  mac_apply_slot_mouse_passthrough(ov1s, NSZeroPoint);
  CHECK(ov1s.win.ignoresMouseEvents == YES);
  ov1s.ignoresMouseEvents = YES;

  // Generic window mutation APIs must be no-ops on overlay window IDs.
  CHECK(mb_host_window_set_exclude_from_capture(ov1, 0) == 0);
  CHECK(ov1s.excludeFromCapture == YES && ov1s.win.sharingType == NSWindowSharingNone);
  CHECK(mb_host_windows(2, ov1, NULL) == 0);
  CHECK(mb_host_windows(5, ov1, mb_string_from_ns(@"MutatedTitle")) == 0);
  CHECK(mb_host_windows(9, ov1, NULL) == 0);
  CHECK(mb_host_windows(10, ov1, NULL) == 0);
  mb_host_window_set_level(ov1, 0);
  CHECK(ov1s.win.level == NSPopUpMenuWindowLevel);
  mb_host_window_set_ignores_mouse(ov1, 0);
  CHECK(ov1s.ignoresMouseEvents == YES && ov1s.win.ignoresMouseEvents == YES);
  double hitRect[4] = {0, 0, 100, 100};
  mb_host_window_set_hit_rects(ov1, hitRect, 1);
  CHECK(ov1s->hitRects.active == 0);
  mb_host_window_set_frame(ov1, 10, 10, 100, 100);
  CHECK(NSEqualRects(ov1s.win.frame, expected_s0_frame));
  mb_host_window_set_visible(ov1, 0);
  CHECK(!ov1s.hiddenByApp && ov1s.win.isVisible);

  // Placement anchor & app-level visibility/each/trim state:
  // Substitute a visible, unoccluded MockStateWindow for `ov1s.win` so these checks distinguish pass/fail
  // even when the macOS screen is locked (kills m11, m12, and keepWarm trim mutant).
  CHECK(!mac_place_anchor_ok(ov1s));
  CHECK(mb_bw_host_window(ov1) == nil);
  CHECK(ov1s.keepWarm == YES);
  {
    void (*saved_state_cb)(int32_t) = state_cb;
    int saved_told_state = told_state;
    uint64_t saved_told_windows = told_windows;
    int saved_trimmed_level = hidden_trimmed_level;
    NSWindow *saved_w0 = s0.win;
    NSWindow *saved_ov1_win = ov1s.win;
    double saved_rev0 = s0.revealUntil, saved_rev1 = ov1s.revealUntil;
    BOOL saved_reving0 = s0.revealing, saved_reving1 = ov1s.revealing;
    MockStateWindow *hidden_w0 = [[MockStateWindow alloc] initWithContentRect:NSMakeRect(0, 0, 200, 200)
                                                                    styleMask:NSWindowStyleMaskTitled
                                                                      backing:NSBackingStoreBuffered
                                                                        defer:NO];
    hidden_w0.mockVisible = NO;
    MockStateWindow *vis_ov = [[MockStateWindow alloc] initWithContentRect:NSMakeRect(0, 0, 400, 300)
                                                                 styleMask:NSWindowStyleMaskBorderless
                                                                   backing:NSBackingStoreBuffered
                                                                     defer:NO];
    vis_ov.mockVisible = YES;
    vis_ov.mockCovered = NO;
    s0.win = hidden_w0;
    ov1s.win = vis_ov;
    s0.revealUntil = ov1s.revealUntil = 0;
    s0.revealing = ov1s.revealing = NO;
    state_cb = overlay_noop_state_cb;
    told_state = -1;
    told_windows = ~(uint64_t)0;
    hidden_trimmed_level = 0;
    unsigned trims0_before = trims_by_window[0];
    unsigned trims_ov_before = trims_by_window[ov1];
    tell_state();
    // App-level visibility & per-window bits must exclude the visible overlay (kills m11, m12).
    CHECK(window_seen == 0);
    CHECK((told_windows & (3ULL << (2 * ov1))) == 0);
    CHECK(trims_by_window[0] == trims0_before && trims_by_window[ov1] == trims_ov_before);
    expire_hidden_trim();
    // Global trim_hidden() trims window 0, but keeps the still-visible overlay warm (kills keepWarm mutant).
    CHECK(trims_by_window[0] > trims0_before && trims_by_window[ov1] == trims_ov_before);
    // The overlay must still be able to draw a frame after trim_hidden().
    mb_frame_fn saved_frame_cb = mb_cb.frame;
    overlay_drawn_frames = 0;
    mb_cb.frame = overlay_count_frame;
    [ov1s.view drawFrame];
    mb_cb.frame = saved_frame_cb;
    CHECK(overlay_drawn_frames > 0);
    s0.win = saved_w0;
    ov1s.win = saved_ov1_win;
    s0.revealUntil = saved_rev0;
    ov1s.revealUntil = saved_rev1;
    s0.revealing = saved_reving0;
    ov1s.revealing = saved_reving1;
    state_cb = saved_state_cb;
    told_state = saved_told_state;
    told_windows = saved_told_windows;
    hidden_trimmed_level = saved_trimmed_level;
    tell_state();
  }

  // Another overlay cannot be used as coverOf or below.
  CHECK(mb_host_windows(1, 0, mb_string_from_ns([NSString stringWithFormat:@"{\"overlay\":true,\"coverOf\":%d}", ov1])) == 0);
  CHECK(mb_host_windows(1, 0, mb_string_from_ns([NSString stringWithFormat:@"{\"overlay\":true,\"coverOf\":0,\"below\":%d}", ov1])) == 0);

  // Numeric `"overlay": 1` must NOT be treated as boolean `true` (must open a non-overlay window, never silently skip).
  {
    int num_ov = mb_host_windows(1, 0, mb_string_from_ns(@"{\"overlay\":1,\"coverOf\":0,\"visible\":false,\"w\":120,\"h\":80}"));
    CHECK(num_ov > 0);
    CHECK(win_slot_of(num_ov) != nil && !win_slot_of(num_ov).overlay);
    mb_host_windows(3, num_ov, NULL);
    CHECK(wait_until(^BOOL { return win_slot_of(num_ov) == nil; }, MB_TEST_WAIT_MOST,
                     "overlay test numeric non-overlay window close",
                     ^{ return slots_left(@[ @(num_ov) ]); }));
  }

  mb_host_windows(3, ov1, NULL);
  CHECK(wait_until(^BOOL { return win_slot_of(ov1) == nil; }, MB_TEST_WAIT_MOST,
                   "overlay test ov1 window close",
                   ^{ return slots_left(@[ @(ov1) ]); }));

  // 2. Open overlay WITH `below` on BOTH a normal-level window (m05) and a floating-level window.
  int norm_wid = mb_host_windows(
      1, 0,
      mb_string_from_ns(@"{\"title\":\"OverlayNormRef\",\"level\":\"normal\",\"visible\":true,\"w\":320,\"h\":240}"));
  CHECK(norm_wid > 0);
  MBWinSlot *norm_refs = win_slot_of(norm_wid);
  CHECK(norm_refs != nil && norm_refs.win != nil);
  // While `below` is still held (before first frame), opening overlay below it must return 0.
  NSString *spec_norm_below = [NSString stringWithFormat:@"{\"overlay\":true,\"coverOf\":0,\"below\":%d}", norm_wid];
  CHECK(mb_host_windows(1, 0, mb_string_from_ns(spec_norm_below)) == 0);
  held_shown(norm_refs.view);
  [norm_refs.win orderFrontRegardless];
  CHECK(norm_refs.win.level == NSNormalWindowLevel);

  int ov_norm = mb_host_windows(1, 0, mb_string_from_ns(spec_norm_below));
  CHECK(ov_norm > 0);
  MBWinSlot *ov_norm_s = win_slot_of(ov_norm);
  CHECK(ov_norm_s != nil && ov_norm_s.overlay && ov_norm_s.win.level == NSNormalWindowLevel);
  CHECK((ov_norm_s.win.collectionBehavior & NSWindowCollectionBehaviorCanJoinAllSpaces) == 0);
  mb_host_windows(3, ov_norm, NULL);
  CHECK(wait_until(^BOOL { return win_slot_of(ov_norm) == nil; }, MB_TEST_WAIT_MOST,
                   "overlay test ov_norm window close",
                   ^{ return slots_left(@[ @(ov_norm) ]); }));

  int ref_wid = mb_host_windows(
      1, 0,
      mb_string_from_ns(@"{\"title\":\"OverlayRef\",\"level\":\"floating\",\"visible\":true,\"w\":320,\"h\":240}"));
  CHECK(ref_wid > 0);
  MBWinSlot *refs = win_slot_of(ref_wid);
  CHECK(refs != nil && refs.win != nil);
  held_shown(refs.view);
  [refs.win orderFrontRegardless];
  CHECK(refs.win.isVisible && !refs.win.isMiniaturized);

  NSString *spec_below = [NSString stringWithFormat:@"{\"overlay\":true,\"coverOf\":0,\"below\":%d}", ref_wid];
  int ov2 = mb_host_windows(1, 0, mb_string_from_ns(spec_below));
  CHECK(ov2 > 0);
  MBWinSlot *ov2s = win_slot_of(ov2);
  CHECK(ov2s != nil && ov2s.overlay && ov2s.win != nil);
  CHECK(ov2s.win.level == refs.win.level);
  CHECK((ov2s.win.collectionBehavior & NSWindowCollectionBehaviorStationary) != 0);
  CHECK((ov2s.win.collectionBehavior & NSWindowCollectionBehaviorIgnoresCycle) != 0);
  CHECK((ov2s.win.collectionBehavior & NSWindowCollectionBehaviorFullScreenAuxiliary) != 0);
  CHECK((ov2s.win.collectionBehavior & NSWindowCollectionBehaviorCanJoinAllSpaces) == 0);
  NSMutableArray<NSWindow *> *ordered = [NSMutableArray new];
  [NSApp enumerateWindowsWithOptions:NSWindowListOrderedFrontToBack
                          usingBlock:^(NSWindow *w, BOOL *stop) {
                            (void)stop;
                            [ordered addObject:w];
                          }];
  NSUInteger ref_idx = [ordered indexOfObjectIdenticalTo:refs.win];
  NSUInteger ov2_idx = [ordered indexOfObjectIdenticalTo:ov2s.win];
  if (ref_idx == NSNotFound || ov2_idx == NSNotFound || ov2_idx != ref_idx + 1) {
    fprintf(stderr, "overlay order diag1: ref_idx=%lu ov2_idx=%lu count=%lu\n",
            (unsigned long)ref_idx, (unsigned long)ov2_idx, (unsigned long)ordered.count);
  }
  CHECK(ref_idx != NSNotFound && ov2_idx != NSNotFound && ov2_idx == ref_idx + 1);
  // First-frame reveal must preserve alphaValue == 1, level, and Z-order directly behind `below`.
  held_shown(ov2s.view);
  CHECK(fabs(ov2s.win.alphaValue - 1.0) < 1e-6);
  CHECK(ov2s.win.level == refs.win.level);
  NSMutableArray<NSWindow *> *ordered2 = [NSMutableArray new];
  [NSApp enumerateWindowsWithOptions:NSWindowListOrderedFrontToBack
                          usingBlock:^(NSWindow *w, BOOL *stop) {
                            (void)stop;
                            [ordered2 addObject:w];
                          }];
  NSUInteger ref_idx2 = [ordered2 indexOfObjectIdenticalTo:refs.win];
  NSUInteger ov2_idx2 = [ordered2 indexOfObjectIdenticalTo:ov2s.win];
  if (ref_idx2 == NSNotFound || ov2_idx2 == NSNotFound || ov2_idx2 != ref_idx2 + 1) {
    fprintf(stderr, "overlay order diag2: ref_idx2=%lu ov2_idx2=%lu count=%lu\n",
            (unsigned long)ref_idx2, (unsigned long)ov2_idx2, (unsigned long)ordered2.count);
  }
  CHECK(ref_idx2 != NSNotFound && ov2_idx2 != NSNotFound && ov2_idx2 == ref_idx2 + 1);
  mb_host_windows(3, ov2, NULL);
  CHECK(wait_until(^BOOL { return win_slot_of(ov2) == nil; }, MB_TEST_WAIT_MOST,
                   "overlay test ov2 window close",
                   ^{ return slots_left(@[ @(ov2) ]); }));

  // 3. Frame must use `coverOf`'s screen independently of `[NSScreen mainScreen]` (m09).
  {
    NSWindow *saved_norm_win = norm_refs.win;
    MockOverlayScreen *alt_scr = [MockOverlayScreen new];
    NSRect alt_frame = NSMakeRect(2400, 100, 1440, 900);
    alt_scr.mockFrame = alt_frame;
    // (borderless, its mock screen given back after: a titled window's title bar effect view asks AppKit 27.3 for
    // more of its screen than a mock screen has)
    MockOverlayCoverWindow *alt_cover = [[MockOverlayCoverWindow alloc] initWithContentRect:NSMakeRect(2450, 150, 300, 200)
                                                                                  styleMask:NSWindowStyleMaskBorderless
                                                                                    backing:NSBackingStoreBuffered
                                                                                      defer:NO];
    alt_cover.mockScreen = alt_scr;
    norm_refs.win = alt_cover;
    NSString *spec_alt = [NSString stringWithFormat:@"{\"overlay\":true,\"coverOf\":%d}", norm_wid];
    int ov_alt = mb_host_windows(1, 0, mb_string_from_ns(spec_alt));
    CHECK(ov_alt > 0);
    MBWinSlot *ov_alt_s = win_slot_of(ov_alt);
    CHECK(ov_alt_s != nil && NSEqualRects(ov_alt_s.win.frame, alt_frame));
    mb_host_windows(3, ov_alt, NULL);
    CHECK(wait_until(^BOOL { return win_slot_of(ov_alt) == nil; }, MB_TEST_WAIT_MOST,
                     "overlay test ov_alt window close",
                     ^{ return slots_left(@[ @(ov_alt) ]); }));
    norm_refs.win = saved_norm_win;
    alt_cover.mockScreen = nil;
  }

  // 4. Invalid `coverOf` / `below`, hidden `below`, `hiddenByApp`, miniaturized `below` (m06), and `closing` (m07) return 0 without leaking slots.
  NSUInteger slots_before_rejects = win_slots.count;
  CHECK(mb_host_windows(1, 0, mb_string_from_ns(@"{\"overlay\":true}")) == 0);
  CHECK(mb_host_windows(1, 0, mb_string_from_ns(@"{\"overlay\":true,\"coverOf\":99}")) == 0);
  CHECK(mb_host_windows(1, 0, mb_string_from_ns(@"{\"overlay\":true,\"coverOf\":true}")) == 0);
  CHECK(mb_host_windows(1, 0, mb_string_from_ns(@"{\"overlay\":true,\"coverOf\":0,\"below\":99}")) == 0);
  [refs.win orderOut:nil];
  CHECK(!refs.win.isVisible);
  CHECK(mb_host_windows(1, 0, mb_string_from_ns(spec_below)) == 0);
  [refs.win orderFrontRegardless];
  refs.hiddenByApp = YES;
  CHECK(mb_host_windows(1, 0, mb_string_from_ns(spec_below)) == 0);
  refs.hiddenByApp = NO;
  // Deterministic miniaturized `below` check (works even when the macOS screen is locked; kills m06).
  {
    NSWindow *saved_ref_win = refs.win;
    MockStateWindow *mini_win = [[MockStateWindow alloc] initWithContentRect:NSMakeRect(0, 0, 200, 200)
                                                                   styleMask:NSWindowStyleMaskTitled
                                                                     backing:NSBackingStoreBuffered
                                                                       defer:NO];
    mini_win.mockVisible = YES;
    mini_win.mockMini = YES;
    refs.win = mini_win;
    CHECK(mb_host_windows(1, 0, mb_string_from_ns(spec_below)) == 0);
    refs.win = saved_ref_win;
  }
  // Closing `coverOf` and `below` must return 0 (kills m07).
  refs.closing = YES;
  CHECK(mb_host_windows(1, 0, mb_string_from_ns([NSString stringWithFormat:@"{\"overlay\":true,\"coverOf\":%d}", ref_wid])) == 0);
  CHECK(mb_host_windows(1, 0, mb_string_from_ns(spec_below)) == 0);
  refs.closing = NO;
  CHECK(win_slots.count == slots_before_rejects);

  mb_host_windows(3, ref_wid, NULL);
  mb_host_windows(3, norm_wid, NULL);
  CHECK(wait_until(^BOOL {
          return win_slot_of(ref_wid) == nil && win_slot_of(norm_wid) == nil && win_slots.count == slots_before;
        }, MB_TEST_WAIT_MOST, "overlay test ref/norm windows close",
        ^{ return slots_left(@[ @(ref_wid), @(norm_wid) ]); }));
  printf("mac_tray_panel: framework overlay window checks ok\n");
}

static void check_hide_ms(double hide_ms, BOOL is_visible, int blocker_done, const char *label, int line) {
  if (!(hide_ms < 50.0)) {
    fprintf(stderr, "%s:%d: failed: hide_ms < 50.0 (%s: hide_ms=%.2f ms, isVisible=%d, blocker_done=%d)\n",
            __FILE__, line, label, hide_ms, is_visible ? 1 : 0, blocker_done);
    failed = 1;
  }
}

static void test_async_hide_trim(void) {
  test_ensure_present_q();
  drain_present_and_main();
  NSString *spec = @"{\"panel\":true,\"visible\":true,\"x\":80,\"y\":80,\"w\":220,\"h\":140}";
  int pw = mb_host_windows(1, 0, mb_string_from_ns(spec));
  CHECK(pw > 0);
  MBWinSlot *ps = win_slots[@(pw)];
  CHECK(ps != nil && !ps.keepWarm && ps.win.isVisible);
  if (!ps) return;

  // 1. A panel hidden while present_q is blocked returns immediately without stalling the main thread,
  //    hides the NSWindow right away, and trims only after present_q drains back onto the main queue.
  {
    int trims0 = render_trim_window_calls;
    dispatch_semaphore_t entered = dispatch_semaphore_create(0);
    dispatch_semaphore_t release = dispatch_semaphore_create(0);
    __block atomic_int blocker_done = 0;
    dispatch_async(test_present_q, ^{
      dispatch_semaphore_signal(entered);
      (void)dispatch_semaphore_wait(release, dispatch_time(DISPATCH_TIME_NOW, 2000 * NSEC_PER_MSEC));
      atomic_store_explicit(&blocker_done, 1, memory_order_release);
    });
    CHECK(dispatch_semaphore_wait(entered, dispatch_time(DISPATCH_TIME_NOW, 5000 * NSEC_PER_MSEC)) == 0);
    double t0 = CACurrentMediaTime();
    mb_host_window_set_visible(pw, 0);
    double hide_ms = (CACurrentMediaTime() - t0) * 1000.0;
    check_hide_ms(hide_ms, ps.win.isVisible,
                  atomic_load_explicit(&blocker_done, memory_order_acquire),
                  "test_async_hide_trim case 1", __LINE__);
    CHECK(!ps.win.isVisible && ps.hiddenByApp == YES);
    CHECK(atomic_load_explicit(&blocker_done, memory_order_acquire) == 0);
    CHECK(render_trim_window_calls == trims0);
    CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.01, true);
    CHECK(atomic_load_explicit(&blocker_done, memory_order_acquire) == 0);
    CHECK(render_trim_window_calls == trims0);
    dispatch_semaphore_signal(release);
    drain_present_and_main();
    CHECK(atomic_load_explicit(&blocker_done, memory_order_acquire) == 1);
    CHECK(render_trim_window_calls == trims0 + 1 && render_trim_window_last_wid == pw);
  }

  // 2. Race: hide while present_q is blocked, then immediately re-show before the queue drains.
  //    The stale hideGen must be invalidated so the re-shown window is never trimmed.
  {
    mb_host_window_set_visible(pw, 1);
    drain_present_and_main();
    CHECK(ps.win.isVisible && !ps.hiddenByApp);
    int trims0 = render_trim_window_calls;
    dispatch_semaphore_t entered = dispatch_semaphore_create(0);
    dispatch_semaphore_t release = dispatch_semaphore_create(0);
    __block atomic_int blocker_done = 0;
    dispatch_async(test_present_q, ^{
      dispatch_semaphore_signal(entered);
      (void)dispatch_semaphore_wait(release, dispatch_time(DISPATCH_TIME_NOW, 2000 * NSEC_PER_MSEC));
      atomic_store_explicit(&blocker_done, 1, memory_order_release);
    });
    CHECK(dispatch_semaphore_wait(entered, dispatch_time(DISPATCH_TIME_NOW, 5000 * NSEC_PER_MSEC)) == 0);
    double t0 = CACurrentMediaTime();
    mb_host_window_set_visible(pw, 0);
    double hide_ms = (CACurrentMediaTime() - t0) * 1000.0;
    uint64_t hide_gen = ps.hideGen;
    check_hide_ms(hide_ms, ps.win.isVisible,
                  atomic_load_explicit(&blocker_done, memory_order_acquire),
                  "test_async_hide_trim case 2", __LINE__);
    CHECK(!ps.win.isVisible);
    mb_host_window_set_visible(pw, 1);
    CHECK(ps.hideGen > hide_gen && !ps.hiddenByApp && ps.win.isVisible);
    CHECK(atomic_load_explicit(&blocker_done, memory_order_acquire) == 0);
    dispatch_semaphore_signal(release);
    drain_present_and_main();
    CHECK(atomic_load_explicit(&blocker_done, memory_order_acquire) == 1);
    CHECK(render_trim_window_calls == trims0);
  }

  // 3. Double-hide while present_q is blocked coalesces to a single trim (older generation dropped).
  {
    int trims0 = render_trim_window_calls;
    dispatch_semaphore_t entered = dispatch_semaphore_create(0);
    dispatch_semaphore_t release = dispatch_semaphore_create(0);
    dispatch_async(test_present_q, ^{
      dispatch_semaphore_signal(entered);
      (void)dispatch_semaphore_wait(release, dispatch_time(DISPATCH_TIME_NOW, 2000 * NSEC_PER_MSEC));
    });
    CHECK(dispatch_semaphore_wait(entered, dispatch_time(DISPATCH_TIME_NOW, 5000 * NSEC_PER_MSEC)) == 0);
    mb_host_window_set_visible(pw, 0);
    uint64_t gen1 = ps.hideGen;
    mb_host_window_set_visible(pw, 0);
    CHECK(ps.hideGen > gen1);
    dispatch_semaphore_signal(release);
    drain_present_and_main();
    CHECK(render_trim_window_calls == trims0 + 1 && render_trim_window_last_wid == pw);
  }

  // 4. Hide while present_q is blocked, then close before the queue drains: deferred trim is dropped safely.
  {
    mb_host_window_set_visible(pw, 1);
    drain_present_and_main();
    int trims0 = render_trim_window_calls;
    dispatch_semaphore_t entered = dispatch_semaphore_create(0);
    dispatch_semaphore_t release = dispatch_semaphore_create(0);
    dispatch_async(test_present_q, ^{
      dispatch_semaphore_signal(entered);
      (void)dispatch_semaphore_wait(release, dispatch_time(DISPATCH_TIME_NOW, 2000 * NSEC_PER_MSEC));
    });
    CHECK(dispatch_semaphore_wait(entered, dispatch_time(DISPATCH_TIME_NOW, 5000 * NSEC_PER_MSEC)) == 0);
    mb_host_window_set_visible(pw, 0);
    uint64_t gen_before_close = ps.hideGen;
    setenv("INVAR_WINDOW", "1", 1);
    mb_host_windows(3, pw, mb_string_from_ns(@""));
    CHECK(wait_until(^BOOL{ return win_slot_of(pw) == nil; }, MB_TEST_WAIT_MOST, "async hide close", nil));
    unsetenv("INVAR_WINDOW");
    CHECK(ps.hideGen > gen_before_close);
    dispatch_semaphore_signal(release);
    drain_present_and_main();
    CHECK(render_trim_window_calls == trims0);
  }

  // 5. Busy retry: when mb_render_try_trim_window returns 0, apply_deferred_hide_trim re-queues under the same
  //    hideGen. (a) It trims once a retry returns 1. (b) A reveal while the retry is pending invalidates that
  //    hideGen so the re-shown window is never trimmed.
  {
    NSString *spec2 = @"{\"panel\":true,\"visible\":true,\"x\":100,\"y\":100,\"w\":220,\"h\":140}";
    int rw = mb_host_windows(1, 0, mb_string_from_ns(spec2));
    CHECK(rw > 0);
    MBWinSlot *rs = win_slots[@(rw)];
    CHECK(rs != nil && !rs.keepWarm && rs.win.isVisible);
    if (rs) {
      // (a) Busy once, then idle -> trims on the second attempt under the same hideGen.
      //     Hold test_present_q inside on_render_try_trim_busy (ahead of the re-queued retry) so the first
      //     attempt is deterministically observed before the second runs.
      int trims0 = render_trim_window_calls;
      int tries0 = render_try_trim_window_calls;
      dispatch_semaphore_t entered_a = dispatch_semaphore_create(0);
      dispatch_semaphore_t release_a = dispatch_semaphore_create(0);
      __block atomic_int busy_entered_a = 0;
      __block atomic_int *busy_entered_ap = &busy_entered_a;
      on_render_try_trim_busy = ^{
        atomic_store_explicit(busy_entered_ap, 1, memory_order_release);
        dispatch_async(test_present_q, ^{
          dispatch_semaphore_signal(entered_a);
          (void)dispatch_semaphore_wait(release_a, dispatch_time(DISPATCH_TIME_NOW, 2000 * NSEC_PER_MSEC));
        });
      };
      render_try_trim_busy_left = 1;
      mb_host_window_set_visible(rw, 0);
      uint64_t gen_a = rs.hideGen;
      CHECK(wait_until(^BOOL { return atomic_load_explicit(busy_entered_ap, memory_order_acquire) == 1; },
                       5.0, "try_trim busy hook 5a", nil));
      CHECK(dispatch_semaphore_wait(entered_a, dispatch_time(DISPATCH_TIME_NOW, 5000 * NSEC_PER_MSEC)) == 0);
      CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.01, true);
      CHECK(render_try_trim_window_calls == tries0 + 1);
      CHECK(render_trim_window_calls == trims0);
      CHECK(rs.hideGen == gen_a);
      dispatch_semaphore_signal(release_a);
      drain_present_and_main();
      CHECK(render_try_trim_window_calls == tries0 + 2);
      CHECK(render_trim_window_calls == trims0 + 1 && render_trim_window_last_wid == rw);
      CHECK(rs.hideGen == gen_a);

      // (b) Busy once, then re-shown before the retry runs -> stale hideGen rejected without trimming.
      mb_host_window_set_visible(rw, 1);
      drain_present_and_main();
      CHECK(rs.win.isVisible && !rs.hiddenByApp);
      trims0 = render_trim_window_calls;
      tries0 = render_try_trim_window_calls;
      dispatch_semaphore_t entered = dispatch_semaphore_create(0);
      dispatch_semaphore_t release = dispatch_semaphore_create(0);
      __block atomic_int busy_entered = 0;
      __block atomic_int *busy_entered_p = &busy_entered;
      on_render_try_trim_busy = ^{
        atomic_store_explicit(busy_entered_p, 1, memory_order_release);
        dispatch_async(test_present_q, ^{
          dispatch_semaphore_signal(entered);
          (void)dispatch_semaphore_wait(release, dispatch_time(DISPATCH_TIME_NOW, 2000 * NSEC_PER_MSEC));
        });
      };
      render_try_trim_busy_left = 1;
      mb_host_window_set_visible(rw, 0);
      uint64_t gen_b = rs.hideGen;
      // Pump the main runloop so apply_deferred_hide_trim runs on main and invokes on_render_try_trim_busy.
      CHECK(wait_until(^BOOL { return atomic_load_explicit(busy_entered_p, memory_order_acquire) == 1; },
                       5.0, "try_trim busy hook", nil));
      CHECK(dispatch_semaphore_wait(entered, dispatch_time(DISPATCH_TIME_NOW, 5000 * NSEC_PER_MSEC)) == 0);
      CHECK(render_try_trim_window_calls == tries0 + 1);
      CHECK(render_trim_window_calls == trims0);
      CHECK(rs.hideGen == gen_b);
      mb_host_window_set_visible(rw, 1);
      CHECK(rs.hideGen > gen_b && rs.win.isVisible && !rs.hiddenByApp);
      dispatch_semaphore_signal(release);
      drain_present_and_main();
      CHECK(render_try_trim_window_calls == tries0 + 1);
      CHECK(render_trim_window_calls == trims0);

      setenv("INVAR_WINDOW", "1", 1);
      mb_host_windows(3, rw, mb_string_from_ns(@""));
      CHECK(wait_until(^BOOL{ return win_slot_of(rw) == nil; }, MB_TEST_WAIT_MOST, "busy retry close", nil));
      unsetenv("INVAR_WINDOW");
    }
  }
  printf("mac_tray_panel: async hide trim ok\n");
}

int main(int argc, char **argv) {
  setvbuf(stdout, NULL, _IONBF, 0);
  g_self_exe_path = (argc > 0 && argv && argv[0]) ? argv[0] : NULL;
  if (argc == 3 && strncmp(argv[1], "--child-exit-", 13) == 0) {
    return run_exit_child_mode(argv[1], argv[2]);
  }
  BOOL is_role_child = (argc == 3 && !strncmp(argv[1], "--role-", 7));
  BOOL is_primary_child = (argc == 3 && !strncmp(argv[1], "--primary-", 10));
  BOOL is_child = is_role_child || is_primary_child;
  int part = (argc == 3 && !strcmp(argv[1], "--part")) ? atoi(argv[2]) : 0;
  if (argc == 3 && !strcmp(argv[1], "--part") && part != 1 && part != 2) {
    fprintf(stderr, "usage: mac_tray_panel_test [--part 1|2]\n");
    return 2;
  }
  install_crash_handlers();
  @autoreleasepool {
    if (argc == 2 && !strcmp(argv[1], "--checked-menu-only")) {
      [NSApplication sharedApplication];
      test_checked_menu();
      return failed;
    }
    if (argc == 2 && !strcmp(argv[1], "--hidden-trim-only")) {
      [NSApplication sharedApplication];
      test_hidden_trim();
      return failed;
    }
    if (!is_child && part != 2) {
      test_clip_files();
      test_clip_folders();
      test_clip_html();
    }
    if (argc == 2 && !strcmp(argv[1], "--clipboard-files-only")) return failed;
    crash_stage = 1;
    [NSApplication sharedApplication];
    // Isolate primary-window NSUserDefaults keys for the entire test process so earlier Cmd+W / hide tests never
    // flush into the real "NSWindow Frame MainWindow" / "MBWindowPlacement_MainWindow" defaults keys.
    NSString *procPrimaryTag = NSUUID.UUID.UUIDString;
    NSString *procPrimaryNormalKey = [@"NSWindow Frame TestPrimaryProc_" stringByAppendingString:procPrimaryTag];
    NSString *procPrimaryStateKey = [@"MBWindowPlacement_TestPrimaryProc_" stringByAppendingString:procPrimaryTag];
    mac_primary_reset_state(procPrimaryNormalKey, procPrimaryStateKey);
    // The first window's exclusion from capture said before mb_host_run makes it: kept, put as it is made; another
    // window's before it is there refused.
    CHECK(win_slots == nil);
    if (argc == 1 || part == 1) test_hidden_trim();
    CHECK(mb_host_window_set_exclude_from_capture(0, 1) == 1 && first_exclude_capture_said == 1);
    CHECK(mb_host_window_set_exclude_from_capture(0, 0) == 1 && first_exclude_capture_said == 0);
    CHECK(mb_host_window_set_exclude_from_capture(1, 1) == 0);
    first_exclude_capture_said = -1;
    // (a run begun whose first window is gone, closed: none to keep it for, nothing kept)
    host_run_started = YES;
    CHECK(mb_host_window_set_exclude_from_capture(0, 1) == 0 && first_exclude_capture_said == -1);
    host_run_started = NO;
    // Wire both mb_cb.frame and app_cb.key: when >0.25s elapses between requestFrame calls on a
    // visible secondary window (mac_app.m:562 wedged-display-link recovery) or on drawWithWindow,
    // mac_app.m invokes mb_cb.frame synchronously. Leaving mb_cb.frame NULL caused intermittent
    // SIGSEGV under headless CI load.
    mb_cb.frame = dummy_frame;
    mb_cb.key = dummy_key;
    app_cb.key = dummy_key;
    // Set up primary slot 0 so win_open / win_use / win_slots operate identically to a live run.
    win_slots = [NSMutableDictionary new];
    win_slots_reset_mirror();
    NSRect r0 = NSMakeRect(0, 0, 800, 600);
    NSWindow *w0 = [[MBWindow alloc] initWithContentRect:r0
                                               styleMask:NSWindowStyleMaskTitled | NSWindowStyleMaskClosable
                                                 backing:NSBackingStoreBuffered
                                                   defer:NO];
    NSView *box0 = [[NSView alloc] initWithFrame:r0];
    box0.wantsLayer = YES;
    MBView *v0 = [[MBView alloc] initWithFrame:r0];
    [box0 addSubview:v0];
    w0.contentView = box0;
    the_box = box0;
    the_view = v0;
    MBWinSlot *s0 = [MBWinSlot new];
    s0.wid = 0;
    s0.win = w0;
    s0.box = box0;
    s0.view = v0;
    s0.a11yNodes = [NSMutableDictionary new];
    s0.a11yElements = [NSMutableDictionary new];
    win_slot_set(0, s0);

    if (argc == 1 || part == 1) test_main_reveal(v0);

    if (is_role_child)
      return role_child(@(argv[1]), @(argv[2]));
    if (is_primary_child)
      return primary_child(@(argv[1]), @(argv[2]));

    if (part == 2) {
      crash_stage = 8;
      test_away_frame(v0, s0);
      test_away_outside_wakes(v0, s0);
      test_embed_away_frames();
      TestClock live = save_clock();
      double live_drawn = v0.drawnFor;
      test_media_held = 60;
      v0.drawnFor = 60000;
      test_mac_reentrant_win_slots_close(v0, s0);
      CHECK(v0.drawnFor == 60000);
      test_mac_embed_paced_wake();
      CHECK(v0.drawnFor == 60000);
      v0.drawnFor = live_drawn;
      restore_clock(live);
      test_mac_half_way_to_full_screen();
      mac_primary_reset_state(nil, nil);
      [NSUserDefaults.standardUserDefaults removeObjectForKey:procPrimaryNormalKey];
      [NSUserDefaults.standardUserDefaults removeObjectForKey:procPrimaryStateKey];
      if (failed) return 1;
      printf("mac_tray_panel_test: ok (part 2)\n");
      return 0;
    }

    // 1. G1a: menu_setup with role="tray", macos=true, left="event" works even BEFORE app_delegate was created.
    crash_stage = 2;
    CHECK(app_delegate == nil);
    mb_host_tray_set_lines("unused", 6, "", 0);
    NSString *trayEventJson =
        @"[{\"role\":\"tray\",\"macos\":true,\"left\":\"event\",\"symbol\":\"arrow.up.arrow.down\",\"title\":\"T\",\"items\":["
         "{\"title\":\"Open\",\"action\":\"open\",\"enabled\":true},"
         "{\"title\":\"Quit\",\"role\":\"quit\"}"
         "]}]";
    mb_host_menu_setup(mb_string_from_ns(trayEventJson));
    CHECK(app_delegate != nil);
    CHECK(tray_item != nil);
    CHECK(tray_left_event == YES);
    CHECK(tray_item.menu == nil);
    CHECK(made_tray_menu != nil && made_tray_menu.numberOfItems == 2);
    CHECK(tray_item.button.target == app_delegate);
    CHECK(tray_item.button.action == @selector(trayClicked:));
    NSImage *baseImage = tray_item.button.image;
    NSMenu *sameMenu = made_tray_menu;
    CHECK(baseImage.isTemplate && [tray_item.button.title isEqualToString:@"T"]);
    const char *up = "↑ 17 KB/s", *down = "↓ 28 KB/s";
    mb_host_tray_set_lines(up, strlen(up), down, strlen(down));
    NSImage *linesImage = tray_item.button.image;
    CHECK(linesImage != baseImage && linesImage.isTemplate && tray_item.button.title.length == 0);
    CHECK(made_tray_menu == sameMenu && tray_item.menu == nil);
    CHECK(tray_item.button.target == app_delegate && tray_item.button.action == @selector(trayClicked:));
    mb_host_tray_set_lines("", 0, down, strlen(down));
    CHECK(NSEqualSizes(linesImage.size, tray_item.button.image.size));

    // Re-calling menu_setup with only item.enabled changed reuses tray_item without re-attaching tray_item.menu.
    NSStatusItem *sameItem = tray_item;
    NSString *trayEventDisabledJson =
        @"[{\"role\":\"tray\",\"macos\":true,\"left\":\"event\",\"symbol\":\"arrow.up.arrow.down\",\"title\":\"T\",\"items\":["
         "{\"title\":\"Open\",\"action\":\"open\",\"enabled\":false},"
         "{\"title\":\"Quit\",\"role\":\"quit\"}"
         "]}]";
    mb_host_menu_setup(mb_string_from_ns(trayEventDisabledJson));
    CHECK(tray_item == sameItem);
    CHECK(tray_item.menu == nil);
    CHECK(made_tray_items.count == 2 && made_tray_items[0].enabled == NO);

    // Invoking trayClicked: posts {"tray_activate":{...}} on system_channel with valid top-left coords and scale > 0.
    drain_system_posts();
    // Dispatch through the actual target/action. The first activation after setup
    // and its immediate repeat must each produce exactly one event.
    NSStatusBarButton *button = tray_item.button;
    CHECK([button sendAction:button.action to:button.target]);
    NSArray<NSDictionary *> *firstActivation = drain_system_posts();
    CHECK(firstActivation.count == 1 && [firstActivation[0][@"tray_activate"][@"kind"] isEqual:@"primary"]);
    CHECK([button sendAction:button.action to:button.target]);
    NSArray<NSDictionary *> *posts = drain_system_posts();
    CHECK(posts.count == 1);
    NSDictionary *ta = posts.count ? posts[0][@"tray_activate"] : nil;
    CHECK([ta isKindOfClass:NSDictionary.class]);
    CHECK([ta[@"kind"] isEqualToString:@"primary"]);
    CHECK([ta[@"scale"] doubleValue] > 0.0);
    CHECK(ta[@"x"] != nil && ta[@"y"] != nil && ta[@"w"] != nil && ta[@"h"] != nil);
    CHECK(ta[@"work_x"] != nil && ta[@"work_y"] != nil && ta[@"work_w"] != nil && ta[@"work_h"] != nil);

    // Verify exact Cocoa bottom-left <-> unified top-left conversion at menubar anchor (y=0, h=24) & round-trip.
    {
      double ph = primary_screen_height();
      NSRect menubarCocoa = NSMakeRect(980.0, ph - 24.0, 28.0, 24.0);
      NSRect menubarTopLeft = cocoa_to_top_left(menubarCocoa);
      CHECK(fabs(menubarTopLeft.origin.x - 980.0) < 0.01);
      CHECK(fabs(menubarTopLeft.origin.y - 0.0) < 0.01);
      CHECK(fabs(menubarTopLeft.size.width - 28.0) < 0.01);
      CHECK(fabs(menubarTopLeft.size.height - 24.0) < 0.01);
      NSRect roundTrip = top_left_to_cocoa(menubarTopLeft.origin.x, menubarTopLeft.origin.y,
                                           menubarTopLeft.size.width, menubarTopLeft.size.height);
      CHECK(fabs(roundTrip.origin.x - menubarCocoa.origin.x) < 0.01);
      CHECK(fabs(roundTrip.origin.y - menubarCocoa.origin.y) < 0.01);
      CHECK(fabs(roundTrip.size.width - menubarCocoa.size.width) < 0.01);
      CHECK(fabs(roundTrip.size.height - menubarCocoa.size.height) < 0.01);
    }

    NSString *both = @"\"left\":\"event\",\"right\":\"event\",\"title\":\"T\"";
    test_tray_menu(both);
    check_tray_press(NSEventTypeLeftMouseDown, 0, @"primary");
    NSMenu *bothMenu = made_tray_menu;
    test_tray_menu(both);
    test_tray_menu(both);
    CHECK(made_tray_menu == bothMenu && tray_item == sameItem);
    check_tray_press(NSEventTypeRightMouseDown, 0, @"secondary");
    check_tray_press(NSEventTypeLeftMouseDown, NSEventModifierFlagControl, @"secondary");
    check_tray_press(NSEventTypeLeftMouseDown, 0, @"primary");

    // Switching back to default tray (no "left": "event") rebinds tray_item.menu and clears button target/action, and
    // lets go of a pressed look the button was left with. A press's deferred clear still queued then leaves the default
    // tray's own pressed look alone.
    check_tray_press(NSEventTypeLeftMouseDown, 0, @"primary");
    tray_button_press_look(tray_item.button);
    NSString *trayDefaultJson =
        @"[{\"role\":\"tray\",\"macos\":true,\"symbol\":\"bolt\",\"title\":\"New\",\"items\":["
         "{\"title\":\"Quit\",\"role\":\"quit\"}"
         "]}]";
    mb_host_menu_setup(mb_string_from_ns(trayDefaultJson));
    CHECK(tray_left_event == NO);
    CHECK(tray_button_released(tray_item.button));
    tray_button_press_look(tray_item.button);
    drain_main_queue_once();
    CHECK(!tray_button_released(tray_item.button));
    [tray_item.button highlight:NO];
    tray_item.button.state = NSControlStateValueOff;
    CHECK(tray_item.menu == made_tray_menu);
    CHECK(tray_item.button.target == nil && tray_item.button.action == NULL);
    CHECK(tray_item.button.image.isTemplate && tray_item.button.title.length == 0);
    NSMenu *updatedMenu = tray_item.menu;
    mb_host_tray_set_lines("", 0, "", 0);
    CHECK(tray_item.button.image.isTemplate && tray_item.button.image != baseImage);
    CHECK([tray_item.button.title isEqualToString:@"New"]);
    CHECK(tray_item.length == NSVariableStatusItemLength && tray_item.menu == updatedMenu);

    // Removing tray cleans up tray_item and resets tray_left_event.
    mb_host_menu_setup(mb_string_from_ns(@"[]"));
    CHECK(tray_item == nil && tray_left_event == NO);

    test_tray_press_releases_button();
    test_tray_update_and_place();
    test_tray_pressed_hold_runloop_and_updates();
    test_mac_tray_hover_and_a11y_help();
    test_checked_menu();

    // 2. G1b: window_open_id with panel=true, visible=false, explicit top-left x/y/w/h.
    crash_stage = 3;
    render_forget_calls = 0;
    render_clear_calls = 0;
    NSString *panelSpec =
        @"{\"panel\":true,\"visible\":false,\"x\":140,\"y\":36,\"w\":360,\"h\":480}";
    int wid = mb_host_windows(1, 0, mb_string_from_ns(panelSpec));
    CHECK(wid > 0);
    MBWinSlot *ps = win_slots[@(wid)];
    CHECK(ps != nil && ps.win != nil);
    CHECK([ps.win isKindOfClass:NSPanel.class]);
    CHECK([ps.win isKindOfClass:MBPanel.class]);
    CHECK(ps.panel == YES);
    CHECK(ps.hiddenByApp == YES);
    CHECK(ps.inset == NO);
    CHECK((ps.win.styleMask & NSWindowStyleMaskTitled) == 0);
    CHECK((ps.win.styleMask & NSWindowStyleMaskNonactivatingPanel) != 0);
    CHECK(ps.win.canBecomeKeyWindow == YES);
    CHECK(ps.win.canBecomeMainWindow == NO);
    CHECK(((NSPanel *)ps.win).hidesOnDeactivate == NO);
    CHECK(ps.win.level == NSStatusWindowLevel);
    CHECK((ps.win.collectionBehavior & NSWindowCollectionBehaviorCanJoinAllSpaces) != 0);
    CHECK((ps.win.collectionBehavior & NSWindowCollectionBehaviorFullScreenAuxiliary) != 0);
    CHECK((ps.win.collectionBehavior & NSWindowCollectionBehaviorStationary) != 0);
    CHECK((ps.win.collectionBehavior & NSWindowCollectionBehaviorIgnoresCycle) != 0);
    CHECK(ps.win.opaque == NO);
    CHECK(ps.win.hasShadow == NO);
    CHECK(ps.win.animationBehavior == NSWindowAnimationBehaviorNone);
    CHECK(ps.box.layer != nil && ps.box.layer.opaque == NO && ps.box.layer.backgroundColor == NULL);
    CHECK(ps.view.layer != nil && ps.view.layer.opaque == NO);
    for (NSView *sub in ps.box.subviews) {
      if (sub != ps.view && sub.layer) {
        CHECK(sub.layer.opaque == NO);
        CHECK(sub.layer.backgroundColor == NULL);
      }
    }
    CHECK(render_clear_calls >= 1 && render_clear_last_wid == wid && render_clear_last_on == 1);

    // Clear borderless overlay windows also disable close/hide WindowServer animations and clear all layer opacity;
    // normal opaque titled windows keep default animationBehavior.
    {
      int ov = mb_host_windows(1, 0, mb_string_from_ns(@"{\"borderless\":true,\"clear\":true,\"visible\":false,\"w\":240,\"h\":160}"));
      CHECK(ov > 0);
      MBWinSlot *os = win_slots[@(ov)];
      CHECK(os != nil && os.win != nil);
      CHECK(os.win.opaque == NO && os.win.hasShadow == NO);
      CHECK(os.win.animationBehavior == NSWindowAnimationBehaviorNone);
      CHECK(os.box.layer != nil && os.box.layer.opaque == NO && os.box.layer.backgroundColor == NULL);
      CHECK(os.view.layer != nil && os.view.layer.opaque == NO);
      for (NSView *sub in os.box.subviews) {
        if (sub != os.view && sub.layer) {
          CHECK(sub.layer.opaque == NO && sub.layer.backgroundColor == NULL);
        }
      }
      [os.win close];

      int norm = mb_host_windows(1, 0, mb_string_from_ns(@"{\"title\":\"Normal\",\"visible\":false,\"w\":320,\"h\":240}"));
      CHECK(norm > 0);
      MBWinSlot *ns = win_slots[@(norm)];
      CHECK(ns != nil && ns.win != nil);
      CHECK(ns.win.animationBehavior == NSWindowAnimationBehaviorDefault);
      CHECK((ns.win.collectionBehavior & NSWindowCollectionBehaviorStationary) == 0);
      CHECK((ns.win.collectionBehavior & NSWindowCollectionBehaviorIgnoresCycle) == 0);
      // App-managed clear/round helpers also opt into NSWindowAnimationBehaviorNone and clear box/under layer opacity.
      mb_app_window_round(norm, 14.0);
      CHECK(ns.win.opaque == NO && ns.win.animationBehavior == NSWindowAnimationBehaviorNone);
      CHECK(ns.box.layer != nil && ns.box.layer.opaque == NO && ns.box.layer.backgroundColor == NULL);
      CHECK(ns.view.layer != nil && ns.view.layer.opaque == NO && ns.view.layer.masksToBounds == YES);
      [ns.win close];
      render_forget_calls = 0;
    }

    // Verify top-left <-> Cocoa frame round-trip on open.
    NSRect got = cocoa_to_top_left(ps.win.frame);
    CHECK(fabs(got.origin.x - 140.0) < 1.0);
    CHECK(fabs(got.origin.y - 36.0) < 1.0);
    CHECK(fabs(got.size.width - 360.0) < 1.0);
    CHECK(fabs(got.size.height - 480.0) < 1.0);

    // Simulate held first frame finishing while hiddenByApp==YES: stays hidden without destroying GPU slot.
    held_shown(ps.view);
    CHECK(ps.view.held == NO);
    CHECK(ps.win.alphaValue == 1.0);
    CHECK(ps.win.ignoresMouseEvents == NO);
    CHECK(render_forget_calls == 0);

    // 3. G1b: window_set_frame updates exact top-left frame and ignores invalid args.
    NSWindow *panelPtr = ps.win;
    mb_host_window_set_frame(wid, 220.0, 48.0, 380.0, 520.0);
    got = cocoa_to_top_left(ps.win.frame);
    CHECK(fabs(got.origin.x - 220.0) < 1.0);
    CHECK(fabs(got.origin.y - 48.0) < 1.0);
    CHECK(fabs(got.size.width - 380.0) < 1.0);
    CHECK(fabs(got.size.height - 520.0) < 1.0);

    // Invalid frames leave window untouched.
    mb_host_window_set_frame(wid, 0.0, 0.0, 0.0, 520.0);
    mb_host_window_set_frame(wid, NAN, 48.0, 380.0, 520.0);
    mb_host_window_set_frame(wid, INFINITY, 48.0, 380.0, 520.0);
    mb_host_window_set_frame(99, 10.0, 10.0, 100.0, 100.0);
    got = cocoa_to_top_left(ps.win.frame);
    CHECK(fabs(got.origin.x - 220.0) < 1.0 && fabs(got.size.width - 380.0) < 1.0);

    // 4. G1b: window_set_visible(wid, true / false / true) preserves exact NSWindow* and GPU slot.
    // Also deterministically exercise the >0.25s wedged-display-link fallback (mac_app.m:562)
    // so a NULL mb_cb.frame regression reproduces immediately instead of flaking under CI load.
    crash_stage = 4;
    mb_host_window_set_visible(wid, 1);
    [ps.view drawFrame];
    // Exercise the watchdog on the already visible panel, after the deferred reveal.
    frame_calls = 0;
    ps.view.linkAskedAt = CACurrentMediaTime() - 0.5;
    mb_host_window_set_visible(wid, 1);
    CHECK(frame_calls >= 1);
    CHECK(ps.hiddenByApp == NO);
    CHECK(win_slots[@(wid)].win == panelPtr);
    CHECK(render_forget_calls == 0);
    CHECK(views_visible_last_wid == wid && views_visible_last_on == 1);

    mb_host_window_set_visible(wid, 0);
    CHECK(ps.hiddenByApp == YES);
    CHECK(win_slots[@(wid)].win == panelPtr);
    CHECK(render_forget_calls == 0);
    CHECK(views_visible_last_wid == wid && views_visible_last_on == 0);

    mb_host_window_set_visible(wid, 1);
    CHECK(ps.hiddenByApp == NO);
    CHECK(win_slots[@(wid)].win == panelPtr);
    CHECK(render_forget_calls == 0);

    [ps.view drawFrame];

    // 5. G1c: NSWindowDidResignKeyNotification unconditionally emits {"window_blur": wid} without closing/hiding.
    drain_system_posts();
    [[NSNotificationCenter defaultCenter] postNotificationName:NSWindowDidResignKeyNotification object:panelPtr];
    posts = drain_system_posts();
    CHECK(posts.count == 1);
    CHECK(posts.count && [posts[0][@"window_blur"] intValue] == wid);
    CHECK(win_slots[@(wid)].win == panelPtr);
    CHECK(ps.hiddenByApp == NO);
    CHECK(render_forget_calls == 0);

    // 5b. Display topology / work area change: NSApplicationDidChangeScreenParametersNotification emits
    //     {"display_changed": true} on system_channel, while per-window NSWindowDidChangeScreenNotification does not.
    mac_install_screen_parameters_observer();
    drain_system_posts();
    [[NSNotificationCenter defaultCenter]
        postNotificationName:NSApplicationDidChangeScreenParametersNotification
                      object:NSApp];
    posts = drain_system_posts();
    CHECK(posts.count == 1);
    CHECK(posts.count && [posts[0][@"display_changed"] isEqual:@YES]);
    [[NSNotificationCenter defaultCenter] postNotificationName:NSWindowDidChangeScreenNotification object:panelPtr];
    posts = drain_system_posts();
    CHECK(posts.count == 0);
    if (mac_screen_params_observer) {
      [[NSNotificationCenter defaultCenter] removeObserver:mac_screen_params_observer];
      mac_screen_params_observer = nil;
    }

    // Clean up panel window cleanly (prevent bare-run win_closed exit(0) before our final CHECK summary).
    crash_stage = 5;
    setenv("INVAR_WINDOW", "1", 1);
    [panelPtr close];
    unsetenv("INVAR_WINDOW");
    CHECK(win_slots[@(wid)] == nil);
    CHECK(render_forget_calls == 1);

    // 6. Fullscreen Cmd+W (windowShouldClose:) and window_hide(): never orderOut: while in a native full-screen Space.
    crash_stage = 6;
    {
      NSRect rf = NSMakeRect(0, 0, 800, 600);
      MockFullScreenWindow *fw = [[MockFullScreenWindow alloc]
          initWithContentRect:rf
                    styleMask:NSWindowStyleMaskTitled | NSWindowStyleMaskClosable | NSWindowStyleMaskResizable
                      backing:NSBackingStoreBuffered
                        defer:YES];
      fw.mockVisible = YES;
      fw.delegate = app_delegate;
      s0.win = fw;
      fake_in_bundle = YES;
      put_away_at = 0;

      // Helper to reset mock window + slot state without calling WindowServer activateIgnoringOtherApps.
      void (^reset_mock)(BOOL) = ^(BOOL fullScreen) {
        fw.mockVisible = YES;
        fw.mockFullScreen = fullScreen;
        fw.orderOutCalls = 0;
        fw.toggleFullScreenCalls = 0;
        fw.closeCalls = 0;
        s0.fullScreenOn = fullScreen;
        s0.fullScreenEntering = NO;
        s0.fullScreenExiting = NO;
        cancel_pending_hide(s0);
        window_hidden = 0;
        put_away_at = 0;
        close_cb_calls = 0;
      };

      // 6a. Non-fullscreen Cmd+W orders out immediately and records put_away_at without toggling fullscreen.
      reset_mock(NO);
      BOOL shouldClose = [app_delegate windowShouldClose:fw];
      CHECK(shouldClose == NO);
      CHECK(fw.toggleFullScreenCalls == 0);
      CHECK(fw.orderOutCalls == 1);
      CHECK(fw.mockVisible == NO);
      CHECK(put_away_at != 0);
      CHECK(views_visible_last_wid == 0 && views_visible_last_on == 0);

      // 6b. Settled fullscreen Cmd+W exits fullscreen first, ignores repeated Cmd+W (including window_close_cb)
      // and mb_host_set_full_screen(0) during exit, and orders out on DidExit.
      reset_mock(YES);
      mb_host_set_window_close(dummy_window_close);
      CHECK([app_delegate windowShouldClose:fw] == NO);
      CHECK(close_cb_calls == 1);
      CHECK(fw.orderOutCalls == 0);
      CHECK(fw.toggleFullScreenCalls == 1);
      CHECK(s0.hideAfterFullScreenExit == YES);
      CHECK(s0.putAwayAfterFullScreenExit == YES);
      CHECK(s0.fullScreenExiting == YES);
      CHECK(put_away_at == 0);

      // Second Cmd+W during exit transition must not re-fire window_close_cb, re-toggle fullscreen, or orderOut early.
      CHECK([app_delegate windowShouldClose:fw] == NO);
      CHECK(close_cb_calls == 1);
      CHECK(fw.orderOutCalls == 0);
      CHECK(fw.toggleFullScreenCalls == 1);

      // mb_host_set_full_screen(0) while already exiting / pending hide must not double-toggle.
      mb_host_set_full_screen(0);
      CHECK(fw.toggleFullScreenCalls == 1);
      mb_host_set_window_close(NULL);

      [[NSNotificationCenter defaultCenter] postNotificationName:NSWindowWillExitFullScreenNotification object:fw];
      CHECK(s0.fullScreenOn == NO);
      CHECK(fw.orderOutCalls == 0);

      fw.mockFullScreen = NO;
      [[NSNotificationCenter defaultCenter] postNotificationName:NSWindowDidExitFullScreenNotification object:fw];
      CHECK(fw.orderOutCalls == 1);
      CHECK(fw.mockVisible == NO);
      CHECK(s0.hideAfterFullScreenExit == NO);
      CHECK(s0.putAwayAfterFullScreenExit == NO);
      CHECK(s0.fullScreenExiting == NO);
      CHECK(put_away_at != 0);
      CHECK(views_visible_last_wid == 0 && views_visible_last_on == 0);

      // 6c. Cmd+W mid-enter waits for DidEnterFullScreen before dispatching toggleFullScreen:, then hides on DidExit.
      reset_mock(NO);
      [[NSNotificationCenter defaultCenter] postNotificationName:NSWindowWillEnterFullScreenNotification object:fw];
      CHECK(s0.fullScreenEntering == YES);
      CHECK(s0.fullScreenOn == YES);

      CHECK([app_delegate windowShouldClose:fw] == NO);
      CHECK(fw.orderOutCalls == 0);
      CHECK(fw.toggleFullScreenCalls == 0);
      CHECK(s0.hideAfterFullScreenExit == YES);

      fw.mockFullScreen = YES;
      [[NSNotificationCenter defaultCenter] postNotificationName:NSWindowDidEnterFullScreenNotification object:fw];
      CHECK(s0.fullScreenEntering == NO);
      wait_until(^BOOL { return fw.toggleFullScreenCalls != 0; },
                 MB_TEST_WAIT_MOST, "full screen left on the next turn", nil);
      CHECK(fw.toggleFullScreenCalls == 1);
      CHECK(fw.orderOutCalls == 0);
      CHECK(s0.fullScreenExiting == YES);

      fw.mockFullScreen = NO;
      [[NSNotificationCenter defaultCenter] postNotificationName:NSWindowDidExitFullScreenNotification object:fw];
      CHECK(fw.orderOutCalls == 1);
      CHECK(s0.hideAfterFullScreenExit == NO);
      CHECK(put_away_at != 0);

      // 6d. Failed enter while hide is pending hides immediately (window never entered a fullscreen Space).
      reset_mock(NO);
      [[NSNotificationCenter defaultCenter] postNotificationName:NSWindowWillEnterFullScreenNotification object:fw];
      CHECK([app_delegate windowShouldClose:fw] == NO);
      fw.mockFullScreen = NO;
      [app_delegate windowDidFailToEnterFullScreen:fw];
      CHECK(fw.orderOutCalls == 1);
      CHECK(s0.fullScreenEntering == NO);
      CHECK(s0.hideAfterFullScreenExit == NO);
      CHECK(put_away_at != 0);

      // 6e. Failed exit clears pending hide and never calls orderOut: on a still-fullscreen window.
      reset_mock(YES);
      CHECK([app_delegate windowShouldClose:fw] == NO);
      CHECK(fw.toggleFullScreenCalls == 1);
      [app_delegate windowDidFailToExitFullScreen:fw];
      CHECK(fw.orderOutCalls == 0);
      CHECK(s0.fullScreenOn == YES);
      CHECK(s0.fullScreenExiting == NO);
      CHECK(s0.hideAfterFullScreenExit == NO);
      CHECK(put_away_at == 0);

      // 6f. bring_back() during fullscreen exit cancels pending hide so window stays visible on DidExit.
      reset_mock(YES);
      CHECK([app_delegate windowShouldClose:fw] == NO);
      CHECK(s0.hideAfterFullScreenExit == YES);
      bring_back();
      CHECK(s0.hideAfterFullScreenExit == NO);
      fw.mockFullScreen = NO;
      [[NSNotificationCenter defaultCenter] postNotificationName:NSWindowDidExitFullScreenNotification object:fw];
      CHECK(fw.orderOutCalls == 0);
      CHECK(fw.mockVisible == YES);

      // 6g. mb_host_window_hide() on a fullscreen window exits fullscreen before ordering out;
      // mb_host_window_show() called before exit finishes cancels pending hide;
      // DidFailToExit restores window_hidden=0 and view visibility.
      reset_mock(YES);
      mb_host_window_hide();
      CHECK(window_hidden == 1);
      CHECK(fw.orderOutCalls == 0);
      CHECK(fw.toggleFullScreenCalls == 1);
      CHECK(s0.hideAfterFullScreenExit == YES);
      CHECK(s0.putAwayAfterFullScreenExit == NO);
      fw.mockFullScreen = NO;
      [[NSNotificationCenter defaultCenter] postNotificationName:NSWindowDidExitFullScreenNotification object:fw];
      CHECK(fw.orderOutCalls == 1);
      CHECK(put_away_at == 0);

      // Cancel pending mb_host_window_hide() BEFORE DidExit finishes via mb_host_window_show().
      reset_mock(YES);
      mb_host_window_hide();
      CHECK(window_hidden == 1);
      CHECK(s0.hideAfterFullScreenExit == YES);
      mb_host_window_show();
      CHECK(window_hidden == 0);
      CHECK(s0.hideAfterFullScreenExit == NO);
      fw.mockFullScreen = NO;
      [[NSNotificationCenter defaultCenter] postNotificationName:NSWindowDidExitFullScreenNotification object:fw];
      CHECK(fw.orderOutCalls == 0);
      CHECK(fw.mockVisible == YES);

      // DidFailToExit after mb_host_window_hide() restores window_hidden=0 and views visible.
      reset_mock(YES);
      mb_host_window_hide();
      CHECK(window_hidden == 1);
      CHECK(views_visible_last_wid == 0 && views_visible_last_on == 0);
      [app_delegate windowDidFailToExitFullScreen:fw];
      CHECK(fw.orderOutCalls == 0);
      CHECK(window_hidden == 0);
      CHECK(s0.hideAfterFullScreenExit == NO);
      CHECK(views_visible_last_wid == 0 && views_visible_last_on == 1);

      // 6h. mb_host_set_full_screen(1) mid-exit cancels pending hide; silently ignored toggleFullScreen:
      // never strands fullScreenEntering=YES; repeated set_full_screen(0) before WillExit toggles only once;
      // set_full_screen(0/1) mid-enter does not toggle.
      reset_mock(YES);
      CHECK([app_delegate windowShouldClose:fw] == NO);
      CHECK(s0.hideAfterFullScreenExit == YES);
      mb_host_set_full_screen(1);
      CHECK(s0.hideAfterFullScreenExit == NO);
      fw.mockFullScreen = NO;
      [[NSNotificationCenter defaultCenter] postNotificationName:NSWindowDidExitFullScreenNotification object:fw];
      CHECK(fw.orderOutCalls == 0);
      CHECK(fw.mockVisible == YES);

      // Silently ignored set_full_screen(1) (no WillEnter/DidEnter/DidFail) must not wedge subsequent hide/Cmd+W.
      reset_mock(NO);
      mb_host_set_full_screen(1);
      CHECK(fw.toggleFullScreenCalls == 1);
      CHECK(s0.fullScreenEntering == NO);
      mb_host_window_hide();
      CHECK(fw.orderOutCalls == 1);
      CHECK(s0.hideAfterFullScreenExit == NO);
      reset_mock(NO);
      mb_host_set_full_screen(1);
      CHECK([app_delegate windowShouldClose:fw] == NO);
      CHECK(fw.orderOutCalls == 1);

      // Repeated set_full_screen(0) before WillExit arrives toggles only once.
      reset_mock(YES);
      mb_host_set_full_screen(0);
      CHECK(fw.toggleFullScreenCalls == 1);
      CHECK(s0.fullScreenExiting == YES);
      mb_host_set_full_screen(0);
      CHECK(fw.toggleFullScreenCalls == 1);

      // Mid-enter (WillEnter received): neither set_full_screen(1) nor set_full_screen(0) toggles.
      reset_mock(NO);
      [[NSNotificationCenter defaultCenter] postNotificationName:NSWindowWillEnterFullScreenNotification object:fw];
      CHECK(s0.fullScreenEntering == YES);
      mb_host_set_full_screen(1);
      mb_host_set_full_screen(0);
      CHECK(fw.toggleFullScreenCalls == 0);

      // 6i. Bare-run (not in_bundle) multi-window hides on DidExit when another window remains,
      // and degrades to [w close] if the other window closed before DidExit arrived.
      fake_in_bundle = NO;
      MBWinSlot *s2 = [MBWinSlot new];
      s2.wid = 2;
      MockFullScreenWindow *fw2 = [[MockFullScreenWindow alloc]
          initWithContentRect:rf
                    styleMask:NSWindowStyleMaskTitled | NSWindowStyleMaskClosable | NSWindowStyleMaskResizable
                      backing:NSBackingStoreBuffered
                        defer:YES];
      fw2.mockVisible = YES;
      fw2.delegate = app_delegate;
      s2.win = fw2;
      s2.view = v0;
      win_slot_set(2, s2);

      reset_mock(YES);
      CHECK([app_delegate windowShouldClose:fw] == NO);
      CHECK(fw.toggleFullScreenCalls == 1);
      fw.mockFullScreen = NO;
      [[NSNotificationCenter defaultCenter] postNotificationName:NSWindowDidExitFullScreenNotification object:fw];
      CHECK(fw.orderOutCalls == 1);
      CHECK(fw.closeCalls == 0);

      // Now remove slot 2 before DidExit: bare-run main window degrades to [w close] instead of orderOut:.
      reset_mock(YES);
      CHECK([app_delegate windowShouldClose:fw] == NO);
      CHECK(fw.toggleFullScreenCalls == 1);
      win_slot_remove(2);
      fw.mockFullScreen = NO;
      [[NSNotificationCenter defaultCenter] postNotificationName:NSWindowDidExitFullScreenNotification object:fw];
      CHECK(fw.closeCalls == 1);
      CHECK(fw.orderOutCalls == 0);

      // 6j. Secondary window (wid > 0): window_set_visible(wid, 0) in fullscreen defers orderOut: until DidExit;
      // window_set_visible(wid, 1) mid-exit cancels pending hide; DidFailToExit restores hiddenByApp=NO & view visibility.
      win_slot_set(2, s2);
      fw2.mockFullScreen = YES;
      s2.fullScreenOn = YES;
      s2.fullScreenEntering = NO;
      s2.fullScreenExiting = NO;
      s2.hiddenByApp = NO;
      fw2.orderOutCalls = 0;
      fw2.toggleFullScreenCalls = 0;

      mb_host_window_set_visible(2, 0);
      CHECK(s2.hiddenByApp == YES);
      CHECK(fw2.orderOutCalls == 0);
      CHECK(fw2.toggleFullScreenCalls == 1);
      CHECK(s2.hideAfterFullScreenExit == YES);
      fw2.mockFullScreen = NO;
      [[NSNotificationCenter defaultCenter] postNotificationName:NSWindowDidExitFullScreenNotification object:fw2];
      CHECK(fw2.orderOutCalls == 1);
      CHECK(s2.hideAfterFullScreenExit == NO);

      // Cancel mid-exit via window_set_visible(2, 1).
      fw2.mockVisible = YES;
      fw2.mockFullScreen = YES;
      s2.fullScreenOn = YES;
      s2.hiddenByApp = NO;
      fw2.orderOutCalls = 0;
      fw2.toggleFullScreenCalls = 0;
      mb_host_window_set_visible(2, 0);
      CHECK(s2.hideAfterFullScreenExit == YES);
      mb_host_window_set_visible(2, 1);
      CHECK(s2.hiddenByApp == NO);
      CHECK(s2.hideAfterFullScreenExit == NO);
      fw2.mockFullScreen = NO;
      [[NSNotificationCenter defaultCenter] postNotificationName:NSWindowDidExitFullScreenNotification object:fw2];
      CHECK(fw2.orderOutCalls == 0);
      CHECK(fw2.mockVisible == YES);

      // DidFailToExit on secondary window restores hiddenByApp=NO and views visible.
      fw2.mockFullScreen = YES;
      s2.fullScreenOn = YES;
      fw2.orderOutCalls = 0;
      fw2.toggleFullScreenCalls = 0;
      mb_host_window_set_visible(2, 0);
      CHECK(s2.hiddenByApp == YES);
      CHECK(views_visible_last_wid == 2 && views_visible_last_on == 0);
      [app_delegate windowDidFailToExitFullScreen:fw2];
      CHECK(fw2.orderOutCalls == 0);
      CHECK(s2.hiddenByApp == NO);
      CHECK(s2.hideAfterFullScreenExit == NO);
      CHECK(views_visible_last_wid == 2 && views_visible_last_on == 1);

      fw2.delegate = nil;
      win_slot_remove(2);
      fw.delegate = nil;
      s0.win = w0;
      fake_in_bundle = NO;
    }

    // 6z. Hide to tray: minimize / close to the tray icon, Accessory only after the window is out, Regular back.
    crash_stage = 60;
    test_hide_to_tray(v0, s0);

    // 7. Paired hardware/logical key-up emission (MB_OUTSIDE_KEY_UP = 19) via MBView keyDown -> mb_window_send_event_pre.
    {
      crash_stage = 61;
      mb_host_set_outside(test_outside_cb);
      v0.imeActive = NO;
      v0.markedLen = 0;
      v0.keyCatching = 0;
      [s0.heldKeys removeAllObjects];
      keyup_space_releases = 0;
      keyup_events = 0;
      keyup_last_code = 0;
      keyup_last_mods = 0;

      // Stray KeyUp without prior canvas KeyDown (e.g. native subview / WKWebView) emits NO MB_OUTSIDE_KEY_UP.
      NSEvent *e_stray = [NSEvent keyEventWithType:NSEventTypeKeyUp
                                          location:NSZeroPoint
                                     modifierFlags:0
                                         timestamp:1.0
                                      windowNumber:w0.windowNumber
                                           context:nil
                                        characters:@"a"
                       charactersIgnoringModifiers:@"a"
                                         isARepeat:NO
                                           keyCode:0];
      (void)mb_window_send_event_pre(w0, e_stray);
      CHECK(keyup_events == 0);

      // Space down -> up emits both MB_OUTSIDE_SPACE (0) and paired MB_OUTSIDE_KEY_UP (1032, 0).
      NSEvent *e_space_dn = [NSEvent keyEventWithType:NSEventTypeKeyDown
                                             location:NSZeroPoint
                                        modifierFlags:0
                                            timestamp:1.05
                                         windowNumber:w0.windowNumber
                                              context:nil
                                           characters:@" "
                          charactersIgnoringModifiers:@" "
                                            isARepeat:NO
                                              keyCode:49];
      NSEvent *e_space_up = [NSEvent keyEventWithType:NSEventTypeKeyUp
                                             location:NSZeroPoint
                                        modifierFlags:0
                                            timestamp:1.10
                                         windowNumber:w0.windowNumber
                                              context:nil
                                           characters:@" "
                          charactersIgnoringModifiers:@" "
                                            isARepeat:NO
                                              keyCode:49];
      [v0 keyDown:e_space_dn];
      (void)mb_window_send_event_pre(w0, e_space_up);
      CHECK(keyup_space_releases == 1);
      CHECK(keyup_events == 1 && keyup_last_code == 1032 && keyup_last_mods == 0);

      // Shift+1 ('!' down, then Shift released before '1' up) emits exact paired code (1000 + '!').
      NSEvent *e_bang_dn = [NSEvent keyEventWithType:NSEventTypeKeyDown
                                            location:NSZeroPoint
                                       modifierFlags:NSEventModifierFlagShift
                                           timestamp:1.15
                                        windowNumber:w0.windowNumber
                                             context:nil
                                          characters:@"!"
                         charactersIgnoringModifiers:@"!"
                                           isARepeat:NO
                                             keyCode:18];
      NSEvent *e_bang_up = [NSEvent keyEventWithType:NSEventTypeKeyUp
                                            location:NSZeroPoint
                                       modifierFlags:0
                                           timestamp:1.20
                                        windowNumber:w0.windowNumber
                                             context:nil
                                          characters:@"1"
                         charactersIgnoringModifiers:@"1"
                                           isARepeat:NO
                                             keyCode:18];
      [v0 keyDown:e_bang_dn];
      (void)mb_window_send_event_pre(w0, e_bang_up);
      CHECK(keyup_events == 2 && keyup_last_code == (1000 + '!') && keyup_last_mods == 0);

      // Ctrl+1 on AZERTY ('&' on physical keyCode 18): down dispatches 1049, up emits exact paired 1049.
      NSEvent *e_ctrl1_dn = [NSEvent keyEventWithType:NSEventTypeKeyDown
                                             location:NSZeroPoint
                                        modifierFlags:NSEventModifierFlagControl
                                            timestamp:1.25
                                         windowNumber:w0.windowNumber
                                              context:nil
                                           characters:@"&"
                          charactersIgnoringModifiers:@"&"
                                            isARepeat:NO
                                              keyCode:18];
      NSEvent *e_ctrl1_up = [NSEvent keyEventWithType:NSEventTypeKeyUp
                                             location:NSZeroPoint
                                        modifierFlags:NSEventModifierFlagControl
                                            timestamp:1.30
                                         windowNumber:w0.windowNumber
                                              context:nil
                                           characters:@"&"
                          charactersIgnoringModifiers:@"&"
                                            isARepeat:NO
                                              keyCode:18];
      [v0 keyDown:e_ctrl1_dn];
      (void)mb_window_send_event_pre(w0, e_ctrl1_up);
      CHECK(keyup_events == 3 && keyup_last_code == (1000 + '1') && keyup_last_mods == 2);

      // Cmd+【 (keyCode 33, non-Latin IME char 0x3010): down sends 1000+0x3010, up emits exact paired 1000+0x3010.
      NSEvent *e_cmd_br_dn = [NSEvent keyEventWithType:NSEventTypeKeyDown
                                              location:NSZeroPoint
                                         modifierFlags:NSEventModifierFlagCommand
                                             timestamp:1.35
                                          windowNumber:w0.windowNumber
                                               context:nil
                                            characters:@"\u3010"
                           charactersIgnoringModifiers:@"\u3010"
                                             isARepeat:NO
                                               keyCode:33];
      NSEvent *e_cmd_br_up = [NSEvent keyEventWithType:NSEventTypeKeyUp
                                              location:NSZeroPoint
                                         modifierFlags:NSEventModifierFlagCommand
                                             timestamp:1.40
                                          windowNumber:w0.windowNumber
                                               context:nil
                                            characters:@"\u3010"
                           charactersIgnoringModifiers:@"\u3010"
                                             isARepeat:NO
                                               keyCode:33];
      [v0 keyDown:e_cmd_br_dn];
      (void)mb_window_send_event_pre(w0, e_cmd_br_up);
      CHECK(keyup_events == 4 && keyup_last_code == (1000 + 0x3010) && keyup_last_mods == 8);

      // IME composition (markedLen > 0) suppresses Escape key-down -> no MB_OUTSIDE_KEY_UP on release.
      v0.imeActive = YES;
      v0.markedLen = 2;
      NSEvent *e_esc_dn = [NSEvent keyEventWithType:NSEventTypeKeyDown
                                           location:NSZeroPoint
                                      modifierFlags:0
                                          timestamp:1.45
                                       windowNumber:w0.windowNumber
                                            context:nil
                                         characters:@"\x1b"
                        charactersIgnoringModifiers:@"\x1b"
                                          isARepeat:NO
                                            keyCode:53];
      NSEvent *e_esc_up = [NSEvent keyEventWithType:NSEventTypeKeyUp
                                           location:NSZeroPoint
                                      modifierFlags:0
                                          timestamp:1.50
                                       windowNumber:w0.windowNumber
                                            context:nil
                                         characters:@"\x1b"
                        charactersIgnoringModifiers:@"\x1b"
                                          isARepeat:NO
                                            keyCode:53];
      [v0 keyDown:e_esc_dn];
      (void)mb_window_send_event_pre(w0, e_esc_up);
      CHECK(keyup_events == 4);
      v0.imeActive = NO;
      v0.markedLen = 0;

      // Focus loss (window_modifiers active=NO) releases any held key with mods=0 and clears the table.
      NSEvent *e_ret_dn = [NSEvent keyEventWithType:NSEventTypeKeyDown
                                           location:NSZeroPoint
                                      modifierFlags:NSEventModifierFlagShift
                                          timestamp:1.55
                                       windowNumber:w0.windowNumber
                                            context:nil
                                         characters:@"\r"
                        charactersIgnoringModifiers:@"\r"
                                          isARepeat:NO
                                            keyCode:36];
      NSEvent *e_ret_up = [NSEvent keyEventWithType:NSEventTypeKeyUp
                                           location:NSZeroPoint
                                      modifierFlags:0
                                          timestamp:1.60
                                       windowNumber:w0.windowNumber
                                            context:nil
                                         characters:@"\r"
                        charactersIgnoringModifiers:@"\r"
                                          isARepeat:NO
                                            keyCode:36];
      [v0 keyDown:e_ret_dn];
      window_modifiers(0, NO);
      CHECK(keyup_events == 5 && keyup_last_code == 7 && keyup_last_mods == 0);
      (void)mb_window_send_event_pre(w0, e_ret_up);
      CHECK(keyup_events == 5);

      // Real [NSApp sendEvent:] dispatch with local NSEventMaskKeyUp monitor:
      // AppKit swallows Command+KeyUp before NSWindow sendEvent:, so only the local monitor catches it;
      // plain Space key-up reaches both monitor and MBWindow and must deduplicate (no double emit).
      mac_install_key_up_monitor();
      [w0 makeKeyAndOrderFront:nil];
      [w0 makeFirstResponder:v0];
      [NSApp activateIgnoringOtherApps:YES];

      // AppKit cycles windows only after the first responder declines the shortcut.
      CHECK(w0.firstResponder == v0);
      for (int reverse = 0; reverse <= 1; reverse++) {
        NSEventModifierFlags flags = NSEventModifierFlagCommand | (reverse ? NSEventModifierFlagShift : 0);
        for (NSString *key in (reverse ? @[ @"~", @">" ] : @[ @"`", @"<" ])) {
          NSEvent *cycle = [NSEvent keyEventWithType:NSEventTypeKeyDown location:NSZeroPoint modifierFlags:flags
                                           timestamp:1.69 windowNumber:w0.windowNumber context:nil characters:key
                         charactersIgnoringModifiers:key isARepeat:NO keyCode:50];
          for (int mode = 0; mode <= 2; mode++) {
            v0.keyCatching = mode;
            v0.imeActive = mode != 0;
            int32_t before = mb_host_non_mod_key_down_seq();
            CHECK([v0 performKeyEquivalent:cycle] == (mode == 2));
            CHECK(mb_host_non_mod_key_down_seq() == before + 1);
          }
          mb_non_mod_keys_up(&s0->physNonModKeys, cycle.keyCode);
          (void)mac_held_take(s0, cycle.keyCode);
        }
      }
      v0.keyCatching = 0;
      v0.imeActive = NO;

      NSEvent *e_app_cmd_k_dn = [NSEvent keyEventWithType:NSEventTypeKeyDown
                                                 location:NSZeroPoint
                                            modifierFlags:NSEventModifierFlagCommand
                                                timestamp:1.70
                                             windowNumber:w0.windowNumber
                                                  context:nil
                                               characters:@"k"
                              charactersIgnoringModifiers:@"k"
                                                isARepeat:NO
                                                  keyCode:40];
      NSEvent *e_app_cmd_k_up = [NSEvent keyEventWithType:NSEventTypeKeyUp
                                                 location:NSZeroPoint
                                            modifierFlags:NSEventModifierFlagCommand
                                                timestamp:1.75
                                             windowNumber:w0.windowNumber
                                                  context:nil
                                               characters:@"k"
                              charactersIgnoringModifiers:@"k"
                                                isARepeat:NO
                                                  keyCode:40];
      [NSApp sendEvent:e_app_cmd_k_dn];
      [NSApp sendEvent:e_app_cmd_k_up];
      CHECK(keyup_events == 6 && keyup_last_code == (1000 + 'k') && keyup_last_mods == 8);

      int space_before = keyup_space_releases;
      NSEvent *e_app_sp_dn = [NSEvent keyEventWithType:NSEventTypeKeyDown
                                              location:NSZeroPoint
                                         modifierFlags:0
                                             timestamp:1.80
                                          windowNumber:w0.windowNumber
                                               context:nil
                                            characters:@" "
                           charactersIgnoringModifiers:@" "
                                             isARepeat:NO
                                               keyCode:49];
      NSEvent *e_app_sp_up = [NSEvent keyEventWithType:NSEventTypeKeyUp
                                              location:NSZeroPoint
                                         modifierFlags:0
                                             timestamp:1.85
                                          windowNumber:w0.windowNumber
                                               context:nil
                                            characters:@" "
                           charactersIgnoringModifiers:@" "
                                             isARepeat:NO
                                               keyCode:49];
      [NSApp sendEvent:e_app_sp_dn];
      [NSApp sendEvent:e_app_sp_up];
      CHECK(keyup_space_releases == space_before + 1);
      CHECK(keyup_events == 7 && keyup_last_code == 1032 && keyup_last_mods == 0);

      // Key catcher: hardware ArrowRight pairs keyDown -> MB_OUTSIDE_KEY_UP(4, 0), and menu-bar paste:/undo:/redo:
      // emit paired MB_OUTSIDE_KEY_UP immediately so menu clicks never leave a key stuck held.
      v0.keyCatching = 1;
      v0.imeActive = YES;
      v0.markedLen = 0;
      NSEvent *e_kc_right_dn = [NSEvent keyEventWithType:NSEventTypeKeyDown
                                                location:NSZeroPoint
                                           modifierFlags:0
                                               timestamp:1.90
                                            windowNumber:w0.windowNumber
                                                 context:nil
                                              characters:@""
                             charactersIgnoringModifiers:@""
                                               isARepeat:NO
                                                 keyCode:124];
      NSEvent *e_kc_right_up = [NSEvent keyEventWithType:NSEventTypeKeyUp
                                                location:NSZeroPoint
                                           modifierFlags:0
                                               timestamp:1.95
                                            windowNumber:w0.windowNumber
                                                 context:nil
                                              characters:@""
                             charactersIgnoringModifiers:@""
                                               isARepeat:NO
                                                 keyCode:124];
      [v0 keyDown:e_kc_right_dn];
      CHECK(keyup_events == 7);
      (void)mb_window_send_event_pre(w0, e_kc_right_up);
      CHECK(keyup_events == 8 && keyup_last_code == 4 && keyup_last_mods == 0);
      [v0 paste:nil];
      CHECK(keyup_events == 9 && keyup_last_code == (1000 + 'v') && keyup_last_mods == 8);
      [v0 undo:nil];
      CHECK(keyup_events == 10 && keyup_last_code == (1000 + 'z') && keyup_last_mods == 8);
      [v0 redo:nil];
      CHECK(keyup_events == 11 && keyup_last_code == (1000 + 'z') && keyup_last_mods == 9);
      v0.keyCatching = 0;
      v0.imeActive = NO;

      mb_host_set_outside(NULL);
      crash_stage = 8;
      test_multiwindow_phase2a(v0, s0);
      if (part != 1) {
        test_away_frame(v0, s0);
        test_away_outside_wakes(v0, s0);
        test_embed_away_frames();
      }
      test_window_act(s0);
      test_relaunch();
      test_panel_a11y_isolation(v0, s0);
      test_mac_a11y_selection(v0, s0);
      test_mac_a11y_first_query(v0);
      test_mac_a11y_held_elements(v0);
      test_mac_a11y_query_of_window(v0);
      test_mac_a11y_clip_and_hit_test(v0, s0);
      test_desktop_overlay_primitives(v0, s0);
      test_double_tap_hotkeys();
      test_desktop_dock_and_permissions();
      test_fallback_display_link(v0);
      test_promotion_frame_rate_range(v0);
      test_mac_low_power_effective_hz(v0);
      test_mac_latency_type_and_looked_at(v0);
      test_mac_latency_atomics_and_bounds();
      test_notice_log_words();
      test_reveal_log_path();
      test_mac_app_info();
      test_desktop_zero_copy_pick();
      test_mac_non_mod_keys_held(v0, s0);
      test_mac_late_events_of_closed_window();
      test_mac_late_events_number_reused();
      test_mac_deferred_detach();
      test_mac_embed_presented_receipt();
      test_mac_embed_unhandled_key_handler();
      test_mac_embed_flags();
      test_mac_embed_hit_rects();
      test_mac_embed_prepresent();
      test_mac_native_view_canvas_leave(v0, s0);
      test_mac_host_exit_lifecycle();
      test_mac_system_tip(v0, s0);
      if (part != 1) {
        // A fresh runner's clock can be younger than the 400 s reentry fixture.
        TestClock live = save_clock();
        double live_drawn = v0.drawnFor;
        test_media_held = 60;
        v0.drawnFor = 60000;
        test_mac_reentrant_win_slots_close(v0, s0);
        CHECK(v0.drawnFor == 60000);
        test_mac_embed_paced_wake();
        CHECK(v0.drawnFor == 60000);
        v0.drawnFor = live_drawn;
        restore_clock(live);
        test_mac_half_way_to_full_screen();
      }
      test_mac_window_close_aba_guard();
      test_secondary_full_screen_behavior();
      test_first_press_by_window();
      test_warm_reopen();
      test_rounded_keep_warm_panel();
      test_async_hide_trim();
      test_backdrop_rect_material_and_sync();
      test_role_sizes();
      test_primary_window_placement();
      test_secondary_window_restore_screen();
      test_mac_paste_html_per_window(v0);
      test_mac_edit_can_and_fullscreen_level_restore(v0, s0);
      test_mac_host_settings_and_corner_caches(v0, s0);
      test_mac_wave5_caches_and_fast_paths(v0, s0);
      test_mac_wave8_wake_timer_and_request_fast_path(v0, s0);
      test_mac_closed_loop_present(v0, s0);
      test_mac_wave10_slot_mirror_and_notice_cache(v0, s0);
      test_mac_tray_custom_icon();
      test_mac_tray_place_resize_anchor();
      test_mac_panel_outside_click();
      test_mac_panel_outside_click_ime_candidate();
      test_mac_panel_outside_click_global_own_window();
      test_mac_panel_outside_click_third_party_ime();
      test_mac_mission_control();
      test_mac_stream_kept_windows();
      test_mac_framework_overlay_window();
      test_mac_key_down_watchdog_reentry();
      // (last: its second on the run loop would age the frames the windows of the tests before asked for past the
      // 0.25 s watchdog, which those after it do not expect)
      test_mac_embed_paced_real_link();
    }
    mac_primary_reset_state(nil, nil);
    [NSUserDefaults.standardUserDefaults removeObjectForKey:procPrimaryNormalKey];
    [NSUserDefaults.standardUserDefaults removeObjectForKey:procPrimaryStateKey];
  }
  crash_stage = 7;
  test_mac_nofile();
  if (failed) return 1;
  printf("mac_tray_panel_test: ok\n");
  return 0;
}
