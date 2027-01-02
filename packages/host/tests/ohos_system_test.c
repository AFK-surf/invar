// Portable test of the app thread path, with only the OS calls replaced.
// See scripts/check-ohos-system.sh.
#define _POSIX_C_SOURCE 200809L
#include <assert.h>
#include <pthread.h>
#include "linux.h"

static int frames, steps, cancels, phase, claimed = 1;
static double at_x, at_y, delta, density = 2;
static const char *asked;
static int argument;
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t ready = PTHREAD_COND_INITIALIZER;
static int written, release_image, held, notifications, completed;
enum { PIXEL_FORMAT_ALPHA_8 = 6 };

int32_t mb_host_mods_held(void) { return held; }

double mb_app_scale(void) { return density; }
void mb_host_request_frame(void) { frames++; }
int mb_ohos_system_ask(const char *what, const char *arg) {
  asked = what;
  argument = atoi(arg);
  return 1;
}
static void pointer(int win, int kind, double x, double y, int id) {
  assert(win == 0 && kind == 13 && id == 7 && x == 1 && y == 2);
  cancels++;
}
mb_callbacks mb_cb = {.pointer = pointer};
static int on_pinch(int win, int p, double x, double y, double mag, int mods) {
  assert(!win && mods == held);
  steps++;
  phase = p;
  at_x = x;
  at_y = y;
  delta = mag;
  return claimed;
}

static int mb_host_clipboard_image_result(moonbit_bytes_t bytes) {
  pthread_mutex_lock(&lock);
  while (!release_image) pthread_cond_wait(&ready, &lock);
  pthread_mutex_unlock(&lock);
  assert(Moonbit_array_length(bytes) == 4 && bytes[0] == 137);
  return 1;
}
static int mb_host_clipboard_set_html_result(moonbit_string_t text, moonbit_string_t html) {
  assert(text[0] == 'x' && html[0] == '<');
  return 0;
}
static void outside(int kind, int id, int ready_flag) {
  assert(kind == 9 && ready_flag == 1);
  notifications++;
  completed = id;
}
static void mb_ohos_clip_read(int id) { outside(MB_OUTSIDE_CLIP, id, 1); }
static void mb_ohos_clip_written(int request, int ok) {
  pthread_mutex_lock(&lock);
  assert(request == 10 + written && ok == (written == 0));
  written++;
  pthread_cond_signal(&ready);
  pthread_mutex_unlock(&lock);
}
static void read_clip(int id) { assert(id > 0); }
#include "ohos_system.c"

static void gestures(void) {
  mb_host_set_pinch(on_pinch);
  held = 5;
  assert(!mb_ohos_pinch(10, 7, 1, 2, 0));
  assert(mb_ohos_pinch(10, 42, 5, 2, 0));
  assert(phase == 1 && at_x == 3 && at_y == 2 && !delta && cancels == 1);
  assert(mb_ohos_pinch(14, 7, -2, 3, 0));
  assert(mb_ohos_pinch(11, 42, 7, 4, 1));
  assert(steps == 1);
  assert(mb_ohos_pinch(11, 7, -1, 4, 0));
  assert(steps == 2 && phase == 2 && at_x == 3 && at_y == 4 && delta == 1);
  assert(mb_ohos_pinch(11, 42, 3, 4, 0) && delta == -0.5);
  assert(mb_ohos_pinch(12, 42, 3, 4, 0) && phase == 3);
  assert(mb_ohos_pinch(12, 7, -1, 4, 0) && steps == 4);
  assert(!mb_ohos_pinch(10, 7, 1, 2, 0));
  assert(mb_ohos_pinch(10, 6, 1, 2, 0));
  assert(mb_ohos_pinch(11, 6, 5, 6, 0) && delta == 0);
  assert(mb_ohos_pinch(13, 6, 5, 6, 0) && phase == 4);
  // Only one contact was cancelled. Its partner stays consumed until up.
  assert(pinch.count == 1 && pinch.claimed && pinch.crowded && !pinch.active);
  assert(mb_ohos_pinch(11, 7, 2, 3, 0));
  assert(mb_ohos_pinch(12, 7, 2, 3, 0) && !pinch.count && !pinch.claimed);
  assert(!mb_ohos_pinch(10, 7, 1, 2, 0));
  assert(mb_ohos_pinch(10, 6, 5, 6, 0));
  assert(mb_ohos_pinch(10, 8, 1, 3, 0) && phase == 4);
  mb_ohos_pinch_surface_gone();
  held = 0;
  claimed = 0;
  int before = steps;
  assert(!mb_ohos_pinch(10, 7, 1, 2, 0));
  assert(!mb_ohos_pinch(10, 6, 5, 6, 0) && !pinch.active);
  assert(!mb_ohos_pinch(11, 7, 2, 2, 0));
  assert(!mb_ohos_pinch(12, 6, 5, 6, 0));
  assert(!mb_ohos_pinch(12, 7, 2, 2, 0) && cancels == 3);
  assert(steps == before + 1 && phase == 1);
  claimed = 1;
}

static void consecutive_gestures(void) {
  int before = cancels;
  assert(!mb_ohos_pinch(10, 7, 1, 2, 0));
  assert(mb_ohos_pinch(10, 8, 5, 2, 0) && phase == 1);
  assert(mb_ohos_pinch(12, 7, 1, 2, 0) && phase == 3);
  assert(mb_ohos_pinch(10, 9, 7, 2, 0) && phase == 1 && at_x == 6);
  assert(!pinch.crowded && cancels == before + 1);
  held = 2;
  assert(mb_ohos_pinch(11, 9, 9, 2, 0) && phase == 2 && delta == 1);
  assert(mb_ohos_pinch(12, 9, 9, 2, 0) && phase == 3);
  assert(mb_ohos_pinch(12, 8, 5, 2, 0) && !pinch.count);
  held = 0;

  // Both blur and inactive may arrive before either finger lifts.
  assert(!mb_ohos_pinch(10, 7, 1, 2, 0));
  assert(mb_ohos_pinch(10, 8, 5, 2, 0));
  before = steps;
  mb_ohos_pinch_cancel();
  mb_ohos_pinch_cancel();
  assert(phase == 4 && steps == before + 1 && pinch.count == 2 && pinch.claimed);
  assert(mb_ohos_pinch(12, 8, 5, 2, 0));
  assert(mb_ohos_pinch(10, 9, 5, 2, 0) && steps == before + 1);
  assert(mb_ohos_pinch(13, 7, 1, 2, 0));
  assert(mb_ohos_pinch(12, 9, 5, 2, 0) && !pinch.claimed);
  before = cancels;
  assert(!mb_ohos_pinch(10, 7, 1, 2, 0));
  mb_ohos_pinch_surface_gone();
  mb_ohos_pinch_surface_gone();
  assert(cancels == before + 1 && !pinch.count);
  assert(!mb_ohos_pinch(10, 7, 1, 2, 0));
  assert(mb_ohos_pinch(10, 8, 5, 2, 0));
  mb_ohos_pinch_surface_gone();
  assert(cancels == before + 2 && phase == 4 && !pinch.count);
}

static void clipboard(void) {
  assert(clip_placeholder(1, 1, PIXEL_FORMAT_ALPHA_8));
  assert(!clip_placeholder(1, 1, 3));  // RGBA_8888
  assert(!clip_placeholder(1, 2, PIXEL_FORMAT_ALPHA_8));
  int a = mb_host_clip_read(), b = mb_host_clip_read();
  assert(a && b && a != b);
  assert(!mb_host_clip_state(a));
  clip_ready(b, -1, NULL, NULL, NULL);
  assert(mb_host_clip_state(b) == -1 && !mb_host_clip_state(a));
  assert(notifications == 1 && completed == b);
  clip_ready(b, 0, NULL, NULL, NULL);
  mb_host_clip_end(b);
  clip_ready(b, 1, NULL, NULL, moonbit_make_bytes(4, 1));
  assert(frames == 1 && notifications == 1);
  clip_ready(a, 1, pion_mb_str_from_utf8("x", 1), pion_mb_str_from_utf8("<b>x</b>", 8), moonbit_make_bytes(4, 137));
  assert(mb_host_clip_state(a) == 1 && mb_host_clip_picture(a) == 1 && frames == 2);
  assert(notifications == 2 && completed == a);
  moonbit_string_t text = mb_host_clip_text(a), html = mb_host_clip_html(a);
  moonbit_bytes_t bytes = mb_host_clip_png(a);
  mb_host_clip_end(a);
  mb_host_clip_end(a);
  assert(text[0] == 'x' && html[0] == '<' && bytes[0] == 137 && mb_host_clip_state(a) == -1);
  assert(mb_host_clipboard_image_result_async(bytes, 10) == 2);
  assert(mb_host_clipboard_set_html_result_async(text, html, 11) == 2);
  moonbit_decref(text);
  moonbit_decref(html);
  moonbit_decref(bytes);
  pthread_mutex_lock(&lock);
  release_image = 1;
  pthread_cond_signal(&ready);
  while (written != 2) pthread_cond_wait(&ready, &lock);
  pthread_mutex_unlock(&lock);
  a = mb_host_clip_read();
  clip_ready(a, 1, NULL, NULL, NULL);
  assert(mb_host_clip_picture(a) == 3);
  mb_host_clip_end(a);
  assert(!reads && notifications == 3 && completed == a);
  a = mb_host_clip_read();
  mb_host_clip_end(a);
  clip_ready(a, 0, NULL, NULL, NULL);
  assert(notifications == 3 && frames == 3);
  assert(!mb_host_clipboard_image_result_async(NULL, 12));
}

int main(void) {
  assert(!mb_host_ime_inset());
  keyboard_px = 301;
  assert(mb_host_ime_inset() == 150.5);
  density = 1;
  assert(mb_host_ime_inset() == 301);
  keyboard_px = -1;
  assert(!mb_host_ime_inset());
  screen_reader = 1;
  assert(mb_host_screen_reader_on());
  mb_host_set_system_bars_hidden(1);
  assert(!strcmp(asked, "systemBars") && argument == 1);
  mb_host_set_system_bars_hidden(0);
  assert(!argument);
  const char *switches[] = {"INVAR_SCRIPT", "INVAR_DRIVE", "INVAR_DRIVE_B64"};
  for (int i = 0; i < 3; i++) assert(!unsetenv(switches[i]));
  assert(!mb_host_permission_request(0, NULL) && !mb_host_permission_open_settings(4));
  permissions[0] = 2;
  permissions[1] = 4;
  assert(mb_host_permission_request(0, NULL) && !strcmp(asked, "permission") && !argument);
  assert(mb_host_permission_open_settings(0) && !strcmp(asked, "permissionSettings"));
  asked = NULL;
  assert(mb_host_permission_status(1, NULL) == 4 && mb_host_permission_request(1, NULL) && !asked);
  for (int i = 0; i < 3; i++) {
    assert(!setenv(switches[i], "1", 1));
    assert(!mb_host_permission_status(0, NULL) && !mb_host_permission_status(1, NULL));
    assert(!mb_host_permission_request(0, NULL) && !mb_host_permission_request(1, NULL));
    assert(!mb_host_permission_open_settings(0) && !asked);
    assert(!unsetenv(switches[i]));
  }
  assert(!mb_host_permission_status(-1, NULL) && !mb_host_permission_status(2, NULL));
  gestures();
  consecutive_gestures();
  clipboard();
  puts("PASS  HarmonyOS system services, gestures and clipboard");
}
