// A site: its scheme's requests answered by the app, its offline rules and its state (apple_web.h).
#pragma once

// ---- a site (kind 3): its own scheme's requests answered by the app ----

@interface MBSiteHandler : NSObject <WKURLSchemeHandler>
@property(nonatomic, weak) MBNative *view;
@end

@implementation MBSiteHandler
- (void)webView:(WKWebView *)wv startURLSchemeTask:(id<WKURLSchemeTask>)task {
  MBNative *v = self.view;
  if (!v || v.closed) {
    [task didFailWithError:[NSError errorWithDomain:NSURLErrorDomain code:NSURLErrorCancelled userInfo:nil]];
    return;
  }
  NSURLRequest *r = task.request;
  MBSiteReq *q = [MBSiteReq new];
  q.rid = ++v.nextReq;
  q.task = task;
  q.url = r.URL;
  NSData *body = r.HTTPBody;
  if (!body && r.HTTPBodyStream) {
    NSMutableData *all = [NSMutableData new];
    NSInputStream *in = r.HTTPBodyStream;
    [in open];
    uint8_t buf[16384];
    NSInteger n;
    while ((n = [in read:buf maxLength:sizeof buf]) > 0) [all appendBytes:buf length:(NSUInteger)n];
    [in close];
    body = all;
  }
  q.body = body ?: [NSData data];
  v.reqs[@(q.rid)] = q;
  NSURLComponents *c = [NSURLComponents componentsWithURL:r.URL resolvingAgainstBaseURL:NO];
  NSString *path = c.percentEncodedPath.length ? c.percentEncodedPath : @"/";
  if (c.percentEncodedQuery) path = [NSString stringWithFormat:@"%@?%@", path, c.percentEncodedQuery];
  NSMutableArray *hs = [NSMutableArray new];
  BOOL page = r.mainDocumentURL && [r.mainDocumentURL isEqual:r.URL];
  [r.allHTTPHeaderFields enumerateKeysAndObjectsUsingBlock:^(NSString *k, NSString *val, BOOL *stop) {
    [hs addObject:@[ k, val ]];
  }];
  NSString *accept = [r valueForHTTPHeaderField:@"Accept"];
  if ([accept hasPrefix:@"text/html"]) page = YES;
  [v say:@{@"req" : @(q.rid), @"method" : r.HTTPMethod ?: @"GET", @"path" : path, @"headers" : hs, @"page" : @(page)}];
  // the site waits on the app's answer now (apple.h's mb_host_outside, 0)
  mb_host_outside(MB_OUTSIDE_VIEW, v.vid, 0);
  // no head after headWaitMs: the app told (it answers it), the request still waiting
  __weak MBNative *wv2 = v;
  __weak MBSiteReq *wq = q;
  dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(v.headWaitMs * NSEC_PER_MSEC)), dispatch_get_main_queue(), ^{
    MBNative *vv = wv2;
    MBSiteReq *qq = wq;
    if (vv && qq && !vv.closed && !qq.headed && !qq.gone && vv.reqs[@(qq.rid)] == qq) [vv say:@{@"late" : @(qq.rid)}];
  });
}

- (void)webView:(WKWebView *)wv stopURLSchemeTask:(id<WKURLSchemeTask>)task {
  MBNative *v = self.view;
  for (NSNumber *k in v.reqs.allKeys) {
    MBSiteReq *q = v.reqs[k];
    if (q.task != task) continue;
    q.gone = YES;
    [v.reqs removeObjectForKey:k];
    [v say:@{@"gone" : k}];
  }
}
@end

static BOOL browser_flag_ok(id x);

// A site's settings past its start and a line break (ui's NativeView::site: `{"media_ask":true,"bridged":false}`): one
// JSON object whose `media_ask` (default NO) and `bridged` (default YES), if there, are true or false and nothing else
// in it (browser_settings.h's mb_site_settings_opts, the same rule); NO where refused (the view not opened).
static BOOL site_arg(NSString *arg, NSString **start, BOOL *mediaAsk, BOOL *bridged) {
  *start = arg;
  *mediaAsk = NO;
  *bridged = YES;
  NSRange nl = [arg rangeOfString:@"\n"];
  if (nl.location == NSNotFound) return YES;
  NSString *head = [arg substringToIndex:nl.location], *rest = [arg substringFromIndex:NSMaxRange(nl)];
  for (NSUInteger i = 0; i < head.length; i++)
    if ([head characterAtIndex:i] == '\r' || [head characterAtIndex:i] == 0) return NO;
  for (NSUInteger i = 0; i < rest.length; i++)
    if ([rest characterAtIndex:i] < 0x20) return NO;
  NSData *d = [rest dataUsingEncoding:NSUTF8StringEncoding];
  id o = d ? [NSJSONSerialization JSONObjectWithData:d options:0 error:nil] : nil;
  if (![o isKindOfClass:NSDictionary.class]) return NO;
  for (id k in (NSDictionary *)o)
    if (![k isEqual:@"media_ask"] && ![k isEqual:@"bridged"]) return NO;
  id ma = o[@"media_ask"];
  if (!browser_flag_ok(ma)) return NO;
  id br = o[@"bridged"];
  if (!browser_flag_ok(br)) return NO;
  *start = head;
  *mediaAsk = [ma boolValue];
  *bridged = br ? [br boolValue] : YES;
  return YES;
}

// An unbridged site (an untrusted offline preview) reaches no network, whatever its page's CSP says, a preconnect
// included: two locks, as measured on WKWebView (apple_views_test.m's run_unbridged_site_offline):
// - its store, its own and kept nowhere, sends every connection to a proxy that is not there (`invar.invalid`, a name
//   that never resolves; no other way tried), so it connects to no host itself. Network.framework never
//   proxies loopback, the device's own addresses nor link-local ones (169.254/16) though: those go straight;
// - so its page loads nothing of http, https, ws or wss at all (a content rule list: WebKit blocks it before any
//   connection, the preconnects included), its own scheme, about: and blob: untouched.
// The store nil where the system has no proxy for one (before macOS 14 / iOS 17): the site not opened.
static WKWebsiteDataStore *offline_site_store(void) {
  if (@available(macOS 14.0, iOS 17.0, *)) {
    nw_endpoint_t ep = nw_endpoint_create_host("invar.invalid", "1");
    nw_proxy_config_t proxy = ep ? nw_proxy_config_create_http_connect(ep, nil) : nil;
    if (!proxy) return nil;
    nw_proxy_config_set_failover_allowed(proxy, false);
    WKWebsiteDataStore *ds = [WKWebsiteDataStore nonPersistentDataStore];
    ds.proxyConfigurations = @[ proxy ];
    return ds;
  }
  return nil;
}

static NSString *const kOfflineRules = @"[{\"trigger\":{\"url-filter\":\"^https?:\"},\"action\":{\"type\":\"block\"}},"
                                       @"{\"trigger\":{\"url-filter\":\"^wss?:\"},\"action\":{\"type\":\"block\"}}]";
static WKContentRuleList *offline_rules;                  // compiled once
static NSMutableArray<MBNative *> *offline_rules_waiting;  // the sites waiting on them (nil: not being compiled)

// Site `v` (unbridged) given the offline rules: at once where compiled, else once they are (WebKit compiles them only
// asynchronously), its page loading nothing meanwhile (site_go keeps its address). Where they fail to compile its page
// never loads (said in the log; the next unbridged site tries again).
static void offline_site_rules(MBNative *v) {
  if (offline_rules) {
    [v.web.configuration.userContentController addContentRuleList:offline_rules];
    return;
  }
  v.offlineWaiting = YES;
  if (offline_rules_waiting) {
    [offline_rules_waiting addObject:v];
    return;
  }
  offline_rules_waiting = [NSMutableArray arrayWithObject:v];
  [WKContentRuleListStore.defaultStore
      compileContentRuleListForIdentifier:@"invar-offline-site"
                   encodedContentRuleList:kOfflineRules
                        completionHandler:^(WKContentRuleList *rules, NSError *e) {
                          NSArray<MBNative *> *waiting = offline_rules_waiting;
                          offline_rules_waiting = nil;
                          offline_rules = rules;
                          for (MBNative *w in waiting) {
                            if (w.closed || !w.web) continue;
                            if (!rules) {
                              // (failed, told as a page that could not load: never loaded, nothing kept for later)
                              vlog(@"view %d: unbridged site not loaded: no offline rules (%@)", w.vid,
                                   e.localizedDescription ?: @"none");
                              w.offlineWait = nil;
                              w.failed = YES;
                              [w tell:-1];
                              mb_host_request_frame();
                              continue;
                            }
                            [w.web.configuration.userContentController addContentRuleList:rules];
                            w.offlineWaiting = NO;
                            NSURL *u = w.offlineWait;
                            w.offlineWait = nil;
                            if (u) [w.web loadRequest:[NSURLRequest requestWithURL:u]];
                          }
                        }];
}

// Site `v` loads `u` (its own scheme's): an unbridged one's kept till its offline rules are in place.
static void site_go(MBNative *v, NSURL *u) {
  if (!u) return;
  if (v.offlineWaiting) {
    if (!v.failed) v.offlineWait = u;
    return;
  }
  [v.web loadRequest:[NSURLRequest requestWithURL:u]];
}

static MBNative *open_site(int32_t vid, NSString *arg) {
  CFTimeInterval made_from = CACurrentMediaTime();
  NSString *start = nil;
  BOOL mediaAsk = NO;
  BOOL bridged = YES;
  if (!site_arg(arg, &start, &mediaAsk, &bridged)) {
    vlog(@"view %d: site refused its settings", vid);
    return nil;
  }
  WKWebsiteDataStore *store = bridged ? [WKWebsiteDataStore nonPersistentDataStore] : offline_site_store();
  if (!store) {
    vlog(@"view %d: unbridged site refused: no offline network here (macOS 14 / iOS 17 needed)", vid);
    return nil;
  }
  MBNative *v = [MBNative new];
  v.mediaAsk = mediaAsk;
  v.unbridged = !bridged;
  v.mediaAsks = [NSMutableDictionary new];
  // (an unbridged site: nothing of the app's in its page: no message handler, no host script, no audio hook)
  WKWebViewConfiguration *c = bridged ? page_config(v) : [WKWebViewConfiguration new];
  if (!bridged) {
    v.scripts = [NSMutableArray new];
    v.said = [NSMutableArray new];
    v.touchMode = @"all";
    v.headWaitMs = 60000;
  }
  v.reqs = [NSMutableDictionary new];
  v.scale = 1;
  v.handler = [MBSiteHandler new];
  v.handler.view = v;
  c.websiteDataStore = store;
  c.defaultWebpagePreferences.allowsContentJavaScript = YES;
  [c setURLSchemeHandler:v.handler forURLScheme:kSiteScheme];
#if TARGET_OS_IOS
  c.allowsInlineMediaPlayback = YES;
#endif
  WKWebView *wv = [[WKWebView alloc] initWithFrame:CGRectZero configuration:c];
  wv.navigationDelegate = v;
  // (its media capture requests denied unless the app asked for them, `media_ask`; a new window none, as without one)
  wv.UIDelegate = v;
#if TARGET_OS_OSX
  if (@available(macOS 12.0, *)) wv.underPageBackgroundColor = NSColor.whiteColor;
#else
  wv.opaque = YES;
  wv.backgroundColor = UIColor.whiteColor;
  wv.scrollView.backgroundColor = UIColor.whiteColor;
  // (placed by the app, clear of the screen's edges as it lays it out: no inset of the system's safe area again, a
  // white band under the page where the screen's foot is near)
  wv.scrollView.contentInsetAdjustmentBehavior = UIScrollViewContentInsetAdjustmentNever;
#endif
  v.web = wv;
  v.content = wv;
  v.bgRgba = 0xFFFFFFFFu;  // (white, as its web view's)
  NSString *s = start.length ? start : @"/";
  if (!bridged) offline_site_rules(v);
  site_go(v, [NSURL URLWithString:[NSString stringWithFormat:@"%@://svc%@", kSiteScheme, s]]);
  vlog(@"view %d: open site at a path of %lu (%.0f ms)", vid, (unsigned long)s.length,
       (CACurrentMediaTime() - made_from) * 1000);
  return v;
}

// ---- a site's API ----

moonbit_string_t mb_host_view_site_next(int32_t vid) {
  MBNative *v = views[@(vid)];
  if (!v || !is_page(v) || v.said.count == 0) return mb_string_from_ns(@"");
  NSString *e = v.said.firstObject;
  [v.said removeObjectAtIndex:0];
  return mb_string_from_ns(e);
}

moonbit_bytes_t mb_host_view_site_body(int32_t vid, int32_t req) {
  MBNative *v = views[@(vid)];
  NSData *d = v.reqs[@(req)].body;
  moonbit_bytes_t out = moonbit_make_bytes((int32_t)d.length, 0);
  if (d.length) memcpy(out, d.bytes, d.length);
  return out;
}

void mb_host_view_site_head(int32_t vid, int32_t req, int32_t status, moonbit_string_t headers) {
  MBNative *v = views[@(vid)];
  MBSiteReq *q = v.reqs[@(req)];
  if (!q || q.gone || q.headed) return;
  q.headed = YES;
  NSData *d = [mb_ns_from_string(headers) dataUsingEncoding:NSUTF8StringEncoding];
  NSArray *a = d ? [NSJSONSerialization JSONObjectWithData:d options:0 error:nil] : nil;
  NSMutableDictionary *hs = [NSMutableDictionary new];
  for (NSArray *h in [a isKindOfClass:NSArray.class] ? a : @[]) {
    if (h.count != 2) continue;
    NSString *k = h[0], *val = h[1];
    hs[k] = hs[k] ? [NSString stringWithFormat:@"%@, %@", hs[k], val] : val;
  }
  NSHTTPURLResponse *r = [[NSHTTPURLResponse alloc] initWithURL:q.url statusCode:status HTTPVersion:@"HTTP/1.1"
                                                   headerFields:hs];
  [q.task didReceiveResponse:r];
}

void mb_host_view_site_chunk(int32_t vid, int32_t req, moonbit_bytes_t data) {
  MBNative *v = views[@(vid)];
  MBSiteReq *q = v.reqs[@(req)];
  if (!q || q.gone || !q.headed) return;
  [q.task didReceiveData:[NSData dataWithBytes:data length:Moonbit_array_length(data)]];
}

void mb_host_view_site_end(int32_t vid, int32_t req, moonbit_string_t error) {
  MBNative *v = views[@(vid)];
  MBSiteReq *q = v.reqs[@(req)];
  if (!q) return;
  [v.reqs removeObjectForKey:@(req)];
  if (q.gone) return;
  NSString *e = mb_ns_from_string(error);
  if (e.length == 0 && q.headed) {
    [q.task didFinish];
  } else if (!q.headed) {
    // no head: a page that says why, as the Android host's
    NSHTTPURLResponse *r = [[NSHTTPURLResponse alloc] initWithURL:q.url statusCode:502 HTTPVersion:@"HTTP/1.1"
                                                     headerFields:@{@"Content-Type" : @"text/plain; charset=utf-8"}];
    [q.task didReceiveResponse:r];
    [q.task didReceiveData:[(e.length ? e : @"no answer") dataUsingEncoding:NSUTF8StringEncoding]];
    [q.task didFinish];
  } else {
    [q.task didFailWithError:[NSError errorWithDomain:NSURLErrorDomain code:NSURLErrorNetworkConnectionLost
                                             userInfo:@{NSLocalizedDescriptionKey : e}]];
  }
}

moonbit_string_t mb_host_view_site_state(int32_t vid) {
  MBNative *v = views[@(vid)];
  if (v && v.kind == 5) {
    [v settleAddress];
    NSDictionary *st = @{
      @"path" : v.committedURL ?: @"",
      @"back" : @(v.web.canGoBack),
      @"forward" : @(v.web.canGoForward),
      @"loading" : @(v.web.isLoading),
      @"title" : v.web.title ?: @"",
      @"icon" : v.pageIcon ?: @"",
      @"error" : v.pageError ?: @"",
      @"error_kind" : browser_error_kind_str(v.pageErrorKind),
      @"error_url" : v.pageErrorURL ?: @"",
      @"progress" : @(v.web.estimatedProgress)
    };
    NSData *d = [NSJSONSerialization dataWithJSONObject:st options:0 error:nil];
    return mb_string_from_ns(d ? [[NSString alloc] initWithData:d encoding:NSUTF8StringEncoding] : @"");
  }
  if (!v || v.kind != 3) return mb_string_from_ns(@"");
  NSURL *u = v.web.URL;
  NSString *path = @"";
  if ([u.scheme isEqualToString:kSiteScheme]) {
    NSURLComponents *c = [NSURLComponents componentsWithURL:u resolvingAgainstBaseURL:NO];
    path = c.percentEncodedPath.length ? c.percentEncodedPath : @"/";
    if (c.percentEncodedQuery) path = [NSString stringWithFormat:@"%@?%@", path, c.percentEncodedQuery];
  } else if (u.absoluteString) {
    path = u.absoluteString;
  }
  NSDictionary *st = @{
    @"path" : path,
    @"back" : @(v.web.canGoBack),
    @"forward" : @(v.web.canGoForward),
    @"loading" : @(v.web.isLoading),
    @"title" : v.web.title ?: @""
  };
  NSData *d = [NSJSONSerialization dataWithJSONObject:st options:0 error:nil];
  return mb_string_from_ns(d ? [[NSString alloc] initWithData:d encoding:NSUTF8StringEncoding] : @"");
}

void mb_host_view_site_load(int32_t vid, moonbit_string_t path) {
  MBNative *v = views[@(vid)];
  if (v && v.kind == 5) {
    if (!v.web) return;  // installation failed, keep the error and never navigate
    // (an http(s) address only, as the app checked: refused here too)
    NSString *s = mb_ns_from_string(path);
    NSURL *u = [NSURL URLWithString:s];
    if (browser_addr_ok(s)) {
      [v asksLoad];
      [v setBrowserError:@"" kind:0];
      [v isoAsks:'l' of:[v.web loadRequest:[NSURLRequest requestWithURL:u]]];
    } else {
      vlog(@"view %d: browser refused a load (%@)", vid, u.scheme ?: @"none");
    }
    return;
  }
  if (!v || v.kind != 3) return;
  NSString *p = mb_ns_from_string(path);
  site_go(v, [NSURL URLWithString:[NSString stringWithFormat:@"%@://svc%@", kSiteScheme, p.length ? p : @"/"]]);
}
