// Unit test for `mb_stream_route_acks` and `mb_stream_route_acks_wait` dispatch in
// `packages/host/native/apple_stream.m`: verifies wait-callback precedence, `route_acked`
// reporting `wait_us == 0`, clean fallback when `mb_stream_route_acks_wait(NULL)` clears
// the wait hook, and no-op safety when neither hook is registered; plus `mb_apple_hvcc_parse`'s hvcC checks (the
// same as Linux's hvcc_valid and Windows' hvcc_read) and `configure_hevc` letting its format go on one that is not; and
// `avc.h`'s avcC parsing, parameter sets and AVCC-to-Annex B conversion (shared with android_host.c). And an app's own
// pictures on a stream: `apple_stream_video_test.h`.
#include <stdio.h>
#include <stdint.h>
#import <QuartzCore/QuartzCore.h>
#import <VideoToolbox/VideoToolbox.h>

// The host's clock, or the test's own while that says a time (s).
static double test_clock;
static double test_media_time(void) { return test_clock > 0 ? test_clock : CACurrentMediaTime(); }
#define CACurrentMediaTime test_media_time
// The system's video decoder: here it keeps what it is given until the test has it decoded (comes_out).
static NSMutableArray<NSValue *> *in_decoder;
static OSStatus test_decode(VTDecompressionSessionRef session, CMSampleBufferRef sample, VTDecodeFrameFlags how, void *frame,
                            VTDecodeInfoFlags *info) {
  (void)session, (void)sample, (void)how, (void)info;
  [in_decoder addObject:[NSValue valueWithPointer:frame]];
  return noErr;
}
#define VTDecompressionSessionDecodeFrame test_decode
#import "../native/apple_stream.m"

static id<MTLDevice> test_device;
id<MTLDevice> mb_render_device(void) { return test_device; }
int32_t mb_render_color_gamut_requested(void) { return 0; }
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

#include "apple_stream_video_test.h"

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

// An avcC (Baseline-ish header, 4-byte lengths): one 4-byte SPS, one 2-byte PPS.
static const uint8_t TEST_SPS[4] = {0x67, 0x42, 0x00, 0x1f};
static const uint8_t TEST_PPS[2] = {0x68, 0xce};

// Writes an avcC into out: nsps SPS of sps_len bytes and npps PPS of pps_len (each TEST_SPS / TEST_PPS repeated), its
// length size minus one lsm1, then tail bytes as a High-profile one has: how long it is.
static size_t avcc_make(uint8_t *out, int lsm1, int nsps, size_t sps_len, int npps, size_t pps_len,
                        const uint8_t *tail, size_t tail_len) {
  size_t at = 0;
  out[at++] = 1, out[at++] = 0x42, out[at++] = 0x00, out[at++] = 0x1f;
  out[at++] = (uint8_t)(0xfc | lsm1);
  out[at++] = (uint8_t)(0xe0 | nsps);
  for (int i = 0; i < nsps; i++) {
    out[at++] = (uint8_t)(sps_len >> 8), out[at++] = (uint8_t)sps_len;
    for (size_t j = 0; j < sps_len; j++) out[at++] = TEST_SPS[j % sizeof(TEST_SPS)];
  }
  out[at++] = (uint8_t)npps;
  for (int i = 0; i < npps; i++) {
    out[at++] = (uint8_t)(pps_len >> 8), out[at++] = (uint8_t)pps_len;
    for (size_t j = 0; j < pps_len; j++) out[at++] = TEST_PPS[j % sizeof(TEST_PPS)];
  }
  if (tail_len) memcpy(out + at, tail, tail_len), at += tail_len;
  return at;
}

static void test_avc_parse_and_annexb(void) {
  uint8_t b[512];
  mb_avc_config c;

  // --- mb_avc_parse ---
  size_t n = avcc_make(b, 3, 1, 4, 1, 2, NULL, 0);
  CHECK(n == 6 + 2 + 4 + 1 + 2 + 2);
  CHECK(mb_avc_parse(b, n, &c) == 1);
  CHECK(c.length_size == 4 && c.nsps == 1 && c.npps == 1);
  CHECK(c.sps[0] == b + 8 && c.sps_len[0] == 4 && memcmp(c.sps[0], TEST_SPS, 4) == 0);
  CHECK(c.pps[0] == b + 15 && c.pps_len[0] == 2 && memcmp(c.pps[0], TEST_PPS, 2) == 0);
  // the length sizes it may say: 1, 2 and 4
  b[4] = 0xfc;
  CHECK(mb_avc_parse(b, n, &c) == 1 && c.length_size == 1);
  b[4] = 0xfd;
  CHECK(mb_avc_parse(b, n, &c) == 1 && c.length_size == 2);
  b[4] = 0xfe;  // 3: none a decoder takes
  CHECK(mb_avc_parse(b, n, &c) == 0);
  b[4] = 0xff;
  // a High-profile one's chroma and bit depth bytes after the PPS: read past, not into the sets
  const uint8_t high[4] = {0xfd, 0xf8, 0xf8, 0x00};
  n = avcc_make(b, 3, 1, 4, 1, 2, high, sizeof(high));
  CHECK(mb_avc_parse(b, n, &c) == 1 && c.nsps == 1 && c.npps == 1 && c.pps_len[0] == 2);
  // no PPS at all: still one
  n = avcc_make(b, 3, 1, 4, 0, 0, NULL, 0);
  CHECK(mb_avc_parse(b, n, &c) == 1 && c.nsps == 1 && c.npps == 0);
  // no SPS: not one
  n = avcc_make(b, 3, 0, 0, 1, 2, NULL, 0);
  CHECK(mb_avc_parse(b, n, &c) == 0);
  // as many sets as kept, and one more
  n = avcc_make(b, 3, MB_AVC_SETS, 4, MB_AVC_SETS, 2, NULL, 0);
  CHECK(mb_avc_parse(b, n, &c) == 1 && c.nsps == MB_AVC_SETS && c.npps == MB_AVC_SETS);
  n = avcc_make(b, 3, MB_AVC_SETS + 1, 4, 1, 2, NULL, 0);
  CHECK(mb_avc_parse(b, n, &c) == 0);
  n = avcc_make(b, 3, 1, 4, MB_AVC_SETS + 1, 2, NULL, 0);
  CHECK(mb_avc_parse(b, n, &c) == 0);
  // another version; too short; no bytes; nowhere to put it
  n = avcc_make(b, 3, 1, 4, 1, 2, NULL, 0);
  b[0] = 2;
  CHECK(mb_avc_parse(b, n, &c) == 0);
  b[0] = 1;
  CHECK(mb_avc_parse(b, 6, &c) == 0);
  CHECK(mb_avc_parse(NULL, n, &c) == 0);
  CHECK(mb_avc_parse(NULL, 0, &c) == 0);
  CHECK(mb_avc_parse(b, n, NULL) == 0);
  // cut anywhere short of its end: in the SPS's length, its bytes, the PPS count, the PPS's length or bytes
  for (size_t cut = 7; cut < n; cut++) CHECK(mb_avc_parse(b, cut, &c) == 0);
  // an empty set, of either kind
  n = avcc_make(b, 3, 1, 0, 1, 2, NULL, 0);
  CHECK(mb_avc_parse(b, n, &c) == 0);
  n = avcc_make(b, 3, 1, 4, 1, 0, NULL, 0);
  CHECK(mb_avc_parse(b, n, &c) == 0);
  // a set saying it runs past the end (the largest length there is)
  n = avcc_make(b, 3, 1, 4, 1, 2, NULL, 0);
  b[6] = 0xff, b[7] = 0xff;
  CHECK(mb_avc_parse(b, n, &c) == 0);
  b[6] = 0x00, b[7] = 0x04;
  b[13] = 0xff, b[14] = 0xff;
  CHECK(mb_avc_parse(b, n, &c) == 0);

  // --- mb_avc_csd ---
  n = avcc_make(b, 3, 2, 4, 1, 2, NULL, 0);
  CHECK(mb_avc_parse(b, n, &c) == 1);
  CHECK(mb_avc_csd(&c, 0, NULL, 0) == 2 * (4 + 4));
  CHECK(mb_avc_csd(&c, 1, NULL, 0) == 4 + 2);
  uint8_t out[64];
  memset(out, 0xaa, sizeof(out));
  // too little room: the size, nothing written
  CHECK(mb_avc_csd(&c, 0, out, 15) == 16);
  for (size_t i = 0; i < sizeof(out); i++) CHECK(out[i] == 0xaa);
  // room but nowhere: the size, nothing touched
  CHECK(mb_avc_csd(&c, 0, NULL, sizeof(out)) == 16);
  CHECK(mb_avc_csd(NULL, 0, out, sizeof(out)) == 0);
  const uint8_t want_sps[16] = {0, 0, 0, 1, 0x67, 0x42, 0x00, 0x1f, 0, 0, 0, 1, 0x67, 0x42, 0x00, 0x1f};
  CHECK(mb_avc_csd(&c, 0, out, 16) == 16 && memcmp(out, want_sps, 16) == 0 && out[16] == 0xaa);
  memset(out, 0xaa, sizeof(out));
  const uint8_t want_pps[6] = {0, 0, 0, 1, 0x68, 0xce};
  CHECK(mb_avc_csd(&c, 1, out, sizeof(out)) == 6 && memcmp(out, want_pps, 6) == 0 && out[6] == 0xaa);
  n = avcc_make(b, 3, 1, 4, 0, 0, NULL, 0);
  CHECK(mb_avc_parse(b, n, &c) == 1);
  CHECK(mb_avc_csd(&c, 1, NULL, 0) == 0);
  memset(out, 0xaa, sizeof(out));
  CHECK(mb_avc_csd(&c, 1, out, sizeof(out)) == 0 && out[0] == 0xaa);

  // --- mb_avc_annexb_size / mb_avc_annexb: two NALs (3 bytes, 1 byte) under each length size ---
  const uint8_t want[12] = {0, 0, 0, 1, 0x65, 0x88, 0x84, 0, 0, 0, 1, 0x06};
  for (int ls = 1; ls <= 4; ls++) {
    if (ls == 3) continue;
    uint8_t f[16];
    size_t fn = 0;
    for (int i = 1; i < ls; i++) f[fn++] = 0;
    f[fn++] = 3, f[fn++] = 0x65, f[fn++] = 0x88, f[fn++] = 0x84;
    for (int i = 1; i < ls; i++) f[fn++] = 0;
    f[fn++] = 1, f[fn++] = 0x06;
    CHECK(mb_avc_annexb_size(f, fn, ls) == 12);
    memset(out, 0xaa, sizeof(out));
    CHECK(mb_avc_annexb(f, fn, ls, out, sizeof(out)) == 12 && memcmp(out, want, 12) == 0 && out[12] == 0xaa);
    // exactly room for it
    CHECK(mb_avc_annexb(f, fn, ls, out, 12) == 12);
    // too little room, or nowhere: nothing put
    memset(out, 0xaa, sizeof(out));
    CHECK(mb_avc_annexb(f, fn, ls, out, 11) == -1);
    for (size_t i = 0; i < sizeof(out); i++) CHECK(out[i] == 0xaa);
    CHECK(mb_avc_annexb(f, fn, ls, NULL, sizeof(out)) == -1);
    // cut short anywhere but between the NALs (there: the first alone): in a length or in a NAL
    for (size_t cut = 1; cut < fn; cut++)
      CHECK(mb_avc_annexb_size(f, cut, ls) == (cut == (size_t)ls + 3 ? 7 : -1));
    // other length sizes than its own read it wrong
    for (int other = 0; other <= 5; other++)
      if (other != 1 && other != 2 && other != 4) CHECK(mb_avc_annexb_size(f, fn, other) == -1);
  }
  // an empty frame, no bytes, an empty NAL, a NAL running past the end
  const uint8_t one[5] = {0, 0, 0, 1, 0x65};
  CHECK(mb_avc_annexb_size(one, 0, 4) == -1);
  CHECK(mb_avc_annexb_size(NULL, 0, 4) == -1);
  CHECK(mb_avc_annexb_size(NULL, 5, 4) == -1);
  CHECK(mb_avc_annexb(NULL, 5, 4, out, sizeof(out)) == -1);
  CHECK(mb_avc_annexb_size(one, 5, 4) == 5);
  const uint8_t empty[6] = {0, 0, 0, 0, 0, 0};
  CHECK(mb_avc_annexb_size(empty, 6, 4) == -1);
  const uint8_t past[5] = {0, 0, 0, 2, 0x65};
  CHECK(mb_avc_annexb_size(past, 5, 4) == -1);
  const uint8_t huge[5] = {0xff, 0xff, 0xff, 0xff, 0x65};
  CHECK(mb_avc_annexb_size(huge, 5, 4) == -1);
}

static int on_ack_wait(double route, double ts, uint32_t wait_us) {
  ack_wait_calls++;
  last_wait_route = route;
  last_wait_ts = ts;
  last_wait_us = wait_us;
  return 0;
}

int main(void) {
  test_app_pictures();
  test_hvcc_parse();
  test_avc_parse_and_annexb();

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
