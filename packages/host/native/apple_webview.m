// iv_webview.h on macOS: a WKWebView in an NSView the embedder gives. The shell over the web views' core (apple_web.h)
// for a program with no canvas of Invar's; apple_views.m is the one over the canvas.
//
// The core tells through `say:` and mb_host_request_frame ("something changed: read it"), and asks through its delegate
// methods. Here the first two are a turn of the main run loop later, when what the embedder was last told is compared
// with what is (tellState); what a page asks is IVWView's own, over the core's.
//
// Every name of the core's that is not static is renamed first, so that one program may hold both shells.
#define MB_WEB_LOG ivw_log
#define MB_WEB_NO_SITE 1
#define MBWebView IVWWebView
#define MBNative IVWNative
#define MBSiteReq IVWSiteReq
#define MBDownloadRefuser IVWDownloadRefuser
#define MBBrowserDownload IVWBrowserDownload
#define MBPageSays IVWPageSays
#define MBPagePress IVWPagePress
#define mb_post ivw_unused_post
#define mb_ns_from_string ivw_unused_ns_from_string
#define mb_host_outside ivw_unused_outside
#define mb_host_outside_frame_in ivw_unused_outside_frame_in
#define mb_host_request_frame ivw_changed
#define mb_host_set_site_name ivw_unused_set_site_name
#define mb_host_browser_caps ivw_core_caps
#define mb_host_browser_drop_partition ivw_unused_drop_partition
#define mb_host_browser_prewarm ivw_unused_browser_prewarm
#define mb_host_browser_set_cookies ivw_unused_set_cookies
#define mb_host_browser_get_cookies ivw_unused_get_cookies
#define mb_host_browser_cookies_for_url_supported ivw_unused_cookies_for_url_supported
#define mb_host_browser_get_cookies_for_url ivw_unused_get_cookies_for_url
#define mb_host_browser_delete_cookies ivw_unused_delete_cookies
#define mb_host_browser_set_cookies_async ivw_unused_set_cookies_async

#import "apple_web_base.h"
#import "iv_webview.h"
#import <pthread.h>

// What the core takes as the shell's.
@interface MBNative : MBWebView
- (void)stood;
- (void)tell:(int)state;
- (void)restoreFromFullscreen;
@end
static NSMutableDictionary<NSNumber *, MBNative *> *views;  // (the core's word for the canvas's views: none here)
static void sync_bg_view(MBNative *v);
static BOOL win_visible(int wid) { return wid >= 0; }
static int32_t popup_vid(void) { return 0; }
static int32_t popup_ask(int32_t opener, int32_t child, NSDictionary *q) { return (void)opener, (void)child, (void)q, 0; }
static void popup_made(MBNative *v, int32_t vid) { (void)v, (void)vid; }

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wunused-function"  // (what only the shell over the canvas calls)
#include "apple_web.h"
#pragma clang diagnostic pop

// (the core's words to the canvas and to its app: nobody here)
void mb_post(const char *channel, const char *json, size_t len, const uint8_t *bytes, size_t blen) {
  (void)channel, (void)json, (void)len, (void)bytes, (void)blen;
}
NSString *mb_ns_from_string(moonbit_string_t s) { return (void)s, @""; }
void mb_host_outside(int32_t kind, int32_t id, int32_t state) { (void)kind, (void)id, (void)state; }
void mb_host_outside_frame_in(int32_t wid) { (void)wid; }

@implementation MBNative
- (void)stood {}
- (void)tell:(int)state { (void)state; }
- (void)restoreFromFullscreen {}
@end

// ---- the module ----

static BOOL ivw_on;           // between iv_web_init and iv_web_shutdown
static iv_web_config ivw_cfg;
static int ivw_calling;       // how many of the embedder's callbacks are under way
static uint64_t ivw_last_id;  // views', stores', requests' and asks': one count, never used again
@class IVWView, IVWStore, IVWRequest;
static NSMutableDictionary<NSNumber *, IVWView *> *ivw_views;
static NSMutableDictionary<NSNumber *, IVWStore *> *ivw_stores;      // by handle: two may be of one store
static NSMapTable<NSString *, IVWStore *> *ivw_stores_named;         // held by their handles, views and requests alone
static NSMutableDictionary<NSNumber *, IVWRequest *> *ivw_requests;  // not answered yet
static NSMutableArray<dispatch_block_t> *ivw_turns;                  // what later turns of the run loop are to do

static void ivw_log(NSString *line) {
  if (!ivw_cfg.log) return;
  NSData *d = [line dataUsingEncoding:NSUTF8StringEncoding];
  ivw_cfg.log(ivw_cfg.context, (iv_web_text){d.bytes, d.length});
}

// `todo` in a later turn of the main run loop, in the order asked: a run-loop block, not the main queue's, which stands
// still while one of its own runs a nested loop. The common modes: a menu's, a drag's and a modal panel's too.
static void ivw_later(dispatch_block_t todo) {
  if (!ivw_on) return;
  [ivw_turns addObject:[todo copy]];
  CFRunLoopPerformBlock(CFRunLoopGetMain(), kCFRunLoopCommonModes, ^{
    if (!ivw_turns.count) return;  // (iv_web_shutdown came first)
    dispatch_block_t now = ivw_turns[0];
    [ivw_turns removeObjectAtIndex:0];
    @autoreleasepool {
      now();
    }
  });
  CFRunLoopWakeUp(CFRunLoopGetMain());
}

#define IVW_ENTER()                                     \
  if (!pthread_main_np()) return IV_WEB_WRONG_THREAD;   \
  if (!ivw_on) return IV_WEB_GONE
// The embedder's `call`, counted.
#define IVW_CALL(call) \
  do {                 \
    ivw_calling++;     \
    call;              \
    ivw_calling--;     \
  } while (0)

// What the first version's struct ends with: one shorter is refused, one longer read as far as it is known here.
#define IVW_FIRST(type, last) (offsetof(type, last) + sizeof(((type *)0)->last))
static BOOL ivw_read(void *to, size_t known, const void *from, size_t first) {
  memset(to, 0, known);
  uint32_t n = from ? *(const uint32_t *)from : 0;
  if (n < first) return NO;
  memcpy(to, from, n < known ? n : known);
  return YES;
}

// `t`, nil where it is no UTF-8.
static NSString *ivw_string(iv_web_text t) {
  if (!t.length) return @"";
  return t.utf8 ? [[NSString alloc] initWithBytes:t.utf8 length:t.length encoding:NSUTF8StringEncoding] : nil;
}

// `s` lent, as long as `held` lives.
static iv_web_text ivw_text(NSString *s, NSMutableArray *held) {
  if (!s.length) return (iv_web_text){NULL, 0};
  NSData *d = [s dataUsingEncoding:NSUTF8StringEncoding allowLossyConversion:YES];
  [held addObject:d];
  return (iv_web_text){d.bytes, d.length};
}

static uint32_t ivw_ask_kinds(void) {
  uint32_t k = IV_WEB_ASK_ALERT | IV_WEB_ASK_CONFIRM | IV_WEB_ASK_PROMPT;
  if (@available(macOS 11.3, *)) k |= IV_WEB_ASK_DOWNLOAD;
  if (@available(macOS 12.0, *)) k |= IV_WEB_ASK_PERMISSION;
  return k;
}

// ---- stores and requests ----

@interface IVWStore : NSObject
@property(nonatomic, copy) NSString *key;
@property(nonatomic, copy) NSString *name;
@property(nonatomic) BOOL persistent;
@property(nonatomic, strong) WKWebsiteDataStore *data;
- (WKWebsiteDataStore *)used;
@end
@implementation IVWStore
// Its data, made as it is first used: WebKit starts a process with it.
- (WKWebsiteDataStore *)used {
  if (!self.data) {
    if (!self.persistent) self.data = [WKWebsiteDataStore nonPersistentDataStore];
    else if (@available(macOS 14.0, *)) self.data = [WKWebsiteDataStore dataStoreForIdentifier:browser_store_id(self.name)];
  }
  return self.data;
}
@end

@interface IVWRequest : NSObject
@property(nonatomic) uint64_t rid;
@property(nonatomic, strong) IVWStore *store;
@end
@implementation IVWRequest
// Whether it is still to be answered; if so, it is now.
- (BOOL)take {
  if (ivw_requests[@(self.rid)] != self) return NO;
  [ivw_requests removeObjectForKey:@(self.rid)];
  self.store = nil;
  return YES;
}
@end

static IVWRequest *ivw_request(IVWStore *store, iv_web_request *out) {
  IVWRequest *r = [IVWRequest new];
  r.rid = ++ivw_last_id;
  r.store = store;
  ivw_requests[@(r.rid)] = r;
  if (out) *out = r.rid;
  return r;
}

static void ivw_done(IVWRequest *r, iv_web_result result, iv_web_done_fn done, void *context) {
  ivw_later(^{
    if (![r take] || !done) return;
    IVW_CALL(done(context, r.rid, result));
  });
}

// `c` as WebKit takes it, nil where it cannot be one (`why`).
static NSHTTPCookie *ivw_cookie(const iv_web_cookie *from, NSString **why) {
  iv_web_cookie c;
  if (!ivw_read(&c, sizeof c, from, IVW_FIRST(iv_web_cookie, path))) return *why = @"its struct_size", nil;
  NSString *name = ivw_string(c.name), *value = ivw_string(c.value), *domain = ivw_string(c.domain);
  NSString *path = ivw_string(c.path), *part = ivw_string(c.partition_site);
  if (!name || !value || !domain || !path || !part) return *why = @"not UTF-8", nil;
  if (cookie_str_has_ctl(part)) return *why = @"partition_site control char", nil;
  if (!part.length && c.partition_cross_site_ancestor) return *why = @"cross without partition_site", nil;
  NSArray *site = @[ @"unspecified", @"none", @"lax", @"strict" ];
  if (c.same_site < 0 || c.same_site > 3) return *why = @"same_site", nil;
  if (c.host_only && [domain hasPrefix:@"."]) domain = [domain substringFromIndex:1];
  NSMutableDictionary *d = [@{
    @"name" : name, @"value" : value, @"domain" : domain, @"path" : path, @"hostOnly" : c.host_only ? @YES : @NO,
    @"secure" : c.secure ? @YES : @NO, @"httpOnly" : c.http_only ? @YES : @NO, @"expires" : @(c.expires_unix),
    @"sameSite" : site[(NSUInteger)c.same_site]
  } mutableCopy];
  if (part.length) {
    d[@"partitionKey"] = @{@"site" : part, @"cross" : c.partition_cross_site_ancestor ? @YES : @NO};
  }
  return apple_cookie_from_dict(d, why);
}

// `count` cookie keys, each a step of the first's struct_size from the last; nil where one cannot be.
static NSArray<NSString *> *ivw_cookie_keys(const iv_web_cookie_key *keys, size_t count) {
  if (count && !keys) return nil;
  uint32_t step = count ? keys->struct_size : 0;
  if (count && step < IVW_FIRST(iv_web_cookie_key, path)) return nil;
  NSMutableArray<NSString *> *out = [NSMutableArray new];
  for (size_t i = 0; i < count; i++) {
    iv_web_cookie_key k;
    const iv_web_cookie_key *from = (const iv_web_cookie_key *)((const char *)keys + i * step);
    if (from->struct_size != step || !ivw_read(&k, sizeof k, from, IVW_FIRST(iv_web_cookie_key, path))) return nil;
    NSString *name = ivw_string(k.name), *domain = ivw_string(k.domain), *path = ivw_string(k.path);
    NSString *part = ivw_string(k.partition_site);
    if (!name || !domain || !path || !part || !name.length || !domain.length) return nil;
    if (cookie_str_has_ctl(name) || cookie_str_has_ctl(domain) || cookie_str_has_ctl(path) || cookie_str_has_ctl(part))
      return nil;
    if (!part.length && k.partition_cross_site_ancestor) return nil;
    [out addObject:apple_cookie_slot_key(domain, path, name, part.length ? part : nil)];
  }
  return out;
}

// `count` cookies, each a step of the first's struct_size from the last; nil where one cannot be (said in the log).
static NSArray<NSHTTPCookie *> *ivw_cookies(const iv_web_cookie *cookies, size_t count) {
  if (count && !cookies) return nil;
  uint32_t step = count ? cookies->struct_size : 0;
  if (count && step < IVW_FIRST(iv_web_cookie, path)) return nil;
  NSMutableArray *out = [NSMutableArray new];
  for (size_t i = 0; i < count; i++) {
    NSString *why = nil;
    const iv_web_cookie *from = (const iv_web_cookie *)((const char *)cookies + i * step);
    if (from->struct_size != step) {
      vlog(@"cookie %lu of %lu refused: struct_size mismatch", (unsigned long)i + 1, (unsigned long)count);
      return nil;
    }
    NSHTTPCookie *c = ivw_cookie(from, &why);
    if (!c) {
      vlog(@"cookie %lu of %lu refused: %@", (unsigned long)i + 1, (unsigned long)count, why);
      return nil;
    }
    [out addObject:c];
  }
  return out;
}

// ---- a view ----

// Its box, clipping it, in the embedder's parent; its backing, under its web view.
@interface IVWBox : NSView
@property(nonatomic, weak) IVWView *view;
@end
@interface IVWWeb : WKWebView
@property(nonatomic, weak) IVWView *view;
@end

@interface IVWAsk : NSObject
@property(nonatomic) uint64_t aid;
@property(nonatomic) uint32_t kind, permissions;
@property(nonatomic) BOOL told, mainFrame;
@property(nonatomic, copy) NSString *origin, *text, *initial, *url, *name, *mime;
@property(nonatomic) int64_t size;
@property(nonatomic, copy) void (^finish)(const iv_web_answer_values *answer);  // NULL: what an ask nobody takes gets
@end
@implementation IVWAsk
@end

@interface IVWView : MBNative {
 @public
  iv_web_callbacks _cb;
  iv_web_place _place;
}
@property(nonatomic) iv_web_view handle;
@property(nonatomic) BOOL destroyed;   // no callback any more
@property(nonatomic) int32_t ended;    // IV_WEB_ERROR_* the view itself ended by, its web view gone
@property(nonatomic) uint32_t kinds, ui;
@property(nonatomic) BOOL drops;
@property(nonatomic, strong) IVWStore *store;
@property(nonatomic, weak) NSView *parent;
@property(nonatomic) BOOL openTold, stopped;
@property(nonatomic, strong) WKNavigation *going;  // the last load the embedder asked for
@property(nonatomic, strong) NSMutableArray<dispatch_block_t> *held;  // what waits for its first cookies; nil: nothing
@property(nonatomic, strong) NSMutableDictionary<NSNumber *, IVWAsk *> *open;  // asks not answered
@property(nonatomic, strong) NSOpenPanel *panel;
// what the embedder was last told
@property(nonatomic, copy) NSString *toldURL, *toldTitle, *toldIcon, *toldErrorText;
@property(nonatomic) iv_web_state told;
- (BOOL)asksKey:(NSEvent *)e phase:(int32_t)phase;
- (void)tellState;
@end

static BOOL ivw_change_coming;
void mb_host_request_frame(void) {
  if (ivw_change_coming || !ivw_on) return;
  ivw_change_coming = YES;
  ivw_later(^{
    ivw_change_coming = NO;
    for (IVWView *v in ivw_views.allValues) [v tellState];
  });
}

@implementation IVWBox
- (BOOL)isFlipped { return YES; }
- (void)viewDidMoveToWindow {
  [super viewDidMoveToWindow];
  [self.view syncFocusWindow];
}
@end

// Keys. WebKit gives its page a key at once and sends the event through the program again (the same NSEvent) if the page
// left it: so an event seen first is BEFORE_PAGE, one seen again AFTER_PAGE.
@interface IVWKey : NSObject
@property(nonatomic, strong) NSEvent *event;
@property(nonatomic) BOOL given, after;  // the page has it; it came back
@end
@implementation IVWKey
@end

@implementation IVWWeb {
  NSMutableArray<IVWKey *> *_keys;
  BOOL _composing;
}

- (BOOL)hasFocus {
  NSResponder *r = self.window.firstResponder;
  return [r isKindOfClass:NSView.class] && [(NSView *)r isDescendantOf:self];
}

- (IVWKey *)keyOf:(NSEvent *)e {
  for (IVWKey *k in _keys)
    if (k.event == e) return k;
  if (!_keys) _keys = [NSMutableArray new];
  // (a page never answers for one it took: only the last few are kept)
  if (_keys.count >= 32) [_keys removeObjectAtIndex:0];
  IVWKey *k = [IVWKey new];
  k.event = e;
  [_keys addObject:k];
  return k;
}

static BOOL is_shortcut(NSEvent *e) {
  if (e.modifierFlags & (NSEventModifierFlagCommand | NSEventModifierFlagControl)) return YES;
  if (e.keyCode == 53) return YES;  // Escape
  NSString *s = e.charactersIgnoringModifiers;
  unichar c = s.length ? [s characterAtIndex:0] : 0;
  return c >= 0xF700 && c <= 0xF8FF;  // (AppKit's function, arrow and page keys)
}

// The embedder's `key`, before the page.
- (BOOL)takenBefore:(NSEvent *)e {
  if (!is_shortcut(e)) return NO;
  if (_composing && !(e.modifierFlags & NSEventModifierFlagCommand)) return NO;
  return [self.view asksKey:e phase:IV_WEB_KEY_BEFORE_PAGE];
}

// Cut, copy, paste, undo and select all, where the program has no menu to do it.
- (BOOL)edits:(NSEvent *)e {
  NSEventModifierFlags m = e.modifierFlags & (NSEventModifierFlagCommand | NSEventModifierFlagControl |
                                              NSEventModifierFlagOption | NSEventModifierFlagShift);
  BOOL shift = m == (NSEventModifierFlagCommand | NSEventModifierFlagShift);
  if (m != NSEventModifierFlagCommand && !shift) return NO;
  NSString *c = e.charactersIgnoringModifiers.lowercaseString;
  if (!c.length || !(shift ? [c isEqual:@"z"] : [@"xcvaz" containsString:c])) return NO;
  if ([NSApp.mainMenu performKeyEquivalent:e]) return YES;
  if ([c isEqual:@"z"]) {
    NSUndoManager *u = self.undoManager;
    if (shift ? !u.canRedo : !u.canUndo) return NO;
    shift ? [u redo] : [u undo];
    return YES;
  }
  SEL s = [c isEqual:@"x"] ? @selector(cut:) : [c isEqual:@"c"] ? @selector(copy:)
          : [c isEqual:@"v"] ? @selector(paste:) : @selector(selectAll:);
  return [NSApp sendAction:s to:self from:nil];
}

- (BOOL)performKeyEquivalent:(NSEvent *)e {
  if (e.type != NSEventTypeKeyDown || !self.view || ![self hasFocus]) return [super performKeyEquivalent:e];
  IVWWeb *keep = self;
  (void)keep;
  BOOL seen = NO;
  for (IVWKey *k in _keys) seen = seen || k.event == e;
  IVWKey *k = [self keyOf:e];
  if (!seen && [self takenBefore:e]) return YES;
  if (!self.view) return YES;
  if (!k.given) {
    BOOL took = [super performKeyEquivalent:e];
    k.given = took;  // (not taken: it comes by keyDown: next)
    return took;
  }
  if (!k.after) {
    k.after = YES;
    if ([self.view asksKey:e phase:IV_WEB_KEY_AFTER_PAGE]) return YES;
    if (!self.view) return YES;
    if ([self edits:e]) return YES;
  }
  return [super performKeyEquivalent:e];
}

- (void)keyDown:(NSEvent *)e {
  IVWWeb *keep = self;
  (void)keep;
  BOOL seen = NO;
  for (IVWKey *k in _keys) seen = seen || k.event == e;
  IVWKey *k = [self keyOf:e];
  if (!seen && [self takenBefore:e]) return;
  if (!self.view) return;
  if (k.given && !k.after) {
    k.after = YES;
    if ([self.view asksKey:e phase:IV_WEB_KEY_AFTER_PAGE]) return;
    if (!self.view) return;
  }
  k.given = YES;
  [super keyDown:e];
}

- (void)keyUp:(NSEvent *)e {
  IVWWeb *keep = self;
  (void)keep;
  if (![self takenBefore:e] && self.view) [super keyUp:e];
}

// (an input method composing: its keys are its own)
- (void)setMarkedText:(id)s selectedRange:(NSRange)sel replacementRange:(NSRange)rep {
  _composing = [s length] > 0;
  struct objc_super up = {self, WKWebView.class};
  ((void (*)(struct objc_super *, SEL, id, NSRange, NSRange))objc_msgSendSuper)(&up, _cmd, s, sel, rep);
}
- (void)unmarkText {
  _composing = NO;
  struct objc_super up = {self, WKWebView.class};
  ((void (*)(struct objc_super *, SEL))objc_msgSendSuper)(&up, _cmd);
}
- (void)insertText:(id)s replacementRange:(NSRange)rep {
  _composing = NO;
  struct objc_super up = {self, WKWebView.class};
  ((void (*)(struct objc_super *, SEL, id, NSRange))objc_msgSendSuper)(&up, _cmd, s, rep);
}

- (void)registerForDraggedTypes:(NSArray<NSPasteboardType> *)types {
  if (!self.view || self.view.drops) [super registerForDraggedTypes:types];
}
@end

static void sync_bg_view(MBNative *v) {
  uint32_t c = v.bgRgba;
  [CATransaction begin];
  [CATransaction setDisableActions:YES];
  CGColorRef color = CGColorCreateSRGB((c >> 24) / 255.0, (c >> 16 & 255) / 255.0, (c >> 8 & 255) / 255.0, (c & 255) / 255.0);
  v.bg.layer.backgroundColor = color;
  CGColorRelease(color);
  [CATransaction commit];
}

// `l` cut to corners of `r` (top-left, then round), its y down; plain where they are none.
static void ivw_round(CALayer *l, double w, double h, const double *r) {
  double most = fmin(w, h) / 2, k[4];
  for (int i = 0; i < 4; i++) k[i] = fmin(r[i], most);
  BOOL same = k[0] == k[1] && k[1] == k[2] && k[2] == k[3];
  l.cornerRadius = same ? k[0] : 0;
  l.masksToBounds = same && k[0] > 0;
  if (same) {
    l.mask = nil;
    return;
  }
  BOOL down = l.contentsAreFlipped;
  double a = down ? k[0] : k[3], b = down ? k[1] : k[2], c = down ? k[2] : k[1], d = down ? k[3] : k[0];
  CGMutablePathRef p = CGPathCreateMutable();
  CGPathMoveToPoint(p, NULL, a, 0);
  CGPathAddArcToPoint(p, NULL, w, 0, w, h, b);
  CGPathAddArcToPoint(p, NULL, w, h, 0, h, c);
  CGPathAddArcToPoint(p, NULL, 0, h, 0, 0, d);
  CGPathAddArcToPoint(p, NULL, 0, 0, w, 0, a);
  CGPathCloseSubpath(p);
  CAShapeLayer *m = [l.mask isKindOfClass:CAShapeLayer.class] ? (CAShapeLayer *)l.mask : [CAShapeLayer layer];
  m.frame = CGRectMake(0, 0, w, h);
  m.path = p;
  CGPathRelease(p);
  l.mask = m;
}

static BOOL ivw_read_place(iv_web_place *to, const iv_web_place *from) {
  if (!ivw_read(to, sizeof *to, from, IVW_FIRST(iv_web_place, clip_height))) return NO;
  const double n[] = {to->x, to->y, to->width, to->height, to->radii[0], to->radii[1], to->radii[2], to->radii[3],
                      to->clip_x, to->clip_y, to->clip_width, to->clip_height};
  for (int i = 0; i < 12; i++)
    if (!isfinite(n[i]) || (n[i] < 0 && i != 0 && i != 1 && i != 8 && i != 9)) return NO;
  return !to->scale_known || (isfinite(to->scale) && to->scale > 0);
}

static NSString *ivw_origin(WKFrameInfo *f) {
  WKSecurityOrigin *o = f.securityOrigin;
  NSString *scheme = o.protocol.lowercaseString, *host = o.host.lowercaseString;
  if (!scheme.length || (!host.length && ![scheme isEqual:@"file"])) return @"null";
  if ([host containsString:@":"] && ![host hasPrefix:@"["]) host = [NSString stringWithFormat:@"[%@]", host];
  return o.port ? [NSString stringWithFormat:@"%@://%@:%ld", scheme, host, (long)o.port]
                : [NSString stringWithFormat:@"%@://%@", scheme, host ?: @""];
}

// Whether `a` stays in the document `at`: to another place in it, no request made.
static BOOL ivw_same_document(WKNavigationAction *a, NSString *at) {
  NSURL *u = a.request.URL;
  if (!u.fragment || !at.length || a.navigationType == WKNavigationTypeReload ||
      a.navigationType == WKNavigationTypeBackForward ||
      ![(a.request.HTTPMethod.uppercaseString ?: @"GET") isEqual:@"GET"])
    return NO;
  NSString *(^bare)(NSString *) = ^(NSString *s) {
    NSRange r = [s rangeOfString:@"#"];
    return r.location == NSNotFound ? s : [s substringToIndex:r.location];
  };
  return [bare(u.absoluteString) isEqual:bare(at)];
}

static BOOL ivw_says(id o, NSString *name) {
  SEL s = NSSelectorFromString(name);
  return [o respondsToSelector:s] && ((BOOL(*)(id, SEL))objc_msgSend)(o, s);
}

// How a view is to be, an embedder's (iv_web_options) or a popup's (iv_web_popup).
typedef struct {
  __unsafe_unretained NSView *parent;
  iv_web_place place;
  iv_web_callbacks callbacks;
  uint32_t asks, ui, background;
  BOOL visible, muted, background_playback, drops;
} IVWSetup;

// `IV_WEB_OK` where `s`'s callbacks, asks and parent can be.
static iv_web_result ivw_setup_ok(IVWSetup *s, void *parent, const iv_web_place *place, const iv_web_callbacks *cb) {
  if (cb && (!ivw_read(&s->callbacks, sizeof s->callbacks, cb, IVW_FIRST(iv_web_callbacks, close_asked)) ||
             s->callbacks.abi_version != IV_WEB_ABI_V1)) {
    memset(&s->callbacks, 0, sizeof s->callbacks);
    return IV_WEB_INVALID;
  }
  if (!parent || ![(__bridge id)parent isKindOfClass:NSView.class] || !ivw_read_place(&s->place, place))
    return IV_WEB_INVALID;
  s->parent = (__bridge NSView *)parent;
  if (s->asks & ~ivw_ask_kinds()) return IV_WEB_UNSUPPORTED;
  return s->asks && !s->callbacks.ask ? IV_WEB_INVALID : IV_WEB_OK;
}

@implementation IVWView

- (void)observeValueForKeyPath:(NSString *)path ofObject:(id)o change:(NSDictionary *)change context:(void *)ctx {
  if (![self webObserved:path context:ctx]) [super observeValueForKeyPath:path ofObject:o change:change context:ctx];
}

// `call` a turn later, unless the view was destroyed by then.
- (void)later:(void (^)(void))call {
  ivw_later(^{
    if (self.destroyed) return;
    IVW_CALL(call());
  });
}

- (void)opens:(int32_t)error why:(NSString *)why {
  if (self.openTold) return;
  self.openTold = YES;
  if (error) vlog(@"view %llu: not opened: %@", self.handle, why);
  if (!_cb.opened) return;
  [self later:^{
    NS_VALID_UNTIL_END_OF_SCOPE NSMutableArray *held = [NSMutableArray new];
    self->_cb.opened(self->_cb.context, self.handle, error, ivw_text(why, held));
  }];
}

// ---- made, placed, let go of ----

- (void)take:(IVWSetup)s config:(WKWebViewConfiguration *)c store:(IVWStore *)store {
  self.kind = 5;
  self.store = store;
  self.parent = s.parent;
  self.kinds = s.asks;
  self.ui = s.ui;
  self.drops = s.drops;
  _place = s.place;
  _cb = s.callbacks;
  self.open = [NSMutableDictionary new];
  IVWBox *box = [[IVWBox alloc] initWithFrame:NSZeroRect];
  box.wantsLayer = YES;
  box.layer.masksToBounds = YES;
  if (@available(macOS 14.0, *)) box.clipsToBounds = YES;
  box.view = self;
  self.box = box;
  IVWBox *bg = [[IVWBox alloc] initWithFrame:NSZeroRect];
  bg.wantsLayer = YES;
  self.bg = bg;
  [box addSubview:bg];
  box.hidden = !s.visible;
  self.shown = s.visible;
  self.placed = YES;
  self.wid = 0;
  self.bgRgba = s.background;
  if (c) {
    if (@available(macOS 12.3, *)) c.preferences.elementFullscreenEnabled = YES;
    if (s.ui & IV_WEB_UI_DEVELOPER_TOOLS) {
      SEL dev = NSSelectorFromString(@"_setDeveloperExtrasEnabled:");
      if ([c.preferences respondsToSelector:dev]) ((void (*)(id, SEL, BOOL))objc_msgSend)(c.preferences, dev, YES);
    }
    IVWWeb *web = [[IVWWeb alloc] initWithFrame:NSZeroRect configuration:c];
    MBBrowserOpts o;
    memset(&o, 0, sizeof o);
    o.downloadAsk = (s.asks & IV_WEB_ASK_DOWNLOAD) != 0;
    o.backgroundPlayback = s.background_playback;
    o.muted = s.muted;
    o.hasBg = YES;
    o.bg = s.background;
    web.view = self;
    wire_browser(self, web, o, NO, store.name, @[], store.persistent);
    web.allowsBackForwardNavigationGestures = (s.ui & IV_WEB_UI_SWIPE) != 0;
    web.allowsLinkPreview = (s.ui & IV_WEB_UI_CONTEXT_MENU) != 0;
    if (@available(macOS 13.3, *)) web.inspectable = (s.ui & IV_WEB_UI_DEVELOPER_TOOLS) != 0;
    if (!s.drops) [web unregisterDraggedTypes];
    [box addSubview:web];
  } else {
    sync_bg_view(self);
  }
  [s.parent addSubview:box];
  [self putAt];
  sync_page_media(self);
  [self syncFocusWindow];
}

// Where _place says, in its parent.
- (void)putAt {
  NSView *p = self.parent;
  // (WebKit has the web view in a window of its own meanwhile, and a stand-in where it was)
  if (!p || self.browserFullscreen) return;
  const iv_web_place *a = &_place;
  double x0 = a->x, y0 = a->y, x1 = a->x + a->width, y1 = a->y + a->height;
  if (a->clip_x || a->clip_y || a->clip_width || a->clip_height) {
    x0 = fmax(x0, a->clip_x), y0 = fmax(y0, a->clip_y);
    x1 = fmax(x0, fmin(x1, a->clip_x + a->clip_width)), y1 = fmax(y0, fmin(y1, a->clip_y + a->clip_height));
  }
  NSRect in = p.bounds;
  NSRect box = NSMakeRect(in.origin.x + x0, p.isFlipped ? in.origin.y + y0 : NSMaxY(in) - y1, x1 - x0, y1 - y0);
  NSRect web = NSMakeRect(a->x - x0, a->y - y0, a->width, a->height);
  [CATransaction begin];
  [CATransaction setDisableActions:YES];
  // (from the top-left corner, however tall the parent grows)
  self.box.autoresizingMask = p.isFlipped ? NSViewNotSizable : NSViewMinYMargin;
  self.box.frame = box;
  self.bg.frame = web;
  self.web.frame = web;
  ivw_round(self.bg.layer, a->width, a->height, a->radii);
  if (self.web) ivw_round(self.web.layer, a->width, a->height, a->radii);
  [CATransaction commit];
  self.w = a->width;
  self.h = a->height;
}
- (void)restoreFromFullscreen { [self putAt]; }

- (void)leaveFocus {
  NSWindow *w = self.box.window;
  NSResponder *r = w.firstResponder;
  if ([r isKindOfClass:NSView.class] && [(NSView *)r isDescendantOf:self.box]) [w makeFirstResponder:nil];
}

- (void)show:(BOOL)on {
  if (self.closed || self.shown == on) return;
  if (!on) {
    self.pendingFocus = NO;
    [self leaveFocus];
  }
  self.shown = on;
  self.box.hidden = !on;
  sync_page_media(self);
  [self syncFocusWindow];
}

// Its web view silenced, stopped and let go of; what it asked answered as nobody would have.
- (void)closeWeb {
  if (self.closed) return;
  self.closed = YES;
  self.held = nil;
  self.pendingFocus = NO;
  [self leaveFocus];
  [self unwatchFocusWindow];
  if (@available(macOS 11.3, *))
    for (MBBrowserDownload *x in self.downloads.allValues) [x cancel];
  [self dropAsks:~0u];
  [self.panel cancel:nil];
  WKWebView *web = self.web;
  if (@available(macOS 12.0, *)) {
    if (self.browserFullscreen) [web closeAllMediaPresentationsWithCompletionHandler:nil];
  }
  if (web) close_web(self);
  ((IVWWeb *)web).view = nil;
  [web removeFromSuperview];
  self.web = nil;
  self.content = nil;
  self.store = nil;
}

- (void)destroy {
  self.destroyed = YES;
  [ivw_views removeObjectForKey:@(self.handle)];
  [self closeWeb];
  ((IVWBox *)self.box).view = nil;
  [self.box removeFromSuperview];
}

// ---- where it goes ----

// `todo` a turn later, and not before its first cookies are in its store.
- (void)run:(dispatch_block_t)todo {
  dispatch_block_t open = ^{
    if (!self.closed) todo();
  };
  if (self.held) [self.held addObject:open];
  else ivw_later(open);
}

- (void)goTo:(NSString *)address {
  NSURL *u = [NSURL URLWithString:address];
  if (!u.scheme.length) {
    [self setBrowserError:@"not an address" kind:1 url:address];
    [self opens:IV_WEB_ERROR_LOAD why:@"not an address"];
    mb_host_request_frame();
    return;
  }
  [self asksLoad];
  if (u.isFileURL) self.going = [self.web loadFileURL:u allowingReadAccessToURL:u.URLByDeletingLastPathComponent];
  else self.going = [self.web loadRequest:[NSURLRequest requestWithURL:u]];
}

- (iv_web_navigation)navigation:(WKNavigationAction *)a held:(NSMutableArray *)held {
  iv_web_navigation n = {sizeof n};
  n.user_gesture = wk_by_person_sel() && action_by_person(a);
  n.redirect = ivw_says(a, @"_isRedirect");
  n.url = ivw_text(a.request.URL.absoluteString, held);
  return n;
}

- (void)webView:(WKWebView *)wv
    decidePolicyForNavigationAction:(WKNavigationAction *)a
                    decisionHandler:(void (^)(WKNavigationActionPolicy))decide {
  BOOL main = a.targetFrame.isMainFrame;
  if (main || !a.targetFrame) decide = [self heedsLoad:a answer:decide];
  if (@available(macOS 11.3, *)) {
    if (a.shouldPerformDownload) {
      BOOL asks = self.downloads && mb_dl_scheme(a.request.URL.absoluteString.UTF8String);
      if (!asks) vlog(@"view %llu: a download cancelled", self.handle);
      if (main) [self opens:IV_WEB_ERROR_LOAD why:@"its first address was a download"];
      decide(asks ? WKNavigationActionPolicyDownload : WKNavigationActionPolicyCancel);
      return;
    }
  }
  if (main && _cb.navigate && !self.closed && !ivw_same_document(a, self.committedURL)) {
    IVWView *keep = self;
    (void)keep;
    NS_VALID_UNTIL_END_OF_SCOPE NSMutableArray *held = [NSMutableArray new];
    iv_web_navigation n = [self navigation:a held:held];
    int32_t taken = 0;
    IVW_CALL(taken = _cb.navigate(_cb.context, self.handle, &n));
    if (taken || self.closed) {
      if (!self.closed) [self opens:IV_WEB_ERROR_LOAD why:@"its first page was cancelled by `navigate`"];
      decide(WKNavigationActionPolicyCancel);
      return;
    }
  }
  decide(WKNavigationActionPolicyAllow);
}

- (void)webView:(WKWebView *)wv
    decidePolicyForNavigationResponse:(WKNavigationResponse *)r
                      decisionHandler:(void (^)(WKNavigationResponsePolicy))decide {
  [super webView:wv
      decidePolicyForNavigationResponse:r
                        decisionHandler:^(WKNavigationResponsePolicy p) {
                          if (p != WKNavigationResponsePolicyAllow && r.isForMainFrame)
                            [self opens:IV_WEB_ERROR_LOAD why:@"its first address has no page to show"];
                          decide(p);
                        }];
}

- (void)webView:(WKWebView *)wv didCommitNavigation:(WKNavigation *)n {
  [super webView:wv didCommitNavigation:n];
  [self opens:IV_WEB_ERROR_NONE why:nil];
}

- (void)pageFailed:(NSError *)e {
  [super pageFailed:e];
  if (self.pageErrorKind == 1) [self opens:IV_WEB_ERROR_LOAD why:[NSString stringWithFormat:@"%@ %ld", e.domain, (long)e.code]];
}

// (one another load of the embedder's came over is not its first page failed: that one's end is)
- (void)webView:(WKWebView *)wv didFailProvisionalNavigation:(WKNavigation *)n withError:(NSError *)e {
  [super webView:wv didFailProvisionalNavigation:n withError:e];
  if (self.openTold) return;
  if (n == self.going) [self opens:IV_WEB_ERROR_LOAD why:@"stopped"];
  else if (!self.going) {
    // (a popup's, its opener's to load: whether another came over it is known once this turn is over)
    self.stopped = YES;
    mb_host_request_frame();
  }
}

- (void)asksLoad {
  [super asksLoad];
  self.stopped = NO;
}

- (void)webViewWebContentProcessDidTerminate:(WKWebView *)wv {
  [super webViewWebContentProcessDidTerminate:wv];
  [self opens:IV_WEB_ERROR_RENDERER_GONE why:@"its page's process ended"];
}

- (void)webView:(WKWebView *)wv
    didReceiveAuthenticationChallenge:(NSURLAuthenticationChallenge *)c
                    completionHandler:(void (^)(NSURLSessionAuthChallengeDisposition, NSURLCredential *))done {
  NSString *m = c.protectionSpace.authenticationMethod;
  if ([m isEqual:NSURLAuthenticationMethodServerTrust] || [m isEqual:NSURLAuthenticationMethodClientCertificate]) {
    done(NSURLSessionAuthChallengePerformDefaultHandling, nil);
    return;
  }
  vlog(@"view %llu: a login asked for by a server refused", self.handle);
  done(NSURLSessionAuthChallengeRejectProtectionSpace, nil);
}

// ---- windows its page asks for ----

- (WKWebView *)webView:(WKWebView *)wv
    createWebViewWithConfiguration:(WKWebViewConfiguration *)c
               forNavigationAction:(WKNavigationAction *)a
                    windowFeatures:(WKWindowFeatures *)f {
  if (self.closed) return nil;
  if (!_cb.popup) {
    if (!_cb.new_window) {
      vlog(@"view %llu: a new window not opened", self.handle);
      return nil;
    }
    NSMutableArray *held = [NSMutableArray new];
    iv_web_navigation n = [self navigation:a held:held];
    [self later:^{
      (void)held;
      self->_cb.new_window(self->_cb.context, self.handle, &n);
    }];
    return nil;
  }
  IVWView *child = [IVWView new];
  child.handle = ++ivw_last_id;
  NS_VALID_UNTIL_END_OF_SCOPE NSMutableArray *held = [NSMutableArray new];
  iv_web_popup_request q = {sizeof q};
  q.view = child.handle;
  q.user_gesture = wk_by_person_sel() && action_by_person(a);
  q.url = ivw_text(a.request.URL.absoluteString, held);
  if (f.x && f.y) q.known |= IV_WEB_POPUP_POSITION, q.x = f.x.doubleValue, q.y = f.y.doubleValue;
  if (f.width && f.height) q.known |= IV_WEB_POPUP_SIZE, q.width = f.width.doubleValue, q.height = f.height.doubleValue;
  iv_web_place place = {sizeof place};
  iv_web_popup p = {sizeof p};
  p.place = &place;
  IVWView *keep = self;
  (void)keep;
  int32_t opened = 0;
  IVW_CALL(opened = _cb.popup(_cb.context, self.handle, &q, &p));
  if (!opened) return nil;
  IVWSetup s;
  memset(&s, 0, sizeof s);
  s.asks = p.asks;
  s.ui = p.engine_ui;
  s.background = p.background_rgba;
  s.visible = p.visible != 0;
  s.muted = p.muted != 0;
  s.background_playback = p.background_playback != 0;
  s.drops = p.accept_drops != 0;
  ivw_views[@(child.handle)] = child;
  NSString *why = ivw_setup_ok(&s, p.parent, p.place, p.callbacks) != IV_WEB_OK ? @"what `popup` filled in was refused"
                  : self.closed ? @"the view that asked for it was destroyed" : nil;
  if (why) {
    // (a view all the same, for the embedder to destroy: with no web view, and in no parent)
    child->_cb = s.callbacks;
    child.closed = YES;
    child.ended = IV_WEB_ERROR_CREATE;
    [child opens:IV_WEB_ERROR_CREATE why:why];
    mb_host_request_frame();
    return nil;
  }
  // (WebKit's configuration has the opener's own controller in it: the popup's words would be heard as the opener's)
  c.userContentController = [WKUserContentController new];
  [child take:s config:c store:self.store];
  child.isPopup = YES;
  child.loadAsked = NO;  // (its first address is WebKit's to load)
  child.web.customUserAgent = wv.customUserAgent;
  // (a blank one stays as it was made: nothing is committed in it)
  NSString *u = a.request.URL.absoluteString;
  if (!u.length || [u isEqual:@"about:blank"]) [child opens:IV_WEB_ERROR_NONE why:nil];
  return child.web;
}

- (void)webViewDidClose:(WKWebView *)wv {
  (void)wv;
  if (self.closed) return;
  if (!_cb.close_asked) {
    vlog(@"view %llu: its page closed its window: not told", self.handle);
    return;
  }
  [self later:^{ self->_cb.close_asked(self->_cb.context, self.handle); }];
}

// ---- what its page asks for ----

- (IVWAsk *)asks:(uint32_t)kind frame:(WKFrameInfo *)frame finish:(void (^)(const iv_web_answer_values *))finish {
  if (self.closed || !(self.kinds & kind)) {
    vlog(@"view %llu: its page asked for something nobody takes (kind %u): refused", self.handle, kind);
    finish(NULL);
    return nil;
  }
  IVWAsk *k = [IVWAsk new];
  k.aid = ++ivw_last_id;
  k.kind = kind;
  k.origin = frame ? ivw_origin(frame) : @"null";
  k.mainFrame = frame ? frame.isMainFrame : YES;
  k.size = -1;
  k.finish = finish;
  self.open[@(k.aid)] = k;
  [self later:^{
    if (self.open[@(k.aid)] != k) return;  // (gone before it was told)
    k.told = YES;
    NSMutableArray *held = [NSMutableArray new];
    iv_web_ask q = {sizeof q};
    q.kind = k.kind;
    q.id = k.aid;
    q.origin = ivw_text(k.origin, held);
    q.main_frame = k.mainFrame;
    q.permissions = k.permissions;
    q.text = ivw_text(k.text, held);
    q.initial = ivw_text(k.initial, held);
    q.url = ivw_text(k.url, held);
    q.suggested_name = ivw_text(k.name, held);
    q.mime = ivw_text(k.mime, held);
    q.size = k.size;
    self->_cb.ask(self->_cb.context, self.handle, &q);
  }];
  return k;
}

// Those of `kinds` not answered, answered as nobody would have; the embedder told which are gone.
- (void)dropAsks:(uint32_t)kinds {
  for (IVWAsk *k in self.open.allValues) {
    if (!(k.kind & kinds)) continue;
    [self.open removeObjectForKey:@(k.aid)];
    if (k.told && _cb.ask_gone) [self later:^{ self->_cb.ask_gone(self->_cb.context, self.handle, k.aid); }];
    k.finish(NULL);
  }
}

// (the core's two of a page gone, committed over or its process ended)
- (void)dismissDialogs:(BOOL)notify {
  (void)notify;
  [self dropAsks:~IV_WEB_ASK_DOWNLOAD];
}
- (void)denyPendingMediaNotify:(BOOL)notify { (void)notify; }

- (void)askDialog:(NSString *)kind message:(NSString *)message initial:(NSString *)initial
            frame:(WKFrameInfo *)frame finish:(void (^)(NSString *))finish {
  uint32_t k = [kind isEqual:@"alert"] ? IV_WEB_ASK_ALERT : [kind isEqual:@"confirm"] ? IV_WEB_ASK_CONFIRM : IV_WEB_ASK_PROMPT;
  IVWAsk *a = [self asks:k
                   frame:frame
                  finish:^(const iv_web_answer_values *v) { finish(v && v->yes ? ivw_string(v->text) ?: @"" : nil); }];
  a.text = message;
  a.initial = initial;
}

- (void)webView:(WKWebView *)wv
    requestMediaCapturePermissionForOrigin:(WKSecurityOrigin *)origin
                          initiatedByFrame:(WKFrameInfo *)frame
                                      type:(WKMediaCaptureType)type
                           decisionHandler:(void (^)(WKPermissionDecision))decide API_AVAILABLE(macos(12.0)) {
  uint32_t want = type == WKMediaCaptureTypeCamera       ? IV_WEB_PERMIT_CAMERA
                  : type == WKMediaCaptureTypeMicrophone ? IV_WEB_PERMIT_MICROPHONE
                                                         : IV_WEB_PERMIT_CAMERA | IV_WEB_PERMIT_MICROPHONE;
  IVWAsk *a = [self asks:IV_WEB_ASK_PERMISSION
                   frame:frame
                  finish:^(const iv_web_answer_values *v) {
                    decide(v && v->yes && (v->permissions & want) == want ? WKPermissionDecisionGrant
                                                                          : WKPermissionDecisionDeny);
                  }];
  a.permissions = want;
}

#ifdef __MAC_27_0
- (void)webView:(WKWebView *)wv
    requestGeolocationPermissionForOrigin:(WKSecurityOrigin *)origin
                         initiatedByFrame:(WKFrameInfo *)frame
                          decisionHandler:(void (^)(WKPermissionDecision))decide API_AVAILABLE(macos(27.0)) {
  vlog(@"view %llu: its page asked where it is: refused", self.handle);
  decide(WKPermissionDecisionDeny);
}
#endif

// (WebKit's own, not in its headers: 0 refuses)
- (void)_webView:(WKWebView *)wv
    requestDisplayCapturePermissionForOrigin:(WKSecurityOrigin *)origin
                            initiatedByFrame:(WKFrameInfo *)frame
                             withSystemAudio:(BOOL)audio
                             decisionHandler:(void (^)(NSInteger))decide {
  vlog(@"view %llu: its page asked for the screen: refused", self.handle);
  decide(0);
}

- (void)webView:(WKWebView *)wv
    runOpenPanelWithParameters:(WKOpenPanelParameters *)p
              initiatedByFrame:(WKFrameInfo *)frame
             completionHandler:(void (^)(NSArray<NSURL *> *))done {
  if (self.closed || self.panel) {
    done(nil);
    return;
  }
  NSOpenPanel *panel = [NSOpenPanel openPanel];
  panel.allowsMultipleSelection = p.allowsMultipleSelection;
  panel.canChooseDirectories = p.allowsDirectories;
  self.panel = panel;
  void (^then)(NSModalResponse) = ^(NSModalResponse r) {
    self.panel = nil;
    done(r == NSModalResponseOK ? panel.URLs : nil);
  };
  NSWindow *w = self.box.window;
  if (w && !w.attachedSheet) [panel beginSheetModalForWindow:w completionHandler:then];
  else [panel beginWithCompletionHandler:then];
}

// (WebKit's own, not in its headers. Its menu: none shown but where IV_WEB_UI_CONTEXT_MENU was asked for; its page is
// told of the press all the same. One emptied as it opens would still take every event until it is dismissed.)
- (void)_webView:(WKWebView *)wv
    getContextMenuFromProposedMenu:(NSMenu *)menu
                        forElement:(id)element
                          userInfo:(id)info
                 completionHandler:(void (^)(NSMenu *))show {
  BOOL shown = !self.closed && (self.ui & IV_WEB_UI_CONTEXT_MENU);
  if (!shown) vlog(@"view %llu: its page's menu not shown", self.handle);
  show(shown ? menu : nil);
}

// ---- keys and focus ----

- (BOOL)asksKey:(NSEvent *)e phase:(int32_t)phase {
  if (!_cb.key || self.closed) return NO;
  iv_web_key k = {sizeof k};
  k.phase = phase;
  k.key_code = e.keyCode;
  NSEventModifierFlags m = e.modifierFlags;
  k.mods = (m & NSEventModifierFlagShift ? IV_WEB_MOD_SHIFT : 0) | (m & NSEventModifierFlagControl ? IV_WEB_MOD_CONTROL : 0) |
           (m & NSEventModifierFlagOption ? IV_WEB_MOD_ALT : 0) | (m & NSEventModifierFlagCommand ? IV_WEB_MOD_COMMAND : 0);
  k.down = e.type == NSEventTypeKeyDown;
  k.repeat = k.down && e.isARepeat;
  NS_VALID_UNTIL_END_OF_SCOPE NSMutableArray<NSData *> *held = [NSMutableArray array];
  k.key = ivw_text(e.charactersIgnoringModifiers, held);
  int32_t taken = 0;
  IVW_CALL(taken = _cb.key(_cb.context, self.handle, &k));
  return taken != 0;
}

// (WebKit's own, not in its headers: 0 back, 1 forward)
- (void)_webView:(WKWebView *)wv takeFocus:(NSInteger)direction {
  if (self.closed) return;
  if (_cb.leave_focus) [self later:^{ self->_cb.leave_focus(self->_cb.context, self.handle, direction ? 1 : -1); }];
  else if (direction) [wv.window selectKeyViewFollowingView:wv];
  else [wv.window selectKeyViewPrecedingView:wv];
}

// ---- what is told ----

- (void)say:(NSDictionary *)event {
  NSNumber *key = event[@"download_ask"];
  if (key) {
    if (@available(macOS 11.3, *)) {
      MBBrowserDownload *d = self.downloads[key];
      IVWAsk *a = [self asks:IV_WEB_ASK_DOWNLOAD
                       frame:nil
                      finish:^(const iv_web_answer_values *v) {
                        NSString *path = v && v->yes ? ivw_string(v->paths[0]) : nil;
                        // (its folder with no link in it, as what writes there asks)
                        char *dir = path ? realpath(path.stringByDeletingLastPathComponent.fileSystemRepresentation, NULL) : NULL;
                        if (path && !dir) vlog(@"view %llu: a download's folder is not there", self.handle);
                        [d answer:dir ? [NSString stringWithFormat:@"%s\n%@", dir, path.lastPathComponent] : nil];
                        free(dir);
                      }];
      NSURL *u = d.response.URL ?: d.task.originalRequest.URL;
      a.url = u.absoluteString;
      a.name = event[@"name"];
      a.mime = d.response.MIMEType;
      a.size = d.response.expectedContentLength;
    }
  } else if (event[@"download_event"] && ![event[@"state"] isEqual:@"progress"]) {
    vlog(@"view %llu: a download %@", self.handle, event[@"state"]);
  }
  mb_host_request_frame();
}

- (void)refreshSnap {}
- (void)grabPage {}

- (void)tellState {
  if (self.destroyed) return;
  [self settleAddress];
  if (self.stopped) {
    self.stopped = NO;
    if (!self.web.isLoading && !self.loadAsked) [self opens:IV_WEB_ERROR_LOAD why:@"stopped"];
  }
  static const int32_t kinds[] = {IV_WEB_ERROR_NONE, IV_WEB_ERROR_LOAD, IV_WEB_ERROR_UNRESPONSIVE,
                                  IV_WEB_ERROR_RENDERER_GONE, IV_WEB_ERROR_BROWSER_GONE};
  WKWebView *web = self.web;
  iv_web_state old = self.told, s = {sizeof s};
  NSString *url = self.committedURL ?: @"", *title = web ? web.title ?: @"" : self.toldTitle ?: @"";
  NSString *icon = self.pageIcon ?: @"";
  NSString *text = self.ended == IV_WEB_ERROR_CREATE ? @"the view could not be made" : self.ended ? @"its store was cleared" : self.pageError ?: @"";
  s.error = self.ended ?: kinds[self.pageErrorKind];
  s.progress = web.estimatedProgress;
  s.can_go_back = web.canGoBack;
  s.can_go_forward = web.canGoForward;
  s.loading = web.isLoading;
  s.focused = web && self.browserFocused;
  s.fullscreen = web && self.browserFullscreen;
  s.audible = web && self.audioPlaying;
  s.changed = ([url isEqual:self.toldURL ?: @""] ? 0 : IV_WEB_CHANGED_URL) |
              ([title isEqual:self.toldTitle ?: @""] ? 0 : IV_WEB_CHANGED_TITLE) |
              ([icon isEqual:self.toldIcon ?: @""] ? 0 : IV_WEB_CHANGED_ICON) |
              (s.can_go_back == old.can_go_back && s.can_go_forward == old.can_go_forward ? 0 : IV_WEB_CHANGED_HISTORY) |
              (s.loading == old.loading && s.progress == old.progress ? 0 : IV_WEB_CHANGED_LOADING) |
              (s.error == old.error && [text isEqual:self.toldErrorText ?: @""] ? 0 : IV_WEB_CHANGED_ERROR) |
              (s.focused == old.focused ? 0 : IV_WEB_CHANGED_FOCUS) |
              (s.fullscreen == old.fullscreen ? 0 : IV_WEB_CHANGED_FULLSCREEN) |
              (s.audible == old.audible ? 0 : IV_WEB_CHANGED_AUDIBLE);
  if (!s.changed) return;
  self.told = s;
  self.toldURL = url;
  self.toldTitle = title;
  self.toldIcon = icon;
  self.toldErrorText = text;
  if (!_cb.state) return;
  NSMutableArray *held = [NSMutableArray new];
  s.url = ivw_text(url, held);
  s.title = ivw_text(title, held);
  s.icon_url = ivw_text(icon, held);
  s.error_text = ivw_text(text, held);
  IVW_CALL(_cb.state(_cb.context, self.handle, &s));
}
@end

// ---- iv_webview.h ----

iv_web_result iv_web_init(const iv_web_config *config) {
  if (!pthread_main_np()) return IV_WEB_WRONG_THREAD;
  iv_web_config c;
  if (ivw_on || !ivw_read(&c, sizeof c, config, IVW_FIRST(iv_web_config, log)) || c.abi_version != IV_WEB_ABI_V1)
    return IV_WEB_INVALID;
  ivw_cfg = c;
  ivw_views = [NSMutableDictionary new];
  ivw_stores = [NSMutableDictionary new];
  ivw_stores_named = [NSMapTable strongToWeakObjectsMapTable];
  ivw_requests = [NSMutableDictionary new];
  ivw_turns = [NSMutableArray new];
  ivw_change_coming = NO;
  ivw_on = YES;
  return IV_WEB_OK;
}

iv_web_result iv_web_shutdown(void) {
  IVW_ENTER();
  if (ivw_calling) return IV_WEB_INVALID;
  @autoreleasepool {
    for (IVWView *v in ivw_views.allValues) [v destroy];
    ivw_on = NO;
    ivw_views = nil;
    ivw_stores = nil;
    ivw_requests = nil;
    ivw_stores_named = nil;
    ivw_turns = nil;
    memset(&ivw_cfg, 0, sizeof ivw_cfg);
  }
  return IV_WEB_OK;
}

uint32_t iv_web_capabilities(void) {
  uint32_t can = IV_WEB_CAN_SHOW | IV_WEB_CAN_ROUND | IV_WEB_CAN_ROUND_SOFT | IV_WEB_KEYS_BEFORE_PAGE |
                 IV_WEB_KEYS_AFTER_PAGE | IV_WEB_CAN_POPUP;
  if (@available(macOS 14.0, *)) can |= IV_WEB_CAN_KEEP;
  if (@available(macOS 13.0, *)) can |= IV_WEB_CAN_FULLSCREEN;
  if (wk_supports_set_page_muted()) can |= IV_WEB_CAN_MUTE;
  if (wk_supports_is_playing_audio()) can |= IV_WEB_CAN_HEAR;
  return can;
}

uint32_t iv_web_ask_kinds(void) { return ivw_ask_kinds(); }

// ---- stores ----

iv_web_result iv_web_store_open(const iv_web_store_options *options, iv_web_store *out) {
  IVW_ENTER();
  iv_web_store_options o;
  if (!out || !ivw_read(&o, sizeof o, options, IVW_FIRST(iv_web_store_options, name))) return IV_WEB_INVALID;
  *out = 0;
  @autoreleasepool {
    NSString *name = ivw_string(o.name);
    if (!name || !browser_partition_ok(name) || (o.persistent && !name.length)) return IV_WEB_INVALID;
    if (o.persistent && !(iv_web_capabilities() & IV_WEB_CAN_KEEP)) return IV_WEB_UNSUPPORTED;
    NSString *key = browser_store_key(name, o.persistent != 0);
    IVWStore *s = [ivw_stores_named objectForKey:key];
    if (!s) {
      s = [IVWStore new];
      s.key = key;
      s.name = name;
      s.persistent = o.persistent != 0;
      [ivw_stores_named setObject:s forKey:key];
    }
    *out = ++ivw_last_id;
    ivw_stores[@(*out)] = s;
  }
  return IV_WEB_OK;
}

iv_web_result iv_web_store_close(iv_web_store store) {
  IVW_ENTER();
  if (!ivw_stores[@(store)]) return IV_WEB_GONE;
  @autoreleasepool {
    [ivw_stores removeObjectForKey:@(store)];
  }
  return IV_WEB_OK;
}

iv_web_result iv_web_cookies_for_url(iv_web_store store, iv_web_text url, iv_web_cookies_fn done, void *context,
                                     iv_web_request *out) {
  IVW_ENTER();
  @autoreleasepool {
    IVWStore *s = ivw_stores[@(store)];
    if (!s) return IV_WEB_GONE;
    BOOL https = NO;
    NSString *host = nil, *path = nil;
    if (!done || !apple_cookie_parse_url(ivw_string(url), &https, &host, &path)) return IV_WEB_INVALID;
    IVWRequest *r = ivw_request(s, out);
    apple_cookies_all([s used], ^(NSArray<NSHTTPCookie *> *all) {
      ivw_later(^{
        if (![r take]) return;
        double now = NSDate.date.timeIntervalSince1970;
        NSMutableArray *held = [NSMutableArray new];
        iv_web_cookie *c = calloc(all.count + 1, sizeof *c);
        size_t n = 0;
        for (NSHTTPCookie *k in c ? all : @[]) {
          if (!apple_cookie_matches_url(k, https, host, path, now)) continue;
          iv_web_cookie *o = &c[n++];
          NSString *site = apple_cookie_same_site_str(k), *domain = k.domain;
          o->struct_size = sizeof *o;
          o->host_only = ![domain hasPrefix:@"."];
          o->secure = k.isSecure;
          o->http_only = k.isHTTPOnly;
          // (WebKit says "none" of one that said nothing: no such cookie is not secure too)
          o->same_site = [site isEqual:@"strict"] ? IV_WEB_SAME_SITE_STRICT : [site isEqual:@"lax"] ? IV_WEB_SAME_SITE_LAX
                         : [site isEqual:@"none"] && k.isSecure ? IV_WEB_SAME_SITE_NONE : IV_WEB_SAME_SITE_UNSPECIFIED;
          o->expires_unix = k.expiresDate ? k.expiresDate.timeIntervalSince1970 : 0;
          o->name = ivw_text(k.name, held);
          o->value = ivw_text(k.value, held);
          o->domain = ivw_text(domain, held);
          o->path = ivw_text(k.path, held);
          NSString *part = apple_cookie_partition(k);
          o->partition_site = part.length ? ivw_text(part, held) : (iv_web_text){0};
          o->partition_cross_site_ancestor = 0;
        }
        IVW_CALL(done(context, r.rid, c ? IV_WEB_OK : IV_WEB_FAILED, c, n));
        free(c);
      });
    });
  }
  return IV_WEB_OK;
}

iv_web_result iv_web_cookies_set(iv_web_store store, const iv_web_cookie *cookies, size_t count, iv_web_done_fn done,
                                 void *context, iv_web_request *out) {
  IVW_ENTER();
  @autoreleasepool {
    IVWStore *s = ivw_stores[@(store)];
    if (!s) return IV_WEB_GONE;
    NSArray<NSHTTPCookie *> *c = ivw_cookies(cookies, count);
    if (!c) return IV_WEB_INVALID;
    IVWRequest *r = ivw_request(s, out);
    if (!c.count) {
      ivw_done(r, IV_WEB_OK, done, context);
      return IV_WEB_OK;
    }
    WKWebsiteDataStore *data = [s used];
    BOOL persistent = s.persistent;
    BOOL (^stopped)(void) = ^BOOL { return !ivw_on || ivw_requests[@(r.rid)] != r; };
    apple_cookies_write(data, c, stopped, ^(NSDictionary<NSString *, NSString *> *unkept) {
      if (stopped()) return;
      if (unkept.count) vlog(@"%lu of %lu cookies not kept by the engine", (unsigned long)unkept.count, (unsigned long)count);
      void (^told)(void) = ^{
        (void)data;
        ivw_done(r, unkept.count ? IV_WEB_FAILED : IV_WEB_OK, done, context);
      };
      // (WebKit writes them to disk some seconds later: gone, were the store let go of before)
      SEL flush = NSSelectorFromString(@"_flushCookiesToDiskWithCompletionHandler:");
      if (!persistent || ![data.httpCookieStore respondsToSelector:flush]) return told();
      ((void (*)(id, SEL, void (^)(void)))objc_msgSend)(data.httpCookieStore, flush, told);
    });
  }
  return IV_WEB_OK;
}

iv_web_result iv_web_cookies_delete(iv_web_store store, const iv_web_cookie_key *keys, size_t count,
                                    iv_web_done_fn done, void *context, iv_web_request *out) {
  IVW_ENTER();
  @autoreleasepool {
    IVWStore *s = ivw_stores[@(store)];
    if (!s) return IV_WEB_GONE;
    NSArray<NSString *> *slot_keys = ivw_cookie_keys(keys, count);
    if (!slot_keys) return IV_WEB_INVALID;
    IVWRequest *r = ivw_request(s, out);
    if (!slot_keys.count) {
      ivw_done(r, IV_WEB_OK, done, context);
      return IV_WEB_OK;
    }
    WKWebsiteDataStore *data = [s used];
    BOOL persistent = s.persistent;
    BOOL (^stopped)(void) = ^BOOL { return !ivw_on || ivw_requests[@(r.rid)] != r; };
    apple_cookies_delete(data, slot_keys, stopped, ^(NSSet<NSString *> *asked, NSSet<NSString *> *still_there) {
      (void)asked;
      if (stopped()) return;
      if (still_there.count) {
        vlog(@"%lu of %lu cookies still present after delete", (unsigned long)still_there.count, (unsigned long)count);
      }
      void (^told)(void) = ^{
        (void)data;
        ivw_done(r, still_there.count ? IV_WEB_FAILED : IV_WEB_OK, done, context);
      };
      SEL flush = NSSelectorFromString(@"_flushCookiesToDiskWithCompletionHandler:");
      if (!persistent || ![data.httpCookieStore respondsToSelector:flush]) return told();
      ((void (*)(id, SEL, void (^)(void)))objc_msgSend)(data.httpCookieStore, flush, told);
    });
  }
  return IV_WEB_OK;
}

iv_web_result iv_web_store_clear(iv_web_store store, iv_web_done_fn done, void *context, iv_web_request *out) {
  IVW_ENTER();
  @autoreleasepool {
    IVWStore *s = ivw_stores[@(store)];
    if (!s) return IV_WEB_GONE;
    for (IVWView *v in ivw_views.allValues) {
      if (v.store != s) continue;
      [v closeWeb];
      v.ended = IV_WEB_ERROR_STORE_CLEARED;
      [v opens:IV_WEB_ERROR_STORE_CLEARED why:@"its store was cleared"];
    }
    mb_host_request_frame();
    IVWRequest *r = ivw_request(s, out);
    WKWebsiteDataStore *data = [s used];
    [data removeDataOfTypes:WKWebsiteDataStore.allWebsiteDataTypes
              modifiedSince:NSDate.distantPast
          completionHandler:^{
            (void)data;
            ivw_done(r, IV_WEB_OK, done, context);
          }];
  }
  return IV_WEB_OK;
}

iv_web_result iv_web_cancel(iv_web_request request) {
  IVW_ENTER();
  @autoreleasepool {
    return [ivw_requests[@(request)] take] ? IV_WEB_OK : IV_WEB_GONE;
  }
}

// ---- views ----

iv_web_result iv_web_create(const iv_web_options *options, iv_web_view *out) {
  IVW_ENTER();
  iv_web_options o;
  if (!out || !ivw_read(&o, sizeof o, options, IVW_FIRST(iv_web_options, engine_ui))) return IV_WEB_INVALID;
  *out = 0;
  @autoreleasepool {
    IVWStore *store = ivw_stores[@(o.store)];
    if (!store) return o.store ? IV_WEB_GONE : IV_WEB_INVALID;
    IVWSetup s;
    memset(&s, 0, sizeof s);
    s.asks = o.asks;
    s.ui = o.engine_ui;
    s.background = o.background_rgba;
    s.visible = o.visible != 0;
    s.muted = o.muted != 0;
    s.background_playback = o.background_playback != 0;
    s.drops = o.accept_drops != 0;
    iv_web_result r = ivw_setup_ok(&s, o.parent, o.place, o.callbacks);
    if (r != IV_WEB_OK) return r;
    NSString *url = ivw_string(o.url), *agent = ivw_string(o.user_agent);
    NSArray<NSHTTPCookie *> *cookies = ivw_cookies(o.cookies, o.cookie_count);
    if (!url || !agent || !cookies) return IV_WEB_INVALID;
    WKWebViewConfiguration *c = [WKWebViewConfiguration new];
    c.websiteDataStore = [store used];
    // (a window no person set off: told as such where WebKit knows, else WebKit lets none through)
    c.preferences.javaScriptCanOpenWindowsAutomatically = wk_by_person_sel() != NULL;
    IVWView *v = [IVWView new];
    v.handle = ++ivw_last_id;
    ivw_views[@(v.handle)] = v;
    [v take:s config:c store:store];
    if (agent.length) v.web.customUserAgent = agent;
    if (cookies.count) {
      v.held = [NSMutableArray new];
      BOOL (^stopped)(void) = ^BOOL { return !ivw_on || v.closed; };
      apple_cookies_write([store used], cookies, stopped, ^(NSDictionary<NSString *, NSString *> *unkept) {
        if (stopped()) return;
        if (unkept.count) vlog(@"view %llu: %lu of its first cookies not kept by the engine", v.handle, (unsigned long)unkept.count);
        NSArray<dispatch_block_t> *held = v.held;
        v.held = nil;
        for (dispatch_block_t todo in held) ivw_later(todo);
      });
    }
    [v run:^{ [v goTo:url.length ? url : @"about:blank"]; }];
    *out = v.handle;
  }
  return IV_WEB_OK;
}

// The view of `handle`, in a pool of its own.
#define IVW_VIEW(handle)                 \
  IVW_ENTER();                           \
  @autoreleasepool {                     \
    IVWView *v = ivw_views[@(handle)];   \
    if (!v) return IV_WEB_GONE;
#define IVW_END        \
  }                    \
  return IV_WEB_OK

iv_web_result iv_web_destroy(iv_web_view view) {
  IVW_VIEW(view)
    [v destroy];
  IVW_END;
}

iv_web_result iv_web_set_place(iv_web_view view, const iv_web_place *place) {
  IVW_VIEW(view)
    iv_web_place p;
    if (!ivw_read_place(&p, place)) return IV_WEB_INVALID;
    v->_place = p;
    [v putAt];
  IVW_END;
}

iv_web_result iv_web_set_visible(iv_web_view view, int32_t visible) {
  IVW_VIEW(view)
    [v show:visible != 0];
  IVW_END;
}

iv_web_result iv_web_set_parent(iv_web_view view, void *parent, const iv_web_place *place) {
  IVW_VIEW(view)
    iv_web_place p;
    if (!parent || ![(__bridge id)parent isKindOfClass:NSView.class] || !ivw_read_place(&p, place)) return IV_WEB_INVALID;
    v->_place = p;
    if (v.box && v.parent != (__bridge NSView *)parent) {
      v.parent = (__bridge NSView *)parent;
      [v.parent addSubview:v.box];
    }
    [v putAt];
  IVW_END;
}

// (sorted in place: a view taken out and put back in would lose the focus)
static NSComparisonResult ivw_order(NSView *a, NSView *b, void *context) {
  NSArray<NSView *> *want = (__bridge NSArray *)context;
  NSUInteger i = [want indexOfObjectIdenticalTo:a], j = [want indexOfObjectIdenticalTo:b];
  return i < j ? NSOrderedAscending : i > j ? NSOrderedDescending : NSOrderedSame;
}
iv_web_result iv_web_set_order(iv_web_view view, void *sibling, int32_t above) {
  IVW_VIEW(view)
    NSView *p = v.box.superview, *by = (__bridge NSView *)sibling;
    if ((above != 1 && above != -1) || !p || by == v.box) return IV_WEB_INVALID;
    NSMutableArray<NSView *> *want = [p.subviews mutableCopy];
    [want removeObjectIdenticalTo:v.box];
    NSUInteger at = by ? [want indexOfObjectIdenticalTo:by] : above > 0 ? want.count : 0;
    if (at == NSNotFound) return IV_WEB_INVALID;
    [want insertObject:v.box atIndex:by && above > 0 ? at + 1 : at];
    [p sortSubviewsUsingFunction:ivw_order context:(__bridge void *)want];
  IVW_END;
}

void *iv_web_native_view(iv_web_view view) {
  if (!pthread_main_np() || !ivw_on) return NULL;
  return (__bridge void *)ivw_views[@(view)].box;
}

iv_web_result iv_web_parent_moved(void *parent) {
  IVW_ENTER();
  return parent ? IV_WEB_OK : IV_WEB_INVALID;
}

iv_web_result iv_web_load(iv_web_view view, iv_web_text url) {
  IVW_VIEW(view)
    NSString *u = ivw_string(url);
    if (!u.length) return IV_WEB_INVALID;
    [v run:^{ [v goTo:u]; }];
  IVW_END;
}

iv_web_result iv_web_go(iv_web_view view, int32_t step) {
  IVW_VIEW(view)
    if (step != 1 && step != -1) return IV_WEB_INVALID;
    [v run:^{
      if (step < 0 ? !v.web.canGoBack : !v.web.canGoForward) return;
      [v asksLoad];
      v.going = step < 0 ? [v.web goBack] : [v.web goForward];
    }];
  IVW_END;
}

iv_web_result iv_web_reload(iv_web_view view, int32_t past_cache) {
  IVW_VIEW(view)
    [v run:^{
      [v asksLoad];
      v.going = past_cache ? [v.web reloadFromOrigin] : [v.web reload];
    }];
  IVW_END;
}

iv_web_result iv_web_stop(iv_web_view view) {
  IVW_VIEW(view)
    [v run:^{
      [v.web stopLoading];
      v.stopped = !v.openTold;
      v.loadAsked = NO;
      mb_host_request_frame();
    }];
  IVW_END;
}

iv_web_result iv_web_set_zoom(iv_web_view view, double zoom) {
  IVW_VIEW(view)
    if (!isfinite(zoom) || zoom <= 0) return IV_WEB_INVALID;
    if (@available(macOS 11.0, *)) v.web.pageZoom = zoom;
    else return IV_WEB_UNSUPPORTED;
  IVW_END;
}

iv_web_result iv_web_set_muted(iv_web_view view, int32_t muted) {
  IVW_VIEW(view)
    if (!wk_supports_set_page_muted()) return IV_WEB_UNSUPPORTED;
    v.userMuted = muted != 0;
    if (!v.closed) sync_page_media(v);
  IVW_END;
}

iv_web_result iv_web_set_background_playback(iv_web_view view, int32_t on) {
  IVW_VIEW(view)
    v.backgroundPlayback = on != 0;
    if (!v.closed) sync_page_media(v);
  IVW_END;
}

iv_web_result iv_web_focus(iv_web_view view) {
  IVW_VIEW(view)
    if (!v.shown) return IV_WEB_OK;
    [v run:^{
      if (!v.shown) return;
      for (IVWView *o in ivw_views.allValues) o.pendingFocus = NO;
      if (!v.box.window) {
        v.pendingFocus = YES;  // (as it comes into one: syncFocusWindow)
        return;
      }
      [v.box.window makeFirstResponder:v.web];
      [v syncBrowserFocus];
    }];
  IVW_END;
}

iv_web_result iv_web_exit_fullscreen(iv_web_view view) {
  IVW_VIEW(view)
    [v run:^{
      if (@available(macOS 12.0, *)) [v.web closeAllMediaPresentationsWithCompletionHandler:nil];
    }];
  IVW_END;
}

iv_web_result iv_web_answer(iv_web_view view, uint64_t id, const iv_web_answer_values *answer) {
  IVW_VIEW(view)
    IVWAsk *k = v.open[@(id)];
    if (!k) return IV_WEB_GONE;
    iv_web_answer_values a;
    if (!ivw_read(&a, sizeof a, answer, IVW_FIRST(iv_web_answer_values, path_count))) return IV_WEB_INVALID;
    if (a.yes && k.kind == IV_WEB_ASK_DOWNLOAD) {
      NSString *dp = (a.path_count == 1 && a.paths) ? ivw_string(a.paths[0]) : nil;
      if (!dp || ![dp hasPrefix:@"/"] || !browser_partition_ok(dp)) return IV_WEB_INVALID;
    }
    if (a.yes && !ivw_string(a.text)) return IV_WEB_INVALID;
    [v.open removeObjectForKey:@(id)];
    k.finish(&a);
  IVW_END;
}
