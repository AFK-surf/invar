// Unit tests for Linux `linux_views.c` (`grab_page` generation guards, op 23 cancel, zero-size
// fail-open, close suppression) and `linux_player.h` (`case 23` cancel) without requiring an X11/Wayland
// display or libwebkitgtk; where both are there, a live probe of an unbridged site's network in a real WebKitGTK 6.0
// first (linux_unbridged_live_probe.h).
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <gtk/gtk.h>

static int fake_ev_active = 0;
static GdkEventType fake_ev_type = GDK_KEY_PRESS;
static guint fake_ev_keyval = GDK_KEY_b;
static guint fake_ev_keycode = 56;
static GdkModifierType fake_ev_state = GDK_CONTROL_MASK;

static GdkEventType test_gdk_event_get_event_type(GdkEvent *ev) {
  return fake_ev_active ? fake_ev_type : gdk_event_get_event_type(ev);
}
static guint test_gdk_key_event_get_keyval(GdkEvent *ev) {
  return fake_ev_active ? fake_ev_keyval : gdk_key_event_get_keyval(ev);
}
static guint test_gdk_key_event_get_keycode(GdkEvent *ev) {
  return fake_ev_active ? fake_ev_keycode : gdk_key_event_get_keycode(ev);
}
static GdkModifierType test_gdk_event_get_modifier_state(GdkEvent *ev) {
  return fake_ev_active ? fake_ev_state : gdk_event_get_modifier_state(ev);
}
static guint32 fake_ev_time = 100;
static guint32 test_gdk_event_get_time(GdkEvent *ev) {
  return fake_ev_active ? fake_ev_time : gdk_event_get_time(ev);
}

#define gdk_event_get_event_type test_gdk_event_get_event_type
#define gdk_key_event_get_keyval test_gdk_key_event_get_keyval
#define gdk_key_event_get_keycode test_gdk_key_event_get_keycode
#define gdk_event_get_modifier_state test_gdk_event_get_modifier_state
#define gdk_event_get_time test_gdk_event_get_time

#include "../native/linux_views.c"

#undef gdk_event_get_event_type
#undef gdk_key_event_get_keyval
#undef gdk_key_event_get_keycode
#undef gdk_event_get_modifier_state
#undef gdk_event_get_time

// ---- Minimal host stubs required to link linux_views.c standalone ----
static int req_frame_count = 0;
void mb_host_request_frame(void) { req_frame_count++; }
void mb_app_outside_frame(void) { mb_host_request_frame(); }
void mb_app_wake(void) {}
static GPtrArray *posted_system = NULL;
void mb_post(const char *channel, const char *json, size_t len, const uint8_t *bytes, size_t blen) {
  (void)bytes;
  (void)blen;
  if (channel && !strcmp(channel, "system") && json) {
    if (!posted_system) posted_system = g_ptr_array_new_with_free_func(g_free);
    g_ptr_array_add(posted_system, g_strndup(json, len));
  }
}
double mb_app_scale(void) { return 1.0; }
double mb_now_ms(void) { return 0.0; }
// (the live probe's window's GtkFixed while it runs, linux_unbridged_live_probe.h; none in the deterministic tests)
static GtkWidget *live_under;
void *mb_app_under(void) { return live_under; }
void *mb_app_under_of(int wid) {
  (void)wid;
  return live_under;
}
int mb_app_wid(void) { return 0; }
static int fake_first_frame_done = 1;
int mb_app_first_frame_done(void) { return fake_first_frame_done; }
void mb_app_scroll(void *ev) { (void)ev; }
static int close_vid_in_page_key = 0;
static int page_key_calls = 0;
int32_t mb_host_page_key(int32_t wid, uint32_t keyval, uint32_t keycode, uint32_t state) {
  (void)wid;
  (void)keyval;
  (void)keycode;
  (void)state;
  page_key_calls++;
  if (close_vid_in_page_key) {
    int id = close_vid_in_page_key;
    close_vid_in_page_key = 0;
    mb_host_view_close(id);
  }
  return 0;
}
int32_t mb_host_page_key_up(int32_t wid, uint32_t keycode, uint32_t state) {
  (void)wid;
  (void)keycode;
  (void)state;
  if (close_vid_in_page_key) {
    int id = close_vid_in_page_key;
    close_vid_in_page_key = 0;
    mb_host_view_close(id);
  }
  return 0;
}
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
  if (n < 0) n = 0;
  uint32_t *raw = g_malloc0(8 + ((size_t)n + 1) * sizeof(uint16_t));
  raw[0] = (uint32_t)n;
  raw[1] = 1;
  return (moonbit_string_t)(raw + 2);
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

static GQuark fake_network_quark(void) { return g_quark_from_static_string("fake-network"); }
static GQuark fake_policy_quark(void) { return g_quark_from_static_string("fake-policy"); }
static const char *fake_uri = "https://example.com/";
static gboolean fake_loading;
static const char *fake_get_uri(void *web) {
  (void)web;
  return fake_uri;
}
static gboolean fake_is_loading(void *web) { (void)web; return fake_loading; }
static void fake_load_begins(void *web, const char *uri) { (void)web, fake_uri = g_intern_string(uri), fake_loading = TRUE; }
static void fake_web_noop(void *web) { (void)web; }
static const char *fake_get_title(void *web) { (void)web; return ""; }
static gboolean fake_no(void *web) { (void)web; return FALSE; }

static moonbit_string_t make_u16_str(const char *s, void **raw_out);

// Browser `vid` told at `want` (its state's `path`).
static void assert_address(int32_t vid, const char *want) {
  moonbit_string_t st = mb_host_view_site_state(vid);
  char *json = g_utf16_to_utf8((const gunichar2 *)st, Moonbit_array_length(st), NULL, NULL, NULL);
  char *path = g_strdup_printf("{\"path\":\"%s\",", want);
  if (!json || !g_str_has_prefix(json, path)) fprintf(stderr, "wanted %s, told %s\n", path, json), abort();
  g_free(path);
  g_free(json);
  g_free((uint32_t *)st - 2);
}

// A browser's (kind 5) rule for where its page may go, the app's addresses (http(s) only), and no script of the app's
// run in its page.
static void test_browser(void) {
  assert(browser_rule("https://example.com/x") == 'g');
  assert(browser_rule("HTTP://example.com") == 'g');
  assert(browser_rule("about:blank") == 'g');
  assert(browser_rule("about:config") == 's');
  assert(browser_rule("file:///etc/passwd") == 'f');
  assert(browser_rule("FILE:///etc/passwd") == 'f');
  assert(browser_rule("javascript:alert(1)") == 's');
  assert(browser_rule("data:text/html,x") == 's');
  assert(browser_rule("blob:https://example.com/1") == 's');
  assert(browser_rule("https:///nohost") == 's');
  assert(browser_rule("https:example.com") == 's');
  assert(browser_rule("https://exa mple.com") == 's');
  assert(browser_rule("https://example.com\\@evil.com") == 's');
  assert(browser_rule("mailto:a@example.com") == 'l');
  assert(browser_rule("intent://scan/#Intent;end") == 'l');
  assert(browser_rule("") == 's' && browser_rule(NULL) == 's' && browser_rule(":x") == 's');
  assert(browser_addr_ok("https://example.com/"));
  assert(!browser_addr_ok("about:blank") && !browser_addr_ok("file:///x") && !browser_addr_ok("javascript:1"));
  // a host, not empty; an IPv6 one in brackets; a port all digits; no user in the app's own addresses
  assert(browser_rule("https://:443/") == 's' && browser_rule("https://:443") == 's' && browser_rule("https://[]/") == 's');
  assert(browser_rule("https://[::1/") == 's' && browser_rule("https://a]b/") == 's' && browser_rule("https://a.com:8x/") == 's');
  assert(browser_rule("https://[::1]:8080/") == 'g' && browser_rule("https://example.com:/") == 'g');
  assert(browser_rule("https://::443/") == 's' && browser_rule("https://a:b:443/") == 's');
  assert(!browser_addr_ok("https://::443/") && browser_addr_ok("https://example.com:/"));
  assert(browser_rule("about:srcdoc") == 'g');
  assert(browser_rule("https://u:p@example.com/") == 'g' && !browser_addr_ok("https://u:p@example.com/"));
  assert(!browser_addr_ok("https://@example.com/") && !browser_addr_ok("https://:443/"));
  assert(browser_addr_ok("https://[::1]:8080/") && browser_addr_ok("http://127.0.0.1:8443/x?y#z"));

  GObject *fake_obj = g_object_new(G_TYPE_OBJECT, NULL);
  View *v = make_fake_view(8500, 5, (GtkWidget *)fake_obj);
  // a script for its page refused (never queued, never run)
  mb_host_view_tell(8500, 1, NULL);
  assert(v->scripts->len == 0);
  // a load that failed is said by its error, the view ready for the next
  double out[10];
  assert(mb_host_view_info(8500, out) == 0);
  wk.webkit_web_view_is_loading = fake_is_loading;
  set_error(v, "the site could not be reached", NULL);
  assert(mb_host_view_info(8500, out) == 1 && v->error && !strcmp(v->error, "the site could not be reached"));
  set_error(v, NULL, NULL);
  assert(v->error == NULL && v->error_url == NULL);
  // a load that failed: no error page of WebKit's (TRUE), its error kept as another load starts, gone once a page loads
  wk.webkit_network_error_quark = fake_network_quark;
  wk.webkit_policy_error_quark = fake_policy_quark;
  wk.webkit_web_view_get_uri = fake_get_uri;
  GError *refused = g_error_new_literal(g_quark_from_static_string("test-net"), 7, "Connection refused");
  assert(on_load_failed(NULL, 0, "https://example.com/?token=x", refused, GINT_TO_POINTER(8500)) == TRUE);
  assert(v->error && !strcmp(v->error, "Connection refused") && !v->loading);
  assert(!strcmp(v->error_url, "https://example.com/?token=x"));
  on_load(NULL, WK_LOAD_STARTED, GINT_TO_POINTER(8500));
  assert(v->error && !strcmp(v->error, "Connection refused"));
  on_load(NULL, WK_LOAD_FINISHED, GINT_TO_POINTER(8500));
  assert(v->error == NULL);
  // its kind told with it, in the one state: a load that failed, a page's process that ended, none once cleared
  wk.webkit_web_view_get_title = fake_get_title;
  wk.webkit_web_view_can_go_back = wk.webkit_web_view_can_go_forward = fake_no;
  // (and its address: the one that failed, the page's own as its process ends, none without an error)
  struct { int gone; const char *kind, *url; } told[] = {{0, "load_failed", "https://example.com/down"},
                                                         {1, "renderer_exited", "https://example.com/"},
                                                         {-1, "none", ""}};
  for (int i = 0; i < 3; i++) {
    if (told[i].gone == 0) on_load_failed(NULL, 0, told[i].url, refused, GINT_TO_POINTER(8500));
    else if (told[i].gone == 1) on_web_gone(NULL, 0, GINT_TO_POINTER(8500));
    else set_error(v, NULL, NULL);
    char want[160];
    snprintf(want, sizeof want, "\"error_kind\":\"%s\",\"error_url\":\"%s\",", told[i].kind, told[i].url);
    moonbit_string_t st = mb_host_view_site_state(8500);
    char *json = g_utf16_to_utf8((const gunichar2 *)st, Moonbit_array_length(st), NULL, NULL, NULL);
    assert(json && strstr(json, want));
    g_free(json);
    g_free((uint32_t *)st - 2);
  }
  g_error_free(refused);
  // the app asking it to go again: what failed is past
  set_error(v, "x", NULL);
  wk.webkit_web_view_reload = fake_web_noop;
  mb_host_view_control(8500, 7, 0);
  assert(v->error == NULL);
  // the address told is the document's on screen, whatever WebKit's own word is while a load is under way: none before
  // the first commit; not one asked for, started, redirected or refused; from the commit on, its own changes too
  g_clear_pointer(&v->committed, g_free);
  v->owns_address = v->load_asked = 0;
  wk.webkit_web_view_load_uri = fake_load_begins;
  void *raw = NULL;
  fake_loading = TRUE, fake_uri = "https://example.com/one";
  assert_address(8500, "");
  on_load(NULL, WK_LOAD_STARTED, GINT_TO_POINTER(8500));
  assert_address(8500, "");
  on_load(NULL, WK_LOAD_COMMITTED, GINT_TO_POINTER(8500));
  assert_address(8500, "https://example.com/one");
  fake_uri = "https://example.com/pushed";
  assert_address(8500, "https://example.com/pushed");
  // (asked for while that still loads: its last address kept, the new one's not told before it commits)
  fake_uri = "https://example.com/pushed-2";
  mb_host_view_site_load(8500, make_u16_str("https://example.com/two", &raw));
  g_free(raw);
  assert(!strcmp(fake_uri, "https://example.com/two"));
  assert_address(8500, "https://example.com/pushed-2");
  on_load(NULL, WK_LOAD_STARTED, GINT_TO_POINTER(8500));
  fake_uri = "https://example.com/two-redirected";
  assert_address(8500, "https://example.com/pushed-2");
  // (it failed: WebKit's word the old document's again)
  fake_loading = FALSE, fake_uri = "https://example.com/pushed-2";
  assert_address(8500, "https://example.com/pushed-2");
  // (its process gone, WebKit saying none: still where it was)
  fake_uri = "";
  on_web_gone(NULL, 0, GINT_TO_POINTER(8500));
  assert_address(8500, "https://example.com/pushed-2");
  assert(!strcmp(v->error_url, "https://example.com/pushed-2"));
  set_error(v, NULL, NULL);
  g_free(v->committed);
  views = v->next;
  g_ptr_array_unref(v->scripts);
  g_array_unref(v->covers);
  g_free(v);
  g_object_unref(fake_obj);
}

// ---- Deterministic Linux async cookie unit tests (GLib main context + mock Soup/WebKit) ----
typedef struct {
  char *name;
  char *value;
  char *domain;
  char *path;
  gboolean secure;
  gboolean http_only;
  GDateTime *expires;
  MbSoupSameSitePolicy same_site;
} FakeSoupCookie;

static FakeSoupCookie *fake_soup_new(const char *name, const char *val, const char *dom, const char *path, int max_age) {
  (void)max_age;
  FakeSoupCookie *c = g_new0(FakeSoupCookie, 1);
  c->name = g_strdup(name ? name : "");
  c->value = g_strdup(val ? val : "");
  c->domain = g_strdup(dom ? dom : "");
  c->path = g_strdup((path && *path) ? path : "/");
  c->same_site = MB_SOUP_SAME_SITE_LAX;
  return c;
}
static void fake_soup_free(SoupCookie *sc) {
  FakeSoupCookie *c = (FakeSoupCookie *)sc;
  if (!c) return;
  g_free(c->name);
  g_free(c->value);
  g_free(c->domain);
  g_free(c->path);
  if (c->expires) g_date_time_unref(c->expires);
  g_free(c);
}
static FakeSoupCookie *fake_soup_clone(const FakeSoupCookie *src) {
  FakeSoupCookie *c = fake_soup_new(src->name, src->value, src->domain, src->path, -1);
  c->secure = src->secure;
  c->http_only = src->http_only;
  if (src->expires) c->expires = g_date_time_ref(src->expires);
  c->same_site = src->same_site;
  return c;
}
static SoupCookie *fake_soup_cookie_new(const char *n, const char *v, const char *d, const char *p, int m) {
  return (SoupCookie *)fake_soup_new(n, v, d, p, m);
}
static void fake_soup_set_secure(SoupCookie *sc, gboolean v) { ((FakeSoupCookie *)sc)->secure = v; }
static void fake_soup_set_http_only(SoupCookie *sc, gboolean v) { ((FakeSoupCookie *)sc)->http_only = v; }
static void fake_soup_set_expires(SoupCookie *sc, GDateTime *dt) {
  FakeSoupCookie *c = (FakeSoupCookie *)sc;
  if (c->expires) g_date_time_unref(c->expires);
  c->expires = dt ? g_date_time_ref(dt) : NULL;
}
static void fake_soup_set_same_site(SoupCookie *sc, MbSoupSameSitePolicy p) { ((FakeSoupCookie *)sc)->same_site = p; }
static const char *fake_soup_get_name(SoupCookie *sc) { return ((FakeSoupCookie *)sc)->name; }
static const char *fake_soup_get_domain(SoupCookie *sc) { return ((FakeSoupCookie *)sc)->domain; }
static const char *fake_soup_get_path(SoupCookie *sc) { return ((FakeSoupCookie *)sc)->path; }
static gboolean fake_soup_get_secure(SoupCookie *sc) { return ((FakeSoupCookie *)sc)->secure; }
static gboolean fake_soup_get_http_only(SoupCookie *sc) { return ((FakeSoupCookie *)sc)->http_only; }
static GDateTime *fake_soup_get_expires(SoupCookie *sc) { return ((FakeSoupCookie *)sc)->expires; }
static MbSoupSameSitePolicy fake_soup_get_same_site(SoupCookie *sc) { return ((FakeSoupCookie *)sc)->same_site; }

static MbSoupApi fake_soup_api = {
    .soup_cookie_new = fake_soup_cookie_new,
    .soup_cookie_free = fake_soup_free,
    .soup_cookie_set_secure = fake_soup_set_secure,
    .soup_cookie_set_http_only = fake_soup_set_http_only,
    .soup_cookie_set_expires = fake_soup_set_expires,
    .soup_cookie_set_same_site_policy = fake_soup_set_same_site,
    .soup_cookie_get_name = fake_soup_get_name,
    .soup_cookie_get_domain = fake_soup_get_domain,
    .soup_cookie_get_path = fake_soup_get_path,
    .soup_cookie_get_secure = fake_soup_get_secure,
    .soup_cookie_get_http_only = fake_soup_get_http_only,
    .soup_cookie_get_expires = fake_soup_get_expires,
    .soup_cookie_get_same_site_policy = fake_soup_get_same_site,
};

typedef struct {
  GObject *cm;
  GPtrArray *jar;  // FakeSoupCookie*
} FakeCookieStore;

static GHashTable *fake_stores = NULL;  // GObject* session -> FakeCookieStore*
static int fake_fail_add_for_name = 0;

typedef struct {
  GAsyncReadyCallback cb;
  gpointer user_data;
  void *cm;
  FakeSoupCookie *pending_add;
  int fail_add;
} FakeCookieAsyncCall;

static GPtrArray *fake_cookie_calls = NULL;

static void *fake_wk_session_new(const char *data, const char *cache) {
  (void)data;
  (void)cache;
  GObject *s = g_object_new(G_TYPE_OBJECT, NULL);
  FakeCookieStore *st = g_new0(FakeCookieStore, 1);
  st->cm = g_object_new(G_TYPE_OBJECT, NULL);
  st->jar = g_ptr_array_new_with_free_func((GDestroyNotify)fake_soup_free);
  if (!fake_stores) fake_stores = g_hash_table_new(g_direct_hash, g_direct_equal);
  g_hash_table_insert(fake_stores, s, st);
  return s;
}
static void *fake_wk_session_ephemeral(void) { return fake_wk_session_new(NULL, NULL); }
static void *fake_wk_cookie_manager(void *sess) {
  FakeCookieStore *st = fake_stores ? g_hash_table_lookup(fake_stores, sess) : NULL;
  return st ? st->cm : NULL;
}
static void fake_wk_cookie_persist(void *cm, const char *path, int kind) {
  (void)cm;
  (void)path;
  (void)kind;
}
static void fake_wk_credentials_kept(void *sess, gboolean kept) {
  (void)sess;
  (void)kept;
}
static void *fake_wk_session_data(void *sess) {
  (void)sess;
  return NULL;
}
static FakeCookieStore *fake_store_by_cm(void *cm) {
  if (!fake_stores) return NULL;
  GHashTableIter it;
  gpointer k, v;
  g_hash_table_iter_init(&it, fake_stores);
  while (g_hash_table_iter_next(&it, &k, &v)) {
    FakeCookieStore *st = v;
    if (st->cm == cm) return st;
  }
  return NULL;
}
static gboolean fake_cookie_call_idle(gpointer data) {
  FakeCookieAsyncCall *call = data;
  if (call->pending_add && !call->fail_add) {
    FakeCookieStore *st = fake_store_by_cm(call->cm);
    if (st) {
      char *nk = linux_cookie_slot_key(call->pending_add->domain, call->pending_add->path, call->pending_add->name);
      for (guint i = 0; i < st->jar->len; i++) {
        FakeSoupCookie *ex = g_ptr_array_index(st->jar, i);
        char *ek = linux_cookie_slot_key(ex->domain, ex->path, ex->name);
        if (!strcmp(ek, nk)) {
          g_free(ek);
          g_ptr_array_remove_index(st->jar, i);
          break;
        }
        g_free(ek);
      }
      g_free(nk);
      g_ptr_array_add(st->jar, call->pending_add);
      call->pending_add = NULL;
    }
  }
  call->cb(NULL, (GAsyncResult *)call, call->user_data);
  if (call->pending_add) fake_soup_free((SoupCookie *)call->pending_add);
  g_free(call);
  return G_SOURCE_REMOVE;
}
static void fake_wk_cookie_get_all(void *cm, GCancellable *c, GAsyncReadyCallback cb, gpointer ud) {
  (void)c;
  FakeCookieAsyncCall *call = g_new0(FakeCookieAsyncCall, 1);
  call->cm = cm;
  call->cb = cb;
  call->user_data = ud;
  g_idle_add(fake_cookie_call_idle, call);
}
static GList *fake_wk_cookie_get_all_finish(void *cm, GAsyncResult *res, GError **err) {
  (void)res;
  if (err) *err = NULL;
  FakeCookieStore *st = fake_store_by_cm(cm);
  GList *out = NULL;
  if (st) {
    for (guint i = 0; i < st->jar->len; i++) {
      out = g_list_append(out, fake_soup_clone(g_ptr_array_index(st->jar, i)));
    }
  }
  return out;
}
static void fake_wk_cookie_add(void *cm, void *ck, GCancellable *c, GAsyncReadyCallback cb, gpointer ud) {
  (void)c;
  FakeCookieAsyncCall *call = g_new0(FakeCookieAsyncCall, 1);
  call->cm = cm;
  call->cb = cb;
  call->user_data = ud;
  FakeSoupCookie *fc = (FakeSoupCookie *)ck;
  call->fail_add = (fake_fail_add_for_name && !strcmp(fc->name, "fail_native"));
  call->pending_add = fake_soup_clone(fc);
  g_idle_add(fake_cookie_call_idle, call);
}
static gboolean fake_wk_cookie_add_finish(void *cm, GAsyncResult *res, GError **err) {
  (void)cm;
  FakeCookieAsyncCall *call = (FakeCookieAsyncCall *)res;
  if (call->fail_add) {
    if (err) *err = g_error_new_literal(g_quark_from_static_string("fake-wk"), 1, "native add failed");
    return FALSE;
  }
  return TRUE;
}
// (one named "stuck" is refused, as the store may)
static void fake_wk_cookie_delete(void *cm, void *ck, GCancellable *c, GAsyncReadyCallback cb, gpointer ud) {
  (void)c;
  FakeSoupCookie *fc = ck;
  FakeCookieStore *st = fake_store_by_cm(cm);
  for (guint i = 0; st && i < st->jar->len; i++) {
    FakeSoupCookie *ex = g_ptr_array_index(st->jar, i);
    if (strcmp(ex->name, fc->name) || strcmp(ex->domain, fc->domain) || strcmp(ex->path, fc->path)) continue;
    if (strcmp(ex->name, "stuck")) g_ptr_array_remove_index(st->jar, i);
    break;
  }
  fake_wk_cookie_get_all(cm, NULL, cb, ud);
}
static gboolean fake_wk_cookie_delete_finish(void *cm, GAsyncResult *res, GError **err) {
  (void)cm;
  (void)res;
  *err = NULL;
  return TRUE;
}
static void pump_glib_main(void) {
  for (int i = 0; i < 64; i++) {
    if (!g_main_context_iteration(NULL, FALSE)) break;
  }
}
static moonbit_string_t make_u16_str(const char *s, void **raw_out) {
  size_t n = strlen(s);
  uint32_t *buf = g_malloc0(8 + (n + 1) * sizeof(uint16_t));
  buf[0] = (uint32_t)n;
  buf[1] = 1;
  uint16_t *u = (uint16_t *)(buf + 2);
  for (size_t i = 0; i < n; i++) u[i] = (uint16_t)(unsigned char)s[i];
  *raw_out = buf;
  return u;
}

static void test_linux_async_cookies(void) {
  char tmp_root[] = "/tmp/invar-linux-cookie-test-XXXXXX";
  assert(g_mkdtemp(tmp_root) != NULL);
  g_setenv("XDG_DATA_HOME", tmp_root, TRUE);
  g_setenv("XDG_CACHE_HOME", tmp_root, TRUE);
  g_setenv("INVAR_APP_ID", "invar.cookie.test", TRUE);

  wk_state = 1;
  sandbox_off = 0;
  wk.webkit_network_session_new_ephemeral = fake_wk_session_ephemeral;
  wk_session_new = fake_wk_session_new;
  wk_cookie_manager = fake_wk_cookie_manager;
  wk_cookie_persist = fake_wk_cookie_persist;
  wk_credentials_kept = fake_wk_credentials_kept;
  wk_session_data = fake_wk_session_data;
  wk_cookie_get_all = fake_wk_cookie_get_all;
  wk_cookie_get_all_finish = fake_wk_cookie_get_all_finish;
  wk_cookie_add = fake_wk_cookie_add;
  wk_cookie_add_finish = fake_wk_cookie_add_finish;
  wk_cookie_delete = fake_wk_cookie_delete;
  wk_cookie_delete_finish = fake_wk_cookie_delete_finish;
  linux_cookie_soup_override = &fake_soup_api;
  (void)fake_cookie_calls;

  // 1. Read-only get on nonexistent persistent partition returns ok:true, cookies:[] with ZERO disk creation.
  void *r1 = NULL;
  moonbit_string_t p_noexist = make_u16_str("noexist-part", &r1);
  if (posted_system) g_ptr_array_set_size(posted_system, 0);
  int32_t g0 = mb_host_browser_get_cookies(p_noexist, 1);
  assert(g0 > 0);
  pump_glib_main();
  assert(posted_system && posted_system->len == 1);
  const char *m0 = g_ptr_array_index(posted_system, 0);
  assert(strstr(m0, "\"ok\":true") && strstr(m0, "\"cookies\":[]"));
  char *d_noexist = NULL, *c_noexist = NULL;
  assert(browser_kept_dirs("noexist-part", &d_noexist, &c_noexist));
  assert(!g_file_test(d_noexist, G_FILE_TEST_EXISTS));
  g_free(d_noexist);
  g_free(c_noexist);
  g_free(r1);

  // 1b. Unreadable parent directory (EACCES) MUST fail closed (ok:false), NOT report an empty list.
  //     (Note: GLib caches g_get_user_data_dir() on first call, so lock tmp_root itself briefly.)
  if (geteuid() != 0) {
    assert(chmod(tmp_root, 0000) == 0);
    void *rl = NULL;
    moonbit_string_t p_locked = make_u16_str("locked-part", &rl);
    g_ptr_array_set_size(posted_system, 0);
    int32_t gl = mb_host_browser_get_cookies(p_locked, 1);
    assert(gl > 0);
    pump_glib_main();
    assert(chmod(tmp_root, 0700) == 0);
    assert(posted_system->len == 1 && strstr(g_ptr_array_index(posted_system, 0), "\"ok\":false"));
    g_free(rl);
  }

  // 2. Ephemeral fallback cached under "\n"+part MUST be rejected fail-closed by persistent cookie ops.
  if (!browser_sessions) browser_sessions = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_object_unref);
  g_hash_table_insert(browser_sessions, g_strdup("\neph-fallback"), fake_wk_session_ephemeral());
  void *r2 = NULL, *rj2 = NULL;
  moonbit_string_t p_fb = make_u16_str("eph-fallback", &r2);
  moonbit_string_t j_fb = make_u16_str("[{\"i\":0,\"name\":\"a\",\"value\":\"1\",\"domain\":\"example.com\",\"path\":\"/\"}]", &rj2);
  g_ptr_array_set_size(posted_system, 0);
  int32_t gfb = mb_host_browser_get_cookies(p_fb, 1);
  int32_t sfb = mb_host_browser_set_cookies_async(p_fb, 1, 0, j_fb);
  assert(gfb > 0 && sfb > 0);
  pump_glib_main();
  assert(posted_system->len == 2);
  assert(strstr(g_ptr_array_index(posted_system, 0), "\"ok\":false"));
  assert(strstr(g_ptr_array_index(posted_system, 1), "\"ok\":false"));
  g_free(r2);
  g_free(rj2);

  // 3. Persistent write (with native add failure + invalid item isolation) -> metadata query (no secret value)
  //    -> overlapping concurrent skip_existing=1 calls serialize FIFO (1st written=1, 2nd skipped=1).
  void *r3 = NULL, *rj3 = NULL, *rj_race = NULL;
  moonbit_string_t p_ok = make_u16_str("acct-linux", &r3);
  moonbit_string_t j_mix = make_u16_str(
      "[{\"i\":0,\"name\":\"sid\",\"value\":\"TOPSECRET\",\"domain\":\"example.com\",\"path\":\"/\",\"secure\":true,\"httpOnly\":true,\"sameSite\":\"strict\"},"
      "{\"i\":1,\"name\":\"sid\",\"value\":\"DOMSEC\",\"domain\":\".example.com\",\"path\":\"/\",\"secure\":true,\"httpOnly\":false,\"sameSite\":\"lax\"},"
      "{\"i\":2,\"name\":\"fail_native\",\"value\":\"x\",\"domain\":\"example.com\",\"path\":\"/\"},"
      "{\"i\":3,\"name\":\"bad\",\"domain\":\"example.com\",\"path\":\"/\",\"err\":\"invalid\"}]",
      &rj3);
  fake_fail_add_for_name = 1;
  g_ptr_array_set_size(posted_system, 0);
  int32_t s1 = mb_host_browser_set_cookies_async(p_ok, 1, 0, j_mix);
  assert(s1 > 0);
  pump_glib_main();
  assert(posted_system->len == 1);
  const char *ms1 = g_ptr_array_index(posted_system, 0);
  assert(strstr(ms1, "\"ok\":true") && strstr(ms1, "\"written\":2") && strstr(ms1, "\"skipped\":0") &&
         strstr(ms1, "\"failed\":2") && !strstr(ms1, "TOPSECRET"));

  // Query metadata: no "value", hostOnly distinguishes example.com vs .example.com
  g_ptr_array_set_size(posted_system, 0);
  int32_t g1 = mb_host_browser_get_cookies(p_ok, 1);
  assert(g1 > 0);
  pump_glib_main();
  assert(posted_system->len == 1);
  const char *mg1 = g_ptr_array_index(posted_system, 0);
  assert(strstr(mg1, "\"ok\":true") && !strstr(mg1, "TOPSECRET") && !strstr(mg1, "\"value\"") &&
         strstr(mg1, "\"hostOnly\":true") && strstr(mg1, "\"hostOnly\":false"));

  // Overlapping skip_existing=1 calls fired back-to-back before pumping GLib main loop
  moonbit_string_t j_race = make_u16_str(
      "[{\"i\":0,\"name\":\"pref\",\"value\":\"p1\",\"domain\":\"example.com\",\"path\":\"/\"}]", &rj_race);
  g_ptr_array_set_size(posted_system, 0);
  int32_t rc1 = mb_host_browser_set_cookies_async(p_ok, 1, 1, j_race);
  int32_t rc2 = mb_host_browser_set_cookies_async(p_ok, 1, 1, j_race);
  assert(rc1 > 0 && rc2 > 0 && rc1 != rc2);
  pump_glib_main();
  assert(posted_system->len == 2);
  const char *mrc1 = g_ptr_array_index(posted_system, 0);
  const char *mrc2 = g_ptr_array_index(posted_system, 1);
  assert(strstr(mrc1, "\"written\":1") && strstr(mrc1, "\"skipped\":0"));
  assert(strstr(mrc2, "\"written\":0") && strstr(mrc2, "\"skipped\":1"));

  // Same-batch duplicate keys apply in order (last write wins): written=2, failed=0.
  void *rj_dup = NULL;
  moonbit_string_t j_dup = make_u16_str(
      "[{\"i\":0,\"name\":\"theme\",\"value\":\"light\",\"domain\":\"example.com\",\"path\":\"/\"},"
      "{\"i\":1,\"name\":\"theme\",\"value\":\"dark\",\"domain\":\"example.com\",\"path\":\"/\"}]",
      &rj_dup);
  g_ptr_array_set_size(posted_system, 0);
  int32_t sdup = mb_host_browser_set_cookies_async(p_ok, 1, 0, j_dup);
  assert(sdup > 0);
  pump_glib_main();
  assert(posted_system->len == 1);
  const char *mdup = g_ptr_array_index(posted_system, 0);
  assert(strstr(mdup, "\"ok\":true") && strstr(mdup, "\"written\":2") && strstr(mdup, "\"failed\":0"));
  g_free(rj_dup);

  // Deleted by name, domain, path: the store read again for what became of each; the others kept.
  void *rj_seed = NULL, *rj_del = NULL, *rp_none = NULL;
  moonbit_string_t j_seed = make_u16_str(
      "[{\"i\":0,\"name\":\"d\",\"value\":\"v\",\"domain\":\"example.com\",\"path\":\"/\",\"httpOnly\":true},"
      "{\"i\":1,\"name\":\"d\",\"value\":\"v\",\"domain\":\".example.com\",\"path\":\"/\"},"
      "{\"i\":2,\"name\":\"stuck\",\"value\":\"v\",\"domain\":\"example.com\",\"path\":\"/\"},"
      "{\"i\":3,\"name\":\"d\",\"value\":\"v\",\"domain\":\"example.com\",\"path\":\"/\","
      "\"partitionKey\":{\"site\":\"https://a.example\",\"cross\":true}}]",
      &rj_seed);
  moonbit_string_t j_del = make_u16_str(
      "[{\"name\":\"d\",\"domain\":\"example.com\",\"path\":\"/\"},"
      "{\"name\":\"d\",\"domain\":\"example.com\",\"path\":\"/other\"},"
      "{\"name\":\"stuck\",\"domain\":\"example.com\",\"path\":\"/\"},"
      "{\"name\":\"d\",\"domain\":\".example.com\",\"path\":\"/\",\"partitionKey\":{\"site\":\"https://a.example\",\"cross\":true}}]",
      &rj_del);
  g_ptr_array_set_size(posted_system, 0);
  assert(mb_host_browser_set_cookies_async(p_ok, 1, 0, j_seed) > 0);
  pump_glib_main();
  assert(posted_system->len == 1 && strstr(g_ptr_array_index(posted_system, 0), "\"written\":3") &&
         strstr(g_ptr_array_index(posted_system, 0), "partition key"));
  g_ptr_array_set_size(posted_system, 0);
  assert(mb_host_browser_delete_cookies(p_ok, 1, j_del) > 0 && mb_host_browser_get_cookies(p_ok, 1) > 0);
  pump_glib_main();
  assert(posted_system->len == 2);
  const char *md = g_ptr_array_index(posted_system, 0), *ml = g_ptr_array_index(posted_system, 1);
  assert(strstr(md, "\"browser_cookies_delete\"") && strstr(md, "\"ok\":true"));
  assert(strstr(md, "\"domain\":\"example.com\",\"path\":\"/\",\"status\":\"deleted\""));
  assert(strstr(md, "\"path\":\"/other\",\"status\":\"not_found\""));
  assert(strstr(md, "\"name\":\"stuck\",\"domain\":\"example.com\",\"path\":\"/\",\"status\":\"still_there\""));
  assert(strstr(md, "\"cross\":true},\"status\":\"still_there\",\"error\":\"WebKitGTK"));
  assert(!strstr(ml, "\"name\":\"d\",\"domain\":\"example.com\"") && strstr(ml, "\"name\":\"d\",\"domain\":\".example.com\"") &&
         strstr(ml, "\"name\":\"stuck\""));
  // A partition never opened: none there, and none made.
  moonbit_string_t p_none = make_u16_str("never-opened", &rp_none);
  g_ptr_array_set_size(posted_system, 0);
  assert(mb_host_browser_delete_cookies(p_none, 1, j_del) > 0);
  pump_glib_main();
  assert(posted_system->len == 1 && strstr(g_ptr_array_index(posted_system, 0), "\"ok\":true") &&
         strstr(g_ptr_array_index(posted_system, 0), "\"not_found\"") &&
         !strstr(g_ptr_array_index(posted_system, 0), "\"deleted\""));
  g_free(rj_seed);
  g_free(rj_del);
  g_free(rp_none);

  // 4. In-flight drop fails queued op with ok:false.
  g_ptr_array_set_size(posted_system, 0);
  int32_t sd = mb_host_browser_set_cookies_async(p_ok, 1, 0, j_race);
  assert(sd > 0);
  mb_host_browser_drop_partition(p_ok);
  pump_glib_main();
  assert(posted_system->len == 1 && strstr(g_ptr_array_index(posted_system, 0), "\"ok\":false"));

  g_free(r3);
  g_free(rj3);
  g_free(rj_race);
  linux_cookie_soup_override = NULL;
  fake_fail_add_for_name = 0;
}

static void test_defer_first_frame(void) {
  // Views opened before or during the first frame (!mb_app_first_frame_done()) are deferred to
  // mb_views_after_first_frame() without touching WebKitGTK, while argument validation still fails synchronously.
  fake_first_frame_done = 0;
  wk_state = -1;  // simulate WebKitGTK unavailable: open must still succeed when deferred, then fail async later
  while (!g_queue_is_empty(&told)) g_queue_pop_head(&told);
  drain_grabs(NULL, NULL);

  void *r_bad = NULL, *r_page = NULL, *r_site = NULL, *r_br = NULL, *r_js = NULL, *r_path = NULL, *r_bg = NULL;
  void *r_touch = NULL, *r_bl = NULL, *r_cov = NULL, *r_find = NULL, *r_media = NULL, *r_url2 = NULL;
  moonbit_string_t s_bad = make_u16_str("javascript:alert(1)", &r_bad);
  moonbit_string_t s_page = make_u16_str("<p>hi</p>", &r_page);
  moonbit_string_t s_site = make_u16_str("/start", &r_site);
  moonbit_string_t s_br = make_u16_str("https://example.com/", &r_br);
  moonbit_string_t s_js = make_u16_str("window.__k=1", &r_js);
  moonbit_string_t s_path = make_u16_str("/next", &r_path);
  moonbit_string_t s_bg = make_u16_str("305419896", &r_bg);
  moonbit_string_t s_touch = make_u16_str("vertical 8", &r_touch);
  moonbit_string_t s_bl = make_u16_str("{\"backlog\":4096}", &r_bl);
  moonbit_string_t s_cov = make_u16_str("1 2 3 4", &r_cov);
  moonbit_string_t s_find = make_u16_str("fhello", &r_find);
  moonbit_string_t s_media = make_u16_str("1:1", &r_media);
  moonbit_string_t s_url2 = make_u16_str("https://example.org/b", &r_url2);

  // Invalid browser URL still refused synchronously even when deferred.
  assert(mb_host_view_open(5, s_bad) == 0);

  int32_t vp = mb_host_view_open(2, s_page);
  int32_t vs = mb_host_view_open(3, s_site);
  int32_t vb = mb_host_view_open(5, s_br);
  assert(vp > 0 && vs > 0 && vb > 0);

  View *p = find(vp), *s = find(vs), *b = find(vb);
  assert(p && s && b);
  assert(p->make_after_frame && !p->web && !p->box);
  assert(s->make_after_frame && !s->web && !s->box);
  assert(b->make_after_frame && !b->web && !b->box);

  // Entry points on deferred views (!v->web) must retain state safely and never crash.
  mb_host_view_place(vs, 10, 20, 300, 200, 10, 20, 310, 220, 4, 4, 4, 4, 1);
  assert(s->placed == 1 && s->shown == 1 && s->w == 300 && s->h == 200);
  mb_host_view_control(vs, 8, 1.5);
  assert(s->zoom == 1.5);
  mb_host_view_control(vs, 5, 0);
  mb_host_view_control(vs, 6, 0);
  mb_host_view_control(vs, 7, 0);
  mb_host_view_control(vs, 12, 0);
  mb_host_view_control(vs, 21, 0);  // grab_page fails cleanly when !v->web
  assert(s->still_state == -1);
  mb_host_view_control(vs, 23, 0);
  mb_host_view_tell(vs, 1, s_js);
  assert(s->scripts->len == 1);
  mb_host_view_tell(vs, 2, s_touch);
  assert(!strcmp(s->touch, "vertical"));
  mb_host_view_tell(vs, 3, s_bl);
  assert(s->backlog == 4096.0);
  mb_host_view_tell(vs, 4, s_cov);
  assert(s->covers->len == 4);
  mb_host_view_tell(vb, 8, s_bg);
  assert(b->opts.has_bg == 1 && b->opts.bg == 305419896u);
  mb_host_view_tell(vb, 9, s_find);
  mb_host_view_tell(vs, 10, s_media);
  mb_host_view_tell(vs, 5, s_path);  // raise moves vs to tail of views
  assert(s->next == NULL);
  mb_host_view_site_load(vs, s_path);
  assert(s->start && !strcmp(s->start, "/next"));
  mb_host_view_site_load(vb, s_url2);
  assert(b->start && !strcmp(b->start, "https://example.org/b"));

  double out[10];
  assert(mb_host_view_info(vp, out) == 0);
  assert(mb_host_view_info(vs, out) == 0);
  assert(mb_host_view_info(vb, out) == 0);
  moonbit_string_t st_site = mb_host_view_site_state(vs);
  moonbit_string_t st_br = mb_host_view_site_state(vb);
  assert(st_site != NULL && st_br != NULL);
  g_free((uint32_t *)st_site - 2);
  g_free((uint32_t *)st_br - 2);

  // Closing a deferred view before after_first_frame cancels creation cleanly.
  mb_host_view_close(vp);
  assert(find(vp) == NULL);

  // After first frame with !wk_here(): remaining views fail asynchronously with state -1 (including kind 5 browser).
  fake_first_frame_done = 1;
  mb_views_after_first_frame();
  assert(!s->make_after_frame && s->failed == 1 && s->loading == 0);
  assert(!b->make_after_frame && b->failed == 1 && b->loading == 0);
  assert(mb_host_view_info(vs, out) == -1);
  assert(mb_host_view_info(vb, out) == -1);

  int failed_ids[4] = {0}, failed_n = 0;
  while (!g_queue_is_empty(&told)) {
    int id = GPOINTER_TO_INT(g_queue_pop_head(&told));
    int st = GPOINTER_TO_INT(g_queue_pop_head(&told));
    assert(st == -1);
    if (failed_n < 4) failed_ids[failed_n++] = id;
  }
  assert(failed_n == 2);
  assert((failed_ids[0] == vb && failed_ids[1] == vs) || (failed_ids[0] == vs && failed_ids[1] == vb));

  mb_host_view_close(vs);
  mb_host_view_close(vb);
  wk_state = 0;
  drain_grabs(NULL, NULL);
  g_free(r_bad);
  g_free(r_page);
  g_free(r_site);
  g_free(r_br);
  g_free(r_js);
  g_free(r_path);
  g_free(r_bg);
  g_free(r_touch);
  g_free(r_bl);
  g_free(r_cov);
  g_free(r_find);
  g_free(r_media);
  g_free(r_url2);
}

// The download outlives its view. A late finished signal and a missed one
// must both release the staging directory without publishing another event.
static int download_cancels;
static void fake_download_cancel(void *dl) {
  assert(G_IS_OBJECT(dl));
  download_cancels++;
}

static void test_download_close(void) {
  wk.webkit_download_cancel = fake_download_cancel;
  guint finished = g_signal_new("finished", G_TYPE_OBJECT, G_SIGNAL_RUN_LAST, 0, NULL, NULL,
                                NULL, G_TYPE_NONE, 0);
  for (int mode = 0; mode < 4; ++mode) {
    char root[] = "/tmp/invar-download-XXXXXX";
    assert(mkdtemp(root));
    char *save = g_strdup_printf("%s\nfile.bin", root);
    MBDownloadTarget *target = mb_dl_prepare(save);
    assert(target);
    int fd = openat(target->stage, "partial", O_CREAT | O_WRONLY, 0600);
    assert(fd >= 0);
    close(fd);
    View *v = make_fake_view(8200 + mode, 5, NULL);
    GObject *dl = g_object_new(G_TYPE_OBJECT, NULL);
    GtkTransfer *x = g_new0(GtkTransfer, 1);
    x->id = 1;
    x->vid = v->vid;
    x->asked = 1;
    x->download = g_object_ref(dl);
    v->transfers = g_list_prepend(NULL, x);
    if (mode != 3) x->target = target;
    if (mode == 0) {
      transfer_answer(v, "1");
      transfer_answer(v, "1");
    } else if (mode == 1) {
      GtkTransfer *early = g_new0(GtkTransfer, 1);
      early->download = g_object_new(G_TYPE_OBJECT, NULL);
      v->transfers = g_list_prepend(v->transfers, early);
      mb_views_forget(v->wid);
    }
    if (mode < 2) {
      assert(!v->transfers && g_queue_get_length(&v->said) == 1);
      assert(strstr(g_queue_peek_head(&v->said), "\"state\":\"cancelled\""));
    }
    int vid = v->vid;
    mb_host_view_close(vid);
    assert(!find(vid));
    if (mode == 3) {
      // The worker's successful prepare arrived after close.
      GtkTransferWork *w = g_new0(GtkTransferWork, 1);
      w->vid = vid;
      w->id = 1;
      w->save = g_strdup(save);
      w->target = target;
      transfer_ready(w);
    } else {
      GSource *deadline = g_main_context_find_source_by_id(NULL, x->timeout);
      assert(deadline && !faccessat(target->stage, "partial", F_OK, 0));
      if (mode == 2) g_source_set_ready_time(deadline, 0);
      else g_signal_emit(dl, finished, 0);
    }
    gint64 end = g_get_monotonic_time() + 2000000;
    while (rmdir(root)) {
      assert(errno == ENOTEMPTY && g_get_monotonic_time() < end);
      pump_glib_main();
      g_usleep(1000);
    }
    g_signal_emit(dl, finished, 0); // late, after the timer or first signal
    g_object_unref(dl);
    g_free(save);
  }
  assert(download_cancels == 5);
}

// ---- A site's (kind 3) navigation policy, an unbridged one's (bridged=false) and a bridged one's ----
static const char *fake_nav_uri = "";
static int fake_nav_type = 5;  // (WebKit's "other": none a person set off)
static int fake_policy = -1;   // 1 used, 0 ignored, -1 none yet
static char *fake_loaded = NULL;
static void *fake_nav_self(void *x) { return x; }
static const char *fake_nav_get_uri(void *req) {
  (void)req;
  return fake_nav_uri;
}
static int fake_nav_get_type(void *action) {
  (void)action;
  return fake_nav_type;
}
static void fake_policy_use(void *d) {
  (void)d;
  fake_policy = 1;
}
static void fake_policy_ignore(void *d) {
  (void)d;
  fake_policy = 0;
}
static void fake_load_uri(void *web, const char *u) {
  (void)web;
  g_free(fake_loaded);
  fake_loaded = g_strdup(u);
}
static int fake_stops = 0;
static void fake_stop_count(void *web) {
  (void)web;
  fake_stops++;
}
static const char *fake_method_get(void *req) {
  (void)req;
  return "GET";
}

// What site `v` decides of a navigation (`type`: WK_POLICY_NAVIGATION or _NEW_WINDOW) to `u`, `person` whether a
// link set it off: 1 used, 0 ignored; `*told` whether it said anything to the app (leave), taken.
static int site_policy(View *v, int type, const char *u, int person, int *told) {
  fake_nav_uri = u;
  fake_nav_type = person ? WK_NAV_LINK : 5;
  fake_policy = -1;
  g_queue_clear_full(&v->said, g_free);
  int handled = on_policy(NULL, (void *)v, type, GINT_TO_POINTER(v->vid));
  assert(handled == TRUE && fake_policy >= 0);
  if (told) *told = !g_queue_is_empty(&v->said);
  g_queue_clear_full(&v->said, g_free);
  return fake_policy;
}

// An unbridged site's (an untrusted offline preview) page and frames go only to its own pages, about:blank,
// about:srcdoc and blob:; anything else (a script, a refresh, a nested frame, a person's link, a new window, its page
// itself: on_load) stopped quietly, never said (leave). A bridged site's as before: frames anywhere, links said.
static void test_unbridged_site_policy(void) {
  wk.webkit_navigation_policy_decision_get_navigation_action = fake_nav_self;
  wk.webkit_navigation_action_get_request = fake_nav_self;
  wk.webkit_uri_request_get_uri = fake_nav_get_uri;
  wk.webkit_navigation_action_get_navigation_type = fake_nav_get_type;
  wk.webkit_policy_decision_use = fake_policy_use;
  wk.webkit_policy_decision_ignore = fake_policy_ignore;
  wk.webkit_web_view_load_uri = fake_load_uri;
  wk.webkit_web_view_stop_loading = fake_stop_count;
  wk_request_method = fake_method_get;
  wk_is_user_gesture = NULL;
  GObject *fake_obj = g_object_new(G_TYPE_OBJECT, NULL);
  View *vu = make_fake_view(8600, 3, (GtkWidget *)fake_obj);
  View *vb = make_fake_view(8601, 3, (GtkWidget *)fake_obj);
  vu->unbridged = 1;
  char own[256], own_up[256];
  snprintf(own, sizeof own, "%s/document", SITE_ROOT);
  snprintf(own_up, sizeof own_up, "%s", own);
  for (char *p = own_up; *p; p++) *p = g_ascii_toupper(*p);
  const char *fine[] = {own, own_up, "about:blank", "about:blank#x", "about:srcdoc", "blob:null/1234"};
  int told = 1;
  for (size_t i = 0; i < sizeof fine / sizeof *fine; i++) {
    assert(site_policy(vu, WK_POLICY_NAVIGATION, fine[i], 0, &told) == 1 && !told);
    assert(site_policy(vu, WK_POLICY_NAVIGATION, fine[i], 1, &told) == 1 && !told);
  }
  const char *stopped[] = {"https://attacker.example/?leak=1", "http://attacker.example/", "file:///etc/passwd",
                           "data:text/html,x", "javascript:alert(1)", "about:settings", "about:blank2", "blob:",
                           "mailto:a@example.com"};
  // (stopped and never said, a person's link or not, a new window's too: WebKitGTK does not say whose frame's it is)
  for (size_t i = 0; i < sizeof stopped / sizeof *stopped; i++) {
    for (int person = 0; person < 2; person++) {
      assert(site_policy(vu, WK_POLICY_NAVIGATION, stopped[i], person, &told) == 0 && !told);
      assert(site_policy(vu, WK_POLICY_NEW_WINDOW, stopped[i], person, &told) == 0 && !told);
    }
  }
  assert(site_policy(vu, WK_POLICY_NEW_WINDOW, "about:blank", 0, &told) == 0 && !told);
  // (its own new window: a GET loaded in this view)
  g_free(fake_loaded);
  fake_loaded = NULL;
  assert(site_policy(vu, WK_POLICY_NEW_WINDOW, own, 0, &told) == 0 && !told && fake_loaded && !strcmp(fake_loaded, own));
  // a bridged site: a frame's (not a person's) anywhere, as before; about: anything
  assert(site_policy(vb, WK_POLICY_NAVIGATION, "https://example.com/frame", 0, &told) == 1 && !told);
  assert(site_policy(vb, WK_POLICY_NAVIGATION, "about:settings", 0, &told) == 1 && !told);
  assert(site_policy(vb, WK_POLICY_NAVIGATION, "https://example.com/", 1, &told) == 0 && told);
  assert(site_policy(vb, WK_POLICY_NEW_WINDOW, "https://example.com/w", 0, &told) == 0 && told);
  // its page itself going to about:settings: an unbridged site's stopped, a bridged site's let be
  g_free(fake_loaded);
  fake_loaded = NULL;
  wk.webkit_web_view_get_uri = fake_nav_get_uri;
  fake_stops = 0;
  fake_nav_uri = "about:settings";
  on_load(NULL, WK_LOAD_STARTED, GINT_TO_POINTER(8600));
  assert(fake_stops == 1 && g_queue_is_empty(&vu->said));
  fake_nav_uri = "about:blank";
  on_load(NULL, WK_LOAD_STARTED, GINT_TO_POINTER(8600));
  fake_nav_uri = "blob:null/1234";
  on_load(NULL, WK_LOAD_STARTED, GINT_TO_POINTER(8600));
  assert(fake_stops == 1);
  fake_nav_uri = "https://attacker.example/";
  on_load(NULL, WK_LOAD_STARTED, GINT_TO_POINTER(8600));
  assert(fake_stops == 2 && g_queue_is_empty(&vu->said));
  // (a bridged site's: about: let be, elsewhere stopped and said, as before)
  fake_nav_uri = "about:settings";
  on_load(NULL, WK_LOAD_STARTED, GINT_TO_POINTER(8601));
  assert(fake_stops == 2 && g_queue_is_empty(&vb->said));
  fake_nav_uri = "https://example.com/";
  on_load(NULL, WK_LOAD_STARTED, GINT_TO_POINTER(8601));
  assert(fake_stops == 3 && g_queue_get_length(&vb->said) == 1);
  g_queue_clear_full(&vb->said, g_free);
  for (int i = 0; i < 2; i++) {
    View *v = views;
    views = v->next;
    g_queue_clear_full(&v->said, g_free);
    g_ptr_array_unref(v->scripts);
    g_array_unref(v->covers);
    g_free(v);
  }
  g_free(fake_loaded);
  fake_loaded = NULL;
  g_object_unref(fake_obj);
}

// ---- An unbridged site's network session (bridged=false): its own, ephemeral, every connection sent to a proxy that
// is not there; none at all where this WebKitGTK cannot set one (the site refused or failed, never on the shared one) ----
static GType fake_net_session_type(void) {
  static GType t;
  if (!t) {
    t = g_type_register_static_simple(G_TYPE_OBJECT, "FakeNetSession", sizeof(GObjectClass), NULL, sizeof(GObject), NULL, 0);
    g_signal_new("download-started", t, G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL, G_TYPE_NONE, 1, G_TYPE_POINTER);
  }
  return t;
}
static int fake_ephemeral_made;
static void *fake_net_session_new(void) {
  fake_ephemeral_made++;
  return g_object_new(fake_net_session_type(), NULL);
}
static char *fake_proxy_uri;
static int fake_proxy_ignore_null = -1, fake_proxy_freed, fake_proxy_mode = -1;
static void *fake_proxy_settings, *fake_proxy_session;
static void *fake_proxy_new(const char *uri, const char *const *ignore) {
  g_free(fake_proxy_uri);
  fake_proxy_uri = g_strdup(uri);
  fake_proxy_ignore_null = ignore == NULL;
  return fake_proxy_settings = g_malloc0(16);
}
static void fake_proxy_free(void *ps) {
  assert(ps == fake_proxy_settings);
  fake_proxy_freed++;
  g_free(ps);
}
static void fake_proxy_set(void *s, int mode, void *ps) {
  assert(ps == fake_proxy_settings);
  fake_proxy_session = s;
  fake_proxy_mode = mode;
}
static int fake_ucm_made;
static void *fake_ucm_new(void) {
  fake_ucm_made++;
  return g_object_new(G_TYPE_OBJECT, NULL);
}

static void test_unbridged_site_session(void) {
  void *(*real_ephemeral)(void) = wk.webkit_network_session_new_ephemeral;
  void *(*real_ucm)(void) = wk.webkit_user_content_manager_new;
  void *shared = session;
  wk.webkit_network_session_new_ephemeral = fake_net_session_new;
  wk.webkit_user_content_manager_new = fake_ucm_new;
  wk_proxy_settings_new = fake_proxy_new;
  wk_proxy_settings_free = fake_proxy_free;
  wk_session_set_proxy_settings = fake_proxy_set;
  session = g_object_new(fake_net_session_type(), NULL);
  if (unbridged_session) g_object_unref(unbridged_session), unbridged_session = NULL;
  fake_ephemeral_made = fake_proxy_freed = 0;

  // made once: ephemeral, its own, its proxy one that is not there for every host (none passed by), its downloads
  // watched; the same one after
  void *s = unbridged_site_session();
  assert(s && s != session && fake_ephemeral_made == 1);
  assert(fake_proxy_session == s && fake_proxy_mode == WK_NETWORK_PROXY_MODE_CUSTOM);
  assert(fake_proxy_uri && !strcmp(fake_proxy_uri, "http://invar.invalid:1") && fake_proxy_ignore_null == 1);
  assert(fake_proxy_freed == 1);
  assert(g_signal_handler_find(s, G_SIGNAL_MATCH_FUNC, 0, 0, NULL, (gpointer)on_download, NULL) != 0);
  assert(unbridged_site_session() == s && fake_ephemeral_made == 1 && fake_proxy_freed == 1);
  // an unbridged site's view made with it, a bridged one's and a page's with the shared one (as before)
  View *vu = make_fake_view(8700, 3, NULL), *vb = make_fake_view(8701, 3, NULL), *vp = make_fake_view(8702, 2, NULL);
  vu->unbridged = 1;
  assert(view_session(vu) == s && view_session(vb) == session && view_session(vp) == session);
  g_object_unref(s);
  unbridged_session = NULL;

  // fail-closed: any of the three missing, no session made (none on the shared one) and the view failed, no web view
  for (int miss = 0; miss < 3; miss++) {
    wk_proxy_settings_new = miss == 0 ? NULL : fake_proxy_new;
    wk_proxy_settings_free = miss == 1 ? NULL : fake_proxy_free;
    wk_session_set_proxy_settings = miss == 2 ? NULL : fake_proxy_set;
    fake_ephemeral_made = 0;
    assert(unbridged_site_session() == NULL && unbridged_session == NULL && fake_ephemeral_made == 0);
    assert(view_session(vu) == NULL && view_session(vb) == session);
  }
  while (!g_queue_is_empty(&told)) g_queue_pop_head(&told);
  fake_ucm_made = 0;
  vu->failed = vu->loaded = 0;
  vu->loading = 1;
  make_web(vu);
  assert(!vu->web && !vu->box && vu->failed && !vu->loading && fake_ucm_made == 0);
  assert(g_queue_get_length(&told) == 2 && GPOINTER_TO_INT(g_queue_pop_head(&told)) == 8700 &&
         GPOINTER_TO_INT(g_queue_pop_head(&told)) == -1);
  double out[10];
  assert(mb_host_view_info(8700, out) == -1);
  for (int i = 0; i < 3; i++) {
    View *v = views;
    views = v->next;
    g_queue_clear_full(&v->said, g_free);
    g_ptr_array_unref(v->scripts);
    g_array_unref(v->covers);
    g_free(v);
  }
  // opened now: refused (0); opened before the first frame: failed as it is made after it, never on the shared one
  int wk_was = wk_state;
  wk_state = 1;
  void *raw = NULL;
  moonbit_string_t arg = make_u16_str("/\n{\"bridged\":false}", &raw);
  fake_first_frame_done = 1;
  assert(mb_host_view_open(3, arg) == 0);
  fake_first_frame_done = 0;
  int32_t later = mb_host_view_open(3, arg);
  assert(later > 0 && find(later)->make_after_frame && find(later)->unbridged && !find(later)->web);
  fake_first_frame_done = 1;
  mb_views_after_first_frame();
  View *lv = find(later);
  assert(lv && !lv->web && !lv->box && lv->failed && fake_ucm_made == 0 && fake_ephemeral_made == 0);
  assert(g_queue_get_length(&told) == 2 && GPOINTER_TO_INT(g_queue_pop_head(&told)) == later &&
         GPOINTER_TO_INT(g_queue_pop_head(&told)) == -1);
  assert(mb_host_view_info(later, out) == -1);
  mb_host_view_close(later);
  assert(find(later) == NULL);
  g_free(raw);
  wk_state = wk_was;

  g_object_unref(session);
  session = shared;
  g_free(fake_proxy_uri);
  fake_proxy_uri = NULL;
  wk.webkit_network_session_new_ephemeral = real_ephemeral;
  wk.webkit_user_content_manager_new = real_ucm;
  wk_proxy_settings_new = NULL;
  wk_proxy_settings_free = NULL;
  wk_session_set_proxy_settings = NULL;
}

#include "linux_unbridged_live_probe.h"

static void test_page_key_close_view_no_uaf(void) {
  // Closing a view inside mb_host_page_key / mb_host_page_key_up while returning 0 must not UAF v->kind / v->touch.
  for (int is_release = 0; is_release <= 1; is_release++) {
    int vid = 9600 + is_release;
    View *v = make_fake_view(vid, 2, NULL);
    v->wid = 0;
    fake_ev_active = 1;
    fake_ev_time = 100 + (guint32)is_release;
    fake_ev_type = is_release ? GDK_KEY_RELEASE : GDK_KEY_PRESS;
    close_vid_in_page_key = vid;
    page_key_calls = 0;
    gboolean handled = on_event(NULL, (GdkEvent *)&fake_ev_active, GINT_TO_POINTER(vid));
    fake_ev_active = 0;
    close_vid_in_page_key = 0;
    assert(handled == FALSE);
    assert(find(vid) == NULL);
    if (!is_release) assert(page_key_calls == 1);
  }
}

static void *fake_iso_script_fn(const char *s, int a, int b, const char *w, const char *const *al, const char *const *bl) {
  (void)s, (void)a, (void)b, (void)w, (void)al, (void)bl;
  return NULL;
}
static gboolean fake_iso_reg_fn(void *ucm, const char *n, const char *w) {
  (void)ucm, (void)n, (void)w;
  return FALSE;
}
static void fake_iso_eval_fn(void *web, const char *js, gssize n, const char *w, const char *u, GCancellable *c,
                             GAsyncReadyCallback cb, gpointer d) {
  (void)web, (void)js, (void)n, (void)w, (void)u, (void)c, (void)cb, (void)d;
}
static GBytes *fake_iso_bytes_fn(void *val) {
  (void)val;
  return NULL;
}

static void test_isolated_caps_probe(void) {
  int saved_state = wk_state;
  void *(*saved_script)(const char *, int, int, const char *, const char *const *, const char *const *) =
      wk.webkit_user_script_new_for_world;
  gboolean (*saved_reg)(void *, const char *, const char *) =
      wk.webkit_user_content_manager_register_script_message_handler;
  void (*saved_eval)(void *, const char *, gssize, const char *, const char *, GCancellable *, GAsyncReadyCallback,
                     gpointer) = wk.webkit_web_view_evaluate_javascript;
  GBytes *(*saved_bytes)(void *) = wk_jsc_to_bytes;

  // When WebKitGTK failed to load (wk_state < 0), isolated world bit 64 must be cleared.
  wk_state = -1;
  assert((mb_host_browser_caps() & 64) == 0);

  // When WebKitGTK loaded (wk_state > 0), bit 64 requires all four isolated-world symbols including jsc_value_to_string_as_bytes.
  wk_state = 1;
  wk.webkit_user_script_new_for_world = fake_iso_script_fn;
  wk.webkit_user_content_manager_register_script_message_handler = fake_iso_reg_fn;
  wk.webkit_web_view_evaluate_javascript = fake_iso_eval_fn;
  wk_jsc_to_bytes = NULL;
  assert((mb_host_browser_caps() & 64) == 0);
  wk_jsc_to_bytes = fake_iso_bytes_fn;
  assert((mb_host_browser_caps() & 64) == 64);

  wk_state = saved_state;
  wk.webkit_user_script_new_for_world = saved_script;
  wk.webkit_user_content_manager_register_script_message_handler = saved_reg;
  wk.webkit_web_view_evaluate_javascript = saved_eval;
  wk_jsc_to_bytes = saved_bytes;
}

int main(void) {
  // (first, in a child of its own: a real WebKitGTK 6.0 where there is one and a display, else one line saying why not)
  if (live_unbridged_webkit_probe()) return 1;
  test_download_close();
  test_browser();
  test_unbridged_site_policy();
  test_unbridged_site_session();
  test_page_and_site_grabs();
  test_player_cancel_op23();
  test_linux_async_cookies();
  test_defer_first_frame();
  test_page_key_close_view_no_uaf();
  test_isolated_caps_probe();
  printf("linux_grab_page_test: ok\n");
  return 0;
}
