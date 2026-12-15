// Included by mac_app.m. Use SDK types for the callbacks, but load the
// framework only when capture is requested, as for single-frame capture.
#import <ScreenCaptureKit/SCStream.h>
#import <ScreenCaptureKit/SCShareableContent.h>
#include <dlfcn.h>
#include <unistd.h>
#include "display_capture_math.h"

static void say_system(NSDictionary *said);

// What the stream sees of this process: the filter leaves the whole app out (so a window opened after it is made is
// out until it is made again: an overlay never captures itself), all but the windows whose numbers `mac_stream_keep`
// gives for the stream's owner, read on the main thread (mac_app.m's: every window not kept out of capture but the
// owner's own; NULL: none, the whole app out). mac_streams_refilter gives the streams the windows again as they change.
static NSSet<NSNumber *> *(*mac_stream_keep)(int32_t owner);

// Of the shareable windows `windows` (SCWindow), those of process `pid` whose window numbers are in `keep`: the windows
// the filter excepts from leaving the app out.
static NSArray *mac_stream_excepted_windows(NSArray *windows, pid_t pid, NSSet<NSNumber *> *keep) {
  NSMutableArray *out = [NSMutableArray array];
  if (!keep.count) return out;
  for (SCWindow *w in windows)
    if (w.owningApplication.processID == pid && [keep containsObject:@(w.windowID)]) [out addObject:w];
  return out;
}

// How many times in a row the filter may fail to be made again before the stream ends with an error.
enum { MB_STREAM_REFILTER_TRIES = 3 };

@interface MBDisplayStream : NSObject <SCStreamOutput, SCStreamDelegate> {
  // Only the serial sample queue touches these fields.
  SCStream *_stream;
  BOOL _stopped, _starting, _busy;
  CGDirectDisplayID _display;
  id _latest;
  // The filter: the windows kept asked for (`kept`, its generation _wanted) and the generation of those the running
  // filter was made for (_made); one asking for the content or making the filter at a time (_filtering, from the
  // first ask through the start, or from an ask again through updateContentFilter's answer), each answer taken once
  // and only while it is the one awaited (_op); failures in a row (_failures). _matched: the kept windows the running
  // filter found in its content and excepts (one kept but not there yet, being made, is asked for again as the app's
  // windows next change).
  // _recheck: the same windows asked for while a filter was being made (one may have been listed since its content
  // was asked for): looked at again once it is made.
  uint64_t _wanted, _made, _op;
  NSSet<NSNumber *> *_matched;
  BOOL _filtering, _recheck;
  int _failures;
}
@property(nonatomic) int32_t handle, layer, owner;
@property(nonatomic) BOOL mipmaps;
@property(nonatomic, strong) dispatch_queue_t samples;
// The app's windows the stream still sees (mac_stream_keep's): set before begin, then only on the sample queue.
@property(nonatomic, copy) NSSet<NSNumber *> *kept;
- (void)begin:(CGDirectDisplayID)display width:(int)w height:(int)h fps:(int)fps;
- (void)refilter:(NSSet<NSNumber *> *)kept;
- (void)cancel;
// (on the sample queue: the generations of the windows kept asked for and made, and whether a filter is being made)
- (uint64_t)filterWanted;
- (uint64_t)filterMade;
- (BOOL)filtering;
// (the class the shareable content is asked of: ScreenCaptureKit's; a test's stand-in in a subclass)
- (Class)contentClass;
// (the filter for `content` excepting `excepted` (its windows kept); a test's stand-in in a subclass)
- (SCContentFilter *)filterFor:(SCShareableContent *)content excepting:(NSArray *)excepted;
@end

// Registry and texture lifetime are confined to the main thread. A callback
// already queued at stop must never write to a reused layer or window.
static MBDisplayStream *mac_streams[MB_CAPTURE_MAX_INFLIGHT];
static int32_t mac_stream_serial;

static MBDisplayStream *mac_stream_for_layer(int32_t layer) {
  for (int i = 0; i < MB_CAPTURE_MAX_INFLIGHT; i++)
    if (mac_streams[i].layer == layer) return mac_streams[i];
  return nil;
}

void mb_host_display_capture_stream_stop(int32_t handle) {
  if (handle <= 0) return;
  for (int i = 0; i < MB_CAPTURE_MAX_INFLIGHT; i++) {
    MBDisplayStream *s = mac_streams[i];
    if (s.handle != handle) continue;
    mac_streams[i] = nil;
    [s cancel];
    return;
  }
}

static mb_capture_inflight mac_captures;
static int mac_captures_inited;

static void mac_display_capture_on_layer_destroy(int32_t layer_id) {
  mb_host_display_capture_stream_stop(mac_stream_for_layer(layer_id).handle);
  if (mac_captures_inited) mb_capture_inflight_cancel_layer(&mac_captures, layer_id);
}

static void mac_capture_init(void) {
  if (!mac_captures_inited) {
    mb_capture_inflight_reset(&mac_captures);
    mb_render_set_layer_destroy_hook(mac_display_capture_on_layer_destroy);
    mac_captures_inited = 1;
  }
}

static void mac_stream_result(MBDisplayStream *s, int w, int h) {
  if (mac_stream_for_layer(s.layer) != s) return;
  if (!w) mb_host_display_capture_stream_stop(s.handle);
  say_system(@{@"display_capture_stream": @{@"id": @(s.handle), @"layer": @(s.layer),
                @"ok": w ? @YES : @NO, @"w": @(w), @"h": @(h)}});
}

static void mac_stream_window_closed(int32_t wid) {
  for (int i = 0; i < MB_CAPTURE_MAX_INFLIGHT; i++) {
    MBDisplayStream *s = mac_streams[i];
    if (s && s.owner == wid) mac_stream_result(s, 0, 0);
  }
}

static NSString *mac_stream_status_key(void) {
  static NSString *status;
  static dispatch_once_t once;
  dispatch_once(&once, ^{
    void *kit = dlopen("/System/Library/Frameworks/ScreenCaptureKit.framework/ScreenCaptureKit", RTLD_LAZY);
    if (!kit) return;
    NSString *const __unsafe_unretained *key = (NSString *const __unsafe_unretained *)dlsym(kit, "SCStreamFrameInfoStatus");
    if (key) status = *key;
  });
  return status;
}

@implementation MBDisplayStream
- (void)fail {
  dispatch_async(dispatch_get_main_queue(), ^{ mac_stream_result(self, 0, 0); });
}

- (void)closeStream {
  SCStream *stream = _stream;
  _stream = nil;
  [stream removeStreamOutput:self type:SCStreamOutputTypeScreen error:NULL];
  // Keep the session alive until the asynchronous stop completes.
  [stream stopCaptureWithCompletionHandler:^(NSError *error) { (void)stream; (void)error; }];
}

- (void)cancel {
  dispatch_async(_samples, ^{
    self->_stopped = YES;
    self->_latest = nil;
    // Do not race startCapture. Its completion closes a cancelled stream.
    if (!self->_starting) [self closeStream];
  });
}

- (void)stream:(SCStream *)stream didStopWithError:(NSError *)error {
  [self fail];
}

// One buffer in flight and one replaceable pending buffer. Even when the
// desktop stops changing during a slow draw, the last complete frame wins.
- (void)submitLatest {
  if (_busy || !_latest || _stopped) return;
  _busy = YES;
  id pixels = _latest;
  _latest = nil;
  dispatch_async(dispatch_get_main_queue(), ^{
    if (mac_stream_for_layer(self.layer) != self) return;
    CVPixelBufferRef px = (__bridge CVPixelBufferRef)pixels;
    int w = (int)CVPixelBufferGetWidth(px), h = (int)CVPixelBufferGetHeight(px);
    // Keep the pool from recycling this buffer until the GPU has read it.
    CVPixelBufferRetain(px);
    BOOL submitted = mb_render_capture_surface(self.layer, CVPixelBufferGetIOSurface(px), w, h, self.mipmaps, ^(BOOL ok) {
      CVPixelBufferRelease(px);
      dispatch_async(dispatch_get_main_queue(), ^{ mac_stream_result(self, ok ? w : 0, ok ? h : 0); });
      if (ok) dispatch_async(self.samples, ^{
        self->_busy = NO;
        [self submitLatest];
      });
    });
    if (!submitted) {
      CVPixelBufferRelease(px);
      mac_stream_result(self, 0, 0);
    }
  });
}

- (void)stream:(SCStream *)stream didOutputSampleBuffer:(CMSampleBufferRef)sample ofType:(SCStreamOutputType)type {
  if (_stopped || type != SCStreamOutputTypeScreen || !CMSampleBufferIsValid(sample)) return;
  NSArray *attachments = (__bridge NSArray *)CMSampleBufferGetSampleAttachmentsArray(sample, false);
  NSNumber *status = attachments.firstObject[mac_stream_status_key()];
  if (!status || status.integerValue != SCFrameStatusComplete) return;
  CVPixelBufferRef px = CMSampleBufferGetImageBuffer(sample);
  if (!px || CVPixelBufferGetPixelFormatType(px) != kCVPixelFormatType_32BGRA || !CVPixelBufferGetIOSurface(px)) {
    [self fail];
    return;
  }
  _latest = (__bridge id)px;
  [self submitLatest];
}

- (Class)contentClass { return NSClassFromString(@"SCShareableContent"); }

// The filter for `content`: the display, this process left out (windows opened after included) but for `excepted`.
// nil where the display or this process is not in `content`.
- (SCContentFilter *)filterFor:(SCShareableContent *)content excepting:(NSArray *)excepted {
  SCDisplay *display = nil;
  for (SCDisplay *d in content.displays) if (d.displayID == _display) display = d;
  SCRunningApplication *app = nil;
  for (SCRunningApplication *a in content.applications) if (a.processID == getpid()) app = a;
  if (!display || !app) return nil;
  SCContentFilter *filter = [NSClassFromString(@"SCContentFilter") alloc];
  return [filter initWithDisplay:display excludingApplications:@[app] exceptingWindows:excepted];
}

// The filter for `content` as the stream's windows kept now (nil: none to be made of it), the kept windows found in
// it put in `matched`.
- (SCContentFilter *)filterFor:(SCShareableContent *)content matched:(NSSet<NSNumber *> **)matched {
  NSArray *excepted = content ? mac_stream_excepted_windows(content.windows, getpid(), self.kept) : @[];
  NSMutableSet<NSNumber *> *found = [NSMutableSet set];
  for (SCWindow *w in excepted) [found addObject:@(w.windowID)];
  *matched = found;
  return content ? [self filterFor:content excepting:excepted] : nil;
}

- (uint64_t)filterWanted { return _wanted; }
- (uint64_t)filterMade { return _made; }
- (BOOL)filtering { return _filtering; }

// An asynchronous answer awaited: its number. Taken (took:) once, only while it is the last awaited.
- (uint64_t)await { return ++_op; }
- (BOOL)took:(uint64_t)op {
  if (op != _op) return NO;
  _op++;
  return YES;
}

// Asked for (the app's windows changed): made again where the windows kept changed, or where the running filter left
// out one of them, not in the content it was made of (numbered by AppKit before the window server listed it). Only as
// the app's windows change: a window kept that never is listed (nothing to share of it) is not asked for in a loop.
- (void)refilter:(NSSet<NSNumber *> *)kept {
  dispatch_async(_samples, ^{
    if (self->_stopped) return;
    NSSet *now = kept ?: [NSSet set];
    BOOL changed = ![now isEqualToSet:self.kept ?: [NSSet set]];
    if (changed) {
      self.kept = now;
      self->_wanted++;
    } else if (self->_starting || self->_filtering) {
      self->_recheck = YES;
    } else {
      [self recheck];
    }
    [self refilterNow];
  });
}

// The filter made for the windows kept now: asked for again where it left out one of them (not in its content).
- (void)recheck {
  _recheck = NO;
  if (_made == _wanted && ![self.kept ?: [NSSet set] isSubsetOfSet:_matched ?: [NSSet set]]) _wanted++;
}

// The running stream's filter made again where the windows kept asked for are not those it was made for: the content
// asked for again, then updateContentFilter, one at a time; what is asked for meanwhile waits for it, then is made in
// turn (the windows kept read as the filter is made, its generation as the content is asked for: a window opened while
// it is asked for, not in that content, is asked for again).
- (void)refilterNow {
  if (_stopped || _starting || _filtering || !_stream || _made == _wanted) return;
  _filtering = YES;
  uint64_t gen = _wanted, op = [self await];
  [[self contentClass] getShareableContentExcludingDesktopWindows:NO onScreenWindowsOnly:NO
                                                 completionHandler:^(id content, NSError *error) {
    dispatch_async(self.samples, ^{
      if (![self took:op]) return;
      if (self->_stopped || !self->_stream) {
        self->_filtering = NO;
        return;
      }
      NSSet<NSNumber *> *matched = nil;
      SCContentFilter *filter = [self filterFor:error ? nil : content matched:&matched];
      if (!filter) {
        [self refilterFailed];
        return;
      }
      uint64_t made = [self await];
      [self->_stream updateContentFilter:filter completionHandler:^(NSError *e) {
        dispatch_async(self.samples, ^{
          if (![self took:made]) return;
          if (self->_stopped) {
            self->_filtering = NO;
            return;
          }
          if (e) {
            [self refilterFailed];
            return;
          }
          self->_filtering = NO;
          self->_made = gen;
          self->_matched = matched;
          self->_failures = 0;
          if (self->_recheck) [self recheck];
          [self refilterNow];
        });
      }];
    });
  }];
}

// The filter not made again: tried again (what it was made for unchanged), the stream ended with an error after
// MB_STREAM_REFILTER_TRIES failures in a row (it would show windows it should not, or not those it should).
- (void)refilterFailed {
  _filtering = NO;
  if (++_failures >= MB_STREAM_REFILTER_TRIES) {
    // (ended here and now: nothing more asked, no frame more taken, before the main thread stops it)
    _stopped = YES;
    _latest = nil;
    [self fail];
    return;
  }
  [self refilterNow];
}

- (void)open:(SCShareableContent *)content display:(CGDirectDisplayID)did width:(int)w height:(int)h fps:(int)fps
          gen:(uint64_t)gen {
  if (_stopped) {
    _filtering = NO;
    return;
  }
  _display = did;
  // This process left out, windows opened after capture starts included, but for the windows kept (mac_stream_keep).
  NSSet<NSNumber *> *matched = nil;
  SCContentFilter *filter = [self filterFor:content matched:&matched];
  SCStreamConfiguration *cfg = [NSClassFromString(@"SCStreamConfiguration") new];
  if (!filter || !cfg) { [self fail]; return; }
  cfg.width = w;
  cfg.height = h;
  cfg.minimumFrameInterval = CMTimeMake(1, fps);
  cfg.queueDepth = 4;
  cfg.pixelFormat = kCVPixelFormatType_32BGRA;
  cfg.colorSpaceName = kCGColorSpaceSRGB;
  cfg.scalesToFit = YES;
  cfg.showsCursor = NO;
  SCStream *stream = [NSClassFromString(@"SCStream") alloc];
  stream = [stream initWithFilter:filter configuration:cfg delegate:self];
  if (![stream addStreamOutput:self type:SCStreamOutputTypeScreen sampleHandlerQueue:_samples error:NULL]) {
    [self fail];
    return;
  }
  _stream = stream;
  _starting = YES;
  uint64_t op = [self await];
  [stream startCaptureWithCompletionHandler:^(NSError *error) {
    dispatch_async(self.samples, ^{
      if (![self took:op]) return;
      self->_starting = NO;
      self->_filtering = NO;
      if (self->_stopped) [self closeStream];
      else if (error) [self fail];
      else {
        // (made for the windows kept as the content was asked for; asked for again since: made again for them)
        self->_made = gen;
        self->_matched = matched;
        if (self->_recheck) [self recheck];
        [self refilterNow];
      }
    });
  }];
}

- (void)begin:(CGDirectDisplayID)did width:(int)w height:(int)h fps:(int)fps {
  dispatch_async(_samples, ^{
    if (!CGPreflightScreenCaptureAccess()) { [self fail]; return; }
    if (!mac_stream_status_key()) { [self fail]; return; }
    Class cls = [self contentClass];
    if (!cls) { [self fail]; return; }
    self->_filtering = YES;
    uint64_t gen = self->_wanted, op = [self await];
    [cls getShareableContentExcludingDesktopWindows:NO onScreenWindowsOnly:NO
                                 completionHandler:^(id content, NSError *error) {
      dispatch_async(self.samples, ^{
        if (![self took:op]) return;
        [self open:error ? nil : content display:did width:w height:h fps:fps gen:gen];
      });
    }];
  });
}
@end

static int32_t mac_stream_begin(int32_t owner, int32_t layer, CGDirectDisplayID did, int w, int h, int fps, int mips) {
  if (mac_stream_serial == INT32_MAX || mac_stream_for_layer(layer)) return 0;
  for (int i = 0; i < MB_CAPTURE_MAX_INFLIGHT; i++) {
    if (mac_streams[i]) continue;
    MBDisplayStream *s = [MBDisplayStream new];
    s.handle = ++mac_stream_serial;
    s.layer = layer;
    s.owner = owner;
    s.mipmaps = mips != 0;
    s.kept = mac_stream_keep ? mac_stream_keep(owner) : [NSSet set];
    s.samples = dispatch_queue_create("invar.display.capture", DISPATCH_QUEUE_SERIAL);
    mac_streams[i] = s;
    [s begin:did width:w height:h fps:fps];
    return s.handle;
  }
  return 0;
}

// The app's windows changed (opened, closed, shown, or kept out of capture or no longer): every stream's filter made
// again for the windows it keeps now (main thread; a stream whose windows kept are the same does nothing).
static void mac_streams_refilter(void) {
  if (!mac_stream_keep) return;
  for (int i = 0; i < MB_CAPTURE_MAX_INFLIGHT; i++) {
    MBDisplayStream *s = mac_streams[i];
    if (s) [s refilter:mac_stream_keep(s.owner)];
  }
}
