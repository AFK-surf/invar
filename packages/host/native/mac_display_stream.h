// Included by mac_app.m. Use SDK types for the callbacks, but load the
// framework only when capture is requested, as for single-frame capture.
#import <ScreenCaptureKit/SCStream.h>
#import <ScreenCaptureKit/SCShareableContent.h>
#include <dlfcn.h>
#include <unistd.h>
#include "display_capture_math.h"

static void say_system(NSDictionary *said);

@interface MBDisplayStream : NSObject <SCStreamOutput, SCStreamDelegate> {
  // Only the serial sample queue touches these fields.
  SCStream *_stream;
  BOOL _stopped, _starting, _busy;
  id _latest;
}
@property(nonatomic) int32_t handle, layer, owner;
@property(nonatomic) BOOL mipmaps;
@property(nonatomic, strong) dispatch_queue_t samples;
- (void)begin:(CGDirectDisplayID)display width:(int)w height:(int)h fps:(int)fps;
- (void)cancel;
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

- (void)open:(SCShareableContent *)content display:(CGDirectDisplayID)did width:(int)w height:(int)h fps:(int)fps {
  if (_stopped) return;
  SCDisplay *display = nil;
  for (SCDisplay *d in content.displays) if (d.displayID == did) display = d;
  SCRunningApplication *app = nil;
  for (SCRunningApplication *a in content.applications) if (a.processID == getpid()) app = a;
  // Exclude this process, including windows opened after capture starts.
  if (!display || !app) { [self fail]; return; }
  SCContentFilter *filter = [NSClassFromString(@"SCContentFilter") alloc];
  filter = [filter initWithDisplay:display excludingApplications:@[app] exceptingWindows:@[]];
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
  [stream startCaptureWithCompletionHandler:^(NSError *error) {
    dispatch_async(self.samples, ^{
      self->_starting = NO;
      if (self->_stopped) [self closeStream];
      else if (error) [self fail];
    });
  }];
}

- (void)begin:(CGDirectDisplayID)did width:(int)w height:(int)h fps:(int)fps {
  dispatch_async(_samples, ^{
    if (!CGPreflightScreenCaptureAccess()) { [self fail]; return; }
    if (!mac_stream_status_key()) { [self fail]; return; }
    Class cls = NSClassFromString(@"SCShareableContent");
    if (!cls) { [self fail]; return; }
    [cls getShareableContentExcludingDesktopWindows:NO onScreenWindowsOnly:NO
                                 completionHandler:^(id content, NSError *error) {
      dispatch_async(self.samples, ^{
        [self open:error ? nil : content display:did width:w height:h fps:fps];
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
    s.samples = dispatch_queue_create("invar.display.capture", DISPATCH_QUEUE_SERIAL);
    mac_streams[i] = s;
    [s begin:did width:w height:h fps:fps];
    return s.handle;
  }
  return 0;
}
