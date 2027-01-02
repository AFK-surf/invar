// Portable test of the app thread path, with only the OS calls replaced.
// See scripts/check-ohos-system.sh.
#define _POSIX_C_SOURCE 200809L
#include <assert.h>
#include <pthread.h>
#include "linux.h"

static int frames, notifications, completed;
static const char *asked;
static int argument;
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t ready = PTHREAD_COND_INITIALIZER;
static int written, release_image;
enum { PIXEL_FORMAT_ALPHA_8 = 6 };

static double density = 2;
double mb_app_scale(void) { return density; }
void mb_host_request_frame(void) { frames++; }
int mb_ohos_system_ask(const char *what, const char *arg) {
  asked = what;
  argument = atoi(arg);
  return 1;
}
mb_callbacks mb_cb;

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
  mb_host_set_pinch(NULL);
  clipboard();
  puts("PASS  HarmonyOS system services and clipboard");
}
