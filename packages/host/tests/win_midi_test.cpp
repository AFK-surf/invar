// Windows WinMM MIDI input host (`win_midi.h`): the shared midi_buf.h vectors (midi_buf_test.c),
// then rapid non-blocking start/stop (hot-plug watcher threads included), device list JSON,
// opening unknown ids, poll state and the outside notice.
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MB_NO_MOONBIT_H
#include "win.h"

static volatile LONG g_wakes = 0;
extern "C" void mb_app_wake(void) { InterlockedIncrement(&g_wakes); }

#include "win_midi.h"

#define main midi_buf_vectors_main
#include "midi_buf_test.c"
#undef main

static int g_told = 0;
static int32_t g_told_kind = 0;
static void told(int32_t kind, int32_t id, int32_t state) {
  (void)id;
  (void)state;
  g_told++;
  g_told_kind = kind;
}

static int json_list_ok(const char *s) {
  if (!s) return 0;
  size_t n = strlen(s);
  if (n < 2 || s[0] != '[' || s[n - 1] != ']') return 0;
  for (size_t i = 0; i < n; i++) {
    if ((unsigned char)s[i] < 0x20) return 0;
  }
  return 1;
}

int main(void) {
  if (midi_buf_vectors_main() != 0) {
    fprintf(stderr, "FAIL: midi_buf.h vectors\n");
    return 1;
  }
  double buf[4 + 3 * 16];
  if (mb_host_midi_poll(buf, 3) != 0) {
    fprintf(stderr, "FAIL: poll must refuse max_len < 4\n");
    return 1;
  }
  int n = mb_host_midi_poll(buf, 4 + 3 * 16);
  if (n != 4 || (int)buf[0] != MB_MIDI_STATE_IDLE || buf[3] != 0.0) {
    fprintf(stderr, "FAIL: expected IDLE before start (n=%d)\n", n);
    return 1;
  }

  // Rapid start/stop/restart must never block the caller (watcher threads end on their own).
  LARGE_INTEGER freq = {}, t0 = {}, t1 = {};
  QueryPerformanceFrequency(&freq);
  QueryPerformanceCounter(&t0);
  for (int i = 0; i < 16; i++) {
    if (!mb_host_midi_start() || !mb_host_midi_start()) {
      fprintf(stderr, "FAIL: mb_host_midi_start failed on iter %d\n", i);
      return 1;
    }
    if (i % 2 == 1) mb_host_midi_stop();
  }
  mb_host_midi_stop();
  QueryPerformanceCounter(&t1);
  double elapsed_ms = freq.QuadPart > 0 ? ((double)(t1.QuadPart - t0.QuadPart) * 1000.0 / (double)freq.QuadPart) : 0.0;
  if (elapsed_ms > 500.0) {
    fprintf(stderr, "FAIL: rapid start/stop blocked caller for %.1f ms (> 500 ms)\n", elapsed_ms);
    return 1;
  }
  n = mb_host_midi_poll(buf, 4 + 3 * 16);
  if (n != 4 || (int)buf[0] != MB_MIDI_STATE_IDLE) {
    fprintf(stderr, "FAIL: expected IDLE after stop\n");
    return 1;
  }
  char *none = mb_host_midi_inputs();
  if (!none || strcmp(none, "[]") != 0) {
    fprintf(stderr, "FAIL: inputs must be [] while stopped (got %s)\n", none ? none : "NULL");
    return 1;
  }
  free(none);

  if (!mb_host_midi_start()) {
    fprintf(stderr, "FAIL: start\n");
    return 1;
  }
  n = mb_host_midi_poll(buf, 4 + 3 * 16);
  if (n != 4 || (int)buf[0] != MB_MIDI_STATE_ACTIVE || buf[1] <= 0.0) {
    fprintf(stderr, "FAIL: expected ACTIVE with an inputs sequence after start\n");
    return 1;
  }
  char *list = mb_host_midi_inputs();
  if (!json_list_ok(list)) {
    fprintf(stderr, "FAIL: inputs JSON malformed: %s\n", list ? list : "NULL");
    return 1;
  }
  printf("win_midi_test: inputs %s (%u WinMM inputs)\n", list, midiInGetNumDevs());
  free(list);
  if (mb_host_midi_open("") != 0 || mb_host_midi_open(NULL) != 0 || mb_host_midi_open("winmm:0:0:0:none") != 0) {
    fprintf(stderr, "FAIL: unknown ids must not open\n");
    return 1;
  }
  mb_host_midi_close(12345);  // unknown handle: no-op

  // Notices are told once, as MB_OUTSIDE_MIDI.
  EnterCriticalSection(&g_win_midi_cs);
  int wake = mb_midi_queue_bump_inputs(&g_win_midi_q);
  LeaveCriticalSection(&g_win_midi_cs);
  mb_midi_tell(told);
  mb_midi_tell(told);
  if (!wake || g_told != 1 || g_told_kind != MB_OUTSIDE_MIDI || MB_OUTSIDE_MIDI != 25) {
    fprintf(stderr, "FAIL: outside notice (wake=%d told=%d kind=%d)\n", wake, g_told, (int)g_told_kind);
    return 1;
  }

  mb_host_midi_stop();
  mb_midi_tell(told);
  if (g_told != 1) {
    fprintf(stderr, "FAIL: no notice after stop\n");
    return 1;
  }
  Sleep(200);  // let watcher threads finish tearing their windows down
  printf("win_midi_test: OK (16 rapid start/stop cycles in %.2f ms)\n", elapsed_ms);
  return 0;
}
