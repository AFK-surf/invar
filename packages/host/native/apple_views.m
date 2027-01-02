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
#import "apple_views_tx.h"
#include "invar_env.h"
#import "apple_grab.h"
#import "apple_layer_look.h"
#import "apple_stream_view.h"
#import <AVFoundation/AVFoundation.h>
#import <CoreMedia/CoreMedia.h>
#import <CoreVideo/CoreVideo.h>
#import <ImageIO/ImageIO.h>
#import <UniformTypeIdentifiers/UniformTypeIdentifiers.h>
#import <VideoToolbox/VideoToolbox.h>
#import <errno.h>
#import <fcntl.h>
#import <objc/message.h>
#import <os/lock.h>
#import <stdlib.h>
#import <unistd.h>
#include "apple_web_base.h"
__asm__(".linker_option \"-framework\", \"UniformTypeIdentifiers\"");

// Whether a camera's preview is a view here (kind 6, apple_camera.h): iOS's, where it is built in (apple.h). A Mac
// opens none.
#if TARGET_OS_IOS && !defined(MB_CAMERA)
#define MB_CAMERA INVAR_IOS_CAMERA
#endif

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
// A system glass piece's box (kind 8): takes no mouse input, and clips only when an ancestor clips the piece.
@interface MBGlassBoxView : MBFlipView
@end
@implementation MBGlassBoxView
- (NSView *)hitTest:(NSPoint)p { (void)p; return nil; }
@end
static PView *new_glass_box(void) {
  MBGlassBoxView *v = [[MBGlassBoxView alloc] initWithFrame:NSZeroRect];
  v.wantsLayer = YES;
  v.layer.masksToBounds = NO;
  if (@available(macOS 14.0, *)) v.clipsToBounds = NO;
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
static MBViewsFrame views_frame;
static BOOL pending_frost_has[MB_WINS];
static int pending_frost_n[MB_WINS];
static double *pending_frost_data[MB_WINS];

static void clear_pending_frost_of_window(int wid) {
  if (wid < 0 || wid >= MB_WINS) return;
  pending_frost_has[wid] = NO;
  pending_frost_n[wid] = 0;
  free(pending_frost_data[wid]);
  pending_frost_data[wid] = NULL;
}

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
  clear_pending_frost_of_window(wid);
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

@class MBWebVideo;

// A stretch of a video's frames, decoded and kept for a finger going back along its timeline (apple_scrub.h).
@interface MBScrubFrames : NSObject
@property(nonatomic) double from, to;  // ms: the first one's start, the last one's end
@property(nonatomic, strong) NSArray<NSNumber *> *times;  // each one's start (ms), in order
@property(nonatomic, strong) NSArray *pictures;           // each one (CGImage), at the view's size
@end

#if MB_CAMERA
@class MBCamera;
#endif
typedef struct {
  int wid;
  double x, y, w, h;
  double cx0, cy0, cx1, cy1;
  double r0, r1, r2, r3;
  BOOL shown;
} MBViewPlace;

@interface MBNative : MBWebView
@property(nonatomic) double r0, r1, r2, r3;  // its corners (top left, then round it)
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
// where it is still seen till `looksTill` (s, 0 or past: where it is), whatever it was placed at since (looks_as_it_was)
@property(nonatomic) CGRect looked;
@property(nonatomic) double looksTill;
// a stream's (kind 4): the stream whose frames its layer shows, and how often it left the screen (stream_leaves)
@property(nonatomic) int32_t streamSid;
@property(nonatomic) NSUInteger leaves;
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
@property(nonatomic) BOOL told;      // its readiness told to the app (mb_host_outside)

// a system glass piece's (kind 8): last applied alpha (0..1), appearance code (0/1/2), and packed RGBA tint (0 = none)
@property(nonatomic) double glassAlpha;
@property(nonatomic) int glassLook;
@property(nonatomic) uint32_t glassTint;
@property(nonatomic) BOOL hasPendingPlace;
@property(nonatomic) MBViewPlace pendingPlace;
@property(nonatomic) int pendingPlaceFromWid;
#if TARGET_OS_OSX
@property(nonatomic) BOOL hasPendingGlassAlpha, hasPendingGlassLook, hasPendingGlassTint;
@property(nonatomic) double pendingGlassAlpha;
@property(nonatomic) int pendingGlassLook;
@property(nonatomic) uint32_t pendingGlassTint;
#endif
// how it stands (mb_host_view_info) as the app was last told (stood); a player's clock's observer (stood as it plays)
@property(nonatomic) BOOL stoodTold;
@property(nonatomic) int32_t stoodState;
@property(nonatomic, strong) id ticks;
@property(nonatomic) BOOL fullscreenNeedsRestore;
@property(nonatomic, copy) NSArray<NSNumber *> *covers;
@property(nonatomic) double slop;
- (void)advance:(MBLoad *)l;
- (void)drop:(MBLoad *)l;
- (void)end:(MBLoad *)l error:(BOOL)err;
- (void)logState;
- (void)seekTo:(double)ms;
- (void)seekTo:(double)ms near:(BOOL)near;
- (BOOL)hasAt:(double)ms;
- (void)playWhatCame;
- (CGImageRef)copyShownImage:(CVPixelBufferRef *)outPixelBuffer;
- (CGImageRef)copyFrame;
- (void)stood;
- (void)tell:(int)state;
- (void)restoreFromFullscreen;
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
static int32_t next_vid;
static int64_t next_z;  // the z the next view opened or raised takes: over all the others
static void *kStatus = &kStatus, *kReady = &kReady;

static BOOL win_visible(int wid);
static void stack_in(MBNative *v, PView *root);
static void round_layer(PView *c, double r0, double r1, double r2, double r3);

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

// What the web core asks of the canvas's side, beside MBNative's `stood`, `tell:` and `restoreFromFullscreen`.
static void sync_bg_view(MBNative *v);
// (a browser's popup: the id it would have, the app asked, its view shown as any other once made)
static int32_t popup_vid(void) { return ++next_vid; }
static mb_browser_popup_fn browser_popup;
void mb_host_set_browser_popup(mb_browser_popup_fn f) { browser_popup = f; }
static int32_t popup_ask(int32_t opener, int32_t child, NSDictionary *q) {
  NSData *d = browser_popup ? [NSJSONSerialization dataWithJSONObject:q options:0 error:nil] : nil;
  NSString *s = d ? [[NSString alloc] initWithData:d encoding:NSUTF8StringEncoding] : nil;
  return s ? browser_popup(opener, child, s.UTF8String) : 0;
}
static void popup_made(MBNative *v, int32_t vid);

#include "apple_web.h"

#if !TARGET_OS_OSX
API_AVAILABLE(ios(16.0))
@interface MBTextSearchOptions : UITextSearchOptions
@end
@implementation MBTextSearchOptions
- (UITextSearchMatchMethod)wordMatchMethod { return UITextSearchMatchMethodContains; }
- (NSStringCompareOptions)stringCompareOptions { return NSCaseInsensitiveSearch; }
@end

API_AVAILABLE(ios(16.0))
@interface MBWebFindHit : NSObject
@property(nonatomic, strong) UITextRange *range;
@property(nonatomic, copy) UITextSearchDocumentIdentifier doc;
@end
@implementation MBWebFindHit
@end

@class MBWebFindSession;

// Weakly-linked per-search aggregator so canceled, superseded, or zero-match searches never retain the
// session or apply stale highlights/scrolls after the generation advances.
API_AVAILABLE(ios(16.0))
@interface MBWebFindAggregator : NSObject <UITextSearchAggregator>
@property(nonatomic, weak) MBWebFindSession *owner;
@property(nonatomic) uint64_t gen;
@property(nonatomic, strong) NSMutableArray<MBWebFindHit *> *hits;
@end

API_AVAILABLE(ios(16.0))
@interface MBWebFindSession : UIFindSession
@property(nonatomic, weak) MBWebView *ownerView;
@property(nonatomic) uint64_t ownerGen;
@property(nonatomic) int64_t ownerInputSeq;
@property(nonatomic, weak) id<UITextSearching> searchable;
@property(nonatomic, strong) NSArray<MBWebFindHit *> *matches;
@property(nonatomic) NSInteger currentIdx;
@property(nonatomic) uint64_t gen;
@property(nonatomic) uint64_t scrollCommitGen;
@property(nonatomic) BOOL searching;
@property(nonatomic) BOOL initialBackwards;
@property(nonatomic) NSInteger pendingDelta;
- (instancetype)initWithOwner:(MBWebView *)owner gen:(uint64_t)ownerGen searchable:(id<UITextSearching>)searchable;
- (BOOL)isCurrentForGen:(uint64_t)gen;
- (void)startQuery:(NSString *)query backwards:(BOOL)backwards;
- (void)stepBackwards:(BOOL)backwards;
- (void)finishGen:(uint64_t)gen hits:(NSArray<MBWebFindHit *> *)raw;
@end

@implementation MBWebFindAggregator
- (instancetype)init {
  if (!(self = [super init])) return nil;
  _hits = [NSMutableArray new];
  return self;
}
- (NSOrderedSet<UITextRange *> *)allFoundRanges {
  NSMutableOrderedSet<UITextRange *> *set = [NSMutableOrderedSet orderedSetWithCapacity:self.hits.count];
  for (MBWebFindHit *h in self.hits) [set addObject:h.range];
  return set;
}
- (void)foundRange:(UITextRange *)range
    forSearchString:(NSString *)string
         inDocument:(UITextSearchDocumentIdentifier)document {
  (void)string;
  if (!NSThread.isMainThread) {
    dispatch_async(dispatch_get_main_queue(), ^{
      [self foundRange:range forSearchString:string inDocument:document];
    });
    return;
  }
  MBWebFindSession *o = self.owner;
  if (!o || ![o isCurrentForGen:self.gen] || !range) return;
  MBWebFindHit *h = [MBWebFindHit new];
  h.range = range;
  h.doc = document;
  [self.hits addObject:h];
}
- (void)invalidateFoundRange:(UITextRange *)range inDocument:(UITextSearchDocumentIdentifier)document {
  (void)range;
  (void)document;
}
- (void)invalidate {
  if (!NSThread.isMainThread) {
    dispatch_async(dispatch_get_main_queue(), ^{
      [self invalidate];
    });
    return;
  }
  [self.hits removeAllObjects];
}
- (void)finishedSearching {
  if (!NSThread.isMainThread) {
    dispatch_async(dispatch_get_main_queue(), ^{
      [self finishedSearching];
    });
    return;
  }
  MBWebFindSession *o = self.owner;
  if (!o || ![o isCurrentForGen:self.gen]) return;
  [o finishGen:self.gen hits:[self.hits copy]];
}
@end

@implementation MBWebFindSession
- (instancetype)initWithOwner:(MBWebView *)owner gen:(uint64_t)ownerGen searchable:(id<UITextSearching>)searchable {
  if (!(self = [super init])) return nil;
  _ownerView = owner;
  _ownerGen = ownerGen;
  _searchable = searchable;
  _matches = @[];
  _currentIdx = NSNotFound;
  return self;
}
- (BOOL)isCurrentForGen:(uint64_t)gen {
  MBWebView *ov = self.ownerView;
  return ov != nil && !ov.closed && ov.findGen == self.ownerGen && self.gen == gen;
}
- (NSInteger)resultCount { return (NSInteger)self.matches.count; }
- (NSInteger)highlightedResultIndex { return self.currentIdx; }
- (void)decorateOnlyAt:(NSInteger)nextIdx {
  if (![self isCurrentForGen:self.gen]) return;
  id<UITextSearching> s = self.searchable;
  if (!s || nextIdx < 0 || nextIdx >= (NSInteger)self.matches.count) return;
  if (self.currentIdx != NSNotFound && self.currentIdx >= 0 && self.currentIdx < (NSInteger)self.matches.count &&
      self.currentIdx != nextIdx) {
    MBWebFindHit *prev = self.matches[(NSUInteger)self.currentIdx];
    [s decorateFoundTextRange:prev.range inDocument:prev.doc usingStyle:UITextSearchFoundTextStyleFound];
  }
  MBWebFindHit *cur = self.matches[(NSUInteger)nextIdx];
  self.currentIdx = nextIdx;
  if ([s respondsToSelector:@selector(willHighlightFoundTextRange:inDocument:)]) {
    [s willHighlightFoundTextRange:cur.range inDocument:cur.doc];
  }
  [s decorateFoundTextRange:cur.range inDocument:cur.doc usingStyle:UITextSearchFoundTextStyleHighlighted];
}
- (void)dispatchScrollAt:(NSInteger)idx {
  if (![self isCurrentForGen:self.gen]) return;
  id<UITextSearching> s = self.searchable;
  if (!s || idx < 0 || idx >= (NSInteger)self.matches.count || idx != self.currentIdx) return;
  MBWebView *ov = self.ownerView;
  if (ov && ov.inputSeq != self.ownerInputSeq) return;
  MBWebFindHit *cur = self.matches[(NSUInteger)idx];
  if ([s respondsToSelector:@selector(scrollRangeToVisible:inDocument:)]) {
    [s scrollRangeToVisible:cur.range inDocument:cur.doc];
  }
}
- (void)applyHighlightAt:(NSInteger)nextIdx {
  [self decorateOnlyAt:nextIdx];
  [self dispatchScrollAt:nextIdx];
}
- (void)startQuery:(NSString *)query backwards:(BOOL)backwards {
  id<UITextSearching> s = self.searchable;
  if (!s) return;
  self.gen++;
  self.scrollCommitGen++;
  MBWebView *ov = self.ownerView;
  self.ownerInputSeq = ov ? ov.inputSeq : 0;
  [s clearAllDecoratedFoundText];
  self.matches = @[];
  self.currentIdx = NSNotFound;
  self.searching = YES;
  self.initialBackwards = backwards;
  self.pendingDelta = 0;
  MBWebFindAggregator *agg = [MBWebFindAggregator new];
  agg.owner = self;
  agg.gen = self.gen;
  [s performTextSearchWithQueryString:query usingOptions:[MBTextSearchOptions new] resultAggregator:agg];
}
- (void)stepBackwards:(BOOL)backwards {
  if (![self isCurrentForGen:self.gen]) return;
  MBWebView *ov = self.ownerView;
  self.ownerInputSeq = ov ? ov.inputSeq : 0;
  NSInteger delta = backwards ? -1 : 1;
  if (self.searching) {
    self.pendingDelta += delta;
    return;
  }
  NSInteger n = (NSInteger)self.matches.count;
  if (n <= 0) return;
  NSInteger next;
  if (self.currentIdx == NSNotFound) {
    next = backwards ? (n - 1) : 0;
  } else {
    next = (self.currentIdx + delta) % n;
    if (next < 0) next += n;
  }
  [self decorateOnlyAt:next];
  if (ov && ov.web) {
    uint64_t cgen = ++self.scrollCommitGen;
    uint64_t sgen = self.gen;
    int64_t inSeq = self.ownerInputSeq;
    __weak MBWebFindSession *weakSelf = self;
    dispatch_async(dispatch_get_main_queue(), ^{
      MBWebFindSession *ms = weakSelf;
      if (!ms || ![ms isCurrentForGen:sgen] || ms.scrollCommitGen != cgen) return;
      MBWebView *mv = ms.ownerView;
      if (!mv || mv.inputSeq != inSeq) return;
      [ms dispatchScrollAt:ms.currentIdx];
    });
  } else {
    [self dispatchScrollAt:next];
  }
}
- (void)highlightNextResultInDirection:(UITextStorageDirection)direction {
  [self stepBackwards:(direction == UITextStorageDirectionBackward)];
}
- (void)finishGen:(uint64_t)gen hits:(NSArray<MBWebFindHit *> *)raw {
  if (![self isCurrentForGen:gen]) return;
  self.searching = NO;
  id<UITextSearching> s = self.searchable;
  if (!s || raw.count == 0) {
    self.matches = @[];
    self.currentIdx = NSNotFound;
    self.pendingDelta = 0;
    return;
  }
  BOOL cmpDocs = [s respondsToSelector:@selector(compareOrderFromDocument:toDocument:)];
  NSArray<MBWebFindHit *> *sorted = [raw sortedArrayUsingComparator:^NSComparisonResult(MBWebFindHit *a, MBWebFindHit *b) {
    if (a.doc != b.doc && (!a.doc || !b.doc || ![a.doc isEqual:b.doc])) {
      if (cmpDocs && a.doc && b.doc) return [s compareOrderFromDocument:a.doc toDocument:b.doc];
    }
    return [s compareFoundRange:a.range toRange:b.range inDocument:a.doc];
  }];
  self.matches = sorted;
  for (MBWebFindHit *h in sorted) {
    [s decorateFoundTextRange:h.range inDocument:h.doc usingStyle:UITextSearchFoundTextStyleFound];
  }
  NSInteger n = (NSInteger)sorted.count;
  NSInteger base = self.initialBackwards ? (n - 1) : 0;
  NSInteger target = (base + self.pendingDelta) % n;
  if (target < 0) target += n;
  self.pendingDelta = 0;
  [self applyHighlightAt:target];
}
- (void)invalidateFoundResults {
  self.gen++;
  self.scrollCommitGen++;
  self.searching = NO;
  self.matches = @[];
  self.currentIdx = NSNotFound;
  self.pendingDelta = 0;
  [self.searchable clearAllDecoratedFoundText];
}
@end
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
    [asset loadTracksWithMediaType:MB_MEDIA_VIDEO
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
#if TARGET_OS_IOS
  [self stopBrowserScroll];
#endif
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
  if ([self webObserved:path context:ctx]) return;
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

// Its readiness told to the app (apple.h's mb_host_outside: kind 2), as it comes: ready (a page loaded and its picture
// taken, a player's first frame), or failed.
- (void)tell:(int)state {
  if (self.told && state > 0) return;
  self.told = state > 0;
  mb_host_outside(MB_OUTSIDE_VIEW, self.vid, state);
  [self stood];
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
  [asset loadTracksWithMediaType:MB_MEDIA_VIDEO completionHandler:^(NSArray<AVAssetTrack *> *tracks, NSError *error) {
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

static void detach_views_of_window(int wid) {
  for (MBNative *v in views.allValues) {
    if (v.closed) continue;
    if (v.hasPendingPlace && v.pendingPlace.wid == wid) {
      v.hasPendingPlace = NO;
      v.pendingPlaceFromWid = -1;
    } else if (v.hasPendingPlace && v.pendingPlaceFromWid == wid) {
      v.pendingPlaceFromWid = -1;
    }
    if (v.wid != wid) continue;
#if TARGET_OS_OSX
    if (!v.hasPendingPlace) {
      v.hasPendingGlassAlpha = NO;
      v.hasPendingGlassLook = NO;
      v.hasPendingGlassTint = NO;
    }
#endif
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

#if TARGET_OS_OSX
static MBNative *open_glass(int32_t vid, NSString *arg) {
  NSInteger style = -1;
  if ([arg isEqualToString:@"regular"]) style = 0;
  else if ([arg isEqualToString:@"clear"]) style = 1;
  else return nil;
  Class cls = mb_mac_glass_effect_class();
  if (!cls) return nil;
  NSView *g = [[cls alloc] initWithFrame:NSZeroRect];
  if (!g) return nil;
  if ([g respondsToSelector:NSSelectorFromString(@"setStyle:")]) {
    [g setValue:@(style) forKey:@"style"];
  }
  g.autoresizingMask = NSViewNotSizable;
  MBNative *v = [MBNative new];
  v.content = g;
  v.glassAlpha = 1.0;
  v.glassLook = 0;
  v.glassTint = 0;
  vlog(@"view %d: open system glass (%@)", vid, arg);
  return v;
}
#endif

int32_t mb_host_system_glass_supported(void) {
#if TARGET_OS_OSX
  return mb_mac_glass_effect_class() != Nil ? 1 : 0;
#else
  return 0;
#endif
}

// A view just made, given its id and its box, in no window yet.
static void view_made(MBNative *v, int32_t vid, int32_t kind) {
  v.vid = vid;
  v.kind = kind == 7 ? 2 : kind;  // (a page with settings: a page from here on)
  v.wid = -1;
  v.z = ++next_z;
#if TARGET_OS_OSX
  v.box = (kind == 8) ? new_glass_box() : new_box();
#else
  v.box = new_box();
#endif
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
}

int32_t mb_host_view_open(int32_t kind, moonbit_string_t arg) {
  if (kind < 1 || kind > 8) return 0;
#if !MB_CAMERA
  if (kind == 6) {
#if TARGET_OS_IPHONE
    mb_not_built_in(@"INVAR_IOS_CAMERA");
#endif
    return 0;
  }
#endif
#if !TARGET_OS_OSX
  if (kind == 8) return 0;
#endif
  if (!views) views = [NSMutableDictionary new];
  NSString *a = mb_ns_from_string(arg);
  MBNative *v = kind == 1 ? open_video(next_vid + 1, a) : kind == 2 ? open_web(next_vid + 1, a, NO)
              : kind == 7 ? open_web_set(next_vid + 1, a)
              : kind == 3 ? open_site(next_vid + 1, a) : kind == 5 ? open_browser(next_vid + 1, a)
#if MB_CAMERA
              : kind == 6 ? open_camera(next_vid + 1, a)
#endif
#if TARGET_OS_OSX
              : kind == 8 ? open_glass(next_vid + 1, a)
#endif
                          : open_stream_view(next_vid + 1, a.intValue);
  if (!v) return 0;
  int32_t vid = ++next_vid;
  view_made(v, vid, kind);
  return vid;
}

static void popup_made(MBNative *v, int32_t vid) { view_made(v, vid, 5); }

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

// For how long the view of a stream that the canvas draws from now on (its corners round, faded, something over it)
// stays where it was, s. The canvas makes the stream's picture for that frame, of a 4K film's HDR a good part of a
// refresh on the GPU: then its drawable reaches the screen a refresh after the transaction it went in. With the view
// gone in that transaction, as the others' are, the window's ground showed through the last frame's hole meanwhile. Under
// the canvas nobody sees that it is still there, and it lies under every other view. (A canvas on transparent ground
// hides nothing: there it goes as the others do.)
#define STREAM_LEAVES_S 0.1

static void stream_leaves(MBNative *v) {
  NSUInteger n = ++v.leaves;
  v.box.layer.zPosition = -1;
  dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(STREAM_LEAVES_S * NSEC_PER_SEC)), dispatch_get_main_queue(), ^{
    // (placed again meanwhile, or it left once more: that time counts)
    if (v.shown || v.leaves != n) return;
    [CATransaction begin];
    [CATransaction setDisableActions:YES];
    v.box.hidden = YES;
    [CATransaction commit];
  });
}

// A view placed elsewhere looks till `looksTill` as it did at `looked`; as it is where that is past or nothing of it was
// seen, or is.
static void looks_as_it_was(MBNative *v) {
  CALayer *l = v.box.layer;
  CATransform3D look = CATransform3DIdentity;
  CGRect was = v.looked;
  double till = v.looksTill;
  if (till <= 0 || CGRectIsEmpty(was) || v.w <= 0 || v.h <= 0) {
    till = 0;
  } else {
    // (a transform is about the layer's anchor point, here (x, y) of the window)
    CGRect box = v.box.frame;
    double x = box.origin.x + l.anchorPoint.x * box.size.width, y = box.origin.y + l.anchorPoint.y * box.size.height;
    double kx = was.size.width / v.w, ky = was.size.height / v.h;
    look = CATransform3DMakeTranslation(was.origin.x + (x - v.x) * kx - x, was.origin.y + (y - v.y) * ky - y, 0);
    look = CATransform3DScale(look, kx, ky, 1);
  }
  layer_looks_till(l, look, till);
}

// Whether this run writes pictures of the app as they are, without asking for its pages' anew first (mb_host_drive's 4,
// INVAR_RECORD, iOS's shot()): a page's is asked at each new size there too, one at a time.
static BOOL pictures_read(void) {
  return invar_getenv("INVAR_SCRIPT") || invar_getenv("INVAR_DRIVE") || invar_getenv("INVAR_DRIVE_B64") ||
         invar_getenv("INVAR_SHOT_DIR") || invar_getenv("INVAR_RECORD");
}

static BOOL place_matches_live(MBNative *v, int wid, double x, double y, double w, double h, double cx0, double cy0,
                               double cx1, double cy1, double r0, double r1, double r2, double r3, BOOL s) {
  PView *target_root = (wid >= 0 && wid < MB_WINS) ? views_roots[wid] : views_root;
  // (where it is as it should be: a hidden page out of every root, else in the one in place; one placed before any
  // root was made is put in it now, though told the same)
  BOOL attached_ok =
#if TARGET_OS_OSX
      (is_page(v) && !s) ? (v.box.superview == nil) :
#endif
      (v.box.superview == target_root);
  return v.placed && attached_ok && v.shown == s && v.wid == wid && v.x == x && v.y == y && v.w == w && v.h == h &&
         v.cx0 == cx0 && v.cy0 == cy0 && v.cx1 == cx1 && v.cy1 == cy1 && v.r0 == r0 && v.r1 == r1 && v.r2 == r2 &&
         v.r3 == r3;
}

static void apply_view_place(MBNative *v, int32_t vid, int wid, double x, double y, double w, double h, double cx0,
                             double cy0, double cx1, double cy1, double r0, double r1, double r2, double r3, BOOL s,
                             BOOL from_tx) {
  if (!from_tx && place_matches_live(v, wid, x, y, w, h, cx0, cy0, cx1, cy1, r0, r1, r2, r3, s)) return;
  BOOL resized = !v.placed || v.w != w || v.h != h;
  BOOL cornersChanged = !v.placed || v.r0 != r0 || v.r1 != r1 || v.r2 != r2 || v.r3 != r3;
  BOOL wasReady = v.placed && v.shown && v.box.superview == views_root && v.w > 0 && v.h > 0;
  // (its window held till a time, its hole there with it: seen in it, it looks till then as it does now, however often it
  // is placed meanwhile)
  double till = v.box.hidden || v.box.superview != views_root ? 0 : mb_render_held_till(wid);
  if (till != v.looksTill) v.looked = CGRectMake(v.x, v.y, v.w, v.h);
  v.looksTill = till;
  int oldWid = v.wid;
  BOOL movedWin = v.placed && oldWid != wid;
  // (gone from the window it was in, its hole there gone with it)
  if (!from_tx && movedWin) mark_views_moved(oldWid);
  // (the same view, its web view kept: never made again as it moves between windows)
  if (oldWid != wid) vlog(@"view %d: to window %d from %d (web view %p)", vid, wid, oldWid, (__bridge void *)v.web);
  if (!from_tx) mark_views_moved(wid);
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
    if (resized || cornersChanged) v.maskDirty = YES;
    v.fullscreenNeedsRestore = YES;
    return;
  }
  [CATransaction begin];
  [CATransaction setDisableActions:YES];
  if (v.kind == 4 && !s && !v.box.hidden && v.box.superview == views_root && !mb_render_clear_of(wid)) {
    v.r0 = r0; v.r1 = r1; v.r2 = r2; v.r3 = r3;
    if (resized || cornersChanged) v.maskDirty = YES;
    stream_leaves(v);
    [CATransaction commit];
    return;
  }
  if (v.kind == 4) v.box.layer.zPosition = 0;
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
  looks_as_it_was(v);
  if (v.bg) v.bg.frame = v.content.frame;
  if (v.scrubLayer) [v scrubLayout];
  // (a stream's pointer on its layer where it points on it now)
  if (v.kind == 4) mb_stream_layout(v.streamSid, fmax(0, w), fmax(0, h));
#if MB_CAMERA
  // (in a window now, whose orientation it follows)
  if (v.kind == 6) [v.camera followScene];
#endif
  // its corners round (as the hole the app paints for it): a system glass piece uses NSGlassEffectView's own
  // cornerRadius (no CAShapeLayer mask that would clip its rim highlight/refraction) and unclips its box when
  // no ancestor clips it.
#if TARGET_OS_OSX
  if (v.kind == 8) {
    BOOL clipped = (cx0 > x + 0.01) || (cy0 > y + 0.01) || (cx1 < x + w - 0.01) || (cy1 < y + h - 0.01);
    v.box.layer.masksToBounds = clipped;
    if (@available(macOS 14.0, *)) v.box.clipsToBounds = clipped;
    double maxr = fmax(fmax(fabs(r0), fabs(r1)), fmax(fabs(r2), fabs(r3)));
    double cap = fmin(fmax(0.0, w), fmax(0.0, h)) * 0.5;
    double cr = (isfinite(maxr) && maxr > 0.0) ? fmin(maxr, cap) : 0.0;
    if ([v.content respondsToSelector:NSSelectorFromString(@"setCornerRadius:")]) {
      [v.content setValue:@(cr) forKey:@"cornerRadius"];
    }
  } else
#endif
  // (the mask it has asked, not what was told last: a stream's view leaves as it was, its new corners only told)
  {
    BOOL wantMask = r0 != 0 || r1 != 0 || r2 != 0 || r3 != 0;
    BOOL hasMask = [v.content.layer.mask isKindOfClass:CAShapeLayer.class];
    BOOL bgMismatch = v.bg != nil && ([v.bg.layer.mask isKindOfClass:CAShapeLayer.class] != wantMask);
    if ((wantMask || hasMask || bgMismatch) &&
        (v.maskDirty || resized || cornersChanged || wantMask != hasMask || bgMismatch)) {
#if TARGET_OS_OSX
      v.content.wantsLayer = YES;
#endif
      round_layer(v.content, r0, r1, r2, r3);
      if (v.bg) round_layer(v.bg, r0, r1, r2, r3);
    }
    v.maskDirty = NO;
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
    double k0, k1, k2, k3;
#if TARGET_OS_OSX
    if (v.kind == 8) {
      double cr = [v.content respondsToSelector:NSSelectorFromString(@"cornerRadius")]
                      ? [[v.content valueForKey:@"cornerRadius"] doubleValue] : 0.0;
      k0 = k1 = k2 = k3 = cr;
    } else
#endif
    {
      BOOL masked = [v.content.layer.mask isKindOfClass:CAShapeLayer.class];
      k0 = masked ? fabs(v.r0) : v.content.layer.cornerRadius;
      k1 = masked ? fabs(v.r1) : k0;
      k2 = masked ? fabs(v.r2) : k0;
      k3 = masked ? fabs(v.r3) : k0;
    }
    vlog(@"VIEWAT %d %.4f %.4f %.4f %.4f %.4f %.4f %.4f %.4f %.4f %.4f %.4f %.4f %.4f", vid,
         (b.origin.x + c.origin.x) * px, (b.origin.y + c.origin.y) * px, c.size.width * px, c.size.height * px,
         b.origin.x * px, b.origin.y * px, (b.origin.x + b.size.width) * px, (b.origin.y + b.size.height) * px,
         fmax(fmax(k0, k1), fmax(k2, k3)) * px, k0 * px, k1 * px, k2 * px, k3 * px);
  }
  if (is_page(v)) {
    BOOL becameReady = s && w > 0 && h > 0 && !wasReady;
    if (resized) v.needsSnap = YES;
    if (s && v.needsSnap && (resized || becameReady)) {
      BOOL first = !v.snapTried;
      if (first || becameReady || pictures_read()) [v refreshSnap];
      // Once more at rest: one asked as the size changes may be of the page not laid out for it yet.
      if (!first) {
        v.needsSnap = YES;
        [v scheduleResizeSnap];
      }
    } else if (!s) {
      v.snapTimerGen++;
    }
  }
}

void mb_host_view_place(int32_t vid, double x, double y, double w, double h, double cx0, double cy0, double cx1,
                        double cy1, double r0, double r1, double r2, double r3, int32_t shown) {
  MBNative *v = views[@(vid)];
  if (!v) return;
  BOOL s = shown != 0;
  int wid = active_wid();
  if (!views_frame.active) {
    v.hasPendingPlace = NO;
    v.pendingPlaceFromWid = -1;
    apply_view_place(v, vid, wid, x, y, w, h, cx0, cy0, cx1, cy1, r0, r1, r2, r3, s, NO);
    return;
  }
  if (place_matches_live(v, wid, x, y, w, h, cx0, cy0, cx1, cy1, r0, r1, r2, r3, s)) {
    v.hasPendingPlace = NO;
    v.pendingPlaceFromWid = -1;
    return;
  }
  if (v.hasPendingPlace) {
    MBViewPlace p = v.pendingPlace;
    if (p.wid == wid && p.shown == s && p.x == x && p.y == y && p.w == w && p.h == h && p.cx0 == cx0 &&
        p.cy0 == cy0 && p.cx1 == cx1 && p.cy1 == cy1 && p.r0 == r0 && p.r1 == r1 && p.r2 == r2 && p.r3 == r3) {
      return;
    }
  }
  int oldWid = v.wid;
  BOOL movedWin = v.placed && oldWid != wid;
  BOOL stillAttachedOld =
      movedWin && oldWid >= 0 && oldWid < MB_WINS && views_roots[oldWid] && v.box.superview == views_roots[oldWid];
  if (stillAttachedOld) mark_views_moved(oldWid);
  mark_views_moved(wid);
  v.pendingPlace = (MBViewPlace){.wid = wid,
                                 .x = x, .y = y, .w = w, .h = h,
                                 .cx0 = cx0, .cy0 = cy0, .cx1 = cx1, .cy1 = cy1,
                                 .r0 = r0, .r1 = r1, .r2 = r2, .r3 = r3,
                                 .shown = s};
  v.pendingPlaceFromWid = stillAttachedOld ? oldWid : -1;
  v.hasPendingPlace = YES;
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
  v.hasPendingPlace = NO;
  v.pendingPlaceFromWid = -1;
#if TARGET_OS_OSX
  v.hasPendingGlassAlpha = NO;
  v.hasPendingGlassLook = NO;
  v.hasPendingGlassTint = NO;
#endif
  v.snapAgain = NO;
  v.snapTimerGen++;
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
  } else if (v.kind == 8) {
    vlog(@"view %d: closed", vid);
  } else {
#if TARGET_OS_OSX
    v.pendingFocus = NO;
    [v unwatchFocusWindow];
    leave_page_hover(v, nil);
    resign_page_focus(v);
    set_page_ignores_mouse_move(v, YES);
#endif
    mb_web_clear_find(v);
    close_web(v);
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

#if TARGET_OS_OSX
static BOOL apply_glass_control(MBNative *v, int32_t op, double value) {
  BOOL changed = NO;
  switch (op) {
    case 50: {  // view_op_glass_alpha
      double a = isfinite(value) ? fmax(0.0, fmin(1.0, value)) : 1.0;
      if (a != v.glassAlpha) {
        v.glassAlpha = a;
        v.content.alphaValue = (CGFloat)a;
        changed = YES;
      }
      break;
    }
    case 51: {  // view_op_glass_appearance
      int code = isfinite(value) ? (int)llround(value) : 0;
      if (code != 1 && code != 2) code = 0;
      if (code != v.glassLook) {
        v.glassLook = code;
        NSAppearance *app = nil;
        if (code == 1) app = [NSAppearance appearanceNamed:NSAppearanceNameAqua];
        else if (code == 2) app = [NSAppearance appearanceNamed:NSAppearanceNameDarkAqua];
        v.content.appearance = app;
        changed = YES;
      }
      break;
    }
    case 52: {  // view_op_glass_tint
      uint32_t c = (isfinite(value) && value > 0.0 && value <= 4294967295.0) ? (uint32_t)llround(value) : 0;
      if (c != v.glassTint) {
        v.glassTint = c;
        NSColor *tint = nil;
        if (c != 0) {
          CGFloat r = ((c >> 24) & 0xFF) / 255.0;
          CGFloat g = ((c >> 16) & 0xFF) / 255.0;
          CGFloat b = ((c >> 8) & 0xFF) / 255.0;
          CGFloat a = (c & 0xFF) / 255.0;
          tint = [NSColor colorWithSRGBRed:r green:g blue:b alpha:a];
        }
        if ([v.content respondsToSelector:NSSelectorFromString(@"setTintColor:")]) {
          [v.content setValue:tint forKey:@"tintColor"];
        }
        changed = YES;
      }
      break;
    }
  }
  return changed;
}
#endif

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
  if (v && v.kind == 5 && op == 42) {
    if (v.closed) return;
    browser_set_bottom_inset(v, value);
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
      case 5: if (v.web.canGoBack) [v asksLoad], [v isoAsks:'h' of:[v.web goBack]]; break;
      case 6: if (v.web.canGoForward) [v asksLoad], [v isoAsks:'h' of:[v.web goForward]]; break;
      case 7: [v asksLoad], [v isoAsks:'l' of:value != 0 ? [v.web reloadFromOrigin] : [v.web reload]]; break;
      case 12: [v.web stopLoading], [v isoAsks:'s' of:nil]; break;  // (its load stopped: what came of it stays)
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
#if TARGET_OS_OSX
  if (v && v.kind == 8) {
    if (op != 50 && op != 51 && op != 52) return;
    if (!views_frame.active) {
      if (op == 50) v.hasPendingGlassAlpha = NO;
      else if (op == 51) v.hasPendingGlassLook = NO;
      else if (op == 52) v.hasPendingGlassTint = NO;
      [CATransaction begin];
      [CATransaction setDisableActions:YES];
      BOOL changed = apply_glass_control(v, op, value);
      [CATransaction commit];
      if (changed && v.box.superview && !v.box.hidden) mark_views_moved(v.wid);
      return;
    }
    int effWid = v.hasPendingPlace ? v.pendingPlace.wid : v.wid;
    BOOL effVis = v.hasPendingPlace ? v.pendingPlace.shown : (v.box.superview && !v.box.hidden);
    BOOL dirty = NO;
    switch (op) {
      case 50: {
        double a = isfinite(value) ? fmax(0.0, fmin(1.0, value)) : 1.0;
        if (a == v.glassAlpha) {
          v.hasPendingGlassAlpha = NO;
        } else {
          if (!v.hasPendingGlassAlpha || v.pendingGlassAlpha != a) dirty = YES;
          v.pendingGlassAlpha = a;
          v.hasPendingGlassAlpha = YES;
        }
        break;
      }
      case 51: {
        int code = isfinite(value) ? (int)llround(value) : 0;
        if (code != 1 && code != 2) code = 0;
        if (code == v.glassLook) {
          v.hasPendingGlassLook = NO;
        } else {
          if (!v.hasPendingGlassLook || v.pendingGlassLook != code) dirty = YES;
          v.pendingGlassLook = code;
          v.hasPendingGlassLook = YES;
        }
        break;
      }
      case 52: {
        uint32_t c = (isfinite(value) && value > 0.0 && value <= 4294967295.0) ? (uint32_t)llround(value) : 0;
        if (c == v.glassTint) {
          v.hasPendingGlassTint = NO;
        } else {
          if (!v.hasPendingGlassTint || v.pendingGlassTint != c) dirty = YES;
          v.pendingGlassTint = c;
          v.hasPendingGlassTint = YES;
        }
        break;
      }
    }
    if (dirty && effVis) mark_views_moved(effWid);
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
  if (v.kind == 4 || v.kind == 8) return 1;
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

// ---- for the canvas's view and the renderer ----

// What the app tells a view beyond its controls (host_native.pion view_tell): a script for its page, who takes a
// finger on it, a site's settings.
void mb_host_view_tell(int32_t vid, int32_t what, moonbit_string_t text) {
  MBNative *v = views[@(vid)];
  if (what == 17) {
    NSString *s = mb_ns_from_string(text);
    int32_t req_id = 0, max_dim = 0;
    if (parse_snapshot_tell(s, &req_id, &max_dim)) {
      browser_take_snapshot(v, req_id, max_dim);
    }
    return;
  }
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
  // the preload script of the popup being asked of, its own ("" none) instead of this browser's (popup:configuration:…)
  if (what == 14) {
    if (v.kind == 5) v.popupPreload = t;
    return;
  }
  if (what == 16) {
    if (v.kind == 5) v.popupIsolated = t;
    return;
  }
  if (what == 15) {
    if (v.isoScripts && !v.closed) {
      [v.isoScripts addObject:t];
      [v runIsoScripts];
    }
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
  // page. On iOS 16+, drive WebKit's UIFindSession via UIFindInteractionDelegate without presenting the system find
  // navigator so the canvas view keeps firstResponder; on macOS, use WKWebView findString: with tracked query state.
  if (what == 9) {
    if (v.kind != 5 || v.closed || !v.web) return;
    if (t.length == 0) {
      mb_web_clear_find(v);
      return;
    }
    if (t.length < 2) return;
    unichar dir = [t characterAtIndex:0];
    if (dir != 'f' && dir != 'b') return;
    BOOL backwards = dir == 'b';
    NSString *query = [t substringFromIndex:1];
#if !TARGET_OS_OSX
    if (@available(iOS 16.0, *)) {
      BOOL sameQuery = v.findSession != nil && v.findQuery != nil && [v.findQuery isEqualToString:query];
      if (sameQuery && [v.findSession isKindOfClass:MBWebFindSession.class]) {
        MBWebFindSession *ms = (MBWebFindSession *)v.findSession;
        // Re-search if a completed search had 0 matches so dynamically inserted text can be found on retry.
        if (!ms.searching && ms.resultCount == 0) {
          sameQuery = NO;
        }
      }
      if (!sameQuery) {
        mb_web_clear_find(v);
        v.web.findInteractionEnabled = YES;
        UIFindInteraction *fi = v.web.findInteraction;
        id<UIFindInteractionDelegate> del = fi.delegate;
        UIFindSession *wkSession = (fi && del) ? [del findInteraction:fi sessionForView:v.web] : nil;
        if (!wkSession) return;
        id<UITextSearching> searchable =
            [wkSession isKindOfClass:UITextSearchingFindSession.class]
                ? ((UITextSearchingFindSession *)wkSession).searchableObject
                : nil;
        if (!searchable) return;
        v.findGen++;
        MBWebFindSession *session = [[MBWebFindSession alloc] initWithOwner:v gen:v.findGen searchable:searchable];
        if ([del respondsToSelector:@selector(findInteraction:didBeginFindSession:)]) {
          [del findInteraction:fi didBeginFindSession:session];
        }
        v.findSession = session;
        v.findQuery = query;
        [session startQuery:query backwards:backwards];
      } else if ([v.findSession isKindOfClass:MBWebFindSession.class]) {
        [(MBWebFindSession *)v.findSession stepBackwards:backwards];
      }
      return;
    }
#endif
    if (@available(macOS 11.0, iOS 14.0, *)) {
      v.findQuery = query;
      v.findGen++;
      WKFindConfiguration *fc = [WKFindConfiguration new];
      fc.backwards = backwards;
      fc.caseSensitive = NO;
      fc.wraps = YES;
      [v.web findString:query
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
  note_input(hit);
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

void mb_views_prewarm_release(void) {
#if TARGET_OS_IOS
  prewarm_release_ios();
#endif
}

int mb_views_count(void) { return views ? (int)views.count : 0; }

int mb_views_stream_window(int sid) {
  for (MBNative *v in views.objectEnumerator)
    if (v.streamSid == sid) return v.wid;
  return -1;
}

// what the views in window `wid` said that the app has not taken
int mb_views_said_count(int32_t wid) {
  NSUInteger n = 0;
  for (MBNative *v in views.objectEnumerator)
    if (v.wid == wid) n += v.said.count;
  return (int)n;
}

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
#if TARGET_OS_OSX
  if ([l respondsToSelector:NSSelectorFromString(@"setWindowServerAware:")]) {
    [l setValue:@YES forKey:@"windowServerAware"];
  }
  if ([l respondsToSelector:NSSelectorFromString(@"setAllowsGroupBlending:")]) {
    [l setValue:@YES forKey:@"allowsGroupBlending"];
  }
  NSNull *no_action = [NSNull null];
  l.actions = @{@"position" : no_action, @"bounds" : no_action, @"frame" : no_action, @"filters" : no_action};
#endif
  [c.layer addSublayer:l];
  f.box = b;
  f.content = c;
  f.backdrop = l;
  for (int i = 0; i < MB_FROST_N; i++) f->told[i] = NAN;
  return f;
}

// Frost f put as d says (apple.h), in the frame's transaction.
static void put_frost(MBFrost *f, const double *d) {
  double cw = fmax(0, d[6]), ch = fmax(0, d[7]);
  f.box.frame = CGRectMake(d[0], d[1], fmax(0, d[2] - d[0]), fmax(0, d[3] - d[1]));
  f.content.frame = CGRectMake(d[4] - d[0], d[5] - d[1], cw, ch);
#if TARGET_OS_OSX
  f.box.alphaValue = d[14];
#else
  f.box.alpha = d[14];
#endif
  round_layer(f.content, d[8], d[9], d[10], d[11]);
  if (d[8] == 0 && d[9] == 0 && d[10] == 0 && d[11] == 0) f.content.layer.masksToBounds = YES;
  // (what it blurs reaches past its edge, as the glass's copy does; derive from target size rather than
  // layer.bounds, which can lag view.frame before AppKit attaches or lays out the view)
  double reach = 3 * d[12];
  CGRect contentBounds = CGRectMake(0, 0, cw, ch);
  f.backdrop.frame = CGRectInset(contentBounds, -reach, -reach);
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
int64_t mb_views_z(int32_t vid) {
  int wid = current_wid();
  if (wid < 0 || wid >= MB_WINS) return 0;
  PView *root = views_roots[wid];
  MBNative *v = views ? views[@(vid)] : nil;
  if (!v || v.closed || !root) return 0;
  if (v.hasPendingPlace) {
    BOOL vis = (v.pendingPlace.wid == wid) &&
#if TARGET_OS_OSX
               !(is_page(v) && !v.pendingPlace.shown);
#else
               YES;
#endif
    return vis ? v.z : 0;
  }
  return (v.box.superview == root) ? v.z : 0;
}

static BOOL frost_differs_from_live(int wid, int n, const double *d) {
  if (wid < 0 || wid >= MB_WINS) return NO;
  PView *root = views_roots[wid];
  NSMutableArray<MBFrost *> *frosts = views_frosts[wid];
  int cur_n = frosts ? (int)frosts.count : 0;
  if (n != cur_n) return YES;
  if (n == 0) return NO;
  NSArray<PView *> *sv = root ? root.subviews : nil;
  NSMutableDictionary<NSNumber *, PView *> *last_by_vid = [NSMutableDictionary dictionary];
  for (int i = 0; i < n; i++) {
    MBFrost *f = frosts[i];
    const double *e = d + i * MB_FROST_N;
    int32_t vid = (int32_t)e[15];
    MBNative *under = views[@(vid)];
    BOOL will_be_in_root = NO;
    if (under && !under.closed && root) {
      if (under.hasPendingPlace) {
        will_be_in_root = (under.pendingPlace.wid == wid) &&
#if TARGET_OS_OSX
                          !(is_page(under) && !under.pendingPlace.shown);
#else
                          YES;
#endif
      } else {
        will_be_in_root = (under.box.superview == root);
      }
    }
    if (!will_be_in_root) {
      if (f.box.superview != nil) return YES;
      continue;
    }
    if (under.hasPendingPlace) return YES;
    if (memcmp(f->told, e, sizeof f->told) != 0) return YES;
    NSNumber *vidKey = @(vid);
    PView *below = last_by_vid[vidKey] ?: under.box;
    NSUInteger k = sv ? [sv indexOfObjectIdenticalTo:f.box] : NSNotFound;
    if (k == NSNotFound || k == 0 || sv[k - 1] != below) return YES;
    last_by_vid[vidKey] = f.box;
  }
  return NO;
}

static void apply_views_frost(int wid, int n, const double *d, BOOL from_tx) {
  if (wid < 0 || wid >= MB_WINS) return;
  PView *root = views_roots[wid];
  NSMutableArray<MBFrost *> *frosts = views_frosts[wid];
  if (!n && !frosts.count) return;
  if (!root) return;
  if (!frosts) frosts = views_frosts[wid] = [NSMutableArray new];
  [CATransaction begin];
  [CATransaction setDisableActions:YES];
  NSMutableDictionary<NSNumber *, PView *> *last_by_vid = n > 0 ? [NSMutableDictionary dictionary] : nil;
  for (int i = 0; i < n; i++) {
    const double *e = d + i * MB_FROST_N;
    if (i >= (int)frosts.count) [frosts addObject:new_frost()];
    MBFrost *f = frosts[i];
    int32_t vid = (int32_t)e[15];
    MBNative *under = views[@(vid)];
    if (!under || under.box.superview != root) {
      if (!from_tx && f.box.superview) mark_views_moved(wid);
      [f.box removeFromSuperview];
      continue;
    }
    if (memcmp(f->told, e, sizeof f->told) != 0) {
      put_frost(f, e);
      if (!from_tx) mark_views_moved(wid);
    }
    // just over the view it frosts, over any earlier frosts of that same view in this frame
    NSNumber *vidKey = @(vid);
    PView *below = last_by_vid[vidKey] ?: under.box;
    NSArray<PView *> *sv = root.subviews;
    NSUInteger k = [sv indexOfObjectIdenticalTo:f.box];
    if (k == NSNotFound || k == 0 || sv[k - 1] != below) {
#if TARGET_OS_OSX
      [root addSubview:f.box positioned:NSWindowAbove relativeTo:below];
#else
      [root insertSubview:f.box aboveSubview:below];
#endif
      if (!from_tx) mark_views_moved(wid);
    }
    last_by_vid[vidKey] = f.box;
  }
  for (int i = n; i < (int)frosts.count; i++) {
    MBFrost *f = frosts[i];
    if (!from_tx && f.box.superview) mark_views_moved(wid);
    [f.box removeFromSuperview];
  }
  if ((int)frosts.count > n) [frosts removeObjectsInRange:NSMakeRange((NSUInteger)n, frosts.count - (NSUInteger)n)];
  [CATransaction commit];
}

int mb_views_frost(int n, const double *d) {
  int wid = current_wid();
  if (wid < 0 || wid >= MB_WINS) return 0;
  if (n < 0 || !d) n = 0;
  int can = frost_able();
  if (!can) n = 0;
  if (!views_frame.active) {
    clear_pending_frost_of_window(wid);
    apply_views_frost(wid, n, d, NO);
    return can;
  }
  if (!frost_differs_from_live(wid, n, d)) {
    clear_pending_frost_of_window(wid);
    return can;
  }
  double *copy = NULL;
  if (n > 0) {
    size_t bytes = (size_t)n * MB_FROST_N * sizeof(double);
    copy = malloc(bytes);
    if (!copy) return can;
    memcpy(copy, d, bytes);
  }
  free(pending_frost_data[wid]);
  pending_frost_data[wid] = copy;
  pending_frost_n[wid] = n;
  pending_frost_has[wid] = YES;
  mark_views_moved(wid);
  return can;
}

static void commit_views_tx(int wid) {
  if (wid < 0 || wid >= MB_WINS) return;
  PView *saved_root = views_root;
  views_root = views_roots[wid];
  NSMutableArray<NSNumber *> *place_vids = nil;
  NSMutableArray<NSNumber *> *detach_vids = nil;
  NSMutableArray<NSNumber *> *glass_vids = nil;
  for (NSNumber *key in views) {
    MBNative *v = views[key];
    if (v.closed) continue;
    if (v.hasPendingPlace) {
      if (v.pendingPlace.wid == wid) {
        if (!place_vids) place_vids = [NSMutableArray new];
        [place_vids addObject:key];
      } else if (v.pendingPlaceFromWid == wid) {
        if (!detach_vids) detach_vids = [NSMutableArray new];
        [detach_vids addObject:key];
      }
    }
#if TARGET_OS_OSX
    if (v.kind == 8 && (v.hasPendingGlassAlpha || v.hasPendingGlassLook || v.hasPendingGlassTint)) {
      int effWid = v.hasPendingPlace ? v.pendingPlace.wid : v.wid;
      if (effWid == wid) {
        if (!glass_vids) glass_vids = [NSMutableArray new];
        [glass_vids addObject:key];
      }
    }
#endif
  }
  BOOL has_frost = pending_frost_has[wid];
  if (!place_vids.count && !detach_vids.count && !glass_vids.count && !has_frost) {
    views_root = saved_root;
    return;
  }
  [CATransaction begin];
  [CATransaction setDisableActions:YES];
  for (NSNumber *key in detach_vids) {
    MBNative *v = views[key];
    if (!v || v.closed || !v.hasPendingPlace || v.pendingPlaceFromWid != wid) continue;
    if (views_roots[wid] && v.box.superview == views_roots[wid]) {
#if TARGET_OS_OSX
      if (is_page(v)) {
        leave_page_hover(v, nil);
        resign_page_focus(v);
        set_page_ignores_mouse_move(v, YES);
      }
#endif
      v.box.hidden = YES;
      [v.box removeFromSuperview];
    }
    v.pendingPlaceFromWid = -1;
  }
  for (NSNumber *key in place_vids) {
    MBNative *v = views[key];
    if (!v || v.closed || !v.hasPendingPlace || v.pendingPlace.wid != wid) continue;
    MBViewPlace p = v.pendingPlace;
    v.hasPendingPlace = NO;
    v.pendingPlaceFromWid = -1;
    apply_view_place(v, key.intValue, p.wid, p.x, p.y, p.w, p.h, p.cx0, p.cy0, p.cx1, p.cy1, p.r0, p.r1, p.r2,
                     p.r3, p.shown, YES);
  }
#if TARGET_OS_OSX
  for (NSNumber *key in glass_vids) {
    MBNative *v = views[key];
    if (!v || v.closed) continue;
    if (v.hasPendingGlassAlpha) {
      double a = v.pendingGlassAlpha;
      v.hasPendingGlassAlpha = NO;
      apply_glass_control(v, 50, a);
    }
    if (v.hasPendingGlassLook) {
      int l = v.pendingGlassLook;
      v.hasPendingGlassLook = NO;
      apply_glass_control(v, 51, (double)l);
    }
    if (v.hasPendingGlassTint) {
      uint32_t t = v.pendingGlassTint;
      v.hasPendingGlassTint = NO;
      apply_glass_control(v, 52, (double)t);
    }
  }
#endif
  if (has_frost) {
    int fn = pending_frost_n[wid];
    double *fd = pending_frost_data[wid];
    pending_frost_has[wid] = NO;
    pending_frost_n[wid] = 0;
    pending_frost_data[wid] = NULL;
    apply_views_frost(wid, fn, fd, YES);
    free(fd);
  }
  [CATransaction commit];
  views_root = saved_root;
}

MBViewsFrame mb_views_frame_begin(int wid) {
  MBViewsFrame outer = views_frame;
  views_frame = (MBViewsFrame){.active = 1, .wid = wid, .present_attempted = 0};
  return outer;
}

int mb_views_tx_dirty(int wid) {
  if (wid < 0 || wid >= MB_WINS) return 0;
  if (pending_frost_has[wid]) return 1;
  for (MBNative *v in views.objectEnumerator) {
    if (v.closed) continue;
    if (v.hasPendingPlace && (v.pendingPlace.wid == wid || v.pendingPlaceFromWid == wid)) return 1;
#if TARGET_OS_OSX
    if (v.kind == 8 && (v.hasPendingGlassAlpha || v.hasPendingGlassLook || v.hasPendingGlassTint)) {
      int effWid = v.hasPendingPlace ? v.pendingPlace.wid : v.wid;
      if (effWid == wid) return 1;
    }
#endif
  }
  return 0;
}

void mb_views_on_present(int wid, int presented) {
  if (views_frame.active && views_frame.wid == wid) views_frame.present_attempted = 1;
  if (wid < 0 || wid >= MB_WINS) return;
  if (presented) {
    commit_views_tx(wid);
  } else if (mb_views_tx_dirty(wid)) {
    mark_views_moved(wid);
  }
}

void mb_views_frame_end(MBViewsFrame outer) {
  if (views_frame.active && !views_frame.present_attempted) {
    commit_views_tx(views_frame.wid);
  }
  views_frame = outer;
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

// (those that are seen in the window drawn now, and none of another window's: a snapshot is of that window)
void mb_views_draw_under(CGContextRef ctx, double scale) {
  int wid = mb_render_wid();
  PView *root = views_roots[wid];
  if (!root || !views.count) return;
  size_t H = CGBitmapContextGetHeight(ctx);
  // as they are stacked: the one over the others drawn last
  NSArray<MBNative *> *order = [views.allValues sortedArrayUsingComparator:^NSComparisonResult(MBNative *a, MBNative *b) {
    return a.z < b.z ? NSOrderedAscending : a.z > b.z ? NSOrderedDescending : NSOrderedSame;
  }];
  for (MBNative *v in order) {
    if (v.wid != wid || v.box.superview != root || v.box.hidden) continue;
    if (!v.shown || !v.placed || v.w <= 0 || v.h <= 0 || v.kind == 8) continue;
    CGContextSaveGState(ctx);
    // the app's coordinates: points from the top left
    CGContextTranslateCTM(ctx, 0, H);
    CGContextScaleCTM(ctx, scale, -scale);
    CGContextClipToRect(ctx, CGRectMake(v.cx0, v.cy0, fmax(0, v.cx1 - v.cx0), fmax(0, v.cy1 - v.cy0)));
    CGRect r = CGRectMake(v.x, v.y, v.w, v.h);
    if (!is_page(v)) CGContextSetRGBFillColor(ctx, 0, 0, 0, 1);
    else CGContextSetRGBFillColor(ctx, 1, 1, 1, 1);
    CGContextFillRect(ctx, r);
    CGImageRef img = v.webVideo    ? [v copySnap]
                     : v.kind == 1 ? [v copyFrame]
                     : v.kind == 4 ? mb_stream_copy_image(v.streamSid)
                     : v.kind == 6 ? NULL
                                   : [v copySnap];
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
// sheet either way (UIDocumentPickerViewController exporting a copy), for one
// file at a time (apple_sheet_queue.h).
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
#else
@property(nonatomic, weak) UIViewController *sheet;  // the Files sheet last asked for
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

// (the first answer stands)
static void keep_answer(MBKeep *k, int32_t state, NSString *where) {
  pthread_mutex_lock(&g_keep_mu);
  BOOL publish = !k.ended && k.state == 0;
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
#include "apple_sheet_queue.h"
static MBSheetQueue *keep_sheets(void);

// What the person says in the Files sheet of one keep. The sheet's controller holds it.
@interface MBKeepSheet : NSObject <UIDocumentPickerDelegate>
@property(nonatomic, strong) MBKeep *keep;
@end
@implementation MBKeepSheet
- (void)documentPicker:(UIDocumentPickerViewController *)c didPickDocumentsAtURLs:(NSArray<NSURL *> *)urls {
  vlog(@"keep: exported (a path of %lu)", (unsigned long)urls.firstObject.path.length);
  keep_answer(self.keep, 1, urls.firstObject.lastPathComponent ?: self.keep.name);
}
- (void)documentPickerWasCancelled:(UIDocumentPickerViewController *)c {
  keep_answer(self.keep, 2, nil);
}
@end

// Whether the sheet came up at all. The block UIKit runs once it is up holds this: refusing a sheet, UIKit lets go of
// the block unused, and nothing else tells.
@interface MBKeepAsked : NSObject
@property(nonatomic, strong) MBKeep *keep;  // nil once it is up
@end
@implementation MBKeepAsked
- (void)dealloc {
  MBKeep *k = _keep;
  if (k) dispatch_async(dispatch_get_main_queue(), ^{ [keep_sheets() refused:k]; });
}
@end

#if INVAR_IOS_PHOTOS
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
#endif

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

static BOOL keep_wanted(MBKeep *k) {
  pthread_mutex_lock(&g_keep_mu);
  BOOL wanted = (keeps[@(k.kid)] == k && !k.ended && k.state == 0);
  pthread_mutex_unlock(&g_keep_mu);
  return wanted;
}

static MBSheetResult keep_show(MBKeep *k) {
  if (!keep_wanted(k)) return MBSheetNever;
  UIViewController *top = keep_top();
  if (!top.viewIfLoaded.window || top.isBeingPresented || top.isBeingDismissed) return MBSheetNotNow;
  UIDocumentPickerViewController *c =
      [[UIDocumentPickerViewController alloc] initForExportingURLs:@[ [NSURL fileURLWithPath:k.part] ] asCopy:YES];
  MBKeepSheet *s = [MBKeepSheet new];
  s.keep = k;
  c.delegate = s;
  static char held;
  objc_setAssociatedObject(c, &held, s, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
  k.sheet = c;
  MBKeepAsked *asked = [MBKeepAsked new];
  asked.keep = k;
  [top presentViewController:c
                    animated:YES
                  completion:^{
                    asked.keep = nil;
                    [keep_sheets() shown:k];
                  }];
  return MBSheetAsked;
}

static MBSheetQueue *keep_sheets(void) {
  static MBSheetQueue *q;
  static dispatch_once_t once;
  dispatch_once(&once, ^{
    q = [MBSheetQueue new];
    q.show = ^(MBKeep *k) { return keep_show(k); };
    // (a full screen over it takes its view out of the window)
    q.up = ^BOOL(MBKeep *k) { return k.sheet.presentingViewController || k.sheet.viewIfLoaded.window; };
    // What the person said comes as it leaves (iOS 27.0). With nothing said it was closed by the app: called off, at
    // once where it is gone, and else once there was time to say it.
    q.left = ^(MBKeep *k) {
      dispatch_after(dispatch_time(DISPATCH_TIME_NOW, k.sheet ? (int64_t)kSheetWait : 0), dispatch_get_main_queue(),
                     ^{ keep_answer(k, 2, nil); });
    };
    q.giveUp = ^(MBKeep *k) {
      vlog(@"keep a file (name of %lu): its sheet not shown", (unsigned long)k.name.length);
      keep_answer(k, -1, nil);
    };
  });
  return q;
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
#if !INVAR_IOS_PHOTOS
  if (k.way == 3) mb_not_built_in(@"INVAR_IOS_PHOTOS");  // (kept as Downloads is, then: the Files sheet asks where)
#endif
  dispatch_async(dispatch_get_main_queue(), ^{
    if (!keep_wanted(k)) {
      keep_drop(k);
      return;
    }
#if INVAR_IOS_PHOTOS
    if (k.way == 3) {
      keep_photos(k);
      return;
    }
#endif
    [keep_sheets() add:k];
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
  // one whose bytes are still coming is called off, and on iOS one that waits for its sheet; one being moved or asked
  // about finishes on its own
  if (drop_now) keep_drop(k);
#if !TARGET_OS_OSX
  else {
    dispatch_block_t off = ^{
      if ([keep_sheets() drop:k]) keep_drop(k);
    };
    if (NSThread.isMainThread) off();
    else dispatch_async(dispatch_get_main_queue(), off);
  }
#endif
}
