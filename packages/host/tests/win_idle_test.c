// The system's idle seconds on Windows (packages/host/native/win_idle.h): the difference of two 32-bit tick counts,
// right across their wrap every 49.7 days; and the system's own reading, a number of seconds or -1.

#include <math.h>
#include <stdio.h>
#include <stdlib.h>

#include "win_idle.h"

static int failed;

static void expect_secs(const char *what, double got, double want) {
  if (fabs(got - want) > 1e-9) {
    fprintf(stderr, "FAIL %s: %.3f s, want %.3f s\n", what, got, want);
    failed = 1;
  }
}

int main(void) {
  expect_secs("an input this very tick", mb_win_idle_seconds_between(123456u, 123456u), 0.0);
  expect_secs("three seconds on", mb_win_idle_seconds_between(5000u, 2000u), 3.0);
  // (the counter wrapped between the input and now: 0x100 ms after it, the input 0x100 ms before it)
  expect_secs("across the wrap", mb_win_idle_seconds_between(0x00000100u, 0xFFFFFF00u), 0.512);
  expect_secs("one tick across the wrap", mb_win_idle_seconds_between(0u, 0xFFFFFFFFu), 0.001);
  expect_secs("an input just before the wrap, read at it", mb_win_idle_seconds_between(0u, 0xFFFFFC18u), 1.0);
  expect_secs("the longest the counter can tell", mb_win_idle_seconds_between(0xFFFFFFFFu, 0u), 4294967.295);
#ifdef _WIN32
  double now = mb_win_system_idle_seconds();
  printf("win_idle_test: the system's reading %.3f s\n", now);
  if (!(now >= 0.0 || now == -1.0)) {
    fprintf(stderr, "FAIL the system's reading %.3f: neither seconds nor -1\n", now);
    failed = 1;
  }
#endif
  if (failed) return 1;
  printf("win_idle_test: ok\n");
  return 0;
}
