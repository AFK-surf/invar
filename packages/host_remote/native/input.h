#import <objc/message.h>

void ivr_window_drag(void) {
  if (current && current->dragRequest) *current->dragRequest = YES;
}

static void drag_window(NSWindow *window, NSEvent *event, BOOL previous) {
  if (!window) return;
  if (event.clickCount < 2 || !previous) {
    [window performWindowDragWithEvent:event];
    return;
  }
  // Match the native title bar action and the user's double-click preference.
  NSView *frameView = window.contentView.superview;
  SEL action = NSSelectorFromString(@"_handlePossibleDoubleClickWithModifiers:");
  if ([frameView respondsToSelector:action]) {
    ((BOOL (*)(id, SEL, NSUInteger))objc_msgSend)(frameView, action,
        event.modifierFlags & NSEventModifierFlagDeviceIndependentFlagsMask);
    return;
  }
  NSString *pref = [NSUserDefaults.standardUserDefaults stringForKey:@"AppleActionOnDoubleClick"];
  if ([pref isEqual:@"Minimize"]) [window performMiniaturize:nil];
  else if (![pref isEqual:@"None"]) [window performZoom:nil];
}

static int hit(void *ctx, double x, double y) {
  IVSurface *s = (__bridge IVSurface *)ctx;
  return !sink.hit || sink.hit(sink.context, s->wid, x, y);
}

static void text(void *ctx, int kind, const char *p, size_t n, int start, int count) {
  if (n > INT_MAX) return;
  IVSurface *saved = current;
  current = (__bridge IVSurface *)ctx;
  ivr_text(current->wid, kind, p, (int)n, start, count);
  current = saved;
}

static void cancel_primary(void *ctx) {
  IVSurface *saved = current;
  IVSurface *s = current = (__bridge IVSurface *)ctx;
  s->primaryDown = NO;
  ivr_pointer(s->wid, 3, -1, -1, 0);
  schedule(s);
  current = saved;
}

static void focus(void *ctx, int value) {
  IVSurface *saved = current;
  IVSurface *s = current = (__bridge IVSurface *)ctx;
  s->focused = value;
  if (!value) {
    for (NSNumber *code in s->held.allValues) ivr_outside(19, code.intValue, 0);
    if (s->held[@49]) ivr_outside(18, 0, 0);
    [s->held removeAllObjects];
    modifiers = 0;
  }
  int state = 0;
  for (IVSurface *p in surfaces.allValues) state |= ivr_window_state(p->wid) & 3;
  ivr_state(state);
  schedule(s);
  current = saved;
}

static int key_code(NSEvent *e) {
  static const int codes[128] = {
    [51] = 1, [117] = 2, [123] = 3, [124] = 4, [126] = 5, [125] = 6,
    [36] = 7, [76] = 7, [115] = 8, [119] = 9, [116] = 15, [121] = 16,
    [53] = 17, [48] = 18, [110] = 54, [49] = 1032
  };
  if (e.keyCode < 128 && codes[e.keyCode]) return codes[e.keyCode];
  NSString *chars = e.charactersIgnoringModifiers.lowercaseString;
  if (chars.length != 1) return 0;
  unichar c = [chars characterAtIndex:0];
  if (modifiers & 8) {
    if (c == 'a') return 12;
    if (c == 'c') return 13;
    if (c == 'x') return 14;
  }
  if (c >= NSF1FunctionKey && c <= NSF12FunctionKey) return 42 + c - NSF1FunctionKey;
  return c >= 32 && c < 0xf700 ? 1000 + c : 0;
}

// Cmd+V as the windowed host's paste_from: the clipboard's words go in as typed (text kind 8, one
// step to undo). Files or a picture are left to the app's shortcut: 0, the key goes on as any other.
static int paste(int id) {
  NSPasteboard *pb = NSPasteboard.generalPasteboard;
  if ([pb canReadObjectForClasses:@[NSURL.class] options:@{NSPasteboardURLReadingFileURLsOnlyKey: @YES}] ||
      [pb canReadItemWithDataConformingToTypes:@[NSPasteboardTypePNG, NSPasteboardTypeTIFF, @"public.image"]])
    return 0;
  NSData *words = [[pb stringForType:NSPasteboardTypeString] dataUsingEncoding:NSUTF8StringEncoding];
  if (words.length && words.length <= INT_MAX) ivr_text(id, 8, words.bytes, (int)words.length, 0, 0);
  return 1;
}

// The AppKit view keeps the cursor its own way: the app's cursor (hostapi::set_cursor) is for windowless hosts.
void ivr_cursor(int kind) { (void)kind; }

int ivr_clipboard_set(const char *p, int n) {
  NSString *words = n == 0 ? @"" : p && n > 0 ? [[NSString alloc] initWithBytes:p length:n encoding:NSUTF8StringEncoding] : nil;
  if (!words) return 0;
  NSPasteboard *pb = NSPasteboard.generalPasteboard;
  [pb clearContents];
  return [pb setString:words forType:NSPasteboardTypeString];
}

// Force Touch trackpad haptic (nothing without one); matches apple_device.h mb_host_haptic.
void ivr_haptic(int kind) {
  if (kind < 0 || kind > 7) return;
  NSHapticFeedbackPattern p = kind == 2 ? NSHapticFeedbackPatternAlignment
                              : (kind == 0 || kind == 3 || kind == 7) ? NSHapticFeedbackPatternLevelChange
                                                                      : NSHapticFeedbackPatternGeneric;
  if (NSThread.isMainThread) {
    [NSHapticFeedbackManager.defaultPerformer performFeedbackPattern:p
                                                     performanceTime:NSHapticFeedbackPerformanceTimeNow];
  } else {
    dispatch_async(dispatch_get_main_queue(), ^{
      [NSHapticFeedbackManager.defaultPerformer performFeedbackPattern:p
                                                       performanceTime:NSHapticFeedbackPerformanceTimeNow];
    });
  }
}

static int event(void *ctx, void *native, double x, double y) {
  IVSurface *saved = current;
  IVSurface *s = current = (__bridge IVSurface *)ctx;
  NSEvent *e = (__bridge NSEvent *)native;
  NSEventModifierFlags m = e.modifierFlags;
  modifiers = !!(m & NSEventModifierFlagShift) | (!!(m & NSEventModifierFlagControl) << 1) |
              (!!(m & NSEventModifierFlagOption) << 2) | (!!(m & NSEventModifierFlagCommand) << 3);
  double previous = event_ms;
  event_ms = e.timestamp * 1000;
  int handled = 1, id = s->wid;
  BOOL drag = NO, previousDrag = NO;
  switch (e.type) {
    case NSEventTypeMouseExited: ivr_pointer(id, 7, -1, -1, 0); break;
    case NSEventTypeMouseEntered:
    case NSEventTypeMouseMoved:
    case NSEventTypeLeftMouseDragged:
    case NSEventTypeRightMouseDragged:
    case NSEventTypeOtherMouseDragged: ivr_pointer(id, 1, x, y, 0); break;
    case NSEventTypeLeftMouseDown:
    case NSEventTypeLeftMouseUp:
    case NSEventTypeRightMouseDown:
    case NSEventTypeRightMouseUp:
    case NSEventTypeOtherMouseDown:
    case NSEventTypeOtherMouseUp: {
      int up = e.type == NSEventTypeLeftMouseUp || e.type == NSEventTypeRightMouseUp || e.type == NSEventTypeOtherMouseUp;
      int button = e.buttonNumber == 0 ? 0 : (int)e.buttonNumber + 1;
      if (e.type == NSEventTypeLeftMouseDown && !(m & NSEventModifierFlagControl)) s->primaryDown = YES;
      else if (e.type == NSEventTypeLeftMouseUp) s->primaryDown = NO;
      BOOL *savedRequest = s->dragRequest;
      s->dragRequest = e.type == NSEventTypeLeftMouseDown && !(m & NSEventModifierFlagControl) ? &drag : NULL;
      ivr_pointer(id, up ? 2 : 0, x, y, button);
      if (e.type == NSEventTypeLeftMouseDown) {
        previousDrag = s->lastDownDragged;
        s->lastDownDragged = drag;
      }
      s->dragRequest = savedRequest;
      break;
    }
    case NSEventTypeScrollWheel: {
      int phase = !e.hasPreciseScrollingDeltas ? 4 : e.momentumPhase ? 3 :
        e.phase & (NSEventPhaseEnded | NSEventPhaseCancelled) ? 2 :
        e.phase & (NSEventPhaseBegan | NSEventPhaseMayBegin) ? 5 : !!e.phase;
      double step = phase == 4 ? -40 : -1;
      ivr_wheel(id, x, y, step * e.scrollingDeltaX, step * e.scrollingDeltaY, phase | (modifiers << 4));
      break;
    }
    case NSEventTypeMagnify: ivr_wheel(id, x, y, 0, -100 * e.magnification, 1 | (18 << 4)); break;
    case NSEventTypeFlagsChanged: ivr_key(id, 0, modifiers); break;
    case NSEventTypeKeyDown: {
      if ((modifiers & 8) && [e.charactersIgnoringModifiers.lowercaseString isEqual:@"v"] && paste(id)) break;
      int code = key_code(e);
      if (!code) { handled = 0; break; }
      s->held[@(e.keyCode)] = @(code);
      if (code == 1032 && !e.isARepeat) ivr_outside(18, 0, 1);
      ivr_key(id, code, modifiers);
      break;
    }
    case NSEventTypeKeyUp: {
      int code = s->held[@(e.keyCode)].intValue;
      [s->held removeObjectForKey:@(e.keyCode)];
      if (code == 1032) ivr_outside(18, 0, 0);
      if (code) ivr_outside(19, code, modifiers);
      break;
    }
    default: handled = 0;
  }
  event_ms = previous;
  current = saved;
  // AppKit can spin a nested event loop. Finish dispatch before handing it the press.
  if (drag && s->view) {
    s->primaryDown = NO;
    iv_mac_clear_primary_capture(s->view, 0);
    drag_window(((__bridge NSView *)s->view).window, e, previousDrag);
  }
  return handled;
}

void ivr_ime(int on, double x, double y, double w, double h, const char *p, int n, int a, int b) {
  if (!current || !current->view) return;
  iv_mac_ime(current->view, on ? (p ?: "") : NULL, n, MAX(0, a), MAX(0, b - MAX(0, a)), x, y, w, h);
}
