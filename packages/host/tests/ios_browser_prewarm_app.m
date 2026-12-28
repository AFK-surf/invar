// End-to-end iOS Simulator host fixture for browser_prewarm (scripts/test-ios-browser-prewarm.sh):
// Uses only local 127.0.0.1 loopback HTML (no external network) to verify:
//   1. Persistent named partition takeover + failed first navigation leaves web.URL == nil & backList == 0
//   2. Persistent named partition takeover loads a local 200 OK page with clean history
//   3. Non-persistent named (ephemeral) partition refuses both prewarm creation and takeover
//   4. browser_drop_partition immediately invalidates a ready prewarmed WKWebView
// Prints `PREWARM PASS` and exits 0 on success.
#import <UIKit/UIKit.h>
#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wunused-function"
#import "../native/apple_views.m"
#pragma clang diagnostic pop

void mb_host_run(moonbit_string_t title, mb_frame_fn frame, mb_pointer_fn pointer, mb_wheel_fn wheel, mb_key_fn key,
                 mb_text_fn text);
void mb_host_exit(int32_t code);

static int failed;
#define PW_CHECK(c)                                                         \
  do {                                                                      \
    if (!(c)) {                                                             \
      fprintf(stderr, "PREWARM FAIL %s:%d: %s\n", __FILE__, __LINE__, #c);  \
      failed = 1;                                                           \
    }                                                                       \
  } while (0)

static moonbit_string_t mstr(const char *utf8) {
  NSString *s = @(utf8);
  moonbit_string_t m = moonbit_make_string_raw((int32_t)s.length);
  [s getCharacters:(unichar *)m range:NSMakeRange(0, s.length)];
  return m;
}

static void pw_turn(void) {
  @autoreleasepool {
    CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.01, false);
  }
}

static BOOL pw_wait(BOOL (^cond)(void), double timeout_sec) {
  double deadline = CFAbsoluteTimeGetCurrent() + timeout_sec;
  while (CFAbsoluteTimeGetCurrent() < deadline) {
    if (cond()) return YES;
    pw_turn();
  }
  return cond();
}

static void *pw_conn(void *arg) {
  int c = (int)(intptr_t)arg, one = 1;
  struct timeval rt = {.tv_sec = 5, .tv_usec = 0};
  (void)setsockopt(c, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
  (void)setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, &rt, sizeof rt);
  char buf[1024];
  (void)recv(c, buf, sizeof buf, 0);
  const char *body = "<!doctype html><html><head><title>prewarm-ok</title></head><body>ok</body></html>";
  char resp[512];
  int len = snprintf(resp, sizeof resp,
                     "HTTP/1.1 200 OK\r\nContent-Type: text/html; charset=utf-8\r\nContent-Length: %zu\r\n"
                     "Connection: close\r\n\r\n%s",
                     strlen(body), body);
  if (len > 0) (void)send(c, resp, (size_t)len, 0);
  close(c);
  return NULL;
}

static void *pw_serve(void *arg) {
  for (int c; (c = accept((int)(intptr_t)arg, NULL, NULL)) >= 0 || errno == EINTR || errno == ECONNABORTED;) {
    pthread_t t;
    if (c < 0 || pthread_create(&t, NULL, pw_conn, (void *)(intptr_t)c)) continue;
    pthread_detach(t);
  }
  return NULL;
}

static uint16_t pick_closed_port(void) {
  int fd = socket(AF_INET, SOCK_STREAM, 0);
  if (fd < 0) return 1;
  struct sockaddr_in a = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
  socklen_t al = sizeof a;
  uint16_t port = 1;
  if (!bind(fd, (struct sockaddr *)&a, sizeof a) && !getsockname(fd, (struct sockaddr *)&a, &al)) {
    port = ntohs(a.sin_port);
  }
  close(fd);
  return port;
}

static void run(void) {
  int fd = socket(AF_INET, SOCK_STREAM, 0);
  struct sockaddr_in a = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
  socklen_t al = sizeof a;
  BOOL up = fd >= 0 && !bind(fd, (struct sockaddr *)&a, sizeof a) && !listen(fd, 16) &&
            !getsockname(fd, (struct sockaddr *)&a, &al);
  pthread_t t;
  up = up && !pthread_create(&t, NULL, pw_serve, (void *)(intptr_t)fd);
  PW_CHECK(up);
  if (!up) {
    fprintf(stderr, "PREWARM FAILED\n");
    mb_host_exit(1);
    return;
  }
  pthread_detach(t);
  uint16_t ok_port = ntohs(a.sin_port);
  uint16_t closed_port = pick_closed_port();

  // 1a. Persistent named partition takeover + failed first navigation keeps web.URL == nil & backList == 0
  mb_host_browser_prewarm(mstr("app-default"), 1);
  PW_CHECK(pw_wait(^BOOL { return prewarm_web != nil; }, 5.0));
  WKWebView *warm1 = prewarm_web;
  PW_CHECK(warm1 != nil);
  PW_CHECK(warm1.URL == nil);
  PW_CHECK(!warm1.canGoBack);
  PW_CHECK(warm1.backForwardList.backList.count == 0);
  PW_CHECK([prewarm_partition isEqualToString:@"app-default"]);
  PW_CHECK(prewarm_persistent == YES);

  char arg_fail[256];
  snprintf(arg_fail, sizeof arg_fail,
           "http://127.0.0.1:%u/fail\n{\"partition\":\"app-default\",\"persistent\":true}", closed_port);
  int32_t v_fail = mb_host_view_open(5, mstr(arg_fail));
  PW_CHECK(v_fail > 0);
  mb_host_view_place(v_fail, 0, 0, 320, 480, 0, 0, 320, 480, 0, 0, 0, 0, 1);
  PW_CHECK(prewarm_web == nil);
  PW_CHECK(views[@(v_fail)].web == warm1);
  PW_CHECK(pw_wait(^BOOL { return views[@(v_fail)].pageErrorKind != 0; }, 10.0));
  PW_CHECK(views[@(v_fail)].web.URL == nil);
  PW_CHECK(views[@(v_fail)].committedURL.length == 0);
  PW_CHECK(!views[@(v_fail)].web.canGoBack);
  PW_CHECK(views[@(v_fail)].web.backForwardList.backList.count == 0);
  mb_host_view_close(v_fail);
  pw_turn();

  // 1b. Persistent named partition takeover loads local 200 OK page cleanly
  mb_host_browser_prewarm(mstr("app-default"), 1);
  PW_CHECK(pw_wait(^BOOL { return prewarm_web != nil; }, 5.0));
  WKWebView *warm2 = prewarm_web;
  PW_CHECK(warm2 != nil);
  char arg_ok[256];
  snprintf(arg_ok, sizeof arg_ok,
           "http://127.0.0.1:%u/ok\n{\"partition\":\"app-default\",\"persistent\":true}", ok_port);
  int32_t v_ok = mb_host_view_open(5, mstr(arg_ok));
  PW_CHECK(v_ok > 0);
  mb_host_view_place(v_ok, 0, 0, 320, 480, 0, 0, 320, 480, 0, 0, 0, 0, 1);
  PW_CHECK(prewarm_web == nil);
  PW_CHECK(views[@(v_ok)].web == warm2);
  PW_CHECK(pw_wait(^BOOL {
    MBNative *nv = views[@(v_ok)];
    return nv && nv.loaded && [nv.web.title isEqualToString:@"prewarm-ok"];
  }, 10.0));
  PW_CHECK(!views[@(v_ok)].web.canGoBack);
  PW_CHECK(views[@(v_ok)].web.backForwardList.backList.count == 0);
  mb_host_view_close(v_ok);
  pw_turn();

  // 2. Non-persistent named (ephemeral) partition refuses prewarm creation and takeover
  mb_host_browser_prewarm(mstr("ephemeral-a"), 0);
  for (int i = 0; i < 10; i++) pw_turn();
  PW_CHECK(prewarm_web == nil);
  PW_CHECK(!prewarm_scheduled);

  mb_host_browser_prewarm(mstr("app-default"), 1);
  PW_CHECK(pw_wait(^BOOL { return prewarm_web != nil; }, 5.0));
  WKWebView *warm3 = prewarm_web;
  WKWebsiteDataStore *warm3_store = warm3.configuration.websiteDataStore;
  char arg_eph[256];
  snprintf(arg_eph, sizeof arg_eph,
           "http://127.0.0.1:%u/ok\n{\"partition\":\"app-default\",\"persistent\":false}", ok_port);
  int32_t v_eph = mb_host_view_open(5, mstr(arg_eph));
  PW_CHECK(v_eph > 0);
  mb_host_view_place(v_eph, 0, 0, 320, 480, 0, 0, 320, 480, 0, 0, 0, 0, 1);
  PW_CHECK(views[@(v_eph)].web != warm3);
  PW_CHECK(views[@(v_eph)].web.configuration.websiteDataStore != warm3_store);
  mb_host_view_close(v_eph);
  mb_views_prewarm_release();
  pw_turn();

  // 3. browser_drop_partition immediately invalidates ready prewarmed WKWebView
  mb_host_browser_prewarm(mstr("acct-drop"), 1);
  PW_CHECK(pw_wait(^BOOL { return prewarm_web != nil; }, 5.0));
  WKWebView *warm4 = prewarm_web;
  PW_CHECK(warm4 != nil);
  mb_host_browser_drop_partition(mstr("acct-drop"));
  PW_CHECK(prewarm_web == nil);
  PW_CHECK(!prewarm_scheduled);
  char arg_drop[256];
  snprintf(arg_drop, sizeof arg_drop,
           "http://127.0.0.1:%u/ok\n{\"partition\":\"acct-drop\",\"persistent\":true}", ok_port);
  int32_t v_drop = mb_host_view_open(5, mstr(arg_drop));
  PW_CHECK(v_drop > 0);
  mb_host_view_place(v_drop, 0, 0, 320, 480, 0, 0, 320, 480, 0, 0, 0, 0, 1);
  PW_CHECK(views[@(v_drop)].web != warm4);
  mb_host_view_close(v_drop);
  pw_turn();

  fprintf(stderr, failed ? "PREWARM FAILED\n" : "PREWARM PASS\n");
  mb_host_exit(failed ? 1 : 0);
}

static void on_text(int32_t wid, int32_t kind, moonbit_string_t s, int32_t a, int32_t b) {
  (void)wid, (void)kind, (void)s, (void)a, (void)b;
}
static void on_key(int32_t wid, int32_t code, int32_t mods) { (void)wid, (void)code, (void)mods; }
static void on_pointer(int32_t wid, int32_t k, double x, double y, int32_t id) {
  (void)wid, (void)k, (void)x, (void)y, (void)id;
}
static void on_wheel(int32_t wid, double a, double b, double c, double d, int32_t e) {
  (void)wid, (void)a, (void)b, (void)c, (void)d, (void)e;
}
static void frame(int32_t wid, double w, double h, double scale, double at) {
  (void)wid, (void)w, (void)h, (void)scale, (void)at;
  static int frames;
  if (frames++ > 0) return;
  [NSTimer scheduledTimerWithTimeInterval:1 repeats:NO block:^(NSTimer *timer) {
    (void)timer;
    run();
  }];
}

int main(void) {
  mb_host_run(mstr("browser prewarm"), frame, on_pointer, on_wheel, on_key, on_text);
  return 0;
}
