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
//   void pt_drop(const char *partition)  a partition's data dropped
//
// and serves each connection on its loopback socket with pt_reply, the app's answers asked of pt_app.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "host_bridge_page.h"

// ---- the pages ----
// Every page says where it is as it is read; what is asked of it after, its script told by the test (pt_tell).
static const char pt_page[] =
    "<!doctype html><meta charset=utf-8><title>p</title><body><script>"
    "function say(x){if(window.invarHost)invarHost.post(x)}"
    "onmessage=e=>say('heard '+e.origin.replace(/^.*\\/\\/(.*):.*$/,'$1')+' '+e.data);"
    "say('at '+location.host.replace(/:.*/,'')+location.pathname+location.search+' opener='+!!window.opener+"
    "' name='+window.name+' pre='+window.__pre+' cookie='+document.cookie+' sent=%s;');"
    "%s</script>";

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
  char body[2048];
  snprintf(body, sizeof body, pt_page, sent, then);
  int m = snprintf(out, sizeof out,
                   "HTTP/1.1 200 OK\r\nContent-Type: text/html\r\nCache-Control: no-store\r\nContent-Length: %d\r\n"
                   "Connection: close\r\n\r\n%s", (int)strlen(body), body);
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
    if (pt_now() - pt_t0 > 3) fprintf(stderr, "browser popup: %.1f s for %s\n", pt_now() - pt_t0, #cond); \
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
  static const PtAsk none;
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
           "{const H=[],F={post:t=>H.push(t),postMessage:t=>H.push(t),text:String},w=window.w=window.open('/sly');%s;"
           "const t=setInterval(()=>{if(w.location.pathname!=='/sly'||w.document.readyState!=='complete')return;clearInterval(t);%s;"
           "setTimeout(()=>say('sly pre='+w.__pre+' heard='+H.some(x=>/s3cret/.test(x))),300)},50)}",
           first, then);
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
  snprintf(js, sizeof js, "window.w=window.open('','signin','width=480,height=600');say('got '+!!w);"
                          "setTimeout(()=>{w.location.href='http://localhost:%d/done'},1500)", port);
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
  PT_WAIT(pt_said(p, "at localhost/done opener=true"));
  PT_WAIT(pt_said(v, "heard localhost code=1"));
  PT_WAIT(pt_said(p, "\"popup_close\":true"));
  pt_rest(0.3);
  PT_CHECK(pt_said(p, "\"popup_close\":true") == 1 && pt_said(p, "\"popup_made\":true") == 1 && pt_asked == 1);
  PT_CHECK(pt_muted(p));
  pt_close(p);
  PT_CHECK(!pt_there(p) && pt_there(v));
  // (its opener's page sees it gone, and may open another of that name)
  pt_tell(v, "setTimeout(()=>say('closed '+w.closed),300)");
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
