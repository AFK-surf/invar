// macOS's keys as the keyboard has them (key_physical.h): NSEvent.keyCode, which is the key's place, its side in
// `flagsChanged:`'s own bits. Included by mac_app.m.
#pragma once

#include "key_physical.h"
#include <IOKit/hidsystem/IOLLEvent.h>  // NX_DEVICE*KEYMASK

// Whether the keyboard last typed on is an ISO one, whose key beside the left Shift and key under Escape macOS numbers
// the other way about (as Chromium's DomCodeFromNSEvent undoes it). Carbon's, in every AppKit process.
static BOOL mac_keyboard_iso(void) {
  static UInt8 (*kind)(void);
  static UInt32 (*layout)(SInt16);
  static dispatch_once_t once;
  dispatch_once(&once, ^{
    kind = (UInt8(*)(void))dlsym(RTLD_DEFAULT, "LMGetKbdType");
    layout = (UInt32(*)(SInt16))dlsym(RTLD_DEFAULT, "KBGetLayoutType");
  });
  return kind && layout && layout((SInt16)kind()) == 'ISO ';
}
static int32_t mac_phys_scan(unsigned short kc) {
  if ((kc == 10 || kc == 50) && mac_keyboard_iso()) return kc == 10 ? 50 : 10;
  return kc;
}
static int32_t mac_phys_mods(NSEventModifierFlags m) {
  return ((m & NSEventModifierFlagShift) ? 1 : 0) | ((m & NSEventModifierFlagControl) ? 2 : 0) |
         ((m & NSEventModifierFlagOption) ? 4 : 0) | ((m & NSEventModifierFlagCommand) ? 8 : 0) |
         ((m & NSEventModifierFlagCapsLock) ? MB_KEY_PHYS_CAPS_LOCK : 0);
}
static int32_t mac_phys_first(NSString *s) {
  if (s.length == 0) return 0;
  uint32_t c = [s characterAtIndex:0];
  if (CFStringIsSurrogateHighCharacter((UniChar)c) && s.length > 1)
    c = CFStringGetLongCharacterForSurrogatePair((UniChar)c, [s characterAtIndex:1]);
  return mb_key_phys_char(c);
}
// What the key types now: with ⌃, whose characters are control codes, what it does without.
static int32_t mac_phys_typed(NSEvent *e) {
  NSString *s = e.characters;
  if (s.length == 0) return MB_KEY_PHYS_DEAD;
  unichar c = [s characterAtIndex:0];
  if ((e.modifierFlags & NSEventModifierFlagControl) && (c < 32 || c == 127)) s = e.charactersIgnoringModifiers;
  return mac_phys_first(s);
}

static BOOL mac_phys_asked(MBView *v) { return key_physical && v.keyPhysical && v.imeActive; }

static void mac_phys_tell(MBWinSlot *slot, int32_t flags, unsigned short kc, int32_t mods, int32_t plain, int32_t ch) {
  if (!key_physical || !slot) return;
  int back = win_active;
  win_use(slot.wid);
  if (slot.view.markedLen > 0) flags |= MB_KEY_PHYS_COMPOSING;
  key_physical(slot.wid, flags | MB_KEY_PHYS_MAC, mac_phys_scan(kc), kc, mods, plain, ch);
  win_use(back);
}
static void mac_phys_event(MBWinSlot *slot, NSEvent *e, int32_t flags) {
  mac_phys_tell(slot, flags, e.keyCode, mac_phys_mods(e.modifierFlags),
                mac_phys_first([e charactersByApplyingModifiers:0]), mac_phys_typed(e));
}

// A key down on the canvas, before anything is made of it.
static void mac_phys_down(MBView *v, MBWinSlot *slot, NSEvent *e) {
  if (!slot || !mac_phys_asked(v)) return;
  if (!slot.physHeld) slot.physHeld = [NSMutableOrderedSet orderedSet];
  [slot.physHeld addObject:@(e.keyCode)];
  mac_phys_event(slot, e, MB_KEY_PHYS_DOWN | (e.isARepeat ? MB_KEY_PHYS_REPEAT : 0));
}
// …and up, wherever the keyboard is by then: the window's that was told of it down.
static void mac_phys_up(MBWinSlot *slot, NSEvent *e) {
  NSNumber *kc = @(e.keyCode);
  if (![slot.physHeld containsObject:kc]) return;
  [slot.physHeld removeObject:kc];
  mac_phys_event(slot, e, 0);
}
static void mac_phys_all_up(MBWinSlot *slot) {
  [slot.physHeld removeAllObjects];
  if (key_physical && slot.view.keyPhysical) mac_phys_tell(slot, MB_KEY_PHYS_ALL_UP, 0, 0, 0, 0);
}

// Whether the modifier key `kc` is down, by its own side's bit; by the modifier's where the event has no side's (one a
// program made).
static BOOL mac_phys_modifier_down(unsigned short kc, NSEventModifierFlags m) {
  NSUInteger own = 0, both = 0, any = 0;
  switch (kc) {
    case 56: own = NX_DEVICELSHIFTKEYMASK, both = own | NX_DEVICERSHIFTKEYMASK, any = NSEventModifierFlagShift; break;
    case 60: own = NX_DEVICERSHIFTKEYMASK, both = own | NX_DEVICELSHIFTKEYMASK, any = NSEventModifierFlagShift; break;
    case 59: own = NX_DEVICELCTLKEYMASK, both = own | NX_DEVICERCTLKEYMASK, any = NSEventModifierFlagControl; break;
    case 62: own = NX_DEVICERCTLKEYMASK, both = own | NX_DEVICELCTLKEYMASK, any = NSEventModifierFlagControl; break;
    case 58: own = NX_DEVICELALTKEYMASK, both = own | NX_DEVICERALTKEYMASK, any = NSEventModifierFlagOption; break;
    case 61: own = NX_DEVICERALTKEYMASK, both = own | NX_DEVICELALTKEYMASK, any = NSEventModifierFlagOption; break;
    case 55: own = NX_DEVICELCMDKEYMASK, both = own | NX_DEVICERCMDKEYMASK, any = NSEventModifierFlagCommand; break;
    case 54: own = NX_DEVICERCMDKEYMASK, both = own | NX_DEVICELCMDKEYMASK, any = NSEventModifierFlagCommand; break;
    case 57: any = NSEventModifierFlagCapsLock; break;  // (its light: macOS says no more of it)
    case 63: any = NSEventModifierFlagFunction; break;
  }
  return (m & both) ? (m & own) != 0 : (m & any) != 0;
}
// A modifier's key down or up (`flagsChanged:`). ⌘ let go of: the keys held with it whose release the system kept to
// itself are asked after, and those no longer down told let go of.
static BOOL (^mac_phys_key_is_down)(unsigned short) = ^BOOL(unsigned short kc) {
  return CGEventSourceKeyState(kCGEventSourceStateCombinedSessionState, kc);
};
static void mac_phys_flags(MBView *v, MBWinSlot *slot, NSEvent *e) {
  unsigned short kc = e.keyCode;
  if (!slot || !mb_mac_keycode_is_modifier(kc)) return;
  NSEventModifierFlags m = e.modifierFlags;
  BOOL down = mac_phys_modifier_down(kc, m);
  if (down ? !mac_phys_asked(v) : ![slot.physHeld containsObject:@(kc)]) return;
  if (!slot.physHeld) slot.physHeld = [NSMutableOrderedSet orderedSet];
  if (down) {
    [slot.physHeld addObject:@(kc)];
  } else {
    if (kc == 54 || kc == 55) {
      for (NSNumber *n in slot.physHeld.reversedOrderedSet.array) {
        unsigned short held = n.unsignedShortValue;
        if (mb_mac_keycode_is_modifier(held) || mac_phys_key_is_down(held)) continue;
        [slot.physHeld removeObject:n];
        mac_phys_tell(slot, MB_KEY_PHYS_MADE_UP, held, mac_phys_mods(m), 0, 0);
      }
    }
    [slot.physHeld removeObject:@(kc)];
  }
  mac_phys_tell(slot, down ? MB_KEY_PHYS_DOWN : 0, kc, mac_phys_mods(m), 0, 0);
}
