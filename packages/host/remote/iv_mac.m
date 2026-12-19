#import <AppKit/AppKit.h>
#import <CoreText/CoreText.h>
#include "iv_mac.h"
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

@implementation IVInputView
- (BOOL)isFlipped { return YES; }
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
- (void)mouseMoved:(NSEvent *)event {
  if (![self ownsPoint:event.locationInWindow]) {
    [self leave:event];
    return;
  }
  hovered = YES;
  [self forwardEvent:event];
}
- (void)mouseEntered:(NSEvent *)event { [self mouseMoved:event]; }
- (void)mouseExited:(NSEvent *)event { [self leave:event]; }
static NSUInteger button_mask(NSEvent *event) {
  NSUInteger button = event.buttonNumber;
  return button < sizeof(NSUInteger) * 8 ? (NSUInteger)1 << button : 0;
}
- (void)beginCapture:(NSEvent *)event {
  captured |= button_mask(event);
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

iv_result iv_mac_attach(void *parent, const iv_mac_input *input, int flags, void **out) {
  NSView *container = (__bridge NSView *)parent;
  if (!container || !out || !input || input->struct_size < sizeof(*input)) return IV_INVALID;
  if (input->abi_version != IV_WIRE_V1) return IV_UNSUPPORTED;
  IVInputView *v = [[IVInputView alloc] initWithFrame:container.bounds];
  if (!v) return IV_NO_SPACE;
  v->input = *input;
  v->flags = mb_embed_flags_sanitize(flags);
  v.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
  [container addSubview:v];
  [v updateTrackingAreas];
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

void iv_mac_flags(void *view, int flags) {
  IVInputView *v = (__bridge IVInputView *)view;
  if (!v) return;
  int resign = mb_embed_should_resign_focus(v->flags, flags);
  v->flags = mb_embed_flags_sanitize(flags);
  if (resign && v.window.firstResponder == v) [v.window makeFirstResponder:nil];
  if (mb_embed_is_click_through(1, v->flags)) [v leave:nil];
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
  v->unhandledKey = NULL;
  v->unhandledKeyHandler = NULL;
  v->unhandledKeyContext = NULL;
  v->input = (iv_mac_input){0};
  [v removeFromSuperview];
}
