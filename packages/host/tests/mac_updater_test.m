// packages/host/native/mac_app.m's crash-safe updater delegation tests:
//   - startup recovery/handoff (`idle`/`committed`, active watched trial for this process, interrupted `swapping`,
//     in-place recover without handoff)
//   - quit-time deferred update (`pending-apply.json` without touching target; next launch `apply-mac --reopen 1 --accept-file`)
//   - boot-ready gated first-frame `commit-health --bundle-path` (blocked until `mb_host_update_mark_ready()`,
//     blocked on mismatched `targetPath`, blocked in child windows `INVAR_WINDOW=1`, fires once)
//   - quarantined `badBuilds` skipped before download: quietly on its own check (phase left as it was), said failed
//     (quarantined) at a press
//   - `NSWorkspaceWillPowerOffNotification` blocking apply/quit with 30s auto-clear after cancelled shutdown
//   - `mb_host_update_apply` preflight `--accept-file` rejection vs acceptance
//   - OS minimum version check & release filename build parser
//   - `update_gc_staged` refusing to follow symlinks out of the staging root
//   - preserving another installation's `pending-apply.json` and staged directory
//
//   cc -Wall -Werror -Wno-deprecated-declarations -fobjc-arc -Ipackages/host/compat -Ipackages/host/native \
//     packages/host/tests/mac_updater_test.m -framework Cocoa -framework QuartzCore -framework Metal \
//     -framework UserNotifications -framework Security -o target/mac_updater_test && target/mac_updater_test
#import <Cocoa/Cocoa.h>
#import <QuartzCore/QuartzCore.h>
#import <objc/runtime.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

// Deterministic updater hooks (no real helper processes, no NSApp terminate, isolated temp state dir).
static int32_t fake_app_ver = 0;
static NSString *fake_updater_state_dir;
static NSString *fake_updater_helper;
static BOOL fake_updater_helper_configured = YES;
static NSURL *fake_updater_home;
static int updater_terminate_calls;
static int updater_reopen_calls;
static NSString *updater_reopen_app_path;
static dispatch_semaphore_t updater_reopen_sem;
static BOOL updater_spawn_should_fail;
static BOOL updater_accept_should_reject;
static int updater_accept_status;  // what the played helper ends with as it refuses
static int update_helper_status;   // (mac_app.m's)
static NSMutableArray<NSDictionary *> *updater_spawn_calls;
static dispatch_semaphore_t updater_spawn_sem;

// What the updater does in the moment before the host asks whether its lock is held (once, then cleared).
static void (^before_lock_probe)(void);
static int test_flock(int fd, int op) {
  void (^step)(void) = before_lock_probe;
  before_lock_probe = nil;
  if (step) step();
  return flock(fd, op);
}
#define flock(fd, op) test_flock(fd, op)

static BOOL test_updater_spawn(NSString *exe, NSArray<NSString *> *args, BOOL detached, NSString **why) {
  @synchronized(updater_spawn_calls) {
    if (!updater_spawn_calls) updater_spawn_calls = [NSMutableArray array];
    [updater_spawn_calls addObject:@{
      @"exe" : exe ?: @"",
      @"args" : args ?: @[],
      @"detached" : @(detached),
    }];
  }
  if (updater_spawn_sem) dispatch_semaphore_signal(updater_spawn_sem);
  if (updater_spawn_should_fail) {
    if (why) *why = @"simulated spawn error";
    return NO;
  }
  return YES;
}

static BOOL test_updater_spawn_accept(NSString *exe, NSArray<NSString *> *args, NSString *acceptPath, NSString **why) {
  @synchronized(updater_spawn_calls) {
    if (!updater_spawn_calls) updater_spawn_calls = [NSMutableArray array];
    [updater_spawn_calls addObject:@{
      @"exe" : exe ?: @"",
      @"args" : args ?: @[],
      @"detached" : @(YES),
      @"acceptPath" : acceptPath ?: @"",
    }];
  }
  if (updater_spawn_sem) dispatch_semaphore_signal(updater_spawn_sem);
  update_helper_status = updater_accept_should_reject ? updater_accept_status : 0;
  if (updater_spawn_should_fail || updater_accept_should_reject) {
    if (why) *why = updater_accept_should_reject ? @"simulated preflight rejection" : @"simulated spawn error";
    return NO;
  }
  return YES;
}

static _Atomic int state_dir_on_main;
static _Atomic int state_dir_off_main;
static _Atomic int state_dir_block_once;
static dispatch_semaphore_t state_dir_entered;
static dispatch_semaphore_t state_dir_gate;
static NSString *test_updater_state_dir(void) {
  if ([NSThread isMainThread]) {
    atomic_fetch_add(&state_dir_on_main, 1);
  } else {
    atomic_fetch_add(&state_dir_off_main, 1);
    if (atomic_exchange(&state_dir_block_once, 0)) {
      dispatch_semaphore_t entered = state_dir_entered;
      dispatch_semaphore_t gate = state_dir_gate;
      if (entered) dispatch_semaphore_signal(entered);
      if (gate) dispatch_semaphore_wait(gate, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC));
    }
  }
  return fake_updater_state_dir ?: NSTemporaryDirectory();
}

static NSString *watch_file_exists_path;
static _Atomic int watch_file_exists_on_main;
static _Atomic int watch_file_exists_off_main;
static _Atomic int watch_file_exists_block_once;
static dispatch_semaphore_t watch_file_exists_entered;
static dispatch_semaphore_t watch_file_exists_gate;

@interface NSFileManager (InvarUpdaterTest)
- (BOOL)invar_test_fileExistsAtPath:(NSString *)path;
@end

@implementation NSFileManager (InvarUpdaterTest)
- (BOOL)invar_test_fileExistsAtPath:(NSString *)path {
  NSString *watched = watch_file_exists_path;
  if (watched && [path isEqualToString:watched]) {
    if ([NSThread isMainThread]) {
      atomic_fetch_add(&watch_file_exists_on_main, 1);
    } else {
      atomic_fetch_add(&watch_file_exists_off_main, 1);
      if (atomic_exchange(&watch_file_exists_block_once, 0)) {
        dispatch_semaphore_t entered = watch_file_exists_entered;
        dispatch_semaphore_t gate = watch_file_exists_gate;
        if (entered) dispatch_semaphore_signal(entered);
        if (gate) dispatch_semaphore_wait(gate, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC));
      }
    }
  }
  return [self invar_test_fileExistsAtPath:path];
}
@end

static NSURL *url_app_result;
static _Atomic int url_app_calls;
static _Atomic int url_app_on_main;
static dispatch_semaphore_t url_app_entered;
static dispatch_semaphore_t url_app_gate;
static _Atomic int open_url_async_calls;
static _Atomic int open_url_async_on_main;
static NSError *open_url_async_error;
static dispatch_semaphore_t open_url_async_done;

static NSURL *test_url_app(NSURL *u) {
  (void)u;
  atomic_fetch_add(&url_app_calls, 1);
  if ([NSThread isMainThread]) atomic_fetch_add(&url_app_on_main, 1);
  dispatch_semaphore_t entered = url_app_entered;
  dispatch_semaphore_t gate = url_app_gate;
  if (entered) dispatch_semaphore_signal(entered);
  if (gate) dispatch_semaphore_wait(gate, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC));
  return url_app_result;
}

static void test_open_url_async(NSURL *u, void (^cb)(NSRunningApplication *, NSError *)) {
  (void)u;
  atomic_fetch_add(&open_url_async_calls, 1);
  if ([NSThread isMainThread]) atomic_fetch_add(&open_url_async_on_main, 1);
  if (cb) cb(nil, open_url_async_error);
  dispatch_semaphore_t done = open_url_async_done;
  if (done) dispatch_semaphore_signal(done);
}

#define MB_MAC_APP_VERSION() (fake_app_ver)
#define MB_MAC_UPDATER_STATE_DIR() test_updater_state_dir()
#define MB_MAC_URL_APP(u) test_url_app(u)
#define MB_MAC_OPEN_URL_ASYNC(u, cb) test_open_url_async((u), (cb))
#define MB_MAC_UPDATER_HELPER() (fake_updater_helper ?: @"")
#define MB_MAC_UPDATER_HELPER_CONFIGURED() (fake_updater_helper_configured)
#define MB_MAC_UPDATER_HOME() (fake_updater_home ?: [NSURL fileURLWithPath:@"/Applications/Test.app"])
#define MB_MAC_UPDATER_SPAWN(exe, args, detached, why) test_updater_spawn((exe), (args), (detached), (why))
#define MB_MAC_UPDATER_SPAWN_ACCEPT(exe, args, accept_path, why) \
  test_updater_spawn_accept((exe), (args), (accept_path), (why))
#define MB_MAC_UPDATER_REOPEN(app_path, log_path)        \
  do {                                                   \
    (void)(log_path);                                    \
    updater_reopen_calls++;                              \
    updater_reopen_app_path = (app_path);                \
    if (updater_reopen_sem)                              \
      dispatch_semaphore_signal(updater_reopen_sem);     \
  } while (0)
#define MB_MAC_UPDATER_ACCEPT_TIMEOUT_MS 600.0
// (LaunchServices records dropped / refreshed: counted, lsregister / LSRegisterURL never run)
static NSMutableArray<NSString *> *ls_unregistered;
#define MB_MAC_UPDATER_LS_UNREGISTER(path)                                 \
  do {                                                                     \
    if (!ls_unregistered) ls_unregistered = [NSMutableArray array];        \
    [ls_unregistered addObject:(path)];                                    \
  } while (0)
static NSMutableArray<NSString *> *ls_registered;
#define MB_MAC_UPDATER_LS_REGISTER(path)                                   \
  do {                                                                     \
    if (!ls_registered) ls_registered = [NSMutableArray array];            \
    [ls_registered addObject:(path)];                                      \
  } while (0)
#define MB_MAC_UPDATER_BUNDLE_ID() @"dev.example.updater-test"
static void test_terminate(void);
#define MB_MAC_TERMINATE() test_terminate()
// (hostapi::relaunch's shell and its quit after it: counted, nothing started, nothing quit)
static int relaunch_spawns, relaunch_quits;
static char relaunch_spawned_sh[64];
#define MB_MAC_RELAUNCH_SPAWN(argv) \
  (relaunch_spawns++, snprintf(relaunch_spawned_sh, sizeof relaunch_spawned_sh, "%s", (argv)[0]), 0)
#define MB_MAC_RELAUNCH_QUIT() (relaunch_quits++)

static int said_retrying;
#define UPDATE_SAID(phase) ([(phase) isEqualToString:@"retrying"] ? (void)__sync_fetch_and_add(&said_retrying, 1) : (void)0)

#import "../native/mac_app.m"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <pthread.h>
#include <sys/socket.h>

// A server on 127.0.0.1 answering each request in turn with one of `answers`, each request's head kept.
typedef struct {
  int listen_fd, count;
  const char *answers[4];
  char asked[4][2048];
} scripted_server;

static void *scripted_serve(void *arg) {
  scripted_server *t = arg;
  for (int i = 0; i < t->count; i++) {
    int c = accept(t->listen_fd, NULL, NULL);
    if (c < 0) break;
    size_t got = 0;
    while (got + 1 < sizeof t->asked[i]) {
      ssize_t n = recv(c, t->asked[i] + got, sizeof t->asked[i] - 1 - got, 0);
      if (n <= 0) break;
      got += (size_t)n;
      t->asked[i][got] = 0;
      if (strstr(t->asked[i], "\r\n\r\n")) break;
    }
    const char *a = t->answers[i];
    size_t off = 0, len = strlen(a);
    while (off < len) {
      ssize_t n = send(c, a + off, len - off, 0);
      if (n <= 0) break;
      off += (size_t)n;
    }
    close(c);
  }
  close(t->listen_fd);
  return NULL;
}

static NSURL *scripted_start(scripted_server *t, pthread_t *th) {
  int fd = socket(AF_INET, SOCK_STREAM, 0);
  struct sockaddr_in a = {0};
  a.sin_family = AF_INET;
  a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  bind(fd, (struct sockaddr *)&a, sizeof a);
  listen(fd, 8);
  socklen_t len = sizeof a;
  getsockname(fd, (struct sockaddr *)&a, &len);
  t->listen_fd = fd;
  pthread_create(th, NULL, scripted_serve, t);
  return [NSURL URLWithString:[NSString stringWithFormat:@"http://127.0.0.1:%u/releases/app-0.1.7-arm64-mac.zip", ntohs(a.sin_port)]];
}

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
  (void)spin_changed;
  (void)inst, (void)count, (void)r, (void)g, (void)b, (void)receipt;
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
int mb_render_adaptive_settling_of(int wid) {
  (void)wid;
  return 0;
}
int mb_render_adaptive_step(int wid) {
  (void)wid;
  return 0;
}
int mb_render_present_busy_of(int wid) {
  (void)wid;
  return 0;
}
void mb_render_frame_motion(int wid, double period_s, double top_hz, int follows, int paced, int fallback,
                            MBFrameLink link) {
  (void)wid, (void)period_s, (void)top_hz, (void)follows, (void)paced, (void)fallback, (void)link;
}
void mb_render_frame_end(int wid) { (void)wid; }
void mb_render_said_windows(int windows, int screens) { (void)windows, (void)screens; }
int mb_render_snapshot(const char *path) {
  (void)path;
  return 1;
}
int32_t mb_host_layer_supported(void) { return 0; }
int32_t mb_render_layer_upload_bgra(int32_t layer_id, int32_t phys_w, int32_t phys_h, const uint8_t *bgra,
                                    int32_t row_bytes) {
  (void)layer_id; (void)phys_w; (void)phys_h; (void)bgra; (void)row_bytes;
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
int mb_views_pass_through(double x, double y) {
  (void)x, (void)y;
  return 0;
}
int mb_views_point_in_page(double x, double y) {
  (void)x, (void)y;
  return 0;
}
int mb_views_page_tracking(id ta) {
  (void)ta;
  return 0;
}
int mb_views_owns_view(id view) {
  (void)view;
  return 0;
}
void mb_views_sync_hover(double x, double y, id event) { (void)x, (void)y, (void)event; }
void mb_views_clear_hover(id event) { (void)event; }
void mb_views_note_input(int wid, id event) { (void)wid, (void)event; }
void mb_views_set_window_visible(int wid, int visible) { (void)wid, (void)visible; }
void mb_views_set_app_hidden(int hidden) { (void)hidden; }
const char *mb_views_touch_at(double x, double y, double *slop) {
  (void)x, (void)y, (void)slop;
  return NULL;
}
void mb_views_snap_all(void) {}
int mb_views_snapping(void) { return 0; }
int mb_views_count(void) { return 0; }
int mb_views_said_count(int32_t wid) { return (void)wid, 0; }

static int failed;
#define CHECK(c)                                                      \
  do {                                                                \
    if (!(c)) {                                                       \
      fprintf(stderr, "%s:%d: failed: %s\n", __FILE__, __LINE__, #c); \
      failed = 1;                                                     \
    }                                                                 \
  } while (0)

static int before_quit_calls;
static int32_t defer_quit(void) {
  before_quit_calls++;
  return 0;
}

static void reset_termination(void) {
  updater_terminate_calls = before_quit_calls = 0;
  mac_quitting = mac_terminated = update_reopens = NO;
  mac_quit_deferred = mac_quit_replied = NO;
  mb_host_set_before_quit(defer_quit);
}

static void test_terminate(void) {
  updater_terminate_calls++;
  CHECK(mac_quitting && update_reopens);
  CHECK([[MBAppDelegate new] applicationShouldTerminate:NSApp] == NSTerminateNow);
  CHECK(before_quit_calls == 0);
}

static void drain_update_working(void) {
  for (int i = 0; i < 200 && update_working; i++) {
    CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.01, false);
  }
}

static int test_outside_events;
static void (^test_outside_on_ready)(void);
static void test_outside_cb(int32_t kind, int32_t i, int32_t state) {
  (void)i;
  if (kind != MB_OUTSIDE_UPDATE) return;
  test_outside_events++;
  if (state == 1 && test_outside_on_ready) {
    void (^cb)(void) = test_outside_on_ready;
    test_outside_on_ready = nil;
    cb();
  }
}

static NSMutableArray<NSDictionary *> *drain_system_posts(void) {
  NSMutableArray<NSDictionary *> *out = [NSMutableArray array];
  mb_host_post_take();
  for (;;) {
    NSString *ch = mb_ns_from_string(mb_host_post_next());
    if (!ch.length) break;
    if ([ch isEqualToString:@"system"]) {
      NSString *raw = mb_ns_from_string(mb_host_post_json());
      id obj = [NSJSONSerialization JSONObjectWithData:[raw dataUsingEncoding:NSUTF8StringEncoding] options:0 error:NULL];
      if ([obj isKindOfClass:NSDictionary.class]) [out addObject:obj];
    }
  }
  return out;
}

static NSString *capture_stdout_until(int saved_fd, int read_fd, const char *needle) {
  NSMutableData *buf = [NSMutableData data];
  char chunk[512];
  double end = mb_now_ms() + 2000.0;
  while (mb_now_ms() < end) {
    fd_set fds;
    FD_ZERO(&fds);
    FD_SET(read_fd, &fds);
    struct timeval tv = {.tv_sec = 0, .tv_usec = 20000};
    int r = select(read_fd + 1, &fds, NULL, NULL, &tv);
    if (r > 0) {
      ssize_t n = read(read_fd, chunk, sizeof chunk);
      if (n > 0) {
        [buf appendBytes:chunk length:(NSUInteger)n];
        NSString *s = [[NSString alloc] initWithData:buf encoding:NSUTF8StringEncoding];
        if (s && (!needle || [s containsString:[NSString stringWithUTF8String:needle]])) {
          (void)saved_fd;
          return s;
        }
      }
    }
  }
  return [[NSString alloc] initWithData:buf encoding:NSUTF8StringEncoding] ?: @"";
}

int main(void) {
  @autoreleasepool {
    {
      Method orig = class_getInstanceMethod(NSFileManager.class, @selector(fileExistsAtPath:));
      Method swiz = class_getInstanceMethod(NSFileManager.class, @selector(invar_test_fileExistsAtPath:));
      method_exchangeImplementations(orig, swiz);
    }
    watch_sleep();
    NSFileManager *fm = NSFileManager.defaultManager;
    NSString *tmpRoot = [NSTemporaryDirectory()
        stringByAppendingPathComponent:[NSString stringWithFormat:@"invar-mac-updater-test-%d-%u", (int)getpid(),
                                                                  arc4random()]];
    CHECK([fm createDirectoryAtPath:tmpRoot withIntermediateDirectories:YES attributes:nil error:NULL]);
    NSString *stateDir = [tmpRoot stringByAppendingPathComponent:@"state"];
    NSString *srcHelper = [tmpRoot stringByAppendingPathComponent:@"fake-helper"];
    NSString *stagedApp = [tmpRoot stringByAppendingPathComponent:@"Staged.app"];
    CHECK([fm createDirectoryAtPath:stateDir withIntermediateDirectories:YES attributes:nil error:NULL]);
    CHECK([fm createDirectoryAtPath:stagedApp withIntermediateDirectories:YES attributes:nil error:NULL]);
    CHECK([@"#!/bin/sh\nexit 0\n" writeToFile:srcHelper atomically:YES encoding:NSUTF8StringEncoding error:NULL]);
    chmod(srcHelper.fileSystemRepresentation, 0755);

    fake_app_ver = 1200;
    fake_updater_state_dir = stateDir;
    fake_updater_helper = srcHelper;
    fake_updater_home = [NSURL fileURLWithPath:[tmpRoot stringByAppendingPathComponent:@"Target.app"]];
    updater_spawn_calls = [NSMutableArray array];
    reset_termination();
    updater_spawn_should_fail = NO;
    updater_accept_should_reject = NO;
    system_powering_off = NO;
    system_powering_off_at = 0;
    update_applying_now = NO;
    update_app_ready = NO;
    update_health_sent = NO;
    unsetenv("INVAR_WINDOW");
    unsetenv("INVAR_WINDOW_OF");

    NSString *journalPath = [stateDir stringByAppendingPathComponent:@"state.json"];
    NSString *targetPath = fake_updater_home.path;

    // 1. Startup check: idle/committed spawns nothing and garbage-collects orphaned `stage-*` dirs.
    NSString *stageRoot = update_stage_root(fake_updater_home);
    NSString *orphanStage = [stageRoot stringByAppendingPathComponent:@"stage-2147483647-1"];
    CHECK([fm createDirectoryAtPath:orphanStage withIntermediateDirectories:YES attributes:nil error:NULL]);
    CHECK(!update_startup_check());
    CHECK(updater_spawn_calls.count == 0);
    CHECK(![fm fileExistsAtPath:orphanStage]);
    // The updater's directory is kept out of Spotlight's index.
    CHECK([fm fileExistsAtPath:[stateDir stringByAppendingPathComponent:@".metadata_never_index"]]);

    // 1b. Copies of the app an older updater left as `*.app` (a staged build, the builds swaps replaced) are
    // unregistered from LaunchServices and removed at an idle start; the one `pending-apply.json` names is kept, and so
    // is everything not provably the updater's: an app elsewhere under its directory, another app's bundle where a
    // backup would be, a backup or stage a live process holds, one behind a symlinked root.
    {
      void (^bundle)(NSString *, NSString *) = ^(NSString *path, NSString *bid) {
        CHECK([fm createDirectoryAtPath:[path stringByAppendingPathComponent:@"Contents"]
            withIntermediateDirectories:YES
                             attributes:nil
                                  error:NULL]);
        CHECK(([@{@"CFBundleIdentifier" : bid, @"CFBundleVersion" : @"1199"}
            writeToFile:[path stringByAppendingPathComponent:@"Contents/Info.plist"]
             atomically:YES]));
      };
      NSString *own = MB_MAC_UPDATER_BUNDLE_ID();
      NSString *live = [NSString stringWithFormat:@"%d", (int)getppid()];
      NSString *legacyStage = [stageRoot stringByAppendingPathComponent:@"stage-2147483647-2"];
      NSString *legacyStaged = [legacyStage stringByAppendingPathComponent:@"Target.app"];
      NSString *legacyBackup = [stateDir stringByAppendingPathComponent:@"backup/1199/backup.app"];
      NSString *legacyPrev = [stateDir stringByAppendingPathComponent:@"backup-1198-0/prev.app"];
      NSString *pendingStage = [stageRoot stringByAppendingPathComponent:@"stage-2147483647-3"];
      NSString *pendingStaged = [pendingStage stringByAppendingPathComponent:@"Target.app"];
      NSString *inner = [legacyBackup stringByAppendingPathComponent:@"Contents/Helpers/Nested.app"];
      NSString *unrelated = [stateDir stringByAppendingPathComponent:@"downloads/Other.app"];
      NSString *foreign = [stateDir stringByAppendingPathComponent:@"backup/1197/backup.app"];
      // (a stage another installation is unpacking into: its process runs, and is the one its lease names)
      NSString *leasedStage = [stageRoot stringByAppendingPathComponent:[NSString stringWithFormat:@"stage-%@-7", live]];
      NSString *leasedStaged = [leasedStage stringByAppendingPathComponent:@"Target.app"];
      // (a stage whose PID another process took since: its lease names another start)
      NSString *staleStage = [stageRoot stringByAppendingPathComponent:[NSString stringWithFormat:@"stage-%@-8", live]];
      NSString *staleStaged = [staleStage stringByAppendingPathComponent:@"Target.app"];
      // A stage dir with an unknown file beside an owned bundle: only the owned bundle goes; unknown contents stay.
      NSString *mixedStage = [stageRoot stringByAppendingPathComponent:@"stage-2147483647-4"];
      NSString *mixedStaged = [mixedStage stringByAppendingPathComponent:@"Target.app"];
      NSString *mixedNote = [mixedStage stringByAppendingPathComponent:@"user-note.txt"];
      for (NSString *p in @[ legacyStaged, legacyBackup, legacyPrev, pendingStaged, unrelated, leasedStaged, staleStaged, mixedStaged ])
        bundle(p, own);
      CHECK([@"keep-me" writeToFile:mixedNote atomically:YES encoding:NSUTF8StringEncoding error:NULL]);
      long long started = update_proc_started(getppid());
      CHECK(started > 0);
      CHECK(([[NSString stringWithFormat:@"%@ %lld\n", live, started]
          writeToFile:[leasedStage stringByAppendingPathComponent:MB_MAC_UPDATER_STAGE_LEASE]
           atomically:YES
             encoding:NSUTF8StringEncoding
                error:NULL]));
      CHECK(([[NSString stringWithFormat:@"%@ %lld\n", live, started + 1]
          writeToFile:[staleStage stringByAppendingPathComponent:MB_MAC_UPDATER_STAGE_LEASE]
           atomically:YES
             encoding:NSUTF8StringEncoding
                error:NULL]));
      bundle(inner, own);
      bundle(foreign, @"dev.example.someone-else");
      NSData *pa = [NSJSONSerialization dataWithJSONObject:@{@"stagedPath" : pendingStaged,
                                                             @"targetPath" : @"/Elsewhere/Other.app",
                                                             @"build" : @1300}
                                                   options:0
                                                     error:NULL];
      CHECK([pa writeToFile:update_pending_apply_path() atomically:YES]);
      [fm removeItemAtPath:journalPath error:NULL];
      [ls_unregistered removeAllObjects];
      CHECK(!update_startup_check());
      CHECK(updater_spawn_calls.count == 0);
      CHECK(![fm fileExistsAtPath:legacyStage]);
      CHECK(![fm fileExistsAtPath:legacyBackup]);
      CHECK(![fm fileExistsAtPath:legacyPrev]);
      CHECK([fm fileExistsAtPath:pendingStaged]);
      CHECK([fm fileExistsAtPath:unrelated]);
      CHECK([fm fileExistsAtPath:foreign]);
      CHECK([fm fileExistsAtPath:leasedStaged]);
      CHECK(![fm fileExistsAtPath:staleStage]);
      CHECK(![fm fileExistsAtPath:mixedStaged]);
      CHECK([fm fileExistsAtPath:mixedNote]);
      CHECK([ls_unregistered containsObject:legacyStaged]);
      CHECK([ls_unregistered containsObject:mixedStaged]);
      CHECK([ls_unregistered containsObject:legacyBackup]);
      CHECK([ls_unregistered containsObject:legacyPrev]);
      CHECK(![ls_unregistered containsObject:pendingStaged]);
      CHECK(![ls_unregistered containsObject:unrelated]);
      CHECK(![ls_unregistered containsObject:foreign]);

      // An unreadable journal or pending-apply may name what is still needed: nothing is removed by GC or sweep.
      NSString *again = [stateDir stringByAppendingPathComponent:@"backup/1195/backup.app"];
      NSString *againStage = [stageRoot stringByAppendingPathComponent:@"stage-2147483647-5"];
      NSString *againStaged = [againStage stringByAppendingPathComponent:@"next.bundle"];
      bundle(again, own);
      bundle(againStaged, own);
      CHECK([@"{not json" writeToFile:journalPath atomically:YES encoding:NSUTF8StringEncoding error:NULL]);
      CHECK(!update_startup_check());
      CHECK([fm fileExistsAtPath:again]);
      CHECK([fm fileExistsAtPath:againStaged]);
      [fm removeItemAtPath:journalPath error:NULL];

      CHECK([@"{not json" writeToFile:update_pending_apply_path() atomically:YES encoding:NSUTF8StringEncoding error:NULL]);
      CHECK(!update_startup_check());
      CHECK([fm fileExistsAtPath:again]);
      CHECK([fm fileExistsAtPath:againStaged]);
      [fm removeItemAtPath:update_pending_apply_path() error:NULL];

      // A helper holding the updater's lock (a swap of another installation): neither GC nor sweep removes anything.
      int held = open([stateDir stringByAppendingPathComponent:@"updater.lock"].fileSystemRepresentation, O_RDWR | O_CREAT, 0644);
      CHECK(held >= 0 && flock(held, LOCK_EX | LOCK_NB) == 0);
      // (flock: the cleanup's own open of the lock is another holder, as a helper's is)
      update_gc_staged(nil, nil);
      update_sweep_stray_apps(nil);
      CHECK([fm fileExistsAtPath:again]);
      CHECK([fm fileExistsAtPath:againStaged]);
      flock(held, LOCK_UN);
      close(held);

      // Interrupted unpack with a dead lease (partial bundle before Info.plist is written) is provably updater-owned
      // and cleaned up whole; an unleased partial bundle without Info.plist is preserved.
      NSString *partialDeadStage = [stageRoot stringByAppendingPathComponent:@"stage-2147483647-8"];
      NSString *partialDeadApp = [partialDeadStage stringByAppendingPathComponent:@"Partial.app/Contents/MacOS"];
      CHECK([fm createDirectoryAtPath:partialDeadApp withIntermediateDirectories:YES attributes:nil error:NULL]);
      CHECK(([[NSString stringWithFormat:@"%@ %lld\n", live, started + 1]
          writeToFile:[partialDeadStage stringByAppendingPathComponent:MB_MAC_UPDATER_STAGE_LEASE]
           atomically:YES
             encoding:NSUTF8StringEncoding
                error:NULL]));
      NSString *partialUnleasedStage = [stageRoot stringByAppendingPathComponent:@"stage-2147483647-9"];
      NSString *partialUnleasedApp = [partialUnleasedStage stringByAppendingPathComponent:@"Unknown.app/Contents/MacOS"];
      CHECK([fm createDirectoryAtPath:partialUnleasedApp withIntermediateDirectories:YES attributes:nil error:NULL]);

      // Orphaned `prev.bundle` backups (e.g. left when `commit-health` committed and cleared `backupPath` before
      // `apply-mac` died) are collected on idle startup too.
      NSString *orphanPrev = [stateDir stringByAppendingPathComponent:@"backup-1197-0/prev.bundle"];
      NSString *orphanLegacyPrev = [stateDir stringByAppendingPathComponent:@"backup/1196/prev.bundle"];
      bundle(orphanPrev, own);
      bundle(orphanLegacyPrev, own);

      // Running from a bundle inside an orphaned stage (with or without a dead lease): cleanup must NEVER delete the
      // bundle this process is currently running from (`update_home()`).
      NSString *runningStage = [stageRoot stringByAppendingPathComponent:@"stage-2147483647-10"];
      NSString *runningBundle = [runningStage stringByAppendingPathComponent:@"Running.app"];
      bundle(runningBundle, own);
      CHECK(([[NSString stringWithFormat:@"%@ %lld\n", live, started + 1]
          writeToFile:[runningStage stringByAppendingPathComponent:MB_MAC_UPDATER_STAGE_LEASE]
           atomically:YES
             encoding:NSUTF8StringEncoding
                error:NULL]));
      NSURL *savedHome = fake_updater_home;
      fake_updater_home = [NSURL fileURLWithPath:runningBundle];
      [ls_unregistered removeAllObjects];
      update_gc_staged(nil, nil);
      update_sweep_stray_apps(nil);
      CHECK(![fm fileExistsAtPath:partialDeadStage]);
      CHECK([fm fileExistsAtPath:partialUnleasedApp]);
      CHECK(![fm fileExistsAtPath:orphanPrev]);
      CHECK(![fm fileExistsAtPath:orphanLegacyPrev]);
      CHECK([ls_unregistered containsObject:orphanPrev]);
      CHECK([ls_unregistered containsObject:orphanLegacyPrev]);
      CHECK([fm fileExistsAtPath:runningBundle]);
      fake_updater_home = savedHome;
      [fm removeItemAtPath:partialUnleasedStage error:NULL];
      [fm removeItemAtPath:runningStage error:NULL];

      // Another live process running from an orphaned staged or backup bundle: neither GC nor sweep removes it while
      // running, and both clean up cleanly once that process exits.
      NSString *busyStage = [stageRoot stringByAppendingPathComponent:@"stage-2147483647-11"];
      NSString *busyStageBundle = [busyStage stringByAppendingPathComponent:@"next.bundle"];
      NSString *busyBackupBundle = [stateDir stringByAppendingPathComponent:@"backup-1197-1/prev.bundle"];
      bundle(busyStageBundle, own);
      bundle(busyBackupBundle, own);
      CHECK(([[NSString stringWithFormat:@"%@ %lld\n", live, started + 1]
          writeToFile:[busyStage stringByAppendingPathComponent:MB_MAC_UPDATER_STAGE_LEASE]
           atomically:YES
             encoding:NSUTF8StringEncoding
                error:NULL]));
      NSString *sleeperSrc = [tmpRoot stringByAppendingPathComponent:@"in_use_sleeper.c"];
      NSString *sleeperStageExe = [busyStageBundle stringByAppendingPathComponent:@"Contents/MacOS/Sleeper"];
      NSString *sleeperBackupExe = [busyBackupBundle stringByAppendingPathComponent:@"Contents/MacOS/Sleeper"];
      CHECK([fm createDirectoryAtPath:sleeperStageExe.stringByDeletingLastPathComponent
          withIntermediateDirectories:YES
                           attributes:nil
                                error:NULL]);
      CHECK([fm createDirectoryAtPath:sleeperBackupExe.stringByDeletingLastPathComponent
          withIntermediateDirectories:YES
                           attributes:nil
                                error:NULL]);
      CHECK([@"#include <unistd.h>\nint main(void) { sleep(30); return 0; }\n"
          writeToFile:sleeperSrc
           atomically:YES
             encoding:NSUTF8StringEncoding
                error:NULL]);
      {
        NSTask *cc = [NSTask new];
        cc.launchPath = @"/usr/bin/cc";
        cc.arguments = @[ @"-o", sleeperStageExe, sleeperSrc ];
        [cc launch];
        [cc waitUntilExit];
        CHECK(cc.terminationStatus == 0);
        CHECK([fm copyItemAtPath:sleeperStageExe toPath:sleeperBackupExe error:NULL]);
      }
      pid_t busyStagePid = 0, busyBackupPid = 0;
      {
        char *const argv1[] = {(char *)sleeperStageExe.fileSystemRepresentation, NULL};
        char *const argv2[] = {(char *)sleeperBackupExe.fileSystemRepresentation, NULL};
        CHECK(posix_spawn(&busyStagePid, argv1[0], NULL, NULL, argv1, *_NSGetEnviron()) == 0);
        CHECK(posix_spawn(&busyBackupPid, argv2[0], NULL, NULL, argv2, *_NSGetEnviron()) == 0);
      }
      usleep(100 * 1000);
      update_gc_staged(nil, nil);
      update_sweep_stray_apps(nil);
      CHECK([fm fileExistsAtPath:busyStageBundle]);
      CHECK([fm fileExistsAtPath:busyBackupBundle]);
      kill(busyStagePid, SIGKILL);
      kill(busyBackupPid, SIGKILL);
      waitpid(busyStagePid, NULL, 0);
      waitpid(busyBackupPid, NULL, 0);
      update_gc_staged(nil, nil);
      update_sweep_stray_apps(nil);
      CHECK(![fm fileExistsAtPath:busyStage]);
      CHECK(![fm fileExistsAtPath:busyBackupBundle]);

      // The backup root or stage root a symlink (redirected elsewhere): nothing behind either is removed.
      NSString *elsewhere = [tmpRoot stringByAppendingPathComponent:@"elsewhere"];
      NSString *behind = [elsewhere stringByAppendingPathComponent:@"1194/backup.app"];
      bundle(behind, own);
      NSString *backupRoot = [stateDir stringByAppendingPathComponent:@"backup"];
      CHECK([fm removeItemAtPath:backupRoot error:NULL]);
      CHECK([fm createSymbolicLinkAtPath:backupRoot withDestinationPath:elsewhere error:NULL]);

      NSString *elsewhereStage = [tmpRoot stringByAppendingPathComponent:@"elsewhere-stage"];
      NSString *behindStage = [elsewhereStage stringByAppendingPathComponent:@"stage-2147483647-6/Target.app"];
      bundle(behindStage, own);
      CHECK([fm removeItemAtPath:stageRoot error:NULL]);
      CHECK([fm createSymbolicLinkAtPath:stageRoot withDestinationPath:elsewhereStage error:NULL]);

      CHECK(!update_startup_check());
      CHECK([fm fileExistsAtPath:behind]);
      CHECK([fm fileExistsAtPath:behindStage]);

      // Even a symlinked state directory itself is left untouched.
      NSString *savedStateDir = fake_updater_state_dir;
      NSString *symStateDir = [tmpRoot stringByAppendingPathComponent:@"state-link"];
      CHECK([fm createSymbolicLinkAtPath:symStateDir withDestinationPath:savedStateDir error:NULL]);
      fake_updater_state_dir = symStateDir;
      CHECK(!update_startup_check());
      CHECK([fm fileExistsAtPath:behind]);
      fake_updater_state_dir = savedStateDir;
      [fm removeItemAtPath:symStateDir error:NULL];

      [fm removeItemAtPath:stageRoot error:NULL];
      [fm removeItemAtPath:elsewhereStage error:NULL];
      [fm removeItemAtPath:backupRoot error:NULL];
      [fm removeItemAtPath:elsewhere error:NULL];
      [fm removeItemAtPath:[stateDir stringByAppendingPathComponent:@"downloads"] error:NULL];
      [fm removeItemAtPath:leasedStage error:NULL];
      [fm removeItemAtPath:update_pending_apply_path() error:NULL];
      [fm removeItemAtPath:pendingStage error:NULL];
      [fm createDirectoryAtPath:stageRoot withIntermediateDirectories:YES attributes:nil error:NULL];
    }
    CHECK([@"{\"phase\":\"committed\",\"currentBuild\":1200,\"trialBuild\":0,\"trialPid\":0}"
        writeToFile:journalPath
         atomically:YES
           encoding:NSUTF8StringEncoding
              error:NULL]);
    CHECK(!update_startup_check());
    CHECK(updater_spawn_calls.count == 0);

    // Active watched trial for THIS process (`trialBuild == cur && trialPid == getpid()`) MUST NOT spawn recover!
    NSString *activeTrialJson = [NSString
        stringWithFormat:@"{\"phase\":\"trial\",\"currentBuild\":1199,\"trialBuild\":1200,\"trialPid\":%d,\"targetPath\":\"%@\"}",
                         (int)getpid(), targetPath];
    CHECK([activeTrialJson writeToFile:journalPath atomically:YES encoding:NSUTF8StringEncoding error:NULL]);
    CHECK(!update_startup_check());
    CHECK(updater_spawn_calls.count == 0);

    // The same trial with no PID known: left alone while a helper watches it, else handed to `recover` (which writes
    // this process down as the trial's, so that one that dies is rolled back at the next start).
    NSString *noPidJson = [activeTrialJson stringByReplacingOccurrencesOfString:[NSString stringWithFormat:@"\"trialPid\":%d", (int)getpid()]
                                                                     withString:@"\"trialPid\":0"];
    CHECK([noPidJson writeToFile:journalPath atomically:YES encoding:NSUTF8StringEncoding error:NULL]);
    updater_accept_should_reject = YES;
    int held = open([stateDir stringByAppendingPathComponent:@"updater.lock"].fileSystemRepresentation, O_CREAT | O_RDWR, 0644);
    CHECK(held >= 0 && flock(held, LOCK_EX | LOCK_NB) == 0);
    CHECK(!update_startup_check());
    CHECK(updater_spawn_calls.count == 0);
    close(held);
    CHECK(!update_startup_check());
    CHECK(updater_spawn_calls.count == 1 && [updater_spawn_calls[0][@"args"][0] isEqualToString:@"recover"]);
    updater_accept_should_reject = NO;

    // Interrupted `swapping`: spawns `recover --caller-pid --reopen 1 --accept-file`; exits cleanly when handoff accepted.
    [updater_spawn_calls removeAllObjects];
    reset_termination();
    updater_accept_should_reject = NO;
    CHECK([@"{\"phase\":\"swapping\",\"currentBuild\":1200,\"trialBuild\":1201,\"trialPid\":0}"
        writeToFile:journalPath
         atomically:YES
           encoding:NSUTF8StringEncoding
              error:NULL]);
    CHECK(update_startup_check());
    CHECK(updater_spawn_calls.count == 1);
    CHECK(updater_terminate_calls == 1);
    NSArray<NSString *> *recArgs = updater_spawn_calls[0][@"args"];
    CHECK([recArgs[0] isEqualToString:@"recover"] && [recArgs containsObject:@"--caller-pid"] &&
          [recArgs containsObject:@"--accept-file"]);
    CHECK([updater_spawn_calls[0][@"exe"] hasPrefix:[stateDir stringByAppendingPathComponent:@"bin/updater-1200"]]);

    // When recover cleans in-place (does not signal handoff), startup continues without terminating.
    [updater_spawn_calls removeAllObjects];
    reset_termination();
    updater_accept_should_reject = YES;
    CHECK(!update_startup_check());
    CHECK(updater_spawn_calls.count == 1);
    CHECK(updater_terminate_calls == 0 && !mac_quitting);
    updater_accept_should_reject = NO;

    // 2. Quit-time update writes `pending-apply.json` without touching target; next startup hands off to `apply-mac --reopen 1`.
    [updater_spawn_calls removeAllObjects];
    reset_termination();
    CHECK([@"{\"phase\":\"committed\",\"currentBuild\":1200,\"trialBuild\":0,\"trialPid\":0}"
        writeToFile:journalPath
         atomically:YES
           encoding:NSUTF8StringEncoding
              error:NULL]);
    update_applying_now = NO;
    system_powering_off = NO;
    update_phase = @"ready";
    update_staged = [NSURL fileURLWithPath:stagedApp];
    update_staged_build = 1205;
    MBAppDelegate *del = [MBAppDelegate new];
    [del applicationWillTerminate:[NSNotification notificationWithName:NSApplicationWillTerminateNotification
                                                                object:nil]];
    // Quit-time update MUST NOT spawn helper during quit; it persists `pending-apply.json`.
    CHECK(updater_spawn_calls.count == 0);
    CHECK([fm fileExistsAtPath:update_pending_apply_path()]);
    // Next launch consumes `pending-apply.json` and hands off to `apply-mac --reopen 1 --accept-file`.
    update_applying_now = NO;
    reset_termination();
    CHECK(update_startup_check());
    CHECK(![fm fileExistsAtPath:update_pending_apply_path()]);
    CHECK(updater_spawn_calls.count == 1);
    CHECK(updater_terminate_calls == 1);
    NSArray<NSString *> *deferArgs = updater_spawn_calls[0][@"args"];
    CHECK([deferArgs[0] isEqualToString:@"apply-mac"] && [deferArgs containsObject:@"--accept-file"]);
    NSUInteger deferReopenIdx = [deferArgs indexOfObject:@"--reopen"];
    CHECK(deferReopenIdx != NSNotFound && deferReopenIdx + 1 < deferArgs.count &&
          [deferArgs[deferReopenIdx + 1] isEqualToString:@"1"]);

    // 3. First-frame commit-health: blocked until `mb_host_update_mark_ready()`, blocked on mismatched targetPath,
    //    blocked in child windows (`INVAR_WINDOW`), and fires once when ready + matching target.
    [updater_spawn_calls removeAllObjects];
    NSString *wrongTargetJson =
        @"{\"phase\":\"trial\",\"currentBuild\":1199,\"trialBuild\":1200,\"trialPid\":0,\"targetPath\":\"/Elsewhere/Other.app\"}";
    CHECK([wrongTargetJson writeToFile:journalPath atomically:YES encoding:NSUTF8StringEncoding error:NULL]);
    // Error page rendered (`update_app_ready == NO`) MUST NOT commit health!
    update_app_ready = NO;
    update_health_sent = NO;
    update_commit_health_once();
    CHECK(!update_health_sent && updater_spawn_calls.count == 0);

    // Even once app is ready, a copy at a different bundle path MUST NOT commit health for another target!
    mb_host_update_mark_ready();
    update_health_sent = NO;
    update_commit_health_once();
    CHECK(updater_spawn_calls.count == 0);

    // Child window (`INVAR_WINDOW=1`) MUST NOT commit health!
    CHECK([activeTrialJson writeToFile:journalPath atomically:YES encoding:NSUTF8StringEncoding error:NULL]);
    setenv("INVAR_WINDOW", "1", 1);
    update_health_sent = NO;
    update_commit_health_once();
    CHECK(!update_health_sent && updater_spawn_calls.count == 0);
    unsetenv("INVAR_WINDOW");

    // Normal ready window at matching targetPath commits health once with `--bundle-path` (no `--allow-cold-commit`).
    update_health_sent = NO;
    updater_spawn_sem = dispatch_semaphore_create(0);
    update_commit_health_once();
    CHECK(dispatch_semaphore_wait(updater_spawn_sem, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC)) == 0);
    updater_spawn_sem = nil;
    CHECK(updater_spawn_calls.count == 1);
    NSArray<NSString *> *healthArgs = updater_spawn_calls[0][@"args"];
    CHECK(![updater_spawn_calls[0][@"detached"] boolValue]);
    CHECK([healthArgs[0] isEqualToString:@"commit-health"] && [healthArgs containsObject:@"--bundle-path"] &&
          ![healthArgs containsObject:@"--allow-cold-commit"]);
    // Second frame call must be a no-op.
    update_commit_health_once();
    CHECK(updater_spawn_calls.count == 1);

    // Opened by its person between the updater's swap and its `trial`: the one frame there is reads `swapping`, and the
    // health is told once the trial is written down. The updater lets its lock go right after it wrote that: `late` 0,
    // between two looks of the host's; 1, between the host's read of the journal and its look at the lock. 2: the
    // updater was cut off (its lock free): the journal is not read on and on, whatever it says later.
    NSString *swappingJson = [activeTrialJson stringByReplacingOccurrencesOfString:@"\"trial\"" withString:@"\"swapping\""];
    NSString *lockPath = [stateDir stringByAppendingPathComponent:@"updater.lock"];
    for (int late = 0; late <= 2; late++) {
      [updater_spawn_calls removeAllObjects];
      CHECK([swappingJson writeToFile:journalPath atomically:YES encoding:NSUTF8StringEncoding error:NULL]);
      CHECK([update_read_journal()[@"phase"] isEqualToString:@"swapping"]);
      int swapLock = open(lockPath.fileSystemRepresentation, O_RDWR | O_CREAT, 0600);
      CHECK(swapLock >= 0 && (late == 2 || flock(swapLock, LOCK_EX | LOCK_NB) == 0));
      void (^trialWritten)(void) = ^{
        CHECK([activeTrialJson writeToFile:journalPath atomically:YES encoding:NSUTF8StringEncoding error:NULL]);
        close(swapLock);
      };
      update_health_sent = NO;
      updater_spawn_sem = dispatch_semaphore_create(0);
      if (late == 1) before_lock_probe = trialWritten;
      update_commit_health_once();
      if (late != 1) {
        CHECK(updater_spawn_calls.count == 0);
        trialWritten();
      }
      BOOL told = NO;
      for (double end = mb_now_ms() + (late == 2 ? 300 : 2000); !told && mb_now_ms() < end;) {
        CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.01, false);
        told = dispatch_semaphore_wait(updater_spawn_sem, DISPATCH_TIME_NOW) == 0;
      }
      updater_spawn_sem = nil;
      if (late == 2) {
        CHECK(!told && updater_spawn_calls.count == 0);
      } else {
        CHECK(told && updater_spawn_calls.count == 1 &&
              [updater_spawn_calls[0][@"args"][0] isEqualToString:@"commit-health"]);
      }
    }

    // 4. Quarantined builds in `badBuilds` are skipped quietly before download (stays idle, never flashes downloading,
    //    and checks/logs off the main thread).
    [updater_spawn_calls removeAllObjects];
    CHECK([@"{\"phase\":\"idle\",\"currentBuild\":1200,\"badBuilds\":[1209]}"
        writeToFile:journalPath
         atomically:YES
           encoding:NSUTF8StringEncoding
              error:NULL]);
    update_applying_now = NO;
    update_working = NO;
    update_phase = @"idle";
    update_error = @"";
    atomic_store(&state_dir_on_main, 0);
    atomic_store(&state_dir_off_main, 0);
    mb_host_update_fetch(mb_string_from_ns(@"https://example.invalid/app-0.1.1209-arm64-mac.zip"),
                         mb_string_from_ns(@"0"), 1024.0,
                         mb_string_from_ns(@"app-0.1.1209-arm64-mac.zip"), 0, mb_string_from_ns(@""));
    CHECK([update_phase isEqualToString:@"idle"] && update_working && update_error.length == 0);
    CHECK(atomic_load(&state_dir_on_main) == 0);
    drain_update_working();
    CHECK([update_phase isEqualToString:@"idle"] && !update_working && update_error.length == 0);
    CHECK(atomic_load(&state_dir_on_main) == 0 && atomic_load(&state_dir_off_main) > 0);
    // The person's press (now) immediately enters downloading for that build, then settles failed/quarantined off main.
    atomic_store(&state_dir_on_main, 0);
    atomic_store(&state_dir_off_main, 0);
    mb_host_update_fetch(mb_string_from_ns(@"https://example.invalid/app-0.1.1209-arm64-mac.zip"),
                         mb_string_from_ns(@"0"), 1024.0,
                         mb_string_from_ns(@"app-0.1.1209-arm64-mac.zip"), 1, mb_string_from_ns(@""));
    CHECK([update_phase isEqualToString:@"downloading"] && update_working);
    CHECK(atomic_load(&state_dir_on_main) == 0);
    drain_update_working();
    CHECK([update_phase isEqualToString:@"failed"] && !update_working &&
          [update_error isEqualToString:@"quarantined"] && [update_file isEqualToString:@"app-0.1.1209-arm64-mac.zip"]);
    CHECK(atomic_load(&state_dir_on_main) == 0 && atomic_load(&state_dir_off_main) > 0);
    // A later check of its own leaves what the press was told (as Linux and Windows do), never offering the build again.
    atomic_store(&state_dir_on_main, 0);
    atomic_store(&state_dir_off_main, 0);
    mb_host_update_fetch(mb_string_from_ns(@"https://example.invalid/app-0.1.1209-arm64-mac.zip"),
                         mb_string_from_ns(@"0"), 1024.0,
                         mb_string_from_ns(@"app-0.1.1209-arm64-mac.zip"), 0, mb_string_from_ns(@""));
    CHECK([update_phase isEqualToString:@"failed"] && update_working && [update_error isEqualToString:@"quarantined"]);
    CHECK(atomic_load(&state_dir_on_main) == 0);
    drain_update_working();
    CHECK([update_phase isEqualToString:@"failed"] && !update_working && [update_error isEqualToString:@"quarantined"]);
    CHECK(atomic_load(&state_dir_on_main) == 0 && atomic_load(&state_dir_off_main) > 0);
    // Branch B must not overwrite an in-flight apply/quit (`update_applying_now` / `installing`).
    update_phase = @"ready";
    update_error = @"";
    update_file = @"app-0.1.1208-arm64-mac.zip";
    update_applying_now = NO;
    atomic_store(&state_dir_on_main, 0);
    atomic_store(&state_dir_off_main, 0);
    state_dir_entered = dispatch_semaphore_create(0);
    state_dir_gate = dispatch_semaphore_create(0);
    atomic_store(&state_dir_block_once, 1);
    mb_host_update_fetch(mb_string_from_ns(@"https://example.invalid/app-0.1.1209-arm64-mac.zip"),
                         mb_string_from_ns(@"0"), 1024.0,
                         mb_string_from_ns(@"app-0.1.1209-arm64-mac.zip"), 1, mb_string_from_ns(@""));
    CHECK(update_working && [update_phase isEqualToString:@"downloading"]);
    CHECK(dispatch_semaphore_wait(state_dir_entered, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC)) == 0);
    update_applying_now = YES;
    update_phase = @"installing";
    dispatch_semaphore_signal(state_dir_gate);
    drain_update_working();
    state_dir_entered = nil;
    state_dir_gate = nil;
    CHECK(!update_working && [update_phase isEqualToString:@"installing"]);
    CHECK(![update_error isEqualToString:@"quarantined"]);
    CHECK(atomic_load(&state_dir_on_main) == 0 && atomic_load(&state_dir_off_main) > 0);
    update_applying_now = NO;
    update_phase = @"idle";
    update_error = @"";
    update_file = @"";

    // 4b. Branch C (real download path) switches to downloading synchronously for manual requests, resolves `downloads`
    //     dir off the main thread, and completes failed after 404.
    {
      scripted_server s404 = {.count = 1,
                              .answers = {"HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\nConnection: close\r\n\r\n"}};
      pthread_t th404;
      NSURL *u404 = scripted_start(&s404, &th404);
      update_working = NO;
      update_phase = @"idle";
      update_error = @"";
      update_staged = nil;
      update_staged_build = 0;
      update_left_at = 0;
      atomic_store(&state_dir_on_main, 0);
      atomic_store(&state_dir_off_main, 0);
      mb_host_update_fetch(mb_string_from_ns(u404.absoluteString), mb_string_from_ns(@"0"), 1024.0,
                           mb_string_from_ns(@"app-0.1.1210-arm64-mac.zip"), 1, mb_string_from_ns(@""));
      CHECK(update_working && [update_phase isEqualToString:@"downloading"]);
      CHECK(atomic_load(&state_dir_on_main) == 0);
      drain_update_working();
      pthread_join(th404, NULL);
      CHECK(!update_working && [update_phase isEqualToString:@"failed"] && [update_error isEqualToString:@"status 404"]);
      CHECK(atomic_load(&state_dir_on_main) == 0 && atomic_load(&state_dir_off_main) > 0);
      update_phase = @"idle";
      update_error = @"";
      update_file = @"";
    }

    // 5. NSWorkspaceWillPowerOffNotification blocks apply/quit, and clears after timeout if shutdown was cancelled.
    [updater_spawn_calls removeAllObjects];
    update_applying_now = NO;
    update_phase = @"ready";
    update_staged = [NSURL fileURLWithPath:stagedApp];
    update_staged_build = 1206;
    [NSWorkspace.sharedWorkspace.notificationCenter postNotificationName:NSWorkspaceWillPowerOffNotification
                                                                  object:NSWorkspace.sharedWorkspace];
    CHECK(system_powering_off == YES);
    [del applicationWillTerminate:[NSNotification notificationWithName:NSApplicationWillTerminateNotification
                                                                object:nil]];
    CHECK(![fm fileExistsAtPath:update_pending_apply_path()]);
    mb_host_update_apply(mb_string_from_ns(@""));
    CHECK(updater_spawn_calls.count == 0);
    // Simulate >30s elapsed after cancelled shutdown -> guard auto-clears.
    system_powering_off_at = mb_now_ms() - 31000.0;
    CHECK(!update_powering_off_now());

    // 6. mb_host_update_apply preflight rejection keeps app open; acceptance terminates app & suppresses quit-apply.
    [updater_spawn_calls removeAllObjects];
    reset_termination();
    updater_accept_should_reject = YES;
    update_applying_now = NO;
    update_reopens = NO;
    update_phase = @"ready";
    update_staged = [NSURL fileURLWithPath:stagedApp];
    update_staged_build = 1207;
    updater_spawn_sem = dispatch_semaphore_create(0);
    mb_host_update_apply(mb_string_from_ns(@""));
    // (its helper still checking it: not handed to the update yet, hostapi::relaunch's as it was)
    CHECK(!update_reopens);
    CHECK(dispatch_semaphore_wait(updater_spawn_sem, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC)) == 0);
    updater_spawn_sem = nil;
    // Drain main queue until failure handler runs (bounded wait instead of a fixed 50ms window).
    for (int i = 0; i < 100 && (update_applying_now || ![update_phase isEqualToString:@"failed"]); i++) {
      CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.02, false);
    }
    CHECK(updater_spawn_calls.count == 1);
    CHECK(updater_terminate_calls == 0 && !mac_quitting);
    CHECK(!update_applying_now && [update_phase isEqualToString:@"failed"]);
    // (the apply failed: hostapi::relaunch runs the app again itself, its shell started and this one quitting)
    CHECK(!update_reopens);
    {
      BOOL saved_quitting = mac_quitting, saved_asked = relaunch_asked;
      mac_quitting = NO;
      relaunch_asked = NO;
      relaunch_spawns = relaunch_quits = 0;
      CHECK(mb_host_windows(14, 0, NULL) == 1);
      CHECK(relaunch_spawns == 1 && !strcmp(relaunch_spawned_sh, "/bin/sh"));
      for (int i = 0; i < 100 && relaunch_quits == 0; i++) CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.02, false);
      CHECK(relaunch_quits == 1);
      CHECK(mb_host_windows(14, 0, NULL) == 0 && relaunch_spawns == 1);
      mac_quitting = saved_quitting;
      relaunch_asked = saved_asked;
    }

    // Now helper accepts preflight -> app terminates and subsequent quit does NOT write pending-apply.json.
    [updater_spawn_calls removeAllObjects];
    reset_termination();
    updater_accept_should_reject = NO;
    update_applying_now = NO;
    update_phase = @"ready";
    update_staged = [NSURL fileURLWithPath:stagedApp];
    update_staged_build = 1208;
    updater_spawn_sem = dispatch_semaphore_create(0);
    mb_host_update_apply(mb_string_from_ns(@""));
    CHECK(dispatch_semaphore_wait(updater_spawn_sem, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC)) == 0);
    updater_spawn_sem = nil;
    for (int i = 0; i < 100 && updater_terminate_calls == 0; i++) {
      CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.02, false);
    }
    CHECK(updater_spawn_calls.count == 1);
    CHECK(updater_terminate_calls == 1);
    CHECK(update_reopens);  // (handed to its helper as this one quits: hostapi::relaunch leaves it to it)
    update_reopens = NO;
    NSArray<NSString *> *applyArgs = updater_spawn_calls[0][@"args"];
    CHECK([applyArgs[0] isEqualToString:@"apply-mac"] && [applyArgs containsObject:@"--accept-file"]);
    [del applicationWillTerminate:[NSNotification notificationWithName:NSApplicationWillTerminateNotification
                                                                object:nil]];
    CHECK(![fm fileExistsAtPath:update_pending_apply_path()]);

    update_quit_after_handoff();
    CHECK(updater_terminate_calls == 1);  // Already terminated.

    // 6b. Refused for a quarantine mark that stays (the helper's status 3): the app is told that status, and the package
    //     is kept, so that neither an open app's checks nor one opened again and again downloads or tries it for a day.
    {
      NSDictionary * (^said)(void) = ^NSDictionary * {
        return [NSJSONSerialization
            JSONObjectWithData:[mb_ns_from_string(mb_host_update_state()) dataUsingEncoding:NSUTF8StringEncoding]
                       options:0
                         error:NULL];
      };
      NSString *leftName = @"app-0.1.1209-arm64-mac.zip";
      void (^fetch)(int32_t) = ^(int32_t now) {
        mb_host_update_fetch(mb_string_from_ns(@"file:///nonexistent/app.zip"), mb_string_from_ns(@"00"), 1,
                             mb_string_from_ns(leftName), now, mb_string_from_ns(@""));
      };
      NSString *leftStage = [stageRoot stringByAppendingPathComponent:@"stage-2147483647-209"];
      NSString *leftApp = [leftStage stringByAppendingPathComponent:MB_MAC_UPDATER_STAGED_NAME];
      void (^unpack)(void) = ^{
        CHECK([fm createDirectoryAtPath:[leftApp stringByAppendingPathComponent:@"Contents"]
            withIntermediateDirectories:YES
                             attributes:nil
                                  error:NULL]);
        CHECK(([@{@"CFBundleIdentifier" : (MB_MAC_UPDATER_BUNDLE_ID()), @"CFBundleVersion" : @"1209"}
            writeToFile:[leftApp stringByAppendingPathComponent:@"Contents/Info.plist"]
             atomically:YES]));
      };
      unpack();
      CHECK([@"{\"phase\":\"committed\",\"currentBuild\":1200,\"trialBuild\":0,\"trialPid\":0}"
          writeToFile:journalPath
           atomically:YES
             encoding:NSUTF8StringEncoding
                error:NULL]);
      updater_accept_should_reject = YES;
      updater_accept_status = 3;

      // the person's press
      [updater_spawn_calls removeAllObjects];
      reset_termination();
      update_applying_now = NO;
      update_phase = @"ready";
      update_file = leftName;
      update_staged = [NSURL fileURLWithPath:leftApp];
      update_staged_build = 1209;
      mb_host_update_apply(mb_string_from_ns(@""));
      for (int i = 0; i < 100 && ![update_phase isEqualToString:@"failed"]; i++)
        CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.02, false);
      CHECK(updater_spawn_calls.count == 1 && updater_terminate_calls == 0);
      CHECK([said()[@"phase"] isEqualToString:@"failed"] && [said()[@"code"] intValue] == 3);

      // (opened again as a run that knows nothing yet; what it made up of the last is let go)
      void (^open_again)(void) = ^{
        update_phase = @"idle";
        update_file = @"";
        update_error = @"";
        update_staged = nil;
        update_staged_build = 0;
        update_left_at = 0;
        update_applying_now = NO;
        [updater_spawn_calls removeAllObjects];
        CHECK(!update_startup_check());
      };
      for (int run = 0; run < 3; run++) {
        atomic_store(&state_dir_on_main, 0);
        atomic_store(&state_dir_off_main, 0);
        atomic_store(&watch_file_exists_on_main, 0);
        atomic_store(&watch_file_exists_off_main, 0);
        watch_file_exists_path = leftApp;
        for (int i = 0; i < 48; i++) fetch(0);
        drain_update_working();
        watch_file_exists_path = nil;
        CHECK(atomic_load(&state_dir_on_main) == 0 && atomic_load(&state_dir_off_main) == 0);
        CHECK(atomic_load(&watch_file_exists_on_main) == 0 && atomic_load(&watch_file_exists_off_main) > 0);
        CHECK([update_phase isEqualToString:@"failed"] && !update_working);
        CHECK([fm fileExistsAtPath:leftApp]);
        [del applicationWillTerminate:[NSNotification notificationWithName:NSApplicationWillTerminateNotification
                                                                    object:nil]];
        open_again();
        CHECK(updater_spawn_calls.count == 0);
        CHECK([said()[@"phase"] isEqualToString:@"failed"] && [said()[@"code"] intValue] == 3);
        CHECK([said()[@"file"] isEqualToString:leftName]);
      }

      // the person asks for it: returns immediately on main while disk checks and pending-apply removal run off main,
      // then turns ready from the package kept; put off to the next start, it is refused there too, and kept again
      atomic_store(&state_dir_on_main, 0);
      atomic_store(&state_dir_off_main, 0);
      atomic_store(&watch_file_exists_on_main, 0);
      atomic_store(&watch_file_exists_off_main, 0);
      watch_file_exists_path = leftApp;
      watch_file_exists_entered = dispatch_semaphore_create(0);
      watch_file_exists_gate = dispatch_semaphore_create(0);
      atomic_store(&watch_file_exists_block_once, 1);
      fetch(1);
      CHECK(update_working && [update_phase isEqualToString:@"failed"]);
      CHECK(atomic_load(&state_dir_on_main) == 0 && atomic_load(&watch_file_exists_on_main) == 0);
      CHECK(dispatch_semaphore_wait(watch_file_exists_entered, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC)) == 0);
      CHECK(update_working && [update_phase isEqualToString:@"failed"]);
      dispatch_semaphore_signal(watch_file_exists_gate);
      drain_update_working();
      watch_file_exists_path = nil;
      watch_file_exists_entered = nil;
      watch_file_exists_gate = nil;
      CHECK(atomic_load(&watch_file_exists_on_main) == 0 && atomic_load(&watch_file_exists_off_main) == 1);
      CHECK(atomic_load(&state_dir_on_main) == 0 && atomic_load(&state_dir_off_main) > 0);
      CHECK([said()[@"phase"] isEqualToString:@"ready"] && [said()[@"code"] intValue] == 0 && !update_working &&
            update_left_at == 0);
      [del applicationWillTerminate:[NSNotification notificationWithName:NSApplicationWillTerminateNotification
                                                                  object:nil]];
      open_again();
      CHECK(updater_spawn_calls.count == 1 && updater_terminate_calls == 0);
      CHECK([said()[@"phase"] isEqualToString:@"failed"] && [said()[@"code"] intValue] == 3);
      CHECK([fm fileExistsAtPath:leftApp]);
      for (int i = 0; i < 48; i++) fetch(0);
      drain_update_working();
      CHECK([update_phase isEqualToString:@"failed"] && !update_working);
      open_again();
      CHECK(updater_spawn_calls.count == 0);

      // a record that names no file: known by its build in memory (zero disk I/O), and kept as well
      update_write_pending_apply(leftApp, targetPath, 1209, @"", NSDate.date.timeIntervalSince1970 - 10);
      open_again();
      CHECK([said()[@"file"] isEqualToString:@""]);
      atomic_store(&state_dir_on_main, 0);
      atomic_store(&state_dir_off_main, 0);
      atomic_store(&watch_file_exists_on_main, 0);
      atomic_store(&watch_file_exists_off_main, 0);
      watch_file_exists_path = leftApp;
      fetch(0);
      drain_update_working();
      watch_file_exists_path = nil;
      CHECK(atomic_load(&state_dir_on_main) == 0 && atomic_load(&state_dir_off_main) == 0);
      CHECK(atomic_load(&watch_file_exists_on_main) == 0 && atomic_load(&watch_file_exists_off_main) > 0);
      CHECK([update_phase isEqualToString:@"failed"] && !update_working && [said()[@"file"] isEqualToString:leftName]);

      // the person asks for it, and it ends another way: that is said, and nothing of the mark at the next start
      atomic_store(&state_dir_on_main, 0);
      atomic_store(&state_dir_off_main, 0);
      fetch(1);
      CHECK(update_working);
      drain_update_working();
      CHECK(atomic_load(&state_dir_on_main) == 0 && atomic_load(&state_dir_off_main) > 0);
      CHECK([update_phase isEqualToString:@"ready"] && !update_working && update_left_at == 0);
      CHECK(![fm fileExistsAtPath:update_pending_apply_path()]);
      updater_accept_status = 1;
      mb_host_update_apply(mb_string_from_ns(@""));
      for (int i = 0; i < 100 && ![update_phase isEqualToString:@"failed"]; i++)
        CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.02, false);
      CHECK([said()[@"phase"] isEqualToString:@"failed"] && [said()[@"code"] intValue] == 1);
      open_again();
      CHECK(updater_spawn_calls.count == 0 && [said()[@"code"] intValue] != 3 && ![update_phase isEqualToString:@"failed"]);
      updater_accept_status = 3;
      unpack();

      // a day later it is tried once more; refused for another reason, it is let go as any other build
      update_write_pending_apply(leftApp, targetPath, 1209, leftName, NSDate.date.timeIntervalSince1970 - 90000);
      open_again();
      CHECK(updater_spawn_calls.count == 1 && [fm fileExistsAtPath:leftApp]);
      updater_accept_status = 1;
      update_write_pending_apply(leftApp, targetPath, 1209, leftName, NSDate.date.timeIntervalSince1970 - 90000);
      open_again();
      CHECK(updater_spawn_calls.count == 1 && ![fm fileExistsAtPath:update_pending_apply_path()]);
      CHECK(![fm fileExistsAtPath:leftStage]);
      updater_accept_should_reject = NO;
      updater_accept_status = 0;
      [updater_spawn_calls removeAllObjects];
      reset_termination();
    }

    // 7. OS minimum version check & release filename build parser.
    CHECK(update_os_satisfies(@"12.0"));
    CHECK(!update_os_satisfies(@"99.0"));
    CHECK(update_build_from_filename(@"app-0.1.12684-arm64-mac.zip") == 12684);
    CHECK(update_build_from_filename(@"app-beta-12684-arm64-mac.zip") == 12684);
    CHECK(update_build_from_filename(@"custom.zip") == 0);

    // 8. `update_gc_staged` refuses to follow symlinks out of the staging root (put a real matching bundle + dead lease
    //    behind the symlink so following links would actually delete it and fail the assertion).
    NSString *externalDir = [tmpRoot stringByAppendingPathComponent:@"external-precious"];
    NSString *externalBundle = [externalDir stringByAppendingPathComponent:@"next.bundle"];
    NSString *externalFile = [externalDir stringByAppendingPathComponent:@"keep.txt"];
    CHECK([fm createDirectoryAtPath:[externalBundle stringByAppendingPathComponent:@"Contents"]
        withIntermediateDirectories:YES
                         attributes:nil
                              error:NULL]);
    CHECK(([@{@"CFBundleIdentifier" : (MB_MAC_UPDATER_BUNDLE_ID()), @"CFBundleVersion" : @"1199"}
        writeToFile:[externalBundle stringByAppendingPathComponent:@"Contents/Info.plist"]
         atomically:YES]));
    CHECK([@"2147483647 1\n"
        writeToFile:[externalDir stringByAppendingPathComponent:MB_MAC_UPDATER_STAGE_LEASE]
         atomically:YES
           encoding:NSUTF8StringEncoding
              error:NULL]);
    CHECK([@"do-not-delete" writeToFile:externalFile atomically:YES encoding:NSUTF8StringEncoding error:NULL]);
    NSString *symStage = [stageRoot stringByAppendingPathComponent:@"stage-42-101"];
    [fm removeItemAtPath:symStage error:NULL];
    CHECK([fm createSymbolicLinkAtPath:symStage withDestinationPath:externalDir error:NULL]);
    update_gc_staged(nil, nil);
    CHECK([fm fileExistsAtPath:externalFile]);
    CHECK([fm fileExistsAtPath:externalBundle]);
    [fm removeItemAtPath:symStage error:NULL];

    // 9. Another installation (different `targetPath`) MUST NOT consume `pending-apply.json` or GC its staged dir.
    [updater_spawn_calls removeAllObjects];
    reset_termination();
    CHECK([@"{\"phase\":\"committed\",\"currentBuild\":1200,\"trialBuild\":0,\"trialPid\":0}"
        writeToFile:journalPath
         atomically:YES
           encoding:NSUTF8StringEncoding
              error:NULL]);
    NSString *otherStageDir = [stageRoot stringByAppendingPathComponent:@"stage-42-102"];
    NSString *otherStageApp = [otherStageDir stringByAppendingPathComponent:@"Other.app"];
    CHECK([fm createDirectoryAtPath:[otherStageApp stringByAppendingPathComponent:@"Contents"]
        withIntermediateDirectories:YES
                         attributes:nil
                              error:NULL]);
    CHECK(([@{@"CFBundleIdentifier" : (MB_MAC_UPDATER_BUNDLE_ID()), @"CFBundleVersion" : @"1210"}
        writeToFile:[otherStageApp stringByAppendingPathComponent:@"Contents/Info.plist"]
         atomically:YES]));
    NSDictionary *otherPa = @{
      @"stagedPath" : otherStageApp,
      @"targetPath" : [tmpRoot stringByAppendingPathComponent:@"AnotherCopy.app"],
      @"build" : @1210,
      @"prevBuild" : @1200,
    };
    NSData *otherPaData = [NSJSONSerialization dataWithJSONObject:otherPa options:0 error:NULL];
    CHECK(otherPaData && [otherPaData writeToFile:update_pending_apply_path() atomically:YES]);
    update_applying_now = NO;
    CHECK(!update_startup_check());
    CHECK(updater_spawn_calls.count == 0);
    CHECK([fm fileExistsAtPath:update_pending_apply_path()]);
    CHECK([fm fileExistsAtPath:otherStageApp]);
    [fm removeItemAtPath:update_pending_apply_path() error:NULL];

    // 10. Standalone macOS app WITHOUT a bundled helper (`MB_MAC_UPDATER_HELPER_CONFIGURED() == NO`):
    //     both `mb_host_update_apply` and quit-time `update_apply_at_quit` fall back to atomic in-place replace,
    //     advancing the replaced `.app` bundle mtime and refreshing LaunchServices even when archives share
    //     identical deterministic timestamps (e.g. 1980-01-01) or swap within the same second.
    fake_updater_helper_configured = NO;
    fake_updater_helper = @"";
    [updater_spawn_calls removeAllObjects];
    [ls_registered removeAllObjects];
    reset_termination();
    updater_reopen_calls = 0;
    updater_reopen_app_path = nil;
    NSString *targetMarker = [targetPath stringByAppendingPathComponent:@"version.txt"];
    CHECK([fm createDirectoryAtPath:[targetPath stringByAppendingPathComponent:@"Contents"]
        withIntermediateDirectories:YES
                         attributes:nil
                              error:NULL]);
    CHECK(([@{@"CFBundleIdentifier" : MB_MAC_UPDATER_BUNDLE_ID(), @"CFBundleVersion" : @"1200"}
        writeToFile:[targetPath stringByAppendingPathComponent:@"Contents/Info.plist"]
         atomically:YES]));
    CHECK([@"old-1200" writeToFile:targetMarker atomically:YES encoding:NSUTF8StringEncoding error:NULL]);
    NSString *saStageDir1 = [stageRoot stringByAppendingPathComponent:@"stage-standalone-apply"];
    NSString *saApp1 = [saStageDir1 stringByAppendingPathComponent:@"New.app"];
    CHECK([fm createDirectoryAtPath:[saApp1 stringByAppendingPathComponent:@"Contents"]
        withIntermediateDirectories:YES
                         attributes:nil
                              error:NULL]);
    CHECK(([@{@"CFBundleIdentifier" : MB_MAC_UPDATER_BUNDLE_ID(), @"CFBundleVersion" : @"1211"}
        writeToFile:[saApp1 stringByAppendingPathComponent:@"Contents/Info.plist"]
         atomically:YES]));
    CHECK([@"new-1211" writeToFile:[saApp1 stringByAppendingPathComponent:@"version.txt"]
                        atomically:YES
                          encoding:NSUTF8StringEncoding
                             error:NULL]);
    const time_t dosEpoch = 315561600;
    struct timespec dosTs[2] = {{dosEpoch, 0}, {dosEpoch, 0}};
    CHECK(utimensat(AT_FDCWD, targetPath.fileSystemRepresentation, dosTs, AT_SYMLINK_NOFOLLOW) == 0);
    CHECK(utimensat(AT_FDCWD, saApp1.fileSystemRepresentation, dosTs, AT_SYMLINK_NOFOLLOW) == 0);
    update_applying_now = NO;
    system_powering_off = NO;
    update_phase = @"ready";
    update_staged = [NSURL fileURLWithPath:saApp1];
    update_staged_build = 1211;
    updater_reopen_sem = dispatch_semaphore_create(0);
    mb_host_update_apply(mb_string_from_ns(@""));
    // Drain main runloop while background replace dispatches reopen+terminate to main queue.
    for (int i = 0; i < 40 && updater_reopen_calls == 0; i++) {
      CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.02, false);
    }
    updater_reopen_sem = nil;
    CHECK(updater_spawn_calls.count == 0);
    CHECK(updater_reopen_calls == 1 && [updater_reopen_app_path isEqualToString:targetPath]);
    CHECK(updater_terminate_calls == 1);
    CHECK([[NSString stringWithContentsOfFile:targetMarker encoding:NSUTF8StringEncoding error:NULL]
        isEqualToString:@"new-1211"]);
    CHECK(![fm fileExistsAtPath:saStageDir1]);
    struct stat saSt1;
    CHECK(lstat(targetPath.fileSystemRepresentation, &saSt1) == 0 && saSt1.st_mtimespec.tv_sec != dosEpoch);
    CHECK(ls_registered.count == 1 && [ls_registered[0] isEqualToString:targetPath]);

    // Quit-time fallback without helper replaces target in-place without writing an unconsumable `pending-apply.json`,
    // and strictly advances target mtime even when staged and target share the exact same second.
    NSString *saStageDir2 = [stageRoot stringByAppendingPathComponent:@"stage-standalone-quit"];
    NSString *saApp2 = [saStageDir2 stringByAppendingPathComponent:@"NewQuit.app"];
    CHECK([fm createDirectoryAtPath:[saApp2 stringByAppendingPathComponent:@"Contents"]
        withIntermediateDirectories:YES
                         attributes:nil
                              error:NULL]);
    CHECK(([@{@"CFBundleIdentifier" : MB_MAC_UPDATER_BUNDLE_ID(), @"CFBundleVersion" : @"1212"}
        writeToFile:[saApp2 stringByAppendingPathComponent:@"Contents/Info.plist"]
         atomically:YES]));
    CHECK([@"new-1212" writeToFile:[saApp2 stringByAppendingPathComponent:@"version.txt"]
                        atomically:YES
                          encoding:NSUTF8StringEncoding
                             error:NULL]);
    struct timespec sameTs[2] = {{saSt1.st_mtimespec.tv_sec, 0}, {saSt1.st_mtimespec.tv_sec, 0}};
    CHECK(utimensat(AT_FDCWD, saApp2.fileSystemRepresentation, sameTs, AT_SYMLINK_NOFOLLOW) == 0);
    update_applying_now = NO;
    update_phase = @"ready";
    update_staged = [NSURL fileURLWithPath:saApp2];
    update_staged_build = 1212;
    [del applicationWillTerminate:[NSNotification notificationWithName:NSApplicationWillTerminateNotification
                                                                object:nil]];
    CHECK(![fm fileExistsAtPath:update_pending_apply_path()]);
    CHECK([[NSString stringWithContentsOfFile:targetMarker encoding:NSUTF8StringEncoding error:NULL]
        isEqualToString:@"new-1212"]);
    CHECK(![fm fileExistsAtPath:saStageDir2]);
    struct stat saSt2;
    CHECK(lstat(targetPath.fileSystemRepresentation, &saSt2) == 0 &&
          saSt2.st_mtimespec.tv_sec > saSt1.st_mtimespec.tv_sec);
    CHECK(ls_registered.count == 2 && [ls_registered[1] isEqualToString:targetPath]);

    // 11. Explicitly configured helper missing on disk: fail closed on apply AND clear orphan `pending-apply.json` on startup.
    fake_updater_helper_configured = YES;
    fake_updater_helper = [tmpRoot stringByAppendingPathComponent:@"missing-helper"];
    [updater_spawn_calls removeAllObjects];
    reset_termination();
    updater_reopen_calls = 0;
    NSString *missStageDir = [stageRoot stringByAppendingPathComponent:@"stage-2147483647-99"];
    NSString *missApp = [missStageDir stringByAppendingPathComponent:MB_MAC_UPDATER_STAGED_NAME];
    CHECK([fm createDirectoryAtPath:[missApp stringByAppendingPathComponent:@"Contents"]
        withIntermediateDirectories:YES
                         attributes:nil
                              error:NULL]);
    CHECK(([@{@"CFBundleIdentifier" : MB_MAC_UPDATER_BUNDLE_ID(), @"CFBundleVersion" : @"1213"}
        writeToFile:[missApp stringByAppendingPathComponent:@"Contents/Info.plist"]
         atomically:YES]));
    update_applying_now = NO;
    update_phase = @"ready";
    update_staged = [NSURL fileURLWithPath:missApp];
    update_staged_build = 1213;
    mb_host_update_apply(mb_string_from_ns(@""));
    for (int i = 0; i < 40 && ![update_phase isEqualToString:@"failed"]; i++) {
      CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.02, false);
    }
    CHECK([update_phase isEqualToString:@"failed"] && [update_error containsString:@"missing"]);
    CHECK(updater_terminate_calls == 0 && updater_reopen_calls == 0);
    // Orphan `pending-apply.json` for this target with missing helper MUST be cleared (and staged dir GC'd), not stuck forever.
    NSDictionary *orphanPa = @{
      @"stagedPath" : missApp,
      @"targetPath" : targetPath,
      @"build" : @1213,
      @"prevBuild" : @1200,
    };
    NSData *orphanPaData = [NSJSONSerialization dataWithJSONObject:orphanPa options:0 error:NULL];
    CHECK(orphanPaData && [orphanPaData writeToFile:update_pending_apply_path() atomically:YES]);
    update_staged = nil;
    update_staged_build = 0;
    update_applying_now = NO;
    CHECK(!update_startup_check());
    CHECK(![fm fileExistsAtPath:update_pending_apply_path()]);
    CHECK(![fm fileExistsAtPath:missStageDir]);

    // 11b. A real helper's own status reaches the app.
    NSString *refusedWhy = nil;
    CHECK(!mac_default_spawn_accept(@"/bin/sh", @[ @"-c", @"exit 3" ], [tmpRoot stringByAppendingPathComponent:@"refused"],
                                    &refusedWhy));
    CHECK(update_helper_status == 3 && [refusedWhy containsString:@"(status 3)"]);

    // 12. Real subprocess `mac_default_spawn_accept` timeout MUST terminate and reap the hung child (no zombie/late swap).
    NSString *pidFile = [tmpRoot stringByAppendingPathComponent:@"hung-helper.pid"];
    NSString *neverAccept = [tmpRoot stringByAppendingPathComponent:@"never-accept"];
    NSString *timeoutWhy = nil;
    BOOL accepted = mac_default_spawn_accept(@"/bin/sh",
                                             @[ @"-c", @"echo $$ > \"$1\"; exec /bin/sleep 60", @"sh", pidFile ],
                                             neverAccept, &timeoutWhy);
    CHECK(!accepted);
    CHECK(timeoutWhy && [timeoutWhy containsString:@"in time"] && update_helper_status == 0);
    // Deterministic reap proof: scenarios 11b and 12 are the only real child processes spawned in this binary, so
    // no live or zombie child may remain regardless of whether the helper wrote its PID before the timeout.
    errno = 0;
    CHECK(waitpid(-1, NULL, WNOHANG) == -1 && errno == ECHILD);
    NSString *pidStr = [NSString stringWithContentsOfFile:pidFile encoding:NSUTF8StringEncoding error:NULL];
    pid_t hungPid = (pid_t)[pidStr intValue];
    if (hungPid > 0) {
      CHECK(kill(hungPid, 0) != 0 && errno == ESRCH);
    }

    // 13. FB-138: a data center kept the first of two builds put under one name and answered it (longer) against a feed
    // naming the second's size and SHA-256. Bytes that are not the feed's are asked once more whole, past caches, then
    // given up as "mismatch": never "retrying", never six downloads of the whole file.
    {
      NSString *dl = [tmpRoot stringByAppendingPathComponent:@"download"];
      CHECK([fm createDirectoryAtPath:dl withIntermediateDirectories:YES attributes:nil error:NULL]);
      NSString *name = @"app-0.1.7-arm64-mac.zip";
      NSString *probe = [dl stringByAppendingPathComponent:@"probe"];
      CHECK([@"0123456789abcdef" writeToFile:probe atomically:YES encoding:NSUTF8StringEncoding error:NULL]);
      NSString *want = update_sha256(probe);
      [fm removeItemAtPath:probe error:NULL];

      // a cache's longer copy, then the origin's own bytes, asked whole again with no-cache: taken
      scripted_server t1 = {.count = 2,
                            .answers = {"HTTP/1.1 200 OK\r\nContent-Length: 20\r\nConnection: close\r\n\r\n0123456789abcdefXXXX",
                                        "HTTP/1.1 200 OK\r\nContent-Length: 16\r\nConnection: close\r\n\r\n0123456789abcdef"}};
      pthread_t th1;
      NSURL *u1 = scripted_start(&t1, &th1);
      NSString *why = nil;
      said_retrying = 0;
      NSString *zip = update_get(dl, u1, want, 16, name, &why);
      pthread_join(th1, NULL);
      CHECK(zip != nil);
      CHECK(said_retrying == 0);
      CHECK(strcasestr(t1.asked[1], "cache-control: no-cache") != NULL && strcasestr(t1.asked[1], "range:") == NULL);
      [fm removeItemAtPath:zip error:NULL];

      // the right size, other bytes, twice: "mismatch" after one more ask, nothing kept
      scripted_server t2 = {.count = 2,
                            .answers = {"HTTP/1.1 200 OK\r\nContent-Length: 16\r\nConnection: close\r\n\r\nfedcba9876543210",
                                        "HTTP/1.1 200 OK\r\nContent-Length: 16\r\nConnection: close\r\n\r\nfedcba9876543210"}};
      pthread_t th2;
      NSURL *u2 = scripted_start(&t2, &th2);
      why = nil;
      said_retrying = 0;
      CHECK(update_get(dl, u2, want, 16, name, &why) == nil);
      pthread_join(th2, NULL);
      CHECK(said_retrying == 0);
      CHECK([why isEqualToString:@"mismatch"]);
      CHECK(![fm fileExistsAtPath:[[dl stringByAppendingPathComponent:name] stringByAppendingString:@".part"]]);
    }

    // 14. mac_open_url_ns moves URLForApplicationToOpenURL: and openURL:configuration:completionHandler: off the main
    //     thread, returns 1 immediately on handoff, skips open on missing handler, rejects invalid URLs synchronously,
    //     and keeps failure logs redacted.
    {
      unsetenv("INVAR_SCRIPT");
      unsetenv("INVAR_DRIVE");
      unsetenv("INVAR_DRIVE_B64");

      // Case A: valid URL with path/query/fragment; block background MB_MAC_URL_APP on a semaphore to prove main
      // returns 1 without waiting, both hooks run off the main thread, and error log stays redacted.
      int pfd[2] = {-1, -1};
      CHECK(pipe(pfd) == 0);
      fflush(stdout);
      int saved_stdout = dup(STDOUT_FILENO);
      CHECK(saved_stdout >= 0 && dup2(pfd[1], STDOUT_FILENO) == STDOUT_FILENO);
      close(pfd[1]);

      url_app_result = [NSURL fileURLWithPath:@"/Applications/Safari.app"];
      mb_post_drop("system");
      atomic_store(&url_app_calls, 0);
      atomic_store(&url_app_on_main, 0);
      atomic_store(&open_url_async_calls, 0);
      atomic_store(&open_url_async_on_main, 0);
      open_url_async_error = [NSError errorWithDomain:@"TestErr"
                                                 code:42
                                             userInfo:@{NSLocalizedDescriptionKey : @"https://example.com/path?token=secret#frag"}];
      url_app_entered = dispatch_semaphore_create(0);
      url_app_gate = dispatch_semaphore_create(0);
      open_url_async_done = dispatch_semaphore_create(0);

      CHECK(mac_open_url_ns(@"https://example.com/path?token=secret#frag") == 1);
      CHECK(dispatch_semaphore_wait(url_app_entered, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC)) == 0);
      CHECK(atomic_load(&open_url_async_calls) == 0);
      dispatch_semaphore_signal(url_app_gate);
      CHECK(dispatch_semaphore_wait(open_url_async_done, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC)) == 0);
      NSString *logA = capture_stdout_until(saved_stdout, pfd[0], "open-url failed: https://example.com: TestErr 42\n");
      CHECK(atomic_load(&url_app_calls) == 1 && atomic_load(&url_app_on_main) == 0);
      CHECK(atomic_load(&open_url_async_calls) == 1 && atomic_load(&open_url_async_on_main) == 0);
      CHECK([logA containsString:@"open-url failed: https://example.com: TestErr 42\n"]);
      CHECK(![logA containsString:@"secret"] && ![logA containsString:@"/path"] && ![logA containsString:@"frag"]);
      NSMutableArray<NSDictionary *> *sysA = [NSMutableArray array];
      for (int i = 0; i < 50 && sysA.count == 0; i++) {
        CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.01, false);
        [sysA addObjectsFromArray:drain_system_posts()];
      }
      CHECK(sysA.count == 1 && [sysA[0][@"url_failed"] boolValue]);
      NSString *saidA = [sysA[0][@"url_said"] isKindOfClass:NSString.class] ? sysA[0][@"url_said"] : @"";
      CHECK([saidA isEqualToString:@"https://example.com"]);
      CHECK(![saidA containsString:@"secret"] && ![saidA containsString:@"/path"] && ![saidA containsString:@"frag"]);

      // Case B: no registered handler (MB_MAC_URL_APP returns nil) logs redacted failure off main, posts url_failed,
      // and never opens.
      url_app_result = nil;
      open_url_async_error = nil;
      mb_post_drop("system");
      atomic_store(&url_app_calls, 0);
      atomic_store(&url_app_on_main, 0);
      atomic_store(&open_url_async_calls, 0);
      atomic_store(&open_url_async_on_main, 0);
      url_app_entered = dispatch_semaphore_create(0);
      url_app_gate = nil;
      open_url_async_done = nil;

      CHECK(mac_open_url_ns(@"myapp://host/path?token=secret#frag") == 1);
      CHECK(dispatch_semaphore_wait(url_app_entered, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC)) == 0);
      NSString *logB = capture_stdout_until(saved_stdout, pfd[0], "open-url failed: myapp://host (no application)\n");
      CHECK(atomic_load(&url_app_calls) == 1 && atomic_load(&url_app_on_main) == 0);
      CHECK(atomic_load(&open_url_async_calls) == 0);
      CHECK([logB containsString:@"open-url failed: myapp://host (no application)\n"]);
      CHECK(![logB containsString:@"secret"] && ![logB containsString:@"/path"] && ![logB containsString:@"frag"]);
      NSMutableArray<NSDictionary *> *sysB = [NSMutableArray array];
      for (int i = 0; i < 50 && sysB.count == 0; i++) {
        CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.01, false);
        [sysB addObjectsFromArray:drain_system_posts()];
      }
      CHECK(sysB.count == 1 && [sysB[0][@"url_failed"] boolValue]);
      NSString *saidB = [sysB[0][@"url_said"] isKindOfClass:NSString.class] ? sysB[0][@"url_said"] : @"";
      CHECK([saidB isEqualToString:@"myapp://host"]);
      CHECK(![saidB containsString:@"secret"] && ![saidB containsString:@"/path"] && ![saidB containsString:@"frag"]);

      // Case C: invalid or scheme-less URLs still return 0 synchronously without dispatching.
      url_app_entered = nil;
      url_app_gate = nil;
      open_url_async_done = nil;
      open_url_async_error = nil;
      atomic_store(&url_app_calls, 0);
      atomic_store(&open_url_async_calls, 0);
      CHECK(mac_open_url_ns(@"not-a-url") == 0);
      CHECK(mac_open_url_ns(nil) == 0);
      CHECK(atomic_load(&url_app_calls) == 0 && atomic_load(&open_url_async_calls) == 0);

      // Case D: scripted mode still returns 1 synchronously without dispatching.
      setenv("INVAR_SCRIPT", "1", 1);
      CHECK(mac_open_url_ns(@"https://example.com/path?token=secret") == 1);
      CHECK(atomic_load(&url_app_calls) == 0 && atomic_load(&open_url_async_calls) == 0);
      unsetenv("INVAR_SCRIPT");

      fflush(stdout);
      dup2(saved_stdout, STDOUT_FILENO);
      close(saved_stdout);
      close(pfd[0]);
    }

    // 15. Generation & preflight state machine regressions (stale callbacks, quiet->manual upgrade, reentrancy,
    //     immediate quit/apply handoff, missing staged package during cooldown).
    {
      CHECK([@"{\"phase\":\"idle\",\"currentBuild\":1200,\"badBuilds\":[1210]}"
          writeToFile:journalPath
           atomically:YES
             encoding:NSUTF8StringEncoding
                error:NULL]);
      mb_host_set_outside(test_outside_cb);

      // 15a. Quiet check upgraded to manual press while preflighting (from idle): single event, ends quarantined.
      test_outside_events = 0;
      update_working = NO;
      update_clear_preflight();
      update_phase = @"idle";
      update_error = @"";
      update_file = @"";
      update_staged = nil;
      update_staged_build = 0;
      update_left_at = 0;
      state_dir_entered = dispatch_semaphore_create(0);
      state_dir_gate = dispatch_semaphore_create(0);
      atomic_store(&state_dir_block_once, 1);
      mb_host_update_fetch(mb_string_from_ns(@"https://example.invalid/app-0.1.1210-arm64-mac.zip"),
                           mb_string_from_ns(@"0"), 1024, mb_string_from_ns(@"app-0.1.1210-arm64-mac.zip"), 0,
                           mb_string_from_ns(@""));
      CHECK(update_working && update_preflighting && [update_phase isEqualToString:@"idle"]);
      CHECK(dispatch_semaphore_wait(state_dir_entered, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC)) == 0);
      mb_host_update_fetch(mb_string_from_ns(@"https://example.invalid/app-0.1.1210-arm64-mac.zip"),
                           mb_string_from_ns(@"0"), 1024, mb_string_from_ns(@"app-0.1.1210-arm64-mac.zip"), 1,
                           mb_string_from_ns(@""));
      CHECK([update_phase isEqualToString:@"idle"] && test_outside_events == 0);
      dispatch_semaphore_signal(state_dir_gate);
      drain_update_working();
      state_dir_entered = nil;
      state_dir_gate = nil;
      CHECK(!update_working && [update_phase isEqualToString:@"failed"] &&
            [update_error isEqualToString:@"quarantined"] && test_outside_events == 1);

      // 15b. Stale Branch B preflight preempted by newer fetch: stale callback cannot clobber newer 404 result.
      scripted_server s15b = {.count = 1,
                              .answers = {"HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\nConnection: close\r\n\r\n"}};
      pthread_t th15b;
      NSURL *u15b = scripted_start(&s15b, &th15b);
      update_phase = @"idle";
      update_error = @"";
      update_file = @"";
      state_dir_entered = dispatch_semaphore_create(0);
      state_dir_gate = dispatch_semaphore_create(0);
      atomic_store(&state_dir_block_once, 1);
      mb_host_update_fetch(mb_string_from_ns(@"https://example.invalid/app-0.1.1210-arm64-mac.zip"),
                           mb_string_from_ns(@"0"), 1024, mb_string_from_ns(@"app-0.1.1210-arm64-mac.zip"), 1,
                           mb_string_from_ns(@""));
      CHECK(dispatch_semaphore_wait(state_dir_entered, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC)) == 0);
      mb_host_update_fetch(mb_string_from_ns(u15b.absoluteString), mb_string_from_ns(@"0"), 1024,
                           mb_string_from_ns(@"app-0.1.1211-arm64-mac.zip"), 1, mb_string_from_ns(@""));
      drain_update_working();
      pthread_join(th15b, NULL);
      CHECK([update_phase isEqualToString:@"failed"] && [update_error isEqualToString:@"status 404"] &&
            [update_file isEqualToString:@"app-0.1.1211-arm64-mac.zip"]);
      dispatch_semaphore_signal(state_dir_gate);
      for (int i = 0; i < 20; i++) CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.01, false);
      state_dir_entered = nil;
      state_dir_gate = nil;
      CHECK([update_phase isEqualToString:@"failed"] && [update_error isEqualToString:@"status 404"] &&
            [update_file isEqualToString:@"app-0.1.1211-arm64-mac.zip"]);

      // 15c. c-ready-then-install: manual fetch for a new build immediately clears old staged bundle so apply cannot
      //      install the superseded build.
      NSString *cStage = [stageRoot stringByAppendingPathComponent:@"stage-2147483647-214"];
      NSString *cApp = [cStage stringByAppendingPathComponent:MB_MAC_UPDATER_STAGED_NAME];
      CHECK([fm createDirectoryAtPath:[cApp stringByAppendingPathComponent:@"Contents"]
          withIntermediateDirectories:YES
                           attributes:nil
                                error:NULL]);
      scripted_server s15c = {.count = 1,
                              .answers = {"HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\nConnection: close\r\n\r\n"}};
      pthread_t th15c;
      NSURL *u15c = scripted_start(&s15c, &th15c);
      [updater_spawn_calls removeAllObjects];
      update_applying_now = NO;
      update_phase = @"ready";
      update_file = @"app-0.1.1209-arm64-mac.zip";
      update_staged = [NSURL fileURLWithPath:cApp];
      update_staged_build = 1209;
      mb_host_update_fetch(mb_string_from_ns(u15c.absoluteString), mb_string_from_ns(@"0"), 1024,
                           mb_string_from_ns(@"app-0.1.1211-arm64-mac.zip"), 1, mb_string_from_ns(@""));
      CHECK([update_phase isEqualToString:@"downloading"] && update_staged == nil);
      mb_host_update_apply(mb_string_from_ns(@""));
      drain_update_working();
      pthread_join(th15c, NULL);
      CHECK(updater_spawn_calls.count == 0);
      CHECK([update_phase isEqualToString:@"failed"] && [update_error isEqualToString:@"status 404"]);

      // 15d. a-reenter: re-entering mb_host_update_fetch from the ready notification callback must start immediately.
      NSString *reStage = [stageRoot stringByAppendingPathComponent:@"stage-2147483647-215"];
      NSString *reApp = [reStage stringByAppendingPathComponent:MB_MAC_UPDATER_STAGED_NAME];
      CHECK([fm createDirectoryAtPath:[reApp stringByAppendingPathComponent:@"Contents"]
          withIntermediateDirectories:YES
                           attributes:nil
                                error:NULL]);
      CHECK(([@{@"CFBundleIdentifier" : (MB_MAC_UPDATER_BUNDLE_ID()), @"CFBundleVersion" : @"1209"}
          writeToFile:[reApp stringByAppendingPathComponent:@"Contents/Info.plist"]
           atomically:YES]));
      scripted_server s15d = {.count = 1,
                              .answers = {"HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\nConnection: close\r\n\r\n"}};
      pthread_t th15d;
      NSURL *u15d = scripted_start(&s15d, &th15d);
      update_write_pending_apply(reApp, targetPath, 1209, @"app-0.1.1209-arm64-mac.zip",
                                 NSDate.date.timeIntervalSince1970 - 60);
      update_phase = @"failed";
      update_file = @"app-0.1.1209-arm64-mac.zip";
      update_staged = [NSURL fileURLWithPath:reApp];
      update_staged_build = 1209;
      update_left_at = NSDate.date.timeIntervalSince1970 - 60;
      update_applying_now = NO;
      test_outside_on_ready = ^{
        mb_host_update_fetch(mb_string_from_ns(u15d.absoluteString), mb_string_from_ns(@"0"), 1024,
                             mb_string_from_ns(@"app-0.1.1211-arm64-mac.zip"), 1, mb_string_from_ns(@""));
      };
      mb_host_update_fetch(mb_string_from_ns(@"https://example.invalid/app-0.1.1209-arm64-mac.zip"),
                           mb_string_from_ns(@"0"), 1024, mb_string_from_ns(@"app-0.1.1209-arm64-mac.zip"), 1,
                           mb_string_from_ns(@""));
      drain_update_working();
      pthread_join(th15d, NULL);
      CHECK(test_outside_on_ready == nil);
      CHECK([update_phase isEqualToString:@"failed"] && [update_error isEqualToString:@"status 404"] &&
            [update_file isEqualToString:@"app-0.1.1211-arm64-mac.zip"]);

      // 15e. a-quit: quitting during has_left manual preflight preserves quit-time pending-apply.json (no markLeftAt).
      // (15d's reentrant fetch deleted reStage; recreate it before testing quit handoff.)
      CHECK([fm createDirectoryAtPath:[reApp stringByAppendingPathComponent:@"Contents"]
          withIntermediateDirectories:YES
                           attributes:nil
                                error:NULL]);
      CHECK(([@{@"CFBundleIdentifier" : (MB_MAC_UPDATER_BUNDLE_ID()), @"CFBundleVersion" : @"1209"}
          writeToFile:[reApp stringByAppendingPathComponent:@"Contents/Info.plist"]
           atomically:YES]));
      update_write_pending_apply(reApp, targetPath, 1209, @"app-0.1.1209-arm64-mac.zip",
                                 NSDate.date.timeIntervalSince1970 - 60);
      fake_updater_helper_configured = YES;
      fake_updater_helper = srcHelper;
      update_phase = @"failed";
      update_file = @"app-0.1.1209-arm64-mac.zip";
      update_staged = [NSURL fileURLWithPath:reApp];
      update_staged_build = 1209;
      update_left_at = NSDate.date.timeIntervalSince1970 - 60;
      update_applying_now = NO;
      watch_file_exists_path = reApp;
      watch_file_exists_entered = dispatch_semaphore_create(0);
      watch_file_exists_gate = dispatch_semaphore_create(0);
      atomic_store(&watch_file_exists_block_once, 1);
      mb_host_update_fetch(mb_string_from_ns(@"https://example.invalid/app-0.1.1209-arm64-mac.zip"),
                           mb_string_from_ns(@"0"), 1024, mb_string_from_ns(@"app-0.1.1209-arm64-mac.zip"), 1,
                           mb_string_from_ns(@""));
      CHECK(dispatch_semaphore_wait(watch_file_exists_entered, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC)) == 0);
      [del applicationWillTerminate:[NSNotification notificationWithName:NSApplicationWillTerminateNotification
                                                                  object:nil]];
      dispatch_semaphore_signal(watch_file_exists_gate);
      for (int i = 0; i < 20; i++) CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.01, false);
      watch_file_exists_path = nil;
      watch_file_exists_entered = nil;
      watch_file_exists_gate = nil;
      NSDictionary *paQuit = update_read_pending_apply();
      CHECK([paQuit[@"build"] longLongValue] == 1209 && paQuit[@"markLeftAt"] == nil);
      [fm removeItemAtPath:update_pending_apply_path() error:NULL];

      // 15f. a-missing-cool: deleted staged package during quiet cooldown falls through to download.
      [fm removeItemAtPath:reStage error:NULL];
      scripted_server s15f = {.count = 1,
                              .answers = {"HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\nConnection: close\r\n\r\n"}};
      pthread_t th15f;
      NSURL *u15f = scripted_start(&s15f, &th15f);
      update_phase = @"failed";
      update_file = @"app-0.1.1209-arm64-mac.zip";
      update_staged = [NSURL fileURLWithPath:reApp];
      update_staged_build = 1209;
      update_left_at = NSDate.date.timeIntervalSince1970 - 60;
      update_applying_now = NO;
      mb_host_update_fetch(mb_string_from_ns(u15f.absoluteString), mb_string_from_ns(@"0"), 1024,
                           mb_string_from_ns(@"app-0.1.1209-arm64-mac.zip"), 0, mb_string_from_ns(@""));
      drain_update_working();
      pthread_join(th15f, NULL);
      CHECK([update_phase isEqualToString:@"failed"] && [update_error isEqualToString:@"status 404"]);

      // 15g. apply early-exit (!fileExistsAtPath on ready bundle) uses fail_gen and clears working synchronously so an
      //      immediate fetch is neither dropped nor overwritten by the stale failed message.
      scripted_server s15g = {.count = 1,
                              .answers = {"HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\nConnection: close\r\n\r\n"}};
      pthread_t th15g;
      NSURL *u15g = scripted_start(&s15g, &th15g);
      update_phase = @"ready";
      update_file = @"app-0.1.1209-arm64-mac.zip";
      update_staged = [NSURL fileURLWithPath:reApp];
      update_staged_build = 1209;
      update_left_at = 0;
      update_working = NO;
      update_clear_preflight();
      update_applying_now = NO;
      mb_host_update_apply(mb_string_from_ns(@""));
      CHECK(!update_working && !update_preflighting && update_staged == nil);
      mb_host_update_fetch(mb_string_from_ns(u15g.absoluteString), mb_string_from_ns(@"0"), 1024,
                           mb_string_from_ns(@"app-0.1.1211-arm64-mac.zip"), 1, mb_string_from_ns(@""));
      CHECK(update_working && [update_phase isEqualToString:@"downloading"]);
      drain_update_working();
      pthread_join(th15g, NULL);
      CHECK([update_phase isEqualToString:@"failed"] && [update_error isEqualToString:@"status 404"] &&
            [update_file isEqualToString:@"app-0.1.1211-arm64-mac.zip"]);

      // 15h. Replacing a quarantine-left old_staged with a newer download removes its markLeftAt pending-apply.json.
      CHECK([fm createDirectoryAtPath:[reApp stringByAppendingPathComponent:@"Contents"]
          withIntermediateDirectories:YES
                           attributes:nil
                                error:NULL]);
      CHECK(([@{@"CFBundleIdentifier" : (MB_MAC_UPDATER_BUNDLE_ID()), @"CFBundleVersion" : @"1209"}
          writeToFile:[reApp stringByAppendingPathComponent:@"Contents/Info.plist"]
           atomically:YES]));
      update_write_pending_apply(reApp, targetPath, 1209, @"app-0.1.1209-arm64-mac.zip",
                                 NSDate.date.timeIntervalSince1970 - 60);
      scripted_server s15h = {.count = 1,
                              .answers = {"HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\nConnection: close\r\n\r\n"}};
      pthread_t th15h;
      NSURL *u15h = scripted_start(&s15h, &th15h);
      update_phase = @"failed";
      update_file = @"app-0.1.1209-arm64-mac.zip";
      update_staged = [NSURL fileURLWithPath:reApp];
      update_staged_build = 1209;
      update_left_at = NSDate.date.timeIntervalSince1970 - 60;
      update_applying_now = NO;
      mb_host_update_fetch(mb_string_from_ns(u15h.absoluteString), mb_string_from_ns(@"0"), 1024,
                           mb_string_from_ns(@"app-0.1.1211-arm64-mac.zip"), 1, mb_string_from_ns(@""));
      drain_update_working();
      pthread_join(th15h, NULL);
      CHECK(![fm fileExistsAtPath:reStage]);
      CHECK(![fm fileExistsAtPath:update_pending_apply_path()]);
      CHECK([update_phase isEqualToString:@"failed"] && [update_error isEqualToString:@"status 404"]);

      // 15i. update_remove_left_pending_if_matching enforces expected_gen and expected_left_at inside the lock.
      double t1 = NSDate.date.timeIntervalSince1970 - 60;
      double t2 = t1 + 10;
      uint64_t curGen = update_next_gen();
      update_write_pending_apply(reApp, targetPath, 1209, @"app-0.1.1209-arm64-mac.zip", t2);
      update_remove_left_pending_if_matching(curGen - 1, reApp, t2);
      CHECK([fm fileExistsAtPath:update_pending_apply_path()]);
      update_remove_left_pending_if_matching(curGen, reApp, t1);
      CHECK([fm fileExistsAtPath:update_pending_apply_path()]);
      update_remove_left_pending_if_matching(curGen, reApp, t2);
      CHECK(![fm fileExistsAtPath:update_pending_apply_path()]);

      // 15j. Read-only target parent during quiet preflight: apply early-exit clears preflight so immediate same-target
      //      manual fetch starts downloading instead of merging into the invalidated preflight.
      NSString *roParent = [tmpRoot stringByAppendingPathComponent:@"ro-parent"];
      CHECK([fm createDirectoryAtPath:roParent withIntermediateDirectories:YES attributes:nil error:NULL]);
      CHECK(chmod(roParent.fileSystemRepresentation, 0555) == 0);
      NSURL *savedHome = fake_updater_home;
      fake_updater_home = [NSURL fileURLWithPath:[roParent stringByAppendingPathComponent:@"Target.app"]];
      CHECK([fm createDirectoryAtPath:[reApp stringByAppendingPathComponent:@"Contents"]
          withIntermediateDirectories:YES
                           attributes:nil
                                error:NULL]);
      scripted_server s15j = {.count = 1,
                              .answers = {"HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\nConnection: close\r\n\r\n"}};
      pthread_t th15j;
      NSURL *u15j = scripted_start(&s15j, &th15j);
      update_phase = @"ready";
      update_file = @"app-0.1.1209-arm64-mac.zip";
      update_staged = [NSURL fileURLWithPath:reApp];
      update_staged_build = 1209;
      update_left_at = 0;
      update_working = NO;
      update_clear_preflight();
      update_applying_now = NO;
      mb_host_update_fetch(mb_string_from_ns(u15j.absoluteString), mb_string_from_ns(@"0"), 1024,
                           mb_string_from_ns(@"app-0.1.1211-arm64-mac.zip"), 0, mb_string_from_ns(@""));
      CHECK(update_working && update_preflighting);
      mb_host_update_apply(mb_string_from_ns(@""));
      CHECK(!update_working && !update_preflighting && update_staged_build == 1209);
      mb_host_update_fetch(mb_string_from_ns(u15j.absoluteString), mb_string_from_ns(@"0"), 1024,
                           mb_string_from_ns(@"app-0.1.1211-arm64-mac.zip"), 1, mb_string_from_ns(@""));
      CHECK(update_working && [update_phase isEqualToString:@"downloading"]);
      drain_update_working();
      pthread_join(th15j, NULL);
      CHECK([update_phase isEqualToString:@"failed"] && [update_error isEqualToString:@"status 404"] &&
            [update_file isEqualToString:@"app-0.1.1211-arm64-mac.zip"]);
      fake_updater_home = savedHome;
      CHECK(chmod(roParent.fileSystemRepresentation, 0755) == 0);

      // 15k. Deleted retained package with manual fetch immediately followed by apply: apply returns silently so the
      //      in-flight fetch falls through to re-download instead of cancelling it.
      [fm removeItemAtPath:reStage error:NULL];
      scripted_server s15k = {.count = 1,
                              .answers = {"HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\nConnection: close\r\n\r\n"}};
      pthread_t th15k;
      NSURL *u15k = scripted_start(&s15k, &th15k);
      update_phase = @"failed";
      update_error = @"quarantine mark left";
      update_code = 3;
      update_file = @"app-0.1.1209-arm64-mac.zip";
      update_staged = [NSURL fileURLWithPath:reApp];
      update_staged_build = 1209;
      update_left_at = NSDate.date.timeIntervalSince1970 - 60;
      update_working = NO;
      update_clear_preflight();
      update_applying_now = NO;
      mb_host_update_fetch(mb_string_from_ns(u15k.absoluteString), mb_string_from_ns(@"0"), 1024,
                           mb_string_from_ns(@"app-0.1.1209-arm64-mac.zip"), 1, mb_string_from_ns(@""));
      CHECK(update_working && update_preflighting && update_preflight_has_left && update_preflight_now);
      mb_host_update_apply(mb_string_from_ns(@""));
      CHECK(update_working && update_preflighting);
      drain_update_working();
      pthread_join(th15k, NULL);
      CHECK([update_phase isEqualToString:@"failed"] && [update_error isEqualToString:@"status 404"]);

      // 15l. Power-off refusal uses generation-checked status callback (no gen=0 bypass) so a subsequent fetch still
      //      owns and cleans up old_staged.
      CHECK([fm createDirectoryAtPath:[reApp stringByAppendingPathComponent:@"Contents"]
          withIntermediateDirectories:YES
                           attributes:nil
                                error:NULL]);
      CHECK(([@{@"CFBundleIdentifier" : (MB_MAC_UPDATER_BUNDLE_ID()), @"CFBundleVersion" : @"1209"}
          writeToFile:[reApp stringByAppendingPathComponent:@"Contents/Info.plist"]
           atomically:YES]));
      update_write_pending_apply(reApp, targetPath, 1209, @"app-0.1.1209-arm64-mac.zip",
                                 NSDate.date.timeIntervalSince1970 - 60);
      scripted_server s15l = {.count = 1,
                              .answers = {"HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\nConnection: close\r\n\r\n"}};
      pthread_t th15l;
      NSURL *u15l = scripted_start(&s15l, &th15l);
      update_phase = @"ready";
      update_error = @"";
      update_code = 0;
      update_file = @"app-0.1.1209-arm64-mac.zip";
      update_staged = [NSURL fileURLWithPath:reApp];
      update_staged_build = 1209;
      update_left_at = NSDate.date.timeIntervalSince1970 - 60;
      update_working = NO;
      update_clear_preflight();
      update_applying_now = NO;
      system_powering_off = YES;
      system_powering_off_at = mb_now_ms();
      mb_host_update_apply(mb_string_from_ns(@""));
      mb_host_update_fetch(mb_string_from_ns(u15l.absoluteString), mb_string_from_ns(@"0"), 1024,
                           mb_string_from_ns(@"app-0.1.1211-arm64-mac.zip"), 1, mb_string_from_ns(@""));
      CHECK(update_working && [update_phase isEqualToString:@"downloading"]);
      system_powering_off = NO;
      system_powering_off_at = 0;
      drain_update_working();
      pthread_join(th15l, NULL);
      CHECK(![fm fileExistsAtPath:reStage]);
      CHECK(![fm fileExistsAtPath:update_pending_apply_path()]);
      CHECK([update_phase isEqualToString:@"failed"] && [update_error isEqualToString:@"status 404"]);

      // 15m. Entering installing clears stale error and code synchronously.
      CHECK([fm createDirectoryAtPath:[reApp stringByAppendingPathComponent:@"Contents"]
          withIntermediateDirectories:YES
                           attributes:nil
                                error:NULL]);
      CHECK(([@{@"CFBundleIdentifier" : (MB_MAC_UPDATER_BUNDLE_ID()), @"CFBundleVersion" : @"1209"}
          writeToFile:[reApp stringByAppendingPathComponent:@"Contents/Info.plist"]
           atomically:YES]));
      [updater_spawn_calls removeAllObjects];
      reset_termination();
      updater_accept_should_reject = NO;
      update_applying_now = NO;
      update_phase = @"ready";
      update_error = @"previous error";
      update_code = 3;
      update_file = @"app-0.1.1209-arm64-mac.zip";
      update_staged = [NSURL fileURLWithPath:reApp];
      update_staged_build = 1209;
      update_left_at = 0;
      updater_spawn_sem = dispatch_semaphore_create(0);
      mb_host_update_apply(mb_string_from_ns(@""));
      CHECK([update_phase isEqualToString:@"installing"] && update_error.length == 0 && update_code == 0);
      CHECK(dispatch_semaphore_wait(updater_spawn_sem, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC)) == 0);
      updater_spawn_sem = nil;
      for (int i = 0; i < 100 && updater_terminate_calls == 0; i++) {
        CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.02, false);
      }
      CHECK(updater_terminate_calls == 1);
      [fm removeItemAtPath:reStage error:NULL];

      mb_host_set_outside(NULL);
      test_outside_on_ready = nil;
    }

    fake_app_ver = 0;
    [fm removeItemAtPath:tmpRoot error:NULL];
  }
  if (!failed) printf("mac_updater_test: ok\n");
  return failed;
}
