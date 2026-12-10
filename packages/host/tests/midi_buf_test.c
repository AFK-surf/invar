// Unit tests for packages/host/native/midi_buf.h: MIDI 1.0 length table, `sysex: false`
// filtering, running status, interleaved real-time bytes, SysEx dropping (one and many
// packets), UMP 32-bit decoding, ring overflow accounting and JSON escaping.
#include <stdio.h>
#include <string.h>

#include "midi_buf.h"

static int failed;
#define CHECK(c)                                                      \
  do {                                                                \
    if (!(c)) {                                                       \
      fprintf(stderr, "%s:%d: failed: %s\n", __FILE__, __LINE__, #c); \
      failed = 1;                                                     \
    }                                                                 \
  } while (0)

static MBMidiQueue q;
static double out[4 + 3 * 600];

// Drains everything and returns the message count; out[] holds them.
static int drain(void) {
  int32_t n = mb_midi_queue_drain(&q, out, (int32_t)(sizeof(out) / sizeof(out[0])));
  if (n < 4) return -1;
  return (int)out[3];
}

static uint32_t packed(int i) { return (uint32_t)out[5 + i * 3]; }
static int handle_of(int i) { return (int)out[4 + i * 3]; }
static double time_of(int i) { return out[6 + i * 3]; }

static void feed(MBMidiStreamParser *p, const uint8_t *b, size_t n) { mb_midi_parser_feed(p, &q, 7, b, n, 1.5); }

static void test_len_table(void) {
  for (int s = 0; s < 0x80; s++) CHECK(mb_midi_msg_len((uint8_t)s) == 0);
  for (int s = 0x80; s < 0xC0; s++) CHECK(mb_midi_msg_len((uint8_t)s) == 3);
  for (int s = 0xC0; s < 0xE0; s++) CHECK(mb_midi_msg_len((uint8_t)s) == 2);
  for (int s = 0xE0; s < 0xF0; s++) CHECK(mb_midi_msg_len((uint8_t)s) == 3);
  CHECK(mb_midi_msg_len(0xF0) == 0);
  CHECK(mb_midi_msg_len(0xF1) == 2);
  CHECK(mb_midi_msg_len(0xF2) == 3);
  CHECK(mb_midi_msg_len(0xF3) == 2);
  CHECK(mb_midi_msg_len(0xF4) == 0);
  CHECK(mb_midi_msg_len(0xF5) == 0);
  CHECK(mb_midi_msg_len(0xF6) == 1);
  CHECK(mb_midi_msg_len(0xF7) == 0);
  CHECK(mb_midi_msg_len(0xF8) == 1);
  CHECK(mb_midi_msg_len(0xF9) == 0);
  CHECK(mb_midi_msg_len(0xFA) == 1);
  CHECK(mb_midi_msg_len(0xFB) == 1);
  CHECK(mb_midi_msg_len(0xFC) == 1);
  CHECK(mb_midi_msg_len(0xFD) == 0);
  CHECK(mb_midi_msg_len(0xFE) == 1);
  CHECK(mb_midi_msg_len(0xFF) == 1);
  CHECK(mb_midi_pack(3, 0xE0, 0x7F, 0x7F) == 0x03E07F7Fu);
  // the largest packed value stays an exact double integer
  CHECK((double)mb_midi_pack(3, 0xFF, 0xFF, 0xFF) == 67108863.0);
}

static void test_parser_basic(void) {
  MBMidiStreamParser p;
  mb_midi_queue_init(&q);
  mb_midi_parser_reset(&p);
  // note on, program change, tune request, clock, song position, MTC quarter frame, song select
  const uint8_t b[] = {0x90, 60, 100, 0xC3, 5, 0xF6, 0xF8, 0xF2, 0x10, 0x20, 0xF1, 0x31, 0xF3, 0x02};
  feed(&p, b, sizeof(b));
  CHECK(drain() == 7);
  CHECK(packed(0) == mb_midi_pack(3, 0x90, 60, 100));
  CHECK(packed(1) == mb_midi_pack(2, 0xC3, 5, 0));
  CHECK(packed(2) == mb_midi_pack(1, 0xF6, 0, 0));
  CHECK(packed(3) == mb_midi_pack(1, 0xF8, 0, 0));
  CHECK(packed(4) == mb_midi_pack(3, 0xF2, 0x10, 0x20));
  CHECK(packed(5) == mb_midi_pack(2, 0xF1, 0x31, 0));
  CHECK(packed(6) == mb_midi_pack(2, 0xF3, 0x02, 0));
  CHECK(handle_of(0) == 7 && time_of(0) == 1.5);
}

static void test_running_status(void) {
  MBMidiStreamParser p;
  mb_midi_queue_init(&q);
  mb_midi_parser_reset(&p);
  // note on then two more by running status, a clock between them, then a program change by running
  const uint8_t b[] = {0x91, 60, 100, 62, 0xF8, 101, 64, 0, 0xC0, 1, 2, 3};
  feed(&p, b, sizeof(b));
  CHECK(drain() == 7);
  CHECK(packed(0) == mb_midi_pack(3, 0x91, 60, 100));
  CHECK(packed(1) == mb_midi_pack(1, 0xF8, 0, 0));  // clock inside the second message
  CHECK(packed(2) == mb_midi_pack(3, 0x91, 62, 101));
  CHECK(packed(3) == mb_midi_pack(3, 0x91, 64, 0));
  CHECK(packed(4) == mb_midi_pack(2, 0xC0, 1, 0));
  CHECK(packed(5) == mb_midi_pack(2, 0xC0, 2, 0));
  CHECK(packed(6) == mb_midi_pack(2, 0xC0, 3, 0));
  // system common cancels running status: data afterwards is stray
  const uint8_t c[] = {0xB0, 7, 100, 0xF6, 7, 90};
  feed(&p, c, sizeof(c));
  CHECK(drain() == 2);
  CHECK(packed(0) == mb_midi_pack(3, 0xB0, 7, 100));
  CHECK(packed(1) == mb_midi_pack(1, 0xF6, 0, 0));
  // real-time does not cancel running status
  const uint8_t d[] = {0xE0, 0, 64, 0xFE, 0x7F, 0x7F};
  feed(&p, d, sizeof(d));
  CHECK(drain() == 3);
  CHECK(packed(1) == mb_midi_pack(1, 0xFE, 0, 0));
  CHECK(packed(2) == mb_midi_pack(3, 0xE0, 0x7F, 0x7F));
  // stray data with no status at all
  mb_midi_parser_reset(&p);
  const uint8_t e[] = {1, 2, 3};
  feed(&p, e, sizeof(e));
  CHECK(drain() == 0);
}

static void test_sysex_dropped(void) {
  MBMidiStreamParser p;
  mb_midi_queue_init(&q);
  mb_midi_parser_reset(&p);
  // one packet: SysEx with a clock inside, then a note on
  const uint8_t a[] = {0xF0, 0x7E, 0x7F, 0xF8, 0x06, 0x01, 0xF7, 0x80, 60, 0};
  feed(&p, a, sizeof(a));
  CHECK(drain() == 2);
  CHECK(packed(0) == mb_midi_pack(1, 0xF8, 0, 0));
  CHECK(packed(1) == mb_midi_pack(3, 0x80, 60, 0));
  // many packets: SysEx body spread across three, real-time in the middle one
  const uint8_t p1[] = {0x90, 1, 2, 0xF0, 0x43, 0x10};
  const uint8_t p2[] = {0x4C, 0xFA, 0x00, 0x00};
  const uint8_t p3[] = {0x7E, 0x00, 0xF7, 3};
  feed(&p, p1, sizeof(p1));
  feed(&p, p2, sizeof(p2));
  feed(&p, p3, sizeof(p3));
  CHECK(drain() == 2);
  CHECK(packed(0) == mb_midi_pack(3, 0x90, 1, 2));
  CHECK(packed(1) == mb_midi_pack(1, 0xFA, 0, 0));  // running status gone after SysEx: "3" is stray
  // SysEx ended by a status byte instead of 0xF7
  const uint8_t s[] = {0xF0, 1, 2, 0xB2, 64, 127};
  feed(&p, s, sizeof(s));
  CHECK(drain() == 1);
  CHECK(packed(0) == mb_midi_pack(3, 0xB2, 64, 127));
  // undefined status bytes and a lone 0xF7 are dropped and leave no running status
  const uint8_t u[] = {0xF4, 1, 0xF5, 2, 0xF9, 0xFD, 0xF7, 5};
  feed(&p, u, sizeof(u));
  CHECK(drain() == 0);
  // a status byte cutting a partial message short
  const uint8_t cut[] = {0x90, 60, 0x80, 61, 0};
  feed(&p, cut, sizeof(cut));
  CHECK(drain() == 1);
  CHECK(packed(0) == mb_midi_pack(3, 0x80, 61, 0));
}

static void test_ump(void) {
  mb_midi_queue_init(&q);
  CHECK(mb_midi_ump_words(0x0) == 1 && mb_midi_ump_words(0x2) == 1 && mb_midi_ump_words(0x3) == 2);
  CHECK(mb_midi_ump_words(0x4) == 2 && mb_midi_ump_words(0x5) == 4 && mb_midi_ump_words(0xF) == 4);
  const uint32_t words[] = {
      0x20903C64u,              // note on ch0 60 100 (group 0)
      0x00000000u,              // utility NOOP
      0x30160102u, 0x03040506u,  // SysEx7 (2 words): dropped
      0x10F80000u,              // clock
      0x21C20500u,              // program change (group 1)
      0x10F00000u,              // 0xF0 in system type: dropped
      0x10F20102u,              // song position
      0x20F80000u,              // 0xF8 as channel voice: invalid, dropped
      0x2090FF00u,              // data byte >= 0x80: dropped
      0x50000000u, 1u, 2u, 3u,  // SysEx8 (4 words): dropped
      0x40903C00u, 0xFFFF0000u,  // MIDI 2.0 note on: dropped
      0x10FE0000u,              // active sensing
  };
  mb_midi_push_ump_words(&q, 3, words, (uint32_t)(sizeof(words) / sizeof(words[0])), 2.0);
  CHECK(drain() == 5);
  CHECK(packed(0) == mb_midi_pack(3, 0x90, 0x3C, 0x64));
  CHECK(packed(1) == mb_midi_pack(1, 0xF8, 0, 0));
  CHECK(packed(2) == mb_midi_pack(2, 0xC2, 5, 0));
  CHECK(packed(3) == mb_midi_pack(3, 0xF2, 1, 2));
  CHECK(packed(4) == mb_midi_pack(1, 0xFE, 0, 0));
  CHECK(handle_of(4) == 3 && time_of(4) == 2.0);
  // a truncated trailing UMP is ignored
  const uint32_t cut[] = {0x30160102u};
  mb_midi_push_ump_words(&q, 3, cut, 1, 0.0);
  CHECK(drain() == 0);
}

static void test_ring(void) {
  mb_midi_queue_init(&q);
  int32_t st = -1, seq = -1;
  CHECK(!mb_midi_queue_take_notify(&q, &st, &seq));
  CHECK(mb_midi_queue_push(&q, 1, 1, 0xF8, 0, 0, 0.0) == 1);  // first push wakes
  CHECK(mb_midi_queue_push(&q, 1, 1, 0xF8, 0, 0, 0.0) == 0);  // coalesced
  CHECK(mb_midi_queue_take_notify(&q, &st, &seq) && st == MB_MIDI_STATE_IDLE && seq == 0);
  CHECK(mb_midi_queue_set_state(&q, MB_MIDI_STATE_ACTIVE) == 1);
  CHECK(mb_midi_queue_set_state(&q, MB_MIDI_STATE_ACTIVE) == 0);
  CHECK(mb_midi_queue_bump_inputs(&q) == 0);  // already pending
  CHECK(mb_midi_queue_take_notify(&q, &st, &seq) && st == MB_MIDI_STATE_ACTIVE && seq == 1);
  mb_midi_queue_clear(&q);
  for (int i = 0; i < MB_MIDI_RING_CAP + 40; i++) {
    mb_midi_queue_push(&q, 2, 3, 0x90, (uint8_t)(i & 0x7F), (uint8_t)((i >> 7) & 0x7F), (double)i);
  }
  CHECK(q.count == MB_MIDI_RING_CAP);
  // a buffer too short for the header gives nothing; a short one takes the oldest that fit
  CHECK(mb_midi_queue_drain(&q, out, 3) == 0);
  double part[4 + 3 * 10];
  CHECK(mb_midi_queue_drain(&q, part, 4 + 3 * 10 + 2) == 4 + 3 * 10);
  CHECK(part[0] == (double)MB_MIDI_STATE_ACTIVE && part[1] == 1.0 && part[2] == 40.0 && part[3] == 10.0);
  CHECK(part[6] == 0.0 && part[4 + 9 * 3 + 2] == 9.0);  // oldest first
  int n = drain();
  CHECK(n == MB_MIDI_RING_CAP - 10);
  CHECK(out[2] == 0.0);  // dropped restarted at the previous drain
  CHECK(time_of(0) == 10.0 && time_of(n - 1) == (double)(MB_MIDI_RING_CAP - 1));
  // forget one handle, keep the other in order
  mb_midi_queue_push(&q, 1, 1, 0xF8, 0, 0, 1.0);
  mb_midi_queue_push(&q, 2, 1, 0xFA, 0, 0, 2.0);
  mb_midi_queue_push(&q, 1, 1, 0xFC, 0, 0, 3.0);
  mb_midi_queue_push(&q, 2, 1, 0xFB, 0, 0, 4.0);
  mb_midi_queue_forget(&q, 1);
  CHECK(drain() == 2);
  CHECK(packed(0) == mb_midi_pack(1, 0xFA, 0, 0) && packed(1) == mb_midi_pack(1, 0xFB, 0, 0));
  // wrap-around after a partial drain
  for (int i = 0; i < MB_MIDI_RING_CAP; i++) mb_midi_queue_push(&q, 1, 1, 0xF8, 0, 0, (double)i);
  CHECK(mb_midi_queue_drain(&q, part, 4 + 3 * 10) == 4 + 3 * 10);
  for (int i = 0; i < 10; i++) mb_midi_queue_push(&q, 1, 1, 0xF8, 0, 0, 1000.0 + i);
  n = drain();
  CHECK(n == MB_MIDI_RING_CAP && out[2] == 0.0 && time_of(0) == 10.0 && time_of(n - 1) == 1009.0);
  // invalid lengths are refused
  CHECK(mb_midi_queue_push(&q, 1, 0, 0xF8, 0, 0, 0.0) == 0 && mb_midi_queue_push(&q, 1, 4, 0x90, 0, 0, 0.0) == 0);
  CHECK(drain() == 0);
}

static void test_json(void) {
  MBMidiJson j;
  mb_midi_json_begin(&j);
  char *s = mb_midi_json_end(&j);
  CHECK(s && strcmp(s, "[]") == 0);
  free(s);
  mb_midi_json_begin(&j);
  mb_midi_json_add(&j, "1234", "Keys \"A\" \\ B");
  mb_midi_json_add(&j, "ep:9", "tab\tnl\ncr\r\x01\x1f end");
  mb_midi_json_add(&j, "x", "caf\xc3\xa9 \xe2\x99\xab \xf0\x9f\x8e\xb9 bad\xff\xc3 over\xc0\xaf sur\xed\xa0\x80");
  mb_midi_json_add(&j, "", NULL);
  s = mb_midi_json_end(&j);
  const char *want =
      "[{\"id\":\"1234\",\"name\":\"Keys \\\"A\\\" \\\\ B\"},"
      "{\"id\":\"ep:9\",\"name\":\"tab\\u0009nl\\u000acr\\u000d\\u0001\\u001f end\"},"
      "{\"id\":\"x\",\"name\":\"caf\xc3\xa9 \xe2\x99\xab \xf0\x9f\x8e\xb9 bad\\ufffd\\ufffd over\\ufffd\\ufffd "
      "sur\\ufffd\\ufffd\\ufffd\"},"
      "{\"id\":\"\",\"name\":\"\"}]";
  CHECK(s && strcmp(s, want) == 0);
  if (s && strcmp(s, want) != 0) fprintf(stderr, "got:  %s\nwant: %s\n", s, want);
  free(s);
  // a long list grows the buffer
  mb_midi_json_begin(&j);
  for (int i = 0; i < 200; i++) mb_midi_json_add(&j, "0123456789", "a fairly long device name for growth");
  s = mb_midi_json_end(&j);
  CHECK(s && j.count == 200 && s[0] == '[' && s[strlen(s) - 1] == ']');
  free(s);
  CHECK(mb_midi_fnv1a(0, "a") != mb_midi_fnv1a(0, "b"));
  CHECK(mb_midi_fnv1a(mb_midi_fnv1a(0, "ab"), "") != mb_midi_fnv1a(mb_midi_fnv1a(0, "a"), "b"));
}

int main(void) {
  test_len_table();
  test_parser_basic();
  test_running_status();
  test_sysex_dropped();
  test_ump();
  test_ring();
  test_json();
  if (failed) return 1;
  printf("midi_buf_test: OK\n");
  return 0;
}
