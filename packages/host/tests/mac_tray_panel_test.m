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
#import <QuartzCore/QuartzCore.h>
#include <execinfo.h>
#include <math.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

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

#import "../native/mac_app.m"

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
void mb_render_use(int wid) { (void)wid; }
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
void mb_render_trim(void) {}
int mb_render_gpu_unhealthy(void) { return 0; }
void mb_render_set_clear(int wid, int on) {
  render_clear_calls++;
  render_clear_last_wid = wid;
  render_clear_last_on = on;
}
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
void mb_render_frame_motion(int wid, double period_s, double top_hz, int follows, int paced, int fallback) {
  (void)wid, (void)period_s, (void)top_hz, (void)follows, (void)paced, (void)fallback;
}
void mb_render_said_windows(int windows, int screens) { (void)windows, (void)screens; }
int mb_render_snapshot(const char *path) {
  (void)path;
  return 1;
}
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

static int frame_calls;
static int close_cb_calls;
static int32_t dummy_window_close(void) {
  close_cb_calls++;
  return 1;
}
static void dummy_frame(int32_t wid, double w, double h, double scale, double t) {
  (void)wid, (void)w, (void)h, (void)scale, (void)t;
  frame_calls++;
}
static void dummy_key(int32_t wid, int32_t k, int32_t m) { (void)wid, (void)k, (void)m; }

static NSMutableArray<NSDictionary *> *drain_system_posts(void) {
  NSMutableArray<NSDictionary *> *out = [NSMutableArray array];
  while (mb_host_post_take()) {
    NSString *ch = mb_ns_from_string(mb_host_post_next());
    NSString *js = mb_ns_from_string(mb_host_post_json());
    if ([ch isEqualToString:@"system"]) {
      NSData *d = [js dataUsingEncoding:NSUTF8StringEncoding];
      id parsed = d ? [NSJSONSerialization JSONObjectWithData:d options:0 error:NULL] : nil;
      if ([parsed isKindOfClass:NSDictionary.class]) [out addObject:parsed];
    }
  }
  return out;
}

static int failed;
#define CHECK(c)                                                      \
  do {                                                                \
    if (!(c)) {                                                       \
      fprintf(stderr, "%s:%d: failed: %s\n", __FILE__, __LINE__, #c); \
      failed = 1;                                                     \
    }                                                                 \
  } while (0)

static void pump_until(BOOL (^cond)(void), double timeoutSec);
static int state_cb_calls, state_cb_last = -1;
static void count_state(int32_t st) {
  state_cb_calls++;
  state_cb_last = st;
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
  win_slots[@5] = s5;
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
  pump_until(^BOOL { return wake_armed_for < 0; }, 5.0);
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

    // One-shot slot.revealing allows presenting before WindowServer posts async occlusionState, and clears after
    // drawFrameHere (while preserving a re-entrant revealing set inside mb_cb.frame).
    s5.revealing = YES;
    render_present_calls = 0;
    render_skip_hidden_calls = 0;
    win_use(5);
    mb_host_present(dummy_inst, 1, 0.0, 0.0, 0.0);
    CHECK(render_present_calls == 1 && render_skip_hidden_calls == 0);
    [v5 drawFrameHere];
    CHECK(s5.revealing == NO);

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
  [win_slots removeObjectForKey:@5];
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
    [[NSRunLoop mainRunLoop] runMode:NSDefaultRunLoopMode beforeDate:[NSDate dateWithTimeIntervalSinceNow:0.01]];
  } while (!cond() && CACurrentMediaTime() < deadline);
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
    pump_until(^BOOL { return probe.ticks >= 2; }, 5.0);
    CHECK(probe.ticks >= 2);
    CHECK(probe.lastTs > 0.0);
    CHECK(probe.lastTargetTs > probe.lastTs);
    double dt120 = probe.lastTargetTs - probe.lastTs;
    CHECK(dt120 > 0.004 && dt120 < 0.015);

    // Switching to 20Hz paced updates timer period to ~50ms
    dl.preferredFrameRateRange = CAFrameRateRangeMake(20, 20, 20);
    int before20 = probe.ticks;
    pump_until(^BOOL { return probe.ticks > before20; }, 5.0);
    CHECK(probe.ticks > before20);
    double dt20 = probe.lastTargetTs - probe.lastTs;
    CHECK(dt20 > 0.04 && dt20 < 0.06);

    // Reverting to CAFrameRateRangeDefault restores screen refresh cadence
    dl.preferredFrameRateRange = CAFrameRateRangeDefault;
    int beforeDef = probe.ticks;
    pump_until(^BOOL { return probe.ticks > beforeDef; }, 5.0);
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
    pump_until(^BOOL { return probe.ticks >= pausedCount + 1; }, 5.0);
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
    [v0 requestFrame];
    CHECK(viewDl.isPaused == NO);
    pump_until(^BOOL { return frames_drawn > framesBefore; }, 5.0);
    CHECK(frames_drawn > framesBefore);
    CHECK(viewDl.isPaused == YES);
    [viewDl invalidate];
    v0.link = savedLink;
  }
  CHECK(weakProbe == nil);
}

static int nav_ptr_events;
static int nav_ptr_move_count;
static int nav_ptr_leave_count;
static int nav_ptr_last_kind;
static int nav_ptr_last_wid;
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
  nav_ptr_last_wid = win_active;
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
  CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.05, false);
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

  // 13. Multi-window async sync (mb_app_sync_canvas_hover on secondary window wid=2) routes through
  //     real win_pointer -> IN_EVENT_WINDOW -> event_wid() to wid=2 even when primary window wid=0
  //     is active/key, leaving wid=0 hover untouched.
  mb_pointer_fn saved_app_ptr = app_cb.pointer;
  NSRect r2 = NSMakeRect(0, 0, 320, 240);
  NSWindow *w2 = [[MBWindow alloc] initWithContentRect:r2
                                             styleMask:NSWindowStyleMaskTitled | NSWindowStyleMaskClosable
                                               backing:NSBackingStoreBuffered
                                                 defer:NO];
  w2.releasedWhenClosed = NO;
  MBView *v2 = [[MBView alloc] initWithFrame:r2];
  v2.wid = 2;
  [w2.contentView addSubview:v2];
  MBWinSlot *s2 = [MBWinSlot new];
  s2.win = w2;
  s2.view = v2;
  s2.cursorKind = 3;
  win_slots[@(2)] = s2;
  CHECK(win_slots.count >= 2);

  mb_cb.pointer = win_pointer;
  app_cb.pointer = nav_test_pointer_cb;
  win_use(0);
  [w0 makeKeyAndOrderFront:nil];
  s0.cursorKind = 1;
  v0.canvasHovered = YES;
  v2.canvasHovered = YES;
  v2.hoverSyncPending = NO;
  nav_ptr_last_wid = -1;
  test_views_pass_through_override = 1;
  mb_app_sync_canvas_hover(2);
  CHECK(v2.hoverSyncPending == YES);
  CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.05, false);
  CHECK(v2.hoverSyncPending == NO);
  CHECK(v2.canvasHovered == NO);
  CHECK(v0.canvasHovered == YES);
  CHECK(nav_ptr_leave_count == 9);
  CHECK(nav_ptr_last_kind == 7);
  CHECK(nav_ptr_last_wid == 2);
  CHECK(s2.cursorKind == 0);
  CHECK(s0.cursorKind == 1);
  [win_slots removeObjectForKey:@(2)];
  [w2 close];
  app_cb.pointer = saved_app_ptr;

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
  check_secondary_full_screen(@"\"panel\":true", NSStatusWindowLevel, NSWindowCollectionBehaviorFullScreenAuxiliary);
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
  if ([phase hasPrefix:@"--role-read"]) {
    NSSize expected = [phase isEqualToString:@"--role-read"] ? NSMakeSize(540, 390) : NSMakeSize(560, 400);
    CHECK([probe setFrameUsingName:name]);
    NSLog(@"%@ AppKit read %@, expected %@", phase, NSStringFromSize(probe.frame.size), NSStringFromSize(expected));
    CHECK(NSEqualSizes(probe.frame.size, expected));
    int wid = win_open(spec);
    CHECK(wid > 0 && NSEqualSizes(win_slots[@(wid)].win.frame.size, probe.frame.size));
    return failed;
  }

  if ([phase isEqualToString:@"--role-exit"]) {
    MBWinSlot *olderSlot = win_slots[@(win_open(spec))];
    NSWindow *older = olderSlot.win;
    CHECK(NSEqualSizes(older.frame.size, NSMakeSize(540, 390)));
    NSWindow *latest = win_slots[@(win_open(spec))].win;
    [latest setContentSize:NSMakeSize(560, 400)];
    [older setContentSize:NSMakeSize(490, 330)];
    // Even if visited first during quit, the older slot must leave the preference alone.
    role_keep(olderSlot, YES);
    CHECK([probe setFrameUsingName:name] && NSEqualSizes(probe.frame.size, NSMakeSize(540, 390)));
    if (failed) return 1;
    mb_host_exit(0);
    return 1;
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
  NSWindow *newest = win_slots[@(win_open(spec))].win;
  [newest setContentSize:NSMakeSize(540, 390)];
  [last setContentSize:NSMakeSize(480, 350)];
  role_keep(win_slots[@(e)], YES);
  CHECK([probe setFrameUsingName:name] && NSEqualSizes(probe.frame.size, NSMakeSize(530, 380)));
  // Simulate a full-screen transition with an intermediate allocation before application termination.
  full_screen_will_enter(newest);
  [newest setContentSize:NSMakeSize(750, 550)];
  if (failed) return 1;
  dispatch_async(dispatch_get_main_queue(), ^{ [NSApp terminate:nil]; });
  [NSApp run];
  return 1;
}

static void test_role_sizes(const char *executable) {
  NSString *role = NSUUID.UUID.UUIDString;
  for (NSString *phase in @[ @"--role-save", @"--role-read", @"--role-exit", @"--role-read-exit" ]) {
    NSTask *task = [NSTask new];
    task.executableURL = [NSURL fileURLWithPath:@(executable)];
    task.arguments = @[ phase, role ];
    CHECK([task launchAndReturnError:NULL]);
    [task waitUntilExit];
    CHECK(task.terminationStatus == 0);
    if (task.terminationStatus) break;
  }
  [NSWindow removeFrameUsingName:[@"MBWindow_" stringByAppendingString:role]];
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
  CHECK(!mb_host_clipboard_files_prepare(paths.bytes));
  CHECK(!mb_host_clipboard_files_prepare(dir.UTF8String));
  CHECK(pb.changeCount == generation);
  CHECK([fm removeItemAtPath:dir error:nil]);
  [pb releaseGlobally];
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
  win_slots[@11] = s1;

  NSMenuItem *copyItem = [[NSMenuItem alloc] initWithTitle:@"Copy" action:@selector(copy:) keyEquivalent:@"c"];
  NSMenuItem *pasteItem = [[NSMenuItem alloc] initWithTitle:@"Paste" action:@selector(paste:) keyEquivalent:@"v"];

  CHECK(s1.editCan == -1);
  CHECK([v1 validateMenuItem:copyItem] == YES);

  win_use(11);
  mb_host_edit_can(2);
  win_use(0);
  mb_host_edit_can(4);

  CHECK(s0.editCan == 4 && s1.editCan == 2);
  CHECK([v0 validateMenuItem:copyItem] == NO && [v0 validateMenuItem:pasteItem] == YES);
  CHECK([v1 validateMenuItem:copyItem] == YES && [v1 validateMenuItem:pasteItem] == NO);

  // 2. full_screen_did_exit restores desiredLevel when not hideAfterFullScreenExit.
  s1.desiredLevel = 1;  // floating
  s1.levelRequested = YES;
  s1.hideAfterFullScreenExit = NO;
  w1.level = NSNormalWindowLevel;
  full_screen_did_exit(w1);
  CHECK(w1.level == NSFloatingWindowLevel);

  [win_slots removeObjectForKey:@11];
  s0.editCan = saved_can0;
  win_use(saved_active);
}

int main(int argc, char **argv) {
  setvbuf(stdout, NULL, _IONBF, 0);
  install_crash_handlers();
  @autoreleasepool {
    test_clip_files();
    if (argc == 2 && !strcmp(argv[1], "--clipboard-files-only")) return failed;
    crash_stage = 1;
    [NSApplication sharedApplication];
    // Wire both mb_cb.frame and app_cb.key: when >0.25s elapses between requestFrame calls on a
    // visible secondary window (mac_app.m:562 wedged-display-link recovery) or on drawWithWindow,
    // mac_app.m invokes mb_cb.frame synchronously. Leaving mb_cb.frame NULL caused intermittent
    // SIGSEGV under headless CI load.
    mb_cb.frame = dummy_frame;
    mb_cb.key = dummy_key;
    app_cb.key = dummy_key;
    // Set up primary slot 0 so win_open / win_use / win_slots operate identically to a live run.
    win_slots = [NSMutableDictionary new];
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
    win_slots[@0] = s0;

    if (argc == 3 && !strncmp(argv[1], "--role-", 7))
      return role_child(@(argv[1]), @(argv[2]));

    // 1. G1a: menu_setup with role="tray", macos=true, left="event" works even BEFORE app_delegate was created.
    crash_stage = 2;
    CHECK(app_delegate == nil);
    NSString *trayEventJson =
        @"[{\"role\":\"tray\",\"macos\":true,\"left\":\"event\",\"title\":\"T\",\"items\":["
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

    // Re-calling menu_setup with only item.enabled changed reuses tray_item without re-attaching tray_item.menu.
    NSStatusItem *sameItem = tray_item;
    NSString *trayEventDisabledJson =
        @"[{\"role\":\"tray\",\"macos\":true,\"left\":\"event\",\"title\":\"T\",\"items\":["
         "{\"title\":\"Open\",\"action\":\"open\",\"enabled\":false},"
         "{\"title\":\"Quit\",\"role\":\"quit\"}"
         "]}]";
    mb_host_menu_setup(mb_string_from_ns(trayEventDisabledJson));
    CHECK(tray_item == sameItem);
    CHECK(tray_item.menu == nil);
    CHECK(made_tray_items.count == 2 && made_tray_items[0].enabled == NO);

    // Invoking trayClicked: posts {"tray_activate":{...}} on system_channel with valid top-left coords and scale > 0.
    drain_system_posts();
    [app_delegate trayClicked:tray_item.button];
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

    // Switching back to default tray (no "left": "event") rebinds tray_item.menu and clears button target/action.
    NSString *trayDefaultJson =
        @"[{\"role\":\"tray\",\"macos\":true,\"title\":\"T\",\"items\":["
         "{\"title\":\"Quit\",\"role\":\"quit\"}"
         "]}]";
    mb_host_menu_setup(mb_string_from_ns(trayDefaultJson));
    CHECK(tray_left_event == NO);
    CHECK(tray_item.menu == made_tray_menu);
    CHECK(tray_item.button.target == nil && tray_item.button.action == NULL);

    // Removing tray cleans up tray_item and resets tray_left_event.
    mb_host_menu_setup(mb_string_from_ns(@"[]"));
    CHECK(tray_item == nil && tray_left_event == NO);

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
    CHECK(ps.win.opaque == NO);
    CHECK(ps.win.hasShadow == NO);
    CHECK(render_clear_calls >= 1 && render_clear_last_wid == wid && render_clear_last_on == 1);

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

    // 5. G1c: NSWindowDidResignKeyNotification unconditionally emits {"window_blur": wid} without closing/hiding.
    drain_system_posts();
    [[NSNotificationCenter defaultCenter] postNotificationName:NSWindowDidResignKeyNotification object:panelPtr];
    posts = drain_system_posts();
    CHECK(posts.count == 1);
    CHECK(posts.count && [posts[0][@"window_blur"] intValue] == wid);
    CHECK(win_slots[@(wid)].win == panelPtr);
    CHECK(ps.hiddenByApp == NO);
    CHECK(render_forget_calls == 0);

    // Clean up panel window cleanly (prevent bare-run win_closed exit(0) before our final CHECK summary).
    crash_stage = 5;
    setenv("MBUI_WINDOW", "1", 1);
    [panelPtr close];
    unsetenv("MBUI_WINDOW");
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
      // Bounded poll (up to 2s) so slow headless CI runners never flake on a fixed 20ms sleep.
      for (int i = 0; i < 200 && fw.toggleFullScreenCalls == 0; i++) {
        [[NSRunLoop mainRunLoop] runUntilDate:[NSDate dateWithTimeIntervalSinceNow:0.01]];
      }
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
      win_slots[@2] = s2;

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
      [win_slots removeObjectForKey:@2];
      fw.mockFullScreen = NO;
      [[NSNotificationCenter defaultCenter] postNotificationName:NSWindowDidExitFullScreenNotification object:fw];
      CHECK(fw.closeCalls == 1);
      CHECK(fw.orderOutCalls == 0);

      // 6j. Secondary window (wid > 0): window_set_visible(wid, 0) in fullscreen defers orderOut: until DidExit;
      // window_set_visible(wid, 1) mid-exit cancels pending hide; DidFailToExit restores hiddenByApp=NO & view visibility.
      win_slots[@2] = s2;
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
      [win_slots removeObjectForKey:@2];
      fw.delegate = nil;
      s0.win = w0;
      fake_in_bundle = NO;
    }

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

      mb_host_set_outside(NULL);
      crash_stage = 8;
      test_multiwindow_phase2a(v0, s0);
      test_fallback_display_link(v0);
      test_mac_native_view_canvas_leave(v0, s0);
      test_secondary_full_screen_behavior();
      test_role_sizes(argv[0]);
      test_mac_edit_can_and_fullscreen_level_restore(v0, s0);
    }
  }
  crash_stage = 7;
  if (failed) return 1;
  printf("mac_tray_panel_test: ok\n");
  return 0;
}
