#import <AppKit/AppKit.h>
#include <assert.h>

// Stands in for AppKit's in this image: what the host tells accessibility clients, each its name and its target.
static NSMutableArray<NSArray *> *posted;
static NSView *reads;
void NSAccessibilityPostNotification(id element, NSAccessibilityNotificationName name) {
  if (!posted) posted = [NSMutableArray new];
  [posted addObject:@[name, element]];
  (void)reads.accessibilityChildren;
}
// Its children are read as each change is told, as a client in the same process may.
__attribute__((visibility("default"))) void guest_ax_reads(NSView *v) { reads = v; }
__attribute__((visibility("default"))) NSArray<NSArray *> *guest_ax_posted(void) {
  NSArray *all = posted.copy ?: @[];
  [posted removeAllObjects];
  return all;
}

extern int ivr_ax_count(void);
extern const char *ivr_ax_next(void);
extern void ivr_ax_tree(const char *, int);

static void update(NSString *rows) {
  NSString *wire = [rows stringByReplacingOccurrencesOfString:@"|" withString:@"\x1f"];
  ivr_ax_tree(wire.UTF8String, (int)[wire lengthOfBytesUsingEncoding:NSUTF8StringEncoding]);
  assert(!ivr_ax_count());
}

// What the last updates told, and nothing else.
static BOOL told(NSArray *want) { return [guest_ax_posted() isEqual:want]; }
static BOOL at(id e, double x, double y, double w, double h) {
  return NSEqualRects([e accessibilityFrame], NSMakeRect(x, y, w, h));
}

static void changes(NSView *v) {
  NSString *layout = NSAccessibilityLayoutChangedNotification, *value = NSAccessibilityValueChangedNotification;
  NSString *title = NSAccessibilityTitleChangedNotification;
  // 1 clips what it holds, 3 does not. 2 and 4 reach outside theirs.
  NSString *head = @"T|1|0\nN|0|Group||0|0|100|100|||||||||1,3,5\n";
  NSString *rest = @"N|2|Button||10|10|40|40|Inner||||||a|42|\n"
                   @"N|3|Group||60|0|20|20|||||||||4\nN|4|Button||0|10|20|40|Free||||||a|42|\n"
                   @"N|5|Text||0|80|50|10|Loading|hidden||||||42|";
  NSString *clip = @"N|1|Group||0|0|20|20|||||||||2|||0,0,20,20\n";
  update([NSString stringWithFormat:@"%@%@%@", head, clip, rest]);
  NSArray *top = v.accessibilityChildren;
  id clipped = top[0], inner = [clipped accessibilityChildren][0], open = top[1];
  id reaching = [open accessibilityChildren][0], text = top[2];
  assert(at(inner, 10, 10, 10, 10) && at(reaching, 60, 10, 20, 40));
  assert([v accessibilityHitTest:NSMakePoint(15, 15)] == inner && [v accessibilityHitTest:NSMakePoint(15, 30)] == v);
  assert([v accessibilityHitTest:NSMakePoint(65, 40)] == reaching && [v accessibilityHitTest:NSMakePoint(65, 5)] == open);
  guest_ax_posted();
  // Told whole again, the same.
  update([NSString stringWithFormat:@"%@%@%@", head, clip, rest]);
  assert(told(@[]) && v.accessibilityChildren[0] == clipped);
  // Moved alone, what it holds with it: one change of layout.
  update(@"T|0|0\nN|3|Group||65|0|20|20|||||||||4");
  assert(told(@[@[layout, v]]) && at(open, 65, 0, 20, 20) && at(reaching, 65, 10, 20, 40));
  // Its clip alone.
  update(@"T|0|0\nN|1|Group||0|0|20|20|||||||||2|||0,0,20,15");
  assert(told(@[@[layout, v]]) && at(inner, 10, 10, 10, 5) && at(clipped, 0, 0, 20, 20));
  // A clip that cuts nothing more changes nothing a client sees.
  update(@"T|0|0\nN|1|Group||0|0|20|20|||||||||2|||0,0,60,15");
  assert(told(@[@[layout, v]]) && at(inner, 10, 10, 40, 5));
  update(@"T|0|0\nN|1|Group||0|0|20|20|||||||||2|||0,0,70,15");
  assert(told(@[]));
  // The view's size, where it cuts what is shown.
  NSSize size = v.frame.size;
  [v setFrameSize:NSMakeSize(75, size.height)];
  update(@"T|0|0\nN|5|Text||0|80|50|10|Loading|hidden||||||42|");
  assert(told(@[@[layout, v]]) && at(open, 65, 0, 10, 20));
  [v setFrameSize:size];
  update(@"T|0|0\nN|5|Text||0|80|50|10|Loading|hidden||||||42|");
  assert(told(@[@[layout, v]]) && at(open, 65, 0, 20, 20));
  // Static text is its value. What is not shown of it is not told.
  update(@"T|0|0\nN|5|Text||0|80|50|10|Ready|hidden||||||42|");
  assert(told(@[@[value, text]]) && [[text accessibilityValue] isEqual:@"Ready"] && ![text accessibilityLabel]);
  update(@"T|0|0\nN|5|Text||0|80|50|10|Ready|other||||||42|");
  assert(told(@[]));
  update(@"T|0|0\nN|4|Button||0|10|20|40|Freed||||||a|42|");
  assert(told(@[@[title, reaching]]));
  puts("AX moves, clips, resends and text changes ok");
}

static void expect(NSString *action) {
  assert(ivr_ax_count() == 1);
  NSData *data = [@(ivr_ax_next()) dataUsingEncoding:NSUTF8StringEncoding];
  NSDictionary *m = [NSJSONSerialization JSONObjectWithData:data options:0 error:NULL];
  assert([m[@"action"] isEqual:action] && [m[@"wid"] isEqual:@1] && [m[@"id"] isEqual:@42]);
}

// Called from the packet callback while the guest's surface is still current.
__attribute__((visibility("default"))) void guest_ax(NSView *v) {
  assert(!ivr_ax_count());
  if (!v) return;
  (void)v.accessibilityChildren;
  changes(v);
  update(@"T|1|1\nN|0|Group||0|0|100|100|||||||||1,2\n"
         @"N|1|Combobox||0|0|20|20|||||||a|42|||2\n"
         @"N|2|Tab|s|0|0|20|20|||||||||");
  id first = v.accessibilityChildren[0], second = v.accessibilityChildren[1];
  assert(v.accessibilityFocusedUIElement == second && [second isAccessibilityFocused]);
  assert(![first isAccessibilityFocused] && [second isAccessibilitySelected]);
  assert([[second accessibilityValue] isEqual:@1]);
  assert([[second accessibilitySubrole] isEqual:NSAccessibilityTabButtonSubrole]);
  // Keep the active descendant ID while the exposed children change.
  update(@"T|0|1\nN|0|Group||0|0|100|100|||||||||1");
  BOOL removed = v.accessibilityFocusedUIElement == first && [first isAccessibilityFocused];
  update(@"T|0|1\nN|0|Group||0|0|100|100|||||||||1,2\n"
         @"N|2|Tab|v|0|0|20|20|||||||||");
  BOOL virtualNode = v.accessibilityFocusedUIElement == first && [first isAccessibilityFocused];
  printf("AX focus fallback: removed=%d virtual=%d\n", removed, virtualNode);
  assert(removed && virtualNode);
  assert(![second isAccessibilityFocused] && ![second isAccessibilitySelected] && ![second accessibilityValue]);
  update(@"T|0|1\nN|1|Combobox||0|0|20|20|||||||a|42|||99");
  assert([first isAccessibilityFocused] && ![second isAccessibilityFocused]);
  update(@"T|0|0");
  assert(v.accessibilityFocusedUIElement == v && ![first isAccessibilityFocused]);
  SEL selectors[] = {@selector(accessibilityPerformPress), @selector(accessibilityPerformIncrement),
                     @selector(accessibilityPerformDecrement), @selector(accessibilityPerformCancel),
                     @selector(setAccessibilityValue:), @selector(setAccessibilityFocused:),
                     @selector(setAccessibilityExpanded:)};
  NSArray *codes = @[@"a", @"i", @"d", @"x", @"t", @"f", @"e", @"c", @""];
  for (NSUInteger i = 0; i < codes.count; ++i) {
    update([NSString stringWithFormat:@"T|0|0\nN|1|Combobox||0|0|20|20|||||||%@|42|", codes[i]]);
    for (NSUInteger j = 0; j < 7; ++j)
      assert([first isAccessibilitySelectorAllowed:selectors[j]] == (i == j || (i == 7 && j == 6)));
  }
  update(@"T|0|0\nN|1|Combobox||0|0|20|20|||||||aidxfte|42|");
  assert([first accessibilityPerformIncrement]);
  expect(@"increment");
  assert([first accessibilityPerformDecrement]);
  expect(@"decrement");
  assert([first accessibilityPerformCancel]);
  expect(@"dismiss");
  [first setAccessibilityValue:@1];
  [first setAccessibilityFocused:NO];
  [first setAccessibilityExpanded:NO];
  assert(!ivr_ax_count() && ![first isAccessibilityExpanded]);
  [first setAccessibilityFocused:YES];
  expect(@"focus");
  [first setAccessibilityExpanded:YES];
  expect(@"expand");
  update(@"T|0|0\nN|1|Combobox|E|0|0|20|20|||||||ac|42|");
  assert([first isAccessibilityExpanded]);
  [first setAccessibilityExpanded:NO];
  expect(@"collapse");
  update(@"T|0|0\nN|1|Checkbox|cM|0|0|20|20|||||||a|42|");
  assert([[first accessibilityValue] isEqual:@2]);
  [first setAccessibilityExpanded:YES];
  expect(@"activate");
  update(@"T|0|0\nN|1|Slider|d|0|0|20|20|||hint|0|3.5|10|aidxftec|42|");
  assert([[first accessibilityValue] isEqual:@3.5]);
  assert([[first accessibilityMinValue] isEqual:@0] && [[first accessibilityMaxValue] isEqual:@10]);
  assert(![first accessibilityPerformPress] && ![first accessibilityPerformCancel]);
  [first setAccessibilityValue:@"disabled"];
  [first setAccessibilityFocused:YES];
  [first setAccessibilityExpanded:YES];
  update(@"T|0|0\nN|1|Text||0|0|20|20|a\\nb\\\\c|unused|x\\r\\u001f|||||42|");
  assert(![first accessibilityLabel]);
  assert([[first accessibilityValue] isEqual:@"a\nb\\c"] && [[first accessibilityHelp] isEqual:@"x\r\x1f"]);
  update(@"T|0|0\nN|1|Toolbar||0|0|20|20|||||||||");
  assert([[first accessibilityRole] isEqual:NSAccessibilityToolbarRole]);
  update(@"T|0|0\nN|1|Switch|cC|0|0|20|20|||||||||");
  assert([[first accessibilitySubrole] isEqual:NSAccessibilitySwitchSubrole]);
  update(@"T|0|0\nN|1|Combobox|sE|0|0|20|20||choice|||||aidxftec|42|");
  assert([first isAccessibilityExpanded] && [first isAccessibilitySelected] && [first accessibilityValue]);
  for (NSUInteger j = 0; j < 7; ++j) assert([first isAccessibilitySelectorAllowed:selectors[j]]);
  update(@"T|1|0");
  assert(![first isAccessibilityExpanded] && ![first isAccessibilitySelected] && ![first accessibilityValue]);
  for (NSUInteger j = 0; j < 7; ++j) assert(![first isAccessibilitySelectorAllowed:selectors[j]]);
  assert(![first accessibilityPerformCancel] && !ivr_ax_count());
  puts("AX focus, actions, values, disabled and detached elements ok");
}
