// Words that stand still, a glyph of them refused by the atlas queue (linux_render.c's mb_atlas_put: no memory for its
// copy): drawn whole again with nothing else happening, by the host's own frame (linux_text.c's put_refused):
//   - the frame that refused asks one frame, however many it refused; that frame draws every glyph again (the
//     generation moved on) and puts them, and no frame comes after it;
//   - refused on and on: the frame drawn to put them back, refused too, asks nothing more (no frame after frame
//     drawn for glyphs that cannot be put); the next frame something else asks for puts them, the queue taking them
//     again;
//   - refused on and on with a frame begun outside the window after each of its (a film's, in the same run): the
//     window's count kept its own (linux_app.c names no window once its frame is over), one frame asked still.
// The app is a stand-in for ui's text (text.pion): each frame it reads the atlas generation, and where it moved on,
// draws and puts its glyphs again (mb_host_glyph, mb_host_glyph_put). The window shown and drawn by its frame clock,
// as a run's is (linux_app.c); the queue's refusals made by the test (-Wl,--wrap=mb_atlas_put), the frames the text
// asks for counted (-Wl,--wrap=mb_host_request_frame). Linked against the Linux host objects
// (scripts/check-linux-host.sh), run under X (Xvfb) with Mesa's llvmpipe.
#define _POSIX_C_SOURCE 200809L
#include <epoxy/gl.h>
#include <gtk/gtk.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "moonbit.h"
#include "linux.h"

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

extern mb_callbacks mb_cb;
extern void mb_host_present(float *buf, int32_t count, double r, double g, double b);
extern void mb_linux_test_bind_window_slot(int32_t wid, GtkWidget *win);
extern GtkWidget *mb_linux_test_canvas(int32_t wid, double w, double h);
extern int32_t mb_host_text_key(moonbit_string_t text, double size, int32_t weight, int32_t face);
extern void mb_host_glyph(int32_t key, double *out);
extern void mb_host_glyph_put(int32_t key, int32_t x, int32_t y);
extern int32_t mb_host_atlas_generation(void);
extern void mb_text_atlas_lost(void);

static int g_failed = 0;
#define CHECK(cond, ...)                                          \
  do {                                                            \
    if (!(cond)) {                                                \
      fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
      fprintf(stderr, __VA_ARGS__);                               \
      fputc('\n', stderr);                                        \
      g_failed = 1;                                               \
    }                                                             \
  } while (0)

// ---- the atlas queue, as the test has it refuse ----

int __real_mb_atlas_put(int colour, int x, int y, int w, int h, const uint8_t *px);
static int refusing;        // the queue has no memory for a copy
// frames the queue refuses in, as each begins (frame): -1 every one
static int refuse_frames;
static int refused, taken;  // glyphs refused, glyphs taken
// (each glyph taken: where it was put and a sum of its pixels; the pixels of each refused, the same sum)
static uint32_t taken_sum[2], refused_sum[2];
static int put_slot = -1;
static uint32_t px_sum(int colour, int w, int h, const uint8_t *px) {
  uint32_t s = 2166136261u;
  for (size_t i = 0, n = (size_t)w * h * (colour ? 4 : 1); i < n; i++) s = (s ^ px[i]) * 16777619u;
  return s;
}
int __wrap_mb_atlas_put(int colour, int x, int y, int w, int h, const uint8_t *px) {
  uint32_t s = px_sum(colour, w, h, px);
  if (refusing) {
    refused++;
    if (put_slot >= 0) refused_sum[put_slot] = s;
    return 0;
  }
  int ok = __real_mb_atlas_put(colour, x, y, w, h, px);
  if (ok) {
    taken++;
    if (put_slot >= 0) taken_sum[put_slot] = s;
  }
  return ok;
}

// ---- the frames the text asks for ----

void __real_mb_host_request_frame(void);
static int text_asked;
void __wrap_mb_host_request_frame(void) {
  text_asked++;
  __real_mb_host_request_frame();
}

// ---- the app: words of two glyphs, standing still ----

static int32_t keys[2];
static int frames;
static int32_t seen_generation = -1;
static double frame_scale = 1.0;  // the window's, as its frames are drawn
static void frame(int32_t wid, double w, double h, double scale, double t) {
  (void)wid;
  (void)w, (void)h, (void)t;
  frames++;
  frame_scale = scale;
  refusing = refuse_frames != 0;
  if (refuse_frames > 0) refuse_frames--;
  int32_t g = mb_host_atlas_generation();
  if (g != seen_generation) {
    // (what the atlas held is gone: every glyph drawn and put again, as text.pion's words_forgotten has it)
    seen_generation = g;
    for (int i = 0; i < 2; i++) {
      double out[8] = {0};
      mb_host_glyph(keys[i], out);
      put_slot = i;
      mb_host_glyph_put(keys[i], 4 + i * 40, 4);
      put_slot = -1;
    }
  }
  float inst[60] = {0};
  mb_host_present(inst, 1, 1, 1, 1);
}

static void pump(int ms) {
  gint64 until = g_get_monotonic_time() + (gint64)ms * 1000;
  while (g_get_monotonic_time() < until) {
    while (g_main_context_iteration(NULL, FALSE)) {
    }
    g_usleep(2000);
  }
}

static int32_t key_of(uint16_t c) {
  moonbit_string_t s = moonbit_make_string_raw(1);
  s[0] = c;
  return mb_host_text_key(s, 24.0, 400, 0);
}

int main(void) {
  if (!getenv("DISPLAY") && !getenv("WAYLAND_DISPLAY")) {
    fprintf(stderr, "linux_glyph_heal_test: SKIP (no display)\n");
    return 0;
  }
  gtk_init();
  GtkWidget *win = gtk_window_new();
  gtk_window_set_default_size(GTK_WINDOW(win), 320, 240);
  mb_linux_test_bind_window_slot(0, win);
  GtkWidget *area = mb_linux_test_canvas(0, 320, 240);
  gtk_window_set_child(GTK_WINDOW(win), area);
  keys[0] = key_of('W'), keys[1] = key_of('g');
  mb_cb.frame = frame;
  gtk_window_present(GTK_WINDOW(win));
  for (int i = 0; i < 300 && !gtk_widget_get_mapped(win); i++) pump(10);
  CHECK(gtk_widget_get_mapped(win), "the window never shown");
  pump(300);
  CHECK(frames >= 1 && taken == 2 && refused == 0, "the first frame: %d frames, %d taken, %d refused", frames, taken,
        refused);
  pump(200);

  // 1. the atlas started over, the queue refusing both glyphs in the frame that puts them again: that frame asks one
  // frame, which puts both, the same pixels; then nothing more is drawn
  int f0 = frames, asked0 = text_asked;
  taken = refused = 0;
  memset(refused_sum, 0, sizeof refused_sum);
  memset(taken_sum, 0, sizeof taken_sum);
  mb_text_atlas_lost();
  refuse_frames = 1;  // (refusing in that frame alone: taken again once it is drawn)
  __real_mb_host_request_frame();  // (asked by something else: a motion, an input)
  pump(400);
  CHECK(refused == 2, "the refusing frame: %d refused", refused);
  CHECK(text_asked == asked0 + 1, "two refused in a frame asked %d frames", text_asked - asked0);
  CHECK(frames == f0 + 2, "standing words healed in %d frames (2 wanted: the one refused and the one it asked)",
        frames - f0);
  CHECK(taken == 2, "%d glyphs put by the frame the text asked for", taken);
  CHECK(taken_sum[0] == refused_sum[0] && taken_sum[1] == refused_sum[1] && taken_sum[0] != taken_sum[1],
        "the glyphs put again are not the ones refused");
  CHECK(text_asked == asked0 + 1, "the frame that healed asked %d more", text_asked - asked0 - 1);

  // 2. refused on and on: the frame that refused asks one; that one, refused too, asks nothing; no frame after it
  f0 = frames, asked0 = text_asked;
  taken = refused = 0;
  mb_text_atlas_lost();
  refuse_frames = -1;
  __real_mb_host_request_frame();  // (asked by something else: a motion, an input)
  pump(600);
  CHECK(frames == f0 + 2, "refused on and on: %d frames drawn (2 wanted)", frames - f0);
  CHECK(refused == 4 && taken == 0, "%d refused, %d taken", refused, taken);
  CHECK(text_asked == asked0 + 1, "refused on and on asked %d frames", text_asked - asked0);
  // (the queue taking again, the next frame something else asks for puts both)
  refuse_frames = 0;
  __real_mb_host_request_frame();  // (asked by something else: a motion, an input)
  pump(400);
  CHECK(frames == f0 + 3 && taken == 2, "once taken again: %d frames, %d taken", frames - f0, taken);
  CHECK(text_asked == asked0 + 1, "a frame that took them asked %d", text_asked - asked0 - 1);

  // 3. refused on and on, a frame begun outside the window after each of its (a film's, an offscreen one's: in the same
  // run, mb_text_set_scale with no window named): the window's count its own still, one frame asked
  f0 = frames, asked0 = text_asked;
  taken = refused = 0;
  mb_text_atlas_lost();
  refuse_frames = -1;
  __real_mb_host_request_frame();  // (asked by something else: a motion, an input)
  int last = frames, outside = 0;
  gint64 until = g_get_monotonic_time() + 600 * 1000;
  while (g_get_monotonic_time() < until) {
    while (g_main_context_iteration(NULL, FALSE)) {
      if (frames != last) {
        last = frames;
        mb_text_set_scale(frame_scale);
        outside++;
      }
    }
    g_usleep(2000);
  }
  CHECK(outside >= 2, "%d frames begun outside the window", outside);
  CHECK(frames == f0 + 2, "refused on and on, frames begun outside it between: %d frames drawn (2 wanted)",
        frames - f0);
  CHECK(text_asked == asked0 + 1, "refused on and on, frames begun outside it between, asked %d frames",
        text_asked - asked0);
  refuse_frames = 0;
  __real_mb_host_request_frame();
  pump(400);
  CHECK(taken == 2, "once taken again: %d taken", taken);

  if (g_failed) return 1;
  printf("linux_glyph_heal_test: ok\n");
  return 0;
}
