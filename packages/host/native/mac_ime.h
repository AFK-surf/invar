// What is done as a key writes words (AppKit's own fields hide the pointer till the mouse moves); nothing where the host
// that includes this says nothing of it.
#ifndef MB_KEY_WROTE_WORDS
#define MB_KEY_WROTE_WORDS() ((void)0)
#endif
// Called when insertText: clears active marked text (an IME commit); nothing where the host that includes this says
// nothing of it.
#ifndef MB_IME_COMMITTED
#define MB_IME_COMMITTED(win_num) ((void)0)
#endif
// Called when setMarkedText: sets or updates non-empty marked text; nothing where the host that includes this says
// nothing of it.
#ifndef MB_IME_MARKED
#define MB_IME_MARKED() ((void)0)
#endif
- (void)clearMarkedState {
  self.markedLen = 0;
  self.markedText = nil;
  self.markedSel = NSMakeRange(0, 0);
}
- (NSString *)imeText {
  NSString *m = self.mirror ?: @"";
  if (self.markedLen == 0 || self.markedText.length == 0) return m;
  NSUInteger at = MIN(self.sel.location, m.length);
  return [[[m substringToIndex:at] stringByAppendingString:self.markedText]
      stringByAppendingString:[m substringFromIndex:at]];
}
// AppKit counts the preedit in its UTF-16 offsets. The editor keeps it outside
// the committed text, so reconcile the two before changing the selection.
- (BOOL)prepareReplacement:(NSRange)r windowID:(int)wid {
  if (r.location == NSNotFound) return YES;
  NSUInteger n = self.mirror.length;
  NSUInteger start = r.location;
  NSUInteger total = n + self.markedLen;
  if (start > total || (!self.markedLen && r.length > n - start)) {
    // A late dictation revision can refer to words already taken by the app.
    BOOL wasMarked = self.markedLen != 0;
    [self clearMarkedState];
    if (wasMarked) send_text(wid, 1, @"", 0, 0);
    return NO;
  }
  NSUInteger end = start + MIN(r.length, total - start);
  if (self.markedLen) {
    NSRange mark = [self markedRange];
    if (NSEqualRanges(r, mark)) return YES;
    if (start < NSMaxRange(mark) && end > mark.location) {
      // Commit first to preserve any unselected part of the preedit.
      self.mirror = [self imeText];
      [self clearMarkedState];
      send_text(wid, 2, @"", 0, 0);
    } else {
      if (start >= NSMaxRange(mark)) {
        start -= mark.length;
        end -= mark.length;
      }
      [self clearMarkedState];
      send_text(wid, 1, @"", 0, 0);
    }
  }
  self.sel = NSMakeRange(start, end - start);
  send_text(wid, 3, @"", (int)start, (int)end);
  return YES;
}
- (void)insertText:(id)string replacementRange:(NSRange)r {
  int wid = view_wid(self);
  if (wid < 0) return;
  self.imeHandled = YES;
  MB_KEY_WROTE_WORDS();
  BOOL wasMarked = self.markedLen > 0;
  if (![self prepareReplacement:r windowID:wid]) {
    if (wasMarked) MB_IME_COMMITTED(NSApp.currentEvent ? NSApp.currentEvent.windowNumber : 0);
    return;
  }
  NSString *s = [string isKindOfClass:[NSAttributedString class]] ? [string string] : (string ?: @"");
  [self clearMarkedState];
  if (wasMarked) MB_IME_COMMITTED(NSApp.currentEvent ? NSApp.currentEvent.windowNumber : 0);
  NSString *m = self.mirror ?: @"";
  NSUInteger start = MIN(self.sel.location, m.length);
  NSUInteger end = MIN(start + self.sel.length, m.length);
  self.mirror = [[[m substringToIndex:start] stringByAppendingString:s]
      stringByAppendingString:[m substringFromIndex:end]];
  self.sel = NSMakeRange(start + s.length, 0);
  send_text(wid, 0, s, 0, 0);
}
- (void)setMarkedText:(id)string selectedRange:(NSRange)sel replacementRange:(NSRange)r {
  int wid = view_wid(self);
  if (wid < 0) return;
  self.imeHandled = YES;
  MB_KEY_WROTE_WORDS();
  if (![self prepareReplacement:r windowID:wid]) return;
  NSString *s = [string isKindOfClass:[NSAttributedString class]] ? [string string] : (string ?: @"");
  if (s.length == 0) {
    [self clearMarkedState];
    send_text(wid, 1, @"", 0, 0);
  } else {
    if (self.sel.length > 0) {
      NSString *m = self.mirror ?: @"";
      NSUInteger start = MIN(self.sel.location, m.length);
      NSUInteger end = MIN(start + self.sel.length, m.length);
      self.mirror = [[m substringToIndex:start] stringByAppendingString:[m substringFromIndex:end]];
      self.sel = NSMakeRange(start, 0);
    }
    NSUInteger loc = sel.location == NSNotFound ? s.length : MIN(sel.location, s.length);
    NSUInteger len = MIN(sel.length, s.length - loc);
    self.markedText = s;
    self.markedLen = s.length;
    self.markedSel = NSMakeRange(loc, len);
    send_text(wid, 1, s, (int)loc, (int)len);
    MB_IME_MARKED();
  }
}
- (void)unmarkText {
  int wid = view_wid(self);
  if (wid < 0) return;
  self.imeHandled = YES;
  if (self.markedLen > 0 && self.markedText.length > 0) {
    NSString *t = self.markedText;
    [self clearMarkedState];
    [self insertText:t replacementRange:NSMakeRange(NSNotFound, 0)];
  } else {
    [self clearMarkedState];
    send_text(wid, 2, @"", 0, 0);
  }
}
- (BOOL)hasMarkedText { return self.markedLen > 0; }
- (NSRange)markedRange {
  if (self.markedLen == 0) return NSMakeRange(NSNotFound, 0);
  NSUInteger base = MIN(self.sel.location, (self.mirror ?: @"").length);
  return NSMakeRange(base, self.markedLen);
}
- (NSRange)selectedRange {
  NSUInteger mirrorLen = (self.mirror ?: @"").length;
  NSUInteger base = MIN(self.sel.location, mirrorLen);
  if (self.markedLen > 0) {
    NSUInteger loc = MIN(self.markedSel.location, self.markedLen);
    NSUInteger len = MIN(self.markedSel.length, self.markedLen - loc);
    return NSMakeRange(base + loc, len);
  }
  NSUInteger len = MIN(self.sel.length, mirrorLen - base);
  return NSMakeRange(base, len);
}
- (NSArray<NSAttributedStringKey> *)validAttributesForMarkedText { return @[]; }
- (NSAttributedString *)attributedSubstringForProposedRange:(NSRange)r actualRange:(NSRangePointer)actual {
  NSString *m = [self imeText];
  if (r.location == NSNotFound || r.location > m.length) {
    if (actual) *actual = NSMakeRange(NSNotFound, 0);
    return nil;
  }
  NSRange clipped = NSIntersectionRange(r, NSMakeRange(0, m.length));
  if (actual) *actual = clipped;
  return [[NSAttributedString alloc] initWithString:[m substringWithRange:clipped]];
}
- (NSUInteger)characterIndexForPoint:(NSPoint)p { return NSNotFound; }
- (NSRect)firstRectForCharacterRange:(NSRange)r actualRange:(NSRangePointer)actual {
  if (actual) {
    NSUInteger n = [self imeText].length;
    if (r.location == NSNotFound) r = self.markedLen ? self.markedRange : self.selectedRange;
    *actual = r.location > n ? NSMakeRange(NSNotFound, 0)
                             : NSMakeRange(r.location, MIN(r.length, n - r.location));
  }
  NSWindow *window = self.window;
  if (!window) return NSZeroRect;
  NSRect bounds = self.bounds, caret = self.caretRect;
  CGFloat w = fmax(1, fmin(NSWidth(caret), NSWidth(bounds)));
  CGFloat h = fmax(1, fmin(NSHeight(caret), NSHeight(bounds)));
  CGFloat x = fmax(NSMinX(bounds), fmin(NSMinX(caret), NSMaxX(bounds) - w));
  CGFloat y = fmax(NSMinY(bounds), fmin(NSMinY(caret), NSMaxY(bounds) - h));
  return [window convertRectToScreen:[self convertRect:NSMakeRect(x, y, w, h) toView:nil]];
}
- (NSInteger)windowLevel {
  NSWindow *w = self.window;
  return w ? w.level : NSNormalWindowLevel;
}
