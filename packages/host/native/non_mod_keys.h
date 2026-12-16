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

// Monotonic physical non-modifier key-down counter backing @hostapi.non_mod_key_down_seq.
// Incremented on every physical non-modifier key-down (never decremented on key-up or
// cleared on focus loss); wraps cleanly within [0, 0x7fffffff] with unsigned arithmetic.
static inline int32_t mb_non_mod_seq_bump(uint32_t *seq) {
  if (!seq) return 0;
  *seq = (*seq + 1u) & 0x7fffffffu;
  return (int32_t)*seq;
}

static inline int32_t mb_non_mod_seq_get(const uint32_t *seq) {
  return seq ? (int32_t)(*seq & 0x7fffffffu) : 0;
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

// Win32 Set-1 hardware scancode fallback for modifier/lock keys (9-bit scancode
// in lParam bits 16..24, where bit 24 is the extended-key flag). Guards against
// IMM/TSF input methods (e.g. Microsoft Pinyin) sending WM_KEYDOWN(VK_PROCESSKEY)
// when the user taps Shift/Ctrl/Alt to toggle IME mode.
static inline int mb_win_scancode_is_modifier(uint32_t lparam) {
  uint32_t sc = (lparam >> 16) & 0x1ffu;
  switch (sc) {
    case 0x02Au:  // Left Shift
    case 0x036u:  // Right Shift
    case 0x136u:  // Right Shift (some drivers set extended bit)
    case 0x01Du:  // Left Control
    case 0x11Du:  // Right Control
    case 0x038u:  // Left Alt
    case 0x138u:  // Right Alt (AltGr)
    case 0x15Bu:  // Left Windows
    case 0x15Cu:  // Right Windows
    case 0x03Au:  // Caps Lock
    case 0x145u:  // Num Lock
    case 0x046u:  // Scroll Lock
      return 1;
    default:
      return 0;
  }
}

// Returns 1 if a Win32 WM_KEYDOWN/WM_SYSKEYDOWN event represents a modifier or
// lock key, including when IMM/TSF reports wParam == VK_PROCESSKEY (0xE5).
// `resolved_vk` is the virtual key from ImmGetVirtualKey / MapVirtualKeyW (0 if unknown).
static inline int mb_win_event_is_modifier(uint16_t vk, uint32_t lparam, uint16_t resolved_vk) {
  if (mb_win_vk_is_modifier(vk)) return 1;
  if (vk == 0xE5u) {  // VK_PROCESSKEY
    if (resolved_vk && mb_win_vk_is_modifier(resolved_vk)) return 1;
    if (mb_win_scancode_is_modifier(lparam)) return 1;
  }
  return 0;
}

static inline int mb_win_embed_vk_valid(uint32_t vk) { return vk > 0u && vk <= 0xFEu; }

// System-key routing for input forwarded by a focused embedder. F10 is a system
// key even without Alt. Ctrl+Alt (including AltGr) takes the ordinary key path.
static inline int mb_win_embed_sys_key(uint32_t vk, uint32_t lparam, int ctrl_down) {
  return vk == 0x79u || ((lparam & (1u << 29)) != 0u && !ctrl_down);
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
