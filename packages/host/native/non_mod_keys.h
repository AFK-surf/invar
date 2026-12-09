// Fixed-capacity physical non-modifier held-key set shared by desktop hosts
// (mac_app.m, win_app.c, linux_app.c) to back @hostapi.non_mod_keys_held.
//
// Keys are stored by opaque physical key code with NO sentinel value (on macOS,
// kVK_ANSI_A is hardware keyCode 0). Auto-repeat key-downs deduplicate; key-ups
// remove by swap-with-last; focus loss, hide, or window close clears the set.
#pragma once

#include <stdint.h>

enum { MB_NON_MOD_KEYS_CAP = 32 };

typedef struct MBNonModKeys {
  uint32_t keys[MB_NON_MOD_KEYS_CAP];
  int count;
} MBNonModKeys;

static inline void mb_non_mod_keys_down(MBNonModKeys *s, uint32_t key) {
  if (!s) return;
  for (int i = 0; i < s->count; i++) {
    if (s->keys[i] == key) return;
  }
  if (s->count < MB_NON_MOD_KEYS_CAP) {
    s->keys[s->count++] = key;
  }
}

static inline void mb_non_mod_keys_up(MBNonModKeys *s, uint32_t key) {
  if (!s) return;
  for (int i = 0; i < s->count; i++) {
    if (s->keys[i] == key) {
      s->keys[i] = s->keys[--s->count];
      return;
    }
  }
}

static inline void mb_non_mod_keys_clear(MBNonModKeys *s) {
  if (s) s->count = 0;
}

static inline int32_t mb_non_mod_keys_count(const MBNonModKeys *s) {
  return s ? (int32_t)s->count : 0;
}

// macOS hardware virtual keyCodes (Carbon HIToolbox/Events.h) for modifier and
// lock keys. Modifier keys normally arrive via flagsChanged: rather than
// keyDown:/keyUp:, so this filter guards synthetic or remapped events too.
static inline int mb_mac_keycode_is_modifier(unsigned short kc) {
  switch (kc) {
    case 54:  // kVK_RightCommand
    case 55:  // kVK_Command
    case 56:  // kVK_Shift
    case 57:  // kVK_CapsLock
    case 58:  // kVK_Option
    case 59:  // kVK_Control
    case 60:  // kVK_RightShift
    case 61:  // kVK_RightOption
    case 62:  // kVK_RightControl
    case 63:  // kVK_Function
      return 1;
    default:
      return 0;
  }
}

// Win32 virtual-key codes for modifier and toggle-lock keys.
static inline int mb_win_vk_is_modifier(uint16_t vk) {
  switch (vk) {
    case 0x10:  // VK_SHIFT
    case 0x11:  // VK_CONTROL
    case 0x12:  // VK_MENU (Alt)
    case 0x14:  // VK_CAPITAL (CapsLock)
    case 0x5B:  // VK_LWIN
    case 0x5C:  // VK_RWIN
    case 0x90:  // VK_NUMLOCK
    case 0x91:  // VK_SCROLL
    case 0xA0:  // VK_LSHIFT
    case 0xA1:  // VK_RSHIFT
    case 0xA2:  // VK_LCONTROL
    case 0xA3:  // VK_RCONTROL
    case 0xA4:  // VK_LMENU
    case 0xA5:  // VK_RMENU
      return 1;
    default:
      return 0;
  }
}

// Physical key identity from Win32 WM_KEYDOWN/WM_KEYUP (wParam, lParam).
// Uses the 9-bit hardware scancode (bits 16..23 + bit 24 extended flag) when
// present so WM_KEYDOWN(VK_PROCESSKEY) during IME composition pairs cleanly
// with WM_KEYUP(real_vk), and falls back to 0x10000 | vk for synthetic messages
// with lParam == 0.
static inline uint32_t mb_win_phys_key(uint16_t vk, uint32_t lparam) {
  uint32_t sc = (lparam >> 16) & 0x1ffu;
  return sc ? sc : (0x10000u | (uint32_t)vk);
}
