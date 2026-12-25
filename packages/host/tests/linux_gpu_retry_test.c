// A frame of one window that ran out of GPU memory, or drew its glass with none, and the window beside it
// (linux_app.c's linux_gpu_errors):
//   - the first time: that window's frame is asked again, its glass solid; the other draws nothing for it;
//   - on and on: that window alone is asked again, once each back-off;
//   - as the solid ground ends: one frame of every window;
//   - the window closed before its retry comes due: nobody's, not the one's given its place either.
// The windows shown and drawn by their frame clocks, as a run's are; the renderer's word of a frame gone wrong made by
// the test (-Wl,--wrap=mb_render_take_gpu_error), the 15 s of solid ground made shorter (-Wl,--wrap=g_timeout_add).
// Linked against the Linux host objects (scripts/check-linux-host.sh), run under X (Xvfb) with Mesa's llvmpipe.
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
extern void mb_host_request_frame(void);
extern void mb_host_present(float *buf, int32_t count, double r, double g, double b);
extern void mb_linux_test_bind_window_slot(int32_t wid, GtkWidget *win);
extern GtkWidget *mb_linux_test_canvas(int32_t wid, double w, double h);
extern int32_t mb_linux_test_owed(int32_t wid);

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

static int frames[2];
static int drawing = -1;  // the window whose frame was built last, till its errors are asked
static void frame(int32_t wid, double w, double h, double scale, double t) {
  (void)w, (void)h, (void)scale, (void)t;
  drawing = wid;
  if (wid >= 0 && wid < 2) frames[wid]++;
  float inst[60] = {0};
  mb_host_present(inst, 1, 1, 1, 1);
}

// ---- what the renderer says of window 1's frames ----

int __real_mb_render_take_gpu_error(void);
static int wrong, wrong_frames;  // its flags (1 out of memory, 2 no glass), in so many of its frames to come
int __wrap_mb_render_take_gpu_error(void) {
  int flags = __real_mb_render_take_gpu_error();
  if (drawing == 1 && wrong_frames > 0) {
    wrong_frames--;
    flags |= wrong;
  }
  drawing = -1;
  return flags;
}

#define SOLID_MS 4000
static gint64 solid_from;
guint __real_g_timeout_add(guint ms, GSourceFunc fn, gpointer data);
guint __wrap_g_timeout_add(guint ms, GSourceFunc fn, gpointer data) {
  if (ms > 15000) {
    solid_from = g_get_monotonic_time();
    ms = SOLID_MS;
  }
  return __real_g_timeout_add(ms, fn, data);
}

static void pump(int ms) {
  gint64 until = g_get_monotonic_time() + (gint64)ms * 1000;
  while (g_get_monotonic_time() < until) {
    while (g_main_context_iteration(NULL, FALSE)) {
    }
    g_usleep(2000);
  }
}

static GtkWidget *open_window(int wid) {
  GtkWidget *win = gtk_window_new();
  gtk_window_set_default_size(GTK_WINDOW(win), 320, 240);
  mb_linux_test_bind_window_slot(wid, win);
  gtk_window_set_child(GTK_WINDOW(win), mb_linux_test_canvas(wid, 320, 240));
  return win;
}

// (every window asked a frame, `n` of the second's going wrong as `flags` says)
static void ask(int flags, int n) {
  frames[0] = frames[1] = 0;
  wrong = flags;
  wrong_frames = n;
  mb_host_request_frame();
}

int main(void) {
  if (!getenv("DISPLAY") && !getenv("WAYLAND_DISPLAY")) {
    fprintf(stderr, "linux_gpu_retry_test: SKIP (no display)\n");
    return 0;
  }
  gtk_init();
  mb_cb.frame = frame;
  GtkWidget *win[2];
  for (int i = 0; i < 2; i++) {
    win[i] = open_window(i);
    gtk_window_present(GTK_WINDOW(win[i]));
    for (int k = 0; k < 300 && !gtk_widget_get_mapped(win[i]); k++) pump(10);
    CHECK(gtk_widget_get_mapped(win[i]), "window %d never shown", i);
  }
  pump(500);
  CHECK(frames[0] >= 1 && frames[1] >= 1, "first frames: %d and %d", frames[0], frames[1]);
  ask(0, 0);
  pump(300);
  CHECK(frames[0] == 1 && frames[1] == 1, "asked, nothing wrong: %d and %d frames", frames[0], frames[1]);

  // 1. the first time: the frame that went wrong and the one after it; the other window its own alone
  ask(1, 1);
  pump(400);
  CHECK(solid_from > 0, "no solid ground begun");
  CHECK(frames[1] == 2, "out of memory once: %d frames of its window (2 wanted)", frames[1]);
  CHECK(frames[0] == 1, "out of memory once: %d frames of the other window (1 wanted)", frames[0]);
  // 2. on and on: a retry each back-off, till one goes right; the other none
  ask(1, 3);
  pump(1500);
  CHECK(wrong_frames == 0 && frames[1] == 4, "out of memory 3 times: %d frames of its window (4 wanted)", frames[1]);
  CHECK(frames[0] == 1, "out of memory 3 times: %d frames of the other window (1 wanted)", frames[0]);
  // (no glass again: solid already, nothing more to draw)
  ask(2, 1);
  pump(400);
  CHECK(frames[0] == 1 && frames[1] == 1, "no glass, already solid: %d and %d frames", frames[0], frames[1]);
  // 3. the solid ground ends: every window's
  CHECK(g_get_monotonic_time() < solid_from + SOLID_MS * 1000, "too slow a machine: the solid ground ended before");
  frames[0] = frames[1] = 0;
  while (g_get_monotonic_time() < solid_from + (SOLID_MS + 400) * 1000) pump(20);
  CHECK(frames[0] == 1 && frames[1] == 1, "the solid ground ended: %d and %d frames (1 and 1 wanted)", frames[0],
        frames[1]);
  // 4. closed before its retry comes due, its place given to another
  ask(1, 1);
  for (int k = 0; k < 100 && wrong_frames; k++) pump(2);
  CHECK(wrong_frames == 0 && frames[0] <= 1, "the frame gone wrong never drawn");
  mb_linux_test_bind_window_slot(1, NULL);
  gtk_window_destroy(GTK_WINDOW(win[1]));
  GtkWidget *next = open_window(1);
  gtk_window_present(GTK_WINDOW(next));
  CHECK((mb_linux_test_owed(1) & 1) == 0, "a window just opened is owed a frame");
  pump(20);
  int f0 = frames[0];
  pump(500);
  CHECK(frames[0] <= 1 && frames[0] - f0 <= 1, "closed before its retry: %d frames of the other window", frames[0]);

  if (g_failed) return 1;
  printf("linux_gpu_retry_test: ok\n");
  return 0;
}
