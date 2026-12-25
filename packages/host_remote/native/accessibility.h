#include "../../host/native/apple_a11y.h"

// The tree is made on the first query, at once, from what the surface last laid out. It then follows each frame while
// something reads it: a query in the last 10 s, VoiceOver, or the keyboard focus in a surface that was asked. Otherwise
// frames tell nothing, the elements stay as they were, and the next query brings them up to date before it is answered.
static const double kAxIdleMs = 10000;
extern int ivr_ax_now(int);

static void ask(IVSurface *s) {
  // AppKit reads the elements it is told of: a surface's own, as it tells them, are not a client's reads.
  if (!s || !s->host || s->ax_telling) return;
  s->ax_last_query_ms = ivr_now();
  if (!s->nodes) {
    s->nodes = [NSMutableDictionary new];
    s->elements = [NSMutableDictionary new];
  }
  if (s->ax_fresh) return;
  if (s->painted && !current && !ticking) {
    current = s;
    s->ax_refreshing = YES;
    s->ax_fresh = ivr_ax_now(s->wid) != 0;
    s->ax_refreshing = NO;
    current = nil;
  }
  if (!s->ax_fresh) schedule(s);
}

static id ax_holder(IVSurface *s) { return mb_a11y_holder((__bridge NSView *)s->view); }

@interface IVElement : NSAccessibilityElement
@property(nonatomic, weak) IVSurface *surface;
@property(nonatomic) int widget;
@property(nonatomic, strong) NSArray<NSString *> *fields;
@property(nonatomic, copy) NSString *verbs;
@property(nonatomic) NSRect local;
@property(nonatomic, copy) NSString *flags, *roleKey, *storedLabel, *storedValue;
@property(nonatomic, strong) NSNumber *rangeValue;
@property(nonatomic) BOOL staticText;
// What is selected, where it is told with this element. The location is NSNotFound where it is not known.
@property(nonatomic, copy) NSString *selectedWords;
@property(nonatomic) NSRange selectedRange;
@end

// The refresh a query causes can remove the element it is asked of.
static IVSurface *queried(IVElement *e) {
  ask(e.surface);
  return e.surface;
}

@implementation IVElement
- (NSAccessibilityRole)accessibilityRole {
  queried(self);
  return super.accessibilityRole;
}
- (NSString *)accessibilityLabel {
  queried(self);
  return super.accessibilityLabel;
}
- (NSArray *)accessibilityChildren {
  return queried(self) ? super.accessibilityChildren : @[];
}
- (id)accessibilityParent {
  IVSurface *s = queried(self);
  if (!s) return nil;
  id parent = super.accessibilityParent;
  return parent == (__bridge id)s->view ? ax_holder(s) : parent;
}
- (NSRect)accessibilityFrame {
  IVSurface *s = queried(self);
  if (!s || !s->view) return NSZeroRect;
  NSView *v = (__bridge NSView *)s->view;
  return v.window ? [v.window convertRectToScreen:[v convertRect:self.local toView:nil]] : self.local;
}
- (BOOL)isAccessibilityFocused {
  IVSurface *s = queried(self);
  return s != nil && s->focused && s->focus == self;
}
- (BOOL)isAccessibilitySelected { return queried(self) && [self.flags containsString:@"s"]; }
- (BOOL)isAccessibilityExpanded { return queried(self) && [self.flags containsString:@"E"]; }
- (id)accessibilityValue {
  if (!queried(self)) return nil;
  if ([self.flags containsString:@"c"])
    return @([self.flags containsString:@"C"] ? 1 : [self.flags containsString:@"M"] ? 2 : 0);
  if ([self.roleKey isEqual:@"Radio"] || [self.roleKey isEqual:@"Tab"]) return @(self.isAccessibilitySelected ? 1 : 0);
  if (self.rangeValue) return self.rangeValue;
  if (self.staticText)
    return self.storedLabel.length ? self.storedLabel : self.storedValue;
  return self.storedValue.length ? self.storedValue : nil;
}
// Its words, as its value has them: a field's are what is typed in it, none where it is empty, never its label.
- (NSInteger)wordCount {
  NSString *words = self.staticText ? (self.storedLabel.length ? self.storedLabel : self.storedValue) : self.storedValue;
  // A secret field tells where in it, not its words.
  NSRange at = self.selectedRange;
  return (NSInteger)MAX(words.length, at.location == NSNotFound ? self.selectedWords.length : NSMaxRange(at));
}
- (NSString *)accessibilitySelectedText { return queried(self) ? self.selectedWords : nil; }
- (NSRange)accessibilitySelectedTextRange {
  return queried(self) && self.selectedWords ? self.selectedRange : NSMakeRange(NSNotFound, 0);
}
- (NSArray<NSValue *> *)accessibilitySelectedTextRanges {
  return queried(self) && self.selectedWords && self.selectedRange.location != NSNotFound
             ? @[ [NSValue valueWithRange:self.selectedRange] ] : nil;
}
- (NSInteger)accessibilityNumberOfCharacters {
  return queried(self) && self.selectedWords ? self.wordCount : 0;
}
- (BOOL)isAccessibilitySelectorAllowed:(SEL)sel {
  IVSurface *s = queried(self);
  if (!s || !s->host) return NO;
  if (sel == @selector(accessibilityPerformPress)) return [self.verbs containsString:@"a"];
  if (sel == @selector(accessibilityPerformIncrement)) return [self.verbs containsString:@"i"];
  if (sel == @selector(accessibilityPerformDecrement)) return [self.verbs containsString:@"d"];
  if (sel == @selector(accessibilityPerformCancel)) return [self.verbs containsString:@"x"];
  if (sel == @selector(setAccessibilityValue:)) return [self.verbs containsString:@"t"];
  if (sel == @selector(setAccessibilityFocused:)) return [self.verbs containsString:@"f"];
  if (sel == @selector(setAccessibilityExpanded:))
    return [self.verbs containsString:@"e"] || [self.verbs containsString:@"c"];
  if (sel == @selector(accessibilitySelectedText) || sel == @selector(accessibilityNumberOfCharacters))
    return self.selectedWords != nil;
  // How far a field is scrolled is not told: which of its words show is not known.
  if (sel == @selector(accessibilityVisibleCharacterRange)) return NO;
  // An unknown place is no range, never an empty one.
  if (sel == @selector(accessibilitySelectedTextRange) || sel == @selector(accessibilitySelectedTextRanges))
    return self.selectedWords && self.selectedRange.location != NSNotFound;
  return [super isAccessibilitySelectorAllowed:sel];
}
- (BOOL)send:(NSString *)verb code:(NSString *)code text:(NSString *)text {
  IVSurface *s = queried(self);
  if (!s || !s->host || !self.widget || ![self.verbs containsString:code] || !self.accessibilityEnabled) return NO;
  NSMutableDictionary *m = [@{@"id": @(self.widget), @"action": verb} mutableCopy];
  if (s->wid > 0) m[@"wid"] = @(s->wid);
  if (text) m[@"text"] = text;
  NSData *data = [NSJSONSerialization dataWithJSONObject:m options:0 error:NULL];
  if (!data) return NO;
  if (!s->actions) s->actions = [NSMutableArray new];
  [s->actions addObject:[[NSString alloc] initWithData:data encoding:NSUTF8StringEncoding]];
  schedule(s);
  return YES;
}
- (BOOL)accessibilityPerformPress { return [self send:@"activate" code:@"a" text:nil]; }
- (BOOL)accessibilityPerformIncrement { return [self send:@"increment" code:@"i" text:nil]; }
- (BOOL)accessibilityPerformDecrement { return [self send:@"decrement" code:@"d" text:nil]; }
- (BOOL)accessibilityPerformCancel { return [self send:@"dismiss" code:@"x" text:nil]; }
- (void)setAccessibilityValue:(id)v {
  if ([v isKindOfClass:NSString.class]) [self send:@"set_text" code:@"t" text:v];
}
- (void)setAccessibilityFocused:(BOOL)f {
  if (!f || ![self send:@"focus" code:@"f" text:nil]) return;
  // Asked for by the client: a widget holds the keyboard only while its surface does.
  IVSurface *s = self.surface;
  NSView *v = s ? (__bridge NSView *)s->view : nil;
  if (!s->focused) [v.window makeFirstResponder:v];
}
- (void)setAccessibilityExpanded:(BOOL)e {
  if (e == self.isAccessibilityExpanded) return;
  NSString *code = e ? @"e" : @"c";
  if ([self.verbs containsString:code]) [self send:(e ? @"expand" : @"collapse") code:code text:nil];
  else [self accessibilityPerformPress];
}
@end

static void *ax_children(void *ctx) {
  IVSurface *s = (__bridge IVSurface *)ctx;
  ask(s);
  return (__bridge void *)(s->children ?: @[]);
}
static void *ax_focus(void *ctx) {
  IVSurface *s = (__bridge IVSurface *)ctx;
  ask(s);
  // Words selected outside the focused widget are read from the element told with them.
  IVElement *selected = s->ax_selected ? s->elements[s->ax_selected] : nil;
  id e = selected.selectedWords.length ? selected : s->focus;
  return (__bridge void *)(e ?: ax_holder(s));
}
// Later children are drawn in front, and a child can reach outside its parent. Frames are clipped already.
static id find_element(NSArray *children, NSPoint p) {
  for (IVElement *e in children.reverseObjectEnumerator) {
    id found = find_element(e.accessibilityChildren, p);
    if (found) return found;
    if (NSPointInRect(p, e.accessibilityFrame)) return e;
  }
  return nil;
}
static void *ax_hit(void *ctx, double x, double y) {
  IVSurface *s = (__bridge IVSurface *)ctx;
  ask(s);
  return (__bridge void *)(find_element(s->children, NSMakePoint(x, y)) ?: ax_holder(s));
}

int ivr_ax_enabled(void) {
  IVSurface *s = current;
  if (!s || !s->nodes) return 0;
  if (s->actions.count || s->focused || ivr_now() - s->ax_last_query_ms <= kAxIdleMs ||
      NSWorkspace.sharedWorkspace.isVoiceOverEnabled) return 1;
  s->ax_fresh = NO;
  return 0;
}
int ivr_ax_count(void) { return current ? (int)current->actions.count : 0; }
const char *ivr_ax_next(void) {
  if (!ivr_ax_count()) return NULL;
  static NSString *message;
  message = current->actions.firstObject;
  [current->actions removeObjectAtIndex:0];
  return message.UTF8String;
}

static BOOL same_layout(NSArray<NSString *> *a, NSArray<NSString *> *b) {
  if (!a || ![a[2] isEqual:b[2]] || [a[3] containsString:@"v"] != [b[3] containsString:@"v"]) return NO;
  for (int i = 4; i <= 7; i++) if (![a[i] isEqual:b[i]]) return NO;
  NSString *clip = a.count > 19 ? a[19] : @"";
  return [a[16] isEqual:b[16]] && [clip isEqual:b.count > 19 ? b[19] : @""];
}

static void update_fields(IVElement *e, NSArray<NSString *> *a, NSArray<NSString *> *prev) {
  if (![prev[3] isEqual:a[3]]) {
    e.flags = a[3];
    e.accessibilityEnabled = ![a[3] containsString:@"d"];
  }
  if (![prev[8] isEqual:a[8]] || ![prev[2] isEqual:a[2]]) {
    e.storedLabel = mb_a11y_unescape(a[8]);
    e.accessibilityLabel = e.staticText ? nil : e.storedLabel;
  }
  // The public value setter queues a guest edit.
  if (![prev[9] isEqual:a[9]]) e.storedValue = mb_a11y_unescape(a[9]);
  if (![prev[10] isEqual:a[10]]) e.accessibilityHelp = mb_a11y_unescape(a[10]);
  if (![prev[11] isEqual:a[11]] || ![prev[12] isEqual:a[12]] || ![prev[13] isEqual:a[13]]) {
    e.rangeValue = a[12].length ? @(a[12].doubleValue) : nil;
    e.accessibilityMinValue = e.rangeValue ? @(a[11].doubleValue) : nil;
    e.accessibilityMaxValue = e.rangeValue ? @(a[13].doubleValue) : nil;
  }
  if (![prev[9] isEqual:a[9]] || ![prev[12] isEqual:a[12]])
    e.accessibilityValueDescription = e.rangeValue && e.storedValue.length ? e.storedValue : nil;
  if (![prev[14] isEqual:a[14]]) e.verbs = a[14];
  if (![prev[15] isEqual:a[15]]) e.widget = a[15].intValue;
  if (a.count > 24) {
    NSArray<NSString *> *at = [a[23] componentsSeparatedByString:@","];
    e.selectedRange = at.count == 2 ? NSMakeRange(MAX(0, at[0].intValue), MAX(0, at[1].intValue))
                                    : NSMakeRange(NSNotFound, 0);
    e.selectedWords = mb_a11y_unescape(a[24]);
  } else e.selectedWords = nil;
  e.fields = a;
}

static BOOL same_field(NSArray<NSString *> *a, NSArray<NSString *> *b, NSUInteger i) {
  return [a.count > i ? a[i] : @"" isEqual:b.count > i ? b[i] : @""];
}

// `moved`: an element that was already there shows elsewhere.
static NSArray *elements(IVSurface *s, NSNumber *key, id parent, NSPoint origin, NSRect clip,
                         NSMutableSet *live, BOOL *moved) {
  NSArray<NSString *> *a = s->nodes[key];
  if (!a || [live containsObject:key]) return @[];
  [live addObject:key];
  NSRect r = NSMakeRect(origin.x + a[4].doubleValue, origin.y + a[5].doubleValue,
                        a[6].doubleValue, a[7].doubleValue);
  IVElement *e = nil;
  if (key.intValue && ![a[3] containsString:@"v"]) {
    NSRect shown = NSIntersectionRect(clip, r);
    e = s->elements[key];
    if (e && !NSEqualRects(e.local, shown)) *moved = YES;
    if (!e) e = [IVElement new];
    s->elements[key] = e;
    e.surface = s;
    e.local = shown;
    e.accessibilityParent = parent;
    NSAccessibilityRole role = mb_a11y_role(a[2]);
    e.accessibilityRole = role;
    e.staticText = [role isEqual:NSAccessibilityStaticTextRole];
    e.accessibilitySubrole = mb_a11y_subrole(a[2]);
    e.roleKey = a[2];
    if (e.fields != a) update_fields(e, a, e.fields);
  }
  if (a.count > 19 && a[19].length) {
    NSArray<NSString *> *c = [a[19] componentsSeparatedByString:@","];
    if (c.count == 4) clip = NSIntersectionRect(clip, NSMakeRect(c[0].doubleValue, c[1].doubleValue,
                                                                  c[2].doubleValue, c[3].doubleValue));
  } else if ([a[2] isEqual:@"ScrollArea"]) clip = NSIntersectionRect(clip, r);
  NSMutableArray *kids = [NSMutableArray new];
  for (NSString *child in [a[16] componentsSeparatedByString:@","]) if (child.length)
    [kids addObjectsFromArray:elements(s, @(child.intValue), e ?: parent, r.origin, clip, live, moved)];
  if (!e) return kids;
  e.accessibilityChildren = kids;
  return @[e];
}

// What a client reads of an element that is told as it changes: its title, and its value with its words for it.
static NSArray *exposed(IVElement *e) {
  id none = NSNull.null;
  return @[e.accessibilityLabel ?: none, e.accessibilityValue ?: none, e.accessibilityValueDescription ?: none];
}

static void post(id e, NSAccessibilityNotificationName what) {
  if (e) NSAccessibilityPostNotification(e, what);
}

void ivr_ax_tree(const char *p, int n) {
  IVSurface *s = current;
  if (!s || !s->nodes) return;
  NSString *update = [[NSString alloc] initWithBytes:p length:n encoding:NSUTF8StringEncoding];
  int focused = 0;
  NSView *v = (__bridge NSView *)s->view;
  BOOL first = !s->children, moved = NO;
  BOOL rebuild = first || !NSEqualRects(s->ax_bounds, v.bounds);
  NSMutableDictionary<NSNumber *, NSArray *> *was = [NSMutableDictionary new];
  NSMutableArray<NSNumber *> *told = [NSMutableArray new], *stated = [NSMutableArray new], *selected = [NSMutableArray new];
  NSDictionary<NSNumber *, NSArray<NSString *> *> *before = s->nodes;
  id was_focus = s->focus;
  s->ax_telling = YES;
  for (NSString *line in [update componentsSeparatedByString:@"\n"]) {
    NSArray<NSString *> *a = [line componentsSeparatedByString:@"\x1f"];
    if (a.count >= 3 && [a[0] isEqual:@"T"]) {
      if (a[1].intValue) {
        // Told whole again: what is new is still told by what each node was.
        rebuild = YES;
        s->nodes = [NSMutableDictionary new];
        s->ax_selected = nil;
      }
      focused = a[2].intValue;
    } else if (a.count >= 17 && [a[0] isEqual:@"N"]) {
      NSNumber *key = @(a[1].intValue);
      NSArray<NSString *> *prev = before[key];
      if (a.count > 24) s->ax_selected = key;
      else if ([s->ax_selected isEqual:key]) s->ax_selected = nil;
      if ([prev isEqual:a]) {
        s->nodes[key] = prev;
        continue;
      }
      if (!same_layout(prev, a)) rebuild = YES;
      if (!prev || ![prev[16] isEqual:a[16]] || [prev[3] containsString:@"v"] != [a[3] containsString:@"v"]) moved = YES;
      IVElement *e = s->elements[key];
      if (prev && e && !was[key]) {
        was[key] = exposed(e);
        [told addObject:key];
      }
      if (prev && (![prev[3] isEqual:a[3]] || !same_field(prev, a, 18))) [stated addObject:key];
      if (!same_field(prev, a, 23) || !same_field(prev, a, 24)) [selected addObject:key];
      s->nodes[key] = a;
      if (!rebuild && e) update_fields(e, a, prev);
    }
  }
  if (rebuild) {
    NSMutableSet *live = [NSMutableSet new];
    s->ax_bounds = v.bounds;
    s->children = elements(s, @0, v, NSZeroPoint, s->ax_bounds, live, &moved);
    for (NSNumber *key in s->nodes.allKeys) if (![live containsObject:key]) [s->nodes removeObjectForKey:key];
    for (NSNumber *key in s->elements.allKeys) {
      if (![live containsObject:key] || [s->nodes[key][3] containsString:@"v"]) {
        s->elements[key].surface = nil;
        [s->elements removeObjectForKey:key];
      }
    }
  }
  // Only exposed elements survive pruning. A removed or virtual descendant cannot take focus.
  s->focus = nil;
  if (focused > 0) {
    NSArray<NSString *> *a = s->nodes[@(focused)];
    int ad = a.count > 18 ? a[18].intValue : 0;
    s->focus = (ad > 0 ? s->elements[@(ad)] : nil) ?: s->elements[@(focused)];
  }
  s->ax_fresh = YES;
  // The query that made or refreshed the tree is answered from it. What changed with nothing reading it is one change
  // of layout, not one of each element.
  if (!first) {
    if (!s->ax_refreshing) {
      for (NSNumber *key in told) {
        IVElement *e = s->elements[key];
        if (!e) continue;
        NSArray *old = was[key], *new = exposed(e);
        if (![old[0] isEqual:new[0]]) post(e, NSAccessibilityTitleChangedNotification);
        if (![old[1] isEqual:new[1]] || ![old[2] isEqual:new[2]] || [stated containsObject:key])
          post(e, NSAccessibilityValueChangedNotification);
      }
    }
    // The element that lost the selection first, then the one that has it.
    for (NSNumber *key in selected) if (s->nodes[key].count <= 24) post(s->elements[key], NSAccessibilitySelectedTextChangedNotification);
    for (NSNumber *key in selected) if (s->nodes[key].count > 24) post(s->elements[key], NSAccessibilitySelectedTextChangedNotification);
  }
  // An ignored view posts nothing. A first tree told by a frame follows a query that was answered without it.
  if (first ? !s->ax_refreshing : moved) post(ax_holder(s), NSAccessibilityLayoutChangedNotification);
  if (s->focused && s->focus != was_focus) post(s->focus ?: ax_holder(s), NSAccessibilityFocusedUIElementChangedNotification);
  s->ax_telling = NO;
}
