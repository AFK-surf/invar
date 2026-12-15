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
- (void)insertText:(id)string replacementRange:(NSRange)r {
  int wid = view_wid(self);
  if (wid < 0) return;
  (void)r;
  NSString *s = [string isKindOfClass:[NSAttributedString class]] ? [string string] : (string ?: @"");
  self.imeHandled = YES;
  [self clearMarkedState];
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
  (void)r;
  NSString *s = [string isKindOfClass:[NSAttributedString class]] ? [string string] : (string ?: @"");
  self.imeHandled = YES;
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
    NSString *m = [self imeText];
    *actual = (r.location == NSNotFound || r.location > m.length)
        ? NSMakeRange(NSNotFound, 0)
        : NSIntersectionRange(r, NSMakeRange(0, m.length));
  }
  NSRect inWindow = [self convertRect:self.caretRect toView:nil];
  return [self.window convertRectToScreen:inWindow];
}
