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
