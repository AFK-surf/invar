// A camera's live preview (kind 6, NativeView::camera) on iOS, for apple_views.m: an AVCaptureSession shown by its own
// preview layer (covering its rect, centred, the front camera mirrored), as web/host.js has it with getUserMedia.
//
// Its frames reach this process only while something is asked of them: the first one shown (its size, and that it
// shows), a frame of brightness (view_control 31) and a frame grabbed (21, 22). The video output's connection is
// turned off once nothing was asked for kCameraLinger, so an idle preview has no frame delivered, copied or queued;
// what reads codes asks again within it, and turns nothing on and off.
//
// Threads: the session is set up, started and stopped on `cq` (each can take long); its frames come on `fq`; all else
// is the main thread's. What `fq` reads is under `_lock`. Each start is of a generation (`gen`): what an older one
// says later is dropped, and a frame counts only from the connection of the camera shown now (`_conn`). Each way the
// window is turned is of a number too (`_turn`): a frame counts only where its connection was set to the last one
// (`_connTurn`), and what one of before was to answer is answered by the next. `cq` waits for `fq`, never the reverse.
// Included by apple_views.m where MB_CAMERA: iOS, and packages/host/tests/apple_views_test.m on macOS, which has no
// camera of its own but holds this to what it says with frames and interruptions it makes itself.
#import "apple_camera_luma.h"

enum { kCameraDenied = -5, kCameraUnavailable = -6 };  // @hostapi.view_camera_denied, view_camera_unavailable
static const double kCameraLinger = 1.0;               // seconds
static const int kCameraLate = 30;                     // frames, about a second's
static void *kCameraScene = &kCameraScene;

#if TARGET_OS_IOS
@interface MBCameraView : UIView
@end
@implementation MBCameraView
+ (Class)layerClass { return [AVCaptureVideoPreviewLayer class]; }
@end
#endif

// (videoOrientation, not iOS 17's videoRotationAngle: iOS 16 has no other, and it means the same of either camera)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
@interface MBCamera : NSObject <AVCaptureVideoDataOutputSampleBufferDelegate>
@property(nonatomic, weak) MBNative *view;
@property(nonatomic) int32_t state;        // as view_info says it: 0 asking, 1 showing, kCamera…
@property(nonatomic) BOOL front;           // the one asked for
@property(nonatomic) int mirrored;         // of the camera got: 1, -1 not, 0 none got yet
@property(nonatomic) double width, height;  // upright; 0 not shown yet
@property(nonatomic, strong) NSData *luma;  // the frame of brightness ready, `lumaW` x `lumaH`
@property(nonatomic) int32_t lumaW, lumaH;
@property(nonatomic, strong) AVCaptureSession *session;
@property(nonatomic, strong) AVCaptureVideoDataOutput *output;
@property(nonatomic, strong) AVCaptureDeviceInput *input;  // cq's
@property(nonatomic, strong) dispatch_queue_t cq, fq;
@property(nonatomic, strong) PView *preview;  // hidden until a frame of the camera asked for shows
@property(nonatomic, strong) AVCaptureVideoPreviewLayer *layer;  // its layer
#if TARGET_OS_IOS
@property(nonatomic, strong) UIWindowScene *scene;  // whose orientation it follows
#endif
@property(nonatomic) BOOL closed;
@end

@implementation MBCamera {
  os_unfair_lock _lock;
  // under _lock
  int _gen;
  AVCaptureConnection *_conn;  // whose frames count: nil while no camera shows
  AVCaptureVideoOrientation _orientation;
  int _turn, _connTurn;        // of `_orientation`, and of the one `_conn` is set to
  double _saidW, _saidH;       // the size of the last frame that counted, 0 none of this camera's yet
  BOOL _saidLay;               // and whether the window lay on its side then
  int _late;                   // how many frames were let by since the window turned (isLate)
  BOOL _resting;               // its connection turned off, or being
  BOOL _wantShow, _connMirrored;
  int _wantLuma, _lumaMax;     // the ask's number, 0 none
  int _wantGrab;               // the view's grabGen, 0 none
  double _grabSide;            // -1: a PNG of the whole frame, else a JPEG at most this large
  double _askedAt;
  // the main thread's
  int _lumaSeq, _lumaOpen;     // the last ask, and it while no frame answered it, else 0
  BOOL _started;  // asked for once: what was asked of it before then waits for its first frame
}

- (instancetype)initWithView:(MBNative *)v front:(BOOL)front {
  if (!(self = [super init])) return nil;
  _lock = OS_UNFAIR_LOCK_INIT;
  _orientation = AVCaptureVideoOrientationPortrait;
  _view = v;
  _front = front;
  _cq = dispatch_queue_create("invar.camera", DISPATCH_QUEUE_SERIAL);
  _fq = dispatch_queue_create("invar.camera.frames",
                              dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_USER_INITIATED, 0));
  _session = [AVCaptureSession new];
#if TARGET_OS_IOS
  // (it hears nothing: the app's audio session is not its to change)
  _session.automaticallyConfiguresApplicationAudioSession = NO;
#endif
  _output = [AVCaptureVideoDataOutput new];
  _output.alwaysDiscardsLateVideoFrames = YES;
  _output.videoSettings =
      @{(__bridge NSString *)kCVPixelBufferPixelFormatTypeKey : @(kCVPixelFormatType_420YpCbCr8BiPlanarFullRange)};
  [_output setSampleBufferDelegate:self queue:_fq];
#if TARGET_OS_IOS
  _preview = [[MBCameraView alloc] initWithFrame:CGRectZero];
  _preview.userInteractionEnabled = NO;
  _preview.autoresizingMask = UIViewAutoresizingFlexibleWidth | UIViewAutoresizingFlexibleHeight;
  _layer = (AVCaptureVideoPreviewLayer *)_preview.layer;
  _layer.videoGravity = AVLayerVideoGravityResizeAspectFill;
  _layer.session = _session;
#else
  _preview = [[PView alloc] initWithFrame:CGRectZero];
#endif
  _preview.hidden = YES;
  NSNotificationCenter *nc = NSNotificationCenter.defaultCenter;
  [nc addObserver:self selector:@selector(interrupted:) name:AVCaptureSessionWasInterruptedNotification object:_session];
  [nc addObserver:self selector:@selector(resumed:) name:AVCaptureSessionInterruptionEndedNotification object:_session];
  [nc addObserver:self selector:@selector(broke:) name:AVCaptureSessionRuntimeErrorNotification object:_session];
  return self;
}

// Nothing of what was asked before counts from here on, on any thread; the new generation.
- (int)turnOver {
  self.luma = nil;
  self.width = self.height = 0;
  self.mirrored = 0;
  if (_started) _lumaOpen = 0;
  os_unfair_lock_lock(&_lock);
  int gen = ++_gen;
  _conn = nil;
  _saidW = _saidH = 0;
  _wantShow = NO;
  if (_started) _wantLuma = 0;
  _wantGrab = 0;
  os_unfair_lock_unlock(&_lock);
  // (a frame being grabbed: none comes of it)
  MBNative *v = self.view;
  if (v && !v.closed && v.stillState == 1) [self noGrab];
  return gen;
}

- (int)gen {
  os_unfair_lock_lock(&_lock);
  int gen = _gen;
  os_unfair_lock_unlock(&_lock);
  return gen;
}

- (BOOL)isNow:(int)gen { return [self gen] == gen; }

// (and the window not turned since)
- (BOOL)isNow:(int)gen turn:(int)turn {
  os_unfair_lock_lock(&_lock);
  BOOL now = _gen == gen && _turn == turn;
  os_unfair_lock_unlock(&_lock);
  return now;
}

// The camera asked for (again): the permission, then the session. Also how it comes back once an interruption ends.
- (void)start {
  if (self.closed) return;
  int gen = [self turnOver];
  _started = YES;
  self.state = 0;
  self.preview.hidden = YES;
  [self followScene];
  [self.view stood];
  [self permit:gen];
}

// (as its view opens: once the app has it, unless it was turned already)
- (void)startFirst {
  if (!_started) [self start];
}

- (void)permit:(int)gen {
  // (a scripted run asks the person nothing: ios_app.m's mb_host_permission_request)
  if (invar_getenv("INVAR_SCRIPT") || invar_getenv("INVAR_DRIVE") || invar_getenv("INVAR_DRIVE_B64")) {
    [self fail:kCameraUnavailable];
    return;
  }
  AVAuthorizationStatus st = [AVCaptureDevice authorizationStatusForMediaType:AVMediaTypeVideo];
  if (st == AVAuthorizationStatusAuthorized) {
    [self open:gen];
  } else if (st == AVAuthorizationStatusNotDetermined) {
    // (an app that says no reason is ended by the system as it asks)
    id why = [NSBundle.mainBundle objectForInfoDictionaryKey:@"NSCameraUsageDescription"];
    if (![why isKindOfClass:NSString.class] || ![(NSString *)why length]) {
      vlog(@"view %d: no NSCameraUsageDescription in Info.plist: no camera", self.view.vid);
      [self fail:kCameraUnavailable];
      return;
    }
    __weak MBCamera *weak = self;
    [AVCaptureDevice requestAccessForMediaType:AVMediaTypeVideo
                             completionHandler:^(BOOL granted) {
                               dispatch_async(dispatch_get_main_queue(), ^{
                                 MBCamera *c = weak;
                                 if (!c || ![c isNow:gen]) return;
                                 if (granted) [c open:gen];
                                 else [c fail:kCameraDenied];
                               });
                             }];
  } else {
    [self fail:kCameraDenied];
  }
}

- (void)open:(int)gen {
  BOOL front = self.front;
  dispatch_async(self.cq, ^{ [self openOnQueue:gen front:front]; });
}

- (void)failLater:(int32_t)code gen:(int)gen {
  dispatch_async(dispatch_get_main_queue(), ^{
    if ([self isNow:gen]) [self fail:code];
  });
}

// (cq) The camera facing as asked, else any there is, the one shown before let go of.
- (void)openOnQueue:(int)gen front:(BOOL)front {
  if (![self isNow:gen]) return;
  AVCaptureSession *s = self.session;
  AVCaptureDevicePosition facing = front ? AVCaptureDevicePositionFront : AVCaptureDevicePositionBack;
  AVCaptureDevice *d = [AVCaptureDevice defaultDeviceWithDeviceType:AVCaptureDeviceTypeBuiltInWideAngleCamera
                                                          mediaType:AVMediaTypeVideo
                                                           position:facing]
                           ?: [AVCaptureDevice defaultDeviceWithMediaType:AVMediaTypeVideo];
  int32_t bad = d ? 0 : kCameraUnavailable;
  [s beginConfiguration];
  if (!d || self.input.device != d) {
    if (self.input) [s removeInput:self.input];
    self.input = nil;
    NSError *e = nil;
    AVCaptureDeviceInput *in = d ? [AVCaptureDeviceInput deviceInputWithDevice:d error:&e] : nil;
    if (in && [s canAddInput:in]) {
      [s addInput:in];
      self.input = in;
    } else if (d) {
      bad = [e.domain isEqualToString:AVFoundationErrorDomain] && e.code == AVErrorApplicationIsNotAuthorizedToUseDevice
                ? kCameraDenied
                : kCameraUnavailable;
    }
  }
  if (!bad && ![s.outputs containsObject:self.output]) {
    if ([s canAddOutput:self.output]) [s addOutput:self.output];
    else bad = kCameraUnavailable;
  }
  AVCaptureConnection *conn = bad ? nil : [self.output connectionWithMediaType:AVMediaTypeVideo];
  if (!bad && !conn) bad = kCameraUnavailable;
  int turn = 0;
  if (conn) {
    // (its frames upright, and never mirrored: what is written in them reads as it is)
    if (conn.supportsVideoMirroring) {
      conn.automaticallyAdjustsVideoMirroring = NO;
      conn.videoMirrored = NO;
    }
    turn = [self orient:conn];
    conn.enabled = YES;
  }
  [s commitConfiguration];
  if (bad) {
    if (s.running) [s stopRunning];
    [self failLater:bad gen:gen];
    return;
  }
  BOOL mirrored = d.position == AVCaptureDevicePositionUnspecified ? front : d.position == AVCaptureDevicePositionFront;
  dispatch_async(dispatch_get_main_queue(), ^{
    if (![self isNow:gen]) return;
    self.mirrored = mirrored ? 1 : -1;
    AVCaptureConnection *pc = self.layer.connection;
    if (pc.supportsVideoMirroring) {
      pc.automaticallyAdjustsVideoMirroring = NO;
      pc.videoMirrored = mirrored;
    }
    [self orient:pc];
    [self.view stood];
  });
  // (its frames count from here: said to the main thread after the above)
  if (![self take:conn mirrored:mirrored turn:turn gen:gen]) return;
  if (!s.running) [s startRunning];
  BOOL runs = s.running;
#if TARGET_OS_IOS
  // (held by another app, or a call, already: started again once that ends)
  runs = runs && !s.interrupted;
#endif
  if (!runs) [self failLater:kCameraUnavailable gen:gen];
}

// (cq) The frames of `conn`, set to `turn`, count from now on, its first one waited for. NO where another was asked for
// since.
- (BOOL)take:(AVCaptureConnection *)conn mirrored:(BOOL)mirrored turn:(int)turn gen:(int)gen {
  // (the same connection may have been the one before: none of its frames still on their way is this one's first)
  dispatch_sync(self.fq, ^{});
  os_unfair_lock_lock(&_lock);
  BOOL now = _gen == gen;
  if (now) {
    _conn = conn;
    _connTurn = turn;
    _connMirrored = mirrored;
    _wantShow = YES;
    _resting = NO;
    _askedAt = CACurrentMediaTime();
  }
  os_unfair_lock_unlock(&_lock);
  // (turned since it was set, while no connection was known to set again)
  if (now) [self settle];
  return now;
}

// (cq) The connection set to the way the window is turned now, however often it turned meanwhile, and on or off as it is
// to be. The frames made before it was are let by first.
- (void)settle {
  for (;;) {
    os_unfair_lock_lock(&_lock);
    AVCaptureConnection *conn = _conn;
    BOOL set = !conn || _connTurn == _turn;
    os_unfair_lock_unlock(&_lock);
    if (set) break;
    int turn = [self orient:conn];
    dispatch_sync(self.fq, ^{});
    os_unfair_lock_lock(&_lock);
    if (_conn == conn) _connTurn = turn;
    os_unfair_lock_unlock(&_lock);
  }
  [self applyRest];
}

// The camera lost, or none to be had: what was asked of it dropped, the app told so (-1, view_stood) even where it is
// back before its next frame.
- (void)fail:(int32_t)code {
  if (self.closed) return;
  [self turnOver];
  self.state = code;
  self.preview.hidden = YES;
  vlog(@"view %d: camera %@", self.view.vid, code == kCameraDenied ? @"refused" : @"not to be had");
  [self.view tell:-1];
}

- (void)interrupted:(NSNotification *)n {
  NSNumber *why = nil;
#if TARGET_OS_IOS
  why = n.userInfo[AVCaptureSessionInterruptionReasonKey];
#endif
  int gen = [self gen];
  dispatch_async(dispatch_get_main_queue(), ^{
    // (another asked for since: it finds out for itself as it opens)
    if (self.closed || self.state < 0 || ![self isNow:gen]) return;
    vlog(@"view %d: camera interrupted (%@)", self.view.vid, why);
    [self fail:kCameraUnavailable];
  });
}

- (void)resumed:(NSNotification *)n {
  int gen = [self gen];
  dispatch_async(dispatch_get_main_queue(), ^{
    if (self.closed || self.state == 1 || self.state == kCameraDenied) return;
    // (another asked for since: it opens after the end of this one)
    if (self.state == 0 && ![self isNow:gen]) return;
    // (one being started meanwhile: what was asked of it goes with it, and the app is told so)
    if (self.state == 0) [self fail:kCameraUnavailable];
    [self start];
  });
}

- (void)broke:(NSNotification *)n {
  NSError *e = n.userInfo[AVCaptureSessionErrorKey];
  int gen = [self gen];
  dispatch_async(dispatch_get_main_queue(), ^{
    // (of one before the one being opened or shown. One lost meanwhile is not opened by itself: it is heard)
    if (self.closed || (self.state >= 0 && ![self isNow:gen])) return;
    vlog(@"view %d: camera failed: %@", self.view.vid, e.localizedDescription);
    if (self.state >= 0) [self fail:kCameraUnavailable];
#if TARGET_OS_IOS
    // (the system's media services started again: every session of before is to be started again)
    if (e.code == AVErrorMediaServicesWereReset) [self start];
#endif
  });
}

- (void)turn:(BOOL)front {
  if (front == self.front) return;
  self.front = front;
  _started = YES;
  [self start];
}

// ---- upright as the window is ----

// Answers the number of the way it was set to.
- (int)orient:(AVCaptureConnection *)c {
  os_unfair_lock_lock(&_lock);
  AVCaptureVideoOrientation o = _orientation;
  int turn = _turn;
  os_unfair_lock_unlock(&_lock);
  if (c.supportsVideoOrientation && c.videoOrientation != o) c.videoOrientation = o;
  return turn;
}

static BOOL lies(AVCaptureVideoOrientation o) { return o >= AVCaptureVideoOrientationLandscapeRight; }

// The window turned to `o`: the preview at once, its frames as `cq` gets to them, what was asked for left to the first
// one made that way, which also says its size again.
- (void)turnTo:(AVCaptureVideoOrientation)o {
  MBNative *v = self.view;
  int grab = v.stillState == 1 ? v.grabGen : 0;
  os_unfair_lock_lock(&_lock);
  AVCaptureVideoOrientation was = _orientation;
  AVCaptureConnection *conn = _conn;
  if (was != o) {
    _orientation = o;
    _turn++;
    _late = 0;
    if (conn) {
      _wantShow = YES;
      if (_lumaOpen) _wantLuma = _lumaOpen;
      if (grab) _wantGrab = grab;
      _resting = NO;
      _askedAt = CACurrentMediaTime();
    }
  }
  os_unfair_lock_unlock(&_lock);
  if (was == o) return;
  [self orient:self.layer.connection];
  if (conn) dispatch_async(self.cq, ^{ [self settle]; });
  if (lies(o) != lies(was) && self.state == 1) {
    double w = self.width;
    self.width = self.height;
    self.height = w;
    [self.view stood];
  }
}

#if !TARGET_OS_IOS
- (void)followScene {}
#else
- (void)followScene {
  if (self.closed) return;
  UIWindowScene *sc = self.preview.window.windowScene ?: views_root.window.windowScene;
  if (sc && sc != self.scene) {
    // (moved to another window: that one's from now on)
    [self.scene removeObserver:self forKeyPath:@"effectiveGeometry" context:kCameraScene];
    self.scene = sc;
    [sc addObserver:self forKeyPath:@"effectiveGeometry" options:0 context:kCameraScene];
  }
  AVCaptureVideoOrientation o;
  switch (self.scene.effectiveGeometry.interfaceOrientation) {
    case UIInterfaceOrientationPortrait: o = AVCaptureVideoOrientationPortrait; break;
    case UIInterfaceOrientationPortraitUpsideDown: o = AVCaptureVideoOrientationPortraitUpsideDown; break;
    case UIInterfaceOrientationLandscapeLeft: o = AVCaptureVideoOrientationLandscapeLeft; break;
    case UIInterfaceOrientationLandscapeRight: o = AVCaptureVideoOrientationLandscapeRight; break;
    default: return;
  }
  [self turnTo:o];
}

- (void)observeValueForKeyPath:(NSString *)path ofObject:(id)o change:(NSDictionary *)ch context:(void *)ctx {
  if (ctx != kCameraScene) {
    [super observeValueForKeyPath:path ofObject:o change:ch context:ctx];
    return;
  }
  if (NSThread.isMainThread) [self followScene];
  else dispatch_async(dispatch_get_main_queue(), ^{ [self followScene]; });
}
#endif

// ---- its frames ----

// Its connection on or off as `_resting` last said, whichever of the two came last.
- (void)wake {
  os_unfair_lock_lock(&_lock);
  BOOL was = _resting;
  _resting = NO;
  _askedAt = CACurrentMediaTime();
  os_unfair_lock_unlock(&_lock);
  if (was) dispatch_async(self.cq, ^{ [self applyRest]; });
}
- (void)applyRest {
  os_unfair_lock_lock(&_lock);
  AVCaptureConnection *conn = _conn;
  BOOL on = !_resting;
  os_unfair_lock_unlock(&_lock);
  if (conn && conn.enabled != on) conn.enabled = on;
}

// The next frame's brightness, at most `max` on its longer side; one ready and not taken let go of. None of a camera
// that failed; one still opening gives its first frame.
- (void)askLuma:(double)max {
  self.luma = nil;
  int ask = self.state < 0 ? 0 : ++_lumaSeq;
  _lumaOpen = ask;
  os_unfair_lock_lock(&_lock);
  _wantLuma = ask;
  _lumaMax = max >= 1 ? (int)fmin(max, INT32_MAX) : max > 0 ? 1 : 0;
  os_unfair_lock_unlock(&_lock);
  if (ask) [self wake];
}

- (void)noGrab {
  MBNative *v = self.view;
  v.grabGen++;
  v.still = nil;
  v.stillState = -1;
  mb_host_outside(MB_OUTSIDE_GRAB, v.vid, -1);
  mb_host_request_frame();
}

// The next frame grabbed as it shows (mirrored where it is).
- (void)grab:(double)side {
  if (self.state != 1) {
    [self noGrab];
    return;
  }
  MBNative *v = self.view;
  v.still = nil;
  v.stillState = 1;
  int gen = ++v.grabGen;
  os_unfair_lock_lock(&_lock);
  _wantGrab = gen;
  _grabSide = side;
  os_unfair_lock_unlock(&_lock);
  [self wake];
}

- (void)grabStop {
  os_unfair_lock_lock(&_lock);
  _wantGrab = 0;
  os_unfair_lock_unlock(&_lock);
}

// (fq, under _lock) Whether a frame of `w` x `h` is one made before the window turned on its side or back up, which may
// still come once the connection was set: as large as those of before, where the new ones are as wide as those were
// high; or, turned there and back before any frame of it counted, one made in between. It answers nothing and is let by,
// until the first one that counts. What no size tells: a window turned upside down, square frames, and a camera none of
// whose frames counted yet.
// (kCameraLate at most: frames that never change with the window are shown as they are, not waited for forever)
- (BOOL)isLate:(double)w height:(double)h {
  if (!_wantShow || _saidW <= 0 || _saidW == _saidH) return NO;
  BOOL same = lies(_orientation) == _saidLay;
  if (w != (same ? _saidH : _saidW) || h != (same ? _saidW : _saidH)) return NO;
  return _late++ < kCameraLate;
}

// (fq)
- (void)captureOutput:(AVCaptureOutput *)out didOutputSampleBuffer:(CMSampleBufferRef)sb fromConnection:(AVCaptureConnection *)c {
  CVPixelBufferRef pb = CMSampleBufferGetImageBuffer(sb);
  if (!pb) return;
  double w = (double)CVPixelBufferGetWidth(pb), h = (double)CVPixelBufferGetHeight(pb);
  os_unfair_lock_lock(&_lock);
  BOOL now = c == _conn && _connTurn == _turn && ![self isLate:w height:h], lay = lies(_orientation), mirrored = _connMirrored, rest = NO;
  // (another size than the last: said again, whatever it is of)
  BOOL show = _wantShow || w != _saidW || h != _saidH;
  int gen = _gen, turn = _turn, luma = _wantLuma, max = _lumaMax, grab = _wantGrab;
  double side = _grabSide;
  if (now && !show && !luma && !grab && !_resting && CACurrentMediaTime() - _askedAt > kCameraLinger) rest = _resting = YES;
  os_unfair_lock_unlock(&_lock);
  if (rest) dispatch_async(self.cq, ^{ [self applyRest]; });
  if (!now || (!show && !luma && !grab)) return;
  if (show) dispatch_async(dispatch_get_main_queue(), ^{ [self showsWidth:w height:h gen:gen turn:turn]; });
  size_t lw = 0, lh = 0;
  NSData *data = luma ? camera_luma(pb, max, &lw, &lh) : nil;
  if (data) dispatch_async(dispatch_get_main_queue(), ^{ [self lumaReady:data width:lw height:lh ask:luma gen:gen turn:turn]; });
  if (grab) [self grabFrom:pb side:side mirrored:mirrored grab:grab gen:gen turn:turn];
  // (answered; a frame that could not be read leaves the ask to the next, one asked meanwhile stays)
  os_unfair_lock_lock(&_lock);
  if (_gen == gen && _turn == turn) {
    if (show) {
      _wantShow = NO;
      _saidW = w;
      _saidH = h;
      _saidLay = lay;
    }
    if (data && _wantLuma == luma) _wantLuma = 0;
    if (_wantGrab == grab) _wantGrab = 0;
  }
  os_unfair_lock_unlock(&_lock);
}

static NSData *camera_luma(CVPixelBufferRef pb, int max, size_t *w, size_t *h) {
  if (CVPixelBufferGetPixelFormatType(pb) != kCVPixelFormatType_420YpCbCr8BiPlanarFullRange) return nil;
  if (CVPixelBufferLockBaseAddress(pb, kCVPixelBufferLock_ReadOnly) != kCVReturnSuccess) return nil;
  size_t sw = CVPixelBufferGetWidthOfPlane(pb, 0), sh = CVPixelBufferGetHeightOfPlane(pb, 0);
  mb_luma_size(sw, sh, max, w, h);
  NSMutableData *d = [NSMutableData dataWithLength:*w * *h];
  int ok = mb_luma_copy(CVPixelBufferGetBaseAddressOfPlane(pb, 0), CVPixelBufferGetBytesPerRowOfPlane(pb, 0), sw, sh,
                        d.mutableBytes, *w, *h);
  CVPixelBufferUnlockBaseAddress(pb, kCVPixelBufferLock_ReadOnly);
  return ok ? d : nil;
}

- (void)showsWidth:(double)w height:(double)h gen:(int)gen turn:(int)turn {
  if (![self isNow:gen turn:turn]) return;
  self.state = 1;
  self.width = w;
  self.height = h;
  self.preview.hidden = NO;
  vlog(@"view %d: camera shows, %.0f x %.0f", self.view.vid, w, h);
  [self.view tell:1];
  [self.view stood];
}

- (void)lumaReady:(NSData *)d width:(size_t)w height:(size_t)h ask:(int)ask gen:(int)gen turn:(int)turn {
  if (![self isNow:gen turn:turn] || ask != _lumaSeq) return;
  _lumaOpen = 0;
  self.luma = d;
  self.lumaW = (int32_t)w;
  self.lumaH = (int32_t)h;
  mb_host_request_frame();
}

- (void)grabFrom:(CVPixelBufferRef)pb side:(double)side mirrored:(BOOL)mirrored grab:(int)grab gen:(int)gen turn:(int)turn {
  CVPixelBufferRetain(pb);
  __weak MBNative *weak = self.view;
  dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
    NSData *file = camera_picture(pb, side, mirrored);
    CVPixelBufferRelease(pb);
    dispatch_async(dispatch_get_main_queue(), ^{
      MBNative *v = weak;
      if (!v || v.closed || v.grabGen != grab || ![self isNow:gen turn:turn]) return;
      v.still = file;
      v.stillState = file ? 2 : -1;
      mb_host_outside(MB_OUTSIDE_GRAB, v.vid, file ? 1 : -1);
      mb_host_request_frame();
    });
  });
}

static NSData *camera_picture(CVPixelBufferRef pb, double side, BOOL mirrored) {
  CGImageRef img = NULL;
  if (VTCreateCGImageFromCVPixelBuffer(pb, NULL, &img) != noErr || !img) return nil;
  if (mirrored) {
    size_t w = CGImageGetWidth(img), h = CGImageGetHeight(img);
    CGColorSpaceRef cs = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    CGContextRef c = CGBitmapContextCreate(NULL, w, h, 8, 0, cs, kCGImageAlphaNoneSkipFirst | kCGBitmapByteOrder32Little);
    CGColorSpaceRelease(cs);
    CGImageRef turned = NULL;
    if (c) {
      CGContextTranslateCTM(c, (CGFloat)w, 0);
      CGContextScaleCTM(c, -1, 1);
      CGContextDrawImage(c, CGRectMake(0, 0, (CGFloat)w, (CGFloat)h), img);
      turned = CGBitmapContextCreateImage(c);
      CGContextRelease(c);
    }
    CGImageRelease(img);
    if (!turned) return nil;
    img = turned;
  }
  NSData *file = nil;
  if (side >= 0) {
    file = mb_apple_encode_frame_jpeg(img, NULL, side);
  } else {
    NSMutableData *png = [NSMutableData new];
    CGImageDestinationRef dst =
        CGImageDestinationCreateWithData((__bridge CFMutableDataRef)png, CFSTR("public.png"), 1, NULL);
    if (dst) {
      CGImageDestinationAddImage(dst, img, NULL);
      if (CGImageDestinationFinalize(dst)) file = png;
      CFRelease(dst);
    }
  }
  CGImageRelease(img);
  return file;
}

- (void)close {
  if (self.closed) return;
  [self turnOver];
  self.closed = YES;
  [NSNotificationCenter.defaultCenter removeObserver:self];
#if TARGET_OS_IOS
  [self.scene removeObserver:self forKeyPath:@"effectiveGeometry" context:kCameraScene];
  self.scene = nil;
#endif
  dispatch_async(self.cq, ^{
    [self.output setSampleBufferDelegate:nil queue:NULL];
    if (self.session.running) [self.session stopRunning];
    if (self.input) [self.session removeInput:self.input];
    self.input = nil;
    // (its layer let go of on the main thread, once the camera is off)
    dispatch_async(dispatch_get_main_queue(), ^{ self.layer.session = nil; });
  });
}
@end
#pragma clang diagnostic pop

static MBNative *open_camera(int32_t vid, NSString *arg) {
  BOOL front = [arg isEqualToString:@"front"];
  if (!front && ![arg isEqualToString:@"back"]) return nil;
  MBNative *v = [MBNative new];
  // (black where there is no picture of it yet, or none any more)
  PView *box = [[PView alloc] initWithFrame:CGRectZero];
#if TARGET_OS_IOS
  box.userInteractionEnabled = NO;
  box.backgroundColor = UIColor.blackColor;
#endif
  MBCamera *c = [[MBCamera alloc] initWithView:v front:front];
  [box addSubview:c.preview];
  v.content = box;
  v.camera = c;
  vlog(@"view %d: open the %@ camera", vid, arg);
  // (told as the app has its ticket: after it opened it)
  dispatch_async(dispatch_get_main_queue(), ^{
    if (!v.closed) [c startFirst];
  });
  return v;
}

// What the app asks of a camera (view_control).
static void camera_control(MBNative *v, int32_t op, double value) {
  switch (op) {
    case 21: [v.camera grab:-1]; break;
    case 22: [v.camera grab:fmax(0, value)]; break;
    case 23:
      [v.camera grabStop];
      if (v.stillState == 1) {
        v.grabGen++;
        v.stillState = 0;
      }
      break;
    case 30: [v.camera turn:value > 0]; break;
    case 31: [v.camera askLuma:value]; break;
  }
}
