// packages/host/native/iv_webview.h on macOS, as a program that embeds it has it: linked beside the module, no canvas,
// its own windows and run loop, a real WKWebView, pages of a server of its own. Every callback is checked to come on the
// main thread and never inside a call into the header.
//   cc -Wall -Werror -fobjc-arc -Ipackages/host/compat -Ipackages/host/native packages/host/tests/apple_webview_test.m \
//     packages/host/native/apple_webview.m -framework Cocoa -framework WebKit -framework QuartzCore -framework ImageIO \
//     -o target/apple_webview_test && target/apple_webview_test [--part 1..6]
#import <Cocoa/Cocoa.h>
#import <QuartzCore/QuartzCore.h>
#import <WebKit/WebKit.h>
#include <arpa/inet.h>
#include <libproc.h>
#include <objc/message.h>
#include <pthread.h>
#include <signal.h>
#include <spawn.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <unistd.h>
#include "iv_webview.h"
#include "mac_page_silent.h"
#include "mac_pasteboard_lock.h"

static int failed, inside, in_callback;
static const char *step = "";
#define CHECK(c)                                                              \
  do {                                                                        \
    if (!(c)) {                                                               \
      printf("FAIL %s: %s:%d: %s\n", step, __FILE_NAME__, __LINE__, #c);      \
      failed++;                                                               \
    }                                                                         \
  } while (0)
// A call into the header: no callback may come in it.
#define IN(call) (inside++, last_result = (call), inside--, last_result)
static iv_web_result last_result;
#define OK(call) CHECK(IN(call) == IV_WEB_OK)
#define T(s) ((iv_web_text){(s), strlen(s)})

// ---- the server ----

static int server_port;
static _Atomic int hits_file, hits_hold, release_hold;
// For the log of a page that never came, what the server has had in the check that runs (check_gen, one more for each):
// its connections, and "+/path" a request read, "-/path" its connection closed. One of a check before that is still
// open tells nothing here. (All under served_lock: else one could be found of this check, and told in the next.)
static pthread_mutex_t served_lock = PTHREAD_MUTEX_INITIALIZER;
static int check_gen, connections;
static char served[4096];
static void serve_anew(void) {
  pthread_mutex_lock(&served_lock);
  check_gen++, connections = 0, served[0] = 0;
  pthread_mutex_unlock(&served_lock);
}
static int serve_came(void) {  // (a connection: the check it is of)
  pthread_mutex_lock(&served_lock);
  int gen = check_gen;
  connections++;
  pthread_mutex_unlock(&served_lock);
  return gen;
}
static void serve_told(int gen, const char *mark, const char *path) {
  pthread_mutex_lock(&served_lock);
  if (gen == check_gen) strlcat(served, mark, sizeof served), strlcat(served, path, sizeof served);
  pthread_mutex_unlock(&served_lock);
}
static void answer(int fd, const char *head, const char *body) {
  char h[1024];
  int n = snprintf(h, sizeof h, "HTTP/1.1 %s\r\nContent-Length: %lu\r\nConnection: close\r\nCache-Control: no-store\r\n\r\n",
                   head, strlen(body));
  write(fd, h, (size_t)n);
  write(fd, body, strlen(body));
}
static void *serve_one(void *arg) {
  int fd = (int)(intptr_t)arg, gen = (int)((intptr_t)arg >> 32);
  char q[8192] = {0};
  size_t n = 0;
  while (n < sizeof q - 1 && !strstr(q, "\r\n\r\n")) {
    ssize_t r = read(fd, q + n, sizeof q - 1 - n);
    if (r <= 0) break;
    n += (size_t)r;
  }
  char path[256] = {0}, cookie[1024] = "none", agent[512] = "", body[4096];
  sscanf(q, "%*s %255s", path);
  serve_told(gen, " +", path);
  char *c = strcasestr(q, "\r\ncookie: "), *a = strcasestr(q, "\r\nuser-agent: ");
  if (c) sscanf(c + 10, "%1023[^\r]", cookie);
  if (a) sscanf(a + 14, "%511[^\r]", agent);
  if (!strncmp(path, "/hold", 5)) {
    hits_hold++;
    for (int i = 0; i < 1500 && !release_hold; i++) usleep(20000);
  } else if (!strncmp(path, "/to", 3)) {
    snprintf(body, sizeof body, "302 Found\r\nLocation: /page%s", path + 3);
    answer(fd, body, "");
  } else if (!strncmp(path, "/login", 6)) {
    answer(fd, "401 Unauthorized\r\nContent-Type: text/html\r\nWWW-Authenticate: Basic realm=\"r\"", "<title>refused</title>");
  } else if (!strncmp(path, "/file", 5)) {
    hits_file++;
    answer(fd, "200 OK\r\nContent-Type: application/zip\r\nContent-Disposition: attachment; filename=\"a.zip\"", "zipzip");
  } else if (!strncmp(path, "/icon", 5)) {
    answer(fd, "200 OK\r\nContent-Type: text/html", "<link rel=icon href=/i.png><title>icon</title>");
  } else {
    snprintf(body, sizeof body,
             "<!doctype html><title>%s</title><body data-agent='%s' data-cookie='%s'><input id=i><input id=j>"
             "<script>var keys=[],menus=0;addEventListener('keydown',e=>{keys.push(e.key);if(e.key=='s')e.preventDefault()});"
             "addEventListener('contextmenu',e=>menus++)</script><p style='height:3000px'>x",
             path, agent, cookie);
    answer(fd, "200 OK\r\nContent-Type: text/html", body);
  }
  close(fd);
  serve_told(gen, " -", path);
  return NULL;
}
static void *serve(void *arg) {
  for (;;) {
    int fd = accept((int)(intptr_t)arg, NULL, NULL);
    pthread_t t;
    if (fd < 0) continue;
    intptr_t one = (intptr_t)serve_came() << 32 | fd;
    if (!pthread_create(&t, NULL, serve_one, (void *)one)) pthread_detach(t);
  }
}
static void server_start(void) {
  signal(SIGPIPE, SIG_IGN);
  int fd = socket(AF_INET, SOCK_STREAM, 0);
  struct sockaddr_in a = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
  socklen_t n = sizeof a;
  if (bind(fd, (struct sockaddr *)&a, sizeof a) || listen(fd, 64) || getsockname(fd, (struct sockaddr *)&a, &n)) abort();
  server_port = ntohs(a.sin_port);
  pthread_t t;
  pthread_create(&t, NULL, serve, (void *)(intptr_t)fd);
}
// (a few at a time)
static const char *at(const char *path) {
  static char s[8][512];
  static int i;
  i = (i + 1) % 8;
  snprintf(s[i], sizeof s[i], "http://127.0.0.1:%d%s", server_port, path);
  return s[i];
}

// ---- the program ----

// Its windows are never on a screen nor the system's key one: they say they are, and the program gives them the keys as
// AppKit would (a shortcut first to the views, then to the menu, then as any key).
@interface TWindow : NSWindow
@end
@implementation TWindow
- (BOOL)isKeyWindow { return YES; }
// (seen, a locked screen or another window over it notwithstanding: a page not seen is one hidden)
- (NSWindowOcclusionState)occlusionState { return NSWindowOcclusionStateVisible; }
- (BOOL)canBecomeKeyWindow { return YES; }
@end
static NSMutableArray<NSString *> *menu_did;
@interface TApp : NSApplication
@end
@implementation TApp
- (void)sendEvent:(NSEvent *)e {
  if (e.type != NSEventTypeKeyDown) {
    [super sendEvent:e];
    return;
  }
  if (e.modifierFlags & NSEventModifierFlagCommand) {
    if ([e.window performKeyEquivalent:e] || [self.mainMenu performKeyEquivalent:e]) return;
  }
  [e.window sendEvent:e];
}
@end
// A parent with its y up, as AppKit's own views, or down.
@interface TParent : NSView
@property(nonatomic) BOOL down;
@property(nonatomic, strong) NSMutableArray<NSString *> *left;  // keys its web view left
@end
@implementation TParent
- (BOOL)isFlipped { return self.down; }
- (BOOL)acceptsFirstResponder { return YES; }
- (void)keyDown:(NSEvent *)e {
  if (!self.left) self.left = [NSMutableArray new];
  [self.left addObject:e.charactersIgnoringModifiers];
}
@end

static NSWindow *window_new(void) {
  NSWindow *w = [[TWindow alloc] initWithContentRect:NSMakeRect(0, 0, 800, 600) styleMask:NSWindowStyleMaskBorderless
                                             backing:NSBackingStoreBuffered defer:NO];
  w.releasedWhenClosed = NO;
  w.contentView = [[TParent alloc] initWithFrame:NSMakeRect(0, 0, 800, 600)];
  return w;
}

static void turn(double seconds) {
  @autoreleasepool {
    // Dispatch a queued AppKit event or return as soon as a source
    // delivers a callback. The caller owns the observation deadline.
    NSEvent *e = [NSApp nextEventMatchingMask:NSEventMaskAny untilDate:NSDate.distantPast
                                       inMode:NSDefaultRunLoopMode dequeue:YES];
    if (e) [NSApp sendEvent:e];
    else CFRunLoopRunInMode(kCFRunLoopDefaultMode, seconds, true);
  }
}
static void rest(double seconds) {
  NSDate *end = [NSDate dateWithTimeIntervalSinceNow:seconds];
  while (end.timeIntervalSinceNow > 0) turn(0.01);
}
// Waits for `c`, at most `s` seconds; what it is then.
#define UNTIL(c, s)                                                      \
  ({                                                                     \
    NSDate *end_ = [NSDate dateWithTimeIntervalSinceNow:(s)];            \
    while (!(c) && end_.timeIntervalSinceNow > 0) turn(0.01);            \
    (c);                                                                 \
  })

// What a view told.
typedef struct Rec {
  iv_web_view view;
  int opened, states, news, asks, gone, leaves, closes, navigates, after_destroy, destroy_in, nest, stuck;
  int32_t opened_error, leave_way;
  iv_web_state s;
  char url[512], title[256], icon[512], error_text[256], why[256], new_url[512], nav[2048], keys[512], last_key[32];
  int32_t cancel;           // `navigate`'s answer
  const char *take_before, *take_after;  // key codes taken, as "/40/"
  iv_web_navigation last_nav;
  iv_web_ask ask;
  char ask_text[256], ask_initial[256], ask_origin[256], ask_url[512], ask_name[256], ask_mime[128];
  uint64_t gone_id;
  uint32_t changed;
  struct Rec *popup;        // answers `popup` with this one's
  iv_web_popup_request popup_req;
  char popup_url[512];
  int popups, destroy_opener, bad_parent, bad_abi, custom_place, null_place;
  NSView *popup_parent;
} Rec;
enum { DESTROY_STATE = 1, DESTROY_OPENED = 2, DESTROY_NAVIGATE = 4, DESTROY_ASK = 8, DESTROY_KEY = 16 };

static void put(char *to, size_t n, iv_web_text t) {
  size_t k = t.length < n - 1 ? t.length : n - 1;
  if (k) memcpy(to, t.utf8, k);
  to[k] = 0;
}
static Rec *came(void *context, iv_web_view view) {
  Rec *r = context;
  CHECK(pthread_main_np());
  CHECK(!inside);
  CHECK(r->view == view || !r->view);
  if (r->after_destroy) CHECK(!"a callback after iv_web_destroy");
  return r;
}
static void maybe_destroy(Rec *r, int when) {
  if (!(r->destroy_in & when)) return;
  CHECK(iv_web_destroy(r->view) == IV_WEB_OK);
  r->after_destroy = 1;
}
static void on_state(void *context, iv_web_view view, const iv_web_state *s) {
  Rec *r = came(context, view);
  CHECK(s->struct_size == sizeof *s && s->changed);
  r->s = *s;
  r->states++;
  r->changed |= s->changed;
  put(r->url, sizeof r->url, s->url);
  put(r->title, sizeof r->title, s->title);
  put(r->icon, sizeof r->icon, s->icon_url);
  put(r->error_text, sizeof r->error_text, s->error_text);
  in_callback++;
  if (r->nest) {
    // (a menu, a drag or a modal dialog of the embedder's: what comes meanwhile still does)
    r->nest = 0;
    int before = r->opened;
    NSDate *end = [NSDate dateWithTimeIntervalSinceNow:10];
    while (r->opened == before && end.timeIntervalSinceNow > 0)
      [NSRunLoop.currentRunLoop runMode:NSEventTrackingRunLoopMode beforeDate:[NSDate dateWithTimeIntervalSinceNow:0.01]];
    CHECK(r->opened == before + 1);
  }
  in_callback--;
  maybe_destroy(r, DESTROY_STATE);
}
static void on_opened(void *context, iv_web_view view, int32_t error, iv_web_text why) {
  Rec *r = came(context, view);
  r->opened++;
  r->opened_error = error;
  put(r->why, sizeof r->why, why);
  maybe_destroy(r, DESTROY_OPENED);
}
static int32_t on_key(void *context, iv_web_view view, const iv_web_key *k) {
  Rec *r = came(context, view);
  put(r->last_key, sizeof r->last_key, k->key);
  char one[32];
  snprintf(one, sizeof one, "%s%s%u/", k->phase == IV_WEB_KEY_AFTER_PAGE ? "A" : "B", k->down ? "" : "u", k->key_code);
  strlcat(r->keys, one, sizeof r->keys);
  maybe_destroy(r, DESTROY_KEY);
  char want[32];
  snprintf(want, sizeof want, "/%u/", k->key_code);
  const char *takes = k->phase == IV_WEB_KEY_AFTER_PAGE ? r->take_after : r->take_before;
  return takes && strstr(takes, want);
}
static int32_t on_navigate(void *context, iv_web_view view, const iv_web_navigation *n) {
  Rec *r = came(context, view);
  char url[512];
  put(url, sizeof url, n->url);
  r->navigates++;
  r->last_nav = *n;
  char *path = strstr(url, "127.0.0.1:");
  path = path ? strchr(path, '/') : url;
  strlcat(r->nav, path, sizeof r->nav);
  strlcat(r->nav, n->redirect ? "(r) " : " ", sizeof r->nav);
  maybe_destroy(r, DESTROY_NAVIGATE);
  return r->cancel;
}
static void on_new_window(void *context, iv_web_view view, const iv_web_navigation *n) {
  Rec *r = came(context, view);
  r->news++;
  put(r->new_url, sizeof r->new_url, n->url);
}
static void on_leave(void *context, iv_web_view view, int32_t way) {
  Rec *r = came(context, view);
  r->leaves++;
  r->leave_way = way;
}
static void on_ask(void *context, iv_web_view view, const iv_web_ask *a) {
  Rec *r = came(context, view);
  r->asks++;
  r->ask = *a;
  put(r->ask_text, sizeof r->ask_text, a->text);
  put(r->ask_initial, sizeof r->ask_initial, a->initial);
  put(r->ask_origin, sizeof r->ask_origin, a->origin);
  put(r->ask_url, sizeof r->ask_url, a->url);
  put(r->ask_name, sizeof r->ask_name, a->suggested_name);
  put(r->ask_mime, sizeof r->ask_mime, a->mime);
  maybe_destroy(r, DESTROY_ASK);
}
static void on_ask_gone(void *context, iv_web_view view, uint64_t id) {
  Rec *r = came(context, view);
  r->gone++;
  r->gone_id = id;
}
static void on_close_asked(void *context, iv_web_view view) { came(context, view)->closes++; }
static int32_t on_popup(void *context, iv_web_view view, const iv_web_popup_request *q, iv_web_popup *p);

static iv_web_callbacks calls(Rec *r) {
  return (iv_web_callbacks){sizeof(iv_web_callbacks), IV_WEB_ABI_V1, r, on_state, on_opened, on_key, on_navigate,
                            on_new_window, on_leave, on_ask, on_ask_gone, NULL, on_close_asked};
}
static int32_t on_popup(void *context, iv_web_view view, const iv_web_popup_request *q, iv_web_popup *p) {
  Rec *r = came(context, view);
  r->popups++;
  r->popup_req = *q;
  put(r->popup_url, sizeof r->popup_url, q->url);
  CHECK(p->struct_size == sizeof *p && p->place && p->place->struct_size == sizeof *p->place && !p->callbacks);
  if (r->destroy_opener) {
    CHECK(iv_web_destroy(view) == IV_WEB_OK);
    r->after_destroy = 1;
  }
  if (!r->popup) return 0;
  static iv_web_callbacks cb;
  cb = calls(r->popup);
  if (r->bad_abi) cb.abi_version = 99;
  r->popup->view = q->view;
  p->callbacks = &cb;
  p->visible = 1;
  p->parent = r->bad_parent ? NULL : (__bridge void *)r->popup_parent;
  if (r->null_place) {
    p->place = NULL;
  } else if (r->custom_place) {
    static iv_web_place cp = {sizeof cp};
    cp.width = 321;
    cp.height = 234;
    p->place = &cp;
  } else {
    p->place->width = 300;
    p->place->height = 200;
  }
  return 1;
}

static char last_log[1024], all_log[1 << 16];
static void on_log(void *context, iv_web_text line) {
  (void)context;
  CHECK(pthread_main_np());
  put(last_log, sizeof last_log, line);
  strlcat(all_log, last_log, sizeof all_log);
  strlcat(all_log, "\n", sizeof all_log);
}
static void init(void) {
  iv_web_config c = {sizeof c, IV_WEB_ABI_V1, NULL, {0}, {0}, on_log};
  OK(iv_web_init(&c));
}
static iv_web_store store_new(const char *name, int persistent) {
  iv_web_store_options o = {sizeof o, persistent, T(name)};
  iv_web_store s = 0;
  OK(iv_web_store_open(&o, &s));
  CHECK(s);
  return s;
}
static iv_web_place place_of(double x, double y, double w, double h) {
  iv_web_place p = {sizeof p};
  p.x = x, p.y = y, p.width = w, p.height = h;
  return p;
}
// A view's options as most checks have them; `more` changes them.
static iv_web_result make(Rec *r, NSView *parent, iv_web_store store, const char *url, void (^more)(iv_web_options *)) {
  iv_web_callbacks cb = calls(r);
  iv_web_place p = place_of(10, 20, 400, 300);
  iv_web_options o = {sizeof o};
  o.visible = 1;
  o.parent = (__bridge void *)parent;
  o.store = store;
  o.place = &p;
  o.url = T(url);
  o.callbacks = &cb;
  o.background_rgba = 0xFFFFFFFF;
  if (more) more(&o);
  return IN(iv_web_create(&o, &r->view));
}
static WKWebView *web_of(Rec *r) {
  for (NSView *v in ((__bridge NSView *)iv_web_native_view(r->view)).subviews)
    if ([v isKindOfClass:WKWebView.class]) return (WKWebView *)v;
  return nil;
}
// (cameras and microphones of WebKit's own, for tests: a program with no Info.plist has none, and nobody is asked)
static void mock_capture(Rec *r) {
  WKPreferences *p = web_of(r).configuration.preferences;
  for (NSString *k in @[ @"_setMediaDevicesEnabled:", @"_setMockCaptureDevicesEnabled:" ]) {
    SEL s = NSSelectorFromString(k);
    CHECK([p respondsToSelector:s]);
    if ([p respondsToSelector:s]) ((void (*)(id, SEL, BOOL))objc_msgSend)(p, s, YES);
  }
}
static void page_stuck(Rec *r, const char *what);
static id eval(Rec *r, NSString *js) {
  // (a page found stuck is asked once more, for 5 s, and then no more: at 60 s a script the job's time is up, and this
  // run's log with it)
  if (r->stuck > 1) return nil;
  __block id out = nil;
  __block BOOL done = NO;
  [web_of(r) evaluateJavaScript:js completionHandler:^(id x, NSError *e) { out = x ?: e.localizedDescription, done = YES; }];
  // (WebKit may hold a popup's making up for tens of seconds: it lets its page read the user's fonts one by one)
  CHECK(UNTIL(done, r->stuck ? 5 : 60));
  if (done) {
    r->stuck = 0;
  } else {
    printf("  (no answer to: %s)\n", js.UTF8String);
    page_stuck(r, "a script");
  }
  return out;
}
static void destroy(Rec *r) {
  if (r->after_destroy) return;
  OK(iv_web_destroy(r->view));
  r->after_destroy = 1;
  CHECK(IN(iv_web_destroy(r->view)) == IV_WEB_GONE);
}
#define LOADED(r, name)                                                       \
  ({                                                                          \
    int ok_ = UNTIL(!strcmp((r)->title, name) && !(r)->s.loading, 20);        \
    if (!ok_) page_stuck(r, name ", 20 s");                                   \
    ok_;                                                                      \
  })

// ---- requests ----

typedef struct { int done; iv_web_result result; size_t count; char all[2048]; iv_web_cookie first; } Got;
static void on_done(void *context, iv_web_request q, iv_web_result r) {
  (void)q;
  CHECK(!inside);
  ((Got *)context)->done++;
  ((Got *)context)->result = r;
}
static void on_cookies(void *context, iv_web_request q, iv_web_result r, const iv_web_cookie *c, size_t n) {
  Got *g = context;
  on_done(g, q, r);
  g->count = n;
  if (n) g->first = c[0];
  for (size_t i = 0; i < n; i++) {
    char one[384], v[128], p[128];
    put(one, sizeof one, c[i].name);
    put(v, sizeof v, c[i].value);
    put(p, sizeof p, c[i].partition_site);
    strlcat(one, "=", sizeof one);
    strlcat(one, v, sizeof one);
    if (p[0]) {
      strlcat(one, "@", sizeof one);
      strlcat(one, p, sizeof one);
    }
    strlcat(one, ";", sizeof one);
    strlcat(g->all, one, sizeof g->all);
  }
}
static iv_web_cookie cookie(const char *name, const char *value) {
  iv_web_cookie c = {sizeof c};
  c.host_only = 1;
  c.name = T(name), c.value = T(value), c.domain = T("127.0.0.1"), c.path = T("/");
  return c;
}
static Got cookies_at(iv_web_store s, const char *url) {
  static Got g;
  memset(&g, 0, sizeof g);
  OK(iv_web_cookies_for_url(s, T(url), on_cookies, &g, NULL));
  CHECK(UNTIL(g.done, 15) && g.result == IV_WEB_OK);
  return g;
}

// ---- the engine's processes this program is answerable for (but the one that draws: iv_web_store_options) ----

extern int responsibility_spawnattrs_setdisclaim(posix_spawnattr_t *, int);
extern char **environ;
// Started again as answerable for itself, not whatever started it (that has other tests' engines too).
static void answer_for_self(char **argv) {
  if (getenv("WEBVIEW_TEST_SELF")) return;
  setenv("WEBVIEW_TEST_SELF", "1", 1);
  posix_spawnattr_t a;
  posix_spawnattr_init(&a);
  posix_spawnattr_setflags(&a, POSIX_SPAWN_SETEXEC);
  responsibility_spawnattrs_setdisclaim(&a, 1);
  posix_spawn(NULL, argv[0], NULL, &a, argv, environ);
  abort();
}
extern pid_t responsibility_get_pid_responsible_for_pid(pid_t);
static int engines_as(int role) {  // (how many; and with a role, each is given it)
  static pid_t pids[8192];
  int n = proc_listallpids(pids, sizeof pids), found = 0, cap = (int)(sizeof pids / sizeof *pids);
  if (n > cap) n = cap;
  for (int i = 0; i < n; i++) {
    char name[256] = "";
    if (pids[i] <= 0 || responsibility_get_pid_responsible_for_pid(pids[i]) != getpid()) continue;
    proc_name(pids[i], name, sizeof name);
    if (!strstr(name, "com.apple.WebKit") || strstr(name, ".GPU")) continue;
    if (role) setpriority(6 /* PRIO_DARWIN_ROLE */, (id_t)pids[i], role);
    found++;
  }
  return found;
}
static int engines(void) { return engines_as(0); }
static void dump_engines(const char *as, int pages_at) {  // (pages_at: and what each page's process is at)
  static pid_t pids[8192];
  int n = proc_listallpids(pids, sizeof pids), cap = (int)(sizeof pids / sizeof *pids), shown = 0;
  pid_t me = getpid();
  if (n > cap) n = cap;
  for (int i = 0; i < n; i++) {
    if (pids[i] <= 0 || pids[i] == me) continue;
    if (responsibility_get_pid_responsible_for_pid(pids[i]) != me) continue;
    char name[256] = "", path[PROC_PIDPATHINFO_MAXSIZE] = "";
    proc_name(pids[i], name, sizeof name);
    proc_pidpath(pids[i], path, sizeof path);
    int counted = strstr(name, "com.apple.WebKit") && !strstr(name, ".GPU");
    printf("  %s child pid=%d role=%d name=%s path=%s%s\n", as, (int)pids[i], getpriority(6, (id_t)pids[i]), name, path,
           counted ? "" : " (not counted by engines())");
    char ps[64];
    snprintf(ps, sizeof ps, "ps -o pri,stat,%%cpu,time,etime -p %d", (int)pids[i]);
    if (pages_at && strstr(name, "WebContent")) pages_at = process_look(pids[i]);  // (one took all its time: the last)
    else if (counted) look(ps);
    shown++;
  }
  if (!shown) printf("  %s child processes: none\n", as);
  fflush(stdout);
}
// None left within s seconds. (The system moves one let go of to the background, where it gets no time to end in while
// others keep every core busy; WebKit kills it 30 s later. So each is given the role of one in use. One that is still
// held ends in neither.)
#define ENGINES_ZERO(s)                                                                  \
  ({                                                                                     \
    int ok_ = UNTIL(engines_as(2 /* PRIO_DARWIN_ROLE_UI */) == 0, (s));                  \
    if (!ok_) dump_engines("leftover", 0);                                               \
    ok_;                                                                                 \
  })

// Logs a page that did not come in time, or that answers no script: what its view was told, how far WebKit has it and
// what of it reached the server. And once a run: what its process is at (while WebKit knows of none, as before one says
// it is up: what every page process here is at), which of the engine's services launchd runs, and what WebKit logged.
static void page_stuck(Rec *r, const char *what) {
  WKWebView *w = web_of(r);
  int pid = [[w valueForKey:@"_webProcessIdentifier"] intValue];
  r->stuck++;
  printf("  stuck: %s: told %d times: url '%s', title '%s', loading %d at %.2f, error %d '%s'; asked %d: %s; "
         "opened %d, error %d '%s'\n",
         what, r->states, r->url, r->title, r->s.loading, r->s.progress, r->s.error, r->error_text, r->navigates,
         r->nav, r->opened, r->opened_error, r->why);
  printf("  WebKit: url '%s', loading %d at %.2f, page process %d\n", w.URL.absoluteString.UTF8String ?: "(nil)",
         w.loading, w.estimatedProgress, pid);
  pthread_mutex_lock(&served_lock);
  printf("  server: %d connections:%s\n", connections, served);
  pthread_mutex_unlock(&served_lock);
  page_silent(w, what);
  static int looked;
  if (looked++) return;
  if (pid <= 0) dump_engines("engine", 1);
  char c[640];
  snprintf(c, sizeof c,
           "d=pid/%d; launchctl print $d | awk '/com.apple.WebKit.*-/ { print $1, $3 }' | while read p s; do"
           " echo $p $s $(launchctl print $d/$s | grep -E '^.(state|runs|last exit code) ='); done;"
           " log show --last 2m --style compact --predicate 'processIdentifier == %d AND"
           " subsystem == \"com.apple.WebKit\" AND category == \"Process\"' | cut -c12-220 | tail -200",
           getpid(), getpid());
  look(c);
}

// ================ the checks ================

static NSWindow *win;
static NSView *root(void) { return win.contentView; }

static void check_args(void) {
  iv_web_config c = {sizeof c, IV_WEB_ABI_V1, NULL, {0}, {0}, on_log};
  iv_web_store s = 0;
  iv_web_store_options o = {sizeof o, 0, T("x")};
  CHECK(iv_web_store_open(&o, &s) == IV_WEB_GONE);  // (before iv_web_init)
  c.abi_version = 9;
  CHECK(iv_web_init(&c) == IV_WEB_INVALID);
  c.abi_version = IV_WEB_ABI_V1, c.struct_size = 8;
  CHECK(iv_web_init(&c) == IV_WEB_INVALID);
  init();
  c.struct_size = sizeof c;
  CHECK(iv_web_init(&c) == IV_WEB_INVALID);  // (once)
  __block iv_web_result other = IV_WEB_OK;
  dispatch_async(dispatch_get_global_queue(0, 0), ^{ other = iv_web_shutdown(); });
  sleep(1);
  CHECK(other == IV_WEB_WRONG_THREAD);
  uint32_t can = iv_web_capabilities();
  CHECK((can & IV_WEB_CAN_SHOW) && (can & IV_WEB_CAN_POPUP) && (can & IV_WEB_CAN_MUTE) && (can & IV_WEB_CAN_HEAR));
  CHECK(iv_web_store_open(&o, NULL) == IV_WEB_INVALID);
  o.name = T("a\nb");
  CHECK(iv_web_store_open(&o, &s) == IV_WEB_INVALID && !s);
  o.name = T(""), o.persistent = 1;
  CHECK(iv_web_store_open(&o, &s) == IV_WEB_INVALID);
  s = store_new("x", 0);
  Rec r = {0};
  CHECK(make(&r, nil, s, "about:blank", nil) == IV_WEB_INVALID && !r.view);
  CHECK(make(&r, root(), 0, "about:blank", nil) == IV_WEB_INVALID);
  CHECK(make(&r, root(), 12345, "about:blank", nil) == IV_WEB_GONE);
  CHECK(make(&r, root(), s, "about:blank", ^(iv_web_options *o) { o->struct_size = 16; }) == IV_WEB_INVALID);
  CHECK(make(&r, root(), s, "about:blank", ^(iv_web_options *o) { ((iv_web_place *)o->place)->width = NAN; }) == IV_WEB_INVALID);
  CHECK(make(&r, root(), s, "about:blank", ^(iv_web_options *o) { ((iv_web_callbacks *)o->callbacks)->abi_version = 2; }) == IV_WEB_INVALID);
  CHECK(make(&r, root(), s, "about:blank", ^(iv_web_options *o) { o->asks = IV_WEB_ASK_FILES; }) == IV_WEB_UNSUPPORTED);
  CHECK(make(&r, root(), s, "about:blank", ^(iv_web_options *o) {
          o->asks = IV_WEB_ASK_ALERT, ((iv_web_callbacks *)o->callbacks)->ask = NULL;
        }) == IV_WEB_INVALID);
  CHECK(!(iv_web_ask_kinds() & IV_WEB_ASK_FILES) && (iv_web_ask_kinds() & IV_WEB_ASK_ALERT));
  iv_web_cookie bad = cookie("a", "b");
  bad.same_site = IV_WEB_SAME_SITE_NONE;  // (not secure)
  CHECK(make(&r, root(), s, "about:blank", ^(iv_web_options *o) { o->cookies = &bad, o->cookie_count = 1; }) == IV_WEB_INVALID);
  CHECK(iv_web_load(77, T("about:blank")) == IV_WEB_GONE && iv_web_cancel(77) == IV_WEB_GONE);
  CHECK(!root().subviews.count);
  OK(iv_web_store_close(s));
  CHECK(iv_web_store_close(s) == IV_WEB_GONE);
}

static void check_load(void) {
  iv_web_store s = store_new("", 0);
  Rec r = {0};
  OK(make(&r, root(), s, at("/page1?secret=q"), nil));
  CHECK(!r.opened && !r.states);
  CHECK(LOADED(&r, "/page1?secret=q"));
  CHECK(r.opened == 1 && !r.opened_error && !r.s.error && !strcmp(r.url, at("/page1?secret=q")));
  CHECK(!strcmp(r.nav, "/page1?secret=q "));
  CHECK((r.changed & (IV_WEB_CHANGED_URL | IV_WEB_CHANGED_TITLE | IV_WEB_CHANGED_LOADING)) ==
        (IV_WEB_CHANGED_URL | IV_WEB_CHANGED_TITLE | IV_WEB_CHANGED_LOADING));
  // a redirect's every hop asked of; the embedder's own loads too
  OK(iv_web_load(r.view, T(at("/to2"))));
  CHECK(LOADED(&r, "/page2"));
  CHECK(!strcmp(r.nav, "/page1?secret=q /to2 /page2(r) ") && r.s.can_go_back && !r.s.can_go_forward);
  // a same-document change is not asked of, but told
  eval(&r, @"location.hash='here'");
  CHECK(UNTIL(strstr(r.url, "/page2#here"), 5));
  eval(&r, @"history.pushState(0,'','/pushed')");
  CHECK(UNTIL(strstr(r.url, "/pushed"), 5) && r.navigates == 3);
  OK(iv_web_go(r.view, -1));
  CHECK(UNTIL(strstr(r.url, "/page2#here") && r.s.can_go_forward, 5));
  OK(iv_web_go(r.view, -1));
  CHECK(UNTIL(!strcmp(r.url, at("/page2")), 5));
  OK(iv_web_go(r.view, -1));
  CHECK(LOADED(&r, "/page1?secret=q") && r.navigates == 4);
  OK(iv_web_reload(r.view, 1));
  CHECK(UNTIL(r.navigates == 5 && !r.s.loading, 10));
  CHECK(IN(iv_web_go(r.view, 2)) == IV_WEB_INVALID && IN(iv_web_set_zoom(r.view, 0)) == IV_WEB_INVALID);
  OK(iv_web_set_zoom(r.view, 1.5));
  CHECK(web_of(&r).pageZoom == 1.5);
  // a cancelled one: the page stays, no error
  r.cancel = 1;
  OK(iv_web_load(r.view, T(at("/page3"))));
  CHECK(UNTIL(r.navigates == 6, 5));
  rest(0.3);
  CHECK(!r.s.error && !r.s.loading && !strcmp(r.url, at("/page1?secret=q")) && r.opened == 1);
  r.cancel = 0;
  OK(iv_web_load(r.view, T(at("/icon"))));
  CHECK(UNTIL(strstr(r.icon, "/i.png"), 10));
  // one that does not load, and one that is no address; then a page again
  OK(iv_web_load(r.view, T("http://127.0.0.1:47/x?token=1")));
  CHECK(UNTIL(r.s.error == IV_WEB_ERROR_LOAD, 10) && r.error_text[0] && strstr(r.url, "/icon"));
  OK(iv_web_load(r.view, T(at("/page4"))));
  CHECK(LOADED(&r, "/page4") && !r.s.error);
  OK(iv_web_load(r.view, T("no address")));
  CHECK(UNTIL(r.s.error == IV_WEB_ERROR_LOAD, 5));
  OK(iv_web_load(r.view, T("no-such-scheme:x")));
  CHECK(UNTIL(r.navigates == 10 && r.s.error == IV_WEB_ERROR_LOAD, 10));
  // its page's process killed: told, not loaded again by itself; loaded again when asked
  OK(iv_web_load(r.view, T(at("/page5"))));
  CHECK(LOADED(&r, "/page5"));
  pid_t pid = [[web_of(&r) valueForKey:@"_webProcessIdentifier"] intValue];
  CHECK(pid > 1);
  if (pid > 1) kill(pid, SIGKILL);
  CHECK(UNTIL(r.s.error == IV_WEB_ERROR_RENDERER_GONE, 10));
  int asked = r.navigates;
  rest(0.5);
  CHECK(r.navigates == asked && strstr(r.url, "/page5"));
  OK(iv_web_reload(r.view, 0));
  // (launchd starts one that was killed young again only once 10 s have passed)
  CHECK(UNTIL(!r.s.error && !r.s.loading, 25));
  destroy(&r);
  OK(iv_web_store_close(s));
  CHECK(!strstr(all_log, "secret") && !strstr(all_log, "token"));
}

static void check_first(void) {
  iv_web_store s = store_new("first", 0);
  // Batch 1: hidden, cancelled first page, refused connection (<= 3 concurrent WebContent processes).
  Rec a = {0}, b = {0}, c = {0};
  OK(make(&a, root(), s, at("/hidden"), ^(iv_web_options *o) { o->visible = 0; }));
  b.cancel = 1;
  OK(make(&b, root(), s, at("/b"), nil));
  OK(make(&c, root(), s, "http://127.0.0.1:47/", nil));
  CHECK(UNTIL(a.opened && b.opened && c.opened, 20));
  CHECK(!a.opened_error && LOADED(&a, "/hidden") && !strcmp([eval(&a, @"document.visibilityState") UTF8String], "hidden"));
  CHECK(b.opened_error == IV_WEB_ERROR_LOAD && !b.s.error);
  CHECK(c.opened_error == IV_WEB_ERROR_LOAD && UNTIL(c.s.error == IV_WEB_ERROR_LOAD, 5));
  rest(0.3);
  Rec *batch1[] = {&a, &b, &c};
  for (int i = 0; i < 3; i++) {
    CHECK(batch1[i]->opened == 1);
    destroy(batch1[i]);
  }
  // Batch 2: download, empty initial URL with own user-agent, no window at all.
  Rec e = {0}, f = {0}, g = {0};
  OK(make(&e, root(), s, at("/file"), nil));
  OK(make(&f, root(), s, "", ^(iv_web_options *o) { o->user_agent = T("Own/1"); }));
  NSView *alone = [[TParent alloc] initWithFrame:NSMakeRect(0, 0, 500, 500)];
  OK(make(&g, alone, s, at("/alone"), nil));
  CHECK(UNTIL(e.opened && f.opened && g.opened, 20));
  CHECK(e.opened_error == IV_WEB_ERROR_LOAD);
  CHECK(!f.opened_error && UNTIL(!strcmp(f.url, "about:blank"), 5));
  OK(iv_web_load(f.view, T(at("/agent"))));
  CHECK(LOADED(&f, "/agent") && [eval(&f, @"document.body.dataset.agent") isEqual:@"Own/1"]);
  CHECK(!g.opened_error && LOADED(&g, "/alone"));
  rest(0.3);
  Rec *batch2[] = {&e, &f, &g};
  for (int i = 0; i < 3; i++) {
    CHECK(batch2[i]->opened == 1);
    destroy(batch2[i]);
  }
  // Batch 3: one stopped, one gone over by another before it came.
  release_hold = 0;
  Rec d = {0}, h = {0};
  OK(make(&d, root(), s, at("/hold"), nil));
  OK(make(&h, root(), s, at("/hold"), nil));
  CHECK(UNTIL(hits_hold >= 2, 10));
  OK(iv_web_stop(d.view));
  OK(iv_web_load(h.view, T(at("/over"))));
  CHECK(UNTIL(d.opened && h.opened, 20));
  release_hold = 1;
  CHECK(d.opened_error == IV_WEB_ERROR_LOAD);
  CHECK(!h.opened_error && LOADED(&h, "/over"));
  rest(0.3);
  Rec *batch3[] = {&d, &h};
  for (int i = 0; i < 2; i++) {
    CHECK(batch3[i]->opened == 1);
    destroy(batch3[i]);
  }
  // a file's page, with the one beside it; a data: page
  NSString *dir = [NSTemporaryDirectory() stringByAppendingPathComponent:NSUUID.UUID.UUIDString];
  [NSFileManager.defaultManager createDirectoryAtPath:dir withIntermediateDirectories:YES attributes:nil error:nil];
  [@"document.title='beside'" writeToFile:[dir stringByAppendingPathComponent:@"b.js"] atomically:NO encoding:4 error:nil];
  NSString *page = [dir stringByAppendingPathComponent:@"a.html"];
  [@"<script src=b.js></script>" writeToFile:page atomically:NO encoding:4 error:nil];
  Rec p = {0}, q = {0};
  OK(make(&p, root(), s, [NSURL fileURLWithPath:page].absoluteString.UTF8String, nil));
  OK(make(&q, root(), s, "data:text/html,<title>data</title>", nil));
  CHECK(LOADED(&p, "beside") && LOADED(&q, "data"));
  destroy(&p);
  destroy(&q);
  [NSFileManager.defaultManager removeItemAtPath:dir error:nil];
  OK(iv_web_store_close(s));
}

static void check_destroy_inside(void) {
  iv_web_store s = store_new("inside", 0);
  const int when[] = {DESTROY_STATE, DESTROY_OPENED, DESTROY_NAVIGATE, DESTROY_ASK};
  for (int i = 0; i < 4; i++) {
    Rec r = {0};
    r.destroy_in = when[i];
    OK(make(&r, root(), s, when[i] == DESTROY_ASK ? "data:text/html,<script>alert(1)</script>" : at("/in"),
            ^(iv_web_options *o) { o->asks = IV_WEB_ASK_ALERT; }));
    CHECK(UNTIL(r.after_destroy, 20));
    CHECK(!iv_web_native_view(r.view));
    rest(0.2);
  }
  // a nested loop in a callback: the next ones still come
  Rec r = {0};
  r.nest = 1;
  OK(make(&r, root(), s, at("/nested"), nil));
  CHECK(LOADED(&r, "/nested"));
  destroy(&r);
  // made and destroyed at once; its parent out of its window, or gone from it, by then
  Rec q = {0}, p = {0};
  OK(make(&q, root(), s, at("/q"), nil));
  destroy(&q);
  NSView *mid = [[TParent alloc] initWithFrame:NSMakeRect(0, 0, 500, 500)];
  [root() addSubview:mid];
  OK(make(&p, mid, s, at("/p"), nil));
  CHECK(LOADED(&p, "/p"));
  [mid removeFromSuperview];
  destroy(&p);
  CHECK(!mid.subviews.count && !root().subviews.count);
  rest(0.3);
  OK(iv_web_store_close(s));
}

static void check_place(void) {
  iv_web_store s = store_new("place", 0);
  for (int down = 0; down < 2; down++) {
    TParent *p = [[TParent alloc] initWithFrame:NSMakeRect(0, 0, 800, 600)];
    p.down = down;
    [root() addSubview:p];
    NSView *beside = [[NSView alloc] initWithFrame:NSMakeRect(0, 0, 10, 10)];
    [p addSubview:beside];
    Rec r = {0}, q = {0};
    OK(make(&r, p, s, at("/place"), nil));
    NSView *box = (__bridge NSView *)iv_web_native_view(r.view);
    // (from the parent's top-left corner whichever way its y runs, as it grows too)
    CHECK(NSEqualRects(box.frame, down ? NSMakeRect(10, 20, 400, 300) : NSMakeRect(10, 280, 400, 300)));
    [p setFrameSize:NSMakeSize(900, 700)];
    CHECK(NSEqualRects(box.frame, down ? NSMakeRect(10, 20, 400, 300) : NSMakeRect(10, 380, 400, 300)));
    CHECK(LOADED(&r, "/place"));
    iv_web_place a = place_of(50, 60, 200, 100);
    a.clip_x = 60, a.clip_y = 80, a.clip_width = 1000, a.clip_height = 30;
    OK(iv_web_set_place(r.view, &a));
    CHECK(NSEqualRects(box.frame, NSMakeRect(60, down ? 80 : 590, 190, 30)));
    CHECK(NSEqualRects(web_of(&r).frame, NSMakeRect(-10, -20, 200, 100)));  // (the page laid out in the whole of it)
    CHECK(UNTIL([eval(&r, @"innerWidth") intValue] == 200, 5));
    // corners all one, then each its own
    a = place_of(0, 0, 200, 100);
    for (int i = 0; i < 4; i++) a.radii[i] = 12;
    OK(iv_web_set_place(r.view, &a));
    CHECK(web_of(&r).layer.cornerRadius == 12 && web_of(&r).layer.masksToBounds && !web_of(&r).layer.mask);
    a.radii[2] = 0, a.radii[3] = 500;
    OK(iv_web_set_place(r.view, &a));
    CALayer *l = web_of(&r).layer;
    CAShapeLayer *m = (CAShapeLayer *)l.mask;
    CHECK([m isKindOfClass:CAShapeLayer.class]);
    // (its corners' points: in where it is square, out where it is round; the layer's y as it runs)
    BOOL (^in)(double, double) = ^BOOL(double x, double y) {
      return CGPathContainsPoint(m.path, NULL, CGPointMake(x, l.contentsAreFlipped ? y : 100 - y), NO);
    };
    CHECK(!in(1, 1) && !in(199, 1) && in(199, 99) && !in(10, 90) && in(100, 50) && in(8, 8));
    a.radii[0] = -1;
    CHECK(IN(iv_web_set_place(r.view, &a)) == IV_WEB_INVALID);
    // order: above all as made; below, above and right by another
    OK(make(&q, p, s, at("/q"), nil));
    NSView *b2 = (__bridge NSView *)iv_web_native_view(q.view);
    CHECK([p.subviews isEqual:(@[ beside, box, b2 ])]);
    OK(iv_web_set_order(q.view, NULL, -1));
    CHECK([p.subviews isEqual:(@[ b2, beside, box ])]);
    OK(iv_web_set_order(q.view, (__bridge void *)beside, 1));
    CHECK([p.subviews isEqual:(@[ beside, b2, box ])]);
    OK(iv_web_set_order(r.view, (__bridge void *)beside, -1));
    CHECK([p.subviews isEqual:(@[ box, beside, b2 ])]);
    OK(iv_web_set_order(r.view, NULL, 1));
    OK(iv_web_set_visible(r.view, 0));
    CHECK(box.hidden && UNTIL([eval(&r, @"document.hidden") boolValue], 5));
    OK(iv_web_set_visible(r.view, 1));
    CHECK(!box.hidden && [p.subviews isEqual:(@[ beside, b2, box ])]);
    CHECK(IN(iv_web_set_order(r.view, (__bridge void *)root(), 1)) == IV_WEB_INVALID);
    // another parent, in another window: the same page
    eval(&r, @"window.kept=7");
    NSWindow *other = window_new();
    a = place_of(5, 5, 100, 100);
    OK(iv_web_set_parent(r.view, (__bridge void *)other.contentView, &a));
    CHECK(box.window == other && NSEqualRects(box.frame, NSMakeRect(5, 495, 100, 100)));
    CHECK([eval(&r, @"window.kept") intValue] == 7 && r.opened == 1);
    CHECK([p.subviews isEqual:(@[ beside, b2 ])]);
    // drops: none on one that takes none, a page loaded and resized too
    CHECK(!web_of(&r).registeredDraggedTypes.count);
    destroy(&q);
    q = (Rec){0};
    OK(make(&q, p, s, at("/drops"), ^(iv_web_options *o) { o->accept_drops = 1; }));
    CHECK(LOADED(&q, "/drops") && web_of(&q).registeredDraggedTypes.count);
    destroy(&q);
    destroy(&r);
    [p removeFromSuperview];
  }
  OK(iv_web_store_close(s));
}

static void check_cookies(void) {
  iv_web_store a = store_new("one", 0), again = store_new("one", 0), b = store_new("two", 0);
  iv_web_cookie c[2] = {cookie("first", "1"), cookie("second", "2")};
  c[1].http_only = 1, c[1].same_site = IV_WEB_SAME_SITE_STRICT, c[1].expires_unix = NSDate.date.timeIntervalSince1970 + 1000;
  // with the first request, and in the store of that name alone
  Rec r = {0}, q = {0}, n = {0};
  iv_web_cookie *cs = c;
  OK(make(&r, root(), a, at("/first"), ^(iv_web_options *o) { o->cookies = cs, o->cookie_count = 2; }));
  OK(iv_web_load(r.view, T(at("/then"))));  // (waits as the first page does)
  CHECK(LOADED(&r, "/then"));
  CHECK([eval(&r, @"document.body.dataset.cookie") rangeOfString:@"first=1"].length);
  OK(make(&q, root(), again, at("/again"), nil));
  OK(make(&n, root(), b, at("/other"), nil));
  CHECK(LOADED(&q, "/again") && LOADED(&n, "/other"));
  CHECK([eval(&q, @"document.body.dataset.cookie") rangeOfString:@"second=2"].length);
  CHECK([eval(&n, @"document.body.dataset.cookie") isEqual:@"none"]);
  Got g = cookies_at(a, at("/x"));
  CHECK(g.count == 2 && strstr(g.all, "first=1;") && strstr(g.all, "second=2;"));
  CHECK(cookies_at(b, at("/x")).count == 0);
  CHECK(cookies_at(a, "http://127.0.0.2/").count == 0);
  // told as it was given; put out by one that has ended
  iv_web_cookie one = c[1];
  one.path = T("/deep");
  Got w = {0};
  OK(iv_web_cookies_set(b, &one, 1, on_done, &w, NULL));
  CHECK(UNTIL(w.done, 10) && w.result == IV_WEB_OK);
  CHECK(cookies_at(b, at("/shallow")).count == 0);
  g = cookies_at(b, at("/deep/x"));
  CHECK(g.count == 1 && g.first.host_only && g.first.http_only && !g.first.secure &&
        g.first.same_site == IV_WEB_SAME_SITE_STRICT && fabs(g.first.expires_unix - one.expires_unix) < 2);
  one.expires_unix = 1000;
  w = (Got){0};
  OK(iv_web_cookies_set(b, &one, 1, on_done, &w, NULL));
  CHECK(UNTIL(w.done, 10) && w.result == IV_WEB_OK && cookies_at(b, at("/deep/x")).count == 0);
  // delete one by (name, domain, path) while leaving another untouched
  iv_web_cookie_key dk = {sizeof dk, T("first"), T("127.0.0.1"), T("/")};
  w = (Got){0};
  OK(iv_web_cookies_delete(a, &dk, 1, on_done, &w, NULL));
  CHECK(UNTIL(w.done, 10) && w.result == IV_WEB_OK);
  g = cookies_at(a, at("/x"));
  CHECK(g.count == 1 && !strstr(g.all, "first=1;") && strstr(g.all, "second=2;"));
  // deleting a cookie not present is OK; invalid key / mixed stride / cross without partition_site are refused
  w = (Got){0};
  OK(iv_web_cookies_delete(a, &dk, 1, on_done, &w, NULL));
  CHECK(UNTIL(w.done, 10) && w.result == IV_WEB_OK);
  iv_web_cookie_key badk = {sizeof badk, T(""), T("127.0.0.1"), T("/")};
  CHECK(IN(iv_web_cookies_delete(a, &badk, 1, on_done, &w, NULL)) == IV_WEB_INVALID);
  iv_web_cookie_key bad_cross = {sizeof bad_cross, T("x"), T("127.0.0.1"), T("/"), {0}, 1};
  CHECK(IN(iv_web_cookies_delete(a, &bad_cross, 1, on_done, &w, NULL)) == IV_WEB_INVALID);
  iv_web_cookie_key mixed_k[2] = {dk, dk};
  mixed_k[1].struct_size = (uint32_t)(offsetof(iv_web_cookie_key, path) + sizeof(iv_web_text));
  CHECK(IN(iv_web_cookies_delete(a, mixed_k, 2, on_done, &w, NULL)) == IV_WEB_INVALID);

  // Old-size struct_size (omitting partition_site) remains accepted on input
  typedef struct {
    uint32_t struct_size;
    iv_web_text name, domain, path;
  } OldCookieKey;
  OldCookieKey old_k = {sizeof old_k, T("second"), T("127.0.0.1"), T("/")};
  w = (Got){0};
  OK(iv_web_cookies_delete(a, (const iv_web_cookie_key *)&old_k, 1, on_done, &w, NULL));
  CHECK(UNTIL(w.done, 10) && w.result == IV_WEB_OK && cookies_at(a, at("/x")).count == 0);

  // CHIPS partitioned cookies: probe NSHTTPCookie StoragePartition support first so a broken write never silently skips
  NSHTTPCookie *probe_ck = [NSHTTPCookie cookieWithProperties:@{
    NSHTTPCookieName : @"p", NSHTTPCookieValue : @"1", NSHTTPCookieDomain : @"example.test",
    NSHTTPCookiePath : @"/", NSHTTPCookieSecure : @"TRUE", @"StoragePartition" : @"https://top-a.test"
  }];
  BOOL os_chips = [probe_ck.properties[@"StoragePartition"] isEqual:@"https://top-a.test"];
  printf("  chips: StoragePartition supported=%d\n", (int)os_chips);

  iv_web_cookie pc_unpart = cookie("chip", "plain");
  pc_unpart.domain = T("example.test"), pc_unpart.secure = 1, pc_unpart.same_site = IV_WEB_SAME_SITE_NONE;
  iv_web_cookie pc_a = pc_unpart;
  pc_a.value = T("partA"), pc_a.partition_site = T("https://top-a.test");
  iv_web_cookie pc_b = pc_unpart;
  pc_b.value = T("partB"), pc_b.partition_site = T("https://top-b.test");
  w = (Got){0};
  OK(iv_web_cookies_set(b, &pc_unpart, 1, on_done, &w, NULL));
  CHECK(UNTIL(w.done, 10) && w.result == IV_WEB_OK);
  w = (Got){0};
  iv_web_result pr = IN(iv_web_cookies_set(b, &pc_a, 1, on_done, &w, NULL));
  if (os_chips) {
    // WebKit on this macOS retains StoragePartition: require full cross-partition read & isolated delete to pass
    CHECK(pr == IV_WEB_OK && UNTIL(w.done, 10) && w.result == IV_WEB_OK);
    w = (Got){0};
    OK(iv_web_cookies_set(b, &pc_b, 1, on_done, &w, NULL));
    CHECK(UNTIL(w.done, 10) && w.result == IV_WEB_OK);
    g = cookies_at(b, "https://example.test/");
    CHECK(g.count == 3 && strstr(g.all, "chip=plain;") && strstr(g.all, "chip=partA@https://top-a.test;") &&
          strstr(g.all, "chip=partB@https://top-b.test;"));
    // Deleting unpartitioned leaves both partitioned cookies intact
    iv_web_cookie_key del_plain = {sizeof del_plain, T("chip"), T("example.test"), T("/")};
    w = (Got){0};
    OK(iv_web_cookies_delete(b, &del_plain, 1, on_done, &w, NULL));
    CHECK(UNTIL(w.done, 10) && w.result == IV_WEB_OK);
    g = cookies_at(b, "https://example.test/");
    CHECK(g.count == 2 && !strstr(g.all, "chip=plain;") && strstr(g.all, "chip=partA@https://top-a.test;") &&
          strstr(g.all, "chip=partB@https://top-b.test;"));
    // Deleting top-a leaves top-b intact
    iv_web_cookie_key del_a = {sizeof del_a, T("chip"), T("example.test"), T("/"), T("https://top-a.test"), 0};
    w = (Got){0};
    OK(iv_web_cookies_delete(b, &del_a, 1, on_done, &w, NULL));
    CHECK(UNTIL(w.done, 10) && w.result == IV_WEB_OK);
    g = cookies_at(b, "https://example.test/");
    CHECK(g.count == 1 && !strstr(g.all, "chip=partA@") && strstr(g.all, "chip=partB@https://top-b.test;"));
    // Deleting top-b clears the last one
    iv_web_cookie_key del_b = {sizeof del_b, T("chip"), T("example.test"), T("/"), T("https://top-b.test"), 0};
    w = (Got){0};
    OK(iv_web_cookies_delete(b, &del_b, 1, on_done, &w, NULL));
    CHECK(UNTIL(w.done, 10) && w.result == IV_WEB_OK && cookies_at(b, "https://example.test/").count == 0);
  } else {
    // Older macOS where NSHTTPCookie drops StoragePartition: must fail honestly and leave plain cookie untouched
    CHECK(pr == IV_WEB_INVALID || (pr == IV_WEB_OK && UNTIL(w.done, 10) && w.result == IV_WEB_FAILED));
    g = cookies_at(b, "https://example.test/");
    CHECK(g.count == 1 && strstr(g.all, "chip=plain;"));
  }
  // Restore `second` in store `a` so the rest of check_cookies (cancel/clear) sees a non-empty store
  w = (Got){0};
  OK(iv_web_cookies_set(a, &c[1], 1, on_done, &w, NULL));
  CHECK(UNTIL(w.done, 10) && w.result == IV_WEB_OK);
  // one cancelled is not answered
  Got no = {0};
  iv_web_request rq = 0;
  OK(iv_web_cookies_for_url(a, T(at("/")), on_cookies, &no, &rq));
  OK(iv_web_cancel(rq));
  CHECK(IN(iv_web_cancel(rq)) == IV_WEB_GONE);
  CHECK(IN(iv_web_cookies_for_url(a, T("nonsense"), on_cookies, &no, NULL)) == IV_WEB_INVALID);
  // a store cleared: its views closed and told, the others' left; new ones in it as new
  w = (Got){0};
  OK(iv_web_store_clear(again, on_done, &w, NULL));
  CHECK(UNTIL(w.done, 15) && w.result == IV_WEB_OK && !no.done);
  CHECK(UNTIL(r.s.error == IV_WEB_ERROR_STORE_CLEARED && q.s.error == IV_WEB_ERROR_STORE_CLEARED, 5));
  CHECK(!n.s.error && !web_of(&r) && cookies_at(a, at("/x")).count == 0);
  OK(iv_web_load(r.view, T(at("/dead"))));  // (does nothing)
  Rec m = {0};
  OK(make(&m, root(), a, at("/new"), nil));
  CHECK(LOADED(&m, "/new") && [eval(&m, @"document.body.dataset.cookie") isEqual:@"none"]);
  destroy(&r), destroy(&q), destroy(&n), destroy(&m);
  OK(iv_web_store_close(a));
  OK(iv_web_store_close(again));
  OK(iv_web_store_close(b));
}

// The engine's processes: none before a store is first used, none once it is let go of, whatever used it.
static void check_processes(void) {
  OK(iv_web_shutdown());
  CHECK(ENGINES_ZERO(20));
  init();
  BOOL kept = (iv_web_capabilities() & IV_WEB_CAN_KEEP) != 0;
  for (int persistent = 0; persistent <= kept; persistent++) {
    char name[64];
    snprintf(name, sizeof name, "webview-test-%d", getpid());
    iv_web_store s = store_new(name, persistent);
    rest(0.3);
    CHECK(engines() == 0);
    // cookies alone, no view
    iv_web_cookie c = cookie("alone", "1");
    c.expires_unix = NSDate.date.timeIntervalSince1970 + 1000;
    Got w = {0};
    OK(iv_web_cookies_set(s, &c, 1, on_done, &w, NULL));
    CHECK(UNTIL(w.done, 15) && w.result == IV_WEB_OK);
    CHECK(engines() > 0);
    OK(iv_web_store_close(s));
    CHECK(ENGINES_ZERO(20));
    printf("  %s store, cookies alone: %d left\n", persistent ? "persistent" : "per-run", engines());
    // a view, its store closed before it
    s = store_new(name, persistent);
    CHECK(cookies_at(s, at("/")).count == (persistent ? 1 : 0));
    if (persistent) {
      // deleting one cookie in a persistent store persists across close and reopen
      iv_web_cookie c2 = cookie("keep", "2");
      c2.expires_unix = NSDate.date.timeIntervalSince1970 + 1000;
      w = (Got){0};
      OK(iv_web_cookies_set(s, &c2, 1, on_done, &w, NULL));
      CHECK(UNTIL(w.done, 15) && w.result == IV_WEB_OK);
      iv_web_cookie_key dk = {sizeof dk, T("alone"), T("127.0.0.1"), T("/")};
      w = (Got){0};
      OK(iv_web_cookies_delete(s, &dk, 1, on_done, &w, NULL));
      CHECK(UNTIL(w.done, 15) && w.result == IV_WEB_OK);
      OK(iv_web_store_close(s));
      CHECK(ENGINES_ZERO(20));
      s = store_new(name, 1);
      Got g = cookies_at(s, at("/"));
      CHECK(g.count == 1 && !strstr(g.all, "alone=1;") && strstr(g.all, "keep=2;"));
    }
    Rec r = {0};
    OK(make(&r, root(), s, at("/gone"), nil));
    OK(iv_web_store_close(s));
    CHECK(LOADED(&r, "/gone") && engines() > 0);
    destroy(&r);
    CHECK(ENGINES_ZERO(20));
    printf("  %s store, a view: %d left\n", persistent ? "persistent" : "per-run", engines());
    if (persistent) {
      s = store_new(name, 1);
      w = (Got){0};
      OK(iv_web_store_clear(s, on_done, &w, NULL));
      CHECK(UNTIL(w.done, 15));
      CHECK(cookies_at(s, at("/")).count == 0);
      OK(iv_web_store_close(s));
    }
  }
}

static void check_asks(void) {
  iv_web_store s = store_new("asks", 0);
  // none taken: a default each, and a line to the log
  Rec r = {0};
  OK(make(&r, root(), s, at("/none"), nil));
  CHECK(LOADED(&r, "/none"));
  mock_capture(&r);
  OK(iv_web_load(r.view, T(at("/none2"))));
  CHECK(LOADED(&r, "/none2"));
  all_log[0] = 0;
  CHECK([eval(&r, @"alert('a');String([confirm('b'),prompt('c','d')])") isEqual:@"false,"]);
  CHECK(strstr(all_log, "refused") && !r.asks);
  eval(&r, @"navigator.mediaDevices.getUserMedia({audio:true}).then(()=>window.m='yes',e=>window.m=e.name);0");
  CHECK(UNTIL([eval(&r, @"window.m") isEqual:@"NotAllowedError"], 10));
  eval(&r, @"navigator.geolocation.getCurrentPosition(()=>window.g='yes',e=>window.g='no'+e.code);0");
  CHECK(UNTIL([[eval(&r, @"window.g") description] hasPrefix:@"no"], 10));
  int files = hits_file;
  OK(iv_web_load(r.view, T(at("/file"))));
  CHECK(UNTIL(hits_file > files && strstr(all_log, "download"), 10));
  eval(&r, @"var a=document.createElement('a');a.href='blob:x';a.download='x';document.body.append(a);a.click()");
  OK(iv_web_load(r.view, T(at("/login"))));
  CHECK(LOADED(&r, "refused") && !r.s.error && strstr(all_log, "a login"));
  destroy(&r);
  // taken: answered, at once or late, or gone with the page
  Rec t = {0};
  const uint32_t kinds = IV_WEB_ASK_CONFIRM | IV_WEB_ASK_PROMPT | IV_WEB_ASK_PERMISSION | IV_WEB_ASK_DOWNLOAD;
  OK(make(&t, root(), s, at("/asks"), ^(iv_web_options *o) { o->asks = kinds; }));
  CHECK(LOADED(&t, "/asks"));
  mock_capture(&t);
  OK(iv_web_reload(t.view, 0));
  CHECK(UNTIL(t.navigates == 2 && !t.s.loading, 20));
  __block id said = nil;
  WKWebView *web = web_of(&t);
  [web evaluateJavaScript:@"prompt('who?','me')" completionHandler:^(id x, NSError *e) { said = x ?: NSNull.null; }];
  CHECK(UNTIL(t.asks == 1, 10));
  CHECK(t.ask.kind == IV_WEB_ASK_PROMPT && t.ask.id && t.ask.main_frame && !strcmp(t.ask_text, "who?") &&
        !strcmp(t.ask_initial, "me"));
  char origin[64];
  snprintf(origin, sizeof origin, "http://127.0.0.1:%d", server_port);
  CHECK(!strcmp(t.ask_origin, origin));
  rest(0.2);
  CHECK(!said);
  iv_web_answer_values yes = {sizeof yes, 1};
  yes.text = T("you");
  CHECK(IN(iv_web_answer(t.view, 999999, &yes)) == IV_WEB_GONE);
  OK(iv_web_answer(t.view, t.ask.id, &yes));
  CHECK(IN(iv_web_answer(t.view, t.ask.id, &yes)) == IV_WEB_GONE);
  CHECK(UNTIL(said, 5) && [said isEqual:@"you"]);
  said = nil;
  [web evaluateJavaScript:@"confirm('sure?')" completionHandler:^(id x, NSError *e) { said = x ?: NSNull.null; }];
  CHECK(UNTIL(t.asks == 2, 10) && t.ask.kind == IV_WEB_ASK_CONFIRM);
  iv_web_answer_values no = {sizeof no};
  OK(iv_web_answer(t.view, t.ask.id, &no));
  CHECK(UNTIL(said, 5) && ![said boolValue]);
  // the camera and the microphone: only all that was asked is a yes
  eval(&t, @"navigator.mediaDevices.getUserMedia({audio:true,video:true}).then(()=>window.m='yes',e=>window.m=e.name);0");
  CHECK(UNTIL(t.asks == 3 || [eval(&t, @"window.m") isKindOfClass:NSString.class], 10));
  if (t.asks == 3) {
    CHECK(t.ask.kind == IV_WEB_ASK_PERMISSION && t.ask.permissions == (IV_WEB_PERMIT_CAMERA | IV_WEB_PERMIT_MICROPHONE));
    yes.permissions = IV_WEB_PERMIT_CAMERA;
    OK(iv_web_answer(t.view, t.ask.id, &yes));
    CHECK(UNTIL([eval(&t, @"window.m") isEqual:@"NotAllowedError"], 10));
  } else {
    printf("  (no camera nor microphone here: not asked for: %s)\n", [eval(&t, @"window.m") UTF8String]);
  }
  // a download, where it is told to; one already there not replaced; one refused
  NSString *dir = [NSTemporaryDirectory() stringByAppendingPathComponent:NSUUID.UUID.UUIDString];
  [NSFileManager.defaultManager createDirectoryAtPath:dir withIntermediateDirectories:YES attributes:nil error:nil];
  NSString *to = [dir stringByAppendingPathComponent:@"got it.zip"];
  for (int i = 0; i < 3; i++) {
    int before = t.asks;
    all_log[0] = 0;
    OK(iv_web_load(t.view, T(at("/file"))));
    CHECK(UNTIL(t.asks == before + 1, 10));
    CHECK(t.ask.kind == IV_WEB_ASK_DOWNLOAD && !strcmp(t.ask_name, "a.zip") && !strcmp(t.ask_url, at("/file")) &&
          !strcmp(t.ask_mime, "application/zip") && t.ask.size == 6);
    iv_web_text path = T(to.UTF8String), near = T("got.zip");
    iv_web_text nul_path = {"/tmp/a\0b.zip", 12};
    yes.paths = &near, yes.path_count = 1;
    CHECK(IN(iv_web_answer(t.view, t.ask.id, &yes)) == IV_WEB_INVALID);  // (no full path: still to be answered)
    yes.paths = &nul_path;
    CHECK(IN(iv_web_answer(t.view, t.ask.id, &yes)) == IV_WEB_INVALID);  // (embedded NUL refused)
    yes.paths = &path;
    OK(iv_web_answer(t.view, t.ask.id, i < 2 ? &yes : &no));
    CHECK(UNTIL(strstr(all_log, i == 0 ? "completed" : i == 1 ? "failed" : "cancelled"), 10));
    CHECK([[NSString stringWithContentsOfFile:to encoding:4 error:nil] isEqual:@"zipzip"]);
  }
  [NSFileManager.defaultManager removeItemAtPath:dir error:nil];
  CHECK(!t.s.error && strstr(t.url, "/asks") && !t.gone);
  // gone with its page, before an answer; and with its view
  [web evaluateJavaScript:@"setTimeout(()=>confirm('late'),0)" completionHandler:nil];
  int before = t.asks;
  CHECK(UNTIL(t.asks == before + 1, 10));
  uint64_t id = t.ask.id;
  pid_t pid = [[web valueForKey:@"_webProcessIdentifier"] intValue];
  CHECK(pid > 1);
  if (pid > 1) kill(pid, SIGKILL);  // (0 is what it says of none: this test's whole group)
  CHECK(UNTIL(t.gone == 1, 10) && t.gone_id == id && IN(iv_web_answer(t.view, id, &no)) == IV_WEB_GONE);
  OK(iv_web_reload(t.view, 0));
  CHECK(UNTIL(!t.s.error && !t.s.loading, 25));
  [web_of(&t) evaluateJavaScript:@"setTimeout(()=>confirm('last'),0)" completionHandler:nil];
  CHECK(UNTIL(t.asks == before + 2, 10));
  destroy(&t);
  CHECK(IN(iv_web_answer(t.view, t.ask.id, &no)) == IV_WEB_GONE);
  rest(0.2);
  OK(iv_web_store_close(s));
}

static void press(Rec *r, unsigned short code, NSString *c, NSEventModifierFlags m) {
  for (int up = 0; up < 2; up++) {
    NSEvent *e = [NSEvent keyEventWithType:up ? NSEventTypeKeyUp : NSEventTypeKeyDown location:NSZeroPoint modifierFlags:m
                                 timestamp:NSProcessInfo.processInfo.systemUptime windowNumber:web_of(r).window.windowNumber
                                   context:nil characters:c charactersIgnoringModifiers:c isARepeat:NO keyCode:code];
    if (up) [web_of(r) keyUp:e];
    else [NSApp sendEvent:e];
  }
}
@interface Doer : NSObject
@end
@implementation Doer
- (void)did:(NSMenuItem *)i { [menu_did addObject:i.keyEquivalent]; }
@end

static void check_keys(void) {
  menu_did = [NSMutableArray new];
  Doer *doer = [Doer new];
  NSMenu *bar = [NSMenu new], *sub = [NSMenu new];
  [bar addItemWithTitle:@"M" action:nil keyEquivalent:@""].submenu = sub;
  for (NSString *k in @[ @"k", @"j", @"s" ]) [sub addItemWithTitle:k action:@selector(did:) keyEquivalent:k].target = doer;
  NSApp.mainMenu = bar;
  iv_web_store s = store_new("keys", 0);
  Rec r = {0};
  r.take_before = "/38/", r.take_after = "/40/";  // (j; k)
  OK(make(&r, root(), s, at("/keys"), nil));
  CHECK(LOADED(&r, "/keys"));
  const NSEventModifierFlags cmd = NSEventModifierFlagCommand;
  // not its own while the focus is another's
  [win makeFirstResponder:root()];
  press(&r, 40, @"k", cmd);
  CHECK(!strstr(r.keys, "B40/") && [menu_did isEqual:@[ @"k" ]]);
  [menu_did removeAllObjects];
  r.keys[0] = 0;
  OK(iv_web_focus(r.view));
  CHECK(UNTIL(r.s.focused, 5));
  eval(&r, @"keys=[]");
  press(&r, 38, @"j", cmd);  // taken before the page: neither it nor the menu has it
  CHECK(!strcmp(r.last_key, "j"));
  press(&r, 40, @"k", cmd);  // left by the page, taken after it: the menu has it not
  CHECK(UNTIL(strstr(r.keys, "A40/"), 5) && !strcmp(r.last_key, "k"));
  press(&r, 1, @"s", cmd);  // the page's
  press(&r, 5, @"g", cmd);  // nobody's
  CHECK(UNTIL(strstr(r.keys, "A5/"), 5));
  press(&r, 0, @"a", 0);  // a character: never before the page
  press(&r, 53, @"\e", 0);
  CHECK(UNTIL(strstr(r.keys, "A53/") || strstr(r.keys, "B53/"), 5));
  rest(0.3);
  CHECK(!strstr(r.keys, "B0/") && strstr(r.keys, "B53/") && strstr(r.keys, "B38/") && !strstr(r.keys, "A38/") &&
        strstr(r.keys, "B40/") && strstr(r.keys, "B1/") && !strstr(r.keys, "A1/"));
  CHECK(!menu_did.count);
  NSString *page = [eval(&r, @"keys.join()") description];
  CHECK([page rangeOfString:@"k,s,g,a"].length && ![page containsString:@"j"]);
  // layout-dependent character (e.g. AZERTY where hardware keyCode 13 produces 'z')
  press(&r, 13, @"z", cmd);
  CHECK(!strcmp(r.last_key, "z"));
  // (each told once in each phase)
  char *k40 = strstr(r.keys, "A40/");
  CHECK(k40 && !strstr(k40 + 1, "A40/"));
  // cut, copy, paste, undo and select all with no menu for them
  eval(&r, @"i.value='word';i.focus();0");
  press(&r, 0, @"a", cmd);
  CHECK(UNTIL([eval(&r, @"i.selectionEnd-i.selectionStart") intValue] == 4, 5));
  int clip = pasteboard_lock();  // (mac_tray_panel_test clears it too, at the same time)
  CHECK(clip >= 0);
  if (clip >= 0) {
    [NSPasteboard.generalPasteboard clearContents];
    press(&r, 8, @"c", cmd);
    CHECK(UNTIL([[NSPasteboard.generalPasteboard stringForType:NSPasteboardTypeString] isEqual:@"word"], 5));
    press(&r, 7, @"x", cmd);
    CHECK(UNTIL([eval(&r, @"i.value") isEqual:@""], 5));
    press(&r, 9, @"v", cmd);
    CHECK(UNTIL([eval(&r, @"i.value") isEqual:@"word"], 5));
    pasteboard_unlock(clip);
    press(&r, 6, @"z", cmd);
    CHECK(UNTIL([eval(&r, @"i.value") isEqual:@""], 5));
  }
  // Tab past the last field and before the first
  eval(&r, @"j.focus();0");
  press(&r, 48, @"\t", 0);
  CHECK(UNTIL(r.leaves == 1, 5) && r.leave_way == 1);
  eval(&r, @"i.focus();0");
  press(&r, 48, @"\x19", NSEventModifierFlagShift);
  CHECK(UNTIL(r.leaves == 2, 5) && r.leave_way == -1);
  // the focus told as it goes; hidden: none
  [win makeFirstResponder:root()];
  CHECK(UNTIL(!r.s.focused, 5));
  OK(iv_web_focus(r.view));
  CHECK(UNTIL(r.s.focused, 5));
  OK(iv_web_set_visible(r.view, 0));
  CHECK(UNTIL(!r.s.focused, 5));
  OK(iv_web_focus(r.view));
  OK(iv_web_set_visible(r.view, 1));
  rest(0.3);
  CHECK(!r.s.focused);
  // its menu not shown, its page told all the same
  __block int menus = 0;
  id seen = [NSNotificationCenter.defaultCenter addObserverForName:NSMenuDidBeginTrackingNotification object:nil queue:nil
                                                        usingBlock:^(NSNotification *n) { menus++, [n.object cancelTracking]; }];
  for (int up = 0; up < 2; up++) {
    NSEvent *e = [NSEvent mouseEventWithType:up ? NSEventTypeRightMouseUp : NSEventTypeRightMouseDown
                                    location:[web_of(&r) convertPoint:NSMakePoint(100, 200) toView:nil] modifierFlags:0
                                   timestamp:NSProcessInfo.processInfo.systemUptime windowNumber:win.windowNumber context:nil
                                 eventNumber:0 clickCount:1 pressure:1];
    up ? [web_of(&r) rightMouseUp:e] : [web_of(&r) rightMouseDown:e];
  }
  CHECK(UNTIL([eval(&r, @"menus") intValue] == 1, 5));
  rest(0.5);
  CHECK(!menus);
  [NSNotificationCenter.defaultCenter removeObserver:seen];
  // destroyed in `key` (BEFORE_PAGE and AFTER_PAGE edit shortcut returning 0)
  r.destroy_in = DESTROY_KEY;
  OK(iv_web_focus(r.view));
  CHECK(UNTIL(r.s.focused, 5));
  NSEvent *e = [NSEvent keyEventWithType:NSEventTypeKeyDown location:NSZeroPoint modifierFlags:cmd timestamp:0
                            windowNumber:win.windowNumber context:nil characters:@"c" charactersIgnoringModifiers:@"c"
                               isARepeat:NO keyCode:8];
  [NSApp sendEvent:e];
  CHECK(r.after_destroy);
  rest(0.3);
  NSApp.mainMenu = nil;
  OK(iv_web_store_close(s));
}

static void check_windows(void) {
  iv_web_store s = store_new("windows", 0);
  Rec r = {0};
  // no `popup`: told, none opened; and with neither, a line to the log
  OK(make(&r, root(), s, at("/new"), nil));
  CHECK(LOADED(&r, "/new"));
  CHECK([eval(&r, @"String(window.open('/wanted'))") isEqual:@"null"]);
  CHECK(UNTIL(r.news == 1, 5) && !strcmp(r.new_url, at("/wanted")) && r.navigates == 1);
  destroy(&r);
  Rec q = {0};
  OK(make(&q, root(), s, at("/quiet"), ^(iv_web_options *o) { ((iv_web_callbacks *)o->callbacks)->new_window = NULL; }));
  CHECK(LOADED(&q, "/quiet"));
  all_log[0] = 0;
  eval(&q, @"window.open('/w');0");
  CHECK(UNTIL(strstr(all_log, "a new window not opened"), 5));
  destroy(&q);
  void (^popups)(iv_web_options *) = ^(iv_web_options *o) {
    ((iv_web_callbacks *)o->callbacks)->popup = on_popup;
    o->user_agent = T("Own/2");
  };
  // refused; then a real one: its opener's, its store, its agent, its own `navigate`
  Rec o = {0}, p = {0};
  OK(make(&o, root(), s, at("/opener"), popups));
  CHECK(LOADED(&o, "/opener"));
  CHECK([eval(&o, @"String(window.open('/no'))") isEqual:@"null"] && o.popups == 1 && !o.news);
  o.popup = &p, o.popup_parent = root(), o.custom_place = 1;
  eval(&o, @"document.cookie='shared=1';window.w=window.open('/child','n','left=11,top=22,width=333,height=222');0");
  CHECK(o.popups == 2 && !strcmp(o.popup_url, at("/child")));
  CHECK(o.popup_req.known == (IV_WEB_POPUP_POSITION | IV_WEB_POPUP_SIZE) && o.popup_req.width == 333 && o.popup_req.y == 22);
  CHECK(LOADED(&p, "/child") && p.opened == 1 && !p.opened_error && !strcmp(p.nav, "/child "));
  NSView *pbox = (__bridge NSView *)iv_web_native_view(p.view);
  CHECK(pbox && fabs(pbox.frame.size.width - 321) < 1 && fabs(pbox.frame.size.height - 234) < 1);
  CHECK([eval(&p, @"[opener.location.pathname,document.body.dataset.agent,document.body.dataset.cookie].join()")
      isEqual:@"/opener,Own/2,shared=1"]);
  CHECK([eval(&o, @"w.document.title") isEqual:@"/child"]);
  // it closes itself: asked, not done
  eval(&o, @"w.close();0");
  CHECK(UNTIL(p.closes == 1, 5) && web_of(&p));
  // it lives on without its opener
  destroy(&o);
  OK(iv_web_load(p.view, T(at("/on"))));
  CHECK(LOADED(&p, "/on"));
  destroy(&p);
  // its opener destroyed as it is asked; a parent it cannot have; a blank one, written by its opener
  for (int i = 0; i < 3; i++) {
    Rec a = {0}, b = {0};
    a.popup = &b, a.popup_parent = root();
    a.destroy_opener = i == 0, a.bad_parent = i == 1;
    OK(make(&a, root(), s, at("/a"), popups));
    CHECK(LOADED(&a, "/a"));
    [web_of(&a) evaluateJavaScript:i == 2 ? @"w=window.open('');w.document.title='written';0" : @"window.open('/b');0"
                 completionHandler:nil];
    CHECK(UNTIL(b.opened == 1, 10));
    CHECK(b.opened_error == (i == 2 ? IV_WEB_ERROR_NONE : IV_WEB_ERROR_CREATE));
    if (i == 2) CHECK(UNTIL(!strcmp(b.title, "written"), 5));
    else CHECK(UNTIL(b.s.error == IV_WEB_ERROR_CREATE, 5) && !iv_web_native_view(b.view));
    destroy(&a);
    OK(iv_web_load(b.view, T(at("/c"))));
    if (i == 2) CHECK(LOADED(&b, "/c"));
    destroy(&b);
  }
  // popup with NULL place (rejected with IV_WEB_ERROR_CREATE) and bad abi_version (rejected callbacks never invoked)
  for (int i = 0; i < 2; i++) {
    Rec a = {0}, b = {0};
    a.popup = &b, a.popup_parent = root();
    a.null_place = i == 0, a.bad_abi = i == 1;
    OK(make(&a, root(), s, at("/a"), popups));
    CHECK(LOADED(&a, "/a"));
    [web_of(&a) evaluateJavaScript:@"window.open('/b');0" completionHandler:nil];
    if (i == 0) {
      CHECK(UNTIL(b.opened == 1, 10) && b.opened_error == IV_WEB_ERROR_CREATE && !iv_web_native_view(b.view));
    } else {
      CHECK(UNTIL(a.popups == 1, 10));
      rest(0.3);
      CHECK(b.opened == 0 && b.states == 0 && !iv_web_native_view(b.view));
    }
    destroy(&a), destroy(&b);
  }
  OK(iv_web_store_close(s));
}

// (a tone made in the page, no file and no speaker's sound needed: WebKit says what would be heard)
static void check_sound(void) {
  iv_web_store s = store_new("sound", 0);
  Rec r = {0}, m = {0};
  NSString *tone = @"var c=new AudioContext(),o=c.createOscillator(),g=c.createGain();g.gain.value=0.001;"
                    "o.connect(g);g.connect(c.destination);o.start();c.resume();0";
  OK(make(&r, root(), s, at("/sound"), nil));
  OK(make(&m, root(), s, at("/muted"), ^(iv_web_options *o) { o->muted = 1, o->background_playback = 1; }));
  CHECK(LOADED(&r, "/sound") && LOADED(&m, "/muted"));
  int (^muted)(Rec *) = ^(Rec *v) { return [[web_of(v) valueForKey:@"_mediaMutedState"] intValue] & 1; };
  CHECK(!muted(&r) && muted(&m));
  eval(&r, tone);
  if (UNTIL(r.s.audible, 10)) {
    OK(iv_web_set_visible(r.view, 0));  // (hidden is silent)
    CHECK(UNTIL(!r.s.audible, 10));
    CHECK(muted(&r));
    OK(iv_web_set_background_playback(r.view, 1));
    CHECK(!muted(&r));
  } else {
    printf("  (no sound can be made here: what is heard not checked)\n");
  }
  OK(iv_web_set_visible(m.view, 0));
  OK(iv_web_set_muted(m.view, 0));
  CHECK(!muted(&m));  // (plays on, hidden)
  OK(iv_web_set_background_playback(m.view, 0));
  CHECK(muted(&m));
  OK(iv_web_set_visible(m.view, 1));
  CHECK(!muted(&m));
  destroy(&r), destroy(&m);
  OK(iv_web_store_close(s));
}

static iv_web_result shut_inside;
static void shuts(void *context, iv_web_request q, iv_web_result r) {
  on_done(context, q, r);
  shut_inside = iv_web_shutdown();
}
static void check_shutdown(void) {
  iv_web_store s = store_new("end", 0);
  Got in = {0}, late = {0};
  iv_web_cookie c = cookie("a", "b");
  OK(iv_web_cookies_set(s, &c, 1, shuts, &in, NULL));
  CHECK(UNTIL(in.done, 10) && shut_inside == IV_WEB_INVALID);
  Rec r = {0};
  OK(make(&r, root(), s, at("/end"), nil));
  OK(iv_web_cookies_for_url(s, T(at("/")), on_cookies, &late, NULL));
  turn(0.01);
  int answered = late.done;  // (it may have been by now)
  OK(iv_web_shutdown());
  r.after_destroy = 1;
  CHECK(!root().subviews.count);
  rest(0.5);
  CHECK(late.done == answered && IN(iv_web_load(r.view, T("about:blank"))) == IV_WEB_GONE && !iv_web_native_view(r.view));
  // post-shutdown cookie write must not leak logs into a new session
  init();
  iv_web_store s2 = store_new("end2", 0);
  iv_web_cookie exp = cookie("late", "1");
  exp.expires_unix = 1000;
  OK(iv_web_cookies_set(s2, &exp, 1, on_done, &in, NULL));
  OK(iv_web_shutdown());
  all_log[0] = 0;
  init();
  rest(0.4);
  CHECK(all_log[0] == 0);
}

static const struct { const char *name; void (*run)(void); int part; } checks[] = {
    {"args", check_args, 1},       {"load", check_load, 1},
    {"first", check_first, 2},     {"destroy inside", check_destroy_inside, 2},
    {"place", check_place, 3},     {"cookies", check_cookies, 3},     {"shutdown", check_shutdown, 3},
    {"asks", check_asks, 4},       {"sound", check_sound, 4},
    {"keys", check_keys, 5},       {"processes", check_processes, 5}, {"windows", check_windows, 6},
};

int main(int argc, char **argv) {
  pages_keep_no_shaders(argv);
  answer_for_self(argv);
  @autoreleasepool {
    setvbuf(stdout, NULL, _IOLBF, 0);
    int part = argc > 2 && !strcmp(argv[1], "--part") ? atoi(argv[2]) : 0;
    [TApp sharedApplication];
    [NSApp setActivationPolicy:NSApplicationActivationPolicyAccessory];
    [NSApp finishLaunching];
    server_start();
    win = window_new();
    [win orderBack:nil];
    if (part > 1) init();
    for (size_t i = 0; i < sizeof checks / sizeof *checks; i++) {
      if (part && checks[i].part != part) continue;
      step = checks[i].name;
      NSDate *t = NSDate.date;
      int before = failed;
      all_log[0] = 0;
      serve_anew();
      @autoreleasepool { checks[i].run(); }
      // (its stores and views let go of: nothing of the engine's kept by any of what it did)
      CHECK(ENGINES_ZERO(20));
      printf("%s %.1f s\n", step, -t.timeIntervalSinceNow);
      if (failed > before) printf("what the module said last:\n%s\n", all_log);
    }
    step = "end";
    OK(iv_web_shutdown());
  }
  printf(failed ? "apple_webview_test: %d FAILED\n" : "apple_webview_test: ok\n", failed);
  return failed ? 1 : 0;
}
