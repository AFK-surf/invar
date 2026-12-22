// packages/host/native/mac_app.m standalone CADisplayLink watchdog unit tests:
//   1. Standalone visible window (embed_mode = NO) calls requestFrame once with a fake link
//      that never ticks -> watchdog (overridden to 40ms) rebinds links and draws the frame;
//      multi-frame animations (spring tail) keep re-arming until quiescent; secondary windows
//      (wid > 0), the rebind_all_links() early-return path (link == nil), and sibling windows
//      rebound by another window's watchdog all recover cleanly.
//   2. Normal real tick (present_busy = 0) completing before timeout clears linkAskedAt and
//      triggers zero extra rebinds or draws; a tick deferred by present_busy refreshes linkAskedAt
//      without dropping the watchdog, and recovers once present_busy clears.
//   3. wake_view_link pre-populating linkAskedAt before requestFrame still arms the watchdog.
//   4. Hidden, occluded, or display-sleep windows (and embed_mode = YES) never trigger the
//      standalone rebind watchdog.
//   5. Closed window or stale view replaced in win_slots fires safely with zero crash, zero
//      rebind, and zero draw.
//   6. Watchdog defers while in_app_frame or present_now_depth is active and heals once cleared.
//
//   cc -Wall -Werror -Wno-deprecated-declarations -mmacosx-version-min=13.0 -fobjc-arc \
//     -Ipackages/host/compat -Ipackages/host/native packages/host/tests/mac_link_watchdog_test.m \
//     -framework Cocoa -framework QuartzCore -framework Metal -framework UserNotifications \
//     -framework Security -o target/mac_link_watchdog_test && target/mac_link_watchdog_test
#import <Cocoa/Cocoa.h>
#import <QuartzCore/QuartzCore.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define MB_MAC_STANDALONE_LINK_WATCHDOG_MS 40

static int g_links_created;
static int g_links_invalidated;

@interface MBWatchdogFakeLink : NSObject
@property(getter=isPaused) BOOL paused;
@property(nonatomic) CFTimeInterval timestamp;
@property(nonatomic) CFTimeInterval targetTimestamp;
@property CAFrameRateRange preferredFrameRateRange;
- (void)addToRunLoop:(NSRunLoop *)runloop forMode:(NSRunLoopMode)mode;
- (void)invalidate;
@end

@implementation MBWatchdogFakeLink
- (void)addToRunLoop:(NSRunLoop *)runloop forMode:(NSRunLoopMode)mode {
  (void)runloop;
  (void)mode;
}
- (void)invalidate {
  g_links_invalidated++;
}
@end

static id mb_watchdog_make_fake_link(NSView *view, id target, SEL sel) {
  (void)view;
  (void)target;
  (void)sel;
  g_links_created++;
  return [MBWatchdogFakeLink new];
}

#define MB_MAKE_DISPLAY_LINK(view, target, sel) ((id<MBDisplayLink>)mb_watchdog_make_fake_link((view), (target), (sel)))

#include "mac_app.m"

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
void mb_render_forget(int wid) { (void)wid; }
void mb_render_set_size(double w, double h, double scale) { (void)w, (void)h, (void)scale; }
void mb_render_present(const float *inst, int32_t count, double r, double g, double b) {
  (void)inst, (void)count, (void)r, (void)g, (void)b;
}
void mb_render_skip_hidden(void) {}
int mb_render_present_frame(const float *inst, int32_t count, double r, double g, double b, uint64_t receipt,
                            int spin_changed) {
  (void)inst, (void)count, (void)r, (void)g, (void)b, (void)receipt, (void)spin_changed;
  return 1;
}
void mb_render_set_presented_hook(mb_render_presented_fn fn) { (void)fn; }
void mb_render_set_retry_hook(void (*fn)(int wid)) { (void)fn; }
int32_t mb_render_spin_pixels(const float *inst, int32_t count, int32_t pw, int32_t ph, double scale, uint8_t *bgra) {
  (void)inst, (void)count, (void)pw, (void)ph, (void)scale, (void)bgra;
  return 0;
}
uint64_t mb_render_spin_atlas_epoch(void) { return 0; }
int32_t mb_render_spin_ready(const float *inst, int32_t count) {
  (void)inst, (void)count;
  return 1;
}
void mb_render_trim(void) {}
void mb_render_trim_window(void) {}
int mb_render_gpu_unhealthy(void) { return 0; }
void mb_render_set_clear(int wid, int on) { (void)wid, (void)on; }
int mb_render_set_window_screen_p3(int wid, int screen_p3) { (void)wid, (void)screen_p3; return 0; }
int32_t mb_host_surface_gamut(void) { return 0; }
void mb_render_set_bands(double top, double bottom, uint32_t ground) { (void)top, (void)bottom, (void)ground; }
static int g_present_busy;
int mb_render_adaptive_settling_of(int wid) { (void)wid; return 0; }
int mb_render_present_busy_of(int wid) { (void)wid; return g_present_busy; }
int mb_render_adaptive_step(int wid) { (void)wid; return 0; }
void mb_render_frame_motion(int wid, double period_s, double top_hz, int follows, int paced, int fallback) {
  (void)wid, (void)period_s, (void)top_hz, (void)follows, (void)paced, (void)fallback;
}
void mb_render_frame_target(int wid, double target_s) { (void)wid, (void)target_s; }
void mb_render_said_windows(int windows, int screens) { (void)windows, (void)screens; }
int mb_render_snapshot(const char *path) { (void)path; return 1; }
int32_t mb_host_layer_supported(void) { return 0; }
int32_t mb_render_layer_upload_bgra(int32_t layer_id, int32_t phys_w, int32_t phys_h, const uint8_t *bgra,
                                    int32_t row_bytes) {
  (void)layer_id, (void)phys_w, (void)phys_h, (void)bgra, (void)row_bytes;
  return 0;
}
BOOL mb_render_capture_surface(int32_t layer, IOSurfaceRef surface, int w, int h, BOOL mips, void (^done)(BOOL)) {
  (void)layer, (void)surface, (void)w, (void)h, (void)mips, (void)done;
  return NO;
}
void mb_render_set_layer_destroy_hook(void (*fn)(int32_t)) { (void)fn; }
void mb_text_set_scale(double scale) { (void)scale; }
void mb_text_window(mb_text_refusals *r) { (void)r; }
void mb_text_trim(void) {}
NSView *mb_views_root(CGRect frame) { return [[NSView alloc] initWithFrame:NSRectFromCGRect(frame)]; }
NSView *mb_views_root_of(int wid, CGRect frame) {
  (void)wid;
  return [[NSView alloc] initWithFrame:NSRectFromCGRect(frame)];
}
void mb_views_use(int wid) { (void)wid; }
void mb_views_forget(int wid) { (void)wid; }
int mb_views_pass_through(double x, double y) { (void)x, (void)y; return 0; }
int mb_views_point_in_page(double x, double y) { (void)x, (void)y; return 0; }
int mb_views_page_tracking(id ta) { (void)ta; return 0; }
int mb_views_owns_view(id view) { (void)view; return 0; }
void mb_views_sync_hover(double x, double y, id event) { (void)x, (void)y, (void)event; }
void mb_views_clear_hover(id event) { (void)event; }
void mb_views_note_input(int wid, id event) { (void)wid, (void)event; }
void mb_views_set_window_visible(int wid, int visible) { (void)wid, (void)visible; }
void mb_views_set_app_hidden(int hidden) { (void)hidden; }
const char *mb_views_touch_at(double x, double y, double *slop) { (void)x, (void)y, (void)slop; return NULL; }
void mb_views_snap_all(void) {}
int mb_views_snapping(void) { return 0; }
int mb_views_count(void) { return 0; }

@interface MBWatchdogFakeWindow : NSWindow
@property(nonatomic) BOOL fakeVisible;
@property(nonatomic) BOOL fakeMini;
@property(nonatomic) NSWindowOcclusionState fakeOcc;
@end

@implementation MBWatchdogFakeWindow
- (BOOL)isVisible {
  return self.fakeVisible;
}
- (BOOL)isMiniaturized {
  return self.fakeMini;
}
- (NSWindowOcclusionState)occlusionState {
  return self.fakeOcc;
}
@end

static int g_failed;
#define CHECK(c)                                                      \
  do {                                                                \
    if (!(c)) {                                                       \
      fprintf(stderr, "%s:%d: failed: %s\n", __FILE__, __LINE__, #c); \
      g_failed = 1;                                                   \
    }                                                                 \
  } while (0)

static int g_frame_calls;
static int g_last_frame_wid;
static int g_frame_count_by_wid[8];
static int g_request_more_until;

static void watchdog_frame_cb(int32_t wid, double w, double h, double s, double t) {
  (void)w, (void)h, (void)s, (void)t;
  g_frame_calls++;
  g_last_frame_wid = wid;
  if (wid >= 0 && wid < 8) g_frame_count_by_wid[wid]++;
  if (g_frame_calls < g_request_more_until) {
    mb_host_request_frame();
  }
}

static void pump_main_until(double max_s, BOOL (^cond)(void)) {
  CFTimeInterval deadline = CACurrentMediaTime() + max_s;
  while (!cond() && CACurrentMediaTime() < deadline) {
    [[NSRunLoop mainRunLoop] runMode:NSDefaultRunLoopMode
                          beforeDate:[NSDate dateWithTimeIntervalSinceNow:0.005]];
  }
}

static void drain_watchdog_window(void) {
  __block BOOL sentinel_done = NO;
  dispatch_after(dispatch_time(DISPATCH_TIME_NOW,
                               (int64_t)(MB_MAC_STANDALONE_LINK_WATCHDOG_MS + 40) * (int64_t)NSEC_PER_MSEC),
                 dispatch_get_main_queue(), ^{
                   sentinel_done = YES;
                 });
  pump_main_until(1.0, ^BOOL { return sentinel_done; });
  CHECK(sentinel_done == YES);
}

static void reset_host_state(void) {
  win_slots = nil;
  win_slots_reset_mirror();
  the_view = nil;
  embed_mode = NO;
  settle = 0;
  asleep_at = 0;
  screens_asleep = 0;
  window_seen = 1;
  main_starting = 0;
  window_to_show = 0;
  window_shown = 1;
  window_hidden = 0;
  in_app_frame = NO;
  present_now_depth = 0;
  wake_for = -1;
  loose_wake = -1;
  mb_cb.frame = watchdog_frame_cb;
  g_links_created = 0;
  g_links_invalidated = 0;
  g_frame_calls = 0;
  g_last_frame_wid = -1;
  memset(g_frame_count_by_wid, 0, sizeof g_frame_count_by_wid);
  g_request_more_until = 0;
  g_present_busy = 0;
}

static void fire_fake_tick(MBView *v) {
  MBWatchdogFakeLink *link = (MBWatchdogFakeLink *)v.link;
  CFTimeInterval now = MB_HOST_MEDIA_TIME();
  link.timestamp = now - (1.0 / 60.0);
  link.targetTimestamp = now + (1.0 / 60.0);
  [v tick:v.link];
}

static MBWatchdogFakeWindow *make_window_view(int wid, BOOL visible, MBView **out_view) {
  MBWatchdogFakeWindow *win = [[MBWatchdogFakeWindow alloc]
      initWithContentRect:NSMakeRect(100, 100, 320, 240)
                styleMask:NSWindowStyleMaskTitled | NSWindowStyleMaskClosable
                  backing:NSBackingStoreBuffered
                    defer:NO];
  // Keep hidden during contentView assignment so viewDidMoveToWindow never arms a stray watchdog.
  win.releasedWhenClosed = NO;
  win.fakeVisible = NO;
  win.fakeMini = NO;
  win.fakeOcc = 0;
  win_making = wid;
  MBView *v = [[MBView alloc] initWithFrame:NSMakeRect(0, 0, 320, 240)];
  win_making = 0;
  v.wid = wid;
  win.contentView = v;
  v.link = (id<MBDisplayLink>)[MBWatchdogFakeLink new];
  v.wantFrame = NO;
  v.linkAskedAt = 0;
  win.fakeVisible = visible;
  win.fakeOcc = visible ? NSWindowOcclusionStateVisible : 0;
  if (out_view) *out_view = v;
  return win;
}

static void attach_slot(int wid, MBWatchdogFakeWindow *win, MBView *v) {
  MBWinSlot *slot = [MBWinSlot new];
  slot.wid = wid;
  slot.win = win;
  slot.view = v;
  win_slot_set(wid, slot);
}

static void clear_counters(void) {
  g_links_created = 0;
  g_links_invalidated = 0;
  g_frame_calls = 0;
  g_last_frame_wid = -1;
  memset(g_frame_count_by_wid, 0, sizeof g_frame_count_by_wid);
}

static void test_primary_no_slots_recovers(void) {
  reset_host_state();
  MBView *v = nil;
  MBWatchdogFakeWindow *win = make_window_view(0, YES, &v);
  the_view = v;
  clear_counters();

  [v requestFrame];
  CHECK(v.wantFrame == YES);
  CHECK(v.linkAskedAt > 0);
  pump_main_until(1.0, ^BOOL { return g_frame_calls >= 1; });

  CHECK(g_links_created == 1);
  CHECK(g_frame_calls == 1);
  CHECK(g_last_frame_wid == 0);
  CHECK(v.wantFrame == NO);
  CHECK(v.linkAskedAt == 0);

  // Quiescent after recovery: no extra rebind or draw.
  int links_after = g_links_created;
  drain_watchdog_window();
  CHECK(g_links_created == links_after);
  CHECK(g_frame_calls == 1);
  (void)win;
}

static void test_spring_tail_converges(void) {
  reset_host_state();
  MBView *v = nil;
  MBWatchdogFakeWindow *win = make_window_view(0, YES, &v);
  the_view = v;
  attach_slot(0, win, v);
  clear_counters();
  g_request_more_until = 3;

  [v requestFrame];
  pump_main_until(1.5, ^BOOL { return g_frame_calls >= 3; });

  CHECK(g_frame_calls == 3);
  CHECK(g_links_created == 3);
  CHECK(v.wantFrame == NO);
  CHECK(v.linkAskedAt == 0);

  drain_watchdog_window();
  CHECK(g_frame_calls == 3);
  CHECK(g_links_created == 3);
  (void)win;
}

static void test_secondary_window_recovers(void) {
  reset_host_state();
  MBView *v0 = nil, *v1 = nil;
  MBWatchdogFakeWindow *win0 = make_window_view(0, NO, &v0);
  MBWatchdogFakeWindow *win1 = make_window_view(1, YES, &v1);
  the_view = v0;
  attach_slot(0, win0, v0);
  attach_slot(1, win1, v1);
  clear_counters();

  [v1 requestFrame];
  pump_main_until(1.0, ^BOOL { return g_frame_calls >= 1; });

  CHECK(g_frame_calls == 1);
  CHECK(g_last_frame_wid == 1);
  CHECK(g_links_created >= 1);
  CHECK(v1.wantFrame == NO);
  CHECK(v1.linkAskedAt == 0);
  (void)win0;
  (void)win1;
}

static void test_rebind_path_arms_watchdog(void) {
  reset_host_state();
  MBView *v = nil;
  MBWatchdogFakeWindow *win = make_window_view(0, YES, &v);
  the_view = v;
  attach_slot(0, win, v);
  clear_counters();

  // Force requestFrame down the (!self.link && self.window) -> rebind_all_links() early return.
  v.link = nil;
  [v requestFrame];
  CHECK(g_links_created == 1);
  CHECK(v.wantFrame == YES);
  CHECK(v.linkAskedAt > 0);
  pump_main_until(1.0, ^BOOL { return g_frame_calls >= 1; });

  if (g_frame_calls != 1) {
    fprintf(stderr, "diag rebind: links=%d frames=%d want=%d asked=%.6f shown=%d\n",
            g_links_created, g_frame_calls, (int)v.wantFrame, v.linkAskedAt, (int)view_window_shown(v));
  }
  CHECK(g_links_created == 2);
  CHECK(g_frame_calls == 1);
  CHECK(v.wantFrame == NO);
  CHECK(v.linkAskedAt == 0);
  (void)win;
}

static void test_sibling_watchdog_survives_rebind(void) {
  reset_host_state();
  MBView *v0 = nil, *v1 = nil;
  MBWatchdogFakeWindow *win0 = make_window_view(0, YES, &v0);
  MBWatchdogFakeWindow *win1 = make_window_view(1, YES, &v1);
  the_view = v0;
  attach_slot(0, win0, v0);
  attach_slot(1, win1, v1);
  clear_counters();

  [v0 requestFrame];
  [v1 requestFrame];
  pump_main_until(1.5, ^BOOL { return g_frame_count_by_wid[0] >= 1 && g_frame_count_by_wid[1] >= 1; });

  CHECK(g_frame_count_by_wid[0] == 1);
  CHECK(g_frame_count_by_wid[1] == 1);
  CHECK(v0.wantFrame == NO);
  CHECK(v1.wantFrame == NO);
  drain_watchdog_window();
  CHECK(g_frame_count_by_wid[0] == 1);
  CHECK(g_frame_count_by_wid[1] == 1);
  (void)win0;
  (void)win1;
}

static void test_normal_tick_no_false_trigger(void) {
  reset_host_state();
  MBView *v = nil;
  MBWatchdogFakeWindow *win = make_window_view(0, YES, &v);
  the_view = v;
  attach_slot(0, win, v);
  clear_counters();

  [v requestFrame];
  // Simulate a normal display-link tick completing before the 40ms watchdog fires.
  fire_fake_tick(v);
  CHECK(v.wantFrame == NO);
  CHECK(v.linkAskedAt == 0);
  CHECK(v.link.paused == YES);
  CHECK(g_frame_calls == 1);
  CHECK(g_links_created == 0);

  drain_watchdog_window();
  CHECK(g_frame_calls == 1);
  CHECK(g_links_created == 0);
  (void)win;
}

static void test_present_busy_tick_recovers(void) {
  reset_host_state();
  MBView *v = nil;
  MBWatchdogFakeWindow *win = make_window_view(0, YES, &v);
  the_view = v;
  attach_slot(0, win, v);
  clear_counters();

  g_present_busy = 1;
  [v requestFrame];
  CFTimeInterval asked_before = v.linkAskedAt;
  CHECK(asked_before > 0);
  // Advance monotonic time strictly past asked_before without running the main-queue watchdog yet.
  usleep(5000);
  fire_fake_tick(v);
  CHECK(g_frame_calls == 0);
  CHECK(v.wantFrame == YES);
  CHECK(v.linkAskedAt > asked_before);

  // Stop sending ticks and clear present_busy: the watchdog must still fire once and heal.
  g_present_busy = 0;
  pump_main_until(1.0, ^BOOL { return g_frame_calls >= 1; });
  CHECK(g_links_created == 1);
  CHECK(g_frame_calls == 1);
  CHECK(v.wantFrame == NO);
  CHECK(v.linkAskedAt == 0);

  drain_watchdog_window();
  CHECK(g_links_created == 1);
  CHECK(g_frame_calls == 1);
  (void)win;
}

static void test_wake_consumed_present_busy_recovers(void) {
  reset_host_state();
  MBView *v = nil;
  MBWatchdogFakeWindow *win = make_window_view(0, YES, &v);
  the_view = v;
  attach_slot(0, win, v);
  clear_counters();

  // Paced animation tail: previous frame cleared linkAskedAt and kept the link running.
  v.link.paused = NO;
  v.wantFrame = NO;
  v.linkAskedAt = 0;
  v.pacedHz = 30.0;
  double due = MB_HOST_MEDIA_TIME() * 1000.0;
  wake_for = due;
  v.wakeFor = due;

  g_present_busy = 1;
  fire_fake_tick(v);
  CHECK(wake_for < 0);
  CHECK(v.wantFrame == YES);
  CHECK(g_frame_calls == 0);
  CHECK(v.linkAskedAt > 0);
  CHECK(v.standaloneWatchdogArmed == YES);

  // Clear present_busy with no new tick or input: watchdog must draw once and stay quiescent.
  g_present_busy = 0;
  pump_main_until(1.0, ^BOOL { return g_frame_calls >= 1; });
  CHECK(g_links_created == 1);
  CHECK(g_frame_calls == 1);
  CHECK(v.wantFrame == NO);
  CHECK(v.linkAskedAt == 0);

  drain_watchdog_window();
  CHECK(g_links_created == 1);
  CHECK(g_frame_calls == 1);
  (void)win;
}

static void test_wake_prefill_then_request_recovers(void) {
  reset_host_state();
  MBView *v = nil;
  MBWatchdogFakeWindow *win = make_window_view(0, YES, &v);
  the_view = v;
  attach_slot(0, win, v);
  clear_counters();

  // Visible idle window: wake_view_link pre-populates linkAskedAt before requestFrame.
  wake_view_link(v);
  CHECK(v.wantFrame == NO);
  CHECK(v.linkAskedAt > 0);

  [v requestFrame];
  CHECK(v.wantFrame == YES);
  pump_main_until(1.0, ^BOOL { return g_frame_calls >= 1; });
  CHECK(g_links_created == 1);
  CHECK(g_frame_calls == 1);
  CHECK(v.wantFrame == NO);
  CHECK(v.linkAskedAt == 0);

  drain_watchdog_window();
  CHECK(g_links_created == 1);
  CHECK(g_frame_calls == 1);
  (void)win;
}

static void test_hidden_occluded_sleep_no_trigger(void) {
  // Hidden after arming
  reset_host_state();
  MBView *v = nil;
  MBWatchdogFakeWindow *win = make_window_view(0, YES, &v);
  the_view = v;
  attach_slot(0, win, v);
  clear_counters();
  [v requestFrame];
  win.fakeVisible = NO;
  drain_watchdog_window();
  CHECK(g_links_created == 0);
  CHECK(g_frame_calls == 0);

  // Occluded after arming
  reset_host_state();
  v = nil;
  win = make_window_view(0, YES, &v);
  the_view = v;
  attach_slot(0, win, v);
  clear_counters();
  [v requestFrame];
  win.fakeOcc = 0;
  drain_watchdog_window();
  CHECK(g_links_created == 0);
  CHECK(g_frame_calls == 0);

  // Display sleep after arming
  reset_host_state();
  v = nil;
  win = make_window_view(0, YES, &v);
  the_view = v;
  attach_slot(0, win, v);
  clear_counters();
  [v requestFrame];
  screens_asleep = 1;
  drain_watchdog_window();
  CHECK(g_links_created == 0);
  CHECK(g_frame_calls == 0);

  // Initially hidden when requestFrame is called
  reset_host_state();
  v = nil;
  win = make_window_view(0, NO, &v);
  the_view = v;
  attach_slot(0, win, v);
  clear_counters();
  [v requestFrame];
  drain_watchdog_window();
  CHECK(g_links_created == 0);
  CHECK(g_frame_calls == 0);

  // embed_mode = YES keeps the standalone rebind watchdog disarmed (embed's 100ms timer never rebinds).
  reset_host_state();
  v = nil;
  win = make_window_view(1, YES, &v);
  the_view = v;
  attach_slot(1, win, v);
  clear_counters();
  embed_mode = YES;
  [v requestFrame];
  drain_watchdog_window();
  CHECK(g_links_created == 0);
  v.linkAskedAt = 0;
}

static void test_closed_and_replaced_view_safe(void) {
  // Closed/removed slot
  reset_host_state();
  MBView *v = nil;
  MBWatchdogFakeWindow *win = make_window_view(1, YES, &v);
  attach_slot(1, win, v);
  clear_counters();
  [v requestFrame];
  win_slot_remove(1);
  win.contentView = nil;
  [win close];
  drain_watchdog_window();
  CHECK(g_links_created == 0);
  CHECK(g_frame_calls == 0);

  // Replaced view in win_slots while old view still holds its window
  reset_host_state();
  MBView *v_old = nil, *v_new = nil;
  MBWatchdogFakeWindow *win_old = make_window_view(1, YES, &v_old);
  MBWatchdogFakeWindow *win_new = make_window_view(1, YES, &v_new);
  attach_slot(1, win_old, v_old);
  clear_counters();
  [v_old requestFrame];
  attach_slot(1, win_new, v_new);
  drain_watchdog_window();
  CHECK(g_links_created == 0);
  CHECK(g_frame_calls == 0);
  (void)win_old;
  (void)win_new;
}

static void test_frame_and_present_guards(void) {
  reset_host_state();
  MBView *v = nil;
  MBWatchdogFakeWindow *win = make_window_view(0, YES, &v);
  the_view = v;
  attach_slot(0, win, v);
  clear_counters();
  [v requestFrame];
  in_app_frame = YES;
  drain_watchdog_window();
  CHECK(g_links_created == 0);
  CHECK(g_frame_calls == 0);
  in_app_frame = NO;
  // Deferred watchdog must still recover once in_app_frame clears with no new input.
  pump_main_until(1.0, ^BOOL { return g_frame_calls >= 1; });
  CHECK(g_links_created == 1);
  CHECK(g_frame_calls == 1);
  CHECK(v.wantFrame == NO);
  CHECK(v.linkAskedAt == 0);

  reset_host_state();
  v = nil;
  win = make_window_view(0, YES, &v);
  the_view = v;
  attach_slot(0, win, v);
  clear_counters();
  [v requestFrame];
  present_now_depth = 1;
  drain_watchdog_window();
  CHECK(g_links_created == 0);
  CHECK(g_frame_calls == 0);
  present_now_depth = 0;
  // Deferred watchdog must still recover once present_now_depth clears with no new input.
  pump_main_until(1.0, ^BOOL { return g_frame_calls >= 1; });
  CHECK(g_links_created == 1);
  CHECK(g_frame_calls == 1);
  CHECK(v.wantFrame == NO);
  CHECK(v.linkAskedAt == 0);
  (void)win;
}

int main(void) {
  @autoreleasepool {
    [NSApplication sharedApplication];
    [NSApp setActivationPolicy:NSApplicationActivationPolicyProhibited];
    test_primary_no_slots_recovers();
    test_spring_tail_converges();
    test_secondary_window_recovers();
    test_rebind_path_arms_watchdog();
    test_sibling_watchdog_survives_rebind();
    test_normal_tick_no_false_trigger();
    test_present_busy_tick_recovers();
    test_wake_consumed_present_busy_recovers();
    test_wake_prefill_then_request_recovers();
    test_hidden_occluded_sleep_no_trigger();
    test_closed_and_replaced_view_safe();
    test_frame_and_present_guards();
  }
  if (g_failed) {
    fprintf(stderr, "mac_link_watchdog_test: FAILED\n");
    return 1;
  }
  printf("mac_link_watchdog_test: OK\n");
  return 0;
}
