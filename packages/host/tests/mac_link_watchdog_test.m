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
//   7. Embedded surfaces in windows just shown: the window server's word that they are seen, however late, draws one
//      frame of each and never tells the app it was hidden; no word in time, or a word that they are covered, does.
//   8. A window's failed frame, as the renderer asks it again: that window's alone, the others drawing none; none of a
//      window closed since, nor of the one given its place; one hidden meanwhile draws it once, as it is seen.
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
// (as the host has it, but where a test waits it out)
static double occ_word_s = 1.0;
#define MB_EMBED_OCC_WORD occ_word_s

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

static CFTimeInterval g_clock_ahead;
#define MB_HOST_MEDIA_TIME() (CACurrentMediaTime() + g_clock_ahead)

#include "mac_app.m"

#include "mac_app_stubs.h"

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

static int g_states[16], g_state_n;
static void embed_state_cb(int32_t s) {
  if (g_state_n < 16) g_states[g_state_n] = s;
  g_state_n++;
  if (s & 1) mb_host_request_frame();  // (as ui does: app_state_taken)
}

static void drain_main(void) {
  __block BOOL done = NO;
  dispatch_async(dispatch_get_main_queue(), ^{ done = YES; });
  pump_main_until(1.0, ^BOOL { return done; });
  CHECK(done);
}

// (each link's tick, the frame asked of it drawn: at any moment the display may give it)
static void tick_embeds(void) {
  for (int k = 1; k <= 2; k++) {
    MBView *v = win_slot_of(k).view;
    if (v.link && !v.link.paused) fire_fake_tick(v);
  }
}

static MBWatchdogFakeWindow *embed_window(void) {
  MBWatchdogFakeWindow *w = [[MBWatchdogFakeWindow alloc] initWithContentRect:NSMakeRect(100, 100, 320, 240)
                                                                    styleMask:NSWindowStyleMaskTitled
                                                                      backing:NSBackingStoreBuffered
                                                                        defer:NO];
  w.releasedWhenClosed = NO;
  w.fakeVisible = YES;  // (ordered in; its occlusion, 0, not said yet)
  return w;
}

static void server_says(MBWatchdogFakeWindow *w, BOOL seen) {
  w.fakeOcc = seen ? NSWindowOcclusionStateVisible : 0;
  [NSNotificationCenter.defaultCenter postNotificationName:NSWindowDidChangeOcclusionStateNotification object:w];
}

static void begin_embeds(MBWatchdogFakeWindow *__strong win[2]) {
  reset_host_state();
  told_state = -1;
  told_windows = UINT64_MAX;
  g_state_n = 0;
  mb_host_set_app_state(embed_state_cb);
  mb_embed_start(watchdog_frame_cb, NULL, NULL, NULL, NULL);
  mb_cb.frame = watchdog_frame_cb;
  for (int i = 0; i < 2; i++) {
    win[i] = embed_window();
    CHECK(mb_embed_attach((__bridge void *)win[i].contentView, 0) == i + 1);
  }
  tick_embeds();
  drain_main();
  tick_embeds();
  drain_main();
  tick_embeds();
  clear_counters();
}

static void end_embeds(void) {
  mb_embed_detach(1);
  mb_embed_detach(2);
  drain_main();
  mb_host_set_app_state(NULL);
  g_clock_ahead = 0;
  reset_host_state();
}

static void test_embed_window_servers_word(void) {
  MBWatchdogFakeWindow *win[2];
  // Seen, each window told of apart from the other, a tick at every moment one may come: one frame of each, no more
  begin_embeds(win);
  for (int i = 0; i < 2; i++) {
    server_says(win[i], YES);
    tick_embeds();
    drain_main();
    tick_embeds();
  }
  drain_main();
  tick_embeds();
  if (g_frame_count_by_wid[1] != 1 || g_frame_count_by_wid[2] != 1)
    fprintf(stderr, "frames once the windows are said seen: %d and %d (want 1 and 1)\n", g_frame_count_by_wid[1],
            g_frame_count_by_wid[2]);
  CHECK(g_frame_count_by_wid[1] == 1);
  CHECK(g_frame_count_by_wid[2] == 1);
  CHECK(g_state_n >= 1);
  for (int i = 0; i < g_state_n && i < 16; i++) CHECK(g_states[i] & 1);  // (never told hidden)
  // Covered, then seen again: told each time, one frame as they are seen
  server_says(win[0], NO);
  server_says(win[1], NO);
  drain_main();
  CHECK((g_states[g_state_n - 1] & 1) == 0);
  tick_embeds();
  clear_counters();
  server_says(win[0], YES);
  server_says(win[1], YES);
  tick_embeds();
  drain_main();
  tick_embeds();
  drain_main();
  tick_embeds();
  CHECK((g_states[g_state_n - 1] & 1) == 1);
  CHECK(g_frame_count_by_wid[1] == 1);
  CHECK(g_frame_count_by_wid[2] == 1);
  end_embeds();

  // No word at all (a screen locked): told hidden once it was waited for
  begin_embeds(win);
  CHECK((g_states[g_state_n - 1] & 1) == 1);
  g_clock_ahead = MB_EMBED_OCC_WORD + 0.1;
  tell_state();
  CHECK((g_states[g_state_n - 1] & 1) == 0);
  g_clock_ahead = 0;
  end_embeds();

  // (and by itself, nothing else asking)
  occ_word_s = 0.15;
  begin_embeds(win);
  pump_main_until(5.0, ^BOOL { return (g_states[g_state_n - 1] & 1) == 0; });
  CHECK((g_states[g_state_n - 1] & 1) == 0);
  end_embeds();
  occ_word_s = 1.0;

  // Said covered: told so at once, nothing waited for
  begin_embeds(win);
  server_says(win[0], NO);
  server_says(win[1], NO);
  drain_main();
  CHECK((g_states[g_state_n - 1] & 1) == 0);
  end_embeds();
}

static void tick_wanting(MBView *v) {
  if (v.wantFrame) fire_fake_tick(v);
}

static void test_retry_asks_its_window_alone(void) {
  // Two windows of an app
  reset_host_state();
  MBView *v0 = nil, *v1 = nil;
  MBWatchdogFakeWindow *win[2] = {make_window_view(0, YES, &v0), make_window_view(1, YES, &v1)};
  MBView *v[2] = {v0, v1};
  the_view = v0;
  for (int i = 0; i < 2; i++) attach_slot(i, win[i], v[i]);
  for (int i = 0; i < 2; i++) {
    clear_counters();
    retry_window(i);
    for (int k = 0; k < 2; k++) tick_wanting(v[k]);
    drain_watchdog_window();
    if (g_frame_count_by_wid[1 - i])
      fprintf(stderr, "window %d's failed frame drew %d of window %d\n", i, g_frame_count_by_wid[1 - i], 1 - i);
    CHECK(g_frame_count_by_wid[i] == 1 && g_frame_count_by_wid[1 - i] == 0);
  }
  // (glass back as the GPU is healthy again: every window's)
  clear_counters();
  mb_host_gpu_failed();
  for (int k = 0; k < 2; k++) tick_wanting(v[k]);
  drain_watchdog_window();
  CHECK(g_frame_count_by_wid[0] == 1 && g_frame_count_by_wid[1] == 1);
  // Hidden as it comes due: nothing drawn, of it or the other; drawn once as it is seen
  clear_counters();
  win[1].fakeOcc = 0;
  retry_window(1);
  drain_watchdog_window();
  CHECK(g_frame_calls == 0);
  win[1].fakeOcc = NSWindowOcclusionStateVisible;
  [v[1] requestFrame];
  tick_wanting(v[1]);
  drain_watchdog_window();
  CHECK(g_frame_count_by_wid[1] == 1 && g_frame_count_by_wid[0] == 0);
  // Closed: nobody's
  clear_counters();
  win_slot_set(1, nil);
  retry_window(1);
  drain_watchdog_window();
  CHECK(g_frame_calls == 0 && !v[0].wantFrame);
  reset_host_state();

  // Two surfaces of an embedding app, neither waiting for a receipt
  MBWatchdogFakeWindow *ewin[2];
  begin_embeds(ewin);
  for (int i = 0; i < 2; i++) server_says(ewin[i], YES);
  for (int i = 0; i < 3; i++) {
    tick_embeds();
    drain_main();
  }
  CHECK(mb_stub_retry_hook != NULL);
  for (int i = 1; i <= 2 && mb_stub_retry_hook; i++) {
    clear_counters();
    mb_stub_retry_hook(i);
    tick_embeds();
    drain_main();
    tick_embeds();
    CHECK(g_frame_count_by_wid[i] == 1 && g_frame_count_by_wid[3 - i] == 0);
  }
  end_embeds();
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
    test_embed_window_servers_word();
    test_retry_asks_its_window_alone();
  }
  if (g_failed) {
    fprintf(stderr, "mac_link_watchdog_test: FAILED\n");
    return 1;
  }
  printf("mac_link_watchdog_test: OK\n");
  return 0;
}
