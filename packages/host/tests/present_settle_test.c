// present_settle.h on its own, against android/pacer/PresentTrackerTest.java: each of its scenarios run here with the
// same numbers and the same expectations, so Apple's frames are settled exactly as Android's are. Then the table
// Metal's handlers write into (MBPresentSaid) and the process's sums (MBPresentAcc), and that none of it allocates or
// calls a mutex or semaphore. The owner of shared sums locks them outside the header.
//   cc -std=c11 -Wall -Wextra -Werror -O2 -Ipackages/host/native packages/host/tests/present_settle_test.c -lm -pthread
//     -o target/present_settle_test && target/present_settle_test
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>

static long n_alloc, n_lock;
__attribute__((unused)) static void *count_alloc(void *p) {
  n_alloc++;
  return p;
}
#define malloc(n) count_alloc(malloc(n))
#define calloc(n, m) count_alloc(calloc((n), (m)))
#define realloc(p, n) count_alloc(realloc((p), (n)))
#define pthread_mutex_lock(m) (n_lock++, 0)
#define os_unfair_lock_lock(m) (n_lock++)
#define dispatch_semaphore_wait(s, t) (n_lock++, 0L)
#include "present_settle.h"
#undef malloc
#undef calloc
#undef realloc
#undef pthread_mutex_lock
#undef os_unfair_lock_lock
#undef dispatch_semaphore_wait

static int failed;
#define CHECK(c, ...)                                         \
  do {                                                        \
    if (!(c)) {                                               \
      failed++;                                               \
      fprintf(stderr, "%s:%d: failed: ", __FILE__, __LINE__); \
      fprintf(stderr, __VA_ARGS__);                           \
      fprintf(stderr, "\n");                                  \
    }                                                         \
  } while (0)

#define MS 1000000LL
#define P120 8333333LL
#define P60 16666667LL

// What the system says, by frame id (PresentTrackerTest's Times): rendering complete, display present.
typedef struct {
  int64_t id[64], rc[64], present[64];
  int n;
} Times;

static void say(Times *t, int64_t id, int64_t rc, int64_t present) {
  for (int i = 0; i < t->n; i++)
    if (t->id[i] == id) {
      t->rc[i] = rc, t->present[i] = present;
      return;
    }
  t->id[t->n] = id, t->rc[t->n] = rc, t->present[t->n] = present;
  t->n++;
}

static int times_read(void *ctx, int64_t id, int64_t out[2]) {
  Times *t = (Times *)ctx;
  for (int i = 0; i < t->n; i++)
    if (t->id[i] == id) {
      out[0] = t->rc[i];
      out[1] = t->present[i];
      return 1;
    }
  return 0;
}

static int poll(MBPresentTracker *p, Times *t, int64_t now) { return mb_ps_poll(p, times_read, t, now); }

static void taken(MBPresentTracker *p, double d[MB_PS_FIELDS]) {
  memset(d, 0, sizeof(double) * MB_PS_FIELDS);
  mb_ps_take(p, d);
}

// A plain 120 Hz interactive frame: drawn from `start`, to be shown at `shows`.
static void frame(MBPresentTracker *p, int64_t id, int64_t start, int64_t shows, int asked_next, int following) {
  mb_ps_submit(p, id, start, start + 2 * MS, 2 * MS, shows, P120, 120.0f, 1, 0, 0, 1, asked_next, following, 0,
               start + 2 * MS);
}

static void deadline_miss(void) {
  MBPresentTracker p = {0};
  Times t = {0};
  double d[MB_PS_FIELDS];
  int64_t shows = 1000 * MS;
  frame(&p, 1, shows - 10 * MS, shows, 1, 0);
  say(&t, 1, shows - 6 * MS, shows + 2 * P120);
  CHECK(poll(&p, &t, shows + 3 * P120), "settled");
  taken(&p, d);
  CHECK(d[0] == 1 && d[1] == 1 && d[2] == 2, "one frame, one jank, two beats: %g %g %g", d[0], d[1], d[2]);
  CHECK(d[3] == 1 && d[4] == 1, "active frame and active jank");
  CHECK(fabs(d[10] - 2 * P120 / 1e6) < 1e-6, "worst miss two refreshes: %g", d[10]);
  CHECK(d[11] == 120, "top rate said");
  CHECK(p.count == 0, "nothing in flight");
  CHECK(!mb_ps_take(&p, d), "taken once");
}

static void on_time(void) {
  MBPresentTracker p = {0};
  Times t = {0};
  double d[MB_PS_FIELDS];
  int64_t shows = 1000 * MS;
  frame(&p, 1, shows - 10 * MS, shows, 1, 0);
  say(&t, 1, shows - 6 * MS, shows + P120 / 3);
  poll(&p, &t, shows + P120);
  taken(&p, d);
  CHECK(d[0] == 1 && d[1] == 0 && d[2] == 0, "on time, within half a refresh: no jank");
}

static void gap_not_double_counted(void) {
  MBPresentTracker p = {0};
  Times t = {0};
  double d[MB_PS_FIELDS];
  int64_t base = 2000 * MS;
  for (int k = 1; k <= 3; k++) {
    int64_t shows = base + k * P120;
    frame(&p, k, shows - 6 * MS, shows, 1, k > 1);
    say(&t, k, shows - 3 * MS, shows);
  }
  int64_t shows4 = base + 4 * P120;
  frame(&p, 4, shows4 - 6 * MS, shows4, 1, 1);
  say(&t, 4, shows4 - 3 * MS, base + 6 * P120);
  poll(&p, &t, base + 7 * P120);
  taken(&p, d);
  CHECK(d[0] == 4, "four frames: %g", d[0]);
  CHECK(d[1] == 1, "one jank: %g", d[1]);
  CHECK(d[2] == 2, "two refreshes missed, not 2 + 2: %g", d[2]);
  CHECK(fabs(d[10] - 2 * P120 / 1e6) < 1e-3, "worst miss: the gap past one refresh: %g", d[10]);
}

static void steady_offset_is_not_jank(void) {
  MBPresentTracker p = {0};
  Times t = {0};
  double d[MB_PS_FIELDS];
  int64_t base = 3000 * MS;
  int64_t shows1 = base + P120;
  frame(&p, 1, shows1 - 6 * MS, shows1, 1, 0);
  say(&t, 1, shows1 - 3 * MS, shows1);
  for (int k = 2; k <= 10; k++) {
    int64_t shows = base + k * P120;
    frame(&p, k, shows - 6 * MS, shows, 1, 1);
    say(&t, k, shows - 3 * MS, shows + P120);
  }
  poll(&p, &t, base + 20 * P120);
  taken(&p, d);
  CHECK(d[0] == 10 && d[1] == 1 && d[2] == 1, "only the one refresh the step left stale: %g %g %g", d[0], d[1], d[2]);
}

static void never_shown(void) {
  MBPresentTracker p = {0};
  Times t = {0};
  double d[MB_PS_FIELDS];
  int64_t base = 4000 * MS;
  frame(&p, 1, base, base + P120, 1, 0);
  say(&t, 1, base + 3 * MS, MB_PS_INVALID);
  poll(&p, &t, base + 10 * P120);
  taken(&p, d);
  CHECK(d[0] == 0 && d[1] == 0, "no frame ever shown: -1 says nothing yet");
  frame(&p, 2, base + P120, base + 2 * P120, 1, 1);
  say(&t, 2, base + P120 + 3 * MS, base + 2 * P120);
  frame(&p, 3, base + 2 * P120, base + 3 * P120, 1, 1);
  say(&t, 3, base + 2 * P120 + 3 * MS, MB_PS_INVALID);
  frame(&p, 4, base + 3 * P120, base + 4 * P120, 1, 1);
  say(&t, 4, base + 3 * P120 + 3 * MS, base + 4 * P120);
  poll(&p, &t, base + 10 * P120);
  taken(&p, d);
  CHECK(d[0] == 3, "three frames: %g", d[0]);
  CHECK(d[1] == 1 && d[2] == 1, "the drop once: %g %g", d[1], d[2]);
  CHECK(d[3] == 3 && d[4] == 1, "active: %g %g", d[3], d[4]);
}

static void pending_retired(void) {
  MBPresentTracker p = {0};
  Times t = {0};
  double d[MB_PS_FIELDS];
  int64_t base = 5000 * MS;
  frame(&p, 1, base, base + P120, 1, 0);
  say(&t, 1, base + 3 * MS, base + P120);
  frame(&p, 2, base + P120, base + 2 * P120, 1, 1);
  say(&t, 2, MB_PS_PENDING, MB_PS_PENDING);
  frame(&p, 3, base + 2 * P120, base + 3 * P120, 1, 1);
  say(&t, 3, base + 2 * P120 + 3 * MS, base + 3 * P120);
  poll(&p, &t, base + 100 * MS);
  CHECK(p.count == 2, "2 pending holds 3 back: %d", p.count);
  taken(&p, d);
  CHECK(d[0] == 1 && d[1] == 0, "1 settled");
  poll(&p, &t, base + 2 * MS + 600 * MS);
  CHECK(p.count == 0, "2 retired after 500 ms, 3 settled");
  taken(&p, d);
  CHECK(d[0] == 1 && d[1] == 0, "the retired frame blames nothing: %g %g", d[0], d[1]);
}

static void unread_retired(void) {
  MBPresentTracker p = {0};
  Times t = {0};
  frame(&p, 7, 0, P120, 1, 0);
  CHECK(!poll(&p, &t, 10 * MS), "nothing settled");
  CHECK(p.count == 0, "let go");
}

static void paced_strips_sleep(void) {
  MBPresentTracker p = {0};
  Times t = {0};
  double d[MB_PS_FIELDS];
  int64_t base = 6000 * MS;
  mb_ps_submit(&p, 1, base, base + 50 * MS, 3 * MS, base + 10 * MS, 50 * MS, 120.0f, 1, 1, 1, 0, 0, 0, 0,
               base + 50 * MS);
  say(&t, 1, base + 52 * MS, base + 200 * MS);
  poll(&p, &t, base + 300 * MS);
  taken(&p, d);
  CHECK(d[0] == 0 && d[1] == 0 && d[2] == 0, "paced: no present frame, no jank");
  CHECK(d[6] == 1 && d[7] == 0 && d[8] == 0, "one true GPU frame, under 8 ms: %g %g", d[6], d[7]);
  CHECK(fabs(d[9] - 5.0) < 1e-6, "5 ms: %g", d[9]);
  mb_ps_submit(&p, 2, base, base + 50 * MS, 3 * MS, 0, P120, 120.0f, 1, 0, 0, 0, 0, 0, 0, base + 50 * MS);
  say(&t, 2, base + 52 * MS, base + 60 * MS);
  poll(&p, &t, base + 300 * MS);
  taken(&p, d);
  CHECK(d[6] == 1 && d[7] == 1 && d[8] == 1, "over 8 and 16 ms");
  CHECK(fabs(d[9] - 52.0) < 1e-6, "52 ms: %g", d[9]);
  CHECK(d[0] == 1 && d[1] == 0, "no shows said, unchained: no deadline to miss");
}

static void gpu_bounds(void) {
  MBPresentTracker p = {0};
  Times t = {0};
  double d[MB_PS_FIELDS];
  mb_ps_submit(&p, 1, 100 * MS, 102 * MS, -1, 0, P120, 120.0f, 1, 0, 0, 0, 0, 0, 0, 102 * MS);
  say(&t, 1, 50 * MS, 110 * MS);
  mb_ps_submit(&p, 2, 100 * MS, 102 * MS, -1, 0, P120, 120.0f, 1, 0, 0, 0, 0, 0, 0, 102 * MS);
  say(&t, 2, 100 * MS + 61000 * MS, 110 * MS + P120);
  poll(&p, &t, 200 * MS);
  taken(&p, d);
  CHECK(d[6] == 0, "neither counted: %g", d[6]);
}

static void active_low_hz(void) {
  MBPresentTracker p = {0};
  Times t = {0};
  double d[MB_PS_FIELDS];
  int64_t base = 7000 * MS;
  mb_ps_submit(&p, 1, base, base + 2 * MS, 2 * MS, base + P60, P60, 120.0f, 1, 0, 0, 1, 1, 0, 0, base + 2 * MS);
  say(&t, 1, base + 4 * MS, base + P60);
  mb_ps_submit(&p, 2, base + P60, base + P60 + 2 * MS, 2 * MS, base + P60 + P120, P120, 120.0f, 1, 0, 0, 1, 1, 1, 0,
               base + P60);
  say(&t, 2, base + P60 + 4 * MS, base + P60 + P120);
  mb_ps_submit(&p, 3, base + P60 + P120, base + P60 + P120 + 2 * MS, 2 * MS, base + P60 + 2 * P120, P60, 120.0f, 1, 0,
               0, 0, 0, 1, 0, base);
  say(&t, 3, base + P60 + P120 + 4 * MS, base + P60 + 2 * P120);
  poll(&p, &t, base + 100 * MS);
  taken(&p, d);
  CHECK(d[3] == 2 && d[5] == 1, "two active, one at 60 Hz on a 120 Hz display: %g %g", d[3], d[5]);
  CHECK(d[0] == 3 && d[1] == 0, "no jank");
}

static void reset_clears(void) {
  MBPresentTracker p = {0};
  Times t = {0};
  double d[MB_PS_FIELDS];
  int64_t base = 8000 * MS;
  frame(&p, 1, base, base + P120, 1, 0);
  say(&t, 1, base + 3 * MS, base + P120);
  poll(&p, &t, base + 2 * P120);
  taken(&p, d);
  frame(&p, 2, base + P120, base + 2 * P120, 1, 1);
  say(&t, 2, base + P120 + 3 * MS, base + 2 * P120 + 40 * P120);
  mb_ps_reset(&p);
  CHECK(p.count == 0, "let go");
  CHECK(!poll(&p, &t, base + 100 * P120), "nothing settled after the reset");
  int64_t shows = base + 120 * P120;
  frame(&p, 3, shows - 5 * MS, shows, 1, 1);
  say(&t, 3, shows - 2 * MS, shows);
  poll(&p, &t, shows + P120);
  taken(&p, d);
  CHECK(d[0] == 1 && d[1] == 0, "no jank across the reset: %g", d[1]);
}

static void chain_rules(void) {
  MBPresentTracker p = {0};
  Times t = {0};
  double d[MB_PS_FIELDS];
  int64_t base = 9000 * MS;
  frame(&p, 1, base, base + P120, 0, 0);
  say(&t, 1, base + 3 * MS, base + P120);
  int64_t s2 = base + 300 * MS;
  frame(&p, 2, s2 - 5 * MS, s2, 1, 0);
  say(&t, 2, s2 - 2 * MS, s2);
  int64_t s3 = s2 + 10 * P120;
  mb_ps_submit(&p, 3, s3 - 5 * MS, s3 - 3 * MS, 2 * MS, s3, P120, 120.0f, 2, 0, 0, 1, 1, 1, 0, s3);
  say(&t, 3, s3 - 2 * MS, s3);
  int64_t s4 = s3 + 2500 * MS;
  mb_ps_submit(&p, 4, s4 - 5 * MS, s4 - 3 * MS, 2 * MS, s4, P120, 120.0f, 2, 0, 0, 1, 1, 1, 0, s4);
  say(&t, 4, s4 - 2 * MS, s4);
  poll(&p, &t, s4 + P120);
  taken(&p, d);
  CHECK(d[0] == 4 && d[1] == 0, "no jank: %g", d[1]);
}

static void ring_bounds(void) {
  MBPresentTracker p = {0};
  Times t = {0};
  double d[MB_PS_FIELDS];
  for (int k = 0; k < MB_PS_SLOTS + 1; k++) frame(&p, k, k * P120, (k + 1) * P120, 1, k > 0);
  CHECK(p.count == MB_PS_SLOTS, "sixteen: %d", p.count);
  frame(&p, MB_PS_SLOTS, 0, 0, 1, 1);
  CHECK(p.count == MB_PS_SLOTS, "the same id kept once");
  for (int k = 1; k <= MB_PS_SLOTS; k++) say(&t, k, k * P120 + 3 * MS, (k + 1) * P120);
  poll(&p, &t, 100 * P120);
  taken(&p, d);
  CHECK(d[0] == MB_PS_SLOTS && d[1] == 0, "frame 0 let go, the rest on time: %g %g", d[0], d[1]);
  frame(&p, -3, 0, 0, 1, 1);
  CHECK(p.count == 0, "nothing kept for no id");
}

static void silent_device_tells_nothing(void) {
  MBPresentTracker p = {0};
  Times t = {0};
  double d[MB_PS_FIELDS];
  for (int k = 1; k <= 5; k++) {
    frame(&p, k, k * P120, (k + 1) * P120, 1, k > 1);
    say(&t, k, MB_PS_INVALID, MB_PS_INVALID);
  }
  CHECK(!poll(&p, &t, 100 * P120), "poll: nothing counted");
  CHECK(!mb_ps_take(&p, d), "take: nothing to send");
  CHECK(p.count == 0, "all settled");
}

static void paced_only_tells_gpu_alone(void) {
  MBPresentTracker p = {0};
  Times t = {0};
  double d[MB_PS_FIELDS] = {0};
  int64_t base = 10000 * MS;
  mb_ps_submit(&p, 1, base, base + 3 * MS, 3 * MS, base + 50 * MS, 50 * MS, 120.0f, 1, 1, 1, 0, 0, 0, 0, base);
  say(&t, 1, base + 4 * MS, base + 50 * MS);
  poll(&p, &t, base + 100 * MS);
  CHECK(mb_ps_take(&p, d), "a GPU time to tell");
  CHECK(d[0] == 0 && d[1] == 0 && d[3] == 0, "no present frame: %g", d[0]);
  CHECK(d[6] == 1 && d[11] == 120, "its GPU time and the top rate");
}

static void ltpo_ramp_first_active_frame(void) {
  MBPresentTracker p = {0};
  Times t = {0};
  double d[MB_PS_FIELDS];
  int64_t base = 11000 * MS;
  int64_t p24 = 41666667LL;
  int64_t shows = base + p24;
  mb_ps_submit(&p, 1, base, base + 40 * MS, 3 * MS, shows, p24, 120.0f, 1, 0, 1, 1, 1, 0, 0, base + 40 * MS);
  say(&t, 1, base + 42 * MS, shows + 2 * p24);
  poll(&p, &t, base + 300 * MS);
  taken(&p, d);
  CHECK(d[0] == 1 && d[1] == 1 && d[2] == 2, "late two 24 Hz refreshes: %g %g %g", d[0], d[1], d[2]);
  CHECK(d[3] == 1 && d[4] == 1 && d[5] == 1, "active, active jank, low rate: %g %g %g", d[3], d[4], d[5]);
  CHECK(d[6] == 1 && fabs(d[9] - 5.0) < 1e-6 && d[7] == 0, "GPU 5 ms, the sleep left out: %g", d[9]);
}

static void rest_gap_checks_own_deadline(void) {
  MBPresentTracker p = {0};
  Times t = {0};
  double d[MB_PS_FIELDS];
  int64_t base = 12000 * MS;
  frame(&p, 1, base, base + P120, 1, 0);
  say(&t, 1, base + 3 * MS, base + P120);
  int64_t shows = base + 2500 * MS;
  frame(&p, 2, shows - 6 * MS, shows, 1, 1);
  say(&t, 2, shows - 3 * MS, shows + 3 * P120);
  poll(&p, &t, shows + 10 * P120);
  taken(&p, d);
  CHECK(d[0] == 2 && d[1] == 1 && d[2] == 3, "its own deadline missed by 3: %g %g", d[1], d[2]);
}

static void quiet_frames_not_missed(void) {
  int64_t shows = 1000 * MS, step = 12 * P120;
  double d[MB_PS_FIELDS];
  MBPresentTracker was = {0};
  Times tw = {0};
  frame(&was, 1, shows - 4 * MS, shows, 1, 0);
  say(&tw, 1, shows - 2 * MS, shows);
  frame(&was, 2, shows + step - 4 * MS, shows + step, 1, 0);
  say(&tw, 2, shows + step - 2 * MS, shows + step);
  poll(&was, &tw, shows + step + P120);
  taken(&was, d);
  CHECK(d[1] == 1 && d[2] == 11, "chained across the still refreshes: 11 missed beats: %g %g", d[1], d[2]);

  MBPresentTracker p = {0};
  Times t = {0};
  frame(&p, 1, shows - 4 * MS, shows, 1, 0);
  say(&t, 1, shows - 2 * MS, shows);
  mb_ps_submit(&p, 2, shows + step - 4 * MS, shows + step - 2 * MS, 2 * MS, shows + step, P120, 120.0f, 1, 0, 0, 1, 1,
               0, 1, shows + step - 2 * MS);
  say(&t, 2, shows + step - 2 * MS, shows + step);
  poll(&p, &t, shows + step + P120);
  taken(&p, d);
  CHECK(d[0] == 2 && d[1] == 0 && d[2] == 0, "after quiet frames, shown when it owed: %g %g", d[1], d[2]);
  mb_ps_submit(&p, 3, shows + 2 * step - 4 * MS, shows + 2 * step - 2 * MS, 2 * MS, shows + 2 * step, P120, 120.0f, 1,
               0, 0, 1, 1, 0, 1, shows + 2 * step - 2 * MS);
  say(&t, 3, shows + 2 * step - 2 * MS, shows + 2 * step);
  mb_ps_submit(&p, 4, shows + 3 * step - 4 * MS, shows + 3 * step - 2 * MS, 2 * MS, shows + 3 * step, P120, 120.0f, 1,
               0, 0, 1, 1, 0, 1, shows + 3 * step - 2 * MS);
  say(&t, 4, shows + 3 * step - 2 * MS, shows + 3 * step + 2 * P120);
  poll(&p, &t, shows + 3 * step + 3 * P120);
  taken(&p, d);
  CHECK(d[1] == 1 && d[2] == 2, "after quiet frames, two past its own shows: %g %g", d[1], d[2]);
  frame(&p, 5, shows + 3 * step + 2 * P120, shows + 3 * step + 3 * P120, 1, 1);
  say(&t, 5, shows + 3 * step + 3 * P120 - MS, shows + 3 * step + 5 * P120);
  poll(&p, &t, shows + 3 * step + 6 * P120);
  taken(&p, d);
  CHECK(d[1] == 1 && d[2] == 2, "the next chained to it: %g %g", d[1], d[2]);
}

// The app gone to the background (or a window trimmed) after frames were shown: what the system said before is counted;
// the frames in flight, let go of by the system as it hides the app (told never shown, 0) or not told yet, never jank;
// and the first frame after, back in front, chained to nothing.
static void wind_down_counts_no_jank(void) {
  MBPresentTracker p = {0};
  Times t = {0};
  double d[MB_PS_FIELDS];
  int64_t base = 13000 * MS;
  for (int k = 1; k <= 5; k++) frame(&p, k, base + k * P120 - 6 * MS, base + k * P120, 1, k > 1);
  say(&t, 1, base + P120 - 3 * MS, base + P120);
  say(&t, 2, base + 2 * P120 - 3 * MS, base + 2 * P120);
  say(&t, 3, base + 3 * P120 - 3 * MS, MB_PS_INVALID);  // (let go of as the app went to the background)
  say(&t, 4, MB_PS_PENDING, MB_PS_PENDING);            // (not said yet)
  // (5: its id no longer kept)
  CHECK(p.count == 5, "five in flight");
  CHECK(mb_ps_wind_down(&p, times_read, &t), "what was said settled");
  mb_ps_reset(&p);
  taken(&p, d);
  CHECK(d[0] == 2 && d[1] == 0 && d[2] == 0 && d[4] == 0, "the two shown counted, the rest no jank: %g %g %g", d[0], d[1], d[2]);
  CHECK(p.count == 0, "none left in flight");
  // back in front, three seconds on: the first frame is shown on time, nothing chained across
  int64_t back = base + 3000 * MS;
  frame(&p, 6, back - 6 * MS, back, 1, 1);
  say(&t, 6, back - 3 * MS, back);
  poll(&p, &t, back + P120);
  taken(&p, d);
  CHECK(d[0] == 1 && d[1] == 0, "the first frame after: no jank: %g", d[1]);
  // (the same wound down by the plain poll instead, as before the fix: the frame let go of would be jank)
  MBPresentTracker q = {0};
  for (int k = 1; k <= 3; k++) frame(&q, k, base + k * P120 - 6 * MS, base + k * P120, 1, k > 1);
  poll(&q, &t, base + 4 * P120);
  taken(&q, d);
  CHECK(d[1] == 1, "a plain poll counts the frame let go of as jank (why wind_down): %g", d[1]);
}

// ── Why an active frame was jank ─────────────────────────────────────────────────────────────────────────────────────
// (these scenarios, to the number, are PresentTrackerTest.java's too)

enum {
  NEVER_SHOWN = MB_PS_NEVER_SHOWN,
  RATE_CHANGE = MB_PS_RATE_CHANGE,
  CPU_LATE = MB_PS_CPU_LATE,
  GPU_LATE = MB_PS_GPU_LATE,
  SKIPPED_BEAT = MB_PS_SKIPPED_BEAT,
  SYSTEM_LATE = MB_PS_SYSTEM_LATE,
  UNKNOWN = MB_PS_UNKNOWN,
  HOST_DRAWN = MB_PS_HOST_DRAWN,
  DRAW_BLOCKED = MB_PS_DRAW_BLOCKED,
};
enum { FOLLOWS = 1, QUIET = 2, REPLACED = 4, NO_DEADLINE = 8, NO_VSYNC = 16, PACED = 32, IDLE = 64, AGAIN = 128 };
#define NEVER (-1LL)
#define UNSAID (-1LL)
#define PENDING (-2LL)
#define WHY_BASE (20000 * MS)
static MBPresentTracker why;
static Times why_said;
static int64_t why_id, why_v, period, total_jank, totals[MB_PS_CAUSES];
static float mode_hz;
static uint64_t why_seed;

static void rate(int64_t period_ns, int hz) {
  period = period_ns;
  mode_hz = (float)hz;
}

static void begin(void) {
  memset(&why, 0, sizeof why);
  memset(&why_said, 0, sizeof why_said);
  why_id = 0;
  rate(P120, 120);
}

// A frame drawn for vsync `v`, its drawing's `start` and `end` and the GPU's completion from there (below 0 as the
// system says it), `cpu` of it running, to be shown at `shows`, its deadline a period before, and shown at `present`.
// Each asks for the next.
static void f(int64_t v, int64_t start, int64_t end, int64_t cpu, int64_t gpu, int64_t shows, int64_t present,
              int flags) {
  int64_t at = WHY_BASE + v;
  why_v = at;
  if (!(flags & AGAIN)) why_id++;
  mb_ps_submit_why(&why, why_id, at + start, at + end, cpu, shows < 0 ? 0 : WHY_BASE + shows, period, 120.0f, 1,
                   flags & PACED, flags & PACED, !(flags & IDLE), 1, flags & FOLLOWS, flags & QUIET, at + end, mode_hz,
                   shows < 0 || (flags & NO_DEADLINE) ? 0 : WHY_BASE + shows - period, flags & NO_VSYNC ? 0 : at,
                   flags & REPLACED);
  say(&why_said, why_id, gpu < 0 ? gpu : at + gpu, present < 0 ? present : WHY_BASE + present);
}

static void swapped(int64_t done, int64_t cpu) { mb_ps_swapped_last(&why, why_v + done, cpu); }
static void host(void) { mb_ps_note_host(&why); }
static void settle(void) { poll(&why, &why_said, why_v); }
static void reset(void) { mb_ps_reset(&why); }

_Static_assert(MB_PS_ALL == 28 && MB_PS_CAUSE_OUT_AT == 108 && MB_PS_CAUSES == 9 && MB_PS_OUT_SLOTS == 119,
               "hostapi.present_sample_slots and JankCauses");
_Static_assert(MB_PS_RATE_AT == 21 && MB_PS_RATE_FIELDS == 9 && MB_PS_FIELDS == 30 && MB_PS_RATE_OUT_AT == 93,
               "rate telemetry layout");

// Like present_sample_read, restore the unknowns even when reusing the buffer.
static int sample(MBPresentAcc *a, double out[static MB_PS_OUT_SLOTS]) {
  for (int k = 0; k < MB_PS_OUT_SLOTS; k++) out[k] = -1;
  int got = mb_ps_acc_take(a, out);
  int has_rate = got && out[MB_PS_RATE_OUT_AT] >= 0;
  for (int k = got ? MB_PS_ALL : 0; k < MB_PS_OUT_SLOTS; k++) {
    if (got && k >= MB_PS_CAUSE_OUT_AT && k < MB_PS_CAUSE_OUT_AT + MB_PS_CAUSES) continue;
    if (has_rate) {
      if (k >= 93 && k <= 96) continue;
      if (k == 99 && out[k] >= 0) continue;
      if (k == 100) continue;
      if (k >= 103 && k <= 104) continue;
      if (k >= 105 && k <= 106) continue;
      if (k == 107) continue;
    }
    CHECK(out[k] == -1, "slot %d not said: %g", k, out[k]);
  }
  if (has_rate) {
    CHECK(out[94] == 0 && out[95] == 0 && out[96] == 0, "apple vote/settling/redraws zero");
    CHECK(out[97] == -1 && out[98] == -1 && out[101] == -1 && out[102] == -1, "android-only slots stay -1");
  }
  if (got && out[MB_PS_CAUSE_OUT_AT] >= 0) {
    double sum = 0;
    for (int k = 0; k < MB_PS_CAUSES; k++) {
      double n = out[MB_PS_CAUSE_OUT_AT + k];
      CHECK(n >= 0, "cause %d: %g", k, n);
      sum += n;
    }
    CHECK(sum == out[4], "sample: causes %g, active jank %g", sum, out[4]);
  }
  return got;
}

// What settled: its active jank, and whether the causes sum to it in the tracker and the host's slots.
static void why_taken(double d[MB_PS_FIELDS], const char *what) {
  settle();
  memset(d, 0, sizeof(double) * MB_PS_FIELDS);
  int got = mb_ps_take(&why, d);
  double sum = 0;
  for (int k = 0; k < MB_PS_CAUSES; k++) sum += d[MB_PS_CAUSE_AT + k];
  CHECK(sum == d[4], "%s: the causes sum to the active jank: %g of %g", what, sum, d[4]);
  if (!got) return;
  MBPresentAcc a;
  double out[MB_PS_OUT_SLOTS];
  mb_ps_acc_init(&a);
  mb_ps_acc_settled(&a, d);
  CHECK(sample(&a, out) && out[4] == d[4], "%s: active jank %g", what, out[4]);
  for (int k = 0; k < MB_PS_CAUSES; k++)
    CHECK(out[MB_PS_CAUSE_OUT_AT + k] == d[MB_PS_CAUSE_AT + k], "%s: cause %d exported", what, k);
}

static void expect(int cause, int n, const char *what) {
  double d[MB_PS_FIELDS], *c = d + MB_PS_CAUSE_AT;
  why_taken(d, what);
  CHECK(d[4] == n && c[cause] == n, "%s: %d of cause %d in %g %g %g %g %g %g %g %g %g", what, n, cause, c[0], c[1],
        c[2], c[3], c[4], c[5], c[6], c[7], c[8]);
}

// One of each.
static void expect2(int one, int other, const char *what) {
  double d[MB_PS_FIELDS], *c = d + MB_PS_CAUSE_AT;
  why_taken(d, what);
  CHECK(d[4] == 2 && c[one] == 1 && c[other] == 1, "%s: causes %d and %d in %g %g %g %g %g %g %g %g %g", what, one,
        other, c[0], c[1], c[2], c[3], c[4], c[5], c[6], c[7], c[8]);
}

static void sums(void) {
  double d[MB_PS_FIELDS];
  why_taken(d, "random");
  total_jank += (int64_t)d[4];
  for (int k = 0; k < MB_PS_CAUSES; k++) totals[k] += (int64_t)d[MB_PS_CAUSE_AT + k];
  why_said.n = 0;
}

static int pick(int n) {
  why_seed = why_seed * 6364136223846793005ULL + 1442695040888963407ULL;
  return (int)((why_seed >> 33) % (uint64_t)n);
}

// Never shown.
static void why_never_shown(void) {
  begin();
  f(0, 1 * MS, 3 * MS, 2 * MS, 5 * MS, 2 * P120, 2 * P120, 0);
  f(P120, 1 * MS, 3 * MS, 2 * MS, 5 * MS, 3 * P120, NEVER, FOLLOWS);
  expect(NEVER_SHOWN, 1, "never shown");
}

// The display's rate changed: only the refresh the shorter period alone counts, and only up to 120 Hz.
static void why_rate_change(void) {
  begin();
  rate(P60, 60);
  f(0, 1 * MS, 3 * MS, 2 * MS, 5 * MS, 2 * P60, 2 * P60, 0);
  rate(P120, 120);
  f(P60, 1 * MS, 3 * MS, 2 * MS, 5 * MS, 3 * P60, 3 * P60, FOLLOWS);
  expect(RATE_CHANGE, 1, "60 to 120 Hz: the first frame 16.7 ms on");

  begin();
  rate(P60, 60);
  f(0, 1 * MS, 3 * MS, 2 * MS, 5 * MS, 2 * P60, 2 * P60, 0);
  rate(P120, 120);
  f(P60, 1 * MS, 3 * MS, 2 * MS, 5 * MS, 3 * P60, 4 * P60, FOLLOWS);
  expect(SYSTEM_LATE, 1, "60 to 120 Hz, 33 ms on: a miss of its own");

  begin();
  f(0, 1 * MS, 3 * MS, 2 * MS, 5 * MS, 2 * P120, 2 * P120, 0);
  rate(P60, 60);
  f(P120, 1 * MS, 3 * MS, 2 * MS, 5 * MS, 2 * P120 + P60, 2 * P120 + P60, FOLLOWS);
  expect(RATE_CHANGE, 0, "120 to 60 Hz: 16.7 ms on, nothing missed");

  begin();
  f(0, 1 * MS, 3 * MS, 2 * MS, 5 * MS, 2 * P120, 2 * P120, 0);
  rate(P60, 60);
  f(P120, 1 * MS, 3 * MS, 2 * MS, 5 * MS, 2 * P120 + P60, 2 * P120 + 2 * P60, FOLLOWS);
  expect(SYSTEM_LATE, 1, "120 to 60 Hz, 33 ms on: a miss of its own");

  begin();
  f(0, 1 * MS, 3 * MS, 2 * MS, 5 * MS, 2 * P120, 2 * P120, 0);
  rate(P120 - P120 / 20, 120);
  f(P120, 1 * MS, 3 * MS, 2 * MS, 5 * MS, 3 * P120, 2 * P120 + P120 * 149 / 100, FOLLOWS);
  expect(SYSTEM_LATE, 1, "a period 5% off is the same rate, said a little apart");
}

// Drawn after its limit: by the thread's work, or by what it waited for.
static void why_thread_late(void) {
  begin();
  f(0, 1 * MS, 3 * MS, 2 * MS, 5 * MS, 2 * P120, 2 * P120, 0);
  f(P120, 1 * MS, 10 * MS, 9 * MS, 11 * MS, 3 * P120, 4 * P120, FOLLOWS);
  expect(CPU_LATE, 1, "9 ms of work past the deadline");

  begin();
  f(0, 1 * MS, 3 * MS, 2 * MS, 5 * MS, 2 * P120, 2 * P120, 0);
  f(P120, 1 * MS, 10 * MS, 2 * MS, 11 * MS, 3 * P120, 4 * P120, FOLLOWS);
  expect(DRAW_BLOCKED, 1, "2 ms of work in 9: in time but for the wait");

  begin();
  f(0, 1 * MS, 3 * MS, 2 * MS, 5 * MS, 2 * P120, 2 * P120, 0);
  f(P120, 1 * MS, 10 * MS, UNSAID, 11 * MS, 3 * P120, 4 * P120, FOLLOWS);
  expect(CPU_LATE, 1, "the thread's CPU time not known");

  begin();
  f(0, 1 * MS, 3 * MS, 2 * MS, 5 * MS, 2 * P120, 2 * P120, 0);
  f(P120, 9 * MS, 14 * MS, 1 * MS, 15 * MS, 3 * P120, 4 * P120, FOLLOWS);
  expect(CPU_LATE, 1, "begun after the deadline, whatever it then waited for");

  begin();
  f(0, 1 * MS, 3 * MS, 2 * MS, 5 * MS, 2 * P120, 2 * P120, 0);
  f(P120, 1 * MS, 10 * MS, 30 * MS, 11 * MS, 3 * P120, 4 * P120, FOLLOWS);
  expect(CPU_LATE, 1, "more CPU than time (the clocks' grain): no wait");

  begin();
  f(0, 1 * MS, 3 * MS, 2 * MS, 5 * MS, 2 * P120, 2 * P120, 0);
  f(P120, 1 * MS, P120, 7 * MS, P120, 3 * P120, 4 * P120, FOLLOWS);
  expect(SYSTEM_LATE, 1, "drawn and completed right at the deadline: in time");
}

// Handed over in time: the GPU's completion says which.
static void why_gpu_or_system(void) {
  begin();
  f(0, 1 * MS, 3 * MS, 2 * MS, 5 * MS, 2 * P120, 2 * P120, 0);
  f(P120, 1 * MS, 3 * MS, 2 * MS, 10 * MS, 3 * P120, 4 * P120, FOLLOWS);
  expect(GPU_LATE, 1, "the GPU done past the deadline");

  begin();
  f(0, 1 * MS, 3 * MS, 2 * MS, 5 * MS, 2 * P120, 2 * P120, 0);
  f(P120, 1 * MS, 3 * MS, 2 * MS, 5 * MS, 3 * P120, 4 * P120, FOLLOWS);
  expect(SYSTEM_LATE, 1, "all in time, shown late");

  begin();
  f(0, 1 * MS, 3 * MS, 2 * MS, 5 * MS, 2 * P120, 2 * P120, 0);
  f(P120, 1 * MS, 3 * MS, 2 * MS, UNSAID, 3 * P120, 4 * P120, FOLLOWS);
  f(2 * P120, 1 * MS, 3 * MS, 2 * MS, PENDING, 4 * P120, 6 * P120, FOLLOWS);
  f(3 * P120, 1 * MS, 3 * MS, 2 * MS, 0, 5 * P120, 8 * P120, FOLLOWS);
  expect(UNKNOWN, 3, "the GPU's completion never said, not said yet, before the drawing began");
}

// A pipeline a refresh behind throughout: each frame past its own deadline, none of the later ones late for it.
static void why_limit_moves_on(void) {
  begin();
  f(0, 1 * MS, 3 * MS, 2 * MS, 5 * MS, 2 * P120, 2 * P120, 0);
  f(P120, 1 * MS, 10 * MS, 9 * MS, 11 * MS, 3 * P120, 4 * P120, FOLLOWS);
  f(2 * P120, 1 * MS, 10 * MS, 9 * MS, 11 * MS, 4 * P120, 5 * P120, FOLLOWS);
  expect(CPU_LATE, 1, "the step to the later pipeline");
  f(3 * P120, 1 * MS, 10 * MS, 9 * MS, 11 * MS, 5 * P120, 7 * P120, FOLLOWS);
  expect(SYSTEM_LATE, 1, "ready for the refresh it was due at");
  f(4 * P120, 1 * MS, 27 * MS, 26 * MS, 28 * MS, 6 * P120, 9 * P120, FOLLOWS);
  expect(CPU_LATE, 1, "past the limit moved on");
}

// On time by its own shows, that one itself refreshes on.
static void why_target_apart(void) {
  begin();
  f(0, 1 * MS, 3 * MS, 2 * MS, 5 * MS, 2 * P120, 2 * P120, 0);
  f(2 * P120, 1 * MS, 3 * MS, 2 * MS, 5 * MS, 4 * P120, 4 * P120, 0);
  expect(SKIPPED_BEAT, 1, "begun two vsyncs on");

  begin();
  f(0, 1 * MS, 3 * MS, 2 * MS, 5 * MS, 2 * P120, 2 * P120, 0);
  f(P120, 1 * MS, 3 * MS, 2 * MS, 5 * MS, 4 * P120, 4 * P120, FOLLOWS);
  expect(SYSTEM_LATE, 1, "begun at the next vsync, given a later refresh");

  begin();
  f(0, 1 * MS, 3 * MS, 2 * MS, 5 * MS, 2 * P120, 2 * P120, 0);
  f(2 * P120, 1 * MS, 3 * MS, 2 * MS, 5 * MS, 4 * P120, 4 * P120, FOLLOWS);
  expect(UNKNOWN, 1, "following a frame not seen here");

  begin();
  f(0, 1 * MS, 3 * MS, 2 * MS, 5 * MS, 2 * P120, 2 * P120, 0);
  f(2 * P120, 1 * MS, 3 * MS, 2 * MS, 5 * MS, 4 * P120, 4 * P120, NO_VSYNC);
  expect(UNKNOWN, 1, "no vsync said");

  begin();
  f(0, 1 * MS, 3 * MS, 2 * MS, 5 * MS, 2 * P120, 2 * P120, 0);
  rate(P120, 60);
  f(2 * P120, 1 * MS, 3 * MS, 2 * MS, 5 * MS, 4 * P120, 4 * P120, 0);
  expect(UNKNOWN, 1, "the display's mode at 60 Hz, the vsyncs one of its refreshes apart");
  f(6 * P120, 1 * MS, 3 * MS, 2 * MS, 5 * MS, 8 * P120, 8 * P120, 0);
  expect(SKIPPED_BEAT, 1, "two of its refreshes apart");

  begin();
  f(0, 1 * MS, 3 * MS, 2 * MS, 5 * MS, 2 * P120, 2 * P120, 0);
  f(2 * P120, 1 * MS, 10 * MS, 9 * MS, 11 * MS, 4 * P120, 5 * P120, 0);
  expect(CPU_LATE, 1, "begun late and late by its own shows: what made it late");
}

// One between replaced as it waited for the drawing thread: what held the thread.
static void why_replaced(void) {
  begin();
  f(0, 1 * MS, 3 * MS, 2 * MS, 5 * MS, 2 * P120, 2 * P120, 0);
  swapped(20 * MS, 3 * MS);
  f(2 * P120, 1 * MS, 3 * MS, 2 * MS, 5 * MS, 4 * P120, 4 * P120, FOLLOWS | REPLACED);
  expect(DRAW_BLOCKED, 1, "the swap before stood past the replaced frame's limit");

  begin();
  f(0, 1 * MS, 3 * MS, 2 * MS, 5 * MS, 2 * P120, 2 * P120, 0);
  swapped(20 * MS, 18 * MS);
  f(2 * P120, 1 * MS, 3 * MS, 2 * MS, 5 * MS, 4 * P120, 4 * P120, FOLLOWS | REPLACED);
  expect(CPU_LATE, 1, "it worked past it");

  begin();
  f(0, 1 * MS, 3 * MS, 2 * MS, 5 * MS, 2 * P120, 2 * P120, 0);
  f(2 * P120, 1 * MS, 3 * MS, 2 * MS, 5 * MS, 4 * P120, 4 * P120, FOLLOWS | REPLACED);
  expect(CPU_LATE, 1, "what held it not seen");

  begin();
  f(0, 1 * MS, 3 * MS, 2 * MS, 5 * MS, 2 * P120, 2 * P120, 0);
  swapped(20 * MS, 3 * MS);
  f(2 * P120, 1 * MS, 3 * MS, 2 * MS, 5 * MS, 4 * P120, 4 * P120, FOLLOWS | REPLACED | NO_DEADLINE);
  expect(CPU_LATE, 1, "no deadline to hold it to");

  begin();
  f(0, 1 * MS, 3 * MS, 2 * MS, 5 * MS, 2 * P120, 2 * P120, 0);
  swapped(30 * MS, 3 * MS);
  f(2 * P120, 1 * MS, 3 * MS, 2 * MS, 5 * MS, UNSAID, 4 * P120, FOLLOWS | REPLACED);
  expect(CPU_LATE, 1, "nor shows");

  begin();
  f(0, 1 * MS, 3 * MS, 2 * MS, 5 * MS, 2 * P120, 2 * P120, 0);
  f(2 * P120, 1 * MS, 3 * MS, 2 * MS, 5 * MS, 4 * P120, 4 * P120, FOLLOWS | REPLACED);
  f(2 * P120, 1 * MS, 3 * MS, 2 * MS, 5 * MS, 4 * P120, 4 * P120, FOLLOWS | AGAIN);
  expect(CPU_LATE, 1, "the same frame said again keeps it");
}

// Unchained, its refresh held by a frame before shown late: that frame's cause.
static void why_held_by_before(void) {
  begin();
  f(0, 1 * MS, 3 * MS, 2 * MS, 10 * MS, 2 * P120, 4 * P120, 0);
  f(P120, 1 * MS, 3 * MS, 2 * MS, 5 * MS, 3 * P120, 5 * P120, QUIET);
  expect(GPU_LATE, 2, "the GPU's lateness before it");

  begin();
  f(0, 1 * MS, 3 * MS, 2 * MS, 10 * MS, 2 * P120, 4 * P120, 0);
  f(P120, 1 * MS, 3 * MS, 2 * MS, 5 * MS, 3 * P120, 5 * P120, FOLLOWS);
  f(2 * P120, 1 * MS, 3 * MS, 2 * MS, 5 * MS, 4 * P120, 6 * P120, QUIET);
  expect(GPU_LATE, 2, "through one that kept its pace");

  begin();
  f(0, 1 * MS, 3 * MS, 2 * MS, 5 * MS, 2 * P120, 4 * P120, PACED);
  f(P120, 1 * MS, 3 * MS, 2 * MS, 5 * MS, 3 * P120, 5 * P120, QUIET);
  expect(UNKNOWN, 1, "a paced frame before it: no cause known");

  begin();
  f(0, 1 * MS, 3 * MS, 2 * MS, 10 * MS, 2 * P120, 4 * P120, 0);
  f(P120, 1 * MS, 3 * MS, 2 * MS, 5 * MS, 3 * P120, 6 * P120, QUIET);
  expect2(GPU_LATE, SYSTEM_LATE, "a refresh later than that one held it: its own");

  begin();
  f(0, 1 * MS, 3 * MS, 2 * MS, 5 * MS, 2 * P120, 2 * P120, 0);
  f(P120, 1 * MS, 3 * MS, 2 * MS, 5 * MS, 2 * P120, 3 * P120, QUIET);
  expect(UNKNOWN, 1, "that one on time: no cause to give");

  begin();
  f(0, 1 * MS, 3 * MS, 2 * MS, 10 * MS, 2 * P120, 4 * P120, 0);
  f(3 * P120, 1 * MS, 3 * MS, 2 * MS, 5 * MS, 4 * P120 + P120 * 8 / 10, 4 * P120 + P120 * 14 / 10, QUIET);
  expect2(GPU_LATE, SYSTEM_LATE, "its refresh not the one held: its own");

  begin();
  f(0, 1 * MS, 3 * MS, 2 * MS, 10 * MS, 2 * P120, 4 * P120, 0);
  f(3 * P120, 1 * MS, 3 * MS, 2 * MS, 5 * MS, 5 * P120, 5 * P120, 0);
  f(4 * P120, 1 * MS, 3 * MS, 2 * MS, 5 * MS, 5 * P120, 6 * P120, QUIET);
  expect2(GPU_LATE, UNKNOWN, "one on time since: the earlier cause over");
}

// No shows or no deadline: only what is certain without them.
static void why_little_said(void) {
  begin();
  f(0, 1 * MS, 3 * MS, 2 * MS, 5 * MS, 2 * P120, 2 * P120, 0);
  f(2 * P120, 1 * MS, 3 * MS, 2 * MS, 5 * MS, UNSAID, 4 * P120, 0);
  expect(SKIPPED_BEAT, 1, "no shows: the vsyncs account for all of it");

  begin();
  f(0, 1 * MS, 3 * MS, 2 * MS, 5 * MS, 2 * P120, 2 * P120, 0);
  f(2 * P120, 1 * MS, 3 * MS, 2 * MS, 5 * MS, UNSAID, 5 * P120, 0);
  expect(UNKNOWN, 1, "the vsyncs account for one of two");

  begin();
  f(0, 1 * MS, 3 * MS, 2 * MS, 5 * MS, 2 * P120, 2 * P120, 0);
  f(P120, 1 * MS, 30 * MS, 28 * MS, 31 * MS, UNSAID, 5 * P120, FOLLOWS);
  expect(CPU_LATE, 1, "still working as it was due on the screen");

  begin();
  f(0, 1 * MS, 3 * MS, 2 * MS, 5 * MS, 2 * P120, 2 * P120, 0);
  f(P120, 1 * MS, 30 * MS, 2 * MS, 31 * MS, UNSAID, 5 * P120, FOLLOWS);
  expect(UNKNOWN, 1, "still drawing then, waiting: which made it late not certain");

  begin();
  f(0, 1 * MS, 3 * MS, 2 * MS, 5 * MS, 2 * P120, 2 * P120, 0);
  f(P120, 1 * MS, 10 * MS, 9 * MS, 11 * MS, UNSAID, 4 * P120, FOLLOWS);
  expect(UNKNOWN, 1, "drawn before it was due: no deadline to hold it to");

  begin();
  f(0, 1 * MS, 3 * MS, 2 * MS, 5 * MS, 2 * P120, 2 * P120, 0);
  f(P120, 1 * MS, 30 * MS, 28 * MS, 31 * MS, UNSAID, 5 * P120, FOLLOWS | NO_VSYNC);
  expect(UNKNOWN, 1, "nor a vsync: when it was due not known");

  begin();
  f(0, 1 * MS, 3 * MS, 2 * MS, 5 * MS, 2 * P120, 2 * P120, 0);
  f(P120, 1 * MS, 10 * MS, 9 * MS, 11 * MS, 3 * P120, 4 * P120, FOLLOWS | NO_DEADLINE);
  f(2 * P120, 1 * MS, 40 * MS, 39 * MS, 41 * MS, 4 * P120, 7 * P120, FOLLOWS | NO_DEADLINE);
  expect2(UNKNOWN, CPU_LATE, "shows with no deadline: past when it was due alone");
}

// The host drew the frames between alone: no gap on the screen.
static void why_host_drawn(void) {
  begin();
  f(0, 1 * MS, 3 * MS, 2 * MS, 5 * MS, 2 * P120, 2 * P120, 0);
  host();
  f(36 * P120, 1 * MS, 3 * MS, 2 * MS, 5 * MS, 38 * P120, 38 * P120, 0);
  expect(HOST_DRAWN, 1, "on time after 35 frames of the host's");
  f(38 * P120, 1 * MS, 3 * MS, 2 * MS, 5 * MS, 40 * P120, 40 * P120, 0);
  expect(SKIPPED_BEAT, 1, "said of the next frame alone");

  begin();
  f(0, 1 * MS, 3 * MS, 2 * MS, 5 * MS, 2 * P120, 2 * P120, 0);
  host();
  f(36 * P120, 1 * MS, 3 * MS, 2 * MS, 10 * MS, 38 * P120, 39 * P120, 0);
  expect(GPU_LATE, 1, "late by its own shows: its own");

  begin();
  f(0, 1 * MS, 3 * MS, 2 * MS, 5 * MS, 2 * P120, 2 * P120, 0);
  host();
  f(36 * P120, 1 * MS, 3 * MS, 2 * MS, 5 * MS, UNSAID, 38 * P120, 0);
  expect(HOST_DRAWN, 1, "no shows said");

  begin();
  f(0, 1 * MS, 3 * MS, 2 * MS, 5 * MS, 2 * P120, 2 * P120, 0);
  host();
  f(36 * P120, 1 * MS, 3 * MS, 2 * MS, 5 * MS, 38 * P120, 38 * P120, 0);
  f(36 * P120, 1 * MS, 3 * MS, 2 * MS, 5 * MS, 38 * P120, 38 * P120, AGAIN);
  expect(HOST_DRAWN, 1, "the same frame said again keeps it");
}

// Only active frames have a cause, and a reset keeps what was counted, carrying nothing over.
static void why_active_alone(void) {
  begin();
  f(0, 1 * MS, 3 * MS, 2 * MS, 5 * MS, 2 * P120, 2 * P120, 0);
  f(P120, 1 * MS, 3 * MS, 2 * MS, 10 * MS, 3 * P120, 4 * P120, FOLLOWS | IDLE);
  f(2 * P120, 1 * MS, 3 * MS, 2 * MS, 5 * MS, 4 * P120, NEVER, FOLLOWS | IDLE);
  expect(GPU_LATE, 0, "not active: no cause");
  f(10 * P120, 1 * MS, 3 * MS, 2 * MS, 10 * MS, 12 * P120, 14 * P120, 0);
  settle();
  host();
  reset();
  f(11 * P120, 1 * MS, 3 * MS, 2 * MS, 5 * MS, 13 * P120, 13 * P120, 0);
  f(12 * P120, 1 * MS, 3 * MS, 2 * MS, 5 * MS, 14 * P120, 16 * P120, FOLLOWS);
  expect2(GPU_LATE, SYSTEM_LATE, "the one before the reset, and one after");
  f(20 * P120, 1 * MS, 3 * MS, 2 * MS, 10 * MS, 22 * P120, 24 * P120, 0);
  settle();
  reset();
  f(21 * P120, 1 * MS, 3 * MS, 2 * MS, 5 * MS, 23 * P120, 25 * P120, 0);
  expect2(GPU_LATE, SYSTEM_LATE, "nor held by one from before it");
}

// Frames of every kind at random: the causes always sum to the active jank, and to what PresentTrackerTest.java counts.
static void why_random(void) {
  begin();
  int64_t at = 0, shown = 0;
  total_jank = 0;
  why_seed = 1;
  for (int n = 1; n <= 40000; n++) {
    int fast = pick(40) != 0;
    if (pick(60) == 0) rate(fast ? P120 : P60, pick(3) == 0 ? 60 : 120);
    int64_t p = period;
    at += (pick(6) == 0 ? 2 + pick(3) : 1) * p;
    int64_t start = pick(12) * MS, end = start + (1 + pick(14)) * MS, cpu = pick(9) == 0 ? UNSAID : pick(14) * MS;
    int64_t gpu = pick(12) == 0 ? (pick(2) == 0 ? UNSAID : 0) : end + pick(10) * MS;
    int64_t shows = pick(10) == 0 ? UNSAID : at + (2 + (pick(9) == 0 ? 1 : 0)) * p;
    int64_t present = at + (2 + (pick(3) == 0 ? pick(4) : 0)) * p;
    if (present < shown + p) present = shown + p;
    int flags = pick(5) != 0 ? FOLLOWS : 0;
    if (pick(15) == 0) flags |= QUIET;
    if (pick(8) == 0) flags |= REPLACED;
    if (pick(12) == 0) flags |= NO_DEADLINE;
    if (pick(12) == 0) flags |= NO_VSYNC;
    if (pick(30) == 0) flags |= PACED;
    if (pick(8) == 0) flags |= IDLE;
    if (pick(25) == 0) flags |= AGAIN;
    if (pick(20) == 0) host();
    int never = pick(30) == 0;
    f(at, start, end, cpu, gpu, shows, never ? NEVER : present, flags);
    if (!never) shown = present;
    if (pick(4) == 0) {
      // Java evaluates arguments left to right. C can advance the seed for the CPU time first.
      int64_t done = end + pick(30) * MS;
      int64_t run = pick(20) * MS;
      swapped(done, run);
    }
    if (pick(3) == 0) sums();
    if (pick(900) == 0) reset();
  }
  sums();
  int64_t want[MB_PS_CAUSES] = {1027, 1, 2065, 760, 238, 1223, 3222, 140, 565}, all = 0;
  for (int k = 0; k < MB_PS_CAUSES; k++) {
    all += want[k];
    CHECK(totals[k] == want[k], "random: cause %d: %lld", k, (long long)totals[k]);
  }
  CHECK(total_jank == all, "random: %lld", (long long)total_jank);
}

// ── Apple's table and sums ──────────────────────────────────────────────────────────────────────────────────────────

// A link tick and its answer. The work is due one refresh after the tick, independently of how many
// refreshes the compositor takes to show it. Check the prediction before the answer becomes available.
static void link_frame(MBPresentTracker *t, int64_t v, int flags, int end_ms, int cpu_ms, int gpu_ms,
                       int predicted, int shown) {
  int64_t target = v + P120, end = v + end_ms * MS;
  int64_t shows = mb_ps_expected_show(t, target, P120, 120, 1);
  CHECK(shows == (predicted < 0 ? 0 : target + predicted * P120), "tick %lld: expected offset %d, shows %lld",
        (long long)v, predicted, (long long)shows);
  int requested = !(flags & IDLE);
  t->prev_asked_next = requested;
  mb_ps_submit_why(t, v, v + MS, end, cpu_ms * MS, shows, P120, 120, 1, flags & PACED, 0, requested, 0,
                   flags & FOLLOWS, flags & QUIET, end, 120, target, v, flags & REPLACED);
  Times answer = {0};
  int64_t present = target + shown * P120;
  say(&answer, v, v + gpu_ms * MS, present);
  CHECK(poll(t, &answer, present) && t->count == 0, "link frame settled");
}

static void link_counts(MBPresentTracker *t, MBPresentAcc *a, int frames, int jank, int cause, int late_total) {
  double d[MB_PS_FIELDS] = {0}, out[MB_PS_OUT_SLOTS];
  CHECK(mb_ps_take(t, d), "link frames taken");
  mb_ps_acc_settled(a, d);
  CHECK(sample(a, out), "link counts exported");
  CHECK(out[0] == frames && out[1] == jank && out[2] == jank && a->late_total == late_total,
        "frames %g, jank %g, missed %g, late total %lld", out[0], out[1], out[2], (long long)a->late_total);
  CHECK(out[4] == (cause >= 0), "active jank %g", out[4]);
  for (int k = 0; k < MB_PS_CAUSES; k++)
    CHECK(out[MB_PS_CAUSE_OUT_AT + k] == (k == cause), "expected cause %d, cause %d: %g", cause, k,
          out[MB_PS_CAUSE_OUT_AT + k]);
}

static void link_delay(void) {
  for (int lead = 0; lead <= 2; lead++) {
    MBPresentTracker t = {0};
    MBPresentAcc a;
    mb_ps_acc_init(&a);
    int64_t v = WHY_BASE;
    // Sparse single repaints, then a spinner whose unchanged steps never reach the display.
    for (int k = 0; k < 40; k++, v += 24 * P120)
      link_frame(&t, v, IDLE, 3, 2, 5, k < 2 ? -1 : lead, lead);
    link_counts(&t, &a, 40, 0, -1, 0);
    for (int k = 0; k < 40; k++, v += 12 * P120) link_frame(&t, v, QUIET, 3, 2, 5, lead, lead);
    link_counts(&t, &a, 40, 0, -1, 0);
    // A late first frame counts even without a predecessor. The next frame shows one beat later.
    link_frame(&t, v, IDLE, 3, 2, 12, lead, lead + 1);
    link_frame(&t, v + P120, FOLLOWS, 3, 2, 5, lead, lead + 1);
    link_counts(&t, &a, 2, 1, -1, 1);
    v += 24 * P120;
    link_frame(&t, v, IDLE, 3, 2, 5, lead, lead);
    link_frame(&t, v + 2 * P120, 0, 3, 2, 5, lead, lead);
    link_counts(&t, &a, 2, 1, SKIPPED_BEAT, 2);
    link_frame(&t, v + 4 * P120, FOLLOWS | REPLACED, 3, 2, 5, lead, lead);
    link_counts(&t, &a, 1, 1, CPU_LATE, 3);
    link_frame(&t, v + 5 * P120, FOLLOWS, 12, 11, 13, lead, lead + 1);
    link_counts(&t, &a, 1, 1, CPU_LATE, 4);
    v += 24 * P120;
    link_frame(&t, v, IDLE, 3, 2, 5, lead, lead);
    link_frame(&t, v + P120, FOLLOWS, 3, 2, 12, lead, lead + 1);
    link_counts(&t, &a, 2, 1, GPU_LATE, 5);
    v += 24 * P120;
    link_frame(&t, v, IDLE, 3, 2, 5, lead, lead);
    link_frame(&t, v + P120, FOLLOWS, 12, 2, 13, lead, lead + 1);
    link_counts(&t, &a, 2, 1, DRAW_BLOCKED, 6);
  }
}

static void link_history(void) {
  MBPresentTracker t = {0};
  int64_t v = WHY_BASE;
  // Paced frames and frames that missed their deadline don't teach the compositor's delay.
  link_frame(&t, v, PACED, 3, 2, 5, -1, 0);
  link_frame(&t, v + P120, IDLE, 3, 2, 12, -1, 4);
  link_frame(&t, v + 8 * P120, IDLE, 12, 11, 13, -1, 4);
  v += 20 * P120;
  for (int k = 0; k < 32; k++, v += 8 * P120)
    link_frame(&t, v, IDLE, 3, 2, 5, k < 2 ? -1 : 2, k == 2 ? 0 : k == 3 ? 5 : 2);
  // Keep one early and one late answer from moving the estimate. Age the old cadence out of the ring.
  for (int k = 0; k < 32; k++, v += 8 * P120) link_frame(&t, v, IDLE, 3, 2, 5, k < 31 ? 2 : 3, 3);
  CHECK(mb_ps_expected_show(&t, v, P120 + 1, 120, 1) == v + 3 * (P120 + 1), "allow rounding at the same rate");
  CHECK(!mb_ps_expected_show(&t, 0, P120, 120, 1), "no target");
  CHECK(!mb_ps_expected_show(&t, v, P60, 120, 1), "different cadence");
  CHECK(!mb_ps_expected_show(&t, v, P120, 144, 1), "different mode");
  CHECK(!mb_ps_expected_show(&t, v, P120, 120, 2), "different continuity");
  mb_ps_reset(&t);
  CHECK(!mb_ps_expected_show(&t, v, P120, 120, 1), "no delay carried across a reset");
}

static MBPresentSaid said;

// Frames put in the table as the renderer puts them, their answers written as Metal's handlers write them, settled by
// the tracker reading the table: the same counts as from PresentTrackerTest's Times.
static void said_table(void) {
  MBPresentTracker p = {0};
  double d[MB_PS_FIELDS];
  int64_t base = 2000 * MS;
  for (int k = 1; k <= 4; k++) {
    int64_t shows = base + k * P120;
    frame(&p, k, shows - 6 * MS, shows, 1, k > 1);
    mb_ps_said_put(&said, k, 9000 + (uint64_t)k, 0xd0 + (uint64_t)k);
  }
  // (nothing said yet: pending, kept)
  CHECK(!mb_ps_poll(&p, mb_ps_said_read, &said, base + 5 * P120), "pending");
  CHECK(p.count == 4, "kept: %d", p.count);
  for (int k = 1; k <= 3; k++) {
    mb_ps_said_gpu(&said, k, base + k * P120 - 3 * MS);
    CHECK(mb_ps_said_present(&said, 9000 + (uint64_t)k, 0xd0 + (uint64_t)k, base + k * P120), "frame %d found by its drawable", k);
  }
  mb_ps_said_gpu(&said, 4, base + 4 * P120 - 3 * MS);
  mb_ps_said_present(&said, 9004, 0xd4, base + 6 * P120);
  CHECK(!mb_ps_said_present(&said, 12345, 0xd1, base), "a drawable no frame has: nothing written");
  CHECK(!mb_ps_said_present(&said, 9001, 0xbad, base), "the same id of another drawable (another layer's): nothing written");
  mb_ps_poll(&p, mb_ps_said_read, &said, base + 7 * P120);
  taken(&p, d);
  CHECK(d[0] == 4 && d[1] == 1 && d[2] == 2, "as gapNotDoubleCounted: %g %g %g", d[0], d[1], d[2]);
  CHECK(d[6] == 4, "GPU ends read: %g", d[6]);

  // a slot taken by a newer frame: a stale handler's answer for the older one is read as not said
  mb_ps_said_put(&said, 20, 777, 0xa0);
  mb_ps_said_put(&said, 36, 778, 0xa1);  // (20 % 16 == 36 % 16)
  mb_ps_said_present(&said, 777, 0xa0, base);
  int64_t v[2];
  CHECK(mb_ps_said_read(&said, 36, v) == 1 && v[1] == MB_PS_PENDING, "stale answer not taken: %lld", (long long)v[1]);
  CHECK(mb_ps_said_read(&said, 20, v) == 0, "the older frame no longer kept");
  mb_ps_said_gpu(&said, 20, 5);
  CHECK(mb_ps_said_read(&said, 36, v) == 1 && v[0] == MB_PS_PENDING, "a stale GPU end not taken");
  // no frame number (a frame not kept): nothing written anywhere, nothing read
  MBPresentSaid before;
  memcpy(&before, &said, sizeof before);
  mb_ps_said_put(&said, -1, 55, 0xa2);
  mb_ps_said_gpu(&said, -1, 5);
  CHECK(memcmp(&before, &said, sizeof before) == 0, "a negative frame number writes nothing");
  CHECK(mb_ps_said_read(&said, -1, v) == 0, "a negative frame number reads nothing");
  // a table never put (all zero): frame 0 is no frame, never shown at 0
  MBPresentSaid zero;
  memset(&zero, 0, sizeof zero);
  CHECK(mb_ps_said_read(&zero, 0, v) == 0, "a zero table reads nothing for frame 0");
  // a table cleared (a window let go of): nothing of it read, a handler late for its drawable matches nothing
  mb_ps_said_put(&zero, 3, 9, 0xc0);
  mb_ps_said_clear(&zero);
  CHECK(mb_ps_said_read(&zero, 3, v) == 0 && !mb_ps_said_present(&zero, 9, 0xc0, base), "cleared: nothing read or written");

  // a window let go of and its slot given to a new one (mb_render_forget: the table put back to none), the new
  // window's drawable ids beginning again: a handler for the old window's drawable, late, never lands in the new table
  // (matched before the reset, written after it: its mark is not the new frame's; arriving after: no drawable matches)
  MBPresentSaid fresh;
  memset(&fresh, 0, sizeof fresh);
  mb_ps_said_put(&fresh, 1, 4, 0xbeef);  // (the new window's frame 1, its drawable id 4, as the old one's was)
  CHECK(!mb_ps_said_present(&fresh, 4, 0xdead, base), "the old window's drawable (another address): nothing written");
  CHECK(mb_ps_said_read(&fresh, 1, v) == 1 && v[1] == MB_PS_PENDING, "the new frame still waits for its own");
  // (a stale write landing on the slot after the new frame was put: present and mark written, its address not this one's)
  atomic_store(&fresh.present[1], base);
  atomic_store(&fresh.present_who[1], 0xdead);
  atomic_store(&fresh.present_mark[1], 4 + 1);
  CHECK(mb_ps_said_read(&fresh, 1, v) == 1 && v[1] == MB_PS_PENDING, "a stale write's mark is not the new frame's");
  CHECK(mb_ps_said_present(&fresh, 4, 0xbeef, base + P120) && mb_ps_said_read(&fresh, 1, v) == 1 && v[1] == base + P120,
        "the new frame's own answer taken");
}

static MBPresentAcc acc;

static void acc_sums(void) {
  double out[MB_PS_OUT_SLOTS];
  mb_ps_acc_init(&acc);
  CHECK(!sample(&acc, out), "nothing yet");
  // (stages before the host said its windows: those unknown, -1, never 0)
  double st0[MB_PS_STAGES] = {0.1, 0.1, 0.1, 0.1, 0.4};
  mb_ps_acc_stages(&acc, st0, 8.333, 8.333, 0);
  CHECK(sample(&acc, out) && out[MB_PS_WINDOWS] == -1 && out[MB_PS_SCREENS] == -1, "windows unknown: %g",
        out[MB_PS_WINDOWS]);
  for (int k = 0; k < MB_PS_CAUSES; k++) CHECK(out[MB_PS_CAUSE_OUT_AT + k] == -1, "only stages: cause %d", k);
  // A GPU completion alone is a tracker delta, even before the display has said it showed a frame.
  double gpu[MB_PS_FIELDS] = {[6] = 1};
  mb_ps_acc_settled(&acc, gpu);
  CHECK(sample(&acc, out) && out[6] == 1 && out[4] == 0 && acc.late_total == -1, "only GPU");
  for (int k = 0; k < MB_PS_CAUSES; k++) CHECK(out[MB_PS_CAUSE_OUT_AT + k] == 0, "only GPU: cause %d", k);
  double d1[MB_PS_FIELDS] = {10, 2, 3, 4, 1, 0, 9, 2, 1, 12.5, 25.0, 120, 1, 0, 0, 0, 0, 0, 0, 0, 0};
  double d2[MB_PS_FIELDS] = {5, 1, 1, 0, 3, 0, 5, 1, 0, 30.0, 8.4, 0, 1, 0, 0, 0, 0, 0, 0, 0, 2};
  mb_ps_acc_settled(&acc, d1);
  mb_ps_acc_settled(&acc, d2);
  CHECK(acc.late_total == 3, "late since the run began: %lld", (long long)acc.late_total);
  double st1[MB_PS_STAGES] = {1.0, 0.5, 9.0, 2.0, 12.0};
  double st2[MB_PS_STAGES] = {10.0, -1, 3.0, 1.0, 5.0};
  mb_ps_acc_stages(&acc, st1, 8.333, 8.333, 0);
  mb_ps_acc_stages(&acc, st2, 8.333, 16.667, 1);
  mb_ps_acc_said(&acc, 2, 1);
  CHECK(sample(&acc, out), "taken");
  CHECK(out[4] == 4, "active jank: %g", out[4]);
  CHECK(out[MB_PS_CAUSE_OUT_AT + MB_PS_NEVER_SHOWN] == 2 && out[MB_PS_CAUSE_OUT_AT + MB_PS_DRAW_BLOCKED] == 2,
        "both tracker deltas, first and last cause");
  CHECK(out[0] == 15 && out[1] == 3 && out[2] == 4 && out[6] == 14, "summed: %g %g %g %g", out[0], out[1], out[2],
        out[6]);
  CHECK(out[9] == 30.0 && out[10] == 25.0 && out[11] == 120, "worsts the most, top kept: %g %g %g", out[9], out[10],
        out[11]);
  CHECK(out[MB_PS_STAGE_FRAMES] == 2, "two frames timed");
  CHECK(out[13] == 1 && out[14] == 10.0, "queue: one over, 10 ms: %g %g", out[13], out[14]);
  CHECK(out[15] == 0 && out[16] == 0.5, "ring: none over, untimed left out: %g %g", out[15], out[16]);
  CHECK(out[17] == 1 && out[18] == 9.0, "drawable: %g %g", out[17], out[18]);
  CHECK(out[21] == 1 && out[22] == 12.0, "job: %g %g", out[21], out[22]);
  CHECK(out[MB_PS_LINK_MIN] == 8.333 && out[MB_PS_LINK_MAX] == 16.667, "link span: %g %g", out[MB_PS_LINK_MIN],
        out[MB_PS_LINK_MAX]);
  CHECK(out[MB_PS_FALLBACK] == 1 && out[MB_PS_WINDOWS] == 2 && out[MB_PS_SCREENS] == 1, "fallback, windows, screens");
  CHECK(!sample(&acc, out), "taken once");
  double st3[MB_PS_STAGES] = {0.1, 0.1, 0.1, 0.1, 0.4};
  mb_ps_acc_stages(&acc, st3, 8.333, 8.333, 0);
  CHECK(sample(&acc, out) && out[0] == 0 && out[MB_PS_STAGE_FRAMES] == 1 && out[14] == 0.1 &&
            out[MB_PS_WINDOWS] == 2,
        "begun again, the windows still said: %g %g", out[14], out[MB_PS_WINDOWS]);
  for (int k = 0; k < MB_PS_CAUSES; k++) CHECK(out[MB_PS_CAUSE_OUT_AT + k] == -1, "stages after take: cause %d", k);
}

// Two writers race the sampler. Rendezvous after each batch so even a scheduler that runs a writer to the end
// exercises multiple takes. Every snapshot must balance, and every cause must arrive exactly once per frame.
enum { WRITERS = 2, BATCHES = 16, PER_CAUSE = 256 };
static atomic_int finished, released;
// Serialize the shared sums at the call sites, as apple_render.m does with its unfair lock.
static pthread_mutex_t acc_mu = PTHREAD_MUTEX_INITIALIZER;

static void *write_causes(void *arg) {
  (void)arg;
  double d[MB_PS_FIELDS] = {1, 1, 1, 1, 1};
  for (int b = 1; b <= BATCHES; b++) {
    while (atomic_load(&released) < b) sched_yield();
    for (int i = 0; i < PER_CAUSE * MB_PS_CAUSES; i++) {
      int k = MB_PS_CAUSE_AT + i % MB_PS_CAUSES;
      d[k] = 1;
      pthread_mutex_lock(&acc_mu);
      mb_ps_acc_settled(&acc, d);
      pthread_mutex_unlock(&acc_mu);
      d[k] = 0;
    }
    atomic_fetch_add(&finished, 1);
  }
  return NULL;
}

static void acc_concurrent(void) {
  pthread_t writers[WRITERS];
  mb_ps_acc_init(&acc);
  for (int i = 0; i < WRITERS; i++)
    if (pthread_create(&writers[i], NULL, write_causes, NULL) != 0) {
      fprintf(stderr, "could not start writer %d\n", i);
      exit(1);
    }
  for (int b = 1; b <= BATCHES; b++) {
    double out[MB_PS_OUT_SLOTS], totals[MB_PS_CAUSES] = {0};
    atomic_store(&released, b);
    for (;;) {
      int done = atomic_load(&finished) == WRITERS * b;
      pthread_mutex_lock(&acc_mu);
      int got = sample(&acc, out);
      pthread_mutex_unlock(&acc_mu);
      if (got) {
        CHECK(out[4] == out[0] && out[4] > 0 && out[MB_PS_CAUSE_OUT_AT] >= 0, "batch %d: %g of %g", b, out[4], out[0]);
        for (int k = 0; k < MB_PS_CAUSES; k++) totals[k] += out[MB_PS_CAUSE_OUT_AT + k];
      } else if (done) {
        break;
      } else {
        sched_yield();
      }
    }
    for (int k = 0; k < MB_PS_CAUSES; k++)
      CHECK(totals[k] == WRITERS * PER_CAUSE, "batch %d, cause %d: %g", b, k, totals[k]);
  }
  for (int i = 0; i < WRITERS; i++) CHECK(pthread_join(writers[i], NULL) == 0, "join writer %d", i);
  CHECK(acc.late_total == WRITERS * BATCHES * PER_CAUSE * MB_PS_CAUSES, "all late frames counted");
}

// A single owner of the table, tracker and sums needs no allocation, mutex or semaphore in the header.
static void hot_path_free(void) {
  MBPresentTracker p = {0};
  double d[MB_PS_FIELDS], out[MB_PS_OUT_SLOTS];
  long a0 = n_alloc, l0 = n_lock;
  for (int64_t k = 1; k <= 100000; k++) {
    int64_t start = k * P120;
    mb_ps_said_put(&said, k, (uint64_t)k * 3, 0x1000 + (uint64_t)k);
    int64_t target = start + P120;
    int64_t shows = mb_ps_expected_show(&p, target, P120, 120, 1);
    mb_ps_submit_why(&p, k, start, start + 2 * MS, 2 * MS, shows, P120, 120, 1, 0, 0, 1, 1, 1, 0,
                     start + 2 * MS, 120, target, start, 0);
    mb_ps_said_gpu(&said, k, start + 4 * MS);
    mb_ps_said_present(&said, (uint64_t)k * 3, 0x1000 + (uint64_t)k, start + 2 * P120);
    mb_ps_poll(&p, mb_ps_said_read, &said, start + 2 * P120);
    if (mb_ps_take(&p, d)) mb_ps_acc_settled(&acc, d);
    double st[MB_PS_STAGES] = {0.2, 0.1, 3.0, 1.0, 4.5};
    mb_ps_acc_stages(&acc, st, 8.333, 8.333, 0);
    if (k % 60 == 0) mb_ps_acc_take(&acc, out);
  }
  CHECK(n_alloc == a0, "no allocation: %ld", n_alloc - a0);
  CHECK(n_lock == l0, "header took a lock or waited: %ld", n_lock - l0);
}

static void rate_telemetry(void) {
  const int64_t p144 = (int64_t)(1e9 / 144.0);
  const int64_t p90 = (int64_t)(1e9 / 90.0);
  const int64_t p75 = (int64_t)(1e9 / 75.0);
  double d[MB_PS_FIELDS], out[MB_PS_OUT_SLOTS];

  // 1. Period buckets (60 / mid / 90 / 120 / 144 Hz), min/max ms, and ProMotion mode_hz=0 (no mismatch).
  {
    MBPresentTracker t = {0};
    Times ts = {0};
    MBPresentAcc a;
    mb_ps_acc_init(&a);
    int64_t base = 30000 * MS;
    int64_t periods[5] = {P60, p75, p90, P120, p144};
    int64_t at = base;
    for (int k = 0; k < 5; k++) {
      at += periods[k];
      mb_ps_submit_why(&t, k + 1, at - 2 * MS, at - MS, MS, at, periods[k], 120.0f, 1, 0, 0, 1, 1, k > 0, 0, at - MS,
                       0.0f, at - periods[k], at - periods[k], 0);
      say(&ts, k + 1, at - MS / 2, at);
    }
    poll(&t, &ts, at + P60);
    CHECK(mb_ps_take(&t, d), "buckets taken");
    CHECK(d[MB_PS_RATE_AT] == 1.0, "has_rate");
    CHECK(d[MB_PS_RATE_AT + 1] == 1.0, "60Hz bucket: %g", d[MB_PS_RATE_AT + 1]);
    CHECK(d[MB_PS_RATE_AT + 2] == 0.0, "mode_hz=0 recorded: %g", d[MB_PS_RATE_AT + 2]);
    CHECK(d[MB_PS_RATE_AT + 3] == 0.0, "no mode change: %g", d[MB_PS_RATE_AT + 3]);
    CHECK(d[MB_PS_RATE_AT + 4] == 1.0, "90Hz bucket: %g", d[MB_PS_RATE_AT + 4]);
    CHECK(d[MB_PS_RATE_AT + 5] == 1.0, "mid bucket: %g", d[MB_PS_RATE_AT + 5]);
    CHECK(fabs(d[MB_PS_RATE_AT + 6] - (double)p144 / 1e6) < 1e-6, "min period ms: %g", d[MB_PS_RATE_AT + 6]);
    CHECK(fabs(d[MB_PS_RATE_AT + 7] - (double)P60 / 1e6) < 1e-6, "max period ms: %g", d[MB_PS_RATE_AT + 7]);
    CHECK(d[MB_PS_RATE_AT + 8] == 0.0, "mode_hz=0 never mismatches: %g", d[MB_PS_RATE_AT + 8]);
    mb_ps_acc_settled(&a, d);
    CHECK(sample(&a, out), "buckets exported");
    CHECK(out[93] == 1 && out[94] == 0 && out[95] == 0 && out[96] == 0, "out[93..96]");
    CHECK(out[99] == 0 && out[100] == 0, "out[99..100]");
    CHECK(out[103] == 1 && out[104] == 1, "out[103..104]");
    CHECK(fabs(out[105] - (double)p144 / 1e6) < 1e-6 && fabs(out[106] - (double)P60 / 1e6) < 1e-6, "out[105..106]");
    CHECK(out[107] == 0, "out[107]");
  }

  // 2. active_mode_mismatch: 60Hz external screen on 144Hz link mismatches; matching 60Hz does not.
  {
    MBPresentTracker t = {0};
    Times ts = {0};
    int64_t at = 40000 * MS;
    mb_ps_submit_why(&t, 1, at, at + MS, MS, at + p144, p144, 144.0f, 1, 0, 0, 1, 1, 0, 0, at + MS, 60.0f, at, at, 0);
    say(&ts, 1, at + 2 * MS, at + p144);
    mb_ps_submit_why(&t, 2, at + P60, at + P60 + MS, MS, at + 2 * P60, P60, 60.0f, 1, 0, 0, 1, 1, 0, 0, at + P60 + MS,
                     60.0f, at + P60, at + P60, 0);
    say(&ts, 2, at + P60 + 2 * MS, at + 2 * P60);
    poll(&t, &ts, at + 4 * P60);
    CHECK(mb_ps_take(&t, d), "mismatch taken");
    CHECK(d[MB_PS_RATE_AT + 8] == 1.0, "only 144Hz on 60Hz mode mismatches: %g", d[MB_PS_RATE_AT + 8]);
    CHECK(d[MB_PS_RATE_AT + 1] == 1.0, "60Hz frame bucketed: %g", d[MB_PS_RATE_AT + 1]);
  }

  // 3. display_mode_changes across switches, epsilon, reset, and invalid mode values.
  {
    MBPresentTracker t = {0};
    Times ts = {0};
    int64_t at = 50000 * MS;
    mb_ps_submit_why(&t, 1, at, at + MS, MS, at + P60, P60, 60.0f, 1, 0, 0, 1, 0, 0, 0, at + MS, 60.0f, at, at, 0);
    say(&ts, 1, at + 2 * MS, at + P60);
    // Tiny delta <= 0.01 ignored.
    mb_ps_submit_why(&t, 2, at + P60, at + P60 + MS, MS, at + 2 * P60, P60, 60.0f, 1, 0, 0, 1, 0, 0, 0, at + P60 + MS,
                     60.005f, at + P60, at + P60, 0);
    say(&ts, 2, at + P60 + 2 * MS, at + 2 * P60);
    // Negative and NaN ignored.
    mb_ps_submit_why(&t, 3, at + 2 * P60, at + 2 * P60 + MS, MS, at + 3 * P60, P60, 60.0f, 1, 0, 0, 1, 0, 0, 0,
                     at + 2 * P60 + MS, -1.0f, at + 2 * P60, at + 2 * P60, 0);
    say(&ts, 3, at + 2 * P60 + 2 * MS, at + 3 * P60);
    mb_ps_submit_why(&t, 4, at + 3 * P60, at + 3 * P60 + MS, MS, at + 4 * P60, P60, 60.0f, 1, 0, 0, 1, 0, 0, 0,
                     at + 3 * P60 + MS, (float)NAN, at + 3 * P60, at + 3 * P60, 0);
    say(&ts, 4, at + 3 * P60 + 2 * MS, at + 4 * P60);
    // 60 -> 120 -> 0.
    mb_ps_submit_why(&t, 5, at + 4 * P60, at + 4 * P60 + MS, MS, at + 4 * P60 + P120, P120, 120.0f, 1, 0, 0, 1, 0, 0,
                     0, at + 4 * P60 + MS, 120.0f, at + 4 * P60, at + 4 * P60, 0);
    say(&ts, 5, at + 4 * P60 + 2 * MS, at + 4 * P60 + P120);
    mb_ps_submit_why(&t, 6, at + 5 * P60, at + 5 * P60 + MS, MS, at + 5 * P60 + P120, P120, 120.0f, 1, 0, 0, 1, 0, 0,
                     0, at + 5 * P60 + MS, 0.0f, at + 5 * P60, at + 5 * P60, 0);
    say(&ts, 6, at + 5 * P60 + 2 * MS, at + 5 * P60 + P120);
    poll(&t, &ts, at + 10 * P60);
    CHECK(mb_ps_take(&t, d), "mode changes taken");
    CHECK(d[MB_PS_RATE_AT + 2] == 0.0 && d[MB_PS_RATE_AT + 3] == 2.0, "mode=0 changes=2: %g %g", d[MB_PS_RATE_AT + 2],
          d[MB_PS_RATE_AT + 3]);

    // Reset preserves last_mode_hz so 0 -> reset -> 144 still counts as 1 change.
    mb_ps_reset(&t);
    int64_t r = at + 20 * P60;
    mb_ps_submit_why(&t, 7, r, r + MS, MS, r + p144, p144, 144.0f, 2, 0, 0, 0, 0, 0, 0, r + MS, 144.0f, r, r, 0);
    say(&ts, 7, r + 2 * MS, r + p144);
    poll(&t, &ts, r + 2 * P60);
    CHECK(mb_ps_take(&t, d), "post-reset mode change taken");
    CHECK(d[MB_PS_RATE_AT + 2] == 144.0 && d[MB_PS_RATE_AT + 3] == 1.0, "post-reset mode=144 changes=1: %g %g",
          d[MB_PS_RATE_AT + 2], d[MB_PS_RATE_AT + 3]);
    // Idle-only window emits has_rate=1 with period min/max = -1 on acc_take.
    MBPresentAcc a;
    mb_ps_acc_init(&a);
    mb_ps_acc_settled(&a, d);
    CHECK(sample(&a, out) && out[99] == 144.0 && out[100] == 1.0 && out[105] == -1.0 && out[106] == -1.0,
          "idle-only rate export: %g %g %g %g", out[99], out[100], out[105], out[106]);

    // Same mode after take reports display_mode_changes = 0.
    int64_t s = r + 10 * P60;
    mb_ps_submit_why(&t, 8, s, s + MS, MS, s + p144, p144, 144.0f, 2, 0, 0, 1, 0, 0, 0, s + MS, 144.0f, s, s, 0);
    say(&ts, 8, s + 2 * MS, s + p144);
    poll(&t, &ts, s + 2 * P60);
    CHECK(mb_ps_take(&t, d), "steady mode taken");
    CHECK(d[MB_PS_RATE_AT + 2] == 144.0 && d[MB_PS_RATE_AT + 3] == 0.0, "steady mode=144 changes=0");
  }

  // 4. Multi-window MBPresentAcc merge: active external 60Hz mode_hz not overwritten by idle built-in 0Hz.
  {
    MBPresentAcc a;
    mb_ps_acc_init(&a);
    double ext_active[MB_PS_FIELDS] = {
        [0] = 4, [3] = 4, [6] = 4, [11] = 144,
        [MB_PS_RATE_AT + 0] = 1.0, [MB_PS_RATE_AT + 1] = 2.0, [MB_PS_RATE_AT + 2] = 60.0,
        [MB_PS_RATE_AT + 3] = 1.0, [MB_PS_RATE_AT + 4] = 1.0, [MB_PS_RATE_AT + 5] = 1.0,
        [MB_PS_RATE_AT + 6] = 11.1, [MB_PS_RATE_AT + 7] = 16.7, [MB_PS_RATE_AT + 8] = 2.0,
    };
    double builtin_idle[MB_PS_FIELDS] = {
        [0] = 1, [3] = 0, [6] = 1, [11] = 120,
        [MB_PS_RATE_AT + 0] = 1.0, [MB_PS_RATE_AT + 2] = 0.0, [MB_PS_RATE_AT + 3] = 0.0,
    };
    double ext_active2[MB_PS_FIELDS] = {
        [0] = 2, [3] = 2, [6] = 2, [11] = 144,
        [MB_PS_RATE_AT + 0] = 1.0, [MB_PS_RATE_AT + 1] = 1.0, [MB_PS_RATE_AT + 2] = 60.0,
        [MB_PS_RATE_AT + 3] = 0.0, [MB_PS_RATE_AT + 4] = 0.0, [MB_PS_RATE_AT + 5] = 1.0,
        [MB_PS_RATE_AT + 6] = 8.3, [MB_PS_RATE_AT + 7] = 18.0, [MB_PS_RATE_AT + 8] = 1.0,
    };
    mb_ps_acc_settled(&a, builtin_idle);
    mb_ps_acc_settled(&a, ext_active);
    mb_ps_acc_settled(&a, builtin_idle);
    mb_ps_acc_settled(&a, ext_active2);
    mb_ps_acc_settled(&a, builtin_idle);
    CHECK(sample(&a, out), "merged export");
    CHECK(out[93] == 3 && out[99] == 60.0 && out[100] == 1 && out[103] == 1 && out[104] == 2 && out[107] == 3,
          "merged counts/mode: %g %g %g %g %g %g", out[93], out[99], out[100], out[103], out[104], out[107]);
    CHECK(fabs(out[105] - 8.3) < 1e-9 && fabs(out[106] - 18.0) < 1e-9, "merged min/max: %g %g", out[105], out[106]);

    // After take, rate state is cleared; next GPU-only delta leaves out[93..107] == -1.
    double gpu_only[MB_PS_FIELDS] = {[6] = 1};
    mb_ps_acc_settled(&a, gpu_only);
    CHECK(sample(&a, out), "gpu-only after rate");
    for (int k = 93; k <= 107; k++) CHECK(out[k] == -1, "gpu-only slot %d stays -1: %g", k, out[k]);
  }

  // 5. Paced-only frame emits GPU delta with has_rate = 0, leaving out[93..107] == -1.
  {
    MBPresentTracker t = {0};
    Times ts = {0};
    MBPresentAcc a;
    mb_ps_acc_init(&a);
    int64_t at = 60000 * MS;
    mb_ps_submit_why(&t, 1, at, at + 2 * MS, 2 * MS, at + 50 * MS, 50 * MS, 120.0f, 1, 1, 1, 0, 0, 0, 0, at + 2 * MS,
                     60.0f, at, at, 0);
    say(&ts, 1, at + 4 * MS, at + 50 * MS);
    poll(&t, &ts, at + 100 * MS);
    CHECK(mb_ps_take(&t, d) && d[MB_PS_RATE_AT] == 0.0, "paced only has_rate=0");
    mb_ps_acc_settled(&a, d);
    CHECK(sample(&a, out), "paced only exported");
    for (int k = 93; k <= 107; k++) CHECK(out[k] == -1, "paced slot %d stays -1: %g", k, out[k]);
  }

  // 6. Each bucket's bounds; off the mode either way, past a tenth alone; nothing of a span left in the next.
  {
    static const struct {
      double hz, mode;
      int n60, n90, mid, off;
    } F[] = {{64, 0, 1, 0, 0, 0},   {66, 0, 0, 0, 1, 0},   {81, 0, 0, 0, 1, 0},  {83, 0, 0, 1, 0, 0},
             {95, 0, 0, 1, 0, 0},   {97, 0, 0, 0, 0, 0},   {88, 100, 0, 1, 0, 1}, {92, 100, 0, 1, 0, 0},
             {108, 100, 0, 0, 0, 0}, {112, 100, 0, 0, 0, 1}};
    for (size_t k = 0; k < sizeof F / sizeof F[0]; k++) {
      MBPresentTracker t = {0};
      Times ts = {0};
      int64_t p = (int64_t)(1e9 / F[k].hz), at = 70000 * MS;
      mb_ps_submit_why(&t, 1, at, at + MS, MS, at + p, p, 120.0f, 1, 0, 0, 1, 1, 0, 0, at + MS, (float)F[k].mode, at,
                       at, 0);
      say(&ts, 1, at + 2 * MS, at + p);
      poll(&t, &ts, at + 2 * p);
      const double *r = d + MB_PS_RATE_AT;
      CHECK(mb_ps_take(&t, d) && r[1] == F[k].n60 && r[4] == F[k].n90 && r[5] == F[k].mid && r[8] == F[k].off,
            "%g Hz, mode %g: %g %g %g off %g", F[k].hz, F[k].mode, r[1], r[4], r[5], r[8]);
    }

    MBPresentTracker t = {0};
    Times ts = {0};
    MBPresentAcc a;
    mb_ps_acc_init(&a);
    int64_t at = 80000 * MS;
    // 60 Hz on a 59.94 Hz mode, then 120 Hz on a 60 Hz one, then a paced frame alone.
    for (int k = 1; k <= 3; k++) {
      int64_t p = k == 1 ? P60 : P120;
      mb_ps_submit_why(&t, k, at, at + MS, MS, at + p, p, 120.0f, 1, k == 3, 0, 1, 1, 0, 0, at + MS,
                       k == 1 ? 59.94f : 60.0f, at, at, 0);
      say(&ts, k, at + 2 * MS, at + p);
      poll(&t, &ts, at + 2 * p);
      CHECK(mb_ps_take(&t, d), "span %d", k);
      mb_ps_acc_settled(&a, d);
      CHECK(sample(&a, out), "span %d said", k);
      if (k == 1) CHECK(fabs(out[106] - (double)P60 / 1e6) < 1e-6 && out[100] == 0, "60 Hz: %g %g", out[106], out[100]);
      if (k == 2)
        CHECK(fabs(out[105] - (double)P120 / 1e6) < 1e-6 && out[105] == out[106] && out[100] == 1 && out[99] == 60,
              "its own periods, one change: %g %g %g %g", out[105], out[106], out[100], out[99]);
      if (k == 3) CHECK(out[93] == -1 && out[99] == -1, "a GPU time alone says no rate: %g %g", out[93], out[99]);
      at += 100 * MS;
    }
    // An idle window's sample on its own after an active one's leaves the mode to the reader's last (RateDiag::add).
    double idle[MB_PS_FIELDS] = {[0] = 1, [6] = 1, [MB_PS_RATE_AT] = 1.0, [MB_PS_RATE_AT + 2] = 0.0};
    mb_ps_acc_settled(&a, idle);
    CHECK(sample(&a, out) && out[93] == 0 && out[99] == -1, "idle alone: %g %g", out[93], out[99]);
  }
}

int main(void) {
  why_never_shown();
  why_rate_change();
  why_thread_late();
  why_gpu_or_system();
  why_limit_moves_on();
  why_target_apart();
  why_replaced();
  why_held_by_before();
  why_little_said();
  why_host_drawn();
  why_active_alone();
  why_random();
  quiet_frames_not_missed();
  silent_device_tells_nothing();
  paced_only_tells_gpu_alone();
  ltpo_ramp_first_active_frame();
  rest_gap_checks_own_deadline();
  deadline_miss();
  on_time();
  gap_not_double_counted();
  steady_offset_is_not_jank();
  never_shown();
  pending_retired();
  unread_retired();
  paced_strips_sleep();
  gpu_bounds();
  active_low_hz();
  reset_clears();
  chain_rules();
  ring_bounds();
  wind_down_counts_no_jank();
  link_delay();
  link_history();
  said_table();
  acc_sums();
  rate_telemetry();
  acc_concurrent();
  hot_path_free();
  if (failed) {
    fprintf(stderr, "present_settle_test: %d failed\n", failed);
    return 1;
  }
  printf("present_settle_test: ok\n");
  return 0;
}
