#import <AppKit/AppKit.h>
#include <assert.h>

extern int ivr_ax_count(void);
extern const char *ivr_ax_next(void);
extern void ivr_ax_tree(const char *, int);

static void update(NSString *rows) {
  NSString *wire = [rows stringByReplacingOccurrencesOfString:@"|" withString:@"\x1f"];
  ivr_ax_tree(wire.UTF8String, (int)[wire lengthOfBytesUsingEncoding:NSUTF8StringEncoding]);
  assert(!ivr_ax_count());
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
