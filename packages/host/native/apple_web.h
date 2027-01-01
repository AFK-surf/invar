// The web views' core on macOS and iOS (WKWebView): a view made, wired, navigated, asked and let go of. Not where it
// shows: that is the shell's, which defines `MBNative` (an MBWebView with fields of its own) and what this core calls
// of it (listed where the shell includes it, apple_views.m).
//
// A browser comes in two steps: open_browser has the engine make its web view, wire_browser then gives it the view's
// settings and events. A web view the engine makes by itself enters at the second.
#pragma once

static void *kBrowser = &kBrowser, *kBrowserFocus = &kBrowserFocus, *kBrowserAudio = &kBrowserAudio;
#if TARGET_OS_IOS
static void *kBrowserScroll = &kBrowserScroll;
#endif

@interface MBNative (Web)
- (void)say:(NSDictionary *)event;
- (void)runScripts;
- (void)runIsoScripts;
- (void)isoAsks:(char)what of:(WKNavigation *)n;
- (void)isoRest;
- (void (^)(WKNavigationActionPolicy))heedsLoad:(WKNavigationAction *)a answer:(void (^)(WKNavigationActionPolicy))decide;
- (void)grabPage;
- (void)refreshSnap;
- (void)scheduleResizeSnap;
- (BOOL)webObserved:(NSString *)path context:(void *)ctx;
@end

// a site's own scheme, `<the app's site name>-preview` (@hostapi.set_site_name, "mbui" till it says): nothing else
// answers it
static NSString *kSiteScheme = @"mbui-preview";
void mb_host_set_site_name(moonbit_string_t name) {
  NSString *n = mb_ns_from_string(name);
  if (n.length) kSiteScheme = [n stringByAppendingString:@"-preview"];
}

__attribute__((unused)) static BOOL wk_supports_set_page_muted(void) {
#if TARGET_OS_OSX
  // Matches set_page_muted()'s selector check; iOS does not touch private WebKit selectors.
  return [WKWebView instancesRespondToSelector:NSSelectorFromString(@"_setPageMuted:")];
#else
  return NO;
#endif
}

__attribute__((unused)) static BOOL wk_supports_is_playing_audio(void) {
#if TARGET_OS_OSX
  // Matches set_page_muted()'s private selector style (_isPlayingAudio KVO); iOS reports unsupported without private APIs.
  return [WKWebView instancesRespondToSelector:NSSelectorFromString(@"_isPlayingAudio")];
#else
  return NO;
#endif
}

__attribute__((unused)) static BOOL wk_is_playing_audio(WKWebView *wv) {
#if TARGET_OS_OSX
  if (!wv) return NO;
  SEL sel = NSSelectorFromString(@"_isPlayingAudio");
  if (![wv respondsToSelector:sel]) return NO;
  return ((BOOL (*)(id, SEL))objc_msgSend)(wv, sel);
#else
  (void)wv;
  return NO;
#endif
}

// WebKit's selector of the committed document's address, NULL where it is not asked for (iOS: no private selector
// there; `address_public_only`, the host test's: the public rule run on macOS too).
static BOOL address_public_only;
static SEL wk_committed_url_sel(void) {
#if TARGET_OS_OSX
  SEL sel = NSSelectorFromString(@"_committedURL");
  if (!address_public_only && [WKWebView instancesRespondToSelector:sel]) return sel;
#else
  (void)address_public_only;
#endif
  return NULL;
}

static NSString *browser_error_kind_str(NSInteger kind) {
  switch (kind) {
    case 1: return @"load_failed";
    case 2: return @"renderer_unresponsive";
    case 3: return @"renderer_exited";
    case 4: return @"browser_exited";
    default: return @"none";
  }
}
static void set_page_muted(WKWebView *wv, BOOL muted);
static void browser_set_bottom_inset(MBNative *v, double bottom);
static void sync_page_media(MBNative *v);
static void stop_page_media(MBNative *v);
static NSString *mb_browser_rule(NSURL *u);
static MBNative *popup_browser(MBNative *opener, WKWebViewConfiguration *c, NSString *blob, NSString *preload, NSString *isolated);

// Whether `u` is a page another made itself (`blob:` of an http(s) origin).
static BOOL mb_popup_blob(NSURL *u) {
  NSString *s = u.absoluteString.lowercaseString;
  return [s hasPrefix:@"blob:http://"] || [s hasPrefix:@"blob:https://"];
}

// WebKit's selector saying a person set off a navigation, NULL where it is not asked for (as wk_committed_url_sel's).
static SEL wk_by_person_sel(void) {
#if TARGET_OS_OSX
  for (NSString *s in @[ @"_isUserInitiated", @"_userInitiated" ])
    if ([WKNavigationAction instancesRespondToSelector:NSSelectorFromString(s)]) return NSSelectorFromString(s);
#endif
  return NULL;
}
// Whether a person set off the window asked for by `a`. Where WebKit does not say, windows no person set off are not
// let through to be asked of (open_browser), so any that comes is a person's.
static BOOL action_by_person(WKNavigationAction *a) {
  SEL s = wk_by_person_sel();
  return s ? ((BOOL(*)(id, SEL))objc_msgSend)(a, s) : YES;
}

// How long ago a person's own input last reached `v`, ms (lastInputMs): none of a script's counted; -1 where none came.
static double input_age(MBNative *v) {
  return v.hasInput ? fmax(0.0, CACurrentMediaTime() * 1000.0 - v.lastInputMs) : -1.0;
}

// A person's own input reached `v` now.
static void note_input(MBNative *v) {
  v.lastInputMs = CACurrentMediaTime() * 1000.0;
  v.hasInput = YES;
  v.inputSeq++;
}

// A download without an opted-in handler: its destination refused, and it cancelled.
API_AVAILABLE(macos(11.3), ios(14.5))
@interface MBDownloadRefuser : NSObject <WKDownloadDelegate>
@end

@implementation MBDownloadRefuser
- (void)download:(WKDownload *)d
    decideDestinationUsingResponse:(NSURLResponse *)r
                 suggestedFilename:(NSString *)name
                 completionHandler:(void (^)(NSURL *))done {
  done(nil);
}
@end

API_AVAILABLE(macos(11.3), ios(14.5))
static void refuse_download(MBNative *v, WKDownload *d) {
  static MBDownloadRefuser *refuser;
  if (!refuser) refuser = [MBDownloadRefuser new];
  d.delegate = refuser;
  [d cancel:nil];
  vlog(@"view %d: a download begun was cancelled", v.vid);
}

#if TARGET_OS_OSX
#import "mac_browser_download.h"
#endif

static BOOL is_page(MBNative *v) { return v.kind == 2 || v.kind == 3 || v.kind == 5; }

// Clears any active find-in-page session/highlights and resets tracked find state on `v`.
// On iOS 16+, WKWebView's public UIFindInteraction / UITextSearching interfaces expose no match geometry
// (WKFoundDOMTextRange returns empty rects from UITextInput) and no API to cancel an already-dispatched
// scrollRangeToVisible: IPC. Intentionally never install contentOffset KVO rollbacks, delayed scroll
// timers, or scrollView.contentOffset writes so legitimate host, page-script, anchor, animation, and
// touch scrolls are never intercepted or snapped back.
static void mb_web_clear_find(MBWebView *v) {
  if (!v) return;
  v.findQuery = nil;
  v.findGen++;
#if !TARGET_OS_OSX
  if (@available(iOS 16.0, *)) {
    UIFindSession *session = v.findSession;
    v.findSession = nil;
    if (session) {
      [session invalidateFoundResults];
      UIFindInteraction *fi = v.web.findInteraction;
      if (fi && [fi.delegate respondsToSelector:@selector(findInteraction:didEndFindSession:)]) {
        [fi.delegate findInteraction:fi didEndFindSession:session];
      }
    }
  }
#endif
}

@implementation MBNative (Web)
// What a browser's web view is watched for (wire_browser): whether `ctx` is one of its keys, taken here.
- (BOOL)webObserved:(NSString *)path context:(void *)ctx {
  // (a browser's web view: where it is, its title, its history, whether it loads, fullscreenState changed)
#if TARGET_OS_IOS
  if (ctx == kBrowserScroll) {
    if (self.kind == 5 && !self.closed) {
      [self noteBrowserScrollFromPan:NO panState:UIGestureRecognizerStatePossible];
    }
    return YES;
  }
#endif
  if (ctx == kBrowserAudio) {
#if TARGET_OS_OSX
    if (self.kind == 5 && !self.closed) {
      BOOL playing = wk_is_playing_audio(self.web);
      if (playing != self.audioPlaying) {
        self.audioPlaying = playing;
        [self say:@{@"audio_playing" : @(playing)}];
      }
    }
#endif
    return YES;
  }
  if (ctx == kBrowserFocus) {
#if TARGET_OS_OSX
    if (self.kind == 5 && !self.closed) {
      NSWindow *w = self.box.window;
      BOOL isDesc = w && [w.firstResponder isKindOfClass:NSView.class] &&
                    [(NSView *)w.firstResponder isDescendantOf:self.web];
      if (!isDesc && self.pendingFocus) self.pendingFocus = NO;
      [self syncBrowserFocus];
    }
#endif
    return YES;
  }
  if (ctx == kBrowser) {
    if (self.kind == 5 && !self.closed) {
      if ([path isEqualToString:@"fullscreenState"]) {
        if (@available(macOS 13.0, iOS 16.0, *)) {
          WKFullscreenState st = self.web.fullscreenState;
          if (st == WKFullscreenStateEnteringFullscreen || st == WKFullscreenStateInFullscreen) {
            if (!self.browserFullscreen) {
              self.browserFullscreen = YES;
              [self say:@{@"fullscreen" : @YES}];
            }
          } else if (st == WKFullscreenStateNotInFullscreen) {
            if (self.browserFullscreen) {
              self.browserFullscreen = NO;
              [self restoreFromFullscreen];
#if TARGET_OS_IOS
              // WebKit restores pre-fullscreen scrollView.contentInset when exiting fullscreen;
              // re-apply the current bottomInset immediately and on the next runloop turn.
              browser_set_bottom_inset(self, self.bottomInset);
              __weak MBNative *weakSelf = self;
              dispatch_async(dispatch_get_main_queue(), ^{
                MBNative *s = weakSelf;
                if (s && !s.closed && !s.browserFullscreen) {
                  browser_set_bottom_inset(s, s.bottomInset);
                }
              });
#endif
              [self say:@{@"fullscreen" : @NO}];
            }
          }
        }
        return YES;
      }
      if ([path isEqualToString:@"loading"]) {
        [self isoRest];
      }
      // (`URL` changed says nothing of a commit: it is a navigation's as it is asked for, before it is told started.
      // The document's own is read as the app asks: settleAddress)
    }
    mb_host_request_frame();
    return YES;
  }
  return NO;
}

#if TARGET_OS_IOS
- (void)emitBrowserScrollY:(double)y contentHeight:(double)ch viewportHeight:(double)vh dragging:(BOOL)dragging {
  if (self.closed) return;
  if (self.hasLastScroll && fabs(y - self.lastScrollY) < 1e-4 && fabs(ch - self.lastScrollCH) < 1e-4 &&
      fabs(vh - self.lastScrollVH) < 1e-4 && dragging == self.lastScrollDragging) {
    return;
  }
  self.hasLastScroll = YES;
  self.lastScrollY = y;
  self.lastScrollCH = ch;
  self.lastScrollVH = vh;
  self.lastScrollDragging = dragging;
  self.lastScrollEmitTime = CACurrentMediaTime();
  [self say:@{
    @"scroll" : @{
      @"y" : @(y),
      @"content_height" : @(ch),
      @"viewport_height" : @(vh),
      @"dragging" : @(dragging),
    }
  }];
}

- (void)noteBrowserScrollFromPan:(BOOL)fromPan panState:(UIGestureRecognizerState)panState {
  if (self.closed || self.kind != 5) return;
  UIScrollView *sv = self.scrollObserved ?: self.web.scrollView;
  if (!sv) return;
  double y = isfinite(sv.contentOffset.y) ? (double)sv.contentOffset.y : 0.0;
  double ch = isfinite(sv.contentSize.height) ? fmax(0.0, (double)sv.contentSize.height) : 0.0;
  double vh = isfinite(sv.bounds.size.height) ? fmax(0.0, (double)sv.bounds.size.height) : 0.0;
  UIGestureRecognizerState st = fromPan ? panState : sv.panGestureRecognizer.state;
  BOOL dragging = (st == UIGestureRecognizerStateBegan || st == UIGestureRecognizerStateChanged);
  // Emit dragging edge transitions immediately so drag start/end are never delayed or coalesced away.
  if (!self.hasLastScroll || dragging != self.lastScrollDragging) {
    self.scrollPending = NO;
    [self emitBrowserScrollY:y contentHeight:ch viewportHeight:vh dragging:dragging];
    return;
  }
  if (fabs(y - self.lastScrollY) < 1e-4 && fabs(ch - self.lastScrollCH) < 1e-4 &&
      fabs(vh - self.lastScrollVH) < 1e-4) {
    self.scrollPending = NO;
    return;
  }
  self.pendingScrollY = y;
  self.pendingScrollCH = ch;
  self.pendingScrollVH = vh;
  self.pendingScrollDragging = dragging;
  self.scrollPending = YES;
  if (self.scrollFlushScheduled) return;
  self.scrollFlushScheduled = YES;
  double now = CACurrentMediaTime();
  double elapsed = now - self.lastScrollEmitTime;
  double minInterval = 0.008;  // ~120 Hz per-frame coalescing cap
  __weak MBNative *weakSelf = self;
  dispatch_block_t flush = ^{
    MBNative *s = weakSelf;
    if (!s) return;
    s.scrollFlushScheduled = NO;
    if (s.closed || !s.scrollPending) return;
    s.scrollPending = NO;
    [s emitBrowserScrollY:s.pendingScrollY
            contentHeight:s.pendingScrollCH
           viewportHeight:s.pendingScrollVH
                 dragging:s.pendingScrollDragging];
  };
  if (elapsed >= minInterval) {
    dispatch_async(dispatch_get_main_queue(), flush);
  } else {
    int64_t delayNs = (int64_t)((minInterval - elapsed) * (double)NSEC_PER_SEC);
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, delayNs), dispatch_get_main_queue(), flush);
  }
}

- (void)browserScrollPanChanged:(UIPanGestureRecognizer *)pan {
  if (self.closed || self.kind != 5) return;
  [self noteBrowserScrollFromPan:YES panState:pan.state];
}

- (void)stopBrowserScroll {
  UIScrollView *sv = self.scrollObserved;
  if (sv) {
    [sv removeObserver:self forKeyPath:@"contentOffset" context:kBrowserScroll];
    [sv removeObserver:self forKeyPath:@"contentSize" context:kBrowserScroll];
    [sv removeObserver:self forKeyPath:@"bounds" context:kBrowserScroll];
    [sv.panGestureRecognizer removeTarget:self action:@selector(browserScrollPanChanged:)];
    self.scrollObserved = nil;
  }
  self.scrollPending = NO;
}
#endif

// ---- a page's ----

// Whether a navigation of the kind `t` (no reload) from `cur` to `u` stays in the document: a fragment of it, but for a
// load of the very same address (a step of the history to it is none).
static BOOL iso_same_doc(NSString *cur, NSString *u, WKNavigationType t) {
  const char *c = cur.UTF8String ?: "", *s = u.UTF8String ?: "";
  size_t n = strcspn(s, "#");
  if (!s[n] || strcspn(c, "#") != n || memcmp(c, s, n)) return NO;
  return t == WKNavigationTypeBackForward || strcmp(c, s);
}

// A browser's main frame (or a window) about to go by `a`: where it is taken first, and what answers `a` instead of
// `decide`.
- (void (^)(WKNavigationActionPolicy))heedsLoad:(WKNavigationAction *)a answer:(void (^)(WKNavigationActionPolicy))decide {
  [self settleAddress];
  // (the load the app asked for, if this is it: not let go anywhere, WebKit tells its delegate nothing more of it)
  BOOL asked = self.loadAsked && [a.request.URL isEqual:self.web.URL];
  // (what isolated scripts wait for, let go on: it starts yet, unless it is a place in the document: isoAsks. A reload is
  // told by its kind: asked for beside another load, WebKit gives that one's address)
  BOOL waits = self.isoAsked && !self.isoStopping && a.targetFrame.isMainFrame &&
               (a.navigationType == WKNavigationTypeReload ||
                ([a.request.URL isEqual:self.isoWant] &&
                 !iso_same_doc(self.committedURL, a.request.URL.absoluteString, a.navigationType)));
  if (!asked && !waits) return decide;
  return ^(WKNavigationActionPolicy p) {
    if (asked && p != WKNavigationActionPolicyAllow) self.loadAsked = NO;
    if (waits && p == WKNavigationActionPolicyAllow) [self isoLets];
    decide(p);
  };
}

- (void)webView:(WKWebView *)wv
    decidePolicyForNavigationAction:(WKNavigationAction *)a
                    decisionHandler:(void (^)(WKNavigationActionPolicy))decide {
  if (self.kind == 5 && (a.targetFrame == nil || a.targetFrame.isMainFrame)) decide = [self heedsLoad:a answer:decide];
#if TARGET_OS_OSX
  if (@available(macOS 11.3, *)) {
    if (self.downloads && a.shouldPerformDownload && mb_dl_scheme(a.request.URL.absoluteString.UTF8String)) {
      decide(WKNavigationActionPolicyDownload);
      return;
    }
  }
#endif
  if (self.kind == 5 && [self refusesDownload:a]) {
    decide(WKNavigationActionPolicyCancel);
    return;
  }
  if (self.kind == 5) {
    // a browser: its page goes only to http(s) addresses (and about:blank); file:, javascript:, data: and blob: stopped;
    // any other scheme (mailto:, tel:, an app's) said to the app as a link left by, not followed, as is an http(s) one
    // into one of its zones (leave_zones: a link, a script, a redirect alike). Its frames' loads are their page's own
    // business, but none of the device's files.
    BOOL main = a.targetFrame == nil || a.targetFrame.isMainFrame;
    NSString *rule = [self browserRule:a.request.URL];
    BOOL ok = [rule isEqualToString:@"go"] || (!main && ![rule isEqualToString:@"file"]);
    // (a page its opener made itself, a popup's first; one a link would open in a window, asked of the app next)
    if (!ok && mb_popup_blob(a.request.URL) &&
        (a.targetFrame ? [a.request.URL.absoluteString isEqualToString:self.popupBlob] : self.windowOpen))
      ok = YES;
    if (main && [rule isEqualToString:@"leave"]) [self leave:a.request.URL gesture:[self gestureOf:a]];
    if (!ok) vlog(@"view %d: browser navigation to %@ %@", self.vid, a.request.URL.scheme, main ? rule : @"stopped");
    decide(ok ? WKNavigationActionPolicyAllow : WKNavigationActionPolicyCancel);
    return;
  }
  BOOL main = a.targetFrame == nil || a.targetFrame.isMainFrame;
  if (self.kind == 3) {
    // a site: its own scheme, and any frame in it; a link elsewhere (a new window's too: no target frame) is said to
    // the app, not followed (mb_url_leave_ok: never about:, data:, blob:, javascript:, file: nor one of its own)
    NSString *sc = a.request.URL.scheme.lowercaseString;
    if (self.unbridged) {
      // an unbridged site (an untrusted offline preview): any frame of it only its own scheme, about:blank,
      // about:srcdoc and blob: (mb_site_unbridged_local_url); anything else stopped, a frame's silently (a script, a
      // refresh, a nested frame would otherwise reach the network), its main frame's said to the app (leftBy:)
      const char *us = a.request.URL.absoluteString.UTF8String;
      BOOL ok = [sc isEqualToString:kSiteScheme.lowercaseString] || mb_site_unbridged_local_url(us);
      if (!ok) {
        char said[320];
        vlog(@"view %d: unbridged site %@ navigation to %s cancelled", self.vid, main ? @"main frame" : @"frame",
             mb_url_said(us, said, sizeof said));
        if (main) [self leftBy:a];
      }
      decide(ok ? WKNavigationActionPolicyAllow : WKNavigationActionPolicyCancel);
      return;
    }
    BOOL mine = [sc isEqualToString:kSiteScheme.lowercaseString] || [sc isEqualToString:@"about"];
    if (!mine && main) [self leftBy:a];
    decide(mine || !main ? WKNavigationActionPolicyAllow : WKNavigationActionPolicyCancel);
    return;
  }
  // only the page given (about:blank, and its frames' about:srcdoc): no link followed, nothing else loaded; one its
  // main frame would go to (a new window's too: no target frame) said to the app (leave), its frames' not
  BOOL ok = [a.request.URL.scheme.lowercaseString isEqualToString:@"about"];
  if (!ok) {
    // (its scheme and host alone: a link in the page may carry a code or a token)
    char said[320];
    vlog(@"view %d: navigation to %s cancelled", self.vid,
         mb_url_said(a.request.URL.absoluteString.UTF8String, said, sizeof said));
    if (main && self.kind == 2) [self leftBy:a];
  }
  decide(ok ? WKNavigationActionPolicyAllow : WKNavigationActionPolicyCancel);
}

// A page's or a site's main frame not let go to `a`'s address: said to the app (leave) with whether a person's
// gesture set it off (gestureOf: never, as a browser's), where mb_url_leave_ok lets it be told (a site's own scheme's
// never); its address not logged.
- (void)leftBy:(WKNavigationAction *)a {
  NSString *u = a.request.URL.absoluteString;
  NSString *own = self.kind == 3 ? [kSiteScheme stringByAppendingString:@":"] : nil;
  if (!u || !mb_url_leave_ok(u.UTF8String, own.UTF8String)) return;
  BOOL gesture = [self gestureOf:a];
  [self say:@{@"leave" : u, @"gesture" : @(gesture)}];
  vlog(@"view %d: %@ left by a link to %@", self.vid, self.kind == 3 ? @"site" : @"page", a.request.URL.scheme ?: @"none");
}

// ---- a browser's downloads: cancel by default ----

// Whether the navigation `a` is a download (a link with `download`, macOS 11.3 / iOS 14.5's shouldPerformDownload):
// then cancelled, never followed nor written, and told to the app where it asked.
- (BOOL)refusesDownload:(WKNavigationAction *)a {
  if (@available(macOS 11.3, iOS 14.5, *)) {
    if (!a.shouldPerformDownload) return NO;
    [self tellDownload:a.request.URL name:nil];
    return YES;
  }
  return NO;
}

// A response its view would not show as a page (a type it cannot show, or one sent as an attachment): a browser's
// cancelled unless the app opted into download requests; the other kinds' as WebKit has it by default (one
// it cannot show cancelled).
- (void)webView:(WKWebView *)wv
    decidePolicyForNavigationResponse:(WKNavigationResponse *)r
                      decisionHandler:(void (^)(WKNavigationResponsePolicy))decide {
  if (self.kind != 5) {
    decide(r.canShowMIMEType ? WKNavigationResponsePolicyAllow : WKNavigationResponsePolicyCancel);
    return;
  }
  BOOL attachment = NO;
  if ([r.response isKindOfClass:NSHTTPURLResponse.class]) {
    NSString *cd = [(NSHTTPURLResponse *)r.response valueForHTTPHeaderField:@"Content-Disposition"];
    attachment = mb_download_is_attachment(cd.UTF8String) != 0;
  }
  // (a 204 with no attachment: no content at all, nothing a person would download: cancelled, never told, as Linux's;
  // checked before canShowMIMEType because CFNetwork defaults an empty 204 response to text/plain)
  if (!attachment && [r.response isKindOfClass:NSHTTPURLResponse.class] &&
      ((NSHTTPURLResponse *)r.response).statusCode == 204) {
    vlog(@"view %d: an empty answer (204) cancelled", self.vid);
    decide(WKNavigationResponsePolicyCancel);
    return;
  }
  if (r.canShowMIMEType && !attachment) {
    decide(WKNavigationResponsePolicyAllow);
    return;
  }
#if TARGET_OS_OSX
  if (@available(macOS 11.3, *)) {
    if (self.downloads && mb_dl_scheme(r.response.URL.absoluteString.UTF8String)) {
      decide(WKNavigationResponsePolicyDownload);
      return;
    }
  }
#endif
  [self tellDownload:r.response.URL name:r.response.suggestedFilename];
  decide(WKNavigationResponsePolicyCancel);
}

- (void)webView:(WKWebView *)wv
    navigationAction:(WKNavigationAction *)a
    didBecomeDownload:(WKDownload *)d API_AVAILABLE(macos(11.3), ios(14.5)) {
#if TARGET_OS_OSX
  if (mb_start_download(self, d)) return;
#endif
  refuse_download(self, d);
}

- (void)webView:(WKWebView *)wv
    navigationResponse:(WKNavigationResponse *)r
     didBecomeDownload:(WKDownload *)d API_AVAILABLE(macos(11.3), ios(14.5)) {
#if TARGET_OS_OSX
  if (mb_start_download(self, d)) return;
#endif
  refuse_download(self, d);
}

// A download its page set off, cancelled: told to the app where it asked, an http(s) address alone
// (mb_download_url_ok), with the name its server suggests (`name`, nil: its address's) made safe to show
// (mb_download_name_clean); its address never logged (a query may carry a token).
- (void)tellDownload:(NSURL *)u name:(NSString *)name {
  NSString *s = u.absoluteString;
  const char *cs = s.UTF8String;
  BOOL ok = self.kind == 5 && !self.closed && self.downloadTold && cs && mb_download_url_ok(cs);
  vlog(@"view %d: browser download of %@ cancelled%@", self.vid, u.scheme ?: @"none", ok ? @", told" : @"");
  if (!ok) return;
  char clean[MB_DOWNLOAD_NAME_MAX + 1];
  const char *raw = name.UTF8String;
  if (!raw || !*raw || !mb_download_name_clean(raw, clean, sizeof clean))
    mb_download_name_from_url(cs, clean, sizeof clean);
  [self say:@{@"download" : s, @"name" : @(clean) ?: @""}];
}

// nil dismisses, an empty string accepts even an empty prompt.
- (void)askDialog:(NSString *)kind message:(NSString *)message initial:(NSString *)initial
            frame:(WKFrameInfo *)frame finish:(void (^)(NSString *))finish {
  NSString *url = frame.request.URL.absoluteString ?: @"";
  if (self.kind != 5 || self.closed || !self.dialogAsk || self.dialogs.count >= 64 ||
      self.dialogSeq == INT32_MAX || url.length > 16384 || message.length > 16384 || initial.length > 16384 ||
      !url.UTF8String || !message.UTF8String || (initial && !initial.UTF8String)) {
    finish(nil);
    return;
  }
  if (!self.dialogs) self.dialogs = [NSMutableDictionary new];
  NSNumber *ask = @(++self.dialogSeq);
  self.dialogs[ask] = finish;
  [self say:@{@"dialog_ask": ask, @"kind": kind, @"url": url, @"message": message,
              @"default": initial ?: @"", @"main_frame": @(frame.isMainFrame)}];
}

- (void)webView:(WKWebView *)wv runJavaScriptAlertPanelWithMessage:(NSString *)message
    initiatedByFrame:(WKFrameInfo *)frame completionHandler:(void (^)(void))done {
  [self askDialog:@"alert" message:message initial:nil frame:frame finish:^(NSString *value) { done(); }];
}

- (void)webView:(WKWebView *)wv runJavaScriptConfirmPanelWithMessage:(NSString *)message
    initiatedByFrame:(WKFrameInfo *)frame completionHandler:(void (^)(BOOL))done {
  [self askDialog:@"confirm" message:message initial:nil frame:frame finish:^(NSString *value) { done(value != nil); }];
}

- (void)webView:(WKWebView *)wv runJavaScriptTextInputPanelWithPrompt:(NSString *)message defaultText:(NSString *)initial
    initiatedByFrame:(WKFrameInfo *)frame completionHandler:(void (^)(NSString *))done {
  [self askDialog:@"prompt" message:message initial:initial frame:frame finish:done];
}

- (void)dismissDialogs:(BOOL)notify {
  if (!self.dialogs.count) return;
  NSArray<void (^)(NSString *)> *pending = self.dialogs.allValues;
  [self.dialogs removeAllObjects];
  // A completion can synchronously ask again. Withdraw the old batch first.
  if (notify && !self.closed) [self say:@{@"dialog_gone": @0}];
  for (void (^finish)(NSString *) in pending) finish(nil);
}

// Site camera/microphone permission request (a browser's, kind 5, or a site's, kind 3): fail-closed deny unless the
// app opted into `media_ask`, the requesting frame's effective securityOrigin is a valid http(s) origin (a browser's)
// or the site's own (its scheme's host `svc`, a site's), and pending asks are under the per-view cap. Every decisionHandler is guaranteed to be called once (via `view_tell 10`, navigation commit, process exit, or
// view close).
- (void)webView:(WKWebView *)wv
    requestMediaCapturePermissionForOrigin:(WKSecurityOrigin *)origin
                          initiatedByFrame:(WKFrameInfo *)frame
                                      type:(WKMediaCaptureType)type
                           decisionHandler:(void (^)(WKPermissionDecision decision))decisionHandler
    API_AVAILABLE(macos(12.0), ios(15.0)) {
  (void)wv;
  (void)origin;  // topLevelOrigin; attribute to the requesting frame's effective securityOrigin instead
  WKSecurityOrigin *reqOrigin = frame ? frame.securityOrigin : nil;
  if ((self.kind != 5 && self.kind != 3) || self.closed || !self.mediaAsk || !frame || !reqOrigin) {
    decisionHandler(WKPermissionDecisionDeny);
    return;
  }
  NSString *scheme = reqOrigin.protocol.lowercaseString;
  NSString *host = reqOrigin.host.lowercaseString;
  NSString *url = nil;
  if (self.kind == 3) {
    // (a site's: its own scheme's own host alone, told as `site://svc`, never the platform's scheme; any other
    // origin, a frame of another site in it included, denied)
    if (![scheme isEqualToString:kSiteScheme.lowercaseString] || ![host isEqualToString:@"svc"] || reqOrigin.port != 0) {
      decisionHandler(WKPermissionDecisionDeny);
      return;
    }
    url = @"site://svc";
  } else {
    if (!([scheme isEqualToString:@"http"] || [scheme isEqualToString:@"https"]) || !host.length) {
      decisionHandler(WKPermissionDecisionDeny);
      return;
    }
    NSString *fmtHost = ([host containsString:@":"] && ![host hasPrefix:@"["]) ? [NSString stringWithFormat:@"[%@]", host] : host;
    NSInteger port = reqOrigin.port;
    BOOL defaultPort = port <= 0 || ([scheme isEqualToString:@"http"] && port == 80) || ([scheme isEqualToString:@"https"] && port == 443);
    url = defaultPort ? [NSString stringWithFormat:@"%@://%@", scheme, fmtHost]
                      : [NSString stringWithFormat:@"%@://%@:%ld", scheme, fmtHost, (long)port];
    const char *cs = url.UTF8String;
    if (!cs || !mb_download_url_ok(cs)) {
      decisionHandler(WKPermissionDecisionDeny);
      return;
    }
  }
  NSArray<NSString *> *kinds = nil;
  switch (type) {
    case WKMediaCaptureTypeMicrophone: kinds = @[ @"audio" ]; break;
    case WKMediaCaptureTypeCamera: kinds = @[ @"video" ]; break;
    case WKMediaCaptureTypeCameraAndMicrophone: kinds = @[ @"audio", @"video" ]; break;
    default:
      decisionHandler(WKPermissionDecisionDeny);
      return;
  }
  if (!self.mediaAsks) self.mediaAsks = [NSMutableDictionary new];
  if (self.mediaAsks.count >= 64 || self.mediaAskSeq >= INT32_MAX) {
    decisionHandler(WKPermissionDecisionDeny);
    return;
  }
  int32_t ask = ++self.mediaAskSeq;
  void (^cb)(BOOL) = [^(BOOL grant) {
    decisionHandler(grant ? WKPermissionDecisionGrant : WKPermissionDecisionDeny);
  } copy];
  self.mediaAsks[@(ask)] = cb;
  [self say:@{
    @"media_ask" : @(ask),
    @"url" : url,
    @"main_frame" : @(frame.isMainFrame),
    @"kinds" : kinds,
  }];
}

// A new window its page asks for (target="_blank", window.open): none made; a browser's goes there in this view, as a
// link followed (its address through the same rule: decidePolicyForNavigationAction); a page's and a site's below.
- (WKWebView *)webView:(WKWebView *)wv
    createWebViewWithConfiguration:(WKWebViewConfiguration *)c
               forNavigationAction:(WKNavigationAction *)a
                    windowFeatures:(WKWindowFeatures *)f {
  if (self.kind == 5 && !self.closed && self.windowOpen) {
    WKWebView *popup = nil;
    if ([self popup:&popup configuration:c action:a features:f]) return popup;
  }
  if (self.kind == 5 && !self.closed && a.request.URL) {
    NSString *rule = [self browserRule:a.request.URL];
    NSString *method = a.request.HTTPMethod.uppercaseString ?: @"GET";
    BOOL bodyless = !a.request.HTTPBody && !a.request.HTTPBodyStream;
    if ([rule isEqualToString:@"go"] && ![method isEqualToString:@"GET"] && bodyless) {
      [self setBrowserError:@"a form sent to a new window was not followed (its data would have been lost)"
                       kind:1
                        url:a.request.URL.absoluteString];
      vlog(@"view %d: browser new window %@ not followed", self.vid, method);
      mb_host_request_frame();
    } else if ([rule isEqualToString:@"go"] && self.openTab && [method isEqualToString:@"GET"]) {
      // (the app asked to be told of new windows: an http(s) address alone, told as a tab to open; about:blank and
      // the rest never: a tab the app opens goes only to an address it may load)
      NSString *sc = a.request.URL.scheme.lowercaseString;
      if (([sc isEqualToString:@"http"] || [sc isEqualToString:@"https"]) && a.request.URL.absoluteString) {
        BOOL gesture = [self gestureOf:a];
        [self say:@{@"open_tab" : a.request.URL.absoluteString, @"gesture" : @(gesture)}];
        vlog(@"view %d: browser new window told as a tab (%@)%@", self.vid, sc, gesture ? @" (gesture)" : @"");
      } else {
        vlog(@"view %d: browser new window to %@ not told", self.vid, sc ?: @"none");
      }
    } else if ([rule isEqualToString:@"go"]) {
      // (the request as asked: its method and its body, a form's sent as it was)
      [self asksLoad];
      [self isoAsks:'l' of:[wv loadRequest:a.request]];
    } else if ([rule isEqualToString:@"leave"]) {
      [self leave:a.request.URL gesture:[self gestureOf:a]];
    }
  } else if ((self.kind == 2 || self.kind == 3) && !self.closed && a.request.URL) {
    // a page's or a site's: none made. A link's (target="_blank") WebKit asks its main frame's policy of first (no
    // target frame), which lets go of no address elsewhere, said there; a script's window.open it hands here alone,
    // said here (leftBy: never one of its own). A site's own GET goes there in this view, as a link of its followed (as Android's WebView, with no
    // window of another, Windows' and Linux's do); its own form sent to a new window not followed (its data would be
    // lost); about: nothing.
    NSString *sc = a.request.URL.scheme.lowercaseString;
    NSString *method = a.request.HTTPMethod.uppercaseString ?: @"GET";
    if (self.kind == 3 && [sc isEqualToString:kSiteScheme.lowercaseString]) {
      if ([method isEqualToString:@"GET"]) [wv loadRequest:a.request];
      else vlog(@"view %d: site new window %@ not followed", self.vid, method);
    } else if (![sc isEqualToString:@"about"]) {
      [self leftBy:a];
    }
  }
  return nil;
}

// The app asked of a window its page asks for (`window_open`); YES: answered, `*out` the popup's web view (nil: none
// opened). NO: as a browser with no `window_open` has it (the app's own answer, or an address its rules keep out).
- (BOOL)popup:(WKWebView **)out
    configuration:(WKWebViewConfiguration *)c
           action:(WKNavigationAction *)a
         features:(WKWindowFeatures *)f {
  NSString *u = a.request.URL.absoluteString;
  if (!u.length) u = @"about:blank";  // (`window.open()` and `window.open('')`)
  BOOL blob = mb_popup_blob(a.request.URL);
  if (!blob && ![[self browserRule:[NSURL URLWithString:u]] isEqualToString:@"go"]) return NO;
  NSMutableDictionary *q = [@{@"url" : u, @"gesture" : @(action_by_person(a)), @"input_age_ms" : @(input_age(self)),
                              @"input_seq" : @(self.inputSeq)} mutableCopy];
  // (a number that is none has no JSON: left out, as one not said)
  if (f.width && isfinite(f.width.doubleValue)) q[@"w"] = f.width;
  if (f.height && isfinite(f.height.doubleValue)) q[@"h"] = f.height;
  if (f.x && isfinite(f.x.doubleValue)) q[@"x"] = f.x;
  if (f.y && isfinite(f.y.doubleValue)) q[@"y"] = f.y;
  if (![(a.request.HTTPMethod.uppercaseString ?: @"GET") isEqualToString:@"GET"]) q[@"form"] = @YES;
  int32_t child = popup_vid();
  self.popupIsolated = nil;
  int32_t answer = popup_ask(self.vid, child, q);
  NSString *isolated = self.popupIsolated;
  self.popupIsolated = nil;
  NSString *preload = self.popupPreload ?: self.preload;
  self.popupPreload = nil;
  // (closed by the app as it was asked: nothing is opened from it)
  if (self.closed) return YES;
  if (answer == 2) return NO;
  if (answer == 3) {
    [self setBrowserError:@"a form sent to a new window was not followed (its data would have been lost)"
                     kind:1
                      url:a.request.URL.absoluteString];
    mb_host_request_frame();
  }
  if (answer != 1) {
    vlog(@"view %d: browser new window %@", self.vid, answer < 0 ? @"not opened: the app could not be asked" : @"not opened");
    return YES;
  }
  MBNative *v = popup_browser(self, c, blob ? u : @"", preload, isolated);
  *out = v.web;
  popup_made(v, child);
  if (!v.web) {
    [v say:@{@"popup_failed" : v.pageError}];
    return YES;
  }
  // (heard as a frame begins, its page's window given by then)
  [v say:@{@"popup_made" : @YES}];
  vlog(@"view %d: browser popup of view %d", child, self.vid);
  return YES;
}

// A popup's page called `window.close()`: told, its view the app's to close.
- (void)webViewDidClose:(WKWebView *)wv {
  (void)wv;
  if (self.kind != 5 || self.closed || !self.isPopup) return;
  [self say:@{@"popup_close" : @YES}];
}

// What a browser's main frame does going to `u`: mb_browser_rule's, but "leave" for an http(s) address in one of its
// zones (leave_zones), which is not loaded here.
- (NSString *)browserRule:(NSURL *)u {
  NSString *rule = mb_browser_rule(u);
  if (self.zones.count && [rule isEqualToString:@"go"] && u.absoluteString) {
    NSUInteger n = self.zones.count;
    const char **zs = calloc(n, sizeof *zs);
    if (!zs) return @"stop";  // (fail-closed: not followed where its zones cannot be looked at)
    for (NSUInteger i = 0; i < n; i++) zs[i] = self.zones[i].UTF8String ?: "";
    BOOL in = mb_url_in_zones(u.absoluteString.UTF8String, zs, n) != 0;
    free(zs);
    if (in) return @"leave";
  }
  return rule;
}

// Whether a person's gesture set off the navigation `a`: never said (NO). WKWebView's public API gives no word of a
// person's input: its navigation types (a link activated, a form sent) are a script's a.click() and form.submit() as
// much as a person's, so none is guessed (fail-closed). Windows (WebView2's IsUserInitiated) and Android
// (WebResourceRequest.hasGesture) say a person's gesture; Apple and Linux say none.
- (BOOL)gestureOf:(WKNavigationAction *)a {
  (void)a;
  return NO;
}

// A link of a browser's left by (not followed): said to the app with whether a person's gesture set it off; its
// address not logged (the open web's: a query may carry a token).
- (void)leave:(NSURL *)u gesture:(BOOL)gesture {
  [self say:@{@"leave" : u.absoluteString ?: @"", @"gesture" : @(gesture)}];
  vlog(@"view %d: browser left by a link to %@%@", self.vid, u.scheme ?: @"none", gesture ? @" (gesture)" : @"");
}

- (void)denyPendingMediaNotify:(BOOL)notify {
  if (!self.mediaAsks.count) return;
  NSArray<void (^)(BOOL)> *pending = [self.mediaAsks.allValues copy];
  [self.mediaAsks removeAllObjects];
  for (void (^cb)(BOOL) in pending) cb(NO);
  if (notify && !self.closed) [self say:@{@"media_gone" : @(0)}];
}

// Why its page is not there ("": it is), its kind and the address that is about: `url`, or where none is given the page
// it had, else the one it was going to.
- (void)setBrowserError:(NSString *)msg kind:(NSInteger)kind url:(NSString *)url {
  NSString *m = msg ?: @"";
  self.pageError = m;
  self.pageErrorKind = m.length ? kind : 0;
  if (!m.length) self.pageErrorURL = @"";
  else self.pageErrorURL = url.length ? url : self.committedURL.length ? self.committedURL : self.goingURL ?: @"";
}

- (void)setBrowserError:(NSString *)msg kind:(NSInteger)kind {
  [self setBrowserError:msg kind:kind url:nil];
}

// The address of the document a browser shows: the one place it is taken (`page_at`), whenever the app reads the state,
// a document commits or its process ends. `web.URL` alone is no such thing: it is the address asked for from the moment
// a load is asked for or starts, and the document's again once that load has failed, was stopped or was refused.
// macOS: WebKit's own committed address (`_committedURL`, guarded as `_setPageMuted:` is), exact at any moment.
// Elsewhere, from public state: `web.URL` is the document's where nothing loads (however the last load ended), and
// while the document itself still loads (from its commit till another navigation is asked for or starts). An address
// the old document gives itself while another load is under way is then seen once that load has ended.
// (none said, a process gone: the last one kept)
- (void)settleAddress {
  if (self.kind != 5 || self.closed || !self.web) return;
  NSURL *u = nil;
  SEL committed = wk_committed_url_sel();
  if (committed) {
    u = ((NSURL * (*)(id, SEL)) objc_msgSend)(self.web, committed);
  } else if (!self.web.isLoading || (self.documentOwnsURL && !self.loadAsked)) {
    u = self.web.URL;
  }
  NSString *s = u.absoluteString;
  if (s.length) self.committedURL = s;
}

// The app is about to have the web view load, reload or walk its history: `web.URL` is that load's from here on.
- (void)asksLoad {
  if (self.kind != 5) return;
  [self settleAddress];
  self.loadAsked = YES;
}

// Whether what is on screen may still be taken away (its isolated scripts wait meanwhile).
- (BOOL)isoLeaves {
  return self.isoAsked || self.isoLet || self.isoGoing;
}

// Nothing loads, as WebKit says it: with nothing left to take the document on screen away its own load is over too.
- (void)isoRest {
  if (!self.isoScripts || self.closed || self.web.isLoading || [self isoLeaves]) return;
  if (self.isoHasDoc) self.isoThere = YES;
  [self runIsoScripts];
}

// The app just had WebKit load or reload ('l'), take a step of its history ('h'), by the navigation `n`, or stop ('s').
- (void)isoAsks:(char)what of:(WKNavigation *)n {
  if (!self.isoScripts || self.closed) return;
  self.isoStopping = what == 's';
  if (what != 'h') self.isoLet = NO;  // (what was let go on is replaced or stopped; a step inside the document does neither)
  self.isoWant = self.web.URL;
  self.isoWantNav = n;
  [self isoAsksPage:what == 'h' ? 2 : 1];
}

// WebKit does not say so when nothing comes of what the app asked for (a place in the same document, a load replaced or
// stopped before it started), and says that nothing loads while the next one is still to start. So the page's own process
// is asked something: it answers after all it was handed before, and by then that was let go on (heedsLoad), has started
// (didStartProvisionalNavigation) or comes to nothing. A step of the history needs two answers: that process asks
// WebKit's own leave first.
- (void)isoAsksPage:(int)answers {
  if (self.isoAsked < answers) self.isoAsked = answers;
  uint64_t ask = ++self.isoAsk;
  __weak MBNative *me = self;
  if (@available(macOS 11.0, iOS 14.0, *))
    [self.web evaluateJavaScript:@"0"
                         inFrame:nil
                  inContentWorld:[WKContentWorld worldWithName:@"invar-app"]
               completionHandler:^(id res, NSError *err) {
                 (void)res, (void)err;
                 [me isoAnswered:ask];
               }];
}

// One let go on came to nothing, or never started: is there anything else? (what replaced it starts in the same turn, or
// was let go on since)
- (void)isoAsksAgain {
  if (self.isoScripts && !self.closed && !self.isoAsked) [self isoAsksPage:1];
}

- (void)isoAnswered:(uint64_t)ask {
  if (self.closed || !self.isoAsked || self.isoAsk != ask) return;
  if (--self.isoAsked) {
    [self isoAsksPage:self.isoAsked];
    return;
  }
  // (stopped: the document's own load is over, whatever WebKit says: of a load stopped before it started it says for ever
  // that it loads)
  if (self.isoStopping && self.isoHasDoc) self.isoThere = YES;
  self.isoStopping = NO;
  [self isoRest];
  [self runIsoScripts];
}

// What the app asked for let go on: it starts yet. That may take a while (a process made for another site), WebKit saying
// meanwhile that nothing loads.
- (void)isoLets {
  self.isoLet = YES;
  uint64_t seq = ++self.isoLetSeq;
  __weak MBNative *me = self;
  dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC), dispatch_get_main_queue(), ^{
    MBNative *v = me;
    if (!v || v.closed || !v.isoLet || v.isoLetSeq != seq) return;
    v.isoLet = NO;
    vlog(@"view %d: a navigation let go on never started", v.vid);
    [v isoAsksAgain];
  });
}

- (void)isoRetireToken:(NSString *)tok {
  if (!tok.length) return;
  if (!self.isoRetiredTokens) self.isoRetiredTokens = [NSMutableArray new];
  if (![self.isoRetiredTokens containsObject:tok]) {
    if (self.isoRetiredTokens.count >= 32) [self.isoRetiredTokens removeObjectAtIndex:0];
    [self.isoRetiredTokens addObject:tok];
  }
}

// A main frame's load started: the document on screen is the one it leaves. (One before what the app asked for may still
// start, that yet to come: isoLet stays.)
- (void)isoStarts:(WKNavigation *)n {
  if (!self.isoScripts) return;
  if (!self.isoWantNav || self.isoWantNav == n) self.isoAsked = 0, self.isoLet = NO;
  self.isoGoing = YES;
  self.isoNav = n;
  if (!self.isoLeavingTok.length && self.isoDocTok.length) self.isoLeavingTok = self.isoDocTok;
}

// ... and came to nothing: that document stays.
- (void)isoStays:(WKNavigation *)n {
  if (!self.isoGoing || (self.isoNav && self.isoNav != n)) return;
  self.isoGoing = NO;
  self.isoNav = nil;
  self.isoLeavingTok = nil;
  [self isoAsksAgain];
}

// ... or to a new document.
- (void)isoCommits {
  [self isoRetireToken:self.isoLeavingTok];
  if (self.isoLeavingTok.length && [self.isoDocTok isEqualToString:self.isoLeavingTok]) self.isoDocTok = nil;
  self.isoLeavingTok = nil;
  self.isoNav = nil;
  self.isoGoing = NO;
  self.isoHasDoc = YES;
  self.isoThere = NO;
}

- (BOOL)browserIsVisibleNow {
  return !self.closed && self.shown && self.placed && win_visible(self.wid);
}

#if TARGET_OS_OSX
- (void)unwatchFocusWindow {
  if (self.watchedWindow) {
    [self.watchedWindow removeObserver:self forKeyPath:@"firstResponder" context:kBrowserFocus];
    self.watchedWindow = nil;
  }
  NSNotificationCenter *nc = NSNotificationCenter.defaultCenter;
  if (self.winKeyObs) {
    [nc removeObserver:self.winKeyObs];
    self.winKeyObs = nil;
  }
  if (self.winResignObs) {
    [nc removeObserver:self.winResignObs];
    self.winResignObs = nil;
  }
}

- (void)syncBrowserFocus {
  if (self.kind != 5 || self.closed) return;
  NSWindow *w = self.box.window;
  BOOL isVis = [self browserIsVisibleNow];
  BOOL isDesc = w && self.web && [w.firstResponder isKindOfClass:NSView.class] &&
                [(NSView *)w.firstResponder isDescendantOf:self.web];
  if (self.pendingFocus && !isVis) self.pendingFocus = NO;
  BOOL nowFocused = isVis && w && w.isKeyWindow && isDesc;
  if (nowFocused != self.browserFocused) {
    self.browserFocused = nowFocused;
    [self say:@{@"focus" : @(nowFocused)}];
  }
}

- (void)syncFocusWindow {
  if (self.kind != 5 || self.closed) {
    [self unwatchFocusWindow];
    return;
  }
  NSWindow *w = self.box.window;
  if (w != self.watchedWindow) {
    [self unwatchFocusWindow];
    if (w) {
      self.watchedWindow = w;
      [w addObserver:self forKeyPath:@"firstResponder" options:0 context:kBrowserFocus];
      NSNotificationCenter *nc = NSNotificationCenter.defaultCenter;
      __weak MBNative *me = self;
      self.winKeyObs = [nc addObserverForName:NSWindowDidBecomeKeyNotification
                                       object:w
                                        queue:nil
                                   usingBlock:^(NSNotification *n) {
                                     (void)n;
                                     [me syncBrowserFocus];
                                   }];
      self.winResignObs = [nc addObserverForName:NSWindowDidResignKeyNotification
                                          object:w
                                           queue:nil
                                      usingBlock:^(NSNotification *n) {
                                        (void)n;
                                        [me syncBrowserFocus];
                                      }];
    }
  }
  if (self.pendingFocus && w && self.web && [self browserIsVisibleNow]) {
    self.pendingFocus = NO;
    [w makeFirstResponder:self.web];
  }
  [self syncBrowserFocus];
}
#endif

// A browser's page's process ended (a crash, the system took its memory): said, not a blank page.
- (void)webViewWebContentProcessDidTerminate:(WKWebView *)wv {
  if (self.kind == 3 && !self.closed) [self denyPendingMediaNotify:YES];
  if (self.kind != 5 || self.closed) return;
  mb_web_clear_find(self);
  // (before WebKit forgets it: the address of the page that is gone, still where the browser is)
  [self settleAddress];
  [self dismissDialogs:YES];
  [self denyPendingMediaNotify:YES];
  if (self.browserFullscreen) {
    self.browserFullscreen = NO;
    [self restoreFromFullscreen];
    [self say:@{@"fullscreen" : @NO}];
  }
#if TARGET_OS_OSX
  if (self.audioPlaying) {
    self.audioPlaying = NO;
    [self say:@{@"audio_playing" : @NO}];
  }
#endif
  self.pageIcon = @"";
  self.iconGen++;
  [self isoRetireToken:self.isoDocTok];
  self.isoDocTok = nil;
  self.isoLeavingTok = nil;
  self.isoCommittedOrigin = nil;
  self.isoNav = self.isoWantNav = nil;
  self.isoThere = self.isoHasDoc = self.isoStopping = self.isoLet = self.isoGoing = NO;
  self.isoAsked = 0;
  [self setBrowserError:@"the page's process ended" kind:3];
  vlog(@"view %d: browser page's process ended", self.vid);
  mb_host_request_frame();
}

- (void)say:(NSDictionary *)event {
  NSData *d = [NSJSONSerialization dataWithJSONObject:event options:0 error:nil];
  if (!d) return;
  [self.said addObject:[[NSString alloc] initWithData:d encoding:NSUTF8StringEncoding]];
  // (the page's, not the app's: taken as a frame begins, built where the window is out of sight too, apple.h)
  mb_host_outside_frame_in(self.wid);
}

- (void)webView:(WKWebView *)wv didStartProvisionalNavigation:(WKNavigation *)n {
  if (self.kind == 5) {
    self.documentOwnsURL = NO;
    self.loadAsked = NO;
    [self isoStarts:n];
    self.goingURL = wv.URL.absoluteString ?: @"";
    [self setBrowserError:@"" kind:0];
  }
  mb_host_request_frame();
}

static BOOL browser_addr_ok(NSString *s);

// Read-only favicon <link rel~="icon"> URL lookup for kind-5 browsers, run in WKContentWorld.defaultClientWorld
// (isolated JS realm, host-owned constant query, zero app bridge, validated strictly via browser_addr_ok).
static NSString *const kBrowserIconJS =
    @"(function(){try{var l=document.querySelectorAll('link[rel]'),b='',r=0;"
     "for(var i=0;i<l.length;i++){var t=(l[i].getAttribute('rel')||'').toLowerCase().split(/\\s+/),k=0;"
     "if(t.indexOf('icon')>=0)k=t.indexOf('shortcut')>=0?2:3;"
     "else if(t.indexOf('apple-touch-icon')>=0)k=1;"
     "if(k>r){var h=(l[i].getAttribute('href')||'').trim();"
     "if(h){var u=new URL(h,document.baseURI).href;if(/^https?:\\/\\//i.test(u)){b=u;r=k;}}}}"
     "return b;}catch(e){return '';}})()";

// A new document: scripts wait for it, stale page icon clears, and any pending site media prompt is cancelled.
- (void)webView:(WKWebView *)wv didCommitNavigation:(WKNavigation *)n {
  self.there = NO;
  if (self.kind == 5 && !self.closed) {
#if TARGET_OS_IOS
    // (given no background, it was white till here: from now on what is around the page is in the page's own colour)
    if (!self.bgGiven) {
      if (@available(iOS 15.0, *)) wv.underPageBackgroundColor = nil;
    }
#endif
    mb_web_clear_find(self);
    [self isoCommits];
    self.documentOwnsURL = YES;
    [self settleAddress];
    char orig[300];
    const char *cu = self.committedURL.UTF8String;
    self.isoCommittedOrigin = cu && *cu ? @(mb_browser_origin(cu, orig, sizeof orig)) : nil;
    self.pageIcon = @"";
    self.iconGen++;
    [self dismissDialogs:YES];
    [self denyPendingMediaNotify:YES];
    mb_host_request_frame();
  } else if (self.kind == 3 && !self.closed) {
    [self denyPendingMediaNotify:YES];
  }
}

- (void)fetchPageIcon {
  if (self.kind != 5 || self.closed || !self.web) return;
  if (@available(macOS 11.0, iOS 14.0, *)) {
    int gen = ++self.iconGen;
    __weak MBNative *me = self;
    [self.web evaluateJavaScript:kBrowserIconJS
                         inFrame:nil
                  inContentWorld:WKContentWorld.defaultClientWorld
               completionHandler:^(id res, NSError *err) {
                 (void)err;
                 MBNative *v = me;
                 if (!v || v.closed || v.iconGen != gen) return;
                 NSString *next = @"";
                 if ([res isKindOfClass:NSString.class]) {
                   NSString *s = (NSString *)res;
                   if (s.length <= 2048 && browser_addr_ok(s)) next = s;
                 }
                 if (![next isEqualToString:(v.pageIcon ?: @"")]) {
                   v.pageIcon = next;
                   mb_host_request_frame();
                 }
               }];
  }
}

- (void)runIsoScripts {
  if (!self.isoThere || !self.isoScripts.count || !self.web || self.closed || [self isoLeaves]) return;
  if (@available(macOS 11.0, iOS 14.0, *)) {
    WKContentWorld *world = [WKContentWorld worldWithName:@"invar-app"];
    int32_t vid = self.vid;
    for (NSString *js in self.isoScripts)
      [self.web evaluateJavaScript:js
                           inFrame:nil
                    inContentWorld:world
                 completionHandler:^(id res, NSError *err) {
                   (void)res;
                   if (err) vlog(@"view %d: isolated script failed: %@ %ld", vid, err.domain ?: @"none", (long)err.code);
                 }];
    [self.isoScripts removeAllObjects];
  }
}

- (void)runScripts {
  if (!self.there || !self.web || self.closed || self.unbridged) return;
  for (NSString *js in self.scripts) [self.web evaluateJavaScript:js completionHandler:nil];
  [self.scripts removeAllObjects];
}

// What its page shows now, at its view's size in device pixels, as a PNG (`still`), told as a grab is.
- (void)grabPage {
  int gen = ++self.grabGen;
  self.stillState = 1;
  self.still = nil;
  if (!self.web || self.w <= 0 || self.h <= 0) {
    self.stillState = -1;
    mb_host_outside(MB_OUTSIDE_GRAB, self.vid, -1);
    mb_host_request_frame();
    return;
  }
  __weak MBNative *me = self;
  [self.web takeSnapshotWithConfiguration:nil
                        completionHandler:^(PImage *img, NSError *e) {
                          MBNative *v = me;
                          if (!v || v.closed || v.grabGen != gen) return;
#if TARGET_OS_OSX
                          CGImageRef cg = [img CGImageForProposedRect:NULL context:nil hints:nil];
#else
                          CGImageRef cg = img.CGImage;
#endif
                          NSMutableData *png = [NSMutableData new];
                          CGImageDestinationRef d =
                              cg ? CGImageDestinationCreateWithData((__bridge CFMutableDataRef)png, CFSTR("public.png"), 1, NULL) : NULL;
                          if (d) {
                            CGImageDestinationAddImage(d, cg, NULL);
                            if (!CGImageDestinationFinalize(d)) png = nil;
                            CFRelease(d);
                          }
                          if (d && png.length) {
                            v.still = png;
                            v.stillState = 2;
                            vlog(@"view %d: page grabbed (%lu bytes)", v.vid, (unsigned long)png.length);
                          } else {
                            v.stillState = -1;
                            vlog(@"view %d: page not grabbed: %@", v.vid, e.localizedDescription);
                          }
                          mb_host_outside(MB_OUTSIDE_GRAB, v.vid, v.stillState == 2 ? 1 : -1);
                          mb_host_request_frame();
                        }];
}

static void eval_page_audio(MBNative *v, NSString *mode) {
  if (!v || !v.web || !v.audioTok.length) return;
  NSString *js = [NSString stringWithFormat:@"window.__invarAudio&&window.__invarAudio('%@','%@')", mode, v.audioTok];
#if TARGET_OS_OSX
  // Never grant a transient or sticky user gesture to page scripts when the host suspends, closes, or resumes media
  // (e.g. a getter observed during `unheard` on a `media_needs_tap` page). Matches WKWebView private-selector guards
  // elsewhere in this file; iOS stays on public APIs.
  SEL noGesture = NSSelectorFromString(@"_evaluateJavaScriptWithoutUserGesture:completionHandler:");
  if ([v.web respondsToSelector:noGesture]) {
    ((void (*)(id, SEL, NSString *, void (^)(id, NSError *)))objc_msgSend)(v.web, noGesture, js, nil);
    return;
  }
#endif
  [v.web evaluateJavaScript:js completionHandler:nil];
}

static NSString *new_audio_token(void) {
  uint64_t r[2];
  arc4random_buf(r, sizeof r);
  return [NSString stringWithFormat:@"%016llx%016llx", (unsigned long long)r[0], (unsigned long long)r[1]];
}

- (void)webView:(WKWebView *)wv didFinishNavigation:(WKNavigation *)n {
  self.there = YES;
  if (self.mediaSuspended && !self.closed) stop_page_media(self);
  [self runScripts];
  self.isoThere = self.isoHasDoc;
  [self runIsoScripts];
  if (self.kind == 3 || self.kind == 5) {
    if (self.kind == 5) {
      [self setBrowserError:@"" kind:0];
      [self fetchPageIcon];
    }
    [self refreshSnap];
    mb_host_request_frame();
    if (!self.loaded)
      vlog(@"view %d: %@ page loaded (a path of %lu)", self.vid, self.kind == 5 ? @"browser" : @"site",
           (unsigned long)wv.URL.path.length);
  }
  if (self.kind == 3 || self.kind == 5) [self tell:1];
  if (self.closed || self.loaded) return;
  self.loaded = YES;
  vlog(@"view %d: page loaded", self.vid);
  [self stood];
  // ready for the app once it is drawn (its picture for snapshots is the host's own business: mb_views_snap_all, at a
  // snapshot)
  [self tellDrawn];
  [self refreshSnap];
  mb_host_request_frame();
}

// A page's readiness, once what it loaded is on the screen (WebKit's next presentation update, as Android waits on
// WebView's visual state): told at its load, the app took away what covers it before the page's first frame was there,
// and the empty view showed for a frame or more. At once where it does not show (nothing of it to wait for) or where
// WebKit has no such call (_doAfterNextPresentationUpdate:, WKWebViewPrivate).
- (void)tellDrawn {
  SEL after = NSSelectorFromString(@"_doAfterNextPresentationUpdate:");
  if (!self.placed || !self.shown || self.w <= 0 || self.h <= 0 || ![self.web respondsToSelector:after]) {
    [self tell:1];
    return;
  }
  __weak MBNative *me = self;
  void (^drawn)(void) = ^{
    MBNative *v = me;
    if (!v || v.closed) return;
    [v tell:1];
    mb_host_request_frame();
  };
  ((void (*)(id, SEL, id))objc_msgSend)(self.web, after, drawn);
}

- (void)pageFailed:(NSError *)e {
  // a browser's: said (offline, a certificate refused, a host not found), the view kept for the next; one it went
  // from (a link cancelled, a new one begun, a navigation it stopped) is none
  if (self.kind == 5) {
    if (self.closed || ([e.domain isEqualToString:NSURLErrorDomain] && e.code == NSURLErrorCancelled) ||
        ([e.domain isEqualToString:@"WebKitErrorDomain"] && e.code == 102))
      return;
    self.pageIcon = @"";
    self.iconGen++;
    // (the address that failed as WebKit says it: a redirect's own, where one was followed)
    NSURL *at = e.userInfo[NSURLErrorFailingURLErrorKey];
    [self setBrowserError:(e.localizedDescription ?: @"the page could not be loaded")
                     kind:1
                      url:[at isKindOfClass:NSURL.class] ? at.absoluteString : self.goingURL];
    // (its domain and code on the log: the system's words, the app's to show, may carry the address)
    vlog(@"view %d: browser page failed: %@ %ld", self.vid, e.domain, (long)e.code);
    [self tell:1];
    mb_host_request_frame();
    return;
  }
  if (self.loaded || self.closed) return;
  self.failed = YES;
  [self tell:-1];
  vlog(@"view %d: page failed: %@ %ld", self.vid, e.domain, (long)e.code);
  mb_host_request_frame();
}
- (void)webView:(WKWebView *)wv didFailNavigation:(WKNavigation *)n withError:(NSError *)e {
  self.isoThere = self.isoHasDoc;
  [self runIsoScripts];
  [self pageFailed:e];
}
- (void)webView:(WKWebView *)wv didFailProvisionalNavigation:(WKNavigation *)n withError:(NSError *)e {
  [self isoStays:n];
  [self isoRest];
  [self pageFailed:e];
}

// The page's picture for snapshots (taking one is asynchronous: single-flight, coalescing concurrent asks).
- (void)refreshSnap {
  if (self.closed || !self.loaded || self.w <= 0 || self.h <= 0) return;
  if (!self.shown || !self.box.superview) {
    self.needsSnap = YES;
    return;
  }
  if (self.snapping) {
    self.snapAgain = YES;
    return;
  }
  self.snapTimerGen++;
  self.needsSnap = NO;
  self.snapAgain = NO;
  self.snapTried = YES;
  self.snapping = YES;
  __weak MBNative *me = self;
  [self.web takeSnapshotWithConfiguration:nil
                        completionHandler:^(PImage *img, NSError *e) {
                          (void)e;
                          MBNative *v = me;
                          if (!v) return;
                          if (img && !v.closed) v.snap = img;
                          v.snapping = NO;
                          if (!v.closed && v.snapAgain) {
                            v.snapAgain = NO;
                            BOOL owed = v.needsSnap;  // the one at rest (mb_host_view_place) stays due
                            [v refreshSnap];
                            if (owed) {
                              v.needsSnap = YES;
                              [v scheduleResizeSnap];
                            }
                            return;
                          }
                          mb_host_request_frame();
                        }];
}

- (void)scheduleResizeSnap {
  if (self.closed || !self.loaded || !self.shown || !self.box.superview || self.w <= 0 || self.h <= 0) return;
  NSUInteger gen = ++self.snapTimerGen;
  __weak MBNative *me = self;
  dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(250 * NSEC_PER_MSEC)),
                 dispatch_get_main_queue(), ^{
                   MBNative *v = me;
                   if (!v || v.closed || v.snapTimerGen != gen || !v.needsSnap) return;
                   v.needsSnap = NO;  // asked now: as one is being taken, the next (snapAgain) is the one at rest
                   [v refreshSnap];
                 });
}

- (CGImageRef)copySnap {
  if (!self.snap) return NULL;
#if TARGET_OS_OSX
  CGImageRef c = [self.snap CGImageForProposedRect:NULL context:nil hints:nil];
#else
  CGImageRef c = self.snap.CGImage;
#endif
  return c ? CGImageRetain(c) : NULL;
}
@end

// A frame's security origin as a bridged browser's message is told with it (browser_bridge.h's mb_browser_origin):
// "scheme://host[:port]" for an http(s) one (lower case, its default port left out, an IPv6 host in brackets), "null"
// for any other (an opaque one: a sandboxed frame's, a data: one's).
static NSString *frame_origin(WKSecurityOrigin *o) {
  NSString *proto = o.protocol.lowercaseString, *host = o.host.lowercaseString;
  if (!host.length || !([proto isEqual:@"http"] || [proto isEqual:@"https"])) return @"null";
  if ([host containsString:@":"] && ![host hasPrefix:@"["]) host = [NSString stringWithFormat:@"[%@]", host];
  NSInteger port = o.port;
  BOOL dflt = port == 0 || ([proto isEqual:@"http"] && port == 80) || ([proto isEqual:@"https"] && port == 443);
  NSString *u = dflt ? [NSString stringWithFormat:@"%@://%@/", proto, host]
                     : [NSString stringWithFormat:@"%@://%@:%ld/", proto, host, (long)port];
  // (read again as the other hosts read an address: a host of characters no host has, none)
  char out[300];
  return @(mb_browser_origin(u.UTF8String, out, sizeof out));
}

// What a page's scripts say to the app (`invarHost.post(text)`, in the page and its frames): said as `{"said":…}`
// (a bridged browser's with the frame's origin and whether it is the main frame), and the page there for the scripts
// that wait. (A handler the controller keeps, the view by a weak reference.)
@interface MBPageSays : NSObject <WKScriptMessageHandler>
@property(nonatomic) BOOL isolated;
@property(nonatomic, weak) MBNative *view;
@end
@implementation MBPageSays
- (void)userContentController:(WKUserContentController *)uc didReceiveScriptMessage:(WKScriptMessage *)m {
  MBNative *v = self.view;
  if (!v || v.closed || ![m.body isKindOfClass:NSString.class]) return;
  double age = input_age(v);
  if (self.isolated) {
    if (!v.isoBridge || v.web != m.webView || !m.frameInfo.isMainFrame) return;
    NSString *raw = (NSString *)m.body;
    if (raw.length < 4) return;
    unichar kind = [raw characterAtIndex:0];
    if (kind != 'H' && kind != 'A' && kind != 'P') return;
    NSRange c1 = [raw rangeOfString:@":" options:0 range:NSMakeRange(1, raw.length - 1)];
    if (c1.location == NSNotFound || c1.location + 1 >= raw.length) return;
    NSRange c2 = [raw rangeOfString:@":" options:0 range:NSMakeRange(c1.location + 1, raw.length - c1.location - 1)];
    if (c2.location == NSNotFound) return;
    NSString *docTok = [raw substringWithRange:NSMakeRange(1, c2.location - 1)];
    NSString *payload = [raw substringFromIndex:c2.location + 1];
    BOOL retired = [v.isoRetiredTokens containsObject:docTok] ||
                   (v.isoLeavingTok.length && [v.isoLeavingTok isEqualToString:docTok]);
    if (kind == 'H') {
      if (!retired) v.isoDocTok = docTok;
      return;
    }
    NSString *orig = frame_origin(m.frameInfo.securityOrigin);
    [v say:@{@"isolated_said" : payload, @"origin" : orig, @"main_frame" : @YES, @"input_age_ms" : @(age)}];
    // Only an active ('A') post from the currently committed document's non-retired token may
    // release queued isolated scripts. Outgoing-document ('P'/leaving/retired) posts are still
    // delivered above but never flush a pending navigation's queue.
    BOOL originOk = !v.isoCommittedOrigin.length || [v.isoCommittedOrigin isEqualToString:@"null"] ||
                    [orig isEqualToString:v.isoCommittedOrigin];
    if (kind == 'A' && !retired && v.isoDocTok.length && [docTok isEqualToString:v.isoDocTok] && originOk) {
      v.isoHasDoc = YES;
      v.isoThere = YES;
      [v runIsoScripts];
    }
    return;
  }
  if (v.kind == 5) {
    // (a bridged browser's: the frame that posted it as its web view has it, never as its page says it: its security
    // origin (an opaque one, or one not http(s): "null"; ui reads it again) and whether it is the main frame)
    if (!v.browserBridge) return;
    WKFrameInfo *fi = m.frameInfo;
    [v say:@{
      @"said" : m.body,
      @"origin" : frame_origin(fi.securityOrigin),
      @"main_frame" : @(fi.isMainFrame),
      @"input_age_ms" : @(age)
    }];
  } else {
    [v say:@{@"said" : m.body, @"input_age_ms" : @(age)}];
  }
  BOOL first = !v.there;
  v.there = YES;
  if (first && v.mediaSuspended && v.web) stop_page_media(v);
  [v runScripts];
}
@end

// A press WebKit itself vouches for (`isTrusted`), in a page that needs one to sound: VoiceOver's among them, which goes
// from the system straight to the page's own process and is no event of the app's (mb_views_note_input, MBInputNote never
// see it). WebKit runs it as a mouse press, its `mousedown` trusted; none a script makes is: an event it dispatches, in the
// page or run by the app, nor does its click() make one. (The `click` is not asked: an older WebKit, macOS 15's, trusts
// the one a label passes on, whoever clicked the label.) Heard in a world of the host's own, which the page's scripts neither see nor
// reach (its handler is there alone), before the page's own listeners, so that what the page says of the press is told
// with its age. (A page that writes itself anew, document.open, loses every listener on its window: WebKit runs the
// script in it again.)
@interface MBPagePress : NSObject <WKScriptMessageHandler>
@property(nonatomic, weak) MBNative *view;
@end
@implementation MBPagePress
- (void)userContentController:(WKUserContentController *)uc didReceiveScriptMessage:(WKScriptMessage *)m {
  MBNative *v = self.view;
  if (!v || v.closed) return;
  note_input(v);
}
@end
static NSString *const kPressScript =
    @"(function(h){function f(e){if(e.isTrusted)h.postMessage('')}"
     "window.addEventListener('mousedown',f,true)})(window.webkit.messageHandlers.press);";
static void hear_presses(MBNative *v, WKWebViewConfiguration *c) {
  if (@available(macOS 11.0, iOS 14.0, *)) {
    WKContentWorld *world = [WKContentWorld worldWithName:@"invar-press"];
    MBPagePress *h = [MBPagePress new];
    h.view = v;
    [c.userContentController addScriptMessageHandler:h contentWorld:world name:@"press"];
    [c.userContentController addUserScript:[[WKUserScript alloc] initWithSource:kPressScript
                                                                  injectionTime:WKUserScriptInjectionTimeAtDocumentStart
                                                               forMainFrameOnly:NO
                                                                 inContentWorld:world]];
  }
}

// The page's way to the app, first in every frame of it.
// (a name of each view's own for what it keeps: web_host_bridge.h)
static NSString *host_script(void) {
  return [NSString stringWithFormat:@MB_HOST_BRIDGE_JS(MB_HOST_BRIDGE_WEBKIT, "%@", ""), new_audio_token()];
}

// A page's configuration, its scripts able to speak to the app.
static WKWebViewConfiguration *page_config(MBNative *v) {
  WKWebViewConfiguration *c = [WKWebViewConfiguration new];
  MBPageSays *h = [MBPageSays new];
  h.view = v;
  [c.userContentController addScriptMessageHandler:h name:@"invar"];
  v.audioTok = new_audio_token();
  NSString *audioScript = [NSString stringWithFormat:@"%s('%@');", MB_WEB_AUDIO_HOOK_JS, v.audioTok];
  [c.userContentController addUserScript:[[WKUserScript alloc] initWithSource:host_script()
                                                                injectionTime:WKUserScriptInjectionTimeAtDocumentStart
                                                             forMainFrameOnly:NO]];
  [c.userContentController addUserScript:[[WKUserScript alloc] initWithSource:audioScript
                                                                injectionTime:WKUserScriptInjectionTimeAtDocumentStart
                                                             forMainFrameOnly:NO]];
  v.scripts = [NSMutableArray new];
  v.said = [NSMutableArray new];
  v.touchMode = @"all";
  v.headWaitMs = 60000;
  return c;
}

// A page's (kind 2: a visualization) data, one store for them all, kept across runs: what they load from the CDNs
// (a chart's library, mermaid, fonts) loaded once, from its cache after. A store of its own for each, as a site's, kept
// nothing even from one page to the next: each page loaded its libraries anew from the network as it opened. Nothing
// else of theirs is kept there: their documents have no origin of their own to keep cookies or storage for, and ask
// nothing of a server (their CSP's connect-src 'none').
static WKWebsiteDataStore *page_store(void) {
  static WKWebsiteDataStore *store;
  if (!store) store = [WKWebsiteDataStore defaultDataStore];
  return store;
}

// `needsTap`: nothing in it sounds before a person's tap (ui's NativeView::page `media_needs_tap`). WebKit's own rule for
// what is heard, added to what the configuration holds back already; a silent video plays as before.
static MBNative *open_web(int32_t vid, NSString *html, BOOL needsTap) {
  MBNative *v = [MBNative new];
  WKWebViewConfiguration *c = page_config(v);
  v.needsTap = needsTap;
  if (needsTap) {
    c.mediaTypesRequiringUserActionForPlayback |= WKAudiovisualMediaTypeAudio;
    hear_presses(v, c);
  }
  c.websiteDataStore = page_store();
  c.defaultWebpagePreferences.allowsContentJavaScript = YES;
#if TARGET_OS_IOS
  c.allowsInlineMediaPlayback = YES;
#endif
  WKWebView *wv = [[WKWebView alloc] initWithFrame:CGRectZero configuration:c];
  wv.navigationDelegate = v;
  // (its new windows (window.open, which WebKit asks of no navigation policy first) none, told to the app as links
  // left by: createWebViewWithConfiguration; its media capture requests denied)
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
  v.htmlLen = (int)[html lengthOfBytesUsingEncoding:NSUTF8StringEncoding];
  [wv loadHTMLString:html baseURL:nil];
  vlog(@"view %d: open web page (%d bytes)", vid, v.htmlLen);
  return v;
}

#ifndef MB_WEB_NO_SITE  // (a shell with no sites)
#include "apple_web_site.h"
#else
static BOOL browser_flag_ok(id x);
#endif

// A page opened with settings (kind 7: a line of JSON, a line break, its HTML), read whole or refused as
// browser_settings.h's mb_page_settings_opts reads them: `media_needs_tap` true or false if there, no other field.
static MBNative *open_web_set(int32_t vid, NSString *arg) {
  NSRange nl = [arg rangeOfString:@"\n"];
  NSString *json = nl.location == NSNotFound ? nil : [arg substringToIndex:nl.location];
  NSData *d = json && [json rangeOfCharacterFromSet:NSCharacterSet.controlCharacterSet].location == NSNotFound
                  ? [json dataUsingEncoding:NSUTF8StringEncoding] : nil;
  id o = d ? [NSJSONSerialization JSONObjectWithData:d options:0 error:nil] : nil;
  BOOL ok = [o isKindOfClass:NSDictionary.class];
  for (id k in ok ? [o allKeys] : @[])
    if (![k isEqual:@"media_needs_tap"]) ok = NO;
  id tap = ok ? o[@"media_needs_tap"] : nil;
  if (!ok || !browser_flag_ok(tap)) {
    vlog(@"view %d: page refused its settings", vid);
    return nil;
  }
  return open_web(vid, [arg substringFromIndex:NSMaxRange(nl)], [tap boolValue]);
}

// ---- a browser (kind 5): the open web, untrusted ----

// What a browser's main frame does going to `u`: "go" (http, https, about:blank), "file" (the device's files: stopped
// everywhere), "stop" (javascript:, data:, blob:, other about:), "leave" (another scheme: told to the app).
static NSString *mb_browser_rule(NSURL *u) {
  NSString *sc = u.scheme.lowercaseString ?: @"";
  if (([sc isEqualToString:@"http"] || [sc isEqualToString:@"https"]) && u.host.length) return @"go";
  if ([sc isEqualToString:@"about"]) return [u.absoluteString.lowercaseString isEqualToString:@"about:blank"] ? @"go" : @"stop";
  if ([sc isEqualToString:@"file"]) return @"file";
  if (!sc.length || [sc isEqualToString:@"javascript"] || [sc isEqualToString:@"data"] || [sc isEqualToString:@"blob"] ||
      [sc isEqualToString:@"http"] || [sc isEqualToString:@"https"])
    return @"stop";
  return @"leave";
}

// Whether the authority of the address `s` (between its // and its path, query or fragment) is a host and maybe a
// port, as the app's own check has it (ui's browser_url_allowed): no @ in it, a host not empty (an IPv6 one in
// brackets; a name or an IPv4 address with no colon in it), a port all digits.
static BOOL browser_authority_ok(NSString *s) {
  NSRange sep = [s rangeOfString:@"://"];
  if (sep.location == NSNotFound) return NO;
  NSString *rest = [s substringFromIndex:NSMaxRange(sep)];
  NSRange end = [rest rangeOfCharacterFromSet:[NSCharacterSet characterSetWithCharactersInString:@"/?#"]];
  NSString *a = end.location == NSNotFound ? rest : [rest substringToIndex:end.location];
  if (!a.length || [a containsString:@"@"]) return NO;
  NSUInteger hostEnd = a.length;
  if ([a hasPrefix:@"["]) {
    NSRange close = [a rangeOfString:@"]"];
    if (close.location == NSNotFound || close.location < 2) return NO;
    hostEnd = close.location + 1;
    if (hostEnd < a.length && [a characterAtIndex:hostEnd] != ':') return NO;
  } else {
    NSRange colon = [a rangeOfString:@":"];
    if (colon.location != NSNotFound) hostEnd = colon.location;
    if (hostEnd == 0 || [[a substringToIndex:hostEnd] rangeOfCharacterFromSet:[NSCharacterSet characterSetWithCharactersInString:@"[]"]].location != NSNotFound)
      return NO;
  }
  for (NSUInteger i = hostEnd + 1; i < a.length; i++)
    if ([a characterAtIndex:i] < '0' || [a characterAtIndex:i] > '9') return NO;
  return YES;
}

// Whether the app may send a browser to `s` (view_open, view_site_load): an http(s) address with a host, no user or
// password in it.
static BOOL browser_addr_ok(NSString *s) {
  NSURL *u = s ? [NSURL URLWithString:s] : nil;
  return u && [mb_browser_rule(u) isEqualToString:@"go"] && ![u.scheme.lowercaseString isEqualToString:@"about"] &&
         !u.user && !u.password && u.host.length > 0 && browser_authority_ok(s);
}

#include "apple_web_store.h"

#include "apple_web_cookies.h"

// A browser's `arg` (@hostapi.view_open kind 5) taken apart: its address (returned), its settings past a line break
// (ui's browser_settings: `partition`, `leave_zones`) in `partition` and `zones`; nil where they are not one JSON
// object and nothing after it, a partition not a string or with a control character in it, or zones not an array of
// strings (opened with none: what was asked cannot be kept, nor guessed).
// Whether `x` is a JSON true or false (NSJSONSerialization's: a CFBoolean), or not there.
static BOOL browser_flag_ok(id x) { return !x || (x == (id)kCFBooleanTrue || x == (id)kCFBooleanFalse); }

// Whether `s` is printable ASCII (0x20..0x7E) at most 256 bytes (browser_settings.h's mb_bs_ua_app_ok).
static BOOL browser_ua_app_ok(NSString *s) {
  if (!s || s.length > 256) return NO;
  for (NSUInteger i = 0; i < s.length; i++) {
    unichar c = [s characterAtIndex:i];
    if (c < 0x20 || c >= 0x7f) return NO;
  }
  return YES;
}

// What a browser asks beyond its partition and zones (browser_settings.h's mb_browser_opts, read as it reads them).
typedef struct {
  BOOL persistent, openTab, hover, download, downloadAsk, mediaAsk, dialogAsk, backgroundPlayback, muted, scroll, hasBg, hasBgP3,
      bridge, isolatedBridge, windowOpen;
  uint32_t bg;
  double bgP3[4];
  char userAgentApp[257];
} MBBrowserOpts;

static BOOL browser_preload(id pb, NSString **script) {
  *script = nil;
  if (!pb) return YES;
  if (![pb isKindOfClass:NSString.class]) return NO;
  char *bytes = NULL;
  size_t len = 0;
  const char *b64 = [(NSString *)pb UTF8String];
  if (!b64 || strlen(b64) != [(NSString *)pb lengthOfBytesUsingEncoding:NSUTF8StringEncoding] ||
      !mb_browser_preload_decode(b64, &bytes, &len))
    return NO;
  if (len) *script = [[NSString alloc] initWithBytes:bytes length:len encoding:NSUTF8StringEncoding];
  free(bytes);
  return !len || *script != nil;
}

static BOOL browser_isolated_settings(NSDictionary *o, MBBrowserOpts *opts, NSString **preload) {
  if (![o isKindOfClass:NSDictionary.class] || !browser_flag_ok(o[@"isolated_bridge"])) return NO;
  opts->isolatedBridge = [o[@"isolated_bridge"] boolValue];
  return browser_preload(o[@"isolated_preload_b64"], preload);
}

static NSString *browser_arg(NSString *arg, NSString **partition, NSArray<NSString *> **zones, MBBrowserOpts *opts,
                             NSString **preload, NSString **isolated) {
  *partition = @"";
  *zones = @[];
  *preload = nil;
  *isolated = nil;
  memset(opts, 0, sizeof *opts);
  NSRange nl = [arg rangeOfString:@"\n"];
  if (nl.location == NSNotFound) return arg;
  NSData *d = [[arg substringFromIndex:NSMaxRange(nl)] dataUsingEncoding:NSUTF8StringEncoding];
  id o = d ? [NSJSONSerialization JSONObjectWithData:d options:0 error:nil] : nil;
  if (![o isKindOfClass:NSDictionary.class]) return nil;
  id p = o[@"partition"], zl = o[@"leave_zones"];
  if (p && (![p isKindOfClass:NSString.class] || !browser_partition_ok(p))) return nil;
  if (zl && ![zl isKindOfClass:NSArray.class]) return nil;
  NSMutableArray<NSString *> *zs = [NSMutableArray new];
  for (id z in (NSArray *)zl) {
    if (![z isKindOfClass:NSString.class]) return nil;
    if ([z length]) [zs addObject:z];
  }
  // (`persistent`, `open_tab`, `hover`, `download`, `media_ask` true or false; `bg` a whole number from 0 to
  // 0xFFFFFFFF, no fraction nor exponent: anything else refuses the view, as browser_settings.h has it)
  id keep = o[@"persistent"], tab = o[@"open_tab"], hover = o[@"hover"], dl = o[@"download"], ma = o[@"media_ask"], bg = o[@"bg"], ua = o[@"user_agent_app"];
  if (!browser_flag_ok(keep) || !browser_flag_ok(tab) || !browser_flag_ok(hover) || !browser_flag_ok(dl) || !browser_flag_ok(o[@"download_ask"]) || !browser_flag_ok(ma) ||
      !browser_flag_ok(o[@"dialog_ask"]) || !browser_flag_ok(o[@"background_playback"]) || !browser_flag_ok(o[@"muted"]) ||
      !browser_flag_ok(o[@"scroll"]) || !browser_flag_ok(o[@"window_open"])) return nil;
  // (`bridge` true or false; `preload_b64` a string browser_bridge.h decodes: standard padded base64 of at most 256 KiB
  // of UTF-8 with no NUL in it, an empty one none)
  id br = o[@"bridge"];
  if (!browser_flag_ok(br) || !browser_preload(o[@"preload_b64"], preload) ||
      !browser_isolated_settings(o, opts, isolated)) return nil;
  if (ua && (![ua isKindOfClass:NSString.class] || !browser_ua_app_ok(ua))) return nil;
  if (bg) {
    if (![bg isKindOfClass:NSNumber.class] || bg == (id)kCFBooleanTrue || bg == (id)kCFBooleanFalse) return nil;
    const char *t = [bg objCType];
    if (!t || t[0] == 'd' || t[0] == 'f') return nil;
    long long n = [bg longLongValue];
    if (n < 0 || n > 0xFFFFFFFFll) return nil;
    opts->hasBg = YES;
    opts->bg = (uint32_t)n;
  }
  id bgP3 = o[@"bg_p3"];
  if (bgP3 && [bgP3 isKindOfClass:NSArray.class] && [(NSArray *)bgP3 count] == 4) {
    BOOL okP3 = YES;
    for (int i = 0; i < 4; i++) {
      id item = ((NSArray *)bgP3)[(NSUInteger)i];
      if (![item isKindOfClass:NSNumber.class] || item == (id)kCFBooleanTrue || item == (id)kCFBooleanFalse) {
        okP3 = NO;
        break;
      }
      double v = [item doubleValue];
      if (!isfinite(v) || v < 0.0 || v > 1.0) {
        okP3 = NO;
        break;
      }
      opts->bgP3[i] = v;
    }
    if (okP3) opts->hasBgP3 = YES;
  }
  if (ua && [(NSString *)ua length]) {
    const char *utf8 = [(NSString *)ua UTF8String];
    if (!utf8 || strlen(utf8) > 256) return nil;
    memcpy(opts->userAgentApp, utf8, strlen(utf8) + 1);
  }
  if (p) *partition = p;
  *zones = zs;
  // (the default partition is never kept on the device)
  opts->persistent = [keep boolValue] && (*partition).length > 0;
  opts->openTab = [tab boolValue];
  opts->hover = [hover boolValue];
  opts->download = [dl boolValue];
  opts->downloadAsk = [o[@"download_ask"] boolValue];
  opts->dialogAsk = [o[@"dialog_ask"] boolValue];
  opts->backgroundPlayback = [o[@"background_playback"] boolValue];
  opts->muted = [o[@"muted"] boolValue];
  opts->scroll = [o[@"scroll"] boolValue];
  opts->mediaAsk = [ma boolValue];
  opts->bridge = [br boolValue];
  opts->windowOpen = [o[@"window_open"] boolValue];
  return [arg substringToIndex:nl.location];
}

static NSArray<NSString *> *browser_watched(void) {
  if (@available(macOS 13.0, iOS 16.0, *)) {
    return @[ @"title", @"URL", @"canGoBack", @"canGoForward", @"loading", @"estimatedProgress", @"fullscreenState" ];
  }
  return @[ @"title", @"URL", @"canGoBack", @"canGoForward", @"loading", @"estimatedProgress" ];
}

int32_t mb_host_browser_caps(void) {
  // background_playback skips in-app hide suspend/mute on Apple (OS app-backgrounding still applies on iOS); popups
  // (`window_open`)
  int32_t caps = 4 | 32;
  if (@available(macOS 11.0, iOS 14.0, *)) caps |= 64;
#if TARGET_OS_OSX
  caps |= 1;  // focus events via NSWindow firstResponder KVO + key notifications
  if (wk_supports_set_page_muted()) caps |= 8;
  if (wk_supports_is_playing_audio()) caps |= 16;
#endif
#if TARGET_OS_IOS
  caps |= 128;  // scroll events via WKWebView.scrollView KVO + panGestureRecognizer
  caps |= 256;  // dynamic browser bottom scroll inset via WKWebView.scrollView.contentInset
  caps |= 512;  // one-shot browser viewport snapshot via WKWebView takeSnapshotWithConfiguration:
#endif
  if (@available(macOS 13.0, iOS 16.0, *)) {
    caps |= 2;  // fullscreenState KVO
  }
  return caps;
}

// A browser's background (0xRRGGBBAA, with optional Display P3 channels): what its web view shows before and around
// its page (its under-page area; on iOS its own and its scroll view's too), white where it was given none (on iOS until
// its first page is there: see wire_browser).
static void browser_set_background_ex(MBNative *v, uint32_t rgba, BOOL hasP3, double pr, double pg, double pb, double pa) {
  v.bgGiven = YES;
  v.bgRgba = rgba;
  v.hasBgP3 = hasP3;
  v.bgP3R = pr;
  v.bgP3G = pg;
  v.bgP3B = pb;
  v.bgP3A = pa;
  CGFloat r = hasP3 ? (CGFloat)pr : (rgba >> 24 & 255) / 255.0;
  CGFloat g = hasP3 ? (CGFloat)pg : (rgba >> 16 & 255) / 255.0;
  CGFloat b = hasP3 ? (CGFloat)pb : (rgba >> 8 & 255) / 255.0;
  CGFloat a = hasP3 ? (CGFloat)pa : (rgba & 255) / 255.0;
#if TARGET_OS_OSX
  if (@available(macOS 12.0, *)) {
    v.web.underPageBackgroundColor = hasP3 ? [NSColor colorWithDisplayP3Red:r green:g blue:b alpha:a]
                                           : [NSColor colorWithSRGBRed:r green:g blue:b alpha:a];
  }
#else
  UIColor *c = hasP3 ? [UIColor colorWithDisplayP3Red:r green:g blue:b alpha:a]
                     : [UIColor colorWithRed:r green:g blue:b alpha:a];
  v.web.opaque = a >= 1;
  v.web.backgroundColor = c;
  v.web.scrollView.backgroundColor = c;
  if (@available(iOS 15.0, *)) v.web.underPageBackgroundColor = c;
#endif
  sync_bg_view(v);
}

static void browser_set_background(MBNative *v, uint32_t rgba) {
  browser_set_background_ex(v, rgba, NO, 0.0, 0.0, 0.0, 0.0);
}

static void browser_set_bottom_inset(MBNative *v, double bottom) {
#if TARGET_OS_IOS
  if (!v || v.kind != 5 || v.closed) return;
  double b = (isfinite(bottom) && bottom > 0.0) ? bottom : 0.0;
  v.bottomInset = b;
  WKWebView *wv = v.web;
  if (!wv) return;
  UIScrollView *sv = wv.scrollView;
  if (!sv) return;
  UIEdgeInsets ci = sv.contentInset;
  if (fabs((double)ci.bottom - b) > 1e-6) {
    ci.bottom = (CGFloat)b;
    sv.contentInset = ci;
  }
  UIEdgeInsets si = sv.verticalScrollIndicatorInsets;
  if (fabs((double)si.bottom - b) > 1e-6) {
    si.bottom = (CGFloat)b;
    sv.verticalScrollIndicatorInsets = si;
  }
#else
  (void)v;
  (void)bottom;
#endif
}

// The second step: a browser's web view, whoever made it, given the view's settings, its events and its background.
static void wire_browser(MBNative *v, WKWebView *wv, MBBrowserOpts opts, BOOL bridged, NSString *partition, NSArray<NSString *> *zones,
                         BOOL keep) {
  v.browserBridge = opts.bridge;
  v.browserBridged = bridged;
  v.scripts = [NSMutableArray new];
  v.said = [NSMutableArray new];
  v.touchMode = @"all";
  v.headWaitMs = 60000;
  v.scale = 1;
  v.pageError = @"";
  v.pageErrorKind = 0;
  v.pageErrorURL = @"";
  v.goingURL = @"";
  v.committedURL = @"";
  v.loadAsked = YES;
  v.pageIcon = @"";
  v.partition = partition;
  v.zones = zones;
  v.persistent = keep;
  v.openTab = opts.openTab;
  v.windowOpen = opts.windowOpen;
  v.downloadTold = opts.download;
#if TARGET_OS_OSX
  if (opts.downloadAsk) v.downloads = [NSMutableDictionary new];
#endif
  v.dialogAsk = opts.dialogAsk;
  v.backgroundPlayback = opts.backgroundPlayback;
  v.userMuted = opts.muted;
  v.mediaAsk = opts.mediaAsk;
  v.mediaAsks = [NSMutableDictionary new];
  wv.navigationDelegate = v;
  wv.UIDelegate = v;
  // (a trackpad's two-finger swipe, an edge swipe on iOS: back and forward in its own history, as a browser has them)
  wv.allowsBackForwardNavigationGestures = YES;
#if TARGET_OS_IOS
  wv.scrollView.contentInsetAdjustmentBehavior = UIScrollViewContentInsetAdjustmentNever;
  if (opts.scroll) {
    UIScrollView *sv = wv.scrollView;
    if (sv) {
      [sv addObserver:v forKeyPath:@"contentOffset" options:0 context:kBrowserScroll];
      [sv addObserver:v forKeyPath:@"contentSize" options:0 context:kBrowserScroll];
      [sv addObserver:v forKeyPath:@"bounds" options:0 context:kBrowserScroll];
      [sv.panGestureRecognizer addTarget:v action:@selector(browserScrollPanChanged:)];
      v.scrollObserved = sv;
    }
  }
#endif
  v.web = wv;
  // Apply initial app mute before the first navigation so frame 0 cannot leak audio.
  set_page_muted(wv, v.userMuted);
  v.effectiveMuted = v.userMuted;
  // (its background, before its first page is drawn: the app's where it gave one, else white; on iOS its web view gives
  // that white up for WebKit's native nil default as its first page commits (didCommitNavigation), so
  // scrollView.contentInset matches dark and light pages alike)
#if TARGET_OS_IOS
  if (opts.hasBg) {
    browser_set_background_ex(v, opts.bg, opts.hasBgP3,
                              opts.bgP3[0], opts.bgP3[1], opts.bgP3[2], opts.bgP3[3]);
  } else {
    v.bgRgba = 0xFFFFFFFFu;
    v.hasBgP3 = NO;
    if (@available(iOS 15.0, *)) wv.underPageBackgroundColor = UIColor.whiteColor;
    sync_bg_view(v);
  }
#else
  browser_set_background_ex(v, opts.hasBg ? opts.bg : 0xFFFFFFFFu, opts.hasBgP3,
                            opts.bgP3[0], opts.bgP3[1], opts.bgP3[2], opts.bgP3[3]);
#endif
  v.bgGiven = opts.hasBg;
  for (NSString *k in browser_watched()) [wv addObserver:v forKeyPath:k options:0 context:kBrowser];
  v.browserWatched = YES;
#if TARGET_OS_OSX
  if (wk_supports_is_playing_audio()) {
    [wv addObserver:v forKeyPath:@"_isPlayingAudio" options:0 context:kBrowserAudio];
    v.audioPlayingWatched = YES;
    v.audioPlaying = wk_is_playing_audio(wv);
  }
#endif
  v.content = wv;
}

// What the app has in a browser's page, in every document of it: the bridge where it asked for one, and its preload
// after it, before any of its page's own (it may keep invarHost.post for itself and take window.invarHost away).
static void browser_scripts(MBNative *v, WKUserContentController *uc, BOOL bridge, NSString *preload) {
  if (bridge) {
    MBPageSays *h = [MBPageSays new];
    h.view = v;
    [uc addScriptMessageHandler:h name:@"invar"];
    [uc addUserScript:[[WKUserScript alloc] initWithSource:host_script()
                                             injectionTime:WKUserScriptInjectionTimeAtDocumentStart
                                          forMainFrameOnly:NO]];
  }
  if (preload.length) {
    [uc addUserScript:[[WKUserScript alloc] initWithSource:preload
                                             injectionTime:WKUserScriptInjectionTimeAtDocumentStart
                                          forMainFrameOnly:NO]];
  }
  v.preload = preload ?: @"";
}

// Registration is synchronous. An exception (for example a duplicate handler name) must leave no
// navigable web view. WebKit runs these scripts in order, including on a document.open() rewrite.
static BOOL browser_isolated_scripts(MBNative *v, WKUserContentController *uc, BOOL bridge, NSString *preload) {
  if (!bridge && !preload.length) return YES;
  if (@available(macOS 11.0, iOS 14.0, *)) {
    @try {
      WKContentWorld *world = [WKContentWorld worldWithName:@"invar-app"];
      if (!world || !uc) return NO;
      v.isoScripts = [NSMutableArray new];
      v.isoBridge = bridge;
      if (bridge) {
        MBPageSays *h = [MBPageSays new];
        h.view = v;
        h.isolated = YES;
        [uc addScriptMessageHandler:h contentWorld:world name:@"invarIso"];
        NSString *js = [NSString stringWithFormat:@MB_HOST_BRIDGE_ISO_JS(MB_HOST_BRIDGE_WEBKIT_ISO, "%@", ""), new_audio_token()];
        [uc addUserScript:[[WKUserScript alloc] initWithSource:js
                                                 injectionTime:WKUserScriptInjectionTimeAtDocumentStart
                                              forMainFrameOnly:YES inContentWorld:world]];
      }
      if (preload.length) {
        [uc addUserScript:[[WKUserScript alloc] initWithSource:preload
                                                 injectionTime:WKUserScriptInjectionTimeAtDocumentStart
                                              forMainFrameOnly:YES inContentWorld:world]];
      }
      return YES;
    } @catch (NSException *exception) {
      return NO;
    }
  }
  return NO;
}

static MBNative *isolated_install_error(NSString *url) {
  MBNative *v = [MBNative new];
  v.content = [[PView alloc] initWithFrame:CGRectZero];
  v.said = [NSMutableArray new];
  [v setBrowserError:@"could not install isolated browser scripts" kind:1 url:url];
  return v;
}

// A popup of `opener`'s page, its web view made with the configuration WebKit gives (another would cut its
// `window.opener`): what the app gave its opener its own too, but for the opener's own state (hover, mute). Its first
// address WebKit's to load; `blob` where that is one its opener made; `preload` its opener's, or one of its own.
static MBNative *popup_browser(MBNative *opener, WKWebViewConfiguration *c, NSString *blob, NSString *preload, NSString *isolated) {
  MBNative *v = [MBNative new];
  MBBrowserOpts opts;
  memset(&opts, 0, sizeof opts);
  opts.openTab = opener.openTab;
  opts.windowOpen = YES;
  opts.download = opener.downloadTold;
#if TARGET_OS_OSX
  opts.downloadAsk = opener.downloads != nil;
#endif
  opts.dialogAsk = opener.dialogAsk;
  opts.mediaAsk = opener.mediaAsk;
  opts.backgroundPlayback = opener.backgroundPlayback;
  opts.bridge = opener.browserBridge;
  opts.hasBg = opener.bgGiven;  // (the white of one given none is not passed on: on iOS a dark page would show it)
  opts.bg = opener.bgRgba;
  opts.hasBgP3 = opener.hasBgP3;
  opts.bgP3[0] = opener.bgP3R;
  opts.bgP3[1] = opener.bgP3G;
  opts.bgP3[2] = opener.bgP3B;
  opts.bgP3[3] = opener.bgP3A;
  // (WebKit's configuration has the opener's own controller in it: the popup's words would be heard as the opener's)
  c.userContentController = [WKUserContentController new];
  if (isolated) {
    NSData *data = [isolated dataUsingEncoding:NSUTF8StringEncoding];
    id o = data ? [NSJSONSerialization JSONObjectWithData:data options:0 error:nil] : nil;
    NSString *script = nil;
    if (!browser_isolated_settings(o, &opts, &script) ||
        !browser_isolated_scripts(v, c.userContentController, opts.isolatedBridge, script))
      return isolated_install_error(blob);
  }
  browser_scripts(v, c.userContentController, opts.bridge, preload);
  WKWebView *wv = [[WKWebView alloc] initWithFrame:CGRectZero configuration:c];
  wire_browser(v, wv, opts, opts.bridge || preload.length > 0, opener.partition, opener.zones, opener.persistent);
  v.isPopup = YES;
  v.popupBlob = blob;
  v.loadAsked = NO;  // (nothing the app asked for)
  return v;
}

// The first: the engine asked for the web view.
static MBNative *open_browser(int32_t vid, NSString *arg) {
  NSString *partition = nil;
  NSArray<NSString *> *zones = nil;
  MBBrowserOpts opts;
  NSString *preload = nil, *isolated = nil;
  NSString *url = browser_arg(arg, &partition, &zones, &opts, &preload, &isolated);
  if (!url) {
    vlog(@"view %d: browser refused its settings", vid);
    return nil;
  }
  NSURL *u = [NSURL URLWithString:url];
  if (!browser_addr_ok(url)) {
    vlog(@"view %d: browser refused its first address (%@)", vid, u.scheme ?: @"none");
    return nil;
  }
  MBNative *v = [MBNative new];
  // (a partition being deleted from the device: the run's store of it, never the one being deleted)
  BOOL keep = opts.persistent && partition.length && !browser_being_deleted(partition);
  if (opts.persistent && !keep) vlog(@"view %d: browser kept for the run alone (its partition being deleted)", vid);
  WKWebsiteDataStore *store = browser_store(partition, keep);
  BOOL allow_popups = opts.windowOpen && wk_by_person_sel();
#if TARGET_OS_IOS
  BOOL ephemeral_named = partition.length > 0 && !keep;
  if (!ephemeral_named && prewarm_web && !opts.userAgentApp[0] &&
      prewarm_partition && [prewarm_partition isEqualToString:partition] &&
      prewarm_persistent == keep &&
      prewarm_store_gen == browser_drop_gen_of(partition) &&
      prewarm_web.configuration.websiteDataStore == store) {
    WKWebView *wv = prewarm_web;
    prewarm_web = nil;
    prewarm_partition = nil;
    prewarm_persistent = NO;
    prewarm_store_gen = 0;
    prewarm_gen++;
    prewarm_scheduled = NO;
    wv.configuration.preferences.javaScriptCanOpenWindowsAutomatically = allow_popups;
    browser_scripts(v, wv.configuration.userContentController, opts.bridge, preload);
    if (!browser_isolated_scripts(v, wv.configuration.userContentController, opts.isolatedBridge, isolated)) {
      [wv stopLoading];
      return isolated_install_error(url);
    }
    wire_browser(v, wv, opts, opts.bridge || preload.length > 0, partition, zones, keep);
    [wv loadRequest:[NSURLRequest requestWithURL:u]];
    vlog(@"view %d: open browser (prewarmed) at %@://%@", vid, u.scheme, u.host);
    return v;
  }
#endif
  // (no page_config: nothing of the app's in its page by default: no message handler, no script of the host's, no
  // audio hook; a bridge only where the app asked for one, and no audio hook even then)
  WKWebViewConfiguration *c = browser_base_config(store, allow_popups, opts.userAgentApp);
  browser_scripts(v, c.userContentController, opts.bridge, preload);
  if (!browser_isolated_scripts(v, c.userContentController, opts.isolatedBridge, isolated))
    return isolated_install_error(url);
  WKWebView *wv = [[WKWebView alloc] initWithFrame:CGRectZero configuration:c];
  wire_browser(v, wv, opts, opts.bridge || preload.length > 0, partition, zones, keep);
  [wv loadRequest:[NSURLRequest requestWithURL:u]];
#if TARGET_OS_IOS
  if (prewarm_web && !ephemeral_named) prewarm_release_ios();
#endif
  vlog(@"view %d: open browser at %@://%@", vid, u.scheme, u.host);
  return v;
}

#if TARGET_OS_IOS
// A finger touching down on a page (iOS): noted on it (lastInputMs), as a person's own input, and told with what it
// says next (`input_age_ms`). It never recognizes anything, holds no touch back and cancels none: the page and the
// app have every touch as before. UIKit's touches alone come here, none a page's script makes.
@interface MBInputNote : UIGestureRecognizer
@property(nonatomic, weak) MBNative *page;
@end
@implementation MBInputNote
- (void)touchesBegan:(NSSet<UITouch *> *)touches withEvent:(UIEvent *)event {
  MBNative *v = self.page;
  if (v && !v.closed) note_input(v);
  self.state = UIGestureRecognizerStateFailed;
}
- (BOOL)canPreventGestureRecognizer:(UIGestureRecognizer *)g {
  (void)g;
  return NO;
}
- (BOOL)canBePreventedByGestureRecognizer:(UIGestureRecognizer *)g {
  (void)g;
  return NO;
}
@end
#endif

static void set_page_muted(WKWebView *wv, BOOL muted) {
#if TARGET_OS_OSX
  if (!wv) return;
  SEL sel = NSSelectorFromString(@"_setPageMuted:");
  if ([wv respondsToSelector:sel]) {
    ((void (*)(id, SEL, NSUInteger))objc_msgSend)(wv, sel, muted ? 1 : 0);
  }
#else
  (void)wv;
  (void)muted;
#endif
}

static void set_page_ignores_mouse_move(MBNative *v, BOOL ignore) {
#if TARGET_OS_OSX
  if (!v || !v.web || v.ignoringMouseMove == ignore) return;
  if (ignore && !v.closed && v.shown && NSEvent.pressedMouseButtons != 0) return;
  v.ignoringMouseMove = ignore;
  SEL sel = NSSelectorFromString(@"_setIgnoresMouseMoveEvents:");
  if ([v.web respondsToSelector:sel]) {
    ((void (*)(id, SEL, BOOL))objc_msgSend)(v.web, sel, ignore);
  }
#else
  (void)v;
  (void)ignore;
#endif
}

// Stops the media of a page put away, and the page's own audio (web_audio_hook.h), once WebKit has told the page it is
// out of sight (later in the same turn of the run loop). WebKit stacks the reasons for which an <audio> or <video>
// stands still: the first one holds, and whoever takes a reason back takes the last. A page going out of sight gives
// one to each element that does not sound just then, so one the host had stopped before had the host's reason first and
// the page's last: shown again, the host took back the page's, and its own held until the page was next seen. A window
// covered or minimized by then does not show it, so the sound stayed off, though a page out of sight with its window
// plays on.
static void stop_page_media(MBNative *v) {
  __weak MBNative *page = v;
  void (^stop)(void) = ^{
    MBNative *p = page;
    // (shown again, or closed, meanwhile)
    if (!p || p.closed || !p.mediaSuspended) return;
    if (!p.mediaStopped) {
      p.mediaStopped = YES;
      if (@available(macOS 12.0, iOS 15.0, *)) {
        [p.web setAllMediaPlaybackSuspended:YES completionHandler:nil];
      }
    }
    if (p.there) eval_page_audio(p, @"suspend");
  };
#if TARGET_OS_OSX
  // (WKWebViewPrivate; at once where the page has nothing left to be told. Not iOS: there WebKit takes a page whose
  // view is hidden for one in sight)
  SEL once_told = NSSelectorFromString(@"_doAfterActivityStateUpdate:");
  if ([v.web respondsToSelector:once_told]) {
    ((void (*)(id, SEL, void (^)(void)))objc_msgSend)(v.web, once_told, stop);
    return;
  }
#endif
  stop();
}

// A page the app has put away (not placed yet, placed not shown, or its window closed) is muted, its media and its own
// audio stopped, unless it asked to play on (`background_playback`). One only out of sight with its window (minimized,
// hidden, covered, the app hidden) plays on, as a browser's does: WebKit sees by itself that its view is not on the
// screen, and stops its drawing and slows its timers.
static void sync_page_media(MBNative *v) {
  if (!v || !is_page(v) || !v.web) return;
  BOOL putAway = !v.shown || !v.placed || v.wid < 0;
  BOOL suspend = v.closed || (!v.backgroundPlayback && putAway);
  BOOL muted = suspend || v.userMuted;
  if (v.effectiveMuted != muted) {
    v.effectiveMuted = muted;
    set_page_muted(v.web, muted);
  }
  if (v.mediaSuspended == suspend) return;
  v.mediaSuspended = suspend;
  if (suspend) {
    stop_page_media(v);
    return;
  }
  // (shown again before it was stopped: nothing to take back)
  if (!v.mediaStopped) return;
  v.mediaStopped = NO;
  if (@available(macOS 12.0, iOS 15.0, *)) {
    [v.web setAllMediaPlaybackSuspended:NO completionHandler:nil];
  }
  if (v.there) eval_page_audio(v, v.needsTap && !v.hasInput ? @"unheard" : @"resume");
}

// The web view of a view closed (`closed` set already) silenced, stopped and let go of: nothing asked of it after.
static void close_web(MBNative *v) {
  if (@available(macOS 12.0, iOS 15.0, *)) {
    [v.web setAllMediaPlaybackSuspended:YES completionHandler:nil];
  }
  v.mediaSuspended = YES;
  v.effectiveMuted = YES;
  set_page_muted(v.web, YES);
  [v dismissDialogs:NO];
  eval_page_audio(v, @"close");
  [v.web stopLoading];
#if TARGET_OS_OSX
  if (v.audioPlayingWatched) {
    [v.web removeObserver:v forKeyPath:@"_isPlayingAudio" context:kBrowserAudio];
    v.audioPlayingWatched = NO;
  }
  v.audioPlaying = NO;
#endif
#if TARGET_OS_IOS
  [v stopBrowserScroll];
#endif
  if (v.browserWatched) {
    for (NSString *k in browser_watched()) [v.web removeObserver:v forKeyPath:k context:kBrowser];
    v.browserWatched = NO;
  }
  // (a browser's, a site's and a page's: its delegate let go of, nothing asked of it once closed)
  if (v.kind == 5 || v.kind == 3 || v.kind == 2) v.web.UIDelegate = nil;
  v.web.navigationDelegate = nil;
  [v.web.configuration.userContentController removeScriptMessageHandlerForName:@"invar"];
  if (@available(macOS 11.0, iOS 14.0, *)) {
    if (v.isoBridge) [v.web.configuration.userContentController removeScriptMessageHandlerForName:@"invarIso"
                                                                                    contentWorld:[WKContentWorld worldWithName:@"invar-app"]];
  }
  [v.isoScripts removeAllObjects];
  v.isoNav = v.isoWantNav = nil;
#if TARGET_OS_OSX
  // Avoid queueing a fresh blank-page navigation IPC right before tearing down the WKWebView on macOS.
  SEL closeSel = NSSelectorFromString(@"_close");
  if ([v.web respondsToSelector:closeSel]) {
    ((void (*)(id, SEL))objc_msgSend)(v.web, closeSel);
  } else {
    [v.web loadHTMLString:@"" baseURL:nil];
  }
#else
  [v.web loadHTMLString:@"" baseURL:nil];
#endif
  for (MBSiteReq *q in v.reqs.allValues) q.gone = YES;
  [v.reqs removeAllObjects];
  v.offlineWait = nil;
  [v denyPendingMediaNotify:NO];
}

#if TARGET_OS_OSX
static void leave_page_hover(MBNative *v, NSEvent *srcEvent) {
  if (!v || !is_page(v) || !v.pageHovered) return;
  v.pageHovered = NO;
  WKWebView *wv = v.web;
  if (!wv) return;
  NSInteger winNum = srcEvent ? srcEvent.windowNumber : (wv.window ? wv.window.windowNumber : 0);
  NSTimeInterval ts = srcEvent ? srcEvent.timestamp : 0;
  for (NSTrackingArea *ta in [wv.trackingAreas copy]) {
    if (ta.owner && [ta.owner respondsToSelector:@selector(mouseExited:)]) {
      NSEvent *ev = [NSEvent enterExitEventWithType:NSEventTypeMouseExited
                                           location:NSMakePoint(-1, -1)
                                      modifierFlags:0
                                          timestamp:ts
                                       windowNumber:winNum
                                            context:nil
                                        eventNumber:0
                                     trackingNumber:0
                                           userData:NULL];
      [ta.owner mouseExited:ev];
    }
  }
}

static void resign_page_focus(MBNative *v) {
  NSWindow *w = v.box.window;
  if (!w) return;
  NSResponder *fr = w.firstResponder;
  if ([fr isKindOfClass:NSView.class] && [(NSView *)fr isDescendantOf:v.box]) {
    NSView *canvas = nil;
    for (NSView *sib in w.contentView.subviews) {
      if (sib != v.box.superview && sib.acceptsFirstResponder) {
        canvas = sib;
        break;
      }
    }
    [w makeFirstResponder:canvas];
  }
}

static void sync_hover_for_window(int wid);
#endif

extern void mb_post(const char *channel, const char *json, size_t len, const uint8_t *bytes, size_t blen);

static void browser_post_snapshot(int32_t req_id, NSData *data) {
  char buf[96];
  BOOL ok = (data != nil && data.length > 0);
  int n = snprintf(buf, sizeof buf, "{\"browser_snapshot\":{\"id\":%d,\"ok\":%s}}", req_id, ok ? "true" : "false");
  if (n <= 0 || (size_t)n >= sizeof buf) return;
  mb_post("system", buf, (size_t)n, ok ? (const uint8_t *)data.bytes : NULL, ok ? (size_t)data.length : 0);
  mb_host_request_frame();
}

static BOOL parse_snapshot_tell(NSString *text, int32_t *out_req, int32_t *out_max_dim) {
  if (!text.length) return NO;
  NSRange sep = [text rangeOfString:@":"];
  if (sep.location == NSNotFound || sep.location == 0 || sep.location + 1 >= text.length) return NO;
  NSString *lhs = [text substringToIndex:sep.location];
  NSString *rhs = [text substringFromIndex:sep.location + 1];
  if (lhs.length > 10 || rhs.length > 10) return NO;
  int64_t req = 0, dim = 0;
  for (NSUInteger i = 0; i < lhs.length; i++) {
    unichar c = [lhs characterAtIndex:i];
    if (c < '0' || c > '9') return NO;
    req = req * 10 + (c - '0');
  }
  for (NSUInteger i = 0; i < rhs.length; i++) {
    unichar c = [rhs characterAtIndex:i];
    if (c < '0' || c > '9') return NO;
    dim = dim * 10 + (c - '0');
  }
  if (req < 1 || req > INT32_MAX) return NO;
  if (dim < 1) dim = 1;
  if (dim > 1200) dim = 1200;
  if (out_req) *out_req = (int32_t)req;
  if (out_max_dim) *out_max_dim = (int32_t)dim;
  return YES;
}

#if TARGET_OS_IOS
static NSData *encode_snapshot_png(CGImageRef cg, int32_t max_dim) {
  if (!cg) return nil;
  size_t cw = CGImageGetWidth(cg);
  size_t ch = CGImageGetHeight(cg);
  if (cw == 0 || ch == 0) return nil;
  CGImageRef scaled = NULL;
  CGImageRef target = cg;
  if ((int32_t)cw > max_dim || (int32_t)ch > max_dim) {
    size_t longer = cw > ch ? cw : ch;
    double ratio = (double)max_dim / (double)longer;
    size_t dw = (size_t)lround((double)cw * ratio);
    size_t dh = (size_t)lround((double)ch * ratio);
    if (dw < 1) dw = 1;
    if (dh < 1) dh = 1;
    if ((int32_t)dw > max_dim) dw = (size_t)max_dim;
    if ((int32_t)dh > max_dim) dh = (size_t)max_dim;
    CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
    CGContextRef ctx =
        cs ? CGBitmapContextCreate(NULL, dw, dh, 8, 0, cs, kCGImageAlphaPremultipliedLast | kCGBitmapByteOrder32Big)
           : NULL;
    if (cs) CGColorSpaceRelease(cs);
    if (!ctx) return nil;
    CGContextSetInterpolationQuality(ctx, kCGInterpolationHigh);
    CGContextDrawImage(ctx, CGRectMake(0, 0, (CGFloat)dw, (CGFloat)dh), cg);
    scaled = CGBitmapContextCreateImage(ctx);
    CGContextRelease(ctx);
    if (!scaled) return nil;
    target = scaled;
  }
  NSMutableData *png = [NSMutableData new];
  CGImageDestinationRef dst =
      CGImageDestinationCreateWithData((__bridge CFMutableDataRef)png, CFSTR("public.png"), 1, NULL);
  BOOL finalized = NO;
  if (dst) {
    CGImageDestinationAddImage(dst, target, NULL);
    finalized = CGImageDestinationFinalize(dst);
    CFRelease(dst);
  }
  if (scaled) CGImageRelease(scaled);
  return (finalized && png.length > 0) ? png : nil;
}
#endif

static void browser_take_snapshot(MBNative *v, int32_t req_id, int32_t max_dim) {
#if TARGET_OS_IOS
  if (max_dim < 1) max_dim = 1;
  if (max_dim > 1200) max_dim = 1200;
  if (!v || v.closed || v.kind != 5 || !v.web || !v.shown || !v.box.window || v.w <= 0 || v.h <= 0) {
    browser_post_snapshot(req_id, nil);
    return;
  }
  CGRect bounds = v.web.bounds;
  if (bounds.size.width <= 0 || bounds.size.height <= 0) {
    browser_post_snapshot(req_id, nil);
    return;
  }
  CGFloat scale = v.web.window.screen.scale;
  if (scale <= 0) scale = 1.0;
  CGFloat longPt = bounds.size.width >= bounds.size.height ? bounds.size.width : bounds.size.height;
  CGFloat longPx = longPt * scale;
  CGFloat targetWidthPt = bounds.size.width;
  if (longPx > (CGFloat)max_dim) {
    targetWidthPt = bounds.size.width * ((CGFloat)max_dim / longPx);
  }
  if (targetWidthPt * scale < 1.0) targetWidthPt = 1.0 / scale;
  WKSnapshotConfiguration *cfg = [WKSnapshotConfiguration new];
  cfg.rect = bounds;
  cfg.snapshotWidth = @(targetWidthPt);
  __weak MBNative *me = v;
  [v.web takeSnapshotWithConfiguration:cfg
                     completionHandler:^(UIImage *img, NSError *err) {
                       (void)err;
                       MBNative *cur = me;
                       if (!cur || cur.closed) return;
                       CGImageRef cg = img ? img.CGImage : NULL;
                       if (!cg) {
                         browser_post_snapshot(req_id, nil);
                         return;
                       }
                       CGImageRetain(cg);
                       dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
                         NSData *png = nil;
                         @autoreleasepool {
                           png = encode_snapshot_png(cg, max_dim);
                         }
                         CGImageRelease(cg);
                         dispatch_async(dispatch_get_main_queue(), ^{
                           MBNative *still = me;
                           if (!still || still.closed) return;
                           browser_post_snapshot(req_id, png);
                         });
                       });
                     }];
#else
  (void)v;
  (void)max_dim;
  browser_post_snapshot(req_id, nil);
#endif
}
