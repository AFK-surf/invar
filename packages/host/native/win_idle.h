// The system's idle seconds on Windows (hostapi::system_idle_seconds): the session's last input as GetLastInputInfo
// says it, against GetTickCount. Both are the 32-bit millisecond tick count, which wraps every 49.7 days: their
// difference is taken unsigned, right across the wrap (mb_win_idle_seconds_between, tested on its own in
// packages/host/tests/win_idle_test.c). Any thread; nothing of the window's.

#ifndef MB_WIN_IDLE_H
#define MB_WIN_IDLE_H

#include <stdint.h>

// (the seconds from the tick `last_input` to the tick `now`, both read off the same 32-bit counter, `now` read after)
static double mb_win_idle_seconds_between(uint32_t now, uint32_t last_input) {
  return (double)(uint32_t)(now - last_input) / 1000.0;
}

#ifdef _WIN32
#include <windows.h>

// (the last input read first, the tick count after it: the tick is never behind the input it is compared with)
static double mb_win_system_idle_seconds(void) {
  LASTINPUTINFO lii;
  lii.cbSize = sizeof(lii);
  lii.dwTime = 0;
  if (!GetLastInputInfo(&lii)) return -1.0;
  return mb_win_idle_seconds_between((uint32_t)GetTickCount(), (uint32_t)lii.dwTime);
}
#endif

#endif
