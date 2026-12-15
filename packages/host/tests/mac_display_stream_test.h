// No desktop access, even on a host with screen recording permission.
#define CGPreflightScreenCaptureAccess() false
#import "mac_display_stream.h"
#undef CGPreflightScreenCaptureAccess

static int stream_frames, stream_errors;
static void say_system(NSDictionary *said) {
  NSDictionary *event = said[@"display_capture_stream"];
  if ([event[@"ok"] boolValue]) {
    CHECK([event[@"w"] intValue] == 2 && [event[@"h"] intValue] == 2);
    ++stream_frames;
  } else {
    ++stream_errors;
  }
}

static void wait_for_stream(int *count, int n) {
  NSDate *until = [NSDate dateWithTimeIntervalSinceNow:5];
  while (*count < n && until.timeIntervalSinceNow > 0)
    [[NSRunLoop mainRunLoop] runUntilDate:[NSDate dateWithTimeIntervalSinceNow:0.01]];
  CHECK(*count == n);
}

static void test_display_stream(void) {
  int before = failed;
  const int32_t layer = 4000790;
  mac_capture_init();
  int handle = mac_stream_begin(7, layer, 1, 2, 2, 30, 1);
  CHECK(handle > 0 && !mac_stream_begin(7, layer, 1, 2, 2, 30, 1));
  wait_for_stream(&stream_errors, 1);
  CHECK(!mac_stream_for_layer(layer));
  handle = mac_stream_begin(7, layer, 1, 2, 2, 30, 1);
  CHECK(handle > 0);
  mb_host_layer_destroy(layer);
  CHECK(!mac_stream_for_layer(layer));
  mb_host_display_capture_stream_stop(handle);
  mb_host_display_capture_stream_stop(handle);

  // Feed the real SCStream output callback a synthetic IOSurface.
  CVPixelBufferRef px = NULL;
  NSDictionary *attrs = @{(id)kCVPixelBufferIOSurfacePropertiesKey: @{}, (id)kCVPixelBufferMetalCompatibilityKey: @YES};
  CHECK(CVPixelBufferCreate(NULL, 2, 2, kCVPixelFormatType_32BGRA, (__bridge CFDictionaryRef)attrs, &px) == 0);
  if (!px) return;
  CVPixelBufferLockBaseAddress(px, 0);
  for (int y = 0; y < 2; y++) {
    uint32_t *line = (uint32_t *)((uint8_t *)CVPixelBufferGetBaseAddress(px) + y * CVPixelBufferGetBytesPerRow(px));
    line[0] = 0xff000000;
    line[1] = 0xffff0000;
  }
  CVPixelBufferUnlockBaseAddress(px, 0);
  CMVideoFormatDescriptionRef desc = NULL;
  CMSampleBufferRef sample = NULL;
  CMSampleTimingInfo timing = {CMTimeMake(1, 30), kCMTimeZero, kCMTimeInvalid};
  CHECK(CMVideoFormatDescriptionCreateForImageBuffer(NULL, px, &desc) == 0);
  if (desc) {
    CHECK(CMSampleBufferCreateReadyWithImageBuffer(NULL, px, desc, &timing, &sample) == 0);
    CFRelease(desc);
  }
  CVPixelBufferRelease(px);
  CHECK(mac_stream_status_key() != nil);
  if (!sample) return;
  if (!mac_stream_status_key()) {
    CFRelease(sample);
    return;
  }
  NSArray *attachments = (__bridge NSArray *)CMSampleBufferGetSampleAttachmentsArray(sample, true);
  NSMutableDictionary *info = attachments.firstObject;
  info[mac_stream_status_key()] = @(SCFrameStatusComplete);
  MBDisplayStream *s = [MBDisplayStream new];
  s.samples = dispatch_queue_create("test.capture", DISPATCH_QUEUE_SERIAL);
  s.layer = layer;
  s.handle = ++mac_stream_serial;
  s.owner = 7;
  s.mipmaps = YES;
  mac_streams[0] = s;
  dispatch_sync(s.samples, ^{
    [s stream:(SCStream *)s didOutputSampleBuffer:sample ofType:SCStreamOutputTypeScreen];
  });
  CFRelease(sample);
  wait_for_stream(&stream_frames, 1);
  CHECK(layer_texs[@(layer)].mipmapLevelCount == 2);
  int32_t input = MB_LAYER_TEX + layer;
  uint8_t rgba[16] = {};
  CHECK(mb_host_shader_create(44, "float4 invar_frag(float2 uv) { return invar_tex0_lod(uv, 1.0); }", "", ""));
  CHECK(mb_host_shader_run(44, layer + 1, 1, 1, NULL, 0, &input, 1, 0));
  CHECK(mb_host_layer_read_rgba(layer + 1, rgba, 4) == 4 && abs(rgba[0] - 128) <= 1 && rgba[3] == 255);
  mb_host_shader_destroy(44);
  mb_host_layer_destroy(layer + 1);
  mac_stream_window_closed(7);
  mac_stream_result(s, 2, 2);
  CHECK(!mac_stream_for_layer(layer) && stream_frames == 1 && stream_errors == 2);
  CHECK(mb_render_layer_upload_bgra(layer, 2, 2, rgba, 8));
  CHECK(layer_texs[@(layer)].mipmapLevelCount == 1);
  mb_host_layer_destroy(layer);
  mb_render_set_layer_destroy_hook(NULL);
  if (before == failed) printf("apple_render_veil_test: display stream ok\n");
}

// Stand-ins for ScreenCaptureKit's shareable windows (only what the filter reads of them).
@interface TestShareApp : NSObject
@property(nonatomic) pid_t processID;
@end
@implementation TestShareApp
@end
@interface TestShareWindow : NSObject
@property(nonatomic) CGWindowID windowID;
@property(nonatomic, strong) TestShareApp *owningApplication;
@end
@implementation TestShareWindow
@end
static TestShareWindow *test_share_window(CGWindowID n, pid_t pid) {
  TestShareWindow *w = [TestShareWindow new];
  w.windowID = n;
  w.owningApplication = [TestShareApp new];
  w.owningApplication.processID = pid;
  return w;
}

static NSSet<NSNumber *> *test_kept_now;
static int32_t test_kept_owner = -1;
static NSSet<NSNumber *> *test_keep(int32_t owner) {
  test_kept_owner = owner;
  return test_kept_now;
}

// The windows a stream's filter excepts from leaving this process out: this process's kept ones only; and the
// streams given the windows kept again (mac_streams_refilter), each for its own owner.
static void test_display_stream_kept(void) {
  int before = failed;
  pid_t me = getpid();
  NSArray *windows = @[ test_share_window(10, me), test_share_window(11, me), test_share_window(10, me + 1),
                        test_share_window(12, me + 1), test_share_window(13, me) ];
  NSArray *got = mac_stream_excepted_windows(windows, me, [NSSet setWithArray:@[ @10, @12, @13 ]]);
  CHECK(got.count == 2 && got[0] == windows[0] && got[1] == windows[4]);
  CHECK(mac_stream_excepted_windows(windows, me, [NSSet set]).count == 0);
  CHECK(mac_stream_excepted_windows(windows, me, nil).count == 0);
  CHECK(mac_stream_excepted_windows(@[], me, [NSSet setWithObject:@10]).count == 0);

  // no way to the windows (no app to ask): the whole app left out, as before any is kept
  CHECK(mac_stream_keep == NULL);
  mac_streams_refilter();
  mac_stream_keep = test_keep;
  test_kept_now = [NSSet setWithArray:@[ @10 ]];
  int handle = mac_stream_begin(9, 4000791, 1, 2, 2, 30, 0);
  MBDisplayStream *s = mac_stream_for_layer(4000791);
  CHECK(handle > 0 && s && test_kept_owner == 9 && [s.kept isEqualToSet:test_kept_now]);
  if (s) {
    __block NSSet *seen = nil;
    test_kept_now = [NSSet setWithArray:@[ @10, @13 ]];
    test_kept_owner = -1;
    mac_streams_refilter();
    dispatch_sync(s.samples, ^{ seen = s.kept; });
    CHECK(test_kept_owner == 9 && [seen isEqualToSet:test_kept_now]);
  }
  mb_host_display_capture_stream_stop(handle);
  CHECK(!mac_stream_for_layer(4000791));
  mac_stream_keep = NULL;
  test_kept_now = nil;
  if (before == failed) printf("apple_render_veil_test: display stream kept windows ok\n");
}

// Stand-ins for the shareable content and a running stream: each answer held to be given (or given twice, or late)
// as the test says.
static int sc_fetches, sc_updates, sc_stops;
static void (^sc_reply)(id, NSError *);
static void (^sc_ack)(NSError *);
@interface TestContentSource : NSObject
@end
@implementation TestContentSource
+ (void)getShareableContentExcludingDesktopWindows:(BOOL)desktop
                               onScreenWindowsOnly:(BOOL)on
                                 completionHandler:(void (^)(id, NSError *))done {
  sc_fetches++;
  sc_reply = [done copy];
}
@end
@interface TestStreamStandIn : NSObject
@end
@implementation TestStreamStandIn
- (void)updateContentFilter:(id)filter completionHandler:(void (^)(NSError *))done {
  sc_updates++;
  sc_ack = [done copy];
}
- (BOOL)removeStreamOutput:(id)output type:(NSInteger)type error:(NSError **)error { return YES; }
- (void)stopCaptureWithCompletionHandler:(void (^)(NSError *))done {
  sc_stops++;
  if (done) done(nil);
}
@end
@interface TestContent : NSObject
@property(nonatomic, copy) NSArray *windows;
@end
@implementation TestContent
@end
static TestContent *test_content(NSArray<NSNumber *> *own) {
  TestContent *c = [TestContent new];
  NSMutableArray *windows = [NSMutableArray array];
  for (NSNumber *n in own) [windows addObject:test_share_window(n.unsignedIntValue, getpid())];
  c.windows = windows;
  return c;
}
static NSUInteger test_excepted_count;
@interface TestFilteringStream : MBDisplayStream
@end
@implementation TestFilteringStream
- (Class)contentClass { return TestContentSource.class; }
- (SCContentFilter *)filterFor:(SCShareableContent *)content excepting:(NSArray *)excepted {
  test_excepted_count = excepted.count;
  return (SCContentFilter *)[NSObject new];
}
- (void)attach { _stream = (SCStream *)[TestStreamStandIn new]; }
@end

// The running filter made again: one ask or update at a time, what is asked meanwhile made after; an answer given
// twice or late taken once or not at all; a failed update tried again (bounded, then the stream ends with an error);
// nothing asked or updated once stopped.
static void test_display_stream_refilter(void) {
  int before = failed;
  sc_fetches = sc_updates = sc_stops = 0;
  NSSet *one = [NSSet setWithObject:@1], *two = [NSSet setWithObject:@2];
  NSError *oops = [NSError errorWithDomain:@"test" code:1 userInfo:nil];
  TestFilteringStream *q = [TestFilteringStream new];
  q.samples = dispatch_queue_create("test.refilter", DISPATCH_QUEUE_SERIAL);
  q.layer = 4000792;
  q.handle = ++mac_stream_serial;
  void (^flush)(void) = ^{ dispatch_sync(q.samples, ^{}); };
  __block uint64_t wanted = 0, made = 0;
  __block BOOL busy = NO;
  void (^state)(void) = ^{
    dispatch_sync(q.samples, ^{
      wanted = q.filterWanted;
      made = q.filterMade;
      busy = q.filtering;
    });
  };

  // asked for before the stream runs: kept, made once it runs (the same windows asked for again then)
  [q refilter:one];
  state();
  CHECK(wanted == 1 && made == 0 && sc_fetches == 0 && [q.kept isEqualToSet:one]);
  dispatch_sync(q.samples, ^{ [q attach]; });
  [q refilter:one];
  flush();
  CHECK(sc_fetches == 1);

  // asked for while the content is asked for: waits; the content's answer given twice: one update
  [q refilter:two];
  flush();
  void (^first)(id, NSError *) = sc_reply;
  first(test_content(@[ @1 ]), nil);
  flush();
  first(test_content(@[ @1 ]), nil);
  flush();
  CHECK(sc_fetches == 1 && sc_updates == 1);
  // asked for again before the update's answer: no second update in flight
  [q refilter:one];
  flush();
  CHECK(sc_updates == 1 && sc_fetches == 1);
  state();
  CHECK(wanted == 3 && made == 0 && busy);
  // the update taken: made for what was asked as the content was asked for, then made again for what is asked now
  sc_ack(nil);
  flush();
  state();
  CHECK(made == 1 && busy && sc_fetches == 2);
  // the update fails: not made, asked again; a stale answer after it ignored
  sc_reply(test_content(@[ @1 ]), nil);
  flush();
  void (^failing)(NSError *) = sc_ack;
  failing(oops);
  flush();
  state();
  CHECK(sc_updates == 2 && made == 1 && sc_fetches == 3);
  failing(nil);
  flush();
  state();
  CHECK(made == 1);
  sc_reply(nil, oops);
  flush();
  CHECK(sc_fetches == 4);
  sc_reply(test_content(@[ @1 ]), nil);
  flush();
  sc_ack(nil);
  flush();
  state();
  CHECK(made == 3 && wanted == 3 && !busy && sc_updates == 3 && sc_fetches == 4);
  // the same windows asked for again: nothing to do
  [q refilter:one];
  flush();
  CHECK(sc_fetches == 4);

  // a window kept not yet in the content the filter was made of: left out of it; asked for again (the same windows)
  // as the app's windows next change, made again with it once listed; then nothing more to do
  NSSet *three = [NSSet setWithObject:@3];
  [q refilter:three];
  flush();
  CHECK(sc_fetches == 5);
  sc_reply(test_content(@[ @1 ]), nil);
  flush();
  CHECK(test_excepted_count == 0);
  sc_ack(nil);
  flush();
  state();
  CHECK(made == wanted && !busy && sc_fetches == 5);
  [q refilter:three];
  flush();
  CHECK(sc_fetches == 6);
  sc_reply(test_content(@[ @1, @3 ]), nil);
  flush();
  CHECK(test_excepted_count == 1);
  sc_ack(nil);
  flush();
  [q refilter:three];
  flush();
  state();
  CHECK(sc_fetches == 6 && made == wanted && !busy);

  // the same windows asked for while the filter is being made (the window listed since its content was asked for):
  // looked at again once it is made, made again with it; nothing more once it is in
  NSSet *four = [NSSet setWithObject:@4];
  [q refilter:four];
  flush();
  CHECK(sc_fetches == 7);
  sc_reply(test_content(@[]), nil);
  flush();
  [q refilter:four];
  flush();
  CHECK(sc_updates == 6 && sc_fetches == 7);
  sc_ack(nil);
  flush();
  CHECK(sc_fetches == 8);
  sc_reply(test_content(@[ @4 ]), nil);
  flush();
  CHECK(test_excepted_count == 1);
  sc_ack(nil);
  flush();
  state();
  CHECK(made == wanted && !busy && sc_fetches == 8 && sc_updates == 7);
  // (asked while it is made, all of them found: nothing more)
  [q refilter:one];
  flush();
  sc_reply(test_content(@[ @1 ]), nil);
  flush();
  [q refilter:one];
  flush();
  sc_ack(nil);
  flush();
  state();
  CHECK(made == wanted && !busy && sc_fetches == 9 && sc_updates == 8);

  // failing every time: tried MB_STREAM_REFILTER_TRIES times, then the stream ends with an error (and is stopped)
  int errors = stream_errors;
  mac_streams[0] = q;
  [q refilter:two];
  flush();
  for (int i = 0; i < MB_STREAM_REFILTER_TRIES; i++) {
    sc_reply(nil, oops);
    flush();
  }
  CHECK(sc_fetches == 9 + MB_STREAM_REFILTER_TRIES);
  // (ended on the sample queue at once: asked for again before the main thread stops it, nothing asked)
  [q refilter:one];
  flush();
  CHECK(sc_fetches == 9 + MB_STREAM_REFILTER_TRIES);
  wait_for_stream(&stream_errors, errors + 1);
  flush();
  CHECK(!mac_stream_for_layer(q.layer) && sc_stops == 1 && sc_fetches == 9 + MB_STREAM_REFILTER_TRIES);

  // stopped while the content is asked for: its late answer updates nothing
  TestFilteringStream *r = [TestFilteringStream new];
  r.samples = dispatch_queue_create("test.refilter.late", DISPATCH_QUEUE_SERIAL);
  dispatch_sync(r.samples, ^{ [r attach]; });
  [r refilter:one];
  dispatch_sync(r.samples, ^{});
  CHECK(sc_fetches == 10 + MB_STREAM_REFILTER_TRIES);
  [r cancel];
  dispatch_sync(r.samples, ^{});
  sc_reply(test_content(@[ @1 ]), nil);
  dispatch_sync(r.samples, ^{});
  [r refilter:two];
  dispatch_sync(r.samples, ^{});
  CHECK(sc_updates == 8 && sc_stops == 2 && sc_fetches == 10 + MB_STREAM_REFILTER_TRIES);
  sc_reply = nil;
  sc_ack = nil;
  if (before == failed) printf("apple_render_veil_test: display stream refilter serialized ok\n");
}
