// Real iOS Simulator adversarial test for one-shot browser viewport snapshot (view_tell 17 / browser_caps bit 512).
// Run via:
//   INVAR_IOS_TEST_SRC=packages/host/tests/ios_browser_snapshot_app.m \
//   INVAR_IOS_TEST_NAME=BrowserSnapshotTest INVAR_IOS_TEST_MARK=SNAP \
//   bash scripts/test-ios-edit-menu.sh
#import <ImageIO/ImageIO.h>
#import <UIKit/UIKit.h>
#include <arpa/inet.h>
#include <errno.h>
#include <math.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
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
int32_t mb_host_post_take(void);
moonbit_string_t mb_host_post_next(void);
moonbit_string_t mb_host_post_json(void);
moonbit_bytes_t mb_host_post_bytes(void);

static int failed;
#define SN_CHECK(c)                                                       \
  do {                                                                    \
    if (!(c)) {                                                           \
      fprintf(stderr, "SNAP FAIL %s:%d: %s\n", __FILE__, __LINE__, #c);   \
      failed = 1;                                                         \
    }                                                                     \
  } while (0)

static moonbit_string_t mstr(const char *utf8) {
  NSString *s = @(utf8);
  moonbit_string_t m = moonbit_make_string_raw((int32_t)s.length);
  [s getCharacters:(unichar *)m range:NSMakeRange(0, s.length)];
  return m;
}

static NSString *ns_from_mb(moonbit_string_t s) {
  if (!s) return @"";
  return [[NSString alloc] initWithCharacters:(const unichar *)s length:(NSUInteger)Moonbit_array_length(s)];
}

static const char kHtmlBody[] =
    "<!doctype html><html><head><meta name='viewport' content='width=device-width,initial-scale=1'>"
    "<style>html,body{margin:0;padding:0;width:100%;height:100%;background:#e62e5c;}</style>"
    "</head><body><script>window.__snapReady=1;</script></body></html>";

static void *sn_conn(void *arg) {
  int c = (int)(intptr_t)arg, one = 1;
  struct timeval rt = {.tv_sec = 2, .tv_usec = 0};
  (void)setsockopt(c, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
  (void)setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, &rt, sizeof rt);
  char req[512];
  (void)recv(c, req, sizeof req, 0);
  char hdr[256];
  size_t blen = sizeof(kHtmlBody) - 1;
  int hlen = snprintf(hdr, sizeof hdr,
                      "HTTP/1.1 200 OK\r\nContent-Type: text/html; charset=utf-8\r\n"
                      "Connection: close\r\nContent-Length: %zu\r\n\r\n",
                      blen);
  if (hlen > 0) (void)send(c, hdr, (size_t)hlen, 0);
  (void)send(c, kHtmlBody, blen, 0);
  close(c);
  return NULL;
}

static void *sn_serve(void *arg) {
  for (int c; (c = accept((int)(intptr_t)arg, NULL, NULL)) >= 0 || errno == EINTR || errno == ECONNABORTED;) {
    pthread_t t;
    if (c < 0 || pthread_create(&t, NULL, sn_conn, (void *)(intptr_t)c)) continue;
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
  pthread_create(&t, NULL, sn_serve, (void *)(intptr_t)s);
  pthread_detach(t);
  return ntohs(a.sin_port);
}

static NSSet<NSString *> *list_tmp_files(void) {
  NSArray<NSString *> *items = [[NSFileManager defaultManager] contentsOfDirectoryAtPath:NSTemporaryDirectory()
                                                                                   error:nil];
  return [NSSet setWithArray:items ?: @[]];
}

static BOOL started;
static double view_w = 390.0, view_h = 700.0;
static int32_t g_vid;
static MBNative *g_v;
static WKWebView *g_wv;
static int g_pollCount;
static NSSet<NSString *> *g_tmpBefore;

static BOOL g_got101;
static BOOL g_got104;
static BOOL g_got102;
static BOOL g_got103;
static BOOL g_103Ok;
static NSData *g_101Data;
static NSData *g_104Data;

static void finish_test(void) {
  if (failed) {
    fprintf(stderr, "SNAP FAIL: one or more checks failed\n");
    fflush(stderr);
    mb_host_exit(1);
  } else {
    fprintf(stdout, "SNAP PASS\n");
    fflush(stdout);
    mb_host_exit(0);
  }
}

static void after_ms(double ms, dispatch_block_t block) {
  dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(ms * 1e6)), dispatch_get_main_queue(), block);
}

static void drain_posts(void) {
  int32_t n = mb_host_post_take();
  for (int32_t i = 0; i < n; i++) {
    NSString *ch = ns_from_mb(mb_host_post_next());
    NSString *js = ns_from_mb(mb_host_post_json());
    moonbit_bytes_t raw = mb_host_post_bytes();
    int32_t blen = raw ? Moonbit_array_length(raw) : 0;
    NSData *data = (raw && blen > 0) ? [NSData dataWithBytes:raw length:(NSUInteger)blen] : [NSData data];
    if ([ch isEqualToString:@"system"] && [js containsString:@"\"browser_snapshot\""]) {
      if ([js containsString:@"\"id\":101"] && [js containsString:@"\"ok\":true"]) {
        g_got101 = YES;
        g_101Data = data;
      } else if ([js containsString:@"\"id\":104"] && [js containsString:@"\"ok\":true"]) {
        g_got104 = YES;
        g_104Data = data;
      } else if ([js containsString:@"\"id\":102"]) {
        g_got102 = YES;
      } else if ([js containsString:@"\"id\":103"]) {
        g_got103 = YES;
        g_103Ok = [js containsString:@"\"ok\":true"] || data.length > 0;
      }
    }
  }
}

static void verify_png_and_color(NSData *data, size_t maxDim, const char *label) {
  SN_CHECK(data != nil && data.length > 32);
  if (data.length >= 8) {
    const uint8_t *b = (const uint8_t *)data.bytes;
    SN_CHECK(b[0] == 0x89 && b[1] == 'P' && b[2] == 'N' && b[3] == 'G');
  }
  UIImage *img = [UIImage imageWithData:data];
  CGImageRef cg = img ? img.CGImage : NULL;
  SN_CHECK(cg != NULL);
  if (cg) {
    size_t w = CGImageGetWidth(cg), h = CGImageGetHeight(cg);
    SN_CHECK(w > 0 && h > 0 && w <= maxDim && h <= maxDim);
    // Sample center pixel (should match #e62e5c -> RGB(230, 46, 92)).
    uint8_t px[4] = {0, 0, 0, 0};
    CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
    CGContextRef ctx =
        CGBitmapContextCreate(px, 1, 1, 8, 4, cs, kCGImageAlphaPremultipliedLast | kCGBitmapByteOrder32Big);
    CGColorSpaceRelease(cs);
    if (ctx) {
      CGRect cropRect = CGRectMake((CGFloat)(w / 2), (CGFloat)(h / 2), 1, 1);
      CGImageRef sub = CGImageCreateWithImageInRect(cg, cropRect);
      if (sub) {
        CGContextDrawImage(ctx, CGRectMake(0, 0, 1, 1), sub);
        CGImageRelease(sub);
      }
      CGContextRelease(ctx);
    }
    fprintf(stdout, "SNAP INFO %s decoded=%zux%zu bytes=%lu center_rgba=(%u,%u,%u,%u)\n", label, w, h,
            (unsigned long)data.length, px[0], px[1], px[2], px[3]);
    fflush(stdout);
    SN_CHECK(abs((int)px[0] - 230) <= 20 && abs((int)px[1] - 46) <= 20 && abs((int)px[2] - 92) <= 20);
  }
}

static void verify_101_and_destroy(void) {
  drain_posts();
  if (!g_got101 || !g_got104) {
    g_pollCount++;
    if (g_pollCount > 150) {
      SN_CHECK(NO);
      finish_test();
      return;
    }
    after_ms(50, ^{ verify_101_and_destroy(); });
    return;
  }

  // Verify both concurrent in-flight snapshots (101:480 and 104:240) arrived cleanly and isolated by req_id.
  verify_png_and_color(g_101Data, 480, "req101");
  verify_png_and_color(g_104Data, 240, "req104");

  // Verify zero temp files written to disk by take_snapshot.
  NSSet<NSString *> *tmpAfter = list_tmp_files();
  NSMutableSet<NSString *> *added = [tmpAfter mutableCopy];
  [added minusSet:g_tmpBefore];
  SN_CHECK(added.count == 0);

  // In-flight close during background encode: request 102 and immediately close; must not crash or emit stale 102.
  mb_host_view_tell(g_vid, 17, mstr("102:480"));
  mb_host_view_close(g_vid);

  // Post-close request 103 on closed/unknown view must immediately post ok:false.
  mb_host_view_tell(g_vid, 17, mstr("103:480"));

  after_ms(300, ^{
    drain_posts();
    SN_CHECK(!g_got102);
    SN_CHECK(g_got103 && !g_103Ok);
    finish_test();
  });
}

static void poll_ready(void) {
  g_pollCount++;
  if (g_pollCount > 200) {
    SN_CHECK(NO);
    finish_test();
    return;
  }
  [g_wv evaluateJavaScript:@"window.__snapReady||0"
         completionHandler:^(id res, NSError *err) {
           (void)err;
           if ([res isKindOfClass:NSNumber.class] && [res integerValue] == 1) {
             g_pollCount = 0;
             g_tmpBefore = list_tmp_files();
             after_ms(150, ^{
               // Dispatch two concurrent snapshot requests back-to-back with different max_dim.
               mb_host_view_tell(g_vid, 17, mstr("101:480"));
               mb_host_view_tell(g_vid, 17, mstr("104:240"));
               after_ms(50, ^{ verify_101_and_destroy(); });
             });
             return;
           }
           after_ms(100, ^{ poll_ready(); });
         }];
}

static void start_test(void) {
  SN_CHECK((mb_host_browser_caps() & 512) != 0);
  int port = start_server();
  SN_CHECK(port > 0);
  if (port <= 0) {
    finish_test();
    return;
  }
  char url[128];
  snprintf(url, sizeof url, "http://127.0.0.1:%d/", port);
  g_vid = mb_host_view_open(5, mstr(url));
  SN_CHECK(g_vid > 0);
  mb_host_view_place(g_vid, 0, 0, view_w, view_h, 0, 0, view_w, view_h, 0, 0, 0, 0, 1);
  g_v = views[@(g_vid)];
  SN_CHECK(g_v != nil && g_v.web != nil);
  if (!g_v || !g_v.web) {
    finish_test();
    return;
  }
  g_wv = g_v.web;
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
  mb_host_run(mstr("BrowserSnapshotTest"), on_frame, on_ptr, on_wheel, on_key, on_text);
  return 0;
}
