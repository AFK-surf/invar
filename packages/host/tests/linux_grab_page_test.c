// Unit tests for Linux `linux_views.c` (`grab_page` generation guards, op 23 cancel, zero-size
// fail-open, close suppression) and `linux_player.h` (`case 23` cancel) without requiring an X11/Wayland
// display or libwebkitgtk.
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "../native/linux_views.c"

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
void *mb_app_under(void) { return NULL; }
void *mb_app_under_of(int wid) {
  (void)wid;
  return NULL;
}
int mb_app_wid(void) { return 0; }
int mb_app_first_frame_begun(void) { return 1; }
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

static GQuark fake_network_quark(void) { return g_quark_from_static_string("fake-network"); }
static GQuark fake_policy_quark(void) { return g_quark_from_static_string("fake-policy"); }
static const char *fake_get_uri(void *web) {
  (void)web;
  return "https://example.com/";
}
static void fake_web_noop(void *web) { (void)web; }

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
  set_error(v, "the site could not be reached");
  assert(mb_host_view_info(8500, out) == 1 && v->error && !strcmp(v->error, "the site could not be reached"));
  set_error(v, NULL);
  assert(v->error == NULL);
  // a load that failed: no error page of WebKit's (TRUE), its error kept as another load starts, gone once a page loads
  wk.webkit_network_error_quark = fake_network_quark;
  wk.webkit_policy_error_quark = fake_policy_quark;
  wk.webkit_web_view_get_uri = fake_get_uri;
  GError *refused = g_error_new_literal(g_quark_from_static_string("test-net"), 7, "Connection refused");
  assert(on_load_failed(NULL, 0, "https://example.com/?token=x", refused, GINT_TO_POINTER(8500)) == TRUE);
  assert(v->error && !strcmp(v->error, "Connection refused") && !v->loading);
  on_load(NULL, WK_LOAD_STARTED, GINT_TO_POINTER(8500));
  assert(v->error && !strcmp(v->error, "Connection refused"));
  on_load(NULL, WK_LOAD_FINISHED, GINT_TO_POINTER(8500));
  assert(v->error == NULL);
  g_error_free(refused);
  // the app asking it to go again: what failed is past
  set_error(v, "x");
  wk.webkit_web_view_reload = fake_web_noop;
  mb_host_view_control(8500, 7, 0);
  assert(v->error == NULL);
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
  g_setenv("MBUI_APP_ID", "invar.cookie.test", TRUE);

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

int main(void) {
  test_browser();
  test_page_and_site_grabs();
  test_player_cancel_op23();
  test_linux_async_cookies();
  printf("linux_grab_page_test: ok\n");
  return 0;
}
