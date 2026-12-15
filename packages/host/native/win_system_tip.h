// The system's own hover tip on Windows (@hostapi.system_tip, HTML's `title`): a tooltip control (TOOLTIPS_CLASSW)
// owned by the window, one tool over the box the app says (its client area's pixels: the box's points times the
// window's scale), its words the app's. The control itself watches the mouse over the window (TTF_SUBCLASS) and keeps
// the system's own delays (none set here: no TTM_SETDELAYTIME), its own place and look. The box or the words changed,
// the old tool is taken away and a new one added (so the control waits its own initial delay anew); a mouse resting
// in the new tool's box is handed to the control at once (TTM_RELAYEVENT with a move where it is), so words changed
// under a still mouse are shown as any new tool's are, with no move to start it. The window's DPI changed, the tool's
// box is put in its new pixels (mb_win_tip_rescale). The control's look is that of the common controls the program
// loads (version 6, themed, where its manifest asks for them; else the classic one).
//
// Checked: what the control holds (its tool, box and words) by its native test; the control's showing it to a resting
// mouse is not driven by any test here.
// Kept apart from win_app.c so its native test (packages/host/tests/win_system_tip_test.c) drives the same code over
// a real window and reads back what the control holds (TTM_GETTOOLCOUNT, TTM_GETTOOLINFOW).
#ifndef MB_WIN_SYSTEM_TIP_H
#define MB_WIN_SYSTEM_TIP_H

#include <windows.h>
#include <commctrl.h>
#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

typedef struct MBWinTip {
  HWND tip;            // the tooltip control (owned by the window; NULL: none made yet)
  HWND owner;          // the window it is made for (a control of another window, or of one gone, is made anew)
  int on;              // whether a tool is in the control now
  int top_px;          // physical offset from the client origin to the canvas
  double box[4];       // its box in points (x, y, w, h), from the window's client top left
  double scale;        // the scale its pixels were worked out at
  wchar_t *text;       // its words (NUL-terminated), NULL none
  int adds;            // how many tools were added so far (a test's count of what reached the control)
} MBWinTip;

// (the tool's box in the client area's pixels)
static RECT mb_win_tip_rect(const double box[4], double scale, int top_px) {
  RECT r;
  r.left = (LONG)floor(box[0] * scale);
  r.top = (LONG)floor(box[1] * scale) + top_px;
  r.right = (LONG)ceil((box[0] + box[2]) * scale);
  r.bottom = (LONG)ceil((box[1] + box[3]) * scale) + top_px;
  return r;
}

static void mb_win_tip_toolinfo(MBWinTip *t, TTTOOLINFOW *ti) {
  memset(ti, 0, sizeof *ti);
  // (the size every version of the common controls takes: version 5's would refuse version 6's larger one)
  ti->cbSize = TTTOOLINFOW_V2_SIZE;
  ti->uFlags = TTF_SUBCLASS;
  ti->hwnd = t->owner;
  ti->uId = 1;
}

static int mb_win_tip_ready(MBWinTip *t, HWND owner) {
  if (t->tip && IsWindow(t->tip) && t->owner == owner && GetWindow(t->tip, GW_OWNER) == owner) return 1;
  if (t->tip && IsWindow(t->tip)) DestroyWindow(t->tip);
  t->tip = NULL;
  t->on = 0;
  t->owner = owner;
  static int inited;
  if (!inited) {
    INITCOMMONCONTROLSEX icc = {sizeof icc, ICC_WIN95_CLASSES};
    InitCommonControlsEx(&icc);
    inited = 1;
  }
  t->tip = CreateWindowExW(WS_EX_TOPMOST, TOOLTIPS_CLASSW, NULL, WS_POPUP | TTS_NOPREFIX | TTS_ALWAYSTIP,
                           CW_USEDEFAULT, CW_USEDEFAULT, CW_USEDEFAULT, CW_USEDEFAULT, owner, NULL,
                           GetModuleHandleW(NULL), NULL);
  if (!t->tip) return 0;
  SetWindowPos(t->tip, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
  // (lines the words break at kept: as wide as the screen the window is on before the control wraps them)
  HMONITOR mon = MonitorFromWindow(owner, MONITOR_DEFAULTTONEAREST);
  MONITORINFO mi = {sizeof mi};
  int wide = GetMonitorInfoW(mon, &mi) ? (int)(mi.rcWork.right - mi.rcWork.left) : GetSystemMetrics(SM_CXSCREEN);
  SendMessageW(t->tip, TTM_SETMAXTIPWIDTH, 0, (LPARAM)wide);
  return 1;
}

// (a mouse resting in the tool's box handed to the control now, as a move where it is: its own wait begins)
static void mb_win_tip_relay_here(MBWinTip *t) {
  POINT p;
  if (!t->on || !GetCursorPos(&p) || WindowFromPoint(p) != t->owner) return;
  POINT q = p;
  if (!ScreenToClient(t->owner, &q)) return;
  RECT r = mb_win_tip_rect(t->box, t->scale, t->top_px);
  if (!PtInRect(&r, q)) return;
  MSG m;
  memset(&m, 0, sizeof m);
  m.hwnd = t->owner;
  m.message = WM_MOUSEMOVE;
  m.lParam = MAKELPARAM(q.x, q.y);
  m.time = GetMessageTime();
  m.pt = p;
  SendMessageW(t->tip, TTM_RELAYEVENT, 0, (LPARAM)&m);
}

// The window's tip from now on: `utf8` (`len` bytes; none or empty: none) over the box (points) at `scale`.
static void mb_win_tip_set(MBWinTip *t, HWND owner, double scale, const char *utf8, int64_t len, double x, double y,
                           double w, double h, int top_px) {
  if (!owner) return;
  wchar_t *words = NULL;
  if (utf8 && len > 0 && w > 0 && h > 0) {
    int n = MultiByteToWideChar(CP_UTF8, 0, utf8, (int)len, NULL, 0);
    if (n > 0) {
      words = (wchar_t *)calloc((size_t)n + 1, sizeof(wchar_t));
      if (words) MultiByteToWideChar(CP_UTF8, 0, utf8, (int)len, words, n);
    }
  }
  if (t->on && t->owner == owner && words && t->text && wcscmp(words, t->text) == 0 && t->box[0] == x &&
      t->box[1] == y && t->box[2] == w && t->box[3] == h && t->scale == scale && t->top_px == top_px) {
    free(words);
    return;
  }
  if (t->on && t->tip && IsWindow(t->tip)) {
    TTTOOLINFOW ti;
    mb_win_tip_toolinfo(t, &ti);
    SendMessageW(t->tip, TTM_DELTOOLW, 0, (LPARAM)&ti);
  }
  t->on = 0;
  free(t->text);
  t->text = words;
  if (!words) return;
  if (!mb_win_tip_ready(t, owner)) return;
  t->box[0] = x, t->box[1] = y, t->box[2] = w, t->box[3] = h;
  t->scale = scale > 0 ? scale : 1;
  t->top_px = top_px;
  TTTOOLINFOW ti;
  mb_win_tip_toolinfo(t, &ti);
  ti.rect = mb_win_tip_rect(t->box, t->scale, t->top_px);
  ti.lpszText = t->text;
  if (SendMessageW(t->tip, TTM_ADDTOOLW, 0, (LPARAM)&ti)) {
    t->on = 1;
    t->adds++;
    mb_win_tip_relay_here(t);
  }
}

// What it holds let go of (its window's slot made fresh): its words, its control (where it is still there).
static void mb_win_tip_free(MBWinTip *t) {
  if (t->tip && IsWindow(t->tip)) DestroyWindow(t->tip);
  free(t->text);
  memset(t, 0, sizeof *t);
}

// The window's scale changed (WM_DPICHANGED): the tool's box put in its new pixels.
static void mb_win_tip_rescale(MBWinTip *t, HWND owner, double scale, int top_px) {
  if (!t->on || t->owner != owner || !t->tip || !IsWindow(t->tip) || scale <= 0 || (scale == t->scale && top_px == t->top_px)) return;
  t->top_px = top_px;
  t->scale = scale;
  TTTOOLINFOW ti;
  mb_win_tip_toolinfo(t, &ti);
  ti.rect = mb_win_tip_rect(t->box, t->scale, t->top_px);
  SendMessageW(t->tip, TTM_NEWTOOLRECTW, 0, (LPARAM)&ti);
}

#endif
