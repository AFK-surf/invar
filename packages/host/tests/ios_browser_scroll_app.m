// A browser's native scroll callback (`on_scroll`) on iOS's own WebKit, end to end on a simulator
// (run via INVAR_IOS_TEST_SRC=packages/host/tests/ios_browser_scroll_app.m INVAR_IOS_TEST_NAME=BrowserScrollTest
//  INVAR_IOS_TEST_MARK=SCROLL bash scripts/test-ios-edit-menu.sh): prints `SCROLL PASS` on exit 0.
#import <UIKit/UIKit.h>
#include <arpa/inet.h>
#include <dlfcn.h>
#include <errno.h>
#include <mach/mach_time.h>
#include <math.h>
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
#define SC_CHECK(c)                                                       \
  do {                                                                    \
    if (!(c)) {                                                           \
      fprintf(stderr, "SCROLL FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); \
      failed = 1;                                                         \
    }                                                                     \
  } while (0)

static moonbit_string_t mstr(const char *utf8) {
  NSString *s = @(utf8);
  moonbit_string_t m = moonbit_make_string_raw((int32_t)s.length);
  [s getCharacters:(unichar *)m range:NSMakeRange(0, s.length)];
  return m;
}

static void spin_ms(double ms) {
  CFAbsoluteTime deadline = CFAbsoluteTimeGetCurrent() + ms / 1000.0;
  while (CFAbsoluteTimeGetCurrent() < deadline) {
    @autoreleasepool {
      CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.005, false);
    }
  }
}

static void *sc_conn(void *arg) {
  int c = (int)(intptr_t)arg, one = 1;
  struct timeval rt = {.tv_sec = 2, .tv_usec = 0};
  (void)setsockopt(c, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
  (void)setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, &rt, sizeof rt);
  char req[512];
  (void)recv(c, req, sizeof req, 0);
  static const char resp[] =
      "HTTP/1.1 200 OK\r\n"
      "Content-Type: text/html; charset=utf-8\r\n"
      "Connection: close\r\n"
      "Content-Length: 60\r\n\r\n"
      "<!doctype html><body style=\"margin:0;height:4000px\"></body>\n";
  (void)send(c, resp, sizeof resp - 1, 0);
  close(c);
  return NULL;
}

static void *sc_serve(void *arg) {
  for (int c; (c = accept((int)(intptr_t)arg, NULL, NULL)) >= 0 || errno == EINTR || errno == ECONNABORTED;) {
    pthread_t t;
    if (c < 0 || pthread_create(&t, NULL, sc_conn, (void *)(intptr_t)c)) continue;
    pthread_detach(t);
  }
  return NULL;
}

static NSArray<NSDictionary *> *scroll_events_of(MBNative *v) {
  NSMutableArray<NSDictionary *> *out = [NSMutableArray new];
  for (NSString *raw in v.said) {
    NSData *d = [raw dataUsingEncoding:NSUTF8StringEncoding];
    if (!d) continue;
    id obj = [NSJSONSerialization JSONObjectWithData:d options:0 error:nil];
    if ([obj isKindOfClass:NSDictionary.class] && [obj[@"scroll"] isKindOfClass:NSDictionary.class]) {
      [out addObject:obj[@"scroll"]];
    }
  }
  return out;
}

typedef CFTypeRef ScHid;
typedef ScHid (*ScHandFn)(CFAllocatorRef, uint64_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, double, double,
                          double, double, double, Boolean, Boolean, uint32_t);
typedef ScHid (*ScTipFn)(CFAllocatorRef, uint64_t, uint32_t, uint32_t, uint32_t, double, double, double, double, double,
                         double, double, double, double, double, Boolean, Boolean, uint32_t);
@interface UIApplication (ScFinger)
- (UIEvent *)_touchesEvent;
@end
@interface UIEvent (ScFinger)
- (void)_clearTouches;
- (void)_addTouch:(UITouch *)t forDelayedDelivery:(BOOL)d;
- (void)_setHIDEvent:(ScHid)e;
@end
@interface UITouch (ScFinger)
- (void)setWindow:(UIWindow *)w;
- (void)setView:(UIView *)v;
- (void)setTapCount:(NSUInteger)n;
- (void)setPhase:(UITouchPhase)p;
- (void)setTimestamp:(NSTimeInterval)t;
- (void)_setLocationInWindow:(CGPoint)p resetPrevious:(BOOL)r;
- (void)_setIsFirstTouchForView:(BOOL)b;
- (void)_setHidEvent:(ScHid)e;
@end

static void sc_send_touch(UITouch *t, CGPoint p, UITouchPhase ph) {
  static ScHandFn hand;
  static ScTipFn tip;
  static void (*set_int)(ScHid, uint32_t, int);
  static void (*append_ev)(ScHid, ScHid);
  if (!hand) {
    void *h = dlopen("/System/Library/Frameworks/IOKit.framework/IOKit", RTLD_NOW);
    hand = (ScHandFn)dlsym(h, "IOHIDEventCreateDigitizerEvent");
    tip = (ScTipFn)dlsym(h, "IOHIDEventCreateDigitizerFingerEventWithQuality");
    set_int = (void (*)(ScHid, uint32_t, int))dlsym(h, "IOHIDEventSetIntegerValue");
    append_ev = (void (*)(ScHid, ScHid))dlsym(h, "IOHIDEventAppendEvent");
  }
  const uint32_t on_screen = 0xB0019;
  uint64_t now = mach_absolute_time();
  BOOL down = ph != UITouchPhaseEnded && ph != UITouchPhaseCancelled;
  ScHid h = hand(NULL, now, 3, 0, 0, 2, 0, 0, 0, 0, 0, 0, 0, 1, 0);
  ScHid f = tip(NULL, now, 1, 2, ph == UITouchPhaseMoved ? 4 : 3, p.x, p.y, 0, 0, 0, 5, 5, 1, 1, 1, down, down, 0);
  set_int(h, on_screen, 1);
  set_int(f, on_screen, 1);
  append_ev(h, f);
  [t _setLocationInWindow:p resetPrevious:ph == UITouchPhaseBegan];
  [t setPhase:ph];
  [t setTimestamp:NSProcessInfo.processInfo.systemUptime];
  [t _setHidEvent:h];
  UIEvent *e = [UIApplication.sharedApplication _touchesEvent];
  [e _clearTouches];
  [e _setHIDEvent:h];
  [e _addTouch:t forDelayedDelivery:NO];
  [UIApplication.sharedApplication sendEvent:e];
  CFRelease(f);
  CFRelease(h);
}

static UITouch *sc_touch_down(UIView *on, CGPoint localPt, CGPoint *winPtOut) {
  UIWindow *w = on.window;
  CGPoint p = [on convertPoint:localPt toView:nil];
  UITouch *t = [UITouch new];
  [t setWindow:w];
  [t setView:[w hitTest:p withEvent:nil]];
  [t setTapCount:1];
  [t _setIsFirstTouchForView:YES];
  *winPtOut = p;
  sc_send_touch(t, p, UITouchPhaseBegan);
  return t;
}

static void sc_count_edges(NSArray<NSDictionary *> *evs, NSUInteger from, int *startsOut, int *endsOut) {
  int starts = 0, ends = 0;
  BOOL prev = from > 0 ? [evs[from - 1][@"dragging"] boolValue] : NO;
  for (NSUInteger i = from; i < evs.count; i++) {
    BOOL cur = [evs[i][@"dragging"] boolValue];
    if (cur != prev) {
      if (cur) starts++;
      else ends++;
      prev = cur;
    }
  }
  *startsOut = starts;
  *endsOut = ends;
}

static NSMutableArray *scPlan;
static void sc_step(double ms, dispatch_block_t b) { [scPlan addObject:@[ @(ms), [b copy] ]]; }
static void sc_next(void) {
  if (!scPlan.count) {
    fprintf(stderr, failed ? "SCROLL FAILED\n" : "SCROLL PASS\n");
    mb_host_exit(failed ? 1 : 0);
    return;
  }
  NSArray *item = scPlan[0];
  [scPlan removeObjectAtIndex:0];
  NSTimer *t = [NSTimer timerWithTimeInterval:[item[0] doubleValue] / 1000.0
                                      repeats:NO
                                        block:^(NSTimer *tt) {
                                          (void)tt;
                                          @autoreleasepool {
                                            ((dispatch_block_t)item[1])();
                                          }
                                          sc_next();
                                        }];
  t.tolerance = 0;
  [NSRunLoop.mainRunLoop addTimer:t forMode:NSRunLoopCommonModes];
}

static void run(void) {
  // 1. Capability bit 128 is set on iOS.
  SC_CHECK((mb_host_browser_caps() & 128) != 0);

  // Offline deterministic loopback HTTP server (zero external network dependency).
  int fd = socket(AF_INET, SOCK_STREAM, 0);
  struct sockaddr_in addr = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
  socklen_t al = sizeof addr;
  BOOL up = fd >= 0 && !bind(fd, (struct sockaddr *)&addr, sizeof addr) && !listen(fd, 16) &&
            !getsockname(fd, (struct sockaddr *)&addr, &al);
  pthread_t srvThread;
  up = up && !pthread_create(&srvThread, NULL, sc_serve, (void *)(intptr_t)fd);
  SC_CHECK(up);
  if (!up) {
    if (fd >= 0) close(fd);
    fprintf(stderr, "SCROLL FAILED\n");
    mb_host_exit(1);
    return;
  }
  pthread_detach(srvThread);
  char plainUrl[64], scrollUrl[96];
  snprintf(plainUrl, sizeof plainUrl, "http://127.0.0.1:%u/", (unsigned)ntohs(addr.sin_port));
  snprintf(scrollUrl, sizeof scrollUrl, "http://127.0.0.1:%u/\n{\"scroll\":true}", (unsigned)ntohs(addr.sin_port));

  // 2. Opt-out default (scroll: false): zero observers and zero scroll events on contentOffset changes.
  int32_t plainId = mb_host_view_open(5, mstr(plainUrl));
  SC_CHECK(plainId > 0);
  mb_host_view_place(plainId, 0, 100, 300, 300, 0, 100, 300, 300, 0, 0, 0, 0, 1);
  spin_ms(30);
  MBNative *plain = views[@(plainId)];
  SC_CHECK(plain != nil && plain.web != nil);
  SC_CHECK(plain.scrollObserved == nil);
  if (plain && plain.web) {
    UIScrollView *sv = plain.web.scrollView;
    sv.contentSize = CGSizeMake(300, 2000);
    sv.contentOffset = CGPointMake(0, 120);
    spin_ms(40);
    SC_CHECK(scroll_events_of(plain).count == 0);
  }
  mb_host_view_close(plainId);

  // 3. Opt-in (scroll: true): delegate untouched, KVO delivers scroll JSON, A -> B -> A cancels stale B.
  int32_t vid = mb_host_view_open(5, mstr(scrollUrl));
  SC_CHECK(vid > 0);
  mb_host_view_place(vid, 0, 100, 300, 300, 0, 100, 300, 300, 0, 0, 0, 0, 1);
  spin_ms(30);
  MBNative *v = views[@(vid)];
  SC_CHECK(v != nil && v.web != nil);
  UIScrollView *sv = v.web.scrollView;
  SC_CHECK(sv != nil);
  SC_CHECK(v.scrollObserved == sv);
  // WKScrollView's external delegate remains nil (WebKit's internal delegate untouched; never overwritten).
  SC_CHECK(sv.delegate == nil);

  sv.contentSize = CGSizeMake(300, 2000);
  sv.contentOffset = CGPointMake(0, 50);
  spin_ms(40);
  NSArray<NSDictionary *> *ev1 = scroll_events_of(v);
  SC_CHECK(ev1.count >= 1);
  NSDictionary *last1 = ev1.lastObject;
  SC_CHECK(fabs([last1[@"y"] doubleValue] - 50.0) < 0.5);
  SC_CHECK(fabs([last1[@"content_height"] doubleValue] - 2000.0) < 0.5);
  SC_CHECK(fabs([last1[@"viewport_height"] doubleValue] - 300.0) < 0.5);
  SC_CHECK([last1[@"dragging"] boolValue] == NO);

  // A (50) -> B (120) -> A (50) within coalescing window must NOT emit stale B.
  NSUInteger countBeforeABA = ev1.count;
  sv.contentOffset = CGPointMake(0, 120);
  sv.contentOffset = CGPointMake(0, 50);
  spin_ms(40);
  NSArray<NSDictionary *> *evABA = scroll_events_of(v);
  SC_CHECK(evABA.count == countBeforeABA);

  // content_height A (2000) -> B (2400) -> A (2000) within coalescing window must NOT emit stale 2400.
  sv.contentSize = CGSizeMake(300, 2400);
  sv.contentSize = CGSizeMake(300, 2000);
  spin_ms(40);
  SC_CHECK(scroll_events_of(v).count == countBeforeABA);

  // Moving to a new settled position (180) emits 180.
  sv.contentOffset = CGPointMake(0, 180);
  spin_ms(40);
  NSArray<NSDictionary *> *ev2 = scroll_events_of(v);
  SC_CHECK(ev2.count == countBeforeABA + 1);
  SC_CHECK(fabs([ev2.lastObject[@"y"] doubleValue] - 180.0) < 0.5);

  // 4. Close removes KVO + pan target; subsequent scrollView mutations emit 0 events and do not crash.
  NSUInteger countBeforeClose = ev2.count;
  mb_host_view_close(vid);
  SC_CHECK(v.scrollObserved == nil);
  sv.contentOffset = CGPointMake(0, 260);
  spin_ms(40);
  SC_CHECK(scroll_events_of(v).count == countBeforeClose);

  // 5. Dealloc without calling close removes KVO + pan target cleanly (no dangling observer crash).
  UIScrollView *detachedSv = nil;
  __weak MBNative *weakLv = nil;
  @autoreleasepool {
    int32_t leakId = mb_host_view_open(5, mstr(scrollUrl));
    SC_CHECK(leakId > 0);
    MBNative *lv = views[@(leakId)];
    SC_CHECK(lv != nil && lv.scrollObserved != nil);
    weakLv = lv;
    detachedSv = lv.web.scrollView;
    [lv.box removeFromSuperview];
    [views removeObjectForKey:@(leakId)];
    lv = nil;
  }
  spin_ms(30);
  SC_CHECK(weakLv == nil);
  if (detachedSv) {
    detachedSv.contentOffset = CGPointMake(0, 99);
    spin_ms(30);
  }
  detachedSv = nil;
  // 6. Real UIKit touch fling & mid-deceleration second drag (driven off NSRunLoopCommonModes timers so UITrackingRunLoopMode runs).
  int32_t flingId = mb_host_view_open(5, mstr(scrollUrl));
  SC_CHECK(flingId > 0);
  mb_host_view_place(flingId, 0, 100, 300, 300, 0, 100, 300, 400, 0, 0, 0, 0, 1);
  scPlan = [NSMutableArray new];
  __block MBNative *fv = views[@(flingId)];
  __block UITouch *touch = nil;
  __block CGPoint pt = CGPointZero;
  __block NSUInteger markFling = 0;
  __block NSUInteger markReDrag = 0;

  sc_step(1500, ^{
    SC_CHECK(fv != nil && fv.web != nil);
    if (fv && fv.web) [fv.web.scrollView setContentOffset:CGPointZero animated:NO];
  });
  // 6a. Single fling: 1 drag start, 1 drag end, dragging stays false throughout deceleration.
  sc_step(120, ^{
    markFling = fv ? scroll_events_of(fv).count : 0;
    if (fv && fv.web) touch = sc_touch_down(fv.web, CGPointMake(150, 280), &pt);
  });
  for (int i = 0; i < 8; i++) {
    sc_step(8, ^{
      if (touch) {
        pt.y -= 25;
        sc_send_touch(touch, pt, UITouchPhaseMoved);
      }
    });
  }
  sc_step(8, ^{
    if (touch) {
      sc_send_touch(touch, pt, UITouchPhaseEnded);
      touch = nil;
    }
  });
  sc_step(4000, ^{
    if (fv && fv.web) {
      NSArray<NSDictionary *> *fev = scroll_events_of(fv);
      int fStarts = 0, fEnds = 0;
      sc_count_edges(fev, markFling, &fStarts, &fEnds);
      SC_CHECK(fStarts == 1 && fEnds == 1);
      SC_CHECK(fev.count > markFling && ![fev.lastObject[@"dragging"] boolValue]);
      SC_CHECK(fabs([fev.lastObject[@"y"] doubleValue] - fv.web.scrollView.contentOffset.y) < 0.5);
      [fv.web.scrollView setContentOffset:CGPointZero animated:NO];
    }
  });
  // 6b. Fling + mid-deceleration second drag: 2 drag starts, 2 drag ends.
  sc_step(120, ^{
    markReDrag = fv ? scroll_events_of(fv).count : 0;
    if (fv && fv.web) touch = sc_touch_down(fv.web, CGPointMake(150, 280), &pt);
  });
  for (int i = 0; i < 8; i++) {
    sc_step(8, ^{
      if (touch) {
        pt.y -= 25;
        sc_send_touch(touch, pt, UITouchPhaseMoved);
      }
    });
  }
  sc_step(8, ^{
    if (touch) {
      sc_send_touch(touch, pt, UITouchPhaseEnded);
      touch = nil;
    }
  });
  sc_step(400, ^{
    if (fv && fv.web) touch = sc_touch_down(fv.web, CGPointMake(150, 260), &pt);
  });
  for (int i = 0; i < 20; i++) {
    sc_step(16, ^{
      if (touch) {
        pt.y -= 5;
        sc_send_touch(touch, pt, UITouchPhaseMoved);
      }
    });
  }
  for (int i = 0; i < 10; i++) {
    sc_step(16, ^{
      if (touch) {
        pt.y -= 0.25;
        sc_send_touch(touch, pt, UITouchPhaseMoved);
      }
    });
  }
  sc_step(16, ^{
    if (touch) {
      sc_send_touch(touch, pt, UITouchPhaseEnded);
      touch = nil;
    }
  });
  sc_step(1500, ^{
    if (fv && fv.web) {
      NSArray<NSDictionary *> *rev = scroll_events_of(fv);
      int rStarts = 0, rEnds = 0;
      sc_count_edges(rev, markReDrag, &rStarts, &rEnds);
      SC_CHECK(rStarts == 2 && rEnds == 2);
      SC_CHECK(rev.count > markReDrag && ![rev.lastObject[@"dragging"] boolValue]);
    }
    mb_host_view_close(flingId);
    fv = nil;
    close(fd);
  });
  sc_next();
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
  [NSTimer scheduledTimerWithTimeInterval:0.5 repeats:NO block:^(NSTimer *timer) {
    (void)timer;
    run();
  }];
}

int main(void) {
  mb_host_run(mstr("scroll"), frame, on_pointer, on_wheel, on_key, on_text);
  return 0;
}
