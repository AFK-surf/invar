// Native views over the canvas (host_native.pion's view_*), for macOS and iOS:
// a video player (AVPlayer, or WebKit for WebM on the Mac, its bytes read through the app) and a web page
// (WKWebView). They live in a view just under the canvas's (mb_views_root);
// the app paints a hole (kind 9: transparent, unblended) where one shows, and
// what it paints after the hole draws over it. Also files saved
// (mb_host_save_file).
//
// Threads: everything here runs on the main thread (the app's), except the
// resource loader's delegate, which runs on the view's own serial queue
// (lq); the loading requests are only touched there, the reads the app
// answers only on the main thread.
#import "apple.h"
#include "invar_env.h"
#import "apple_grab.h"
#import "url_parts.h"
#import "browser_dialog.h"
#import "browser_bridge.h"
#import "download_guard.h"
#import "web_audio_hook.h"
#import <AVFoundation/AVFoundation.h>
#import <CoreMedia/CoreMedia.h>
#import <CoreVideo/CoreVideo.h>
#import <ImageIO/ImageIO.h>
#import <UniformTypeIdentifiers/UniformTypeIdentifiers.h>
#import <VideoToolbox/VideoToolbox.h>
#import <WebKit/WebKit.h>
#import <Network/Network.h>
#import <CommonCrypto/CommonDigest.h>
#import <errno.h>
#import <fcntl.h>
#import <objc/message.h>
#import <os/lock.h>
#import <stdlib.h>
#import <unistd.h>
__asm__(".linker_option \"-framework\", \"UniformTypeIdentifiers\"");
__asm__(".linker_option \"-framework\", \"Network\"");
#if TARGET_OS_OSX
#import <Cocoa/Cocoa.h>
typedef NSView PView;
typedef NSImage PImage;
#else
#import <Photos/Photos.h>
#import <UIKit/UIKit.h>
typedef UIView PView;
typedef UIImage PImage;
#endif

// Whether a camera's preview is a view here (kind 6, apple_camera.h): iOS's. A Mac opens none.
#if TARGET_OS_IOS && !defined(MB_CAMERA)
#define MB_CAMERA 1
#endif

void mb_host_request_frame(void);

// "view N: …" lines, on stdout on macOS (as mb_host_log), the system log on iOS
static void vlog(NSString *fmt, ...) NS_FORMAT_FUNCTION(1, 2);
static void vlog(NSString *fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  NSString *s = [[NSString alloc] initWithFormat:fmt arguments:ap];
  va_end(ap);
#if TARGET_OS_OSX
  fprintf(stdout, "%s\n", s.UTF8String);
  fflush(stdout);
#else
  NSLog(@"%@", s);
#endif
}

// a read's most bytes (a part of the core's)
static const long long kMaxRead = 4 << 20;
// local block cache granularity for streamed media (64 KiB)
static const long long kCacheBlock = 64 << 10;
// How much past where it is must have come for it to play on (ms): a stretch, not the next frame alone, so playing
// on a slow network goes on for a while each time rather than a frame at a time.
static const double kPlayAhead = 1000;

static BOOL pread_all(int fd, uint8_t *buf, size_t len, off_t off) {
  size_t done = 0;
  while (done < len) {
    ssize_t r = pread(fd, buf + done, len - done, off + (off_t)done);
    if (r < 0) {
      if (errno == EINTR) continue;
      return NO;
    }
    if (r == 0) return NO;
    done += (size_t)r;
  }
  return YES;
}

static BOOL pwrite_all(int fd, const uint8_t *buf, size_t len, off_t off) {
  size_t done = 0;
  while (done < len) {
    ssize_t w = pwrite(fd, buf + done, len - done, off + (off_t)done);
    if (w < 0) {
      if (errno == EINTR) continue;
      return NO;
    }
    if (w == 0) return NO;
    done += (size_t)w;
  }
  return YES;
}

// Per-view unlinked temporary file cache shared by AVPlayer (MBLoader) and WebKit (MBWebVideo):
// bytes already fetched from the app are served locally without another round trip across main thread / core.
@interface MBFileCache : NSObject
- (void)setTotal:(long long)total;
- (long long)total;
- (BOOL)hasBlock:(long long)block;
- (long long)nextCachedOffsetFrom:(long long)off limit:(long long)limit;
- (NSData *)readAt:(long long)off maxLength:(long long)maxLen;
- (BOOL)writeAt:(long long)off bytes:(const uint8_t *)bytes length:(long long)len;
- (void)markCompleteFrom:(long long)start to:(long long)end isEOF:(BOOL)eof;
- (void)close;
@end

@implementation MBFileCache {
  os_unfair_lock _lock;
  int _fd;
  long long _total;
  uint8_t *_bits;
  size_t _bitCap;
}

- (instancetype)init {
  self = [super init];
  if (!self) return nil;
  _lock = OS_UNFAIR_LOCK_INIT;
  _fd = -1;
  _total = -1;
  NSString *tmpl = [NSTemporaryDirectory() stringByAppendingPathComponent:@"invar-vid-XXXXXX"];
  char *path = strdup(tmpl.fileSystemRepresentation);
  if (path) {
    int fd = mkstemp(path);
    if (fd >= 0) {
      unlink(path);
      _fd = fd;
    }
    free(path);
  }
  return self;
}

- (BOOL)hasBlockLocked:(long long)block {
  if (_fd < 0 || block < 0) return NO;
  size_t idx = (size_t)(block >> 3);
  return idx < _bitCap && (_bits[idx] & (1u << (block & 7))) != 0;
}

- (BOOL)ensureBitsLocked:(long long)block {
  if (block < 0) return NO;
  size_t idx = (size_t)(block >> 3);
  if (idx < _bitCap) return YES;
  size_t next = _bitCap ? _bitCap : 64;
  while (next <= idx) next *= 2;
  uint8_t *grown = realloc(_bits, next);
  if (!grown) return NO;
  memset(grown + _bitCap, 0, next - _bitCap);
  _bits = grown;
  _bitCap = next;
  return YES;
}

- (void)setTotal:(long long)total {
  if (total < 0) return;
  os_unfair_lock_lock(&_lock);
  _total = total;
  os_unfair_lock_unlock(&_lock);
}

- (long long)total {
  os_unfair_lock_lock(&_lock);
  long long t = _total;
  os_unfair_lock_unlock(&_lock);
  return t;
}

- (BOOL)hasBlock:(long long)block {
  os_unfair_lock_lock(&_lock);
  BOOL ok = [self hasBlockLocked:block];
  os_unfair_lock_unlock(&_lock);
  return ok;
}

- (long long)nextCachedOffsetFrom:(long long)off limit:(long long)limit {
  os_unfair_lock_lock(&_lock);
  long long out = limit;
  if (_fd >= 0 && off >= 0 && off < limit) {
    long long firstB = off / kCacheBlock;
    long long lastB = (limit - 1) / kCacheBlock;
    for (long long b = firstB; b <= lastB; b++) {
      if ([self hasBlockLocked:b]) {
        long long bo = b * kCacheBlock;
        out = bo > off ? bo : off;
        break;
      }
    }
  }
  os_unfair_lock_unlock(&_lock);
  return out;
}

- (NSData *)readAt:(long long)off maxLength:(long long)maxLen {
  os_unfair_lock_lock(&_lock);
  if (_fd < 0 || off < 0 || maxLen <= 0) {
    os_unfair_lock_unlock(&_lock);
    return nil;
  }
  long long b = off / kCacheBlock;
  if (![self hasBlockLocked:b]) {
    os_unfair_lock_unlock(&_lock);
    return nil;
  }
  long long cap = MIN(maxLen, 512 << 10);
  long long availEnd = off;
  for (long long i = b; availEnd - off < cap; i++) {
    if (![self hasBlockLocked:i]) break;
    long long bEnd = (i + 1) * kCacheBlock;
    if (_total >= 0 && bEnd > _total) bEnd = _total;
    if (bEnd <= availEnd) break;
    availEnd = bEnd;
  }
  long long want = MIN(availEnd - off, cap);
  if (want <= 0) {
    os_unfair_lock_unlock(&_lock);
    return nil;
  }
  NSMutableData *data = [NSMutableData dataWithLength:(NSUInteger)want];
  BOOL ok = pread_all(_fd, data.mutableBytes, (size_t)want, (off_t)off);
  os_unfair_lock_unlock(&_lock);
  return ok ? data : nil;
}

- (BOOL)writeAt:(long long)off bytes:(const uint8_t *)bytes length:(long long)len {
  if (!bytes || off < 0 || len <= 0) return NO;
  os_unfair_lock_lock(&_lock);
  BOOL ok = _fd >= 0 && pwrite_all(_fd, bytes, (size_t)len, (off_t)off);
  os_unfair_lock_unlock(&_lock);
  return ok;
}

- (void)markCompleteFrom:(long long)start to:(long long)end isEOF:(BOOL)eof {
  if (start < 0 || end <= start) return;
  os_unfair_lock_lock(&_lock);
  if (_fd >= 0) {
    long long firstB = start / kCacheBlock;
    long long lastB = (end - 1) / kCacheBlock;
    for (long long b = firstB; b <= lastB; b++) {
      long long bStart = b * kCacheBlock;
      long long bEnd = bStart + kCacheBlock;
      if (start > bStart) continue;
      BOOL full = end >= bEnd;
      BOOL tail = !full && ((_total >= 0 && end >= _total) || eof);
      if ((full || tail) && [self ensureBitsLocked:b]) {
        _bits[(size_t)(b >> 3)] |= (uint8_t)(1u << (b & 7));
      }
    }
  }
  os_unfair_lock_unlock(&_lock);
}

- (void)close {
  os_unfair_lock_lock(&_lock);
  if (_fd >= 0) {
    close(_fd);
    _fd = -1;
  }
  if (_bits) {
    free(_bits);
    _bits = NULL;
    _bitCap = 0;
  }
  os_unfair_lock_unlock(&_lock);
}

- (void)dealloc {
  [self close];
}

@end

// ---------------------------------------------------------------------------
// Views of the platform: flipped on macOS (the app's coordinates are from the
// top left), a player's view whose own layer is the AVPlayerLayer (resized
// with it, never animated).

#if TARGET_OS_OSX
@interface MBFlipView : NSView
@end
@implementation MBFlipView
- (BOOL)isFlipped { return YES; }
@end

@interface MBPlayerView : MBFlipView
@end
@implementation MBPlayerView
- (instancetype)initWithFrame:(NSRect)f {
  self = [super initWithFrame:f];
  self.wantsLayer = YES;
  return self;
}
- (CALayer *)makeBackingLayer { return [AVPlayerLayer layer]; }
- (NSView *)hitTest:(NSPoint)p { return nil; }  // a video takes no input: the app's taps over it
@end

// A stream's (kind 4): its own layer what its frames are put on (their IOSurfaces: apple_stream.m).
@interface MBStreamView : MBFlipView
@end
@implementation MBStreamView
- (instancetype)initWithFrame:(NSRect)f {
  self = [super initWithFrame:f];
  self.wantsLayer = YES;
  // (its layer's contents the stream's, never drawn by the view)
  self.layerContentsRedrawPolicy = NSViewLayerContentsRedrawNever;
  return self;
}
- (NSView *)hitTest:(NSPoint)p { return nil; }  // a picture takes no input: the app's gestures over it
@end

// A web view's backing (kinds 2, 3, 5): a plain layer of its page's background colour under its web view in its box,
// what shows in the hole the app paints for it till its page draws, as it resizes and as it goes from page to page
// (its web process's layers not there yet), never the window's backdrop under it. Takes no input.
@interface MBBackingView : MBFlipView
@end
@implementation MBBackingView
- (instancetype)initWithFrame:(NSRect)f {
  self = [super initWithFrame:f];
  self.wantsLayer = YES;
  // (its layer's colour set by sync_bg_view, never drawn by the view)
  self.layerContentsRedrawPolicy = NSViewLayerContentsRedrawNever;
  return self;
}
- (NSView *)hitTest:(NSPoint)p { return nil; }
@end
static PView *new_bg_view(void) { return [[MBBackingView alloc] initWithFrame:NSZeroRect]; }
static PView *new_box(void) {
  MBFlipView *v = [[MBFlipView alloc] initWithFrame:NSZeroRect];
  v.wantsLayer = YES;
  v.layer.masksToBounds = YES;
  if (@available(macOS 14.0, *)) v.clipsToBounds = YES;
  return v;
}
static CGColorRef black_color(void) { return NSColor.blackColor.CGColor; }
#else
@interface MBPlayerView : UIView
@end
@implementation MBPlayerView
+ (Class)layerClass { return [AVPlayerLayer class]; }
@end
@interface MBStreamView : UIView
@end
@implementation MBStreamView
@end
// A web view's backing (kinds 2, 3, 5): as the Mac's MBBackingView, taking no touch.
static PView *new_bg_view(void) {
  UIView *v = [[UIView alloc] initWithFrame:CGRectZero];
  v.userInteractionEnabled = NO;
  v.backgroundColor = nil;
  v.hidden = YES;
  return v;
}
static PView *new_box(void) {
  UIView *v = [[UIView alloc] initWithFrame:CGRectZero];
  v.clipsToBounds = YES;
  v.backgroundColor = nil;
  return v;
}
static CGColorRef black_color(void) { return UIColor.blackColor.CGColor; }
#endif

// The view the views are put in, of the window drawn or handing input now (mb_views_use: each window of the run its
// own, mac_app.m), and each window's.
static PView *views_root;
static PView *views_roots[MB_WINS];
#if TARGET_OS_OSX
static NSMutableSet<NSNumber *> *hidden_wins;
static BOOL app_hidden;
#endif
// each window's: a view put elsewhere on its screen since its canvas's last frame was presented (moved, shown, hidden,
// closed, gone to or from it): that frame is presented in the transaction that puts it there (apple.h
// mb_views_take_moved)
static int views_moved[MB_WINS];

static void mark_views_moved(int wid) {
  if (wid >= 0 && wid < MB_WINS) views_moved[wid] = 1;
}

// the window whose root is in place (mb_views_use), -1 while none is
static int current_wid(void) {
  if (!views_root) return -1;
  for (int i = 0; i < MB_WINS; i++) {
    if (views_roots[i] == views_root) return i;
  }
  return -1;
}

// (a view opened or placed before any root is in place goes to the first window's)
static int active_wid(void) {
  int wid = current_wid();
  return wid >= 0 ? wid : 0;
}

static BOOL win_visible(int wid) {
  if (wid < 0) return NO;
#if TARGET_OS_OSX
  if (app_hidden) return NO;
  return !hidden_wins || ![hidden_wins containsObject:@(wid)];
#else
  (void)wid;
  return YES;
#endif
}

static PView *views_root_made(CGRect frame) {
#if TARGET_OS_OSX
  MBFlipView *v = [[MBFlipView alloc] initWithFrame:NSRectFromCGRect(frame)];
  v.wantsLayer = YES;
  if (v.layer) {
    v.layer.opaque = NO;
    v.layer.backgroundColor = NULL;
  }
#else
  UIView *v = [[UIView alloc] initWithFrame:frame];
  v.backgroundColor = nil;
  v.opaque = NO;
#endif
  return v;
}

// (the first window's, whichever is in place now: put in place only while none is)
id mb_views_root(CGRect frame) {
  if (views_roots[0]) return views_roots[0];
  views_roots[0] = views_root_made(frame);
  if (!views_root) views_root = views_roots[0];
  return views_roots[0];
}

id mb_views_root_of(int wid, CGRect frame) {
  if (wid <= 0) return mb_views_root(frame);
  if (wid >= MB_WINS) return nil;
  if (!views_roots[wid]) views_roots[wid] = views_root_made(frame);
  return views_roots[wid];
}

void mb_views_use(int wid) {
  if (wid >= 0 && wid < MB_WINS && views_roots[wid]) views_root = views_roots[wid];
}

static void detach_views_of_window(int wid);
static void clear_frosts_of_window(int wid);

void mb_views_forget(int wid) {
  if (wid <= 0 || wid >= MB_WINS) return;
  detach_views_of_window(wid);
  // (its frosts and what it had moved gone with it: a window made again in its slot starts with none)
  clear_frosts_of_window(wid);
  views_moved[wid] = 0;
#if TARGET_OS_OSX
  [hidden_wins removeObject:@(wid)];
#endif
  // (the one in place, the window gone: the first's put back, as mb_views_use would, not held on to)
  if (views_root == views_roots[wid]) views_root = views_roots[0];
  [views_roots[wid] removeFromSuperview];
  views_roots[wid] = nil;
}

// ---------------------------------------------------------------------------
// Reads: what the player's loading requests wait on, asked of the app.

// One loading request of the player's: its range (of the main thread's), the
// request itself (touched on lq only).
@interface MBLoad : NSObject
@property(nonatomic, strong) AVAssetResourceLoadingRequest *req;  // lq's
@property(nonatomic) BOOL cancelled;                               // lq's
// the main thread's:
@property(nonatomic) long long next, end;  // the next offset it wants; its end (-1: the file's)
@property(nonatomic) BOOL hasData, wantsInfo, infoSent, gone, unalignedRetry;
@end
@implementation MBLoad
@end

@interface MBRead : NSObject
@property(nonatomic) int32_t rid;
@property(nonatomic) long long off, len;
@property(nonatomic) long long got;  // its bytes answered so far (it is answered as they come)
@property(nonatomic) BOOL cacheBroken;
@property(nonatomic, strong) MBLoad *load;
@end
@implementation MBRead
@end

@class MBNative;

@interface MBLoader : NSObject <AVAssetResourceLoaderDelegate>
@property(nonatomic, weak) MBNative *view;
@property(nonatomic, strong) NSMutableArray<MBLoad *> *loads;  // lq's
@end

// ---------------------------------------------------------------------------

@class MBSiteHandler, MBWebVideo;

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

// A stretch of a video's frames, decoded and kept for a finger going back along its timeline (apple_scrub.h).
@interface MBScrubFrames : NSObject
@property(nonatomic) double from, to;  // ms: the first one's start, the last one's end
@property(nonatomic, strong) NSArray<NSNumber *> *times;  // each one's start (ms), in order
@property(nonatomic, strong) NSArray *pictures;           // each one (CGImage), at the view's size
@end

#if MB_CAMERA
@class MBCamera;
#endif
@interface MBNative : NSObject <WKNavigationDelegate, WKUIDelegate>
@property(nonatomic) int32_t vid, kind;
@property(nonatomic) int wid;                 // window id holding this view's box (-1 if detached)
@property(nonatomic, strong) PView *box;      // clips: at the clip rect
@property(nonatomic, strong) PView *content;  // in it: at the view's rect
@property(nonatomic, strong) PView *bg;       // in it under its content, at the same rect: a web view's backing
@property(nonatomic, assign) uint32_t bgRgba;  // its backing's colour (0xRRGGBBAA; alpha 0: none shown)
@property(nonatomic, assign) BOOL hasBgP3;
@property(nonatomic, assign) double bgP3R, bgP3G, bgP3B, bgP3A;
@property(nonatomic) double x, y, w, h, cx0, cy0, cx1, cy1;
@property(nonatomic) double r0, r1, r2, r3;  // its corners (top left, then round it)
@property(nonatomic) BOOL shown, placed, failed, closed;
// A player's failure: -2 unsupported format, -3 unreadable structure, -1 another failure.
@property(nonatomic) int32_t playerFailure;
// where it is stacked: over those of a lower z (opened later, or raised later: view_tell 5)
@property(nonatomic) int64_t z;
// a player's
@property(nonatomic, strong) AVPlayer *player;
// bumped when a play is asked, or undone (pause, close): a play waiting for the audio session (playPending, which
// counts as playing for it) is dropped if it moved
@property(nonatomic) NSUInteger playGen;
@property(nonatomic) BOOL playPending;
@property(nonatomic, strong) AVPlayerItem *item;
@property(nonatomic, strong) AVPlayerLayer *playerLayer;
@property(nonatomic, strong) AVPlayerItemVideoOutput *output;
// WebM and some MP4 video on the Mac are decoded by WebKit, whose support is wider than AVPlayer's.
@property(nonatomic, strong) MBWebVideo *webVideo;
// MP4 can contain a video track AVPlayer silently ignores. Choose its decoder before telling the app it is ready.
@property(nonatomic) BOOL decidingCodec, avDetached, readFailed;
@property(nonatomic, strong) NSMutableArray<NSArray<NSNumber *> *> *codecControls;
// a stream's (kind 4): the stream whose frames its layer shows
@property(nonatomic) int32_t streamSid;
#if MB_CAMERA
@property(nonatomic, strong) MBCamera *camera;  // a camera's (kind 6)
#endif
@property(nonatomic, strong) MBLoader *loader;
@property(nonatomic, strong) MBFileCache *fileCache;
@property(nonatomic, strong) dispatch_queue_t lq;
@property(nonatomic, copy) NSString *uti;
@property(nonatomic) long long total;  // the file's size, -1 not known yet
@property(nonatomic) double answered;  // bytes given
@property(nonatomic) int nanswers;
@property(nonatomic) double logNext;  // the next count of bytes to log a read at
@property(nonatomic) int32_t nextRid;
@property(nonatomic) double speed;
// a seek on its way (to seekMs), and the one asked meanwhile to go to once it is done (chaseMs), if any
@property(nonatomic) BOOL seeking, chasing, seekNear;
@property(nonatomic) int seekGen;  // the seek on its way (one let go of for another: not this one's completion)
@property(nonatomic) double seekMs, chaseMs;
@property(nonatomic) BOOL chaseNear;  // the one asked meanwhile is to go about there (seekTo:near:)
// a finger on its timeline (op 9) and the frames kept for it going back (apple_scrub.h)
@property(nonatomic) BOOL scrubbing, scrubServed, scrubLanding, scrubDecoding;
@property(nonatomic) double scrubLastMs, scrubShownMs, scrubWant;
@property(atomic) int scrubGen;
@property(nonatomic, strong) MBScrubFrames *scrubFrames;
@property(nonatomic, strong) CALayer *scrubLayer;
@property(nonatomic) CGImageRef scrubPicture;  // the one shown (its layer holds it)
@property(nonatomic) BOOL observing, readyLogged, frameLogged;
@property(nonatomic, strong) NSMutableArray<MBRead *> *pending;                  // not yet taken
@property(nonatomic, strong) NSMutableDictionary<NSNumber *, MBRead *> *taken;  // taken, not answered to its end
@property(nonatomic, strong) NSMutableArray<NSNumber *> *lettingGo;  // taken, then let go of: not told yet
@property(nonatomic, strong) NSMutableArray<MBLoad *> *loads;
@property(nonatomic) CVPixelBufferRef lastFrame;
// its frames' times (ms, comma between: nil not read yet) and a frame grabbed (PNG; stillState 1 grabbing, 2 here,
// -1 failed)
@property(nonatomic, copy) NSString *frames;
@property(nonatomic) BOOL framesAsked;
@property(nonatomic, strong) NSData *still;
@property(nonatomic) int stillState;
@property(nonatomic) int grabGen;
// a page's
@property(nonatomic, strong) WKWebView *web;
@property(nonatomic) BOOL loaded;
@property(nonatomic) int htmlLen;
@property(nonatomic) BOOL mediaSuspended;
@property(nonatomic) BOOL pageHovered;
@property(nonatomic) BOOL ignoringMouseMove;
@property(nonatomic) BOOL needsSnap;
@property(nonatomic, copy) NSString *audioTok;
@property(nonatomic, strong) PImage *snap;
@property(nonatomic) BOOL snapping;  // a picture of it being taken (refreshSnap)
@property(nonatomic) BOOL told;      // its readiness told to the app (mb_host_outside)
// how it stands (mb_host_view_info) as the app was last told (stood); a player's clock's observer (stood as it plays)
@property(nonatomic) BOOL stoodTold;
@property(nonatomic) int32_t stoodState;
@property(nonatomic, strong) id ticks;
// a site's
@property(nonatomic, strong) MBSiteHandler *handler;
@property(nonatomic, strong) NSMutableArray<NSString *> *said;
@property(nonatomic, strong) NSMutableDictionary<NSNumber *, MBSiteReq *> *reqs;
@property(nonatomic) int32_t nextReq;
@property(nonatomic) double scale;
// a browser's (kind 5): why its last page did not load ("" none), its classified error kind (0 none, 1 load_failed,
// 2 renderer_unresponsive, 3 renderer_exited, 4 browser_exited), the address of the document on screen (settleAddress,
// its only writer; "" before the first commit), favicon URL ("" none), and whether its web view is watched (KVO)
@property(nonatomic, copy) NSString *pageError;
@property(nonatomic) NSInteger pageErrorKind;
@property(nonatomic, copy) NSString *committedURL;
// where WebKit does not say the document's address itself (settleAddress): whether `web.URL` is the committed document's
// while it still loads (from its commit till another navigation starts), and whether a load the app asked for has not
// started yet (`web.URL` is that load's address meanwhile)
@property(nonatomic) BOOL documentOwnsURL;
@property(nonatomic) BOOL loadAsked;
@property(nonatomic) BOOL browserFocused;
@property(nonatomic) BOOL browserFullscreen;
@property(nonatomic) BOOL fullscreenNeedsRestore;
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
@property(nonatomic, copy) NSString *pageIcon;
@property(nonatomic) int iconGen;
@property(nonatomic) BOOL browserWatched;
// a browser's partition (its data store's: browser_store) and the zones it leaves by (leave_zones)
@property(nonatomic, copy) NSString *partition;
@property(nonatomic, copy) NSArray<NSString *> *zones;
// a browser's: its partition kept on the device (browser_store), its new windows told to the app (`open_tab`)
@property(nonatomic) BOOL persistent;
@property(nonatomic) BOOL openTab;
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
@property(nonatomic) int32_t mediaAskSeq;
@property(nonatomic, strong) NSMutableDictionary<NSNumber *, void (^)(BOOL)> *mediaAsks;
// a page's and a site's: when a person's own input last reached it (CACurrentMediaTime, ms: a real mouse button or key
// pressed down on it on macOS, mb_views_note_input; a finger touching down on it on iOS, MBInputNote), never a page
// script's; told with each `said` as its age (`input_age_ms`, -1 where none came yet)
@property(nonatomic) double lastInputMs;
@property(nonatomic) BOOL hasInput;
// a page's and a site's: the scripts the app sent (view_tell 1), waiting for the page there (loaded, or said something
// since it started); who takes a finger on it (view_tell 2: "all", "through", "pinch", "vertical") and the slop; how
// long a site's request waits for its head before the app is told (view_tell 3); where the app draws what takes a press
// over it (view_tell 4: x0 y0 x1 y1 …, points; a finger there is the canvas's)
@property(nonatomic, strong) NSMutableArray<NSString *> *scripts;
@property(nonatomic, copy) NSArray<NSNumber *> *covers;
@property(nonatomic) BOOL there;
@property(nonatomic, copy) NSString *touchMode;
@property(nonatomic) double slop;
@property(nonatomic) double headWaitMs;
- (void)say:(NSDictionary *)event;
- (void)runScripts;
- (void)grabPage;
- (void)advance:(MBLoad *)l;
- (void)drop:(MBLoad *)l;
- (void)end:(MBLoad *)l error:(BOOL)err;
- (void)logState;
- (void)refreshSnap;
- (void)seekTo:(double)ms;
- (void)seekTo:(double)ms near:(BOOL)near;
- (BOOL)hasAt:(double)ms;
- (void)playWhatCame;
- (CGImageRef)copyShownImage:(CVPixelBufferRef *)outPixelBuffer;
- (CGImageRef)copyFrame;
- (void)stood;
- (void)tell:(int)state;
@end

@interface MBNative (Scrub)
- (void)scrubOn:(BOOL)on;
- (BOOL)scrubTo:(double)ms API_AVAILABLE(macos(13.0), ios(16.0));
- (BOOL)scrubShow:(double)ms;
- (void)scrubLayout;
- (void)scrubHide;
- (void)scrubDecodeBefore:(double)ms API_AVAILABLE(macos(13.0), ios(16.0));
@end

int32_t mb_host_view_info(int32_t vid, double *out);

static NSMutableDictionary<NSNumber *, MBNative *> *views;
// The audio session follows the media views that play (iOS: apple_audio_session.h; the Mac needs none).
static void media_session_sync(MBNative *starting);
static void media_session_failed(MBNative *v);
// a site's own scheme, `<the app's site name>-preview` (@hostapi.set_site_name, "mbui" till it says): nothing else
// answers it
static NSString *kSiteScheme = @"mbui-preview";
void mb_host_set_site_name(moonbit_string_t name) {
  NSString *n = mb_ns_from_string(name);
  if (n.length) kSiteScheme = [n stringByAppendingString:@"-preview"];
}
static int32_t next_vid;
static int64_t next_z;  // the z the next view opened or raised takes: over all the others
static void *kStatus = &kStatus, *kReady = &kReady, *kBrowser = &kBrowser, *kBrowserFocus = &kBrowserFocus,
            *kBrowserAudio = &kBrowserAudio;

static BOOL wk_supports_set_page_muted(void) {
#if TARGET_OS_OSX
  // Matches set_page_muted()'s selector check; iOS does not touch private WebKit selectors.
  return [WKWebView instancesRespondToSelector:NSSelectorFromString(@"_setPageMuted:")];
#else
  return NO;
#endif
}

static BOOL wk_supports_is_playing_audio(void) {
#if TARGET_OS_OSX
  // Matches set_page_muted()'s private selector style (_isPlayingAudio KVO); iOS reports unsupported without private APIs.
  return [WKWebView instancesRespondToSelector:NSSelectorFromString(@"_isPlayingAudio")];
#else
  return NO;
#endif
}

static BOOL wk_is_playing_audio(WKWebView *wv) {
#if TARGET_OS_OSX
  if (!wv) return NO;
  SEL sel = NSSelectorFromString(@"_isPlayingAudio");
  if (![wv respondsToSelector:sel]) return NO;
  return ((BOOL (*)(id, SEL))objc_msgSend)(wv, sel);
#else
  (void)wv;
  return NO;
#endif
}

// WebKit's selector of the committed document's address, NULL where it is not asked for (iOS: no private selector
// there; `address_public_only`, the host test's: the public rule run on macOS too).
static BOOL address_public_only;
static SEL wk_committed_url_sel(void) {
#if TARGET_OS_OSX
  SEL sel = NSSelectorFromString(@"_committedURL");
  if (!address_public_only && [WKWebView instancesRespondToSelector:sel]) return sel;
#else
  (void)address_public_only;
#endif
  return NULL;
}

static NSString *browser_error_kind_str(NSInteger kind) {
  switch (kind) {
    case 1: return @"load_failed";
    case 2: return @"renderer_unresponsive";
    case 3: return @"renderer_exited";
    case 4: return @"browser_exited";
    default: return @"none";
  }
}

static BOOL win_visible(int wid);
static void set_page_muted(WKWebView *wv, BOOL muted);
static void sync_page_media(MBNative *v);
static void stack_in(MBNative *v, PView *root);
static void round_layer(PView *c, double r0, double r1, double r2, double r3);
static NSString *mb_browser_rule(NSURL *u);

static void fill_info(AVAssetResourceLoadingRequest *req, NSString *uti, long long total) {
  AVAssetResourceLoadingContentInformationRequest *ci = req.contentInformationRequest;
  if (!ci) return;
  ci.contentType = uti;
  if (total >= 0) ci.contentLength = total;
  ci.byteRangeAccessSupported = YES;
}

@implementation MBLoader

- (BOOL)resourceLoader:(AVAssetResourceLoader *)rl
    shouldWaitForLoadingOfRequestedResource:(AVAssetResourceLoadingRequest *)req {
  MBNative *v = self.view;
  if (!v || v.closed || v.avDetached) return NO;
  AVAssetResourceLoadingDataRequest *dr = req.dataRequest;
  long long off = dr ? dr.currentOffset : 0;
  long long len = dr ? (long long)dr.requestedLength - (dr.currentOffset - dr.requestedOffset) : 0;
  BOOL toEnd = dr ? dr.requestsAllDataToEndOfResource : NO;
  long long origEnd = toEnd ? -1 : off + len;
  BOOL info = req.contentInformationRequest != nil;
  BOOL data = dr != nil;
  BOOL infoSent = NO;
  MBFileCache *cache = v.fileCache;
  long long cachedTotal = cache ? [cache total] : -1;
  if (cachedTotal >= 0) {
    if (info) {
      fill_info(req, v.uti, cachedTotal);
      infoSent = YES;
    }
    if (!data) {
      [req finishLoading];
      return YES;
    }
    long long reqEnd = toEnd ? cachedTotal : MIN(origEnd, cachedTotal);
    while (off < reqEnd) {
      NSData *chunk = [cache readAt:off maxLength:reqEnd - off];
      if (!chunk) break;
      [dr respondWithData:chunk];
      off += (long long)chunk.length;
    }
    if (off >= reqEnd) {
      [req finishLoading];
      return YES;
    }
  }
  MBLoad *l = [MBLoad new];
  l.req = req;
  if (!self.loads) self.loads = [NSMutableArray new];
  [self.loads addObject:l];
  __weak MBNative *wv = v;
  dispatch_async(dispatch_get_main_queue(), ^{
    MBNative *mv = wv;
    if (!mv || mv.closed || mv.avDetached) return;
    l.next = off;
    l.end = origEnd;
    l.hasData = data;
    l.wantsInfo = info;
    l.infoSent = infoSent;
    [mv.loads addObject:l];
    [mv advance:l];
  });
  return YES;
}

- (void)resourceLoader:(AVAssetResourceLoader *)rl didCancelLoadingRequest:(AVAssetResourceLoadingRequest *)req {
  MBLoad *l = nil;
  for (MBLoad *x in self.loads)
    if (x.req == req) l = x;
  if (!l) return;
  l.cancelled = YES;
  [self.loads removeObject:l];
  __weak MBNative *wv = self.view;
  dispatch_async(dispatch_get_main_queue(), ^{ [wv drop:l]; });
}

@end

// A failed byte read and an interrupted player may be tried again. A format the system cannot decode, or a file it
// cannot parse, needs a different file instead. Keep the system's distinction for the player above the host.
static int32_t player_failure(NSError *error) {
  for (NSError *e = error; e; e = e.userInfo[NSUnderlyingErrorKey]) {
    if (![e.domain isEqualToString:AVFoundationErrorDomain]) continue;
    if (e.code == AVErrorFileFormatNotRecognized || e.code == AVErrorDecoderNotFound ||
        e.code == AVErrorFormatUnsupported) return -2;
    if (e.code == AVErrorFileFailedToParse) return -3;
  }
  return -1;
}

// A download without an opted-in handler: its destination refused, and it cancelled.
API_AVAILABLE(macos(11.3), ios(14.5))
@interface MBDownloadRefuser : NSObject <WKDownloadDelegate>
@end

@implementation MBDownloadRefuser
- (void)download:(WKDownload *)d
    decideDestinationUsingResponse:(NSURLResponse *)r
                 suggestedFilename:(NSString *)name
                 completionHandler:(void (^)(NSURL *))done {
  done(nil);
}
@end

API_AVAILABLE(macos(11.3), ios(14.5))
static void refuse_download(MBNative *v, WKDownload *d) {
  static MBDownloadRefuser *refuser;
  if (!refuser) refuser = [MBDownloadRefuser new];
  d.delegate = refuser;
  [d cancel:nil];
  vlog(@"view %d: a download begun was cancelled", v.vid);
}

#if TARGET_OS_OSX
#import "mac_browser_download.h"
#endif

@implementation MBNative {
  double _stoodSaid[10];  // mb_host_view_info's numbers as the app was last told (stood)
}

// How it stands (mb_host_view_info) may have changed: the app told where it did (apple.h's mb_host_outside: kind 13,
// packages/ui/src/hostcall.pion's outside_stood), which reads it then, not each frame. Asked as anything changes (its player's
// state, its clock as it plays, a seek, its bytes, a page loaded): told only where something did.
- (void)stood {
  if (self.closed) return;
  double now[10];
  int32_t st = mb_host_view_info(self.vid, now);
  if (self.stoodTold && st == self.stoodState && !memcmp(now, _stoodSaid, sizeof now)) return;
  self.stoodTold = YES;
  self.stoodState = st;
  memcpy(_stoodSaid, now, sizeof now);
  // State 2 says when the entire file has reached a decoder that has not shown a frame yet.
  // -1 says a camera was lost, which one back before the app's next frame would not show (native.pion's view_stood).
  mb_host_outside(MB_OUTSIDE_STOOD, self.vid, st == 2 ? 2 : self.kind == 6 && st < 0 ? -1 : 0);
}

// To `ms`, exactly (or `near`: about there, the player's own choice of where it gets to at once), one seek at a time
// (Apple's QA1820, chasing the time): asked again while one is on its way, the last asked goes once it is done and
// those between are skipped, so a finger along the timeline sees each frame it gets to (AVPlayer gives up a seek on
// its way for the next, and while the finger moves none would show).
- (void)seekTo:(double)ms {
  [self seekTo:ms near:NO];
}

- (void)seekTo:(double)ms near:(BOOL)near {
  // (a finger on its timeline: shown from the frames kept for it where they have it, apple_scrub.h)
  if (@available(macOS 13.0, iOS 16.0, *)) {
    if (!near && self.scrubbing && self.item.status == AVPlayerItemStatusReadyToPlay && [self scrubTo:ms]) return;
  }
  // (one on its way to what is here, or the item not ready for one yet: this one next, once it is; an exact seek
  // preempts an in-flight approximate scrub seek at once, and one waiting on the network is replaced at once)
  if (self.item.status != AVPlayerItemStatusReadyToPlay ||
      (self.seeking && [self hasAt:self.seekMs] && (near || !self.seekNear))) {
    self.chasing = YES;
    self.chaseMs = ms;
    self.chaseNear = near;
    [self stood];
    return;
  }
  self.seeking = YES;
  self.chasing = NO;
  self.seekMs = ms;
  self.seekNear = near;
  [self stood];
  int gen = ++self.seekGen;
  __weak MBNative *wv = self;
  // (to the µs: a frame's start, said with its fraction of a ms, is that frame's, not the one before; near, a key frame
  // within a second, as Android's NEAR_US: unbounded, a film with key frames far apart shows its one key frame all
  // along a finger's way through it)
  CMTime slack = near ? CMTimeMake(1, 1) : kCMTimeZero;
  [self.player seekToTime:CMTimeMake((int64_t)llround(ms * 1000.0), 1000000)
          toleranceBefore:slack
           toleranceAfter:slack
        completionHandler:^(BOOL done) {
          dispatch_async(dispatch_get_main_queue(), ^{
            MBNative *v = wv;
            if (!v || v.seekGen != gen) return;
            v.seeking = NO;
            if (v.chasing && !v.closed) {
              v.chasing = NO;
              [v seekTo:v.chaseMs near:v.chaseNear];
            }
            // (the player's picture there now: the frames' over it gone, unless a finger is shown one of them)
            if (!v.seeking && !v.chasing && !(v.scrubbing && v.scrubServed)) [v scrubHide];
            [v playWhatCame];
            [v stood];
            mb_host_request_frame();
          });
        }];
}

// Whether what plays at `ms` has come (a range the item has loaded holds it).
- (BOOL)hasAt:(double)ms {
  for (NSValue *r in self.item.loadedTimeRanges) {
    CMTimeRange tr = r.CMTimeRangeValue;
    double a = CMTimeGetSeconds(tr.start) * 1000.0, b = CMTimeGetSeconds(CMTimeRangeGetEnd(tr)) * 1000.0;
    if (a <= ms + 1 && ms < b) return YES;
  }
  return NO;
}

// Played, waiting only for what has not come: AVPlayer, left to itself, waits until it reckons the rest will come
// before it is played (AVPlayerWaitingToMinimizeStallsReason), on a slow network all of it; what has come plays at
// once, and where it runs out it waits again (the player's own waiting for bytes) until the next has come.
- (void)playWhatCame {
  if (self.seeking || self.chasing || self.player.rate <= 0) return;
  if (self.player.timeControlStatus != AVPlayerTimeControlStatusWaitingToPlayAtSpecifiedRate) return;
  if (![self.player.reasonForWaitingToPlay isEqualToString:AVPlayerWaitingToMinimizeStallsReason]) return;
  CMTime t = self.player.currentTime;
  if (!CMTIME_IS_NUMERIC(t)) return;
  double now = CMTimeGetSeconds(t) * 1000.0, dur = [self durationMs];
  // (up to its end: its last stretch is shorter)
  if ([self hasAt:dur > 0 ? fmin(now + kPlayAhead, dur - 1) : now + kPlayAhead]) [self.player playImmediatelyAtRate:self.player.rate];
}

// The video track's frames' times (its samples' presentation times, through a sample cursor: the index only), on a
// queue of its own; said once read.
- (void)readFrames {
  if (self.framesAsked) return;
  self.framesAsked = YES;
  if (@available(macOS 12.0, iOS 16.0, *)) {
    AVAsset *asset = self.item.asset;
    __weak MBNative *wv = self;
    int32_t vid = self.vid;
    [asset loadTracksWithMediaType:AVMediaTypeVideo
                 completionHandler:^(NSArray<AVAssetTrack *> *tracks, NSError *error) {
                   NSMutableArray<NSNumber *> *times = [NSMutableArray new];
                   AVAssetTrack *track = tracks.firstObject;
                   {
                     if (track.canProvideSampleCursors) {
                       AVSampleCursor *cur = [track makeSampleCursorAtFirstSampleInDecodeOrder];
                       while (cur) {
                         CMTime t = cur.presentationTimeStamp;
                         if (CMTIME_IS_NUMERIC(t)) [times addObject:@(CMTimeGetSeconds(t) * 1000.0)];
                         if ([cur stepInDecodeOrderByCount:1] != 1) break;
                       }
                     }
                   }
                   [times sortUsingSelector:@selector(compare:)];
                   NSMutableArray<NSString *> *words = [NSMutableArray new];
                   for (NSNumber *n in times) [words addObject:[NSString stringWithFormat:@"%.3f", n.doubleValue]];
                   NSString *joined = [words componentsJoinedByString:@","];
                   dispatch_async(dispatch_get_main_queue(), ^{
                     vlog(@"view %d: %lu frames read%@", vid, (unsigned long)times.count,
                          error ? [@": " stringByAppendingString:error.localizedDescription] : @"");
                     if (wv) wv.frames = joined;
                     mb_host_request_frame();
                   });
                 }];
  } else {
    self.frames = @"";
  }
}

// The frame showing at `ms` at its own size, the closest (no tolerance), as a PNG.
- (void)grabAt:(double)ms {
  int gen = ++self.grabGen;
  self.stillState = 1;
  self.still = nil;
  AVAssetImageGenerator *g = [AVAssetImageGenerator assetImageGeneratorWithAsset:self.item.asset];
  g.appliesPreferredTrackTransform = YES;
  g.requestedTimeToleranceBefore = kCMTimeZero;
  g.requestedTimeToleranceAfter = kCMTimeZero;
  __weak MBNative *wv = self;
  int32_t vid = self.vid;
  NSValue *time = [NSValue valueWithCMTime:CMTimeMake((int64_t)llround(ms), 1000)];
  [g generateCGImagesAsynchronouslyForTimes:@[time] completionHandler:^(CMTime requested, CGImageRef img, CMTime actual,
                                                                       AVAssetImageGeneratorResult result, NSError *error) {
    NSMutableData *png = nil;
    if (img) {
      png = [NSMutableData new];
      CGImageDestinationRef dst =
          CGImageDestinationCreateWithData((__bridge CFMutableDataRef)png, CFSTR("public.png"), 1, NULL);
      if (dst) {
        CGImageDestinationAddImage(dst, img, NULL);
        if (!CGImageDestinationFinalize(dst)) png = nil;
        CFRelease(dst);
      } else {
        png = nil;
      }
    }
    dispatch_async(dispatch_get_main_queue(), ^{
      MBNative *v = wv;
      if (!v || v.closed || v.grabGen != gen) return;
      vlog(@"view %d: frame at %.0f ms %@", vid, ms,
           png ? [NSString stringWithFormat:@"grabbed (%lu bytes)", (unsigned long)png.length]
               : [@"not grabbed: " stringByAppendingString:error.localizedDescription ?: @"?"]);
      v.still = png;
      v.stillState = png ? 2 : -1;
      mb_host_outside(MB_OUTSIDE_GRAB, vid, png ? 1 : -1);
      mb_host_request_frame();
    });
  }];
}


// The frame showing now (the player's picture), at most `side` pixels on its longer side, as a JPEG:
// what a viewer closing into its thumbnail goes with (native.pion grab_shown).
// Captures the active CGImage/CVPixelBuffer on the main thread and runs downscaling + JPEG encoding off-thread.
- (void)grabShown:(double)side {
  int gen = ++self.grabGen;
  self.stillState = 1;
  self.still = nil;
  CGImageRef img = NULL;
  CVPixelBufferRef pb = NULL;
  img = [self copyShownImage:&pb];
  if (!img && !pb) {
    vlog(@"view %d: the frame shown not grabbed", self.vid);
    self.still = nil;
    self.stillState = -1;
    mb_host_outside(MB_OUTSIDE_GRAB, self.vid, -1);
    mb_host_request_frame();
    return;
  }
  __weak MBNative *wv = self;
  int32_t vid = self.vid;
  dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
    NSData *jpeg = mb_apple_encode_frame_jpeg(img, pb, side);
    if (img) CGImageRelease(img);
    if (pb) CVPixelBufferRelease(pb);
    dispatch_async(dispatch_get_main_queue(), ^{
      MBNative *v = wv;
      if (!v || v.closed || v.grabGen != gen) return;
      vlog(@"view %d: the frame shown %@", vid,
           jpeg ? [NSString stringWithFormat:@"grabbed (%lu bytes)", (unsigned long)jpeg.length] : @"not grabbed");
      v.still = jpeg;
      v.stillState = jpeg ? 2 : -1;
      mb_host_outside(MB_OUTSIDE_GRAB, vid, jpeg ? 1 : -1);
      mb_host_request_frame();
    });
  });
}

- (void)dealloc {
  [_fileCache close];
  if (_lastFrame) CVPixelBufferRelease(_lastFrame);
}

// ---- a player's reads ----

// The load's next read asked, or it finished (done, or only what the file is wanted, and known).
- (void)advance:(MBLoad *)l {
  if (l.gone) return;
  if (self.failed) {
    [self end:l error:YES];
    return;
  }
  if (l.wantsInfo && !l.infoSent && self.total >= 0) {
    l.infoSent = YES;
    NSString *uti = self.uti;
    long long total = self.total;
    dispatch_async(self.lq, ^{
      if (!l.cancelled) fill_info(l.req, uti, total);
    });
  }
  if (!l.hasData) {
    if (l.wantsInfo && !l.infoSent) [self ask:l off:0 len:2];  // what the file is: its size, from a small read
    else [self end:l error:NO];
    return;
  }
  long long end = l.end;
  if (self.total >= 0 && (end < 0 || end > self.total)) end = self.total;
  if (end >= 0 && l.next >= end) {
    [self end:l error:NO];
    return;
  }
  if (self.fileCache && (!l.wantsInfo || l.infoSent)) {
    long long limit = end >= 0 ? end : (self.total >= 0 ? self.total : l.next + kMaxRead);
    while (l.next < limit) {
      NSData *chunk = [self.fileCache readAt:l.next maxLength:limit - l.next];
      if (!chunk) break;
      l.next += (long long)chunk.length;
      dispatch_async(self.lq, ^{
        if (!l.cancelled) [l.req.dataRequest respondWithData:chunk];
      });
    }
    if (end >= 0 && l.next >= end) {
      [self end:l error:NO];
      return;
    }
  }
  long long reqOff = l.unalignedRetry ? l.next : (l.next / kCacheBlock) * kCacheBlock;
  l.unalignedRetry = NO;
  long long reqEnd = end >= 0 ? ((end + kCacheBlock - 1) / kCacheBlock) * kCacheBlock : reqOff + kMaxRead;
  if (self.total >= 0 && reqEnd > self.total) reqEnd = self.total;
  if (reqEnd - reqOff > kMaxRead) reqEnd = reqOff + kMaxRead;
  if (self.fileCache) {
    long long nextCached = [self.fileCache nextCachedOffsetFrom:l.next limit:reqEnd];
    if (nextCached > l.next && nextCached < reqEnd) reqEnd = nextCached;
  }
  long long reqLen = reqEnd - reqOff;
  if (reqLen <= 0) {
    reqOff = l.next;
    reqLen = end >= 0 ? MIN(end - l.next, kMaxRead) : kMaxRead;
  }
  [self ask:l off:reqOff len:reqLen];
}

- (void)ask:(MBLoad *)l off:(long long)off len:(long long)len {
  MBRead *r = [MBRead new];
  r.rid = ++self.nextRid;
  r.off = off;
  r.len = len;
  r.load = l;
  [self.pending addObject:r];
  // the player waits on the app's bytes now: not the host's work until they come (apple.h's mb_host_outside, 0)
  mb_host_outside(MB_OUTSIDE_VIEW, self.vid, 0);
  [self stood];
  mb_host_request_frame();
}

// The load finished: done, or failed (an error the player sees).
- (void)end:(MBLoad *)l error:(BOOL)err {
  if (l.gone) return;
  l.gone = YES;
  [self.loads removeObject:l];
  MBLoader *loader = self.loader;
  dispatch_async(self.lq, ^{
    if (!l.cancelled) {
      if (err)
        [l.req finishLoadingWithError:[NSError errorWithDomain:NSURLErrorDomain
                                                          code:NSURLErrorCannotOpenFile
                                                      userInfo:nil]];
      else
        [l.req finishLoading];
    }
    [loader.loads removeObject:l];
  });
}

// The player gave the load up: its reads not asked any more, those under way let go of (the app stops them), their
// answers dropped.
- (void)drop:(MBLoad *)l {
  l.gone = YES;
  [self.loads removeObject:l];
  NSMutableArray *keep = [NSMutableArray new];
  for (MBRead *r in self.pending)
    if (r.load != l) [keep addObject:r];
  self.pending = keep;
  for (NSNumber *rid in self.taken.allKeys) {
    if (self.taken[rid].load != l) continue;
    [self.taken removeObjectForKey:rid];
    if (!self.lettingGo) self.lettingGo = [NSMutableArray new];
    [self.lettingGo addObject:rid];
  }
  if (self.lettingGo.count) mb_host_request_frame();
}

// Read `rid`'s next bytes (after those it was answered before), as the app has them: given to the load as they come,
// its next read asked once it has had its last answer (`more` NO).
- (void)answer:(int32_t)rid data:(const uint8_t *)bytes length:(long long)n total:(double)total more:(BOOL)more {
  MBRead *r = self.taken[@(rid)];
  if (!r) return;
  if (!more || total == -2) [self.taken removeObjectForKey:@(rid)];
  MBLoad *l = r.load;
  if (total == -2) {
    vlog(@"view %d: read at %lld failed", self.vid, r.off);
    self.failed = YES; self.readFailed = YES;
    media_session_failed(self);
    [self tell:-1];
    for (MBLoad *x in [self.loads copy]) [self end:x error:YES];
    [self.pending removeAllObjects];
    return;
  }
  if (total >= 0) {
    self.total = (long long)total;
    [self.fileCache setTotal:self.total];
  }
  long long at = r.off + r.got;  // where these bytes are in the file
  r.got += n;
  self.answered += n;
  [self stood];
  if (n > 0) {
    self.nanswers++;
    if (self.nanswers <= 4 || self.answered >= self.logNext) {
      vlog(@"view %d: read at %lld: %lld of %lld bytes%s (%.0f in all, of %lld)", self.vid, r.off, r.got, r.len,
           more ? "" : ", its last", self.answered, self.total);
      while (self.logNext <= self.answered) self.logNext += kMaxRead;
    }
  }
  if (l.hasData && self.fileCache && !r.cacheBroken) {
    if (n > 0) {
      if ([self.fileCache writeAt:at bytes:bytes length:n]) {
        BOOL eof = !more && self.total >= 0 && r.off + r.got >= self.total;
        [self.fileCache markCompleteFrom:r.off to:r.off + r.got isEOF:eof];
      } else {
        r.cacheBroken = YES;
      }
    } else if (!more && r.got > 0 && self.total >= 0 && r.off + r.got >= self.total) {
      [self.fileCache markCompleteFrom:r.off to:r.off + r.got isEOF:YES];
    }
  }
  if (l.gone) return;
  if (!l.hasData) {
    if (more) return;
    if (self.total < 0) {
      vlog(@"view %d: the file's size not told", self.vid);
      [self end:l error:YES];
      return;
    }
    [self advance:l];
    return;
  }
  long long end = l.end >= 0 ? l.end : LLONG_MAX;
  if (self.total >= 0 && end > self.total) end = self.total;
  long long skip = l.next - at;  // given on from where the load is: l.next
  long long give = skip >= 0 && skip < n ? MIN(n - skip, end - l.next) : 0;
  if (give > 0) {
    NSData *d = [NSData dataWithBytes:bytes + skip length:(NSUInteger)give];
    l.next += give;
    BOOL info = l.wantsInfo && !l.infoSent && self.total >= 0;
    if (info) l.infoSent = YES;
    NSString *uti = self.uti;
    long long tot = self.total;
    dispatch_async(self.lq, ^{
      if (l.cancelled) return;
      if (info) fill_info(l.req, uti, tot);
      [l.req.dataRequest respondWithData:d];
    });
  }
  if (more) return;
  if (r.got == 0) {  // the file's end: none before it (else the load fails, not asked again forever)
    if (self.total < 0) {
      self.total = l.next;
      [self.fileCache setTotal:self.total];
    }
    if (self.total > l.next) {
      vlog(@"view %d: no bytes at %lld, before the end (%lld)", self.vid, l.next, self.total);
      [self end:l error:YES];
      return;
    }
  } else if (r.off < l.next && r.off + r.got <= l.next) {
    l.unalignedRetry = YES;
  }
  [self advance:l];
}

// ---- a player's state ----

- (void)observeValueForKeyPath:(NSString *)path
                      ofObject:(id)o
                        change:(NSDictionary *)change
                       context:(void *)ctx {
  // (a browser's web view: where it is, its title, its history, whether it loads, fullscreenState changed)
  if (ctx == kBrowserAudio) {
#if TARGET_OS_OSX
    if (self.kind == 5 && !self.closed) {
      BOOL playing = wk_is_playing_audio(self.web);
      if (playing != self.audioPlaying) {
        self.audioPlaying = playing;
        [self say:@{@"audio_playing" : @(playing)}];
      }
    }
#endif
    return;
  }
  if (ctx == kBrowserFocus) {
#if TARGET_OS_OSX
    if (self.kind == 5 && !self.closed) {
      NSWindow *w = self.box.window;
      BOOL isDesc = w && [w.firstResponder isKindOfClass:NSView.class] &&
                    [(NSView *)w.firstResponder isDescendantOf:self.web];
      if (!isDesc && self.pendingFocus) self.pendingFocus = NO;
      [self syncBrowserFocus];
    }
#endif
    return;
  }
  if (ctx == kBrowser) {
    if (self.kind == 5 && !self.closed) {
      if ([path isEqualToString:@"fullscreenState"]) {
        if (@available(macOS 13.0, iOS 16.0, *)) {
          WKFullscreenState st = self.web.fullscreenState;
          if (st == WKFullscreenStateEnteringFullscreen || st == WKFullscreenStateInFullscreen) {
            if (!self.browserFullscreen) {
              self.browserFullscreen = YES;
              [self say:@{@"fullscreen" : @YES}];
            }
          } else if (st == WKFullscreenStateNotInFullscreen) {
            if (self.browserFullscreen) {
              self.browserFullscreen = NO;
              [self restoreFromFullscreen];
              [self say:@{@"fullscreen" : @NO}];
            }
          }
        }
        return;
      }
      // (`URL` changed says nothing of a commit: it is a navigation's as it is asked for, before it is told started.
      // The document's own is read as the app asks: settleAddress)
    }
    mb_host_request_frame();
    return;
  }
  if (ctx != kStatus && ctx != kReady) {
    [super observeValueForKeyPath:path ofObject:o change:change context:ctx];
    return;
  }
  dispatch_async(dispatch_get_main_queue(), ^{
    if (self.closed || self.webVideo || !self.observing) return;
    [self logState];
    // (it may have played to its end; not at each loaded range)
    if ([path isEqualToString:@"timeControlStatus"] || [path isEqualToString:@"status"]) media_session_sync(nil);
    if (self.decidingCodec) {
      [self stood];
      mb_host_request_frame();
      return;
    }
    // a seek asked before it was ready (where it was left, opened again): taken up now
    if (self.chasing && !self.seeking && self.item.status == AVPlayerItemStatusReadyToPlay) {
      self.chasing = NO;
      [self seekTo:self.chaseMs near:self.chaseNear];
    }
    // a player is ready for the app once its first frame can be shown (a video), or once it can play at all with
    // no picture to show (a sound: its presentation size 0 × 0); or it failed
    BOOL can = self.item.status == AVPlayerItemStatusReadyToPlay;
    CGSize ps = self.item.presentationSize;
    if (self.playerLayer.readyForDisplay || (can && ps.width == 0 && ps.height == 0)) [self tell:1];
    else if (self.failed) [self tell:-1];
    [self playWhatCame];
    [self stood];
    mb_host_request_frame();
  });
}

- (void)logState {
  if (self.item.status == AVPlayerItemStatusReadyToPlay && !self.readyLogged) {
    self.readyLogged = YES;
    CGSize s = self.item.presentationSize;
    vlog(@"view %d: ready, %.0f ms, %.0fx%.0f", self.vid, [self durationMs], s.width, s.height);
  }
  if (self.item.status == AVPlayerItemStatusFailed && !self.failed) {
    self.playerFailure = player_failure(self.item.error);
    self.failed = YES;
    media_session_failed(self);
    // (its domain and code alone: the system's words may name the file or the address)
    vlog(@"view %d: failed: %@ %ld", self.vid, self.item.error.domain, (long)self.item.error.code);
  }
  if (self.playerLayer.readyForDisplay && !self.frameLogged) {
    self.frameLogged = YES;
    vlog(@"view %d: first frame shown", self.vid);
  }
}

- (double)durationMs {
  CMTime d = self.item.duration;
  if (!CMTIME_IS_NUMERIC(d)) return -1;
  return CMTimeGetSeconds(d) * 1000.0;
}

- (void)stopObserving {
  if (!self.observing) return;
  self.observing = NO;
  [self.item removeObserver:self forKeyPath:@"status" context:kStatus];
  [self.item removeObserver:self forKeyPath:@"loadedTimeRanges" context:kStatus];
  [self.playerLayer removeObserver:self forKeyPath:@"readyForDisplay" context:kReady];
  [self.player removeObserver:self forKeyPath:@"timeControlStatus" context:kStatus];
  if (self.ticks) [self.player removeTimeObserver:self.ticks];
  self.ticks = nil;
}

// Captures the currently displayed frame: returns a retained CGImageRef when a scrub frame is showing,
// otherwise populates `*outPixelBuffer` with a retained CVPixelBufferRef (updating `self.lastFrame`).
- (CGImageRef)copyShownImage:(CVPixelBufferRef *)outPixelBuffer {
  if (outPixelBuffer) *outPixelBuffer = NULL;
  // (a frame kept for a finger on its timeline over the player's: that one)
  if ((self.scrubServed || self.scrubLanding) && self.scrubPicture) return CGImageRetain(self.scrubPicture);
  CMTime t = self.item.currentTime;
  CVPixelBufferRef fresh = [self.output copyPixelBufferForItemTime:t itemTimeForDisplay:NULL];
  if (fresh) {
    if (self.lastFrame) CVPixelBufferRelease(self.lastFrame);
    self.lastFrame = fresh;
  }
  if (self.lastFrame && outPixelBuffer) *outPixelBuffer = CVPixelBufferRetain(self.lastFrame);
  return NULL;
}

// The frame showing now, for snapshots (the last one copied when no new one came), in sRGB; retained, or NULL.
- (CGImageRef)copyFrame {
  CVPixelBufferRef pb = NULL;
  CGImageRef img = [self copyShownImage:&pb];
  if (img) return img;
  if (!pb) return NULL;
  img = mb_apple_frame_picture(NULL, pb, 0);
  CVPixelBufferRelease(pb);
  return img;
}

// ---- a page's ----

- (void)webView:(WKWebView *)wv
    decidePolicyForNavigationAction:(WKNavigationAction *)a
                    decisionHandler:(void (^)(WKNavigationActionPolicy))decide {
  if (self.kind == 5 && (a.targetFrame == nil || a.targetFrame.isMainFrame)) {
    [self settleAddress];
    // (the load the app asked for, if this is it: not let go anywhere, WebKit tells its delegate nothing more of it)
    if (self.loadAsked && [a.request.URL isEqual:self.web.URL]) {
      void (^answer)(WKNavigationActionPolicy) = decide;
      decide = ^(WKNavigationActionPolicy p) {
        if (p != WKNavigationActionPolicyAllow) self.loadAsked = NO;
        answer(p);
      };
    }
  }
#if TARGET_OS_OSX
  if (@available(macOS 11.3, *)) {
    if (self.downloads && a.shouldPerformDownload && mb_dl_scheme(a.request.URL.absoluteString.UTF8String)) {
      decide(WKNavigationActionPolicyDownload);
      return;
    }
  }
#endif
  if (self.kind == 5 && [self refusesDownload:a]) {
    decide(WKNavigationActionPolicyCancel);
    return;
  }
  if (self.kind == 5) {
    // a browser: its page goes only to http(s) addresses (and about:blank); file:, javascript:, data: and blob: stopped;
    // any other scheme (mailto:, tel:, an app's) said to the app as a link left by, not followed, as is an http(s) one
    // into one of its zones (leave_zones: a link, a script, a redirect alike). Its frames' loads are their page's own
    // business, but none of the device's files.
    BOOL main = a.targetFrame == nil || a.targetFrame.isMainFrame;
    NSString *rule = [self browserRule:a.request.URL];
    BOOL ok = [rule isEqualToString:@"go"] || (!main && ![rule isEqualToString:@"file"]);
    if (main && [rule isEqualToString:@"leave"]) [self leave:a.request.URL gesture:[self gestureOf:a]];
    if (!ok) vlog(@"view %d: browser navigation to %@ %@", self.vid, a.request.URL.scheme, main ? rule : @"stopped");
    decide(ok ? WKNavigationActionPolicyAllow : WKNavigationActionPolicyCancel);
    return;
  }
  BOOL main = a.targetFrame == nil || a.targetFrame.isMainFrame;
  if (self.kind == 3) {
    // a site: its own scheme, and any frame in it; a link elsewhere (a new window's too: no target frame) is said to
    // the app, not followed (mb_url_leave_ok: never about:, data:, blob:, javascript:, file: nor one of its own)
    NSString *sc = a.request.URL.scheme.lowercaseString;
    if (self.unbridged) {
      // an unbridged site (an untrusted offline preview): any frame of it only its own scheme, about:blank,
      // about:srcdoc and blob: (mb_site_unbridged_local_url); anything else stopped, a frame's silently (a script, a
      // refresh, a nested frame would otherwise reach the network), its main frame's said to the app (leftBy:)
      const char *us = a.request.URL.absoluteString.UTF8String;
      BOOL ok = [sc isEqualToString:kSiteScheme.lowercaseString] || mb_site_unbridged_local_url(us);
      if (!ok) {
        char said[320];
        vlog(@"view %d: unbridged site %@ navigation to %s cancelled", self.vid, main ? @"main frame" : @"frame",
             mb_url_said(us, said, sizeof said));
        if (main) [self leftBy:a];
      }
      decide(ok ? WKNavigationActionPolicyAllow : WKNavigationActionPolicyCancel);
      return;
    }
    BOOL mine = [sc isEqualToString:kSiteScheme.lowercaseString] || [sc isEqualToString:@"about"];
    if (!mine && main) [self leftBy:a];
    decide(mine || !main ? WKNavigationActionPolicyAllow : WKNavigationActionPolicyCancel);
    return;
  }
  // only the page given (about:blank, and its frames' about:srcdoc): no link followed, nothing else loaded; one its
  // main frame would go to (a new window's too: no target frame) said to the app (leave), its frames' not
  BOOL ok = [a.request.URL.scheme.lowercaseString isEqualToString:@"about"];
  if (!ok) {
    // (its scheme and host alone: a link in the page may carry a code or a token)
    char said[320];
    vlog(@"view %d: navigation to %s cancelled", self.vid,
         mb_url_said(a.request.URL.absoluteString.UTF8String, said, sizeof said));
    if (main && self.kind == 2) [self leftBy:a];
  }
  decide(ok ? WKNavigationActionPolicyAllow : WKNavigationActionPolicyCancel);
}

// A page's or a site's main frame not let go to `a`'s address: said to the app (leave) with whether a person's
// gesture set it off (gestureOf: never, as a browser's), where mb_url_leave_ok lets it be told (a site's own scheme's
// never); its address not logged.
- (void)leftBy:(WKNavigationAction *)a {
  NSString *u = a.request.URL.absoluteString;
  NSString *own = self.kind == 3 ? [kSiteScheme stringByAppendingString:@":"] : nil;
  if (!u || !mb_url_leave_ok(u.UTF8String, own.UTF8String)) return;
  BOOL gesture = [self gestureOf:a];
  [self say:@{@"leave" : u, @"gesture" : @(gesture)}];
  vlog(@"view %d: %@ left by a link to %@", self.vid, self.kind == 3 ? @"site" : @"page", a.request.URL.scheme ?: @"none");
}

// ---- a browser's downloads: cancel by default ----

// Whether the navigation `a` is a download (a link with `download`, macOS 11.3 / iOS 14.5's shouldPerformDownload):
// then cancelled, never followed nor written, and told to the app where it asked.
- (BOOL)refusesDownload:(WKNavigationAction *)a {
  if (@available(macOS 11.3, iOS 14.5, *)) {
    if (!a.shouldPerformDownload) return NO;
    [self tellDownload:a.request.URL name:nil];
    return YES;
  }
  return NO;
}

// A response its view would not show as a page (a type it cannot show, or one sent as an attachment): a browser's
// cancelled unless the app opted into download requests; the other kinds' as WebKit has it by default (one
// it cannot show cancelled).
- (void)webView:(WKWebView *)wv
    decidePolicyForNavigationResponse:(WKNavigationResponse *)r
                      decisionHandler:(void (^)(WKNavigationResponsePolicy))decide {
  if (self.kind != 5) {
    decide(r.canShowMIMEType ? WKNavigationResponsePolicyAllow : WKNavigationResponsePolicyCancel);
    return;
  }
  BOOL attachment = NO;
  if ([r.response isKindOfClass:NSHTTPURLResponse.class]) {
    NSString *cd = [(NSHTTPURLResponse *)r.response valueForHTTPHeaderField:@"Content-Disposition"];
    attachment = mb_download_is_attachment(cd.UTF8String) != 0;
  }
  if (r.canShowMIMEType && !attachment) {
    decide(WKNavigationResponsePolicyAllow);
    return;
  }
  // (a 204 with no attachment: no content at all, nothing a person would download: cancelled, never told, as Linux's)
  if (!attachment && [r.response isKindOfClass:NSHTTPURLResponse.class] &&
      ((NSHTTPURLResponse *)r.response).statusCode == 204) {
    vlog(@"view %d: an empty answer (204) cancelled", self.vid);
    decide(WKNavigationResponsePolicyCancel);
    return;
  }
#if TARGET_OS_OSX
  if (@available(macOS 11.3, *)) {
    if (self.downloads && mb_dl_scheme(r.response.URL.absoluteString.UTF8String)) {
      decide(WKNavigationResponsePolicyDownload);
      return;
    }
  }
#endif
  [self tellDownload:r.response.URL name:r.response.suggestedFilename];
  decide(WKNavigationResponsePolicyCancel);
}

- (void)webView:(WKWebView *)wv
    navigationAction:(WKNavigationAction *)a
    didBecomeDownload:(WKDownload *)d API_AVAILABLE(macos(11.3), ios(14.5)) {
#if TARGET_OS_OSX
  if (mb_start_download(self, d)) return;
#endif
  refuse_download(self, d);
}

- (void)webView:(WKWebView *)wv
    navigationResponse:(WKNavigationResponse *)r
     didBecomeDownload:(WKDownload *)d API_AVAILABLE(macos(11.3), ios(14.5)) {
#if TARGET_OS_OSX
  if (mb_start_download(self, d)) return;
#endif
  refuse_download(self, d);
}

// A download its page set off, cancelled: told to the app where it asked, an http(s) address alone
// (mb_download_url_ok), with the name its server suggests (`name`, nil: its address's) made safe to show
// (mb_download_name_clean); its address never logged (a query may carry a token).
- (void)tellDownload:(NSURL *)u name:(NSString *)name {
  NSString *s = u.absoluteString;
  const char *cs = s.UTF8String;
  BOOL ok = self.kind == 5 && !self.closed && self.downloadTold && cs && mb_download_url_ok(cs);
  vlog(@"view %d: browser download of %@ cancelled%@", self.vid, u.scheme ?: @"none", ok ? @", told" : @"");
  if (!ok) return;
  char clean[MB_DOWNLOAD_NAME_MAX + 1];
  const char *raw = name.UTF8String;
  if (!raw || !*raw || !mb_download_name_clean(raw, clean, sizeof clean))
    mb_download_name_from_url(cs, clean, sizeof clean);
  [self say:@{@"download" : s, @"name" : @(clean) ?: @""}];
}

// nil dismisses, an empty string accepts even an empty prompt.
- (void)askDialog:(NSString *)kind message:(NSString *)message initial:(NSString *)initial
            frame:(WKFrameInfo *)frame finish:(void (^)(NSString *))finish {
  NSString *url = frame.request.URL.absoluteString ?: @"";
  if (self.kind != 5 || self.closed || !self.dialogAsk || self.dialogs.count >= 64 ||
      self.dialogSeq == INT32_MAX || url.length > 16384 || message.length > 16384 || initial.length > 16384 ||
      !url.UTF8String || !message.UTF8String || (initial && !initial.UTF8String)) {
    finish(nil);
    return;
  }
  if (!self.dialogs) self.dialogs = [NSMutableDictionary new];
  NSNumber *ask = @(++self.dialogSeq);
  self.dialogs[ask] = finish;
  [self say:@{@"dialog_ask": ask, @"kind": kind, @"url": url, @"message": message,
              @"default": initial ?: @"", @"main_frame": @(frame.isMainFrame)}];
}

- (void)webView:(WKWebView *)wv runJavaScriptAlertPanelWithMessage:(NSString *)message
    initiatedByFrame:(WKFrameInfo *)frame completionHandler:(void (^)(void))done {
  [self askDialog:@"alert" message:message initial:nil frame:frame finish:^(NSString *value) { done(); }];
}

- (void)webView:(WKWebView *)wv runJavaScriptConfirmPanelWithMessage:(NSString *)message
    initiatedByFrame:(WKFrameInfo *)frame completionHandler:(void (^)(BOOL))done {
  [self askDialog:@"confirm" message:message initial:nil frame:frame finish:^(NSString *value) { done(value != nil); }];
}

- (void)webView:(WKWebView *)wv runJavaScriptTextInputPanelWithPrompt:(NSString *)message defaultText:(NSString *)initial
    initiatedByFrame:(WKFrameInfo *)frame completionHandler:(void (^)(NSString *))done {
  [self askDialog:@"prompt" message:message initial:initial frame:frame finish:done];
}

- (void)dismissDialogs:(BOOL)notify {
  if (!self.dialogs.count) return;
  NSArray<void (^)(NSString *)> *pending = self.dialogs.allValues;
  [self.dialogs removeAllObjects];
  // A completion can synchronously ask again. Withdraw the old batch first.
  if (notify && !self.closed) [self say:@{@"dialog_gone": @0}];
  for (void (^finish)(NSString *) in pending) finish(nil);
}

// Site camera/microphone permission request (a browser's, kind 5, or a site's, kind 3): fail-closed deny unless the
// app opted into `media_ask`, the requesting frame's effective securityOrigin is a valid http(s) origin (a browser's)
// or the site's own (its scheme's host `svc`, a site's), and pending asks are under the per-view cap. Every decisionHandler is guaranteed to be called once (via `view_tell 10`, navigation commit, process exit, or
// view close).
- (void)webView:(WKWebView *)wv
    requestMediaCapturePermissionForOrigin:(WKSecurityOrigin *)origin
                          initiatedByFrame:(WKFrameInfo *)frame
                                      type:(WKMediaCaptureType)type
                           decisionHandler:(void (^)(WKPermissionDecision decision))decisionHandler
    API_AVAILABLE(macos(12.0), ios(15.0)) {
  (void)wv;
  (void)origin;  // topLevelOrigin; attribute to the requesting frame's effective securityOrigin instead
  WKSecurityOrigin *reqOrigin = frame ? frame.securityOrigin : nil;
  if ((self.kind != 5 && self.kind != 3) || self.closed || !self.mediaAsk || !frame || !reqOrigin) {
    decisionHandler(WKPermissionDecisionDeny);
    return;
  }
  NSString *scheme = reqOrigin.protocol.lowercaseString;
  NSString *host = reqOrigin.host.lowercaseString;
  NSString *url = nil;
  if (self.kind == 3) {
    // (a site's: its own scheme's own host alone, told as `site://svc`, never the platform's scheme; any other
    // origin, a frame of another site in it included, denied)
    if (![scheme isEqualToString:kSiteScheme.lowercaseString] || ![host isEqualToString:@"svc"] || reqOrigin.port != 0) {
      decisionHandler(WKPermissionDecisionDeny);
      return;
    }
    url = @"site://svc";
  } else {
    if (!([scheme isEqualToString:@"http"] || [scheme isEqualToString:@"https"]) || !host.length) {
      decisionHandler(WKPermissionDecisionDeny);
      return;
    }
    NSString *fmtHost = ([host containsString:@":"] && ![host hasPrefix:@"["]) ? [NSString stringWithFormat:@"[%@]", host] : host;
    NSInteger port = reqOrigin.port;
    BOOL defaultPort = port <= 0 || ([scheme isEqualToString:@"http"] && port == 80) || ([scheme isEqualToString:@"https"] && port == 443);
    url = defaultPort ? [NSString stringWithFormat:@"%@://%@", scheme, fmtHost]
                      : [NSString stringWithFormat:@"%@://%@:%ld", scheme, fmtHost, (long)port];
    const char *cs = url.UTF8String;
    if (!cs || !mb_download_url_ok(cs)) {
      decisionHandler(WKPermissionDecisionDeny);
      return;
    }
  }
  NSArray<NSString *> *kinds = nil;
  switch (type) {
    case WKMediaCaptureTypeMicrophone: kinds = @[ @"audio" ]; break;
    case WKMediaCaptureTypeCamera: kinds = @[ @"video" ]; break;
    case WKMediaCaptureTypeCameraAndMicrophone: kinds = @[ @"audio", @"video" ]; break;
    default:
      decisionHandler(WKPermissionDecisionDeny);
      return;
  }
  if (!self.mediaAsks) self.mediaAsks = [NSMutableDictionary new];
  if (self.mediaAsks.count >= 64 || self.mediaAskSeq >= INT32_MAX) {
    decisionHandler(WKPermissionDecisionDeny);
    return;
  }
  int32_t ask = ++self.mediaAskSeq;
  void (^cb)(BOOL) = [^(BOOL grant) {
    decisionHandler(grant ? WKPermissionDecisionGrant : WKPermissionDecisionDeny);
  } copy];
  self.mediaAsks[@(ask)] = cb;
  [self say:@{
    @"media_ask" : @(ask),
    @"url" : url,
    @"main_frame" : @(frame.isMainFrame),
    @"kinds" : kinds,
  }];
}

// A new window its page asks for (target="_blank", window.open): none made; a browser's goes there in this view, as a
// link followed (its address through the same rule: decidePolicyForNavigationAction); a page's and a site's below.
- (WKWebView *)webView:(WKWebView *)wv
    createWebViewWithConfiguration:(WKWebViewConfiguration *)c
               forNavigationAction:(WKNavigationAction *)a
                    windowFeatures:(WKWindowFeatures *)f {
  if (self.kind == 5 && !self.closed && a.request.URL) {
    NSString *rule = [self browserRule:a.request.URL];
    NSString *method = a.request.HTTPMethod.uppercaseString ?: @"GET";
    BOOL bodyless = !a.request.HTTPBody && !a.request.HTTPBodyStream;
    if ([rule isEqualToString:@"go"] && ![method isEqualToString:@"GET"] && bodyless) {
      [self setBrowserError:@"a form sent to a new window was not followed (its data would have been lost)" kind:1];
      vlog(@"view %d: browser new window %@ not followed", self.vid, method);
      mb_host_request_frame();
    } else if ([rule isEqualToString:@"go"] && self.openTab && [method isEqualToString:@"GET"]) {
      // (the app asked to be told of new windows: an http(s) address alone, told as a tab to open; about:blank and
      // the rest never: a tab the app opens goes only to an address it may load)
      NSString *sc = a.request.URL.scheme.lowercaseString;
      if (([sc isEqualToString:@"http"] || [sc isEqualToString:@"https"]) && a.request.URL.absoluteString) {
        BOOL gesture = [self gestureOf:a];
        [self say:@{@"open_tab" : a.request.URL.absoluteString, @"gesture" : @(gesture)}];
        vlog(@"view %d: browser new window told as a tab (%@)%@", self.vid, sc, gesture ? @" (gesture)" : @"");
      } else {
        vlog(@"view %d: browser new window to %@ not told", self.vid, sc ?: @"none");
      }
    } else if ([rule isEqualToString:@"go"]) {
      // (the request as asked: its method and its body, a form's sent as it was)
      [self asksLoad];
      [wv loadRequest:a.request];
    } else if ([rule isEqualToString:@"leave"]) {
      [self leave:a.request.URL gesture:[self gestureOf:a]];
    }
  } else if ((self.kind == 2 || self.kind == 3) && !self.closed && a.request.URL) {
    // a page's or a site's: none made. A link's (target="_blank") WebKit asks its main frame's policy of first (no
    // target frame), which lets go of no address elsewhere, said there; a script's window.open it hands here alone,
    // said here (leftBy: never one of its own). A site's own GET goes there in this view, as a link of its followed (as Android's WebView, with no
    // window of another, Windows' and Linux's do); its own form sent to a new window not followed (its data would be
    // lost); about: nothing.
    NSString *sc = a.request.URL.scheme.lowercaseString;
    NSString *method = a.request.HTTPMethod.uppercaseString ?: @"GET";
    if (self.kind == 3 && [sc isEqualToString:kSiteScheme.lowercaseString]) {
      if ([method isEqualToString:@"GET"]) [wv loadRequest:a.request];
      else vlog(@"view %d: site new window %@ not followed", self.vid, method);
    } else if (![sc isEqualToString:@"about"]) {
      [self leftBy:a];
    }
  }
  return nil;
}

// What a browser's main frame does going to `u`: mb_browser_rule's, but "leave" for an http(s) address in one of its
// zones (leave_zones), which is not loaded here.
- (NSString *)browserRule:(NSURL *)u {
  NSString *rule = mb_browser_rule(u);
  if (self.zones.count && [rule isEqualToString:@"go"] && u.absoluteString) {
    NSUInteger n = self.zones.count;
    const char **zs = calloc(n, sizeof *zs);
    if (!zs) return @"stop";  // (fail-closed: not followed where its zones cannot be looked at)
    for (NSUInteger i = 0; i < n; i++) zs[i] = self.zones[i].UTF8String ?: "";
    BOOL in = mb_url_in_zones(u.absoluteString.UTF8String, zs, n) != 0;
    free(zs);
    if (in) return @"leave";
  }
  return rule;
}

// Whether a person's gesture set off the navigation `a`: never said (NO). WKWebView's public API gives no word of a
// person's input: its navigation types (a link activated, a form sent) are a script's a.click() and form.submit() as
// much as a person's, so none is guessed (fail-closed). Windows (WebView2's IsUserInitiated) and Android
// (WebResourceRequest.hasGesture) say a person's gesture; Apple and Linux say none.
- (BOOL)gestureOf:(WKNavigationAction *)a {
  (void)a;
  return NO;
}

// A link of a browser's left by (not followed): said to the app with whether a person's gesture set it off; its
// address not logged (the open web's: a query may carry a token).
- (void)leave:(NSURL *)u gesture:(BOOL)gesture {
  [self say:@{@"leave" : u.absoluteString ?: @"", @"gesture" : @(gesture)}];
  vlog(@"view %d: browser left by a link to %@%@", self.vid, u.scheme ?: @"none", gesture ? @" (gesture)" : @"");
}

- (void)denyPendingMediaNotify:(BOOL)notify {
  if (!self.mediaAsks.count) return;
  NSArray<void (^)(BOOL)> *pending = [self.mediaAsks.allValues copy];
  [self.mediaAsks removeAllObjects];
  for (void (^cb)(BOOL) in pending) cb(NO);
  if (notify && !self.closed) [self say:@{@"media_gone" : @(0)}];
}

- (void)setBrowserError:(NSString *)msg kind:(NSInteger)kind {
  NSString *m = msg ?: @"";
  self.pageError = m;
  self.pageErrorKind = m.length ? kind : 0;
}

// The address of the document a browser shows: the one place it is taken (`page_at`), whenever the app reads the state,
// a document commits or its process ends. `web.URL` alone is no such thing: it is the address asked for from the moment
// a load is asked for or starts, and the document's again once that load has failed, was stopped or was refused.
// macOS: WebKit's own committed address (`_committedURL`, guarded as `_setPageMuted:` is), exact at any moment.
// Elsewhere, from public state: `web.URL` is the document's where nothing loads (however the last load ended), and
// while the document itself still loads (from its commit till another navigation is asked for or starts). An address
// the old document gives itself while another load is under way is then seen once that load has ended.
// (none said, a process gone: the last one kept)
- (void)settleAddress {
  if (self.kind != 5 || self.closed || !self.web) return;
  NSURL *u = nil;
  SEL committed = wk_committed_url_sel();
  if (committed) {
    u = ((NSURL * (*)(id, SEL)) objc_msgSend)(self.web, committed);
  } else if (!self.web.isLoading || (self.documentOwnsURL && !self.loadAsked)) {
    u = self.web.URL;
  }
  NSString *s = u.absoluteString;
  if (s.length) self.committedURL = s;
}

// The app is about to have the web view load, reload or walk its history: `web.URL` is that load's from here on.
- (void)asksLoad {
  if (self.kind != 5) return;
  [self settleAddress];
  self.loadAsked = YES;
}

- (BOOL)browserIsVisibleNow {
  return !self.closed && self.shown && self.placed && win_visible(self.wid);
}

#if TARGET_OS_OSX
- (void)unwatchFocusWindow {
  if (self.watchedWindow) {
    [self.watchedWindow removeObserver:self forKeyPath:@"firstResponder" context:kBrowserFocus];
    self.watchedWindow = nil;
  }
  NSNotificationCenter *nc = NSNotificationCenter.defaultCenter;
  if (self.winKeyObs) {
    [nc removeObserver:self.winKeyObs];
    self.winKeyObs = nil;
  }
  if (self.winResignObs) {
    [nc removeObserver:self.winResignObs];
    self.winResignObs = nil;
  }
}

- (void)syncBrowserFocus {
  if (self.kind != 5 || self.closed) return;
  NSWindow *w = self.box.window;
  BOOL isVis = [self browserIsVisibleNow];
  BOOL isDesc = w && self.web && [w.firstResponder isKindOfClass:NSView.class] &&
                [(NSView *)w.firstResponder isDescendantOf:self.web];
  if (self.pendingFocus && !isVis) self.pendingFocus = NO;
  BOOL nowFocused = isVis && w && w.isKeyWindow && isDesc;
  if (nowFocused != self.browserFocused) {
    self.browserFocused = nowFocused;
    [self say:@{@"focus" : @(nowFocused)}];
  }
}

- (void)syncFocusWindow {
  if (self.kind != 5 || self.closed) {
    [self unwatchFocusWindow];
    return;
  }
  NSWindow *w = self.box.window;
  if (w != self.watchedWindow) {
    [self unwatchFocusWindow];
    if (w) {
      self.watchedWindow = w;
      [w addObserver:self forKeyPath:@"firstResponder" options:0 context:kBrowserFocus];
      NSNotificationCenter *nc = NSNotificationCenter.defaultCenter;
      __weak MBNative *me = self;
      self.winKeyObs = [nc addObserverForName:NSWindowDidBecomeKeyNotification
                                       object:w
                                        queue:nil
                                   usingBlock:^(NSNotification *n) {
                                     (void)n;
                                     [me syncBrowserFocus];
                                   }];
      self.winResignObs = [nc addObserverForName:NSWindowDidResignKeyNotification
                                          object:w
                                           queue:nil
                                      usingBlock:^(NSNotification *n) {
                                        (void)n;
                                        [me syncBrowserFocus];
                                      }];
    }
  }
  if (self.pendingFocus && w && self.web && [self browserIsVisibleNow]) {
    self.pendingFocus = NO;
    [w makeFirstResponder:self.web];
  }
  [self syncBrowserFocus];
}
#endif

// Back from WebKit's fullscreen window: put in its own window's root as last placed, whichever window draws or takes
// input now (no frame of its window's is under way); one whose window closed meanwhile (`wid` -1) goes in none, out of
// sight till the app places it again.
- (void)restoreFromFullscreen {
  self.fullscreenNeedsRestore = NO;
  PView *root = self.wid >= 0 && self.wid < MB_WINS ? views_roots[self.wid] : nil;
  BOOL seen = self.shown && root;
  [CATransaction begin];
  [CATransaction setDisableActions:YES];
#if TARGET_OS_OSX
  BOOL attach = seen;
#else
  BOOL attach = root != nil;
#endif
  if (!attach) [self.box removeFromSuperview];
  else if (self.box.superview != root) stack_in(self, root);
  self.box.hidden = !seen;
  mark_views_moved(self.wid);
  self.box.frame = CGRectMake(self.cx0, self.cy0, fmax(0, self.cx1 - self.cx0), fmax(0, self.cy1 - self.cy0));
  self.content.frame = CGRectMake(self.x - self.cx0, self.y - self.cy0, fmax(0, self.w), fmax(0, self.h));
  if (self.bg) self.bg.frame = self.content.frame;
  if (self.r0 != 0 || self.r1 != 0 || self.r2 != 0 || self.r3 != 0) {
#if TARGET_OS_OSX
    self.content.wantsLayer = YES;
#endif
    round_layer(self.content, self.r0, self.r1, self.r2, self.r3);
    if (self.bg) round_layer(self.bg, self.r0, self.r1, self.r2, self.r3);
  } else {
    round_layer(self.content, 0, 0, 0, 0);
    if (self.bg) round_layer(self.bg, 0, 0, 0, 0);
  }
  [CATransaction commit];
  sync_page_media(self);
#if TARGET_OS_OSX
  [self syncFocusWindow];
#endif
}

// A browser's page's process ended (a crash, the system took its memory): said, not a blank page.
- (void)webViewWebContentProcessDidTerminate:(WKWebView *)wv {
  if (self.kind == 3 && !self.closed) [self denyPendingMediaNotify:YES];
  if (self.kind != 5 || self.closed) return;
  // (before WebKit forgets it: the address of the page that is gone, still where the browser is)
  [self settleAddress];
  [self dismissDialogs:YES];
  [self denyPendingMediaNotify:YES];
  if (self.browserFullscreen) {
    self.browserFullscreen = NO;
    [self restoreFromFullscreen];
    [self say:@{@"fullscreen" : @NO}];
  }
#if TARGET_OS_OSX
  if (self.audioPlaying) {
    self.audioPlaying = NO;
    [self say:@{@"audio_playing" : @NO}];
  }
#endif
  self.pageIcon = @"";
  self.iconGen++;
  [self setBrowserError:@"the page's process ended" kind:3];
  vlog(@"view %d: browser page's process ended", self.vid);
  mb_host_request_frame();
}

- (void)say:(NSDictionary *)event {
  NSData *d = [NSJSONSerialization dataWithJSONObject:event options:0 error:nil];
  if (!d) return;
  [self.said addObject:[[NSString alloc] initWithData:d encoding:NSUTF8StringEncoding]];
  // (the page's, not the app's: taken as a frame begins, built where the window is out of sight too, apple.h)
  mb_host_outside_frame();
}

- (void)webView:(WKWebView *)wv didStartProvisionalNavigation:(WKNavigation *)n {
  if (self.kind == 5) {
    self.documentOwnsURL = NO;
    self.loadAsked = NO;
    [self setBrowserError:@"" kind:0];
  }
  mb_host_request_frame();
}

static BOOL browser_addr_ok(NSString *s);

// Read-only favicon <link rel~="icon"> URL lookup for kind-5 browsers, run in WKContentWorld.defaultClientWorld
// (isolated JS realm, host-owned constant query, zero app bridge, validated strictly via browser_addr_ok).
static NSString *const kBrowserIconJS =
    @"(function(){try{var l=document.querySelectorAll('link[rel]'),b='',r=0;"
     "for(var i=0;i<l.length;i++){var t=(l[i].getAttribute('rel')||'').toLowerCase().split(/\\s+/),k=0;"
     "if(t.indexOf('icon')>=0)k=t.indexOf('shortcut')>=0?2:3;"
     "else if(t.indexOf('apple-touch-icon')>=0)k=1;"
     "if(k>r){var h=(l[i].getAttribute('href')||'').trim();"
     "if(h){var u=new URL(h,document.baseURI).href;if(/^https?:\\/\\//i.test(u)){b=u;r=k;}}}}"
     "return b;}catch(e){return '';}})()";

// A new document: scripts wait for it, stale page icon clears, and any pending site media prompt is cancelled.
- (void)webView:(WKWebView *)wv didCommitNavigation:(WKNavigation *)n {
  self.there = NO;
  if (self.kind == 5 && !self.closed) {
    self.documentOwnsURL = YES;
    [self settleAddress];
    self.pageIcon = @"";
    self.iconGen++;
    [self dismissDialogs:YES];
    [self denyPendingMediaNotify:YES];
    mb_host_request_frame();
  } else if (self.kind == 3 && !self.closed) {
    [self denyPendingMediaNotify:YES];
  }
}

- (void)fetchPageIcon {
  if (self.kind != 5 || self.closed || !self.web) return;
  if (@available(macOS 11.0, iOS 14.0, *)) {
    int gen = ++self.iconGen;
    __weak MBNative *me = self;
    [self.web evaluateJavaScript:kBrowserIconJS
                         inFrame:nil
                  inContentWorld:WKContentWorld.defaultClientWorld
               completionHandler:^(id res, NSError *err) {
                 (void)err;
                 MBNative *v = me;
                 if (!v || v.closed || v.iconGen != gen) return;
                 NSString *next = @"";
                 if ([res isKindOfClass:NSString.class]) {
                   NSString *s = (NSString *)res;
                   if (s.length <= 2048 && browser_addr_ok(s)) next = s;
                 }
                 if (![next isEqualToString:(v.pageIcon ?: @"")]) {
                   v.pageIcon = next;
                   mb_host_request_frame();
                 }
               }];
  }
}

- (void)runScripts {
  if (!self.there || !self.web || self.closed || self.unbridged) return;
  for (NSString *js in self.scripts) [self.web evaluateJavaScript:js completionHandler:nil];
  [self.scripts removeAllObjects];
}

// What its page shows now, at its view's size in device pixels, as a PNG (`still`), told as a grab is.
- (void)grabPage {
  int gen = ++self.grabGen;
  self.stillState = 1;
  self.still = nil;
  if (!self.web || self.w <= 0 || self.h <= 0) {
    self.stillState = -1;
    mb_host_outside(MB_OUTSIDE_GRAB, self.vid, -1);
    mb_host_request_frame();
    return;
  }
  __weak MBNative *me = self;
  [self.web takeSnapshotWithConfiguration:nil
                        completionHandler:^(PImage *img, NSError *e) {
                          MBNative *v = me;
                          if (!v || v.closed || v.grabGen != gen) return;
#if TARGET_OS_OSX
                          CGImageRef cg = [img CGImageForProposedRect:NULL context:nil hints:nil];
#else
                          CGImageRef cg = img.CGImage;
#endif
                          NSMutableData *png = [NSMutableData new];
                          CGImageDestinationRef d =
                              cg ? CGImageDestinationCreateWithData((__bridge CFMutableDataRef)png, CFSTR("public.png"), 1, NULL) : NULL;
                          if (d) {
                            CGImageDestinationAddImage(d, cg, NULL);
                            if (!CGImageDestinationFinalize(d)) png = nil;
                            CFRelease(d);
                          }
                          if (d && png.length) {
                            v.still = png;
                            v.stillState = 2;
                            vlog(@"view %d: page grabbed (%lu bytes)", v.vid, (unsigned long)png.length);
                          } else {
                            v.stillState = -1;
                            vlog(@"view %d: page not grabbed: %@", v.vid, e.localizedDescription);
                          }
                          mb_host_outside(MB_OUTSIDE_GRAB, v.vid, v.stillState == 2 ? 1 : -1);
                          mb_host_request_frame();
                        }];
}

static void eval_page_audio(MBNative *v, NSString *mode) {
  if (!v || !v.web || !v.audioTok.length) return;
  NSString *js = [NSString stringWithFormat:@"window.__invarAudio&&window.__invarAudio('%@','%@')", mode, v.audioTok];
  [v.web evaluateJavaScript:js completionHandler:nil];
}

static NSString *new_audio_token(void) {
  uint64_t r[2];
  arc4random_buf(r, sizeof r);
  return [NSString stringWithFormat:@"%016llx%016llx", (unsigned long long)r[0], (unsigned long long)r[1]];
}

- (void)webView:(WKWebView *)wv didFinishNavigation:(WKNavigation *)n {
  self.there = YES;
  if (self.mediaSuspended && !self.closed) {
    eval_page_audio(self, @"suspend");
  }
  [self runScripts];
  if (self.kind == 3 || self.kind == 5) {
    if (self.kind == 5) {
      [self setBrowserError:@"" kind:0];
      [self fetchPageIcon];
    }
    [self refreshSnap];
    mb_host_request_frame();
    if (!self.loaded)
      vlog(@"view %d: %@ page loaded (a path of %lu)", self.vid, self.kind == 5 ? @"browser" : @"site",
           (unsigned long)wv.URL.path.length);
  }
  if (self.kind == 3 || self.kind == 5) [self tell:1];
  if (self.closed || self.loaded) return;
  self.loaded = YES;
  vlog(@"view %d: page loaded", self.vid);
  [self stood];
  // ready for the app once it is drawn (its picture for snapshots is the host's own business: mb_views_snap_all, at a
  // snapshot)
  [self tellDrawn];
  [self refreshSnap];
  mb_host_request_frame();
}

// A page's readiness, once what it loaded is on the screen (WebKit's next presentation update, as Android waits on
// WebView's visual state): told at its load, the app took away what covers it before the page's first frame was there,
// and the empty view showed for a frame or more. At once where it does not show (nothing of it to wait for) or where
// WebKit has no such call (_doAfterNextPresentationUpdate:, WKWebViewPrivate).
- (void)tellDrawn {
  SEL after = NSSelectorFromString(@"_doAfterNextPresentationUpdate:");
  if (!self.placed || !self.shown || self.w <= 0 || self.h <= 0 || ![self.web respondsToSelector:after]) {
    [self tell:1];
    return;
  }
  __weak MBNative *me = self;
  void (^drawn)(void) = ^{
    MBNative *v = me;
    if (!v || v.closed) return;
    [v tell:1];
    mb_host_request_frame();
  };
  ((void (*)(id, SEL, id))objc_msgSend)(self.web, after, drawn);
}

// Its readiness told to the app (apple.h's mb_host_outside: kind 2), as it comes: ready (a page loaded and its picture
// taken, a player's first frame), or failed.
- (void)tell:(int)state {
  if (self.told && state > 0) return;
  self.told = state > 0;
  mb_host_outside(MB_OUTSIDE_VIEW, self.vid, state);
  [self stood];
}

- (void)pageFailed:(NSError *)e {
  // a browser's: said (offline, a certificate refused, a host not found), the view kept for the next; one it went
  // from (a link cancelled, a new one begun, a navigation it stopped) is none
  if (self.kind == 5) {
    if (self.closed || ([e.domain isEqualToString:NSURLErrorDomain] && e.code == NSURLErrorCancelled) ||
        ([e.domain isEqualToString:@"WebKitErrorDomain"] && e.code == 102))
      return;
    self.pageIcon = @"";
    self.iconGen++;
    [self setBrowserError:(e.localizedDescription ?: @"the page could not be loaded") kind:1];
    // (its domain and code on the log: the system's words, the app's to show, may carry the address)
    vlog(@"view %d: browser page failed: %@ %ld", self.vid, e.domain, (long)e.code);
    [self tell:1];
    mb_host_request_frame();
    return;
  }
  if (self.loaded || self.closed) return;
  self.failed = YES;
  [self tell:-1];
  vlog(@"view %d: page failed: %@ %ld", self.vid, e.domain, (long)e.code);
  mb_host_request_frame();
}
- (void)webView:(WKWebView *)wv didFailNavigation:(WKNavigation *)n withError:(NSError *)e {
  [self pageFailed:e];
}
- (void)webView:(WKWebView *)wv didFailProvisionalNavigation:(WKNavigation *)n withError:(NSError *)e {
  [self pageFailed:e];
}

// The page's picture for snapshots (taking one is asynchronous: the latest kept).
- (void)refreshSnap {
  if (!self.loaded || self.w <= 0 || self.h <= 0) return;
  if (!self.shown || !self.box.superview) {
    self.needsSnap = YES;
    return;
  }
  __weak MBNative *me = self;
  self.snapping = YES;
  [self.web takeSnapshotWithConfiguration:nil
                        completionHandler:^(PImage *img, NSError *e) {
                          if (img) me.snap = img;
                          me.snapping = NO;
                          mb_host_request_frame();
                        }];
}

- (CGImageRef)copySnap {
  if (!self.snap) return NULL;
#if TARGET_OS_OSX
  CGImageRef c = [self.snap CGImageForProposedRect:NULL context:nil hints:nil];
#else
  CGImageRef c = self.snap.CGImage;
#endif
  return c ? CGImageRetain(c) : NULL;
}

@end

#import "apple_scrub.h"
#import "apple_webm.h"

#if TARGET_OS_OSX
void mb_host_view_control(int32_t vid, int32_t op, double value);

// Switch an MP4's VP9 track to WebKit without changing the view's id, placement, pending controls, or read contract.
// Old read ids are cancelled first and never reused; late answers cannot be mistaken for the WebKit player's reads.
static void mp4_use_webkit(MBNative *v) {
  v.avDetached = YES;
  [v stopObserving];
  [v.player pause];
  for (MBLoad *load in [v.loads copy]) { [v end:load error:YES]; [v drop:load]; }
  if (!v.lettingGo) v.lettingGo = [NSMutableArray new];
  [v.lettingGo addObjectsFromArray:v.taken.allKeys];
  [v.taken removeAllObjects];
  [v.pending removeAllObjects];
  [v.player replaceCurrentItemWithPlayerItem:nil];
  v.playerLayer.player = nil;
  v.loader.view = nil;
  PView *old = v.content;
  CGRect frame = old.frame;
  CALayer *mask = old.layer.mask;
  old.layer.mask = nil;
  [old removeFromSuperview];
  v.failed = NO; v.playerFailure = 0;
  set_up_web_video(v, @"video/mp4");
  v.webVideo.nextRid = v.nextRid;
  v.webVideo.lettingGo = v.lettingGo;
  v.content.frame = frame;
  if (mask) { v.content.wantsLayer = YES; v.content.layer.mask = mask; }
  [v.box addSubview:v.content];
  mark_views_moved(v.wid);
}

// `track.playable` distinguishes a track the system would silently skip from one it will actually display. VP9 in
// MP4 is handed to WebKit where needed; another unplayable video is reported, rather than played as sound/black.
static void mp4_decided(MBNative *v, BOOL vp9, BOOL unplayable) {
  if (!v || v.closed || !v.decidingCodec) return;
  NSArray<NSArray<NSNumber *> *> *controls = [v.codecControls copy];
  v.codecControls = nil;
  v.decidingCodec = NO;
  if (!v.readFailed && unplayable && vp9) {
    mp4_use_webkit(v);
  } else if (!v.readFailed && unplayable) {
    v.failed = YES; v.playerFailure = -2;
    media_session_failed(v);
    [v.player pause];
    for (MBLoad *load in [v.loads copy]) { [v end:load error:YES]; [v drop:load]; }
  }
  if (v.failed) {
    if (v.stillState == 1) {
      v.grabGen++;
      v.stillState = -1;
      mb_host_outside(MB_OUTSIDE_GRAB, v.vid, -1);
    }
    [v tell:-1];
  } else {
    for (NSArray<NSNumber *> *control in controls) mb_host_view_control(v.vid, control[0].intValue, control[1].doubleValue);
    if (!v.webVideo) {
      CGSize size = v.item.presentationSize;
      if (v.playerLayer.readyForDisplay || (v.item.status == AVPlayerItemStatusReadyToPlay && size.width == 0 && size.height == 0))
        [v tell:1];
    }
  }
  [v stood];
  mb_host_request_frame();
}

static void mp4_choose_decoder(MBNative *v, AVAsset *asset) {
  __weak MBNative *weak = v;
  [asset loadTracksWithMediaType:AVMediaTypeVideo completionHandler:^(NSArray<AVAssetTrack *> *tracks, NSError *error) {
    AVAssetTrack *track = tracks.firstObject;
    if (!track) {
      dispatch_async(dispatch_get_main_queue(), ^{ mp4_decided(weak, NO, NO); });
      return;
    }
    [track loadValuesAsynchronouslyForKeys:@[@"formatDescriptions", @"playable"] completionHandler:^{
      BOOL known = [track statusOfValueForKey:@"formatDescriptions" error:nil] == AVKeyValueStatusLoaded &&
                   [track statusOfValueForKey:@"playable" error:nil] == AVKeyValueStatusLoaded;
      BOOL vp9 = NO;
      if (known) for (id desc in track.formatDescriptions)
        if (CMFormatDescriptionGetMediaSubType((__bridge CMFormatDescriptionRef)desc) == 0x76703039) vp9 = YES; // 'vp09'
      BOOL unplayable = known && !track.playable;
      dispatch_async(dispatch_get_main_queue(), ^{ mp4_decided(weak, vp9, unplayable); });
    }];
  }];
}
#endif

// ---------------------------------------------------------------------------
// The host API the app calls

static NSString *uti_for(NSString *mime, NSString **ext) {
  NSString *m = [[mime componentsSeparatedByString:@";"].firstObject
      stringByTrimmingCharactersInSet:NSCharacterSet.whitespaceCharacterSet].lowercaseString;
  NSDictionary<NSString *, NSArray *> *map = @{
    @"video/mp4" : @[ AVFileTypeMPEG4, @"mp4" ],
    @"video/quicktime" : @[ AVFileTypeQuickTimeMovie, @"mov" ],
    @"video/x-m4v" : @[ AVFileTypeAppleM4V, @"m4v" ],
    @"video/3gpp" : @[ AVFileType3GPP, @"3gp" ],
    @"video/3gpp2" : @[ AVFileType3GPP2, @"3g2" ],
    @"audio/mp4" : @[ AVFileTypeAppleM4A, @"m4a" ],
    @"audio/m4a" : @[ AVFileTypeAppleM4A, @"m4a" ],
    @"audio/x-m4a" : @[ AVFileTypeAppleM4A, @"m4a" ],
    @"audio/mpeg" : @[ AVFileTypeMPEGLayer3, @"mp3" ],
    @"audio/mp3" : @[ AVFileTypeMPEGLayer3, @"mp3" ],
    @"audio/aac" : @[ @"public.aac-audio", @"aac" ],
    @"audio/wav" : @[ AVFileTypeWAVE, @"wav" ],
    @"audio/x-wav" : @[ AVFileTypeWAVE, @"wav" ],
    @"audio/wave" : @[ AVFileTypeWAVE, @"wav" ],
    @"audio/aiff" : @[ AVFileTypeAIFF, @"aiff" ],
    @"audio/x-aiff" : @[ AVFileTypeAIFF, @"aiff" ],
    @"audio/flac" : @[ @"org.xiph.flac", @"flac" ],
  };
  NSArray *e = map[m];
  if (e) {
    *ext = e[1];
    return e[0];
  }
  // Ask the system for other known media types too. Unknown is left unknown: telling AVPlayer it is MP4 makes it
  // parse other formats as MP4 and hides the real reason it cannot play them.
  UTType *type = m.length ? [UTType typeWithMIMEType:m] : nil;
  *ext = type.preferredFilenameExtension ?: @"";
  return type.identifier;
}

static MBNative *open_video(int32_t vid, NSString *mime) {
#if TARGET_OS_OSX
  NSString *type = [[[mime componentsSeparatedByString:@";"].firstObject
      stringByTrimmingCharactersInSet:NSCharacterSet.whitespaceCharacterSet] lowercaseString];
  if ([type isEqualToString:@"video/webm"]) return open_web_video(vid, type);
  if ([type isEqualToString:@"video/ogg"]) {
    MBNative *v = open_web_video(vid, type);
    // Ogg is recognized, but macOS has no decoder for it. Report it after the view is registered.
    __weak MBNative *weak = v;
    dispatch_async(dispatch_get_main_queue(), ^{ [weak.webVideo failWithCode:-2]; });
    return v;
  }
#endif
  MBNative *v = [MBNative new];
#if TARGET_OS_OSX
  v.decidingCodec = [type isEqualToString:@"video/mp4"];
  if (v.decidingCodec) {
    // Register the Mac's optional VP9 decoder before AVFoundation decides whether the track is playable.
    static dispatch_once_t registerVP9;
    dispatch_once(&registerVP9, ^{
      if (@available(macOS 11.0, *)) VTRegisterSupplementalVideoDecoderIfAvailable(kCMVideoCodecType_VP9);
    });
    v.codecControls = [NSMutableArray new];
  }
#endif
  NSString *ext;
  v.uti = uti_for(mime, &ext);
  v.total = -1;
  v.speed = 1;
  v.logNext = kMaxRead;
  v.pending = [NSMutableArray new];
  v.taken = [NSMutableDictionary new];
  v.loads = [NSMutableArray new];
  v.fileCache = [MBFileCache new];
  v.lq = dispatch_queue_create("invar.view.loader", DISPATCH_QUEUE_SERIAL);
  v.loader = [MBLoader new];
  v.loader.view = v;
  NSString *suffix = ext.length ? [@"." stringByAppendingString:ext] : @"";
  NSURL *url = [NSURL URLWithString:[NSString stringWithFormat:@"mbview://%d/file%@", vid, suffix]];
  AVURLAsset *asset = [AVURLAsset URLAssetWithURL:url options:nil];
  [asset.resourceLoader setDelegate:v.loader queue:v.lq];
  v.item = [AVPlayerItem playerItemWithAsset:asset];
  v.output = [[AVPlayerItemVideoOutput alloc]
      initWithPixelBufferAttributes:@{(id)kCVPixelBufferPixelFormatTypeKey : @(kCVPixelFormatType_32BGRA)}];
  [v.item addOutput:v.output];
  v.player = [AVPlayer playerWithPlayerItem:v.item];
  v.player.actionAtItemEnd = AVPlayerActionAtItemEndPause;
  MBPlayerView *pv = [[MBPlayerView alloc] initWithFrame:CGRectZero];
#if TARGET_OS_IOS
  pv.userInteractionEnabled = NO;
#endif
  v.playerLayer = (AVPlayerLayer *)pv.layer;
  v.playerLayer.player = v.player;
  v.playerLayer.videoGravity = AVLayerVideoGravityResize;  // the app gives the picture's own rect
  v.playerLayer.backgroundColor = black_color();
  v.content = pv;
  [v.item addObserver:v forKeyPath:@"status" options:0 context:kStatus];
  [v.item addObserver:v forKeyPath:@"loadedTimeRanges" options:0 context:kStatus];
  [v.playerLayer addObserver:v forKeyPath:@"readyForDisplay" options:0 context:kReady];
  // playing, waiting for what it needs, paused: a frame as that changes (the app draws a playing one's time; one that
  // waits moves on its own no more until this says so)
  [v.player addObserver:v forKeyPath:@"timeControlStatus" options:0 context:kStatus];
  // where it is as it plays, on its own clock (60 a second, and as it jumps): the app told (stood), which shows it
  __weak MBNative *wt = v;
  v.ticks = [v.player addPeriodicTimeObserverForInterval:CMTimeMake(1, 60)
                                                   queue:dispatch_get_main_queue()
                                              usingBlock:^(CMTime t) {
                                                (void)t;
                                                [wt stood];
                                              }];
  v.observing = YES;
#if TARGET_OS_OSX
  if (v.decidingCodec) mp4_choose_decoder(v, asset);
#endif
  vlog(@"view %d: open video (%@, %@)", vid, mime, v.uti);
  return v;
}

// A frame's security origin as a bridged browser's message is told with it (browser_bridge.h's mb_browser_origin):
// "scheme://host[:port]" for an http(s) one (lower case, its default port left out, an IPv6 host in brackets), "null"
// for any other (an opaque one: a sandboxed frame's, a data: one's).
static NSString *frame_origin(WKSecurityOrigin *o) {
  NSString *proto = o.protocol.lowercaseString, *host = o.host.lowercaseString;
  if (!host.length || !([proto isEqual:@"http"] || [proto isEqual:@"https"])) return @"null";
  if ([host containsString:@":"] && ![host hasPrefix:@"["]) host = [NSString stringWithFormat:@"[%@]", host];
  NSInteger port = o.port;
  BOOL dflt = port == 0 || ([proto isEqual:@"http"] && port == 80) || ([proto isEqual:@"https"] && port == 443);
  NSString *u = dflt ? [NSString stringWithFormat:@"%@://%@/", proto, host]
                     : [NSString stringWithFormat:@"%@://%@:%ld/", proto, host, (long)port];
  // (read again as the other hosts read an address: a host of characters no host has, none)
  char out[300];
  return @(mb_browser_origin(u.UTF8String, out, sizeof out));
}

// What a page's scripts say to the app (`invarHost.post(text)`, in the page and its frames): said as `{"said":…}`
// (a bridged browser's with the frame's origin and whether it is the main frame), and the page there for the scripts
// that wait. (A handler the controller keeps, the view by a weak reference.)
@interface MBPageSays : NSObject <WKScriptMessageHandler>
@property(nonatomic, weak) MBNative *view;
@end
@implementation MBPageSays
- (void)userContentController:(WKUserContentController *)uc didReceiveScriptMessage:(WKScriptMessage *)m {
  MBNative *v = self.view;
  if (!v || v.closed || ![m.body isKindOfClass:NSString.class]) return;
  // (with how long ago a person's own input last reached it: none of a script's counted; -1 where none came yet)
  double age = v.hasInput ? fmax(0.0, CACurrentMediaTime() * 1000.0 - v.lastInputMs) : -1.0;
  if (v.kind == 5) {
    // (a bridged browser's: the frame that posted it as its web view has it, never as its page says it: its security
    // origin (an opaque one, or one not http(s): "null"; ui reads it again) and whether it is the main frame)
    if (!v.browserBridge) return;
    WKFrameInfo *fi = m.frameInfo;
    [v say:@{
      @"said" : m.body,
      @"origin" : frame_origin(fi.securityOrigin),
      @"main_frame" : @(fi.isMainFrame),
      @"input_age_ms" : @(age)
    }];
  } else {
    [v say:@{@"said" : m.body, @"input_age_ms" : @(age)}];
  }
  BOOL first = !v.there;
  v.there = YES;
  if (first && v.mediaSuspended && v.web) {
    eval_page_audio(v, @"suspend");
  }
  [v runScripts];
}
@end

// The page's way to the app, first in every frame of it.
static NSString *const kHostScript =
    @"window.invarHost={post:function(t){window.webkit.messageHandlers.invar.postMessage(String(t))}};";

// A page's configuration, its scripts able to speak to the app.
static WKWebViewConfiguration *page_config(MBNative *v) {
  WKWebViewConfiguration *c = [WKWebViewConfiguration new];
  MBPageSays *h = [MBPageSays new];
  h.view = v;
  [c.userContentController addScriptMessageHandler:h name:@"invar"];
  v.audioTok = new_audio_token();
  NSString *audioScript = [NSString stringWithFormat:@"%s('%@');", MB_WEB_AUDIO_HOOK_JS, v.audioTok];
  [c.userContentController addUserScript:[[WKUserScript alloc] initWithSource:kHostScript
                                                                injectionTime:WKUserScriptInjectionTimeAtDocumentStart
                                                             forMainFrameOnly:NO]];
  [c.userContentController addUserScript:[[WKUserScript alloc] initWithSource:audioScript
                                                                injectionTime:WKUserScriptInjectionTimeAtDocumentStart
                                                             forMainFrameOnly:NO]];
  v.scripts = [NSMutableArray new];
  v.said = [NSMutableArray new];
  v.touchMode = @"all";
  v.headWaitMs = 60000;
  return c;
}

// A page's (kind 2: a visualization) data, one store for them all, kept across runs: what they load from the CDNs
// (a chart's library, mermaid, fonts) loaded once, from its cache after. A store of its own for each, as a site's, kept
// nothing even from one page to the next: each page loaded its libraries anew from the network as it opened. Nothing
// else of theirs is kept there: their documents have no origin of their own to keep cookies or storage for, and ask
// nothing of a server (their CSP's connect-src 'none').
static WKWebsiteDataStore *page_store(void) {
  static WKWebsiteDataStore *store;
  if (!store) store = [WKWebsiteDataStore defaultDataStore];
  return store;
}

static MBNative *open_web(int32_t vid, NSString *html) {
  MBNative *v = [MBNative new];
  WKWebViewConfiguration *c = page_config(v);
  c.websiteDataStore = page_store();
  c.defaultWebpagePreferences.allowsContentJavaScript = YES;
#if TARGET_OS_IOS
  c.allowsInlineMediaPlayback = YES;
#endif
  WKWebView *wv = [[WKWebView alloc] initWithFrame:CGRectZero configuration:c];
  wv.navigationDelegate = v;
  // (its new windows (window.open, which WebKit asks of no navigation policy first) none, told to the app as links
  // left by: createWebViewWithConfiguration; its media capture requests denied)
  wv.UIDelegate = v;
#if TARGET_OS_OSX
  if (@available(macOS 12.0, *)) wv.underPageBackgroundColor = NSColor.whiteColor;
#else
  wv.opaque = YES;
  wv.backgroundColor = UIColor.whiteColor;
  wv.scrollView.backgroundColor = UIColor.whiteColor;
  // (placed by the app, clear of the screen's edges as it lays it out: no inset of the system's safe area again, a
  // white band under the page where the screen's foot is near)
  wv.scrollView.contentInsetAdjustmentBehavior = UIScrollViewContentInsetAdjustmentNever;
#endif
  v.web = wv;
  v.content = wv;
  v.bgRgba = 0xFFFFFFFFu;  // (white, as its web view's)
  v.htmlLen = (int)[html lengthOfBytesUsingEncoding:NSUTF8StringEncoding];
  [wv loadHTMLString:html baseURL:nil];
  vlog(@"view %d: open web page (%d bytes)", vid, v.htmlLen);
  return v;
}

// ---- a site (kind 3): its own scheme's requests answered by the app ----

@interface MBSiteHandler : NSObject <WKURLSchemeHandler>
@property(nonatomic, weak) MBNative *view;
@end

@implementation MBSiteHandler
- (void)webView:(WKWebView *)wv startURLSchemeTask:(id<WKURLSchemeTask>)task {
  MBNative *v = self.view;
  if (!v || v.closed) {
    [task didFailWithError:[NSError errorWithDomain:NSURLErrorDomain code:NSURLErrorCancelled userInfo:nil]];
    return;
  }
  NSURLRequest *r = task.request;
  MBSiteReq *q = [MBSiteReq new];
  q.rid = ++v.nextReq;
  q.task = task;
  q.url = r.URL;
  NSData *body = r.HTTPBody;
  if (!body && r.HTTPBodyStream) {
    NSMutableData *all = [NSMutableData new];
    NSInputStream *in = r.HTTPBodyStream;
    [in open];
    uint8_t buf[16384];
    NSInteger n;
    while ((n = [in read:buf maxLength:sizeof buf]) > 0) [all appendBytes:buf length:(NSUInteger)n];
    [in close];
    body = all;
  }
  q.body = body ?: [NSData data];
  v.reqs[@(q.rid)] = q;
  NSURLComponents *c = [NSURLComponents componentsWithURL:r.URL resolvingAgainstBaseURL:NO];
  NSString *path = c.percentEncodedPath.length ? c.percentEncodedPath : @"/";
  if (c.percentEncodedQuery) path = [NSString stringWithFormat:@"%@?%@", path, c.percentEncodedQuery];
  NSMutableArray *hs = [NSMutableArray new];
  BOOL page = r.mainDocumentURL && [r.mainDocumentURL isEqual:r.URL];
  [r.allHTTPHeaderFields enumerateKeysAndObjectsUsingBlock:^(NSString *k, NSString *val, BOOL *stop) {
    [hs addObject:@[ k, val ]];
  }];
  NSString *accept = [r valueForHTTPHeaderField:@"Accept"];
  if ([accept hasPrefix:@"text/html"]) page = YES;
  [v say:@{@"req" : @(q.rid), @"method" : r.HTTPMethod ?: @"GET", @"path" : path, @"headers" : hs, @"page" : @(page)}];
  // the site waits on the app's answer now (apple.h's mb_host_outside, 0)
  mb_host_outside(MB_OUTSIDE_VIEW, v.vid, 0);
  // no head after headWaitMs: the app told (it answers it), the request still waiting
  __weak MBNative *wv2 = v;
  __weak MBSiteReq *wq = q;
  dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(v.headWaitMs * NSEC_PER_MSEC)), dispatch_get_main_queue(), ^{
    MBNative *vv = wv2;
    MBSiteReq *qq = wq;
    if (vv && qq && !vv.closed && !qq.headed && !qq.gone && vv.reqs[@(qq.rid)] == qq) [vv say:@{@"late" : @(qq.rid)}];
  });
}

- (void)webView:(WKWebView *)wv stopURLSchemeTask:(id<WKURLSchemeTask>)task {
  MBNative *v = self.view;
  for (NSNumber *k in v.reqs.allKeys) {
    MBSiteReq *q = v.reqs[k];
    if (q.task != task) continue;
    q.gone = YES;
    [v.reqs removeObjectForKey:k];
    [v say:@{@"gone" : k}];
  }
}
@end

static BOOL browser_flag_ok(id x);

// A site's settings past its start and a line break (ui's NativeView::site: `{"media_ask":true,"bridged":false}`): one
// JSON object whose `media_ask` (default NO) and `bridged` (default YES), if there, are true or false and nothing else
// in it (browser_settings.h's mb_site_settings_opts, the same rule); NO where refused (the view not opened).
static BOOL site_arg(NSString *arg, NSString **start, BOOL *mediaAsk, BOOL *bridged) {
  *start = arg;
  *mediaAsk = NO;
  *bridged = YES;
  NSRange nl = [arg rangeOfString:@"\n"];
  if (nl.location == NSNotFound) return YES;
  NSString *head = [arg substringToIndex:nl.location], *rest = [arg substringFromIndex:NSMaxRange(nl)];
  for (NSUInteger i = 0; i < head.length; i++)
    if ([head characterAtIndex:i] == '\r' || [head characterAtIndex:i] == 0) return NO;
  for (NSUInteger i = 0; i < rest.length; i++)
    if ([rest characterAtIndex:i] < 0x20) return NO;
  NSData *d = [rest dataUsingEncoding:NSUTF8StringEncoding];
  id o = d ? [NSJSONSerialization JSONObjectWithData:d options:0 error:nil] : nil;
  if (![o isKindOfClass:NSDictionary.class]) return NO;
  for (id k in (NSDictionary *)o)
    if (![k isEqual:@"media_ask"] && ![k isEqual:@"bridged"]) return NO;
  id ma = o[@"media_ask"];
  if (!browser_flag_ok(ma)) return NO;
  id br = o[@"bridged"];
  if (!browser_flag_ok(br)) return NO;
  *start = head;
  *mediaAsk = [ma boolValue];
  *bridged = br ? [br boolValue] : YES;
  return YES;
}

// An unbridged site (an untrusted offline preview) reaches no network, whatever its page's CSP says, a preconnect
// included: two locks, as measured on WKWebView (apple_views_test.m's run_unbridged_site_offline):
// - its store, its own and kept nowhere, sends every connection to a proxy that is not there (`invar.invalid`, a name
//   that never resolves; no other way tried), so it connects to no host itself. Network.framework never
//   proxies loopback, the device's own addresses nor link-local ones (169.254/16) though: those go straight;
// - so its page loads nothing of http, https, ws or wss at all (a content rule list: WebKit blocks it before any
//   connection, the preconnects included), its own scheme, about: and blob: untouched.
// The store nil where the system has no proxy for one (before macOS 14 / iOS 17): the site not opened.
static WKWebsiteDataStore *offline_site_store(void) {
  if (@available(macOS 14.0, iOS 17.0, *)) {
    nw_endpoint_t ep = nw_endpoint_create_host("invar.invalid", "1");
    nw_proxy_config_t proxy = ep ? nw_proxy_config_create_http_connect(ep, nil) : nil;
    if (!proxy) return nil;
    nw_proxy_config_set_failover_allowed(proxy, false);
    WKWebsiteDataStore *ds = [WKWebsiteDataStore nonPersistentDataStore];
    ds.proxyConfigurations = @[ proxy ];
    return ds;
  }
  return nil;
}

static NSString *const kOfflineRules = @"[{\"trigger\":{\"url-filter\":\"^https?:\"},\"action\":{\"type\":\"block\"}},"
                                       @"{\"trigger\":{\"url-filter\":\"^wss?:\"},\"action\":{\"type\":\"block\"}}]";
static WKContentRuleList *offline_rules;                  // compiled once
static NSMutableArray<MBNative *> *offline_rules_waiting;  // the sites waiting on them (nil: not being compiled)

// Site `v` (unbridged) given the offline rules: at once where compiled, else once they are (WebKit compiles them only
// asynchronously), its page loading nothing meanwhile (site_go keeps its address). Where they fail to compile its page
// never loads (said in the log; the next unbridged site tries again).
static void offline_site_rules(MBNative *v) {
  if (offline_rules) {
    [v.web.configuration.userContentController addContentRuleList:offline_rules];
    return;
  }
  v.offlineWaiting = YES;
  if (offline_rules_waiting) {
    [offline_rules_waiting addObject:v];
    return;
  }
  offline_rules_waiting = [NSMutableArray arrayWithObject:v];
  [WKContentRuleListStore.defaultStore
      compileContentRuleListForIdentifier:@"invar-offline-site"
                   encodedContentRuleList:kOfflineRules
                        completionHandler:^(WKContentRuleList *rules, NSError *e) {
                          NSArray<MBNative *> *waiting = offline_rules_waiting;
                          offline_rules_waiting = nil;
                          offline_rules = rules;
                          for (MBNative *w in waiting) {
                            if (w.closed || !w.web) continue;
                            if (!rules) {
                              // (failed, told as a page that could not load: never loaded, nothing kept for later)
                              vlog(@"view %d: unbridged site not loaded: no offline rules (%@)", w.vid,
                                   e.localizedDescription ?: @"none");
                              w.offlineWait = nil;
                              w.failed = YES;
                              [w tell:-1];
                              mb_host_request_frame();
                              continue;
                            }
                            [w.web.configuration.userContentController addContentRuleList:rules];
                            w.offlineWaiting = NO;
                            NSURL *u = w.offlineWait;
                            w.offlineWait = nil;
                            if (u) [w.web loadRequest:[NSURLRequest requestWithURL:u]];
                          }
                        }];
}

// Site `v` loads `u` (its own scheme's): an unbridged one's kept till its offline rules are in place.
static void site_go(MBNative *v, NSURL *u) {
  if (!u) return;
  if (v.offlineWaiting) {
    if (!v.failed) v.offlineWait = u;
    return;
  }
  [v.web loadRequest:[NSURLRequest requestWithURL:u]];
}

static MBNative *open_site(int32_t vid, NSString *arg) {
  CFTimeInterval made_from = CACurrentMediaTime();
  NSString *start = nil;
  BOOL mediaAsk = NO;
  BOOL bridged = YES;
  if (!site_arg(arg, &start, &mediaAsk, &bridged)) {
    vlog(@"view %d: site refused its settings", vid);
    return nil;
  }
  WKWebsiteDataStore *store = bridged ? [WKWebsiteDataStore nonPersistentDataStore] : offline_site_store();
  if (!store) {
    vlog(@"view %d: unbridged site refused: no offline network here (macOS 14 / iOS 17 needed)", vid);
    return nil;
  }
  MBNative *v = [MBNative new];
  v.mediaAsk = mediaAsk;
  v.unbridged = !bridged;
  v.mediaAsks = [NSMutableDictionary new];
  // (an unbridged site: nothing of the app's in its page: no message handler, no host script, no audio hook)
  WKWebViewConfiguration *c = bridged ? page_config(v) : [WKWebViewConfiguration new];
  if (!bridged) {
    v.scripts = [NSMutableArray new];
    v.said = [NSMutableArray new];
    v.touchMode = @"all";
    v.headWaitMs = 60000;
  }
  v.reqs = [NSMutableDictionary new];
  v.scale = 1;
  v.handler = [MBSiteHandler new];
  v.handler.view = v;
  c.websiteDataStore = store;
  c.defaultWebpagePreferences.allowsContentJavaScript = YES;
  [c setURLSchemeHandler:v.handler forURLScheme:kSiteScheme];
#if TARGET_OS_IOS
  c.allowsInlineMediaPlayback = YES;
#endif
  WKWebView *wv = [[WKWebView alloc] initWithFrame:CGRectZero configuration:c];
  wv.navigationDelegate = v;
  // (its media capture requests denied unless the app asked for them, `media_ask`; a new window none, as without one)
  wv.UIDelegate = v;
#if TARGET_OS_OSX
  if (@available(macOS 12.0, *)) wv.underPageBackgroundColor = NSColor.whiteColor;
#else
  wv.opaque = YES;
  wv.backgroundColor = UIColor.whiteColor;
  wv.scrollView.backgroundColor = UIColor.whiteColor;
  // (placed by the app, clear of the screen's edges as it lays it out: no inset of the system's safe area again, a
  // white band under the page where the screen's foot is near)
  wv.scrollView.contentInsetAdjustmentBehavior = UIScrollViewContentInsetAdjustmentNever;
#endif
  v.web = wv;
  v.content = wv;
  v.bgRgba = 0xFFFFFFFFu;  // (white, as its web view's)
  NSString *s = start.length ? start : @"/";
  if (!bridged) offline_site_rules(v);
  site_go(v, [NSURL URLWithString:[NSString stringWithFormat:@"%@://svc%@", kSiteScheme, s]]);
  vlog(@"view %d: open site at a path of %lu (%.0f ms)", vid, (unsigned long)s.length,
       (CACurrentMediaTime() - made_from) * 1000);
  return v;
}

// ---- a browser (kind 5): the open web, untrusted ----

// What a browser's main frame does going to `u`: "go" (http, https, about:blank), "file" (the device's files: stopped
// everywhere), "stop" (javascript:, data:, blob:, other about:), "leave" (another scheme: told to the app).
static NSString *mb_browser_rule(NSURL *u) {
  NSString *sc = u.scheme.lowercaseString ?: @"";
  if (([sc isEqualToString:@"http"] || [sc isEqualToString:@"https"]) && u.host.length) return @"go";
  if ([sc isEqualToString:@"about"]) return [u.absoluteString.lowercaseString isEqualToString:@"about:blank"] ? @"go" : @"stop";
  if ([sc isEqualToString:@"file"]) return @"file";
  if (!sc.length || [sc isEqualToString:@"javascript"] || [sc isEqualToString:@"data"] || [sc isEqualToString:@"blob"] ||
      [sc isEqualToString:@"http"] || [sc isEqualToString:@"https"])
    return @"stop";
  return @"leave";
}

// Whether the authority of the address `s` (between its // and its path, query or fragment) is a host and maybe a
// port, as the app's own check has it (ui's browser_url_allowed): no @ in it, a host not empty (an IPv6 one in
// brackets; a name or an IPv4 address with no colon in it), a port all digits.
static BOOL browser_authority_ok(NSString *s) {
  NSRange sep = [s rangeOfString:@"://"];
  if (sep.location == NSNotFound) return NO;
  NSString *rest = [s substringFromIndex:NSMaxRange(sep)];
  NSRange end = [rest rangeOfCharacterFromSet:[NSCharacterSet characterSetWithCharactersInString:@"/?#"]];
  NSString *a = end.location == NSNotFound ? rest : [rest substringToIndex:end.location];
  if (!a.length || [a containsString:@"@"]) return NO;
  NSUInteger hostEnd = a.length;
  if ([a hasPrefix:@"["]) {
    NSRange close = [a rangeOfString:@"]"];
    if (close.location == NSNotFound || close.location < 2) return NO;
    hostEnd = close.location + 1;
    if (hostEnd < a.length && [a characterAtIndex:hostEnd] != ':') return NO;
  } else {
    NSRange colon = [a rangeOfString:@":"];
    if (colon.location != NSNotFound) hostEnd = colon.location;
    if (hostEnd == 0 || [[a substringToIndex:hostEnd] rangeOfCharacterFromSet:[NSCharacterSet characterSetWithCharactersInString:@"[]"]].location != NSNotFound)
      return NO;
  }
  for (NSUInteger i = hostEnd + 1; i < a.length; i++)
    if ([a characterAtIndex:i] < '0' || [a characterAtIndex:i] > '9') return NO;
  return YES;
}

// Whether the app may send a browser to `s` (view_open, view_site_load): an http(s) address with a host, no user or
// password in it.
static BOOL browser_addr_ok(NSString *s) {
  NSURL *u = s ? [NSURL URLWithString:s] : nil;
  return u && [mb_browser_rule(u) isEqualToString:@"go"] && ![u.scheme.lowercaseString isEqualToString:@"about"] &&
         !u.user && !u.password && u.host.length > 0 && browser_authority_ok(s);
}

// The browsers' data (cookies, storage, cache): one store for those of a partition in a run (NativeView::browser's
// `partition`, "" the default), kept nowhere (non-persistent), none of another partition's, a page's (page_store), a
// site's (each its own), nor the system browser's. A partition let go of (browser_drop_partition) has its store
// cleared and forgotten: a browser opened with it after has a new one.
// A partition's browsers asked to keep it on the device (`persistent`, a named partition's alone) have a store of its
// own there, of an identifier made of its hash (browser_store_id), never the partition itself (macOS 14 / iOS 17;
// older systems keep it for the run alone, as the others); the persistent and the per-run store of a partition are two,
// kept under two keys ("\n" and the partition for the persistent one: a partition has no control character in it).
static NSMutableDictionary<NSString *, WKWebsiteDataStore *> *browser_stores;
// the stores kept on the device being deleted, by their identifiers' strings (browser_store_drop_id)
static NSMutableSet<NSString *> *browser_deleting;

static NSString *browser_store_key(NSString *partition, BOOL persistent) {
  return persistent ? [@"\n" stringByAppendingString:partition ?: @""] : (partition ?: @"");
}

// The identifier of `partition`'s store on the device: the SHA-256 of "invar-browser-partition\n" and its UTF-8 (as
// browser_settings.h's mb_browser_partition_hash names it on the other hosts), its first 16 bytes as an RFC 9562
// UUID of version 8 (one of a hash of a name of its own: SHA-256's, which version 5 is not).
static NSUUID *browser_store_id(NSString *partition) {
  NSMutableData *d = [[@"invar-browser-partition\n" dataUsingEncoding:NSUTF8StringEncoding] mutableCopy];
  [d appendData:[partition ?: @"" dataUsingEncoding:NSUTF8StringEncoding]];
  unsigned char h[CC_SHA256_DIGEST_LENGTH];
  CC_SHA256(d.bytes, (CC_LONG)d.length, h);
  h[6] = (unsigned char)((h[6] & 0x0F) | 0x80);
  h[8] = (unsigned char)((h[8] & 0x3F) | 0x80);
  return [[NSUUID alloc] initWithUUIDBytes:h];
}

static WKWebsiteDataStore *browser_store(NSString *partition, BOOL persistent) {
  if (!browser_stores) browser_stores = [NSMutableDictionary new];
  NSString *key = browser_store_key(partition, persistent);
  WKWebsiteDataStore *store = browser_stores[key];
  if (!store) {
    store = nil;
    if (persistent) {
      if (@available(macOS 14.0, iOS 17.0, *)) store = [WKWebsiteDataStore dataStoreForIdentifier:browser_store_id(partition)];
      else vlog(@"views: a browser's partition kept for the run alone (no store of an identifier before macOS 14 / iOS 17)");
    }
    if (!store) store = [WKWebsiteDataStore nonPersistentDataStore];
    browser_stores[key] = store;
  }
  return store;
}

// ---- a store kept on the device being deleted ----
// Each by its identifier's string (browser_store_id): being deleted (browser_deleting) from its drop till WebKit says
// it is gone, and kept so across runs by a tombstone, browser-partitions/<identifier>.drop in the app's Application
// Support (written at the drop, removed once it is gone, as the other hosts keep theirs), so that a
// run that ended before it was gone never takes it up again: a browser asked to keep such a partition has the run's
// store instead, and the deletion is taken up again (as the first browser of a run opens or a partition is dropped:
// browser_sweep). One deletion of an identifier under way at most (browser_deleting_now); a drop while it is under way
// counted (browser_drops_of), the deletion done again once it ends, as what it did may be what was before that drop.
static NSMutableSet<NSString *> *browser_deleting_now;
static NSMutableDictionary<NSString *, NSNumber *> *browser_drops_of;
// The folder the tombstones are kept in: the app's Application Support (its bundle's id, or its process's name where
// it has none, as WebKit keeps such a program's stores apart), browser-partitions (nil: none can be had).
static NSString *browser_tombstone_dir(void) {
  NSURL *base = [NSFileManager.defaultManager URLForDirectory:NSApplicationSupportDirectory
                                                     inDomain:NSUserDomainMask
                                            appropriateForURL:nil
                                                       create:YES
                                                        error:nil];
  NSString *app = NSBundle.mainBundle.bundleIdentifier.length ? NSBundle.mainBundle.bundleIdentifier
                                                              : NSProcessInfo.processInfo.processName;
  if (!app.length || [app containsString:@"/"] || [app hasPrefix:@"."]) return nil;
  return base ? [[base.path stringByAppendingPathComponent:app] stringByAppendingPathComponent:@"browser-partitions"] : nil;
}

static NSString *browser_tombstone_path(NSString *sid) {
  NSString *dir = browser_tombstone_dir();
  return dir ? [dir stringByAppendingPathComponent:[sid stringByAppendingString:@".drop"]] : nil;
}

// The identifiers whose tombstones are on the device.
static NSMutableSet<NSString *> *browser_tombstones(void) {
  NSMutableSet<NSString *> *out = [NSMutableSet new];
  NSString *dir = browser_tombstone_dir();
  for (NSString *name in dir ? [NSFileManager.defaultManager contentsOfDirectoryAtPath:dir error:nil] : @[]) {
    if (![name hasSuffix:@".drop"]) continue;
    NSString *sid = [name substringToIndex:name.length - 5];
    NSUUID *u = [[NSUUID alloc] initWithUUIDString:sid];
    if (u && [u.UUIDString isEqualToString:sid]) [out addObject:sid];
  }
  return out;
}

// `sid`'s tombstone written (on, before the drop goes on) or removed: whether it is as asked.
static BOOL browser_tombstone(NSString *sid, BOOL on) {
  NSString *path = browser_tombstone_path(sid);
  if (!path) return NO;
  if (!on) return unlink(path.fileSystemRepresentation) == 0 || errno == ENOENT;
  [NSFileManager.defaultManager createDirectoryAtPath:path.stringByDeletingLastPathComponent
                          withIntermediateDirectories:YES
                                           attributes:nil
                                                error:nil];
  int fd = open(path.fileSystemRepresentation, O_CREAT | O_WRONLY, 0600);
  return fd >= 0 && close(fd) == 0;
}

// Whether a browser keeping the store of identifier `sid` is open (other than `but`).
static BOOL browser_kept_open_id(NSString *sid, MBNative *but) {
  for (MBNative *o in views.allValues)
    if (o != but && o.kind == 5 && !o.closed && o.persistent && [browser_store_id(o.partition).UUIDString isEqualToString:sid])
      return YES;
  return NO;
}

static void browser_store_delete_id(NSString *sid);

// A deletion of `sid` ended (`gone`: WebKit said it is): no longer being deleted where it is gone and no drop came while
// it was under way (`drops` then); done again where one did; kept as being deleted, said, where it could not be.
static void browser_store_deleted(NSString *sid, NSUInteger drops, BOOL gone, NSError *e) {
  [browser_deleting_now removeObject:sid];
  if (gone && drops == browser_drops_of[sid].unsignedIntegerValue) {
    if (browser_tombstone(sid, NO)) {
      [browser_deleting removeObject:sid];
      vlog(@"views: a browser partition's store deleted from the device");
    } else {
      vlog(@"views: a browser partition's store deleted, its tombstone not: kept as being deleted");
    }
  } else if (gone) {
    if (!browser_kept_open_id(sid, nil)) browser_store_delete_id(sid);
  } else {
    vlog(@"views: a browser partition's store not deleted from the device (%@ %ld): kept as being deleted", e.domain,
         (long)e.code);
  }
}

// `sid`'s store, cleared (what its session still holds in memory, what an old browser wrote after the drop too: WebKit
// hands a store of the same identifier made after the deletion that session's data, not the device's), deleted from
// the device; tried again a while after where WebKit still holds it (a web view let go of a turn ago). `tries` left.
static void browser_store_remove(NSString *sid, NSUInteger drops, int tries) API_AVAILABLE(macos(14.0), ios(17.0)) {
  NSUUID *u = [[NSUUID alloc] initWithUUIDString:sid];
  @autoreleasepool {
    WKWebsiteDataStore *held = [WKWebsiteDataStore dataStoreForIdentifier:u];
    [held removeDataOfTypes:[WKWebsiteDataStore allWebsiteDataTypes]
              modifiedSince:[NSDate distantPast]
          completionHandler:^{
            dispatch_async(dispatch_get_main_queue(), ^{
              [WKWebsiteDataStore removeDataStoreForIdentifier:u
                                             completionHandler:^(NSError *e) {
                                               if (!e || tries <= 1) {
                                                 browser_store_deleted(sid, drops, !e, e);
                                                 return;
                                               }
                                               dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 500 * NSEC_PER_MSEC),
                                                              dispatch_get_main_queue(), ^{
                                                                browser_store_remove(sid, drops, tries - 1);
                                                              });
                                             }];
            });
          }];
  }
}

// The store of identifier `sid` deleted from the device, unless a deletion of it is under way already.
static void browser_store_delete_id(NSString *sid) {
  if (!browser_deleting_now) browser_deleting_now = [NSMutableSet new];
  if ([browser_deleting_now containsObject:sid]) return;
  if (@available(macOS 14.0, iOS 17.0, *)) {
    [browser_deleting_now addObject:sid];
    // (WebKit's store of identifiers made ready first: one deleted in a process that had no data store yet crashed
    // WebKit's IO queue, seen on macOS 27)
    static WKWebsiteDataStore *ready;
    if (!ready) ready = [WKWebsiteDataStore nonPersistentDataStore];
    browser_store_remove(sid, browser_drops_of[sid].unsignedIntegerValue, 10);
  } else {
    // (none kept on the device before macOS 14 / iOS 17)
    if (browser_tombstone(sid, NO)) [browser_deleting removeObject:sid];
  }
}

// `sid` being deleted from the device (a drop): so marked here and across runs, its deletion begun at once where no
// browser keeping it is open (else as the last of them closes).
static void browser_store_drop_id(NSString *sid) {
  if (!browser_deleting) browser_deleting = [NSMutableSet new];
  if (!browser_drops_of) browser_drops_of = [NSMutableDictionary new];
  [browser_deleting addObject:sid];
  browser_drops_of[sid] = @(browser_drops_of[sid].unsignedIntegerValue + 1);
  if (!browser_tombstone(sid, YES))
    vlog(@"views: a browser partition's tombstone not written: its deletion kept for this run alone");
  if (!browser_kept_open_id(sid, nil)) browser_store_delete_id(sid);
}

// The deletions a run before this one did not finish (its tombstones) taken up again, once a run.
static BOOL browser_swept;
static void browser_sweep(void) {
  if (browser_swept) return;
  browser_swept = YES;
  if (!browser_deleting) browser_deleting = [NSMutableSet new];
  for (NSString *sid in browser_tombstones())
    if (![browser_deleting containsObject:sid] && [[NSUUID alloc] initWithUUIDString:sid]) {
      [browser_deleting addObject:sid];
      browser_store_delete_id(sid);
    }
}

// Whether `partition`'s store on the device is being deleted (this run, or a run before's left so: its tombstones read
// once, as the run's first browser opens or partition drops, browser_sweep).
static BOOL browser_being_deleted(NSString *partition) {
  browser_sweep();
  return [browser_deleting containsObject:browser_store_id(partition).UUIDString];
}

// Whether `p` may name a partition: no control character in it (ui's browser_partition_ok).
static BOOL browser_partition_ok(NSString *p) {
  for (NSUInteger i = 0; i < p.length; i++) {
    unichar c = [p characterAtIndex:i];
    if (c < 0x20 || c == 0x7f) return NO;
  }
  return YES;
}

static NSMutableDictionary<NSString *, NSNumber *> *browser_drop_gens;

static NSUInteger browser_drop_gen_of(NSString *partition) {
  return browser_drop_gens[partition ?: @""].unsignedIntegerValue;
}

void mb_host_browser_drop_partition(moonbit_string_t s) {
  NSString *partition = mb_ns_from_string(s) ?: @"";
  // (one no browser may have: none of its data is anywhere)
  if (!browser_partition_ok(partition)) return;
  if (!browser_drop_gens) browser_drop_gens = [NSMutableDictionary new];
  browser_drop_gens[partition] = @(browser_drop_gens[partition].unsignedIntegerValue + 1);
  for (NSNumber *keep in @[ @NO, @YES ]) {
    NSString *key = browser_store_key(partition, keep.boolValue);
    WKWebsiteDataStore *store = browser_stores[key];
    [browser_stores removeObjectForKey:key];
    // (what its browsers still open hold cleared too: their cookies, storage and cache; the views themselves the app's)
    if (store)
      [store removeDataOfTypes:[WKWebsiteDataStore allWebsiteDataTypes]
                 modifiedSince:[NSDate distantPast]
             completionHandler:^{
             }];
  }
  // (its store on the device, a run's before this one's too: being deleted from now till it is, at once where no
  // browser of it is open, else as the last of them closes; a browser of it open keeps the store it has, its data
  // cleared; one opened meanwhile has the run's store of it, never that one)
  if (partition.length) {
    browser_sweep();
    [browser_stores removeObjectForKey:browser_store_key(partition, YES)];
    browser_store_drop_id(browser_store_id(partition).UUIDString);
  }
  vlog(@"views: browser partition dropped (%lu characters)", (unsigned long)partition.length);
}

static BOOL cookie_str_has_ctl(NSString *s) {
  for (NSUInteger i = 0; i < s.length; i++) {
    unichar c = [s characterAtIndex:i];
    if (c < 0x20 || c == 0x7f) return YES;
  }
  return NO;
}

static const double kBrowserCookieMaxExpires = 253402300799.0;

int32_t mb_host_browser_set_cookies(moonbit_string_t part_s, int32_t persistent, moonbit_string_t json_s) {
  NSString *partition = mb_ns_from_string(part_s) ?: @"";
  if (!browser_partition_ok(partition)) return 0;
  BOOL eff_persistent = (persistent != 0) && partition.length > 0 && !browser_being_deleted(partition);
  NSString *json = mb_ns_from_string(json_s) ?: @"";
  NSData *data = [json dataUsingEncoding:NSUTF8StringEncoding];
  id parsed = data ? [NSJSONSerialization JSONObjectWithData:data options:0 error:nil] : nil;
  if (![parsed isKindOfClass:NSArray.class]) return 0;
  NSArray *items = (NSArray *)parsed;
  NSMutableArray<NSHTTPCookie *> *built = [NSMutableArray arrayWithCapacity:items.count];
  for (id raw in items) {
    if (![raw isKindOfClass:NSDictionary.class]) return 0;
    NSDictionary *d = (NSDictionary *)raw;
    id name_v = d[@"name"], val_v = d[@"value"], dom_v = d[@"domain"], path_v = d[@"path"];
    if (![name_v isKindOfClass:NSString.class] || ![val_v isKindOfClass:NSString.class] ||
        ![dom_v isKindOfClass:NSString.class])
      return 0;
    NSString *name = (NSString *)name_v;
    NSString *val = (NSString *)val_v;
    NSString *dom = (NSString *)dom_v;
    NSString *path = [path_v isKindOfClass:NSString.class] && ((NSString *)path_v).length ? (NSString *)path_v : @"/";
    if (!name.length || !dom.length || ![path hasPrefix:@"/"]) return 0;
    if (cookie_str_has_ctl(name) || cookie_str_has_ctl(val) || cookie_str_has_ctl(dom) || cookie_str_has_ctl(path))
      return 0;
    BOOL secure = [d[@"secure"] isKindOfClass:NSNumber.class] ? [d[@"secure"] boolValue] : NO;
    BOOL httpOnly = [d[@"httpOnly"] isKindOfClass:NSNumber.class] ? [d[@"httpOnly"] boolValue] : NO;
    NSMutableDictionary<NSHTTPCookiePropertyKey, id> *props = [NSMutableDictionary dictionary];
    props[NSHTTPCookieName] = name;
    props[NSHTTPCookieValue] = val;
    props[NSHTTPCookieDomain] = dom;
    props[NSHTTPCookiePath] = path;
    if (secure) props[NSHTTPCookieSecure] = @"TRUE";
    if (httpOnly) props[@"HttpOnly"] = @"TRUE";
    id exp_v = d[@"expires"];
    if ([exp_v isKindOfClass:NSNumber.class]) {
      double exp = [(NSNumber *)exp_v doubleValue];
      if (!isfinite(exp) || exp > kBrowserCookieMaxExpires) return 0;
      if (exp > 0.0) props[NSHTTPCookieExpires] = [NSDate dateWithTimeIntervalSince1970:exp];
    }
    id ss_v = d[@"sameSite"];
    if (ss_v) {
      if (![ss_v isKindOfClass:NSString.class] || !((NSString *)ss_v).length) return 0;
      NSString *ss = [(NSString *)ss_v lowercaseString];
      if (@available(macOS 10.15, iOS 13.0, *)) {
        if ([ss isEqualToString:@"lax"]) {
          props[NSHTTPCookieSameSitePolicy] = NSHTTPCookieSameSiteLax;
        } else if ([ss isEqualToString:@"strict"]) {
          props[NSHTTPCookieSameSitePolicy] = NSHTTPCookieSameSiteStrict;
        } else if ([ss isEqualToString:@"none"]) {
          if (!secure) return 0;
          props[NSHTTPCookieSameSitePolicy] = @"None";
        } else {
          return 0;
        }
      }
    } else if (@available(macOS 10.15, iOS 13.0, *)) {
      props[NSHTTPCookieSameSitePolicy] = NSHTTPCookieSameSiteLax;
    }
    NSHTTPCookie *c = [NSHTTPCookie cookieWithProperties:props];
    if (!c) return 0;
    [built addObject:c];
  }
  WKWebsiteDataStore *store = browser_store(partition, eff_persistent);
  if (!store) return 0;
  WKHTTPCookieStore *cs = store.httpCookieStore;
  for (NSHTTPCookie *c in built) {
    [cs setCookie:c completionHandler:nil];
  }
  return 1;
}

extern void mb_post(const char *channel, const char *json, size_t len, const uint8_t *bytes, size_t blen);

static int32_t apple_cookie_next_req = 1;

static int32_t apple_cookie_alloc_req(void) {
  int32_t id = apple_cookie_next_req;
  apple_cookie_next_req = (apple_cookie_next_req >= INT32_MAX || apple_cookie_next_req <= 0) ? 1 : (apple_cookie_next_req + 1);
  return id;
}

typedef void (^AppleCookieOpBlock)(dispatch_block_t done);
static NSMutableDictionary<NSString *, NSMutableArray<AppleCookieOpBlock> *> *apple_cookie_queues;

static void apple_cookie_pump_queue(NSString *qkey) {
  NSMutableArray<AppleCookieOpBlock> *q = apple_cookie_queues[qkey];
  if (!q || q.count == 0) {
    [apple_cookie_queues removeObjectForKey:qkey];
    return;
  }
  AppleCookieOpBlock head = q[0];
  __block BOOL finished = NO;
  dispatch_block_t done = ^{
    dispatch_block_t advance = ^{
      if (finished) return;
      finished = YES;
      NSMutableArray<AppleCookieOpBlock> *cur = apple_cookie_queues[qkey];
      if (cur && cur.count > 0) [cur removeObjectAtIndex:0];
      apple_cookie_pump_queue(qkey);
    };
    if ([NSThread isMainThread]) advance();
    else dispatch_async(dispatch_get_main_queue(), advance);
  };
  head(done);
}

static void apple_cookie_enqueue(NSString *partition, BOOL want_persistent, AppleCookieOpBlock op) {
  if (!apple_cookie_queues) apple_cookie_queues = [NSMutableDictionary new];
  NSString *qkey = [NSString stringWithFormat:@"%@:%@", want_persistent ? @"p" : @"e", partition ?: @""];
  NSMutableArray<AppleCookieOpBlock> *q = apple_cookie_queues[qkey];
  if (!q) {
    q = [NSMutableArray array];
    apple_cookie_queues[qkey] = q;
  }
  [q addObject:[op copy]];
  if (q.count == 1) {
    dispatch_async(dispatch_get_main_queue(), ^{
      apple_cookie_pump_queue(qkey);
    });
  }
}

static NSString *apple_cookie_ascii_lower(NSString *s) {
  if (!s.length) return @"";
  NSMutableString *out = [NSMutableString stringWithCapacity:s.length];
  for (NSUInteger i = 0; i < s.length; i++) {
    unichar c = [s characterAtIndex:i];
    if (c >= 'A' && c <= 'Z') c = (unichar)(c + 32);
    [out appendFormat:@"%C", c];
  }
  return out;
}

static NSString *apple_cookie_slot_key(NSString *domain, NSString *path, NSString *name) {
  return [NSString stringWithFormat:@"%@\n%@\n%@", apple_cookie_ascii_lower(domain),
                                    path.length ? path : @"/", name ?: @""];
}

static void apple_cookie_post_json(NSDictionary *payload) {
  NSData *d = [NSJSONSerialization dataWithJSONObject:payload options:0 error:nil];
  if (d) mb_post("system", (const char *)d.bytes, d.length, NULL, 0);
}

static void apple_cookie_post_get_err(int32_t req_id, NSString *err) {
  apple_cookie_post_json(@{
    @"browser_cookies_get" : @{
      @"id" : @(req_id),
      @"ok" : @NO,
      @"error" : err ?: @"cookie query failed",
      @"cookies" : @[],
    }
  });
}

static void apple_cookie_post_set_result(int32_t req_id, BOOL ok, NSString *err, int32_t written,
                                         int32_t skipped, int32_t failed, NSArray *items) {
  apple_cookie_post_json(@{
    @"browser_cookies_set" : @{
      @"id" : @(req_id),
      @"ok" : ok ? @YES : @NO,
      @"error" : err ?: @"",
      @"written" : @(written),
      @"skipped" : @(skipped),
      @"failed" : @(failed),
      @"items" : items ?: @[],
    }
  });
}

static NSString *apple_cookie_same_site_str(NSHTTPCookie *c) {
  if (@available(macOS 10.15, iOS 13.0, *)) {
    NSHTTPCookieStringPolicy pol = c.sameSitePolicy;
    if (!pol || !pol.length) return @"unspecified";
    if ([pol isEqualToString:NSHTTPCookieSameSiteStrict]) return @"strict";
    if ([pol isEqualToString:NSHTTPCookieSameSiteLax]) return @"lax";
    if ([pol caseInsensitiveCompare:@"none"] == NSOrderedSame) return @"none";
  }
  return @"unspecified";
}

static NSHTTPCookie *apple_cookie_from_dict(NSDictionary *d, NSString **err_out) {
  id name_v = d[@"name"], val_v = d[@"value"], dom_v = d[@"domain"], path_v = d[@"path"];
  if (![name_v isKindOfClass:NSString.class] || ![val_v isKindOfClass:NSString.class] ||
      ![dom_v isKindOfClass:NSString.class]) {
    if (err_out) *err_out = @"invalid cookie fields";
    return nil;
  }
  NSString *name = (NSString *)name_v;
  NSString *val = (NSString *)val_v;
  NSString *dom = (NSString *)dom_v;
  id ho_v = d[@"hostOnly"];
  if (ho_v) {
    if (![ho_v isKindOfClass:NSNumber.class] || (ho_v != (id)kCFBooleanTrue && ho_v != (id)kCFBooleanFalse)) {
      if (err_out) *err_out = @"invalid cookie hostOnly";
      return nil;
    }
    BOOL ho = [ho_v boolValue];
    if (ho && [dom hasPrefix:@"."]) {
      if (err_out) *err_out = @"hostOnly conflicts with leading dot in domain";
      return nil;
    }
    if (!ho && ![dom hasPrefix:@"."]) {
      dom = [@"." stringByAppendingString:dom];
    }
  }
  NSString *path = [path_v isKindOfClass:NSString.class] && ((NSString *)path_v).length ? (NSString *)path_v : @"/";
  if (!name.length || !dom.length || ![path hasPrefix:@"/"]) {
    if (err_out) *err_out = @"invalid cookie name/domain/path";
    return nil;
  }
  if (cookie_str_has_ctl(name) || cookie_str_has_ctl(val) || cookie_str_has_ctl(dom) || cookie_str_has_ctl(path)) {
    if (err_out) *err_out = @"cookie contains control characters";
    return nil;
  }
  BOOL secure = [d[@"secure"] isKindOfClass:NSNumber.class] ? [d[@"secure"] boolValue] : NO;
  BOOL httpOnly = [d[@"httpOnly"] isKindOfClass:NSNumber.class] ? [d[@"httpOnly"] boolValue] : NO;
  NSMutableDictionary<NSHTTPCookiePropertyKey, id> *props = [NSMutableDictionary dictionary];
  props[NSHTTPCookieName] = name;
  props[NSHTTPCookieValue] = val;
  props[NSHTTPCookieDomain] = dom;
  props[NSHTTPCookiePath] = path;
  if (secure) props[NSHTTPCookieSecure] = @"TRUE";
  if (httpOnly) props[@"HttpOnly"] = @"TRUE";
  id exp_v = d[@"expires"];
  if ([exp_v isKindOfClass:NSNumber.class]) {
    double exp = [(NSNumber *)exp_v doubleValue];
    if (!isfinite(exp) || exp > kBrowserCookieMaxExpires) {
      if (err_out) *err_out = @"invalid cookie expires";
      return nil;
    }
    if (exp > 0.0) props[NSHTTPCookieExpires] = [NSDate dateWithTimeIntervalSince1970:exp];
  }
  id ss_v = d[@"sameSite"];
  if (ss_v) {
    if (![ss_v isKindOfClass:NSString.class] || !((NSString *)ss_v).length) {
      if (err_out) *err_out = @"invalid cookie sameSite";
      return nil;
    }
    NSString *ss = apple_cookie_ascii_lower((NSString *)ss_v);
    if (@available(macOS 10.15, iOS 13.0, *)) {
      if ([ss isEqualToString:@"lax"]) {
        props[NSHTTPCookieSameSitePolicy] = NSHTTPCookieSameSiteLax;
      } else if ([ss isEqualToString:@"strict"]) {
        props[NSHTTPCookieSameSitePolicy] = NSHTTPCookieSameSiteStrict;
      } else if ([ss isEqualToString:@"none"]) {
        if (!secure) {
          if (err_out) *err_out = @"SameSite=None requires Secure";
          return nil;
        }
        props[NSHTTPCookieSameSitePolicy] = @"None";
      } else if ([ss isEqualToString:@"unspecified"]) {
        // Leave NSHTTPCookieSameSitePolicy unset so round-trips stay unspecified.
      } else {
        if (err_out) *err_out = @"invalid cookie sameSite";
        return nil;
      }
    } else if ([ss isEqualToString:@"none"] && !secure) {
      if (err_out) *err_out = @"SameSite=None requires Secure";
      return nil;
    } else if (![ss isEqualToString:@"lax"] && ![ss isEqualToString:@"strict"] && ![ss isEqualToString:@"none"] &&
               ![ss isEqualToString:@"unspecified"]) {
      if (err_out) *err_out = @"invalid cookie sameSite";
      return nil;
    }
  } else if (@available(macOS 10.15, iOS 13.0, *)) {
    props[NSHTTPCookieSameSitePolicy] = NSHTTPCookieSameSiteLax;
  }
  NSHTTPCookie *c = [NSHTTPCookie cookieWithProperties:props];
  if (!c && err_out) *err_out = @"NSHTTPCookie rejected properties";
  return c;
}

static WKWebsiteDataStore *apple_cookie_open_store(NSString *partition, BOOL want_persistent, NSString **err_out) {
  BOOL eff_persistent = want_persistent && partition.length > 0;
  if (eff_persistent) {
    if (browser_being_deleted(partition)) {
      if (err_out) *err_out = @"persistent partition is being deleted";
      return nil;
    }
    if (@available(macOS 14.0, iOS 17.0, *)) {
      WKWebsiteDataStore *store = browser_store(partition, YES);
      if (!store || !store.isPersistent) {
        if (err_out) *err_out = @"persistent cookie store unavailable";
        return nil;
      }
      return store;
    }
    if (err_out) *err_out = @"persistent partitioned cookie store requires macOS 14 / iOS 17";
    return nil;
  }
  WKWebsiteDataStore *store = browser_store(partition, NO);
  if (!store && err_out) *err_out = @"cookie store unavailable";
  return store;
}

static BOOL apple_cookie_parse_url(NSString *url, BOOL *is_https_out, NSString **host_out, NSString **path_out) {
  if (!browser_addr_ok(url)) return NO;
  NSURL *u = [NSURL URLWithString:url];
  NSURL *std = u ? u.standardizedURL : nil;
  NSString *stdStr = std ? std.absoluteString : url;
  const char *su = stdStr.UTF8String;
  if (!su) return NO;
  char host_buf[512];
  if (!mb_url_host(su, host_buf, sizeof host_buf)) return NO;
  BOOL is_https = (strncasecmp(su, "https://", 8) == 0);
  NSURLComponents *sc = std ? [NSURLComponents componentsWithURL:std resolvingAgainstBaseURL:NO] : nil;
  NSString *path = sc.percentEncodedPath.length ? sc.percentEncodedPath : @"/";
  if (is_https_out) *is_https_out = is_https;
  if (host_out) *host_out = [NSString stringWithUTF8String:host_buf];
  if (path_out) *path_out = path;
  return YES;
}

static BOOL apple_cookie_matches_url(NSHTTPCookie *c, BOOL is_https, NSString *req_host, NSString *req_path,
                                     double now_sec) {
  if (!c || !req_host.length || !req_path.length) return NO;
  if (c.expiresDate && c.expiresDate.timeIntervalSince1970 <= now_sec) return NO;
  if (c.isSecure && !is_https) return NO;
  NSString *raw_dom = c.domain ?: @"";
  if (!raw_dom.length) return NO;
  BOOL is_domain_cookie = [raw_dom hasPrefix:@"."];
  NSString *dom_part = is_domain_cookie ? [raw_dom substringFromIndex:1] : raw_dom;
  const char *dp = dom_part.UTF8String;
  const char *rh = req_host.UTF8String;
  if (!dp || !rh) return NO;
  char dom_buf[512];
  if (!mb_host_canon(dp, strlen(dp), dom_buf, sizeof dom_buf)) return NO;
  BOOL dom_ok = NO;
  if (strcmp(rh, dom_buf) == 0) {
    dom_ok = YES;
  } else if (is_domain_cookie && !mb_host_is_ip(rh) && !mb_host_is_ip(dom_buf)) {
    NSString *suffix = [@"." stringByAppendingString:[NSString stringWithUTF8String:dom_buf]];
    dom_ok = [req_host hasSuffix:suffix];
  }
  if (!dom_ok) return NO;
  NSString *cp = c.path.length ? c.path : @"/";
  if ([req_path isEqualToString:cp]) return YES;
  if (![req_path hasPrefix:cp]) return NO;
  return [cp hasSuffix:@"/"] || (req_path.length > cp.length && [req_path characterAtIndex:cp.length] == '/');
}

static void apple_cookie_post_for_url_err(int32_t req_id, NSString *err) {
  apple_cookie_post_json(@{
    @"browser_cookies_for_url" : @{
      @"id" : @(req_id),
      @"ok" : @NO,
      @"error" : err ?: @"cookie query failed",
      @"cookies" : @[],
    }
  });
}

static void apple_cookie_post_for_url_ok(int32_t req_id, NSArray *cookies) {
  apple_cookie_post_json(@{
    @"browser_cookies_for_url" : @{
      @"id" : @(req_id),
      @"ok" : @YES,
      @"error" : @"",
      @"cookies" : cookies ?: @[],
    }
  });
}

static void apple_cookie_read_store_async(NSString *partition, BOOL want_persistent, NSUInteger drop_gen,
                                          dispatch_block_t done, void (^on_store)(WKWebsiteDataStore *),
                                          dispatch_block_t on_empty, void (^on_err)(NSString *)) {
  if (browser_drop_gen_of(partition) != drop_gen) {
    on_err(@"partition dropped");
    done();
    return;
  }
  if (want_persistent && browser_being_deleted(partition)) {
    on_err(@"persistent partition is being deleted");
    done();
    return;
  }
  if (!want_persistent) {
    WKWebsiteDataStore *cached = browser_stores[browser_store_key(partition, NO)];
    if (!cached) {
      on_empty();
      done();
      return;
    }
    on_store(cached);
    return;
  }
  if (@available(macOS 14.0, iOS 17.0, *)) {
    WKWebsiteDataStore *cached = browser_stores[browser_store_key(partition, YES)];
    if (cached && cached.isPersistent) {
      on_store(cached);
      return;
    }
    NSUUID *want_id = browser_store_id(partition);
    [WKWebsiteDataStore fetchAllDataStoreIdentifiers:^(NSArray<NSUUID *> *ids) {
      dispatch_async(dispatch_get_main_queue(), ^{
        if (browser_drop_gen_of(partition) != drop_gen || browser_being_deleted(partition)) {
          on_err(@"partition dropped");
          done();
          return;
        }
        if (![ids containsObject:want_id]) {
          on_empty();
          done();
          return;
        }
        NSString *open_err = nil;
        WKWebsiteDataStore *store = apple_cookie_open_store(partition, YES, &open_err);
        if (!store) {
          on_err(open_err);
          done();
          return;
        }
        on_store(store);
      });
    }];
    return;
  }
  on_err(@"persistent partitioned cookie store requires macOS 14 / iOS 17");
  done();
}

int32_t mb_host_browser_get_cookies(moonbit_string_t part_s, int32_t persistent) {
  NSString *partition = mb_ns_from_string(part_s) ?: @"";
  if (!browser_partition_ok(partition)) return 0;
  int32_t req_id = apple_cookie_alloc_req();
  BOOL want_persistent = (persistent != 0) && partition.length > 0;
  NSUInteger drop_gen = browser_drop_gen_of(partition);
  apple_cookie_enqueue(partition, want_persistent, ^(dispatch_block_t done) {
    apple_cookie_read_store_async(
        partition, want_persistent, drop_gen, done,
        ^(WKWebsiteDataStore *store) {
          [store.httpCookieStore getAllCookies:^(NSArray<NSHTTPCookie *> *cookies) {
            dispatch_async(dispatch_get_main_queue(), ^{
              if (browser_drop_gen_of(partition) != drop_gen || (want_persistent && browser_being_deleted(partition))) {
                apple_cookie_post_get_err(req_id, @"partition dropped");
                done();
                return;
              }
              NSMutableArray *out = [NSMutableArray arrayWithCapacity:cookies.count];
              for (NSHTTPCookie *c in cookies) {
                NSString *dom = c.domain ?: @"";
                NSString *path = c.path.length ? c.path : @"/";
                double exp = c.expiresDate ? c.expiresDate.timeIntervalSince1970 : 0.0;
                if (!isfinite(exp) || exp < 0.0) exp = 0.0;
                [out addObject:@{
                  @"name" : c.name ?: @"",
                  @"domain" : dom,
                  @"path" : path,
                  @"hostOnly" : (![dom hasPrefix:@"."]) ? @YES : @NO,
                  @"secure" : c.isSecure ? @YES : @NO,
                  @"httpOnly" : c.isHTTPOnly ? @YES : @NO,
                  @"expires" : @(exp),
                  @"sameSite" : apple_cookie_same_site_str(c),
                }];
              }
              apple_cookie_post_json(@{
                @"browser_cookies_get" : @{
                  @"id" : @(req_id),
                  @"ok" : @YES,
                  @"error" : @"",
                  @"cookies" : out,
                }
              });
              done();
            });
          }];
        },
        ^{
          apple_cookie_post_json(@{
            @"browser_cookies_get" : @{
              @"id" : @(req_id),
              @"ok" : @YES,
              @"error" : @"",
              @"cookies" : @[],
            }
          });
        },
        ^(NSString *err) { apple_cookie_post_get_err(req_id, err); });
  });
  return req_id;
}

int32_t mb_host_browser_cookies_for_url_supported(void) { return 1; }

int32_t mb_host_browser_get_cookies_for_url(moonbit_string_t part_s, int32_t persistent, moonbit_string_t url_s) {
  NSString *partition = mb_ns_from_string(part_s) ?: @"";
  NSString *url = mb_ns_from_string(url_s) ?: @"";
  BOOL is_https = NO;
  NSString *req_host = nil, *req_path = nil;
  if (!browser_partition_ok(partition) || !apple_cookie_parse_url(url, &is_https, &req_host, &req_path)) return 0;
  int32_t req_id = apple_cookie_alloc_req();
  BOOL want_persistent = (persistent != 0) && partition.length > 0;
  NSUInteger drop_gen = browser_drop_gen_of(partition);
  apple_cookie_enqueue(partition, want_persistent, ^(dispatch_block_t done) {
    apple_cookie_read_store_async(
        partition, want_persistent, drop_gen, done,
        ^(WKWebsiteDataStore *store) {
          [store.httpCookieStore getAllCookies:^(NSArray<NSHTTPCookie *> *cookies) {
            dispatch_async(dispatch_get_main_queue(), ^{
              if (browser_drop_gen_of(partition) != drop_gen || (want_persistent && browser_being_deleted(partition))) {
                apple_cookie_post_for_url_err(req_id, @"partition dropped");
                done();
                return;
              }
              double now_sec = [NSDate date].timeIntervalSince1970;
              NSMutableArray *out = [NSMutableArray array];
              for (NSHTTPCookie *c in cookies) {
                if (!apple_cookie_matches_url(c, is_https, req_host, req_path, now_sec)) continue;
                NSString *dom = c.domain ?: @"";
                NSString *path = c.path.length ? c.path : @"/";
                double exp = c.expiresDate ? c.expiresDate.timeIntervalSince1970 : 0.0;
                if (!isfinite(exp) || exp < 0.0) exp = 0.0;
                NSString *ss = apple_cookie_same_site_str(c);
                // WKHTTPCookieStore normalizes unset sameSitePolicy (nil) to @"none" even for non-Secure
                // cookies; report non-Secure @"none" as @"unspecified" so callers can pass results straight
                // back to browser_set_cookies_async without tripping SameSite=None requires Secure.
                if (!c.isSecure && [ss isEqualToString:@"none"]) ss = @"unspecified";
                [out addObject:@{
                  @"name" : c.name ?: @"",
                  @"value" : c.value ?: @"",
                  @"domain" : dom,
                  @"path" : path,
                  @"hostOnly" : (![dom hasPrefix:@"."]) ? @YES : @NO,
                  @"secure" : c.isSecure ? @YES : @NO,
                  @"httpOnly" : c.isHTTPOnly ? @YES : @NO,
                  @"expires" : @(exp),
                  @"sameSite" : ss,
                }];
              }
              apple_cookie_post_for_url_ok(req_id, out);
              done();
            });
          }];
        },
        ^{ apple_cookie_post_for_url_ok(req_id, @[]); },
        ^(NSString *err) { apple_cookie_post_for_url_err(req_id, err); });
  });
  return req_id;
}

int32_t mb_host_browser_set_cookies_async(moonbit_string_t part_s, int32_t persistent, int32_t skip_existing,
                                          moonbit_string_t json_s) {
  NSString *partition = mb_ns_from_string(part_s) ?: @"";
  if (!browser_partition_ok(partition)) return 0;
  NSString *json = mb_ns_from_string(json_s) ?: @"";
  NSData *data = [json dataUsingEncoding:NSUTF8StringEncoding];
  id parsed = data ? [NSJSONSerialization JSONObjectWithData:data options:0 error:nil] : nil;
  if (![parsed isKindOfClass:NSArray.class]) return 0;
  NSArray *items = (NSArray *)parsed;

  int32_t req_id = apple_cookie_alloc_req();
  BOOL want_persistent = (persistent != 0) && partition.length > 0;
  NSUInteger drop_gen = browser_drop_gen_of(partition);

  NSUInteger count = items.count;
  NSMutableArray *results = [NSMutableArray arrayWithCapacity:count];
  NSMutableArray *to_write_idx = [NSMutableArray array];
  NSMutableArray<NSHTTPCookie *> *to_write_cookies = [NSMutableArray array];
  NSMutableArray<NSString *> *to_write_keys = [NSMutableArray array];
  int32_t initial_failed_cnt = 0;

  for (NSUInteger i = 0; i < count; i++) {
    id raw = items[i];
    if (![raw isKindOfClass:NSDictionary.class]) {
      initial_failed_cnt++;
      [results addObject:[@{
        @"i" : @((int32_t)i),
        @"name" : @"",
        @"domain" : @"",
        @"path" : @"/",
        @"status" : @"failed",
        @"error" : @"cookie entry is not an object",
      } mutableCopy]];
      continue;
    }
    NSDictionary *d = (NSDictionary *)raw;
    int32_t idx = [d[@"i"] isKindOfClass:NSNumber.class] ? [d[@"i"] intValue] : (int32_t)i;
    NSString *name = [d[@"name"] isKindOfClass:NSString.class] ? (NSString *)d[@"name"] : @"";
    NSString *dom = [d[@"domain"] isKindOfClass:NSString.class] ? (NSString *)d[@"domain"] : @"";
    NSString *path = [d[@"path"] isKindOfClass:NSString.class] && ((NSString *)d[@"path"]).length ? (NSString *)d[@"path"] : @"/";
    id pre_err = d[@"err"];
    if ([pre_err isKindOfClass:NSString.class] && ((NSString *)pre_err).length > 0) {
      initial_failed_cnt++;
      [results addObject:[@{
        @"i" : @(idx),
        @"name" : name,
        @"domain" : dom,
        @"path" : path,
        @"status" : @"failed",
        @"error" : (NSString *)pre_err,
      } mutableCopy]];
      continue;
    }
    NSString *cerr = nil;
    NSHTTPCookie *ck = apple_cookie_from_dict(d, &cerr);
    if (!ck) {
      initial_failed_cnt++;
      [results addObject:[@{
        @"i" : @(idx),
        @"name" : name,
        @"domain" : dom,
        @"path" : path,
        @"status" : @"failed",
        @"error" : cerr ?: @"invalid cookie",
      } mutableCopy]];
      continue;
    }
    [results addObject:[@{
      @"i" : @(idx),
      @"name" : name,
      @"domain" : dom,
      @"path" : path,
      @"status" : @"written",
      @"error" : @"",
    } mutableCopy]];
    [to_write_idx addObject:@(i)];
    [to_write_cookies addObject:ck];
    [to_write_keys addObject:apple_cookie_slot_key(dom, path, name)];
  }

  apple_cookie_enqueue(partition, want_persistent, ^(dispatch_block_t done) {
    if (browser_drop_gen_of(partition) != drop_gen) {
      apple_cookie_post_set_result(req_id, NO, @"partition dropped", 0, 0, 0, @[]);
      done();
      return;
    }
    NSString *open_err = nil;
    WKWebsiteDataStore *store = apple_cookie_open_store(partition, want_persistent, &open_err);
    if (!store) {
      apple_cookie_post_set_result(req_id, NO, open_err, 0, 0, 0, @[]);
      done();
      return;
    }
    WKHTTPCookieStore *cs = store.httpCookieStore;
    void (^do_write)(NSSet<NSString *> *existing) = ^(NSSet<NSString *> *existing) {
      if (browser_drop_gen_of(partition) != drop_gen || (want_persistent && browser_being_deleted(partition))) {
        apple_cookie_post_set_result(req_id, NO, @"partition dropped", 0, 0, 0, @[]);
        done();
        return;
      }
      NSMutableArray<NSHTTPCookie *> *pending_ck = [NSMutableArray array];
      int32_t skipped_cnt = 0;
      for (NSUInteger j = 0; j < to_write_cookies.count; j++) {
        NSUInteger pos = [to_write_idx[j] unsignedIntegerValue];
        if (existing && [existing containsObject:to_write_keys[j]]) {
          results[pos][@"status"] = @"skipped";
          skipped_cnt++;
        } else {
          [pending_ck addObject:to_write_cookies[j]];
        }
      }
      if (pending_ck.count == 0) {
        apple_cookie_post_set_result(req_id, YES, @"", 0, skipped_cnt, initial_failed_cnt, results);
        done();
        return;
      }
      __block NSUInteger remaining = pending_ck.count;
      __block int32_t written_cnt = 0;
      __block BOOL done_sent = NO;
      for (NSUInteger j = 0; j < pending_ck.count; j++) {
        NSHTTPCookie *ck = pending_ck[j];
        [cs setCookie:ck completionHandler:^{
          dispatch_async(dispatch_get_main_queue(), ^{
            if (done_sent) return;
            written_cnt++;
            remaining--;
            if (remaining == 0) {
              done_sent = YES;
              if (browser_drop_gen_of(partition) != drop_gen || (want_persistent && browser_being_deleted(partition))) {
                apple_cookie_post_set_result(req_id, NO, @"partition dropped", 0, 0, 0, @[]);
                done();
                return;
              }
              apple_cookie_post_set_result(req_id, YES, @"", written_cnt, skipped_cnt, initial_failed_cnt, results);
              done();
            }
          });
        }];
      }
    };

    if (skip_existing != 0 && to_write_cookies.count > 0) {
      [cs getAllCookies:^(NSArray<NSHTTPCookie *> *existing_cookies) {
        dispatch_async(dispatch_get_main_queue(), ^{
          if (browser_drop_gen_of(partition) != drop_gen || (want_persistent && browser_being_deleted(partition))) {
            apple_cookie_post_set_result(req_id, NO, @"partition dropped", 0, 0, 0, @[]);
            done();
            return;
          }
          NSMutableSet<NSString *> *keys = [NSMutableSet setWithCapacity:existing_cookies.count];
          for (NSHTTPCookie *c in existing_cookies) {
            [keys addObject:apple_cookie_slot_key(c.domain, c.path, c.name)];
          }
          do_write(keys);
        });
      }];
    } else {
      do_write(nil);
    }
  });
  return req_id;
}

// A browser's `arg` (@hostapi.view_open kind 5) taken apart: its address (returned), its settings past a line break
// (ui's browser_settings: `partition`, `leave_zones`) in `partition` and `zones`; nil where they are not one JSON
// object and nothing after it, a partition not a string or with a control character in it, or zones not an array of
// strings (opened with none: what was asked cannot be kept, nor guessed).
// Whether `x` is a JSON true or false (NSJSONSerialization's: a CFBoolean), or not there.
static BOOL browser_flag_ok(id x) { return !x || (x == (id)kCFBooleanTrue || x == (id)kCFBooleanFalse); }

// Whether `s` is printable ASCII (0x20..0x7E) at most 256 bytes (browser_settings.h's mb_bs_ua_app_ok).
static BOOL browser_ua_app_ok(NSString *s) {
  if (!s || s.length > 256) return NO;
  for (NSUInteger i = 0; i < s.length; i++) {
    unichar c = [s characterAtIndex:i];
    if (c < 0x20 || c >= 0x7f) return NO;
  }
  return YES;
}

// What a browser asks beyond its partition and zones (browser_settings.h's mb_browser_opts, read as it reads them).
typedef struct {
  BOOL persistent, openTab, hover, download, downloadAsk, mediaAsk, dialogAsk, backgroundPlayback, muted, hasBg, hasBgP3,
      bridge;
  uint32_t bg;
  double bgP3[4];
  char userAgentApp[257];
} MBBrowserOpts;

static NSString *browser_arg(NSString *arg, NSString **partition, NSArray<NSString *> **zones, MBBrowserOpts *opts,
                             NSString **preload) {
  *partition = @"";
  *zones = @[];
  *preload = nil;
  memset(opts, 0, sizeof *opts);
  NSRange nl = [arg rangeOfString:@"\n"];
  if (nl.location == NSNotFound) return arg;
  NSData *d = [[arg substringFromIndex:NSMaxRange(nl)] dataUsingEncoding:NSUTF8StringEncoding];
  id o = d ? [NSJSONSerialization JSONObjectWithData:d options:0 error:nil] : nil;
  if (![o isKindOfClass:NSDictionary.class]) return nil;
  id p = o[@"partition"], zl = o[@"leave_zones"];
  if (p && (![p isKindOfClass:NSString.class] || !browser_partition_ok(p))) return nil;
  if (zl && ![zl isKindOfClass:NSArray.class]) return nil;
  NSMutableArray<NSString *> *zs = [NSMutableArray new];
  for (id z in (NSArray *)zl) {
    if (![z isKindOfClass:NSString.class]) return nil;
    if ([z length]) [zs addObject:z];
  }
  // (`persistent`, `open_tab`, `hover`, `download`, `media_ask` true or false; `bg` a whole number from 0 to
  // 0xFFFFFFFF, no fraction nor exponent: anything else refuses the view, as browser_settings.h has it)
  id keep = o[@"persistent"], tab = o[@"open_tab"], hover = o[@"hover"], dl = o[@"download"], ma = o[@"media_ask"], bg = o[@"bg"], ua = o[@"user_agent_app"];
  if (!browser_flag_ok(keep) || !browser_flag_ok(tab) || !browser_flag_ok(hover) || !browser_flag_ok(dl) || !browser_flag_ok(o[@"download_ask"]) || !browser_flag_ok(ma) ||
      !browser_flag_ok(o[@"dialog_ask"]) || !browser_flag_ok(o[@"background_playback"]) || !browser_flag_ok(o[@"muted"])) return nil;
  // (`bridge` true or false; `preload_b64` a string browser_bridge.h decodes: standard padded base64 of at most 256 KiB
  // of UTF-8 with no NUL in it, an empty one none)
  id br = o[@"bridge"], pb = o[@"preload_b64"];
  if (!browser_flag_ok(br)) return nil;
  NSString *pre = nil;
  if (pb) {
    if (![pb isKindOfClass:NSString.class]) return nil;
    char *bytes = NULL;
    size_t len = 0;
    const char *b64 = [(NSString *)pb UTF8String];
    if (!b64 || strlen(b64) != [(NSString *)pb lengthOfBytesUsingEncoding:NSUTF8StringEncoding] ||
        !mb_browser_preload_decode(b64, &bytes, &len))
      return nil;
    pre = len ? [[NSString alloc] initWithBytes:bytes length:len encoding:NSUTF8StringEncoding] : nil;
    free(bytes);
    if (len && !pre) return nil;
  }
  if (ua && (![ua isKindOfClass:NSString.class] || !browser_ua_app_ok(ua))) return nil;
  if (bg) {
    if (![bg isKindOfClass:NSNumber.class] || bg == (id)kCFBooleanTrue || bg == (id)kCFBooleanFalse) return nil;
    const char *t = [bg objCType];
    if (!t || t[0] == 'd' || t[0] == 'f') return nil;
    long long n = [bg longLongValue];
    if (n < 0 || n > 0xFFFFFFFFll) return nil;
    opts->hasBg = YES;
    opts->bg = (uint32_t)n;
  }
  id bgP3 = o[@"bg_p3"];
  if (bgP3 && [bgP3 isKindOfClass:NSArray.class] && [(NSArray *)bgP3 count] == 4) {
    BOOL okP3 = YES;
    for (int i = 0; i < 4; i++) {
      id item = ((NSArray *)bgP3)[(NSUInteger)i];
      if (![item isKindOfClass:NSNumber.class] || item == (id)kCFBooleanTrue || item == (id)kCFBooleanFalse) {
        okP3 = NO;
        break;
      }
      double v = [item doubleValue];
      if (!isfinite(v) || v < 0.0 || v > 1.0) {
        okP3 = NO;
        break;
      }
      opts->bgP3[i] = v;
    }
    if (okP3) opts->hasBgP3 = YES;
  }
  if (ua && [(NSString *)ua length]) {
    const char *utf8 = [(NSString *)ua UTF8String];
    if (!utf8 || strlen(utf8) > 256) return nil;
    memcpy(opts->userAgentApp, utf8, strlen(utf8) + 1);
  }
  if (p) *partition = p;
  *zones = zs;
  // (the default partition is never kept on the device)
  opts->persistent = [keep boolValue] && (*partition).length > 0;
  opts->openTab = [tab boolValue];
  opts->hover = [hover boolValue];
  opts->download = [dl boolValue];
  opts->downloadAsk = [o[@"download_ask"] boolValue];
  opts->dialogAsk = [o[@"dialog_ask"] boolValue];
  opts->backgroundPlayback = [o[@"background_playback"] boolValue];
  opts->muted = [o[@"muted"] boolValue];
  opts->mediaAsk = [ma boolValue];
  opts->bridge = [br boolValue];
  *preload = pre;
  return [arg substringToIndex:nl.location];
}

static NSArray<NSString *> *browser_watched(void) {
  if (@available(macOS 13.0, iOS 16.0, *)) {
    return @[ @"title", @"URL", @"canGoBack", @"canGoForward", @"loading", @"estimatedProgress", @"fullscreenState" ];
  }
  return @[ @"title", @"URL", @"canGoBack", @"canGoForward", @"loading", @"estimatedProgress" ];
}

int32_t mb_host_browser_caps(void) {
  int32_t caps = 4;  // background_playback skips in-app hide suspend/mute on Apple (OS app-backgrounding still applies on iOS)
#if TARGET_OS_OSX
  caps |= 1;  // focus events via NSWindow firstResponder KVO + key notifications
  if (wk_supports_set_page_muted()) caps |= 8;
  if (wk_supports_is_playing_audio()) caps |= 16;
#endif
  if (@available(macOS 13.0, iOS 16.0, *)) {
    caps |= 2;  // fullscreenState KVO
  }
  return caps;
}


// A web view's backing in its colour (bgRgba, or Display P3 when hasBgP3): shown where alpha > 0, else hidden.
static void sync_bg_view(MBNative *v) {
  if (!v.bg) return;
  uint32_t rgba = v.bgRgba;
  CGFloat r = v.hasBgP3 ? (CGFloat)v.bgP3R : (rgba >> 24 & 255) / 255.0;
  CGFloat g = v.hasBgP3 ? (CGFloat)v.bgP3G : (rgba >> 16 & 255) / 255.0;
  CGFloat b = v.hasBgP3 ? (CGFloat)v.bgP3B : (rgba >> 8 & 255) / 255.0;
  CGFloat a = v.hasBgP3 ? (CGFloat)v.bgP3A : (rgba & 255) / 255.0;
  BOOL clear = v.hasBgP3 ? (v.bgP3A <= 0.0) : ((rgba & 255) == 0);
  [CATransaction begin];
  [CATransaction setDisableActions:YES];
#if TARGET_OS_OSX
  if (clear) {
    v.bg.layer.backgroundColor = NULL;
    v.bg.hidden = YES;
  } else {
    NSColor *col = v.hasBgP3 ? [NSColor colorWithDisplayP3Red:r green:g blue:b alpha:a]
                             : [NSColor colorWithSRGBRed:r green:g blue:b alpha:a];
    v.bg.layer.backgroundColor = col.CGColor;
    v.bg.hidden = NO;
  }
#else
  if (clear) {
    v.bg.backgroundColor = nil;
    v.bg.hidden = YES;
  } else {
    v.bg.backgroundColor = v.hasBgP3 ? [UIColor colorWithDisplayP3Red:r green:g blue:b alpha:a]
                                     : [UIColor colorWithRed:r green:g blue:b alpha:a];
    v.bg.hidden = NO;
  }
#endif
  [CATransaction commit];
}

// A browser's background (0xRRGGBBAA, with optional Display P3 channels): what its web view shows before and around
// its page (its under-page area; on iOS its own and its scroll view's too), white where it was given none.
static void browser_set_background_ex(MBNative *v, uint32_t rgba, BOOL hasP3, double pr, double pg, double pb, double pa) {
  v.bgRgba = rgba;
  v.hasBgP3 = hasP3;
  v.bgP3R = pr;
  v.bgP3G = pg;
  v.bgP3B = pb;
  v.bgP3A = pa;
  CGFloat r = hasP3 ? (CGFloat)pr : (rgba >> 24 & 255) / 255.0;
  CGFloat g = hasP3 ? (CGFloat)pg : (rgba >> 16 & 255) / 255.0;
  CGFloat b = hasP3 ? (CGFloat)pb : (rgba >> 8 & 255) / 255.0;
  CGFloat a = hasP3 ? (CGFloat)pa : (rgba & 255) / 255.0;
#if TARGET_OS_OSX
  if (@available(macOS 12.0, *)) {
    v.web.underPageBackgroundColor = hasP3 ? [NSColor colorWithDisplayP3Red:r green:g blue:b alpha:a]
                                           : [NSColor colorWithSRGBRed:r green:g blue:b alpha:a];
  }
#else
  UIColor *c = hasP3 ? [UIColor colorWithDisplayP3Red:r green:g blue:b alpha:a]
                     : [UIColor colorWithRed:r green:g blue:b alpha:a];
  v.web.opaque = a >= 1;
  v.web.backgroundColor = c;
  v.web.scrollView.backgroundColor = c;
  if (@available(iOS 15.0, *)) v.web.underPageBackgroundColor = c;
#endif
  sync_bg_view(v);
}

static void browser_set_background(MBNative *v, uint32_t rgba) {
  browser_set_background_ex(v, rgba, NO, 0.0, 0.0, 0.0, 0.0);
}

static MBNative *open_browser(int32_t vid, NSString *arg) {
  NSString *partition = nil;
  NSArray<NSString *> *zones = nil;
  MBBrowserOpts opts;
  NSString *preload = nil;
  NSString *url = browser_arg(arg, &partition, &zones, &opts, &preload);
  if (!url) {
    vlog(@"view %d: browser refused its settings", vid);
    return nil;
  }
  NSURL *u = [NSURL URLWithString:url];
  if (!browser_addr_ok(url)) {
    vlog(@"view %d: browser refused its first address (%@)", vid, u.scheme ?: @"none");
    return nil;
  }
  MBNative *v = [MBNative new];
  // (no page_config: nothing of the app's in its page by default: no message handler, no script of the host's, no
  // audio hook; a bridge only where the app asked for one, and no audio hook even then)
  WKWebViewConfiguration *c = [WKWebViewConfiguration new];
  if (opts.bridge) {
    MBPageSays *h = [MBPageSays new];
    h.view = v;
    [c.userContentController addScriptMessageHandler:h name:@"invar"];
    [c.userContentController addUserScript:[[WKUserScript alloc] initWithSource:kHostScript
                                                                  injectionTime:WKUserScriptInjectionTimeAtDocumentStart
                                                               forMainFrameOnly:NO]];
  }
  // (its preload after the host's script, before any of its page's own, in every frame: it may keep invarHost.post
  // for itself and take window.invarHost away)
  if (preload.length) {
    [c.userContentController addUserScript:[[WKUserScript alloc]
                                                 initWithSource:preload
                                                                  injectionTime:WKUserScriptInjectionTimeAtDocumentStart
                                                               forMainFrameOnly:NO]];
  }
  v.browserBridge = opts.bridge;
  v.browserBridged = opts.bridge || preload.length > 0;
  // (a partition being deleted from the device: the run's store of it, never the one being deleted)
  BOOL keep = opts.persistent && partition.length && !browser_being_deleted(partition);
  if (opts.persistent && !keep) vlog(@"view %d: browser kept for the run alone (its partition being deleted)", vid);
  c.websiteDataStore = browser_store(partition, keep);
  c.defaultWebpagePreferences.allowsContentJavaScript = YES;
  c.preferences.javaScriptCanOpenWindowsAutomatically = NO;
  if (@available(macOS 12.3, iOS 15.4, *)) {
    c.preferences.elementFullscreenEnabled = YES;
  }
  if (opts.userAgentApp[0]) {
    c.applicationNameForUserAgent = [NSString stringWithUTF8String:opts.userAgentApp];
  }
#if TARGET_OS_IOS
  c.allowsInlineMediaPlayback = YES;
#endif
  v.scripts = [NSMutableArray new];
  v.said = [NSMutableArray new];
  v.touchMode = @"all";
  v.headWaitMs = 60000;
  v.scale = 1;
  v.pageError = @"";
  v.pageErrorKind = 0;
  v.committedURL = @"";
  v.loadAsked = YES;
  v.pageIcon = @"";
  v.partition = partition;
  v.zones = zones;
  v.persistent = keep;
  v.openTab = opts.openTab;
  v.downloadTold = opts.download;
#if TARGET_OS_OSX
  if (opts.downloadAsk) v.downloads = [NSMutableDictionary new];
#endif
  v.dialogAsk = opts.dialogAsk;
  v.backgroundPlayback = opts.backgroundPlayback;
  v.userMuted = opts.muted;
  v.mediaAsk = opts.mediaAsk;
  v.mediaAsks = [NSMutableDictionary new];
  WKWebView *wv = [[WKWebView alloc] initWithFrame:CGRectZero configuration:c];
  wv.navigationDelegate = v;
  wv.UIDelegate = v;
  // (a trackpad's two-finger swipe, an edge swipe on iOS: back and forward in its own history, as a browser has them)
  wv.allowsBackForwardNavigationGestures = YES;
#if TARGET_OS_IOS
  wv.scrollView.contentInsetAdjustmentBehavior = UIScrollViewContentInsetAdjustmentNever;
#endif
  v.web = wv;
  // Apply initial app mute before the first navigation so frame 0 cannot leak audio.
  set_page_muted(wv, v.userMuted);
  v.effectiveMuted = v.userMuted;
  // (its background, before its first page is drawn: the app's where it gave one, else white)
  browser_set_background_ex(v, opts.hasBg ? opts.bg : 0xFFFFFFFFu, opts.hasBgP3,
                            opts.bgP3[0], opts.bgP3[1], opts.bgP3[2], opts.bgP3[3]);
  for (NSString *k in browser_watched()) [wv addObserver:v forKeyPath:k options:0 context:kBrowser];
  v.browserWatched = YES;
#if TARGET_OS_OSX
  if (wk_supports_is_playing_audio()) {
    [wv addObserver:v forKeyPath:@"_isPlayingAudio" options:0 context:kBrowserAudio];
    v.audioPlayingWatched = YES;
    v.audioPlaying = wk_is_playing_audio(wv);
  }
#endif
  v.content = wv;
  [wv loadRequest:[NSURLRequest requestWithURL:u]];
  vlog(@"view %d: open browser at %@://%@", vid, u.scheme, u.host);
  return v;
}

// A stream's picture (kind 4, `sid` its stream's id: @hostapi.stream_layers): a layer whose contents are the frame the
// app shows (its decoded IOSurface, apple_stream.m), stretched to the rect the app gives; ready at once.
static MBNative *open_stream_view(int32_t vid, int32_t sid) {
  MBNative *v = [MBNative new];
  MBStreamView *sv = [[MBStreamView alloc] initWithFrame:CGRectZero];
#if TARGET_OS_IOS
  sv.userInteractionEnabled = NO;
#endif
  CALayer *layer = sv.layer;
  layer.contentsGravity = kCAGravityResize;  // the app gives the picture's own rect
  layer.backgroundColor = black_color();
  v.content = sv;
  v.streamSid = sid;
  mb_stream_attach_layer(sid, layer);
  vlog(@"view %d: open stream %d's layer", vid, sid);
  // (told as the app has its ticket: after it opened it)
  dispatch_async(dispatch_get_main_queue(), ^{
    if (!v.closed) [v tell:1];
  });
  return v;
}

#if MB_CAMERA
#import "apple_camera.h"
#endif

static BOOL is_page(MBNative *v) { return v.kind == 2 || v.kind == 3 || v.kind == 5; }

#if TARGET_OS_IOS
// A finger touching down on a page (iOS): noted on it (lastInputMs), as a person's own input, and told with what it
// says next (`input_age_ms`). It never recognizes anything, holds no touch back and cancels none: the page and the
// app have every touch as before. UIKit's touches alone come here, none a page's script makes.
@interface MBInputNote : UIGestureRecognizer
@property(nonatomic, weak) MBNative *page;
@end
@implementation MBInputNote
- (void)touchesBegan:(NSSet<UITouch *> *)touches withEvent:(UIEvent *)event {
  MBNative *v = self.page;
  if (v && !v.closed) {
    v.lastInputMs = CACurrentMediaTime() * 1000.0;
    v.hasInput = YES;
  }
  self.state = UIGestureRecognizerStateFailed;
}
- (BOOL)canPreventGestureRecognizer:(UIGestureRecognizer *)g {
  (void)g;
  return NO;
}
- (BOOL)canBePreventedByGestureRecognizer:(UIGestureRecognizer *)g {
  (void)g;
  return NO;
}
@end
#endif

static void set_page_muted(WKWebView *wv, BOOL muted) {
#if TARGET_OS_OSX
  if (!wv) return;
  SEL sel = NSSelectorFromString(@"_setPageMuted:");
  if ([wv respondsToSelector:sel]) {
    ((void (*)(id, SEL, NSUInteger))objc_msgSend)(wv, sel, muted ? 1 : 0);
  }
#else
  (void)wv;
  (void)muted;
#endif
}

static void set_page_ignores_mouse_move(MBNative *v, BOOL ignore) {
#if TARGET_OS_OSX
  if (!v || !v.web || v.ignoringMouseMove == ignore) return;
  if (ignore && !v.closed && v.shown && NSEvent.pressedMouseButtons != 0) return;
  v.ignoringMouseMove = ignore;
  SEL sel = NSSelectorFromString(@"_setIgnoresMouseMoveEvents:");
  if ([v.web respondsToSelector:sel]) {
    ((void (*)(id, SEL, BOOL))objc_msgSend)(v.web, sel, ignore);
  }
#else
  (void)v;
  (void)ignore;
#endif
}

// A page the app has put away (not placed yet, placed not shown, or its window closed) is muted, its media and its own
// audio stopped, unless it asked to play on (`background_playback`). One only out of sight with its window (minimized,
// hidden, covered, the app hidden) plays on, as a browser's does: WebKit sees by itself that its view is not on the
// screen, and stops its drawing and slows its timers.
static void sync_page_media(MBNative *v) {
  if (!v || !is_page(v) || !v.web) return;
  BOOL putAway = !v.shown || !v.placed || v.wid < 0;
  BOOL suspend = v.closed || (!v.backgroundPlayback && putAway);
  BOOL muted = suspend || v.userMuted;
  if (v.effectiveMuted != muted) {
    v.effectiveMuted = muted;
    set_page_muted(v.web, muted);
  }
  if (v.mediaSuspended == suspend) return;
  v.mediaSuspended = suspend;
  if (@available(macOS 12.0, iOS 15.0, *)) {
    [v.web setAllMediaPlaybackSuspended:suspend completionHandler:nil];
  }
  if (v.there) {
    eval_page_audio(v, suspend ? @"suspend" : @"resume");
  }
}

#if TARGET_OS_OSX
static void leave_page_hover(MBNative *v, NSEvent *srcEvent) {
  if (!v || !is_page(v) || !v.pageHovered) return;
  v.pageHovered = NO;
  WKWebView *wv = v.web;
  if (!wv) return;
  NSInteger winNum = srcEvent ? srcEvent.windowNumber : (wv.window ? wv.window.windowNumber : 0);
  NSTimeInterval ts = srcEvent ? srcEvent.timestamp : 0;
  for (NSTrackingArea *ta in [wv.trackingAreas copy]) {
    if (ta.owner && [ta.owner respondsToSelector:@selector(mouseExited:)]) {
      NSEvent *ev = [NSEvent enterExitEventWithType:NSEventTypeMouseExited
                                           location:NSMakePoint(-1, -1)
                                      modifierFlags:0
                                          timestamp:ts
                                       windowNumber:winNum
                                            context:nil
                                        eventNumber:0
                                     trackingNumber:0
                                           userData:NULL];
      [ta.owner mouseExited:ev];
    }
  }
}

static void resign_page_focus(MBNative *v) {
  NSWindow *w = v.box.window;
  if (!w) return;
  NSResponder *fr = w.firstResponder;
  if ([fr isKindOfClass:NSView.class] && [(NSView *)fr isDescendantOf:v.box]) {
    NSView *canvas = nil;
    for (NSView *sib in w.contentView.subviews) {
      if (sib != v.box.superview && sib.acceptsFirstResponder) {
        canvas = sib;
        break;
      }
    }
    [w makeFirstResponder:canvas];
  }
}

static void sync_hover_for_window(int wid);
#endif

static void detach_views_of_window(int wid) {
  for (MBNative *v in views.allValues) {
    if (v.closed || v.wid != wid) continue;
    if (is_page(v)) {
#if TARGET_OS_OSX
      if (@available(macOS 11.3, *)) {
        for (MBBrowserDownload *x in v.downloads.allValues) [x cancel];
      }
      leave_page_hover(v, nil);
      resign_page_focus(v);
      set_page_ignores_mouse_move(v, YES);
#endif
      v.box.hidden = YES;
      if (v.box.superview) [v.box removeFromSuperview];
      v.wid = -1;
#if TARGET_OS_OSX
      v.pendingFocus = NO;
      [v syncFocusWindow];
#endif
      sync_page_media(v);
    } else {
      // (a player's or a stream's box, too, not left behind in the root let go of)
      v.box.hidden = YES;
      if (v.box.superview) [v.box removeFromSuperview];
      v.wid = -1;
    }
  }
}

int32_t mb_host_view_open(int32_t kind, moonbit_string_t arg) {
#if MB_CAMERA
  if (kind < 1 || kind > 6) return 0;
#else
  if (kind < 1 || kind > 5) return 0;
#endif
  if (!views) views = [NSMutableDictionary new];
  NSString *a = mb_ns_from_string(arg);
  MBNative *v = kind == 1 ? open_video(next_vid + 1, a) : kind == 2 ? open_web(next_vid + 1, a)
              : kind == 3 ? open_site(next_vid + 1, a) : kind == 5 ? open_browser(next_vid + 1, a)
#if MB_CAMERA
              : kind == 6 ? open_camera(next_vid + 1, a)
#endif
                          : open_stream_view(next_vid + 1, a.intValue);
  if (!v) return 0;
  int32_t vid = ++next_vid;
  v.vid = vid;
  v.kind = kind;
  v.wid = -1;
  v.z = ++next_z;
  v.box = new_box();
  // (a web view's backing first, under its web view: its page's colour in its hole from its first frame)
  if (is_page(v)) {
    v.bg = new_bg_view();
    [v.box addSubview:v.bg];
#if TARGET_OS_IOS
    MBInputNote *note = [[MBInputNote alloc] initWithTarget:nil action:nil];
    note.page = v;
    note.cancelsTouchesInView = NO;
    note.delaysTouchesBegan = NO;
    note.delaysTouchesEnded = NO;
    [v.box addGestureRecognizer:note];
#endif
  }
  [v.box addSubview:v.content];
  sync_bg_view(v);
  v.box.hidden = YES;
  if (is_page(v)) {
    sync_page_media(v);
    set_page_ignores_mouse_move(v, YES);
  }
  views[@(vid)] = v;
  return vid;
}

// Its box put among the others' in root as its z says: under the lowest of those over it, else over them all.
static void stack_in(MBNative *v, PView *root) {
  if (!root) return;
  MBNative *over = nil;
  for (MBNative *o in views.allValues)
    if (o != v && o.box.superview == root && o.z > v.z && (!over || o.z < over.z)) over = o;
#if TARGET_OS_OSX
  [root addSubview:v.box positioned:over ? NSWindowBelow : NSWindowAbove relativeTo:over.box];
#else
  if (over) [root insertSubview:v.box belowSubview:over.box];
  else if (v.box.superview == root) [root bringSubviewToFront:v.box];
  else [root addSubview:v.box];
#endif
}

// (in the window drawing it now)
static void stack(MBNative *v) { stack_in(v, views_root); }

// A thumbnail asks for a frame before placing the player. WebKit only loads media in an attached view, so put it
// under every other native view and under the opaque canvas until the app places it (or closes it after the grab).
static void prime_webm_grab(MBNative *v) {
#if TARGET_OS_OSX
  if (!views_root || v.placed || v.box.superview || !v.webVideo) return;
  v.box.frame = CGRectMake(0, 0, 320, 240);
  v.content.frame = v.box.bounds;
  v.box.hidden = NO;
  [views_root addSubview:v.box positioned:NSWindowBelow relativeTo:nil];
  // (its window the one it was put in: closing that one before it is placed lets it go)
  v.wid = active_wid();
  v.webVideo.primed = YES;
#else
  (void)v;
#endif
}

// The corner's numbers, corner.sl's own (its scalar part as C).
#define MB_CORNER_SCALARS
#define float double
#define min fmin
#define max fmax
#define clamp(x, a, b) fmin(fmax(x, a), b)
#include "corner.sl"
#undef clamp
#undef max
#undef min
#undef float

// How far a corner of R (s smooth) eases into the edge along a side of half `ha`, the other `hc` (smooth.pion
// capsule_tail's weight; its share k of the room it needs in *k): as far as it has no room across.
static double ease_weight(double R, double s, double ha, double hc, double *k) {
  *k = R > 0 ? mb_capsule_room(ha, R) : 0;
  double tight = 1 - mb_smoothness(R, hc);
  return s >= 1 || *k <= 0 || tight <= 0 ? 0 : (1 - s) * tight;
}

static void corner_point(CGMutablePathRef p, double x, double y) {
  if (CGPathIsEmpty(p)) CGPathMoveToPoint(p, NULL, x, y);
  else CGPathAddLineToPoint(p, NULL, x, y);
}

// One corner of Invar's (packages/paint/src/smooth.pion, src/host/corner.sl mb_sd_corner) on path p: |x|^n + |y|^n = R^n about its
// centre (cx, cy), the quarter towards (sx, sy), from its end along x (`from_x`) or along y, as the hole's is drawn;
// a capsule's end eased into its long edges (hx, hy the box's half sides): each point of the round corner moved in
// across the edge as far as the ease says there, and on along the edge until the ease is done.
static void smooth_corner(CGMutablePathRef p, double r, double room, double hx, double hy, double cx, double cy,
                          double sx, double sy, BOOL from_x) {
  int circ = r < 0;
  double ar = circ ? -r : r;
  double s = circ ? 0 : mb_smoothness(ar, room);
  double R = fmin(ar * (1 + 0.25 * s), room), n = 2 + 0.8284271247461903 * s;
  double kx = 0, ky = 0;
  double wx = circ ? 0 : ease_weight(R, s, hx, hy, &kx), wy = circ ? 0 : ease_weight(R, s, hy, hx, &ky);
  const int steps = 24, on = 12;
  // (the way it goes: along the edge at x's end towards the corner, round it, along the edge at y's end away; or back)
  for (int part = 0; part < 3; part++) {
    int which = from_x ? part : 2 - part;
    for (int j = 0; j <= (which == 1 ? steps : on); j++) {
      double x, y;
      if (which == 1) {
        double t = (from_x ? j : steps - j) * M_PI_2 / steps;
        x = R * pow(fmax(0, cos(t)), 2 / n);
        y = R * pow(fmax(0, sin(t)), 2 / n);
        // (in across the edge it ends along: the end's point at the same place along it)
        double ux = 1 - x / R, uy = 1 - y / R;
        double ex = wx * mb_capsule_ease(ux, kx) * R, ey = wy * mb_capsule_ease(uy, ky) * R;
        x -= ey;
        y -= ex;
      } else if (which == 0) {
        // along the edge at x's end (the side running along y), from where the ease ends to the corner, or back
        if (wy <= 0) continue;
        double u = 1 + ky * (from_x ? 1 - (double)j / on : (double)j / on);
        x = R - wy * mb_capsule_ease(u, ky) * R;
        y = R - u * R;
      } else {
        if (wx <= 0) continue;
        double u = 1 + kx * (from_x ? (double)j / on : 1 - (double)j / on);
        x = R - u * R;
        y = R - wx * mb_capsule_ease(u, kx) * R;
      }
      corner_point(p, cx + sx * x, cy + sy * y);
    }
  }
}

// A view's corners round (a native view's content, as the hole the app paints for it; a frost, as its glass), each its
// own (top left, then round it), smooth as Invar's are (a circle's arc cut the page short of the hole along each corner,
// its ground showing in between): a mask of that shape on its layer, laid along the layer's y as it runs (a Mac's view
// not flipped: up).
static void round_layer(PView *c, double r0, double r1, double r2, double r3) {
  CALayer *l = c.layer;
  l.cornerRadius = 0;
  l.masksToBounds = NO;
  if (r0 == 0 && r1 == 0 && r2 == 0 && r3 == 0) {
    if ([l.mask isKindOfClass:CAShapeLayer.class]) l.mask = nil;
    return;
  }
  CGRect b = l.bounds;
  double w = b.size.width, h = b.size.height, most = fmin(w, h) / 2;
  // the corners at the layer's y 0 first (left, right), then those at its height (right, left)
  double a0 = r0, a1 = r1, a2 = r2, a3 = r3;
#if TARGET_OS_OSX
  NSPoint top = [c convertPointToLayer:NSMakePoint(0, c.isFlipped ? 0 : c.bounds.size.height)];
  if (top.y > h / 2) {
    a0 = r3; a1 = r2; a2 = r1; a3 = r0;
  }
#endif
  a0 = a0 < 0 ? -fmin(-a0, most) : fmin(a0, most);
  a1 = a1 < 0 ? -fmin(-a1, most) : fmin(a1, most);
  a2 = a2 < 0 ? -fmin(-a2, most) : fmin(a2, most);
  a3 = a3 < 0 ? -fmin(-a3, most) : fmin(a3, most);
  CGMutablePathRef p = CGPathCreateMutable();
  // (each corner about its centre its R in from both edges: round the box from the first's end along the left edge)
  double k[4] = {a0, a1, a2, a3};
  double R[4];
  for (int i = 0; i < 4; i++) {
    if (k[i] < 0) {
      R[i] = -k[i];
    } else {
      double s = k[i] <= 0 ? 0 : fmin(1, fmax(0, (most - k[i]) / (0.25 * k[i])));
      R[i] = fmin(k[i] * (1 + 0.25 * s), most);
    }
  }
  smooth_corner(p, a0, most, w / 2, h / 2, R[0], R[0], -1, -1, YES);
  smooth_corner(p, a1, most, w / 2, h / 2, w - R[1], R[1], 1, -1, NO);
  smooth_corner(p, a2, most, w / 2, h / 2, w - R[2], h - R[2], 1, 1, YES);
  smooth_corner(p, a3, most, w / 2, h / 2, R[3], h - R[3], -1, 1, NO);
  CGPathCloseSubpath(p);
  CAShapeLayer *m = [l.mask isKindOfClass:CAShapeLayer.class] ? (CAShapeLayer *)l.mask : [CAShapeLayer layer];
  m.frame = b;
  m.path = p;
  CGPathRelease(p);
  l.mask = m;
}

void mb_host_view_place(int32_t vid, double x, double y, double w, double h, double cx0, double cy0, double cx1,
                        double cy1, double r0, double r1, double r2, double r3, int32_t shown) {
  MBNative *v = views[@(vid)];
  if (!v) return;
  BOOL s = shown != 0;
  int wid = active_wid();
  // (where it is as it should be: a hidden page out of every root, else in the one in place; one placed before any
  // root was made is put in it now, though told the same)
  BOOL attached_ok =
#if TARGET_OS_OSX
      (is_page(v) && !s) ? (v.box.superview == nil) :
#endif
      (v.box.superview == views_root);
  if (v.placed && attached_ok && v.shown == s && v.wid == wid && v.x == x && v.y == y && v.w == w && v.h == h &&
      v.cx0 == cx0 && v.cy0 == cy0 && v.cx1 == cx1 && v.cy1 == cy1 && v.r0 == r0 && v.r1 == r1 && v.r2 == r2 &&
      v.r3 == r3)
    return;
  BOOL resized = !v.placed || v.w != w || v.h != h;
  int oldWid = v.wid;
  BOOL movedWin = v.placed && oldWid != wid;
  // (gone from the window it was in, its hole there gone with it)
  if (movedWin) mark_views_moved(oldWid);
  // (the same view, its web view kept: never made again as it moves between windows)
  if (oldWid != wid) vlog(@"view %d: to window %d from %d (web view %p)", vid, wid, oldWid, (__bridge void *)v.web);
  mark_views_moved(wid);
#if TARGET_OS_OSX
  if (is_page(v) && movedWin) {
    leave_page_hover(v, nil);
    resign_page_focus(v);
    set_page_ignores_mouse_move(v, YES);
  }
#endif
  v.placed = YES;
  v.shown = s;
  v.wid = wid;
  v.x = x; v.y = y; v.w = w; v.h = h;
  v.cx0 = cx0; v.cy0 = cy0; v.cx1 = cx1; v.cy1 = cy1;
  // Defer embedded frame, clip, and corner-mask writes while WebKit owns its system fullscreen window.
  if (v.kind == 5 && v.browserFullscreen) {
    v.r0 = r0; v.r1 = r1; v.r2 = r2; v.r3 = r3;
    v.fullscreenNeedsRestore = YES;
    return;
  }
  [CATransaction begin];
  [CATransaction setDisableActions:YES];
  if (is_page(v) && !s) {
#if TARGET_OS_OSX
    leave_page_hover(v, nil);
    resign_page_focus(v);
    set_page_ignores_mouse_move(v, YES);
    v.box.hidden = YES;
    if (v.box.superview) [v.box removeFromSuperview];
#else
    if (!v.box.superview || v.box.superview != views_root) stack(v);
    v.box.hidden = YES;
#endif
  } else {
    // (put in the window drawing it now: a stream's picture handed to a window of its own goes there with its frame)
    if (!v.box.superview || v.webVideo.primed || v.box.superview != views_root) {
      stack(v);
      v.webVideo.primed = NO;
    }
    v.box.hidden = !s;
  }
  v.box.frame = CGRectMake(cx0, cy0, fmax(0, cx1 - cx0), fmax(0, cy1 - cy0));
  v.content.frame = CGRectMake(x - cx0, y - cy0, fmax(0, w), fmax(0, h));
  if (v.bg) v.bg.frame = v.content.frame;
  if (v.scrubLayer) [v scrubLayout];
  // (a stream's pointer on its layer where it points on it now)
  if (v.kind == 4) mb_stream_layout(v.streamSid, fmax(0, w), fmax(0, h));
#if MB_CAMERA
  // (in a window now, whose orientation it follows)
  if (v.kind == 6) [v.camera followScene];
#endif
  // its corners round (as the hole the app paints for it): its own layer cut to them, what it holds with it
  if (r0 != 0 || r1 != 0 || r2 != 0 || r3 != 0 || v.r0 != 0 || v.r1 != 0 || v.r2 != 0 || v.r3 != 0) {
#if TARGET_OS_OSX
    v.content.wantsLayer = YES;
#endif
    round_layer(v.content, r0, r1, r2, r3);
    if (v.bg) round_layer(v.bg, r0, r1, r2, r3);
  }
  v.r0 = r0; v.r1 = r1; v.r2 = r2; v.r3 = r3;
  [CATransaction commit];
  if (is_page(v)) {
    sync_page_media(v);
#if TARGET_OS_OSX
    [v syncFocusWindow];
    if (s) sync_hover_for_window(v.wid);
    if (movedWin && oldWid >= 0) sync_hover_for_window(oldWid);
#endif
  }
  // where it is now, in device pixels: its content and its clip (scripts/host_contract.sh HOST views compares it with
  // what the app told: VIEWTOLD)
  if (s) {
#if TARGET_OS_OSX
    double px = views_root.window ? views_root.window.backingScaleFactor : NSScreen.mainScreen.backingScaleFactor;
#else
    double px = views_root.traitCollection.displayScale;
#endif
    CGRect b = v.box.frame, c = v.content.frame;
    // (its corners as put: the layer's, else its mask's, as told)
    BOOL masked = [v.content.layer.mask isKindOfClass:CAShapeLayer.class];
    double k0 = masked ? fabs(v.r0) : v.content.layer.cornerRadius, k1 = masked ? fabs(v.r1) : k0,
           k2 = masked ? fabs(v.r2) : k0, k3 = masked ? fabs(v.r3) : k0;
    vlog(@"VIEWAT %d %.4f %.4f %.4f %.4f %.4f %.4f %.4f %.4f %.4f %.4f %.4f %.4f %.4f", vid,
         (b.origin.x + c.origin.x) * px, (b.origin.y + c.origin.y) * px, c.size.width * px, c.size.height * px,
         b.origin.x * px, b.origin.y * px, (b.origin.x + b.size.width) * px, (b.origin.y + b.size.height) * px,
         fmax(fmax(k0, k1), fmax(k2, k3)) * px, k0 * px, k1 * px, k2 * px, k3 * px);
  }
  if (is_page(v)) {
    if (s && (resized || v.needsSnap)) {
      v.needsSnap = NO;
      [v refreshSnap];
    } else if (!s && resized) {
      v.needsSnap = YES;
    }
  }
}

#if TARGET_OS_IOS
// from apple_stream.m (apple_audio_session.h): the media views playing now are told to the one owner of the audio
// session, which sets it for the microphone, the stream sound and these together (a call on its own queue, never here).
// `done` runs here once the session lets the sound past the Ring/Silent switch.
void mb_audio_session_media(int audible, int running, void (^done)(void));

// Decided from the live views, not a count that an interruption can desync: playing (a view about to play counts),
// not failed; aloud when its volume is above 0.
static void media_session_post(MBNative *starting, void (^done)(void)) {
  int audible = 0, running = 0;
  for (MBNative *o in views.allValues) {
    if (o.kind != 1 || o.failed || o.item.status == AVPlayerItemStatusFailed) continue;
    if (o != starting && !o.playPending && o.player.rate <= 0) continue;
    running = 1;
    if (o.player.volume > 0) audible = 1;
  }
  mb_audio_session_media(audible, running, done);
}
static void media_session_sync(MBNative *starting) { media_session_post(starting, nil); }
static BOOL media_failed(MBNative *v) { return v.failed || v.item.status == AVPlayerItemStatusFailed; }
// the view plays once the session is ready (at once when it is); a pause, close or another play first drops it, and a
// view that failed plays no more (nothing is left waiting: it would be told as playing)
static void media_session_play(MBNative *v, void (^play)(void)) {
  NSUInteger gen = ++v.playGen;
  v.playPending = NO;
  if (media_failed(v)) return;
  v.playPending = YES;
  __weak MBNative *weak = v;
  media_session_post(v, ^{
    MBNative *s = weak;
    if (!s || s.closed || s.playGen != gen) return;
    s.playPending = NO;
    if (media_failed(s)) {
      [s stood];
      return;
    }
    play();
  });
}
// a player view that failed plays no more: a play waiting for the session is dropped, the player paused (its buffered
// sound not left running under a session let go), its claim let go
static void media_session_failed(MBNative *v) {
  if (v.kind != 1 || v.webVideo) return;
  v.playGen++;
  v.playPending = NO;
  [v.player pause];
  media_session_sync(nil);
}
#else
static void media_session_sync(MBNative *starting) { (void)starting; }
static void media_session_failed(MBNative *v) { (void)v; }
static void media_session_play(MBNative *v, void (^play)(void)) { (void)v; play(); }
#endif

void mb_host_view_close(int32_t vid) {
  MBNative *v = views[@(vid)];
  if (!v) return;
  [views removeObjectForKey:@(vid)];
  v.closed = YES;
#if TARGET_OS_OSX
  if (@available(macOS 11.3, *)) {
    for (MBBrowserDownload *x in v.downloads.allValues) [x cancel];
  }
#endif
  v.grabGen++;
  if (v.kind == 1) {
    if (v.webVideo) {
      [v.webVideo close];
    } else {
      v.playGen++;
      v.playPending = NO;
      [v stopObserving];
      [v.player pause];
      for (MBLoad *l in [v.loads copy]) [v end:l error:YES];
      [v.pending removeAllObjects];
      [v.taken removeAllObjects];
      [v.player replaceCurrentItemWithPlayerItem:nil];
      v.playerLayer.player = nil;
      media_session_sync(nil);  // (once its item is let go: the claim is read from the live views)
      vlog(@"view %d: closed (%.0f bytes read)", vid, v.answered);
    }
    v.scrubGen++;
    [v scrubHide];
    v.scrubFrames = nil;
    [v.fileCache close];
  } else if (v.kind == 4) {
    mb_stream_attach_layer(v.streamSid, nil);
    vlog(@"view %d: closed", vid);
#if MB_CAMERA
  } else if (v.kind == 6) {
    [v.camera close];
    vlog(@"view %d: closed", vid);
#endif
  } else {
#if TARGET_OS_OSX
    v.pendingFocus = NO;
    [v unwatchFocusWindow];
    leave_page_hover(v, nil);
    resign_page_focus(v);
    set_page_ignores_mouse_move(v, YES);
#endif
    if (@available(macOS 12.0, iOS 15.0, *)) {
      [v.web setAllMediaPlaybackSuspended:YES completionHandler:nil];
    }
    v.mediaSuspended = YES;
    v.effectiveMuted = YES;
    set_page_muted(v.web, YES);
    [v dismissDialogs:NO];
    eval_page_audio(v, @"close");
    [v.web stopLoading];
#if TARGET_OS_OSX
    if (v.audioPlayingWatched) {
      [v.web removeObserver:v forKeyPath:@"_isPlayingAudio" context:kBrowserAudio];
      v.audioPlayingWatched = NO;
    }
    v.audioPlaying = NO;
#endif
    if (v.browserWatched) {
      for (NSString *k in browser_watched()) [v.web removeObserver:v forKeyPath:k context:kBrowser];
      v.browserWatched = NO;
    }
    // (a browser's, a site's and a page's: its delegate let go of, nothing asked of it once closed)
    if (v.kind == 5 || v.kind == 3 || v.kind == 2) v.web.UIDelegate = nil;
    v.web.navigationDelegate = nil;
    [v.web.configuration.userContentController removeScriptMessageHandlerForName:@"invar"];
    [v.web loadHTMLString:@"" baseURL:nil];
    for (MBSiteReq *q in v.reqs.allValues) q.gone = YES;
    [v.reqs removeAllObjects];
    v.offlineWait = nil;
    [v denyPendingMediaNotify:NO];
    vlog(@"view %d: closed", vid);
    // (the last browser of a partition dropped while it was open: its store on the device deleted once its web view
    // has let go of it, the turn after)
    NSString *sid = v.kind == 5 && v.persistent ? browser_store_id(v.partition).UUIDString : nil;
    if (sid && [browser_deleting containsObject:sid] && !browser_kept_open_id(sid, v)) {
      dispatch_async(dispatch_get_main_queue(), ^{
        if ([browser_deleting containsObject:sid] && !browser_kept_open_id(sid, nil)) browser_store_delete_id(sid);
      });
    }
  }
  if (v.box.superview && !v.box.hidden) mark_views_moved(v.wid);
  [v.box removeFromSuperview];
  v.web = nil;
  v.content = nil;
  v.bg = nil;
}

void mb_host_view_control(int32_t vid, int32_t op, double value) {
  MBNative *v = views[@(vid)];
  if (v && is_page(v) && op == 21) {
    [v grabPage];
    return;
  }
  if (v && is_page(v) && op == 23) {
    if (v.stillState == 1) {
      v.grabGen++;
      v.stillState = 0;
    }
    return;
  }
  if (v && is_page(v) && op == 41) {
    if (v.closed) return;
    v.userMuted = value != 0.0;
    sync_page_media(v);
    return;
  }
  if (v && is_page(v) && op == 8) {
    // The page's own scale and the window's content zoom have already been composed by the UI.
    if (value > 0) {
      v.scale = value;
      if (@available(macOS 11.0, iOS 14.0, *)) v.web.pageZoom = value;
    }
    return;
  }
  if (v && (v.kind == 3 || v.kind == 5)) {
    switch (op) {
      case 5: if (v.web.canGoBack) [v asksLoad], [v.web goBack]; break;
      case 6: if (v.web.canGoForward) [v asksLoad], [v.web goForward]; break;
      case 7: [v asksLoad], [v.web reload]; break;
      case 12: [v.web stopLoading]; break;  // (its load stopped: what came of it stays)
      case 40:
        if (v.kind == 5 && !v.closed) {
          // (the app's own focus moved to something it draws: a request still queued is let go of)
          if (value != 0) {
            v.pendingFocus = NO;
            break;
          }
#if TARGET_OS_OSX
          for (MBNative *o in views.allValues) {
            if (o != v && o.kind == 5) o.pendingFocus = NO;
          }
#endif
          if (v.placed && (!v.shown || !win_visible(v.wid))) {
            v.pendingFocus = NO;
            break;
          }
#if TARGET_OS_OSX
          if (!v.placed || !v.box.window || !v.web) {
            v.pendingFocus = YES;
          } else if ([v browserIsVisibleNow]) {
            v.pendingFocus = NO;
            [v.box.window makeFirstResponder:v.web];
            [v syncBrowserFocus];
          }
#else
          if (v.placed && v.web && v.shown && win_visible(v.wid)) {
            [v.web becomeFirstResponder];
          }
#endif
        }
        break;
    }
    return;
  }
#if MB_CAMERA
  if (v && v.kind == 6) {
    camera_control(v, op, value);
    return;
  }
#endif
  if (!v || v.kind != 1) return;
  if (v.decidingCodec) {
    [v.codecControls addObject:@[@(op), @(value)]];
    if (op == 21 || op == 22) { v.still = nil; v.stillState = 1; }
    else if (op == 23 && v.stillState == 1) v.stillState = 0;
    return;
  }
  if (v.webVideo) {
    if (op == 21) prime_webm_grab(v);
    [v.webVideo control:op value:value];
    return;
  }
  switch (op) {
    case 1: {
      // played again from its end: from the start, as the Android host's player does
      double dur = [v durationMs];
      CMTime t = v.player.currentTime;
      double at = (v.seeking || v.chasing) ? (v.chasing ? v.chaseMs : v.seekMs)
                                           : (CMTIME_IS_NUMERIC(t) ? CMTimeGetSeconds(t) * 1000.0 : 0);
      if (dur > 0 && at >= dur - 50) [v seekTo:0 near:NO];
      // (a session not ready yet is set first, off the main thread: the Silent switch must not mute it)
      media_session_play(v, ^{
        // Starting at 1x and immediately changing to 2x can leave a paused VP9 track at the seek position.
        if (@available(macOS 13.0, iOS 16.0, *)) {
          v.player.defaultRate = (float)v.speed;
          [v.player play];
        } else {
          v.player.rate = (float)v.speed;
        }
        [v stood];
      });
      if (v.playPending) [v stood];  // (a play waiting for the session counts as playing: the app is told now)
      break;
    }
    case 2:
      v.playGen++;
      v.playPending = NO;
      [v.player pause];
      media_session_sync(nil);
      [v stood];
      break;
    case 3: [v seekTo:value]; break;
    case 11: [v seekTo:value near:YES]; break;
    // a finger on its timeline, or let go (NativeView::scrub): its seeks one at a time as ever, going back shown
    // from frames kept for it (apple_scrub.h)
    case 9: [v scrubOn:value > 0]; break;
    case 4:
      if (value <= 0) break;
      v.speed = value;
      if (v.player.rate > 0) v.player.rate = (float)value;
      break;
    // how loud, 0 to 1 (NativeView::volume)
    case 10:
      v.player.volume = (float)fmax(0.0, fmin(1.0, value));
      media_session_sync(nil);
      break;
    case 20: [v readFrames]; break;
    case 21: [v grabAt:value]; break;
    case 22: [v grabShown:value]; break;
    case 23:
      if (v.stillState == 1) {
        v.grabGen++;
        v.stillState = 0;
      }
      break;
  }
}

// A video's frames' times and a frame grabbed (native.pion `frames`, `grabbed`).
moonbit_string_t mb_host_view_text(int32_t vid, int32_t what) {
  MBNative *v = views[@(vid)];
  if (v && (is_page(v) || v.kind == 6) && what == 2) return mb_string_from_ns([NSString stringWithFormat:@"%d", v.stillState]);
  if (!v || v.kind != 1) return moonbit_make_string_raw(0);
  return mb_string_from_ns(what == 1 ? (v.frames ?: @"") : [NSString stringWithFormat:@"%d", v.stillState]);
}

int32_t mb_host_view_text_known(int32_t vid, int32_t what) {
  MBNative *v = views[@(vid)];
  if (v && (is_page(v) || v.kind == 6) && what == 2) return 1;
  if (!v || v.kind != 1) return 0;
  return what == 1 ? (v.frames != nil) : 1;
}

moonbit_bytes_t mb_host_view_still(int32_t vid) {
  MBNative *v = views[@(vid)];
  NSData *d = v.still ?: [NSData data];
  moonbit_bytes_t out = moonbit_make_bytes((int32_t)d.length, 0);
  memcpy(out, d.bytes, d.length);
  v.still = nil;
  if (v.stillState == 2) v.stillState = 0;
  return out;
}

// A camera's frame of brightness (@hostapi.view_luma), taken once: none while none is ready, nor on a Mac, which
// opens no camera view.
moonbit_bytes_t mb_host_view_luma(int32_t vid, int32_t *out_dims) {
  if (out_dims) out_dims[0] = out_dims[1] = 0;
#if MB_CAMERA
  MBCamera *c = views[@(vid)].camera;
  NSData *d = c.luma;
  if (d.length && out_dims) {
    c.luma = nil;
    out_dims[0] = c.lumaW;
    out_dims[1] = c.lumaH;
    moonbit_bytes_t out = moonbit_make_bytes((int32_t)d.length, 0);
    memcpy(out, d.bytes, d.length);
    return out;
  }
#else
  (void)vid;
#endif
  return moonbit_make_bytes(0, 0);
}

int32_t mb_host_view_info(int32_t vid, double *out) {
  for (int i = 0; i < 10; i++) out[i] = 0;
  out[0] = -1;
  MBNative *v = views[@(vid)];
  if (!v) return -1;
  if (v.kind == 3) {
    out[6] = v.loaded ? 1 : 0;
    return v.failed ? -1 : v.loaded ? 1 : 0;
  }
  // (a browser's page that failed is said by its state's error, the view still there for the next)
  if (v.kind == 5) {
    out[6] = v.loaded ? 1 : 0;
    return v.loaded || v.pageError.length ? 1 : 0;
  }
  if (v.kind == 4) return 1;
#if MB_CAMERA
  if (v.kind == 6) {
    out[3] = v.camera.width;
    out[4] = v.camera.height;
    out[6] = v.camera.state == 1 ? 1 : 0;
    out[7] = v.camera.mirrored;
    return v.camera.state;
  }
#endif
  if (v.kind == 2) {
    out[5] = v.htmlLen;
    out[6] = v.loaded ? 1 : 0;
    return v.failed ? -1 : v.loaded ? 1 : 0;
  }
  if (v.webVideo) return [v.webVideo info:out];
  if (v.decidingCodec) {
    out[5] = v.answered;
    return v.readFailed ? -1 : 0;
  }
  [v logState];
  AVPlayerItem *it = v.item;
  out[0] = [v durationMs];
  CMTime t = v.player.currentTime;
  out[1] = CMTIME_IS_NUMERIC(t) ? CMTimeGetSeconds(t) * 1000.0 : 0;
  // seeking (or a seek waiting for it to be ready): where it was last asked to go
  if (v.seeking || v.chasing) out[1] = v.chasing ? v.chaseMs : v.seekMs;
  // shown from the frames kept for a finger on its timeline: where they show
  if (v.scrubServed) out[1] = v.scrubShownMs;
  // (playing from the moment it is asked, while the audio session is set: a second tap pauses)
  out[2] = (v.player.rate > 0 || v.playPending) ? 1 : 0;
  CGSize s = it.presentationSize;
  out[3] = s.width;
  out[4] = s.height;
  out[5] = v.answered;
  out[6] = v.playerLayer.readyForDisplay ? 1 : 0;
  // buffering only while the player waits and a read of the app's bytes is under way: a seek within what the player
  // has already (a finger along the timeline over what has played) waits on its own decoding, not on the network; and
  // one playing what came (playWhatCame) goes on though it reckons it may not keep up (playbackLikelyToKeepUp), its
  // picture moving on, the next bytes read meanwhile: not buffering until it stops to wait for them
  BOOL waiting = v.player.timeControlStatus == AVPlayerTimeControlStatusWaitingToPlayAtSpecifiedRate;
  BOOL reading = v.pending.count > 0 || v.taken.count > 0;
  out[7] = (waiting && reading) ? 1 : 0;
  // how far on it has what it needs: the end of the loaded range the playhead is in
  double now = out[1];
  for (NSValue *r in it.loadedTimeRanges) {
    CMTimeRange tr = r.CMTimeRangeValue;
    double a = CMTimeGetSeconds(tr.start) * 1000.0, b = CMTimeGetSeconds(CMTimeRangeGetEnd(tr)) * 1000.0;
    if (a <= now + 1 && b > out[8]) out[8] = b;
  }
  // at its end and stopped there
  out[9] = (v.player.rate == 0 && out[0] > 0 && out[1] >= out[0] - 50) ? 1 : 0;
  if (v.failed || it.status == AVPlayerItemStatusFailed) return v.playerFailure ?: -1;
  return it.status == AVPlayerItemStatusReadyToPlay ? 1 : 0;
}

int32_t mb_host_view_read_next(int32_t vid, double *out) {
  MBNative *v = views[@(vid)];
  if (v.webVideo) return [v.webVideo readNext:out];
  if (v.lettingGo.count) {
    int32_t gone = v.lettingGo.firstObject.intValue;
    [v.lettingGo removeObjectAtIndex:0];
    return -gone;
  }
  while (v.pending.count) {
    MBRead *r = v.pending.firstObject;
    [v.pending removeObjectAtIndex:0];
    if (r.load.gone) continue;
    v.taken[@(r.rid)] = r;
    out[0] = (double)r.off;
    out[1] = (double)r.len;
    return r.rid;
  }
  return 0;
}

#if defined(INVAR_HOST_SELFTEST)
int32_t mb_host_video_test_seeking(int32_t vid) {
  MBNative *v = views[@(vid)];
  return v.seeking || v.chasing;
}

double mb_host_video_test_rate(int32_t vid) {
  MBNative *v = views[@(vid)];
  return v.webVideo ? [v.webVideo.state[@"rate"] doubleValue] : v.player.rate;
}

// The picture it shows now written as a PNG at `path`: 1 one of the frames kept for a finger on its timeline, 0 the
// player's, -1 none (apple_scrub.h).
int32_t mb_host_video_test_shown(int32_t vid, const char *path) {
  MBNative *v = views[@(vid)];
  CGImageRef img = [v copyFrame];
  if (!img) return -1;
  CGImageDestinationRef d = CGImageDestinationCreateWithURL(
      (__bridge CFURLRef)[NSURL fileURLWithPath:[NSString stringWithUTF8String:path]], CFSTR("public.png"), 1, NULL);
  if (d) {
    CGImageDestinationAddImage(d, img, NULL);
    CGImageDestinationFinalize(d);
    CFRelease(d);
  }
  CGImageRelease(img);
  return v.scrubServed ? 1 : 0;
}
#endif

void mb_host_view_read_answer(int32_t vid, int32_t req, moonbit_bytes_t data, double total, int32_t more) {
  MBNative *v = views[@(vid)];
  if (!v) return;
  if (v.webVideo) {
    [v.webVideo readAnswer:req data:(const uint8_t *)data length:Moonbit_array_length(data) total:total more:more != 0];
    return;
  }
  [v answer:req data:(const uint8_t *)data length:Moonbit_array_length(data) total:total more:more != 0];
}

// ---- a site's API ----

moonbit_string_t mb_host_view_site_next(int32_t vid) {
  MBNative *v = views[@(vid)];
  if (!v || !is_page(v) || v.said.count == 0) return mb_string_from_ns(@"");
  NSString *e = v.said.firstObject;
  [v.said removeObjectAtIndex:0];
  return mb_string_from_ns(e);
}

moonbit_bytes_t mb_host_view_site_body(int32_t vid, int32_t req) {
  MBNative *v = views[@(vid)];
  NSData *d = v.reqs[@(req)].body;
  moonbit_bytes_t out = moonbit_make_bytes((int32_t)d.length, 0);
  if (d.length) memcpy(out, d.bytes, d.length);
  return out;
}

void mb_host_view_site_head(int32_t vid, int32_t req, int32_t status, moonbit_string_t headers) {
  MBNative *v = views[@(vid)];
  MBSiteReq *q = v.reqs[@(req)];
  if (!q || q.gone || q.headed) return;
  q.headed = YES;
  NSData *d = [mb_ns_from_string(headers) dataUsingEncoding:NSUTF8StringEncoding];
  NSArray *a = d ? [NSJSONSerialization JSONObjectWithData:d options:0 error:nil] : nil;
  NSMutableDictionary *hs = [NSMutableDictionary new];
  for (NSArray *h in [a isKindOfClass:NSArray.class] ? a : @[]) {
    if (h.count != 2) continue;
    NSString *k = h[0], *val = h[1];
    hs[k] = hs[k] ? [NSString stringWithFormat:@"%@, %@", hs[k], val] : val;
  }
  NSHTTPURLResponse *r = [[NSHTTPURLResponse alloc] initWithURL:q.url statusCode:status HTTPVersion:@"HTTP/1.1"
                                                   headerFields:hs];
  [q.task didReceiveResponse:r];
}

void mb_host_view_site_chunk(int32_t vid, int32_t req, moonbit_bytes_t data) {
  MBNative *v = views[@(vid)];
  MBSiteReq *q = v.reqs[@(req)];
  if (!q || q.gone || !q.headed) return;
  [q.task didReceiveData:[NSData dataWithBytes:data length:Moonbit_array_length(data)]];
}

void mb_host_view_site_end(int32_t vid, int32_t req, moonbit_string_t error) {
  MBNative *v = views[@(vid)];
  MBSiteReq *q = v.reqs[@(req)];
  if (!q) return;
  [v.reqs removeObjectForKey:@(req)];
  if (q.gone) return;
  NSString *e = mb_ns_from_string(error);
  if (e.length == 0 && q.headed) {
    [q.task didFinish];
  } else if (!q.headed) {
    // no head: a page that says why, as the Android host's
    NSHTTPURLResponse *r = [[NSHTTPURLResponse alloc] initWithURL:q.url statusCode:502 HTTPVersion:@"HTTP/1.1"
                                                     headerFields:@{@"Content-Type" : @"text/plain; charset=utf-8"}];
    [q.task didReceiveResponse:r];
    [q.task didReceiveData:[(e.length ? e : @"no answer") dataUsingEncoding:NSUTF8StringEncoding]];
    [q.task didFinish];
  } else {
    [q.task didFailWithError:[NSError errorWithDomain:NSURLErrorDomain code:NSURLErrorNetworkConnectionLost
                                             userInfo:@{NSLocalizedDescriptionKey : e}]];
  }
}

moonbit_string_t mb_host_view_site_state(int32_t vid) {
  MBNative *v = views[@(vid)];
  if (v && v.kind == 5) {
    [v settleAddress];
    NSDictionary *st = @{
      @"path" : v.committedURL ?: @"",
      @"back" : @(v.web.canGoBack),
      @"forward" : @(v.web.canGoForward),
      @"loading" : @(v.web.isLoading),
      @"title" : v.web.title ?: @"",
      @"icon" : v.pageIcon ?: @"",
      @"error" : v.pageError ?: @"",
      @"error_kind" : browser_error_kind_str(v.pageErrorKind),
      @"progress" : @(v.web.estimatedProgress)
    };
    NSData *d = [NSJSONSerialization dataWithJSONObject:st options:0 error:nil];
    return mb_string_from_ns(d ? [[NSString alloc] initWithData:d encoding:NSUTF8StringEncoding] : @"");
  }
  if (!v || v.kind != 3) return mb_string_from_ns(@"");
  NSURL *u = v.web.URL;
  NSString *path = @"";
  if ([u.scheme isEqualToString:kSiteScheme]) {
    NSURLComponents *c = [NSURLComponents componentsWithURL:u resolvingAgainstBaseURL:NO];
    path = c.percentEncodedPath.length ? c.percentEncodedPath : @"/";
    if (c.percentEncodedQuery) path = [NSString stringWithFormat:@"%@?%@", path, c.percentEncodedQuery];
  } else if (u.absoluteString) {
    path = u.absoluteString;
  }
  NSDictionary *st = @{
    @"path" : path,
    @"back" : @(v.web.canGoBack),
    @"forward" : @(v.web.canGoForward),
    @"loading" : @(v.web.isLoading),
    @"title" : v.web.title ?: @""
  };
  NSData *d = [NSJSONSerialization dataWithJSONObject:st options:0 error:nil];
  return mb_string_from_ns(d ? [[NSString alloc] initWithData:d encoding:NSUTF8StringEncoding] : @"");
}

void mb_host_view_site_load(int32_t vid, moonbit_string_t path) {
  MBNative *v = views[@(vid)];
  if (v && v.kind == 5) {
    // (an http(s) address only, as the app checked: refused here too)
    NSString *s = mb_ns_from_string(path);
    NSURL *u = [NSURL URLWithString:s];
    if (browser_addr_ok(s)) {
      [v asksLoad];
      [v setBrowserError:@"" kind:0];
      [v.web loadRequest:[NSURLRequest requestWithURL:u]];
    } else {
      vlog(@"view %d: browser refused a load (%@)", vid, u.scheme ?: @"none");
    }
    return;
  }
  if (!v || v.kind != 3) return;
  NSString *p = mb_ns_from_string(path);
  site_go(v, [NSURL URLWithString:[NSString stringWithFormat:@"%@://svc%@", kSiteScheme, p.length ? p : @"/"]]);
}

// ---- for the canvas's view and the renderer ----

// What the app tells a view beyond its controls (host_native.pion view_tell): a script for its page, who takes a
// finger on it, a site's settings.
void mb_host_view_tell(int32_t vid, int32_t what, moonbit_string_t text) {
  MBNative *v = views[@(vid)];
  if (v && what == 5) {
    // raised over all the others (the app paints it after them), among its own window's: never taken into the one in
    // place now, nor put back once its window is gone
    v.z = ++next_z;
    if (v.wid >= 0 && v.wid < MB_WINS && views_roots[v.wid] && v.box.superview == views_roots[v.wid]) {
      [CATransaction begin];
      [CATransaction setDisableActions:YES];
      stack_in(v, views_roots[v.wid]);
      [CATransaction commit];
      mark_views_moved(v.wid);
#if TARGET_OS_OSX
      if (is_page(v) && v.shown) sync_hover_for_window(v.wid);
#endif
    }
    // how they are stacked, the lowest first (scripts/host_contract.sh HOST views: as the app told, VIEWSTACKTOLD)
    NSArray<MBNative *> *order = [views.allValues sortedArrayUsingComparator:^NSComparisonResult(MBNative *a, MBNative *b) {
      return a.z < b.z ? NSOrderedAscending : a.z > b.z ? NSOrderedDescending : NSOrderedSame;
    }];
    NSMutableString *line = [NSMutableString stringWithString:@"VIEWSTACK"];
    for (MBNative *o in order) [line appendFormat:@" %d", o.vid];
    vlog(@"%@", line);
    return;
  }
  if (!v || !is_page(v)) return;
  NSString *t = mb_ns_from_string(text);
  // (a browser's page runs nothing of the app's unless it asked for a bridge)
  if (what == 1 && ((v.kind == 5 && !v.browserBridged) || v.unbridged)) {
    vlog(@"view %d: browser refused a script", vid);
    return;
  }
  // a browser's background (0xRRGGBBAA in digits)
  if (what == 8) {
    // (digits alone, at most ten, within 0xFFFFFFFF: anything else changes nothing, as the other hosts read it)
    BOOL digits = t.length > 0 && t.length <= 10;
    for (NSUInteger i = 0; digits && i < t.length; i++) {
      unichar ch = [t characterAtIndex:i];
      digits = ch >= '0' && ch <= '9';
    }
    long long c = digits ? t.longLongValue : -1;
    if (v.kind == 5 && v.web && digits && c >= 0 && c <= 0xFFFFFFFFll) browser_set_background(v, (uint32_t)c);
    return;
  }
  // Optional Display P3 background channels ("r10,g10,b10,a8" integers in 0..1023 / 0..255,
  // locale-independent) paired with what == 8.
  if (what == 13) {
    if (v.kind == 5 && v.web) {
      int r10 = 0, g10 = 0, b10 = 0, a8 = 0;
      char extra = 0;
      if (sscanf(t.UTF8String, "%d,%d,%d,%d%c", &r10, &g10, &b10, &a8, &extra) == 4 &&
          r10 >= 0 && r10 <= 1023 && g10 >= 0 && g10 <= 1023 &&
          b10 >= 0 && b10 <= 1023 && a8 >= 0 && a8 <= 255) {
        browser_set_background_ex(v, v.bgRgba, YES, r10 / 1023.0, g10 / 1023.0, b10 / 1023.0, a8 / 255.0);
      }
    }
    return;
  }
  // a browser's find in its page ("f" or "b" then what to find; "" its end): WebKit's own find, nothing run in the
  // page (WKWebView's public API has no end to a find: its last match stays selected till the page is clicked)
  if (what == 9) {
    if (v.kind != 5 || !v.web || t.length < 2) return;
    if (@available(macOS 11.0, iOS 14.0, *)) {
      WKFindConfiguration *fc = [WKFindConfiguration new];
      fc.backwards = [t characterAtIndex:0] == 'b';
      fc.caseSensitive = NO;
      fc.wraps = YES;
      [v.web findString:[t substringFromIndex:1]
          withConfiguration:fc
          completionHandler:^(WKFindResult *r) {
            (void)r;
          }];
    }
    return;
  }
  if (what == 12) {
    int ask, accept;
    char *value;
    if (v.kind == 5 && !v.closed && mb_browser_dialog_answer_parse(t.UTF8String, &ask, &accept, &value)) {
      void (^finish)(NSString *) = v.dialogs[@(ask)];
      [v.dialogs removeObjectForKey:@(ask)];
      if (finish) finish(accept ? @(value) : nil);
      free(value);
    }
    return;
  }
  if (what == 11) {
#if TARGET_OS_OSX
    if (@available(macOS 11.3, *)) {
      const char *save;
      int ask = mb_dl_answer(t.UTF8String, &save);
      MBBrowserDownload *x = v.downloads[@(ask)];
      [x answer:save ? @(save) : nil];
    }
#endif
    return;
  }
  // a browser's or a site's media capture permission answer ("<ask>:1" grant, "<ask>:0" deny)
  if (what == 10) {
    int ask = 0, grant = 0;
    if ((v.kind == 5 || v.kind == 3) && !v.closed && mb_browser_media_answer_parse(t.UTF8String, &ask, &grant)) {
      void (^cb)(BOOL) = v.mediaAsks[@(ask)];
      if (cb) {
        [v.mediaAsks removeObjectForKey:@(ask)];
        cb(grant != 0);
      }
    }
    return;
  }
  if (what == 1) {
    [v.scripts addObject:t];
    [v runScripts];
  } else if (what == 2) {
    NSArray<NSString *> *p = [t componentsSeparatedByString:@" "];
    v.touchMode = p.firstObject ?: @"all";
    v.slop = p.count > 1 ? p[1].doubleValue : 0;
#if TARGET_OS_OSX
    if (v.shown) sync_hover_for_window(v.wid);
#endif
  } else if (what == 4) {
    NSMutableArray<NSNumber *> *r = [NSMutableArray array];
    if (t.length)
      for (NSString *s in [t componentsSeparatedByString:@" "]) [r addObject:@(s.doubleValue)];
    v.covers = r;
#if TARGET_OS_OSX
    if (v.shown) sync_hover_for_window(v.wid);
#endif
  } else if (what == 3) {
    NSDictionary *o = [NSJSONSerialization JSONObjectWithData:[t dataUsingEncoding:NSUTF8StringEncoding] options:0 error:nil];
    if ([o isKindOfClass:NSDictionary.class] && [o[@"head_wait_ms"] isKindOfClass:NSNumber.class])
      v.headWaitMs = [o[@"head_wait_ms"] doubleValue];
  }
}

// Whether the app draws something that takes a press over the view at the point (view_tell 4).
static BOOL covered_at(MBNative *v, double x, double y) {
  NSArray<NSNumber *> *r = v.covers;
  for (NSUInteger j = 0; j + 3 < r.count; j += 4)
    if (x >= r[j].doubleValue && x < r[j + 2].doubleValue && y >= r[j + 1].doubleValue && y < r[j + 3].doubleValue)
      return YES;
  return NO;
}

// The page's view a point is on (shown, placed, not under what the app draws over it that takes a press), or nil.
// (the one stacked over the others where several are)
static MBNative *page_at(double x, double y) {
  MBNative *top = nil;
  for (MBNative *v in views.allValues) {
    if (top && top.z > v.z) continue;
    if (!is_page(v) || !v.shown || !v.placed || v.box.superview != views_root || covered_at(v, x, y)) continue;
    double x0 = fmax(v.cx0, v.x), y0 = fmax(v.cy0, v.y);
    double x1 = fmin(v.cx1, v.x + v.w), y1 = fmin(v.cy1, v.y + v.h);
    if (x >= x0 && x < x1 && y >= y0 && y < y1) top = v;
  }
  return top;
}

// Who takes a finger (or the mouse) at a point over a page: its mode ("all", "through", "pinch", "vertical") and its
// slop, or NULL where no page is.
const char *mb_views_touch_at(double x, double y, double *slop) {
  if (!views || !views.count) return NULL;
  MBNative *v = page_at(x, y);
  if (!v) return NULL;
  if (slop) *slop = v.slop;
  return (v.touchMode ?: @"all").UTF8String;
}

int mb_views_pass_through(double x, double y) {
  if (!views || !views.count) return 0;
  for (MBNative *v in views.allValues) {
    if (!is_page(v) || !v.shown || !v.placed || v.box.superview != views_root) continue;
    // (a page that takes no finger: the canvas's)
    if ([v.touchMode isEqualToString:@"through"] || covered_at(v, x, y)) continue;
    double x0 = fmax(v.cx0, v.x), y0 = fmax(v.cy0, v.y);
    double x1 = fmin(v.cx1, v.x + v.w), y1 = fmin(v.cy1, v.y + v.h);
    if (x >= x0 && x < x1 && y >= y0 && y < y1) return 1;
  }
  return 0;
}

#if TARGET_OS_OSX
int mb_views_point_in_page(double x, double y) {
  if (!views || !views.count) return 0;
  for (MBNative *v in views.allValues) {
    if (!is_page(v) || !v.shown || !v.placed || v.box.superview != views_root) continue;
    double x0 = fmax(v.cx0, v.x), y0 = fmax(v.cy0, v.y);
    double x1 = fmin(v.cx1, v.x + v.w), y1 = fmin(v.cy1, v.y + v.h);
    if (x >= x0 && x < x1 && y >= y0 && y < y1) return 1;
  }
  return 0;
}

int mb_views_page_tracking(id ta) {
  if (!views || !views.count) return 0;
  if (!ta) return 0;
  for (MBNative *v in views.allValues) {
    if (!is_page(v) || v.closed || !v.web || v.box.superview != views_root) continue;
    if ([v.web.trackingAreas containsObject:ta]) return 1;
  }
  return 0;
}

int mb_views_owns_view(id view) {
  if (!views || !views.count) return 0;
  if (![view isKindOfClass:NSView.class]) return 0;
  NSView *nv = (NSView *)view;
  for (MBNative *v in views.allValues) {
    if (!is_page(v) || v.closed || !v.shown || v.box.superview != views_root) continue;
    if ([nv isDescendantOf:v.box]) return 1;
  }
  return 0;
}

// A person's own input on window `wid` (mac_app.m, as its window is sent the event, before anything else has it): a
// mouse button pressed down on a page (the one on top at that point, shown, not under what the app draws over it that
// takes a press, not one that lets every press through) or a key pressed down while the window's first responder is
// in a page, noted on that page (lastInputMs) and told with what it says next (`input_age_ms`). Nothing a page's
// script does comes here: AppKit's events alone.
void mb_views_note_input(int wid, id event) {
  if (!views || !views.count) return;
  NSEvent *e = [event isKindOfClass:NSEvent.class] ? (NSEvent *)event : nil;
  if (wid < 0 || wid >= MB_WINS || !e) return;
  PView *root = views_roots[wid];
  if (!root || !root.window || e.window != root.window) return;
  NSEventType t = e.type;
  MBNative *hit = nil;
  if (t == NSEventTypeLeftMouseDown || t == NSEventTypeRightMouseDown || t == NSEventTypeOtherMouseDown) {
    NSPoint q = [root convertPoint:e.locationInWindow fromView:nil];
    PView *prev = views_root;
    views_root = root;
    hit = page_at(q.x, q.y);
    views_root = prev;
    if (hit && [hit.touchMode isEqualToString:@"through"]) hit = nil;
  } else if (t == NSEventTypeKeyDown) {
    NSResponder *fr = root.window.firstResponder;
    if (![fr isKindOfClass:NSView.class]) return;
    for (MBNative *v in views.allValues) {
      if (!is_page(v) || v.closed || !v.shown || v.box.superview != root) continue;
      if ([(NSView *)fr isDescendantOf:v.box]) {
        hit = v;
        break;
      }
    }
  }
  // (a press anywhere but on it takes the keys elsewhere: a focus still queued for a browser is let go of)
  if (t != NSEventTypeKeyDown)
    for (MBNative *v in views.allValues)
      if (v != hit) v.pendingFocus = NO;
  if (!hit || hit.closed) return;
  hit.lastInputMs = CACurrentMediaTime() * 1000.0;
  hit.hasInput = YES;
}

void mb_views_sync_hover(double x, double y, id event) {
  if (!views || !views.count) return;
  MBNative *active = page_at(x, y);
  if (active && [active.touchMode isEqualToString:@"through"]) active = nil;
  NSEvent *ev = [event isKindOfClass:NSEvent.class] ? (NSEvent *)event : nil;
  for (MBNative *v in views.allValues) {
    if (!is_page(v) || v.closed || v.box.superview != views_root) continue;
    if (v == active) {
      set_page_ignores_mouse_move(v, NO);
      v.pageHovered = YES;
    } else {
      leave_page_hover(v, ev);
      set_page_ignores_mouse_move(v, YES);
    }
  }
}

void mb_views_clear_hover(id event) {
  if (!views || !views.count) return;
  NSEvent *ev = [event isKindOfClass:NSEvent.class] ? (NSEvent *)event : nil;
  for (MBNative *v in views.allValues) {
    if (!is_page(v) || v.closed || v.box.superview != views_root) continue;
    leave_page_hover(v, ev);
    set_page_ignores_mouse_move(v, YES);
  }
}

static void sync_hover_for_window(int wid) {
  if (wid < 0 || wid >= MB_WINS) return;
  PView *root = views_roots[wid];
  if (!root) return;
  NSWindow *w = root.window;
  PView *prev = views_root;
  views_root = root;
  BOOL topWin = w && w.isVisible && !w.isMiniaturized && !w.ignoresMouseEvents && !app_hidden &&
                [NSWindow windowNumberAtPoint:NSEvent.mouseLocation belowWindowWithWindowNumber:0] == w.windowNumber;
  BOOL canvasLeft = NO;
  if (!topWin) {
    mb_views_clear_hover(nil);
    canvasLeft = YES;
  } else {
    NSPoint loc = w.mouseLocationOutsideOfEventStream;
    NSView *frame = w.contentView.superview;
    NSView *hit = frame ? [frame hitTest:loc] : nil;
    // -[MBView hitTest:] calls mb_views_use(win_active), which overwrites views_root when wid != win_active.
    views_root = root;
    BOOL onCanvasOrPage = (hit && (hit.superview == w.contentView && hit != root)) || mb_views_owns_view(hit);
    if (!onCanvasOrPage) {
      mb_views_clear_hover(nil);
      canvasLeft = YES;
    } else {
      NSPoint q = [root convertPoint:loc fromView:nil];
      mb_views_sync_hover(q.x, q.y, nil);
      if (mb_views_pass_through(q.x, q.y)) canvasLeft = YES;
    }
  }
  views_root = prev;
  if (canvasLeft) mb_app_sync_canvas_hover(wid);
}

void mb_views_set_window_visible(int wid, int visible) {
  if (wid < 0 || wid >= MB_WINS) return;
  if (!hidden_wins) hidden_wins = [NSMutableSet new];
  BOOL wasHidden = [hidden_wins containsObject:@(wid)];
  BOOL nowHidden = !visible;
  if (wasHidden == nowHidden) return;
  if (nowHidden) [hidden_wins addObject:@(wid)];
  else [hidden_wins removeObject:@(wid)];
  for (MBNative *v in views.allValues) {
    if (!is_page(v) || v.closed || v.wid != wid) continue;
    if (nowHidden) leave_page_hover(v, nil);
  }
}

void mb_views_set_app_hidden(int hidden) {
  BOOL nowHidden = hidden != 0;
  if (app_hidden == nowHidden) return;
  app_hidden = nowHidden;
  for (MBNative *v in views.allValues) {
    if (!is_page(v) || v.closed) continue;
    if (nowHidden) leave_page_hover(v, nil);
  }
}
#endif

int mb_views_count(void) { return views ? (int)views.count : 0; }

// (the window's in place: its frame the one presented now)
int mb_views_take_moved(void) {
  int wid = current_wid();
  if (wid < 0) return 0;
  int m = views_moved[wid];
  views_moved[wid] = 0;
  return m;
}

// ---- frost: glass over the views (apple.h mb_views_frost, apple_render.m glass_through) ----
// Each a box (clips: what of its glass shows) holding its content (at the glass's rect, its corners: round_layer),
// whose backdrop, grown by the blur's reach and cut by the content's corners, blurs and saturates what the views under
// it show: Core Animation's CABackdropLayer and its filters, which AppKit's and UIKit's own blur are made of (looked
// up by name: where the system has none, there is no frost and the glass is as before). It takes no input. Put among
// the views just over the one it frosts.

#if TARGET_OS_OSX
@interface MBFrostView : MBFlipView
@end
@implementation MBFrostView
- (NSView *)hitTest:(NSPoint)p { return nil; }
@end
#endif

@interface MBFrost : NSObject {
 @public
  double told[MB_FROST_N];  // as it was put (apple.h)
}
@property(nonatomic, strong) PView *box, *content;
@property(nonatomic, strong) CALayer *backdrop;
@end
@implementation MBFrost
@end

// each window's, in its root: a window's frame puts its own, never another's (taken out of that window's root, or
// moved between them, as each presents)
static NSMutableArray<MBFrost *> *views_frosts[MB_WINS];
static Class backdrop_class, filter_class;
static int frost_can = -1;

static int frost_able(void) {
  if (frost_can < 0) {
    backdrop_class = NSClassFromString(@"CABackdropLayer");
    filter_class = NSClassFromString(@"CAFilter");
    frost_can = backdrop_class && filter_class &&
                [filter_class respondsToSelector:NSSelectorFromString(@"filterWithType:")];
  }
  return frost_can;
}

static id frost_filter(NSString *type) {
  return ((id (*)(id, SEL, id))objc_msgSend)(filter_class, NSSelectorFromString(@"filterWithType:"), type);
}

static MBFrost *new_frost(void) {
  MBFrost *f = [MBFrost new];
#if TARGET_OS_OSX
  MBFrostView *b = [[MBFrostView alloc] initWithFrame:NSZeroRect];
  b.wantsLayer = YES;
  b.layer.masksToBounds = YES;
  MBFrostView *c = [[MBFrostView alloc] initWithFrame:NSZeroRect];
  c.wantsLayer = YES;
#else
  UIView *b = new_box();
  b.userInteractionEnabled = NO;
  UIView *c = [[UIView alloc] initWithFrame:CGRectZero];
  c.userInteractionEnabled = NO;
#endif
  [b addSubview:c];
  CALayer *l = [backdrop_class layer];
  // (blurred at a quarter of its pixels, as the system's own: the blur is wide)
  if ([l respondsToSelector:NSSelectorFromString(@"setScale:")]) [l setValue:@0.25 forKey:@"scale"];
  [c.layer addSublayer:l];
  f.box = b;
  f.content = c;
  f.backdrop = l;
  for (int i = 0; i < MB_FROST_N; i++) f->told[i] = NAN;
  return f;
}

// Frost f put as d says (apple.h), in the frame's transaction.
static void put_frost(MBFrost *f, const double *d) {
  f.box.frame = CGRectMake(d[0], d[1], fmax(0, d[2] - d[0]), fmax(0, d[3] - d[1]));
  f.content.frame = CGRectMake(d[4] - d[0], d[5] - d[1], fmax(0, d[6]), fmax(0, d[7]));
#if TARGET_OS_OSX
  f.box.alphaValue = d[14];
#else
  f.box.alpha = d[14];
#endif
  round_layer(f.content, d[8], d[9], d[10], d[11]);
  if (d[8] == 0 && d[9] == 0 && d[10] == 0 && d[11] == 0) f.content.layer.masksToBounds = YES;
  // (what it blurs reaches past its edge, as the glass's copy does)
  double reach = 3 * d[12];
  f.backdrop.frame = CGRectInset(f.content.layer.bounds, -reach, -reach);
  if (d[12] != f->told[12] || d[13] != f->told[13]) {
    id blur = frost_filter(@"gaussianBlur");
    [blur setValue:@(d[12]) forKey:@"inputRadius"];
    [blur setValue:@YES forKey:@"inputNormalizeEdges"];
    if (d[13] != 1) {
      id sat = frost_filter(@"colorSaturate");
      [sat setValue:@(d[13]) forKey:@"inputAmount"];
      f.backdrop.filters = @[ blur, sat ];
    } else {
      f.backdrop.filters = @[ blur ];
    }
  }
  memcpy(f->told, d, sizeof f->told);
}

// Window wid's frosts let go of, as it closes (mb_views_forget).
static void clear_frosts_of_window(int wid) {
  if (wid < 0 || wid >= MB_WINS || !views_frosts[wid]) return;
  [CATransaction begin];
  [CATransaction setDisableActions:YES];
  for (MBFrost *f in views_frosts[wid]) [f.box removeFromSuperview];
  [views_frosts[wid] removeAllObjects];
  views_frosts[wid] = nil;
  [CATransaction commit];
}

// (the window in place's: the one presenting its frame now; with none in place, none)
int mb_views_frost(int n, const double *d) {
  int wid = current_wid();
  if (wid < 0) return 0;
  if (n < 0 || !d) n = 0;
  int can = frost_able();
  if (!can) n = 0;
  NSMutableArray<MBFrost *> *frosts = views_frosts[wid];
  if (!n && !frosts.count) return can;
  if (!frosts) frosts = views_frosts[wid] = [NSMutableArray new];
  [CATransaction begin];
  [CATransaction setDisableActions:YES];
  PView *last = nil;
  int32_t last_under = 0;
  for (int i = 0; i < n; i++) {
    const double *e = d + i * MB_FROST_N;
    if (i >= (int)frosts.count) [frosts addObject:new_frost()];
    MBFrost *f = frosts[i];
    int32_t vid = (int32_t)e[15];
    MBNative *under = views[@(vid)];
    if (!under || under.box.superview != views_root) {
      if (f.box.superview) mark_views_moved(wid);
      [f.box removeFromSuperview];
      continue;
    }
    if (memcmp(f->told, e, sizeof f->told) != 0) {
      put_frost(f, e);
      mark_views_moved(wid);
    }
    // just over the view it frosts, over the frosts of that view before it
    PView *below = last && last_under == vid ? last : under.box;
    NSArray<PView *> *sv = views_root.subviews;
    NSUInteger k = [sv indexOfObjectIdenticalTo:f.box];
    if (k == NSNotFound || k == 0 || sv[k - 1] != below) {
#if TARGET_OS_OSX
      [views_root addSubview:f.box positioned:NSWindowAbove relativeTo:below];
#else
      [views_root insertSubview:f.box aboveSubview:below];
#endif
      mark_views_moved(wid);
    }
    last = f.box;
    last_under = vid;
  }
  for (int i = n; i < (int)frosts.count; i++) {
    MBFrost *f = frosts[i];
    if (f.box.superview) mark_views_moved(wid);
    [f.box removeFromSuperview];
  }
  if ((int)frosts.count > n) [frosts removeObjectsInRange:NSMakeRange((NSUInteger)n, frosts.count - (NSUInteger)n)];
  [CATransaction commit];
  return can;
}

// Whether a page's picture for snapshots is being taken (apple.h).
int mb_views_snapping(void) {
  for (MBNative *v in views.allValues)
    if (v.snapping && !v.closed) return 1;
  return 0;
}

// A snapshot is about to be taken: every page loaded and placed has its picture taken anew (apple.h).
void mb_views_snap_all(void) {
  if (!views || !views.count) return;
  for (MBNative *v in views.allValues)
    if (v.webVideo && !v.closed) [v.webVideo refreshSnap];
    else if (is_page(v) && !v.closed && v.loaded && v.shown) [v refreshSnap];
}

void mb_views_draw_under(CGContextRef ctx, double scale) {
  if (!views || !views.count) return;
  size_t H = CGBitmapContextGetHeight(ctx);
  // as they are stacked: the one over the others drawn last
  NSArray<MBNative *> *order = [views.allValues sortedArrayUsingComparator:^NSComparisonResult(MBNative *a, MBNative *b) {
    return a.z < b.z ? NSOrderedAscending : a.z > b.z ? NSOrderedDescending : NSOrderedSame;
  }];
  for (MBNative *v in order) {
    if (!v.shown || !v.placed || v.w <= 0 || v.h <= 0) continue;
    CGContextSaveGState(ctx);
    // the app's coordinates: points from the top left
    CGContextTranslateCTM(ctx, 0, H);
    CGContextScaleCTM(ctx, scale, -scale);
    CGContextClipToRect(ctx, CGRectMake(v.cx0, v.cy0, fmax(0, v.cx1 - v.cx0), fmax(0, v.cy1 - v.cy0)));
    CGRect r = CGRectMake(v.x, v.y, v.w, v.h);
    if (!is_page(v)) CGContextSetRGBFillColor(ctx, 0, 0, 0, 1);
    else CGContextSetRGBFillColor(ctx, 1, 1, 1, 1);
    CGContextFillRect(ctx, r);
    CGImageRef img = v.webVideo ? [v copySnap] : v.kind == 1 ? [v copyFrame] : v.kind == 4 || v.kind == 6 ? NULL : [v copySnap];
    if (img) {
      // upright in its rect
      CGContextTranslateCTM(ctx, r.origin.x, r.origin.y + r.size.height);
      CGContextScaleCTM(ctx, 1, -1);
      CGContextSetInterpolationQuality(ctx, kCGInterpolationHigh);
      CGContextDrawImage(ctx, CGRectMake(0, 0, r.size.width, r.size.height), img);
      CGImageRelease(img);
    }
    CGContextRestoreGState(ctx);
  }
}

// ---------------------------------------------------------------------------
// Files saved (host_native.pion's save_file): macOS into ~/Downloads, iOS into
// the app's Documents (INVAR_DOWNLOADS_DIR instead, for tests); a name taken
// gets " (2)", " (3)"… before its extension.

// Marks drawn onto an image (marks.pion), as the Android host draws image marks: decoded by ImageIO,
// drawn in a bitmap context of its size (flipped: the marks' y down), round-capped strokes, a box's rounded corners,
// an arrow's barbs, a hand-drawn line through its midpoints, words edged in their halo (Core Text), the numbered
// marks' pins; PNG out. On a queue of its own; each job's state 0 drawing, 1 made, -1 failed.

@interface MBMarksJob : NSObject
@property(nonatomic) int state;
@property(nonatomic, strong) NSData *png;
@end
@implementation MBMarksJob
@end

static NSMutableDictionary<NSNumber *, MBMarksJob *> *mark_jobs;
static int32_t next_mark_job = 1;

static CGColorRef mk_color(NSDictionary *m, NSString *k) {
  NSNumber *n = m[k];
  uint32_t c = n ? (uint32_t)n.unsignedLongLongValue : 0xE5704AFF;
  CGFloat comps[4] = {((c >> 24) & 0xFF) / 255.0, ((c >> 16) & 0xFF) / 255.0, ((c >> 8) & 0xFF) / 255.0, (c & 0xFF) / 255.0};
  CGColorSpaceRef cs = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
  CGColorRef out = CGColorCreate(cs, comps);
  CGColorSpaceRelease(cs);
  return out;
}

static void mk_text(CGContextRef ctx, NSString *text, double size, double weight, CGColorRef color, double x, double base,
                    double stroke, BOOL centred) {
  CTFontRef font = mb_platform_font(size, (int)weight, 0);
  NSDictionary *attrs = @{
    (__bridge NSString *)kCTFontAttributeName : (__bridge id)font,
    (__bridge NSString *)kCTForegroundColorAttributeName : (__bridge id)color,
    (__bridge NSString *)kCTStrokeColorAttributeName : (__bridge id)color,
    (__bridge NSString *)kCTStrokeWidthAttributeName : @(stroke > 0 ? stroke / size * 100.0 : 0),
  };
  NSAttributedString *a = [[NSAttributedString alloc] initWithString:text attributes:attrs];
  CTLineRef line = CTLineCreateWithAttributedString((__bridge CFAttributedStringRef)a);
  double w = CTLineGetTypographicBounds(line, NULL, NULL, NULL);
  CGContextSaveGState(ctx);
  // (Core Text draws with y up: undo the context's flip about the baseline)
  CGContextSetTextMatrix(ctx, CGAffineTransformIdentity);
  CGContextTranslateCTM(ctx, centred ? x - w / 2 : x, base);
  CGContextScaleCTM(ctx, 1, -1);
  CGContextSetLineJoin(ctx, kCGLineJoinRound);
  CGContextSetTextPosition(ctx, 0, 0);
  CTLineDraw(line, ctx);
  CGContextRestoreGState(ctx);
  CFRelease(line);
  CFRelease(font);
}

static void mk_pin_path(CGContextRef ctx, double x, double y, double size, double inset, double r, double point) {
  double l = x + inset, t = y + inset, rr = x + size - inset, b = y + size - inset;
  CGContextBeginPath(ctx);
  CGContextMoveToPoint(ctx, l + r, t);
  CGContextAddArcToPoint(ctx, rr, t, rr, b, r);
  CGContextAddArcToPoint(ctx, rr, b, l, b, r);
  CGContextAddArcToPoint(ctx, l, b, l, t, point);
  CGContextAddArcToPoint(ctx, l, t, rr, t, r);
  CGContextClosePath(ctx);
}

static NSData *mk_draw(NSData *image, NSDictionary *v) {
  CGImageSourceRef src = CGImageSourceCreateWithData((__bridge CFDataRef)image, NULL);
  if (!src) return nil;
  NSDictionary *opts = @{(__bridge NSString *)kCGImageSourceCreateThumbnailWithTransform : @YES,
                         (__bridge NSString *)kCGImageSourceCreateThumbnailFromImageAlways : @YES,
                         (__bridge NSString *)kCGImageSourceThumbnailMaxPixelSize : @(1 << 15)};
  CGImageRef img = CGImageSourceCreateThumbnailAtIndex(src, 0, (__bridge CFDictionaryRef)opts);
  CFRelease(src);
  if (!img) return nil;
  size_t W = CGImageGetWidth(img), H = CGImageGetHeight(img);
  CGColorSpaceRef cs = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
  CGContextRef ctx = CGBitmapContextCreate(NULL, W, H, 8, 0, cs, (CGBitmapInfo)kCGImageAlphaPremultipliedLast);
  CGColorSpaceRelease(cs);
  if (!ctx) {
    CGImageRelease(img);
    return nil;
  }
  CGContextDrawImage(ctx, CGRectMake(0, 0, W, H), img);
  CGImageRelease(img);
  // y down, in the marks' own size
  double nw = [v[@"w"] doubleValue] ?: W, nh = [v[@"h"] doubleValue] ?: H;
  CGContextTranslateCTM(ctx, 0, H);
  CGContextScaleCTM(ctx, W / nw, -(H / nh));
  CGContextSetLineCap(ctx, kCGLineCapRound);
  CGContextSetLineJoin(ctx, kCGLineJoinRound);
  NSArray *marks = v[@"marks"];
  for (NSDictionary *m in marks) {
    NSString *kind = m[@"kind"];
    double w = [m[@"w"] doubleValue];
    NSArray<NSNumber *> *p = m[@"pts"];
    CGColorRef color = mk_color(m, @"color"), halo = mk_color(m, @"halo");
    if ([kind isEqualToString:@"words"] && p.count >= 2) {
      NSString *text = m[@"text"] ?: @"";
      double base = p[1].doubleValue + w * 0.98;
      mk_text(ctx, text, w, 600, halo, p[0].doubleValue, base, w * 0.22, NO);
      mk_text(ctx, text, w, 600, color, p[0].doubleValue, base, 0, NO);
    } else if (p.count >= 2) {
      CGContextSetStrokeColorWithColor(ctx, color);
      CGContextSetLineWidth(ctx, w);
      CGContextBeginPath(ctx);
      if ([kind isEqualToString:@"box"] && p.count >= 4) {
        double ax = p[0].doubleValue, ay = p[1].doubleValue, bx = p[2].doubleValue, by = p[3].doubleValue;
        CGRect r = CGRectMake(MIN(ax, bx), MIN(ay, by), fabs(bx - ax), fabs(by - ay));
        double rad = MIN(w * 1.5, MIN(r.size.width / 2, r.size.height / 2));
        CGPathRef path = CGPathCreateWithRoundedRect(r, rad, rad, NULL);
        CGContextAddPath(ctx, path);
        CGPathRelease(path);
      } else if ([kind isEqualToString:@"arrow"] && p.count >= 4) {
        double ax = p[0].doubleValue, ay = p[1].doubleValue, bx = p[2].doubleValue, by = p[3].doubleValue;
        double dx = bx - ax, dy = by - ay, len = hypot(dx, dy);
        if (len <= 0) len = 1;
        double ux = dx / len, uy = dy / len, size = MIN(w * 5, len * 0.6), spread = 0.5;
        double backX = bx - ux * size, backY = by - uy * size;
        CGContextMoveToPoint(ctx, ax, ay);
        CGContextAddLineToPoint(ctx, bx, by);
        CGContextMoveToPoint(ctx, backX - uy * size * spread, backY + ux * size * spread);
        CGContextAddLineToPoint(ctx, bx, by);
        CGContextAddLineToPoint(ctx, backX + uy * size * spread, backY - ux * size * spread);
      } else {
        NSUInteger n = p.count / 2;
        CGContextMoveToPoint(ctx, p[0].doubleValue, p[1].doubleValue);
        if (n < 3) {
          for (NSUInteger k = 1; k < n; k++) CGContextAddLineToPoint(ctx, p[2 * k].doubleValue, p[2 * k + 1].doubleValue);
        } else {
          for (NSUInteger k = 1; k < n - 1; k++) {
            double x = p[2 * k].doubleValue, y = p[2 * k + 1].doubleValue;
            double nx = p[2 * k + 2].doubleValue, ny = p[2 * k + 3].doubleValue;
            CGContextAddQuadCurveToPoint(ctx, x, y, (x + nx) / 2, (y + ny) / 2);
          }
          CGContextAddLineToPoint(ctx, p[2 * n - 2].doubleValue, p[2 * n - 1].doubleValue);
        }
      }
      CGContextStrokePath(ctx);
    }
    CGColorRelease(color);
    CGColorRelease(halo);
  }
  // the numbered marks' pins, over them all
  for (NSDictionary *m in marks) {
    int n = [m[@"n"] intValue];
    NSArray<NSNumber *> *p = m[@"pts"];
    if (n <= 0 || p.count < 2) continue;
    double k = [m[@"w"] doubleValue] / 3.0;
    double px = p[0].doubleValue, py = p[1].doubleValue;
    if ([m[@"kind"] isEqualToString:@"box"] && p.count >= 4) {
      px = MIN(px, p[2].doubleValue);
      py = MIN(py, p[3].doubleValue);
    }
    px = MAX(2 * k, MIN(MAX(2 * k, nw - 22 * k), px));
    py = MAX(22 * k, MIN(MAX(22 * k, nh - 2 * k), py));
    double x = px - 2 * k, y = py - 22 * k, size = 24 * k;
    CGColorRef color = mk_color(m, @"color"), halo = mk_color(m, @"halo");
    CGContextSaveGState(ctx);
    CGColorRef shadow = mk_color(@{@"c" : @(0x00000038)}, @"c");
    CGContextSetShadowWithColor(ctx, CGSizeMake(0, -2 * k), 3 * k, shadow);
    CGColorRelease(shadow);
    CGContextSetFillColorWithColor(ctx, halo);
    mk_pin_path(ctx, x, y, size, 0, 12 * k, 3 * k);
    CGContextFillPath(ctx);
    CGContextRestoreGState(ctx);
    CGContextSetFillColorWithColor(ctx, color);
    mk_pin_path(ctx, x, y, size, 2 * k, 10 * k, 1.5 * k);
    CGContextFillPath(ctx);
    mk_text(ctx, [NSString stringWithFormat:@"%d", n], 11 * k, 650, halo, x + size / 2, y + size / 2 + 11 * k * 0.36, 0, YES);
    CGColorRelease(color);
    CGColorRelease(halo);
  }
  CGImageRef out = CGBitmapContextCreateImage(ctx);
  CGContextRelease(ctx);
  if (!out) return nil;
  NSMutableData *png = [NSMutableData new];
  CGImageDestinationRef dst = CGImageDestinationCreateWithData((__bridge CFMutableDataRef)png, CFSTR("public.png"), 1, NULL);
  BOOL ok = NO;
  if (dst) {
    CGImageDestinationAddImage(dst, out, NULL);
    ok = CGImageDestinationFinalize(dst);
    CFRelease(dst);
  }
  CGImageRelease(out);
  return ok ? png : nil;
}

int32_t mb_host_marks_start(moonbit_bytes_t image, moonbit_string_t marks) {
  if (!mark_jobs) mark_jobs = [NSMutableDictionary new];
  int32_t jid = next_mark_job++;
  MBMarksJob *j = [MBMarksJob new];
  mark_jobs[@(jid)] = j;
  NSData *img = [NSData dataWithBytes:image length:Moonbit_array_length(image)];
  NSData *json = [mb_ns_from_string(marks) dataUsingEncoding:NSUTF8StringEncoding];
  dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
    NSDictionary *v = json ? [NSJSONSerialization JSONObjectWithData:json options:0 error:nil] : nil;
    NSData *png = [v isKindOfClass:NSDictionary.class] ? mk_draw(img, v) : nil;
    dispatch_async(dispatch_get_main_queue(), ^{
      vlog(@"marks: %@", png ? [NSString stringWithFormat:@"drawn (%lu bytes)", (unsigned long)png.length] : @"not drawn");
      j.png = png;
      j.state = png ? 1 : -1;
      mb_host_outside(MB_OUTSIDE_MARKS, jid, j.state);
      mb_host_request_frame();
    });
  });
  return jid;
}

int32_t mb_host_marks_state(int32_t jid) {
  MBMarksJob *j = mark_jobs[@(jid)];
  return j ? j.state : -1;
}

moonbit_bytes_t mb_host_marks_png(int32_t jid) {
  MBMarksJob *j = mark_jobs[@(jid)];
  NSData *d = j.png ?: [NSData data];
  moonbit_bytes_t out = moonbit_make_bytes((int32_t)d.length, 0);
  memcpy(out, d.bytes, d.length);
  [mark_jobs removeObjectForKey:@(jid)];
  return out;
}

// Text in a legacy encoding (charset.pion): the encoding CoreFoundation names by IANA's name, its bytes decoded (a
// byte with no mapping: U+FFFD, through a lossy conversion where the strict one refuses).
static CFStringEncoding cs_of(moonbit_string_t charset) {
  NSString *n = mb_ns_from_string(charset);
  if (!n.length) return kCFStringEncodingInvalidId;
  return CFStringConvertIANACharSetNameToEncoding((__bridge CFStringRef)n);
}

int32_t mb_host_charset_known(moonbit_string_t charset) {
  CFStringEncoding e = cs_of(charset);
  return e != kCFStringEncodingInvalidId && CFStringIsEncodingAvailable(e) ? 1 : 0;
}

moonbit_string_t mb_host_charset_decode(moonbit_bytes_t data, moonbit_string_t charset) {
  CFStringEncoding e = cs_of(charset);
  NSData *d = [NSData dataWithBytesNoCopy:data length:Moonbit_array_length(data) freeWhenDone:NO];
  NSStringEncoding ns = CFStringConvertEncodingToNSStringEncoding(e);
  NSString *s = [[NSString alloc] initWithData:d encoding:ns];
  if (!s) {
    // a few bytes it cannot map (a corrupt file, a character of a newer standard): the rest as it is
    NSString *out = nil;
    BOOL lossy = NO;
    [NSString stringEncodingForData:d
                    encodingOptions:@{
                      NSStringEncodingDetectionSuggestedEncodingsKey : @[ @(ns) ],
                      NSStringEncodingDetectionUseOnlySuggestedEncodingsKey : @YES,
                      NSStringEncodingDetectionAllowLossyKey : @YES
                    }
                    convertedString:&out
                usedLossyConversion:&lossy];
    s = out;
  }
  return mb_string_from_ns(s ?: @"");
}

// a file name of the app's made safe for a folder: its last part, no separators, never empty
static NSString *keep_safe(NSString *n) {
  n = [[n.lastPathComponent stringByReplacingOccurrencesOfString:@"/" withString:@"_"]
      stringByReplacingOccurrencesOfString:@":"
                                withString:@"_"];
  if (n.length == 0 || [n isEqualToString:@"."] || [n isEqualToString:@".."]) n = @"file";
  return n;
}

// `d` written into `dir` as `n`, or `n (2)`… when taken: its path, nil when it could not be written
static NSString *keep_into(NSString *dir, NSString *n, NSData *d) {
  NSFileManager *fm = NSFileManager.defaultManager;
  [fm createDirectoryAtPath:dir withIntermediateDirectories:YES attributes:nil error:nil];
  NSString *base = n.stringByDeletingPathExtension, *ext = n.pathExtension;
  for (int i = 1; i < 10000; i++) {
    NSString *fn = i == 1         ? n
                   : ext.length ? [NSString stringWithFormat:@"%@ (%d).%@", base, i, ext]
                                : [NSString stringWithFormat:@"%@ (%d)", base, i];
    NSString *p = [dir stringByAppendingPathComponent:fn];
    if ([fm fileExistsAtPath:p]) continue;
    NSError *e = nil;
    if ([d writeToFile:p options:NSDataWritingWithoutOverwriting error:&e]) {
      vlog(@"saved a file (a path of %lu, %lu bytes)", (unsigned long)p.length, (unsigned long)d.length);
      return p;
    }
    if (![fm fileExistsAtPath:p]) {
      vlog(@"save of a file (a path of %lu) failed: %@ %ld", (unsigned long)p.length, e.domain, (long)e.code);
      return nil;
    }
  }
  return nil;
}

// where downloads go: INVAR_DOWNLOADS_DIR, else ~/Downloads (macOS) or the app's Documents (iOS)
static NSString *keep_downloads(void) {
  const char *over = invar_getenv("INVAR_DOWNLOADS_DIR");
  if (over && *over) return @(over);
#if TARGET_OS_OSX
  NSSearchPathDirectory where = NSDownloadsDirectory;
#else
  NSSearchPathDirectory where = NSDocumentDirectory;
#endif
  return [NSFileManager.defaultManager URLsForDirectory:where inDomains:NSUserDomainMask].firstObject.path;
}

int32_t mb_host_save_file(moonbit_string_t name, moonbit_bytes_t data) {
  NSString *dir = keep_downloads();
  if (!dir) return 0;
  NSData *d = [NSData dataWithBytes:data length:Moonbit_array_length(data)];
  return keep_into(dir, keep_safe(mb_ns_from_string(name)), d) ? 1 : 0;
}

// ---------------------------------------------------------------------------
// Files kept (keep.pion): the bytes put into a part file of the temporary
// directory as they come, then, finished, moved to their place. macOS:
// Downloads, nothing asked, or a save panel over the window; iOS: the Files
// sheet either way (UIDocumentPickerViewController exporting a copy).
// INVAR_DOWNLOADS_DIR set (a scripted run), either way the file goes there and
// nothing is asked. All on the main thread but the moves, which go to a queue
// and come back.
// Way 4 (@hostapi.pick_save_path) only asks where: no part file, nothing ever
// made, opened or written at the path picked (macOS: NSSavePanel over the
// window; INVAR_DOWNLOADS_DIR's folder and the name, at once; iOS: none, 0).

@interface MBKeep : NSObject
@property(nonatomic) int32_t kid, way, state;  // state: 0 keeping, 1 kept, 2 called off, -1 failed
@property(nonatomic) BOOL finishing, ended;
@property(nonatomic, copy) NSString *name, *where, *part;
@property(nonatomic, strong) NSFileHandle *out;
@property(nonatomic, strong) NSLock *ioLock;
#if TARGET_OS_OSX
@property(nonatomic, weak) NSSavePanel *panel;  // way 4's, while it asks
#endif
@end
@implementation MBKeep
@end

static NSMutableDictionary<NSNumber *, MBKeep *> *keeps;
static int32_t next_keep = 1;

static void keep_drop(MBKeep *k) {
  [k.ioLock lock];
  [k.out closeAndReturnError:nil];
  k.out = nil;
  NSString *part = k.part;
  k.part = nil;
  [k.ioLock unlock];
  if (part) [NSFileManager.defaultManager removeItemAtPath:part.stringByDeletingLastPathComponent error:nil];
}

#include <pthread.h>
extern void mb_host_wake_now(void);
static pthread_mutex_t g_keep_mu = PTHREAD_MUTEX_INITIALIZER;

static void keep_answer(MBKeep *k, int32_t state, NSString *where) {
  pthread_mutex_lock(&g_keep_mu);
  BOOL publish = !k.ended;
  if (publish) {
    k.where = where ?: @"";
    k.state = state;
  }
  pthread_mutex_unlock(&g_keep_mu);
  keep_drop(k);
  if (publish) mb_host_wake_now();
}

// the part file moved into `dir` as its name, or `name (2)`… when taken: the path, nil when it could not be
static NSString *keep_move_into(NSString *dir, MBKeep *k) {
  NSFileManager *fm = NSFileManager.defaultManager;
  [fm createDirectoryAtPath:dir withIntermediateDirectories:YES attributes:nil error:nil];
  NSString *n = k.name, *base = n.stringByDeletingPathExtension, *ext = n.pathExtension;
  for (int i = 1; i < 10000; i++) {
    NSString *fn = i == 1         ? n
                   : ext.length ? [NSString stringWithFormat:@"%@ (%d).%@", base, i, ext]
                                : [NSString stringWithFormat:@"%@ (%d)", base, i];
    NSString *p = [dir stringByAppendingPathComponent:fn];
    if ([fm fileExistsAtPath:p]) continue;
    NSError *e = nil;
    // (a move across volumes is a copy: moveItemAtPath does it, never over a file there)
    if ([fm moveItemAtPath:k.part toPath:p error:&e]) {
      vlog(@"saved a file (a path of %lu)", (unsigned long)p.length);
      return p;
    }
    if (![fm fileExistsAtPath:p]) {
      vlog(@"save of a file (a path of %lu) failed: %@ %ld", (unsigned long)p.length, e.domain, (long)e.code);
      return nil;
    }
  }
  return nil;
}

#if !TARGET_OS_OSX
@interface MBKeepSheet : NSObject <UIDocumentPickerDelegate>
@property(nonatomic, strong) MBKeep *keep;
@end
static NSMutableSet *keep_sheets;
@implementation MBKeepSheet
- (void)documentPicker:(UIDocumentPickerViewController *)c didPickDocumentsAtURLs:(NSArray<NSURL *> *)urls {
  vlog(@"keep: exported (a path of %lu)", (unsigned long)urls.firstObject.path.length);
  keep_answer(self.keep, 1, urls.firstObject.lastPathComponent ?: self.keep.name);
  [keep_sheets removeObject:self];
}
- (void)documentPickerWasCancelled:(UIDocumentPickerViewController *)c {
  keep_answer(self.keep, 2, nil);
  [keep_sheets removeObject:self];
}
@end

// A picture or a film into Photos: the system asks once whether the app may add to it
// (NSPhotoLibraryAddUsageDescription), then it is added from its part file (a film by its name's .mp4, .m4v or .mov);
// not allowed, or not one Photos takes: failed.
static void keep_photos(MBKeep *k) {
  NSURL *u = [NSURL fileURLWithPath:k.part];
  BOOL film = [@[ @"mp4", @"m4v", @"mov" ] containsObject:k.name.pathExtension.lowercaseString];
  void (^answer)(BOOL) = ^(BOOL ok) {
    dispatch_async(dispatch_get_main_queue(), ^{ keep_answer(k, ok ? 1 : -1, ok ? @"Photos" : nil); });
  };
  [PHPhotoLibrary requestAuthorizationForAccessLevel:PHAccessLevelAddOnly handler:^(PHAuthorizationStatus st) {
    if (st != PHAuthorizationStatusAuthorized && st != PHAuthorizationStatusLimited) {
      vlog(@"keep a file (name of %lu): not allowed into Photos (%ld)", (unsigned long)k.name.length, (long)st);
      answer(NO);
      return;
    }
    [PHPhotoLibrary.sharedPhotoLibrary
        performChanges:^{
          if (film) [PHAssetChangeRequest creationRequestForAssetFromVideoAtFileURL:u];
          else [PHAssetChangeRequest creationRequestForAssetFromImageAtFileURL:u];
        }
     completionHandler:^(BOOL ok, NSError *e) {
       if (ok) vlog(@"keep a file (name of %lu): into Photos", (unsigned long)k.name.length);
       else
         vlog(@"keep a file (name of %lu) into Photos: %@ %ld", (unsigned long)k.name.length, e.domain,
              (long)e.code);
       answer(ok);
     }];
  }];
}

static UIViewController *keep_top(void) {
  UIWindow *w = nil;
  for (UIScene *sc in UIApplication.sharedApplication.connectedScenes)
    if ([sc isKindOfClass:UIWindowScene.class])
      for (UIWindow *x in ((UIWindowScene *)sc).windows)
        if (x.isKeyWindow || !w) w = x;
  UIViewController *vc = w.rootViewController;
  while (vc.presentedViewController) vc = vc.presentedViewController;
  return vc;
}
#endif

#if TARGET_OS_OSX
// Way 4: where to save asked, the answer the path alone (k.out nil: append and finish refuse it). The panel's
// answer coming after the keep was let go of (mb_host_keep_end) is told no one.
static void keep_save_path(MBKeep *k) {
  const char *over = invar_getenv("INVAR_DOWNLOADS_DIR");
  if (over && *over) {
    keep_answer(k, 1, [@(over) stringByAppendingPathComponent:k.name]);
    return;
  }
  NSSavePanel *panel = [NSSavePanel savePanel];
  panel.nameFieldStringValue = k.name;
  panel.canCreateDirectories = YES;
  NSString *dl = keep_downloads();
  if (dl) panel.directoryURL = [NSURL fileURLWithPath:dl isDirectory:YES];
  k.panel = panel;
  void (^done)(NSModalResponse) = ^(NSModalResponse r) {
    pthread_mutex_lock(&g_keep_mu);
    k.panel = nil;
    BOOL alive = (keeps[@(k.kid)] == k && k.state == 0);
    pthread_mutex_unlock(&g_keep_mu);
    if (!alive) {
      keep_drop(k);
      return;
    }
    NSString *p = r == NSModalResponseOK ? panel.URL.path : nil;
    if (p.length) keep_answer(k, 1, p);
    else keep_answer(k, 2, nil);
  };
  NSWindow *w = NSApp.keyWindow ?: NSApp.mainWindow ?: NSApp.windows.firstObject;
  if (w) [panel beginSheetModalForWindow:w completionHandler:done];
  else [panel beginWithCompletionHandler:done];
}
#endif

int32_t mb_host_keep_begin(moonbit_string_t name, moonbit_string_t mime, int32_t way) {
  (void)mime;
#if !TARGET_OS_OSX
  if (way == 4) return 0;  // (no path of its own to give: the Files sheet exports a copy)
#endif
  MBKeep *k = [MBKeep new];
  k.way = way;
  k.name = keep_safe(mb_ns_from_string(name));
  k.ioLock = [NSLock new];
  if (way != 4) {
    // Create staging dir and part file outside `g_keep_mu` so render-thread `kept()` never blocks on disk I/O.
    NSString *dir = [NSTemporaryDirectory() stringByAppendingPathComponent:
                                                [NSString stringWithFormat:@"invar-keeping/%@", NSUUID.UUID.UUIDString]];
    NSFileManager *fm = NSFileManager.defaultManager;
    [fm createDirectoryAtPath:dir withIntermediateDirectories:YES attributes:nil error:nil];
    k.part = [dir stringByAppendingPathComponent:k.name];
    if ([fm createFileAtPath:k.part contents:nil attributes:nil]) k.out = [NSFileHandle fileHandleForWritingAtPath:k.part];
    if (!k.out) {
      vlog(@"keep a file (name of %lu): no part file", (unsigned long)k.name.length);
      k.state = -1;
    }
  }
  pthread_mutex_lock(&g_keep_mu);
  if (!keeps) keeps = [NSMutableDictionary new];
  k.kid = next_keep++;
  keeps[@(k.kid)] = k;
  int32_t kid = k.kid;
  pthread_mutex_unlock(&g_keep_mu);
#if TARGET_OS_OSX
  if (way == 4) {
    if ([NSThread isMainThread]) keep_save_path(k);
    else dispatch_async(dispatch_get_main_queue(), ^{
      pthread_mutex_lock(&g_keep_mu);
      BOOL alive = (keeps[@(kid)] == k && !k.ended && k.state == 0);
      pthread_mutex_unlock(&g_keep_mu);
      if (alive) keep_save_path(k);
    });
  }
#endif
  return kid;
}

int32_t mb_host_keep_append(int32_t kid, moonbit_bytes_t data) {
  pthread_mutex_lock(&g_keep_mu);
  MBKeep *k = keeps[@(kid)];
  BOOL ok_state = (k != nil && !k.ended && !k.finishing && k.way != 4 && k.state == 0);
  pthread_mutex_unlock(&g_keep_mu);
  if (!ok_state) return 0;
  NSError *e = nil;
  NSData *d = [NSData dataWithBytesNoCopy:data length:Moonbit_array_length(data) freeWhenDone:NO];
  [k.ioLock lock];
  BOOL ok = k.out ? [k.out writeData:d error:&e] : NO;
  [k.ioLock unlock];
  if (!ok) {
    vlog(@"keep a file (name of %lu): %@ %ld", (unsigned long)k.name.length, e.domain, (long)e.code);
    keep_answer(k, -1, nil);
    return 0;
  }
  return 1;
}

void mb_host_keep_finish(int32_t kid) {
  pthread_mutex_lock(&g_keep_mu);
  MBKeep *k = keeps[@(kid)];
  if (!k || k.ended || k.finishing || k.way == 4 || k.state != 0) {
    pthread_mutex_unlock(&g_keep_mu);
    return;
  }
  k.finishing = YES;
  pthread_mutex_unlock(&g_keep_mu);
  [k.ioLock lock];
  BOOL had_out = (k.out != nil);
  [k.out closeAndReturnError:nil];
  k.out = nil;
  NSString *part = k.part;
  [k.ioLock unlock];
  if (!had_out || !part) {
    keep_drop(k);
    return;
  }
  const char *over = invar_getenv("INVAR_DOWNLOADS_DIR");
  BOOL scripted = over && *over;
#if TARGET_OS_OSX
  if (k.way != 2 || scripted) {
    NSString *dir = keep_downloads();
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
      NSString *p = dir ? keep_move_into(dir, k) : nil;
      keep_answer(k, p ? 1 : -1, p);
    });
    return;
  }
  dispatch_async(dispatch_get_main_queue(), ^{
    pthread_mutex_lock(&g_keep_mu);
    BOOL alive = (keeps[@(kid)] == k && !k.ended && k.state == 0);
    pthread_mutex_unlock(&g_keep_mu);
    if (!alive) {
      keep_drop(k);
      return;
    }
    NSSavePanel *panel = [NSSavePanel savePanel];
    panel.nameFieldStringValue = k.name;
    panel.canCreateDirectories = YES;
    NSString *dl = keep_downloads();
    if (dl) panel.directoryURL = [NSURL fileURLWithPath:dl isDirectory:YES];
    pthread_mutex_lock(&g_keep_mu);
    k.panel = panel;
    pthread_mutex_unlock(&g_keep_mu);
    void (^done)(NSModalResponse) = ^(NSModalResponse r) {
      pthread_mutex_lock(&g_keep_mu);
      k.panel = nil;
      BOOL still_alive = (keeps[@(kid)] == k && !k.ended && k.state == 0);
      pthread_mutex_unlock(&g_keep_mu);
      if (!still_alive) {
        keep_drop(k);
        return;
      }
      if (r != NSModalResponseOK || !panel.URL) {
        keep_answer(k, 2, nil);
        return;
      }
      NSURL *u = panel.URL;
      dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        NSError *e = nil;
        // the panel asked before a file of that name is replaced
        NSURL *got = nil;
        BOOL ok = [NSFileManager.defaultManager fileExistsAtPath:u.path]
                      ? [NSFileManager.defaultManager replaceItemAtURL:u
                                                         withItemAtURL:[NSURL fileURLWithPath:part]
                                                        backupItemName:nil
                                                               options:0
                                                      resultingItemURL:&got
                                                                 error:&e]
                      : [NSFileManager.defaultManager moveItemAtURL:[NSURL fileURLWithPath:part] toURL:u error:&e];
        if (ok) vlog(@"saved a file (a path of %lu)", (unsigned long)u.path.length);
        else vlog(@"save of a file (a path of %lu) failed: %@ %ld", (unsigned long)u.path.length, e.domain, (long)e.code);
        keep_answer(k, ok ? 1 : -1, u.path);
      });
    };
    NSWindow *w = NSApp.keyWindow ?: NSApp.mainWindow ?: NSApp.windows.firstObject;
    if (w) [panel beginSheetModalForWindow:w completionHandler:done];
    else [panel beginWithCompletionHandler:done];
  });
#else
  if (scripted) {
    NSString *p = keep_move_into(@(over), k);
    keep_answer(k, p ? 1 : -1, p);
    return;
  }
  if (k.way == 3) {
    dispatch_async(dispatch_get_main_queue(), ^{
      pthread_mutex_lock(&g_keep_mu);
      BOOL alive = (keeps[@(kid)] == k && !k.ended && k.state == 0);
      pthread_mutex_unlock(&g_keep_mu);
      if (alive) keep_photos(k);
      else keep_drop(k);
    });
    return;
  }
  dispatch_async(dispatch_get_main_queue(), ^{
    pthread_mutex_lock(&g_keep_mu);
    BOOL alive = (keeps[@(kid)] == k && !k.ended && k.state == 0);
    pthread_mutex_unlock(&g_keep_mu);
    if (!alive) {
      keep_drop(k);
      return;
    }
    UIViewController *top = keep_top();
    if (!top) {
      keep_answer(k, -1, nil);
      return;
    }
    MBKeepSheet *s = [MBKeepSheet new];
    s.keep = k;
    if (!keep_sheets) keep_sheets = [NSMutableSet new];
    [keep_sheets addObject:s];
    UIDocumentPickerViewController *c =
        [[UIDocumentPickerViewController alloc] initForExportingURLs:@[ [NSURL fileURLWithPath:part] ] asCopy:YES];
    c.delegate = s;
    [top presentViewController:c animated:YES completion:nil];
  });
#endif
}

int32_t mb_host_keep_state(int32_t kid) {
  pthread_mutex_lock(&g_keep_mu);
  MBKeep *k = keeps[@(kid)];
  int32_t st = k ? k.state : -1;
  pthread_mutex_unlock(&g_keep_mu);
  return st;
}

moonbit_string_t mb_host_keep_where(int32_t kid) {
  pthread_mutex_lock(&g_keep_mu);
  NSString *w = keeps[@(kid)].where ?: @"";
  pthread_mutex_unlock(&g_keep_mu);
  return mb_string_from_ns(w);
}

void mb_host_keep_end(int32_t kid) {
  pthread_mutex_lock(&g_keep_mu);
  MBKeep *k = keeps[@(kid)];
  if (!k) {
    pthread_mutex_unlock(&g_keep_mu);
    return;
  }
  BOOL drop_now = !k.finishing;
  k.ended = YES;
  [keeps removeObjectForKey:@(kid)];
#if TARGET_OS_OSX
  // a save panel still asking closed (its answer, after, told no one)
  NSSavePanel *panel = k.panel;
  k.panel = nil;
  pthread_mutex_unlock(&g_keep_mu);
  if (panel) {
    void (^close_panel)(void) = ^{
      if (panel.sheetParent) [panel.sheetParent endSheet:panel returnCode:NSModalResponseCancel];
      else [panel cancel:nil];
    };
    if ([NSThread isMainThread]) close_panel();
    else dispatch_async(dispatch_get_main_queue(), close_panel);
  }
#else
  pthread_mutex_unlock(&g_keep_mu);
#endif
  // one whose bytes are still coming is called off; one being moved or asked about finishes on its own
  if (drop_now) keep_drop(k);
}
