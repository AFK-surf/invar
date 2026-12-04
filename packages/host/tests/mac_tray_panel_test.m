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
static BOOL fake_in_bundle = NO;
#define MB_MAC_IN_BUNDLE() (fake_in_bundle)

#import "../native/mac_app.m"

@interface TestFSWindow : NSWindow
@property(nonatomic) BOOL testVisible;
@property(nonatomic) BOOL testFullScreen;
@property(nonatomic) int toggleFullScreenCalls;
@property(nonatomic) int orderOutCalls;
@property(nonatomic) int closeCalls;
@end

@implementation TestFSWindow
- (instancetype)initWithSize:(NSSize)size {
  self = [super initWithContentRect:NSMakeRect(0, 0, size.width, size.height)
                          styleMask:NSWindowStyleMaskTitled | NSWindowStyleMaskClosable | NSWindowStyleMaskResizable
                            backing:NSBackingStoreBuffered
                              defer:NO];
  if (self) self.testVisible = YES;
  return self;
}
- (NSWindowStyleMask)styleMask {
  NSWindowStyleMask base = [super styleMask];
  return self.testFullScreen ? (base | NSWindowStyleMaskFullScreen) : (base & ~NSWindowStyleMaskFullScreen);
}
- (BOOL)isVisible { return self.testVisible; }
- (void)toggleFullScreen:(id)sender {
  (void)sender;
  self.toggleFullScreenCalls++;
}
- (void)orderOut:(id)sender {
  (void)sender;
  self.orderOutCalls++;
  self.testVisible = NO;
}
- (void)makeKeyAndOrderFront:(id)sender {
  (void)sender;
  self.testVisible = YES;
}
- (void)close {
  self.closeCalls++;
  self.testVisible = NO;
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
void mb_render_set_size(double w, double h, double scale) { (void)w, (void)h, (void)scale; }
void mb_render_present(const double *inst, int32_t count, double r, double g, double b) {
  (void)inst, (void)count, (void)r, (void)g, (void)b;
}
void mb_render_trim(void) {}
void mb_render_set_clear(int wid, int on) {
  render_clear_calls++;
  render_clear_last_wid = wid;
  render_clear_last_on = on;
}
void mb_render_set_bands(double top, double bottom, uint32_t ground) { (void)top, (void)bottom, (void)ground; }
int mb_render_adaptive_settling_of(int wid) {
  (void)wid;
  return 0;
}
int mb_render_adaptive_step(int wid) {
  (void)wid;
  return 0;
}
int mb_render_snapshot(const char *path) {
  (void)path;
  return 1;
}
void mb_text_set_scale(double scale) { (void)scale; }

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
static void dummy_frame(double w, double h, double scale, double t) {
  (void)w, (void)h, (void)scale, (void)t;
  frame_calls++;
}
static void dummy_key(int32_t k, int32_t m) { (void)k, (void)m; }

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

int main(void) {
  setvbuf(stdout, NULL, _IONBF, 0);
  install_crash_handlers();
  @autoreleasepool {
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

    // 6. Fullscreen Cmd+W / hide must exit native fullscreen before ordering out to avoid leaving a black Space.
    crash_stage = 6;
    {
      MBAppDelegate *del = [MBAppDelegate new];
      TestFSWindow *fw = [[TestFSWindow alloc] initWithSize:NSMakeSize(800, 600)];
      fw.delegate = del;
      MBWinSlot *origSlot0 = win_slots[@0];
      MBWinSlot *fs0 = [MBWinSlot new];
      fs0.wid = 0;
      fs0.win = fw;
      fs0.view = origSlot0.view;
      fs0.box = origSlot0.box;
      win_slots[@0] = fs0;
      fake_in_bundle = YES;
      put_away_at = 0;

      // 6a. Non-fullscreen Cmd+W orders out immediately and records put_away_at.
      fw.testFullScreen = NO;
      CHECK([del windowShouldClose:fw] == NO);
      CHECK(fw.toggleFullScreenCalls == 0);
      CHECK(fw.orderOutCalls == 1);
      CHECK(fw.testVisible == NO);
      CHECK(put_away_at != 0);

      // 6b. Settled fullscreen Cmd+W toggles fullscreen once, guards mb_host_set_full_screen(0), and hides on DidExit.
      bring_back();
      CHECK(put_away_at == 0);
      CHECK(fw.testVisible == YES);
      fw.testFullScreen = YES;
      fs0.fullScreenOn = YES;
      fw.orderOutCalls = 0;
      fw.toggleFullScreenCalls = 0;

      CHECK([del windowShouldClose:fw] == NO);
      CHECK(fw.orderOutCalls == 0);
      CHECK(fw.toggleFullScreenCalls == 1);
      CHECK(fs0.hideAfterFullScreenExit == YES);
      CHECK(fs0.putAwayAfterFullScreenExit == YES);
      CHECK(fs0.fullScreenExiting == YES);
      CHECK(put_away_at == 0);

      // Repeated Cmd+W or mb_host_set_full_screen(0) during exit must not double-toggle or order out early.
      CHECK([del windowShouldClose:fw] == NO);
      mb_host_set_full_screen(0);
      CHECK(fw.orderOutCalls == 0);
      CHECK(fw.toggleFullScreenCalls == 1);

      [[NSNotificationCenter defaultCenter] postNotificationName:NSWindowWillExitFullScreenNotification object:fw];
      CHECK(fs0.fullScreenOn == NO);
      CHECK(fw.orderOutCalls == 0);

      fw.testFullScreen = NO;
      [[NSNotificationCenter defaultCenter] postNotificationName:NSWindowDidExitFullScreenNotification object:fw];
      CHECK(fw.orderOutCalls == 1);
      CHECK(fw.testVisible == NO);
      CHECK(fs0.hideAfterFullScreenExit == NO);
      CHECK(fs0.putAwayAfterFullScreenExit == NO);
      CHECK(fs0.fullScreenExiting == NO);
      CHECK(put_away_at != 0);

      // 6c. Cmd+W mid-enter waits for DidEnterFullScreen before dispatching toggleFullScreen:, then hides on DidExit.
      bring_back();
      fw.orderOutCalls = 0;
      fw.toggleFullScreenCalls = 0;
      [[NSNotificationCenter defaultCenter] postNotificationName:NSWindowWillEnterFullScreenNotification object:fw];
      CHECK(fs0.fullScreenEntering == YES);
      // mb_host_set_full_screen(1) during enter must not double-toggle either.
      mb_host_set_full_screen(1);
      CHECK(fw.toggleFullScreenCalls == 0);
      CHECK([del windowShouldClose:fw] == NO);
      CHECK(fw.orderOutCalls == 0);
      CHECK(fw.toggleFullScreenCalls == 0);

      fw.testFullScreen = YES;
      [[NSNotificationCenter defaultCenter] postNotificationName:NSWindowDidEnterFullScreenNotification object:fw];
      CHECK(fs0.fullScreenEntering == NO);
      CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.02, false);
      CHECK(fw.toggleFullScreenCalls == 1);
      CHECK(fw.orderOutCalls == 0);
      CHECK(fs0.fullScreenExiting == YES);

      fw.testFullScreen = NO;
      [[NSNotificationCenter defaultCenter] postNotificationName:NSWindowDidExitFullScreenNotification object:fw];
      CHECK(fw.orderOutCalls == 1);
      CHECK(fs0.hideAfterFullScreenExit == NO);
      CHECK(put_away_at != 0);

      // 6d. Failed enter hides immediately; failed exit cancels hide and never orders out while fullscreen.
      bring_back();
      fw.orderOutCalls = 0;
      fw.toggleFullScreenCalls = 0;
      [[NSNotificationCenter defaultCenter] postNotificationName:NSWindowWillEnterFullScreenNotification object:fw];
      CHECK([del windowShouldClose:fw] == NO);
      fw.testFullScreen = NO;
      [del windowDidFailToEnterFullScreen:fw];
      CHECK(fw.orderOutCalls == 1);
      CHECK(fs0.hideAfterFullScreenExit == NO);

      bring_back();
      fw.orderOutCalls = 0;
      fw.toggleFullScreenCalls = 0;
      fw.testFullScreen = YES;
      fs0.fullScreenOn = YES;
      CHECK([del windowShouldClose:fw] == NO);
      [del windowDidFailToExitFullScreen:fw];
      CHECK(fw.orderOutCalls == 0);
      CHECK(fs0.fullScreenOn == YES);
      CHECK(fs0.hideAfterFullScreenExit == NO);

      // 6e. bring_back() during exit cancels pending hide.
      fw.orderOutCalls = 0;
      fw.toggleFullScreenCalls = 0;
      CHECK([del windowShouldClose:fw] == NO);
      bring_back();
      CHECK(fs0.hideAfterFullScreenExit == NO);
      fw.testFullScreen = NO;
      [[NSNotificationCenter defaultCenter] postNotificationName:NSWindowDidExitFullScreenNotification object:fw];
      CHECK(fw.orderOutCalls == 0);
      CHECK(fw.testVisible == YES);

      // 6f. Multi-window bare run degrades to close if the other window closes before DidExitFullScreen finishes.
      fake_in_bundle = NO;
      MBWinSlot *dummy1 = [MBWinSlot new];
      dummy1.wid = 1;
      win_slots[@1] = dummy1;
      fw.testFullScreen = YES;
      fs0.fullScreenOn = YES;
      fw.orderOutCalls = 0;
      fw.toggleFullScreenCalls = 0;
      fw.closeCalls = 0;
      CHECK([del windowShouldClose:fw] == NO);
      CHECK(fw.toggleFullScreenCalls == 1);
      [win_slots removeObjectForKey:@1];
      fw.testFullScreen = NO;
      [[NSNotificationCenter defaultCenter] postNotificationName:NSWindowDidExitFullScreenNotification object:fw];
      CHECK(fw.closeCalls == 1);
      CHECK(fw.orderOutCalls == 0);

      // 6g. Programmatic mb_host_window_hide() in fullscreen exits first and orders out (never closes bare run).
      fw.testVisible = YES;
      fw.testFullScreen = YES;
      fs0.fullScreenOn = YES;
      fw.orderOutCalls = 0;
      fw.toggleFullScreenCalls = 0;
      fw.closeCalls = 0;
      window_hidden = 0;
      mb_host_window_hide();
      CHECK(fw.toggleFullScreenCalls == 1);
      CHECK(fw.orderOutCalls == 0);
      CHECK(fw.closeCalls == 0);
      fw.testFullScreen = NO;
      [[NSNotificationCenter defaultCenter] postNotificationName:NSWindowDidExitFullScreenNotification object:fw];
      CHECK(fw.orderOutCalls == 1);
      CHECK(fw.closeCalls == 0);

      // mb_host_window_show() during fullscreen exit cancels pending hide.
      mb_host_window_show();
      fw.testFullScreen = YES;
      fs0.fullScreenOn = YES;
      fw.orderOutCalls = 0;
      fw.toggleFullScreenCalls = 0;
      mb_host_window_hide();
      CHECK(fs0.hideAfterFullScreenExit == YES);
      mb_host_window_show();
      CHECK(fs0.hideAfterFullScreenExit == NO);
      fw.testFullScreen = NO;
      [[NSNotificationCenter defaultCenter] postNotificationName:NSWindowDidExitFullScreenNotification object:fw];
      CHECK(fw.orderOutCalls == 0);

      fw.delegate = nil;
      win_slots[@0] = origSlot0;
      window_hidden = 0;
      fake_in_bundle = NO;
    }
  }
  crash_stage = 7;
  if (failed) return 1;
  printf("mac_tray_panel_test: ok\n");
  return 0;
}
