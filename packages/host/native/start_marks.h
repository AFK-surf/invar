// The stages of a run's start said on stdout, where INVAR_START_MARKS=1 (AGENTS.md 1.8: measure a start with marks):
// `START <ms> <stage>`, each on the host's clock (mb_now_ms, hostapi::now's), the first preceded by the process's own
// start on that clock (`START <ms> process`). Said by the desktop hosts (win_app.c, linux_app.c): the first window made,
// its renderer, the app's tree built (ui's, through hostapi::start_mark), shown, its first frame presented.
#ifndef MB_START_MARKS_H
#define MB_START_MARKS_H
#include <stdio.h>
#include "invar_env.h"
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <time.h>
#include <unistd.h>
#endif

// (mb_now_ms is the including host's: included where it is declared)

// (how long ago this process began, in ms: its creation time against now's)
static double mb_start_process_age_ms(void) {
#ifdef _WIN32
  FILETIME made, ended, kernel, user, now;
  if (!GetProcessTimes(GetCurrentProcess(), &made, &ended, &kernel, &user)) return -1;
  GetSystemTimeAsFileTime(&now);
  ULARGE_INTEGER a, b;
  a.LowPart = made.dwLowDateTime, a.HighPart = made.dwHighDateTime;
  b.LowPart = now.dwLowDateTime, b.HighPart = now.dwHighDateTime;
  return b.QuadPart > a.QuadPart ? (double)(b.QuadPart - a.QuadPart) / 10000.0 : 0;
#else
  // (its start in clock ticks since boot, /proc/self/stat's 22nd field, against the boot clock now)
  FILE *f = fopen("/proc/self/stat", "r");
  if (!f) return -1;
  char buf[1024];
  size_t n = fread(buf, 1, sizeof buf - 1, f);
  fclose(f);
  buf[n] = 0;
  const char *p = strrchr(buf, ')');
  if (!p) return -1;
  unsigned long long start = 0;
  int field = 2;
  for (p++; *p && field < 22; p++)
    if (*p == ' ') {
      field++;
      if (field == 22) start = strtoull(p + 1, NULL, 10);
    }
  struct timespec t;
  clock_gettime(CLOCK_BOOTTIME, &t);
  double up = t.tv_sec * 1000.0 + t.tv_nsec / 1e6;
  long hz = sysconf(_SC_CLK_TCK);
  return hz > 0 ? up - (double)start * 1000.0 / (double)hz : -1;
#endif
}

static void mb_start_mark(const char *stage) {
  static int asked = -1;
  if (asked < 0) {
    const char *e = invar_getenv("INVAR_START_MARKS");
    asked = e && *e && strcmp(e, "0") != 0;
    if (asked) {
      double age = mb_start_process_age_ms();
      fprintf(stdout, "START %.1f process\n", age >= 0 ? mb_now_ms() - age : -1.0);
    }
  }
  if (!asked) return;
  fprintf(stdout, "START %.1f %s\n", mb_now_ms(), stage);
  fflush(stdout);
}
#endif
