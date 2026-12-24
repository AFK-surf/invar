// What the Mac's two hosts of a tree of widgets (mac_app.m, packages/host_remote) say of it to AppKit in the same way.
#pragma once
#import <AppKit/AppKit.h>

// AppKit passes over a view that is no element, for what it holds: nothing said on it is heard, and what it holds has
// as its parent what holds the view.
static id mb_a11y_holder(NSView *v) {
  return v.window ? NSAccessibilityUnignoredAncestor(v) ?: v : v;
}

static NSAccessibilityRole mb_a11y_role(NSString *role) {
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
  return roles[role] ?: NSAccessibilityGroupRole;
}

static NSAccessibilitySubrole mb_a11y_subrole(NSString *role) {
  static NSDictionary<NSString *, NSString *> *subroles;
  if (!subroles)
    subroles = @{
      @"Switch" : NSAccessibilitySwitchSubrole, @"Tab" : NSAccessibilityTabButtonSubrole,
      @"Dialog" : NSAccessibilityDialogSubrole, @"AlertDialog" : NSAccessibilityDialogSubrole,
      @"Alert" : @"AXApplicationAlert", @"TreeItem" : NSAccessibilityOutlineRowSubrole,
    };
  return subroles[role];
}

// A field's words as they were (a11y.pion's head: a line's end and the separator escaped).
static NSString *mb_a11y_unescape(NSString *s) {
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
