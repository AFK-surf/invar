@interface IVElement : NSAccessibilityElement
@property(nonatomic, weak) IVSurface *surface;
@property(nonatomic) int widget;
@property(nonatomic, copy) NSString *verbs;
@property(nonatomic) NSRect local;
@end

@implementation IVElement
- (NSRect)accessibilityFrame {
  IVSurface *s = self.surface;
  if (!s || !s->view) return NSZeroRect;
  NSView *v = (__bridge NSView *)s->view;
  return v.window ? [v.window convertRectToScreen:[v convertRect:self.local toView:nil]] : self.local;
}
- (BOOL)send:(NSString *)verb code:(NSString *)code {
  IVSurface *s = self.surface;
  if (!s || !s->host || !self.widget || ![self.verbs containsString:code] || !self.accessibilityEnabled) return NO;
  if (!s->actions) s->actions = [NSMutableArray new];
  [s->actions addObject:[NSString stringWithFormat:@"{\"id\":%d,\"action\":\"%@\"}", self.widget, verb]];
  schedule(s);
  return YES;
}
- (BOOL)accessibilityPerformPress { return [self send:@"activate" code:@"a"]; }
- (BOOL)accessibilityPerformIncrement { return [self send:@"increment" code:@"i"]; }
- (BOOL)accessibilityPerformDecrement { return [self send:@"decrement" code:@"d"]; }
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

static NSArray *elements(IVSurface *s, NSNumber *key, id parent, NSPoint origin, NSRect clip,
                         int focused, NSMutableSet *live) {
  NSArray<NSString *> *a = s->nodes[key];
  if (!a || [live containsObject:key]) return @[];
  [live addObject:key];
  NSRect r = NSMakeRect(origin.x + a[4].doubleValue, origin.y + a[5].doubleValue,
                        a[6].doubleValue, a[7].doubleValue);
  IVElement *e = nil;
  if (key.intValue && ![a[3] containsString:@"v"]) {
    static NSDictionary *roles;
    if (!roles) roles = @{@"Button": NSAccessibilityButtonRole, @"Text": NSAccessibilityStaticTextRole,
      @"TextField": NSAccessibilityTextFieldRole, @"Image": NSAccessibilityImageRole,
      @"ScrollArea": NSAccessibilityScrollAreaRole, @"Checkbox": NSAccessibilityCheckBoxRole,
      @"Switch": NSAccessibilityCheckBoxRole, @"Slider": NSAccessibilitySliderRole,
      @"Link": NSAccessibilityLinkRole, @"List": NSAccessibilityListRole, @"Radio": NSAccessibilityRadioButtonRole};
    e = s->elements[key] ?: [IVElement new];
    s->elements[key] = e;
    e.surface = s;
    e.local = NSIntersectionRect(clip, r);
    e.accessibilityParent = parent;
    e.accessibilityRole = roles[a[2]] ?: NSAccessibilityGroupRole;
    e.accessibilityLabel = a[8];
    e.accessibilityValue = a[9];
    e.accessibilityHelp = a[10];
    e.accessibilityEnabled = ![a[3] containsString:@"d"];
    e.verbs = a[14];
    e.widget = a[15].intValue;
    if (focused == key.intValue) s->focus = e;
  }
  if (a.count > 19 && a[19].length) {
    NSArray<NSString *> *c = [a[19] componentsSeparatedByString:@","];
    if (c.count == 4) clip = NSIntersectionRect(clip, NSMakeRect(c[0].doubleValue, c[1].doubleValue,
                                                                  c[2].doubleValue, c[3].doubleValue));
  } else if ([a[2] isEqual:@"ScrollArea"]) clip = NSIntersectionRect(clip, r);
  NSMutableArray *kids = [NSMutableArray new];
  for (NSString *child in [a[16] componentsSeparatedByString:@","]) if (child.length)
    [kids addObjectsFromArray:elements(s, @(child.intValue), e ?: parent, r.origin, clip, focused, live)];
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
  s->focus = nil;
  NSMutableSet *live = [NSMutableSet new];
  NSView *v = (__bridge NSView *)s->view;
  s->children = elements(s, @0, v, NSZeroPoint, v.bounds, focused, live);
  for (NSNumber *key in s->nodes.allKeys) if (![live containsObject:key]) [s->nodes removeObjectForKey:key];
  for (NSNumber *key in s->elements.allKeys) {
    if (![live containsObject:key] || [s->nodes[key][3] containsString:@"v"]) {
      s->elements[key].surface = nil;
      [s->elements removeObjectForKey:key];
    }
  }
}
