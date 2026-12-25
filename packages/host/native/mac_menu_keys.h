// The app's own menus, asked last: AppKit goes to the key window's views before the menu bar. With the keyboard on the
// canvas the app has its keys there, so only ⌘W is offered here, before the system's close item. With it in a web page
// the app was asked before the page (mac_page_keys.h), so only what that left to the system is offered. With it in
// another native view, what that view left. Included by mac_app.m after the windows of the run and mac_page_keys.h.

// Whether a menu has the system's Close with ⌘W, there to be chosen.
static BOOL mac_menu_closes(NSMenu *menu) {
  for (NSMenuItem *i in menu.itemArray) {
    if (i.submenu ? mac_menu_closes(i.submenu)
                  : i.action == @selector(performClose:) && i.keyEquivalentModifierMask == NSEventModifierFlagCommand &&
                        [i.keyEquivalent isEqualToString:@"w"])
      return YES;
  }
  return NO;
}

@interface MBShownKeysMenu : NSMenu
@end
@implementation MBShownKeysMenu
- (BOOL)performKeyEquivalent:(NSEvent *)e {
  // (the key window's view, whichever window of the run it is, put in place for the app's asking: the includer's
  // MB_KEY_VIEW and MB_IN_KEY_WINDOW, mac_app.m's win_use; else the one view)
  __typeof__(the_view) kv = MB_KEY_VIEW();
  if (!window_key || e.type != NSEventTypeKeyDown || !kv.window.isKeyWindow)
    return NO;
  if (mac_key_offered(e)) return NO;
  if (!embed_mode && mac_page_with_keys(kv.window)) {
    NSEventModifierFlags held = mac_key_flags(e);
    NSString *c = e.charactersIgnoringModifiers.lowercaseString;
    if (!mac_system_key(held, c) && !mac_cycle_key(held, e.keyCode, c)) return NO;
  }
  NSEventModifierFlags m = e.modifierFlags;
  int mods = ((m & NSEventModifierFlagShift) ? 1 : 0) | ((m & NSEventModifierFlagControl) ? 2 : 0) |
             ((m & NSEventModifierFlagOption) ? 4 : 0) | ((m & NSEventModifierFlagCommand) ? 8 : 0);
  int code = e.keyCode == 123 ? 3 : e.keyCode == 124 ? 4 : e.keyCode == 126 ? 5 : e.keyCode == 125 ? 6 :
             e.keyCode == 36 || e.keyCode == 76 ? 7 : e.keyCode == 53 ? 17 : 0;
  if (!code) {
    NSString *key = e.charactersIgnoringModifiers.lowercaseString;
    if (key.length == 1) code = 1000 + [key characterAtIndex:0];
  }
  if (kv.window.firstResponder == kv && !(code == 1000 + 'w' && mods == 8)) return NO;
  if (!code) return NO;
  if (e.isARepeat) mods |= MB_KEY_REPEAT;
  __block BOOL taken = NO;
  MB_IN_KEY_WINDOW(taken = mac_ask_window_key(wid_, e.keyCode, code, mods) != 0);
  // (⌘W on the canvas closes the window where the menu has the system's item: the last it can be asked. Else it comes
  // to the canvas as a key, asked of there.)
  if (!taken && kv.window.firstResponder == kv && mac_menu_closes(NSApp.mainMenu))
    MB_IN_KEY_WINDOW(taken = mac_ask_window_key(wid_, e.keyCode, code, mods | MB_KEY_LEFT_OVER) != 0);
  return taken;
}
@end
