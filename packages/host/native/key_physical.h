// The keys as the keyboard has them (hostapi::set_key_physical), told only while a key catcher that asks has the
// keyboard: key_catch_mode's MB_KEY_CATCH_PHYSICAL. Each host fills in what its system says of a key, never what the
// character suggests; what it means for the app is ui's (packages/ui/src/key_physical.pion).
#pragma once

#include <stdint.h>

// (hostapi key_catch_physical: a bit of mb_host_key_catch's mode, over the mode itself)
#define MB_KEY_CATCH_PHYSICAL 4

// (hostapi key_physical_*)
enum {
  MB_KEY_PHYS_DOWN = 1,
  MB_KEY_PHYS_REPEAT = 2,
  MB_KEY_PHYS_COMPOSING = 4,
  MB_KEY_PHYS_ALL_UP = 8,
  MB_KEY_PHYS_MADE_UP = 16,
  MB_KEY_PHYS_MAC = 0x100,
  MB_KEY_PHYS_WINDOWS = 0x200,
  MB_KEY_PHYS_LINUX = 0x300,
  MB_KEY_PHYS_IOS = 0x400,
  MB_KEY_PHYS_ANDROID = 0x500,
};
// over the modifiers' own bits (Shift 1, Ctrl 2, Alt 4, ⌘ or Win 8)
enum { MB_KEY_PHYS_CAPS_LOCK = 16, MB_KEY_PHYS_NUM_LOCK = 32 };
// `ch` of a dead key, and of AltGr itself
enum { MB_KEY_PHYS_DEAD = -1, MB_KEY_PHYS_ALTGR = -2 };

// (wid, flags, scan, native, mods, plain, ch)
typedef void (*mb_key_physical_fn)(int32_t, int32_t, int32_t, int32_t, int32_t, int32_t, int32_t);
static mb_key_physical_fn key_physical;
// (each host's mb_host_set_key_physical sets it)

// (what a key is said to type: nothing for a control character or one of a system's own private ones)
static inline int32_t mb_key_phys_char(uint32_t c) {
  return c < 32 || c == 127 || (c >= 0xE000 && c <= 0xF8FF) || c > 0x10FFFF ? 0 : (int32_t)c;
}
