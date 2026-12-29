// Real iOS Simulator end-to-end regression test for WKWebView find-in-page (view_tell 9 / UIFindSession).
// Covers:
//   1. Session state-machine unit checks (pending direction modulo during active search, stale owner/gen/closed/
//      released/clear aggregator rejection, Found + Highlighted decoration calls, weak aggregator ownership,
//      and background-thread stale vs fresh emission);
//   2. Single-char (ASCII/CJK/emoji/regex-meta), zero-hit, in-flight step accumulation, forward/backward stepping &
//      wrap, and initial backward search;
//   3. Warm-session same-turn cancellation/reversal/switch (bneedle and fneedle symmetric groups + cancel-b)
//      asserting both index and settled viewport visibility;
//   4. Cross-turn delayed reversal and query switch on 3-line (0/16/33/50 ms) and 2-line y=320/670
//      (0/85/150/175/200 ms) pages asserting settled viewport visibility;
//   5. Cold rapid cancel, stale query transitions, fast-typing restart, and reverse word switch from bottom/middle;
//   6. Dynamic DOM text insertion retry without manual clear, navigation/reload/termination/close resets,
//      24 zero-hit weak-tracked session release (live == 0), continuous canvas firstResponder retention,
//      zero system find navigator presentation, and zero app JS injection.
// Run via:
//   INVAR_IOS_TEST_SRC=packages/host/tests/ios_browser_find_app.m \
//   INVAR_IOS_TEST_NAME=BrowserFindTest INVAR_IOS_TEST_MARK=FIND \
//   bash scripts/test-ios-edit-menu.sh
#import <UIKit/UIKit.h>
#include <arpa/inet.h>
#include <errno.h>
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
void mb_host_set_ime(int32_t on, double x, double y, double w, double h, moonbit_string_t text, int32_t sel0,
                     int32_t sel1);
void mb_host_exit(int32_t code);

static int failed;
#define FN_CHECK(c)                                                      \
  do {                                                                   \
    if (!(c)) {                                                          \
      fprintf(stderr, "FIND FAIL %s:%d: %s\n", __FILE__, __LINE__, #c);  \
      fflush(stderr);                                                    \
      failed = 1;                                                        \
    }                                                                    \
  } while (0)

static moonbit_string_t mstr(const char *utf8) {
  NSString *s = @(utf8);
  moonbit_string_t m = moonbit_make_string_raw((int32_t)s.length);
  [s getCharacters:(unichar *)m range:NSMakeRange(0, s.length)];
  return m;
}

static const char kHtmlMain[] =
    "<!doctype html><html><head><meta charset='utf-8'>"
    "<meta name='viewport' content='width=device-width,initial-scale=1'>"
    "<style>body{background:#fff;margin:0;font:22px sans-serif;height:5200px}"
    "div{position:absolute;left:10px}</style></head><body>"
    "<div style='top:80px'>Needle alpha \xF0\x9F\xA7\xAA x1</div>"
    "<a id='lnk' href='#dest' style='position:absolute;top:240px;left:10px'>jump</a>"
    "<div id='dest' style='top:1780px'>NEEDLE beta \xE7\x8C\xAB x2</div>"
    "<div style='top:3500px'>needle gamma +?[] x3</div>"
    "<div style='top:5160px'>footer</div>"
    "</body></html>";

static const char kHtmlNear[] =
    "<!doctype html><html><head><meta charset='utf-8'>"
    "<meta name='viewport' content='width=device-width,initial-scale=1'>"
    "<style>body{background:#fff;margin:0;font:22px sans-serif;height:5200px}"
    "div{position:absolute;left:10px}</style></head><body>"
    "<div style='top:320px'>needle alpha</div>"
    "<div style='top:670px'>needle beta</div>"
    "</body></html>";

static const char kHtmlTwo[] =
    "<!doctype html><html><head><meta charset='utf-8'>"
    "<meta name='viewport' content='width=device-width,initial-scale=1'>"
    "<style>body{background:#fff;margin:0;font:22px sans-serif;height:3000px}"
    "div{position:absolute;left:10px}</style></head><body>"
    "<div style='top:1700px'>NewPage Needle</div>"
    "</body></html>";

static const char kHtmlDyn[] =
    "<!doctype html><html><head><meta charset='utf-8'>"
    "<meta name='viewport' content='width=device-width,initial-scale=1'>"
    "<style>body{background:#fff;margin:0;font:22px sans-serif;height:3600px}"
    "div{position:absolute;left:10px}</style></head><body>"
    "<div style='top:80px'>Dynamic Start</div>"
    "<script>setTimeout(function(){"
    "document.body.insertAdjacentHTML('beforeend','<div style=\"top:2600px\">laterword</div>');"
    "document.title='added';},900);</script>"
    "</body></html>";

static const char *page_for_path(const char *path) {
  if (strncmp(path, "/near", 5) == 0) return kHtmlNear;
  if (strncmp(path, "/two", 4) == 0) return kHtmlTwo;
  if (strncmp(path, "/dyn", 4) == 0) return kHtmlDyn;
  return kHtmlMain;
}

static void *fn_conn(void *arg) {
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
                      "Cache-Control: no-store\r\nConnection: close\r\nContent-Length: %zu\r\n\r\n",
                      blen);
  if (hlen > 0) (void)send(c, hdr, (size_t)hlen, 0);
  (void)send(c, body, blen, 0);
  close(c);
  return NULL;
}

static void *fn_serve(void *arg) {
  for (int c; (c = accept((int)(intptr_t)arg, NULL, NULL)) >= 0 || errno == EINTR || errno == ECONNABORTED;) {
    pthread_t t;
    if (c < 0 || pthread_create(&t, NULL, fn_conn, (void *)(intptr_t)c)) continue;
    pthread_detach(t);
  }
  return NULL;
}

static int start_server(void) {
  int s = socket(AF_INET, SOCK_STREAM, 0);
  int one = 1;
  setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
  struct sockaddr_in a = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
  if (bind(s, (struct sockaddr *)&a, sizeof a) != 0 || listen(s, 16) != 0) return -1;
  socklen_t n = sizeof a;
  getsockname(s, (struct sockaddr *)&a, &n);
  pthread_t t;
  pthread_create(&t, NULL, fn_serve, (void *)(intptr_t)s);
  pthread_detach(t);
  return ntohs(a.sin_port);
}

// ---- In-process state-machine unit checks for MBWebFindSession & MBWebFindAggregator ----
API_AVAILABLE(ios(16.0))
@interface MBMockSearchable : NSObject
@property(nonatomic, strong) MBWebFindAggregator *agg;
@property(nonatomic) NSInteger paints;
@property(nonatomic) NSInteger highlights;
@property(nonatomic) NSInteger scrolls;
@property(nonatomic) NSInteger clears;
@property(nonatomic) NSInteger selected;
@end

@implementation MBMockSearchable
- (void)performTextSearchWithQueryString:(NSString *)q
                            usingOptions:(UITextSearchOptions *)opt
                        resultAggregator:(MBWebFindAggregator *)a {
  (void)q;
  FN_CHECK([opt wordMatchMethod] == UITextSearchMatchMethodContains);
  FN_CHECK(([opt stringCompareOptions] & NSCaseInsensitiveSearch) != 0);
  self.agg = a;
}
- (NSComparisonResult)compareFoundRange:(id)a toRange:(id)b inDocument:(id)doc {
  (void)doc;
  return [a compare:b];
}
- (NSComparisonResult)compareOrderFromDocument:(id)a toDocument:(id)b {
  return [a compare:b];
}
- (void)decorateFoundTextRange:(id)r inDocument:(id)d usingStyle:(UITextSearchFoundTextStyle)style {
  (void)d;
  FN_CHECK(NSThread.isMainThread);
  if (style == UITextSearchFoundTextStyleHighlighted) {
    self.highlights++;
    self.selected = [r integerValue];
  } else {
    self.paints++;
  }
}
- (void)scrollRangeToVisible:(id)r inDocument:(id)d {
  (void)d;
  FN_CHECK(NSThread.isMainThread);
  FN_CHECK(self.selected == [r integerValue]);
  self.scrolls++;
}
- (void)clearAllDecoratedFoundText {
  self.clears++;
}
@end

API_AVAILABLE(ios(16.0))
static void mock_emit(MBWebFindAggregator *a, NSString *q) {
  for (NSNumber *x in @[ @33, @11, @22 ]) {
    [a foundRange:(UITextRange *)(id)x forSearchString:q inDocument:(id)@"main"];
  }
  [a finishedSearching];
}

static void run_unit_checks(dispatch_block_t done) {
  if (@available(iOS 16.0, *)) {
    // 1. Pending direction accumulation + modulo wrap across forward & backward initial searches.
    for (int backwards = 0; backwards < 2; backwards++) {
      for (int d = -10; d <= 10; d++) {
        @autoreleasepool {
          MBWebView *v __attribute__((objc_precise_lifetime)) = [MBWebView new];
          v.findGen = 1;
          MBMockSearchable *ss = [MBMockSearchable new];
          MBWebFindSession *s __attribute__((objc_precise_lifetime)) =
              [[MBWebFindSession alloc] initWithOwner:v gen:1 searchable:(id)ss];
          v.findSession = s;
          [s startQuery:@"q" backwards:backwards];
          for (int i = 0; i < abs(d); i++) [s stepBackwards:(d < 0)];
          FN_CHECK(s.pendingDelta == d && s.searching && ss.scrolls == 0 && ss.highlights == 0);
          mock_emit(ss.agg, @"q");
          NSInteger pos = (30 + (backwards ? 2 : 0) + d) % 3;
          FN_CHECK(s.resultCount == 3 && s.highlightedResultIndex == pos && s.pendingDelta == 0 && !s.searching);
          FN_CHECK(ss.selected == 11 * (pos + 1) && ss.scrolls == 1 && ss.highlights == 1 && ss.paints == 3);
          for (int k = 0; k < 5; k++) {
            BOOL dir = (k % 2 == 1);
            [s stepBackwards:dir];
            pos = (pos + (dir ? 2 : 1)) % 3;
            FN_CHECK(s.highlightedResultIndex == pos && ss.selected == 11 * (pos + 1));
          }
          mb_web_clear_find(v);
          FN_CHECK(!v.findSession && !s.searching && s.matches.count == 0 && ss.clears == 2);
          mock_emit(ss.agg, @"q");
          FN_CHECK(ss.highlights == 6 && ss.scrolls == 6 && s.resultCount == 0);
        }
      }
    }

    // 2. Stale owner/gen/closed/released/superseded/cleared aggregator rejection.
    for (int stale = 0; stale < 5; stale++) {
      @autoreleasepool {
        MBWebView *v __attribute__((objc_precise_lifetime)) = [MBWebView new];
        v.findGen = 1;
        MBMockSearchable *ss = [MBMockSearchable new];
        MBWebFindSession *s __attribute__((objc_precise_lifetime)) =
            [[MBWebFindSession alloc] initWithOwner:v gen:1 searchable:(id)ss];
        v.findSession = s;
        [s startQuery:@"q" backwards:YES];
        MBWebFindAggregator *old = ss.agg;
        switch (stale) {
          case 0: v.findGen++; break;
          case 1: v.closed = YES; break;
          case 2: v = nil; break;
          case 3: [s startQuery:@"other" backwards:NO]; break;
          case 4: mb_web_clear_find(v); break;
        }
        mock_emit(old, @"q");
        FN_CHECK(old.hits.count == 0 && ss.scrolls == 0 && ss.highlights == 0);
        if (stale < 3) {
          [s stepBackwards:YES];
          FN_CHECK(s.pendingDelta == 0);
        }
        if (stale == 3) {
          mock_emit(ss.agg, @"other");
          FN_CHECK(ss.scrolls == 1 && ss.selected == 11);
        }
      }
    }

    // 3. Aggregator does not strongly retain MBWebFindSession.
    __weak MBWebFindSession *gone = nil;
    MBMockSearchable *retained = [MBMockSearchable new];
    @autoreleasepool {
      MBWebView *v __attribute__((objc_precise_lifetime)) = [MBWebView new];
      MBWebFindSession *s __attribute__((objc_precise_lifetime)) =
          [[MBWebFindSession alloc] initWithOwner:v gen:0 searchable:(id)retained];
      [s startQuery:@"q" backwards:NO];
      gone = s;
    }
    FN_CHECK(gone == nil && retained.agg.owner == nil);
    mock_emit(retained.agg, @"q");
    FN_CHECK(retained.scrolls == 0 && retained.highlights == 0);

    // 4. Background-thread stale vs fresh aggregator emission marshals cleanly to main thread.
    MBWebView *bgV = [MBWebView new];
    MBMockSearchable *bgSrc = [MBMockSearchable new];
    MBWebFindSession *s0 = [[MBWebFindSession alloc] initWithOwner:bgV gen:0 searchable:(id)bgSrc];
    bgV.findSession = s0;
    [s0 startQuery:@"q" backwards:NO];
    MBWebFindAggregator *bgOld = bgSrc.agg;
    mb_web_clear_find(bgV);
    MBWebFindSession *s1 = [[MBWebFindSession alloc] initWithOwner:bgV gen:bgV.findGen searchable:(id)bgSrc];
    bgV.findSession = s1;
    [s1 startQuery:@"q" backwards:YES];
    [s1 stepBackwards:YES];
    MBWebFindAggregator *bgNew = bgSrc.agg;
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
      mock_emit(bgOld, @"q");
      mock_emit(bgNew, @"q");
      dispatch_async(dispatch_get_main_queue(), ^{
        FN_CHECK(bgOld.hits.count == 0);
        FN_CHECK(bgV.findSession == s1 && s1.resultCount == 3 && s1.highlightedResultIndex == 1 &&
                 bgSrc.scrolls == 1 && bgSrc.selected == 22);
        mb_web_clear_find(bgV);
        fprintf(stdout, "FIND INFO unit_checks=ok\n");
        fflush(stdout);
        done();
      });
    });
    return;
  }
  done();
}

static UIView *find_canvas_view(UIView *root) {
  if ([NSStringFromClass(root.class) isEqualToString:@"MBView"]) return root;
  for (UIView *sub in root.subviews) {
    UIView *hit = find_canvas_view(sub);
    if (hit) return hit;
  }
  return nil;
}

static BOOL started;
static int g_port;
static int32_t g_vid;
static MBNative *g_v;
static UIView *g_canvas;
static NSTimer *g_focusTimer;
static int g_focusSamples;
static int g_focusLost;
static int g_navShown;
static NSHashTable<id> *g_weakSessions;
static int g_pollCount;

static void after_ms(double ms, dispatch_block_t block) {
  dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(ms * 1e6)), dispatch_get_main_queue(), block);
}

static void check_focus(void) {
  if (!g_canvas) return;
  g_focusSamples++;
  if (!g_canvas.isFirstResponder) g_focusLost++;
  if (@available(iOS 16.0, *)) {
    if (g_v && g_v.web && g_v.web.findInteraction.isFindNavigatorVisible) g_navShown++;
  }
}

static void tell_find(const char *utf8) {
  check_focus();
  mb_host_view_tell(g_vid, 9, mstr(utf8));
  if (@available(iOS 16.0, *)) {
    if (g_weakSessions && g_v && g_v.findSession) {
      [g_weakSessions addObject:g_v.findSession];
    }
  }
  check_focus();
}

static NSInteger cur_count(void) {
  if (@available(iOS 16.0, *)) {
    return (g_v && g_v.findSession) ? g_v.findSession.resultCount : -1;
  }
  return -1;
}

static NSInteger cur_idx(void) {
  if (@available(iOS 16.0, *)) {
    if (!g_v || !g_v.findSession) return -1;
    NSInteger i = g_v.findSession.highlightedResultIndex;
    return i == NSNotFound ? -1 : i;
  }
  return -1;
}

static double cur_y(void) { return (g_v && g_v.web) ? (double)g_v.web.scrollView.contentOffset.y : -1.0; }
static double cur_h(void) { return (g_v && g_v.web) ? (double)g_v.web.scrollView.bounds.size.height : 0.0; }

static BOOL row_visible(double rowY) {
  double y = cur_y(), h = cur_h();
  double mid = rowY + 12.0;
  return y <= mid && mid < y + h;
}

static void finish_test(void) {
  [g_focusTimer invalidate];
  g_focusTimer = nil;
  FN_CHECK(g_focusSamples > 10);
  FN_CHECK(g_focusLost == 0);
  FN_CHECK(g_navShown == 0);
  fprintf(stdout, "FIND INFO samples=%d lost=%d nav=%d\n", g_focusSamples, g_focusLost, g_navShown);
  fflush(stdout);
  if (failed) {
    fprintf(stderr, "FIND FAIL: one or more checks failed\n");
    fflush(stderr);
    mb_host_exit(1);
  } else {
    fprintf(stdout, "FIND PASS\n");
    fflush(stdout);
    mb_host_exit(0);
  }
}

// Phase 6: 24 zero-hit searches -> close -> verify all tracked sessions release (live == 0).
static void step_lifetime_close(int idx) {
  if (idx < 24) {
    char q[32];
    snprintf(q, sizeof q, "fmissing%d", idx);
    tell_find(q);
    after_ms(60, ^{ step_lifetime_close(idx + 1); });
    return;
  }
  after_ms(500, ^{
    tell_find("");
    FN_CHECK(g_v.scripts.count == 0);
    FN_CHECK(g_v.web.configuration.userContentController.userScripts.count == 0);
    tell_find("fNewPage");
    after_ms(350, ^{
      [g_v webViewWebContentProcessDidTerminate:g_v.web];
      FN_CHECK(g_v.findQuery == nil);
      if (@available(iOS 16.0, *)) FN_CHECK(g_v.findSession == nil);
      mb_host_view_close(g_vid);
      tell_find("fneedle");
      tell_find("");
      mb_host_view_close(g_vid);
      FN_CHECK(g_v.closed);
      FN_CHECK(g_v.findQuery == nil);
      if (@available(iOS 16.0, *)) FN_CHECK(g_v.findSession == nil);
      g_v = nil;
      after_ms(1800, ^{
        NSUInteger live = 0;
        @autoreleasepool {
          live = g_weakSessions.allObjects.count;
        }
        fprintf(stdout, "FIND INFO lifetime_live=%lu\n", (unsigned long)live);
        fflush(stdout);
        FN_CHECK(live == 0);
        finish_test();
      });
    });
  });
}

// Phase 5: Dynamic text retry without clear + navigation/reload resets.
static void step_dynamic_and_nav(void) {
  char dynUrl[128];
  snprintf(dynUrl, sizeof dynUrl, "http://127.0.0.1:%d/dyn", g_port);
  mb_host_view_site_load(g_vid, mstr(dynUrl));
  after_ms(350, ^{
    FN_CHECK(g_v.findQuery == nil);
    if (@available(iOS 16.0, *)) FN_CHECK(g_v.findSession == nil);
    tell_find("flaterword");
    after_ms(300, ^{
      FN_CHECK(cur_count() == 0 && cur_idx() == -1);
      after_ms(1000, ^{
        tell_find("flaterword");
        after_ms(450, ^{
          fprintf(stdout, "FIND INFO dyn_retry count=%ld idx=%ld y=%.1f\n",
                  (long)cur_count(), (long)cur_idx(), cur_y());
          fflush(stdout);
          FN_CHECK(cur_count() == 1 && cur_idx() == 0);
          FN_CHECK(cur_y() > 1500.0);
          mb_host_view_control(g_vid, 7, 0);
          after_ms(350, ^{
            FN_CHECK(g_v.findQuery == nil);
            if (@available(iOS 16.0, *)) FN_CHECK(g_v.findSession == nil);
            char twoUrl[128];
            snprintf(twoUrl, sizeof twoUrl, "http://127.0.0.1:%d/two", g_port);
            mb_host_view_site_load(g_vid, mstr(twoUrl));
            after_ms(450, ^{
              g_weakSessions = [NSHashTable weakObjectsHashTable];
              step_lifetime_close(0);
            });
          });
        });
      });
    });
  });
}

// Phase 4b: Post-clear / post-miss / sync / queue / JS / anchor / touch handoff / host-animation regressions.
static void step_post_clear_queue(int idx);
static void step_post_clear_js_and_motion(void);
static void step_input_handoff_and_link(BOOL withScrollOpt);

static void step_post_clear_start(void) {
  char mainUrl[128];
  snprintf(mainUrl, sizeof mainUrl, "http://127.0.0.1:%d/", g_port);
  mb_host_view_site_load(g_vid, mstr(mainUrl));
  after_ms(450, ^{ step_post_clear_queue(0); });
}

static void step_post_clear_queue(int idx) {
  // -1 = same-stack inline, 0 = next dispatch_async(main), >0 = delayed ms after clear.
  static const int kDelays[] = {-1, 0, 16, 100, 550};
  int nDelays = (int)(sizeof kDelays / sizeof *kDelays);
  if (idx >= nDelays) {
    step_post_clear_js_and_motion();
    return;
  }
  int ms = kDelays[idx];
  tell_find("");
  [g_v.web.scrollView setContentOffset:CGPointZero animated:NO];
  tell_find("fneedle");
  after_ms(450, ^{
    FN_CHECK(cur_count() == 3 && cur_idx() == 0 && row_visible(80.0));
    tell_find("");
    dispatch_block_t scrollAndCheck = ^{
      [g_v.web.scrollView setContentOffset:CGPointMake(0, 1200) animated:NO];
      FN_CHECK(fabs(cur_y() - 1200.0) < 1.0);
      after_ms(300, ^{
        FN_CHECK(fabs(cur_y() - 1200.0) < 1.0);
        step_post_clear_queue(idx + 1);
      });
    };
    if (ms < 0) scrollAndCheck();
    else if (ms == 0) dispatch_async(dispatch_get_main_queue(), scrollAndCheck);
    else after_ms((double)ms, scrollAndCheck);
  });
}

static void step_post_clear_js_and_motion(void) {
  // 1. Settled visible hit -> clear -> JS window.scrollTo(0, 1200).
  tell_find("");
  [g_v.web.scrollView setContentOffset:CGPointZero animated:NO];
  tell_find("fneedle");
  after_ms(400, ^{
    tell_find("");
    after_ms(250, ^{
      [g_v.web evaluateJavaScript:@"window.scrollTo(0,1200);window.scrollY"
                completionHandler:^(id r, NSError *e) {
                  (void)r; (void)e;
                }];
      after_ms(400, ^{
        FN_CHECK(fabs(cur_y() - 1200.0) < 2.0);
        // 2. Settled visible hit -> clear -> #dest anchor jump.
        [g_v.web.scrollView setContentOffset:CGPointZero animated:NO];
        tell_find("fneedle");
        after_ms(400, ^{
          tell_find("");
          after_ms(250, ^{
            [g_v.web evaluateJavaScript:@"location.hash='dest';location.hash"
                      completionHandler:^(id r, NSError *e) {
                        (void)r; (void)e;
                      }];
            after_ms(400, ^{
              FN_CHECK(cur_y() >= 1700.0);
              // 3. Hit -> zero-hit miss (no explicit clear) -> JS window.scrollTo(0, 1200).
              [g_v.web.scrollView setContentOffset:CGPointZero animated:NO];
              tell_find("fneedle");
              after_ms(350, ^{
                tell_find("fnot-here");
                after_ms(350, ^{
                  FN_CHECK(cur_count() == 0 && cur_idx() == -1);
                  [g_v.web evaluateJavaScript:@"window.scrollTo(0,1200);window.scrollY"
                            completionHandler:^(id r, NSError *e) {
                              (void)r; (void)e;
                            }];
                  after_ms(400, ^{
                    FN_CHECK(fabs(cur_y() - 1200.0) < 2.0);
                    // 4. Warm reverse (fneedle + bneedle) -> settle -> same-stack clear + setContentOffset(1200).
                    [g_v.web.scrollView setContentOffset:CGPointZero animated:NO];
                    tell_find("fneedle");
                    after_ms(350, ^{
                      tell_find("fneedle");
                      tell_find("bneedle");
                      after_ms(350, ^{
                        tell_find("");
                        [g_v.web.scrollView setContentOffset:CGPointMake(0, 1200) animated:NO];
                        FN_CHECK(fabs(cur_y() - 1200.0) < 1.0);
                        after_ms(300, ^{
                          FN_CHECK(fabs(cur_y() - 1200.0) < 1.0);
                          // 5. Host animated scroll preserved during cold zero-hit find, miss clear, and settled hit clear.
                          [g_v.web.scrollView setContentOffset:CGPointZero animated:NO];
                          [g_v.web.scrollView setContentOffset:CGPointMake(0, 1200) animated:YES];
                          after_ms(80, ^{
                            FN_CHECK(cur_y() > 0.0 && cur_y() < 1200.0);
                            tell_find("fnot-here");
                            after_ms(700, ^{
                              FN_CHECK(fabs(cur_y() - 1200.0) < 1.0);
                              [g_v.web.scrollView setContentOffset:CGPointZero animated:NO];
                              [g_v.web.scrollView setContentOffset:CGPointMake(0, 1200) animated:YES];
                              after_ms(80, ^{
                                tell_find("");
                                after_ms(700, ^{
                                  FN_CHECK(fabs(cur_y() - 1200.0) < 1.0);
                                  [g_v.web.scrollView setContentOffset:CGPointZero animated:NO];
                                  tell_find("fneedle");
                                  after_ms(400, ^{
                                    [g_v.web.scrollView setContentOffset:CGPointMake(0, 1200) animated:YES];
                                    after_ms(80, ^{
                                      tell_find("");
                                      after_ms(700, ^{
                                        FN_CHECK(fabs(cur_y() - 1200.0) < 1.0);
                                        // 6. Hot-window multi-step & animated host scrolls right after clear/miss, plus
                                        //    standalone single find followed 50ms later by host/JS scroll, must NEVER snap back.
                                        [g_v.web.scrollView setContentOffset:CGPointZero animated:NO];
                                        tell_find("fneedle");
                                        after_ms(50, ^{
                                          tell_find("");
                                          after_ms(10, ^{
                                            [g_v.web.scrollView setContentOffset:CGPointMake(0, 400) animated:NO];
                                            FN_CHECK(fabs(cur_y() - 400.0) < 1.0);
                                            after_ms(20, ^{
                                              [g_v.web.scrollView setContentOffset:CGPointMake(0, 900) animated:NO];
                                              FN_CHECK(fabs(cur_y() - 900.0) < 1.0);
                                              after_ms(300, ^{
                                                FN_CHECK(fabs(cur_y() - 900.0) < 1.0);
                                                [g_v.web.scrollView setContentOffset:CGPointZero animated:NO];
                                                tell_find("fneedle");
                                                after_ms(50, ^{
                                                  tell_find("");
                                                  after_ms(15, ^{
                                                    [g_v.web.scrollView setContentOffset:CGPointMake(0, 1200) animated:YES];
                                                    after_ms(700, ^{
                                                      FN_CHECK(fabs(cur_y() - 1200.0) < 1.0);
                                                      // Standalone single find (after >550ms idle) -> 50ms later host scroll stays at 1200.
                                                      [g_v.web.scrollView setContentOffset:CGPointZero animated:NO];
                                                      after_ms(600, ^{
                                                        tell_find("fneedle");
                                                        after_ms(50, ^{
                                                          [g_v.web.scrollView setContentOffset:CGPointMake(0, 1200) animated:NO];
                                                          FN_CHECK(fabs(cur_y() - 1200.0) < 1.0);
                                                          after_ms(600, ^{
                                                            FN_CHECK(fabs(cur_y() - 1200.0) < 1.0);
                                                            // 7. one-hit-again-host: single-hit falpha -> 120ms falpha -> 50ms host scroll stays at 1200.
                                                            tell_find("");
                                                            [g_v.web.scrollView setContentOffset:CGPointZero animated:NO];
                                                            after_ms(300, ^{
                                                              tell_find("falpha");
                                                              after_ms(120, ^{
                                                                tell_find("falpha");
                                                                after_ms(50, ^{
                                                                  [g_v.web.scrollView setContentOffset:CGPointMake(0, 1200) animated:NO];
                                                                  FN_CHECK(fabs(cur_y() - 1200.0) < 1.0);
                                                                  after_ms(700, ^{
                                                                    FN_CHECK(fabs(cur_y() - 1200.0) < 1.0);
                                                                    // 8. two-hit-step-then-host: multi-hit fneedle -> 120ms fneedle -> 50ms host scroll stays at 1200.
                                                                    tell_find("");
                                                                    [g_v.web.scrollView setContentOffset:CGPointZero animated:NO];
                                                                    after_ms(300, ^{
                                                                      tell_find("fneedle");
                                                                      after_ms(120, ^{
                                                                        tell_find("fneedle");
                                                                        after_ms(50, ^{
                                                                          [g_v.web.scrollView setContentOffset:CGPointMake(0, 1200) animated:NO];
                                                                          FN_CHECK(fabs(cur_y() - 1200.0) < 1.0);
                                                                          after_ms(700, ^{
                                                                            FN_CHECK(fabs(cur_y() - 1200.0) < 1.0);
                                                                            tell_find("");
                                                                            fprintf(stdout, "FIND INFO post_clear_and_motion=ok\n");
                                                                            fflush(stdout);
                                                                            step_input_handoff_and_link(NO);
                                                                          });
                                                                        });
                                                                      });
                                                                    });
                                                                  });
                                                                });
                                                              });
                                                            });
                                                          });
                                                        });
                                                      });
                                                    });
                                                  });
                                                });
                                              });
                                            });
                                          });
                                        });
                                      });
                                    });
                                  });
                                });
                              });
                            });
                          });
                        });
                      });
                    });
                  });
                });
              });
            });
          });
        });
      });
    });
  });
}

static void step_input_handoff_and_link(BOOL withScrollOpt) {
  char url[160];
  snprintf(url, sizeof url,
           withScrollOpt ? "http://127.0.0.1:%d/?scrollopt=1\n{\"scroll\":true}" : "http://127.0.0.1:%d/?scrollopt=0",
           g_port);
  int32_t tid = mb_host_view_open(5, mstr(url));
  FN_CHECK(tid > 0);
  mb_host_view_place(tid, 0, 120, 390, 390, 0, 120, 390, 390, 0, 0, 0, 0, 1);
  MBNative *tv = views[@(tid)];
  FN_CHECK(tv != nil && tv.web != nil);
  FN_CHECK(withScrollOpt ? (tv.scrollObserved != nil) : (tv.scrollObserved == nil));
  after_ms(500, ^{
    // Trigger a warm step (queued) then immediately simulate finger-down via MBInputNote.
    mb_host_view_tell(tid, 9, mstr("fneedle"));
    after_ms(400, ^{
      mb_host_view_tell(tid, 9, mstr("bneedle"));
      MBInputNote *note = nil;
      for (UIGestureRecognizer *gr in tv.box.gestureRecognizers) {
        if ([gr isKindOfClass:MBInputNote.class]) { note = (MBInputNote *)gr; break; }
      }
      FN_CHECK(note != nil);
      int64_t seqBefore = tv.inputSeq;
      [note touchesBegan:[NSSet set] withEvent:[[UIEvent alloc] init]];
      FN_CHECK(tv.inputSeq == seqBefore + 1);
      after_ms(300, ^{
        // Queued bneedle scroll was cancelled by finger-down, so viewport stayed at y=0.
        FN_CHECK(tv.web.scrollView.contentOffset.y == 0.0);
        // Clear + click real <a id='lnk' href='#dest'> lands at #dest regardless of opts.scroll.
        mb_host_view_tell(tid, 9, mstr(""));
        [tv.web evaluateJavaScript:@"document.getElementById('lnk').click();location.hash"
                 completionHandler:^(id r, NSError *e) {
                   (void)r; (void)e;
                 }];
        after_ms(400, ^{
          FN_CHECK(tv.web.scrollView.contentOffset.y >= 1700.0);
          mb_host_view_close(tid);
          FN_CHECK(tv.closed);
          if (!withScrollOpt) {
            step_input_handoff_and_link(YES);
          } else {
            fprintf(stdout, "FIND INFO input_handoff_and_link=ok\n");
            fflush(stdout);
            step_dynamic_and_nav();
          }
        });
      });
    });
  });
}

// Phase 4: Same-turn coalesced (-1) and settled (450 ms) reversal & switch on 2-line page (y=320 / y=670).
static void step_near_delays(int idx) {
  static const int kDelays[] = {-1, 450};
  int nDelays = (int)(sizeof kDelays / sizeof *kDelays);
  if (idx >= nDelays * 2) {
    fprintf(stdout, "FIND INFO near_delays=ok\n");
    fflush(stdout);
    step_post_clear_start();
    return;
  }
  int ms = kDelays[idx % nDelays];
  BOOL isSwitch = idx >= nDelays;
  const char *second = isSwitch ? "falpha" : "bneedle";
  tell_find("");
  [g_v.web.scrollView setContentOffset:CGPointZero animated:NO];
  tell_find("fneedle");
  after_ms(400, ^{
    FN_CHECK(cur_count() == 2 && cur_idx() == 0 && row_visible(320.0));
    dispatch_block_t runSecond = ^{
      tell_find(second);
      after_ms(750, ^{
        BOOL ok = (cur_count() == (isSwitch ? 1 : 2) && cur_idx() == 0 && row_visible(320.0));
        if (!ok) {
          fprintf(stderr, "FIND FAIL near_delay ms=%d switch=%d count=%ld idx=%ld y=%.1f h=%.1f\n",
                  ms, isSwitch, (long)cur_count(), (long)cur_idx(), cur_y(), cur_h());
          fflush(stderr);
          failed = 1;
        }
        step_near_delays(idx + 1);
      });
    };
    tell_find("fneedle");
    if (ms < 0) runSecond();
    else after_ms((double)ms, runSecond);
  });
}

static void step_start_near_page(void) {
  char nearUrl[128];
  snprintf(nearUrl, sizeof nearUrl, "http://127.0.0.1:%d/near", g_port);
  mb_host_view_site_load(g_vid, mstr(nearUrl));
  after_ms(400, ^{ step_near_delays(0); });
}

// Phase 3b: Same-turn coalesced (-1) and settled (450 ms) reversal & switch on 3-line page (y=80/1780/3500).
static void step_three_line_delays(int idx) {
  static const int kDelays[] = {-1, 450};
  int nDelays = (int)(sizeof kDelays / sizeof *kDelays);
  if (idx >= nDelays * 2) {
    fprintf(stdout, "FIND INFO three_line_delays=ok\n");
    fflush(stdout);
    step_start_near_page();
    return;
  }
  int ms = kDelays[idx % nDelays];
  BOOL isSwitch = idx >= nDelays;
  const char *second = isSwitch ? "falpha" : "fneedle";
  tell_find("");
  [g_v.web.scrollView setContentOffset:CGPointZero animated:NO];
  tell_find("fneedle");
  after_ms(400, ^{
    FN_CHECK(cur_count() == 3 && cur_idx() == 0 && cur_y() == 0.0);
    dispatch_block_t runSecond = ^{
      tell_find(second);
      after_ms(750, ^{
        BOOL ok = (cur_count() == (isSwitch ? 1 : 3) && cur_idx() == 0 && row_visible(80.0));
        if (!ok) {
          fprintf(stderr, "FIND FAIL three_line_delay ms=%d switch=%d count=%ld idx=%ld y=%.1f h=%.1f\n",
                  ms, isSwitch, (long)cur_count(), (long)cur_idx(), cur_y(), cur_h());
          fflush(stderr);
          failed = 1;
        }
        step_three_line_delays(idx + 1);
      });
    };
    tell_find("bneedle");
    if (ms < 0) runSecond();
    else after_ms((double)ms, runSecond);
  });
}

// Phase 3a: Warm-session same-turn cancellation/switch/reversal (backward & forward symmetric groups + cancel-b).
static void step_warm_same_turn(int idx) {
  static const struct {
    const char *firstStep;
    const char *secondTell;
    int expectCount;  // -1 cleared, 0 miss, 1 alpha, 3 needle
    int expectIdx;
  } kCases[] = {
      {"bneedle", "", -1, -1},          // clearonly / cancel-b
      {"bneedle", "fnot-here", 0, -1},  // missonly
      {"bneedle", "falpha", 1, 0},      // switchonly
      {"bneedle", "fneedle", 3, 0},     // quick
      {"fneedle", "", -1, -1},          // forward clear
      {"fneedle", "fnot-here", 0, -1},  // forward miss
      {"fneedle", "falpha", 1, 0},      // forward switch
      {"fneedle", "bneedle", 3, 0},     // forward opposite
  };
  int nCases = (int)(sizeof kCases / sizeof *kCases);
  if (idx >= nCases) {
    // Verify a spaced single step still scrolls cleanly to the offscreen match.
    tell_find("");
    [g_v.web.scrollView setContentOffset:CGPointZero animated:NO];
    tell_find("fneedle");
    after_ms(400, ^{
      tell_find("bneedle");
      after_ms(750, ^{
        FN_CHECK(cur_count() == 3 && cur_idx() == 2 && row_visible(3500.0));
        fprintf(stdout, "FIND INFO warm_same_turn=ok\n");
        fflush(stdout);
        step_three_line_delays(0);
      });
    });
    return;
  }
  tell_find("");
  [g_v.web.scrollView setContentOffset:CGPointZero animated:NO];
  tell_find("fneedle");
  after_ms(450, ^{
    FN_CHECK(cur_count() == 3 && cur_idx() == 0 && cur_y() == 0.0);
    tell_find(kCases[idx].firstStep);
    tell_find(kCases[idx].secondTell);
    after_ms(900, ^{
      BOOL posOk = (kCases[idx].expectIdx < 0) ? (cur_y() == 0.0) : row_visible(80.0);
      BOOL ok = (cur_count() == kCases[idx].expectCount && cur_idx() == kCases[idx].expectIdx && posOk);
      if (!ok) {
        fprintf(stderr, "FIND FAIL warm_case=%d (%s -> %s) count=%ld idx=%ld y=%.1f h=%.1f\n",
                idx, kCases[idx].firstStep, kCases[idx].secondTell,
                (long)cur_count(), (long)cur_idx(), cur_y(), cur_h());
        fflush(stderr);
        failed = 1;
      }
      step_warm_same_turn(idx + 1);
    });
  });
}

// Phase 2b: Cold stale cancel/word-change, fast-typing restart, and reverse word switch from bottom/middle.
static void step_stale_and_reverse(void) {
  tell_find("");
  [g_v.web.scrollView setContentOffset:CGPointZero animated:NO];
  // Same-turn fgamma -> "" must not scroll.
  tell_find("fgamma");
  tell_find("");
  after_ms(650, ^{
    FN_CHECK(g_v.findQuery == nil && cur_count() == -1 && cur_y() == 0.0);
    // Same-turn fgamma -> fnot-here must not scroll.
    tell_find("fgamma");
    tell_find("fnot-here");
    after_ms(650, ^{
      FN_CHECK([g_v.findQuery isEqualToString:@"not-here"] && cur_count() == 0 && cur_y() == 0.0);
      // Same-turn ffooter -> falpha must stay at alpha (top).
      tell_find("ffooter");
      tell_find("falpha");
      after_ms(650, ^{
        FN_CHECK([g_v.findQuery isEqualToString:@"alpha"] && cur_count() == 1 && cur_idx() == 0 && cur_y() == 0.0);
        // Fast-typing sequence followed by clear -> fneedle must start at #1 (idx=0).
        tell_find("fneedle");
        tell_find("bneedle");
        after_ms(450, ^{
          tell_find("falpha");
          tell_find("fneedle");
          tell_find("fgamma");
          after_ms(450, ^{
            tell_find("falpha");
            tell_find("");
            after_ms(550, ^{
              [g_v.web.scrollView setContentOffset:CGPointZero animated:NO];
              tell_find("fneedle");
              after_ms(550, ^{
                fprintf(stdout, "FIND INFO fast_restart count=%ld idx=%ld y=%.1f\n",
                        (long)cur_count(), (long)cur_idx(), cur_y());
                fflush(stdout);
                FN_CHECK(cur_count() == 3 && cur_idx() == 0 && row_visible(80.0));
                // Reverse word switch from bottom (fgamma -> bneedle) & middle (fbeta -> bneedle).
                tell_find("fgamma");
                after_ms(650, ^{
                  FN_CHECK(cur_count() == 1 && cur_idx() == 0 && cur_y() > 2500.0);
                  tell_find("bneedle");
                  after_ms(650, ^{
                    fprintf(stdout, "FIND INFO reverse_from_gamma count=%ld idx=%ld y=%.1f h=%.1f\n",
                            (long)cur_count(), (long)cur_idx(), cur_y(), cur_h());
                    fflush(stdout);
                    FN_CHECK(cur_count() == 3 && cur_idx() == 2 && row_visible(3500.0));
                    tell_find("fbeta");
                    after_ms(550, ^{
                      tell_find("bneedle");
                      after_ms(650, ^{
                        FN_CHECK(cur_count() == 3 && cur_idx() == 2 && row_visible(3500.0));
                        step_warm_same_turn(0);
                      });
                    });
                  });
                });
              });
            });
          });
        });
      });
    });
  });
}

// Phase 2a: Basic stepping, wrap, initial backward, single-char ASCII/CJK/emoji/regex & in-flight pendingDelta.
static void step_basic(void) {
  uint64_t g0 = g_v.findGen;
  tell_find("f");
  tell_find("zneedle");
  FN_CHECK(g_v.findQuery == nil && g_v.findGen == g0);

  // Single ASCII char ("fg" matches only "gamma" at y=3500).
  tell_find("fg");
  after_ms(450, ^{
    FN_CHECK(cur_count() == 1 && cur_idx() == 0 && row_visible(3500.0));
    // Single CJK char, emoji, regex metachars.
    tell_find("f\xE7\x8C\xAB");
    after_ms(450, ^{
      FN_CHECK(cur_count() == 1 && cur_idx() == 0);
      tell_find("f\xF0\x9F\xA7\xAA");
      after_ms(450, ^{
        FN_CHECK(cur_count() == 1 && cur_idx() == 0);
        tell_find("f+?[]");
        after_ms(450, ^{
          FN_CHECK(cur_count() == 1 && cur_idx() == 0);
          // Zero-hit + step stays empty.
          tell_find("fnot-here");
          after_ms(350, ^{
            FN_CHECK(cur_count() == 0 && cur_idx() == -1);
            tell_find("fnot-here");
            after_ms(250, ^{
              FN_CHECK(cur_count() == 0 && cur_idx() == -1);
              // In-flight direction accumulation: same-turn fneedle + fneedle on fresh search lands on idx=1.
              tell_find("");
              [g_v.web.scrollView setContentOffset:CGPointZero animated:NO];
              tell_find("fneedle");
              tell_find("fneedle");
              after_ms(600, ^{
                FN_CHECK(cur_count() == 3 && cur_idx() == 1 && row_visible(1780.0));
                // Step 2 -> 3 -> wrap 1 -> back wrap 3 -> back 2.
                tell_find("fneedle");
                after_ms(450, ^{
                  FN_CHECK(cur_idx() == 2 && row_visible(3500.0));
                  tell_find("fneedle");
                  after_ms(450, ^{
                    FN_CHECK(cur_idx() == 0 && row_visible(80.0));
                    tell_find("bneedle");
                    after_ms(450, ^{
                      FN_CHECK(cur_idx() == 2 && row_visible(3500.0));
                      tell_find("bneedle");
                      after_ms(450, ^{
                        FN_CHECK(cur_idx() == 1 && row_visible(1780.0));
                        // Clear + initial backward starts at #3 (idx=2) with match visible.
                        tell_find("");
                        after_ms(250, ^{
                          [g_v.web.scrollView setContentOffset:CGPointZero animated:NO];
                          tell_find("bneedle");
                          after_ms(500, ^{
                            FN_CHECK(cur_count() == 3 && cur_idx() == 2 && row_visible(3500.0));
                            step_stale_and_reverse();
                          });
                        });
                      });
                    });
                  });
                });
              });
            });
          });
        });
      });
    });
  });
}

static void poll_ready(void) {
  g_pollCount++;
  if (g_pollCount > 200) {
    FN_CHECK(NO);
    finish_test();
    return;
  }
  if (g_v && g_v.loaded && g_v.web.scrollView.contentSize.height > 4000.0) {
    mb_host_set_ime(1, 10, 10, 200, 32, mstr(""), 0, 0);
    after_ms(250, ^{
      for (UIScene *sc in UIApplication.sharedApplication.connectedScenes) {
        if ([sc isKindOfClass:UIWindowScene.class]) {
          for (UIWindow *w in ((UIWindowScene *)sc).windows) {
            UIView *c = find_canvas_view(w);
            if (c) { g_canvas = c; break; }
          }
        }
      }
      FN_CHECK(g_canvas != nil && g_canvas.isFirstResponder);
      g_focusTimer = [NSTimer scheduledTimerWithTimeInterval:0.02
                                                     repeats:YES
                                                       block:^(NSTimer *t) {
                                                         (void)t;
                                                         check_focus();
                                                       }];
      run_unit_checks(^{ step_basic(); });
    });
    return;
  }
  after_ms(100, ^{ poll_ready(); });
}

static void start_test(void) {
  g_port = start_server();
  FN_CHECK(g_port > 0);
  if (g_port <= 0) {
    finish_test();
    return;
  }
  char url[128];
  snprintf(url, sizeof url, "http://127.0.0.1:%d/", g_port);
  g_vid = mb_host_view_open(5, mstr(url));
  FN_CHECK(g_vid > 0);
  mb_host_view_place(g_vid, 0, 120, 390, 390, 0, 120, 390, 390, 0, 0, 0, 0, 1);
  g_v = views[@(g_vid)];
  FN_CHECK(g_v != nil && g_v.web != nil);
  after_ms(150, ^{ poll_ready(); });
}

static void on_frame(int32_t w, double width, double height, double scale, double dt) {
  (void)w; (void)width; (void)height; (void)scale; (void)dt;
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
  mb_host_run(mstr("BrowserFindTest"), on_frame, on_ptr, on_wheel, on_key, on_text);
  return 0;
}
