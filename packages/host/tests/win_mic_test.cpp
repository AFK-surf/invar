// Windows WASAPI microphone host (`win_mic.h`) compile & rapid non-blocking lifecycle smoke test.
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <objbase.h>
#include <mmdeviceapi.h>
#include <stdio.h>
#include <stdlib.h>

#define MB_NO_MOONBIT_H
#include "win.h"

static volatile LONG g_wakes = 0;
extern "C" void mb_app_wake(void) { InterlockedIncrement(&g_wakes); }

#include "win_mic.h"

int main(void) {
  // Rapid start/stop/restart must never freeze or block the caller thread (even without an audio device).
  LARGE_INTEGER freq = {}, t0 = {}, t1 = {};
  QueryPerformanceFrequency(&freq);
  QueryPerformanceCounter(&t0);
  for (int i = 0; i < 8; i++) {
    int ok = mb_host_mic_start(16);
    if (!ok) {
      fprintf(stderr, "FAIL: mb_host_mic_start failed on iter %d\n", i);
      return 1;
    }
    if (i % 2 == 1) mb_host_mic_stop();
  }
  mb_host_mic_stop();
  QueryPerformanceCounter(&t1);
  double elapsed_ms = freq.QuadPart > 0 ? ((double)(t1.QuadPart - t0.QuadPart) * 1000.0 / (double)freq.QuadPart) : 0.0;
  if (elapsed_ms > 500.0) {
    fprintf(stderr, "FAIL: rapid start/stop blocked caller for %.1f ms (> 500 ms)\n", elapsed_ms);
    return 1;
  }
  double buf[20];
  int n = mb_host_mic_poll(buf, 20);
  if (n < 4 || (int)buf[0] != MB_MIC_STATE_IDLE) {
    fprintf(stderr, "FAIL: expected IDLE after stop (n=%d state=%.0f)\n", n, n > 0 ? buf[0] : -1.0);
    return 1;
  }
  printf("win_mic_test: OK (8 rapid start/stop cycles in %.2f ms)\n", elapsed_ms);
  return 0;
}
