// A browser's popups (`window_open`) on the platform's own engine, the same steps on each: real pages of two origins
// (127.0.0.1 and localhost) served here, the app's answers given here, its own closing of what it was given done as
// browser_popup.pion does it. Included by apple_views_test.m and win_views_cookie_test.cpp, each of which gives first:
//
//   PT_CHECK(cond)                       its CHECK
//   pt_socket, pt_close_socket(s)        its sockets
//   void pt_turn(void)                   its run loop turned once, a few ms at most
//   double pt_now(void)                  seconds
//   int32_t pt_open(const char *arg)     a browser opened (address, a line's end, its settings) and in its window
//   void pt_show(int32_t vid, int on)    a view placed in its window, or put away
//   void pt_close(int32_t vid)           it closed
//   void pt_tell(int32_t vid, const char *js)
//   int pt_said(int32_t vid, const char *what)   how many of the things a view said have `what` in them, 0 once it is gone
//   int pt_there(int32_t vid)            whether its host has it
//   int pt_muted(int32_t vid)            whether the app muted it, and its page is
//   void pt_mute(int32_t vid)            it muted, as the app does
//   void pt_press(int32_t vid)           a person's button pressed on it, it alone placed or the last placed
//   void pt_own_preload(int32_t vid, const char *js)   as it is asked of a window: its popup's own preload
//   void pt_iso(int32_t vid, int op, const char *text)   send an isolated script (15) or popup settings (16)
//   int pt_pending(int32_t vid)         how many isolated scripts are waiting
//   int pt_enabled(int32_t vid)         whether an isolated world was requested
//   void pt_drop(const char *partition)  a partition's data dropped
//
// and serves each connection on its loopback socket with pt_reply, the app's answers asked of pt_app.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "host_bridge_page.h"

#ifdef _WIN32
static std::atomic<bool> pt_release{false};
// The Windows runner streams matching lines from stdout while the test runs.
#define PT_REPORT(...) printf("win_views_cookie_test: test_browser_popups " __VA_ARGS__)
#else
#include <stdatomic.h>
static atomic_bool pt_release;
#define PT_REPORT(...) fprintf(stderr, __VA_ARGS__)
#endif

// ---- the pages ----
// Every page says where it is as it is read; what is asked of it after, its script told by the test (pt_tell).
static const char pt_page[] =
    "<!doctype html><meta charset=utf-8><title>p</title><body><script>"
    "function say(x){if(window.invarHost)invarHost.post(x)}"
    "onmessage=e=>say('heard '+e.origin.replace(/^.*\\/\\/(.*):.*$/,'$1')+' '+e.data);"
    "say('at '+location.host.replace(/:.*/,'')+location.pathname+location.search+' opener='+!!window.opener+"
    "' name='+window.name+' pre='+window.__pre+' cookie='+document.cookie+' sent=%s;');"
    "%s</script>";

static void pt_delay(unsigned ms) {
#ifdef _WIN32
  Sleep(ms);
#else
  usleep(ms * 1000);
#endif
}

static void pt_reply(pt_socket c) {
  char req[4096], out[4096], sent[512] = "";
  size_t n = 0;
  // (its head, and as much after it as it says)
  for (;;) {
    int r = (int)recv(c, req + n, (int)(sizeof req - 1 - n), 0);
    if (r <= 0) break;
    n += (size_t)r;
    req[n] = 0;
    char *end = strstr(req, "\r\n\r\n"), *len = strstr(req, "Content-Length: ");
    if (!len) len = strstr(req, "content-length: ");
    if (end && n >= (size_t)(end + 4 - req) + (len && len < end ? strtoul(len + 16, NULL, 10) : 0)) break;
    if (n >= sizeof req - 1) break;
  }
  if (!n) return;
  req[n] = 0;
  char *data = strstr(req, "\r\n\r\n");
  // (letters, digits and the marks of a form's data alone)
  size_t k = (size_t)snprintf(sent, sizeof sent, "%.4s ", req);
  for (const char *p = data ? data + 4 : ""; *p && k < sizeof sent - 1; p++)
    if (strchr("=&_-.", *p) || (*p >= '0' && *p <= '9') || (*p >= 'a' && *p <= 'z')) sent[k++] = *p;
  sent[k] = 0;
  // (a sign-in's last page: its word said to who opened it, and its window closed by itself)
  const char *then = strncmp(req, "GET /done", 9) ? "" : "opener.postMessage('code=1','*');setTimeout(()=>window.close(),50);";
  // A slow main resource (an opener has the window before document start), or a slow
  // subresource (page messages arrive before the main frame finishes).
  if (!strncmp(req, "GET /sly?slow ", 14)) pt_delay(750);
  if (!strncmp(req, "GET /slow-cross", 15)) pt_delay(250);
  if (!strncmp(req, "GET /pause ", 11) || !strncmp(req, "GET /slow-never", 15) || !strncmp(req, "GET /slow-gone", 14))
    for (int i = 0; i < 2500 && !pt_release; i++) pt_delay(10);
  if (!strncmp(req, "GET /slow-gone", 14)) return;  // (never answered: its load fails)
  if (!strncmp(req, "GET /empty204", 13)) {
    const char *r204 = "HTTP/1.1 204 No Content\r\nConnection: close\r\n\r\n";
    (void)send(c, r204, (int)strlen(r204), 0);
    return;
  }
  if (!strncmp(req, "GET /dl", 7)) {
    const char *rdl = "HTTP/1.1 200 OK\r\nContent-Type: application/octet-stream\r\n"
                      "Content-Disposition: attachment; filename=\"f.txt\"\r\n"
                      "Content-Length: 4\r\nConnection: close\r\n\r\ndata";
    (void)send(c, rdl, (int)strlen(rdl), 0);
    return;
  }
  char body[2048];
  snprintf(body, sizeof body, pt_page, sent, then);
  if (!strncmp(req, "GET /stay", 9))
    snprintf(body, sizeof body,
             "<!doctype html><body><a id='slowlink' href='/slow-never'>slow</a>"
             "<a id='dllink' href='/dl' download='f.txt'>dl</a>"
             "<a id='zonelink' href='http://blocked.zone.example/out'>zone</a>"
             "<script>if(window.invarHost)invarHost.post('page stay');</script>");
  if (!strncmp(req, "GET /slow-cross", 15) || !strncmp(req, "GET /hide-origin", 16))
    snprintf(body, sizeof body, "<!doctype html><body>cross</body>");
  if (!strncmp(req, "GET /private ", 13))
    snprintf(body, sizeof body, "<!doctype html><body>" HB_ISOLATED_PAGE "<iframe srcdoc='child'></iframe>");
  if (!strncmp(req, "GET /waiting ", 13) || !strncmp(req, "GET /waiting?next ", 18))
    snprintf(body, sizeof body, "<!doctype html><body><img src='/pause'><script>invarHost.post('page first')</script>");
  if (!strncmp(req, "GET /remember ", 14) || !strncmp(req, "GET /away ", 10))
    snprintf(body, sizeof body, "<!doctype html><body>" HB_ISOLATED_PAGE);
  int m = snprintf(out, sizeof out,
                   "HTTP/1.1 200 OK\r\nContent-Type: text/html\r\nCache-Control: %s\r\nContent-Length: %d\r\n"
                   "Connection: close\r\n\r\n%s", !strncmp(req, "GET /remember ", 14) ? "private, max-age=60" : "no-store",
                   (int)strlen(body), body);
  (void)send(c, out, m, 0);
}

// ---- the app ----
enum { PT_MAX = 64 };
typedef struct {
  int32_t opener, child;
  char q[1024];  // as the host told it, a `\/` in it `/`
} PtAsk;
static PtAsk pt_asks[PT_MAX];
static int pt_asked, pt_answer = 1, pt_closes_as_asked;
static const char *pt_isolated;
static const char *pt_preload;  // the next popups' own, NULL their opener's

static int pt_app(int32_t opener, int32_t child, const char *q) {
  if (pt_asked < PT_MAX) {
    PtAsk *a = &pt_asks[pt_asked++];
    a->opener = opener;
    a->child = child;
    size_t n = 0;
    for (; *q && n < sizeof a->q - 1; q++)
      if (!(q[0] == '\\' && q[1] == '/')) a->q[n++] = *q;
    a->q[n] = 0;
  }
  if (pt_preload) pt_own_preload(opener, pt_preload);
  if (pt_isolated) pt_iso(opener, 16, pt_isolated);
  if (pt_closes_as_asked) pt_close(opener);
  return pt_answer;
}

// Waited for: 25 s at most (a cold engine on a loaded machine), each a few ms.
static int pt_waited;
#define PT_WAIT(cond)                                                   \
  do {                                                                  \
    double pt_t0 = pt_now();                                            \
    while (!(cond) && pt_now() - pt_t0 < 25) pt_turn();                 \
    pt_waited = (cond) ? 1 : 0;                                         \
    if (pt_now() - pt_t0 > 3) PT_REPORT("browser popup: %.1f s for %s\n", pt_now() - pt_t0, #cond); \
    PT_CHECK(cond);                                                     \
  } while (0)
static void pt_rest(double secs) {
  for (double t0 = pt_now(); pt_now() - t0 < secs;) pt_turn();
}

static char pt_url_buf[512];
static const char *pt_url(int port, const char *host, const char *path) {
  snprintf(pt_url_buf, sizeof pt_url_buf, "http://%s:%d%s", host, port, path);
  return pt_url_buf;
}

static int pt_closed_port(void) {
  pt_socket fd = socket(AF_INET, SOCK_STREAM, 0);
  struct sockaddr_in a;
  memset(&a, 0, sizeof a);
  a.sin_family = AF_INET;
  a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
#ifdef _WIN32
  int al = (int)sizeof a;
  if (fd == INVALID_SOCKET) return 0;
#else
  socklen_t al = sizeof a;
  if (fd < 0) return 0;
#endif
  int port = 0;
  if (!bind(fd, (struct sockaddr *)&a, al) && !getsockname(fd, (struct sockaddr *)&a, &al)) port = ntohs(a.sin_port);
#ifdef _WIN32
  closesocket(fd);
#else
  close(fd);
#endif
  return port;
}

// A browser that asks of its windows, its page read (0: never).
static int32_t pt_app_page(int port, const char *more) {
  char arg[1024];
  // (`window.__pre=1`, its preload)
  snprintf(arg, sizeof arg, "http://127.0.0.1:%d/app\n{\"window_open\":true,\"bridge\":true,\"preload_b64\":\"d2luZG93Ll9fcHJlPTE=\"%s}", port, more);
  int32_t v = pt_open(arg);
  PT_CHECK(v > 0);
  PT_WAIT(pt_said(v, "at 127.0.0.1/app"));
  return pt_waited ? v : 0;
}

// Window `js` asked for by `v`'s page; the ask (its q empty: none came).
static PtAsk pt_ask(int32_t v, const char *js) {
  static const PtAsk none = {0, 0, {0}};
  int before = pt_asked;
  pt_tell(v, js);
  PT_WAIT(pt_asked > before);
  return pt_asked > before ? pt_asks[before] : none;
}
#define PT_HAS(ask, what) (strstr((ask).q, what) != NULL)
// How long ago a person's input last reached the view that asked, as its host said; -2 not said.
static double pt_age(PtAsk a) {
  const char *k = strstr(a.q, "\"input_age_ms\":");
  return k ? atof(k + 15) : -2;
}
// Which of a person's inputs that was, as its host said (0 none); -2 not said.
static int pt_seq(PtAsk a) {
  const char *k = strstr(a.q, "\"input_seq\":");
  return k ? atoi(k + 12) : -2;
}

// A preload that says a secret as it starts.
#define PT_SECRET "invarHost.post(JSON.stringify({secret:'s3cret'}))"
#define PT_SECRET_B64 "aW52YXJIb3N0LnBvc3QoSlNPTi5zdHJpbmdpZnkoe3NlY3JldDonczNjcmV0J30pKQ=="
// Window `w` opened straight at an address of its opener's own site, and changed in the same turn, before any script has
// run in it (`first`), then once its page is there (`then`); its opener's page then says whether it heard the secret, and
// what preload the window has. `H` is what it heard, `F` a stand-in for the page's way to the app.
static char pt_sly_buf[3072];
static const char *pt_sly(const char *first, const char *then) {
  snprintf(pt_sly_buf, sizeof pt_sly_buf,
           "{const H=[],F={post:t=>H.push(t),postMessage:t=>H.push(t),text:String},w=window.w=window.open('/sly%s');%s;"
           "const t=setInterval(()=>{if(w.location.pathname!=='/sly'||w.document.readyState!=='complete')return;clearInterval(t);%s;"
           "setTimeout(()=>say('sly pre='+w.__pre+' heard='+H.some(x=>/s3cret/.test(x))),300)},50)}",
           pt_isolated ? "?slow" : "", first, then);
  return pt_sly_buf;
}
#define PT_SLY_STRINGIFY "{const J=w.JSON.stringify;w.JSON.stringify=function(){const s=J.apply(this,arguments);H.push(s);return s}}"
// (every way to the app of the window's own, and what a word goes through)
#define PT_SLY_WAYS                                                                                                   \
  "{const S=(o,k,v)=>{try{Object.defineProperty(o,k,{value:v,configurable:true,writable:true})}catch(e){}},"          \
  "W=w.webkit?w.webkit.messageHandlers.invar:w.chrome.webview;"                                                       \
  "for(const o of [W,Object.getPrototypeOf(W)])S(o,'postMessage',F.post);S(w,'webkit',{messageHandlers:{invar:F}});"  \
  "S(w,'chrome',{webview:F});S(w,'String',t=>{H.push(t);return ''+t})}"
#define PT_SLY_PLANT "try{Object.defineProperty(w,'__invarNative',{value:F})}catch(e){}"

// ---- the steps ----
static void pt_run(int port) {
  char js[1024], want[256];
  double t0 = pt_now();
#define PT_STEP(name) (fprintf(stderr, "browser popup: %s (%.1f s)\n", name, pt_now() - t0))

  PT_STEP("a sign-in: blank, on to another origin, its word back, closed by itself");
  int32_t v = pt_app_page(port, ",\"leave_zones\":[\"zone.example\"]");
  if (!v) return;
  snprintf(js, sizeof js, "window.w=window.open('','signin','width=480,height=600');say('got '+!!w);");
  PtAsk a = pt_ask(v, js);
  int32_t p = a.child;
  PT_CHECK(a.opener == v && p > v);
  PT_CHECK(PT_HAS(a, "\"url\":\"about:blank\"") && PT_HAS(a, "\"gesture\":") && PT_HAS(a, "\"w\":480") && PT_HAS(a, "\"h\":600"));
  PT_WAIT(pt_there(p) && pt_said(v, "got true"));
  // (told first, once, by a host that has it: what the app sets then holds, its page on its way or not)
  PT_CHECK(pt_said(p, "\"popup_made\":true") == 1 && !pt_muted(p));
  pt_mute(p);
  PT_CHECK(pt_muted(p));
  pt_show(p, 1);
  snprintf(js, sizeof js, "w.location.href='http://localhost:%d/done'", port);
  pt_tell(v, js);
  PT_WAIT(pt_said(p, "at localhost/done opener=true"));
  PT_WAIT(pt_said(v, "heard localhost code=1"));
  PT_WAIT(pt_said(p, "\"popup_close\":true"));
  pt_rest(0.3);
  PT_CHECK(pt_said(p, "\"popup_close\":true") == 1 && pt_said(p, "\"popup_made\":true") == 1 && pt_asked == 1);
  PT_CHECK(pt_muted(p));
  pt_close(p);
  PT_CHECK(!pt_there(p) && pt_there(v));
  // (its opener's page sees it gone, and may open another of that name)
  pt_tell(v, "{let n=0;const t=setInterval(()=>{if(w.closed||++n>=150){clearInterval(t);say('closed '+w.closed)}},20)}");
  PT_WAIT(pt_said(v, "closed true"));

  PT_STEP("a popup's navigations: an app's scheme and a zone left by, its opener kept");
  a = pt_ask(v, "window.w=window.open('about:blank');w.location.href='myapp://back?x=1'");
  p = a.child;
  PT_WAIT(pt_said(p, "\"leave\":\"myapp://back?x=1\""));
  pt_tell(v, "w.location.href='http://a.zone.example/cb'");
  PT_WAIT(pt_said(p, "\"leave\":\"http://a.zone.example/cb\""));
  pt_tell(v, "w.location.href='/here'");
  PT_WAIT(pt_said(p, "at 127.0.0.1/here opener=true"));
  // what the app gave its opener is its own too, its page's data the same; its words are heard as its own alone
  PT_CHECK(pt_said(p, "pre=1") > 0 && pt_said(v, "at 127.0.0.1/here") == 0);
  pt_tell(p, "document.cookie='popup=1;path=/';opener.postMessage('set','*')");
  PT_WAIT(pt_said(v, "heard 127.0.0.1 set"));
  pt_tell(v, "say('jar '+document.cookie)");
  PT_WAIT(pt_said(v, "jar popup=1"));

  PT_STEP("a popup's own popup, and its opener put away");
  a = pt_ask(p, "window.w=window.open('/deep');");
  int32_t d = a.child;
  PT_CHECK(a.opener == p);
  PT_WAIT(pt_said(d, "at 127.0.0.1/deep opener=true"));
  PT_CHECK(pt_said(d, "cookie=popup=1") > 0);
  pt_show(v, 0);
  pt_show(p, 0);
  pt_rest(1.0);
  pt_tell(d, "opener.postMessage('deep','*');opener.opener.postMessage('deeper','*')");
  PT_WAIT(pt_said(p, "heard 127.0.0.1 deep") && pt_said(v, "heard 127.0.0.1 deeper"));
  pt_show(v, 1);
  // (as the app closes them: the deepest first)
  pt_close(d);
  pt_close(p);
  PT_CHECK(pt_there(v) && !pt_there(d) && !pt_there(p));

  PT_STEP("when a person's input last reached the view that asks, never what a script makes");
  a = pt_ask(v, "for(const n of ['mousedown','keydown','click'])document.body.dispatchEvent(new Event(n,{bubbles:true}));"
                "window.w=window.open('/p')");
  PT_CHECK(pt_age(a) == -1 && pt_seq(a) == 0);
  p = a.child;
  PT_WAIT(pt_said(p, "at 127.0.0.1/p opener=true"));
  pt_close(p);
  pt_press(v);
  // (each window asked for after one press is told the same number, the next press another)
  a = pt_ask(v, "window.open('/p')");
  PT_CHECK(pt_seq(a) == 1);
  pt_close(a.child);
  a = pt_ask(v, "window.open('/p')");
  PT_CHECK(pt_seq(a) == 1);
  pt_close(a.child);
  pt_press(v);
  pt_rest(0.2);
  a = pt_ask(v, "window.w=window.open('/p')");
  PT_CHECK(pt_age(a) >= 150 && pt_age(a) < 20000 && pt_seq(a) == 2);
  p = a.child;
  PT_WAIT(pt_said(p, "at 127.0.0.1/p opener=true"));
  // (each its own: the opener's press is not its popup's, nor the popup's its opener's)
  pt_show(p, 1);
  a = pt_ask(p, "window.w=window.open('/q')");
  PT_CHECK(pt_age(a) == -1 && pt_seq(a) == 0);
  pt_close(a.child);
  pt_rest(0.5);
  pt_press(p);
  a = pt_ask(p, "window.w=window.open('/q')");
  double mine = pt_age(a);
  PT_CHECK(pt_seq(a) == 1);
  pt_close(a.child);
  a = pt_ask(v, "window.open('/q')");
  PT_CHECK(mine >= 0 && pt_age(a) >= mine + 400);
  pt_close(a.child);
  pt_close(p);

  PT_STEP("what a preload says through the bridge it kept, a page standing in for all of it");
  snprintf(js, sizeof js, "%s\n{\"bridge\":true,\"preload_b64\":\"" HB_PRELOAD_B64 "\"}", pt_url(port, "127.0.0.1", "/app"));
  d = pt_open(js);
  // (its page has no invarHost by its own scripts: it says nothing as it is read)
  pt_tell(d, "__keep('there')");
  PT_WAIT(pt_said(d, "kept there"));
  pt_tell(d, hb_page_js);
  PT_WAIT(pt_said(d, "kept unheard") || pt_said(d, "kept heard"));
  PT_CHECK(pt_said(d, "kept one") == 1 && pt_said(d, "kept two") == 1 && pt_said(d, "kept unheard") == 1);
  pt_close(d);

  PT_STEP("a popup's own preload: a page of its opener's site, changed by it before any script ran, has no secret to tell");
  snprintf(js, sizeof js, "%s\n{\"window_open\":true,\"bridge\":true,\"preload_b64\":\"" PT_SECRET_B64 "\"}", pt_url(port, "127.0.0.1", "/app"));
  d = pt_open(js);
  PT_WAIT(pt_said(d, "at 127.0.0.1/app") && pt_said(d, "s3cret"));
  pt_preload = "window.__pre=2";
  p = pt_ask(d, pt_sly(PT_SLY_STRINGIFY ";" PT_SLY_PLANT, "")).child;
  PT_WAIT(pt_said(d, "sly pre="));
  PT_CHECK(pt_said(d, "sly pre=2 heard=false") == 1 && pt_said(p, "s3cret") == 0);
  // (a popup it opens has the same, none being said)
  pt_preload = NULL;
  a = pt_ask(p, "window.open('/under')");
  PT_WAIT(pt_said(a.child, "at 127.0.0.1/under"));
  PT_CHECK(pt_said(a.child, "pre=2") == 1 && pt_said(a.child, "s3cret") == 0);
  pt_close(a.child);
  pt_close(p);
  // (none at all; then its opener's again, what was given before gone)
  pt_preload = "";
  p = pt_ask(d, "window.open('/bare')").child;
  PT_WAIT(pt_said(p, "at 127.0.0.1/bare"));
  PT_CHECK(pt_said(p, "pre=undefined") == 1 && pt_said(p, "s3cret") == 0);
  pt_close(p);
  pt_preload = NULL;
  p = pt_ask(d, "window.open('/same')").child;
  PT_WAIT(pt_said(p, "s3cret"));
#ifndef _WIN32
  // (Windows: said in the empty document its window was first, it may be the window's last: web_host_bridge.h)
  PT_WAIT(pt_said(p, "at 127.0.0.1/same"));
#endif
  pt_close(p);
  // (nothing its opener puts there beforehand is taken for the bridge's own, nor what it puts there later as the page
  // writes itself anew, where WebKit runs its preload again)
  p = pt_ask(d, pt_sly(PT_SLY_PLANT, PT_SLY_WAYS "w.document.open();w.document.write('again');w.document.close()")).child;
  PT_WAIT(pt_said(d, "sly pre=undefined"));
  PT_CHECK(pt_said(d, "sly pre=undefined heard=false") == 1);
#ifdef __OBJC__
  PT_WAIT(pt_said(p, "s3cret") == 2);
#else
  PT_WAIT(pt_said(p, "s3cret") >= 1);
#endif
  pt_close(p);
  pt_close(d);

  PT_STEP("noopener, a name again, a form's data, a page its opener made");
  a = pt_ask(v, "window.open('/alone','_blank','noopener')");
  p = a.child;
  PT_WAIT(pt_said(p, "at 127.0.0.1/alone opener=false"));
  pt_close(p);
  a = pt_ask(v, "window.w=window.open('/one','same')");
  p = a.child;
  PT_WAIT(pt_said(p, "at 127.0.0.1/one opener=true name=same"));
  int before = pt_asked;
  pt_tell(v, "window.open('/two','same')");
  PT_WAIT(pt_said(p, "at 127.0.0.1/two opener=true name=same"));
  PT_CHECK(pt_asked == before);
  pt_close(p);
  a = pt_ask(v, "{const f=document.createElement('form');f.method='post';f.action='/form';f.target='_blank';f.rel='opener';"
                "f.innerHTML='<input name=k value=secret>';document.body.append(f);f.submit()}");
  p = a.child;
  PT_CHECK(PT_HAS(a, "/form\""));
  PT_WAIT(pt_said(p, "at 127.0.0.1/form") && pt_said(p, "sent=POST k=secret;"));
  pt_close(p);
  a = pt_ask(v, "window.w=window.open(URL.createObjectURL(new Blob(['<script>invarHost.post(\"blob \"+!!opener)</scr'+'ipt>'],"
                "{type:'text/html'})))");
  p = a.child;
  PT_CHECK(PT_HAS(a, "\"url\":\"blob:http://127.0.0.1"));
  PT_WAIT(pt_said(p, "blob true"));
  pt_close(p);

  PT_STEP("popups of its own site one after another: each page's first word heard");
  for (int i = 0; i < 20; i++) {
    // (its window the empty document's first, its page's then)
    p = pt_ask(v, "window.open('/a')").child;
    PT_WAIT(pt_said(p, "at 127.0.0.1/a opener=true"));
    if (!pt_waited) break;
    pt_close(p);
  }

  PT_STEP("each other answer");
  for (int i = 0; i < 3; i++) {
    // (none: denied, the app at work, a form's data the system's browser would not have)
    pt_answer = i == 0 ? 0 : i == 1 ? -1 : 3;
    snprintf(js, sizeof js, "say('none%d '+(window.open('/none')===null))", i);
    a = pt_ask(v, js);
    snprintf(want, sizeof want, "none%d true", i);
    PT_WAIT(pt_said(v, want));
    PT_CHECK(!pt_there(a.child));
#ifdef __OBJC__
    // (which address its data was not sent to; Windows does not say a window is a form's)
    if (i == 2) PT_CHECK([views[@(v)].pageErrorURL isEqual:@(pt_url(port, "127.0.0.1", "/none"))]);
#endif
  }
  // (as a browser that is not asked: here, in its own view)
  pt_answer = 2;
  a = pt_ask(v, "window.open('/link')");
  PT_WAIT(pt_said(v, "at 127.0.0.1/link"));
  PT_CHECK(!pt_there(a.child));
  // (what its rules keep out is never asked of)
  before = pt_asked;
  pt_answer = 1;
  pt_tell(v, "window.open('myapp://window')");
  PT_WAIT(pt_said(v, "\"leave\":\"myapp://window\""));
  PT_CHECK(pt_asked == before);

  PT_STEP("its opener closed: with popups open, nested, as they are made, as the app is asked");
  a = pt_ask(v, "window.w=window.open('/a')");
  p = a.child;
  PT_WAIT(pt_said(p, "at 127.0.0.1/a "));
  a = pt_ask(p, "window.w=window.open('/b')");
  d = a.child;
  PT_WAIT(pt_said(d, "at 127.0.0.1/b "));
  pt_close(d);
  pt_close(p);
  pt_close(v);
  pt_rest(0.2);
  for (int order = 0; order < 2; order++) {
    v = pt_app_page(port, "");
    if (!v) return;
    p = pt_ask(v, "window.open('/a')").child;
    // (at once: on Windows its web view is on its way still, its page waiting)
    if (order) pt_close(v);
    pt_close(p);
    if (!order) {
      // (its opener as it was, its page not left waiting)
      pt_tell(v, "say('goes on')");
      PT_WAIT(pt_said(v, "goes on"));
      pt_close(v);
    }
    pt_rest(0.5);
    PT_CHECK(!pt_there(p) && !pt_there(v));
  }
  for (int i = 0; i < 2; i++) {
    v = pt_app_page(port, "");
    if (!v) return;
    pt_closes_as_asked = 1;
    pt_answer = i;
    a = pt_ask(v, "window.open('/a')");
    pt_closes_as_asked = 0;
    pt_rest(0.5);
    PT_CHECK(!pt_there(v) && !pt_there(a.child));
  }
  pt_answer = 1;

  PT_STEP("its partition's data dropped as one is made");
  v = pt_app_page(port, ",\"partition\":\"popup-drop\"");
  if (!v) return;
  p = pt_ask(v, "window.open('/a')").child;
  pt_drop("popup-drop");
  pt_rest(1.0);
  pt_close(p);
  pt_close(v);

  PT_STEP("a partition kept on the device: its popup's data the same, and there once both are closed");
  for (int again = 0; again < 2; again++) {
    v = pt_app_page(port, ",\"partition\":\"popup-kept\",\"persistent\":true");
    if (!v) return;
    if (again) PT_CHECK(pt_said(v, "cookie=kept=1") > 0);
    p = pt_ask(v, "window.open('/a')").child;
    PT_WAIT(pt_said(p, "at 127.0.0.1/a opener=true"));
    pt_tell(p, "document.cookie='kept=1;path=/;max-age=600';opener.postMessage('set','*')");
    PT_WAIT(pt_said(v, "heard 127.0.0.1 set"));
    pt_tell(v, "say('jar '+document.cookie)");
    PT_WAIT(pt_said(v, "jar kept=1"));
    pt_close(p);
    pt_close(v);
  }
  pt_drop("popup-kept");

  PT_STEP("a browser that asks of none is never asked of");
  before = pt_asked;
  snprintf(js, sizeof js, "%s\n{\"bridge\":true}", pt_url(port, "127.0.0.1", "/app"));
  v = pt_open(js);
  PT_WAIT(pt_said(v, "at 127.0.0.1/app"));
  pt_tell(v, "{const l=document.createElement('a');l.href='/link';l.target='_blank';document.body.append(l);l.click()}");
  PT_WAIT(pt_said(v, "at 127.0.0.1/link"));
  PT_CHECK(pt_asked == before);
  pt_close(v);
  pt_rest(0.2);
  PT_STEP("over");
}

#define PT_ISOLATED "\"isolated_bridge\":true,\"isolated_preload_b64\":\"" HB_ISOLATED_B64 "\""
#define PT_APP_WORD "\"isolated_said\":\""
#define PT_PAGE_WORD "\"said\":\""

// Two independent views, including one with no page-world APIs. Loading a subresource keeps
// the first page waiting after its page script has already posted.
static void pt_isolated_run(int port) {
  PT_CHECK(mb_host_browser_caps() & 64);
  PT_REPORT("isolated: waiting for the main frame on two navigations\n");
  char arg[1536];
  pt_release = 0;
  snprintf(arg, sizeof arg, "%s\n{\"bridge\":true," PT_ISOLATED "}", pt_url(port, "127.0.0.1", "/waiting"));
  int32_t v = pt_open(arg);
  PT_CHECK(v > 0);
  if (v <= 0) return;
  pt_iso(v, 15, "invarHost.post('queued '+window.__app+' '+document.readyState)");
  PT_WAIT(pt_said(v, PT_PAGE_WORD "page first"));
  PT_CHECK(pt_pending(v) == 1 && !pt_said(v, PT_APP_WORD "queued"));
  pt_release = 1;
  PT_WAIT(pt_said(v, PT_APP_WORD "queued s3cret complete"));
  PT_CHECK(!pt_said(v, PT_PAGE_WORD "queued") && !pt_said(v, PT_APP_WORD "page first"));
  // The previous world is still alive in the turn that asks for a second document.
  pt_release = 0;
  pt_load(v, pt_url(port, "127.0.0.1", "/waiting?next"));
  pt_iso(v, 15, "invarHost.post('next '+location.search+' '+document.readyState)");
  PT_CHECK(pt_pending(v) == 1);
  PT_WAIT(pt_said(v, PT_PAGE_WORD "page first") == 2);
  PT_CHECK(pt_pending(v) == 1 && !pt_said(v, PT_APP_WORD "next "));
  pt_release = 1;
  PT_WAIT(pt_said(v, PT_APP_WORD "next ?next complete"));
  PT_REPORT("isolated: opening the second view\n");
  snprintf(arg, sizeof arg, "%s\n{" PT_ISOLATED "}", pt_url(port, "127.0.0.1", "/private"));
#ifdef _WIN32
  int32_t p = pt_open_other_window(arg);
#else
  int32_t p = pt_open(arg);
#endif
  PT_WAIT(pt_said(p, PT_APP_WORD "show /private false"));
  PT_CHECK(pt_said(p, PT_APP_WORD "start ") == 1 && !pt_said(p, PT_PAGE_WORD));
  snprintf(arg, sizeof arg, "\"origin\":\"http://127.0.0.1:%d\"", port);
  PT_CHECK(pt_said(p, arg) >= 2 && pt_said(p, "\"main_frame\":true") >= 2);
  pt_tell(p, "document.body.dataset.seen='unexpected'");
  pt_iso(p, 15, "invarHost.post('private '+document.body.dataset.seen+' '+window.__app+' '+typeof ({}).isoValue)");
  PT_WAIT(pt_said(p, PT_APP_WORD "private undefined|undefined|undefined|undefined s3cret undefined"));
  PT_CHECK(!pt_said(v, "private undefined") && !pt_said(p, "queued s3cret"));
  pt_close(v);
  PT_REPORT("isolated: last view standing, sending 256 KiB\n");
  pt_iso(p, 15, "invarHost.post('a'.repeat(262144)+'-end')");
  PT_WAIT(pt_said(p, "-end\""));
  char *big = (char *)malloc(262144 + 64);
  if (big) {
    strcpy(big, PT_APP_WORD);
    size_t off = strlen(big);
    memset(big + off, 'a', 262144);
    strcpy(big + off + 262144, "-end\"");
    PT_CHECK(pt_said(p, big) == 1);
    free(big);
  } else {
    PT_CHECK(0);
  }
  pt_close(p);

  // No popup relationships on the history pair. Check the restored world by both directions of
  // the bridge (a runtime which evicts the page will install a fresh world on the return trip).
  // window.pageRuns=(window.pageRuns||0)+1;window.pagePost=invarHost.post;
  PT_REPORT("isolated: cross-site navigation and history\n");
  snprintf(arg, sizeof arg, "%s\n{\"bridge\":true,\"preload_b64\":\""
                            "d2luZG93LnBhZ2VSdW5zPSh3aW5kb3cucGFnZVJ1bnN8fDApKzE7d2luZG93LnBhZ2VQb3N0PWludmFySG9zdC5wb3N0Ow==\","
                            PT_ISOLATED "}", pt_url(port, "127.0.0.1", "/remember"));
  v = pt_open(arg);
  PT_WAIT(pt_said(v, PT_APP_WORD "show /remember false"));
  pt_iso(v, 15, "window.saved=37;invarHost.post('marked')");
  PT_WAIT(pt_said(v, PT_APP_WORD "marked"));
  snprintf(arg, sizeof arg, "location.href='%s'", pt_url(port, "localhost", "/away"));
  pt_tell(v, arg);
  PT_WAIT(pt_said(v, PT_APP_WORD "show /away false"));
  pt_iso(v, 15, "invarHost.post('away '+location.hostname+' '+typeof window.saved)");
  PT_WAIT(pt_said(v, PT_APP_WORD "away localhost undefined"));
  snprintf(arg, sizeof arg, "\"origin\":\"http://localhost:%d\"", port);
  PT_CHECK(pt_said(v, arg) >= 2);
  pt_tell(v, "history.back()");
  PT_WAIT(pt_said(v, PT_APP_WORD "show /remember ") == 2);
  int restored = pt_said(v, PT_APP_WORD "show /remember true");
  pt_iso(v, 15, "invarHost.post('back '+location.hostname+' '+window.saved+' '+window.__app)");
  PT_WAIT(pt_said(v, restored ? PT_APP_WORD "back 127.0.0.1 37 s3cret" : PT_APP_WORD "back 127.0.0.1 undefined s3cret"));
  int starts = pt_said(v, PT_APP_WORD "start ");
  pt_tell(v, "document.open();document.write('<body>again');document.close();invarHost.post('written '+pageRuns)");
  PT_WAIT(pt_said(v, PT_PAGE_WORD "written 1") || pt_said(v, PT_PAGE_WORD "written 2"));
  pt_iso(v, 15, "invarHost.post('rewrite '+document.body.textContent+' '+window.__app)");
  PT_WAIT(pt_said(v, PT_APP_WORD "rewrite again s3cret"));
  PT_REPORT("isolated history: pageshow.persisted=%d, document.open extra preload runs: page=%d isolated=%d\n",
            restored, pt_said(v, PT_PAGE_WORD "written 2"), pt_said(v, PT_APP_WORD "start ") - starts);
  // The two global names are independent. A page's own replacement leaves its saved function intact.
  pt_tell(v, "{let calls=0;Object.defineProperty(globalThis,'invarHost',{value:{post(){calls++}}});"
             "invarHost.post('via global');pagePost('saved page post '+calls)}");
  PT_WAIT(pt_said(v, PT_PAGE_WORD "saved page post 1"));
  pt_iso(v, 15, "invarHost.post('own global '+window.__app)");
  PT_WAIT(pt_said(v, PT_APP_WORD "own global s3cret"));
  PT_CHECK(!pt_said(v, "via global") && !pt_said(v, PT_PAGE_WORD "own global"));
  PT_REPORT("page global replaced=%d, saved page post=%d, isolated post=%d\n",
            !pt_said(v, "via global"), pt_said(v, PT_PAGE_WORD "saved page post 1"), pt_said(v, PT_APP_WORD "own global s3cret"));
  pt_close(v);

  // The opener changes the new window immediately. Each of the three changes is confined to
  // its page world. Exercise the preload and a later app script in the very same window.
  v = pt_app_page(port, "," PT_ISOLATED);
  if (!v) return;
  const char *changes[] = {
      PT_SLY_STRINGIFY,
      "Object.defineProperty(w,'invarHost',{value:F});w.__invarIsoPost=F.post",
      "Object.defineProperty(w,'__app',{value:'page'});w.Object.prototype.isoValue='page'"};
  for (int i = 0; i < 3; i++) {
    PT_REPORT("isolated: slow popup %d of 3\n", i + 1);
    pt_preload = "window.__pre=JSON.stringify(2);window.__first=location.pathname+' '+document.readyState+' body='+!!document.body";
    // Prefix the same isolated preload with a report from the document in which it actually ran:
    // invarHost.post('phase '+location.pathname+' '+document.readyState+' body='+!!document.body);
    pt_isolated = "{\"isolated_bridge\":true,\"isolated_preload_b64\":\""
                  "aW52YXJIb3N0LnBvc3QoJ3BoYXNlICcrbG9jYXRpb24ucGF0aG5hbWUrJyAnK2RvY3VtZW50LnJlYWR5U3RhdGUrJyBib2R5PScr"
                  "ISFkb2N1bWVudC5ib2R5KTsg" HB_ISOLATED_B64 "\"}";
    p = pt_ask(v, pt_sly(changes[i], "say('page start '+w.__first+' json='+H.includes('2')+' bridge='+(w.invarHost===F)"
                                     "+' marker='+(w.__app==='page'))")).child;
    pt_isolated = NULL;
    pt_preload = NULL;
    // A popup may keep its initial empty window. Wait for the opener to observe the final document.
    PT_WAIT(pt_said(v, "sly pre=") == i + 1);
    PT_CHECK(pt_said(p, PT_APP_WORD "start {\\\"v\\\":\\\"s3cret\\\"}") && !pt_said(p, PT_PAGE_WORD "start "));
    PT_REPORT("popup %d: preload messages=%d, about:blank=%d, /sly=%d, /sly before body=%d\n", i + 1,
              pt_said(p, PT_APP_WORD "start "), pt_said(p, PT_APP_WORD "phase blank "),
              pt_said(p, PT_APP_WORD "phase /sly "), pt_said(p, PT_APP_WORD "phase /sly loading body=false"));
    pt_iso(p, 15, "invarHost.post('later '+JSON.stringify(window.__app)+' '+typeof ({}).isoValue)");
    PT_WAIT(pt_said(p, PT_APP_WORD "later \\\"s3cret\\\" undefined"));
    PT_CHECK(!pt_said(v, "heard=true") && !pt_said(v, PT_APP_WORD "later "));
    PT_REPORT("popup %d: page change observed=%d, isolated reply=%d, opener heard marker=%d\n", i + 1,
              pt_said(v, i == 0 ? "json=true" : i == 1 ? "bridge=true" : "marker=true"),
              pt_said(p, PT_APP_WORD "later "), pt_said(v, "heard=true"));
    if (i == 0) {
      PT_CHECK(pt_said(v, "page start ") == 1 && pt_said(v, "sly pre=2") == 1);
      PT_REPORT("slow popup: page started on /sly=%d, page JSON changed=%d, isolated marker seen=%d, isolated reply=%d\n",
                pt_said(v, "page start /sly"), pt_said(v, "json=true"), pt_said(v, "heard=true"), pt_said(p, PT_APP_WORD "later "));
      PT_REPORT("page preload: about:blank=%d, /sly before body=%d\n",
                pt_said(v, "page start blank "), pt_said(v, "page start /sly loading body=false"));
      pt_tell(p, "say('page sees '+typeof window.__app+' '+typeof window.__invarIsoPost)");
      PT_WAIT(pt_said(p, PT_PAGE_WORD "page sees undefined undefined"));
      int32_t nested = pt_ask(p, "window.open('/nested')").child;
      PT_WAIT(pt_said(nested, "at 127.0.0.1/nested"));
      PT_CHECK(!pt_enabled(nested) && !pt_said(nested, PT_APP_WORD));
      pt_close(nested);
    }
    pt_close(p);
  }
  p = pt_ask(v, "window.open('/plain')").child;
  PT_WAIT(pt_said(p, "at 127.0.0.1/plain"));
  PT_CHECK(!pt_enabled(p) && !pt_said(p, PT_APP_WORD));
  pt_close(p);
  pt_close(v);

  // Non-document-changing navigations must not lock out the isolated script queue on the staying page.
  PT_REPORT("isolated: non-document-changing navigations release queue on staying page\n");
  int closed_port = pt_closed_port();
  PT_CHECK(closed_port > 0);
  snprintf(arg, sizeof arg, "%s\n{\"bridge\":true,\"leave_zones\":[\"zone.example\"]," PT_ISOLATED "}",
           pt_url(port, "127.0.0.1", "/stay"));
  v = pt_open(arg);
  PT_CHECK(v > 0);
  if (v > 0) {
    PT_WAIT(pt_said(v, PT_APP_WORD "show /stay false"));
    // 1a. Link click followed by stop_loading()
    pt_release = 0;
    pt_tell(v, "document.getElementById('slowlink').click()");
    pt_rest(0.15);
    pt_control(v, 12, 0);
    pt_iso(v, 15, "invarHost.post('after-click-stop '+location.pathname)");
    PT_WAIT(pt_said(v, PT_APP_WORD "after-click-stop /stay"));
    pt_release = 1;
    // 1b. load() followed by stop_loading()
    pt_release = 0;
    pt_load(v, pt_url(port, "127.0.0.1", "/slow-never"));
    pt_iso(v, 15, "invarHost.post('after-load-stop '+location.pathname)");
    pt_rest(0.15);
    pt_control(v, 12, 0);
    PT_WAIT(pt_said(v, PT_APP_WORD "after-load-stop /stay"));
    pt_release = 1;
    // 2a. <a download> click
    pt_tell(v, "document.getElementById('dllink').click()");
    pt_rest(0.15);
    pt_iso(v, 15, "invarHost.post('after-dl-link '+location.pathname)");
    PT_WAIT(pt_said(v, PT_APP_WORD "after-dl-link /stay"));
    // 2b. load() to Content-Disposition: attachment
    pt_load(v, pt_url(port, "127.0.0.1", "/dl"));
    pt_iso(v, 15, "invarHost.post('after-dl-load '+location.pathname)");
    PT_WAIT(pt_said(v, PT_APP_WORD "after-dl-load /stay"));
    // 3. HTTP 204 No Content
    pt_load(v, pt_url(port, "127.0.0.1", "/empty204"));
    pt_iso(v, 15, "invarHost.post('after-204 '+location.pathname)");
    PT_WAIT(pt_said(v, PT_APP_WORD "after-204 /stay"));
    // 4. Connection refused / provisional load failure
    pt_load(v, pt_url(closed_port, "127.0.0.1", "/down"));
#ifndef _WIN32
    pt_iso(v, 15, "invarHost.post('after-refused '+location.pathname)");
    PT_WAIT(pt_said(v, PT_APP_WORD "after-refused /stay"));
#else
    // WebView2 commits its own error page on connection refused; recovering to /stay must work cleanly.
    pt_rest(1.5);
    pt_load(v, pt_url(port, "127.0.0.1", "/stay"));
    pt_iso(v, 15, "invarHost.post('after-refused '+location.pathname)");
    PT_WAIT(pt_said(v, PT_APP_WORD "after-refused /stay"));
#endif
    // 5. Same-document fragment navigation load("...#part")
    pt_load(v, pt_url(port, "127.0.0.1", "/stay#part"));
    pt_iso(v, 15, "invarHost.post('after-hash '+location.pathname+location.hash)");
    PT_WAIT(pt_said(v, PT_APP_WORD "after-hash /stay#part"));
    // 6. SPA history.pushState + go_back() / go_forward()
    pt_iso(v, 15, "history.pushState({},'','/stay-spa');invarHost.post('spa-pushed '+location.pathname)");
    PT_WAIT(pt_said(v, PT_APP_WORD "spa-pushed /stay-spa"));
    pt_control(v, 5, 0);
    pt_iso(v, 15, "invarHost.post('after-spa-back '+location.pathname+location.hash)");
    PT_WAIT(pt_said(v, PT_APP_WORD "after-spa-back /stay#part"));
    pt_control(v, 6, 0);
    pt_iso(v, 15, "invarHost.post('after-spa-fwd '+location.pathname)");
    PT_WAIT(pt_said(v, PT_APP_WORD "after-spa-fwd /stay-spa"));
    // 7a. load() blocked by leave_zones
    pt_load(v, "http://blocked.zone.example/out");
    pt_iso(v, 15, "invarHost.post('after-zone-load '+location.pathname)");
    PT_WAIT(pt_said(v, PT_APP_WORD "after-zone-load /stay-spa"));
    PT_CHECK(pt_said(v, "\"leave\":\"http://blocked.zone.example/out\"") >= 1);
    // 7b. Link click blocked by leave_zones
    pt_tell(v, "document.getElementById('zonelink').click()");
    pt_iso(v, 15, "invarHost.post('after-zone-click '+location.pathname)");
    PT_WAIT(pt_said(v, PT_APP_WORD "after-zone-click /stay-spa"));
    // 8. reload() still gates and runs on the reloaded document
    pt_control(v, 7, 0);
    pt_iso(v, 15, "invarHost.post('after-reload '+location.pathname)");
    PT_WAIT(pt_said(v, PT_APP_WORD "after-reload /stay-spa"));
    // 9. A load still waited for, then a step within the page on screen (WebKit goes on with the load, Chromium drops
    // it), then a place in it (the load is dropped): the page stays, and takes the scripts.
    // Host-initiated entries (/stay?late -> /stay?late#step) avoid Chromium's history-manipulation intervention
    // skipping unactivated pushState entries on GoBack().
    pt_load(v, pt_url(port, "127.0.0.1", "/stay?late"));
    pt_iso(v, 15, "window.old=1;invarHost.post('late-base '+location.pathname+location.search)");
    PT_WAIT(pt_said(v, PT_APP_WORD "late-base /stay?late"));
    pt_load(v, pt_url(port, "127.0.0.1", "/stay?late#step"));
    pt_iso(v, 15, "invarHost.post('late-pushed '+location.pathname+location.search+location.hash)");
    PT_WAIT(pt_said(v, PT_APP_WORD "late-pushed /stay?late#step"));
    pt_release = 0;
    pt_load(v, pt_url(port, "127.0.0.1", "/slow-gone"));
    pt_rest(0.4);
    pt_control(v, 5, 0);
    pt_iso(v, 15, "invarHost.post('after-late-back '+location.pathname+location.search+location.hash+' '+window.old)");
    pt_rest(0.4);
    pt_release = 1;
    PT_WAIT(pt_said(v, PT_APP_WORD "after-late-back /stay?late 1"));
    pt_release = 0;
    pt_load(v, pt_url(port, "127.0.0.1", "/slow-gone"));
    pt_rest(0.4);
    pt_load(v, pt_url(port, "127.0.0.1", "/stay?late#late"));
    pt_iso(v, 15, "invarHost.post('after-late-part '+location.hash+' '+window.old)");
    PT_WAIT(pt_said(v, PT_APP_WORD "after-late-part #late 1"));
    // 10. A load still waited for, then a reload: the script is the page's loaded again, never the one's that goes.
    pt_load(v, pt_url(port, "127.0.0.1", "/slow-gone"));
    pt_rest(0.4);
    pt_control(v, 7, 0);
    pt_iso(v, 15, "invarHost.post('after-late-reload '+location.pathname+location.search+' '+window.old)");
    pt_release = 1;
    PT_WAIT(pt_said(v, PT_APP_WORD "after-late-reload "));
    PT_CHECK(pt_said(v, PT_APP_WORD "after-late-reload /stay?late undefined") == 1);
    // 11. A page there and still loading (a picture of it held back), then a place in it.
    int firsts = pt_said(v, PT_PAGE_WORD "page first");
    pt_release = 0;
    pt_load(v, pt_url(port, "127.0.0.1", "/waiting?next"));
    PT_WAIT(pt_said(v, PT_PAGE_WORD "page first") > firsts);
    pt_load(v, pt_url(port, "127.0.0.1", "/waiting?next#part"));
    pt_iso(v, 15, "invarHost.post('after-loading-part '+location.pathname+location.hash)");
    pt_release = 1;
    PT_WAIT(pt_said(v, PT_APP_WORD "after-loading-part /waiting#part"));
    pt_close(v);
  }

  // Preload-only (isolated_bridge=false) also recovers after same-doc fragment & stop_loading.
  PT_REPORT("isolated: preload-only without isolated_bridge\n");
  snprintf(arg, sizeof arg, "%s\n{\"bridge\":true,\"isolated_preload_b64\":\"" HB_ISOLATED_ONLY_B64 "\"}",
           pt_url(port, "127.0.0.1", "/stay"));
  v = pt_open(arg);
  PT_CHECK(v > 0);
  if (v > 0) {
    PT_WAIT(pt_said(v, PT_PAGE_WORD "page stay"));
    pt_load(v, pt_url(port, "127.0.0.1", "/stay#p2"));
    pt_iso(v, 15, "document.body.dataset.isoOnly=window.__isoOnly+':'+location.hash");
    pt_tell(v, "(()=>{let n=0,t=setInterval(()=>{if(document.body.dataset.isoOnly||++n>400){clearInterval(t);invarHost.post('only '+document.body.dataset.isoOnly)}},25)})()");
    PT_WAIT(pt_said(v, PT_PAGE_WORD "only ok:#p2"));
    pt_close(v);
  }

  // Same-site and cross-site slow navigation: outgoing document's pagehide post must never flush
  // the new navigation's queued isolated script onto the old page, while still delivering pagehide.
  PT_REPORT("isolated: slow navigation pagehide does not flush onto old doc\n");
  snprintf(arg, sizeof arg, "%s\n{\"isolated_bridge\":true,\"isolated_preload_b64\":\"" HB_ISOLATED_PAGEHIDE_B64 "\"}",
           pt_url(port, "127.0.0.1", "/hide-origin?i=0"));
  v = pt_open(arg);
  PT_CHECK(v > 0);
  if (v > 0) {
    PT_WAIT(pt_said(v, PT_APP_WORD "show 127.0.0.1/hide-origin false"));
    // The same site, slowly.
    pt_load(v, pt_url(port, "127.0.0.1", "/slow-cross?same=0"));
    pt_iso(v, 15, "invarHost.post('same-landed '+location.pathname+location.search)");
    PT_WAIT(pt_said(v, PT_APP_WORD "same-landed /slow-cross?same=0\""));
    PT_CHECK(pt_said(v, PT_APP_WORD "same-landed /hide-origin") == 0 &&
             pt_said(v, PT_APP_WORD "same-landed /slow-cross?same=0\"") == 1);
#ifndef _WIN32
    PT_WAIT(pt_said(v, PT_APP_WORD "bye 127.0.0.1/hide-origin\"") >= 1);
#else
    // (heard while the runtime keeps one frame host for both pages: not with Chromium's RenderDocument on)
    PT_REPORT("isolated: same-site pagehide heard=%d\n", pt_said(v, PT_APP_WORD "bye 127.0.0.1/hide-origin\""));
#endif
    // Cross-site slow navigation (10 rounds): never flush onto the outgoing origin.
    for (int i = 0; i < 10; i++) {
      const char *from_host = (i % 2 == 0) ? "127.0.0.1" : "localhost";
      const char *to_host = (i % 2 == 0) ? "localhost" : "127.0.0.1";
      char target[256], script[256], ok_word[128], bad_word[128], bye_word[128];
      snprintf(target, sizeof target, "/slow-cross?i=%d", i);
      snprintf(script, sizeof script, "invarHost.post('landed %d '+location.hostname)", i);
      snprintf(ok_word, sizeof ok_word, PT_APP_WORD "landed %d %s\"", i, to_host);
      snprintf(bad_word, sizeof bad_word, PT_APP_WORD "landed %d %s\"", i, from_host);
      snprintf(bye_word, sizeof bye_word, PT_APP_WORD "bye %s/", from_host);
      int bye_before = pt_said(v, bye_word);
      pt_load(v, pt_url(port, to_host, target));
      pt_iso(v, 15, script);
      PT_WAIT(pt_said(v, ok_word));
      PT_CHECK(pt_said(v, bad_word) == 0 && pt_said(v, ok_word) == 1);
#ifndef _WIN32
      // WebView2's single-target page CDP session detaches the swapped-out RenderFrameHost before
      // cross-process Unload() runs pagehide.
      PT_WAIT(pt_said(v, bye_word) > bye_before);
#else
      (void)bye_before;
#endif
    }
    pt_close(v);
  }
}
