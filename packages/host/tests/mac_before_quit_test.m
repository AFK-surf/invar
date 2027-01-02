// packages/host/native/mac_app.m deferred-quit (mb_host_set_before_quit) unit tests:
//   1. Unregistered callback -> applicationShouldTerminate: returns NSTerminateNow.
//   2. Callback returning 1 -> applicationShouldTerminate: returns NSTerminateNow.
//   3. Callback returning 0 -> applicationShouldTerminate: returns NSTerminateLater, duplicate
//      applicationShouldTerminate: does not re-enter callback, background thread mb_host_exit(0)
//      replies YES to AppKit exactly once and terminates cleanly with exit 0.
//   4. Callback synchronously calling mb_host_exit(0) -> returns NSTerminateNow without recursive terminate:.
//   5. Fallback timeout (overridden to 50ms) automatically replies YES and exits 0.
//   6. End-to-end hidden window + real [NSApp terminate:nil] entering NSTerminateLater modal runloop:
//      background thread calls mb_host_wake_now() -> drives mb_cb.frame -> calls mb_host_exit(0) -> exits 0.
//
//   cc -Wall -Werror -Wno-deprecated-declarations -mmacosx-version-min=13.0 -fobjc-arc \
//     -Ipackages/host/compat -Ipackages/host/native packages/host/tests/mac_before_quit_test.m \
//     -framework Cocoa -framework QuartzCore -framework Metal -framework UserNotifications \
//     -framework Security -o target/mac_before_quit_test && target/mac_before_quit_test
#import <Cocoa/Cocoa.h>
#import <QuartzCore/QuartzCore.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>
extern char **environ;

static int g_reply_count;
static BOOL g_reply_last;
static BOOL g_intercept_reply;

static void test_reply_terminate(BOOL should) {
  g_reply_count++;
  g_reply_last = should;
  if (!g_intercept_reply && NSApp) {
    [NSApp replyToApplicationShouldTerminate:should];
  }
}

#define MB_MAC_REPLY_TERMINATE(should) test_reply_terminate(should)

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
void mb_render_after_present(void (*cb)(void *), void *ctx) {
  if (!cb) return;
  dispatch_async(dispatch_get_main_queue(), ^{ cb(ctx); });
}
int mb_render_try_trim_window(void) {
  mb_render_trim_window();
  return 1;
}
int mb_render_gpu_unhealthy(void) { return 0; }
void mb_render_set_clear(int wid, int on) { (void)wid, (void)on; }
int mb_render_set_window_screen_p3(int wid, int screen_p3) { (void)wid, (void)screen_p3; return 0; }
int32_t mb_host_surface_gamut(void) { return 0; }
void mb_render_set_bands(double top, double bottom, uint32_t ground) { (void)top, (void)bottom, (void)ground; }
int mb_render_adaptive_settling_of(int wid) { (void)wid; return 0; }
int mb_render_present_busy_of(int wid) { (void)wid; return 0; }
int mb_render_adaptive_step(int wid) { (void)wid; return 0; }
void mb_render_frame_motion(int wid, double period_s, double top_hz, int follows, int paced, int fallback,
                            MBFrameLink link) {
  (void)wid, (void)period_s, (void)top_hz, (void)follows, (void)paced, (void)fallback, (void)link;
}
void mb_render_frame_end(int wid) { (void)wid; }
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
int mb_views_said_count(int32_t wid) { return (void)wid, 0; }
MBViewsFrame mb_views_frame_begin(int wid) { return (MBViewsFrame){.active = 1, .wid = wid, .present_attempted = 0}; }
int mb_views_tx_dirty(int wid) { return (void)wid, 0; }
void mb_views_on_present(int wid, int presented) { (void)wid, (void)presented; }
void mb_views_frame_end(MBViewsFrame outer) { (void)outer; }

static int g_failed;
#define CHECK(c)                                                      \
  do {                                                                \
    if (!(c)) {                                                       \
      fprintf(stderr, "%s:%d: failed: %s\n", __FILE__, __LINE__, #c); \
      g_failed = 1;                                                   \
    }                                                                 \
  } while (0)

static int g_direct_tests_ran;
static int g_probe_tests_ran;
static const char *g_self_exe;
static int g_bq_calls;
static NSString *g_child_sentinel;

static int32_t cb_allow(void) {
  g_bq_calls++;
  return 1;
}

static int32_t cb_defer_only(void) {
  g_bq_calls++;
  return 0;
}

static int32_t cb_sync_exit(void) {
  g_bq_calls++;
  mb_host_exit(0);
  return 0;
}

static void reset_mac_quit_state(void) {
  mac_cancel_quit_fallback_timer();
  mac_quitting = NO;
  update_reopens = NO;
  mac_quit_deferred = NO;
  mac_quit_replied = NO;
  mac_in_before_quit = NO;
  mac_terminated = NO;
  mac_before_quit_timeout_ms = 30000;
  before_quit_cb = NULL;
  g_bq_calls = 0;
  g_reply_count = 0;
  g_reply_last = NO;
}

static void pump_main_until(double max_s, BOOL (^cond)(void)) {
  CFTimeInterval deadline = CACurrentMediaTime() + max_s;
  while (!cond() && CACurrentMediaTime() < deadline) {
    [[NSRunLoop mainRunLoop] runMode:NSDefaultRunLoopMode
                          beforeDate:[NSDate dateWithTimeIntervalSinceNow:0.005]];
  }
}

static void test_direct_delegate_semantics(void) {
  [NSApplication sharedApplication];
  [NSApp setActivationPolicy:NSApplicationActivationPolicyProhibited];
  MBAppDelegate *del = [MBAppDelegate new];
  g_intercept_reply = YES;

  // 1. Unregistered callback -> NSTerminateNow
  reset_mac_quit_state();
  CHECK([del applicationShouldTerminate:NSApp] == NSTerminateNow);
  g_direct_tests_ran++;

  // 2. Callback returning 1 -> NSTerminateNow
  reset_mac_quit_state();
  mb_host_set_before_quit(cb_allow);
  CHECK([del applicationShouldTerminate:NSApp] == NSTerminateNow);
  CHECK(g_bq_calls == 1);
  g_direct_tests_ran++;

  // 3. Callback returning 0 -> NSTerminateLater, duplicate call does not re-enter,
  //    then deferred finish replies YES exactly once.
  reset_mac_quit_state();
  mac_before_quit_timeout_ms = 5000;
  mb_host_set_before_quit(cb_defer_only);
  CHECK([del applicationShouldTerminate:NSApp] == NSTerminateLater);
  CHECK(g_bq_calls == 1);
  CHECK(mac_quit_deferred == YES);
  CHECK([del applicationShouldTerminate:NSApp] == NSTerminateLater);
  CHECK(g_bq_calls == 1);
  mac_finish_deferred_quit();
  CHECK(g_reply_count == 1 && g_reply_last == YES);
  mac_finish_deferred_quit();
  CHECK(g_reply_count == 1);
  g_direct_tests_ran++;

  // 4. Callback synchronously calling mb_host_exit(0) -> NSTerminateNow
  reset_mac_quit_state();
  mb_host_set_before_quit(cb_sync_exit);
  CHECK([del applicationShouldTerminate:NSApp] == NSTerminateNow);
  CHECK(g_bq_calls == 1);
  CHECK(mac_quitting == YES);
  CHECK(mac_quit_deferred == NO);
  g_direct_tests_ran++;

  // 5. Short fallback timer (50ms) automatically triggers replyToApplicationShouldTerminate:YES
  reset_mac_quit_state();
  mac_before_quit_timeout_ms = 50;
  mb_host_set_before_quit(cb_defer_only);
  CHECK([del applicationShouldTerminate:NSApp] == NSTerminateLater);
  pump_main_until(1.0, ^BOOL { return g_reply_count >= 1; });
  CHECK(g_reply_count == 1 && g_reply_last == YES);
  g_direct_tests_ran++;

  // 6. An update accepted while AppKit is waiting completes the pending reply.
  reset_mac_quit_state();
  mb_host_set_before_quit(cb_defer_only);
  CHECK([del applicationShouldTerminate:NSApp] == NSTerminateLater);
  update_quit_after_handoff();
  CHECK(mac_quitting && update_reopens && !mac_quit_deferred);
  CHECK(mac_quit_fallback_timer == nil);
  CHECK(g_reply_count == 1 && g_reply_last);
  CHECK([del applicationShouldTerminate:NSApp] == NSTerminateNow);
  CHECK(g_bq_calls == 1);
  g_direct_tests_ran++;

  g_intercept_reply = NO;
  reset_mac_quit_state();
}

// ---- Real AppKit [NSApp run] subprocess probes ----

static int32_t child_bg_exit_before_quit(void) {
  g_bq_calls++;
  dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(30 * NSEC_PER_MSEC)),
                 dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
                   mb_host_exit(0);
                 });
  return 0;
}

static atomic_int child_hidden_wake_ready;
static int child_hidden_frame_ran;

static void child_hidden_frame_cb(int32_t wid, double w, double h, double s, double t) {
  (void)wid, (void)w, (void)h, (void)s, (void)t;
  if (atomic_load(&child_hidden_wake_ready)) {
    child_hidden_frame_ran = 1;
    if (g_child_sentinel) {
      [@"hidden_wake_frame_ran\n" writeToFile:g_child_sentinel
                                   atomically:YES
                                     encoding:NSUTF8StringEncoding
                                        error:nil];
    }
    mb_host_exit(0);
  }
}

static int32_t child_hidden_before_quit(void) {
  g_bq_calls++;
  // Simulate async background worker finishing cleanup and waking the hidden UI via mb_host_wake_now().
  dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(40 * NSEC_PER_MSEC)),
                 dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
                   atomic_store(&child_hidden_wake_ready, 1);
                   mb_host_wake_now();
                 });
  return 0;
}

static int run_child_mode(const char *mode, const char *sentinel_path) {
  @autoreleasepool {
    g_intercept_reply = NO;
    g_child_sentinel = [NSString stringWithUTF8String:sentinel_path];
    [NSApplication sharedApplication];
    [NSApp setActivationPolicy:NSApplicationActivationPolicyProhibited];
    app_delegate = [MBAppDelegate new];
    [NSApp setDelegate:app_delegate];

    if (!strcmp(mode, "--child-bg-exit")) {
      mac_before_quit_timeout_ms = 5000;
      mb_host_set_before_quit(child_bg_exit_before_quit);
      [[NSNotificationCenter defaultCenter]
          addObserverForName:NSApplicationWillTerminateNotification
                      object:NSApp
                       queue:nil
                  usingBlock:^(NSNotification *n) {
                    (void)n;
                    NSString *body = [NSString stringWithFormat:@"calls=%d replies=%d\n", g_bq_calls, g_reply_count];
                    [body writeToFile:g_child_sentinel atomically:YES encoding:NSUTF8StringEncoding error:nil];
                  }];
      CFRunLoopPerformBlock(CFRunLoopGetMain(), kCFRunLoopCommonModes, ^{
        [NSApp terminate:nil];
      });
      CFRunLoopWakeUp(CFRunLoopGetMain());
    } else if (!strcmp(mode, "--child-fallback")) {
      mac_before_quit_timeout_ms = 60;
      mb_host_set_before_quit(cb_defer_only);
      [[NSNotificationCenter defaultCenter]
          addObserverForName:NSApplicationWillTerminateNotification
                      object:NSApp
                       queue:nil
                  usingBlock:^(NSNotification *n) {
                    (void)n;
                    [@"fallback\n" writeToFile:g_child_sentinel atomically:YES encoding:NSUTF8StringEncoding error:nil];
                  }];
      CFRunLoopPerformBlock(CFRunLoopGetMain(), kCFRunLoopCommonModes, ^{
        [NSApp terminate:nil];
      });
      CFRunLoopWakeUp(CFRunLoopGetMain());
    } else if (!strcmp(mode, "--child-hidden-wake")) {
      // Create a real primary window & MBView, hide it with window_set_visible(0, false),
      // then trigger [NSApp terminate:nil] -> NSTerminateLater modal runloop -> background mb_host_wake_now()
      // -> mb_cb.frame runs -> calls mb_host_exit(0) -> exits 0 well before the 5s fallback timer.
      NSWindow *win = [[NSWindow alloc]
          initWithContentRect:NSMakeRect(100, 100, 320, 240)
                    styleMask:NSWindowStyleMaskTitled | NSWindowStyleMaskClosable
                      backing:NSBackingStoreBuffered
                        defer:NO];
      MBView *v = [[MBView alloc] initWithFrame:NSMakeRect(0, 0, 320, 240)];
      v.wid = 0;
      win.contentView = v;
      the_view = v;
      win_slots = [NSMutableDictionary dictionary];
      MBWinSlot *slot0 = [MBWinSlot new];
      slot0.wid = 0;
      slot0.win = win;
      slot0.view = v;
      win_slots[@0] = slot0;
      mb_cb.frame = child_hidden_frame_cb;
      mac_before_quit_timeout_ms = 5000;
      mb_host_set_before_quit(child_hidden_before_quit);

      CFRunLoopPerformBlock(CFRunLoopGetMain(), kCFRunLoopCommonModes, ^{
        mb_host_window_set_visible(0, 0);
        // Trigger real AppKit termination (enters NSTerminateLater modal runloop).
        [NSApp terminate:nil];
      });
      CFRunLoopWakeUp(CFRunLoopGetMain());
    } else if (!strcmp(mode, "--child-dispatch-main-bg-exit")) {
      // Regression: even if an external caller triggers [NSApp terminate:nil] from
      // dispatch_get_main_queue(), background mb_host_exit(0) must still finish via CFRunLoopPerformBlock.
      mac_before_quit_timeout_ms = 5000;
      mb_host_set_before_quit(child_bg_exit_before_quit);
      [[NSNotificationCenter defaultCenter]
          addObserverForName:NSApplicationWillTerminateNotification
                      object:NSApp
                       queue:nil
                  usingBlock:^(NSNotification *n) {
                    (void)n;
                    NSString *body = [NSString stringWithFormat:@"calls=%d replies=%d\n", g_bq_calls, g_reply_count];
                    [body writeToFile:g_child_sentinel atomically:YES encoding:NSUTF8StringEncoding error:nil];
                  }];
      dispatch_async(dispatch_get_main_queue(), ^{
        [NSApp terminate:nil];
      });
    } else if (!strcmp(mode, "--child-dispatch-main-fallback")) {
      // Regression: even if an external caller triggers [NSApp terminate:nil] from
      // dispatch_get_main_queue(), the NSRunLoopCommonModes NSTimer fallback must still fire.
      mac_before_quit_timeout_ms = 60;
      mb_host_set_before_quit(cb_defer_only);
      [[NSNotificationCenter defaultCenter]
          addObserverForName:NSApplicationWillTerminateNotification
                      object:NSApp
                       queue:nil
                  usingBlock:^(NSNotification *n) {
                    (void)n;
                    [@"fallback\n" writeToFile:g_child_sentinel atomically:YES encoding:NSUTF8StringEncoding error:nil];
                  }];
      dispatch_async(dispatch_get_main_queue(), ^{
        [NSApp terminate:nil];
      });
    } else {
      return 96;
    }

    // Watchdog so a hung runloop never blocks CI.
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(4 * NSEC_PER_SEC)),
                   dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
                     _exit(98);
                   });
    [NSApp run];
    return 97;
  }
}

static int spawn_probe(const char *mode, const char *sentinel_path, int *out_exit_code) {
  unlink(sentinel_path);
  char *argv_c[] = {(char *)g_self_exe, (char *)mode, (char *)sentinel_path, NULL};
  pid_t pid = 0;
  int rc = posix_spawn(&pid, g_self_exe, NULL, NULL, argv_c, environ);
  if (rc != 0 || pid <= 0) return 0;
  int st = 0;
  pid_t w = waitpid(pid, &st, 0);
  if (w != pid || !WIFEXITED(st)) return 0;
  *out_exit_code = WEXITSTATUS(st);
  return 1;
}

static void test_real_appkit_probes(void) {
  char tmpl[] = "/tmp/invar_mac_before_quit_XXXXXX";
  char *dir = mkdtemp(tmpl);
  CHECK(dir != NULL);
  if (!dir) return;

  char p_bg[512], p_fb[512], p_hw[512], p_dm_bg[512], p_dm_fb[512];
  snprintf(p_bg, sizeof p_bg, "%s/bg.txt", dir);
  snprintf(p_fb, sizeof p_fb, "%s/fb.txt", dir);
  snprintf(p_hw, sizeof p_hw, "%s/hw.txt", dir);
  snprintf(p_dm_bg, sizeof p_dm_bg, "%s/dm_bg.txt", dir);
  snprintf(p_dm_fb, sizeof p_dm_fb, "%s/dm_fb.txt", dir);

  int ec = -1;
  CHECK(spawn_probe("--child-bg-exit", p_bg, &ec) && ec == 0);
  NSString *bg_txt = [NSString stringWithContentsOfFile:[NSString stringWithUTF8String:p_bg]
                                               encoding:NSUTF8StringEncoding
                                                  error:nil];
  CHECK([bg_txt isEqualToString:@"calls=1 replies=1\n"]);
  g_probe_tests_ran++;

  CHECK(spawn_probe("--child-fallback", p_fb, &ec) && ec == 0);
  NSString *fb_txt = [NSString stringWithContentsOfFile:[NSString stringWithUTF8String:p_fb]
                                               encoding:NSUTF8StringEncoding
                                                  error:nil];
  CHECK([fb_txt isEqualToString:@"fallback\n"]);
  g_probe_tests_ran++;

  // Real hidden window + NSTerminateLater modal runloop + background mb_host_wake_now() -> mb_cb.frame -> mb_host_exit(0)
  CHECK(spawn_probe("--child-hidden-wake", p_hw, &ec) && ec == 0);
  NSString *hw_txt = [NSString stringWithContentsOfFile:[NSString stringWithUTF8String:p_hw]
                                               encoding:NSUTF8StringEncoding
                                                  error:nil];
  CHECK([hw_txt isEqualToString:@"hidden_wake_frame_ran\n"]);
  g_probe_tests_ran++;

  // Regression: [NSApp terminate:nil] called inside dispatch_get_main_queue() + background mb_host_exit(0)
  CHECK(spawn_probe("--child-dispatch-main-bg-exit", p_dm_bg, &ec) && ec == 0);
  NSString *dm_bg_txt = [NSString stringWithContentsOfFile:[NSString stringWithUTF8String:p_dm_bg]
                                                  encoding:NSUTF8StringEncoding
                                                     error:nil];
  CHECK([dm_bg_txt isEqualToString:@"calls=1 replies=1\n"]);
  g_probe_tests_ran++;

  // Regression: [NSApp terminate:nil] called inside dispatch_get_main_queue() + NSTimer fallback
  CHECK(spawn_probe("--child-dispatch-main-fallback", p_dm_fb, &ec) && ec == 0);
  NSString *dm_fb_txt = [NSString stringWithContentsOfFile:[NSString stringWithUTF8String:p_dm_fb]
                                                  encoding:NSUTF8StringEncoding
                                                     error:nil];
  CHECK([dm_fb_txt isEqualToString:@"fallback\n"]);
  g_probe_tests_ran++;

  unlink(p_bg);
  unlink(p_fb);
  unlink(p_hw);
  unlink(p_dm_bg);
  unlink(p_dm_fb);
  rmdir(dir);
}

int main(int argc, char **argv) {
  g_self_exe = argv[0];
  if (argc >= 3 && strncmp(argv[1], "--child-", 8) == 0) {
    return run_child_mode(argv[1], argv[2]);
  }
  @autoreleasepool {
    test_direct_delegate_semantics();
    test_real_appkit_probes();
  }
  CHECK(g_direct_tests_ran == 6);
  CHECK(g_probe_tests_ran == 5);
  if (g_failed) {
    fprintf(stderr, "mac_before_quit_test: FAILED\n");
    return 1;
  }
  printf("mac_before_quit_test: OK\n");
  return 0;
}
