// A browser's popups (`window_open`) on iOS's own WebKit, end to end on a simulator (scripts/test-ios-browser-popup.sh):
// browser_popup_test.h's steps, as apple_views_test.m runs them on macOS, in the real host's app. The host's views are
// compiled in here (what each said is read from them), the rest is the archive's. No screenshot: the lines it prints are
// the evidence, `POPUP PASS` last as it exits 0.
#import <UIKit/UIKit.h>
#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdio.h>
#include <sys/socket.h>
#include <unistd.h>
// (what of it iOS does not use: the archive's own build of it does not warn of it)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wunused-function"
#import "../native/apple_views.m"
#pragma clang diagnostic pop

void mb_host_run(moonbit_string_t title, mb_frame_fn frame, mb_pointer_fn pointer, mb_wheel_fn wheel, mb_key_fn key,
                 mb_text_fn text);
void mb_host_exit(int32_t code);

static int failed;
#define PT_CHECK(c)                                                       \
  do {                                                                    \
    if (!(c)) {                                                           \
      fprintf(stderr, "POPUP FAIL %s:%d: %s\n", __FILE__, __LINE__, #c);  \
      failed = 1;                                                         \
    }                                                                     \
  } while (0)

static moonbit_string_t mstr(const char *utf8) {
  NSString *s = @(utf8);
  moonbit_string_t m = moonbit_make_string_raw((int32_t)s.length);
  [s getCharacters:(unichar *)m range:NSMakeRange(0, s.length)];
  return m;
}

typedef int pt_socket;
static void pt_turn(void) {
  @autoreleasepool {
    CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.005, false);
  }
}
static double pt_now(void) { return CFAbsoluteTimeGetCurrent(); }
static void pt_show(int32_t vid, int on) {
  @autoreleasepool {
    mb_host_view_place(vid, 0, 100, 300, 300, 0, 100, 300, 300, 0, 0, 0, 0, on);
  }
}
static int32_t pt_open(const char *arg) {
  int32_t vid = 0;
  @autoreleasepool {
    vid = mb_host_view_open(5, mstr(arg));
  }
  if (vid > 0) pt_show(vid, 1);
  return vid;
}
static void pt_close(int32_t vid) {
  @autoreleasepool {
    mb_host_view_close(vid);
  }
}
static void pt_tell(int32_t vid, const char *js) {
  @autoreleasepool {
    mb_host_view_tell(vid, 1, mstr(js));
  }
}
static int pt_said(int32_t vid, const char *what) {
  int n = 0;
  @autoreleasepool {
    for (NSString *s in views[@(vid)].said)
      n += [[s stringByReplacingOccurrencesOfString:@"\\/" withString:@"/"] containsString:@(what)];
  }
  return n;
}
static int pt_there(int32_t vid) {
  @autoreleasepool {
    return views[@(vid)] != nil;
  }
}
static int pt_muted(int32_t vid) {
  @autoreleasepool {
    return views[@(vid)].userMuted && views[@(vid)].effectiveMuted;
  }
}
static void pt_mute(int32_t vid) { mb_host_view_control(vid, 41, 1); }
static void pt_press(int32_t vid) {
  @autoreleasepool {
    for (UIGestureRecognizer *g in views[@(vid)].box.gestureRecognizers)
      if ([g isKindOfClass:MBInputNote.class]) [g touchesBegan:[NSSet set] withEvent:[UIEvent new]];
  }
}
static void pt_own_preload(int32_t vid, const char *js) {
  @autoreleasepool {
    mb_host_view_tell(vid, 14, mstr(js));
  }
}
static void pt_load(int32_t vid, const char *url) { mb_host_view_site_load(vid, mstr(url)); }
static void pt_control(int32_t vid, int32_t op, double val) { mb_host_view_control(vid, op, val); }
static void pt_iso(int32_t vid, int op, const char *text) {
  @autoreleasepool {
    mb_host_view_tell(vid, op, mstr(text));
  }
}
static int pt_pending(int32_t vid) { return (int)views[@(vid)].isoScripts.count; }
static int pt_enabled(int32_t vid) { return views[@(vid)].isoScripts != nil; }
static void pt_drop(const char *partition) { mb_host_browser_drop_partition(mstr(partition)); }
#include "browser_popup_test.h"

static void *pt_conn(void *arg) {
  int c = (int)(intptr_t)arg, one = 1;
  struct timeval rt = {.tv_sec = 5, .tv_usec = 0};
  (void)setsockopt(c, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
  (void)setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, &rt, sizeof rt);
  pt_reply(c);
  close(c);
  return NULL;
}
static void *pt_serve(void *arg) {
  for (int c; (c = accept((int)(intptr_t)arg, NULL, NULL)) >= 0 || errno == EINTR || errno == ECONNABORTED;) {
    pthread_t t;
    if (c < 0 || pthread_create(&t, NULL, pt_conn, (void *)(intptr_t)c)) continue;
    pthread_detach(t);
  }
  return NULL;
}

static void run(void) {
  PT_CHECK(mb_host_browser_caps() & 32);
  int fd = socket(AF_INET, SOCK_STREAM, 0);
  struct sockaddr_in a = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
  socklen_t al = sizeof a;
  BOOL up = fd >= 0 && !bind(fd, (struct sockaddr *)&a, sizeof a) && !listen(fd, 16) &&
            !getsockname(fd, (struct sockaddr *)&a, &al);
  pthread_t t;
  up = up && !pthread_create(&t, NULL, pt_serve, (void *)(intptr_t)fd);
  PT_CHECK(up);
  if (up) {
    pthread_detach(t);
    mb_host_set_browser_popup(pt_app);
    pt_run(ntohs(a.sin_port));
    if (@available(iOS 14.0, *)) pt_isolated_run(ntohs(a.sin_port));
    mb_host_set_browser_popup(NULL);
  }
  fprintf(stderr, failed ? "POPUP FAILED\n" : "POPUP PASS\n");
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
  // (from a timer, never a block of the main queue's: the steps turn the run loop, which runs no other of its blocks
  // inside one)
  [NSTimer scheduledTimerWithTimeInterval:1 repeats:NO block:^(NSTimer *timer) {
    (void)timer;
    run();
  }];
}

int main(void) {
  mb_host_run(mstr("browser popup"), frame, on_pointer, on_wheel, on_key, on_text);
  return 0;
}
