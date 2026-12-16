@interface IVElement : NSAccessibilityElement
@property(nonatomic, weak) IVSurface *surface;
@property(nonatomic) int widget;
@property(nonatomic, copy) NSString *verbs;
@property(nonatomic) NSRect local;
@property(nonatomic, copy) NSString *flags, *roleKey, *storedLabel, *storedValue;
@property(nonatomic, strong) NSNumber *rangeValue;
@end

@implementation IVElement
- (NSRect)accessibilityFrame {
  IVSurface *s = self.surface;
  if (!s || !s->view) return NSZeroRect;
  NSView *v = (__bridge NSView *)s->view;
  return v.window ? [v.window convertRectToScreen:[v convertRect:self.local toView:nil]] : self.local;
}
- (BOOL)isAccessibilityFocused {
  IVSurface *s = self.surface;
  return s != nil && s->focus == self;
}
- (BOOL)isAccessibilitySelected { return self.surface && [self.flags containsString:@"s"]; }
- (BOOL)isAccessibilityExpanded { return self.surface && [self.flags containsString:@"E"]; }
- (id)accessibilityValue {
  if (!self.surface) return nil;
  if ([self.flags containsString:@"c"])
    return @([self.flags containsString:@"C"] ? 1 : [self.flags containsString:@"M"] ? 2 : 0);
  if ([self.roleKey isEqual:@"Radio"] || [self.roleKey isEqual:@"Tab"]) return @(self.isAccessibilitySelected ? 1 : 0);
  if (self.rangeValue) return self.rangeValue;
  if ([self.accessibilityRole isEqual:NSAccessibilityStaticTextRole])
    return self.storedLabel.length ? self.storedLabel : self.storedValue;
  return self.storedValue.length ? self.storedValue : nil;
}
- (BOOL)isAccessibilitySelectorAllowed:(SEL)sel {
  IVSurface *s = self.surface;
  if (!s || !s->host) return NO;
  if (sel == @selector(accessibilityPerformPress)) return [self.verbs containsString:@"a"];
  if (sel == @selector(accessibilityPerformIncrement)) return [self.verbs containsString:@"i"];
  if (sel == @selector(accessibilityPerformDecrement)) return [self.verbs containsString:@"d"];
  if (sel == @selector(accessibilityPerformCancel)) return [self.verbs containsString:@"x"];
  if (sel == @selector(setAccessibilityValue:)) return [self.verbs containsString:@"t"];
  if (sel == @selector(setAccessibilityFocused:)) return [self.verbs containsString:@"f"];
  if (sel == @selector(setAccessibilityExpanded:))
    return [self.verbs containsString:@"e"] || [self.verbs containsString:@"c"];
  return [super isAccessibilitySelectorAllowed:sel];
}
- (BOOL)send:(NSString *)verb code:(NSString *)code text:(NSString *)text {
  IVSurface *s = self.surface;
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
  if (f) [self send:@"focus" code:@"f" text:nil];
}
- (void)setAccessibilityExpanded:(BOOL)e {
  if (e == self.isAccessibilityExpanded) return;
  NSString *code = e ? @"e" : @"c";
  if ([self.verbs containsString:code]) [self send:(e ? @"expand" : @"collapse") code:code text:nil];
  else [self accessibilityPerformPress];
}
@end

static void ask(IVSurface *s) {
  if (!s->nodes) {
    s->nodes = [NSMutableDictionary new];
    s->elements = [NSMutableDictionary new];
    schedule(s);
  }
}
static void *ax_children(void *ctx) {
  IVSurface *s = (__bridge IVSurface *)ctx;
  ask(s);
  return (__bridge void *)(s->children ?: @[]);
}
static void *ax_focus(void *ctx) {
  IVSurface *s = (__bridge IVSurface *)ctx;
  ask(s);
  return (__bridge void *)s->focus;
}
static id find_element(NSArray *children, NSPoint p) {
  for (IVElement *e in children.reverseObjectEnumerator)
    if (NSPointInRect(p, e.accessibilityFrame)) return find_element(e.accessibilityChildren, p) ?: e;
  return nil;
}
static void *ax_hit(void *ctx, double x, double y) {
  IVSurface *s = (__bridge IVSurface *)ctx;
  ask(s);
  return (__bridge void *)find_element(s->children, NSMakePoint(x, y));
}

int ivr_ax_enabled(void) { return current && current->nodes != nil; }
int ivr_ax_count(void) { return current ? (int)current->actions.count : 0; }
const char *ivr_ax_next(void) {
  if (!ivr_ax_count()) return NULL;
  static NSString *message;
  message = current->actions.firstObject;
  [current->actions removeObjectAtIndex:0];
  return message.UTF8String;
}

static NSString *ax_unescape(NSString *s) {
  if (!s || [s rangeOfString:@"\\"].location == NSNotFound) return s ?: @"";
  NSUInteger len = s.length;
  NSMutableString *out = [NSMutableString stringWithCapacity:len];
  for (NSUInteger i = 0; i < len; i++) {
    unichar c = [s characterAtIndex:i];
    if (c == '\\' && i + 1 < len) {
      unichar nxt = [s characterAtIndex:i + 1];
      if (nxt == '\\') { [out appendString:@"\\"]; i++; continue; }
      if (nxt == 'n') { [out appendString:@"\n"]; i++; continue; }
      if (nxt == 'r') { [out appendString:@"\r"]; i++; continue; }
      if (nxt == 'u' && i + 5 < len &&
          [[s substringWithRange:NSMakeRange(i + 2, 4)].lowercaseString isEqualToString:@"001f"]) {
        [out appendString:@"\x1f"];
        i += 5;
        continue;
      }
    }
    [out appendFormat:@"%C", c];
  }
  return out;
}

static NSArray *elements(IVSurface *s, NSNumber *key, id parent, NSPoint origin, NSRect clip,
                         NSMutableSet *live) {
  NSArray<NSString *> *a = s->nodes[key];
  if (!a || [live containsObject:key]) return @[];
  [live addObject:key];
  NSRect r = NSMakeRect(origin.x + a[4].doubleValue, origin.y + a[5].doubleValue,
                        a[6].doubleValue, a[7].doubleValue);
  IVElement *e = nil;
  if (key.intValue && ![a[3] containsString:@"v"]) {
    static NSDictionary<NSString *, NSString *> *roles;
    if (!roles)
      roles = @{
        @"Text" : NSAccessibilityStaticTextRole, @"Status" : NSAccessibilityStaticTextRole,
        @"Timer" : NSAccessibilityStaticTextRole, @"Alert" : NSAccessibilityGroupRole,
        @"Option" : NSAccessibilityStaticTextRole, @"Heading" : @"AXHeading",
        @"Button" : NSAccessibilityButtonRole, @"Link" : NSAccessibilityLinkRole,
        @"Checkbox" : NSAccessibilityCheckBoxRole, @"Switch" : NSAccessibilityCheckBoxRole,
        @"Radio" : NSAccessibilityRadioButtonRole, @"Tab" : NSAccessibilityRadioButtonRole,
        @"Slider" : NSAccessibilitySliderRole, @"ProgressBar" : NSAccessibilityProgressIndicatorRole,
        @"Meter" : NSAccessibilityLevelIndicatorRole,
        @"TabList" : NSAccessibilityTabGroupRole, @"Tooltip" : NSAccessibilityHelpTagRole,
        @"Menu" : NSAccessibilityMenuRole, @"MenuBar" : NSAccessibilityMenuBarRole,
        @"MenuItem" : NSAccessibilityMenuItemRole, @"MenuItemCheckbox" : NSAccessibilityMenuItemRole,
        @"MenuItemRadio" : NSAccessibilityMenuItemRole, @"Listbox" : NSAccessibilityListRole,
        @"Combobox" : NSAccessibilityComboBoxRole, @"Toolbar" : NSAccessibilityToolbarRole,
        @"Image" : NSAccessibilityImageRole, @"TextField" : NSAccessibilityTextFieldRole,
        @"ScrollArea" : NSAccessibilityScrollAreaRole,
        @"Table" : NSAccessibilityTableRole, @"Row" : NSAccessibilityRowRole,
        @"ColumnHeader" : NSAccessibilityCellRole, @"Cell" : NSAccessibilityCellRole,
        @"List" : NSAccessibilityListRole, @"ListItem" : NSAccessibilityGroupRole,
        @"Tree" : NSAccessibilityOutlineRole, @"TreeItem" : NSAccessibilityRowRole,
        @"Grid" : NSAccessibilityTableRole, @"GridCell" : NSAccessibilityCellRole,
        @"RowHeader" : NSAccessibilityCellRole,
      };
    static NSDictionary *subroles;
    if (!subroles) subroles = @{
      @"Switch": NSAccessibilitySwitchSubrole, @"Tab": NSAccessibilityTabButtonSubrole,
      @"Dialog": NSAccessibilityDialogSubrole, @"AlertDialog": NSAccessibilityDialogSubrole,
      @"Alert": @"AXApplicationAlert", @"TreeItem": NSAccessibilityOutlineRowSubrole,
    };
    e = s->elements[key] ?: [IVElement new];
    s->elements[key] = e;
    e.surface = s;
    e.local = NSIntersectionRect(clip, r);
    e.accessibilityParent = parent;
    e.accessibilityRole = roles[a[2]] ?: NSAccessibilityGroupRole;
    e.accessibilitySubrole = subroles[a[2]];
    e.roleKey = a[2];
    e.flags = a[3];
    e.storedLabel = ax_unescape(a[8]);
    e.accessibilityLabel = [e.accessibilityRole isEqual:NSAccessibilityStaticTextRole] ? nil : e.storedLabel;
    // The public value setter queues a guest edit, even on a reused element.
    e.storedValue = ax_unescape(a[9]);
    e.rangeValue = a[12].length ? @(a[12].doubleValue) : nil;
    e.accessibilityMinValue = e.rangeValue ? @(a[11].doubleValue) : nil;
    e.accessibilityMaxValue = e.rangeValue ? @(a[13].doubleValue) : nil;
    e.accessibilityValueDescription = e.rangeValue && e.storedValue.length ? e.storedValue : nil;
    e.accessibilityHelp = ax_unescape(a[10]);
    e.accessibilityEnabled = ![a[3] containsString:@"d"];
    e.verbs = a[14];
    e.widget = a[15].intValue;
  }
  if (a.count > 19 && a[19].length) {
    NSArray<NSString *> *c = [a[19] componentsSeparatedByString:@","];
    if (c.count == 4) clip = NSIntersectionRect(clip, NSMakeRect(c[0].doubleValue, c[1].doubleValue,
                                                                  c[2].doubleValue, c[3].doubleValue));
  } else if ([a[2] isEqual:@"ScrollArea"]) clip = NSIntersectionRect(clip, r);
  NSMutableArray *kids = [NSMutableArray new];
  for (NSString *child in [a[16] componentsSeparatedByString:@","]) if (child.length)
    [kids addObjectsFromArray:elements(s, @(child.intValue), e ?: parent, r.origin, clip, live)];
  if (!e) return kids;
  e.accessibilityChildren = kids;
  return @[e];
}

void ivr_ax_tree(const char *p, int n) {
  IVSurface *s = current;
  if (!s || !s->nodes) return;
  NSString *update = [[NSString alloc] initWithBytes:p length:n encoding:NSUTF8StringEncoding];
  int focused = 0;
  for (NSString *line in [update componentsSeparatedByString:@"\n"]) {
    NSArray<NSString *> *a = [line componentsSeparatedByString:@"\x1f"];
    if (a.count >= 3 && [a[0] isEqual:@"T"]) {
      if (a[1].intValue) [s->nodes removeAllObjects];
      focused = a[2].intValue;
    } else if (a.count >= 17 && [a[0] isEqual:@"N"]) s->nodes[@(a[1].intValue)] = a;
  }
  NSMutableSet *live = [NSMutableSet new];
  NSView *v = (__bridge NSView *)s->view;
  s->children = elements(s, @0, v, NSZeroPoint, v.bounds, live);
  for (NSNumber *key in s->nodes.allKeys) if (![live containsObject:key]) [s->nodes removeObjectForKey:key];
  for (NSNumber *key in s->elements.allKeys) {
    if (![live containsObject:key] || [s->nodes[key][3] containsString:@"v"]) {
      s->elements[key].surface = nil;
      [s->elements removeObjectForKey:key];
    }
  }
  // Only exposed elements survive pruning. A removed or virtual descendant cannot take focus.
  s->focus = nil;
  if (focused > 0) {
    NSArray<NSString *> *a = s->nodes[@(focused)];
    int ad = a.count > 18 ? a[18].intValue : 0;
    s->focus = (ad > 0 ? s->elements[@(ad)] : nil) ?: s->elements[@(focused)];
  }
}
