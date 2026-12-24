// A key catcher's Windows keys. The shell takes Win+K, Win+R and Win+arrows before WM_KEYDOWN reaches the window.
// While the catcher owns the foreground canvas, keep those keys from the shell and post their codes to our queue.
// Never call the app from the low-level hook: its work must finish before LowLevelHooksTimeout.

#include "win_altgr.h"

#ifndef KEYS_CATCHING
static int key_catching;
#define KEYS_CATCHING(h) ((void)(h), key_catching)
#define KEYS_SET_CATCHING(on) (key_catching = (on) != 0)
#endif
static HHOOK catch_hook;
static int catch_win_held;
static unsigned char catch_pressed[256];
static int catch_pressed_code[256];
static HWND catch_pressed_hwnd[256];

static int mods_now(void) {
  return (GetKeyState(VK_SHIFT) < 0 ? 1 : 0) | (GetKeyState(VK_CONTROL) < 0 ? 2 : 0) |
         (GetKeyState(VK_MENU) < 0 ? 4 : 0) |
         ((catch_win_held || GetKeyState(VK_LWIN) < 0 || GetKeyState(VK_RWIN) < 0) ? 8 : 0);
}

// The modifiers held now, as the app is told of them without a key (win_altgr.h).
static int mods_told(void) { return mb_win_mods_told_now(mods_now()); }

// A named key, or a character with Ctrl, Alt or Win (1000 + it, lower case).
// One AltGr types a character with (`typed`, win_altgr.h) falls through to WM_CHAR.
static int catch_code(WPARAM vk, int mods, int typed) {
  int code = 0;
  switch (vk) {
    case VK_BACK: code = 1; break;
    case VK_DELETE: code = 2; break;
    case VK_LEFT: code = 3; break;
    case VK_RIGHT: code = 4; break;
    case VK_UP: code = 5; break;
    case VK_DOWN: code = 6; break;
    case VK_RETURN: code = 7; break;
    case VK_HOME: code = 8; break;
    case VK_END: code = 9; break;
    case VK_PRIOR: code = 15; break;
    case VK_NEXT: code = 16; break;
    case VK_ESCAPE: code = 17; break;
    case VK_TAB: code = 18; break;
    case VK_APPS: code = 54; break;
    case VK_INSERT: code = mods == 1 ? 0 : 41; break; // leave Shift+Insert to local paste_key (Raycast / clipboard managers)
    default:
      // Leave Alt+F4 (without Ctrl/Win) to DefWindowProc so it still closes the window like macOS ⌘Q.
      if (vk == VK_F4 && (mods & 4) && !(mods & (2 | 8))) return 0;
      if (vk >= VK_F1 && vk <= VK_F12) code = 42 + (int)(vk - VK_F1);
      break;
  }
  if (!code && (mods & (2 | 4 | 8)) && ((mods & 8) || !typed)) {
    UINT ch = MapVirtualKeyW((UINT)vk, MAPVK_VK_TO_CHAR) & 0x7FFF;
    if (ch >= 'A' && ch <= 'Z') ch += 'a' - 'A';
    if (ch >= 32) code = 1000 + (int)ch;
  }
  return code;
}

static int catch_vk_code(WPARAM vk, int *out_mods) {
  int mods = mods_now();
  if (out_mods) *out_mods = mods;
  return catch_code(vk, mods, mb_win_altgr_char((UINT)vk, mods) != 0);
}

// Which windows are the run's (KEYS_OURS: win_app.c's windows of one run; else the one, hwnd) and whether one's canvas
// has a field taking keys with nothing composed in it (KEYS_TYPING: else ime_active, marked_len)
#ifndef KEYS_OURS
#define KEYS_OURS(h) ((h) == hwnd)
#define KEYS_TYPING(h) (ime_active && !marked_len)
#endif

// The window of the run in front, its canvas focused, a key catcher in it (NULL: none)
static HWND catch_window(void) {
  HWND h = GetForegroundWindow();
  return h && KEYS_CATCHING(h) && GetFocus() == h && KEYS_OURS(h) && KEYS_TYPING(h) ? h : NULL;
}
static int catch_canvas(void) { return catch_window() != NULL; }

static LRESULT CALLBACK catch_keyboard(int n, WPARAM kind, LPARAM data) {
  if (n != HC_ACTION) return CallNextHookEx(catch_hook, n, kind, data);
  const KBDLLHOOKSTRUCT *key = (const KBDLLHOOKSTRUCT *)data;
  DWORD vk = key->vkCode;
  int down = kind == WM_KEYDOWN || kind == WM_SYSKEYDOWN;
  int up = kind == WM_KEYUP || kind == WM_SYSKEYUP;
  if (!down && !up) return CallNextHookEx(catch_hook, n, kind, data);
  int win = vk == VK_LWIN ? 1 : vk == VK_RWIN ? 2 : 0;
  if (win && up && (catch_win_held & win)) {
    catch_win_held &= ~win;
    return 1;
  }
  if (vk < 256 && up && catch_pressed[vk]) {
    int code = catch_pressed_code[vk];
    HWND target = catch_pressed_hwnd[vk];
    catch_pressed[vk] = 0;
    catch_pressed_code[vk] = 0;
    catch_pressed_hwnd[vk] = NULL;
#ifdef WM_MB_CAUGHT_KEY_UP
    if (code && target) {
      int mods = (catch_win_held ? 8 : 0) | (GetAsyncKeyState(VK_SHIFT) < 0 ? 1 : 0) |
                 (GetAsyncKeyState(VK_CONTROL) < 0 ? 2 : 0) | (GetAsyncKeyState(VK_MENU) < 0 ? 4 : 0);
      PostMessageW(target, WM_MB_CAUGHT_KEY_UP, (WPARAM)code, (LPARAM)mods);
    }
#else
    (void)code;
    (void)target;
#endif
    return 1;
  }
  if (!catch_canvas()) return CallNextHookEx(catch_hook, n, kind, data);
  if (win && down) {
    catch_win_held |= win;
    return 1;
  }
  if (down && catch_win_held) {
    // This callback precedes the key's async state update. Track Win ourselves (it never enters the queue), and
    // read the other modifiers already held, rather than GetKeyState's state of the last dequeued message.
    int mods = 8 | (GetAsyncKeyState(VK_SHIFT) < 0 ? 1 : 0) | (GetAsyncKeyState(VK_CONTROL) < 0 ? 2 : 0) |
               (GetAsyncKeyState(VK_MENU) < 0 ? 4 : 0);
    int code = catch_code(vk, mods, 0);
    HWND target = catch_window();
    if (code && target && PostMessageW(target, WM_MB_CAUGHT_KEY, (WPARAM)code, (LPARAM)mods)) {
      if (vk < 256) {
        catch_pressed[vk] = 1;
        catch_pressed_code[vk] = code;
        catch_pressed_hwnd[vk] = target;
      }
      return 1;
    }
  }
  return CallNextHookEx(catch_hook, n, kind, data);
}

// Installed only while a key catcher has the canvas's focus. Closing it or leaving the window restores the shell.
static void catch_keys_focus(int focused) {
  HWND h = GetForegroundWindow();
  if (focused && h && KEYS_OURS(h) && KEYS_CATCHING(h)) {
    if (!catch_hook) catch_hook = SetWindowsHookExW(WH_KEYBOARD_LL, catch_keyboard, GetModuleHandleW(NULL), 0);
  } else {
    if (catch_hook) UnhookWindowsHookEx(catch_hook);
    catch_hook = NULL;
    catch_win_held = 0;
    memset(catch_pressed, 0, sizeof catch_pressed);
    memset(catch_pressed_code, 0, sizeof catch_pressed_code);
    memset(catch_pressed_hwnd, 0, sizeof catch_pressed_hwnd);
  }
}

void mb_host_key_catch(int32_t on) {
  KEYS_SET_CATCHING(on);
  HWND h = GetForegroundWindow();
  catch_keys_focus(h && GetFocus() == h && KEYS_OURS(h) && KEYS_CATCHING(h));
}
