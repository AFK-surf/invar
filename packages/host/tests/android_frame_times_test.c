// android_frame_times.h with the system played by this file, as Android's libEGL answers: a call for frame times fails
// as a whole where one of those asked is not supported, or the surface keeps none, or the frame is no longer kept.
// Built and run by scripts/check-android-host.sh.
#include "android_frame_times.h"
#include <stdio.h>
#include <string.h>

static int failed;
#define CHECK(c)                                                      \
  do {                                                                \
    if (!(c)) {                                                       \
      fprintf(stderr, "%s:%d: failed: %s\n", __FILE__, __LINE__, #c); \
      failed++;                                                       \
    }                                                                 \
  } while (0)

static int kept, keeps, has[MB_FRAME_TIMES], asked, no_id;
static int bad_calls;  // the calls the system logged an error for
static void *display(void) { return &kept; }
static void *surface(int which) { return which == 0x3059 ? &keeps : NULL; }
static unsigned attrib(void *d, void *s, int name, int value) {
  if (d != &kept || s != &keeps || name != 0x3430 || !keeps) return 0;
  kept = value;
  return 1;
}
static unsigned query(void *d, void *s, int name, int *value) {
  if (d != &kept || s != &keeps || name != 0x3430) return 0;
  *value = kept;
  return 1;
}
static unsigned next_id(void *d, void *s, unsigned long long *id) {
  *id = 7;
  return d && s && !no_id;
}
static int place(int name) {
  for (int k = 0; k < MB_FRAME_TIMES; k++) {
    if (mb_frame_time_names[k] == name) return k;
  }
  return -1;
}
static unsigned supported(void *d, void *s, int name) {
  asked++;
  return d && s && place(name) >= 0 && has[place(name)];
}
static unsigned times(void *d, void *s, unsigned long long id, int n, const int *names, long long *values) {
  int ok = d && s && kept && id == 7 && n > 0;
  for (int i = 0; i < n; i++) ok = ok && place(names[i]) >= 0 && has[place(names[i])];
  if (!ok) {
    bad_calls++;
    return 0;
  }
  for (int i = 0; i < n; i++) values[i] = 100 + place(names[i]);
  return 1;
}

// A surface made anew that can say `mask`'s times.
static void made(int mask) {
  kept = 0;
  for (int k = 0; k < MB_FRAME_TIMES; k++) has[k] = mask >> k & 1;
}
static int says(const MBFrameTimes *f, long long a, long long b, long long c, long long d) {
  long long v[MB_FRAME_TIMES] = {0};
  return mb_frame_times_read(f, 7, v) && v[0] == a && v[1] == b && v[2] == c && v[3] == d;
}

int main(void) {
  MBFrameTimes f = {display, surface, attrib, query, next_id, times, supported, {0}, -1};
  long long v[MB_FRAME_TIMES];
  keeps = 1;
  CHECK(!mb_frame_times_read(&f, 7, v) && !bad_calls);

  // every time said, asked what it can say once for the surface, not for each frame
  made(15);
  CHECK(mb_frame_times_next(&f) == 7 && says(&f, 100, 101, 102, 103));
  CHECK(mb_frame_times_next(&f) == 7 && says(&f, 100, 101, 102, 103) && asked == 4);
  CHECK(!mb_frame_times_read(&f, 8, v) && bad_calls == 1);
  bad_calls = 0;

  // the display's shown time not to be trusted: the others are said all the same, that one never; nothing fails
  made(7);
  CHECK(mb_frame_times_next(&f) == 7 && says(&f, 100, 101, 102, -1));
  made(1 << 3 | 1);
  CHECK(mb_frame_times_next(&f) == 7 && says(&f, 100, -1, -1, 103) && !bad_calls);

  // none: as one that keeps none, and asked anew of the next surface
  made(0);
  CHECK(mb_frame_times_next(&f) == -4 && mb_frame_times_next(&f) == -4 && !mb_frame_times_read(&f, 7, v) && !bad_calls);
  made(15);
  CHECK(mb_frame_times_next(&f) == 7 && says(&f, 100, 101, 102, 103));
  no_id = 1;
  CHECK(mb_frame_times_next(&f) == -5);
  no_id = 0;

  // one that kept its times before it was first asked; one that keeps none
  made(7);
  kept = 1;
  f.n = -1;
  CHECK(mb_frame_times_next(&f) == 7 && says(&f, 100, 101, 102, -1));
  made(15);
  keeps = 0;
  CHECK(mb_frame_times_next(&f) == -4);

  if (failed) {
    fprintf(stderr, "android_frame_times_test: %d checks failed\n", failed);
    return 1;
  }
  puts("android_frame_times_test: ok");
  return 0;
}
