#ifndef MB_WIN_CLOSING_H
#define MB_WIN_CLOSING_H

// A window the app closed (win_app.c op 3: its tree let go of, cloaked, its WM_CLOSE posted) till it is destroyed:
// what of the messages that come to it meanwhile is the app's no more, as pure decisions shared with
// hotkey_and_single_instance_test.c. Keys, characters and dead keys (WM_KEYFIRST..WM_KEYLAST), the mouse
// (WM_MOUSEFIRST..WM_MOUSELAST), its hover and leave, the capture changing, touch and pen (WM_TOUCH, WM_POINTER*), the
// input method's (WM_IME_*), raw input, focus and activation (WM_SETFOCUS, WM_KILLFOCUS, WM_ACTIVATE, WM_MOUSEACTIVATE),
// the cursor asked for, app commands (a back key), and dropped files: none handed to the app (the window's own undone: its capture released,
// its caret let go). Its close and destroy, painting, sizing and the rest go on as for any window.
static inline int mb_win_closing_drops(unsigned msg) {
  if (msg >= 0x0100u && msg <= 0x0109u) return 1;  // WM_KEYFIRST .. WM_KEYLAST
  if (msg >= 0x0200u && msg <= 0x020Eu) return 1;  // WM_MOUSEFIRST .. WM_MOUSELAST
  if (msg >= 0x0240u && msg <= 0x0257u) return 1;  // WM_TOUCH, WM_POINTER*
  if (msg >= 0x010Du && msg <= 0x010Fu) return 1;  // WM_IME_STARTCOMPOSITION .. WM_IME_COMPOSITION
  if (msg >= 0x0281u && msg <= 0x0291u) return 1;  // WM_IME_SETCONTEXT .. WM_IME_KEYUP
  switch (msg) {
    case 0x0006u:  // WM_ACTIVATE
    case 0x0007u:  // WM_SETFOCUS
    case 0x0008u:  // WM_KILLFOCUS
    case 0x0020u:  // WM_SETCURSOR
    case 0x0021u:  // WM_MOUSEACTIVATE
    case 0x00FFu:  // WM_INPUT
    case 0x0215u:  // WM_CAPTURECHANGED
    case 0x0233u:  // WM_DROPFILES
    case 0x02A1u:  // WM_MOUSEHOVER
    case 0x02A3u:  // WM_MOUSELEAVE
    case 0x0319u:  // WM_APPCOMMAND (a mouse's or keyboard's back key: the app's back)
      return 1;
    default:
      return 0;
  }
}

#endif
