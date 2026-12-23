// Linux host thread rusage (mb_host_thread_rusage / mb_host_thread_rusage_n) native unit test:
//   1. Legacy 1-arg mb_host_thread_rusage(NULL) returns 0; mb_host_thread_rusage(out3) populates out[0..2]
//      without writing out[3] sentinel.
//   2. mb_host_thread_rusage_n(NULL, ...) or cap < 3 returns 0 without writing out-of-bounds sentinels.
//   3. mb_host_thread_rusage_n(out3, 3) returns 1, populates out[0..2] (>= 0), and leaves sentinel out[3] untouched.
//   4. mb_host_thread_rusage_n(out4, 4) returns 1, populates out[0..3] (>= 0), and out[3] (ru_minflt) increases after
//      reading fresh anonymous mmap pages.
#define _POSIX_C_SOURCE 200809L
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#include "moonbit.h"

moonbit_string_t moonbit_make_string_raw(int32_t len) {
  if (len < 0) len = 0;
  uint32_t *raw = (uint32_t *)calloc(1, 8 + ((size_t)len + 1) * sizeof(uint16_t));
  raw[0] = (uint32_t)len;
  raw[1] = 1;
  return (moonbit_string_t)(raw + 2);
}

moonbit_string_t moonbit_make_string(int32_t len, uint16_t fill) {
  moonbit_string_t s = moonbit_make_string_raw(len);
  for (int32_t i = 0; i < len; i++) s[i] = fill;
  return s;
}

moonbit_bytes_t moonbit_make_bytes(int32_t len, int fill) {
  if (len < 0) len = 0;
  uint32_t *raw = (uint32_t *)calloc(1, 8 + (size_t)len + 1);
  raw[0] = (uint32_t)len;
  raw[1] = 1;
  uint8_t *p = (uint8_t *)(raw + 2);
  if (len > 0) memset(p, fill, (size_t)len);
  return p;
}

void moonbit_decref(void *p) { (void)p; }

extern int mb_host_thread_rusage(double *out);
extern int mb_host_thread_rusage_n(double *out, int32_t cap);

static int fail(const char *msg) {
  fprintf(stderr, "FAIL: %s\n", msg);
  return 1;
}

int main(void) {
  const double sentinel = -999.25;
  int rc = 0;

  // 1. Legacy 1-arg C ABI wrapper behaves as cap=3.
  if (mb_host_thread_rusage(NULL) != 0) rc |= fail("legacy NULL buffer returned non-zero");
  double legacy[4] = {sentinel, sentinel, sentinel, sentinel};
  if (mb_host_thread_rusage(legacy) != 1) {
    rc |= fail("legacy mb_host_thread_rusage returned non-1");
  } else {
    if (legacy[0] < 0.0 || legacy[1] < 0.0 || legacy[2] < 0.0) rc |= fail("legacy wrote negative counter");
    if (legacy[3] != sentinel) rc |= fail("legacy overwrote out[3] sentinel");
  }

  // 2. NULL and cap < 3 must fail safely without writing sentinels.
  if (mb_host_thread_rusage_n(NULL, 4) != 0) rc |= fail("NULL buffer returned non-zero");

  double small[4] = {sentinel, sentinel, sentinel, sentinel};
  if (mb_host_thread_rusage_n(small, 2) != 0) rc |= fail("cap=2 returned non-zero");
  if (small[0] != sentinel || small[1] != sentinel || small[2] != sentinel || small[3] != sentinel)
    rc |= fail("cap=2 modified buffer");

  if (mb_host_thread_rusage_n(small, -1) != 0) rc |= fail("cap=-1 returned non-zero");
  if (small[0] != sentinel || small[1] != sentinel || small[2] != sentinel || small[3] != sentinel)
    rc |= fail("cap=-1 modified buffer");

  // 3. cap == 3 populates out[0..2] and must not touch out[3].
  double out3[4] = {sentinel, sentinel, sentinel, sentinel};
  if (mb_host_thread_rusage_n(out3, 3) != 1) {
    rc |= fail("cap=3 returned non-1");
  } else {
    if (out3[0] < 0.0 || out3[1] < 0.0 || out3[2] < 0.0) rc |= fail("cap=3 wrote negative counter");
    if (out3[3] != sentinel) rc |= fail("cap=3 overwrote out[3] sentinel");
  }

  // 4. cap == 4 populates out[0..3] and detects minor page faults from anonymous mmap reads.
  double before[4] = {sentinel, sentinel, sentinel, sentinel};
  if (mb_host_thread_rusage_n(before, 4) != 1) {
    rc |= fail("cap=4 initial read returned non-1");
  } else if (before[0] < 0.0 || before[1] < 0.0 || before[2] < 0.0 || before[3] < 0.0) {
    rc |= fail("cap=4 initial read left sentinel or wrote negative counter");
  }

  long page_sz = sysconf(_SC_PAGESIZE);
  if (page_sz <= 0) page_sz = 4096;
  const size_t pages = 64;
  size_t len = pages * (size_t)page_sz;
  unsigned char *map = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (map == MAP_FAILED) {
    perror("mmap");
    return 1;
  }
  volatile unsigned char sink = 0;
  for (size_t i = 0; i < pages; i++) {
    sink ^= map[i * (size_t)page_sz];
  }
  (void)sink;
  munmap(map, len);

  double after[4] = {sentinel, sentinel, sentinel, sentinel};
  if (mb_host_thread_rusage_n(after, 4) != 1) {
    rc |= fail("cap=4 second read returned non-1");
  } else if (after[3] <= before[3]) {
    fprintf(stderr, "FAIL: ru_minflt did not increase after anonymous mmap reads (before=%.1f after=%.1f)\n",
            before[3], after[3]);
    rc = 1;
  }

  if (rc != 0) return 1;
  printf("linux_rusage_test: OK (minflt before=%.0f after=%.0f)\n", before[3], after[3]);
  return 0;
}
