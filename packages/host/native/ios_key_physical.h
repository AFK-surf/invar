// iOS's keys as the keyboard has them (key_physical.h): a hardware keyboard's, UIKey.keyCode the HID usage, which is the
// key's place and says a modifier's side. iOS tells of no repeat, and the soft keyboard is no keyboard's key. Included by
// ios_app.m.
#pragma once

#include "key_physical.h"

// Whether the key types a character (else UIKey.characters is empty or a name of UIKit's own: UIKeyInputF1).
static BOOL ios_phys_types(NSInteger usage) {
  return (usage >= 4 && usage <= 39) || (usage >= 44 && usage <= 56) || (usage >= 84 && usage <= 87) ||
         (usage >= 89 && usage <= 100) || usage == 103 || usage == 133 || usage == 135 || usage == 137;
}
static int32_t ios_phys_first(NSString *s) {
  if (s.length == 0) return 0;
  uint32_t c = [s characterAtIndex:0];
  if (CFStringIsSurrogateHighCharacter((UniChar)c) && s.length > 1)
    c = CFStringGetLongCharacterForSurrogatePair((UniChar)c, [s characterAtIndex:1]);
  return mb_key_phys_char(c);
}
static void ios_phys_press(UIPress *press, BOOL down) {
  UIKey *key = press.key;
  NSNumber *usage = @(key.keyCode);
  if (!key_physical || !key) return;
  if (down ? !(ios_key_physical && the_view.imeActive) : ![ios_phys_told containsObject:usage]) return;
  if (!ios_phys_told) ios_phys_told = [NSMutableSet set];
  if (down) [ios_phys_told addObject:usage];
  else [ios_phys_told removeObject:usage];
  UIKeyModifierFlags m = key.modifierFlags;
  int32_t mods = ((m & UIKeyModifierShift) ? 1 : 0) | ((m & UIKeyModifierControl) ? 2 : 0) |
                 ((m & UIKeyModifierAlternate) ? 4 : 0) | ((m & UIKeyModifierCommand) ? 8 : 0) |
                 ((m & UIKeyModifierAlphaShift) ? MB_KEY_PHYS_CAPS_LOCK : 0);
  int32_t typed = 0, plain = 0;
  if (ios_phys_types(key.keyCode)) {
    NSString *s = key.characters, *bare = key.charactersIgnoringModifiers.lowercaseString;
    plain = ios_phys_first(bare);
    // (with Ctrl a control code: what it types without)
    typed = s.length == 0 ? MB_KEY_PHYS_DEAD : ios_phys_first(s);
    if (typed == 0 || (typed == MB_KEY_PHYS_DEAD && (m & (UIKeyModifierControl | UIKeyModifierCommand)))) typed = plain;
  }
  key_physical(0,
               MB_KEY_PHYS_IOS | (down ? MB_KEY_PHYS_DOWN : 0) |
                   (the_view.marked.location != NSNotFound ? MB_KEY_PHYS_COMPOSING : 0),
               (int32_t)key.keyCode, (int32_t)key.keyCode, mods, plain, typed);
}
static void ios_phys_all_up(void) {
  [ios_phys_told removeAllObjects];
  if (key_physical && ios_key_physical) key_physical(0, MB_KEY_PHYS_IOS | MB_KEY_PHYS_ALL_UP, -1, 0, 0, 0, 0);
}
