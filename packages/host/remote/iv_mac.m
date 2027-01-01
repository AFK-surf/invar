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
  __weak NSWindow *lastWindow;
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

static void iv_mac_recompute_window_ignores(NSWindow *w, NSPoint screenPt);

@implementation IVInputView
- (BOOL)isFlipped { return YES; }
- (void)viewWillMoveToWindow:(NSWindow *)newWindow {
  if (!lastWindow && self.window) lastWindow = self.window;
  [super viewWillMoveToWindow:newWindow];
}
- (void)viewDidMoveToWindow {
  [super viewDidMoveToWindow];
  NSWindow *oldWin = lastWindow;
  NSWindow *curWin = self.window;
  lastWindow = curWin;
  if (oldWin && oldWin != curWin) {
    iv_mac_recompute_window_ignores(oldWin, NSEvent.mouseLocation);
  }
  if (curWin) {
    iv_mac_recompute_window_ignores(curWin, NSEvent.mouseLocation);
  }
}
- (void)viewDidHide {
  [super viewDidHide];
  hitDragActive = NO;
  passiveHovered = NO;
  if (self.window) iv_mac_recompute_window_ignores(self.window, NSEvent.mouseLocation);
}
- (void)viewDidUnhide {
  [super viewDidUnhide];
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
- (BOOL)forwardEvent:(NSEvent *)event {
  NSPoint p = [self convertPoint:event.locationInWindow fromView:nil];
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
  if (self.acceptsFirstResponder) [self.window makeFirstResponder:self];
  else [NSApp preventWindowOrdering];
  [self beginCapture:event];
}
- (void)mouseDragged:(NSEvent *)event { [self forwardEvent:event]; }
- (void)mouseUp:(NSEvent *)event {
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

iv_result iv_mac_attach(void *parent, const iv_mac_input *input, int flags, void **out) {
  NSView *container = (__bridge NSView *)parent;
  if (!container || !out || !input || input->struct_size < sizeof(*input)) return IV_INVALID;
  if (input->abi_version != IV_WIRE_V1) return IV_UNSUPPORTED;
  IVInputView *v = [[IVInputView alloc] initWithFrame:container.bounds];
  if (!v) return IV_NO_SPACE;
  v->input = *input;
  v->flags = mb_embed_flags_sanitize(flags);
  v.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
  if (!iv_all_views) iv_all_views = [NSHashTable weakObjectsHashTable];
  [iv_all_views addObject:v];
  [container addSubview:v];
  [v updateTrackingAreas];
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

static BOOL iv_mac_window_is_overlay_frame(NSWindow *w) {
  if (!w || w.isOpaque) return NO;
  // NSWindowStyleMaskBorderless is 0, so mask off only the non-activating/full-size overlay bits.
  return (w.styleMask & ~(NSWindowStyleMaskNonactivatingPanel | NSWindowStyleMaskFullSizeContentView)) ==
         NSWindowStyleMaskBorderless;
}

static BOOL iv_mac_window_is_pure_overlay(NSWindow *w) {
  if (!iv_mac_window_is_overlay_frame(w)) return NO;
  NSView *content = w.contentView;
  if (!content || content.isHidden) return NO;
  return iv_mac_view_is_input_container(content);
}

static BOOL iv_mac_view_in_window_tree(NSView *v, NSWindow *w) {
  NSView *content = w ? w.contentView : nil;
  return v && content && [v isDescendantOf:content];
}

static BOOL iv_mac_view_is_hidden_in_tree(NSView *v) {
  for (NSView *cur = v; cur; cur = cur.superview) {
    if (cur.isHidden) return YES;
  }
  return NO;
}

static void iv_mac_recompute_window_ignores(NSWindow *w, NSPoint screenPt) {
  if (!w) return;
  BOOL anyVisibleHit = NO;
  BOOL anyExplicitWindowOwner = NO;
  BOOL allWantIgnore = YES;
  if (iv_hit_views) {
    for (IVInputView *v in [iv_hit_views copy]) {
      if (!v->hitRects.active || !iv_mac_view_in_window_tree(v, w)) continue;
      if (iv_mac_view_is_hidden_in_tree(v)) continue;
      anyVisibleHit = YES;
      if (mb_embed_owns_window_click_through(1, v->flags)) {
        anyExplicitWindowOwner = YES;
      }
      if (v.window != w || !iv_mac_view_wants_ignore(v, screenPt, NULL, NULL)) {
        allWantIgnore = NO;
      }
    }
  }
  BOOL allowWindowClickThrough =
      anyVisibleHit && iv_mac_window_is_overlay_frame(w) &&
      (anyExplicitWindowOwner || iv_mac_window_is_pure_overlay(w));
  if (!allowWindowClickThrough) {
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
  // If any visible non-hit-rect, non-click-through sibling IVInputView is currently in w.contentView,
  // or a hit-rect sibling in w.contentView still has a stale window pointer during AppKit reparenting,
  // keep the window clickable (fail-open until AppKit finishes assigning window pointers).
  if (allWantIgnore && iv_all_views) {
    for (IVInputView *sib in iv_all_views.allObjects) {
      if (!iv_mac_view_in_window_tree(sib, w) || iv_mac_view_is_hidden_in_tree(sib)) continue;
      if (!sib->hitRects.active && !mb_embed_is_click_through(1, sib->flags)) {
        allWantIgnore = NO;
        break;
      }
      if (sib->hitRects.active && sib.window != w) {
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
  if (iv_mac_view_is_hidden_in_tree(v) || !iv_mac_view_in_window_tree(v, w)) return;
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

static void iv_mac_recompute_saved_windows(NSWindow *skipWin, NSPoint screenPt) {
  if (!iv_hit_saved_ignores || iv_hit_saved_ignores.count == 0) return;
  for (NSWindow *w in iv_hit_saved_ignores.keyEnumerator.allObjects) {
    if (w != skipWin) iv_mac_recompute_window_ignores(w, screenPt);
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
    if (wasActive) {
      NSWindow *w = v.window ?: v->lastWindow;
      if (w) iv_mac_recompute_window_ignores(w, NSEvent.mouseLocation);
      iv_mac_recompute_saved_windows(w, NSEvent.mouseLocation);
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
  NSWindow *w = v.window ?: v->lastWindow;
  if (iv_all_views) [iv_all_views removeObject:v];
  if (iv_hit_views) [iv_hit_views removeObjectIdenticalTo:v];
  mb_hit_rects_free(&v->hitRects);
  v->hitDragActive = NO;
  v->passiveHovered = NO;
  v->unhandledKey = NULL;
  v->unhandledKeyHandler = NULL;
  v->unhandledKeyContext = NULL;
  v->input = (iv_mac_input){0};
  [v removeFromSuperview];
  v->lastWindow = nil;
  if (w) iv_mac_recompute_window_ignores(w, NSEvent.mouseLocation);
  iv_mac_recompute_saved_windows(w, NSEvent.mouseLocation);
  iv_mac_sync_hit_monitors();
}
