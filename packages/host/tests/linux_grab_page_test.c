// Unit tests for Linux `linux_views.c` (`grab_page` generation guards, op 23 cancel, zero-size
// fail-open, close suppression) and `linux_player.h` (`case 23` cancel) without requiring an X11/Wayland
// display or libwebkitgtk.
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../native/linux_views.c"

// ---- Minimal host stubs required to link linux_views.c standalone ----
static int req_frame_count = 0;
void mb_host_request_frame(void) { req_frame_count++; }
void mb_app_wake(void) {}
double mb_app_scale(void) { return 1.0; }
double mb_now_ms(void) { return 0.0; }
void *mb_app_under(void) { return NULL; }
void *mb_app_under_of(int wid) {
  (void)wid;
  return NULL;
}
int mb_app_wid(void) { return 0; }
void mb_app_scroll(void *ev) { (void)ev; }
void mb_yuv_draw(const mb_yuv *f, unsigned *tex, int *tw, int *th) {
  (void)f;
  (void)tex;
  (void)tw;
  (void)th;
}
uint8_t *mb_yuv_rgba(const mb_yuv *f) {
  (void)f;
  return NULL;
}
void mb_yuv_lost(void) {}
moonbit_string_t moonbit_make_string_raw(int32_t n) {
  (void)n;
  return NULL;
}
moonbit_bytes_t moonbit_make_bytes(int32_t n, int value) {
  (void)n;
  (void)value;
  return NULL;
}

// ---- Deterministic fake WebKit snapshot hooks ----
typedef struct {
  GAsyncReadyCallback cb;
  gpointer user_data;
  void *web;
} PendingSnap;

static PendingSnap pending[16];
static int pending_n = 0;
static GdkTexture *next_tex = NULL;

static void fake_get_snapshot(void *web, int region, int options, GCancellable *cancellable,
                              GAsyncReadyCallback cb, gpointer user_data) {
  (void)region;
  (void)options;
  (void)cancellable;
  assert(pending_n < 16);
  pending[pending_n].web = web;
  pending[pending_n].cb = cb;
  pending[pending_n].user_data = user_data;
  pending_n++;
}

static GdkTexture *fake_get_snapshot_finish(void *web, GAsyncResult *res, GError **err) {
  (void)web;
  (void)res;
  (void)err;
  GdkTexture *t = next_tex;
  next_tex = NULL;
  return t;
}

static void fake_stop_loading(void *web) { (void)web; }
static void fake_load_html(void *web, const char *html, const char *base) {
  (void)web;
  (void)html;
  (void)base;
}

static GdkTexture *make_1x1_texture(void) {
  static const uint8_t px[4] = {0x33, 0x66, 0x99, 0xFF};
  GBytes *b = g_bytes_new_static(px, sizeof px);
  GdkTexture *t = gdk_memory_texture_new(1, 1, GDK_MEMORY_R8G8B8A8, b, 4);
  g_bytes_unref(b);
  return t;
}

static int drain_grabs(int *last_vid, int *last_state) {
  int count = 0;
  while (!g_queue_is_empty(&grabs)) {
    int id = GPOINTER_TO_INT(g_queue_pop_head(&grabs));
    int st = GPOINTER_TO_INT(g_queue_pop_head(&grabs));
    if (last_vid) *last_vid = id;
    if (last_state) *last_state = st;
    count++;
  }
  return count;
}

static View *make_fake_view(int vid, int kind, GtkWidget *fake_web) {
  View *v = g_new0(View, 1);
  v->vid = vid;
  v->kind = kind;
  v->w = 200;
  v->h = 100;
  v->web = fake_web;
  v->scripts = g_ptr_array_new_with_free_func(g_free);
  v->covers = g_array_new(FALSE, FALSE, sizeof(double));
  v->next = views;
  views = v;
  return v;
}

static void test_page_and_site_grabs(void) {
  wk.webkit_web_view_get_snapshot = fake_get_snapshot;
  wk.webkit_web_view_get_snapshot_finish = fake_get_snapshot_finish;
  wk.webkit_web_view_stop_loading = fake_stop_loading;
  wk.webkit_web_view_load_html = fake_load_html;

  int kinds[2] = {2, 3};
  for (int ki = 0; ki < 2; ki++) {
    GObject *fake_obj = g_object_new(G_TYPE_OBJECT, NULL);
    int vid = 8000 + ki;
    View *v = make_fake_view(vid, kinds[ki], (GtkWidget *)fake_obj);

    // 1. op 21 -> op 23 cancel -> stale completion must NOT overwrite still/still_state or push grabs.
    pending_n = 0;
    req_frame_count = 0;
    drain_grabs(NULL, NULL);
    mb_host_view_control(vid, 21, 0);
    assert(v->still_state == 1);
    assert(pending_n == 1);
    unsigned int gen1 = v->grab_gen;
    mb_host_view_control(vid, 23, 0);
    assert(v->still_state == 0);
    assert(v->grab_gen == gen1 + 1);
    // op 23 when still_state != 1 is a no-op.
    unsigned int gen_cancel = v->grab_gen;
    mb_host_view_control(vid, 23, 0);
    assert(v->still_state == 0 && v->grab_gen == gen_cancel);
    next_tex = make_1x1_texture();
    pending[0].cb((GObject *)pending[0].web, NULL, pending[0].user_data);
    assert(v->still_state == 0);
    assert(v->still == NULL);
    assert(drain_grabs(NULL, NULL) == 0);
    assert(req_frame_count == 0);

    // 2. Cancel + immediate retry: stale callback dropped, second callback commits PNG & notifies.
    pending_n = 0;
    req_frame_count = 0;
    mb_host_view_control(vid, 21, 0);
    mb_host_view_control(vid, 23, 0);
    mb_host_view_control(vid, 21, 0);
    assert(pending_n == 2 && v->still_state == 1);
    next_tex = make_1x1_texture();
    pending[0].cb((GObject *)pending[0].web, NULL, pending[0].user_data);
    assert(v->still_state == 1 && v->still == NULL && drain_grabs(NULL, NULL) == 0);
    next_tex = make_1x1_texture();
    pending[1].cb((GObject *)pending[1].web, NULL, pending[1].user_data);
    assert(v->still_state == 2 && v->still != NULL && g_bytes_get_size(v->still) > 0);
    int gvid = 0, gst = 0;
    assert(drain_grabs(&gvid, &gst) == 1 && gvid == vid && gst == 1);
    assert(req_frame_count == 1);
    // op 23 after completion (still_state == 2) leaves completed grab intact.
    unsigned int gen_done = v->grab_gen;
    mb_host_view_control(vid, 23, 0);
    assert(v->still_state == 2 && v->still != NULL && v->grab_gen == gen_done);

    // 3. Fail-open on zero size bumps grab_gen so an earlier pending snapshot cannot clobber -1.
    pending_n = 0;
    req_frame_count = 0;
    mb_host_view_control(vid, 21, 0);
    assert(pending_n == 1 && v->still_state == 1);
    v->w = 0;
    mb_host_view_control(vid, 21, 0);
    assert(v->still_state == -1 && v->still == NULL);
    assert(drain_grabs(&gvid, &gst) == 1 && gvid == vid && gst == -1);
    assert(req_frame_count == 1);
    next_tex = make_1x1_texture();
    pending[0].cb((GObject *)pending[0].web, NULL, pending[0].user_data);
    assert(v->still_state == -1 && v->still == NULL && drain_grabs(NULL, NULL) == 0);

    // 4. Closing view suppresses any in-flight snapshot completion without use-after-free.
    v->w = 200;
    pending_n = 0;
    req_frame_count = 0;
    mb_host_view_control(vid, 21, 0);
    assert(pending_n == 1 && v->still_state == 1);
    mb_host_view_close(vid);
    assert(find(vid) == NULL);
    next_tex = make_1x1_texture();
    pending[0].cb((GObject *)pending[0].web, NULL, pending[0].user_data);
    assert(drain_grabs(NULL, NULL) == 0 && req_frame_count == 0);
    g_object_unref(fake_obj);
  }
}

static void test_player_cancel_op23(void) {
  Player *p = g_new0(Player, 1);
  p->vid = 9100;
  p->still_state = 1;
  p->next = players;
  players = p;

  mb_host_view_control(p->vid, 23, 0);
  assert(p->still_state == 0);

  // op 23 is a no-op when still_state != 1 (2 or -1).
  p->still_state = 2;
  mb_host_view_control(p->vid, 23, 0);
  assert(p->still_state == 2);
  p->still_state = -1;
  mb_host_view_control(p->vid, 23, 0);
  assert(p->still_state == -1);

  players = p->next;
  g_free(p);
}

int main(void) {
  test_page_and_site_grabs();
  test_player_cancel_op23();
  printf("linux_grab_page_test: ok\n");
  return 0;
}
