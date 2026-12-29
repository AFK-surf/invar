// Real iOS Simulator adversarial test for dynamic browser bottom scroll inset (op 42 / mb_host_browser_caps bit 256).
// Covers:
//   1. Initial bottom_inset=88, mid-scroll vs end-of-scroll position:fixed;bottom:0 semantics (0 resize events);
//   2. UIKit system touch pipeline (_enqueueHIDEvent:) tap in empty bottom buffer below last button (0 misfires);
//   3. Dynamic 88 -> 24 -> 0 transitions, negative/NaN/Inf clamping, zero reload/reflow;
//   4. Fullscreen exit regression (88 -> fullscreen -> set 0 -> exit fullscreen -> stays 0 after 1.5s);
//   5. Dark page end-of-scroll (default nil background, 0 white rows at bottom);
//   6. Post-close safety.
// Run via:
//   INVAR_IOS_TEST_SRC=packages/host/tests/ios_browser_bottom_inset_app.m \
//   INVAR_IOS_TEST_NAME=BrowserBottomInsetTest INVAR_IOS_TEST_MARK=INSET \
//   bash scripts/test-ios-edit-menu.sh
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
#define IN_CHECK(c)                                                       \
  do {                                                                    \
    if (!(c)) {                                                           \
      fprintf(stderr, "INSET FAIL %s:%d: %s\n", __FILE__, __LINE__, #c);  \
      fflush(stderr);                                                     \
      failed = 1;                                                         \
    }                                                                     \
  } while (0)

static moonbit_string_t mstr(const char *utf8) {
  NSString *s = @(utf8);
  moonbit_string_t m = moonbit_make_string_raw((int32_t)s.length);
  [s getCharacters:(unichar *)m range:NSMakeRange(0, s.length)];
  return m;
}

static const char kHtmlMain[] =
    "<!doctype html><html><head><meta name='viewport' content='width=device-width,initial-scale=1'>"
    "<style>html,body{margin:0;padding:0;background:#fff;}"
    "#spacer{height:2200px;background:linear-gradient(#eee,#ccc);}"
    "#bottom-btn{display:block;width:100%;height:48px;border:0;background:#0a84ff;color:#fff;font-size:16px;}"
    "#fixed-btn{position:fixed;left:0;right:0;bottom:0;height:40px;border:0;background:#e02020;color:#fff;}"
    "</style></head><body><div id='spacer'></div>"
    "<button id='bottom-btn' type='button'>Bottom Action</button>"
    "<button id='fixed-btn' type='button'>Fixed Bar</button>"
    "<script>"
    "window.__loads=(window.__loads||0)+1;"
    "window.__resizes=0;"
    "window.__clicked=0;"
    "window.__hits=[];"
    "window.addEventListener('resize',function(){window.__resizes++;});"
    "document.addEventListener('click',function(e){"
    "window.__hits.push((e.target.id||e.target.tagName)+'@'+Math.round(e.clientX)+','+Math.round(e.clientY));"
    "if(e.target&&e.target.id==='bottom-btn')window.__clicked++;});"
    "</script></body></html>";

static const char kHtmlFs[] =
    "<!doctype html><html><head><meta name='viewport' content='width=device-width,initial-scale=1'>"
    "<style>html,body{margin:0;padding:0;background:#fff;}#d{height:200px;background:#0c0;}#s{height:2200px;}</style>"
    "</head><body><div id='d'></div><div id='s'></div></body></html>";

static const char kHtmlDark[] =
    "<!doctype html><html><head><meta name='viewport' content='width=device-width,initial-scale=1'>"
    "<style>html,body{margin:0;padding:0;background:#000;}#s{height:2200px;background:#000;}"
    "#bottom-btn{display:block;width:100%;height:48px;border:0;background:#111;color:#fff;}</style>"
    "</head><body><div id='s'></div><button id='bottom-btn' type='button'>Dark End</button></body></html>";

static const char *page_for_path(const char *path) {
  if (strncmp(path, "/fs", 3) == 0) return kHtmlFs;
  if (strncmp(path, "/dark", 5) == 0) return kHtmlDark;
  return kHtmlMain;
}

static void *in_conn(void *arg) {
  int c = (int)(intptr_t)arg, one = 1;
  struct timeval rt = {.tv_sec = 2, .tv_usec = 0};
  (void)setsockopt(c, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
  (void)setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, &rt, sizeof rt);
  char req[512] = {0};
  (void)recv(c, req, sizeof req - 1, 0);
  char *sp = strchr(req, ' ');
  const char *body = page_for_path(sp ? sp + 1 : "/");
  size_t blen = strlen(body);
  char hdr[256];
  int hlen = snprintf(hdr, sizeof hdr,
                      "HTTP/1.1 200 OK\r\nContent-Type: text/html; charset=utf-8\r\n"
                      "Connection: close\r\nContent-Length: %zu\r\n\r\n",
                      blen);
  if (hlen > 0) (void)send(c, hdr, (size_t)hlen, 0);
  (void)send(c, body, blen, 0);
  close(c);
  return NULL;
}

static void *in_serve(void *arg) {
  for (int c; (c = accept((int)(intptr_t)arg, NULL, NULL)) >= 0 || errno == EINTR || errno == ECONNABORTED;) {
    pthread_t t;
    if (c < 0 || pthread_create(&t, NULL, in_conn, (void *)(intptr_t)c)) continue;
    pthread_detach(t);
  }
  return NULL;
}

static int start_server(void) {
  int s = socket(AF_INET, SOCK_STREAM, 0);
  int one = 1;
  setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
  struct sockaddr_in a = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
  if (bind(s, (struct sockaddr *)&a, sizeof a) != 0 || listen(s, 8) != 0) return -1;
  socklen_t n = sizeof a;
  getsockname(s, (struct sockaddr *)&a, &n);
  pthread_t t;
  pthread_create(&t, NULL, in_serve, (void *)(intptr_t)s);
  pthread_detach(t);
  return ntohs(a.sin_port);
}

// ---- System HID touch pipeline (same as WebKit HIDEventGenerator) ----
typedef CFTypeRef ScHid;
typedef ScHid (*ScHandFn)(CFAllocatorRef, uint64_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, double, double,
                          double, double, double, Boolean, Boolean, uint32_t);
typedef ScHid (*ScFingerFn)(CFAllocatorRef, uint64_t, uint32_t, uint32_t, uint32_t, double, double, double, double,
                            double, Boolean, Boolean, uint32_t);
@interface UIApplication (InvarHidTest)
- (void)_enqueueHIDEvent:(ScHid)e;
@end
@interface UIWindow (InvarHidTest)
- (uint32_t)_contextId;
@end
static ScHandFn g_hand;
static ScFingerFn g_finger;
static void (*g_set_int)(ScHid, uint32_t, int);
static void (*g_set_float)(ScHid, uint32_t, double);
static void (*g_append_ev)(ScHid, ScHid, uint32_t);
static void (*g_set_digitizer)(ScHid, uint32_t, Boolean, Boolean, CFStringRef, CFTimeInterval, float);

static BOOL hid_load(void) {
  if (!g_hand) {
    void *h = dlopen("/System/Library/Frameworks/IOKit.framework/IOKit", RTLD_NOW);
    g_hand = (ScHandFn)dlsym(h, "IOHIDEventCreateDigitizerEvent");
    g_finger = (ScFingerFn)dlsym(h, "IOHIDEventCreateDigitizerFingerEvent");
    g_set_int = (void (*)(ScHid, uint32_t, int))dlsym(h, "IOHIDEventSetIntegerValue");
    g_set_float = (void (*)(ScHid, uint32_t, double))dlsym(h, "IOHIDEventSetFloatValue");
    g_append_ev = (void (*)(ScHid, ScHid, uint32_t))dlsym(h, "IOHIDEventAppendEvent");
    void *b = dlopen("/System/Library/PrivateFrameworks/BackBoardServices.framework/BackBoardServices", RTLD_NOW);
    g_set_digitizer = (void (*)(ScHid, uint32_t, Boolean, Boolean, CFStringRef, CFTimeInterval, float))dlsym(
        b ? b : RTLD_DEFAULT, "BKSHIDEventSetDigitizerInfo");
  }
  return g_hand && g_finger && g_set_int && g_set_float && g_append_ev && g_set_digitizer &&
         [UIApplication.sharedApplication respondsToSelector:@selector(_enqueueHIDEvent:)] &&
         [UIWindow instancesRespondToSelector:@selector(_contextId)];
}

static void hid_send(UIWindow *w, CGPoint p, BOOL down) {
  if (!hid_load()) return;
  const uint32_t on_screen = 0xB0019, major = 0xB0014, minor = 0xB0015;
  uint64_t now = mach_absolute_time();
  ScHid h = g_hand(NULL, now, 3, 0, 0, 2 | 0x20, 0, 0, 0, 0, 0, 0, 0, down, 0);
  g_set_int(h, 4, 1);
  g_set_int(h, on_screen, 1);
  ScHid f = g_finger(NULL, now, 1, 2, 1 | 2, round(p.x), round(p.y), 0, down ? 1 : 0, 0, down, down, 0);
  g_set_int(f, on_screen, 1);
  g_set_float(f, major, 5);
  g_set_float(f, minor, 5);
  g_append_ev(h, f, 0);
  g_set_digitizer(h, [w _contextId], false, false, NULL, 0, 0);
  [UIApplication.sharedApplication _enqueueHIDEvent:h];
  CFRelease(f);
  CFRelease(h);
}

static int count_white_rows_bottom(WKWebView *wv, double bottomPt) {
  CGRect b = wv.bounds;
  UIGraphicsImageRendererFormat *fmt = [UIGraphicsImageRendererFormat new];
  fmt.scale = 1;
  fmt.opaque = YES;
  UIImage *im = [[[UIGraphicsImageRenderer alloc] initWithSize:b.size format:fmt]
      imageWithActions:^(UIGraphicsImageRendererContext *ctx) {
        (void)ctx;
        [wv drawViewHierarchyInRect:b afterScreenUpdates:YES];
      }];
  CGImageRef ci = im.CGImage;
  size_t w = CGImageGetWidth(ci), h = CGImageGetHeight(ci);
  if (w == 0 || h == 0) return -1;
  uint8_t *px = calloc(w * h, 4);
  CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
  CGContextRef cx = CGBitmapContextCreate(px, w, h, 8, w * 4, cs, (CGBitmapInfo)kCGImageAlphaPremultipliedLast);
  CGContextDrawImage(cx, CGRectMake(0, 0, w, h), ci);
  size_t y0 = (size_t)MAX(0.0, (double)h - bottomPt);
  int whiteRows = 0;
  for (size_t y = y0; y < h; y++) {
    uint8_t *q = px + (y * w + w / 2) * 4;
    if (q[0] > 200 && q[1] > 200 && q[2] > 200) whiteRows++;
  }
  CGContextRelease(cx);
  CGColorSpaceRelease(cs);
  free(px);
  return whiteRows;
}

static BOOL started;
static double view_w = 390.0, view_h = 700.0;
static int g_port;
static int32_t g_vid;
static MBNative *g_v;
static WKWebView *g_wv0;
static NSInteger g_baseResizes;
static int g_pollCount;

static void finish_test(void) {
  if (failed) {
    fprintf(stderr, "INSET FAIL: one or more checks failed\n");
    fflush(stderr);
    mb_host_exit(1);
  } else {
    fprintf(stdout, "INSET PASS\n");
    fflush(stdout);
    mb_host_exit(0);
  }
}

static void after_ms(double ms, dispatch_block_t block) {
  dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(ms * 1e6)), dispatch_get_main_queue(), block);
}

static void open_url(const char *path, double inset) {
  if (g_vid > 0) mb_host_view_close(g_vid);
  char url[128];
  snprintf(url, sizeof url, "http://127.0.0.1:%d%s", g_port, path);
  g_vid = mb_host_view_open(5, mstr(url));
  IN_CHECK(g_vid > 0);
  mb_host_view_control(g_vid, 42, inset);
  mb_host_view_place(g_vid, 0, 0, view_w, view_h, 0, 0, view_w, view_h, 0, 0, 0, 0, 1);
  g_v = views[@(g_vid)];
  IN_CHECK(g_v != nil && g_v.web != nil);
  g_wv0 = g_v ? g_v.web : nil;
}

// ---- Phase 5: Dark page end-of-scroll (default nil background, 0 white rows) ----
static void step_dark_check(void) {
  UIScrollView *sv = g_wv0.scrollView;
  CGFloat maxY = MAX(0.0, sv.contentSize.height - sv.bounds.size.height + sv.contentInset.bottom);
  [sv setContentOffset:CGPointMake(0, maxY) animated:NO];
  after_ms(500, ^{
    int whiteRows = count_white_rows_bottom(g_wv0, 88.0);
    fprintf(stdout, "INSET INFO dark_end underPageBg=%s whiteRows=%d\n",
            g_wv0.underPageBackgroundColor ? g_wv0.underPageBackgroundColor.description.UTF8String : "nil", whiteRows);
    fflush(stdout);
    // Leaving WKWebView's default background unset on iOS lets WebKit sample the page's dark background (#000)
    // so the bottom inset strip has zero white rows.
    IN_CHECK(whiteRows == 0);
    // Post-close safety: no crash.
    mb_host_view_close(g_vid);
    mb_host_view_control(g_vid, 42, 64.0);
    after_ms(50, ^{ finish_test(); });
  });
}

static void poll_dark_ready(int tries) {
  if (tries > 100) {
    IN_CHECK(NO);
    finish_test();
    return;
  }
  if (g_wv0 && !g_wv0.loading && g_wv0.scrollView.contentSize.height > 2000.0) {
    after_ms(200, ^{ step_dark_check(); });
    return;
  }
  after_ms(100, ^{ poll_dark_ready(tries + 1); });
}

// ---- Phase 4: Fullscreen exit regression (88 -> fullscreen -> set 0 -> exit -> stays 0) ----
static void poll_fs_exit(int tries) {
  if (tries > 100) {
    IN_CHECK(NO);
    open_url("/dark", 88.0);
    after_ms(150, ^{ poll_dark_ready(0); });
    return;
  }
  if (!g_v.browserFullscreen) {
    after_ms(1500, ^{
      UIScrollView *sv = g_wv0.scrollView;
      fprintf(stdout, "INSET INFO fs_exit_1.5s contentInset=%.1f indicator=%.1f\n",
              (double)sv.contentInset.bottom, (double)sv.verticalScrollIndicatorInsets.bottom);
      fflush(stdout);
      IN_CHECK(fabs((double)sv.contentInset.bottom - 0.0) < 0.5);
      IN_CHECK(fabs((double)sv.verticalScrollIndicatorInsets.bottom - 0.0) < 0.5);
      open_url("/dark", 88.0);
      after_ms(150, ^{ poll_dark_ready(0); });
    });
    return;
  }
  after_ms(50, ^{ poll_fs_exit(tries + 1); });
}

static void poll_fs_enter(int tries) {
  if (tries > 100) {
    fprintf(stdout, "INSET INFO fs_enter_timeout\n");
    fflush(stdout);
    IN_CHECK(NO);
    open_url("/dark", 88.0);
    after_ms(150, ^{ poll_dark_ready(0); });
    return;
  }
  if (g_v.browserFullscreen) {
    after_ms(800, ^{
      mb_host_view_control(g_vid, 42, 0.0);
      after_ms(200, ^{
        [g_wv0 evaluateJavaScript:@"document.exitFullscreen()"
                completionHandler:^(id r, NSError *e) { (void)r; (void)e; }];
        after_ms(50, ^{ poll_fs_exit(0); });
      });
    });
    return;
  }
  after_ms(50, ^{ poll_fs_enter(tries + 1); });
}

static void poll_fs_ready(int tries) {
  if (tries > 100) {
    IN_CHECK(NO);
    finish_test();
    return;
  }
  if (g_wv0 && !g_wv0.loading && g_wv0.scrollView.contentSize.height > 2000.0) {
    after_ms(200, ^{
      [g_wv0 evaluateJavaScript:@"document.getElementById('d').requestFullscreen()"
              completionHandler:^(id r, NSError *e) { (void)r; (void)e; }];
      after_ms(50, ^{ poll_fs_enter(0); });
    });
    return;
  }
  after_ms(100, ^{ poll_fs_ready(tries + 1); });
}

// ---- Phase 3: Dynamic 24 -> 0 & clamping ----
static void step_dynamic_0(void) {
  UIScrollView *sv = g_wv0.scrollView;
  IN_CHECK(g_v.web == g_wv0);
  IN_CHECK(fabs((double)g_wv0.frame.size.height - view_h) < 0.5);
  IN_CHECK(fabs((double)sv.contentInset.bottom - 0.0) < 0.5);
  IN_CHECK(fabs((double)sv.verticalScrollIndicatorInsets.bottom - 0.0) < 0.5);
  [g_wv0 evaluateJavaScript:@"[window.innerHeight, window.__resizes||0, window.__loads||0]"
          completionHandler:^(id res, NSError *err) {
            (void)err;
            NSArray *a = [res isKindOfClass:NSArray.class] ? res : nil;
            IN_CHECK(a.count == 3);
            if (a.count == 3) {
              IN_CHECK(fabs([a[0] doubleValue] - view_h) < 1.0);
              IN_CHECK([a[1] integerValue] == g_baseResizes);
              IN_CHECK([a[2] integerValue] == 1);
            }
            // Clamping: negative / NaN / +Inf -> 0.0.
            mb_host_view_control(g_vid, 42, 48.0);
            IN_CHECK(fabs((double)sv.contentInset.bottom - 48.0) < 0.5);
            mb_host_view_control(g_vid, 42, -12.0);
            IN_CHECK(fabs((double)sv.contentInset.bottom - 0.0) < 0.5);
            mb_host_view_control(g_vid, 42, 48.0);
            IN_CHECK(fabs((double)sv.contentInset.bottom - 48.0) < 0.5);
            mb_host_view_control(g_vid, 42, NAN);
            IN_CHECK(fabs((double)sv.contentInset.bottom - 0.0) < 0.5);
            mb_host_view_control(g_vid, 42, INFINITY);
            IN_CHECK(fabs((double)sv.contentInset.bottom - 0.0) < 0.5);

            // Proceed to fullscreen exit regression.
            open_url("/fs", 88.0);
            after_ms(150, ^{ poll_fs_ready(0); });
          }];
}

static void step_dynamic_24(void) {
  UIScrollView *sv = g_wv0.scrollView;
  IN_CHECK(g_v.web == g_wv0);
  IN_CHECK(fabs((double)g_wv0.frame.size.height - view_h) < 0.5);
  IN_CHECK(fabs((double)sv.contentInset.bottom - 24.0) < 0.5);
  IN_CHECK(fabs((double)sv.verticalScrollIndicatorInsets.bottom - 24.0) < 0.5);
  [g_wv0 evaluateJavaScript:@"[window.innerHeight, window.__resizes||0, window.__loads||0]"
          completionHandler:^(id res, NSError *err) {
            (void)err;
            NSArray *a = [res isKindOfClass:NSArray.class] ? res : nil;
            IN_CHECK(a.count == 3);
            if (a.count == 3) {
              IN_CHECK(fabs([a[0] doubleValue] - (view_h - 24.0)) < 1.0);
              IN_CHECK([a[1] integerValue] == g_baseResizes);
              IN_CHECK([a[2] integerValue] == 1);
            }
            mb_host_view_control(g_vid, 42, 0.0);
            after_ms(100, ^{ step_dynamic_0(); });
          }];
}

// ---- Phase 2: End-of-scroll fixed bar lifted + HID touch in empty buffer (0 misfires) ----
static void step_end_scroll_and_hid(void) {
  [g_wv0 evaluateJavaScript:
             @"(function(){window.__hits=[];var b=document.getElementById('bottom-btn').getBoundingClientRect();"
              "var f=document.getElementById('fixed-btn').getBoundingClientRect();"
              "return [b.top,b.bottom,f.top,f.bottom,window.__resizes||0,window.innerHeight];})()"
          completionHandler:^(id res, NSError *err) {
            (void)err;
            NSArray *a = [res isKindOfClass:NSArray.class] ? res : nil;
            IN_CHECK(a.count == 6);
            double btnTop = 0, btnBottom = 0, fixTop = 0, fixBottom = 0;
            if (a.count == 6) {
              btnTop = [a[0] doubleValue];
              btnBottom = [a[1] doubleValue];
              fixTop = [a[2] doubleValue];
              fixBottom = [a[3] doubleValue];
              NSInteger rs = [a[4] integerValue];
              double innerH = [a[5] doubleValue];
              fprintf(stdout,
                      "INSET INFO end_scroll viewH=%.1f innerH=%.1f btn=[%.1f..%.1f] fixed=[%.1f..%.1f] rs=%ld\n",
                      view_h, innerH, btnTop, btnBottom, fixTop, fixBottom, (long)rs);
              fflush(stdout);
              IN_CHECK(btnBottom <= view_h - 84.0 && btnTop >= 0.0);
              IN_CHECK(fixBottom <= view_h - 84.0);
              IN_CHECK(rs == g_baseResizes);
            }
            // Tap 44pt below bottom-btn (in the empty contentInset.bottom buffer) via UIKit HID pipeline.
            CGPoint pt = [g_wv0 convertPoint:CGPointMake(101.0, btnBottom + 44.0) toView:nil];
            hid_send(g_wv0.window, pt, YES);
            after_ms(90, ^{
              hid_send(g_wv0.window, pt, NO);
              after_ms(500, ^{
                [g_wv0 evaluateJavaScript:@"JSON.stringify(window.__hits)"
                        completionHandler:^(id hits, NSError *herr) {
                          (void)herr;
                          NSString *hs = [hits isKindOfClass:NSString.class] ? hits : @"";
                          fprintf(stdout, "INSET INFO hid_buffer_tap hits=%s\n", hs.UTF8String);
                          fflush(stdout);
                          IN_CHECK([hs isEqualToString:@"[]"]);
                          mb_host_view_control(g_vid, 42, 24.0);
                          after_ms(100, ^{ step_dynamic_24(); });
                        }];
              });
            });
          }];
}

// ---- Phase 1: Mid-scroll fixed bar anchored at view bottom (0 resize) ----
static void step_mid_scroll(void) {
  [g_wv0 evaluateJavaScript:
             @"(function(){var f=document.getElementById('fixed-btn').getBoundingClientRect();"
              "return [f.top,f.bottom,window.__resizes||0,window.innerHeight];})()"
          completionHandler:^(id res, NSError *err) {
            (void)err;
            NSArray *a = [res isKindOfClass:NSArray.class] ? res : nil;
            IN_CHECK(a.count == 4);
            if (a.count == 4) {
              double fixTop = [a[0] doubleValue];
              double fixBottom = [a[1] doubleValue];
              NSInteger rs = [a[2] integerValue];
              double innerH = [a[3] doubleValue];
              fprintf(stdout, "INSET INFO mid_scroll viewH=%.1f innerH=%.1f fixed=[%.1f..%.1f] rs=%ld\n",
                      view_h, innerH, fixTop, fixBottom, (long)rs);
              fflush(stdout);
              // Mid-scroll: position:fixed;bottom:0 stays anchored at view bottom without reflow/resize.
              IN_CHECK(fabs(fixBottom - view_h) <= 2.0);
              IN_CHECK(rs == g_baseResizes);
            }
            UIScrollView *sv = g_wv0.scrollView;
            CGFloat maxY = MAX(0.0, sv.contentSize.height - sv.bounds.size.height + sv.contentInset.bottom);
            [sv setContentOffset:CGPointMake(0, maxY) animated:NO];
            after_ms(250, ^{ step_end_scroll_and_hid(); });
          }];
}

static void poll_ready(void) {
  g_pollCount++;
  if (g_pollCount > 200) {
    IN_CHECK(NO);
    finish_test();
    return;
  }
  UIScrollView *sv = g_wv0.scrollView;
  [g_wv0 evaluateJavaScript:@"[window.__loads||0, window.innerHeight, window.__resizes||0]"
          completionHandler:^(id res, NSError *err) {
            (void)err;
            NSArray *a = [res isKindOfClass:NSArray.class] ? res : nil;
            if (a.count == 3 && [a[0] integerValue] >= 1 && [a[1] doubleValue] > 100.0 && sv.contentSize.height > 2000.0) {
              g_baseResizes = [a[2] integerValue];
              IN_CHECK(fabs((double)sv.contentInset.bottom - 88.0) < 0.5);
              IN_CHECK(fabs((double)sv.verticalScrollIndicatorInsets.bottom - 88.0) < 0.5);
              [sv setContentOffset:CGPointMake(0, 900.0) animated:NO];
              after_ms(250, ^{ step_mid_scroll(); });
              return;
            }
            after_ms(100, ^{ poll_ready(); });
          }];
}

static void start_test(void) {
  IN_CHECK((mb_host_browser_caps() & 256) != 0);
  g_port = start_server();
  IN_CHECK(g_port > 0);
  if (g_port <= 0) {
    finish_test();
    return;
  }
  open_url("/", 88.0);
  if (!g_wv0) {
    finish_test();
    return;
  }
  after_ms(150, ^{ poll_ready(); });
}

static void on_frame(int32_t w, double width, double height, double scale, double dt) {
  (void)w;
  (void)scale;
  (void)dt;
  if (width > 100.0 && height > 100.0) {
    view_w = width;
    view_h = height;
  }
  if (!started) {
    started = YES;
    after_ms(50, ^{ start_test(); });
  }
}

static void on_ptr(int32_t w, int32_t k, double x, double y, int32_t m) {
  (void)w; (void)k; (void)x; (void)y; (void)m;
}
static void on_wheel(int32_t w, double dx, double dy, double x, double y, int32_t m) {
  (void)w; (void)dx; (void)dy; (void)x; (void)y; (void)m;
}
static void on_key(int32_t w, int32_t k, int32_t m) {
  (void)w; (void)k; (void)m;
}
static void on_text(int32_t w, int32_t k, moonbit_string_t s, int32_t a, int32_t b) {
  (void)w; (void)k; (void)s; (void)a; (void)b;
}

int main(int argc, char **argv) {
  (void)argc;
  (void)argv;
  mb_host_run(mstr("BrowserBottomInsetTest"), on_frame, on_ptr, on_wheel, on_key, on_text);
  return 0;
}
