// AltGr on Windows: which keys with it type a character, never a shortcut (win_app.c, win_keys.h, win_views.cpp).
//
// The system says AltGr as Ctrl and Alt: on a keyboard layout that has it, the right Alt comes with a left Ctrl of the
// system's own before it. Only the layout knows whether a key with the two types something ({ is AltGr+B on a Czech
// one, ą is AltGr+A on a Polish one) or is a shortcut (a US layout has no AltGr): it is asked, key by key. The left
// Ctrl and the left Alt held stay a shortcut, whatever the layout types with them.
//
// The rules are free of the SDK (win_altgr_test.c runs them anywhere); what asks the system is below them.
#ifndef MB_WIN_ALTGR_H
#define MB_WIN_ALTGR_H

#include <stdint.h>

// (the modifiers' bits: Shift 1, Ctrl 2, Alt 4, Win 8)

// The character of what ToUnicodeEx answers (`n` and its `u`), 0 where the key types none. A dead key's (n < 0) is its
// own; one after a dead key that does not join it is the last of the two.
static inline uint32_t mb_win_typed_char(const uint16_t *u, int n) {
  if (n < 0) n = 1;
  if (n == 0) return 0;
  uint32_t c = u[n - 1];
  if (c >= 0xDC00u && c <= 0xDFFFu) {
    if (n < 2 || u[n - 2] < 0xD800u || u[n - 2] > 0xDBFFu) return 0;
    return 0x10000u + ((uint32_t)(u[n - 2] - 0xD800u) << 10) + (c - 0xDC00u);
  }
  return c < 0x20u || c == 0x7Fu || (c >= 0xD800u && c <= 0xDBFFu) ? 0 : c;
}

// Whether a key with `mods` can be AltGr's, so its layout is asked: Ctrl and Alt, the Alt the right one. (With Win it is
// the system's or the app's shortcut.)
static inline int mb_win_altgr_asks(int32_t mods, int ralt) { return (mods & (2 | 4 | 8)) == (2 | 4) && ralt; }

// What a key with a character says to the app before the named keys are looked at: `code` 0 nothing here, `paste` the
// clipboard's.
typedef struct {
  int32_t code, mods;
  int paste;
} MbWinKeySay;

// `vk` with `mods` held; `typed` the character AltGr types with it (0: none), `base` the key's own (lower case, 0
// none), `field` a field takes the keys (what is typed comes to it as WM_CHAR).
static inline MbWinKeySay mb_win_key_say(uint32_t vk, int32_t mods, uint32_t typed, uint32_t base, int field) {
  MbWinKeySay r = {0, mods, 0};
  if (typed) {
    r.mods = mods & ~(2 | 4);
    if (!field) r.code = 1000 + (int32_t)typed;
    return r;
  }
  if (!(mods & 2)) return r;
  if (vk == 'A') r.code = 12;
  else if (vk == 'C') r.code = 13;
  else if (vk == 'X') r.code = 14;
  else if (vk == 'V') r.paste = 1;
  // any other Ctrl key with a character: the app's shortcut (1000 + the character, lower case)
  else if (base >= 32) r.code = 1000 + (int32_t)base;
  return r;
}

// Whether a paste of the app's Ctrl+V (a key that types with AltGr is none) is the app's to read for the clipboard's
// HTML: in a document that takes it (`field` taking the keys, its `kind` hostapi's ime_action_rich), with some there, and
// Ctrl alone held (with Shift it is words).
static inline int mb_win_paste_reads_html(int32_t mods, int field, int32_t kind, int has_html) {
  return mods == 2 && field && kind == 8 && has_html;
}

// The modifiers held, as the app is told of them without a key: AltGr held on a layout that has it is neither Ctrl nor
// Alt, nor is its Alt while the system lets go of the Ctrl first. A Ctrl or an Alt held beside AltGr stays: the right
// Ctrl, the left Alt.
static inline int32_t mb_win_mods_told(int32_t mods, int lctrl, int rctrl, int lalt, int ralt, int layout_has) {
  if (!layout_has || !ralt) return mods;
  if (lctrl && !rctrl) mods &= ~2;
  if (!lalt) mods &= ~4;
  return mods;
}

#if defined(_WIN32) && defined(_WINUSER_)
// What `vk` types on layout `hkl` with the keys of `keys` held, in lower case. Asked without changing the keyboard's
// state (the flag's 4, Windows 10 1607 on, which the host needs anyway): a dead key waiting for its letter keeps waiting.
static inline uint32_t mb_win_layout_char(HKL hkl, UINT vk, const BYTE keys[256]) {
  WCHAR u[8] = {0};
  int n = ToUnicodeEx(vk, 0, keys, u, 8, 4, hkl);
  uint32_t c = mb_win_typed_char((const uint16_t *)u, n > 8 ? 8 : n);
  return c && c < 0x10000u ? (uint32_t)(uint16_t)(ULONG_PTR)CharLowerW((LPWSTR)(ULONG_PTR)c) : c;
}

static inline void mb_win_altgr_keys(BYTE keys[256]) {
  keys[VK_CONTROL] = keys[VK_LCONTROL] = keys[VK_MENU] = keys[VK_RMENU] = 0x80;
}

// Whether layout `hkl` has AltGr: some key types something with it (as Chromium's PlatformKeyMap finds it).
static inline int mb_win_layout_has_altgr(HKL hkl) {
  for (int shift = 0; shift < 2; shift++) {
    BYTE keys[256] = {0};
    mb_win_altgr_keys(keys);
    if (shift) keys[VK_SHIFT] = keys[VK_LSHIFT] = 0x80;
    for (UINT vk = 8; vk < 255; vk++)
      if (mb_win_layout_char(hkl, vk, keys)) return 1;
  }
  return 0;
}

// The same of the thread's layout, found once for each it turns to.
static inline int mb_win_has_altgr(void) {
  static HKL of;
  static int has;
  HKL now = GetKeyboardLayout(0);
  if (now != of) {
    of = now;
    has = mb_win_layout_has_altgr(now);
  }
  return has;
}

// The character AltGr types with `vk` now, 0 where it types none or AltGr is not what is held.
static inline uint32_t mb_win_altgr_char(UINT vk, int32_t mods) {
  if (!mb_win_altgr_asks(mods, GetKeyState(VK_RMENU) < 0)) return 0;
  BYTE keys[256];
  if (!GetKeyboardState(keys)) return 0;
  mb_win_altgr_keys(keys);
  return mb_win_layout_char(GetKeyboardLayout(0), vk, keys);
}

// The same of the keys held now. The system says AltGr as its own left Ctrl, then the right Alt: where the Alt is not
// down yet as that Ctrl is handled (or let go of already), the app is told of Ctrl till the Alt's message, right behind
// it, puts it right. No shortcut comes of it. (The queue is never looked at for that Alt: PeekMessageW lets other
// threads' sent messages in, which would run the window procedure again in the middle of a key.)
static inline int32_t mb_win_mods_told_now(int32_t mods) {
  int ralt = GetKeyState(VK_RMENU) < 0 || (GetAsyncKeyState(VK_RMENU) & 0x8000);
  if (!ralt || !mb_win_has_altgr()) return mods;
  return mb_win_mods_told(mods, GetKeyState(VK_LCONTROL) < 0, GetKeyState(VK_RCONTROL) < 0, GetKeyState(VK_LMENU) < 0, 1, 1);
}
#endif

#endif
