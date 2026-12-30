// What a web view is on macOS and iOS, wherever it shows (apple_web.h): its state, MBWebView. The shell that shows it
// gives it a rectangle: apple_views.m's MBNative (over the canvas) is one.
#pragma once
#import "apple.h"
#include "invar_env.h"
#import <ImageIO/ImageIO.h>
#import <UniformTypeIdentifiers/UniformTypeIdentifiers.h>
#import <objc/message.h>
#import <stdlib.h>
#import <unistd.h>
#import <errno.h>
#import <fcntl.h>
#import <os/lock.h>
#import "url_parts.h"
#import "browser_dialog.h"
#import "browser_bridge.h"
#import "download_guard.h"
#import "web_audio_hook.h"
#import "web_host_bridge.h"
#import <WebKit/WebKit.h>
#import <Network/Network.h>
#import <CommonCrypto/CommonDigest.h>
__asm__(".linker_option \"-framework\", \"Network\"");
#if TARGET_OS_OSX
#import <Cocoa/Cocoa.h>
typedef NSView PView;
typedef NSImage PImage;
#else
#import <UIKit/UIKit.h>
typedef UIView PView;
typedef UIImage PImage;
#endif

void mb_host_request_frame(void);

// "view N: …" lines, on stdout on macOS (as mb_host_log), the system log on iOS; MB_WEB_LOG's, where the shell has one
#ifdef MB_WEB_LOG
static void MB_WEB_LOG(NSString *line);
#endif
static void vlog(NSString *fmt, ...) NS_FORMAT_FUNCTION(1, 2);
static void vlog(NSString *fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  NSString *s = [[NSString alloc] initWithFormat:fmt arguments:ap];
  va_end(ap);
#ifdef MB_WEB_LOG
  MB_WEB_LOG(s);
#elif TARGET_OS_OSX
  fprintf(stdout, "%s\n", s.UTF8String);
  fflush(stdout);
#else
  NSLog(@"%@", s);
#endif
}

// One request of a site's page (kind 3): its scheme task, answered by the app.
@interface MBSiteReq : NSObject
@property(nonatomic) int32_t rid;
@property(nonatomic, strong) id<WKURLSchemeTask> task;
@property(nonatomic, strong) NSURL *url;
@property(nonatomic, strong) NSData *body;
@property(nonatomic) BOOL headed, gone;
@end
@implementation MBSiteReq
@end

@class MBSiteHandler;

// A web view's state (a page, kind 2; a site, 3; a browser, 5) and what every view has.
@interface MBWebView : NSObject <WKNavigationDelegate, WKUIDelegate>
@property(nonatomic) int32_t vid, kind;
@property(nonatomic) int wid;                 // window id holding this view's box (-1 if detached)
@property(nonatomic, strong) PView *box;      // clips: at the clip rect
@property(nonatomic, strong) PView *content;  // in it: at the view's rect
@property(nonatomic, strong) PView *bg;       // in it under its content, at the same rect: a web view's backing
@property(nonatomic, assign) uint32_t bgRgba;  // its backing's colour (0xRRGGBBAA; alpha 0: none shown)
@property(nonatomic, assign) BOOL bgGiven;     // the app gave it that colour (else it is the white one starts with)
@property(nonatomic, assign) BOOL hasBgP3;
@property(nonatomic, assign) double bgP3R, bgP3G, bgP3B, bgP3A;
@property(nonatomic) double x, y, w, h, cx0, cy0, cx1, cy1;
@property(nonatomic) BOOL shown, placed, failed, closed;
@property(nonatomic, strong) NSData *still;
@property(nonatomic) int stillState;
@property(nonatomic) int grabGen;
// a page's
@property(nonatomic, strong) WKWebView *web;
@property(nonatomic) BOOL loaded;
@property(nonatomic) int htmlLen;
// a page's: nothing in it sounds before a person's tap (ui's NativeView::page `media_needs_tap`)
@property(nonatomic) BOOL needsTap;
@property(nonatomic) BOOL mediaSuspended;  // put away: its media is to stand still (sync_page_media)
@property(nonatomic) BOOL mediaStopped;    // and WebKit was told to stop it (stop_page_media)
@property(nonatomic) BOOL pageHovered;
@property(nonatomic) BOOL ignoringMouseMove;
@property(nonatomic) BOOL needsSnap;
@property(nonatomic, copy) NSString *audioTok;
@property(nonatomic, strong) PImage *snap;
@property(nonatomic) BOOL snapping;  // a picture of it being taken (refreshSnap)
@property(nonatomic) BOOL snapAgain; // another refreshSnap requested while snapping
@property(nonatomic) BOOL snapTried; // at least one refreshSnap has been attempted
@property(nonatomic) NSUInteger snapTimerGen;  // invalidates pending post-resize refreshSnap debounce
@property(nonatomic) BOOL maskDirty;           // corner mask out of sync after a deferred place
// a site's
@property(nonatomic, strong) MBSiteHandler *handler;
@property(nonatomic, strong) NSMutableArray<NSString *> *said;
@property(nonatomic, strong) NSMutableDictionary<NSNumber *, MBSiteReq *> *reqs;
@property(nonatomic) int32_t nextReq;
@property(nonatomic) double scale;
// a browser's (kind 5): why its last page did not load ("" none), its classified error kind (0 none, 1 load_failed,
// 2 renderer_unresponsive, 3 renderer_exited, 4 browser_exited), the address that error is about ("" none), the
// address of the document on screen (settleAddress,
// its only writer; "" before the first commit), favicon URL ("" none), and whether its web view is watched (KVO)
@property(nonatomic, copy) NSString *pageError;
@property(nonatomic) NSInteger pageErrorKind;
@property(nonatomic, copy) NSString *pageErrorURL;
// (where its last navigation to start was going, as it started: an error's address where WebKit does not say it)
@property(nonatomic, copy) NSString *goingURL;
@property(nonatomic, copy) NSString *committedURL;
// where WebKit does not say the document's address itself (settleAddress): whether `web.URL` is the committed document's
// while it still loads (from its commit till another navigation starts), and whether a load the app asked for has not
// started yet (`web.URL` is that load's address meanwhile)
@property(nonatomic) BOOL documentOwnsURL;
@property(nonatomic) BOOL loadAsked;
@property(nonatomic) BOOL browserFocused;
@property(nonatomic) BOOL browserFullscreen;
@property(nonatomic) BOOL pendingFocus;
@property(nonatomic) BOOL backgroundPlayback;
@property(nonatomic) BOOL userMuted;
@property(nonatomic) BOOL effectiveMuted;
@property(nonatomic) BOOL audioPlaying;
@property(nonatomic) BOOL audioPlayingWatched;
#if TARGET_OS_OSX
@property(nonatomic, weak) NSWindow *watchedWindow;
@property(nonatomic, strong) id winKeyObs;
@property(nonatomic, strong) id winResignObs;
#endif
#if TARGET_OS_IOS
@property(nonatomic, strong) UIScrollView *scrollObserved;
@property(nonatomic) BOOL hasLastScroll;
@property(nonatomic) double lastScrollY, lastScrollCH, lastScrollVH;
@property(nonatomic) BOOL lastScrollDragging;
@property(nonatomic) double lastScrollEmitTime;
@property(nonatomic) BOOL scrollPending;
@property(nonatomic) BOOL scrollFlushScheduled;
@property(nonatomic) double pendingScrollY, pendingScrollCH, pendingScrollVH;
@property(nonatomic) BOOL pendingScrollDragging;
@property(nonatomic) double bottomInset;
#endif
@property(nonatomic, copy) NSString *pageIcon;
@property(nonatomic) int iconGen;
@property(nonatomic) BOOL browserWatched;
// a browser's partition (its data store's: browser_store) and the zones it leaves by (leave_zones)
@property(nonatomic, copy) NSString *partition;
@property(nonatomic, copy) NSArray<NSString *> *zones;
// a browser's: its partition kept on the device (browser_store), its new windows told to the app (`open_tab`)
@property(nonatomic) BOOL persistent;
@property(nonatomic) BOOL openTab;
// a browser's: the app asked of each new window (`window_open`); whether it is a popup itself, the `blob:` address it
// opens at ("" none: no other is let in), and the app's script its popups are given too ("" none)
@property(nonatomic) BOOL windowOpen;
@property(nonatomic) BOOL isPopup;
@property(nonatomic, copy) NSString *popupBlob;
@property(nonatomic, copy) NSString *preload;
// a browser's: the preload script of the popup its page is being asked of, where the app gave it one of its own
// (view_tell 14, within the asking); nil: the browser's
@property(nonatomic, copy) NSString *popupPreload;
// Only the current popup ask can supply these settings. No isolated configuration comes from the opener.
@property(nonatomic, copy) NSString *popupIsolated;
// a browser's: cancelled download intents told to the app (`download`), and site media capture
// permission requests delegated to the app (`media_ask`: pending ask -> decisionHandler wrapper, denied on close)
@property(nonatomic) BOOL downloadTold;
#if TARGET_OS_OSX
@property(nonatomic) NSMutableDictionary<NSNumber *, id> *downloads;
@property(nonatomic) int downloadSeq;
#endif
@property(nonatomic) BOOL dialogAsk;
@property(nonatomic) int32_t dialogSeq;
@property(nonatomic, strong) NSMutableDictionary<NSNumber *, void (^)(NSString *)> *dialogs;
@property(nonatomic) BOOL mediaAsk;
@property(nonatomic) BOOL unbridged;
// an unbridged site's: its offline rules not in place yet (offline_site_rules), the address it is to load once they are
@property(nonatomic) BOOL offlineWaiting;
@property(nonatomic, strong) NSURL *offlineWait;
// a browser's opt-in bridge (NativeView::browser's `said` / `preload`): its page given `invarHost` and the `invar`
// handler (`browserBridge`), and scripts of the app's run in it (`browserBridged`: either asked); neither by default
@property(nonatomic) BOOL browserBridge;
@property(nonatomic) BOOL browserBridged;
// Non-nil only for a browser with an isolated preload or callback. A page message cannot release this queue.
// What waits in it runs once the document on screen takes it (isoThere: that document said something, or its load is
// over) and nothing may take that document away any more: what the app asked for, isoWantNav to isoWant, that the page's
// process has not answered (isoAsked: the answers still to come, isoAsk the last question's number); that let go on and
// still to start (isoLet, no longer than its timer); one that has started (isoGoing: isoNav). isoStopping: a stop is what
// it asked for.
@property(nonatomic, strong) NSMutableArray<NSString *> *isoScripts;
@property(nonatomic) BOOL isoThere, isoBridge, isoHasDoc, isoStopping, isoLet, isoGoing;
@property(nonatomic) int isoAsked;
@property(nonatomic, strong) NSURL *isoWant;
@property(nonatomic, copy) NSString *isoDocTok, *isoLeavingTok, *isoCommittedOrigin;
@property(nonatomic, strong) NSMutableArray<NSString *> *isoRetiredTokens;
@property(nonatomic, strong) WKNavigation *isoNav, *isoWantNav;
@property(nonatomic) uint64_t isoAsk, isoLetSeq;
@property(nonatomic) int32_t mediaAskSeq;
@property(nonatomic, strong) NSMutableDictionary<NSNumber *, void (^)(BOOL)> *mediaAsks;
// a page's and a site's: when a person's own input last reached it (CACurrentMediaTime, ms: a real mouse button or key
// pressed down on it on macOS, mb_views_note_input; a finger touching down on it on iOS, MBInputNote; VoiceOver's press
// on a page that needs one to sound, MBPagePress), never a page script's; told with each `said` as its age
// (`input_age_ms`, -1 where none came yet). Which one it was (`inputSeq`, one more each time, 0 none: note_input), told as a window is asked for: two
// asked for after the same one are told the same number, however coarse the clock
@property(nonatomic) double lastInputMs;
@property(nonatomic) BOOL hasInput;
@property(nonatomic) int64_t inputSeq;
// a page's and a site's: the scripts the app sent (view_tell 1), waiting for the page there (loaded, or said something
// since it started); who takes a finger on it (view_tell 2: "all", "through", "pinch", "vertical") and the slop; how
// long a site's request waits for its head before the app is told (view_tell 3); where the app draws what takes a press
// over it (view_tell 4: x0 y0 x1 y1 …, points; a finger there is the canvas's)
@property(nonatomic, strong) NSMutableArray<NSString *> *scripts;
@property(nonatomic) BOOL there;
@property(nonatomic, copy) NSString *touchMode;
@property(nonatomic) double headWaitMs;
// a browser's find-in-page state (view_tell 9): active query, generation counter, and iOS 16+ UIFindSession
@property(nonatomic, copy) NSString *findQuery;
@property(nonatomic) uint64_t findGen;
#if !TARGET_OS_OSX
@property(nonatomic, strong) UIFindSession *findSession API_AVAILABLE(ios(16.0));
#endif
@end
@implementation MBWebView
@end
