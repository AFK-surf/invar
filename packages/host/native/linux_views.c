// Native views over the canvas (host_native.pion's view_*) on Linux: web pages in WebKitGTK 6.0, the system's own,
// loaded as the first view opens (libwebkitgtk-6.0.so.4: nothing of it linked, so the app starts where it is not
// installed; there view_open answers 0 and the app says it cannot show it, as Windows does without WebView2's
// runtime). Each is a widget under the canvas: the window's GtkOverlay has the views' GtkFixed for its child and the
// GtkGLArea over it (linux_app.c); the app paints a hole (kind 9: MB_VIEWS_UNDER in gles_render.h, the canvas taken
// away there) where one shows, and what it paints after the hole draws over it, as apple_views.m and win_views.cpp
// have it. A press where one shows goes to it (the area holds none there: its contains), not to the app. Kind 2, a
// page of HTML, and kind 3, a site whose every request the app answers (view_site_*); kind 1, a video player,
// GStreamer's, drawn in the canvas (linux_player.h).
//
// A site loads from a scheme of its own that never reaches the network (<the app's site name>-preview://svc/…, as
// Apple's), a page from its HTML with no base (about:blank's, as Apple's): no link of either followed, a site's said to
// the app. Nothing of them kept (an ephemeral network session); a custom scheme has no cookies (the app keeps a site's:
// keeps_cookies).
//
// Threads: everything here runs on the main thread, WebKit's signals among them, but a site's answer's body, which
// WebKit reads on a thread of GIO's as the app sends it (Body).
#include <dlfcn.h>
#include <epoxy/gl.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <gtk/gtk.h>
#include <glib/gstdio.h>
#include <sys/stat.h>
#include <errno.h>
#include <gdk-pixbuf/gdk-pixbuf.h>
#include "linux.h"
#include "invar_env.h"
#include "linux_soup.h"
#include "mini_json.h"  // the app's head of an answer
#include "url_parts.h"  // a browser's zones (leave_zones)
#include "browser_dialog.h"
#include "browser_settings.h"  // a browser's settings (view_open kind 5)
#include "download_guard.h"
#include "download_target.h"
#include "web_audio_hook.h"
#include "web_host_bridge.h"

void mb_host_request_frame(void);

// a site's own scheme, `<the app's site name>-preview` (@hostapi.set_site_name, "mbui" till it says), and where its
// pages are
static const char *site_scheme = "mbui-preview", *site_root = "mbui-preview://svc";
#define SITE site_scheme
#define SITE_ROOT site_root

// "view N: …" lines on stdout, as the other hosts log theirs
#define vlog(...) (fprintf(stdout, __VA_ARGS__), fputc('\n', stdout), fflush(stdout))

// ---- WebKitGTK 6.0, as it is there ----

// its enums' values
enum { WK_LOAD_STARTED = 0, WK_LOAD_REDIRECTED = 1, WK_LOAD_COMMITTED = 2, WK_LOAD_FINISHED = 3 };
enum { WK_POLICY_NAVIGATION = 0, WK_POLICY_NEW_WINDOW = 1, WK_POLICY_RESPONSE = 2 };
enum { WK_NAV_LINK = 0, WK_NAV_FORM = 1, WK_NAV_BACK_FORWARD = 2, WK_NAV_RELOAD = 3, WK_NAV_FORM_AGAIN = 4 };
enum { WK_NETWORK_ERROR_CANCELLED = 302, WK_POLICY_ERROR_INTERRUPTED = 102 };
enum { WK_ALL_FRAMES = 0, WK_TOP_FRAME = 1, WK_AT_DOCUMENT_START = 0, WK_SNAPSHOT_VISIBLE = 0, WK_SNAPSHOT_NONE = 0 };

enum { WK_AUTOPLAY_ALLOW = 0, WK_AUTOPLAY_ALLOW_WITHOUT_SOUND = 1 };

typedef void (*wk_scheme_fn)(void *request, gpointer data);
#define WK_FNS(X)                                                                                                    \
  X(GType, webkit_web_view_get_type, (void))                                                                         \
  X(void *, webkit_network_session_new_ephemeral, (void))                                                            \
  X(void *, webkit_web_context_get_default, (void))                                                                  \
  X(void, webkit_web_context_register_uri_scheme, (void *, const char *, wk_scheme_fn, gpointer, GDestroyNotify))   \
  X(void *, webkit_web_context_get_security_manager, (void *))                                                       \
  X(void, webkit_security_manager_register_uri_scheme_as_secure, (void *, const char *))                            \
  X(void, webkit_security_manager_register_uri_scheme_as_cors_enabled, (void *, const char *))                      \
  X(const char *, webkit_uri_scheme_request_get_uri, (void *))                                                       \
  X(const char *, webkit_uri_scheme_request_get_http_method, (void *))                                               \
  X(SoupMessageHeaders *, webkit_uri_scheme_request_get_http_headers, (void *))                                      \
  X(GInputStream *, webkit_uri_scheme_request_get_http_body, (void *))                                               \
  X(void *, webkit_uri_scheme_request_get_web_view, (void *))                                                        \
  X(void, webkit_uri_scheme_request_finish_with_response, (void *, void *))                                          \
  X(void, webkit_uri_scheme_request_finish_error, (void *, GError *))                                                \
  X(void *, webkit_uri_scheme_response_new, (GInputStream *, gint64))                                                \
  X(void, webkit_uri_scheme_response_set_status, (void *, guint, const char *))                                      \
  X(void, webkit_uri_scheme_response_set_content_type, (void *, const char *))                                       \
  X(void, webkit_uri_scheme_response_set_http_headers, (void *, SoupMessageHeaders *))                               \
  X(void *, webkit_user_content_manager_new, (void))                                                                 \
  X(gboolean, webkit_user_content_manager_register_script_message_handler, (void *, const char *, const char *))    \
  X(void *, webkit_user_script_new, (const char *, int, int, const char *const *, const char *const *))             \
  X(void *, webkit_user_script_new_for_world,                                                                        \
    (const char *, int, int, const char *, const char *const *, const char *const *))                                \
  X(void, webkit_user_content_manager_add_script, (void *, void *))                                                  \
  X(void, webkit_user_script_unref, (void *))                                                                        \
  X(void, webkit_web_view_load_uri, (void *, const char *))                                                          \
  X(void, webkit_web_view_load_html, (void *, const char *, const char *))                                           \
  X(void, webkit_web_view_evaluate_javascript,                                                                       \
    (void *, const char *, gssize, const char *, const char *, GCancellable *, GAsyncReadyCallback, gpointer))      \
  X(void, webkit_web_view_go_back, (void *))                                                                         \
  X(void, webkit_web_view_go_forward, (void *))                                                                      \
  X(void, webkit_web_view_reload, (void *))                                                                          \
  X(void, webkit_web_view_reload_bypass_cache, (void *))                                                             \
  X(void, webkit_web_view_stop_loading, (void *))                                                                    \
  X(gboolean, webkit_web_view_can_go_back, (void *))                                                                 \
  X(gboolean, webkit_web_view_can_go_forward, (void *))                                                              \
  X(const char *, webkit_web_view_get_uri, (void *))                                                                 \
  X(const char *, webkit_web_view_get_title, (void *))                                                               \
  X(gboolean, webkit_web_view_is_loading, (void *))                                                                  \
  X(void, webkit_web_view_set_zoom_level, (void *, double))                                                          \
  X(void, webkit_web_view_set_background_color, (void *, const GdkRGBA *))                                           \
  X(void, webkit_web_view_get_snapshot, (void *, int, int, GCancellable *, GAsyncReadyCallback, gpointer))           \
  X(GdkTexture *, webkit_web_view_get_snapshot_finish, (void *, GAsyncResult *, GError **))                          \
  X(void *, webkit_website_policies_new_with_policies, (const char *, ...))                                          \
  X(void *, webkit_web_view_get_settings, (void *))                                                                  \
  X(void, webkit_settings_set_enable_developer_extras, (void *, gboolean))                                           \
  X(void *, webkit_navigation_policy_decision_get_navigation_action, (void *))                                       \
  X(void *, webkit_navigation_action_get_request, (void *))                                                          \
  X(int, webkit_navigation_action_get_navigation_type, (void *))                                                     \
  X(const char *, webkit_uri_request_get_uri, (void *))                                                              \
  X(void, webkit_policy_decision_ignore, (void *))                                                                   \
  X(void, webkit_policy_decision_use, (void *))                                                                      \
  X(void *, webkit_response_policy_decision_get_response, (void *))                                                  \
  X(gboolean, webkit_response_policy_decision_is_mime_type_supported, (void *))                                      \
  X(const char *, webkit_uri_response_get_uri, (void *))                                                             \
  X(guint, webkit_uri_response_get_status_code, (void *))                                                            \
  X(const char *, webkit_uri_response_get_suggested_filename, (void *))                                              \
  X(SoupMessageHeaders *, webkit_uri_response_get_http_headers, (void *))                                            \
  X(void, webkit_download_set_destination, (void *, const char *)) \
  X(double, webkit_download_get_estimated_progress, (void *)) \
  X(void, webkit_policy_decision_download, (void *)) \
  X(void, webkit_download_cancel, (void *))                                                                          \
  X(void *, webkit_download_get_request, (void *))                                                                   \
  X(void *, webkit_download_get_web_view, (void *))                                                                  \
  X(GQuark, webkit_network_error_quark, (void))                                                                      \
  X(GQuark, webkit_policy_error_quark, (void))                                                                       \
  X(char *, jsc_value_to_string, (void *))

#define WK_FIELD(ret, name, args) ret(*name) args;
static struct {
  WK_FNS(WK_FIELD)
} wk;
static void (*wk_set_is_muted)(void *, gboolean);
static const char *(*wk_request_method)(void *);  // webkit_uri_request_get_http_method (2.12): where it is there
// (where this WebKitGTK has them: whether a navigation is a person's gesture's or a server's redirect's, 2.20; a
// network session's data cleared, 2.40)
static gboolean (*wk_is_user_gesture)(void *);
static gboolean (*wk_is_redirect)(void *);
static void *(*wk_session_data)(void *);
static void (*wk_data_clear)(void *, int, gint64, GCancellable *, GAsyncReadyCallback, gpointer);
// (where this WebKitGTK has them: a network session kept on the device, a page's load's progress, find in a page, the
// link the pointer is over; each 2.40 or before, looked for all the same)
static void *(*wk_session_new)(const char *, const char *);
static void *(*wk_cookie_manager)(void *);
static void (*wk_cookie_persist)(void *, const char *, int);
static void (*wk_cookie_add)(void *, void *, GCancellable *, GAsyncReadyCallback, gpointer);
static gboolean (*wk_cookie_add_finish)(void *, GAsyncResult *, GError **);
static void (*wk_cookie_delete)(void *, void *, GCancellable *, GAsyncReadyCallback, gpointer);
static gboolean (*wk_cookie_delete_finish)(void *, GAsyncResult *, GError **);
static void (*wk_cookie_get_all)(void *, GCancellable *, GAsyncReadyCallback, gpointer);
static GList *(*wk_cookie_get_all_finish)(void *, GAsyncResult *, GError **);
static void (*wk_credentials_kept)(void *, gboolean);
static gboolean (*wk_session_is_ephemeral)(void *);
enum { WK_COOKIE_STORAGE_SQLITE = 1 };
static double (*wk_progress)(void *);
static void *(*wk_find_controller)(void *);
static void (*wk_find_search)(void *, const char *, guint32, guint);
static void (*wk_find_next)(void *);
static void (*wk_find_previous)(void *);
static void (*wk_find_finish)(void *);
static gboolean (*wk_hit_is_link)(void *);
static const char *(*wk_hit_link_uri)(void *);
static GType (*wk_user_media_req_type)(void);
static void (*wk_perm_deny)(void *);
static int (*wk_dialog_get_dialog_type)(void *);
static const char *(*wk_dialog_get_message)(void *);
static const char *(*wk_dialog_prompt_get_default_text)(void *);
static void (*wk_dialog_confirm_set_confirmed)(void *, gboolean);
static void (*wk_dialog_prompt_set_text)(void *, const char *);
static void *(*wk_dialog_ref)(void *);
static void (*wk_dialog_unref)(void *);
static void (*wk_dialog_close)(void *);
static void (*wk_perm_allow)(void *);
static gboolean (*wk_um_audio)(void *);
static gboolean (*wk_um_video)(void *);
static gboolean (*wk_um_display)(void *);
static const char *(*wk_settings_get_ua)(void *);
static void (*wk_settings_set_ua)(void *, const char *);
static void *(*wk_eval_finish)(void *, GAsyncResult *, GError **);
static gboolean (*wk_jsc_is_string)(void *);
static GBytes *(*wk_jsc_to_bytes)(void *);
enum { WK_FIND_CASE_INSENSITIVE = 1 << 0, WK_FIND_BACKWARDS = 1 << 3, WK_FIND_WRAP_AROUND = 1 << 4 };
enum { WK_WEBSITE_DATA_ALL = (1 << 12) - 1 };
// (an unbridged site's network session's proxy, 2.40: unbridged_site_session)
static void *(*wk_proxy_settings_new)(const char *, const char *const *);
static void (*wk_proxy_settings_free)(void *);
static void (*wk_session_set_proxy_settings)(void *, int, void *);
enum { WK_NETWORK_PROXY_MODE_CUSTOM = 2 };
static int wk_state;  // 0 not looked for, 1 here, -1 not
static void *session;  // the views' network session (ephemeral)
static void *unbridged_session;  // the unbridged sites' (unbridged_site_session): made at the first of them
// the browsers' (kind 5): ephemeral too, one for each partition (NativeView::browser's `partition`, "" the default),
// none of another's nor of the pages' and sites'; a partition dropped (browser_drop_partition) has its data cleared
// and its session let go of: a browser opened with it after has a new one. A named partition kept on the device
// (`persistent`) has a session of its own there, in folders named by its hash (browser_kept_dirs), keyed "\n" and
// the partition (a partition has no control character in it); dropped while a browser of it is open, it keeps that
// session (cleared, one session to a folder) and its folders are deleted as the last of them closes
// (browser_deleting); else at once
static GHashTable *browser_sessions;
static GHashTable *browser_sessions_kept;
static GHashTable *browser_deleting;

static void on_scheme(void *request, gpointer data);
static void watch_downloads(void *session);

// WebKit's sandbox (bubblewrap: its web process in a user namespace with a network of its own), where the system lets a
// program make one. Where it does not (Ubuntu 24.04's AppArmor lets a user namespace be made but not its loopback set
// up; a container; no bwrap), WebKit's web process dies as it starts and WebKit takes the app down with it: its pages
// run without the sandbox there, which the log says as the first view opens. Looked at as the program starts, before
// any thread (it is said to WebKit in the environment, which nothing may change while threads read it).
static int sandbox_off;
__attribute__((constructor)) static void sandbox_here(void) {
  // (turned off before this program started, by whatever ran it: off, as WebKitGTK reads it (set to anything but "0",
  // empty included: WebProcessPoolGLib.cpp), and so said, fail-closed; "0" or unset: looked at as any other start)
  const char *off = getenv("WEBKIT_DISABLE_SANDBOX_THIS_IS_DANGEROUS");
  if (off && strcmp(off, "0") != 0) {
    sandbox_off = 1;
    return;
  }
  char *argv[] = {"bwrap", "--ro-bind", "/", "/", "--dev", "/dev", "--proc", "/proc", "--unshare-user-try",
                  "--unshare-net", "--unshare-pid", "true", NULL};
  int status = -1;
  if (g_spawn_sync(NULL, argv, NULL, G_SPAWN_SEARCH_PATH | G_SPAWN_STDOUT_TO_DEV_NULL | G_SPAWN_STDERR_TO_DEV_NULL,
                   NULL, NULL, NULL, NULL, &status, NULL) &&
      g_spawn_check_wait_status(status, NULL))
    return;
  setenv("WEBKIT_DISABLE_SANDBOX_THIS_IS_DANGEROUS", "1", 1);
  sandbox_off = 1;
}

// WebKitGTK loaded, once: whether it is here (and its site's scheme registered)
static int wk_here(void) {
  if (wk_state) return wk_state > 0;
  wk_state = -1;
  void *h = dlopen("libwebkitgtk-6.0.so.4", RTLD_NOW | RTLD_GLOBAL);
  if (!h) {
    vlog("view: no WebKitGTK 6.0 (%s): web views cannot be shown", dlerror());
    return 0;
  }
#define WK_LOAD(ret, name, args)                                       \
  if (!(*(void **)&wk.name = dlsym(h, #name))) {                       \
    vlog("view: WebKitGTK 6.0 without %s: web views cannot be shown", #name); \
    return 0;                                                          \
  }
  WK_FNS(WK_LOAD)
  *(void **)&wk_set_is_muted = dlsym(h, "webkit_web_view_set_is_muted");
  *(void **)&wk_request_method = dlsym(h, "webkit_uri_request_get_http_method");
  *(void **)&wk_is_user_gesture = dlsym(h, "webkit_navigation_action_is_user_gesture");
  *(void **)&wk_is_redirect = dlsym(h, "webkit_navigation_action_is_redirect");
  *(void **)&wk_session_data = dlsym(h, "webkit_network_session_get_website_data_manager");
  *(void **)&wk_data_clear = dlsym(h, "webkit_website_data_manager_clear");
  *(void **)&wk_session_new = dlsym(h, "webkit_network_session_new");
  *(void **)&wk_cookie_manager = dlsym(h, "webkit_network_session_get_cookie_manager");
  *(void **)&wk_cookie_persist = dlsym(h, "webkit_cookie_manager_set_persistent_storage");
  *(void **)&wk_cookie_add = dlsym(h, "webkit_cookie_manager_add_cookie");
  *(void **)&wk_cookie_add_finish = dlsym(h, "webkit_cookie_manager_add_cookie_finish");
  *(void **)&wk_cookie_delete = dlsym(h, "webkit_cookie_manager_delete_cookie");
  *(void **)&wk_cookie_delete_finish = dlsym(h, "webkit_cookie_manager_delete_cookie_finish");
  *(void **)&wk_cookie_get_all = dlsym(h, "webkit_cookie_manager_get_all_cookies");
  *(void **)&wk_cookie_get_all_finish = dlsym(h, "webkit_cookie_manager_get_all_cookies_finish");
  *(void **)&wk_credentials_kept = dlsym(h, "webkit_network_session_set_persistent_credential_storage_enabled");
  *(void **)&wk_session_is_ephemeral = dlsym(h, "webkit_network_session_is_ephemeral");
  *(void **)&wk_progress = dlsym(h, "webkit_web_view_get_estimated_load_progress");
  *(void **)&wk_find_controller = dlsym(h, "webkit_web_view_get_find_controller");
  *(void **)&wk_find_search = dlsym(h, "webkit_find_controller_search");
  *(void **)&wk_find_next = dlsym(h, "webkit_find_controller_search_next");
  *(void **)&wk_find_previous = dlsym(h, "webkit_find_controller_search_previous");
  *(void **)&wk_find_finish = dlsym(h, "webkit_find_controller_search_finish");
  *(void **)&wk_hit_is_link = dlsym(h, "webkit_hit_test_result_context_is_link");
  *(void **)&wk_hit_link_uri = dlsym(h, "webkit_hit_test_result_get_link_uri");
  *(void **)&wk_user_media_req_type = dlsym(h, "webkit_user_media_permission_request_get_type");
  *(void **)&wk_perm_deny = dlsym(h, "webkit_permission_request_deny");
  *(void **)&wk_dialog_get_dialog_type = dlsym(h, "webkit_script_dialog_get_dialog_type");
  *(void **)&wk_dialog_get_message = dlsym(h, "webkit_script_dialog_get_message");
  *(void **)&wk_dialog_prompt_get_default_text = dlsym(h, "webkit_script_dialog_prompt_get_default_text");
  *(void **)&wk_dialog_confirm_set_confirmed = dlsym(h, "webkit_script_dialog_confirm_set_confirmed");
  *(void **)&wk_dialog_prompt_set_text = dlsym(h, "webkit_script_dialog_prompt_set_text");
  *(void **)&wk_dialog_ref = dlsym(h, "webkit_script_dialog_ref");
  *(void **)&wk_dialog_unref = dlsym(h, "webkit_script_dialog_unref");
  *(void **)&wk_dialog_close = dlsym(h, "webkit_script_dialog_close");
  *(void **)&wk_perm_allow = dlsym(h, "webkit_permission_request_allow");
  *(void **)&wk_um_audio = dlsym(h, "webkit_user_media_permission_is_for_audio_device");
  *(void **)&wk_um_video = dlsym(h, "webkit_user_media_permission_is_for_video_device");
  *(void **)&wk_um_display = dlsym(h, "webkit_user_media_permission_is_for_display_device");
  *(void **)&wk_settings_get_ua = dlsym(h, "webkit_settings_get_user_agent");
  *(void **)&wk_settings_set_ua = dlsym(h, "webkit_settings_set_user_agent");
  *(void **)&wk_eval_finish = dlsym(h, "webkit_web_view_evaluate_javascript_finish");
  *(void **)&wk_jsc_is_string = dlsym(h, "jsc_value_is_string");
  *(void **)&wk_jsc_to_bytes = dlsym(h, "jsc_value_to_string_as_bytes");
  *(void **)&wk_proxy_settings_new = dlsym(h, "webkit_network_proxy_settings_new");
  *(void **)&wk_proxy_settings_free = dlsym(h, "webkit_network_proxy_settings_free");
  *(void **)&wk_session_set_proxy_settings = dlsym(h, "webkit_network_session_set_proxy_settings");
  void *ctx = wk.webkit_web_context_get_default();
  // (a WebKitGTK that says its sandbox is off: so taken, whatever turned it off)
  gboolean (*sandboxed)(void *) = NULL;
  *(void **)&sandboxed = dlsym(h, "webkit_web_context_get_sandbox_enabled");
  if (sandboxed && !sandboxed(ctx)) sandbox_off = 1;
  wk.webkit_web_context_register_uri_scheme(ctx, SITE, on_scheme, NULL, NULL);
  void *sec = wk.webkit_web_context_get_security_manager(ctx);
  // (a secure context, as https is: fetch, EventSource and the rest as a page has them on the web)
  wk.webkit_security_manager_register_uri_scheme_as_secure(sec, SITE);
  wk.webkit_security_manager_register_uri_scheme_as_cors_enabled(sec, SITE);
  session = wk.webkit_network_session_new_ephemeral();
  watch_downloads(session);
  wk_state = 1;
  vlog("view: WebKitGTK 6.0%s", sandbox_off ? ", without its sandbox (the system lets no program make one)" : "");
  return 1;
}

// ---- a site's answer's body: what the app sent so far, read by WebKit as it comes (a GInputStream whose read waits
// for more, on GIO's thread: its default asynchronous read runs this one there). The page letting it go (its read
// cancelled, the stream closed before its end) is said to the app on the main thread (body_gone). ----

typedef struct {
  GInputStream parent;
  GMutex lock;
  GCond more;
  GByteArray *data;  // sent, not read yet
  int ended;         // 1 whole, -1 broken off
  int let_go;        // the page took no more of it
  int vid, rid;      // whose
} Body;
typedef struct {
  GInputStreamClass parent;
} BodyClass;
G_DEFINE_TYPE(Body, body, G_TYPE_INPUT_STREAM)

static gboolean body_gone(gpointer ids);

// (b->lock held) the page took no more of it: said once, on the main thread
static void body_let_go(Body *b) {
  if (b->let_go || b->ended) return;
  b->let_go = 1;
  int *ids = g_new(int, 2);
  ids[0] = b->vid, ids[1] = b->rid;
  g_idle_add(body_gone, ids);
}

static void body_cancelled(GCancellable *c, gpointer data) {
  (void)c;
  Body *b = data;
  g_mutex_lock(&b->lock);
  g_cond_broadcast(&b->more);
  g_mutex_unlock(&b->lock);
}

static gssize body_read(GInputStream *s, void *buf, gsize n, GCancellable *c, GError **e) {
  Body *b = (Body *)s;
  gulong watch = c ? g_cancellable_connect(c, G_CALLBACK(body_cancelled), b, NULL) : 0;
  g_mutex_lock(&b->lock);
  while (b->data->len == 0 && !b->ended && !g_cancellable_is_cancelled(c)) g_cond_wait(&b->more, &b->lock);
  gssize got = (gssize)MIN(n, b->data->len);
  if (g_cancellable_set_error_if_cancelled(c, e)) {
    body_let_go(b);
    got = -1;
  } else if (got > 0) {
    memcpy(buf, b->data->data, (size_t)got);
    g_byte_array_remove_range(b->data, 0, (guint)got);
  } else if (b->ended < 0) {
    g_set_error_literal(e, G_IO_ERROR, G_IO_ERROR_BROKEN_PIPE, "the answer broke off");
    got = -1;
  }
  g_mutex_unlock(&b->lock);
  if (watch) g_cancellable_disconnect(c, watch);
  return got;
}

static gboolean body_close(GInputStream *s, GCancellable *c, GError **e) {
  (void)c, (void)e;
  Body *b = (Body *)s;
  g_mutex_lock(&b->lock);
  body_let_go(b);
  g_mutex_unlock(&b->lock);
  return TRUE;
}

static void body_finalize(GObject *o) {
  Body *b = (Body *)o;
  g_byte_array_unref(b->data);
  g_mutex_clear(&b->lock);
  g_cond_clear(&b->more);
  G_OBJECT_CLASS(body_parent_class)->finalize(o);
}

static void body_class_init(BodyClass *k) {
  G_INPUT_STREAM_CLASS(k)->read_fn = body_read;
  G_INPUT_STREAM_CLASS(k)->close_fn = body_close;
  G_OBJECT_CLASS(k)->finalize = body_finalize;
}

static void body_init(Body *b) {
  g_mutex_init(&b->lock);
  g_cond_init(&b->more);
  b->data = g_byte_array_new();
}

// more of it sent (and its end: 1 whole, -1 broken off): how much of it waits to be read now
static gsize body_put(Body *b, const uint8_t *p, size_t n, int end) {
  g_mutex_lock(&b->lock);
  if (!b->ended && !b->let_go) {
    if (n) g_byte_array_append(b->data, p, (guint)n);
    if (end) b->ended = end;
  }
  gsize waits = b->data->len;
  g_cond_broadcast(&b->more);
  g_mutex_unlock(&b->lock);
  return waits;
}

// ---- a view's box: where it shows (the clip), its page at its rect within it, its corners round ----

typedef struct {
  GtkWidget parent;
  GtkWidget *child;
  double w, h;               // the clip's size, points
  double px, py, pw, ph;     // the page's rect within it
  double r[4];               // its corners (top left, then round it)
  double ox, oy, cw, ch;     // the part of the page its widget is (all of it but where it is too big: band)
  // a web view's backing: its page's background colour filled at its rect under its page (what shows in the hole the
  // app paints for it till its page draws, as it resizes, as it goes from page to page), none where transparent
  GdkRGBA bg;
  int has_bg;
} Box;
typedef struct {
  GtkWidgetClass parent;
} BoxClass;
G_DEFINE_TYPE(Box, box, GTK_TYPE_WIDGET)

static void box_measure(GtkWidget *w, GtkOrientation o, int for_size, int *min, int *nat, int *min_base,
                        int *nat_base) {
  (void)for_size;
  Box *b = (Box *)w;
  *min = *nat = (int)ceil(o == GTK_ORIENTATION_HORIZONTAL ? b->w : b->h);
  *min_base = *nat_base = -1;
}

static void box_allocate(GtkWidget *w, int width, int height, int baseline) {
  (void)width, (void)height, (void)baseline;
  Box *b = (Box *)w;
  if (!b->child) return;
  graphene_point_t at = GRAPHENE_POINT_INIT((float)b->ox, (float)b->oy);
  gtk_widget_allocate(b->child, (int)ceil(b->cw), (int)ceil(b->ch), -1, gsk_transform_translate(NULL, &at));
}

static void box_snapshot(GtkWidget *w, GtkSnapshot *s) {
  Box *b = (Box *)w;
  if (!b->child) return;
  graphene_rect_t clip = GRAPHENE_RECT_INIT(0, 0, (float)b->w, (float)b->h);
  gtk_snapshot_push_clip(s, &clip);
  int round = b->r[0] > 0 || b->r[1] > 0 || b->r[2] > 0 || b->r[3] > 0;
  graphene_rect_t page = GRAPHENE_RECT_INIT((float)b->px, (float)b->py, (float)b->pw, (float)b->ph);
  if (round) {
    GskRoundedRect rr;
    graphene_size_t k[4];
    for (int i = 0; i < 4; i++) k[i] = GRAPHENE_SIZE_INIT((float)b->r[i], (float)b->r[i]);
    gsk_rounded_rect_init(&rr, &page, &k[0], &k[1], &k[2], &k[3]);
    gtk_snapshot_push_rounded_clip(s, &rr);
  }
  if (b->has_bg && b->bg.alpha > 0.f) gtk_snapshot_append_color(s, &b->bg, &page);
  gtk_widget_snapshot_child(w, b->child, s);
  if (round) gtk_snapshot_pop(s);
  gtk_snapshot_pop(s);
}

static void box_dispose(GObject *o) {
  Box *b = (Box *)o;
  g_clear_pointer(&b->child, gtk_widget_unparent);
  G_OBJECT_CLASS(box_parent_class)->dispose(o);
}

static void box_class_init(BoxClass *k) {
  GTK_WIDGET_CLASS(k)->measure = box_measure;
  GTK_WIDGET_CLASS(k)->size_allocate = box_allocate;
  GTK_WIDGET_CLASS(k)->snapshot = box_snapshot;
  G_OBJECT_CLASS(k)->dispose = box_dispose;
}

static void box_init(Box *b) { gtk_widget_set_overflow(GTK_WIDGET(b), GTK_OVERFLOW_HIDDEN); }

// ---------------------------------------------------------------------------

// One request of a site's page: what it asked, until the app has answered it whole.
typedef struct Req {
  int rid;
  void *request;  // WebKitURISchemeRequest, a reference held
  GBytes *body;   // the request's
  int headed, slow;
  Body *answer;  // its body as the app sends it, once headed
  struct Req *next;
} Req;

typedef struct View {
  int vid, kind;
  // the window of the run it is in (linux_app.c: the windows of one run; 0 the first): the one in place as it was
  // opened, then the one in place as it is placed (a view a window's frames place goes there); -1, its window closed
  // (hidden, under none, till the app closes it)
  int wid;
  double x, y, w, h, cx0, cy0, cx1, cy1;
  double r[4];  // its corners (top left, then round it)
  int shown, placed, muted, held, user_muted;
  double band_x, band_y, zoom;  // where its widget's part of a page too big for one begins (device pixels); its zoom
  int loaded, failed, told, loading, there, load_broke;
  // opened before the run's first frame was drawn (the app's first tree): its web view made only once that frame is
  // done (mb_views_after_first_frame), so the window is shown and drawn first; its start, background and scripts the
  // app gives meanwhile kept for it
  int make_after_frame;
  // how it stands (mb_host_view_info) as the app was last told, and whether it ever was (mb_views_tell)
  double stood[10];
  int stood_state, stood_told;
  char *html;  // a page's
  int html_len;
  int needs_tap;  // a page's: nothing in it sounds before a person's tap (NativeView::page's `media_needs_tap`)
  char *start;  // a site's first path; a browser's first address
  char *error;  // a browser's (kind 5): why its last page did not load (NULL none), its kind as told, and the address
  const char *error_kind;  // it is about
  char *error_url;
  // a browser's (kind 5): the address of the document on screen (settle_address, its only writer; NULL before the first
  // commit), whether WebKit's address is that document's while it still loads (from its commit till another navigation
  // starts), and whether a load the app asked for has not started yet (WebKit's address is that load's meanwhile)
  char *committed;
  int owns_address, load_asked;
  char *icon;   // a browser's (kind 5): validated http(s) favicon URL (NULL none)
  unsigned int icon_gen;
  // a browser's partition (its network session's: browser_session_of) and the zones it leaves by (leave_zones)
  char *partition;
  char **zones;
  size_t n_zones;
  // what else it asked (browser_settings.h's mb_browser_opts: its partition kept on the device, its new windows and
  // the links hovered told to the app, its background); what it was last asked to find (NULL none) and the link last
  // told as hovered (NULL none)
  mb_browser_opts opts;
  GList *transfers;
  int transfer_seq;
  int unbridged;
  char *find;
  char *hovered;
  GtkWidget *web;  // WebKitWebView
  Box *box;
  int dialog_seq, n_dialogs, dialog_ids[64];
  void *dialogs[64];
  // a site's media capture permission requests delegated to the app (`media_ask`: opts.media_ask): pending ones, each
  // a WebKitPermissionRequest held (a reference of its own) till answered (view_tell 10), withdrawn or closed
  int media_seq, n_media;
  int media_id[64];
  void *media_req[64];
  // a page's and a site's: when a person's own input last reached it (g_get_monotonic_time, ms: a mouse button, touch
  // or key pressed on it, as GTK hands it), never a page script's; told with each `said` as its age (`input_age_ms`),
  // and which one it was (one more each time) with a new window's address
  double last_input_ms;
  int has_input;
  gint64 input_seq;
  // a site's: what it said (JSON, oldest first), its requests waiting on the app
  GQueue said;
  Req *reqs;
  int next_req;
  double backlog;  // the app's setting (view_tell 3): how much of an answer may wait to be read
  // the scripts the app sent (view_tell 1), waiting for the page there; who takes the mouse on it (view_tell 2);
  // where the app draws what takes a press over it (view_tell 4: x0 y0 x1 y1 …, points)
  GPtrArray *scripts;
  char audio_tok[40];
  // a browser's opt-in bridge (NativeView::browser's `said` / `preload`): its preload script (malloc'd by
  // browser_settings.h, NULL none) and the token its main frame's invarHost.post sends with each word (bridge_tok: none
  // of its iframes have it, so that none of their words is told as its main frame's)
  char *preload;
  char bridge_tok[40];
  // Independent of page scripts and their readiness. The token goes only to the main frame in this world.
  // What waits in iso_scripts runs once the document on screen takes it (iso_there: that document said something, or its
  // load is over) and nothing may take that document away any more: what the app asked for, to iso_want, that the page's
  // process has not answered (iso_asked: the answers still to come, iso_ask the last question's number); that let go on,
  // to iso_let_to, and still to start (iso_let: its timer; iso_let_on: one has started since); one that has started
  // (iso_going). iso_stopping: a stop is what it asked for.
  GPtrArray *iso_scripts;
  char *iso_preload;
  char iso_tok[40];
  int iso_there, iso_has_doc, iso_asked, iso_going, iso_stopping, iso_let_on;
  unsigned int iso_ask;
  char *iso_want, *iso_let_to;
  guint iso_let;
  char iso_doc_tok[48];
  char iso_leaving_tok[48];
  char iso_retired_toks[32][48];
  int iso_retired_head;
  char touch[16];
  GArray *covers;
  // a page grabbed (PNG; still_state 1 grabbing, 2 here, -1 failed; op 23 cancels by bumping grab_gen)
  GBytes *still;
  int still_state;
  unsigned int grab_gen;
  struct View *next;  // as they are stacked: the last opened (or raised: view_tell 5) on top
} View;

static View *views;
static int next_vid;
static GQueue told, grabs;  // (id, state) pairs for the app (mb_views_tell), as GINT_TO_POINTER(id), (state)

static View *find(int vid) {
  for (View *v = views; v; v = v->next)
    if (v->vid == vid) return v;
  return NULL;
}

static View *of_web(void *web) {
  for (View *v = views; v; v = v->next)
    if ((void *)v->web == web) return v;
  return NULL;
}

// (kind 1: the video players, GStreamer's)
#include "linux_player.h"

// Its state for the app (host_native.pion's set_outside, kind 2): 1 ready (a page loaded), -1 failed, 0 waiting on the
// app now (a site's request): told between frames (mb_views_tell).
static void outside(View *v, int state) {
  g_queue_push_tail(&told, GINT_TO_POINTER(v->vid));
  g_queue_push_tail(&told, GINT_TO_POINTER(state));
  vlog("view %d: told %d", v->vid, state);
  mb_app_outside_frame();
}

static void tell(View *v, int state) {
  if (v->told && state > 0) return;
  v->told = state > 0;
  outside(v, state);
}

static void fail(View *v, const char *why) {
  if (v->loaded || v->failed) return;
  v->failed = 1;
  v->loading = 0;
  vlog("view %d: failed: %s", v->vid, why);
  tell(v, -1);
}

static void say(View *v, GString *e) {
  g_queue_push_tail(&v->said, g_string_free(e, FALSE));
  // (the page's, not the app's: taken as a frame begins, built where no window is on the screen too, linux.h)
  mb_app_outside_frame();
}

// a JSON string's text, quoted
static void jquote_n(GString *o, const char *s, size_t len) {
  g_string_append_c(o, '"');
  for (size_t i = 0; i < len; i++, s++) {
    unsigned char c = (unsigned char)*s;
    if (c == '"' || c == '\\') g_string_append_c(o, '\\'), g_string_append_c(o, (char)c);
    else if (c < 0x20) g_string_append_printf(o, "\\u%04x", c);
    else g_string_append_c(o, (char)c);
  }
  g_string_append_c(o, '"');
}

static void jquote(GString *o, const char *s) { jquote_n(o, s, s ? strlen(s) : 0); }

static char *utf8(moonbit_string_t s) {
  return g_utf16_to_utf8((const gunichar2 *)s, Moonbit_array_length(s), NULL, NULL, NULL);
}

void mb_host_set_site_name(moonbit_string_t name) {
  char *n = utf8(name);
  if (n && *n) {
    site_scheme = g_strconcat(n, "-preview", NULL);
    site_root = g_strconcat(site_scheme, "://svc", NULL);
  }
  g_free(n);
}

static moonbit_string_t mstr(const char *s) {
  glong n = 0;
  gunichar2 *u = g_utf8_to_utf16(s ? s : "", -1, NULL, &n, NULL);
  moonbit_string_t out = moonbit_make_string_raw((int32_t)n);
  if (n) memcpy(out, u, (size_t)n * 2);
  g_free(u);
  return out;
}

// the path (with its query) of a site's URI; NULL when it is not one of its
static char *path_of(const char *uri) {
  size_t n = strlen(SITE_ROOT);
  if (!uri || g_ascii_strncasecmp(uri, SITE_ROOT, n) != 0) return NULL;
  const char *p = uri + n;
  if (*p && *p != '/' && *p != '?' && *p != '#') return NULL;
  GString *out = g_string_new(*p == '/' ? "" : "/");
  g_string_append(out, p);
  char *hash = strchr(out->str, '#');
  if (hash) g_string_truncate(out, (gsize)(hash - out->str));
  return g_string_free(out, FALSE);
}

// The most a view's widget is across, device pixels: what every GL takes as one texture, and cairo (a widget bigger is
// drawn by neither: GTK aborts).
#define MAX_PX 8192

// Along one axis, a page from p0 to p1 seen from v0 to v1 (device pixels): where the part of it its widget shows begins
// when it is too big for one (MAX_PX of it: what is seen and as much around it), kept while what is seen stays in it.
static double band(double p0, double p1, double v0, double v1, double was) {
  if (p1 - p0 <= MAX_PX) return 0;
  double off = was;
  if (v1 > v0 && (v0 - p0 < off || v1 - p0 > off + MAX_PX)) off = round((v0 + v1) / 2 - p0 - MAX_PX / 2.0);
  return fmin(fmax(off, 0), p1 - p0 - MAX_PX);
}

// A page too big for one widget scrolled to the part its widget shows (its CSS pixels: points over its zoom). Its
// part is moved only as what is seen leaves it, and shows the page there once the page has scrolled (a frame after).
static void scroll_band(View *v) {
  if (!v->web || !v->there || (v->band_x == 0 && v->band_y == 0)) return;
  double s = mb_app_scale() > 0 ? mb_app_scale() : 1, z = (v->kind == 3 || v->kind == 5) && v->zoom > 0 ? v->zoom : 1;
  char js[96];
  g_snprintf(js, sizeof js, "window.scrollTo(%.1f,%.1f)", v->band_x / s / z, v->band_y / s / z);
  wk.webkit_web_view_evaluate_javascript(v->web, js, -1, NULL, NULL, NULL, NULL, NULL);
}

// Taken to the window in place where it is in another (a window's frames placing it: the app's tree draws it there now):
// its box off that window's GtkFixed and onto this one's, over the views there.
static void moved_here(View *v) {
  int wid = mb_app_wid();
  if (v->wid == wid || !v->box || !mb_app_under_of(wid)) return;
  GtkWidget *was = mb_app_under_of(v->wid);
  if (was) {
    g_object_ref(v->box);
    gtk_fixed_remove(GTK_FIXED(was), GTK_WIDGET(v->box));
  }
  vlog("view %d: to window %d from %d", v->vid, wid, v->wid);
  v->wid = wid;
  gtk_fixed_put(GTK_FIXED(mb_app_under_of(wid)), GTK_WIDGET(v->box), 0, 0);
  // (the reference it was held by off any window: GtkFixed holds it now)
  g_object_unref(v->box);
}

static void eval_page_audio(View *v, const char *mode) {
  if (!v || !v->web || !v->audio_tok[0]) return;
  char *js = g_strdup_printf("window.__invarAudio&&window.__invarAudio('%s','%s')", mode, v->audio_tok);
  wk.webkit_web_view_evaluate_javascript(v->web, js, -1, NULL, NULL, NULL, NULL, NULL);
  g_free(js);
}

// Whether the app has the view put away: not placed yet, placed with nothing of it shown, or its window closed. That
// alone quiets a page: one only out of sight with its window (minimized, hidden) plays on, as a browser's does, WebKitGTK
// seeing by itself that its widget is not on the screen.
static int put_away(const View *v) {
  return v->wid < 0 || !v->placed || !v->shown || !(v->cx1 > v->cx0 && v->cy1 > v->cy0);
}

// Muted by the app (`muted`, `set_muted`) or put away: nothing of it heard. Put away, its page's own audio stopped too;
// the app's mute alone leaves that running. A page that needs a tap to sound is muted till a person's first press as well:
// WebKitGTK lets a <video> begin while it does not know yet that it has sound, and pauses it as it learns so, some ms of it
// played by then now and then.
static void sync_audio(View *v) {
  if (!v || !v->web) return;
  int held = put_away(v), mute = held || v->user_muted || (v->needs_tap && !v->has_input);
  if (v->muted != mute) {
    v->muted = mute;
    if (wk_set_is_muted) wk_set_is_muted(v->web, mute ? TRUE : FALSE);
  }
  if (v->held != held) {
    v->held = held;
    if (v->there) eval_page_audio(v, held ? "suspend" : v->needs_tap && !v->has_input ? "unheard" : "resume");
  }
}

// Placed as it was last told: its box at the clip (its edges on device pixels), its page at its rect within it,
// hidden while it is not shown.
static void apply_place(View *v) {
  if (!v->box) return;
  // (a window's scale is its own: a view in another than the one in place is placed as it is taken there)
  if (v->wid != mb_app_wid()) return;
  double s = mb_app_scale();
  if (s <= 0) s = 1;
  double bx = round(v->cx0 * s), by = round(v->cy0 * s);
  double bw = v->shown ? fmax(0, round(v->cx1 * s) - bx) : 0, bh = v->shown ? fmax(0, round(v->cy1 * s) - by) : 0;
  // its page's edges each on the device pixel nearest it (right minus left, not its width rounded: that can land a
  // pixel off the hole's edge)
  double px0 = round(v->x * s), py0 = round(v->y * s);
  double pw = fmax(0, round((v->x + fmax(0, v->w)) * s) - px0), ph = fmax(0, round((v->y + fmax(0, v->h)) * s) - py0);
  Box *b = v->box;
  b->w = bw / s, b->h = bh / s;
  b->px = (px0 - bx) / s, b->py = (py0 - by) / s, b->pw = pw / s, b->ph = ph / s;
  for (int i = 0; i < 4; i++) b->r[i] = fabs(v->r[i]);
  // (a page too big for one widget: the part of it seen and around it, the page scrolled to it)
  if (v->shown) {
    double ox = band(px0, px0 + pw, fmax(bx, px0), fmin(bx + bw, px0 + pw), v->band_x);
    double oy = band(py0, py0 + ph, fmax(by, py0), fmin(by + bh, py0 + ph), v->band_y);
    if (ox != v->band_x || oy != v->band_y) {
      v->band_x = ox, v->band_y = oy;
      scroll_band(v);
    }
  }
  b->ox = (px0 + v->band_x - bx) / s, b->oy = (py0 + v->band_y - by) / s;
  b->cw = fmin(pw, MAX_PX) / s, b->ch = fmin(ph, MAX_PX) / s;
  int vis = v->shown && bw > 0 && bh > 0;
  gtk_fixed_move(GTK_FIXED(mb_app_under_of(v->wid)), GTK_WIDGET(b), bx / s, by / s);
  gtk_widget_set_visible(GTK_WIDGET(b), vis);
  sync_audio(v);
  gtk_widget_queue_resize(GTK_WIDGET(b));
  // where it is now, in device pixels (scripts/host_contract.sh HOST views compares it with VIEWTOLD)
  if (v->shown)
    vlog("VIEWAT %d %.4f %.4f %.4f %.4f %.4f %.4f %.4f %.4f %.4f %.4f %.4f %.4f %.4f", v->vid, px0, py0, pw, ph, bx, by,
         bx + bw, by + bh, fmax(fmax(b->r[0], b->r[1]), fmax(b->r[2], b->r[3])) * s, b->r[0] * s, b->r[1] * s,
         b->r[2] * s, b->r[3] * s);
}

// ---- a site's requests, answered by the app ----

static void respond(void *request, int status, const char *type, const void *data, size_t n) {
  GInputStream *in = g_memory_input_stream_new_from_data(g_memdup2(data, n), (gssize)n, g_free);
  void *r = wk.webkit_uri_scheme_response_new(in, (gint64)n);
  wk.webkit_uri_scheme_response_set_status(r, (guint)status, NULL);
  wk.webkit_uri_scheme_response_set_content_type(r, type);
  wk.webkit_uri_scheme_request_finish_with_response(request, r);
  g_object_unref(r);
  g_object_unref(in);
}

static Req *req_of(View *v, int rid, int unlink);
static void req_free(Req *q);

// {"slow": rid}, {"gone": rid}: the app's to answer (native.pion: its words, or the request let go)
static void say_req(View *v, const char *what, int rid) {
  GString *e = g_string_new(NULL);
  g_string_printf(e, "{\"%s\":%d}", what, rid);
  say(v, e);
}

// the page let an answer go (it reads no more of it): said, and the request let go of here too
static gboolean body_gone(gpointer ids) {
  int *id = ids;
  View *v = find(id[0]);
  Req *q = req_of(v, id[1], 1);
  if (q) {
    say_req(v, "gone", q->rid);
    req_free(q);
  }
  g_free(ids);
  return G_SOURCE_REMOVE;
}

static void on_scheme(void *request, gpointer data) {
  (void)data;
  View *v = of_web(wk.webkit_uri_scheme_request_get_web_view(request));
  if (!v || v->kind != 3) {
    GError *e = g_error_new_literal(G_IO_ERROR, G_IO_ERROR_CANCELLED, "no site here");
    wk.webkit_uri_scheme_request_finish_error(request, e);
    g_error_free(e);
    return;
  }
  Req *q = g_new0(Req, 1);
  q->rid = ++v->next_req;
  q->request = g_object_ref(request);
  GByteArray *body = g_byte_array_new();
  GInputStream *in = wk.webkit_uri_scheme_request_get_http_body(request);
  if (in) {
    uint8_t buf[16384];
    gssize n;
    while ((n = g_input_stream_read(in, buf, sizeof buf, NULL, NULL)) > 0) g_byte_array_append(body, buf, (guint)n);
    g_object_unref(in);
  }
  q->body = g_byte_array_free_to_bytes(body);
  const char *method = wk.webkit_uri_scheme_request_get_http_method(request);
  char *path = path_of(wk.webkit_uri_scheme_request_get_uri(request));
  GString *e = g_string_new(NULL);
  g_string_append_printf(e, "{\"req\":%d,\"method\":", q->rid);
  jquote(e, method ? method : "GET");
  g_string_append(e, ",\"path\":");
  jquote(e, path ? path : "/");
  g_free(path);
  g_string_append(e, ",\"headers\":[");
  int page = 0, first = 1;
  SoupMessageHeaders *hs = wk.webkit_uri_scheme_request_get_http_headers(request);
  const MbSoupApi *soup = hs ? mb_soup_load() : NULL;
  if (hs && soup) {
    MbSoupMessageHeadersIter it;
    const char *k, *val;
    soup->soup_message_headers_iter_init(&it, hs);
    while (soup->soup_message_headers_iter_next(&it, &k, &val)) {
      if (!first) g_string_append_c(e, ',');
      first = 0;
      g_string_append_c(e, '[');
      jquote(e, k);
      g_string_append_c(e, ',');
      jquote(e, val);
      g_string_append_c(e, ']');
      if (!g_ascii_strcasecmp(k, "Accept") && !g_ascii_strncasecmp(val, "text/html", 9)) page = 1;
    }
  }
  g_string_append_printf(e, "],\"page\":%s}", page ? "true" : "false");
  q->next = v->reqs;
  v->reqs = q;
  say(v, e);
  // the site waits on the app's answer now
  outside(v, 0);
}

static double v_backlog(int vid) {
  View *v = find(vid);
  return v ? v->backlog : 0;
}

static Req *req_of(View *v, int rid, int unlink) {
  for (Req **p = v ? &v->reqs : NULL; p && *p; p = &(*p)->next)
    if ((*p)->rid == rid) {
      Req *q = *p;
      if (unlink) *p = q->next;
      return q;
    }
  return NULL;
}

static void req_free(Req *q) {
  if (q->answer) g_object_unref(q->answer);
  g_object_unref(q->request);
  g_bytes_unref(q->body);
  g_free(q);
}

// ---- making it ----

// What waits for the page runs, once it is there.
static void run_scripts(View *v) {
  if (!v->there || !v->web || v->unbridged) return;
  for (guint i = 0; i < v->scripts->len; i++)
    wk.webkit_web_view_evaluate_javascript(v->web, g_ptr_array_index(v->scripts, i), -1, NULL, NULL, NULL, NULL, NULL);
  g_ptr_array_set_size(v->scripts, 0);
}

// Whether what is on screen in a browser may still be taken away (its isolated scripts wait meanwhile).
static int iso_leaves(const View *v) { return v->iso_asked || v->iso_let || v->iso_going; }

static void run_iso_scripts(View *v) {
  if (!v->iso_there || !v->iso_scripts || !v->web || iso_leaves(v)) return;
  for (guint i = 0; i < v->iso_scripts->len; i++)
    wk.webkit_web_view_evaluate_javascript(v->web, g_ptr_array_index(v->iso_scripts, i), -1, "invar-app", NULL, NULL, NULL, NULL);
  g_ptr_array_set_size(v->iso_scripts, 0);
}

static int iso_token_retired(const View *v, const char *tok) {
  if (!tok || !*tok) return 0;
  for (int i = 0; i < 32; i++)
    if (v->iso_retired_toks[i][0] && !strcmp(v->iso_retired_toks[i], tok)) return 1;
  return 0;
}

static void iso_retire_token(View *v, const char *tok) {
  if (!tok || !*tok || iso_token_retired(v, tok)) return;
  g_strlcpy(v->iso_retired_toks[v->iso_retired_head], tok, sizeof v->iso_retired_toks[0]);
  v->iso_retired_head = (v->iso_retired_head + 1) % 32;
}

// Nothing loads, as WebKit says it: with nothing left to take the document on screen away its own load is over too.
static void iso_rest(View *v) {
  if (!v->iso_scripts || !v->web || iso_leaves(v) || wk.webkit_web_view_is_loading(v->web)) return;
  if (v->iso_has_doc) v->iso_there = 1;
  run_iso_scripts(v);
}

static void iso_let_end(View *v) {
  if (v->iso_let) g_source_remove(v->iso_let);
  v->iso_let = v->iso_let_on = 0;
}

static void iso_asks_page(View *v, int answers);

typedef struct { int vid; unsigned int ask; } IsoAsk;

static void on_iso_answered(GObject *web, GAsyncResult *res, gpointer data) {
  IsoAsk *a = data;
  void *value = wk_eval_finish ? wk_eval_finish(web, res, NULL) : NULL;
  if (value) g_object_unref(value);
  View *v = find(a->vid);
  if (v && v->web && G_OBJECT(v->web) == web && v->iso_asked && v->iso_ask == a->ask) {
    if (--v->iso_asked) {
      iso_asks_page(v, v->iso_asked);
    } else {
      // (stopped: the document's own load is over, whatever WebKit says: of a load stopped before it started it says for
      // ever that it loads)
      if (v->iso_stopping && v->iso_has_doc) v->iso_there = 1;
      v->iso_stopping = 0;
      iso_rest(v);
      run_iso_scripts(v);
    }
  }
  g_free(a);
}

// WebKit does not say so when nothing comes of what the app asked for (a place in the same document, a load replaced or
// stopped before it started), and says that nothing loads while the next one is still to start. So the page's own process
// is asked something: it answers after all it was handed before, and by then that was let go on (iso_lets), has started
// (on_load) or comes to nothing. A step of the history needs two answers: that process asks WebKit's own leave first.
static void iso_asks_page(View *v, int answers) {
  if (v->iso_asked < answers) v->iso_asked = answers;
  IsoAsk *a = g_new(IsoAsk, 1);
  *a = (IsoAsk){v->vid, ++v->iso_ask};
  wk.webkit_web_view_evaluate_javascript(v->web, "0", -1, "invar-app", NULL, NULL, on_iso_answered, a);
}

// The app, or the host, just had WebKit load or reload ('l'), take a step of its history ('h') or stop ('s').
static void iso_asks(View *v, char what) {
  if (v->kind != 5 || !v->iso_scripts || !v->web) return;
  v->iso_stopping = what == 's';
  if (what != 'h') iso_let_end(v);  // (what was let go on is replaced or stopped; a step inside the document does neither)
  g_free(v->iso_want);
  v->iso_want = g_strdup(wk.webkit_web_view_get_uri(v->web));
  iso_asks_page(v, what == 'h' ? 2 : 1);
}

// Whether a navigation of WebKit's kind `nav` (no reload) from `cur` to `u` stays in the document: a fragment of it, but
// for a load of the very same address (a step of the history to it is none).
static int iso_same_doc(const char *cur, const char *u, int nav) {
  size_t n = strcspn(u, "#");
  if (!cur || !u[n] || strcspn(cur, "#") != n || memcmp(cur, u, n)) return 0;
  return nav == WK_NAV_BACK_FORWARD || strcmp(cur, u);
}

// One let go on came to nothing, or never started: is there anything else? (what replaced it starts in the same turn, or
// was let go on since)
static void iso_asks_again(View *v) {
  if (v->iso_scripts && v->web && !v->iso_asked) iso_asks_page(v, 1);
}

static gboolean on_iso_let_late(gpointer data) {
  View *v = find(GPOINTER_TO_INT(data));
  if (!v) return G_SOURCE_REMOVE;
  if (!v->iso_let_on) vlog("view %d: a navigation let go on never started", v->vid);
  v->iso_let = v->iso_let_on = 0;
  iso_asks_again(v);
  return G_SOURCE_REMOVE;
}

static void settle_address(View *v);

// A navigation to `u`, of WebKit's kind `nav`, let go on. If it is what the app asked for and no place in the document, it
// starts yet: that may take a while (a process made for another site), WebKit saying meanwhile that nothing loads.
static void iso_lets(View *v, const char *u, int nav) {
  if (!v->iso_asked || v->iso_stopping) return;
  settle_address(v);  // (the page may have moved since the app asked)
  // (a reload is told by its kind: asked for beside another load, WebKit gives that one's address)
  if (nav != WK_NAV_RELOAD && (g_strcmp0(u, v->iso_want) || iso_same_doc(v->committed, u, nav))) return;
  iso_let_end(v);
  v->iso_let = g_timeout_add(5000, on_iso_let_late, GINT_TO_POINTER(v->vid));
  g_free(v->iso_let_to);
  v->iso_let_to = g_strdup(u);
}

// A main frame's load started: the document on screen is the one it leaves.
static void iso_starts(View *v) {
  if (!v->iso_scripts) return;
  if (v->iso_let) v->iso_let_on = 1, v->iso_asked = 0;  // (what the app asked for, or one before it: iso_stays)
  v->iso_going = 1;
  if (v->iso_doc_tok[0] && !v->iso_leaving_tok[0])
    g_strlcpy(v->iso_leaving_tok, v->iso_doc_tok, sizeof v->iso_leaving_tok);
}

// ... and came to nothing: that document stays. (One to another address, cancelled, is one that what the app asked for
// since took the place of: that is still to start, a while later for another site's.)
static void iso_stays(View *v, const char *uri, int cancelled) {
  if (v->iso_let_on && (!cancelled || !g_strcmp0(uri, v->iso_let_to))) iso_let_end(v);
  v->iso_let_on = v->iso_going = 0;
  v->iso_leaving_tok[0] = 0;
  iso_asks_again(v);
}

// ... or to a new document.
static void iso_commits(View *v) {
  if (v->iso_let_on) iso_let_end(v);
  iso_retire_token(v, v->iso_leaving_tok);
  if (!strcmp(v->iso_doc_tok, v->iso_leaving_tok)) v->iso_doc_tok[0] = 0;
  v->iso_leaving_tok[0] = 0;
  v->iso_has_doc = 1;
  v->iso_there = v->iso_going = 0;
}

// How long ago a person's own input last reached `v`, ms (last_input_ms): none of a script's counted; -1 none yet.
static double input_age(const View *v) {
  return v->has_input ? fmax(0, (double)g_get_monotonic_time() / 1000.0 - v->last_input_ms) : -1;
}

// the page's way to the app (invarHost.post): its own messages, nothing else of the app's. A bridged browser's (kind 5):
// only what its main frame's invarHost.post sent (its token first: WebKitGTK 6.0's script messages say not which frame
// sent them, and every frame of the page can reach the handler), told with `main_frame` true and origin "null":
// WebKitGTK 6.0 gives a script message no frame nor security origin of the document that sent it, and the web view's
// address (webkit_web_view_get_uri) is already the next page's from WEBKIT_LOAD_STARTED on (and a cross-site process
// swap with it) while the old document may still post: no origin can be told without a guess, so none is (fail-closed,
// as an opaque origin). Anything else (an iframe's, a script's of its own straight to the handler) dropped.
static void post_word(View *v, const char *text, size_t n, int isolated) {
  if (v->kind == 5) {
    const char *token = isolated ? v->iso_tok : v->bridge_tok;
    size_t tn = strlen(token);
    if (!(isolated ? v->opts.isolated_bridge : v->opts.bridge) || !tn || n < tn || memcmp(text, token, tn)) return;
    text += tn;
    n -= tn;
  }
  if (isolated) {
    if (n < 4) return;
    char kind = text[0];
    if (kind != 'H' && kind != 'A' && kind != 'P') return;
    const char *body = text + 1;
    size_t rem = n - 1;
    const char *c1 = memchr(body, ':', rem);
    if (!c1 || c1 == body) return;
    size_t after1 = rem - (size_t)(c1 + 1 - body);
    const char *c2 = memchr(c1 + 1, ':', after1);
    if (!c2 || c2 == c1 + 1) return;
    size_t tok_len = (size_t)(c2 - body);
    if (tok_len == 0 || tok_len >= sizeof v->iso_doc_tok) return;
    char doc_tok[48];
    memcpy(doc_tok, body, tok_len);
    doc_tok[tok_len] = 0;
    const char *payload = c2 + 1;
    size_t payload_len = n - (size_t)(payload - text);
    int retired = iso_token_retired(v, doc_tok) ||
                  (v->iso_leaving_tok[0] && strcmp(doc_tok, v->iso_leaving_tok) == 0);
    if (kind == 'H') {
      if (!retired) g_strlcpy(v->iso_doc_tok, doc_tok, sizeof v->iso_doc_tok);
      return;
    }
    GString *e = g_string_new("{\"isolated_said\":");
    jquote_n(e, payload, payload_len);
    g_string_append(e, ",\"origin\":\"null\",\"main_frame\":true");
    g_string_append_printf(e, ",\"input_age_ms\":%.0f}", input_age(v));
    say(v, e);
    if (kind == 'A' && !retired && v->iso_doc_tok[0] && strcmp(doc_tok, v->iso_doc_tok) == 0) {
      v->iso_has_doc = 1;
      v->iso_there = 1;
      run_iso_scripts(v);
    }
    return;
  }
  GString *e = g_string_new("{\"said\":");
  jquote_n(e, text, n);
  if (v->kind == 5) g_string_append(e, ",\"origin\":\"null\",\"main_frame\":true");
  g_string_append_printf(e, ",\"input_age_ms\":%.0f}", input_age(v));
  say(v, e);
  int first = !v->there;
  v->there = 1;
  if (first && v->held && v->web) {
    eval_page_audio(v, "suspend");
  }
  run_scripts(v);
}

static void on_said(void *ucm, void *value, gpointer data) {
  (void)ucm;
  View *v = find(GPOINTER_TO_INT(data));
  if (!v) return;
  char *text = wk.jsc_value_to_string(value);
  post_word(v, text, text ? strlen(text) : 0, 0);
  g_free(text);
}

static void on_iso_said(void *ucm, void *value, gpointer data) {
  (void)ucm;
  View *v = find(GPOINTER_TO_INT(data));
  if (!v || v->kind != 5 || !v->opts.isolated_bridge || !wk_jsc_to_bytes) return;
  GBytes *bytes = wk_jsc_to_bytes(value);
  if (!bytes) return;
  gsize n = 0;
  const char *text = g_bytes_get_data(bytes, &n);
  post_word(v, text, n, 1);
  g_bytes_unref(bytes);
}

// a browser's link left by (not followed), said to the app with whether a person's gesture set it off; its address
// not logged (the open web's: a query may carry a token)
static void leave_by(View *v, const char *u, int gesture) {
  if (!*u) return;
  GString *e = g_string_new("{\"leave\":");
  jquote(e, u);
  g_string_append(e, gesture ? ",\"gesture\":true}" : ",\"gesture\":false}");
  say(v, e);
  vlog("view %d: browser left by a link%s", v->vid, gesture ? " (gesture)" : "");
}

// whether the http(s) address `u` is in one of browser `v`'s zones (leave_zones)
static int in_zones(View *v, const char *u) {
  return v->n_zones > 0 && mb_url_in_zones(u, (const char *const *)v->zones, v->n_zones);
}

// Whether the authority `a` (`n` bytes: what is between an address's // and its path, query or fragment) is a host and
// maybe a port: a host not empty (a name, an IPv4 address or an IPv6 one in brackets), a port all digits; a user or
// password before an @ in it taken only where `user_ok`.
static int authority_ok(const char *a, size_t n, int user_ok) {
  const char *at = memchr(a, '@', n);
  if (at) {
    if (!user_ok) return 0;
    const char *last = at;
    for (const char *p = at; p && p < a + n; p = memchr(p + 1, '@', (size_t)(a + n - p - 1))) last = p;
    n -= (size_t)(last + 1 - a);
    a = last + 1;
  }
  if (!n) return 0;
  size_t host_end = n;
  if (a[0] == '[') {
    const char *close = memchr(a, ']', n);
    if (!close || close < a + 2) return 0;
    host_end = (size_t)(close + 1 - a);
    if (host_end < n && a[host_end] != ':') return 0;
  } else {
    // (its port after its host's first colon: a name or an IPv4 address has none in it)
    for (size_t i = 0; i < n && host_end == n; i++)
      if (a[i] == ':') host_end = i;
    if (host_end == 0) return 0;
    for (size_t i = 0; i < host_end; i++)
      if (a[i] == '[' || a[i] == ']') return 0;
  }
  for (size_t i = host_end + 1; i < n; i++)
    if (!g_ascii_isdigit(a[i])) return 0;
  return 1;
}

// What a browser's (kind 5) page does going to `u`: 'g' go (an http(s) address with a host, about:blank, a frame's
// about:srcdoc), 'f' the device's files (stopped everywhere), 's' stopped (javascript:, data:, blob:, other about:,
// anything malformed), 'l' another scheme, told to the app as a link left by, not followed. `user_ok`: whether an
// address with a user or password in it may go (the page's own links: yes; the app's: no).
static char browser_rule_of(const char *u, int user_ok) {
  if (!u || !*u) return 's';
  const char *colon = strchr(u, ':');
  if (!colon || colon == u) return 's';
  size_t n = (size_t)(colon - u);
  for (size_t i = 0; i < n; i++)
    if (!g_ascii_isalnum(u[i]) && u[i] != '+' && u[i] != '-' && u[i] != '.') return 's';
  if ((n == 4 && !g_ascii_strncasecmp(u, "http", 4)) || (n == 5 && !g_ascii_strncasecmp(u, "https", 5))) {
    if (strncmp(colon, "://", 3) || strpbrk(u, " \\\t\r\n")) return 's';
    const char *h = colon + 3;
    size_t an = strcspn(h, "/?#");
    return authority_ok(h, an, user_ok) ? 'g' : 's';
  }
  if (n == 5 && !g_ascii_strncasecmp(u, "about", 5))
    return !g_ascii_strcasecmp(u, "about:blank") || !g_ascii_strcasecmp(u, "about:srcdoc") ? 'g' : 's';
  if (n == 4 && !g_ascii_strncasecmp(u, "file", 4)) return 'f';
  if ((n == 10 && !g_ascii_strncasecmp(u, "javascript", 10)) || (n == 4 && !g_ascii_strncasecmp(u, "data", 4)) ||
      (n == 4 && !g_ascii_strncasecmp(u, "blob", 4)))
    return 's';
  return 'l';
}

static char browser_rule(const char *u) { return browser_rule_of(u, 1); }

// whether `u` is one a browser may be sent to by the app (view_open, view_site_load): http(s) only, no user in it
static int browser_addr_ok(const char *u) {
  return u && browser_rule_of(u, 0) == 'g' && g_ascii_strncasecmp(u, "about:", 6);
}

// Why a browser's page is not there (NULL: it is), its kind and the address that is about: `url`, or where none is given
// the page it had, else the first it was to have.
static void set_error_of(View *v, const char *why, const char *kind, const char *url) {
  g_free(v->error);
  g_free(v->error_url);
  v->error = why && *why ? g_strdup(why) : NULL;
  v->error_kind = v->error ? kind : NULL;
  v->error_url = v->error ? g_strdup(url && *url ? url : v->committed ? v->committed : v->start) : NULL;
  mb_host_request_frame();
}

static void set_error(View *v, const char *why, const char *url) { set_error_of(v, why, "load_failed", url); }

// The address of the document a browser shows: the one place it is taken (`page_at`), whenever the app reads the state,
// a document commits, the app asks for a load or its page's process ends. WebKit's own address alone is no such thing: it
// is the address asked for from the moment a load is asked for or starts, and the document's again once that load has
// failed, was stopped or was refused. So it is taken where nothing loads (however the last load ended), and while the
// document itself still loads (from its commit till another navigation is asked for or starts). An address the old
// document gives itself while another load is under way is then seen once that load has ended.
// (none said, a process gone: the last one kept)
static void settle_address(View *v) {
  if (v->kind != 5 || !v->web) return;
  if (wk.webkit_web_view_is_loading(v->web) && (!v->owns_address || v->load_asked)) return;
  const char *u = wk.webkit_web_view_get_uri(v->web);
  if (!u || !*u || !g_strcmp0(u, v->committed)) return;
  g_free(v->committed);
  v->committed = g_strdup(u);
}

// The app is about to have the web view load, reload or walk its history: WebKit's address is that load's from here on.
static void asks_load(View *v) {
  if (v->kind != 5) return;
  settle_address(v);
  v->load_asked = 1;
}

// whether a site's page may be at `u`: its own scheme's, or about:
static int site_own(const char *u) {
  char *path = path_of(u);
  int own = path || (u && !g_ascii_strncasecmp(u, "about:", 6));
  g_free(path);
  return own;
}

// whether `u` is one of a site's own pages (its scheme's), about: none
static int site_own_host(const char *u) {
  char *path = path_of(u);
  int ok = path != NULL;
  g_free(path);
  return ok;
}

// whether an unbridged site's page or frame may be at `u`: its own pages, about:blank, about:srcdoc and blob:
// (mb_site_unbridged_local_url), no other about: address
static int site_unbridged_own(const char *u) { return site_own_host(u) || mb_site_unbridged_local_url(u); }

// A page's or a site's link elsewhere said to the app (leave: which opens it), not followed, with whether a person's
// gesture set it off as WebKit says it, where mb_url_leave_ok lets it be told: never about:, data:, blob:,
// javascript:, file:, an address with a control character in it, nor a site's own (any of its scheme's); its address
// not logged.
static void page_left_by(View *v, const char *u, int gesture) {
  if (!u || (v->kind == 3 && site_own(u))) return;
  char *own = v->kind == 3 ? g_strconcat(SITE, ":", NULL) : NULL;
  int ok = mb_url_leave_ok(u, own);
  g_free(own);
  if (!ok) return;
  GString *e = g_string_new("{\"leave\":");
  jquote(e, u);
  g_string_append(e, gesture ? ",\"gesture\":true}" : ",\"gesture\":false}");
  say(v, e);
  vlog("view %d: %s left by a link%s", v->vid, v->kind == 3 ? "site" : "page", gesture ? " (gesture)" : "");
}

#include "linux_browser_download.h"

// A download its page set off, cancelled (by its address `u`, the name its server suggests `name`, NULL: its
// address's): told to the app where `v` is a browser that asked (`download`) and `u` an http(s) address alone, with
// that name made safe to show; its address never logged (a query may carry a token).
static void tell_download(View *v, const char *u, const char *name) {
  int ok = v && v->kind == 5 && v->opts.download && u && mb_download_url_ok(u);
  vlog("view %d: download cancelled%s", v ? v->vid : 0, ok ? ", told" : "");
  if (!ok) return;
  char clean[MB_DOWNLOAD_NAME_MAX + 1];
  if (!name || !*name || !mb_download_name_clean(name, clean, sizeof clean))
    mb_download_name_from_url(u, clean, sizeof clean);
  GString *e = g_string_new("{\"download\":");
  jquote(e, u);
  g_string_append(e, ",\"name\":");
  jquote(e, clean);
  g_string_append_c(e, '}');
  say(v, e);
}

// (one begun all the same and asking where to go: nowhere, cancelled; its destination never set)
static gboolean on_download_destination(void *dl, const char *name, gpointer data) {
  (void)name, (void)data;
  wk.webkit_download_cancel(dl);
  return TRUE;
}

// Keep the default cancellation path for every view without an active handler.
static void on_download(void *session, void *dl, gpointer data) {
  (void)session, (void)data;
  void *req = wk.webkit_download_get_request(dl);
  char *u = g_strdup(req ? wk.webkit_uri_request_get_uri(req) : NULL);
  void *owner = wk.webkit_download_get_web_view(dl);
  if (owner && transfer_begin(of_web(owner), dl, u)) {
    g_free(u);
    return;
  }
  g_signal_connect(dl, "decide-destination", G_CALLBACK(on_download_destination), NULL);
  wk.webkit_download_cancel(dl);
  void *web = wk.webkit_download_get_web_view(dl);
  tell_download(web ? of_web(web) : NULL, u, NULL);
  g_free(u);
}

// `session`'s downloads watched, once, as it is made (its handler goes with it, its views' found as each begins).
static void watch_downloads(void *session) {
  if (session && g_signal_lookup("download-started", G_OBJECT_TYPE(session)))
    g_signal_connect(session, "download-started", G_CALLBACK(on_download), NULL);
}

// Whether the response `resp` is sent as an attachment (its Content-Disposition's: mb_download_is_attachment); 0
// where it has none, or there is no libsoup to read it with (its type then alone decides: on_response).
static int response_is_attachment(void *resp) {
  const MbSoupApi *soup = mb_soup_load();
  SoupMessageHeaders *h = resp ? wk.webkit_uri_response_get_http_headers(resp) : NULL;
  if (!soup || !h) return 0;
  MbSoupMessageHeadersIter it;
  const char *k = NULL, *val = NULL;
  soup->soup_message_headers_iter_init(&it, h);
  while (soup->soup_message_headers_iter_next(&it, &k, &val))
    if (k && !g_ascii_strcasecmp(k, "Content-Disposition") && mb_download_is_attachment(val)) return 1;
  return 0;
}

// A response its view would not show as a page (a type it cannot show, or one sent as an attachment, which WebKit's
// own default would download), cancelled unless the browser opted into a download request.
static gboolean on_response(View *v, void *decision) {
  void *resp = wk.webkit_response_policy_decision_get_response(decision);
  if (v && wk.webkit_response_policy_decision_is_mime_type_supported(decision) && !response_is_attachment(resp)) {
    wk.webkit_policy_decision_use(decision);
    return TRUE;
  }
  if (v && v->kind == 5 && v->opts.download_ask && resp &&
      wk.webkit_uri_response_get_status_code(resp) != 204 && mb_dl_scheme(wk.webkit_uri_response_get_uri(resp))) {
    wk.webkit_policy_decision_download(decision);
    return TRUE;
  }
  wk.webkit_policy_decision_ignore(decision);
  // (a 204 with no attachment: no content at all, nothing a person would download: ignored as WebKit's default
  // ignores it, never told)
  if (resp && wk.webkit_uri_response_get_status_code(resp) == 204 && !response_is_attachment(resp)) {
    vlog("view %d: an empty answer (204) ignored", v ? v->vid : 0);
    return TRUE;
  }
  if (resp) tell_download(v, wk.webkit_uri_response_get_uri(resp), wk.webkit_uri_response_get_suggested_filename(resp));
  return TRUE;
}

static gboolean on_policy(GtkWidget *web, void *decision, int type, gpointer data) {
  (void)web;
  View *v = find(GPOINTER_TO_INT(data));
  if (type == WK_POLICY_RESPONSE) return on_response(v, decision);
  if (!v || (type != WK_POLICY_NAVIGATION && type != WK_POLICY_NEW_WINDOW)) return FALSE;
  void *action = wk.webkit_navigation_policy_decision_get_navigation_action(decision);
  const char *u = wk.webkit_uri_request_get_uri(wk.webkit_navigation_action_get_request(action));
  if (!u) u = "";
  if (v->kind == 5) {
    // a browser: http(s) followed; a new window (target=_blank, window.open) none, its address in this view instead;
    // the device's files never; another scheme the person set off told to the app (leave), not followed; the rest
    // (a frame's data:, blob:, about:srcdoc) its page's own (WebKitGTK does not say whose: the page's own goes to only
    // an http(s) address all the same, stopped as it starts otherwise: on_load)
    // (decided before anything of it loads: what is not an http(s) address, about:blank or a frame's about:srcdoc is
    // never let go on, the page's or a frame's alike: WebKitGTK does not say which, so none of them is)
    char rule = browser_rule(u);
    int nav = wk.webkit_navigation_action_get_navigation_type(action);
    if (v->opts.download_ask && nav == WK_NAV_LINK &&
        (!g_ascii_strncasecmp(u, "blob:", 5) || !g_ascii_strncasecmp(u, "data:", 5))) {
      wk.webkit_policy_decision_download(decision);
      return TRUE;
    }
    int person = nav == WK_NAV_LINK || nav == WK_NAV_FORM || nav == WK_NAV_FORM_AGAIN;
    // (a person's gesture: WebKit's own word of this navigation itself, none where it has none to say; a redirect's
    // as WebKit says it, nothing taken over from a navigation before)
    int gesture = wk_is_user_gesture ? wk_is_user_gesture(action) != 0 : 0;
    (void)wk_is_redirect;
    // (one into its zones: a new window's, which would go to this view's main frame, left by here, its request never
    // sent; any other let through here, as WebKitGTK does not say whether it is the page's or a frame's (a frame's own
    // is no top-level navigation, never to be left by), and stopped as its main frame's load starts or is redirected
    // there (on_load), its request maybe sent already, with no gesture: that load is none WebKitGTK says one of)
    if (type == WK_POLICY_NEW_WINDOW && rule == 'g' && in_zones(v, u)) rule = 'l';
    if (type == WK_POLICY_NEW_WINDOW) {
      const char *method =
          wk_request_method ? wk_request_method(wk.webkit_navigation_action_get_request(action)) : NULL;
      if (rule == 'g' && (!method || g_ascii_strcasecmp(method, "GET"))) {
        // (a form sent to a new window, or one whose method this WebKitGTK does not say: its data not handed over
        // here, so not sent again as a GET; said)
        set_error(v, "a form sent to a new window was not followed (its data would have been lost)", u);
        vlog("view %d: browser new window %s not followed", v->vid, method ? method : "unknown");
      } else if (rule == 'g' && g_ascii_strncasecmp(u, "about:", 6) && v->opts.open_tab) {
        // (the app asked to be told of new windows: an http(s) address told as a tab to open, nothing loaded here)
        GString *e = g_string_new("{\"open_tab\":");
        jquote(e, u);
        g_string_append_printf(e, ",\"gesture\":%s,\"input_age_ms\":%.0f,\"input_seq\":%" G_GINT64_FORMAT "}", gesture ? "true" : "false",
                               input_age(v), v->input_seq);
        say(v, e);
        vlog("view %d: browser new window told as a tab%s", v->vid, gesture ? " (gesture)" : "");
      } else if (rule == 'g' && g_ascii_strncasecmp(u, "about:", 6)) {
        set_error(v, NULL, NULL);
        asks_load(v);
        wk.webkit_web_view_load_uri(v->web, u);
        iso_asks(v, 'l');
      } else if (rule == 'l') {
        leave_by(v, u, gesture);
      }
      wk.webkit_policy_decision_ignore(decision);
      return TRUE;
    }
    if (rule == 'g') {
      iso_lets(v, u, nav);
      wk.webkit_policy_decision_use(decision);
      return TRUE;
    }
    if (rule == 'l' && person) leave_by(v, u, gesture);
    else vlog("view %d: browser navigation to a %s address stopped", v->vid, rule == 'f' ? "file" : "refused");
    wk.webkit_policy_decision_ignore(decision);
    return TRUE;
  }
  int nav = wk.webkit_navigation_action_get_navigation_type(action);
  int person = nav == WK_NAV_LINK || nav == WK_NAV_FORM || nav == WK_NAV_FORM_AGAIN;
  // (a person's gesture: WebKit's own word of this navigation itself, none where it has none to say)
  int gesture = wk_is_user_gesture ? wk_is_user_gesture(action) != 0 : 0;
  if (v->kind == 2) {
    // only the page given (about:blank, and its frames' about:srcdoc): no link followed, nothing else loaded. One
    // elsewhere the person set off (a link, a form: WebKitGTK does not say whether its page's or a frame's, whose
    // own are only about: here) and a new window's (target=_blank, window.open) said to the app (leave)
    int ok = type == WK_POLICY_NAVIGATION && !g_ascii_strncasecmp(u, "about:", 6);
    if (ok) wk.webkit_policy_decision_use(decision);
    else {
      // (its scheme and host alone: a link in the page may carry a code or a token)
      char said[320];
      wk.webkit_policy_decision_ignore(decision);
      vlog("view %d: navigation to %s cancelled", v->vid, mb_url_said(u, said, sizeof said));
      if (type == WK_POLICY_NEW_WINDOW || person) page_left_by(v, u, gesture);
    }
    return TRUE;
  }
  // a site: its own pages, and any frame in it, as Apple's has it. WebKitGTK does not say whether a navigation is its
  // page's or a frame's: one elsewhere the person set off (a link, a form) is said and not followed, any other let go
  // on (a frame's loads; the page's own is stopped as it starts: on_load); a new window (target=_blank, window.open)
  // none: one of its own (a GET) goes there in this view, as a link of its followed (as Android's WebView, with no
  // window of another, Apple's and Windows' do), one elsewhere said
  if (v->unbridged) {
    // an unbridged site (an untrusted offline preview): its page and its frames go only to its own pages, about:blank,
    // about:srcdoc and blob:, its own new window (a GET) there in this view, as a bridged site's. Anything else is
    // stopped quietly, never said to the app (leave): WebKitGTK does not say whether a navigation is its page's or a
    // frame's, and no frame of an untrusted page may tell the app anything, a person's link in it or not
    if (type == WK_POLICY_NAVIGATION && site_unbridged_own(u)) {
      wk.webkit_policy_decision_use(decision);
      return TRUE;
    }
    if (type == WK_POLICY_NEW_WINDOW && site_own_host(u)) {
      const char *method =
          wk_request_method ? wk_request_method(wk.webkit_navigation_action_get_request(action)) : NULL;
      if (method && !g_ascii_strcasecmp(method, "GET")) wk.webkit_web_view_load_uri(v->web, u);
      else vlog("view %d: site new window %s not followed", v->vid, method ? method : "unknown");
    } else {
      char said[320];
      vlog("view %d: unbridged site %s to %s stopped", v->vid, type == WK_POLICY_NEW_WINDOW ? "new window" : "navigation",
           mb_url_said(u, said, sizeof said));
    }
    wk.webkit_policy_decision_ignore(decision);
    return TRUE;
  }
  if (type == WK_POLICY_NAVIGATION && (site_own(u) || (!person && !v->opts.media_ask))) {
    wk.webkit_policy_decision_use(decision);
    return TRUE;
  }
  // (a site that asked for its media capture requests: no frame of another origin loads in it, as WebKitGTK does not
  // say which frame asks (on_permission); one not a person's stopped quietly, the page's own or a frame's alike)
  if (type == WK_POLICY_NAVIGATION && !person) {
    vlog("view %d: site navigation elsewhere not a person's stopped (media_ask)", v->vid);
    wk.webkit_policy_decision_ignore(decision);
    return TRUE;
  }
  if (type == WK_POLICY_NEW_WINDOW && site_own(u) && g_ascii_strncasecmp(u, "about:", 6)) {
    const char *method =
        wk_request_method ? wk_request_method(wk.webkit_navigation_action_get_request(action)) : NULL;
    if (method && !g_ascii_strcasecmp(method, "GET")) wk.webkit_web_view_load_uri(v->web, u);
    else vlog("view %d: site new window %s not followed", v->vid, method ? method : "unknown");
  } else {
    page_left_by(v, u, gesture);
  }
  wk.webkit_policy_decision_ignore(decision);
  return TRUE;
}

typedef struct {
  int vid;
  unsigned int gen;
} GrabReq;

static void grab_done(GObject *web, GAsyncResult *res, gpointer data) {
  GrabReq *req = data;
  int vid = req->vid;
  unsigned int gen = req->gen;
  g_free(req);
  View *v = find(vid);
  GdkTexture *t = wk.webkit_web_view_get_snapshot_finish(web, res, NULL);
  if (!v || v->grab_gen != gen) {
    if (t) g_object_unref(t);
    return;
  }
  g_clear_pointer(&v->still, g_bytes_unref);
  if (t) {
    v->still = gdk_texture_save_to_png_bytes(t);
    g_object_unref(t);
  }
  v->still_state = v->still && g_bytes_get_size(v->still) ? 2 : -1;
  vlog("view %d: page %s", v->vid, v->still_state == 2 ? "grabbed" : "not grabbed");
  g_queue_push_tail(&grabs, GINT_TO_POINTER(v->vid));
  g_queue_push_tail(&grabs, GINT_TO_POINTER(v->still_state == 2 ? 1 : -1));
  mb_app_outside_frame();
}

// What its page shows now, as a PNG: `still` once it is here, told as a grab (op 23 cancels; stale results dropped).
static void grab_page(View *v) {
  unsigned int gen = ++v->grab_gen;
  v->still_state = 1;
  g_clear_pointer(&v->still, g_bytes_unref);
  if (!v->web || v->w <= 0 || v->h <= 0) {
    v->still_state = -1;
    g_queue_push_tail(&grabs, GINT_TO_POINTER(v->vid));
    g_queue_push_tail(&grabs, GINT_TO_POINTER(-1));
    mb_app_outside_frame();
    return;
  }
  GrabReq *req = g_new(GrabReq, 1);
  req->vid = v->vid;
  req->gen = gen;
  wk.webkit_web_view_get_snapshot(v->web, WK_SNAPSHOT_VISIBLE, WK_SNAPSHOT_NONE, NULL, grab_done, req);
}

// Read-only favicon <link rel~="icon"> URL lookup for kind-5 browsers, run in isolated world "invar-icon".
static const char kBrowserIconJs[] =
    "(function(){try{var l=document.querySelectorAll('link[rel]'),b='',r=0;"
    "for(var i=0;i<l.length;i++){var t=(l[i].getAttribute('rel')||'').toLowerCase().split(/\\s+/),k=0;"
    "if(t.indexOf('icon')>=0)k=t.indexOf('shortcut')>=0?2:3;"
    "else if(t.indexOf('apple-touch-icon')>=0)k=1;"
    "if(k>r){var h=(l[i].getAttribute('href')||'').trim();"
    "if(h){var u=new URL(h,document.baseURI).href;if(/^https?:\\/\\//i.test(u)){b=u;r=k;}}}}"
    "return b;}catch(e){return '';}})()";

static void set_icon(View *v, const char *u) {
  const char *next = (u && *u) ? u : "";
  const char *cur = v->icon ? v->icon : "";
  if (strcmp(cur, next) == 0) return;
  g_free(v->icon);
  v->icon = *next ? g_strdup(next) : NULL;
  mb_host_request_frame();
}

typedef struct {
  int vid;
  unsigned int gen;
} IconReq;

static void on_icon_done(GObject *src, GAsyncResult *res, gpointer data) {
  IconReq *req = (IconReq *)data;
  View *v = find(req->vid);
  unsigned int gen = req->gen;
  g_free(req);
  if (!wk_eval_finish || !wk_jsc_is_string) return;
  GError *err = NULL;
  void *val = wk_eval_finish(src, res, &err);
  if (err) g_error_free(err);
  if (!val) return;
  if (v && v->kind == 5 && v->icon_gen == gen && wk_jsc_is_string(val)) {
    char *s = wk.jsc_value_to_string(val);
    if (s && strlen(s) <= 2048 && mb_download_url_ok(s)) set_icon(v, s);
    else set_icon(v, NULL);
    g_free(s);
  }
  g_object_unref(val);
}

static void fetch_page_icon(View *v) {
  if (!v || v->kind != 5 || !v->web || !wk_eval_finish || !wk_jsc_is_string) return;
  IconReq *req = g_new(IconReq, 1);
  req->vid = v->vid;
  req->gen = ++v->icon_gen;
  wk.webkit_web_view_evaluate_javascript(v->web, kBrowserIconJs, -1, "invar-icon", NULL, NULL, on_icon_done, req);
}

// A site's pending media capture requests denied and let go of (a new page, its process gone, closed); told to the app
// as withdrawn (`media_gone: 0`) where `notify`.
static void deny_pending_media(View *v, int notify) {
  if (!v || !v->n_media) return;
  for (int i = 0; i < v->n_media; i++) {
    if (wk_perm_deny) wk_perm_deny(v->media_req[i]);
    g_object_unref(v->media_req[i]);
  }
  v->n_media = 0;
  if (notify) say(v, g_string_new("{\"media_gone\":0}"));
}

// WebKitScriptDialogType. Returning TRUE without taking a reference dismisses
// synchronously. Only close a dialog explicitly when we hold an async ref.
enum { WK_ALERT = 0, WK_CONFIRM = 1, WK_PROMPT = 2 };

static gboolean on_dialog(GtkWidget *web, void *dialog, gpointer data) {
  (void)web;
  View *v = find(GPOINTER_TO_INT(data));
  if (!v || v->kind != 5 || !v->opts.dialog_ask || !dialog || v->n_dialogs >= 64 || v->dialog_seq == G_MAXINT ||
      !wk_dialog_get_dialog_type || !wk_dialog_get_message || !wk_dialog_prompt_get_default_text ||
      !wk_dialog_confirm_set_confirmed || !wk_dialog_prompt_set_text || !wk_dialog_ref ||
      !wk_dialog_close || !wk_dialog_unref) return TRUE;
  int type = wk_dialog_get_dialog_type(dialog);
  if (type < WK_ALERT || type > WK_PROMPT) {
    // (a page that asks before it is left, never let: it stays, and WebKit says nothing of the load that was let go on)
    iso_let_end(v);
    iso_asks_again(v);
    return TRUE;
  }
  const char *message = wk_dialog_get_message(dialog);
  const char *initial = type == WK_PROMPT ? wk_dialog_prompt_get_default_text(dialog) : "";
  if ((message && strlen(message) > 65536) || (initial && strlen(initial) > 65536)) return TRUE;
  int ask = ++v->dialog_seq;
  v->dialog_ids[v->n_dialogs] = ask;
  v->dialogs[v->n_dialogs++] = wk_dialog_ref(dialog);
  // The signal exposes no initiating frame. Never attribute it to the top URL.
  GString *e = g_string_new(NULL);
  g_string_printf(e, "{\"dialog_ask\":%d,\"kind\":\"%s\",\"url\":\"\",\"main_frame\":false,\"message\":",
                  ask, type == WK_ALERT ? "alert" : type == WK_CONFIRM ? "confirm" : "prompt");
  jquote(e, message);
  g_string_append(e, ",\"default\":");
  jquote(e, initial);
  g_string_append_c(e, '}');
  say(v, e);
  return TRUE;
}

static void finish_dialog(void *dialog, int accept, const char *text) {
  int type = wk_dialog_get_dialog_type(dialog);
  if (type == WK_CONFIRM) wk_dialog_confirm_set_confirmed(dialog, accept);
  if (type == WK_PROMPT && accept) wk_dialog_prompt_set_text(dialog, text);
  wk_dialog_close(dialog);
  wk_dialog_unref(dialog);
}

static void dismiss_dialogs(View *v, int notify) {
  int count = v->n_dialogs;
  if (!count) return;
  void *pending[64];
  memcpy(pending, v->dialogs, sizeof(void *) * count);
  v->n_dialogs = 0;
  if (notify) say(v, g_string_new("{\"dialog_gone\":0}"));
  for (int i = 0; i < count; i++) finish_dialog(pending[i], 0, NULL);
}

static void on_load(GtkWidget *web, int event, gpointer data) {
  (void)web;
  View *v = find(GPOINTER_TO_INT(data));
  if (!v) return;
  mb_host_request_frame();
  if (event == WK_LOAD_STARTED) {
    v->owns_address = v->load_asked = 0;
    iso_starts(v);
    // (a site's page going elsewhere, not set off by the person: stopped, said; the page it was stays. An unbridged
    // site's: anywhere but its own pages, about:blank, about:srcdoc and blob: stopped quietly, as on_policy)
    const char *u = wk.webkit_web_view_get_uri(v->web);
    if (v->kind == 3 && v->unbridged && u && !site_unbridged_own(u)) {
      char said[320];
      vlog("view %d: unbridged site page going to %s stopped", v->vid, mb_url_said(u, said, sizeof said));
      wk.webkit_web_view_stop_loading(v->web);
      return;
    }
    if (v->kind == 3 && !v->unbridged && u && !site_own(u)) {
      page_left_by(v, u, 0);
      wk.webkit_web_view_stop_loading(v->web);
      return;
    }
    // (a browser's page itself going anywhere but an http(s) address: stopped, the page it was stays; one into its
    // zones, by a script or a redirect, too: left by)
    if (v->kind == 5 && u && (browser_rule(u) != 'g' || in_zones(v, u))) {
      // (no gesture: WebKitGTK says none of a load, and a policy's is not paired with it, the frame it was for unknown)
      if (browser_rule(u) == 'l' || browser_rule(u) == 'g') leave_by(v, u, 0);
      vlog("view %d: browser page going to a refused address: stopped", v->vid);
      wk.webkit_web_view_stop_loading(v->web);
      iso_asks(v, 's');
      return;
    }
    v->loading = 1;
    v->there = 0;
    v->load_broke = 0;
    return;
  }
  // (a browser's main frame redirected into its zones: stopped, left by with the gesture of the navigation it
  // redirects)
  if (event == WK_LOAD_REDIRECTED && v->kind == 5) {
    const char *u = wk.webkit_web_view_get_uri(v->web);
    if (v->iso_let_on) g_free(v->iso_let_to), v->iso_let_to = g_strdup(u);
    if (u && in_zones(v, u)) {
      // (a redirect: no person's gesture of its own, as WebKitGTK says none of it here)
      leave_by(v, u, 0);
      vlog("view %d: browser page redirected into a zone: stopped", v->vid);
      wk.webkit_web_view_stop_loading(v->web);
      iso_asks(v, 's');
    }
    return;
  }
  // Clear stale page icon on document commit (matching Apple didCommitNavigation), never on provisional start,
  // so downloads, 204 responses, or stopped loads never erase the current page's icon.
  if (event == WK_LOAD_COMMITTED) {
    if (v->kind == 5) {
      v->owns_address = 1;
      settle_address(v);
      iso_commits(v);
      v->icon_gen++;
      set_icon(v, NULL);
    }
    if (v->kind == 5) dismiss_dialogs(v, 1);
    if (v->kind == 3) deny_pending_media(v, 1);
    return;
  }
  if (event != WK_LOAD_FINISHED) return;
  v->loading = 0;
  // (one that failed said so: load-failed, before this)
  if (v->load_broke) {
    iso_rest(v);
    return;
  }
  // (a browser's page that loaded: whatever failed before is past)
  if (v->kind == 5) {
    set_error(v, NULL, NULL);
    fetch_page_icon(v);
  }
  v->there = 1;
  if (v->held && v->web) {
    eval_page_audio(v, "suspend");
  }
  run_scripts(v);
  if (v->kind == 5) {
    v->iso_there = v->iso_has_doc;
    run_iso_scripts(v);
  }
  scroll_band(v);
  if (v->kind == 3 || v->kind == 5) tell(v, 1);
  if (v->loaded) return;
  v->loaded = 1;
  vlog("view %d: %s loaded", v->vid, v->kind == 3 ? "site page" : "page");
  tell(v, 1);
}

static gboolean on_load_failed(GtkWidget *web, int event, const char *uri, GError *e, gpointer data) {
  (void)web;
  View *v = find(GPOINTER_TO_INT(data));
  if (!v) return FALSE;
  v->load_broke = 1;
  if (event < WK_LOAD_COMMITTED)  // (WK_LOAD_FINISHED follows)
    iso_stays(v, uri, e->domain == wk.webkit_network_error_quark() && e->code == WK_NETWORK_ERROR_CANCELLED);
  // one it went from (a link not followed, a new one begun) is not a failure
  if ((e->domain == wk.webkit_network_error_quark() && e->code == WK_NETWORK_ERROR_CANCELLED) ||
      (e->domain == wk.webkit_policy_error_quark() && e->code == WK_POLICY_ERROR_INTERRUPTED))
    return FALSE;
  // a browser's: said (offline, a certificate refused, a host not found), kept until it next goes somewhere, the view
  // kept for the next; no error page of WebKit's (its load would start as a page of its own and its error be lost):
  // the app shows why. Its address not logged (the open web's: a query may carry a token).
  if (v->kind == 5) {
    // (its kind and code: WebKit's words may carry the address or a path)
    vlog("view %d: browser page could not be loaded: %s %d", v->vid, g_quark_to_string(e->domain), e->code);
    v->loading = 0;
    v->icon_gen++;
    set_icon(v, NULL);
    set_error(v, e->message && *e->message ? e->message : "the page could not be loaded", uri);
    tell(v, 1);
    return TRUE;
  }
  char said[320];
  vlog("view %d: %s could not be loaded: %s %d", v->vid, uri ? mb_url_said(uri, said, sizeof said) : "its page",
       g_quark_to_string(e->domain), e->code);
  fail(v, "the page could not be loaded");
  return FALSE;
}

// a browser's page's process ended (a crash, its memory taken): said, not a blank page
static void on_web_gone(GtkWidget *web, int reason, gpointer data) {
  (void)web;
  View *v = find(GPOINTER_TO_INT(data));
  if (!v) return;
  vlog("view %d: its page's process ended (%d)", v->vid, reason);
  if (v->kind == 3) deny_pending_media(v, 1);
  if (v->kind == 5) {
    v->icon_gen++;
    set_icon(v, NULL);
    settle_address(v);
    iso_let_end(v);
    v->iso_there = v->iso_has_doc = v->iso_asked = v->iso_going = v->iso_stopping = 0;
    v->iso_doc_tok[0] = 0;
    v->iso_leaving_tok[0] = 0;
    set_error_of(v, "the page's process ended", "renderer_exited", NULL);
    dismiss_dialogs(v, 1);
  }
}

// Camera/microphone/display permission requests (WebKitUserMediaPermissionRequest). A browser's (kind 5): WebKitGTK
// 6.0 discards the requesting frame's security origin when constructing WebKitUserMediaPermissionRequest, so
// attributing a request to webkit_web_view_get_uri() would misattribute cross-origin iframe requests to the top-level
// page. Always fail-closed deny for browsers until WebKitGTK exposes the requesting frame origin. A site's (kind 3)
// that asked (`media_ask`): no document of another origin loads in it then (on_policy), so while its page is its own
// every request comes from a document the site served or wrote itself, its main frame's or a frame's, a frame it
// sandboxed (an opaque origin) and handed capture to with `allow` included; each is told to the app as the site's,
// `site://svc`, without `main_frame` (the request says neither which frame asked nor its origin; audio and video alone;
// display capture and any other denied), held till answered (view_tell 10), at most 64 at once; else denied.
static gboolean on_permission(GtkWidget *web, void *req, gpointer data) {
  (void)web;
  if (!req || !wk_user_media_req_type) return FALSE;
  if (!G_TYPE_CHECK_INSTANCE_TYPE(req, wk_user_media_req_type())) return FALSE;
  View *v = find(GPOINTER_TO_INT(data));
  char *path = v && v->kind == 3 && v->web ? path_of(wk.webkit_web_view_get_uri(v->web)) : NULL;
  int own = path != NULL;
  g_free(path);
  // (a screen's capture never asked of the app: getDisplayMedia's with audio says it is for an audio device too, so a
  // display one is denied first, and where WebKitGTK cannot say whether it is one, every one)
  if (own && v->opts.media_ask && wk_perm_allow && wk_perm_deny && wk_um_audio && wk_um_video && wk_um_display &&
      !wk_um_display(req) && v->n_media < 64 && v->media_seq < G_MAXINT) {
    int audio = wk_um_audio(req) != 0, video = wk_um_video(req) != 0;
    if (audio || video) {
      int ask = ++v->media_seq;
      v->media_id[v->n_media] = ask;
      v->media_req[v->n_media] = g_object_ref(req);
      v->n_media++;
      GString *e = g_string_new(NULL);
      g_string_printf(e, "{\"media_ask\":%d,\"url\":\"site://svc\",\"kinds\":[%s]}", ask,
                      audio && video ? "\"audio\",\"video\"" : audio ? "\"audio\"" : "\"video\"");
      say(v, e);
      return TRUE;
    }
  }
  if (wk_perm_deny) {
    wk_perm_deny(req);
    return TRUE;
  }
  return FALSE;
}

static void on_changed(GObject *o, GParamSpec *p, gpointer data) {
  (void)o, (void)p, (void)data;
  mb_host_request_frame();
}

static void on_loading_changed(GObject *o, GParamSpec *p, gpointer data) {
  (void)o, (void)p;
  View *v = find(GPOINTER_TO_INT(data));
  if (v) iso_rest(v);
  mb_host_request_frame();
}

// the link the pointer is over in a browser's page (`hover_url`): told as it changes, "" over none; one of no scheme a
// browser follows or leaves by (javascript:, data:, …) told as none
static void on_mouse_target(GtkWidget *web, void *hit, guint mods, gpointer data) {
  (void)web, (void)mods;
  View *v = find(GPOINTER_TO_INT(data));
  if (!v || v->kind != 5) return;
  const char *u = hit && wk_hit_is_link(hit) ? wk_hit_link_uri(hit) : NULL;
  char rule = u ? browser_rule(u) : 's';
  if (rule != 'g' && rule != 'l') u = NULL;
  if (u && !g_ascii_strncasecmp(u, "about:", 6)) u = NULL;
  if (!g_strcmp0(u ? u : "", v->hovered ? v->hovered : "")) return;
  g_free(v->hovered);
  v->hovered = u ? g_strdup(u) : NULL;
  GString *e = g_string_new("{\"hover\":");
  jquote(e, u ? u : "");
  g_string_append_c(e, '}');
  say(v, e);
}

// A person's own press on a page: what waited for one to be heard is, before the page has the press.
static void page_pressed(View *v) {
  int first = !v->has_input;
  v->last_input_ms = (double)g_get_monotonic_time() / 1000.0;
  v->has_input = 1;
  v->input_seq++;
  if (first && v->needs_tap) sync_audio(v);
}

// A press WebKit itself vouches for, in a page that needs one to sound: a screen reader's among them, which goes from the
// accessibility bus to the page's own process and makes no event of GDK's. WebKit runs it as a mouse press, its `mousedown`
// trusted (`isTrusted`); none a script makes is: an event it dispatches, in the page or run by the app, nor does its click()
// make one. (The `click` is not asked: an older WebKit trusts the one a label passes on, whoever clicked the label. A key
// that presses a button makes a `click` alone: GDK's event, on_event.) Heard in a world of the host's own, which the page's
// scripts neither see nor reach (its handler is there alone), before the page's own listeners; listened for again as the
// page writes itself anew (document.open takes every listener off its window).
#define PRESS_WORLD "invar-press"
static const char PRESS_JS[] =
    "(function(h){function f(e){if(e.isTrusted)h.postMessage('')}"
    "function on(){window.addEventListener('mousedown',f,true)}"
    "on();new MutationObserver(on).observe(document,{childList:true})})(window.webkit.messageHandlers.press);";
static void on_trusted_press(void *ucm, void *value, gpointer data) {
  (void)ucm, (void)value;
  View *v = find(GPOINTER_TO_INT(data));
  if (v) page_pressed(v);
}

// the wheel's upright scroll over a page that gives it to the canvas (a page in a list of messages): the app's
#include "linux_page_keys.h"

static MBLinuxOfferedEvents offered_page_keys;

// (and a person's own press on its page, noted before anything else has it: a mouse button, a touch or a key, GTK's
// from the system, none a page's script makes; a screen reader's: on_trusted_press)
static gboolean on_event(GtkEventControllerLegacy *c, GdkEvent *ev, gpointer data) {
  (void)c;
  int vid = GPOINTER_TO_INT(data);
  View *v = find(vid);
  if (!v) return FALSE;
  GdkEventType t = gdk_event_get_event_type(ev);
  if (t == GDK_BUTTON_PRESS || t == GDK_TOUCH_BEGIN || t == GDK_KEY_PRESS) page_pressed(v);
  if ((v->kind == 2 || v->kind == 3 || v->kind == 5) && t == GDK_KEY_PRESS) {
    uint32_t kv = gdk_key_event_get_keyval(ev);
    uint32_t kc = gdk_key_event_get_keycode(ev);
    uint32_t st = (uint32_t)gdk_event_get_modifier_state(ev);
    uint32_t tm = gdk_event_get_time(ev);
    if (mb_linux_offered_consume(&offered_page_keys, ev, tm, kc, kv, st)) return FALSE;
    if (mb_host_page_key(v->wid, kv, kc, st)) return TRUE;
    mb_linux_offered_mark(&offered_page_keys, ev, tm, kc, kv, st);
    v = find(vid);
    if (!v) return FALSE;
  }
  if ((v->kind == 2 || v->kind == 3 || v->kind == 5) && t == GDK_KEY_RELEASE) {
    if (mb_host_page_key_up(v->wid, gdk_key_event_get_keycode(ev),
                            (uint32_t)gdk_event_get_modifier_state(ev)))
      return TRUE;
    v = find(vid);
    if (!v) return FALSE;
  }
  if (strcmp(v->touch, "vertical") || t != GDK_SCROLL) return FALSE;
  double dx = 0, dy = 0;
  GdkScrollDirection d = gdk_scroll_event_get_direction(ev);
  if (d == GDK_SCROLL_SMOOTH) gdk_scroll_event_get_deltas(ev, &dx, &dy);
  else dy = d == GDK_SCROLL_UP || d == GDK_SCROLL_DOWN, dx = !dy;
  if (fabs(dy) < fabs(dx)) return FALSE;
  mb_app_scroll(ev);
  return TRUE;
}

// The folder this program's browsers keep their partitions in under `base` (the user's data or cache folder): its app's
// own (INVAR_APP_ID, a name of one part), else one named by the hash of the program's own path (another program's
// never), then browser-partitions; NULL where neither can be had.
static char *browser_kept_root(const char *base) {
  const char *id = invar_getenv("INVAR_APP_ID");
  if (id && *id && !strchr(id, '/') && id[0] != '.') return g_build_filename(base, id, "browser-partitions", NULL);
  char *exe = g_file_read_link("/proc/self/exe", NULL);
  if (!exe) return NULL;
  guint32 h = 2166136261u;
  for (const char *c = exe; *c; c++) h = (h ^ (unsigned char)*c) * 16777619u;
  g_free(exe);
  char tag[32];
  g_snprintf(tag, sizeof tag, "invar-%08x", h);
  return g_build_filename(base, tag, "browser-partitions", NULL);
}

// The folders `partition`'s store kept on the device is in (data, cache: each browser-partitions/<its hash>, never the
// partition itself, browser_settings.h's mb_browser_partition_hash): 1, else 0 (none can be had).
static int browser_hex_dirs(const char *hex, char **data, char **cache);
static int browser_kept_dirs(const char *partition, char **data, char **cache) {
  char hex[65];
  mb_browser_partition_hash(partition, NULL, hex);
  return browser_hex_dirs(hex, data, cache);
}

// The folders of the store of hash `hex` (64 lower-case hex digits).
static int browser_hex_dirs(const char *hex, char **data, char **cache) {
  char *d = browser_kept_root(g_get_user_data_dir()), *c = browser_kept_root(g_get_user_cache_dir());
  *data = d ? g_build_filename(d, hex, NULL) : NULL;
  *cache = c ? g_build_filename(c, hex, NULL) : NULL;
  g_free(d), g_free(c);
  if (*data && *cache) return 1;
  g_free(*data), g_free(*cache);
  *data = *cache = NULL;
  return 0;
}

// `path` and all in it deleted, its links themselves alone (none followed out of it): whether none of it is left.
static int browser_rm_tree(const char *path) {
  GStatBuf st;
  if (g_lstat(path, &st) != 0) return errno == ENOENT;
  int ok = 1;
  if (S_ISDIR(st.st_mode)) {
    GDir *d = g_dir_open(path, 0, NULL);
    const char *name;
    while (d && (name = g_dir_read_name(d))) {
      char *sub = g_build_filename(path, name, NULL);
      ok = browser_rm_tree(sub) && ok;
      g_free(sub);
    }
    if (d) g_dir_close(d);
    return g_rmdir(path) == 0 && ok;
  }
  return g_unlink(path) == 0;
}

// ---- a store kept on the device being deleted ----
// Each by its hash (`hex`): being deleted (browser_deleting) from its drop till its folders are gone, and kept so across
// runs by a tombstone, browser-partitions/<hex>.drop in the data folder (written at the drop, removed once they are
// gone), so that a run that ended before never takes it up again: a browser asked to keep such a partition has the
// run's session instead, and the deletion is taken up again (as the first browser of a run opens or a partition is
// dropped: browser_sweep). One deletion of a store under way at most (browser_deleting_now); a drop while it is under
// way counted (browser_drops_of), the deletion done again once it ends.
static GHashTable *browser_deleting_now, *browser_drops_of;

static GHashTable *browser_set(GHashTable **t) {
  if (!*t) *t = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
  return *t;
}

static int browser_drops(const char *hex) {
  return GPOINTER_TO_INT(g_hash_table_lookup(browser_set(&browser_drops_of), hex));
}

// The tombstone of the store of `hex` (NULL: no folder for it can be had).
static char *browser_tombstone_path(const char *hex) {
  char *root = browser_kept_root(g_get_user_data_dir());
  char *name = g_strconcat(hex, ".drop", NULL);
  char *path = root ? g_build_filename(root, name, NULL) : NULL;
  g_free(root), g_free(name);
  return path;
}

// Whether a browser keeping the store of `hex` is open (other than `but`).
static int browser_kept_open_hex(const char *hex, View *but) {
  for (View *o = views; o; o = o->next) {
    if (o == but || o->kind != 5 || !o->opts.persistent) continue;
    char h[65];
    mb_browser_partition_hash(o->partition ? o->partition : "", NULL, h);
    if (!strcmp(h, hex)) return 1;
  }
  return 0;
}

// A deletion of a store's folders, done off the main thread (a cache may be large): which, its drops as it began, and
// whether all of it was deleted.
typedef struct {
  char *hex, *data, *cache;
  int drops, ok;
} BrowserRm;

static void browser_delete_hex(const char *hex);

// A deletion ended: no longer being deleted (its tombstone removed) where all of it is gone and no drop came while it
// was under way; done again where one did; kept as being deleted, said, where it could not all be.
static gboolean browser_rm_done(gpointer d) {
  BrowserRm *r = d;
  g_hash_table_remove(browser_set(&browser_deleting_now), r->hex);
  if (r->ok && r->drops == browser_drops(r->hex)) {
    char *tomb = browser_tombstone_path(r->hex);
    if (!tomb || (g_unlink(tomb) == 0 || errno == ENOENT)) {
      g_hash_table_remove(browser_set(&browser_deleting), r->hex);
      vlog("views: a browser partition's store deleted from the device");
    } else {
      vlog("views: a browser partition's store deleted, its tombstone not: kept as being deleted");
    }
    g_free(tomb);
  } else if (r->ok) {
    if (!browser_kept_open_hex(r->hex, NULL)) browser_delete_hex(r->hex);
  } else {
    vlog("views: a browser partition's store not all deleted from the device: kept as being deleted");
  }
  g_free(r->hex), g_free(r->data), g_free(r->cache), g_free(r);
  return G_SOURCE_REMOVE;
}

static gpointer browser_rm_thread(gpointer d) {
  BrowserRm *r = d;
  int a = browser_rm_tree(r->data), b = browser_rm_tree(r->cache);
  r->ok = a && b;
  g_idle_add(browser_rm_done, r);
  return NULL;
}

// The folders of the store of `hex` deleted (off the main thread), its slot (browser_deleting_now) taken already and
// kept till browser_rm_done; `drops` as its deletion began.
static void browser_rm_start(const char *hex, int drops) {
  BrowserRm *r = g_new0(BrowserRm, 1);
  r->hex = g_strdup(hex);
  r->drops = drops;
  if (!browser_hex_dirs(hex, &r->data, &r->cache)) {
    r->ok = 1;
    browser_rm_done(r);
    return;
  }
  g_thread_unref(g_thread_new("browser-rm", browser_rm_thread, r));
}

// The store of `hex` deleted from the device, unless a deletion of it is under way (its session's clearing included:
// one at a time, from the clearing to the folders gone; a drop meanwhile counted, the deletion done again after).
static void browser_delete_hex(const char *hex) {
  if (g_hash_table_contains(browser_set(&browser_deleting_now), hex)) return;
  g_hash_table_add(browser_deleting_now, g_strdup(hex));
  browser_rm_start(hex, browser_drops(hex));
}

// The deletions a run before this one did not finish (their tombstones) taken up again, once a run.
static int browser_swept;
static void browser_sweep(void) {
  if (browser_swept) return;
  browser_swept = 1;
  char *root = browser_kept_root(g_get_user_data_dir());
  GDir *d = root ? g_dir_open(root, 0, NULL) : NULL;
  const char *name;
  while (d && (name = g_dir_read_name(d))) {
    size_t n = strlen(name);
    if (n != 64 + 5 || strcmp(name + 64, ".drop") || strspn(name, "0123456789abcdef") != 64) continue;
    char hex[65];
    memcpy(hex, name, 64);
    hex[64] = 0;
    if (g_hash_table_contains(browser_set(&browser_deleting), hex)) continue;
    g_hash_table_add(browser_deleting, g_strdup(hex));
    browser_delete_hex(hex);
  }
  if (d) g_dir_close(d);
  g_free(root);
}

// Whether `partition`'s store on the device is being deleted (this run, or a run before's left so: its tombstone).
static int browser_being_deleted(const char *partition) {
  if (!partition || !*partition) return 0;
  browser_sweep();
  char hex[65];
  mb_browser_partition_hash(partition, NULL, hex);
  if (g_hash_table_contains(browser_set(&browser_deleting), hex)) return 1;
  char *tomb = browser_tombstone_path(hex);
  int there = tomb && g_file_test(tomb, G_FILE_TEST_EXISTS);
  g_free(tomb);
  return there;
}

// A network session kept on the device in `data` and `cache`, its cookies there too (cookies.sqlite: WebKitGTK keeps
// a session's cookies in memory alone unless told), the system's store of passwords (libsecret, which knows no
// partition and which no folder deleted clears) never used; NULL where this WebKitGTK cannot make one so, or runs
// without its sandbox (fail-closed: such a partition is kept for the run alone).
static void *browser_kept_session(const char *data, const char *cache) {
  if (!wk_session_new || !wk_cookie_manager || !wk_cookie_persist || !wk_credentials_kept || sandbox_off) return NULL;
  void *s = wk_session_new(data, cache);
  void *cm = s ? wk_cookie_manager(s) : NULL;
  if (!cm) {
    if (s) g_object_unref(s);
    return NULL;
  }
  char *jar = g_build_filename(data, "cookies.sqlite", NULL);
  wk_cookie_persist(cm, jar, WK_COOKIE_STORAGE_SQLITE);
  g_free(jar);
  wk_credentials_kept(s, FALSE);
  return s;
}

// The network session of the browsers of `partition` ("" the default): its own, ephemeral, made as the first of them
// opens; one kept on the device (`persistent`, a named partition's alone, none being deleted: the caller's to see) in
// its folders there, where this WebKitGTK makes one so (browser_kept_session; else ephemeral too, for the run alone,
// said).
static void *browser_session_of(const char *partition, int persistent) {
  if (!browser_sessions) browser_sessions = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_object_unref);
  const char *p = partition ? partition : "";
  persistent = persistent && *p;
  char *key = persistent ? g_strconcat("\n", p, NULL) : g_strdup(p);
  void *s = g_hash_table_lookup(browser_sessions, key);
  if (!s) {
    char *data = NULL, *cache = NULL;
    int is_kept = 0;
    if (persistent && browser_kept_dirs(p, &data, &cache) && g_mkdir_with_parents(data, 0700) == 0 &&
        g_mkdir_with_parents(cache, 0700) == 0) {
      s = browser_kept_session(data, cache);
      if (s) is_kept = 1;
    }
    if (persistent && !s)
      vlog("views: a browser's partition kept for the run alone (no network session on the device here, as asked)");
    g_free(data), g_free(cache);
    if (!s) s = wk.webkit_network_session_new_ephemeral();
    // (its downloads watched once, as it is made: the session's own handler, let go of with it)
    watch_downloads(s);
    if (is_kept) {
      if (!browser_sessions_kept) browser_sessions_kept = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
      g_hash_table_add(browser_sessions_kept, g_strdup(key));
    }
    g_hash_table_insert(browser_sessions, key, s);
  } else {
    g_free(key);
  }
  return s;
}

// A partition's session's data cleared: its store on the device then deleted (`held[1]`: its hash, or NULL: none to
// delete), the session let go of first (so that nothing of it writes there after).
// A session being cleared before its store's deletion: the session held, the store's hash (NULL: none to delete) and
// its drops as the clearing began.
typedef struct {
  void *session;
  char *hex;
  int drops;
} BrowserClear;

static void browser_cleared(GObject *src, GAsyncResult *res, gpointer data) {
  (void)src, (void)res;
  BrowserClear *c = data;
  if (c->session) g_object_unref(c->session);
  // (its deletion's slot held since the clearing began: its folders now; a drop since makes it done again after)
  if (c->hex) browser_rm_start(c->hex, c->drops);
  g_free(c->hex);
  g_free(c);
}

// `s`'s data cleared, then (`delete_hex` not NULL) that store deleted from the device; `s` held till then.
static void browser_clear(void *s, const char *delete_hex) {
  // (a deletion of it under way already: its data cleared all the same, the deletion left to it, done again after)
  if (delete_hex && g_hash_table_contains(browser_set(&browser_deleting_now), delete_hex)) delete_hex = NULL;
  else if (delete_hex) g_hash_table_add(browser_deleting_now, g_strdup(delete_hex));
  BrowserClear *c = g_new0(BrowserClear, 1);
  c->session = s ? g_object_ref(s) : NULL;
  c->hex = delete_hex ? g_strdup(delete_hex) : NULL;
  c->drops = delete_hex ? browser_drops(delete_hex) : 0;
  void *data = s && wk_session_data && wk_data_clear ? wk_session_data(s) : NULL;
  if (data) wk_data_clear(data, WK_WEBSITE_DATA_ALL, 0, NULL, browser_cleared, c);
  else browser_cleared(NULL, NULL, c);
}

static GHashTable *browser_drop_gens;

static guint browser_drop_gen_of(const char *part) {
  if (!browser_drop_gens) return 0;
  return GPOINTER_TO_UINT(g_hash_table_lookup(browser_drop_gens, part ? part : ""));
}

void mb_host_browser_drop_partition(moonbit_string_t s) {
  // (one no browser may have, a control character in it: none of its data is anywhere; its NUL would end the key)
  for (int32_t i = 0; s && i < Moonbit_array_length(s); i++)
    if (s[i] < 0x20 || s[i] == 0x7f) return;
  char *partition = utf8(s);
  const char *p = partition ? partition : "";
  if (!browser_drop_gens) browser_drop_gens = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
  g_hash_table_replace(browser_drop_gens, g_strdup(p), GUINT_TO_POINTER(browser_drop_gen_of(p) + 1));
  // (a named one's store on the device, a run's before this one's too: being deleted from now till its folders are,
  // at once where no browser keeping it is open, else as the last of them closes; a browser of it opened meanwhile
  // has the run's session of it, never that one)
  char hex[65];
  mb_browser_partition_hash(p, NULL, hex);
  int kept_open = *p && browser_kept_open_hex(hex, NULL);
  if (*p) {
    browser_sweep();
    g_hash_table_add(browser_set(&browser_deleting), g_strdup(hex));
    g_hash_table_replace(browser_set(&browser_drops_of), g_strdup(hex), GINT_TO_POINTER(browser_drops(hex) + 1));
    // (its tombstone, so that a run ended before its deletion is done never takes it up again)
    char *tomb = browser_tombstone_path(hex);
    char *dir = tomb ? g_path_get_dirname(tomb) : NULL;
    if (!tomb || g_mkdir_with_parents(dir, 0700) != 0 || !g_file_set_contents(tomb, "", 0, NULL))
      vlog("views: a browser partition's tombstone not written: its deletion kept for this run alone");
    g_free(dir), g_free(tomb);
  }
  for (int keep = 0; keep < 2; keep++) {
    if (keep && !*p) break;
    char *key = keep ? g_strconcat("\n", p, NULL) : g_strdup(p);
    void *old = browser_sessions ? g_hash_table_lookup(browser_sessions, key) : NULL;
    int delete_now = keep && !kept_open;
    if (old) {
      // (what its browsers still open hold cleared: their cookies, storage and cache; the session theirs till they
      // close; the run's let go of, a browser opened after has a new one)
      browser_clear(old, delete_now ? hex : NULL);
      if (!keep || delete_now) {
        g_hash_table_remove(browser_sessions, key);
        if (browser_sessions_kept) g_hash_table_remove(browser_sessions_kept, key);
      }
    } else if (delete_now) {
      browser_delete_hex(hex);
    }
    g_free(key);
  }
  vlog("views: browser partition dropped (%zu bytes)", strlen(p));
  g_free(partition);
}

static const double kBrowserCookieMaxExpires = 253402300799.0;

static int linux_cookie_has_ctl(const char *s) {
  for (; s && *s; s++) {
    unsigned char c = (unsigned char)*s;
    if (c < 0x20 || c == 0x7f) return 1;
  }
  return 0;
}

int32_t mb_host_browser_set_cookies(moonbit_string_t part_s, int32_t persistent, moonbit_string_t json_s) {
  for (int32_t i = 0; part_s && i < Moonbit_array_length(part_s); i++)
    if (part_s[i] < 0x20 || part_s[i] == 0x7f) return 0;
  if (!wk_here() || !wk_cookie_manager || !wk_cookie_add) return 0;
  const MbSoupApi *soup = mb_soup_load();
  if (!soup) return 0;
  char *partition = utf8(part_s);
  char *js = utf8(json_s);
  const char *p = js ? js : "";
  jv root;
  if (!jparse(&p, &root, 0)) {
    jv_free(&root);
    g_free(partition);
    g_free(js);
    return 0;
  }
  jws(&p);
  if (*p != 0 || root.kind != 'a') {
    jv_free(&root);
    g_free(partition);
    g_free(js);
    return 0;
  }
  SoupCookie **built = root.n > 0 ? g_new0(SoupCookie *, (gsize)root.n) : NULL;
  int ok = 1;
  for (int i = 0; i < root.n; i++) {
    const jv *item = &root.at[i];
    if (item->kind != 'o') { ok = 0; break; }
    const jv *nv = jget(item, "name"), *vv = jget(item, "value"), *dv = jget(item, "domain");
    if (!nv || nv->kind != 's' || !vv || vv->kind != 's' || !dv || dv->kind != 's') { ok = 0; break; }
    const char *name = nv->s ? nv->s : "";
    const char *val = vv->s ? vv->s : "";
    const char *dom = dv->s ? dv->s : "";
    const char *path = jtext(item, "path");
    if (!*path) path = "/";
    if (!*name || !*dom || path[0] != '/' || linux_cookie_has_ctl(name) || linux_cookie_has_ctl(val) ||
        linux_cookie_has_ctl(dom) || linux_cookie_has_ctl(path)) {
      ok = 0;
      break;
    }
    const jv *sv = jget(item, "secure"), *hv = jget(item, "httpOnly"), *ev = jget(item, "expires"),
             *ssv = jget(item, "sameSite");
    int secure = sv && sv->kind == 't';
    int http_only = hv && hv->kind == 't';
    double expires = 0.0;
    if (ev && ev->kind == 'n') {
      expires = strtod(ev->s, NULL);
      if (!isfinite(expires) || expires > kBrowserCookieMaxExpires) { ok = 0; break; }
    }
    MbSoupSameSitePolicy ss = MB_SOUP_SAME_SITE_LAX;
    if (ssv) {
      if (ssv->kind != 's' || !ssv->s || !*ssv->s) { ok = 0; break; }
      if (!g_ascii_strcasecmp(ssv->s, "lax")) ss = MB_SOUP_SAME_SITE_LAX;
      else if (!g_ascii_strcasecmp(ssv->s, "strict")) ss = MB_SOUP_SAME_SITE_STRICT;
      else if (!g_ascii_strcasecmp(ssv->s, "none")) {
        if (!secure) { ok = 0; break; }
        ss = MB_SOUP_SAME_SITE_NONE;
      } else {
        ok = 0;
        break;
      }
    }
    SoupCookie *ck = soup->soup_cookie_new(name, val, dom, path, -1);
    if (!ck) { ok = 0; break; }
    soup->soup_cookie_set_secure(ck, secure ? TRUE : FALSE);
    soup->soup_cookie_set_http_only(ck, http_only ? TRUE : FALSE);
    if (expires > 0.0) {
      GDateTime *dt = g_date_time_new_from_unix_utc((gint64)llround(expires));
      if (!dt) {
        soup->soup_cookie_free(ck);
        ok = 0;
        break;
      }
      soup->soup_cookie_set_expires(ck, dt);
      g_date_time_unref(dt);
    }
    soup->soup_cookie_set_same_site_policy(ck, ss);
    built[i] = ck;
  }
  const char *part = partition ? partition : "";
  int eff_persistent = (persistent != 0) && *part && !browser_being_deleted(part);
  void *sess = ok ? browser_session_of(part, eff_persistent) : NULL;
  void *cm = sess ? wk_cookie_manager(sess) : NULL;
  if (!cm) ok = 0;
  for (int i = 0; i < root.n; i++) {
    if (!built[i]) continue;
    if (ok) wk_cookie_add(cm, built[i], NULL, NULL, NULL);
    soup->soup_cookie_free(built[i]);
  }
  g_free(built);
  jv_free(&root);
  g_free(partition);
  g_free(js);
  return ok ? 1 : 0;
}

extern void mb_post(const char *channel, const char *json, size_t len, const uint8_t *bytes, size_t blen);

static int32_t linux_cookie_next_req = 1;

static int32_t linux_cookie_alloc_req(void) {
  int32_t id = linux_cookie_next_req;
  linux_cookie_next_req = (linux_cookie_next_req >= INT32_MAX || linux_cookie_next_req <= 0) ? 1 : (linux_cookie_next_req + 1);
  return id;
}

static const MbSoupApi *linux_cookie_soup_override = NULL;

static const MbSoupApi *linux_cookie_soup(void) {
  return linux_cookie_soup_override ? linux_cookie_soup_override : mb_soup_load();
}

static char *linux_cookie_slot_key(const char *domain, const char *path, const char *name) {
  const char *d = domain ? domain : "";
  const char *p = (path && *path) ? path : "/";
  const char *n = name ? name : "";
  size_t dl = strlen(d), pl = strlen(p), nl = strlen(n);
  char *out = g_malloc(dl + pl + nl + 3);
  for (size_t i = 0; i < dl; i++) {
    unsigned char c = (unsigned char)d[i];
    out[i] = (c >= 'A' && c <= 'Z') ? (char)(c + 32) : (char)c;
  }
  out[dl] = '\n';
  memcpy(out + dl + 1, p, pl);
  out[dl + 1 + pl] = '\n';
  memcpy(out + dl + 2 + pl, n, nl + 1);
  return out;
}

static void *linux_cookie_open_session(const char *part, int want_persistent, int create_if_missing,
                                       int *empty_out, const char **err_out) {
  if (empty_out) *empty_out = 0;
  if (!wk_here() || !wk_cookie_manager) {
    if (err_out) *err_out = "WebKitGTK cookie manager unavailable";
    return NULL;
  }
  const char *p = part ? part : "";
  int eff_persistent = (want_persistent != 0) && *p;
  if (!eff_persistent) {
    if (!create_if_missing) {
      void *cached = browser_sessions ? g_hash_table_lookup(browser_sessions, p) : NULL;
      if (!cached) {
        if (empty_out) *empty_out = 1;
        return NULL;
      }
      return cached;
    }
    return browser_session_of(p, 0);
  }
  if (browser_being_deleted(p)) {
    if (err_out) *err_out = "persistent partition is being deleted";
    return NULL;
  }
  if (!wk_session_new || !wk_cookie_persist || !wk_credentials_kept || sandbox_off) {
    if (err_out) *err_out = "persistent cookie store unavailable";
    return NULL;
  }
  if (!browser_sessions) browser_sessions = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_object_unref);
  char *key = g_strconcat("\n", p, NULL);
  void *s = g_hash_table_lookup(browser_sessions, key);
  if (s) {
    int is_kept = (browser_sessions_kept != NULL && g_hash_table_contains(browser_sessions_kept, key));
    if (wk_session_is_ephemeral && wk_session_is_ephemeral(s)) is_kept = 0;
    g_free(key);
    if (!is_kept) {
      if (err_out) *err_out = "persistent cookie store unavailable (session is ephemeral)";
      return NULL;
    }
    return s;
  }
  char *data = NULL, *cache = NULL;
  if (!browser_kept_dirs(p, &data, &cache)) {
    g_free(data);
    g_free(cache);
    g_free(key);
    if (err_out) *err_out = "failed to resolve persistent cookie store directory";
    return NULL;
  }
  if (!create_if_missing) {
    if (!data) {
      g_free(cache);
      g_free(key);
      if (err_out) *err_out = "failed to resolve persistent cookie store directory";
      return NULL;
    }
    GStatBuf st;
    if (g_stat(data, &st) != 0) {
      int st_err = errno;
      g_free(data);
      g_free(cache);
      g_free(key);
      if (st_err == ENOENT || st_err == ENOTDIR) {
        if (empty_out) *empty_out = 1;
        return NULL;
      }
      if (err_out) *err_out = "persistent cookie store directory inaccessible";
      return NULL;
    }
  }
  if (g_mkdir_with_parents(data, 0700) == 0 && g_mkdir_with_parents(cache, 0700) == 0) {
    s = browser_kept_session(data, cache);
  }
  g_free(data);
  g_free(cache);
  if (!s) {
    g_free(key);
    if (err_out) *err_out = "failed to open persistent cookie store";
    return NULL;
  }
  watch_downloads(s);
  if (!browser_sessions_kept) browser_sessions_kept = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
  g_hash_table_add(browser_sessions_kept, g_strdup(key));
  g_hash_table_insert(browser_sessions, key, s);
  return s;
}

static char *linux_cookie_build_get_err(int32_t req_id, const char *err) {
  GString *o = g_string_new(NULL);
  g_string_append_printf(o, "{\"browser_cookies_get\":{\"id\":%d,\"ok\":false,\"error\":", req_id);
  jquote(o, err ? err : "cookie query failed");
  g_string_append(o, ",\"cookies\":[]}}");
  return g_string_free(o, FALSE);
}

static char *linux_cookie_build_get_empty(int32_t req_id) {
  return g_strdup_printf("{\"browser_cookies_get\":{\"id\":%d,\"ok\":true,\"error\":\"\",\"cookies\":[]}}", req_id);
}

typedef struct {
  int32_t index;
  char *name;
  char *domain;
  char *path;
  char *slot_key;
  SoupCookie *cookie;
  int status;  // 0: pending/written, 1: skipped, 2: failed; of a deletion: 0 not found, 1 deleted, 2 there still
  char *error;
  char *key_site;  // (a deletion's: the partition key it was asked with, which this store tells of no cookie)
  int key_cross;
} LinuxCookieItem;

typedef struct LinuxCookieOp {
  int32_t req_id;
  int is_set;
  int is_delete, deleted;  // (deleted: asked of all it has, the store being read again)
  char *partition;
  char *qkey;
  int want_persistent;
  int skip_existing;
  guint drop_gen;
  void *session;
  void *cm;
  const MbSoupApi *soup;
  LinuxCookieItem *items;
  int count;
  int valid_count;
  int remaining;
} LinuxCookieOp;

static GHashTable *linux_cookie_queues;

static void linux_cookie_op_free(LinuxCookieOp *op) {
  if (!op) return;
  for (int i = 0; i < op->count; i++) {
    if (op->items[i].cookie && op->soup) op->soup->soup_cookie_free(op->items[i].cookie);
    g_free(op->items[i].name);
    g_free(op->items[i].domain);
    g_free(op->items[i].path);
    g_free(op->items[i].slot_key);
    g_free(op->items[i].error);
    g_free(op->items[i].key_site);
  }
  g_free(op->items);
  if (op->cm) g_object_unref(op->cm);
  if (op->session) g_object_unref(op->session);
  g_free(op->partition);
  g_free(op->qkey);
  g_free(op);
}

static char *linux_cookie_build_set_result(LinuxCookieOp *op, int ok, const char *err) {
  GString *o = g_string_new(NULL);
  int written = 0, skipped = 0, failed = 0;
  if (ok) {
    for (int i = 0; i < op->count; i++) {
      if (op->items[i].status == 0) written++;
      else if (op->items[i].status == 1) skipped++;
      else failed++;
    }
  }
  g_string_append_printf(o, "{\"browser_cookies_set\":{\"id\":%d,\"ok\":%s,\"error\":", op->req_id,
                         ok ? "true" : "false");
  jquote(o, err ? err : "");
  g_string_append_printf(o, ",\"written\":%d,\"skipped\":%d,\"failed\":%d,\"items\":[", written, skipped, failed);
  if (ok) {
    for (int i = 0; i < op->count; i++) {
      const LinuxCookieItem *it = &op->items[i];
      const char *st = it->status == 0 ? "written" : (it->status == 1 ? "skipped" : "failed");
      if (i > 0) g_string_append_c(o, ',');
      g_string_append_printf(o, "{\"i\":%d,\"name\":", it->index);
      jquote(o, it->name ? it->name : "");
      g_string_append(o, ",\"domain\":");
      jquote(o, it->domain ? it->domain : "");
      g_string_append(o, ",\"path\":");
      jquote(o, it->path ? it->path : "/");
      g_string_append_printf(o, ",\"status\":\"%s\",\"error\":", st);
      jquote(o, it->error ? it->error : "");
      g_string_append_c(o, '}');
    }
  }
  g_string_append(o, "]}}");
  return g_string_free(o, FALSE);
}

static void linux_cookie_pump_queue(const char *qkey);

static gboolean linux_cookie_pump_idle_cb(gpointer data) {
  char *qkey = data;
  linux_cookie_pump_queue(qkey);
  g_free(qkey);
  return G_SOURCE_REMOVE;
}

static void linux_cookie_op_done(LinuxCookieOp *op) {
  char *qkey = g_strdup(op->qkey);
  GQueue *q = linux_cookie_queues ? g_hash_table_lookup(linux_cookie_queues, qkey) : NULL;
  if (q && g_queue_peek_head(q) == op) {
    g_queue_pop_head(q);
  }
  linux_cookie_op_free(op);
  if (q && !g_queue_is_empty(q)) {
    g_idle_add(linux_cookie_pump_idle_cb, qkey);
  } else {
    if (q && linux_cookie_queues) {
      g_hash_table_remove(linux_cookie_queues, qkey);
      g_queue_free(q);
    }
    g_free(qkey);
  }
}

static void linux_cookie_finish_get_msg(LinuxCookieOp *op, char *msg) {
  mb_post("system", msg, strlen(msg), NULL, 0);
  g_free(msg);
  linux_cookie_op_done(op);
}

static void linux_cookie_finish_set(LinuxCookieOp *op, int ok, const char *err) {
  char *msg = linux_cookie_build_set_result(op, ok, err);
  mb_post("system", msg, strlen(msg), NULL, 0);
  g_free(msg);
  linux_cookie_op_done(op);
}

// ---- a deletion (mb_host_browser_delete_cookies) ----
static void linux_cookie_finish_delete(LinuxCookieOp *op, const char *err) {
  static const char *const said[] = {"not_found", "deleted", "still_there"};
  GString *o = g_string_new(NULL);
  g_string_append_printf(o, "{\"browser_cookies_delete\":{\"id\":%d,\"ok\":%s,\"error\":", op->req_id, err ? "false" : "true");
  jquote(o, err ? err : "");
  g_string_append(o, ",\"items\":[");
  for (int i = 0; !err && i < op->count; i++) {
    const LinuxCookieItem *it = &op->items[i];
    g_string_append_printf(o, "%s{\"i\":%d,\"name\":", i ? "," : "", i);
    jquote(o, it->name);
    g_string_append(o, ",\"domain\":");
    jquote(o, it->domain);
    g_string_append(o, ",\"path\":");
    jquote(o, it->path);
    if (it->key_site) {
      g_string_append(o, ",\"partitionKey\":{\"site\":");
      jquote(o, it->key_site);
      g_string_append_printf(o, ",\"cross\":%s}", it->key_cross ? "true" : "false");
    }
    g_string_append_printf(o, ",\"status\":\"%s\",\"error\":", said[it->status]);
    jquote(o, it->error ? it->error : "");
    g_string_append_c(o, '}');
  }
  g_string_append(o, "]}}");
  linux_cookie_finish_get_msg(op, g_string_free(o, FALSE));
}

static void linux_on_delete_read(GObject *src, GAsyncResult *res, gpointer data);

static void linux_on_delete_one(GObject *src, GAsyncResult *res, gpointer data) {
  (void)src;
  LinuxCookieOp *op = data;
  GError *err = NULL;
  // (what the store has once all are asked is what is told, not this)
  if (!wk_cookie_delete_finish(op->cm, res, &err)) vlog("view: a cookie not deleted: %s", err ? err->message : "?");
  if (err) g_error_free(err);
  if (--op->remaining == 0) {
    op->deleted = 1;
    wk_cookie_get_all(op->cm, NULL, linux_on_delete_read, op);
  }
}

// The store read: first for the cookies asked, each deleted as it is there; then again, for what became of them.
static void linux_on_delete_read(GObject *src, GAsyncResult *res, gpointer data) {
  (void)src;
  LinuxCookieOp *op = data;
  GError *err = NULL;
  GList *list = wk_cookie_get_all_finish(op->cm, res, &err);
  int dropped = browser_drop_gen_of(op->partition) != op->drop_gen ||
                (op->want_persistent && browser_being_deleted(op->partition));
  char *why = dropped ? g_strdup("partition dropped") : err ? g_strdup(err->message) : NULL;
  if (err) g_error_free(err);
  GPtrArray *ask = g_ptr_array_new();
  GHashTable *there = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
  for (GList *l = why ? NULL : list; l; l = l->next) {
    if (!l->data) continue;
    char *k = linux_cookie_slot_key(op->soup->soup_cookie_get_domain(l->data), op->soup->soup_cookie_get_path(l->data),
                                    op->soup->soup_cookie_get_name(l->data));
    int asked = 0;
    for (int i = 0; i < op->count; i++) asked |= !op->items[i].key_site && !strcmp(op->items[i].slot_key, k);
    if (asked) g_ptr_array_add(ask, l->data);
    g_hash_table_add(there, k);
  }
  for (int i = 0; i < op->count; i++) {
    LinuxCookieItem *it = &op->items[i];
    if (it->key_site) {
      it->status = 2;
      if (!it->error) it->error = g_strdup("WebKitGTK tells no cookie's partition key");
    } else if (g_hash_table_contains(there, it->slot_key)) {
      it->status = 2;
    } else if (it->status == 2) {
      it->status = 1;
    }
  }
  g_hash_table_destroy(there);
  if (why || op->deleted || ask->len == 0) {
    linux_cookie_finish_delete(op, why);
  } else {
    // (held while they are asked: one's end may come before the next is)
    op->remaining = (int)ask->len;
    void *cm = op->cm;
    for (guint i = 0; i < ask->len; i++) wk_cookie_delete(cm, g_ptr_array_index(ask, i), NULL, linux_on_delete_one, op);
  }
  g_free(why);
  g_ptr_array_free(ask, TRUE);
  if (list) g_list_free_full(list, (GDestroyNotify)linux_cookie_soup()->soup_cookie_free);
}

static void linux_on_get_all_cookies(GObject *src, GAsyncResult *res, gpointer data) {
  (void)src;
  LinuxCookieOp *op = data;
  GError *err = NULL;
  GList *list = wk_cookie_get_all_finish(op->cm, res, &err);
  if (browser_drop_gen_of(op->partition) != op->drop_gen ||
      (op->want_persistent && browser_being_deleted(op->partition))) {
    if (err) g_error_free(err);
    if (list) g_list_free_full(list, (GDestroyNotify)op->soup->soup_cookie_free);
    linux_cookie_finish_get_msg(op, linux_cookie_build_get_err(op->req_id, "partition dropped"));
    return;
  }
  if (err) {
    char *msg = linux_cookie_build_get_err(op->req_id, err->message ? err->message : "get_all_cookies failed");
    g_error_free(err);
    if (list) g_list_free_full(list, (GDestroyNotify)op->soup->soup_cookie_free);
    linux_cookie_finish_get_msg(op, msg);
    return;
  }
  GString *o = g_string_new(NULL);
  g_string_append_printf(o, "{\"browser_cookies_get\":{\"id\":%d,\"ok\":true,\"error\":\"\",\"cookies\":[", op->req_id);
  int first = 1;
  for (GList *l = list; l; l = l->next) {
    SoupCookie *ck = (SoupCookie *)l->data;
    if (!ck) continue;
    const char *name = op->soup->soup_cookie_get_name(ck);
    const char *dom = op->soup->soup_cookie_get_domain(ck);
    const char *path = op->soup->soup_cookie_get_path(ck);
    if (!name) name = "";
    if (!dom) dom = "";
    if (!path || !*path) path = "/";
    int host_only = dom[0] != '.';
    int secure = op->soup->soup_cookie_get_secure(ck) ? 1 : 0;
    int http_only = op->soup->soup_cookie_get_http_only(ck) ? 1 : 0;
    GDateTime *dt = op->soup->soup_cookie_get_expires(ck);
    double exp = dt ? (double)g_date_time_to_unix(dt) : 0.0;
    if (!isfinite(exp) || exp < 0.0) exp = 0.0;
    MbSoupSameSitePolicy ssp = op->soup->soup_cookie_get_same_site_policy(ck);
    const char *ss = ssp == MB_SOUP_SAME_SITE_STRICT ? "strict" : (ssp == MB_SOUP_SAME_SITE_NONE ? "none" : "lax");
    if (!first) g_string_append_c(o, ',');
    first = 0;
    g_string_append(o, "{\"name\":");
    jquote(o, name);
    g_string_append(o, ",\"domain\":");
    jquote(o, dom);
    g_string_append(o, ",\"path\":");
    jquote(o, path);
    g_string_append_printf(o, ",\"hostOnly\":%s,\"secure\":%s,\"httpOnly\":%s,\"expires\":%.0f,\"sameSite\":\"%s\"}",
                           host_only ? "true" : "false", secure ? "true" : "false", http_only ? "true" : "false", exp, ss);
  }
  g_string_append(o, "]}}");
  if (list) g_list_free_full(list, (GDestroyNotify)op->soup->soup_cookie_free);
  char *msg = g_string_free(o, FALSE);
  linux_cookie_finish_get_msg(op, msg);
}

typedef struct {
  LinuxCookieOp *op;
  int pos;
} LinuxCookieAddCtx;

static void linux_on_add_one(GObject *src, GAsyncResult *res, gpointer data) {
  (void)src;
  LinuxCookieAddCtx *ctx = data;
  LinuxCookieOp *op = ctx->op;
  int pos = ctx->pos;
  g_free(ctx);
  GError *err = NULL;
  gboolean added = wk_cookie_add_finish(op->cm, res, &err);
  if (!added || err) {
    op->items[pos].status = 2;
    g_free(op->items[pos].error);
    op->items[pos].error = g_strdup((err && err->message) ? err->message : "webkit_cookie_manager_add_cookie failed");
    if (err) g_error_free(err);
  } else {
    op->items[pos].status = 0;
  }
  op->remaining--;
  if (op->remaining == 0) {
    if (browser_drop_gen_of(op->partition) != op->drop_gen ||
        (op->want_persistent && browser_being_deleted(op->partition))) {
      linux_cookie_finish_set(op, 0, "partition dropped");
    } else {
      linux_cookie_finish_set(op, 1, "");
    }
  }
}

static void linux_cookie_set_dispatch(LinuxCookieOp *op, GHashTable *existing) {
  if (browser_drop_gen_of(op->partition) != op->drop_gen ||
      (op->want_persistent && browser_being_deleted(op->partition))) {
    linux_cookie_finish_set(op, 0, "partition dropped");
    return;
  }
  int to_send = 0;
  for (int i = 0; i < op->count; i++) {
    LinuxCookieItem *it = &op->items[i];
    if (it->status != 0 || !it->cookie) continue;
    if (existing && it->slot_key && g_hash_table_contains(existing, it->slot_key)) {
      it->status = 1;
      op->soup->soup_cookie_free(it->cookie);
      it->cookie = NULL;
    } else {
      to_send++;
    }
  }
  if (to_send == 0) {
    linux_cookie_finish_set(op, 1, "");
    return;
  }
  op->remaining = to_send;
  for (int i = 0; i < op->count; i++) {
    LinuxCookieItem *it = &op->items[i];
    if (it->status != 0 || !it->cookie) continue;
    SoupCookie *ck = it->cookie;
    it->cookie = NULL;
    LinuxCookieAddCtx *ctx = g_new0(LinuxCookieAddCtx, 1);
    ctx->op = op;
    ctx->pos = i;
    wk_cookie_add(op->cm, ck, NULL, linux_on_add_one, ctx);
    op->soup->soup_cookie_free(ck);
  }
}

static void linux_on_set_existing(GObject *src, GAsyncResult *res, gpointer data) {
  (void)src;
  LinuxCookieOp *op = data;
  GError *err = NULL;
  GList *list = wk_cookie_get_all_finish(op->cm, res, &err);
  if (browser_drop_gen_of(op->partition) != op->drop_gen ||
      (op->want_persistent && browser_being_deleted(op->partition))) {
    if (err) g_error_free(err);
    if (list) g_list_free_full(list, (GDestroyNotify)op->soup->soup_cookie_free);
    linux_cookie_finish_set(op, 0, "partition dropped");
    return;
  }
  if (err) {
    char *emsg = g_strdup(err->message ? err->message : "get_all_cookies failed before skip_existing write");
    g_error_free(err);
    if (list) g_list_free_full(list, (GDestroyNotify)op->soup->soup_cookie_free);
    linux_cookie_finish_set(op, 0, emsg);
    g_free(emsg);
    return;
  }
  GHashTable *existing = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
  for (GList *l = list; l; l = l->next) {
    SoupCookie *ck = (SoupCookie *)l->data;
    if (!ck) continue;
    char *k = linux_cookie_slot_key(op->soup->soup_cookie_get_domain(ck), op->soup->soup_cookie_get_path(ck),
                                    op->soup->soup_cookie_get_name(ck));
    g_hash_table_add(existing, k);
  }
  if (list) g_list_free_full(list, (GDestroyNotify)op->soup->soup_cookie_free);
  linux_cookie_set_dispatch(op, existing);
  g_hash_table_destroy(existing);
}

static void linux_cookie_pump_queue(const char *qkey) {
  GQueue *q = linux_cookie_queues ? g_hash_table_lookup(linux_cookie_queues, qkey) : NULL;
  if (!q || g_queue_is_empty(q)) return;
  LinuxCookieOp *op = g_queue_peek_head(q);
  if (browser_drop_gen_of(op->partition) != op->drop_gen ||
      (op->want_persistent && browser_being_deleted(op->partition))) {
    if (op->is_set) linux_cookie_finish_set(op, 0, "partition dropped");
    else if (op->is_delete) linux_cookie_finish_delete(op, "partition dropped");
    else linux_cookie_finish_get_msg(op, linux_cookie_build_get_err(op->req_id, "partition dropped"));
    return;
  }
  const MbSoupApi *soup = op->soup ? op->soup : linux_cookie_soup();
  if (!soup) {
    if (op->is_set) linux_cookie_finish_set(op, 0, "libsoup-3.0 unavailable");
    else if (op->is_delete) linux_cookie_finish_delete(op, "libsoup-3.0 unavailable");
    else linux_cookie_finish_get_msg(op, linux_cookie_build_get_err(op->req_id, "libsoup-3.0 unavailable"));
    return;
  }
  op->soup = soup;
  if (op->is_delete) {
    if (!wk_here() || !wk_cookie_manager || !wk_cookie_get_all || !wk_cookie_get_all_finish || !wk_cookie_delete ||
        !wk_cookie_delete_finish) {
      linux_cookie_finish_delete(op, "webkit_cookie_manager_delete_cookie unavailable");
      return;
    }
    int is_empty = 0;
    const char *err = NULL;
    void *sess = linux_cookie_open_session(op->partition, op->want_persistent, 0, &is_empty, &err);
    void *cm = !is_empty && sess ? wk_cookie_manager(sess) : NULL;
    if (!cm) {
      linux_cookie_finish_delete(op, is_empty ? NULL : err ? err : "cookie manager unavailable");
      return;
    }
    op->session = g_object_ref(sess);
    op->cm = g_object_ref(cm);
    wk_cookie_get_all(cm, NULL, linux_on_delete_read, op);
    return;
  }
  if (!op->is_set) {
    if (!wk_here() || !wk_cookie_manager || !wk_cookie_get_all || !wk_cookie_get_all_finish) {
      linux_cookie_finish_get_msg(op, linux_cookie_build_get_err(op->req_id, "webkit_cookie_manager_get_all_cookies unavailable"));
      return;
    }
    int is_empty = 0;
    const char *err = NULL;
    void *sess = linux_cookie_open_session(op->partition, op->want_persistent, 0, &is_empty, &err);
    if (is_empty) {
      linux_cookie_finish_get_msg(op, linux_cookie_build_get_empty(op->req_id));
      return;
    }
    void *cm = sess ? wk_cookie_manager(sess) : NULL;
    if (!cm) {
      linux_cookie_finish_get_msg(op, linux_cookie_build_get_err(op->req_id, err ? err : "cookie manager unavailable"));
      return;
    }
    op->session = g_object_ref(sess);
    op->cm = g_object_ref(cm);
    wk_cookie_get_all(cm, NULL, linux_on_get_all_cookies, op);
    return;
  }

  if (!wk_here() || !wk_cookie_manager || !wk_cookie_add || !wk_cookie_add_finish) {
    linux_cookie_finish_set(op, 0, "webkit_cookie_manager_add_cookie unavailable");
    return;
  }
  if (op->skip_existing && (!wk_cookie_get_all || !wk_cookie_get_all_finish)) {
    linux_cookie_finish_set(op, 0, "webkit_cookie_manager_get_all_cookies unavailable for skip_existing");
    return;
  }
  int is_empty = 0;
  const char *err = NULL;
  void *sess = linux_cookie_open_session(op->partition, op->want_persistent, 1, &is_empty, &err);
  void *cm = sess ? wk_cookie_manager(sess) : NULL;
  if (!cm) {
    linux_cookie_finish_set(op, 0, err ? err : "cookie manager unavailable");
    return;
  }
  op->session = g_object_ref(sess);
  op->cm = g_object_ref(cm);
  if (op->skip_existing && op->valid_count > 0) {
    wk_cookie_get_all(cm, NULL, linux_on_set_existing, op);
  } else {
    linux_cookie_set_dispatch(op, NULL);
  }
}

static void linux_cookie_enqueue(LinuxCookieOp *op) {
  if (!linux_cookie_queues) linux_cookie_queues = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
  op->qkey = g_strdup_printf("%c:%s", op->want_persistent ? 'p' : 'e', op->partition ? op->partition : "");
  GQueue *q = g_hash_table_lookup(linux_cookie_queues, op->qkey);
  if (!q) {
    q = g_queue_new();
    g_hash_table_insert(linux_cookie_queues, g_strdup(op->qkey), q);
  }
  g_queue_push_tail(q, op);
  if (g_queue_get_length(q) == 1) {
    g_idle_add(linux_cookie_pump_idle_cb, g_strdup(op->qkey));
  }
}

static int wk_isolated_probe(void) {
  if (wk_state < 0) return 0;
  if (wk_state > 0) {
    return wk.webkit_user_script_new_for_world &&
           wk.webkit_user_content_manager_register_script_message_handler &&
           wk.webkit_web_view_evaluate_javascript && wk_jsc_to_bytes;
  }
  static gsize iso_once;  // 1 not available, 2 available
  if (g_once_init_enter(&iso_once)) {
    gsize found = 1;
    if (mb_host_web_view_available()) {
      void *h = dlopen("libwebkitgtk-6.0.so.4", RTLD_NOW | RTLD_LOCAL);
      if (h) {
        if (dlsym(h, "webkit_user_script_new_for_world") &&
            dlsym(h, "webkit_user_content_manager_register_script_message_handler") &&
            dlsym(h, "webkit_web_view_evaluate_javascript") &&
            dlsym(h, "jsc_value_to_string_as_bytes"))
          found = 2;
        dlclose(h);
      }
    }
    g_once_init_leave(&iso_once, found);
  }
  return iso_once == 2;
}

int32_t mb_host_browser_caps(void) {
  int32_t caps = 8;  // muted, set_muted
  // Probes the isolated-world symbols separately from WK_FNS without creating a web context.
  if (wk_isolated_probe()) caps |= 64;
  return caps;
}
void mb_host_set_browser_popup(mb_browser_popup_fn f) { (void)f; }  // (no popups here)
void mb_host_browser_prewarm(moonbit_string_t s, int32_t persistent) { (void)s; (void)persistent; }  // (desktop Linux host no-op)

int32_t mb_host_browser_get_cookies(moonbit_string_t part_s, int32_t persistent) {
  for (int32_t i = 0; part_s && i < Moonbit_array_length(part_s); i++)
    if (part_s[i] < 0x20 || part_s[i] == 0x7f) return 0;
  char *partition = utf8(part_s);
  const char *p = partition ? partition : "";
  LinuxCookieOp *op = g_new0(LinuxCookieOp, 1);
  op->req_id = linux_cookie_alloc_req();
  op->is_set = 0;
  op->partition = partition ? partition : g_strdup("");
  op->want_persistent = (persistent != 0) && *p;
  op->drop_gen = browser_drop_gen_of(p);
  int32_t req_id = op->req_id;
  linux_cookie_enqueue(op);
  return req_id;
}

int32_t mb_host_browser_cookies_for_url_supported(void) { return 0; }

int32_t mb_host_browser_get_cookies_for_url(moonbit_string_t part_s, int32_t persistent, moonbit_string_t url_s) {
  (void)part_s;
  (void)persistent;
  (void)url_s;
  return 0;
}

int32_t mb_host_browser_delete_cookies(moonbit_string_t part_s, int32_t persistent, moonbit_string_t json_s) {
  for (int32_t i = 0; part_s && i < Moonbit_array_length(part_s); i++)
    if (part_s[i] < 0x20 || part_s[i] == 0x7f) return 0;
  char *js = utf8(json_s);
  const char *p = js ? js : "";
  jv root;
  int read = jparse(&p, &root, 0) && root.kind == 'a';
  LinuxCookieOp *op = read ? g_new0(LinuxCookieOp, 1) : NULL;
  int32_t req_id = 0;
  if (op) {
    char *partition = utf8(part_s);
    op->req_id = req_id = linux_cookie_alloc_req();
    op->is_delete = 1;
    op->partition = partition ? partition : g_strdup("");
    op->want_persistent = (persistent != 0) && *op->partition;
    op->drop_gen = browser_drop_gen_of(op->partition);
    op->count = root.n;
    op->items = root.n > 0 ? g_new0(LinuxCookieItem, (gsize)root.n) : NULL;
    for (int i = 0; i < root.n; i++) {
      LinuxCookieItem *it = &op->items[i];
      const jv *item = &root.at[i], *key = item->kind == 'o' ? jget(item, "partitionKey") : NULL;
      it->name = g_strdup(item->kind == 'o' ? jtext(item, "name") : "");
      it->domain = g_strdup(item->kind == 'o' ? jtext(item, "domain") : "");
      it->path = g_strdup(item->kind == 'o' && *jtext(item, "path") ? jtext(item, "path") : "/");
      it->slot_key = linux_cookie_slot_key(it->domain, it->path, it->name);
      if (key && key->kind == 'o') {
        const jv *cross = jget(key, "cross");
        it->key_site = g_strdup(jtext(key, "site"));
        it->key_cross = cross && cross->kind == 't';
      }
    }
    linux_cookie_enqueue(op);
  }
  jv_free(&root);
  g_free(js);
  return req_id;
}

int32_t mb_host_browser_set_cookies_async(moonbit_string_t part_s, int32_t persistent, int32_t skip_existing,
                                          moonbit_string_t json_s) {
  for (int32_t i = 0; part_s && i < Moonbit_array_length(part_s); i++)
    if (part_s[i] < 0x20 || part_s[i] == 0x7f) return 0;
  char *js = utf8(json_s);
  const char *p = js ? js : "";
  jv root;
  if (!jparse(&p, &root, 0)) {
    jv_free(&root);
    g_free(js);
    return 0;
  }
  jws(&p);
  if (*p != 0 || root.kind != 'a') {
    jv_free(&root);
    g_free(js);
    return 0;
  }
  char *partition = utf8(part_s);
  const char *part = partition ? partition : "";
  LinuxCookieOp *op = g_new0(LinuxCookieOp, 1);
  op->req_id = linux_cookie_alloc_req();
  op->is_set = 1;
  op->partition = partition ? partition : g_strdup("");
  op->want_persistent = (persistent != 0) && *part;
  op->skip_existing = skip_existing != 0;
  op->drop_gen = browser_drop_gen_of(part);
  op->soup = linux_cookie_soup();
  if (!op->soup) {
    jv_free(&root);
    g_free(js);
    int32_t req_id = op->req_id;
    linux_cookie_enqueue(op);
    return req_id;
  }
  op->count = root.n;
  op->items = root.n > 0 ? g_new0(LinuxCookieItem, (gsize)root.n) : NULL;

  int valid_count = 0;
  for (int i = 0; i < root.n; i++) {
    LinuxCookieItem *it = &op->items[i];
    it->index = i;
    const jv *item = &root.at[i];
    if (item->kind != 'o') {
      it->name = g_strdup("");
      it->domain = g_strdup("");
      it->path = g_strdup("/");
      it->status = 2;
      it->error = g_strdup("cookie entry is not an object");
      continue;
    }
    const jv *iv = jget(item, "i");
    if (iv && iv->kind == 'n' && iv->s) it->index = (int32_t)strtol(iv->s, NULL, 10);
    const char *name = jtext(item, "name");
    const char *dom = jtext(item, "domain");
    const char *path = jtext(item, "path");
    if (!*path) path = "/";
    const jv *hov = jget(item, "hostOnly");
    char *dom_buf = NULL;
    if (hov) {
      if (hov->kind != 't' && hov->kind != 'f') {
        it->name = g_strdup(name);
        it->domain = g_strdup(dom);
        it->path = g_strdup(path);
        it->status = 2;
        it->error = g_strdup("invalid cookie hostOnly");
        continue;
      }
      int ho = (hov->kind == 't');
      if (ho && dom[0] == '.') {
        it->name = g_strdup(name);
        it->domain = g_strdup(dom);
        it->path = g_strdup(path);
        it->status = 2;
        it->error = g_strdup("hostOnly conflicts with leading dot in domain");
        continue;
      }
      if (!ho && dom[0] != '.' && *dom) {
        dom_buf = g_strconcat(".", dom, NULL);
        dom = dom_buf;
      }
    }
    it->name = g_strdup(name);
    it->domain = g_strdup(dom);
    it->path = g_strdup(path);
    const jv *perr = jget(item, "err");
    if (perr && perr->kind == 's' && perr->s && *perr->s) {
      g_free(dom_buf);
      it->status = 2;
      it->error = g_strdup(perr->s);
      continue;
    }
    if (jget(item, "partitionKey")) {
      g_free(dom_buf);
      it->status = 2;
      it->error = g_strdup("WebKitGTK takes no cookie's partition key");
      continue;
    }
    const jv *vv = jget(item, "value");
    if (!vv || vv->kind != 's') {
      g_free(dom_buf);
      it->status = 2;
      it->error = g_strdup("invalid cookie value");
      continue;
    }
    const char *val = vv->s ? vv->s : "";
    if (!*name || !*dom || path[0] != '/' || linux_cookie_has_ctl(name) || linux_cookie_has_ctl(val) ||
        linux_cookie_has_ctl(dom) || linux_cookie_has_ctl(path)) {
      g_free(dom_buf);
      it->status = 2;
      it->error = g_strdup("invalid cookie fields");
      continue;
    }
    const jv *sv = jget(item, "secure"), *hv = jget(item, "httpOnly"), *ev = jget(item, "expires"),
             *ssv = jget(item, "sameSite");
    int secure = sv && sv->kind == 't';
    int http_only = hv && hv->kind == 't';
    double expires = 0.0;
    if (ev && ev->kind == 'n') {
      expires = strtod(ev->s, NULL);
      if (!isfinite(expires) || expires > kBrowserCookieMaxExpires) {
        g_free(dom_buf);
        it->status = 2;
        it->error = g_strdup("invalid cookie expires");
        continue;
      }
    }
    MbSoupSameSitePolicy ss = MB_SOUP_SAME_SITE_LAX;
    int set_ss = 1;
    int ss_ok = 1;
    if (ssv) {
      if (ssv->kind != 's' || !ssv->s || !*ssv->s) ss_ok = 0;
      else if (!g_ascii_strcasecmp(ssv->s, "lax")) ss = MB_SOUP_SAME_SITE_LAX;
      else if (!g_ascii_strcasecmp(ssv->s, "strict")) ss = MB_SOUP_SAME_SITE_STRICT;
      else if (!g_ascii_strcasecmp(ssv->s, "none")) {
        if (!secure) ss_ok = 0;
        else ss = MB_SOUP_SAME_SITE_NONE;
      } else if (!g_ascii_strcasecmp(ssv->s, "unspecified")) {
        set_ss = 0;
      } else ss_ok = 0;
    }
    if (!ss_ok) {
      g_free(dom_buf);
      it->status = 2;
      it->error = g_strdup("invalid cookie sameSite");
      continue;
    }
    SoupCookie *ck = op->soup->soup_cookie_new(name, val, dom, path, -1);
    if (!ck) {
      g_free(dom_buf);
      it->status = 2;
      it->error = g_strdup("soup_cookie_new failed");
      continue;
    }
    op->soup->soup_cookie_set_secure(ck, secure ? TRUE : FALSE);
    op->soup->soup_cookie_set_http_only(ck, http_only ? TRUE : FALSE);
    if (expires > 0.0) {
      GDateTime *dt = g_date_time_new_from_unix_utc((gint64)llround(expires));
      if (!dt) {
        g_free(dom_buf);
        op->soup->soup_cookie_free(ck);
        it->status = 2;
        it->error = g_strdup("invalid cookie expires");
        continue;
      }
      op->soup->soup_cookie_set_expires(ck, dt);
      g_date_time_unref(dt);
    }
    if (set_ss) op->soup->soup_cookie_set_same_site_policy(ck, ss);
    it->cookie = ck;
    it->slot_key = linux_cookie_slot_key(dom, path, name);
    g_free(dom_buf);
    it->status = 0;
    valid_count++;
  }
  jv_free(&root);
  g_free(js);

  op->valid_count = valid_count;
  int32_t req_id = op->req_id;
  linux_cookie_enqueue(op);
  return req_id;
}

// A browser's `arg` (@hostapi.view_open kind 5) taken apart into `v`: its address (returned, its own), its settings
// past a line break as browser_settings.h reads them; NULL where they are refused (`arg` let go of).
static char *browser_arg(View *v, char *arg) {
  char *nl = arg ? strchr(arg, '\n') : NULL;
  if (!nl) return arg;
  *nl = 0;
  if (mb_browser_settings_ex(nl + 1, &v->partition, &v->zones, &v->n_zones, &v->opts, &v->preload, NULL, &v->iso_preload)) return arg;
  g_free(arg);
  return NULL;
}

// The network session every unbridged site (an untrusted offline preview) shares: ephemeral, apart from the one pages
// and bridged sites share, its every connection sent to a proxy that is not there (`invar.invalid`, a name that never
// resolves; no host passed by it, loopback included: GLib's simple resolver proxies those too), whatever their pages'
// CSP says (their own scheme and blob: never go there). Made once; NULL where this WebKitGTK cannot set its proxy: no
// unbridged site opened, never one on the shared session.
static void *unbridged_site_session(void) {
  if (unbridged_session) return unbridged_session;
  if (!wk_proxy_settings_new || !wk_proxy_settings_free || !wk_session_set_proxy_settings) return NULL;
  void *s = wk.webkit_network_session_new_ephemeral();
  if (!s) return NULL;
  void *ps = wk_proxy_settings_new("http://invar.invalid:1", NULL);
  if (!ps) {
    g_object_unref(s);
    return NULL;
  }
  wk_session_set_proxy_settings(s, WK_NETWORK_PROXY_MODE_CUSTOM, ps);
  wk_proxy_settings_free(ps);
  watch_downloads(s);
  unbridged_session = s;
  return s;
}

// The network session a page's or a site's view is made with: an unbridged site's its own offline one (NULL where there
// is none), any other the views' shared one.
static void *view_session(View *v) { return v->kind == 3 && v->unbridged ? unbridged_site_session() : session; }

static int add_iso_script(void *ucm, const char *js) {
  void *script = wk.webkit_user_script_new_for_world(js, WK_TOP_FRAME, WK_AT_DOCUMENT_START, "invar-app", NULL, NULL);
  if (!script) return 0;
  wk.webkit_user_content_manager_add_script(ucm, script);
  wk.webkit_user_script_unref(script);
  return 1;
}

// The manager is not attached to a web view until both registrations have succeeded.
static int install_isolated(View *v, void *ucm) {
  if (!ucm || !wk.webkit_user_script_new_for_world || !wk.webkit_user_content_manager_register_script_message_handler ||
      !wk.webkit_web_view_evaluate_javascript || !wk_jsc_to_bytes) return 0;
  if (v->opts.isolated_bridge) {
    if (!g_signal_connect(ucm, "script-message-received::invarIso", G_CALLBACK(on_iso_said), GINT_TO_POINTER(v->vid)) ||
        !wk.webkit_user_content_manager_register_script_message_handler(ucm, "invarIso", "invar-app"))
      return 0;
    char *token = g_uuid_string_random(), *key = g_uuid_string_random();
    g_strlcpy(v->iso_tok, token, sizeof v->iso_tok);
    char *js = g_strdup_printf(MB_HOST_BRIDGE_ISO_JS(MB_HOST_BRIDGE_WEBKIT_ISO, "%s", "%s"), key, token);
    int ok = add_iso_script(ucm, js);
    g_free(js);
    g_free(key);
    g_free(token);
    if (!ok) return 0;
  }
  return !v->opts.isolated_preload || (v->iso_preload && add_iso_script(ucm, v->iso_preload));
}

static void make_web(View *v) {
  // (an unbridged site's network: its own offline session alone, none at all where there is none: the view failed)
  void *net = v->kind == 5 ? NULL : view_session(v);
  if (v->kind == 3 && v->unbridged && !net) {
    fail(v, "this WebKitGTK cannot keep an unbridged site offline (no network proxy settings)");
    return;
  }
  void *ucm = wk.webkit_user_content_manager_new();
  if (v->iso_scripts && !install_isolated(v, ucm)) {
    if (ucm) g_object_unref(ucm);
    v->loading = 0;
    set_error(v, "could not install isolated browser scripts", NULL);
    tell(v, 1);
    return;
  }
  // (a browser's page, or an unbridged site's: nothing of the app's in it: no host script, no message handler, no audio hook)
  if (v->kind != 5 && !(v->kind == 3 && v->unbridged)) {
    char *key = g_uuid_string_random();
    char *js = g_strdup_printf(MB_HOST_BRIDGE_JS(MB_HOST_BRIDGE_WEBKIT, "%s", ""), key);
    g_free(key);
    void *host_script = wk.webkit_user_script_new(js, WK_TOP_FRAME, WK_AT_DOCUMENT_START, NULL, NULL);
    g_free(js);
    wk.webkit_user_content_manager_add_script(ucm, host_script);
    wk.webkit_user_script_unref(host_script);
    char *uuid = g_uuid_string_random();
    g_strlcpy(v->audio_tok, uuid, sizeof v->audio_tok);
    g_free(uuid);
    char *audio_js = g_strdup_printf("%s('%s');", MB_WEB_AUDIO_HOOK_JS, v->audio_tok);
    void *audio_script = wk.webkit_user_script_new(audio_js, WK_ALL_FRAMES, WK_AT_DOCUMENT_START, NULL, NULL);
    g_free(audio_js);
    wk.webkit_user_content_manager_add_script(ucm, audio_script);
    wk.webkit_user_script_unref(audio_script);
    wk.webkit_user_content_manager_register_script_message_handler(ucm, "invar", NULL);
    g_signal_connect(ucm, "script-message-received::invar", G_CALLBACK(on_said), GINT_TO_POINTER(v->vid));
  }
  if (v->needs_tap) {
    void *press = wk.webkit_user_script_new_for_world(PRESS_JS, WK_ALL_FRAMES, WK_AT_DOCUMENT_START, PRESS_WORLD, NULL, NULL);
    wk.webkit_user_content_manager_add_script(ucm, press);
    wk.webkit_user_script_unref(press);
    wk.webkit_user_content_manager_register_script_message_handler(ucm, "press", PRESS_WORLD);
    g_signal_connect(ucm, "script-message-received::press", G_CALLBACK(on_trusted_press), GINT_TO_POINTER(v->vid));
  }
  // (a browser's bridge, only where the app asked for one: invarHost in its main frame alone, its post sending the
  // view's token with each word (on_said); no audio hook. Its preload after it, in every frame, before any script of
  // its page's own.)
  if (v->kind == 5 && v->opts.bridge) {
    char *uuid = g_uuid_string_random();
    g_strlcpy(v->bridge_tok, uuid, sizeof v->bridge_tok);
    g_free(uuid);
    char *key = g_uuid_string_random();
    char *js = g_strdup_printf(MB_HOST_BRIDGE_JS(MB_HOST_BRIDGE_WEBKIT, "%s", "%s"), key, v->bridge_tok);
    g_free(key);
    void *host_script = wk.webkit_user_script_new(js, WK_TOP_FRAME, WK_AT_DOCUMENT_START, NULL, NULL);
    g_free(js);
    wk.webkit_user_content_manager_add_script(ucm, host_script);
    wk.webkit_user_script_unref(host_script);
    wk.webkit_user_content_manager_register_script_message_handler(ucm, "invar", NULL);
    g_signal_connect(ucm, "script-message-received::invar", G_CALLBACK(on_said), GINT_TO_POINTER(v->vid));
  }
  if (v->kind == 5 && v->preload) {
    void *pre = wk.webkit_user_script_new(v->preload, WK_ALL_FRAMES, WK_AT_DOCUMENT_START, NULL, NULL);
    wk.webkit_user_content_manager_add_script(ucm, pre);
    wk.webkit_user_script_unref(pre);
  }
  gpointer id = GINT_TO_POINTER(v->vid);
  // (a partition being deleted from the device: the run's session of it, never the one being deleted)
  if (v->kind == 5 && v->opts.persistent && browser_being_deleted(v->partition)) {
    v->opts.persistent = 0;
    vlog("view %d: browser kept for the run alone (its partition being deleted)", v->vid);
  }
  // (a page that needs a tap to sound: said to WebKitGTK, whose own default it is already, so that it holds whatever that
  // default becomes)
  void *policies = v->needs_tap ? wk.webkit_website_policies_new_with_policies("autoplay", WK_AUTOPLAY_ALLOW_WITHOUT_SOUND, NULL) : NULL;
  v->web = g_object_new(wk.webkit_web_view_get_type(), "network-session", v->kind == 5 ? browser_session_of(v->partition, v->opts.persistent) : net,
                        "user-content-manager", ucm, policies ? "website-policies" : NULL, policies, NULL);
  if (policies) g_object_unref(policies);
  g_object_unref(ucm);
  void *settings = wk.webkit_web_view_get_settings(v->web);
  wk.webkit_settings_set_enable_developer_extras(settings, FALSE);
  if (v->kind == 5 && v->opts.user_agent_app[0] && wk_settings_get_ua && wk_settings_set_ua) {
    const char *base_ua = wk_settings_get_ua(settings);
    char *full_ua = (base_ua && *base_ua) ? g_strconcat(base_ua, " ", v->opts.user_agent_app, NULL)
                                          : g_strdup(v->opts.user_agent_app);
    wk_settings_set_ua(settings, full_ua);
    g_free(full_ua);
  }
  // (a browser's background, before its first page is drawn: the app's where it gave one, else white)
  GdkRGBA bg = {1, 1, 1, 1};
  if (v->kind == 5 && v->opts.has_bg)
    bg = (GdkRGBA){(v->opts.bg >> 24 & 255) / 255.f, (v->opts.bg >> 16 & 255) / 255.f, (v->opts.bg >> 8 & 255) / 255.f,
                   (v->opts.bg & 255) / 255.f};
  wk.webkit_web_view_set_background_color(v->web, &bg);
  g_signal_connect(v->web, "decide-policy", G_CALLBACK(on_policy), id);
  g_signal_connect(v->web, "load-changed", G_CALLBACK(on_load), id);
  g_signal_connect(v->web, "load-failed", G_CALLBACK(on_load_failed), id);
  g_signal_connect(v->web, "notify::title", G_CALLBACK(on_changed), id);
  g_signal_connect(v->web, "notify::uri", G_CALLBACK(on_changed), id);
  if (v->kind == 3) {
    // (a site's media capture requests: denied unless it asked for them, `media_ask`; withdrawn as its process goes)
    g_signal_connect(v->web, "web-process-terminated", G_CALLBACK(on_web_gone), id);
    g_signal_connect(v->web, "permission-request", G_CALLBACK(on_permission), id);
  }
  if (v->kind == 5) {
    g_signal_connect(v->web, "notify::is-loading", G_CALLBACK(on_loading_changed), id);
    g_signal_connect(v->web, "notify::estimated-load-progress", G_CALLBACK(on_changed), id);
    g_signal_connect(v->web, "web-process-terminated", G_CALLBACK(on_web_gone), id);
    g_signal_connect(v->web, "permission-request", G_CALLBACK(on_permission), id);
    if (v->opts.dialog_ask) g_signal_connect(v->web, "script-dialog", G_CALLBACK(on_dialog), id);
    if (v->opts.hover && wk_hit_is_link && wk_hit_link_uri)
      g_signal_connect(v->web, "mouse-target-changed", G_CALLBACK(on_mouse_target), id);
  }
  v->box = g_object_new(box_get_type(), NULL);
  v->box->bg = bg;
  v->box->has_bg = 1;
  v->box->child = v->web;
  gtk_widget_set_parent(v->web, GTK_WIDGET(v->box));
  GtkEventController *events = gtk_event_controller_legacy_new();
  gtk_event_controller_set_propagation_phase(events, GTK_PHASE_CAPTURE);
  g_signal_connect(events, "event", G_CALLBACK(on_event), id);
  gtk_widget_add_controller(GTK_WIDGET(v->box), events);
  gtk_widget_set_visible(GTK_WIDGET(v->box), FALSE);
  sync_audio(v);
  // over the views opened before it
  GtkWidget *under = mb_app_under_of(v->wid);
  if (under) gtk_fixed_put(GTK_FIXED(under), GTK_WIDGET(v->box), 0, 0);
  else g_object_ref_sink(v->box);
  // (its zoom as the app said it before the web view was made: mb_host_view_control 8)
  if ((v->kind == 3 || v->kind == 5) && v->zoom > 0 && v->zoom != 1) wk.webkit_web_view_set_zoom_level(v->web, v->zoom);
  if (v->placed) apply_place(v);
  if (v->kind == 3) {
    char *url = g_strconcat(SITE_ROOT, v->start, NULL);
    wk.webkit_web_view_load_uri(v->web, url);
    g_free(url);
  } else if (v->kind == 5) {
    wk.webkit_web_view_load_uri(v->web, v->start);
  } else {
    wk.webkit_web_view_load_html(v->web, v->html, NULL);
  }
  vlog("view %d: web view made", v->vid);
}

// ---------------------------------------------------------------------------
// The host API the app calls

int32_t mb_host_view_open(int32_t kind, moonbit_string_t arg) {
  if (kind == 1) return player_open(arg);
  if (kind != 2 && kind != 3 && kind != 5 && kind != 7) return 0;
  // (before the run's first frame is done (the app's first tree or first frame): taken now, WebKitGTK loaded and its
  // web view made once that frame is done, so loading it holds up no first frame; missing then, the view fails, as
  // one that could not be made: mb_views_after_first_frame)
  int later = !mb_app_first_frame_done();
  if (!later && !wk_here()) return 0;
  // (a NUL anywhere in a browser's or a site's arg: refused, as its C string would end there and its settings be cut
  // short)
  if (kind == 5 || kind == 3)
    for (int32_t i = 0; i < Moonbit_array_length(arg); i++)
      if (!arg[i]) {
        vlog("view: %s refused its settings", kind == 3 ? "site" : "browser");
        return 0;
      }
  // (a site's start, and its settings past a line break, ui's NativeView::site: `media_ask` / `bridged`, read whole or
  // refused: browser_settings.h's mb_site_settings_opts)
  char *site_start = kind == 3 ? utf8(arg) : NULL;
  int site_media_ask = 0;
  int site_bridged = 1;
  char *snl = site_start ? strchr(site_start, '\n') : NULL;
  if (snl) {
    *snl = 0;
    if (strchr(site_start, '\r') || !mb_site_settings_opts(snl + 1, &site_media_ask, &site_bridged)) {
      vlog("view: site refused its settings");
      g_free(site_start);
      return 0;
    }
  }
  if (kind == 3 && !site_bridged && !later && !unbridged_site_session()) {
    vlog("view: unbridged site refused: this WebKitGTK cannot keep it offline (no network proxy settings)");
    g_free(site_start);
    return 0;
  }
  // (a page with settings: a line of them, read whole or refused (browser_settings.h's mb_page_settings_opts), then its
  // HTML; a page from here on)
  int needs_tap = 0;
  char *page = kind == 2 || kind == 7 ? utf8(arg) : NULL;
  if (kind == 7) {
    char *nl = page ? strchr(page, '\n') : NULL;
    if (nl) *nl = 0;
    if (!nl || !mb_page_settings_opts(page, &needs_tap)) {
      vlog("view: page refused its settings");
      g_free(page);
      return 0;
    }
    memmove(page, nl + 1, strlen(nl + 1) + 1);
    kind = 2;
  }
  View *v = g_new0(View, 1);
  char *first = kind == 5 ? browser_arg(v, utf8(arg)) : NULL;
  if (kind == 5 && !browser_addr_ok(first)) {
    vlog("view: browser refused its first address");
    g_free(first);
    mb_browser_settings_free(v->partition, v->zones, v->n_zones);
    free(v->preload);
    free(v->iso_preload);
    g_free(v);
    return 0;
  }
  v->vid = ++next_vid;
  v->kind = kind;
  v->wid = mb_app_wid();
  v->loading = 1;
  v->scripts = g_ptr_array_new_with_free_func(g_free);
  v->covers = g_array_new(FALSE, FALSE, sizeof(double));
  strcpy(v->touch, "all");
  g_queue_init(&v->said);
  if (kind == 2) {
    v->html = page;
    v->needs_tap = needs_tap;
    v->html_len = v->html ? (int)strlen(v->html) : 0;
    if (!later) vlog("view %d: open web page (%d bytes)", v->vid, v->html_len);
  } else if (kind == 5) {
    v->start = first;
    if (v->opts.isolated_bridge || v->opts.isolated_preload) v->iso_scripts = g_ptr_array_new_with_free_func(g_free);
    v->user_muted = v->opts.muted;
    if (!later) vlog("view %d: open browser", v->vid);
  } else {
    v->start = site_start;
    v->opts.media_ask = site_media_ask;
    v->unbridged = !site_bridged;
    if (!v->start || !*v->start) g_free(v->start), v->start = g_strdup("/");
    if (!later) vlog("view %d: open site at a path of %lu", v->vid, (unsigned long)strlen(v->start));
  }
  View **end = &views;
  while (*end) end = &(*end)->next;
  *end = v;
  if (later) {
    v->make_after_frame = 1;
    return v->vid;
  }
  make_web(v);
  return v->vid;
}

void mb_host_view_place(int32_t vid, double x, double y, double w, double h, double cx0, double cy0, double cx1,
                        double cy1, double r0, double r1, double r2, double r3, int32_t shown) {
  Player *pl = player_of(vid);
  if (pl) {
    // (drawn in the canvas where the app paints it: placed as told, on the same device pixels)
    double s = mb_app_scale() > 0 ? mb_app_scale() : 1, px0 = round(x * s), py0 = round(y * s);
    double bx = round(cx0 * s), by = round(cy0 * s);
    double k0 = fabs(r0) * s, k1 = fabs(r1) * s, k2 = fabs(r2) * s, k3 = fabs(r3) * s;
    if (shown)
      vlog("VIEWAT %d %.4f %.4f %.4f %.4f %.4f %.4f %.4f %.4f %.4f %.4f %.4f %.4f %.4f", vid, px0, py0,
           round((x + fmax(0, w)) * s) - px0, round((y + fmax(0, h)) * s) - py0, bx, by, round(cx1 * s),
           round(cy1 * s), fmax(fmax(k0, k1), fmax(k2, k3)), k0, k1, k2, k3);
    return;
  }
  View *v = find(vid);
  if (!v) return;
  int s = shown != 0;
  if (v->placed && v->shown == s && v->wid == mb_app_wid() && v->x == x && v->y == y && v->w == w && v->h == h &&
      v->cx0 == cx0 && v->cy0 == cy0 && v->cx1 == cx1 && v->cy1 == cy1 && v->r[0] == r0 && v->r[1] == r1 &&
      v->r[2] == r2 && v->r[3] == r3)
    return;
  v->placed = 1;
  v->shown = s;
  v->x = x, v->y = y, v->w = w, v->h = h;
  v->cx0 = cx0, v->cy0 = cy0, v->cx1 = cx1, v->cy1 = cy1;
  v->r[0] = r0, v->r[1] = r1, v->r[2] = r2, v->r[3] = r3;
  moved_here(v);
  apply_place(v);
}

void mb_host_view_close(int32_t vid) {
  Player *pl = player_of(vid);
  if (pl) {
    player_close(pl);
    return;
  }
  View **p = &views;
  while (*p && (*p)->vid != vid) p = &(*p)->next;
  View *v = *p;
  if (!v) return;
  *p = v->next;
  while (v->transfers) transfer_end(v, v->transfers->data, 0, 1);
  // what the app had not answered ends broken off (the page sees a network error)
  while (v->reqs) {
    Req *q = v->reqs;
    v->reqs = q->next;
    if (q->answer) {
      body_put(q->answer, NULL, 0, -1);
    } else {
      GError *e = g_error_new_literal(G_IO_ERROR, G_IO_ERROR_CANCELLED, "the view closed");
      wk.webkit_uri_scheme_request_finish_error(q->request, e);
      g_error_free(e);
    }
    req_free(q);
  }
  // (its pending media capture requests denied, none left waiting on a view gone)
  dismiss_dialogs(v, 0);
  deny_pending_media(v, 0);
  iso_let_end(v);
  if (v->web) {
    if (wk_set_is_muted) wk_set_is_muted(v->web, TRUE);
    eval_page_audio(v, "close");
    wk.webkit_web_view_stop_loading(v->web);
    wk.webkit_web_view_load_html(v->web, "", NULL);
    g_signal_handlers_disconnect_matched(v->web, G_SIGNAL_MATCH_DATA, 0, 0, NULL, NULL, GINT_TO_POINTER(vid));
  }
  GtkWidget *under = mb_app_under_of(v->wid);
  if (v->box && under) gtk_fixed_remove(GTK_FIXED(under), GTK_WIDGET(v->box));
  else if (v->box) g_object_unref(v->box);
  g_queue_clear_full(&v->said, g_free);
  g_ptr_array_unref(v->scripts);
  if (v->iso_scripts) g_ptr_array_unref(v->iso_scripts);
  free(v->iso_preload);
  g_free(v->iso_want);
  g_free(v->iso_let_to);
  g_array_unref(v->covers);
  g_clear_pointer(&v->still, g_bytes_unref);
  g_free(v->html);
  g_free(v->start);
  g_free(v->error);
  g_free(v->error_url);
  g_free(v->committed);
  g_free(v->icon);
  g_free(v->find);
  g_free(v->hovered);
  // (the last browser keeping a partition dropped while it was open: its session cleared again (what it wrote since)
  // and let go of, then its folders on the device deleted)
  char vhex[65];
  if (v->kind == 5 && v->opts.persistent) mb_browser_partition_hash(v->partition ? v->partition : "", NULL, vhex);
  if (v->kind == 5 && v->opts.persistent && g_hash_table_contains(browser_set(&browser_deleting), vhex) &&
      !browser_kept_open_hex(vhex, NULL)) {
    char *key = g_strconcat("\n", v->partition ? v->partition : "", NULL);
    void *old = browser_sessions ? g_hash_table_lookup(browser_sessions, key) : NULL;
    if (old) {
      browser_clear(old, vhex);
      g_hash_table_remove(browser_sessions, key);
      if (browser_sessions_kept) g_hash_table_remove(browser_sessions_kept, key);
    } else {
      browser_delete_hex(vhex);
    }
    g_free(key);
  }
  mb_browser_settings_free(v->partition, v->zones, v->n_zones);
  free(v->preload);
  vlog("view %d: closed", vid);
  g_free(v);
}

void mb_host_view_control(int32_t vid, int32_t op, double value) {
  Player *pl = player_of(vid);
  if (pl) {
    player_control(pl, op, value);
    return;
  }
  View *v = find(vid);
  if (v && (v->kind == 2 || v->kind == 3 || v->kind == 5) && op == 21) {
    grab_page(v);
    return;
  }
  // (the app's own mute, kept for a web view not made yet)
  if (v && op == 41) {
    v->user_muted = value != 0;
    sync_audio(v);
    return;
  }
  if (v && op == 42) {
    // Dynamic browser bottom scroll inset is mobile-only (iOS/Android); no-op on Linux.
    return;
  }
  if (v && (v->kind == 2 || v->kind == 3 || v->kind == 5) && op == 23) {
    if (v->still_state == 1) {
      v->grab_gen++;
      v->still_state = 0;
    }
    return;
  }
  // (its zoom, its web view not made yet: kept for it, put as it is made, make_web)
  if (v && (v->kind == 3 || v->kind == 5) && !v->web && op == 8) {
    if (value > 0) v->zoom = value;
    return;
  }
  if (!v || (v->kind != 3 && v->kind != 5) || !v->web) return;
  // (a browser asked to go somewhere: what failed before is past)
  if (v->kind == 5 && op >= 5 && op <= 7) set_error(v, NULL, NULL);
  switch (op) {
    case 5:
      if (wk.webkit_web_view_can_go_back(v->web)) asks_load(v), wk.webkit_web_view_go_back(v->web), iso_asks(v, 'h');
      break;
    case 6:
      if (wk.webkit_web_view_can_go_forward(v->web))
        asks_load(v), wk.webkit_web_view_go_forward(v->web), iso_asks(v, 'h');
      break;
    case 7:
      asks_load(v);
      value != 0 ? wk.webkit_web_view_reload_bypass_cache(v->web) : wk.webkit_web_view_reload(v->web);
      iso_asks(v, 'l');
      break;
    case 12: wk.webkit_web_view_stop_loading(v->web), iso_asks(v, 's'); break;  // (its load stopped: what came of it stays)
    // laid out at its rect over the scale, drawn at the scale
    case 8:
      if (value > 0) v->zoom = value, wk.webkit_web_view_set_zoom_level(v->web, value), scroll_band(v);
      break;
  }
}

int32_t mb_host_view_info(int32_t vid, double *out) {
  for (int i = 0; i < 10; i++) out[i] = 0;
  out[0] = -1;
  Player *pl = player_of(vid);
  if (pl) {
    // (as it was last looked at: what the app was told of, player_stood)
    if (!pl->stood_told) player_stood(pl);
    memcpy(out, pl->stood, sizeof pl->stood);
    return pl->stood_state;
  }
  View *v = find(vid);
  if (!v) return -1;
  if (v->kind == 2) out[5] = v->html_len;
  out[6] = v->loaded;
  if (v->failed) return -1;
  // (a browser's page that failed is said by its state's error, the view still there for the next)
  if (v->kind == 5) return v->loaded || v->error ? 1 : 0;
  return v->loaded ? 1 : 0;
}

// a player's reads, the app answering them
int32_t mb_host_view_read_next(int32_t id, double *out) {
  Player *pl = player_of(id);
  return pl ? player_read_next(pl, out) : 0;
}
void mb_host_view_read_answer(int32_t id, int32_t req, moonbit_bytes_t data, double total, int32_t more) {
  Player *pl = player_of(id);
  if (pl) player_read_answer(pl, req, data, total, more);
}

// a grab, a page's (its PNG) or a player's (its frame shown, a JPEG; a frame of its file, a PNG): how it stands (what
// 2); a player's frames' times (what 1), once read
moonbit_string_t mb_host_view_text(int32_t vid, int32_t what) {
  Player *pl = player_of(vid);
  View *v = pl ? NULL : find(vid);
  if (pl && what == 1) return mstr(pl->frames ? pl->frames : "");
  if ((!pl && !v) || what != 2) return moonbit_make_string_raw(0);
  char n[16];
  snprintf(n, sizeof n, "%d", pl ? pl->still_state : v->still_state);
  return mstr(n);
}
int32_t mb_host_view_text_known(int32_t vid, int32_t what) {
  Player *pl = player_of(vid);
  if (pl && what == 1) return pl->frames != NULL;
  return (pl || find(vid)) && what == 2;
}
moonbit_bytes_t mb_host_view_still(int32_t vid) {
  Player *pl = player_of(vid);
  if (pl) {
    gsize n = pl->still ? g_bytes_get_size(pl->still) : 0;
    moonbit_bytes_t out = moonbit_make_bytes((int32_t)n, 0);
    if (n) memcpy(out, g_bytes_get_data(pl->still, NULL), n);
    g_clear_pointer(&pl->still, g_bytes_unref);
    if (pl->still_state == 2) pl->still_state = 0;
    return out;
  }
  View *v = find(vid);
  gsize n = v && v->still ? g_bytes_get_size(v->still) : 0;
  moonbit_bytes_t out = moonbit_make_bytes((int32_t)n, 0);
  if (n) memcpy(out, g_bytes_get_data(v->still, NULL), n);
  if (v) {
    g_clear_pointer(&v->still, g_bytes_unref);
    if (v->still_state == 2) v->still_state = 0;
  }
  return out;
}

// A camera's frame of brightness (@hostapi.view_luma): this host opens no camera view, so there is never one.
moonbit_bytes_t mb_host_view_luma(int32_t vid, int32_t *out_dims) {
  (void)vid;
  if (out_dims) out_dims[0] = out_dims[1] = 0;
  return moonbit_make_bytes(0, 0);
}

// What the app tells a view beyond its controls (host_native.pion view_tell): a script for its page, who takes the
// mouse on it ("through": the canvas, "vertical": the canvas its wheel's upright scroll), where the app draws what
// takes a press over it (WebKit waits on a request as long as the app takes: no head wait here).
void mb_host_view_tell(int32_t vid, int32_t what, moonbit_string_t text) {
  if (what == 17) {
    // One-shot browser viewport snapshots are unsupported on Linux (browser_caps bit 512 unset).
    // If called directly, reply ok:false so callers never dangle.
    char *t = utf8(text);
    if (t) {
      long long req = 0;
      char *p = t;
      while (*p >= '0' && *p <= '9' && req <= 2147483647ll) req = req * 10 + (*p++ - '0');
      if (req >= 1 && req <= 2147483647ll && *p == ':') {
        char buf[96];
        int n = snprintf(buf, sizeof buf, "{\"browser_snapshot\":{\"id\":%d,\"ok\":false}}", (int)req);
        if (n > 0 && (size_t)n < sizeof buf) mb_post("system", buf, (size_t)n, NULL, 0);
      }
      g_free(t);
    }
    return;
  }
  View *v = find(vid);
  if (!v) return;
  if (what == 5) {
    // raised over all the others (the app paints it after them): last in the list and among the under's children
    View **p = &views;
    while (*p != v) p = &(*p)->next;
    *p = v->next;
    v->next = NULL;
    View **end = &views;
    while (*end) end = &(*end)->next;
    *end = v;
    if (v->box && mb_app_under_of(v->wid)) gtk_widget_insert_before(GTK_WIDGET(v->box), mb_app_under_of(v->wid), NULL);
    // how they are stacked, the lowest first (scripts/host_contract.sh HOST views: as the app told, VIEWSTACKTOLD)
    GString *line = g_string_new("VIEWSTACK");
    for (View *o = views; o; o = o->next) g_string_append_printf(line, " %d", o->vid);
    vlog("%s", line->str);
    g_string_free(line, TRUE);
    return;
  }
  // (a browser's page runs nothing of the app's unless it asked for a bridge)
  if (what == 1 && ((v->kind == 5 && !v->opts.bridge && !v->opts.preload) || v->unbridged)) {
    vlog("view %d: browser refused a script", vid);
    return;
  }
  char *t = utf8(text);
  if (!t) return;
  if (what == 12) {
    int ask, accept;
    char *value;
    if (v->kind == 5 && mb_browser_dialog_answer_parse(t, &ask, &accept, &value)) {
      for (int i = 0; i < v->n_dialogs; i++) {
        if (v->dialog_ids[i] != ask) continue;
        void *dialog = v->dialogs[i];
        int last = --v->n_dialogs;
        v->dialogs[i] = v->dialogs[last];
        v->dialog_ids[i] = v->dialog_ids[last];
        finish_dialog(dialog, accept, value);
        break;
      }
      free(value);
    }
    g_free(t);
    return;
  }
  if (what == 11) {
    transfer_answer(v, t);
    g_free(t);
    return;
  }
  // a site's media capture permission answer ("<ask>:1" grant, "<ask>:0" deny): its request answered and let go of
  if (what == 10) {
    int ask = 0, grant = 0;
    if (v->kind == 3 && mb_browser_media_answer_parse(t, &ask, &grant)) {
      for (int i = 0; i < v->n_media; i++) {
        if (v->media_id[i] != ask) continue;
        void *req = v->media_req[i];
        v->n_media--;
        v->media_id[i] = v->media_id[v->n_media];
        v->media_req[i] = v->media_req[v->n_media];
        if (grant && wk_perm_allow) wk_perm_allow(req);
        else if (wk_perm_deny) wk_perm_deny(req);
        g_object_unref(req);
        break;
      }
    }
    g_free(t);
    return;
  }
  // a browser's background (0xRRGGBBAA in digits)
  if (what == 8) {
    // (digits alone, at most ten, within 0xFFFFFFFF: no sign, space, point or exponent, as every host reads it)
    size_t n = strlen(t);
    int digits = n > 0 && n <= 10 && strspn(t, "0123456789") == n;
    unsigned long long c = digits ? g_ascii_strtoull(t, NULL, 10) : 0;
    // (its web view not made yet: kept for it, as its settings' background)
    if (v->kind == 5 && !v->web && v->make_after_frame && digits && c <= 0xFFFFFFFFull)
      v->opts.has_bg = 1, v->opts.bg = (uint32_t)c;
    if (v->kind == 5 && v->web && digits && c <= 0xFFFFFFFFull) {
      GdkRGBA bg = {(c >> 24 & 255) / 255.f, (c >> 16 & 255) / 255.f, (c >> 8 & 255) / 255.f, (c & 255) / 255.f};
      wk.webkit_web_view_set_background_color(v->web, &bg);
      // (its backing too)
      if (v->box) {
        v->box->bg = bg;
        v->box->has_bg = 1;
        gtk_widget_queue_draw(GTK_WIDGET(v->box));
      }
    }
    g_free(t);
    return;
  }
  // a browser's find in its page ("f" or "b" then what to find; "" its end): WebKit's own find controller, nothing run
  // in the page; the same words again its next (or the one before)
  if (what == 9) {
    void *fc = v->kind == 5 && v->web && wk_find_controller ? wk_find_controller(v->web) : NULL;
    if (fc && wk_find_search && wk_find_next && wk_find_previous && wk_find_finish) {
      if (!t[0] || !t[1]) {
        wk_find_finish(fc);
        g_clear_pointer(&v->find, g_free);
      } else if (v->find && !strcmp(v->find, t + 1)) {
        if (t[0] == 'b') wk_find_previous(fc);
        else wk_find_next(fc);
      } else {
        g_free(v->find);
        v->find = g_strdup(t + 1);
        wk_find_search(fc, v->find,
                       WK_FIND_CASE_INSENSITIVE | WK_FIND_WRAP_AROUND | (t[0] == 'b' ? WK_FIND_BACKWARDS : 0), G_MAXUINT);
      }
    }
    g_free(t);
    return;
  }
  if (what == 15) {
    if (v->iso_scripts && (v->web || v->make_after_frame)) {
      g_ptr_array_add(v->iso_scripts, t);
      run_iso_scripts(v);
    } else {
      g_free(t);
    }
    return;
  }
  if (what == 1) {
    g_ptr_array_add(v->scripts, t);
    run_scripts(v);
    return;
  }
  if (what == 2) {
    g_strlcpy(v->touch, t, sizeof v->touch);
    char *sp = strchr(v->touch, ' ');
    if (sp) *sp = 0;
    if (v->box) gtk_widget_queue_allocate(GTK_WIDGET(v->box));
  } else if (what == 3) {
    // a site's settings: how much of an answer may wait to be read (its head_wait_ms not: WebKit waits on a request
    // as long as the app takes, as WebView2 does, and nothing here is done a time later)
    jv o = {0};
    const char *p = t;
    if (jparse(&p, &o, 0)) v->backlog = jnum(&o, "backlog", v->backlog);
    jv_free(&o);
  } else if (what == 4) {
    g_array_set_size(v->covers, 0);
    char *s = t, *end = NULL;
    for (double d = g_ascii_strtod(s, &end); end != s; d = g_ascii_strtod(s, &end)) {
      g_array_append_val(v->covers, d);
      s = end;
    }
    if (v->box) gtk_widget_queue_allocate(GTK_WIDGET(v->box));
  }
  g_free(t);
}

// ---- a site's API ----

moonbit_string_t mb_host_view_site_next(int32_t vid) {
  View *v = find(vid);
  if (!v || g_queue_is_empty(&v->said)) return moonbit_make_string_raw(0);
  char *e = g_queue_pop_head(&v->said);
  moonbit_string_t out = mstr(e);
  g_free(e);
  return out;
}

moonbit_bytes_t mb_host_view_site_body(int32_t vid, int32_t req) {
  Req *q = req_of(find(vid), req, 0);
  gsize n = q ? g_bytes_get_size(q->body) : 0;
  moonbit_bytes_t out = moonbit_make_bytes((int32_t)n, 0);
  if (n) memcpy(out, g_bytes_get_data(q->body, NULL), n);
  return out;
}

// [[k,v]…] as JSON text (the app's head) as the answer's headers, its Content-Type its type
static void head_pairs(const char *json, const MbSoupApi *soup, SoupMessageHeaders *hs, char **type) {
  jv head = {0};
  const char *p = json;
  if (json && jparse(&p, &head, 0) && head.kind == 'a')
    for (int i = 0; i < head.n; i++) {
      const jv *kv = &head.at[i];
      if (kv->kind != 'a' || kv->n < 2 || kv->at[0].kind != 's' || kv->at[1].kind != 's') continue;
      if (!g_ascii_strcasecmp(kv->at[0].s, "Content-Type")) {
        g_free(*type);
        *type = g_strdup(kv->at[1].s);
      }
      if (soup && hs) soup->soup_message_headers_append(hs, kv->at[0].s, kv->at[1].s);
    }
  jv_free(&head);
}

void mb_host_view_site_head(int32_t vid, int32_t req, int32_t status, moonbit_string_t headers) {
  View *v = find(vid);
  Req *q = req_of(v, req, 0);
  if (!q || q->headed) return;
  q->headed = 1;
  // a redirect's status as Android's: 200
  if (status < 200 || status > 599 || (status >= 300 && status <= 399)) status = 200;
  const MbSoupApi *soup = mb_soup_load();
  SoupMessageHeaders *hs = soup ? soup->soup_message_headers_new(MB_SOUP_HEADERS_RESPONSE) : NULL;
  char *json = utf8(headers), *type = NULL;
  head_pairs(json, soup, hs, &type);
  g_free(json);
  // its body as the app sends it: the page has each part as it comes (an event stream's events as they are sent)
  q->answer = g_object_new(body_get_type(), NULL);
  q->answer->vid = vid, q->answer->rid = req;
  void *r = wk.webkit_uri_scheme_response_new(G_INPUT_STREAM(q->answer), -1);
  wk.webkit_uri_scheme_response_set_status(r, (guint)status, NULL);
  if (type) wk.webkit_uri_scheme_response_set_content_type(r, type);
  if (hs) wk.webkit_uri_scheme_response_set_http_headers(r, hs);  // (its own now)
  wk.webkit_uri_scheme_request_finish_with_response(q->request, r);
  g_object_unref(r);
  g_free(type);
}

void mb_host_view_site_chunk(int32_t vid, int32_t req, moonbit_bytes_t data) {
  Req *q = req_of(find(vid), req, 0);
  if (!q || !q->answer) return;
  gsize waits = body_put(q->answer, data, (size_t)Moonbit_array_length(data), 0);
  // read too slowly (more of it waiting than the app lets): said, once (the app stops it with its words for that)
  if (v_backlog(vid) > 0 && waits > v_backlog(vid) && !q->slow) {
    q->slow = 1;
    say_req(find(vid), "slow", req);
  }
}

// The request answered to its end, or let go broken off (`error`: a page saying why where nothing was sent yet, as
// Windows' 502; else the page sees its answer cut).
void mb_host_view_site_end(int32_t vid, int32_t req, moonbit_string_t error) {
  View *v = find(vid);
  Req *q = req_of(v, req, 1);
  if (!q) return;
  char *why = utf8(error);
  if (!q->headed) {
    const char *msg = why && *why ? why : "no answer";
    respond(q->request, 502, "text/plain; charset=utf-8", msg, strlen(msg));
  } else {
    if (why && *why) vlog("view %d: request %d broke off: %s", vid, req, why);
    body_put(q->answer, NULL, 0, why && *why ? -1 : 1);
  }
  g_free(why);
  req_free(q);
}

moonbit_string_t mb_host_view_site_state(int32_t vid) {
  View *v = find(vid);
  if (v && v->kind == 5) {
    settle_address(v);
    const char *title = v->web ? wk.webkit_web_view_get_title(v->web) : NULL;
    int back = v->web && wk.webkit_web_view_can_go_back(v->web), fwd = v->web && wk.webkit_web_view_can_go_forward(v->web);
    GString *e = g_string_new("{\"path\":");
    jquote(e, v->committed ? v->committed : "");
    g_string_append_printf(e, ",\"back\":%s,\"forward\":%s,\"loading\":%s,\"title\":", back ? "true" : "false",
                           fwd ? "true" : "false", v->loading ? "true" : "false");
    jquote(e, title ? title : "");
    g_string_append(e, ",\"icon\":");
    jquote(e, v->icon ? v->icon : "");
    g_string_append(e, ",\"error\":");
    jquote(e, v->error ? v->error : "");
    g_string_append_printf(e, ",\"error_kind\":\"%s\",\"error_url\":", v->error_kind ? v->error_kind : "none");
    jquote(e, v->error_url ? v->error_url : "");
    // (in 0..1, none that is no number; written as JSON has it whatever the locale: GTK sets LC_NUMERIC, and a
    // decimal comma would make the whole state no JSON)
    double p = v->web && wk_progress ? wk_progress(v->web) : (v->loading ? 0.0 : 1.0);
    p = !(p >= 0.0) ? 0.0 : p > 1.0 ? 1.0 : p;
    char num[G_ASCII_DTOSTR_BUF_SIZE];
    g_string_append_printf(e, ",\"progress\":%s}", g_ascii_formatd(num, sizeof num, "%.4f", p));
    moonbit_string_t out = mstr(e->str);
    g_string_free(e, TRUE);
    return out;
  }
  if (!v || v->kind != 3) return moonbit_make_string_raw(0);
  char *path = NULL;
  const char *title = NULL;
  int back = 0, fwd = 0;
  if (v->web) {
    const char *uri = wk.webkit_web_view_get_uri(v->web);
    if (uri && *uri) {
      path = path_of(uri);
      if (!path) path = g_strdup(uri);
    }
    title = wk.webkit_web_view_get_title(v->web);
    back = wk.webkit_web_view_can_go_back(v->web);
    fwd = wk.webkit_web_view_can_go_forward(v->web);
  }
  GString *e = g_string_new("{\"path\":");
  jquote(e, path ? path : v->start);
  g_string_append_printf(e, ",\"back\":%s,\"forward\":%s,\"loading\":%s,\"title\":", back ? "true" : "false",
                         fwd ? "true" : "false", v->loading ? "true" : "false");
  jquote(e, title ? title : "");
  g_string_append_c(e, '}');
  g_free(path);
  moonbit_string_t out = mstr(e->str);
  g_string_free(e, TRUE);
  return out;
}

void mb_host_view_site_load(int32_t vid, moonbit_string_t path) {
  View *v = find(vid);
  // (its web view not made yet: what it is to load first, as its start)
  if (v && (v->kind == 3 || v->kind == 5) && !v->web && v->make_after_frame) {
    char *u = utf8(path);
    if (v->kind == 3 || browser_addr_ok(u)) {
      g_free(v->start);
      v->start = g_strdup(u && *u ? u : "/");
    } else {
      vlog("view %d: browser refused a load", vid);
    }
    g_free(u);
    return;
  }
  if (v && v->kind == 5 && v->web) {
    // (an http(s) address only, as the app checked: refused here too)
    char *u = utf8(path);
    if (browser_addr_ok(u)) {
      set_error(v, NULL, NULL), asks_load(v), wk.webkit_web_view_load_uri(v->web, u), iso_asks(v, 'l');
    } else {
      vlog("view %d: browser refused a load", vid);
    }
    g_free(u);
    return;
  }
  if (!v || v->kind != 3 || !v->web) return;
  char *p = utf8(path);
  char *url = g_strconcat(SITE_ROOT, p && *p ? p : "/", NULL);
  wk.webkit_web_view_load_uri(v->web, url);
  g_free(url);
  g_free(p);
}

// ---------------------------------------------------------------------------
// For the window (linux_app.c)

int mb_views_webkit(void) { return wk_state > 0; }
// Whether a page can be shown (@hostapi.web_view_available): WebKitGTK 6.0 there with all wk_here asks of it (WK_FNS),
// looked for once, from any thread (g_once), on its own: never wk_state, which wk_here writes on the main thread in
// steps. Loaded as wk_here loads it (RTLD_NOW: its dependencies bound, so a library that cannot be is no WebKitGTK),
// but local and nothing of it started (no web context made); let go of again where it lacks one of them.
int32_t mb_host_web_view_available(void) {
  static gsize probe_once;  // 1 not here, 2 here
  if (g_once_init_enter(&probe_once)) {
    gsize found = 1;
    void *h = dlopen("libwebkitgtk-6.0.so.4", RTLD_NOW | RTLD_LOCAL);
    if (h) {
#define WK_HAS(ret, name, args) &&dlsym(h, #name)
      int all = 1 WK_FNS(WK_HAS);
#undef WK_HAS
      if (all) found = 2;
      else dlclose(h);
    }
    g_once_init_leave(&probe_once, found);
  }
  return probe_once == 2;
}

// The run's first frame done (linux_app.c): the views opened before or during it made now, as any opened since is at
// once, placed where the app last placed them (make_web calls apply_place when v->placed is set).
void mb_views_after_first_frame(void) {
  for (View *v = views; v; v = v->next) {
    if (!v->make_after_frame) continue;
    v->make_after_frame = 0;
    vlog("view %d: opened before the first frame finished (kind %d), made after its first frame", v->vid, v->kind);
    if (!wk_here()) {
      if (v->iso_scripts) set_error(v, "no WebKitGTK for isolated browser scripts", NULL);
      fail(v, "no WebKitGTK 6.0: web views cannot be shown here");
      continue;
    }
    make_web(v);
  }
}

// whether the app draws something that takes a press over `v` at (x, y) (view_tell 4)
static int covered_at(View *v, double x, double y) {
  const double *r = (const double *)v->covers->data;
  for (guint j = 0; j + 3 < v->covers->len; j += 4)
    if (x >= r[j] && x < r[j + 2] && y >= r[j + 1] && y < r[j + 3]) return 1;
  return 0;
}

// Whether a press at (x, y), points in the canvas, is a view's: one shown there that takes the mouse, where the app
// draws nothing that takes it over the view (the canvas holds no press there, so the view under it has it).
int mb_views_owns_focus(int wid, void *widget) {
  GtkWidget *fw = (GtkWidget *)widget;
  if (wid < 0 || !fw) return 0;
  for (View *v = views; v; v = v->next) {
    if (v->wid != wid || (v->kind != 2 && v->kind != 3 && v->kind != 5) || !v->web) continue;
    if (fw == v->web || gtk_widget_is_ancestor(fw, v->web)) return 1;
  }
  return 0;
}

int mb_views_pass_through(double x, double y) {
  int at = 0;
  for (View *v = views; v; v = v->next) {
    if (v->wid != mb_app_wid() || !v->shown || !v->placed || !v->web || !strcmp(v->touch, "through") ||
        covered_at(v, x, y))
      continue;
    double x0 = fmax(v->cx0, v->x), y0 = fmax(v->cy0, v->y);
    double x1 = fmin(v->cx1, v->x + v->w), y1 = fmin(v->cy1, v->y + v->h);
    if (x >= x0 && x < x1 && y >= y0 && y < y1) at = 1;
  }
  return at;
}

// The window's scale changed: each view placed again, on the new scale's device pixels.
void mb_views_rescale(void) {
  for (View *v = views; v; v = v->next)
    if (v->placed && v->wid == mb_app_wid()) apply_place(v);
}

// Window `wid` closing (linux_app.c win_closed), before its widgets go: each view in it taken off its GtkFixed (held
// here, hidden) till the app closes it (as it lets go of what the window showed) or another window's frames place it.
void mb_views_forget(int wid) {
  GtkWidget *under = mb_app_under_of(wid);
  for (View *v = views; v; v = v->next) {
    if (v->wid != wid) continue;
    while (v->transfers) {
      GtkTransfer *x = v->transfers->data;
      if (x->asked) transfer_event(v, x->id, "cancelled", 0, "");
      transfer_end(v, x, 0, 1);
    }
    if (v->box && under) {
      g_object_ref(v->box);
      gtk_fixed_remove(GTK_FIXED(under), GTK_WIDGET(v->box));
      gtk_widget_set_visible(GTK_WIDGET(v->box), FALSE);
    }
    v->wid = -1;
    sync_audio(v);
  }
}

// What the app awaits of the views, told as it came (f: host_native.pion's set_outside; NULL: dropped).
void mb_views_tell(mb_outside_fn f) {
  // (each view looked at: what happened since, a frame asked for by it, may have changed how it stands; a page's
  // told here, a player's as player_stood looked at it)
  for (Player *p = players; p; p = p->next) player_stood(p);
  for (View *v = views; v; v = v->next) {
    double now[10];
    int st = mb_host_view_info(v->vid, now);
    if (v->stood_told && st == v->stood_state && !memcmp(now, v->stood, sizeof now)) continue;
    v->stood_told = 1;
    v->stood_state = st;
    memcpy(v->stood, now, sizeof now);
    if (f) f(MB_OUTSIDE_STOOD, v->vid, 0);
  }
  while (!g_queue_is_empty(&stoods)) {
    int id = GPOINTER_TO_INT(g_queue_pop_head(&stoods));
    if (f) f(MB_OUTSIDE_STOOD, id, 0);
  }
  while (!g_queue_is_empty(&told)) {
    int id = GPOINTER_TO_INT(g_queue_pop_head(&told)), state = GPOINTER_TO_INT(g_queue_pop_head(&told));
    if (f) f(MB_OUTSIDE_VIEW, id, state);
  }
  while (!g_queue_is_empty(&grabs)) {
    int id = GPOINTER_TO_INT(g_queue_pop_head(&grabs)), state = GPOINTER_TO_INT(g_queue_pop_head(&grabs));
    if (f) f(MB_OUTSIDE_GRAB, id, state);
  }
}
