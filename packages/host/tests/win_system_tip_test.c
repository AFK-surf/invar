// The system's own hover tip on Windows (win_system_tip.h, @hostapi.system_tip): what the window's tooltip control
// holds after each call, read back from the control itself over a real window: one tool over the box in the client
// area's pixels (points times the scale), its words; none said, no tool; the same said again, nothing added; words or
// box changed, the tool made anew; the scale changed, the box in its new pixels; another window's control its own.
//
//   cl /nologo /W3 /WX /utf-8 /Ipackages\host\native packages\host\tests\win_system_tip_test.c
//      /link user32.lib comctl32.lib
#include "win_system_tip.h"

#include <stdio.h>
#include <wchar.h>

static int failed;
#define CHECK(c)                                                      \
  do {                                                                \
    if (!(c)) {                                                       \
      fprintf(stderr, "%s:%d: failed: %s\n", __FILE__, __LINE__, #c); \
      failed = 1;                                                     \
    }                                                                 \
  } while (0)

static LRESULT CALLBACK wnd(HWND h, UINT m, WPARAM w, LPARAM l) { return DefWindowProcW(h, m, w, l); }

static HWND make_window(void) {
  static int registered;
  if (!registered) {
    WNDCLASSW wc = {0};
    wc.lpfnWndProc = wnd;
    wc.hInstance = GetModuleHandleW(NULL);
    wc.lpszClassName = L"mb_system_tip_test";
    RegisterClassW(&wc);
    registered = 1;
  }
  return CreateWindowExW(0, L"mb_system_tip_test", L"tip", WS_OVERLAPPEDWINDOW, 100, 100, 640, 480, NULL, NULL,
                         GetModuleHandleW(NULL), NULL);
}

static int tools(MBWinTip *t) { return t->tip ? (int)SendMessageW(t->tip, TTM_GETTOOLCOUNT, 0, 0) : 0; }

// (the one tool's box and words, as the control holds them)
static int tool_of(MBWinTip *t, RECT *r, wchar_t *words, int cap) {
  TTTOOLINFOW ti;
  mb_win_tip_toolinfo(t, &ti);
  if (!SendMessageW(t->tip, TTM_GETTOOLINFOW, 0, (LPARAM)&ti)) return 0;
  *r = ti.rect;
  TTTOOLINFOW tt;
  mb_win_tip_toolinfo(t, &tt);
  words[0] = 0;
  tt.lpszText = words;
  SendMessageW(t->tip, TTM_GETTEXTW, (WPARAM)cap, (LPARAM)&tt);
  return 1;
}

int main(void) {
  HWND a = make_window();
  HWND b = make_window();
  CHECK(a && b);
  MBWinTip ta = {0}, tb = {0};
  RECT r;
  wchar_t words[256];

  // (a box and words: one tool, its box in pixels at scale 1.5, its words; delays left the system's)
  const char *alice = "Alice \xE5\xBC\xA0";  // "Alice 张"
  mb_win_tip_set(&ta, a, 1.5, alice, (int64_t)strlen(alice), 10, 20, 80, 40, 0);
  CHECK(ta.tip && IsWindow(ta.tip) && GetWindow(ta.tip, GW_OWNER) == a);
  CHECK(tools(&ta) == 1);
  CHECK(tool_of(&ta, &r, words, 256));
  CHECK(r.left == 15 && r.top == 30 && r.right == 135 && r.bottom == 90);
  CHECK(wcscmp(words, L"Alice 张") == 0);
  CHECK(ta.adds == 1);
  CHECK(SendMessageW(ta.tip, TTM_GETDELAYTIME, TTDT_INITIAL, 0) == (LRESULT)GetDoubleClickTime());

  // (the same again: nothing added)
  mb_win_tip_set(&ta, a, 1.5, alice, (int64_t)strlen(alice), 10, 20, 80, 40, 0);
  CHECK(ta.adds == 1 && tools(&ta) == 1);

  // (the box beside it: the tool made anew over it)
  mb_win_tip_set(&ta, a, 1.5, "Bob", 3, 90, 20, 80, 40, 0);
  CHECK(ta.adds == 2 && tools(&ta) == 1);
  CHECK(tool_of(&ta, &r, words, 256));
  CHECK(r.left == 135 && r.right == 255 && wcscmp(words, L"Bob") == 0);

  // (its words changed, the box the same: made anew)
  mb_win_tip_set(&ta, a, 1.5, "Bob (away)", 10, 90, 20, 80, 40, 0);
  CHECK(ta.adds == 3 && tools(&ta) == 1);
  CHECK(tool_of(&ta, &r, words, 256) && wcscmp(words, L"Bob (away)") == 0);

  // (the window's scale changed: the box in its new pixels, nothing added)
  mb_win_tip_rescale(&ta, a, 2.0, 0);
  CHECK(tool_of(&ta, &r, words, 256));
  CHECK(r.left == 180 && r.top == 40 && r.right == 340 && r.bottom == 120);
  CHECK(ta.adds == 3);

  mb_win_tip_set(&ta, a, 2.0, "Bob (away)", 10, 90, 20, 80, 40, 2);
  CHECK(tools(&ta) == 1 && tool_of(&ta, &r, words, 256));
  CHECK(r.left == 180 && r.top == 42 && r.right == 340 && r.bottom == 122);

  // (another window's: its own control, the first's untouched)
  mb_win_tip_set(&tb, b, 1.0, "Second", 6, 0, 0, 50, 50, 0);
  CHECK(tb.tip && tb.tip != ta.tip && GetWindow(tb.tip, GW_OWNER) == b && tools(&tb) == 1);
  CHECK(tools(&ta) == 1);

  // (none: no tool; empty words or an empty box the same)
  mb_win_tip_set(&ta, a, 2.0, "", 0, 0, 0, 0, 0, 0);
  CHECK(tools(&ta) == 0 && !ta.on);
  mb_win_tip_set(&ta, a, 2.0, "X", 1, 0, 0, 0, 10, 0);
  CHECK(tools(&ta) == 0 && !ta.on);
  mb_win_tip_set(&ta, a, 2.0, "Again", 5, 1, 2, 3, 4, 0);
  CHECK(tools(&ta) == 1 && ta.on);

  // (let go of: its control gone, its words freed, nothing held)
  HWND tipb = tb.tip;
  mb_win_tip_free(&tb);
  CHECK(!IsWindow(tipb) && tb.tip == NULL && tb.text == NULL && !tb.on);

  DestroyWindow(a);
  DestroyWindow(b);
  if (failed) return 1;
  printf("win_system_tip_test: ok\n");
  return 0;
}
