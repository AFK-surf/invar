// Unit test for `mb_stream_route_acks` and `mb_stream_route_acks_wait` dispatch in
// `packages/host/native/apple_stream.m`: verifies wait-callback precedence, `route_acked`
// reporting `wait_us == 0`, clean fallback when `mb_stream_route_acks_wait(NULL)` clears
// the wait hook, and no-op safety when neither hook is registered; plus `mb_apple_hvcc_parse`'s hvcC checks (the
// same as Linux's hvcc_valid and Windows' hvcc_read) and `configure_hevc` letting its format go on one that is not.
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

// A 1x1-ish H.265 Main hvcC (VPS at 28, 24 bytes; SPS at 57, 40 bytes; PPS at 102, 7 bytes), as linux_stream_test's.
static const uint8_t TEST_HVCC[109] = {
    0x01, 0x01, 0x60, 0x00, 0x00, 0x00, 0x90, 0x00, 0x00, 0x00, 0x00, 0x00, 0x1e, 0xf0, 0x00, 0xfc,
    0xfd, 0xf8, 0xf8, 0x00, 0x00, 0x0f, 0x03, 0xa0, 0x00, 0x01, 0x00, 0x18, 0x40, 0x01, 0x0c, 0x01,
    0xff, 0xff, 0x01, 0x60, 0x00, 0x00, 0x03, 0x00, 0x90, 0x00, 0x00, 0x03, 0x00, 0x00, 0x03, 0x00,
    0x1e, 0xba, 0x02, 0x40, 0xa1, 0x00, 0x01, 0x00, 0x28, 0x42, 0x01, 0x01, 0x01, 0x60, 0x00, 0x00,
    0x03, 0x00, 0x90, 0x00, 0x00, 0x03, 0x00, 0x00, 0x03, 0x00, 0x1e, 0xa0, 0x20, 0x81, 0x05, 0x96,
    0xea, 0x49, 0x32, 0xbc, 0x05, 0xa0, 0x20, 0x00, 0x00, 0x03, 0x00, 0x20, 0x00, 0x00, 0x03, 0x03,
    0x21, 0xa2, 0x00, 0x01, 0x00, 0x07, 0x44, 0x01, 0xc1, 0x72, 0xb4, 0x22, 0x40
};
enum { HVCC_VPS = 28, HVCC_SPS = 57, HVCC_PPS = 102 };

static int hvcc_ok(const uint8_t *b, size_t n, int max_sets) {
  const uint8_t *sets[3 * MB_AVC_SETS];
  size_t sizes[3 * MB_AVC_SETS];
  int count = -1, length_size = -1;
  int r = mb_apple_hvcc_parse(b, n, sets, sizes, max_sets, &count, &length_size);
  // nothing written out on a record that is not one
  if (!r) CHECK(count == -1 && length_size == -1);
  return r;
}

static void test_hvcc_parse(void) {
  const uint8_t *sets[3 * MB_AVC_SETS];
  size_t sizes[3 * MB_AVC_SETS];
  int count = 0, length_size = 0;
  CHECK(mb_apple_hvcc_parse(TEST_HVCC, sizeof(TEST_HVCC), sets, sizes, 3 * MB_AVC_SETS, &count, &length_size) == 1);
  CHECK(length_size == 4);
  CHECK(count == 3);
  CHECK(sets[0] == TEST_HVCC + HVCC_VPS && sizes[0] == 24);
  CHECK(sets[1] == TEST_HVCC + HVCC_SPS && sizes[1] == 40);
  CHECK(sets[2] == TEST_HVCC + HVCC_PPS && sizes[2] == 7);
  // exactly as many sets as room for
  CHECK(hvcc_ok(TEST_HVCC, sizeof(TEST_HVCC), 3) == 1);

  uint8_t buf[sizeof(TEST_HVCC) + 16];
  // array_completeness clear (as FFmpeg writes it): one still
  memcpy(buf, TEST_HVCC, sizeof(TEST_HVCC));
  buf[23] &= 0x7f, buf[52] &= 0x7f, buf[97] &= 0x7f;
  CHECK(hvcc_ok(buf, sizeof(TEST_HVCC), 3 * MB_AVC_SETS) == 1);

  // an SEI array (type 39, one 4-byte NAL) after the PPS: checked, one, but no set of its own
  memcpy(buf, TEST_HVCC, sizeof(TEST_HVCC));
  buf[22] = 4;
  const uint8_t sei[] = {0x27, 0x00, 0x01, 0x00, 0x04, 0x4e, 0x01, 0x05, 0x80};
  memcpy(buf + sizeof(TEST_HVCC), sei, sizeof(sei));
  count = 0;
  CHECK(mb_apple_hvcc_parse(buf, sizeof(TEST_HVCC) + sizeof(sei), sets, sizes, 3 * MB_AVC_SETS, &count,
                            &length_size) == 1);
  CHECK(count == 3 && sets[2] == buf + HVCC_PPS && sizes[2] == 7);
  // the SEI NAL itself checked as the sets are: its header's type the array's, its temporal id non-zero, whole
  buf[sizeof(TEST_HVCC) + 5] = 0x50;  // type 40 in a type 39 array
  CHECK(hvcc_ok(buf, sizeof(TEST_HVCC) + sizeof(sei), 3 * MB_AVC_SETS) == 0);
  buf[sizeof(TEST_HVCC) + 5] = 0x4e;
  buf[sizeof(TEST_HVCC) + 6] = 0x00;
  CHECK(hvcc_ok(buf, sizeof(TEST_HVCC) + sizeof(sei), 3 * MB_AVC_SETS) == 0);
  buf[sizeof(TEST_HVCC) + 6] = 0x01;
  CHECK(hvcc_ok(buf, sizeof(TEST_HVCC) + sizeof(sei) - 1, 3 * MB_AVC_SETS) == 0);

  // header: none, short, version, lengthSizeMinusOne == 2
  CHECK(hvcc_ok(NULL, 0, 3 * MB_AVC_SETS) == 0);
  CHECK(hvcc_ok(NULL, sizeof(TEST_HVCC), 3 * MB_AVC_SETS) == 0);
  CHECK(hvcc_ok(TEST_HVCC, 22, 3 * MB_AVC_SETS) == 0);
  memcpy(buf, TEST_HVCC, sizeof(TEST_HVCC));
  buf[0] = 2;
  CHECK(hvcc_ok(buf, sizeof(TEST_HVCC), 3 * MB_AVC_SETS) == 0);
  memcpy(buf, TEST_HVCC, sizeof(TEST_HVCC));
  buf[21] = (uint8_t)((buf[21] & ~3u) | 2u);
  CHECK(hvcc_ok(buf, sizeof(TEST_HVCC), 3 * MB_AVC_SETS) == 0);
  // lengthSizeMinusOne 0, 1 and 3 one
  for (unsigned m = 0; m < 4; m++) {
    if (m == 2) continue;
    memcpy(buf, TEST_HVCC, sizeof(TEST_HVCC));
    buf[21] = (uint8_t)((buf[21] & ~3u) | m);
    CHECK(mb_apple_hvcc_parse(buf, sizeof(TEST_HVCC), sets, sizes, 3 * MB_AVC_SETS, &count, &length_size) == 1);
    CHECK(length_size == (int)m + 1);
  }

  // reserved bit 6 of each array
  const size_t arrays[3] = {23, 52, 97};
  for (int i = 0; i < 3; i++) {
    memcpy(buf, TEST_HVCC, sizeof(TEST_HVCC));
    buf[arrays[i]] |= 0x40;
    CHECK(hvcc_ok(buf, sizeof(TEST_HVCC), 3 * MB_AVC_SETS) == 0);
  }

  // an array's header cut short (a fourth array said to be there, none; or only 1 of its 3 bytes)
  memcpy(buf, TEST_HVCC, sizeof(TEST_HVCC));
  buf[22] = 4;
  CHECK(hvcc_ok(buf, sizeof(TEST_HVCC), 3 * MB_AVC_SETS) == 0);
  buf[sizeof(TEST_HVCC)] = 0x27;
  CHECK(hvcc_ok(buf, sizeof(TEST_HVCC) + 1, 3 * MB_AVC_SETS) == 0);
  // a NAL's length cut short (one of its 2 bytes)
  buf[sizeof(TEST_HVCC) + 1] = 0x00, buf[sizeof(TEST_HVCC) + 2] = 0x01, buf[sizeof(TEST_HVCC) + 3] = 0x00;
  CHECK(hvcc_ok(buf, sizeof(TEST_HVCC) + 4, 3 * MB_AVC_SETS) == 0);
  // a NAL cut short (the PPS's last byte missing)
  CHECK(hvcc_ok(TEST_HVCC, sizeof(TEST_HVCC) - 1, 3 * MB_AVC_SETS) == 0);

  // a NAL of length 0
  memcpy(buf, TEST_HVCC, sizeof(TEST_HVCC));
  buf[HVCC_PPS - 2] = 0, buf[HVCC_PPS - 1] = 0;
  CHECK(hvcc_ok(buf, HVCC_PPS, 3 * MB_AVC_SETS) == 0);
  // a PPS of its 2-byte header only (the VPS and SPS sound)
  buf[HVCC_PPS - 1] = 2;
  CHECK(hvcc_ok(buf, HVCC_PPS + 2, 3 * MB_AVC_SETS) == 0);
  // and of 3 bytes: one
  buf[HVCC_PPS - 1] = 3;
  CHECK(hvcc_ok(buf, HVCC_PPS + 3, 3 * MB_AVC_SETS) == 1);

  // forbidden_zero_bit, nuh_temporal_id_plus1 == 0, and a NAL not of its array's type, in each of VPS, SPS and PPS
  const size_t nals[3] = {HVCC_VPS, HVCC_SPS, HVCC_PPS};
  for (int i = 0; i < 3; i++) {
    memcpy(buf, TEST_HVCC, sizeof(TEST_HVCC));
    buf[nals[i]] |= 0x80;
    CHECK(hvcc_ok(buf, sizeof(TEST_HVCC), 3 * MB_AVC_SETS) == 0);
    memcpy(buf, TEST_HVCC, sizeof(TEST_HVCC));
    buf[nals[i] + 1] &= (uint8_t)~7u;
    CHECK(hvcc_ok(buf, sizeof(TEST_HVCC), 3 * MB_AVC_SETS) == 0);
    memcpy(buf, TEST_HVCC, sizeof(TEST_HVCC));
    buf[nals[i]] = (uint8_t)((buf[nals[i]] & 0x81) | (((32 + (i + 1) % 3) & 0x3f) << 1));
    CHECK(hvcc_ok(buf, sizeof(TEST_HVCC), 3 * MB_AVC_SETS) == 0);
  }

  // three VPS and neither SPS nor PPS: as many sets, not one
  uint8_t three[23 + 3 + 3 * 26];
  memcpy(three, TEST_HVCC, 23);
  three[22] = 1;
  three[23] = 0xa0, three[24] = 0x00, three[25] = 0x03;
  for (int i = 0; i < 3; i++) memcpy(three + 26 + i * 26, TEST_HVCC + HVCC_VPS - 2, 26);
  CHECK(hvcc_ok(three, sizeof(three), 3 * MB_AVC_SETS) == 0);
  // no PPS
  memcpy(buf, TEST_HVCC, sizeof(TEST_HVCC));
  buf[22] = 2;
  CHECK(hvcc_ok(buf, 97, 3 * MB_AVC_SETS) == 0);
  // a byte after the last array
  memcpy(buf, TEST_HVCC, sizeof(TEST_HVCC));
  buf[sizeof(TEST_HVCC)] = 0;
  CHECK(hvcc_ok(buf, sizeof(TEST_HVCC) + 1, 3 * MB_AVC_SETS) == 0);
  // more sets than room for
  CHECK(hvcc_ok(TEST_HVCC, sizeof(TEST_HVCC), 2) == 0);
  CHECK(hvcc_ok(TEST_HVCC, sizeof(TEST_HVCC), 0) == 0);
  CHECK(hvcc_ok(TEST_HVCC, sizeof(TEST_HVCC), -1) == 0);

  // configure_hevc: a sound record gives the stream a format; one that is not lets it go and stops (no session)
  int32_t sid = mb_host_stream_open();
  MBStream *s = stream_of(sid);
  CHECK(s != nil);
  if (s) {
    NSData *good = [NSData dataWithBytes:TEST_HVCC length:sizeof(TEST_HVCC)];
    dispatch_sync(s.queue, ^{ configure_hevc(s, good, 64, 64); });
    CHECK(s.format != NULL);
    CHECK(s.lengthSize == 4);
    memcpy(buf, TEST_HVCC, sizeof(TEST_HVCC));
    buf[HVCC_SPS + 1] &= (uint8_t)~7u;
    NSData *bad = [NSData dataWithBytes:buf length:sizeof(TEST_HVCC)];
    dispatch_sync(s.queue, ^{ configure_hevc(s, bad, 64, 64); });
    CHECK(s.format == NULL);
    CHECK(s.session == NULL);
    dispatch_sync(s.queue, ^{ configure_hevc(s, [NSData data], 64, 64); });
    CHECK(s.format == NULL && s.session == NULL);
    mb_host_stream_close(sid);
  }
}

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
  test_hvcc_parse();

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
