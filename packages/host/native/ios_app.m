// iOS host: a UIView whose layer is a CAMetalLayer, frames from a display
// link, touches as pointer events, and the system keyboard and input
// methods through UITextInput. Built by scripts/ios.sh, not by moon. Under
// it, as big, the native views' view (apple_views.m).
#import <UIKit/UIKit.h>
#import <AuthenticationServices/AuthenticationServices.h>
#import <objc/runtime.h>
#import <AVFoundation/AVFoundation.h>
#import <UIKit/UIGestureRecognizerSubclass.h>
#import <GameController/GameController.h>
#import <Network/Network.h>
#import <PhotosUI/PhotosUI.h>
#import <SafariServices/SafariServices.h>
#import <UniformTypeIdentifiers/UniformTypeIdentifiers.h>
#import <UserNotifications/UserNotifications.h>
#import <CommonCrypto/CommonDigest.h>
#import <mach/mach.h>
#import <os/log.h>
#import "apple.h"
#include "stylus.h"
#include "invar_env.h"
#import "apple_share_pick.h"
#import "url_parts.h"
#import "ios_theme_pref.h"
#include "ios_window_state.h"
#include "ios_font_scale.h"
#include "ios_open_tab_state.h"
#include "ios_capture_shield.h"
#import "ios_push_hook.h"  // mb_core_pushed_info: the full remote notification to the app core
#include "web_auth.h"
#include <fcntl.h>
#include <os/lock.h>
#include <stdatomic.h>
#include <pthread.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/utsname.h>
#include <unistd.h>
#include <dlfcn.h>
#include <mach-o/dyld.h>
#include "post.h"
#include "frame_late.h"
#include "apple_app_info.h"  // data_root, preferred_languages, web_view_available, app_version_string
#import "apple_spin.h"      // spinners turned by the compositor (@hostapi.spin_layers_*)
#import "apple_views_tx.h"  // native view staging committed on presented frame
#include "term.h"
#include "app_calls.h"  // the app's own calls

mb_callbacks mb_cb;
extern void mb_views_prewarm_release(void);

// The app laid out round the system's bars (its Info.plist's InvarEdge, as Android's manifest dev.invar.edge): its view
// from the screen's top to its foot, under the status bar and the home indicator, the bars said to it (the system's
// channel `bars`) and the soft keyboard over its foot told as Android's is (the view keeps its size; the frame ends where
// the keyboard starts plus the foot's bar). Without it the view is inside the safe area and ends at the keyboard.
static BOOL edge;
// What shows under the bars and round the view, light and dark (its Info.plist's InvarGround, "#RRGGBB,#RRGGBB" as
// Android's dev.invar.ground), else Invar's own.
static UIColor *ground_light, *ground_dark;

static UIColor *color_hex(NSString *s) {
  s = [s stringByTrimmingCharactersInSet:NSCharacterSet.whitespaceCharacterSet];
  if ([s hasPrefix:@"#"]) s = [s substringFromIndex:1];
  if (s.length != 6) return nil;
  unsigned v = 0;
  if (![[NSScanner scannerWithString:s] scanHexInt:&v]) return nil;
  return [UIColor colorWithRed:((v >> 16) & 0xFF) / 255.0 green:((v >> 8) & 0xFF) / 255.0 blue:(v & 0xFF) / 255.0 alpha:1];
}

static void read_info(void) {
  NSDictionary *info = NSBundle.mainBundle.infoDictionary;
  edge = [invar_info(info, @"InvarEdge") boolValue];
  ground_light = [UIColor colorWithRed:0.961 green:0.961 blue:0.969 alpha:1];
  ground_dark = [UIColor colorWithRed:0x1B / 255.0 green:0x1C / 255.0 blue:0x1F / 255.0 alpha:1];
  id ground = invar_info(info, @"InvarGround");
  NSArray<NSString *> *g = [ground isKindOfClass:NSString.class] ? [ground componentsSeparatedByString:@","] : nil;
  if (g.count == 2 && color_hex(g[0]) && color_hex(g[1])) {
    ground_light = color_hex(g[0]);
    ground_dark = color_hex(g[1]);
  }
}

// Whether the app starts dark, before it has drawn anything: as the theme the person chose in it says (the app keeps
// "light", "dark" or "system" in user defaults under `invar.theme_pref`, falling back to legacy `mbui.theme_pref`
// when unset, matching Android's ThemePrefs), else as `tc` is (the system's). Only the choice is kept, never what the
// app last drew (mb_host_set_dark: a film's or a reader's page dark for a while).
// Explicit app override from `mb_host_set_dark`: -1 follows theme pref / system style, 0 light, 1 dark.
static int dark_explicit = -1;

static BOOL initial_dark(UITraitCollection *tc) {
  NSUserDefaults *d = NSUserDefaults.standardUserDefaults;
  NSString *pref =
      mb_ios_theme_pref_pick([d stringForKey:MB_THEME_PREF_KEY], [d stringForKey:MB_THEME_PREF_LEGACY_KEY]);
  return mb_ios_effective_dark(dark_explicit, pref, tc.userInterfaceStyle == UIUserInterfaceStyleDark);
}
// initial_dark as the scene connected (MBSceneDelegate), for the controller's view (MBController loadView)
static BOOL start_dark;

// Something the system said, on the system's channel (packages/hostapi/src/system.pion), as JSON.
static void say_system(NSDictionary *said) {
  NSData *json = [NSJSONSerialization dataWithJSONObject:said options:0 error:NULL];
  if (json) mb_post("system", (const char *)json.bytes, json.length, NULL, 0);
}

// (the column of the app's places at the view's trailing edge, the room it takes: MBRoot)
static CGFloat nav_right(void);

// (where the field's words are as the keyboard sees them: MBPos, MBRange, MB_TEXT_DOC_POSITIONS, mb_doc_word_at)
#include "ios_text_doc.h"

static int32_t menu_can;  // what the menu offers (hostapi text_menu_*: 1 cut, 2 copy, 4 paste, 8 select all, 64 own)
static NSArray<NSString *> *menu_own;  // the words of the app's own items in their order (@hostapi.text_menu_own)

#include "ios_ime.h"

@interface MBView : UIView <UITextInput, UIEditMenuInteractionDelegate, MBImeView>
@property(nonatomic, strong) CADisplayLink *link;
// the system's floating edit menu over a field's words (mb_host_text_menu), and where they are
@property(nonatomic, strong) UIEditMenuInteraction *editMenu;
@property(nonatomic) CGRect menuRect;
@property(nonatomic) BOOL menuShown;
@property(nonatomic) BOOL wantFrame;
@property(nonatomic) BOOL imeActive;
@property(nonatomic) int32_t imeFieldSession;
@property(nonatomic) MBImeReset imeReset;
@property(nonatomic) NSUInteger imeSyncDepth;
@property(nonatomic) MBImeRevision imeRevision;
@property(nonatomic) BOOL kbShown;
@property(nonatomic) CGRect caretRect;
// the field's text as the input method sees it, composition included
@property(nonatomic, copy) NSString *doc;
@property(nonatomic) NSRange sel;
@property(nonatomic) NSRange marked;
@property(nonatomic, weak) id<UITextInputDelegate> inputDelegate;
// the keyboard's trackpad moving the caret (beginFloatingCursorAtPoint: to endFloatingCursor)
@property(nonatomic) BOOL floating;
@property(nonatomic, strong) UITextInputStringTokenizer *tok;
@property(nonatomic, copy) NSDictionary *markedTextStyle;
// the size the last frame was drawn at (layoutSubviews: one drawn at once at a new one)
@property(nonatomic) CGSize drawnSize;
- (void)requestFrame;
@end

// One entry per down delivered to the canvas. Keep the callback id and last point even if UIKit drops the touch.
@interface MBCanvasPress : NSObject
@property(nonatomic, weak) UITouch *touch;
@property(nonatomic) BOOL pointer;
@property(nonatomic) int code;  // finger id, or the pointer button at down
@property(nonatomic) CGPoint point;
@end
@implementation MBCanvasPress
@end

static MBView *the_view;
static void gesture_cancel(void);
static const char *script;
// (the clear of the frame the app presented last: the frames drawn alone after it the same)
static double present_rgb[3];
static void say(NSString *s);
static int frames_drawn;
// how much later than its time the frame before reached the screen (mb_host_frame_late), and that frame's time (the
// display link's target it was drawn for; -1: none drawn since the link was paused)
static double frame_late, last_target = -1, last_settle_ms = -1;
// The frame the app waits for (@hostapi.wake_after), the time of the frame being built, the pace the frame said
// (@hostapi.frames_paced) and the rate the display link was told, the display's top-rate frame, and the wake's timer:
// what each tick, frame and fire of the timer does with them is ios_wake.h's (tested on macOS: ios_wake_test.c).
#include "ios_wake.h"
static MBIosWake wk = MB_IOS_WAKE_INIT;
// INVAR_MAC_FRAME_TRACE=1 (apple_render.m's and mac_app.m's, the same lines): each tick that holds a frame back, one
// `invar.trace ...` line on stderr, and the display link's target told the renderer for its frame. Unset, a cached int
// alone.
static int ios_frame_trace = -1;
static int ios_frame_trace_on(void) {
  if (ios_frame_trace < 0) {
    const char *v = invar_getenv("INVAR_MAC_FRAME_TRACE");
    ios_frame_trace = v && v[0] == '1' && v[1] == 0;
  }
  return ios_frame_trace;
}
// (the timer as wk says it: set again where that changed, below)
static void wake_timer_sync(void);
// (the display link told the frames' rate, and stopped by the host: below)
static void link_rate(CADisplayLink *l);
static void link_stop(CADisplayLink *l);
void mb_ios_drive_away(void);
// How far the soft keyboard reaches over the view's foot past the safe area's, in points, where it is on the screen
// now (its motion followed frame by frame: the_keyboard's), and whether it is moving.
static double ime_over(void);
static BOOL ime_moving(void);
// whether the share extension's inbox is to be looked into (shared_in, below)
static BOOL share_look;

double mb_now_ms(void) { return CACurrentMediaTime() * 1000.0; }

CTFontRef mb_platform_font(double size, int weight, int mono) {
  UIFontWeight w = weight >= 700 ? UIFontWeightBold
                   : weight >= 600 ? UIFontWeightSemibold
                   : weight >= 500 ? UIFontWeightMedium
                                   : UIFontWeightRegular;
  // mono 1: the monospaced face; 2: the system face with its digits all one width (style & 32, as tnum)
  UIFont *f = mono == 1   ? [UIFont monospacedSystemFontOfSize:size weight:w]
              : mono == 2 ? [UIFont monospacedDigitSystemFontOfSize:size weight:w]
                          : [UIFont systemFontOfSize:size weight:w];
  return (CTFontRef)CFBridgingRetain(f);
}

static void send_text(int kind, NSString *s, int a, int b) {
  mb_cb.text(0, kind, mb_string_from_ns(s ?: @""), a, b);
}

// the device beyond the window (device.pion): a key catcher's keys, the soft keyboard, the clipboard, awake, haptics
#import "ios_pasteboard.h"
#include "apple_device.h"

static void run_script_step(int step);

static BOOL app_in_background(void) {
  if (script) return NO;
  if (UIApplication.sharedApplication.applicationState == UIApplicationStateBackground) return YES;
  UIWindowScene *sc = the_view.window.windowScene;
  return sc != nil && sc.activationState == UISceneActivationStateBackground;
}

void mb_host_gpu_failed(void) {
  dispatch_async(dispatch_get_main_queue(), ^{
    [the_view requestFrame];
  });
}

@implementation MBView

static void ios_font_scale_refresh_tc(UITraitCollection *tc, BOOL request_frame);

+ (Class)layerClass { return [CAMetalLayer class]; }

- (instancetype)initWithFrame:(CGRect)f {
  self = [super initWithFrame:f];
  mb_render_init((CAMetalLayer *)self.layer);
  self.doc = @"";
  self.marked = NSMakeRange(NSNotFound, 0);
  self.tok = [[UITextInputStringTokenizer alloc] initWithTextInput:self];
  // a second finger told too (a pinch: 4 down, 5 moved, 6 up), as Android's MBView tells it
  self.multipleTouchEnabled = YES;
  self.editMenu = [[UIEditMenuInteraction alloc] initWithDelegate:self];
  [self addInteraction:self.editMenu];
  if (@available(iOS 17.0, *)) {
    __weak MBView *weakSelf = self;
    [self registerForTraitChanges:@[ UITraitPreferredContentSizeCategory.class ]
                       withHandler:^(id<UITraitEnvironment> env, UITraitCollection *was) {
                         (void)was;
                         MBView *v = weakSelf;
                         if (!v || v != the_view) return;
                         ios_font_scale_refresh_tc(env.traitCollection, YES);
                       }];
  }
  self.link = [CADisplayLink displayLinkWithTarget:self selector:@selector(tick:)];
  // (past 60 on an iPhone only as its Info.plist allows: scripts/ios.sh sets CADisableMinimumFrameDurationOnPhone)
  link_rate(self.link);
  [self.link addToRunLoop:[NSRunLoop mainRunLoop] forMode:NSRunLoopCommonModes];
  return self;
}

- (void)requestFrame {
  self.wantFrame = YES;
  mb_ios_wake_frame_asked(&wk);
  if (app_in_background()) {
    link_stop(self.link);
    return;
  }
  // (a paced link's rate taken back now, its next tick the display's next frame, not a paced step on)
  link_rate(self.link);
  self.link.paused = NO;
}

static NSInteger ios_screen_effective_max_hz(UIScreen *s) {
  return mb_apple_effective_max_hz(s ? s.maximumFramesPerSecond : 0,
                                   NSProcessInfo.processInfo.lowPowerModeEnabled ? 1 : 0);
}

// The display link told the rate the frames want (wk.paced_hz), where it, the screen's top rate or Low Power Mode
// changed: the display's highest (30 to 60 Hz in Low Power Mode), or that of what moves on by the clock alone, so a
// ProMotion screen refreshes as slowly (as the tick draws only at the paced frames). A view not yet in a window is
// told again as it is put in one (didMoveToWindow), its screen then known.
static void link_rate(CADisplayLink *l) {
  if (!l) return;
  UIScreen *s = the_view.window.windowScene.screen;
  int raw = s ? (int)s.maximumFramesPerSecond : 0;
  int low = NSProcessInfo.processInfo.lowPowerModeEnabled ? 1 : 0;
  MBIosRateRange r;
  if (!mb_ios_wake_link_rate(&wk, raw, low, &r)) return;
  l.preferredFrameRateRange = r.is_default ? CAFrameRateRangeDefault : CAFrameRateRangeMake(r.min_hz, r.max_hz, r.pref_hz);
}
// A link stopped by the host: told the rate the frames now want (a paced one's left behind, so the tick the wake's timer
// starts it for comes at the display's next frame, not a paced step on), and the wake's timer ahead of the wake again,
// never left a backstop for a link that no longer ticks.
static void link_stop(CADisplayLink *l) {
  l.paused = YES;
  link_rate(l);
  if (mb_ios_wake_link_stopped(&wk, mb_now_ms())) wake_timer_sync();
}

// The floating edit menu over the words it is about (Android's ActionMode.TYPE_FLOATING's content rect), kept there
// as they move (scrolled, typed into); what it offers is canPerformAction's.
- (CGRect)editMenuInteraction:(UIEditMenuInteraction *)i targetRectForConfiguration:(UIEditMenuConfiguration *)c {
  return self.menuRect;
}
// Over words picked with no field focused (the page's words a finger held: ui's finger_select.pion), the view is not the
// first responder (that would bring the keyboard), so the system offers nothing of its own: copy and select all made
// here, in the system's words for them, done as the field's keys are (13 copy, 12 select all).
- (UIMenu *)editMenuInteraction:(UIEditMenuInteraction *)i
           menuForConfiguration:(UIEditMenuConfiguration *)c
               suggestedActions:(NSArray<UIMenuElement *> *)suggested {
  if (self.imeActive) return [UIMenu menuWithChildren:suggested];
  NSBundle *kit = [NSBundle bundleForClass:UIApplication.class];
  NSMutableArray<UIMenuElement *> *items = [NSMutableArray array];
  __weak MBView *me = self;
  if (menu_can & 2) {
    [items addObject:[UIAction actionWithTitle:[kit localizedStringForKey:@"Copy" value:@"Copy" table:nil]
                                         image:nil
                                    identifier:nil
                                       handler:^(UIAction *a) { mb_cb.key(0, 13, 0); [me requestFrame]; }]];
  }
  if (menu_can & 8) {
    [items addObject:[UIAction actionWithTitle:[kit localizedStringForKey:@"Select All" value:@"Select All" table:nil]
                                         image:nil
                                    identifier:nil
                                       handler:^(UIAction *a) { mb_cb.key(0, 12, 0); [me requestFrame]; }]];
  }
  // (the app's own, after the system's, in their order: the k-th chosen, the key 60 + k; the menu pages on where they
  // do not fit)
  if (menu_can & 64) {
    for (NSUInteger k = 0; k < menu_own.count && k < 8; k++) {
      if (menu_own[k].length == 0) continue;
      int32_t key = 60 + (int32_t)k;
      [items addObject:[UIAction actionWithTitle:menu_own[k]
                                           image:nil
                                      identifier:nil
                                         handler:^(UIAction *a) { mb_cb.key(0, key, 0); [me requestFrame]; }]];
    }
  }
  return [UIMenu menuWithChildren:items];
}
- (void)editMenuInteraction:(UIEditMenuInteraction *)i willDismissMenuForConfiguration:(UIEditMenuConfiguration *)c
                   animator:(id<UIEditMenuInteractionAnimating>)a {
  self.menuShown = NO;
}

// A new size (the screen turned, unfolded or folded): a frame drawn now at it and shown with the change, in its Core
// Animation transaction, not at the display link's next tick, when the system had shown the frame before stretched to
// the new size the while between (its words drawn wide), as mac_app.m's drawWithWindow does for
// a window's resize. Not in a scripted run (its frames are its steps'), nor before the first frame, nor within one.
static BOOL in_frame;
static void ios_sync_gamut(UITraitCollection *tc) {
  int p3 = (tc && tc.displayGamut == UIDisplayGamutP3) ? 1 : 0;
  mb_render_set_window_screen_p3(0, p3);
}

static double drawn_for;
// A detached view may never see the lift: the press closed in the app too. Put in a window (or moved to another
// screen): the display's top rate and the link's range told for its screen now.
- (void)didMoveToWindow {
  [super didMoveToWindow];
  if (self == the_view && !self.window) gesture_cancel();
  if (self == the_view && self.window) {
    ios_sync_gamut(self.traitCollection);
    ios_font_scale_refresh_tc(self.traitCollection, YES);
    double top = (double)ios_screen_effective_max_hz(self.window.windowScene.screen);
    if (top > 0) mb_ios_wake_display(&wk, top, 0);
    link_rate(self.link);
  }
}
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
- (void)traitCollectionDidChange:(UITraitCollection *)was {
  [super traitCollectionDidChange:was];
  if (@available(iOS 17.0, *)) return;
  if (self != the_view) return;
  UITraitCollection *now = self.traitCollection;
  if (!was || (now.preferredContentSizeCategory != was.preferredContentSizeCategory &&
               ![now.preferredContentSizeCategory isEqualToString:was.preferredContentSizeCategory]))
    ios_font_scale_refresh_tc(now, YES);
}
#pragma clang diagnostic pop
- (void)layoutSubviews {
  [super layoutSubviews];
  CGSize s = self.bounds.size;
  if (self.window && frames_drawn > 0 && !script && !in_frame && !app_in_background() && !CGSizeEqualToSize(s, self.drawnSize)) {
    @autoreleasepool {
      CAMetalLayer *l = (CAMetalLayer *)self.layer;
      l.presentsWithTransaction = YES;
      frame_late = 0;
      // (never before the frame drawn last: the app's time goes on)
      [self drawFor:MAX(CACurrentMediaTime() * 1000.0, drawn_for)];
      l.presentsWithTransaction = NO;
      last_target = -1;
      last_settle_ms = -1;
    }
  }
  [self requestFrame];
}

// a touch on a web view shown under the canvas goes to it
- (UIView *)hitTest:(CGPoint)p withEvent:(UIEvent *)e {
  if (mb_views_pass_through(p.x, p.y)) return nil;
  return [super hitTest:p withEvent:e];
}

// (the run's windows and screens said to the renderer: @hostapi.present_sample)
static int windows_said;

- (void)tick:(CADisplayLink *)l {
  if (app_in_background()) {
    // (away: the host's frames ended, the app drawing again as it comes back)
    if (mb_render_drive_on()) {
      mb_render_drive_stop();
      self.wantFrame = YES;
    }
    link_stop(l);
    last_target = -1;
    last_settle_ms = -1;
    return;
  }
  // (the display's frame at its top rate, what the wake's timer is ahead of: never the link's period, a paced link's
  // whole step)
  NSInteger screen_hz = self.window.windowScene.screen.maximumFramesPerSecond;
  // (UIKit tells no display mode: 0 on a screen faster than 60 Hz, whose rate varies, as macOS says of ProMotion)
  MBFrameLink timing = {l.timestamp, l.targetTimestamp, screen_hz > 60 ? 0 : screen_hz};
  double top_hz = mb_apple_effective_max_hz((int)screen_hz, NSProcessInfo.processInfo.lowPowerModeEnabled);
  double period_s = timing.target_s - timing.vsync_s;
  mb_ios_wake_display(&wk, top_hz, period_s * 1000.0);
  link_rate(l);
  // a frame waited for (wake_after): the first whose time is at or past it, on the display's frames (not when a timer
  // happens to fire and the link wakes after it: a step a frame or two late, by as much as the timer and the link's
  // wake fall, so a resident cycle's steps 75 to 108 ms apart, not 100); the ticks before it draw nothing, and one
  // far from it (a link not paced, woken for something since let go of) leaves the link to stop below.
  // Closed-loop presenting: where the frame handed over is still to be drawn, or the presenting queue waits on a
  // drawable for it (mb_render_present_busy_of), a frame built or presented now would only take its place, built for
  // nothing. A frame due then is held back (MB_IOS_TICK_BUSY): the frame asked for, the wake with its time and pace,
  // last_target and the running link all kept, so the first tick free draws it, never before its time, its lateness
  // (frame_late) counted honestly. Asked only where a frame could be due (an idle settle tick asks nothing); never in a
  // scripted run, whose every frame is its step's; a resize's frame (layoutSubviews) is drawn outside the ticks.
  BOOL drive_on = mb_render_drive_on();
  BOOL busy = mb_ios_wake_checks_busy(&wk, self.wantFrame, drive_on, script != NULL) && mb_render_present_busy_of(0);
  // the frames of a slide the app handed over (@hostapi.self_drive) drawn here alone, the app asleep, at the display's
  // full rate, till the end it said; then (or anything else first: a frame asked for, a wake come due, a touch's) the
  // app woken for a frame of its own, which ends them, whatever it presents (mb_ios_wake_tick_plan)
  MBIosTickPlan plan = mb_ios_wake_tick_plan(&wk, timing.target_s * 1000.0, period_s * 1000.0, self.wantFrame, drive_on, busy);
  if (plan.stop_drive) {
    mb_render_drive_stop();
  }
  switch (plan.action) {
  case MB_IOS_STEP_BUSY_DRIVE:
    // (busy: none presented, the next refresh's at its own time, one past their end stopping them there)
    if (ios_frame_trace_on()) fprintf(stderr, "invar.trace defer wid=0 reason=present_busy_drive\n");
    return;
  case MB_IOS_STEP_DRIVE: {
    double at = timing.target_s * 1000.0;
    frame_late = mb_frame_late_from_target(last_target, timing.vsync_s * 1000.0);
    mb_render_frame_motion(0, period_s, top_hz, last_target >= 0, NO, 0, timing);
    int presented = mb_render_drive_present(at, present_rgb[0], present_rgb[1], present_rgb[2]);
    // (a target the frame did not take never left to a frame made outside a tick: a resize's)
    mb_render_frame_end(0);
    if (presented) {
      last_target = at;
      last_settle_ms = -1;
      // (the moment on the screen: a frame the app draws next, a resize's, never one before it)
      if (at > drawn_for) drawn_for = at;
      return;
    }
    mb_render_drive_stop();
    self.wantFrame = YES;
    break;
  }
  case MB_IOS_STEP_BUSY:
    // (held back: the wake's timer as the tick left it, the link at the rate it says, a held paced frame's the display's)
    if (ios_frame_trace_on()) fprintf(stderr, "invar.trace defer wid=0 reason=present_busy paced_hz=%d\n", (int)wk.paced_hz);
    if (plan.sync_timer) wake_timer_sync();
    if (plan.rate_again) link_rate(l);
    return;
  case MB_IOS_STEP_WAIT:
    last_target = -1;
    return;
  case MB_IOS_STEP_IDLE: {
    last_target = -1;
    // Cap idle adaptive glass settle steps to <= 60 Hz on 120 Hz ProMotion displays (matches Android MBView).
    double now_ms = l.targetTimestamp * 1000.0;
    if (last_settle_ms >= 0 && now_ms - last_settle_ms < 15.0) {
      if (mb_render_adaptive_settling_of(0)) return;
      link_stop(l);
      last_settle_ms = -1;
      return;
    }
    if (mb_render_adaptive_step(0)) {
      last_settle_ms = now_ms;
      return;
    }
    link_stop(l);
    last_settle_ms = -1;
    return;
  }
  default:  // MB_IOS_STEP_DRAW
    if (plan.sync_timer) wake_timer_sync();
    if (plan.set_want) self.wantFrame = YES;
    break;
  }
  // the frame before on the screen since the display's last refresh (the link's timestamp): past the time it was drawn
  // for, it was late by as much (a frame that took longer than the display's frame to build)
  frame_late = mb_frame_late_from_target(last_target, timing.vsync_s * 1000.0);
  // how this frame is made, for what the screen does with it (apple_render.m, present_settle.h): the link's frame, the
  // display's top rate, whether the frame before asked for this one (last_target kept), paced on purpose; one window,
  // one screen
  mb_render_frame_motion(0, period_s, top_hz, last_target >= 0, wk.paced_hz > 0, 0, timing);
  if (!windows_said) {
    windows_said = 1;
    mb_render_said_windows(1, 1);
  }
  [self drawFor:timing.target_s * 1000.0];
  // (a target the frame did not take, drawFor: returning early, never left to a frame made outside a tick)
  mb_render_frame_end(0);
  last_target = mb_frame_late_next(self.wantFrame, timing.target_s * 1000.0);
  last_settle_ms = -1;
  // (a paced frame drawn: its link left running, told the paced rate now, its next tick the wake's frame, so a paced
  // cycle is one wakeup a frame rather than the wake's timer and the link it woke; the timer only a backstop after it,
  // armed as the frame ended. The frames after it handed over to the host (asked as the frame left them: the app may
  // hand them over in it): its link kept running for them, at the display's rate.)
  int after = mb_ios_wake_after_draw(&wk, self.wantFrame, mb_render_drive_on(), app_in_background());
  if (after == MB_IOS_AFTER_RATE) link_rate(l);
  else if (after == MB_IOS_AFTER_IDLE && !mb_render_adaptive_settling_of(0)) link_stop(l);
}

// A frame for the time `target` it will be on the screen (ms, CACurrentMediaTime's clock as the touches' times are).
- (void)drawFor:(double)target {
  @autoreleasepool {
    if (app_in_background()) {
      self.wantFrame = YES;
      mb_render_background();
      return;
    }
    mb_render_foreground();
    drawn_for = target;
    CGSize s = self.bounds.size;
    self.drawnSize = s;
    // (the display's scale as this view's traits have it, said again as it changes: MBController's viewDidLoad; before
    // the view has one, the scale it was drawn at last)
    double scale = self.traitCollection.displayScale;
    if (scale <= 0) scale = self.layer.contentsScale;
    self.layer.contentsScale = scale;
    mb_text_set_scale(scale);
    mb_render_set_size(s.width, s.height, scale);
    self.wantFrame = NO;
    double t0 = frames_drawn == 0 ? mb_now_ms() : 0;
    // edge to edge, the soft keyboard over the view's foot (where the system has it in this frame of its motion): the
    // app laid out above it, the drawable keeping its size (as Android's: resizing it each step would be far too slow);
    // while it moves, a frame each display frame
    double h = edge ? MAX(1, s.height - ime_over()) : s.height;
    if (edge && ime_moving()) self.wantFrame = YES;
    // the frame's time is the display's: when this frame will be on screen (the display link's target, on
    // CACurrentMediaTime's clock as the touches' times are), as Android's is its vsync's, not when it happens to be built;
    // in one Core Animation transaction, the native views' moves and the drawable that shows their holes (mac_app.m's)
    [CATransaction begin];
    // (what it waits for and its pace said again by the frame, if it still does)
    mb_ios_wake_frame_begin(&wk, target);
    in_frame = YES;
    MBSpinFrame outer_spin = mb_spin_frame_begin(0);
    MBViewsFrame outer_views = mb_views_frame_begin(0);
    mb_cb.frame(0, s.width, h, scale, target);
    mb_views_frame_end(outer_views);
    mb_spin_frame_end(outer_spin);
    in_frame = NO;
    // (the wake's timer armed for what the frame asked: a backstop after it where the frame is paced and its link runs
    // on, ahead of it otherwise; none, stopped)
    if (mb_ios_wake_frame_end(&wk, mb_now_ms(), self.wantFrame, !self.link.paused, NO)) wake_timer_sync();
    [CATransaction commit];
    if (frames_drawn == 0)
      say([NSString stringWithFormat:@"ios: first frame %.0fx%.0f @%.0fx in %.0f ms", s.width, s.height, scale, mb_now_ms() - t0]);
    frames_drawn++;
    if (script) run_script_step(frames_drawn);
  }
}

// ---- touch ----

// Each touch at its own time (UITouch.timestamp: seconds since startup, CACurrentMediaTime's clock), which the app
// asks for while handling it; a move with the samples coalesced into it (120 Hz digitizers), each at its time.
static double event_time = -1;
// What the pointer's event being handled came from (@hostapi.event_finger): 0 an iPad's pointer (a mouse's or a
// trackpad's, its touches UITouchTypeIndirectPointer: gesture_send), -1 a finger's (the system's hand: touches.pion's
// kinds 10-14 say a finger) or none being handled.
static int event_by = -1;
static _Thread_local const MBStylusSample *event_pen;
static MBStylusSample touch_pen(UITouch *u, UIView *view) {
  if (u.type != UITouchTypePencil) return (MBStylusSample){0};
  // Each coalesced touch owns its own estimates. Later refinements never
  // replay a point or mutate a stroke already being drawn.
  return (MBStylusSample){MB_STYLUS_TIP, u.force, u.maximumPossibleForce, u.altitudeAngle,
                          [u azimuthAngleInView:view], (int32_t)u.estimatedPropertiesExpectingUpdates,
                          MB_STYLUS_TILT | MB_STYLUS_AZIMUTH};
}
static CGPoint touch_point(UITouch *u, UIView *view) {
  return u.type == UITouchTypePencil ? [u preciseLocationInView:view] : [u locationInView:view];
}
// A touch's time on the frames' clock. A UITouch's timestamp is not always on it: an iPhone Duo's touches came some 665
// ms behind CACurrentMediaTime for a while, all alike and however often the app began, then on it again (past
// long_press_ms as they went down: every tap a long press). So as the first finger goes down, what
// it is behind by, past what a touch takes to come, is taken off it and off all that follows until the next: how far
// apart they are kept as it is.
static const double touch_late_most_ms = 100.0;
static double touch_shift = 0;
static double touch_ms(double stamp) { return MIN(stamp * 1000.0 + touch_shift, mb_now_ms()); }
// Sample at the physical down. A page can wait for slop or a second finger for an arbitrary time before
// handing that down to the canvas. That wait is part of the gesture, never part of the clock offset.
static double touch_shift_at(double stamp) {
  double late = mb_now_ms() - stamp * 1000.0;
  return fabs(late) > touch_late_most_ms ? late : 0;
}
// touches.pion turns the first finger into the same press that an iPad pointer drives directly (one view_held).
// Accept either a single pointer or a group of fingers, including the ones taken from a page by MBTakeTouch.
// Only a delivered down admits later samples. In particular, lifting the owner cannot promote a rejected touch.
static NSMutableArray<MBCanvasPress *> *presses;
static int touch_next = 1;
static void abandon_pending_page(void);
static BOOL touch_is_pointer(UITouch *u) { return u.type == UITouchTypeIndirectPointer; }
static MBCanvasPress *gesture_press(UITouch *u) {
  if (u)
    for (MBCanvasPress *p in presses)
      if (p.touch == u) return p;
  return nil;
}
static MBCanvasPress *gesture_begin(UITouch *u, UIEvent *event, double shift) {
  BOOL pointer = touch_is_pointer(u);
  if ((presses.count && (pointer || presses.firstObject.pointer)) || gesture_press(u)) return nil;
  if (!presses) presses = [NSMutableArray array];
  if (!presses.count) {
    if (fabs(shift - touch_shift) > touch_late_most_ms)
      say([NSString stringWithFormat:@"ios: touches %.0f ms behind the clock", shift]);
    touch_shift = shift;
  }
  MBCanvasPress *p = [MBCanvasPress new];
  p.touch = u;
  p.pointer = pointer;
  p.code = pointer ? ((event.buttonMask & UIEventButtonMaskSecondary) ? 2 : 0) : touch_next++;
  [presses addObject:p];
  if (pointer) abandon_pending_page();
  return p;
}
static void gesture_send(MBCanvasPress *p, int kind, CGPoint point, double time, MBStylusSample pen) {
  const MBStylusSample *was_pen = event_pen;
  event_pen = pen.tool ? &pen : NULL;
  int was_by = event_by;
  double was_time = event_time;
  event_by = p.pointer ? 0 : -1;
  event_time = time;
  p.point = point;
  if (kind == 12 || kind == 13) [presses removeObjectIdenticalTo:p];
  mb_cb.pointer(0, p.pointer ? kind - 10 : kind, point.x, point.y, p.code);
  event_time = was_time;
  event_by = was_by;
  event_pen = was_pen;
}
// One cancellation ends the whole gesture in touches.pion. Close every admitted id (including any extra fingers).
static void gesture_cancel(void) {
  for (MBCanvasPress *p in [presses copy]) gesture_send(p, 13, p.point, mb_now_ms(), (MBStylusSample){0});
}
// UIKit sets phases before dispatching the callbacks of one event. A begin may precede an end in that event:
// leave that press to its own callback. A vanished touch, or an ended one absent from a later event, has lost
// its callback. Cancel it in the app before taking another down, never silently discard a held press.
static void gesture_recover(UIEvent *e) {
  for (MBCanvasPress *p in presses) {
    UITouch *u = p.touch;
    if (!u || ((u.phase == UITouchPhaseEnded || u.phase == UITouchPhaseCancelled) && ![e.allTouches containsObject:u])) {
      gesture_cancel();
      return;
    }
  }
}
// Order a simultaneous down by position, fingers first. Use the same order to assign ids and deliver presses.
static void touches_sent(int kind, NSSet<UITouch *> *t, UIEvent *e, UIView *v) {
  if (kind == 10) {
    gesture_recover(e);
    NSArray<UITouch *> *down = [t.allObjects sortedArrayUsingComparator:^NSComparisonResult(UITouch *a, UITouch *b) {
      if (a.timestamp != b.timestamp) return a.timestamp < b.timestamp ? NSOrderedAscending : NSOrderedDescending;
      if (touch_is_pointer(a) != touch_is_pointer(b)) return touch_is_pointer(a) ? NSOrderedDescending : NSOrderedAscending;
      CGPoint pa = touch_point(a, v), pb = touch_point(b, v);
      if (pa.y != pb.y) return pa.y < pb.y ? NSOrderedAscending : NSOrderedDescending;
      if (pa.x != pb.x) return pa.x < pb.x ? NSOrderedAscending : NSOrderedDescending;
      return NSOrderedSame;
    }];
    for (UITouch *u in down) {
      MBCanvasPress *p = gesture_begin(u, e, touch_shift_at(u.timestamp));
      if (p) gesture_send(p, kind, touch_point(u, v), touch_ms(u.timestamp), touch_pen(u, v));
    }
    return;
  }
  // A pointer sends its latest sample, as a mouse does. Fingers send all coalesced samples in time order,
  // breaking ties by finger id then sample index. Only the last sample closes the move batch (touches.pion).
  NSMutableArray<NSArray *> *all = [NSMutableArray array];
  for (UITouch *u in t) {
    MBCanvasPress *p = gesture_press(u);
    if (!p) continue;
    if (kind == 13) {
      gesture_cancel();
      return;
    }
    if (p.pointer) {
      gesture_send(p, kind, touch_point(u, v), touch_ms(u.timestamp), touch_pen(u, v));
      return;
    }
    NSArray<UITouch *> *some = kind == 11 ? [e coalescedTouchesForTouch:u] : nil;
    if (!some.count) some = @[ u ];
    for (NSUInteger k = 0; k < some.count; k++) [all addObject:@[ p, some[k], @(k) ]];
  }
  [all sortUsingComparator:^NSComparisonResult(NSArray *a, NSArray *b) {
    double ta = ((UITouch *)a[1]).timestamp, tb = ((UITouch *)b[1]).timestamp;
    if (ta != tb) return ta < tb ? NSOrderedAscending : NSOrderedDescending;
    int ia = ((MBCanvasPress *)a[0]).code, ib = ((MBCanvasPress *)b[0]).code;
    if (ia != ib) return ia < ib ? NSOrderedAscending : NSOrderedDescending;
    return [(NSNumber *)a[2] compare:b[2]];
  }];
  for (NSUInteger k = 0; k < all.count; k++) {
    UITouch *sample = all[k][1];
    gesture_send(all[k][0], kind == 11 && k + 1 < all.count ? 14 : kind, touch_point(sample, v),
                 touch_ms(sample.timestamp), touch_pen(sample, v));
  }
}
- (void)touchesBegan:(NSSet<UITouch *> *)t withEvent:(UIEvent *)e {
  touches_sent(10, t, e, self);
}
- (void)touchesMoved:(NSSet<UITouch *> *)t withEvent:(UIEvent *)e {
  touches_sent(11, t, e, self);
}
- (void)touchesEnded:(NSSet<UITouch *> *)t withEvent:(UIEvent *)e {
  touches_sent(12, t, e, self);
}
- (void)touchesCancelled:(NSSet<UITouch *> *)t withEvent:(UIEvent *)e {
  touches_sent(13, t, e, self);
}

static NSMutableDictionary<NSNumber *, NSNumber *> *ios_held_keys;

static void ios_held_record(UIKeyboardHIDUsage usage, int32_t code) {
  if (code == 0) return;
  if (!ios_held_keys) ios_held_keys = [NSMutableDictionary dictionary];
  ios_held_keys[@((NSInteger)usage)] = @(code);
}

static int32_t ios_held_take(UIKeyboardHIDUsage usage) {
  if (!ios_held_keys.count) return 0;
  NSNumber *k = @((NSInteger)usage);
  NSNumber *n = ios_held_keys[k];
  if (!n) return 0;
  [ios_held_keys removeObjectForKey:k];
  return n.intValue;
}

static void ios_phys_all_up(void);
static void ios_held_release_all(void) {
  ios_phys_all_up();
  if (!ios_held_keys.count) return;
  NSArray<NSNumber *> *codes = [ios_held_keys.allValues copy];
  [ios_held_keys removeAllObjects];
  for (NSNumber *n in codes) {
    if (n.intValue) mb_host_outside(MB_OUTSIDE_KEY_UP, n.intValue, 0);
  }
}

// ---- hardware keys ----

static void ios_tap_key(int32_t code, int32_t mods) {
  mb_cb.key(0, code, mods);
  mb_host_outside(MB_OUTSIDE_KEY_UP, code, mods);
}

- (void)pressesBegan:(NSSet<UIPress *> *)presses withEvent:(UIPressesEvent *)event {
  BOOL handled = NO;
  for (UIPress *p in presses) {
    if (!p.key || !self.imeActive) continue;
    mb_ime_hardware_key_active(self);
    if (self.marked.location != NSNotFound) continue;
    // a key catcher's focus (apple_device.h): its keys
    if (key_catching) {
      int cmods = 0;
      int caught = catch_press_code(p, &cmods);
      if (caught) {
        ios_held_record(p.key.keyCode, caught);
        mb_cb.key(0, caught, cmods);
        handled = YES;
      }
      continue;
    }
    // what is held with it (ui's mod_*): ⌘← to the line's start, ⌥← by words, as an iPad's fields have them
    UIKeyModifierFlags m = p.key.modifierFlags;
    int mods = ((m & UIKeyModifierShift) ? 1 : 0) | ((m & UIKeyModifierControl) ? 2 : 0) |
               ((m & UIKeyModifierAlternate) ? 4 : 0) | ((m & UIKeyModifierCommand) ? 8 : 0);
    int code = 0;
    switch (p.key.keyCode) {
      case UIKeyboardHIDUsageKeyboardLeftArrow: code = 3; break;
      case UIKeyboardHIDUsageKeyboardRightArrow: code = 4; break;
      case UIKeyboardHIDUsageKeyboardUpArrow: code = 5; break;
      case UIKeyboardHIDUsageKeyboardDownArrow: code = 6; break;
      case UIKeyboardHIDUsageKeyboardApplication: if (mods == 0) code = 54; break;
      case UIKeyboardHIDUsageKeyboardF10: if (mods == 1) code = 51; break;
      default: break;
    }
    if (code) {
      ios_held_record(p.key.keyCode, code);
      mb_cb.key(0, code, mods);
      handled = YES;
    }
  }
  if (!handled) [super pressesBegan:presses withEvent:event];
}

// ---- UITextInput ----

- (id<MBImeDelegate>)imeInputDelegate { return (id<MBImeDelegate>)self.inputDelegate; }
- (BOOL)canBecomeFirstResponder { return mb_ime_can_become_first_responder(self); }
- (BOOL)resignFirstResponder {
  BOOL resigned = [super resignFirstResponder];
  if (resigned) mb_ime_forget_revision(self);
  return resigned;
}
// (a key catcher has none, but says it has: the keyboard's delete then deletes, as Backspace, on the screen it types into)
- (BOOL)hasText { return key_catching || self.doc.length > 0; }

// What the keyboard does is also done here to the field's text as the keyboard sees it (`doc`, `sel`), as the field
// will do it: the keyboard reads its words round the caret between keys (its suggestions, its corrections) before the
// field says them back (mb_host_set_ime), which tells the keyboard of a change only where the field's differ.
- (void)echo:(NSRange)r with:(NSString *)t {
  NSUInteger n = self.doc.length;
  NSUInteger a = MIN(r.location, n), b = MIN(r.location + r.length, n);
  self.doc = [self.doc stringByReplacingCharactersInRange:NSMakeRange(a, b - a) withString:t];
  self.sel = NSMakeRange(a + t.length, 0);
}

- (void)insertText:(NSString *)text {
  if (!mb_ime_begin_input(self)) return;
  if ([text isEqualToString:@"\n"]) {
    mb_ime_forget_revision(self);
    if (self.marked.location != NSNotFound) send_text(2, @"", 0, 0);
    self.marked = NSMakeRange(NSNotFound, 0);
    ios_tap_key(7, 0);
    return;
  }
  if (mb_ime_drop_revision(self, text, key_catching, mb_now_ms())) return;
  [self echo:self.marked.location != NSNotFound ? self.marked : self.sel with:text];
  self.marked = NSMakeRange(NSNotFound, 0);
  send_text(0, text, 0, 0);
}

- (void)deleteBackward {
  if (!mb_ime_begin_input(self)) return;
  mb_ime_note_delete(self, key_catching, mb_now_ms());
  if (self.marked.location != NSNotFound) {
    send_text(1, @"", 0, 0);
    [self echo:self.marked with:@""];
    self.marked = NSMakeRange(NSNotFound, 0);
    return;
  }
  if (!key_catching && self.sel.length > 0) [self echo:self.sel with:@""];
  else if (!key_catching && self.sel.location > 0 && self.sel.location <= self.doc.length)
    [self echo:[self.doc rangeOfComposedCharacterSequenceAtIndex:self.sel.location - 1] with:@""];
  ios_tap_key(1, 0);
}

- (void)replaceRange:(UITextRange *)range withText:(NSString *)text {
  if (!mb_ime_begin_input(self)) return;
  MBRange *r = [range isKindOfClass:MBRange.class] ? (MBRange *)range : nil;
  BOOL wasMarked = self.marked.location != NSNotFound;
  self.marked = NSMakeRange(NSNotFound, 0);
  // A revision can use a valid insertion at (0, 0) after deleting from the already empty field.
  if (!mb_ime_valid_range(r != nil, r.a, r.b, self.doc.length) ||
      mb_ime_drop_revision(self, text, key_catching, mb_now_ms())) {
    if (wasMarked) send_text(1, @"", 0, 0);
    return;
  }
  mb_ime_forget_revision(self);
  [self echo:NSMakeRange(r.a, r.b - r.a) with:text];
  send_text(3, @"", (int)r.a, (int)r.b);
  send_text(0, text, 0, 0);
}

- (UITextRange *)selectedTextRange {
  return [MBRange from:self.sel.location to:self.sel.location + self.sel.length];
}
- (void)setSelectedTextRange:(UITextRange *)range {
  if (!mb_ime_begin_input(self)) return;
  MBRange *r = (MBRange *)range;
  // (the keyboard's trackpad: UIKit puts what closestPositionToPoint: answered after each of its moves, the caret
  // where it was before the field moved it; the field's to place it then)
  if (self.marked.location != NSNotFound || self.floating) return;
  self.sel = NSMakeRange(r.a, r.b - r.a);
  send_text(3, @"", (int)r.a, (int)r.b);
}

- (UITextRange *)markedTextRange {
  if (self.marked.location == NSNotFound) return nil;
  return [MBRange from:self.marked.location to:self.marked.location + self.marked.length];
}

- (void)setMarkedText:(NSString *)text selectedRange:(NSRange)sel {
  if (!mb_ime_begin_input(self)) return;
  NSString *t = text ?: @"";
  if (mb_ime_drop_revision(self, t, key_catching, mb_now_ms())) return;
  NSUInteger start = self.marked.location != NSNotFound ? self.marked.location : self.sel.location;
  NSUInteger oldLen = self.marked.location != NSNotFound ? self.marked.length : self.sel.length;
  NSString *base = self.doc;
  if (start + oldLen <= base.length)
    self.doc = [base stringByReplacingCharactersInRange:NSMakeRange(start, oldLen) withString:t];
  self.marked = t.length ? NSMakeRange(start, t.length) : NSMakeRange(NSNotFound, 0);
  self.sel = NSMakeRange(start + sel.location, sel.length);
  send_text(1, t, (int)sel.location, (int)sel.length);
}

- (void)unmarkText {
  if (!mb_ime_begin_input(self)) return;
  if (self.marked.location == NSNotFound) return;
  self.marked = NSMakeRange(NSNotFound, 0);
  send_text(2, @"", 0, 0);
}

// (its words, the places in them and the ranges between, as the keyboard and the tokenizer read them: ios_text_doc.h)
MB_TEXT_DOC_POSITIONS
- (id<UITextInputTokenizer>)tokenizer { return self.tok; }
- (NSWritingDirection)baseWritingDirectionForPosition:(UITextPosition *)p
                                          inDirection:(UITextStorageDirection)d {
  return NSWritingDirectionLeftToRight;
}
- (void)setBaseWritingDirection:(NSWritingDirection)w forRange:(UITextRange *)r {}
- (CGRect)firstRectForRange:(UITextRange *)r { return self.caretRect; }
- (CGRect)caretRectForPosition:(UITextPosition *)p { return self.caretRect; }
- (NSArray<UITextSelectionRect *> *)selectionRectsForRange:(UITextRange *)r { return @[]; }
- (UITextPosition *)closestPositionToPoint:(CGPoint)p { return [MBPos at:self.sel.location]; }
- (UITextPosition *)closestPositionToPoint:(CGPoint)p withinRange:(UITextRange *)r {
  return [MBPos at:((MBRange *)r).a];
}
- (UITextRange *)characterRangeAtPoint:(CGPoint)p { return nil; }
// The keyboard's trackpad (a long press on the space bar): where the finger has gone, the field's to move the caret by
// (text kinds 9, 10, in 64ths of a point: the finger's way as finely as UIKit has it, device.pion's text_float_unit;
// its words' places are the app's, not the view's, so closestPositionToPoint cannot answer it), and its let go (11:
// the caret the field drew for it slides back to the caret).
- (void)beginFloatingCursorAtPoint:(CGPoint)p {
  self.floating = YES;
  send_text(9, @"", (int)lround(p.x * 64.0), (int)lround(p.y * 64.0));
  [self requestFrame];
}
- (void)updateFloatingCursorAtPoint:(CGPoint)p {
  send_text(10, @"", (int)lround(p.x * 64.0), (int)lround(p.y * 64.0));
  [self requestFrame];
}
- (void)endFloatingCursor {
  self.floating = NO;
  send_text(11, @"", 0, 0);
  [self requestFrame];
}
// The system's edit actions (its floating edit menu: mb_host_text_menu; a hardware keyboard's ⌘X, ⌘C, ⌘V, ⌘A; a
// scripted run's paste): what the field's menu offers (cut and copy over words picked, paste, select all), done as
// Android's floating menu does them (MBView.textMenu): cut, copy and select all as the field's own keys, Select over
// the caret the word there (select:, iOS's own), the clipboard's words pasted (text kind 8: put in as typed, a step of
// its own to undo; a long paste is the app's to take: the editor's paste_limit). A picture on it (a screenshot copied) is the app's ⌘V (1000 + v) as the Mac's paste_from
// sends it, read there and then (@hostapi.clip_read, within the paste the person chose: no "allow paste" asked) and
// put in as a file where the field takes files; so is HTML in a document that takes it (hostapi ime_action_rich), with
// or without words beside it. Nothing else of the system's (look up, translate, share…), which
// Android's menu has none of either.
// (the types on it asked, never what it holds: no "allow paste")
static BOOL ios_paste_reads_html(MBIosPasteboardWrite *pending) {
  if (ime_action_kind != IME_ACTION_RICH) return NO;
  if (pending) return mb_ios_pasteboard_shadow_html_data(pending) != nil;
  return [UIPasteboard.generalPasteboard containsPasteboardTypes:@[ @"public.html" ]];
}
- (BOOL)canPerformAction:(SEL)action withSender:(id)sender {
  if (!self.imeActive || key_catching) return NO;
  if (action == @selector(paste:)) {
    MBIosPasteboardQueue *pbq = mb_ios_pasteboard_shared();
    MBIosPasteboardWrite *pending = nil;
    if ([pbq copyPendingWrite:&pending]) {
      return mb_ios_pasteboard_shadow_has_pasteable(pending) || ios_paste_reads_html(pending);
    }
    // Never touch UIPasteboard.generalPasteboard on the main thread (Universal Clipboard /
    // pasteboardd XPC can stall for >1s). Read the background-probed snapshot instead; before the
    // first probe finishes or while an invalidation awaits refresh, kick off an async probe and
    // fail open so cold-start or post-switch paste/Cmd+V is never blocked by a stale NO.
    MBIosPasteboardProbe snap = [pbq probeSnapshot];
    if (!snap.probed || snap.stale) {
      [pbq scheduleProbe];
      return YES;
    }
    return snap.hasStrings || snap.hasImages || (ime_action_kind == IME_ACTION_RICH && snap.hasHtml);
  }
  if (action == @selector(cut:)) return (menu_can & 1) != 0;
  if (action == @selector(copy:)) return (menu_can & 2) != 0;
  if (action == @selector(selectAll:)) return (menu_can & 8) != 0;
  // (Select over the caret: the word there, as UITextField's menu offers it: ios_ime.h)
  if (action == @selector(select:))
    return mb_ime_can_select(self, ime_action_kind == 4) && mb_doc_word_at(self, self.sel.location).location != NSNotFound;
  return NO;
}
- (void)paste:(id)sender {
  mb_ime_flush_reset(self);
  mb_ime_forget_revision(self);
  MBIosPasteboardWrite *pending = nil;
  if ([mb_ios_pasteboard_shared() copyPendingWrite:&pending]) {
    if (mb_ios_pasteboard_shadow_image_data(pending) || ios_paste_reads_html(pending)) {
      ios_tap_key(1000 + 'v', 8);
      [self requestFrame];
      return;
    }
    NSString *s = mb_ios_pasteboard_shadow_strings(pending);
    if (s.length) send_text(8, s, 0, 0);
    return;
  }
  UIPasteboard *pb = UIPasteboard.generalPasteboard;
  if (pb.hasImages || ios_paste_reads_html(nil)) {
    ios_tap_key(1000 + 'v', 8);
    [self requestFrame];
    return;
  }
  NSString *s = pb.string;
  if (s.length) send_text(8, s, 0, 0);
}
- (void)cut:(id)sender { mb_cb.key(0, 14, 0); [self requestFrame]; }
- (void)copy:(id)sender { mb_cb.key(0, 13, 0); [self requestFrame]; }
- (void)selectAll:(id)sender { mb_cb.key(0, 12, 0); [self requestFrame]; }
// The menu's Select: the word at the caret, as the system's tokenizer finds it round the caret (ios_text_doc.h's
// mb_doc_word_at), picked here and in the field. Send text_menu_select so the field can distinguish the
// menu action from an ordinary selection change (setSelectedTextRange:, kind 3).
- (void)select:(id)sender {
  if (!mb_ime_can_select(self, ime_action_kind == 4)) return;
  NSRange w = mb_doc_word_at(self, self.sel.location);
  if (w.location == NSNotFound) return;
  mb_ime_put_sel(self, w);
  send_text(15, @"", (int)w.location, (int)NSMaxRange(w));
  [self requestFrame];
}
// The keyboard as Android's app asks for it (MBView.onCreateInputConnection: plain text, many lines, its suggestions,
// no action of its own): no capitals put in by itself, no quotes or dashes made curly, its return key a new line the
// field decides on; a search field's (hostapi ime_action, apple_device.h) its search key, an address's the keyboard
// for addresses and its go key, a number's digits and its done key, a number with a fraction's the decimal pad.
- (UIKeyboardType)keyboardType {
  if (key_catching) return UIKeyboardTypeDefault;
  return ime_keyboard_kind() == 2 ? UIKeyboardTypeURL : ime_action_kind == 3 ? UIKeyboardTypeNumbersAndPunctuation
    : ime_action_kind == 5 ? UIKeyboardTypeEmailAddress : ime_action_kind == 7 ? UIKeyboardTypeDecimalPad
    : UIKeyboardTypeDefault;
}
// (a secret's, hostapi ime_action 4, a token or a password; an email address's, 5; words taken as typed, 6; a number
// with a fraction's, 7: no corrections nor spelling, nothing of it suggested)
- (UITextAutocorrectionType)autocorrectionType {
  return key_catching || ime_keyboard_kind() >= 4 ? UITextAutocorrectionTypeNo : UITextAutocorrectionTypeDefault;
}
- (UITextSpellCheckingType)spellCheckingType {
  return key_catching || ime_keyboard_kind() >= 4 ? UITextSpellCheckingTypeNo : UITextSpellCheckingTypeDefault;
}
- (UITextAutocapitalizationType)autocapitalizationType { return UITextAutocapitalizationTypeNone; }
- (UITextSmartQuotesType)smartQuotesType { return UITextSmartQuotesTypeNo; }
- (UITextSmartDashesType)smartDashesType { return UITextSmartDashesTypeNo; }
- (UITextSmartInsertDeleteType)smartInsertDeleteType { return UITextSmartInsertDeleteTypeNo; }
- (UIReturnKeyType)returnKeyType {
  // (the decimal pad shows none: Done, where a keyboard brought instead, a hardware one's, says one)
  return ime_action_kind == 1 ? UIReturnKeySearch : ime_action_kind == 2 ? UIReturnKeyGo
    : ime_action_kind == 3 || ime_action_kind == 7 ? UIReturnKeyDone : UIReturnKeyDefault;
}

@end

// ---- a finger on a page under the canvas ----

// A finger that goes down on a page the app says gives up some of its touches (ui's Touch, mb_views_touch_at): the
// page's until it has gone further up or down than across past the slop ("vertical") or a second finger comes down
// ("pinch"); from then the canvas's, from where it went down (the page's touches called off: cancelsTouchesInView).
// The page's own gestures wait for this one to fail first.
@interface MBTakeTouch : UIGestureRecognizer <UIGestureRecognizerDelegate>
@property(nonatomic, weak) UIView *canvas;
@property(nonatomic, weak) UITouch *one;
@property(nonatomic, weak) UITouch *two;
@property(nonatomic) CGPoint from;
// when the first finger went down (its timestamp then: what the canvas is given as its down's time)
@property(nonatomic) double fromTime;
@property(nonatomic) MBStylusSample fromPen;  // the UITouch itself changes while the page decides
// A second pen may also go down before vertical takeover.
@property(nonatomic) MBStylusSample secondPen;
@property(nonatomic) CGPoint secondFrom;
@property(nonatomic) double secondTime;
@property(nonatomic) double fromShift;  // applied only if this page starts the canvas gesture
@property(nonatomic) double slop;
@property(nonatomic, copy) NSString *mode;
- (void)abandonPending;
@end

// The page can stay completely still through a pointer click. Once the canvas accepts the pointer,
// the earlier page down can no longer be delivered, even if recognition happens after the click.
static __weak MBTakeTouch *pending_page;
static void abandon_pending_page(void) {
  [pending_page abandonPending];
}

@implementation MBTakeTouch
// UIKit need not reset synchronously when asked to fail. A rejected page finger must never be replayed
// after the pointer has left. Nothing pending has reached the canvas, so leave its active presses alone.
- (void)abandonPending {
  if (pending_page == self) pending_page = nil;
  self.one = nil;
  self.two = nil;
  self.mode = nil;
  self.state = UIGestureRecognizerStateFailed;
}
// Page fingers use the canvas's admission and cancellation rules, including the delayed down on takeover.
- (void)canvasTouch:(int)kind of:(UITouch *)u at:(CGPoint)p time:(double)t {
  if (kind == 10 && pending_page == self) pending_page = nil;
  MBCanvasPress *press = kind == 10 ? gesture_begin(u, nil, self.fromShift) : gesture_press(u);
  if (!press) return;
  MBStylusSample pen = kind == 10 ? (self.one == u ? self.fromPen : self.secondPen) : touch_pen(u, self.canvas);
  gesture_send(press, kind, p, touch_ms(t), pen);
}
- (void)touchesBegan:(NSSet<UITouch *> *)t withEvent:(UIEvent *)e {
  gesture_recover(e);
  if (presses.firstObject.pointer) {
    if (self.state == UIGestureRecognizerStatePossible) [self abandonPending];
    return;
  }
  for (UITouch *u in t) {
    if (!self.one) {
      CGPoint p = touch_point(u, self.canvas);
      double slop = 0;
      const char *m = mb_views_touch_at(p.x, p.y, &slop);
      if (!m || (strcmp(m, "vertical") != 0 && strcmp(m, "pinch") != 0)) {
        [self abandonPending];
        return;
      }
      self.one = u;
      pending_page = self;
      self.from = p;
      self.fromTime = u.timestamp;
      self.fromPen = touch_pen(u, self.canvas);
      self.fromShift = touch_shift_at(self.fromTime);
      self.slop = slop;
      self.mode = [NSString stringWithUTF8String:m];
    } else if (!self.two) {
      self.two = u;
      self.secondPen = touch_pen(u, self.canvas);
      if (self.secondPen.tool) {
        self.secondFrom = touch_point(u, self.canvas);
        self.secondTime = u.timestamp;
      }
      if (self.state == UIGestureRecognizerStatePossible && [self.mode isEqualToString:@"pinch"]) {
        self.state = UIGestureRecognizerStateBegan;
        [self canvasTouch:10 of:self.one at:self.from time:self.fromTime];
        if (!self.fromPen.tool || self.one.timestamp != self.fromTime)
          [self canvasTouch:11 of:self.one at:touch_point(self.one, self.canvas) time:self.one.timestamp];
        [self canvasTouch:10 of:u at:touch_point(u, self.canvas) time:u.timestamp];
      } else if (self.state == UIGestureRecognizerStateBegan || self.state == UIGestureRecognizerStateChanged) {
        [self canvasTouch:10 of:u at:touch_point(u, self.canvas) time:u.timestamp];
      }
    }
  }
}
- (void)touchesMoved:(NSSet<UITouch *> *)t withEvent:(UIEvent *)e {
  UITouch *u = self.one;
  if (!u) return;
  CGPoint p = touch_point(u, self.canvas);
  if (self.state == UIGestureRecognizerStatePossible) {
    if (presses.firstObject.pointer) {
      [self abandonPending];
      return;
    }
    double dx = p.x - self.from.x, dy = p.y - self.from.y;
    if ([self.mode isEqualToString:@"vertical"] && fabs(dy) > self.slop && fabs(dy) > fabs(dx)) {
      self.state = UIGestureRecognizerStateBegan;
      [self canvasTouch:10 of:u at:self.from time:self.fromTime];
      if (self.two && self.secondPen.tool) {
        [self canvasTouch:10 of:self.two at:self.secondFrom time:self.secondTime];
        NSSet *moved = [t containsObject:self.two] ? [NSSet setWithObjects:u, self.two, nil] : [NSSet setWithObject:u];
        touches_sent(11, moved, e, self.canvas);
      } else {
        if (self.fromPen.tool) touches_sent(11, [NSSet setWithObject:u], e, self.canvas);
        else [self canvasTouch:11 of:u at:p time:u.timestamp];
        if (self.two) [self canvasTouch:10 of:self.two at:touch_point(self.two, self.canvas) time:self.two.timestamp];
      }
    } else if ([self.mode isEqualToString:@"vertical"] && fabs(dx) > self.slop) {
      // sideways first: the page's
      [self abandonPending];
    }
    return;
  }
  self.state = UIGestureRecognizerStateChanged;
  // (each finger's where it is now, the earlier first)
  UITouch *two = self.two && [t containsObject:self.two] ? self.two : nil;
  BOOL one = [t containsObject:u];
  if ((one && u.type == UITouchTypePencil) || two.type == UITouchTypePencil) {
    NSSet *moved = one && two ? [NSSet setWithObjects:u, two, nil] : [NSSet setWithObject:one ? u : two];
    touches_sent(11, moved, e, self.canvas);
    return;
  }
  if (two && one && two.timestamp < u.timestamp) {
    [self canvasTouch:11 of:two at:touch_point(two, self.canvas) time:two.timestamp];
    two = nil;
  }
  if (one) [self canvasTouch:11 of:u at:p time:u.timestamp];
  if (two) [self canvasTouch:11 of:two at:touch_point(two, self.canvas) time:two.timestamp];
}
// `t` let go (12) or called off (13): taken, each handed on as it is; the first let go with the second down, the
// second the first from then (as touches.pion has it), the touch the canvas's till it is let go too
- (void)ended:(NSSet<UITouch *> *)t kind:(int)kind {
  BOOL taken = self.state == UIGestureRecognizerStateBegan || self.state == UIGestureRecognizerStateChanged;
  if (!taken) {
    if (self.state != UIGestureRecognizerStatePossible) return;
    // Until vertical takeover only the first contact decides the gesture. A second can leave independently.
    if (self.one && [t containsObject:self.one]) [self abandonPending];
    else if (self.two && [t containsObject:self.two]) self.two = nil;
    return;
  }
  if (kind == 13 && (gesture_press(self.one) || gesture_press(self.two))) {
    gesture_cancel();
    self.state = UIGestureRecognizerStateCancelled;
    return;
  }
  if (self.two && [t containsObject:self.two]) {
    [self canvasTouch:kind of:self.two at:touch_point(self.two, self.canvas) time:self.two.timestamp];
    self.two = nil;
  }
  if (self.one && [t containsObject:self.one]) {
    [self canvasTouch:kind of:self.one at:touch_point(self.one, self.canvas) time:self.one.timestamp];
    if (kind == 12 && self.two) {
      self.one = self.two;
      self.two = nil;
      return;
    }
    self.state = kind == 12 ? UIGestureRecognizerStateEnded : UIGestureRecognizerStateCancelled;
  }
}
- (void)touchesEnded:(NSSet<UITouch *> *)t withEvent:(UIEvent *)e {
  [self ended:t kind:12];
}
- (void)touchesCancelled:(NSSet<UITouch *> *)t withEvent:(UIEvent *)e {
  [self ended:t kind:13];
}
- (void)reset {
  if (pending_page == self) pending_page = nil;
  if (gesture_press(self.one) || gesture_press(self.two)) gesture_cancel();
  [super reset];
  self.one = nil;
  self.two = nil;
}
- (BOOL)gestureRecognizer:(UIGestureRecognizer *)g shouldBeRequiredToFailByGestureRecognizer:(UIGestureRecognizer *)o {
  return YES;
}
@end


// ---------------------------------------------------------------------------

// Ensure pure-C orientation mask constants in ios_window_state.h match UIKit.
_Static_assert(MB_IOS_ORIENT_PORTRAIT == UIInterfaceOrientationMaskPortrait, "portrait mask mismatch");
_Static_assert(MB_IOS_ORIENT_PORTRAIT_UPSIDE_DOWN == UIInterfaceOrientationMaskPortraitUpsideDown,
               "upside-down mask mismatch");
_Static_assert(MB_IOS_ORIENT_LANDSCAPE_LEFT == UIInterfaceOrientationMaskLandscapeLeft, "landscape-left mask mismatch");
_Static_assert(MB_IOS_ORIENT_LANDSCAPE_RIGHT == UIInterfaceOrientationMaskLandscapeRight,
               "landscape-right mask mismatch");
_Static_assert(MB_IOS_ORIENT_LANDSCAPE == UIInterfaceOrientationMaskLandscape, "landscape mask mismatch");
_Static_assert(MB_IOS_ORIENT_ALL_BUT_UPSIDE_DOWN == UIInterfaceOrientationMaskAllButUpsideDown,
               "all-but-upside-down mask mismatch");
_Static_assert(MB_IOS_ORIENT_ALL == UIInterfaceOrientationMaskAll, "all mask mismatch");

@interface MBController : UIViewController
// not edge to edge: the app's view's foot, above the safe area's as far as the keyboard reaches past that
@property(nonatomic, strong) NSLayoutConstraint *bottom;
@property(nonatomic) BOOL dark;
// the bars last said to the app (edge to edge), in points
@property(nonatomic) UIEdgeInsets saidBars;
@property(nonatomic) BOOL barsSaid;
// turned sideways for a film (@hostapi.set_sideways)
@property(nonatomic) BOOL sideways;
// an iPhone let turn as held (@hostapi.set_turnable: a station's screen looked at)
@property(nonatomic) BOOL turnable;
// explicit system-bar hiding (@hostapi.set_system_bars_hidden), independent of sideways
@property(nonatomic) BOOL systemBarsHidden;
// the size classes last said to the app (`size_class`: its width's and its height's, a space between)
@property(nonatomic, copy) NSString *saidClasses;
// the hinge as the system last said it (a UIHingeStatus; -1 none: no hinge, or not said yet), and the fold last said to
// the app (`fold`)
@property(nonatomic) NSInteger hinge;
@property(nonatomic, copy) NSDictionary *saidFold;
- (void)keyboardMoved;
@end

static MBController *the_controller;
// (the system's back, asked of a controller, and the view it finds to ask: below, by mb_host_set_back and mb_host_a11y_on)
static BOOL go_back(void);
static UIView *back_spot(void);
// Desired sideways/turnable flags kept on the main thread so calls before MBController creation take effect at init.
static MBIOSOrientationState orientation_state = MB_IOS_ORIENTATION_STATE_INIT;
// Cached device idiom (1 phone, 0 iPad, -1 unknown yet) for off-main-thread mb_host_set_turnable returns.
static _Atomic int32_t ios_is_phone_cached = -1;

// Where the soft keyboard is: its mark's top (below).
@interface MBKeyboardPlace : UIView
@property(nonatomic, readonly) UIView *mark;
@end
static MBKeyboardPlace *the_keyboard;
static double kb_highest;  // the highest its mark was sent to since it was last found at rest (kb_top)

@implementation MBController
- (instancetype)initWithNibName:(NSString *)nibNameOrNil bundle:(NSBundle *)nibBundleOrNil {
  self = [super initWithNibName:nibNameOrNil bundle:nibBundleOrNil];
  if (self) {
    int32_t sideways = 0, turnable = 0, bars_hidden = 0;
    mb_ios_orientation_attach(&orientation_state, &sideways, &turnable, &bars_hidden);
    _sideways = sideways != 0;
    _turnable = turnable != 0;
    _systemBarsHidden = bars_hidden != 0;
    _hinge = -1;
    atomic_store_explicit(&ios_is_phone_cached,
                          self.traitCollection.userInterfaceIdiom != UIUserInterfaceIdiomPad ? 1 : 0,
                          memory_order_release);
  }
  return self;
}
// the status bar's words light over the app drawn dark, dark over it drawn light (@hostapi.set_dark)
- (UIStatusBarStyle)preferredStatusBarStyle {
  return self.dark ? UIStatusBarStyleLightContent : UIStatusBarStyleDarkContent;
}
- (void)applyDark:(BOOL)dark {
  if (self.dark == dark) return;
  self.dark = dark;
  if (self.isViewLoaded) {
    UIColor *bg = dark ? ground_dark : ground_light;
    self.view.backgroundColor = bg;
    if (self.view.window) self.view.window.backgroundColor = bg;
  }
  [self setNeedsStatusBarAppearanceUpdate];
}
// on its side while a film asks (@hostapi.set_sideways), the status bar and the home indicator out of its way then (as
// Android's system bars: a swipe brings them for a while); else as turned on a foldable, closed or open (a foldable's cover turns with its inner panel as iOS dictates), upright on
// an iPhone, as turned on an iPad (mb_ios_orientation_mask), an iPhone as turned too while the app lets it (@hostapi.set_turnable)
- (UIInterfaceOrientationMask)supportedInterfaceOrientations { return [self held]; }
- (UIInterfaceOrientationMask)held {
  return (UIInterfaceOrientationMask)mb_ios_orientation_mask(
      self.sideways ? 1 : 0,
      self.hinge >= 0 ? 1 : 0,
      self.traitCollection.userInterfaceIdiom == UIUserInterfaceIdiomPad ? 1 : 0,
      self.turnable ? 1 : 0);
}
- (BOOL)prefersStatusBarHidden {
  return mb_ios_system_bars_hidden(self.sideways ? 1 : 0, self.systemBarsHidden ? 1 : 0) != 0;
}
- (BOOL)prefersHomeIndicatorAutoHidden {
  return mb_ios_system_bars_hidden(self.sideways ? 1 : 0, self.systemBarsHidden ? 1 : 0) != 0;
}
- (BOOL)accessibilityPerformEscape { return go_back(); }
// the system's light or dark changed (@hostapi.system_dark, read as frames are built), or the display's scale (the
// view's drawn at: MBView's drawFor): a frame; the window's size
// classes changed (an iPhone Duo opened or closed, the app put beside another): said to the app; the hinge moved: said
- (void)viewDidLoad {
  [super viewDidLoad];
  if (@available(iOS 17.0, *)) {
    [self registerForTraitChanges:@[ UITraitUserInterfaceStyle.class, UITraitDisplayScale.class, UITraitDisplayGamut.class ]
                       withHandler:^(id<UITraitEnvironment> env, UITraitCollection *was) {
                         MBController *c = (MBController *)env;
                         if (dark_explicit < 0 && c.traitCollection.userInterfaceStyle != was.userInterfaceStyle)
                           [c applyDark:initial_dark(c.traitCollection)];
                         ios_sync_gamut(c.traitCollection);
                         [the_view requestFrame];
                       }];
    [self registerForTraitChanges:@[ UITraitHorizontalSizeClass.class, UITraitVerticalSizeClass.class ]
                       withHandler:^(id<UITraitEnvironment> env, UITraitCollection *was) { [(MBController *)env saySizeClasses]; }];
  }
  self.hinge = -1;
#ifdef __IPHONE_27_1
  if (@available(iOS 27.1, *)) {
    // its first state at once, then each change (nil: no hinge where the view is)
    __weak MBController *weak = self;
    UIHingeInteraction *h = [[UIHingeInteraction alloc] initWithUpdateHandler:^(UIHingeInteraction *i, UIHingeInteractionUpdate *u) {
      MBController *c = weak;
      if (!c) return;
      NSInteger was = c.hinge;
      c.hinge = u.hinge ? (NSInteger)u.hinge.status : -1;
      // a hinge known (a foldable) or gone: the ways it may turn with it (`held`)
      if ((was >= 0) != (c.hinge >= 0)) [c setNeedsUpdateOfSupportedInterfaceOrientations];
      [c sayFold];
    }];
    [self.view addInteraction:h];
  }
#endif
}
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
- (void)traitCollectionDidChange:(UITraitCollection *)was {
  [super traitCollectionDidChange:was];
  if (@available(iOS 17.0, *)) return;
  UITraitCollection *now = self.traitCollection;
  if (dark_explicit < 0 && (!was || now.userInterfaceStyle != was.userInterfaceStyle))
    [self applyDark:initial_dark(now)];
  if (!was || now.userInterfaceStyle != was.userInterfaceStyle || now.displayScale != was.displayScale ||
      now.displayGamut != was.displayGamut) {
    ios_sync_gamut(now);
    [the_view requestFrame];
  }
  if (self.isViewLoaded &&
      (!was || now.horizontalSizeClass != was.horizontalSizeClass || now.verticalSizeClass != was.verticalSizeClass))
    [self saySizeClasses];
}
#pragma clang diagnostic pop
// The window's size classes as its traits have them, said to the app as they change (packages/hostapi/src/system.pion
// `size_class`): what its layout is chosen by (regular both ways on an opened iPhone Duo, compact in width upright on a
// phone or beside another app). iOS splits a window's width in two where Android splits it in three: regular is said
// as Android's medium while the window is narrower than where Android's expanded starts (840 points: an iPad upright,
// beside another app), its expanded from there (an iPad on its side), so a window as wide is laid out alike on both.
- (void)saySizeClasses {
  UITraitCollection *t = self.traitCollection;
  UIUserInterfaceSizeClass w = t.horizontalSizeClass, h = t.verticalSizeClass;
  CGFloat across = self.view.bounds.size.width;
  if (w == UIUserInterfaceSizeClassUnspecified || h == UIUserInterfaceSizeClassUnspecified || across <= 0) return;
  NSString *wide = w != UIUserInterfaceSizeClassRegular ? @"compact" : across < 840 ? @"medium" : @"expanded";
  NSString *high = h == UIUserInterfaceSizeClassRegular ? @"regular" : @"compact";
  NSString *said = [NSString stringWithFormat:@"%@ %@", wide, high];
  if ([said isEqualToString:self.saidClasses]) return;
  self.saidClasses = said;
  say_system(@{@"size_class" : @{@"width" : wide, @"height" : high}});
  say([NSString stringWithFormat:@"ios: size classes %@ wide, %@ high", wide, high]);
  [the_view requestFrame];
}
// The hinge and where its fold divides the app's view, said to the app as they change (packages/hostapi/src/system.pion `fold`):
// UIHingeInteraction's status and the view's active division regions (UIView reservedRegionsOfKind:, read as the view is
// laid out and its safe area changes, as UIKit has them read), in the view's points. iOS 27.1 on, built with its SDK;
// before, or with no hinge, nothing is said.
- (void)sayFold {
#ifdef __IPHONE_27_1
  if (@available(iOS 27.1, *)) {
    if (self.hinge < 0 && !self.saidFold) return;
    NSString *hinge = @"none";
    switch (self.hinge) {
      case UIHingeStatusClosed: hinge = @"closed"; break;
      case UIHingeStatusPartiallyOpen: hinge = @"half"; break;
      case UIHingeStatusFullyOpen: hinge = @"open"; break;
      default: break;
    }
    NSMutableArray *divisions = [NSMutableArray array];
    if (the_view) {
      for (UIViewReservedRegion *r in [the_view reservedRegionsOfKind:UIViewReservedRegionKind.divisionRegionKind]) {
        if (!r.active) continue;
        CGRect f = r.frame;
        [divisions addObject:@{@"x" : @(f.origin.x), @"y" : @(f.origin.y), @"w" : @(f.size.width), @"h" : @(f.size.height)}];
      }
    }
    NSDictionary *fold = @{@"hinge" : hinge, @"divisions" : divisions};
    if ([fold isEqual:self.saidFold]) return;
    self.saidFold = fold;
    say_system(@{@"fold" : fold});
    say([NSString stringWithFormat:@"ios: hinge %@, %lu division(s)", hinge, (unsigned long)divisions.count]);
    [the_view requestFrame];
  }
#endif
}
- (void)loadView {
  UIView *root = [UIView new];
  // the chosen theme's ground (start_dark; the status bar's words to match, preferredStatusBarStyle) till the app says
  // its own (mb_host_set_dark), not the light one's under a dark app for its first frames
  self.dark = dark_explicit >= 0 ? (dark_explicit != 0) : start_dark;
  root.backgroundColor = self.dark ? ground_dark : ground_light;
  self.view = root;
  the_view = [[MBView alloc] initWithFrame:CGRectZero];
  the_view.translatesAutoresizingMaskIntoConstraints = NO;
  the_view.opaque = NO;  // the native views under it show through its holes
  UIView *under = mb_views_root(CGRectZero);
  under.translatesAutoresizingMaskIntoConstraints = NO;
  MBTakeTouch *take = [[MBTakeTouch alloc] initWithTarget:nil action:nil];
  // The page keeps an indirect pointer. A Pencil, like a finger, can hand the gesture to the canvas.
  take.allowedTouchTypes = @[ @(UITouchTypeDirect), @(UITouchTypePencil) ];
  take.canvas = the_view;
  take.delegate = take;
  take.cancelsTouchesInView = YES;
  take.delaysTouchesBegan = NO;
  take.delaysTouchesEnded = NO;
  [under addGestureRecognizer:take];
  [root addSubview:back_spot()];
  [root addSubview:under];
  [root addSubview:the_view];
  UILayoutGuide *g = root.safeAreaLayoutGuide;
  NSArray *under_view = @[
    [under.topAnchor constraintEqualToAnchor:the_view.topAnchor],
    [under.bottomAnchor constraintEqualToAnchor:the_view.bottomAnchor],
    [under.leadingAnchor constraintEqualToAnchor:the_view.leadingAnchor],
    [under.trailingAnchor constraintEqualToAnchor:the_view.trailingAnchor],
  ];
  if (edge) {
    // edge to edge, as Android's app is: from the screen's top to its foot and from side to side, under the status bar,
    // the home indicator and what is at a side (an iPhone Duo's outer screen has its status bar down its side, iOS
    // 27.1; a phone on its side its cutout): all said to the app (viewSafeAreaInsetsDidChange), which keeps clear of them.
    [NSLayoutConstraint activateConstraints:[@[
      [the_view.topAnchor constraintEqualToAnchor:root.topAnchor],
      [the_view.bottomAnchor constraintEqualToAnchor:root.bottomAnchor],
      [the_view.leadingAnchor constraintEqualToAnchor:root.leadingAnchor],
      [the_view.trailingAnchor constraintEqualToAnchor:root.trailingAnchor],
    ] arrayByAddingObjectsFromArray:under_view]];
    return;
  }
  // the view ends above the keyboard (keyboardMoved)
  self.bottom = [the_view.bottomAnchor constraintEqualToAnchor:g.bottomAnchor];
  [NSLayoutConstraint activateConstraints:[@[
    [the_view.topAnchor constraintEqualToAnchor:g.topAnchor],
    [the_view.leadingAnchor constraintEqualToAnchor:g.leadingAnchor],
    [the_view.trailingAnchor constraintEqualToAnchor:g.trailingAnchor],
    self.bottom,
  ] arrayByAddingObjectsFromArray:under_view]];
}
// Edge to edge, the bars said to the app as they change (packages/hostapi/src/system.pion `bars`): the safe area's on each side
// (the status bar's over the view's top, or down its side on an iPhone Duo's outer screen; the home indicator's under
// its foot; a cutout at a side).
- (void)sayBars {
  if (!edge) return;
  UIEdgeInsets in = self.view.safeAreaInsets;
  // (where the system's bars are down the side, its navigation bar there too: nothing of it over the view's top but
  // the window's own)
#ifdef __IPHONE_27_1
  if (@available(iOS 27.1, *)) {
    if (self.traitCollection.verticalBarEdge != UIVerticalBarEdgeUnspecified && self.view.window)
      in.top = self.view.window.safeAreaInsets.top;
  }
#endif
  // (the column of the app's places at the trailing edge: no less room there than it takes, nav_right)
  UIEdgeInsets b = UIEdgeInsetsMake(in.top, in.left, in.bottom, MAX(in.right, nav_right()));
  if (self.barsSaid && UIEdgeInsetsEqualToEdgeInsets(b, self.saidBars)) return;
  self.barsSaid = YES;
  self.saidBars = b;
  say_system(@{@"bars" : @{@"top" : @(b.top), @"bottom" : @(b.bottom), @"left" : @(b.left), @"right" : @(b.right)}});
  [the_view requestFrame];
}
- (void)viewSafeAreaInsetsDidChange {
  [super viewSafeAreaInsetsDidChange];
  [self sayBars];
  [self sayFold];
}
- (void)viewDidLayoutSubviews {
  [super viewDidLayoutSubviews];
  [self sayBars];
  [self saySizeClasses];
  [self sayFold];
  // (the screen turned, the page is laid out before the keyboard's place is: that one first, or the app is told its room
  // by where the keyboard was)
  [the_keyboard layoutIfNeeded];
  [self keyboardMoved];
}
// The keyboard is coming or going, or the page's size or safe area changed: its motion drawn frame by frame (MBView's
// tick), or the view's foot moved with it where that ends above it.
- (void)keyboardMoved {
  double over = self.bottom ? ime_over() : 0;
  if (self.bottom && self.bottom.constant != -over) {
    self.bottom.constant = -over;
    [self.view layoutIfNeeded];
  }
  [the_view requestFrame];
}
@end

// The soft keyboard's place: a view as large as the root controller's, behind all that is in it, and in it a mark whose
// top is the keyboard's (the screen's foot while it is down), moved by the keyboard's layout guide: its presentation
// layer is where the keyboard is in each frame of its motion. Not in the app's page: the tabs' controller given its tabs
// anew with the same one chosen (UITabBarController.tabs), the guide of every view in the page it shows is dead (seen on
// iOS 27.0: no size, till the view leaves the window and comes back), and the keyboard came up over what was typed into.
// A view of that controller's own keeps its guide.
@implementation MBKeyboardPlace
- (instancetype)initWithFrame:(CGRect)frame {
  if ((self = [super initWithFrame:frame])) {
    self.autoresizingMask = UIViewAutoresizingFlexibleWidth | UIViewAutoresizingFlexibleHeight;
    self.userInteractionEnabled = NO;
    // (down, it reaches the screen's foot, not the safe area's)
    if (@available(iOS 17.0, *)) self.keyboardLayoutGuide.usesBottomSafeArea = NO;
    // (shown, though nothing to see: a hidden view's moves may not be animated)
    _mark = [UIView new];
    _mark.translatesAutoresizingMaskIntoConstraints = NO;
    [self addSubview:_mark];
    [NSLayoutConstraint activateConstraints:@[
      [_mark.topAnchor constraintEqualToAnchor:self.keyboardLayoutGuide.topAnchor],
      [_mark.leadingAnchor constraintEqualToAnchor:self.leadingAnchor],
      [_mark.widthAnchor constraintEqualToConstant:1],
      [_mark.heightAnchor constraintEqualToConstant:1],
    ]];
  }
  return self;
}
// (its mark moved, in the keyboard's own motion: what follows is moved in that; and how high it was sent is kept, for it
// may be sent elsewhere before a frame is drawn)
- (void)layoutSubviews {
  [super layoutSubviews];
  kb_highest = MIN(kb_highest, self.mark.frame.origin.y);
  [the_controller keyboardMoved];
}
@end

// Edge to edge, the soft keyboard's top where it is on the screen now: its mark's presentation (mid-motion, where the
// system has drawn the keyboard in this frame), measured from the window's bottom edge (`foot = 0`, matching Android's
// edge-to-edge `imeBottom` so `frame_h = s.height - ime_over()` lands on the keyboard's top edge across portrait and
// landscape with `frame_h + ime_inset() == s.height`). Outside edge-to-edge mode (`!edge`), the view stops above
// `root.safeAreaInsets.bottom`, so overlap is measured past that bottom safe inset.
// Where the system said the keyboard came to rest while its guide stayed at the foot (kb_said; -1 none): what the app
// is then laid out above, for the guide said nothing (a phone's record, 2026-11-05: up at 358 of 678, the guide and its
// mark at 678, the composer under the keyboard till the app was started again).
static double kb_said_y = -1;

// Physical bottom safe inset used by `mb_ime_frame_covers_foot` (in keyboard show/change/hide notifications) to
// distinguish a docked full software keyboard from a compact hardware-keyboard shortcut bar.
static double kb_safe_foot(MBController *c) {
  UIView *root = c.view;
  if (!root) return 0;
  double foot = root.safeAreaInsets.bottom;
#ifdef __IPHONE_27_1
  if (@available(iOS 27.1, *))
    if (c.traitCollection.verticalBarEdge != UIVerticalBarEdgeUnspecified) foot = 0;
#endif
  return foot;
}

// The soft keyboard's top in the app's page, in points: where it is on the screen in this frame of its motion (`now`),
// or where that takes it.
static double kb_top(BOOL now) {
  UIView *root = the_controller.view;
  CALayer *mark = the_keyboard.mark.layer, *shown = now ? mark.presentationLayer : nil;
  CGPoint at = mark.frame.origin;
  if (shown) at.y = mb_ime_top_pt(shown.frame.origin.y, at.y, ime_moving(), &kb_highest);
  // (the page is out of the window as it goes from one tab to another; it fills it wherever it is)
  return root.window == the_keyboard.window ? [root convertPoint:at fromView:the_keyboard].y : at.y;
}

static double ime_over(void) {
  if (!the_keyboard) return 0;
  UIView *root = the_controller.view;
  return mb_ime_over_pt(edge ? 1 : 0, root.bounds.size.height, root.safeAreaInsets.bottom, kb_top(edge), kb_said_y);
}

static BOOL ime_moving(void) { return the_keyboard.mark.layer.animationKeys.count > 0; }

static void ime_resign_if_idle(void);
// the system's own bars, the app's tabs and actions in them (@hostapi.nav_bar): an iPhone Duo's alone, ios_nav.h
#include "ios_nav.h"

// The app's one window, in the scene the system connects (the UIScene life cycle, which iOS 26 asks every app for:
// the Info.plist's UIApplicationSceneManifest names MBSceneDelegate).
@interface MBSceneDelegate : UIResponder <UIWindowSceneDelegate>
@property(nonatomic, strong) UIWindow *window;
@property(nonatomic, strong) UIWindow *captureShieldWindow;
@end

static MBIosCaptureShieldHub ios_capture_shield_hub = MB_IOS_CAPTURE_SHIELD_HUB_INIT;
static NSHashTable<MBSceneDelegate *> *ios_capture_scenes;
static BOOL ios_capture_shield_reconciling = NO;
static BOOL ios_capture_shield_sync_dirty = NO;
static void ios_capture_shield_sync_all_main(void);

static void ios_capture_scenes_register(MBSceneDelegate *d) {
  if (!ios_capture_scenes) ios_capture_scenes = [NSHashTable weakObjectsHashTable];
  [ios_capture_scenes addObject:d];
}

static void ios_capture_scenes_unregister(MBSceneDelegate *d) {
  [ios_capture_scenes removeObject:d];
}

static UIColor *ios_capture_shield_resolved_color(UITraitCollection *tc) {
  BOOL dark = initial_dark(tc);
  UIColor *bg = dark ? ground_dark : ground_light;
  if (!bg) bg = [UIColor.systemBackgroundColor resolvedColorWithTraitCollection:tc];
  return [bg colorWithAlphaComponent:1.0];
}

static UIColor *ios_capture_shield_dynamic_color(void) {
  return [UIColor colorWithDynamicProvider:^UIColor *(UITraitCollection *tc) {
    return ios_capture_shield_resolved_color(tc);
  }];
}

// Root view controller for the dedicated QA1838 privacy overlay UIWindow.
// Delegates orientation, status-bar, and home-indicator appearance from the
// available underWindow (falling back to primaryWindow) through
// topmostController (the deepest non-dismissing full-window controller) so
// showing/hiding the overlay preserves orientation and system chrome across
// single- and multi-level fullscreen presentations while partial sheets,
// alerts, and share sheets do not override full-window chrome.
@interface MBCaptureShieldViewController : UIViewController
@property(nonatomic, weak) UIWindow *primaryWindow;
@property(nonatomic, weak) UIWindow *underWindow;
@end

@implementation MBCaptureShieldViewController
- (UIWindow *)resolvedUnderWindow {
  UIWindow *shieldWin = self.viewIfLoaded.window;
  UIWindowScene *ws = shieldWin.windowScene ?: self.primaryWindow.windowScene;
  UIWindow *w = self.underWindow;
  if (ws && (!w || w.hidden || !w.isKeyWindow || !w.rootViewController)) {
    for (UIWindow *cand in ws.windows) {
      if (cand != shieldWin && !cand.hidden && cand.isKeyWindow && cand.rootViewController) {
        w = cand;
        self.underWindow = cand;
        break;
      }
    }
  }
  if (!w || w.hidden || !w.rootViewController) w = self.primaryWindow;
  return w;
}
- (UIViewController *)topmostController {
  UIWindow *w = [self resolvedUnderWindow];
  UIViewController *best = w.rootViewController;
  CGRect wb = w.bounds;
  MBIosCaptureShieldRect winRect = { wb.origin.x, wb.origin.y, wb.size.width, wb.size.height };
  for (UIViewController *c = best, *p; (p = c.presentedViewController) != nil; c = p) {
    if (p.isBeingDismissed) break;
    UIView *v = p.viewIfLoaded;
    CGRect pb = v ? [v convertRect:v.bounds toView:nil] : CGRectZero;
    MBIosCaptureShieldRect presRect = { pb.origin.x, pb.origin.y, pb.size.width, pb.size.height };
    if (mb_ios_capture_shield_presented_fills_window(
            0, (v && v.window == w) ? 1 : 0, presRect, winRect)) {
      best = p;
    }
  }
  return best;
}
- (void)loadView {
  UIView *v = [[UIView alloc] initWithFrame:CGRectZero];
  v.opaque = YES;
  v.alpha = 1.0;
  v.userInteractionEnabled = NO;
  v.backgroundColor = ios_capture_shield_dynamic_color();
  self.view = v;
}
- (UIInterfaceOrientationMask)supportedInterfaceOrientations {
  UIViewController *top = self.topmostController;
  return top ? [top supportedInterfaceOrientations] : UIInterfaceOrientationMaskAll;
}
- (UIViewController *)childViewControllerForStatusBarStyle { return self.topmostController; }
- (UIViewController *)childViewControllerForStatusBarHidden { return self.topmostController; }
- (UIViewController *)childViewControllerForHomeIndicatorAutoHidden { return self.topmostController; }
@end

// A link the system opened the app with (an https link of the app's own: a universal link; a URL of its scheme), said
// to the app on the system's channel (`link`), as Android's MainActivity says an ACTION_VIEW's.
static void say_link(NSURL *url) {
  if (!url.absoluteString.length) return;
  say([NSString stringWithFormat:@"ios: opened with a link (%@://%@)", url.scheme, url.host ?: @""]);
  say_system(@{@"link" : url.absoluteString});
}

static void say_activity(NSUserActivity *a) {
  if ([a.activityType isEqualToString:NSUserActivityTypeBrowsingWeb] && a.webpageURL) say_link(a.webpageURL);
}

static void tell_state(void);

static BOOL ios_view_has_first_responder(UIView *v) {
  if (!v || v == the_view) return NO;
  if (v.isFirstResponder) return YES;
  for (UIView *sub in v.subviews) {
    if (ios_view_has_first_responder(sub)) return YES;
  }
  return NO;
}

static BOOL ios_other_subview_focused(void) {
  UIView *root = the_view.superview;
  if (!root) return NO;
  for (UIView *sub in root.subviews) {
    if (sub != the_view && ios_view_has_first_responder(sub)) return YES;
  }
  return NO;
}

// Observe hardware keys in the window even when the canvas has no text responder (e.g. iPad keyboard without IME).
#include "ios_key_physical.h"

// (when a back was last taken that the app is not told of, or hears of at its next frame only: back_taken)
static double back_taken_at;

@interface MBInputWindow : UIWindow
@end
@implementation MBInputWindow
// A menu of the system's (a button's, a bar item's, a bar's own of what it has no room for) takes a back itself, the app
// told nothing: what it was presented in leaves as it shuts, the menu fading over the page yet, and it is presented no
// more. (That takes no touch, where an alert's or a sheet's takes them all: it leaves once the alert is gone, and a back
// from then on is another.)
- (void)willRemoveSubview:(UIView *)subview {
  [super willRemoveSubview:subview];
  UIViewController *up = self.rootViewController.presentedViewController;
  if (up.isBeingDismissed && up.presentationController.containerView == subview && !subview.userInteractionEnabled)
    back_taken_at = mb_now_ms();
}
- (void)sendEvent:(UIEvent *)event {
  if (event.type == UIEventTypePresses) {
    NSSet<UIPress *> *presses = ((UIPressesEvent *)event).allPresses;
    BOOL otherFocused = !the_view.imeActive && ios_other_subview_focused();
    for (UIPress *press in presses)
      if (press.phase == UIPressPhaseBegan) ios_phys_press(press, YES);
    for (UIPress *press in presses) {
      if (!press.key || press.phase != UIPressPhaseBegan || the_view.imeActive || otherFocused) continue;
      if (press.key.keyCode == UIKeyboardHIDUsageKeyboardSpacebar) {
        mb_host_outside(MB_OUTSIDE_SPACE, 0, 1);
      }
      int32_t code = ios_key_up_code(press.key);
      if (code) {
        UIKeyModifierFlags m = press.key.modifierFlags;
        int mods = ((m & UIKeyModifierShift) ? 1 : 0) | ((m & UIKeyModifierControl) ? 2 : 0) |
                   ((m & UIKeyModifierAlternate) ? 4 : 0) | ((m & UIKeyModifierCommand) ? 8 : 0);
        ios_held_record(press.key.keyCode, code);
        mb_cb.key(0, code, mods);
      }
    }
    [super sendEvent:event];
    for (UIPress *press in presses) {
      if (!press.key) continue;
      if (press.phase == UIPressPhaseEnded || press.phase == UIPressPhaseCancelled) {
        ios_phys_press(press, NO);
        if (press.key.keyCode == UIKeyboardHIDUsageKeyboardSpacebar) {
          mb_host_outside(MB_OUTSIDE_SPACE, 0, 0);
        }
        int32_t code = ios_held_take(press.key.keyCode);
        if (code) {
          int mods = 0;
          if (press.phase == UIPressPhaseEnded) {
            UIKeyModifierFlags m = press.key.modifierFlags;
            mods = ((m & UIKeyModifierShift) ? 1 : 0) | ((m & UIKeyModifierControl) ? 2 : 0) |
                   ((m & UIKeyModifierAlternate) ? 4 : 0) | ((m & UIKeyModifierCommand) ? 8 : 0);
          }
          mb_host_outside(MB_OUTSIDE_KEY_UP, code, mods);
        }
      }
    }
    return;
  }
  [super sendEvent:event];
}

- (void)resignKeyWindow {
  mb_host_outside(MB_OUTSIDE_SPACE, 0, 0);
  ios_held_release_all();
  [super resignKeyWindow];
}
@end

@implementation MBSceneDelegate {
  MBIosCaptureShieldState _captureShieldState;
}
- (void)refreshCaptureShieldUnderWindow {
  UIWindow *shieldWin = self.captureShieldWindow;
  UIWindow *primary = self.window;
  UIWindowScene *ws = primary.windowScene;
  if (!shieldWin || !ws) return;
  if (![shieldWin.rootViewController isKindOfClass:MBCaptureShieldViewController.class]) return;
  MBCaptureShieldViewController *vc = (MBCaptureShieldViewController *)shieldWin.rootViewController;
  vc.primaryWindow = primary;
  UIWindow *under = nil;
  for (UIWindow *w in ws.windows) {
    if (w != shieldWin && !w.hidden && w.isKeyWindow && w.rootViewController) {
      under = w;
      break;
    }
  }
  if (under) {
    BOOL changed = (vc.underWindow != under);
    vc.underWindow = under;
    if (changed && !shieldWin.hidden) {
      [vc setNeedsStatusBarAppearanceUpdate];
      [vc setNeedsUpdateOfHomeIndicatorAutoHidden];
      [vc setNeedsUpdateOfSupportedInterfaceOrientations];
    }
  } else if (shieldWin.hidden) {
    vc.underWindow = nil;
  }
}
- (void)ensureCaptureShieldOnTop {
  UIWindow *shieldWin = self.captureShieldWindow;
  if (!shieldWin) return;
  [self refreshCaptureShieldUnderWindow];
  UIColor *dyn = ios_capture_shield_dynamic_color();
  // Level UIWindowLevelAlert + 1000 (3000) sits above ordinary app scene windows
  // (does not promise coverage over higher custom-level windows such as 5000, or
  // UIRemoteKeyboardWindow at 10000001 when swiping directly into the App Switcher).
  shieldWin.windowLevel = UIWindowLevelAlert + 1000.0;
  shieldWin.opaque = YES;
  shieldWin.alpha = 1.0;
  shieldWin.userInteractionEnabled = NO;
  shieldWin.backgroundColor = dyn;
  if (shieldWin.rootViewController.isViewLoaded) {
    shieldWin.rootViewController.view.opaque = YES;
    shieldWin.rootViewController.view.alpha = 1.0;
    shieldWin.rootViewController.view.backgroundColor = dyn;
  }
  if (shieldWin.hidden) shieldWin.hidden = NO;
  [shieldWin layoutIfNeeded];
}
- (void)teardownCaptureShieldWindow {
  UIWindow *oldWin = self.captureShieldWindow;
  if (!oldWin) return;
  // Detach before hidden = YES so synchronous UIWindowDidBecomeHiddenNotification
  // observers re-entering capture-shield APIs never reuse or get cleared by oldWin.
  self.captureShieldWindow = nil;
  if ([oldWin.rootViewController isKindOfClass:MBCaptureShieldViewController.class]) {
    ((MBCaptureShieldViewController *)oldWin.rootViewController).underWindow = nil;
  }
  oldWin.hidden = YES;
  oldWin.rootViewController = nil;
}
- (void)applyCaptureShieldAction:(MBIosCaptureShieldAction)act {
  if (act == MB_IOS_SHIELD_SHOW) {
    UIWindow *primary = self.window;
    UIWindowScene *ws = primary.windowScene;
    if (!primary || !ws) {
      _captureShieldState.shown = 0;
      return;
    }
    UIWindow *shieldWin = self.captureShieldWindow;
    if (!shieldWin) {
      shieldWin = [[UIWindow alloc] initWithWindowScene:ws];
      MBCaptureShieldViewController *vc = [MBCaptureShieldViewController new];
      vc.primaryWindow = primary;
      shieldWin.rootViewController = vc;
      self.captureShieldWindow = shieldWin;
    }
    // Always refresh underWindow before showing (covers both creation and reuse).
    [self refreshCaptureShieldUnderWindow];
    // Never call makeKeyAndVisible: preserve keyWindow and first responder.
    [self ensureCaptureShieldOnTop];
  } else if (act == MB_IOS_SHIELD_HIDE) {
    [self teardownCaptureShieldWindow];
  }
}
- (void)applyCaptureShieldActionWithRebuild:(MBIosCaptureShieldAction)act {
  if (act == MB_IOS_SHIELD_NONE && _captureShieldState.shown && !self.captureShieldWindow) {
    act = MB_IOS_SHIELD_SHOW;
  }
  [self applyCaptureShieldAction:act];
  if (act == MB_IOS_SHIELD_NONE && _captureShieldState.shown) [self ensureCaptureShieldOnTop];
}
- (void)runCaptureShieldLifecycleAction:(MBIosCaptureShieldAction)act {
  if (ios_capture_shield_reconciling) {
    ios_capture_shield_sync_dirty = YES;
    [self applyCaptureShieldActionWithRebuild:act];
    return;
  }
  ios_capture_shield_reconciling = YES;
  ios_capture_shield_sync_dirty = NO;
  [self applyCaptureShieldActionWithRebuild:act];
  ios_capture_shield_reconciling = NO;
  if (ios_capture_shield_sync_dirty) {
    ios_capture_shield_sync_all_main();
  }
}
- (void)applyCaptureShieldDesired:(int32_t)desired {
  MBIosCaptureShieldAction act = mb_ios_capture_shield_set_desired(&_captureShieldState, desired);
  [self applyCaptureShieldActionWithRebuild:act];
}
- (void)scene:(UIScene *)scene willConnectToSession:(UISceneSession *)session options:(UISceneConnectionOptions *)opts {
  if (![scene isKindOfClass:UIWindowScene.class]) return;
  self.window = [[MBInputWindow alloc] initWithWindowScene:(UIWindowScene *)scene];
  // (the scene's traits: the controller made next is in no window yet as its view is loaded; round its view as it is
  // laid out, the same ground)
  start_dark = initial_dark(((UIWindowScene *)scene).traitCollection);
  self.window.backgroundColor = start_dark ? ground_dark : ground_light;
  the_controller = [MBController new];
  // (in the system's tabs, none until the app hands it some: nav_bar)
  if (@available(iOS 18.0, *)) {
    the_root = [MBTabs new];
  } else {
    the_root = the_controller;
  }
  self.window.rootViewController = the_root;
  the_keyboard = [[MBKeyboardPlace alloc] initWithFrame:the_root.view.bounds];
  [the_root.view insertSubview:the_keyboard atIndex:0];
  [self.window makeKeyAndVisible];
  ios_capture_scenes_register(self);
  int32_t desired = mb_ios_capture_shield_hub_load_desired(&ios_capture_shield_hub);
  int32_t is_active = scene.activationState == UISceneActivationStateForegroundActive ? 1 : 0;
  [self runCaptureShieldLifecycleAction:mb_ios_capture_shield_connect(&_captureShieldState, is_active, desired)];
  [the_view requestFrame];
  for (UIOpenURLContext *u in opts.URLContexts) say_link(u.URL);
  for (NSUserActivity *a in opts.userActivities) say_activity(a);
  // (a runner waits on these lines: the app up, then its first frame drawn)
  say(@"ios: launched");
}
- (void)scene:(UIScene *)scene openURLContexts:(NSSet<UIOpenURLContext *> *)contexts {
  for (UIOpenURLContext *u in contexts) say_link(u.URL);
}
- (void)scene:(UIScene *)scene continueUserActivity:(NSUserActivity *)a {
  say_activity(a);
}
- (void)sceneWillResignActive:(UIScene *)scene {
  (void)scene;
  int32_t desired = mb_ios_capture_shield_hub_load_desired(&ios_capture_shield_hub);
  MBIosCaptureShieldAction act = mb_ios_capture_shield_resign_active(&_captureShieldState, desired);
  [self runCaptureShieldLifecycleAction:act];
}
- (void)sceneDidEnterBackground:(UIScene *)scene {
  (void)scene;
  int32_t desired = mb_ios_capture_shield_hub_load_desired(&ios_capture_shield_hub);
  MBIosCaptureShieldAction act = mb_ios_capture_shield_enter_background(&_captureShieldState, desired);
  [self runCaptureShieldLifecycleAction:act];
  mb_ios_drive_away();
  link_stop(the_view.link);
  mb_render_background();
  tell_state();
}
- (void)sceneWillEnterForeground:(UIScene *)scene {
  (void)scene;
  [the_view requestFrame];
  dispatch_async(dispatch_get_main_queue(), ^{ tell_state(); });
}
- (void)sceneDidBecomeActive:(UIScene *)scene {
  (void)scene;
  int32_t desired = mb_ios_capture_shield_hub_load_desired(&ios_capture_shield_hub);
  [self runCaptureShieldLifecycleAction:mb_ios_capture_shield_become_active(&_captureShieldState, desired)];
  mb_render_foreground();
  tell_state();
  if (the_view.wantFrame) [the_view requestFrame];
}
- (void)sceneDidDisconnect:(UIScene *)scene {
  (void)scene;
  [self runCaptureShieldLifecycleAction:mb_ios_capture_shield_disconnect(&_captureShieldState)];
  [self teardownCaptureShieldWindow];
  ios_capture_scenes_unregister(self);
}
@end

static void ios_capture_shield_sync_all_main(void) {
  if (ios_capture_shield_reconciling) {
    ios_capture_shield_sync_dirty = YES;
    return;
  }
  ios_capture_shield_reconciling = YES;
  do {
    ios_capture_shield_sync_dirty = NO;
    int32_t desired = mb_ios_capture_shield_hub_take_main_desired(&ios_capture_shield_hub);
    if (ios_capture_scenes) {
      for (MBSceneDelegate *d in ios_capture_scenes.allObjects) {
        [d applyCaptureShieldDesired:desired];
        if (ios_capture_shield_sync_dirty) break;
      }
    }
  } while (ios_capture_shield_sync_dirty);
  ios_capture_shield_reconciling = NO;
}

static void ios_capture_shield_refresh_all_main(void) {
  if (!ios_capture_scenes) return;
  for (MBSceneDelegate *d in ios_capture_scenes.allObjects) {
    [d ensureCaptureShieldOnTop];
    [d.captureShieldWindow.rootViewController setNeedsStatusBarAppearanceUpdate];
  }
}

@interface MBAppDelegate : UIResponder <UIApplicationDelegate>
@end

// (below) the system's notifications, the default network, the app's time off the screen, the keyboard put away by
// the person: watched from the start
static void notice_start(void);
static void push_got(NSData *token);
static void network_start(void);
static void watch_shown(void);
static void watch_pasteboard(void);
static void watch_keyboard(void);

double mb_host_cpu_ms(void);
double mb_host_mem_bytes(void);

// What an unnamed thread is: a dispatch pool's worker at the time it was asked ("gcd": it works for a queue, whose
// label is not read, a queue let go as it is read being a crash), else "?".
static NSString *thread_queue(thread_identifier_info_data_t *id) { return id->dispatch_qaddr ? @"gcd" : @"?"; }

// The shell's threads' share of a CPU at the last ask, in percent: the threads its app names in its Info.plist
// (InvarShellThread: the host app's shell thread, tokio's, the network's), none where it names none.
static double shell_share;
static NSString *shell_thread(void) {
  static NSString *name;
  static dispatch_once_t once;
  dispatch_once(&once, ^{
    id v = invar_info(NSBundle.mainBundle.infoDictionary, @"InvarShellThread");
    name = [v isKindOfClass:NSString.class] && [v length] ? v : nil;
  });
  return name;
}

// The threads that took most of a CPU since it was last asked (each thread's own time, by its name: the core's engine,
// the decoder, the network, the UI's), as ` name=N% …` (the 8 busiest, those of half a percent at least): where the
// process's share goes while nothing is drawn. Asked by heat_tick only (main thread).
static NSString *probe_threads(double span_ms) {
  static NSMutableDictionary<NSNumber *, NSNumber *> *was;
  if (!was) was = [NSMutableDictionary dictionary];
  NSMutableDictionary<NSNumber *, NSNumber *> *now = [NSMutableDictionary dictionary];
  NSMutableDictionary<NSString *, NSNumber *> *by = [NSMutableDictionary dictionary];
  thread_act_array_t threads;
  mach_msg_type_number_t n = 0;
  if (task_threads(mach_task_self(), &threads, &n) != KERN_SUCCESS) return @"";
  for (mach_msg_type_number_t i = 0; i < n; i++) {
    thread_identifier_info_data_t id;
    mach_msg_type_number_t idn = THREAD_IDENTIFIER_INFO_COUNT;
    thread_basic_info_data_t info;
    mach_msg_type_number_t cnt = THREAD_BASIC_INFO_COUNT;
    if (thread_info(threads[i], THREAD_IDENTIFIER_INFO, (thread_info_t)&id, &idn) == KERN_SUCCESS &&
        thread_info(threads[i], THREAD_BASIC_INFO, (thread_info_t)&info, &cnt) == KERN_SUCCESS) {
      double ms = info.user_time.seconds * 1000.0 + info.user_time.microseconds / 1000.0 +
                  info.system_time.seconds * 1000.0 + info.system_time.microseconds / 1000.0;
      NSNumber *key = @(id.thread_id);
      now[key] = @(ms);
      double d = ms - (was[key] ? was[key].doubleValue : ms);
      char name[64] = "";
      pthread_t pt = pthread_from_mach_thread_np(threads[i]);
      if (pt) pthread_getname_np(pt, name, sizeof name);
      NSString *label = name[0] ? @(name) : (pt == pthread_self() ? @"main" : thread_queue(&id));
      by[label] = @(by[label].doubleValue + d);
    }
    mach_port_deallocate(mach_task_self(), threads[i]);
  }
  vm_deallocate(mach_task_self(), (vm_address_t)threads, n * sizeof(thread_act_t));
  was = now;
  shell_share = shell_thread() ? by[shell_thread()].doubleValue * 100.0 / MAX(1, span_ms) : 0;
  NSArray<NSString *> *top = [by keysSortedByValueUsingComparator:^(NSNumber *a, NSNumber *b) { return [b compare:a]; }];
  NSMutableString *line = [NSMutableString string];
  for (NSUInteger i = 0; i < MIN(top.count, (NSUInteger)8); i++) {
    double pct = by[top[i]].doubleValue * 100.0 / MAX(1, span_ms);
    if (pct < 0.5) break;
    [line appendFormat:@" %@=%.0f%%", [top[i] stringByReplacingOccurrencesOfString:@" " withString:@"_"], pct];
  }
  return line;
}

// ── the performance record (@hostapi.perf_state) ──────────────────────────────────────────────────────────────────
// Kept while the person has it on (Settings › 关于 › 性能记录; remembered in the app's defaults, this device's alone):
// every 5 s a line each of the process's share of a CPU with the thermal state and memory, its busiest threads, what
// the core's shell did of remote screens (mb_core_tap_line); the app's frames' summary as it draws (app.pion's probe,
// @hostapi.perf_line), the present's (apple_render.m); the app going to the back and coming to the front, the thermal
// state changing, a station's screen looked at or not (the screen view). Each line led by the wall time, appended to
// Documents/perf/perf-YYYYMMDD.log (a day's file; past 5 MB, perf-YYYYMMDD-2.log, …), the 3 newest files kept. Nothing
// leaves the device. Off, nothing runs: no timer, no file touched.

static NSString *const perf_key = @"MBUIPerfRecord";
static const unsigned long long perf_file_most = 5ull << 20;
static const NSUInteger perf_files_kept = 3;
// on (1) or off: written on the main thread, read on any
static volatile int perf_on_now;
// the file written, its bytes, and every file's (-1 not counted yet): perf_q's
static dispatch_queue_t perf_q;
static NSString *perf_file;
static NSString *perf_ident;
static unsigned long long perf_file_bytes;
static volatile double perf_total = -1;

static NSString *perf_dir(void) {
  NSString *docs = NSSearchPathForDirectoriesInDomains(NSDocumentDirectory, NSUserDomainMask, YES).firstObject;
  return [docs stringByAppendingPathComponent:@"perf"];
}

static dispatch_queue_t perf_queue(void) {
  static dispatch_once_t once;
  dispatch_once(&once, ^{ perf_q = dispatch_queue_create("invar perf", DISPATCH_QUEUE_SERIAL); });
  return perf_q;
}

// The record's files, newest first (perf_q).
static NSArray<NSURL *> *perf_files(void) {
  NSArray<NSURL *> *all = [NSFileManager.defaultManager contentsOfDirectoryAtURL:[NSURL fileURLWithPath:perf_dir()]
                                                  includingPropertiesForKeys:@[ NSURLContentModificationDateKey, NSURLFileSizeKey ]
                                                                     options:NSDirectoryEnumerationSkipsHiddenFiles
                                                                       error:nil];
  NSMutableArray<NSURL *> *logs = [NSMutableArray array];
  for (NSURL *u in all)
    if ([u.lastPathComponent hasPrefix:@"perf-"] && [u.pathExtension isEqualToString:@"log"]) [logs addObject:u];
  [logs sortUsingComparator:^NSComparisonResult(NSURL *x, NSURL *y) {
    NSDate *dx = nil, *dy = nil;
    [x getResourceValue:&dx forKey:NSURLContentModificationDateKey error:nil];
    [y getResourceValue:&dy forKey:NSURLContentModificationDateKey error:nil];
    return [dy ?: NSDate.distantPast compare:dx ?: NSDate.distantPast];
  }];
  return logs;
}

// Every file's bytes counted again (perf_q).
static void perf_count(void) {
  double total = 0;
  for (NSURL *u in perf_files()) {
    NSNumber *size = nil;
    [u getResourceValue:&size forKey:NSURLFileSizeKey error:nil];
    total += size.doubleValue;
  }
  perf_total = total;
}

// The file today's lines go to: today's, or past its 5 MB the next of the day; the files beyond the newest 3 removed
// as another is begun (perf_q).
static void perf_pick(const char *day) {
  NSString *dir = perf_dir();
  NSFileManager *fm = NSFileManager.defaultManager;
  [fm createDirectoryAtPath:dir withIntermediateDirectories:YES attributes:nil error:nil];
  NSString *path = nil;
  unsigned long long bytes = 0;
  for (int k = 1; k < 1000; k++) {
    path = [dir stringByAppendingPathComponent:k == 1 ? [NSString stringWithFormat:@"perf-%s.log", day]
                                                      : [NSString stringWithFormat:@"perf-%s-%d.log", day, k]];
    bytes = [[fm attributesOfItemAtPath:path error:nil] fileSize];
    if (bytes < perf_file_most) break;
  }
  BOOL rotated = (perf_file != nil);
  BOOL fresh = ![fm fileExistsAtPath:path];
  perf_file = path;
  perf_file_bytes = bytes;
  if (fresh) {
    [fm createFileAtPath:path contents:nil attributes:nil];
    if (rotated && perf_ident) {
      struct timeval tv;
      gettimeofday(&tv, NULL);
      struct tm tm;
      localtime_r(&tv.tv_sec, &tm);
      char at[40];
      strftime(at, sizeof at, "%Y-%m-%d %H:%M:%S", &tm);
      NSString *hdr = [NSString stringWithFormat:@"%s.%03d perf: continued %@ thermal=%ld lowpower=%d\n", at,
                       (int)(tv.tv_usec / 1000), perf_ident, (long)NSProcessInfo.processInfo.thermalState,
                       NSProcessInfo.processInfo.lowPowerModeEnabled ? 1 : 0];
      const char *hbytes = hdr.UTF8String;
      FILE *hf = fopen(path.fileSystemRepresentation, "a");
      if (hf) {
        size_t hn = strlen(hbytes);
        fwrite(hbytes, 1, hn, hf);
        fclose(hf);
        perf_file_bytes = hn;
      }
    }
    NSArray<NSURL *> *files = perf_files();
    for (NSUInteger i = perf_files_kept; i < files.count; i++)
      if (![files[i].path isEqualToString:path]) [fm removeItemAtURL:files[i] error:nil];
  }
  perf_count();
}

// What was written told to the app (hostcall.pion's outside_perf), on the main thread, the writes gathered: one told
// for all of them written before it is delivered, the app reading how much is written then (perf_q). Its mark let go
// before it is told, waiting on nothing: a write after that tells again.
static atomic_int perf_telling;
static void perf_written(void) {
  if (atomic_exchange(&perf_telling, 1)) return;
  dispatch_async(dispatch_get_main_queue(), ^{
    atomic_store(&perf_telling, 0);
    mb_host_outside(MB_OUTSIDE_PERF, 0, 1);
  });
}

// A line into the record while it is kept, the wall time before it (any thread; written on perf_q).
void mb_perf_note(const char *text) {
  if (!perf_on_now || !text) return;
  struct timeval tv;
  gettimeofday(&tv, NULL);
  struct tm tm;
  localtime_r(&tv.tv_sec, &tm);
  char at[40], day[16];
  strftime(at, sizeof at, "%Y-%m-%d %H:%M:%S", &tm);
  strftime(day, sizeof day, "%Y%m%d", &tm);
  // (the text as UTF-8, as every line is made: %s would read it in the system's encoding, the core's Chinese garbled)
  NSString *line = [NSString stringWithFormat:@"%s.%03d %@\n", at, (int)(tv.tv_usec / 1000), [NSString stringWithUTF8String:text] ?: @"?"];
  NSString *today = @(day);
  dispatch_async(perf_queue(), ^{
    NSString *name = perf_file.lastPathComponent;
    if (!perf_file || ![name hasPrefix:[NSString stringWithFormat:@"perf-%@", today]] || perf_file_bytes >= perf_file_most)
      perf_pick(today.UTF8String);
    const char *bytes = line.UTF8String;
    FILE *f = fopen(perf_file.fileSystemRepresentation, "a");
    if (!f) return;
    size_t n = strlen(bytes);
    fwrite(bytes, 1, n, f);
    fclose(f);
    perf_file_bytes += n;
    perf_total = (perf_total < 0 ? 0 : perf_total) + n;
    perf_written();
  });
}

int mb_perf_on(void) { return perf_on_now; }

// What the core's shell did of remote screens (apple_core.mm's, where the app has the core; none in an app without).
__attribute__((weak)) int mb_core_tap_line(int who, char *out, size_t n) {
  (void)who, (void)out, (void)n;
  return 0;
}

// What the core's thread spent its time on (apple_core.mm's, where the app has the core).
__attribute__((weak)) int mb_core_perf_line(double span_ms, char *out, size_t n) {
  (void)span_ms, (void)out, (void)n;
  return 0;
}

// ── the shell's stacks while it keeps a CPU busy ─────────────────────────────────────────────────────────────────
// Where the shell's threads keep SHELL_HOT% of a CPU or more over two ticks running (10 s), what each of them runs is
// sampled into the record (off a queue of its own, SHELL_SAMPLES times one after another each tick, for at most
// SHELL_TICKS ticks of one such stretch: a minute): a `shell stacks:` line with the app's binary (its UUID, for the build's
// symbols), then a `shell stack:` line per thread and sample, its frames innermost first, each `+0x…` (an offset in
// the app's binary: `atos -o <the build's binary> -l 0x100000000` on 0x100000000 plus it) or `<image>:<symbol>+N`.
// Each thread is suspended only while its registers and frame chain are read (no allocation then: what it holds might
// be what an allocation waits for), resumed before anything is said.
#define SHELL_HOT 80.0
#define SHELL_SAMPLES 3
#define SHELL_TICKS 12
#define SHELL_FRAMES 48
#define SHELL_THREADS 8

static int shell_hot_ticks;

// The app's binary's UUID, as `dwarfdump --uuid` says it.
static NSString *binary_uuid(void) {
  const struct mach_header_64 *h = (const struct mach_header_64 *)_dyld_get_image_header(0);
  const struct load_command *lc = (const struct load_command *)(h + 1);
  for (uint32_t i = 0; i < h->ncmds; i++) {
    if (lc->cmd == LC_UUID) return [[NSUUID alloc] initWithUUIDBytes:((const struct uuid_command *)lc)->uuid].UUIDString;
    lc = (const struct load_command *)((const char *)lc + lc->cmdsize);
  }
  return @"?";
}

// One frame as the record says it (after the thread is resumed: dladdr takes dyld's lock).
static void frame_said(uintptr_t pc, char *out, size_t n) {
  Dl_info info;
  uintptr_t base = (uintptr_t)_dyld_get_image_header(0);
  if (!dladdr((const void *)pc, &info) || !info.dli_fbase) {
    snprintf(out, n, " ?0x%lx", (unsigned long)pc);
  } else if ((uintptr_t)info.dli_fbase == base) {
    snprintf(out, n, " +0x%lx", (unsigned long)(pc - base));
  } else {
    const char *image = strrchr(info.dli_fname, '/');
    snprintf(out, n, " %s:%s+%lu", image ? image + 1 : info.dli_fname, info.dli_sname ?: "?",
             (unsigned long)(pc - (uintptr_t)(info.dli_saddr ?: info.dli_fbase)));
  }
}

// The frames of each of the shell's threads now, said into the record.
static void shell_sample(int sample) {
#if defined(__arm64__)
  thread_act_array_t threads;
  mach_msg_type_number_t n = 0;
  if (task_threads(mach_task_self(), &threads, &n) != KERN_SUCCESS) return;
  uintptr_t frames[SHELL_THREADS][SHELL_FRAMES];
  int depth[SHELL_THREADS], found = 0;
  uint64_t ids[SHELL_THREADS];
  thread_act_t self = mach_thread_self();
  for (mach_msg_type_number_t i = 0; i < n; i++) {
    char name[64] = "";
    pthread_t pt = threads[i] == self ? NULL : pthread_from_mach_thread_np(threads[i]);
    if (pt) pthread_getname_np(pt, name, sizeof name);
    if (found < SHELL_THREADS && shell_thread() && strcmp(name, shell_thread().UTF8String) == 0 &&
        thread_suspend(threads[i]) == KERN_SUCCESS) {
      arm_thread_state64_t st;
      mach_msg_type_number_t cnt = ARM_THREAD_STATE64_COUNT;
      int d = 0;
      if (thread_get_state(threads[i], ARM_THREAD_STATE64, (thread_state_t)&st, &cnt) == KERN_SUCCESS) {
        frames[found][d++] = (uintptr_t)arm_thread_state64_get_pc(st);
        frames[found][d++] = (uintptr_t)arm_thread_state64_get_lr(st);
        uintptr_t fp = (uintptr_t)arm_thread_state64_get_fp(st);
        // each frame record: the caller's fp, then the return address; read with vm_read_overwrite (a bad one fails)
        while (fp && (fp & 7) == 0 && d < SHELL_FRAMES) {
          uintptr_t rec[2];
          vm_size_t got = 0;
          if (vm_read_overwrite(mach_task_self(), fp, sizeof rec, (vm_address_t)rec, &got) != KERN_SUCCESS || got != sizeof rec) break;
          if (!rec[1]) break;
          frames[found][d++] = rec[1] & 0x0000000fffffffffULL;
          if (rec[0] <= fp) break;
          fp = rec[0];
        }
      }
      thread_resume(threads[i]);
      thread_identifier_info_data_t id = {0};
      mach_msg_type_number_t idn = THREAD_IDENTIFIER_INFO_COUNT;
      thread_info(threads[i], THREAD_IDENTIFIER_INFO, (thread_info_t)&id, &idn);
      depth[found] = d;
      ids[found] = id.thread_id;
      found++;
    }
  }
  mach_port_deallocate(mach_task_self(), self);
  for (int t = 0; t < found; t++) {
    char line[4096];
    int at = snprintf(line, sizeof line, "shell stack: #%d thread %llu", sample, (unsigned long long)ids[t]);
    for (int f = 0; f < depth[t] && at < (int)sizeof line - 1; f++) {
      char one[160];
      frame_said(frames[t][f], one, sizeof one);
      at += snprintf(line + at, sizeof line - at, "%s", one);
    }
    mb_perf_note(line);
  }
  for (mach_msg_type_number_t i = 0; i < n; i++) mach_port_deallocate(mach_task_self(), threads[i]);
  vm_deallocate(mach_task_self(), (vm_address_t)threads, n * sizeof(thread_act_t));
#else
  (void)sample;
#endif
}

// At each tick of the record: the shell's stacks sampled where it has kept a CPU busy since the tick before as well.
static void shell_watch(void) {
  shell_hot_ticks = shell_share >= SHELL_HOT ? shell_hot_ticks + 1 : 0;
  if (shell_hot_ticks < 2 || shell_hot_ticks > SHELL_TICKS + 1) return;
  if (shell_hot_ticks == 2)
    mb_perf_note([NSString stringWithFormat:@"shell stacks: shell=%.0f%% for 10s, binary %@", shell_share, binary_uuid()].UTF8String);
  static dispatch_queue_t q;
  if (!q) q = dispatch_queue_create("invar.shell-stacks", DISPATCH_QUEUE_SERIAL);
  int first = (shell_hot_ticks - 2) * SHELL_SAMPLES;
  dispatch_async(q, ^{
    for (int k = 0; k < SHELL_SAMPLES; k++) shell_sample(first + k);
  });
}

// The battery as the record says it: charging, full, unplugged (its level) or unknown.
static NSString *battery_said(void) {
  UIDevice *d = UIDevice.currentDevice;
  const char *state = "unknown";
  switch (d.batteryState) {
    case UIDeviceBatteryStateCharging: state = "charging"; break;
    case UIDeviceBatteryStateFull: state = "full"; break;
    case UIDeviceBatteryStateUnplugged: state = "unplugged"; break;
    default: break;
  }
  return [NSString stringWithFormat:@"battery=%s/%.0f%%", state, d.batteryLevel < 0 ? -1.0 : d.batteryLevel * 100.0];
}

// Every 5 s while INVAR_PROBE=1 (on the log) or the record is kept (into it), frames or none (the app's probe says
// its only as it draws: what the core does while nothing is drawn shows here).
static NSTimer *heat_timer;
static BOOL heat_probe;
static double heat_cpu, heat_at;

typedef struct {
  BOOL valid;
  double user_ms, sys_ms;
  BOOL has_pi, has_v2;
  uint64_t idle_wkups, intr_wkups, tbin1, tbin2;
  uint64_t gpu_ns;
#if defined(__arm__) || defined(__arm64__)
  uint64_t energy_nj;
#endif
} heat_power_snap;
static heat_power_snap heat_power_prev;
static uint64_t heat_gpu_us_prev;

static heat_power_snap heat_power_read(void) {
  heat_power_snap s = {0};
  struct rusage u;
  if (getrusage(RUSAGE_SELF, &u) == 0) {
    s.valid = YES;
    s.user_ms = u.ru_utime.tv_sec * 1000.0 + u.ru_utime.tv_usec / 1000.0;
    s.sys_ms = u.ru_stime.tv_sec * 1000.0 + u.ru_stime.tv_usec / 1000.0;
  }
  task_power_info_v2_data_t pi2 = {0};
  mach_msg_type_number_t cnt2 = TASK_POWER_INFO_V2_COUNT;
  if (task_info(mach_task_self(), TASK_POWER_INFO_V2, (task_info_t)&pi2, &cnt2) == KERN_SUCCESS) {
    s.valid = YES;
    s.has_pi = YES;
    s.has_v2 = YES;
    s.idle_wkups = pi2.cpu_energy.task_platform_idle_wakeups;
    s.intr_wkups = pi2.cpu_energy.task_interrupt_wakeups;
    s.tbin1 = pi2.cpu_energy.task_timer_wakeups_bin_1;
    s.tbin2 = pi2.cpu_energy.task_timer_wakeups_bin_2;
    s.gpu_ns = pi2.gpu_energy.task_gpu_utilisation;
#if defined(__arm__) || defined(__arm64__)
    s.energy_nj = pi2.task_energy;
#endif
  } else {
    task_power_info_data_t pi1 = {0};
    mach_msg_type_number_t cnt1 = TASK_POWER_INFO_COUNT;
    if (task_info(mach_task_self(), TASK_POWER_INFO, (task_info_t)&pi1, &cnt1) == KERN_SUCCESS) {
      s.valid = YES;
      s.has_pi = YES;
      s.idle_wkups = pi1.task_platform_idle_wakeups;
      s.intr_wkups = pi1.task_interrupt_wakeups;
      s.tbin1 = pi1.task_timer_wakeups_bin_1;
      s.tbin2 = pi1.task_timer_wakeups_bin_2;
    }
  }
  return s;
}

static uint64_t heat_u64_delta(uint64_t cur, uint64_t prev) { return cur >= prev ? cur - prev : 0; }

static void heat_tick(void) {
  double cpu = mb_host_cpu_ms(), at = mb_now_ms(), span = MAX(1, at - heat_at);
  double share = (cpu - heat_cpu) * 100.0 / span;
  long thermal = (long)NSProcessInfo.processInfo.thermalState;
  NSString *threads = probe_threads(span);
  heat_power_snap pprev = heat_power_prev;
  heat_power_snap pcur = heat_power_read();
  heat_power_prev = pcur;
  uint64_t gprev = heat_gpu_us_prev;
  uint64_t gcur = mb_host_gpu_total_us();
  heat_gpu_us_prev = gcur;
  heat_cpu = cpu;
  heat_at = at;
  if (heat_probe) {
    fprintf(stderr, "PROBE ios: cpu=%.0f%% thermal=%ld\n", share, thermal);
    fprintf(stderr, "PROBE ios threads:%s\n", threads.UTF8String);
  }
  if (perf_on_now) {
    char line[1024];
    snprintf(line, sizeof line, "ios: cpu=%.0f%% thermal=%ld mem=%.0fMB %s lowpower=%d", share, thermal,
             mb_host_mem_bytes() / 1048576.0, battery_said().UTF8String, NSProcessInfo.processInfo.lowPowerModeEnabled ? 1 : 0);
    mb_perf_note(line);
    mb_perf_note([@"threads:" stringByAppendingString:threads].UTF8String);
    if (pcur.valid && pprev.valid) {
      double upct = MAX(0.0, (pcur.user_ms - pprev.user_ms) * 100.0 / span);
      double spct = MAX(0.0, (pcur.sys_ms - pprev.sys_ms) * 100.0 / span);
      int pos = snprintf(line, sizeof line, "power: user=%.0f%% sys=%.0f%%", upct, spct);
      if (pcur.has_pi && pprev.has_pi && pos > 0 && (size_t)pos < sizeof line) {
        pos += snprintf(line + pos, sizeof line - pos, " wkups=%llu/%llu timers=%llu/%llu",
                        (unsigned long long)heat_u64_delta(pcur.idle_wkups, pprev.idle_wkups),
                        (unsigned long long)heat_u64_delta(pcur.intr_wkups, pprev.intr_wkups),
                        (unsigned long long)heat_u64_delta(pcur.tbin1, pprev.tbin1),
                        (unsigned long long)heat_u64_delta(pcur.tbin2, pprev.tbin2));
      }
      if (pcur.has_v2 && pprev.has_v2 && pos > 0 && (size_t)pos < sizeof line) {
        double gpu_ms = heat_u64_delta(pcur.gpu_ns, pprev.gpu_ns) / 1e6;
        if (gpu_ms >= 0.05) pos += snprintf(line + pos, sizeof line - pos, " gpu=%.1fms", gpu_ms);
#if defined(__arm__) || defined(__arm64__)
        double energy_mj = heat_u64_delta(pcur.energy_nj, pprev.energy_nj) / 1e6;
        if (energy_mj >= 0.05 && pos > 0 && (size_t)pos < sizeof line)
          pos += snprintf(line + pos, sizeof line - pos, " energy=%.1fmJ", energy_mj);
#endif
      }
      double mtl_gpu_ms = heat_u64_delta(gcur, gprev) / 1000.0;
      if (mtl_gpu_ms >= 0.05 && pos > 0 && (size_t)pos < sizeof line)
        pos += snprintf(line + pos, sizeof line - pos, " mtl_gpu=%.1fms", mtl_gpu_ms);
      mb_perf_note(line);
    }
    char core[900];
    if (mb_core_perf_line(span, core, sizeof core) > 0) {
      snprintf(line, sizeof line, "core js: %s", core);
      mb_perf_note(line);
    }
    if (mb_core_tap_line(1, core, sizeof core) > 0) {
      snprintf(line, sizeof line, "shell: %s", core);
      mb_perf_note(line);
    }
    shell_watch();
  }
}

// The 5 s ticks running while either asks for them, and not otherwise (main thread).
static void heat_timer_set(void) {
  BOOL want = heat_probe || perf_on_now;
  if (want && !heat_timer) {
    heat_cpu = mb_host_cpu_ms();
    heat_at = mb_now_ms();
    heat_power_prev = heat_power_read();
    heat_gpu_us_prev = mb_host_gpu_total_us();
    probe_threads(1);
    if (perf_on_now) {
      char core[900];
      mb_core_tap_line(1, core, sizeof core);
      mb_core_perf_line(1, core, sizeof core);
    }
    heat_timer = [NSTimer scheduledTimerWithTimeInterval:5 repeats:YES block:^(NSTimer *t) { heat_tick(); }];
  } else if (!want && heat_timer) {
    [heat_timer invalidate];
    heat_timer = nil;
  }
}

// The record kept from now on (as the app starts with it on, or as it is turned on): its first line says what device,
// system and build.
static void perf_begin(NSString *why) {
  perf_on_now = 1;
  UIDevice *d = UIDevice.currentDevice;
  d.batteryMonitoringEnabled = YES;
  struct utsname u;
  uname(&u);
  NSDictionary *info = NSBundle.mainBundle.infoDictionary;
  perf_ident = [NSString stringWithFormat:@"device=%s %@ %@ app=%@ (%@)", u.machine, d.systemName, d.systemVersion,
                info[@"CFBundleShortVersionString"], info[@"CFBundleVersion"]];
  mb_perf_note([NSString stringWithFormat:@"perf: on (%@) %@ thermal=%ld lowpower=%d %@", why, perf_ident,
                                          (long)NSProcessInfo.processInfo.thermalState,
                                          NSProcessInfo.processInfo.lowPowerModeEnabled ? 1 : 0, battery_said()]
                   .UTF8String);
  heat_timer_set();
}

// Whether the record is kept (@hostapi.perf_state): 1 on, 0 off.
int32_t mb_host_perf_state(void) { return perf_on_now ? 1 : 0; }

// The record kept from now on, or no longer (@hostapi.set_perf), remembered for the next launch.
void mb_host_set_perf(int32_t on) {
  if ((on != 0) == (perf_on_now != 0)) return;
  [NSUserDefaults.standardUserDefaults setBool:on != 0 forKey:perf_key];
  if (on) {
    perf_begin(@"turned on");
  } else {
    mb_perf_note("perf: off");
    perf_on_now = 0;
    UIDevice.currentDevice.batteryMonitoringEnabled = NO;
    heat_timer_set();
  }
}

// A line of the app's into the record (@hostapi.perf_line).
void mb_host_perf_line(moonbit_string_t line) {
  if (perf_on_now) mb_perf_note(mb_ns_from_string(line).UTF8String);
}

// Where the record's files are, as the Files app and Xcode show the app's container (@hostapi.perf_where).
moonbit_string_t mb_host_perf_where(void) { return mb_string_from_ns(@"Documents/perf"); }

// Its folder shown (@hostapi.perf_open): shared through the share sheet here instead.
int32_t mb_host_perf_open(int32_t go) { (void)go; return 0; }

// A file shown in its folder (@hostapi.reveal_file): no file manager the app can point into here.
int32_t mb_host_reveal_file(moonbit_string_t s, int32_t go) { (void)s; (void)go; return 0; }

// The record's files' bytes (@hostapi.perf_size): counted once, then as lines are written.
double mb_host_perf_size(void) {
  if (perf_total < 0) dispatch_sync(perf_queue(), ^{
      if (perf_total < 0) perf_count();
    });
  return perf_total;
}

// The record's files as one, the oldest first (@hostapi.perf_read): read on its queue, between its writes.
moonbit_bytes_t mb_host_perf_read(void) {
  NSMutableData *all = [NSMutableData data];
  dispatch_sync(perf_queue(), ^{
    for (NSURL *u in perf_files().reverseObjectEnumerator) {
      NSData *d = [NSData dataWithContentsOfURL:u];
      if (d) [all appendData:d];
    }
  });
  moonbit_bytes_t out = moonbit_make_bytes((int32_t)all.length, 0);
  memcpy(out, all.bytes, all.length);
  return out;
}

// How warm the device is said to be (ProcessInfo's thermal state: 0 nominal, 1 fair, 2 serious, 3 critical), on the
// log (and into the record) as it changes; with INVAR_PROBE=1 also the process's share of a CPU every 5 s (heat_tick).
// The record started if it was on as the app last ran.
static void watch_heat(void) {
  say([NSString stringWithFormat:@"ios: thermal state %ld", (long)NSProcessInfo.processInfo.thermalState]);
  [NSNotificationCenter.defaultCenter addObserverForName:NSProcessInfoThermalStateDidChangeNotification object:nil
                                                   queue:NSOperationQueue.mainQueue
                                              usingBlock:^(NSNotification *n) {
                                                long t = (long)NSProcessInfo.processInfo.thermalState;
                                                say([NSString stringWithFormat:@"ios: thermal state %ld", t]);
                                                char line[64];
                                                snprintf(line, sizeof line, "thermal: %ld", t);
                                                mb_perf_note(line);
                                              }];
  [NSNotificationCenter.defaultCenter addObserverForName:NSProcessInfoPowerStateDidChangeNotification object:nil
                                                   queue:NSOperationQueue.mainQueue
                                              usingBlock:^(NSNotification *n) {
                                                mb_perf_note(NSProcessInfo.processInfo.lowPowerModeEnabled ? "lowpower: on" : "lowpower: off");
                                                if (the_view) {
                                                  double top = (double)ios_screen_effective_max_hz(the_view.window.windowScene.screen);
                                                  if (top > 0) mb_ios_wake_display(&wk, top, 0);
                                                  // (told again where Low Power Mode changed: link_rate)
                                                  link_rate(the_view.link);
                                                }
                                              }];
  [NSNotificationCenter.defaultCenter addObserverForName:UIDeviceBatteryStateDidChangeNotification object:nil
                                                   queue:NSOperationQueue.mainQueue
                                              usingBlock:^(NSNotification *n) {
                                                if (perf_on_now) mb_perf_note([@"power: " stringByAppendingString:battery_said()].UTF8String);
                                              }];
  const char *probe = invar_getenv("INVAR_PROBE");
  heat_probe = probe && probe[0] == '1';
  if ([NSUserDefaults.standardUserDefaults boolForKey:perf_key])
    perf_begin(@"launch");
  else
    heat_timer_set();
}

// Background push prefetch hook implemented by an embedding app's core (weak no-op when absent), reached through
// mb_core_pushed_info's weak default (ios_push_hook.h) unless the app overrides that one.
// `away`: ms since backgrounding or the previous push wake, -1 when never foregrounded. `finish` runs once on main.
__attribute__((weak)) void mb_core_pushed(NSString *workspace, NSString *station, NSString *session, NSString *seq, double away,
                                          void (^finish)(BOOL brought)) {
  (void)workspace, (void)station, (void)session, (void)seq, (void)away;
  finish(NO);
}

static uint64_t hidden_at;
static uint64_t push_woke_at;
// A background launch can skip DidEnterBackground. Keep it separate so pushes still see -1 before the first hide.
static uint64_t background_launch_at;

@implementation MBAppDelegate
- (BOOL)application:(UIApplication *)app didFinishLaunchingWithOptions:(NSDictionary *)opts {
  if (app.applicationState == UIApplicationStateBackground)
    background_launch_at = clock_gettime_nsec_np(CLOCK_MONOTONIC);
  watch_heat();
  notice_start();
  network_start();
  watch_shown();
  watch_pasteboard();
  watch_keyboard();
  return YES;
}
// The device's APNs token (asked for as notice_start starts), each time the system gives it: a new one replaces it.
- (void)application:(UIApplication *)app didRegisterForRemoteNotificationsWithDeviceToken:(NSData *)token {
  push_got(token);
}
- (void)application:(UIApplication *)app didFailToRegisterForRemoteNotificationsWithError:(NSError *)e {
  say([NSString stringWithFormat:@"push: no token: %@", e.localizedDescription]);
}
// Background remote notification prefetch: let the app core fetch the referenced item before a user tap opens it.
- (void)application:(UIApplication *)app
    didReceiveRemoteNotification:(NSDictionary *)info
          fetchCompletionHandler:(void (^)(UIBackgroundFetchResult))done {
  NSString *(^text)(NSString *) = ^NSString *(NSString *key) {
    return [info[key] isKindOfClass:NSString.class] ? info[key] : nil;
  };
  NSString *workspace = text(@"workspace"), *station = text(@"station"), *session = text(@"session");
  if (app.applicationState != UIApplicationStateBackground || ![text(@"type") isEqualToString:@"notice"] || !workspace.length ||
      !station.length || !session.length) {
    done(UIBackgroundFetchResultNoData);
    return;
  }
  uint64_t now = clock_gettime_nsec_np(CLOCK_MONOTONIC);
  double away = hidden_at ? (now - MAX(hidden_at, push_woke_at)) / 1e6 : -1;
  if (!hidden_at && !background_launch_at) background_launch_at = now;
  push_woke_at = now;
  mb_core_pushed_info(info, away, ^(BOOL brought) {
    done(brought ? UIBackgroundFetchResultNewData : UIBackgroundFetchResultFailed);
  });
}
- (UISceneConfiguration *)application:(UIApplication *)app
    configurationForConnectingSceneSession:(UISceneSession *)session
                                   options:(UISceneConnectionOptions *)opts {
  UISceneConfiguration *c = [[UISceneConfiguration alloc] initWithName:@"Default" sessionRole:session.role];
  c.delegateClass = MBSceneDelegate.class;
  return c;
}
@end

// ---------------------------------------------------------------------------
// Scripted runs (INVAR_SCRIPT=ime), as on macOS; snapshots go to INVAR_SHOT_DIR
// or the app's tmp directory.

static void shot(const char *name) {
  const char *dir = invar_getenv("INVAR_SHOT_DIR");
  NSString *d = dir ? @(dir) : NSTemporaryDirectory();
  NSString *p = [d stringByAppendingPathComponent:[NSString stringWithFormat:@"%s.png", name]];
  int ok = mb_render_snapshot(p.UTF8String);
  say([NSString stringWithFormat:@"SHOT %@ %s", p, ok ? "ok" : "failed"]);
}

static void run_script_step(int step) {
  MBView *v = the_view;
  CGSize s = v.bounds.size;
  if (strcmp(script, "ime") == 0) {
    switch (step) {
      case 20: shot("01-start"); break;
      case 21:
        mb_cb.pointer(0, 0, 100, s.height - 30, 0);
        mb_cb.pointer(0, 2, 100, s.height - 30, 0);
        break;
      case 60: [v setMarkedText:@"ni'hao" selectedRange:NSMakeRange(6, 0)]; break;
      case 80: shot("02-composing"); break;
      // the keyboard commits a candidate by inserting it over the composition
      case 81: [v insertText:@"你好"]; break;
      case 82: [v setMarkedText:@"shi'jie" selectedRange:NSMakeRange(7, 0)]; break;
      case 83: [v insertText:@"世界，MoonBit 👋"]; break;
      case 100: shot("03-typed"); break;
      case 101: [v insertText:@"\n"]; break;
      case 160: shot("04-sent"); break;
      case 161:  // focus again so the system keyboard shows for the screenshot
        mb_cb.pointer(0, 0, 100, s.height - 30, 0);
        mb_cb.pointer(0, 2, 100, s.height - 30, 0);
        break;
      default: break;
    }
    [v requestFrame];
  } else if (strcmp(script, "shot") == 0) {
    if (step == 30) shot("main");
    [v requestFrame];
  }
}

// ---------------------------------------------------------------------------
// The host API the app calls

void mb_host_run(moonbit_string_t title, mb_frame_fn frame, mb_pointer_fn pointer,
                 mb_wheel_fn wheel, mb_key_fn key, mb_text_fn text) {
  mb_cb = (mb_callbacks){frame, pointer, wheel, key, text};
  script = invar_getenv("INVAR_SCRIPT");
  read_info();
  @autoreleasepool {
    char *argv[] = {"invar", NULL};
    UIApplicationMain(1, argv, nil, NSStringFromClass([MBAppDelegate class]));
  }
}

double mb_host_now(void) { return mb_now_ms(); }

// The time of day (host_native.pion's wall_ms).
double mb_host_wall_ms(void) { return [[NSDate date] timeIntervalSince1970] * 1000.0; }

// how far local time is ahead of UTC then, in minutes (@hostapi.utc_offset_min)
int32_t mb_host_utc_offset_min(double at_ms) {
  return (int32_t)([[NSTimeZone localTimeZone] secondsFromGMTForDate:[NSDate dateWithTimeIntervalSince1970:at_ms / 1000.0]] / 60);
}

double mb_host_event_time(void) { return event_time; }
int32_t mb_host_event_stylus(double *out, int32_t len) { return mb_stylus_read(event_pen, out, len); }

// What a pointer's event came from (@hostapi.event_finger): an iPad's pointer's a mouse's (0), a finger's not said
// (-1, the system's hand): gesture_send.
int32_t mb_host_event_finger(void) { return event_by; }

double mb_host_frame_late(void) { return frame_late; }

int32_t mb_host_platform(void) { return 1; }

void mb_host_request_frame(void) { [the_view requestFrame]; }
void mb_host_outside_frame(void) { mb_host_request_frame(); }
void mb_host_outside_frame_in(int32_t wid) { (void)wid, mb_host_request_frame(); }

static atomic_int wake_now_pending;
void mb_host_wake_now(void) {
  if (atomic_exchange_explicit(&wake_now_pending, 1, memory_order_acq_rel)) return;
  dispatch_async(dispatch_get_main_queue(), ^{
    atomic_store_explicit(&wake_now_pending, 0, memory_order_release);
    mb_host_request_frame();
  });
}

// A message posted from outside the frames (post.h), on whatever thread: its frame asked for on the main thread.
// (who is told what the host did: set as the app starts, below)
static _Atomic(mb_outside_fn) outside_cb;
// Asked once till it is told (post_woken: set as it is asked, cleared on the main thread before what was posted is
// taken, so a post after the take finds it clear and asks again), as Linux's (linux_app.c posting): a burst of posts
// from a core's thread, each the first since a frame took the last, queues one block, not one each.
static atomic_int post_woken;
static void mb_post_wake(void) {
  if (atomic_exchange_explicit(&post_woken, 1, memory_order_acq_rel)) return;
  // the app told what came (ui's messages_between): it takes what changes only signals now, and asks for a frame only
  // where something is left for one
  dispatch_async(dispatch_get_main_queue(), ^{
    atomic_store_explicit(&post_woken, 0, memory_order_release);
    mb_outside_fn cb = atomic_load_explicit(&outside_cb, memory_order_acquire);
    if (cb) cb(MB_OUTSIDE_POSTED, 0, 0);
    else mb_host_request_frame();
  });
}

// `ms` after the frame being built's time (the app's clock: the display's targets), else after now: the frame for that
// time drawn (tick), the link woken a little before it (two display frames: its first tick after waking is for the
// frame after the next) and drawing nothing until then. The earliest asked kept; inside a frame the timer is armed as
// the frame ends (drawFor), when it is known whether the frame is paced.
void mb_host_wake_after(double ms) {
  double now = mb_now_ms();
  int r = mb_ios_wake_ask(&wk, now, ms);
  if (r & MB_IOS_ASK_ARMED) wake_timer_sync();
  // (a wake before a paced cycle's next: the display's rate again at once, its first frame at or past the wake drawn;
  // the paced link left running stopped where the timer ahead of the wake is still to come, nothing asked or settling)
  if (r & MB_IOS_ASK_UNPACED) {
    MBView *v = the_view;
    if (wk.timer_at > now + 1.0 && !v.wantFrame && !mb_render_adaptive_settling_of(0)) link_stop(v.link);
    else link_rate(v.link);
  }
}

// The wake's timer, one for the run, set again wherever wk's arming changes (never a block queued per arming: one
// for each paced frame would come for nothing a paced step after it, the frame's wake met by the link already).
static dispatch_source_t wake_timer;
static uint64_t wake_timer_seq;
// (the timer set for wk.timer_at, or stopped)
static void wake_timer_set(void) {
  wake_timer_seq = wk.timer_seq;
  double left = wk.timer_at - mb_now_ms();
  dispatch_source_set_timer(wake_timer,
                            wk.timer_at < 0 ? DISPATCH_TIME_FOREVER
                                            : dispatch_time(DISPATCH_TIME_NOW, (int64_t)(MAX(left, 0.0) * 1e6)),
                            DISPATCH_TIME_FOREVER, 0);
}
static void wake_timer_sync(void) {
  if (!wake_timer) {
    wake_timer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, dispatch_get_main_queue());
    dispatch_source_set_event_handler(wake_timer, ^{
      int f = mb_ios_wake_fired(&wk, mb_now_ms());
      // (come before its time, a fire of an arming since moved later already on its way: set again for its own)
      if (f == MB_IOS_FIRE_AGAIN) {
        wake_timer_set();
        return;
      }
      wake_timer_seq = wk.timer_seq;
      if (f != MB_IOS_FIRE_WAKE) return;
      if (app_in_background()) {
        // (the app away: the wake let go of, a frame asked for as it comes back, never a link run for it)
        mb_ios_wake_drop(&wk);
        wake_timer_seq = wk.timer_seq;
        the_view.wantFrame = YES;
        the_view.link.paused = YES;
      } else {
        the_view.link.paused = NO;
      }
    });
    dispatch_source_set_timer(wake_timer, DISPATCH_TIME_FOREVER, DISPATCH_TIME_FOREVER, 0);
    dispatch_resume(wake_timer);
  } else if (wake_timer_seq == wk.timer_seq) {
    return;
  }
  wake_timer_set();
}

// A frame for what moves on by the clock that needs only `hz` frames a second (@hostapi.frames_paced, said in the
// frame): not drawn at the next tick but at the display's frame a whole number of its frames on, as near `hz` as they
// come (40 on a 60 Hz display: every second, 30), the link told the rate and left running to tick at it (the ticks
// between drawing nothing); anything asking for a frame before then (requestFrame) has the next tick and every one
// again. Counted in the display's fastest frames, not the link's now (at a rate told, its frames are that rate's).
// The next tick's, as any frame asked for, in a scripted run (its frames are its steps') and where the frame asks for
// it besides (the soft keyboard moving: drawFor). Paced only for the frame that says it (ios_wake.h).
void mb_host_frames_paced(double hz) {
  // (the screen the view's scene is on; none yet: 0, a frame at the next tick)
  double top = (double)ios_screen_effective_max_hz(the_view.window.windowScene.screen);
  if (!mb_ios_wake_pace(&wk, mb_now_ms(), top, hz, !script && !the_view.wantFrame)) mb_host_request_frame();
}

// (the frame as the app gave it, its groups' headers drawn out by the renderer as it takes it: groups.h; the app drawing,
// the frames it handed over ended, its clear kept for those it hands over next)
void mb_host_present(float *buf, int32_t count, double r, double g, double b) {
  mb_render_drive_stop();
  present_rgb[0] = r;
  present_rgb[1] = g;
  present_rgb[2] = b;
  int presented = mb_render_present_frame(buf, count, r, g, b, 0, mb_spin_tx_dirty(0));
  mb_spin_on_present(0, presented);
  mb_views_on_present(0, presented);
}

// It draws a slide's frames alone (@hostapi.ways_here): not in a scripted run, whose frames are its steps.
int32_t mb_host_ways_here(void) { return script ? 0 : 1; }

void mb_host_group_way(int32_t id, const double *way, int32_t n) { mb_render_drive_way(id, way, n); }

// The frames till `until` the host's (@hostapi.self_drive), from `inst` (the frame just presented as the app drew it):
// the link kept running at the display's rate for them, though the app asks for none. Not taken (nothing to move, no
// memory for it, away): the app asked for its next frame at once, as if it had asked itself (it asks none once it
// hands its frames over), never left asleep mid-slide.
void mb_host_self_drive(double until, const float *inst, int32_t n) {
  MBView *v = the_view;
  if (!v || app_in_background() || !mb_render_drive_start(until, inst, n)) {
    mb_render_drive_stop();
    if (v) mb_host_request_frame();
    return;
  }
  link_rate(v.link);
  v.link.paused = NO;
}

// Gone to the background: the host's frames ended, the app's next frame asked for (drawn as it comes back).
void mb_ios_drive_away(void) {
  if (!mb_render_drive_on()) return;
  mb_render_drive_stop();
  the_view.wantFrame = YES;
}

// How many frames it drew alone (tests: ios_edit_menu_app.m).
int64_t mb_ios_drive_frames(void) { return mb_render_drive_frames(); }

// Spinners turned by the compositor (apple_spin.h): over the one view's layer, on the main thread (else none: the app
// draws them). Not in a scripted or driven run, nor one taking shots (what it reads back is the renderer's alone), nor
// where INVAR_SPIN_LAYERS=0.
int32_t mb_host_spin_layers_able(void) {
  static int off = -1;
  if (off < 0) {
    const char *e = invar_getenv("INVAR_SPIN_LAYERS");
    off = (e && e[0] == '0') || invar_getenv("INVAR_SCRIPT") || invar_getenv("INVAR_DRIVE") || invar_getenv("INVAR_DRIVE_B64") ||
                  invar_getenv("INVAR_SHOT_DIR") || invar_getenv("INVAR_RECORD")
              ? 1
              : 0;
  }
  return !off && [NSThread isMainThread] && the_view.layer ? 1 : 0;
}

void mb_host_spin_layers_begin(void) {
  if ([NSThread isMainThread]) mb_spin_begin(mb_spin_set(0, nil));
}

int32_t mb_host_spin_layers_put(int32_t key, int64_t hash, const double *geo, int32_t clockwise, const float *inst,
                                int32_t count) {
  if (![NSThread isMainThread] || !the_view.layer) return 0;
  int gamut_p3 = mb_host_surface_gamut() ? 1 : 0;
  // Match the Metal layer's colorspace: Display P3 when active, else sRGB.
  CGColorSpaceRef cs = CGColorSpaceCreateWithName(gamut_p3 ? kCGColorSpaceDisplayP3 : kCGColorSpaceSRGB);
  int32_t ok = mb_spin_put(mb_spin_set(0, the_view.layer), key, hash, geo, clockwise, inst, count, cs, gamut_p3);
  CGColorSpaceRelease(cs);
  return ok;
}

void mb_host_spin_layers_end(void) {
  if ([NSThread isMainThread]) mb_spin_end(mb_spin_set(0, nil));
}

static void ime_resign_if_idle(void) { mb_ime_resign_if_idle(the_view); }

void mb_host_ime_let_go(void) { mb_ime_let_go(the_view); }
void mb_host_ime_field_session(int32_t session) { mb_ime_field_session(the_view, session); }

void mb_host_set_ime(int32_t active, double x, double y, double w, double h, moonbit_string_t text,
                     int32_t a, int32_t b) {
  mb_ime_set(the_view, active != 0, CGRectMake(x, y, w, h), mb_ns_from_string(text), a, b);
}

// The system's floating edit menu over a field's words (@hostapi.text_menu, as Android's ActionMode.TYPE_FLOATING):
// over the rectangle given, offering what `can` says (MBView's canPerformAction), put away when not shown.
// (an iPad's menu bar asks canPerformAction:, which the floating menu's `can` answers)
void mb_host_edit_can(int32_t can) { (void)can; }
void mb_host_selected_text(moonbit_string_t text) { (void)text; }

void mb_host_text_menu(int32_t shown, double x, double y, double w, double h, int32_t can) {
  MBView *v = the_view;
  menu_can = can;
  if (!shown) {
    if (v.menuShown) [v.editMenu dismissMenu];
    v.menuShown = NO;
    return;
  }
  v.menuRect = CGRectMake(x, y, MAX(w, 1), MAX(h, 1));
  if (v.menuShown) {
    [v.editMenu updateVisibleMenuPositionAnimated:NO];
    return;
  }
  v.menuShown = YES;
  UIEditMenuConfiguration *c = [UIEditMenuConfiguration configurationWithIdentifier:nil
                                                                        sourcePoint:CGPointMake(x + w / 2, y)];
  [v.editMenu presentEditMenuWithConfiguration:c];
}

// The words of the app's own items of that menu, a line each (@hostapi.text_menu_own), offered where its `can` says 64.
void mb_host_text_menu_own(moonbit_string_t words) {
  NSString *s = mb_ns_from_string(words) ?: @"";
  menu_own = s.length == 0 ? @[] : [s componentsSeparatedByString:@"\n"];
}

static int mb_host_has_outside(void);

static int32_t ios_clipboard_enqueue_async(MBIosPasteboardWrite *w, int32_t req_id) {
  if (!w || req_id <= 0 || !mb_host_has_outside()) return 0;
  return [mb_ios_pasteboard_shared() enqueue:w reqId:req_id] ? 2 : 0;
}

// Words on the clipboard, and whether they were accepted for writing (@hostapi.clipboard_set_then): fire-and-forget
// entry points queue onto the serial background pasteboard queue (never blocking the main thread on pasteboardd /
// Universal Clipboard XPC); `*_result_async` returns 2 and resolves via MB_OUTSIDE_CLIP_WRITE after the actual write.
int32_t mb_host_clipboard_set_result(moonbit_string_t s) {
  NSString *ns = s ? mb_ns_from_string(s) : nil;
  return [mb_ios_pasteboard_shared() enqueue:mb_ios_pasteboard_write_string(ns) reqId:0];
}

int32_t mb_host_clipboard_set_result_async(moonbit_string_t s, int32_t req_id) {
  NSString *ns = s ? mb_ns_from_string(s) : nil;
  return ios_clipboard_enqueue_async(mb_ios_pasteboard_write_string(ns), req_id);
}

void mb_host_clipboard_set(moonbit_string_t s) { (void)mb_host_clipboard_set_result(s); }

// Words on the clipboard with their HTML (@hostapi.clipboard_set_html / clipboard_set_html_then):
// one atomic pasteboard item with plain text and/or public.html queued on the serial pasteboard queue.
int32_t mb_host_clipboard_set_html_result(moonbit_string_t text, moonbit_string_t html) {
  NSString *ns_text = text ? mb_ns_from_string(text) : nil;
  NSString *ns_html = html ? mb_ns_from_string(html) : nil;
  return [mb_ios_pasteboard_shared() enqueue:mb_ios_pasteboard_write_html(ns_text, ns_html) reqId:0];
}

int32_t mb_host_clipboard_set_html_result_async(moonbit_string_t text, moonbit_string_t html, int32_t req_id) {
  NSString *ns_text = text ? mb_ns_from_string(text) : nil;
  NSString *ns_html = html ? mb_ns_from_string(html) : nil;
  return ios_clipboard_enqueue_async(mb_ios_pasteboard_write_html(ns_text, ns_html), req_id);
}

void mb_host_clipboard_set_html(moonbit_string_t text, moonbit_string_t html) {
  (void)mb_host_clipboard_set_html_result(text, html);
}

int32_t mb_host_clipboard_files_supported(void) { return 0; }
int64_t mb_host_clipboard_gen(void) { return -1; }

// A picture on the clipboard (@hostapi.clipboard_set_image / clipboard_set_image_then): validates frame-0 decode
// synchronously (ImageIO + UIImage on iOS), then writes the prepared UIImage on the serial pasteboard queue.
int32_t mb_host_clipboard_image_result(moonbit_bytes_t data) {
  size_t len = data ? (size_t)Moonbit_array_length(data) : 0;
  if (!len) return 0;
  NSData *raw = [NSData dataWithBytes:data length:len];
  return [mb_ios_pasteboard_shared() enqueue:mb_ios_pasteboard_write_image(raw) reqId:0];
}

int32_t mb_host_clipboard_image_result_async(moonbit_bytes_t data, int32_t req_id) {
  size_t len = data ? (size_t)Moonbit_array_length(data) : 0;
  if (!len) return 0;
  NSData *raw = [NSData dataWithBytes:data length:len];
  return ios_clipboard_enqueue_async(mb_ios_pasteboard_write_image(raw), req_id);
}

void mb_host_clipboard_image(moonbit_bytes_t data) { (void)mb_host_clipboard_image_result(data); }

// A secret on the clipboard (@hostapi.clipboard_set_secret / clipboard_set_secret_then, as Android's sensitive clip
// cleared later): kept to this device (not handed to the person's other devices' universal clipboard), and gone from
// it `clear_ms` later. Queued on the serial pasteboard queue; expiration is computed at enqueue time and skipped on
// the worker if already expired before writing.
int32_t mb_host_clipboard_secret_result(moonbit_string_t s, double clear_ms) {
  NSString *ns = s ? mb_ns_from_string(s) : nil;
  MBIosPasteboardWrite *w = mb_ios_pasteboard_write_secret(
      ns, clear_ms, UTTypeUTF8PlainText.identifier, UIPasteboardOptionLocalOnly, UIPasteboardOptionExpirationDate);
  return [mb_ios_pasteboard_shared() enqueue:w reqId:0];
}

int32_t mb_host_clipboard_secret_result_async(moonbit_string_t s, double clear_ms, int32_t req_id) {
  NSString *ns = s ? mb_ns_from_string(s) : nil;
  MBIosPasteboardWrite *w = mb_ios_pasteboard_write_secret(
      ns, clear_ms, UTTypeUTF8PlainText.identifier, UIPasteboardOptionLocalOnly, UIPasteboardOptionExpirationDate);
  return ios_clipboard_enqueue_async(w, req_id);
}

void mb_host_clipboard_secret(moonbit_string_t s, double clear_ms) {
  (void)mb_host_clipboard_secret_result(s, clear_ms);
}

// The secret copied taken off (@hostapi.clipboard_secret_off): the system has, at its expiration date.
void mb_host_clipboard_secret_off(void) {}


// The app's log: the system's (os_log, `log stream`) and stderr as it is (unbuffered: `simctl launch --stderr`, which a
// scripted run reads line by line as the app goes: iOS scripted e2e runner).
static void say(NSString *s) {
  const char *c = s.UTF8String ?: "";
  os_log(OS_LOG_DEFAULT, "%{public}s", c);
  fprintf(stderr, "%s\n", c);
}

void mb_host_log(moonbit_string_t s) {
  @autoreleasepool {
    say(mb_ns_from_string(s));
  }
}

// The app over another app done (@hostapi.over_done): it never is here.
void mb_host_over_done(int32_t open_app) {}

static __weak SFSafariViewController *g_open_tab = nil;
static MBIosOpenTabState g_open_tab_state;
static _Atomic uint64_t g_open_tab_atomic_gen = 0;
static NSURL *g_pending_reopen_url = nil;
static char kMBChildDismissObserverKey;

static inline void sync_open_tab_atomic_gen(void) {
  atomic_store_explicit(&g_open_tab_atomic_gen, mb_ios_open_tab_latest_gen(&g_open_tab_state), memory_order_release);
}

static void finish_open_tab_dismissed(uint64_t gen);
static void dismiss_open_tab(SFSafariViewController *tab, uint64_t gen);
static void retry_blocked_open_tab(SFSafariViewController *tab, uint64_t gen);
static void watch_open_tab_dismiss_transition(SFSafariViewController *controller, uint64_t gen);

@interface MBChildDismissObserver : NSObject <UIAdaptivePresentationControllerDelegate>
@property(nonatomic, weak) id<UIAdaptivePresentationControllerDelegate> origDelegate;
@property(nonatomic, weak) SFSafariViewController *tab;
@property(nonatomic) uint64_t gen;
@end

@implementation MBChildDismissObserver
- (BOOL)respondsToSelector:(SEL)aSelector {
  return [super respondsToSelector:aSelector] || [self.origDelegate respondsToSelector:aSelector];
}

- (id)forwardingTargetForSelector:(SEL)aSelector {
  id<UIAdaptivePresentationControllerDelegate> orig = self.origDelegate;
  return [orig respondsToSelector:aSelector] ? orig : [super forwardingTargetForSelector:aSelector];
}

- (void)presentationControllerDidDismiss:(UIPresentationController *)presentationController {
  id<UIAdaptivePresentationControllerDelegate> orig = self.origDelegate;
  if (presentationController.delegate == self) {
    presentationController.delegate = orig;
  }
  if ([orig respondsToSelector:@selector(presentationControllerDidDismiss:)]) {
    [orig presentationControllerDidDismiss:presentationController];
  }
  SFSafariViewController *tab = self.tab;
  uint64_t gen = self.gen;
  dispatch_async(dispatch_get_main_queue(), ^{
    if (tab && tab == g_open_tab && !tab.presentedViewController) {
      retry_blocked_open_tab(tab, gen);
    }
  });
}
@end

@interface MBOpenTabController : SFSafariViewController
@property(nonatomic) uint64_t mbGen;
@end

@implementation MBOpenTabController
- (void)viewDidAppear:(BOOL)animated {
  [super viewDidAppear:animated];
  if (!self.presentedViewController && self == g_open_tab) {
    retry_blocked_open_tab(self, self.mbGen);
  }
}

- (void)dismissViewControllerAnimated:(BOOL)flag completion:(void (^)(void))completion {
  __weak MBOpenTabController *weakSelf = self;
  [super dismissViewControllerAnimated:flag
                            completion:^{
                              if (completion) completion();
                              MBOpenTabController *strongSelf = weakSelf;
                              if (strongSelf && !strongSelf.presentedViewController && strongSelf == g_open_tab) {
                                retry_blocked_open_tab(strongSelf, strongSelf.mbGen);
                              }
                            }];
}
@end

@interface MBOpenTabDelegate : NSObject <SFSafariViewControllerDelegate>
@property(nonatomic) uint64_t gen;
@end

@implementation MBOpenTabDelegate
- (void)safariViewControllerDidFinish:(SFSafariViewController *)controller {
  if (controller == g_open_tab || g_open_tab_state.active_gen == self.gen) {
    uint64_t gen = self.gen;
    mb_ios_open_tab_begin_dismiss(&g_open_tab_state, gen);
    sync_open_tab_atomic_gen();
    watch_open_tab_dismiss_transition(controller, gen);
  }
}
@end

static MBOpenTabDelegate *g_open_tab_delegate = nil;

static void retry_blocked_open_tab(SFSafariViewController *tab, uint64_t gen) {
  if (!tab || tab.presentedViewController != nil) return;
  MBIosOpenTabAction act = mb_ios_open_tab_retry_blocked(&g_open_tab_state, gen);
  sync_open_tab_atomic_gen();
  if (act == MB_IOS_TAB_ACT_DISMISS) {
    dismiss_open_tab(tab, gen);
  }
}

static void watch_open_tab_dismiss_transition(SFSafariViewController *controller, uint64_t gen) {
  id<UIViewControllerTransitionCoordinator> tc = controller.transitionCoordinator;
  if (tc) {
    [tc animateAlongsideTransition:nil
                        completion:^(id<UIViewControllerTransitionCoordinatorContext> ctx) {
                          if (ctx.isCancelled) {
                            MBIosOpenTabAction act = mb_ios_open_tab_dismiss_cancelled(&g_open_tab_state, gen);
                            sync_open_tab_atomic_gen();
                            if (act == MB_IOS_TAB_ACT_DISMISS) {
                              SFSafariViewController *cur = g_open_tab;
                              if (cur == controller) {
                                dismiss_open_tab(controller, gen);
                              }
                            }
                          } else {
                            finish_open_tab_dismissed(gen);
                          }
                        }];
    return;
  }
  dispatch_async(dispatch_get_main_queue(), ^{
    if (!controller.presentingViewController) {
      finish_open_tab_dismissed(gen);
      return;
    }
    id<UIViewControllerTransitionCoordinator> late_tc = controller.transitionCoordinator;
    if (late_tc) {
      watch_open_tab_dismiss_transition(controller, gen);
      return;
    }
    MBIosOpenTabAction act = mb_ios_open_tab_dismiss_cancelled(&g_open_tab_state, gen);
    sync_open_tab_atomic_gen();
    if (act == MB_IOS_TAB_ACT_DISMISS) {
      SFSafariViewController *cur = g_open_tab;
      if (cur == controller) {
        dismiss_open_tab(controller, gen);
      }
    }
  });
}

static void present_open_tab_url(NSURL *url, uint64_t gen) {
  MBController *c = the_controller;
  if (!c) {
    mb_ios_open_tab_reset(&g_open_tab_state);
    sync_open_tab_atomic_gen();
    return;
  }
  MBOpenTabController *tab = [[MBOpenTabController alloc] initWithURL:url];
  tab.mbGen = gen;
  MBOpenTabDelegate *del = [MBOpenTabDelegate new];
  del.gen = gen;
  tab.delegate = del;
  g_open_tab = tab;
  g_open_tab_delegate = del;
  sync_open_tab_atomic_gen();
  UIViewController *top = c;
  while (top.presentedViewController) top = top.presentedViewController;
  [top presentViewController:tab
                    animated:YES
                  completion:^{
                    MBIosOpenTabAction act = mb_ios_open_tab_presented(&g_open_tab_state, gen);
                    sync_open_tab_atomic_gen();
                    if (act == MB_IOS_TAB_ACT_DISMISS) {
                      SFSafariViewController *cur = g_open_tab;
                      if (cur == tab) {
                        dismiss_open_tab(tab, gen);
                      } else {
                        finish_open_tab_dismissed(gen);
                      }
                    }
                  }];
  say([NSString stringWithFormat:@"open-tab: %@://%@", url.scheme, url.host ?: @""]);
}

static void finish_open_tab_dismissed(uint64_t gen) {
  if (g_open_tab_state.active_gen == gen) {
    g_open_tab = nil;
    g_open_tab_delegate = nil;
  }
  uint64_t next_gen = 0;
  MBIosOpenTabAction act = mb_ios_open_tab_dismissed(&g_open_tab_state, gen, &next_gen);
  sync_open_tab_atomic_gen();
  if (act == MB_IOS_TAB_ACT_PRESENT) {
    NSURL *next_url = g_pending_reopen_url;
    g_pending_reopen_url = nil;
    if (next_url) {
      present_open_tab_url(next_url, next_gen);
    } else {
      mb_ios_open_tab_reset(&g_open_tab_state);
      sync_open_tab_atomic_gen();
    }
  }
}

static void dismiss_open_tab(SFSafariViewController *tab, uint64_t gen) {
  if (!tab || !tab.presentingViewController) {
    finish_open_tab_dismissed(gen);
    return;
  }
  UIViewController *child = tab.presentedViewController;
  if (child != nil) {
    // A child modal/sheet is presented above Safari; never dismiss it on Safari's behalf.
    mb_ios_open_tab_dismiss_blocked(&g_open_tab_state, gen);
    sync_open_tab_atomic_gen();
    id<UIViewControllerTransitionCoordinator> child_tc = child.transitionCoordinator;
    if (child_tc) {
      [child_tc animateAlongsideTransition:nil
                                completion:^(id<UIViewControllerTransitionCoordinatorContext> ctx) {
                                  (void)ctx;
                                  SFSafariViewController *cur = g_open_tab;
                                  if (cur == tab && !tab.presentedViewController) {
                                    retry_blocked_open_tab(tab, gen);
                                  }
                                }];
    }
    UIPresentationController *pc = child.presentationController;
    if (pc) {
      MBChildDismissObserver *obs = objc_getAssociatedObject(child, &kMBChildDismissObserverKey);
      if (obs) {
        obs.tab = tab;
        obs.gen = gen;
      } else {
        obs = [MBChildDismissObserver new];
        id<UIAdaptivePresentationControllerDelegate> existing = pc.delegate;
        if (existing && ![existing isKindOfClass:[MBChildDismissObserver class]]) {
          obs.origDelegate = existing;
        }
        obs.tab = tab;
        obs.gen = gen;
        pc.delegate = obs;
        objc_setAssociatedObject(child, &kMBChildDismissObserverKey, obs, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
      }
    }
    return;
  }
  if (tab.isBeingDismissed) {
    watch_open_tab_dismiss_transition(tab, gen);
    return;
  }
  [tab.presentingViewController dismissViewControllerAnimated:YES
                                                   completion:^{
                                                     finish_open_tab_dismissed(gen);
                                                   }];
  say(@"close-tab");
}

static void open_tab_on_main(NSURL *url) {
  if (!the_controller) return;
  if (!g_open_tab && g_open_tab_state.phase != MB_IOS_TAB_IDLE) {
    g_open_tab_delegate = nil;
    mb_ios_open_tab_reset(&g_open_tab_state);
    sync_open_tab_atomic_gen();
  }
  uint64_t out_gen = 0;
  MBIosOpenTabAction act = mb_ios_open_tab_request_open(&g_open_tab_state, &out_gen);
  sync_open_tab_atomic_gen();
  if (act == MB_IOS_TAB_ACT_PRESENT) {
    g_pending_reopen_url = nil;
    present_open_tab_url(url, out_gen);
  } else {
    g_pending_reopen_url = url;
    if (act == MB_IOS_TAB_ACT_DISMISS) {
      dismiss_open_tab(g_open_tab, out_gen);
    }
  }
}

static void close_open_tab_on_main(uint64_t expected_gen) {
  SFSafariViewController *tab = g_open_tab;
  if (!tab) {
    if (expected_gen == 0 || mb_ios_open_tab_latest_gen(&g_open_tab_state) == expected_gen) {
      g_pending_reopen_url = nil;
      g_open_tab_delegate = nil;
      mb_ios_open_tab_reset(&g_open_tab_state);
      sync_open_tab_atomic_gen();
    }
    return;
  }
  uint64_t gen = g_open_tab_state.active_gen;
  uint64_t prev_reopen = g_open_tab_state.reopen_gen;
  MBIosOpenTabAction act = mb_ios_open_tab_request_close(&g_open_tab_state, expected_gen);
  if (prev_reopen != 0 && g_open_tab_state.reopen_gen == 0) {
    g_pending_reopen_url = nil;
  }
  sync_open_tab_atomic_gen();
  if (act == MB_IOS_TAB_ACT_DISMISS) {
    dismiss_open_tab(tab, gen);
  }
}

// A page in a browser's tab over the app (@hostapi.open_tab, Android's Custom Tab): Safari's view over it
// (SFSafariViewController), the app staying in front under it (a login's loopback listener answering the page), back
// with its Done. Not a web page (another scheme): handed to the system, as open_url.
// Must be called on the main thread.
int32_t mb_host_open_url(moonbit_string_t s);
int32_t mb_host_open_tab(moonbit_string_t s) {
  if (![NSThread isMainThread]) return 0;
  NSURL *url = [NSURL URLWithString:mb_ns_from_string(s)];
  NSString *scheme = url.scheme.lowercaseString;
  if (!url || !([scheme isEqualToString:@"https"] || [scheme isEqualToString:@"http"])) return mb_host_open_url(s);
  if (!the_controller) return 0;
  open_tab_on_main(url);
  return 1;
}

// Dismisses the SFSafariViewController opened by `mb_host_open_tab` (@hostapi.close_tab), if still presented.
// No-op when the user already dismissed it or no tab is active; defers dismissal if presentation is still animating.
void mb_host_close_tab(void) {
  if (![NSThread isMainThread]) {
    uint64_t captured_gen = atomic_load_explicit(&g_open_tab_atomic_gen, memory_order_acquire);
    if (captured_gen == 0) return;
    dispatch_async(dispatch_get_main_queue(), ^{
      close_open_tab_on_main(captured_gen);
    });
    return;
  }
  close_open_tab_on_main(0);
}

// What holds the app up while it listens for a browser (@hostapi.hold_words): iOS keeps no such notice.
void mb_host_hold_words(moonbit_string_t channel, moonbit_string_t title, moonbit_string_t body) {}

// A URL handed to the system (@hostapi.open_url): UIApplication, Safari or the app that takes it.
// Custom schemes are checked with canOpenURL so callers can fall back to a web URL when no app handles them.
int32_t mb_host_open_url(moonbit_string_t s) {
  NSString *u = mb_ns_from_string(s);
  NSURL *url = [NSURL URLWithString:u];
  // (its scheme and host alone on the log: its path, query and fragment may carry a code or a token)
  char said[320];
  mb_url_said(u.UTF8String, said, sizeof said);
  NSLog(@"open-url: %s", said);
  if (!url || !url.scheme) return 0;
  NSString *scheme = url.scheme.lowercaseString;
  if (![scheme isEqualToString:@"http"] && ![scheme isEqualToString:@"https"] && ![scheme isEqualToString:@"mailto"]) {
    if (![UIApplication.sharedApplication canOpenURL:url]) return 0;
  }
  [UIApplication.sharedApplication openURL:url options:@{} completionHandler:nil];
  return 1;
}

// Whether the run is on its own clock (host_native.pion's own_clock): no run here is yet.
int32_t mb_host_own_clock(void) { return 0; }
int32_t mb_host_reduce_motion(void) { return UIAccessibilityIsReduceMotionEnabled() ? 1 : 0; }

// What the host did for the app, told as it is done (apple.h's mb_host_outside: images, native views).
static int mb_host_has_outside(void) {
  return atomic_load_explicit(&outside_cb, memory_order_acquire) != NULL;
}
int32_t mb_host_set_outside(mb_outside_fn f) {
  atomic_store_explicit(&outside_cb, f, memory_order_release);
  return 1;
}
// How many of the app's asks are not answered yet, as the frame just built left it (host_native.pion's
// frame_awaiting): nothing here waits on it yet.
void mb_host_frame_awaiting(int32_t awaiting, moonbit_string_t what) {
  (void)awaiting;
  (void)what;
}
void mb_host_outside(int32_t kind, int32_t id, int32_t state) {
  mb_outside_fn cb = atomic_load_explicit(&outside_cb, memory_order_acquire);
  if (cb) {
    // Note: iOS has no macOS-style settle/offscreen awaiting mode; if added later, wake on MB_OUTSIDE_IMAGE there too.
    cb(kind, id, state);
  } else {
    mb_host_request_frame();
  }
}

int32_t mb_host_bench_mode(void) {
  const char *b = invar_getenv("INVAR_BENCH");
  return b ? atoi(b) : 0;
}

static BOOL ios_quitting;
int mb_host_quitting(void) { return ios_quitting; }

void mb_host_exit(int32_t code) {
  ios_quitting = YES;
  exit(code);
}

// The system's Reduce Transparency (glass drawn solid).
int32_t mb_host_reduce_transparency(void) { return UIAccessibilityIsReduceTransparencyEnabled() ? 1 : 0; }
// The system's Increase Contrast (its darker system colours): lines and quiet words drawn stronger.
int32_t mb_host_increase_contrast(void) { return UIAccessibilityDarkerSystemColorsEnabled() ? 1 : 0; }

// The CPU's time the whole process has had, every thread's (@hostapi.cpu_ms: INVAR_PROBE's share of a CPU), in ms.
double mb_host_cpu_ms(void) {
  struct rusage u;
  if (getrusage(RUSAGE_SELF, &u) != 0) return -1;
  return (u.ru_utime.tv_sec + u.ru_stime.tv_sec) * 1000.0 + (u.ru_utime.tv_usec + u.ru_stime.tv_usec) / 1000.0;
}

// The CPU time of the calling thread (@hostapi.thread_cpu_ms), in ms (-1: unsupported).
double mb_host_thread_cpu_ms(void) {
  struct timespec ts;
  if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts) == 0)
    return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1e6;
  return -1.0;
}

// The calling thread's context switches and page faults (@hostapi.thread_rusage): not said here (0).
int mb_host_thread_rusage_n(double *out, int32_t cap) {
  (void)out;
  (void)cap;
  return 0;
}

// Legacy 3-slot C ABI wrapper (@hostapi.thread_rusage).
int mb_host_thread_rusage(double *out) { return mb_host_thread_rusage_n(out, 3); }

// (the thread's runqueue wait, @hostapi.thread_run_delay_ms: Linux and Android's schedstat alone say it)
double mb_host_thread_run_delay_ms(void) { return -1.0; }

// The display's refresh rate in Hz (display_hz; 0: unknown).
double mb_host_display_hz(void) {
  double hz = (double)ios_screen_effective_max_hz(the_view.window.windowScene.screen);
  return hz > 0.0 ? hz : 0.0;
}

// (the system's idle seconds: none an iOS app may read, so hostapi::system_idle_seconds is -1, never this app's own
// input passed off as the system's)
double mb_host_system_idle_seconds(void) { return -1.0; }

double mb_host_mem_bytes(void) {
  task_vm_info_data_t info;
  mach_msg_type_number_t n = TASK_VM_INFO_COUNT;
  if (task_info(mach_task_self(), TASK_VM_INFO, (task_info_t)&info, &n) != KERN_SUCCESS) return 0;
  return (double)info.phys_footprint;
}

// Back (host_native.pion `set_back`): the left edge's swipe back is the app's, a page's own (packages/ui/src/nav.pion:
// from the touches, within 20 points of the edge, as UINavigationController's); told from here is the system's, always
// one with no gesture (kind 2): AssistiveTouch's Back (iOS 27.3: what a tap of its button can be set to do), VoiceOver's
// two-finger scrub, Full Keyboard Access's Escape. Each asks an element of the app to escape
// (accessibilityPerformEscape), then what holds it, and on up, a view's controller asked after its view, until one says
// it did: the element with the accessibility focus, or where none has it the first AssistiveTouch finds in the app.
static mb_back_fn back_cb;
static int back_on;
void mb_host_set_back(mb_back_fn f) { back_cb = f; }
void mb_host_back_enabled(int32_t on) { back_on = on; }
void mb_host_back_enabled_for(int32_t wid, int32_t on) { if (wid == 0) mb_host_back_enabled(on); }
// Whether a back now is one already taken, nothing going back for it: as the system's sheet or alert over the app is
// closing; or tapped twice, as near as a double tap is (app.pion's double_tap_ms), what took the first a menu, going yet or
// gone, or an element read out that was asked to go. Asked by each that would hand it on: go_back, and such an element.
static BOOL back_taken(void) {
  UIViewController *over = the_controller.presentedViewController;
  return over ? over.isBeingDismissed : mb_now_ms() - back_taken_at < 300;
}
// That back, come up to a controller of ours: what is up over the page first, else the app's own, where it takes one;
// NO where there is nothing to go back from, for the system to know.
static BOOL go_back(void) {
  if (back_taken()) return YES;
  // (the system's sheet or alert over the app is its own to close, nothing under it going back meanwhile)
  if (the_controller.presentedViewController) return NO;
  if (nav_menu_takes_back()) {
    back_taken_at = mb_now_ms();
    return YES;
  }
  if (!back_cb || !back_on) return NO;
  back_cb(0, 2, 0, 1, 0);
  return YES;
}

// The app in front or not (@hostapi.set_app_state): 1 while its scene is on screen (in front, or behind the app switcher or
// a system sheet), | 2 while it is also active; told as that changes.
static void (*state_cb)(int32_t);
static void tell_state(void) {
  UIApplicationState a = UIApplication.sharedApplication.applicationState;
  int shown = !app_in_background();
  int front = a == UIApplicationStateActive && shown;
  if (shown) {
    mb_render_foreground();
    if (the_view.wantFrame) [the_view requestFrame];
  } else {
    link_stop(the_view.link);
    mb_render_background();
  }
  if (front) ime_resign_if_idle();
  else gesture_cancel();
  static int told = -1;
  if (((shown ? 1 : 0) | (front ? 2 : 0)) != told) {
    told = (shown ? 1 : 0) | (front ? 2 : 0);
    say([NSString stringWithFormat:@"ios: %s", front ? "active" : shown ? "inactive" : "in the background"]);
  }
  if (!state_cb) return;
  // (told only as it changes: the same said again tells the app nothing, and draws nothing)
  static int told_app = -1;
  int s = (shown ? 1 : 0) | (front ? 2 : 0);
  if (s == told_app) return;
  told_app = s;
  state_cb(s);
  [the_view requestFrame];
}
// Off the screen (in the background) and back: how long it was away said to the app (the system's `shown`, as
// Android's after onStop: a clock that counts the device's sleep), not as it first starts.
static void watch_shown(void) {
  NSNotificationCenter *nc = NSNotificationCenter.defaultCenter;
  [nc addObserverForName:UIApplicationWillResignActiveNotification object:nil queue:NSOperationQueue.mainQueue
              usingBlock:^(NSNotification *n) {
    (void)n;
    last_target = -1;
  }];
  [nc addObserverForName:UIApplicationDidBecomeActiveNotification object:nil queue:NSOperationQueue.mainQueue
              usingBlock:^(NSNotification *n) {
    (void)n;
    last_target = -1;
    mb_render_foreground();
    if (the_view.wantFrame) [the_view requestFrame];
  }];
  [nc addObserverForName:UIApplicationDidEnterBackgroundNotification object:nil queue:NSOperationQueue.mainQueue
              usingBlock:^(NSNotification *n) {
    (void)n;
    last_target = -1;
    last_settle_ms = -1;
    mb_ios_drive_away();
    link_stop(the_view.link);
    mb_render_background();
    mb_views_prewarm_release();
    if (!hidden_at) hidden_at = clock_gettime_nsec_np(CLOCK_MONOTONIC);
    mb_perf_note("app: background");
  }];
  [nc addObserverForName:UIApplicationWillTerminateNotification object:nil queue:NSOperationQueue.mainQueue
              usingBlock:^(NSNotification *n) {
    (void)n;
    ios_quitting = YES;
    mb_views_prewarm_release();
  }];
  [nc addObserverForName:UIApplicationDidReceiveMemoryWarningNotification object:nil queue:NSOperationQueue.mainQueue
              usingBlock:^(NSNotification *n) {
    (void)n;
    mb_perf_note("ios: memory warning");
    if (app_in_background()) mb_render_background();
    mb_render_memory_warning();
    mb_spin_pics_trim();
    mb_views_prewarm_release();
    ios_haptic_clear();
    say_system(@{@"memory_warning" : @YES});
  }];
  [nc addObserverForName:UIApplicationWillEnterForegroundNotification object:nil queue:NSOperationQueue.mainQueue
              usingBlock:^(NSNotification *n) {
    last_target = -1;
    // (what was shared meanwhile: the inbox looked into again, shared_in)
    share_look = YES;
    [the_view requestFrame];
    mb_perf_note("app: foreground");
    uint64_t since = hidden_at ? hidden_at : background_launch_at;
    if (!since) return;
    double away = (clock_gettime_nsec_np(CLOCK_MONOTONIC) - since) / 1e6;
    hidden_at = 0;
    background_launch_at = 0;
    say_system(@{@"shown" : @{@"away" : @(away)}});
  }];
}

BOOL mb_ios_pasteboard_probe_status(uint64_t *outSeq, BOOL *outProbed, BOOL *outStale) {
  MBIosPasteboardProbe snap = [mb_ios_pasteboard_shared() probeSnapshot];
  if (outSeq) *outSeq = snap.probeSeq;
  if (outProbed) *outProbed = snap.probed;
  if (outStale) *outStale = snap.stale;
  return snap.probed && !snap.stale;
}

static void watch_pasteboard(void) {
  MBIosPasteboardQueue *pb = mb_ios_pasteboard_shared();
  NSNotificationCenter *nc = NSNotificationCenter.defaultCenter;
  for (NSNotificationName name in @[
         UIPasteboardChangedNotification,
         UIPasteboardRemovedNotification,
         UIApplicationDidBecomeActiveNotification,
       ]) {
    [nc addObserverForName:name object:nil queue:nil usingBlock:^(NSNotification *n) {
      (void)n;
      [pb invalidateAndScheduleProbe];
    }];
  }
  [pb scheduleProbe];
}

static void kb_said(double y) {
  if (y == kb_said_y) return;
  kb_said_y = y;
  [the_view requestFrame];
}

// The keyboard come to rest at `end` (the system's, on the screen): kept (kb_said_y) where its guide's mark is not there;
// none where it is, or the keyboard is not over the app's foot (beside it, floating, gone).
static void kb_rested(CGRect end) {
  UIView *root = the_controller.view;
  if (!root.window || !edge) return;
  CGRect at = [root convertRect:end fromCoordinateSpace:root.window.screen.coordinateSpace];
  double h = root.bounds.size.height;
  BOOL over = at.origin.y < h && CGRectGetMaxY(at) >= h - 1;
  kb_said(over && fabs(kb_top(NO) - at.origin.y) > 2 ? at.origin.y : -1);
}

static BOOL kb_is_local(NSDictionary *info) {
  NSNumber *local = info[UIKeyboardIsLocalUserInfoKey];
  return !local || local.boolValue;
}

static CGRect kb_in_root(UIView *root, NSDictionary *info, NSString *key) {
  NSValue *val = info[key];
  if (!val || !root.window) return CGRectNull;
  CGRect r = val.CGRectValue;
  if (CGRectIsNull(r) || CGRectEqualToRect(r, CGRectZero) || CGRectIsInfinite(r)) return r;
  return [root convertRect:r fromCoordinateSpace:root.window.screen.coordinateSpace];
}

static void watch_keyboard(void) {
  if (@available(iOS 14.0, *)) {
    [NSNotificationCenter.defaultCenter addObserverForName:GCKeyboardDidConnectNotification object:nil
                                                     queue:NSOperationQueue.mainQueue
                                                usingBlock:^(NSNotification *n) {
      (void)n;
      mb_ime_hardware_key_active(the_view);
    }];
  }
  [NSNotificationCenter.defaultCenter addObserverForName:UIKeyboardWillShowNotification object:nil
                                                   queue:NSOperationQueue.mainQueue
                                              usingBlock:^(NSNotification *n) {
    (void)n;
    ime_resign_if_idle();
  }];
  [NSNotificationCenter.defaultCenter addObserverForName:UIWindowDidBecomeKeyNotification object:nil
                                                   queue:NSOperationQueue.mainQueue
                                              usingBlock:^(NSNotification *n) {
    if (n.object == the_view.window) ime_resign_if_idle();
  }];
  // (its height changed, the window turned: where it rests now)
  [NSNotificationCenter.defaultCenter addObserverForName:UIKeyboardDidChangeFrameNotification object:nil
                                                   queue:NSOperationQueue.mainQueue
                                              usingBlock:^(NSNotification *n) {
    MBController *c = the_controller;
    UIView *root = c.view;
    if (root.window) {
      mb_ime_keyboard_settled(the_view, kb_is_local(n.userInfo),
                              kb_in_root(root, n.userInfo, UIKeyboardFrameEndUserInfoKey),
                              root.bounds, kb_safe_foot(c));
    }
    kb_rested([n.userInfo[UIKeyboardFrameEndUserInfoKey] CGRectValue]);
    ime_resign_if_idle();
  }];
  // The on-screen soft keyboard put away by the person (an iPad's dismiss key, dragged down) when no hardware keyboard
  // is attached: what was typed into lets go of the focus, as Android's (MainActivity: Native.text 7). Off-screen or
  // shortcut-bar hides when a hardware or Continuity keyboard is active (such as macOS iPhone Mirroring, where
  // becomeFirstResponder immediately posts UIKeyboardWillHideNotification with an empty/off-screen frame), the app's
  // own hiding after focus left, leaving the front, or a system sheet coming over it keep focus.
  [NSNotificationCenter.defaultCenter addObserverForName:UIKeyboardWillHideNotification object:nil
                                                   queue:NSOperationQueue.mainQueue
                                              usingBlock:^(NSNotification *n) {
    kb_said(-1);
    MBView *v = the_view;
    MBController *c = the_controller;
    UIView *root = c.view;
    BOOL active = UIApplication.sharedApplication.applicationState == UIApplicationStateActive;
    BOOL presented = c.presentedViewController != nil || (the_root && the_root.presentedViewController != nil);
#if TARGET_OS_SIMULATOR
    BOOL hw_kb = NO;
#else
    BOOL hw_kb = NO;
    if (@available(iOS 14.0, *)) hw_kb = v.kbShown && GCKeyboard.coalescedKeyboard != nil;
#endif
    if (!mb_ime_should_blur_on_keyboard_hide(v, kb_is_local(n.userInfo), key_catching != 0, active, presented, hw_kb,
                                             kb_in_root(root, n.userInfo, UIKeyboardFrameBeginUserInfoKey),
                                             kb_in_root(root, n.userInfo, UIKeyboardFrameEndUserInfoKey),
                                             root ? root.bounds : CGRectZero, kb_safe_foot(c)))
      return;
    send_text(7, @"", 0, 0);
    [v requestFrame];
  }];
  [NSNotificationCenter.defaultCenter addObserverForName:UIKeyboardDidHideNotification object:nil
                                                   queue:NSOperationQueue.mainQueue
                                              usingBlock:^(NSNotification *n) {
    if (kb_is_local(n.userInfo)) the_view.kbShown = NO;
  }];
  // the keyboard come to rest: where the system says it is, and where the keyboard's guide (what the app is laid out
  // above, ime_over) has it, into the performance record when they differ (2026-11-01: once in a while on an iPhone
  // Duo the app laid out as if no keyboard were up, the composer under it, till the app was started again)
  [NSNotificationCenter.defaultCenter addObserverForName:UIKeyboardDidShowNotification object:nil
                                                   queue:NSOperationQueue.mainQueue
                                              usingBlock:^(NSNotification *n) {
    ime_resign_if_idle();
    MBController *c = the_controller;
    UIView *root = c.view;
    if (!root.window) return;
    CGRect end = [n.userInfo[UIKeyboardFrameEndUserInfoKey] CGRectValue];
    mb_ime_keyboard_settled(the_view, kb_is_local(n.userInfo),
                            kb_in_root(root, n.userInfo, UIKeyboardFrameEndUserInfoKey),
                            root.bounds, kb_safe_foot(c));
    kb_rested(end);
    CGRect at = [root convertRect:end fromCoordinateSpace:root.window.screen.coordinateSpace];
    double guide = [root convertRect:the_keyboard.keyboardLayoutGuide.layoutFrame fromView:the_keyboard].origin.y;
    double mark = kb_top(NO);
    double over = ime_over();
    double h = root.bounds.size.height;
    // (none of it over the app, a keyboard beside it or floating: nothing to compare)
    if (at.origin.y >= h || CGRectGetMaxY(at) < h - 1) return;
    BOOL off = fabs(guide - at.origin.y) > 2 || fabs(mark - at.origin.y) > 2 || over < 1;
    if (!off) return;
    mb_perf_note([NSString stringWithFormat:@"keyboard: up at %.0f of %.0f, the guide at %.0f, its mark at %.0f, the app above %.0f; edge=%d parent=%@ window=%@ key=%d",
                                            at.origin.y, h, guide, mark, over, edge, NSStringFromClass(c.parentViewController.class),
                                            NSStringFromClass(root.window.class), root.window.isKeyWindow].UTF8String);
  }];
}

// The device's default network as it changes (Network's path monitor, as Android's NetworkWatch): another one than
// before (Wi-Fi to mobile data, back online after none) said to the app (the system's `network`); not the first seen.
// The path's interfaces are compared whole, not only the first: under a VPN the first is its tunnel (utun…) whatever
// carries it, and Wi-Fi gone for mobile data changed nothing of it (a phone's record, 2026-10-31: Wi-Fi left, mobile
// data on, and the app never told).
static nw_path_monitor_t network_monitor;
static void network_start(void) {
  network_monitor = nw_path_monitor_create();
  nw_path_monitor_set_queue(network_monitor, dispatch_get_main_queue());
  static NSString *was;
  static int was_cellular = -1;
  nw_path_monitor_set_update_handler(network_monitor, ^(nw_path_t path) {
    NSMutableString *now = [NSMutableString string];
    NSMutableSet<NSString *> *seen = [NSMutableSet set];
    __block BOOL first_iface = YES;
    __block BOOL has_cell = NO;
    __block BOOL has_non_cell = NO;
    BOOL satisfied = nw_path_get_status(path) == nw_path_status_satisfied;
    if (satisfied) {
      nw_path_enumerate_interfaces(path, ^bool(nw_interface_t i) {
        nw_interface_type_t kind = nw_interface_get_type(i);
        if (kind == nw_interface_type_cellular) has_cell = YES;
        else if (kind == nw_interface_type_wifi || kind == nw_interface_type_wired) has_non_cell = YES;
        BOOL keep = first_iface || kind == nw_interface_type_wifi || kind == nw_interface_type_cellular ||
                    kind == nw_interface_type_wired;
        first_iface = NO;
        if (keep) {
          NSString *tok = [NSString stringWithFormat:@"%s/%d,", nw_interface_get_name(i), (int)kind];
          if (![seen containsObject:tok]) {
            [seen addObject:tok];
            [now appendString:tok];
          }
        }
        return true;
      });
    }
    BOOL changed = was && ![was isEqualToString:now] && now.length > 0;
    // (the record's: each update as the system says it, said on as a change or not, while the record is kept)
    if (mb_perf_on()) {
      NSMutableArray<NSString *> *all = [NSMutableArray array];
      nw_path_enumerate_interfaces(path, ^bool(nw_interface_t i) {
        static const char *kinds[] = {"other", "wifi", "cell", "wired", "loopback"};
        int k = (int)nw_interface_get_type(i);
        [all addObject:[NSString stringWithFormat:@"%s/%s", nw_interface_get_name(i), k >= 0 && k <= 4 ? kinds[k] : "?"]];
        return true;
      });
      static const char *states[] = {"invalid", "satisfied", "unsatisfied", "satisfiable"};
      int st = (int)nw_path_get_status(path);
      mb_perf_note([NSString stringWithFormat:@"net: path %s ifaces=%@ expensive=%d constrained=%d ipv4=%d ipv6=%d -> %@",
                                              st >= 0 && st <= 3 ? states[st] : "?", [all componentsJoinedByString:@","],
                                              nw_path_is_expensive(path), nw_path_is_constrained(path),
                                              nw_path_has_ipv4(path), nw_path_has_ipv6(path),
                                              changed ? @"said: the network changed" : was ? @"not said (the same interfaces)" : @"the first seen"]
                       .UTF8String);
    }
    was = now;
    if (changed) {
      say([NSString stringWithFormat:@"ios: network now %@", now]);
      say_system(@{@"network" : @YES});
    }
    if (satisfied) {
      int cell = (has_cell && !has_non_cell) ? 1 : 0;
      if (cell != was_cellular) {
        was_cellular = cell;
        say_system(@{@"cellular" : @(cell == 1)});
      }
    }
  });
  nw_path_monitor_start(network_monitor);
}

void mb_host_set_app_state(void (*f)(int32_t)) {
  state_cb = f;
  static dispatch_once_t once;
  dispatch_once(&once, ^{
    NSNotificationCenter *nc = NSNotificationCenter.defaultCenter;
    for (NSNotificationName n in @[ UIApplicationDidBecomeActiveNotification, UIApplicationWillResignActiveNotification,
                                    UIApplicationDidEnterBackgroundNotification, UIApplicationWillEnterForegroundNotification ]) {
      [nc addObserverForName:n object:nil queue:NSOperationQueue.mainQueue usingBlock:^(NSNotification *note) {
        // (WillEnterForeground comes before the state changes: told again once it has)
        dispatch_async(dispatch_get_main_queue(), ^{ tell_state(); });
      }];
    }
  });
  dispatch_async(dispatch_get_main_queue(), ^{ tell_state(); });
}

// Words as the app sizes them (@hostapi.font_scale): iOS Dynamic Type Body font point size
// (Large body = 17 pt -> 1.0), clamped to [MB_IOS_FONT_SCALE_MIN, MB_IOS_FONT_SCALE_MAX] and refreshed on
// UIContentSizeCategoryDidChangeNotification, view mount, and trait changes.
static _Atomic(double) ios_font_scale_cached = -1.0;

static BOOL ios_font_scale_valid_category(NSString *category) {
  if (!category || category.length == 0 || [category isEqualToString:UIContentSizeCategoryUnspecified]) return NO;
  static NSSet<NSString *> *known;
  static dispatch_once_t once;
  dispatch_once(&once, ^{
    known = [NSSet setWithObjects:
        UIContentSizeCategoryExtraSmall,
        UIContentSizeCategorySmall,
        UIContentSizeCategoryMedium,
        UIContentSizeCategoryLarge,
        UIContentSizeCategoryExtraLarge,
        UIContentSizeCategoryExtraExtraLarge,
        UIContentSizeCategoryExtraExtraExtraLarge,
        UIContentSizeCategoryAccessibilityMedium,
        UIContentSizeCategoryAccessibilityLarge,
        UIContentSizeCategoryAccessibilityExtraLarge,
        UIContentSizeCategoryAccessibilityExtraExtraLarge,
        UIContentSizeCategoryAccessibilityExtraExtraExtraLarge,
        nil];
  });
  return [known containsObject:category];
}

static double ios_font_scale_measure_tc(UITraitCollection *tc, BOOL *ready_out) {
  UITraitCollection *use = nil;
  if (tc && ios_font_scale_valid_category(tc.preferredContentSizeCategory)) {
    use = tc;
  }
  if (!use && NSThread.isMainThread) {
    UITraitCollection *vt = the_view ? the_view.traitCollection : nil;
    if (vt && ios_font_scale_valid_category(vt.preferredContentSizeCategory)) {
      use = vt;
    } else {
      UIContentSizeCategory appCat = UIApplication.sharedApplication.preferredContentSizeCategory;
      if (ios_font_scale_valid_category(appCat)) {
        use = [UITraitCollection traitCollectionWithPreferredContentSizeCategory:appCat];
      }
    }
  }
  if (ready_out) *ready_out = (use != nil);
  if (!use) return 1.0;
  UIFont *body = [UIFont preferredFontForTextStyle:UIFontTextStyleBody compatibleWithTraitCollection:use];
  return mb_ios_font_scale_from_body_pt((double)body.pointSize);
}

static void ios_font_scale_refresh_tc(UITraitCollection *tc, BOOL request_frame) {
  BOOL ready = NO;
  double next = ios_font_scale_measure_tc(tc, &ready);
  if (!ready) return;
  double prev = atomic_exchange_explicit(&ios_font_scale_cached, next, memory_order_acq_rel);
  double baseline = prev > 0.0 ? prev : 1.0;
  if (request_frame && fabs(next - baseline) > 1e-6) {
    mb_host_request_frame();
  }
}

static void ios_font_scale_refresh(NSString *category, BOOL request_frame) {
  UITraitCollection *tc = ios_font_scale_valid_category(category)
      ? [UITraitCollection traitCollectionWithPreferredContentSizeCategory:category]
      : nil;
  ios_font_scale_refresh_tc(tc, request_frame);
}

static void ios_font_scale_setup_main(void) {
  static BOOL observing = NO;
  if (!observing) {
    observing = YES;
    [NSNotificationCenter.defaultCenter addObserverForName:UIContentSizeCategoryDidChangeNotification
                                                    object:nil
                                                     queue:NSOperationQueue.mainQueue
                                                usingBlock:^(NSNotification *n) {
      id raw = n.userInfo[UIContentSizeCategoryNewValueKey];
      NSString *cat = [raw isKindOfClass:NSString.class] ? (NSString *)raw : nil;
      if (!ios_font_scale_valid_category(cat)) return;
      if (the_view && the_view.window) {
        // Once mounted, the canvas traitCollection is the sole source of truth so
        // maximum/minimumContentSizeCategory clamps, setOverrideTraitCollection:, and
        // traitOverrides are never overwritten by the global system category.
        dispatch_async(dispatch_get_main_queue(), ^{
          MBView *v = the_view;
          if (v && v.window && ios_font_scale_valid_category(v.traitCollection.preferredContentSizeCategory)) {
            ios_font_scale_refresh_tc(v.traitCollection, YES);
          }
        });
        return;
      }
      ios_font_scale_refresh(cat, YES);
    }];
  }
  ios_font_scale_refresh(nil, NO);
}

void mb_host_set_window_zoom(double zoom) { (void)zoom; }
void mb_host_set_window_key(mb_window_key_fn f) { (void)f; }
void mb_host_set_key_physical(mb_key_physical_fn f) { key_physical = f; }
void mb_host_set_pinch(mb_pinch_fn f) { (void)f; }
double mb_host_font_scale(void) {
  static dispatch_once_t once;
  dispatch_once(&once, ^{
    if (NSThread.isMainThread) {
      ios_font_scale_setup_main();
    } else {
      dispatch_async(dispatch_get_main_queue(), ^{
        ios_font_scale_setup_main();
        double s = atomic_load_explicit(&ios_font_scale_cached, memory_order_acquire);
        if (s > 0.0 && fabs(s - 1.0) > 1e-6) mb_host_request_frame();
      });
    }
  });
  double s = atomic_load_explicit(&ios_font_scale_cached, memory_order_acquire);
  if (s <= 0.0 && NSThread.isMainThread) {
    ios_font_scale_refresh(nil, NO);
    s = atomic_load_explicit(&ios_font_scale_cached, memory_order_acquire);
  }
  return s > 0.0 ? s : 1.0;
}
// What the app was started to be used with (@hostapi.native_pointing): keyboard and mouse where a mouse or a trackpad is
// connected as it starts (GCMouse: an iPad's Magic Keyboard, a mouse), else touch.
int32_t mb_host_native_pointing(void) {
  if (@available(iOS 14.0, *)) {
    return GCMouse.mice.count > 0 ? 2 : 1;
  }
  return 1;
}
// Whether a keyboard is at hand (@hostapi.keyboard): one connected now (GCKeyboard: a Magic Keyboard, a Bluetooth one);
// a frame asked for as one connects or goes, so what says its keys says them at once.
int32_t mb_host_keyboard(void) {
  if (@available(iOS 14.0, *)) {
    static int watching;
    if (!watching) {
      watching = 1;
      for (NSNotificationName n in @[ GCKeyboardDidConnectNotification, GCKeyboardDidDisconnectNotification ]) {
        [NSNotificationCenter.defaultCenter addObserverForName:n object:nil queue:NSOperationQueue.mainQueue
                                                    usingBlock:^(NSNotification *note) {
                                                      (void)note;
                                                      mb_host_request_frame();
                                                    }];
      }
    }
    return GCKeyboard.coalescedKeyboard != nil ? 1 : 0;
  }
  return -1;
}
// ---- the app's widgets for VoiceOver ----
// As the Mac's mac_app.m gives them: an element of each node the app told (a11y.pion's updates, @hostapi.a11y_tree:
// what changed, kept by its number; one whose node is gone is no element), held by the view (UIAccessibilityContainer:
// its accessibilityElements) or by the element of what holds it (those of no use of their own, flags v, none: what they
// hold their holder's). One that holds others and is a group (a dialog, a menu, a list, a region...) is a container of
// them and no element itself, as UIKit's own are; separate text and links under a leaf follow that element in the same
// container. Its traits by its role and state, its label, value, hint and frame on the screen. What is asked of it
// (activate, a step up or down, escape) goes to the app on @hostapi.a11y_channel. The app tells its widgets while VoiceOver or Switch Control runs; as
// either comes on, a frame is asked for. As they change, VoiceOver is told the layout changed (and the screen, as a
// modal one comes); a view made again that is told a part asks for all of it again. INVAR_A11Y_SELFCHECK=1: told as
// though one read them, walked and pressed through as VoiceOver would (a11y_selfcheck).

@interface MBA11yNode : NSObject
@property(nonatomic) int nid, parent, widget, controls, activeDescendant;
@property(nonatomic, copy) NSString *role, *flags, *label, *value, *help, *actions;
// (aria-roledescription, aria-current and aria-haspopup are not kept: UIKit has no way to say a role's name of one's
// own, nor a node's being the current one, nor that it opens a popup; a component saying current puts that in the
// node's label itself)
@property(nonatomic) CGRect rel;
@property(nonatomic) BOOL range;
@property(nonatomic) double low, at, high;
@property(nonatomic, strong) NSMutableArray<NSNumber *> *kids;
@end
@implementation MBA11yNode
@end

@interface MBA11yElement : UIAccessibilityElement <UIAccessibilityContainerDataTable, UIAccessibilityContainerDataTableCell>
@property(nonatomic) int nid;
@end

static NSMutableDictionary<NSNumber *, MBA11yNode *> *a11y_nodes;
static NSMutableDictionary<NSNumber *, MBA11yElement *> *a11y_elements;
static int a11y_focus;
static int a11y_active_announced;
static BOOL a11y_watched;

static BOOL a11y_has(NSString *letters, unichar c) {
  return [letters rangeOfString:[NSString stringWithCharacters:&c length:1]].location != NSNotFound;
}

// where node `n` is in the view: its holders' places and its own, each from where its holder is (a11y.pion's head)
static CGRect a11y_rect(MBA11yNode *n) {
  CGRect r = n.rel;
  for (MBA11yNode *p = a11y_nodes[@(n.parent)]; p && p.nid; p = a11y_nodes[@(p.parent)])
    r.origin.x += p.rel.origin.x, r.origin.y += p.rel.origin.y;
  return r;
}

// what node `nid` holds as elements: those of no use of their own (flags v) left out, what they hold in their place
static NSArray<NSNumber *> *a11y_shown_kids(int nid) {
  NSMutableArray<NSNumber *> *out = [NSMutableArray array];
  for (NSNumber *k in a11y_nodes[@(nid)].kids) {
    MBA11yNode *c = a11y_nodes[k];
    if (!c) continue;
    if (a11y_has(c.flags, 'v')) [out addObjectsFromArray:a11y_shown_kids(c.nid)];
    else [out addObject:k];
  }
  return out;
}

// the element that holds node `n`: its nearest holder of use of its own (0: the view)
static int a11y_shown_holder(MBA11yNode *n) {
  MBA11yNode *p = a11y_nodes[@(n.parent)];
  while (p && p.nid && a11y_has(p.flags, 'v')) p = a11y_nodes[@(p.parent)];
  return p ? p.nid : 0;
}

// whether node `n` is a container of what it holds (a group's role, holding some), not an element itself
static BOOL a11y_groups(MBA11yNode *n) {
  static NSSet<NSString *> *groups;
  if (!groups)
    groups = [NSSet setWithArray:@[
      @"Group", @"RadioGroup", @"TabList", @"TabPanel", @"Dialog", @"AlertDialog", @"Menu", @"MenuBar", @"Listbox",
      @"Toolbar", @"Region", @"Navigation", @"Form", @"ScrollArea", @"Table", @"Row", @"Cell", @"ColumnHeader",
      @"List", @"ListItem", @"Alert", @"Tree", @"Grid", @"RowHeader"
    ]];
  if (![groups containsObject:n.role] || !n.kids.count) return NO;
  NSArray<NSNumber *> *kids = a11y_shown_kids(n.nid);
  // A named row, cell or item used to be a stop. Adding plain text alone,
  // or a link in its own words (flags w), must not turn it into an unselectable
  // UIAccessibilityContainer: the rest of its name would be read by nothing.
  if (n.label.length || n.value.length || n.actions.length) {
    for (NSNumber *k in kids) {
      MBA11yNode *kid = a11y_nodes[k];
      BOOL link_in_words = [kid.role isEqualToString:@"Link"] && a11y_has(kid.flags, 'w');
      if (![kid.role isEqualToString:@"Text"] && !link_in_words) return YES;
    }
    return NO;
  }
  return kids.count > 0;
}

static MBA11yElement *a11y_element_in(int nid, id container) {
  MBA11yNode *n = a11y_nodes[@(nid)];
  if (!n || !nid || !the_view) return nil;
  if (!a11y_elements) a11y_elements = [NSMutableDictionary dictionary];
  MBA11yElement *e = a11y_elements[@(nid)];
  if (!e) {
    e = [[MBA11yElement alloc] initWithAccessibilityContainer:container];
    e.nid = nid;
    a11y_elements[@(nid)] = e;
  }
  e.accessibilityContainer = container;
  return e;
}

// whether node `n`, held by a leaf, is an element beside it: words, and a link in them
static BOOL a11y_beside(MBA11yNode *n) {
  return [n.role isEqualToString:@"Text"] || [n.role isEqualToString:@"Link"];
}

static NSArray *a11y_elements_of(NSArray<NSNumber *> *ids, id container) {
  NSMutableArray *out = [NSMutableArray arrayWithCapacity:ids.count];
  for (NSNumber *k in ids) {
    MBA11yElement *e = a11y_element_in(k.intValue, container);
    if (!e) continue;
    [out addObject:e];
    MBA11yNode *n = a11y_nodes[k];
    if (!n.kids.count || a11y_groups(n)) continue;
    // VoiceOver does not descend into a leaf. Expose independent words, and
    // links (a heading's, a cell's), alongside it, leaving table
    // relationships and screen bounds intact.
    for (NSNumber *child in a11y_shown_kids(n.nid))
      if (a11y_beside(a11y_nodes[child]) || [n.role isEqualToString:@"Text"])
        [out addObjectsFromArray:a11y_elements_of(@[child], container)];
  }
  return out;
}

static MBA11yElement *a11y_element(int nid) {
  MBA11yNode *n = a11y_nodes[@(nid)];
  if (!n || !nid || !the_view) return nil;
  int holder = a11y_shown_holder(n);
  if (a11y_beside(n) || [a11y_nodes[@(holder)].role isEqualToString:@"Text"]) {
    while (holder && !a11y_groups(a11y_nodes[@(holder)]))
      holder = a11y_shown_holder(a11y_nodes[@(holder)]);
  }
  return a11y_element_in(nid, holder ? (id)a11y_element(holder) : (id)the_view);
}

// what is asked of the node's widget, posted to the app
static void a11y_ask(MBA11yNode *n, NSString *action) {
  if (!n || !n.widget) return;
  NSData *json = [NSJSONSerialization dataWithJSONObject:@{@"id" : @(n.widget), @"action" : action} options:0 error:nil];
  if (json) mb_post("a11y", (const char *)json.bytes, json.length, NULL, 0);
}

@implementation MBA11yElement
- (MBA11yNode *)node {
  return a11y_nodes[@(self.nid)];
}
- (BOOL)isAccessibilityElement {
  MBA11yNode *n = self.node;
  return n && !a11y_groups(n);
}
- (NSArray *)accessibilityElements {
  MBA11yNode *n = self.node;
  return n && a11y_groups(n) ? a11y_elements_of(a11y_shown_kids(n.nid), self) : nil;
}
- (UIAccessibilityContainerType)accessibilityContainerType {
  NSString *r = self.node.role;
  if ([r isEqualToString:@"Listbox"] || [r isEqualToString:@"List"] || [r isEqualToString:@"Menu"] || [r isEqualToString:@"ScrollArea"] ||
      [r isEqualToString:@"Tree"])
    return UIAccessibilityContainerTypeList;
  if ([r isEqualToString:@"Navigation"] || [r isEqualToString:@"Region"] || [r isEqualToString:@"Form"])
    return UIAccessibilityContainerTypeLandmark;
  if ([r isEqualToString:@"Table"] || [r isEqualToString:@"Grid"]) return UIAccessibilityContainerTypeDataTable;
  return UIAccessibilityContainerTypeSemanticGroup;
}
- (NSString *)accessibilityLabel {
  MBA11yNode *n = self.node;
  return n.label.length ? n.label : nil;
}
- (NSString *)accessibilityValue {
  MBA11yNode *n = self.node;
  if (!n) return nil;
  NSString *adLabel = nil;
  if (n.activeDescendant > 0) {
    MBA11yNode *ad = a11y_nodes[@(n.activeDescendant)];
    if (ad && ad.label.length) adLabel = ad.label;
  }
  if (n.value.length && adLabel.length && ![n.value isEqualToString:adLabel]) {
    return [NSString stringWithFormat:@"%@, %@", n.value, adLabel];
  }
  if (n.value.length) return n.value;
  if (adLabel.length) return adLabel;
  if (n.range && n.high > n.low) return [NSString stringWithFormat:@"%.0f%%", (n.at - n.low) / (n.high - n.low) * 100.0];
  return nil;
}
- (NSString *)accessibilityHint {
  NSString *h = self.node.help;
  return h.length ? h : nil;
}
- (UIAccessibilityTraits)accessibilityTraits {
  MBA11yNode *n = self.node;
  if (!n) return UIAccessibilityTraitNone;
  static NSSet<NSString *> *buttons;
  if (!buttons)
    buttons = [NSSet setWithArray:@[
      @"Button", @"Checkbox", @"Switch", @"Radio", @"Tab", @"MenuItem", @"MenuItemCheckbox", @"MenuItemRadio",
      @"Option", @"TreeItem", @"GridCell"
    ]];
  NSString *r = n.role;
  UIAccessibilityTraits t = UIAccessibilityTraitNone;
  if ([buttons containsObject:r] || ([r isEqualToString:@"Combobox"] && !a11y_has(n.actions, 't')))
    t |= UIAccessibilityTraitButton;
  if ([r isEqualToString:@"Link"]) t |= UIAccessibilityTraitLink;
  if ([r isEqualToString:@"Heading"] || [r isEqualToString:@"ColumnHeader"] || [r isEqualToString:@"RowHeader"])
    t |= UIAccessibilityTraitHeader;
  if ([r isEqualToString:@"Image"]) t |= UIAccessibilityTraitImage;
  if ([r isEqualToString:@"Text"] || [r isEqualToString:@"Status"] || [r isEqualToString:@"Alert"] || [r isEqualToString:@"Timer"]) t |= UIAccessibilityTraitStaticText;
  if ([r isEqualToString:@"ProgressBar"] || [r isEqualToString:@"Meter"] || [r isEqualToString:@"Timer"]) t |= UIAccessibilityTraitUpdatesFrequently;
  if ([r isEqualToString:@"TabList"]) t |= UIAccessibilityTraitTabBar;
  if ([r isEqualToString:@"Slider"] || a11y_has(n.actions, 'i') || a11y_has(n.actions, 'd')) t |= UIAccessibilityTraitAdjustable;
  // (one checked or not: a toggle, on as it is checked)
  if (a11y_has(n.flags, 'c')) {
    if (@available(iOS 17.0, *)) {
      t |= UIAccessibilityTraitToggleButton;
    } else {
      t |= UIAccessibilityTraitButton;
    }
    if (a11y_has(n.flags, 'C')) t |= UIAccessibilityTraitSelected;
  }
  if (a11y_has(n.flags, 's') || a11y_has(n.flags, 'P')) t |= UIAccessibilityTraitSelected;
  if (a11y_has(n.flags, 'd')) t |= UIAccessibilityTraitNotEnabled;
  return t;
}
- (CGRect)accessibilityFrame {
  MBA11yNode *n = self.node;
  if (!n || !the_view) return CGRectZero;
  return UIAccessibilityConvertFrameToScreenCoordinates(a11y_rect(n), the_view);
}
- (BOOL)accessibilityViewIsModal {
  return a11y_has(self.node.flags, 'm');
}
- (BOOL)accessibilityActivate {
  MBA11yNode *n = self.node;
  if (!n || !a11y_has(n.actions, 'a')) return NO;
  a11y_ask(n, @"activate");
  return YES;
}
- (void)accessibilityIncrement {
  if (a11y_has(self.node.actions, 'i')) a11y_ask(self.node, @"increment");
}
- (void)accessibilityDecrement {
  if (a11y_has(self.node.actions, 'd')) a11y_ask(self.node, @"decrement");
}
- (BOOL)accessibilityPerformEscape {
  MBA11yNode *n = self.node;
  if (!n || !a11y_has(n.actions, 'x')) return NO;
  if (back_taken()) return YES;
  a11y_ask(n, @"dismiss");
  back_taken_at = mb_now_ms();
  return YES;
}
// Independent prose in a row is not an extra table column.
static NSArray<NSNumber *> *a11y_cells(int row) {
  NSMutableArray<NSNumber *> *cells = [NSMutableArray array];
  for (NSNumber *k in a11y_shown_kids(row))
    if (![a11y_nodes[k].role isEqualToString:@"Text"]) [cells addObject:k];
  return cells;
}

// a table (its container type DataTable) as UIKit reads one: its kids said Row its rows, each row's kids its cells
- (NSArray<NSNumber *> *)a11y_rows {
  NSMutableArray<NSNumber *> *out = [NSMutableArray array];
  NSString *r = self.node.role;
  if (![r isEqualToString:@"Table"] && ![r isEqualToString:@"Grid"]) return out;
  for (NSNumber *k in a11y_shown_kids(self.nid))
    if ([a11y_nodes[k].role isEqualToString:@"Row"]) [out addObject:k];
  return out;
}
- (NSUInteger)accessibilityRowCount {
  return [self a11y_rows].count;
}
- (NSUInteger)accessibilityColumnCount {
  NSUInteger most = 0;
  for (NSNumber *r in [self a11y_rows]) most = MAX(most, a11y_cells(r.intValue).count);
  return most;
}
- (id<UIAccessibilityContainerDataTableCell>)accessibilityDataTableCellElementForRow:(NSUInteger)row
                                                                              column:(NSUInteger)column {
  NSArray<NSNumber *> *rows = [self a11y_rows];
  if (row >= rows.count) return nil;
  NSArray<NSNumber *> *cells = a11y_cells(rows[row].intValue);
  return column < cells.count ? a11y_element(cells[column].intValue) : nil;
}
// a cell's place in its table: which of its row's kids it is, which of the table's rows its row is
- (NSRange)accessibilityRowRange {
  MBA11yNode *n = self.node;
  int row = n ? a11y_shown_holder(n) : 0;
  MBA11yNode *r = a11y_nodes[@(row)];
  int table = r ? a11y_shown_holder(r) : 0;
  NSUInteger at = table ? [[a11y_element(table) a11y_rows] indexOfObject:@(row)] : NSNotFound;
  return NSMakeRange(at == NSNotFound ? 0 : at, 1);
}
- (NSRange)accessibilityColumnRange {
  MBA11yNode *n = self.node;
  int row = n ? a11y_shown_holder(n) : 0;
  NSUInteger at = row ? [a11y_cells(row) indexOfObject:@(self.nid)] : NSNotFound;
  return NSMakeRange(at == NSNotFound ? 0 : at, 1);
}
@end

int32_t mb_host_a11y_on(void);

// The way back from a page that tells nothing to read (a picture alone, one still loading), read out in its place: a
// button in the corner, in the system's word for it. Without it one who has the app read out finds nothing there, nor
// does the system's back (go_back) anything to ask.
@interface MBBackElement : UIAccessibilityElement
@end
@implementation MBBackElement
- (NSString *)accessibilityLabel {
  return [[NSBundle bundleForClass:UIApplication.class] localizedStringForKey:@"Back" value:@"Back" table:nil];
}
- (UIAccessibilityTraits)accessibilityTraits {
  return UIAccessibilityTraitButton;
}
- (CGRect)accessibilityFrame {
  UIEdgeInsets clear = the_view.safeAreaInsets;
  return UIAccessibilityConvertFrameToScreenCoordinates(CGRectMake(clear.left, clear.top, 44, 44), the_view);
}
- (BOOL)accessibilityActivate {
  return go_back();
}
@end

// The view: no element itself, the container of the app's widgets (while something reads them out: what was told last
// is not there to be found once nothing does)
@interface MBView (A11y)
@end
@implementation MBView (A11y)
- (BOOL)isAccessibilityElement {
  return NO;
}
- (NSArray *)accessibilityElements {
  if (!a11y_nodes || !mb_host_a11y_on()) return nil;
  NSArray *told = a11y_elements_of(a11y_shown_kids(0), the_view);
  if (told.count || !back_cb || !back_on) return told;
  static MBBackElement *back;
  if (!back) back = [[MBBackElement alloc] initWithAccessibilityContainer:self];
  back.accessibilityContainer = self;
  return @[ back ];
}
@end

// INVAR_A11Y_SELFCHECK=1 (host_contract.sh ios a11y): the view's elements walked as VoiceOver walks them once told, each
// said ("A11Y node <role> <label>"), and the button named "A11YCHECK press" activated through its element
static BOOL a11y_selfcheck_done;
static void a11y_walk(NSArray *els, MBA11yElement **button) {
  for (MBA11yElement *e in els) {
    if (![e isKindOfClass:MBA11yElement.class]) continue;
    MBA11yNode *n = e.node;
    fprintf(stderr, "A11Y node %s %s%s\n", n.role.UTF8String, n.label.UTF8String, e.isAccessibilityElement ? "" : " (group)");
    if ([n.label isEqualToString:@"A11YCHECK press"]) *button = e;
    a11y_walk(e.accessibilityElements, button);
  }
}
static void a11y_selfcheck(void) {
  MBA11yElement *button = nil;
  a11y_walk(the_view.accessibilityElements, &button);
  if (!button) return;
  a11y_selfcheck_done = YES;
  fprintf(stderr, "A11Y button traits %llu activated %d\n", (unsigned long long)button.accessibilityTraits,
         [button accessibilityActivate]);
  fflush(stderr);
}

// Whether something reads the widgets out (@hostapi.a11y_on): VoiceOver or Switch Control running (a frame asked for as
// either comes on or goes)
int32_t mb_host_a11y_on(void) {
  if (!a11y_watched) {
    a11y_watched = YES;
    for (NSNotificationName name in @[
           UIAccessibilityVoiceOverStatusDidChangeNotification, UIAccessibilitySwitchControlStatusDidChangeNotification
         ]) {
      [NSNotificationCenter.defaultCenter addObserverForName:name object:nil queue:NSOperationQueue.mainQueue
                                                  usingBlock:^(NSNotification *note) {
                                                    (void)note;
                                                    mb_host_request_frame();
                                                  }];
    }
  }
  return UIAccessibilityIsVoiceOverRunning() || UIAccessibilityIsSwitchControlRunning() || invar_getenv("INVAR_A11Y_SELFCHECK") ? 1 : 0;
}

int32_t mb_host_screen_reader_on(void) {
  return mb_host_a11y_on();
}

// With nothing reading them out the app tells no widgets, so a page of its own has no element, and the system's back
// (go_back) finds nothing in the app to ask. This is what it finds then: a point in the corner under everything, that
// takes no touch, has no name and is said to respond to none. While VoiceOver or Switch Control runs, the app's own are
// there and this is no element: asked each time one is looked for, so it goes and comes back as they do.
@interface MBBackSpot : UIView
@end
@implementation MBBackSpot
- (BOOL)isAccessibilityElement {
  return !mb_host_a11y_on();
}
@end
static UIView *back_spot(void) {
  MBBackSpot *v = [[MBBackSpot alloc] initWithFrame:CGRectMake(0, 0, 1, 1)];
  v.userInteractionEnabled = NO;
  v.accessibilityRespondsToUserInteraction = NO;
  return v;
}

static NSString *a11y_unescape(NSString *s) {
  if (!s || [s rangeOfString:@"\\"].location == NSNotFound) return s ?: @"";
  NSUInteger len = s.length;
  NSMutableString *out = [NSMutableString stringWithCapacity:len];
  for (NSUInteger i = 0; i < len; i++) {
    unichar c = [s characterAtIndex:i];
    if (c == '\\' && i + 1 < len) {
      unichar nxt = [s characterAtIndex:i + 1];
      if (nxt == '\\') { [out appendString:@"\\"]; i++; continue; }
      if (nxt == 'n') { [out appendString:@"\n"]; i++; continue; }
      if (nxt == 'r') { [out appendString:@"\r"]; i++; continue; }
      if (nxt == 'u' && i + 5 < len &&
          [[s substringWithRange:NSMakeRange(i + 2, 4)].lowercaseString isEqualToString:@"001f"]) {
        [out appendString:@"\x1f"];
        i += 5;
        continue;
      }
    }
    [out appendFormat:@"%C", c];
  }
  return out;
}

// What the widgets are now (@hostapi.a11y_tree): an update of them (a11y.pion's head: the nodes that changed, each whole,
// and the focus), kept; one in nothing that holds it gone with what it holds; VoiceOver told what changed
void mb_host_a11y_tree(moonbit_string_t s) {
  NSString *all = mb_ns_from_string(s);
  NSArray<NSString *> *lines = [all componentsSeparatedByString:@"\n"];
  NSArray<NSString *> *head = [lines.firstObject componentsSeparatedByString:@"\x1f"];
  if (head.count < 3 || ![head[0] isEqualToString:@"T"]) return;
  BOOL full = [head[1] isEqualToString:@"1"];
  int next_focus = head[2].intValue;
  if (!a11y_nodes) a11y_nodes = [NSMutableDictionary dictionary];
  // (a part told to a host that has none: all of it asked for again)
  if (!full && !a11y_nodes.count) {
    static const char resend[] = "{\"action\":\"resend\"}";
    mb_post("a11y", resend, sizeof resend - 1, NULL, 0);
    return;
  }
  int prev_focus = a11y_focus;
  int prev_active = a11y_active_announced;
  if (full) {
    [a11y_nodes removeAllObjects];
    [a11y_elements removeAllObjects];
  }
  NSMutableArray<MBA11yNode *> *told = [NSMutableArray array];
  NSMutableSet<NSNumber *> *held = [NSMutableSet set];
  NSMutableArray<NSNumber *> *let_go = [NSMutableArray array];
  BOOL shape = full, changed = NO, modal = NO;
  for (NSUInteger i = 1; i < lines.count; i++) {
    NSArray<NSString *> *f = [lines[i] componentsSeparatedByString:@"\x1f"];
    if (f.count < 17 || ![f[0] isEqualToString:@"N"]) continue;
    MBA11yNode *n = [MBA11yNode new];
    n.nid = f[1].intValue, n.role = f[2], n.flags = f[3];
    n.rel = CGRectMake(f[4].doubleValue, f[5].doubleValue, f[6].doubleValue, f[7].doubleValue);
    n.label = a11y_unescape(f[8]), n.value = a11y_unescape(f[9]), n.help = a11y_unescape(f[10]);
    n.range = f[12].length > 0;
    n.low = f[11].doubleValue, n.at = f[12].doubleValue, n.high = f[13].doubleValue;
    n.actions = f[14], n.widget = f[15].intValue;
    n.kids = [NSMutableArray array];
    if (f[16].length)
      for (NSString *k in [f[16] componentsSeparatedByString:@","]) [n.kids addObject:@(k.intValue)];
    n.controls = f.count > 17 ? f[17].intValue : 0;
    n.activeDescendant = f.count > 18 ? f[18].intValue : 0;
    MBA11yNode *o = a11y_nodes[@(n.nid)];
    if (o) {
      n.parent = o.parent;
      // (all it held: those something told still holds are in `held`, passed over below; never looked for in its list,
      // which is as long)
      [let_go addObjectsFromArray:o.kids];
      if (![o.kids isEqualToArray:n.kids]) shape = YES;
      if (![o.label isEqualToString:n.label] || ![o.value isEqualToString:n.value] || ![o.flags isEqualToString:n.flags] ||
          o.at != n.at || o.controls != n.controls || o.activeDescendant != n.activeDescendant)
        changed = YES;
    } else {
      shape = YES;
      if (a11y_has(n.flags, 'm')) modal = YES;
    }
    a11y_nodes[@(n.nid)] = n;
    [told addObject:n];
    [held addObjectsFromArray:n.kids];
  }
  for (MBA11yNode *n in told)
    for (NSNumber *k in n.kids) a11y_nodes[k].parent = n.nid;
  // (one in nothing told holds: gone, with what it holds)
  while (let_go.count) {
    NSNumber *k = let_go.lastObject;
    [let_go removeLastObject];
    if ([held containsObject:k]) continue;
    MBA11yNode *n = a11y_nodes[k];
    if (!n) continue;
    if (a11y_has(n.flags, 'm')) modal = YES;
    [let_go addObjectsFromArray:n.kids];
    [a11y_nodes removeObjectForKey:k];
    [a11y_elements removeObjectForKey:k];
  }
  a11y_focus = next_focus;
  int cur_active = 0;
  if (a11y_focus > 0) {
    MBA11yNode *foc = a11y_nodes[@(a11y_focus)];
    if (foc && foc.activeDescendant > 0 && a11y_nodes[@(foc.activeDescendant)]) {
      cur_active = foc.activeDescendant;
    }
  }
  a11y_active_announced = cur_active;
  BOOL active_changed = cur_active > 0 && (cur_active != prev_active || a11y_focus != prev_focus);
  if (invar_getenv("INVAR_A11Y_SELFCHECK") && !a11y_selfcheck_done) dispatch_async(dispatch_get_main_queue(), ^{
      a11y_selfcheck();
    });
  if (!UIAccessibilityIsVoiceOverRunning() && !UIAccessibilityIsSwitchControlRunning()) return;
  if (modal) UIAccessibilityPostNotification(UIAccessibilityScreenChangedNotification, nil);
  else if (active_changed) {
    MBA11yElement *target_el = a11y_element(cur_active);
    UIAccessibilityPostNotification(UIAccessibilityLayoutChangedNotification, target_el);
    NSString *ad_label = a11y_nodes[@(cur_active)].label;
    if (ad_label.length) UIAccessibilityPostNotification(UIAccessibilityAnnouncementNotification, ad_label);
  } else if (shape || changed) UIAccessibilityPostNotification(UIAccessibilityLayoutChangedNotification, nil);
}

int32_t mb_host_system_dark(void) {
  // (the view's traits, which nothing overrides: the system's light or dark where the app is shown)
  UITraitCollection *t = the_view ? the_view.traitCollection : UITraitCollection.currentTraitCollection;
  return t.userInterfaceStyle == UIUserInterfaceStyleDark ? 1 : 0;
}

// Sharing out (@hostapi.share): the system's share sheet over the app, the words or the file (kept in a unique folder
// in the temporary directory, including 0-byte files and dotfiles). What comes in is the share extension's (shared_in).
static int32_t present_share_item(id item, BOOL isFile) {
  UIActivityViewController *sheet = [[UIActivityViewController alloc] initWithActivityItems:@[ item ] applicationActivities:nil];
  sheet.popoverPresentationController.sourceView = the_view;
  sheet.popoverPresentationController.sourceRect = CGRectMake(CGRectGetMidX(the_view.bounds), CGRectGetMidY(the_view.bounds), 1, 1);
  [the_controller presentViewController:sheet animated:YES completion:nil];
  say([NSString stringWithFormat:@"share: %s to the system's share sheet", isFile ? "a file" : "words"]);
  return 1;
}

int32_t mb_host_share_begin(moonbit_string_t name, moonbit_string_t mime) {
  (void)mime;
  NSString *rawName = mb_ns_from_string(name);
  if (!the_controller || !rawName.length) return 0;
  return mb_apple_share_stage_begin([NSTemporaryDirectory() stringByAppendingPathComponent:@"invar-shared"], rawName);
}

int32_t mb_host_share_append(int32_t handle, moonbit_bytes_t data) {
  return mb_apple_share_stage_append(handle, data, (size_t)Moonbit_array_length(data));
}

int32_t mb_host_share_finish(int32_t handle) {
  return mb_apple_share_stage_finish_async(handle, ^(NSString *path, NSString *name) {
    if (path && the_controller) {
      present_share_item([NSURL fileURLWithPath:path], YES);
      return;
    }
    if (path) dispatch_async(mb_apple_share_queue(), ^{ mb_apple_share_remove(path); });
    NSDictionary *failure = @{@"name": name, @"reason": path ? @"not_in_front" : @"stage_failed"};
    NSData *json = [NSJSONSerialization dataWithJSONObject:@{@"share_failed": failure} options:0 error:NULL];
    if (json) mb_post("system", (const char *)json.bytes, json.length, NULL, 0);
  });
}

void mb_host_share_end(int32_t handle) { mb_apple_share_stage_end(handle); }

int32_t mb_host_share(moonbit_string_t text, moonbit_string_t name, moonbit_string_t mime, moonbit_bytes_t data) {
  (void)mime;
  if (!the_controller) return 0;
  id item = mb_ns_from_string(text);
  int32_t n = Moonbit_array_length(data);
  NSString *rawName = mb_ns_from_string(name);
  BOOL isFile = rawName.length > 0;
  if (isFile) {
    NSString *baseDir = [NSTemporaryDirectory() stringByAppendingPathComponent:@"invar-shared"];
    NSString *p = mb_apple_stage_share_file(baseDir, rawName, data, n > 0 ? (size_t)n : 0);
    if (!p) return 0;
    item = [NSURL fileURLWithPath:p];
  }
  return present_share_item(item, isFile);
}

// What another app shared (@hostapi.shared_in): what the app's share extension kept for it (ios_share.m: the inbox in
// the app group's container its Info.plist names, InvarAppGroup; share-inbox/<when>/share.json and its files), the
// oldest first, looked for as the app starts and each time it comes to the front, taken whole and let go from the
// inbox; INVAR_SHARE_FILES (paths split by |, INVAR_SHARE_TEXT its words) for scripted runs, as on macOS.
static NSMutableArray<NSData *> *shared_files;
static BOOL share_look = YES;

static NSURL *share_inbox(void) {
  NSString *group = invar_info(NSBundle.mainBundle.infoDictionary, @"InvarAppGroup");
  if (![group isKindOfClass:NSString.class] || !group.length) return nil;
  NSURL *box = [NSFileManager.defaultManager containerURLForSecurityApplicationGroupIdentifier:group];
  return [box URLByAppendingPathComponent:@"share-inbox" isDirectory:YES];
}

static moonbit_string_t shared_said(NSDictionary *said) {
  NSData *j = [NSJSONSerialization dataWithJSONObject:said options:0 error:nil];
  return j ? mb_string_from_ns([[NSString alloc] initWithData:j encoding:NSUTF8StringEncoding]) : moonbit_make_string_raw(0);
}

moonbit_string_t mb_host_shared_in(void) {
  static int env_taken;
  const char *given = invar_getenv("INVAR_SHARE_FILES");
  if (!env_taken && given && *given) {
    env_taken = 1;
    shared_files = [NSMutableArray new];
    NSMutableArray *files = [NSMutableArray new];
    for (NSString *p in [@(given) componentsSeparatedByString:@"|"]) {
      NSData *d = p.length ? [NSData dataWithContentsOfFile:p] : nil;
      if (!d) continue;
      [shared_files addObject:d];
      [files addObject:@{@"name" : p.lastPathComponent, @"type" : @"", @"size" : @(d.length)}];
    }
    const char *words = invar_getenv("INVAR_SHARE_TEXT");
    if (files.count) {
      say([NSString stringWithFormat:@"shared in: %lu files", (unsigned long)files.count]);
      return shared_said(@{@"text" : words ? @(words) : @"", @"files" : files});
    }
  }
  if (!share_look) return moonbit_make_string_raw(0);
  NSURL *inbox = share_inbox();
  NSArray<NSURL *> *kept = inbox ? [NSFileManager.defaultManager contentsOfDirectoryAtURL:inbox includingPropertiesForKeys:nil options:0 error:nil] : nil;
  kept = [kept sortedArrayUsingComparator:^NSComparisonResult(NSURL *a, NSURL *b) { return [a.lastPathComponent compare:b.lastPathComponent options:NSNumericSearch]; }];
  for (NSURL *dir in kept) {
    NSData *j = [NSData dataWithContentsOfURL:[dir URLByAppendingPathComponent:@"share.json"]];
    // (one being written still: share.json comes last)
    if (!j) continue;
    NSDictionary *said = [NSJSONSerialization JSONObjectWithData:j options:0 error:nil];
    shared_files = [NSMutableArray new];
    NSDictionary *out = mb_ios_build_shared_in_payload(dir, said, shared_files);
    [NSFileManager.defaultManager removeItemAtURL:dir error:nil];
    if (!out) continue;
    NSString *text = [out[@"text"] isKindOfClass:NSString.class] ? out[@"text"] : @"";
    NSArray *files = [out[@"files"] isKindOfClass:NSArray.class] ? out[@"files"] : @[];
    NSArray *missing = [out[@"missing"] isKindOfClass:NSArray.class] ? out[@"missing"] : @[];
    say([NSString stringWithFormat:@"shared in: %lu characters, %lu files, %lu missing",
                                   (unsigned long)text.length, (unsigned long)files.count, (unsigned long)missing.count]);
    return shared_said(out);
  }
  share_look = NO;
  return moonbit_make_string_raw(0);
}

moonbit_bytes_t mb_host_shared_in_file(int32_t i) {
  if (i < 0 || i >= (int32_t)shared_files.count) return moonbit_make_bytes(0, 0);
  NSData *d = shared_files[i];
  moonbit_bytes_t out = moonbit_make_bytes((int32_t)d.length, 0);
  if (d.length) memcpy(out, d.bytes, d.length);
  shared_files[i] = [NSData data];
  return out;
}

// Updates (@hostapi.app_version, update_fetch, update_apply, update_state): the build (its Info.plist's CFBundleVersion, the
// build's number as Android's versionCode is: scripts/ios.sh), which the app shows and tells; it does not update
// itself here (the App Store's, TestFlight's).
int32_t mb_host_app_version(void) {
  return (int32_t)[NSBundle.mainBundle.infoDictionary[@"CFBundleVersion"] integerValue];
}
// A package for the system's installer (@hostapi.install_package): none here, said on the system channel (system.pion).
void mb_host_install_package(moonbit_string_t name, moonbit_bytes_t data) {
  NSDictionary *said = @{@"install" : @{@"name" : mb_ns_from_string(name), @"error" : @"unsupported"}};
  NSData *json = [NSJSONSerialization dataWithJSONObject:said options:0 error:NULL];
  if (json) mb_post("system", (const char *)json.bytes, json.length, NULL, 0);
}
int32_t mb_host_install_package_begin(moonbit_string_t name) {
  mb_host_install_package(name, NULL);
  return 0;
}
int32_t mb_host_install_package_append(int32_t handle, moonbit_bytes_t data) {
  (void)handle; (void)data; return 0;
}
void mb_host_install_package_finish(int32_t handle) { (void)handle; }
void mb_host_install_package_end(int32_t handle) { (void)handle; }


void mb_host_update_fetch(moonbit_string_t url, moonbit_string_t sha256, double size, moonbit_string_t name, int32_t now,
                          moonbit_string_t delta) {
  (void)url; (void)sha256; (void)size; (void)name; (void)now; (void)delta;
}
void mb_host_update_apply(moonbit_string_t said) { (void)said; }
moonbit_string_t mb_host_update_state(void) { return moonbit_make_string_raw(0); }
void mb_host_update_mark_ready(void) {}

// Turned sideways for a film (@hostapi.set_sideways, as Android's requested orientation): the scene asked to turn on
// its side (either way the phone is held), and back upright.
void mb_host_set_sideways(int32_t on) {
  int32_t next = on != 0 ? 1 : 0;
  void (^apply)(void) = ^{
    int32_t changed = mb_ios_orientation_set_sideways(&orientation_state, next);
    MBController *c = the_controller;
    if (!c || !changed) return;
    c.sideways = next != 0;
    [c setNeedsUpdateOfSupportedInterfaceOrientations];
    [c setNeedsStatusBarAppearanceUpdate];
    [c setNeedsUpdateOfHomeIndicatorAutoHidden];
    UIWindowScene *scene = c.viewIfLoaded.window.windowScene;
    if (scene) {
      UIWindowSceneGeometryPreferencesIOS *g = [[UIWindowSceneGeometryPreferencesIOS alloc]
          initWithInterfaceOrientations:[c held]];
      [scene requestGeometryUpdateWithPreferences:g
                                     errorHandler:^(NSError *e) { say([NSString stringWithFormat:@"sideways: %@", e]); }];
    }
  };
  if ([NSThread isMainThread]) {
    apply();
  } else {
    dispatch_async(dispatch_get_main_queue(), apply);
  }
}

// An iPhone let turn as held, or upright only again (@hostapi.set_turnable, as Android's user rotation): whether it is
// one held upright (not an iPad).
int32_t mb_host_set_turnable(int32_t on) {
  int32_t next = on != 0 ? 1 : 0;
  void (^apply)(void) = ^{
    int32_t changed = mb_ios_orientation_set_turnable(&orientation_state, next);
    MBController *c = the_controller;
    if (!c || !changed) return;
    c.turnable = next != 0;
    [c setNeedsUpdateOfSupportedInterfaceOrientations];
    // upright again as it is let go, if it was turned
    if (!next && !c.sideways) {
      UIWindowScene *scene = c.viewIfLoaded.window.windowScene;
      if (scene) {
        UIWindowSceneGeometryPreferencesIOS *g = [[UIWindowSceneGeometryPreferencesIOS alloc]
            initWithInterfaceOrientations:[c held]];
        [scene requestGeometryUpdateWithPreferences:g
                                       errorHandler:^(NSError *e) { say([NSString stringWithFormat:@"turnable: %@", e]); }];
      }
    }
  };
  if ([NSThread isMainThread]) {
    MBController *c = the_controller;
    UITraitCollection *t = c ? c.traitCollection : UITraitCollection.currentTraitCollection;
    int32_t phone = t.userInterfaceIdiom != UIUserInterfaceIdiomPad ? 1 : 0;
    if (c) atomic_store_explicit(&ios_is_phone_cached, phone, memory_order_release);
    apply();
    return phone;
  }
  dispatch_async(dispatch_get_main_queue(), apply);
  int32_t cached = atomic_load_explicit(&ios_is_phone_cached, memory_order_acquire);
  return cached >= 0 ? cached : 1;
}

// Explicitly hide or restore the status bar and Home indicator auto-hide (@hostapi.set_system_bars_hidden)
// without forcing landscape orientation (`set_sideways`).
void mb_host_set_system_bars_hidden(int32_t hidden) {
  int32_t next = hidden != 0 ? 1 : 0;
  void (^apply)(void) = ^{
    int32_t changed = mb_ios_orientation_set_system_bars_hidden(&orientation_state, next);
    MBController *c = the_controller;
    if (!c || !changed) return;
    c.systemBarsHidden = next != 0;
    [c setNeedsStatusBarAppearanceUpdate];
    [c setNeedsUpdateOfHomeIndicatorAutoHidden];
  };
  if ([NSThread isMainThread]) {
    apply();
  } else {
    dispatch_async(dispatch_get_main_queue(), apply);
  }
}

// The app drawn dark or light (@hostapi.set_dark): what shows under the status bar and the home indicator (the app's view
// is inside the safe area) the dark page's ground or the light one's, the status bar's words over it to match.
void mb_host_set_dark(int32_t dark) {
  int next = dark != 0 ? 1 : 0;
  void (^apply)(void) = ^{
    dark_explicit = next;
    MBController *c = the_controller;
    if (c) [c applyDark:next != 0];
    ios_capture_shield_refresh_all_main();
  };
  if ([NSThread isMainThread]) {
    apply();
  } else {
    dispatch_async(dispatch_get_main_queue(), apply);
  }
}

// Notifications (notify.pion), as the Android host shows them: the system's (UNUserNotificationCenter), one
// request per tag (a newer one with the same tag replaces it), what it opens in its userInfo, a tap bringing the app to
// the front with that (the center's delegate, set as the app starts: a tap that launched it comes too); shown while the
// app is in front as well (the app decides what to show). Each is also kept (one per tag) and said on the log: its tag
// and how long its title and body are (NOTICE <tag>\ttitle=<n>\tbody=<n>, in UTF-16 code units), never its words,
// which are the person's (say: the system's log, which keeps what it is told); a scripted or driven run (INVAR_SCRIPT,
// INVAR_DRIVE, INVAR_DRIVE_B64) says them (NOTICE <tag>\t<title>\t<body>), as a scripted run taps one by its words
// (drive 6), which gives the app what it opens as a tap would. Pushes are APNs': the token asked for as the app starts
// (an app signed without the aps-environment entitlement gets none, and has no pushes), given to the app as
// `push_token`, `push_service` saying which of APNs' servers knows it ("apns", "apns-sandbox": a development build's).
// The system shows a push itself, the app in front or not; in front it shows nothing, as the app's own notices say it
// there (Android shows pushes only behind too), and a tap opens what the push says (its url and seq, as Android's
// Push.java does).
static NSMutableArray<NSArray<NSString *> *> *notices;
static NSString *notice_opened = @"";
static NSString *push_token = @"";
// what the system allows: 5 pending initial refresh, 1 granted, 2 denied, 3 not asked; the answer to an ask: -1 none, 0, 1
static _Atomic int32_t notice_allowed = 5;
static _Atomic int32_t notice_answered = -1;
// Only accessed on notice_queue().
static uint64_t notice_perm_seq = 0;

static dispatch_queue_t notice_queue(void) {
  static dispatch_queue_t q;
  static dispatch_once_t once;
  dispatch_once(&once, ^{
    dispatch_queue_attr_t attr = dispatch_queue_attr_make_with_autorelease_frequency(
        DISPATCH_QUEUE_SERIAL, DISPATCH_AUTORELEASE_FREQUENCY_WORK_ITEM);
    attr = dispatch_queue_attr_make_with_qos_class(attr, QOS_CLASS_UTILITY, 0);
    q = dispatch_queue_create("invar.notice", attr);
  });
  return q;
}

static void notice_drop(NSString *tag) {
  NSIndexSet *at = [notices indexesOfObjectsPassingTest:^BOOL(NSArray<NSString *> *n, NSUInteger i, BOOL *stop) {
    return [n[0] isEqualToString:tag];
  }];
  [notices removeObjectsAtIndexes:at];
}

@interface MBNoticeDelegate : NSObject <UNUserNotificationCenterDelegate>
@end
@implementation MBNoticeDelegate
- (void)userNotificationCenter:(UNUserNotificationCenter *)center
       willPresentNotification:(UNNotification *)notification
         withCompletionHandler:(void (^)(UNNotificationPresentationOptions))done {
  if ([notification.request.trigger isKindOfClass:UNPushNotificationTrigger.class]) {
    done(UNNotificationPresentationOptionNone);
    return;
  }
  done(UNNotificationPresentationOptionBanner | UNNotificationPresentationOptionList | UNNotificationPresentationOptionSound);
}
- (void)userNotificationCenter:(UNUserNotificationCenter *)center
    didReceiveNotificationResponse:(UNNotificationResponse *)response
             withCompletionHandler:(void (^)(void))done {
  NSDictionary *info = response.notification.request.content.userInfo;
  NSString *opens = info[@"opens"];
  // a push's: what it is about, as a notice the app shows opens it (its url, a line, the message's seq)
  if (![opens isKindOfClass:NSString.class] && [info[@"url"] isKindOfClass:NSString.class]) {
    NSString *seq = [info[@"seq"] isKindOfClass:NSString.class] ? info[@"seq"] : @"";
    opens = [NSString stringWithFormat:@"%@\n%@", info[@"url"], seq];
  }
  NSString *tag = response.notification.request.identifier;
  dispatch_async(dispatch_get_main_queue(), ^{
    if ([opens isKindOfClass:NSString.class]) notice_opened = opens;
    notice_drop(tag);
    say([NSString stringWithFormat:@"NOTICE TAP %@", tag]);
    mb_host_outside(MB_OUTSIDE_NOTICE, 0, 0);
    [the_view requestFrame];
  });
  done();
}
@end

// What the system allows, asked again (as the app comes to the front: it may have changed in the system's settings).
static void notice_refresh(void) {
  dispatch_async(notice_queue(), ^{
    uint64_t seq = ++notice_perm_seq;
    [[UNUserNotificationCenter currentNotificationCenter] getNotificationSettingsWithCompletionHandler:^(UNNotificationSettings *s) {
      int32_t next;
      switch (s.authorizationStatus) {
        case UNAuthorizationStatusNotDetermined: next = 3; break;
        case UNAuthorizationStatusDenied: next = 2; break;
        default: next = 1; break;
      }
      dispatch_async(notice_queue(), ^{
        if (seq != notice_perm_seq) return;
        int32_t was = notice_allowed;
        notice_allowed = next;
        if (was != next) dispatch_async(dispatch_get_main_queue(), ^{ [the_view requestFrame]; });
      });
    }];
  });
}

// As the app starts (MBAppDelegate): the center's delegate, and what it allows.
static void notice_start(void) {
  static MBNoticeDelegate *delegate;
  delegate = [MBNoticeDelegate new];
  [UNUserNotificationCenter currentNotificationCenter].delegate = delegate;
  notice_refresh();
  [[NSNotificationCenter defaultCenter] addObserverForName:UIApplicationDidBecomeActiveNotification object:nil queue:nil
                                                usingBlock:^(NSNotification *n) { notice_refresh(); }];
  // (asked each start, as Apple wants: the token may have changed; shown or not is the system's settings' say)
  [UIApplication.sharedApplication registerForRemoteNotifications];
}

static void push_got(NSData *token) {
  NSMutableString *hex = [NSMutableString stringWithCapacity:token.length * 2];
  const uint8_t *b = token.bytes;
  for (NSUInteger i = 0; i < token.length; i++) [hex appendFormat:@"%02x", b[i]];
  if ([hex isEqualToString:push_token]) return;
  say(@"push: a token");
  push_token = hex;
  [the_view requestFrame];
}

// Which of APNs' servers knows the token: the sandbox's for a build its profile says is a development one (the
// aps-environment of embedded.mobileprovision: an App Store or TestFlight build's says production, or has none).
static NSString *push_service(void) {
  static NSString *service;
  if (service) return service;
  service = @"apns";
  NSString *path = [NSBundle.mainBundle pathForResource:@"embedded" ofType:@"mobileprovision"];
  NSString *text = path ? [[NSString alloc] initWithData:[NSData dataWithContentsOfFile:path] encoding:NSISOLatin1StringEncoding] : nil;
  NSRange key = text ? [text rangeOfString:@"<key>aps-environment</key>"] : NSMakeRange(NSNotFound, 0);
  if (key.location != NSNotFound) {
    NSRange rest = NSMakeRange(NSMaxRange(key), MIN((NSUInteger)64, text.length - NSMaxRange(key)));
    if ([text rangeOfString:@"<string>development</string>" options:0 range:rest].location != NSNotFound) service = @"apns-sandbox";
  }
  return service;
}

void mb_host_notice_show(moonbit_string_t channel, moonbit_string_t tag, moonbit_string_t title, moonbit_string_t body,
                         moonbit_string_t opens, int32_t silent) {
  (void)channel;  // one kind of notification here: the system's settings list the app's, not channels
  if (!notices) notices = [NSMutableArray array];
  NSString *t = mb_ns_from_string(tag);
  notice_drop(t);
  NSArray<NSString *> *n = @[ t, mb_ns_from_string(title), mb_ns_from_string(body), mb_ns_from_string(opens) ];
  [notices addObject:n];
  if (invar_getenv("INVAR_SCRIPT") || invar_getenv("INVAR_DRIVE") || invar_getenv("INVAR_DRIVE_B64"))
    say([NSString stringWithFormat:@"NOTICE %@\t%@\t%@", n[0], n[1], n[2]]);
  else
    say([NSString stringWithFormat:@"NOTICE %@\ttitle=%lu\tbody=%lu", n[0], (unsigned long)n[1].length,
                                   (unsigned long)n[2].length]);
  NSString *tid = [t copy];
  NSString *titleCopy = [n[1] copy];
  NSString *bodyCopy = [n[2] copy];
  NSString *opensCopy = [n[3] copy];
  dispatch_async(notice_queue(), ^{
    UNMutableNotificationContent *c = [UNMutableNotificationContent new];
    c.title = titleCopy;
    c.body = bodyCopy;
    c.sound = silent ? nil : UNNotificationSound.defaultSound;
    c.userInfo = @{@"opens" : opensCopy};
    // the same identifier: the system replaces the one shown
    UNNotificationRequest *r = [UNNotificationRequest requestWithIdentifier:tid content:c trigger:nil];
    [[UNUserNotificationCenter currentNotificationCenter] addNotificationRequest:r withCompletionHandler:^(NSError *e) {
      if (e) say([NSString stringWithFormat:@"NOTICE NOT SHOWN %@: %@", tid, e.localizedDescription]);
    }];
  });
}

void mb_host_notice_cancel(moonbit_string_t tag) {
  NSString *t = mb_ns_from_string(tag);
  NSUInteger before = notices.count;
  notice_drop(t);
  if (notices.count < before) say([NSString stringWithFormat:@"NOTICE CANCEL %@", t]);
  NSString *tid = [t copy];
  dispatch_async(notice_queue(), ^{
    UNUserNotificationCenter *center = [UNUserNotificationCenter currentNotificationCenter];
    [center removeDeliveredNotificationsWithIdentifiers:@[ tid ]];
    [center removePendingNotificationRequestsWithIdentifiers:@[ tid ]];
    // a push the system showed is not under the tag: its identifier is the push's collapse id (a digest of the tag), and
    // the tag is its thread and its payload's `tag`
    [center getDeliveredNotificationsWithCompletionHandler:^(NSArray<UNNotification *> *shown) {
      NSMutableArray<NSString *> *gone = [NSMutableArray array];
      for (UNNotification *n in shown) {
        UNNotificationContent *c = n.request.content;
        id said = c.userInfo[@"tag"];
        if ([c.threadIdentifier isEqualToString:tid] || ([said isKindOfClass:NSString.class] && [said isEqualToString:tid]))
          [gone addObject:n.request.identifier];
      }
      if (gone.count) [center removeDeliveredNotificationsWithIdentifiers:gone];
    }];
  });
}

// 0: what the system allows (1 granted, 2 denied, 3 not asked, 0 not known yet); 1: asked (the system's alert), when
// it was never asked: 1, else 0; 2: its answer, once (1 allowed, 0 refused, -1 none); 3: the Settings app's page of the
// app's notifications opened (1; before iOS 15.4 the app's page); 4: the app's number shown on its icon (1: the home
// screen's badge, mb_host_set_badge).
int32_t mb_host_notice_state(int32_t what) {
  if (what == 0) return notice_allowed;
  if (what == 4) return 1;
  if (what == 2) {
    int32_t a = notice_answered;
    if (a >= 0) notice_answered = -1;
    return a;
  }
  if (what == 3) {
    NSString *where = UIApplicationOpenSettingsURLString;
    if (@available(iOS 15.4, *)) where = UIApplicationOpenNotificationSettingsURLString;
    dispatch_async(dispatch_get_main_queue(), ^{
      [UIApplication.sharedApplication openURL:[NSURL URLWithString:where] options:@{} completionHandler:nil];
    });
    return 1;
  }
  if (what != 1) return 0;
  if (notice_allowed != 3) return 0;
  UNAuthorizationOptions o = UNAuthorizationOptionAlert | UNAuthorizationOptionSound | UNAuthorizationOptionBadge;
  dispatch_async(notice_queue(), ^{
    [[UNUserNotificationCenter currentNotificationCenter] requestAuthorizationWithOptions:o
                                                                        completionHandler:^(BOOL granted, NSError *e) {
      (void)e;
      dispatch_async(notice_queue(), ^{
        ++notice_perm_seq;
        notice_allowed = granted ? 1 : 2;
        notice_answered = granted ? 1 : 0;
        dispatch_async(dispatch_get_main_queue(), ^{ [the_view requestFrame]; });
      });
    }];
  });
  return 1;
}

// 0: a notification tapped, once; 1: the APNs token ("" none yet); 2: the push service that knows it.
moonbit_string_t mb_host_notice_text(int32_t what) {
  if (what == 1) return mb_string_from_ns(push_token);
  if (what == 2) return mb_string_from_ns(push_token.length ? push_service() : @"");
  if (what != 0) return mb_string_from_ns(@"");
  NSString *o = notice_opened;
  notice_opened = @"";
  return mb_string_from_ns(o);
}

static int32_t notice_drive(int tap, NSString *words) {
  NSArray<NSString *> *found = nil;
  for (NSArray<NSString *> *n in notices) {
    if ([n[1] containsString:words] || [n[2] containsString:words]) {
      found = n;
      break;
    }
  }
  if (!found) return 0;
  if (!tap) return 1;
  notice_opened = found[3];
  NSString *tid = [found[0] copy];
  say([NSString stringWithFormat:@"NOTICE TAP %@", tid]);
  [notices removeObject:found];
  dispatch_async(notice_queue(), ^{
    [[UNUserNotificationCenter currentNotificationCenter] removeDeliveredNotificationsWithIdentifiers:@[ tid ]];
  });
  [the_view requestFrame];
  return 1;
}

// A scripted run's input (packages/ui/src/drive.pion), sent as the system sends it: the keyboard's calls on the view (insertText,
// setMarkedText, its return key, deleteBackward), the edit menu's paste (the clipboard read there), the app's picture
// saved, a notification kept here tapped or looked for.
int32_t mb_host_drive(int32_t kind, moonbit_string_t text) {
  MBView *v = the_view;
  NSString *s = mb_ns_from_string(text);
  switch (kind) {
    case 0: [v insertText:s]; break;
    case 1: [v setMarkedText:s selectedRange:NSMakeRange(s.length, 0)]; break;
    case 2: [v insertText:@"\n"]; break;
    case 3: [v paste:nil]; break;
    case 4: {
      int ok = mb_render_snapshot(s.fileSystemRepresentation);
      say([NSString stringWithFormat:@"SHOT %@ %s", s, ok ? "ok" : "failed"]);
      break;
    }
    case 5: [v deleteBackward]; break;
    case 6:
    case 7: return notice_drive(kind == 6, s);
    default: return 0;
  }
  [v requestFrame];
  return 1;
}

moonbit_string_t mb_host_env(moonbit_string_t name) {
  const char *v = invar_getenv(mb_ns_from_string(name).UTF8String);
  return mb_string_from_ns(v ? [NSString stringWithUTF8String:v] ?: @"" : @"");
}

// The desktop's window and pointer (@hostapi.window_setup, window_drag, set_cursor): no window to size or move here,
// no pointer to shape. (window_inset reports iPadOS 26+ windowed top-left controls below.)
// The window held till the app shows it (@hostapi.window_hold): the system shows the app's own here, as it opens.
void mb_host_window_hold(void) {}
void mb_host_window_show(void) {}
void mb_host_window_center(void) {}
void mb_host_window_hide(void) {}
void mb_host_window_set_frame(int32_t wid, double x, double y, double w, double h) {
  (void)wid; (void)x; (void)y; (void)w; (void)h;
}
void mb_host_window_set_visible(int32_t wid, int32_t visible) { (void)wid; (void)visible; }
int32_t mb_host_screen_work_area(int32_t wid, double *out4) {
  (void)wid; (void)out4;
  return 0;
}
int32_t mb_host_screen_full_bounds(int32_t wid, double *out4) {
  (void)wid; (void)out4;
  return 0;
}
void mb_host_window_set_level(int32_t wid, int32_t level) { (void)wid; (void)level; }
void mb_host_window_set_ignores_mouse(int32_t wid, int32_t ignores) { (void)wid; (void)ignores; }
// Primary window (wid == 0) app-switcher privacy overlay (QA1838): synchronously covers the scene
// with a dedicated opaque UIWindow at UIWindowLevelAlert + 1000 (3000, above ordinary app scene
// windows including fullscreen WKWebView and presented controllers, but not higher custom-level
// windows such as 5000 or UIRemoteKeyboardWindow at 10000001) on sceneWillResignActive: /
// sceneDidEnterBackground:, and hides it on sceneDidBecomeActive:. Intended for background /
// App Switcher snapshots; does not block foreground screenshots, screen recording, or AirPlay.
int32_t mb_host_window_set_exclude_from_capture(int32_t wid, int32_t exclude) {
  if (!mb_ios_capture_shield_valid_wid(wid)) return 0;
  BOOL on_main = NSThread.isMainThread;
  if (mb_ios_capture_shield_hub_set_desired(&ios_capture_shield_hub, exclude, on_main ? 1 : 0)) {
    if (on_main) {
      ios_capture_shield_sync_all_main();
    } else {
      dispatch_async(dispatch_get_main_queue(), ^{
        ios_capture_shield_sync_all_main();
      });
    }
  }
  return 1;
}
void mb_host_window_set_hit_rects(int32_t wid, const double *rects, int32_t count) {
  (void)wid; (void)rects; (void)count;
}
int32_t mb_host_display_capture(int32_t wid, int32_t layer_id, int32_t max_dim) {
  (void)wid; (void)layer_id; (void)max_dim;
  return 0;
}
int32_t mb_host_screen_work_area_at_cursor(double *out4) {
  (void)out4;
  return 0;
}
int32_t mb_host_screen_full_bounds_at_cursor(double *out4) {
  (void)out4;
  return 0;
}
int32_t mb_host_display_capture_at_cursor(int32_t layer_id, int32_t max_dim) {
  (void)layer_id; (void)max_dim;
  return 0;
}
void mb_host_set_dock_visible(int32_t visible) { (void)visible; }
void mb_host_set_hide_to_tray(int32_t enabled) { (void)enabled; }
void mb_not_built_in(NSString *flag) {
  static NSMutableSet<NSString *> *said;
  static dispatch_once_t once;
  dispatch_once(&once, ^{ said = [NSMutableSet new]; });
  @synchronized(said) {
    if ([said containsObject:flag]) return;
    [said addObject:flag];
  }
  NSLog(@"invar: built without %@ (docs/upgrade/ios-privacy.md)", flag);
}
// Leave to use the microphone (kind 0) and the camera (1), each only where it is built in (apple.h): else unsupported,
// 0. The microphone's is the audio session's, as apple_mic.h asks it: asked of AVCaptureDevice, it would name the
// camera's class in an app that has the microphone alone.
static BOOL permission_here(int32_t kind) {
  if (kind == 0 && !INVAR_IOS_MIC) mb_not_built_in(@"INVAR_IOS_MIC");
  if (kind == 1 && !INVAR_IOS_CAMERA) mb_not_built_in(@"INVAR_IOS_CAMERA");
  return (kind == 0 && INVAR_IOS_MIC) || (kind == 1 && INVAR_IOS_CAMERA);
}
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"  // (AVAudioApplication's from iOS 17 on)
int32_t mb_host_permission_status(int32_t kind, moonbit_string_t target) {
  (void)target;
  if (!permission_here(kind)) return 0;
  if (invar_getenv("INVAR_SCRIPT") || invar_getenv("INVAR_DRIVE") || invar_getenv("INVAR_DRIVE_B64")) return 0;
#if INVAR_IOS_MIC
  if (kind == 0) {
    switch (AVAudioSession.sharedInstance.recordPermission) {
      case AVAudioSessionRecordPermissionUndetermined: return 1;
      case AVAudioSessionRecordPermissionDenied: return 2;
      case AVAudioSessionRecordPermissionGranted: return 4;
      default: return 0;
    }
  }
#endif
#if INVAR_IOS_CAMERA
  if (kind == 1) {
    switch ([AVCaptureDevice authorizationStatusForMediaType:AVMediaTypeVideo]) {
      case AVAuthorizationStatusNotDetermined: return 1;
      case AVAuthorizationStatusDenied: return 2;
      case AVAuthorizationStatusRestricted: return 3;
      case AVAuthorizationStatusAuthorized: return 4;
      default: return 0;
    }
  }
#endif
  return 0;
}
// (the system's own alert; `answered` on any thread)
static void permission_ask(int32_t kind, void (^answered)(BOOL)) {
#if INVAR_IOS_MIC
  if (kind == 0) [AVAudioSession.sharedInstance requestRecordPermission:answered];
#endif
#if INVAR_IOS_CAMERA
  if (kind == 1) [AVCaptureDevice requestAccessForMediaType:AVMediaTypeVideo completionHandler:answered];
#endif
}
#pragma clang diagnostic pop
int32_t mb_host_permission_open_settings(int32_t kind) {
  if (!permission_here(kind)) return 0;
  if (invar_getenv("INVAR_SCRIPT") || invar_getenv("INVAR_DRIVE") || invar_getenv("INVAR_DRIVE_B64")) return 1;
  NSURL *url = [NSURL URLWithString:UIApplicationOpenSettingsURLString];
  if (!url) return 0;
  [UIApplication.sharedApplication openURL:url options:@{} completionHandler:nil];
  return 1;
}
int32_t mb_host_permission_request(int32_t kind, moonbit_string_t target) {
  if (!permission_here(kind)) return 0;
  if (invar_getenv("INVAR_SCRIPT") || invar_getenv("INVAR_DRIVE") || invar_getenv("INVAR_DRIVE_B64")) return 1;
  int32_t st = mb_host_permission_status(kind, target);
  if (st == 4) return 1;
  NSString *usageKey = (kind == 0) ? @"NSMicrophoneUsageDescription" : @"NSCameraUsageDescription";
  id descVal = [NSBundle.mainBundle objectForInfoDictionaryKey:usageKey];
  BOOL hasUsage = [descVal isKindOfClass:NSString.class] && ((NSString *)descVal).length > 0;
  if (st == 1 && hasUsage) {
    permission_ask(kind, ^(BOOL granted) {
      (void)granted;
      dispatch_async(dispatch_get_main_queue(), ^{
        char buf[64];
        int n = snprintf(buf, sizeof buf, "{\"permission_changed\":%d}", kind);
        if (n > 0 && (size_t)n < sizeof buf) mb_post("system", buf, (size_t)n, NULL, 0);
        mb_host_request_frame();
      });
    });
    return 1;
  }
  return mb_host_permission_open_settings(kind);
}
void mb_host_set_window_close(int32_t (*f)(int32_t)) { (void)f; }
void mb_host_set_before_quit(int32_t (*f)(void)) { (void)f; }

void mb_host_window_setup(double min_w, double min_h, double w, double h, int32_t inset) {
  (void)min_w; (void)min_h; (void)w; (void)h; (void)inset;
}
int32_t mb_host_window_backdrop_supported(void) { return 0; }
int32_t mb_host_set_window_backdrop(int32_t kind) { return kind <= 0 ? 1 : 0; }
int32_t mb_host_set_window_backdrop_rect(double x, double y, double w, double h, double radius) {
  (void)radius;
  if (x - x != 0.0 || y - y != 0.0 || w - w != 0.0 || h - h != 0.0) return 0;
  return !(w > 0.0 && h > 0.0) ? 1 : 0;
}
int32_t mb_host_set_window_backdrop_appearance(int32_t code) {
  (void)code;
  return 0;
}
int32_t mb_host_set_window_backdrop_opacity(double opacity) {
  (void)opacity;
  return 0;
}
// Whether iPadOS 26+ draws its windowed controls ("traffic lights") in the app's top-left corner (LTR only; RTL places
// them at the top right and returns 0 for now). Raw safeAreaInsets stay unchanged when this returns 1, so
// ui::window_keys_left() reserves space without double-insetting.
int32_t mb_host_window_inset(void) {
#ifdef __IPHONE_26_0
  if (@available(iOS 26.0, *)) {
    UIView *v = the_controller ? the_controller.viewIfLoaded : nil;
    if (!v || !v.window || ![v respondsToSelector:@selector(edgeInsetsForLayoutRegion:)]) return 0;
    UIEdgeInsets sa = v.safeAreaInsets;
    UIEdgeInsets regH = [v edgeInsetsForLayoutRegion:
        [UIViewLayoutRegion safeAreaLayoutRegionWithCornerAdaptation:UIViewLayoutRegionAdaptivityAxisHorizontal]];
    UIEdgeInsets regV = [v edgeInsetsForLayoutRegion:
        [UIViewLayoutRegion safeAreaLayoutRegionWithCornerAdaptation:UIViewLayoutRegionAdaptivityAxisVertical]];
    MBIOSEdgeInsets msa = { sa.top, sa.left, sa.bottom, sa.right };
    MBIOSEdgeInsets mh = { regH.top, regH.left, regH.bottom, regH.right };
    MBIOSEdgeInsets mv = { regV.top, regV.left, regV.bottom, regV.right };
    return mb_ios_window_has_top_left_controls(msa, mh, mv);
  }
#endif
  return 0;
}
// A window filling the screen (@hostapi.full_screen): not one of this host's.
int32_t mb_host_full_screen(void) { return 0; }
void mb_host_set_full_screen(int32_t on) { (void)on; }
void mb_host_window_buttons_down(double by, double ms) { (void)by; (void)ms; }
void mb_host_window_buttons_down_for(int32_t wid, double by, double ms) { (void)wid; (void)by; (void)ms; }
void mb_host_window_drag(void) {}
int32_t mb_host_start_file_drag(const uint8_t *paths_nul, int32_t paths_len, int32_t count,
                                const uint8_t *icon_png, int32_t icon_len) {
  (void)paths_nul; (void)paths_len; (void)count; (void)icon_png; (void)icon_len;
  return 0;
}

// The window's own buttons, the app's to draw where the system draws none (@hostapi.window_act, window_zoomed,
// window_snap, window_snap_state): Windows' alone; none here.
void mb_host_window_act(int32_t what) { (void)what; }
int32_t mb_host_window_zoomed(void) { return 0; }
void mb_host_window_snap(double x, double y, double w, double h) { (void)x, (void)y, (void)w, (void)h; }
int32_t mb_host_window_snap_state(void) { return 0; }
// A window of the app's own beside this one (@hostapi.window_opens, window_open): a desktop's; none here.
int32_t mb_host_window_opens(void) { return 0; }
int32_t mb_host_window_open(moonbit_string_t what) { (void)what; return 0; }
int32_t mb_host_window_front(moonbit_string_t what) { (void)what; return 0; }
// The windows of this run (@hostapi.windows_in_process and the rest: host_native.pion's `windows`): none but its own
// here.
int32_t mb_host_windows(int32_t op, int32_t wid, moonbit_string_t what) {
  (void)op, (void)wid, (void)what;
  return 0;
}
void mb_host_set_cursor(int32_t kind) { (void)kind; }
// The system's own hover tip (@hostapi.system_tip): none here. This host tells the app of no mouse resting over it (an
// iPad's pointer's hover is not handed on), so none is told here; nothing shown if one were.
void mb_host_system_tip(const char *text, int64_t len, double x, double y, double w, double h) {
  (void)text, (void)len, (void)x, (void)y, (void)w, (void)h;
}
// The number on the app's icon on the home screen (@hostapi.set_badge): what waits for the person; 0 none. (Shown once
// the person let the app's notifications show badges: asked with them.)
void mb_host_set_badge(int32_t n) {
  if (@available(iOS 16.0, *)) {
    dispatch_async(notice_queue(), ^{
      [[UNUserNotificationCenter currentNotificationCenter] setBadgeCount:n withCompletionHandler:nil];
    });
  } else {
    dispatch_async(dispatch_get_main_queue(), ^{
      UIApplication.sharedApplication.applicationIconBadgeNumber = n;
    });
  }
}
// The menu bar (@hostapi.menu_setup): none here.
void mb_host_menu_setup(moonbit_string_t json) { (void)json; }
int32_t mb_host_tray_update(const char *json, int64_t len) { (void)json; (void)len; return 0; }
moonbit_string_t mb_host_tray_place(void) { return moonbit_make_string_raw(0); }
int32_t mb_host_auto_launch(void) { return 0; }
int32_t mb_host_set_auto_launch(int32_t enabled) { (void)enabled; return 0; }
int32_t mb_host_hotkey_set(moonbit_string_t id, moonbit_string_t accel) { (void)id; (void)accel; return 0; }
void mb_host_hotkey_clear(moonbit_string_t id) { (void)id; }
// The keys held now (@hostapi.mods_held): none read here.
int32_t mb_host_mods_held(void) { return 0; }
int32_t mb_host_non_mod_keys_held(void) { return 0; }
int32_t mb_host_non_mod_key_down_seq(void) { return 0; }
// The pointer held by the window and game controllers (@hostapi.set_pointer_lock, gamepads): none here.
void mb_host_pointer_lock(int32_t on) { (void)on; }
int32_t mb_host_pointer_locked(void) { return 0; }
void mb_host_pointer_delta(double *out) { out[0] = 0; out[1] = 0; }
int32_t mb_host_gamepads(double *out) { (void)out; return 0; }

// ---- files picked (pick.pion) ----
// Pictures (kind 1) from the system's photo picker (PHPickerViewController: no leave to ask for), any file (kind 2) from
// its document picker (UIDocumentPickerViewController, copies of them), a photo taken now (kind 3: the camera's,
// UIImagePickerController, as Android's TakePicturePreview; none on a device without one, the simulator's, nor where
// the camera is not built in, apple.h). Photos as the other apps read them (JPEG where the library keeps HEIC, as
// Android's are). The files are read off the main thread; a pick ends with them, or with none (cancelled, unreadable:
// state -1).
// INVAR_PICK_FILES="<path>|<path>…" answers every ask with those files at once, no picker (scripted runs; the
// simulator's app reads the Mac's paths).

@interface MBHeldFile : NSObject
@property(nonatomic, copy) NSString *path;
@property(nonatomic) uint64_t size;
@property(nonatomic) BOOL owned;
@end
@implementation MBHeldFile
@end

static const uint64_t kPickWholeMax = 16ull << 20;
static const uint64_t kPickMax = 1ull << 30;
static NSMutableDictionary<NSNumber *, MBHeldFile *> *held_files;
static int32_t next_held = 1;
static os_unfair_lock held_mu = OS_UNFAIR_LOCK_INIT;

static NSString *held_dir(void) {
  static NSString *dir;
  static dispatch_once_t once;
  dispatch_once(&once, ^{
    dir = [NSTemporaryDirectory() stringByAppendingPathComponent:@"invar-picked"];
    NSFileManager *fm = NSFileManager.defaultManager;
    // Clear stale temp files left by a prior run before staging new held picks.
    [fm removeItemAtPath:dir error:nil];
    [fm createDirectoryAtPath:dir withIntermediateDirectories:YES attributes:nil error:nil];
  });
  return dir;
}

static int32_t held_alloc_id(void) {
  os_unfair_lock_lock(&held_mu);
  if (!held_files) held_files = [NSMutableDictionary new];
  int32_t hid = next_held++;
  os_unfair_lock_unlock(&held_mu);
  return hid;
}

static void held_register(int32_t hid, NSString *path, uint64_t size, BOOL owned) {
  MBHeldFile *hf = [MBHeldFile new];
  hf.path = path;
  hf.size = size;
  hf.owned = owned;
  os_unfair_lock_lock(&held_mu);
  if (!held_files) held_files = [NSMutableDictionary new];
  held_files[@(hid)] = hf;
  os_unfair_lock_unlock(&held_mu);
}

int mb_host_picked_read(int32_t file, int64_t start, int64_t end, uint8_t **out, size_t *out_len) {
  if (!out || !out_len || start < 0 || end < start) return -1;
  *out = NULL;
  *out_len = 0;
  NSString *path = nil;
  uint64_t fsize = 0;
  os_unfair_lock_lock(&held_mu);
  MBHeldFile *hf = held_files[@(file)];
  if (hf) {
    path = hf.path;
    fsize = hf.size;
  }
  os_unfair_lock_unlock(&held_mu);
  if (!path.length) return -1;
  uint64_t ustart = (uint64_t)start;
  uint64_t uend = (uint64_t)end;
  if (ustart >= fsize) return 0;
  if (uend > fsize) uend = fsize;
  uint64_t want = uend - ustart;
  if (want == 0) return 0;
  if (want > (uint64_t)SIZE_MAX) return -1;
  int fd = open(path.fileSystemRepresentation, O_RDONLY);
  if (fd < 0) return -1;
  uint8_t *buf = (uint8_t *)malloc((size_t)want);
  if (!buf) {
    close(fd);
    return -1;
  }
  size_t got = 0;
  while (got < (size_t)want) {
    ssize_t r = pread(fd, buf + got, (size_t)want - got, (off_t)(ustart + got));
    if (r < 0) {
      if (errno == EINTR) continue;
      free(buf);
      close(fd);
      return -1;
    }
    if (r == 0) break;
    got += (size_t)r;
  }
  close(fd);
  *out = buf;
  *out_len = got;
  return 0;
}

int mb_host_picked_hash(int32_t file, char out_hex[65]) {
  if (!out_hex) return -1;
  NSString *path = nil;
  os_unfair_lock_lock(&held_mu);
  MBHeldFile *hf = held_files[@(file)];
  if (hf) path = hf.path;
  os_unfair_lock_unlock(&held_mu);
  if (!path.length) return -1;
  int fd = open(path.fileSystemRepresentation, O_RDONLY);
  if (fd < 0) return -1;
  const size_t kChunk = 1 << 20;
  uint8_t *buf = (uint8_t *)malloc(kChunk);
  if (!buf) {
    close(fd);
    return -1;
  }
  CC_SHA256_CTX ctx;
  CC_SHA256_Init(&ctx);
  int rc = 0;
  for (;;) {
    ssize_t r = read(fd, buf, kChunk);
    if (r < 0) {
      if (errno == EINTR) continue;
      rc = -1;
      break;
    }
    if (r == 0) break;
    CC_SHA256_Update(&ctx, buf, (CC_LONG)r);
  }
  free(buf);
  close(fd);
  if (rc != 0) return -1;
  unsigned char digest[CC_SHA256_DIGEST_LENGTH];
  CC_SHA256_Final(digest, &ctx);
  static const char hex[] = "0123456789abcdef";
  for (int i = 0; i < CC_SHA256_DIGEST_LENGTH; i++) {
    out_hex[i * 2] = hex[(digest[i] >> 4) & 0xF];
    out_hex[i * 2 + 1] = hex[digest[i] & 0xF];
  }
  out_hex[64] = '\0';
  return 0;
}

void mb_host_picked_release(int32_t file) {
  if (file <= 0) return;
  MBHeldFile *hf = nil;
  os_unfair_lock_lock(&held_mu);
  hf = held_files[@(file)];
  if (hf) [held_files removeObjectForKey:@(file)];
  os_unfair_lock_unlock(&held_mu);
  if (hf && hf.owned && hf.path.length) {
    unlink(hf.path.fileSystemRepresentation);
  }
}

@interface MBPicker : NSObject <PHPickerViewControllerDelegate, UIDocumentPickerDelegate>
@property(nonatomic) int32_t pid;
@property(nonatomic) BOOL hold;
@property(nonatomic) BOOL holdAll;
@end

static NSMutableDictionary<NSNumber *, NSMutableDictionary *> *picks;
static NSMutableDictionary<NSNumber *, MBPicker *> *pickers;
static int32_t next_pick = 1;

static void pick_done(int32_t pid, NSArray<NSString *> *names, NSArray<NSData *> *datas, NSArray<NSString *> *infos,
                      NSArray<NSNumber *> *heldIds) {
  dispatch_async(dispatch_get_main_queue(), ^{
    [pickers removeObjectForKey:@(pid)];
    NSMutableDictionary *p = picks[@(pid)];
    if (!p) {
      for (NSNumber *hid in heldIds) mb_host_picked_release(hid.intValue);
      return;
    }
    p[@"names"] = names;
    p[@"datas"] = datas;
    p[@"infos"] = infos;
    p[@"held_ids"] = heldIds;
    p[@"state"] = @(names.count > 0 ? 1 : -1);
    mb_host_outside(MB_OUTSIDE_PICK, pid, names.count > 0 ? 1 : -1);
    [the_view requestFrame];
  });
}

static void pick_answer(int32_t pid, NSArray<NSURL *> *urls, BOOL hold, BOOL holdAll, BOOL copy_to_tmp) {
  dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
    @autoreleasepool {
      NSMutableArray *names = [NSMutableArray new], *datas = [NSMutableArray new];
      NSMutableArray *infos = [NSMutableArray new], *heldIds = [NSMutableArray new];
      NSString *stageDir = held_dir();
      for (NSURL *u in urls) {
        BOOL scoped = [u startAccessingSecurityScopedResource];
        NSString *stageName = (hold || holdAll) ? [NSString stringWithFormat:@"held-%@", NSUUID.UUID.UUIDString] : nil;
        NSData *inlineData = nil;
        NSString *stagedPath = nil;
        MBIosPickOutcome res = mb_ios_read_or_stage_url(u, stageDir, stageName, kPickWholeMax, kPickMax, hold, holdAll,
                                                        copy_to_tmp, &inlineData, &stagedPath);
        if (scoped) [u stopAccessingSecurityScopedResource];
        if (!res.ok) continue;
        if (res.staged && stagedPath.length) {
          int32_t hid = held_alloc_id();
          held_register(hid, stagedPath, res.size, res.owned);
          [names addObject:u.lastPathComponent ?: @"file"];
          [datas addObject:[NSData data]];
          [infos addObject:[NSString stringWithFormat:@"%d\t%llu\t", hid, (unsigned long long)res.size]];
          [heldIds addObject:@(hid)];
        } else {
          NSData *d = inlineData ?: [NSData data];
          [names addObject:u.lastPathComponent ?: @"file"];
          [datas addObject:d];
          [infos addObject:[NSString stringWithFormat:@"0\t%lu\t", (unsigned long)d.length]];
        }
      }
      pick_done(pid, names, datas, infos, heldIds);
    }
  });
}

@implementation MBPicker
- (void)picker:(PHPickerViewController *)picker didFinishPicking:(NSArray<PHPickerResult *> *)results {
  [picker dismissViewControllerAnimated:YES completion:nil];
  int32_t pid = self.pid;
  BOOL hold = self.hold;
  BOOL holdAll = self.holdAll;
  if (!results.count) {
    pick_done(pid, @[], @[], @[], @[]);
    return;
  }
  // each picture as its own file (the photo library's original: HEIC, JPEG, PNG…), in the order picked
  NSUInteger n = results.count;
  NSMutableArray *names = [NSMutableArray arrayWithCapacity:n], *datas = [NSMutableArray arrayWithCapacity:n];
  NSMutableArray *infos = [NSMutableArray arrayWithCapacity:n], *heldIds = [NSMutableArray arrayWithCapacity:n];
  for (NSUInteger i = 0; i < n; i++) {
    [names addObject:[NSNull null]];
    [datas addObject:[NSNull null]];
    [infos addObject:[NSNull null]];
    [heldIds addObject:@0];
  }
  NSString *stageDir = held_dir();
  dispatch_group_t g = dispatch_group_create();
  [results enumerateObjectsUsingBlock:^(PHPickerResult *r, NSUInteger i, BOOL *stop) {
    dispatch_group_enter(g);
    // (a film as a film: its movie's file, else the picture's)
    NSString *type = [r.itemProvider hasItemConformingToTypeIdentifier:UTTypeMovie.identifier] ? UTTypeMovie.identifier
                                                                                                : UTTypeImage.identifier;
    [r.itemProvider loadFileRepresentationForTypeIdentifier:type
                                          completionHandler:^(NSURL *url, NSError *error) {
      @autoreleasepool {
        if (url) {
          // loadFileRepresentation's URL is deleted once this handler returns; always copy_to_tmp=YES when staging.
          NSString *stageName = (hold || holdAll) ? [NSString stringWithFormat:@"held-%@", NSUUID.UUID.UUIDString] : nil;
          NSData *inlineData = nil;
          NSString *stagedPath = nil;
          MBIosPickOutcome res = mb_ios_read_or_stage_url(url, stageDir, stageName, kPickWholeMax, kPickMax, hold,
                                                          holdAll, YES, &inlineData, &stagedPath);
          if (res.ok) {
            if (res.staged && stagedPath.length) {
              int32_t hid = held_alloc_id();
              held_register(hid, stagedPath, res.size, res.owned);
              @synchronized(names) {
                names[i] = url.lastPathComponent ?: @"photo";
                datas[i] = [NSData data];
                infos[i] = [NSString stringWithFormat:@"%d\t%llu\t", hid, (unsigned long long)res.size];
                heldIds[i] = @(hid);
              }
            } else {
              NSData *d = inlineData ?: [NSData data];
              @synchronized(names) {
                names[i] = url.lastPathComponent ?: @"photo";
                datas[i] = d;
                infos[i] = [NSString stringWithFormat:@"0\t%lu\t", (unsigned long)d.length];
              }
            }
          }
        }
      }
      dispatch_group_leave(g);
    }];
  }];
  dispatch_group_notify(g, dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
    NSMutableArray *nn = [NSMutableArray new], *dd = [NSMutableArray new];
    NSMutableArray *ii = [NSMutableArray new], *hh = [NSMutableArray new];
    for (NSUInteger i = 0; i < n; i++) {
      if (datas[i] == [NSNull null]) continue;
      [nn addObject:names[i]];
      [dd addObject:datas[i]];
      [ii addObject:infos[i]];
      int32_t hid = [heldIds[i] intValue];
      if (hid > 0) [hh addObject:@(hid)];
    }
    pick_done(pid, nn, dd, ii, hh);
  });
}
- (void)documentPicker:(UIDocumentPickerViewController *)c didPickDocumentsAtURLs:(NSArray<NSURL *> *)urls {
  pick_answer(self.pid, urls, self.hold, self.holdAll, YES);
}
- (void)documentPickerWasCancelled:(UIDocumentPickerViewController *)c {
  pick_done(self.pid, @[], @[], @[], @[]);
}
@end

#if INVAR_IOS_CAMERA
@interface MBPicker (Camera) <UIImagePickerControllerDelegate, UINavigationControllerDelegate>
@end
@implementation MBPicker (Camera)
- (void)imagePickerController:(UIImagePickerController *)c didFinishPickingMediaWithInfo:(NSDictionary *)info {
  [c dismissViewControllerAnimated:YES completion:nil];
  UIImage *im = info[UIImagePickerControllerOriginalImage];
  NSData *d = im ? UIImageJPEGRepresentation(im, 0.9) : nil;
  NSString *name = [NSString stringWithFormat:@"photo-%.0f.jpg", NSDate.date.timeIntervalSince1970 * 1000];
  if (d && self.holdAll) {
    int32_t hid = held_alloc_id();
    NSString *dstPath = [held_dir() stringByAppendingPathComponent:[NSString stringWithFormat:@"held-%d", hid]];
    if ([d writeToFile:dstPath atomically:YES]) {
      held_register(hid, dstPath, (uint64_t)d.length, YES);
      NSString *inf = [NSString stringWithFormat:@"%d\t%lu\t", hid, (unsigned long)d.length];
      pick_done(self.pid, @[ name ], @[ [NSData data] ], @[ inf ], @[ @(hid) ]);
      return;
    }
  }
  NSString *inf = d ? [NSString stringWithFormat:@"0\t%lu\t", (unsigned long)d.length] : nil;
  pick_done(self.pid, d ? @[ name ] : @[], d ? @[ d ] : @[], inf ? @[ inf ] : @[], @[]);
}
- (void)imagePickerControllerDidCancel:(UIImagePickerController *)c {
  [c dismissViewControllerAnimated:YES completion:nil];
  pick_done(self.pid, @[], @[], @[], @[]);
}
@end
#endif

int32_t mb_host_pick_start(int32_t kind) {
  BOOL hold = (kind & 16) != 0;
  BOOL holdAll = hold && ((kind & 32) != 0);
  BOOL singlePick = (kind & 64) != 0;
  BOOL imagesOnly = (kind & 128) != 0;
  kind &= 15;
  if (kind < 1 || kind > 3) return 0;
#if INVAR_IOS_CAMERA
  // (no camera: the simulator's, an iPod's)
  if (kind == 3 && !invar_getenv("INVAR_PICK_FILES") && ![UIImagePickerController isSourceTypeAvailable:UIImagePickerControllerSourceTypeCamera]) return 0;
#else
  if (kind == 3) {
    mb_not_built_in(@"INVAR_IOS_CAMERA");
    return 0;
  }
#endif
  if (!picks) picks = [NSMutableDictionary new];
  if (!pickers) pickers = [NSMutableDictionary new];
  int32_t pid = next_pick++;
  picks[@(pid)] = [@{@"state" : @0} mutableCopy];
  const char *canned = invar_getenv("INVAR_PICK_FILES");
  if (canned && *canned) {
    NSMutableArray *urls = [NSMutableArray new];
    for (NSString *path in [@(canned) componentsSeparatedByString:@"|"])
      if (path.length) [urls addObject:[NSURL fileURLWithPath:path]];
    pick_answer(pid, urls, hold, holdAll, NO);
    return pid;
  }
  MBPicker *d = [MBPicker new];
  d.pid = pid;
  d.hold = hold;
  d.holdAll = holdAll;
  pickers[@(pid)] = d;
  dispatch_async(dispatch_get_main_queue(), ^{
    UIViewController *vc;
#if INVAR_IOS_CAMERA
    if (kind == 3) {
      UIImagePickerController *p = [UIImagePickerController new];
      p.sourceType = UIImagePickerControllerSourceTypeCamera;
      p.delegate = d;
      vc = p;
    } else
#endif
    if (kind == 1) {
      PHPickerConfiguration *cfg = [PHPickerConfiguration new];
      // (photos and films by default, or images only when images_only=true)
      cfg.filter = imagesOnly
          ? PHPickerFilter.imagesFilter
          : [PHPickerFilter anyFilterMatchingSubfilters:@[ PHPickerFilter.imagesFilter, PHPickerFilter.videosFilter ]];
      cfg.selectionLimit = singlePick ? 1 : 0;
      // (as the other apps read them: JPEG for a HEIC the library keeps)
      cfg.preferredAssetRepresentationMode = PHPickerConfigurationAssetRepresentationModeCompatible;
      PHPickerViewController *p = [[PHPickerViewController alloc] initWithConfiguration:cfg];
      p.delegate = d;
      vc = p;
    } else {
      UIDocumentPickerViewController *p = [[UIDocumentPickerViewController alloc]
          initForOpeningContentTypes:@[ imagesOnly ? UTTypeImage : UTTypeItem ] asCopy:YES];
      p.allowsMultipleSelection = !singlePick;
      p.delegate = d;
      vc = p;
    }
    [the_controller presentViewController:vc animated:YES completion:nil];
  });
  return pid;
}

int32_t mb_host_pick_state(int32_t pid) {
  NSMutableDictionary *p = picks[@(pid)];
  return p ? [p[@"state"] intValue] : -1;
}

int32_t mb_host_pick_count(int32_t pid) { return (int32_t)[picks[@(pid)][@"names"] count]; }

moonbit_string_t mb_host_pick_name(int32_t pid, int32_t i) {
  NSArray *names = picks[@(pid)][@"names"];
  return mb_string_from_ns(i >= 0 && i < (int32_t)names.count ? names[i] : @"");
}

moonbit_string_t mb_host_pick_info(int32_t pid, int32_t i) {
  NSMutableDictionary *p = picks[@(pid)];
  if (!p) return moonbit_make_string_raw(0);
  p[@"taken"] = @YES;
  NSArray *infos = p[@"infos"];
  return mb_string_from_ns(i >= 0 && i < (int32_t)infos.count ? infos[i] : @"");
}

moonbit_bytes_t mb_host_pick_bytes(int32_t pid, int32_t i) {
  NSArray<NSData *> *datas = picks[@(pid)][@"datas"];
  NSData *d = i >= 0 && i < (int32_t)datas.count ? datas[i] : nil;
  moonbit_bytes_t b = moonbit_make_bytes((int32_t)d.length, 0);
  if (d.length) memcpy(b, d.bytes, d.length);
  return b;
}

void mb_host_pick_end(int32_t pid) {
  NSMutableDictionary *p = picks[@(pid)];
  if (p && ![p[@"taken"] boolValue]) {
    for (NSNumber *hid in p[@"held_ids"]) mb_host_picked_release(hid.intValue);
  }
  [picks removeObjectForKey:@(pid)];
}

// ---- the gallery (gallery.pion): the photo library, for ＋'s recent photos, as Android's Gallery.java ----
// How much of it the app may read (Photos' leave: all of it, or the photos the person chose: Android 14's
// READ_MEDIA_VISUAL_USER_SELECTED's), asking for it (the system's alert; with some chosen, its picker of more; turned
// down, the app's page of the system's settings), its photos with their times read off the main thread (the view
// ranks them). A photo's source is ph://<its local identifier>: drawn as the library's thumbnail at the size it is
// shown (apple_image.m), read whole by pick_photo. Only where the photo library is built in (apple.h).
#if INVAR_IOS_PHOTOS
static int gallery_answers_n;

int32_t mb_host_gallery_access(void) {
  PHAuthorizationStatus st = [PHPhotoLibrary authorizationStatusForAccessLevel:PHAccessLevelReadWrite];
  int32_t a = st == PHAuthorizationStatusAuthorized ? 1 : st == PHAuthorizationStatusLimited ? 2 : 0;
  // (said as it changes: 1 all, 2 chosen, 0 none; the system's own status beside it)
  static int32_t said = -1;
  if (a != said) {
    said = a;
    say([NSString stringWithFormat:@"gallery: access %d (status %ld)", a, (long)st]);
  }
  return a;
}

static void gallery_answered(void) {
  dispatch_async(dispatch_get_main_queue(), ^{
    gallery_answers_n++;
    say([NSString stringWithFormat:@"gallery: answered, access %d", mb_host_gallery_access()]);
    mb_host_outside(MB_OUTSIDE_GALLERY, 0, 1);
  });
}

@interface MBGalleryObserver : NSObject <PHPhotoLibraryChangeObserver>
@end

@implementation MBGalleryObserver
- (void)photoLibraryDidChange:(PHChange *)change {
  gallery_answered();
}
@end

static void gallery_observe(void) {
  static MBGalleryObserver *observer;
  static dispatch_once_t once;
  dispatch_once(&once, ^{
    observer = [MBGalleryObserver new];
    [PHPhotoLibrary.sharedPhotoLibrary registerChangeObserver:observer];
  });
}

void mb_host_gallery_ask(void) {
  dispatch_async(dispatch_get_main_queue(), ^{
    PHAuthorizationStatus st = [PHPhotoLibrary authorizationStatusForAccessLevel:PHAccessLevelReadWrite];
    if (st == PHAuthorizationStatusNotDetermined) {
      [PHPhotoLibrary requestAuthorizationForAccessLevel:PHAccessLevelReadWrite
                                                 handler:^(PHAuthorizationStatus s) { gallery_answered(); }];
    } else if (st == PHAuthorizationStatusLimited && the_controller) {
      // Photos notifies the observer when the new selection takes effect.
      gallery_observe();
      [PHPhotoLibrary.sharedPhotoLibrary presentLimitedLibraryPickerFromViewController:the_controller];
    } else if (st != PHAuthorizationStatusAuthorized) {
      say(@"gallery: refused, the app's settings");
      [UIApplication.sharedApplication openURL:[NSURL URLWithString:UIApplicationOpenSettingsURLString]
                                       options:@{}
                             completionHandler:nil];
    }
  });
}

int32_t mb_host_gallery_answers(void) { return gallery_answers_n; }

// A read: 0 reading, 1 read, -1 failed; its rows (id, src, added, modified, taken, video, w, h: a tab between, a line each). The
// id is the photo's place in the library oldest first (a newer one's higher, as Android's MediaStore ids are).
static NSMutableDictionary<NSNumber *, NSMutableDictionary *> *gallery_reads;
static int32_t gallery_next = 1;

enum { MB_GALLERY_TOP_LIMIT = 64 };

// Must stay aligned with the UI's believed-timestamp tolerance (60s ahead of now).
static const long long MB_GALLERY_FUTURE_SLACK_SEC = 60LL;

static long long mb_gallery_believed(long long t, long long now_sec) {
  if (t <= 0) return -1;
  long long s = t > 100000000000LL ? t / 1000LL : t;
  return (s < 1 || s > now_sec + MB_GALLERY_FUTURE_SLACK_SEC) ? -1 : s;
}

static long long mb_gallery_rank(long long added, long long modified, long long taken, long long now_sec) {
  long long a = mb_gallery_believed(added, now_sec);
  if (a > 0) return a;
  long long m = mb_gallery_believed(modified, now_sec);
  long long t = mb_gallery_believed(taken, now_sec);
  return m >= t ? m : t;
}

typedef struct {
  unsigned long id;
  long long added;
  long long modified;
  long long taken;
  long long rank;
  NSUInteger index;
} MBGalleryPick;

static int mb_gallery_better(const MBGalleryPick *a, const MBGalleryPick *b) {
  return a->rank > b->rank || (a->rank == b->rank && a->id > b->id);
}

static void mb_gallery_offer(MBGalleryPick *top, int *count, int *worst, const MBGalleryPick *cand) {
  if (*count < MB_GALLERY_TOP_LIMIT) {
    top[(*count)++] = *cand;
    if (*count == MB_GALLERY_TOP_LIMIT) {
      int w = 0;
      for (int k = 1; k < *count; k++) {
        if (mb_gallery_better(&top[w], &top[k])) w = k;
      }
      *worst = w;
    }
    return;
  }
  if (!mb_gallery_better(cand, &top[*worst])) return;
  top[*worst] = *cand;
  int w = 0;
  for (int k = 1; k < *count; k++) {
    if (mb_gallery_better(&top[w], &top[k])) w = k;
  }
  *worst = w;
}

int32_t mb_host_gallery_read(void) {
  if (!gallery_reads) gallery_reads = [NSMutableDictionary new];
  int32_t id = gallery_next++;
  gallery_reads[@(id)] = [@{@"state" : @0} mutableCopy];
  dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
    NSMutableString *rows = [NSMutableString string];
    if (mb_host_gallery_access() != 0) {
      PHFetchOptions *o = [PHFetchOptions new];
      o.sortDescriptors = @[ [NSSortDescriptor sortDescriptorWithKey:@"creationDate" ascending:YES] ];
      PHFetchResult<PHAsset *> *all = [PHAsset fetchAssetsWithMediaType:PHAssetMediaTypeImage options:o];
      NSUInteger total = all.count;
      long long now_sec = (long long)[[NSDate date] timeIntervalSince1970];
      MBGalleryPick top[MB_GALLERY_TOP_LIMIT];
      int top_n = 0;
      int top_worst = 0;
      NSUInteger tail_stop = 0;
      int valid_seen = 0;
      // Scan from the newest end backwards: `all` is sorted by `creationDate` ascending, so once we collect
      // MB_GALLERY_TOP_LIMIT assets with believed creationDate, no earlier valid-creationDate asset can outrank them.
      for (NSUInteger rev = total; rev > 0; rev--) {
        NSUInteger i = rev - 1;
        PHAsset *a = all[i];
        long long made = a.creationDate ? (long long)a.creationDate.timeIntervalSince1970 : -1;
        long long changed = a.modificationDate ? (long long)a.modificationDate.timeIntervalSince1970 : -1;
        MBGalleryPick cand = {
          .id = (unsigned long)i + 1,
          .added = made,
          .modified = changed,
          .taken = made,
          .rank = mb_gallery_rank(made, changed, made, now_sec),
          .index = i,
        };
        mb_gallery_offer(top, &top_n, &top_worst, &cand);
        if (mb_gallery_believed(made, now_sec) > 0) {
          valid_seen++;
          if (valid_seen >= MB_GALLERY_TOP_LIMIT) {
            tail_stop = i;
            break;
          }
        }
      }
      // Also inspect any leading assets with missing/non-positive creationDate (ranked by modificationDate).
      for (NSUInteger i = 0; i < tail_stop; i++) {
        PHAsset *a = all[i];
        long long made = a.creationDate ? (long long)a.creationDate.timeIntervalSince1970 : -1;
        if (mb_gallery_believed(made, now_sec) > 0) break;
        long long changed = a.modificationDate ? (long long)a.modificationDate.timeIntervalSince1970 : -1;
        MBGalleryPick cand = {
          .id = (unsigned long)i + 1,
          .added = made,
          .modified = changed,
          .taken = made,
          .rank = mb_gallery_rank(made, changed, made, now_sec),
          .index = i,
        };
        mb_gallery_offer(top, &top_n, &top_worst, &cand);
      }
      // Sort top_n descending by (rank, id).
      for (int i = 1; i < top_n; i++) {
        MBGalleryPick cur = top[i];
        int j = i - 1;
        while (j >= 0 && mb_gallery_better(&cur, &top[j])) {
          top[j + 1] = top[j];
          j--;
        }
        top[j + 1] = cur;
      }
      for (int i = 0; i < top_n; i++) {
        PHAsset *a = all[top[i].index];
        [rows appendFormat:@"%lu\tph://%@\t%lld\t%lld\t%lld\t0\t%lu\t%lu\n",
            top[i].id, a.localIdentifier, top[i].added, top[i].modified, top[i].taken,
            (unsigned long)a.pixelWidth, (unsigned long)a.pixelHeight];
      }
    }
    dispatch_async(dispatch_get_main_queue(), ^{
      NSMutableDictionary *r = gallery_reads[@(id)];
      if (!r) return;
      r[@"rows"] = rows;
      r[@"state"] = @1;
      mb_host_outside(MB_OUTSIDE_GALLERY, id, 1);
      [the_view requestFrame];
    });
  });
  return id;
}

int32_t mb_host_gallery_read_state(int32_t id) {
  NSMutableDictionary *r = gallery_reads[@(id)];
  return r ? [r[@"state"] intValue] : -1;
}

moonbit_string_t mb_host_gallery_read_rows(int32_t id) { return mb_string_from_ns(gallery_reads[@(id)][@"rows"] ?: @""); }

void mb_host_gallery_read_end(int32_t id) { [gallery_reads removeObjectForKey:@(id)]; }

// A HEIC photo as JPEG (its orientation and what else it says kept), as the other apps read the library's (the
// photo picker's Compatible); others as they are.
static NSData *photo_compatible(NSData *d, NSString **name) {
  CGImageSourceRef src = CGImageSourceCreateWithData((__bridge CFDataRef)d, NULL);
  if (!src) return d;
  NSString *type = (__bridge NSString *)CGImageSourceGetType(src);
  UTType *t = type ? [UTType typeWithIdentifier:type] : nil;
  if (!t || !([t conformsToType:UTTypeHEIC] || [t conformsToType:UTTypeHEIF])) {
    CFRelease(src);
    return d;
  }
  NSMutableData *out = [NSMutableData data];
  CGImageDestinationRef dst = CGImageDestinationCreateWithData((__bridge CFMutableDataRef)out, (__bridge CFStringRef)UTTypeJPEG.identifier, 1, NULL);
  BOOL ok = NO;
  if (dst) {
    CGImageDestinationAddImageFromSource(dst, src, 0, (__bridge CFDictionaryRef) @{(id)kCGImageDestinationLossyCompressionQuality : @0.9});
    ok = CGImageDestinationFinalize(dst);
    CFRelease(dst);
  }
  CFRelease(src);
  if (!ok) return d;
  *name = [(*name).stringByDeletingPathExtension stringByAppendingPathExtension:@"jpg"];
  return out;
}

// A photo of the gallery (its ph:// source) read whole, as a pick of it: its original, the library's name for it (from
// iCloud when it is kept there).
int32_t mb_host_pick_photo(moonbit_string_t s) {
  NSString *src = mb_ns_from_string(s);
  if (![src hasPrefix:@"ph://"]) return 0;
  if (!picks) picks = [NSMutableDictionary new];
  int32_t pid = next_pick++;
  picks[@(pid)] = [@{@"state" : @0} mutableCopy];
  PHAsset *a = [PHAsset fetchAssetsWithLocalIdentifiers:@[ [src substringFromIndex:5] ] options:nil].firstObject;
  if (!a) {
    pick_done(pid, @[], @[], @[], @[]);
    return pid;
  }
  PHImageRequestOptions *o = [PHImageRequestOptions new];
  o.networkAccessAllowed = YES;
  o.version = PHImageRequestOptionsVersionCurrent;
  NSString *named = [PHAssetResource assetResourcesForAsset:a].firstObject.originalFilename ?: @"photo.jpg";
  [PHImageManager.defaultManager requestImageDataAndOrientationForAsset:a options:o
                                                          resultHandler:^(NSData *d, NSString *uti, CGImagePropertyOrientation orient, NSDictionary *info) {
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
      @autoreleasepool {
        NSString *name = named;
        NSData *data = d ? photo_compatible(d, &name) : nil;
        NSString *inf = data ? [NSString stringWithFormat:@"0\t%lu\t", (unsigned long)data.length] : nil;
        pick_done(pid, data ? @[ name ] : @[], data ? @[ data ] : @[], inf ? @[ inf ] : @[], @[]);
      }
    });
  }];
  return pid;
}
#else
int32_t mb_host_gallery_access(void) {
  mb_not_built_in(@"INVAR_IOS_PHOTOS");
  return -1;
}
void mb_host_gallery_ask(void) { mb_not_built_in(@"INVAR_IOS_PHOTOS"); }
int32_t mb_host_gallery_answers(void) { return 0; }
int32_t mb_host_gallery_read(void) {
  mb_not_built_in(@"INVAR_IOS_PHOTOS");
  return 0;
}
int32_t mb_host_gallery_read_state(int32_t id) { (void)id; return -1; }
moonbit_string_t mb_host_gallery_read_rows(int32_t id) { (void)id; return moonbit_make_string_raw(0); }
void mb_host_gallery_read_end(int32_t id) { (void)id; }
int32_t mb_host_pick_photo(moonbit_string_t src) {
  (void)src;
  mb_not_built_in(@"INVAR_IOS_PHOTOS");
  return 0;
}
#endif

// The system keeps the presentation provider weakly. Keep the entire request
// alive until its own completion, ignoring late callbacks after replacement.
@interface MBWebAuth : NSObject <ASWebAuthenticationPresentationContextProviding>
@property(nonatomic, strong) ASWebAuthenticationSession *session;
@property(nonatomic, strong) UIWindow *anchor;
@property(nonatomic) mb_web_auth_done done;
@property(nonatomic) void *context;
@end

static MBWebAuth *activeAuth;

@implementation MBWebAuth
- (ASPresentationAnchor)presentationAnchorForWebAuthenticationSession:(ASWebAuthenticationSession *)session {
  return self.anchor;
}
- (void)finish:(NSURL *)url error:(const char *)error {
  if (activeAuth != self) return;
  mb_web_auth_done done = self.done;
  void *context = self.context;
  activeAuth = nil;
  if (done) done(url.absoluteString.UTF8String, error, context);
  mb_host_outside_frame();
}
@end

static NSString *webAuthScheme(NSBundle *bundle) {
  id types = [bundle objectForInfoDictionaryKey:@"CFBundleURLTypes"];
  if ([types isKindOfClass:NSArray.class]) {
    for (id type in types) {
      if (![type isKindOfClass:NSDictionary.class]) continue;
      id schemes = type[@"CFBundleURLSchemes"];
      if (![schemes isKindOfClass:NSArray.class]) continue;
      for (id scheme in schemes) {
        if ([scheme isKindOfClass:NSString.class] && [scheme length]) return scheme;
      }
    }
  }
  return bundle.bundleIdentifier ?: @"";
}

const char *mb_host_app_scheme(void) {
  static char *kept;
  static dispatch_once_t once;
  dispatch_once(&once, ^{
    @autoreleasepool {
      kept = strdup(webAuthScheme(NSBundle.mainBundle).UTF8String ?: "");
    }
  });
  return kept ?: "";
}

// AuthenticationServices delivers to the session, never a launch intent.
char *mb_host_web_auth_take_pending(void) { return NULL; }

void mb_host_web_auth(const char *url, const char *scheme, mb_web_auth_done done, void *ctx) {
  NSString *page = url ? [NSString stringWithUTF8String:url] : nil;
  NSString *callback = [NSString stringWithUTF8String:scheme && *scheme ? scheme : mb_host_app_scheme()];
  dispatch_async(dispatch_get_main_queue(), ^{
    MBWebAuth *previous = activeAuth;
    [previous finish:nil error:"cancelled"];
    [previous.session cancel];

    MBWebAuth *request = [MBWebAuth new];
    activeAuth = request;
    request.done = done;
    request.context = ctx;
    request.anchor = the_view.window.windowScene.keyWindow ?: the_view.window;
    NSURL *target = page.length ? [NSURL URLWithString:page] : nil;
    NSString *protocol = target.scheme.lowercaseString;
    if (!request.anchor || !callback.length || !target.host.length ||
        !([protocol isEqualToString:@"https"] || [protocol isEqualToString:@"http"])) {
      [request finish:nil error:"unavailable"];
      return;
    }
    __weak MBWebAuth *weakRequest = request;
    request.session = [[ASWebAuthenticationSession alloc]
        initWithURL:target callbackURLScheme:callback completionHandler:^(NSURL *back, NSError *error) {
          BOOL cancelled = [error.domain isEqualToString:ASWebAuthenticationSessionErrorDomain] &&
                           error.code == ASWebAuthenticationSessionErrorCodeCanceledLogin;
          dispatch_async(dispatch_get_main_queue(), ^{
            [weakRequest finish:back error:back ? NULL : (cancelled ? "cancelled" : "failed")];
          });
        }];
    request.session.presentationContextProvider = request;
    request.session.prefersEphemeralWebBrowserSession = NO;
    if (![request.session start]) [request finish:nil error:"unavailable"];
  });
}
