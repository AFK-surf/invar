// AltGr typing on Windows (win_altgr.h): what a key with it says to the app, on layouts said here and, on Windows, on
// the system's own and with keys sent through the system.
//   cc -std=c99 -Wall -Wextra -Werror -Ipackages/host/native packages/host/tests/win_altgr_test.c -o target/win_altgr_test
#ifdef _WIN32
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif
#include <windows.h>
#include <imm.h>
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "imm32.lib")
#endif
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "win_altgr.h"
#include "win_key_codes.h"
#include "win_key_physical.h"

static int failed;
#define CHECK(c)                                                       \
  do {                                                                 \
    if (!(c)) {                                                        \
      fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c);     \
      failed = 1;                                                      \
    }                                                                  \
  } while (0)

enum { SHIFT = 1, CTRL = 2, ALT = 4, WIN = 8 };

// A key as the host has it: the layout asked only where AltGr may be held, then what it says.
static MbWinKeySay say(uint32_t vk, int mods, int ralt, uint32_t layout_types, int field) {
  uint32_t base = vk >= 'A' && vk <= 'Z' ? vk + 32 : vk >= '0' && vk <= '9' ? vk : 0;
  return mb_win_key_say(vk, mods, mb_win_altgr_asks(mods, ralt) ? layout_types : 0, base, field);
}
static int is(MbWinKeySay s, int code, int mods, int paste) { return s.code == code && s.mods == mods && s.paste == paste; }

static void rules(void) {
  static const struct { uint32_t vk, types; } typed[] = {
    {'B', '{'}, {'V', '@'}, {'X', '#'},                          // Czech
    {'A', 0x105}, {'C', 0x107}, {'X', 0x17A}, {'V', '@'},        // Polish (V: none there; a layout that types one)
    {'Q', '@'}, {'E', 0x20AC},                                   // German
  };
  for (size_t i = 0; i < sizeof typed / sizeof typed[0]; i++) {
    uint32_t vk = typed[i].vk, c = typed[i].types;
    CHECK(is(say(vk, CTRL | ALT, 1, c, 1), 0, 0, 0));                            // a field: its WM_CHAR alone
    CHECK(is(say(vk, CTRL | ALT, 1, c, 0), 1000 + (int)c, 0, 0));                // none: the character typed
    CHECK(is(say(vk, CTRL | ALT | SHIFT, 1, c, 1), 0, SHIFT, 0));
    CHECK(is(say(vk, CTRL | ALT | SHIFT, 1, c, 0), 1000 + (int)c, SHIFT, 0));
  }
  // left Ctrl and left Alt: a shortcut, whatever the layout types with them
  CHECK(is(say('B', CTRL | ALT, 0, '{', 1), 1000 + 'b', CTRL | ALT, 0));
  CHECK(is(say('Q', CTRL | ALT, 0, '@', 0), 1000 + 'q', CTRL | ALT, 0));
  // a US layout: the right Alt with Ctrl types nothing, a shortcut; so is AltGr with a key it types nothing with
  CHECK(is(say('B', CTRL | ALT, 1, 0, 1), 1000 + 'b', CTRL | ALT, 0));
  CHECK(is(say('B', CTRL | ALT | SHIFT, 1, 0, 1), 1000 + 'b', CTRL | ALT | SHIFT, 0));
  // Win held too: no typing
  CHECK(is(say('Q', CTRL | ALT | WIN, 1, '@', 1), 1000 + 'q', CTRL | ALT | WIN, 0));
  // Ctrl's own, as ever
  CHECK(is(say('A', CTRL, 0, 0, 1), 12, CTRL, 0));
  CHECK(is(say('C', CTRL, 0, 0, 1), 13, CTRL, 0));
  CHECK(is(say('X', CTRL, 0, 0, 1), 14, CTRL, 0));
  CHECK(is(say('V', CTRL, 0, 0, 1), 0, CTRL, 1));
  CHECK(is(say('Z', CTRL | SHIFT, 0, 0, 1), 1000 + 'z', CTRL | SHIFT, 0));
  CHECK(is(say('B', 0, 0, 0, 0), 0, 0, 0));
  // an input method's key (VK_PROCESSKEY), an arrow: nothing here
  CHECK(is(say(0xE5, CTRL | ALT, 1, 0, 1), 0, CTRL | ALT, 0));
  CHECK(is(say(0x25, CTRL | ALT, 1, 0, 1), 0, CTRL | ALT, 0));
}

// The clipboard's HTML is read for the app's own Ctrl+V alone, never for V typed with AltGr.
static int reads_html(int32_t mods, int ralt, uint32_t types, int field, int kind, int has_html) {
  MbWinKeySay s = say('V', mods, ralt, types, field);
  return s.paste && mb_win_paste_reads_html(s.mods, field, kind, has_html);
}

static void paste_html(void) {
  CHECK(reads_html(CTRL, 0, 0, 1, 8, 1));
  CHECK(reads_html(CTRL, 0, '@', 1, 8, 1));                // (a layout that types @ with AltGr+V)
  CHECK(!reads_html(CTRL | ALT, 1, '@', 1, 8, 1));         // AltGr+V: typed
  CHECK(!reads_html(CTRL | ALT | SHIFT, 1, '@', 1, 8, 1));
  CHECK(!reads_html(CTRL | ALT, 1, 0, 1, 8, 1));           // Ctrl+Alt+V where it types nothing: not Ctrl alone
  CHECK(!reads_html(CTRL | ALT, 0, '@', 1, 8, 1));
  CHECK(!reads_html(CTRL | SHIFT, 0, 0, 1, 8, 1));         // as plain text
  CHECK(!reads_html(CTRL, 0, 0, 1, 8, 0));                 // no HTML there
  CHECK(!reads_html(CTRL, 0, 0, 0, 8, 1));                 // no field
  for (int kind = 0; kind < 8; kind++) CHECK(!reads_html(CTRL, 0, 0, 1, kind, 1));  // an ordinary field
}

// The one table of keys (win_key_codes.h), and which of them a web page with the keyboard shares with the app.
static void codes(void) {
  static const struct { uint32_t vk; int code, alone; } keys[] = {
    {0x08, 1, 0}, {0x2E, 2, 0}, {0x25, 3, 1}, {0x27, 4, 1}, {0x26, 5, 1}, {0x28, 6, 1}, {0x0D, 7, 0}, {0x24, 8, 1},
    {0x23, 9, 1}, {0x21, 15, 1}, {0x22, 16, 1}, {0x1B, 17, 1}, {0x09, 18, 0}, {0x2D, 41, 0}, {0x5D, 54, 0},
  };
  for (size_t i = 0; i < sizeof keys / sizeof keys[0]; i++) {
    CHECK(mb_win_key_named(keys[i].vk) == keys[i].code);
    CHECK(mb_win_page_key(keys[i].vk, 0, 0) == (keys[i].alone ? keys[i].code : 0));
    CHECK(mb_win_page_key(keys[i].vk, SHIFT, 0) == (keys[i].alone ? keys[i].code : 0));
    CHECK(mb_win_page_key(keys[i].vk, CTRL, 0) == keys[i].code);
    CHECK(mb_win_page_key(keys[i].vk, ALT | SHIFT, 0) == keys[i].code);
  }
  for (uint32_t f = 0; f < 12; f++) {
    CHECK(mb_win_key_named(0x70 + f) == 42 + (int)f && mb_win_page_key(0x70 + f, 0, 0) == 42 + (int)f);
    CHECK(mb_win_page_key(0x70 + f, ALT, 0) == (f == 3 ? 0 : 42 + (int)f));  // (Alt+F4 the system's)
  }
  CHECK(mb_win_page_key(0x73, CTRL, 0) == 45 && mb_win_page_key(0x73, CTRL | ALT, 0) == 45);
  // characters: typing the page's, with a modifier the app's; the modifiers themselves and an input method's key none
  CHECK(mb_win_page_key('W', 0, 'W') == 0 && mb_win_page_key('W', SHIFT, 'W') == 0);
  CHECK(mb_win_page_key('W', CTRL, 'W') == 1000 + 'w' && mb_win_page_key('5', ALT, '5') == 1000 + '5');
  CHECK(mb_win_page_key(0x20, CTRL, ' ') == 1000 + ' ');
  CHECK(mb_win_key_char(0x80000000u | '^') == 1000 + '^');  // (a dead key's)
  CHECK(mb_win_page_key(0x11, CTRL, 0) == 0 && mb_win_page_key(0x12, ALT, 0) == 0 && mb_win_page_key(0xE5, CTRL, 0) == 0);
}

// Single Alt+<key> WM_SYSKEYDOWN dispatch & WM_SYSCHAR beep suppression (win_key_codes.h).
static void syskeys(void) {
  // System-reserved keys stay with DefWindowProcW when no key catcher is active:
  // bare modifiers (Alt, Shift, Ctrl, Win), Alt+F4, Alt+Tab, Alt+Escape, plain Alt+Space.
  CHECK(mb_win_syskey_reserved(0x12, ALT) == 1);          // VK_MENU
  CHECK(mb_win_syskey_reserved(0xA4, ALT) == 1);          // VK_LMENU
  CHECK(mb_win_syskey_reserved(0xA5, ALT) == 1);          // VK_RMENU
  CHECK(mb_win_syskey_reserved(0x10, SHIFT) == 1);        // VK_SHIFT
  CHECK(mb_win_syskey_reserved(0x11, CTRL) == 1);         // VK_CONTROL
  CHECK(mb_win_syskey_reserved(0x5B, WIN) == 1);          // VK_LWIN
  CHECK(mb_win_syskey_reserved(0x73, ALT) == 1);          // Alt+F4
  CHECK(mb_win_syskey_reserved(0x73, ALT | SHIFT) == 1);  // Alt+Shift+F4
  CHECK(mb_win_syskey_reserved(0x09, ALT) == 1);          // Alt+Tab
  CHECK(mb_win_syskey_reserved(0x09, ALT | SHIFT) == 1);  // Alt+Shift+Tab
  CHECK(mb_win_syskey_reserved(0x1B, ALT) == 1);          // Alt+Escape
  CHECK(mb_win_syskey_reserved(0x1B, ALT | SHIFT) == 1);  // Alt+Shift+Escape
  CHECK(mb_win_syskey_reserved(0x20, ALT) == 1);          // plain Alt+Space (SC_KEYMENU)
  CHECK(mb_win_syskey_reserved(0x20, ALT | SHIFT) == 0);  // Alt+Shift+Space is not SC_KEYMENU

  CHECK(mb_win_syskey_alt_code(0x12, ALT, 0, 0, 0) == 0);
  CHECK(mb_win_syskey_alt_code(0x73, ALT, 0, 0, 0) == 0);
  CHECK(mb_win_syskey_alt_code(0x09, ALT, 0, 0, 0) == 0);
  CHECK(mb_win_syskey_alt_code(0x1B, ALT, 0, 0, 0) == 0);
  CHECK(mb_win_syskey_alt_code(0x20, ALT, ' ', 0, 0) == 0);
  CHECK(mb_win_syskey_alt_code(0x20, ALT | SHIFT, ' ', 0, 0) == 1000 + ' ');

  // Ordinary single Alt+<key> and Alt+Shift+<key> dispatch cleanly when the root window has no HMENU:
  CHECK(mb_win_syskey_alt_code(0xBC, ALT, ',', 0, 0) == 1000 + ',');             // Alt+,
  CHECK(mb_win_syskey_alt_code('Q', ALT, 'Q', 0, 0) == 1000 + 'q');              // Alt+Q
  CHECK(mb_win_syskey_alt_code('Q', ALT | SHIFT, 'Q', 0, 0) == 1000 + 'q');      // Alt+Shift+Q
  CHECK(mb_win_syskey_alt_code('1', ALT, '1', 0, 0) == 1000 + '1');              // Alt+1
  CHECK(mb_win_syskey_alt_code(0x25, ALT, 0, 0, 0) == 3);                        // Alt+Left (when go_back() == 0)
  // Note: win_app.c handles Alt+Right as history forward (code 40) before calling mb_win_syskey_alt_code;
  // this checks the pure helper's generic named-key fallback for VK_RIGHT.
  CHECK(mb_win_syskey_alt_code(0x27, ALT, 0, 0, 0) == 4);
  CHECK(mb_win_syskey_alt_code(0x26, ALT, 0, 0, 0) == 5);                        // Alt+Up
  CHECK(mb_win_syskey_alt_code(0x70, ALT, 0, 0, 0) == 42);                       // Alt+F1
  CHECK(mb_win_syskey_alt_code(0x79, ALT, 0, 0, 0) == 51);                       // Alt+F10
  CHECK(mb_win_syskey_alt_code(0x2D, ALT, 0, 0, 0) == 0);                        // Alt+Insert stays key-catcher-only

  // When the root window has a native Win32 HMENU (top-level or WS_CHILD inside a menu-bearing host),
  // non-key_catching single Alt+<key> must stay with DefWindowProcW so menu mnemonics keep working:
  CHECK(mb_win_syskey_alt_code('F', ALT, 'F', 0, 1) == 0);
  CHECK(mb_win_syskey_alt_code(0xBC, ALT, ',', 0, 1) == 0);
  CHECK(mb_win_syskey_alt_code('Q', ALT, 'Q', 0, 1) == 0);
  CHECK(mb_win_syskey_alt_code(0x20, ALT | SHIFT, ' ', 0, 1) == 0);

  // Non-Alt syskeys (bare F10, Shift+F10 handled separately), Ctrl+Alt / Win chords, and IME composition stay 0:
  CHECK(mb_win_syskey_alt_code(0x79, 0, 0, 0, 0) == 0);                          // bare F10
  CHECK(mb_win_syskey_alt_code(0x79, SHIFT, 0, 0, 0) == 0);                      // Shift+F10 (handled before alt_code)
  CHECK(mb_win_syskey_alt_code('Q', CTRL | ALT, 'Q', 0, 0) == 0);                // Ctrl+Alt+Q (WM_KEYDOWN / AltGr path)
  CHECK(mb_win_syskey_alt_code('Q', ALT | WIN, 'Q', 0, 0) == 0);                 // Alt+Win+Q
  CHECK(mb_win_syskey_alt_code('F', ALT, 'F', 1, 0) == 0);                       // active IME composition
  CHECK(mb_win_syskey_alt_code(0xE5, ALT, 0, 0, 0) == 0);                        // VK_PROCESSKEY

  // WM_SYSCHAR suppression:
  // 1. Unconsumed WM_SYSKEYDOWN (syskey_consumed == 0, e.g. IME composition Alt+F, Alt+F4, VK_INSERT, or
  //    menu-bearing host Alt+F) must NEVER suppress WM_SYSCHAR:
  CHECK(mb_win_syschar_suppress('f', ALT, 0, 0, 0) == 0);
  CHECK(mb_win_syschar_suppress(',', ALT, 0, 0, 0) == 0);
  CHECK(mb_win_syschar_suppress(' ', ALT, 0, 0, 0) == 0);
  CHECK(mb_win_syschar_suppress(' ', ALT, 1, 0, 0) == 0);
  CHECK(mb_win_syschar_suppress('f', ALT, 0, 1, 0) == 0);

  // 2. Consumed WM_SYSKEYDOWN (syskey_consumed == 1): suppress beep on menuless windows for Alt+, / Alt+Q /
  //    Alt+Shift+Space, preserve plain Alt+Space SC_KEYMENU outside key_catching, preserve HMENU mnemonics
  //    outside key_catching, and suppress all (including Alt+Space & HMENU) inside active key_catching:
  CHECK(mb_win_syschar_suppress(',', ALT, 0, 0, 1) == 1);                        // Alt+, -> suppress beep
  CHECK(mb_win_syschar_suppress('q', ALT, 0, 0, 1) == 1);                        // Alt+Q -> suppress beep
  CHECK(mb_win_syschar_suppress(' ', ALT, 0, 0, 1) == 0);                        // Alt+Space (normal) -> keep SC_KEYMENU
  CHECK(mb_win_syschar_suppress(' ', ALT | SHIFT, 0, 0, 1) == 1);                // Alt+Shift+Space -> suppress beep
  CHECK(mb_win_syschar_suppress(' ', ALT, 1, 0, 1) == 1);                        // Alt+Space (key_catching) -> suppress
  CHECK(mb_win_syschar_suppress(',', ALT, 1, 1, 1) == 1);                        // key_catching wins even with HMENU
  CHECK(mb_win_syschar_suppress('f', ALT, 0, 1, 1) == 0);                        // real HMENU outside key_catching -> keep
}

static void chars(void) {
  const uint16_t brace[] = {'{'}, dead[] = {'~', '~'}, ctrl[] = {2}, del[] = {0x7F}, pair[] = {0xD83D, 0xDE00}, half[] = {0xDE00};
  CHECK(mb_win_typed_char(brace, 1) == '{');
  CHECK(mb_win_typed_char(brace, 0) == 0);
  CHECK(mb_win_typed_char(dead, -1) == '~');  // a dead key types too: no shortcut
  CHECK(mb_win_typed_char(dead, 2) == '~');
  CHECK(mb_win_typed_char(ctrl, 1) == 0);     // Ctrl+B's control character is no typing
  CHECK(mb_win_typed_char(del, 1) == 0);
  CHECK(mb_win_typed_char(pair, 2) == 0x1F600);
  CHECK(mb_win_typed_char(pair, 1) == 0);
  CHECK(mb_win_typed_char(half, 1) == 0);
}

// A key message's place: Chromium's scan codes, and the few Windows says another way.
static void places(void) {
  static const struct { uint32_t scan; int extended; int32_t place; } of[] = {
      {0x1E, 0, 0x1E},   {0x1C, 1, 0xE01C}, {0x1D, 1, 0xE01D}, {0x36, 0, 0x36}, {0x36, 1, 0x36},
      {0x37, 1, 0xE037}, {0x54, 0, 0xE037}, {0x45, 0, 0x45},   {0x46, 1, 0x45}, {0x45, 1, 0xE045}, {0, 0, -1}, {0, 1, -1}};
  for (size_t i = 0; i < sizeof of / sizeof of[0]; i++)
    CHECK(mb_win_phys_scan(1u | of[i].scan << 16 | (of[i].extended ? 1u << 24 : 0)) == of[i].place);
}

static void told(void) {
  // AltGr once its Alt is down, and as the system lets go of it: its Ctrl first. No Ctrl or Alt told.
  CHECK(mb_win_mods_told(CTRL | ALT, 1, 0, 0, 1, 1) == 0);
  CHECK(mb_win_mods_told(CTRL | ALT | SHIFT, 1, 0, 0, 1, 1) == SHIFT);
  CHECK(mb_win_mods_told(ALT, 0, 0, 0, 1, 1) == 0);
  // a layout with none: both as they are
  CHECK(mb_win_mods_told(CTRL | ALT, 1, 0, 0, 1, 0) == (CTRL | ALT));
  // the left two, on a layout with AltGr; a Ctrl or an Alt beside AltGr
  CHECK(mb_win_mods_told(CTRL, 1, 0, 0, 0, 1) == CTRL);
  CHECK(mb_win_mods_told(CTRL | ALT, 1, 0, 1, 0, 1) == (CTRL | ALT));
  CHECK(mb_win_mods_told(CTRL | ALT, 1, 1, 0, 1, 1) == CTRL);
  CHECK(mb_win_mods_told(CTRL | ALT, 1, 0, 1, 1, 1) == ALT);
}

#ifdef _WIN32
static HKL layout(const wchar_t *id, WORD lang) {
  HKL h = LoadKeyboardLayoutW(id, KLF_NOTELLSHELL);
  if (!h || LOWORD((DWORD_PTR)h) != lang) {
    fprintf(stderr, "FAIL layout %ls not loaded (%p)\n", id, (void *)h);
    failed = 1;
    return NULL;
  }
  return h;
}

static uint32_t altgr_on(HKL h, UINT vk, int shift) {
  BYTE keys[256] = {0};
  mb_win_altgr_keys(keys);
  if (shift) keys[VK_SHIFT] = keys[VK_LSHIFT] = 0x80;
  return mb_win_layout_char(h, vk, keys);
}

static void layouts(HKL cz, HKL pl, HKL de, HKL us) {
  if (cz) {
    CHECK(mb_win_layout_has_altgr(cz));
    CHECK(altgr_on(cz, 'B', 0) == '{');
  }
  if (pl) {
    CHECK(mb_win_layout_has_altgr(pl));
    CHECK(altgr_on(pl, 'A', 0) == 0x105 && altgr_on(pl, 'C', 0) == 0x107 && altgr_on(pl, 'X', 0) == 0x17A);
    CHECK(altgr_on(pl, 'A', 1) == 0x105);  // (lower case, Shift said beside it)
    CHECK(altgr_on(pl, 'V', 0) == 0);
  }
  if (de) {
    CHECK(altgr_on(de, 'Q', 0) == '@' && altgr_on(de, 'E', 0) == 0x20AC);
    CHECK(altgr_on(de, 'B', 0) == 0);
    // a dead key waiting for its letter still waits once the layout was asked: ^, asked, a gives â
    BYTE none[256] = {0};
    WCHAR u[8];
    CHECK(ToUnicodeEx(VK_OEM_5, 0, none, u, 8, 0, de) == -1);
    CHECK(mb_win_layout_has_altgr(de) && altgr_on(de, 'Q', 0));
    CHECK(ToUnicodeEx('A', 0, none, u, 8, 0, de) == 1 && u[0] == 0xE2);
  }
  if (us) {
    CHECK(!mb_win_layout_has_altgr(us));
    for (UINT vk = 'A'; vk <= 'Z'; vk++) CHECK(altgr_on(us, vk, 0) == 0);
  }
}

// ---- keys sent through the system to a window that takes them as the host does ----

static int32_t told_of[32];
static int told_n, alt_at, keys_n, chars_n, ups_n;  // (alt_at: the first told as an Alt went down, or later)
static MbWinKeySay last_say;
static WCHAR last_char;

static int32_t held(void) {
  return (GetKeyState(VK_SHIFT) < 0 ? SHIFT : 0) | (GetKeyState(VK_CONTROL) < 0 ? CTRL : 0) | (GetKeyState(VK_MENU) < 0 ? ALT : 0);
}

static LRESULT CALLBACK proc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
  int down = msg == WM_KEYDOWN || msg == WM_SYSKEYDOWN, up = msg == WM_KEYUP || msg == WM_SYSKEYUP;
  ups_n += up;
  if ((down || up) && (wp == VK_CONTROL || wp == VK_MENU || wp == VK_SHIFT)) {
    if (down && wp == VK_MENU && alt_at < 0) alt_at = told_n;
    if (told_n < 32) told_of[told_n++] = mb_win_mods_told_now(held());
    return 0;
  }
  if (down) {
    int32_t mods = held();
    last_say = mb_win_key_say((uint32_t)wp, mods, mb_win_altgr_char((UINT)wp, mods), wp >= 'A' && wp <= 'Z' ? (uint32_t)wp + 32 : 0, 1);
    keys_n++;
    return 0;
  }
  if (msg == WM_CHAR && wp >= 32) {
    last_char = (WCHAR)wp;
    chars_n++;
    return 0;
  }
  return DefWindowProcW(h, msg, wp, lp);
}

static void send_half(const WORD *vks, int n, int up) {
  INPUT in[8];
  memset(in, 0, sizeof in);
  for (int i = 0; i < n; i++) {
    WORD vk = vks[up ? n - 1 - i : i];
    in[i].type = INPUT_KEYBOARD;
    in[i].ki.wVk = vk;
    in[i].ki.wScan = (WORD)MapVirtualKeyW(vk, MAPVK_VK_TO_VSC);
    in[i].ki.dwFlags = (up ? KEYEVENTF_KEYUP : 0) | (vk == VK_RMENU || vk == VK_RCONTROL ? KEYEVENTF_EXTENDEDKEY : 0);
  }
  CHECK(SendInput((UINT)n, in, sizeof(INPUT)) == (UINT)n);
}

static void pump(int ups) {
  // (till that many are up, and a moment more for what comes with the last)
  ULONGLONG until = GetTickCount64() + 2000;
  for (int quiet = 0; quiet < 3 && GetTickCount64() < until; quiet = ups_n >= ups ? quiet + 1 : 0) {
    MSG m;
    while (PeekMessageW(&m, NULL, 0, 0, PM_REMOVE)) {
      TranslateMessage(&m);
      DispatchMessageW(&m);
    }
    MsgWaitForMultipleObjects(0, NULL, FALSE, 10, QS_ALLINPUT);
  }
}

// The keys pressed in order and let go of in the other: all before the window sees the first, or `held` a while.
static void send_keys(const WORD *vks, int n, int held_down) {
  told_n = keys_n = chars_n = ups_n = 0;
  alt_at = -1;
  memset(&last_say, 0, sizeof last_say);
  last_char = 0;
  send_half(vks, n, 0);
  if (held_down) pump(0);
  send_half(vks, n, 1);
  pump(n);
}

static int32_t told_from(int at) {
  int32_t all = 0;
  for (int i = at < 0 ? 0 : at; i < told_n; i++) all |= told_of[i];
  return all & (CTRL | ALT);
}

static void print_keys(const char *what) {
  fprintf(stderr, "%s: keys %d (code %d, mods %d, paste %d), chars %d (last %04x), held %d, Alt down at %d, told", what, keys_n,
          (int)last_say.code, (int)last_say.mods, last_say.paste, chars_n, (unsigned)last_char, (int)held(), alt_at);
  for (int i = 0; i < told_n; i++) fprintf(stderr, " %d", (int)told_of[i]);
  fprintf(stderr, "\n");
}

// AltGr with a key that types: its character once and no shortcut; from its Alt's going down on no Ctrl or Alt told, the
// Ctrl let go of before it included, and none left at the end. (How many are told is the system's: turning to another
// layout, it lets go of a Ctrl of its own.)
static void altgr_types(const char *what, WORD vk, WCHAR c, int held_down) {
  const WORD vks[] = {VK_RMENU, vk};
  send_keys(vks, 2, held_down);
  int ok = keys_n == 1 && last_say.code == 0 && !last_say.paste && last_say.mods == 0 && chars_n == 1 && last_char == c &&
           alt_at >= 0 && !told_from(alt_at) && told_n > 0 && told_of[told_n - 1] == 0 && held() == 0;
  if (!ok) print_keys(what);
  CHECK(ok);
}

// Ctrl, an Alt and B that are no AltGr: the app's shortcut.
static void ctrl_alt_b(const char *what, WORD alt) {
  const WORD vks[] = {VK_LCONTROL, alt, 'B'};
  send_keys(vks, 3, 0);
  int ok = told_from(0) == (CTRL | ALT) && keys_n == 1 && last_say.code == 1000 + 'b' && last_say.mods == (CTRL | ALT) &&
           chars_n == 0 && held() == 0;
  if (!ok) print_keys(what);
  CHECK(ok);
}

static void sent(HKL cz, HKL pl, HKL de, HKL us) {
  WNDCLASSW wc = {0};
  wc.lpfnWndProc = proc;
  wc.hInstance = GetModuleHandleW(NULL);
  wc.lpszClassName = L"invar.altgr.test";
  RegisterClassW(&wc);
  HWND h = CreateWindowExW(WS_EX_TOPMOST, wc.lpszClassName, L"altgr", WS_POPUP | WS_VISIBLE, 10, 10, 80, 60, NULL, NULL, wc.hInstance, NULL);
  SetForegroundWindow(h);
  SetFocus(h);
  if (!h || GetForegroundWindow() != h || GetFocus() != h) {
    printf("win_altgr_test: keys through the system NOT TESTED (its window is not in front)\n");
    if (h) DestroyWindow(h);
    return;
  }
  // (each let go of at once, and held a while)
  if (cz) {
    ActivateKeyboardLayout(cz, 0);
    for (int i = 0; i < 40; i++) altgr_types("Czech AltGr+B", 'B', L'{', i & 1);
    for (int i = 0; i < 2; i++) altgr_types("Czech AltGr+V", 'V', L'@', i);
  }
  if (pl) {
    ActivateKeyboardLayout(pl, 0);
    for (int i = 0; i < 2; i++) {
      altgr_types("Polish AltGr+A", 'A', 0x105, i);
      altgr_types("Polish AltGr+C", 'C', 0x107, i);
      altgr_types("Polish AltGr+X", 'X', 0x17A, i);
    }
    ctrl_alt_b("Polish left Ctrl+Alt+B", VK_LMENU);
  }
  if (de) {
    ActivateKeyboardLayout(de, 0);
    for (int i = 0; i < 2; i++) altgr_types("German AltGr+Q", 'Q', L'@', i);
  }
  if (us) {
    ActivateKeyboardLayout(us, 0);
    ctrl_alt_b("US Ctrl+right Alt+B", VK_RMENU);
  }
  DestroyWindow(h);
  printf("win_altgr_test: keys through the system tested\n");
}

// ---- the keys as the keyboard has them (win_key_physical.h) ----

// `+` down, `-` up, the place, `/` the modifiers, `:` what it types, `=` what it types with nothing held, `r` a repeat;
// `^` before a dead key's, `G` AltGr's
static char phys_said[512];
static WinPhys phys;
static WPARAM phys_char;  // the last character the system made

static void phys_cb(int32_t wid, int32_t flags, int32_t scan, int32_t native, int32_t mods, int32_t plain, int32_t ch) {
  CHECK(wid == 7 && (flags & 0xF00) == MB_KEY_PHYS_WINDOWS && native > 0);
  char at[64], *p = at;
  p += snprintf(p, 40, "%s%c%X/%d", phys_said[0] ? " " : "", flags & MB_KEY_PHYS_DOWN ? '+' : '-', (unsigned)scan, (int)(mods & 15));
  if (ch == MB_KEY_PHYS_DEAD) *p++ = '^';
  else if (ch == MB_KEY_PHYS_ALTGR) *p++ = 'G';
  else if (ch) *p++ = ':', *p++ = (char)ch;
  if (plain) *p++ = '=', *p++ = (char)plain;
  if (flags & MB_KEY_PHYS_REPEAT) *p++ = 'r';
  *p = 0;
  if (strlen(phys_said) + strlen(at) < sizeof phys_said) memcpy(phys_said + strlen(phys_said), at, strlen(at) + 1);
}
static LRESULT CALLBACK phys_proc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
  int down = msg == WM_KEYDOWN || msg == WM_SYSKEYDOWN, up = msg == WM_KEYUP || msg == WM_SYSKEYUP;
  if (down || up) {
    ups_n += up;
    win_phys_message(&phys, 7, h, wp, lp, down, phys.on, mb_win_mods_told_now(held()), 0);
    return 0;
  }
  if (msg == WM_CHAR) phys_char = wp;
  if (msg == WM_TIMER && wp == MB_PHYS_CTRL_TIMER_ID) {
    win_phys_ctrl_due(&phys, 7, h, mb_win_mods_told_now(held()), 0);
    return 0;
  }
  return DefWindowProcW(h, msg, wp, lp);
}
// (`scan` with 0xE000: extended)
typedef struct { WORD vk, scan; int up; } Sent;
static void phys_send(const Sent *keys, int n, int apart, const char *want, int line) {
  phys_said[0] = 0;
  int ups = 0;
  ups_n = 0;
  for (int i = 0; i < n; i++) {
    INPUT in = {0};
    in.type = INPUT_KEYBOARD;
    in.ki.wVk = keys[i].vk;
    in.ki.wScan = (WORD)(keys[i].scan & 0xFF);
    in.ki.dwFlags = (keys[i].up ? KEYEVENTF_KEYUP : 0) | ((keys[i].scan & 0xE000) ? KEYEVENTF_EXTENDEDKEY : 0);
    CHECK(SendInput(1, &in, sizeof in) == 1);
    ups += keys[i].up;
    if (apart) pump(0);
  }
  pump(ups);
  if (strcmp(phys_said, want)) {
    fprintf(stderr, "FAIL %s:%d: \"%s\", not \"%s\"%s\n", __FILE__, line, phys_said, want, apart ? " (held a while)" : "");
    failed = 1;
  }
}
#define SENT(want, ...)                                                                                   \
  do {                                                                                                    \
    const Sent keys_[] = {__VA_ARGS__};                                                                   \
    for (int apart_ = 0; apart_ < 2; apart_++) phys_send(keys_, (int)(sizeof keys_ / sizeof keys_[0]), apart_, want, __LINE__); \
  } while (0)

static void physical(HKL de, HKL us) {
  WNDCLASSW wc = {0};
  wc.lpfnWndProc = phys_proc;
  wc.hInstance = GetModuleHandleW(NULL);
  wc.lpszClassName = L"invar.phys.test";
  RegisterClassW(&wc);
  HWND h = CreateWindowExW(WS_EX_TOPMOST, wc.lpszClassName, L"phys", WS_POPUP | WS_VISIBLE, 10, 10, 80, 60, NULL, NULL, wc.hInstance, NULL);
  SetForegroundWindow(h);
  SetFocus(h);
  if (!h || GetForegroundWindow() != h || GetFocus() != h) {
    printf("win_altgr_test: physical keys NOT TESTED (its window is not in front)\n");
    if (h) DestroyWindow(h);
    return;
  }
  key_physical = phys_cb;
  phys.on = 1;
  if (de) {
    ActivateKeyboardLayout(de, 0);
    // AltGr: no Ctrl of the system's, nor Ctrl or Alt held
    SENT("+E038/0G +10/0:@=q -10/0:@=q -E038/0G", {VK_RMENU, 0xE038, 0}, {'Q', 0x10, 0}, {'Q', 0x10, 1}, {VK_RMENU, 0xE038, 1});
    // a left Ctrl of the person's, alone and with a key; the right one
    SENT("+1D/2 -1D/0", {VK_LCONTROL, 0x1D, 0}, {VK_LCONTROL, 0x1D, 1});
    SENT("+1D/2 +2E/2:c=c -2E/2:c=c -1D/0", {VK_LCONTROL, 0x1D, 0}, {'C', 0x2E, 0}, {'C', 0x2E, 1}, {VK_LCONTROL, 0x1D, 1});
    SENT("+E01D/2 +2E/2:c=c -2E/2:c=c -E01D/0", {VK_RCONTROL, 0xE01D, 0}, {'C', 0x2E, 0}, {'C', 0x2E, 1}, {VK_RCONTROL, 0xE01D, 1});
    // Z where a US keyboard has Y; a dead key, which leaves the one after it as it is
    SENT("+15/0:z=z -15/0:z=z", {'Z', 0x15, 0}, {'Z', 0x15, 1});
    SENT("+D/0^ -D/0^ +12/0:e=e -12/0:e=e", {VK_OEM_6, 0x0D, 0}, {VK_OEM_6, 0x0D, 1}, {'E', 0x12, 0}, {'E', 0x12, 1});
    // (typed, the two still join)
    CHECK(phys_char == 0xE9);
    // a dead key made with Shift, and a key held before it let go of after it
    SENT("+1E/0:a=a +2A/1 +D/1^ -D/1^ -2A/0 -1E/0:a=a +12/0:e=e -12/0:e=e", {'A', 0x1E, 0}, {VK_LSHIFT, 0x2A, 0},
         {VK_OEM_6, 0x0D, 0}, {VK_OEM_6, 0x0D, 1}, {VK_LSHIFT, 0x2A, 1}, {'A', 0x1E, 1}, {'E', 0x12, 0}, {'E', 0x12, 1});
    CHECK(phys_char == 0xE8);
  }
  if (us) {
    ActivateKeyboardLayout(us, 0);
    SENT("+1D/2 +E038/6 -E038/2 -1D/0", {VK_LCONTROL, 0x1D, 0}, {VK_RMENU, 0xE038, 0}, {VK_RMENU, 0xE038, 1}, {VK_LCONTROL, 0x1D, 1});
    // both Shifts, each its own (the system lets go of one with the other's going: what is said of them is as they went)
    SENT("+2A/1 +1E/1:A=a -1E/1:A=a -2A/0", {VK_LSHIFT, 0x2A, 0}, {'A', 0x1E, 0}, {'A', 0x1E, 1}, {VK_LSHIFT, 0x2A, 1});
    // a repeat (seen one at a time: the system makes one message of those still waiting)
    const Sent again[] = {{'A', 0x1E, 0}, {'A', 0x1E, 0}, {'A', 0x1E, 1}};
    phys_send(again, 3, 1, "+1E/0:a=a +1E/0:a=ar -1E/0:a=a", __LINE__);
    SENT("+36/1 -36/0", {VK_RSHIFT, 0x36, 0}, {VK_RSHIFT, 0x36, 1});
    // the pad's 1, Num Lock on and off; an arrow and the pad's Enter
    SENT("+4F/0:1=1 -4F/0:1=1", {VK_NUMPAD1, 0x4F, 0}, {VK_NUMPAD1, 0x4F, 1});
    SENT("+4F/0 -4F/0", {VK_END, 0x4F, 0}, {VK_END, 0x4F, 1});
    SENT("+E04F/0 -E04F/0 +E01C/0 -E01C/0", {VK_END, 0xE04F, 0}, {VK_END, 0xE04F, 1}, {VK_RETURN, 0xE01C, 0}, {VK_RETURN, 0xE01C, 1});
    // let go of with the window: nothing of the real release; not asked: nothing
    phys_said[0] = 0;
    const WORD a[] = {'A'};
    send_half(a, 1, 0);
    pump(0);
    CHECK(phys.told.count == 1);
    win_phys_clear(&phys, h);
    phys_said[0] = 0;
    ups_n = 0;
    send_half(a, 1, 1);
    pump(1);
    CHECK(!phys_said[0]);
    phys.on = 0;
    SENT("", {VK_LCONTROL, 0x1D, 0}, {'C', 0x2E, 0}, {'C', 0x2E, 1}, {VK_LCONTROL, 0x1D, 1});
  }
  key_physical = NULL;
  DestroyWindow(h);
  printf("win_altgr_test: physical keys tested\n");
}
#endif

int main(void) {
  rules();
  places();
  paste_html();
  codes();
  syskeys();
  chars();
  told();
#ifdef _WIN32
  HKL was = GetKeyboardLayout(0);
  HKL cz = layout(L"00000405", 0x0405), pl = layout(L"00000415", 0x0415), de = layout(L"00000407", 0x0407);
  HKL us = layout(L"00000409", 0x0409);
  layouts(cz, pl, de, us);
  sent(cz, pl, de, us);
  physical(de, us);
  ActivateKeyboardLayout(was, 0);
  if (cz && cz != was) UnloadKeyboardLayout(cz);
  if (pl && pl != was) UnloadKeyboardLayout(pl);
  if (de && de != was) UnloadKeyboardLayout(de);
#endif
  if (!failed) printf("win_altgr_test: ok\n");
  return failed;
}
