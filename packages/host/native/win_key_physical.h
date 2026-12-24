// Windows' keys as the keyboard has them (key_physical.h), from the key messages: the scan code with its extended bit is
// the key's place, wParam the virtual key. The Win key and the keys with it are told by the hook that keeps them from the
// shell (win_keys.h). Included by win_app.c, and by win_altgr_test.c with real keys.
#pragma once

#include <stdint.h>
#include <string.h>
#include "key_physical.h"
#include "non_mod_keys.h"

// The key's place as Chromium's table has it (0xE000 with an extended key's), -1 where the message says none (one a
// program made). Two are numbered otherwise with a modifier held: PrintScreen with Alt (0x54), Pause with Ctrl (0xE046);
// and the right Shift is extended to some drivers.
static inline int32_t mb_win_phys_scan(uint32_t lparam) {
  uint32_t scan = (lparam >> 16) & 0xFFu;
  if (!scan) return -1;
  if (lparam & (1u << 24)) scan |= 0xE000u;
  return scan == 0x54 ? 0xE037 : scan == 0xE046 ? 0x45 : scan == 0xE036 ? 0x36 : (int32_t)scan;
}

#if defined(_WIN32) && defined(_WINUSER_)
#include <imm.h>
#include "win_altgr.h"

// A window's: whether its key catcher asks for the keys, those told down (mb_win_phys_key), and a left Ctrl gone down
// that may be AltGr's own (its message, 0 none). `dead_*`: the last dead key gone down, and what was held with it.
typedef struct {
  int on;
  MBNonModKeys told;
  LPARAM ctrl;
  UINT dead_vk, dead_scan;
  HKL dead_hkl;
  BYTE dead_keys[256];
} WinPhys;
enum { MB_PHYS_CTRL_TIMER_ID = 0x4B50, MB_PHYS_CTRL_MS = 10 };

static inline int win_phys_is_told(const WinPhys *p, uint32_t key) {
  for (int i = 0; i < p->told.count; i++)
    if (p->told.keys[i] == key) return 1;
  return 0;
}

// What `vk` types with `keys` held: 0 nothing, MB_KEY_PHYS_DEAD a dead key. The keyboard's state stays as it is
// (ToUnicodeEx's 4).
static inline int32_t win_phys_types(UINT vk, UINT scan, const BYTE keys[256]) {
  WCHAR u[8] = {0};
  int n = ToUnicodeEx(vk, scan, keys, u, 8, 4, GetKeyboardLayout(0));
  if (n < 0) return MB_KEY_PHYS_DEAD;
  return mb_key_phys_char(mb_win_typed_char((const uint16_t *)u, n > 8 ? 8 : n));
}

// A dead key waiting for its letter (TranslateMessage came before the message is ours, so its own press has set it waiting)
// would be read into what every key types: whether one waits, and `take`n off, for win_phys_tell to put back.
static inline int win_phys_dead_waits(int take) {
  const BYTE none[256] = {0};
  WCHAR u[8] = {0};
  int n = ToUnicodeEx(VK_SPACE, 0x39, none, u, 8, take ? 0 : 4, GetKeyboardLayout(0));
  return !(n == 1 && u[0] == L' ');
}

// The virtual key of a message an input method took (VK_PROCESSKEY), without its side.
static inline UINT win_phys_vk(HWND h, UINT vk, LPARAM lp) {
  if (vk == VK_PROCESSKEY) {
    vk = ImmGetVirtualKey(h);
    if (!vk || vk == VK_PROCESSKEY) {
      UINT sc = (UINT)((lp >> 16) & 0xFF);
      vk = sc ? MapVirtualKeyW(((lp & (1L << 24)) ? 0xE000u : 0u) | sc, MAPVK_VSC_TO_VK_EX) : 0;
    }
  }
  return vk == VK_LSHIFT || vk == VK_RSHIFT       ? VK_SHIFT
         : vk == VK_LCONTROL || vk == VK_RCONTROL ? VK_CONTROL
         : vk == VK_LMENU || vk == VK_RMENU       ? VK_MENU
                                                  : vk;
}

// `held`: the modifiers held (Shift 1, Ctrl 2, Alt 4, Win 8), AltGr neither Ctrl nor Alt.
static inline void win_phys_tell(WinPhys *p, int32_t wid, HWND h, UINT vk, LPARAM lp, int down, int32_t held, int composing) {
  uint32_t key = mb_win_phys_key((uint16_t)vk, (uint32_t)lp);
  int again = win_phys_is_told(p, key);
  if (down) mb_non_mod_keys_down(&p->told, key);
  else mb_non_mod_keys_up(&p->told, key);
  vk = win_phys_vk(h, vk, lp);
  int32_t mods = held | (GetKeyState(VK_CAPITAL) & 1 ? MB_KEY_PHYS_CAPS_LOCK : 0) |
                 (GetKeyState(VK_NUMLOCK) & 1 ? MB_KEY_PHYS_NUM_LOCK : 0);
  BYTE keys[256] = {0};
  UINT scan = (UINT)((lp >> 16) & 0xFF);
  int waits = win_phys_dead_waits(0);
  if (waits) win_phys_dead_waits(1);
  int32_t plain = win_phys_types(vk, scan, keys), ch;
  if (vk == VK_MENU && (lp & (1L << 24)) && mb_win_has_altgr()) {
    ch = MB_KEY_PHYS_ALTGR;
  } else {
    // (Ctrl or Alt make no other character but as AltGr)
    if (GetKeyState(VK_RMENU) < 0 && mb_win_has_altgr()) mb_win_altgr_keys(keys);
    if (GetKeyState(VK_SHIFT) < 0) keys[VK_SHIFT] = 0x80;
    keys[VK_CAPITAL] = (BYTE)(GetKeyState(VK_CAPITAL) & 1);
    ch = win_phys_types(vk, scan, keys);
  }
  if (down && ch == MB_KEY_PHYS_DEAD) {
    p->dead_vk = vk;
    p->dead_scan = scan;
    p->dead_hkl = GetKeyboardLayout(0);
    memcpy(p->dead_keys, keys, sizeof keys);
  }
  if (waits && p->dead_vk) {
    WCHAR u[8];
    ToUnicodeEx(p->dead_vk, p->dead_scan, p->dead_keys, u, 8, 0, p->dead_hkl);
  }
  key_physical(wid,
               MB_KEY_PHYS_WINDOWS | (down ? MB_KEY_PHYS_DOWN : 0) | (down && (again || (lp & (1L << 30))) ? MB_KEY_PHYS_REPEAT : 0) |
                   (composing ? MB_KEY_PHYS_COMPOSING : 0),
               mb_win_phys_scan((uint32_t)lp), (int32_t)vk, mods, plain > 0 ? plain : 0, ch);
}

// The left Ctrl kept back is the person's: no right Alt came behind it.
static inline void win_phys_ctrl_due(WinPhys *p, int32_t wid, HWND h, int32_t held, int composing) {
  KillTimer(h, MB_PHYS_CTRL_TIMER_ID);
  LPARAM lp = p->ctrl;
  p->ctrl = 0;
  if (lp && p->on) win_phys_tell(p, wid, h, VK_CONTROL, lp, 1, held | 2, composing);
}

// A key message, `asked`: the catcher asks for it now. (A release is told where its press was.)
//
// AltGr comes as a left Ctrl of the system's own, then the right Alt, one right behind the other: on a layout that has
// AltGr a left Ctrl waits for the key after it, or till the queue has been empty of input for MB_PHYS_CTRL_MS (a timer's message is
// made only then), and is dropped where that key is the right Alt. (The queue is not looked at: win_altgr.h.)
static inline void win_phys_message(WinPhys *p, int32_t wid, HWND h, WPARAM wp, LPARAM lp, int down, int asked, int32_t held,
                             int composing) {
  if (!key_physical || (!asked && !p->told.count && !p->ctrl)) return;
  // (characters a program types: no key's, their words come as text)
  if (wp == VK_PACKET) return;
  UINT vk = (UINT)wp;
  int extended = (lp & (1L << 24)) != 0;
  int left_ctrl = !extended && win_phys_vk(h, vk, lp) == VK_CONTROL;
  int right_alt = extended && win_phys_vk(h, vk, lp) == VK_MENU;
  int told = win_phys_is_told(p, mb_win_phys_key((uint16_t)vk, (uint32_t)lp));
  if (p->ctrl) {
    if (left_ctrl && down) return;  // (it again)
    if (right_alt && down) {
      KillTimer(h, MB_PHYS_CTRL_TIMER_ID);
      p->ctrl = 0;
    } else {
      win_phys_ctrl_due(p, wid, h, held, composing);
      told = win_phys_is_told(p, mb_win_phys_key((uint16_t)vk, (uint32_t)lp));
    }
  }
  if (down) {
    if (!asked) return;
    if (left_ctrl && !told && mb_win_has_altgr()) {
      // (held with AltGr already down: the system's, again)
      if (GetKeyState(VK_RMENU) < 0) return;
      p->ctrl = lp;
      if (SetTimer(h, MB_PHYS_CTRL_TIMER_ID, MB_PHYS_CTRL_MS, NULL)) return;
      win_phys_ctrl_due(p, wid, h, held, composing);
      return;
    }
  } else if (!told) {
    // (PrintScreen: Windows sends its release alone)
    if (vk != VK_SNAPSHOT || !asked) return;
    win_phys_tell(p, wid, h, vk, lp & 0x01FF0000, 1, held, composing);
  }
  win_phys_tell(p, wid, h, vk, lp, down, held, composing);
}

static inline void win_phys_clear(WinPhys *p, HWND h) {
  if (p->ctrl) KillTimer(h, MB_PHYS_CTRL_TIMER_ID);
  p->ctrl = 0;
  mb_non_mod_keys_clear(&p->told);
}
static inline void win_phys_all_up(WinPhys *p, int32_t wid, HWND h) {
  win_phys_clear(p, h);
  if (key_physical && p->on) key_physical(wid, MB_KEY_PHYS_WINDOWS | MB_KEY_PHYS_ALL_UP, -1, 0, 0, 0, 0);
}
#endif
