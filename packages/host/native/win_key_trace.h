#ifndef MB_WIN_KEY_TRACE_H
#define MB_WIN_KEY_TRACE_H

// Which keys INVAR_FG_TRACE may name in its log (win_app.c: a key at a window's procedure, a key handed to the app),
// shared with hotkey_and_single_instance_test.c. A short list of keys that type nothing, named; every other key,
// whatever it is (a letter, a digit, the number pad, an input method's VK_PROCESSKEY, one this list never thought of),
// only as "char", and no scan code ever: what the person types never reaches the log.

// Escape, Enter, Tab, Backspace, Delete, the arrows, Home, End, Page Up, Page Down, F1-F24, Shift, Ctrl, Alt and the
// Windows keys (either side): by their Win32 virtual-key numbers.
static inline int mb_win_trace_vk_named(unsigned vk) {
  switch (vk) {
    case 0x1B: case 0x0D: case 0x09: case 0x08: case 0x2E:  // Escape, Enter, Tab, Backspace, Delete
    case 0x25: case 0x26: case 0x27: case 0x28:             // the arrows
    case 0x24: case 0x23: case 0x21: case 0x22:             // Home, End, Page Up, Page Down
    case 0x10: case 0x11: case 0x12:                        // Shift, Ctrl, Alt
    case 0xA0: case 0xA1: case 0xA2: case 0xA3: case 0xA4: case 0xA5:  // each of them by side
    case 0x5B: case 0x5C:                                   // the Windows keys
      return 1;
    default:
      return vk >= 0x70 && vk <= 0x87;  // F1-F24
  }
}

// The app's key codes (win_app.c key_down) of those same keys: Backspace 1, Delete 2, the arrows 3-6, Enter 7, Home 8,
// End 9, Page Up 15, Page Down 16, Escape 17, Tab 18, F1-F12 42-53. Any other (Ctrl+A/C/X's 12-14, the menu key's, a
// character's) is not named.
static inline int mb_win_trace_code_named(int code) {
  return (code >= 1 && code <= 9) || code == 15 || code == 16 || code == 17 || code == 18 || (code >= 42 && code <= 53);
}

#endif
