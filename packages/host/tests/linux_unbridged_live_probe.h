// A live probe of an unbridged site (NativeView::site bridged=false, an untrusted offline preview) in a real
// WebKitGTK 6.0: a TCP listener on loopback (127.0.0.1 and ::1, one port) counts every connection made to it while a
// site's page asks for it every way a page can (static and script-made preconnect, fetch, XHR, sendBeacon,
// EventSource, img, script, stylesheet, iframe, WebSocket; by 127.0.0.1 and by localhost), and a page of its
// preconnects alone. A bridged site with the same pages first, each on a listener of its own: it must reach it (the
// probe proven able to see a connection, a preconnect's included, and the full page a request too: never green for
// being blind); the unbridged one must not, not one connection, while its own script, a blob: script, a blob: frame
// and an about:srcdoc frame all run (its page reports them to its own scheme).
//
// After it, in the same WebKitGTK, a page's sound while its window is out of sight (live_page_sound), and a browser's
// page loaded again past its cache (live_reload_past_cache), and the address a browser is told at
// (live_browser_address), and what its preload says through the bridge it kept (live_host_bridge). Then, in a process and on a session bus of its own, a page pressed by a screen reader
// (live_page_tap_by_reader).
//
// Included by linux_grab_page_test.c after its host stubs (it drives linux_views.c itself). Run in a child process so
// nothing of WebKit's or GTK's is left to the deterministic tests after it. Where there is no libwebkitgtk-6.0.so.4
// or no display it says so in one line ("live unbridged webkit probe: skipped (...)") and the tests go on.
// INVAR_LIVE_WEBKIT_PROBE=0 skips it; =1 makes a skip a failure (an environment set up to run it).
#ifndef LINUX_UNBRIDGED_LIVE_PROBE_H
#define LINUX_UNBRIDGED_LIVE_PROBE_H

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include "media_tap_page.h"
#include "host_bridge_page.h"

enum { LIVE_PASS = 0, LIVE_FAIL = 1, LIVE_SKIP = 77 };

// ---- the listener ----

typedef struct {
  int fd4, fd6, stop[2];
  int port;
  gint conns;      // connections accepted (atomic)
  gint http_reqs;  // of those, the ones whose first line is an HTTP request line (atomic)
  gint listen_err; // the listener failed (poll, accept or its stop): its counts are not to be trusted (atomic)
  GMutex lock;
  GString *lines;  // each connection's first line (or "(nothing sent)"), one a line
  GThread *thread;
} LiveListener;

// An HTTP/1 request line of the shape RFC 9112 gives, `len` bytes of `s` (a NUL among them is a byte like any other,
// never an end): a method of upper-case ASCII letters (the subset the probe's pages send, not every token character),
// one space, a non-empty target of visible characters, one space, HTTP/1.<digit> ending exactly at `len`. A connection
// that sent nothing (a preconnect's) or bytes that are not one (a TLS hello, a cut-off line, a control character or
// NUL inside) is still a connection, counted in conns, but not a request.
static int live_is_request_line(const char *s, size_t len) {
  size_t i = 0;
  while (i < len && s[i] >= 'A' && s[i] <= 'Z') i++;
  if (i == 0 || i == len || s[i] != ' ') return 0;
  size_t t = ++i;
  while (i < len && (unsigned char)s[i] > ' ' && (unsigned char)s[i] < 0x7f) i++;
  if (i == t || i == len || s[i] != ' ') return 0;
  i++;
  return len - i == 8 && !memcmp(s + i, "HTTP/1.", 7) && s[i + 7] >= '0' && s[i + 7] <= '9';
}

// One accepted connection: counted, its first line read (300 ms at most in all, by the monotonic clock, poll()ed on a
// non-blocking socket: never a recv left to block the listener's thread and its join) and written down, a request
// answered. A line counts as a request only once its '\n' came (an optional '\r' before it dropped): one cut off by
// the peer closing or resetting, the deadline or a full buffer does not. A socket that cannot be made non-blocking, or
// poll or recv failing otherwise, marks the listener failed and stops it.
static int live_take(LiveListener *l, int c, int v4) {
  g_atomic_int_inc(&l->conns);
  int fl = fcntl(c, F_GETFL);
  if (fl < 0 || fcntl(c, F_SETFL, fl | O_NONBLOCK) < 0) {
    g_atomic_int_set(&l->listen_err, 1);
    close(c);
    return 0;
  }
  char buf[1024];
  size_t got = 0, line = 0;
  int ended = 0, err = 0;
  gint64 deadline = g_get_monotonic_time() + 300 * 1000;
  while (got < sizeof buf - 1) {
    gint64 left = deadline - g_get_monotonic_time();
    if (left <= 0) break;
    struct pollfd p = {c, POLLIN, 0};
    int n = poll(&p, 1, (int)((left + 999) / 1000));
    if (n < 0 && errno == EINTR) continue;
    if (n < 0) {
      err = 1;
      break;
    }
    if (n == 0) continue;  // (the deadline checked again above)
    ssize_t r = recv(c, buf + got, sizeof buf - 1 - got, 0);
    if (r < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) continue;
    // (the peer aborting the connection, a cancelled preconnect's RST: its end, as a close is, not the listener's)
    if (r < 0 && errno == ECONNRESET) break;
    if (r < 0) {
      err = 1;
      break;
    }
    if (r == 0) break;  // (the peer closed)
    char *nl = memchr(buf + got, '\n', (size_t)r);
    got += (size_t)r;
    if (nl) {
      line = (size_t)(nl - buf);
      ended = 1;
      break;
    }
  }
  if (err) {
    g_atomic_int_set(&l->listen_err, 1);
    close(c);
    return 0;
  }
  if (!ended) line = got;
  if (ended && line > 0 && buf[line - 1] == '\r') line--;
  int req = ended && live_is_request_line(buf, line);
  if (req) g_atomic_int_inc(&l->http_reqs);
  // (written down printable: a NUL, a control character or a byte past ASCII shown as '?', the line cut at 200)
  char shown[201];
  size_t k = 0;
  for (; k < line && k < sizeof shown - 1; k++)
    shown[k] = (unsigned char)buf[k] >= ' ' && (unsigned char)buf[k] < 0x7f ? buf[k] : '?';
  shown[k] = 0;
  g_mutex_lock(&l->lock);
  g_string_append_printf(l->lines, "    %s %s%s%s\n", v4 ? "v4" : "v6",
                         !got ? "(nothing sent)" : req ? "" : ended ? "(not a request line) " : "(no line end) ",
                         got ? shown : "", line > k ? "..." : "");
  g_mutex_unlock(&l->lock);
  static const char ok[] = "HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\nContent-Length: 2\r\n"
                           "Access-Control-Allow-Origin: *\r\nConnection: close\r\n\r\nok";
  if (req) (void)!send(c, ok, sizeof ok - 1, MSG_NOSIGNAL);
  close(c);
  return 1;
}

static gpointer live_listen_loop(gpointer data) {
  LiveListener *l = data;
  for (;;) {
    struct pollfd p[3] = {{l->stop[0], POLLIN, 0}, {l->fd4, POLLIN, 0}, {l->fd6, POLLIN, 0}};
    int n = poll(p, l->fd6 >= 0 ? 3 : 2, -1);
    if (n < 0 && errno == EINTR) continue;
    if (n < 0) {
      g_atomic_int_set(&l->listen_err, 1);
      break;
    }
    // (a stop's byte, or its write end closed where the byte could not be written; an error on it, or on a listener
    // (a hang-up included), is a failure: never a poll answering at once round after round)
    int stopping = (p[0].revents & (POLLIN | POLLHUP)) != 0, broken = (p[0].revents & (POLLERR | POLLNVAL)) != 0;
    for (int i = 1; i < 3; i++) {
      if (p[i].revents & (POLLERR | POLLHUP | POLLNVAL)) broken = 1;
      if (!(p[i].revents & POLLIN)) continue;
      // (every connection queued taken now, down to EAGAIN on the non-blocking listener: on the stop's round too, so
      // none left in the queue uncounted)
      for (;;) {
        int c = accept(p[i].fd, NULL, NULL);
        if (c >= 0) {
          if (!live_take(l, c, i == 1)) broken = 1;
          continue;
        }
        if (errno == EINTR) continue;
        if (errno != EAGAIN && errno != EWOULDBLOCK) broken = 1;
        break;
      }
    }
    if (broken) {
      g_atomic_int_set(&l->listen_err, 1);
      break;
    }
    if (stopping) break;
  }
  return NULL;
}

// A listener given up part way: whatever of it was opened closed and freed, errno kept for the caller's message.
static void live_listen_undo(LiveListener *l) {
  int e = errno;
  if (l->fd4 >= 0) close(l->fd4);
  if (l->fd6 >= 0) close(l->fd6);
  if (l->stop[0] >= 0) close(l->stop[0]);
  if (l->stop[1] >= 0) close(l->stop[1]);
  l->fd4 = l->fd6 = l->stop[0] = l->stop[1] = -1;
  g_string_free(l->lines, TRUE);
  l->lines = NULL;
  g_mutex_clear(&l->lock);
  errno = e;
}

// 1 with its thread taking connections; 0 with nothing of it left open (its errno says why).
static int live_listen(LiveListener *l) {
  memset(l, 0, sizeof *l);
  l->fd4 = l->fd6 = l->stop[0] = l->stop[1] = -1;
  g_mutex_init(&l->lock);
  l->lines = g_string_new(NULL);
  l->fd4 = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
  if (l->fd4 < 0) return live_listen_undo(l), 0;
  int one = 1;
  setsockopt(l->fd4, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
  struct sockaddr_in a4 = {0};
  a4.sin_family = AF_INET;
  a4.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  socklen_t al = sizeof a4;
  if (bind(l->fd4, (struct sockaddr *)&a4, sizeof a4) || listen(l->fd4, 64) ||
      getsockname(l->fd4, (struct sockaddr *)&a4, &al))
    return live_listen_undo(l), 0;
  l->port = ntohs(a4.sin_port);
  // (::1 on the same port too, where the system has it: localhost may be either)
  l->fd6 = socket(AF_INET6, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
  if (l->fd6 >= 0) {
    struct sockaddr_in6 a6 = {0};
    a6.sin6_family = AF_INET6;
    a6.sin6_addr = in6addr_loopback;
    a6.sin6_port = htons((uint16_t)l->port);
    setsockopt(l->fd6, IPPROTO_IPV6, IPV6_V6ONLY, &one, sizeof one);
    if (bind(l->fd6, (struct sockaddr *)&a6, sizeof a6) || listen(l->fd6, 64)) close(l->fd6), l->fd6 = -1;
  }
  if (pipe(l->stop)) {
    l->stop[0] = l->stop[1] = -1;
    return live_listen_undo(l), 0;
  }
  l->thread = g_thread_new("live-listener", live_listen_loop, l);
  return 1;
}

// The listener stopped: its thread joined (a connection it was reading counted and its line written down), its sockets
// closed. Its counts and lines are read after this, never while it may still take one.
// A stop that could not be written is a listener error, its write end closed instead (the loop sees it hung up).
static void live_stop_listener(LiveListener *l) {
  ssize_t w;
  while ((w = write(l->stop[1], "x", 1)) < 0 && errno == EINTR) {
  }
  if (w != 1) {
    g_atomic_int_set(&l->listen_err, 1);
    close(l->stop[1]);
    l->stop[1] = -1;
  }
  g_thread_join(l->thread);
  l->thread = NULL;
  close(l->stop[0]), close(l->fd4);
  if (l->stop[1] >= 0) close(l->stop[1]);
  if (l->fd6 >= 0) close(l->fd6);
  l->stop[0] = l->stop[1] = l->fd4 = l->fd6 = -1;
}

static void live_free_listener(LiveListener *l) {
  g_string_free(l->lines, TRUE);
  l->lines = NULL;
  g_mutex_clear(&l->lock);
}

// ---- the site's page ----

// `full`: every way a page asks for a connection; else its preconnects alone (a connection made with nothing sent on
// it, which a later request of the full page would take and so hide: WebKit's preconnect seen by itself)
static char *live_page(int port, int full) {
  char *page = g_strdup_printf(
      "<!doctype html><html><head><meta charset=utf-8>"
      "<link rel=preconnect href='http://127.0.0.1:%1$d/preconnect'>"
      "<link rel=preconnect href='http://localhost:%1$d/preconnect-localhost'>"
      "<link rel=preconnect href='http://127.0.0.1:%1$d/preconnect-cors' crossorigin>"
      "<link rel=dns-prefetch href='http://localhost:%1$d/'>"
      "<!--FULL-HEAD-->"
      "</head><body><p id=own>own page</p>"
      "<script>"
      "var P=%1$d,F=%2$d,r={js:1,blob:0,blobframe:0,srcdoc:0},left=3,sent=0;"
      "function report(){if(sent)return;sent=1;fetch('/report?js='+r.js+'&blob='+r.blob+'&blobframe='+r.blobframe+"
      "'&srcdoc='+r.srcdoc).catch(function(){})}"
      "function done(){if(--left==0)report()}"
      "function t(f){try{f()}catch(e){}}"
      "t(function(){var l=document.createElement('link');l.rel='preconnect';l.href='http://127.0.0.1:'+P+'/preconnect-dyn';"
      "document.head.appendChild(l)});"
      "t(function(){var l=document.createElement('link');l.rel='preconnect';l.href='http://localhost:'+P+'/preconnect-dyn-localhost';"
      "document.head.appendChild(l)});"
      "if(F){"
      "t(function(){fetch('http://127.0.0.1:'+P+'/fetch').catch(function(){})});"
      "t(function(){fetch('http://localhost:'+P+'/fetch-localhost',{mode:'no-cors'}).catch(function(){})});"
      "t(function(){var x=new XMLHttpRequest();x.open('GET','http://127.0.0.1:'+P+'/xhr');x.onerror=function(){};x.send()});"
      "t(function(){navigator.sendBeacon('http://127.0.0.1:'+P+'/beacon','x')});"
      "t(function(){var e=new EventSource('http://127.0.0.1:'+P+'/events');e.onerror=function(){e.close()}});"
      "t(function(){var i=new Image();i.src='http://127.0.0.1:'+P+'/img';document.body.appendChild(i)});"
      "t(function(){var f=document.createElement('iframe');f.src='http://127.0.0.1:'+P+'/frame';document.body.appendChild(f)});"
      "t(function(){var w=new WebSocket('ws://127.0.0.1:'+P+'/ws');w.onerror=function(){}});"
      "t(function(){var w=new WebSocket('ws://localhost:'+P+'/ws-localhost');w.onerror=function(){}});"
      "}"
      // what must keep working: a blob: script, a blob: frame, an about:srcdoc frame
      "t(function(){var s=document.createElement('script');"
      "s.src=URL.createObjectURL(new Blob(['window.__blob=1'],{type:'text/javascript'}));"
      "s.onload=function(){r.blob=window.__blob?1:0;done()};s.onerror=done;document.head.appendChild(s)});"
      "t(function(){var f=document.createElement('iframe');"
      "f.src=URL.createObjectURL(new Blob(['<p id=b>blob frame</p>'],{type:'text/html'}));"
      "f.onload=function(){try{r.blobframe=f.contentDocument.getElementById('b')?1:0}catch(e){}done()};"
      "document.body.appendChild(f)});"
      "t(function(){var f=document.createElement('iframe');f.srcdoc='<p id=s>srcdoc frame</p>';"
      "f.onload=function(){try{r.srcdoc=f.contentDocument.getElementById('s')?1:0}catch(e){}done()};"
      "document.body.appendChild(f)});"
      "setTimeout(report,6000);"
      "</script></body></html>",
      port, full);
  if (!full) return page;
  char *head = g_strdup_printf("<link rel=prefetch href='http://127.0.0.1:%1$d/prefetch'>"
                               "<link rel=stylesheet href='http://127.0.0.1:%1$d/style.css'>"
                               "<script async src='http://127.0.0.1:%1$d/script.js'></script>"
                               "</head><body><img src='http://127.0.0.1:%1$d/img-static'>"
                               "<img src='http://localhost:%1$d/img-localhost'>",
                               port);
  // (the full page's static loads in its head and body: its head ended there, the rest of it its body)
  char **parts = g_strsplit(page, "<!--FULL-HEAD-->", 2);
  char *rest = parts[1] ? strstr(parts[1], "</head><body>") : NULL;
  char *out = g_strconcat(parts[0], head, rest ? rest + strlen("</head><body>") : "", NULL);
  g_strfreev(parts);
  g_free(head);
  g_free(page);
  return out;
}

// The site at `arg` (its start and settings) opened in a real web view, its requests answered (its page at "/"), until
// its page reports what ran, then `grace_ms` more for anything late (a preconnect is speculative). Its report's query
// in `report` (owned; NULL where none came by the deadline). 0 where the view could not be opened.
static int live_run_site(const char *arg, int port, int full, int grace_ms, char **report) {
  *report = NULL;
  void *raw = NULL;
  moonbit_string_t a = make_u16_str(arg, &raw);
  int32_t vid = mb_host_view_open(3, a);
  g_free(raw);
  if (vid <= 0) return 0;
  mb_host_view_place(vid, 0, 0, 480, 360, 0, 0, 480, 360, 0, 0, 0, 0, 1);
  char *page = live_page(port, full);
  gint64 deadline = g_get_monotonic_time() + 30 * G_USEC_PER_SEC, settle = 0;
  while (g_get_monotonic_time() < (settle ? settle : deadline)) {
    while (g_main_context_iteration(NULL, FALSE)) {
    }
    View *v = find(vid);
    if (!v) break;
    while (!g_queue_is_empty(&v->said)) {
      char *e = g_queue_pop_head(&v->said);
      int rid = 0;
      const char *pp = strstr(e, "\"path\":\"");
      if (sscanf(e, "{\"req\":%d", &rid) == 1 && rid > 0 && pp) {
        pp += 8;
        char *path = g_strndup(pp, strcspn(pp, "\""));
        Req *q = req_of(v, rid, 1);
        if (q) {
          if (!strcmp(path, "/")) {
            respond(q->request, 200, "text/html; charset=utf-8", page, strlen(page));
          } else if (!strncmp(path, "/report?", 8)) {
            if (!*report) *report = g_strdup(path + 8);
            if (!settle) settle = g_get_monotonic_time() + (gint64)grace_ms * 1000;
            respond(q->request, 204, "text/plain", "", 0);
          } else {
            respond(q->request, 404, "text/plain", "no", 2);
          }
          req_free(q);
        }
        g_free(path);
      }
      g_free(e);
    }
    g_usleep(5000);
  }
  g_free(page);
  mb_host_view_close(vid);
  // (its close let through: the web view and its network work let go of)
  for (int i = 0; i < 50; i++) {
    while (g_main_context_iteration(NULL, FALSE)) {
    }
    g_usleep(10000);
  }
  return 1;
}

// What the page of live_page_sound last said: its audio clock and state, the step it was last told (live_sound_step), and
// when it came (us, monotonic; 0: nothing yet).
typedef struct {
  double clock;
  int running, step;
  gint64 at;
} LiveSound;
static void live_sound_pump(View *v, LiveSound *said, int ms) {
  static const char page[] =
      "<!doctype html><script>const c=new AudioContext(),o=c.createOscillator(),g=c.createGain();g.gain.value=0;"
      "o.connect(g);g.connect(c.destination);o.start();let step=0;"
      "const say=()=>fetch('/sound?'+c.currentTime+','+(c.state=='running'?1:0)+','+step);setInterval(say,100)</script>";
  gint64 until = g_get_monotonic_time() + (gint64)ms * 1000;
  while (g_get_monotonic_time() < until) {
    while (g_main_context_iteration(NULL, FALSE)) {
    }
    while (!g_queue_is_empty(&v->said)) {
      char *e = g_queue_pop_head(&v->said);
      int rid = 0;
      const char *pp = strstr(e, "\"path\":\"");
      if (sscanf(e, "{\"req\":%d", &rid) == 1 && rid > 0 && pp) {
        pp += 8;
        Req *q = req_of(v, rid, 1);
        if (q) {
          LiveSound now = {0, 0, 0, g_get_monotonic_time()};
          if (sscanf(pp, "/sound?%lf,%d,%d", &now.clock, &now.running, &now.step) == 3) {
            *said = now;
            respond(q->request, 204, "text/plain", "", 0);
          } else {
            respond(q->request, 200, "text/html; charset=utf-8", page, strlen(page));
          }
          req_free(q);
        }
      }
      g_free(e);
    }
    g_usleep(5000);
  }
}
// The page told of a step, and the first it says after: behind whatever the host told it before. (0: nothing in 10 s.)
static int live_sound_step(View *v, LiveSound *said, int step) {
  char *js = g_strdup_printf("step=%d;say()", step);
  wk.webkit_web_view_evaluate_javascript(v->web, js, -1, NULL, NULL, NULL, NULL, NULL);
  g_free(js);
  for (int i = 0; i < 200 && said->step != step; i++) live_sound_pump(v, said, 50);
  return said->step == step;
}
// A page's sound in a real WebKitGTK: out of sight with its window it plays on, not muted, its audio not stopped; put
// away by the app, it is. (At no volume. Where nothing plays sound the clock may stand still even shown: said, and the
// mute asked alone.)
static int live_page_sound(GtkWidget *win) {
  void *raw = NULL;
  int32_t vid = mb_host_view_open(3, make_u16_str("/", &raw));
  g_free(raw);
  View *v = vid > 0 ? find(vid) : NULL;
  if (!v) {
    printf("live page sound: FAIL (the site was refused)\n");
    return 0;
  }
  mb_host_view_place(vid, 0, 0, 480, 360, 0, 0, 480, 360, 0, 0, 0, 0, 1);
  LiveSound s = {0, 0, 0, 0};
  for (int i = 0; i < 100 && !s.at; i++) live_sound_pump(v, &s, 100);
  // (a page's sound starts at a press: what the host runs in it counts as one)
  wk.webkit_web_view_evaluate_javascript(v->web, "c.resume()", -1, NULL, NULL, NULL, NULL, NULL);
  for (int i = 0; i < 30 && !s.running; i++) live_sound_pump(v, &s, 100);
  enum { SHOWN, WINDOW_AWAY, PUT_AWAY, BACK, CASES };
  static const char *const said[] = {"shown", "window out of sight", "put away by the app", "shown again"};
  int ok = 1, clocked = 0, runs = s.running;
  for (int c = 0; c < CASES; c++) {
    if (c == WINDOW_AWAY) gtk_widget_set_visible(win, FALSE);
    if (c >= PUT_AWAY) mb_host_view_place(vid, 0, 0, 480, 360, 0, 0, 480, 360, 0, 0, 0, 0, c == BACK);
    int quiet = c == PUT_AWAY, told = live_sound_step(v, &s, c + 1), done = 0;
    LiveSound from = s;
    // (8 s at most. To sound: until its clock is 0.2 s on, one just started standing a while first. To be quiet: until it
    // has stopped, then half a second of it standing still; a hidden page's timer is one a second)
    for (gint64 t0 = g_get_monotonic_time(); told && !done && g_get_monotonic_time() - t0 < 8 * (gint64)G_USEC_PER_SEC;) {
      live_sound_pump(v, &s, 50);
      if (quiet) {
        if ((runs && s.running) || s.clock != from.clock) from = s;
        done = !(runs && s.running) && s.at - from.at >= G_USEC_PER_SEC / 2;
      } else {
        done = (!runs || s.running) && (s.clock - from.clock >= 0.2 || (c != SHOWN && !clocked));
      }
    }
    if (c == SHOWN) clocked = done;
    printf("live page sound: %s: clock %.2f s on in %.2f s, running %d, muted %d\n", said[c], s.clock - from.clock,
           (double)(s.at - from.at) / G_USEC_PER_SEC, s.running, v->muted);
    if (!told || v->muted != quiet || (!done && c != SHOWN) || (runs && s.running == quiet)) ok = 0;
    if (c == WINDOW_AWAY) gtk_window_present(GTK_WINDOW(win));
  }
  mb_host_view_close(vid);
  printf("live page sound: %s%s\n", ok ? "ok" : "FAIL", clocked ? "" : " (no audio clock here: the mute alone asked)");
  return ok;
}

// ---- a page loaded again past its cache ----

// A server of /cached and the script in it, both to be kept for an hour: how often each was asked for, and what its last
// request said of caches: `fresh` that none may answer (Cache-Control: no-cache), `known` that only a change is wanted
// (If-None-Match).
typedef struct {
  int fd, port;
  gint asked[2], fresh[2], known[2];  // (atomic; the page, its script)
} LiveCacheServer;
static gpointer live_cache_serve(gpointer data) {
  LiveCacheServer *s = data;
  for (int c; (c = accept(s->fd, NULL, NULL)) >= 0 || errno == EINTR || errno == ECONNABORTED;) {
    if (c < 0) continue;
    // (a connection opened ahead and nothing sent on it: let go of after a second)
    struct timeval wait = {1, 0};
    setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, &wait, sizeof wait);
    char req[4096];
    size_t got = 0;
    for (ssize_t r; got < sizeof req - 1 && (r = recv(c, req + got, sizeof req - 1 - got, 0)) > 0;) {
      req[got += (size_t)r] = 0;
      if (strstr(req, "\r\n\r\n")) break;
    }
    req[got] = 0;
    int script = g_str_has_prefix(req, "GET /cached.js ");
    if (script || g_str_has_prefix(req, "GET /cached ")) {
      char *low = g_ascii_strdown(req, -1);
      const char *body = script ? "window.ran=1" : "<html><head><script src='/cached.js'></script></head><body>ok</body></html>";
      char *said = g_strdup_printf("HTTP/1.1 200 OK\r\nContent-Type: %s\r\nContent-Length: %zu\r\n"
                                   "Cache-Control: max-age=3600\r\nETag: \"1\"\r\nConnection: close\r\n\r\n%s",
                                   script ? "text/javascript" : "text/html", strlen(body), body);
      g_atomic_int_set(&s->fresh[script], strstr(low, "\r\ncache-control: no-cache") != NULL);
      g_atomic_int_set(&s->known[script], strstr(low, "\r\nif-none-match:") != NULL);
      g_atomic_int_inc(&s->asked[script]);
      (void)!send(c, said, strlen(said), MSG_NOSIGNAL);
      g_free(said);
      g_free(low);
    }
    close(c);
  }
  return NULL;
}
// The page's loads as the server has them, `page` of its own by now, and its web view done: 10 s at most.
static int live_cache_loaded(LiveCacheServer *s, View *v, int page) {
  for (gint64 t0 = g_get_monotonic_time(); g_get_monotonic_time() - t0 < 10 * (gint64)G_USEC_PER_SEC;) {
    while (g_main_context_iteration(NULL, FALSE)) {
    }
    if (v->web && g_atomic_int_get(&s->asked[0]) >= page && !wk.webkit_web_view_is_loading(v->web))
      return g_atomic_int_get(&s->asked[0]) == page;
    g_usleep(5000);
  }
  return 0;
}
// A browser's page loaded again (view_control 7): plainly, as its cache lets it; past the cache (1), the page and its
// script both asked of the server anew, saying that no cache may answer.
static int live_reload_past_cache(void) {
  LiveCacheServer s = {.fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0)};
  struct sockaddr_in a = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
  socklen_t al = sizeof a;
  if (s.fd < 0 || bind(s.fd, (struct sockaddr *)&a, sizeof a) || listen(s.fd, 16) ||
      getsockname(s.fd, (struct sockaddr *)&a, &al)) {
    printf("live reload past the cache: FAIL (no loopback server: %s)\n", strerror(errno));
    return 0;
  }
  GThread *thread = g_thread_new("live-cache", live_cache_serve, &s);
  char *url = g_strdup_printf("http://127.0.0.1:%d/cached", ntohs(a.sin_port));
  void *raw = NULL;
  int32_t vid = mb_host_view_open(5, make_u16_str(url, &raw));
  g_free(raw);
  g_free(url);
  View *v = vid > 0 ? find(vid) : NULL;
  int ok = v != NULL;
  if (v) mb_host_view_place(vid, 0, 0, 480, 360, 0, 0, 480, 360, 0, 0, 0, 0, 1);
  static const char *const said[] = {"first", "again", "past the cache"};
  for (int i = 0; ok && i < 3; i++) {
    int script_before = g_atomic_int_get(&s.asked[1]);
    if (i) mb_host_view_control(vid, 7, i == 2);
    ok = live_cache_loaded(&s, v, i + 1);
    for (int k = 0; k < 2; k++) {
      int fresh = g_atomic_int_get(&s.fresh[k]), known = g_atomic_int_get(&s.known[k]);
      printf("live reload past the cache: %s: %s asked %d times, the last no-cache %d, if-none-match %d\n", said[i],
             k ? "script" : "page", g_atomic_int_get(&s.asked[k]), fresh, known);
      if (fresh != (i == 2) || (i == 2 && known)) ok = 0;
    }
    if (i == 2 && g_atomic_int_get(&s.asked[1]) != script_before + 1) ok = 0;
  }
  if (v) mb_host_view_close(vid);
  shutdown(s.fd, SHUT_RDWR);
  g_thread_join(thread);
  close(s.fd);
  printf("live reload past the cache: %s\n", ok ? "ok" : "FAIL");
  return ok;
}

// ---- the address a browser is told at ----

// A server of any page; /slow drawn while a picture of it (/held) never comes, /held and /held-page never answered,
// /redir sent on to /two.
typedef struct {
  int fd, release;
} LiveAddressServer;
static gpointer live_address_serve(gpointer data) {
  LiveAddressServer *s = data;
  int held[32], n_held = 0;
  for (int c; (c = accept(s->fd, NULL, NULL)) >= 0 || errno == EINTR || errno == ECONNABORTED;) {
    if (c < 0) continue;
    struct timeval wait = {1, 0};
    setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, &wait, sizeof wait);
    char req[4096];
    ssize_t r = recv(c, req, sizeof req - 1, 0);
    req[r > 0 ? r : 0] = 0;
    if (g_str_has_prefix(req, "GET /held") && n_held < 32) {
      held[n_held++] = c;
      continue;
    }
    if (g_str_has_prefix(req, "GET /pause ") || g_str_has_prefix(req, "GET /slow-never")) {
      for (int i = 0; i < 3000 && !g_atomic_int_get(&s->release); i++) g_usleep(5000);
      if (g_str_has_prefix(req, "GET /slow-never")) {
        shutdown(c, SHUT_RDWR);
        close(c);
        continue;
      }
    }
    if (g_str_has_prefix(req, "GET /slow-cross")) g_usleep(250000);
    const char *said = g_str_has_prefix(req, "GET /empty204")
                           ? "HTTP/1.1 204 No Content\r\nConnection: close\r\n\r\n"
                       : g_str_has_prefix(req, "GET /dl")
                           ? "HTTP/1.1 200 OK\r\nContent-Type: application/octet-stream\r\n"
                             "Content-Disposition: attachment; filename=\"f.txt\"\r\n"
                             "Content-Length: 4\r\nConnection: close\r\n\r\ndata"
                       : g_str_has_prefix(req, "GET /stay")
                           ? "HTTP/1.1 200 OK\r\nContent-Type: text/html\r\nContent-Length: 243\r\nConnection: close\r\n\r\n"
                             "<!doctype html><body><a id='slowlink' href='/slow-never'>slow</a>"
                             "<a id='dllink' href='/dl' download='f.txt'>dl</a>"
                             "<a id='zonelink' href='http://blocked.zone.example/out'>zone</a>"
                             "<script>if(window.invarHost)invarHost.post('page stay');</script>"
                       : g_str_has_prefix(req, "GET /slow-cross") || g_str_has_prefix(req, "GET /hide-origin")
                           ? "HTTP/1.1 200 OK\r\nContent-Type: text/html\r\nCache-Control: no-store\r\n"
                             "Content-Length: 33\r\nConnection: close\r\n\r\n"
                             "<!doctype html><body>cross</body>"
                       : g_str_has_prefix(req, "GET /waiting ")
                           ? "HTTP/1.1 200 OK\r\nContent-Type: text/html\r\nConnection: close\r\n\r\n"
                             "<!doctype html><body><img src='/pause'><script>invarHost.post('page first')</script>"
                       : g_str_has_prefix(req, "GET /private ")
                           ? "HTTP/1.1 200 OK\r\nContent-Type: text/html\r\nConnection: close\r\n\r\n"
                             "<!doctype html><body>" HB_ISOLATED_PAGE "<iframe srcdoc='child'></iframe>"
                       : g_str_has_prefix(req, "GET /redir ")
                           ? "HTTP/1.1 302 Found\r\nLocation: /two\r\nContent-Length: 0\r\nConnection: close\r\n\r\n"
                       : g_str_has_prefix(req, "GET /slow ")
                           ? "HTTP/1.1 200 OK\r\nContent-Type: text/html\r\nConnection: close\r\n\r\n"
                             "<!doctype html><title>slow</title><body>slow<img src='/held'></body>"
                           : "HTTP/1.1 200 OK\r\nContent-Type: text/html\r\nConnection: close\r\n\r\n"
                             "<!doctype html><title>ok</title><body>ok</body>";
    if (r > 0) (void)!send(c, said, strlen(said), MSG_NOSIGNAL);
    shutdown(c, SHUT_RDWR);  // (a page's process WebKit started meanwhile holds it too: close alone ends nothing then)
    close(c);
  }
  for (int i = 0; i < n_held; i++) close(held[i]);
  return NULL;
}

// Browser `vid`'s state, a frame's read of it, the field `key` (a string) of it; the caller's.
static char *live_state_of(int32_t vid, const char *key) {
  moonbit_string_t st = mb_host_view_site_state(vid);
  char *json = g_utf16_to_utf8((const gunichar2 *)st, Moonbit_array_length(st), NULL, NULL, NULL);
  char *from = g_strdup_printf("\"%s\":\"", key), *at = json ? strstr(json, from) : NULL, *out = NULL;
  if (at) {
    at += strlen(from);
    out = g_strndup(at, strcspn(at, "\""));
  }
  g_free(from);
  g_free(json);
  g_free((uint32_t *)st - 2);
  return out ? out : g_strdup("");
}

// Browser `vid` told at `want` within 10 s, its state read all along as frames read it, and until then nowhere but at
// `before`; or, `ms` given, at `want` at every read for that long.
static int live_address(int32_t vid, const char *step, const char *before, const char *want, int ms) {
  gint64 t0 = g_get_monotonic_time(), all = ms ? ms * (gint64)1000 : 10 * (gint64)G_USEC_PER_SEC;
  char *at = NULL;
  int ok = ms != 0;
  while (g_get_monotonic_time() - t0 < all) {
    while (g_main_context_iteration(NULL, FALSE)) {
      // (read between any two events too: an address told for one of them alone is told)
      g_free(at);
      at = live_state_of(vid, "path");
      if (strcmp(at, want) && strcmp(at, before)) break;
    }
    g_free(at);
    at = live_state_of(vid, "path");
    int there = !strcmp(at, want);
    if (ms ? !there : there || strcmp(at, before)) {
      ok = !ms && there;
      break;
    }
    g_usleep(3000);
  }
  printf("live browser address: %s: told %s%s\n", step, at ? at : "(none)", ok ? "" : ": FAIL");
  if (!ok) printf("live browser address: %s: wanted %s after %s\n", step, want, before);
  g_free(at);
  return ok;
}

// The address a browser is told at (`page_at`) is that of the document on screen, whatever its load or another
// navigation is at, and what failed is told with its own address beside it (`page_error_url`).
static int live_browser_address(void) {
  LiveAddressServer s = {.fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0)};
  int shut = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
  struct sockaddr_in a = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)}, b = a;
  socklen_t al = sizeof a, bl = sizeof b;
  // (`shut`: a port taken and not listened on: refused at once)
  if (s.fd < 0 || bind(s.fd, (struct sockaddr *)&a, sizeof a) || listen(s.fd, 16) ||
      getsockname(s.fd, (struct sockaddr *)&a, &al) || shut < 0 || bind(shut, (struct sockaddr *)&b, sizeof b) ||
      getsockname(shut, (struct sockaddr *)&b, &bl)) {
    printf("live browser address: FAIL (no loopback server: %s)\n", strerror(errno));
    return 0;
  }
  GThread *thread = g_thread_new("live-address", live_address_serve, &s);
#define AT(path) g_intern_string(g_strdup_printf("http://127.0.0.1:%d" path, ntohs(a.sin_port)))
  const char *down = g_intern_string(g_strdup_printf("http://127.0.0.1:%d/down", ntohs(b.sin_port)));
  void *raw = NULL;
  int32_t vid = mb_host_view_open(5, make_u16_str(AT("/one"), &raw));
  g_free(raw);
  View *v = vid > 0 ? find(vid) : NULL;
  int ok = v != NULL;
  if (v) mb_host_view_place(vid, 0, 0, 480, 360, 0, 0, 480, 360, 0, 0, 0, 0, 1);
#define LOAD(url) (mb_host_view_site_load(vid, make_u16_str(url, &raw)), g_free(raw))
#define JS(code) wk.webkit_web_view_evaluate_javascript(v->web, code, -1, NULL, NULL, NULL, NULL, NULL)
#define STEP(...) (ok = ok && live_address(vid, __VA_ARGS__))
  STEP("first page", "", AT("/one"), 0);
  if (ok) JS("history.pushState({},'','/pushed')");
  STEP("its own change", AT("/one"), AT("/pushed"), 0);
  // (committed and drawn, still loading: its address at once; its own change too; then its load stopped)
  if (ok) LOAD(AT("/slow"));
  STEP("a slow page", AT("/pushed"), AT("/slow"), 0);
  ok = ok && wk.webkit_web_view_is_loading(v->web);
  if (ok) JS("history.replaceState({},'','/slow-2')");
  STEP("its change, loading still", AT("/slow"), AT("/slow-2"), 0);
  ok = ok && wk.webkit_web_view_is_loading(v->web);
  // (away to one that never answers, by the page's script and by the app: never told; stopped: still there)
  if (ok) JS("location.href='/held-page'");
  STEP("the page going to one never answered", "", AT("/slow-2"), 400);
  if (ok) mb_host_view_control(vid, 12, 0);
  STEP("stopped", "", AT("/slow-2"), 200);
  if (ok) LOAD(AT("/held-page"));
  STEP("the app going there", "", AT("/slow-2"), 400);
  if (ok) mb_host_view_control(vid, 12, 0);
  STEP("stopped again", "", AT("/slow-2"), 200);
  if (ok) LOAD(AT("/redir"));
  STEP("a redirect, where it ends alone", AT("/slow-2"), AT("/two"), 0);
  // (one that fails: the page stays, the address that failed told with its error, both gone with the next)
  if (ok) LOAD(down);
  for (gint64 t0 = g_get_monotonic_time(); ok && !v->error && g_get_monotonic_time() - t0 < 10 * (gint64)G_USEC_PER_SEC;)
    ok = live_address(vid, "a refused connection", "", AT("/two"), 20);
  STEP("it failed", "", AT("/two"), 300);
  char *failed = ok ? live_state_of(vid, "error_url") : NULL;
  if (ok) printf("live browser address: failed: %s of %s\n", v->error ? v->error : "(nothing)", failed);
  ok = ok && v->error && !strcmp(failed, down);
  g_free(failed);
  if (ok) JS("history.pushState({},'','/three')");
  STEP("the page's change after it", AT("/two"), AT("/three"), 0);
  if (ok) mb_host_view_control(vid, 5, 0);
  STEP("back", AT("/three"), AT("/two"), 0);
  failed = ok ? live_state_of(vid, "error_url") : NULL;
  ok = ok && !v->error && !*failed;
  g_free(failed);
#undef STEP
#undef JS
#undef LOAD
#undef AT
  if (v) mb_host_view_close(vid);
  shutdown(s.fd, SHUT_RDWR);
  g_thread_join(thread);
  close(s.fd);
  close(shut);
  printf("live browser address: %s\n", ok ? "ok" : "FAIL");
  return ok;
}

// What a browser's preload says through the bridge it kept, its page standing in for all it could call
// (host_bridge_page.h): the app's alone, its token said to no script of the page's.
static int live_said(View *v, const char *what) {
  int n = 0;
  for (GList *l = v ? v->said.head : NULL; l; l = l->next) n += strstr(l->data, what) != NULL;
  return n;
}
static gboolean live_tick(gpointer data) {
  (void)data;
  return G_SOURCE_CONTINUE;
}
static View *live_iso_open(int port, const char *path, int page) {
  char *arg = g_strdup_printf("http://127.0.0.1:%d%s\n{\"bridge\":%s,\"isolated_bridge\":true,"
                              "\"isolated_preload_b64\":\"" HB_ISOLATED_B64 "\"}", port, path, page ? "true" : "false");
  void *raw = NULL;
  int32_t vid = mb_host_view_open(5, make_u16_str(arg, &raw));
  g_free(raw);
  g_free(arg);
  if (vid > 0) mb_host_view_place(vid, 0, 0, 480, 360, 0, 0, 480, 360, 0, 0, 0, 0, 1);
  return find(vid);
}

static void live_script(View *v, int op, const char *js) {
  void *raw = NULL;
  mb_host_view_tell(v->vid, op, make_u16_str(js, &raw));
  g_free(raw);
}

static int live_wait_word(View *v, const char *word, int count) {
  gint64 end = g_get_monotonic_time() + 10 * G_USEC_PER_SEC;
  while (!v->error && live_said(v, word) < count && g_get_monotonic_time() < end) g_main_context_iteration(NULL, TRUE);
  if (live_said(v, word) == count) return 1;
  printf("isolated: missing %s (%s)\n", word, v->error ? v->error : "no load error");
  for (GList *l = v->said.head; l; l = l->next) printf("  %.160s\n", (char *)l->data);
  return 0;
}

static int live_wait_word_any(View *v, const char *word, int min_count) {
  gint64 end = g_get_monotonic_time() + 15 * G_USEC_PER_SEC;
  while (live_said(v, word) < min_count && g_get_monotonic_time() < end) g_main_context_iteration(NULL, TRUE);
  if (live_said(v, word) >= min_count) return 1;
  printf("isolated: missing %s (have %d, err=%s)\n", word, live_said(v, word), v->error ? v->error : "none");
  for (GList *l = v->said.head; l; l = l->next) printf("  %.160s\n", (char *)l->data);
  return 0;
}

static void live_pump_ms(int ms) {
  gint64 end = g_get_monotonic_time() + (gint64)ms * 1000;
  while (g_get_monotonic_time() < end) {
    while (g_main_context_iteration(NULL, FALSE)) {
    }
    g_usleep(5000);
  }
}

static void live_load_url(View *v, const char *url) {
  void *raw = NULL;
  mb_host_view_site_load(v->vid, make_u16_str(url, &raw));
  g_free(raw);
}

static gboolean live_refuse_handler(void *manager, const char *name, const char *world) {
  (void)manager;
  assert(!strcmp(name, "invarIso") && !strcmp(world, "invar-app"));
  return FALSE;
}

// Two real windows. Only the first has a page bridge. The second keeps its own main-frame world
// through the first window closing, a history round trip, and a rewrite of the document.
static int live_isolated(LiveAddressServer *server, int port) {
#define APP_WORD "\"isolated_said\":\""
#define PAGE_WORD "\"said\":\""
  int ok = 1;
  GtkWidget *first = live_under, *win = gtk_window_new(), *fixed = gtk_fixed_new();
  gtk_window_set_default_size(GTK_WINDOW(win), 480, 360);
  gtk_window_set_child(GTK_WINDOW(win), fixed);
  gtk_window_present(GTK_WINDOW(win));
  gboolean (*reg)(void *, const char *, const char *) = wk.webkit_user_content_manager_register_script_message_handler;
  wk.webkit_user_content_manager_register_script_message_handler = live_refuse_handler;
  View *failed = live_iso_open(port, "/private", 0);
  wk.webkit_user_content_manager_register_script_message_handler = reg;
  if (!failed || failed->web || failed->loading || !failed->error || !(mb_host_browser_caps() & 64)) ok = 0;
  if (failed) {
    char *error = live_state_of(failed->vid, "error");
    if (!strstr(error, "isolated")) ok = 0;
    g_free(error);
    mb_host_view_close(failed->vid);
  }

  View *v = live_iso_open(port, "/waiting", 1);
  if (v) {
    live_script(v, 15, "invarHost.post('queued '+window.__app+' '+document.readyState)");
    if (!live_wait_word(v, PAGE_WORD "page first", 1) || !v->iso_scripts || v->iso_scripts->len != 1 ||
        v->iso_there || live_said(v, APP_WORD "page first")) ok = 0;
    post_word(v, v->bridge_tok, strlen(v->bridge_tok), 1);
    if (v->iso_there || live_said(v, APP_WORD)) ok = 0;
  } else ok = 0;
  g_atomic_int_set(&server->release, 1);
  if (v && (!live_wait_word(v, APP_WORD "queued s3cret complete", 1) || live_said(v, PAGE_WORD "queued"))) ok = 0;

  live_under = fixed;
  View *p = live_iso_open(port, "/private", 0);
  if (p) {
    if (!live_wait_word(p, APP_WORD "show /private false", 1) || live_said(p, APP_WORD "start ") != 1) ok = 0;
    live_script(p, 1, "document.body.dataset.seen='wrong'");
    live_script(p, 15, "window.saved=37;invarHost.post('private '+document.body.dataset.seen+' '+window.__app"
                       "+' '+typeof ({}).isoValue)");
    if (!live_wait_word(p, APP_WORD "private undefined|undefined|undefined|undefined s3cret undefined", 1) ||
        live_said(v, "private undefined") || live_said(p, "queued") || live_said(p, PAGE_WORD)) ok = 0;
  } else ok = 0;
  live_under = first;
  if (v) mb_host_view_close(v->vid);
  live_under = fixed;
  if (p && ok) {
    live_script(p, 15, "invarHost.post('a'.repeat(262144)+'-end')");
    char *big = g_strnfill(262144, 'a'), *word = g_strconcat(APP_WORD, big, "-end\"", NULL);
    if (!live_wait_word(p, "-end\"", 1) || live_said(p, word) != 1) ok = 0;
    g_free(big);
    g_free(word);
    live_script(p, 15, "location.href='/away'");
    if (!live_wait_word(p, APP_WORD "show /away false", 1)) ok = 0;
    mb_host_view_control(p->vid, 5, 0);
    if (!live_wait_word(p, APP_WORD "show /private ", 2)) ok = 0;
    int restored = live_said(p, APP_WORD "show /private true");
    live_script(p, 15, "invarHost.post('back '+window.saved+' '+window.__app)");
    if (!live_wait_word(p, restored ? APP_WORD "back 37 s3cret" : APP_WORD "back undefined s3cret", 1)) ok = 0;
    int before = live_said(p, APP_WORD "start ");
    wk.webkit_web_view_evaluate_javascript(p->web, "document.open();document.write('<body>again');document.close()",
                                            -1, NULL, NULL, NULL, NULL, NULL);
    if (!live_wait_word(p, APP_WORD "start ", before + 1)) ok = 0;
    live_script(p, 15, "invarHost.post('rewrite '+document.body.textContent+' '+window.__app)");
    if (!live_wait_word(p, APP_WORD "rewrite again s3cret", 1) || live_said(p, PAGE_WORD)) ok = 0;
    printf("isolated history: pageshow.persisted=%d, document.open preload runs=%d\n", restored,
           live_said(p, APP_WORD "start ") - before);
  }
  if (p) mb_host_view_close(p->vid);
  live_under = first;

  // Non-document-changing navigations must release the isolated script queue on the staying page.
  {
    int shut = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    struct sockaddr_in ba = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    socklen_t bal = sizeof ba;
    int closed_port = (shut >= 0 && !bind(shut, (struct sockaddr *)&ba, sizeof ba) &&
                       !getsockname(shut, (struct sockaddr *)&ba, &bal))
                          ? ntohs(ba.sin_port)
                          : 0;
    if (shut >= 0) close(shut);
    char *sarg = g_strdup_printf(
        "http://127.0.0.1:%d/stay\n{\"bridge\":true,\"dialog_ask\":true,\"leave_zones\":[\"zone.example\"],"
        "\"isolated_bridge\":true,\"isolated_preload_b64\":\"" HB_ISOLATED_B64 "\"}",
        port);
    void *sraw = NULL;
    int32_t svid = mb_host_view_open(5, make_u16_str(sarg, &sraw));
    g_free(sraw);
    g_free(sarg);
    View *sv = svid > 0 ? find(svid) : NULL;
    if (sv) mb_host_view_place(svid, 0, 0, 480, 360, 0, 0, 480, 360, 0, 0, 0, 0, 1);
    if (!sv || !closed_port || !live_wait_word(sv, APP_WORD "show /stay false", 1)) {
      printf("isolated stay: FAIL (open /stay)\n");
      ok = 0;
    } else {
      char url[256];
      // 1a. Link click + stop_loading
      g_atomic_int_set(&server->release, 0);
      live_script(sv, 1, "document.getElementById('slowlink').click()");
      live_pump_ms(150);
      mb_host_view_control(sv->vid, 12, 0);
      live_script(sv, 15, "invarHost.post('after-click-stop '+location.pathname)");
      if (!live_wait_word_any(sv, APP_WORD "after-click-stop /stay", 1)) ok = 0;
      g_atomic_int_set(&server->release, 1);
      live_pump_ms(25);
      // 1b. load() + stop_loading
      g_atomic_int_set(&server->release, 0);
      snprintf(url, sizeof url, "http://127.0.0.1:%d/slow-never", port);
      live_load_url(sv, url);
      live_script(sv, 15, "invarHost.post('after-load-stop '+location.pathname)");
      live_pump_ms(150);
      mb_host_view_control(sv->vid, 12, 0);
      if (!live_wait_word_any(sv, APP_WORD "after-load-stop /stay", 1)) ok = 0;
      g_atomic_int_set(&server->release, 1);
      live_pump_ms(25);
      // 2a. <a download> click
      live_script(sv, 1, "document.getElementById('dllink').click()");
      live_pump_ms(150);
      live_script(sv, 15, "invarHost.post('after-dl-link '+location.pathname)");
      if (!live_wait_word_any(sv, APP_WORD "after-dl-link /stay", 1)) ok = 0;
      // 2b. load() Content-Disposition: attachment
      snprintf(url, sizeof url, "http://127.0.0.1:%d/dl", port);
      live_load_url(sv, url);
      live_script(sv, 15, "invarHost.post('after-dl-load '+location.pathname)");
      if (!live_wait_word_any(sv, APP_WORD "after-dl-load /stay", 1)) ok = 0;
      // 3. HTTP 204
      snprintf(url, sizeof url, "http://127.0.0.1:%d/empty204", port);
      live_load_url(sv, url);
      live_script(sv, 15, "invarHost.post('after-204 '+location.pathname)");
      if (!live_wait_word_any(sv, APP_WORD "after-204 /stay", 1)) ok = 0;
      // 4. Connection refused
      snprintf(url, sizeof url, "http://127.0.0.1:%d/down", closed_port);
      live_load_url(sv, url);
      live_script(sv, 15, "invarHost.post('after-refused '+location.pathname)");
      if (!live_wait_word_any(sv, APP_WORD "after-refused /stay", 1)) ok = 0;
      // 5. Same-document fragment load("...#part")
      snprintf(url, sizeof url, "http://127.0.0.1:%d/stay#part", port);
      live_load_url(sv, url);
      live_script(sv, 15, "invarHost.post('after-hash '+location.pathname+location.hash)");
      if (!live_wait_word_any(sv, APP_WORD "after-hash /stay#part", 1)) ok = 0;
      // 6. SPA pushState + go_back / go_forward
      live_script(sv, 15, "history.pushState({},'','/stay-spa');invarHost.post('spa-pushed '+location.pathname)");
      if (!live_wait_word_any(sv, APP_WORD "spa-pushed /stay-spa", 1)) ok = 0;
      mb_host_view_control(sv->vid, 5, 0);
      live_script(sv, 15, "invarHost.post('after-spa-back '+location.pathname+location.hash)");
      if (!live_wait_word_any(sv, APP_WORD "after-spa-back /stay#part", 1)) ok = 0;
      mb_host_view_control(sv->vid, 6, 0);
      live_script(sv, 15, "invarHost.post('after-spa-fwd '+location.pathname)");
      if (!live_wait_word_any(sv, APP_WORD "after-spa-fwd /stay-spa", 1)) ok = 0;
      // 7a. load() blocked by leave_zones
      live_load_url(sv, "http://blocked.zone.example/out");
      live_script(sv, 15, "invarHost.post('after-zone-load '+location.pathname)");
      if (!live_wait_word_any(sv, APP_WORD "after-zone-load /stay-spa", 1) ||
          live_said(sv, "\"leave\":\"http://blocked.zone.example/out\"") < 1) ok = 0;
      // 7b. link click blocked by leave_zones
      live_script(sv, 1, "document.getElementById('zonelink').click()");
      live_script(sv, 15, "invarHost.post('after-zone-click '+location.pathname)");
      if (!live_wait_word_any(sv, APP_WORD "after-zone-click /stay-spa", 1)) ok = 0;
      // 8. reload()
      mb_host_view_control(sv->vid, 7, 0);
      live_script(sv, 15, "invarHost.post('after-reload '+location.pathname)");
      if (!live_wait_word_any(sv, APP_WORD "after-reload /stay-spa", 1)) ok = 0;
      // 9. A load still waited for, then a step within the page on screen (WebKit goes on with the load, which fails),
      // then a place in it (the load is dropped): the page stays, and takes the scripts.
      char slow[256];
      snprintf(slow, sizeof slow, "http://127.0.0.1:%d/slow-never", port);
      live_script(sv, 15, "window.old=1;history.pushState({},'','/stay-late');invarHost.post('late-pushed '+location.pathname)");
      if (!live_wait_word_any(sv, APP_WORD "late-pushed /stay-late", 1)) ok = 0;
      g_atomic_int_set(&server->release, 0);
      live_load_url(sv, slow);
      live_pump_ms(400);
      mb_host_view_control(sv->vid, 5, 0);
      live_script(sv, 15, "invarHost.post('after-late-back '+location.pathname+' '+window.old)");
      live_pump_ms(400);
      g_atomic_int_set(&server->release, 1);
      if (!live_wait_word_any(sv, APP_WORD "after-late-back /stay-spa 1", 1)) ok = 0;
      g_atomic_int_set(&server->release, 0);
      live_load_url(sv, slow);
      live_pump_ms(400);
      snprintf(url, sizeof url, "http://127.0.0.1:%d/stay-spa#late", port);
      live_load_url(sv, url);
      live_script(sv, 15, "invarHost.post('after-late-part '+location.hash+' '+window.old)");
      if (!live_wait_word_any(sv, APP_WORD "after-late-part #late 1", 1)) ok = 0;
      // 10. A load still waited for, then a reload: the script is the page's loaded again, never the one's that goes.
      live_load_url(sv, slow);
      live_pump_ms(400);
      mb_host_view_control(sv->vid, 7, 0);
      live_script(sv, 15, "invarHost.post('after-late-reload '+location.pathname+' '+window.old)");
      g_atomic_int_set(&server->release, 1);
      if (!live_wait_word_any(sv, APP_WORD "after-late-reload /stay-spa undefined", 1)) ok = 0;
      // 11. A page that asks before it is left is never let where the app answers its dialogs: it stays.
      live_script(sv, 1, "addEventListener('beforeunload',e=>{e.preventDefault();e.returnValue='x'})");
      live_pump_ms(50);
      snprintf(url, sizeof url, "http://127.0.0.1:%d/slow-cross?asked", port);
      live_load_url(sv, url);
      live_script(sv, 15, "invarHost.post('after-asked '+location.pathname)");
      if (!live_wait_word_any(sv, APP_WORD "after-asked /stay-spa", 1)) ok = 0;
    }
    if (sv) mb_host_view_close(sv->vid);
  }

  // Preload-only without isolated_bridge
  {
    char *oarg = g_strdup_printf(
        "http://127.0.0.1:%d/stay\n{\"bridge\":true,\"isolated_preload_b64\":\"" HB_ISOLATED_ONLY_B64 "\"}", port);
    void *oraw = NULL;
    int32_t ovid = mb_host_view_open(5, make_u16_str(oarg, &oraw));
    g_free(oraw);
    g_free(oarg);
    View *ov = ovid > 0 ? find(ovid) : NULL;
    if (ov) mb_host_view_place(ovid, 0, 0, 480, 360, 0, 0, 480, 360, 0, 0, 0, 0, 1);
    if (!ov || !live_wait_word_any(ov, PAGE_WORD "page stay", 1)) {
      ok = 0;
    } else {
      char url[256];
      snprintf(url, sizeof url, "http://127.0.0.1:%d/stay#p2", port);
      live_load_url(ov, url);
      live_script(ov, 15, "document.body.dataset.isoOnly=window.__isoOnly+':'+location.hash");
      live_script(ov, 1, "(()=>{let n=0,t=setInterval(()=>{if(document.body.dataset.isoOnly||++n>400){clearInterval(t);invarHost.post('only '+document.body.dataset.isoOnly)}},25)})()");
      if (!live_wait_word_any(ov, PAGE_WORD "only ok:#p2", 1)) ok = 0;
    }
    if (ov) mb_host_view_close(ov->vid);
  }

  // Cross-site slow navigation: outgoing document's pagehide post must never flush onto old page.
  {
    char *harg = g_strdup_printf(
        "http://127.0.0.1:%d/hide-origin?i=0\n{\"isolated_bridge\":true,\"isolated_preload_b64\":\""
        HB_ISOLATED_PAGEHIDE_B64 "\"}",
        port);
    void *hraw = NULL;
    int32_t hvid = mb_host_view_open(5, make_u16_str(harg, &hraw));
    g_free(hraw);
    g_free(harg);
    View *hv = hvid > 0 ? find(hvid) : NULL;
    if (hv) mb_host_view_place(hvid, 0, 0, 480, 360, 0, 0, 480, 360, 0, 0, 0, 0, 1);
    if (!hv || !live_wait_word_any(hv, APP_WORD "show 127.0.0.1/hide-origin false", 1)) {
      printf("isolated pagehide: FAIL (open /hide-origin)\n");
      ok = 0;
    } else {
      for (int i = 0; i < 10 && ok; i++) {
        const char *from_host = (i % 2 == 0) ? "127.0.0.1" : "localhost";
        const char *to_host = (i % 2 == 0) ? "localhost" : "127.0.0.1";
        char url[256], js[256], ok_word[128], bad_word[128], bye_word[128];
        snprintf(url, sizeof url, "http://%s:%d/slow-cross?i=%d", to_host, port, i);
        snprintf(js, sizeof js, "invarHost.post('landed %d '+location.hostname)", i);
        snprintf(ok_word, sizeof ok_word, APP_WORD "landed %d %s\"", i, to_host);
        snprintf(bad_word, sizeof bad_word, APP_WORD "landed %d %s\"", i, from_host);
        snprintf(bye_word, sizeof bye_word, APP_WORD "bye %s/", from_host);
        live_load_url(hv, url);
        live_script(hv, 15, js);
        // (the outgoing page's word is another process's: it may come after the next page's)
        if (!live_wait_word_any(hv, ok_word, 1) || !live_wait_word_any(hv, bye_word, i / 2 + 1) ||
            live_said(hv, bad_word) != 0 || live_said(hv, ok_word) != 1) {
          printf("isolated pagehide: FAIL at iter %d (ok=%d bad=%d bye=%d)\n", i, live_said(hv, ok_word),
                 live_said(hv, bad_word), live_said(hv, bye_word));
          ok = 0;
        }
      }
    }
    if (hv) mb_host_view_close(hv->vid);
  }
  gtk_window_destroy(GTK_WINDOW(win));
  printf("live isolated browser: %s\n", ok ? "ok" : "FAIL");
  return ok;
#undef PAGE_WORD
#undef APP_WORD
}

static int live_host_bridge(void) {
  LiveAddressServer s = {.fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0)};
  struct sockaddr_in a = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
  socklen_t al = sizeof a;
  if (s.fd < 0 || bind(s.fd, (struct sockaddr *)&a, sizeof a) || listen(s.fd, 16) ||
      getsockname(s.fd, (struct sockaddr *)&a, &al)) {
    printf("live host bridge: FAIL (no loopback server: %s)\n", strerror(errno));
    return 0;
  }
  GThread *thread = g_thread_new("live-bridge", live_address_serve, &s);
  char *arg = g_strdup_printf("http://127.0.0.1:%d/one\n{\"bridge\":true,\"preload_b64\":\"" HB_PRELOAD_B64 "\"}",
                              ntohs(a.sin_port));
  void *raw = NULL;
  int32_t vid = mb_host_view_open(5, make_u16_str(arg, &raw));
  g_free(raw);
  g_free(arg);
  View *v = vid > 0 ? find(vid) : NULL;
  if (!v) printf("live host bridge: the browser was refused\n");
  if (v) mb_host_view_place(vid, 0, 0, 480, 360, 0, 0, 480, 360, 0, 0, 0, 0, 1);
  guint tick = g_timeout_add(50, live_tick, NULL);
  gint64 t0 = g_get_monotonic_time();
#define JS(code) wk.webkit_web_view_evaluate_javascript(v->web, code, -1, NULL, NULL, NULL, NULL, NULL)
  // (its page there, by its preload's own word)
  while (v && !live_said(v, "kept there") && g_get_monotonic_time() - t0 < 10 * (gint64)G_USEC_PER_SEC) {
    if (v->web) JS("location.pathname=='/one'&&document.readyState=='complete'&&__keep('there')");
    g_main_context_iteration(NULL, TRUE);
  }
  if (v && v->web) JS(hb_page_js);
#undef JS
  while (v && !live_said(v, "kept unheard") && !live_said(v, "kept heard") &&
         g_get_monotonic_time() - t0 < 20 * (gint64)G_USEC_PER_SEC)
    g_main_context_iteration(NULL, TRUE);
  int ok = v && live_said(v, "kept one") == 1 && live_said(v, "kept two") == 1 && live_said(v, "kept unheard") == 1;
  for (GList *l = !ok && v ? v->said.head : NULL; l; l = l->next) printf("live host bridge: %s\n", (char *)l->data);
  if (v) mb_host_view_close(vid);
  if (!live_isolated(&s, ntohs(a.sin_port))) ok = 0;
  g_source_remove(tick);
  shutdown(s.fd, SHUT_RDWR);
  g_thread_join(thread);
  close(s.fd);
  printf("live host bridge: %s\n", ok ? "ok" : "FAIL");
  return ok;
}

// What the page of live_page_tap (media_tap_page.h) last said of itself, waited for till it has `all` of it, 15 s at most.
static int live_tap_until(View *v, int n, int all) {
  for (gint64 t0 = g_get_monotonic_time(); (n & all) != all && g_get_monotonic_time() - t0 < 15 * (gint64)G_USEC_PER_SEC;) {
    while (g_main_context_iteration(NULL, FALSE)) {
    }
    while (!g_queue_is_empty(&v->said)) {
      char *e = g_queue_pop_head(&v->said);
      const char *at = strstr(e, "\"tap ");
      if (at) n = atoi(at + 5);
      g_free(e);
    }
    g_usleep(5000);
  }
  return n;
}
// A page's `media_needs_tap` (NativeView::page) in a real WebKitGTK: an <audio>, a <video> with sound and Web Audio are
// all held back before a press, with the setting and without it (WebKitGTK's own default). A <video> may begin and be
// paused again, some ms of it played (some 4 in 100 of them on a busy machine): with the setting nothing of that is heard,
// the web view muted till a person's press. The press is not a real one here: the host is told of one, and what it runs in
// a page counts as one in WebKit, its handler run so starting them (where anything can sound: else said, and the holding
// back asked alone).
static int live_page_tap(void) {
  static const char *const said[] = {"no settings", "media_needs_tap true"};
  int ok = 1;
  void *lib = dlopen("libwebkitgtk-6.0.so.4", RTLD_LAZY | RTLD_LOCAL);
  gboolean (*is_muted)(void *) = (gboolean(*)(void *))dlsym(lib, "webkit_web_view_get_is_muted");
  for (int k = 0; k < 2; k++) {
    void *raw = NULL;
    char *arg = g_strconcat(k ? "{\"media_needs_tap\":true}\n" : "", MEDIA_TAP_PAGE, NULL);
    int32_t vid = mb_host_view_open(k ? 7 : 2, make_u16_str(arg, &raw));
    g_free(raw);
    g_free(arg);
    View *v = vid > 0 ? find(vid) : NULL;
    if (!v || v->kind != 2 || v->needs_tap != k || strcmp(v->html, MEDIA_TAP_PAGE) != 0) {
      printf("live page tap: FAIL (%s: not opened as it was asked)\n", said[k]);
      return 0;
    }
    mb_host_view_place(vid, 0, 0, 480, 360, 0, 0, 480, 360, 0, 0, 0, 0, 1);
    int before = live_tap_until(v, 0, TAP_REFUSED);
    if ((before & TAP_REFUSED) != TAP_REFUSED || (before & (TAP_AUDIO_SOUNDS | TAP_WEB_AUDIO_RUNS))) ok = 0;
    int quiet = is_muted(v->web);
    page_pressed(v);
    if (quiet != k || is_muted(v->web)) ok = 0;
    wk.webkit_web_view_evaluate_javascript(v->web, "on(128);go()", -1, NULL, NULL, NULL, NULL, NULL);
    int after = live_tap_until(v, before, TAP_PRESSED | TAP_SOUNDS);
    if (!(after & TAP_PRESSED)) ok = 0;
    printf("live page tap: %s: %d before a press (muted %d), %d after it%s\n", said[k], before, quiet, after,
           (after & TAP_SOUNDS) == TAP_SOUNDS ? "" : " (not all of it sounds here)");
    mb_host_view_close(vid);
  }
  printf("live page tap: %s\n", ok ? "ok" : "FAIL");
  return ok;
}

// One call on a bus, answered within 5 s; NULL where it is not.
static GVariant *live_bus_call(GDBusConnection *bus, const char *to, const char *at, const char *iface, const char *what,
                               GVariant *args, const char *type) {
  return g_dbus_connection_call_sync(bus, to, at, iface, what, args, type ? G_VARIANT_TYPE(type) : NULL,
                                     G_DBUS_CALL_FLAGS_NONE, 5000, NULL, NULL);
}
// The push button `name` in what is under `to`'s `at` on the accessibility bus, pressed as a screen reader does it (NULL:
// all of it looked through, none pressed).
static int live_reader_press_in(GDBusConnection *bus, const char *to, const char *at, const char *name, int deep) {
  GVariant *r = live_bus_call(bus, to, at, "org.freedesktop.DBus.Properties", "Get",
                              g_variant_new("(ss)", "org.a11y.atspi.Accessible", "Name"), "(v)");
  char *own = NULL;
  if (r) {
    GVariant *in;
    g_variant_get(r, "(v)", &in);
    if (g_variant_is_of_type(in, G_VARIANT_TYPE_STRING)) own = g_variant_dup_string(in, NULL);
    g_variant_unref(in);
    g_variant_unref(r);
  }
  int done = 0;
  if (name && !g_strcmp0(own, name) &&
      (r = live_bus_call(bus, to, at, "org.a11y.atspi.Action", "DoAction", g_variant_new("(i)", 0), "(b)"))) {
    gboolean yes = FALSE;
    g_variant_get(r, "(b)", &yes);
    g_variant_unref(r);
    done = yes;
  }
  g_free(own);
  // (a child at a time, as libatspi asks: of GetChildren GTK 4.14 gives its own stand-in for a web page, not the page)
  // GTK can return the same window at all 64 indices. Still ask each index, but walk each child once per
  // parent on this visit. A D-Bus name has no slash and an object path starts with one.
  GHashTable *children = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
  for (int i = 0; !done && deep < 20 && i < 64; i++) {
    const char *n, *p;
    if (!(r = live_bus_call(bus, to, at, "org.a11y.atspi.Accessible", "GetChildAtIndex", g_variant_new("(i)", i), "((so))"))) break;
    g_variant_get(r, "((&s&o))", &n, &p);
    int none = !*n || g_str_has_suffix(p, "/null");
    if (!none && g_hash_table_add(children, g_strconcat(n, p, NULL)))
      done = live_reader_press_in(bus, n, p, name, deep + 1);
    g_variant_unref(r);
    if (none) break;
  }
  g_hash_table_unref(children);
  return done;
}
typedef struct {
  const char *name;
  int go;    // the page is there: its button to be pressed
  int done;  // 0 not yet, 1 pressed, -1 not to be had
} LiveReader;
// (a thread's: GTK's part of the tree is answered by this process's own main loop)
static gpointer live_reader_thread(gpointer data) {
  LiveReader *l = data;
  GDBusConnection *session = g_bus_get_sync(G_BUS_TYPE_SESSION, NULL, NULL), *bus = NULL;
  GVariant *r = session ? live_bus_call(session, "org.a11y.Bus", "/org/a11y/bus", "org.a11y.Bus", "GetAddress", NULL, "(s)") : NULL;
  if (r) {
    const char *address;
    g_variant_get(r, "(&s)", &address);
    bus = g_dbus_connection_new_for_address_sync(
        address, G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_CLIENT | G_DBUS_CONNECTION_FLAGS_MESSAGE_BUS_CONNECTION, NULL, NULL, NULL);
    g_variant_unref(r);
  }
  // (it reads all the while, from before the web view is there, as one that is running does: GTK 4.14 takes a page into
  // its tree only where the web view was asked about before the page came, never after)
  int done = 0;
  for (gint64 end = 0; bus && !done && (!end || g_get_monotonic_time() < end);) {
    int go = g_atomic_int_get(&l->go);
    if (go && !end) end = g_get_monotonic_time() + 15 * G_USEC_PER_SEC;  // (a page's tree comes some time after the page)
    done = live_reader_press_in(bus, "org.a11y.atspi.Registry", "/org/a11y/atspi/accessible/root", go ? l->name : NULL, 0);
    if (!done) g_usleep(20000);
  }
  if (bus) g_object_unref(bus);
  if (session) g_object_unref(session);
  g_atomic_int_set(&l->done, done ? 1 : -1);
  return NULL;
}
// A page that needs a tap to sound (`media_needs_tap`), pressed by a screen reader: over the accessibility bus, straight
// to the page's process, with no event of GTK's; heard from then on. Pressed by a script (its click(), a label's passed
// on, events it makes; begun by the host, so that WebKit lets what it starts play), it is as silent as before.
static int live_page_tap_by_reader(gboolean (*is_muted)(void *)) {
  int ok = 1;
  for (int reader = 0; reader < 2; reader++) {
    LiveReader l = {.name = "tap"};
    GThread *t = reader ? g_thread_new("reader", live_reader_thread, &l) : NULL;
    for (gint64 end = g_get_monotonic_time() + G_USEC_PER_SEC; t && g_get_monotonic_time() < end; g_usleep(2000))
      g_main_context_iteration(NULL, FALSE);
    void *raw = NULL;
    char *arg = g_strconcat("{\"media_needs_tap\":true}\n", MEDIA_TAP_PAGE, reader ? "" : "<label id=l for=b>l</label>", NULL);
    int32_t vid = mb_host_view_open(7, make_u16_str(arg, &raw));
    g_free(raw);
    g_free(arg);
    View *v = vid > 0 ? find(vid) : NULL;
    if (!v) return 0;  // (the process ends with it, a reader too)
    mb_host_view_place(vid, 0, 0, 480, 360, 0, 0, 480, 360, 0, 0, 0, 0, 1);
    int before = live_tap_until(v, 0, TAP_REFUSED);
    if ((before & TAP_REFUSED) != TAP_REFUSED || !is_muted(v->web) || v->has_input) ok = 0;
    int after, pressed = 1;
    if (reader) {
      g_atomic_int_set(&l.go, 1);
      while (!g_atomic_int_get(&l.done)) {
        g_main_context_iteration(NULL, FALSE);
        g_usleep(2000);
      }
      g_thread_join(t);
      pressed = l.done > 0;
      after = live_tap_until(v, before, TAP_SOUNDS);
      if (!pressed || is_muted(v->web) || !v->has_input) ok = 0;
    } else {
      // (its last word sent after whatever its presses sent)
      wk.webkit_web_view_evaluate_javascript(
          v->web,
          "for(const t of ['pointerdown','mousedown','mouseup','click'])b.dispatchEvent(new MouseEvent(t,{bubbles:true}));"
          "b.click();l.click();setTimeout(()=>{b.click();l.click();on(256)})", -1, NULL, NULL, NULL, NULL, NULL);
      after = live_tap_until(v, before, TAP_PRESSED | 256);
      if (!(after & 256) || !is_muted(v->web) || v->has_input) ok = 0;
    }
    printf("live page tap: %s: %d before, %d after it, muted %d, a person's %d%s\n",
           reader ? "a screen reader's press" : "a script's presses", before, after, is_muted(v->web), v->has_input,
           pressed ? "" : " (its button not found on the accessibility bus)");
    mb_host_view_close(vid);
  }
  printf("live page tap by a screen reader: %s\n", ok ? "ok" : "FAIL");
  return ok;
}
// In a process of its own: a session bus of its own, whose accessibility bus GTK and WebKitGTK find as they start.
static int live_reader_run(void) {
  const char *want = getenv("INVAR_LIVE_WEBKIT_PROBE"), *x11 = getenv("DISPLAY"), *wl = getenv("WAYLAND_DISPLAY");
  int must = want && !strcmp(want, "1");
  const char *no = !(x11 && *x11) && !(wl && *wl)                                             ? "no display"
                   : access("/usr/share/dbus-1/services/org.a11y.Bus.service", R_OK) != 0 ? "no at-spi2-core"
                                                                                              : NULL;
  void *lib = no ? NULL : dlopen("libwebkitgtk-6.0.so.4", RTLD_LAZY | RTLD_LOCAL);
  if (!no && !lib) no = "no libwebkitgtk-6.0.so.4";
  if (no) {
    printf("live page tap by a screen reader: skipped (%s)%s\n", no, must ? ": INVAR_LIVE_WEBKIT_PROBE=1 wants it run" : "");
    return must ? LIVE_FAIL : LIVE_SKIP;
  }
  GTestDBus *dbus = g_test_dbus_new(G_TEST_DBUS_NONE);
  g_test_dbus_add_service_dir(dbus, "/usr/share/dbus-1/services");
  char *shown[2] = {g_strdup(x11), g_strdup(wl)};  // (GTestDBus takes the display out of the environment)
  g_test_dbus_up(dbus);
  if (shown[0]) g_setenv("DISPLAY", shown[0], TRUE);
  if (shown[1]) g_setenv("WAYLAND_DISPLAY", shown[1], TRUE);
  g_free(shown[0]);
  g_free(shown[1]);
  // (as a screen reader does as it starts: WebKitGTK gives its pages to the bus only where this is on as it begins)
  GDBusConnection *session = g_bus_get_sync(G_BUS_TYPE_SESSION, NULL, NULL);
  GVariant *on = session ? live_bus_call(session, "org.a11y.Bus", "/org/a11y/bus", "org.freedesktop.DBus.Properties", "Set",
                                         g_variant_new("(ssv)", "org.a11y.Status", "IsEnabled", g_variant_new_boolean(TRUE)), NULL)
                         : NULL;
  if (on) g_variant_unref(on);
  if (session) g_object_unref(session);
  g_setenv("GTK_A11Y", "atspi", TRUE);
  // (with a session bus WebKitGTK's sandbox runs a proxy of it, which needs user namespaces: a CI runner has none)
  g_setenv("WEBKIT_DISABLE_SANDBOX_THIS_IS_DANGEROUS", "1", TRUE);
  int ok = 0;
  if (gtk_init_check() && wk_here()) {
    GtkWidget *win = gtk_window_new(), *fixed = gtk_fixed_new();
    gtk_window_set_default_size(GTK_WINDOW(win), 480, 360);
    gtk_window_set_child(GTK_WINDOW(win), fixed);
    gtk_window_present(GTK_WINDOW(win));
    live_under = fixed;
    ok = live_page_tap_by_reader((gboolean(*)(void *))dlsym(lib, "webkit_web_view_get_is_muted"));
    live_under = NULL;
    gtk_window_destroy(GTK_WINDOW(win));
  } else {
    printf("live page tap by a screen reader: FAIL (GTK or WebKitGTK could not start)\n");
  }
  g_test_dbus_stop(dbus);  // (not _down: it waits for GTK to let go of the bus, which it never does)
  return ok ? LIVE_PASS : LIVE_FAIL;
}

static int live_probe_run(void) {
  const char *want = getenv("INVAR_LIVE_WEBKIT_PROBE");
  int must = want && !strcmp(want, "1");
#define LIVE_SKIP_BECAUSE(...)                                       \
  do {                                                               \
    printf("live unbridged webkit probe: skipped (" __VA_ARGS__);    \
    printf(")%s\n", must ? ": INVAR_LIVE_WEBKIT_PROBE=1 wants it run" : ""); \
    fflush(stdout);                                                  \
    return must ? LIVE_FAIL : LIVE_SKIP;                             \
  } while (0)
  void *probe = dlopen("libwebkitgtk-6.0.so.4", RTLD_LAZY | RTLD_LOCAL);
  if (!probe) LIVE_SKIP_BECAUSE("no libwebkitgtk-6.0.so.4");
  dlclose(probe);
  const char *x11 = getenv("DISPLAY"), *wl = getenv("WAYLAND_DISPLAY");
  if (!(x11 && *x11) && !(wl && *wl)) LIVE_SKIP_BECAUSE("no display: neither DISPLAY nor WAYLAND_DISPLAY");
  if (!gtk_init_check()) LIVE_SKIP_BECAUSE("no display GTK can open");
  // (the bridged site's network as the system's with no proxy of the environment's: its connections reach loopback
  // straight, so the control can see them; the unbridged one's is its own whatever this says)
  const char *proxies[] = {"http_proxy", "https_proxy", "all_proxy", "HTTP_PROXY", "HTTPS_PROXY", "ALL_PROXY", "no_proxy",
                           "NO_PROXY"};
  for (size_t i = 0; i < sizeof proxies / sizeof *proxies; i++) unsetenv(proxies[i]);
  if (!wk_here()) LIVE_SKIP_BECAUSE("WebKitGTK 6.0 here but not loadable as linux_views.c needs it");
  if (!wk_proxy_settings_new || !wk_proxy_settings_free || !wk_session_set_proxy_settings)
    LIVE_SKIP_BECAUSE("this WebKitGTK has no network proxy settings: unbridged sites are refused");
#undef LIVE_SKIP_BECAUSE
  GtkWidget *win = gtk_window_new();
  GtkWidget *fixed = gtk_fixed_new();
  gtk_window_set_default_size(GTK_WINDOW(win), 480, 360);
  gtk_window_set_child(GTK_WINDOW(win), fixed);
  gtk_window_present(GTK_WINDOW(win));
  live_under = fixed;
  // 1. a bridged site (the views' shared network) reaches the listener, or the probe sees nothing: its preconnects
  // alone, then the full page. 2. an unbridged one, the same two pages: not one connection, its own script, blob: and
  // about:srcdoc all working
  static const struct {
    const char *label, *arg;
    int full, bridged;
  } phases[] = {{"control preconnect-only (bridged=true)", "/\n{\"bridged\":true}", 0, 1},
                {"control full (bridged=true)", "/\n{\"bridged\":true}", 1, 1},
                {"unbridged preconnect-only (bridged=false)", "/\n{\"bridged\":false}", 0, 0},
                {"unbridged full (bridged=false)", "/\n{\"bridged\":false}", 1, 0}};
  int ok = 1;
  for (size_t i = 0; i < sizeof phases / sizeof *phases; i++) {
    LiveListener l;
    if (!live_listen(&l)) {
      printf("live unbridged webkit probe: FAIL (no loopback listener: %s)\n", strerror(errno));
      return LIVE_FAIL;
    }
    char *report = NULL;
    int opened = live_run_site(phases[i].arg, l.port, phases[i].full, phases[i].bridged ? 3000 : 4000, &report);
    // (stopped first: a connection just accepted, or one whose first line is still being read, counted before it is read)
    live_stop_listener(&l);
    int conns = g_atomic_int_get(&l.conns), reqs = g_atomic_int_get(&l.http_reqs), lerr = g_atomic_int_get(&l.listen_err);
    printf("live unbridged webkit probe: %s port %d opened=%d report=%s egress_conns=%d http_reqs=%d listen_err=%d\n",
           phases[i].label, l.port, opened, report ? report : "(none)", conns, reqs, lerr);
    printf("%s", l.lines->str);
    // (a listener that failed may have stopped counting: never 0 connections taken for an unbridged pass)
    if (lerr) printf("live unbridged webkit probe: FAIL (the listener failed: its counts cannot be trusted)\n"), ok = 0;
    if (!opened) printf("live unbridged webkit probe: FAIL (the site was refused)\n"), ok = 0;
    if (phases[i].bridged && conns < 1)
      printf("live unbridged webkit probe: FAIL (the control reached no listener: the probe cannot see egress)\n"), ok = 0;
    // (the full page reaches it more than its preconnects do: with real requests, each of which is a request line)
    if (phases[i].bridged && phases[i].full && (conns < 2 || reqs < 1))
      printf("live unbridged webkit probe: FAIL (the full control made egress_conns %d http_reqs %d, want >= 2 and >= 1)\n",
             conns, reqs),
          ok = 0;
    if (!phases[i].bridged && (conns != 0 || reqs != 0))
      printf("live unbridged webkit probe: FAIL (egress_conns %d http_reqs %d, want 0 and 0)\n", conns, reqs), ok = 0;
    if (!report || strcmp(report, "js=1&blob=1&blobframe=1&srcdoc=1"))
      printf("live unbridged webkit probe: FAIL (its own script, blob: and about:srcdoc must all run)\n"), ok = 0;
    live_free_listener(&l);
    g_free(report);
  }
  if (!live_page_sound(win)) ok = 0;
  if (!live_reload_past_cache()) ok = 0;
  if (!live_browser_address()) ok = 0;
  if (!live_host_bridge()) ok = 0;
  if (!live_page_tap()) ok = 0;
  live_under = NULL;
  gtk_window_destroy(GTK_WINDOW(win));
  printf("live unbridged webkit probe: %s\n", ok ? "ok" : "FAILED");
  return ok ? LIVE_PASS : LIVE_FAIL;
}

// (its output flushed whichever way it ends: the child leaves by _exit, which flushes nothing)
static int live_probe_child(int (*run)(void)) {
  int r = run();
  fflush(stdout);
  return r;
}

// Run in a child (nothing of WebKit's or GTK's left in this process): 0 where it passed or was skipped, else 1.
static int live_probe_in_child(int (*run)(void)) {
  const char *want = getenv("INVAR_LIVE_WEBKIT_PROBE");
  if (want && !strcmp(want, "0")) {
    printf("live unbridged webkit probe: skipped (INVAR_LIVE_WEBKIT_PROBE=0)\n");
    return 0;
  }
  fflush(stdout);
  pid_t pid = fork();
  if (pid < 0) {
    printf("live unbridged webkit probe: FAIL (fork: %s)\n", strerror(errno));
    return 1;
  }
  if (pid == 0) {
    int r = live_probe_child(run);
    fflush(stdout);
    _exit(r);
  }
  int status = 0;
  pid_t w;
  while ((w = waitpid(pid, &status, 0)) < 0 && errno == EINTR) {
  }
  if (w != pid) {
    printf("live unbridged webkit probe: FAIL (waitpid: %s)\n", strerror(errno));
    return 1;
  }
  if (WIFEXITED(status) && (WEXITSTATUS(status) == LIVE_PASS || WEXITSTATUS(status) == LIVE_SKIP)) return 0;
  printf("live unbridged webkit probe: FAIL (child status %d)\n", status);
  return 1;
}
static int live_unbridged_webkit_probe(void) {
  return live_probe_in_child(live_probe_run) | live_probe_in_child(live_reader_run);
}

#endif
