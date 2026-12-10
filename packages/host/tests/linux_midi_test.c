// ALSA sequencer MIDI input host (packages/host/native/linux_midi.h): rapid non-blocking
// start/stop, device list JSON, unknown ids, and, where /dev/snd/seq is usable, an end-to-end
// source client of its own: hot-plug notice, open (two handles sharing one subscription), note and
// controller delivery with SysEx dropped, close and unplug. Without a sequencer the state must be
// UNAVAILABLE and the rest is skipped.
#define _GNU_SOURCE
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "linux.h"

static atomic_int g_wakes;
void mb_app_wake(void) { atomic_fetch_add(&g_wakes, 1); }

#include "linux_midi.h"

static int failed;
#define CHECK(c)                                                      \
  do {                                                                \
    if (!(c)) {                                                       \
      fprintf(stderr, "%s:%d: failed: %s\n", __FILE__, __LINE__, #c); \
      failed = 1;                                                     \
    }                                                                 \
  } while (0)

static int g_told;
static int32_t g_told_state, g_told_seq;
static void told(int32_t kind, int32_t state, int32_t seq) {
  if (kind != MB_OUTSIDE_MIDI) return;
  g_told++;
  g_told_state = state;
  g_told_seq = seq;
}

static void nap_ms(int ms) {
  struct timespec t = {ms / 1000, (long)(ms % 1000) * 1000000L};
  nanosleep(&t, NULL);
}

static double ms_now(void) { return mb_linux_midi_now_ms(); }

static int list_has(const char *needle) {
  char *s = mb_host_midi_inputs();
  int has = s && strstr(s, needle) != NULL;
  free(s);
  return has;
}

// The messages polled within `ms`, appended to out (handle, packed) pairs; returns how many.
static int collect(int want, int ms, double *pairs) {
  int got = 0;
  double end = ms_now() + ms;
  double buf[4 + 3 * 32];
  while (got < want && ms_now() < end) {
    int32_t n = mb_host_midi_poll(buf, 4 + 3 * 32);
    for (int i = 0; n >= 4 && i < (int)buf[3] && got < 64; i++) {
      pairs[got * 2] = buf[4 + i * 3];
      pairs[got * 2 + 1] = buf[5 + i * 3];
      got++;
    }
    if (got < want) nap_ms(5);
  }
  return got;
}

typedef int (*seq_output_direct_fn)(void *seq, mb_seq_event *ev);

int main(void) {
  double buf[4 + 3 * 8];
  CHECK(mb_host_midi_poll(buf, 3) == 0);
  CHECK(mb_host_midi_poll(buf, 4 + 3 * 8) == 4 && buf[0] == (double)MB_MIDI_STATE_IDLE && buf[3] == 0.0);
  char *none = mb_host_midi_inputs();
  CHECK(none && strcmp(none, "[]") == 0);
  free(none);
  CHECK(mb_host_midi_open("14:0") == 0);

  double t0 = ms_now();
  int ok = mb_host_midi_start();
  CHECK(mb_host_midi_start() == ok);
  mb_host_midi_stop();
  for (int i = 0; i < 8; i++) {
    mb_host_midi_start();
    if (i % 2) mb_host_midi_stop();
  }
  mb_host_midi_stop();
  double cycle_ms = ms_now() - t0;
  CHECK(cycle_ms < 1000.0);
  CHECK(mb_host_midi_poll(buf, 4 + 3 * 8) == 4 && buf[0] == (double)MB_MIDI_STATE_IDLE);

  if (!mb_host_midi_start()) {
    CHECK(mb_host_midi_poll(buf, 4 + 3 * 8) == 4 && buf[0] == (double)MB_MIDI_STATE_UNAVAILABLE);
    if (failed) return 1;
    printf("linux_midi_test: OK (no usable ALSA sequencer here: UNAVAILABLE; start/stop cycles %.1f ms)\n",
           cycle_ms);
    return 0;
  }
  CHECK(mb_host_midi_poll(buf, 4 + 3 * 8) == 4 && buf[0] == (double)MB_MIDI_STATE_ACTIVE && buf[1] > 0.0);
  int32_t seq0 = (int32_t)buf[1];
  char *list = mb_host_midi_inputs();
  CHECK(list && list[0] == '[' && list[strlen(list) - 1] == ']');
  printf("linux_midi_test: inputs at start %s\n", list ? list : "NULL");
  free(list);
  CHECK(mb_host_midi_open("0:1") == 0);  // System Announce is never an input
  CHECK(mb_host_midi_open("abc") == 0 && mb_host_midi_open("1:2:3") == 0 && mb_host_midi_open("-1:0") == 0);
  CHECK(mb_host_midi_open("") == 0 && mb_host_midi_open(NULL) == 0);

  // A source client of our own plays a device being plugged in.
  void *src = NULL;
  CHECK(g_alsa.seq_open(&src, "default", 1 /* SND_SEQ_OPEN_OUTPUT */, 0) >= 0 && src);
  seq_output_direct_fn output_direct = (seq_output_direct_fn)dlsym(g_alsa.lib, "snd_seq_event_output_direct");
  CHECK(output_direct != NULL);
  if (!src || !output_direct) return 1;
  g_alsa.seq_set_client_name(src, "Invar Test Source");
  int src_client = g_alsa.seq_client_id(src);
  int src_port = g_alsa.seq_create_simple_port(src, "Src \"q\" \\ \x01",
                                               MB_SEQ_PORT_CAP_READ | MB_SEQ_PORT_CAP_SUBS_READ,
                                               MB_SEQ_PORT_TYPE_MIDI_GENERIC | MB_SEQ_PORT_TYPE_APPLICATION);
  CHECK(src_client > 0 && src_port >= 0);
  double end = ms_now() + 3000.0;
  while (ms_now() < end && !(g_told > 0 && g_told_seq > seq0)) {
    mb_midi_tell(told);
    nap_ms(5);
  }
  CHECK(g_told > 0 && g_told_seq > seq0 && g_told_state == MB_MIDI_STATE_ACTIVE && atomic_load(&g_wakes) > 0);
  char id[32];
  snprintf(id, sizeof(id), "%d:%d", src_client, src_port);
  char want[96];
  snprintf(want, sizeof(want), "{\"id\":\"%s\",\"name\":\"Src \\\"q\\\" \\\\ \\u0001\"}", id);
  CHECK(list_has(want));

  int32_t h = mb_host_midi_open(id);
  int32_t h2 = mb_host_midi_open(id);
  CHECK(h > 0 && h2 > 0 && h2 != h);

  mb_seq_event ev;
  memset(&ev, 0, sizeof(ev));
  ev.queue = 253;  // SND_SEQ_QUEUE_DIRECT
  ev.source_port = (unsigned char)src_port;
  ev.dest_client = 254;  // SND_SEQ_ADDRESS_SUBSCRIBERS
  ev.dest_port = 253;    // SND_SEQ_ADDRESS_UNKNOWN
  // note on, channel 2, 60, 100
  ev.type = 6;
  ev.data[0] = 2;
  ev.data[1] = 60;
  ev.data[2] = 100;
  CHECK(output_direct(src, &ev) >= 0);
  // SysEx (variable length: data.ext = {len, ptr}), dropped
  static unsigned char sysex[] = {0xF0, 0x7E, 0x7F, 0x06, 0x01, 0xF7};
  mb_seq_event sx = ev;
  sx.type = MB_SEQ_EVENT_SYSEX;
  sx.flags = 1 << 2;  // SND_SEQ_EVENT_LENGTH_VARIABLE
  memset(sx.data, 0, sizeof(sx.data));
  unsigned int sx_len = sizeof(sysex);
  void *sx_ptr = sysex;
  memcpy(sx.data, &sx_len, 4);
  memcpy(sx.data + 4, &sx_ptr, sizeof(sx_ptr) <= 8 ? sizeof(sx_ptr) : 8);
  CHECK(output_direct(src, &sx) >= 0);
  // control change, channel 0, controller 7 = 99
  mb_seq_event cc = ev;
  cc.type = 10;
  memset(cc.data, 0, sizeof(cc.data));
  unsigned int param = 7;
  int value = 99;
  memcpy(cc.data + 4, &param, 4);
  memcpy(cc.data + 8, &value, 4);
  CHECK(output_direct(src, &cc) >= 0);

  double pairs[128];
  int got = collect(4, 3000, pairs);
  CHECK(got == 4);
  if (got == 4) {
    CHECK(pairs[0] == (double)h && (uint32_t)pairs[1] == mb_midi_pack(3, 0x92, 60, 100));
    CHECK(pairs[2] == (double)h2 && (uint32_t)pairs[3] == mb_midi_pack(3, 0x92, 60, 100));
    CHECK(pairs[4] == (double)h && (uint32_t)pairs[5] == mb_midi_pack(3, 0xB0, 7, 99));
    CHECK(pairs[6] == (double)h2 && (uint32_t)pairs[7] == mb_midi_pack(3, 0xB0, 7, 99));
  }
  CHECK(collect(1, 150, pairs) == 0);  // the SysEx never shows up

  // One handle closed: the subscription stays for the other.
  mb_host_midi_close(h2);
  CHECK(output_direct(src, &ev) >= 0);
  got = collect(1, 3000, pairs);
  CHECK(got == 1 && pairs[0] == (double)h);
  // Both closed: nothing more.
  mb_host_midi_close(h);
  mb_host_midi_close(h);
  CHECK(output_direct(src, &ev) >= 0);
  CHECK(collect(1, 200, pairs) == 0);

  // Unplugged: the list moves on and no longer holds it.
  int told_before = g_told;
  g_alsa.seq_close(src);
  end = ms_now() + 3000.0;
  while (ms_now() < end && g_told == told_before) {
    mb_midi_tell(told);
    nap_ms(5);
  }
  CHECK(g_told > told_before);
  char quoted[40];
  snprintf(quoted, sizeof(quoted), "\"%s\"", id);
  CHECK(!list_has(quoted));

  mb_host_midi_stop();
  CHECK(mb_host_midi_poll(buf, 4 + 3 * 8) == 4 && buf[0] == (double)MB_MIDI_STATE_IDLE);
  none = mb_host_midi_inputs();
  CHECK(none && strcmp(none, "[]") == 0);
  free(none);
  nap_ms(50);  // the worker closes the sequencer on its own
  if (failed) return 1;
  printf("linux_midi_test: OK (end-to-end through the ALSA sequencer; start/stop cycles %.1f ms)\n", cycle_ms);
  return 0;
}
