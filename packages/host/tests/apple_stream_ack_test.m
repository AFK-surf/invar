// Unit test for `mb_stream_route_acks` and `mb_stream_route_acks_wait` dispatch in
// `packages/host/native/apple_stream.m`: verifies wait-callback precedence, `route_acked`
// reporting `wait_us == 0`, clean fallback when `mb_stream_route_acks_wait(NULL)` clears
// the wait hook, and no-op safety when neither hook is registered.
#include <stdio.h>
#include <stdint.h>
#import "../native/apple_stream.m"

static id<MTLDevice> test_device;
id<MTLDevice> mb_render_device(void) { return test_device; }
void mb_render_set_stream(int32_t sid, id<MTLTexture> tex, int32_t w, int32_t h) {
  (void)sid; (void)tex; (void)w; (void)h;
}
void mb_host_outside(int32_t kind, int32_t id, int32_t state) {
  (void)kind; (void)id; (void)state;
}
static int frames_asked;
void mb_host_request_frame(void) { frames_asked++; }
void mb_host_outside_frame(void) { mb_host_request_frame(); }
moonbit_string_t mb_string_from_ns(NSString *s) {
  (void)s;
  return NULL;
}

static int failed;
#define CHECK(c)                                                      \
  do {                                                                \
    if (!(c)) {                                                       \
      fprintf(stderr, "%s:%d: failed: %s\n", __FILE__, __LINE__, #c); \
      failed = 1;                                                     \
    }                                                                 \
  } while (0)

static int ack_calls;
static double last_ack_route;
static double last_ack_ts;

static int ack_wait_calls;
static double last_wait_route;
static double last_wait_ts;
static uint32_t last_wait_us;

static int on_ack(double route, double ts) {
  ack_calls++;
  last_ack_route = route;
  last_ack_ts = ts;
  return 0;
}

static int on_ack_wait(double route, double ts, uint32_t wait_us) {
  ack_wait_calls++;
  last_wait_route = route;
  last_wait_ts = ts;
  last_wait_us = wait_us;
  return 0;
}

int main(void) {
  // 1. Neither callback set: must be a safe no-op.
  mb_stream_route_acks(NULL);
  mb_stream_route_acks_wait(NULL);
  route_acked(1, 10.0);
  route_acked_wait(1, 11.0, 500u);
  CHECK(ack_calls == 0);
  CHECK(ack_wait_calls == 0);

  // 2. Legacy ack only: both route_acked and route_acked_wait fall back to route_ack.
  mb_stream_route_acks(on_ack);
  route_acked(7, 100.5);
  CHECK(ack_calls == 1);
  CHECK(last_ack_route == 7.0);
  CHECK(last_ack_ts == 100.5);
  CHECK(ack_wait_calls == 0);

  route_acked_wait(7, 101.5, 4200u);
  CHECK(ack_calls == 2);
  CHECK(last_ack_route == 7.0);
  CHECK(last_ack_ts == 101.5);
  CHECK(ack_wait_calls == 0);

  // 3. Wait callback registered: takes precedence over legacy route_ack.
  mb_stream_route_acks_wait(on_ack_wait);
  route_acked_wait(9, 200.25, 18500u);
  CHECK(ack_wait_calls == 1);
  CHECK(last_wait_route == 9.0);
  CHECK(last_wait_ts == 200.25);
  CHECK(last_wait_us == 18500u);
  CHECK(ack_calls == 2);

  // route_acked reports wait_us == 0 through the wait callback.
  route_acked(9, 201.25);
  CHECK(ack_wait_calls == 2);
  CHECK(last_wait_route == 9.0);
  CHECK(last_wait_ts == 201.25);
  CHECK(last_wait_us == 0u);
  CHECK(ack_calls == 2);

  // 4. Clearing wait callback restores fallback to legacy route_ack.
  mb_stream_route_acks_wait(NULL);
  route_acked_wait(11, 300.0, 999u);
  CHECK(ack_calls == 3);
  CHECK(last_ack_route == 11.0);
  CHECK(last_ack_ts == 300.0);
  CHECK(ack_wait_calls == 2);

  mb_stream_route_acks(NULL);

  // 5. An app's own native frames (mb_stream_external_*): nothing without a device or a stream; with them the
  // stream's own texture is what it is drawn with once a frame is said to be in it, remade when its size changes;
  // a BGRA pixel buffer handed over whole is shown as well.
  CHECK(mb_stream_external_bgra(1, 64, 32) == NULL);
  int32_t sid = mb_host_stream_open();
  CHECK(mb_stream_external_bgra(sid, 64, 32) == NULL);
  CHECK(mb_stream_external_pixels(sid, NULL, 1.0) == 0);
  test_device = MTLCreateSystemDefaultDevice();
  if (test_device) {
    void *t = mb_stream_external_bgra(sid, 64, 32);
    CHECK(t != NULL);
    CHECK(mb_stream_external_bgra(sid, 64, 32) == t);
    CHECK(mb_stream_external_bgra(sid, 0, 32) == NULL);
    CHECK(mb_stream_texture(sid) == nil);
    int asked = frames_asked;
    mb_stream_external_wake(sid, 5.0, 64, 32);
    CHECK((__bridge void *)mb_stream_texture(sid) == t);
    CHECK(frames_asked == asked + 1);
    void *t2 = mb_stream_external_bgra(sid, 128, 32);
    CHECK(t2 != NULL && t2 != t);
    CHECK(((__bridge id<MTLTexture>)t2).width == 128);
    mb_stream_external_wake(sid, 6.0, 128, 32);
    CHECK((__bridge void *)mb_stream_texture(sid) == t2);

    NSDictionary *attrs = @{(id)kCVPixelBufferMetalCompatibilityKey : @YES, (id)kCVPixelBufferIOSurfacePropertiesKey : @{}};
    CVPixelBufferRef px = NULL;
    CVPixelBufferCreate(NULL, 48, 24, kCVPixelFormatType_32BGRA, (__bridge CFDictionaryRef)attrs, &px);
    CHECK(px != NULL);
    if (px) {
      CHECK(mb_stream_external_pixels(sid, px, 7.0) == 1);
      id<MTLTexture> shown = mb_stream_texture(sid);
      CHECK(shown != nil && shown.width == 48 && shown.height == 24);
      CVPixelBufferRelease(px);
    }
    mb_host_stream_close(sid);
    CHECK(mb_stream_external_bgra(sid, 64, 32) == NULL);
  } else {
    printf("apple_stream_ack_test: external frames skipped (no Metal device)\n");
  }
  if (failed) return 1;
  printf("apple_stream_ack_test: ok\n");
  return 0;
}
