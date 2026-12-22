// Android host drawing a slide's frames alone on the GL thread while the app thread sleeps, end to end on an Android
// device or emulator (android/drive-e2e/e2e.sh): real MainActivity, MBView, Choreographer, EGL/GLES3, FrameMail, and
// android_host.c, driven via invar_main as a Pion app drives it (mb_host_group_set, mb_host_present, mb_host_group_way,
// mb_host_self_drive). Prints `ANDROIDDRIVE PASS` on success, `ANDROIDDRIVE FAILED` on failure.
#include <android/log.h>
#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "head_way.h"
#include "moonbit.h"

#define DLOG(...) __android_log_print(ANDROID_LOG_INFO, "ANDROIDDRIVE", __VA_ARGS__)

typedef void (*mb_frame_fn)(int32_t, double, double, double, double);
typedef void (*mb_pointer_fn)(int32_t, int32_t, double, double, int32_t);
typedef void (*mb_wheel_fn)(int32_t, double, double, double, double, int32_t);
typedef void (*mb_key_fn)(int32_t, int32_t, int32_t);
typedef void (*mb_text_fn)(int32_t, int32_t, moonbit_string_t, int32_t, int32_t);

void mb_host_run(moonbit_string_t title, mb_frame_fn frame, mb_pointer_fn pointer, mb_wheel_fn wheel, mb_key_fn key,
                 mb_text_fn text);
void mb_host_request_frame(void);
void mb_host_wake_now(void);
void mb_host_exit(int32_t code);
void mb_host_present(float *buf, int32_t count, double r, double g, double b);
void mb_host_group_set(int32_t id, const float *inst, const double *moves, int32_t n);
void mb_host_group_drop(int32_t id);
int32_t mb_host_ways_here(void);
void mb_host_group_way(int32_t id, const double *way, int32_t n);
void mb_host_self_drive(double until, const float *inst, int32_t n);
extern void (*mb_render_drive_seen)(double at, const float *inst, int32_t n);

static int failed;
#define CHECK(c, fmt, ...)                                                \
  do {                                                                    \
    if (!(c)) {                                                           \
      DLOG("FAIL %s:%d: %s: " fmt, __FILE__, __LINE__, #c, ##__VA_ARGS__); \
      failed = 1;                                                         \
    }                                                                     \
  } while (0)

#define N 64
static float frame_inst[N];
static float group_inst[N];

static pthread_mutex_t seen_mu = PTHREAD_MUTEX_INITIALIZER;
static int64_t seen_count;
static int64_t seen_bad;
static int64_t seen_gen_count;
static int active_gen;
static double seen_last_at;
static double active_way[MB_WAY_NUMBERS];
static int active_way_on;

static void on_drive_seen(double at, const float *inst, int32_t n) {
  pthread_mutex_lock(&seen_mu);
  seen_count++;
  seen_gen_count++;
  if (at > seen_last_at) seen_last_at = at;
  if (active_way_on && n >= 1) {
    float want_x = mb_way_at(active_way, at);
    if (inst[0] != want_x) seen_bad++;
  }
  pthread_mutex_unlock(&seen_mu);
}

static int64_t get_seen(double *last_at_out) {
  pthread_mutex_lock(&seen_mu);
  int64_t c = seen_count;
  if (last_at_out) *last_at_out = seen_last_at;
  pthread_mutex_unlock(&seen_mu);
  return c;
}

static int64_t get_gen_seen(int gen) {
  pthread_mutex_lock(&seen_mu);
  int64_t c = (gen == active_gen) ? seen_gen_count : -1;
  pthread_mutex_unlock(&seen_mu);
  return c;
}

static void frame_put(void) {
  memset(group_inst, 0, sizeof group_inst);
  group_inst[2] = 80.0f;
  group_inst[3] = 80.0f;
  group_inst[7] = 1.0f;
  group_inst[11] = 1.0f;
  double moves[1] = {0.0};
  mb_host_group_set(1, group_inst, moves, 1);
  memset(frame_inst, 0, sizeof frame_inst);
  frame_inst[5] = 13.0f;
  frame_inst[12] = 1.0f;
  frame_inst[13] = 0.0f;
  frame_inst[14] = 1.0f;
}

static void way_put(double *w, double start, double dur) {
  double n[MB_WAY_NUMBERS] = {0, 0.0, 1.0, 1, dur, 4, 0.0, 0.0, 200.0, 0.0, start, dur, -INFINITY, INFINITY, 1.0, 0.0};
  memcpy(w, n, sizeof n);
}

static int phase;
static double until, handed_at;
static int64_t drawn_before;

static void *wake_after_ms(void *arg) {
  int ms = (int)(intptr_t)arg;
  usleep((useconds_t)ms * 1000u);
  mb_host_wake_now();
  return NULL;
}

static atomic_int wait_bg;

static void *stop_via_group_after_ms(void *arg) {
  int gen = (int)(intptr_t)arg;
  usleep(200000u);
  double moves[1] = {0.0};
  mb_host_group_set(2, group_inst, moves, 1);
  int64_t after_set = get_gen_seen(gen);
  usleep(180000u);
  int64_t later = get_gen_seen(gen);
  CHECK(later == after_set, "none drawn alone after group_set: %lld", (long long)(later - after_set));
  DLOG("group_set: %lld frames drawn after group_set", (long long)(later - after_set));
  atomic_store(&wait_bg, 0);
  mb_host_wake_now();
  return NULL;
}

static void *stop_via_group_drop_after_ms(void *arg) {
  int gen = (int)(intptr_t)arg;
  usleep(180000u);
  mb_host_group_drop(1);
  int64_t after_drop = get_gen_seen(gen);
  usleep(180000u);
  int64_t later = get_gen_seen(gen);
  CHECK(later == after_drop, "none drawn alone after group_drop: %lld", (long long)(later - after_drop));
  DLOG("group_drop: %lld frames drawn after group_drop", (long long)(later - after_drop));
  atomic_store(&wait_bg, 0);
  mb_host_wake_now();
  return NULL;
}

static void spawn_detached(void *(*fn)(void *), void *arg) {
  pthread_t t;
  pthread_attr_t a;
  pthread_attr_init(&a);
  pthread_attr_setdetachstate(&a, PTHREAD_CREATE_DETACHED);
  pthread_create(&t, &a, fn, arg);
  pthread_attr_destroy(&a);
}

static int hand_over(double at, double dur) {
  frame_put();
  mb_host_present(frame_inst, 1, 1, 1, 1);
  double w[MB_WAY_NUMBERS];
  way_put(w, at, dur);
  pthread_mutex_lock(&seen_mu);
  memcpy(active_way, w, sizeof w);
  active_way_on = 1;
  active_gen++;
  seen_gen_count = 0;
  int gen = active_gen;
  pthread_mutex_unlock(&seen_mu);
  mb_host_group_way(1, w, MB_WAY_NUMBERS);
  until = at + dur;
  handed_at = at;
  drawn_before = get_seen(NULL);
  mb_host_self_drive(until, frame_inst, 1);
  return gen;
}

static void finish(void) {
  pthread_mutex_lock(&seen_mu);
  int64_t total = seen_count;
  int64_t bad = seen_bad;
  pthread_mutex_unlock(&seen_mu);
  CHECK(bad == 0, "every self-driven header matched mb_way_at bit-for-bit: bad=%lld", (long long)bad);
  DLOG("total_alone=%lld bad=%lld", (long long)total, (long long)bad);
  DLOG("%s", failed ? "ANDROIDDRIVE FAILED" : "ANDROIDDRIVE PASS");
}

static void frame(int32_t wid, double w, double h, double scale, double at) {
  (void)wid, (void)w, (void)h, (void)scale;
  if (atomic_load(&wait_bg)) return;
  switch (phase++) {
    case 0:
    case 1:
    case 2:
      frame_put();
      mb_host_present(frame_inst, 1, 1, 1, 1);
      mb_host_request_frame();
      return;
    case 3:
      CHECK(mb_host_ways_here() == 1, "Android two-thread host says ways_here=1");
      hand_over(at, 350.0);
      return;
    case 4: {
      double last_at = 0.0;
      int64_t drawn = get_seen(&last_at) - drawn_before;
      DLOG("alone: %lld frames over %.1f ms (end %.0f, last_driven=%.1f, app_at=%.1f)",
           (long long)drawn, at - handed_at, until - handed_at, last_at, at);
      CHECK(at >= until - 1e-6, "app woken at slide end, not before: %.3f < %.3f", at, until);
      CHECK(at >= last_at - 1e-6, "app clock monotonic past host's last driven frame: %.3f < %.3f", at, last_at);
      CHECK(at < until + 250.0, "app woken promptly after slide end: +%.1f ms", at - until);
      CHECK(drawn >= 10, "GL thread drew slide frames alone: %lld", (long long)drawn);
      // Case 2: wake_now interrupts mid-slide
      hand_over(at, 650.0);
      spawn_detached(wake_after_ms, (void *)(intptr_t)220);
      return;
    }
    case 5: {
      int64_t drawn = get_seen(NULL) - drawn_before;
      DLOG("interrupted: %lld frames alone, app woken at %.1f ms (end %.0f)",
           (long long)drawn, at - handed_at, until - handed_at);
      CHECK(at < until - 180.0, "wake_now ended self-drive early: %.1f ms", at - handed_at);
      CHECK(drawn >= 4, "host drew frames before interruption: %lld", (long long)drawn);
      // Case 3: group_set stops self-drive immediately
      atomic_store(&wait_bg, 1);
      int g3 = hand_over(at, 700.0);
      spawn_detached(stop_via_group_after_ms, (void *)(intptr_t)g3);
      return;
    }
    case 6: {
      // Case 4: group_drop stops self-drive immediately (tests two-thread barrier in groups.h)
      atomic_store(&wait_bg, 1);
      int g4 = hand_over(at, 700.0);
      spawn_detached(stop_via_group_drop_after_ms, (void *)(intptr_t)g4);
      return;
    }
    case 7: {
      // Case 5: rejected handover (no paths) fails open and wakes app promptly with 0 self-driven frames
      pthread_mutex_lock(&seen_mu);
      active_way_on = 0;
      pthread_mutex_unlock(&seen_mu);
      frame_put();
      mb_host_present(frame_inst, 1, 1, 1, 1);
      handed_at = at;
      drawn_before = get_seen(NULL);
      mb_host_self_drive(at + 400.0, frame_inst, 1);
      return;
    }
    case 8: {
      int64_t drawn = get_seen(NULL) - drawn_before;
      DLOG("refused: app woken in %.1f ms, alone=%lld", at - handed_at, (long long)drawn);
      CHECK(drawn == 0, "no path -> 0 self-driven frames: %lld", (long long)drawn);
      CHECK(at - handed_at < 200.0, "rejected self_drive failed open and woke app: %.1f ms", at - handed_at);
      finish();
      return;
    }
    default:
      return;
  }
}

static void on_text(int32_t wid, int32_t kind, moonbit_string_t s, int32_t a, int32_t b) {
  (void)wid, (void)kind, (void)s, (void)a, (void)b;
}
static void on_key(int32_t wid, int32_t code, int32_t mods) { (void)wid, (void)code, (void)mods; }
static void on_pointer(int32_t wid, int32_t k, double x, double y, int32_t id) {
  (void)wid, (void)k, (void)x, (void)y, (void)id;
}
static void on_wheel(int32_t wid, double a, double b, double c, double d, int32_t e) {
  (void)wid, (void)a, (void)b, (void)c, (void)d, (void)e;
}

int invar_main(int argc, char **argv) {
  (void)argc, (void)argv;
  mb_render_drive_seen = on_drive_seen;
  moonbit_string_t title = moonbit_make_string_raw(5);
  title[0] = 'd'; title[1] = 'r'; title[2] = 'i'; title[3] = 'v'; title[4] = 'e';
  mb_host_run(title, frame, on_pointer, on_wheel, on_key, on_text);
  return 0;
}
