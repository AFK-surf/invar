// The iOS host drawing a slide's frames alone, end to end on a simulator (scripts/test-ios-drive.sh): the real host
// (libinvar_host_ios.a: MBView, its display link, apple_render.m's drive) driven as the app's frames would drive it
// (mb_host_group_set, mb_host_present, then mb_host_group_way and mb_host_self_drive as ui's head_drive_hand_over says
// them). Checked: the host says it can (ways_here); handed a slide, it draws its frames itself with the app asleep (no
// frame of the app's asked till the slide's end) and wakes the app for a frame at that end, not before; a frame the
// app asks for meanwhile ends them at once (the app woken before the end); a group set ends them; handed nothing to
// move, it draws none. No screenshot: the lines it prints are the evidence, `DRIVE PASS` last as it exits 0.
#import <UIKit/UIKit.h>
#include <math.h>
#include <stdio.h>
#include "apple.h"
#include "head_way.h"
#include "moonbit.h"

void mb_host_run(moonbit_string_t title, mb_frame_fn frame, mb_pointer_fn pointer, mb_wheel_fn wheel, mb_key_fn key,
                 mb_text_fn text);
void mb_host_request_frame(void);
void mb_host_exit(int32_t code);
void mb_host_present(float *buf, int32_t count, double r, double g, double b);
void mb_host_group_set(int32_t id, const float *inst, const double *moves, int32_t n);
int32_t mb_host_ways_here(void);
void mb_host_group_way(int32_t id, const double *way, int32_t n);
void mb_host_self_drive(double until, const float *inst, int32_t n);
int64_t mb_ios_drive_frames(void);

static int failed;

#define CHECK(c, ...)                                                     \
  do {                                                                    \
    if (!(c)) {                                                           \
      fprintf(stderr, "DRIVE FAIL %s:%d: %s: ", __FILE__, __LINE__, #c);  \
      fprintf(stderr, __VA_ARGS__);                                       \
      fprintf(stderr, "\n");                                              \
      failed = 1;                                                         \
    }                                                                     \
  } while (0)

static moonbit_string_t mstr(NSString *s) {
  moonbit_string_t m = moonbit_make_string_raw((int32_t)s.length);
  [s getCharacters:(unichar *)m range:NSMakeRange(0, s.length)];
  return m;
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

#define N 64
// (the frame the app draws: group 1's header, its room one instance; group 1 a rect)
static float frame_inst[N];
static float group_inst[N];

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

// A linear tween across, 0 to 200 over `dur` ms from `start` (ui::head_way_numbers' slot 0).
static void way_put(double *w, double start, double dur) {
  double n[MB_WAY_NUMBERS] = {0, 0.0, 1.0, 1, dur, 4, 0.0, 0.0, 200.0, 0.0, start, dur, -INFINITY, INFINITY, 1.0, 0.0};
  memcpy(w, n, sizeof n);
}

static int phase;
static double until, handed_at;
static int64_t drawn_before;

static void finish(void) {
  fprintf(stderr, failed ? "DRIVE FAILED\n" : "DRIVE PASS\n");
  mb_host_exit(failed ? 1 : 0);
}

// The app's frame and its hand-over of the next ones till `at + dur` (ui's head_drive_hand_over).
static void hand_over(double at, double dur) {
  frame_put();
  mb_host_present(frame_inst, 1, 1, 1, 1);
  double w[MB_WAY_NUMBERS];
  way_put(w, at, dur);
  mb_host_group_way(1, w, MB_WAY_NUMBERS);
  until = at + dur;
  handed_at = at;
  drawn_before = mb_ios_drive_frames();
  mb_host_self_drive(until, frame_inst, 1);
}

static void frame(int32_t wid, double w, double h, double scale, double at) {
  (void)wid, (void)w, (void)h, (void)scale;
  switch (phase++) {
    case 0:
    case 1:
      // (a few frames first: the view and its link up)
      break;
    case 2:
      CHECK(mb_host_ways_here() == 1, "the host says it draws slides alone");
      hand_over(at, 300.0);
      return;
    case 3: {
      int64_t drawn = mb_ios_drive_frames() - drawn_before;
      fprintf(stderr, "DRIVE alone: %lld frames over %.1f ms, the app woken at %.1f ms past the hand-over (end %.0f)\n",
              (long long)drawn, at - handed_at, at - handed_at, until - handed_at);
      CHECK(at >= until - 1e-6, "the app woken at the slide's end, not before: %.3f < %.3f", at, until);
      CHECK(at < until + 100.0, "the app woken soon after its end: %.3f", at - until);
      CHECK(drawn >= 12, "the host drew the slide's frames alone: %lld", (long long)drawn);
      // (again, a frame asked for a third of the way: the host's frames ended, the app's drawn then)
      hand_over(at, 600.0);
      dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 200 * NSEC_PER_MSEC), dispatch_get_main_queue(), ^{
        mb_host_request_frame();
      });
      return;
    }
    case 4: {
      int64_t drawn = mb_ios_drive_frames() - drawn_before;
      fprintf(stderr, "DRIVE asked: %lld frames alone, the app's at %.1f ms (end %.0f)\n", (long long)drawn,
              at - handed_at, until - handed_at);
      CHECK(at < until - 200.0, "a frame asked for ends the host's frames before their end: %.1f", at - handed_at);
      CHECK(drawn >= 4, "the host drew frames alone before it: %lld", (long long)drawn);
      // (again, a group set a third of the way, then a frame asked: none drawn alone after the set)
      hand_over(at, 600.0);
      dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 200 * NSEC_PER_MSEC), dispatch_get_main_queue(), ^{
        double moves[1] = {0.0};
        mb_host_group_set(2, group_inst, moves, 1);
        drawn_before = mb_ios_drive_frames();
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 150 * NSEC_PER_MSEC), dispatch_get_main_queue(), ^{
          CHECK(mb_ios_drive_frames() == drawn_before, "none drawn alone after a group set: %lld",
                (long long)(mb_ios_drive_frames() - drawn_before));
          mb_host_request_frame();
        });
      });
      return;
    }
    case 5: {
      // (handed nothing to move: none drawn alone, the link stopped)
      frame_put();
      mb_host_present(frame_inst, 1, 1, 1, 1);
      drawn_before = mb_ios_drive_frames();
      mb_host_self_drive(at + 300.0, frame_inst, 1);
      dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 200 * NSEC_PER_MSEC), dispatch_get_main_queue(), ^{
        CHECK(mb_ios_drive_frames() == drawn_before, "no path, none drawn alone: %lld",
              (long long)(mb_ios_drive_frames() - drawn_before));
        finish();
      });
      return;
    }
    default: return;
  }
  mb_host_request_frame();
}

int main(void) {
  @autoreleasepool {
    mb_host_run(mstr(@"drive"), frame, on_pointer, on_wheel, on_key, on_text);
  }
  return 0;
}
