// Runtime loader for libsoup-3.0 (`libsoup-3.0.so.0`) via dlopen, matching WebKitGTK/GStreamer/Poppler in
// linux_views.c and linux_image.c. Keeping libsoup out of DT_NEEDED avoids pulling libsoup-3.0 and its
// transitive stack (krb5, nghttp2, libpsl, sqlite3, libidn2, ...) into Linux binaries that never use
// host HTTP image fetching, the built-in updater, or WebKitGTK site views.
#ifndef INVAR_LINUX_SOUP_H
#define INVAR_LINUX_SOUP_H

#include <dlfcn.h>
#include <gio/gio.h>
#include <glib.h>
#include <string.h>

typedef struct _SoupSession SoupSession;
typedef struct _SoupMessage SoupMessage;
typedef struct _SoupMessageHeaders SoupMessageHeaders;
typedef struct _SoupCookie SoupCookie;

typedef enum {
  MB_SOUP_HEADERS_REQUEST = 0,
  MB_SOUP_HEADERS_RESPONSE = 1,
  MB_SOUP_HEADERS_MULTIPART = 2,
} MbSoupMessageHeadersType;

typedef enum {
  MB_SOUP_SAME_SITE_NONE = 0,
  MB_SOUP_SAME_SITE_LAX = 1,
  MB_SOUP_SAME_SITE_STRICT = 2,
} MbSoupSameSitePolicy;

// Matches libsoup-3.0's public opaque stack iterator layout (`gpointer dummy[3]`).
typedef struct {
  gpointer dummy[3];
} MbSoupMessageHeadersIter;

enum { MB_SOUP_STATUS_OK = 200 };

#define MB_SOUP_FNS(X)                                                                                     \
  X(SoupSession *, soup_session_new, (void))                                                               \
  X(void, soup_session_set_timeout, (SoupSession *, guint))                                                \
  X(GInputStream *, soup_session_send, (SoupSession *, SoupMessage *, GCancellable *, GError **))          \
  X(GBytes *, soup_session_send_and_read, (SoupSession *, SoupMessage *, GCancellable *, GError **))       \
  X(SoupMessage *, soup_message_new, (const char *, const char *))                                         \
  X(guint, soup_message_get_status, (SoupMessage *))                                                       \
  X(SoupMessageHeaders *, soup_message_get_request_headers, (SoupMessage *))                               \
  X(SoupMessageHeaders *, soup_message_headers_new, (MbSoupMessageHeadersType))                            \
  X(void, soup_message_headers_unref, (SoupMessageHeaders *))                                              \
  X(void, soup_message_headers_append, (SoupMessageHeaders *, const char *, const char *))                 \
  X(void, soup_message_headers_set_range, (SoupMessageHeaders *, goffset, goffset))                        \
  X(void, soup_message_headers_iter_init, (MbSoupMessageHeadersIter *, SoupMessageHeaders *))              \
  X(gboolean, soup_message_headers_iter_next, (MbSoupMessageHeadersIter *, const char **, const char **))  \
  X(SoupCookie *, soup_cookie_new, (const char *, const char *, const char *, const char *, int))          \
  X(void, soup_cookie_set_secure, (SoupCookie *, gboolean))                                                \
  X(void, soup_cookie_set_http_only, (SoupCookie *, gboolean))                                             \
  X(void, soup_cookie_set_expires, (SoupCookie *, GDateTime *))                                            \
  X(void, soup_cookie_set_same_site_policy, (SoupCookie *, MbSoupSameSitePolicy))                          \
  X(const char *, soup_cookie_get_name, (SoupCookie *))                                                    \
  X(const char *, soup_cookie_get_domain, (SoupCookie *))                                                  \
  X(const char *, soup_cookie_get_path, (SoupCookie *))                                                    \
  X(GDateTime *, soup_cookie_get_expires, (SoupCookie *))                                                  \
  X(gboolean, soup_cookie_get_secure, (SoupCookie *))                                                      \
  X(gboolean, soup_cookie_get_http_only, (SoupCookie *))                                                   \
  X(MbSoupSameSitePolicy, soup_cookie_get_same_site_policy, (SoupCookie *))                                \
  X(void, soup_cookie_free, (SoupCookie *))

#define MB_SOUP_FIELD(ret, name, args) ret(*name) args;
typedef struct {
  MB_SOUP_FNS(MB_SOUP_FIELD)
} MbSoupApi;
#undef MB_SOUP_FIELD

static int mb_soup_load_from(const char *soname, MbSoupApi *out) {
  memset(out, 0, sizeof *out);
  if (!soname || !*soname) return 0;
  void *h = dlopen(soname, RTLD_NOW | RTLD_LOCAL);
  if (!h) return 0;
#define MB_SOUP_LOAD(ret, name, args)            \
  do {                                           \
    void *mb_sym_ = dlsym(h, #name);             \
    if (!mb_sym_) {                              \
      dlclose(h);                                \
      memset(out, 0, sizeof *out);               \
      return 0;                                  \
    }                                            \
    memcpy(&out->name, &mb_sym_, sizeof out->name); \
  } while (0);
  MB_SOUP_FNS(MB_SOUP_LOAD)
#undef MB_SOUP_LOAD
  return 1;
}

static const MbSoupApi *mb_soup_load(void) {
  static MbSoupApi api;
  static gsize state = 0;  // 0: uninitialized, 1: loaded, 2: unavailable
  if (g_once_init_enter(&state)) {
    int ok = mb_soup_load_from("libsoup-3.0.so.0", &api);
    if (!ok) g_warning("libsoup-3.0.so.0 unavailable: HTTP image fetch and built-in updater disabled");
    g_once_init_leave(&state, ok ? 1 : 2);
  }
  return state == 1 ? &api : NULL;
}

#endif
