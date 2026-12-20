// Unit and live GStreamer decode tests for Linux H.265 / H.264 streams (linux_stream.c).
// Compile & run:
//   cc -O2 -Wall -Wextra -Werror -Wno-unused-function -Wno-unused-parameter
//     -Ipackages/host/compat -Ipackages/host/native packages/host/tests/linux_stream_test.c
//     $(pkg-config --cflags --libs gdk-pixbuf-2.0 glib-2.0 gobject-2.0 epoxy) -ldl -lm -lpthread
//     -o /tmp/linux_stream_test && INVAR_REQUIRE_GST_HEVC=1 /tmp/linux_stream_test
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

static int g_wakes;
void mb_app_wake(void) { __atomic_add_fetch(&g_wakes, 1, __ATOMIC_SEQ_CST); }

#include <glib.h>
double mb_now_ms(void) { return (double)g_get_monotonic_time() / 1000.0; }

static int g_yuv_draws;
static int g_yuv_w;
static int g_yuv_h;
static size_t g_yuv_size;
static int g_yuv_has_data;

// Stubbed GPU YUV upload: records decoded plane metadata without requiring a GL context.
#include "linux.h"

void mb_yuv_draw(const mb_yuv *f, unsigned *tex, int *tw, int *th) {
  if (!f) return;
  g_yuv_draws++;
  g_yuv_w = f->w;
  g_yuv_h = f->h;
  g_yuv_size = f->size;
  g_yuv_has_data = (f->data != NULL && f->size > 0);
  if (tw) *tw = f->w;
  if (th) *th = f->h;
  if (tex && !*tex) *tex = 1u;
}

moonbit_string_t moonbit_make_string_raw(int32_t len) {
  uint32_t *blk = calloc(1, 8u + (size_t)(len + 1) * sizeof(uint16_t));
  assert(blk != NULL);
  blk[0] = (uint32_t)len;
  blk[1] = 1u;
  return (moonbit_string_t)(blk + 2);
}

static void mb_str_free(moonbit_string_t s) {
  if (!s) return;
  free(((uint32_t *)s) - 2);
}

static void mb_str_to_ascii(moonbit_string_t s, char *buf, size_t cap) {
  int32_t n = s ? Moonbit_array_length(s) : 0;
  size_t k = (size_t)n < cap - 1 ? (size_t)n : cap - 1;
  for (size_t i = 0; i < k; i++) buf[i] = (char)(s[i] & 0x7f);
  buf[k] = '\0';
}

static moonbit_bytes_t mb_bytes_wrap(const uint8_t *src, size_t len, uint32_t **blk_out) {
  uint32_t *blk = calloc(1, 8u + len);
  assert(blk != NULL);
  blk[0] = (uint32_t)len;
  blk[1] = 1u;
  if (len > 0 && src) memcpy(blk + 2, src, len);
  *blk_out = blk;
  return (moonbit_bytes_t)(blk + 2);
}

#include "linux_stream.c"

// Deterministic 64x64 zero-latency HEVC (hvcC + hvc1 IDR AU) and H.264 (avcC + avc IDR AU).
static const uint8_t TEST_HVCC[109] = {
    0x01, 0x01, 0x60, 0x00, 0x00, 0x00, 0x90, 0x00, 0x00, 0x00, 0x00, 0x00, 0x1e, 0xf0, 0x00, 0xfc,
    0xfd, 0xf8, 0xf8, 0x00, 0x00, 0x0f, 0x03, 0xa0, 0x00, 0x01, 0x00, 0x18, 0x40, 0x01, 0x0c, 0x01,
    0xff, 0xff, 0x01, 0x60, 0x00, 0x00, 0x03, 0x00, 0x90, 0x00, 0x00, 0x03, 0x00, 0x00, 0x03, 0x00,
    0x1e, 0xba, 0x02, 0x40, 0xa1, 0x00, 0x01, 0x00, 0x28, 0x42, 0x01, 0x01, 0x01, 0x60, 0x00, 0x00,
    0x03, 0x00, 0x90, 0x00, 0x00, 0x03, 0x00, 0x00, 0x03, 0x00, 0x1e, 0xa0, 0x20, 0x81, 0x05, 0x96,
    0xea, 0x49, 0x32, 0xbc, 0x05, 0xa0, 0x20, 0x00, 0x00, 0x03, 0x00, 0x20, 0x00, 0x00, 0x03, 0x03,
    0x21, 0xa2, 0x00, 0x01, 0x00, 0x07, 0x44, 0x01, 0xc1, 0x72, 0xb4, 0x22, 0x40
};
static const uint8_t TEST_HEVC_AU[24] = {
    0x00, 0x00, 0x00, 0x14, 0x28, 0x01, 0xaf, 0x78, 0xeb, 0x02, 0x01, 0xff,
    0xf6, 0x01, 0x1a, 0x0f, 0x49, 0x96, 0x3f, 0x7a, 0xcd, 0x45, 0x47, 0x9c
};

static const uint8_t TEST_AVCC[39] = {
    0x01, 0x42, 0xc0, 0x0a, 0xff, 0xe1, 0x00, 0x17, 0x67, 0x42, 0xc0, 0x0a, 0xd9, 0x04, 0x26, 0xc0,
    0x44, 0x00, 0x00, 0x03, 0x00, 0x04, 0x00, 0x00, 0x03, 0x00, 0xc8, 0x3c, 0x48, 0x99, 0x20, 0x01,
    0x00, 0x05, 0x68, 0xcb, 0x83, 0xcb, 0x20
};
static const uint8_t TEST_H264_AU[35] = {
    0x00, 0x00, 0x00, 0x1f, 0x65, 0x88, 0x84, 0x0a, 0xf1, 0x18, 0xa0, 0x00,
    0x24, 0x03, 0x1c, 0x00, 0x04, 0x3a, 0xe3, 0x80, 0x00, 0x97, 0xc4, 0x9c,
    0x9c, 0x9d, 0x75, 0xd7, 0x5d, 0x75, 0xd7, 0x5d, 0x75, 0xd7, 0x5e
};

static int poll_event(int32_t id, char *buf, size_t cap, int timeout_ms) {
  for (int elapsed = 0; elapsed < timeout_ms; elapsed += 5) {
    while (g_main_context_iteration(NULL, FALSE)) {}
    int wake = 0;
    mb_linux_stream_tick(&wake);
    moonbit_string_t ev = mb_host_stream_next(id);
    if (Moonbit_array_length(ev) > 0) {
      mb_str_to_ascii(ev, buf, cap);
      mb_str_free(ev);
      return 1;
    }
    mb_str_free(ev);
    usleep(5000);
  }
  return 0;
}

static void test_hvcc_valid_direct(void) {
  // Valid 109-byte HEVC hvcC passes.
  assert(hvcc_valid(TEST_HVCC, (int32_t)sizeof(TEST_HVCC)) == 1);

  // Basic header/length rejections: NULL, short (< 23), wrong configurationVersion, illegal length_size == 3.
  assert(hvcc_valid(NULL, 0) == 0);
  assert(hvcc_valid(TEST_HVCC, 22) == 0);
  uint8_t buf[sizeof(TEST_HVCC) + 4];
  memcpy(buf, TEST_HVCC, sizeof(TEST_HVCC));
  buf[0] = 2;
  assert(hvcc_valid(buf, (int32_t)sizeof(TEST_HVCC)) == 0);

  memcpy(buf, TEST_HVCC, sizeof(TEST_HVCC));
  buf[21] = (uint8_t)((buf[21] & ~3u) | 2u);  // (2 & 3) + 1 == 3 (forbidden by ISO/IEC 14496-15)
  assert(hvcc_valid(buf, (int32_t)sizeof(TEST_HVCC)) == 0);

  // Truncated buffer (missing last PPS byte).
  assert(hvcc_valid(TEST_HVCC, (int32_t)sizeof(TEST_HVCC) - 1) == 0);

  // Trailing garbage byte after last array (at != total).
  memcpy(buf, TEST_HVCC, sizeof(TEST_HVCC));
  buf[sizeof(TEST_HVCC)] = 0x00;
  assert(hvcc_valid(buf, (int32_t)sizeof(TEST_HVCC) + 1) == 0);

  // Clearing array_completeness bit (0x80 -> 0x20/0x21/0x22, as written by FFmpeg) must be accepted.
  const size_t array_offs[3] = {23, 52, 97};
  memcpy(buf, TEST_HVCC, sizeof(TEST_HVCC));
  for (int i = 0; i < 3; i++) buf[array_offs[i]] &= 0x7fu;
  assert(hvcc_valid(buf, (int32_t)sizeof(TEST_HVCC)) == 1);

  // Setting ISO/IEC 14496-15 reserved bit 6 (0x40) on VPS, SPS, or PPS array header must be rejected.
  for (int i = 0; i < 3; i++) {
    memcpy(buf, TEST_HVCC, sizeof(TEST_HVCC));
    buf[array_offs[i]] |= 0x40u;
    assert(hvcc_valid(buf, (int32_t)sizeof(TEST_HVCC)) == 0);
  }

  // NALU forbidden_zero_bit == 1 (VPS NALU starts at offset 28).
  memcpy(buf, TEST_HVCC, sizeof(TEST_HVCC));
  buf[28] |= 0x80u;
  assert(hvcc_valid(buf, (int32_t)sizeof(TEST_HVCC)) == 0);

  // NALU header type mismatch vs array type (change VPS NALU type 32 -> 33 at offset 28).
  memcpy(buf, TEST_HVCC, sizeof(TEST_HVCC));
  buf[28] = (uint8_t)((33u << 1) | (buf[28] & 1u));
  assert(hvcc_valid(buf, (int32_t)sizeof(TEST_HVCC)) == 0);

  // 1-byte NALU (len < 2): keep valid VPS + SPS, shrink only PPS to a 1-byte valid header (type 34)
  // so removing the len < 2 check alone would make hvcc_valid() return 1.
  uint8_t one_byte_pps[97 + 3 + 2 + 1];
  memcpy(one_byte_pps, TEST_HVCC, 97);
  one_byte_pps[97] = 0xa2;   // PPS array (type 34)
  one_byte_pps[98] = 0;
  one_byte_pps[99] = 1;      // 1 unit
  one_byte_pps[100] = 0;
  one_byte_pps[101] = 1;     // len == 1 (< 2)
  one_byte_pps[102] = 0x44;  // forbidden_zero_bit == 0, nalu_type == 34
  assert(hvcc_valid(one_byte_pps, (int32_t)sizeof(one_byte_pps)) == 0);

  // 2-byte header-only NALU (len < 3): keep valid VPS + SPS, shrink only PPS to its valid 2-byte
  // header (0x44 0x01) so removing the len < 3 check alone would make hvcc_valid() return 1.
  uint8_t two_byte_pps[97 + 3 + 2 + 2];
  memcpy(two_byte_pps, TEST_HVCC, 97);
  two_byte_pps[97] = 0xa2;   // PPS array (type 34)
  two_byte_pps[98] = 0;
  two_byte_pps[99] = 1;      // 1 unit
  two_byte_pps[100] = 0;
  two_byte_pps[101] = 2;     // len == 2 (< 3)
  two_byte_pps[102] = 0x44;  // forbidden_zero_bit == 0, nalu_type == 34
  two_byte_pps[103] = 0x01;  // nuh_layer_id == 0, nuh_temporal_id_plus1 == 1
  assert(hvcc_valid(two_byte_pps, (int32_t)sizeof(two_byte_pps)) == 0);

  // nuh_temporal_id_plus1 == 0 (ITU-T H.265 7.4.2.2) on the VPS, SPS, or PPS NALU (headers at 28, 57, 102).
  const size_t nalu_offs[3] = {28, 57, 102};
  for (int i = 0; i < 3; i++) {
    memcpy(buf, TEST_HVCC, sizeof(TEST_HVCC));
    buf[nalu_offs[i] + 1] &= (uint8_t)~7u;
    assert(hvcc_valid(buf, (int32_t)sizeof(TEST_HVCC)) == 0);
  }

  // Missing PPS (only VPS + SPS: first 97 bytes with numOfArrays = 2).
  memcpy(buf, TEST_HVCC, 97);
  buf[22] = 2;
  assert(hvcc_valid(buf, 97) == 0);

  // Missing VPS (only SPS + PPS).
  memcpy(buf, TEST_HVCC, 23);
  buf[22] = 2;
  memcpy(buf + 23, TEST_HVCC + 52, sizeof(TEST_HVCC) - 52);
  assert(hvcc_valid(buf, (int32_t)(23 + sizeof(TEST_HVCC) - 52)) == 0);

  // Missing SPS (only VPS + PPS).
  memcpy(buf, TEST_HVCC, 52);
  buf[22] = 2;
  memcpy(buf + 52, TEST_HVCC + 97, sizeof(TEST_HVCC) - 97);
  assert(hvcc_valid(buf, (int32_t)(52 + sizeof(TEST_HVCC) - 97)) == 0);

  printf("[0. Direct hvcc_valid() ISO/IEC 14496-15 checks] OK\n");
}

static void test_env_disable_and_malformed_hvcc(void) {
  // 1. INVAR_H265=0 must disable H.265 capability and ignore HEVC config calls cleanly.
  assert(setenv("INVAR_H265", "0", 1) == 0);
  assert(mb_host_h265_here() == 0);
  int32_t id_off = mb_host_stream_open();
  uint32_t *blk = NULL;
  moonbit_bytes_t hvcc = mb_bytes_wrap(TEST_HVCC, sizeof(TEST_HVCC), &blk);
  mb_host_stream_hevc(id_off, hvcc, 64, 64);
  Stream *s_off = stream_of(id_off);
  assert(s_off != NULL && s_off->dec == NULL);
  mb_host_stream_close(id_off);
  free(blk);
  assert(unsetenv("INVAR_H265") == 0);

  // 2. Malformed hvcC (< 23 bytes or version != 1) must be rejected without creating a decoder.
  int32_t id_bad = mb_host_stream_open();
  uint8_t short_cfg[16];
  memset(short_cfg, 1, sizeof(short_cfg));
  uint32_t *blk_short = NULL;
  moonbit_bytes_t b_short = mb_bytes_wrap(short_cfg, sizeof(short_cfg), &blk_short);
  mb_host_stream_hevc(id_bad, b_short, 64, 64);
  Stream *s_bad = stream_of(id_bad);
  assert(s_bad != NULL && s_bad->dec == NULL);
  free(blk_short);

  uint8_t bad_ver[23];
  memset(bad_ver, 0, sizeof(bad_ver));
  bad_ver[0] = 2;
  uint32_t *blk_ver = NULL;
  moonbit_bytes_t b_ver = mb_bytes_wrap(bad_ver, sizeof(bad_ver), &blk_ver);
  mb_host_stream_hevc(id_bad, b_ver, 64, 64);
  assert(s_bad->dec == NULL);
  free(blk_ver);

  // 108-byte truncated TEST_HVCC (missing last PPS byte) must also be rejected cleanly.
  uint32_t *blk_trunc = NULL;
  moonbit_bytes_t b_trunc = mb_bytes_wrap(TEST_HVCC, sizeof(TEST_HVCC) - 1, &blk_trunc);
  mb_host_stream_hevc(id_bad, b_trunc, 64, 64);
  assert(s_bad->dec == NULL);
  free(blk_trunc);

  mb_host_stream_close(id_bad);
  printf("[1. INVAR_H265=0 & malformed/truncated hvcC guard] OK\n");
}

static void test_live_hevc_decode(void) {
  int require = getenv("INVAR_REQUIRE_GST_HEVC") && strcmp(getenv("INVAR_REQUIRE_GST_HEVC"), "1") == 0;
  if (!mb_host_h265_here()) {
    assert(!require);
    printf("[2. Live GStreamer HEVC decode] SKIP (no GStreamer video/x-h265 decoder)\n");
    return;
  }

  g_yuv_draws = 0;
  g_yuv_w = g_yuv_h = 0;
  g_yuv_size = 0;
  g_yuv_has_data = 0;

  int32_t id = mb_host_stream_open();
  uint32_t *blk_cfg = NULL, *blk_au = NULL;
  moonbit_bytes_t hvcc = mb_bytes_wrap(TEST_HVCC, sizeof(TEST_HVCC), &blk_cfg);
  moonbit_bytes_t au = mb_bytes_wrap(TEST_HEVC_AU, sizeof(TEST_HEVC_AU), &blk_au);

  mb_host_stream_hevc(id, hvcc, 64, 64);
  Stream *s = stream_of(id);
  assert(s != NULL && s->dec != NULL && s->dec->pipe != NULL);

  mb_host_stream_frame(id, au, 1, 100000.0);

  char ev[128] = {0};
  int got = poll_event(id, ev, sizeof(ev), 3000);
  assert(got == 1);
  assert(strncmp(ev, "f 100000 64 64", 14) == 0);

  mb_host_stream_show(id, 100000.0);
  mb_streams_upload();
  assert(g_yuv_draws == 1);
  assert(g_yuv_w == 64 && g_yuv_h == 64);
  assert(g_yuv_has_data == 1 && g_yuv_size >= 64u * 64u * 3u / 2u);

  mb_host_stream_close(id);
  free(blk_cfg);
  free(blk_au);

  // Also verify live GStreamer HEVC decode with array_completeness == 0 (0x20/0x21/0x22, FFmpeg style).
  uint8_t hvcc_c0[sizeof(TEST_HVCC)];
  memcpy(hvcc_c0, TEST_HVCC, sizeof(TEST_HVCC));
  hvcc_c0[23] &= 0x7fu;
  hvcc_c0[52] &= 0x7fu;
  hvcc_c0[97] &= 0x7fu;
  g_yuv_draws = 0;
  g_yuv_w = g_yuv_h = 0;
  g_yuv_size = 0;
  g_yuv_has_data = 0;

  int32_t id2 = mb_host_stream_open();
  uint32_t *blk_cfg2 = NULL, *blk_au2 = NULL;
  moonbit_bytes_t hvcc2 = mb_bytes_wrap(hvcc_c0, sizeof(hvcc_c0), &blk_cfg2);
  moonbit_bytes_t au2 = mb_bytes_wrap(TEST_HEVC_AU, sizeof(TEST_HEVC_AU), &blk_au2);

  mb_host_stream_hevc(id2, hvcc2, 64, 64);
  Stream *s2 = stream_of(id2);
  assert(s2 != NULL && s2->dec != NULL && s2->dec->pipe != NULL);
  mb_host_stream_frame(id2, au2, 1, 150000.0);

  char ev2[128] = {0};
  int got2 = poll_event(id2, ev2, sizeof(ev2), 3000);
  assert(got2 == 1);
  assert(strncmp(ev2, "f 150000 64 64", 14) == 0);

  mb_host_stream_show(id2, 150000.0);
  mb_streams_upload();
  assert(g_yuv_draws == 1);
  assert(g_yuv_w == 64 && g_yuv_h == 64);
  assert(g_yuv_has_data == 1 && g_yuv_size >= 64u * 64u * 3u / 2u);

  mb_host_stream_close(id2);
  free(blk_cfg2);
  free(blk_au2);
  printf("[2. Live GStreamer HEVC decode] event=\"%s\" complete0=\"%s\" yuv=%dx%d (%zu bytes) OK\n",
         ev, ev2, g_yuv_w, g_yuv_h, g_yuv_size);
}

static void test_live_h264_decode(void) {
  int require = getenv("INVAR_REQUIRE_GST_H264") && strcmp(getenv("INVAR_REQUIRE_GST_H264"), "1") == 0;
  if (!mb_host_h264_here()) {
    assert(!require);
    printf("[3. Live GStreamer H.264 decode] SKIP (no GStreamer video/x-h264 decoder)\n");
    return;
  }

  g_yuv_draws = 0;
  g_yuv_w = g_yuv_h = 0;
  g_yuv_size = 0;
  g_yuv_has_data = 0;

  int32_t id = mb_host_stream_open();
  uint32_t *blk_cfg = NULL, *blk_au = NULL;
  moonbit_bytes_t avcc = mb_bytes_wrap(TEST_AVCC, sizeof(TEST_AVCC), &blk_cfg);
  moonbit_bytes_t au = mb_bytes_wrap(TEST_H264_AU, sizeof(TEST_H264_AU), &blk_au);

  mb_host_stream_h264(id, avcc, 64, 64);
  Stream *s = stream_of(id);
  assert(s != NULL && s->dec != NULL && s->dec->pipe != NULL);

  mb_host_stream_frame(id, au, 1, 200000.0);

  char ev[128] = {0};
  int got = poll_event(id, ev, sizeof(ev), 3000);
  assert(got == 1);
  assert(strncmp(ev, "f 200000 64 64", 14) == 0);

  mb_host_stream_show(id, 200000.0);
  mb_streams_upload();
  assert(g_yuv_draws == 1);
  assert(g_yuv_w == 64 && g_yuv_h == 64);
  assert(g_yuv_has_data == 1 && g_yuv_size >= 64u * 64u * 3u / 2u);

  mb_host_stream_close(id);
  free(blk_cfg);
  free(blk_au);
  printf("[3. Live GStreamer H.264 decode] event=\"%s\" yuv=%dx%d (%zu bytes) OK\n", ev, g_yuv_w, g_yuv_h, g_yuv_size);
}

static void test_invalid_config_stops_active_decoder(void) {
  int require_hevc = getenv("INVAR_REQUIRE_GST_HEVC") && strcmp(getenv("INVAR_REQUIRE_GST_HEVC"), "1") == 0;
  int require_h264 = getenv("INVAR_REQUIRE_GST_H264") && strcmp(getenv("INVAR_REQUIRE_GST_H264"), "1") == 0;
  if (mb_host_h265_here()) {
    int32_t id = mb_host_stream_open();
    uint32_t *blk_cfg = NULL, *blk_au = NULL, *blk_bad = NULL;
    moonbit_bytes_t hvcc = mb_bytes_wrap(TEST_HVCC, sizeof(TEST_HVCC), &blk_cfg);
    moonbit_bytes_t au = mb_bytes_wrap(TEST_HEVC_AU, sizeof(TEST_HEVC_AU), &blk_au);
    uint8_t bad_cfg[16];
    memset(bad_cfg, 1, sizeof(bad_cfg));
    moonbit_bytes_t b_bad = mb_bytes_wrap(bad_cfg, sizeof(bad_cfg), &blk_bad);

    mb_host_stream_hevc(id, hvcc, 64, 64);
    Stream *s = stream_of(id);
    assert(s != NULL && s->dec != NULL && s->dec->pipe != NULL);

    // Feed a valid IDR first to confirm active decoding, then reject with 16-byte hvcC.
    mb_host_stream_frame(id, au, 1, 300000.0);
    char ev[128] = {0};
    assert(poll_event(id, ev, sizeof(ev), 3000) == 1);
    assert(strncmp(ev, "f 300000 64 64", 14) == 0);

    // Malformed hvcC must stop the active decoder and mark config_rejected so subsequent IDRs drop cleanly.
    mb_host_stream_hevc(id, b_bad, 64, 64);
    assert(s->dec->pipe == NULL && s->dec->config_rejected == 1 && s->dec->caps != NULL && s->dec->need_key == 1);

    mb_host_stream_frame(id, au, 1, 310000.0);
    memset(ev, 0, sizeof(ev));
    assert(poll_event(id, ev, sizeof(ev), 1000) == 1);
    assert(strcmp(ev, "d 310000") == 0);
    assert(s->dec->pipe == NULL);

    // Re-activate, then pass non-positive dimensions: must stop and mark config_rejected too.
    mb_host_stream_hevc(id, hvcc, 64, 64);
    assert(s->dec->pipe != NULL && s->dec->config_rejected == 0 && s->dec->caps != NULL);
    mb_host_stream_hevc(id, hvcc, 0, 64);
    assert(s->dec->pipe == NULL && s->dec->config_rejected == 1 && s->dec->need_key == 1);

    mb_host_stream_hevc(id, hvcc, 64, 64);
    assert(s->dec->pipe != NULL && s->dec->config_rejected == 0 && s->dec->caps != NULL);
    mb_host_stream_hevc(id, hvcc, 64, -1);
    assert(s->dec->pipe == NULL && s->dec->config_rejected == 1 && s->dec->need_key == 1);

    // Active HEVC stream receiving mb_host_stream_h264 when H.264 decoder is unavailable must stop cleanly.
    mb_host_stream_hevc(id, hvcc, 64, 64);
    assert(s->dec->pipe != NULL && s->dec->config_rejected == 0);
    int saved_h264_state = h264_state;
    h264_state = -1;
    uint32_t *blk_avc = NULL;
    moonbit_bytes_t avcc_tmp = mb_bytes_wrap(TEST_AVCC, sizeof(TEST_AVCC), &blk_avc);
    mb_host_stream_h264(id, avcc_tmp, 64, 64);
    assert(s->dec->pipe == NULL && s->dec->config_rejected == 1 && s->dec->need_key == 1);
    h264_state = saved_h264_state;
    free(blk_avc);

    mb_host_stream_close(id);
    free(blk_cfg);
    free(blk_au);
    free(blk_bad);
  } else {
    assert(!require_hevc);
  }

  if (mb_host_h264_here()) {
    int32_t id = mb_host_stream_open();
    uint32_t *blk_cfg = NULL, *blk_au = NULL, *blk_empty = NULL;
    moonbit_bytes_t avcc = mb_bytes_wrap(TEST_AVCC, sizeof(TEST_AVCC), &blk_cfg);
    moonbit_bytes_t au = mb_bytes_wrap(TEST_H264_AU, sizeof(TEST_H264_AU), &blk_au);
    moonbit_bytes_t b_empty = mb_bytes_wrap(NULL, 0, &blk_empty);

    mb_host_stream_h264(id, avcc, 64, 64);
    Stream *s = stream_of(id);
    assert(s != NULL && s->dec != NULL && s->dec->pipe != NULL);

    // Empty avcC must stop the active decoder and mark config_rejected so subsequent IDRs drop cleanly.
    mb_host_stream_h264(id, b_empty, 64, 64);
    assert(s->dec->pipe == NULL && s->dec->config_rejected == 1 && s->dec->caps != NULL && s->dec->need_key == 1);

    mb_host_stream_frame(id, au, 1, 410000.0);
    char ev[128] = {0};
    assert(poll_event(id, ev, sizeof(ev), 1000) == 1);
    assert(strcmp(ev, "d 410000") == 0);
    assert(s->dec->pipe == NULL);

    // Non-positive dimensions must stop and mark config_rejected too.
    mb_host_stream_h264(id, avcc, 64, 64);
    assert(s->dec->pipe != NULL && s->dec->config_rejected == 0 && s->dec->caps != NULL);
    mb_host_stream_h264(id, avcc, 0, 64);
    assert(s->dec->pipe == NULL && s->dec->config_rejected == 1 && s->dec->need_key == 1);

    // Active H.264 stream receiving mb_host_stream_hevc while INVAR_H265=0 must stop and reject subsequent keyframes.
    mb_host_stream_h264(id, avcc, 64, 64);
    assert(s->dec->pipe != NULL && s->dec->config_rejected == 0);
    assert(setenv("INVAR_H265", "0", 1) == 0);
    uint32_t *blk_hvcc = NULL;
    moonbit_bytes_t hvcc = mb_bytes_wrap(TEST_HVCC, sizeof(TEST_HVCC), &blk_hvcc);
    mb_host_stream_hevc(id, hvcc, 64, 64);
    assert(s->dec->pipe == NULL && s->dec->config_rejected == 1 && s->dec->need_key == 1);
    mb_host_stream_frame(id, au, 1, 420000.0);
    memset(ev, 0, sizeof(ev));
    assert(poll_event(id, ev, sizeof(ev), 1000) == 1);
    assert(strcmp(ev, "d 420000") == 0);
    assert(s->dec->pipe == NULL);
    assert(unsetenv("INVAR_H265") == 0);
    free(blk_hvcc);

    mb_host_stream_close(id);
    free(blk_cfg);
    free(blk_au);
    free(blk_empty);
  } else {
    assert(!require_h264);
  }

  printf("[4. Invalid config/dims stops active decoder and marks config_rejected] OK\n");
}

static void test_breaker_survives_rejected_config(void) {
  int require = getenv("INVAR_REQUIRE_GST_HEVC") && strcmp(getenv("INVAR_REQUIRE_GST_HEVC"), "1") == 0;
  if (!mb_host_h265_here()) {
    assert(!require);
    printf("[5. Breaker preserved across rejected config] SKIP\n");
    return;
  }

  int32_t id = mb_host_stream_open();
  uint32_t *blk_hevc = NULL, *blk_au = NULL, *blk_bad = NULL;
  moonbit_bytes_t hvcc = mb_bytes_wrap(TEST_HVCC, sizeof(TEST_HVCC), &blk_hevc);
  moonbit_bytes_t au = mb_bytes_wrap(TEST_HEVC_AU, sizeof(TEST_HEVC_AU), &blk_au);
  uint8_t bad_cfg[16];
  memset(bad_cfg, 1, sizeof(bad_cfg));
  moonbit_bytes_t b_bad = mb_bytes_wrap(bad_cfg, sizeof(bad_cfg), &blk_bad);

  mb_host_stream_hevc(id, hvcc, 64, 64);
  Stream *s = stream_of(id);
  assert(s != NULL && s->dec != NULL && s->dec->pipe != NULL);

  // Trip the consecutive-failure breaker on the current HEVC config.
  decoder_stop(s);
  g_mutex_lock(&lock);
  s->dec->fail_streak = MAX_DECODER_FAIL_STREAK;
  s->dec->config_bad = 1;
  g_mutex_unlock(&lock);

  // Send a rejected 16-byte hvcC: config_rejected is set, next IDR drops, caps stays preserved.
  mb_host_stream_hevc(id, b_bad, 64, 64);
  assert(s->dec->pipe == NULL && s->dec->config_rejected == 1 && s->dec->caps != NULL);
  mb_host_stream_frame(id, au, 1, 510000.0);
  char ev[128] = {0};
  assert(poll_event(id, ev, sizeof(ev), 1000) == 1);
  assert(strcmp(ev, "d 510000") == 0);

  // Resending the byte-identical previously tripped config must NOT bypass the breaker.
  mb_host_stream_hevc(id, hvcc, 64, 64);
  assert(s->dec->pipe == NULL);
  assert(s->dec->config_rejected == 0);
  assert(s->dec->config_bad == 1);
  assert(s->dec->fail_streak == MAX_DECODER_FAIL_STREAK);

  // Sending a genuinely different valid config resets the breaker and starts cleanly.
  mb_host_stream_hevc(id, hvcc, 128, 128);
  assert(s->dec->pipe != NULL);
  assert(s->dec->config_bad == 0);
  assert(s->dec->fail_streak == 0);
  assert(s->dec->config_rejected == 0);

  mb_host_stream_close(id);
  free(blk_hevc);
  free(blk_au);
  free(blk_bad);
  printf("[5. Breaker preserved across rejected config] OK\n");
}

static void test_missing_pipeline_elements_subprocess(const char *self_path) {
  char tmpl[] = "/tmp/invar_gst_empty_XXXXXX";
  char *empty_dir = mkdtemp(tmpl);
  assert(empty_dir != NULL);
  char reg_path[256];
  snprintf(reg_path, sizeof(reg_path), "%s/reg.bin", empty_dir);

  pid_t pid = fork();
  assert(pid >= 0);
  if (pid == 0) {
    setenv("GST_PLUGIN_SYSTEM_PATH_1_0", "", 1);
    setenv("GST_PLUGIN_PATH_1_0", empty_dir, 1);
    setenv("GST_REGISTRY_1_0", reg_path, 1);
    setenv("GST_REGISTRY_UPDATE", "yes", 1);
    unsetenv("INVAR_H265");
    execl(self_path, self_path, "--check-no-plugins", (char *)NULL);
    _exit(127);
  }
  int status = 0;
  assert(waitpid(pid, &status, 0) == pid);
  unlink(reg_path);
  rmdir(empty_dir);
  assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);
  printf("[6. Missing pipeline elements rejected cleanly] OK\n");
}

int main(int argc, char **argv) {
  if (argc >= 2 && strcmp(argv[1], "--check-no-plugins") == 0) {
    if (gs_here()) {
      assert(pipeline_elements_here() == 0);
    }
    assert(mb_host_h265_here() == 0);
    assert(mb_host_h264_here() == 0);
    return 0;
  }
  test_hvcc_valid_direct();
  test_env_disable_and_malformed_hvcc();
  test_live_hevc_decode();
  test_live_h264_decode();
  test_invalid_config_stops_active_decoder();
  test_breaker_survives_rejected_config();
  test_missing_pipeline_elements_subprocess(argv[0]);
  printf("ALL linux_stream TESTS PASSED\n");
  return 0;
}
