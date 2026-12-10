// present_settle.h on its own, against android/pacer/PresentTrackerTest.java: each of its scenarios run here with the
// same numbers and the same expectations, so Apple's frames are settled exactly as Android's are. Then the table
// Metal's handlers write into (MBPresentSaid) and the process's sums (MBPresentAcc), and that none of it allocates or
// takes a lock (every allocation and lock call the header could make counted).
//   cc -std=c11 -Wall -Wextra -Werror -O2 -Ipackages/host/native packages/host/tests/present_settle_test.c -lm
//     -o target/present_settle_test && target/present_settle_test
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

// ── Apple's table and sums ──────────────────────────────────────────────────────────────────────────────────────────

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
  double out[MB_PS_ALL];
  mb_ps_acc_init(&acc);
  CHECK(!mb_ps_acc_take(&acc, out), "nothing yet");
  // (stages before the host said its windows: those unknown, -1, never 0)
  double st0[MB_PS_STAGES] = {0.1, 0.1, 0.1, 0.1, 0.4};
  mb_ps_acc_stages(&acc, st0, 8.333, 8.333, 0);
  CHECK(mb_ps_acc_take(&acc, out) && out[MB_PS_WINDOWS] == -1 && out[MB_PS_SCREENS] == -1, "windows unknown: %g",
        out[MB_PS_WINDOWS]);
  double d1[MB_PS_FIELDS] = {10, 2, 3, 4, 1, 0, 9, 2, 1, 12.5, 25.0, 120};
  double d2[MB_PS_FIELDS] = {5, 1, 1, 0, 0, 0, 5, 1, 0, 30.0, 8.4, 0};
  mb_ps_acc_settled(&acc, d1);
  mb_ps_acc_settled(&acc, d2);
  CHECK(atomic_load(&acc.late_total) == 3, "late since the run began: %lld", (long long)atomic_load(&acc.late_total));
  double st1[MB_PS_STAGES] = {1.0, 0.5, 9.0, 2.0, 12.0};
  double st2[MB_PS_STAGES] = {10.0, -1, 3.0, 1.0, 5.0};
  mb_ps_acc_stages(&acc, st1, 8.333, 8.333, 0);
  mb_ps_acc_stages(&acc, st2, 8.333, 16.667, 1);
  mb_ps_acc_said(&acc, 2, 1);
  CHECK(mb_ps_acc_take(&acc, out), "taken");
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
  CHECK(!mb_ps_acc_take(&acc, out), "taken once");
  double st3[MB_PS_STAGES] = {0.1, 0.1, 0.1, 0.1, 0.4};
  mb_ps_acc_stages(&acc, st3, 8.333, 8.333, 0);
  CHECK(mb_ps_acc_take(&acc, out) && out[0] == 0 && out[MB_PS_STAGE_FRAMES] == 1 && out[14] == 0.1 &&
            out[MB_PS_WINDOWS] == 2,
        "begun again, the windows still said: %g %g", out[14], out[MB_PS_WINDOWS]);
}

// A long run of frames through the table, the tracker and the sums: no allocation, no lock.
static void hot_path_free(void) {
  MBPresentTracker p = {0};
  double d[MB_PS_FIELDS], out[MB_PS_ALL];
  long a0 = n_alloc, l0 = n_lock;
  for (int64_t k = 1; k <= 100000; k++) {
    int64_t start = k * P120;
    mb_ps_said_put(&said, k, (uint64_t)k * 3, 0x1000 + (uint64_t)k);
    frame(&p, k, start, 0, 1, 1);
    mb_ps_said_gpu(&said, k, start + 4 * MS);
    mb_ps_said_present(&said, (uint64_t)k * 3, 0x1000 + (uint64_t)k, start + 2 * P120);
    mb_ps_poll(&p, mb_ps_said_read, &said, start + 2 * P120);
    if (mb_ps_take(&p, d)) mb_ps_acc_settled(&acc, d);
    double st[MB_PS_STAGES] = {0.2, 0.1, 3.0, 1.0, 4.5};
    mb_ps_acc_stages(&acc, st, 8.333, 8.333, 0);
    if (k % 60 == 0) mb_ps_acc_take(&acc, out);
  }
  CHECK(n_alloc == a0, "no allocation: %ld", n_alloc - a0);
  CHECK(n_lock == l0, "no lock: %ld", n_lock - l0);
}

int main(void) {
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
  said_table();
  acc_sums();
  hot_path_free();
  if (failed) {
    fprintf(stderr, "present_settle_test: %d failed\n", failed);
    return 1;
  }
  printf("present_settle_test: ok\n");
  return 0;
}
