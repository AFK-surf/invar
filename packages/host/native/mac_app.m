#ifndef MB_WIN_SLOTS_ONLY
// macOS host: an NSWindow whose view is a CAMetalLayer, frames from the
// view's display link, input from AppKit, and the system input method
// through NSTextInputClient. The window's content is a plain view holding
// the native views' (apple_views.m) and, over them, the canvas's.
#import <Cocoa/Cocoa.h>
#import <AVFoundation/AVFoundation.h>
#import <ApplicationServices/ApplicationServices.h>
#import <UserNotifications/UserNotifications.h>
#import <Network/Network.h>
#import <GameController/GameController.h>
#import <CommonCrypto/CommonDigest.h>
#import <Security/Security.h>
#include <sys/resource.h>
#include <sys/sysctl.h>
#include <libproc.h>
#include <limits.h>
#include <errno.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/file.h>
#include <unistd.h>
#include <signal.h>
#include <spawn.h>
#include <crt_externs.h>
#include "relaunch_argv.h"  // the app run again (mac_relaunch)
#include "invar_env.h"
// (@hostapi.relaunch's facts, mac_relaunch: asked already; the app quitting (mb_host_exit, applicationWillTerminate:);
// an update's helper, or the app put in place and reopened, running it again as this one quits)
static BOOL relaunch_asked, mac_quitting, update_reopens;
#include <dlfcn.h>
#import <objc/runtime.h>
#import <objc/message.h>
#import <mach/mach.h>
#include <pwd.h>
#import "apple.h"
#include "apple_overlay_panel.h"
#include "mac_embed.h"
#include "apple_a11y.h"
#include "mac_pinch_trackpad.h"
#import "apple_share_pick.h"
#import "url_parts.h"
#include <stdatomic.h>
#include "post.h"
#include "frame_late.h"
#include "term.h"
#include "done_watch.h"
#include "update_delta.h"  // (the Updates' delta)
#include "app_calls.h"  // the app's own calls
#include "hotkey_parse.h"
#include "display_capture_math.h"
#include "window_place.h"  // where a secondary window opens: the target screen's geometry
#include "non_mod_keys.h"
#include "late_event.h"  // an event of a window that has closed: dropped
#include "hit_rects.h"
#include "away_frames.h"    // how often an embedded surface out of sight builds for what comes from outside
#include "embed_receipt.h"  // the host's receipt of an embedded view's next frame presented
#include "notice_front.h"
#include "apple_app_info.h"  // data_root, preferred_languages, web_view_available, app_version_string
#import "apple_spin.h"      // spinners turned by the compositor (@hostapi.spin_layers_*)
#import "apple_views_tx.h"  // native view staging committed on presented frame

// (Network's path monitor, below: the framework asked of the linker by this file, as an app of Invar's links what its
// own moon.pkg names, which need not be Network)
__asm__(".linker_option \"-framework\", \"Network\"");
// (game controllers, mb_host_gamepads: GameController's, asked of the linker the same way)
__asm__(".linker_option \"-framework\", \"GameController\"");
__asm__(".linker_option \"-framework\", \"AVFoundation\"");
__asm__(".linker_option \"-framework\", \"CoreMedia\"");
__asm__(".linker_option \"-framework\", \"ApplicationServices\"");

mb_callbacks mb_cb;

// Back (host_native.pion `set_back`): a mouse's back button, while the app takes it (⌘[ is the app's key: its keymap's
// nav.back, as Ctrl+[ elsewhere).
static mb_back_fn back_cb;
static int back_on_pending;
static void win_use(int wid);
static int win_active;
static void window_modifiers(int wid, BOOL active);
static int go_back(int wid);

// Display-link interface matching macOS 14+ CADisplayLink so macOS 13 deployment targets
// compile without -Wunguarded-availability-new and run cleanly via MBFallbackDisplayLink.
@protocol MBDisplayLink <NSObject>
@property(getter=isPaused) BOOL paused;
@property(readonly) CFTimeInterval timestamp;
@property(readonly) CFTimeInterval targetTimestamp;
@property CAFrameRateRange preferredFrameRateRange;
- (void)addToRunLoop:(NSRunLoop *)runloop forMode:(NSRunLoopMode)mode;
- (void)invalidate;
@end

@interface MBView : NSView <NSTextInputClient, NSDraggingSource>
@property(nonatomic) BOOL imeActive;
@property(nonatomic) int32_t imeFieldSession;
@property(nonatomic) BOOL imeFocusRecoveryPending;
@property(nonatomic) int keyCatching;
@property(nonatomic) BOOL keyPhysical;  // that catcher asks for the keys as the keyboard has them (mac_key_physical.h)
@property(nonatomic) BOOL pasteTakesHtml;  // the field focused is a document's whose paste takes HTML (mb_host_ime_action)
@property(nonatomic) NSRect caretRect;
@property(nonatomic, copy) NSString *mirror;  // the field's text, for the input method
@property(nonatomic) NSRange sel;
@property(nonatomic) NSUInteger markedLen;
@property(nonatomic, copy) NSString *markedText;
@property(nonatomic) NSRange markedSel;  // selection relative to markedText
@property(nonatomic) BOOL imeHandled;
@property(nonatomic, strong) id<MBDisplayLink> link;
// whether `link` is the macOS 13 timer standing in for the display's (MBFallbackDisplayLink), kept as it is set
@property(nonatomic, readonly) BOOL linkIsFallback;
// How many frames a second what moves on by the clock in this view's window needs, as its last frame said it
// (mb_host_frames_paced; 0: the display's every frame, as anything that asks this view for a frame has): each window's
// own, so one window asking for a frame never takes back another's paced rate.
@property(nonatomic) double pacedHz;
@property(nonatomic) double linkAppliedPacedHz;
@property(nonatomic) NSInteger linkAppliedMaxHz;
// the screen's own top rate and Low Power Mode as the link's range was last told them (apply_link_rate; -1 none)
@property(nonatomic) NSInteger linkAppliedRawMaxHz;
@property(nonatomic) int linkAppliedLowPower;
// the rate the frames are made for (Low Power Mode's 60 on a faster screen: mb_apple_effective_max_hz), with the
// screen's own top rate and Low Power Mode it was found from, all three kept together (view_screen_hz; -1 none)
@property(nonatomic) NSInteger cachedScreenMaxHz;
@property(nonatomic) NSInteger cachedRawScreenMaxHz;
@property(nonatomic) int cachedLowPower;
// the display mode's nominal refresh rate (CGDisplayModeGetRefreshRate; 0 for variable/ProMotion, -1 uncached)
@property(nonatomic) double cachedDisplayModeHz;
@property(nonatomic) CFTimeInterval linkAskedAt;  // when the link was asked for a frame and has not ticked since
@property(nonatomic) BOOL wantFrame;  // a frame of it waited for: asked for and not drawn yet (setWantFrame:)
// the timer that draws the frame an embedded canvas waits for where its link does not (embed_fallback_sync), made as it
// is first needed, and whether it is set
@property(nonatomic, strong) dispatch_source_t embedFallback;
@property(nonatomic) BOOL embedFallbackSet;
@property(nonatomic) CFTimeInterval drawnWithWindowTarget;
@property(nonatomic) CFTimeInterval drawnWithWindowAt;  // drawWithWindow's last frame (CACurrentMediaTime)
@property(nonatomic) double lastTick;  // when this view's previous continuous frame began (-1: none)
// when this view's last adaptive glass settle step was taken (the link's target time, ms; -1: none): steps at most
// 60 a second, as iOS and Android take them (ios_app.m tick)
@property(nonatomic) double lastSettleMs;
@property(nonatomic) int wid;  // its window of the run's (0 the first: win_open)
@property(nonatomic) mb_text_refusals refusals;  // what its frames asked for glyphs refused (mb_text_window)
// the wake its window's frame last asked for (mb_host_wake_after, mb_now_ms's clock; -1 none): the run's (wake_for)
// the earliest of its windows'
@property(nonatomic) double wakeFor;
@property(nonatomic, strong) MBPinchTrackpad *pinch;
- (void)updatePinchTouches:(NSEvent *)e inView:(NSView *)view;
// the latest time this window's frames were drawn for (ms, mb_now_ms's clock; -1 none): its own, never put back by a
// frame drawn at once or a tick of its own, never held by another window's display (one at 60 Hz beside one at 120)
@property(nonatomic) double drawnFor;
// a window of the run beside the first, out of sight till its first frame is drawn (win_open: held_shown)
@property(nonatomic) BOOL held;
// whether the view's latest frame called mb_host_present and the renderer returned 0 (timed out / busy)
@property(nonatomic) BOOL lastPresentFailed;
// whether the canvas currently owns pointer hover (cleared when moving onto an embedded native view,
// non-canvas window chrome, or outside the window)
@property(nonatomic) BOOL canvasHovered;
@property(nonatomic) BOOL hoverSyncPending;
// an embedded surface's: its window's `visible` is observed (viewWillMoveToWindow:)
@property(nonatomic) BOOL watchesWindow;
@property(nonatomic) BOOL embedSeenDue;  // (embedSeenSoon's telling to come)
@property(nonatomic) BOOL embedSeenFrame;  // (and a frame asked with it, the window shown: hostWindowTold:)
// what the app's input method is to be told of this window waits for the window's next frame (window ops 12, 13:
// @hostapi.ime_owed): imeActive may be out of date till then (frameBeforeKey)
@property(nonatomic) BOOL imeOwed;
@property(nonatomic) BOOL standaloneWatchdogArmed;
- (void)drawFrame;
- (void)embedSeenSoon;
@end

// The view of the window drawn or handing input now (win_use: the first's between them), and its box below.
static MBView *the_view;
// the app's widgets for VoiceOver (below: mb_host_a11y_tree): the view's children, the one under a point, the one
// focused
static BOOL a11y_ask_once(void);
static NSArray *a11y_top_elements(void);
static id a11y_hit(NSPoint screen);
static id a11y_focused_element(void);
static id a11y_selection_focus(int wid, id focused);
static void notice_start(void);  // the system's notifications (below), before the app runs
static int bench_mode;
// The desktop window as the app asks for it (@hostapi.window_setup): its first size and its least, and whether its
// title bar is the app's own top row (the system's buttons in it, 16 in and centred on its 44: as the host app's
// desktop app's hiddenInset window)
static double setup_w, setup_h, setup_min_w, setup_min_h;
static int setup_inset;
static int setup_backdrop;
// INVAR_SAFE=<top>,<bottom> (points), in a scripted run only: a phone's system bars round the app's view, as Android's
// MainActivity and the iOS host lay the app inside them (its view that much smaller, the bands in the page's ground)
static double safe_top, safe_bottom;
static int ground_dark;
// INVAR_GROUND=#<light>,#<dark> with it: the page's grounds as the app's Android manifest says them (dev.invar.ground,
// the same value); else the hosts' own (F5F5F7, 1B1C1F)
static uint32_t ground_light = 0xF5F5F7, ground_of_dark = 0x1B1C1F;
static NSView *the_box;

// ---- the windows of one run (@hostapi.windows_in_process) ----
// Each window the app opens beside its first (mb_host_windows) is a window of this run: its own NSWindow, its box, the
// native views' view and its canvas's view (MBView, its display link, its input method's state, its tracking area),
// its layer and what drawing keeps of it (apple_render.m's MBRenderWin), drawn by the same program, the same device,
// queue, pipelines, glyph atlases, pictures and stream decoders, one icon in the Dock. The window drawn or handing
// input now is put in place for it (win_use) and the first put back after: what the app asks of the window then
// (its size, its scale, a frame, its title, a drag, its cursor) is that window's, and the app is told which it is
// (mb_host_windows' 4). Closed by the person, the app is told (an outside event, MB_OUTSIDE_WINDOW) and the run goes
// on. The first closed is put away (an app's bundle) or hidden while another is open (a bare run, which ends as the
// last one seen closes): the windows beside it stay.
@class MBTipOwner;
@interface MBWinSlot : NSObject {
 @public
  MBNonModKeys physNonModKeys;
  MbHitRects hitRects;
  // an embedded view's receipt of its next frame presented (mb_embed_request_presented): its slot's own, gone
  // with it
  MbReceipt receipt;
  // an embedded surface's frames built out of sight (embed_away_frame)
  MbAwayFrames awayFrames;
}
@property(nonatomic) int wid;
@property(nonatomic, strong) NSWindow *win;
@property(nonatomic, strong) NSView *box;
@property(nonatomic, strong) MBView *view;
// what VoiceOver reads of it while another is in place (mb_host_a11y_tree's)
@property(nonatomic) uint64_t a11yGen;
@property(nonatomic, strong) NSMutableDictionary *a11yNodes;
@property(nonatomic, strong) NSMutableDictionary *a11yElements;
@property(nonatomic) int a11yFocus;
// the node told with what is selected (a11y.pion's head: one at a time; -1 none), and the element standing for the
// app's words selected before any is told (MBA11ySelectedWords: held here, as a11yElements holds the nodes')
@property(nonatomic) int a11ySel;
@property(nonatomic, strong) id a11ySelWords;
// what it is told of the system's (its close, seen again): let go of as it closes
@property(nonatomic, strong) NSMutableArray *observers;
// its content's zoom (@hostapi.set_window_zoom: each window's own) while another is in place
@property(nonatomic) double zoom;
// what the app opened it as (mb_host_windows' 1, its spec): its role (its frame kept under it, a second of the role
// set down and to the right of the one before), whether its top row is the app's (an inset window), when it opened
@property(nonatomic, copy) NSString *role;
@property(nonatomic) NSRect normalFrame;
@property(nonatomic) NSSize normalContentSize;
@property(nonatomic, copy) NSString *savedFrame;
@property(nonatomic) BOOL inset;
@property(nonatomic) int opened;
// full screen or on its way there (full_screen_going), its buttons' place in its top row (buttonsDown: their move,
// mb_host_window_buttons_down) and the pointer's shape over it (@hostapi.set_cursor): each window's own
@property(nonatomic) BOOL fullScreenOn;
@property(nonatomic) BOOL fullScreenEntering;
@property(nonatomic) BOOL fullScreenExiting;
@property(nonatomic) BOOL hideAfterFullScreenExit;
@property(nonatomic) BOOL putAwayAfterFullScreenExit;
@property(nonatomic) double buttonsDown, buttonsFrom, buttonsTo, buttonsT0, buttonsMs;
@property(nonatomic, strong) id<MBDisplayLink> buttonsLink;
@property(nonatomic) int cursorKind;
// the system's own hover tip over its view (@hostapi.system_tip): AppKit's tool tip of the box said, its words those
// its owner gives (MBTipOwner); 0 none
@property(nonatomic) NSToolTipTag tipTag;
@property(nonatomic, strong) MBTipOwner *tipOwner;
@property(nonatomic) int backOn;
@property(nonatomic) BOOL panel;
@property(nonatomic) BOOL borderless;
@property(nonatomic) BOOL overlay;
// a rounded panel or borderless window (its spec's "cornerRadius", points; 0 square, negative or not finite counted
// as 0): its layers cut to it with the continuous corner curve (mac_apply_slot_round), the backdrop material too
@property(nonatomic) double cornerRadius;
// kept warm while hidden (its spec's "keepWarm"): its hide gives back none of its drawing (trim_render_window passed
// by); a forced trim on display sleep or wake still takes it
@property(nonatomic) BOOL keepWarm;
// Monotonically incremented on hide, reveal, and close so a deferred hide trim cannot trim a re-shown, re-hidden,
// or replacement window.
@property(nonatomic) uint64_t hideGen;
@property(nonatomic) int desiredLevel;
@property(nonatomic) BOOL stepDownOnResign;
@property(nonatomic) BOOL noActivate;
@property(nonatomic) BOOL ignoresMouseEvents;
@property(nonatomic) BOOL hitDragActive;
@property(nonatomic) NSUInteger hitButtonMask;
@property(nonatomic) BOOL hitPassiveHovered;
@property(nonatomic) BOOL wantsKeyNoActivate;
@property(nonatomic) BOOL excludeFromCapture;
@property(nonatomic) BOOL excludeFromOwnCapture;
// a click outside it said as its blur (its spec's "dismissOnOutsideClick": 1 yes, 0 no, -1 not said: yes for a
// non-activating panel), mac_outside_click: watched while it is shown (outsideArmed), the blur said once till it is
// shown or focused again (blurSaid; the resign key AppKit may post after, as the app hides it, said no more)
@property(nonatomic) int outsideDismiss;
@property(nonatomic) BOOL outsideArmed;
@property(nonatomic) BOOL blurSaid;
@property(nonatomic) BOOL hiddenByApp;
@property(nonatomic, weak) NSWindow *missionControlObservedWin;
// A regular window explicitly brought back by the app activates it once its new frame is visible.
@property(nonatomic) BOOL activateOnReveal;
// Set when `mb_host_window_set_visible(wid, 1)` orders a window front and cleared after its reveal frame or first
// occlusion notification, so the immediate reveal frame draws even before WindowServer posts async occlusionState.
@property(nonatomic) BOOL revealing;
// (brought out (shown, to the front) by the app or the run till then, MB_HOST_MEDIA_TIME's: before the window server
// says it is uncovered, the window is not taken for hidden and what it draws is not given back (tell_state); 0 none)
@property(nonatomic) CFTimeInterval revealUntil;
@property(nonatomic) BOOL clearWindow;
@property(nonatomic) BOOL embedded;
// an embedded surface's flags (embed_flags.h: MB_EMBED_NON_ACTIVATING, MB_EMBED_CLICK_THROUGH), known ones only; 0 for
// every window of the app's own (mb_embed_attach_ex, mb_embed_set_flags)
@property(nonatomic) int32_t embedFlags;
// an embedded surface's frames built out of sight (embed_away_frame): whether it has built any, seen or not; the size
// of its last, as attached before one (one squeezed to nothing is built at it); a frame asked for from outside it has
// not built; the one put off to come (away_frames.h)
@property(nonatomic) BOOL framed;
@property(nonatomic) NSSize framedSize;
@property(nonatomic) BOOL outsideOwed;
@property(nonatomic) BOOL awayTimed;
// Synchronous single-surface present requested by mb_embed_present_now(); isolated from DisplayLink frames.
@property(nonatomic) BOOL presentNow;
@property(nonatomic) BOOL presentNowOk;
// mb_embed_present_now_ex's own drawFrame let in once (its first frame only, taken as that frame begins): any other
// asked while the present is under way, a tick: of the same view inside it included, asked for later (drawFrame)
@property(nonatomic) BOOL presentNowEntry;
// The canvas's layer hidden by mb_embed_clear_visual: shown again with the next frame presented, in its transaction
// (mb_host_present), that frame presented with its transaction (drawFrame) so the layer never shows the frame before.
@property(nonatomic) BOOL visualCleared;
@property(nonatomic) int backdrop;
@property(nonatomic, strong) NSVisualEffectView *backdropView;
// desired backdrop rect state (recorded by setters; applied on the window's next presented frame)
@property(nonatomic) BOOL backdropRectOn;
@property(nonatomic) double backdropRectX;
@property(nonatomic) double backdropRectY;
@property(nonatomic) double backdropRectW;
@property(nonatomic) double backdropRectH;
@property(nonatomic) double backdropRectWantRadius;
@property(nonatomic) double backdropRectOpacity;
@property(nonatomic) int backdropRectAppearance;
// applied backdrop rect view state
@property(nonatomic, strong) NSView *backdropRectView;
@property(nonatomic) BOOL backdropRectIsGlass;
@property(nonatomic) BOOL backdropRectHasFrame;
@property(nonatomic) NSRect backdropRectFrame;
@property(nonatomic) double backdropRectRadius;
@property(nonatomic) double backdropRectMaskRadius;
@property(nonatomic) double backdropRectAppliedOpacity;
@property(nonatomic) int backdropRectAppliedAppearance;
@property(nonatomic, strong) NSColor *savedBgColor;
// Hardware keyCode -> exact framework key code dispatched to mb_cb.key on keyDown (paired for MB_OUTSIDE_KEY_UP).
@property(nonatomic, strong) NSMutableDictionary<NSNumber *, NSNumber *> *heldKeys;
@property(nonatomic, strong) NSMutableOrderedSet<NSNumber *> *physHeld;  // the keys told down, as pressed (mac_key_physical.h)
// Tracks whether MB_OUTSIDE_SPACE=1 was delivered to this surface so keyUp pairs
// back to the exact originating surface even if firstResponder moved within the same window.
@property(nonatomic) BOOL spaceHeld;
@property(nonatomic) BOOL closing;
@property(nonatomic) int32_t editCan;
// the words selected as copy takes them, as the app last said (@hostapi.selected_text: mb_host_selected_text)
@property(nonatomic, copy) NSString *selectedText;
@property(nonatomic) BOOL cachedWindowCornerValid;
@property(nonatomic) double cachedWindowCorner;
@property(nonatomic) BOOL hasOccObserver;
@property(nonatomic) int8_t cachedOccVisible;
@end
static uint64_t a11y_next_gen = 1;
@implementation MBWinSlot
- (instancetype)init {
  if ((self = [super init])) {
    _a11yGen = ++a11y_next_gen;
    _a11ySel = -1;
    _editCan = -1;
    _cachedOccVisible = -1;
    _backdropRectMaskRadius = -1.0;
    _backdropRectOpacity = 1.0;
    _backdropRectAppearance = -1;
    _backdropRectAppliedOpacity = 1.0;
    _backdropRectAppliedAppearance = -1;
  }
  return self;
}
- (void)setWin:(NSWindow *)win {
  if (_win != win) {
    _win = win;
    _cachedWindowCornerValid = NO;
    _cachedOccVisible = -1;
  }
}
- (void)dealloc {
  mb_hit_rects_free(&hitRects);
}
@end
// Per-frame cached system appearance & accessibility display settings; invalidated by KVO / notifications and on app activation.
static atomic_int cached_system_dark = -1;
static atomic_int cached_voiceover = -1;
static atomic_int cached_a11y_display_valid = 0;
static int32_t cached_reduce_motion = 0;
static int32_t cached_reduce_transparency = 0;
static int32_t cached_increase_contrast = 0;
static id a11y_display_observer = nil;
static id settings_active_observer = nil;
static void mac_invalidate_system_settings_caches(void) {
  atomic_store_explicit(&cached_system_dark, -1, memory_order_relaxed);
  atomic_store_explicit(&cached_voiceover, -1, memory_order_relaxed);
  atomic_store_explicit(&cached_a11y_display_valid, 0, memory_order_relaxed);
}
static void mac_install_settings_active_observer(void) {
  if (settings_active_observer) return;
  settings_active_observer = [[NSNotificationCenter defaultCenter]
      addObserverForName:NSApplicationDidBecomeActiveNotification
                  object:nil
                   queue:nil
              usingBlock:^(NSNotification *n) {
                (void)n;
                mac_invalidate_system_settings_caches();
              }];
}
_Static_assert(MB_WINS <= (1 << MB_WIN_KEY_WID_BITS), "a window's number fits its key");
#endif
static NSMutableDictionary<NSNumber *, MBWinSlot *> *win_slots;
// The windows of the run by number, mirrored for the frame's hot paths (win_slot_of): a slot of a number under
// MB_WINS read straight from an array, never boxed into an NSNumber and hashed. win_slots keeps each slot alive; the
// mirror never retains, so every change goes through win_slot_set / win_slot_remove, which put the mirror right before
// win_slots lets go of the slot it held. win_slots_mirror_owner is the dictionary the mirror was made of (held, so
// no other dictionary is ever made at its address): win_slots made again elsewhere (a test's) is read through
// win_slots itself until the mirror is made again of it.
static __unsafe_unretained MBWinSlot *win_slot_by_wid[MB_WINS];
static int win_slot_max_wid = -1;
static int win_slot_overflow_count = 0;  // slots of a number outside 0..MB_WINS-1 (only win_slots has them)
static NSMutableDictionary<NSNumber *, MBWinSlot *> *win_slots_mirror_owner = nil;

// The mirror made again of win_slots as it is now (a win_slots just made: empty).
static inline void win_slots_reset_mirror(void) {
  memset(win_slot_by_wid, 0, sizeof win_slot_by_wid);
  win_slot_max_wid = -1;
  win_slot_overflow_count = 0;
  win_slots_mirror_owner = win_slots;
  for (NSNumber *k in win_slots) {
    int wid = k.intValue;
    if (wid >= 0 && wid < MB_WINS) {
      win_slot_by_wid[wid] = win_slots[k];
      if (wid > win_slot_max_wid) win_slot_max_wid = wid;
    } else {
      win_slot_overflow_count++;
    }
  }
}
static inline void win_slot_remove(int wid) {
  if (!win_slots) return;
  if (win_slots != win_slots_mirror_owner) win_slots_reset_mirror();
  if (wid >= 0 && wid < MB_WINS) {
    // (the mirror let go of first: win_slots' release may free the slot)
    win_slot_by_wid[wid] = nil;
    [win_slots removeObjectForKey:@(wid)];
    while (win_slot_max_wid >= 0 && !win_slot_by_wid[win_slot_max_wid]) win_slot_max_wid--;
  } else {
    if (win_slots[@(wid)] != nil && win_slot_overflow_count > 0) win_slot_overflow_count--;
    [win_slots removeObjectForKey:@(wid)];
  }
}
static inline void win_slot_set(int wid, MBWinSlot *slot) {
  if (!slot) {
    win_slot_remove(wid);
    return;
  }
  if (!win_slots) win_slots = [NSMutableDictionary new];
  if (win_slots != win_slots_mirror_owner) win_slots_reset_mirror();
  if (wid >= 0 && wid < MB_WINS) {
    // (the mirror on the new slot, held by the caller, before win_slots lets go of one it replaces)
    win_slot_by_wid[wid] = slot;
    if (wid > win_slot_max_wid) win_slot_max_wid = wid;
    win_slots[@(wid)] = slot;
  } else {
    BOOL had_overflow = win_slots[@(wid)] != nil;
    win_slots[@(wid)] = slot;
    if (!had_overflow) win_slot_overflow_count++;
  }
}
static inline MBWinSlot *win_slot_of(int wid) {
  if (!win_slots) return nil;
  if (wid >= 0 && wid < MB_WINS && win_slots == win_slots_mirror_owner) return win_slot_by_wid[wid];
  return win_slots[@(wid)];
}
// Whether the mirror holds every window of the run (the hot enumerations walk it instead of win_slots).
static inline BOOL win_slot_mirror_complete(void) {
  return win_slots != nil && win_slots == win_slots_mirror_owner && win_slot_overflow_count == 0;
}

// Snapshot live window slots so re-entrant callbacks / synchronous drawFrame / AppKit
// notifications that open or close windows cannot mutate win_slots during fast enumeration
// or dispatch into a slot that was already closed (or replaced at the same wid).
static void for_each_live_win_slot(void (^fn)(NSNumber *key, MBWinSlot *slot)) {
  if (win_slot_mirror_complete()) {
    int wids[MB_WINS], n = 0;
    // Strong references keep removed slots alive until the identity checks finish.
    MBWinSlot *snap[MB_WINS];
    for (int wid = 0; wid <= win_slot_max_wid; wid++) {
      if (!win_slot_by_wid[wid]) continue;
      wids[n] = wid;
      snap[n++] = win_slot_by_wid[wid];
    }
    for (int i = 0; i < n; i++) {
      int wid = wids[i];
      if (win_slot_of(wid) != snap[i]) continue;
      fn(@(wid), snap[i]);
    }
    return;
  }
  if (!win_slots.count) return;
  NSDictionary<NSNumber *, MBWinSlot *> *snap = [win_slots copy];
  for (NSNumber *k in snap) {
    MBWinSlot *slot = snap[k];
    if (win_slots[k] != slot) continue;
    fn(k, slot);
  }
}

#ifndef MB_WIN_SLOTS_ONLY
static uint8_t win_close_pending[MB_WINS];
static unsigned win_close_gen[MB_WINS];
static unsigned win_close_gen_next = 1;
static int win_active;  // the window in place (0, the first, between frames and input)
static int win_making;  // the window whose views are being made (their layer its: makeBackingLayer)
static BOOL embed_mode = NO;
static mb_unhandled_key_fn embed_unhandled_key_cb = NULL;
static mb_unhandled_key_handler_fn embed_unhandled_key_handler_cb = NULL;
static void *embed_unhandled_key_handler_ctx = NULL;
static void a11y_swap(MBWinSlot *from, MBWinSlot *to);

static double window_content_zoom;  // (below: the zoom of the window in place)

// Window `wid` put in place: its view and box, its native views' view, its drawing.
static void win_use(int wid) {
  if (wid == win_active) return;
  MBWinSlot *to = win_slot_of(wid);
  if (!to) return;
  MBWinSlot *from = win_slot_of(win_active);
  if (from) {
    a11y_swap(from, to);
    from.zoom = window_content_zoom;
  }
  window_content_zoom = to.zoom > 0 ? to.zoom : 1.0;
  win_active = wid;
  the_view = to.view;
  the_box = to.box;
  mb_views_use(wid);
  mb_render_use(wid);
}

static int go_back(int wid) {
  if (!back_cb || wid < 0) return 0;
  MBWinSlot *slot = win_slot_of(wid);
  if (!slot || !slot.backOn) return 0;
  int back = win_active;
  win_use(wid);
  back_cb(wid, 2, 0, 1, 0);
  win_use(back);
  return 1;
}

// Configures transparent window + Core Animation layers for clear/panel windows and disables AppKit's default
// utility/window close animation (`NSWindowAnimationBehaviorNone`) when requested, preventing WindowServer from
// snapshotting and compositing transparent `(0,0,0,0)` corner pixels outside rounded panels as solid black on hide/close.
static void mac_apply_clear_surface(NSWindow *w, NSView *box, NSView *under, MBView *v, BOOL disable_animation) {
  if (w) {
    w.opaque = NO;
    w.backgroundColor = NSColor.clearColor;
    if (disable_animation) w.animationBehavior = NSWindowAnimationBehaviorNone;
  }
  if (box) {
    box.wantsLayer = YES;
    if (box.layer) {
      box.layer.opaque = NO;
      box.layer.backgroundColor = NULL;
    }
    if (!under) {
      for (NSView *sub in box.subviews) {
        if (sub != v && sub.layer) {
          sub.layer.opaque = NO;
          sub.layer.backgroundColor = NULL;
        }
      }
    }
  }
  if (under && under.layer) {
    under.layer.opaque = NO;
    under.layer.backgroundColor = NULL;
  }
  if (v && v.layer) v.layer.opaque = NO;
}

// App-managed window helpers (borderless floating bars, transparent overlays, rounded panels).
static void mac_mission_control_sync_timer(void);
NSWindow *mb_app_window_of(int wid) { return win_slot_of(wid).win; }
void mb_app_manage_window(int wid) {
  MBWinSlot *slot = win_slot_of(wid);
  if (!slot) return;
  slot.view.held = NO;
  mac_mission_control_sync_timer();
}
void mb_app_window_clear(int wid) {
  MBWinSlot *slot = win_slot_of(wid);
  NSWindow *w = slot.win;
  if (!w) return;
  slot.clearWindow = YES;
  mb_render_set_clear(wid, 1);
  mac_apply_clear_surface(w, slot.box, nil, slot.view, YES);
}
void mb_app_window_round(int wid, double radius) {
  MBWinSlot *slot = win_slot_of(wid);
  if (!slot || !slot.win) return;
  slot.clearWindow = YES;
  NSWindow *w = slot.win;
  mb_render_set_clear(wid, 1);
  mac_apply_clear_surface(w, slot.box, nil, slot.view, YES);
  CALayer *vl = slot.view.layer;
  if (vl) {
    vl.opaque = NO;
    vl.cornerRadius = radius;
    vl.cornerCurve = kCACornerCurveContinuous;
    vl.masksToBounds = YES;
  }
  if (w.contentView && w.contentView != slot.view) {
    w.contentView.wantsLayer = YES;
    CALayer *cl = w.contentView.layer;
    cl.opaque = NO;
    cl.backgroundColor = NULL;
    cl.cornerRadius = radius;
    cl.cornerCurve = kCACornerCurveContinuous;
    cl.masksToBounds = YES;
  }
  [w invalidateShadow];
}
// Whether a window opened beside the first is a rounded panel or borderless window ("cornerRadius" above 0).
static BOOL mac_slot_rounded(MBWinSlot *slot) {
  return slot && (slot.panel || slot.borderless) && slot.cornerRadius > 0.0;
}
static void mac_round_layer(CALayer *l, double radius) {
  if (!l) return;
  l.cornerRadius = radius;
  l.cornerCurve = kCACornerCurveContinuous;
  l.masksToBounds = YES;
}
// A rounded window's box ground: none under a material or on a transparent window, else its kept ground resolved for
// the window's appearance now. A dynamic colour's CGColor is only what it resolves to when asked, so it is asked again
// as the appearance changes (MBView's viewDidChangeEffectiveAppearance).
static void mac_slot_box_ground(MBWinSlot *slot) {
  CALayer *l = slot.box.layer;
  if (!l) return;
  if (slot.clearWindow || slot.backdrop) {
    l.backgroundColor = NULL;
    return;
  }
  NSColor *c = slot.savedBgColor ?: NSColor.windowBackgroundColor;
  NSAppearance *a = slot.win.effectiveAppearance ?: NSApp.effectiveAppearance;
  if (a) [a performAsCurrentDrawingAppearance:^{ l.backgroundColor = c.CGColor; }];
  else l.backgroundColor = c.CGColor;
}
// The system's appearance asked again where it may have changed unseen (a window shown again after it was hidden while
// the system switched, which tells a hidden window's view nothing): the cached answer dropped and a rounded window's
// box ground resolved again for its appearance now.
static void mac_slot_appearance_refresh(MBWinSlot *slot) {
  atomic_store_explicit(&cached_system_dark, -1, memory_order_relaxed);
  if (mac_slot_rounded(slot)) mac_slot_box_ground(slot);
}
// Every rounded window's box ground resolved again (the system's appearance switched).
static void mac_rounded_slots_box_ground(void) {
  for_each_live_win_slot(^(NSNumber *k, MBWinSlot *slot) {
    (void)k;
    if (mac_slot_rounded(slot)) mac_slot_box_ground(slot);
  });
}
// A rounded panel or borderless window's layers cut to its radius with the continuous curve: its box, its view and the
// backdrop material behind them (mac_apply_backdrop), so neither its ground nor the material shows past its corners.
static void mac_apply_slot_round(MBWinSlot *slot) {
  if (slot) slot.cachedWindowCornerValid = NO;
  if (!mac_slot_rounded(slot) || !slot.win) return;
  double radius = slot.cornerRadius;
  // The window itself stays transparent. Only the clipped box can supply an opaque ground.
  if (!slot.clearWindow && !slot.savedBgColor) {
    CGColorRef ground = slot.box.layer.backgroundColor;
    slot.savedBgColor = ground && CGColorGetAlpha(ground) == 1.0 ? [NSColor colorWithCGColor:ground]
                                                                : NSColor.windowBackgroundColor;
  }
  slot.win.opaque = NO;
  slot.win.backgroundColor = NSColor.clearColor;
  if (slot.box) {
    slot.box.wantsLayer = YES;
    mac_round_layer(slot.box.layer, radius);
    slot.box.layer.opaque = NO;
    mac_slot_box_ground(slot);
  }
  if (slot.view) mac_round_layer(slot.view.layer, radius);
  if (slot.backdropView) {
    slot.backdropView.wantsLayer = YES;
    mac_round_layer(slot.backdropView.layer, radius);
  }
  [slot.win invalidateShadow];
}
static void (*app_reopen_cb)(void);
void mb_app_set_reopen(void (*fn)(void)) { app_reopen_cb = fn; }

// Which window of the run an event is of: the window it came to, else the key window (a menu's item chosen).
static int win_of(NSWindow *w) {
  if (win_slot_mirror_complete()) {
    for (int k = 0; k <= win_slot_max_wid; k++) {
      MBWinSlot *s = win_slot_by_wid[k];
      if (s && s.win == w) return k;
    }
    return -1;
  }
  for (NSNumber *k in win_slots)
    if (win_slots[k].win == w) return k.intValue;
  return -1;
}
// The window of the run that is the key window now (the one a menu's item chosen is for), -1 where none is.
static int key_wid(void) {
  int k = win_of(NSApp.keyWindow);
  if (k >= 0) return k;
  for (NSNumber *n in win_slots)
    if (win_slots[n].win.isKeyWindow) return n.intValue;
  return -1;
}
static MBWinSlot *slot_of_window(NSWindow *w) {
  int k = w ? win_of(w) : -1;
  return k >= 0 ? win_slot_of(k) : nil;
}
// The one way in for what a view hands the app (late_event.h): its window's number where the view is the one its
// window's slot holds now, else -1, handed to no one: its window has closed, or another window has opened under its
// number since (win_open takes the least number free), so the number alone never says which window a view is of. Every
// method of MBView that reaches the app asks it first (MB_VIEW_IN) and passes its explicit `wid` down to callbacks.
static int view_wid(MBView *v) {
  if (!v) return -1;
  if (!win_slots) return v.wid;  // (no window of the run made yet: the first's)
  MBWinSlot *s = win_slot_of(v.wid);
  return mb_event_window(v.wid, s != nil && s.view == v);
}
// (a method of MBView: nothing past here for a view whose window has closed, its value given back)
#define MB_VIEW_IN(...)                       \
  do {                                        \
    if (view_wid(self) < 0) return __VA_ARGS__; \
  } while (0)

// The app's own callbacks (mb_host_run's): input handed to it with explicit window ID, put in place for it.
static mb_callbacks app_cb;
#define IN_EXPLICIT_WINDOW(wid_expr, call)                                            \
  do {                                                                                \
    int wid_ = (wid_expr);                                                            \
    BOOL open_ = !win_slots ? (wid_ >= 0) : (wid_ >= 0 && win_slot_of(wid_) != nil); \
    if (mb_event_window(wid_, open_) < 0) break;                                      \
    int back_ = win_active;                                                           \
    win_use(wid_);                                                                    \
    call;                                                                             \
    win_use(back_);                                                                   \
  } while (0)
static void win_pointer(int32_t wid, int32_t k, double x, double y, int32_t b) {
  IN_EXPLICIT_WINDOW(wid, if (app_cb.pointer) app_cb.pointer(wid_, k, x, y, b));
}
static void win_wheel(int32_t wid, double x, double y, double dx, double dy, int32_t ph) {
  IN_EXPLICIT_WINDOW(wid, if (app_cb.wheel) app_cb.wheel(wid_, x, y, dx, dy, ph));
}
// What macOS or the app's menu does with a key whatever has the keyboard: ⌘Q, ⌘H, ⌥⌘H, ⌘M, ⌃⌘F.
static BOOL mac_system_key(NSEventModifierFlags m, NSString *c) {
  NSEventModifierFlags cmd = NSEventModifierFlagCommand;
  return (m == cmd && ([c isEqualToString:@"q"] || [c isEqualToString:@"h"] || [c isEqualToString:@"m"])) ||
         (m == (cmd | NSEventModifierFlagOption) && [c isEqualToString:@"h"]) ||
         (m == (cmd | NSEventModifierFlagControl) && [c isEqualToString:@"f"]);
}
// The window cycling's: ⌘` and ⇧⌘`. The physical grave key (50) can produce < and > on ISO layouts.
static BOOL mac_cycle_key(NSEventModifierFlags m, unsigned short kc, NSString *c) {
  return (m == NSEventModifierFlagCommand || m == (NSEventModifierFlagCommand | NSEventModifierFlagShift)) &&
         (kc == 50 || [c isEqualToString:@"`"] || [c isEqualToString:@"~"]);
}
static NSEventModifierFlags mac_key_flags(NSEvent *e) {
  return e.modifierFlags & (NSEventModifierFlagShift | NSEventModifierFlagControl | NSEventModifierFlagOption |
                            NSEventModifierFlagCommand);
}

// Whether the app was asked about key `e` before a page had it (mac_page_keys.h), and whether the one being handed in now
// was: said with it (MB_KEY_OFFERED, ui's on_key), so the app's window-wide keys are not asked again.
static char mac_key_offered_key;
static BOOL mac_key_offered(NSEvent *e) { return objc_getAssociatedObject(e, &mac_key_offered_key) != nil; }
static void mac_key_offer(NSEvent *e) {
  objc_setAssociatedObject(e, &mac_key_offered_key, @YES, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
}
#ifndef MB_KEY_OFFERED
#define MB_KEY_OFFERED (1 << 16)
#endif
// Asked of the app (mb_window_key_fn) about a key nothing took, last of all (@ui.set_window_key_left_handler): with it
// and no key, whether anyone is there to ask.
#ifndef MB_KEY_LEFT_OVER
#define MB_KEY_LEFT_OVER (1 << 17)
#endif
#ifndef MB_KEY_REPEAT
#define MB_KEY_REPEAT (1 << 18)
#endif
static BOOL key_down_offered;
// (what a page left, mac_page_keys.h)
static BOOL mac_page_refused;
static BOOL mac_page_refuse(MBView *v);
static BOOL mac_page_typed(NSWindow *w, NSEvent *e);
static void win_key(int32_t wid, int32_t k, int32_t m) {
  if (key_down_offered && k) m |= MB_KEY_OFFERED;
  IN_EXPLICIT_WINDOW(wid, if (app_cb.key) app_cb.key(wid_, k, m));
}
static void win_text(int32_t wid, int32_t k, moonbit_string_t s, int32_t a, int32_t b) {
  int wid_ = wid;
  BOOL open_ = !win_slots ? (wid_ >= 0) : (wid_ >= 0 && win_slot_of(wid_) != nil);
  if (mb_event_window(wid_, open_) < 0) {
    if (s) moonbit_decref(s);
    return;
  }
  int back_ = win_active;
  win_use(wid_);
  if (app_cb.text) app_cb.text(wid_, k, s, a, b);
  else if (s) moonbit_decref(s);
  win_use(back_);
}
static BOOL cur_key_down_active;
static BOOL cur_key_down_repeat;
static unsigned short cur_key_down_kc;
static MBWinSlot *cur_key_down_slot;
static MBNonModKeys mac_orphan_non_mod_keys;
static uint32_t mac_non_mod_key_down_seq;

static void mac_held_record(MBWinSlot *slot, unsigned short kc, int32_t code) {
  if (!slot || code == 0) return;
  if (!slot.heldKeys) slot.heldKeys = [NSMutableDictionary dictionary];
  slot.heldKeys[@(kc)] = @(code);
}
static int32_t mac_held_take(MBWinSlot *slot, unsigned short kc) {
  if (!slot || !slot.heldKeys.count) return 0;
  NSNumber *n = slot.heldKeys[@(kc)];
  if (!n) return 0;
  [slot.heldKeys removeObjectForKey:@(kc)];
  return n.intValue;
}
#include "mac_key_physical.h"

static void mac_held_release_all(MBWinSlot *slot) {
  mac_phys_all_up(slot);
  if (!slot || !slot.heldKeys.count) return;
  NSArray<NSNumber *> *codes = [slot.heldKeys.allValues copy];
  [slot.heldKeys removeAllObjects];
  for (NSNumber *n in codes) {
    if (n.intValue) mb_host_outside(MB_OUTSIDE_KEY_UP, n.intValue, 0);
  }
}
static void mac_send_key(int wid, int32_t code, int32_t mods) {
  if (cur_key_down_active && code != 0) {
    if (cur_key_down_slot) mac_held_record(cur_key_down_slot, cur_key_down_kc, code);
    if (cur_key_down_repeat) mods |= MB_KEY_REPEAT;
  }
  mb_cb.key(wid, code, mods);
}

// A focus notice names its window explicitly; the current NSEvent may belong to a different one.
static void window_modifiers(int wid, BOOL active) {
  // (a window that has closed: nothing told the app of it, what it held gone with it; keys held with no window's slot
  // let go of, as on any window's leaving)
  if (mb_event_window(wid, win_slot_of(wid) != nil) < 0) {
    if (!active) mb_non_mod_keys_clear(&mac_orphan_non_mod_keys);
    return;
  }
  NSEventModifierFlags m = active ? [NSEvent modifierFlags] : 0;
  int mods = ((m & NSEventModifierFlagShift) ? 1 : 0) | ((m & NSEventModifierFlagControl) ? 2 : 0) |
             ((m & NSEventModifierFlagOption) ? 4 : 0) | ((m & NSEventModifierFlagCommand) ? 8 : 0);
  int back = win_active;
  win_use(wid);
  if (!active) {
    MBWinSlot *s = win_slot_of(wid);
    if (s) {
      s.spaceHeld = NO;
      mb_non_mod_keys_clear(&s->physNonModKeys);
    }
    mb_non_mod_keys_clear(&mac_orphan_non_mod_keys);
    mb_host_outside(MB_OUTSIDE_SPACE, 0, 0);
    mac_held_release_all(s);
  }
  app_cb.key(wid, 0, mods);
  win_use(back);
}
// the press under way (what @hostapi.window_drag drags the window with)
static NSEvent *down_event;
// Keep window movement restricted to mouseDown, but allow a file drag after a threshold.
static NSEvent *file_drag_event;
static int down_secondary;
// whether the press under way went to the window (@hostapi.window_drag), and the one before it: a double click is the
// window's only where its first press was the window's too (not a button's there, gone with that press)
static bool down_dragged, last_down_dragged;
static const char *shot_path;
static void tell_state(void);
static void tell_state_with_rebind(BOOL already_rebound);
static void bring_back(void);  // the window out again (below: the app's life on the Mac)
static void bring_slot_front(MBWinSlot *slot);
static BOOL window_is_full_screen(NSWindow *w);
static void cancel_pending_hide(MBWinSlot *slot);
static void slot_revealed(MBWinSlot *slot);
static void hide_window_safely(NSWindow *w, MBWinSlot *slot, BOOL record_put_away);
static void mac_center_on_size(NSWindow *w, NSScreen *screen, NSSize want);
static void mac_center_on(NSWindow *w, NSScreen *screen);
static void mac_primary_flush(MBWinSlot *slot);
static void mac_primary_capture_initial_normal(MBWinSlot *slot);
static BOOL primary_restoring = NO;
static BOOL primary_preserve_unmoved = NO;
static BOOL primary_zoom_restore_normal = NO;
static uint32_t primary_normal_display_id = 0;
static BOOL primary_awaiting_relocation = NO;
static MbPlaceRect primary_reloc_bounds[16];
static MbPlaceRect primary_reloc_works[16];
static int primary_reloc_count = 0;
static double primary_reloc_deadline = 0.0;
static BOOL primary_last_screen_valid = NO;
static BOOL primary_last_screen_from_live = NO;
static uint32_t primary_last_screen_display_id = 0;
static MbPlaceRect primary_last_screen_bounds;
static MbPlaceRect primary_last_screen_work;
static void mac_primary_clear_relocation(void);
static void mac_primary_sync_baseline_on_reveal(MBWinSlot *slot);
static NSRect primary_fallback_frame;
static NSRect primary_zoomed_rect;
static NSTimer *primary_save_timer = nil;
// Hide to tray (@hostapi.set_hide_to_tray): the first window minimized or put away goes to the tray icon, and the app
// leaves the Dock (Accessory) while that window is out of sight, coming back to it (Regular) as the window is brought
// back. tray_demoted: the Dock left by this alone, what bring_back undoes (never the app's own Accessory:
// set_dock_visible(false), LSUIElement).
static int hide_to_tray_enabled = 0;
static BOOL tray_demoted = NO;
static BOOL mac_can_hide_to_tray(void);
static BOOL mac_minimize_to_tray(NSWindow *w);
static void mac_tray_demote(void);
static BOOL mac_tray_promote(void);
static void mac_sync_tray_dock_policy(void);
// (each window brought front bumps it: bring_back's second activation, a turn later, only while none came after it)
static uint64_t front_gen;
static void pause_all_links(void);
static void rebind_all_links(void);
static void rebind_all_links_for(MBView *skip_watchdog);
static void trim_all_renders(BOOL force_all);
static void clear_stale_sleep_if_active(NSWindow *w);
static void screen_changed(NSWindow *w);
// The run's windows and the screens there are, as last said to the renderer (@hostapi.present_sample): the screens
// counted again only as they change (screen_changed), not each frame.
static int screens_known = -1, windows_said = -1, screens_said = -1;
static void said_windows(void) {
  if (screens_known < 0) screens_known = (int)NSScreen.screens.count;
  int windows = win_slots.count > 0 ? (int)win_slots.count : 1;
  if (windows == windows_said && screens_known == screens_said) return;
  windows_said = windows;
  screens_said = screens_known;
  mb_render_said_windows(windows, screens_known);
}
static BOOL system_powering_off;
static double system_powering_off_at;
static BOOL update_startup_check(void);
static void update_commit_health_once(void);
static void update_apply_at_quit(void);
static void update_log(NSString *s);
void mb_host_update_mark_ready(void);
// Whether the window can be seen now (tell_state's `shown`: not hidden, minimized, covered or asleep).
static int window_seen = 1;
// How far what no shown window holds was given back since one was last shown or brought out (maybe_trim_hidden): 0
// not given back, 1 given back hidden (kept-warm windows kept), 2 given back with the displays off (all of it).
static int hidden_trimmed_level;
// Only while waiting to give back shared drawing, on the main queue. A callback already
// in progress must never take a later hide for the one it was armed for.
static dispatch_source_t hidden_trim_timer, hidden_trim_pressure;
static uint64_t hidden_trim_generation;
static BOOL hidden_trim_after_frame;
static void hidden_trim_due(uint64_t generation);
static void maybe_trim_hidden(void);
static void cancel_hidden_trim(void) {
  if (!hidden_trim_timer) return;
  dispatch_source_cancel(hidden_trim_timer);
  if (hidden_trim_pressure) dispatch_source_cancel(hidden_trim_pressure);
  hidden_trim_timer = hidden_trim_pressure = nil;
  hidden_trim_after_frame = NO;
}
static void reset_hidden_trim(void) {
  cancel_hidden_trim();
  hidden_trimmed_level = 0;
}
static BOOL outside_frame_asked;
// what comes from outside is being told the app: a frame it asks an embedded surface for is from outside (outsideOwed)
static BOOL outside_telling;
static uint64_t put_away_at;  // CLOCK_MONOTONIC's ns as the window was closed (0: it is out)
// the first closed by its person and put away (op 8's | 4): set as it is ordered out, let go of as it is brought back
// or seen shown again; apart from put_away_at, whose time is say_shown's (cleared as any window of the run shows)
static int first_put_away;
// (the first being ordered out as it is put away: what its going tells meanwhile, synchronously (a resign-key
// notification), with the window still visible, never reads it as shown again)
static int first_putting_away;
static uint64_t asleep_at;    // as the Mac went to sleep (0: awake)
static uint64_t woke_said_at; // when say_shown was already said on wake (0: none)
static int screens_asleep;    // 1 while the displays are asleep
static int looked_at_run(void);
static BOOL displays_off(void) { return asleep_at != 0 || screens_asleep != 0; }
static BOOL sleep_holds_links(void) { return displays_off() && !looked_at_run(); }
static BOOL view_window_shown(MBView *v);
static inline BOOL view_window_shown_slot(MBView *v, MBWinSlot *slot);
static BOOL window_is_seen(NSWindow *w);
static const char *script;

#ifndef MB_HOST_MEDIA_TIME
#define MB_HOST_MEDIA_TIME() CACurrentMediaTime()
#endif
#ifndef MB_HOST_MONO_NS
#define MB_HOST_MONO_NS() clock_gettime_nsec_np(CLOCK_MONOTONIC)
#endif
// (the run's wake timer come for the wake it is armed for, `due`: counted by the tests)
#ifndef MB_HOST_WAKE_ARMED
#define MB_HOST_WAKE_ARMED(ms) ((void)(ms))
#endif
#ifndef MB_HOST_WAKE_FIRED
#define MB_HOST_WAKE_FIRED(due) ((void)(due))
#endif
// (a display link's tick come for view `v`, whatever it then draws: counted by the tests)
#ifndef MB_HOST_LINK_TICKED
#define MB_HOST_LINK_TICKED(v) ((void)(v))
#endif
// Fallback delay before a shown standalone window rebinds a silently stalled display link and draws.
#ifndef MB_MAC_STANDALONE_LINK_WATCHDOG_MS
#define MB_MAC_STANDALONE_LINK_WATCHDOG_MS 260
#endif

#ifndef MB_MAC_LOW_POWER_MODE
#define MB_MAC_LOW_POWER_MODE() (NSProcessInfo.processInfo.lowPowerModeEnabled ? 1 : 0)
#endif

// macOS 13 fallback display link backed by a strict main-queue dispatch timer: zero wakeups while paused,
// avoids NSTimer coalescing in background/headless runs, matches screen maximumFramesPerSecond or
// preferredFrameRateRange, and mirrors CADisplayLink target ownership (strong until invalidate).
@interface MBFallbackDisplayLink : NSObject <MBDisplayLink>
- (instancetype)initWithView:(NSView *)view target:(id)target selector:(SEL)sel;
@end

@implementation MBFallbackDisplayLink {
  __weak NSView *_view;
  id _target;
  SEL _selector;
  BOOL _added;
  dispatch_source_t _timer;
  uint64_t _timerGen;
  double _timerPeriod;
  BOOL _paused;
  BOOL _invalidated;
  CFTimeInterval _timestamp;
  CFTimeInterval _targetTimestamp;
  CAFrameRateRange _preferredFrameRateRange;
}

- (instancetype)initWithView:(NSView *)view target:(id)target selector:(SEL)sel {
  self = [super init];
  if (self) {
    _view = view;
    _target = target;
    _selector = sel;
    _preferredFrameRateRange = CAFrameRateRangeDefault;
  }
  return self;
}

- (void)cancelTimer {
  _timerGen++;
  if (_timer) {
    dispatch_source_cancel(_timer);
    _timer = nil;
  }
}

- (void)dealloc {
  [self cancelTimer];
  _target = nil;
}

- (double)currentPeriod {
  double hz = 0.0;
  if (_preferredFrameRateRange.preferred > 0.0f) {
    hz = (double)_preferredFrameRateRange.preferred;
  } else {
    NSScreen *s = _view.window.screen ?: NSScreen.mainScreen;
    NSInteger maxHz = mb_apple_effective_max_hz(s ? s.maximumFramesPerSecond : 0, MB_MAC_LOW_POWER_MODE());
    hz = (double)(maxHz > 0 ? maxHz : 60);
    if (_preferredFrameRateRange.maximum > 0.0f && hz > (double)_preferredFrameRateRange.maximum) {
      hz = (double)_preferredFrameRateRange.maximum;
    }
    if (_preferredFrameRateRange.minimum > 0.0f && hz < (double)_preferredFrameRateRange.minimum) {
      hz = (double)_preferredFrameRateRange.minimum;
    }
  }
  if (hz < 1.0) hz = 60.0;
  if (hz > 240.0) hz = 240.0;
  return 1.0 / hz;
}

- (void)rescheduleTimer {
  [self cancelTimer];
  if (_invalidated || _paused || !_added) return;
  double period = [self currentPeriod];
  _timerPeriod = period;
  uint64_t gen = _timerGen;
  uint64_t ns = (uint64_t)llround(period * 1e9);
  if (ns < 1000000ULL) ns = 1000000ULL;
  dispatch_source_t src =
      dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, DISPATCH_TIMER_STRICT, dispatch_get_main_queue());
  if (!src) return;
  _timer = src;
  dispatch_source_set_timer(src, dispatch_time(DISPATCH_TIME_NOW, (int64_t)ns), ns, 0);
  __weak MBFallbackDisplayLink *weakSelf = self;
  dispatch_source_set_event_handler(src, ^{
    MBFallbackDisplayLink *strongSelf = weakSelf;
    if (!strongSelf) return;
    [strongSelf fireForGen:gen];
  });
  dispatch_resume(src);
}

- (void)fireForGen:(uint64_t)gen {
  if (_invalidated || _paused || gen != _timerGen) return;
  id target = _target;
  SEL sel = _selector;
  if (!target || !sel) {
    [self invalidate];
    return;
  }
  CFTimeInterval now = MB_HOST_MEDIA_TIME();
  _timestamp = now;
  _targetTimestamp = now + _timerPeriod;
  ((void (*)(id, SEL, id))objc_msgSend)(target, sel, self);
}

- (void)addToRunLoop:(NSRunLoop *)runloop forMode:(NSRunLoopMode)mode {
  if (_invalidated || !runloop || !mode) return;
  _added = YES;
  [self rescheduleTimer];
}

- (BOOL)isPaused {
  return _paused;
}

- (void)setPaused:(BOOL)paused {
  if (_paused == paused) return;
  _paused = paused;
  if (_paused) {
    [self cancelTimer];
  } else {
    [self rescheduleTimer];
  }
}

- (CFTimeInterval)timestamp {
  return _timestamp;
}

- (CFTimeInterval)targetTimestamp {
  return _targetTimestamp;
}

- (CAFrameRateRange)preferredFrameRateRange {
  return _preferredFrameRateRange;
}

- (void)setPreferredFrameRateRange:(CAFrameRateRange)range {
  _preferredFrameRateRange = range;
  if (_timer) {
    double next = [self currentPeriod];
    if (fabs(next - _timerPeriod) > 1e-4) [self rescheduleTimer];
  }
}

- (void)invalidate {
  if (_invalidated) return;
  _invalidated = YES;
  _added = NO;
  [self cancelTimer];
  _target = nil;
  _view = nil;
}
@end

#ifndef MB_MAKE_DISPLAY_LINK
static id<MBDisplayLink> mb_make_display_link(NSView *view, id target, SEL sel) {
  if (@available(macOS 14.0, *)) {
    return (id<MBDisplayLink>)[view displayLinkWithTarget:target selector:sel];
  }
  return [[MBFallbackDisplayLink alloc] initWithView:view target:target selector:sel];
}
#define MB_MAKE_DISPLAY_LINK(view, target, sel) mb_make_display_link((view), (target), (sel))
#endif
#ifndef MB_APP_IS_ACTIVE
#define MB_APP_IS_ACTIVE() (NSApp.isActive)
#endif
#ifndef MB_HOST_DISPLAY_ACTIVE
static BOOL mb_default_display_active(NSWindow *w) {
  NSScreen *s = w.screen ?: NSScreen.mainScreen;
  NSNumber *num = s.deviceDescription[@"NSScreenNumber"];
  CGDirectDisplayID did = num ? (CGDirectDisplayID)num.unsignedIntValue : CGMainDisplayID();
  return did ? CGDisplayIsActive(did) != 0 : YES;
}
#define MB_HOST_DISPLAY_ACTIVE(w) mb_default_display_active(w)
#endif
static double mb_normalize_display_mode_hz(double mode_hz, double min_interval, double max_interval) {
  if (isfinite(min_interval) && isfinite(max_interval) && min_interval > 0.0 && max_interval > 0.0 &&
      fabs(max_interval - min_interval) > 1e-6) {
    return 0.0;
  }
  return (isfinite(mode_hz) && mode_hz > 0.0) ? mode_hz : 0.0;
}
#ifndef MB_HOST_DISPLAY_MODE_HZ
static double mb_default_display_mode_hz(NSScreen *s) {
  NSTimeInterval lo = 0.0, hi = 0.0;
  if (s) {
    if (@available(macOS 12.0, *)) {
      lo = s.minimumRefreshInterval;
      hi = s.maximumRefreshInterval;
      if (mb_normalize_display_mode_hz(1.0, lo, hi) == 0.0) return 0.0;
    }
  }
  NSNumber *num = s.deviceDescription[@"NSScreenNumber"];
  CGDirectDisplayID did = num ? (CGDirectDisplayID)num.unsignedIntValue : CGMainDisplayID();
  if (!did) return 0.0;
  CGDisplayModeRef mode = CGDisplayCopyDisplayMode(did);
  if (!mode) return 0.0;
  double hz = CGDisplayModeGetRefreshRate(mode);
  CGDisplayModeRelease(mode);
  return mb_normalize_display_mode_hz(hz, lo, hi);
}
#define MB_HOST_DISPLAY_MODE_HZ(s) mb_default_display_mode_hz(s)
#endif

// A scripted run in stable mode (INVAR_SCRIPT with INVAR_BENCH=-1: screenshots) is settled, not paced: its frames are
// not the display's but drawn one after another as fast as they are made, on a clock of their own (1/60 s a frame,
// from 0), and none moves the clock on while the app awaits the host (what the frame just built said: an image
// decoding, a view loading — effect.mb's outside, told here by mb_host_awaiting; the host's events for them,
// mb_host_outside, end it): the app's time stands still until what it waits on is in, so what a frame shows does not
// hang on how fast the machine is. The app's timers (wake_after) are on that clock too. The script's
// steps count those frames; `shot` takes its picture of the frame at a declared moment on that clock (below).
static int settle;
static double settle_clock;        // ms, the frames' clock
static double settle_wake = -1;    // when the app asked to be woken, on that clock (-1: not)
static BOOL app_wants;             // the app (or the host for it) asked for a frame since the last one began
static BOOL in_app_frame;          // the app's frame is being built (what it asks for there, its frame's end says)
static MBView *frame_view;         // the view whose frame is currently being built (nil outside a frame)
static BOOL frame_presented;       // whether the current frame asked the renderer to present
static BOOL frame_present_failed;  // whether mb_host_present ran and returned 0 in the current frame
static BOOL frame_tx;              // whether the current frame has an explicit CATransaction open
static BOOL mac_backdrop_rect_owed(MBWinSlot *slot);
static void mac_backdrop_rect_apply(MBWinSlot *slot);
// (a present under way (mb_embed_present_now_ex): one asked inside it, from what its frame tells or calls, draws
// nothing, nor does a frame change inside it (drawWithWindow): the present's own frame is the one drawn)
static int present_now_depth;
static BOOL presented_deferred;    // an embedded view's receipt presented as the app's frame was built: told after it
static void presented_tell_soon(void);
// A frame from outside asked while the app's frame was being built (a nested run loop's: a sheet the frame ran), with no
// window shown: built once that frame is done (away_frame), not inside it, nor left till another comes.
static BOOL away_frame_after;
static void away_frame_soon(void);
static BOOL script_wants;          // the script goes on (its next step)
static int awaiting;               // what the app awaits from the host, as its last frame said
static char awaited_what[2048];    // what it awaits, as its last frame said
static mb_outside_fn outside_cb;   // who is told as that is done (host_native.pion's set_outside)
static void pump_soon(void);
static void script_next(void);
static int settled_run(void);
static void set_ground(void);

double mb_now_ms(void) { return MB_HOST_MEDIA_TIME() * 1000.0; }

#include "mac_font.h"

static void send_text(int wid, int kind, NSString *s, int a, int b) {
  mb_cb.text(wid, kind, mb_string_from_ns(s ?: @""), a, b);
}

// ⌘V (the key, or the menu bar's 粘贴): files on the clipboard (copied in Finder, or by an app that copies a picture as
// its file) or a picture are the app's ⌘V (1000 + v), which reads the clipboard for them (@hostapi.clip_read), as a
// page's paste takes the clipboard's files; so is HTML on it with ⌘V alone in a document that takes it (hostapi
// ime_action_rich); else its words, pasted (text kind 8: put in as typed, a step of its own to undo)
static BOOL paste_reads_html(MBView *v, NSPasteboard *pb, int mods) {
  return v.imeActive && v.pasteTakesHtml && mods == 8 && [pb availableTypeFromArray:@[ NSPasteboardTypeHTML ]] != nil;
}
static void paste_from(MBView *v, int wid, NSPasteboard *pb, int mods) {
  BOOL files = [pb canReadObjectForClasses:@[ NSURL.class ] options:@{NSPasteboardURLReadingFileURLsOnlyKey : @YES}];
  if (files || paste_reads_html(v, pb, mods) ||
      [pb canReadItemWithDataConformingToTypes:@[ NSPasteboardTypePNG, NSPasteboardTypeTIFF, @"public.image" ]]) {
    mac_send_key(wid, 1000 + 'v', mods);
  } else {
    NSString *s = [pb stringForType:NSPasteboardTypeString];
    if (s.length) send_text(wid, 8, s, 0, 0);
  }
}

static void run_script_step(int step);
// During standalone startup only the primary window's synchronous drawable can release it.
static BOOL main_starting, main_presented;
static void request_held_frame(MBView *v);
static void window_shown_now(void);
static void held_shown(MBView *v);
static double window_content_zoom = 1.0;
static mb_window_key_fn window_key;
static mb_pinch_fn pinch_cb;

void mb_host_set_window_zoom(double zoom) {
  if (zoom > 0) window_content_zoom = zoom;
}

void mb_host_set_window_key(mb_window_key_fn f) { window_key = f; }
void mb_host_set_key_physical(mb_key_physical_fn f) { key_physical = f; }
void mb_host_set_pinch(mb_pinch_fn f) { pinch_cb = f; }

static MBPinchEmit mac_pinch_emit(int wid) {
  if (!pinch_cb || wid < 0) return nil;
  return ^BOOL(int phase, NSPoint p, double mag, int mods) {
    return pinch_cb && pinch_cb(wid, phase, p.x, p.y, mag, mods);
  };
}

static void mac_pinch_cancel_view(MBView *v, int wid) {
  [v.pinch cancel:mac_pinch_emit(wid)];
}

static void mac_pinch_cancel_all(void) {
  if (win_slots.count == 0) mac_pinch_cancel_view(the_view, 0);
  for (MBWinSlot *slot in win_slots.allValues) mac_pinch_cancel_view(slot.view, slot.wid);
}

// the device beyond the window (device.pion): a key catcher's keys, the clipboard, awake, haptics
#include "apple_device.h"
// input to the screen measured (a drive's `latency`, scripts/latency.sh)
#include "mac_latency.h"
// the system's idle seconds (hostapi::system_idle_seconds)
#include "mac_idle.h"

static int32_t drop_pick(NSArray<NSURL *> *urls);

// Files dragged in from outside (Finder) and let go on the window (packages/ui/src/drop.pion): where they are held, posted on
// `invar.drop` as they move ({"type":"over","x","y"}, {"type":"left"}), then let go, with where each is and the pick
// their reading is, read once the app takes them as files ({"type":"drop","x","y","pick","paths":[{"path","dir",
// "size"}]}: a field, or a chat as this station's files, takes them by their paths, unread). Words dragged in (another
// app's text, a browser page's) are said only as they are let go, with what they say ({"type":"words","x","y","text"}):
// a field there takes them. Either let go here, the window comes to the front and has the keys, as a click on it would
// give them: what was let go into a field is typed on at once.
static void drop_post(NSString *json) {
  NSData *d = [json dataUsingEncoding:NSUTF8StringEncoding];
  mb_post("invar.drop", (const char *)d.bytes, d.length, NULL, 0);
}

// Whether what is dragged has files (Finder's): else it is words, when it has any.
static BOOL drag_has_files(id<NSDraggingInfo> info) {
  return [info.draggingPasteboard canReadObjectForClasses:@[ NSURL.class ]
                                                  options:@{NSPasteboardURLReadingFileURLsOnlyKey : @YES}];
}
static BOOL drag_has_words(id<NSDraggingInfo> info) {
  return [info.draggingPasteboard availableTypeFromArray:@[ NSPasteboardTypeString ]] != nil;
}

// how much later than its time the frame before reached the screen (mb_host_frame_late)
static double frame_late;
// The frame the app waits for (@hostapi.wake_after: a resident cycle's next step), by its time (ms, mb_now_ms's
// clock), or -1; the time of the frame being built (what wake_after counts from).
static double wake_for = -1, building_for = -1;
// INVAR_MAC_FRAME_TRACE=1 (apple_render.m's, the same lines): each tick that wants a frame and each window closed, one
// `invar.trace ...` line on stderr, ms. Unset, a cached int alone.
static int mac_frame_trace = -1;
static int mac_frame_trace_on(void) {
  if (mac_frame_trace < 0) {
    const char *v = invar_getenv("INVAR_MAC_FRAME_TRACE");
    mac_frame_trace = v && v[0] == '1' && v[1] == 0;
  }
  return mac_frame_trace;
}
// The display's own frame (ms), at its top rate, as the last tick found it: what the run's wake is woken ahead of (two
// of them, wake_arm). Not the link's period, which is a paced link's whole step (50 ms at 20 Hz): two of those ahead
// is more than the wait itself, so the timer fired at once and woke the link for every paced frame.
static double display_frame_ms = 1000.0 / 60.0;
// A wake is in presentation time. Start the link two refreshes before the CPU
// tick that will build that frame, allowing for its measured presentation lead.
static double display_lead_ms = 0;
static double wake_link_at(double due) { return due - (display_lead_ms + 2.0 * display_frame_ms); }
// A wake that is no window's (mb_host_wake_after outside any window's frame where no window is in place: an embedded
// run's, whose window 0 has no view): kept with the run's wake (wake_recount) till it is met.
static double loose_wake = -1;
// (the run's wake as each window asks it, and met: below, with mb_host_wake_after)
static void wake_recount(void);
static void wake_met_at(double now_ms);
static void wake_met(void) { wake_met_at(mb_now_ms()); }
static void wake_arm(double at);
static void wake_arm_backstop(double at, double late_ms, MBView *owner);
static void wake_rearm(void);
static void wake_disarm(void);
// The time the wake's timer is armed for (wake_arm: the latest armed; -1 none): what the run's wake is armed at already.
static double wake_armed_for = -1;
// How long after the wake it is armed for the timer comes (wake_arm_backstop: a paced link's own tick is the wake's
// frame, the timer there only should the link not tick); 0: two display frames before it (wake_arm).
static double wake_armed_late;
// When that backstop comes (mb_now_ms's clock): `late` after the wake, or sooner, ahead of the next wake of another
// window's after it (wake_arm_backstop), so none of theirs waits on a paced link that may stop.
static double wake_backstop_at = -1;
// the frames the links (and a settled run) have drawn
static int frames_drawn;

// Desired CADisplayLink frame-rate range for a given paced rate (0 = interactive/full-rate), the screen's own top
// rate (raw, never clamped) and Low Power Mode. Paced cycles keep (paced, paced, paced); Low Power Mode on >60 Hz
// displays keeps (30, 60, 60); active full-rate motion on >60 Hz displays raises minimum to 0.85 * top (at least
// max(61, top - 1)) so WindowServer does not lock multi-display or VRR/fractional high-Hz links down to 60 Hz;
// <=60 Hz keeps the default range.
static CAFrameRateRange mb_mac_desired_frame_rate_range(double paced, NSInteger raw_screen_max_hz, int low_power) {
  if (paced > 0.0) {
    float f = (float)paced;
    return CAFrameRateRangeMake(f, f, f);
  }
  if (raw_screen_max_hz > 60) {
    if (low_power) return CAFrameRateRangeMake(30.0f, 60.0f, 60.0f);
    float top = (float)raw_screen_max_hz;
    float lo = top * 0.85f;
    if (lo <= 60.0f) lo = fmaxf(61.0f, top - 1.0f);
    return CAFrameRateRangeMake(lo, top, top);
  }
  return CAFrameRateRangeDefault;
}

// The rate view `v`'s frames are made for (mb_apple_effective_max_hz: 60 in Low Power Mode on a faster screen), and
// the screen's own top rate and Low Power Mode it comes from (`raw`, `low`: either may be NULL). Kept per view while
// it has a window, the three together, till the screen or the power state changes (cachedScreenMaxHz = -1).
static NSInteger view_screen_hz(MBView *v, NSInteger *raw, int *low) {
  NSInteger r, hz;
  int lp;
  if (!v) {
    r = 0, lp = 0, hz = 0;
  } else if (v.cachedScreenMaxHz >= 0 && v.cachedRawScreenMaxHz >= 0 && v.cachedLowPower >= 0) {
    r = v.cachedRawScreenMaxHz, lp = v.cachedLowPower, hz = v.cachedScreenMaxHz;
  } else {
    NSScreen *s = v.window.screen ?: NSScreen.mainScreen;
    r = s ? s.maximumFramesPerSecond : 0;
    if (r < 0) r = 0;
    lp = MB_MAC_LOW_POWER_MODE() ? 1 : 0;
    hz = mb_apple_effective_max_hz(r, lp);
    if (v.window) {
      v.cachedRawScreenMaxHz = r;
      v.cachedLowPower = lp;
      v.cachedScreenMaxHz = hz;
    }
  }
  if (raw) *raw = r;
  if (low) *low = lp;
  return hz;
}

static NSInteger view_screen_max_hz(MBView *v) { return view_screen_hz(v, NULL, NULL); }

static double view_display_mode_hz(MBView *v) {
  if (!v) return 0.0;
  if (v.cachedDisplayModeHz >= 0.0) return v.cachedDisplayModeHz;
  NSScreen *s = v.window.screen ?: NSScreen.mainScreen;
  double hz = MB_HOST_DISPLAY_MODE_HZ(s);
  if (!isfinite(hz) || hz < 0.0) hz = 0.0;
  if (v.window) v.cachedDisplayModeHz = hz;
  return hz;
}

static int mac_screen_supports_p3(NSScreen *s) {
  if (!s) s = [NSScreen mainScreen];
  return (s && [s canRepresentDisplayGamut:NSDisplayGamutP3]) ? 1 : 0;
}

void mb_host_request_frame(void);

static void mac_sync_window_gamut_for_window(NSWindow *w) {
  int changed = 0;
  if (w) {
    MBWinSlot *slot = slot_of_window(w);
    int wid = (slot && slot.view) ? slot.view.wid : ((the_view && the_view.window == w) ? 0 : -1);
    if (wid >= 0) changed = mb_render_set_window_screen_p3(wid, mac_screen_supports_p3(w.screen));
  } else {
    if (win_slot_mirror_complete()) {
      for (int k = 0; k <= win_slot_max_wid; k++) {
        MBView *v = win_slot_by_wid[k].view;
        if (v) changed |= mb_render_set_window_screen_p3(v.wid, mac_screen_supports_p3(v.window.screen));
      }
    } else {
      for (NSNumber *k in win_slots) {
        MBView *v = win_slots[k].view;
        if (v) changed |= mb_render_set_window_screen_p3(v.wid, mac_screen_supports_p3(v.window.screen));
      }
    }
    if (the_view) changed |= mb_render_set_window_screen_p3(0, mac_screen_supports_p3(the_view.window.screen));
  }
  if (changed) mb_host_request_frame();
}

static void invalidate_view_screen_rate_cache(MBView *v) {
  if (!v) return;
  v.cachedScreenMaxHz = -1;
  v.cachedRawScreenMaxHz = -1;
  v.cachedLowPower = -1;
  v.cachedDisplayModeHz = -1.0;
}

static void invalidate_screen_max_hz_for_window(NSWindow *w) {
  if (w) {
    MBWinSlot *slot = slot_of_window(w);
    if (slot && slot.view) invalidate_view_screen_rate_cache(slot.view);
    if (the_view && the_view.window == w) invalidate_view_screen_rate_cache(the_view);
    return;
  }
  if (win_slot_mirror_complete()) {
    for (int k = 0; k <= win_slot_max_wid; k++) {
      invalidate_view_screen_rate_cache(win_slot_by_wid[k].view);
    }
  } else {
    for (NSNumber *k in win_slots) {
      invalidate_view_screen_rate_cache(win_slots[k].view);
    }
  }
  invalidate_view_screen_rate_cache(the_view);
}

static BOOL mac_window_occ_visible(NSWindow *w, MBWinSlot *slot) {
  if (!w) return NO;
  if (slot && slot.hasOccObserver && slot.win == w && slot.cachedOccVisible >= 0) {
    return slot.cachedOccVisible != 0;
  }
  BOOL vis = (w.occlusionState & NSWindowOcclusionStateVisible) != 0;
  if (slot && slot.hasOccObserver && slot.win == w) {
    slot.cachedOccVisible = vis ? 1 : 0;
  }
  return vis;
}

static void mac_invalidate_all_occ_caches(void) {
  if (win_slot_mirror_complete()) {
    for (int k = 0; k <= win_slot_max_wid; k++) win_slot_by_wid[k].cachedOccVisible = -1;
    return;
  }
  for (NSNumber *k in win_slots) {
    win_slots[k].cachedOccVisible = -1;
  }
}

static void apply_link_rate(MBView *v) {
  if (!v || !v.link) return;
  NSInteger raw = 0;
  int low = 0;
  NSInteger maxHz = view_screen_hz(v, &raw, &low);
  double paced = v.pacedHz;
  if (v.linkAppliedPacedHz == paced && v.linkAppliedMaxHz == maxHz && v.linkAppliedRawMaxHz == raw &&
      v.linkAppliedLowPower == low)
    return;
  v.linkAppliedPacedHz = paced;
  v.linkAppliedMaxHz = maxHz;
  v.linkAppliedRawMaxHz = raw;
  v.linkAppliedLowPower = low;
  CAFrameRateRange range = mb_mac_desired_frame_rate_range(paced, raw, low);
  v.link.preferredFrameRateRange = range;
  if (mac_frame_trace_on())
    fprintf(stderr, "invar.trace link_rate wid=%d raw=%ld low=%d range=%.2f..%.2f@%.2f\n",
            (int)v.wid, (long)raw, low, range.minimum, range.maximum, range.preferred);
}

// The flags of embedded surface `v` (embed_flags.h), 0 for a view of a window of the app's own or one whose slot holds
// another view now.
static int32_t mac_view_embed_flags(MBView *v) {
  if (!v || !embed_mode || !win_slots || v.wid <= 0 || v.wid >= MB_WINS) return 0;
  MBWinSlot *s = win_slot_of(v.wid);
  return s && s.embedded && s.view == v ? s.embedFlags : 0;
}

// Whether a window of slot `s` may give its view the keys (makeFirstResponder:): not a non-activating embedded one.
static BOOL mac_slot_may_focus(MBWinSlot *s) {
  return !s || mb_embed_should_focus(s.embedded ? 1 : 0, s.embedFlags);
}

static NSUInteger mac_hit_button_mask(NSEvent *e) {
  NSUInteger b = (NSUInteger)e.buttonNumber;
  return b < sizeof(NSUInteger) * 8 ? ((NSUInteger)1 << b) : 0;
}

static void mac_embed_hit_clear_drag(MBWinSlot *slot) {
  if (!slot) return;
  slot.hitButtonMask = 0;
  slot.hitDragActive = NO;
}

static void mac_embed_hit_button_down(int32_t wid, NSEvent *e) {
  if (!embed_mode || !win_slots || wid <= 0 || wid >= MB_WINS || !e) return;
  MBWinSlot *slot = win_slot_of(wid);
  if (!slot || !slot.embedded || !slot->hitRects.active) return;
  slot.hitButtonMask |= mac_hit_button_mask(e);
  slot.hitDragActive = (slot.hitButtonMask != 0);
}

static void mac_embed_hit_button_up(int32_t wid, NSEvent *e) {
  if (!embed_mode || !win_slots || wid <= 0 || wid >= MB_WINS || !e) return;
  MBWinSlot *slot = win_slot_of(wid);
  if (!slot || !slot.embedded) return;
  slot.hitButtonMask &= ~mac_hit_button_mask(e);
  slot.hitDragActive = (slot.hitButtonMask != 0);
}

// The box an embedded surface's views are in (mb_embed_attach_ex): hit by no press while the surface is
// click-through, the press then the views' under it (its own native views and canvas passed over with it).
@interface MBEmbedBox : NSView
@property(nonatomic) BOOL clickThrough;
@property(nonatomic, weak) MBView *canvasView;
@end
@implementation MBEmbedBox
- (NSView *)hitTest:(NSPoint)p {
  if (self.clickThrough) return nil;
  MBView *v = self.canvasView;
  if (v && embed_mode && win_slots && v.wid > 0 && v.wid < MB_WINS) {
    MBWinSlot *slot = win_slot_of(v.wid);
    if (slot && slot.embedded && slot.view == v && slot->hitRects.active && !slot.hitDragActive) {
      NSPoint q = [self convertPoint:p fromView:self.superview];
      double lx = q.x - self.bounds.origin.x;
      double ly = self.isFlipped ? (q.y - self.bounds.origin.y) : (NSMaxY(self.bounds) - q.y);
      if (!mb_hit_rects_contains(&slot->hitRects, lx, ly)) return nil;
    }
  }
  return [super hitTest:p];
}
- (void)doCommandBySelector:(SEL)sel {
  MBView *v = self.canvasView;
  if (v && mac_page_refuse(v)) {
    NSResponder *last = self;
    while (last.nextResponder) last = last.nextResponder;
    if (last != self) [last doCommandBySelector:sel];
    return;
  }
  [super doCommandBySelector:sel];
}
@end

// Whether embedded canvas `v` is to be drawn now, by itself: a frame of it is waited for (wantFrame) and the canvas is
// seen (window_is_seen). The one rule for each frame drawn later than it was asked for: the timer below, as it is set,
// as it comes and as it is put off, and a link's recovery put off to after a key; a tick of the link asks the same of
// the window (view_window_shown). What the host has drawn there and then (mb_embed_present_now) does not go by it, nor
// does what is built with nothing presented (embed_away_frame). A canvas hidden in its window is drawn as ever.
static BOOL embed_may_draw(MBView *v) {
  MBWinSlot *slot = embed_mode && v.wid > 0 ? win_slot_of(v.wid) : nil;
  return v.wantFrame && slot.view == v && v.window && (window_is_seen(v.window) || looked_at_run());
}

static void defer_embed_link_recovery(MBView *v, CFTimeInterval asked, BOOL retry_delayed) {
  if (!v || !embed_mode || v.wid <= 0) return;
  __weak MBView *wv = v;
  void (^run)(void) = ^{
    MBView *sv = wv;
    if (!sv || sv.linkAskedAt != asked || !embed_may_draw(sv)) return;
    if (in_app_frame || present_now_depth > 0 || cur_key_down_active) {
      defer_embed_link_recovery(sv, asked, YES);
      return;
    }
    rebind_all_links_for(sv);
    frame_late = 0;
    sv.lastTick = -1.0;
    [sv drawFrame];
  };
  if (retry_delayed) {
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(16 * NSEC_PER_MSEC)),
                   dispatch_get_main_queue(), run);
  } else {
    dispatch_async(dispatch_get_main_queue(), run);
  }
}

// A frame an embedded canvas has waited for 100 ms is drawn without its link. Its timer is set as the canvas is to be
// drawn (embed_may_draw) and stopped as it no longer is, by whatever changes that: a frame asked for or drawn
// (setWantFrame:), its window or the views over it (embedSeenSoon), the displays' sleep (pause_all_links,
// rebind_all_links_for). Where nothing changed nothing is done: a link that comes and draws nothing (this refresh's
// frame drawn already with the window, the one before still without its drawable) or is made anew neither stops the
// timer nor puts it off. A canvas nobody sees has none: its frame is waited for still, drawn once as it is seen again.
static void embed_fallback_come(MBView *v) {
  if (!v.embedFallbackSet) return;
  if (!embed_may_draw(v)) {  // (not seen any more, its window's word of that yet to come)
    v.embedFallbackSet = NO;
    return;
  }
  if (in_app_frame || present_now_depth > 0 || cur_key_down_active) {  // (never inside these: once they are over)
    dispatch_source_set_timer(v.embedFallback, dispatch_time(DISPATCH_TIME_NOW, 16 * NSEC_PER_MSEC),
                              DISPATCH_TIME_FOREVER, 0);
    return;
  }
  v.embedFallbackSet = NO;
  [v drawFrame];
}

static void embed_fallback_sync(MBView *v) {
  BOOL set = embed_may_draw(v);
  if (set == v.embedFallbackSet) return;
  if (!v.embedFallback) {
    __weak MBView *weak = v;
    v.embedFallback = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, dispatch_get_main_queue());
    dispatch_source_set_event_handler(v.embedFallback, ^{ embed_fallback_come(weak); });
    dispatch_activate(v.embedFallback);
  }
  v.embedFallbackSet = set;
  dispatch_source_set_timer(v.embedFallback,
                            set ? dispatch_time(DISPATCH_TIME_NOW, 100 * NSEC_PER_MSEC) : DISPATCH_TIME_FOREVER,
                            DISPATCH_TIME_FOREVER, 10 * NSEC_PER_MSEC);
}

static void arm_standalone_link_watchdog(MBView *v, double min_delay_ms) {
  if (embed_mode || settle || !v || v.standaloneWatchdogArmed) return;
  if (!v.wantFrame || !view_window_shown(v) || sleep_holds_links() || !(v.linkAskedAt > 0)) return;
  double delay_ms = (double)MB_MAC_STANDALONE_LINK_WATCHDOG_MS - (MB_HOST_MEDIA_TIME() - v.linkAskedAt) * 1000.0;
  if (delay_ms < min_delay_ms) delay_ms = min_delay_ms;
  if (delay_ms < 5.0) delay_ms = 5.0;
  v.standaloneWatchdogArmed = YES;
  __weak MBView *wv = v;
  dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(delay_ms * (double)NSEC_PER_MSEC)),
                 dispatch_get_main_queue(), ^{
                   MBView *sv = wv;
                   if (!sv) return;
                   sv.standaloneWatchdogArmed = NO;
                   BOOL live = sv.window &&
                               (win_slots.count == 0 ? (sv == the_view) : (win_slot_of(sv.wid).view == sv));
                   if (!live || !sv.wantFrame || settle || embed_mode || sleep_holds_links() ||
                       !view_window_shown(sv)) {
                     return;
                   }
                   if (in_app_frame || present_now_depth > 0 || cur_key_down_active) {
                     arm_standalone_link_watchdog(sv, (double)MB_MAC_STANDALONE_LINK_WATCHDOG_MS);
                     return;
                   }
                   CFTimeInterval last = sv.linkAskedAt;
                   if (!(last > 0)) return;
                   if ((MB_HOST_MEDIA_TIME() - last) * 1000.0 + 1.0 < (double)MB_MAC_STANDALONE_LINK_WATCHDOG_MS) {
                     arm_standalone_link_watchdog(sv, 0);
                     return;
                   }
                   rebind_all_links_for(sv);
                   frame_late = 0;
                   sv.lastTick = -1.0;
                   [sv drawFrame];
                 });
}

// Going into full screen and out of it AppKit changes the size of what is in a window twice in one transaction: the
// title bar's room given or taken back, the window as large as it was, and then with the window's own size. A frame
// drawn and presented for each let the first be seen for a refresh or two, stretched to the size of the second.
//
// Each window on its way and its size as it set out, as its own notifications say: whoever its delegate is (a host's
// own, of a window that canvases are embedded in) and however many canvases are in it. One that did not get there says
// so to its delegate alone: of a host's it is taken to be over after MB_FULL_SCREEN_MOVE_S.
#define MB_FULL_SCREEN_MOVE_S 3.0
@interface MBFullScreenMove : NSObject
@property(nonatomic) NSSize from;
@property(nonatomic) double at;
@end
@implementation MBFullScreenMove
@end
static NSMapTable<NSWindow *, MBFullScreenMove *> *full_screen_moves;  // (no window kept by it)

// Window `w` sets out for full screen or back from it (`on`), or its move is over.
static void full_screen_move(NSWindow *w, BOOL on) {
  if (!on) {
    [full_screen_moves removeObjectForKey:w];
    return;
  }
  MBFullScreenMove *m = [MBFullScreenMove new];
  m.from = w.frame.size;
  m.at = MB_HOST_MEDIA_TIME();
  [full_screen_moves setObject:m forKey:w];
}

static void watch_full_screen_moves(void) {
  static dispatch_once_t once;
  dispatch_once(&once, ^{
    full_screen_moves = [NSMapTable weakToStrongObjectsMapTable];
    NSDictionary<NSNotificationName, NSNumber *> *said = @{
      NSWindowWillEnterFullScreenNotification : @YES,
      NSWindowWillExitFullScreenNotification : @YES,
      NSWindowDidEnterFullScreenNotification : @NO,
      NSWindowDidExitFullScreenNotification : @NO,
      NSWindowWillCloseNotification : @NO,
    };
    for (NSNotificationName name in said) {
      BOOL on = said[name].boolValue;
      [NSNotificationCenter.defaultCenter addObserverForName:name object:nil queue:nil usingBlock:^(NSNotification *n) {
        if ([n.object isKindOfClass:NSWindow.class]) full_screen_move(n.object, on);
      }];
    }
  });
}

static BOOL half_way_to_full_screen(NSWindow *w) {
  MBFullScreenMove *m = w ? [full_screen_moves objectForKey:w] : nil;
  return m && NSEqualSizes(w.frame.size, m.from) && MB_HOST_MEDIA_TIME() - m.at < MB_FULL_SCREEN_MOVE_S;
}

// Of a window just put on the screen the window server has said nothing yet, which reads as covered (occlusionState);
// of one that opens behind another, or on a locked screen, it never says anything. So for a window that embedded
// surfaces are in its first word is waited for, MB_EMBED_OCC_WORD, and the window is seen meanwhile (window_is_seen):
// else the app was told it is hidden as each surface began and shown again a moment later, a frame of every surface
// drawn for each.
//
// The wait is the window's, the same for every surface in it and whenever each was put there. It begins as the window
// comes to the screen (isVisible, as last looked at) and is over with the server's word or its time, never begun again
// while the window stays there. A surface moved out of a window that is covered and into it again, or attached to it
// then, is covered with those beside it.
//
// How long (s): the word takes 30 ms on an idle machine, over half a second on one with every core busy.
#ifndef MB_EMBED_OCC_WORD
#define MB_EMBED_OCC_WORD 1.0
#endif
@interface MBWindowWord : NSObject
@property(nonatomic) BOOL shown;                // on the screen, as last looked at
@property(nonatomic) CFTimeInterval occWordBy;  // till when the word is waited for (0: said, or waited for long enough)
@property(nonatomic) BOOL seen;                 // there and not covered whole, as last said (till then as first looked at)
@end
@implementation MBWindowWord
@end
static NSMapTable<NSWindow *, MBWindowWord *> *window_words;  // (no window kept by it)

// Window `w` looked at: a surface put in it, the window shown or hidden, or the window server's word of it (`said`).
static void window_looked_at(NSWindow *w, BOOL said) {
  if (!w) return;
  const BOOL shown = w.isVisible, seen = shown && (w.occlusionState & NSWindowOcclusionStateVisible) != 0;
  MBWindowWord *word = [window_words objectForKey:w];
  if (!word) {
    if (!window_words) window_words = [NSMapTable weakToStrongObjectsMapTable];
    word = [MBWindowWord new];
    word.seen = seen && !said;
    [window_words setObject:word forKey:w];
  }
  const BOOL came = shown && !word.shown, again = said && seen && !word.seen;
  word.shown = shown;
  if (said || !shown) word.seen = seen;
  if (said || !shown || seen) {
    word.occWordBy = 0;
    // (seen again: the displays, though their waking was never said, are awake where the system has them so)
    if (again) clear_stale_sleep_if_active(w);
    return;
  }
  if (!came) return;
  const CFTimeInterval by = MB_HOST_MEDIA_TIME() + MB_EMBED_OCC_WORD;
  word.occWordBy = by;
  // (none come: what the app is told looked at again, for each surface in the window)
  __weak NSWindow *weak = w;
  dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)((MB_EMBED_OCC_WORD + 0.02) * NSEC_PER_SEC)),
                 dispatch_get_main_queue(), ^{
                   NSWindow *of = weak;
                   MBWindowWord *now = of ? [window_words objectForKey:of] : nil;
                   if (!now || now.occWordBy != by) return;
                   now.occWordBy = 0;
                   for_each_live_win_slot(^(NSNumber *k, MBWinSlot *slot) {
                     (void)k;
                     if (slot.embedded && slot.view.window == of) [slot.view embedSeenSoon];
                   });
                 });
}

// (every window's word, one said while no surface is in it too; a closed one, should it be shown again, begins anew)
static void watch_window_words(void) {
  static dispatch_once_t once;
  dispatch_once(&once, ^{
    NSNotificationCenter *told = NSNotificationCenter.defaultCenter;
    [told addObserverForName:NSWindowDidChangeOcclusionStateNotification object:nil queue:nil
                  usingBlock:^(NSNotification *n) {
      if ([n.object isKindOfClass:NSWindow.class]) window_looked_at(n.object, YES);
    }];
    [told addObserverForName:NSWindowWillCloseNotification object:nil queue:nil usingBlock:^(NSNotification *n) {
      if ([n.object isKindOfClass:NSWindow.class]) [window_words removeObjectForKey:n.object];
    }];
  });
}

@implementation MBView

- (instancetype)initWithFrame:(NSRect)f {
  self = [super initWithFrame:f];
  self.pinch = [MBPinchTrackpad new];
  self.allowedTouchTypes = NSTouchTypeMaskIndirect;
  self.wantsRestingTouches = NO;
  self.wid = win_making;
  self.linkAppliedPacedHz = -1.0;
  self.linkAppliedMaxHz = -1;
  self.linkAppliedRawMaxHz = -1;
  self.linkAppliedLowPower = -1;
  self.cachedScreenMaxHz = -1;
  self.cachedRawScreenMaxHz = -1;
  self.cachedLowPower = -1;
  self.cachedDisplayModeHz = -1.0;
  self.lastTick = -1.0;
  self.lastSettleMs = -1.0;
  self.wakeFor = -1;
  self.drawnFor = -1;
  self.wantsLayer = YES;
  self.mirror = @"";
  watch_full_screen_moves();
  [self registerForDraggedTypes:@[ NSPasteboardTypeFileURL, NSPasteboardTypeString ]];
  // (what the system's Services are handed: the words selected, validRequestorForSendType:returnType:)
  static dispatch_once_t services_once;
  dispatch_once(&services_once, ^{
    if (NSApp) [NSApp registerServicesMenuSendTypes:@[ NSPasteboardTypeString ] returnTypes:@[]];
  });
  return self;
}

- (NSDragOperation)draggingEntered:(id<NSDraggingInfo>)info {
  return [self draggingUpdated:info];
}
- (NSDragOperation)draggingUpdated:(id<NSDraggingInfo>)info {
  MB_VIEW_IN(NSDragOperationNone);
  // (words: nothing said till they are let go, no files held over the window)
  if (!drag_has_files(info)) return drag_has_words(info) ? NSDragOperationCopy : NSDragOperationNone;
  NSPoint p = [self convertPoint:info.draggingLocation fromView:nil];
  drop_post([NSString stringWithFormat:@"{\"type\":\"over\",\"x\":%.1f,\"y\":%.1f,\"wid\":%d}", p.x, p.y, self.wid]);
  return NSDragOperationCopy;
}
- (void)draggingExited:(id<NSDraggingInfo>)info {
  MB_VIEW_IN();
  (void)info;
  drop_post([NSString stringWithFormat:@"{\"type\":\"left\",\"wid\":%d}", self.wid]);
}
- (BOOL)performDragOperation:(id<NSDraggingInfo>)info {
  MB_VIEW_IN(NO);
  NSArray<NSURL *> *urls = [info.draggingPasteboard readObjectsForClasses:@[ NSURL.class ]
                                                                  options:@{NSPasteboardURLReadingFileURLsOnlyKey : @YES}];
  NSPoint p = [self convertPoint:info.draggingLocation fromView:nil];
  NSDictionary *m;
  if (urls.count == 0) {
    // words: what they say, where they were let go
    NSString *s = [info.draggingPasteboard stringForType:NSPasteboardTypeString];
    m = s.length ? @{@"type" : @"words", @"x" : @(p.x), @"y" : @(p.y), @"text" : s, @"wid" : @(self.wid)} : nil;
  } else {
    // files: where each is (a folder or not, its bytes), and the pick their reading is (begun as the app takes them as
    // files)
    NSMutableArray *paths = [NSMutableArray new];
    for (NSURL *u in urls) {
      if (!u.path.length) continue;
      NSNumber *dir = nil, *size = nil;
      [u getResourceValue:&dir forKey:NSURLIsDirectoryKey error:nil];
      if (!dir.boolValue) [u getResourceValue:&size forKey:NSURLFileSizeKey error:nil];
      [paths addObject:@{@"path" : u.path, @"dir" : @(dir.boolValue), @"size" : @(size.longLongValue)}];
    }
    m = @{@"type" : @"drop", @"x" : @(p.x), @"y" : @(p.y), @"pick" : @(drop_pick(urls)), @"paths" : paths,
          @"wid" : @(self.wid)};
  }
  NSData *json = m ? [NSJSONSerialization dataWithJSONObject:m options:0 error:nil] : nil;
  if (!json) {
    drop_post([NSString stringWithFormat:@"{\"type\":\"left\",\"wid\":%d}", self.wid]);
    return NO;
  }
  mb_post("invar.drop", (const char *)json.bytes, json.length, NULL, 0);
  // (the window it was let go on, not the first: after the drag has ended in the app it came from, else that one takes
  // the front back as it finishes)
  __weak NSWindow *on = self.window;
  dispatch_async(dispatch_get_main_queue(), ^{
    [on makeKeyAndOrderFront:nil];
    [NSApp activateIgnoringOtherApps:YES];
  });
  return YES;
}

- (CALayer *)makeBackingLayer {
  CAMetalLayer *l = [CAMetalLayer layer];
  // (its window's drawing given it, whichever window is in place as it is made: win_open)
  mb_render_set_window_screen_p3(self.wid, mac_screen_supports_p3(self.window.screen));
  mb_render_use(self.wid);
  mb_render_init(l);
  mb_render_use(win_active);
  return l;
}

- (BOOL)isFlipped { return YES; }
- (BOOL)isOpaque { return self.layer ? self.layer.opaque : YES; }
// (a non-activating embedded surface never takes the keys: what the host's window gave them to keeps them)
- (BOOL)acceptsFirstResponder { return mb_embed_should_focus(1, mac_view_embed_flags(self)) ? YES : NO; }
// Borderless floating windows accept the first click without requiring an activation click first, as a
// non-activating embedded surface does: a panel's too, whose style has the non-activating bit beside.
- (BOOL)acceptsFirstMouse:(NSEvent *)e {
  (void)e;
  int borderless = (self.window.styleMask & ~NSWindowStyleMaskNonactivatingPanel) == NSWindowStyleMaskBorderless;
  return mb_embed_accepts_first_mouse(1, mac_view_embed_flags(self), borderless) ? YES : NO;
}
// (a press on a non-activating embedded surface does not bring its window forward: mouseDown: prevents it)
- (BOOL)shouldDelayWindowOrderingForEvent:(NSEvent *)e {
  (void)e;
  return mb_embed_is_non_activating(1, mac_view_embed_flags(self)) ? YES : NO;
}

// The app's widgets for VoiceOver and whatever reads the screen: elements under the view (mb_host_a11y_tree), the
// view only what holds them
- (BOOL)isAccessibilityElement { return NO; }
- (NSAccessibilityRole)accessibilityRole { return NSAccessibilityGroupRole; }
- (NSArray *)accessibilityChildren {
  if (win_slots && (win_slot_of(self.wid).view != self || win_slot_of(self.wid).overlay)) return @[];
  int back = win_active;
  win_use(self.wid);
  NSArray *out = a11y_ask_once() ? a11y_top_elements() : @[];
  win_use(back);
  return out;
}
- (id)accessibilityHitTest:(NSPoint)p {
  if (win_slots && (win_slot_of(self.wid).view != self || win_slot_of(self.wid).overlay)) return nil;
  int back = win_active;
  win_use(self.wid);
  id out = !self.window || a11y_ask_once() ? a11y_hit(p) ?: mb_a11y_holder(self) : nil;
  win_use(back);
  return out;
}
- (id)accessibilityFocusedUIElement {
  if (win_slots && (win_slot_of(self.wid).view != self || win_slot_of(self.wid).overlay)) return nil;
  int back = win_active;
  win_use(self.wid);
  // (what asks for the focus reads the widgets: they are told as when it asks for them)
  id out = a11y_ask_once() ? a11y_selection_focus(self.wid, a11y_focused_element()) ?: mb_a11y_holder(self) : nil;
  win_use(back);
  return out;
}

// The system's Services (a Mac's Services menu and its shortcuts): handed the words selected (the app's
// @hostapi.selected_text, as copy takes them), as an NSServicesMenuRequestor; nothing taken back.
- (id)validRequestorForSendType:(NSPasteboardType)sendType returnType:(NSPasteboardType)returnType {
  MBWinSlot *slot = win_slot_of(self.wid);
  if (slot.view == self && !returnType && (!sendType || [sendType isEqualToString:NSPasteboardTypeString]) && slot.selectedText.length)
    return self;
  return [super validRequestorForSendType:sendType returnType:returnType];
}
- (BOOL)writeSelectionToPasteboard:(NSPasteboard *)pboard types:(NSArray<NSPasteboardType> *)types {
  MBWinSlot *slot = win_slot_of(self.wid);
  NSString *words = slot.view == self ? slot.selectedText : nil;
  if (!words.length || ![types containsObject:NSPasteboardTypeString]) return NO;
  [pboard clearContents];
  return [pboard setString:words forType:NSPasteboardTypeString];
}

// Every press on the canvas is the app's, in the system's title bar too (an inset window's: AppKit lays it out 44 high
// over the app's top row, MBWindow): the app says where its top row moves the window and what a double click there does
// (@hostapi.window_drag), its buttons there take theirs. Not window background (mouseDownCanMoveWindow), and opaque to
// window moves where it lies under the title bar (AppKit's own question of a view there, as WebKit's WKWebView answers
// it): else AppKit took each press in the bar before the app saw it, a drag of the window, a double click its zoom, on
// the app's buttons as well.
- (BOOL)mouseDownCanMoveWindow { return NO; }
- (NSRect)_opaqueRectForWindowMoveWhenInTitlebar { return self.bounds; }

// the pointer over a web view shown under the canvas goes to it
- (NSView *)hitTest:(NSPoint)p {
  // (a click-through embedded surface: the press the host's views' under it)
  if (mb_embed_is_click_through(1, mac_view_embed_flags(self))) return nil;
  NSPoint q = [self convertPoint:p fromView:self.superview];
  if (embed_mode && win_slots && self.wid > 0 && self.wid < MB_WINS) {
    MBWinSlot *slot = win_slot_of(self.wid);
    if (slot && slot.embedded && slot.view == self && slot->hitRects.active && !slot.hitDragActive &&
        !mb_hit_rects_contains(&slot->hitRects, q.x, q.y)) {
      return nil;
    }
  }
  // (its own window's views, whichever window is in place now)
  mb_views_use(self.wid);
  int through = mb_views_pass_through(q.x, q.y);
  mb_views_use(win_active);
  if (through) return nil;
  return [super hitTest:p];
}
- (BOOL)wantsUpdateLayer { return YES; }

// An embedder shows and hides the window a surface is in with no word to the app, and no notice of ours comes for a
// window that is not ours (win_open's). A frame asked for while it is out of sight is kept (requestFrame: wantFrame,
// the link left paused), and nothing drew it once the window was shown: the surface stayed as it was last presented,
// and what the app had done meanwhile (a field given the focus: the input method told at a frame's end) reached the
// host only with the frame the first input asked for, that input lost to it. The window's `visible` is watched while
// the surface is in it, and a frame asked for as the window is shown (as a window of ours is, uncovered).
static void *const window_visible_watched = (void *)&window_visible_watched;

- (void)viewWillMoveToWindow:(NSWindow *)w {
  if (!w) {
    self.embedSeenFrame = NO;
    int32_t wid = view_wid(self);
    mac_pinch_cancel_view(self, wid);
    if (embed_mode && win_slots && wid > 0 && wid < MB_WINS) {
      MBWinSlot *slot = win_slot_of(wid);
      if (slot && slot.embedded) mac_embed_hit_clear_drag(slot);
    }
  }
  [super viewWillMoveToWindow:w];
  NSNotificationCenter *told = [NSNotificationCenter defaultCenter];
  NSArray<NSNotificationName> *names = @[ NSWindowDidChangeOcclusionStateNotification,
                                          NSWindowDidMiniaturizeNotification, NSWindowDidDeminiaturizeNotification ];
  if (self.watchesWindow) {
    [self.window removeObserver:self forKeyPath:@"visible" context:window_visible_watched];
    for (NSNotificationName name in names) [told removeObserver:self name:name object:self.window];
  }
  self.watchesWindow = w && embed_mode && win_slot_of(self.wid).embedded;
  if (self.watchesWindow) {
    [w addObserver:self forKeyPath:@"visible" options:0 context:window_visible_watched];
    for (NSNotificationName name in names) [told addObserver:self selector:@selector(hostWindowTold:) name:name object:w];
  }
}

// What an embedded surface's window or the views over it in the host do (minimized, covered, shown, hidden) changes
// whether the surface is seen: its web views and the app told what it is now, once, just after the host's own step (it
// may be moving its views about, and what is told runs the app). The timer of its frame goes by it at once.
- (void)embedSeenSoon {
  embed_fallback_sync(self);
  if (self.embedSeenDue || !embed_mode || self.wid <= 0) return;
  self.embedSeenDue = YES;
  __weak MBView *weak = self;
  dispatch_async(dispatch_get_main_queue(), ^{
    MBView *v = weak;
    if (!v) return;
    v.embedSeenDue = NO;
    MBWinSlot *slot = win_slot_of(v.wid);
    if (!slot || !slot.embedded || slot.view != v) return;
    NSWindow *w = v.window;
    mb_views_set_window_visible(v.wid, w.isVisible && !w.isMiniaturized && !v.isHiddenOrHasHiddenAncestor ? 1 : 0);
    tell_state();
    // (its frame as the window is shown asked here, in the turn that tells the app: asked before, a tick between the
    // two drew one frame for the window and one more for what the app was told of it)
    BOOL frame = v.embedSeenFrame;
    v.embedSeenFrame = NO;
    if (frame && win_slot_of(v.wid) == slot && window_is_seen(v.window)) [v requestFrame];
    // (out of sight with a frame asked for from outside not drawn yet, or none ever: built there)
    away_frame_soon();
  });
}

- (void)hostWindowTold:(NSNotification *)n {
  if (n.object != self.window) return;
  window_looked_at(self.window, [n.name isEqualToString:NSWindowDidChangeOcclusionStateNotification]);
  self.embedSeenFrame = window_is_seen(self.window);
  [self embedSeenSoon];
}

- (void)observeValueForKeyPath:(NSString *)path ofObject:(id)o change:(NSDictionary *)change context:(void *)ctx {
  if (ctx != window_visible_watched) {
    [super observeValueForKeyPath:path ofObject:o change:change context:ctx];
    return;
  }
  if (o != self.window) return;
  window_looked_at(self.window, NO);
  self.embedSeenFrame = window_is_seen(self.window);
  [self embedSeenSoon];
}

- (void)viewDidHide {
  [super viewDidHide];
  [self embedSeenSoon];
}

// (shown again, itself or an ancestor: an embedded view's receipt still asked has its frame asked, its frames while
// hidden counting for none)
- (void)viewDidUnhide {
  [super viewDidUnhide];
  MBWinSlot *slot = embed_mode && self.wid > 0 ? win_slot_of(self.wid) : nil;
  if (slot && slot.view == self && slot->receipt.want) [self requestFrame];
  [self embedSeenSoon];
}

- (void)viewDidMoveToWindow {
  [super viewDidMoveToWindow];
  [self.link invalidate];
  self.link = nil;
  self.linkAppliedPacedHz = -1.0;
  self.linkAppliedMaxHz = -1;
  self.linkAppliedRawMaxHz = -1;
  self.linkAppliedLowPower = -1;
  invalidate_view_screen_rate_cache(self);
  self.linkAskedAt = 0;
  self.lastTick = -1.0;
  self.lastSettleMs = -1.0;
  if (embed_mode && self.wid > 0) {
    MBWinSlot *slot = win_slot_of(self.wid);
    if (slot) slot.win = self.window;
    if (slot.embedded) window_looked_at(self.window, NO);
    [self embedSeenSoon];
  }
  if (!self.window) {
    self.canvasHovered = NO;
    self.hoverSyncPending = NO;
    return;
  }
  if (!settle) {
    self.link = MB_MAKE_DISPLAY_LINK(self, self, @selector(tick:));
    apply_link_rate(self);
    [self.link addToRunLoop:[NSRunLoop mainRunLoop] forMode:NSRunLoopCommonModes];
    self.link.paused = YES;
  }
  if (embed_mode && self.wid > 0) {
    [self requestFrame];
  }
  if (self.trackingAreas.count == 0) {
    [self addTrackingArea:[[NSTrackingArea alloc]
                              initWithRect:NSZeroRect
                                   options:NSTrackingMouseMoved | NSTrackingActiveAlways |
                                           NSTrackingInVisibleRect | NSTrackingMouseEnteredAndExited |
                                           NSTrackingCursorUpdate
                                     owner:self
                                  userInfo:nil]];
  }
  [self requestFrame];
}

- (void)setLink:(id<MBDisplayLink>)link {
  self.drawnWithWindowTarget = 0;
  self.drawnWithWindowAt = 0;
  _link = link;
  _linkIsFallback = [(id)link isKindOfClass:MBFallbackDisplayLink.class];
}

- (void)setWantFrame:(BOOL)want {
  _wantFrame = want;
  embed_fallback_sync(self);
}

- (void)dealloc {
  if (_embedFallback) dispatch_source_cancel(_embedFallback);
}

- (void)requestFrame {
  MB_VIEW_IN();  // (a view whose window has closed: no frame of it)
  // (asked again while its link already runs for it, shown, at the rate it has: a wheel's or a move's events, 240 a
  // second, each asking. What follows would change nothing: the same frame asked, the link left running, no
  // watchdog due (0.25 s), so none of what finding the window shown costs. A window hidden since has its linkAskedAt
  // cleared as it is (tell_state, finish_window_hide); an embedded one's window is hidden with no word, so it is
  // always asked the long way)
  if (!settle && !embed_mode && self.wantFrame && self.link && !self.link.paused && self.linkAskedAt > 0 &&
      self.standaloneWatchdogArmed &&
      self.pacedHz == 0 && self.linkAppliedPacedHz == 0 && self.cachedScreenMaxHz >= 0 &&
      self.cachedRawScreenMaxHz >= 0 && self.cachedLowPower >= 0 &&
      self.linkAppliedMaxHz == self.cachedScreenMaxHz && self.linkAppliedRawMaxHz == self.cachedRawScreenMaxHz &&
      self.linkAppliedLowPower == self.cachedLowPower &&
      MB_HOST_MEDIA_TIME() - self.linkAskedAt <= 0.25 &&
      !sleep_holds_links())
    return;
  self.wantFrame = YES;
  if (settle) {
    self.pacedHz = 0;
    app_wants = YES;
    pump_soon();
    return;
  }
  if (sleep_holds_links()) {
    self.pacedHz = 0;
    self.link.paused = YES;
    self.linkAskedAt = 0;
    return;
  }
  BOOL shown = view_window_shown(self);
  if (shown) self.pacedHz = 0;
  if (!self.link && self.window) {
    rebind_all_links();
    return;
  }
  // (a window nobody sees: the frame kept asked for (wantFrame), its link left as it is, so no frame is drawn after
  // what drawing held was given back (tell_state's trim); it is drawn as the window is seen again, its link woken by
  // what shows it (rebind_all_links, or the uncovered window's own requestFrame))
  if (!shown) {
    self.linkAskedAt = 0;
    return;
  }
  CFTimeInterval now = MB_HOST_MEDIA_TIME();
  // A display link wedged across display wake or monitor hotplug never ticks again on its old CALocalDisplay: replace
  // all links in the process (so their shared CA::Display::DisplayLink drops to zero) and draw the waiting frame now.
  // Only arm/check the 0.25s watchdog while THIS window is shown: macOS legitimately stops ticking occluded windows, so
  // leaving linkAskedAt armed across occlusion would either thrash rebind_all_links() every 250ms or fire on uncover.
  // (never inside a present (mb_embed_present_now_ex): its own frame, drawn right after, is the one drawn; never
  // synchronously inside keyDown: defer recovery until the key event unwinds so AppKit IME/key callbacks cannot
  // trigger an unrequested frame; nor half way to full screen (half_way_to_full_screen), where the window's own size
  // comes next and is drawn at once: this one is only asked for, of the new link.)
  if (shown && self.linkAskedAt > 0 && now - self.linkAskedAt > 0.25 && !in_app_frame && present_now_depth <= 0) {
    if (!cur_key_down_active) {
      rebind_all_links_for(self);
      frame_late = 0;
      self.lastTick = -1.0;
      if (!half_way_to_full_screen(self.window)) {
        [self drawFrame];
        return;
      }
      self.linkAskedAt = 0;
    } else if (embed_mode && self.wid > 0) {
      defer_embed_link_recovery(self, self.linkAskedAt, NO);
    }
  }
  if (shown) {
    if (self.linkAskedAt <= 0) self.linkAskedAt = now;
  } else {
    self.linkAskedAt = 0;
  }
  apply_link_rate(self);
  self.link.paused = NO;
  if (shown && !embed_mode) arm_standalone_link_watchdog(self, 0);
}

- (void)setFrameSize:(NSSize)s {
  [super setFrameSize:s];
  if (self.layer && !CGRectEqualToRect(self.layer.frame, self.bounds)) {
    [CATransaction begin];
    [CATransaction setDisableActions:YES];
    self.layer.frame = self.bounds;
    [CATransaction commit];
  }
  [self drawWithWindow];
}

- (void)viewDidChangeEffectiveAppearance {
  [super viewDidChangeEffectiveAppearance];
  atomic_store_explicit(&cached_system_dark, -1, memory_order_relaxed);
  MBWinSlot *slot = win_slot_of(self.wid);
  if (slot && slot.view == self && mac_slot_rounded(slot)) mac_slot_box_ground(slot);
}

- (void)viewDidChangeBackingProperties {
  [super viewDidChangeBackingProperties];
  invalidate_view_screen_rate_cache(self);
  [self requestFrame];
}

// INVAR_RECORD=<dir>: a recording, every frame on a clock of its own (60 a second, whatever the machine keeps up
// with), each drawn into <dir>/f<n>.png from frame INVAR_RECORD_FROM on (0), INVAR_RECORD_FRAMES of them (600):
// motion as it is, frame by frame (scripts/record.sh makes the video).
static const char *record_dir;
static int record_n, record_from = 0, record_frames = 600;
static double record_t0 = -1;

// A frame of its window, put in place for it (win_use), the window in place before put back after. A window held out
// of sight (win_open) has its first frame presented in the frame's Core Animation transaction, not after it as the GPU
// gets to it, and is shown once that is committed: the first the window server composes of it is the app's page.
- (void)drawFrame {
  [self drawFrameFor:mb_now_ms()];
}

- (void)drawFrameFor:(double)target {
  MB_VIEW_IN();
  int back = win_active;
  BOOL first = self.held;
  MBWinSlot *slot = win_slot_of(self.wid);
  // (inside a present (mb_embed_present_now_ex) only its own frame is drawn, let in once: any other drawn at once
  // meanwhile (a frame change's, a key's, the link watchdog's, what a notification of them calls, a tick: of the same
  // view run inside the present's frame) asked for later instead, never counted as the present's)
  if (present_now_depth > 0) {
    if (slot && slot.view == self && slot.presentNowEntry) {
      slot.presentNowEntry = NO;
    } else {
      [self requestFrame];
      return;
    }
  }
  BOOL sync_present = first || (self.wid == 0 && main_starting) || (slot && (slot.presentNow || slot.visualCleared));
  CAMetalLayer *l = (CAMetalLayer *)self.layer;
  BOOL was = l.presentsWithTransaction;
  if (sync_present) l.presentsWithTransaction = YES;
  BOOL was_failed = self.lastPresentFailed;
  self.lastPresentFailed = NO;
  win_use(self.wid);
  [self drawFrameHereFor:target];
  BOOL drew_failed = self.lastPresentFailed;
  self.lastPresentFailed = was_failed;
  mb_text_window(NULL);
  win_use(back);
  if (sync_present) l.presentsWithTransaction = was;
  if (first) {
    if (!drew_failed) held_shown(self);
    else [self requestFrame];
  }
}

- (void)drawFrameHere {
  [self drawFrameHereFor:mb_now_ms()];
}

- (void)drawFrameHereFor:(double)target {
  // (this view's window's slot, looked up once for the frame)
  MBWinSlot *slot = win_slot_of(self.wid);
  // (an embedded view's receipt: the ticket asked as the frame begins is the frame's, one asked in it the next's)
  MBWinSlot *receipt_slot = embed_mode && self.wid > 0 ? slot : nil;
  if (receipt_slot.view != self) receipt_slot = nil;
  // (the same view's frame drawn inside its own (a link's tick run in it): the outer frame's armed ticket put back as
  // this one ends, on every way out)
  uint64_t outer_armed = receipt_slot ? receipt_slot->receipt.armed : 0;
  if (receipt_slot) receipt_slot->receipt.armed = 0;
  NSSize s = self.bounds.size;
  if (slot.embedded && self.wid > 0) {
    if ((s.width <= 0 || s.height <= 0) && !view_window_shown_slot(self, slot)) s = slot.framedSize;
    else if (s.width > 0 && s.height > 0) slot.framedSize = s;
    slot.framed = YES;
    slot.outsideOwed = NO;
  }
  double scale = self.window.backingScaleFactor ?: 2.0;
  CAMetalLayer *ml = (CAMetalLayer *)self.layer;
  if (ml.contentsScale != scale) ml.contentsScale = scale;
  mb_text_window(&_refusals);
  mb_text_set_scale(scale * window_content_zoom);
  BOOL seen_frame = view_window_shown_slot(self, slot);
  if (seen_frame)
    mb_render_set_size(s.width / window_content_zoom, s.height / window_content_zoom, scale * window_content_zoom);
  self.wantFrame = NO;
  if (seen_frame) self.embedSeenFrame = NO;
  self.linkAskedAt = 0;
  lat_frame_begins();
  if (record_dir) {
    if (record_t0 < 0) {
      record_t0 = mb_now_ms();
      fprintf(stdout, "RECORD t0 %.6f\n", record_t0);
      fflush(stdout);
    }
    mb_cb.frame(self.wid, s.width, s.height, scale, record_t0 + record_n * (1000.0 / 60.0));
    if (record_n >= record_from && record_n < record_from + record_frames) {
      char p[1024];
      snprintf(p, sizeof p, "%s/f%05d.png", record_dir, record_n - record_from);
      mb_render_snapshot(p);
    }
    record_n++;
    if (record_n >= record_from + record_frames) exit(0);
    // every frame drawn, moving or not: the video's clock
    self.wantFrame = YES;
    if (receipt_slot) receipt_slot->receipt.armed = outer_armed;
    return;
  }
  if (settle) app_wants = NO;
  MBWinSlot *drawn_slot = slot;
  BOOL was_revealing = (drawn_slot && drawn_slot.revealing);
  if (receipt_slot && !settle) mb_receipt_arm(&receipt_slot->receipt);
  // (a frame drawn inside another's (a link's tick run in it): the outer frame still under way as this one ends, its
  // state put back, not cleared)
  BOOL outer_in_app_frame = in_app_frame;
  MBView *outer_frame_view = frame_view;
  BOOL outer_frame_presented = frame_presented;
  BOOL outer_frame_present_failed = frame_present_failed;
  BOOL outer_frame_tx = frame_tx;
  in_app_frame = YES;
  frame_view = self;
  frame_presented = NO;
  frame_present_failed = NO;
  // one Core Animation transaction: the native views' moves (apple_views.m) and the drawable that shows their holes,
  // presented in it where a view moved (apple_render.m), committed together as the frame ends. Only where something
  // goes in it: native views, a drawable presented with the transaction (a held window's first frame, presentNow), or
  // the run's first frame; else the drawable is presented by itself and the implicit transaction is the frame's.
  // Spinner and backdrop-rect changes open their own transaction lazily inside mb_host_present.
  BOOL wrap_tx = (mb_views_count() > 0 || ml.presentsWithTransaction || frames_drawn == 0);
  frame_tx = wrap_tx;
  if (frame_tx) [CATransaction begin];
  // (what it waits for said again by the frame, if it still does: this window's own wake, the others' kept, so a
  // window beside the first drawing never takes back a wake the first asked for, an at_moment of its tree's)
  // (a frame of a window that asked for no wake leaves the run's as it is: the earliest of the others', kept so by every
  // change of them)
  if (self.wakeFor >= 0) {
    self.wakeFor = -1;
    wake_recount();
  }
  // (paced only as this frame says it again (mb_host_frames_paced): a frame that asks only a wake (a timer a minute
  // on, as a paced cycle ends) has its link stopped as it ends, never left ticking at the cycle's rate till then)
  self.pacedHz = 0;
  double outer_building_for = building_for;
  // (each window's frames' times its own, never put back: a frame drawn at once or a tick of its display; another
  // window's display, at another rate, neither holds it back nor puts it on, its tree's clock its own)
  if (!settle) self.drawnFor = MAX(target, self.drawnFor);
  building_for = settle ? -1 : self.drawnFor;
  MBSpinFrame outer_spin = mb_spin_frame_begin(self.wid);
  MBViewsFrame outer_views = mb_views_frame_begin(self.wid);
  mb_cb.frame(self.wid, s.width, s.height, scale, settle ? settle_clock : building_for);
  mb_views_frame_end(outer_views);
  mb_spin_frame_end(outer_spin);
  building_for = outer_building_for;
  BOOL drew_present_failed = frame_present_failed;
  self.lastPresentFailed = drew_present_failed;
  // (a wake of another window's now the run's, this one's let go of by its frame: armed, it was not yet; none left,
  // the timer stopped now rather than coming for nothing; a paced window's wake kept a backstop: wake_rearm)
  if (!settle) wake_rearm();
  if (frame_tx) [CATransaction commit];
  in_app_frame = outer_in_app_frame;
  frame_view = outer_frame_view;
  frame_presented = outer_frame_presented;
  frame_present_failed = outer_frame_present_failed;
  frame_tx = outer_frame_tx;
  if (receipt_slot) receipt_slot->receipt.armed = outer_armed;
  // (a receipt presented while the frame was built, in a loop run inside it: told once the outermost frame ends)
  if (presented_deferred && !in_app_frame) {
    presented_deferred = NO;
    presented_tell_soon();
  }
  if (hidden_trim_after_frame && !in_app_frame) {
    hidden_trim_after_frame = NO;
    hidden_trim_due(hidden_trim_generation);
  }
  if (away_frame_after) {
    away_frame_after = NO;
    away_frame_soon();
  }
  // Only clear revealing if it was already armed before mb_cb.frame: if the callback itself called
  // mb_host_window_set_visible(wid, 1), keep revealing armed for the next frame that actually presents it.
  if (was_revealing && drawn_slot && !drew_present_failed) drawn_slot.revealing = NO;
  if (!embed_mode) {
    if (self.wid == 0) window_shown_now();
    update_commit_health_once();
  }
}

static BOOL valid_link_target(CFTimeInterval target, CFTimeInterval ts, CFTimeInterval now) {
  return isfinite(target) && target > 0 && target >= now - 1 && target <= now + 1 &&
         !(isfinite(ts) && ts > 0 && target <= ts);
}

// A resize or IME flush may run before the link callback for this refresh.
- (CFTimeInterval)syncTargetAt:(CFTimeInterval)now {
  id<MBDisplayLink> link = self.link;
  CFTimeInterval target = link.targetTimestamp;
  return target >= now && valid_link_target(target, link.timestamp, now) ? target : 0;
}

// A frame drawn now and shown with the change of the window's that called for it (its size: a resize, going in and out
// of full screen), in the same Core Animation transaction, not at the display link's next tick. The system's move of
// the window shows what the window has as it changes: drawn later, it showed the last frame (the full screen layout
// on the way out of it, stretched) and the window's own layout came once it was back, a jump after the move. Not in a
// settled or recorded run (their frames are their clock's), nor in the app's own frame (a size it set), nor before the
// window is shown, nor half way to full screen (half_way_to_full_screen): a frame asked for, as before.
- (void)drawWithWindow {
  MB_VIEW_IN();
  if (settle || record_dir || in_app_frame || present_now_depth > 0 || !self.window.visible ||
      half_way_to_full_screen(self.window)) {
    [self requestFrame];
    return;
  }
  CAMetalLayer *l = (CAMetalLayer *)self.layer;
  l.presentsWithTransaction = YES;
  frame_late = 0;
  self.lastTick = -1.0;
  CFTimeInterval now = MB_HOST_MEDIA_TIME();
  self.drawnWithWindowAt = now;
  self.drawnWithWindowTarget = [self syncTargetAt:now];
  [self drawFrameFor:MAX(now, self.drawnWithWindowTarget) * 1000.0];
  l.presentsWithTransaction = NO;
  self.lastTick = -1.0;
}

// ---- a settled run's frames (settle, above) ----

static BOOL pump_queued;
static double awaiting_since = -1;
static void pump(void);

static void pump_soon(void) {
  if (pump_queued) return;
  pump_queued = YES;
  dispatch_async(dispatch_get_main_queue(), ^{
    pump_queued = NO;
    pump();
  });
}

static void script_next(void) {
  if (!settle) {
    [the_view requestFrame];
    return;
  }
  script_wants = YES;
  pump_soon();
}

static void pump(void) {
  MBView *v = the_view;
  if (!v || !(app_wants || script_wants || settle_wake >= 0)) return;
  if (awaiting > 0) {
    // the clock stands still; what the app asks for meanwhile (a read it answers, a list measured) is drawn at the
    // same time, not a step. Half a minute of it is said, and the run goes on.
    if (app_wants) {
      frame_late = 0;
      v.lastTick = -1.0;
      [v drawFrame];
    }
    if (awaiting_since < 0) awaiting_since = CACurrentMediaTime();
    if (CACurrentMediaTime() - awaiting_since < 30) {
      dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 4 * NSEC_PER_MSEC), dispatch_get_main_queue(), ^{ pump(); });
      return;
    }
    // what never came is a failure, said: not a picture taken as if it had
    fprintf(stdout, "SETTLE FAIL: still awaiting after 30 s: %s\n", awaited_what);
    fprintf(stderr, "SETTLE FAIL: still awaiting after 30 s: %s\n", awaited_what);
    exit(3);
  }
  awaiting_since = -1;
  settle_clock = frames_drawn * (1000.0 / 60.0);
  if (settle_wake >= 0 && settle_wake <= settle_clock) {
    settle_wake = -1;
    app_wants = YES;
  }
  script_wants = NO;
  frame_late = 0;
  v.lastTick = -1.0;
  [v drawFrame];
  // (each window of the run beside the first drawn at the same moment, on the same clock)
  if (win_slots && !(win_slot_mirror_complete() && win_slot_max_wid <= 0)) {
    for_each_live_win_slot(^(NSNumber *k, MBWinSlot *slot) {
      if (k.intValue > 0) {
        MBView *ov = slot.view;
        frame_late = 0;
        ov.lastTick = -1.0;
        [ov drawFrame];
      }
    });
  }
  frames_drawn++;
  run_script_step(frames_drawn);
  if (app_wants || script_wants || settle_wake >= 0) pump_soon();
}

// One frame a refresh: none of the display link's in a refresh whose frame was drawn with the window's change of size
// (drawWithWindow); the frame asked for is drawn at the next. Drawn beside the change's, in a resize's run of changes
// each one's frame waited for a drawable the two held till the screen's next refresh (CAMetalLayer nextDrawable), and
// the resize with it.
- (void)tick:(id<MBDisplayLink>)l {
  MB_HOST_LINK_TICKED(self);
  // (a view whose window has closed: its link stopped, nothing drawn)
  if (view_wid(self) < 0) {
    [l invalidate];
    return;
  }
  if (l != self.link) {
    [l invalidate];
    return;
  }
  if (sleep_holds_links()) {
    l.paused = YES;
    self.linkAskedAt = 0;
    self.lastTick = -1.0;
    self.lastSettleMs = -1.0;
    if (wake_armed_late > 0) wake_rearm();
    return;
  }
  // (a window nobody sees: a tick that comes for it anyway (its link running as it was hidden, or one already on its
  // way) draws nothing and stops the link, the frame kept asked for (wantFrame): drawn as the window is seen again, never
  // one making again what drawing gave back as it was hidden (tell_state's trim))
  if (!view_window_shown(self)) {
    l.paused = YES;
    self.linkAskedAt = 0;
    self.lastTick = -1.0;
    self.lastSettleMs = -1.0;
    // (its link was perhaps the one the run's wake waited on: the timer ahead of the wake again)
    if (wake_armed_late > 0) wake_rearm();
    return;
  }
  CFTimeInterval now = MB_HOST_MEDIA_TIME();
  if (self.wantFrame) self.linkAskedAt = now;
  CFTimeInterval target = l.targetTimestamp;
  double target_ms = target * 1000.0;
  CFTimeInterval ts = l.timestamp;
  // Reject stale or far-future predictions before they can pin the shared clock.
  BOOL valid = valid_link_target(target, ts, now);
  double tick_target_ms = MAX(valid ? target_ms : now * 1000.0, self.drawnFor);
  double interval = valid && isfinite(ts) && ts > 0 && target > ts && target - ts <= 1.0 ? target - ts : 0;
  display_lead_ms = valid ? fmax(0.0, fmin(target_ms - now * 1000.0, 250.0)) : 0;
  if (self.wantFrame && mac_frame_trace_on())
    fprintf(stderr, "invar.trace tick wid=%d now=%.3f ts=%.3f target=%.3f tick=%.3f drawn_for=%.3f want=%d\n",
            (int)self.wid, now * 1000.0, ts * 1000.0, target_ms, tick_target_ms, self.drawnFor, (int)self.wantFrame);
  if (self.drawnWithWindowTarget > 0) {
    if (valid && target == self.drawnWithWindowTarget) return;
  } else if (interval > 0 && self.drawnWithWindowAt >= ts && self.drawnWithWindowAt < target) {
    return;
  }
  {
    NSInteger top = view_screen_max_hz(self);
    if (top > 0) display_frame_ms = 1000.0 / (double)top;
    else if (interval > 0) display_frame_ms = interval * 1000.0;
  }
  // the rate the frames want told the display link where it changed: active high-Hz range (minimum > 60 Hz) on >60 Hz
  // displays, (30, 60, 60) in Low Power Mode, or this view's pacedHz for clock-paced cycles (ios_app.m's link_rate)
  apply_link_rate(self);
  // a frame waited for (wake_after): the first of the display's frames at or past its time (not when a timer happens
  // to fire and the link wakes after it, a step a frame or two late by as much as they fall, so a resident cycle's
  // steps unevenly apart); the ticks before it draw nothing (ios_app.m's the same)
  if (!self.wantFrame && wake_for >= 0) {
    // (a link at a paced rate has its next tick a whole paced step on: a tick nearer the wake than half that step is
    // the wake's, so one come a little early (the main thread late to the frame that asked for the wake) never puts
    // the frame a whole step late)
    double early = self.linkAppliedPacedHz > 0 ? 500.0 / self.linkAppliedPacedHz : 0;
    if (tick_target_ms < wake_for - early) {
      self.lastTick = -1.0;
      return;
    }
    wake_met_at(tick_target_ms);
    self.wantFrame = YES;
    // (a wake is the run's, not one window's: each window draws its frame for it, and says its own again)
    if (win_slots && !(win_slots.count == 1 && win_slot_of(self.wid).view == self)) {
      for_each_live_win_slot(^(NSNumber *k, MBWinSlot *slot) {
        (void)k;
        MBView *o = slot.view;
        if (o != self) [o requestFrame];
      });
    }
    if ((win_slots && win_slot_of(self.wid).view != self) || self.link != l) {
      l.paused = YES;
      self.linkAskedAt = 0;
      self.lastTick = -1.0;
      return;
    }
  }
  if (!self.wantFrame) {
    self.lastTick = -1.0;
    if (view_window_shown(self)) {
      // (idle settle steps of adaptive glass at most 60 a second on a 120 Hz display: the ticks between them keep the
      // link running while it still settles, and draw nothing)
      double now_ms = valid ? target_ms : now * 1000.0;
      if (self.lastSettleMs >= 0 && now_ms - self.lastSettleMs < 15.0) {
        if (mb_render_adaptive_settling_of(self.wid)) return;
      } else if (mb_render_adaptive_step(self.wid)) {
        self.lastSettleMs = now_ms;
        return;
      }
    }
    l.paused = YES;
    self.linkAskedAt = 0;
    self.lastSettleMs = -1.0;
    return;
  }
  // Closed-loop presenting: the window's frame handed over is still to be drawn, or the presenting queue waits on a
  // drawable for it (mb_render_present_busy_of: never a settle step's frame), so a frame built now would only take its
  // place, built for nothing. This tick builds none; the next refresh's asks again with the newest input and time
  // (wantFrame kept, the link left running, its watchdog fed above). lastTick is kept: the frame that follows is still
  // the motion's next, its lateness (frame_late) and what the screen did with it counted honestly, a refresh more.
  // Settling, a recording and a script make every frame they ask for, and a frame drawn with the window's resize
  // (drawWithWindow) is drawn on the main thread, none of it held back here.
  if (!settle && record_dir == NULL && !script && mb_render_present_busy_of(self.wid)) {
    if (mac_frame_trace_on()) fprintf(stderr, "invar.trace defer wid=%d reason=present_busy\n", (int)self.wid);
    if (!embed_mode) {
      if (self.linkAskedAt <= 0) self.linkAskedAt = now;
      arm_standalone_link_watchdog(self, 0);
    }
    return;
  }
  // Lateness still measures the gap between CPU frame starts, independent of presentation lead.
  double begins = mb_now_ms(), period = interval * 1000.0;
  frame_late = mb_frame_late_from_begin(self.lastTick, begins, period, settle || record_dir != NULL);
  // how this frame is made, for what the screen does with it (apple_render.m, present_settle.h): the link's frame, the
  // display's top rate, whether the frame before asked for this one (lastTick kept), paced on purpose, and whether the
  // tick is a timer standing in for the display's link (macOS 13)
  // (the screen's top rate as apply_link_rate just read it, kept per view till the screen changes)
  NSInteger top_hz = view_screen_hz(self, NULL, NULL);
  double mode_hz = view_display_mode_hz(self);
  mb_render_frame_motion(self.wid, interval, top_hz, self.lastTick >= 0, self.pacedHz > 0, self.linkIsFallback,
                         (MBFrameLink){interval > 0 ? ts : 0, valid ? target : 0, mode_hz});
  said_windows();
  [self drawFrameFor:tick_target_ms];
  // (a target the frame did not take, drawFrameFor: returning early, never left to a frame made outside a tick)
  mb_render_frame_end(self.wid);
  self.lastTick = mb_frame_late_next(self.wantFrame, begins);
  self.lastSettleMs = -1.0;
  frames_drawn++;
  if (script) run_script_step(frames_drawn);
  BOOL still_live = !(win_slots && win_slot_of(self.wid).view != self);
  if (!still_live || (!self.wantFrame && (!view_window_shown(self) || !mb_render_adaptive_settling_of(self.wid)))) {
    // (a paced frame drawn and the run's next wake this window's own: its link left running at the paced rate, told
    // it now, its next tick the wake's frame, so a paced cycle is one wakeup a frame rather than the wake's timer and
    // the link it woke; the timer kept only as a backstop, a paced step late, should the link not tick)
    if (still_live && !self.wantFrame && self.pacedHz > 0 && self.wakeFor >= 0 && self.wakeFor == wake_for &&
        self.link == l && view_window_shown(self) && !sleep_holds_links()) {
      apply_link_rate(self);
      self.linkAskedAt = 0;
      wake_arm_backstop(wake_for, 1000.0 / self.pacedHz, self);
      return;
    }
    l.paused = YES;
    self.linkAskedAt = 0;
  }
}

// ---- pointer ----

- (NSPoint)pt:(NSEvent *)e {
  return [self convertPoint:e.locationInWindow fromView:nil];
}
#include "mac_pointer_lock.h"

// The game controllers connected (@hostapi.gamepads): GameController's extended ones, by their player slot (or in the
// order the system lists them), read as the W3C's Standard Gamepad (its sticks down positive: the system's up).
int32_t mb_host_gamepads(double *out) {
  int n = 0;
  for (GCController *c in [GCController controllers]) {
    if (n >= 4) break;
    GCExtendedGamepad *g = c.extendedGamepad;
    if (!g) continue;
    double *o = out + n * 9;
    int slot = c.playerIndex >= 0 && c.playerIndex < 4 ? (int)c.playerIndex : n;
    int b = 0;
    if (g.buttonA.isPressed) b |= 1 << 0;
    if (g.buttonB.isPressed) b |= 1 << 1;
    if (g.buttonX.isPressed) b |= 1 << 2;
    if (g.buttonY.isPressed) b |= 1 << 3;
    if (g.leftShoulder.isPressed) b |= 1 << 4;
    if (g.rightShoulder.isPressed) b |= 1 << 5;
    if (g.leftTrigger.isPressed) b |= 1 << 6;
    if (g.rightTrigger.isPressed) b |= 1 << 7;
    if (g.buttonOptions.isPressed) b |= 1 << 8;
    if (g.buttonMenu.isPressed) b |= 1 << 9;
    if (g.leftThumbstickButton.isPressed) b |= 1 << 10;
    if (g.rightThumbstickButton.isPressed) b |= 1 << 11;
    if (g.dpad.up.isPressed) b |= 1 << 12;
    if (g.dpad.down.isPressed) b |= 1 << 13;
    if (g.dpad.left.isPressed) b |= 1 << 14;
    if (g.dpad.right.isPressed) b |= 1 << 15;
    if (g.buttonHome.isPressed) b |= 1 << 16;
    o[0] = slot;
    o[1] = 1;
    o[2] = b;
    o[3] = g.leftThumbstick.xAxis.value;
    o[4] = -g.leftThumbstick.yAxis.value;
    o[5] = g.rightThumbstick.xAxis.value;
    o[6] = -g.rightThumbstick.yAxis.value;
    o[7] = g.leftTrigger.value;
    o[8] = g.rightTrigger.value;
    n++;
  }
  return n;
}

// the event's own time (seconds since startup, CACurrentMediaTime's clock) while the app handles it
static double event_time = -1;

// Pinch callbacks use the input sample's time, including a pointer or wheel takeover.
static BOOL mac_pinch_pointer_event(MBView *v, NSEvent *e, int wid) {
  if (!v.pinch.tracksPan) return NO;
  double prev_event_time = event_time;
  event_time = e.timestamp * 1000.0;
  BOOL suppressed = NO;
  if (e.type == NSEventTypeMouseMoved)
    suppressed = [v.pinch suppressMouseAt:e.timestamp emit:mac_pinch_emit(wid)];
  else if (e.type == NSEventTypeScrollWheel)
    suppressed = [v.pinch suppressScroll:e emit:mac_pinch_emit(wid)];
  else
    [v.pinch endCoasting:mac_pinch_emit(wid)];
  event_time = prev_event_time;
  return suppressed;
}

static void mouse(int wid, int kind, NSPoint p, NSEvent *e) {
  event_time = e.timestamp * 1000.0;
  mb_cb.pointer(wid, kind, p.x, p.y, 0);
  event_time = -1;
}
static void mouse_button(int wid, int kind, NSPoint p, NSEvent *e, int button) {
  event_time = e.timestamp * 1000.0;
  mb_cb.pointer(wid, kind, p.x, p.y, button);
  event_time = -1;
}

static NSCursor *cursor_of(int kind);

// Single source of truth for whether a window-space pointer location belongs to canvas view `v`
// (inside `v.bounds`, hitting `v` rather than titlebar chrome or an embedded native view, and not
// passing through to an uncovered native page).
static BOOL mac_point_on_canvas(MBView *v, NSPoint locInWindow, NSPoint *outQ, BOOL *outOnCanvasOrPage,
                                int *outThrough, int *outInPage) {
  if (!v || !v.window) {
    if (outQ) *outQ = NSZeroPoint;
    if (outOnCanvasOrPage) *outOnCanvasOrPage = NO;
    if (outThrough) *outThrough = 0;
    if (outInPage) *outInPage = 0;
    return NO;
  }
  int wid = v.wid;
  int back = win_active;
  win_use(wid);
  NSPoint q = [v convertPoint:locInWindow fromView:nil];
  NSView *frame = v.window.contentView.superview;
  NSView *hit = frame ? [frame hitTest:locInWindow] : v;
  BOOL on_canvas_or_page = (hit == v || mb_views_owns_view(hit));
  int through = mb_views_pass_through(q.x, q.y);
  int in_page = mb_views_point_in_page(q.x, q.y);
  BOOL on_canvas = on_canvas_or_page && !through && NSPointInRect(q, v.bounds) && hit == v;
  win_use(back);
  if (outQ) *outQ = q;
  if (outOnCanvasOrPage) *outOnCanvasOrPage = on_canvas_or_page;
  if (outThrough) *outThrough = through;
  if (outInPage) *outInPage = in_page;
  return on_canvas;
}

static void mac_canvas_enter(MBView *v) {
  if (!v || v.canvasHovered) return;
  v.canvasHovered = YES;
  MBWinSlot *slot = win_slot_of(v.wid);
  if (slot) [cursor_of(slot.cursorKind) set];
}

// Notify the app that the pointer left the canvas (e.g. entered an embedded native view,
// non-canvas window chrome, or exited the window). Guards against duplicate leaves and active drags.
static void mac_canvas_leave(MBView *v, int wid, BOOL force) {
  if (!v || !v.canvasHovered) return;
  // (its window closed: the pointer's leaving told no one, never the first window nor one opened under its number)
  if (view_wid(v) < 0) {
    v.canvasHovered = NO;
    return;
  }
  if (!force && NSEvent.pressedMouseButtons != 0) return;
  int back = win_active;
  win_use(wid);
  // Keep canvasHovered=YES during mb_cb.pointer(wid, 7, ...) so pointer_left -> mb_host_set_cursor(0)
  // clears any stale canvas cursor (e.g. resize) before handoff, then flip NO so later
  // background frames cannot clobber the native view's cursor.
  if (mb_cb.pointer) mb_cb.pointer(wid, 7, -1, -1, 0);
  v.canvasHovered = NO;
  win_use(back);
}

// After a canvas drag releases its last mouse button, check whether the release landed outside
// the canvas (over an embedded native view, titlebar chrome, or outside the window) and sync leave.
static void mac_canvas_sync_after_up(MBView *v, NSEvent *e) {
  if (view_wid(v) < 0 || !v.window || NSEvent.pressedMouseButtons != 0) return;
  NSPoint q = NSZeroPoint;
  BOOL on_canvas_or_page = NO;
  if (!mac_point_on_canvas(v, e.locationInWindow, &q, &on_canvas_or_page, NULL, NULL)) {
    int wid = v.wid;
    int back = win_active;
    win_use(wid);
    if (on_canvas_or_page) mb_views_sync_hover(q.x, q.y, e);
    else mb_views_clear_hover(e);
    win_use(back);
    mac_canvas_leave(v, wid, YES);
  }
}

void mb_app_sync_canvas_hover(int wid) {
  MBWinSlot *slot = win_slot_of(wid);
  MBView *v = slot.view;
  if (!v || !v.canvasHovered || v.hoverSyncPending) return;
  v.hoverSyncPending = YES;
  __weak MBView *wv = v;
  dispatch_async(dispatch_get_main_queue(), ^{
    MBView *sv = wv;
    if (!sv) return;
    sv.hoverSyncPending = NO;
    if (!sv.canvasHovered || !sv.window || NSEvent.pressedMouseButtons != 0) return;
    if (win_slot_of(wid).view != sv) return;
    NSWindow *w = sv.window;
    BOOL topWin = w.isVisible && !w.isMiniaturized && !w.ignoresMouseEvents &&
                  [NSWindow windowNumberAtPoint:NSEvent.mouseLocation belowWindowWithWindowNumber:0] == w.windowNumber;
    if (!topWin || !mac_point_on_canvas(sv, w.mouseLocationOutsideOfEventStream, NULL, NULL, NULL, NULL)) {
      mac_canvas_leave(sv, wid, NO);
    }
  });
}

- (void)mouseDown:(NSEvent *)e {
  int wid = view_wid(self);
  if (wid < 0) return;
  mac_pinch_pointer_event(self, e, wid);
  clear_stale_sleep_if_active(self.window);
  mac_embed_hit_button_down(wid, e);
  mac_canvas_enter(self);
  NSPoint p = [self pt:e];
  // (a non-activating embedded surface: the press the app's, the keys left where they are and the window not ordered)
  if (mb_embed_should_focus(1, mac_view_embed_flags(self))) {
    [self.window makeFirstResponder:self];
  } else {
    [NSApp preventWindowOrdering];
  }
  // Ctrl-click is the secondary click (a context menu's)
  down_secondary = (e.modifierFlags & NSEventModifierFlagControl) != 0;
  if (down_secondary) {
    mouse_button(wid, 0, p, e, 2);
  } else {
    last_down_dragged = down_dragged;
    down_dragged = false;
    down_event = e;
    mouse(wid, 0, p, e);
    down_event = nil;
  }
}
- (NSDragOperation)draggingSession:(NSDraggingSession *)session
    sourceOperationMaskForDraggingContext:(NSDraggingContext)context {
  (void)session; (void)context;
  return NSDragOperationCopy;
}
- (void)draggingSession:(NSDraggingSession *)session endedAtPoint:(NSPoint)point operation:(NSDragOperation)operation {
  (void)session; (void)point; (void)operation;
  // AppKit consumes the mouse-up, including when the user cancels.
  int wid = view_wid(self);
  if (wid > 0 && embed_mode && win_slots) {
    MBWinSlot *slot = win_slot_of(wid);
    if (slot && slot.embedded) mac_embed_hit_clear_drag(slot);
  }
  if (wid >= 0 && mb_cb.pointer) mb_cb.pointer(wid, 3, -1, -1, 0);
}
- (void)mouseDragged:(NSEvent *)e {
  int wid = view_wid(self);
  if (wid < 0) return;
  lock_moved(wid, e);
  if (!down_secondary) file_drag_event = e;
  mouse(wid, 1, [self pt:e], e);
  file_drag_event = nil;
}
- (void)mouseMoved:(NSEvent *)e {
  int wid = view_wid(self);
  if (wid < 0) return;
  if (mac_pinch_pointer_event(self, e, wid)) return;
  // AppKit routes NSEventTypeMouseMoved to firstResponder regardless of hitTest:. When MBView is
  // still firstResponder while the pointer moves over an embedded native view or titlebar chrome,
  // ignore the move here so we never re-enter canvasHovered or emit a stray pointer(1).
  if (!mac_pointer_lock_held_by(wid) && !mac_point_on_canvas(self, e.locationInWindow, NULL, NULL, NULL, NULL)) {
    mac_canvas_leave(self, wid, NO);
    return;
  }
  mac_canvas_enter(self);
  lock_moved(wid, e);
  mouse(wid, 1, [self pt:e], e);
}
- (void)rightMouseDragged:(NSEvent *)e {
  int wid = view_wid(self);
  if (wid < 0) return;
  lock_moved(wid, e);
  mouse(wid, 1, [self pt:e], e);
}
- (void)otherMouseDragged:(NSEvent *)e {
  int wid = view_wid(self);
  if (wid < 0) return;
  lock_moved(wid, e);
  mouse(wid, 1, [self pt:e], e);
}
// the middle button (the system's 2): the host's 3, down and up (the back and forward buttons, 3 and 4, as they go up)
- (void)otherMouseDown:(NSEvent *)e {
  int wid = view_wid(self);
  if (wid < 0) return;
  mac_pinch_pointer_event(self, e, wid);
  if (e.buttonNumber == 2) {
    mac_embed_hit_button_down(wid, e);
    mac_canvas_enter(self);
    mouse_button(wid, 0, [self pt:e], e, 3);
  }
}
- (void)mouseUp:(NSEvent *)e {
  int wid = view_wid(self);
  if (wid < 0) return;
  mac_embed_hit_button_up(wid, e);
  if (down_secondary) {
    down_secondary = 0;
    mouse_button(wid, 2, [self pt:e], e, 2);
  } else {
    mouse(wid, 2, [self pt:e], e);
  }
  mac_canvas_sync_after_up(self, e);
}
- (void)rightMouseDown:(NSEvent *)e {
  int wid = view_wid(self);
  if (wid < 0) return;
  mac_pinch_pointer_event(self, e, wid);
  clear_stale_sleep_if_active(self.window);
  mac_embed_hit_button_down(wid, e);
  mac_canvas_enter(self);
  mouse_button(wid, 0, [self pt:e], e, 2);
}
- (void)rightMouseUp:(NSEvent *)e {
  int wid = view_wid(self);
  if (wid < 0) return;
  mac_embed_hit_button_up(wid, e);
  mouse_button(wid, 2, [self pt:e], e, 2);
  mac_canvas_sync_after_up(self, e);
}
// the pointer gone out of the window (nothing hovered), and its shape where it comes in
- (void)mouseExited:(NSEvent *)e {
  // (its window closed: no longer over it, told no one; view_wid in mac_canvas_leave)
  if (view_wid(self) < 0) {
    self.canvasHovered = NO;
    return;
  }
  if (self.pinch.tracksPan) {
    NSWindow *w = self.window;
    if (!self.pinch.coasting || (w && NSPointInRect([w convertPointToScreen:e.locationInWindow], w.frame))) return;
    mac_pinch_pointer_event(self, e, self.wid);
  }
  mac_canvas_leave(self, self.wid, NO);
}
// A corner's resizing cursor where AppKit has none public (before macOS 15): its sideways one turned an eighth, `turn` in
// degrees, about its middle.
static NSCursor *cursor_turned(CGFloat turn) {
  NSImage *from = NSCursor.resizeLeftRightCursor.image;
  NSSize z = from.size;
  CGFloat d = ceil(hypot(z.width, z.height));
  NSImage *to = [NSImage imageWithSize:NSMakeSize(d, d) flipped:NO drawingHandler:^BOOL(NSRect r) {
    NSAffineTransform *t = [NSAffineTransform transform];
    [t translateXBy:NSMidX(r) yBy:NSMidY(r)];
    [t rotateByDegrees:turn];
    [t concat];
    [from drawInRect:NSMakeRect(-z.width / 2, -z.height / 2, z.width, z.height)];
    return YES;
  }];
  return [[NSCursor alloc] initWithImage:to hotSpot:NSMakePoint(d / 2, d / 2)];
}
static NSCursor *cursor_of(int kind) {
  switch (kind) {
    case 1: return NSCursor.pointingHandCursor;
    case 2: return NSCursor.IBeamCursor;
    case 3: return NSCursor.resizeLeftRightCursor;
    case 4: return NSCursor.resizeUpDownCursor;
    case 5: return NSCursor.openHandCursor;
    case 6: return NSCursor.closedHandCursor;
    case 7: return NSCursor.crosshairCursor;
    case 8: return NSCursor.operationNotAllowedCursor;
    // a corner's, top left to bottom right (9) and top right to bottom left (10): the window's own corner cursors,
    // public from macOS 15; before it AppKit has none public, and its sideways one turned stands for them
    case 9:
    case 10:
#if defined(__MAC_15_0) && __MAC_OS_X_VERSION_MAX_ALLOWED >= __MAC_15_0
      if (@available(macOS 15.0, *))
        return [NSCursor frameResizeCursorFromPosition:kind == 9 ? NSCursorFrameResizePositionTopLeft
                                                                 : NSCursorFrameResizePositionTopRight
                                          inDirections:NSCursorFrameResizeDirectionsAll];
#endif
    {
      static NSCursor *down, *up;
      if (!down) {
        down = cursor_turned(-45);
        up = cursor_turned(45);
      }
      return kind == 9 ? down : up;
    }
    default: return NSCursor.arrowCursor;
  }
}
- (void)cursorUpdate:(NSEvent *)e {
  (void)e;
  if (!self.canvasHovered) {
    if (!self.window || !mac_point_on_canvas(self, self.window.mouseLocationOutsideOfEventStream, NULL, NULL, NULL, NULL))
      return;
    self.canvasHovered = YES;
  }
  [cursor_of(win_slot_of(self.wid).cursorKind) set];
}
- (void)otherMouseUp:(NSEvent *)e {
  int wid = view_wid(self);
  if (wid < 0) return;
  if (e.buttonNumber == 2) {
    mac_embed_hit_button_up(wid, e);
    mouse_button(wid, 2, [self pt:e], e, 3);
    mac_canvas_sync_after_up(self, e);
  } else if (e.buttonNumber == 3) {
    if (!go_back(wid)) [super otherMouseUp:e];
  }
  // the forward button: the app's key (key_forward), read as its forward
  else if (e.buttonNumber == 4) mb_cb.key(wid, 40, 0);
  else [super otherMouseUp:e];
}
- (void)scrollWheel:(NSEvent *)e {
  int wid = view_wid(self);
  if (wid < 0) return;
  if (mac_pinch_pointer_event(self, e, wid)) return;
  clear_stale_sleep_if_active(self.window);
  NSPoint p = [self pt:e];
  BOOL precise = e.hasPreciseScrollingDeltas;
  double dy = precise ? e.scrollingDeltaY : e.scrollingDeltaY * 40.0;
  double dx = precise ? e.scrollingDeltaX : e.scrollingDeltaX * 40.0;
  // (phase: 4 a mouse's notch, 3 momentum after the fingers, 2 the fingers lifted or called off, 5 the fingers set down
  // (or resting, not moved yet), 1 the fingers moving, 0 none said)
  int phase = !precise                                                     ? 4
              : e.momentumPhase != NSEventPhaseNone                        ? 3
              : (e.phase & (NSEventPhaseEnded | NSEventPhaseCancelled))    ? 2
              : (e.phase & (NSEventPhaseBegan | NSEventPhaseMayBegin))     ? 5
              : e.phase != NSEventPhaseNone                                ? 1
                                                                           : 0;
  NSEventModifierFlags m = e.modifierFlags;
  int mods = ((m & NSEventModifierFlagShift) ? 1 : 0) | ((m & NSEventModifierFlagControl) ? 2 : 0) |
             ((m & NSEventModifierFlagOption) ? 4 : 0) | ((m & NSEventModifierFlagCommand) ? 8 : 0);
  // (the event's own time, as a pointer's: how fast a sweep went is by the samples' times, not their callbacks')
  double prev_event_time = event_time;
  event_time = e.timestamp * 1000.0;
  mb_cb.wheel(wid, p.x, p.y, -dx, -dy, phase | (mods << 4));
  event_time = prev_event_time;
}
- (void)updatePinchTouches:(NSEvent *)e inView:(NSView *)view {
  int wid = view_wid(self);
  if (wid < 0 || !pinch_cb) return;
  double prev_event_time = event_time;
  event_time = e.timestamp * 1000.0;
  [self.pinch touches:e inView:view emit:mac_pinch_emit(wid) hover:^{ mb_app_sync_canvas_hover(wid); }];
  event_time = prev_event_time;
}
- (void)touchesBeganWithEvent:(NSEvent *)e { [self updatePinchTouches:e inView:self]; }
- (void)touchesMovedWithEvent:(NSEvent *)e { [self updatePinchTouches:e inView:self]; }
- (void)touchesEndedWithEvent:(NSEvent *)e { [self updatePinchTouches:e inView:self]; }
- (void)touchesCancelledWithEvent:(NSEvent *)e {
  double prev_event_time = event_time;
  event_time = e.timestamp * 1000.0;
  mac_pinch_cancel_view(self, view_wid(self));
  event_time = prev_event_time;
}

// Offer the gesture to View::on_pinch before the legacy Ctrl + wheel_pinch path.
- (void)magnifyWithEvent:(NSEvent *)e {
  int wid = view_wid(self);
  if (wid < 0) return;
  clear_stale_sleep_if_active(self.window);
  NSEventModifierFlags m = e.modifierFlags;
  int mods = ((m & NSEventModifierFlagShift) ? 1 : 0) | ((m & NSEventModifierFlagControl) ? 2 : 0) |
             ((m & NSEventModifierFlagOption) ? 4 : 0) | ((m & NSEventModifierFlagCommand) ? 8 : 0);
  double prev_event_time = event_time;
  event_time = e.timestamp * 1000.0;
  BOOL tracked = self.pinch.tracksPan;
  [self.pinch magnify:e mods:mods point:^{ return [self pt:e]; } emit:mac_pinch_emit(wid)
                wheel:^(NSPoint p, double mag) { mb_cb.wheel(wid, p.x, p.y, 0, -mag * 100.0, 1 | ((2 | 16) << 4)); }];
  if (tracked && !self.pinch.tracksPan && (e.phase & NSEventPhaseEnded)) mb_app_sync_canvas_hover(wid);
  event_time = prev_event_time;
}

// ---- keys ----

// Modifier changes are input of their own: the app can change a control before another key is pressed.
- (void)flagsChanged:(NSEvent *)e {
  int wid = view_wid(self);
  if (wid < 0) return;
  NSEventModifierFlags m = e.modifierFlags;
  int mods = ((m & NSEventModifierFlagShift) ? 1 : 0) | ((m & NSEventModifierFlagControl) ? 2 : 0) |
             ((m & NSEventModifierFlagOption) ? 4 : 0) | ((m & NSEventModifierFlagCommand) ? 8 : 0);
  mac_phys_flags(self, win_slot_of(wid), e);
  // (this view's window's, as its keys are: one that has closed, dropped, late_event.h)
  mb_cb.key(wid, 0, mods);
}

// A key with ⌘ is the view's first, as it was before the app had a menu bar (the app's shortcuts, a field's editing
// keys, a key catcher's): system shortcuts go on to AppKit (window cycling, ⌘Q, ⌘W, ⌘H, ⌥⌘H, ⌘M, ⌃⌘F).
// The menu first offers ⌘W to the app (mac_menu_keys.h); with no menu bar they come back here as keys (keyDown).
- (BOOL)performKeyEquivalent:(NSEvent *)e {
  MB_VIEW_IN(NO);
  if (e.type != NSEventTypeKeyDown || !(e.modifierFlags & NSEventModifierFlagCommand) || self.window.firstResponder != self)
    return [super performKeyEquivalent:e];
  [self frameBeforeKey];
  NSEventModifierFlags m = mac_key_flags(e);
  NSString *c = e.charactersIgnoringModifiers.lowercaseString;
  NSEventModifierFlags cmd = NSEventModifierFlagCommand;
  // In embedded host mode, only claim field-editing Cmd shortcuts while an IME text field is
  // focused (Cmd+A/C/X/V/Z and Cmd+arrows); let all host shortcuts (Cmd+T/W/K/L/Q/H/M...) flow
  // natively to the host NSApplication / Chromium menu & accelerator table.
  if (embed_mode) {
    BOOL editCmd = self.imeActive &&
                   ((m == cmd && ([c isEqualToString:@"a"] || [c isEqualToString:@"c"] ||
                                  [c isEqualToString:@"x"] || [c isEqualToString:@"v"] ||
                                  [c isEqualToString:@"z"])) ||
                    (m == (cmd | NSEventModifierFlagShift) && [c isEqualToString:@"z"]) ||
                    e.keyCode == 123 || e.keyCode == 124 || e.keyCode == 125 || e.keyCode == 126 ||
                    e.keyCode == 51 || e.keyCode == 117);
    if (!editCmd) {
      if (!mb_mac_keycode_is_modifier(e.keyCode)) (void)mb_non_mod_seq_bump(&mac_non_mod_key_down_seq);
      if (embed_unhandled_key_handler_cb || embed_unhandled_key_cb) {
        int mods = ((m & NSEventModifierFlagShift) ? 1 : 0) | ((m & NSEventModifierFlagControl) ? 2 : 0) |
                   ((m & NSEventModifierFlagOption) ? 4 : 0) | ((m & NSEventModifierFlagCommand) ? 8 : 0);
        if (embed_unhandled_key_handler_cb) {
          return embed_unhandled_key_handler_cb(self.wid, (int32_t)e.keyCode, mods, embed_unhandled_key_handler_ctx) != 0
                     ? YES
                     : NO;
        }
        embed_unhandled_key_cb(self.wid, (int32_t)e.keyCode, mods);
      }
      return NO;
    }
    [self keyDown:e];
    return YES;
  }
  // Only a remote screen (mode >= 2) keeps the window shortcuts. A terminal (mode 1) lets AppKit handle them.
  BOOL remoteKeys = self.keyCatching >= 2 && self.imeActive && self.markedLen == 0;
  BOOL system = mac_system_key(m, c) || (!remoteKeys && m == cmd && [c isEqualToString:@"w"]);
  // AppKit handles window cycling after key equivalents, even without a menu bar.
  BOOL cycle = !remoteKeys && mac_cycle_key(m, e.keyCode, c);
  if (cycle || (system && NSApp.mainMenu)) {
    if (!mb_mac_keycode_is_modifier(e.keyCode)) (void)mb_non_mod_seq_bump(&mac_non_mod_key_down_seq);
    return NO;
  }
  [self keyDown:e];
  return YES;
}

// The menu bar's editing items (the system's Edit menu, mb_host_menu_setup): each the key it names, pressed; greyed
// where the app says it can do nothing (mb_host_edit_can), as the system's fields have theirs.
- (BOOL)validateMenuItem:(NSMenuItem *)item {
  SEL a = item.action;
  int32_t bit = a == @selector(cut:)         ? 1
                : a == @selector(copy:)      ? 2
                : a == @selector(paste:)     ? 4
                : a == @selector(selectAll:) ? 8
                : a == @selector(undo:)      ? 16
                : a == @selector(redo:)      ? 32
                                             : 0;
  MBWinSlot *slot = win_slot_of(self.wid) ?: slot_of_window(self.window);
  int32_t can = slot ? slot.editCan : -1;
  return bit == 0 || can < 0 || (can & bit) != 0;
}
static void mac_tap_key(int wid, int32_t code, int32_t mods) {
  mb_cb.key(wid, code, mods);
  IN_EXPLICIT_WINDOW(wid, mb_host_outside(MB_OUTSIDE_KEY_UP, code, mods));
}

- (void)cut:(id)sender {
  int wid = view_wid(self);
  if (wid < 0) return;
  mb_cb.key(wid, 14, 8);
}
- (void)copy:(id)sender {
  int wid = view_wid(self);
  if (wid < 0) return;
  mb_cb.key(wid, 13, 8);
}
- (void)paste:(id)sender {
  int wid = view_wid(self);
  if (wid < 0) return;
  if (self.keyCatching && self.imeActive && self.markedLen == 0) {
    mac_tap_key(wid, 1000 + 'v', 8);
    return;
  }
  paste_from(self, wid, NSPasteboard.generalPasteboard, 8);
}
- (void)selectAll:(id)sender {
  int wid = view_wid(self);
  if (wid < 0) return;
  mb_cb.key(wid, 12, 8);
}
- (void)undo:(id)sender {
  int wid = view_wid(self);
  if (wid < 0) return;
  if (self.keyCatching && self.imeActive && self.markedLen == 0) {
    mac_tap_key(wid, 1000 + 'z', 8);
    return;
  }
  mb_cb.key(wid, 1000 + 'z', 8);
}
- (void)redo:(id)sender {
  int wid = view_wid(self);
  if (wid < 0) return;
  if (self.keyCatching && self.imeActive && self.markedLen == 0) {
    mac_tap_key(wid, 1000 + 'z', 9);
    return;
  }
  mb_cb.key(wid, 1000 + 'z', 9);
}

// Physical top-row digit keys (kVK_ANSI_1..0) map to ASCII digits when Control is held without Shift,
// so Control+1..9 still match on layouts whose unshifted digit row gives non-ASCII text or punctuation.
static int mac_digit_key_code(unsigned short keyCode) {
  switch (keyCode) {
    case 18: return 1000 + '1';
    case 19: return 1000 + '2';
    case 20: return 1000 + '3';
    case 21: return 1000 + '4';
    case 23: return 1000 + '5';
    case 22: return 1000 + '6';
    case 26: return 1000 + '7';
    case 28: return 1000 + '8';
    case 25: return 1000 + '9';
    case 29: return 1000 + '0';
    default: return 0;
  }
}

static int mac_char_key_code(NSEvent *e, NSEventModifierFlags m) {
  if ((m & NSEventModifierFlagControl) && !(m & NSEventModifierFlagShift)) {
    int digit = mac_digit_key_code(e.keyCode);
    if (digit) return digit;
  }
  NSString *c = e.charactersIgnoringModifiers.lowercaseString;
  if (c.length == 1) {
    unichar ch = [c characterAtIndex:0];
    if (ch >= 32 && ch != 0x7F && ch < 0xF700) return 1000 + ch;
  }
  return 0;
}

// A key meets the host as the app's last frame left it. What a window was handed from outside its own frames and
// events (an embedder giving a surface what it shows: a field given the focus) the host learns with that window's
// next frame (whether a field takes keys: ui's sync_ime, which says nothing of a window that is not the one in
// place), so a key that came before that frame was sent on as the app's own key and lost to the field: the first
// typed into a window just shown. The app says when that is so (imeOwed: @hostapi.ime_owed), and only then is the
// frame owed drawn before the key, as a resize draws its own (drawWithWindow); a frame owed for anything else, a
// motion under way, is the display's next as ever, no key drawing one.
- (void)frameBeforeKey {
  if (!self.imeOwed || !self.wantFrame || in_app_frame || present_now_depth > 0 || settle || record_dir ||
      !view_window_shown(self))
    return;
  frame_late = 0;
  self.lastTick = -1.0;
  CFTimeInterval now = MB_HOST_MEDIA_TIME();
  [self drawFrameFor:MAX(now, [self syncTargetAt:now]) * 1000.0];
}

- (void)keyDown:(NSEvent *)e {
  // (a view whose window has closed: the key counted held as the key is, in no window's slot (a window opened since
  // under its number not touched), its own key up letting it go; handed to no window, late_event.h)
  int wid = view_wid(self);
  if (wid < 0) {
    if (!mb_mac_keycode_is_modifier(e.keyCode)) {
      mb_non_mod_keys_down(&mac_orphan_non_mod_keys, (uint32_t)e.keyCode);
      (void)mb_non_mod_seq_bump(&mac_non_mod_key_down_seq);
    }
    return;
  }
  [self frameBeforeKey];
  BOOL prevActive = cur_key_down_active;
  BOOL prevRepeat = cur_key_down_repeat;
  unsigned short prevKc = cur_key_down_kc;
  MBWinSlot *prevSlot = cur_key_down_slot;
  cur_key_down_active = YES;
  cur_key_down_repeat = e.isARepeat;
  cur_key_down_kc = e.keyCode;
  cur_key_down_slot = win_slot_of(wid) ?: slot_of_window(self.window);
  BOOL prevOffered = key_down_offered;
  key_down_offered = mac_key_offered(e) || mac_page_typed(self.window, e);
  if (!mb_mac_keycode_is_modifier(e.keyCode)) {
    mb_non_mod_keys_down(cur_key_down_slot ? &cur_key_down_slot->physNonModKeys : &mac_orphan_non_mod_keys,
                         (uint32_t)e.keyCode);
    (void)mb_non_mod_seq_bump(&mac_non_mod_key_down_seq);
  }
  mac_phys_down(self, cur_key_down_slot, e);
  [self handleKeyDown:e];
  key_down_offered = prevOffered;
  cur_key_down_active = prevActive;
  cur_key_down_repeat = prevRepeat;
  cur_key_down_kc = prevKc;
  cur_key_down_slot = prevSlot;
}

static void mac_handle_key_up_event(NSEvent *e, NSWindow *fallbackWin);

// Ask the app's window-key handler and pair any accepted key-down with mac_held_record so MB_OUTSIDE_KEY_UP fires once.
static int32_t mac_ask_window_key(int wid, unsigned short kc, int32_t code, int32_t mods) {
  if (!window_key) return 0;
  int32_t taken = window_key(wid, code, mods);
  if (taken && code != 0) mac_held_record(win_slot_of(wid), kc, code);
  return taken;
}

// A key the canvas does not hand the app (a function key, one the text system does nothing with), nothing having taken
// it: said as the last of them alone, so what the app's own views are told of stays as it was.
static void mac_canvas_key_left(MBView *v, NSEvent *e, int32_t mods) {
  int code = mac_named_key_code(e.keyCode);
  if (!code || !window_key || v.markedLen > 0) return;
  int ask_mods = mods | MB_KEY_LEFT_OVER | (e.isARepeat ? MB_KEY_REPEAT : 0);
  IN_EXPLICIT_WINDOW(view_wid(v), (void)mac_ask_window_key(wid_, e.keyCode, code, ask_mods));
}

- (void)keyUp:(NSEvent *)e {
  // (a window that has closed: the key let go of as held, handed to no window)
  if (view_wid(self) < 0) {
    mb_non_mod_keys_up(&mac_orphan_non_mod_keys, (uint32_t)e.keyCode);
    return;
  }
  mac_handle_key_up_event(e, self.window);
}

- (void)handleKeyDown:(NSEvent *)e {
  int wid = view_wid(self);
  if (wid < 0) return;
  clear_stale_sleep_if_active(self.window);
  if (e.keyCode == 49 && !e.isARepeat && !self.imeActive) {
    MBWinSlot *s = win_slot_of(wid);
    if (s) s.spaceHeld = YES;
    IN_EXPLICIT_WINDOW(wid, mb_host_outside(MB_OUTSIDE_SPACE, 0, 1));
  }
  // a key catcher's focus (apple_device.h): its keys (a composition under way keeps them)
  if (self.keyCatching && self.imeActive && self.markedLen == 0) {
    int cmods = 0;
    int caught = catch_key_down_code(e, &cmods);
    if (caught) {
      if (cur_key_down_slot) mac_held_record(cur_key_down_slot, e.keyCode, caught);
      if (e.isARepeat) cmods |= MB_KEY_REPEAT;
      mb_cb.key(wid, caught, cmods);
      return;
    }
  }
  NSEventModifierFlags m = e.modifierFlags;
  int mods = ((m & NSEventModifierFlagShift) ? 1 : 0) | ((m & NSEventModifierFlagControl) ? 2 : 0) |
             ((m & NSEventModifierFlagOption) ? 4 : 0) | ((m & NSEventModifierFlagCommand) ? 8 : 0);
  // the arrows and the deleting keys (with ⌘, ⌥ or none): what the text system makes of them while a field has the
  // keyboard (doCommandBySelector: ⌘← to the line's start, ⌘⌫ deleting to it); else the app's, as the keys they are
  int arrow = e.keyCode == 123 ? 3 : e.keyCode == 124 ? 4 : e.keyCode == 126 ? 5 : e.keyCode == 125 ? 6 : 0;
  int editing = arrow ? arrow : e.keyCode == 51 ? 1 : e.keyCode == 117 ? 2 : 0;
  if (m & NSEventModifierFlagCommand) {
    NSString *c = e.charactersIgnoringModifiers.lowercaseString;
    if (editing) {
      if (self.imeActive) {
        NSUInteger wasMarked = self.markedLen;
        self.imeHandled = NO;
        [self interpretKeyEvents:@[ e ]];
        if (!self.imeHandled && wasMarked == 0) mac_canvas_key_left(self, e, mods);
      } else mac_send_key(wid, editing, mods);
    } else if (e.keyCode == 36 || e.keyCode == 76) {
      // ⌘Return: the Enter key held with ⌘ (a message sent where Enter is a new line); a composition under way keeps it
      if (self.markedLen > 0) [self interpretKeyEvents:@[ e ]];
      else mac_send_key(wid, 7, mods);
    } else if ([c isEqualToString:@"q"]) [NSApp terminate:nil];
    else if ([c isEqualToString:@"a"]) mac_send_key(wid, 12, mods);
    else if ([c isEqualToString:@"c"]) mac_send_key(wid, 13, mods);
    else if ([c isEqualToString:@"x"]) mac_send_key(wid, 14, mods);
    else if ([c isEqualToString:@"v"]) paste_from(self, wid, NSPasteboard.generalPasteboard, mods);
    else if (c.length == 1 && [c characterAtIndex:0] >= 0xF700 && mac_named_key_code(e.keyCode)) {
      // (Home, End, Page Up, Page Down, F1 to F12: by their own codes, no character's)
      mac_send_key(wid, mac_named_key_code(e.keyCode), mods);
    } else if (c.length == 1) {
      // any other ⌘ key: the app's shortcut (1000 + the character)
      mac_send_key(wid, 1000 + [c characterAtIndex:0], mods);
    }
    return;
  }
  // Escape and Tab are the app's (a composition under way keeps its Escape)
  if (e.keyCode == 53 && self.markedLen == 0) {
    mac_send_key(wid, 17, mods);
    return;
  }
  if (e.keyCode == 48 && self.markedLen == 0) {
    mac_send_key(wid, 18, mods);
    return;
  }
  if (e.keyCode == 110 && mods == 0 && self.markedLen == 0) {
    mac_send_key(wid, 54, 0);
    return;
  }
  if (e.keyCode == 109 && mods == 1 && self.markedLen == 0) {
    mac_send_key(wid, 51, 1);
    return;
  }
  if (self.imeActive) {
    // ⌥ with an arrow and an empty field: the app's (the chat before or after)
    if (arrow && (m & NSEventModifierFlagOption) && self.mirror.length == 0 && self.markedLen == 0) {
      mac_send_key(wid, arrow, mods);
      return;
    }
    NSUInteger wasMarked = self.markedLen;
    self.imeHandled = NO;
    [self interpretKeyEvents:@[ e ]];
    // Send Control keys not handled by the text system (such as ⌃1..⌃9) to the app when no composition is active.
    // Cocoa Control editing bindings (⌃A, ⌃E, ⌃K, and user key bindings) already ran in doCommandBySelector:.
    if (!self.imeHandled && wasMarked == 0 && self.markedLen == 0) {
      int code = !(m & NSEventModifierFlagControl)                    ? 0
                 : arrow                                              ? arrow
                 : !editing && e.keyCode != 36 && e.keyCode != 76 ? mac_char_key_code(e, m)
                                                                      : 0;
      if (code) mac_send_key(wid, code, mods);
      else mac_canvas_key_left(self, e, mods);
    }
    return;
  }
  // without a field to type in: keys that scroll the list under the pointer
  switch (e.keyCode) {
    case 115: mac_send_key(wid, 8, mods); break;   // Home
    case 119: mac_send_key(wid, 9, mods); break;   // End
    case 116: mac_send_key(wid, 15, mods); break;  // Page Up
    case 121: mac_send_key(wid, 16, mods); break;  // Page Down
    case 126: mac_send_key(wid, 5, mods); break;   // up
    case 125: mac_send_key(wid, 6, mods); break;   // down
    case 123: mac_send_key(wid, 3, mods); break;   // left
    case 124: mac_send_key(wid, 4, mods); break;   // right
    case 51: mac_send_key(wid, 1, mods); break;    // Delete (Backspace)
    case 117: mac_send_key(wid, 2, mods); break;   // forward Delete
    case 36:
    case 76: mac_send_key(wid, 7, mods); break;    // Return, Enter
    default: {
      // a character with no field to take it (Space, a letter): the app's, as 1000 + it
      int code = mac_char_key_code(e, m);
      if (code) mac_send_key(wid, code, mods);
      else mac_canvas_key_left(self, e, mods);
    }
  }
}

static int shift_down(void) {
  return ([NSEvent modifierFlags] & NSEventModifierFlagShift) ? 1 : 0;
}

// What the text system makes of a key (interpretKeyEvents: the system's key bindings, the person's own among them), as
// the framework's keys: the editing keys and, for the moves and deletions the arrows don't name, its edit keys
// (ui's key_code_word_back…); "…AndModifySelection" is the same with Shift. One the field does nothing with (a scroll,
// transpose:) is no key.
- (void)doCommandBySelector:(SEL)sel {
  int wid = view_wid(self);
  if (wid < 0) return;
  static NSDictionary<NSString *, NSNumber *> *codes;
  static dispatch_once_t once;
  dispatch_once(&once, ^{
    codes = @{
      @"deleteBackward:" : @1, @"deleteBackwardByDecomposingPreviousCharacter:" : @1, @"deleteForward:" : @2,
      @"moveLeft:" : @3, @"moveBackward:" : @3, @"moveRight:" : @4, @"moveForward:" : @4,
      @"moveUp:" : @5, @"moveDown:" : @6, @"insertNewline:" : @7,
      @"scrollPageUp:" : @15, @"pageUp:" : @15, @"scrollPageDown:" : @16, @"pageDown:" : @16,
      @"moveWordLeft:" : @20, @"moveWordBackward:" : @20, @"moveWordRight:" : @21, @"moveWordForward:" : @21,
      @"moveToLeftEndOfLine:" : @22, @"moveToBeginningOfLine:" : @22,
      @"moveToRightEndOfLine:" : @23, @"moveToEndOfLine:" : @23,
      @"moveToBeginningOfParagraph:" : @24, @"moveToEndOfParagraph:" : @25,
      @"moveToBeginningOfDocument:" : @26, @"moveToEndOfDocument:" : @27,
      @"moveParagraphBackward:" : @28, @"moveParagraphForward:" : @29,
      @"deleteWordBackward:" : @30, @"deleteWordForward:" : @31,
      @"deleteToBeginningOfLine:" : @32, @"deleteToEndOfLine:" : @33,
      @"deleteToBeginningOfParagraph:" : @34, @"deleteToEndOfParagraph:" : @35,
    };
  });
  NSString *s = NSStringFromSelector(sel);
  int mods = 0;
  if ([s hasSuffix:@"AndModifySelection:"]) {
    s = [[s substringToIndex:s.length - @"AndModifySelection:".length] stringByAppendingString:@":"];
    mods = 1;
  }
  int code = codes[s].intValue;
  if ([s isEqualToString:@"insertLineBreak:"] || [s isEqualToString:@"insertNewlineIgnoringFieldEditor:"]) {
    code = 7;
    mods = 1;
  }
  if (code == 7 && shift_down()) mods |= 1;
  if (code) {
    self.imeHandled = YES;
    mac_page_refused = NO;
    mac_send_key(wid, code, mods);
  } else if (mac_page_refuse(self)) {
    // (a page's, which WebKit sends up from the page to see whether anything over it has a use for the command: said
    // honestly, so WebKit gives the key back. The last of the responders is WebKit's own, listening for that.)
    NSResponder *last = self;
    while (last.nextResponder) last = last.nextResponder;
    if (last != self) [last doCommandBySelector:sel];
  }
}

// ---- NSTextInputClient ----

// (the pointer out of the way of the words a key writes, back as the mouse moves, as in AppKit's own fields: by a key
// alone, never by dictation, a paste or the app)
#define MB_KEY_WROTE_WORDS() \
  do { \
    if (NSApp.currentEvent.type == NSEventTypeKeyDown) [NSCursor setHiddenUntilMouseMoves:YES]; \
  } while (0)
static void mac_outside_note_ime_commit(NSInteger event_win_num);
static void mac_outside_note_ime_marked(void);
#define MB_IME_COMMITTED(win_num) mac_outside_note_ime_commit(win_num)
#define MB_IME_MARKED() mac_outside_note_ime_marked()
#include "mac_ime.h"

@end

// ---------------------------------------------------------------------------
// Scripted runs (INVAR_SCRIPT=ime): drives the same NSTextInputClient calls an
// input method makes, and saves snapshots, so it can run unattended.

static void shot(const char *name) {
  if (!shot_path) return;
  // the pages' pictures taken as they are now: the snapshot has them once they are in (ten seconds, else said)
  mb_views_snap_all();
  int i = 0;
  for (; i < 2000 && mb_views_snapping(); i++)
    [[NSRunLoop mainRunLoop] runMode:NSDefaultRunLoopMode beforeDate:[NSDate dateWithTimeIntervalSinceNow:0.005]];
  if (mb_views_snapping()) {
    fprintf(stderr, "SETTLE FAIL: a page's picture not taken in 10 s\n");
    exit(3);
  }
  char p[1024];
  snprintf(p, sizeof p, "%s/%s.png", shot_path, name);
  int ok = mb_render_snapshot(p);
  fprintf(stdout, "SHOT %s %s\n", p, ok ? "ok" : "failed");
  fflush(stdout);
}

static void run_script_step(int step) {
  MBView *v = the_view;
  NSSize s = v.bounds.size;
  if (strcmp(script, "ime") == 0) {
    switch (step) {
      case 20: shot("01-start"); break;
      case 21:  // click the composer
        mb_cb.pointer(0, 0, 120, s.height - 30, 0);
        mb_cb.pointer(0, 2, 120, s.height - 30, 0);
        break;
      case 30:
        [v setMarkedText:@"ni'hao" selectedRange:NSMakeRange(6, 0) replacementRange:NSMakeRange(NSNotFound, 0)];
        break;
      case 40: shot("02-composing"); break;
      case 41: [v insertText:@"你好" replacementRange:NSMakeRange(NSNotFound, 0)]; break;
      case 42: [v insertText:@"，MoonBit " replacementRange:NSMakeRange(NSNotFound, 0)]; break;
      case 43:
        [v setMarkedText:@"shi'jie" selectedRange:NSMakeRange(3, 0) replacementRange:NSMakeRange(NSNotFound, 0)];
        break;
      case 50: shot("03-composing-2"); break;
      case 51: [v insertText:@"世界 👋" replacementRange:NSMakeRange(NSNotFound, 0)]; break;
      case 60: shot("04-typed"); break;
      case 61: [v doCommandBySelector:@selector(insertNewline:)]; break;
      case 100: shot("05-sent"); break;
      case 101:
        for (int i = 0; i < 40; i++) mb_cb.wheel(0, 300, 300, 0, -120, 0);
        break;
      case 140: shot("06-scrolled"); break;
      case 141: exit(0);
    }
    script_next();
  } else if (strcmp(script, "books") == 0) {
    // the shelf, a book opened, the next page, then the reader's panels:
    // with a mouse the contents and the layout docked at the right; in a
    // phone's window the bars a tap in the middle brings, and the contents'
    // sheet
    int narrow = s.width < 700;
    switch (step) {
      case 30: shot("books-1-shelf"); break;
      case 31: {
        double x = narrow ? 70 : 110, y = narrow ? 200 : 220;
        mb_cb.pointer(0, 0, x, y, 0); mb_cb.pointer(0, 2, x, y, 0); break;
      }
      case 60: shot("books-2-page"); break;
      case 61: mb_cb.pointer(0, 0, s.width - 30, 400, 0); mb_cb.pointer(0, 2, s.width - 30, 400, 0); break;
      case 90: shot("books-3-next"); break;
      case 91:
        if (narrow) { mb_cb.pointer(0, 0, s.width / 2, s.height / 2, 0); mb_cb.pointer(0, 2, s.width / 2, s.height / 2, 0); }
        else { mb_cb.pointer(0, 0, s.width - 62, 22, 0); mb_cb.pointer(0, 2, s.width - 62, 22, 0); }
        break;
      case 120: shot(narrow ? "books-4-bars" : "books-4-contents"); break;
      case 121: {
        double x = narrow ? 81 : s.width - 28, y = narrow ? s.height - 45 : 22;
        mb_cb.pointer(0, 0, x, y, 0); mb_cb.pointer(0, 2, x, y, 0); break;
      }
      case 160: shot(narrow ? "books-5-contents" : "books-5-layout"); break;
      case 161: exit(0);
    }
    script_next();
  } else if (strcmp(script, "photos") == 0) {
    // decodes take a while: shots once they have had time; far down; back
    // up and a picture opened
    int narrow = s.width < 700;
    if (step == 120) shot("photos-1");
    if (step == 121) for (int i = 0; i < 30; i++) mb_cb.wheel(0, 300, 300, 0, 200, 0);
    if (step == 220) shot("photos-2");
    if (step == 221) for (int i = 0; i < 60; i++) mb_cb.wheel(0, 300, 300, 0, -200, 0);
    if (step == 260) {
      double x = narrow ? 50 : 110, y = narrow ? 150 : 200;
      mb_cb.pointer(0, 0, x, y, 0); mb_cb.pointer(0, 2, x, y, 0);
    }
    if (step == 340) shot("photos-3-viewer");
    if (step == 341) exit(0);
    script_next();
  } else if (strcmp(script, "kit") == 0) {
    // the demo's kit screen (INVAR_SCREEN=kit): the first page; scrolled, the next one pushed (the bar's button at its
    // right); swiped back from the left edge, held halfway; let go: the first page as it was left
    switch (step) {
      case 30: shot("kit-1-root"); break;
      // scrolled down first: back, it is where it was left
      case 31: mb_cb.wheel(0, 200, 500, 0, 360, 0); break;
      case 40: mb_cb.pointer(0, 0, s.width - 50, 26, 0); mb_cb.pointer(0, 2, s.width - 50, 26, 0); break;
      case 80: shot("kit-2-pushed"); break;
      case 81: mb_cb.pointer(0, 0, 5, 400, 0); break;
      case 120: shot("kit-3-swipe"); break;
      case 121: mb_cb.pointer(0, 2, 5 + 10 * 20, 400, 0); break;
      case 170: shot("kit-4-back"); break;
      case 171: exit(0);
    }
    if (step > 81 && step <= 91) mb_cb.pointer(0, 1, 5 + (step - 81) * 20, 400, 0);
    script_next();
  } else if (strcmp(script, "shot") == 0) {
    // a stable run: the frame at a declared moment on its own clock (INVAR_SHOT_MS, 1000 by default: the frames 1/60 s
    // apart from 0, the clock still while the app awaits the host, above), as web/host.js's shot_at and Android's
    // SHOT_AT; or at frame INVAR_SHOT_AT where a script says a frame. Never "once the app is at rest": that is settling by
    // another name (a moment is declared, or the page's own named event waited for by a drive). Not stable: at frame
    // INVAR_SHOT_AT (30)
    static int at;
    static double at_ms = -1;
    if (!at) at = invar_getenv("INVAR_SHOT_AT") ? atoi(invar_getenv("INVAR_SHOT_AT")) : settle ? -1 : 30;
    if (at_ms < 0) {
      const char *ms = invar_getenv("INVAR_SHOT_MS");
      char *end = NULL;
      at_ms = ms ? strtod(ms, &end) : 1000;
      if (ms && (end == ms || *end || at_ms < 0)) {
        fprintf(stderr, "SHOT FAIL: INVAR_SHOT_MS is a moment in ms on the run's clock, not \"%s\"\n", ms);
        exit(3);
      }
    }
    if (settle) {
      if (at > 0 ? step >= at : settle_clock >= at_ms) {
        fprintf(stderr, "SHOT %d %g\n", step, settle_clock);
        shot(invar_getenv("INVAR_SHOT_NAME") ?: "main");
        exit(0);
      }
    } else {
      if (step == at) shot(invar_getenv("INVAR_SHOT_NAME") ?: "main");
      if (step == at + 1) exit(0);
    }
    script_next();
  }
}

// Whether the window is full screen or on its way there: from as the system starts taking it there (WillEnter) till it
// starts bringing it back (WillExit), or it did not go (MBAppDelegate). What the app lays out by (its top row with the
// buttons or without: mb_host_window_inset; the window's corners), where the buttons are, follow it from the start of
// the system's move, so the move shows the window as it will be: told at the move's end, the app changed its layout
// once the window was back, a jump after it. Each window's own (MBWinSlot's fullScreenOn).

// The window's buttons in the app's top row (an inset window): 16 from its left, centred on its 44, as the host app's
// desktop app has them (Electron's trafficLightPosition {16, 15}), as far apart as the system has them. Put there by
// AppKit itself, each time it lays their title bar out (the window resized, its appearance set, in and out of full
// screen): the window's frame (NSThemeFrame) asks itself how high the bar is (_titlebarHeight), how far in from the
// left its buttons start (_minXTitlebarWidgetInset) and whether they are centred in it (_shouldCenterTrafficLights),
// and the window's is one of ours (MBWindow) that says 44 (taller where the app has them lower: buttonsDown), 16 and
// yes, as Chrome's has its buttons in its tab strip. Moved there after AppKit had put them in its own place, they were
// in that place for a frame each time: shaking as the window was resized, wrong as it came out of full screen. Not
// while the window is full screen or on its way there (fullScreenOn: the system's own bar there): AppKit's own
// answers. Where AppKit's frame has none of these, the buttons stay in AppKit's own place. Each frame asks of its own
// window (its slot): one window full screen leaves the others' buttons as they are.
static Class frame_base;

// The inset of the window being made, before its slot is (mb_host_run, win_open): -1 none being made.
static int making_inset = -1;

// Whether window `w`'s buttons are in the app's top row now, and how much lower than centred on the first 44 the app
// has them (mb_host_window_buttons_down): its top row that far under the window's top. The bar AppKit centres them in
// twice that taller.
static bool buttons_inset_of(NSWindow *w, double *down) {
  MBWinSlot *slot = slot_of_window(w);
  if (down) *down = slot ? slot.buttonsDown : 0;
  if (slot) return slot.inset && !slot.fullScreenOn;
  return making_inset > 0;
}

static double frame_bar_height(id self, SEL s) {
  double down = 0;
  return buttons_inset_of([(NSView *)self window], &down)
             ? 44 + 2 * down
             : ((double (*)(id, SEL))class_getMethodImplementation(frame_base, s))(self, s);
}

static double frame_buttons_left(id self, SEL s) {
  return buttons_inset_of([(NSView *)self window], NULL)
             ? 16
             : ((double (*)(id, SEL))class_getMethodImplementation(frame_base, s))(self, s);
}

static BOOL frame_buttons_centred(id self, SEL s) {
  return buttons_inset_of([(NSView *)self window], NULL) ||
         ((BOOL (*)(id, SEL))class_getMethodImplementation(frame_base, s))(self, s);
}

@interface NSWindow (MBFrameView)
+ (Class)frameViewClassForStyleMask:(NSWindowStyleMask)m;
@end

@interface MBWindow : NSWindow
@end
static id mac_key_up_monitor;
static __weak NSEvent *mac_last_handled_keyup;

static void mac_handle_key_up_event(NSEvent *e, NSWindow *fallbackWin) {
  if (!e || e.type != NSEventTypeKeyUp) return;
  if (e == mac_last_handled_keyup) return;
  mac_last_handled_keyup = e;
  mb_non_mod_keys_up(&mac_orphan_non_mod_keys, (uint32_t)e.keyCode);
  NSEventModifierFlags m = e.modifierFlags;
  int mods = ((m & NSEventModifierFlagShift) ? 1 : 0) | ((m & NSEventModifierFlagControl) ? 2 : 0) |
             ((m & NSEventModifierFlagOption) ? 4 : 0) | ((m & NSEventModifierFlagCommand) ? 8 : 0);
  int back = win_active;
  __block BOOL deliveredAny = NO;
  // Pair keyUp back to EVERY surface slot that recorded this keyDown / Space press
  // so switching firstResponder between two embedded surfaces in the same NSWindow
  // between keyDown and keyUp can never leave the originating surface stuck held.
  for_each_live_win_slot(^(NSNumber *k, MBWinSlot *slot) {
    mb_non_mod_keys_up(&slot->physNonModKeys, (uint32_t)e.keyCode);
    if (!slot.view) return;
    mac_phys_up(slot, e);
    if (win_slots[k] != slot || !slot.view) return;
    BOOL hasSpace = (e.keyCode == 49 && slot.spaceHeld);
    int32_t code = mac_held_take(slot, e.keyCode);
    if (!hasSpace && !code) return;
    deliveredAny = YES;
    win_use(slot.wid);
    if (hasSpace) {
      slot.spaceHeld = NO;
      mb_host_outside(MB_OUTSIDE_SPACE, 0, 0);
    }
    if (code && win_slots[k] == slot && slot.view) {
      win_use(slot.wid);
      mb_host_outside(MB_OUTSIDE_KEY_UP, code, mods);
    }
    win_use(back);
  });
  // (a Space let go of in a window that has closed: its slot gone with what it held, never the key window's in its
  // place)
  if (!deliveredAny && e.keyCode == 49 && !(e.window && win_of(e.window) < 0)) {
    NSWindow *w = e.window ?: fallbackWin ?: NSApp.keyWindow;
    MBWinSlot *slot = nil;
    if (w && [w.firstResponder isKindOfClass:MBView.class]) {
      MBView *fv = (MBView *)w.firstResponder;
      MBWinSlot *cand = win_slot_of(fv.wid);
      if (cand && cand.view == fv) slot = cand;
    }
    if (!slot) slot = slot_of_window(w);
    if (slot) {
      win_use(slot.wid);
      slot.spaceHeld = NO;
      mb_host_outside(MB_OUTSIDE_SPACE, 0, 0);
      win_use(back);
    }
  }
}

// AppKit's [NSApplication sendEvent:] swallows NSEventTypeKeyUp while Command is held before
// forwarding to NSWindow. A local NSEventMaskKeyUp monitor observes all key-ups (including ⌘+key).
static void mac_install_key_up_monitor(void) {
  if (mac_key_up_monitor) return;
  mac_key_up_monitor = [NSEvent addLocalMonitorForEventsMatchingMask:NSEventMaskKeyUp
                                                             handler:^NSEvent *(NSEvent *e) {
    mac_handle_key_up_event(e, nil);
    return e;
  }];
}

// Continue receiving touch samples while the cursor crosses titlebar or native subviews.
static BOOL mac_pinch_route_event(MBView *v, NSEvent *e) {
  if (!v.pinch.tracksPan) return NO;
  switch (e.type) {
    case NSEventTypeGesture:
      if ([e touchesMatchingPhase:NSTouchPhaseAny inView:nil].count == 0) return NO;
      if ([e touchesMatchingPhase:NSTouchPhaseCancelled inView:nil].count > 0)
        [v touchesCancelledWithEvent:e];
      else
        [v updatePinchTouches:e inView:nil];
      return YES;
    case NSEventTypeMagnify:
      [v magnifyWithEvent:e];
      return YES;
    case NSEventTypeMouseMoved:
    case NSEventTypeLeftMouseDown:
    case NSEventTypeRightMouseDown:
    case NSEventTypeOtherMouseDown:
    case NSEventTypeScrollWheel:
      return mac_pinch_pointer_event(v, e, view_wid(v));
    default: return NO;
  }
}

static void mac_pinch_install_embed_monitor(void) {
  static id monitor;
  if (monitor) return;
  NSEventMask mask = NSEventMaskGesture | NSEventMaskMagnify | NSEventMaskMouseMoved |
                     NSEventMaskLeftMouseDown | NSEventMaskRightMouseDown |
                     NSEventMaskOtherMouseDown | NSEventMaskScrollWheel;
  monitor = [NSEvent addLocalMonitorForEventsMatchingMask:mask handler:^NSEvent *(NSEvent *e) {
    NSWindow *window = e.window;
    if (!window || !pinch_cb) return e;
    MBView *claimed = nil;
    for (NSNumber *key in win_slots) {
      MBWinSlot *slot = win_slots[key];
      if (slot.embedded && slot.view.pinch.tracksPan && slot.view.window == window) {
        claimed = slot.view;
        break;
      }
    }
    return mac_pinch_route_event(claimed, e) ? nil : e;
  }];
}

#include "mac_page_keys.h"

static BOOL mb_window_send_event_pre(NSWindow *self, NSEvent *e) {
  if (pinch_cb && mac_pinch_route_event(slot_of_window(self).view, e)) return YES;
  // Release even if focus moved from the canvas to another responder while held; deduplicated against
  // mac_key_up_monitor via mac_last_handled_keyup so neither Space nor MB_OUTSIDE_KEY_UP double-fires.
  if (e.type == NSEventTypeKeyUp) {
    mac_handle_key_up_event(e, self);
  }
  NSEventType t = e.type;
  // (a person's own press on a page, noted there before anything has it: what a page says after it may be trusted
  // as following a person's gesture, `input_age_ms`)
  if ((t == NSEventTypeLeftMouseDown || t == NSEventTypeRightMouseDown || t == NSEventTypeOtherMouseDown ||
       t == NSEventTypeKeyDown) &&
      mb_views_count() > 0)
    mb_views_note_input(win_of(self), e);
  if (mac_page_key_first(self, e, YES)) return YES;
  if (t == NSEventTypeMouseMoved || t == NSEventTypeMouseEntered || t == NSEventTypeMouseExited ||
      t == NSEventTypeCursorUpdate || t == NSEventTypeLeftMouseDown || t == NSEventTypeRightMouseDown ||
      t == NSEventTypeOtherMouseDown) {
    int wid = win_of(self);
    MBView *v = wid >= 0 ? win_slot_of(wid).view : nil;
    if (v) {
      int back = win_active;
      win_use(wid);
      if (t == NSEventTypeMouseExited) {
        if (e.trackingArea && e.trackingArea.owner == v) mb_views_clear_hover(e);
        win_use(back);
        return NO;
      }
      NSPoint q = NSZeroPoint;
      BOOL on_canvas_or_page = NO;
      int through = 0;
      int in_page = 0;
      BOOL on_canvas = mac_point_on_canvas(v, e.locationInWindow, &q, &on_canvas_or_page, &through, &in_page);
      win_use(wid);
      if (t == NSEventTypeLeftMouseDown || t == NSEventTypeRightMouseDown || t == NSEventTypeOtherMouseDown) {
        win_use(back);
        if (!on_canvas) mac_canvas_leave(v, wid, YES);
        return NO;
      }
      if (t == NSEventTypeMouseMoved) {
        if (mac_pointer_lock_held_by(wid)) {
          win_use(back);
          return NO;
        }
        if (!on_canvas_or_page) {
          mb_views_clear_hover(e);
          win_use(back);
          mac_canvas_leave(v, wid, NO);
          return NO;
        }
        if (!on_canvas) {
          win_use(back);
          mac_canvas_leave(v, wid, NO);
          win_use(wid);
          mb_views_sync_hover(q.x, q.y, e);
          win_use(back);
          return NO;
        }
        mb_views_sync_hover(q.x, q.y, e);
        if (in_page || self.firstResponder != v) {
          win_use(back);
          [v mouseMoved:e];
          return YES;
        }
      } else {
        NSTrackingArea *ta = e.trackingArea;
        if (ta && mb_views_page_tracking(ta)) {
          if (!on_canvas_or_page) {
            mb_views_clear_hover(e);
            win_use(back);
            mac_canvas_leave(v, wid, NO);
            return YES;
          }
          if (!through) {
            mb_views_sync_hover(q.x, q.y, e);
            win_use(back);
            return YES;
          }
          if (t == NSEventTypeMouseEntered) {
            win_use(back);
            mac_canvas_leave(v, wid, NO);
            win_use(wid);
            mb_views_sync_hover(q.x, q.y, e);
          }
        }
      }
      win_use(back);
    }
  }
  return NO;
}
@implementation MBWindow
- (BOOL)canBecomeKeyWindow { return self.styleMask == NSWindowStyleMaskBorderless || [super canBecomeKeyWindow]; }
- (BOOL)canBecomeMainWindow { return self.styleMask == NSWindowStyleMaskBorderless || [super canBecomeMainWindow]; }
- (void)sendEvent:(NSEvent *)e {
  if (mb_window_send_event_pre(self, e)) return;
  [super sendEvent:e];
}
- (BOOL)performKeyEquivalent:(NSEvent *)e { return mac_page_key_first(self, e, NO) || [super performKeyEquivalent:e]; }
// The first window minimized (its button, Cmd+M, a double click on its title bar, the app's own) goes to the tray icon
// instead while the app hides to it (mac_minimize_to_tray): no Genie into the Dock first, the window gone after.
- (void)miniaturize:(id)sender {
  int wid = win_of(self);
  if (wid == 0 && primary_save_timer) mac_primary_flush(win_slot_of(0));
  mac_pinch_cancel_view(win_slot_of(wid).view, wid);
  mac_pointer_lock_release_window(wid, self);
  if (mac_minimize_to_tray(self)) return;
  [super miniaturize:sender];
}
// A scripted run's window keeps the size it was given (INVAR_WIN) on a screen shorter than it (a virtual machine's):
// AppKit would shrink it to the screen, and the run's page would not be the one its test replays (a 390×844 phone's).
// Borderless overlay windows also keep exact caller-specified coordinates (e.g. `screen_work_area()`).
- (NSRect)constrainFrameRect:(NSRect)r toScreen:(NSScreen *)s {
  if (self.styleMask == NSWindowStyleMaskBorderless) return r;
  if (invar_getenv("INVAR_WIN") && (invar_getenv("INVAR_SCRIPT") || invar_getenv("INVAR_DRIVE") || invar_getenv("INVAR_DRIVE_B64")))
    return r;
  return [super constrainFrameRect:r toScreen:s];
}
+ (Class)frameViewClassForStyleMask:(NSWindowStyleMask)m {
  Class base = [super frameViewClassForStyleMask:m];
  static Class ours;
  // (made once a window of the run is inset; a window that is not answers as AppKit's own frame: buttons_inset_of)
  if (!ours && !setup_inset && making_inset <= 0) return base;
  if (!ours) {
    SEL h = NSSelectorFromString(@"_titlebarHeight"), x = NSSelectorFromString(@"_minXTitlebarWidgetInset"),
        c = NSSelectorFromString(@"_shouldCenterTrafficLights");
    if (![base instancesRespondToSelector:h] || ![base instancesRespondToSelector:x] ||
        ![base instancesRespondToSelector:c])
      return base;
    ours = objc_allocateClassPair(base, "MBWindowFrame", 0);
    class_addMethod(ours, h, (IMP)frame_bar_height, "d@:");
    class_addMethod(ours, x, (IMP)frame_buttons_left, "d@:");
    class_addMethod(ours, c, (IMP)frame_buttons_centred, "B@:");
    objc_registerClassPair(ours);
    frame_base = base;
  }
  return base == frame_base ? ours : base;
}
@end

// Borderless non-activating floating panel (`window_open_id` with `"panel": true`):
// can become key for text/keyboard input without stealing activation or switching Spaces.
@interface MBPanel : NSPanel
@end
@implementation MBPanel
- (BOOL)canBecomeKeyWindow { return YES; }
- (BOOL)canBecomeMainWindow { return NO; }
- (void)sendEvent:(NSEvent *)e {
  if (mb_window_send_event_pre(self, e)) return;
  [super sendEvent:e];
}
- (BOOL)performKeyEquivalent:(NSEvent *)e { return mac_page_key_first(self, e, NO) || [super performKeyEquivalent:e]; }
- (NSRect)constrainFrameRect:(NSRect)r toScreen:(NSScreen *)s {
  (void)s;
  return r;
}
@end

// Framework fullscreen overlay panel (`window_open_id` with `"overlay": true`):
// non-activating, click-through, invisible to accessibility, shares recipe with `apple_backdrop_warp.h`.
@interface MBOverlayPanel : NSPanel
@end
@implementation MBOverlayPanel
- (BOOL)canBecomeKeyWindow { return NO; }
- (BOOL)canBecomeMainWindow { return NO; }
- (BOOL)isAccessibilityElement { return NO; }
- (NSArray *)accessibilityChildren { return @[]; }
- (NSRect)constrainFrameRect:(NSRect)r toScreen:(NSScreen *)s {
  (void)s;
  return r;
}
@end

// Unified top-left logical screen coordinates <-> Cocoa bottom-left screen coordinates.
// Always anchored to NSScreen.screens[0] (the primary display with Cocoa origin (0, 0))
// so multi-monitor coordinates stay continuous across displays.
static double primary_screen_height(void) {
  NSScreen *first = NSScreen.screens.firstObject ?: NSScreen.mainScreen;
  return first ? first.frame.size.height : 0.0;
}
static NSRect top_left_to_cocoa(double x, double y, double w, double h) {
  double h0 = primary_screen_height();
  return NSMakeRect(x, h0 - (y + h), w, h);
}
static NSRect cocoa_to_top_left(NSRect r) {
  double h0 = primary_screen_height();
  return NSMakeRect(r.origin.x, h0 - (r.origin.y + r.size.height), r.size.width, r.size.height);
}

// The window full screen or going there (on), or a window or on its way back: the app drawn again for it, its title
// bar laid out again for it (its height, where its buttons are: MBWindow) as AppKit lays it out itself
// (_tileTitlebarAndRedisplay:; a layout asked for, of the frame or of the bar, does not). Else where the system did
// not take the window there after all, the bar stayed as it was laid out for full screen.
static void full_screen_going(NSWindow *w, bool on) {
  MBWinSlot *slot = slot_of_window(w);
  slot.fullScreenOn = on;
  slot.cachedWindowCornerValid = NO;
  NSView *frame = w.contentView.superview;
  SEL tile = NSSelectorFromString(@"_tileTitlebarAndRedisplay:");
  if ([frame respondsToSelector:tile]) ((void (*)(id, SEL, BOOL))objc_msgSend)(frame, tile, YES);
  [(slot ? slot.view : the_view) requestFrame];
}

// The window put in place's slot (win_use), nil before the run's first window is made.
static MBWinSlot *slot_now(void) { return win_slot_of(win_active); }

// ---------------------------------------------------------------------------
// The host API the app calls

// The window as the app wants it, asked before `run` (@hostapi.window_setup).
void mb_host_window_setup(double min_w, double min_h, double w, double h, int32_t inset) {
  setup_min_w = min_w;
  setup_min_h = min_h;
  setup_w = w;
  setup_h = h;
  setup_inset = inset;
}

static int mac_apply_backdrop(int wid, int kind) {
  if (kind < 0 || kind > 5) return 0;
  MBWinSlot *slot = win_slot_of(wid);
  if (!slot || !slot.win || !slot.box || !slot.view || slot.overlay) return 0;
  // (a transparent window takes none, but a rounded one: the material cut to its corners as its ground is)
  if (slot.clearWindow && !mac_slot_rounded(slot)) return kind == 0 ? 1 : 0;
  if (kind == 0) {
    if (slot.backdropView) {
      [slot.backdropView removeFromSuperview];
      slot.backdropView = nil;
    }
    if (slot.backdrop != 0) {
      slot.backdrop = 0;
      // (a transparent window stays so)
      mb_render_set_clear(wid, slot.clearWindow ? 1 : 0);
      if (mac_slot_rounded(slot)) {
        mac_apply_slot_round(slot);
      } else {
        slot.win.backgroundColor = slot.savedBgColor ?: NSColor.windowBackgroundColor;
        slot.savedBgColor = nil;
        slot.win.opaque = YES;
      }
      if (wid == 0) set_ground();
      int prev = win_active;
      win_use(wid);
      mb_host_request_frame();
      win_use(prev);
    }
    return 1;
  }
  NSVisualEffectMaterial mat =
      (kind == 4 || kind == 5) ? NSVisualEffectMaterialSidebar : NSVisualEffectMaterialUnderWindowBackground;
  if (!slot.backdropView) {
    if (!slot.savedBgColor) slot.savedBgColor = slot.win.backgroundColor ?: NSColor.windowBackgroundColor;
    NSVisualEffectView *vev = [[NSVisualEffectView alloc] initWithFrame:slot.box.bounds];
    vev.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
    vev.blendingMode = NSVisualEffectBlendingModeBehindWindow;
    vev.state = NSVisualEffectStateFollowsWindowActiveState;
    // (a clipped backdrop rect already shown supersedes the whole-window material: start hidden so it never flashes)
    vev.hidden = (slot.backdropRectView != nil);
    [slot.box addSubview:vev positioned:NSWindowBelow relativeTo:nil];
    slot.backdropView = vev;
  }
  slot.backdropView.material = mat;
  slot.backdrop = kind;
  mac_apply_slot_round(slot);
  mb_render_set_clear(wid, 1);
  slot.box.layer.backgroundColor = NULL;
  slot.win.opaque = NO;
  slot.win.backgroundColor = NSColor.clearColor;
  int prev = win_active;
  win_use(wid);
  mb_host_request_frame();
  win_use(prev);
  return 1;
}

@interface MBBackdropRectEffectView : NSVisualEffectView
@end
@implementation MBBackdropRectEffectView
- (NSView *)hitTest:(NSPoint)point {
  (void)point;
  return nil;
}
@end

static Class mac_backdrop_glass_class(void) {
  return mb_mac_glass_effect_class();
}

static NSImage *mac_backdrop_rect_mask_image(CGFloat radius) {
  if (radius <= 0.0) return nil;
  CGFloat side = radius * 2.0 + 1.0;
  NSSize sz = NSMakeSize(side, side);
  NSImage *img = [NSImage imageWithSize:sz flipped:NO drawingHandler:^BOOL(NSRect dstRect) {
    [NSColor.blackColor setFill];
    [[NSBezierPath bezierPathWithRoundedRect:dstRect xRadius:radius yRadius:radius] fill];
    return YES;
  }];
  img.capInsets = NSEdgeInsetsMake(radius, radius, radius, radius);
  img.resizingMode = NSImageResizingModeStretch;
  return img;
}

static NSAppearance *mac_backdrop_rect_appearance_for(int code) {
  if (code == 0) return [NSAppearance appearanceNamed:NSAppearanceNameAqua];
  if (code == 1) return [NSAppearance appearanceNamed:NSAppearanceNameDarkAqua];
  return nil;
}

static BOOL mac_backdrop_rect_slot_eligible(MBWinSlot *slot) {
  return slot && slot.box && slot.view && slot.clearWindow && !slot.overlay && !slot.closing;
}

static void mac_backdrop_rect_clear_slot(MBWinSlot *slot) {
  if (!slot) return;
  if (slot.backdropRectView) {
    [slot.backdropRectView removeFromSuperview];
    slot.backdropRectView = nil;
  }
  slot.backdropRectIsGlass = NO;
  slot.backdropRectHasFrame = NO;
  slot.backdropRectFrame = NSZeroRect;
  slot.backdropRectRadius = 0.0;
  slot.backdropRectMaskRadius = -1.0;
}

static void mac_backdrop_rect_reset_slot(MBWinSlot *slot) {
  if (!slot) return;
  mac_backdrop_rect_clear_slot(slot);
  if (slot.backdropView) slot.backdropView.hidden = NO;
  slot.backdropRectOn = NO;
  slot.backdropRectX = 0.0;
  slot.backdropRectY = 0.0;
  slot.backdropRectW = 0.0;
  slot.backdropRectH = 0.0;
  slot.backdropRectWantRadius = 0.0;
  slot.backdropRectOpacity = 1.0;
  slot.backdropRectAppearance = -1;
  slot.backdropRectAppliedOpacity = 1.0;
  slot.backdropRectAppliedAppearance = -1;
}

static double mac_backdrop_rect_slot_zoom(MBWinSlot *slot) {
  double z = (slot && slot.wid == win_active) ? window_content_zoom : (slot ? slot.zoom : 1.0);
  return (isfinite(z) && z > 0.0) ? z : 1.0;
}

static BOOL mac_backdrop_rect_compute(MBWinSlot *slot, double x, double y, double w, double h, double radius,
                                      NSRect *outFrame, double *outRadius) {
  if (!slot || !slot.box) return NO;
  double z = mac_backdrop_rect_slot_zoom(slot);
  double vx = x * z;
  double vy_top = y * z;
  double vw = w * z;
  double vh = h * z;
  if (!isfinite(vx) || !isfinite(vy_top) || !isfinite(vw) || !isfinite(vh) || !(vw > 0.0 && vh > 0.0)) return NO;
  if (!isfinite(vx + vw) || !isfinite(vy_top + vh)) return NO;
  double boxH = slot.box.bounds.size.height;
  double vy = slot.box.isFlipped ? vy_top : (boxH - vy_top - vh);
  if (!isfinite(vy) || !isfinite(vy + vh)) return NO;
  double r_norm = (isfinite(radius) && radius > 0.0) ? radius : 0.0;
  double max_r = fmin(vw, vh) * 0.5;
  double vr = r_norm * z;
  if (!isfinite(vr) || vr > max_r) vr = max_r;
  if (outFrame) *outFrame = NSMakeRect((CGFloat)vx, (CGFloat)vy, (CGFloat)vw, (CGFloat)vh);
  if (outRadius) *outRadius = vr;
  return YES;
}

// Whether what the window shows of its backdrop rect differs from what it wants: what the next frame presented for it
// takes with its drawable (mac_backdrop_rect_apply). Worked out from the two, nothing kept beside them.
static BOOL mac_backdrop_rect_owed(MBWinSlot *slot) {
  if (!slot) return NO;
  if (!slot.backdropRectOn || !mac_backdrop_rect_slot_eligible(slot)) {
    return slot.backdropRectView != nil || (slot.backdropView != nil && slot.backdropView.hidden);
  }
  NSRect frame;
  double vr = 0.0;
  if (!mac_backdrop_rect_compute(slot, slot.backdropRectX, slot.backdropRectY, slot.backdropRectW, slot.backdropRectH,
                                 slot.backdropRectWantRadius, &frame, &vr)) {
    return NO;
  }
  return !slot.backdropRectView || !slot.backdropRectHasFrame || !NSEqualRects(slot.backdropRectFrame, frame) ||
         slot.backdropRectRadius != vr || slot.backdropRectAppliedOpacity != slot.backdropRectOpacity ||
         slot.backdropRectAppliedAppearance != slot.backdropRectAppearance ||
         (slot.backdropView != nil && !slot.backdropView.hidden);
}

static void mac_backdrop_rect_apply(MBWinSlot *slot) {
  if (!slot) return;
  if (!slot.backdropRectOn || !mac_backdrop_rect_slot_eligible(slot)) {
    if (slot.backdropRectView != nil || (slot.backdropView != nil && slot.backdropView.hidden)) {
      [CATransaction begin];
      [CATransaction setDisableActions:YES];
      mac_backdrop_rect_clear_slot(slot);
      if (slot.backdropView) slot.backdropView.hidden = NO;
      [CATransaction commit];
    }
    return;
  }
  NSRect frame;
  double vr = 0.0;
  if (!mac_backdrop_rect_compute(slot, slot.backdropRectX, slot.backdropRectY, slot.backdropRectW, slot.backdropRectH,
                                 slot.backdropRectWantRadius, &frame, &vr)) {
    return;
  }
  [CATransaction begin];
  [CATransaction setDisableActions:YES];
  BOOL created = (slot.backdropRectView == nil);
  if (created) {
    Class glassCls = mac_backdrop_glass_class();
    NSView *v = nil;
    BOOL isGlass = NO;
    if (glassCls) {
      v = [[glassCls alloc] initWithFrame:frame];
      if ([v respondsToSelector:NSSelectorFromString(@"setStyle:")]) [v setValue:@(0) forKey:@"style"];
      isGlass = YES;
    } else {
      MBBackdropRectEffectView *vev = [[MBBackdropRectEffectView alloc] initWithFrame:frame];
      vev.blendingMode = NSVisualEffectBlendingModeBehindWindow;
      vev.material = NSVisualEffectMaterialMenu;
      vev.state = NSVisualEffectStateActive;
      v = vev;
    }
    v.autoresizingMask = NSViewNotSizable;
    v.alphaValue = (CGFloat)slot.backdropRectOpacity;
    v.appearance = mac_backdrop_rect_appearance_for(slot.backdropRectAppearance);
    [slot.box addSubview:v positioned:NSWindowBelow relativeTo:nil];
    slot.backdropRectView = v;
    slot.backdropRectIsGlass = isGlass;
    slot.backdropRectMaskRadius = -1.0;
  } else {
    if (!slot.backdropRectHasFrame || !NSEqualRects(slot.backdropRectFrame, frame)) {
      slot.backdropRectView.frame = frame;
    }
    if (slot.backdropRectAppliedOpacity != slot.backdropRectOpacity) {
      slot.backdropRectView.alphaValue = (CGFloat)slot.backdropRectOpacity;
    }
    if (slot.backdropRectAppliedAppearance != slot.backdropRectAppearance) {
      slot.backdropRectView.appearance = mac_backdrop_rect_appearance_for(slot.backdropRectAppearance);
    }
  }
  if (slot.backdropRectIsGlass) {
    if (created || slot.backdropRectRadius != vr) {
      if ([slot.backdropRectView respondsToSelector:NSSelectorFromString(@"setCornerRadius:")]) {
        [slot.backdropRectView setValue:@(vr) forKey:@"cornerRadius"];
      }
    }
  } else {
    if (slot.backdropRectMaskRadius != vr) {
      ((NSVisualEffectView *)slot.backdropRectView).maskImage = mac_backdrop_rect_mask_image((CGFloat)vr);
      slot.backdropRectMaskRadius = vr;
    }
  }
  if (slot.backdropView && !slot.backdropView.hidden) slot.backdropView.hidden = YES;
  slot.backdropRectHasFrame = YES;
  slot.backdropRectFrame = frame;
  slot.backdropRectRadius = vr;
  slot.backdropRectAppliedOpacity = slot.backdropRectOpacity;
  slot.backdropRectAppliedAppearance = slot.backdropRectAppearance;
  [CATransaction commit];
}

// The sole place the host requests a frame for backdrop rect material: called only when a setter leaves an update
// owed and this window's own present is not still ahead in the current frame (outside a frame, inside another
// window's frame, or after this frame has already presented). Nowhere else does the host schedule frames for material:
// a frame that does not present leaves the update owed to the next frame that presents, just as canvas work is, so
// whatever brings the next canvas frame back (becoming visible, renderer retry, or the app's next change) brings the
// material with it. Apps that drive their own frame callback must present after updating the rect.
static void mac_backdrop_rect_request_frame(MBWinSlot *slot) {
  if (!slot || !slot.view) return;
  if (!(frame_view && frame_view == slot.view && !frame_presented)) [slot.view requestFrame];
}

int32_t mb_host_window_backdrop_supported(void) { return 1; }
int32_t mb_host_set_window_backdrop_rect(double x, double y, double w, double h, double radius) {
  if (!isfinite(x) || !isfinite(y) || !isfinite(w) || !isfinite(h)) return 0;
  MBWinSlot *slot = slot_now();
  if (!(w > 0.0 && h > 0.0)) {
    if (slot) {
      slot.backdropRectOn = NO;
      slot.backdropRectX = 0.0;
      slot.backdropRectY = 0.0;
      slot.backdropRectW = 0.0;
      slot.backdropRectH = 0.0;
      slot.backdropRectWantRadius = 0.0;
      if (mac_backdrop_rect_owed(slot)) mac_backdrop_rect_request_frame(slot);
    }
    return 1;
  }
  if (!mac_backdrop_rect_slot_eligible(slot)) return 0;
  double norm_r = (isfinite(radius) && radius > 0.0) ? radius : 0.0;
  if (!mac_backdrop_rect_compute(slot, x, y, w, h, norm_r, NULL, NULL)) return 0;
  slot.backdropRectOn = YES;
  slot.backdropRectX = x;
  slot.backdropRectY = y;
  slot.backdropRectW = w;
  slot.backdropRectH = h;
  slot.backdropRectWantRadius = norm_r;
  if (mac_backdrop_rect_owed(slot)) mac_backdrop_rect_request_frame(slot);
  return 1;
}

int32_t mb_host_set_window_backdrop_appearance(int32_t code) {
  if (code < -1 || code > 1) return 0;
  MBWinSlot *slot = slot_now();
  if (!mac_backdrop_rect_slot_eligible(slot)) return 0;
  if (slot.backdropRectAppearance != code) {
    slot.backdropRectAppearance = code;
    if (mac_backdrop_rect_owed(slot)) mac_backdrop_rect_request_frame(slot);
  }
  return 1;
}

int32_t mb_host_set_window_backdrop_opacity(double opacity) {
  if (!isfinite(opacity)) return 0;
  if (opacity < 0.0) opacity = 0.0;
  else if (opacity > 1.0) opacity = 1.0;
  MBWinSlot *slot = slot_now();
  if (!mac_backdrop_rect_slot_eligible(slot)) return 0;
  if (slot.backdropRectOpacity != opacity) {
    slot.backdropRectOpacity = opacity;
    if (mac_backdrop_rect_owed(slot)) mac_backdrop_rect_request_frame(slot);
  }
  return 1;
}

int32_t mb_host_set_window_backdrop(int32_t kind) {
  if (kind < 0 || kind > 5) return 0;
  if (!win_slots || !win_slot_of(win_active)) {
    setup_backdrop = kind;
    return 1;
  }
  return mac_apply_backdrop(win_active, kind);
}

// The window held out of sight as it opens (@hostapi.window_hold): put on the screen as the others are, so that its
// display link ticks and the app draws into it, but see-through and taking no clicks till the app shows it
// (mb_host_window_show): it comes up with the app's page drawn, not with its ground for the page's first moments.
// Asked in a frame, it is shown as that frame ends (drawFrame: window_shown_now), the frame on it.
static BOOL window_held, window_shown, window_to_show;
static int window_center_pending = 0;
static int window_hidden = 0;
static int dock_visible_pending = -1;
static BOOL host_run_started = NO;
static int looked_at_env_cached = 0;
static BOOL looked_at_env_ready = NO;
static NSMutableDictionary<NSString *, NSNumber *> *mac_auto_perm_cache;
static NSMutableDictionary<NSString *, NSNumber *> *mac_auto_perm_ts;
static NSMutableSet<NSString *> *mac_auto_perm_inflight;
typedef int32_t (*mb_window_close_fn)(int32_t wid);
static mb_window_close_fn window_close_cb = NULL;
typedef int32_t (*mb_before_quit_fn)(void);
static mb_before_quit_fn before_quit_cb = NULL;
static BOOL mac_quit_deferred = NO;
static BOOL mac_quit_replied = NO;
static BOOL mac_in_before_quit = NO;
static BOOL mac_terminated = NO;
static uint64_t mac_before_quit_timeout_ms = 30000;
static NSTimer *mac_quit_fallback_timer = nil;
static int dark_pending = -1;

void mb_host_window_hold(void) { window_held = YES; }

void mb_host_window_center(void) {
  NSWindow *w = win_slot_of(0).win ?: the_view.window;
  if (w) {
    if (primary_preserve_unmoved) {
      BOOL was_restoring = primary_restoring;
      primary_restoring = YES;
      [w center];
      primary_fallback_frame = w.frame;
      if (!NSEqualRects(w.frame, primary_zoomed_rect)) {
        primary_zoom_restore_normal = NO;
        primary_normal_display_id = 0;
      }
      mac_primary_clear_relocation();
      primary_restoring = was_restoring;
    } else {
      [w center];
    }
  } else {
    window_center_pending = 1;
  }
}

static void mac_apply_slot_mouse_passthrough(MBWinSlot *slot, NSPoint screenPt);
static void mac_hit_rects_sync_monitors(void);
static void mac_hit_rects_clear_drag_and_refresh(void);

void mb_host_window_hide(void) {
  NSWindow *w = win_slot_of(0).win ?: the_view.window;
  MBWinSlot *slot0 = win_slot_of(0);
  if (w && !window_hidden) mac_primary_flush(slot0);
  window_hidden = 1;
  if (main_starting) {
    window_to_show = NO;
    main_presented = NO;
  }
  if (slot0) {
    mb_non_mod_keys_clear(&slot0->physNonModKeys);
    slot0.hitDragActive = NO;
    slot0.hitPassiveHovered = NO;
  }
  mb_non_mod_keys_clear(&mac_orphan_non_mod_keys);
  // (its pages' sound and hover let go of now: a window hidden before it shows, or already covered, says no change of
  // occlusion)
  mb_views_set_window_visible(0, 0);
  if (w) {
    hide_window_safely(w, slot0, NO);
  } else {
    window_seen = 0;
  }
  mac_hit_rects_sync_monitors();
}

void mb_host_window_show(void) {
  if (main_starting) {
    MBWinSlot *slot = win_slot_of(0);
    if (window_hidden) {
      window_hidden = 0;
      cancel_pending_hide(slot);
      mac_tray_promote();
      [slot.win orderFront:nil];
    }
    window_to_show = YES;
    request_held_frame(slot.view);
    return;
  }
  if (window_held && !window_shown && !window_hidden) {
    window_to_show = YES;
    return;
  }
  int was_hidden = window_hidden;
  window_hidden = 0;
  cancel_pending_hide(win_slot_of(0));
  NSWindow *w = win_slot_of(0).win ?: the_view.window;
  if (w && (was_hidden || !w.isVisible || w.isMiniaturized)) {
    BOOL revealed_held = (window_held && !window_shown);
    if (revealed_held) {
      window_shown = YES;
      window_to_show = NO;
      MBWinSlot *slot0 = win_slot_of(0);
      if (slot0) mac_apply_slot_mouse_passthrough(slot0, [NSEvent mouseLocation]);
      else w.ignoresMouseEvents = NO;
      w.alphaValue = 1;
    }
    bring_back();
    MBWinSlot *slot0 = win_slot_of(0);
    mac_primary_sync_baseline_on_reveal(slot0);
    if (revealed_held) mac_primary_capture_initial_normal(slot0);
    if (slot0 && slot0->hitRects.active) mac_apply_slot_mouse_passthrough(slot0, [NSEvent mouseLocation]);
    mac_hit_rects_sync_monitors();
  }
}

void mb_host_set_window_close(mb_window_close_fn f) { window_close_cb = f; }
void mb_host_set_before_quit(mb_before_quit_fn f) { before_quit_cb = f; }

static NSWindowLevel mac_ns_level(int lvl) {
  switch (lvl) {
    case 1: return NSFloatingWindowLevel;
    case 2: return NSMainMenuWindowLevel;
    case 3: return NSStatusWindowLevel;
    default: return NSNormalWindowLevel;
  }
}

static int parse_window_level(id v, int fallback) {
  if ([v isKindOfClass:NSString.class]) {
    NSString *s = [(NSString *)v lowercaseString];
    if ([s isEqualToString:@"normal"]) return 0;
    if ([s isEqualToString:@"floating"]) return 1;
    if ([s isEqualToString:@"main_menu"] || [s isEqualToString:@"mainmenu"]) return 2;
    if ([s isEqualToString:@"status"]) return 3;
    return fallback;
  }
  if ([v isKindOfClass:NSNumber.class]) {
    int n = [(NSNumber *)v intValue];
    if (n >= 0 && n <= 3) return n;
  }
  return fallback;
}

static void mac_apply_slot_level(MBWinSlot *slot) {
  if (!slot || !slot.win || slot.embedded || slot.overlay) return;
  int eff = (slot.stepDownOnResign && !MB_APP_IS_ACTIVE()) ? 0 : slot.desiredLevel;
  slot.win.level = mac_ns_level(eff);
}

static void sync_resign_levels(BOOL active) {
  for_each_live_win_slot(^(NSNumber *k, MBWinSlot *slot) {
    (void)k;
    if (!slot.win || slot.embedded || !slot.stepDownOnResign) return;
    slot.win.level = mac_ns_level(active ? slot.desiredLevel : 0);
  });
  if (!active) mac_hit_rects_clear_drag_and_refresh();
}

static void mac_ensure_resign_observers(void) {
  static BOOL installed = NO;
  if (installed) return;
  installed = YES;
  for (NSNotificationName name in @[ NSApplicationDidBecomeActiveNotification, NSApplicationDidResignActiveNotification ]) {
    [[NSNotificationCenter defaultCenter] addObserverForName:name
                                                      object:nil
                                                       queue:nil
                                                  usingBlock:^(NSNotification *n) {
                                                    sync_resign_levels([n.name isEqualToString:NSApplicationDidBecomeActiveNotification]);
                                                  }];
  }
}

void mb_host_window_set_frame(int32_t wid, double x, double y, double w, double h) {
  if (!isfinite(x) || !isfinite(y) || !isfinite(w) || !isfinite(h) || w <= 0 || h <= 0) return;
  MBWinSlot *slot = win_slot_of(wid);
  if (!slot || !slot.win || slot.overlay) return;
  if (wid == 0 && primary_preserve_unmoved) {
    BOOL was_restoring = primary_restoring;
    primary_restoring = YES;
    [slot.win setFrame:top_left_to_cocoa(x, y, w, h) display:YES];
    primary_fallback_frame = slot.win.frame;
    if (!NSEqualRects(slot.win.frame, primary_zoomed_rect)) {
      primary_zoom_restore_normal = NO;
      primary_normal_display_id = 0;
    }
    mac_primary_clear_relocation();
    primary_restoring = was_restoring;
  } else {
    [slot.win setFrame:top_left_to_cocoa(x, y, w, h) display:YES];
  }
  if (!slot.embedded && slot->hitRects.active) mac_apply_slot_mouse_passthrough(slot, [NSEvent mouseLocation]);
  [slot.view requestFrame];
}

static NSScreen *mac_screen_for_wid(int32_t wid) {
  MBWinSlot *slot = win_slot_of(wid);
  if (wid > 0 && (!slot || !slot.win)) return nil;
  if (slot && slot.win && slot.win.screen) return slot.win.screen;
  if (wid == 0 && the_view && the_view.window && the_view.window.screen) return the_view.window.screen;
  return NSScreen.mainScreen ?: NSScreen.screens.firstObject;
}

static NSScreen *mac_screen_at_point(NSPoint loc, NSArray<NSScreen *> *screens) {
  if (screens.count == 0) return nil;
  NSUInteger n = screens.count;
  double stack_rects[16 * 4];
  double *rects = n <= 16 ? stack_rects : (double *)malloc(n * 4 * sizeof(double));
  if (!rects) return screens.firstObject;
  for (NSUInteger i = 0; i < n; i++) {
    NSRect f = screens[i].frame;
    rects[i * 4 + 0] = f.origin.x;
    rects[i * 4 + 1] = f.origin.y;
    rects[i * 4 + 2] = f.size.width;
    rects[i * 4 + 3] = f.size.height;
  }
  int idx = mb_screen_index_for_point(loc.x, loc.y, rects, (int)n, 1);
  if (rects != stack_rects) free(rects);
  if (idx >= 0 && (NSUInteger)idx < n) return screens[(NSUInteger)idx];
  return screens.firstObject;
}

static NSScreen *mac_screen_at_cursor(void) {
  NSScreen *scr = mac_screen_at_point(NSEvent.mouseLocation, NSScreen.screens);
  return scr ?: (NSScreen.mainScreen ?: NSScreen.screens.firstObject);
}

static int32_t mac_screen_rect_for_screen(NSScreen *scr, BOOL visible_only, double *out4) {
  if (!scr || !out4) return 0;
  NSRect r = cocoa_to_top_left(visible_only ? scr.visibleFrame : scr.frame);
  out4[0] = r.origin.x;
  out4[1] = r.origin.y;
  out4[2] = r.size.width;
  out4[3] = r.size.height;
  return 1;
}

static int32_t mac_screen_rect_for_wid(int32_t wid, BOOL visible_only, double *out4) {
  if (wid < 0 || !out4) return 0;
  return mac_screen_rect_for_screen(mac_screen_for_wid(wid), visible_only, out4);
}

int32_t mb_host_screen_work_area(int32_t wid, double *out4) {
  return mac_screen_rect_for_wid(wid, YES, out4);
}

int32_t mb_host_screen_full_bounds(int32_t wid, double *out4) {
  return mac_screen_rect_for_wid(wid, NO, out4);
}

int32_t mb_host_screen_work_area_at_cursor(double *out4) {
  return mac_screen_rect_for_screen(mac_screen_at_cursor(), YES, out4);
}

int32_t mb_host_screen_full_bounds_at_cursor(double *out4) {
  return mac_screen_rect_for_screen(mac_screen_at_cursor(), NO, out4);
}

void mb_host_window_set_level(int32_t wid, int32_t level) {
  if (wid < 0 || level < 0 || level > 3 || !win_slots) return;
  MBWinSlot *slot = win_slot_of(wid);
  if (!slot || !slot.win || slot.embedded || slot.overlay) return;
  slot.desiredLevel = level;
  mac_apply_slot_level(slot);
}

static id mac_hit_global_monitor = nil;
static id mac_hit_local_monitor = nil;

static BOOL mac_slot_held_hidden(MBWinSlot *slot) {
  if (!slot) return YES;
  return (slot.view && slot.view.held) || (slot.wid == 0 && window_held && !window_shown);
}

static void mac_apply_slot_mouse_passthrough_event(
    MBWinSlot *slot, NSPoint screenPt, NSEvent *srcEvent, BOOL forwardPassive, BOOL fromLocal) {
  if (!slot || !slot.win || slot.embedded) return;
  if (slot.overlay) {
    slot.win.ignoresMouseEvents = YES;
    return;
  }
  if (mac_slot_held_hidden(slot)) {
    slot.hitPassiveHovered = NO;
    slot.win.ignoresMouseEvents = YES;
    return;
  }
  int inside = 0;
  NSPoint viewPt = NSZeroPoint;
  BOOL haveViewPt = NO;
  if (slot->hitRects.active && !slot.ignoresMouseEvents) {
    NSPoint winPt = [slot.win convertPointFromScreen:screenPt];
    viewPt = slot.view ? [slot.view convertPoint:winPt fromView:nil] : winPt;
    haveViewPt = YES;
    if (!slot.hitDragActive) {
      inside = mb_hit_rects_contains(&slot->hitRects, viewPt.x, viewPt.y);
    }
  }
  int eff = mb_hit_rects_effective_ignores(
      slot.ignoresMouseEvents ? 1 : 0, slot->hitRects.active, inside, slot.hitDragActive ? 1 : 0);
  BOOL want = eff ? YES : NO;
  if (slot.win.ignoresMouseEvents != want) slot.win.ignoresMouseEvents = want;
  if (forwardPassive && slot->hitRects.active && !slot.ignoresMouseEvents && haveViewPt &&
      slot.view && slot.win.isVisible && !slot.win.isMiniaturized) {
    if (want) {
      if (NSPointInRect(viewPt, slot.view.bounds)) {
        slot.hitPassiveHovered = YES;
        mouse(slot.wid, 1, viewPt, srcEvent);
      } else if (slot.hitPassiveHovered) {
        slot.hitPassiveHovered = NO;
        mouse(slot.wid, 7, NSMakePoint(-1, -1), srcEvent);
      }
    } else if (slot.hitPassiveHovered) {
      slot.hitPassiveHovered = NO;
      BOOL appKitWillDeliver = fromLocal && srcEvent && srcEvent.window == slot.win && !slot.win.ignoresMouseEvents;
      if (!appKitWillDeliver && NSPointInRect(viewPt, slot.view.bounds)) {
        mouse(slot.wid, 1, viewPt, srcEvent);
      }
    }
  }
}

static void mac_apply_slot_mouse_passthrough(MBWinSlot *slot, NSPoint screenPt) {
  mac_apply_slot_mouse_passthrough_event(slot, screenPt, nil, NO, NO);
}

static void mac_hit_rects_refresh_all_at_event(
    NSPoint screenPt, NSEvent *srcEvent, BOOL forwardPassive, BOOL fromLocal) {
  for_each_live_win_slot(^(NSNumber *k, MBWinSlot *slot) {
    (void)k;
    if (!slot.win || slot.embedded || !slot->hitRects.active || slot.ignoresMouseEvents ||
        (slot.wid == 0 ? window_hidden : slot.hiddenByApp)) {
      return;
    }
    mac_apply_slot_mouse_passthrough_event(slot, screenPt, srcEvent, forwardPassive, fromLocal);
  });
}

static void mac_hit_rects_clear_drag_and_refresh(void) {
  NSPoint pt = [NSEvent mouseLocation];
  for_each_live_win_slot(^(NSNumber *k, MBWinSlot *slot) {
    (void)k;
    if (!slot.win || slot.embedded) return;
    if (slot.hitDragActive) {
      slot.hitDragActive = NO;
      if (slot->hitRects.active) mac_apply_slot_mouse_passthrough(slot, pt);
    }
  });
}

static void mac_hit_rects_sync_monitors(void) {
  __block BOOL need = NO;
  for_each_live_win_slot(^(NSNumber *k, MBWinSlot *slot) {
    (void)k;
    if (slot.win && !slot.embedded && slot->hitRects.active && !slot.ignoresMouseEvents &&
        !(slot.wid == 0 ? window_hidden : slot.hiddenByApp)) {
      need = YES;
    }
  });
  if (need) {
    mac_ensure_resign_observers();
    if (!mac_hit_global_monitor) {
      NSEventMask gmask = NSEventMaskMouseMoved | NSEventMaskLeftMouseDragged | NSEventMaskRightMouseDragged |
                          NSEventMaskOtherMouseDragged | NSEventMaskLeftMouseUp | NSEventMaskRightMouseUp |
                          NSEventMaskOtherMouseUp;
      mac_hit_global_monitor = [NSEvent addGlobalMonitorForEventsMatchingMask:gmask
                                                                      handler:^(NSEvent *e) {
                                                                        NSEventType t = e.type;
                                                                        if (t == NSEventTypeLeftMouseUp ||
                                                                            t == NSEventTypeRightMouseUp ||
                                                                            t == NSEventTypeOtherMouseUp) {
                                                                          mac_hit_rects_clear_drag_and_refresh();
                                                                          return;
                                                                        }
                                                                        mac_hit_rects_refresh_all_at_event([NSEvent mouseLocation], e, YES, NO);
                                                                      }];
    }
    if (!mac_hit_local_monitor) {
      NSEventMask lmask = NSEventMaskMouseMoved | NSEventMaskLeftMouseDown | NSEventMaskRightMouseDown |
                          NSEventMaskOtherMouseDown | NSEventMaskLeftMouseDragged | NSEventMaskRightMouseDragged |
                          NSEventMaskOtherMouseDragged | NSEventMaskLeftMouseUp | NSEventMaskRightMouseUp |
                          NSEventMaskOtherMouseUp;
      mac_hit_local_monitor = [NSEvent addLocalMonitorForEventsMatchingMask:lmask
                                                                    handler:^NSEvent *(NSEvent *e) {
                                                                      NSEventType t = e.type;
                                                                      if (t == NSEventTypeLeftMouseDown ||
                                                                          t == NSEventTypeRightMouseDown ||
                                                                          t == NSEventTypeOtherMouseDown) {
                                                                        MBWinSlot *s = e.window ? slot_of_window(e.window) : nil;
                                                                        if (s && !s.embedded && s->hitRects.active &&
                                                                            !s.ignoresMouseEvents) {
                                                                          s.hitDragActive = YES;
                                                                        }
                                                                      } else if (t == NSEventTypeLeftMouseUp ||
                                                                                 t == NSEventTypeRightMouseUp ||
                                                                                 t == NSEventTypeOtherMouseUp) {
                                                                        MBWinSlot *s = e.window ? slot_of_window(e.window) : nil;
                                                                        if (s) s.hitDragActive = NO;
                                                                        if ([NSEvent pressedMouseButtons] == 0) {
                                                                          for_each_live_win_slot(^(NSNumber *k, MBWinSlot *sl) {
                                                                            (void)k;
                                                                            sl.hitDragActive = NO;
                                                                          });
                                                                        }
                                                                      }
                                                                      BOOL isMove = (t == NSEventTypeMouseMoved ||
                                                                                     t == NSEventTypeLeftMouseDragged ||
                                                                                     t == NSEventTypeRightMouseDragged ||
                                                                                     t == NSEventTypeOtherMouseDragged);
                                                                      mac_hit_rects_refresh_all_at_event([NSEvent mouseLocation], e, isMove, YES);
                                                                      return e;
                                                                    }];
    }
  } else {
    if (mac_hit_global_monitor) {
      [NSEvent removeMonitor:mac_hit_global_monitor];
      mac_hit_global_monitor = nil;
    }
    if (mac_hit_local_monitor) {
      [NSEvent removeMonitor:mac_hit_local_monitor];
      mac_hit_local_monitor = nil;
    }
  }
}

void mb_host_window_set_ignores_mouse(int32_t wid, int32_t ignores) {
  if (wid < 0 || !win_slots) return;
  MBWinSlot *slot = win_slot_of(wid);
  if (!slot || !slot.win || slot.embedded || slot.overlay) return;
  slot.ignoresMouseEvents = ignores ? YES : NO;
  if (slot.ignoresMouseEvents) slot.hitDragActive = NO;
  mac_apply_slot_mouse_passthrough(slot, [NSEvent mouseLocation]);
  mac_hit_rects_sync_monitors();
}

// ---- A click outside a focused panel said as its blur (window_open_id's "dismissOnOutsideClick") ----
// A non-activating panel (NSWindowStyleMaskNonactivatingPanel) made key while the app is in the background stays the
// app's key window when the user clicks another app, the desktop or the menu bar elsewhere: the app is not active, so
// AppKit has nothing to resign and posts no NSWindowDidResignKeyNotification, and {"window_blur"} never comes; one
// never made key gets no blur at all. While such a panel is shown (outsideArmed: shown, or made key by
// focus_no_activate or AppKit; "dismissOnOutsideClick": true does the same for any window), mouse-down monitors (the other apps' clicks: global; the app's own: local) watch for
// a click off it (mac_outside_click_is_inside).
// Such a click resigns its key and says {"window_blur": wid} once (blurSaid: the resign key that follows, or AppKit's
// as the app then hides it, says none more); nothing is hidden or closed here, the app closes it as it likes. A click in
// the panel itself, in a window of its own (a child window or sheet), on the tray icon (which opens and closes it
// itself), or in the system's in-process input method candidate window while composing (mac_outside_click_is_inside) is
// not outside. The monitors are there only while some panel is watched, removed with the last of them.
static id mac_outside_global_monitor = nil;
static id mac_outside_local_monitor = nil;
static id mac_outside_occlusion_observer = nil;
static uint64_t (*mac_outside_now_ns_fn)(void) = NULL;
enum { MAC_OUTSIDE_RECENT_IME_CAP = 8 };
static const uint64_t MAC_OUTSIDE_RECENT_IME_TTL_NS = 2ULL * NSEC_PER_SEC;
static const uint64_t MAC_OUTSIDE_IME_COMMIT_GRACE_NS = 250ULL * NSEC_PER_MSEC;
typedef struct {
  NSInteger win_num;
  uint64_t seen_ns;
} MBRecentImeWin;
typedef struct {
  NSInteger win_num;
  NSRect bounds;  // Cocoa screen coordinates
  uint64_t seen_ns;
} MBRecentExtImeWin;
static MBRecentImeWin mac_outside_recent_ime[MAC_OUTSIDE_RECENT_IME_CAP];
static MBRecentExtImeWin mac_outside_recent_ext_ime[MAC_OUTSIDE_RECENT_IME_CAP];
static uint64_t mac_outside_last_ime_commit_ns = 0;
// Optional test seams (NULL in production; match mac_outside_now_ns_fn).
static CFArrayRef (*mac_outside_cg_window_info_fn)(CGWindowListOption option, CGWindowID window_id) = NULL;
static CGFloat (*mac_outside_main_display_height_fn)(void) = NULL;
static NSString *(*mac_outside_current_input_source_bundle_id_fn)(void) = NULL;
static BOOL (*mac_outside_pid_is_input_method_fn)(pid_t pid, NSString *active_bundle_id) = NULL;
static pid_t (*mac_outside_self_pid_fn)(void) = NULL;
static NSWindow *mac_tray_button_window(void);
static void tray_panel_shown(MBWinSlot *slot);
static void say_system(NSDictionary *said);

static uint64_t mac_outside_now_ns(void) {
  return mac_outside_now_ns_fn ? mac_outside_now_ns_fn() : clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
}

static void mac_outside_clear_external_ime(void) {
  memset(mac_outside_recent_ext_ime, 0, sizeof(mac_outside_recent_ext_ime));
  mac_outside_last_ime_commit_ns = 0;
}

static void mac_outside_clear_recent_ime(void) {
  memset(mac_outside_recent_ime, 0, sizeof(mac_outside_recent_ime));
  mac_outside_clear_external_ime();
}

static void mac_outside_remember_ime_window(NSInteger win_num, uint64_t now_ns) {
  if (win_num <= 0) return;
  int empty = -1;
  int oldest = 0;
  for (int i = 0; i < MAC_OUTSIDE_RECENT_IME_CAP; i++) {
    if (mac_outside_recent_ime[i].win_num == win_num) {
      mac_outside_recent_ime[i].seen_ns = now_ns;
      return;
    }
    if (empty < 0 && mac_outside_recent_ime[i].win_num <= 0) empty = i;
    if (mac_outside_recent_ime[i].seen_ns < mac_outside_recent_ime[oldest].seen_ns) oldest = i;
  }
  int dst = empty >= 0 ? empty : oldest;
  mac_outside_recent_ime[dst].win_num = win_num;
  mac_outside_recent_ime[dst].seen_ns = now_ns;
}

static BOOL mac_outside_is_recent_ime_window(NSInteger win_num, uint64_t now_ns) {
  if (win_num <= 0) return NO;
  for (int i = 0; i < MAC_OUTSIDE_RECENT_IME_CAP; i++) {
    if (mac_outside_recent_ime[i].win_num == win_num) {
      uint64_t seen = mac_outside_recent_ime[i].seen_ns;
      return now_ns >= seen && now_ns - seen <= MAC_OUTSIDE_RECENT_IME_TTL_NS;
    }
  }
  return NO;
}

static void mac_outside_remember_ext_ime_window(NSInteger win_num, NSRect cocoa_bounds, uint64_t now_ns) {
  if (win_num <= 0) return;
  int empty = -1;
  int oldest = 0;
  for (int i = 0; i < MAC_OUTSIDE_RECENT_IME_CAP; i++) {
    if (mac_outside_recent_ext_ime[i].win_num == win_num) {
      mac_outside_recent_ext_ime[i].bounds = cocoa_bounds;
      mac_outside_recent_ext_ime[i].seen_ns = now_ns;
      return;
    }
    if (empty < 0 && mac_outside_recent_ext_ime[i].win_num <= 0) empty = i;
    if (mac_outside_recent_ext_ime[i].seen_ns < mac_outside_recent_ext_ime[oldest].seen_ns) oldest = i;
  }
  int dst = empty >= 0 ? empty : oldest;
  mac_outside_recent_ext_ime[dst].win_num = win_num;
  mac_outside_recent_ext_ime[dst].bounds = cocoa_bounds;
  mac_outside_recent_ext_ime[dst].seen_ns = now_ns;
}

static BOOL mac_outside_is_recent_ext_ime_window(NSInteger win_num, uint64_t now_ns) {
  if (win_num <= 0) return NO;
  for (int i = 0; i < MAC_OUTSIDE_RECENT_IME_CAP; i++) {
    if (mac_outside_recent_ext_ime[i].win_num == win_num) {
      uint64_t seen = mac_outside_recent_ext_ime[i].seen_ns;
      return now_ns >= seen && now_ns - seen <= MAC_OUTSIDE_RECENT_IME_TTL_NS;
    }
  }
  return NO;
}

static BOOL mac_outside_point_in_recent_ext_ime(NSPoint cocoa_pt, uint64_t now_ns) {
  for (int i = 0; i < MAC_OUTSIDE_RECENT_IME_CAP; i++) {
    if (mac_outside_recent_ext_ime[i].win_num <= 0) continue;
    uint64_t seen = mac_outside_recent_ext_ime[i].seen_ns;
    if (now_ns < seen || now_ns - seen > MAC_OUTSIDE_RECENT_IME_TTL_NS) continue;
    if (!NSIsEmptyRect(mac_outside_recent_ext_ime[i].bounds) &&
        NSPointInRect(cocoa_pt, mac_outside_recent_ext_ime[i].bounds))
      return YES;
  }
  return NO;
}

static BOOL mac_outside_has_recent_ime_commit(uint64_t now_ns) {
  return mac_outside_last_ime_commit_ns > 0 && now_ns >= mac_outside_last_ime_commit_ns &&
         now_ns - mac_outside_last_ime_commit_ns <= MAC_OUTSIDE_IME_COMMIT_GRACE_NS;
}

static BOOL mac_outside_eligible(MBWinSlot *slot);
static BOOL mac_outside_watched(MBWinSlot *slot);

static BOOL mac_outside_has_watched_key_panel(void) {
  __block BOOL found = NO;
  for_each_live_win_slot(^(NSNumber *k, MBWinSlot *slot) {
    (void)k;
    if (found) return;
    if (mac_outside_watched(slot) && !slot.ignoresMouseEvents && slot.win.isKeyWindow && slot.view) found = YES;
  });
  return found;
}

static BOOL mac_outside_has_ime_candidate_guard(uint64_t now_ns) {
  BOOL recent_commit = mac_outside_has_recent_ime_commit(now_ns);
  __block BOOL active = NO;
  for_each_live_win_slot(^(NSNumber *k, MBWinSlot *slot) {
    (void)k;
    if (active) return;
    if (!mac_outside_watched(slot) || slot.ignoresMouseEvents || !slot.win.isKeyWindow || !slot.view) return;
    if ([slot.view hasMarkedText] || recent_commit) active = YES;
  });
  return active;
}

static CFArrayRef mac_outside_cg_window_info(CGWindowListOption option, CGWindowID window_id) {
  return mac_outside_cg_window_info_fn ? mac_outside_cg_window_info_fn(option, window_id)
                                       : CGWindowListCopyWindowInfo(option, window_id);
}

static CGFloat mac_outside_main_display_height(void) {
  return mac_outside_main_display_height_fn ? mac_outside_main_display_height_fn()
                                            : CGDisplayBounds(CGMainDisplayID()).size.height;
}

static NSString *mac_outside_current_input_source_bundle_id(void) {
  if (mac_outside_current_input_source_bundle_id_fn) return mac_outside_current_input_source_bundle_id_fn();
  typedef CFTypeRef (*tis_copy_fn)(void);
  typedef CFTypeRef (*tis_prop_fn)(CFTypeRef, CFStringRef);
  static tis_copy_fn fn_copy = NULL;
  static tis_prop_fn fn_prop = NULL;
  static CFStringRef *sym_bundle_id = NULL;
  static int looked = 0;
  if (!looked) {
    looked = 1;
    void *lib = dlopen("/System/Library/Frameworks/Carbon.framework/Carbon", RTLD_LAZY);
    if (lib) {
      fn_copy = (tis_copy_fn)dlsym(lib, "TISCopyCurrentKeyboardInputSource");
      fn_prop = (tis_prop_fn)dlsym(lib, "TISGetInputSourceProperty");
      sym_bundle_id = (CFStringRef *)dlsym(lib, "kTISPropertyBundleID");
    }
  }
  if (!fn_copy || !fn_prop || !sym_bundle_id || !*sym_bundle_id) return nil;
  CFTypeRef src = fn_copy();
  if (!src) return nil;
  CFTypeRef bid = fn_prop(src, *sym_bundle_id);
  NSString *out = nil;
  if (bid && CFGetTypeID(bid) == CFStringGetTypeID()) out = [(__bridge NSString *)bid copy];
  CFRelease(src);
  return out;
}

static BOOL mac_outside_app_is_input_method(NSString *bundle_id, NSString *bundle_path, NSString *active_bundle_id) {
  if (active_bundle_id.length > 0 && bundle_id.length > 0 && [bundle_id isEqualToString:active_bundle_id]) return YES;
  return bundle_path.length > 0 && [bundle_path containsString:@"/Input Methods/"];
}

static BOOL mac_outside_pid_is_input_method(pid_t pid, NSString *active_bundle_id) {
  pid_t self_pid = mac_outside_self_pid_fn ? mac_outside_self_pid_fn() : getpid();
  if (pid <= 0 || pid == self_pid) return NO;
  if (mac_outside_pid_is_input_method_fn) return mac_outside_pid_is_input_method_fn(pid, active_bundle_id);
  NSRunningApplication *app = [NSRunningApplication runningApplicationWithProcessIdentifier:pid];
  if (!app) return NO;
  return mac_outside_app_is_input_method(app.bundleIdentifier, app.bundleURL.path, active_bundle_id);
}

static BOOL mac_outside_cg_dict_visible(NSDictionary *info) {
  if (![info isKindOfClass:[NSDictionary class]]) return NO;
  id onscreen = info[(__bridge NSString *)kCGWindowIsOnscreen];
  if ([onscreen isKindOfClass:[NSNumber class]] && ![onscreen boolValue]) return NO;
  id alpha = info[(__bridge NSString *)kCGWindowAlpha];
  if ([alpha isKindOfClass:[NSNumber class]] && [alpha doubleValue] <= 0.0) return NO;
  return YES;
}

static BOOL mac_outside_cg_dict_cg_rect(NSDictionary *info, CGRect *out_rect) {
  if (![info isKindOfClass:[NSDictionary class]]) return NO;
  id bounds_obj = info[(__bridge NSString *)kCGWindowBounds];
  if (!bounds_obj || CFGetTypeID((__bridge CFTypeRef)bounds_obj) != CFDictionaryGetTypeID()) return NO;
  CGRect cg_rect = CGRectZero;
  if (!CGRectMakeWithDictionaryRepresentation((__bridge CFDictionaryRef)bounds_obj, &cg_rect)) return NO;
  if (!isfinite(cg_rect.origin.x) || !isfinite(cg_rect.origin.y) || !isfinite(cg_rect.size.width) ||
      !isfinite(cg_rect.size.height) || cg_rect.size.width <= 0.0 || cg_rect.size.height <= 0.0)
    return NO;
  if (out_rect) *out_rect = cg_rect;
  return YES;
}

static BOOL mac_outside_cg_dict_is_external_ime(NSDictionary *info, NSString *active_bundle_id, CGFloat main_h,
                                                BOOL require_visible, NSInteger *out_win_num,
                                                NSRect *out_cocoa_bounds) {
  if (main_h <= 0.0 || ![info isKindOfClass:[NSDictionary class]]) return NO;
  if (require_visible && !mac_outside_cg_dict_visible(info)) return NO;
  id wn_obj = info[(__bridge NSString *)kCGWindowNumber];
  id layer_obj = info[(__bridge NSString *)kCGWindowLayer];
  id pid_obj = info[(__bridge NSString *)kCGWindowOwnerPID];
  if (![wn_obj isKindOfClass:[NSNumber class]] || ![layer_obj isKindOfClass:[NSNumber class]] ||
      ![pid_obj isKindOfClass:[NSNumber class]])
    return NO;
  NSInteger wn = [wn_obj integerValue];
  if (wn <= 0) return NO;
  if ([layer_obj longLongValue] < (long long)CGWindowLevelForKey(kCGFloatingWindowLevelKey)) return NO;
  pid_t pid = (pid_t)[pid_obj intValue];
  if (!mac_outside_pid_is_input_method(pid, active_bundle_id)) return NO;
  CGRect cg_rect = CGRectZero;
  NSRect cocoa_bounds = NSZeroRect;
  if (mac_outside_cg_dict_cg_rect(info, &cg_rect)) {
    cocoa_bounds = NSMakeRect(cg_rect.origin.x, main_h - cg_rect.origin.y - cg_rect.size.height,
                              cg_rect.size.width, cg_rect.size.height);
  } else if (require_visible) {
    return NO;
  }
  if (out_win_num) *out_win_num = wn;
  if (out_cocoa_bounds) *out_cocoa_bounds = cocoa_bounds;
  return YES;
}

static int mac_outside_snapshot_external_ime(uint64_t now_ns, BOOL replace_if_found) {
  CGFloat main_h = mac_outside_main_display_height();
  if (main_h <= 0.0) return 0;
  CFArrayRef list =
      mac_outside_cg_window_info(kCGWindowListOptionOnScreenOnly | kCGWindowListExcludeDesktopElements, kCGNullWindowID);
  if (!list) return 0;
  NSArray *arr = (__bridge NSArray *)list;
  NSString *active_bundle_id = nil;
  BOOL queried_input_source = NO;
  MBRecentExtImeWin found[MAC_OUTSIDE_RECENT_IME_CAP];
  int found_n = 0;
  for (id item in arr) {
    if (found_n >= MAC_OUTSIDE_RECENT_IME_CAP) break;
    if (![item isKindOfClass:[NSDictionary class]]) continue;
    NSDictionary *info = (NSDictionary *)item;
    if (!queried_input_source) {
      queried_input_source = YES;
      active_bundle_id = mac_outside_current_input_source_bundle_id();
    }
    NSInteger wn = 0;
    NSRect bounds = NSZeroRect;
    if (mac_outside_cg_dict_is_external_ime(info, active_bundle_id, main_h, YES, &wn, &bounds)) {
      found[found_n].win_num = wn;
      found[found_n].bounds = bounds;
      found[found_n].seen_ns = now_ns;
      found_n++;
    }
  }
  CFRelease(list);
  if (found_n > 0) {
    if (replace_if_found) memset(mac_outside_recent_ext_ime, 0, sizeof(mac_outside_recent_ext_ime));
    for (int i = 0; i < found_n; i++)
      mac_outside_remember_ext_ime_window(found[i].win_num, found[i].bounds, found[i].seen_ns);
  }
  return found_n;
}

static void mac_outside_note_ime_marked(void) {
  if (!mac_outside_has_watched_key_panel()) return;
  mac_outside_snapshot_external_ime(mac_outside_now_ns(), YES);
}

// Called from insertText:replacementRange: when active marked text is committed. Refreshing the matching entry (or all
// remembered candidate entries when currentEvent carries no matching candidate windowNumber) keeps a candidate panel
// remembered on occlusion valid for the ~8-12 ms late global-monitor event even if the user stared at the candidate bar
// for longer than the 2 s TTL before committing. Also records the commit timestamp and snapshots out-of-process IMKit
// candidate windows for late global events whose windowNumber is 0 or whose window has already closed.
static void mac_outside_note_ime_commit(NSInteger event_win_num) {
  uint64_t now_ns = mac_outside_now_ns();
  BOOL matched_inproc = NO;
  if (event_win_num > 0) {
    for (int i = 0; i < MAC_OUTSIDE_RECENT_IME_CAP; i++) {
      if (mac_outside_recent_ime[i].win_num == event_win_num) {
        mac_outside_recent_ime[i].seen_ns = now_ns;
        matched_inproc = YES;
        break;
      }
    }
  }
  if (!matched_inproc) {
    for (int i = 0; i < MAC_OUTSIDE_RECENT_IME_CAP; i++) {
      if (mac_outside_recent_ime[i].win_num > 0) mac_outside_recent_ime[i].seen_ns = now_ns;
    }
  }
  if (!mac_outside_has_watched_key_panel()) return;
  mac_outside_last_ime_commit_ns = now_ns;
  // Merge rather than replace so a persistent floating IME status bar still on screen cannot wipe a candidate window
  // recorded during setMarkedText: that already ordered out before insertText:. Always refresh existing entries so a
  // candidate stared at past the 2 s TTL stays valid for the late global event even when a status bar is present.
  mac_outside_snapshot_external_ime(now_ns, NO);
  BOOL matched_ext = NO;
  if (event_win_num > 0) {
    for (int i = 0; i < MAC_OUTSIDE_RECENT_IME_CAP; i++) {
      if (mac_outside_recent_ext_ime[i].win_num == event_win_num) {
        mac_outside_recent_ext_ime[i].seen_ns = now_ns;
        matched_ext = YES;
        break;
      }
    }
  }
  if (!matched_ext) {
    for (int i = 0; i < MAC_OUTSIDE_RECENT_IME_CAP; i++) {
      if (mac_outside_recent_ext_ime[i].win_num > 0) mac_outside_recent_ext_ime[i].seen_ns = now_ns;
    }
  }
}

static BOOL mac_outside_eligible(MBWinSlot *slot) {
  if (!slot || !slot.win || slot.embedded || slot.outsideDismiss == 0) return NO;
  return slot.outsideDismiss == 1 || (slot.panel && slot.noActivate);
}

static BOOL mac_outside_watched(MBWinSlot *slot) {
  return mac_outside_eligible(slot) && !slot.hiddenByApp && slot.win.isVisible && (slot.outsideArmed || slot.blurSaid);
}

// Whether a click at `pt` (screen, Cocoa coordinates), landing in the app's own window `ewin` (nil: another app's, or
// none), is the panel's own (the panel itself, or a child window or sheet attached to it): not outside it.
static BOOL mac_outside_click_in_own_window(MBWinSlot *slot, NSWindow *ewin) {
  for (NSWindow *e = ewin; e; e = e.parentWindow ?: e.sheetParent)
    if (e == slot.win) return YES;
  return NO;
}

// Whether `ewin` (or any ancestor in its parentWindow / sheetParent chain) belongs to any host-created window in
// `win_slots`.
static BOOL mac_outside_click_in_any_host_window(NSWindow *ewin) {
  if (!ewin) return NO;
  __block BOOL found = NO;
  for_each_live_win_slot(^(NSNumber *k, MBWinSlot *slot) {
    (void)k;
    if (found) return;
    if (mac_outside_click_in_own_window(slot, ewin)) found = YES;
  });
  return found;
}

// Inside: the panel or a window of its own (a child window or sheet attached to it), or the tray icon; or, while the
// panel is the key window, takes clicks (only explicit window_set_ignores_mouse is checked: hit_rects pass-through does
// not apply here, since the candidate window often extends outside the panel's click regions), and its view holds
// marked text, an unparented NSPanel of the app's above NSFloatingWindowLevel with no windowController that cannot
// become key and does not belong to any host-created window (the system's in-process input method candidate window;
// any native app-created NSPanel sharing those same public properties is treated the same while composing). Outside:
// another app's click (the global monitor's: AppKit gives it clicks sent to other apps, and on macOS 26 also clicks in
// in-process ViewBridge remote-view candidate panels whose event carries e.window == nil and a local windowNumber —
// sometimes ~8-12 ms after insertText: has already closed the panel, so mac_outside_handle_global_event skips any live
// NSApp window, any recently observed in-process IME candidate windowNumber, and out-of-process IMKit candidate windows
// while a watched key panel is composing or immediately after an IME commit), any other window of the app's (one over
// the panel's frame too); while the panel lets clicks through (window_set_ignores_mouse, or its click regions' outside
// under the pointer), wherever. A
// click of the app's own with no window (the local monitor's) in its frame where it takes clicks (in a click region
// where it has them) is its own.
static BOOL mac_outside_is_ime_candidate_window(MBWinSlot *slot, NSWindow *ewin) {
  return slot && ewin && !slot.ignoresMouseEvents && slot.win.isKeyWindow && slot.view && [slot.view hasMarkedText] &&
         [ewin isKindOfClass:[NSPanel class]] && !ewin.parentWindow && !ewin.sheetParent && !ewin.canBecomeKeyWindow &&
         ewin.level > NSFloatingWindowLevel && !ewin.windowController && !mac_outside_click_in_any_host_window(ewin);
}

static BOOL mac_outside_any_watched_ime_candidate_window(NSWindow *ewin) {
  if (!ewin || ewin.windowNumber <= 0) return NO;
  __block BOOL found = NO;
  for_each_live_win_slot(^(NSNumber *k, MBWinSlot *slot) {
    (void)k;
    if (found) return;
    if (mac_outside_watched(slot) && mac_outside_is_ime_candidate_window(slot, ewin)) found = YES;
  });
  return found;
}

static BOOL mac_outside_click_is_inside(MBWinSlot *slot, NSPoint pt, NSWindow *ewin, BOOL global) {
  NSWindow *w = slot.win;
  if (global) return NO;
  if (mac_outside_click_in_own_window(slot, ewin)) return YES;
  if (ewin && ewin == mac_tray_button_window()) return YES;
  if (mac_outside_is_ime_candidate_window(slot, ewin)) {
    mac_outside_remember_ime_window(ewin.windowNumber, mac_outside_now_ns());
    return YES;
  }
  if (ewin || slot.ignoresMouseEvents || w.ignoresMouseEvents) return NO;
  if (!NSPointInRect(pt, w.frame)) return NO;
  if (!slot->hitRects.active) return YES;
  NSPoint winPt = [w convertPointFromScreen:pt];
  NSPoint viewPt = slot.view ? [slot.view convertPoint:winPt fromView:nil] : winPt;
  return mb_hit_rects_contains(&slot->hitRects, viewPt.x, viewPt.y) ? YES : NO;
}

static void mac_outside_sync_monitors(void);

// Its blur said, once: for a window watched for a click outside (mac_outside_eligible), whichever comes first of such a
// click and AppKit's resign key says it, the other nothing, till it is shown or focused again (mac_outside_arm); for
// any other window, as AppKit resigns its key, each time. Whether it was said now.
static BOOL mac_outside_say_blur(MBWinSlot *slot, int32_t wid) {
  if (slot && mac_outside_eligible(slot)) {
    if (slot.blurSaid) return NO;
    slot.blurSaid = YES;
    slot.outsideArmed = NO;
    mac_outside_sync_monitors();
  }
  say_system(@{@"window_blur" : @(wid)});
  return YES;
}

// One mouse down at `pt` (screen, Cocoa coordinates): another app's (`global`, the global monitor's) or the app's own
// in its window `ewin` (nil: none).
static void mac_outside_click(NSPoint pt, NSWindow *ewin, BOOL global) {
  for_each_live_win_slot(^(NSNumber *k, MBWinSlot *slot) {
    if (!mac_outside_eligible(slot)) return;
    if (slot.hiddenByApp || !slot.win.isVisible) {
      slot.outsideArmed = NO;
      return;
    }
    if (mac_outside_click_is_inside(slot, pt, ewin, global)) {
      // (clicked again after its blur: focused again, though AppKit, the panel still its key window, says nothing)
      if (slot.blurSaid && mac_outside_click_in_own_window(slot, ewin)) {
        slot.blurSaid = NO;
        slot.outsideArmed = YES;
      }
      return;
    }
    if (!slot.outsideArmed) return;
    // (said before AppKit hears of it: the resign key below, and one AppKit posts later as the app hides the panel,
    // find it said)
    if (mac_outside_say_blur(slot, k.intValue) && win_slots[k] == slot && slot.win.isKeyWindow)
      [slot.win resignKeyWindow];
  });
  mac_outside_sync_monitors();
}

static NSWindow *mac_outside_event_window(NSEvent *e) {
  if (e.window) return e.window;
  return e.windowNumber > 0 ? [NSApp windowWithWindowNumber:e.windowNumber] : nil;
}

static NSPoint mac_outside_event_point(NSEvent *e) {
  NSWindow *w = mac_outside_event_window(e);
  return w ? [w convertPointToScreen:e.locationInWindow] : e.locationInWindow;
}

static BOOL mac_outside_event_hits_external_ime(NSInteger win_num, NSPoint pt, uint64_t now_ns) {
  if (!mac_outside_has_ime_candidate_guard(now_ns)) return NO;
  if (win_num > 0 && mac_outside_is_recent_ext_ime_window(win_num, now_ns)) return YES;
  BOOL recent_commit = mac_outside_has_recent_ime_commit(now_ns);
  CGFloat main_h = mac_outside_main_display_height();
  if (main_h <= 0.0) return recent_commit && mac_outside_point_in_recent_ext_ime(pt, now_ns);
  long long desktop_icon_layer = (long long)CGWindowLevelForKey(kCGDesktopIconWindowLevelKey);
  if (win_num > 0 && win_num <= (NSInteger)UINT32_MAX) {
    CFArrayRef list = mac_outside_cg_window_info(kCGWindowListOptionIncludingWindow, (CGWindowID)win_num);
    BOOL found_live_window = NO;
    BOOL matched_ime = NO;
    if (list) {
      NSArray *arr = (__bridge NSArray *)list;
      NSString *active_bundle_id = nil;
      BOOL queried_input_source = NO;
      for (id item in arr) {
        if (![item isKindOfClass:[NSDictionary class]]) continue;
        NSDictionary *info = (NSDictionary *)item;
        BOOL visible = mac_outside_cg_dict_visible(info);
        id layer_obj = info[(__bridge NSString *)kCGWindowLayer];
        if (visible && [layer_obj isKindOfClass:[NSNumber class]] && [layer_obj longLongValue] > desktop_icon_layer)
          found_live_window = YES;
        if (!visible && !recent_commit) continue;
        if (!queried_input_source) {
          queried_input_source = YES;
          active_bundle_id = mac_outside_current_input_source_bundle_id();
        }
        NSInteger hit_wn = 0;
        NSRect hit_bounds = NSZeroRect;
        if (mac_outside_cg_dict_is_external_ime(info, active_bundle_id, main_h, !recent_commit, &hit_wn,
                                                &hit_bounds)) {
          mac_outside_remember_ext_ime_window(hit_wn, hit_bounds, now_ns);
          matched_ime = YES;
        }
        break;
      }
      CFRelease(list);
    }
    if (matched_ime) return YES;
    // A live non-IME window above desktop icon layer (e.g. Finder, Terminal, or an IME preferences window) must still
    // blur even within the short post-commit grace window.
    if (found_live_window) return NO;
    return recent_commit && mac_outside_point_in_recent_ext_ime(pt, now_ns);
  }
  CFArrayRef list =
      mac_outside_cg_window_info(kCGWindowListOptionOnScreenOnly | kCGWindowListExcludeDesktopElements, kCGNullWindowID);
  if (list) {
    NSArray *arr = (__bridge NSArray *)list;
    BOOL matched_ime = NO;
    for (id item in arr) {
      if (![item isKindOfClass:[NSDictionary class]]) continue;
      NSDictionary *info = (NSDictionary *)item;
      if (!mac_outside_cg_dict_visible(info)) continue;
      CGRect cg_rect = CGRectZero;
      if (!mac_outside_cg_dict_cg_rect(info, &cg_rect)) continue;
      NSRect cocoa_rect = NSMakeRect(cg_rect.origin.x, main_h - cg_rect.origin.y - cg_rect.size.height,
                                     cg_rect.size.width, cg_rect.size.height);
      if (!NSPointInRect(pt, cocoa_rect)) continue;
      NSString *active_bundle_id = mac_outside_current_input_source_bundle_id();
      NSInteger hit_wn = 0;
      NSRect hit_bounds = NSZeroRect;
      if (mac_outside_cg_dict_is_external_ime(info, active_bundle_id, main_h, YES, &hit_wn, &hit_bounds)) {
        mac_outside_remember_ext_ime_window(hit_wn, hit_bounds, now_ns);
        matched_ime = YES;
      }
      break;
    }
    CFRelease(list);
    if (matched_ime) return YES;
  }
  return recent_commit && mac_outside_point_in_recent_ext_ime(pt, now_ns);
}

static void mac_outside_handle_global_event(NSEvent *e) {
  // On macOS 26, ViewBridge NSRemoteView windows owned by this process (e.g. system input-method candidate panels) can
  // also deliver a global-monitor event with e.window == nil and a local windowNumber, sometimes before the local
  // monitor sees the synthesized event or ~8-12 ms after insertText: has already closed the panel. Skip live in-process
  // windows (so the local monitor and mac_outside_click_is_inside decide), recently seen in-process IME candidate
  // windowNumbers, and out-of-process IMKit candidate windows (both live during composition and immediately after
  // insertText: closes them).
  NSWindow *own = mac_outside_event_window(e);
  if (own) {
    if (mac_outside_any_watched_ime_candidate_window(own))
      mac_outside_remember_ime_window(own.windowNumber, mac_outside_now_ns());
    return;
  }
  uint64_t now_ns = mac_outside_now_ns();
  if (e.windowNumber > 0 && mac_outside_is_recent_ime_window(e.windowNumber, now_ns)) return;
  NSPoint pt = mac_outside_event_point(e);
  if (mac_outside_event_hits_external_ime(e.windowNumber, pt, now_ns)) return;
  mac_outside_click(pt, nil, YES);
}

static void mac_outside_sync_monitors(void) {
  __block BOOL need = NO;
  for_each_live_win_slot(^(NSNumber *k, MBWinSlot *slot) {
    (void)k;
    if (mac_outside_watched(slot)) need = YES;
  });
  const NSEventMask downs = NSEventMaskLeftMouseDown | NSEventMaskRightMouseDown | NSEventMaskOtherMouseDown;
  if (need) {
    if (!mac_outside_occlusion_observer)
      mac_outside_occlusion_observer =
          [[NSNotificationCenter defaultCenter] addObserverForName:NSWindowDidChangeOcclusionStateNotification
                                                            object:nil
                                                             queue:nil
                                                        usingBlock:^(NSNotification *note) {
                                                          NSWindow *w = [note.object isKindOfClass:[NSWindow class]]
                                                                            ? (NSWindow *)note.object
                                                                            : nil;
                                                          if (!w || (w.occlusionState & NSWindowOcclusionStateVisible) == 0)
                                                            return;
                                                          if (mac_outside_any_watched_ime_candidate_window(w))
                                                            mac_outside_remember_ime_window(w.windowNumber,
                                                                                            mac_outside_now_ns());
                                                        }];
    if (!mac_outside_global_monitor)
      mac_outside_global_monitor = [NSEvent addGlobalMonitorForEventsMatchingMask:downs
                                                                          handler:^(NSEvent *e) {
                                                                            mac_outside_handle_global_event(e);
                                                                          }];
    if (!mac_outside_local_monitor)
      mac_outside_local_monitor = [NSEvent addLocalMonitorForEventsMatchingMask:downs
                                                                        handler:^NSEvent *(NSEvent *e) {
                                                                          mac_outside_click(mac_outside_event_point(e), e.window, NO);
                                                                          return e;
                                                                        }];
  } else {
    if (mac_outside_global_monitor) {
      [NSEvent removeMonitor:mac_outside_global_monitor];
      mac_outside_global_monitor = nil;
    }
    if (mac_outside_local_monitor) {
      [NSEvent removeMonitor:mac_outside_local_monitor];
      mac_outside_local_monitor = nil;
    }
    if (mac_outside_occlusion_observer) {
      [[NSNotificationCenter defaultCenter] removeObserver:mac_outside_occlusion_observer];
      mac_outside_occlusion_observer = nil;
    }
    mac_outside_clear_recent_ime();
  }
}

// Shown or focused (made key): watched for a click outside, its blur not said yet.
static void mac_outside_arm(MBWinSlot *slot) {
  if (!mac_outside_eligible(slot)) return;
  slot.outsideArmed = YES;
  slot.blurSaid = NO;
  mac_outside_sync_monitors();
}

// Hidden or closed: watched no more. A blur said stays said (blurSaid, till it is shown or focused again): the resign
// key AppKit posts late, after the app has hidden it on that blur, says none more.
static void mac_outside_disarm(MBWinSlot *slot) {
  if (slot) slot.outsideArmed = NO;
  if (!slot || slot.win.isKeyWindow || !mac_outside_has_watched_key_panel()) mac_outside_clear_external_ime();
  mac_outside_sync_monitors();
}

// ---- Mission Control detection for visible popup panels ({"mission_control":{"active":bool}}) ----
// Public WindowServer probe (zero private APIs, zero permissions): while the app is not hidden and at least one
// non-embedded, non-overlay popup panel or non-activating window is visible, unheld, and not miniaturized, poll
// onscreen Dock windows every 80 ms (20 ms leeway). Mission Control is active iff some Dock layer-18 window of size
// >= 320x200 acts as a common geometry center (<= 4 pt tolerance on x, y, w, h) for >= 2 distinct Dock layer-20 windows
// (order-independent; avoids false positives in multi-monitor App Expose / Show Desktop).
static const uint64_t MAC_MISSION_CONTROL_INTERVAL_NS = 80ULL * NSEC_PER_MSEC;
static const uint64_t MAC_MISSION_CONTROL_LEEWAY_NS = 20ULL * NSEC_PER_MSEC;
static dispatch_source_t mac_mission_control_timer = nil;
static BOOL mac_mission_control_baseline_set = NO;
static BOOL mac_mission_control_active = NO;
static uint64_t mac_mission_control_generation = 0;
static NSRunningApplication *mac_mission_control_dock_app = nil;
static NSMutableArray *mac_mission_control_app_observers = nil;
static void *kMBMissionControlVisCtx = &kMBMissionControlVisCtx;
static void mac_mission_control_remove_app_observers(void);

@interface MBMissionControlVisibilityObserver : NSObject
@end
@implementation MBMissionControlVisibilityObserver
- (void)observeValueForKeyPath:(NSString *)keyPath
                      ofObject:(id)object
                        change:(NSDictionary<NSKeyValueChangeKey, id> *)change
                       context:(void *)context {
  if (context != kMBMissionControlVisCtx) {
    [super observeValueForKeyPath:keyPath ofObject:object change:change context:context];
    return;
  }
  (void)keyPath;
  (void)object;
  (void)change;
  if (NSThread.isMainThread) mac_mission_control_sync_timer();
  else dispatch_async(dispatch_get_main_queue(), ^{ mac_mission_control_sync_timer(); });
}
@end
static MBMissionControlVisibilityObserver *mac_mission_control_vis_observer = nil;
// Optional test seams (NULL in production; match mac_outside_*_fn).
static CFArrayRef (*mac_mission_control_cg_window_info_fn)(CGWindowListOption option, CGWindowID window_id) = NULL;
static pid_t (*mac_mission_control_dock_pid_fn)(void) = NULL;
static BOOL (*mac_mission_control_app_hidden_fn)(void) = NULL;

typedef struct {
  CGRect rect;
  BOOL has_pid;
  pid_t pid;
} MBMissionControlEntry;

static BOOL mac_mission_control_push_entry(MBMissionControlEntry **arr, MBMissionControlEntry *stack_arr,
                                           size_t *count, size_t *cap, MBMissionControlEntry entry) {
  if (*count == *cap) {
    if (*cap > SIZE_MAX / (2 * sizeof(**arr))) return NO;
    size_t next_cap = (*cap) * 2;
    MBMissionControlEntry *next = NULL;
    if (*arr == stack_arr) {
      next = (MBMissionControlEntry *)malloc(next_cap * sizeof(*next));
      if (!next) return NO;
      memcpy(next, stack_arr, (*count) * sizeof(*next));
    } else {
      next = (MBMissionControlEntry *)realloc(*arr, next_cap * sizeof(*next));
      if (!next) return NO;
    }
    *arr = next;
    *cap = next_cap;
  }
  (*arr)[(*count)++] = entry;
  return YES;
}

static inline BOOL mac_mission_control_rects_close(CGRect a, CGRect b) {
  static const double kGeomTol = 4.0;
  return fabs(a.origin.x - b.origin.x) <= kGeomTol &&
         fabs(a.origin.y - b.origin.y) <= kGeomTol &&
         fabs(a.size.width - b.size.width) <= kGeomTol &&
         fabs(a.size.height - b.size.height) <= kGeomTol;
}

// Returns YES if classification succeeded (*out_active holds the result); returns NO on allocation failure so the
// caller skips the sample instead of emitting a bogus false edge.
static BOOL mac_mission_control_classify_windows(NSArray *windows, pid_t dock_pid, BOOL *out_active) {
  if (out_active) *out_active = NO;
  if (![windows isKindOfClass:[NSArray class]] || windows.count == 0) return YES;
  static const double kMinScreenW = 320.0;
  static const double kMinScreenH = 200.0;
  MBMissionControlEntry stack_l18[16];
  MBMissionControlEntry stack_l20[16];
  MBMissionControlEntry *l18s = stack_l18;
  MBMissionControlEntry *l20s = stack_l20;
  size_t l18_count = 0, l18_cap = 16;
  size_t l20_count = 0, l20_cap = 16;
  BOOL ok = YES;
  BOOL active = NO;
  NSString *layer_key = (__bridge NSString *)kCGWindowLayer;
  NSString *owner_key = (__bridge NSString *)kCGWindowOwnerName;
  NSString *pid_key = (__bridge NSString *)kCGWindowOwnerPID;
  for (id item in windows) {
    if (![item isKindOfClass:[NSDictionary class]]) continue;
    NSDictionary *info = (NSDictionary *)item;
    if (!mac_outside_cg_dict_visible(info)) continue;
    id pid_obj = info[pid_key];
    BOOL has_pid = NO;
    pid_t win_pid = 0;
    BOOL pid_invalid = NO;
    if (pid_obj != nil) {
      if ([pid_obj isKindOfClass:[NSNumber class]] &&
          CFGetTypeID((__bridge CFTypeRef)pid_obj) != CFBooleanGetTypeID()) {
        double pid_d = [pid_obj doubleValue];
        if (isfinite(pid_d) && floor(pid_d) == pid_d && pid_d > 0.0 && pid_d <= (double)INT_MAX) {
          has_pid = YES;
          win_pid = (pid_t)pid_d;
        } else {
          pid_invalid = YES;
        }
      } else {
        pid_invalid = YES;
      }
    }
    if (pid_invalid) continue;
    BOOL is_dock = NO;
    if (dock_pid > 0 && has_pid) {
      is_dock = (win_pid == dock_pid);
    } else {
      id owner = info[owner_key];
      is_dock = ([owner isKindOfClass:[NSString class]] && [(NSString *)owner isEqualToString:@"Dock"]);
    }
    if (!is_dock) continue;
    id layer_obj = info[layer_key];
    if (![layer_obj isKindOfClass:[NSNumber class]] ||
        CFGetTypeID((__bridge CFTypeRef)layer_obj) == CFBooleanGetTypeID())
      continue;
    double layer_d = [layer_obj doubleValue];
    if (!isfinite(layer_d) || (layer_d != 18.0 && layer_d != 20.0)) continue;
    int layer = (int)layer_d;
    CGRect rect = CGRectZero;
    if (!mac_outside_cg_dict_cg_rect(info, &rect)) continue;
    if (rect.size.width < kMinScreenW || rect.size.height < kMinScreenH) continue;
    MBMissionControlEntry entry = {rect, has_pid, win_pid};
    if (layer == 18) {
      if (!mac_mission_control_push_entry(&l18s, stack_l18, &l18_count, &l18_cap, entry)) {
        ok = NO;
        break;
      }
    } else {
      if (!mac_mission_control_push_entry(&l20s, stack_l20, &l20_count, &l20_cap, entry)) {
        ok = NO;
        break;
      }
    }
  }
  if (ok && l18_count > 0 && l20_count >= 2) {
    for (size_t i = 0; i < l18_count && !active; i++) {
      MBMissionControlEntry c = l18s[i];
      int matches = 0;
      for (size_t j = 0; j < l20_count; j++) {
        MBMissionControlEntry w = l20s[j];
        if (c.has_pid != w.has_pid) continue;
        if (c.has_pid && c.pid != w.pid) continue;
        if (mac_mission_control_rects_close(c.rect, w.rect)) {
          matches++;
          if (matches >= 2) {
            active = YES;
            break;
          }
        }
      }
    }
  }
  if (l18s != stack_l18) free(l18s);
  if (l20s != stack_l20) free(l20s);
  if (ok && out_active) *out_active = active;
  return ok;
}

static pid_t mac_mission_control_dock_pid(void) {
  if (mac_mission_control_dock_pid_fn) return mac_mission_control_dock_pid_fn();
  if (!mac_mission_control_dock_app || mac_mission_control_dock_app.terminated) {
    NSArray<NSRunningApplication *> *apps =
        [NSRunningApplication runningApplicationsWithBundleIdentifier:@"com.apple.dock"];
    mac_mission_control_dock_app = apps.firstObject;
  }
  return mac_mission_control_dock_app ? mac_mission_control_dock_app.processIdentifier : 0;
}

static BOOL mac_mission_control_app_hidden(void) {
  return mac_mission_control_app_hidden_fn ? mac_mission_control_app_hidden_fn() : (NSApp != nil && NSApp.isHidden);
}

static BOOL mac_mission_control_read_active(BOOL *out_active) {
  CFArrayRef list = mac_mission_control_cg_window_info_fn
                        ? mac_mission_control_cg_window_info_fn(kCGWindowListOptionOnScreenOnly, kCGNullWindowID)
                        : CGWindowListCopyWindowInfo(kCGWindowListOptionOnScreenOnly, kCGNullWindowID);
  if (!list) return NO;
  BOOL active = NO;
  BOOL ok = mac_mission_control_classify_windows((__bridge NSArray *)list, mac_mission_control_dock_pid(), &active);
  CFRelease(list);
  if (ok && out_active) *out_active = active;
  return ok;
}

static BOOL mac_mission_control_eligible(MBWinSlot *slot) {
  return slot && slot.win && !slot.embedded && !slot.overlay && (slot.panel || slot.noActivate);
}

static BOOL mac_mission_control_watched(MBWinSlot *slot) {
  return !mac_mission_control_app_hidden() && mac_mission_control_eligible(slot) && !slot.hiddenByApp &&
         !slot.closing && slot.win.isVisible && !slot.win.isMiniaturized && !slot.view.held;
}

static BOOL mac_mission_control_has_eligible_panel(void) {
  __block BOOL found = NO;
  for_each_live_win_slot(^(NSNumber *k, MBWinSlot *slot) {
    (void)k;
    if (found) return;
    if (mac_mission_control_eligible(slot)) found = YES;
  });
  return found;
}

static void mac_mission_control_attach_window(MBWinSlot *slot) {
  if (!mac_mission_control_eligible(slot) || slot.missionControlObservedWin) return;
  if (!mac_mission_control_vis_observer) mac_mission_control_vis_observer = [MBMissionControlVisibilityObserver new];
  NSWindow *w = slot.win;
  slot.missionControlObservedWin = w;
  [w addObserver:mac_mission_control_vis_observer
      forKeyPath:@"visible"
         options:NSKeyValueObservingOptionNew
         context:kMBMissionControlVisCtx];
}

static void mac_mission_control_detach_window(MBWinSlot *slot) {
  if (!slot) return;
  NSWindow *w = slot.missionControlObservedWin;
  if (!w) return;
  slot.missionControlObservedWin = nil;
  if (mac_mission_control_vis_observer) {
    [w removeObserver:mac_mission_control_vis_observer forKeyPath:@"visible" context:kMBMissionControlVisCtx];
  }
}

static void mac_mission_control_handle_app_notification(NSNotificationName name);

static void mac_mission_control_remove_app_observers(void) {
  if (!mac_mission_control_app_observers) return;
  NSNotificationCenter *nc = NSNotificationCenter.defaultCenter;
  for (id obs in mac_mission_control_app_observers) [nc removeObserver:obs];
  mac_mission_control_app_observers = nil;
}

static void mac_mission_control_sync_app_observers(void) {
  if (mac_terminated || !mac_mission_control_has_eligible_panel()) {
    mac_mission_control_remove_app_observers();
    return;
  }
  if (mac_mission_control_app_observers) return;
  NSNotificationCenter *nc = NSNotificationCenter.defaultCenter;
  NSMutableArray *arr = [NSMutableArray arrayWithCapacity:3];
  NSArray<NSNotificationName> *names = @[
    NSApplicationDidHideNotification,
    NSApplicationDidUnhideNotification,
    NSApplicationDidBecomeActiveNotification,
  ];
  for (NSNotificationName name in names) {
    id obs = [nc addObserverForName:name object:nil queue:nil usingBlock:^(NSNotification *n) {
      (void)n;
      mac_mission_control_handle_app_notification(name);
    }];
    if (obs) [arr addObject:obs];
  }
  mac_mission_control_app_observers = arr.count > 0 ? arr : nil;
}

static BOOL mac_mission_control_has_visible_panel(void) {
  if (mac_mission_control_app_hidden()) return NO;
  __block BOOL found = NO;
  for_each_live_win_slot(^(NSNumber *k, MBWinSlot *slot) {
    (void)k;
    if (found) return;
    if (mac_mission_control_watched(slot)) found = YES;
  });
  return found;
}

static void mac_mission_control_stop_timer(void) {
  mac_mission_control_generation++;
  if (mac_mission_control_timer) {
    dispatch_source_cancel(mac_mission_control_timer);
    mac_mission_control_timer = nil;
  }
  mac_mission_control_baseline_set = NO;
  mac_mission_control_active = NO;
  mac_mission_control_dock_app = nil;
}

static void mac_mission_control_apply_sample(BOOL active) {
  if (!mac_mission_control_baseline_set) {
    mac_mission_control_baseline_set = YES;
    mac_mission_control_active = active;
    return;
  }
  if (active == mac_mission_control_active) return;
  mac_mission_control_active = active;
  say_system(@{@"mission_control" : @{@"active" : @(active)}});
}

static void mac_mission_control_poll_tick(uint64_t generation) {
  if (mac_terminated || !mac_mission_control_timer || generation != mac_mission_control_generation) return;
  if (!mac_mission_control_has_visible_panel()) {
    mac_mission_control_stop_timer();
    return;
  }
  BOOL active = NO;
  if (!mac_mission_control_read_active(&active)) return;
  if (mac_terminated || !mac_mission_control_timer || generation != mac_mission_control_generation) return;
  mac_mission_control_apply_sample(active);
}

static void mac_mission_control_sync_timer(void) {
  mac_mission_control_sync_app_observers();
  if (mac_terminated || !mac_mission_control_has_visible_panel()) {
    mac_mission_control_stop_timer();
    return;
  }
  if (mac_mission_control_timer) return;
  uint64_t generation = ++mac_mission_control_generation;
  mac_mission_control_baseline_set = NO;
  mac_mission_control_active = NO;
  dispatch_source_t timer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, dispatch_get_main_queue());
  if (!timer) return;
  mac_mission_control_timer = timer;
  dispatch_source_set_event_handler(timer, ^{
    mac_mission_control_poll_tick(generation);
  });
  dispatch_source_set_timer(timer, dispatch_time(DISPATCH_TIME_NOW, (int64_t)MAC_MISSION_CONTROL_INTERVAL_NS),
                            MAC_MISSION_CONTROL_INTERVAL_NS, MAC_MISSION_CONTROL_LEEWAY_NS);
  dispatch_activate(timer);
  // Take the initial baseline synchronously so entering Mission Control within the first 80 ms still fires the edge.
  BOOL baseline = NO;
  if (mac_mission_control_read_active(&baseline) &&
      !mac_terminated && mac_mission_control_timer == timer && generation == mac_mission_control_generation) {
    mac_mission_control_apply_sample(baseline);
  }
}

static void mac_mission_control_handle_app_notification(NSNotificationName name) {
  if ([name isEqualToString:NSApplicationDidHideNotification]) {
    mac_mission_control_stop_timer();
  } else if ([name isEqualToString:NSApplicationDidUnhideNotification] ||
             [name isEqualToString:NSApplicationDidBecomeActiveNotification]) {
    mac_mission_control_sync_timer();
  }
}

// Whether window `wid` is kept out of what is captured of the screen (@hostapi.window_set_exclude_from_capture: as
// window_open_id's "excludeFromCapture", at any time): its sharing none, or read only again as AppKit makes a window,
// and display_capture_* leaving it out (excludeFromCapture). The first window's said before mb_host_run makes it: kept
// (first_exclude_capture_said) and put as it is made, before it is shown. 0 for an embedded view or no window.
// The sharing type is read back after it is put: newer AppKit (macOS 27.3) keeps a window whose sharing was none at
// none when read only is asked again, so excludeFromCapture follows what AppKit kept and a refused release says 0.
static int first_exclude_capture_said = -1;  // -1 nothing said
static void mac_streams_refilter(void);
static BOOL mac_apply_exclude_capture(MBWinSlot *slot, BOOL exclude) {
  slot.win.sharingType = exclude ? NSWindowSharingNone : NSWindowSharingReadOnly;
  BOOL actual = (slot.win.sharingType == NSWindowSharingNone);
  slot.excludeFromCapture = actual;
  mac_streams_refilter();
  return actual == exclude;
}
int32_t mb_host_window_set_exclude_from_capture(int32_t wid, int32_t exclude) {
  if (wid < 0) return 0;
  // (the first window not made yet: the run not begun, no window of it; once it has begun, a first window closed is
  // gone, not to be)
  if (wid == 0 && !host_run_started && !win_slots && !embed_mode) {
    first_exclude_capture_said = exclude ? 1 : 0;
    return 1;
  }
  MBWinSlot *slot = win_slots ? win_slot_of(wid) : nil;
  if (!slot || !slot.win || slot.embedded || slot.overlay) return 0;
  return mac_apply_exclude_capture(slot, exclude ? YES : NO) ? 1 : 0;
}

void mb_host_window_set_hit_rects(int32_t wid, const double *rects, int32_t count) {
  if (wid < 0 || !win_slots) return;
  MBWinSlot *slot = win_slot_of(wid);
  if (!slot || slot.overlay) return;
  if (slot.embedded) {
    (void)mb_hit_rects_set(&slot->hitRects, rects, count);
    if (!slot->hitRects.active) {
      mac_embed_hit_clear_drag(slot);
      slot.hitPassiveHovered = NO;
    }
    return;
  }
  if (!slot.win) return;
  (void)mb_hit_rects_set(&slot->hitRects, rects, count);
  if (!slot->hitRects.active) {
    slot.hitDragActive = NO;
    slot.hitPassiveHovered = NO;
  }
  mac_apply_slot_mouse_passthrough(slot, [NSEvent mouseLocation]);
  mac_hit_rects_sync_monitors();
}

#import "mac_display_stream.h"

// The windows of the app a display stream owned by window `owner` still sees (mac_stream_keep): each of its windows
// AppKit has numbered but those kept out of capture (either exclusion flag or a window whose sharing is none),
// the owner's own (an overlay showing the stream never sees itself) and the run's own closed. Windows of the app's not
// given here (one opened after) stay out of the stream until mac_streams_refilter gives them.
static NSSet<NSNumber *> *mac_stream_kept_windows(int32_t owner) {
  NSMutableSet<NSNumber *> *kept = [NSMutableSet set];
  NSMutableSet<NSNumber *> *out = [NSMutableSet set];
  for_each_live_win_slot(^(NSNumber *k, MBWinSlot *slot) {
    if (slot.win && slot.win.windowNumber > 0 &&
        (slot.excludeFromCapture || slot.excludeFromOwnCapture || k.intValue == owner))
      [out addObject:@(slot.win.windowNumber)];
  });
  for (NSWindow *w in NSApp.windows) {
    if (w.windowNumber <= 0 || w.sharingType == NSWindowSharingNone) continue;
    // (a window of the run's own whose slot is gone: closing, or closed and not yet let go)
    if (([w isKindOfClass:MBWindow.class] || [w isKindOfClass:MBPanel.class]) && !slot_of_window(w)) continue;
    NSNumber *n = @(w.windowNumber);
    if (![out containsObject:n]) [kept addObject:n];
  }
  return kept;
}

// Runtime-loaded ScreenCaptureKit protocols (zero link-time ScreenCaptureKit.framework dependency;
// compiles cleanly with -mmacosx-version-min=13.0 and runs single-frame capture on macOS 14.0+).
@protocol MBSCDisplay <NSObject>
@property(readonly) CGDirectDisplayID displayID;
@property(readonly) NSInteger width;
@property(readonly) NSInteger height;
@end

@protocol MBSCWindow <NSObject>
@property(readonly) CGWindowID windowID;
@end

@protocol MBSCShareableContent <NSObject>
@property(readonly) NSArray<id<MBSCDisplay>> *displays;
@property(readonly) NSArray<id<MBSCWindow>> *windows;
+ (void)getShareableContentExcludingDesktopWindows:(BOOL)excludeDesktopWindows
                               onScreenWindowsOnly:(BOOL)onScreenWindowsOnly
                                 completionHandler:(void (^)(id<MBSCShareableContent> content, NSError *error))handler;
@end

@protocol MBSCContentFilter <NSObject>
- (instancetype)initWithDisplay:(id<MBSCDisplay>)display
               excludingWindows:(NSArray<id<MBSCWindow>> *)excluded;
@end

@protocol MBSCStreamConfiguration <NSObject>
@property(nonatomic, assign) size_t width;
@property(nonatomic, assign) size_t height;
@property(nonatomic, assign) OSType pixelFormat;
@property(nonatomic, assign) BOOL scalesToFit;
@property(nonatomic, assign) BOOL showsCursor;
@property(nonatomic, assign) BOOL capturesAudio;
@end

@protocol MBSCScreenshotManager <NSObject>
+ (void)captureImageWithFilter:(id<MBSCContentFilter>)filter
                 configuration:(id<MBSCStreamConfiguration>)config
             completionHandler:(void (^)(CGImageRef image, NSError *error))handler;
@end

void mb_host_display_capture_stream_prewarm(void) {}

int32_t mb_host_display_capture_stream_supported(void) {
  if (looked_at_run() || invar_getenv("INVAR_SCRIPT") || invar_getenv("INVAR_DRIVE") || invar_getenv("INVAR_DRIVE_B64")) return 0;
  return mb_host_layer_supported() ? 1 : 0;
}

int32_t mb_host_display_capture_stream_start(int32_t wid, int32_t layer, int32_t fps, int32_t dim, int32_t mips) {
  if (wid < -1 || layer <= 0 || fps <= 0 || dim < 0) return 0;
  if (looked_at_run() || invar_getenv("INVAR_SCRIPT") || invar_getenv("INVAR_DRIVE") || invar_getenv("INVAR_DRIVE_B64")) return 0;
  int32_t owner = wid < 0 ? win_active : wid;
  if (!win_slot_of(owner).win) return 0;
  if (!mb_host_layer_supported()) return 0;
  mac_stream_keep = mac_stream_kept_windows;
  NSScreen *screen = wid < 0 ? mac_screen_at_cursor() : mac_screen_for_wid(wid);
  CGDirectDisplayID did = [screen.deviceDescription[@"NSScreenNumber"] unsignedIntValue];
  if (!did) return 0;
  CGFloat scale = screen.backingScaleFactor;
  int32_t w = 0, h = 0;
  if (!mb_capture_fit_dims((int)llround(screen.frame.size.width * scale),
                           (int)llround(screen.frame.size.height * scale), dim, &w, &h)) return 0;
  mac_capture_init();
  for (int i = 0; i < MB_CAPTURE_MAX_INFLIGHT; i++) {
    mb_capture_slot *slot = &mac_captures.slots[i];
    if (slot->active && !slot->cancelled && slot->layer_id == layer) return 0;
  }
  return mac_stream_begin(owner, layer, did, w, h, fps, mips);
}

static void mac_display_capture_post_result(int32_t req_id, int32_t layer_id, int ok, int32_t w, int32_t h) {
  say_system(@{
    @"display_capture" : @{
      @"id" : @(req_id),
      @"layer" : @(layer_id),
      @"ok" : ok ? @YES : @NO,
      @"w" : @(ok ? w : 0),
      @"h" : @(ok ? h : 0),
    }
  });
}

static int32_t mac_display_capture_screen(NSScreen *scr, int32_t layer_id, int32_t max_dim) {
  if (!scr || layer_id <= 0 || max_dim < 0 || mac_stream_for_layer(layer_id)) return 0;
  if (looked_at_run() || invar_getenv("INVAR_SCRIPT") || invar_getenv("INVAR_DRIVE") || invar_getenv("INVAR_DRIVE_B64")) return 0;
  if (!mb_host_layer_supported()) return 0;
  if (!CGPreflightScreenCaptureAccess()) return 0;
  NSNumber *scr_num = scr.deviceDescription[@"NSScreenNumber"];
  CGDirectDisplayID target_did = scr_num ? (CGDirectDisplayID)[scr_num unsignedIntValue] : kCGNullDirectDisplay;
  if (target_did == kCGNullDirectDisplay) return 0;
  double scale = scr.backingScaleFactor > 0.0 ? scr.backingScaleFactor : 1.0;
  int32_t fallback_w = (int32_t)llround(scr.frame.size.width * scale);
  int32_t fallback_h = (int32_t)llround(scr.frame.size.height * scale);

  // Snapshot per-display backing scales and window numbers excluded from this app's captures on main thread.
  NSMutableDictionary<NSNumber *, NSNumber *> *screen_scales = [NSMutableDictionary new];
  for (NSScreen *s in NSScreen.screens) {
    NSNumber *sn = s.deviceDescription[@"NSScreenNumber"];
    if (sn) {
      double sc = s.backingScaleFactor > 0.0 ? s.backingScaleFactor : 1.0;
      screen_scales[sn] = @(sc);
    }
  }
  NSMutableSet<NSNumber *> *excluded_win_ids = [NSMutableSet new];
  if (win_slots) {
    for (NSNumber *k in win_slots) {
      MBWinSlot *s = win_slots[k];
      if (s && (s.excludeFromCapture || s.excludeFromOwnCapture) && s.win && s.win.windowNumber > 0) {
        [excluded_win_ids addObject:@((uint32_t)s.win.windowNumber)];
      }
    }
  }

  static dispatch_once_t sck_once;
  static Class sc_content_cls = Nil;
  static Class sc_filter_cls = Nil;
  static Class sc_cfg_cls = Nil;
  static Class sc_shot_cls = Nil;
  dispatch_once(&sck_once, ^{
    (void)dlopen("/System/Library/Frameworks/ScreenCaptureKit.framework/ScreenCaptureKit", RTLD_LAZY);
    sc_content_cls = NSClassFromString(@"SCShareableContent");
    sc_filter_cls = NSClassFromString(@"SCContentFilter");
    sc_cfg_cls = NSClassFromString(@"SCStreamConfiguration");
    sc_shot_cls = NSClassFromString(@"SCScreenshotManager");
  });
  if (!sc_content_cls || !sc_filter_cls || !sc_cfg_cls || !sc_shot_cls) return 0;
  if (![sc_content_cls respondsToSelector:@selector(getShareableContentExcludingDesktopWindows:onScreenWindowsOnly:completionHandler:)] ||
      ![sc_shot_cls respondsToSelector:@selector(captureImageWithFilter:configuration:completionHandler:)]) {
    return 0;
  }

  mac_capture_init();
  int32_t req_id = mb_capture_inflight_begin(&mac_captures, layer_id);
  if (req_id <= 0) return 0;

  [(id<MBSCShareableContent>)sc_content_cls
      getShareableContentExcludingDesktopWindows:NO
                             onScreenWindowsOnly:YES
                               completionHandler:^(id<MBSCShareableContent> content, NSError *err) {
    if (err || !content || content.displays.count == 0) {
      dispatch_async(dispatch_get_main_queue(), ^{
        int32_t slot_lid = 0;
        (void)mb_capture_inflight_finish(&mac_captures, req_id, &slot_lid);
        mac_display_capture_post_result(req_id, layer_id, 0, 0, 0);
      });
      return;
    }
    id<MBSCDisplay> chosen = nil;
    for (id<MBSCDisplay> d in content.displays) {
      if (d.displayID == target_did) {
        chosen = d;
        break;
      }
    }
    if (!chosen) chosen = content.displays.firstObject;
    NSMutableArray<id<MBSCWindow>> *excl_wins = [NSMutableArray new];
    if (excluded_win_ids.count > 0) {
      for (id<MBSCWindow> cw in content.windows) {
        if ([excluded_win_ids containsObject:@((uint32_t)cw.windowID)]) {
          [excl_wins addObject:cw];
        }
      }
    }
    id<MBSCContentFilter> filter =
        [(id<MBSCContentFilter>)[sc_filter_cls alloc] initWithDisplay:chosen excludingWindows:excl_wins];
    NSNumber *chosen_sc_num = screen_scales[@((uint32_t)chosen.displayID)];
    double chosen_scale = (chosen_sc_num && [chosen_sc_num doubleValue] > 0.0) ? [chosen_sc_num doubleValue] : scale;
    int32_t src_w = (int32_t)llround((double)chosen.width * chosen_scale);
    int32_t src_h = (int32_t)llround((double)chosen.height * chosen_scale);
    if (src_w <= 0 || src_h <= 0) {
      src_w = fallback_w;
      src_h = fallback_h;
    }
    int32_t dst_w = 0, dst_h = 0;
    if (!filter || !mb_capture_fit_dims(src_w, src_h, max_dim, &dst_w, &dst_h)) {
      dispatch_async(dispatch_get_main_queue(), ^{
        int32_t slot_lid = 0;
        (void)mb_capture_inflight_finish(&mac_captures, req_id, &slot_lid);
        mac_display_capture_post_result(req_id, layer_id, 0, 0, 0);
      });
      return;
    }
    id<MBSCStreamConfiguration> cfg = [sc_cfg_cls new];
    cfg.width = (size_t)dst_w;
    cfg.height = (size_t)dst_h;
    cfg.pixelFormat = (OSType)0x42475241u;  // 'BGRA'
    cfg.scalesToFit = YES;
    cfg.showsCursor = NO;
    if ([cfg respondsToSelector:@selector(setCapturesAudio:)]) cfg.capturesAudio = NO;

    [(id<MBSCScreenshotManager>)sc_shot_cls
        captureImageWithFilter:filter
                 configuration:cfg
             completionHandler:^(CGImageRef img, NSError *shot_err) {
      uint8_t *bgra = NULL;
      int32_t pw = 0, ph = 0;
      if (img && !shot_err) {
        int32_t iw = (int32_t)CGImageGetWidth(img);
        int32_t ih = (int32_t)CGImageGetHeight(img);
        if (mb_capture_fit_dims(iw, ih, max_dim, &pw, &ph)) {
          size_t bpr = (size_t)pw * 4u;
          size_t total = bpr * (size_t)ph;
          bgra = (uint8_t *)malloc(total);
          if (bgra) {
            // Pre-fill opaque black BGRA (0, 0, 0, 255) so NoneSkipFirst / BGRX sources end with A=255.
            uint32_t *px32 = (uint32_t *)bgra;
            size_t n_px = (size_t)pw * (size_t)ph;
            for (size_t i = 0; i < n_px; i++) px32[i] = 0xFF000000u;
            CGColorSpaceRef cs = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
            CGContextRef cg_ctx =
                CGBitmapContextCreate(bgra, (size_t)pw, (size_t)ph, 8, bpr, cs,
                                      kCGImageAlphaPremultipliedFirst | kCGBitmapByteOrder32Little);
            if (cs) CGColorSpaceRelease(cs);
            if (cg_ctx) {
              CGContextDrawImage(cg_ctx, CGRectMake(0.0, 0.0, (CGFloat)pw, (CGFloat)ph), img);
              CGContextRelease(cg_ctx);
              mb_capture_force_opaque_bgra(bgra, pw, ph, (int32_t)bpr);
            } else {
              free(bgra);
              bgra = NULL;
              pw = ph = 0;
            }
          }
        }
      }
      dispatch_async(dispatch_get_main_queue(), ^{
        int32_t slot_lid = 0;
        int live = mb_capture_inflight_finish(&mac_captures, req_id, &slot_lid);
        int uploaded = 0;
        if (live && bgra && pw > 0 && ph > 0) {
          uploaded = mb_render_layer_upload_bgra(layer_id, pw, ph, bgra, pw * 4);
        }
        free(bgra);
        mac_display_capture_post_result(req_id, layer_id, uploaded != 0, pw, ph);
      });
    }];
  }];
  return req_id;
}

int32_t mb_host_display_capture(int32_t wid, int32_t layer_id, int32_t max_dim) {
  if (wid < 0 || layer_id <= 0 || max_dim < 0) return 0;
  return mac_display_capture_screen(mac_screen_for_wid(wid), layer_id, max_dim);
}

int32_t mb_host_display_capture_at_cursor(int32_t layer_id, int32_t max_dim) {
  if (layer_id <= 0 || max_dim < 0) return 0;
  return mac_display_capture_screen(mac_screen_at_cursor(), layer_id, max_dim);
}

// Never enter the app's frame callback from the handler that opens or reopens the window.
static void request_held_frame(MBView *v) {
  __weak MBView *seen = v;
  if (settle) [v requestFrame];
  else
    dispatch_async(dispatch_get_main_queue(), ^{
      BOOL main = seen.wid == 0 && main_starting && !window_hidden && !sleep_holds_links() &&
                  (window_to_show || !main_presented);
      if (seen.window && (seen.held || main)) {
        frame_late = 0;
        seen.lastTick = -1.0;
        [seen drawFrame];
      }
    });
}

void mb_host_window_set_visible(int32_t wid, int32_t visible) {
  if (wid == 0) {
    if (visible) mb_host_window_show();
    else mb_host_window_hide();
    return;
  }
  MBWinSlot *slot = win_slot_of(wid);
  if (!slot || !slot.win || slot.overlay) return;
  if (!visible) {
    slot.hiddenByApp = YES;
    slot.revealing = NO;
    slot.revealUntil = 0;
    slot.wantsKeyNoActivate = NO;
    slot.hitDragActive = NO;
    slot.hitPassiveHovered = NO;
    mb_non_mod_keys_clear(&slot->physNonModKeys);
    mb_views_set_window_visible(wid, 0);
    hide_window_safely(slot.win, slot, NO);
    if (slot.view.held && !slot.hideAfterFullScreenExit) {
      slot.view.held = NO;
      slot.activateOnReveal = NO;
      mac_apply_slot_mouse_passthrough(slot, [NSEvent mouseLocation]);
      slot.win.alphaValue = 1;
    }
    mac_hit_rects_sync_monitors();
    mac_outside_disarm(slot);
    mac_mission_control_sync_timer();
    return;
  }
  slot.hiddenByApp = NO;
  slot.revealing = YES;
  slot_revealed(slot);
  cancel_pending_hide(slot);
  front_gen++;
  // (a window of the run's own shown while the first is in the tray: the app back in the Dock first; a panel leaves it
  // out)
  if (!slot.panel && !slot.embedded) mac_tray_promote();
  mac_slot_appearance_refresh(slot);
  if (slot.view.held) {
    // Non-reentrant reveal: let the view's own frame pass run held_shown().
    mac_apply_slot_level(slot);
    [slot.win orderFront:nil];
    [slot.view requestFrame];
    return;
  }
  // An ordered-out window can still carry its last drawable, even from a different appearance.
  // Keep it transparent and click-through until the new frame commits, just as on open.
  if (!slot.embedded && slot.view && !slot.win.visible && !slot.win.miniaturized) {
    slot.activateOnReveal = !slot.panel && !slot.noActivate;
    slot.view.held = YES;
    slot.win.alphaValue = 0;
    slot.win.ignoresMouseEvents = YES;
    mac_apply_slot_level(slot);
    [slot.win orderFront:nil];
    request_held_frame(slot.view);
    return;
  }
  mb_views_set_window_visible(wid, 1);
  mac_apply_slot_level(slot);
  if (slot.panel) {
    if (slot.noActivate) {
      [slot.win orderFrontRegardless];
    } else {
      [slot.win makeKeyAndOrderFront:nil];
      if (mac_slot_may_focus(slot)) [slot.win makeFirstResponder:slot.view];
    }
    tray_panel_shown(slot);
  } else {
    if (slot.win.miniaturized) [slot.win deminiaturize:nil];
    if (slot.noActivate) {
      [slot.win orderFrontRegardless];
    } else {
      [slot.win makeKeyAndOrderFront:nil];
      [NSApp activateIgnoringOtherApps:YES];
    }
  }
  if (!slot.embedded && slot->hitRects.active) mac_apply_slot_mouse_passthrough(slot, [NSEvent mouseLocation]);
  mac_hit_rects_sync_monitors();
  mac_outside_arm(slot);
  mac_mission_control_sync_timer();
  mac_streams_refilter();
  [slot.view requestFrame];
  tell_state();
}

static void window_shown_now(void) {
  NSWindow *w = the_view.window;
  if (!window_to_show || window_shown || window_hidden || !w) return;
  if (main_starting && !main_presented) {
    // A show requested in the frame callback may have had no drawable submitted in that frame.
    [the_view requestFrame];
    return;
  }
  window_shown = YES;
  MBWinSlot *slot0 = win_slot_of(0);
  slot_revealed(slot0);
  if (slot0) mac_apply_slot_mouse_passthrough(slot0, [NSEvent mouseLocation]);
  else w.ignoresMouseEvents = NO;
  w.alphaValue = 1;
  if (main_starting) {
    main_starting = NO;
    [w makeKeyAndOrderFront:nil];
    [w makeFirstResponder:(slot0.view ?: the_view)];
    mb_views_set_window_visible(0, 1);
    if (slot0.activateOnReveal) [NSApp activateIgnoringOtherApps:YES];
  }
  mac_primary_capture_initial_normal(slot0);
  mac_hit_rects_sync_monitors();
  mac_streams_refilter();
}

// Whether the window's buttons are in the app's top row now (an inset window, not full screen nor going there).
int32_t mb_host_window_inset(void) {
  MBWinSlot *slot = slot_now();
  return slot.inset && slot.win && !slot.fullScreenOn ? 1 : 0;
}

// Whether the window fills the screen now or is going to (@hostapi.full_screen), and made to or back (as its green
// button does).
int32_t mb_host_full_screen(void) {
  MBWinSlot *slot = slot_now();
  return slot.win && slot.fullScreenOn ? 1 : 0;
}

// The window's buttons moved to `by` lower than centred on the app's top row's first 44 (@hostapi.window_buttons_down),
// from where they are, over `ms` on a Move's way (Invar's Ease::Move: a critically damped spring's, move_k 7.4), each
// display frame their title bar laid out again as AppKit lays it out itself (full_screen_going's). At once where there
// is no way to see them go: `ms` none, the window not on the screen or held out of sight as it opens. The window in
// place's buttons, their move its own (MBWinSlot's buttons*).
static void buttons_tile(MBWinSlot *slot) {
  NSView *frame = slot.win.contentView.superview;
  SEL tile = NSSelectorFromString(@"_tileTitlebarAndRedisplay:");
  if (slot.inset && !slot.fullScreenOn && [frame respondsToSelector:tile])
    ((void (*)(id, SEL, BOOL))objc_msgSend)(frame, tile, YES);
}

static double buttons_way(double t) {
  if (t <= 0) return 0;
  if (t >= 1) return 1;
  double k = 7.4, x = k * t;
  return (1 - (1 + x) * exp(-x)) / (1 - (1 + k) * exp(-k));
}

// (one window's move: the slot not held by it, its link let go as the window closes)
@interface MBButtonsMove : NSObject
@property(nonatomic, weak) MBWinSlot *slot;
@end
@implementation MBButtonsMove
- (void)tick:(id<MBDisplayLink>)link {
  MBWinSlot *slot = self.slot;
  if (!slot) {
    [link invalidate];
    return;
  }
  double t = (MB_HOST_MEDIA_TIME() - slot.buttonsT0) * 1000 / slot.buttonsMs;
  slot.buttonsDown = slot.buttonsFrom + (slot.buttonsTo - slot.buttonsFrom) * buttons_way(t);
  if (t >= 1) {
    slot.buttonsDown = slot.buttonsTo;
    [link invalidate];
    slot.buttonsLink = nil;
  }
  buttons_tile(slot);
}
@end

// (every window's spring of its buttons ended where it was going: its link let go with the rest, rebind_all_links)
static void finish_buttons_move(void) {
  for_each_live_win_slot(^(NSNumber *k, MBWinSlot *slot) {
    (void)k;
    if (!slot.buttonsLink) return;
    slot.buttonsDown = slot.buttonsTo;
    [slot.buttonsLink invalidate];
    slot.buttonsLink = nil;
    buttons_tile(slot);
  });
}

static void buttons_down_of(MBWinSlot *slot, double by, double ms);

void mb_host_window_buttons_down(double by, double ms) { buttons_down_of(slot_now(), by, ms); }

// The same of window `wid` of the run, by its id, whichever window is in place as it is told: nothing for one that is
// none (closed, or never opened).
void mb_host_window_buttons_down_for(int32_t wid, double by, double ms) { buttons_down_of(win_slot_of(wid), by, ms); }

static void buttons_down_of(MBWinSlot *slot, double by, double ms) {
  if (!slot || slot.overlay) return;
  if (by == slot.buttonsTo && (slot.buttonsLink || slot.buttonsDown == by)) return;
  NSWindow *w = slot.win;
  [slot.buttonsLink invalidate];
  slot.buttonsLink = nil;
  slot.buttonsTo = by;
  BOOL held = slot.wid == 0 ? window_held && !window_shown : slot.view.held;
  if (ms <= 0 || !w || !w.visible || sleep_holds_links() || held) {
    slot.buttonsDown = by;
    buttons_tile(slot);
    return;
  }
  MBButtonsMove *mover = [MBButtonsMove new];
  mover.slot = slot;
  slot.buttonsFrom = slot.buttonsDown;
  slot.buttonsT0 = MB_HOST_MEDIA_TIME();
  slot.buttonsMs = ms;
  slot.buttonsLink = MB_MAKE_DISPLAY_LINK(slot.view, mover, @selector(tick:));
  [slot.buttonsLink addToRunLoop:NSRunLoop.mainRunLoop forMode:NSRunLoopCommonModes];
}

void mb_host_set_full_screen(int32_t on) {
  MBWinSlot *slot = slot_now();
  NSWindow *w = slot.win;
  if (!w || !slot) return;
  if (on != 0) {
    cancel_pending_hide(slot);
    if (slot.fullScreenEntering) return;
    if (!slot.fullScreenOn) [w toggleFullScreen:nil];
    return;
  }
  if (slot.fullScreenEntering || slot.fullScreenExiting || slot.hideAfterFullScreenExit) return;
  if (slot.fullScreenOn) {
    // Only pre-mark exiting when AppKit already reports NSWindowStyleMaskFullScreen so a
    // silently ignored toggleFullScreen: can never strand fullScreenExiting = YES.
    if (window_is_full_screen(w)) slot.fullScreenExiting = YES;
    [w toggleFullScreen:nil];
  }
}

// How round the system draws the window's corners (@hostapi.window_corner), in points: what AppKit's own frame of it
// says (16 on macOS 27, for a window with a title bar, one see-through over its content, one with a toolbar alike);
// where it says nothing, by the system's version (16 since macOS 26, 10 before). None filling the screen. A panel or
// borderless window has no frame of the system's: its own "cornerRadius" (mac_apply_slot_round), else square.
double mb_host_window_corner(void) {
  MBWinSlot *slot = slot_now();
  NSWindow *w = slot.win;
  if (!w || slot.fullScreenOn) return 0;
  if (slot.panel || slot.borderless) return slot.cornerRadius;
  if (slot.cachedWindowCornerValid) return slot.cachedWindowCorner;
  static SEL corner_sel = NULL;
  static dispatch_once_t corner_sel_once;
  dispatch_once(&corner_sel_once, ^{
    corner_sel = NSSelectorFromString(@"_cornerRadius");
  });
  double corner = -1.0;
  if ([w respondsToSelector:corner_sel]) {
    NSMethodSignature *sig = [w methodSignatureForSelector:corner_sel];
    if (sig && strcmp(sig.methodReturnType, @encode(CGFloat)) == 0) {
      NSInvocation *inv = [NSInvocation invocationWithMethodSignature:sig];
      inv.selector = corner_sel;
      inv.target = w;
      [inv invoke];
      CGFloat r = 0;
      [inv getReturnValue:&r];
      if (r >= 0 && r < 64) corner = r;
    }
  }
  if (corner < 0.0) {
    corner = NSProcessInfo.processInfo.operatingSystemVersion.majorVersion >= 26 ? 16 : 10;
  }
  slot.cachedWindowCorner = corner;
  slot.cachedWindowCornerValid = YES;
  return corner;
}

// Each corner (@hostapi.window_corner_at): all alike.
double mb_host_window_corner_at(int k) {
  (void)k;
  return mb_host_window_corner();
}

// The display's corner `k` where the window reaches it (@hostapi.display_corner_at): the window's frame's.
double mb_host_display_corner_at(int k) { return mb_host_window_corner_at(k); }

#include "file_drag_parse.h"

static NSArray<NSDraggingItem *> *mac_drag_items(const uint8_t *paths, int32_t count,
                                                 const uint8_t *png, int32_t size, NSPoint at) {
  NSImage *icon = png && size > 0 ? [[NSImage alloc] initWithData:[NSData dataWithBytes:png length:size]] : nil;
  NSMutableArray<NSDraggingItem *> *items = [NSMutableArray array];
  const char *p = (const char *)paths;
  for (int32_t i = 0; i < count; ++i, p += strlen(p) + 1) {
    NSString *path = [NSString stringWithUTF8String:p];
    if (![path hasPrefix:@"/"] || ![NSFileManager.defaultManager fileExistsAtPath:path]) continue;
    NSURL *url = [NSURL fileURLWithPath:path];
    NSDraggingItem *item = [[NSDraggingItem alloc] initWithPasteboardWriter:url];
    NSImage *image = icon.isValid ? icon : [NSWorkspace.sharedWorkspace iconForFile:path];
    NSSize s = image.size;
    CGFloat scale = 48 / MAX(1, MAX(s.width, s.height));
    NSRect frame = NSMakeRect(at.x - s.width * scale / 2, at.y - s.height * scale / 2,
                              s.width * scale, s.height * scale);
    [item setDraggingFrame:frame contents:image];
    [items addObject:item];
  }
  return items;
}

int32_t mb_host_start_file_drag(const uint8_t *paths_nul, int32_t paths_len, int32_t count,
                                const uint8_t *icon_png, int32_t icon_len) {
  MBView *view = the_view;
  NSEvent *event = down_event ?: file_drag_event;
  if (!view.window || !event || event.window != view.window || !mb_drag_paths_valid(paths_nul, paths_len, count)) return 0;
  NSPoint at = [view convertPoint:event.locationInWindow fromView:nil];
  NSArray *items = mac_drag_items(paths_nul, count, icon_png, icon_len, at);
  if (!items.count || ![view beginDraggingSessionWithItems:items event:event source:view]) return 0;
  down_event = file_drag_event = nil;
  return 1;
}

// The press under way drags the window (the app's top row: @hostapi.window_drag); the second of a double click there
// (the first the window's too), what the system's title bar does on a double click, as AppKit's frame does it for its
// own (fill, zoom, minimize or nothing, as set in the system's settings; the press's modifiers as there); where the
// frame has no such answer, by that setting read here.
void mb_host_window_drag(void) {
  NSWindow *w = the_view.window;
  NSEvent *e = down_event;
  if (!w || !e) return;
  down_dragged = true;
  if (e.clickCount >= 2 && last_down_dragged) {
    NSView *frame = w.contentView.superview;
    SEL own = NSSelectorFromString(@"_handlePossibleDoubleClickWithModifiers:");
    if ([frame respondsToSelector:own]) {
      ((BOOL (*)(id, SEL, NSUInteger))objc_msgSend)(frame, own,
                                                     e.modifierFlags & NSEventModifierFlagDeviceIndependentFlagsMask);
      return;
    }
    NSString *act = [[NSUserDefaults standardUserDefaults] stringForKey:@"AppleActionOnDoubleClick"];
    if ([act isEqualToString:@"Minimize"]) [w performMiniaturize:nil];
    else if (![act isEqualToString:@"None"]) [w performZoom:nil];
    return;
  }
  [w performWindowDragWithEvent:e];
}

// The window's own buttons, the app's to draw where the system draws none (@hostapi.window_zoomed, window_snap,
// window_snap_state): Windows' alone; the system's here. What they do, asked by the app (@hostapi.window_act: a button
// of its own, a shortcut): the window in place minimized into the Dock, zoomed or back as it was, closed as its close
// button closes it (windowShouldClose: first); an embedder's surface is the embedder's to do so with.
void mb_host_window_act(int32_t what) {
  MBWinSlot *slot = win_slot_of(win_active);
  NSWindow *w = slot ? slot.win : the_view.window;
  if (!w || (slot && (slot.embedded || slot.overlay)) || what < 1 || what > 3) return;
  // (done after the frame or the handler the app asked it in, as window op 3's close: never in the middle of drawing it)
  __weak NSWindow *ww = w;
  dispatch_async(dispatch_get_main_queue(), ^{
    NSWindow *x = ww;
    if (!x) return;
    if (what == 1) [x miniaturize:nil];
    else if (what == 2) [x zoom:nil];
    else [x performClose:nil];
  });
}
int32_t mb_host_window_zoomed(void) { return 0; }
void mb_host_window_snap(double x, double y, double w, double h) { (void)x, (void)y, (void)w, (void)h; }
int32_t mb_host_window_snap_state(void) { return 0; }

// The keys held now (@hostapi.mods_held), as a key's are told: shift 1, control 2, option 4, command 8.
int32_t mb_host_mods_held(void) {
  NSEventModifierFlags m = [NSEvent modifierFlags];
  return ((m & NSEventModifierFlagShift) ? 1 : 0) | ((m & NSEventModifierFlagControl) ? 2 : 0) |
         ((m & NSEventModifierFlagOption) ? 4 : 0) | ((m & NSEventModifierFlagCommand) ? 8 : 0);
}

// Physical non-modifier keys currently held down (@hostapi.non_mod_keys_held), independent of IME text consumption.
int32_t mb_host_non_mod_keys_held(void) {
  int32_t total = mb_non_mod_keys_count(&mac_orphan_non_mod_keys);
  for (NSNumber *k in win_slots) {
    MBWinSlot *slot = win_slots[k];
    if (slot) total += mb_non_mod_keys_count(&slot->physNonModKeys);
  }
  return total;
}

// Monotonic physical non-modifier key-down counter (@hostapi.non_mod_key_down_seq).
int32_t mb_host_non_mod_key_down_seq(void) {
  return mb_non_mod_seq_get(&mac_non_mod_key_down_seq);
}

// The number on the Dock's tile (@hostapi.set_badge): what waits for the person; 0 none.
void mb_host_set_badge(int32_t n) {
  NSString *label = n > 0 ? [NSString stringWithFormat:@"%d", n] : nil;
  if ([NSThread isMainThread]) {
    NSApp.dockTile.badgeLabel = label;
  } else {
    dispatch_async(dispatch_get_main_queue(), ^{ NSApp.dockTile.badgeLabel = label; });
  }
}

// The pointer's shape (@hostapi.set_cursor): 0 the arrow, 1 a hand, 2 the I-beam, 3 and 4 resizing sideways and up and
// down, 5 an open hand, 6 a closed one, 7 a crosshair, 8 what cannot be done, 9 and 10 resizing from a corner (top
// left or bottom right, top right or bottom left).
void mb_host_set_cursor(int32_t kind) {
  MBWinSlot *slot = slot_now();
  slot.cursorKind = kind;
  if (!slot.view || slot.view.canvasHovered) {
    [cursor_of(kind) set];
    return;
  }
  NSWindow *w = slot.view.window;
  BOOL topWin = w && w.isVisible && !w.isMiniaturized && !w.ignoresMouseEvents &&
                [NSWindow windowNumberAtPoint:NSEvent.mouseLocation belowWindowWithWindowNumber:0] == w.windowNumber;
  if (topWin && mac_point_on_canvas(slot.view, w.mouseLocationOutsideOfEventStream, NULL, NULL, NULL, NULL)) {
    [cursor_of(kind) set];
  }
}

// The system's own hover tip (@hostapi.system_tip, HTML's `title`): AppKit's tool tip of the window's view over the box
// (x, y, w, h: the view's points, from its top left, the view flipped), its words given by its owner as AppKit asks;
// "" none. Its delay, its place, its look and its going are AppKit's own; nothing here times or draws it. The box or
// the words changed, the old tool tip is taken away and a new one added: AppKit, adding one under a pointer resting in
// it, starts its own wait for it anew (so a tip moved from one box straight into the one beside it, or its words
// changed under a still pointer, is shown as the system shows any new one). Only public API: removeToolTip: and
// addToolTipRect:owner:userData:, the owner answering view:stringForToolTip:point:userData:. As AppKit does for any
// app, no tip shows while the app is not the active one (allowsToolTipsWhenApplicationIsInactive is left as it is).
// Checked by mac_tray_panel_test (20): what AppKit holds always; its showing where the session hands the view a real
// moved mouse (the app not active there, the test's own window alone set to show tips while inactive), else skipped.
@interface MBTipOwner : NSObject <NSViewToolTipOwner>
@property(nonatomic, copy) NSString *text;
@property(nonatomic) NSRect box;
@end
@implementation MBTipOwner
- (NSString *)view:(NSView *)view stringForToolTip:(NSToolTipTag)tag point:(NSPoint)point userData:(void *)data {
  (void)view, (void)tag, (void)point, (void)data;
  return self.text ?: @"";
}
@end

void mb_host_system_tip(const char *text, int64_t len, double x, double y, double w, double h) {
  MBWinSlot *slot = slot_now();
  MBView *v = slot.view;
  if (!slot || !v) return;
  NSString *words = (text && len > 0) ? [[NSString alloc] initWithBytes:text length:(NSUInteger)len
                                                                encoding:NSUTF8StringEncoding]
                                      : @"";
  if (!words) words = @"";
  NSRect box = NSMakeRect(x, y, w > 0 ? w : 0, h > 0 ? h : 0);
  MBTipOwner *owner = slot.tipOwner;
  if (slot.tipTag && owner && [owner.text isEqualToString:words] && NSEqualRects(owner.box, box)) return;
  if (slot.tipTag) {
    [v removeToolTip:slot.tipTag];
    slot.tipTag = 0;
  }
  if (!words.length || box.size.width <= 0 || box.size.height <= 0) {
    slot.tipOwner = nil;
    return;
  }
  // (a new owner each time: AppKit keeps none of the old tool tip's words to show for the new one)
  owner = [MBTipOwner new];
  owner.text = words;
  owner.box = box;
  slot.tipOwner = owner;
  slot.tipTag = [v addToolTipRect:box owner:owner userData:NULL];
}

// ---- The app's life on the Mac, and what the system says of it ----
// As a desktop app on macOS (Electron's): closing the window puts it away and the app goes on (its core,
// its notifications, the Dock's badge); the Dock's icon clicked, the app opened again or a notification brings it back;
// ⌘Q (the menu bar's 退出) quits. A program run bare
// (not an app's bundle: a developer's run, a script's, a test's) ends as its window closes, as before, and so does a
// window of the app's own (@hostapi.window_open: the program run again, beside this one). Said to the app
// on the system's channel (hostapi's system.pion): `shown` with how long it was away as the window comes back, and as
// the Mac wakes from sleep (a clock that counts the sleep, as iOS's and Android's); `network` as the default network
// becomes another one (Network's path monitor, as iOS's); `menu` as one of the app's items in the menu bar is chosen.

static void say_system(NSDictionary *said) {
  NSData *json = [NSJSONSerialization dataWithJSONObject:said options:0 error:NULL];
  if (json) mb_post("system", (const char *)json.bytes, json.length, NULL, 0);
}

static BOOL in_bundle(void) {
#ifdef MB_MAC_IN_BUNDLE
  return MB_MAC_IN_BUNDLE();
#else
  NSBundle *b = NSBundle.mainBundle;
  return b.bundleIdentifier && [b.bundlePath.pathExtension isEqualToString:@"app"];
#endif
}

// a window of the app's own (@hostapi.window_open): INVAR_WINDOW said by whoever started it
static BOOL window_run(void) {
  const char *w = invar_getenv("INVAR_WINDOW");
  return w && *w;
}

// Another window of the app's (@hostapi.window_open): the program run again (the bundle's executable, or this
// program's own path run bare), its environment this one's with INVAR_WINDOW=<what>. It is an app of its own beside
// this one (its own tile in the Dock, the same bundle's), ending as its window closes (windowShouldClose) or as this
// run ends (INVAR_WINDOW_OF, this run's pid: window_ends_with_opener).
static NSMutableDictionary<NSString *, NSTask *> *window_tasks;  // what each was started for, the last for each
int32_t mb_host_window_opens(void) { return 1; }
int32_t mb_host_window_open(moonbit_string_t what_s) {
  NSString *what = mb_ns_from_string(what_s);
  NSString *exe = NSBundle.mainBundle.executablePath;
  if (!what.length || !exe) return 0;
  NSMutableDictionary *env = [NSProcessInfo.processInfo.environment mutableCopy];
  env[@"INVAR_WINDOW"] = what;
  env[@"INVAR_WINDOW_OF"] = @(getpid()).stringValue;
  NSTask *t = [NSTask new];
  t.executableURL = [NSURL fileURLWithPath:exe];
  t.environment = env;
  NSError *e = nil;
  if (![t launchAndReturnError:&e]) {
    fprintf(stdout, "mac: no window of its own (%s)\n", e.localizedDescription.UTF8String ?: "");
    fflush(stdout);
    return 0;
  }
  if (!window_tasks) window_tasks = [NSMutableDictionary new];
  window_tasks[what] = t;
  return 1;
}

// The notice by which a window of the app's own is told to come out (its pid the notice's object): only it can take
// its window out of the Dock (window_front_heard); this run can only make that app the active one.
static NSString *const window_front_notice = @"dev.invar.window.front";

// ---- the windows of one run (win_use, above) ----

// Only ordinary, unpositioned secondary windows have a role here. A second of a role
// follows the newest live one. The last one left owns the preference when it closes.
static MBWinSlot *role_same(NSString *role, MBWinSlot *except) {
  if (!role.length) return nil;
  MBWinSlot *same = nil;
  for (MBWinSlot *other in win_slots.allValues)
    if (other != except && !other.closing && [other.role isEqualToString:role] &&
        (!same || other.opened > same.opened)) same = other;
  return same;
}

static BOOL role_persistent(void) {
  return !embed_mode && in_bundle() && !looked_at_run() && !window_run();
}

// AppKit animates zoom as a live resize. isZoomed alone is false for most intermediate frames.
static BOOL role_snapshot(MBWinSlot *slot) {
  NSWindow *w = slot.win;
  if (!slot.role.length || slot.closing || slot.fullScreenOn || slot.fullScreenEntering || slot.fullScreenExiting ||
      window_is_full_screen(w) || w.inLiveResize || w.isMiniaturized || w.isZoomed || NSIsEmptyRect(w.frame)) return NO;
  slot.normalFrame = w.frame;
  // A full-screen window can have a different title bar than its ordinary frame.
  slot.normalContentSize = [w contentRectForFrameRect:w.frame].size;
  slot.savedFrame = w.stringWithSavedFrame;
  return YES;
}

static void role_keep(MBWinSlot *slot, BOOL quitting) {
  if (!slot.role.length || slot.closing || !role_persistent()) return;
  MBWinSlot *same = role_same(slot.role, slot);
  if (same && (!quitting || same.opened > slot.opened)) return;
  NSString *name = [@"MBWindow_" stringByAppendingString:slot.role];
  if (role_snapshot(slot) && !quitting) {
    [slot.win saveFrameUsingName:name];
  } else if (slot.savedFrame.length) {
    // The documented saveFrameUsingName: key, with AppKit's own encoding. Never unzoom a visible window to save it.
    [NSUserDefaults.standardUserDefaults setObject:slot.savedFrame forKey:[@"NSWindow Frame " stringByAppendingString:name]];
  }
}

// The window's minimum held to `work`: the screen it is to open on, never the one AppKit last put it on.
static void role_least_in_work(NSWindow *w, NSSize minimum, NSRect work, BOOL has_work) {
  if (minimum.width > 0 || minimum.height > 0) {
    NSSize limit = has_work ? [w contentRectForFrameRect:work].size : minimum;
    w.contentMinSize = NSMakeSize(fmin(minimum.width, fmax(0.0, limit.width)),
                                  fmin(minimum.height, fmax(0.0, limit.height)));
  }
}

static void role_least(NSWindow *w, NSSize minimum, NSScreen *screen) {
  role_least_in_work(w, minimum, screen ? screen.visibleFrame : NSZeroRect, screen != nil);
}

static void role_fit_in_work(NSWindow *w, NSSize minimum, NSRect work, BOOL has_work) {
  role_least_in_work(w, minimum, work, has_work);
  if (!has_work) return;
  NSRect r = w.frame;
  r.size.width = fmin(work.size.width, fmin(w.maxSize.width, fmax(w.minSize.width, r.size.width)));
  r.size.height = fmin(work.size.height, fmin(w.maxSize.height, fmax(w.minSize.height, r.size.height)));
  r.origin.x = fmax(NSMinX(work), fmin(r.origin.x, NSMaxX(work) - r.size.width));
  r.origin.y = fmax(NSMinY(work), fmin(r.origin.y, NSMaxY(work) - r.size.height));
  if (!NSEqualRects(w.frame, r)) [w setFrame:r display:NO];
}

static void role_fit(NSWindow *w, NSSize minimum, NSScreen *screen) {
  if (!screen) screen = w.screen ?: NSScreen.mainScreen;
  role_fit_in_work(w, minimum, screen ? screen.visibleFrame : NSZeroRect, screen != nil);
}

// The newest live window of `role` on `screen`: the one a new window of the role cascades from (one on another
// screen lends only its size: role_same).
static MBWinSlot *role_same_on(NSString *role, NSScreen *screen, MBWinSlot *except) {
  if (!role.length || !screen) return nil;
  MBWinSlot *same = nil;
  for (MBWinSlot *other in win_slots.allValues) {
    if (other == except || other.closing || ![other.role isEqualToString:role] || (same && other.opened <= same.opened)) continue;
    NSRect f = NSIsEmptyRect(other.normalFrame) ? other.win.frame : other.normalFrame;
    MbPlaceRect r = {f.origin.x, f.origin.y, f.size.width, f.size.height};
    NSRect b = screen.frame;
    if (mb_place_on_target((MbPlaceRect){b.origin.x, b.origin.y, b.size.width, b.size.height}, r)) same = other;
  }
  return same;
}

// Shown: visible, on a screen, not minimized, not held out of sight (window_hold: alpha 0 yet isVisible), not hidden by
// the app, not closing.
static BOOL mac_place_anchor_ok(MBWinSlot *slot) {
  NSWindow *w = slot.win;
  return w && w.isVisible && !w.isMiniaturized && w.screen != nil && !mac_slot_held_hidden(slot) &&
         !slot.hiddenByApp && !slot.closing && !slot.overlay;
}

// The window a new one opens beside (window_place.h mb_place_pick_anchor_from): the one the app acts from (the one it
// names, `from_wid`, else in place, else the key one of its own, else the first, else another), shown, while the app is
// the active one. None while it is in
// the background (a notification, a hot key, a tray), so the window opens on the pointer's screen rather than over a
// hidden or distant window. A run nobody looks at (scripted, driven) is seldom made active: it anchors as though it
// were.
static NSWindow *mac_place_anchor(int from_wid) {
  unsigned char ok[MB_WINS] = {0};
  for (MBWinSlot *slot in win_slots.allValues)
    if (slot.wid >= 0 && slot.wid < MB_WINS) ok[slot.wid] = mac_place_anchor_ok(slot) ? 1 : 0;
  int k = mb_place_pick_anchor_from(NSApp.isActive || looked_at_run(), 0, from_wid, ok, MB_WINS, win_active,
                                    win_of(NSApp.keyWindow));
  return k >= 0 ? win_slot_of(k).win : nil;
}

// The screen a window opens on with nothing to open beside: the pointer's; a run nobody looks at, the first window's
// (else the main screen), never where the person running it left the pointer.
static NSScreen *mac_place_fallback_screen(void) {
  if (looked_at_run()) {
    NSScreen *first = win_slot_of(0).win.screen;
    return first ?: (NSScreen.screens.firstObject ?: NSScreen.mainScreen);
  }
  return mac_screen_at_cursor();
}

// Parses the first four finite coordinates (x y w h, with w > 0 and h > 0) of an AppKit saved frame string.
static BOOL mac_parse_saved_frame(NSString *saved, NSRect *out) {
  if (!saved.length) return NO;
  NSScanner *scan = [NSScanner scannerWithString:saved];
  double v[8];
  int n = 0;
  while (n < 8 && [scan scanDouble:&v[n]]) n++;
  if (n < 4) return NO;
  for (int i = 0; i < 4; i++)
    if (!isfinite(v[i])) return NO;
  if (!(v[2] > 0) || !(v[3] > 0)) return NO;
  if (!isfinite(v[0] + v[2]) || !isfinite(v[1] + v[3])) return NO;
  if (out) *out = NSMakeRect(v[0], v[1], v[2], v[3]);
  return YES;
}

// The frame AppKit keeps for a role (saveFrameUsingName:'s string: the frame first, then its screen's), in Cocoa
// coordinates. NO where there is none, or where it is a zoomed window's (a screen's whole visible frame) that old
// autosave recorded.
static BOOL mac_role_saved_frame(NSString *role, NSRect *out) {
  NSString *name = [@"MBWindow_" stringByAppendingString:role];
  NSString *saved = [NSUserDefaults.standardUserDefaults stringForKey:[@"NSWindow Frame " stringByAppendingString:name]];
  NSRect r = NSZeroRect;
  if (!mac_parse_saved_frame(saved, &r)) return NO;
  for (NSScreen *screen in NSScreen.screens)
    if (NSEqualRects(r, screen.visibleFrame)) return NO;
  *out = r;
  return YES;
}

static MbPlaceRect mac_place_rect(NSRect r) { return (MbPlaceRect){r.origin.x, r.origin.y, r.size.width, r.size.height}; }

// Primary window (`wid == 0`) multi-screen placement persistence. Unlike AppKit's setFrameAutosaveName:, this picks
// the matching online screen across all screens instead of remapping onto NSScreen.mainScreen, and stores both the
// normal frame ("n") and optional zoomed frame ("z") atomically in one NSDictionary defaults key while keeping
// "NSWindow Frame MainWindow" as a legacy migration fallback and secondary mirror.
#define MB_MAC_PRIMARY_FRAME_KEY @"NSWindow Frame MainWindow"
#define MB_MAC_PRIMARY_STATE_KEY @"MBWindowPlacement_MainWindow"

static BOOL primary_is_zoomed = NO;
static NSString *primary_zoomed_frame = nil;
static NSString *primary_initial_normal_frame = nil;
static id primary_written_state = nil;
static BOOL primary_written_has_state = NO;
static NSString *primary_written_legacy_normal = nil;
static NSString *primary_written_normal = nil;
static BOOL primary_written_init = NO;
static NSRect primary_launch_frame;
static BOOL primary_launch_zoomed = NO;
static BOOL primary_local_moved = NO;
static NSString *primary_frame_key_override = nil;
static NSString *primary_state_key_override = nil;

static NSDictionary<NSString *, NSString *> *mac_primary_build_state(NSString *normal, NSString *zoomed) {
  NSMutableDictionary<NSString *, NSString *> *d = [NSMutableDictionary dictionaryWithCapacity:2];
  if (normal.length) d[@"n"] = [normal copy];
  if (zoomed.length) d[@"z"] = [zoomed copy];
  return d.count ? [d copy] : nil;
}

// Reads authoritative placement from state_key when present; otherwise falls back to legacy normal_key.
// Once state_key exists (even if malformed), legacy normal_key is never mixed with it.
static BOOL mac_primary_read_state(NSUserDefaults *ud, NSString *normal_key, NSString *state_key,
                                   NSString **out_normal, NSString **out_zoomed, id *out_raw_state) {
  id raw = [ud objectForKey:state_key];
  if (out_raw_state) *out_raw_state = raw;
  if (raw != nil) {
    NSString *n_str = nil;
    NSString *z_str = nil;
    if ([raw isKindOfClass:NSDictionary.class]) {
      NSDictionary *dict = (NSDictionary *)raw;
      id nv = dict[@"n"];
      id zv = dict[@"z"];
      if ([nv isKindOfClass:NSString.class] && [(NSString *)nv length] > 0) n_str = (NSString *)nv;
      if ([zv isKindOfClass:NSString.class] && [(NSString *)zv length] > 0) z_str = (NSString *)zv;
    }
    if (out_normal) *out_normal = n_str;
    if (out_zoomed) *out_zoomed = z_str;
    return YES;
  }
  NSString *legacy = [ud stringForKey:normal_key];
  if (out_normal) *out_normal = legacy.length ? legacy : nil;
  if (out_zoomed) *out_zoomed = nil;
  return NO;
}

static void mac_primary_cache_disk_state(BOOL has_state, id raw_state, NSString *normal_str, BOOL normal_valid) {
  primary_written_has_state = has_state;
  primary_written_state =
      (has_state && raw_state) ? ([raw_state conformsToProtocol:@protocol(NSCopying)] ? [raw_state copy] : raw_state)
                               : nil;
  primary_written_legacy_normal = (!has_state && normal_str.length) ? [normal_str copy] : nil;
  primary_written_normal = (normal_valid && normal_str.length) ? [normal_str copy] : nil;
  primary_written_init = YES;
}

static BOOL mac_primary_disk_matches_cached(NSUserDefaults *ud, NSString *normal_key, NSString *state_key) {
  if (!primary_written_init) return NO;
  NSString *disk_normal = nil;
  id disk_raw = nil;
  BOOL disk_has_state = mac_primary_read_state(ud, normal_key, state_key, &disk_normal, NULL, &disk_raw);
  if (primary_written_has_state) {
    return disk_has_state && disk_raw && primary_written_state && [disk_raw isEqual:primary_written_state];
  }
  if (disk_has_state) return NO;
  return (!disk_normal && !primary_written_legacy_normal) ||
         (disk_normal && primary_written_legacy_normal && [disk_normal isEqualToString:primary_written_legacy_normal]);
}

static BOOL mac_primary_persistent(void) {
  const char *fk = invar_getenv("INVAR_FRAME");
  if (fk && strcmp(fk, "none") == 0) return NO;
  return role_persistent();
}

static NSString *mac_primary_frame_key(void) { return primary_frame_key_override ?: MB_MAC_PRIMARY_FRAME_KEY; }
static NSString *mac_primary_state_key(void) { return primary_state_key_override ?: MB_MAC_PRIMARY_STATE_KEY; }

static void mac_primary_cancel_timer(void) {
  if (primary_save_timer) {
    [primary_save_timer invalidate];
    primary_save_timer = nil;
  }
}

static void mac_primary_clear_relocation(void) {
  primary_awaiting_relocation = NO;
  primary_reloc_count = 0;
  primary_reloc_deadline = 0.0;
}

static void mac_primary_sync_baseline_on_reveal(MBWinSlot *slot) {
  if (!slot || slot.wid != 0 || !slot.win) return;
  if (!primary_preserve_unmoved && !primary_awaiting_relocation) return;
  mac_primary_cancel_timer();
  primary_fallback_frame = slot.win.frame;
  if (primary_is_zoomed && slot.win.isZoomed) primary_zoomed_rect = slot.win.frame;
  mac_primary_clear_relocation();
}

static uint32_t mac_screen_display_id(NSScreen *screen) {
  if (!screen) return 0;
  id num = screen.deviceDescription[@"NSScreenNumber"];
  return [num isKindOfClass:NSNumber.class] ? (uint32_t)[(NSNumber *)num unsignedIntValue] : 0;
}

static int mac_primary_copy_live_screens(MbPlaceRect stack_b[16], MbPlaceRect stack_w[16],
                                         uint32_t stack_ids[16], MbPlaceRect **out_b,
                                         MbPlaceRect **out_w, uint32_t **out_ids) {
  NSArray<NSScreen *> *screens = NSScreen.screens;
  NSUInteger n = screens.count;
  if (n == 0) {
    *out_b = NULL;
    *out_w = NULL;
    if (out_ids) *out_ids = NULL;
    return 0;
  }
  MbPlaceRect *bounds = n <= 16 ? stack_b : (MbPlaceRect *)malloc(n * sizeof(MbPlaceRect));
  MbPlaceRect *works = n <= 16 ? stack_w : (MbPlaceRect *)malloc(n * sizeof(MbPlaceRect));
  uint32_t *ids = NULL;
  if (out_ids) ids = (n <= 16 && stack_ids) ? stack_ids : (uint32_t *)malloc(n * sizeof(uint32_t));
  if (!bounds || !works || (out_ids && !ids)) {
    if (bounds && bounds != stack_b) free(bounds);
    if (works && works != stack_w) free(works);
    if (ids && ids != stack_ids) free(ids);
    *out_b = NULL;
    *out_w = NULL;
    if (out_ids) *out_ids = NULL;
    return 0;
  }
  for (NSUInteger i = 0; i < n; i++) {
    bounds[i] = mac_place_rect(screens[i].frame);
    works[i] = mac_place_rect(screens[i].visibleFrame);
    if (ids) ids[i] = mac_screen_display_id(screens[i]);
  }
  *out_b = bounds;
  *out_w = works;
  if (out_ids) *out_ids = ids;
  return (int)n;
}

static BOOL mac_place_rect_eq(MbPlaceRect a, MbPlaceRect b) {
  return a.x == b.x && a.y == b.y && a.w == b.w && a.h == b.h;
}

static void mac_primary_record_screen(MbPlaceRect b, MbPlaceRect w, uint32_t display_id, BOOL from_live) {
  if (!mb_place_rect_ok_finite(b)) return;
  primary_last_screen_valid = YES;
  primary_last_screen_from_live = from_live;
  primary_last_screen_display_id = display_id;
  primary_last_screen_bounds = b;
  primary_last_screen_work = mb_place_rect_ok_finite(w) ? w : b;
}

static BOOL mac_primary_screen_unchanged(const MbPlaceRect *bounds, const MbPlaceRect *works,
                                         const uint32_t *display_ids, int n) {
  if (!primary_last_screen_valid || !bounds || n <= 0) return NO;
  for (int i = 0; i < n; i++) {
    MbPlaceRect b = bounds[i];
    MbPlaceRect w = (works && mb_place_rect_ok_finite(works[i])) ? works[i] : b;
    if (primary_last_screen_display_id != 0 && display_ids && display_ids[i] != primary_last_screen_display_id) {
      continue;
    }
    if (mac_place_rect_eq(b, primary_last_screen_bounds) && mac_place_rect_eq(w, primary_last_screen_work)) {
      return YES;
    }
  }
  return NO;
}

// How far `f` stands out of `work` past each edge (left, bottom, right, top), 0 where it does not.
static void mac_primary_stands_out(NSRect f, MbPlaceRect work, double out[4]) {
  out[0] = fmax(0.0, work.x - NSMinX(f));
  out[1] = fmax(0.0, work.y - NSMinY(f));
  out[2] = fmax(0.0, NSMaxX(f) - (work.x + work.w));
  out[3] = fmax(0.0, NSMaxY(f) - (work.y + work.h));
}

// YES when the screens now said give AppKit no cause to move this window: its own is as it was, or only that screen's
// work area changed (the Dock grows and shrinks as apps come and go) and the frame last saved stands no further out of
// it than before. A frame other than that one is then the person's, to be saved, never one AppKit put the window at.
// The new work area is taken as the one known.
static BOOL mac_primary_screen_moves_nothing(MBWinSlot *slot, const MbPlaceRect *bounds, const MbPlaceRect *works,
                                             const uint32_t *display_ids, int n) {
  if (mac_primary_screen_unchanged(bounds, works, display_ids, n)) return YES;
  if (!primary_last_screen_valid || !bounds || !works || primary_is_zoomed || slot.win.isZoomed ||
      slot.fullScreenOn || slot.fullScreenEntering || slot.fullScreenExiting || window_is_full_screen(slot.win) ||
      NSIsEmptyRect(slot.normalFrame))
    return NO;
  for (int i = 0; i < n; i++) {
    if (primary_last_screen_display_id != 0 && display_ids && display_ids[i] != primary_last_screen_display_id) continue;
    if (!mac_place_rect_eq(bounds[i], primary_last_screen_bounds) || !mb_place_rect_ok_finite(works[i])) continue;
    double was[4], now[4];
    mac_primary_stands_out(slot.normalFrame, primary_last_screen_work, was);
    mac_primary_stands_out(slot.normalFrame, works[i], now);
    for (int e = 0; e < 4; e++)
      if (now[e] > was[e]) return NO;
    primary_last_screen_work = works[i];
    return YES;
  }
  return NO;
}

__attribute__((unused)) static void mac_primary_reset_state(NSString *frame_key, NSString *state_key) {
  mac_primary_cancel_timer();
  primary_restoring = NO;
  primary_is_zoomed = NO;
  primary_zoomed_frame = nil;
  primary_zoomed_rect = NSZeroRect;
  primary_zoom_restore_normal = NO;
  primary_normal_display_id = 0;
  mac_primary_clear_relocation();
  memset(primary_reloc_bounds, 0, sizeof(primary_reloc_bounds));
  memset(primary_reloc_works, 0, sizeof(primary_reloc_works));
  primary_last_screen_valid = NO;
  primary_last_screen_from_live = NO;
  primary_last_screen_display_id = 0;
  primary_last_screen_bounds = (MbPlaceRect){0, 0, 0, 0};
  primary_last_screen_work = (MbPlaceRect){0, 0, 0, 0};
  primary_initial_normal_frame = nil;
  primary_preserve_unmoved = NO;
  primary_fallback_frame = NSZeroRect;
  primary_written_state = nil;
  primary_written_has_state = NO;
  primary_written_legacy_normal = nil;
  primary_written_normal = nil;
  primary_written_init = NO;
  primary_launch_frame = NSZeroRect;
  primary_launch_zoomed = NO;
  primary_local_moved = NO;
  primary_frame_key_override = [frame_key copy];
  primary_state_key_override = [state_key copy];
}

static BOOL mac_primary_rect_fits_in_screens(NSWindow *w, const MbPlaceRect *bounds, const MbPlaceRect *works,
                                             int n) {
  if (!w) return NO;
  if (!bounds || n <= 0) {
    MbPlaceRect stack_b[16];
    MbPlaceRect stack_w[16];
    MbPlaceRect *lb = NULL;
    MbPlaceRect *lw = NULL;
    int ln = mac_primary_copy_live_screens(stack_b, stack_w, NULL, &lb, &lw, NULL);
    if (ln <= 0 || !lb) return NO;
    BOOL fits = mac_primary_rect_fits_in_screens(w, lb, lw, ln);
    if (lb != stack_b) free(lb);
    if (lw != stack_w) free(lw);
    return fits;
  }
  MbPlaceRect w_rect = mac_place_rect(w.frame);
  int idx = mb_place_pick_saved_screen(w_rect, bounds, works, n);
  if (idx < 0 || idx >= n) return NO;
  MbPlaceRect tw = (works && mb_place_rect_ok_finite(works[idx])) ? works[idx] : bounds[idx];
  if (!mb_place_rect_ok_finite(tw)) return NO;
  double min_w = isfinite(w.minSize.width) && w.minSize.width > 0 ? w.minSize.width : 0.0;
  double min_h = isfinite(w.minSize.height) && w.minSize.height > 0 ? w.minSize.height : 0.0;
  double allow_w = fmax(tw.w, min_w);
  double allow_h = fmax(tw.h, min_h);
  return w_rect.x >= tw.x && w_rect.y >= tw.y &&
         w_rect.x + w_rect.w <= tw.x + allow_w &&
         w_rect.y + w_rect.h <= tw.y + allow_h;
}

static BOOL mac_primary_absorb_pending_relocation(MBWinSlot *slot) {
  if (!primary_awaiting_relocation) return NO;
  if (!slot || !slot.win) return NO;
  if ((primary_reloc_deadline > 0.0 && CACurrentMediaTime() >= primary_reloc_deadline) ||
      [NSEvent pressedMouseButtons] != 0) {
    mac_primary_clear_relocation();
    return NO;
  }
  NSWindow *w = slot.win;
  primary_preserve_unmoved = YES;
  primary_fallback_frame = w.frame;
  // Keep primary_zoom_restore_normal intact across multi-step relocations where intermediate frames
  // temporarily report isZoomed == NO; windowShouldZoom: checks w.isZoomed before intercepting.
  if (primary_is_zoomed && w.isZoomed) {
    primary_zoomed_rect = w.frame;
  }
  const MbPlaceRect *rb = primary_reloc_count > 0 ? primary_reloc_bounds : NULL;
  const MbPlaceRect *rw = primary_reloc_count > 0 ? primary_reloc_works : NULL;
  if (mac_primary_rect_fits_in_screens(w, rb, rw, primary_reloc_count)) {
    mac_primary_clear_relocation();
  }
  return YES;
}

static void mac_primary_handle_screen_parameters_changed_with_screens_ids(MBWinSlot *slot, const MbPlaceRect *bounds,
                                                                          const MbPlaceRect *works,
                                                                          const uint32_t *display_ids, int n) {
  if (!slot || slot.wid != 0 || !slot.win || !mac_primary_persistent()) {
    mac_primary_cancel_timer();
    return;
  }
  NSUserDefaults *ud = NSUserDefaults.standardUserDefaults;
  NSString *disk_normal = nil;
  NSString *disk_zoomed = nil;
  id disk_raw = nil;
  BOOL disk_has_state = mac_primary_read_state(ud, mac_primary_frame_key(), mac_primary_state_key(),
                                               &disk_normal, &disk_zoomed, &disk_raw);
  BOOL has_disk_normal = mac_parse_saved_frame(disk_normal, NULL);
  BOOL has_disk_zoomed = mac_parse_saved_frame(disk_zoomed, NULL);
  BOOL has_saved = slot.savedFrame.length > 0 || primary_zoomed_frame.length > 0 ||
                   has_disk_normal || has_disk_zoomed;
  if (!has_saved) {
    mac_primary_cancel_timer();
    return;
  }
  if (!primary_preserve_unmoved && !primary_awaiting_relocation &&
      mac_primary_screen_moves_nothing(slot, bounds, works, display_ids, n)) {
    return;
  }
  mac_primary_cancel_timer();
  primary_last_screen_valid = NO;
  primary_last_screen_from_live = NO;
  primary_last_screen_display_id = 0;
  if (!primary_written_init) {
    mac_primary_cache_disk_state(disk_has_state, disk_raw, disk_normal, has_disk_normal);
  }
  NSWindow *w = slot.win;
  NSRect prev_frame = primary_preserve_unmoved ? primary_fallback_frame
                                               : (primary_is_zoomed ? primary_zoomed_rect : slot.normalFrame);
  BOOL already_moved = (!NSIsEmptyRect(prev_frame) && !NSEqualRects(w.frame, prev_frame));
  primary_preserve_unmoved = YES;
  primary_fallback_frame = w.frame;
  if (primary_is_zoomed && w.isZoomed) {
    primary_zoomed_rect = w.frame;
  }
  BOOL in_fs = slot.fullScreenOn || slot.fullScreenEntering || slot.fullScreenExiting || window_is_full_screen(w);
  BOOL should_await = NO;
  if (n > 0 && bounds) {
    if (in_fs) {
      int w_idx = mb_place_pick_saved_screen(mac_place_rect(w.frame), bounds, works, n);
      should_await = (w_idx < 0);
    } else {
      BOOL fits_now = mac_primary_rect_fits_in_screens(w, bounds, works, n);
      should_await = (!fits_now || !already_moved);
    }
  }
  if (should_await) {
    primary_awaiting_relocation = YES;
    primary_reloc_deadline = CACurrentMediaTime() + 1.0;
    if (n <= 16) {
      memcpy(primary_reloc_bounds, bounds, (size_t)n * sizeof(MbPlaceRect));
      memcpy(primary_reloc_works, works ? works : bounds, (size_t)n * sizeof(MbPlaceRect));
      primary_reloc_count = n;
    } else {
      primary_reloc_count = 0;
    }
  } else {
    mac_primary_clear_relocation();
  }
}

__attribute__((unused)) static void mac_primary_handle_screen_parameters_changed_with_screens(
    MBWinSlot *slot, const MbPlaceRect *bounds, const MbPlaceRect *works, int n) {
  mac_primary_handle_screen_parameters_changed_with_screens_ids(slot, bounds, works, NULL, n);
}

static void mac_primary_handle_screen_parameters_changed(MBWinSlot *slot) {
  MbPlaceRect stack_b[16];
  MbPlaceRect stack_w[16];
  uint32_t stack_ids[16];
  MbPlaceRect *bounds = NULL;
  MbPlaceRect *works = NULL;
  uint32_t *ids = NULL;
  int n = mac_primary_copy_live_screens(stack_b, stack_w, stack_ids, &bounds, &works, &ids);
  mac_primary_handle_screen_parameters_changed_with_screens_ids(slot, bounds, works, ids, n);
  if (bounds && bounds != stack_b) free(bounds);
  if (works && works != stack_w) free(works);
  if (ids && ids != stack_ids) free(ids);
}

static BOOL mac_primary_should_zoom_with_screens_ids(MBWinSlot *slot, NSWindow *window, NSRect newFrame,
                                                     const MbPlaceRect *bounds, const MbPlaceRect *works,
                                                     const uint32_t *display_ids, int n,
                                                     MbPlaceRect fb_bounds, MbPlaceRect fb_work) {
  if (!(slot && slot.wid == 0 && !primary_restoring)) return YES;
  mac_primary_clear_relocation();
  if (!window.isZoomed && primary_save_timer) {
    mac_primary_flush(slot);
  }
  if (!primary_zoom_restore_normal) return YES;
  uint32_t saved_norm_id = primary_normal_display_id;
  primary_zoom_restore_normal = NO;
  primary_normal_display_id = 0;
  if (!window.isZoomed || (!NSIsEmptyRect(primary_zoomed_rect) && !NSEqualRects(window.frame, primary_zoomed_rect)))
    return YES;
  NSRect saved_normal_ns = NSZeroRect;
  BOOL has_saved = mac_parse_saved_frame(slot.savedFrame, &saved_normal_ns);
  if (!has_saved && NSIsEmptyRect(slot.normalFrame)) return YES;

  double lw = isfinite(window.minSize.width) && window.minSize.width > 0 ? window.minSize.width : 0.0;
  double lh = isfinite(window.minSize.height) && window.minSize.height > 0 ? window.minSize.height : 0.0;
  double max_w = (isfinite(window.maxSize.width) && window.maxSize.width > 0) ? window.maxSize.width : 0.0;
  double max_h = (isfinite(window.maxSize.height) && window.maxSize.height > 0) ? window.maxSize.height : 0.0;
  MbPlaceRect fb_w = mb_place_rect_ok_finite(fb_work) ? fb_work : fb_bounds;
  NSRect target = NSZeroRect;
  BOOL normal_offline = NO;

  if (has_saved) {
    MbPlaceRect saved_normal_p = mac_place_rect(saved_normal_ns);
    int idx = -1;
    if (saved_norm_id != 0 && display_ids && n > 0) {
      for (int i = 0; i < n; i++) {
        if (display_ids[i] == saved_norm_id) {
          idx = i;
          break;
        }
      }
    } else if (bounds && n > 0) {
      idx = mb_place_pick_saved_screen(saved_normal_p, bounds, works, n);
    }
    if (idx >= 0 && idx < n) {
      MbPlaceRect work = (works && mb_place_rect_ok_finite(works[idx])) ? works[idx] : bounds[idx];
      if (!mb_place_rect_ok_finite(work)) return YES;
      if (setup_min_w > 0 || setup_min_h > 0) {
        role_least_in_work(window, NSMakeSize(setup_min_w, setup_min_h),
                           NSMakeRect(work.x, work.y, work.w, work.h), YES);
        lw = isfinite(window.minSize.width) && window.minSize.width > 0 ? window.minSize.width : 0.0;
        lh = isfinite(window.minSize.height) && window.minSize.height > 0 ? window.minSize.height : 0.0;
      }
      MbPlaceRect r = mb_place_hold(saved_normal_p, work, lw, lh);
      if (max_w > 0.0 && r.w > max_w) r.w = max_w;
      if (max_h > 0.0 && r.h > max_h) r.h = max_h;
      r = mb_place_hold(r, work, lw, lh);
      target = NSMakeRect(round(r.x), round(r.y), r.w, r.h);
      normal_offline = NO;
    } else {
      if (!mb_place_rect_ok_finite(fb_w)) return YES;
      MbPlaceRect cand = {0.0, 0.0, saved_normal_p.w, saved_normal_p.h};
      MbPlaceRect r = mb_place_hold(cand, fb_w, lw, lh);
      if (max_w > 0.0 && r.w > max_w) r.w = max_w;
      if (max_h > 0.0 && r.h > max_h) r.h = max_h;
      r = mb_place_hold(r, fb_w, lw, lh);
      r.x = fb_w.x + (fb_w.w - r.w) / 2.0;
      r.y = fb_w.y + (fb_w.h - r.h) / 2.0;
      target = NSMakeRect(round(r.x), round(r.y), r.w, r.h);
      normal_offline = YES;
    }
  } else {
    if (!mb_place_rect_ok_finite(fb_w)) return YES;
    MbPlaceRect r = mb_place_hold(mac_place_rect(slot.normalFrame), fb_w, lw, lh);
    if (max_w > 0.0 && r.w > max_w) r.w = max_w;
    if (max_h > 0.0 && r.h > max_h) r.h = max_h;
    r = mb_place_hold(r, fb_w, lw, lh);
    target = NSMakeRect(round(r.x), round(r.y), r.w, r.h);
    normal_offline = NO;
  }

  if (normal_offline && (NSIsEmptyRect(target) || NSEqualRects(target, window.frame)) &&
      !NSIsEmptyRect(newFrame) && !NSEqualRects(newFrame, window.frame)) {
    target = newFrame;
  }
  if (NSIsEmptyRect(target) || NSEqualRects(target, window.frame)) return YES;
  if (!normal_offline) {
    if (NSEqualRects(newFrame, target)) return YES;
    [window setFrame:target display:YES animate:window.isVisible];
    return NO;
  }

  BOOL was_restoring = primary_restoring;
  primary_restoring = YES;
  [window setFrame:target display:YES animate:window.isVisible];
  primary_restoring = was_restoring;
  primary_is_zoomed = NO;
  primary_zoomed_frame = nil;
  primary_zoomed_rect = NSZeroRect;
  if (mac_primary_persistent()) {
    NSUserDefaults *ud = NSUserDefaults.standardUserDefaults;
    NSString *normal_key = mac_primary_frame_key();
    NSString *state_key = mac_primary_state_key();
    if (mac_primary_disk_matches_cached(ud, normal_key, state_key)) {
      NSString *keep_normal = slot.savedFrame.length ? slot.savedFrame : primary_written_normal;
      NSDictionary<NSString *, NSString *> *next_state = mac_primary_build_state(keep_normal, nil);
      if (next_state) {
        [ud setObject:next_state forKey:state_key];
        mac_primary_cache_disk_state(YES, next_state, keep_normal, keep_normal.length > 0);
      }
    }
  }
  slot.savedFrame = nil;
  slot.normalFrame = NSZeroRect;
  slot.normalContentSize = NSZeroSize;
  primary_preserve_unmoved = YES;
  primary_fallback_frame = window.frame;
  mac_primary_clear_relocation();
  return NO;
}

__attribute__((unused)) static BOOL mac_primary_should_zoom_with_screens(
    MBWinSlot *slot, NSWindow *window, NSRect newFrame, const MbPlaceRect *bounds, const MbPlaceRect *works, int n,
    MbPlaceRect fb_bounds, MbPlaceRect fb_work) {
  return mac_primary_should_zoom_with_screens_ids(slot, window, newFrame, bounds, works, NULL, n, fb_bounds, fb_work);
}

static void mac_primary_capture_initial_normal(MBWinSlot *slot) {
  if (!slot || slot.wid != 0 || !slot.win || !mac_primary_persistent() || primary_restoring) return;
  if (primary_is_zoomed || primary_preserve_unmoved) return;
  NSWindow *w = slot.win;
  if (slot.savedFrame.length) return;
  if (w.isZoomed || window_is_full_screen(w) || w.isMiniaturized || NSIsEmptyRect(w.frame)) return;
  if (NSIsEmptyRect(primary_launch_frame)) {
    primary_launch_frame = w.frame;
    primary_launch_zoomed = w.isZoomed;
    primary_local_moved = NO;
  }
  NSString *saved = w.stringWithSavedFrame;
  if (saved.length) primary_initial_normal_frame = [saved copy];
}

static BOOL mac_primary_can_observe(MBWinSlot *slot) {
  if (!slot || slot.wid != 0 || !slot.win || !mac_primary_persistent() || primary_restoring) return NO;
  NSWindow *w = slot.win;
  if (slot.closing || slot.fullScreenOn || slot.fullScreenEntering || slot.fullScreenExiting ||
      slot.hideAfterFullScreenExit || window_is_full_screen(w) || w.inLiveResize || w.isMiniaturized ||
      NSIsEmptyRect(w.frame))
    return NO;
  if (!w.isVisible || first_put_away || first_putting_away || window_hidden || (window_held && !window_shown))
    return NO;
  return YES;
}

static BOOL mac_primary_snapshot(MBWinSlot *slot) {
  if (!mac_primary_can_observe(slot)) return NO;
  if (mac_primary_absorb_pending_relocation(slot)) return NO;
  if (primary_last_screen_valid && primary_last_screen_from_live) {
    MbPlaceRect stack_b[16];
    MbPlaceRect stack_w[16];
    uint32_t stack_ids[16];
    MbPlaceRect *live_b = NULL;
    MbPlaceRect *live_w = NULL;
    uint32_t *live_ids = NULL;
    int live_n = mac_primary_copy_live_screens(stack_b, stack_w, stack_ids, &live_b, &live_w, &live_ids);
    BOOL unchanged = (live_n > 0) ? mac_primary_screen_moves_nothing(slot, live_b, live_w, live_ids, live_n) : YES;
    if (!unchanged) {
      mac_primary_handle_screen_parameters_changed_with_screens_ids(slot, live_b, live_w, live_ids, live_n);
      if (live_b && live_b != stack_b) free(live_b);
      if (live_w && live_w != stack_w) free(live_w);
      if (live_ids && live_ids != stack_ids) free(live_ids);
      return NO;
    }
    if (live_b && live_b != stack_b) free(live_b);
    if (live_w && live_w != stack_w) free(live_w);
    if (live_ids && live_ids != stack_ids) free(live_ids);
  }
  NSWindow *w = slot.win;
  if (primary_preserve_unmoved) {
    if (NSEqualRects(w.frame, primary_fallback_frame)) return NO;
    primary_preserve_unmoved = NO;
    primary_local_moved = YES;
  }
  if (!primary_local_moved) {
    BOOL moved_from_launch = NSIsEmptyRect(primary_launch_frame) ||
                             !NSEqualRects(w.frame, primary_launch_frame) ||
                             (w.isZoomed != primary_launch_zoomed);
    if (!moved_from_launch) return NO;
    primary_local_moved = YES;
  }
  NSString *saved = w.stringWithSavedFrame;
  if (!saved.length) return NO;
  // Deliberately trust AppKit's w.isZoomed (plus the unchanged zoomed rect guard below) rather than guessing
  // macOS 15+ 8pt-inset tiling by pixel margins, so manually enlarged windows are never forced to 0pt on relaunch.
  BOOL zoomed = w.isZoomed || (primary_is_zoomed && !NSIsEmptyRect(primary_zoomed_rect) &&
                               NSEqualRects(w.frame, primary_zoomed_rect));
  if (zoomed) {
    if (!slot.savedFrame.length && primary_initial_normal_frame.length)
      slot.savedFrame = [primary_initial_normal_frame copy];
    primary_is_zoomed = YES;
    primary_zoomed_frame = [saved copy];
    primary_zoomed_rect = w.frame;
    if ((!primary_last_screen_valid || primary_last_screen_from_live) && w.screen) {
      mac_primary_record_screen(mac_place_rect(w.screen.frame), mac_place_rect(w.screen.visibleFrame),
                                mac_screen_display_id(w.screen), YES);
    }
    return YES;
  }
  slot.normalFrame = w.frame;
  slot.normalContentSize = [w contentRectForFrameRect:w.frame].size;
  slot.savedFrame = [saved copy];
  primary_is_zoomed = NO;
  primary_zoomed_frame = nil;
  primary_zoomed_rect = NSZeroRect;
  primary_zoom_restore_normal = NO;
  primary_normal_display_id = 0;
  if ((!primary_last_screen_valid || primary_last_screen_from_live) && w.screen) {
    mac_primary_record_screen(mac_place_rect(w.screen.frame), mac_place_rect(w.screen.visibleFrame),
                              mac_screen_display_id(w.screen), YES);
  }
  return YES;
}

static void mac_primary_write_defaults(MBWinSlot *slot) {
  if (!slot || slot.wid != 0 || !mac_primary_persistent()) return;
  if (primary_preserve_unmoved) return;
  if (!primary_local_moved && !NSIsEmptyRect(primary_launch_frame)) return;
  NSUserDefaults *ud = NSUserDefaults.standardUserDefaults;
  NSString *normal_key = mac_primary_frame_key();
  NSString *state_key = mac_primary_state_key();
  if (!primary_written_init) {
    NSString *disk_normal = nil;
    id disk_raw = nil;
    BOOL disk_has_state = mac_primary_read_state(ud, normal_key, state_key, &disk_normal, NULL, &disk_raw);
    mac_primary_cache_disk_state(disk_has_state, disk_raw, disk_normal, mac_parse_saved_frame(disk_normal, NULL));
  }
  BOOL want_zoomed = (primary_is_zoomed && primary_zoomed_frame.length > 0);
  NSString *want_normal = slot.savedFrame.length ? slot.savedFrame : nil;
  if (!want_zoomed && !want_normal) return;
  if (want_zoomed && !want_normal && !mac_primary_disk_matches_cached(ud, normal_key, state_key)) return;
  NSString *pair_normal = want_zoomed ? (want_normal ?: primary_written_normal) : want_normal;
  NSDictionary<NSString *, NSString *> *want_state =
      mac_primary_build_state(pair_normal, want_zoomed ? primary_zoomed_frame : nil);
  if (!want_state) return;
  if (primary_written_has_state && primary_written_state && [want_state isEqual:primary_written_state]) {
    return;
  }
  if (want_normal && ![[ud stringForKey:normal_key] isEqualToString:want_normal]) {
    [ud setObject:want_normal forKey:normal_key];
  }
  [ud setObject:want_state forKey:state_key];
  mac_primary_cache_disk_state(YES, want_state, pair_normal, pair_normal.length > 0);
}

static void mac_primary_schedule_save(MBWinSlot *slot) {
  if (!slot || slot.wid != 0 || !slot.win || !mac_primary_persistent() || primary_restoring) return;
  if (primary_awaiting_relocation && !slot.closing && !slot.fullScreenOn && !slot.fullScreenEntering &&
      !slot.fullScreenExiting && !slot.hideAfterFullScreenExit && !window_is_full_screen(slot.win) &&
      !slot.win.inLiveResize && !NSIsEmptyRect(slot.win.frame)) {
    if (mac_primary_absorb_pending_relocation(slot)) return;
  }
  if (!mac_primary_can_observe(slot)) return;
  if (mac_primary_absorb_pending_relocation(slot)) return;
  mac_primary_cancel_timer();
  __weak MBWinSlot *weak_slot = slot;
  NSTimer *timer = [NSTimer timerWithTimeInterval:0.2
                                          repeats:NO
                                            block:^(NSTimer *t) {
                                              if (primary_save_timer == t) primary_save_timer = nil;
                                              MBWinSlot *s = weak_slot;
                                              if (s && mac_primary_snapshot(s)) mac_primary_write_defaults(s);
                                            }];
  primary_save_timer = timer;
  [[NSRunLoop mainRunLoop] addTimer:timer forMode:NSRunLoopCommonModes];
}

static void mac_primary_flush(MBWinSlot *slot) {
  mac_primary_cancel_timer();
  if (!slot || slot.wid != 0 || !mac_primary_persistent()) return;
  (void)mac_primary_snapshot(slot);
  mac_primary_write_defaults(slot);
}

static int mac_primary_restore_window_with_screens_ids(MBWinSlot *slot, const MbPlaceRect *bounds,
                                                       const MbPlaceRect *works, const uint32_t *display_ids, int n,
                                                       MbPlaceRect fb_bounds, MbPlaceRect fb_work,
                                                       double min_w, double min_h,
                                                       NSString *frame_key, NSString *state_key) {
  if (!slot || slot.wid != 0 || !slot.win || !mac_primary_persistent()) return 0;
  NSWindow *w = slot.win;
  NSUserDefaults *ud = NSUserDefaults.standardUserDefaults;
  NSString *normal_key = frame_key.length ? frame_key : MB_MAC_PRIMARY_FRAME_KEY;
  NSString *skey = state_key.length ? state_key : MB_MAC_PRIMARY_STATE_KEY;
  NSString *saved_normal_str = nil;
  NSString *saved_zoomed_str = nil;
  id raw_state = nil;
  BOOL has_state = mac_primary_read_state(ud, normal_key, skey, &saved_normal_str, &saved_zoomed_str, &raw_state);
  NSRect saved_normal_ns = NSZeroRect;
  NSRect saved_zoomed_ns = NSZeroRect;
  BOOL has_normal = mac_parse_saved_frame(saved_normal_str, &saved_normal_ns);
  BOOL has_zoomed = mac_parse_saved_frame(saved_zoomed_str, &saved_zoomed_ns);
  MbPlaceRect saved_normal_p = mac_place_rect(saved_normal_ns);
  MbPlaceRect saved_zoomed_p = mac_place_rect(saved_zoomed_ns);

  double default_w = w.frame.size.width;
  double default_h = w.frame.size.height;
  double least_w = isfinite(w.minSize.width) && w.minSize.width > 0 ? w.minSize.width : 0.0;
  double least_h = isfinite(w.minSize.height) && w.minSize.height > 0 ? w.minSize.height : 0.0;
  MbPlaceRect at;
  int out_screen = -1;
  int how = mb_place_restore_primary(has_normal ? 1 : 0, saved_normal_p,
                                     has_zoomed ? 1 : 0, saved_zoomed_p,
                                     bounds, works, n, fb_bounds, fb_work, default_w, default_h, least_w, least_h,
                                     &at, &out_screen);
  mac_primary_cache_disk_state(has_state, raw_state, saved_normal_str, has_normal);
  mac_primary_clear_relocation();
  primary_normal_display_id = 0;
  if (how == 0) {
    primary_last_screen_valid = NO;
    primary_last_screen_from_live = NO;
    primary_last_screen_display_id = 0;
    slot.normalFrame = NSZeroRect;
    slot.normalContentSize = NSZeroSize;
    slot.savedFrame = nil;
    primary_is_zoomed = NO;
    primary_zoomed_frame = nil;
    primary_zoomed_rect = NSZeroRect;
    primary_zoom_restore_normal = NO;
    if (!has_normal && has_zoomed && mb_place_rect_ok_finite(at)) {
      MbPlaceRect target_work_p = mb_place_rect_ok_finite(fb_work) ? fb_work : fb_bounds;
      if (mb_place_rect_ok_finite(target_work_p)) {
        NSRect target_work = NSMakeRect(target_work_p.x, target_work_p.y, target_work_p.w, target_work_p.h);
        primary_restoring = YES;
        role_least_in_work(w, NSMakeSize(min_w, min_h), target_work, YES);
        double lw = isfinite(w.minSize.width) && w.minSize.width > 0 ? w.minSize.width : 0.0;
        double lh = isfinite(w.minSize.height) && w.minSize.height > 0 ? w.minSize.height : 0.0;
        at = mb_place_hold(at, target_work_p, lw, lh);
        if (mb_place_rect_ok_finite(at)) {
          at.x = target_work_p.x + (target_work_p.w - at.w) / 2.0;
          at.y = target_work_p.y + (target_work_p.h - at.h) / 2.0;
          [w setFrame:NSMakeRect(round(at.x), round(at.y), at.w, at.h) display:NO];
          role_fit_in_work(w, NSMakeSize(min_w, min_h), target_work, YES);
        }
        primary_restoring = NO;
      }
    }
    primary_preserve_unmoved = (has_normal || has_zoomed);
    primary_fallback_frame = primary_preserve_unmoved ? w.frame : NSZeroRect;
    primary_launch_frame = w.frame;
    primary_launch_zoomed = w.isZoomed;
    primary_local_moved = NO;
    return 0;
  }

  MbPlaceRect target_work_p;
  if (out_screen >= 0 && out_screen < n) {
    target_work_p = (works && mb_place_rect_ok_finite(works[out_screen])) ? works[out_screen] : bounds[out_screen];
  } else {
    target_work_p = mb_place_rect_ok_finite(fb_work) ? fb_work : fb_bounds;
  }
  BOOL has_target_work = mb_place_rect_ok_finite(target_work_p);
  NSRect target_work = has_target_work ? NSMakeRect(target_work_p.x, target_work_p.y, target_work_p.w, target_work_p.h)
                                       : NSZeroRect;
  if (!has_target_work || !mb_place_rect_ok_finite(at)) {
    primary_last_screen_valid = NO;
    primary_last_screen_from_live = NO;
    primary_last_screen_display_id = 0;
    primary_is_zoomed = NO;
    primary_zoomed_frame = nil;
    primary_zoomed_rect = NSZeroRect;
    primary_zoom_restore_normal = NO;
    primary_preserve_unmoved = (has_normal || has_zoomed);
    primary_fallback_frame = primary_preserve_unmoved ? w.frame : NSZeroRect;
    primary_launch_frame = w.frame;
    primary_launch_zoomed = w.isZoomed;
    primary_local_moved = NO;
    primary_restoring = NO;
    return 0;
  }

  primary_restoring = YES;
  role_least_in_work(w, NSMakeSize(min_w, min_h), target_work, has_target_work);
  double lw = isfinite(w.minSize.width) && w.minSize.width > 0 ? w.minSize.width : 0.0;
  double lh = isfinite(w.minSize.height) && w.minSize.height > 0 ? w.minSize.height : 0.0;
  at = mb_place_hold(at, target_work_p, lw, lh);
  if (how == 3) {
    at.x = target_work_p.x + (target_work_p.w - at.w) / 2.0;
    at.y = target_work_p.y + (target_work_p.h - at.h) / 2.0;
  }
  if (!mb_place_rect_ok_finite(at)) {
    primary_last_screen_valid = NO;
    primary_last_screen_from_live = NO;
    primary_last_screen_display_id = 0;
    primary_is_zoomed = NO;
    primary_zoomed_frame = nil;
    primary_zoomed_rect = NSZeroRect;
    primary_zoom_restore_normal = NO;
    primary_preserve_unmoved = (has_normal || has_zoomed);
    primary_fallback_frame = primary_preserve_unmoved ? w.frame : NSZeroRect;
    primary_launch_frame = w.frame;
    primary_launch_zoomed = w.isZoomed;
    primary_local_moved = NO;
    primary_restoring = NO;
    return 0;
  }

  if (how == 1) {
    [w setFrame:NSMakeRect(round(at.x), round(at.y), at.w, at.h) display:NO];
    role_fit_in_work(w, NSMakeSize(min_w, min_h), target_work, has_target_work);
    slot.normalFrame = w.frame;
    slot.normalContentSize = [w contentRectForFrameRect:w.frame].size;
    slot.savedFrame = [saved_normal_str copy];
    primary_is_zoomed = NO;
    primary_zoomed_frame = nil;
    primary_zoomed_rect = NSZeroRect;
    primary_zoom_restore_normal = NO;
    primary_preserve_unmoved = has_zoomed;
    primary_fallback_frame = has_zoomed ? w.frame : NSZeroRect;
    if (out_screen >= 0 && out_screen < n) {
      mac_primary_record_screen(bounds[out_screen], target_work_p, display_ids ? display_ids[out_screen] : 0, NO);
    }
  } else if (how == 2) {
    int norm_idx = has_normal ? mb_place_pick_saved_screen(saved_normal_p, bounds, works, n) : -1;
    primary_normal_display_id =
        (has_normal && norm_idx >= 0 && norm_idx < n && display_ids) ? display_ids[norm_idx] : 0;
    MbPlaceRect restore_p;
    if (has_normal && norm_idx >= 0 && norm_idx < n) {
      MbPlaceRect norm_work_p = (works && mb_place_rect_ok_finite(works[norm_idx])) ? works[norm_idx] : bounds[norm_idx];
      restore_p = mb_place_hold(saved_normal_p, norm_work_p, lw, lh);
    } else {
      double want_w = has_normal ? saved_normal_p.w : default_w;
      double want_h = has_normal ? saved_normal_p.h : default_h;
      MbPlaceRect cand = {0.0, 0.0, want_w, want_h};
      restore_p = mb_place_hold(cand, target_work_p, lw, lh);
      restore_p.x = target_work_p.x + (target_work_p.w - restore_p.w) / 2.0;
      restore_p.y = target_work_p.y + (target_work_p.h - restore_p.h) / 2.0;
    }
    MbPlaceRect prime_p;
    if (has_normal && norm_idx == out_screen) {
      prime_p = restore_p;
    } else {
      double want_w = has_normal ? saved_normal_p.w : default_w;
      double want_h = has_normal ? saved_normal_p.h : default_h;
      MbPlaceRect cand = {0.0, 0.0, want_w, want_h};
      prime_p = mb_place_hold(cand, target_work_p, lw, lh);
      prime_p.x = target_work_p.x + (target_work_p.w - prime_p.w) / 2.0;
      prime_p.y = target_work_p.y + (target_work_p.h - prime_p.h) / 2.0;
    }
    NSRect restore_normal = NSMakeRect(round(restore_p.x), round(restore_p.y), restore_p.w, restore_p.h);
    NSRect prime_normal = NSMakeRect(round(prime_p.x), round(prime_p.y), prime_p.w, prime_p.h);
    NSRect zoomed_target = NSMakeRect(round(at.x), round(at.y), at.w, at.h);
    // Seed AppKit's internal _userFrame on the real screen via zoom:, and guard unzoom via windowShouldZoom:toFrame:.
    [w setFrame:prime_normal display:NO];
    if (!NSEqualRects(prime_normal, zoomed_target) && w.screen && NSEqualRects(w.screen.visibleFrame, target_work)) {
      [w zoom:nil];
    }
    if (!NSEqualRects(w.frame, zoomed_target)) {
      [w setFrame:zoomed_target display:NO];
    }
    role_fit_in_work(w, NSMakeSize(min_w, min_h), target_work, has_target_work);
    slot.normalFrame = restore_normal;
    slot.normalContentSize = [w contentRectForFrameRect:restore_normal].size;
    slot.savedFrame = has_normal ? [saved_normal_str copy] : nil;
    primary_is_zoomed = YES;
    primary_zoomed_frame = [saved_zoomed_str copy];
    primary_zoomed_rect = w.frame;
    primary_zoom_restore_normal = YES;
    primary_preserve_unmoved = YES;
    primary_fallback_frame = w.frame;
    if (out_screen >= 0 && out_screen < n) {
      mac_primary_record_screen(bounds[out_screen], target_work_p, display_ids ? display_ids[out_screen] : 0, NO);
    }
  } else {
    [w setFrame:NSMakeRect(round(at.x), round(at.y), at.w, at.h) display:NO];
    role_fit_in_work(w, NSMakeSize(min_w, min_h), target_work, has_target_work);
    slot.normalFrame = NSZeroRect;
    slot.normalContentSize = NSZeroSize;
    slot.savedFrame = nil;
    primary_is_zoomed = NO;
    primary_zoomed_frame = nil;
    primary_zoomed_rect = NSZeroRect;
    primary_zoom_restore_normal = NO;
    primary_preserve_unmoved = YES;
    primary_fallback_frame = w.frame;
    primary_last_screen_valid = NO;
    primary_last_screen_from_live = NO;
    primary_last_screen_display_id = 0;
  }
  primary_launch_frame = w.frame;
  primary_launch_zoomed = w.isZoomed;
  primary_local_moved = NO;
  primary_restoring = NO;
  return how;
}

__attribute__((unused)) static int mac_primary_restore_window_with_screens(
    MBWinSlot *slot, const MbPlaceRect *bounds, const MbPlaceRect *works, int n, MbPlaceRect fb_bounds,
    MbPlaceRect fb_work, double min_w, double min_h, NSString *frame_key, NSString *state_key) {
  return mac_primary_restore_window_with_screens_ids(slot, bounds, works, NULL, n, fb_bounds, fb_work, min_w, min_h,
                                                     frame_key, state_key);
}

static int mac_primary_restore_window(MBWinSlot *slot, double min_w, double min_h) {
  if (!slot || slot.wid != 0 || !slot.win || !mac_primary_persistent()) return 0;
  MbPlaceRect stack_b[16];
  MbPlaceRect stack_w[16];
  uint32_t stack_ids[16];
  MbPlaceRect *bounds = NULL;
  MbPlaceRect *works = NULL;
  uint32_t *ids = NULL;
  int n = mac_primary_copy_live_screens(stack_b, stack_w, stack_ids, &bounds, &works, &ids);
  if (n <= 0 || !bounds) return 0;
  NSScreen *fb = mac_place_fallback_screen() ?: NSScreen.screens.firstObject;
  MbPlaceRect fb_bounds = fb ? mac_place_rect(fb.frame) : (MbPlaceRect){0, 0, 0, 0};
  MbPlaceRect fb_work = fb ? mac_place_rect(fb.visibleFrame) : (MbPlaceRect){0, 0, 0, 0};
  int how = mac_primary_restore_window_with_screens_ids(slot, bounds, works, ids, n, fb_bounds, fb_work, min_w, min_h,
                                                        mac_primary_frame_key(), mac_primary_state_key());
  if (primary_last_screen_valid) primary_last_screen_from_live = YES;
  if (bounds != stack_b) free(bounds);
  if (works != stack_w) free(works);
  if (ids && ids != stack_ids) free(ids);
  return how;
}

static int mac_primary_prepare_startup(MBWinSlot *slot, double min_w, double min_h) {
  if (!slot || slot.wid != 0 || !slot.win) return 0;
  NSWindow *w = slot.win;
  if (window_center_pending) {
    window_center_pending = 0;
    NSScreen *fb = mac_place_fallback_screen();
    role_least(w, NSMakeSize(min_w, min_h), fb);
    if (mac_primary_persistent()) {
      NSUserDefaults *ud = NSUserDefaults.standardUserDefaults;
      NSString *saved_normal_str = nil;
      NSString *saved_zoomed_str = nil;
      id raw_state = nil;
      BOOL has_state = mac_primary_read_state(ud, mac_primary_frame_key(), mac_primary_state_key(),
                                              &saved_normal_str, &saved_zoomed_str, &raw_state);
      NSRect saved_normal_ns = NSZeroRect;
      BOOL has_normal = mac_parse_saved_frame(saved_normal_str, &saved_normal_ns);
      BOOL has_zoomed = mac_parse_saved_frame(saved_zoomed_str, NULL);
      // Keep the user's saved normal size when centering at startup (never the zoomed size),
      // clamped before setFrame: so extreme finite values (e.g. 1e100) never reach AppKit.
      BOOL was_restoring = primary_restoring;
      primary_restoring = YES;
      mac_center_on_size(w, fb, has_normal ? saved_normal_ns.size : w.frame.size);
      role_fit(w, NSMakeSize(min_w, min_h), fb);
      primary_restoring = was_restoring;
      mac_primary_cache_disk_state(has_state, raw_state, saved_normal_str, has_normal);
      slot.normalFrame = NSZeroRect;
      slot.normalContentSize = NSZeroSize;
      slot.savedFrame = nil;
      primary_is_zoomed = NO;
      primary_zoomed_frame = nil;
      primary_zoomed_rect = NSZeroRect;
      primary_zoom_restore_normal = NO;
      primary_normal_display_id = 0;
      primary_last_screen_valid = NO;
      primary_last_screen_from_live = NO;
      primary_last_screen_display_id = 0;
      mac_primary_clear_relocation();
      if (has_normal || has_zoomed) {
        primary_preserve_unmoved = YES;
        primary_fallback_frame = w.frame;
      } else {
        primary_preserve_unmoved = NO;
        primary_fallback_frame = NSZeroRect;
        mac_primary_capture_initial_normal(slot);
      }
      primary_launch_frame = w.frame;
      primary_launch_zoomed = w.isZoomed;
      primary_local_moved = NO;
    } else {
      mac_center_on(w, fb);
    }
    return 0;
  }
  if (mac_primary_persistent()) {
    int how = mac_primary_restore_window(slot, min_w, min_h);
    if (how == 0) mac_primary_capture_initial_normal(slot);
    return how;
  }
  return 0;
}

static void mac_primary_install_observers(MBWinSlot *slot) {
  if (!slot || slot.wid != 0 || !slot.win) return;
  NSWindow *w = slot.win;
  if (!slot.observers) slot.observers = [NSMutableArray new];
  __weak MBWinSlot *weak_slot = slot;
  for (NSNotificationName name in @[ NSWindowWillMoveNotification, NSWindowWillStartLiveResizeNotification ]) {
    [slot.observers addObject:[[NSNotificationCenter defaultCenter]
        addObserverForName:name
                    object:w
                     queue:nil
                usingBlock:^(NSNotification *n) {
                  (void)n;
                  mac_primary_clear_relocation();
                }]];
  }
  for (NSNotificationName name in @[ NSWindowDidMoveNotification, NSWindowDidResizeNotification,
                                     NSWindowDidEndLiveResizeNotification ]) {
    [slot.observers addObject:[[NSNotificationCenter defaultCenter]
        addObserverForName:name
                    object:w
                     queue:nil
                usingBlock:^(NSNotification *n) {
                  (void)n;
                  mac_primary_schedule_save(weak_slot);
                }]];
  }
}

// Centred in `screen`'s work area (never [NSWindow center], which is the main screen's), with `want` clamped
// before calling setFrame: so extreme finite saved dimensions never reach AppKit.
static void mac_center_on_size(NSWindow *w, NSScreen *screen, NSSize want) {
  if (!w || !screen) {
    [w center];
    return;
  }
  MbPlaceIn in = {0};
  in.bounds = mac_place_rect(screen.frame);
  in.work = mac_place_rect(screen.visibleFrame);
  in.want_w = isfinite(want.width) && want.width > 0 ? want.width : w.frame.size.width;
  in.want_h = isfinite(want.height) && want.height > 0 ? want.height : w.frame.size.height;
  in.least_w = isfinite(w.minSize.width) && w.minSize.width > 0 ? w.minSize.width : 0.0;
  in.least_h = isfinite(w.minSize.height) && w.minSize.height > 0 ? w.minSize.height : 0.0;
  in.y_up = 1;
  MbPlaceRect r;
  mb_place_window(&in, &r);
  if (!mb_place_rect_ok_finite(r)) {
    [w center];
    return;
  }
  [w setFrame:NSMakeRect(round(r.x), round(r.y), r.w, r.h) display:NO];
}

static void mac_center_on(NSWindow *w, NSScreen *screen) {
  if (!w) return;
  mac_center_on_size(w, screen, w.frame.size);
}

static int mac_non_overlay_win_count(void) {
  int n = 0;
  for (NSNumber *k in win_slots) {
    if (!win_slots[k].overlay) n++;
  }
  return n;
}

// Window closed by the person or the app. Tell the app between frames unless it asked for the close.
static void win_closed(int wid) {
  MBWinSlot *slot = win_slot_of(wid);
  if (!slot || wid == 0) return;
  BOOL was_overlay = slot.overlay;
  mac_pinch_cancel_view(slot.view, wid);
  mac_pointer_lock_release_window(wid, slot.win);
  double trace_t0 = mac_frame_trace_on() ? CACurrentMediaTime() : 0;
  mb_spin_drop(wid);
  if (win_active == wid) win_use(0);
  slot.a11yGen = 0;
  slot.a11yNodes = nil;
  slot.a11yElements = nil;
  slot.a11ySel = -1;
  slot.a11ySelWords = nil;
  [slot.view.link invalidate];
  slot.view.link = nil;
  [slot.buttonsLink invalidate];
  slot.buttonsLink = nil;
  for (id obs in slot.observers) [[NSNotificationCenter defaultCenter] removeObserver:obs];
  [slot.observers removeAllObjects];
  slot.hasOccObserver = NO;
  slot.cachedOccVisible = -1;
  if (!mac_quitting) role_keep(slot, NO);
  mac_backdrop_rect_reset_slot(slot);
  mb_render_set_clear(wid, 0);
  mb_hit_rects_free(&slot->hitRects);
  mac_embed_hit_clear_drag(slot);
  BOOL was_app_closing = slot.closing;
  mac_stream_window_closed(wid);
  mac_mission_control_detach_window(slot);
  slot.hideGen++;
  win_slot_remove(wid);
  mac_hit_rects_sync_monitors();
  mac_outside_disarm(nil);
  mac_mission_control_sync_timer();
  mac_streams_refilter();
  // (its wake gone with it: the run's the earliest of those left, armed where it is not yet)
  wake_recount();
  wake_rearm();
  mb_views_forget(wid);
  mb_render_forget(wid);
  if (!was_overlay && !embed_mode && !in_bundle() && !window_run() && mac_non_overlay_win_count() == 1 && !win_slot_of(0).win.visible) exit(0);
  if (wid > 0 && wid < MB_WINS && mb_win_close_should_tell(was_app_closing ? 1 : 0)) {
    unsigned cgen = mb_win_gen_next(&win_close_gen_next);
    win_close_pending[wid] = 1;
    win_close_gen[wid] = cgen;
    dispatch_async(dispatch_get_main_queue(), ^{
      if (!mb_win_close_tell_valid(wid, cgen, win_slot_of(wid) != nil ? 1 : 0,
                                   win_close_pending[wid], win_close_gen[wid])) {
        return;
      }
      win_close_pending[wid] = 0;
      if (outside_cb) outside_cb(MB_OUTSIDE_WINDOW, wid, -1);
    });
  }
  // (the last window shown beside the first in the tray closed: the app out of the Dock again)
  mac_sync_tray_dock_policy();
  tell_state();
  if (trace_t0 > 0)
    fprintf(stderr, "invar.trace win_closed wid=%d ms=%.3f\n", wid, (CACurrentMediaTime() - trace_t0) * 1000.0);
}

// What the app opens a window as (mb_host_windows' 1): its spec's field, nil (0) where it says none.
static NSString *spec_text(NSDictionary *spec, NSString *key) {
  id v = spec[key];
  return [v isKindOfClass:NSString.class] ? v : nil;
}
static double spec_num(NSDictionary *spec, NSString *key) {
  id v = spec[key];
  return [v isKindOfClass:NSNumber.class] ? [v doubleValue] : 0;
}

// A window of this run for `what` (@hostapi.window_open_id): its id, 0 where none. `what` a spec (a JSON object:
// role, title, w, h, minW, minH, inset, each left out as the first's), else the app's words for what it shows. As
// large as the first is now, down and to the right of it, its title the first's, its top row the app's as the first's,
// but for what the spec says. One of a role (an app's bundle, a run nobody stands for aside) is where the last of the
// role was left (its frame kept under the role, AppKit's autosave); a second of a role open beside the first of it,
// down and to the right of the last one opened, never over it.
static BOOL spec_exact_wid(id v, int *out_wid) {
  if (![v isKindOfClass:NSNumber.class] || [v isKindOfClass:[@YES class]]) return NO;
  double d = [v doubleValue];
  if (!isfinite(d) || d < 0.0 || d >= (double)MB_WINS) return NO;
  int w = (int)d;
  if ((double)w != d) return NO;
  *out_wid = w;
  return YES;
}

static int win_open_overlay(NSDictionary *spec) {
  if (embed_mode) return 0;
  int cover_wid = -1;
  if (!spec_exact_wid(spec[@"coverOf"], &cover_wid)) return 0;
  MBWinSlot *coverSlot = win_slot_of(cover_wid);
  if (!coverSlot || !coverSlot.win || coverSlot.embedded || coverSlot.closing || coverSlot.overlay) return 0;
  NSWindow *belowWin = nil;
  id belowVal = spec[@"below"];
  if (belowVal && belowVal != [NSNull null]) {
    int below_wid = -1;
    if (!spec_exact_wid(belowVal, &below_wid)) return 0;
    MBWinSlot *belowSlot = win_slot_of(below_wid);
    if (!belowSlot || !belowSlot.win || belowSlot.embedded || belowSlot.closing || belowSlot.overlay) return 0;
    if (!belowSlot.win.isVisible || belowSlot.win.isMiniaturized || mac_slot_held_hidden(belowSlot) || belowSlot.hiddenByApp) return 0;
    belowWin = belowSlot.win;
  }
  int wid = 0;
  for (int k = 1; k < MB_WINS; k++) {
    if (mb_win_slot_can_open(win_slot_of(k) != nil ? 1 : 0, win_close_pending[k])) {
      wid = k;
      break;
    }
  }
  if (!wid) return 0;

  NSRect frame = mb_apple_overlay_screen_frame(coverSlot.win);
  NSRect r = NSMakeRect(0, 0, frame.size.width, frame.size.height);
  NSWindowStyleMask style = NSWindowStyleMaskBorderless | NSWindowStyleMaskNonactivatingPanel;
  MBOverlayPanel *p = [[MBOverlayPanel alloc] initWithContentRect:frame
                                                        styleMask:style
                                                          backing:NSBackingStoreBuffered
                                                            defer:NO];
  if (!p) return 0;
  mb_apple_overlay_configure_panel(p, belowWin != nil);
  p.sharingType = NSWindowSharingNone;
  p.accessibilityElement = NO;

  NSView *box = [[NSView alloc] initWithFrame:r];
  box.wantsLayer = YES;
  box.layer.backgroundColor = NULL;
  box.layer.opaque = NO;
  NSView *under = mb_views_root_of(wid, NSRectToCGRect(r));
  under.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
  [box addSubview:under];
  win_making = wid;
  MBView *v = [[MBView alloc] initWithFrame:r];
  win_making = 0;
  [v unregisterDraggedTypes];
  v.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
  [box addSubview:v];
  p.contentView = box;
  mb_render_set_clear(wid, 1);
  mac_apply_clear_surface(p, box, under, v, YES);

  MBWinSlot *slot = [MBWinSlot new];
  slot.wid = wid;
  slot.win = p;
  slot.box = box;
  slot.view = v;
  slot.a11yNodes = [NSMutableDictionary new];
  slot.a11yElements = [NSMutableDictionary new];
  slot.overlay = YES;
  slot.panel = YES;
  slot.keepWarm = YES;
  slot.clearWindow = YES;
  slot.noActivate = YES;
  slot.ignoresMouseEvents = YES;
  slot.excludeFromCapture = YES;
  slot.outsideDismiss = 0;
  slot.hiddenByApp = NO;
  static int overlay_opened;
  slot.opened = ++overlay_opened;
  win_slot_set(wid, slot);
  mac_streams_refilter();
  p.delegate = (id<NSWindowDelegate>)NSApp.delegate;

  slot.observers = [NSMutableArray new];
  [slot.observers addObject:[[NSNotificationCenter defaultCenter] addObserverForName:NSWindowWillCloseNotification
                                                                              object:p queue:nil
                                                                          usingBlock:^(NSNotification *n) { (void)n; win_closed(wid); }]];
  __weak MBView *seen = v;
  __weak NSWindow *weak_win = p;
  for (NSNotificationName name in @[ NSWindowDidChangeOcclusionStateNotification, NSWindowDidDeminiaturizeNotification,
                                     NSWindowDidMiniaturizeNotification ])
    [slot.observers addObject:[[NSNotificationCenter defaultCenter] addObserverForName:name object:p queue:nil
                                                                            usingBlock:^(NSNotification *n) {
                                                                              NSWindow *ww = weak_win;
                                                                              if (ww) mb_views_set_window_visible(wid, ww.isVisible && !ww.isMiniaturized ? 1 : 0);
                                                                              BOOL isOcc = [n.name isEqualToString:NSWindowDidChangeOcclusionStateNotification];
                                                                              BOOL occVisible = isOcc && (ww.occlusionState & NSWindowOcclusionStateVisible) != 0;
                                                                              MBWinSlot *oslot = win_slot_of(wid);
                                                                              if (oslot) {
                                                                                if (isOcc) {
                                                                                  oslot.cachedOccVisible = occVisible ? 1 : 0;
                                                                                  oslot.revealing = NO;
                                                                                  oslot.revealUntil = 0;
                                                                                } else {
                                                                                  oslot.cachedOccVisible = -1;
                                                                                }
                                                                              }
                                                                              if (occVisible) clear_stale_sleep_if_active(ww);
                                                                              if ([n.name isEqualToString:NSWindowDidDeminiaturizeNotification] || occVisible)
                                                                                [seen requestFrame];
                                                                              tell_state();
                                                                            }]];
  slot.hasOccObserver = YES;
  [slot.observers addObject:[[NSNotificationCenter defaultCenter] addObserverForName:NSWindowDidChangeScreenNotification
                                                                              object:p queue:nil
                                                                          usingBlock:^(NSNotification *n) {
                                                                            (void)n;
                                                                            screen_changed(weak_win);
                                                                          }]];
  [slot.observers addObject:[[NSNotificationCenter defaultCenter] addObserverForName:NSWindowDidChangeScreenProfileNotification
                                                                              object:p queue:nil
                                                                          usingBlock:^(NSNotification *n) {
                                                                            (void)n;
                                                                            invalidate_view_screen_rate_cache(seen);
                                                                            invalidate_screen_max_hz_for_window(weak_win);
                                                                            mac_sync_window_gamut_for_window(weak_win);
                                                                          }]];
  v.held = YES;
  p.alphaValue = 0;
  p.ignoresMouseEvents = YES;
  mb_apple_overlay_order_panel(p, frame, belowWin);
  mac_sync_window_gamut_for_window(p);
  request_held_frame(v);
  return wid;
}

static BOOL mac_spec_strict_bool(id val) {
  return [val isKindOfClass:NSNumber.class] &&
         CFGetTypeID((__bridge CFTypeRef)val) == CFBooleanGetTypeID() &&
         [val boolValue];
}

static int mac_secondary_pick_target_with_screens(BOOL at_cursor, BOOL restore_screen, BOOL has_same,
                                                  BOOL has_saved, NSRect saved,
                                                  const MbPlaceRect *bounds, const MbPlaceRect *works, int n,
                                                  int default_idx, BOOL *out_saved_matched) {
  int matched = 0;
  int idx = mb_place_pick_secondary_screen(at_cursor ? 1 : 0, restore_screen ? 1 : 0, has_same ? 1 : 0,
                                           has_saved ? 1 : 0, mac_place_rect(saved), bounds, works, n,
                                           default_idx, &matched);
  if (out_saved_matched) *out_saved_matched = matched != 0;
  return idx;
}

static int mac_secondary_place_with_screens(NSWindow *w, NSString *role, BOOL panel, BOOL borderless,
                                            BOOL at_cursor, BOOL restore_screen, MBWinSlot *same,
                                            BOOL has_saved, NSRect saved, MBWinSlot *near_same, NSWindow *anchor,
                                            int wid, double min_w, double min_h,
                                            const MbPlaceRect *bounds, const MbPlaceRect *works, int n,
                                            int default_idx, int *out_screen, BOOL *out_saved_matched) {
  BOOL allow_saved = !panel && !borderless;
  BOOL eff_restore = allow_saved && restore_screen;
  BOOL eff_has_saved = allow_saved && role.length > 0 && !same && has_saved;
  BOOL saved_matched = NO;
  int idx = mac_secondary_pick_target_with_screens(at_cursor, eff_restore, same != nil, eff_has_saved, saved,
                                                   bounds, works, n, default_idx, &saved_matched);
  if (out_saved_matched) *out_saved_matched = saved_matched;
  if (out_screen) *out_screen = idx;
  if (idx < 0 || idx >= n || !bounds) return 0;
  MbPlaceRect target_bounds = bounds[idx];
  MbPlaceRect target_work = (works && mb_place_rect_ok_finite(works[idx])) ? works[idx] : target_bounds;
  BOOL has_work = mb_place_rect_ok_finite(target_work);
  NSRect work_ns = NSMakeRect(target_work.x, target_work.y, target_work.w, target_work.h);
  if (saved_matched) anchor = nil;
  if (role.length && allow_saved) role_least_in_work(w, NSMakeSize(min_w, min_h), work_ns, has_work);
  MbPlaceIn in = {0};
  in.bounds = target_bounds;
  in.work = target_work;
  in.y_up = 1;
  in.same_step = 28;
  in.anchor_step = mb_place_anchor_step(wid, 1.0);
  if (same && !NSIsEmptyRect(same.normalFrame)) [w setContentSize:same.normalContentSize];
  mb_place_pick_size(0, 0, 0, eff_has_saved, saved.size.width, saved.size.height, w.frame.size.width,
                     w.frame.size.height, &in.want_w, &in.want_h);
  in.least_w = w.minSize.width;
  in.least_h = w.minSize.height;
  if (near_same && allow_saved) {
    in.has_same = 1;
    in.same = mac_place_rect(NSIsEmptyRect(near_same.normalFrame) ? near_same.win.frame : near_same.normalFrame);
  }
  in.has_saved = eff_has_saved ? 1 : 0;
  in.saved = mac_place_rect(saved);
  in.saved_matched = (eff_has_saved && saved_matched) ? 1 : 0;
  // (a panel or a borderless window: centred on the screen, as ever, now the target's)
  if (anchor && allow_saved && !saved_matched && !at_cursor) {
    in.has_anchor = 1;
    in.anchor = mac_place_rect(anchor.frame);
  }
  MbPlaceRect at;
  int how = mb_place_window(&in, &at);
  [w setFrame:NSMakeRect(round(at.x), round(at.y), at.w, at.h) display:NO];
  if (role.length && allow_saved) role_fit_in_work(w, NSMakeSize(min_w, min_h), work_ns, has_work);
  return how;
}

static int win_open(NSString *what) {
  if (!win_slots || win_slots.count >= MB_WINS) return 0;
  NSDictionary *spec = nil;
  if ([what hasPrefix:@"{"]) {
    id j = [NSJSONSerialization JSONObjectWithData:[what dataUsingEncoding:NSUTF8StringEncoding] options:0 error:nil];
    if ([j isKindOfClass:NSDictionary.class]) spec = j;
  }
  id ovVal = spec[@"overlay"];
  if ([ovVal isKindOfClass:NSNumber.class] &&
      CFGetTypeID((__bridge CFTypeRef)ovVal) == CFBooleanGetTypeID() &&
      [ovVal boolValue])
    return win_open_overlay(spec);
  NSString *role = spec_text(spec, @"role") ?: @"", *given_title = spec_text(spec, @"title");
  double spec_w = spec_num(spec, @"w"), spec_h = spec_num(spec, @"h");
  double min_w = spec_num(spec, @"minW") > 0 ? spec_num(spec, @"minW") : setup_min_w;
  double min_h = spec_num(spec, @"minH") > 0 ? spec_num(spec, @"minH") : setup_min_h;
  BOOL panel = [spec[@"panel"] isEqual:@YES];
  BOOL borderless = !panel && [spec[@"borderless"] isEqual:@YES];
  int desired_level = parse_window_level(spec[@"level"], panel ? 3 : 0);
  BOOL step_down = [spec[@"stepDownOnResign"] isEqual:@YES];
  BOOL clear = [spec[@"clear"] isKindOfClass:NSNumber.class] ? [spec[@"clear"] boolValue] : panel;
  BOOL no_activate = [spec[@"noActivate"] isEqual:@YES];
  BOOL ignores_mouse = [spec[@"ignoresMouseEvents"] isEqual:@YES];
  BOOL exclude_capture = [spec[@"excludeFromCapture"] isEqual:@YES];
  BOOL exclude_own_capture = [spec[@"excludeFromOwnCapture"] isEqual:@YES];
  double corner_radius = spec_num(spec, @"cornerRadius");
  if (!(corner_radius > 0.0) || !isfinite(corner_radius)) corner_radius = 0.0;
  BOOL keep_warm = [spec[@"keepWarm"] isEqual:@YES];
  BOOL want_visible = ![spec[@"visible"] isEqual:@NO];
  BOOL at_cursor = [spec[@"atCursor"] isEqual:@YES];
  BOOL restore_screen = mac_spec_strict_bool(spec[@"restoreScreen"]);
  int from_wid = [spec[@"fromWindow"] isKindOfClass:NSNumber.class] && ![spec[@"fromWindow"] isKindOfClass:[@YES class]]
                     ? mb_place_from_wid([spec[@"fromWindow"] doubleValue])
                     : -1;
  BOOL has_x = [spec[@"x"] isKindOfClass:NSNumber.class], has_y = [spec[@"y"] isKindOfClass:NSNumber.class];
  double spec_x = has_x ? [spec[@"x"] doubleValue] : 0.0, spec_y = has_y ? [spec[@"y"] doubleValue] : 0.0;
  BOOL inset = (panel || borderless)
                   ? NO
                   : ([spec[@"inset"] isKindOfClass:NSNumber.class] ? [spec[@"inset"] boolValue] : setup_inset != 0);
  if (panel || borderless || has_x || has_y) role = nil;
  MBWinSlot *same = role_same(role, nil);
  int wid = 0;
  for (int k = 1; k < MB_WINS; k++)
    if (mb_win_slot_can_open(win_slot_of(k) != nil ? 1 : 0, win_close_pending[k])) {
      wid = k;
      break;
    }
  if (!wid) return 0;
  NSWindow *first = win_slot_of(0).win;
  NSRect fr = first ? [first contentRectForFrameRect:first.frame] : NSMakeRect(120, 120, 900, 720);
  NSRect r = NSMakeRect(0, 0, spec_w > 0 ? spec_w : fr.size.width, spec_h > 0 ? spec_h : fr.size.height);
  // (its frame's answers before its slot is: buttons_inset_of)
  making_inset = inset ? 1 : 0;
  NSWindow *w = nil;
  if (panel) {
    NSWindowStyleMask pstyle = NSWindowStyleMaskBorderless | NSWindowStyleMaskNonactivatingPanel;
    MBPanel *p = [[MBPanel alloc] initWithContentRect:r styleMask:pstyle backing:NSBackingStoreBuffered defer:NO];
    p.floatingPanel = YES;
    p.becomesKeyOnlyIfNeeded = NO;
    p.hidesOnDeactivate = NO;
    p.level = mac_ns_level(desired_level);
    p.collectionBehavior = NSWindowCollectionBehaviorCanJoinAllSpaces |
                           NSWindowCollectionBehaviorFullScreenAuxiliary |
                           NSWindowCollectionBehaviorStationary |
                           NSWindowCollectionBehaviorIgnoresCycle;
    // Disable default utility-panel open/close WindowServer animations so transparent CAMetalLayer panels disappear
    // atomically without compositing `(0,0,0,0)` outer corners into solid black during orderOut:/close transitions.
    p.animationBehavior = NSWindowAnimationBehaviorNone;
    w = p;
  } else if (borderless) {
    w = [[MBWindow alloc] initWithContentRect:r
                                    styleMask:NSWindowStyleMaskBorderless
                                      backing:NSBackingStoreBuffered
                                        defer:NO];
  } else {
    NSWindowStyleMask style = NSWindowStyleMaskTitled | NSWindowStyleMaskClosable | NSWindowStyleMaskResizable |
                              NSWindowStyleMaskMiniaturizable;
    if (inset) style |= NSWindowStyleMaskFullSizeContentView;
    w = [[MBWindow alloc] initWithContentRect:r styleMask:style backing:NSBackingStoreBuffered defer:NO];
    // AppKit can ignore toggleFullScreen: at floating levels unless the window is explicitly primary.
    w.collectionBehavior |= NSWindowCollectionBehaviorFullScreenPrimary;
  }
  w.releasedWhenClosed = NO;
  w.title = given_title.length ? given_title : (first.title ?: @"");
  if (!role.length && !panel && !borderless && (min_w > 0 || min_h > 0)) w.contentMinSize = NSMakeSize(min_w, min_h);
  if (inset) {
    w.titlebarAppearsTransparent = YES;
    w.titleVisibility = NSWindowTitleHidden;
  }
  if (clear) {
    w.opaque = NO;
    w.backgroundColor = NSColor.clearColor;
    w.hasShadow = NO;
    w.animationBehavior = NSWindowAnimationBehaviorNone;
  }
  if (ignores_mouse) w.ignoresMouseEvents = YES;
  if (exclude_capture) w.sharingType = NSWindowSharingNone;
  NSView *box = [[NSView alloc] initWithFrame:r];
  box.wantsLayer = YES;
  box.layer.backgroundColor = clear ? NULL : the_box.layer.backgroundColor;
  if (clear) box.layer.opaque = NO;
  NSView *under = mb_views_root_of(wid, NSRectToCGRect(r));
  under.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
  [box addSubview:under];
  win_making = wid;
  MBView *v = [[MBView alloc] initWithFrame:r];
  win_making = 0;
  v.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
  [box addSubview:v];
  w.contentView = box;
  if (clear) {
    mb_render_set_clear(wid, 1);
    mac_apply_clear_surface(w, box, under, v, YES);
  }
  MBWinSlot *slot = [MBWinSlot new];
  slot.wid = wid;
  slot.win = w;
  slot.box = box;
  slot.view = v;
  slot.a11yNodes = [NSMutableDictionary new];
  slot.a11yElements = [NSMutableDictionary new];
  slot.role = role;
  slot.inset = inset;
  slot.panel = panel;
  slot.borderless = borderless;
  slot.cornerRadius = (panel || borderless) ? corner_radius : 0.0;
  slot.keepWarm = keep_warm;
  slot.desiredLevel = desired_level;
  slot.stepDownOnResign = step_down;
  slot.clearWindow = clear ? YES : NO;
  slot.noActivate = no_activate;
  slot.ignoresMouseEvents = ignores_mouse;
  slot.excludeFromCapture = exclude_capture;
  slot.excludeFromOwnCapture = exclude_own_capture;
  id outside = spec[@"dismissOnOutsideClick"];
  slot.outsideDismiss = [outside isKindOfClass:NSNumber.class] ? ([outside boolValue] ? 1 : 0) : -1;
  slot.hiddenByApp = !want_visible;
  static int opened;
  slot.opened = ++opened;
  win_slot_set(wid, slot);
  mac_apply_slot_round(slot);
  mac_streams_refilter();
  if (step_down) mac_ensure_resign_observers();
  mac_apply_slot_level(slot);
  making_inset = -1;
  // (the app's delegate: windowShouldClose lets it close, the run going on)
  w.delegate = (id<NSWindowDelegate>)NSApp.delegate;
  if (same) role_snapshot(same);
  if (has_x || has_y) {
    NSRect frame_r = [w frameRectForContentRect:r];
    [w setFrame:top_left_to_cocoa(spec_x, spec_y, frame_r.size.width, frame_r.size.height) display:NO];
  } else if (!(mac_screen_at_cursor() ?: NSScreen.screens.firstObject)) {
    [w center];
  } else {
    // The screen it opens on: with restoreScreen (ordinary role window, no live sibling, not atCursor), the online
    // screen holding its saved frame; else the window the app acts from's, else the pointer's. Nothing of another
    // screen's but a size: mac_place_anchor, window_place.h.
    NSRect saved = NSZeroRect;
    BOOL has_saved = role.length && !same && role_persistent() && mac_role_saved_frame(role, &saved);
    NSArray<NSScreen *> *screens = NSScreen.screens;
    NSUInteger sn = screens.count;
    int count = sn <= (NSUInteger)INT_MAX ? (int)sn : 0;
    MbPlaceRect stack_b[16];
    MbPlaceRect stack_w[16];
    MbPlaceRect *bounds = NULL;
    MbPlaceRect *works = NULL;
    if (count > 0) {
      bounds = count <= 16 ? stack_b : (MbPlaceRect *)malloc((size_t)count * sizeof(MbPlaceRect));
      works = count <= 16 ? stack_w : (MbPlaceRect *)malloc((size_t)count * sizeof(MbPlaceRect));
      if (!bounds || !works) {
        if (bounds && bounds != stack_b) free(bounds);
        if (works && works != stack_w) free(works);
        bounds = NULL;
        works = NULL;
        count = 0;
      } else {
        for (int i = 0; i < count; i++) {
          bounds[i] = mac_place_rect(screens[(NSUInteger)i].frame);
          works[i] = mac_place_rect(screens[(NSUInteger)i].visibleFrame);
        }
      }
    }
    BOOL saved_matched = NO;
    int picked = count > 0 ? mac_secondary_pick_target_with_screens(at_cursor, restore_screen, same != nil, has_saved,
                                                                    saved, bounds, works, count, -1, &saved_matched)
                           : -1;
    NSWindow *anchor = nil;
    NSScreen *target = nil;
    int target_idx = -1;
    if (saved_matched && picked >= 0 && picked < count) {
      target = screens[(NSUInteger)picked];
      target_idx = picked;
    } else {
      anchor = at_cursor ? nil : mac_place_anchor(from_wid);
      target = anchor ? anchor.screen : (at_cursor ? mac_screen_at_cursor() : mac_place_fallback_screen());
      if (target && count > 0) {
        NSUInteger idx = [screens indexOfObjectIdenticalTo:target];
        if (idx != NSNotFound && idx < (NSUInteger)count) target_idx = (int)idx;
      }
    }
    if (!target) {
      [w center];
    } else {
      MBWinSlot *near_same = (panel || borderless || saved_matched) ? nil : role_same_on(role, target, slot);
      NSWindow *anchor_for_place = (!saved_matched && anchor && anchor.screen == target) ? anchor : nil;
      if (target_idx >= 0 && target_idx < count) {
        mac_secondary_place_with_screens(w, role, panel, borderless, at_cursor, restore_screen, same, has_saved,
                                         saved, near_same, anchor_for_place, wid, min_w, min_h, bounds, works, count,
                                         target_idx, NULL, NULL);
      } else {
        MbPlaceRect one_b = mac_place_rect(target.frame);
        MbPlaceRect one_w = mac_place_rect(target.visibleFrame);
        mac_secondary_place_with_screens(w, role, panel, borderless, at_cursor, NO, same, has_saved, saved,
                                         near_same, anchor_for_place, wid, min_w, min_h, &one_b, &one_w, 1, 0,
                                         NULL, NULL);
      }
    }
    if (bounds && bounds != stack_b) free(bounds);
    if (works && works != stack_w) free(works);
  }
  slot.observers = [NSMutableArray new];
  if (role.length) {
    role_snapshot(slot);
    __weak MBWinSlot *weak_slot = slot;
    for (NSNotificationName name in @[ NSWindowDidResizeNotification, NSWindowDidMoveNotification,
                                       NSWindowDidEndLiveResizeNotification ])
      [slot.observers addObject:[[NSNotificationCenter defaultCenter] addObserverForName:name object:w queue:nil
          usingBlock:^(NSNotification *n) { role_snapshot(weak_slot); }]];
  }
  for (NSNotificationName name in @[ NSWindowDidBecomeKeyNotification, NSWindowDidResignKeyNotification ])
    [slot.observers addObject:[[NSNotificationCenter defaultCenter] addObserverForName:name object:w queue:nil
                                                                            usingBlock:^(NSNotification *n) {
                                                                              BOOL became = [n.name isEqualToString:NSWindowDidBecomeKeyNotification];
                                                                              window_modifiers(wid, became);
                                                                              tell_state();
                                                                              MBWinSlot *ks = win_slot_of(wid);
                                                                              if (ks.win != n.object) ks = nil;
                                                                              if (became) {
                                                                                mac_outside_arm(ks);
                                                                                return;
                                                                              }
                                                                              if (ks.view) mac_pinch_cancel_view(ks.view, wid);
                                                                              // (once: not again where a click outside said it, nor twice)
                                                                              mac_outside_say_blur(ks, wid);
                                                                            }]];
  [slot.observers addObject:[[NSNotificationCenter defaultCenter] addObserverForName:NSWindowWillCloseNotification
                                                                              object:w queue:nil
                                                                          usingBlock:^(NSNotification *n) { win_closed(wid); }]];
  // (full screen lifecycle is observed via MBAppDelegate's NSWindowDelegate methods)
  // (seen again, uncovered or out of the Dock: drawn as it is now, the app told whether any window is seen; the view
  // not held by what is told)
  __weak MBView *seen = v;
  __weak NSWindow *weak_win = w;
  [slot.observers addObject:[[NSNotificationCenter defaultCenter] addObserverForName:NSWindowWillMiniaturizeNotification
                                                                              object:w queue:nil
                                                                          usingBlock:^(NSNotification *n) {
                                                                            mac_pinch_cancel_view(seen, wid);
                                                                            mac_pointer_lock_release_window(wid, (NSWindow *)n.object);
                                                                          }]];
  for (NSNotificationName name in @[ NSWindowDidChangeOcclusionStateNotification, NSWindowDidDeminiaturizeNotification,
                                     NSWindowDidMiniaturizeNotification ])
    [slot.observers addObject:[[NSNotificationCenter defaultCenter] addObserverForName:name object:w queue:nil
                                                                            usingBlock:^(NSNotification *n) {
                                                                              NSWindow *ww = weak_win;
                                                                              if (ww) mb_views_set_window_visible(wid, ww.isVisible && !ww.isMiniaturized ? 1 : 0);
                                                                              BOOL isOcc = [n.name isEqualToString:NSWindowDidChangeOcclusionStateNotification];
                                                                              BOOL occVisible = isOcc && (ww.occlusionState & NSWindowOcclusionStateVisible) != 0;
                                                                              MBWinSlot *oslot = win_slot_of(wid);
                                                                              if (oslot) {
                                                                                if (isOcc) {
                                                                                  oslot.cachedOccVisible = occVisible ? 1 : 0;
                                                                                  oslot.revealing = NO;
                                                                                  oslot.revealUntil = 0;
                                                                                } else {
                                                                                  oslot.cachedOccVisible = -1;
                                                                                }
                                                                              }
                                                                              if (occVisible) clear_stale_sleep_if_active(ww);
                                                                              if ([n.name isEqualToString:NSWindowDidDeminiaturizeNotification] || occVisible)
                                                                                [seen requestFrame];
                                                                              tell_state();
                                                                              if (!isOcc) mac_mission_control_sync_timer();
                                                                            }]];
  slot.hasOccObserver = YES;
  [slot.observers addObject:[[NSNotificationCenter defaultCenter] addObserverForName:NSWindowDidChangeScreenNotification
                                                                              object:w queue:nil
                                                                          usingBlock:^(NSNotification *n) {
                                                                            screen_changed(weak_win);
                                                                          }]];
  [slot.observers addObject:[[NSNotificationCenter defaultCenter] addObserverForName:NSWindowDidChangeScreenProfileNotification
                                                                              object:w queue:nil
                                                                          usingBlock:^(NSNotification *n) {
                                                                            (void)n;
                                                                            invalidate_view_screen_rate_cache(seen);
                                                                            invalidate_screen_max_hz_for_window(weak_win);
                                                                            mac_sync_window_gamut_for_window(weak_win);
                                                                          }]];
  // (out of sight till its first frame is drawn, on the screen so that it is drawn at its size and scale there: a
  // frame of the window on its own, as soon as the app has said what it shows, the run's frames not waited for; never
  // in the call that opens it, from the app's own handler or frame, which has not yet said what the window shows)
  v.held = YES;
  mac_mission_control_attach_window(slot);
  mac_mission_control_sync_app_observers();
  w.alphaValue = 0;
  w.ignoresMouseEvents = YES;
  [w orderFront:nil];
  mac_sync_window_gamut_for_window(w);
  [w makeFirstResponder:v];
  request_held_frame(v);
  return wid;
}

// Window `v`'s held first frame drawn (drawFrame, its transaction committed): the window shown, key and taking the
// pointer. A frame that drew nothing on it (its size none yet) keeps it held for the next.
static void held_shown(MBView *v) {
  NSWindow *w = v.window;
  if (!v.held || !w || NSIsEmptyRect(v.bounds)) return;
  MBWinSlot *slot = slot_of_window(w);
  BOOL activate = slot.activateOnReveal;
  slot.activateOnReveal = NO;
  v.held = NO;
  if (slot && slot.overlay) {
    v.held = NO;
    w.ignoresMouseEvents = YES;
    w.alphaValue = 1;
    slot_revealed(slot);
    mb_views_set_window_visible(slot.wid, 1);
    mac_streams_refilter();
    tell_state();
    return;
  }
  if (slot && slot.hiddenByApp) {
    slot.cachedOccVisible = -1;
    [w orderOut:nil];
    mac_apply_slot_mouse_passthrough(slot, [NSEvent mouseLocation]);
    w.alphaValue = 1;
    mb_views_set_window_visible(slot.wid, 0);
    mac_mission_control_sync_timer();
    tell_state();
    return;
  }
  if (slot) mac_apply_slot_mouse_passthrough(slot, [NSEvent mouseLocation]);
  else w.ignoresMouseEvents = NO;
  mac_hit_rects_sync_monitors();
  w.alphaValue = 1;
  slot_revealed(slot);
  if (slot) {
    mac_apply_slot_level(slot);
    mb_views_set_window_visible(slot.wid, 1);
  }
  if (slot && slot.wantsKeyNoActivate) {
    slot.wantsKeyNoActivate = NO;
    [w orderFrontRegardless];
    if (slot.panel) {
      [w makeKeyWindow];
      [w makeFirstResponder:v];
    }
  } else if (slot && slot.noActivate) {
    [w orderFrontRegardless];
  } else if (slot && slot.panel) {
    [w orderFrontRegardless];
    [w makeKeyWindow];
    if (mac_slot_may_focus(slot)) [w makeFirstResponder:v];
  } else {
    [w makeKeyAndOrderFront:nil];
    if (activate) [NSApp activateIgnoringOtherApps:YES];
  }
  tray_panel_shown(slot);
  if (slot) mac_outside_arm(slot);
  mac_mission_control_sync_timer();
  mac_streams_refilter();
  tell_state();
}

// Whether `v`'s window should render/present right now: excludes hidden, miniaturized, occluded, or asleep windows
// even when another window in the process is visible (so an occluded window never blocks the shared Metal `present_q`
// on `[CAMetalLayer nextDrawable]` or trips the 250 ms wedged-link rebind watchdog). Preserves scripted/offscreen runs
// (`looked_at_run`) and first-frame reveal draws (`v.held`, or window 0 prior to `window_shown_now`). An embedded
// surface goes by what its app is told of its window (window_is_seen), but inside its own synchronous present.
// (`slot`: v's window's slot, win_slot_of(v.wid), where the caller has it already)
static inline BOOL view_window_shown_slot(MBView *v, MBWinSlot *slot) {
  if (looked_at_run()) return YES;
  if (!v) return NO;
  if (v.held) return YES;
  if (v.wid == 0 && main_starting) return !window_hidden && !displays_off();
  if (v.wid == 0 && window_to_show && !window_shown) return YES;
  if (displays_off()) return NO;
  NSWindow *w = v.window;
  if (w && !w.isMiniaturized && slot && slot.presentNow) return YES;
  if (slot && slot.embedded) return window_is_seen(w);
  if (!w || !w.isVisible || w.isMiniaturized) return NO;
  if (slot && slot.revealing) return YES;
  if (v.wid == 0 && !window_seen) return NO;
  return mac_window_occ_visible(w, slot);
}
static BOOL view_window_shown(MBView *v) { return view_window_shown_slot(v, v ? win_slot_of(v.wid) : nil); }

// Whether the active window's current frame is hidden for journal/telemetry accounting (window op 7: frame_hidden).
// Excludes render-only exemptions (`v.held`, `slot.revealing`, a window's first word waited for) handled by
// `view_window_shown()`.
static int active_window_hidden(void) {
  if (looked_at_run()) return 0;
  if (displays_off()) return 1;
  if (win_active == 0 && !window_seen) return 1;
  MBWinSlot *slot = win_slot_of(win_active);
  NSWindow *w = slot ? slot.win : the_view.window;
  if (!w) return 0;
  return (!w.isVisible || w.isMiniaturized || !mac_window_occ_visible(w, slot)) ? 1 : 0;
}

// Whether window `w` is seen: on the screen, not minimized, the displays awake, and not covered whole, as the window
// server has it (occlusion), or its first word of it still waited for (window_looked_at).
static BOOL window_is_seen(NSWindow *w) {
  if (!w || displays_off() || !w.isVisible || w.isMiniaturized) return NO;
  if (w.occlusionState & NSWindowOcclusionStateVisible) return YES;
  return [window_words objectForKey:w].occWordBy > MB_HOST_MEDIA_TIME();
}

// What the app is told of window `w` (op 8, tell_state): 1 while it is shown (not hidden, minimized or covered, the
// displays awake), | 2 while it is also the key window of the app in front.
static int window_state_bits(NSWindow *w) {
  if (!window_is_seen(w)) return 0;
  MBWinSlot *slot = slot_of_window(w);
  BOOL focused = (slot && slot.panel) ? w.isKeyWindow : (MB_APP_IS_ACTIVE() && w.isKeyWindow);
  return 1 | (focused ? 2 : 0);
}
// The same of slot `slot`'s: an embedded surface the host has hidden in its window (itself or a view it is in) is not
// shown.
static int slot_state_bits(MBWinSlot *slot) {
  if (slot.embedded && slot.view.isHiddenOrHasHiddenAncestor) return 0;
  return window_state_bits(slot.win);
}

static int32_t mac_focus_window_no_activate(MBWinSlot *slot) {
  if (!slot || !slot.win) return 0;
  front_gen++;
  slot.hiddenByApp = NO;
  cancel_pending_hide(slot);
  if (slot.win.miniaturized) [slot.win deminiaturize:nil];
  if (!slot.win.isVisible || slot.win.isMiniaturized || (slot.win.occlusionState & NSWindowOcclusionStateVisible) == 0)
    slot.revealing = YES;
  slot_revealed(slot);
  mac_apply_slot_level(slot);
  if (slot.view && slot.view.held) {
    slot.wantsKeyNoActivate = YES;
    [slot.win orderFrontRegardless];
    [slot.view requestFrame];
    return 1;
  }
  mb_views_set_window_visible(slot.wid, 1);
  if (!slot.embedded && slot->hitRects.active) mac_apply_slot_mouse_passthrough(slot, [NSEvent mouseLocation]);
  mac_hit_rects_sync_monitors();
  [slot.win orderFrontRegardless];
  if (slot.panel) {
    [slot.win makeKeyWindow];
    if (mac_slot_may_focus(slot)) [slot.win makeFirstResponder:slot.view];
  }
  tray_panel_shown(slot);
  // (focused: a click outside it its blur, though AppKit, the app in the background, may never resign its key)
  mac_outside_arm(slot);
  mac_mission_control_sync_timer();
  mac_streams_refilter();
  [slot.view requestFrame];
  tell_state();
  return 1;
}

// The windows of this run (host_native.pion's `windows`): 0 whether they open in it (yes, but in a window that is a
// run of its own, INVAR_WINDOW, a run that measures input to the screen or one recorded frame by frame), 1 one opened, 2 one to the front, 3 one
// closed by the app, 4 the window in place now, 5 a window's title set to `what` (`wid` -1: the window in place's).
// 2 with `wid` 0 brings the first back (put away or hidden: bring_back). 6 a frame of the window in place, 7 whether
// its frame is hidden, 8 what window `wid` is now (8 | window_state_bits; 0: none such), 9 order front + panel keyboard
// focus without activating the app, 19 whether framework overlay windows are supported (1 standalone, 0 embedded), 20
// something in it not saved (`what` said) or not (""): the dot in its close button (@hostapi.window_set_unsaved).
static BOOL mac_scripted_input(void) {
  return invar_getenv("INVAR_SCRIPT") || invar_getenv("INVAR_DRIVE") || invar_getenv("INVAR_DRIVE_B64");
}

// A passive latency probe observes the same in-process windows as a normal run.
static BOOL latency_driven_run(void) {
  return latency_run() && (atomic_load_explicit(&lat_running, memory_order_acquire) || script || mac_scripted_input());
}

static int32_t mac_relaunch(void);
// (said of the first window before it is made: its dot as it is made)
static BOOL first_unsaved = NO;
int32_t mb_host_windows(int32_t op, int32_t wid, moonbit_string_t what) {
  switch (op) {
    case 0: return !window_run() && !latency_driven_run() && !record_dir;
    case 1: return win_open(mb_ns_from_string(what));
    case 2: {
      if (wid == 0) {
        if (!win_slot_of(0).win) return 0;
        notice_front_seq++;
        bring_back();
        return 1;
      }
      MBWinSlot *slot = wid > 0 ? win_slot_of(wid) : nil;
      if (!slot || slot.overlay) return 0;
      notice_front_seq++;
      bring_slot_front(slot);
      return 1;
    }
    case 9: {
      MBWinSlot *slot = wid > 0 ? win_slot_of(wid) : nil;
      if (!slot || slot.overlay) return 0;
      return mac_focus_window_no_activate(slot);
    }
    case 10: {
      MBWinSlot *slot = wid > 0 ? win_slot_of(wid) : nil;
      if (!slot || !slot.win || slot.embedded || slot.overlay) return 0;
      NSScreen *scr = mac_screen_at_cursor();
      if (!scr) return 0;
      if (slot.win.screen != scr) {
        NSRect cur = slot.win.frame;
        NSRect sf = scr.frame;
        [slot.win setFrameOrigin:NSMakePoint(sf.origin.x, NSMaxY(sf) - cur.size.height)];
      }
      return 1;
    }
    case 3: {
      MBWinSlot *slot = wid > 0 ? win_slot_of(wid) : nil;
      if (slot && slot.embedded) {
        // (the surface asked of, never one attached under its number meanwhile: the container may have detached it
        // first and the number gone to another)
        dispatch_async(dispatch_get_main_queue(), ^{
          if (win_slot_of(wid) == slot) mb_embed_detach(wid);
        });
        return 0;
      }
      // (closed after the frame the app asked it in: never in the middle of drawing it)
      if (slot && !slot.closing) {
        role_keep(slot, NO);
        slot.closing = YES;
        mac_mission_control_sync_timer();
        dispatch_async(dispatch_get_main_queue(), ^{
          if (win_slot_of(wid) == slot) [slot.win close];
        });
      } else if (!slot && wid > 0 && wid < MB_WINS && win_close_pending[wid]) {
        win_close_pending[wid] = 0;
      }
      return 0;
    }
    case 4: return win_active;
    case 5: {
      MBWinSlot *slot = win_slot_of(wid < 0 ? win_active : wid);
      if (!slot.win || slot.embedded || slot.overlay) return 0;
      slot.win.title = mb_ns_from_string(what) ?: @"";
      return 1;
    }
    case 6: {
      outside_frame_asked = YES;
      MBWinSlot *slot = win_slot_of(win_active);
      MBView *v = slot ? slot.view : the_view;
      if (!v) return 0;
      if (outside_telling) slot.outsideOwed = YES;
      [v requestFrame];
      return 1;
    }
    case 7:
      return active_window_hidden();
    case 8: {
      MBWinSlot *slot = wid >= 0 ? win_slot_of(wid) : nil;
      NSWindow *w = slot ? slot.win : (wid == 0 ? the_view.window : nil);
      // (| 4: the first closed by its person and put away, the app going on, not shown again since:
      // hostapi::window_state_id)
      if (!w) return 0;
      int bits = slot ? slot_state_bits(slot) : window_state_bits(w);
      return 8 | bits | (wid == 0 && first_put_away && !(bits & 1) ? 4 : 0);
    }
    // (whether what the frame under way presents is dropped: mb_host_present's own test, its exemptions with it)
    case 11: {
      MBWinSlot *slot = win_slot_of(win_active);
      MBView *v = slot ? slot.view : (win_active == 0 ? the_view : nil);
      return view_window_shown(v) ? 0 : 1;
    }
    // (window `wid`'s input method owed, 12, or said, 13: @hostapi.ime_owed, frameBeforeKey)
    case 12:
    case 13: {
      MBWinSlot *slot = win_slot_of(wid);
      MBView *v = slot ? slot.view : (wid == 0 ? the_view : nil);
      v.imeOwed = op == 12;
      return v ? 1 : 0;
    }
    // (the app run again: @hostapi.relaunch, below)
    case 14:
      return mac_relaunch();
    case 19:
      return embed_mode ? 0 : 1;
    case 20: {
      BOOL unsaved = mb_ns_from_string(what).length > 0;
      if (wid == 0) first_unsaved = unsaved;
      MBWinSlot *slot = win_slot_of(wid);
      if (!slot.win || slot.embedded || slot.overlay) return 0;
      slot.win.documentEdited = unsaved;
      return 1;
    }
    default: return 0;
  }
}

// The window opened for `what` to the front, while it runs (@hostapi.window_front).
int32_t mb_host_window_front(moonbit_string_t what_s) {
  NSString *what = mb_ns_from_string(what_s);
  NSTask *t = what.length ? window_tasks[what] : nil;
  if (!t) return 0;
  if (!t.running) {
    [window_tasks removeObjectForKey:what];
    return 0;
  }
  pid_t pid = t.processIdentifier;
  [NSDistributedNotificationCenter.defaultCenter postNotificationName:window_front_notice
                                                                object:@(pid).stringValue
                                                              userInfo:nil
                                                    deliverImmediately:YES];
  [[NSRunningApplication runningApplicationWithProcessIdentifier:pid] activateWithOptions:NSApplicationActivateAllWindows];
  notice_front_seq++;
  return 1;
}

// A window of the app's own ends with the run that opened it, however that ends (a window run by hand, with no
// INVAR_WINDOW_OF, is its own). Its opener gone before this looked: at once.
static void window_ends_with_opener(void) {
  const char *of = invar_getenv("INVAR_WINDOW_OF");
  pid_t pid = of ? atoi(of) : 0;
  if (pid <= 0) return;
  static dispatch_source_t watch;
  watch = dispatch_source_create(DISPATCH_SOURCE_TYPE_PROC, pid, DISPATCH_PROC_EXIT, dispatch_get_main_queue());
  dispatch_source_set_event_handler(watch, ^{ exit(0); });
  dispatch_resume(watch);
  if (kill(pid, 0) != 0 && errno == ESRCH) exit(0);
}

static void trim_pion_runtime(void) {
  static void (*fn)(void);
  static int resolved;
  if (!resolved) {
    resolved = 1;
    fn = (void (*)(void))dlsym(RTLD_DEFAULT, "pion_rt_trim");
  }
  if (fn) fn();
}

extern void mb_render_after_present(void (*cb)(void *), void *ctx);
extern int mb_render_try_trim_window(void);

static void trim_render_window(int wid) {
  if (wid < 0 || wid >= MB_WINS) return;
  // (one window hidden while others may stay shown: only what it alone holds; trim_all_renders gives back the shared
  // glass once none is shown)
  int back = win_active;
  mb_render_use(wid);
  mb_render_trim_window();
  mb_render_use(back);
}

static int try_trim_render_window(int wid) {
  if (wid < 0 || wid >= MB_WINS) return 1;
  int back = win_active;
  mb_render_use(wid);
  int done = mb_render_try_trim_window();
  mb_render_use(back);
  return done;
}

@interface MBHideTrimCtx : NSObject {
 @public
  int wid;
  uint64_t gen;
  __weak MBWinSlot *slot;
  __weak NSWindow *win;
}
@end
@implementation MBHideTrimCtx
@end

static void apply_deferred_hide_trim(void *raw) {
  MBHideTrimCtx *ctx = CFBridgingRelease(raw);
  if (!ctx) return;
  MBWinSlot *slot = ctx->slot;
  NSWindow *w = ctx->win;
  if (!slot || !w) return;
  if (win_slot_of(ctx->wid) != slot || slot.wid != ctx->wid || slot.win != w) return;
  if (w.isVisible || slot.hideGen != ctx->gen || slot.keepWarm) return;
  if (!try_trim_render_window(ctx->wid)) {
    // Another window submitted a frame to present_q before this callback ran; re-queue under the same hideGen
    // so a reveal, close, or newer hide still invalidates it.
    mb_render_after_present(apply_deferred_hide_trim, (void *)CFBridgingRetain(ctx));
  }
}

static void schedule_hide_trim(int wid, NSWindow *w, MBWinSlot *slot) {
  if (!slot || !w || slot.keepWarm) return;
  uint64_t gen = ++slot.hideGen;
  MBHideTrimCtx *ctx = [MBHideTrimCtx new];
  ctx->wid = wid;
  ctx->gen = gen;
  ctx->slot = slot;
  ctx->win = w;
  mb_render_after_present(apply_deferred_hide_trim, (void *)CFBridgingRetain(ctx));
}

static void trim_all_renders(BOOL force_all) {
  mb_spin_pics_trim();
  if (!win_slots.count) {
    mb_render_trim();
    return;
  }
  int back = win_active;
  for (NSNumber *k in win_slots) {
    if (!force_all && win_slots[k].keepWarm) continue;
    mb_render_use(k.intValue);
    mb_render_trim();
  }
  mb_render_use(back);
}

static void pause_all_links(void) {
  finish_buttons_move();
  if (win_slots.count == 0) {
    the_view.link.paused = YES;
    the_view.linkAskedAt = 0;
    the_view.lastTick = -1.0;
    the_view.embedSeenFrame = NO;
    return;
  }
  for (NSNumber *k in win_slots) {
    MBView *v = win_slots[k].view;
    v.link.paused = YES;
    v.linkAskedAt = 0;
    v.lastTick = -1.0;
    v.embedSeenFrame = NO;
    embed_fallback_sync(v);
  }
}

// Replace every display link in the process: all old links are invalidated before any new one is made, so QuartzCore's
// per-(CALocalDisplay, CFRunLoop) shared CA::Display::DisplayLink drops to zero and is never reused across display
// wake (where _idle_countdown stuck at 5 ignores setPaused:NO) or external monitor hotplug (where CALocalDisplay is
// recreated under the same CGDirectDisplayID).
static void rebind_all_links(void) { rebind_all_links_for(nil); }

static void rebind_all_links_for(MBView *skip_watchdog) {
  finish_buttons_move();
  if (win_slots.count == 0) {
    [the_view.link invalidate];
    the_view.link = nil;
    the_view.linkAppliedPacedHz = -1.0;
    the_view.linkAppliedMaxHz = -1;
    the_view.linkAppliedRawMaxHz = -1;
    the_view.linkAppliedLowPower = -1;
    invalidate_view_screen_rate_cache(the_view);
    the_view.linkAskedAt = 0;
    the_view.lastTick = -1.0;
  } else {
    for (NSNumber *k in win_slots) {
      MBView *v = win_slots[k].view;
      [v.link invalidate];
      v.link = nil;
      v.linkAppliedPacedHz = -1.0;
      v.linkAppliedMaxHz = -1;
      v.linkAppliedRawMaxHz = -1;
      v.linkAppliedLowPower = -1;
      invalidate_view_screen_rate_cache(v);
      v.linkAskedAt = 0;
      v.lastTick = -1.0;
    }
  }
  if (settle) return;
  CFTimeInterval now = MB_HOST_MEDIA_TIME();
  BOOL hold = sleep_holds_links();
  if (win_slots.count == 0) {
    if (the_view && the_view.window) {
      the_view.link = MB_MAKE_DISPLAY_LINK(the_view, the_view, @selector(tick:));
      apply_link_rate(the_view);
      [the_view.link addToRunLoop:NSRunLoop.mainRunLoop forMode:NSRunLoopCommonModes];
      BOOL shown = view_window_shown(the_view);
      BOOL active = !hold && ((the_view.wantFrame && shown) || wake_for >= 0);
      the_view.link.paused = !active;
      the_view.linkAskedAt = (active && shown) ? now : 0;
      if (!embed_mode && !hold && the_view.wantFrame && shown && the_view != skip_watchdog) {
        arm_standalone_link_watchdog(the_view, 0);
      }
    }
    return;
  }
  for (NSNumber *k in win_slots) {
    MBView *v = win_slots[k].view;
    if (!v || !v.window) continue;
    v.link = MB_MAKE_DISPLAY_LINK(v, v, @selector(tick:));
    apply_link_rate(v);
    [v.link addToRunLoop:NSRunLoop.mainRunLoop forMode:NSRunLoopCommonModes];
    BOOL shown = view_window_shown(v);
    BOOL active = !hold && ((v.wantFrame && shown) || wake_for >= 0);
    v.link.paused = !active;
    v.linkAskedAt = (active && shown) ? now : 0;
    if (!embed_mode && !hold && v.wantFrame && shown && v != skip_watchdog) {
      arm_standalone_link_watchdog(v, 0);
    }
    embed_fallback_sync(v);
  }
}

static void say_shown(uint64_t since) {
  if (embed_mode) return;  // (its host's to say, whose run it is)
  double away = (MB_HOST_MONO_NS() - since) / 1e6;
  say_system(@{@"shown" : @{@"away" : @(away)}});
}

static void clear_stale_sleep_if_active(NSWindow *w) {
  if (!displays_off()) return;
  NSWindow *check = w ?: win_slot_of(0).win ?: the_view.window;
  for (int k = 1; !check && k < MB_WINS; k++) check = win_slot_of(k).win;  // (an embedder's: a canvas's)
  if (check && !MB_HOST_DISPLAY_ACTIVE(check)) return;
  uint64_t since = asleep_at;
  asleep_at = 0;
  screens_asleep = 0;
  mac_invalidate_all_occ_caches();
  trim_all_renders(YES);
  if (since) {
    say_shown(since);
    woke_said_at = MB_HOST_MONO_NS() ?: 1;
  }
  rebind_all_links();
  tell_state_with_rebind(YES);
  mb_host_request_frame();
}

static void screen_changed(NSWindow *w) {
  screens_known = -1;
  invalidate_screen_max_hz_for_window(w);
  mac_sync_window_gamut_for_window(w);
  if (displays_off()) {
    clear_stale_sleep_if_active(w);
    return;
  }
  rebind_all_links();
  tell_state_with_rebind(YES);
  mb_host_request_frame();
}

static id mac_screen_params_observer = nil;
static id mac_power_state_observer = nil;

static void mac_handle_screen_parameters_changed(void) {
  mac_primary_handle_screen_parameters_changed(win_slot_of(0));
  screen_changed(nil);
  say_system(@{@"display_changed" : @YES});
}

static void mac_install_screen_parameters_observer(void) {
  if (mac_screen_params_observer) return;
  mac_screen_params_observer = [[NSNotificationCenter defaultCenter]
      addObserverForName:NSApplicationDidChangeScreenParametersNotification
                  object:nil
                   queue:nil
              usingBlock:^(NSNotification *n) {
                (void)n;
                mac_handle_screen_parameters_changed();
              }];
}

static void mac_refresh_all_link_rates(void) {
  invalidate_screen_max_hz_for_window(nil);
  if (win_slot_mirror_complete()) {
    for (int k = 0; k <= win_slot_max_wid; k++) {
      MBView *v = win_slot_by_wid[k].view;
      if (v) apply_link_rate(v);
    }
  } else {
    for (NSNumber *k in win_slots) {
      MBView *v = win_slots[k].view;
      if (v) apply_link_rate(v);
    }
  }
  if (the_view) apply_link_rate(the_view);
}

static void mac_install_power_state_observer(void) {
  if (mac_power_state_observer) return;
  mac_power_state_observer = [[NSNotificationCenter defaultCenter]
      addObserverForName:NSProcessInfoPowerStateDidChangeNotification
                  object:nil
                   queue:nil
              usingBlock:^(NSNotification *n) {
                (void)n;
                dispatch_async(dispatch_get_main_queue(), ^{
                  mac_refresh_all_link_rates();
                });
              }];
}

static BOOL window_is_full_screen(NSWindow *w) {
  return w && (w.styleMask & NSWindowStyleMaskFullScreen) != 0;
}

// (the window brought out now: not taken for hidden for half a second, as the window server says it is seen)
#define MB_REVEAL_GRACE 0.5
static void slot_revealed(MBWinSlot *slot) {
  if (slot) {
    slot.hideGen++;
    slot.revealUntil = MB_HOST_MEDIA_TIME() + MB_REVEAL_GRACE;
    slot.cachedOccVisible = -1;
    // A held first frame draws even while the displays sleep. Give its resources back on the next tell_state too.
    reset_hidden_trim();
  }
}

static void cancel_pending_hide(MBWinSlot *slot) {
  if (!slot) return;
  slot.hideGen++;
  slot.hideAfterFullScreenExit = NO;
  slot.putAwayAfterFullScreenExit = NO;
}

static void finish_window_hide(NSWindow *w, MBWinSlot *slot, BOOL record_put_away) {
  if (!w) return;
  int wid = slot ? slot.wid : win_of(w);
  cancel_pending_hide(slot);
  if (slot) {
    slot.revealing = NO;
    slot.revealUntil = 0;
    slot.cachedOccVisible = -1;
  }
  if (wid == 0 && !in_bundle() && !window_run() && mac_non_overlay_win_count() <= 1 && !window_hidden) {
    [w close];
    return;
  }
  // (put away before it goes, so what its going tells already says it: op 8's | 4)
  if (wid == 0 && record_put_away) {
    first_put_away = 1;
    first_putting_away = 1;
  }
  [w orderOut:nil];
  first_putting_away = 0;
  // (its link stopped with it, a frame it asked for kept asked for: no tick on its way draws after the window is out)
  MBView *hv = slot ? slot.view : (wid == 0 ? the_view : nil);
  if (hv) {
    hv.link.paused = YES;
    hv.linkAskedAt = 0;
    hv.lastTick = -1.0;
  }
  if (wid >= 0) {
    mb_views_set_window_visible(wid, 0);
    // Defer trim until present_q drains so hiding inside a frame callback never stalls the main thread
    // behind nextDrawable() before the orderOut CATransaction commits.
    if (slot && !slot.keepWarm) schedule_hide_trim(wid, w, slot);
  }
  if (wid == 0 && record_put_away && !put_away_at) put_away_at = MB_HOST_MONO_NS() ?: 1;
  mac_mission_control_sync_timer();
  tell_state();
  // (out of the Dock only now: after a full-screen window has left its Space and is ordered out; or the last window
  // shown beside the first in the tray hidden)
  mac_sync_tray_dock_policy();
}

// Ordering out an NSWindow while macOS keeps it in a native full-screen Space leaves the user stranded on a black
// Space that no longer receives Cmd+W. Exit full screen first and order out only once the exit transition completes.
static void hide_window_safely(NSWindow *w, MBWinSlot *slot, BOOL record_put_away) {
  if (!w) return;
  int wid = slot ? slot.wid : win_of(w);
  if (wid == 0) mac_primary_flush(slot ?: win_slot_of(0));
  BOOL entering = slot && slot.fullScreenEntering;
  BOOL exiting = slot && slot.fullScreenExiting;
  BOOL in_fs = window_is_full_screen(w);
  if (!entering && !exiting && !in_fs) {
    finish_window_hide(w, slot, record_put_away);
    return;
  }
  if (!slot) {
    if (in_fs) [w toggleFullScreen:nil];
    return;
  }
  BOOL already_pending = slot.hideAfterFullScreenExit;
  slot.hideAfterFullScreenExit = YES;
  if (record_put_away) slot.putAwayAfterFullScreenExit = YES;
  if (entering || exiting || already_pending) return;
  slot.fullScreenExiting = YES;
  [w toggleFullScreen:nil];
}

static void full_screen_will_enter(NSWindow *w) {
  MBWinSlot *slot = slot_of_window(w);
  if (slot && slot.wid == 0 && primary_save_timer) mac_primary_flush(slot);
  slot.fullScreenEntering = YES;
  slot.fullScreenExiting = NO;
  full_screen_going(w, true);
}

static void full_screen_did_enter(NSWindow *w) {
  MBWinSlot *slot = slot_of_window(w);
  if (!slot) return;
  slot.fullScreenEntering = NO;
  slot.fullScreenExiting = NO;
  slot.cachedWindowCornerValid = NO;
  if (slot.hideAfterFullScreenExit) {
    __weak NSWindow *weak_w = w;
    __weak MBWinSlot *weak_slot = slot;
    dispatch_async(dispatch_get_main_queue(), ^{
      NSWindow *ww = weak_w;
      MBWinSlot *ss = weak_slot;
      if (!ww || !ss || !ss.hideAfterFullScreenExit) return;
      if (ss.fullScreenEntering || ss.fullScreenExiting) return;
      if (window_is_full_screen(ww)) {
        ss.fullScreenExiting = YES;
        [ww toggleFullScreen:nil];
      } else {
        finish_window_hide(ww, ss, ss.putAwayAfterFullScreenExit);
      }
    });
  }
}

static void full_screen_will_exit(NSWindow *w) {
  MBWinSlot *slot = slot_of_window(w);
  slot.fullScreenEntering = NO;
  slot.fullScreenExiting = YES;
  full_screen_going(w, false);
}

static void full_screen_did_exit(NSWindow *w) {
  MBWinSlot *slot = slot_of_window(w);
  if (!slot) return;
  slot.fullScreenEntering = NO;
  slot.fullScreenExiting = NO;
  slot.cachedWindowCornerValid = NO;
  if (slot.hideAfterFullScreenExit) {
    finish_window_hide(w, slot, slot.putAwayAfterFullScreenExit);
  } else {
    mac_apply_slot_level(slot);
    if (slot.wid == 0) mac_primary_sync_baseline_on_reveal(slot);
  }
}

static void full_screen_did_fail_enter(NSWindow *w) {
  MBWinSlot *slot = slot_of_window(w);
  full_screen_move(w, NO);
  slot.fullScreenEntering = NO;
  slot.fullScreenExiting = NO;
  full_screen_going(w, false);
  if (slot && slot.hideAfterFullScreenExit && !window_is_full_screen(w)) {
    finish_window_hide(w, slot, slot.putAwayAfterFullScreenExit);
  }
}

static void full_screen_did_fail_exit(NSWindow *w) {
  MBWinSlot *slot = slot_of_window(w);
  full_screen_move(w, NO);
  BOOL was_pending_hide = slot && slot.hideAfterFullScreenExit;
  slot.fullScreenEntering = NO;
  slot.fullScreenExiting = NO;
  cancel_pending_hide(slot);
  full_screen_going(w, true);
  if (was_pending_hide) {
    int wid = slot.wid;
    if (wid == 0) window_hidden = 0;
    else slot.hiddenByApp = NO;
    if (wid >= 0) mb_views_set_window_visible(wid, 1);
    mac_hit_rects_sync_monitors();
    mac_mission_control_sync_timer();
    tell_state();
  }
}

static void bring_slot_front(MBWinSlot *slot) {
  if (!slot || !slot.win) return;
  // (a window of the run's own brought out while the first is in the tray: the app back in the Dock with it; the tray's
  // panel leaves it out)
  front_gen++;
  slot.hiddenByApp = NO;
  cancel_pending_hide(slot);
  if (!slot.panel && !slot.embedded) mac_tray_promote();
  if (slot.win.miniaturized) [slot.win deminiaturize:nil];
  if (!slot.win.isVisible || slot.win.isMiniaturized || (slot.win.occlusionState & NSWindowOcclusionStateVisible) == 0)
    slot.revealing = YES;
  slot_revealed(slot);
  [slot.win makeKeyAndOrderFront:nil];
  [NSApp activateIgnoringOtherApps:YES];
  tray_panel_shown(slot);
  if (put_away_at && !window_seen) {
    say_shown(put_away_at);
    put_away_at = 0;
  }
  clear_stale_sleep_if_active(slot.win);
  mac_streams_refilter();
  mac_mission_control_sync_timer();
  // (its frame asked for now: its link woken as it is brought out, not when the window server says it is uncovered)
  [slot.view requestFrame];
  tell_state();
}

static void bring_back(void) {
  // (the first's, whichever window is in place: asked from one beside it, op 2 with wid 0)
  MBWinSlot *slot = win_slot_of(0);
  NSWindow *w = slot.win ?: the_view.window;
  if (!w) return;
  // Flush any pending user drag made while already visible before reveal syncs the baseline.
  if (slot && primary_save_timer && !primary_awaiting_relocation && !window_hidden && !first_put_away &&
      w.isVisible && !w.isMiniaturized) {
    mac_primary_flush(slot);
  }
  // (back in the Dock first, as it left it to the tray: a window ordered front in an Accessory app gets no Dock icon)
  BOOL promoted = mac_tray_promote();
  uint64_t gen = ++front_gen;
  cancel_pending_hide(slot);
  if (main_starting) {
    window_hidden = 0;
    slot.activateOnReveal = YES;
    window_to_show = YES;
    [w orderFront:nil];
    request_held_frame(slot.view);
    return;
  }
  if (slot && (!w.isVisible || w.isMiniaturized || (w.occlusionState & NSWindowOcclusionStateVisible) == 0))
    slot.revealing = YES;
  slot_revealed(slot);
  // (hidden by the app before, mb_host_window_hide: shown again now, as mb_host_window_show has it)
  window_hidden = 0;
  if (w.isMiniaturized) [w deminiaturize:nil];
  [w makeKeyAndOrderFront:nil];
  mac_primary_sync_baseline_on_reveal(slot);
  mb_views_set_window_visible(0, 1);
  if (win_slot_of(0) && !win_slot_of(0).embedded && win_slot_of(0)->hitRects.active) {
    mac_apply_slot_mouse_passthrough(win_slot_of(0), [NSEvent mouseLocation]);
  }
  mac_hit_rects_sync_monitors();
  [NSApp activateIgnoringOtherApps:YES];
  if (promoted) {
    // (the window server takes the change of policy over a turn of the run loop and can drop the activation asked in
    // the same one: asked again on the next)
    __weak NSWindow *weak_w = w;
    dispatch_async(dispatch_get_main_queue(), ^{
      NSWindow *ww = weak_w;
      if (!ww || window_hidden || !ww.isVisible || front_gen != gen) return;
      [NSApp activateIgnoringOtherApps:YES];
      [ww makeKeyAndOrderFront:nil];
    });
  }
  first_put_away = 0;
  if (put_away_at) {
    say_shown(put_away_at);
    put_away_at = 0;
  }
  clear_stale_sleep_if_active(w);
  mac_streams_refilter();
  // (its frame asked for now: its link woken as it is brought out, not when the window server says it is uncovered)
  [(win_slot_of(0).view ?: the_view) requestFrame];
  tell_state();
}

#ifndef MB_MAC_REPLY_TERMINATE
#define MB_MAC_REPLY_TERMINATE(should) [NSApp replyToApplicationShouldTerminate:(should)]
#endif

static void mac_run_on_main_runloop(void (^block)(void)) {
  CFRunLoopRef rl = CFRunLoopGetMain();
  CFRunLoopPerformBlock(rl, kCFRunLoopCommonModes, block);
  CFRunLoopWakeUp(rl);
}

static void mac_cancel_quit_fallback_timer(void) {
  if (mac_quit_fallback_timer) {
    [mac_quit_fallback_timer invalidate];
    mac_quit_fallback_timer = nil;
  }
}

static void mac_finish_deferred_quit(void) {
  mac_cancel_quit_fallback_timer();
  mac_quitting = YES;
  if (!mac_quit_deferred || mac_quit_replied) return;
  mac_quit_replied = YES;
  mac_quit_deferred = NO;
  if (NSApp) {
    MB_MAC_REPLY_TERMINATE(YES);
  } else {
    update_apply_at_quit();
    exit(0);
  }
}

@interface MBAppDelegate : NSObject <NSApplicationDelegate, NSWindowDelegate>
@end
@implementation MBAppDelegate
// (a window of the app's own, told by the run that opened it: mb_host_window_front)
- (void)windowFrontHeard:(NSNotification *)n {
  bring_back();
}
- (BOOL)windowShouldClose:(NSWindow *)w {
  // (a window of the run beside the first: closed where the app lets it, the run going on: win_closed)
  int wid = win_of(w);
  if (wid > 0) {
    BOOL closes = YES;
    IN_EXPLICIT_WINDOW(wid, closes = !window_close_cb || window_close_cb(wid_));
    return closes;
  }
  if (win_slot_of(0).hideAfterFullScreenExit) return NO;
  if (window_close_cb && !window_close_cb(0)) return NO;
  // (the first, the windows beside it left as they are: a window of the app's own ends with it; an app's bundle's is
  // put away; a bare run's hidden while another is open, else it ends)
  if (window_run()) return YES;
  if (in_bundle()) {
    hide_window_safely(w, win_slot_of(0), YES);
    return NO;
  }
  if (mac_non_overlay_win_count() > 1) {
    hide_window_safely(w, win_slot_of(0), NO);
    return NO;
  }
  return YES;
}
- (BOOL)windowShouldZoom:(NSWindow *)window toFrame:(NSRect)newFrame {
  MBWinSlot *slot = slot_of_window(window);
  if (!(slot && slot.wid == 0 && !primary_restoring)) return YES;
  mac_primary_clear_relocation();
  if (!window.isZoomed && primary_save_timer) {
    mac_primary_flush(slot);
  }
  if (!primary_zoom_restore_normal) return YES;
  MbPlaceRect stack_b[16];
  MbPlaceRect stack_w[16];
  uint32_t stack_ids[16];
  MbPlaceRect *bounds = NULL;
  MbPlaceRect *works = NULL;
  uint32_t *ids = NULL;
  int n = mac_primary_copy_live_screens(stack_b, stack_w, stack_ids, &bounds, &works, &ids);
  NSScreen *fb = window.screen ?: mac_place_fallback_screen() ?: NSScreen.screens.firstObject;
  MbPlaceRect fb_bounds = fb ? mac_place_rect(fb.frame) : (MbPlaceRect){0, 0, 0, 0};
  MbPlaceRect fb_work = fb ? mac_place_rect(fb.visibleFrame) : (MbPlaceRect){0, 0, 0, 0};
  BOOL allow = mac_primary_should_zoom_with_screens_ids(slot, window, newFrame, bounds, works, ids, n, fb_bounds,
                                                        fb_work);
  if (bounds && bounds != stack_b) free(bounds);
  if (works && works != stack_w) free(works);
  if (ids && ids != stack_ids) free(ids);
  return allow;
}
- (void)applicationWillHide:(NSNotification *)n {
  (void)n;
  if (primary_save_timer) mac_primary_flush(win_slot_of(0));
}
- (void)windowWillEnterFullScreen:(NSNotification *)n {
  if ([n.object isKindOfClass:NSWindow.class]) full_screen_will_enter(n.object);
}
- (void)windowDidEnterFullScreen:(NSNotification *)n {
  if ([n.object isKindOfClass:NSWindow.class]) full_screen_did_enter(n.object);
}
- (void)windowWillExitFullScreen:(NSNotification *)n {
  if ([n.object isKindOfClass:NSWindow.class]) full_screen_will_exit(n.object);
}
- (void)windowDidExitFullScreen:(NSNotification *)n {
  if ([n.object isKindOfClass:NSWindow.class]) full_screen_did_exit(n.object);
}
- (void)windowDidFailToEnterFullScreen:(NSWindow *)w {
  full_screen_did_fail_enter(w);
}
- (void)windowDidFailToExitFullScreen:(NSWindow *)w {
  full_screen_did_fail_exit(w);
}
- (BOOL)applicationShouldHandleReopen:(NSApplication *)app hasVisibleWindows:(BOOL)visible {
  (void)app;
  (void)visible;
  if (app_reopen_cb) { app_reopen_cb(); return NO; }
  bring_back();
  return NO;
}
// a link of one of the schemes its Info.plist names (CFBundleURLTypes) opened, the app started by it or brought back:
// to the app (the system's `link`), its window out
- (void)application:(NSApplication *)app openURLs:(NSArray<NSURL *> *)urls {
  for (NSURL *u in urls) {
    if (!u.absoluteString.length) continue;
    fprintf(stdout, "mac: opened with a link (%s://)\n", u.scheme.UTF8String ?: "");
    fflush(stdout);
    say_system(@{@"link" : u.absoluteString});
  }
  bring_back();
}
// one of the app's items in the menu bar (mb_host_menu_setup)
- (void)menuChosen:(NSMenuItem *)item {
  // (with the window of the run that was the key window as it was chosen, -1 none: what it does is that window's,
  // @hostapi.system_menu_window)
  if ([item.representedObject isKindOfClass:NSString.class])
    say_system(@{@"menu" : item.representedObject, @"wid" : @(key_wid())});
}
static NSStatusItem *tray_item;
static NSWindow *mac_tray_button_window(void) { return tray_item.button.window; }
static NSMenu *made_tray_menu;
static BOOL tray_left_event;
// (`"right": "event"` beside it: a secondary click (right, Ctrl-click) is the app's too, said as a click; else `items` pop)
static BOOL tray_right_event;
static BOOL tray_pressed_hold;
static id tray_pressed_monitor;
static id tray_pressed_menu_observer;
static CFRunLoopObserverRef tray_pressed_runloop_observer;
static BOOL tray_pressed_restore_pending;
static void tray_hover_teardown(void);
static void tray_hover_reconcile(void);
static void tray_hover_exit_recheck_cancel(void);
static void tray_hover_exit_recheck_reset_if_armed(uint64_t delay_ns);
static NSImage *tray_overlay_image;
static CGFloat tray_explicit_length;

static BOOL tray_button_needs_highlight(NSStatusBarButton *btn) {
  if (!btn) return NO;
  if (!btn.highlighted || btn.state != NSControlStateValueOn) return YES;
  NSCell *cell = btn.cell;
  return cell != nil && !cell.highlighted;
}

static void tray_apply_button_highlight(NSStatusBarButton *btn) {
  if (!btn) return;
  [btn highlight:YES];
  btn.cell.highlighted = YES;
  btn.state = NSControlStateValueOn;
  [btn setNeedsDisplay:YES];
}

// The status button let go of its pressed look. Pressed on mouse down (see mb_host_menu_setup), AppKit keeps the button
// lit until it sees the matching mouse up; a panel brought front by the press, or a menu popped from it, takes that
// mouse up away, and the button stays lit until a later click is spent clearing it.
static void tray_clear_button_highlight(NSStatusBarButton *btn) {
  if (!btn) return;
  [btn highlight:NO];
  btn.cell.highlighted = NO;
  btn.state = NSControlStateValueOff;
  [btn setNeedsDisplay:YES];
}

static void tray_sync_button_highlight(NSStatusBarButton *btn) {
  if (!btn) return;
  if (tray_pressed_hold) tray_apply_button_highlight(btn);
  else tray_clear_button_highlight(btn);
}

// Schedule highlight restoration on kCFRunLoopDefaultMode so it waits for AppKit's nested
// NSEventTrackingRunLoopMode tracking loop to exit (for any click duration) instead of firing
// prematurely via dispatch_async on the main queue (which runs in common modes).
static void tray_schedule_pressed_restore(void) {
  if (!NSThread.isMainThread) {
    dispatch_async(dispatch_get_main_queue(), ^{
      tray_schedule_pressed_restore();
    });
    return;
  }
  if (!tray_pressed_hold || !tray_item.button || tray_pressed_restore_pending) return;
  tray_pressed_restore_pending = YES;
  CFRunLoopRef rl = CFRunLoopGetMain();
  CFRunLoopPerformBlock(rl, kCFRunLoopDefaultMode, ^{
    tray_pressed_restore_pending = NO;
    NSStatusBarButton *b = tray_item.button;
    if (tray_pressed_hold && b && tray_button_needs_highlight(b)) tray_apply_button_highlight(b);
  });
  CFRunLoopWakeUp(rl);
}

static void tray_install_pressed_monitor(void) {
  if (!tray_pressed_monitor) {
    NSEventMask mask = NSEventMaskLeftMouseDown | NSEventMaskRightMouseDown | NSEventMaskLeftMouseUp | NSEventMaskRightMouseUp;
    tray_pressed_monitor = [NSEvent addLocalMonitorForEventsMatchingMask:mask handler:^NSEvent *(NSEvent *ev) {
      if (tray_pressed_hold && tray_item.button) {
        NSWindow *bw = tray_item.button.window;
        if (!ev.window || !bw || ev.window == bw) {
          tray_schedule_pressed_restore();
        }
      }
      return ev;
    }];
  }
  if (!tray_pressed_menu_observer) {
    // Any menu ending tracking (the tray's own, a replaced older menu, or the app's menu bar) restores
    // the held pressed look idempotently on the default run loop mode.
    tray_pressed_menu_observer = [NSNotificationCenter.defaultCenter
        addObserverForName:NSMenuDidEndTrackingNotification
                    object:nil
                     queue:nil
                usingBlock:^(NSNotification *note) {
                  (void)note;
                  if (!tray_pressed_hold || !tray_item.button) return;
                  tray_schedule_pressed_restore();
                }];
  }
  if (!tray_pressed_runloop_observer) {
    // Run only in kCFRunLoopDefaultMode at order 0 (before AppKit display and Core Animation commit)
    // while pressed hold is active, so highlight drops inside tracking or delayed relayout are
    // restored immediately on return to the default mode with zero polling or redraws when already lit.
    tray_pressed_runloop_observer = CFRunLoopObserverCreateWithHandler(
        kCFAllocatorDefault,
        kCFRunLoopBeforeWaiting | kCFRunLoopExit,
        true,
        0,
        ^(CFRunLoopObserverRef observer, CFRunLoopActivity activity) {
          (void)observer;
          (void)activity;
          if (!tray_pressed_hold) return;
          NSStatusBarButton *b = tray_item.button;
          if (b && tray_button_needs_highlight(b)) tray_apply_button_highlight(b);
        });
    if (tray_pressed_runloop_observer) {
      CFRunLoopAddObserver(CFRunLoopGetMain(), tray_pressed_runloop_observer, kCFRunLoopDefaultMode);
    }
  }
}

static void tray_remove_pressed_monitor(void) {
  if (tray_pressed_monitor) {
    [NSEvent removeMonitor:tray_pressed_monitor];
    tray_pressed_monitor = nil;
  }
  if (tray_pressed_menu_observer) {
    [NSNotificationCenter.defaultCenter removeObserver:tray_pressed_menu_observer];
    tray_pressed_menu_observer = nil;
  }
  if (tray_pressed_runloop_observer) {
    CFRunLoopObserverInvalidate(tray_pressed_runloop_observer);
    CFRelease(tray_pressed_runloop_observer);
    tray_pressed_runloop_observer = NULL;
  }
}

static void tray_set_pressed_hold(BOOL hold) {
  tray_pressed_hold = hold;
  if (hold) {
    tray_install_pressed_monitor();
    if (tray_item.button) {
      tray_apply_button_highlight(tray_item.button);
      tray_schedule_pressed_restore();
    }
  } else {
    tray_remove_pressed_monitor();
    if (tray_item.button) tray_clear_button_highlight(tray_item.button);
  }
}

typedef struct {
  NSRect sr;
  NSRect vf;
  double scale;
  BOOL dark;
} MBTrayPlace;

// AppKit widens or narrows an NSStatusItem window while keeping origin.x fixed until
// WindowServer shifts it back to its right edge. Anchor the right edge across the resize
// so tray_read_place stays aligned during the transition.
static BOOL tray_resize_pending = NO;
static __weak NSWindow *tray_resize_pending_win = nil;
static CGFloat tray_resize_anchor_right = 0.0;
static NSRect tray_resize_pending_frame = { {0, 0}, {0, 0} };
static uint64_t tray_resize_pending_ns = 0;
static int tray_resize_in_progress = 0;
static BOOL tray_hover_reconcile_deferred = NO;
static const uint64_t TRAY_RESIZE_PENDING_TTL_NS = 1ULL * NSEC_PER_SEC;
static uint64_t (*tray_place_now_ns_fn)(void) = NULL;

static uint64_t tray_place_now_ns(void) {
  return tray_place_now_ns_fn ? tray_place_now_ns_fn() : clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
}

static void tray_resize_clear(void) {
  tray_resize_pending = NO;
  tray_resize_pending_win = nil;
  tray_resize_anchor_right = 0.0;
  tray_resize_pending_frame = NSZeroRect;
  tray_resize_pending_ns = 0;
}

static BOOL tray_resize_pending_matches(NSWindow *bw, uint64_t now) {
  return tray_resize_pending && bw && tray_resize_pending_win == bw &&
         NSEqualRects(bw.frame, tray_resize_pending_frame) &&
         now >= tray_resize_pending_ns &&
         now - tray_resize_pending_ns <= TRAY_RESIZE_PENDING_TTL_NS;
}

static BOOL tray_resize_pending_offset_at(NSWindow *bw, uint64_t now, CGFloat *out_dx) {
  if (out_dx) *out_dx = 0.0;
  if (!bw || !tray_resize_pending) return NO;
  if (tray_resize_pending_matches(bw, now)) {
    if (out_dx) *out_dx = tray_resize_anchor_right - NSMaxX(bw.frame);
    return YES;
  }
  tray_resize_clear();
  return NO;
}

static BOOL tray_mouse_in_button_with_dx(NSStatusBarButton *btn, NSWindow *bw, NSPoint mouse, CGFloat dx) {
  if (!btn || !bw) return NO;
  NSRect vis = btn.visibleRect;
  if (NSIsEmptyRect(vis)) return NO;
  NSRect vis_sr = [bw convertRectToScreen:[btn convertRect:vis toView:nil]];
  if (NSIsEmptyRect(vis_sr)) return NO;
  vis_sr.origin.x += dx;
  return NSMouseInRect(mouse, vis_sr, NO);
}

static BOOL tray_resize_begin(NSStatusBarButton *btn, CGFloat *out_anchor_right, NSWindow *__autoreleasing *out_win,
                              NSRect *out_frame, BOOL *out_had_pending) {
  tray_resize_in_progress++;
  if (out_win) *out_win = nil;
  if (out_frame) *out_frame = NSZeroRect;
  if (out_had_pending) *out_had_pending = NO;
  if (!btn || !out_anchor_right) return NO;
  if (NSApp && NSApp.userInterfaceLayoutDirection == NSUserInterfaceLayoutDirectionRightToLeft) return NO;
  NSWindow *bw = btn.window;
  if (!bw) return NO;
  NSRect f = bw.frame;
  if (NSIsEmptyRect(f)) return NO;
  NSScreen *sc = bw.screen;
  if (!sc || NSMinX(f) <= NSMinX(sc.frame) + 1.0) return NO;
  uint64_t now = tray_place_now_ns();
  BOOL had_pending = tray_resize_pending_matches(bw, now);
  *out_anchor_right = had_pending ? tray_resize_anchor_right : NSMaxX(f);
  if (out_win) *out_win = bw;
  if (out_frame) *out_frame = f;
  if (out_had_pending) *out_had_pending = had_pending;
  return YES;
}

static void tray_resize_end(NSStatusBarButton *btn, BOOL have_anchor, CGFloat anchor_right, NSWindow *begin_win,
                            NSRect begin_frame, BOOL begin_had_pending) {
  if (tray_resize_in_progress > 0) tray_resize_in_progress--;
  NSWindow *bw = btn ? btn.window : nil;
  if (!have_anchor || !bw || !begin_win || bw != begin_win) {
    tray_resize_clear();
  } else {
    NSRect after = bw.frame;
    if (fabs(NSMaxX(after) - anchor_right) > 0.5) {
      uint64_t now = tray_place_now_ns();
      BOOL unchanged_pending = begin_had_pending && NSEqualRects(after, begin_frame);
      BOOL same_live_entry = tray_resize_pending && tray_resize_pending_win == bw &&
                             tray_resize_anchor_right == anchor_right &&
                             NSEqualRects(after, tray_resize_pending_frame);
      if (unchanged_pending || same_live_entry) {
        if (!(tray_resize_pending_matches(bw, now) && tray_resize_anchor_right == anchor_right &&
              NSEqualRects(after, tray_resize_pending_frame))) {
          tray_resize_clear();
        }
      } else {
        tray_resize_pending = YES;
        tray_resize_pending_win = bw;
        tray_resize_anchor_right = anchor_right;
        tray_resize_pending_frame = after;
        tray_resize_pending_ns = now;
        tray_hover_exit_recheck_reset_if_armed(TRAY_RESIZE_PENDING_TTL_NS + 20ULL * NSEC_PER_MSEC);
      }
    } else {
      tray_resize_clear();
    }
  }
  if (tray_resize_in_progress == 0 && tray_hover_reconcile_deferred) {
    tray_hover_reconcile_deferred = NO;
    tray_hover_reconcile();
  }
}

static BOOL tray_read_place_with_dx(NSStatusBarButton *btn, NSWindow *bw, BOOL has_dx, CGFloat dx, MBTrayPlace *out,
                                    BOOL require_window) {
  if (!btn || !out) return NO;
  if (require_window && !bw) return NO;
  NSRect sr_cocoa = bw ? [bw convertRectToScreen:[btn convertRect:btn.bounds toView:nil]] : NSZeroRect;
  if (bw && has_dx) {
    sr_cocoa.origin.x += dx;
  }
  NSScreen *sc = bw.screen ?: NSScreen.mainScreen ?: NSScreen.screens.firstObject;
  NSRect vf_cocoa = sc ? sc.visibleFrame : NSZeroRect;
  out->sr = cocoa_to_top_left(sr_cocoa);
  out->vf = cocoa_to_top_left(vf_cocoa);
  out->scale = (sc && sc.backingScaleFactor > 0) ? sc.backingScaleFactor : 1.0;
  NSAppearanceName best = [btn.effectiveAppearance bestMatchFromAppearancesWithNames:@[
    NSAppearanceNameAqua,
    NSAppearanceNameDarkAqua,
  ]];
  out->dark = [best isEqualToString:NSAppearanceNameDarkAqua];
  return YES;
}

static BOOL tray_read_place(NSStatusBarButton *btn, MBTrayPlace *out, BOOL require_window) {
  if (!btn || !out) return NO;
  NSWindow *bw = btn.window;
  if (require_window && !bw) return NO;
  CGFloat dx = 0.0;
  BOOL anchored = bw ? tray_resize_pending_offset_at(bw, tray_place_now_ns(), &dx) : NO;
  return tray_read_place_with_dx(btn, bw, anchored, dx, out, require_window);
}

// A panel of the run shown (the tray's, brought front by its click): the tray button not left pressed under it unless held.
static void tray_panel_shown(MBWinSlot *slot) {
  if (slot && slot.panel && tray_left_event && tray_item.button) tray_sync_button_highlight(tray_item.button);
}

// tray "show" item: bring main window back to front
- (void)showWindow:(id)sender {
  (void)sender;
  bring_back();
}
// tray icon clicked when configured with `"left": "event"` (G1a)
- (void)trayClicked:(id)sender {
  (void)sender;
  NSStatusBarButton *btn = tray_item.button;
  if (!btn) return;
  NSEvent *ev = NSApp.currentEvent;
  BOOL secondary = ev && (ev.type == NSEventTypeRightMouseDown || ev.type == NSEventTypeRightMouseUp ||
                          ((ev.type == NSEventTypeLeftMouseUp || ev.type == NSEventTypeLeftMouseDown) &&
                           (ev.modifierFlags & NSEventModifierFlagControl) != 0));
  if (secondary && !tray_right_event) {
    if (made_tray_menu && made_tray_menu.numberOfItems > 0) {
      static BOOL tray_popping;
      if (!tray_popping) {
        tray_popping = YES;
        tray_item.menu = made_tray_menu;
        [btn performClick:nil];
        tray_item.menu = nil;
        tray_popping = NO;
      }
    }
    tray_sync_button_highlight(btn);
    if (tray_pressed_hold) tray_schedule_pressed_restore();
    return;
  }
  // (cleared now, and again once AppKit's mouseDown: that sent this has returned: it may light the button after;
  // when pressed hold is active, restored on kCFRunLoopDefaultMode after tracking exits instead.
  // Always keep a clear-only main-queue check so a pressed:true -> click -> pressed:false transition
  // cannot leave the button stuck lit if AppKit re-lights it after the action returns.)
  tray_sync_button_highlight(btn);
  if (tray_pressed_hold) tray_schedule_pressed_restore();
  __weak NSStatusBarButton *weakBtn = btn;
  dispatch_async(dispatch_get_main_queue(), ^{
    NSStatusBarButton *b = weakBtn;
    if (tray_left_event && !tray_pressed_hold && b && b == tray_item.button) tray_clear_button_highlight(b);
  });
  MBTrayPlace place;
  if (!tray_read_place(btn, &place, NO)) return;
  NSString *kind = secondary ? @"secondary"
                   : (ev && (ev.type == NSEventTypeKeyDown || ev.type == NSEventTypeKeyUp)) ? @"keyboard"
                                                                                           : @"primary";
  say_system(@{
    @"tray_activate" : @{
      @"kind" : kind,
      @"x" : @(place.sr.origin.x),
      @"y" : @(place.sr.origin.y),
      @"w" : @(place.sr.size.width),
      @"h" : @(place.sr.size.height),
      @"work_x" : @(place.vf.origin.x),
      @"work_y" : @(place.vf.origin.y),
      @"work_w" : @(place.vf.size.width),
      @"work_h" : @(place.vf.size.height),
      @"scale" : @(place.scale),
    }
  });
}
- (NSApplicationTerminateReply)applicationShouldTerminate:(NSApplication *)sender {
  (void)sender;
  if (mac_quitting || !before_quit_cb) return NSTerminateNow;
  if (mac_quit_deferred || mac_in_before_quit) return NSTerminateLater;
  mac_in_before_quit = YES;
  int32_t allow = before_quit_cb();
  mac_in_before_quit = NO;
  if (allow != 0 || mac_quitting) return NSTerminateNow;
  mac_quit_deferred = YES;
  mac_quit_replied = NO;
  mac_cancel_quit_fallback_timer();
  uint64_t timeout_ms = mac_before_quit_timeout_ms > 0 ? mac_before_quit_timeout_ms : 30000;
  NSTimer *timer = [NSTimer timerWithTimeInterval:(NSTimeInterval)timeout_ms / 1000.0
                                          repeats:NO
                                            block:^(NSTimer *t) {
                                              (void)t;
                                              mac_finish_deferred_quit();
                                            }];
  mac_quit_fallback_timer = timer;
  [[NSRunLoop mainRunLoop] addTimer:timer forMode:NSRunLoopCommonModes];
  return NSTerminateLater;
}
- (void)applicationWillTerminate:(NSNotification *)n {
  (void)n;
  mac_terminated = YES;
  cancel_hidden_trim();
  mac_mission_control_stop_timer();
  mac_mission_control_remove_app_observers();
  tray_remove_pressed_monitor();
  tray_hover_teardown();
  mac_cancel_quit_fallback_timer();
  mac_pinch_cancel_all();
  mac_pointer_lock_release();
  mac_quitting = YES;
  mac_primary_flush(win_slot_of(0));
  for (MBWinSlot *slot in win_slots.allValues) role_keep(slot, YES);
  update_apply_at_quit();
}
@end
static MBAppDelegate *app_delegate;

// The default network as it changes: another one than before (Wi-Fi to a cable, back online after none), not the
// first seen; the path's interfaces compared whole, a VPN's tunnel first whatever carries it (ios_app.m's network_start)
static nw_path_monitor_t network_monitor;
static void network_start(void) {
  network_monitor = nw_path_monitor_create();
  nw_path_monitor_set_queue(network_monitor, dispatch_get_main_queue());
  static NSString *was;
  nw_path_monitor_set_update_handler(network_monitor, ^(nw_path_t path) {
    NSMutableString *now = [NSMutableString string];
    if (nw_path_get_status(path) == nw_path_status_satisfied) {
      nw_path_enumerate_interfaces(path, ^bool(nw_interface_t i) {
        [now appendFormat:@"%s/%d,", nw_interface_get_name(i), (int)nw_interface_get_type(i)];
        return true;
      });
    }
    BOOL changed = was && ![was isEqualToString:now] && now.length > 0;
    was = now;
    if (changed) {
      fprintf(stdout, "mac: network now %s\n", now.UTF8String);
      fflush(stdout);
      say_system(@{@"network" : @YES});
    }
  });
  nw_path_monitor_start(network_monitor);
}

// The Mac or its displays asleep and awake again: how long, to the app (a sleep whose start was not seen is taken as a
// minute's, as the desktop app's followSleep), and the window's shown state and frame with it. In an embedder's run too
// (mb_embed_start), where no canvas is drawn meanwhile: watched once.
static void watch_displays(void) {
  static BOOL watched;
  if (watched) return;
  watched = YES;
  NSNotificationCenter *ws = NSWorkspace.sharedWorkspace.notificationCenter;
  [ws addObserverForName:NSWorkspaceWillSleepNotification object:nil queue:NSOperationQueue.mainQueue
              usingBlock:^(NSNotification *n) {
                mac_pinch_cancel_all();
                mac_pointer_lock_release();
                if (!asleep_at) asleep_at = MB_HOST_MONO_NS() ?: 1;
                woke_said_at = 0;
                pause_all_links();
                tell_state();
              }];
  [ws addObserverForName:NSWorkspaceDidWakeNotification object:nil queue:NSOperationQueue.mainQueue
              usingBlock:^(NSNotification *n) {
                uint64_t now = MB_HOST_MONO_NS();
                BOOL already_said = !asleep_at && woke_said_at && now >= woke_said_at && now - woke_said_at < 5000000000ull;
                uint64_t since = asleep_at ? asleep_at : now - 60000000000ull;
                asleep_at = 0;
                woke_said_at = 0;
                NSWindow *w = win_slot_of(0).win ?: the_view.window;
                for (int k = 1; !w && k < MB_WINS; k++) w = win_slot_of(k).win;  // (an embedder's: a canvas's)
                if (screens_asleep && (!w || MB_HOST_DISPLAY_ACTIVE(w))) screens_asleep = 0;
                trim_all_renders(YES);
                if (!already_said) say_shown(since);
                rebind_all_links();
                tell_state_with_rebind(YES);
                if (!sleep_holds_links()) mb_host_request_frame();
              }];
  [ws addObserverForName:NSWorkspaceScreensDidSleepNotification object:nil queue:NSOperationQueue.mainQueue
              usingBlock:^(NSNotification *n) {
                mac_pinch_cancel_all();
                mac_pointer_lock_release();
                screens_asleep = 1;
                pause_all_links();
                tell_state();
              }];
  [ws addObserverForName:NSWorkspaceScreensDidWakeNotification object:nil queue:NSOperationQueue.mainQueue
              usingBlock:^(NSNotification *n) {
                uint64_t since = asleep_at;
                asleep_at = 0;
                screens_asleep = 0;
                trim_all_renders(YES);
                if (since) {
                  say_shown(since);
                  woke_said_at = MB_HOST_MONO_NS() ?: 1;
                }
                rebind_all_links();
                tell_state_with_rebind(YES);
                mb_host_request_frame();
              }];
}

// What an app's own run hears of the Mac besides: its Space changed, its session about to end.
static void watch_sleep(void) {
  watch_displays();
  NSNotificationCenter *ws = NSWorkspace.sharedWorkspace.notificationCenter;
  [ws addObserverForName:NSWorkspaceActiveSpaceDidChangeNotification object:nil queue:NSOperationQueue.mainQueue
              usingBlock:^(NSNotification *n) {
                (void)n;
                mac_pinch_cancel_all();
                mac_pointer_lock_release();
                tell_state();
              }];
  [ws addObserverForName:NSWorkspaceWillPowerOffNotification object:nil queue:NSOperationQueue.mainQueue
              usingBlock:^(NSNotification *n) {
                (void)n;
                system_powering_off = YES;
                system_powering_off_at = mb_now_ms();
                update_log(@"system power-off detected; deferring any pending update swap");
              }];
}

// ---- The menu bar (@hostapi.menu_setup) ----
// The app's menus with its words: the system's items by their role (their actions AppKit's, or the view's for the
// editing ones: MBView's cut: …), with the keys macOS gives them; the app's own said back on the system's channel.
static NSControlStateValue menu_check_state(NSDictionary *it) {
  return it[@"checked"] == (__bridge id)kCFBooleanTrue ? NSControlStateValueOn : NSControlStateValueOff;
}

static NSMenuItem *menu_item(NSDictionary *it) {
  if (![it isKindOfClass:NSDictionary.class] || [it[@"separator"] isEqual:@YES]) return [NSMenuItem separatorItem];
  // (`{app}` in its words: the app's name, as the system shows it)
  NSString *title = [it[@"title"] isKindOfClass:NSString.class] ? it[@"title"] : @"";
  title = [title stringByReplacingOccurrencesOfString:@"{app}"
                                           withString:NSRunningApplication.currentApplication.localizedName ?: @""];
  NSString *role = it[@"role"], *action = it[@"action"];
  NSEventModifierFlags cmd = NSEventModifierFlagCommand;
  // role: its action, its key, the modifiers with it
  NSDictionary<NSString *, NSArray *> *roles = @{
    @"about" : @[ @"orderFrontStandardAboutPanel:", @"", @0 ],
    @"hide" : @[ @"hide:", @"h", @(cmd) ],
    @"hideOthers" : @[ @"hideOtherApplications:", @"h", @(cmd | NSEventModifierFlagOption) ],
    @"showAll" : @[ @"unhideAllApplications:", @"", @0 ],
    @"quit" : @[ @"terminate:", @"q", @(cmd) ],
    @"undo" : @[ @"undo:", @"z", @(cmd) ],
    @"redo" : @[ @"redo:", @"z", @(cmd | NSEventModifierFlagShift) ],
    @"cut" : @[ @"cut:", @"x", @(cmd) ],
    @"copy" : @[ @"copy:", @"c", @(cmd) ],
    @"paste" : @[ @"paste:", @"v", @(cmd) ],
    @"selectAll" : @[ @"selectAll:", @"a", @(cmd) ],
    @"close" : @[ @"performClose:", @"w", @(cmd) ],
    @"minimize" : @[ @"performMiniaturize:", @"m", @(cmd) ],
    @"zoom" : @[ @"performZoom:", @"", @0 ],
    @"fullScreen" : @[ @"toggleFullScreen:", @"f", @(cmd | NSEventModifierFlagControl) ],
    @"front" : @[ @"arrangeInFront:", @"", @0 ],
    @"show" : @[ @"showWindow:", @"", @0 ],
  };
  if ([role isKindOfClass:NSString.class] && [role isEqualToString:@"services"]) {
    NSMenuItem *item = [[NSMenuItem alloc] initWithTitle:title action:nil keyEquivalent:@""];
    item.submenu = [[NSMenu alloc] initWithTitle:title];
    NSApp.servicesMenu = item.submenu;
    return item;
  }
  NSArray *r = [role isKindOfClass:NSString.class] ? roles[role] : nil;
  if (r) {
    NSMenuItem *item = [[NSMenuItem alloc] initWithTitle:title action:NSSelectorFromString(r[0]) keyEquivalent:r[1]];
    item.keyEquivalentModifierMask = [r[2] unsignedIntegerValue];
    return item;
  }
  // (to whoever takes it: the app's delegate, last of those asked)
  NSMenuItem *item = [[NSMenuItem alloc] initWithTitle:title action:@selector(menuChosen:) keyEquivalent:@""];
  item.representedObject = [action isKindOfClass:NSString.class] ? action : @"";
  // its keys as the app has them ("Mod+Shift+H", "Alt+Up", "Mod+\\"): shown; the view takes them before the menu does
  // (an app's menu is MBShownKeysMenu, below), so the app does what they say once
  if ([it[@"keys"] isKindOfClass:NSString.class]) {
    NSArray<NSString *> *parts = [it[@"keys"] componentsSeparatedByString:@"+"];
    NSEventModifierFlags mods = 0;
    for (NSUInteger i = 0; i + 1 < parts.count; i++) {
      NSString *p = parts[i];
      if ([p isEqualToString:@"Mod"]) mods |= NSEventModifierFlagCommand;
      else if ([p isEqualToString:@"Alt"]) mods |= NSEventModifierFlagOption;
      else if ([p isEqualToString:@"Shift"]) mods |= NSEventModifierFlagShift;
      else if ([p isEqualToString:@"Ctrl"]) mods |= NSEventModifierFlagControl;
    }
    NSDictionary *named = @{
      @"Up" : [NSString stringWithFormat:@"%C", (unichar)NSUpArrowFunctionKey],
      @"Down" : [NSString stringWithFormat:@"%C", (unichar)NSDownArrowFunctionKey],
      @"Left" : [NSString stringWithFormat:@"%C", (unichar)NSLeftArrowFunctionKey],
      @"Right" : [NSString stringWithFormat:@"%C", (unichar)NSRightArrowFunctionKey],
      @"Space" : @" ",
      @"Escape" : @"\e",
      @"Enter" : @"\r",
      @"Plus" : @"+",
    };
    NSString *key = parts.lastObject;
    NSString *k = named[key] ?: key.lowercaseString;
    if (k.length) {
      item.keyEquivalent = k;
      item.keyEquivalentModifierMask = mods;
    }
  }
  // (what cannot be done now, greyed: the app says)
  if ([it[@"enabled"] isEqual:@NO]) item.enabled = NO;
  item.state = menu_check_state(it);
  return item;
}

// (the key window's view, and the app asked as that window: mac_menu_keys.h)
static MBView *key_view(void) {
  int wid = win_of(NSApp.keyWindow);
  return wid >= 0 ? win_slot_of(wid).view : the_view;
}
#define MB_KEY_VIEW() key_view()
#define MB_IN_KEY_WINDOW(call)                   \
  do {                                           \
    int wid_ = win_of(NSApp.keyWindow);          \
    if (wid_ < 0) break;                         \
    int back_ = win_active;                      \
    win_use(wid_);                               \
    call;                                        \
    win_use(back_);                              \
  } while (0)
#include "mac_menu_keys.h"

// Enabled and checked can change on the existing items without replacing the menu.
static id menu_shape(id v) {
  if ([v isKindOfClass:NSArray.class]) {
    NSMutableArray *out = [NSMutableArray arrayWithCapacity:[v count]];
    for (id e in v) [out addObject:menu_shape(e)];
    return out;
  }
  if ([v isKindOfClass:NSDictionary.class]) {
    NSMutableDictionary *out = [NSMutableDictionary dictionaryWithCapacity:[v count]];
    [v enumerateKeysAndObjectsUsingBlock:^(id k, id e, BOOL *stop) {
      (void)stop;
      if (![k isEqual:@"enabled"] && ![k isEqual:@"checked"]) out[k] = menu_shape(e);
    }];
    return out;
  }
  return v;
}

// What was last made (mb_host_menu_setup): its shape, the bar and the tray's menu, and the items made in them, each
// kept by reference: AppKit puts items of its own into the menus after (the window menu's Close All once the app has
// finished launching), so where an item stands says nothing of which one it is.
static NSArray *made_shape;
static NSMenu *made_bar;
static NSArray<NSMenuItem *> *made_bar_tops;
static NSArray<NSMenu *> *made_bar_menus;
static NSArray<NSArray<NSMenuItem *> *> *made_bar_items;
static NSArray<NSMenuItem *> *made_tray_items;

static NSImage *tray_base_image;
static NSString *tray_base_title;
static NSString *tray_base_a11y_desc;
static NSString *tray_top_line;
static NSString *tray_bottom_line;

// The tray icon's own picture (the tray menu's "icon_png": a PNG, base64, a `data:` URL's prefix allowed; else its
// "icon_path": an image file, `~` its owner's home), first of the two that makes an image; nil where neither does (the
// tray then as without either: "symbol", "title", the app's icon). As the menu bar has it: 18 points high (wide by its
// own proportions), every pixel rep kept as it is (a 2x / 3x original drawn sharp, not scaled down to 18 pixels), and a
// template, tinted by the bar as the system's symbols are, unless "template": false (drawn in its own colours).
// What makes an image (tray_icon_image): bytes ImageIO reads, whole (a PNG to its IEND, a JPEG to its end marker:
// ImageIO itself draws a cut file, the missing rows blank), of 1 to 2048 pixels each way, whose 18-point-high picture
// is 1 to 64 points wide; files of at most 4 MB.
enum { TRAY_ICON_MAX_PIXELS = 2048, TRAY_ICON_MAX_BYTES = 4 << 20 };
static const double tray_icon_height = 18.0, tray_icon_max_width = 64.0, tray_update_max_width = 160.0;

// Whether `data` that says it is a PNG or a JPEG is one whole: a PNG's chunks, IHDR first, each within the bytes, to
// IEND at the very end; a JPEG ending with its end marker. Other formats: as ImageIO finds them.
static BOOL tray_icon_whole(NSData *data) {
  const uint8_t *b = data.bytes;
  NSUInteger n = data.length;
  static const uint8_t png[8] = {0x89, 'P', 'N', 'G', '\r', '\n', 0x1a, '\n'};
  if (n >= 8 && !memcmp(b, png, 8)) {
    NSUInteger at = 8;
    for (int i = 0;; i++) {
      if (n - at < 12) return NO;
      uint64_t len = ((uint64_t)b[at] << 24) | ((uint64_t)b[at + 1] << 16) | ((uint64_t)b[at + 2] << 8) | b[at + 3];
      if (len > n - at - 12) return NO;
      const uint8_t *type = b + at + 4;
      if (i == 0 && memcmp(type, "IHDR", 4)) return NO;
      at += 12 + (NSUInteger)len;
      if (!memcmp(type, "IEND", 4)) return at == n;
    }
  }
  if (n >= 2 && b[0] == 0xff && b[1] == 0xd8) return n >= 4 && b[n - 2] == 0xff && b[n - 1] == 0xd9;
  return YES;
}

static NSImage *tray_icon_image_sized(NSData *data, double height, double max_width) {
  if (!data.length || data.length > TRAY_ICON_MAX_BYTES || !tray_icon_whole(data)) return nil;
  if (!isfinite(height) || !(height >= 1.0) || !isfinite(max_width) || !(max_width >= 1.0)) return nil;
  CGImageSourceRef src = CGImageSourceCreateWithData((__bridge CFDataRef)data, NULL);
  if (!src) return nil;
  BOOL whole = CGImageSourceGetStatus(src) == kCGImageStatusComplete && CGImageSourceGetCount(src) > 0 &&
               CGImageSourceGetStatusAtIndex(src, 0) == kCGImageStatusComplete;
  NSDictionary *props = whole ? CFBridgingRelease(CGImageSourceCopyPropertiesAtIndex(src, 0, NULL)) : nil;
  CFRelease(src);
  double pw = [props[(__bridge NSString *)kCGImagePropertyPixelWidth] doubleValue];
  double ph = [props[(__bridge NSString *)kCGImagePropertyPixelHeight] doubleValue];
  if (!(pw >= 1 && ph >= 1 && pw <= TRAY_ICON_MAX_PIXELS && ph <= TRAY_ICON_MAX_PIXELS)) return nil;
  double w = round(height * pw / ph * 2.0) / 2.0;
  if (!(w >= 1.0 && w <= max_width)) return nil;
  // (decoded now, every pixel: a damaged stream (its chunks whole, its compressed rows not) decodes to nothing)
  src = CGImageSourceCreateWithData((__bridge CFDataRef)data, NULL);
  CGImageRef cg = src ? CGImageSourceCreateImageAtIndex(src, 0, (__bridge CFDictionaryRef) @{
    (__bridge NSString *)kCGImageSourceShouldCacheImmediately : @YES
  }) : NULL;
  if (src) CFRelease(src);
  CFDataRef pixels = cg ? CGDataProviderCopyData(CGImageGetDataProvider(cg)) : NULL;
  BOOL decoded = pixels && CFDataGetLength(pixels) > 0 && CGImageGetWidth(cg) == (size_t)pw &&
                 CGImageGetHeight(cg) == (size_t)ph;
  if (pixels) CFRelease(pixels);
  NSBitmapImageRep *rep = decoded ? [[NSBitmapImageRep alloc] initWithCGImage:cg] : nil;
  if (cg) CGImageRelease(cg);
  if (!rep) return nil;
  NSSize size = NSMakeSize(w, height);
  rep.size = size;
  NSImage *img = [[NSImage alloc] initWithSize:size];
  [img addRepresentation:rep];
  return img;
}

static NSImage *tray_icon_image(NSData *data) {
  return tray_icon_image_sized(data, tray_icon_height, tray_icon_max_width);
}

static NSImage *tray_decode_png_b64(NSString *png, double height, double max_width) {
  if (![png isKindOfClass:NSString.class] || !png.length) return nil;
  NSString *b64 = png;
  NSRange sep = [b64 rangeOfString:@","];
  if ([b64 hasPrefix:@"data:"]) b64 = sep.location != NSNotFound ? [b64 substringFromIndex:NSMaxRange(sep)] : @"";
  return tray_icon_image_sized(
      [[NSData alloc] initWithBase64EncodedString:b64 options:NSDataBase64DecodingIgnoreUnknownCharacters],
      height, max_width);
}

// The tray's "icon_png" as an image (tray_icon_image), nil where it gives none. Decoded where it is given: bytes
// already in memory, nothing read.
static NSImage *tray_png_image(NSDictionary *mac_tray) {
  id png = mac_tray[@"icon_png"];
  if (![png isKindOfClass:NSString.class] || ![png length]) return nil;
  return tray_decode_png_b64(png, tray_icon_height, tray_icon_max_width);
}

// The tray's "icon_path" read and decoded off the main thread (a file of at most 4 MB) each time the tray is given
// with it (given again alike too: the file may have changed), `tray_gen` the tray given now, to which an image read
// for one given before comes too late. The image last read kept by its path and bytes (tray_path_*): shown at once
// while it is read again, so nothing flickers, and nothing done where the bytes are the same; where the file now
// makes none, let go, the fallback shown. tray_path_settled: the tray (its tray_gen) whose read has come back.
static uint64_t tray_gen, tray_path_settled;
static NSString *tray_path_read;
static NSImage *tray_path_image;
static NSData *tray_path_bytes;

static void tray_set_button(NSDictionary *mac_tray, NSImage *custom);

static NSImage *tray_dressed(NSImage *img, NSDictionary *mac_tray, NSString *description) {
  if (!img) return nil;
  img = [img copy];
  img.template = ![mac_tray[@"template"] isEqual:@NO];
  if (description.length) img.accessibilityDescription = description;
  return img;
}

static void tray_read_path(NSDictionary *mac_tray, NSString *path, uint64_t gen) {
  dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
    NSImage *img = nil;
    NSData *data = nil;
    NSString *file = [path stringByExpandingTildeInPath];
    NSFileHandle *fh = [NSFileHandle fileHandleForReadingAtPath:file];
    if (fh) {
      data = [fh readDataUpToLength:TRAY_ICON_MAX_BYTES + 1 error:NULL];
      [fh closeAndReturnError:NULL];
      img = tray_icon_image(data);
    }
    dispatch_async(dispatch_get_main_queue(), ^{
      if (gen != tray_gen || !tray_item) return;
      tray_path_settled = gen;
      BOOL had = [path isEqualToString:tray_path_read ?: @""];
      if (!img) {
        tray_path_read = nil;
        tray_path_image = nil;
        tray_path_bytes = nil;
        // (the image read before for it, shown till now: the fallback instead)
        if (had) tray_set_button(mac_tray, nil);
        return;
      }
      if (had && [data isEqualToData:tray_path_bytes]) return;
      tray_path_read = path;
      tray_path_image = img;
      tray_path_bytes = data;
      tray_set_button(mac_tray, img);
    });
  });
}

// The tray given again just as it was (menu_setup_again): its "icon_path" (where its "icon_png" gives no image) read
// again, the file may have changed.
static void tray_read_again(NSArray *menus) {
  for (NSDictionary *m in menus) {
    if (![m isKindOfClass:NSDictionary.class] || ![m[@"role"] isEqual:@"tray"] || ![m[@"macos"] isEqual:@YES]) continue;
    id path = m[@"icon_path"];
    if (tray_item && [path isKindOfClass:NSString.class] && [path length] && !tray_png_image(m))
      tray_read_path(m, path, ++tray_gen);
    return;
  }
}

static void tray_draw_lines(NSStatusBarButton *button, NSString *top, NSString *bottom) {
  NSImage *icon = tray_base_image;
  const CGFloat height = 22.0, line_height = 11.0, text_width = 56.0;
  NSSize icon_size = icon ? icon.size : NSZeroSize;
  CGFloat text_x = icon ? ceil(icon_size.width) + 3.0 : 0;
  NSSize size = NSMakeSize(text_x + text_width, height);
  // (the lines' look is the same each time they are drawn, a second's numbers over and over: made once)
  // (black in a template, tinted by the bar; beside an icon in its own colours, the bar's own text colour as drawn)
  static NSDictionary *template_attributes, *colour_attributes;
  static dispatch_once_t attributes_made;
  dispatch_once(&attributes_made, ^{
    NSMutableParagraphStyle *paragraph = [NSMutableParagraphStyle new];
    paragraph.alignment = NSTextAlignmentRight;
    paragraph.lineBreakMode = NSLineBreakByTruncatingTail;
    NSFont *font = [NSFont monospacedDigitSystemFontOfSize:9.0 weight:NSFontWeightMedium];
    template_attributes = @{
      NSFontAttributeName : font,
      NSForegroundColorAttributeName : NSColor.blackColor,
      NSParagraphStyleAttributeName : [paragraph copy],
    };
    colour_attributes = @{
      NSFontAttributeName : font,
      NSForegroundColorAttributeName : NSColor.labelColor,
      NSParagraphStyleAttributeName : [paragraph copy],
    };
  });
  BOOL tinted = icon ? icon.isTemplate : YES;
  NSDictionary *attributes = tinted ? template_attributes : colour_attributes;
  NSImage *image = [NSImage imageWithSize:size flipped:YES drawingHandler:^BOOL(NSRect rect) {
    (void)rect;
    [icon drawInRect:NSMakeRect(0, (height - icon_size.height) / 2, icon_size.width, icon_size.height)
            fromRect:NSZeroRect operation:NSCompositingOperationSourceOver fraction:1.0 respectFlipped:YES hints:nil];
    NSStringDrawingOptions options = NSStringDrawingUsesLineFragmentOrigin | NSStringDrawingTruncatesLastVisibleLine;
    [top drawWithRect:NSMakeRect(text_x, 0, text_width, line_height) options:options attributes:attributes];
    [bottom drawWithRect:NSMakeRect(text_x, line_height, text_width, line_height) options:options attributes:attributes];
    return YES;
  }];
  // (an icon in its own colours ("template": false) drawn so still, the lines with it then not tinted either)
  image.template = tinted;
  button.title = @"";
  button.image = image;
}

static void tray_restore_base(NSStatusBarButton *button) {
  if (!button) return;
  if (tray_top_line.length || tray_bottom_line.length) {
    tray_draw_lines(button, tray_top_line, tray_bottom_line);
  } else {
    button.image = tray_base_image;
    button.title = tray_base_title ?: @"";
  }
}

void mb_host_tray_set_lines(const char *top, int64_t top_len, const char *bottom, int64_t bottom_len) {
  @autoreleasepool {
    // Own the strings before the FFI call returns, so a queued update can outlive its Pion arguments.
    NSString *top_line = top_len > 0 ? [[NSString alloc] initWithBytes:top length:(NSUInteger)top_len encoding:NSUTF8StringEncoding] : @"";
    NSString *bottom_line = bottom_len > 0 ? [[NSString alloc] initWithBytes:bottom length:(NSUInteger)bottom_len encoding:NSUTF8StringEncoding] : @"";
    void (^update)(void) = ^{
      NSStatusBarButton *button = tray_item.button;
      if (!button) return;
      if ([top_line isEqualToString:tray_top_line ?: @""] && [bottom_line isEqualToString:tray_bottom_line ?: @""]) return;
      tray_top_line = top_line;
      tray_bottom_line = bottom_line;
      if (tray_overlay_image) return;
      CGFloat anchor_right = 0.0;
      NSWindow *begin_win = nil;
      NSRect begin_frame = NSZeroRect;
      BOOL begin_had_pending = NO;
      BOOL have_anchor = tray_resize_begin(button, &anchor_right, &begin_win, &begin_frame, &begin_had_pending);
      if (top_line.length || bottom_line.length) {
        tray_draw_lines(button, top_line, bottom_line);
      } else {
        button.image = tray_base_image;
        button.title = tray_base_title;
        if (tray_explicit_length <= 0) tray_item.length = NSVariableStatusItemLength;
      }
      tray_resize_end(button, have_anchor, anchor_right, begin_win, begin_frame, begin_had_pending);
      if (tray_pressed_hold) {
        tray_apply_button_highlight(button);
        tray_schedule_pressed_restore();
      }
    };
    if (NSThread.isMainThread) update();
    else dispatch_async(dispatch_get_main_queue(), update);
  }
}

static BOOL tray_json_is_bool(id v) {
  return [v isKindOfClass:NSNumber.class] && CFGetTypeID((__bridge CFTypeRef)v) == CFBooleanGetTypeID();
}

static BOOL tray_json_is_num(id v) {
  return [v isKindOfClass:NSNumber.class] && CFGetTypeID((__bridge CFTypeRef)v) != CFBooleanGetTypeID();
}

int32_t mb_host_tray_update(const char *json, int64_t len) {
  if (![NSThread isMainThread]) return 0;
  @autoreleasepool {
    NSStatusBarButton *btn = tray_item.button;
    if (!tray_item || !btn || !json || len <= 0) return 0;
    NSData *d = [NSData dataWithBytes:json length:(NSUInteger)len];
    id parsed = [NSJSONSerialization JSONObjectWithData:d options:0 error:NULL];
    if (![parsed isKindOfClass:NSDictionary.class]) return 0;
    NSDictionary *dict = (NSDictionary *)parsed;

    id raw_icon = dict[@"icon_png"];
    id raw_template = dict[@"template"];
    id raw_height = dict[@"height"];
    id raw_length = dict[@"length"];
    id raw_pressed = dict[@"pressed"];

    BOOL has_icon = (raw_icon != nil);
    BOOL clear_icon = NO;
    NSString *icon_str = nil;
    if (has_icon) {
      if (![raw_icon isKindOfClass:NSString.class]) return 0;
      icon_str = (NSString *)raw_icon;
      if (icon_str.length == 0) clear_icon = YES;
    }

    BOOL has_template = (raw_template != nil);
    BOOL want_template = YES;
    if (has_template) {
      if (!tray_json_is_bool(raw_template)) return 0;
      want_template = [raw_template boolValue];
    }

    BOOL has_height = (raw_height != nil);
    double want_height = tray_icon_height;
    if (has_height) {
      if (!tray_json_is_num(raw_height)) return 0;
      want_height = [raw_height doubleValue];
      double max_h = NSStatusBar.systemStatusBar.thickness;
      if (!(max_h >= 1.0)) max_h = 22.0;
      if (!isfinite(want_height) || want_height < 1.0 || want_height > max_h) return 0;
    }

    BOOL has_length = (raw_length != nil);
    double want_length = 0.0;
    if (has_length) {
      if (!tray_json_is_num(raw_length)) return 0;
      want_length = [raw_length doubleValue];
      if (!isfinite(want_length) || want_length < 0.0 || want_length > 1000.0) return 0;
    }

    BOOL has_pressed = (raw_pressed != nil);
    BOOL want_pressed = NO;
    if (has_pressed) {
      if (!tray_json_is_bool(raw_pressed)) return 0;
      want_pressed = [raw_pressed boolValue];
    }

    NSImage *decoded = nil;
    if (has_icon && !clear_icon) {
      decoded = tray_decode_png_b64(icon_str, want_height, tray_update_max_width);
      if (!decoded) return 0;
      decoded.template = want_template;
      NSString *desc = btn.toolTip.length ? btn.toolTip : (tray_base_title.length ? tray_base_title : tray_base_a11y_desc);
      if (desc.length) decoded.accessibilityDescription = desc;
    }

    // All validation passed; apply atomically.
    BOOL may_resize = has_icon || has_length;
    BOOL button_changed = may_resize;
    CGFloat anchor_right = 0.0;
    NSWindow *begin_win = nil;
    NSRect begin_frame = NSZeroRect;
    BOOL begin_had_pending = NO;
    BOOL have_anchor =
        may_resize ? tray_resize_begin(btn, &anchor_right, &begin_win, &begin_frame, &begin_had_pending) : NO;
    if (has_icon) {
      if (clear_icon) {
        tray_overlay_image = nil;
        tray_restore_base(btn);
      } else {
        tray_overlay_image = decoded;
        btn.image = tray_overlay_image;
        btn.title = @"";
      }
    } else if (has_template && tray_overlay_image && tray_overlay_image.template != want_template) {
      tray_overlay_image.template = want_template;
      [btn setNeedsDisplay:YES];
      button_changed = YES;
    }
    if (has_length) {
      tray_explicit_length = want_length > 0.0 ? (CGFloat)want_length : 0.0;
      tray_item.length = want_length > 0.0 ? (CGFloat)want_length : NSVariableStatusItemLength;
    }
    if (may_resize) {
      tray_resize_end(btn, have_anchor, anchor_right, begin_win, begin_frame, begin_had_pending);
    }
    if (has_pressed) {
      tray_set_pressed_hold(want_pressed);
    } else if (tray_pressed_hold && (button_changed || tray_button_needs_highlight(btn))) {
      tray_apply_button_highlight(btn);
      tray_schedule_pressed_restore();
    }
    tray_hover_reconcile();
    return 1;
  }
}

moonbit_string_t mb_host_tray_place(void) {
  if (![NSThread isMainThread]) return moonbit_make_string_raw(0);
  @autoreleasepool {
    MBTrayPlace place;
    if (!tray_item || !tray_read_place(tray_item.button, &place, YES)) {
      return moonbit_make_string_raw(0);
    }
    NSDictionary *dict = @{
      @"x" : @(place.sr.origin.x),
      @"y" : @(place.sr.origin.y),
      @"w" : @(place.sr.size.width),
      @"h" : @(place.sr.size.height),
      @"work_x" : @(place.vf.origin.x),
      @"work_y" : @(place.vf.origin.y),
      @"work_w" : @(place.vf.size.width),
      @"work_h" : @(place.vf.size.height),
      @"scale" : @(place.scale),
      @"dark" : @(place.dark),
    };
    NSData *d = [NSJSONSerialization dataWithJSONObject:dict options:0 error:NULL];
    if (!d) return moonbit_make_string_raw(0);
    NSString *s = [[NSString alloc] initWithData:d encoding:NSUTF8StringEncoding];
    return mb_string_from_ns(s ?: @"");
  }
}

// Update the enabled and checked states of the app's actions. AppKit owns system items. Return NO for an item missing from
// the menu, to be made again. Items AppKit put in (the window menu's Close All, its list of windows) are left as they are.
static BOOL menu_enabled_again(NSMenu *menu, NSArray<NSMenuItem *> *made, id items) {
  NSArray *given = [items isKindOfClass:NSArray.class] ? items : @[];
  if (!menu || !made || made.count != given.count) return NO;
  for (NSUInteger j = 0; j < given.count; j++) {
    if (made[j].menu != menu) return NO;
  }
  for (NSUInteger j = 0; j < given.count; j++) {
    NSDictionary *it = given[j];
    NSMenuItem *item = made[j];
    if (item.action != @selector(menuChosen:) || ![it isKindOfClass:NSDictionary.class]) continue;
    BOOL want = ![it[@"enabled"] isEqual:@NO];
    if (item.enabled != want) item.enabled = want;
    NSControlStateValue state = menu_check_state(it);
    if (item.state != state) item.state = state;
  }
  return YES;
}

// The menu bar given again with only its items' enabled or checked state changed: those set on the items made, nothing made again
// (making the bar anew costs AppKit 8-14 ms on the main thread, each time a chat opens or closes)
static BOOL menu_setup_again(NSArray *menus, NSArray *shape) {
  if (!made_bar || NSApp.mainMenu != made_bar || ![shape isEqual:made_shape]) return NO;
  NSInteger k = 0;
  NSDictionary *mac_tray = nil;
  for (NSDictionary *m in menus) {
    if (![m isKindOfClass:NSDictionary.class]) continue;
    if ([m[@"role"] isEqual:@"tray"]) {
      if ([m[@"macos"] isEqual:@YES]) mac_tray = m;
      continue;
    }
    if (!(k < (NSInteger)made_bar_tops.count && k < (NSInteger)made_bar_menus.count &&
          k < (NSInteger)made_bar_items.count))
      return NO;
    NSMenuItem *top = made_bar_tops[(NSUInteger)k];
    NSMenu *menu = made_bar_menus[(NSUInteger)k];
    if (top.menu != made_bar || top.submenu != menu ||
        !menu_enabled_again(menu, made_bar_items[(NSUInteger)k], m[@"items"]))
      return NO;
    k++;
  }
  if (k != (NSInteger)made_bar_tops.count) return NO;
  if (mac_tray)
    return tray_item && (tray_left_event ? tray_item.menu == nil : tray_item.menu == made_tray_menu) &&
           made_tray_items && menu_enabled_again(made_tray_menu, made_tray_items, mac_tray[@"items"]);
  return !made_tray_menu && !made_tray_items && !tray_item;
}

#ifndef MB_MAC_MOUSE_LOCATION
#define MB_MAC_MOUSE_LOCATION() ([NSEvent mouseLocation])
#endif

static BOOL tray_hover_event;
static BOOL tray_hovered;
static BOOL tray_hover_has_place;
static MBTrayPlace tray_hover_last_place;
static NSTrackingArea *tray_hover_area;
static __weak NSStatusBarButton *tray_hover_button;
static id tray_hover_owner;
static id tray_hover_screen_observer;
static BOOL tray_hover_window_observed;
static dispatch_source_t tray_hover_exit_recheck_timer;
static uint64_t tray_hover_exit_recheck_gen;

static void tray_hover_exit_recheck_cancel(void) {
  tray_hover_exit_recheck_gen++;
  if (tray_hover_exit_recheck_timer) {
    dispatch_source_cancel(tray_hover_exit_recheck_timer);
    tray_hover_exit_recheck_timer = nil;
  }
}

static void tray_hover_exit_recheck_fire(uint64_t gen) {
  if (gen != tray_hover_exit_recheck_gen || !tray_hover_exit_recheck_timer) return;
  tray_hover_exit_recheck_cancel();
  tray_hover_reconcile();
}

static void tray_hover_exit_recheck_arm(uint64_t delay_ns) {
  if (tray_hover_exit_recheck_timer) return;
  uint64_t gen = ++tray_hover_exit_recheck_gen;
  dispatch_source_t timer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, dispatch_get_main_queue());
  if (!timer) return;
  tray_hover_exit_recheck_timer = timer;
  dispatch_source_set_event_handler(timer, ^{
    tray_hover_exit_recheck_fire(gen);
  });
  dispatch_source_set_timer(timer, dispatch_time(DISPATCH_TIME_NOW, (int64_t)delay_ns),
                            DISPATCH_TIME_FOREVER, 10ULL * NSEC_PER_MSEC);
  dispatch_activate(timer);
}

static void tray_hover_exit_recheck_reset_if_armed(uint64_t delay_ns) {
  if (!tray_hover_exit_recheck_timer) return;
  tray_hover_exit_recheck_cancel();
  tray_hover_exit_recheck_arm(delay_ns);
}

static void tray_hover_arm_recheck(uint64_t now) {
  uint64_t elapsed = (now >= tray_resize_pending_ns) ? (now - tray_resize_pending_ns) : 0;
  uint64_t delay_ns = (elapsed < TRAY_RESIZE_PENDING_TTL_NS)
                          ? (TRAY_RESIZE_PENDING_TTL_NS - elapsed + 20ULL * NSEC_PER_MSEC)
                          : 20ULL * NSEC_PER_MSEC;
  tray_hover_exit_recheck_arm(delay_ns);
}

static MBTrayPlace tray_hover_fallback_place(void) {
  if (tray_hover_has_place) return tray_hover_last_place;
  MBTrayPlace zero = {0};
  zero.scale = 1.0;
  return zero;
}

static void tray_hover_emit(BOOL entered, MBTrayPlace place) {
  say_system(@{
    @"tray_hover" : @{
      @"entered" : @(entered),
      @"x" : @(place.sr.origin.x),
      @"y" : @(place.sr.origin.y),
      @"w" : @(place.sr.size.width),
      @"h" : @(place.sr.size.height),
      @"work_x" : @(place.vf.origin.x),
      @"work_y" : @(place.vf.origin.y),
      @"work_w" : @(place.vf.size.width),
      @"work_h" : @(place.vf.size.height),
      @"scale" : @(place.scale),
    }
  });
}

static void tray_hover_remove_area(void) {
  NSStatusBarButton *old_btn = tray_hover_button;
  if (tray_hover_area && old_btn) {
    [old_btn removeTrackingArea:tray_hover_area];
  }
  tray_hover_area = nil;
  tray_hover_button = nil;
}

static void tray_hover_remove_observer(void) {
  if (tray_hover_window_observed && tray_hover_owner) {
    NSNotificationCenter *nc = NSNotificationCenter.defaultCenter;
    [nc removeObserver:tray_hover_owner name:NSWindowDidMoveNotification object:nil];
    [nc removeObserver:tray_hover_owner name:NSWindowDidResizeNotification object:nil];
  }
  tray_hover_window_observed = NO;
  if (tray_hover_screen_observer) {
    [NSNotificationCenter.defaultCenter removeObserver:tray_hover_screen_observer];
    tray_hover_screen_observer = nil;
  }
}

static void tray_hover_teardown(void) {
  tray_hover_reconcile_deferred = NO;
  tray_hover_exit_recheck_cancel();
  tray_hover_remove_area();
  tray_hover_remove_observer();
  tray_hovered = NO;
  tray_hover_event = NO;
  tray_hover_has_place = NO;
  tray_hover_last_place = (MBTrayPlace){0};
  tray_hover_owner = nil;
}

static void tray_hover_clear(void) {
  tray_hover_reconcile_deferred = NO;
  tray_hover_exit_recheck_cancel();
  tray_hover_remove_area();
  tray_hover_remove_observer();
  if (tray_hovered) {
    MBTrayPlace place = tray_hover_fallback_place();
    tray_hovered = NO;
    tray_hover_emit(NO, place);
  }
  tray_hover_event = NO;
  tray_hover_has_place = NO;
  tray_hover_last_place = (MBTrayPlace){0};
  tray_hover_owner = nil;
}

static void tray_hover_switch_button(NSStatusBarButton *btn) {
  if (tray_hover_button && tray_hover_button != btn) {
    tray_hover_exit_recheck_cancel();
    tray_hover_remove_area();
    if (tray_hovered) {
      MBTrayPlace place = tray_hover_fallback_place();
      tray_hovered = NO;
      tray_hover_emit(NO, place);
    }
  }
}

static void tray_hover_reconcile(void) {
  if (tray_resize_in_progress > 0) {
    tray_hover_reconcile_deferred = YES;
    return;
  }
  if (!tray_hovered) return;
  NSStatusBarButton *btn = tray_item.button;
  NSWindow *bw = btn.window;
  if (!tray_hover_event || !btn || !bw || !bw.isVisible) {
    MBTrayPlace place = tray_hover_fallback_place();
    tray_hovered = NO;
    tray_hover_exit_recheck_cancel();
    tray_hover_emit(NO, place);
    return;
  }
  uint64_t now = tray_place_now_ns();
  CGFloat dx = 0.0;
  BOOL anchored = tray_resize_pending_offset_at(bw, now, &dx);
  NSPoint mouse = MB_MAC_MOUSE_LOCATION();
  BOOL inside = tray_mouse_in_button_with_dx(btn, bw, mouse, dx) ||
                (anchored && tray_mouse_in_button_with_dx(btn, bw, mouse, 0.0));
  if (!inside) {
    MBTrayPlace place;
    if (tray_read_place_with_dx(btn, bw, anchored, dx, &place, YES)) {
      tray_hover_last_place = place;
      tray_hover_has_place = YES;
    } else {
      place = tray_hover_fallback_place();
    }
    tray_hovered = NO;
    tray_hover_exit_recheck_cancel();
    tray_hover_emit(NO, place);
    return;
  }
  if (!anchored) {
    tray_hover_exit_recheck_cancel();
  }
  MBTrayPlace place;
  if (!tray_read_place_with_dx(btn, bw, anchored, dx, &place, YES)) {
    tray_hovered = NO;
    tray_hover_exit_recheck_cancel();
    tray_hover_emit(NO, tray_hover_fallback_place());
    return;
  }
  if (!tray_hover_has_place || !NSEqualRects(place.sr, tray_hover_last_place.sr) ||
      !NSEqualRects(place.vf, tray_hover_last_place.vf) || place.scale != tray_hover_last_place.scale) {
    // (the pointer never left it, so never said as out: in, again, at the place it has now)
    tray_hover_last_place = place;
    tray_hover_has_place = YES;
    tray_hover_emit(YES, place);
  }
}

static void tray_hover_set_entered(BOOL entered, NSEvent *event) {
  if (!tray_hover_event) return;
  if (event && event.trackingArea && tray_hover_area && event.trackingArea != tray_hover_area) return;
  NSStatusBarButton *btn = tray_item.button;
  if (entered) {
    if (tray_hovered || !btn) return;
    NSWindow *bw = btn.window;
    uint64_t now = tray_place_now_ns();
    CGFloat dx = 0.0;
    BOOL anchored = bw ? tray_resize_pending_offset_at(bw, now, &dx) : NO;
    MBTrayPlace place;
    if (!tray_read_place_with_dx(btn, bw, anchored, dx, &place, NO)) return;
    tray_hovered = YES;
    tray_hover_last_place = place;
    tray_hover_has_place = YES;
    if (!anchored) {
      tray_hover_exit_recheck_cancel();
    }
    tray_hover_emit(YES, place);
  } else {
    if (!tray_hovered) return;
    NSWindow *bw = btn ? btn.window : nil;
    uint64_t now = tray_place_now_ns();
    CGFloat dx = 0.0;
    BOOL anchored = bw ? tray_resize_pending_offset_at(bw, now, &dx) : NO;
    if (anchored && bw && bw.isVisible && tray_mouse_in_button_with_dx(btn, bw, MB_MAC_MOUSE_LOCATION(), dx)) {
      tray_hover_arm_recheck(now);
      return;
    }
    tray_hover_exit_recheck_cancel();
    MBTrayPlace place;
    if (btn && tray_read_place_with_dx(btn, bw, anchored, dx, &place, YES)) {
      tray_hover_last_place = place;
      tray_hover_has_place = YES;
    } else {
      place = tray_hover_fallback_place();
    }
    tray_hovered = NO;
    tray_hover_emit(NO, place);
  }
}

@interface MBTrayHoverOwner : NSObject
- (void)mouseEntered:(NSEvent *)event;
- (void)mouseExited:(NSEvent *)event;
- (void)windowPlaced:(NSNotification *)note;
@end

@implementation MBTrayHoverOwner
// The menu bar moves the item's window over some 20 ms after its width changed, and for a neighbour's width: its place then.
- (void)windowPlaced:(NSNotification *)note {
  if (note.object == tray_item.button.window) {
    if (tray_pressed_hold && tray_item.button && tray_button_needs_highlight(tray_item.button)) {
      tray_apply_button_highlight(tray_item.button);
      tray_schedule_pressed_restore();
    }
    tray_hover_reconcile();
  }
}
- (void)mouseEntered:(NSEvent *)event {
  tray_hover_set_entered(YES, event);
}
- (void)mouseExited:(NSEvent *)event {
  tray_hover_set_entered(NO, event);
}
@end

static void tray_hover_install(NSStatusBarButton *btn) {
  if (!btn) {
    tray_hover_clear();
    return;
  }
  tray_hover_switch_button(btn);
  tray_hover_event = YES;
  if (!tray_hover_owner) {
    tray_hover_owner = [MBTrayHoverOwner new];
  }
  if (!tray_hover_window_observed) {
    NSNotificationCenter *nc = NSNotificationCenter.defaultCenter;
    for (NSNotificationName name in @[ NSWindowDidMoveNotification, NSWindowDidResizeNotification ]) {
      [nc addObserver:tray_hover_owner selector:@selector(windowPlaced:) name:name object:nil];
    }
    tray_hover_window_observed = YES;
  }
  if (!tray_hover_area || tray_hover_button != btn) {
    tray_hover_remove_area();
    NSTrackingAreaOptions opts =
        NSTrackingMouseEnteredAndExited | NSTrackingActiveAlways | NSTrackingInVisibleRect;
    NSTrackingArea *area = [[NSTrackingArea alloc] initWithRect:NSZeroRect
                                                        options:opts
                                                          owner:tray_hover_owner
                                                       userInfo:nil];
    [btn addTrackingArea:area];
    tray_hover_area = area;
    tray_hover_button = btn;
  }
  if (!tray_hover_screen_observer) {
    tray_hover_screen_observer = [NSNotificationCenter.defaultCenter
        addObserverForName:NSApplicationDidChangeScreenParametersNotification
                    object:nil
                     queue:nil
                usingBlock:^(NSNotification *note) {
                  (void)note;
                  if (NSThread.isMainThread) {
                    tray_hover_reconcile();
                  } else {
                    dispatch_async(dispatch_get_main_queue(), ^{
                      tray_hover_reconcile();
                    });
                  }
                }];
  }
}

// The tray icon's button as `mac_tray` says, its own picture `custom` (nil none: "symbol", "title", the app's icon).
static void tray_set_button(NSDictionary *mac_tray, NSImage *custom) {
  NSStatusBarButton *btn = tray_item.button;
  if (!btn) return;
  NSString *symbol = [mac_tray[@"symbol"] isKindOfClass:NSString.class] ? mac_tray[@"symbol"] : nil;
  NSString *t_title = [mac_tray[@"title"] isKindOfClass:NSString.class] ? mac_tray[@"title"] : nil;
  NSString *tooltip = [mac_tray[@"tooltip"] isKindOfClass:NSString.class] ? mac_tray[@"tooltip"] : nil;
  btn.toolTip = tooltip.length ? tooltip : nil;
  id raw_a11y_help = mac_tray[@"accessibility_help"];
  if ([raw_a11y_help isKindOfClass:NSString.class]) {
    NSString *a11y_help = (NSString *)raw_a11y_help;
    btn.accessibilityHelp = a11y_help.length ? a11y_help : nil;
  } else {
    btn.accessibilityHelp = btn.toolTip;
  }
  NSString *a11y_name = tooltip.length ? tooltip : (t_title.length ? t_title : nil);
  NSImage *base_img = tray_dressed(custom, mac_tray, a11y_name);
  if (!base_img && symbol.length) {
    if (@available(macOS 11.0, *)) {
      NSImage *img = [NSImage imageWithSystemSymbolName:symbol
                               accessibilityDescription:a11y_name ?: @""];
      if (img) {
        img.template = YES;
        base_img = img;
      }
    }
  }
  NSString *base_title = @"";
  // (the title beside the icon unless "show_title": false, where it names the menu only; with no icon, always)
  if (t_title.length && !(base_img && [mac_tray[@"show_title"] isEqual:@NO])) base_title = t_title;
  if (!base_img && !base_title.length) {
    NSImage *icon = [NSApp.applicationIconImage copy];
    if (icon) {
      icon.size = NSMakeSize(18, 18);
      icon.template = YES;
      base_img = icon;
    } else {
      NSString *name = NSRunningApplication.currentApplication.localizedName ?: @"";
      base_title = name.length ? [name substringToIndex:1] : @"•";
    }
  }
  tray_base_image = base_img;
  tray_base_title = base_title;
  tray_base_a11y_desc = a11y_name;
  CGFloat anchor_right = 0.0;
  NSWindow *begin_win = nil;
  NSRect begin_frame = NSZeroRect;
  BOOL begin_had_pending = NO;
  BOOL have_anchor = tray_resize_begin(btn, &anchor_right, &begin_win, &begin_frame, &begin_had_pending);
  if (tray_overlay_image) {
    NSString *desc = btn.toolTip.length ? btn.toolTip : (tray_base_title.length ? tray_base_title : tray_base_a11y_desc);
    tray_overlay_image.accessibilityDescription = desc.length ? desc : nil;
    btn.image = tray_overlay_image;
    btn.title = @"";
  } else {
    tray_restore_base(btn);
  }
  tray_resize_end(btn, have_anchor, anchor_right, begin_win, begin_frame, begin_had_pending);
  if (tray_pressed_hold) {
    tray_apply_button_highlight(btn);
    tray_schedule_pressed_restore();
  }
  tray_hover_switch_button(btn);
  tray_hover_reconcile();
}

void mb_host_menu_setup(moonbit_string_t json_s) {
  [NSApplication sharedApplication];
  NSData *d = [mb_ns_from_string(json_s) dataUsingEncoding:NSUTF8StringEncoding];
  NSArray *menus = d ? [NSJSONSerialization JSONObjectWithData:d options:0 error:NULL] : nil;
  if (![menus isKindOfClass:NSArray.class]) return;
  NSArray *shape = menu_shape(menus);
  if (menu_setup_again(menus, shape)) {
    tray_read_again(menus);
    return;
  }
  made_shape = shape;
  NSMenu *bar = [NSMenu new];
  NSDictionary *mac_tray = nil;
  NSMutableArray<NSMenuItem *> *tops = [NSMutableArray array];
  NSMutableArray<NSMenu *> *submenus = [NSMutableArray array];
  NSMutableArray<NSArray<NSMenuItem *> *> *bar_items = [NSMutableArray array];
  for (NSDictionary *m in menus) {
    if (![m isKindOfClass:NSDictionary.class]) continue;
    // (the notification area's icon's, Windows'/Linux': on macOS opt-in via "macos": true)
    if ([m[@"role"] isEqual:@"tray"]) {
      if ([m[@"macos"] isEqual:@YES]) mac_tray = m;
      continue;
    }
    NSString *title = [m[@"title"] isKindOfClass:NSString.class] ? m[@"title"] : @"";
    // (`"role": "actions"`: one of the app's actions only, MBShownKeysMenu; what is enabled the app says, not AppKit)
    NSMenu *menu = [m[@"role"] isEqual:@"actions"] ? [[MBShownKeysMenu alloc] initWithTitle:title]
                                                   : [[NSMenu alloc] initWithTitle:title];
    menu.autoenablesItems = NO;
    NSMutableArray<NSMenuItem *> *made = [NSMutableArray array];
    if ([m[@"items"] isKindOfClass:NSArray.class])
      for (NSDictionary *it in m[@"items"]) {
        NSMenuItem *item = menu_item(it);
        [menu addItem:item];
        [made addObject:item];
      }
    NSMenuItem *top = [[NSMenuItem alloc] initWithTitle:title action:nil keyEquivalent:@""];
    top.submenu = menu;
    [bar addItem:top];
    [tops addObject:top];
    [submenus addObject:menu];
    [bar_items addObject:made];
    // the window menu: the system's list of windows in it
    if ([m[@"role"] isEqual:@"window"]) NSApp.windowsMenu = menu;
  }
  NSApp.mainMenu = bar;
  made_bar = bar;
  made_bar_tops = tops;
  made_bar_menus = submenus;
  made_bar_items = bar_items;
  made_tray_menu = nil;
  made_tray_items = nil;

  if (mac_tray) {
    if (!tray_item) {
      tray_resize_clear();
      tray_item = [NSStatusBar.systemStatusBar statusItemWithLength:NSVariableStatusItemLength];
    }
    NSStatusBarButton *btn = tray_item.button;
    // (the icon: "icon_png" decoded here; else "icon_path", the image read before for it, or read now, shown as it
    // comes, with "symbol" / "title" / the app's icon till then and where it gives none)
    uint64_t gen = ++tray_gen;
    NSImage *custom = tray_png_image(mac_tray);
    id path = mac_tray[@"icon_path"];
    if (!custom && [path isKindOfClass:NSString.class] && [path length]) {
      if ([path isEqualToString:tray_path_read ?: @""]) custom = tray_path_image;
      tray_read_path(mac_tray, path, gen);
    }
    BOOL want_hover_event = [mac_tray[@"hover"] isKindOfClass:NSString.class] &&
                            [mac_tray[@"hover"] isEqualToString:@"event"];
    if (!want_hover_event) tray_hover_clear();
    tray_set_button(mac_tray, custom);
    if (want_hover_event) tray_hover_install(btn);
    NSString *m_title = [mac_tray[@"title"] isKindOfClass:NSString.class] ? mac_tray[@"title"] : @"";
    NSMenu *tmenu = [[NSMenu alloc] initWithTitle:m_title];
    tmenu.autoenablesItems = NO;
    NSMutableArray<NSMenuItem *> *titems = [NSMutableArray array];
    if ([mac_tray[@"items"] isKindOfClass:NSArray.class]) {
      for (NSDictionary *it in mac_tray[@"items"]) {
        NSMenuItem *item = menu_item(it);
        [tmenu addItem:item];
        [titems addObject:item];
      }
    }
    BOOL want_left_event = [mac_tray[@"left"] isKindOfClass:NSString.class] && [mac_tray[@"left"] isEqualToString:@"event"];
    tray_left_event = want_left_event;
    tray_right_event = want_left_event && [mac_tray[@"right"] isKindOfClass:NSString.class] &&
                       [mac_tray[@"right"] isEqualToString:@"event"];
    if (want_left_event) {
      if (!app_delegate) app_delegate = [MBAppDelegate new];
      tray_item.menu = nil;
      if (btn) {
        btn.target = app_delegate;
        btn.action = @selector(trayClicked:);
        // AppKit may consume the release while tracking the status item.
        [btn sendActionOn:NSEventMaskLeftMouseDown | NSEventMaskRightMouseDown];
      }
    } else {
      if (btn) {
        btn.target = nil;
        btn.action = NULL;
      }
      tray_item.menu = tmenu;
    }
    if (btn) {
      if (tray_pressed_hold) {
        if (tray_button_needs_highlight(btn)) {
          tray_apply_button_highlight(btn);
          tray_schedule_pressed_restore();
        }
      } else if (!want_left_event) {
        tray_clear_button_highlight(btn);
      }
    }
    made_tray_menu = tmenu;
    made_tray_items = titems;
    // (a tray icon given while the first window is already out of sight, started hidden: to it now)
    if (window_hidden) mac_tray_demote();
  } else if (tray_item) {
    tray_hover_clear();
    tray_pressed_hold = NO;
    tray_remove_pressed_monitor();
    tray_overlay_image = nil;
    tray_explicit_length = 0;
    tray_left_event = NO;
    tray_right_event = NO;
    [NSStatusBar.systemStatusBar removeStatusItem:tray_item];
    tray_item = nil;
    tray_resize_clear();
    // (no tray icon to bring the window back by: the app back in the Dock, whose icon does)
    mac_tray_promote();
    tray_base_image = nil;
    tray_base_title = nil;
    tray_base_a11y_desc = nil;
    tray_gen++;
    tray_path_read = nil;
    tray_path_image = nil;
    tray_path_bytes = nil;
    tray_top_line = nil;
    tray_bottom_line = nil;
  }
}

// ---- Login auto-launch (@hostapi.auto_launch / set_auto_launch) ----
// Dynamically loads ServiceManagement.framework so apps require zero extra -framework link flags.
static id sm_main_app_service(void) {
#ifdef MB_TEST_AUTO_LAUNCH
  if (test_auto_launch_service) return test_auto_launch_service;
#endif
  if (!in_bundle()) return nil;
  static dispatch_once_t once;
  dispatch_once(&once, ^{
    dlopen("/System/Library/Frameworks/ServiceManagement.framework/ServiceManagement", RTLD_LAZY);
  });
  Class cls = NSClassFromString(@"SMAppService");
  if (!cls) return nil;
  SEL sel = sel_registerName("mainAppService");
  if (![cls respondsToSelector:sel]) return nil;
  return ((id (*)(id, SEL))objc_msgSend)(cls, sel);
}

// Only read() runs off the main queue. Invalidation during a read discards
// that result and coalesces further invalidations into one fresh read.
typedef enum { ProbeIdle, ProbeReading, ProbeAgain } MacProbeState;

static BOOL mac_probe_due(BOOL known, double ts) {
  return !known || ts == 0 || mb_now_ms() - ts >= 2000.0;
}

static void mac_probe_async(MacProbeState *state, int32_t (^read)(void), void (^publish)(int32_t)) {
  if (*state != ProbeIdle) return;
  *state = ProbeReading;
  dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
    @autoreleasepool {
      int32_t value = read();
      dispatch_async(dispatch_get_main_queue(), ^{
        BOOL again = *state == ProbeAgain;
        *state = ProbeIdle;
        if (again) mac_probe_async(state, read, publish);
        else publish(value);
      });
    }
  });
}

static void mac_probe_invalidate(MacProbeState *state, double *ts) {
  *ts = 0;
  if (*state != ProbeIdle) *state = ProbeAgain;
}

static BOOL mac_auto_launch_known;
static int32_t mac_auto_launch_val;
static double mac_auto_launch_ts;
static MacProbeState mac_auto_launch_inflight;

static NSInteger mac_auto_launch_status(id svc) {
  return ((NSInteger (*)(id, SEL))objc_msgSend)(svc, sel_registerName("status"));
}

static void mac_auto_launch_refresh_async(void) {
  mac_probe_async(&mac_auto_launch_inflight, ^int32_t{
    id svc = sm_main_app_service();
    return svc && mac_auto_launch_status(svc) == 1;
  }, ^(int32_t value) {
    BOOL changed = mac_auto_launch_val != value;
    mac_auto_launch_val = value;
    mac_auto_launch_known = YES;
    mac_auto_launch_ts = mb_now_ms();
    if (changed) mb_host_request_frame();
  });
}

int32_t mb_host_auto_launch(void) {
  if (mac_probe_due(mac_auto_launch_known, mac_auto_launch_ts)) mac_auto_launch_refresh_async();
  return mac_auto_launch_val;
}

int32_t mb_host_set_auto_launch(int32_t enabled) {
  @autoreleasepool {
    id svc = sm_main_app_service();
    if (!svc) return 0;
    NSInteger st = mac_auto_launch_status(svc);
    // Drop any pre-write snapshot. ProbeAgain reads fresh status after this main queue turn.
    mac_probe_invalidate(&mac_auto_launch_inflight, &mac_auto_launch_ts);

    // Enabled (1), NotRegistered (0) and NotFound (3) need no matching write.
    // RequiresApproval (2) is off, but still needs unregister on explicit disable.
    BOOL settled = enabled ? st == 1 : (st == 0 || st == 3);
    NSError *err = nil;
    BOOL ok = YES;
    if (!settled) {
      SEL sel = enabled ? sel_registerName("registerAndReturnError:") : sel_registerName("unregisterAndReturnError:");
      ok = ((BOOL (*)(id, SEL, NSError *__autoreleasing *))objc_msgSend)(svc, sel, &err);
      st = mac_auto_launch_status(svc);
    }
    mac_auto_launch_val = st == 1;
    mac_auto_launch_known = YES;
    mac_auto_launch_ts = mb_now_ms();
    // Judge both directions by the status read back: a refused write the system settled anyway is done.
    BOOL failed = enabled ? st != 1 : (st != 0 && st != 3);
    if (failed) {
      fprintf(stderr, "invar: auto_launch %s failed (ok=%d status=%ld err=%s)\n",
              enabled ? "register" : "unregister", (int)ok, (long)st,
              err.localizedDescription.UTF8String ?: "none");
      return 0;
    }
    return 1;
  }
}

// ---- Global hotkeys (@hostapi.hotkey_set / hotkey_clear) ----
// Dynamically loads Carbon.framework for RegisterEventHotKey with zero extra -framework link flags.
typedef void *mb_EventTargetRef;
typedef void *mb_EventHandlerCallRef;
typedef void *mb_EventRef;
typedef void *mb_EventHandlerRef;
typedef void *mb_EventHotKeyRef;
typedef struct {
  uint32_t eventClass;
  uint32_t eventKind;
} mb_EventTypeSpec;
typedef struct {
  uint32_t signature;
  uint32_t id;
} mb_EventHotKeyID;
typedef int32_t (*mb_EventHandlerProcPtr)(mb_EventHandlerCallRef, mb_EventRef, void *);

static mb_EventTargetRef (*carbon_GetApplicationEventTarget)(void);
static int32_t (*carbon_InstallEventHandler)(mb_EventTargetRef, mb_EventHandlerProcPtr, uint32_t,
                                             const mb_EventTypeSpec *, void *, mb_EventHandlerRef *);
static int32_t (*carbon_RegisterEventHotKey)(uint32_t, uint32_t, mb_EventHotKeyID, mb_EventTargetRef, uint32_t,
                                             mb_EventHotKeyRef *);
static int32_t (*carbon_UnregisterEventHotKey)(mb_EventHotKeyRef);
static int32_t (*carbon_GetEventParameter)(mb_EventRef, uint32_t, uint32_t, uint32_t *, uint32_t, uint32_t *, void *);

#define MB_HOTKEY_MAX 64
typedef struct {
  int used;
  int is_double_tap;
  int vk;
  uint32_t mods;
  uint32_t num_id;
  uint32_t dt_mask;
  mb_dt_state dt;
  char *id;
  mb_EventHotKeyRef ref;
} mb_mac_hotkey;

static mb_mac_hotkey mac_hotkeys[MB_HOTKEY_MAX];
static uint32_t mac_hotkey_next_id = 1;
static mb_EventHandlerRef mac_hotkey_handler;
static int carbon_ready;
static CFMachPortRef mac_dt_tap;
static CFRunLoopSourceRef mac_dt_tap_src;

static void mac_hotkey_post_id(const char *id_c) {
  if (!id_c || !*id_c) return;
  @autoreleasepool {
    NSString *ns_id = [NSString stringWithUTF8String:id_c];
    if (ns_id) {
      NSData *d = [NSJSONSerialization dataWithJSONObject:@{@"id" : ns_id} options:0 error:NULL];
      if (d) mb_post("invar.hotkey", (const char *)d.bytes, d.length, NULL, 0);
    }
  }
}

static void mac_dt_cancel_all(void) {
  for (int i = 0; i < MB_HOTKEY_MAX; i++) {
    if (mac_hotkeys[i].used && mac_hotkeys[i].is_double_tap) {
      mb_dt_cancel(&mac_hotkeys[i].dt);
    }
  }
}

static void mac_dt_process_mods(uint32_t mods, uint64_t now_ms) {
  for (int i = 0; i < MB_HOTKEY_MAX; i++) {
    if (mac_hotkeys[i].used && mac_hotkeys[i].is_double_tap) {
      if (mb_dt_on_mods(&mac_hotkeys[i].dt, mac_hotkeys[i].dt_mask, mods, now_ms)) {
        mac_hotkey_post_id(mac_hotkeys[i].id);
      }
    }
  }
}

static uint32_t mac_dt_mods_from_flags(CGEventFlags flags) {
  uint32_t mods = 0;
  if (flags & kCGEventFlagMaskCommand) mods |= MB_DT_META;
  if (flags & kCGEventFlagMaskControl) mods |= MB_DT_CTRL;
  if (flags & kCGEventFlagMaskAlternate) mods |= MB_DT_ALT;
  if (flags & kCGEventFlagMaskShift) mods |= MB_DT_SHIFT;
  return mods;
}

static int mac_dt_secure_input_active(void) {
  static Boolean (*fn_secure)(void);
  static int looked;
  if (!looked) {
    looked = 1;
    void *lib = dlopen("/System/Library/Frameworks/Carbon.framework/Carbon", RTLD_LAZY);
    if (lib) fn_secure = (Boolean (*)(void))dlsym(lib, "IsSecureEventInputEnabled");
  }
  return (fn_secure && fn_secure()) ? 1 : 0;
}

static CGEventRef mac_dt_tap_cb(CGEventTapProxy proxy, CGEventType type, CGEventRef event, void *user) {
  (void)proxy;
  (void)user;
  if (type == kCGEventTapDisabledByTimeout || type == kCGEventTapDisabledByUserInput) {
    mac_dt_cancel_all();
    if (mac_dt_tap) CGEventTapEnable(mac_dt_tap, true);
    return event;
  }
  // When Secure Event Input is enabled (e.g. password fields), keyDown events are suppressed from listen-only
  // taps while flagsChanged may still arrive — cancel and skip so repeated Cmd+V in password boxes never misfires.
  if (mac_dt_secure_input_active()) {
    mac_dt_cancel_all();
    return event;
  }
  if (type == kCGEventFlagsChanged) {
    int64_t kc = CGEventGetIntegerValueField(event, kCGKeyboardEventKeycode);
    // CapsLock (57) or Fn/Globe (63) cancels any pending tap sequence without breaking steady CapsLock state.
    if (kc == 57 || kc == 63) {
      mac_dt_cancel_all();
      return event;
    }
    uint32_t mods = mac_dt_mods_from_flags(CGEventGetFlags(event));
    // Use the OS event timestamp (ns -> ms) rather than callback wall time so queued events after a main-thread
    // stall cannot compress two slow taps into a false double-tap.
    uint64_t ts_ns = (uint64_t)CGEventGetTimestamp(event);
    uint64_t now_ms = ts_ns ? (ts_ns / 1000000ULL) : (uint64_t)(CACurrentMediaTime() * 1000.0);
    mac_dt_process_mods(mods, now_ms);
    return event;
  }
  if (type == kCGEventKeyDown || type == kCGEventLeftMouseDown || type == kCGEventRightMouseDown ||
      type == kCGEventOtherMouseDown || type == kCGEventScrollWheel) {
    mac_dt_cancel_all();
  }
  return event;
}

static BOOL mac_dt_perm_known, mac_dt_perm_val;
static double mac_dt_perm_ts;
static MacProbeState mac_dt_perm_inflight;
static int mac_dt_tap_ensure(void);

static void mac_dt_perm_refresh_async(void) {
  if (mac_scripted_input()) return;
  mac_probe_async(&mac_dt_perm_inflight, ^int32_t{
    return AXIsProcessTrusted() || CGPreflightListenEventAccess();
  }, ^(int32_t granted) {
    mac_dt_perm_known = YES;
    mac_dt_perm_val = granted;
    mac_dt_perm_ts = mb_now_ms();
    if (!granted || mac_dt_tap) return;
    // A registration may have been cleared or replaced while permission was unknown.
    for (int i = 0; i < MB_HOTKEY_MAX; i++) {
      mb_mac_hotkey *hk = &mac_hotkeys[i];
      if (!hk->used || !hk->dt_mask) continue;
      if (!mac_dt_tap_ensure()) break;
      if (hk->ref) carbon_UnregisterEventHotKey(hk->ref);
      hk->ref = NULL;
      hk->is_double_tap = 1;
      mb_dt_reset(&hk->dt);
      hk->dt.prev_mods = mac_dt_mods_from_flags(CGEventSourceFlagsState(kCGEventSourceStateCombinedSessionState));
    }
  });
}

static int mac_dt_has_permission(void) {
  if (mac_scripted_input()) return 0;
  if (mac_probe_due(mac_dt_perm_known, mac_dt_perm_ts)) mac_dt_perm_refresh_async();
  return mac_dt_perm_known && mac_dt_perm_val;
}

static int mac_dt_tap_ensure(void) {
  if (!mac_dt_has_permission()) return 0;
  if (mac_dt_tap) return 1;
  CGEventMask mask = CGEventMaskBit(kCGEventFlagsChanged) | CGEventMaskBit(kCGEventKeyDown) |
                     CGEventMaskBit(kCGEventLeftMouseDown) | CGEventMaskBit(kCGEventRightMouseDown) |
                     CGEventMaskBit(kCGEventOtherMouseDown) | CGEventMaskBit(kCGEventScrollWheel);
  CFMachPortRef tap = CGEventTapCreate(kCGSessionEventTap, kCGHeadInsertEventTap, kCGEventTapOptionListenOnly, mask,
                                       mac_dt_tap_cb, NULL);
  if (!tap) return 0;
  CFRunLoopSourceRef src = CFMachPortCreateRunLoopSource(kCFAllocatorDefault, tap, 0);
  if (!src) {
    CFRelease(tap);
    return 0;
  }
  CFRunLoopAddSource(CFRunLoopGetMain(), src, kCFRunLoopCommonModes);
  CGEventTapEnable(tap, true);
  mac_dt_tap = tap;
  mac_dt_tap_src = src;
  return 1;
}

static void mac_dt_tap_maybe_stop(void) {
  if (!mac_dt_tap) return;
  for (int i = 0; i < MB_HOTKEY_MAX; i++) {
    if (mac_hotkeys[i].used && mac_hotkeys[i].is_double_tap) return;
  }
  CGEventTapEnable(mac_dt_tap, false);
  if (mac_dt_tap_src) {
    CFRunLoopRemoveSource(CFRunLoopGetMain(), mac_dt_tap_src, kCFRunLoopCommonModes);
    CFRelease(mac_dt_tap_src);
    mac_dt_tap_src = NULL;
  }
  CFMachPortInvalidate(mac_dt_tap);
  CFRelease(mac_dt_tap);
  mac_dt_tap = NULL;
}

static int32_t mac_hotkey_event(mb_EventHandlerCallRef call, mb_EventRef event, void *user) {
  (void)call;
  (void)user;
  mb_EventHotKeyID hkid = {0, 0};
  // kEventParamDirectObject = '----', typeEventHotKeyID = 'hkid'
  if (carbon_GetEventParameter(event, 0x2D2D2D2Du, 0x686B6964u, NULL, (uint32_t)sizeof(hkid), NULL, &hkid) != 0) {
    return -9874;  // eventNotHandledErr
  }
  if (hkid.signature != 0x4D42484Bu) return -9874;  // 'MBHK'
  for (int i = 0; i < MB_HOTKEY_MAX; i++) {
    if (mac_hotkeys[i].used && !mac_hotkeys[i].is_double_tap && mac_hotkeys[i].num_id == hkid.id && mac_hotkeys[i].id) {
      mac_hotkey_post_id(mac_hotkeys[i].id);
      return 0;
    }
  }
  return -9874;
}

static int carbon_ensure(void) {
  if (carbon_ready) return carbon_ready > 0;
  void *lib = dlopen("/System/Library/Frameworks/Carbon.framework/Carbon", RTLD_LAZY);
  if (!lib) {
    carbon_ready = -1;
    return 0;
  }
  carbon_GetApplicationEventTarget = dlsym(lib, "GetApplicationEventTarget");
  carbon_InstallEventHandler = dlsym(lib, "InstallEventHandler");
  carbon_RegisterEventHotKey = dlsym(lib, "RegisterEventHotKey");
  carbon_UnregisterEventHotKey = dlsym(lib, "UnregisterEventHotKey");
  carbon_GetEventParameter = dlsym(lib, "GetEventParameter");
  if (!carbon_GetApplicationEventTarget || !carbon_InstallEventHandler || !carbon_RegisterEventHotKey ||
      !carbon_UnregisterEventHotKey || !carbon_GetEventParameter) {
    carbon_ready = -1;
    return 0;
  }
  // kEventClassKeyboard = 'keyb' (0x6B657962), kEventHotKeyPressed = 5
  mb_EventTypeSpec spec = {0x6B657962u, 5u};
  if (carbon_InstallEventHandler(carbon_GetApplicationEventTarget(), mac_hotkey_event, 1, &spec, NULL,
                                 &mac_hotkey_handler) != 0) {
    carbon_ready = -1;
    return 0;
  }
  carbon_ready = 1;
  return 1;
}

int32_t mb_host_hotkey_set(moonbit_string_t id_s, moonbit_string_t accel_s) {
  @autoreleasepool {
    NSString *ns_id = mb_ns_from_string(id_s);
    NSString *ns_accel = mb_ns_from_string(accel_s);
    if (!ns_id.length || !ns_accel.length) return 0;
    const char *id_c = ns_id.UTF8String;
    const char *accel_c = ns_accel.UTF8String;
    if (!id_c || !accel_c) return 0;
    mb_hotkey_spec spec;
    if (!mb_hotkey_parse(accel_c, 1, &spec)) return 0;

    // Locate existing slot with the same id or a free slot before mutating any live registration.
    int existing = -1, free_slot = -1;
    for (int i = 0; i < MB_HOTKEY_MAX; i++) {
      if (mac_hotkeys[i].used && mac_hotkeys[i].id && strcmp(mac_hotkeys[i].id, id_c) == 0) {
        existing = i;
        break;
      }
      if (!mac_hotkeys[i].used && free_slot < 0) free_slot = i;
    }
    int slot = existing >= 0 ? existing : free_slot;
    if (slot < 0) return 0;

    if (spec.key == MB_HK_KEY_DOUBLE_TAP) {
      uint32_t dt_mask = mb_hotkey_double_tap_mask(spec.mods);
      if (!dt_mask || mac_scripted_input()) return 0;
      if (!mac_dt_perm_known) {
        mac_dt_perm_refresh_async();
        // Keep a live Carbon binding until its replacement actually attaches.
        if (existing >= 0) {
          mac_hotkeys[slot].dt_mask = dt_mask;
          return 1;
        }
      } else if (!mac_dt_tap_ensure()) return 0;
      char *dup = strdup(id_c);
      if (!dup) return 0;
      if (existing >= 0) {
        if (mac_hotkeys[slot].ref && carbon_UnregisterEventHotKey) carbon_UnregisterEventHotKey(mac_hotkeys[slot].ref);
        free(mac_hotkeys[slot].id);
        memset(&mac_hotkeys[slot], 0, sizeof mac_hotkeys[slot]);
      }
      mac_hotkeys[slot].used = 1;
      mac_hotkeys[slot].is_double_tap = 1;
      mac_hotkeys[slot].dt_mask = dt_mask;
      mb_dt_reset(&mac_hotkeys[slot].dt);
      if (mac_dt_tap) mac_hotkeys[slot].dt.prev_mods =
          mac_dt_mods_from_flags(CGEventSourceFlagsState(kCGEventSourceStateCombinedSessionState));
      mac_hotkeys[slot].id = dup;
      return 1;
    }

    int vk = mb_hotkey_mac_keycode(spec.key);
    uint32_t mods = mb_hotkey_mac_mods(spec.mods);
    if (vk < 0 || mods == 0) return 0;
    if (!carbon_ensure()) return 0;
    // Register replacement before tearing down a distinct prior binding so failure leaves the old hotkey intact;
    // only an identical chord is already registered and requires no OS re-registration.
    if (existing >= 0 && !mac_hotkeys[slot].is_double_tap && mac_hotkeys[slot].ref &&
        mac_hotkeys[slot].vk == vk && mac_hotkeys[slot].mods == mods) {
      mac_hotkeys[slot].dt_mask = 0;
      return 1;
    }
    uint32_t num_id = mac_hotkey_next_id++;
    mb_EventHotKeyID hkid = {0x4D42484Bu, num_id};  // 'MBHK'
    mb_EventHotKeyRef ref = NULL;
    if (carbon_RegisterEventHotKey((uint32_t)vk, mods, hkid, carbon_GetApplicationEventTarget(), 0, &ref) != 0 ||
        !ref) {
      return 0;
    }
    char *dup = strdup(id_c);
    if (!dup) {
      carbon_UnregisterEventHotKey(ref);
      return 0;
    }
    int was_dt = (existing >= 0 && mac_hotkeys[slot].is_double_tap);
    if (existing >= 0) {
      if (mac_hotkeys[slot].ref && carbon_UnregisterEventHotKey) carbon_UnregisterEventHotKey(mac_hotkeys[slot].ref);
      free(mac_hotkeys[slot].id);
      memset(&mac_hotkeys[slot], 0, sizeof mac_hotkeys[slot]);
    }
    mac_hotkeys[slot].used = 1;
    mac_hotkeys[slot].vk = vk;
    mac_hotkeys[slot].mods = mods;
    mac_hotkeys[slot].num_id = num_id;
    mac_hotkeys[slot].id = dup;
    mac_hotkeys[slot].ref = ref;
    if (was_dt) mac_dt_tap_maybe_stop();
    return 1;
  }
}

void mb_host_hotkey_clear(moonbit_string_t id_s) {
  @autoreleasepool {
    NSString *ns_id = mb_ns_from_string(id_s);
    const char *id_c = ns_id.UTF8String;
    if (!id_c || !*id_c) return;
    int was_dt = 0;
    for (int i = 0; i < MB_HOTKEY_MAX; i++) {
      if (mac_hotkeys[i].used && mac_hotkeys[i].id && strcmp(mac_hotkeys[i].id, id_c) == 0) {
        was_dt = mac_hotkeys[i].is_double_tap;
        if (mac_hotkeys[i].ref && carbon_UnregisterEventHotKey) carbon_UnregisterEventHotKey(mac_hotkeys[i].ref);
        free(mac_hotkeys[i].id);
        memset(&mac_hotkeys[i], 0, sizeof mac_hotkeys[i]);
        break;
      }
    }
    if (was_dt) mac_dt_tap_maybe_stop();
  }
}

void mb_embed_set_unhandled_key(mb_unhandled_key_fn fn) {
  embed_unhandled_key_cb = fn;
  embed_unhandled_key_handler_cb = NULL;
  embed_unhandled_key_handler_ctx = NULL;
}

MB_EMBED_RECEIPT_API void mb_embed_set_unhandled_key_handler(mb_unhandled_key_handler_fn fn, void *context) {
  embed_unhandled_key_cb = NULL;
  embed_unhandled_key_handler_cb = fn;
  embed_unhandled_key_handler_ctx = fn ? context : NULL;
}

// The host's receipts of an embedded view's next frame presented (mac_embed.h mb_embed_request_presented): asked by ticket,
// snapshot as a frame begins (drawFrameHere), carried by the frame presented to the presenting queue (apple_render.m
// mb_render_present_receipt: never handed on to the frame that takes its place before it is drawn), said back on the
// main queue once it had a drawable, was not degraded and its commands completed, its window still in its slot (forget
// epoch), then found still asked in the slot there (the slot object: one made again in the wid has none), and told
// outside the app's frame, cleared before it is told.
static mb_embed_presented_fn presented_fn;
static uint64_t presented_seq;
static BOOL presented_queued;

MB_EMBED_RECEIPT_API void mb_embed_set_presented_callback(mb_embed_presented_fn fn) { presented_fn = fn; }

MB_EMBED_RECEIPT_API uint64_t mb_embed_request_presented(int32_t wid) {
  if (!embed_mode || wid <= 0 || wid >= MB_WINS || !win_slots) return 0;
  MBWinSlot *slot = win_slot_of(wid);
  if (!slot || !slot.embedded || !slot.view) return 0;
  uint64_t t = mb_receipt_ask(&slot->receipt, &presented_seq);
  // (a frame for it, presented even if nothing changed; nothing more asked if it is not presented)
  [slot.view requestFrame];
  return t;
}

MB_EMBED_RECEIPT_API void mb_embed_cancel_presented(int32_t wid, uint64_t ticket) {
  if (wid <= 0 || wid >= MB_WINS || !win_slots) return;
  MBWinSlot *slot = win_slot_of(wid);
  if (slot) mb_receipt_cancel(&slot->receipt, ticket);
}

MB_EMBED_RECEIPT_API int32_t mb_embed_present_now_ex(int32_t wid, uint32_t flags) {
  if (!embed_mode || wid <= 0 || wid >= MB_WINS || !win_slots || in_app_frame || present_now_depth > 0 || settle ||
      record_dir || displays_off()) {
    return 0;
  }
  MBWinSlot *slot = win_slot_of(wid);
  MBView *v = slot ? slot.view : nil;
  if (!slot || !slot.embedded || !v || !v.window || v.window.isMiniaturized) return 0;
  present_now_depth++;
  // (sized to its superview first where asked (embed_flags.h), hidden or not: the view follows the box (autoresizing),
  // its frame below drawn at that size; the frame change's own draw (drawWithWindow) not done in an ordered-out window)
  NSView *box = slot.box;
  NSView *sup = box.superview;
  if (sup && mb_embed_present_syncs_parent(flags, sup.bounds.size.width, sup.bounds.size.height) &&
      !NSEqualRects(box.frame, sup.bounds)) {
    box.frame = sup.bounds;
  }
  if (win_slot_of(wid) != slot || v.bounds.size.width <= 0 || v.bounds.size.height <= 0) {
    present_now_depth--;
    return 0;
  }
  slot.presentNow = YES;
  slot.presentNowOk = NO;
  slot.presentNowEntry = YES;
  [v drawFrame];
  slot.presentNowEntry = NO;
  present_now_depth--;
  BOOL ok = NO;
  if (win_slot_of(wid) == slot) {
    ok = slot.presentNowOk;
    slot.presentNow = NO;
    slot.presentNowOk = NO;
  } else {
    slot.presentNow = NO;
    slot.presentNowOk = NO;
  }
  if (ok) [CATransaction flush];
  return ok ? 1 : 0;
}

// (mac_embed.h: mb_embed_present_now_ex with no flags)
MB_EMBED_RECEIPT_API int32_t mb_embed_present_now(int32_t wid) { return mb_embed_present_now_ex(wid, 0); }

// (mac_embed.h mb_embed_clear_visual: the canvas's layer hidden at once, shown again by the next frame presented; what
// drawing this surface alone holds given back with it (trim_render_window: its canvas, its drawable shrunk to a pixel,
// its own adaptive textures; the glass windows share kept for those still shown), the next frame drawn whole at the
// surface's size again (mb_render_set_size) while the layer is still hidden, so nothing small or stale is ever seen).
// No [CATransaction flush] here: a host clears its surface as it tears its views and window down, and a flush there
// lays out, displays and commits that whole half-torn window tree at once (a crash); the changes go with the run
// loop's own commit, the old layer's references dropped here.
MB_EMBED_RECEIPT_API int32_t mb_embed_clear_visual(int32_t wid) {
  if (!embed_mode || wid <= 0 || wid >= MB_WINS || !win_slots || in_app_frame || present_now_depth > 0) return 0;
  MBWinSlot *slot = win_slot_of(wid);
  MBView *v = slot ? slot.view : nil;
  if (!slot || !slot.embedded || !v || !v.layer) return 0;
  mb_spin_drop(wid);
  [CATransaction begin];
  [CATransaction setDisableActions:YES];
  v.layer.hidden = YES;
  mac_backdrop_rect_clear_slot(slot);
  [CATransaction commit];
  BOOL swap_layer = [v.layer isKindOfClass:[CAMetalLayer class]] &&
                    !CGSizeEqualToSize(((CAMetalLayer *)v.layer).drawableSize, CGSizeMake(1, 1));
  slot.visualCleared = YES;
  trim_render_window(wid);
  if (swap_layer) {
    // Core Animation keeps the last presented CAMetalLayer front IOSurface even after hidden=YES
    // and drawableSize=(1,1); replacing the backing CAMetalLayer after trim releases our reference here.
    @autoreleasepool {
      CAMetalLayer *old = (CAMetalLayer *)v.layer;
      BOOL was_opaque = old.opaque;
      CGFloat scale = old.contentsScale;
      CGFloat corner_radius = old.cornerRadius;
      CALayerCornerCurve corner_curve = old.cornerCurve;
      BOOL masks = old.masksToBounds;
      CAMetalLayer *fresh = [CAMetalLayer layer];
      fresh.frame = old.frame;
      fresh.bounds = old.bounds;
      fresh.contentsScale = scale > 0 ? scale : 1.0;
      fresh.autoresizingMask = kCALayerWidthSizable | kCALayerHeightSizable;
      int back = win_active;
      mb_render_use(wid);
      mb_render_init(fresh);
      fresh.drawableSize = CGSizeMake(1, 1);
      mb_render_use(back);
      [CATransaction begin];
      [CATransaction setDisableActions:YES];
      v.layer = fresh;
      fresh.opaque = was_opaque;
      fresh.cornerRadius = corner_radius;
      fresh.cornerCurve = corner_curve;
      fresh.masksToBounds = masks;
      fresh.hidden = YES;
      [CATransaction commit];
    }
  }
  return 1;
}

// (mac_embed.h mb_embed_set_bounds: the box placed, shown or not as it was; the view follows it)
MB_EMBED_RECEIPT_API int32_t mb_embed_set_bounds(int32_t wid, int32_t x, int32_t y, int32_t w, int32_t h) {
  if (!embed_mode || wid <= 0 || wid >= MB_WINS || !win_slots || !mb_embed_bounds_ok(w, h)) return 0;
  MBWinSlot *slot = win_slot_of(wid);
  if (!slot || !slot.embedded || !slot.view || !slot.box) return 0;
  NSRect r = NSMakeRect(x, y, w, h);
  if (!NSEqualRects(slot.box.frame, r)) slot.box.frame = r;
  return 1;
}

// (mac_embed.h: Windows' root window cloak, nothing here)
MB_EMBED_RECEIPT_API int32_t mb_embed_set_root_cloaked(int32_t wid, int32_t cloaked) {
  (void)wid, (void)cloaked;
  return 0;
}

static void presented_tell(void) {
  if (in_app_frame) {
    presented_deferred = YES;
    return;
  }
  // (by wid, each looked up again: what one is told may detach or attach any)
  for (int k = 1; k < MB_WINS; k++) {
    MBWinSlot *slot = win_slot_of(k);
    uint64_t t = slot ? mb_receipt_take(&slot->receipt) : 0;
    mb_embed_presented_fn fn = presented_fn;
    if (t && fn) fn((int32_t)k, t);
  }
}

// The renderer's retry of window `wid`'s failed frame as it comes due: its own asked again, no other window's. None of a
// window closed since; one nobody sees now has its frame kept asked for till it is seen (requestFrame).
static void retry_window(int wid) {
  MBWinSlot *slot = win_slot_of(wid);
  MBView *v = slot ? slot.view : (wid == 0 && !embed_mode && the_view.wid == 0 ? the_view : nil);
  [v requestFrame];
}

static void presented_tell_soon(void) {
  if (presented_queued) return;
  presented_queued = YES;
  dispatch_async(dispatch_get_main_queue(), ^{
    presented_queued = NO;
    presented_tell();
  });
}

// (the renderer's word, on the main queue: a frame of ticket `t` presented for window `wid`)
static void embed_presented(int wid, uint64_t t) {
  if (!embed_mode || wid <= 0 || wid >= MB_WINS || !win_slots) return;
  MBWinSlot *slot = win_slot_of(wid);
  if (slot && mb_receipt_presented(&slot->receipt, t)) presented_tell();
}

// LaunchServices can start a GUI process with only 256 descriptors. Leave
// larger inherited limits alone and never pass an infinite soft limit to Darwin.
static void mac_raise_nofile_limit(void) {
  struct rlimit rl;
  if (getrlimit(RLIMIT_NOFILE, &rl) != 0 || rl.rlim_cur >= OPEN_MAX) return;
  rlim_t target = MIN(rl.rlim_max, (rlim_t)OPEN_MAX);
  int cap;
  size_t size = sizeof cap;
  if (sysctlbyname("kern.maxfilesperproc", &cap, &size, NULL, 0) == 0 && cap > 0)
    target = MIN(target, (rlim_t)cap);
  if (rl.rlim_cur >= target) return;
  rl.rlim_cur = target;
  (void)setrlimit(RLIMIT_NOFILE, &rl);
}

void mb_embed_start(mb_frame_fn frame, mb_pointer_fn pointer, mb_wheel_fn wheel, mb_key_fn key, mb_text_fn text) {
  mac_raise_nofile_limit();
  embed_mode = YES;
  window_content_zoom = 1.0;
  app_cb = (mb_callbacks){frame, pointer, wheel, key, text};
  mb_cb = (mb_callbacks){frame, win_pointer, win_wheel, win_key, win_text};
  mb_render_set_presented_hook(embed_presented);
  mb_render_set_retry_hook(retry_window);
  mac_install_key_up_monitor();
  watch_full_screen_moves();  // (an embedder's window may be on its way before any canvas is in it)
  watch_window_words();
  watch_displays();
  if (!win_slots) {
    win_slots = [NSMutableDictionary new];
    win_slots_reset_mirror();
  }
  if (!win_slot_of(0)) {
    // Virtual sentinel slot 0 (no OS NSWindow) so embedded surfaces allocate wid >= 1
    // and closing any embedded surface (including the first) never disturbs remaining ones.
    MBWinSlot *sentinel = [MBWinSlot new];
    sentinel.wid = 0;
    sentinel.embedded = YES;
    sentinel.zoom = 1.0;
    win_slot_set(0, sentinel);
  }
  win_active = 0;
}

int32_t mb_embed_attach(void *parent_nsview, int32_t clear_bg) {
  return mb_embed_attach_ex(parent_nsview, clear_bg, 0);
}

int32_t mb_embed_attach_ex(void *parent_nsview, int32_t clear_bg, int32_t flags) {
  if (!embed_mode || !win_slots) return -1;
  flags = mb_embed_flags_sanitize(flags);
  int wid = 0;
  for (int k = 1; k < MB_WINS; k++) {
    if (mb_win_slot_can_open(win_slot_of(k) != nil ? 1 : 0, win_close_pending[k])) {
      wid = k;
      break;
    }
  }
  if (wid <= 0) return -1;

  NSView *parent = parent_nsview ? (__bridge NSView *)parent_nsview : nil;
  NSRect r = parent ? parent.bounds : NSMakeRect(0, 0, 240, 600);
  if (r.size.width <= 0 || r.size.height <= 0) {
    r = NSMakeRect(0, 0, 240, 600);
  }

  MBEmbedBox *box = [[MBEmbedBox alloc] initWithFrame:r];
  box.clickThrough = mb_embed_is_click_through(1, flags) ? YES : NO;
  box.wantsLayer = YES;
  box.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
  box.postsFrameChangedNotifications = YES;
  box.layer.backgroundColor = clear_bg ? NULL : CGColorGetConstantColor(kCGColorClear);

  NSView *under = mb_views_root_of(wid, NSRectToCGRect(r));
  under.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
  [box addSubview:under];

  win_making = wid;
  MBView *v = [[MBView alloc] initWithFrame:r];
  win_making = 0;
  v.wid = wid;
  v.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
  [box addSubview:v];
  box.canvasView = v;

  MBWinSlot *slot = [MBWinSlot new];
  slot.wid = wid;
  slot.win = parent ? parent.window : nil;
  slot.box = box;
  slot.view = v;
  slot.embedded = YES;
  slot.framedSize = r.size;
  slot.embedFlags = flags;
  slot.clearWindow = clear_bg != 0;
  slot.zoom = 1.0;
  slot.observers = [NSMutableArray new];
  win_slot_set(wid, slot);

  mb_render_set_clear(wid, clear_bg ? 1 : 0);
  if (clear_bg) {
    mac_apply_clear_surface(nil, box, under, v, NO);
  }

  __weak MBView *wv = v;
  __weak MBWinSlot *wslot = slot;
  __block NSSize lastSize = box.bounds.size;
  id frameObs = [NSNotificationCenter.defaultCenter
      addObserverForName:NSViewFrameDidChangeNotification
                  object:box
                   queue:NSOperationQueue.mainQueue
              usingBlock:^(NSNotification *n) {
                (void)n;
                MBView *sv = wv;
                MBWinSlot *ss = wslot;
                if (sv && ss) {
                  NSWindow *prevWin = ss.win;
                  ss.win = sv.window;
                  NSSize curSize = sv.bounds.size;
                  BOOL sizeChanged = fabs(curSize.width - lastSize.width) > 0.5 ||
                                     fabs(curSize.height - lastSize.height) > 0.5;
                  lastSize = curSize;
                  // Pure origin translations (constant-width slide) need zero Metal redraws;
                  // live size changes on a visible window already drew synchronously in setFrameSize:.
                  if (sv.window != prevWin || (sizeChanged && (!sv.window.visible || sv.drawnWithWindowAt <= 0.0))) {
                    [sv requestFrame];
                  }
                }
              }];
  [slot.observers addObject:frameObs];

  if (parent) {
    [parent addSubview:box];
    if (v.window) {
      slot.win = v.window;
      [v requestFrame];
    }
  }
  // (its first frame, where nothing shows it: embed_away_frame, once the host's own step is done)
  away_frame_soon();
  for (NSNotificationName name in @[ NSWindowDidResignKeyNotification, NSWindowWillCloseNotification,
                                     NSWindowWillMiniaturizeNotification,
                                     NSApplicationWillResignActiveNotification, NSApplicationWillHideNotification ]) {
    id obs = [NSNotificationCenter.defaultCenter addObserverForName:name object:nil queue:nil
                                                          usingBlock:^(NSNotification *n) {
      MBView *sv = wv;
      if (sv && (n.object == sv.window || n.object == NSApp)) {
        mac_pinch_cancel_view(sv, wid);
        mac_embed_hit_clear_drag(wslot);
      }
    }];
    [slot.observers addObject:obs];
  }
  for (NSNotificationName name in @[ NSWorkspaceWillSleepNotification, NSWorkspaceScreensDidSleepNotification,
                                     NSWorkspaceActiveSpaceDidChangeNotification ]) {
    NSNotificationCenter *ws = NSWorkspace.sharedWorkspace.notificationCenter;
    id obs = [ws addObserverForName:name object:nil queue:NSOperationQueue.mainQueue usingBlock:^(NSNotification *n) {
      (void)n;
      mac_pinch_cancel_view(wv, wid);
      mac_embed_hit_clear_drag(wslot);
    }];
    [slot.observers addObject:obs];
  }
  mac_pinch_install_embed_monitor();
  mac_page_keys_sync_embed_monitor();
  mac_install_power_state_observer();
  return wid;
}

void mb_embed_set_flags(int32_t wid, int32_t flags) {
  if (!embed_mode || wid <= 0 || wid >= MB_WINS || !win_slots) return;
  MBWinSlot *slot = win_slot_of(wid);
  if (!slot || !slot.embedded || !slot.view) return;
  flags = mb_embed_flags_sanitize(flags);
  int32_t before = slot.embedFlags;
  if (flags == before) return;
  slot.embedFlags = flags;
  MBView *v = slot.view;
  if ([slot.box isKindOfClass:[MBEmbedBox class]]) {
    ((MBEmbedBox *)slot.box).clickThrough = mb_embed_is_click_through(1, flags) ? YES : NO;
  }
  // Non-activating turned on while the surface has the keys: the window takes them (as a view resigning does), so that
  // what the host gives them to next is never fought by a surface that should not hold them; the host's to give them
  // to what it wants. Off again, nothing is taken back: the next press gives the keys as before.
  NSWindow *w = v.window;
  if (w && mb_embed_should_resign_focus(before, flags) && w.firstResponder == v) [w makeFirstResponder:nil];
  // Click-through turned on under the pointer: the app told it left, as when it moves onto what is not the canvas.
  if (mb_embed_is_click_through(1, flags) && !mb_embed_is_click_through(1, before)) {
    mac_pinch_cancel_view(v, wid);
    mac_embed_hit_clear_drag(slot);
    mac_canvas_leave(v, wid, NO);
  }
}

void mb_embed_detach(int32_t wid) {
  if (!embed_mode || wid <= 0 || !win_slots) return;
  MBWinSlot *slot = win_slot_of(wid);
  if (!slot) return;
  mb_spin_drop(wid);
  for (id obs in slot.observers) {
    [NSNotificationCenter.defaultCenter removeObserver:obs];
    [NSWorkspace.sharedWorkspace.notificationCenter removeObserver:obs];
  }
  [slot.observers removeAllObjects];
  if (slot.view) {
    mac_pinch_cancel_view(slot.view, wid);
    [slot.view.link invalidate];
    slot.view.link = nil;
    slot.view.wantFrame = NO;
    slot.view.wakeFor = -1;
  }
  if (win_active == wid) win_use(0);
  slot.a11yGen = 0;
  slot.a11yNodes = nil;
  slot.a11yElements = nil;
  slot.a11ySel = -1;
  slot.a11ySelWords = nil;
  mac_backdrop_rect_reset_slot(slot);
  [slot.box removeFromSuperview];
  mb_hit_rects_free(&slot->hitRects);
  mac_embed_hit_clear_drag(slot);
  mac_stream_window_closed(wid);
  slot.hideGen++;
  win_slot_remove(wid);
  mac_page_keys_sync_embed_monitor();
  mac_hit_rects_sync_monitors();
  mac_outside_disarm(nil);
  mac_streams_refilter();
  // (its wake gone with it, as a window closed's: the run's the earliest of those left, so a frame of a window that
  // asked for none may leave it as it is: drawFrameHere)
  wake_recount();
  wake_rearm();
  if (win_active == wid) {
    win_active = 0;
    the_view = nil;
    the_box = nil;
  }
  mb_views_forget(wid);
  mb_render_forget(wid);
  // The last surface can go before its window's queued visibility notification. Start a fresh wait for
  // the resources shared by the run, even when no surface remains to report the hide.
  if (win_slots.count == 1 && win_slot_of(0).embedded) {
    reset_hidden_trim();
    maybe_trim_hidden();
  }
}

void *mb_embed_view(int32_t wid) {
  if (wid <= 0 || !win_slots) return NULL;
  MBWinSlot *slot = win_slot_of(wid);
  return slot ? (__bridge void *)slot.view : NULL;
}

void *mb_embed_container(int32_t wid) {
  if (wid <= 0 || !win_slots) return NULL;
  MBWinSlot *slot = win_slot_of(wid);
  return slot ? (__bridge void *)slot.box : NULL;
}

static void mac_refresh_active_permissions(void);

static void open_main_window(NSWindow *w, BOOL accessory) {
  if (!window_hidden && !embed_mode && !looked_at_run()) {
    main_starting = YES;
    main_presented = NO;
    if (!window_held) window_to_show = YES;
    window_held = YES;
    win_slot_of(0).activateOnReveal = !accessory;
    w.alphaValue = 0;
    w.ignoresMouseEvents = YES;
    [w orderFront:nil];
    request_held_frame(the_view);
    return;
  }
  if (window_held && !window_shown) {
    w.alphaValue = 0;
    w.ignoresMouseEvents = YES;
  }
  if (!window_hidden) {
    if (latency_run()) [w orderFrontRegardless];
    else [w makeKeyAndOrderFront:nil];
    [w makeFirstResponder:the_view];
  } else {
    window_seen = 0;
  }
  mb_views_set_window_visible(0, !window_hidden);
  if (!latency_run() && !window_hidden && !accessory) [NSApp activateIgnoringOtherApps:YES];
}

void mb_host_run(moonbit_string_t title, mb_frame_fn frame, mb_pointer_fn pointer,
                 mb_wheel_fn wheel, mb_key_fn key, mb_text_fn text) {
  mac_raise_nofile_limit();
  // (input handed to the app as the window it came to: win_pointer and the rest)
  app_cb = (mb_callbacks){frame, pointer, wheel, key, text};
  mb_cb = (mb_callbacks){frame, win_pointer, win_wheel, win_key, win_text};
  mb_render_set_retry_hook(retry_window);
  shot_path = invar_getenv("INVAR_SHOT_DIR");
  script = invar_getenv("INVAR_SCRIPT");
  mac_auto_launch_refresh_async();
  mac_dt_perm_refresh_async();
  settle = settled_run();
  record_dir = invar_getenv("INVAR_RECORD");
  if (invar_getenv("INVAR_RECORD_FROM")) record_from = atoi(invar_getenv("INVAR_RECORD_FROM"));
  if (invar_getenv("INVAR_RECORD_FRAMES")) record_frames = atoi(invar_getenv("INVAR_RECORD_FRAMES"));
  // this machine's name (INVAR_MACHINE, @ui.env): what a station added from here is called (sfbase local_machine_name)
  char machine[256];
  if (!invar_getenv("INVAR_MACHINE") && gethostname(machine, sizeof machine) == 0) setenv("INVAR_MACHINE", machine, 0);
  @autoreleasepool {
    [NSApplication sharedApplication];
    mac_install_key_up_monitor();
    // (a run measuring input to the screen, mac_latency.h: out of the way of whoever works here, its window shown
    // without the app made active, and its wakes as the app in front's: App Nap would put them off by milliseconds)
    BOOL accessory = dock_visible_pending >= 0
                         ? (dock_visible_pending == 0)
                         : [[NSBundle.mainBundle objectForInfoDictionaryKey:@"LSUIElement"] boolValue];
    // (started out of sight to a tray icon given before the run: in the tray from the start, no Dock icon shown first)
    BOOL to_tray = !accessory && !latency_run() && !embed_mode && window_hidden && hide_to_tray_enabled && tray_item;
    [NSApp setActivationPolicy:(latency_run() || accessory || to_tray) ? NSApplicationActivationPolicyAccessory
                                                                      : NSApplicationActivationPolicyRegular];
    if (to_tray) tray_demoted = YES;
    host_run_started = YES;
    looked_at_env_cached = (invar_getenv("INVAR_SCRIPT") || invar_getenv("INVAR_DRIVE") || invar_getenv("INVAR_DRIVE_B64") ||
                            invar_getenv("INVAR_BENCH") || invar_getenv("INVAR_SHOT_DIR") || invar_getenv("INVAR_WIN") ||
                            invar_getenv("INVAR_RECORD"))
                               ? 1
                               : 0;
    looked_at_env_ready = YES;
    if (latency_run())
      [NSProcessInfo.processInfo beginActivityWithOptions:NSActivityUserInitiated | NSActivityLatencyCritical
                                                   reason:@"measuring input latency"];
    // the app's life (put away as its window closes, back from the Dock) and its menu bar's items: MBAppDelegate
    if (!app_delegate) app_delegate = [MBAppDelegate new];
    NSApp.delegate = app_delegate;
    // Run startup updater recovery / deferred next-launch handoff BEFORE creating any window so a
    // handoff to the external updater helper never flashes a window and always runs under watchdog supervision.
    if (update_startup_check()) return;
    if (window_run()) {
      [NSDistributedNotificationCenter.defaultCenter addObserver:app_delegate
                                                        selector:@selector(windowFrontHeard:)
                                                            name:window_front_notice
                                                          object:@(getpid()).stringValue];
      window_ends_with_opener();
    }
    notice_start();
    // INVAR_WIN=<w>x<h>: the window's size (a phone's, for the narrow layouts)
    // (else the app's own, @hostapi.window_setup; else 900×720)
    double ww = setup_w > 0 ? setup_w : 900, wh = setup_h > 0 ? setup_h : 720;
    const char *win = invar_getenv("INVAR_WIN");
    if (win) sscanf(win, "%lfx%lf", &ww, &wh);
    NSRect r = NSMakeRect(120, 120, ww, wh);
    NSWindowStyleMask style = NSWindowStyleMaskTitled | NSWindowStyleMaskClosable |
                              NSWindowStyleMaskResizable | NSWindowStyleMaskMiniaturizable;
    if (setup_inset) style |= NSWindowStyleMaskFullSizeContentView;
    // INVAR_FRAME=none: the main window without the system's frame (no title bar, no buttons, no resize edges), the
    // app's content the whole window; a kiosk's, or a benchmark's that reads the window's pixels.
    const char *frame_kind = invar_getenv("INVAR_FRAME");
    if (frame_kind && strcmp(frame_kind, "none") == 0) style = NSWindowStyleMaskBorderless;
    // (its frame's answers before its slot is: buttons_inset_of)
    making_inset = setup_inset ? 1 : 0;
    NSWindow *w = [[MBWindow alloc] initWithContentRect:r styleMask:style backing:NSBackingStoreBuffered defer:NO];
    w.title = mb_ns_from_string(title);
    w.documentEdited = first_unsaved;
    if (setup_min_w > 0 || setup_min_h > 0) w.contentMinSize = NSMakeSize(setup_min_w, setup_min_h);
    // (on the pointer's screen: where the person is, not the main screen's, [NSWindow center])
    if (!win && setup_w > 0) mac_center_on(w, mac_place_fallback_screen());
    if (setup_inset) {
      // no title bar of the system's: the app's top row is it (the buttons in it, its drag: @hostapi.window_drag)
      w.titlebarAppearsTransparent = YES;
      w.titleVisibility = NSWindowTitleHidden;
    }
    // INVAR_SAFE: the bars' bands, only where the run is a script's (a picture to put beside a phone's)
    const char *safe = invar_getenv("INVAR_SAFE");
    if (safe && (invar_getenv("INVAR_SCRIPT") || invar_getenv("INVAR_DRIVE") || invar_getenv("INVAR_DRIVE_B64") || invar_getenv("INVAR_RECORD"))) {
      sscanf(safe, "%lf,%lf", &safe_top, &safe_bottom);
      const char *ground = invar_getenv("INVAR_GROUND");
      unsigned int gl, gd;
      if (ground && sscanf(ground, "#%6x,#%6x", &gl, &gd) == 2) {
        ground_light = gl;
        ground_of_dark = gd;
      }
    }
    // the content: the native views' view, the canvas's over it, both its size (inside the bars' bands)
    NSView *box = [[NSView alloc] initWithFrame:r];
    box.wantsLayer = YES;
    the_box = box;
    set_ground();
    // (AppKit's y up: the bottom band first)
    NSRect inside = NSMakeRect(0, safe_bottom, ww, wh - safe_top - safe_bottom);
    NSView *under = mb_views_root(NSRectToCGRect(inside));
    under.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
    [box addSubview:under];
    the_view = [[MBView alloc] initWithFrame:inside];
    the_view.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
    [box addSubview:the_view];
    w.contentView = box;
    // (the first window of the run's: win_use)
    if (!win_slots) {
      win_slots = [NSMutableDictionary new];
      win_slots_reset_mirror();
    }
    MBWinSlot *first = [MBWinSlot new];
    first.wid = 0;
    first.win = w;
    first.box = box;
    first.view = the_view;
    first.inset = setup_inset != 0;
    first.backOn = back_on_pending;
    win_slot_set(0, first);
    // An app's bundle restores its primary window across all online screens (without AppKit's setFrameAutosaveName:
    // remapping onto NSScreen.mainScreen) and protects the normal frame from zoom/full-screen/hidden overwrites.
    // Runs that stand for no one looking at them (looked_at_run), secondary app windows (INVAR_WINDOW), or
    // INVAR_FRAME=none skip persistence.
    mac_primary_prepare_startup(first, setup_min_w, setup_min_h);
    mac_sync_window_gamut_for_window(w);
    if (first_exclude_capture_said >= 0) (void)mac_apply_exclude_capture(first, first_exclude_capture_said != 0);
    first_exclude_capture_said = -1;
    if (setup_backdrop != 0) mac_apply_backdrop(0, setup_backdrop);
    making_inset = -1;
    // the wheel's upright scroll over a page that gives it to the canvas (ui's Touch: VerticalOut; a list of messages
    // with a page in it scrolls as a list), the canvas's; any other the page's. In whichever window of the run it came
    // to, that window put in place as its page is asked and its canvas given the wheel.
    static id wheel_monitor;
    if (!wheel_monitor)
      wheel_monitor = [NSEvent addLocalMonitorForEventsMatchingMask:NSEventMaskScrollWheel
                                                            handler:^NSEvent *(NSEvent *e) {
                                                              // (no page in any window: the wheel the canvas's own)
                                                              if (!mb_views_count()) return e;
                                                              int wid = win_of(e.window);
                                                              MBView *v = wid >= 0 ? win_slot_of(wid).view : nil;
                                                              if (!v) return e;
                                                              int back = win_active;
                                                              win_use(wid);
                                                              NSPoint p = [v convertPoint:e.locationInWindow fromView:nil];
                                                              const char *m = mb_views_touch_at(p.x, p.y, NULL);
                                                              BOOL canvas = m && strcmp(m, "vertical") == 0 &&
                                                                            fabs(e.scrollingDeltaY) >= fabs(e.scrollingDeltaX);
                                                              if (canvas) [v scrollWheel:e];
                                                              win_use(back);
                                                              return canvas ? nil : e;
                                                            }];
    // A native page may give its pinch to the canvas, just as for the wheel.
    static id magnify_monitor;
    if (!magnify_monitor)
      magnify_monitor = [NSEvent addLocalMonitorForEventsMatchingMask:NSEventMaskMagnify
                                                              handler:^NSEvent *(NSEvent *e) {
                                                                if (!mb_views_count()) return e;
                                                                int wid = win_of(e.window);
                                                                MBView *v = wid >= 0 ? win_slot_of(wid).view : nil;
                                                                if (!v) return e;
                                                                if (mac_pinch_route_event(v, e)) return nil;
                                                                int back = win_active;
                                                                win_use(wid);
                                                                NSPoint p = [v convertPoint:e.locationInWindow fromView:nil];
                                                                const char *m = mb_views_touch_at(p.x, p.y, NULL);
                                                                BOOL canvas = m && strcmp(m, "pinch") == 0;
                                                                if (canvas) [v magnifyWithEvent:e];
                                                                win_use(back);
                                                                return canvas ? nil : e;
                                                              }];
    // (held: out of sight till the app shows it, mb_host_window_show)
    if (dark_pending >= 0)
      w.appearance = [NSAppearance appearanceNamed:dark_pending ? NSAppearanceNameDarkAqua : NSAppearanceNameAqua];
    open_main_window(w, accessory);
    mac_primary_install_observers(first);
    // closed, the program ends (an app's bundle's window is put away instead: MBAppDelegate windowShouldClose)
    w.delegate = app_delegate;
    // (started out of sight with a tray icon given before the run: in the tray, out of the Dock)
    if (window_hidden) mac_tray_demote();
    [[NSNotificationCenter defaultCenter] addObserverForName:NSWindowWillCloseNotification
                                                      object:w
                                                       queue:nil
                                                  usingBlock:^(NSNotification *n) {
                                                    mac_pinch_cancel_view(win_slot_of(0).view ?: the_view, 0);
                                                    mac_pointer_lock_release_window(0, (NSWindow *)n.object);
                                                    mac_stream_window_closed(0);
                                                    mac_primary_flush(win_slot_of(0));
                                                    exit(0);
                                                  }];
    [[NSNotificationCenter defaultCenter] addObserverForName:NSWindowWillMiniaturizeNotification
                                                      object:w
                                                       queue:nil
                                                  usingBlock:^(NSNotification *n) {
                                                    mac_pinch_cancel_view(win_slot_of(0).view ?: the_view, 0);
                                                    mac_pointer_lock_release_window(0, (NSWindow *)n.object);
                                                  }];
    watch_sleep();
    network_start();
    for (NSNotificationName name in @[ NSWindowDidBecomeKeyNotification, NSWindowDidResignKeyNotification,
                                       NSWindowDidMiniaturizeNotification, NSWindowDidDeminiaturizeNotification,
                                       NSWindowDidChangeOcclusionStateNotification ]) {
      [[NSNotificationCenter defaultCenter] addObserverForName:name object:w queue:nil
                                                    usingBlock:^(NSNotification *n) {
                                                      mb_views_set_window_visible(0, w.isVisible && !w.isMiniaturized ? 1 : 0);
                                                      if ([n.name isEqualToString:NSWindowDidBecomeKeyNotification] ||
                                                          [n.name isEqualToString:NSWindowDidResignKeyNotification]) {
                                                        BOOL became = [n.name isEqualToString:NSWindowDidBecomeKeyNotification];
                                                        window_modifiers(0, became);
                                                        if (!became)
                                                          mac_pinch_cancel_view(win_slot_of(0).view ?: the_view, 0);
                                                      }
                                                      MBWinSlot *slot0 = win_slot_of(0);
                                                      BOOL isOcc = [name isEqualToString:NSWindowDidChangeOcclusionStateNotification];
                                                      BOOL occVisible = isOcc && (w.occlusionState & NSWindowOcclusionStateVisible) != 0;
                                                      if (slot0) {
                                                        if (isOcc) {
                                                          slot0.cachedOccVisible = occVisible ? 1 : 0;
                                                          slot0.revealing = NO;
                                                          slot0.revealUntil = 0;
                                                        } else if ([name isEqualToString:NSWindowDidMiniaturizeNotification] ||
                                                                   [name isEqualToString:NSWindowDidDeminiaturizeNotification]) {
                                                          slot0.cachedOccVisible = -1;
                                                        }
                                                      }
                                                      if ([name isEqualToString:NSWindowDidDeminiaturizeNotification])
                                                        mac_primary_sync_baseline_on_reveal(slot0);
                                                      if ([name isEqualToString:NSWindowDidBecomeKeyNotification] || occVisible)
                                                        clear_stale_sleep_if_active(w);
                                                      if ([name isEqualToString:NSWindowDidDeminiaturizeNotification] || occVisible)
                                                        [(slot0.view ?: the_view) requestFrame];
                                                      tell_state();
                                                    }];
    }
    if (win_slot_of(0)) win_slot_of(0).hasOccObserver = YES;
    [[NSNotificationCenter defaultCenter] addObserverForName:NSWindowDidChangeScreenNotification object:w queue:nil
                                                  usingBlock:^(NSNotification *n) { screen_changed(w); }];
    [[NSNotificationCenter defaultCenter] addObserverForName:NSWindowDidChangeScreenProfileNotification object:w queue:nil
                                                  usingBlock:^(NSNotification *n) {
                                                    (void)n;
                                                    invalidate_screen_max_hz_for_window(w);
                                                    mac_sync_window_gamut_for_window(w);
                                                  }];
    mac_sync_window_gamut_for_window(w);
    mac_install_screen_parameters_observer();
    mac_install_power_state_observer();
    for (NSNotificationName name in @[ NSApplicationWillResignActiveNotification, NSApplicationWillHideNotification ]) {
      [[NSNotificationCenter defaultCenter] addObserverForName:name object:nil queue:nil
                                                    usingBlock:^(NSNotification *n) {
                                                      (void)n;
                                                      mac_pinch_cancel_all();
                                                      mac_pointer_lock_release();
                                                    }];
    }
    for (NSNotificationName name in @[ NSApplicationDidBecomeActiveNotification, NSApplicationDidResignActiveNotification,
                                       NSApplicationDidHideNotification, NSApplicationDidUnhideNotification ]) {
      [[NSNotificationCenter defaultCenter] addObserverForName:name object:nil queue:nil
                                                    usingBlock:^(NSNotification *n) {
                                                      if ([name isEqualToString:NSApplicationDidHideNotification]) {
                                                        mac_invalidate_all_occ_caches();
                                                        mb_views_set_app_hidden(1);
                                                      } else if ([name isEqualToString:NSApplicationDidUnhideNotification] ||
                                                                 [name isEqualToString:NSApplicationDidBecomeActiveNotification]) {
                                                        if ([name isEqualToString:NSApplicationDidUnhideNotification])
                                                          mac_invalidate_all_occ_caches();
                                                        mb_views_set_app_hidden(0);
                                                      }
                                                      if ([name isEqualToString:NSApplicationDidBecomeActiveNotification]) {
                                                        mac_invalidate_system_settings_caches();
                                                        mac_refresh_active_permissions();
                                                        clear_stale_sleep_if_active(nil);
                                                        if (system_powering_off && (mb_now_ms() - system_powering_off_at) >= 5000.0) {
                                                          system_powering_off = NO;
                                                          system_powering_off_at = 0;
                                                        }
                                                      }
                                                      tell_state();
                                                    }];
    }
    // the system's appearance switched (light, dark, auto at dusk): a frame, which asks it again (mb_host_system_dark)
    [[NSDistributedNotificationCenter defaultCenter] addObserverForName:@"AppleInterfaceThemeChangedNotification"
                                                                 object:nil queue:[NSOperationQueue mainQueue]
                                                             usingBlock:^(NSNotification *n) {
                                                               (void)n;
                                                               atomic_store_explicit(&cached_system_dark, -1,
                                                                                     memory_order_relaxed);
                                                               mac_rounded_slots_box_ground();
                                                               mb_host_request_frame();
                                                             }];
    dispatch_async(dispatch_get_main_queue(), ^{ tell_state(); });
    [NSApp run];
    cancel_hidden_trim();
  }
}

// (settled_run, not settle: asked before the window runs too, by what the app starts first, as own_clock is)
double mb_host_now(void) { return settled_run() ? settle_clock : mb_now_ms(); }

// The time of day (host_native.pion's wall_ms): a settled run's from a fixed day (@ui.tester_wall's), on with its
// clock, so what it shows of it is the same each run.
double mb_host_wall_ms(void) {
  return settled_run() ? 1790000000000.0 + settle_clock : [[NSDate date] timeIntervalSince1970] * 1000.0;
}

// how far local time is ahead of UTC then, in minutes (@hostapi.utc_offset_min); a settled run's UTC, its day its own
int32_t mb_host_utc_offset_min(double at_ms) {
  if (settled_run()) return 0;
  return (int32_t)([[NSTimeZone localTimeZone] secondsFromGMTForDate:[NSDate dateWithTimeIntervalSince1970:at_ms / 1000.0]] / 60);
}

int32_t mb_host_set_outside(mb_outside_fn f) {
  outside_cb = f;
  return 1;
}

void mb_host_frame_awaiting(int32_t n, moonbit_string_t what) {
  awaiting = n;
  snprintf(awaited_what, sizeof awaited_what, "%s", mb_ns_from_string(what).UTF8String ?: "");
}

// What the host did for the app told as it comes (a picture decoded, a view ready or waiting on the app, an update's
// step, a pick read): the app takes it now and asks for a frame only where something is left for one, which is built
// where no window is shown (away_frame_soon), as win_app.c's told_between has it.
static void away_frame_soon(void);
void mb_host_outside(int32_t kind, int32_t id, int32_t state) {
  BOOL was = outside_frame_asked;
  BOOL telling = outside_telling;
  outside_frame_asked = NO;
  outside_telling = YES;
  if (outside_cb) outside_cb(kind, id, state);
  if (!outside_cb || (kind == MB_OUTSIDE_IMAGE && settle && awaiting > 0)) {
    mb_host_request_frame();
  }
  outside_telling = telling;
  if (outside_frame_asked) away_frame_soon();
  outside_frame_asked |= was;
}

double mb_host_event_time(void) { return event_time; }

// What a pointer's event came from (@hostapi.event_finger): not said (a Mac's pointer).
int32_t mb_host_event_finger(void) { return -1; }
int32_t mb_host_event_stylus(double *out, int32_t len) {
  (void)out;
  (void)len;
  return 0;
}

double mb_host_frame_late(void) { return frame_late; }

int32_t mb_host_platform(void) { return 0; }

// A frame asked for: of every window of the run where there are several (what changed may be any's: each draws only
// what changed of its own), else the one.
void mb_host_request_frame(void) {
  outside_frame_asked = YES;
  if (win_slots.count < 2) {
    [the_view requestFrame];
    return;
  }
  for_each_live_win_slot(^(NSNumber *k, MBWinSlot *slot) {
    (void)k;
    if (outside_telling) slot.outsideOwed = YES;
    [slot.view requestFrame];
  });
}

// (glass back in every window as the GPU is healthy again; one window's failed frame is retry_window's)
void mb_host_gpu_failed(void) {
  if ([NSThread isMainThread]) {
    mb_host_request_frame();
  } else {
    dispatch_async(dispatch_get_main_queue(), ^{
      mb_host_request_frame();
    });
  }
}

// No window of the run is on the screen (put away, minimized, covered, the app hidden): no display link ticks, so a
// frame asked from outside (what was posted, a worker's wake, a page's word) waited until a window was shown again, and
// a tray's click (`tray_activate`) never opened its panel. Built here instead, at the first window's last size and
// nothing presented (drawFrameHere, mb_host_present; the app's hostapi::frame_unpresented), as win_app.c's draw_frame
// builds one asked from outside (outside_asked): one for each telling, so what a frame asks of itself (a motion's
// frames, its timers) still waits till a window is shown.
static void embed_away_frames(void);
static void away_frame(BOOL asked) {
  if (embed_mode) {
    embed_away_frames();
    return;
  }
  if (!asked || !mb_cb.frame) return;
  MBView *v = win_slot_of(0).view ?: the_view;
  if (in_app_frame) {
    away_frame_after = YES;
    return;
  }
  if (settle || record_dir || looked_at_run() || window_seen || !v || !v.wantFrame || v.held) return;
  if (window_held && !window_shown) return;
  // (no size to build at: a window never laid out)
  if (v.bounds.size.width <= 0 || v.bounds.size.height <= 0) return;
  frame_late = 0;
  v.lastTick = -1.0;
  [v drawFrame];
}

// A frame asked from outside on the main thread, built while no window is shown (away_frame) once the main queue comes
// to it: what comes in one turn of it (a page's dozen words, a decoded picture and its reader) is taken by one frame.
static BOOL away_frame_owed;
static void away_frame_soon(void) {
  if (away_frame_owed) return;
  away_frame_owed = YES;
  dispatch_async(dispatch_get_main_queue(), ^{
    away_frame_owed = NO;
    away_frame(YES);
  });
}

// An embedded surface out of sight (its host's window not shown, or it in none), as away_frame has the first window:
// each its own, whatever the others are. Its first frame is built with nothing asked, as soon as it is attached: a host
// may keep one hidden from the start, its web page to be ready as it is shown. After it, one for what comes from
// outside for it (outsideOwed), no more often than away_frames.h has it.
static void embed_away_frame(MBWinSlot *slot) {
  MBView *v = slot.view;
  if (!slot.embedded || slot.wid <= 0 || !v || (slot.framed && !slot.outsideOwed) || slot.awayTimed) return;
  if (view_window_shown_slot(v, slot)) return;
  double now = MB_HOST_MEDIA_TIME() * 1000.0;
  if (!mb_away_frame_take(&slot->awayFrames, now)) {
    slot.awayTimed = YES;
    __weak MBWinSlot *weak = slot;
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)((slot->awayFrames.due - now) * NSEC_PER_MSEC)),
                   dispatch_get_main_queue(), ^{
                     weak.awayTimed = NO;
                     away_frame_soon();
                   });
    return;
  }
  slot.outsideOwed = NO;
  frame_late = 0;
  v.lastTick = -1.0;
  int waiting = mb_views_said_count(slot.wid);
  [v drawFrame];
  // (a frame takes so many of a page's words at most: the rest, the next's; not words nobody takes)
  int left = mb_views_said_count(slot.wid);
  if (left > 0 && left < waiting) {
    slot.outsideOwed = YES;
    away_frame_soon();
  }
}

static void embed_away_frames(void) {
  if (!mb_cb.frame || settle || record_dir || looked_at_run()) return;
  if (in_app_frame || present_now_depth > 0) {
    away_frame_after = YES;
    return;
  }
  for_each_live_win_slot(^(NSNumber *k, MBWinSlot *slot) {
    (void)k;
    embed_away_frame(slot);
  });
}

// A frame asked for by what comes from outside the app on the main thread (a native view's page said something or
// asks the site, a microphone's or MIDI's input came): as any (mb_host_request_frame), and built where no window is
// shown (away_frame_soon), not left until one is.
void mb_host_outside_frame(void) {
  BOOL telling = outside_telling;
  outside_telling = YES;
  mb_host_request_frame();
  outside_telling = telling;
  away_frame_soon();
}

// (what a view in window `wid` said: that window's alone to take, the other embedded surfaces' frames only asked)
void mb_host_outside_frame_in(int32_t wid) {
  if (!embed_mode) {
    mb_host_outside_frame();
    return;
  }
  mb_host_request_frame();
  win_slot_of(wid).outsideOwed = YES;
  away_frame_soon();
}

// A worker's wake (@hostapi.wake_now, ui's EventQueue::emit and Worker), on whatever thread: asked once till the main
// thread takes it (a burst of emits, one frame), its frame built where no window is shown, as Windows' WM_APP's.
static atomic_int wake_now_pending;
void mb_host_wake_now(void) {
  if (atomic_exchange_explicit(&wake_now_pending, 1, memory_order_acq_rel)) return;
  dispatch_async(dispatch_get_main_queue(), ^{
    atomic_store_explicit(&wake_now_pending, 0, memory_order_release);
    outside_telling = YES;
    mb_host_request_frame();
    outside_telling = NO;
    away_frame(YES);
  });
}

// A message posted from outside the frames (post.h), on whatever thread: its frame asked for on the main thread.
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
    outside_frame_asked = NO;
    outside_telling = YES;
    if (outside_cb) outside_cb(MB_OUTSIDE_POSTED, 0, 0);
    else mb_host_request_frame();
    outside_telling = NO;
    BOOL asked = outside_frame_asked;
    outside_frame_asked = NO;
    away_frame(asked);
  });
}

static void wake_view_link(MBView *v) {
  if (!v) return;
  if (!v.link && v.window && !settle) rebind_all_links();
  BOOL shown = view_window_shown(v);
  CFTimeInterval now = MB_HOST_MEDIA_TIME();
  if (shown && v.linkAskedAt > 0 && now - v.linkAskedAt > 0.25 && !in_app_frame && present_now_depth <= 0 &&
      !cur_key_down_active) {
    // (every window's wake let go of with it: each window draws its frame for it, and says its own again)
    wake_met();
    if (win_slots.count < 2) [v requestFrame];
    else
      for_each_live_win_slot(^(NSNumber *k, MBWinSlot *slot) {
        (void)k;
        [slot.view requestFrame];
      });
    return;
  }
  if (shown) {
    if (v.linkAskedAt <= 0) v.linkAskedAt = now;
  } else {
    v.linkAskedAt = 0;
  }
  apply_link_rate(v);
  v.link.paused = NO;
}

// The run's wake (wake_for): the earliest its windows' frames asked for, each window's own kept apart (MBView's
// wakeFor). It was one for the run, set back to none as each window's frame began, so that a window beside the first
// drawing after it took back the wake the first's frame had just asked for: a timer of the first's tree (at_moment)
// never came while a window beside it was open, the first drawing no frame for it.
static void wake_recount(void) {
  double at = loose_wake;
  if (win_slots.count == 0 && the_view) {
    double w = the_view.wakeFor;
    if (w >= 0 && (at < 0 || w < at)) at = w;
  }
  if (win_slot_mirror_complete()) {
    for (int k = 0; k <= win_slot_max_wid; k++) {
      MBView *v = win_slot_by_wid[k].view;
      if (!v) continue;
      double w = v.wakeFor;
      if (w >= 0 && (at < 0 || w < at)) at = w;
    }
  } else {
    for (NSNumber *k in win_slots) {
      MBView *v = win_slots[k].view;
      if (!v) continue;
      double w = v.wakeFor;
      if (w >= 0 && (at < 0 || w < at)) at = w;
    }
  }
  wake_for = at;
}

// The run's one wake timer (wake_arm), made as the first wake is armed and kept: each wake armed moves it, one let go
// of stops it (DISPATCH_TIME_FOREVER, never suspended), so a wake asked again a frame later replaces the one before
// rather than leaving a dispatch of its own behind to come for nothing.
static dispatch_source_t wake_timer = NULL;

static void wake_disarm(void) {
  wake_armed_for = -1;
  wake_armed_late = 0;
  wake_backstop_at = -1;
  if (wake_timer) dispatch_source_set_timer(wake_timer, DISPATCH_TIME_FOREVER, DISPATCH_TIME_FOREVER, 0);
}

// The run's wake met (or let go of, the display asleep): every window's let go of with it, each window's frame, which
// it asks for, saying its own again.
static void wake_met_at(double now_ms) {
  // (a wake no window's frame says again (loose_wake) kept where it is still to come, later than the one met: met only
  // at its own time. The one met itself, come a little ahead of its time (the timer's lead, a paced tick's), never
  // kept: armed again for a time already within the lead, the timer would fire at once, over and over)
  double keep = loose_wake >= 0 && loose_wake > wake_for && loose_wake > now_ms ? loose_wake : -1;
  wake_for = -1;
  loose_wake = -1;
  wake_disarm();
  if (keep >= 0) {
    loose_wake = wake_for = keep;
    wake_arm(keep);
  }
  if (the_view) the_view.wakeFor = -1;
  if (win_slot_mirror_complete()) {
    for (int k = 0; k <= win_slot_max_wid; k++) win_slot_by_wid[k].view.wakeFor = -1;
    return;
  }
  for (NSNumber *k in win_slots) win_slots[k].view.wakeFor = -1;
}

static void wake_after_due(double at) {
  if (wake_armed_for == at) wake_disarm();
  // (a wake asked later since, or met already: not this one's)
  if (wake_for != at) return;
  if (sleep_holds_links()) {
    wake_met();
    if (win_slots.count < 2) {
      the_view.wantFrame = YES;
      the_view.link.paused = YES;
      the_view.linkAskedAt = 0;
    } else {
      for (NSNumber *k in win_slots) {
        MBView *v = win_slots[k].view;
        if (!v) continue;
        v.wantFrame = YES;
        v.link.paused = YES;
        v.linkAskedAt = 0;
      }
    }
    return;
  }
  if (win_slots.count < 2) wake_view_link(the_view);
  else
    for_each_live_win_slot(^(NSNumber *k, MBWinSlot *slot) {
      (void)k;
      wake_view_link(slot.view);
    });
}

void mb_host_wake_after(double ms) {
  if (settle) {
    double at = settle_clock + ms;
    if (settle_wake < 0 || at < settle_wake) settle_wake = at;
    pump_soon();
    return;
  }
  // `ms` after the frame being built's time, else after now: the frame for that time drawn (tick), the link woken a
  // little before it (two display frames) and drawing nothing until then
  double at = (building_for >= 0 ? building_for : mb_now_ms()) + ms;
  // (the window in place's own: its frame says it again, the others' kept as it does; with no window in place (an
  // embedded run's window 0 has no view) the run's own, kept till it is met)
  MBView *v = the_view;
  if (v) {
    if (v.wakeFor < 0 || at < v.wakeFor) v.wakeFor = at;
  } else if (loose_wake < 0 || at < loose_wake) {
    loose_wake = at;
  }
  if (wake_for >= 0 && wake_for <= at) {
    // (a wake after the run's, whose timer is a paced link's backstop: that backstop brought ahead of this one)
    if (wake_armed_late > 0) wake_rearm();
    return;
  }
  wake_for = at;
  wake_arm(at);
}

// The run's wake at `at` armed: the link woken a little before it (two display frames), unless the timer is armed
// for that time already. A wake of one window's that was not the earliest is armed as it becomes the run's
// (wake_recount, as the window whose wake was earlier draws without it: drawFrameHere), never lost for want of one.
static void wake_arm(double at) {
  if (at < 0 || (at == wake_armed_for && wake_armed_late == 0)) return;
  if (!wake_timer) {
    wake_timer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, dispatch_get_main_queue());
    dispatch_source_set_event_handler(wake_timer, ^{
      double due = wake_armed_for;
      if (due < 0) return;
      // (a fire of a time since moved later, already on its way as it was: armed again for the wake's own)
      double left = wake_armed_late > 0 ? wake_backstop_at - mb_now_ms()
                                        : wake_link_at(due) - mb_now_ms();
      if (left > 1.0) {
        dispatch_source_set_timer(wake_timer, dispatch_time(DISPATCH_TIME_NOW, (int64_t)(left * 1e6)),
                                  DISPATCH_TIME_FOREVER, 0);
        return;
      }
      MB_HOST_WAKE_FIRED(due);
      wake_after_due(due);
    });
    dispatch_resume(wake_timer);
  }
  wake_armed_for = at;
  wake_armed_late = 0;
  wake_backstop_at = -1;
  double lead = wake_link_at(at) - mb_now_ms();
  MB_HOST_WAKE_ARMED(lead);
  dispatch_source_set_timer(wake_timer, dispatch_time(DISPATCH_TIME_NOW, (int64_t)(MAX(lead, 0.0) * 1e6)),
                            DISPATCH_TIME_FOREVER, 0);
}

// The run's wake at `at` armed as a backstop only, `late_ms` after it: a paced link left running ticks at the wake
// itself (tick:), the timer coming only should it not (a link wedged across a display's wake), then waking every
// window's link as a wake's timer does (wake_after_due).
// The earliest wake at or after `at` asked by anything but `owner`'s paced link (another window's, the same time
// included, or the run's own: loose_wake), or -1.
static double wake_next_other(double at, MBView *owner) {
  __block double next = loose_wake >= at ? loose_wake : -1;
  void (^see)(MBView *) = ^(MBView *v) {
    double w = v && v != owner ? v.wakeFor : -1;
    if (w >= at && (next < 0 || w < next)) next = w;
  };
  if (win_slots.count == 0) see(the_view);
  else if (win_slot_mirror_complete())
    for (int k = 0; k <= win_slot_max_wid; k++) see(win_slot_by_wid[k].view);
  else
    for (NSNumber *k in win_slots) see(win_slots[k].view);
  return next;
}

static void wake_arm_backstop(double at, double late_ms, MBView *owner) {
  if (at < 0 || late_ms <= 0) return;
  // (never later than the next wake another window asks at or after it is woken for, the same time included: should
  // the paced link stop (its window hidden, with no tick to say so), a window waiting on that one is woken for it in
  // time, not with this backstop)
  double fire = at + late_ms, next = wake_next_other(at, owner);
  if (next >= 0) fire = fmin(fire, wake_link_at(next));
  if (at == wake_armed_for && late_ms == wake_armed_late && fire == wake_backstop_at) return;
  wake_arm(at);
  wake_armed_late = late_ms;
  wake_backstop_at = fire;
  double left = fire - mb_now_ms();
  dispatch_source_set_timer(wake_timer, dispatch_time(DISPATCH_TIME_NOW, (int64_t)(MAX(left, 0.0) * 1e6)),
                            DISPATCH_TIME_FOREVER, 0);
}

// The view whose paced link, left running, ticks at the run's wake itself (tick:): the wake its own, the link it has
// running at a paced rate, its window seen; nil where none, the wake then woken by the timer.
static MBView *wake_paced_owner(void) {
  if (wake_for < 0 || sleep_holds_links()) return nil;
  MBView *(^owns)(MBView *) = ^MBView *(MBView *v) {
    return v && v.wakeFor == wake_for && v.pacedHz > 0 && v.link && !v.link.paused && view_window_shown(v) ? v : nil;
  };
  if (win_slots.count == 0) return owns(the_view);
  if (win_slot_mirror_complete()) {
    for (int k = 0; k <= win_slot_max_wid; k++) {
      MBView *o = owns(win_slot_by_wid[k].view);
      if (o) return o;
    }
    return nil;
  }
  for (NSNumber *k in win_slots) {
    MBView *o = owns(win_slots[k].view);
    if (o) return o;
  }
  return nil;
}

// The run's wake (wake_for) armed as it now is, whichever window's frame or close changed it: a backstop after it
// where its owner's paced link ticks at it (a window beside it drawing never turns that back into a timer ahead of
// it), the timer two display frames ahead of it otherwise; none, the timer stopped.
static void wake_rearm(void) {
  if (wake_for < 0) {
    if (wake_armed_for >= 0) wake_disarm();
    return;
  }
  MBView *o = wake_paced_owner();
  if (o) wake_arm_backstop(wake_for, 1000.0 / o.pacedHz, o);
  else wake_arm(wake_for);
}

// Whether this run stands for someone looking at it, wherever its window is (a CI runner's is never shown): a scripted,
// driven, recorded, settled or latency-measured one (INVAR_LATENCY), a bench's (scripts/textdiff.sh's INVAR_BENCH), one
// that takes pictures (INVAR_SHOT_DIR) or is given its window (INVAR_WIN). The app as people run it is none of these.
static int looked_at_run(void) {
  // (INVAR_SCRIPT read as well as `script`, which is set only as the window runs: asked before, the same answer)
  if (looked_at_env_ready) {
    return script || settle || record_dir || shot_path || looked_at_env_cached || latency_run();
  }
  return script || settle || record_dir || shot_path || invar_getenv("INVAR_SCRIPT") || invar_getenv("INVAR_DRIVE") ||
         invar_getenv("INVAR_DRIVE_B64") || invar_getenv("INVAR_BENCH") || invar_getenv("INVAR_SHOT_DIR") || invar_getenv("INVAR_WIN") ||
         invar_getenv("INVAR_RECORD") || latency_run();
}

// A frame for what moves on by the clock that needs only `hz` frames a second (@hostapi.frames_paced, said in the
// frame): woken for (wake_after) at the display's frame a whole number of its fastest frames on, as near `hz` as they
// come, the ticks between drawing nothing and the link told the rate (ios_app.m's the same); anything asking for a
// frame before then (requestFrame) has the next tick and every one again. The next tick's, as any frame asked for, in
// a run someone stands for (its frames are its steps', its recording's or its bench's) and where the frame asks for
// it besides.
void mb_host_frames_paced(double hz) {
  // (the window whose frame is being built, put in place for it (drawFrame's win_use): its own rate, the others' left
  // as they are)
  MBView *v = the_view;
  double top = (double)view_screen_max_hz(v);
  double every = top > 0 && hz > 0 ? round(top / hz) : 1;
  if (!v || looked_at_run() || building_for < 0 || v.wantFrame || every <= 1) {
    mb_host_request_frame();
    return;
  }
  v.pacedHz = top / every;
  // (half a display frame short of it: the first tick at it, whatever its time's rounding)
  mb_host_wake_after((every - 0.5) * 1000.0 / top);
}

// (the frame as the app gave it, its groups' headers drawn out by the renderer as it takes it: groups.h)
void mb_host_present(float *buf, int32_t count, double r, double g, double b) {
  // Any window nobody can see (hidden, miniaturized, occluded, or displays off) skips presenting onto the shared Metal
  // `present_q` so `[CAMetalLayer nextDrawable]` cannot block up to 1s and starve visible windows; `mb_render_skip_hidden`
  // invalidates `shown_ok` and marks `said.whole = 1` so the next visible frame redraws whole cleanly for `@damage`.
  MBWinSlot *slot = win_slot_of(win_active);
  MBView *v = slot ? slot.view : (win_active == 0 ? the_view : nil);
  // (v's window's slot: the one just looked up where v is of the window in place, as it is)
  MBWinSlot *v_slot = v && v.wid == win_active ? slot : (v ? win_slot_of(v.wid) : nil);
  if (!view_window_shown_slot(v, v_slot)) {
    mb_views_on_present(win_active, 1);
    mb_render_skip_hidden();
    return;
  }
  // (an embedded view's receipt the frame was begun with, still asked: carried by the frame to its present)
  // (presented as before, but a receipt counted only of a view seen: not hidden, nor any of its ancestors (the host's
  // own views); shown again, viewDidUnhide asks the frame that counts)
  uint64_t receipt = embed_mode && win_active > 0 && slot && in_app_frame && !v.hiddenOrHasHiddenAncestor
                         ? mb_receipt_frame_ticket(&slot->receipt)
                         : 0;
  // (a backdrop rect change owed for this window is applied in the same Core Animation transaction as the drawable
  // that replaces the canvas; if the renderer could not present a drawable, it stays owed to the next frame that
  // presents)
  BOOL owed = slot && slot.view == v && mac_backdrop_rect_owed(slot);
  BOOL views_dirty = mb_views_tx_dirty(win_active) != 0;
  BOOL own_tx = NO;
  if ((owed || views_dirty) && !(frame_view == v && frame_tx)) {
    [CATransaction begin];
    if (frame_view == v) frame_tx = YES;
    else own_tx = YES;
  }
  if (frame_view == v) frame_presented = YES;
  int presented = mb_render_present_frame(buf, count, r, g, b, receipt,
                                          mb_spin_tx_dirty(win_active) || owed || (slot && slot.revealing));
  mb_spin_on_present(win_active, presented);
  mb_views_on_present(win_active, presented);
  if (frame_view == v) frame_present_failed = (presented == 0);
  if (owed && presented) mac_backdrop_rect_apply(slot);
  if (win_active == 0 && main_starting) {
    main_presented = presented != 0;
    if (!presented) [v requestFrame];
  }
  if (slot && slot.presentNow) slot.presentNowOk = (presented != 0);
  // (a canvas cleared (mb_embed_clear_visual) shown again with the frame that replaces what it showed: in the frame's
  // transaction (drawFrame presents it with its transaction); one not presented leaves it hidden)
  if (presented && slot && slot.visualCleared && slot.view == v) {
    [CATransaction begin];
    [CATransaction setDisableActions:YES];
    v.layer.hidden = NO;
    [CATransaction commit];
    slot.visualCleared = NO;
  }
  if (own_tx) [CATransaction commit];
}

// Spinners turned by the compositor (apple_spin.h): over the view of the window in place, on the main thread (else
// none: the app draws them). Not in a run someone looks at the frames of (a script, a shot, a recording, a bench:
// what it reads back is the renderer's alone), nor where INVAR_SPIN_LAYERS=0.
static MBView *spin_view(void) {
  MBWinSlot *slot = win_slot_of(win_active);
  return slot ? slot.view : (win_active == 0 ? the_view : nil);
}

int32_t mb_host_spin_layers_able(void) {
  static int off = -1;
  if (off < 0) {
    const char *e = invar_getenv("INVAR_SPIN_LAYERS");
    off = e && e[0] == '0' ? 1 : 0;
  }
  if (off || looked_at_run() || ![NSThread isMainThread]) return 0;
  MBView *v = spin_view();
  return v && v.layer ? 1 : 0;
}

void mb_host_spin_layers_begin(void) {
  if ([NSThread isMainThread]) mb_spin_begin(mb_spin_set(win_active, nil));
}

int32_t mb_host_spin_layers_put(int32_t key, int64_t hash, const double *geo, int32_t clockwise, const float *inst,
                                int32_t count) {
  MBView *v = spin_view();
  if (![NSThread isMainThread] || !v || !v.layer) return 0;
  int gamut_p3 = mb_host_surface_gamut() ? 1 : 0;
  if (gamut_p3) {
    static CGColorSpaceRef p3_cs;
    static dispatch_once_t once;
    dispatch_once(&once, ^{ p3_cs = CGColorSpaceCreateWithName(kCGColorSpaceDisplayP3); });
    return mb_spin_put(mb_spin_set(win_active, v.layer), key, hash, geo, clockwise, inst, count, p3_cs, 1);
  }
  // (its picture in the colour space of the screen the window is on: the Metal layer's pixels are that screen's)
  NSScreen *screen = v.window.screen ?: NSScreen.mainScreen;
  return mb_spin_put(mb_spin_set(win_active, v.layer), key, hash, geo, clockwise, inst, count,
                     screen.colorSpace.CGColorSpace, 0);
}

void mb_host_spin_layers_end(void) {
  if ([NSThread isMainThread]) mb_spin_end(mb_spin_set(win_active, nil));
}

#include "mac_ime_host.h"

// no floating text menu of the system's here (the field's own keys and shortcuts do what it would)
void mb_host_text_menu(int32_t shown, double x, double y, double w, double h, int32_t can) {
  (void)shown, (void)x, (void)y, (void)w, (void)h, (void)can;
}

// the app's own items of a floating text menu (@hostapi.text_menu_own): no such menu here
void mb_host_text_menu_own(moonbit_string_t words) { (void)words; }

void mb_host_edit_can(int32_t can) {
  MBWinSlot *slot = win_slot_of(win_active);
  if (slot) slot.editCan = can;
}

// The words selected now, as copy takes them (@hostapi.selected_text): kept for the system's Services
// (MBView's writeSelectionToPasteboard:types:) and for what reads the selected text before the widgets are told
// (a11y_selection_focus)
void mb_host_selected_text(moonbit_string_t text) {
  MBWinSlot *slot = win_slot_of(win_active);
  if (slot) slot.selectedText = mb_ns_from_string(text) ?: @"";
}

// Words on the clipboard, and whether the pasteboard took them (@hostapi.clipboard_set_then): 1 taken, 0 not.
int32_t mb_host_clipboard_set_result(moonbit_string_t s) {
  NSString *ns = mb_ns_from_string(s);
  if (!ns) return 0;
  NSPasteboard *pb = [NSPasteboard generalPasteboard];
  [pb clearContents];
  return [pb setString:ns forType:NSPasteboardTypeString] ? 1 : 0;
}

void mb_host_clipboard_set(moonbit_string_t s) { (void)mb_host_clipboard_set_result(s); }

// Words on the clipboard with their HTML (@hostapi.clipboard_set_html / clipboard_set_html_then):
// atomically publishes plain text and/or public.html via a single NSPasteboardItem writeObjects: call; 1 taken, 0 not.
int32_t mb_host_clipboard_set_html_result(moonbit_string_t text, moonbit_string_t html) {
  NSString *ns_text = mb_ns_from_string(text);
  NSString *ns_html = mb_ns_from_string(html);
  BOOL has_text = ns_text && ns_text.length > 0;
  BOOL has_html = ns_html && ns_html.length > 0;
  if (!has_text && !has_html) return 0;
  NSPasteboard *pb = [NSPasteboard generalPasteboard];
  if (!pb) return 0;
  NSPasteboardItem *item = [[NSPasteboardItem alloc] init];
  BOOL ok = YES;
  if (has_text) ok = [item setString:ns_text forType:NSPasteboardTypeString] && ok;
  if (has_html) {
    NSString *page = [NSString stringWithFormat:@"<meta charset=\"utf-8\">%@", ns_html];
    ok = [item setString:page forType:NSPasteboardTypeHTML] && ok;
  }
  if (!ok) return 0;
  [pb clearContents];
  return [pb writeObjects:@[ item ]] ? 1 : 0;
}

void mb_host_clipboard_set_html(moonbit_string_t text, moonbit_string_t html) {
  (void)mb_host_clipboard_set_html_result(text, html);
}

// The pasteboard's change count once a secret was put there, to be taken off (another copy since changes it), -1 none
static NSInteger secret_count = -1;

// A secret on the clipboard (@hostapi.clipboard_set_secret / clipboard_set_secret_then): atomically publishes both
// plain text and org.nspasteboard.ConcealedType on one NSPasteboardItem so plaintext is never published without its
// concealed marker. Captures the ownership changeCount returned directly by [pb clearContents] (which AppKit keeps
// across [pb writeObjects:]) so an interleaved writer cannot be adopted as our secret_count. Note that AppKit
// requires clearContents before writeObjects: (item preparation failures preserve prior content; a writeObjects:
// failure leaves the pasteboard cleared and returns 0). 1 taken, 0 not.
int32_t mb_host_clipboard_secret_result(moonbit_string_t s, double clear_ms) {
  NSString *ns = mb_ns_from_string(s);
  NSPasteboard *pb = [NSPasteboard generalPasteboard];
  if (!ns || !pb) return 0;
  NSPasteboardItem *item = [[NSPasteboardItem alloc] init];
  if (![item setString:ns forType:NSPasteboardTypeString] ||
      ![item setString:@"" forType:@"org.nspasteboard.ConcealedType"]) {
    return 0;
  }
  NSInteger expected = [pb clearContents];
  if (![pb writeObjects:@[ item ]]) {
    secret_count = -1;
    return 0;
  }
  secret_count = clear_ms > 0 ? expected : -1;
  return 1;
}

void mb_host_clipboard_secret(moonbit_string_t s, double clear_ms) {
  (void)mb_host_clipboard_secret_result(s, clear_ms);
}

// The last secret copied taken off (@hostapi.clipboard_secret_off), unless something else was copied before the
// changeCount check. AppKit has no cross-process atomic compare-and-clear, so another process writing in the narrow
// window between reading pb.changeCount and calling [pb clearContents] cannot be prevented atomically.
void mb_host_clipboard_secret_off(void) {
  NSPasteboard *pb = [NSPasteboard generalPasteboard];
  if (secret_count >= 0 && pb.changeCount == secret_count) [pb clearContents];
  secret_count = -1;
}

int32_t mb_host_clipboard_files_supported(void) { return 1; }

int64_t mb_host_clipboard_gen(void) {
  NSPasteboard *pb = [NSPasteboard generalPasteboard];
  return pb ? pb.changeCount : -1;
}

// Run all path resolution and metadata queries on the worker. Only URLs cross to AppKit.
void *mb_host_clipboard_files_prepare(const char *paths) {
  @autoreleasepool {
    NSMutableArray<NSURL *> *urls = [NSMutableArray array];
    for (const char *p = paths; *p; p += strlen(p) + 1) {
      NSString *path = [NSString stringWithUTF8String:p];
      NSURL *url = path ? [NSURL fileURLWithPath:path isDirectory:NO] : nil;
      struct stat info;
      if (!url || !url.fileSystemRepresentation || stat(url.fileSystemRepresentation, &info) || !S_ISREG(info.st_mode))
        return NULL;
      [urls addObject:url];
    }
    return urls.count ? (__bridge_retained void *)[urls copy] : NULL;
  }
}

void mb_host_clipboard_files_free(void *prepared) { CFRelease(prepared); }

static int mac_publish_files(NSPasteboard *pb, void *prepared, int64_t expected) {
  if (!pb || !prepared || (expected >= 0 && pb.changeCount != expected)) return 0;
  // As for secret_off, AppKit provides no cross-process compare-and-clear.
  [pb clearContents];
  secret_count = -1;
  return [pb writeObjects:(__bridge NSArray *)prepared] ? 1 : 0;
}

int32_t mb_host_clipboard_files_publish(void *prepared, int64_t expected) {
  return mac_publish_files([NSPasteboard generalPasteboard], prepared, expected);
}

// A picture on the clipboard (@hostapi.clipboard_set_image / clipboard_set_image_then): write raw PNG on
// NSPasteboardTypePNG first so modern consumers (Slack, Electron, browsers, Preview) receive the exact compressed PNG
// with pHYs/DPI intact instead of a huge uncompressed TIFF, while keeping TIFF on the same pasteboard item for legacy
// AppKit consumers. 1 taken (writeObjects: said so; a secret copied before is no longer ours to take off), 0 not (no
// bytes, not a picture NSImage reads, no pasteboard, or the pasteboard refused).
int32_t mb_host_clipboard_image_result(moonbit_bytes_t data) {
  size_t len = data ? (size_t)Moonbit_array_length(data) : 0;
  if (!len) return 0;
  NSData *raw = [NSData dataWithBytes:data length:len];
  NSImage *img = [[NSImage alloc] initWithData:raw];
  if (!img) return 0;
  NSPasteboard *pb = [NSPasteboard generalPasteboard];
  if (!pb) return 0;
  BOOL isPng = len >= 8 && data[0] == 0x89 && data[1] == 0x50 && data[2] == 0x4E && data[3] == 0x47 &&
               data[4] == 0x0D && data[5] == 0x0A && data[6] == 0x1A && data[7] == 0x0A;
  id obj = img;
  if (isPng) {
    NSPasteboardItem *item = [NSPasteboardItem new];
    if (![item setData:raw forType:NSPasteboardTypePNG]) return 0;
    NSData *tiff = [img TIFFRepresentation];
    if (tiff) [item setData:tiff forType:NSPasteboardTypeTIFF];
    obj = item;
  }
  [pb clearContents];
  if (![pb writeObjects:@[ obj ]]) return 0;
  secret_count = -1;
  return 1;
}

void mb_host_clipboard_image(moonbit_bytes_t data) { (void)mb_host_clipboard_image_result(data); }

void mb_host_log(moonbit_string_t s) {
  fprintf(stdout, "%s\n", mb_ns_from_string(s).UTF8String);
  fflush(stdout);
}

// The app over another app done (@hostapi.over_done): it never is here.
void mb_host_over_done(int32_t open_app) {}

// A page in a browser's tab over the app (@hostapi.open_tab): macOS has none of its own, so the browser, as open_url.
int32_t mb_host_open_url(moonbit_string_t s);
int32_t mb_host_open_tab(moonbit_string_t s) { return mb_host_open_url(s); }
void mb_host_close_tab(void) {}

// What holds the app up while it listens for a browser (@hostapi.hold_words): nothing to say here, the app runs on.
void mb_host_hold_words(moonbit_string_t channel, moonbit_string_t title, moonbit_string_t body) {}

// A URL handed to the system (@hostapi.open_url): NSWorkspace, the browser or the app that takes it. A scripted run
// (INVAR_SCRIPT, INVAR_DRIVE) only says it on the log (open-url: …), opening nothing on the machine it runs on. On macOS
// 10.15+ `http`, `https`, and `mailto` skip the synchronous `URLForApplicationToOpenURL:` check and hand off directly
// to `openURL:configuration:completionHandler:` on the main thread (1 says it was handed off; a missing handler or
// launch failure is logged redacted as `open-url failed: …` and emitted asynchronously on `system` as `url_failed`).
// Other schemes check handler existence synchronously first and return 0 when no app is installed so callers can fall
// back.
#ifndef MB_MAC_URL_APP
#define MB_MAC_URL_APP(u) [NSWorkspace.sharedWorkspace URLForApplicationToOpenURL:(u)]
#endif
#ifndef MB_MAC_OPEN_URL_ASYNC
#define MB_MAC_OPEN_URL_ASYNC(u, cb)                                                                               \
  [NSWorkspace.sharedWorkspace openURL:(u) configuration:[NSWorkspaceOpenConfiguration configuration]               \
                     completionHandler:(cb)]
#endif
static void mac_open_url_report_failed(NSString *u, NSError *err) {
  // (the error's domain and code alone: its description may hold the whole address)
  char failed[320];
  mb_url_said(u.UTF8String, failed, sizeof failed);
  if (err) {
    fprintf(stdout, "open-url failed: %s: %s %ld\n", failed, err.domain.UTF8String ?: "-", (long)err.code);
  } else {
    fprintf(stdout, "open-url failed: %s (no application)\n", failed);
  }
  fflush(stdout);
  NSString *said_ns = [NSString stringWithUTF8String:failed];
  dispatch_async(dispatch_get_main_queue(), ^{
    say_system(@{@"url_failed" : @YES, @"url_said" : said_ns ?: @"-"});
  });
}
static int32_t mac_open_url_ns(NSString *u) {
  NSURL *url = u ? [NSURL URLWithString:u] : nil;
  // (its scheme and host alone on the log: its path, query and fragment may carry a code or a token)
  char said[320];
  mb_url_said(u.UTF8String, said, sizeof said);
  fprintf(stdout, "open-url: %s\n", said);
  fflush(stdout);
  if (!url || !url.scheme) return 0;
  if (invar_getenv("INVAR_SCRIPT") || invar_getenv("INVAR_DRIVE") || invar_getenv("INVAR_DRIVE_B64")) return 1;
  // (macOS always has an app for these, and asking which is what holds the main thread: openURL: alone does not wait)
  NSString *scheme = url.scheme.lowercaseString;
  BOOL always_taken =
      [scheme isEqualToString:@"http"] || [scheme isEqualToString:@"https"] || [scheme isEqualToString:@"mailto"];
  if (!always_taken && !MB_MAC_URL_APP(url)) return 0;
  if (@available(macOS 10.15, *)) {
    NSString *uCopy = [u copy];
    MB_MAC_OPEN_URL_ASYNC(url, ^(NSRunningApplication *app, NSError *err) {
      (void)app;
      if (err) mac_open_url_report_failed(uCopy, err);
    });
    return 1;
  }
  return [NSWorkspace.sharedWorkspace openURL:url] ? 1 : 0;
}

int32_t mb_host_open_url(moonbit_string_t s) {
  return mac_open_url_ns(mb_ns_from_string(s));
}

void mb_host_set_dock_visible(int32_t visible) {
  if (embed_mode || latency_run()) return;
  dock_visible_pending = visible ? 1 : 0;
  // (the app's own say from now on: hide to tray no longer puts it back in the Dock)
  tray_demoted = NO;
  // Never mutate an embedding host's NSApp before mb_host_run() claims standalone app ownership.
  if (!host_run_started || !NSApp) return;
  NSApplicationActivationPolicy want =
      visible ? NSApplicationActivationPolicyRegular : NSApplicationActivationPolicyAccessory;
  if (NSApp.activationPolicy == want) return;
  BOOL wasActive = MB_APP_IS_ACTIVE();
  NSWindow *prevKey = NSApp.keyWindow;
  [NSApp setActivationPolicy:want];
  if (wasActive) {
    [NSApp activateIgnoringOtherApps:YES];
    if (prevKey && prevKey.isVisible && !prevKey.isMiniaturized) {
      [prevKey makeKeyAndOrderFront:nil];
    }
  }
}

// Hide to tray: only with a tray icon to bring the window back by, in a run of the app's own (not embedded, not
// measuring latency).
static BOOL mac_can_hide_to_tray(void) {
  return !embed_mode && !latency_run() && host_run_started && NSApp && tray_item != nil;
}

// The first window minimized while the app hides to the tray: put away to it instead (YES), else minimized (NO).
static BOOL mac_minimize_to_tray(NSWindow *w) {
  if (!w || win_of(w) != 0 || !hide_to_tray_enabled || !mac_can_hide_to_tray()) return NO;
  mb_host_window_hide();
  return YES;
}

// The first window out of sight (ordered out, no full-screen exit pending) and no other window of the app's shown: the
// app out of the Dock, to its tray icon.
static void mac_tray_demote(void) {
  if (!hide_to_tray_enabled || !mac_can_hide_to_tray()) return;
  MBWinSlot *s0 = win_slot_of(0);
  NSWindow *w = s0.win ?: the_view.window;
  if (!w || w.isVisible || (s0 && s0.hideAfterFullScreenExit)) return;
  for (NSNumber *k in win_slots) {
    MBWinSlot *o = win_slots[k];
    if (k.intValue == 0 || o.panel || o.embedded || !o.win) continue;
    if (o.win.isVisible && !o.win.isMiniaturized) return;
  }
  if (NSApp.activationPolicy != NSApplicationActivationPolicyRegular) return;
  [NSApp setActivationPolicy:NSApplicationActivationPolicyAccessory];
  tray_demoted = YES;
}

// The Dock as the windows are now (one source for every change of them): out while the first is in the tray and no
// other regular window is shown (mac_tray_demote's own test), back in once one is (a panel never counts; only a Dock
// exit hide to tray made is undone: mac_tray_promote).
static void mac_sync_tray_dock_policy(void) {
  if (!tray_demoted && !hide_to_tray_enabled) return;
  BOOL shown = NO;
  for (NSNumber *k in win_slots) {
    MBWinSlot *o = win_slots[k];
    if (o.panel || o.embedded || !o.win) continue;
    if (o.win.isVisible && !o.win.isMiniaturized && !(k.intValue == 0 && window_hidden)) shown = YES;
  }
  if (shown) mac_tray_promote();
  else mac_tray_demote();
}

// Back in the Dock where hide to tray took the app out of it: YES when the policy changed now.
static BOOL mac_tray_promote(void) {
  if (!tray_demoted) return NO;
  tray_demoted = NO;
  if (embed_mode || latency_run() || !NSApp) return NO;
  if (NSApp.activationPolicy == NSApplicationActivationPolicyRegular) return NO;
  [NSApp setActivationPolicy:NSApplicationActivationPolicyRegular];
  return YES;
}

// Whether the first window minimized or put away goes to the tray icon (@hostapi.set_hide_to_tray): turned on, a
// window already minimized or hidden goes to it now; turned off, the app is back in the Dock (its window left hidden,
// brought back by the Dock's icon or the tray's).
void mb_host_set_hide_to_tray(int32_t enabled) {
  hide_to_tray_enabled = enabled ? 1 : 0;
  if (!enabled) {
    mac_tray_promote();
    return;
  }
  if (!mac_can_hide_to_tray()) return;
  NSWindow *w = win_slot_of(0).win ?: the_view.window;
  if (!w) return;
  // (minimized: out of the Dock's minimized windows too, ordered out, then Accessory as finish_window_hide has it)
  if (w.isMiniaturized) {
    mb_host_window_hide();
    return;
  }
  if (window_hidden || !w.isVisible) mac_tray_demote();
}

static NSString *mac_permission_settings_url(int32_t kind) {
  switch (kind) {
    case 0: return @"x-apple.systempreferences:com.apple.preference.security?Privacy_Microphone";
    case 1: return @"x-apple.systempreferences:com.apple.preference.security?Privacy_Camera";
    case 2: return @"x-apple.systempreferences:com.apple.preference.security?Privacy_ScreenCapture";
    case 3: return @"x-apple.systempreferences:com.apple.preference.security?Privacy_Accessibility";
    case 4: return @"x-apple.systempreferences:com.apple.preference.security?Privacy_Automation";
    default: return nil;
  }
}

static int32_t mac_av_status_code(AVAuthorizationStatus st) {
  switch (st) {
    case AVAuthorizationStatusNotDetermined: return 1;
    case AVAuthorizationStatusDenied: return 2;
    case AVAuthorizationStatusRestricted: return 3;
    case AVAuthorizationStatusAuthorized: return 4;
    default: return 0;
  }
}

static int32_t mac_ae_status_code(OSStatus err) {
  if (err == noErr) return 4;
  if (err == errAEEventWouldRequireUserConsent) return 1;
  if (err == errAEEventNotPermitted) return 2;
  return 0;
}

static void mac_perm_notify_changed(int32_t kind) {
  char buf[64];
  int n = snprintf(buf, sizeof buf, "{\"permission_changed\":%d}", kind);
  if (n > 0 && (size_t)n < sizeof buf) mb_post("system", buf, (size_t)n, NULL, 0);
  mb_host_request_frame();
}

static NSString *mac_automation_target_bundle(moonbit_string_t target) {
  NSString *b = target ? mb_ns_from_string(target) : @"";
  if (!b.length) return @"com.apple.systemevents";
  for (NSUInteger i = 0; i < b.length; i++) {
    unichar c = [b characterAtIndex:i];
    if (c < 0x20 || c == 0x7f) return nil;
  }
  return b;
}

static NSString *mac_perm_asked_key(int32_t kind) {
  if (kind == 2) return @"invar.perm_asked.screen_recording";
  if (kind == 3) return @"invar.perm_asked.accessibility";
  return nil;
}

static BOOL mac_perm_known[4];
static int32_t mac_perm_cache[4];
static double mac_perm_ts[4];
static MacProbeState mac_perm_inflight[4];

static int32_t mac_perm_read(int32_t kind) {
  switch (kind) {
    case 0:
      return mac_av_status_code([AVCaptureDevice authorizationStatusForMediaType:AVMediaTypeAudio]);
    case 1:
      return mac_av_status_code([AVCaptureDevice authorizationStatusForMediaType:AVMediaTypeVideo]);
    case 2:
      if (CGPreflightScreenCaptureAccess()) return 4;
      return [NSUserDefaults.standardUserDefaults boolForKey:mac_perm_asked_key(2)] ? 2 : 1;
    case 3:
      if (AXIsProcessTrusted()) return 4;
      return [NSUserDefaults.standardUserDefaults boolForKey:mac_perm_asked_key(3)] ? 2 : 1;
    default: return 0;
  }
}

static void mac_perm_refresh_async(int32_t kind) {
  if (mac_scripted_input()) return;
  mac_probe_async(&mac_perm_inflight[kind], ^int32_t{
    return mac_perm_read(kind);
  }, ^(int32_t code) {
    BOOL changed = !mac_perm_known[kind] || mac_perm_cache[kind] != code;
    mac_perm_known[kind] = YES;
    mac_perm_cache[kind] = code;
    mac_perm_ts[kind] = mb_now_ms();
    if (changed) mac_perm_notify_changed(kind);
  });
}

static void mac_perm_requested(int32_t kind) {
  mac_probe_invalidate(&mac_perm_inflight[kind], &mac_perm_ts[kind]);
  mac_perm_refresh_async(kind);
  if (kind == 3) {
    mac_probe_invalidate(&mac_dt_perm_inflight, &mac_dt_perm_ts);
    mac_dt_perm_refresh_async();
  }
}

static void mac_refresh_active_permissions(void) {
  [mac_auto_perm_ts removeAllObjects];
  if (mac_auto_launch_known || mac_auto_launch_inflight) {
    mac_probe_invalidate(&mac_auto_launch_inflight, &mac_auto_launch_ts);
    mac_auto_launch_refresh_async();
  }
  mac_probe_invalidate(&mac_dt_perm_inflight, &mac_dt_perm_ts);
  mac_dt_perm_refresh_async();
  for (int k = 0; k < 4; k++) {
    if (!mac_perm_known[k] && !mac_perm_inflight[k]) continue;
    mac_probe_invalidate(&mac_perm_inflight[k], &mac_perm_ts[k]);
    mac_perm_refresh_async(k);
  }
}

static void mac_auto_perm_refresh_async(NSString *bundle) {
  if (!mac_auto_perm_cache) mac_auto_perm_cache = [NSMutableDictionary new];
  if (!mac_auto_perm_ts) mac_auto_perm_ts = [NSMutableDictionary new];
  if (!mac_auto_perm_inflight) mac_auto_perm_inflight = [NSMutableSet new];
  if ([mac_auto_perm_inflight containsObject:bundle]) return;
  [mac_auto_perm_inflight addObject:bundle];
  NSString *bundleCopy = [bundle copy];
  dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
    int32_t code = 0;
    const char *utf8 = bundleCopy.UTF8String;
    if (utf8 && *utf8) {
      AEAddressDesc desc = {typeNull, NULL};
      if (AECreateDesc(typeApplicationBundleID, utf8, (Size)strlen(utf8), &desc) == noErr) {
        OSStatus err = AEDeterminePermissionToAutomateTarget(&desc, typeWildCard, typeWildCard, false);
        AEDisposeDesc(&desc);
        code = mac_ae_status_code(err);
      }
    }
    dispatch_async(dispatch_get_main_queue(), ^{
      [mac_auto_perm_inflight removeObject:bundleCopy];
      NSNumber *prev = mac_auto_perm_cache[bundleCopy];
      mac_auto_perm_cache[bundleCopy] = @(code);
      mac_auto_perm_ts[bundleCopy] = @(mb_now_ms());
      if (!prev || prev.intValue != code) mac_perm_notify_changed(4);
    });
  });
}

int32_t mb_host_permission_open_settings(int32_t kind) {
  NSString *u = mac_permission_settings_url(kind);
  return u ? mac_open_url_ns(u) : 0;
}

int32_t mb_host_permission_status(int32_t kind, moonbit_string_t target) {
  if (kind < 0 || kind > 4) return 0;
  if (invar_getenv("INVAR_SCRIPT") || invar_getenv("INVAR_DRIVE") || invar_getenv("INVAR_DRIVE_B64")) return 0;
  switch (kind) {
    case 0:
    case 1:
    case 2:
    case 3:
      if (mac_probe_due(mac_perm_known[kind], mac_perm_ts[kind])) mac_perm_refresh_async(kind);
      return mac_perm_known[kind] ? mac_perm_cache[kind] : 0;
    case 4: {
      NSString *bundle = mac_automation_target_bundle(target);
      if (!bundle) return 0;
      NSNumber *cached = mac_auto_perm_cache[bundle];
      NSNumber *ts = mac_auto_perm_ts[bundle];
      double now = mb_now_ms();
      if (!cached || !ts || (now - ts.doubleValue) >= 2000.0) {
        mac_auto_perm_refresh_async(bundle);
      }
      return cached ? cached.intValue : 0;
    }
    default:
      return 0;
  }
}

int32_t mb_host_permission_request(int32_t kind, moonbit_string_t target) {
  if (kind < 0 || kind > 4) return 0;
  if (kind == 4 && !mac_automation_target_bundle(target)) return 0;
  if (invar_getenv("INVAR_SCRIPT") || invar_getenv("INVAR_DRIVE") || invar_getenv("INVAR_DRIVE_B64")) return 1;
  switch (kind) {
    case 0:
    case 1: {
      AVMediaType media = (kind == 0) ? AVMediaTypeAudio : AVMediaTypeVideo;
      AVAuthorizationStatus st = [AVCaptureDevice authorizationStatusForMediaType:media];
      if (st == AVAuthorizationStatusAuthorized) {
        mac_perm_requested(kind);
        return 1;
      }
      NSString *usageKey = (kind == 0) ? @"NSMicrophoneUsageDescription" : @"NSCameraUsageDescription";
      id descVal = [NSBundle.mainBundle objectForInfoDictionaryKey:usageKey];
      BOOL hasUsage = [descVal isKindOfClass:NSString.class] && ((NSString *)descVal).length > 0;
      if (st == AVAuthorizationStatusNotDetermined && hasUsage) {
        [AVCaptureDevice requestAccessForMediaType:media
                                 completionHandler:^(BOOL granted) {
                                   (void)granted;
                                   dispatch_async(dispatch_get_main_queue(), ^{
                                     mac_perm_requested(kind);
                                   });
                                 }];
        return 1;
      }
      return mb_host_permission_open_settings(kind);
    }
    case 2: {
      if (CGPreflightScreenCaptureAccess()) {
        mac_perm_requested(kind);
        return 1;
      }
      NSString *k = mac_perm_asked_key(2);
      if ([NSUserDefaults.standardUserDefaults boolForKey:k]) {
        return mb_host_permission_open_settings(2);
      }
      [NSUserDefaults.standardUserDefaults setBool:YES forKey:k];
      (void)CGRequestScreenCaptureAccess();
      mac_perm_requested(2);
      return 1;
    }
    case 3: {
      if (AXIsProcessTrusted()) {
        mac_perm_requested(kind);
        return 1;
      }
      NSString *k = mac_perm_asked_key(3);
      if ([NSUserDefaults.standardUserDefaults boolForKey:k]) {
        return mb_host_permission_open_settings(3);
      }
      [NSUserDefaults.standardUserDefaults setBool:YES forKey:k];
      NSDictionary *opts = @{(__bridge id)kAXTrustedCheckOptionPrompt : @YES};
      (void)AXIsProcessTrustedWithOptions((__bridge CFDictionaryRef)opts);
      mac_perm_requested(3);
      return 1;
    }
    case 4: {
      NSString *bundle = mac_automation_target_bundle(target);
      if (!bundle) return 0;
      id descVal = [NSBundle.mainBundle objectForInfoDictionaryKey:@"NSAppleEventsUsageDescription"];
      BOOL hasUsage = [descVal isKindOfClass:NSString.class] && ((NSString *)descVal).length > 0;
      if (!hasUsage) return mb_host_permission_open_settings(4);
      NSString *bundleCopy = [bundle copy];
      dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        int32_t code = 0;
        BOOL openSettings = YES;
        const char *utf8 = bundleCopy.UTF8String;
        if (utf8 && *utf8) {
          AEAddressDesc desc = {typeNull, NULL};
          if (AECreateDesc(typeApplicationBundleID, utf8, (Size)strlen(utf8), &desc) == noErr) {
            OSStatus pre = AEDeterminePermissionToAutomateTarget(&desc, typeWildCard, typeWildCard, false);
            if (pre == noErr) {
              code = 4;
              openSettings = NO;
            } else if (pre == errAEEventWouldRequireUserConsent) {
              OSStatus res = AEDeterminePermissionToAutomateTarget(&desc, typeWildCard, typeWildCard, true);
              code = mac_ae_status_code(res);
              openSettings = NO;
            } else {
              code = mac_ae_status_code(pre);
            }
            AEDisposeDesc(&desc);
          }
        }
        dispatch_async(dispatch_get_main_queue(), ^{
          if (!mac_auto_perm_cache) mac_auto_perm_cache = [NSMutableDictionary new];
          if (!mac_auto_perm_ts) mac_auto_perm_ts = [NSMutableDictionary new];
          mac_auto_perm_cache[bundleCopy] = @(code);
          mac_auto_perm_ts[bundleCopy] = @(mb_now_ms());
          mac_perm_notify_changed(4);
          if (openSettings) (void)mb_host_permission_open_settings(4);
        });
      });
      return 1;
    }
    default:
      return 0;
  }
}

// The ground under INVAR_SAFE's bands: the dark page's or the light one's (INVAR_GROUND, as the Android host takes them
// from the manifest's dev.invar.ground), as the hosts put under their system bars; in snapshots too.
static void set_ground(void) {
  if (safe_top <= 0 && safe_bottom <= 0) return;
  if (win_slot_of(0).backdrop != 0) return;
  uint32_t g = ground_dark ? ground_of_dark : ground_light;
  CGColorRef c = CGColorCreateSRGB(((g >> 16) & 0xFF) / 255.0, ((g >> 8) & 0xFF) / 255.0, (g & 0xFF) / 255.0, 1);
  the_box.layer.backgroundColor = c;
  CGColorRelease(c);
  mb_render_set_bands(safe_top, safe_bottom, g);
}

// Whether the run is settled (above): a script's, in stable mode, not a recording's. From the environment, as it is
// the same before the window runs (what the app starts before @ui.run asks it: own_clock) and after.
static int settled_run(void) {
  static int known = -1;
  if (known < 0)
    known = invar_getenv("INVAR_SCRIPT") && !invar_getenv("INVAR_RECORD") && invar_getenv("INVAR_BENCH") && atoi(invar_getenv("INVAR_BENCH")) < 0;
  return known;
}

// Whether the run is on its own clock (host_native.pion's own_clock): a settled run's, asked before the window runs too.
int32_t mb_host_own_clock(void) { return settled_run(); }

static void mac_a11y_display_refresh_if_needed(void) {
  if (!a11y_display_observer) {
    a11y_display_observer = [[[NSWorkspace sharedWorkspace] notificationCenter]
        addObserverForName:NSWorkspaceAccessibilityDisplayOptionsDidChangeNotification
                    object:nil
                     queue:nil
                usingBlock:^(NSNotification *n) {
                  (void)n;
                  atomic_store_explicit(&cached_a11y_display_valid, 0, memory_order_relaxed);
                  dispatch_async(dispatch_get_main_queue(), ^{
                    mb_host_request_frame();
                  });
                }];
    mac_install_settings_active_observer();
  }
  if (atomic_load_explicit(&cached_a11y_display_valid, memory_order_acquire)) return;
  NSWorkspace *ws = [NSWorkspace sharedWorkspace];
  cached_reduce_motion = ws.accessibilityDisplayShouldReduceMotion ? 1 : 0;
  cached_reduce_transparency = ws.accessibilityDisplayShouldReduceTransparency ? 1 : 0;
  cached_increase_contrast = ws.accessibilityDisplayShouldIncreaseContrast ? 1 : 0;
  atomic_store_explicit(&cached_a11y_display_valid, 1, memory_order_release);
}

int32_t mb_host_reduce_motion(void) {
  mac_a11y_display_refresh_if_needed();
  return cached_reduce_motion;
}

int32_t mb_host_bench_mode(void) {
  const char *b = invar_getenv("INVAR_BENCH");
  bench_mode = b ? atoi(b) : 0;
  return bench_mode;
}

#ifndef MB_MAC_TERMINATE
#define MB_MAC_TERMINATE() [NSApp terminate:nil]
#endif

void mb_host_exit(int32_t code) {
  mac_quitting = YES;
  if (code != 0) {
    if ([NSThread isMainThread]) mac_primary_flush(win_slot_of(0));
    exit(code);
  }
  if ([NSThread isMainThread] && mac_in_before_quit) {
    return;
  }
  if (NSApp && [NSApp isRunning]) {
    if ([NSThread isMainThread]) {
      if (mac_quit_deferred) {
        mac_finish_deferred_quit();
        return;
      }
      if (mac_quit_replied || mac_terminated) {
        return;
      }
      MB_MAC_TERMINATE();
      return;
    }
    mac_run_on_main_runloop(^{
      if (mac_quit_deferred) {
        mac_finish_deferred_quit();
        return;
      }
      if (mac_quit_replied || mac_terminated) {
        return;
      }
      if (NSApp && [NSApp isRunning]) {
        MB_MAC_TERMINATE();
      } else {
        if ([NSThread isMainThread]) mac_primary_flush(win_slot_of(0));
        update_apply_at_quit();
        exit(0);
      }
    });
    return;
  }
  if ([NSThread isMainThread]) mac_primary_flush(win_slot_of(0));
  update_apply_at_quit();
  exit(0);
}

int mb_host_quitting(void) { return mac_quitting; }

void mb_host_set_back(mb_back_fn f) { back_cb = f; }
void mb_host_back_enabled(int32_t on) {
  MBWinSlot *slot = slot_now();
  if (slot) {
    slot.backOn = on ? 1 : 0;
  } else if (win_active == 0) {
    back_on_pending = on ? 1 : 0;
  }
}
void mb_host_back_enabled_for(int32_t wid, int32_t on) {
  MBWinSlot *slot = win_slot_of(wid);
  if (slot) {
    slot.backOn = on ? 1 : 0;
  } else if (wid == 0) {
    back_on_pending = on ? 1 : 0;
  }
}

moonbit_string_t mb_host_env(moonbit_string_t name) {
  if (!name) return moonbit_make_string_raw(0);
  int32_t len = Moonbit_array_length(name);
  if (len <= 0) return moonbit_make_string_raw(0);
  if (len < 256) {
    char key[256];
    BOOL ascii = YES;
    for (int32_t i = 0; i < len; i++) {
      uint16_t c = name[i];
      if (c == 0 || c >= 0x80) {
        ascii = NO;
        break;
      }
      key[i] = (char)c;
    }
    if (ascii) {
      key[len] = '\0';
      const char *v = invar_getenv(key);
      if (!v || !v[0]) return moonbit_make_string_raw(0);
      return mb_string_from_ns([NSString stringWithUTF8String:v] ?: @"");
    }
  }
  const char *v = invar_getenv(mb_ns_from_string(name).UTF8String);
  return mb_string_from_ns(v ? [NSString stringWithUTF8String:v] ?: @"" : @"");
}

// The app in front or not (@hostapi.set_app_state): 1 while a window of the run is shown (not hidden, minimized or
// covered: any of them, the first put away and another open is shown), | 2 while one shown is also the active app's key
// window; told as any of that changes, and only then.
static void (*state_cb)(int32_t);
void mb_host_set_app_state(void (*f)(int32_t)) { state_cb = f; }
static int told_state = -1;
static uint64_t told_windows = UINT64_MAX;
// (no window shown: what drawing holds given back, the frame shown kept, and the glyphs' tables with the atlases
// (mb_text_trim, mb_render_trim), then the runtime's free memory; a frame after makes what it needs again)
static void trim_hidden(void) {
  trim_all_renders(displays_off());
  mb_text_trim();
  trim_pion_runtime();
}
// Whether a window not yet said to be seen is being brought out (held out of sight for its first frame, revealing,
// the first about to be shown, or brought out within MB_REVEAL_GRACE): the window server says so a little later
// (occlusion), and what it draws is not given back meanwhile. Looked at again once the grace is over. One that embedded
// surfaces are in is seen till then (window_is_seen).
static BOOL tell_state_again_owed;
static BOOL any_revealing(void) {
  if (displays_off()) return NO;
  CFTimeInterval now = MB_HOST_MEDIA_TIME(), until = 0;
  BOOL any = NO;
  for (NSNumber *k in win_slots) {
    MBWinSlot *slot = win_slots[k];
    NSWindow *w = slot.win;
    if (slot.embedded || !w || !w.isVisible || w.isMiniaturized) continue;
    if (slot.view.held || (slot.wid == 0 && window_to_show && !window_shown)) return YES;
    // (revealing till its first frame: looked at again too, as its grace ends, though nothing tells of it after)
    if (slot.revealing || slot.revealUntil > now) {
      any = YES;
      until = MAX(until, slot.revealUntil > now ? slot.revealUntil : now + 0.05);
    }
  }
  if (any && !tell_state_again_owed) {
    tell_state_again_owed = YES;
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)((until - now + 0.02) * NSEC_PER_SEC)),
                   dispatch_get_main_queue(), ^{
                     tell_state_again_owed = NO;
                     tell_state();
                   });
  }
  return any;
}
// Read the windows again when the grace ends: the order can change before its notification arrives.
static BOOL any_window_shown(int *key) {
  BOOL shown = NO;
  for (NSNumber *k in win_slots) {
    MBWinSlot *slot = win_slots[k];
    if (slot.overlay || !window_is_seen(slot.win)) continue;
    if (!key) return YES;
    shown = YES;
    if (slot.win.isKeyWindow) *key = 1;
  }
  return shown;
}

// Once per stretch out of sight, once more on display sleep (kept-warm windows too).
// Mark it first: a frame built away can ask for another frame as it lays the words out again.
static void trim_hidden_once(void) {
  cancel_hidden_trim();
  int target = displays_off() ? 2 : 1;
  if (hidden_trimmed_level >= target) return;
  hidden_trimmed_level = target;
  trim_hidden();
}

static void hidden_trim_due(uint64_t generation) {
  if (!hidden_trim_timer || generation != hidden_trim_generation) return;
  if (in_app_frame) {
    // A nested run loop can deliver either source while the frame still uses glyph keys.
    hidden_trim_after_frame = YES;
    return;
  }
  if (!win_slots.count || any_window_shown(NULL) || any_revealing()) {
    reset_hidden_trim();
    return;
  }
  trim_hidden_once();
}

// Keep the shared atlases through a brief cover or Space switch. The first hide sets the
// deadline. Further notifications neither move it nor start another timer after the trim.
#ifndef MB_HIDDEN_TRIM_GRACE
#define MB_HIDDEN_TRIM_GRACE 60.0
#endif
// The native test shortens the real one-shot without changing other main-queue timers.
static double hidden_trim_grace = MB_HIDDEN_TRIM_GRACE;
static uint64_t hidden_trim_leeway = 5 * NSEC_PER_SEC;
static void maybe_trim_hidden(void) {
  if (mac_terminated || !win_slots.count) return;
  if (displays_off()) {
    trim_hidden_once();
    return;
  }
  if (any_revealing()) {
    reset_hidden_trim();
    return;
  }
  if (hidden_trimmed_level || hidden_trim_timer) return;
  uint64_t generation = ++hidden_trim_generation;
  dispatch_block_t due = ^{ hidden_trim_due(generation); };
  dispatch_queue_t queue = dispatch_get_main_queue();
  hidden_trim_timer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, queue);
  if (!hidden_trim_timer) return;
  dispatch_source_set_event_handler(hidden_trim_timer, due);
  int64_t delay = (int64_t)(hidden_trim_grace * NSEC_PER_SEC);
  dispatch_source_set_timer(hidden_trim_timer, dispatch_time(DISPATCH_TIME_NOW, delay), DISPATCH_TIME_FOREVER,
                            hidden_trim_leeway);
  dispatch_activate(hidden_trim_timer);
  // Pressure can only advance a pending trim. Stop listening as soon as the wait ends.
  hidden_trim_pressure = dispatch_source_create(DISPATCH_SOURCE_TYPE_MEMORYPRESSURE, 0,
                                                DISPATCH_MEMORYPRESSURE_WARN | DISPATCH_MEMORYPRESSURE_CRITICAL, queue);
  if (hidden_trim_pressure) {
    dispatch_source_set_event_handler(hidden_trim_pressure, due);
    dispatch_activate(hidden_trim_pressure);
  }
}
static void tell_state_with_rebind(BOOL already_rebound) {
  // (the pointer held by a window out of focus, hidden, occluded, or with the app gone behind: let go of at once)
  mac_pointer_lock_sync();
  if (!win_slots.count) {
    reset_hidden_trim();
    return;
  }
  int was_shown = window_seen;
  int key = 0;
  int shown = any_window_shown(&key);
  window_seen = shown;
  if (shown) reset_hidden_trim();
  // Disarm the 0.25s wedged-link watchdog on any window that is currently hidden, minimized, or
  // occluded: macOS legitimately stops ticking hidden/occluded links, so leaving linkAskedAt armed
  // across occlusion would falsely trigger synchronous drawFrame recovery when the window returns.
  for (NSNumber *k in win_slots) {
    MBView *v = win_slots[k].view;
    if (v && !view_window_shown(v)) v.linkAskedAt = 0;
    embed_fallback_sync(v);
  }
  int front = shown && MB_APP_IS_ACTIVE() && key;
  if (shown && !was_shown && !already_rebound) rebind_all_links();
  if (!state_cb) {
    if (!shown) maybe_trim_hidden();
    else if (!was_shown) mb_host_request_frame();
    return;
  }
  // (told only as it changes: the same said again tells the app nothing, and draws nothing; but for which of its
  // windows is shown or in front, each window's own (op 8): focus gone from the first to a window beside it, the app
  // as a whole still in front, is told too, the same said again)
  uint64_t each = 0;
  int seen = 0;  // (a window shown whose one surface the host has hidden in it is none: slot_state_bits; what drawing
                 // holds is kept for it all the same, `shown`)
  for (NSNumber *k in win_slots) {
    MBWinSlot *slot = win_slots[k];
    if (slot.overlay) continue;
    int bits = slot_state_bits(slot);
    if (bits & 1) seen = 1;
    if (k.intValue >= 0 && k.intValue < MB_WINS) each |= (uint64_t)bits << (2 * k.intValue);
  }
  int s = seen | (seen && front ? 2 : 0);
  // (and the first put away or brought back, op 8's | 4: seen shown again by any way, it is out)
  if (first_put_away && !first_putting_away && win_slot_of(0) && (window_state_bits(win_slot_of(0).win) & 1))
    first_put_away = 0;
  static int told_put_away = -1;
  int put_away = first_put_away;
  BOOL changed = s != told_state || each != told_windows || put_away != told_put_away;
  if (changed) {
    told_state = s;
    told_windows = each;
    told_put_away = put_away;
    state_cb(s);
  }
  // (not shown: given back last, after the app was told and let go of what it holds of the window's (its images, its
  // touches), so nothing it does as it is told makes again what was given back; and not if a window was shown again
  // as it was told, tell_state told again inside it)
  if (!shown) {
    if (!window_seen) maybe_trim_hidden();
  } else if (changed) mb_host_request_frame();
}
static void tell_state(void) { tell_state_with_rebind(NO); }

// Words as the app sizes them (@hostapi.font_scale): the system's own size of words not followed here yet.
double mb_host_font_scale(void) { return 1.0; }
// What the app was started to be used with (@hostapi.native_pointing): a Mac's keyboard and mouse.
int32_t mb_host_native_pointing(void) { return 2; }
// Whether a keyboard is at hand (@hostapi.keyboard): a Mac's, always.
int32_t mb_host_keyboard(void) { return 1; }
// ---- the app's widgets for VoiceOver ----
// As Android's A11y.java and Windows' win_a11y.cpp give them: an element of each node the app told (a11y.pion's
// updates, @hostapi.a11y_tree: what changed, kept by its number; one whose node is gone is no element), under the
// view (those of no use of their own, flags v, left out: what they hold their holder's); its role by the node's, its
// label, value, help, state and frame on the screen. What is asked of it (press, a step up or down, words put in a
// field, focus, cancel) goes to the app on @hostapi.a11y_channel for its next frame.
// The app tells its widgets once something asked the view for them (VoiceOver, Voice Control, Accessibility
// Inspector): that first ask is answered at once, from the last frame (MB_OUTSIDE_A11Y), and asks for one. As they
// change, the layout, the focus, a title or a value is said changed. INVAR_A11Y_SELFCHECK=1 (host_contract.sh mac a11y): the view's elements walked as VoiceOver walks them once
// told, each said ("A11Y node <role> <label>"), words put in the field named "A11YCHECK field" and the button named
// "A11YCHECK press" pressed through them.

@interface MBA11yNode : NSObject
@property(nonatomic) int nid, parent, widget, controls, activeDescendant;
@property(nonatomic, copy) NSString *role, *flags, *label, *value, *help, *actions;
// aria-roledescription ("" its role's); aria-current ("" none), said as WebKit and Chromium say it: the AXARIACurrent
// attribute (exposed; not verified by a VoiceOver reading here)
@property(nonatomic, copy) NSString *roleDescription, *current;
// aria-haspopup ("" none), said as WebKit says it: AXHasPopup, and AXPopupValue its ARIA value
@property(nonatomic, copy) NSString *haspopup;
@property(nonatomic) NSRect rel;
@property(nonatomic) BOOL hasClip;
@property(nonatomic) NSRect clipRect;
@property(nonatomic) BOOL range;
@property(nonatomic) double low, at, high;
@property(nonatomic, strong) NSMutableArray<NSNumber *> *kids;
// what is selected, told with this node (a11y.pion's head: `selection`, `selected`): whether, where in its words
// (location NSNotFound: not known) and the words
@property(nonatomic) BOOL sel;
@property(nonatomic) NSRange selRange;
@property(nonatomic, copy) NSString *selText;
@end
@implementation MBA11yNode
@end

@interface MBA11yElement : NSAccessibilityElement
@property(nonatomic) int nid;
@property(nonatomic) int wid;
@property(nonatomic) uint64_t gen;
@end

static inline void a11y_win_restore(const int *back) { win_use(*back); }
#define A11Y_USE_WIN(w) \
  int _a11y_back __attribute__((cleanup(a11y_win_restore))) = win_active; \
  win_use(w)

static NSMutableDictionary<NSNumber *, MBA11yNode *> *a11y_nodes;
static NSMutableDictionary<NSNumber *, MBA11yElement *> *a11y_elements;
static int a11y_focus;
static int a11y_sel = -1;

// What VoiceOver reads of the window put in place kept by the one it was, that one's put back (win_use).
static void a11y_swap(MBWinSlot *from, MBWinSlot *to) {
  if (!from || !to) return;
  from.a11yNodes = a11y_nodes;
  from.a11yElements = a11y_elements;
  from.a11yFocus = a11y_focus;
  from.a11ySel = a11y_sel;
  a11y_nodes = to.a11yNodes;
  a11y_elements = to.a11yElements;
  a11y_focus = to.a11yFocus;
  a11y_sel = to.a11ySel;
}
static BOOL a11y_asked, a11y_selfcheck_done;
static BOOL a11y_answering;  // the app tells its widgets to what asked for them just now, not as they changed

static BOOL a11y_has(NSString *letters, unichar c) {
  return [letters rangeOfString:[NSString stringWithCharacters:&c length:1]].location != NSNotFound;
}

static BOOL a11y_intersect_clip(BOOL *has_clip, NSRect *clip, NSRect r) {
  if (!(r.size.width > 0.0 && r.size.height > 0.0)) return NO;
  if (*has_clip) {
    NSRect inter = NSIntersectionRect(*clip, r);
    if (NSIsEmptyRect(inter)) return NO;
    *clip = inter;
    return YES;
  }
  *has_clip = YES;
  *clip = r;
  return YES;
}

// Visible rect of node `n` in view coordinates after intersecting with the window viewport (node 0) and every clipping
// ancestor (`hasClip` or non-virtual `ScrollArea`). Returns NSZeroRect when clipped out or detached from root 0.
static NSRect a11y_visible_rect(MBA11yNode *n) {
  if (!n || !(n.rel.size.width > 0.0 && n.rel.size.height > 0.0)) return NSZeroRect;
  NSUInteger max_nodes = a11y_nodes.count;
  NSMutableArray<MBA11yNode *> *chain = [NSMutableArray arrayWithCapacity:16];
  NSMutableSet<NSNumber *> *seen = [NSMutableSet setWithCapacity:16];
  MBA11yNode *cur = n;
  while (cur && chain.count < max_nodes) {
    NSNumber *key = @(cur.nid);
    if ([seen containsObject:key]) break;
    [seen addObject:key];
    [chain addObject:cur];
    if (cur.nid == 0) break;
    cur = a11y_nodes[@(cur.parent)];
  }
  if (a11y_nodes[@0] && (chain.count == 0 || chain.lastObject.nid != 0)) return NSZeroRect;
  double ox = 0.0, oy = 0.0;
  BOOL has_clip = NO;
  NSRect clip = NSZeroRect;
  for (NSInteger i = (NSInteger)chain.count - 1; i >= 0; i--) {
    MBA11yNode *p = chain[(NSUInteger)i];
    double px = p.nid ? ox + p.rel.origin.x : 0.0;
    double py = p.nid ? oy + p.rel.origin.y : 0.0;
    if (p.nid == 0) {
      if (!a11y_intersect_clip(&has_clip, &clip, NSMakeRect(0.0, 0.0, p.rel.size.width, p.rel.size.height)))
        return NSZeroRect;
    }
    if (p.hasClip) {
      if (!a11y_intersect_clip(&has_clip, &clip, p.clipRect)) return NSZeroRect;
    } else if (p.nid != 0 && [p.role isEqualToString:@"ScrollArea"] && !a11y_has(p.flags, 'v')) {
      if (!a11y_intersect_clip(&has_clip, &clip, NSMakeRect(px, py, p.rel.size.width, p.rel.size.height)))
        return NSZeroRect;
    }
    ox = px;
    oy = py;
  }
  NSRect own = NSMakeRect(ox, oy, n.rel.size.width, n.rel.size.height);
  if (!a11y_intersect_clip(&has_clip, &clip, own)) return NSZeroRect;
  return clip;
}

// a node's words as its element's value has them: a static text's label, else its value
static BOOL a11y_static(MBA11yNode *n) { return [mb_a11y_role(n.role) isEqualToString:NSAccessibilityStaticTextRole]; }
static NSString *a11y_words_of(MBA11yNode *n) { return a11y_static(n) && n.label.length ? n.label : n.value; }

// what node `nid` holds as elements: those of no use of their own (flags v: what a column scrolls is held in) left out,
// what they hold in their place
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

// the element of node `nid`: none of one of no use of its own
static MBA11yElement *a11y_element(int nid) {
  MBA11yNode *n = a11y_nodes[@(nid)];
  if (!n || a11y_has(n.flags, 'v')) return nil;
  if (!a11y_elements) a11y_elements = [NSMutableDictionary dictionary];
  MBWinSlot *cur = win_slot_of(win_active);
  uint64_t cur_gen = cur ? cur.a11yGen : 0;
  MBA11yElement *e = a11y_elements[@(nid)];
  if (!e || e.gen != cur_gen) {
    e = [MBA11yElement new];
    e.nid = nid;
    e.wid = win_active;
    e.gen = cur_gen;
    a11y_elements[@(nid)] = e;
  }
  return e;
}

static NSArray *a11y_elements_of(NSArray<NSNumber *> *ids) {
  NSMutableArray *out = [NSMutableArray arrayWithCapacity:ids.count];
  for (NSNumber *n in ids) {
    MBA11yElement *e = a11y_element(n.intValue);
    if (e) [out addObject:e];
  }
  return out;
}

// Something asked for the widgets of the window in place: told at once where none are told yet, and from the next frame
// on. NO where that window is no longer there after, or its view no longer its own: whatever is in place then is not
// what was asked of, and is not to be read.
static BOOL a11y_ask_once(void) {
  if (a11y_asked && a11y_nodes.count) return YES;
  MBView *orig_view = the_view;
  int orig_wid = win_active;
  if (!a11y_asked) {
    a11y_asked = YES;
    if (win_slots.count > 0) {
      for_each_live_win_slot(^(NSNumber *k, MBWinSlot *slot) {
        (void)k;
        [slot.view requestFrame];
      });
    } else {
      [the_view requestFrame];
    }
  } else {
    MBWinSlot *cur = win_slot_of(win_active);
    if (!cur || !cur.hiddenByApp) [the_view requestFrame];
  }
  if (win_slots) {
    if (win_slot_of(orig_wid).view != orig_view) return NO;
    win_use(orig_wid);
  }
  // (none told yet: told now, as the last frame left them, to what waits for the answer; the frame asked for above
  // where the app cannot, one of its frames under way or none drawn)
  if (!a11y_nodes.count && !a11y_answering && outside_cb && !win_slot_of(orig_wid).hiddenByApp) {
    a11y_answering = YES;
    MBWinSlot *slot = win_slot_of(orig_wid);
    uint64_t gen = slot.a11yGen;
    outside_cb(MB_OUTSIDE_A11Y, orig_wid, 0);
    a11y_answering = NO;
    // (the app may have closed the window meanwhile, opened another by its number, or left another in place)
    if (win_slots) {
      MBWinSlot *now = win_slot_of(orig_wid);
      if (!now || now != slot || now.a11yGen != gen || now.view != orig_view) return NO;
      win_use(orig_wid);
    }
  }
  return YES;
}

static NSArray *a11y_top_elements(void) { return a11y_elements_of(a11y_shown_kids(0)); }

// Reverse paint-order tree hit-test from node `nid` at view point `p`: later children in `kids` are painted in front
// of earlier siblings, descendants in front of ancestors, and root viewport plus `hasClip` / non-virtual `ScrollArea`
// containers clip descendants to their viewport bounds. Virtual (`v`) nodes are traversed for their children only.
static int a11y_hit_node(int nid, double ox, double oy, NSPoint p,
                         BOOL has_clip, NSRect clip, NSUInteger depth) {
  if (depth >= a11y_nodes.count) return 0;
  MBA11yNode *n = a11y_nodes[@(nid)];
  if (!n) return 0;
  double nx = n.nid ? ox + n.rel.origin.x : 0.0;
  double ny = n.nid ? oy + n.rel.origin.y : 0.0;
  double nx1 = nx + n.rel.size.width;
  double ny1 = ny + n.rel.size.height;
  BOOL next_clip = has_clip;
  NSRect nclip = clip;
  BOOL clipped = NO;
  if (n.nid == 0) {
    if (!a11y_intersect_clip(&next_clip, &nclip, NSMakeRect(0.0, 0.0, n.rel.size.width, n.rel.size.height)))
      return 0;
    clipped = YES;
  }
  if (n.hasClip) {
    if (!a11y_intersect_clip(&next_clip, &nclip, n.clipRect)) return 0;
    clipped = YES;
  } else if (n.nid != 0 && [n.role isEqualToString:@"ScrollArea"] && !a11y_has(n.flags, 'v')) {
    if (!a11y_intersect_clip(&next_clip, &nclip, NSMakeRect(nx, ny, n.rel.size.width, n.rel.size.height)))
      return 0;
    clipped = YES;
  }
  if (clipped && !NSPointInRect(p, nclip)) return 0;
  for (NSInteger i = (NSInteger)n.kids.count - 1; i >= 0; i--) {
    int hit = a11y_hit_node(n.kids[(NSUInteger)i].intValue, nx, ny, p, next_clip, nclip, depth + 1);
    if (hit) return hit;
  }
  if (!n.nid || a11y_has(n.flags, 'v')) return 0;
  if (has_clip && !NSPointInRect(p, clip)) return 0;
  if (p.x >= nx && p.y >= ny && p.x < nx1 && p.y < ny1) return n.nid;
  return 0;
}

static id a11y_hit(NSPoint screen) {
  if (!the_view.window) return nil;
  NSPoint p = [the_view convertPoint:[the_view.window convertPointFromScreen:screen] fromView:nil];
  if (!a11y_nodes[@0]) return nil;
  int best = a11y_hit_node(0, 0.0, 0.0, p, NO, NSZeroRect, 0);
  return best ? a11y_element(best) : nil;
}

static int a11y_effective_focus(void) {
  if (!a11y_focus) return 0;
  MBA11yNode *foc = a11y_nodes[@(a11y_focus)];
  if (foc && foc.activeDescendant > 0 && a11y_nodes[@(foc.activeDescendant)]) {
    return foc.activeDescendant;
  }
  return a11y_focus;
}

static id a11y_focused_element(void) {
  int ef = a11y_effective_focus();
  return ef ? a11y_element(ef) : nil;
}

// the node told with what is selected (a11y.pion's head: one at a time), -1 none: as mb_host_a11y_tree kept it
static int a11y_sel_node(void) {
  return a11y_sel >= 0 && a11y_nodes[@(a11y_sel)].sel ? a11y_sel : -1;
}

// Words selected before the widgets are told (or the view told none of its own): the app's words selected
// (@hostapi.selected_text), the view's
@interface MBA11ySelectedWords : NSAccessibilityElement
@property(nonatomic) int wid;
@property(nonatomic) uint64_t gen;
@end
@implementation MBA11ySelectedWords
// (its window's, while it is the one its window holds; else nothing)
- (MBWinSlot *)slot {
  MBWinSlot *slot = win_slot_of(self.wid);
  return slot && slot.a11yGen != 0 && slot.a11yGen == self.gen && slot.a11ySelWords == self ? slot : nil;
}
- (NSString *)words { return self.slot.selectedText ?: @""; }
- (BOOL)isAccessibilityElement { return self.slot != nil; }
- (NSAccessibilityRole)accessibilityRole { return self.slot ? NSAccessibilityGroupRole : nil; }
- (id)accessibilityParent { return mb_a11y_holder(self.slot.view); }
- (NSRect)accessibilityFrame {
  NSView *v = self.slot.view;
  return v.window ? [v.window convertRectToScreen:[v convertRect:v.bounds toView:nil]] : NSZeroRect;
}
// (its words are the words selected, all of them selected)
- (id)accessibilityValue { return self.slot ? self.words : nil; }
- (NSString *)accessibilitySelectedText { return self.slot ? self.words : nil; }
- (NSRange)accessibilitySelectedTextRange {
  return self.slot ? NSMakeRange(0, self.words.length) : NSMakeRange(NSNotFound, 0);
}
- (NSArray<NSValue *> *)accessibilitySelectedTextRanges {
  return self.slot ? @[ [NSValue valueWithRange:NSMakeRange(0, self.words.length)] ] : nil;
}
- (NSInteger)accessibilityNumberOfCharacters { return (NSInteger)self.words.length; }
- (NSRange)accessibilityVisibleCharacterRange {
  return self.slot ? NSMakeRange(0, self.words.length) : NSMakeRange(NSNotFound, 0);
}
@end

// What the system's focused element is (MBView's accessibilityFocusedUIElement): the focus's (`focused`), but where
// words are selected and the focus does not hold them (a page's words picked while a field keeps the focus, or nothing
// focused), the element told with them, so that what reads the focused element's selected text finds them; before
// the widgets are told, the app's words selected in an element of their own.
static id a11y_selection_focus(int wid, id focused) {
  int sn = a11y_sel_node();
  if (sn >= 0) {
    MBA11yNode *n = a11y_nodes[@(sn)];
    if (n.selText.length && (!focused || sn != a11y_effective_focus())) return a11y_element(sn) ?: focused;
    return focused;
  }
  MBWinSlot *slot = win_slot_of(wid);
  if (!focused && !a11y_nodes[@0] && slot.selectedText.length && slot.a11yGen) {
    MBA11ySelectedWords *e = slot.a11ySelWords;
    if (![e isKindOfClass:MBA11ySelectedWords.class] || e.gen != slot.a11yGen) {
      e = [MBA11ySelectedWords new];
      e.wid = wid;
      e.gen = slot.a11yGen;
      slot.a11ySelWords = e;
    }
    return e;
  }
  return focused;
}

// what is asked of the node's widget, posted to the app (`text`: the words a set_text puts in it)
static void a11y_ask(MBA11yNode *n, NSString *action, NSString *text) {
  if (!n || !n.widget) return;
  NSMutableDictionary *m = [@{@"id" : @(n.widget), @"action" : action} mutableCopy];
  if (win_active > 0) m[@"wid"] = @(win_active);
  if (text) m[@"text"] = text;
  NSData *json = [NSJSONSerialization dataWithJSONObject:m options:0 error:nil];
  if (json) mb_post("a11y", (const char *)json.bytes, json.length, NULL, 0);
}

@implementation MBA11yElement
- (MBA11yNode *)node {
  if (win_slots) {
    MBWinSlot *slot = win_slot_of(self.wid);
    if (!slot || slot.a11yGen == 0 || slot.a11yGen != self.gen) return nil;
  }
  // (its node's as long as it is the one kept for it: once let go, never again, whatever its number is given to)
  return a11y_elements[@(self.nid)] == self ? a11y_nodes[@(self.nid)] : nil;
}
- (BOOL)isAccessibilityElement {
  A11Y_USE_WIN(self.wid);
  return self.node != nil;
}
- (NSAccessibilityRole)accessibilityRole {
  A11Y_USE_WIN(self.wid);
  MBA11yNode *n = self.node;
  if (!n) return nil;
  return mb_a11y_role(n.role);
}
- (NSAccessibilitySubrole)accessibilitySubrole {
  A11Y_USE_WIN(self.wid);
  MBA11yNode *n = self.node;
  return n ? mb_a11y_subrole(n.role) : nil;
}
- (NSString *)accessibilityRoleDescription {
  A11Y_USE_WIN(self.wid);
  MBA11yNode *n = self.node;
  if (n.roleDescription.length) return n.roleDescription;
  return NSAccessibilityRoleDescription(self.accessibilityRole, self.accessibilitySubrole);
}
- (NSString *)accessibilityLabel {
  A11Y_USE_WIN(self.wid);
  MBA11yNode *n = self.node;
  // (static text says its words as its value)
  if (!n || [self.accessibilityRole isEqualToString:NSAccessibilityStaticTextRole]) return nil;
  return n.label.length ? n.label : nil;
}
- (id)accessibilityValue {
  A11Y_USE_WIN(self.wid);
  MBA11yNode *n = self.node;
  if (!n) return nil;
  if (a11y_has(n.flags, 'c')) return @(a11y_has(n.flags, 'C') ? 1 : a11y_has(n.flags, 'M') ? 2 : 0);
  if ([n.role isEqualToString:@"Radio"] || [n.role isEqualToString:@"Tab"]) return @(a11y_has(n.flags, 's') ? 1 : 0);
  if (n.range) return @(n.at);
  if ([self.accessibilityRole isEqualToString:NSAccessibilityStaticTextRole]) return n.label.length ? n.label : n.value;
  return n.value.length ? n.value : nil;
}
- (id)accessibilityMinValue {
  A11Y_USE_WIN(self.wid);
  return self.node.range ? @(self.node.low) : nil;
}
- (id)accessibilityMaxValue {
  A11Y_USE_WIN(self.wid);
  return self.node.range ? @(self.node.high) : nil;
}
- (NSString *)accessibilityValueDescription {
  A11Y_USE_WIN(self.wid);
  MBA11yNode *n = self.node;
  if (!n || !n.range || !n.value.length) return nil;
  return n.value;
}
- (NSArray *)accessibilityLinkedUIElements {
  A11Y_USE_WIN(self.wid);
  MBA11yNode *n = self.node;
  if (!n || !n.controls) return nil;
  id target = a11y_element(n.controls);
  return target ? @[target] : nil;
}
- (NSString *)accessibilityHelp {
  A11Y_USE_WIN(self.wid);
  NSString *h = self.node.help;
  return h.length ? h : nil;
}
- (BOOL)isAccessibilityEnabled {
  A11Y_USE_WIN(self.wid);
  MBA11yNode *n = self.node;
  return n ? !a11y_has(n.flags, 'd') : NO;
}
- (BOOL)isAccessibilityFocused {
  A11Y_USE_WIN(self.wid);
  int ef = a11y_effective_focus();
  return self.node != nil && ef != 0 && self.nid == ef;
}
- (BOOL)isAccessibilitySelected {
  A11Y_USE_WIN(self.wid);
  MBA11yNode *n = self.node;
  return n ? a11y_has(n.flags, 's') : NO;
}
// aria-current, as WebKit and Chromium tell it (AppKit has no property of it): the AXARIACurrent attribute, its ARIA
// value ("page", "step", "location", "date", "time", "true"), listed where the node says one
- (NSArray<NSAccessibilityAttributeName> *)accessibilityAttributeNames {
  A11Y_USE_WIN(self.wid);
  NSArray *names = [super accessibilityAttributeNames];
  MBA11yNode *n = self.node;
  if (n.current.length && ![names containsObject:@"AXARIACurrent"]) names = [names arrayByAddingObject:@"AXARIACurrent"];
  if (n.haspopup.length && ![names containsObject:@"AXHasPopup"])
    names = [names arrayByAddingObjectsFromArray:@[ @"AXHasPopup", @"AXPopupValue" ]];
  return names;
}
- (id)accessibilityAttributeValue:(NSAccessibilityAttributeName)attribute {
  A11Y_USE_WIN(self.wid);
  if ([attribute isEqualToString:@"AXARIACurrent"]) {
    MBA11yNode *n = self.node;
    return n.current.length ? n.current : nil;
  }
  if ([attribute isEqualToString:@"AXHasPopup"]) {
    MBA11yNode *n = self.node;
    return n.haspopup.length ? @YES : nil;
  }
  if ([attribute isEqualToString:@"AXPopupValue"]) {
    MBA11yNode *n = self.node;
    return n.haspopup.length ? n.haspopup : nil;
  }
  return [super accessibilityAttributeValue:attribute];
}
- (BOOL)isAccessibilityExpanded {
  A11Y_USE_WIN(self.wid);
  MBA11yNode *n = self.node;
  return n ? a11y_has(n.flags, 'E') : NO;
}
- (NSRect)accessibilityFrame {
  A11Y_USE_WIN(self.wid);
  MBA11yNode *n = self.node;
  if (!n || !the_view.window) return NSZeroRect;
  NSRect r = a11y_visible_rect(n);
  if (NSIsEmptyRect(r)) return NSZeroRect;
  return [the_view.window convertRectToScreen:[the_view convertRect:r toView:nil]];
}
- (id)accessibilityParent {
  A11Y_USE_WIN(self.wid);
  MBA11yNode *n = self.node;
  if (!n) return nil;
  int p = a11y_shown_holder(n);
  return (p ? a11y_element(p) : nil) ?: mb_a11y_holder(the_view);
}
- (NSArray *)accessibilityChildren {
  A11Y_USE_WIN(self.wid);
  if (!self.node) return @[];
  return a11y_elements_of(a11y_shown_kids(self.nid));
}
// a table's rows, and a table's or a row's header cells, as AppKit asks a table for them (its kids said so)
- (NSArray *)a11y_kids_said:(NSString *)role {
  A11Y_USE_WIN(self.wid);
  if (!self.node) return @[];
  NSMutableArray *out = [NSMutableArray array];
  for (NSNumber *k in a11y_shown_kids(self.nid)) {
    MBA11yNode *kid = a11y_nodes[k];
    MBA11yElement *e = [kid.role isEqualToString:role] ? a11y_element(k.intValue) : nil;
    if (e) [out addObject:e];
  }
  return out;
}
- (NSArray *)accessibilityRows {
  A11Y_USE_WIN(self.wid);
  NSString *r = self.node.role;
  if ([r isEqualToString:@"Tree"]) return [self a11y_kids_said:@"TreeItem"];
  return [r isEqualToString:@"Table"] || [r isEqualToString:@"Grid"] ? [self a11y_kids_said:@"Row"] : nil;
}
- (NSArray *)accessibilityColumnHeaderUIElements {
  A11Y_USE_WIN(self.wid);
  NSString *r = self.node.role;
  if ([r isEqualToString:@"Row"]) return [self a11y_kids_said:@"ColumnHeader"];
  if (![r isEqualToString:@"Table"] && ![r isEqualToString:@"Grid"]) return nil;
  NSMutableArray *out = [NSMutableArray array];
  for (MBA11yElement *row in [self a11y_kids_said:@"Row"]) [out addObjectsFromArray:[row a11y_kids_said:@"ColumnHeader"]];
  return out;
}
// what is selected, told with this node (a11y.pion's head): the words, where in its words (UTF-16), how many there are
// (which are shown is not said: how far a field is scrolled is not told); nothing of a node not told with it
// (its words, as its value has them: a static text's label, else its value; a field's what is typed in it, none where
// it is empty, never its label. As many at least as where it is selected says: a secret field tells no words)
- (NSUInteger)a11y_word_count {
  MBA11yNode *n = self.node;
  NSUInteger held = a11y_words_of(n).length;
  return MAX(held, n.selRange.location == NSNotFound ? n.selText.length : NSMaxRange(n.selRange));
}
- (NSString *)accessibilitySelectedText {
  A11Y_USE_WIN(self.wid);
  MBA11yNode *n = self.node;
  return n.sel ? n.selText : nil;
}
- (NSRange)accessibilitySelectedTextRange {
  A11Y_USE_WIN(self.wid);
  MBA11yNode *n = self.node;
  return n.sel ? n.selRange : NSMakeRange(NSNotFound, 0);
}
- (NSArray<NSValue *> *)accessibilitySelectedTextRanges {
  A11Y_USE_WIN(self.wid);
  MBA11yNode *n = self.node;
  return n.sel && n.selRange.location != NSNotFound ? @[ [NSValue valueWithRange:n.selRange] ] : nil;
}
- (NSInteger)accessibilityNumberOfCharacters {
  A11Y_USE_WIN(self.wid);
  MBA11yNode *n = self.node;
  return n.sel ? (NSInteger)[self a11y_word_count] : 0;
}
// what may be asked of it: what its node takes
- (BOOL)isAccessibilitySelectorAllowed:(SEL)sel {
  A11Y_USE_WIN(self.wid);
  MBA11yNode *n = self.node;
  if (!n) return NO;
  if (sel == @selector(accessibilityPerformPress)) return a11y_has(n.actions, 'a');
  if (sel == @selector(accessibilityPerformIncrement)) return a11y_has(n.actions, 'i');
  if (sel == @selector(accessibilityPerformDecrement)) return a11y_has(n.actions, 'd');
  if (sel == @selector(accessibilityPerformCancel)) return a11y_has(n.actions, 'x');
  if (sel == @selector(setAccessibilityValue:)) return a11y_has(n.actions, 't');
  if (sel == @selector(setAccessibilityFocused:)) return a11y_has(n.actions, 'f');
  if (sel == @selector(setAccessibilityExpanded:)) return a11y_has(n.actions, 'e') || a11y_has(n.actions, 'c');
  if (sel == @selector(accessibilitySelectedText) || sel == @selector(accessibilityNumberOfCharacters)) return n.sel;
  if (sel == @selector(accessibilityVisibleCharacterRange)) return NO;
  // (where not known, no range: what reads it takes the words alone, never an empty range for none selected)
  if (sel == @selector(accessibilitySelectedTextRange) || sel == @selector(accessibilitySelectedTextRanges))
    return n.sel && n.selRange.location != NSNotFound;
  return [super isAccessibilitySelectorAllowed:sel];
}
- (BOOL)accessibilityPerformPress {
  A11Y_USE_WIN(self.wid);
  MBA11yNode *n = self.node;
  if (!n || !a11y_has(n.actions, 'a')) return NO;
  a11y_ask(n, @"activate", nil);
  return YES;
}
- (BOOL)accessibilityPerformIncrement {
  A11Y_USE_WIN(self.wid);
  MBA11yNode *n = self.node;
  if (!n || !a11y_has(n.actions, 'i')) return NO;
  a11y_ask(n, @"increment", nil);
  return YES;
}
- (BOOL)accessibilityPerformDecrement {
  A11Y_USE_WIN(self.wid);
  MBA11yNode *n = self.node;
  if (!n || !a11y_has(n.actions, 'd')) return NO;
  a11y_ask(n, @"decrement", nil);
  return YES;
}
- (BOOL)accessibilityPerformCancel {
  A11Y_USE_WIN(self.wid);
  MBA11yNode *n = self.node;
  if (!n || !a11y_has(n.actions, 'x')) return NO;
  a11y_ask(n, @"dismiss", nil);
  return YES;
}
- (void)setAccessibilityValue:(id)v {
  A11Y_USE_WIN(self.wid);
  MBA11yNode *n = self.node;
  if (n && a11y_has(n.actions, 't') && [v isKindOfClass:NSString.class]) a11y_ask(n, @"set_text", v);
}
- (void)setAccessibilityFocused:(BOOL)f {
  A11Y_USE_WIN(self.wid);
  MBA11yNode *n = self.node;
  if (n && f && a11y_has(n.actions, 'f')) a11y_ask(n, @"focus", nil);
}
- (void)setAccessibilityExpanded:(BOOL)e {
  A11Y_USE_WIN(self.wid);
  MBA11yNode *n = self.node;
  if (!n || e == a11y_has(n.flags, 'E')) return;
  a11y_ask(n, e ? (a11y_has(n.actions, 'e') ? @"expand" : @"activate") : (a11y_has(n.actions, 'c') ? @"collapse" : @"activate"), nil);
}
@end

// INVAR_A11Y_SELFCHECK (see above): the elements as VoiceOver walks them, and the field and the button used through them
static void a11y_walk(NSArray *els, int depth, MBA11yElement **field, MBA11yElement **button) {
  for (MBA11yElement *e in els) {
    NSString *name = e.accessibilityLabel ?: ([e.accessibilityValue isKindOfClass:NSString.class] ? e.accessibilityValue : @"");
    printf("A11Y node %s %s\n", e.accessibilityRole.UTF8String, name.UTF8String);
    if ([e.node.label isEqualToString:@"A11YCHECK field"]) *field = e;
    if ([e.node.label isEqualToString:@"A11YCHECK press"]) *button = e;
    a11y_walk(e.accessibilityChildren, depth + 1, field, button);
  }
}
static void a11y_selfcheck(void) {
  MBA11yElement *field = nil, *button = nil;
  a11y_walk(the_view.accessibilityChildren, 0, &field, &button);
  if (!field || !button) return;
  a11y_selfcheck_done = YES;
  printf("A11Y field %s settable %d\n", field.accessibilityRole.UTF8String,
         [field isAccessibilitySelectorAllowed:@selector(setAccessibilityValue:)]);
  fflush(stdout);
  [field setAccessibilityValue:@"written by a reader"];
  [button accessibilityPerformPress];
}

// Whether something reads the widgets out (@hostapi.a11y_on): something asked the view for them (a self-check's run:
// asked from the start, as VoiceOver asks the view)
int32_t mb_host_a11y_on(void) {
  static int a11y_selfcheck_env = -1;
  if (!a11y_asked) {
    if (a11y_selfcheck_env < 0) a11y_selfcheck_env = invar_getenv("INVAR_A11Y_SELFCHECK") ? 1 : 0;
    if (a11y_selfcheck_env) (void)a11y_ask_once();
  }
  return a11y_asked ? 1 : 0;
}

@interface MBVoiceOverObserver : NSObject
@end
@implementation MBVoiceOverObserver
- (void)observeValueForKeyPath:(NSString *)keyPath
                      ofObject:(id)object
                        change:(NSDictionary<NSKeyValueChangeKey, id> *)change
                       context:(void *)context {
  (void)keyPath;
  (void)object;
  (void)change;
  (void)context;
  atomic_store_explicit(&cached_voiceover, -1, memory_order_relaxed);
  dispatch_async(dispatch_get_main_queue(), ^{
    mb_host_request_frame();
  });
}
@end
static MBVoiceOverObserver *voiceover_observer = nil;

// Whether VoiceOver is actually running (screen_reader_on): unlike mb_host_a11y_on, not set by
// non-screen-reader AX clients (window managers, launchers). Observes voiceOverEnabled to trigger a frame on toggle.
int32_t mb_host_screen_reader_on(void) {
  if (!voiceover_observer) {
    voiceover_observer = [MBVoiceOverObserver new];
    [[NSWorkspace sharedWorkspace] addObserver:voiceover_observer
                                    forKeyPath:@"voiceOverEnabled"
                                       options:0
                                       context:NULL];
    mac_install_settings_active_observer();
  }
  int cached = atomic_load_explicit(&cached_voiceover, memory_order_relaxed);
  if (cached >= 0) return cached;
  int on = [[NSWorkspace sharedWorkspace] isVoiceOverEnabled] ? 1 : 0;
  atomic_store_explicit(&cached_voiceover, on, memory_order_relaxed);
  return on;
}

// What the widgets are now (@hostapi.a11y_tree): an update of them (a11y.pion's head: the nodes that changed, each
// whole, and the focus), kept; one in nothing that holds it gone with what it holds; what reads them told what changed
void mb_host_a11y_tree(moonbit_string_t s) {
  NSString *all = mb_ns_from_string(s);
  NSArray<NSString *> *lines = [all componentsSeparatedByString:@"\n"];
  NSArray<NSString *> *head = [lines.firstObject componentsSeparatedByString:@"\x1f"];
  if (head.count < 3 || ![head[0] isEqualToString:@"T"]) return;
  BOOL full = [head[1] isEqualToString:@"1"];
  int focus = head[2].intValue;
  if (!a11y_nodes) a11y_nodes = [NSMutableDictionary dictionary];
  // (told whole again: what is new said by what each was, and the elements still told kept, as what reads them holds
  // them)
  NSMutableDictionary<NSNumber *, MBA11yNode *> *before = a11y_nodes;
  BOOL told_before = before.count > 0;
  if (full) {
    a11y_nodes = [NSMutableDictionary dictionary];
    a11y_sel = -1;
  }
  NSMutableArray<MBA11yNode *> *told = [NSMutableArray array];
  NSMutableSet<NSNumber *> *held = [NSMutableSet set];
  NSMutableArray<NSNumber *> *let_go = [NSMutableArray array];
  NSMutableArray<MBA11yNode *> *titled = [NSMutableArray array], *valued = [NSMutableArray array],
                          *selmoved = [NSMutableArray array];
  // (those whose element is another from here on: of another widget, or shown where it was not)
  NSMutableSet<NSNumber *> *anew = [NSMutableSet set];
  int prev_eff_focus = a11y_focus;
  if (a11y_focus) {
    MBA11yNode *pf = before[@(a11y_focus)];
    if (pf && pf.activeDescendant > 0 && before[@(pf.activeDescendant)]) prev_eff_focus = pf.activeDescendant;
  }
  BOOL shape = !told_before;
  for (NSUInteger i = 1; i < lines.count; i++) {
    NSArray<NSString *> *f = [lines[i] componentsSeparatedByString:@"\x1f"];
    if (f.count < 17 || ![f[0] isEqualToString:@"N"]) continue;
    MBA11yNode *n = [MBA11yNode new];
    n.nid = f[1].intValue, n.role = f[2], n.flags = f[3];
    n.rel = NSMakeRect(f[4].doubleValue, f[5].doubleValue, f[6].doubleValue, f[7].doubleValue);
    n.label = mb_a11y_unescape(f[8]), n.value = mb_a11y_unescape(f[9]), n.help = mb_a11y_unescape(f[10]);
    n.range = f[12].length > 0;
    n.low = f[11].doubleValue, n.at = f[12].doubleValue, n.high = f[13].doubleValue;
    n.actions = f[14], n.widget = f[15].intValue;
    n.kids = [NSMutableArray array];
    if (f[16].length)
      for (NSString *k in [f[16] componentsSeparatedByString:@","]) [n.kids addObject:@(k.intValue)];
    n.controls = f.count > 17 ? f[17].intValue : 0;
    n.activeDescendant = f.count > 18 ? f[18].intValue : 0;
    if (f.count > 19 && f[19].length) {
      NSArray<NSString *> *cs = [f[19] componentsSeparatedByString:@","];
      n.hasClip = YES;
      if (cs.count == 4) {
        double cx = cs[0].doubleValue, cy = cs[1].doubleValue, cw = cs[2].doubleValue, ch = cs[3].doubleValue;
        if (isfinite(cx) && isfinite(cy) && isfinite(cw) && isfinite(ch) && cw >= 0.0 && ch >= 0.0) {
          n.clipRect = NSMakeRect(cx, cy, cw, ch);
        } else {
          n.clipRect = NSZeroRect;
        }
      } else {
        n.clipRect = NSZeroRect;
      }
    }
    n.roleDescription = f.count > 20 ? mb_a11y_unescape(f[20]) : @"";
    n.current = f.count > 21 ? f[21] : @"";
    n.haspopup = f.count > 22 ? f[22] : @"";
    n.sel = f.count > 24;
    n.selRange = NSMakeRange(NSNotFound, 0);
    n.selText = @"";
    if (n.sel) {
      NSArray<NSString *> *r = [f[23] componentsSeparatedByString:@","];
      if (r.count == 2) n.selRange = NSMakeRange((NSUInteger)MAX(0, r[0].intValue), (NSUInteger)MAX(0, r[1].intValue));
      n.selText = mb_a11y_unescape(f[24]);
    }
    MBA11yNode *o = before[@(n.nid)];
    if (o) {
      n.parent = o.parent;
      // (what is still held taken out below; told whole, what is not told is gone as it is)
      if (!full) [let_go addObjectsFromArray:o.kids];
      BOOL shown = !a11y_has(n.flags, 'v');
      if (shown != !a11y_has(o.flags, 'v') || o.widget != n.widget) {
        [a11y_elements removeObjectForKey:@(n.nid)];
        if (shown) [anew addObject:@(n.nid)];
        shape = YES;
      }
      if (![o.kids isEqualToArray:n.kids] || !NSEqualRects(o.rel, n.rel) || o.hasClip != n.hasClip ||
          !NSEqualRects(o.clipRect, n.clipRect))
        shape = YES;
      // (as they are read: a static text's words its value, it has no title)
      if (!a11y_static(n) && ![o.label isEqualToString:n.label]) [titled addObject:n];
      if (![a11y_words_of(o) isEqualToString:a11y_words_of(n)] || ![o.flags isEqualToString:n.flags] || o.at != n.at ||
          o.controls != n.controls || o.activeDescendant != n.activeDescendant || ![o.current isEqualToString:n.current] ||
          ![o.haspopup isEqualToString:n.haspopup] ||
          ![o.roleDescription isEqualToString:n.roleDescription])
        [valued addObject:n];
      if (o.sel != n.sel || !NSEqualRanges(o.selRange, n.selRange) || ![o.selText ?: @"" isEqualToString:n.selText])
        [selmoved addObject:n];
    } else {
      shape = YES;
      if (n.sel) [selmoved addObject:n];
    }
    a11y_nodes[@(n.nid)] = n;
    [told addObject:n];
    // (the one told with what is selected: the last told with it; one told without it no longer)
    if (n.sel) a11y_sel = n.nid;
    else if (n.nid == a11y_sel) a11y_sel = -1;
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
    [let_go addObjectsFromArray:n.kids];
    [a11y_nodes removeObjectForKey:k];
    [a11y_elements removeObjectForKey:k];
    if (k.intValue == a11y_sel) a11y_sel = -1;
  }
  if (full)
    for (NSNumber *k in a11y_elements.allKeys)
      if (!a11y_nodes[k]) [a11y_elements removeObjectForKey:k];
  if (a11y_asked && told_before) {
    for (MBA11yNode *n in titled)
      if (a11y_elements[@(n.nid)]) NSAccessibilityPostNotification(a11y_elements[@(n.nid)], NSAccessibilityTitleChangedNotification);
    for (MBA11yNode *n in valued)
      if (a11y_elements[@(n.nid)]) NSAccessibilityPostNotification(a11y_elements[@(n.nid)], NSAccessibilityValueChangedNotification);
  }
  // (what is selected moved: said of the element it is told with now, else of the one it was, else of the view)
  // (those that lost it said first, then the one that has it)
  if (a11y_asked && told_before)
    for (int pass = 0; pass < 2; pass++)
      for (MBA11yNode *n in selmoved) {
        if (n.sel != (pass == 1)) continue;
        if (a11y_has(n.flags, 'v')) continue;
        id e = a11y_elements[@(n.nid)] ?: (n.sel ? a11y_element(n.nid) : nil);
        NSAccessibilityPostNotification(e ?: mb_a11y_holder(the_view), NSAccessibilitySelectedTextChangedNotification);
      }
  if (a11y_asked && shape && !a11y_answering)
    NSAccessibilityPostNotification(mb_a11y_holder(the_view), NSAccessibilityLayoutChangedNotification);
  a11y_focus = focus;
  int next_eff_focus = focus;
  if (focus) {
    MBA11yNode *nf = a11y_nodes[@(focus)];
    if (nf && nf.activeDescendant > 0 && a11y_nodes[@(nf.activeDescendant)]) next_eff_focus = nf.activeDescendant;
  }
  if (a11y_asked && !a11y_answering && next_eff_focus && a11y_element(next_eff_focus) &&
      (next_eff_focus != prev_eff_focus || [anew containsObject:@(next_eff_focus)]))
    NSAccessibilityPostNotification(a11y_element(next_eff_focus), NSAccessibilityFocusedUIElementChangedNotification);
  if (invar_getenv("INVAR_A11Y_SELFCHECK") && !a11y_selfcheck_done) dispatch_async(dispatch_get_main_queue(), ^{
      a11y_selfcheck();
    });
}

@interface MBAppearanceObserver : NSObject
@end
@implementation MBAppearanceObserver
- (void)observeValueForKeyPath:(NSString *)keyPath
                      ofObject:(id)object
                        change:(NSDictionary<NSKeyValueChangeKey, id> *)change
                       context:(void *)context {
  (void)keyPath;
  (void)object;
  (void)change;
  (void)context;
  atomic_store_explicit(&cached_system_dark, -1, memory_order_relaxed);
  dispatch_async(dispatch_get_main_queue(), ^{
    mb_host_request_frame();
  });
}
@end
static MBAppearanceObserver *appearance_observer = nil;

// Fall back to NSUserDefaults "AppleInterfaceStyle" before [NSApplication sharedApplication] initializes NSApp.
int32_t mb_host_system_dark(void) {
  if (!NSApp) {
    NSString *style = [[NSUserDefaults standardUserDefaults] stringForKey:@"AppleInterfaceStyle"];
    return (style && [style caseInsensitiveCompare:@"Dark"] == NSOrderedSame) ? 1 : 0;
  }
  if (!appearance_observer) {
    appearance_observer = [MBAppearanceObserver new];
    [NSApp addObserver:appearance_observer
            forKeyPath:@"effectiveAppearance"
               options:0
               context:NULL];
    mac_install_settings_active_observer();
  }
  int cached = atomic_load_explicit(&cached_system_dark, memory_order_relaxed);
  if (cached >= 0) return cached;
  NSAppearance *app = NSApp.effectiveAppearance;
  if (app) {
    static NSArray<NSAppearanceName> *dark_names = nil;
    static dispatch_once_t dark_names_once;
    dispatch_once(&dark_names_once, ^{
      dark_names = @[ NSAppearanceNameAqua, NSAppearanceNameDarkAqua ];
    });
    NSAppearanceName n = [app bestMatchFromAppearancesWithNames:dark_names];
    int dark = [n isEqualToString:NSAppearanceNameDarkAqua] ? 1 : 0;
    atomic_store_explicit(&cached_system_dark, dark, memory_order_relaxed);
    return dark;
  }
  NSString *style = [[NSUserDefaults standardUserDefaults] stringForKey:@"AppleInterfaceStyle"];
  return (style && [style caseInsensitiveCompare:@"Dark"] == NSOrderedSame) ? 1 : 0;
}

// Sharing out (@hostapi.share): the system's sharing picker over the window, the words or the file (kept in a unique
// folder in the temporary directory, including 0-byte files and dotfiles). Nothing comes in on macOS but, for scripted
// runs, the files INVAR_SHARE_FILES names (paths split by |) once.
static int32_t present_share_item(id item, BOOL isFile) {
  MBView *v = the_view;
  NSSharingServicePicker *picker = [[NSSharingServicePicker alloc] initWithItems:@[ item ]];
  NSRect r = v.bounds;
  [picker showRelativeToRect:NSMakeRect(NSMidX(r) - 1, NSMidY(r) - 1, 2, 2) ofView:v preferredEdge:NSRectEdgeMinY];
  fprintf(stdout, "share: %s to the system's sharing picker\n", isFile ? "a file" : "words");
  fflush(stdout);
  return 1;
}

int32_t mb_host_share_begin(moonbit_string_t name, moonbit_string_t mime) {
  (void)mime;
  NSString *rawName = mb_ns_from_string(name);
  if (!the_view || !rawName.length) return 0;
  return mb_apple_share_stage_begin([NSTemporaryDirectory() stringByAppendingPathComponent:@"invar-shared"], rawName);
}

int32_t mb_host_share_append(int32_t handle, moonbit_bytes_t data) {
  return mb_apple_share_stage_append(handle, data, (size_t)Moonbit_array_length(data));
}

int32_t mb_host_share_finish(int32_t handle) {
  return mb_apple_share_stage_finish_async(handle, ^(NSString *path, NSString *name) {
    if (path && the_view) {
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
  MBView *v = the_view;
  if (!v) return 0;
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
static NSMutableArray<NSData *> *shared_files;
moonbit_string_t mb_host_shared_in(void) {
  static int taken;
  const char *given = invar_getenv("INVAR_SHARE_FILES");
  if (taken || !given || !*given) return moonbit_make_string_raw(0);
  taken = 1;
  shared_files = [NSMutableArray new];
  NSMutableArray *files = [NSMutableArray new];
  for (NSString *p in [@(given) componentsSeparatedByString:@"|"]) {
    NSData *d = p.length ? [NSData dataWithContentsOfFile:p] : nil;
    if (!d) continue;
    [shared_files addObject:d];
    [files addObject:@{@"name" : p.lastPathComponent, @"type" : @"", @"size" : @(d.length)}];
  }
  if (!files.count) return moonbit_make_string_raw(0);
  const char *words = invar_getenv("INVAR_SHARE_TEXT");
  NSData *j = [NSJSONSerialization dataWithJSONObject:@{@"text" : words ? @(words) : @"", @"files" : files} options:0 error:nil];
  fprintf(stdout, "shared in: %lu files\n", (unsigned long)files.count);
  fflush(stdout);
  return mb_string_from_ns([[NSString alloc] initWithData:j encoding:NSUTF8StringEncoding]);
}

moonbit_bytes_t mb_host_shared_in_file(int32_t i) {
  if (i < 0 || i >= (int32_t)shared_files.count) return moonbit_make_bytes(0, 0);
  NSData *d = shared_files[i];
  moonbit_bytes_t out = moonbit_make_bytes((int32_t)d.length, 0);
  memcpy(out, d.bytes, d.length);
  shared_files[i] = [NSData data];
  return out;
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


// ---- Updates (@hostapi.app_version, update_fetch, update_apply, update_state) ----
// Crash-safe macOS updates backed by the bundled native updater helper (Info.plist `InvarUpdaterHelper`):
// - Durable state, logs, downloads, and staging live under `~/Library/Application Support/<bundle_id>/updater/`
//   (never in `Caches` or `NSItemReplacementDirectory` / `TemporaryItems`). If the installed bundle sits on a
//   different volume, staging uses a durable hidden sibling directory on the target volume so APFS `RENAME_SWAP`
//   stays single-syscall atomic.
// - No copy of the app other than the installed one stays on disk as a `*.app`: the staged build is renamed to
//   `stage/next.bundle` as soon as it is unzipped (LaunchServices and Spotlight register any `*.app` directory they
//   see, which shows a second app in Launchpad, Spotlight and Open With), the helper keeps the build it replaced as a
//   non-`.app` backup, the state and staging roots carry `.metadata_never_index`, and a bundle let go is unregistered
//   from LaunchServices (`lsregister -u`) before it is removed. The swap renames the bundle's directory onto the
//   target, so the installed app keeps its own name; code signatures and `NSBundle` do not depend on the extension.
// - Downloads (delta first via `update_delta.h`, falling back to full resumable Range download) are verified by size,
//   SHA-256, `CFBundleIdentifier`, monotonic `CFBundleVersion`, `LSMinimumSystemVersion`, executable bit, and strict
//   nested `SecStaticCodeCheckValidity` against this process's designated requirement.
// - Never uses `atexit()` for destructive swaps. `NSWorkspaceWillPowerOffNotification` marks `system_powering_off`
//   (auto-clearing if shutdown is cancelled and the app becomes active again) so OS shutdown/reboot defers swaps.
// - On quit with a ready update, `applicationWillTerminate:` records `pending-apply.json` without modifying the
//   running bundle; the known-good app hands off to the external helper (`apply-mac --reopen 1 --accept-file ...`)
//   on next launch before creating any window so 100% of swaps have the helper's trial and its way back.
// - `mb_host_update_apply` and startup handoff copy the bundled helper atomically outside `.app` into
//   `<state_dir>/bin/updater-<build>` and wait for the helper's preflight `--accept-file` handshake before terminating
//   the running app; any preflight rejection (unwritable target dir, quarantined build, lock busy, signature mismatch)
//   keeps the app open and reports the error.
// - On startup before window creation, `update_startup_check()` hands off interrupted `swapping`/`rolling_back`/
//   orphaned `trial` recovery (`recover --caller-pid --reopen 1 --accept-file`; it moves the good build back first and
//   tells this app to quit only then, so a restore that fails leaves it open), consumes valid `pending-apply.json`,
//   and garbage-collects orphaned `stage-*` directories, unregistering and removing any `*.app` left under the state
//   and staging roots that no update in flight names (those of earlier layouts).
// - After the app confirms core/startup readiness via `mb_host_update_mark_ready()` and the first real frame renders,
//   `update_commit_health_once()` invokes `commit-health --bundle-path ...` to commit the active trial.
//   Contract: every macOS app that bundles an updater helper in `Contents/Helpers/` MUST call
//   `mb_host_update_mark_ready()` once its core/app initialization succeeds. A new build that ends before it did is
//   rolled back at once (quarantined the second time); one that runs and never says it is well is, after the helper's
//   own 300 s. No start is too slow before that: nothing here sets a limit.

static NSString *update_phase = @"idle";  // idle | downloading | retrying | ready | installing | failed
static int update_percent = -1;
static NSString *update_error = @"";
static int update_code;  // the status the updater helper ended with where it refused the build (`failed`), else 0
static BOOL update_working;
static BOOL update_applying_now;
static BOOL update_app_ready;
static BOOL update_health_sent;
// the build asked for (its file's name), and once ready, its extracted .app bundle and version
static NSString *update_file = @"";
static NSURL *update_staged;
static long long update_staged_build;
// The helper's status for a build whose quarantine mark could not be taken off (updater_cli's `EXIT_QUARANTINE_LEFT`):
// nothing is wrong with the build. Its package is kept, named by `pending-apply.json` (`markLeftAt`), neither
// downloaded nor tried again by itself for a day, however often the app is opened; a person's press tries it at once.
#define MB_MAC_UPDATER_QUARANTINE_LEFT 3
#define MB_MAC_UPDATER_LEFT_WAIT_S (24.0 * 60 * 60)
static int update_helper_status;   // of the last helper asked: what it ended with instead of accepting, else 0
static double update_left_at;      // when the build in `update_staged` was left out so (seconds since 1970), else 0

// (a clock set back since is no reason to wait longer)
static BOOL update_left_waits(double at) {
  double now = NSDate.date.timeIntervalSince1970;
  return at > 0 && now >= at && now - at < MB_MAC_UPDATER_LEFT_WAIT_S;
}

void mb_host_update_mark_ready(void) {
  update_app_ready = YES;
}

static BOOL update_is_child_window(void) {
  const char *w = invar_getenv("INVAR_WINDOW");
  const char *wo = invar_getenv("INVAR_WINDOW_OF");
  return (w && *w) || (wo && *wo);
}

static BOOL update_powering_off_now(void) {
  if (!system_powering_off) return NO;
  if (system_powering_off_at > 0 && (mb_now_ms() - system_powering_off_at) >= 30000.0) {
    system_powering_off = NO;
    system_powering_off_at = 0;
    return NO;
  }
  return YES;
}

static BOOL update_paths_equal(NSString *a, NSString *b) {
  if (!a.length || !b.length) return NO;
  NSString *sa = a.stringByResolvingSymlinksInPath.stringByStandardizingPath;
  NSString *sb = b.stringByResolvingSymlinksInPath.stringByStandardizingPath;
  return [sa isEqualToString:sb];
}

#ifndef MB_MAC_APP_VERSION
static int32_t mac_default_app_version(void) {
  NSBundle *b = NSBundle.mainBundle;
  if (!b.bundleIdentifier || ![b.bundlePath.pathExtension isEqualToString:@"app"]) return 0;
  return [[b objectForInfoDictionaryKey:@"CFBundleVersion"] intValue];
}
#define MB_MAC_APP_VERSION() mac_default_app_version()
#endif

int32_t mb_host_app_version(void) { return MB_MAC_APP_VERSION(); }

static NSString *update_bundle_id(void) {
  return NSBundle.mainBundle.bundleIdentifier ?: @"dev.invar.app";
}

#ifndef MB_MAC_UPDATER_STATE_DIR
static NSString *mac_default_updater_state_dir(void) {
  NSString *appSupport =
      NSSearchPathForDirectoriesInDomains(NSApplicationSupportDirectory, NSUserDomainMask, YES).firstObject;
  if (!appSupport.length) appSupport = [NSHomeDirectory() stringByAppendingPathComponent:@"Library/Application Support"];
  return [[appSupport stringByAppendingPathComponent:update_bundle_id()] stringByAppendingPathComponent:@"updater"];
}
#define MB_MAC_UPDATER_STATE_DIR() mac_default_updater_state_dir()
#endif

static NSString *update_state_dir(void) { return MB_MAC_UPDATER_STATE_DIR(); }

#ifndef MB_MAC_UPDATER_HELPER
static NSString *mac_default_updater_helper(void) {
  NSString *rel = invar_info(NSBundle.mainBundle.infoDictionary, @"InvarUpdaterHelper");
  if (![rel isKindOfClass:NSString.class] || !rel.length) rel = @"Contents/Helpers/mbui-updater";
  return [NSBundle.mainBundle.bundlePath stringByAppendingPathComponent:rel];
}
#define MB_MAC_UPDATER_HELPER() mac_default_updater_helper()
#endif

#ifndef MB_MAC_UPDATER_HELPER_CONFIGURED
static BOOL mac_default_updater_helper_configured(void) {
  NSString *rel = invar_info(NSBundle.mainBundle.infoDictionary, @"InvarUpdaterHelper");
  if ([rel isKindOfClass:NSString.class] && rel.length) return YES;
  NSString *def = [NSBundle.mainBundle.bundlePath stringByAppendingPathComponent:@"Contents/Helpers/mbui-updater"];
  return [NSFileManager.defaultManager isExecutableFileAtPath:def];
}
#define MB_MAC_UPDATER_HELPER_CONFIGURED() mac_default_updater_helper_configured()
#endif

#ifndef MB_MAC_UPDATER_REOPEN
static void mac_default_updater_reopen(NSString *appPath, NSString *logPath) {
  NSTask *again = [NSTask new];
  again.launchPath = @"/bin/sh";
  again.arguments = @[
    @"-c",
    [NSString stringWithFormat:@"while /bin/kill -0 %d 2>/dev/null; do /bin/sleep 0.2; done; "
                               @"/usr/bin/open \"$0\" && echo \"$(/bin/date) opened $0\" >> \"$1\"",
                               getpid()],
    appPath, logPath,
  ];
  [again launch];
}
#define MB_MAC_UPDATER_REOPEN(app_path, log_path) mac_default_updater_reopen((app_path), (log_path))
#endif

// The name a staged build is kept under in its `stage-*` directory until it is swapped in: never `*.app`, so neither
// LaunchServices nor Spotlight takes a waiting update for a second copy of the app (Launchpad, the apps Spotlight
// finds, Open With). The swap renames entries, not bundles: the target keeps its own name, and the build it replaces
// goes where this was, under this name (never an app either).
#ifndef MB_MAC_UPDATER_STAGED_NAME
#define MB_MAC_UPDATER_STAGED_NAME @"next.bundle"
#endif

// LaunchServices' record of a bundle the updater kept dropped (`lsregister -u`), before the bundle is removed: a copy
// of the app an older updater left as `*.app` (a staged build, the build a swap replaced) was registered as an app of
// its own. Waited for: it is quick, and runs only where such a copy is found.
#ifndef MB_MAC_UPDATER_LS_UNREGISTER
static void mac_default_updater_ls_unregister(NSString *path) {
  static const char *tool =
      "/System/Library/Frameworks/CoreServices.framework/Versions/A/Frameworks/LaunchServices.framework/"
      "Versions/A/Support/lsregister";
  if (!path.length || access(tool, X_OK) != 0) return;
  char *const argv[] = {(char *)tool, "-u", (char *)path.fileSystemRepresentation, NULL};
  posix_spawn_file_actions_t actions;
  posix_spawn_file_actions_init(&actions);
  posix_spawn_file_actions_addopen(&actions, STDIN_FILENO, "/dev/null", O_RDONLY, 0);
  posix_spawn_file_actions_addopen(&actions, STDOUT_FILENO, "/dev/null", O_WRONLY, 0);
  posix_spawn_file_actions_addopen(&actions, STDERR_FILENO, "/dev/null", O_WRONLY, 0);
  pid_t child = 0;
  int rc = posix_spawn(&child, tool, &actions, NULL, argv, *_NSGetEnviron());
  posix_spawn_file_actions_destroy(&actions);
  if (rc != 0) return;
  int st = 0;
  for (int i = 0; i < 200; i++) {
    pid_t wr = waitpid(child, &st, WNOHANG);
    if (wr == child) return;
    if (wr < 0 && errno != EINTR) return;
    usleep(10 * 1000);
  }
  kill(child, SIGKILL);
  while (waitpid(child, &st, 0) < 0 && errno == EINTR) {}
}
#define MB_MAC_UPDATER_LS_UNREGISTER(path) mac_default_updater_ls_unregister(path)
#endif

// Re-register a replaced `.app` bundle with LaunchServices so macOS 27.3+ refreshes its cached
// executable inode and Launch Constraint even when consecutive archives share an identical mtime.
#ifndef MB_MAC_UPDATER_LS_REGISTER
static void mac_default_updater_ls_register(NSString *path) {
  if (!path.length) return;
  static OSStatus (*ls_register_url)(CFURLRef, Boolean);
  static dispatch_once_t once;
  dispatch_once(&once, ^{
    void *cs = dlopen("/System/Library/Frameworks/CoreServices.framework/CoreServices", RTLD_LAZY);
    if (cs) ls_register_url = dlsym(cs, "LSRegisterURL");
  });
  if (!ls_register_url) return;
  NSURL *url = [NSURL fileURLWithPath:path];
  if (url) (void)ls_register_url((__bridge CFURLRef)url, true);
}
#define MB_MAC_UPDATER_LS_REGISTER(path) mac_default_updater_ls_register(path)
#endif

static void update_refresh_bundle(NSURL *bundleURL, BOOL hasPrev, time_t prevSec) {
  NSString *path = bundleURL.path;
  if (!path.length || ![path.pathExtension.lowercaseString isEqualToString:@"app"]) return;
  const char *p = path.fileSystemRepresentation;
  struct stat cur, pst;
  if (lstat(p, &cur) != 0 || !S_ISDIR(cur.st_mode)) return;
  NSString *plist = [path stringByAppendingPathComponent:@"Contents/Info.plist"];
  if (lstat(plist.fileSystemRepresentation, &pst) != 0 || !S_ISREG(pst.st_mode)) return;
  time_t curSec = cur.st_mtimespec.tv_sec;
  time_t nowSec = time(NULL);
  if (nowSec <= 0) nowSec = 1;
  time_t want = nowSec;
  if ((hasPrev && want == prevSec) || want == curSec) {
    time_t hi = curSec;
    if (hasPrev && prevSec > hi) hi = prevSec;
    if (want > hi) hi = want;
    want = (hi < INT64_MAX) ? (hi + 1) : hi;
  }
  struct timespec ts[2] = {{want, 0}, {want, 0}};
  (void)utimensat(AT_FDCWD, p, ts, AT_SYMLINK_NOFOLLOW);
  MB_MAC_UPDATER_LS_REGISTER(path);
}

// A directory of the updater's kept out of Spotlight's index (`.metadata_never_index` in it).
static void update_never_index(NSString *dir) {
  if (!dir.length) return;
  NSString *mark = [dir stringByAppendingPathComponent:@".metadata_never_index"];
  if ([NSFileManager.defaultManager fileExistsAtPath:mark]) return;
  [NSFileManager.defaultManager createFileAtPath:mark contents:[NSData data] attributes:nil];
}

// Whether `name` is a bundle the updater keeps (a staged or replaced build): `*.app`, as older updaters kept them, or
// `*.bundle`, as they are kept now.
static BOOL update_is_kept_bundle_name(NSString *name) {
  NSString *ext = name.pathExtension.lowercaseString;
  return [ext isEqualToString:@"app"] || [ext isEqualToString:@"bundle"];
}

// `path` removed, LaunchServices' record of each bundle it holds (itself, or its children: a `stage-*` or backup
// directory) dropped first. Symlinks are never followed.
static void update_forget_and_remove(NSString *path) {
  NSFileManager *fm = NSFileManager.defaultManager;
  struct stat st;
  if (lstat(path.fileSystemRepresentation, &st) != 0) return;
  if (S_ISDIR(st.st_mode)) {
    if (update_is_kept_bundle_name(path.lastPathComponent)) {
      MB_MAC_UPDATER_LS_UNREGISTER(path);
    } else {
      for (NSString *name in [fm contentsOfDirectoryAtPath:path error:NULL]) {
        NSString *child = [path stringByAppendingPathComponent:name];
        struct stat cst;
        if (update_is_kept_bundle_name(name) && lstat(child.fileSystemRepresentation, &cst) == 0 && S_ISDIR(cst.st_mode))
          MB_MAC_UPDATER_LS_UNREGISTER(child);
      }
    }
  }
  [fm removeItemAtPath:path error:NULL];
}

#ifndef MB_MAC_UPDATER_ACCEPT_TIMEOUT_MS
#define MB_MAC_UPDATER_ACCEPT_TIMEOUT_MS 8000.0
#endif

__attribute__((unused)) static BOOL mac_default_spawn_helper_pid(NSString *exe, NSArray<NSString *> *args, BOOL detached,
                                                                 pid_t *out_pid, NSString **why) {
  if (out_pid) *out_pid = 0;
  if (!exe.length) {
    if (why) *why = @"updater helper path is empty";
    return NO;
  }
  NSUInteger argc = 1 + args.count;
  char **argv = calloc(argc + 1, sizeof(char *));
  if (!argv) {
    if (why) *why = @"out of memory";
    return NO;
  }
  argv[0] = (char *)exe.fileSystemRepresentation;
  for (NSUInteger i = 0; i < args.count; i++) argv[i + 1] = (char *)args[i].UTF8String;
  argv[argc] = NULL;

  posix_spawnattr_t attr;
  posix_spawn_file_actions_t actions;
  posix_spawnattr_init(&attr);
  posix_spawn_file_actions_init(&actions);
  short flags = POSIX_SPAWN_CLOEXEC_DEFAULT;
  if (detached) {
#ifdef POSIX_SPAWN_SETSID
    flags |= POSIX_SPAWN_SETSID;
#endif
  }
  posix_spawnattr_setflags(&attr, flags);
  posix_spawn_file_actions_addopen(&actions, STDIN_FILENO, "/dev/null", O_RDONLY, 0);
  posix_spawn_file_actions_addopen(&actions, STDOUT_FILENO, "/dev/null", O_WRONLY, 0);
  posix_spawn_file_actions_addopen(&actions, STDERR_FILENO, "/dev/null", O_WRONLY, 0);

  pid_t child = 0;
  int rc = posix_spawn(&child, exe.fileSystemRepresentation, &actions, &attr, argv, *_NSGetEnviron());
  posix_spawn_file_actions_destroy(&actions);
  posix_spawnattr_destroy(&attr);
  free(argv);
  if (rc != 0) {
    if (why) *why = [NSString stringWithFormat:@"failed to launch updater helper (%s)", strerror(rc)];
    return NO;
  }
  if (out_pid) *out_pid = child;
  if (!detached && child > 0) {
    int st = 0;
    while (waitpid(child, &st, 0) < 0 && errno == EINTR) {}
    if (!WIFEXITED(st) || WEXITSTATUS(st) != 0) {
      if (why) *why = [NSString stringWithFormat:@"updater helper exited with status %d", WIFEXITED(st) ? WEXITSTATUS(st) : -1];
      return NO;
    }
  }
  return YES;
}

__attribute__((unused)) static BOOL mac_default_spawn_helper(NSString *exe, NSArray<NSString *> *args, BOOL detached,
                                                             NSString **why) {
  return mac_default_spawn_helper_pid(exe, args, detached, NULL, why);
}

__attribute__((unused)) static BOOL mac_default_spawn_accept(NSString *exe, NSArray<NSString *> *args, NSString *acceptPath,
                                                             NSString **why) {
  NSFileManager *fm = NSFileManager.defaultManager;
  [fm removeItemAtPath:acceptPath error:NULL];
  update_helper_status = 0;
  pid_t child = 0;
  if (!mac_default_spawn_helper_pid(exe, args, YES, &child, why)) return NO;
  // Wait up to MB_MAC_UPDATER_ACCEPT_TIMEOUT_MS (default 8s) for the helper to pass all preflight checks and write `acceptPath`,
  // or exit early on preflight rejection (unwritable target, quarantined build, bad signature, lock busy).
  double deadline = mb_now_ms() + (double)(MB_MAC_UPDATER_ACCEPT_TIMEOUT_MS);
  struct timespec tick = {0, 20 * 1000 * 1000};
  while (mb_now_ms() < deadline) {
    if ([fm fileExistsAtPath:acceptPath]) {
      [fm removeItemAtPath:acceptPath error:NULL];
      return YES;
    }
    int st = 0;
    pid_t wp = child > 0 ? waitpid(child, &st, WNOHANG) : 0;
    if (wp == child) {
      if ([fm fileExistsAtPath:acceptPath]) {
        [fm removeItemAtPath:acceptPath error:NULL];
        return YES;
      }
      int code = WIFEXITED(st) ? WEXITSTATUS(st) : -1;
      update_helper_status = code;
      if (why) *why = [NSString stringWithFormat:@"updater helper rejected handoff (status %d)", code];
      return NO;
    }
    nanosleep(&tick, NULL);
  }
  if ([fm fileExistsAtPath:acceptPath]) {
    [fm removeItemAtPath:acceptPath error:NULL];
    return YES;
  }
  // Terminate and reap a timed-out helper so it cannot linger as a zombie or swap the bundle unexpectedly later.
  if (child > 0) {
    int st = 0;
    pid_t wp = waitpid(child, &st, WNOHANG);
    if (wp == 0) {
      kill(child, SIGTERM);
      struct timespec killTick = {0, 20 * 1000 * 1000};
      for (int i = 0; i < 10; i++) {
        if (waitpid(child, &st, WNOHANG) == child) {
          wp = child;
          break;
        }
        nanosleep(&killTick, NULL);
      }
      if (wp != child) {
        kill(child, SIGKILL);
        while (waitpid(child, &st, 0) < 0 && errno == EINTR) {}
      }
    }
  }
  [fm removeItemAtPath:acceptPath error:NULL];
  if (why) *why = @"updater helper did not confirm preflight in time";
  return NO;
}
#ifndef MB_MAC_UPDATER_SPAWN
#define MB_MAC_UPDATER_SPAWN(exe, args, detached, why) mac_default_spawn_helper((exe), (args), (detached), (why))
#define MB_MAC_UPDATER_SPAWN_ACCEPT(exe, args, accept_path, why) mac_default_spawn_accept((exe), (args), (accept_path), (why))
#endif

#ifndef MB_MAC_UPDATER_SPAWN_ACCEPT
#define MB_MAC_UPDATER_SPAWN_ACCEPT(exe, args, accept_path, why) MB_MAC_UPDATER_SPAWN((exe), (args), YES, (why))
#endif

// Always copy the bundled updater helper atomically outside `.app` into `<state_dir>/bin/updater-<build>` so
// `apply-mac` never holds open executable vnodes inside the bundle being swapped and never trusts unverified cached bytes.
static NSString *update_prepare_helper(NSString **why) {
  NSString *src = MB_MAC_UPDATER_HELPER();
  NSFileManager *fm = NSFileManager.defaultManager;
  if (!src.length || ![fm isExecutableFileAtPath:src]) {
    if (why) *why = @"updater helper missing from app bundle";
    return nil;
  }
  NSString *binDir = [update_state_dir() stringByAppendingPathComponent:@"bin"];
  NSError *e = nil;
  if (![fm createDirectoryAtPath:binDir withIntermediateDirectories:YES attributes:nil error:&e]) {
    if (why) *why = [NSString stringWithFormat:@"cannot create updater bin dir: %@", e.localizedDescription];
    return nil;
  }
  NSString *dst = [binDir stringByAppendingPathComponent:[NSString stringWithFormat:@"updater-%d", mb_host_app_version()]];
  NSString *tmp = [binDir stringByAppendingPathComponent:[NSString stringWithFormat:@".updater-%d-%d-%u", mb_host_app_version(),
                                                                                    (int)getpid(), arc4random()]];
  [fm removeItemAtPath:tmp error:NULL];
  if (![fm copyItemAtPath:src toPath:tmp error:&e]) {
    [fm removeItemAtPath:tmp error:NULL];
    if (why) *why = [NSString stringWithFormat:@"cannot copy updater helper: %@", e.localizedDescription];
    return nil;
  }
  chmod(tmp.fileSystemRepresentation, 0755);
  if (rename(tmp.fileSystemRepresentation, dst.fileSystemRepresentation) != 0) {
    int err = errno;
    [fm removeItemAtPath:tmp error:NULL];
    if (why) *why = [NSString stringWithFormat:@"cannot install updater helper (%s)", strerror(err)];
    return nil;
  }
  // Prune older cached updater binaries from previous versions (keeping current `dst`).
  for (NSString *entry in [fm contentsOfDirectoryAtPath:binDir error:NULL]) {
    if ([entry hasPrefix:@"updater-"] && ![entry isEqualToString:dst.lastPathComponent])
      [fm removeItemAtPath:[binDir stringByAppendingPathComponent:entry] error:NULL];
  }
  return dst;
}

// How it goes, from the worker: kept and told on the main thread (where the frames read it).
// percent == -2 preserves the current update_percent on the main thread without cross-thread reads.
// (tests see each phase said: mac_updater_test.m)
#ifndef UPDATE_SAID
#define UPDATE_SAID(phase)
#endif
static void update_say_code(NSString *phase, int percent, NSString *error, int code) {
  UPDATE_SAID(phase);
  dispatch_async(dispatch_get_main_queue(), ^{
    int next_percent = percent == -2 ? update_percent : percent;
    BOOL changed = ![phase isEqualToString:update_phase] || next_percent != update_percent;
    update_phase = phase;
    update_percent = next_percent;
    update_error = error ?: @"";
    update_code = code;
    if ([phase isEqualToString:@"failed"] || [phase isEqualToString:@"ready"]) update_working = NO;
    if (changed) {
      mb_host_outside(MB_OUTSIDE_UPDATE, 1, [phase isEqualToString:@"failed"] ? -1 : [phase isEqualToString:@"ready"] ? 1 : 0);
      [the_view requestFrame];
    }
  });
}

static void update_say(NSString *phase, int percent, NSString *error) { update_say_code(phase, percent, error, 0); }

// Durable host update log in Application Support beside `updater.log` (never in Caches).
static NSString *update_log_path(void) {
  return [update_state_dir() stringByAppendingPathComponent:@"host-update.log"];
}

static void update_log(NSString *s) {
  fprintf(stdout, "update: %s\n", s.UTF8String);
  fflush(stdout);
  NSString *path = update_log_path();
  [NSFileManager.defaultManager createDirectoryAtPath:path.stringByDeletingLastPathComponent withIntermediateDirectories:YES
                                           attributes:nil error:NULL];
  NSFileHandle *h = [NSFileHandle fileHandleForWritingAtPath:path];
  if (!h) {
    [NSFileManager.defaultManager createFileAtPath:path contents:nil attributes:nil];
    h = [NSFileHandle fileHandleForWritingAtPath:path];
  }
  [h seekToEndOfFile];
  [h writeData:[[NSString stringWithFormat:@"%@ %@\n", [NSDate date], s] dataUsingEncoding:NSUTF8StringEncoding]];
  [h closeFile];
}

// Fast JSON read of `<state_dir>/state.json` (nil if absent or unreadable).
static NSDictionary *update_read_journal(void) {
  NSString *path = [update_state_dir() stringByAppendingPathComponent:@"state.json"];
  NSData *data = [NSData dataWithContentsOfFile:path];
  if (!data.length) return nil;
  id obj = [NSJSONSerialization JSONObjectWithData:data options:0 error:NULL];
  return [obj isKindOfClass:NSDictionary.class] ? (NSDictionary *)obj : nil;
}

static NSString *update_pending_apply_path(void) {
  return [update_state_dir() stringByAppendingPathComponent:@"pending-apply.json"];
}

static NSDictionary *update_read_pending_apply(void) {
  NSData *data = [NSData dataWithContentsOfFile:update_pending_apply_path()];
  if (!data.length) return nil;
  id obj = [NSJSONSerialization JSONObjectWithData:data options:0 error:NULL];
  return [obj isKindOfClass:NSDictionary.class] ? (NSDictionary *)obj : nil;
}

// Names the build unpacked at `staged` for the next start to put in place of `target`: as soon as it opens, or where its
// quarantine mark was left at `leftAt` (0: it was not), a day after that.
static BOOL update_write_pending_apply(NSString *staged, NSString *target, long long build, NSString *file, double leftAt) {
  NSMutableDictionary *pa = [@{
    @"stagedPath" : staged ?: @"",
    @"targetPath" : target ?: @"",
    @"build" : @(build),
    @"prevBuild" : @(mb_host_app_version()),
    @"file" : file ?: @"",
  } mutableCopy];
  if (leftAt > 0) pa[@"markLeftAt"] = @(leftAt);
  NSData *json = [NSJSONSerialization dataWithJSONObject:pa options:0 error:NULL];
  NSString *path = update_pending_apply_path();
  [NSFileManager.defaultManager createDirectoryAtPath:path.stringByDeletingLastPathComponent
                          withIntermediateDirectories:YES attributes:nil error:NULL];
  return json && [json writeToFile:path atomically:YES];
}

static BOOL update_is_bad_build(long long build) {
  if (build <= 0) return NO;
  NSDictionary *j = update_read_journal();
  NSArray *bad = [j[@"badBuilds"] isKindOfClass:NSArray.class] ? j[@"badBuilds"] : nil;
  for (id item in bad) {
    if ([item isKindOfClass:NSNumber.class] && [item longLongValue] == build) return YES;
  }
  return NO;
}

// Check whether an external updater helper currently holds `<state_dir>/updater.lock` (shared non-blocking probe).
static BOOL update_helper_lock_held(void) {
  NSString *lockPath = [update_state_dir() stringByAppendingPathComponent:@"updater.lock"];
  int fd = open(lockPath.fileSystemRepresentation, O_RDONLY);
  if (fd < 0) return NO;
  BOOL held = (flock(fd, LOCK_SH | LOCK_NB) != 0 && errno == EWOULDBLOCK);
  if (!held) flock(fd, LOCK_UN);
  close(fd);
  return held;
}

static NSURL *update_home(void);
static NSString *update_stage_root(NSURL *target);

// The app's own bundle identifier: a bundle the updater removes as a copy it kept must carry it.
#ifndef MB_MAC_UPDATER_BUNDLE_ID
#define MB_MAC_UPDATER_BUNDLE_ID() (NSBundle.mainBundle.bundleIdentifier ?: @"")
#endif

// Whether `path` itself is a real directory (a symlink there is not one).
static BOOL update_is_real_dir(NSString *path) {
  struct stat st;
  return path.length && lstat(path.fileSystemRepresentation, &st) == 0 && S_ISDIR(st.st_mode);
}

// Whether `path` itself is a regular file (never a symlink).
static BOOL update_is_real_file(NSString *path) {
  struct stat st;
  return path.length && lstat(path.fileSystemRepresentation, &st) == 0 && S_ISREG(st.st_mode);
}

static BOOL update_all_digits(NSString *s) {
  if (!s.length) return NO;
  for (NSUInteger i = 0; i < s.length; i++) {
    unichar c = [s characterAtIndex:i];
    if (c < '0' || c > '9') return NO;
  }
  return YES;
}

static BOOL update_stage_name(NSString *name) {
  NSArray<NSString *> *parts = [name componentsSeparatedByString:@"-"];
  return parts.count == 3 && [parts[0] isEqualToString:@"stage"] && update_all_digits(parts[1]) &&
         update_all_digits(parts[2]);
}

static BOOL update_owned_bundle(NSString *path) {
  if (!update_is_real_dir(path)) return NO;
  NSString *contents = [path stringByAppendingPathComponent:@"Contents"];
  NSString *plist = [contents stringByAppendingPathComponent:@"Info.plist"];
  if (!update_is_real_dir(contents) || !update_is_real_file(plist)) return NO;
  NSString *own = MB_MAC_UPDATER_BUNDLE_ID();
  NSDictionary *info = [NSDictionary dictionaryWithContentsOfFile:plist];
  id bid = [info isKindOfClass:NSDictionary.class] ? info[@"CFBundleIdentifier"] : nil;
  return own.length && [bid isKindOfClass:NSString.class] && [bid isEqualToString:own];
}

// Acquire `<stateDir>/updater.lock` exclusively without blocking (and without following a symlink at the lock path).
// Returns the open descriptor (>= 0) on success, -1 if another helper/cleanup holds it or the lock cannot be opened.
static int update_try_lock_exclusive(NSString *stateDir) {
  if (!update_is_real_dir(stateDir)) return -1;
  int fd = open([stateDir stringByAppendingPathComponent:@"updater.lock"].fileSystemRepresentation,
                O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0644);
  if (fd < 0) return -1;
  if (flock(fd, LOCK_EX | LOCK_NB) != 0) {
    close(fd);
    return -1;
  }
  return fd;
}

static BOOL update_journal_in_flight(NSDictionary *j) {
  NSString *phase = (j && [j[@"phase"] isKindOfClass:NSString.class]) ? j[@"phase"] : @"";
  return phase.length > 0 && ![phase isEqualToString:@"idle"] && ![phase isEqualToString:@"committed"];
}

// When process `pid` started (microseconds since the epoch), 0 where it is not running or cannot be read.
static long long update_proc_started(pid_t pid) {
  struct kinfo_proc kp;
  size_t len = sizeof kp;
  int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_PID, pid};
  memset(&kp, 0, sizeof kp);
  if (pid <= 0 || sysctl(mib, 4, &kp, &len, NULL, 0) != 0 || len != sizeof kp || kp.kp_proc.p_pid != pid) return 0;
  return (long long)kp.kp_proc.p_starttime.tv_sec * 1000000LL + kp.kp_proc.p_starttime.tv_usec;
}

// A staging directory's lease: the process unpacking into it (update_stage), as `<pid> <started>` in this file.
#define MB_MAC_UPDATER_STAGE_LEASE @".invar-stage-lease"

// Whether `stage-<pid>-<n>` (update_stage's name) is held by another live process: its PID runs and, where the lease
// was written, is the same process (its start time), so a PID taken again by another process holds nothing. A lease
// not yet written (the directory made a moment ago) counts as held while the PID runs.
static BOOL update_stage_leased(NSString *stageDir) {
  if (!update_is_real_dir(stageDir)) return NO;
  NSArray<NSString *> *parts = [stageDir.lastPathComponent componentsSeparatedByString:@"-"];
  if (parts.count != 3 || ![parts[0] isEqualToString:@"stage"] || !update_all_digits(parts[1]) ||
      !update_all_digits(parts[2]))
    return NO;
  long long pid = [parts[1] longLongValue];
  if (pid <= 0 || pid > INT32_MAX || pid == getpid()) return NO;
  long long started = update_proc_started((pid_t)pid);
  if (!started) return NO;
  NSString *leasePath = [stageDir stringByAppendingPathComponent:MB_MAC_UPDATER_STAGE_LEASE];
  struct stat st;
  if (lstat(leasePath.fileSystemRepresentation, &st) != 0) return YES;
  if (!S_ISREG(st.st_mode)) return YES;
  NSString *lease = [NSString stringWithContentsOfFile:leasePath encoding:NSUTF8StringEncoding error:NULL];
  if (!lease) return YES;
  NSArray<NSString *> *f = [lease componentsSeparatedByCharactersInSet:NSCharacterSet.whitespaceAndNewlineCharacterSet];
  return f.count >= 2 && [f[0] longLongValue] == pid && [f[1] longLongValue] == started;
}

// Whether `stage-<pid>-<n>` carries a valid lease file written by an earlier updater unpack whose process has exited
// (or whose PID has been recycled to another process). Such a directory is provably updater-owned even if `ditto` was
// killed before writing `Contents/Info.plist`.
static BOOL update_stage_has_dead_lease(NSString *stageDir) {
  if (!update_is_real_dir(stageDir) || !update_stage_name(stageDir.lastPathComponent)) return NO;
  NSString *leasePath = [stageDir stringByAppendingPathComponent:MB_MAC_UPDATER_STAGE_LEASE];
  if (!update_is_real_file(leasePath)) return NO;
  NSString *lease = [NSString stringWithContentsOfFile:leasePath encoding:NSUTF8StringEncoding error:NULL];
  if (!lease.length) return NO;
  NSArray<NSString *> *f = [lease componentsSeparatedByCharactersInSet:NSCharacterSet.whitespaceAndNewlineCharacterSet];
  if (f.count < 2 || !update_all_digits(f[0]) || !update_all_digits(f[1])) return NO;
  long long pid = [f[0] longLongValue];
  long long started = [f[1] longLongValue];
  if (pid <= 0 || pid > INT32_MAX || started <= 0 || pid == getpid()) return NO;
  return update_proc_started((pid_t)pid) != started;
}

// Whether removing `candidateStd` would remove or disturb the bundle this process is running from (`homeStd`).
static BOOL update_path_protects_home(NSString *candidateStd, NSString *homeStd) {
  if (!candidateStd.length || !homeStd.length) return NO;
  return [homeStd isEqualToString:candidateStd] || [homeStd hasPrefix:[candidateStd stringByAppendingString:@"/"]];
}

// Whether any live process on this machine is currently running an executable inside `dirPath`.
// Returns YES conservatively if process enumeration fails so cleanup never deletes an in-use bundle.
static BOOL update_bundle_has_running_process(NSString *dirPath) {
  if (!dirPath.length) return NO;
  char resolved[PATH_MAX];
  if (!realpath(dirPath.fileSystemRepresentation, resolved)) return NO;
  size_t blen = strlen(resolved);
  while (blen > 1 && resolved[blen - 1] == '/') blen--;
  int npids = proc_listallpids(NULL, 0);
  if (npids <= 0) return YES;
  int cap = npids + 128;
  pid_t *pids = NULL;
  int count = -1;
  BOOL complete = NO;
  for (int attempt = 0; attempt < 4; attempt++) {
    pid_t *next = (pid_t *)realloc(pids, (size_t)cap * sizeof(pid_t));
    if (!next) {
      free(pids);
      return YES;
    }
    pids = next;
    count = proc_listallpids(pids, cap * (int)sizeof(pid_t));
    if (count <= 0) break;
    if (count < cap) {
      complete = YES;
      break;
    }
    cap *= 2;
  }
  if (!complete || count <= 0) {
    free(pids);
    return YES;
  }
  BOOL found = NO;
  pid_t selfPid = getpid();
  for (int i = 0; i < count; i++) {
    pid_t p = pids[i];
    if (p <= 1 || p == selfPid) continue;
    char pbuf[PROC_PIDPATHINFO_MAXSIZE];
    int rlen = proc_pidpath(p, pbuf, sizeof pbuf);
    if (rlen > (int)blen && strncmp(pbuf, resolved, blen) == 0 && pbuf[blen] == '/') {
      found = YES;
      break;
    }
  }
  free(pids);
  return found;
}

// Whether the journal and the pending update, where there are, could be read: the updater deletes nothing it could
// not prove unused, and an unreadable one may name what another run still needs.
static BOOL update_state_files_readable(void) {
  NSFileManager *fm = NSFileManager.defaultManager;
  if ([fm fileExistsAtPath:[update_state_dir() stringByAppendingPathComponent:@"state.json"]] && !update_read_journal())
    return NO;
  if ([fm fileExistsAtPath:update_pending_apply_path()] && !update_read_pending_apply()) return NO;
  return YES;
}

// Remove orphaned `stage-*` directories left behind by interrupted downloads, power-off quits, or completed swaps,
// preserving any directory still referenced by `keepStageDir`, `activeStagedPath`, `state.json`, `pending-apply.json`,
// or the bundle this process is currently running from (`update_home()`).
// Strictly operates on direct real-directory children under `root` and refuses to follow symlinks out of `root`.
// Synchronized with helpers via `updater.lock`, and snapshots live stage leases BEFORE reading `state.json` and
// `pending-apply.json` so another installation quitting after publishing `pending-apply.json` can never lose its stage.
// Callers on background queues MUST snapshot `update_staged.path` on the main thread before passing `activeStagedPath`.
static void update_gc_staged(NSString *keepStageDir, NSString *activeStagedPath) {
  NSFileManager *fm = NSFileManager.defaultManager;
  NSString *stateDir = update_state_dir();
  if (!update_is_real_dir(stateDir)) return;
  int lockFd = update_try_lock_exclusive(stateDir);
  if (lockFd < 0) return;
  NSURL *homeUrl = update_home();
  NSString *homeStd = homeUrl.path.length ? homeUrl.path.stringByResolvingSymlinksInPath.stringByStandardizingPath : @"";
  NSString *root = update_stage_root(homeUrl);
  if (!update_is_real_dir(root)) {
    flock(lockFd, LOCK_UN);
    close(lockFd);
    return;
  }
  NSArray<NSString *> *items = [fm contentsOfDirectoryAtPath:root error:NULL];
  NSMutableArray<NSString *> *candidates = [NSMutableArray array];
  for (NSString *name in items) {
    if (!update_stage_name(name)) continue;
    NSString *direct = [root stringByAppendingPathComponent:name];
    if (!update_is_real_dir(direct)) continue;
    // Check leases BEFORE reading `pending-apply.json` / `state.json`: if another process already exited before this
    // check, its quit-time `pending-apply.json` write is already on disk and will be seen below.
    if (update_stage_leased(direct)) continue;
    [candidates addObject:name];
  }
  if (!candidates.count || !update_state_files_readable()) {
    flock(lockFd, LOCK_UN);
    close(lockFd);
    return;
  }
  NSDictionary *j = update_read_journal();
  if (update_journal_in_flight(j)) {
    flock(lockFd, LOCK_UN);
    close(lockFd);
    return;
  }
  NSString *rootStd = root.stringByResolvingSymlinksInPath.stringByStandardizingPath;
  NSMutableSet<NSString *> *keep = [NSMutableSet set];
  void (^protectPath)(NSString *) = ^(NSString *p) {
    if (![p isKindOfClass:NSString.class] || !p.length) return;
    NSString *std = p.stringByResolvingSymlinksInPath.stringByStandardizingPath;
    [keep addObject:std];
    [keep addObject:std.stringByDeletingLastPathComponent];
  };
  protectPath(keepStageDir);
  if (activeStagedPath.length) protectPath(activeStagedPath);
  if (j) {
    protectPath(j[@"stagedPath"]);
    protectPath(j[@"backupPath"]);
  }
  NSDictionary *pa = update_read_pending_apply();
  if (pa) protectPath(pa[@"stagedPath"]);
  for (NSString *name in candidates) {
    NSString *direct = [root stringByAppendingPathComponent:name];
    if (!update_is_real_dir(direct)) continue;
    NSString *checkStd = [rootStd stringByAppendingPathComponent:name];
    if ([keep containsObject:checkStd] || update_path_protects_home(checkStd, homeStd)) continue;
    if (update_bundle_has_running_process(direct)) continue;
    if (update_stage_has_dead_lease(direct)) {
      // Provably created by an earlier updater unpack that exited before finishing (including interrupted `ditto`
      // before `Info.plist` was written): unregister any kept bundles inside and remove the whole stage directory.
      update_forget_and_remove(direct);
      continue;
    }
    for (NSString *child in [fm contentsOfDirectoryAtPath:direct error:NULL]) {
      NSString *p = [direct stringByAppendingPathComponent:child];
      if (([child isEqualToString:MB_MAC_UPDATER_STAGED_NAME] || [child.pathExtension.lowercaseString isEqualToString:@"app"]) &&
          update_owned_bundle(p)) update_forget_and_remove(p);
    }
    NSString *leasePath = [direct stringByAppendingPathComponent:MB_MAC_UPDATER_STAGE_LEASE];
    if (update_is_real_file(leasePath)) unlink(leasePath.fileSystemRepresentation);
    rmdir(direct.fileSystemRepresentation); // Unknown contents keep the directory intact.
  }
  flock(lockFd, LOCK_UN);
  close(lockFd);
}

// Orphaned backup copies of the app left by older or interrupted updaters, unregistered from LaunchServices and
// removed: only what is provably the updater's own goes: a bundle of this app (its bundle identifier) at
// `<state>/backup/<build>/{backup.app,prev.bundle}` (legacy backup layout) or
// `<state>/backup-<build>-<pid>/{prev.app,prev.bundle}` (e.g. if `commit-health` committed and cleared `backupPath`
// before `apply-mac` died); staged directories are already collected by `update_gc_staged`. Never removes anything
// referenced by `state.json` / `pending-apply.json` / `activeStagedPath`, nor `update_home()`, nor any bundle with a
// live running process. Anything else is left, and so is everything when a root is no real directory (a symlink), the
// journal or the pending update cannot be read, or a helper holds the updater's lock.
static void update_sweep_stray_apps(NSString *activeStagedPath) {
  NSFileManager *fm = NSFileManager.defaultManager;
  NSString *stateDir = update_state_dir();
  if (!update_is_real_dir(stateDir)) return;
  int lockFd = update_try_lock_exclusive(stateDir);
  if (lockFd < 0) return;
  NSURL *homeUrl = update_home();
  NSString *homeStd = homeUrl.path.length ? homeUrl.path.stringByResolvingSymlinksInPath.stringByStandardizingPath : @"";
  NSMutableArray<NSString *> *found = [NSMutableArray array];
  NSString *backupRoot = [stateDir stringByAppendingPathComponent:@"backup"];
  if (update_is_real_dir(backupRoot)) {
    for (NSString *name in [fm contentsOfDirectoryAtPath:backupRoot error:NULL]) {
      NSString *dir = [backupRoot stringByAppendingPathComponent:name];
      if (update_all_digits(name) && update_is_real_dir(dir)) {
        [found addObject:[dir stringByAppendingPathComponent:@"backup.app"]];
        [found addObject:[dir stringByAppendingPathComponent:@"prev.bundle"]];
      }
    }
  }
  for (NSString *name in [fm contentsOfDirectoryAtPath:stateDir error:NULL]) {
    NSString *dir = [stateDir stringByAppendingPathComponent:name];
    NSArray<NSString *> *parts = [name componentsSeparatedByString:@"-"];
    if (parts.count == 3 && [parts[0] isEqualToString:@"backup"] && update_all_digits(parts[1]) &&
        update_all_digits(parts[2]) && update_is_real_dir(dir)) {
      [found addObject:[dir stringByAppendingPathComponent:@"prev.app"]];
      [found addObject:[dir stringByAppendingPathComponent:@"prev.bundle"]];
    }
  }
  if (!found.count || !update_state_files_readable()) {
    flock(lockFd, LOCK_UN);
    close(lockFd);
    return;
  }
  NSDictionary *j = update_read_journal();
  if (update_journal_in_flight(j)) {
    flock(lockFd, LOCK_UN);
    close(lockFd);
    return;
  }
  NSMutableSet<NSString *> *keep = [NSMutableSet set];
  void (^protect)(id) = ^(id p) {
    if ([p isKindOfClass:NSString.class] && [(NSString *)p length])
      [keep addObject:[(NSString *)p stringByResolvingSymlinksInPath].stringByStandardizingPath];
  };
  protect(activeStagedPath);
  protect(j[@"stagedPath"]);
  protect(j[@"backupPath"]);
  protect(update_read_pending_apply()[@"stagedPath"]);
  for (NSString *p in found) {
    if (!update_owned_bundle(p)) continue;
    NSString *pStd = p.stringByResolvingSymlinksInPath.stringByStandardizingPath;
    if ([keep containsObject:pStd] || update_path_protects_home(pStd, homeStd)) continue;
    if (update_bundle_has_running_process(p)) continue;
    update_log([NSString stringWithFormat:@"removing a copy of the app an older updater left: %@", p]);
    update_forget_and_remove(p);
    NSString *parent = p.stringByDeletingLastPathComponent;
    if (update_is_real_dir(parent) && !update_path_protects_home(parent.stringByResolvingSymlinksInPath.stringByStandardizingPath, homeStd))
      rmdir(parent.fileSystemRepresentation);
  }
  flock(lockFd, LOCK_UN);
  close(lockFd);
}

// The replacement is already waiting for this process. Finish any pending
// AppKit reply instead of asking the application to defer termination again.
static void update_quit_after_handoff(void) {
  update_reopens = YES;
  mac_quitting = YES;
  if (mac_quit_deferred) {
    mac_finish_deferred_quit();
  } else if (!mac_quit_replied && !mac_terminated) {
    MB_MAC_TERMINATE();
  }
}

// A build left out for its quarantine mark, as this run begins: its package here, its failure said.
static void update_keep_left(NSString *staged, long long build, NSString *file, double leftAt) {
  update_staged = [NSURL fileURLWithPath:staged];
  update_staged_build = build;
  update_file = [file copy] ?: @"";
  update_left_at = leftAt;
  update_phase = @"failed";
  update_percent = -1;
  update_error = @"updater helper left this build out: its quarantine mark stays";
  update_code = MB_MAC_UPDATER_QUARANTINE_LEFT;
}

// Startup recovery & deferred next-launch update handoff (called before creating any window).
// Returns YES when the external updater helper accepted handoff and this process is terminating.
// Zero helper spawns on normal `idle`/`committed`/absent journal with no pending quit-time update.
static BOOL update_startup_check(void) {
  int32_t cur = mb_host_app_version();
  if (cur <= 0 || script || update_is_child_window() || invar_getenv("INVAR_DRIVE") || invar_getenv("INVAR_DRIVE_B64")) return NO;
  NSString *stateDir = update_state_dir();
  NSFileManager *fm = NSFileManager.defaultManager;
  // (the lock before the journal: the updater writes this process's PID down and then lets go. Read the other way round,
  // a new build it starts could see no PID and then a free lock, and run `recover` on a trial that is being watched)
  BOOL held = update_helper_lock_held();
  NSDictionary *j = update_read_journal();
  NSString *phase = (j && [j[@"phase"] isKindOfClass:NSString.class]) ? j[@"phase"] : @"";
  long long trialBuild = (j && [j[@"trialBuild"] isKindOfClass:NSNumber.class]) ? [j[@"trialBuild"] longLongValue] : 0;
  long long trialPid = (j && [j[@"trialPid"] isKindOfClass:NSNumber.class]) ? [j[@"trialPid"] longLongValue] : 0;

  // 1. Interrupted swap/rollback or orphaned trial recovery.
  // Never spawn `recover` while `apply-mac` is actively supervising this trial process.
  BOOL needRecover = NO;
  if ([phase isEqualToString:@"swapping"] || [phase isEqualToString:@"rolling_back"]) {
    needRecover = YES;
  } else if ([phase isEqualToString:@"trial"]) {
    if (trialBuild != (long long)cur) {
      needRecover = YES;
    } else if (trialPid > 0 && trialPid != (long long)getpid()) {
      needRecover = YES;
    } else if (trialPid <= 0 && !held) {
      // No PID known: this build's first start (`recover` then takes it for the trial and writes its PID down).
      needRecover = YES;
    }
  }
  if (needRecover) {
    NSString *why = nil;
    NSString *helper = update_prepare_helper(&why);
    if (!helper) {
      update_log([NSString stringWithFormat:@"startup recovery skipped: %@", why ?: @"no helper"]);
    } else {
      NSString *acceptPath = [stateDir stringByAppendingPathComponent:[NSString stringWithFormat:@".recover-accept-%d-%u",
                                                                                                 (int)getpid(), arc4random()]];
      NSArray<NSString *> *args = @[
        @"recover",
        @"--state-dir", stateDir,
        @"--caller-pid", [NSString stringWithFormat:@"%d", (int)getpid()],
        @"--reopen", @"1",
        @"--accept-file", acceptPath,
      ];
      if (MB_MAC_UPDATER_SPAWN_ACCEPT(helper, args, acceptPath, &why)) {
        update_log([NSString stringWithFormat:@"startup recovery accepted handoff for phase %@; exiting for restore", phase]);
        update_applying_now = YES;
        update_quit_after_handoff();
        return YES;
      }
      [fm removeItemAtPath:acceptPath error:NULL];
      update_log([NSString stringWithFormat:@"startup recovery completed in-place for phase %@", phase]);
    }
    return NO;
  }

  // 2. Deferred next-launch handoff from a prior quit-time ready update (`pending-apply.json`).
  // Runs from the known-good old binary before window creation so 100% of swaps get full watchdog + rollback.
  // Verify targetPath ownership BEFORE removing `pending-apply.json` so another installation with the same
  // bundle ID never consumes or GCs this installation's pending update.
  if (!phase.length || [phase isEqualToString:@"idle"] || [phase isEqualToString:@"committed"]) {
    NSDictionary *pa = update_read_pending_apply();
    if (pa) {
      NSString *stagedPath = [pa[@"stagedPath"] isKindOfClass:NSString.class] ? pa[@"stagedPath"] : nil;
      NSString *targetPath = [pa[@"targetPath"] isKindOfClass:NSString.class] ? pa[@"targetPath"] : nil;
      long long newBuild = [pa[@"build"] isKindOfClass:NSNumber.class] ? [pa[@"build"] longLongValue] : 0;
      NSString *file = [pa[@"file"] isKindOfClass:NSString.class] ? pa[@"file"] : @"";
      double leftAt = [pa[@"markLeftAt"] isKindOfClass:NSNumber.class] ? [pa[@"markLeftAt"] doubleValue] : 0;
      NSURL *here = update_home();
      if (!targetPath.length || update_paths_equal(targetPath, here.path)) {
        if (!stagedPath.length || newBuild <= (long long)cur || update_is_bad_build(newBuild) ||
            ![fm fileExistsAtPath:stagedPath]) {
          [fm removeItemAtPath:update_pending_apply_path() error:NULL];
        } else if (update_left_waits(leftAt)) {
          update_keep_left(stagedPath, newBuild, file, leftAt);
          update_log([NSString stringWithFormat:@"build %lld was left out for its quarantine mark: kept, not tried again yet", newBuild]);
        } else if ([fm isWritableFileAtPath:here.URLByDeletingLastPathComponent.path]) {
          NSString *why = nil;
          NSString *helper = update_prepare_helper(&why);
          if (helper) {
            NSString *acceptPath = [stateDir stringByAppendingPathComponent:[NSString stringWithFormat:@".apply-accept-%d-%u",
                                                                                                       (int)getpid(), arc4random()]];
            NSArray<NSString *> *args = @[
              @"apply-mac",
              @"--target", here.path,
              @"--staged", stagedPath,
              @"--state-dir", stateDir,
              @"--build", [NSString stringWithFormat:@"%lld", newBuild],
              @"--prev-build", [NSString stringWithFormat:@"%d", cur],
              @"--wait-pid", [NSString stringWithFormat:@"%d", (int)getpid()],
              @"--reopen", @"1",
              @"--require-signed", @"1",
              @"--accept-file", acceptPath,
            ];
            if (MB_MAC_UPDATER_SPAWN_ACCEPT(helper, args, acceptPath, &why)) {
              [fm removeItemAtPath:update_pending_apply_path() error:NULL];
              update_log([NSString stringWithFormat:@"deferred next-launch handoff accepted for build %lld; exiting", newBuild]);
              update_applying_now = YES;
              update_quit_after_handoff();
              return YES;
            }
            [fm removeItemAtPath:acceptPath error:NULL];
            // Preserve pending-apply.json on slow-disk preflight timeout; remove on explicit helper rejection, but one for
            // a quarantine mark left: without its package kept, the app would download it again at each start.
            if (update_helper_status == MB_MAC_UPDATER_QUARANTINE_LEFT) {
              leftAt = NSDate.date.timeIntervalSince1970;
              update_write_pending_apply(stagedPath, here.path, newBuild, file, leftAt);
              update_keep_left(stagedPath, newBuild, file, leftAt);
              update_error = why ?: @"";
            } else if (!why || ![why containsString:@"in time"]) {
              [fm removeItemAtPath:update_pending_apply_path() error:NULL];
            }
            update_log([NSString stringWithFormat:@"deferred next-launch handoff rejected (%@); continuing in build %d",
                                                  why ?: @"unknown", cur]);
          } else {
            [fm removeItemAtPath:update_pending_apply_path() error:NULL];
            update_log([NSString stringWithFormat:@"deferred next-launch handoff skipped: %@", why ?: @"no helper"]);
          }
        }
      }
    }
    update_gc_staged(nil, update_staged.path);
    update_sweep_stray_apps(update_staged.path);
  }
  return NO;
}

// First-frame Boot Commit: confirms health to the updater helper ONLY after the app explicitly confirmed
// core/startup readiness (`mb_host_update_mark_ready`) and the first real frame rendered cleanly.
// Zero helper spawns when no matching trial is active in `state.json`.
// The updater writes `trial` down only after the swap, so a build its person opened in between may still read
// `swapping` here: while the updater is at it (it holds the lock), the journal is read again a moment later, frame or
// no frame. Said to nobody, the build would be taken for a sick one, rolled back and never installed again.
// It lets the lock go only once `trial` is written: a lock found free after `swapping` was read is a reason to read
// once more, and `swapping` still there then is an update cut off, which the start-up check settles.
static void update_commit_health_once(void) {
  if (update_health_sent || !update_app_ready || settle || record_dir || script || update_is_child_window()) return;
  int32_t cur = mb_host_app_version();
  if (cur <= 0) return;
  update_health_sent = YES;
  NSDictionary *j = update_read_journal();
  if ([j[@"phase"] isEqual:@"swapping"]) {
    if (update_helper_lock_held()) {
      dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 50 * NSEC_PER_MSEC), dispatch_get_main_queue(), ^{
        update_health_sent = NO;
        update_commit_health_once();
      });
      return;
    }
    j = update_read_journal();
  }
  if (!j) return;
  NSString *phase = [j[@"phase"] isKindOfClass:NSString.class] ? j[@"phase"] : @"";
  long long trialBuild = [j[@"trialBuild"] isKindOfClass:NSNumber.class] ? [j[@"trialBuild"] longLongValue] : 0;
  NSString *targetPath = [j[@"targetPath"] isKindOfClass:NSString.class] ? j[@"targetPath"] : @"";
  NSURL *here = update_home();
  if (![phase isEqualToString:@"trial"] || trialBuild != (long long)cur) return;
  if (targetPath.length && !update_paths_equal(here.path, targetPath)) {
    update_log([NSString stringWithFormat:@"commit-health skipped: running bundle %@ does not match trial target %@",
                                          here.path, targetPath]);
    return;
  }

  NSString *stateDir = update_state_dir();
  NSString *bundlePath = here.path;
  pid_t myPid = getpid();
  dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
    NSString *why = nil;
    NSString *helper = update_prepare_helper(&why);
    if (!helper) {
      update_log([NSString stringWithFormat:@"commit-health skipped: %@", why ?: @"no helper"]);
      return;
    }
    NSArray<NSString *> *args = @[
      @"commit-health",
      @"--state-dir", stateDir,
      @"--build", [NSString stringWithFormat:@"%d", cur],
      @"--pid", [NSString stringWithFormat:@"%d", (int)myPid],
      @"--bundle-path", bundlePath,
    ];
    if (MB_MAC_UPDATER_SPAWN(helper, args, NO, &why))
      update_log([NSString stringWithFormat:@"committed health for build %d (pid %d)", cur, (int)myPid]);
    else
      update_log([NSString stringWithFormat:@"commit-health failed: %@", why ?: @"unknown"]);
  });
}

// One try of the download (a data task, its bytes appended to the part as they come): whether the file is whole, or
// why not (`retry`: a cut connection or the server's trouble, tried again; else given up at once; `longer`: more bytes
// than the feed's size came, not the feed's file, which no try again of the same request mends). `fresh`: the whole of
// it from its first byte, past any cache between (no range, no-cache).
@interface MBUpdateFetch : NSObject <NSURLSessionDataDelegate>
@property(nonatomic, strong) NSFileHandle *out;
@property(nonatomic) long long done, size;
@property(nonatomic) BOOL longer;
@property(nonatomic) NSInteger status;
@property(nonatomic, strong) NSError *error;
@property(nonatomic, strong) dispatch_semaphore_t finished;
@end
@implementation MBUpdateFetch
- (void)URLSession:(NSURLSession *)s
              dataTask:(NSURLSessionDataTask *)t
    didReceiveResponse:(NSURLResponse *)r
     completionHandler:(void (^)(NSURLSessionResponseDisposition))h {
  self.status = [(NSHTTPURLResponse *)r statusCode];
  if (self.status == 200) {
    [self.out truncateFileAtOffset:0];
    self.done = 0;
  }
  h(self.status == 200 || self.status == 206 ? NSURLSessionResponseAllow : NSURLSessionResponseCancel);
}
- (void)URLSession:(NSURLSession *)s dataTask:(NSURLSessionDataTask *)t didReceiveData:(NSData *)d {
  if (self.longer) return;
  if (self.size > 0 && self.done + (long long)d.length > self.size) {
    self.longer = YES;
    [t cancel];
    return;
  }
  [self.out writeData:d];
  self.done += d.length;
  if (self.size > 0) update_say(@"downloading", (int)(self.done * 100 / self.size), nil);
}
- (void)URLSession:(NSURLSession *)s task:(NSURLSessionTask *)t didCompleteWithError:(NSError *)e {
  self.error = e;
  dispatch_semaphore_signal(self.finished);
}
@end

static BOOL update_fetch(NSURL *url, NSString *part, long long size, BOOL fresh, BOOL *retry, BOOL *longer, NSString **why) {
  if (fresh) [NSFileManager.defaultManager removeItemAtPath:part error:NULL];
  if (![NSFileManager.defaultManager fileExistsAtPath:part])
    [NSFileManager.defaultManager createFileAtPath:part contents:nil attributes:nil];
  MBUpdateFetch *f = [MBUpdateFetch new];
  f.out = [NSFileHandle fileHandleForWritingAtPath:part];
  f.done = (long long)[f.out seekToEndOfFile];
  f.size = size;
  f.finished = dispatch_semaphore_create(0);
  NSURLSessionConfiguration *cfg = NSURLSessionConfiguration.ephemeralSessionConfiguration;
  cfg.timeoutIntervalForRequest = 30;
  cfg.requestCachePolicy = NSURLRequestReloadIgnoringLocalCacheData;
  NSURLSession *session = [NSURLSession sessionWithConfiguration:cfg delegate:f delegateQueue:nil];
  NSMutableURLRequest *rq = [NSMutableURLRequest requestWithURL:url];
  if (fresh) {
    [rq setValue:@"no-cache" forHTTPHeaderField:@"Cache-Control"];
    [rq setValue:@"no-cache" forHTTPHeaderField:@"Pragma"];
  } else if (f.done > 0) {
    [rq setValue:[NSString stringWithFormat:@"bytes=%lld-", f.done] forHTTPHeaderField:@"Range"];
  }
  [[session dataTaskWithRequest:rq] resume];
  dispatch_semaphore_wait(f.finished, DISPATCH_TIME_FOREVER);
  [session finishTasksAndInvalidate];
  [f.out closeFile];
  *retry = NO;
  *longer = f.longer;
  if (f.longer) {
    *why = [NSString stringWithFormat:@"more than the feed's %lld bytes came", size];
    return NO;
  }
  if (f.status == 416) return YES;
  if (f.status != 200 && f.status != 206) {
    *why = f.status ? [NSString stringWithFormat:@"status %ld", (long)f.status] : (f.error.localizedDescription ?: @"failed");
    *retry = f.status == 0 || f.status >= 500;
    return NO;
  }
  if (f.error) {
    *why = f.error.localizedDescription;
    *retry = YES;
    return NO;
  }
  if (size > 0 && f.done < size) {
    *why = [NSString stringWithFormat:@"connection closed at %lld of %lld", f.done, size];
    *retry = YES;
    return NO;
  }
  return YES;
}

static NSString *update_sha256(NSString *path) {
  NSFileHandle *h = [NSFileHandle fileHandleForReadingAtPath:path];
  if (!h) return @"";
  CC_SHA256_CTX ctx;
  CC_SHA256_Init(&ctx);
  for (;;) {
    @autoreleasepool {
      NSData *d = [h readDataOfLength:1 << 20];
      if (d.length == 0) break;
      CC_SHA256_Update(&ctx, d.bytes, (CC_LONG)d.length);
    }
  }
  [h closeFile];
  unsigned char md[CC_SHA256_DIGEST_LENGTH];
  CC_SHA256_Final(md, &ctx);
  NSMutableString *s = [NSMutableString string];
  for (int i = 0; i < CC_SHA256_DIGEST_LENGTH; i++) [s appendFormat:@"%02x", md[i]];
  return s;
}

static void update_leave_only(NSString *dir, NSArray<NSString *> *keep) {
  NSFileManager *fm = NSFileManager.defaultManager;
  [fm createDirectoryAtPath:dir withIntermediateDirectories:YES attributes:nil error:NULL];
  for (NSString *f in [fm contentsOfDirectoryAtPath:dir error:NULL])
    if (![keep containsObject:f]) [fm removeItemAtPath:[dir stringByAppendingPathComponent:f] error:NULL];
}

static NSString *update_get(NSString *dir, NSURL *url, NSString *sha256, long long size, NSString *name, NSString **why);
static NSString *update_download(NSString *dir, NSURL *url, NSString *sha256, long long size, NSString *name,
                                 NSString **why) {
  update_leave_only(dir, @[ name, [name stringByAppendingString:@".part"] ]);
  return update_get(dir, url, sha256, size, name, why);
}

static NSString *update_get(NSString *dir, NSURL *url, NSString *sha256, long long size, NSString *name, NSString **why) {
  NSFileManager *fm = NSFileManager.defaultManager;
  NSString *zip = [dir stringByAppendingPathComponent:name];
  NSString *part = [zip stringByAppendingString:@".part"];
  if ([fm fileExistsAtPath:zip]) {
    if ([update_sha256(zip) caseInsensitiveCompare:sha256] == NSOrderedSame) return zip;
    [fm removeItemAtPath:zip error:NULL];
  }
  long long have = (long long)[[fm attributesOfItemAtPath:part error:NULL] fileSize];
  if (size > 0 && have > size) [fm removeItemAtPath:part error:NULL], have = 0;
  if (size > 0) update_say(@"downloading", (int)(have * 100 / size), nil);
  // Bytes that are not the feed's (more than its size, another SHA-256) are never a cut connection: never "retrying".
  // They are asked once more whole, past any cache between (a copy a cache kept of a file put again under its name,
  // FB-138), then given up as "mismatch", what the app tells as such.
  const int retries = 6;
  int failures = 0;
  BOOL fresh = NO, nowFresh = NO;
  NSString *got = nil;
  for (;;) {
    long long before = (long long)[[fm attributesOfItemAtPath:part error:NULL] fileSize];
    BOOL retry = NO, longer = NO;
    *why = nil;
    BOOL whole = update_fetch(url, part, size, nowFresh, &retry, &longer, why);
    nowFresh = NO;
    if (whole) {
      got = update_sha256(part);
      if ([got caseInsensitiveCompare:sha256] == NSOrderedSame) break;
      *why = @"its SHA-256 is not the feed's";
      longer = YES;
    }
    if (longer) {
      update_log([NSString stringWithFormat:@"%@: not the feed's file: %@%@", url, *why, fresh ? @"" : @"; asked again whole, past caches"]);
      [fm removeItemAtPath:part error:NULL];
      if (fresh) {
        *why = @"mismatch";
        return nil;
      }
      fresh = nowFresh = YES;
      update_say(@"downloading", 0, nil);
      continue;
    }
    if (!retry) return nil;
    if ((long long)[[fm attributesOfItemAtPath:part error:NULL] fileSize] > before) failures = 0;
    if (++failures >= retries) return nil;
    update_say(@"retrying", -2, nil);
    [NSThread sleepForTimeInterval:(double)(1 << (failures - 1))];
    update_say(@"downloading", -2, nil);
  }
  if (![fm moveItemAtPath:part toPath:zip error:NULL]) {
    *why = @"incomplete";
    return nil;
  }
  update_log([NSString stringWithFormat:@"%@ downloaded, sha256 %@ as the feed says", name, got]);
  return zip;
}

static unsigned char *update_old_file(void *root, const char *rel, size_t *size) {
  NSString *path = [(__bridge NSString *)root stringByAppendingPathComponent:@(rel)];
  FILE *f = fopen(path.fileSystemRepresentation, "rb");
  if (!f) return NULL;
  unsigned char *b = NULL;
  off_t n = (fseeko(f, 0, SEEK_END) == 0) ? ftello(f) : -1;
  if (n >= 0 && fseeko(f, 0, SEEK_SET) == 0 && (b = malloc(n ? (size_t)n : 1)) && fread(b, 1, (size_t)n, f) != (size_t)n) {
    free(b);
    b = NULL;
  }
  fclose(f);
  if (b) *size = (size_t)n;
  return b;
}

static int update_made_bytes(void *out, const unsigned char *b, size_t n) { return fwrite(b, 1, n, (FILE *)out) == n; }

static NSString *update_by_delta(NSString *dir, NSDictionary *d, NSString *name, NSString **why) {
  NSFileManager *fm = NSFileManager.defaultManager;
  NSString *(^text)(NSString *) = ^NSString *(NSString *key) {
    return [d isKindOfClass:NSDictionary.class] && [d[key] isKindOfClass:NSString.class] ? d[key] : @"";
  };
  long long (^number)(NSString *) = ^long long(NSString *key) {
    return [d isKindOfClass:NSDictionary.class] && [d[key] isKindOfClass:NSNumber.class] ? [d[key] longLongValue] : 0;
  };
  NSURL *url = [NSURL URLWithString:text(@"url")];
  NSString *sha256 = text(@"sha256"), *makes = text(@"makes_sha256");
  long long size = number(@"size"), made_size = number(@"makes_size");
  if (!url || sha256.length != 64 || makes.length != 64 || size <= 0 || made_size <= 0) {
    *why = @"not a delta this host takes";
    return nil;
  }
  NSString *delta = [name stringByAppendingString:@".delta"], *made = [name stringByAppendingString:@".raw"];
  update_leave_only(dir, @[ name, [name stringByAppendingString:@".part"], delta, [delta stringByAppendingString:@".part"], made ]);
  if ([fm fileExistsAtPath:[dir stringByAppendingPathComponent:name]]) return nil;
  NSString *out = [dir stringByAppendingPathComponent:made];
  if ([fm fileExistsAtPath:out]) {
    if ([update_sha256(out) caseInsensitiveCompare:makes] == NSOrderedSame) {
      update_log([NSString stringWithFormat:@"%@ made before, sha256 %@ as the feed says", made, makes]);
      return out;
    }
    [fm removeItemAtPath:out error:NULL];
  }
  NSString *got = update_get(dir, url, sha256, size, delta, why);
  if (!got) {
    [fm removeItemAtPath:[[dir stringByAppendingPathComponent:delta] stringByAppendingString:@".part"] error:NULL];
    *why = [NSString stringWithFormat:@"not downloaded (%@)", *why ?: @"failed"];
    return nil;
  }
  NSData *bytes = [NSData dataWithContentsOfFile:got options:NSDataReadingMappedIfSafe error:NULL];
  NSString *part = [out stringByAppendingString:@".part"], *root = NSBundle.mainBundle.bundlePath;
  FILE *f = bytes ? fopen(part.fileSystemRepresentation, "wb") : NULL;
  const char *e = !bytes ? "not read" : !f ? "can't write the made zip"
                                          : ud_apply(bytes.bytes, bytes.length, update_old_file, (__bridge void *)root,
                                                     update_made_bytes, f, (uint64_t)made_size);
  if (f && fclose(f) != 0 && !e) e = "the made package could not be written";
  bytes = nil;
  [fm removeItemAtPath:got error:NULL];
  NSString *sum = e ? nil : update_sha256(part);
  if (!e && (long long)[[fm attributesOfItemAtPath:part error:NULL] fileSize] != made_size) e = "the made zip is not the size the feed says";
  else if (!e && [sum caseInsensitiveCompare:makes] != NSOrderedSame) e = "the made zip is not the one the feed says (SHA-256)";
  if (!e && ![fm moveItemAtPath:part toPath:out error:NULL]) e = "the made zip not kept";
  if (e) {
    [fm removeItemAtPath:part error:NULL];
    *why = @(e);
    return nil;
  }
  update_log([NSString stringWithFormat:@"%@ made from a delta of %lld bytes, sha256 %@ as the feed says", made, size, sum]);
  return out;
}

static BOOL update_signed_as_this(NSURL *app, NSString **why) {
  static OSStatus (*copy_self)(SecCSFlags, SecCodeRef *);
  static OSStatus (*copy_designated)(SecStaticCodeRef, SecCSFlags, SecRequirementRef *);
  static OSStatus (*static_create)(CFURLRef, SecCSFlags, SecStaticCodeRef *);
  static OSStatus (*check_validity)(SecStaticCodeRef, SecCSFlags, SecRequirementRef);
  static dispatch_once_t once;
  dispatch_once(&once, ^{
    void *sec = dlopen("/System/Library/Frameworks/Security.framework/Security", RTLD_LAZY);
    if (!sec) return;
    copy_self = dlsym(sec, "SecCodeCopySelf");
    copy_designated = dlsym(sec, "SecCodeCopyDesignatedRequirement");
    static_create = dlsym(sec, "SecStaticCodeCreateWithPath");
    check_validity = dlsym(sec, "SecStaticCodeCheckValidity");
  });
  if (!copy_self || !copy_designated || !static_create || !check_validity) {
    *why = @"no code signing here";
    return NO;
  }
  SecCodeRef me = NULL;
  SecRequirementRef req = NULL;
  SecStaticCodeRef it = NULL;
  OSStatus st = copy_self(kSecCSDefaultFlags, &me);
  if (st == errSecSuccess) st = copy_designated((SecStaticCodeRef)me, kSecCSDefaultFlags, &req);
  if (st == errSecSuccess) st = static_create((__bridge CFURLRef)app, kSecCSDefaultFlags, &it);
  if (st == errSecSuccess)
    st = check_validity(it, kSecCSCheckAllArchitectures | kSecCSCheckNestedCode | kSecCSStrictValidate, req);
  if (me) CFRelease(me);
  if (req) CFRelease(req);
  if (it) CFRelease(it);
  if (st != errSecSuccess) *why = [NSString stringWithFormat:@"not signed as this app (%d)", (int)st];
  return st == errSecSuccess;
}

static BOOL update_os_satisfies(NSString *minVer) {
  if (![minVer isKindOfClass:NSString.class] || !minVer.length) return YES;
  NSArray<NSString *> *parts = [minVer componentsSeparatedByString:@"."];
  NSOperatingSystemVersion cur = NSProcessInfo.processInfo.operatingSystemVersion;
  long req[3] = {0, 0, 0};
  for (NSUInteger i = 0; i < parts.count && i < 3; i++) req[i] = parts[i].integerValue;
  if (cur.majorVersion != req[0]) return cur.majorVersion > req[0];
  if (cur.minorVersion != req[1]) return cur.minorVersion > req[1];
  return cur.patchVersion >= req[2];
}

#ifndef MB_MAC_UPDATER_HOME
static NSURL *mac_default_update_home(void) {
  static Boolean (*is_translocated)(CFURLRef, bool *, CFErrorRef *);
  static CFURLRef (*original_of)(CFURLRef, CFErrorRef *);
  static dispatch_once_t once;
  dispatch_once(&once, ^{
    void *sec = dlopen("/System/Library/Frameworks/Security.framework/Security", RTLD_LAZY);
    if (!sec) return;
    is_translocated = dlsym(sec, "SecTranslocateIsTranslocatedURL");
    original_of = dlsym(sec, "SecTranslocateCreateOriginalPathForURL");
  });
  NSURL *here = NSBundle.mainBundle.bundleURL;
  bool moved = false;
  if (!is_translocated || !original_of || !is_translocated((__bridge CFURLRef)here, &moved, NULL) || !moved) return here;
  CFURLRef from = original_of((__bridge CFURLRef)here, NULL);
  return from ? (NSURL *)CFBridgingRelease(from) : here;
}
#define MB_MAC_UPDATER_HOME() mac_default_update_home()
#endif

static NSURL *update_home(void) { return MB_MAC_UPDATER_HOME(); }

static BOOL update_same_volume(NSString *a, NSString *b) {
  struct statfs sa, sb;
  if (statfs(a.fileSystemRepresentation, &sa) != 0 || statfs(b.fileSystemRepresentation, &sb) != 0) return NO;
  return sa.f_fsid.val[0] == sb.f_fsid.val[0] && sa.f_fsid.val[1] == sb.f_fsid.val[1];
}

// Durable staging root: Application Support when on the same APFS volume as the installed app (standard macOS layout),
// otherwise a durable hidden sibling directory on the target volume so APFS `RENAME_SWAP` stays atomic.
static NSString *update_stage_root(NSURL *target) {
  NSString *stateDir = update_state_dir();
  NSFileManager *fm = NSFileManager.defaultManager;
  [fm createDirectoryAtPath:stateDir withIntermediateDirectories:YES attributes:nil error:NULL];
  update_never_index(stateDir);
  NSString *targetParent = target.URLByDeletingLastPathComponent.path ?: @"/Applications";
  if (update_same_volume(stateDir, targetParent)) {
    return [stateDir stringByAppendingPathComponent:@"staged"];
  }
  return [targetParent stringByAppendingPathComponent:[NSString stringWithFormat:@".%@.updater-stage", update_bundle_id()]];
}

// Unzip the release into a durable staging directory (never NSItemReplacementDirectory) and verify bundle integrity,
// version, OS minimum, executable bit, and strict code signature.
static NSURL *update_stage(NSString *zip, NSString *activeStagedPath, long long *outBuild, NSString **why) {
  NSFileManager *fm = NSFileManager.defaultManager;
  NSURL *here = update_home();
  NSString *root = update_stage_root(here);
  NSError *e = nil;
  if (![fm createDirectoryAtPath:root withIntermediateDirectories:YES attributes:nil error:&e] ||
      !update_is_real_dir(root)) {
    *why = [NSString stringWithFormat:@"can't create staging dir %@: %@", root, e.localizedDescription ?: @"not a real directory"];
    return nil;
  }
  update_never_index(root);
  NSString *slotName = [NSString stringWithFormat:@"stage-%d-%u", (int)getpid(), arc4random()];
  NSURL *stage = [NSURL fileURLWithPath:[root stringByAppendingPathComponent:slotName]];
  update_gc_staged(stage.path, activeStagedPath);
  if (![fm createDirectoryAtURL:stage withIntermediateDirectories:YES attributes:nil error:&e]) {
    *why = [NSString stringWithFormat:@"can't write stage %@: %@", stage.path, e.localizedDescription];
    return nil;
  }
  [[NSString stringWithFormat:@"%d %lld\n", (int)getpid(), update_proc_started(getpid())]
      writeToFile:[stage.path stringByAppendingPathComponent:MB_MAC_UPDATER_STAGE_LEASE]
       atomically:YES
         encoding:NSUTF8StringEncoding
            error:NULL];
  NSTask *unzip = [NSTask new];
  unzip.launchPath = @"/usr/bin/ditto";
  unzip.arguments = @[ @"-x", @"-k", zip, stage.path ];
  [unzip launch];
  [unzip waitUntilExit];
  NSURL *unpacked = nil;
  for (NSURL *u in [fm contentsOfDirectoryAtURL:stage includingPropertiesForKeys:nil options:0 error:NULL])
    if ([u.pathExtension isEqualToString:@"app"]) unpacked = u;
  // (kept as MB_MAC_UPDATER_STAGED_NAME, never `*.app`, from here until it is swapped in)
  NSURL *app = nil;
  if (unpacked) {
    NSURL *kept = [stage URLByAppendingPathComponent:MB_MAC_UPDATER_STAGED_NAME isDirectory:YES];
    if ([fm moveItemAtURL:unpacked toURL:kept error:NULL]) app = kept;
  }
  NSBundle *b = app ? [NSBundle bundleWithURL:app] : nil;
  long long ver = b ? [[b objectForInfoDictionaryKey:@"CFBundleVersion"] longLongValue] : 0;
  NSString *minOs = b ? [b objectForInfoDictionaryKey:@"LSMinimumSystemVersion"] : nil;
  NSString *exeName = b ? [b objectForInfoDictionaryKey:@"CFBundleExecutable"] : nil;
  NSString *exePath = (app && exeName.length) ? [app.path stringByAppendingPathComponent:[@"Contents/MacOS" stringByAppendingPathComponent:exeName]] : nil;
  if (unzip.terminationStatus != 0 || !b) *why = @"incomplete";
  else if (![b.bundleIdentifier isEqualToString:NSBundle.mainBundle.bundleIdentifier])
    *why = [NSString stringWithFormat:@"another app (%@)", b.bundleIdentifier];
  else if (ver <= (long long)mb_host_app_version())
    *why = @"not newer";
  else if (update_is_bad_build(ver))
    *why = [NSString stringWithFormat:@"build %lld was quarantined after a previous failed update", ver];
  else if (!update_os_satisfies(minOs))
    *why = [NSString stringWithFormat:@"requires macOS %@ or later", minOs];
  else if (!exePath.length || ![fm isExecutableFileAtPath:exePath])
    *why = @"missing executable";
  else update_signed_as_this(app, why);
  if (*why) {
    [fm removeItemAtURL:stage error:NULL];
    return nil;
  }
  if (outBuild) *outBuild = ver;
  return app;
}

// The app run again (@hostapi.relaunch: window op 14). What it does as relaunch_argv.h's mb_relaunch_plan says for this
// run (embedded in another program's window, a window of the app's own beside the first, quitting (mac_quitting),
// asked already, an update's helper or the app put in place and reopened as this one quits (update_reopens: not one
// only put in place at quit, update_apply_at_quit), a program to run): a shell started now that waits for this process
// to be gone (up to 5 s, as Windows' waits: relaunch_argv.h) and then opens the app's bundle again through
// LaunchServices (the app's one run: what it opens with a second time goes to the run there; the opener's environment
// goes with it) or, a program run bare, runs it, with this one's environment and arguments (the system's own `-psn_`
// left out: a link comes as an Apple event, not in them); then this one quits as the app's Quit does (mb_host_exit),
// after the handler or frame that asked. The shell inherits no descriptor but those of the three standard ones that
// are open (mac_relaunch_spawn). 1: under way (or the update does it); 0: nothing done. A downloaded update put in
// place as this one quits (update_apply_at_quit) is what runs.

// `argv` (/bin/sh and its words) started on its own, its session its own, with this process's environment and
// standard descriptors where they are open (one closed is not asked for: posix_spawn would refuse the whole spawn).
__attribute__((unused)) static int mac_relaunch_spawn(char *const *argv) {
  posix_spawnattr_t attr;
  posix_spawn_file_actions_t actions;
  posix_spawnattr_init(&attr);
  posix_spawn_file_actions_init(&actions);
  short flags = POSIX_SPAWN_CLOEXEC_DEFAULT;
#ifdef POSIX_SPAWN_SETSID
  flags |= POSIX_SPAWN_SETSID;
#endif
  posix_spawnattr_setflags(&attr, flags);
  for (int fd = 0; fd <= 2; fd++)
    if (fcntl(fd, F_GETFD) != -1) posix_spawn_file_actions_addinherit_np(&actions, fd);
  pid_t child = 0;
  int rc = posix_spawn(&child, argv[0], &actions, &attr, argv, *_NSGetEnviron());
  posix_spawn_file_actions_destroy(&actions);
  posix_spawnattr_destroy(&attr);
  return rc;
}

// (the shell started, and this one quitting after it: a test's own in their place)
#ifndef MB_MAC_RELAUNCH_SPAWN
#define MB_MAC_RELAUNCH_SPAWN(argv) mac_relaunch_spawn(argv)
#endif
#ifndef MB_MAC_RELAUNCH_QUIT
#define MB_MAC_RELAUNCH_QUIT() mb_host_exit(0)
#endif

static int32_t mac_relaunch(void) {
  BOOL bundle = in_bundle();
  NSString *target = bundle ? NSBundle.mainBundle.bundlePath : NSBundle.mainBundle.executablePath;
  int plan = mb_relaunch_plan(embed_mode, window_run(), mac_quitting, relaunch_asked, update_reopens, target.length > 0);
  if (plan == MB_RELAUNCH_BY_UPDATE) relaunch_asked = YES;
  if (plan != MB_RELAUNCH_SPAWN) return plan == MB_RELAUNCH_BY_UPDATE;
  NSArray<NSString *> *all = NSProcessInfo.processInfo.arguments;
  NSMutableArray<NSString *> *kept = [NSMutableArray array];
  for (NSUInteger i = 1; i < all.count; i++)
    if (![all[i] hasPrefix:@"-psn_"]) [kept addObject:all[i]];
  char script[512];
  if (!mb_relaunch_wait_script(script, sizeof script, (long)getpid(), 100, bundle)) return 0;
  NSUInteger argc = 4 + kept.count;
  char **argv = calloc(argc + 1, sizeof(char *));
  if (!argv) return 0;
  argv[0] = "/bin/sh", argv[1] = "-c", argv[2] = script, argv[3] = (char *)target.fileSystemRepresentation;
  for (NSUInteger i = 0; i < kept.count; i++) argv[4 + i] = (char *)kept[i].UTF8String;
  int rc = MB_MAC_RELAUNCH_SPAWN(argv);
  free(argv);
  fprintf(stdout, "mac: relaunch: %s%s\n", rc == 0 ? "started, this one quits" : "not started: ", rc == 0 ? "" : strerror(rc));
  fflush(stdout);
  if (rc != 0) return 0;
  relaunch_asked = YES;
  dispatch_async(dispatch_get_main_queue(), ^{
    MB_MAC_RELAUNCH_QUIT();
  });
  return 1;
}

// Defer quit-time updates to the next launch of this known-good bundle by writing `<state_dir>/pending-apply.json`
// when an external updater helper is configured; for standalone apps without a bundled helper, falls back to atomic
// in-place `replaceItemAtURL` (skipped during OS power-off/reboot).
static void update_apply_at_quit(void) {
  if (update_powering_off_now() || update_applying_now || update_is_child_window()) return;
  NSURL *app = update_staged;
  long long newBuild = update_staged_build;
  if (!app || newBuild <= 0 || ![update_phase isEqualToString:@"ready"]) return;
  update_staged = nil;
  update_staged_build = 0;
  update_applying_now = YES;
  NSFileManager *fm = NSFileManager.defaultManager;
  NSURL *here = update_home();
  if (!MB_MAC_UPDATER_HELPER_CONFIGURED()) {
    struct stat prevSt;
    BOOL hasPrev = (lstat(here.fileSystemRepresentation, &prevSt) == 0 && S_ISDIR(prevSt.st_mode));
    NSError *e = nil;
    if ([fm replaceItemAtURL:here withItemAtURL:app backupItemName:nil options:0 resultingItemURL:NULL error:&e]) {
      update_refresh_bundle(here, hasPrev, hasPrev ? prevSt.st_mtimespec.tv_sec : 0);
      update_log([NSString stringWithFormat:@"build %lld replaced in place as this one quits (no updater helper)", newBuild]);
    } else {
      update_log([NSString stringWithFormat:@"not put in place as this one quits: %@", e.localizedDescription]);
    }
    [fm removeItemAtURL:app.URLByDeletingLastPathComponent error:NULL];
    return;
  }
  NSString *helperSrc = MB_MAC_UPDATER_HELPER();
  if (!helperSrc.length || ![fm isExecutableFileAtPath:helperSrc]) {
    update_log(@"quit-time update skipped: updater helper missing from app bundle");
    return;
  }
  if (update_write_pending_apply(app.path, here.path, newBuild, update_file, 0))
    update_log([NSString stringWithFormat:@"recorded deferred next-launch update for build %lld", newBuild]);
  else
    update_log([NSString stringWithFormat:@"failed to write deferred next-launch update for build %lld", newBuild]);
}

// Extract numeric build from standard release filenames (`*-0.1.<N>-arm64-mac.zip` or `*-<N>-arm64-mac.zip`)
// so quarantined builds in `state.json["badBuilds"]` are skipped BEFORE downloading.
static long long update_build_from_filename(NSString *name) {
  if (!name.length) return 0;
  NSRegularExpression *re = [NSRegularExpression regularExpressionWithPattern:@"(?:0\\.1\\.|-)([0-9]{2,})-arm64-mac\\.zip$"
                                                                      options:0 error:NULL];
  NSTextCheckingResult *m = [re firstMatchInString:name options:0 range:NSMakeRange(0, name.length)];
  if (!m || m.numberOfRanges < 2) return 0;
  NSRange r = [m rangeAtIndex:1];
  return r.location != NSNotFound ? [[name substringWithRange:r] longLongValue] : 0;
}

void mb_host_update_fetch(moonbit_string_t url_s, moonbit_string_t sha256_s, double size, moonbit_string_t name_s,
                          int32_t now, moonbit_string_t delta_s) {
  if (update_working || mb_host_app_version() <= 0) return;
  NSURL *url = [NSURL URLWithString:mb_ns_from_string(url_s)];
  NSString *sha256 = mb_ns_from_string(sha256_s), *name = mb_ns_from_string(name_s).lastPathComponent;
  NSData *delta_json = [mb_ns_from_string(delta_s) dataUsingEncoding:NSUTF8StringEncoding];
  if (!url || !name.length) return;
  if ([update_phase isEqualToString:@"installing"] ||
      ([name isEqualToString:update_file] && [update_phase isEqualToString:@"ready"]))
    return;
  // (one whose record names no file is known by its build)
  if (update_left_at > 0 && update_staged && !update_file.length && update_staged_build > 0 &&
      update_build_from_filename(name) == update_staged_build) {
    update_file = name;
    mb_host_outside(MB_OUTSIDE_UPDATE, 1, -1);
    [the_view requestFrame];
  }
  // Left out for its quarantine mark: the package is here, not to be downloaded again.
  if (update_left_at > 0 && update_staged && [name isEqualToString:update_file] &&
      [NSFileManager.defaultManager fileExistsAtPath:update_staged.path]) {
    if (!now && update_left_waits(update_left_at)) return;
    update_left_at = 0;
    // (its record goes too: a try that ends another way, or a run killed first, is not to be told at the next start as
    // the mark that stayed then)
    if (update_paths_equal(update_read_pending_apply()[@"stagedPath"], update_staged.path))
      [NSFileManager.defaultManager removeItemAtPath:update_pending_apply_path() error:NULL];
    update_phase = @"ready";
    update_percent = -1;
    update_error = @"";
    update_code = 0;
    mb_host_outside(MB_OUTSIDE_UPDATE, 1, 1);
    [the_view requestFrame];
    return;
  }
  long long hintedBuild = update_build_from_filename(name);
  if (hintedBuild > 0 && update_is_bad_build(hintedBuild)) {
    update_log([NSString stringWithFormat:@"skipping fetch of %@: build %lld was quarantined after a previous failed update",
                                          name, hintedBuild]);
    // (a check of its own stays quiet and leaves the phase as it was, as on Linux and Windows: what a press was told
    // stays said; the person's press is told why, never a key that does nothing)
    if (now) {
      update_file = name;
      update_phase = @"failed";
      update_percent = -1;
      update_error = @"quarantined";
      update_code = 0;
      mb_host_outside(MB_OUTSIDE_UPDATE, 1, -1);
      [the_view requestFrame];
    }
    return;
  }
  NSURL *old_staged = update_staged;
  update_staged = nil;
  update_staged_build = 0;
  update_left_at = 0;
  NSString *dl_dir = [update_state_dir() stringByAppendingPathComponent:@"downloads"];
  update_working = YES;
  update_file = name;
  update_phase = @"downloading";
  update_percent = -1;
  update_error = @"";
  mb_host_outside(MB_OUTSIDE_UPDATE, 1, 0);
  dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
    if (old_staged) [NSFileManager.defaultManager removeItemAtURL:old_staged.URLByDeletingLastPathComponent error:NULL];
    NSString *why = nil;
    NSURL *app = nil;
    long long stagedBuild = 0;
    if (delta_json.length) {
      id d = [NSJSONSerialization JSONObjectWithData:delta_json options:0 error:NULL];
      NSString *made = update_by_delta(dl_dir, d, name, &why);
      if (made) {
        why = nil;
        app = update_stage(made, nil, &stagedBuild, &why);
        if (!app) [NSFileManager.defaultManager removeItemAtPath:made error:NULL];
      }
      if (!app && why) update_log([NSString stringWithFormat:@"delta not used: %@", why]);
      why = nil;
    }
    NSString *zip = app ? nil : update_download(dl_dir, url, sha256, (long long)size, name, &why);
    if (!app) app = zip ? update_stage(zip, nil, &stagedBuild, &why) : nil;
    if (!app) {
      update_log([NSString stringWithFormat:@"failed: %@", why]);
      update_say(@"failed", -1, why);
      return;
    }
    update_log([NSString stringWithFormat:@"%@ (build %lld) ready in durable staging", app.path, stagedBuild]);
    dispatch_async(dispatch_get_main_queue(), ^{
      update_staged = app;
      update_staged_build = stagedBuild;
      BOOL changed = ![@"ready" isEqualToString:update_phase] || update_percent != -1;
      update_phase = @"ready";
      update_percent = -1;
      update_error = @"";
      update_working = NO;
      if (changed) {
        mb_host_outside(MB_OUTSIDE_UPDATE, 1, 1);
        [the_view requestFrame];
      }
    });
  });
}

void mb_host_update_apply(moonbit_string_t said) {
  (void)said;
  if (update_powering_off_now()) {
    update_log(@"refusing update apply during system power-off");
    update_say(@"failed", -1, @"system is shutting down");
    return;
  }
  NSURL *app = update_staged;
  long long newBuild = update_staged_build;
  if (!app || newBuild <= 0 || ![update_phase isEqualToString:@"ready"]) return;
  NSString *stateDir = update_state_dir();
  NSURL *here = update_home();
  int32_t curBuild = mb_host_app_version();
  NSFileManager *fm = NSFileManager.defaultManager;
  if (update_is_bad_build(newBuild)) {
    NSString *msg = [NSString stringWithFormat:@"build %lld was quarantined after a previous failed update", newBuild];
    update_log(msg);
    update_staged = nil;
    update_staged_build = 0;
    update_say(@"failed", -1, msg);
    return;
  }
  if (![fm isWritableFileAtPath:here.URLByDeletingLastPathComponent.path]) {
    NSString *msg = [NSString stringWithFormat:@"cannot write to %@", here.URLByDeletingLastPathComponent.path];
    update_log(msg);
    update_say(@"failed", -1, msg);
    return;
  }
  if (![fm fileExistsAtPath:app.path]) {
    update_log(@"staged update bundle missing");
    update_staged = nil;
    update_staged_build = 0;
    update_say(@"failed", -1, @"staged update bundle missing");
    return;
  }
  NSString *applied_file = [update_file copy];
  BOOL helperConfigured = MB_MAC_UPDATER_HELPER_CONFIGURED();
  update_staged = nil;
  update_staged_build = 0;
  update_phase = @"installing";
  update_percent = -1;
  update_applying_now = YES;
  mb_host_outside(MB_OUTSIDE_UPDATE, 1, 0);
  dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
    NSString *why = nil;
    if (!helperConfigured) {
      struct stat prevSt;
      BOOL hasPrev = (lstat(here.fileSystemRepresentation, &prevSt) == 0 && S_ISDIR(prevSt.st_mode));
      NSError *e = nil;
      if (![fm replaceItemAtURL:here withItemAtURL:app backupItemName:nil options:0 resultingItemURL:NULL error:&e]) {
        why = [NSString stringWithFormat:@"can't replace %@: %@", here.path, e.localizedDescription];
      } else {
        update_refresh_bundle(here, hasPrev, hasPrev ? prevSt.st_mtimespec.tv_sec : 0);
      }
      [fm removeItemAtURL:app.URLByDeletingLastPathComponent error:NULL];
      if (why) {
        update_log([NSString stringWithFormat:@"failed: %@", why]);
        dispatch_async(dispatch_get_main_queue(), ^{ update_applying_now = NO; });
        update_say(@"failed", -1, why);
        return;
      }
      NSString *dl_dir = [stateDir stringByAppendingPathComponent:@"downloads"];
      if (applied_file.length) {
        [fm removeItemAtPath:[dl_dir stringByAppendingPathComponent:applied_file] error:NULL];
        [fm removeItemAtPath:[dl_dir stringByAppendingPathComponent:[applied_file stringByAppendingString:@".raw"]]
                       error:NULL];
      }
      update_log([NSString stringWithFormat:@"build %lld replaced in place (no updater helper); reopening", newBuild]);
      NSString *appPath = here.path;
      NSString *logPath = update_log_path();
      mac_run_on_main_runloop(^{
        MB_MAC_UPDATER_REOPEN(appPath, logPath);
        // (put in place and reopened, this one quitting now: @hostapi.relaunch's to leave to it; set here alone, so a
        // failed apply, or one still being checked, leaves relaunch as it was)
        update_quit_after_handoff();
      });
      return;
    }
    NSString *helper = update_prepare_helper(&why);
    if (!helper) {
      update_log([NSString stringWithFormat:@"failed: %@", why]);
      dispatch_async(dispatch_get_main_queue(), ^{
        update_applying_now = NO;
        update_staged = app;
        update_staged_build = newBuild;
      });
      update_say(@"failed", -1, why);
      return;
    }
    NSString *acceptPath = [stateDir stringByAppendingPathComponent:[NSString stringWithFormat:@".apply-accept-%d-%u",
                                                                                               (int)getpid(), arc4random()]];
    NSArray<NSString *> *args = @[
      @"apply-mac",
      @"--target", here.path,
      @"--staged", app.path,
      @"--state-dir", stateDir,
      @"--build", [NSString stringWithFormat:@"%lld", newBuild],
      @"--prev-build", [NSString stringWithFormat:@"%d", curBuild],
      @"--wait-pid", [NSString stringWithFormat:@"%d", (int)getpid()],
      @"--reopen", @"1",
      @"--require-signed", @"1",
      @"--accept-file", acceptPath,
    ];
    // Wait for helper preflight acceptance BEFORE closing the app so rejections keep the user's session open.
    if (!MB_MAC_UPDATER_SPAWN_ACCEPT(helper, args, acceptPath, &why)) {
      [NSFileManager.defaultManager removeItemAtPath:acceptPath error:NULL];
      update_log([NSString stringWithFormat:@"updater helper rejected apply: %@", why ?: @"unknown"]);
      int code = update_helper_status;
      double leftAt = code == MB_MAC_UPDATER_QUARANTINE_LEFT ? NSDate.date.timeIntervalSince1970 : 0;
      // (named for the next start, which would otherwise clear the package away and download it again)
      if (leftAt > 0) update_write_pending_apply(app.path, here.path, newBuild, applied_file, leftAt);
      dispatch_async(dispatch_get_main_queue(), ^{
        update_applying_now = NO;
        if (!update_is_bad_build(newBuild)) {
          update_staged = app;
          update_staged_build = newBuild;
          update_left_at = leftAt;
        }
      });
      update_say_code(@"failed", -1, why ?: @"updater rejected update", code);
      return;
    }
    update_log([NSString stringWithFormat:@"updater helper accepted build %lld; terminating app", newBuild]);
    mac_run_on_main_runloop(^{
      update_quit_after_handoff();
    });
  });
}

moonbit_string_t mb_host_update_state(void) {
  if (mb_host_app_version() <= 0) return moonbit_make_string_raw(0);
  NSDictionary *st = @{
    @"phase" : update_phase,
    @"percent" : @(update_percent),
    @"error" : update_error,
    @"file" : update_file,
    @"code" : @([update_phase isEqualToString:@"failed"] ? update_code : 0),
  };
  NSData *json = [NSJSONSerialization dataWithJSONObject:st options:0 error:NULL];
  return mb_string_from_ns([[NSString alloc] initWithData:json encoding:NSUTF8StringEncoding] ?: @"");
}

// Turned sideways for a film (@hostapi.set_sideways): a window does not turn.
void mb_host_set_sideways(int32_t on) { (void)on; }
// Let turn as held (@hostapi.set_turnable): a window does not turn, and is not held upright.
int32_t mb_host_set_turnable(int32_t on) { (void)on; return 0; }
// Explicit system-bar hiding (@hostapi.set_system_bars_hidden): iOS-only.
void mb_host_set_system_bars_hidden(int32_t hidden) { (void)hidden; }

// The performance record (@hostapi.perf_state): none kept here (iOS keeps one, ios_app.m).
int32_t mb_host_perf_state(void) { return -1; }
void mb_host_set_perf(int32_t on) { (void)on; }
void mb_host_perf_line(moonbit_string_t line) { (void)line; }
moonbit_string_t mb_host_perf_where(void) { return moonbit_make_string_raw(0); }
int32_t mb_host_perf_open(int32_t go) { (void)go; return 0; }

// A file shown chosen in its folder in the Finder (@hostapi.reveal_file: 在访达中显示), or whether that can be done
// here (go 0): it can. Only a file that is there; a scripted run (INVAR_SCRIPT, INVAR_DRIVE) says it on the log alone
// (reveal-file: <path>), opening nothing on the machine it runs on. Any other run says how long its path is
// (reveal-file: path=<n>, UTF-16 code units): a file's name is the person's.
int32_t mb_host_reveal_file(moonbit_string_t s, int32_t go) {
  if (!go) return 1;
  NSString *path = mb_ns_from_string(s);
  if (path.length == 0 || ![NSFileManager.defaultManager fileExistsAtPath:path]) return 0;
  BOOL scripted = invar_getenv("INVAR_SCRIPT") || invar_getenv("INVAR_DRIVE") || invar_getenv("INVAR_DRIVE_B64");
  if (scripted) fprintf(stdout, "reveal-file: %s\n", path.UTF8String);
  else fprintf(stdout, "reveal-file: path=%lu\n", (unsigned long)path.length);
  fflush(stdout);
  if (scripted) return 1;
  [NSWorkspace.sharedWorkspace activateFileViewerSelectingURLs:@[ [NSURL fileURLWithPath:path] ]];
  return 1;
}
double mb_host_perf_size(void) { return 0; }
moonbit_bytes_t mb_host_perf_read(void) { return moonbit_make_bytes(0, 0); }

// The app drawn dark or light (@hostapi.set_dark): the window's title bar the same.
void mb_host_set_dark(int32_t dark) {
  dark_pending = dark != 0 ? 1 : 0;
  NSWindow *w = win_slot_of(0).win ?: the_view.window;
  if (w) w.appearance = [NSAppearance appearanceNamed:dark ? NSAppearanceNameDarkAqua : NSAppearanceNameAqua];
  ground_dark = dark != 0;
  set_ground();
}

// ---- notifications (notify.pion) ----
// The system's (UNUserNotificationCenter) when the app is a bundle (an app's .app bundle): one request per
// tag (a newer one with the same tag replaces it), what it opens in its userInfo, a tap bringing the app to the front
// with that (the center's delegate, set before the app runs: a tap that launched it comes too); shown while the app is
// in front as well (the app decides what to show). A bare executable has no bundle for the center (it throws): what
// would be shown is only kept there. Either way it is kept (one per tag) and said on the log: its tag and how long its
// title and body are (NOTICE <tag>\ttitle=<n>\tbody=<n>, in UTF-16 code units), never its words, which are the
// person's (stdout goes wherever the app's output is kept); a run someone stands for (looked_at_run: scripted,
// driven…) says them (NOTICE <tag>\t<title>\t<body>), as a scripted run taps one by its words (drive 6), which gives
// the app what it opens as a tap would.
// The framework is asked for by this object itself (its load command), so no app's link flags have to name it.
__asm__(".linker_option \"-framework\", \"UserNotifications\"");

static NSMutableArray<NSArray<NSString *> *> *notices;
static NSString *notice_opened = nil;  // (nil: none since the last look)
// what the system allows: -1 uninitialized, 0 not known, 1 granted, 2 denied, 3 not asked, 5 pending (a bare
// executable, with no bundle to post as, is said as 6 by mb_host_notice_state);
// the answer to an ask: -1 none, 0, 1
static _Atomic int32_t notice_allowed = -1;
static _Atomic int32_t notice_answered = -1;
// Only accessed on notice_queue().
static uint64_t notice_perm_seq = 0;

// (the bundle's identifier is the process's for its life: looked up once, never again on each frame's ask)
static BOOL notice_system(void) {
  // (asked off the main thread too, notice_queue's: the same answer stored by whichever asks first)
  static _Atomic int cached = -1;
  int c = atomic_load_explicit(&cached, memory_order_relaxed);
  if (c < 0) {
    c = NSBundle.mainBundle.bundleIdentifier != nil ? 1 : 0;
    atomic_store_explicit(&cached, c, memory_order_relaxed);
  }
  return c != 0;
}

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

// Serialized permission state-machine helpers (must run on notice_queue()).
static uint64_t notice_perm_begin_refresh(void) { return ++notice_perm_seq; }

static void notice_perm_finish_refresh(uint64_t seq, int32_t next) {
  if (seq != notice_perm_seq) return;
  int32_t was = notice_allowed;
  notice_allowed = next;
  if (was != next) dispatch_async(dispatch_get_main_queue(), ^{ [the_view requestFrame]; });
}

static void notice_perm_finish_auth(BOOL granted) {
  ++notice_perm_seq;
  notice_allowed = granted ? 1 : 2;
  notice_answered = granted ? 1 : 0;
  dispatch_async(dispatch_get_main_queue(), ^{ [the_view requestFrame]; });
}

@interface MBNoticeDelegate : NSObject <UNUserNotificationCenterDelegate>
@end
@implementation MBNoticeDelegate
- (void)userNotificationCenter:(UNUserNotificationCenter *)center
       willPresentNotification:(UNNotification *)notification
         withCompletionHandler:(void (^)(UNNotificationPresentationOptions))done {
  done(UNNotificationPresentationOptionBanner | UNNotificationPresentationOptionList | UNNotificationPresentationOptionSound);
}
- (void)userNotificationCenter:(UNUserNotificationCenter *)center
    didReceiveNotificationResponse:(UNNotificationResponse *)response
             withCompletionHandler:(void (^)(void))done {
  NSString *opens = response.notification.request.content.userInfo[@"opens"];
  NSString *tag = response.notification.request.identifier;
  dispatch_async(dispatch_get_main_queue(), ^{
    if ([opens isKindOfClass:NSString.class]) notice_opened = opens;
    [notices filterUsingPredicate:[NSPredicate predicateWithBlock:^BOOL(NSArray<NSString *> *n, NSDictionary *b) {
      return ![n[0] isEqualToString:tag];
    }]];
    fprintf(stdout, "NOTICE TAP %s\n", tag.UTF8String);
    fflush(stdout);
    mb_notice_scope tap = mb_notice_begin();
    mb_host_outside(MB_OUTSIDE_NOTICE, 0, 0);
    if (mb_notice_end(tap)) bring_back();
    mb_host_request_frame();
  });
  done();
}
@end

// What the system allows, asked again (as the app comes to the front: it may have changed in the system's settings).
static void notice_refresh(void) {
  if (!notice_system()) return;
  dispatch_async(notice_queue(), ^{
    uint64_t seq = notice_perm_begin_refresh();
    [[UNUserNotificationCenter currentNotificationCenter] getNotificationSettingsWithCompletionHandler:^(UNNotificationSettings *s) {
      int32_t next;
      switch (s.authorizationStatus) {
        case UNAuthorizationStatusNotDetermined: next = 3; break;
        case UNAuthorizationStatusDenied: next = 2; break;
        default: next = 1; break;
      }
      dispatch_async(notice_queue(), ^{ notice_perm_finish_refresh(seq, next); });
    }];
  });
}

// Before the app runs (mb_host_run): the center's delegate, and what it allows.
static void notice_start(void) {
  if (!notice_system()) return;
  if (notice_allowed < 0) notice_allowed = 5;
  static MBNoticeDelegate *delegate;
  delegate = [MBNoticeDelegate new];
  [UNUserNotificationCenter currentNotificationCenter].delegate = delegate;
  notice_refresh();
  [[NSNotificationCenter defaultCenter] addObserverForName:NSApplicationDidBecomeActiveNotification object:nil queue:nil
                                                usingBlock:^(NSNotification *n) { notice_refresh(); }];
}

static void notice_drop(NSString *tag) {
  NSIndexSet *at = [notices indexesOfObjectsPassingTest:^BOOL(NSArray<NSString *> *n, NSUInteger i, BOOL *stop) {
    return [n[0] isEqualToString:tag];
  }];
  [notices removeObjectsAtIndexes:at];
}

static UNMutableNotificationContent *notice_content(NSString *title, NSString *body, NSString *opens, int32_t silent) {
  UNMutableNotificationContent *c = [UNMutableNotificationContent new];
  c.title = title;
  c.body = body;
  c.sound = silent ? nil : UNNotificationSound.defaultSound;
  c.userInfo = @{@"opens" : opens};
  return c;
}

void mb_host_notice_show(moonbit_string_t channel, moonbit_string_t tag, moonbit_string_t title, moonbit_string_t body,
                         moonbit_string_t opens, int32_t silent) {
  (void)channel;  // one kind of notification here: the system's settings list the app's, not channels
  if (!notices) notices = [NSMutableArray array];
  NSString *t = mb_ns_from_string(tag);
  notice_drop(t);
  NSArray<NSString *> *n = @[ t, mb_ns_from_string(title), mb_ns_from_string(body), mb_ns_from_string(opens) ];
  [notices addObject:n];
  if (looked_at_run())
    fprintf(stdout, "NOTICE %s\t%s\t%s\n", n[0].UTF8String, n[1].UTF8String, n[2].UTF8String);
  else
    fprintf(stdout, "NOTICE %s\ttitle=%lu\tbody=%lu\n", n[0].UTF8String, (unsigned long)n[1].length,
            (unsigned long)n[2].length);
  fflush(stdout);
  if (!notice_system()) return;
  NSString *tid = [t copy];
  NSString *titleCopy = [n[1] copy];
  NSString *bodyCopy = [n[2] copy];
  NSString *opensCopy = [n[3] copy];
  dispatch_async(notice_queue(), ^{
    UNMutableNotificationContent *c = notice_content(titleCopy, bodyCopy, opensCopy, silent);
    // the same identifier: the system replaces the one shown
    UNNotificationRequest *r = [UNNotificationRequest requestWithIdentifier:tid content:c trigger:nil];
    [[UNUserNotificationCenter currentNotificationCenter] addNotificationRequest:r withCompletionHandler:^(NSError *e) {
      if (e) {
        fprintf(stdout, "NOTICE NOT SHOWN %s: %s\n", tid.UTF8String, e.localizedDescription.UTF8String);
        fflush(stdout);
      }
    }];
  });
}

// The system's own bars (@hostapi.nav_bar): none here, the app draws its own.
int32_t mb_host_nav_bar(moonbit_string_t spec) {
  (void)spec;
  return 0;
}

int32_t mb_host_nav_able(void) { return 0; }

void mb_host_notice_cancel(moonbit_string_t tag) {
  NSString *t = mb_ns_from_string(tag);
  NSUInteger before = notices.count;
  notice_drop(t);
  if (notices.count < before) {
    fprintf(stdout, "NOTICE CANCEL %s\n", t.UTF8String);
    fflush(stdout);
  }
  if (!notice_system()) return;
  NSString *tid = [t copy];
  dispatch_async(notice_queue(), ^{
    UNUserNotificationCenter *center = [UNUserNotificationCenter currentNotificationCenter];
    [center removeDeliveredNotificationsWithIdentifiers:@[ tid ]];
    [center removePendingNotificationRequestsWithIdentifiers:@[ tid ]];
  });
}

// 0: what the system allows (1 granted, 2 denied, 3 not asked, 5 pending initial refresh, 0 not known, 6 no way to
// post: always so for a bare executable, with no bundle); 1: ask it (1 when asked: not asked before); 2: its answer to the ask, once (1, 0; -1 none yet);
// 3: System Settings' Notifications opened (1); 4: the app's number shown on its icon (1: the Dock's tile, mb_host_set_badge).
// 5: claim this tap during synchronous delivery (1 once).
int32_t mb_host_notice_state(int32_t what) {
  if (what == 5) return mb_notice_claim();
  if (what == 0) {
    int32_t a = notice_allowed;
    if (!notice_system()) return 6;
    return a < 0 ? 5 : a;
  }
  if (what == 4) return 1;
  if (what == 2) {
    int32_t a = notice_answered;
    if (a >= 0) notice_answered = -1;
    return a;
  }
  if (what == 3) {
    NSURL *u = [NSURL URLWithString:@"x-apple.systempreferences:com.apple.preference.notifications"];
    fprintf(stdout, "open-url: %s\n", u.absoluteString.UTF8String);
    fflush(stdout);
    if (invar_getenv("INVAR_SCRIPT") || invar_getenv("INVAR_DRIVE") || invar_getenv("INVAR_DRIVE_B64")) return 1;
    if (@available(macOS 10.15, *)) {
      MB_MAC_OPEN_URL_ASYNC(u, ^(NSRunningApplication *app, NSError *err) {
        (void)app;
        if (err) {
          fprintf(stdout, "open-url failed: %s: %s\n", u.absoluteString.UTF8String,
                  err.localizedDescription.UTF8String);
          fflush(stdout);
        }
      });
      return 1;
    }
    return [NSWorkspace.sharedWorkspace openURL:u] ? 1 : 0;
  }
  if (what != 1) return 0;
  if (!notice_system() || notice_allowed != 3) return 0;
  UNAuthorizationOptions o = UNAuthorizationOptionAlert | UNAuthorizationOptionSound | UNAuthorizationOptionBadge;
  dispatch_async(notice_queue(), ^{
    [[UNUserNotificationCenter currentNotificationCenter] requestAuthorizationWithOptions:o
                                                                        completionHandler:^(BOOL granted, NSError *e) {
      (void)e;
      dispatch_async(notice_queue(), ^{ notice_perm_finish_auth(granted); });
    }];
  });
  return 1;
}

// A notification tapped, once; no push token or push here.
moonbit_string_t mb_host_notice_text(int32_t what) {
  if (what != 0 || !notice_opened || notice_opened.length == 0) return moonbit_make_string_raw(0);
  NSString *o = notice_opened;
  notice_opened = nil;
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
  fprintf(stdout, "NOTICE TAP %s\n", found[0].UTF8String);
  fflush(stdout);
  NSString *tid = [found[0] copy];
  [notices removeObject:found];
  if (notice_system()) {
    dispatch_async(notice_queue(), ^{
      [[UNUserNotificationCenter currentNotificationCenter] removeDeliveredNotificationsWithIdentifiers:@[ tid ]];
    });
  }
  [the_view requestFrame];
  return 1;
}

// A scripted run's input (packages/ui/src/drive.pion), sent as the system sends it: the input method's calls on the view
// (insertText, setMarkedText, insertNewline:, deleteBackward:), Cmd+V as a key event through keyDown (the
// pasteboard read there), the window's picture saved.
int32_t mb_host_drive(int32_t kind, moonbit_string_t text) {
  MBView *v = the_view;
  NSString *s = mb_ns_from_string(text);
  switch (kind) {
    case 0: [v insertText:s replacementRange:NSMakeRange(NSNotFound, 0)]; break;
    case 1: [v setMarkedText:s selectedRange:NSMakeRange(s.length, 0) replacementRange:NSMakeRange(NSNotFound, 0)]; break;
    case 2: [v doCommandBySelector:@selector(insertNewline:)]; break;
    case 3: {
      NSEvent *e = [NSEvent keyEventWithType:NSEventTypeKeyDown location:NSZeroPoint modifierFlags:NSEventModifierFlagCommand
                                   timestamp:0 windowNumber:v.window.windowNumber context:nil characters:@"v"
                 charactersIgnoringModifiers:@"v" isARepeat:NO keyCode:9];
      [v keyDown:e];
      break;
    }
    case 4: {
      int ok = mb_render_snapshot(s.fileSystemRepresentation);
      fprintf(stdout, "SHOT %s %s\n", s.UTF8String, ok ? "ok" : "failed");
      fflush(stdout);
      break;
    }
    case 5: [v doCommandBySelector:@selector(deleteBackward:)]; break;
    // the window resized to "<w>x<h>" (its content)
    case 8: {
      double w = 0, h = 0;
      if (sscanf(s.UTF8String, "%lfx%lf", &w, &h) != 2 || w <= 0 || h <= 0) return 0;
      [v.window setContentSize:NSMakeSize(w, h)];
      fprintf(stdout, "RESIZED %.0fx%.0f\n", w, h);
      fflush(stdout);
      break;
    }
    // a notification kept here (below), by its words: tapped (6) or looked for (7)
    case 6:
    case 7: return notice_drive(kind == 6, s);
    // the directory the run's runner says what it has done in, watched (done_watch.h)
    case 9: return mb_done_watch(text);
    // input to the screen measured, "MODE X Y" (mac_latency.h): the run's own events from now on, the process ending
    // with what it measured
    case 12: return lat_start(s);
    default: return 0;
  }
  [v requestFrame];
  return 1;
}

// The system's Reduce Transparency (glass drawn solid).
int32_t mb_host_reduce_transparency(void) {
  mac_a11y_display_refresh_if_needed();
  return cached_reduce_transparency;
}

// The system's Increase Contrast (lines and quiet words drawn stronger).
int32_t mb_host_increase_contrast(void) {
  mac_a11y_display_refresh_if_needed();
  return cached_increase_contrast;
}

// The CPU's time the whole process has had, every thread's (@hostapi.cpu_ms: INVAR_PROBE's share of a CPU), in ms.
double mb_host_cpu_ms(void) {
  struct rusage u;
  if (getrusage(RUSAGE_SELF, &u) != 0) return -1;
  return (u.ru_utime.tv_sec + u.ru_stime.tv_sec) * 1000.0 + (u.ru_utime.tv_usec + u.ru_stime.tv_usec) / 1000.0;
}

// The CPU time of the calling thread (@hostapi.thread_cpu_ms), in ms (-1: unsupported or settled run).
double mb_host_thread_cpu_ms(void) {
  if (settled_run()) return -1.0;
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

// The display's refresh rate in Hz (display_hz; 0: unknown or settled run).
double mb_host_display_hz(void) {
  if (settled_run()) return 0.0;
  MBWinSlot *activeSlot = win_active > 0 ? win_slot_of(win_active) : nil;
  NSScreen *screen = activeSlot.view.window.screen ?: NSApp.keyWindow.screen ?: win_slot_of(0).view.window.screen
                     ?: the_view.window.screen ?: NSScreen.mainScreen;
  if (!screen) return 0.0;
  NSInteger hz = mb_apple_effective_max_hz(screen.maximumFramesPerSecond, MB_MAC_LOW_POWER_MODE());
  return hz > 0 ? (double)hz : 0.0;
}

// (the system's idle seconds: hostapi::system_idle_seconds, any thread; mac_idle.h)
double mb_host_system_idle_seconds(void) { return mb_mac_system_idle_seconds(); }

double mb_host_mem_bytes(void) {
  task_vm_info_data_t info;
  mach_msg_type_number_t n = TASK_VM_INFO_COUNT;
  if (task_info(mach_task_self(), TASK_VM_INFO, (task_info_t)&info, &n) != KERN_SUCCESS) return 0;
  return (double)info.phys_footprint;
}

// ---- files picked (pick.pion): the open panel ----
// INVAR_PICK_FILES="<path>|<path>…" answers every ask with those files at once, no panel (scripted runs: the screen is
// often locked where they run).

static NSMutableDictionary<NSNumber *, NSMutableDictionary *> *picks;
static int32_t next_pick = 1;

static void pick_told(int32_t pid, NSArray *names, NSArray *datas, NSArray *infos, NSArray<NSString *> *skipped) {
  dispatch_async(dispatch_get_main_queue(), ^{
    NSMutableDictionary *p = picks[@(pid)];
    if (!p) return;
    p[@"names"] = names;
    p[@"datas"] = datas;
    p[@"infos"] = infos ?: @[];
    p[@"state"] = @(names.count > 0 ? 1 : -1);
    if (skipped.count > 0) {
      say_system(@{@"pick_skipped" : @{@"pick" : @(pid), @"names" : skipped}});
    }
    mb_host_outside(MB_OUTSIDE_PICK, pid, names.count > 0 ? 1 : -1);
    [the_view requestFrame];
  });
}

static void pick_answer(int32_t pid, NSArray<NSURL *> *urls, BOOL by_path, BOOL is_folder) {
  dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
    NSMutableArray *names = [NSMutableArray new], *datas = [NSMutableArray new], *infos = [NSMutableArray new];
    NSMutableArray<NSString *> *skipped = [NSMutableArray new];
    if (is_folder) {
      mb_mac_pick_collect_folders(urls, names, datas, infos, skipped);
    } else {
      mb_mac_pick_collect_urls(urls, by_path, 1ull << 30, names, datas, infos, skipped);
    }
    pick_told(pid, names, datas, infos, skipped);
  });
}

// Files let go on the window (packages/ui/src/drop.pion): read as a pick's, a folder's files by their way down from where it was
// dropped ("照片/2026/a.jpg"), each folder itself named with a "/" at its end and no bytes (so an empty one is made
// too); Finder's .DS_Store left out.
// A drop's files: read once the app first asks how its pick goes (mb_host_pick_state: packages/ui/src/drop.pion take_drop, as a
// view takes them as files); taken as their paths, or by nothing, never (mb_host_pick_end).
static void drop_pick_read(int32_t pid, NSArray<NSURL *> *urls);

static int32_t drop_pick(NSArray<NSURL *> *urls) {
  if (!picks) picks = [NSMutableDictionary new];
  int32_t pid = next_pick++;
  picks[@(pid)] = [@{@"state" : @0, @"urls" : urls} mutableCopy];
  return pid;
}

static void drop_pick_read(int32_t pid, NSArray<NSURL *> *urls) {
  dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
    NSMutableArray *names = [NSMutableArray new], *datas = [NSMutableArray new];
    NSMutableArray<NSString *> *skipped = [NSMutableArray new];
    mb_mac_drop_collect_urls(urls, 1ull << 30, names, datas, skipped);
    pick_told(pid, names, datas, @[], skipped);
  });
}

int32_t mb_host_pick_start(int32_t kind) {
  BOOL by_path = (kind & 32) != 0;  // 32: zero-copy metadata + local path via pk_info (16 ignored: whole-file read)
  BOOL singlePick = (kind & 64) != 0;
  BOOL imagesOnly = (kind & 128) != 0;
  kind &= 15;
  if (kind != 1 && kind != 2 && kind != 4) return 0;  // no camera here
  BOOL is_folder = (kind == 4);
  if (!picks) picks = [NSMutableDictionary new];
  int32_t pid = next_pick++;
  picks[@(pid)] = [@{@"state" : @0} mutableCopy];
  const char *canned = invar_getenv("INVAR_PICK_FILES");
  if (canned && *canned) {
    NSMutableArray *urls = [NSMutableArray new];
    for (NSString *path in [@(canned) componentsSeparatedByString:@"|"])
      if (path.length) [urls addObject:[NSURL fileURLWithPath:path]];
    pick_answer(pid, urls, by_path, is_folder);
    return pid;
  }
  dispatch_async(dispatch_get_main_queue(), ^{
    NSOpenPanel *panel = [NSOpenPanel openPanel];
    if (is_folder) {
      panel.allowsMultipleSelection = NO;
      panel.canChooseDirectories = YES;
      panel.canChooseFiles = NO;
    } else {
      panel.allowsMultipleSelection = !singlePick;
      panel.canChooseDirectories = NO;
      panel.canChooseFiles = YES;
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
      if (kind == 1 || (kind == 2 && imagesOnly)) panel.allowedFileTypes = @[ @"public.image" ];
#pragma clang diagnostic pop
    }
    void (^done)(NSModalResponse) = ^(NSModalResponse r) {
      if (r == NSModalResponseOK) pick_answer(pid, panel.URLs, by_path, is_folder);
      else {
        NSMutableDictionary *p = picks[@(pid)];
        if (p) {
          p[@"state"] = @(-1);
          mb_host_outside(MB_OUTSIDE_PICK, pid, -1);
          [the_view requestFrame];
        }
      }
    };
    if (the_view.window) [panel beginSheetModalForWindow:the_view.window completionHandler:done];
    else [panel beginWithCompletionHandler:done];
  });
  return pid;
}

// The gallery (gallery.pion): none on this host; no photo of it picked.
int32_t mb_host_gallery_access(void) { return -1; }
void mb_host_gallery_ask(void) {}
int32_t mb_host_gallery_answers(void) { return 0; }
int32_t mb_host_gallery_read(void) { return 0; }
int32_t mb_host_gallery_read_state(int32_t id) { (void)id; return -1; }
moonbit_string_t mb_host_gallery_read_rows(int32_t id) { (void)id; return moonbit_make_string_raw(0); }
void mb_host_gallery_read_end(int32_t id) { (void)id; }
int32_t mb_host_pick_photo(moonbit_string_t src) { (void)src; return 0; }

int32_t mb_host_pick_state(int32_t pid) {
  NSMutableDictionary *p = picks[@(pid)];
  if (!p) return -1;
  // (a drop's files, asked for: read from now, drop_pick)
  NSArray<NSURL *> *urls = p[@"urls"];
  if (urls) {
    [p removeObjectForKey:@"urls"];
    drop_pick_read(pid, urls);
  }
  return [p[@"state"] intValue];
}

int32_t mb_host_pick_count(int32_t pid) { return (int32_t)[picks[@(pid)][@"names"] count]; }

moonbit_string_t mb_host_pick_name(int32_t pid, int32_t i) {
  NSArray *names = picks[@(pid)][@"names"];
  return mb_string_from_ns(i >= 0 && i < (int32_t)names.count ? names[i] : @"");
}

// zero-copy metadata + path ("0\t<size>\t<path>") when started with by_path=true (kind & 32), else ""
moonbit_string_t mb_host_pick_info(int32_t pid, int32_t i) {
  NSArray *infos = picks[@(pid)][@"infos"];
  return mb_string_from_ns(i >= 0 && i < (int32_t)infos.count ? infos[i] : @"");
}

moonbit_bytes_t mb_host_pick_bytes(int32_t pid, int32_t i) {
  NSArray<NSData *> *datas = picks[@(pid)][@"datas"];
  NSData *d = i >= 0 && i < (int32_t)datas.count ? datas[i] : nil;
  moonbit_bytes_t b = moonbit_make_bytes((int32_t)d.length, 0);
  if (d.length) memcpy(b, d.bytes, d.length);
  return b;
}

void mb_host_pick_end(int32_t pid) { [picks removeObjectForKey:@(pid)]; }

int mb_host_picked_read(int32_t file, int64_t start, int64_t end, uint8_t **out, size_t *out_len) {
  (void)file;
  (void)start;
  (void)end;
  if (out) *out = NULL;
  if (out_len) *out_len = 0;
  return -1;
}

void mb_host_picked_release(int32_t file) { (void)file; }

// ---- desktop backdrop mesh warp (shared with host_remote via apple_backdrop_warp.h) ----
static NSWindow *mb_bw_host_window(int32_t wid) {
  MBWinSlot *slot = win_slot_of(wid);
  return (slot && !slot.overlay) ? slot.win : nil;
}

#define MB_BW_CLASS_PREFIX MBHost
#include "apple_backdrop_warp.h"
#endif
