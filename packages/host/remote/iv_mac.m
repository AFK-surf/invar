#import <AppKit/AppKit.h>
#import <CoreText/CoreText.h>
#include "iv_mac.h"
#include "../native/hit_rects.h"
#include "../native/mac_font.h"

static void (*frame_request)(void *);
static void *frame_context;

void iv_mac_frame_callback(void (*request)(void *), void *context) {
  frame_request = request;
  frame_context = context;
}

void mb_host_request_frame(void) {
  if (frame_request) frame_request(frame_context);
}

typedef struct {
  BOOL hasFwd, hasXf;
  NSEventType type;
  NSTimeInterval at;
  NSInteger num;
  NSPoint loc;
  CGAffineTransform xf;
} IvHiddenDrag;
@interface IVInputView : NSView <NSTextInputClient> {
 @public
  iv_mac_input input;
  int flags;
  int keyId;
  iv_mac_unhandled_key_fn unhandledKey;
  iv_mac_unhandled_key_handler_fn unhandledKeyHandler;
  void *unhandledKeyContext;
  NSTrackingArea *tracking;
  BOOL hovered;
  NSUInteger captured;
  MbHitRects hitRects;
  BOOL hitDragActive;
  BOOL passiveHovered;
  NSTimeInterval lastMoveTs;
  NSPoint lastMovePt;
  BOOL primaryCapture;
  __weak NSEvent *primaryDownEvent;
  __weak NSEvent *hiddenFwdEvent;
  id hiddenDragMonitor;
  IvHiddenDrag hiddenDrag;
  NSMutableArray *hiddenDragObservers;
  iv_mac_cancel_fn cancelCallback;
}
@property(nonatomic) NSRect caretRect;
@property(nonatomic, copy) NSString *mirror;
@property(nonatomic) NSRange sel;
@property(nonatomic) NSUInteger markedLen;
@property(nonatomic, copy) NSString *markedText;
@property(nonatomic) NSRange markedSel;
@property(nonatomic) BOOL imeHandled;
@property(nonatomic) BOOL imeActive;
@end

static __weak IVInputView *iv_primary_owner = nil;
static void iv_mac_recompute_window_ignores(NSWindow *w, NSPoint screenPt);
static void iv_mac_hidden_drag_start(IVInputView *v);
static void iv_mac_hidden_drag_stop(IVInputView *v, BOOL sendCancel);
static BOOL iv_mac_hidden_drag_dup(IVInputView *v, NSEvent *e, BOOL mark);
static BOOL iv_mac_down_live(IVInputView *v, NSWindow *w, BOOL sec);

@implementation IVInputView
- (BOOL)isFlipped { return YES; }
- (void)viewWillMoveToWindow:(NSWindow *)newWindow {
  if (!newWindow || (self.window && newWindow != self.window)) {
    iv_mac_hidden_drag_stop(self, YES);
  }
  [super viewWillMoveToWindow:newWindow];
}
- (void)viewDidHide {
  [super viewDidHide];
  hitDragActive = NO;
  passiveHovered = NO;
  if (self.window) iv_mac_recompute_window_ignores(self.window, NSEvent.mouseLocation);
  iv_mac_hidden_drag_start(self);
}
- (void)viewDidUnhide {
  [super viewDidUnhide];
  if (hiddenDragMonitor) iv_mac_hidden_drag_stop(self, NO);
  if (self.window) iv_mac_recompute_window_ignores(self.window, NSEvent.mouseLocation);
}
- (BOOL)isOpaque { return NO; }
- (BOOL)acceptsFirstResponder { return mb_embed_should_focus(1, flags); }
- (BOOL)acceptsFirstMouse:(NSEvent *)event {
  return mb_embed_accepts_first_mouse(1, flags, self.window.styleMask == NSWindowStyleMaskBorderless);
}
- (BOOL)shouldDelayWindowOrderingForEvent:(NSEvent *)event { return mb_embed_is_non_activating(1, flags); }
- (BOOL)becomeFirstResponder {
  if (!self.acceptsFirstResponder || ![super becomeFirstResponder]) return NO;
  if (input.focus) input.focus(input.context, 1);
  return YES;
}
- (BOOL)resignFirstResponder {
  if (![super resignFirstResponder]) return NO;
  if (input.focus) input.focus(input.context, 0);
  return YES;
}
- (NSView *)hitTest:(NSPoint)p {
  if (mb_embed_is_click_through(1, flags)) return nil;
  NSPoint q = [self convertPoint:p fromView:self.superview];
  if (hitRects.active && !hitDragActive && !mb_hit_rects_contains(&hitRects, q.x, q.y)) return nil;
  if (input.hit && !input.hit(input.context, q.x, q.y)) return nil;
  return [super hitTest:p];
}
- (void)updateTrackingAreas {
  [super updateTrackingAreas];
  if (tracking) return;
  tracking = [[NSTrackingArea alloc] initWithRect:NSZeroRect
      options:NSTrackingMouseMoved | NSTrackingMouseEnteredAndExited | NSTrackingActiveAlways | NSTrackingInVisibleRect
        owner:self userInfo:nil];
  [self addTrackingArea:tracking];
}
- (BOOL)isAccessibilityElement { return NO; }
- (NSAccessibilityRole)accessibilityRole { return NSAccessibilityGroupRole; }
- (NSArray *)accessibilityChildren {
  return input.children ? (__bridge NSArray *)input.children(input.context) : @[];
}
- (id)accessibilityFocusedUIElement {
  return (input.focused_element ? (__bridge id)input.focused_element(input.context) : nil) ?: self;
}
- (id)accessibilityHitTest:(NSPoint)p {
  return (input.hit_element ? (__bridge id)input.hit_element(input.context, p.x, p.y) : nil) ?: self;
}
- (void)noteCaptureTransform {
  if (self.hiddenOrHasHiddenAncestor || NSIsEmptyRect(self.bounds)) return;
  NSPoint o = [self convertPoint:NSZeroPoint fromView:nil], dx = [self convertPoint:NSMakePoint(1, 0) fromView:nil], dy = [self convertPoint:NSMakePoint(0, 1) fromView:nil];
  hiddenDrag.xf = CGAffineTransformMake(dx.x - o.x, dx.y - o.y, dy.x - o.x, dy.y - o.y, o.x, o.y);
  hiddenDrag.hasXf = YES;
}
- (BOOL)forwardEvent:(NSEvent *)event {
  NSPoint p = (hiddenDrag.hasXf && (hiddenDragMonitor || self.hiddenOrHasHiddenAncestor))
                  ? CGPointApplyAffineTransform(event.locationInWindow, hiddenDrag.xf)
                  : [self convertPoint:event.locationInWindow fromView:nil];
  return input.event && input.event(input.context, (__bridge void *)event, p.x, p.y);
}
// Moves can go straight to the first responder, including behind a sibling.
- (BOOL)ownsPoint:(NSPoint)p {
  NSWindow *w = self.window;
  if (w && (w.ignoresMouseEvents || !(w.occlusionState & NSWindowOcclusionStateVisible))) return NO;
  if (mb_embed_is_click_through(1, flags) || self.hiddenOrHasHiddenAncestor ||
      !NSPointInRect([self convertPoint:p fromView:nil], self.visibleRect)) return NO;
  NSView *root = self;
  while (root.superview) root = root.superview;
  return [root hitTest:p] == self;
}
- (void)leave:(NSEvent *)event {
  if (!hovered || captured) return;
  hovered = NO;
  if (event.type != NSEventTypeMouseExited) {
    event = [NSEvent enterExitEventWithType:NSEventTypeMouseExited location:event.locationInWindow
        modifierFlags:event.modifierFlags timestamp:event.timestamp windowNumber:self.window.windowNumber
        context:nil eventNumber:0 trackingNumber:0 userData:NULL];
  }
  [self forwardEvent:event];
}
- (BOOL)forwardMoveDedup:(NSEvent *)event point:(NSPoint)q {
  NSTimeInterval ts = event ? event.timestamp : 0.0;
  if (ts > 0.0 && ts == lastMoveTs) {
    return NO;
  }
  lastMoveTs = ts;
  lastMovePt = q;
  return input.event && input.event(input.context, (__bridge void *)event, q.x, q.y);
}
- (void)mouseMoved:(NSEvent *)event {
  NSPoint q = [self convertPoint:event.locationInWindow fromView:nil];
  if (![self ownsPoint:event.locationInWindow]) {
    if (hitRects.active && !mb_embed_is_click_through(1, flags) && !self.hiddenOrHasHiddenAncestor) {
      NSWindow *w = self.window;
      BOOL visible = !w || (w.occlusionState & NSWindowOcclusionStateVisible) != 0;
      if (visible && NSPointInRect(q, self.bounds)) {
        hovered = YES;
        [self forwardMoveDedup:event point:q];
        return;
      }
    }
    [self leave:event];
    return;
  }
  hovered = YES;
  [self forwardMoveDedup:event point:q];
}
- (void)mouseEntered:(NSEvent *)event { [self mouseMoved:event]; }
- (void)mouseExited:(NSEvent *)event { [self leave:event]; }
static NSUInteger button_mask(NSEvent *event) {
  NSUInteger button = event.buttonNumber;
  return button < sizeof(NSUInteger) * 8 ? (NSUInteger)1 << button : 0;
}
- (void)beginCapture:(NSEvent *)event {
  captured |= button_mask(event);
  if (hitRects.active && !mb_embed_is_click_through(1, flags)) {
    hitDragActive = YES;
  }
  hovered = YES;
  [self forwardEvent:event];
}
- (void)mouseDown:(NSEvent *)event {
  NSWindow *w = self.window; BOOL sec = (event.modifierFlags & NSEventModifierFlagControl) != 0;
  IVInputView *prev = iv_primary_owner;
  if (prev && prev != self) iv_mac_hidden_drag_stop(prev, YES);
  if (!iv_mac_down_live(self, w, sec)) return;
  hiddenDrag.hasFwd = NO; hiddenFwdEvent = nil;
  if (self.acceptsFirstResponder) [self.window makeFirstResponder:self];
  else [NSApp preventWindowOrdering];
  if (!iv_mac_down_live(self, w, sec)) return;
  if (!sec) {
    iv_primary_owner = self; primaryCapture = YES; primaryDownEvent = event;
    [self noteCaptureTransform];
  }
  [self beginCapture:event];
}
- (void)mouseDragged:(NSEvent *)event {
  if (event && event.type == NSEventTypeLeftMouseDragged) {
    BOOL away = hiddenDragMonitor || self.hiddenOrHasHiddenAncestor;
    if (iv_mac_hidden_drag_dup(self, event, primaryCapture) || (away && !primaryCapture)) return;
    if (!away) [self noteCaptureTransform];
  }
  [self forwardEvent:event];
}
- (void)mouseUp:(NSEvent *)event {
  if (event && event.type == NSEventTypeLeftMouseUp) {
    BOOL away = hiddenDragMonitor || self.hiddenOrHasHiddenAncestor;
    if (iv_mac_hidden_drag_dup(self, event, away && (captured & 1)) || (away && !(captured & 1))) { if (!away && ![self ownsPoint:event.locationInWindow]) [self leave:event]; return; }
    iv_mac_hidden_drag_stop(self, NO);
    primaryCapture = NO;
    primaryDownEvent = nil;
    if (iv_primary_owner == self) iv_primary_owner = nil;
  }
  captured &= ~button_mask(event);
  if (captured == 0 && hitDragActive) {
    hitDragActive = NO;
    if (self.window) iv_mac_recompute_window_ignores(self.window, NSEvent.mouseLocation);
  }
  [self forwardEvent:event];
  if (![self ownsPoint:event.locationInWindow]) [self leave:event];
}
- (void)rightMouseDown:(NSEvent *)event { [self beginCapture:event]; }
- (void)rightMouseDragged:(NSEvent *)event { [self mouseDragged:event]; }
- (void)rightMouseUp:(NSEvent *)event { [self mouseUp:event]; }
- (void)otherMouseDown:(NSEvent *)event { [self beginCapture:event]; }
- (void)otherMouseDragged:(NSEvent *)event { [self mouseDragged:event]; }
- (void)otherMouseUp:(NSEvent *)event { [self mouseUp:event]; }
- (void)scrollWheel:(NSEvent *)event { if (![self forwardEvent:event]) [super scrollWheel:event]; }
- (void)magnifyWithEvent:(NSEvent *)event { [self forwardEvent:event]; }
- (void)flagsChanged:(NSEvent *)event { [self forwardEvent:event]; }
- (void)keyUp:(NSEvent *)event { if (![self forwardEvent:event]) [super keyUp:event]; }
- (BOOL)performKeyEquivalent:(NSEvent *)event {
  if ((!unhandledKey && !unhandledKeyHandler) || event.type != NSEventTypeKeyDown ||
      !(event.modifierFlags & NSEventModifierFlagCommand) || self.window.firstResponder != self)
    return [super performKeyEquivalent:event];

  NSEventModifierFlags cmd = NSEventModifierFlagCommand;
  NSEventModifierFlags m = event.modifierFlags & (cmd | NSEventModifierFlagShift |
                                                  NSEventModifierFlagControl | NSEventModifierFlagOption);
  NSString *c = event.charactersIgnoringModifiers.lowercaseString;
  int key = event.keyCode;
  if (self.imeActive &&
      ((m == cmd && ([c isEqual:@"a"] || [c isEqual:@"c"] || [c isEqual:@"x"] ||
                     [c isEqual:@"v"] || [c isEqual:@"z"])) ||
       (m == (cmd | NSEventModifierFlagShift) && [c isEqual:@"z"]) ||
       (key >= 123 && key <= 126) || key == 51 || key == 117)) {
    [self keyDown:event];
    return YES;
  }
  int mods = ((m & NSEventModifierFlagShift) ? 1 : 0) | ((m & NSEventModifierFlagControl) ? 2 : 0) |
             ((m & NSEventModifierFlagOption) ? 4 : 0) | 8;
  if (unhandledKeyHandler)
    return unhandledKeyHandler(keyId, key, mods, unhandledKeyContext) != 0 ? YES : NO;
  unhandledKey(keyId, key, mods);
  return NO;
}
- (void)keyDown:(NSEvent *)event {
  self.imeHandled = NO;
  if (self.imeActive) [self interpretKeyEvents:@[event]];
  if (!self.imeHandled && ![self forwardEvent:event]) [super keyDown:event];
}
- (void)doCommandBySelector:(SEL)selector { self.imeHandled = NO; }

static void deliver(IVInputView *v, int kind, NSString *text, int start, int count) {
  NSData *data = [text dataUsingEncoding:NSUTF8StringEncoding];
  if (v->input.text) v->input.text(v->input.context, kind, data.bytes, data.length, start, count);
}

#define view_wid(v) ((v)->input.text ? 0 : -1)
#define send_text(wid, kind, s, a, b) deliver(self, kind, s, a, b)
#include "../native/mac_ime.h"
#undef send_text
#undef view_wid
@end

static NSHashTable<IVInputView *> *iv_all_views = nil;
static NSMutableArray<IVInputView *> *iv_hit_views = nil;
static NSMapTable<NSWindow *, NSNumber *> *iv_hit_saved_ignores = nil;
static id iv_hit_global_monitor = nil;
static id iv_hit_local_monitor = nil;

static BOOL iv_mac_hidden_drag_dup(IVInputView *v, NSEvent *e, BOOL mark) {
  IvHiddenDrag *d = &v->hiddenDrag;
  if (d->hasFwd && (v->hiddenFwdEvent == e || (d->num != 0 && d->num == e.eventNumber && d->type == e.type && fabs(d->at - e.timestamp) < 1e-6 && NSEqualPoints(d->loc, e.locationInWindow)))) return YES;
  d->hasFwd = mark; v->hiddenFwdEvent = mark ? e : nil;
  if (mark) { d->type = e.type; d->at = e.timestamp; d->num = e.eventNumber; d->loc = e.locationInWindow; }
  return NO;
}
static BOOL iv_mac_down_live(IVInputView *v, NSWindow *w, BOOL sec) {
  return v.window == w && (!w || w.isVisible) && !v.hiddenOrHasHiddenAncestor && !mb_embed_is_click_through(1, v->flags) && v->input.event && (sec || !iv_primary_owner || iv_primary_owner == v);
}
static void iv_mac_hidden_drag_stop(IVInputView *v, BOOL sendCancel) {
  if (!v) return;
  if (v->hiddenDragMonitor) { [NSEvent removeMonitor:v->hiddenDragMonitor]; v->hiddenDragMonitor = nil; }
  if (!sendCancel) return;
  if (iv_primary_owner == v) iv_primary_owner = nil;
  v->primaryDownEvent = nil;
  v->captured &= ~(NSUInteger)1;
  if (v->captured == 0 && v->hitDragActive) { v->hitDragActive = NO; if (v.window) iv_mac_recompute_window_ignores(v.window, NSEvent.mouseLocation); }
  BOOL wasDown = v->primaryCapture; v->primaryCapture = NO;
  if (wasDown && v->cancelCallback) v->cancelCallback(v->input.context);
}
static void iv_mac_watch_presses(void) {
  static id watch;
  if (!watch) watch = [NSEvent addLocalMonitorForEventsMatchingMask:NSEventMaskLeftMouseDown handler:^NSEvent *(NSEvent *e) {
    IVInputView *v = iv_primary_owner;
    if (v && v->primaryDownEvent != e) iv_mac_hidden_drag_stop(v, YES);
    return e;
  }];
}
static void iv_mac_hidden_drag_start(IVInputView *v) {
  if (!v || !v->primaryCapture || v->hiddenDragMonitor) return;
  NSWindow *w = v.window;
  if (mb_embed_is_click_through(1, v->flags) || !w || !w.isKeyWindow || !NSApp.isActive) { iv_mac_hidden_drag_stop(v, YES); return; }
  __weak IVInputView *wv = v;
  v->hiddenDragMonitor = [NSEvent addLocalMonitorForEventsMatchingMask:NSEventMaskLeftMouseDragged | NSEventMaskLeftMouseUp handler:^NSEvent *(NSEvent *e) {
    IVInputView *sv = wv;
    if (!sv || !sv->primaryCapture) { if (sv) iv_mac_hidden_drag_stop(sv, NO); return e; }
    if (e.window != sv.window) return e;
    if (!sv.hiddenOrHasHiddenAncestor) { iv_mac_hidden_drag_stop(sv, NO); return e; }
    if (iv_mac_hidden_drag_dup(sv, e, YES)) return e;
    if (e.type == NSEventTypeLeftMouseDragged) [sv forwardEvent:e];
    else if (e.type == NSEventTypeLeftMouseUp) {
      iv_mac_hidden_drag_stop(sv, NO); sv->primaryCapture = NO; sv->primaryDownEvent = nil;
      if (iv_primary_owner == sv) iv_primary_owner = nil;
      sv->captured &= ~button_mask(e);
      if (sv->captured == 0 && sv->hitDragActive) { sv->hitDragActive = NO; if (sv.window) iv_mac_recompute_window_ignores(sv.window, NSEvent.mouseLocation); }
      [sv forwardEvent:e];
      if (![sv ownsPoint:e.locationInWindow]) [sv leave:e];
    }
    return e;
  }];
}
void iv_mac_set_cancel(void *view, iv_mac_cancel_fn callback) { IVInputView *v = (__bridge IVInputView *)view; if (v) v->cancelCallback = callback; }
int iv_mac_has_primary_capture(void *view) {
  IVInputView *v = (__bridge IVInputView *)view; NSWindow *w = v ? v.window : nil;
  if (!v || !v->primaryCapture || !w || !w.isKeyWindow || !NSApp.isActive || mb_embed_is_click_through(1, v->flags)) return 0;
  return v.hiddenOrHasHiddenAncestor ? (v->hiddenDragMonitor != nil ? 1 : 0) : 1;
}
void iv_mac_clear_primary_capture(void *view, int send_cancel) {
  IVInputView *v = (__bridge IVInputView *)view;
  if (!v) return;
  if (send_cancel) { iv_mac_hidden_drag_stop(v, YES); return; }
  iv_mac_hidden_drag_stop(v, NO); v->primaryCapture = NO; v->primaryDownEvent = nil;
  if (iv_primary_owner == v) iv_primary_owner = nil;
  v->captured &= ~(NSUInteger)1;
}

iv_result iv_mac_attach(void *parent, const iv_mac_input *input, int flags, void **out) {
  NSView *container = (__bridge NSView *)parent;
  if (!container || !out || !input || input->struct_size < sizeof(*input)) return IV_INVALID;
  if (input->abi_version != IV_WIRE_V1) return IV_UNSUPPORTED;
  IVInputView *v = [[IVInputView alloc] initWithFrame:container.bounds];
  if (!v) return IV_NO_SPACE;
  v->input = *input;
  v->flags = mb_embed_flags_sanitize(flags);
  v->hiddenDragObservers = [NSMutableArray new];
  v.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
  [container addSubview:v];
  [v updateTrackingAreas];
  __weak IVInputView *wv = v;
  for (NSNotificationName name in @[ NSWindowDidResignKeyNotification, NSWindowWillCloseNotification, NSWindowWillMiniaturizeNotification,
                                     NSApplicationWillResignActiveNotification, NSApplicationWillHideNotification ]) {
    [v->hiddenDragObservers addObject:[NSNotificationCenter.defaultCenter addObserverForName:name object:nil queue:nil usingBlock:^(NSNotification *n) {
      IVInputView *sv = wv;
      if (!sv || (n.object != sv.window && n.object != NSApp)) return;
      BOOL onlyKeys = [n.name isEqualToString:NSWindowDidResignKeyNotification] || [n.name isEqualToString:NSApplicationWillResignActiveNotification];
      if (!onlyKeys || sv->hiddenDragMonitor) iv_mac_hidden_drag_stop(sv, YES);
    }]];
  }
  for (NSNotificationName name in @[ NSWorkspaceWillSleepNotification, NSWorkspaceScreensDidSleepNotification, NSWorkspaceActiveSpaceDidChangeNotification ]) {
    [v->hiddenDragObservers addObject:[NSWorkspace.sharedWorkspace.notificationCenter addObserverForName:name object:nil queue:NSOperationQueue.mainQueue usingBlock:^(NSNotification *n) {
      IVInputView *sv = wv;
      if (sv && (sv->hiddenDragMonitor || ![n.name isEqualToString:NSWorkspaceActiveSpaceDidChangeNotification])) iv_mac_hidden_drag_stop(sv, YES);
    }]];
  }
  iv_mac_watch_presses();
  if (!iv_all_views) iv_all_views = [NSHashTable weakObjectsHashTable];
  [iv_all_views addObject:v];
  if (v.window) iv_mac_recompute_window_ignores(v.window, NSEvent.mouseLocation);
  *out = (__bridge_retained void *)v;
  return IV_OK;
}

void iv_mac_set_unhandled_key(void *view, int id, iv_mac_unhandled_key_fn callback) {
  IVInputView *v = (__bridge IVInputView *)view;
  if (!v) return;
  v->keyId = id;
  v->unhandledKey = callback;
  v->unhandledKeyHandler = NULL;
  v->unhandledKeyContext = NULL;
}

void iv_mac_set_unhandled_key_handler(void *view, int id, iv_mac_unhandled_key_handler_fn callback, void *context) {
  IVInputView *v = (__bridge IVInputView *)view;
  if (!v) return;
  v->keyId = id;
  v->unhandledKey = NULL;
  v->unhandledKeyHandler = callback;
  v->unhandledKeyContext = callback ? context : NULL;
}

static void iv_mac_send_passive_move(IVInputView *v, NSPoint winPt, NSPoint viewPt, NSEvent *srcEvent) {
  if (!v || !v->input.event) return;
  NSWindow *w = v.window;
  NSInteger winNum = w ? w.windowNumber : 0;
  NSEventModifierFlags mods = srcEvent ? srcEvent.modifierFlags : NSEvent.modifierFlags;
  NSTimeInterval ts = srcEvent ? srcEvent.timestamp : NSProcessInfo.processInfo.systemUptime;
  if (NSPointInRect(viewPt, v.bounds)) {
    v->passiveHovered = YES;
    NSEvent *ev = [NSEvent mouseEventWithType:NSEventTypeMouseMoved
                                     location:winPt
                                modifierFlags:mods
                                    timestamp:ts
                                 windowNumber:winNum
                                      context:nil
                                  eventNumber:0
                                   clickCount:0
                                     pressure:0];
    [v forwardMoveDedup:ev point:viewPt];
  } else if (v->passiveHovered) {
    v->passiveHovered = NO;
    v->lastMoveTs = 0.0;
    NSEvent *ev = [NSEvent enterExitEventWithType:NSEventTypeMouseExited
                                         location:winPt
                                    modifierFlags:mods
                                        timestamp:ts
                                     windowNumber:winNum
                                          context:nil
                                      eventNumber:0
                                   trackingNumber:0
                                         userData:NULL];
    v->input.event(v->input.context, (__bridge void *)ev, viewPt.x, viewPt.y);
  }
}

static BOOL iv_mac_view_wants_ignore(IVInputView *v, NSPoint screenPt, NSPoint *outWinPt, NSPoint *outViewPt) {
  NSWindow *w = v.window;
  int explicitIgnores = mb_embed_is_click_through(1, v->flags);
  NSPoint winPt = [w convertPointFromScreen:screenPt];
  NSPoint viewPt = [v convertPoint:winPt fromView:nil];
  if (outWinPt) *outWinPt = winPt;
  if (outViewPt) *outViewPt = viewPt;
  int inside = (!explicitIgnores && !v->hitDragActive) ? mb_hit_rects_contains(&v->hitRects, viewPt.x, viewPt.y) : 0;
  int eff = mb_hit_rects_effective_ignores(explicitIgnores, v->hitRects.active, inside, v->hitDragActive ? 1 : 0);
  return eff ? YES : NO;
}

static BOOL iv_mac_view_is_input_container(NSView *view) {
  if (!view || view.isHidden) return YES;
  if ([view isKindOfClass:[IVInputView class]]) return YES;
  BOOL sawVisibleInput = NO;
  for (NSView *sub in view.subviews) {
    if (sub.isHidden) continue;
    if (!iv_mac_view_is_input_container(sub)) return NO;
    sawVisibleInput = YES;
  }
  return sawVisibleInput;
}

static BOOL iv_mac_window_is_pure_overlay(NSWindow *w) {
  if (!w || w.isOpaque) return NO;
  // NSWindowStyleMaskBorderless is 0, so mask off only the non-activating/full-size overlay bits.
  if ((w.styleMask & ~(NSWindowStyleMaskNonactivatingPanel | NSWindowStyleMaskFullSizeContentView)) !=
      NSWindowStyleMaskBorderless) {
    return NO;
  }
  NSView *content = w.contentView;
  if (!content || content.isHidden) return NO;
  return iv_mac_view_is_input_container(content);
}

static void iv_mac_recompute_window_ignores(NSWindow *w, NSPoint screenPt) {
  if (!w) return;
  BOOL anyVisibleHit = NO;
  BOOL allWantIgnore = YES;
  if (iv_hit_views) {
    for (IVInputView *v in [iv_hit_views copy]) {
      if (v.window != w || !v->hitRects.active) continue;
      if (v.hiddenOrHasHiddenAncestor) continue;
      anyVisibleHit = YES;
      if (!iv_mac_view_wants_ignore(v, screenPt, NULL, NULL)) {
        allWantIgnore = NO;
      }
    }
  }
  if (!anyVisibleHit || !iv_mac_window_is_pure_overlay(w)) {
    NSNumber *saved = iv_hit_saved_ignores ? [iv_hit_saved_ignores objectForKey:w] : nil;
    if (saved) {
      BOOL orig = saved.boolValue;
      if (w.ignoresMouseEvents != orig) w.ignoresMouseEvents = orig;
      [iv_hit_saved_ignores removeObjectForKey:w];
    }
    return;
  }
  if (!iv_hit_saved_ignores) iv_hit_saved_ignores = [NSMapTable weakToStrongObjectsMapTable];
  if (![iv_hit_saved_ignores objectForKey:w]) {
    [iv_hit_saved_ignores setObject:@(w.ignoresMouseEvents) forKey:w];
  }
  // If any visible non-hit-rect, non-click-through sibling IVInputView shares this window,
  // the window must stay clickable so that sibling continues receiving mouse events.
  if (allWantIgnore && iv_all_views) {
    for (IVInputView *sib in iv_all_views.allObjects) {
      if (sib.window != w || sib.hiddenOrHasHiddenAncestor) continue;
      if (!sib->hitRects.active && !mb_embed_is_click_through(1, sib->flags)) {
        allWantIgnore = NO;
        break;
      }
    }
  }
  if (w.ignoresMouseEvents != allWantIgnore) w.ignoresMouseEvents = allWantIgnore;
}

static void iv_mac_apply_hit_rects(
    IVInputView *v, NSPoint screenPt, NSEvent *srcEvent, BOOL forwardPassive, BOOL fromLocal) {
  if (!v || !v->hitRects.active) return;
  NSWindow *w = v.window;
  if (!w) return;
  iv_mac_recompute_window_ignores(w, screenPt);
  if (v.hiddenOrHasHiddenAncestor) return;
  int explicitIgnores = mb_embed_is_click_through(1, v->flags);
  NSPoint winPt = NSZeroPoint;
  NSPoint viewPt = NSZeroPoint;
  BOOL viewWantsIgnore = iv_mac_view_wants_ignore(v, screenPt, &winPt, &viewPt);
  if (!explicitIgnores && forwardPassive && (w.occlusionState & NSWindowOcclusionStateVisible)) {
    if (viewWantsIgnore) {
      iv_mac_send_passive_move(v, winPt, viewPt, srcEvent);
    } else if (v->passiveHovered) {
      v->passiveHovered = NO;
      BOOL appKitWillDeliver = fromLocal && srcEvent && srcEvent.window == w && !w.ignoresMouseEvents &&
                               (w.firstResponder == v);
      if (!appKitWillDeliver && NSPointInRect(viewPt, v.bounds)) {
        iv_mac_send_passive_move(v, winPt, viewPt, srcEvent);
        v->passiveHovered = NO;
      }
    }
  }
}

static void iv_mac_refresh_all_hit_views(NSPoint screenPt, NSEvent *srcEvent, BOOL forwardPassive, BOOL fromLocal) {
  if (iv_hit_views && iv_hit_views.count > 0) {
    for (IVInputView *v in [iv_hit_views copy]) {
      iv_mac_apply_hit_rects(v, screenPt, srcEvent, forwardPassive, fromLocal);
    }
  }
  if (iv_hit_saved_ignores && iv_hit_saved_ignores.count > 0) {
    for (NSWindow *w in iv_hit_saved_ignores.keyEnumerator.allObjects) {
      iv_mac_recompute_window_ignores(w, screenPt);
    }
  }
}

static void iv_mac_sync_hit_monitors(void) {
  BOOL need = iv_hit_views && iv_hit_views.count > 0;
  if (need) {
    if (!iv_hit_global_monitor) {
      NSEventMask gmask = NSEventMaskMouseMoved | NSEventMaskLeftMouseDragged | NSEventMaskRightMouseDragged |
                          NSEventMaskOtherMouseDragged | NSEventMaskLeftMouseUp | NSEventMaskRightMouseUp |
                          NSEventMaskOtherMouseUp;
      iv_hit_global_monitor = [NSEvent addGlobalMonitorForEventsMatchingMask:gmask
                                                                     handler:^(NSEvent *e) {
                                                                       NSEventType t = e.type;
                                                                       if (t == NSEventTypeLeftMouseUp ||
                                                                           t == NSEventTypeRightMouseUp ||
                                                                           t == NSEventTypeOtherMouseUp) {
                                                                         for (IVInputView *v in [iv_hit_views copy]) {
                                                                           v->hitDragActive = NO;
                                                                         }
                                                                         iv_mac_refresh_all_hit_views(NSEvent.mouseLocation, e, NO, NO);
                                                                         return;
                                                                       }
                                                                       iv_mac_refresh_all_hit_views(NSEvent.mouseLocation, e, YES, NO);
                                                                     }];
    }
    if (!iv_hit_local_monitor) {
      NSEventMask lmask = NSEventMaskMouseMoved | NSEventMaskLeftMouseDragged | NSEventMaskRightMouseDragged |
                          NSEventMaskOtherMouseDragged | NSEventMaskLeftMouseUp | NSEventMaskRightMouseUp |
                          NSEventMaskOtherMouseUp;
      iv_hit_local_monitor = [NSEvent addLocalMonitorForEventsMatchingMask:lmask
                                                                   handler:^NSEvent *(NSEvent *e) {
                                                                     NSEventType t = e.type;
                                                                     if (t == NSEventTypeLeftMouseUp ||
                                                                         t == NSEventTypeRightMouseUp ||
                                                                         t == NSEventTypeOtherMouseUp) {
                                                                       BOOL nonePressed = ([NSEvent pressedMouseButtons] == 0);
                                                                       for (IVInputView *v in [iv_hit_views copy]) {
                                                                         if (nonePressed || (v.window && v.window == e.window)) {
                                                                           v->hitDragActive = NO;
                                                                         }
                                                                       }
                                                                     }
                                                                     BOOL isMove = (t == NSEventTypeMouseMoved ||
                                                                                    t == NSEventTypeLeftMouseDragged ||
                                                                                    t == NSEventTypeRightMouseDragged ||
                                                                                    t == NSEventTypeOtherMouseDragged);
                                                                     NSPoint screenPt = e.window ? [e.window convertPointToScreen:e.locationInWindow]
                                                                                                 : NSEvent.mouseLocation;
                                                                     iv_mac_refresh_all_hit_views(screenPt, e, isMove, YES);
                                                                     return e;
                                                                   }];
    }
  } else {
    if (iv_hit_global_monitor) {
      [NSEvent removeMonitor:iv_hit_global_monitor];
      iv_hit_global_monitor = nil;
    }
    if (iv_hit_local_monitor) {
      [NSEvent removeMonitor:iv_hit_local_monitor];
      iv_hit_local_monitor = nil;
    }
  }
}

void iv_mac_set_hit_rects(void *view, const double *rects, int32_t count) {
  IVInputView *v = (__bridge IVInputView *)view;
  if (!v) return;
  BOOL wasActive = v->hitRects.active ? YES : NO;
  (void)mb_hit_rects_set(&v->hitRects, rects, count);
  if (!v->hitRects.active) {
    v->hitDragActive = NO;
    v->passiveHovered = NO;
    if (iv_hit_views) [iv_hit_views removeObjectIdenticalTo:v];
    if (wasActive && v.window) {
      iv_mac_recompute_window_ignores(v.window, NSEvent.mouseLocation);
    }
  } else {
    if (!iv_hit_views) iv_hit_views = [NSMutableArray new];
    if (![iv_hit_views containsObject:v]) [iv_hit_views addObject:v];
    iv_mac_apply_hit_rects(v, NSEvent.mouseLocation, nil, NO, NO);
  }
  iv_mac_sync_hit_monitors();
}

void iv_mac_flags(void *view, int flags) {
  IVInputView *v = (__bridge IVInputView *)view;
  if (!v) return;
  int resign = mb_embed_should_resign_focus(v->flags, flags);
  v->flags = mb_embed_flags_sanitize(flags);
  if (resign && v.window.firstResponder == v) [v.window makeFirstResponder:nil];
  if (mb_embed_is_click_through(1, v->flags)) {
    v->hitDragActive = NO;
    v->passiveHovered = NO;
    iv_mac_hidden_drag_stop(v, YES);
    [v leave:nil];
  }
  if (v->hitRects.active) iv_mac_apply_hit_rects(v, NSEvent.mouseLocation, nil, NO, NO);
  else if (v.window) iv_mac_recompute_window_ignores(v.window, NSEvent.mouseLocation);
}

void iv_mac_ime(void *view, const char *utf8, size_t length, size_t start, size_t count,
                double x, double y, double width, double height) {
  IVInputView *v = (__bridge IVInputView *)view;
  v.imeActive = utf8 != NULL;
  if (!utf8) [v clearMarkedState];
  v.mirror = utf8 ? [[NSString alloc] initWithBytes:utf8 length:length encoding:NSUTF8StringEncoding] : nil;
  start = MIN(start, v.mirror.length);
  v.sel = NSMakeRange(start, MIN(count, v.mirror.length - start));
  v.caretRect = NSMakeRect(x, y, width, height);
}

void iv_mac_detach(void *view) {
  IVInputView *v = (__bridge_transfer IVInputView *)view;
  if (!v) return;
  NSWindow *w = v.window;
  for (id obs in v->hiddenDragObservers) {
    [NSNotificationCenter.defaultCenter removeObserver:obs];
    [NSWorkspace.sharedWorkspace.notificationCenter removeObserver:obs];
  }
  [v->hiddenDragObservers removeAllObjects];
  iv_mac_hidden_drag_stop(v, NO);
  v->primaryCapture = NO;
  if (iv_primary_owner == v) iv_primary_owner = nil;
  v->cancelCallback = NULL;
  if (iv_all_views) [iv_all_views removeObject:v];
  if (iv_hit_views) [iv_hit_views removeObjectIdenticalTo:v];
  mb_hit_rects_free(&v->hitRects);
  v->hitDragActive = NO;
  v->passiveHovered = NO;
  if (w) {
    iv_mac_recompute_window_ignores(w, NSEvent.mouseLocation);
  }
  iv_mac_sync_hit_monitors();
  v->unhandledKey = NULL;
  v->unhandledKeyHandler = NULL;
  v->unhandledKeyContext = NULL;
  v->input = (iv_mac_input){0};
  [v removeFromSuperview];
}
