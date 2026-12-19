#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <stdio.h>
#include "win_capture_owner.h"

static int failed = 0;

#define CHECK(expr)                                                              \
  do {                                                                           \
    if (!(expr)) {                                                               \
      fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #expr);            \
      failed++;                                                                  \
    }                                                                            \
  } while (0)

int main(void) {
  DWORD tid = 12345u;

  // 1. Unregistered / NULL HWND must be rejected and zero out_tid.
  CHECK(mb_win_capture_owner_validate(NULL, &tid) == 0);
  CHECK(tid == 0);
  CHECK(mb_win_capture_owner_still_valid(NULL, GetCurrentThreadId()) == 0);

  // 2. Foreign-process window (desktop window belongs to csrss.exe) must be rejected.
  HWND desktop = GetDesktopWindow();
  CHECK(desktop != NULL);
  tid = 12345u;
  CHECK(mb_win_capture_owner_validate(desktop, &tid) == 0);
  CHECK(tid == 0);

  HINSTANCE inst = GetModuleHandleW(NULL);
  WNDCLASSW wc;
  ZeroMemory(&wc, sizeof wc);
  wc.lpfnWndProc = DefWindowProcW;
  wc.hInstance = inst;
  wc.lpszClassName = L"InvarWinCaptureOwnerTestCls";
  RegisterClassW(&wc);

  // 3. Valid top-level window (overlapped) must be accepted with matching thread ID.
  HWND top_w = CreateWindowExW(0, wc.lpszClassName, L"top", WS_OVERLAPPEDWINDOW, 40, 40, 240, 180, NULL, NULL,
                               inst, NULL);
  CHECK(top_w != NULL);
  if (!top_w) return 1;
  DWORD top_tid = 0;
  CHECK(mb_win_capture_owner_validate(top_w, &top_tid) == 1);
  CHECK(top_tid == GetCurrentThreadId());
  CHECK(mb_win_capture_owner_still_valid(top_w, top_tid) == 1);

  // 4. Thread ID mismatch (guards against HWND reuse across threads) must be rejected.
  CHECK(mb_win_capture_owner_still_valid(top_w, top_tid + 1u) == 0);
  CHECK(mb_win_capture_owner_still_valid(top_w, 0u) == 0);

  // 5. Child window (WS_CHILD) must be rejected.
  HWND child_w = CreateWindowExW(0, wc.lpszClassName, L"child", WS_CHILD | WS_VISIBLE, 0, 0, 80, 60, top_w, NULL,
                                 inst, NULL);
  CHECK(child_w != NULL);
  if (child_w) {
    tid = 12345u;
    CHECK(mb_win_capture_owner_validate(child_w, &tid) == 0);
    CHECK(tid == 0);
    CHECK(mb_win_capture_owner_still_valid(child_w, GetCurrentThreadId()) == 0);
    DestroyWindow(child_w);
  }

  // 6. Message-only window (HWND_MESSAGE) must be rejected.
  HWND msg_w = CreateWindowExW(0, wc.lpszClassName, L"msg", 0, 0, 0, 0, 0, HWND_MESSAGE, NULL, inst, NULL);
  CHECK(msg_w != NULL);
  if (msg_w) {
    tid = 12345u;
    CHECK(mb_win_capture_owner_validate(msg_w, &tid) == 0);
    CHECK(tid == 0);
    CHECK(mb_win_capture_owner_still_valid(msg_w, GetCurrentThreadId()) == 0);
    DestroyWindow(msg_w);
  }

  // 7. Valid popup top-level window (e.g. transparent effect host window) must be accepted.
  HWND popup_w = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_LAYERED, wc.lpszClassName, L"popup", WS_POPUP, 0, 0, 120,
                                 120, NULL, NULL, inst, NULL);
  CHECK(popup_w != NULL);
  if (popup_w) {
    DWORD pop_tid = 0;
    CHECK(mb_win_capture_owner_validate(popup_w, &pop_tid) == 1);
    CHECK(pop_tid == GetCurrentThreadId());
    CHECK(mb_win_capture_owner_still_valid(popup_w, pop_tid) == 1);

    // 8. Affinity restore decision table (pure helper).
    CHECK(mb_win_capture_should_restore_affinity(1, WDA_EXCLUDEFROMCAPTURE, WDA_NONE) == 1);
    CHECK(mb_win_capture_should_restore_affinity(1, WDA_EXCLUDEFROMCAPTURE, WDA_MONITOR) == 1);
    CHECK(mb_win_capture_should_restore_affinity(1, WDA_EXCLUDEFROMCAPTURE, WDA_EXCLUDEFROMCAPTURE) == 0);
    CHECK(mb_win_capture_should_restore_affinity(1, WDA_NONE, WDA_NONE) == 0);
    CHECK(mb_win_capture_should_restore_affinity(1, WDA_MONITOR, WDA_NONE) == 0);
    CHECK(mb_win_capture_should_restore_affinity(0, WDA_EXCLUDEFROMCAPTURE, WDA_NONE) == 1);
    CHECK(mb_win_capture_should_restore_affinity(0, WDA_NONE, WDA_NONE) == 1);
    CHECK(mb_win_capture_should_restore_affinity(0, WDA_NONE, WDA_EXCLUDEFROMCAPTURE) == 0);

    // 8b. Embedded surface eligibility (child HWND and headless texture surfaces; independent of WGC).
    CHECK(mb_win_capture_embed_surface_ok(1, 0, 1, 0) == 1);
    CHECK(mb_win_capture_embed_surface_ok(1, 0, 0, 1) == 1);
    CHECK(mb_win_capture_embed_surface_ok(1, 1, 1, 0) == 0);
    CHECK(mb_win_capture_embed_surface_ok(1, 1, 0, 1) == 0);
    CHECK(mb_win_capture_embed_surface_ok(0, 0, 1, 0) == 0);
    CHECK(mb_win_capture_embed_surface_ok(0, 0, 0, 1) == 0);
    CHECK(mb_win_capture_embed_surface_ok(1, 0, 0, 0) == 0);

    // 9. Destroyed window must be rejected by both validate and still_valid.
    DestroyWindow(popup_w);
    tid = 12345u;
    CHECK(mb_win_capture_owner_validate(popup_w, &tid) == 0);
    CHECK(tid == 0);
    CHECK(mb_win_capture_owner_still_valid(popup_w, pop_tid) == 0);
  }

  DestroyWindow(top_w);
  CHECK(mb_win_capture_owner_still_valid(top_w, top_tid) == 0);
  UnregisterClassW(wc.lpszClassName, inst);
  if (failed) return 1;
  printf("win_capture_owner_test: ok\n");
  return 0;
}
