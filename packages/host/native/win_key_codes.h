// The app's codes of Windows' keys (ui's key_code_…: 1000 + a character for one that types it), the one table of who
// hands the app a key: the canvas (win_app.c), a key catcher (win_keys.h), a web page with the keyboard (win_web.h).
// Free of the SDK (win_altgr_test.c runs it anywhere).
#ifndef MB_WIN_KEY_CODES_H
#define MB_WIN_KEY_CODES_H

#include <stdint.h>

// (the modifiers' bits: Shift 1, Ctrl 2, Alt 4, Win 8)

// The code of a key that types nothing (or, Enter and Tab, is known by its name), 0 for any other.
static inline int32_t mb_win_key_named(uint32_t vk) {
  switch (vk) {
    case 0x08: return 1;   // VK_BACK
    case 0x2E: return 2;   // VK_DELETE
    case 0x25: return 3;   // VK_LEFT
    case 0x27: return 4;   // VK_RIGHT
    case 0x26: return 5;   // VK_UP
    case 0x28: return 6;   // VK_DOWN
    case 0x0D: return 7;   // VK_RETURN
    case 0x24: return 8;   // VK_HOME
    case 0x23: return 9;   // VK_END
    case 0x21: return 15;  // VK_PRIOR
    case 0x22: return 16;  // VK_NEXT
    case 0x1B: return 17;  // VK_ESCAPE
    case 0x09: return 18;  // VK_TAB
    case 0x2D: return 41;  // VK_INSERT
    case 0x5D: return 54;  // VK_APPS
  }
  return vk >= 0x70 && vk <= 0x7B ? 42 + (int32_t)(vk - 0x70) : 0;  // VK_F1 to VK_F12
}

// The character a key says it is (MapVirtualKeyW's MAPVK_VK_TO_CHAR answer `ch`), lower case, as the app's code: 0 none.
static inline int32_t mb_win_key_char(uint32_t ch) {
  ch &= 0x7FFF;
  if (ch >= 'A' && ch <= 'Z') ch += 'a' - 'A';
  return ch >= 32 ? 1000 + (int32_t)ch : 0;
}

// The code of a key the app is asked about before a web page that has the keyboard, 0 for one that is the page's alone:
// with Ctrl, Alt or Win any key (but Alt+F4, the system's), else Escape, the arrows, Home, End, Page Up, Page Down and
// F1 to F12, as a Mac's host has it (mac_page_keys.h). Tab, Enter, Backspace and Delete by themselves edit the page and
// move about in it.
static inline int32_t mb_win_page_key(uint32_t vk, int32_t mods, uint32_t ch) {
  int32_t named = mb_win_key_named(vk);
  if (vk == 0x73 && (mods & (2 | 4 | 8)) == 4) return 0;
  if (mods & (2 | 4 | 8)) return named ? named : mb_win_key_char(ch);
  return (named >= 3 && named <= 6) || named == 8 || named == 9 || (named >= 15 && named <= 17) ||
                 (named >= 42 && named <= 53)
             ? named
             : 0;
}

#endif
