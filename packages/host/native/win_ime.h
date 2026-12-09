#ifndef MB_WIN_IME_H
#define MB_WIN_IME_H

#include <stddef.h>

// Windows multi-window IME & caret focus-ownership guards, shared by win_app.c and win_ime_test.c.
// On Windows, the system caret (CreateCaret/DestroyCaret/SetCaretPos) is thread-global and every HWND
// associated via ImmAssociateContextEx(..., IACE_DEFAULT) shares the thread-default HIMC. A non-focused
// window painting or syncing IME on the same UI thread must never mutate the shared caret or HIMC,
// otherwise background frames yank the focused window's candidate window between coordinates or cancel
// its active composition.

static inline int mb_win_ime_is_focused(const void *slot_hwnd, const void *focused_hwnd) {
  return slot_hwnd != NULL && slot_hwnd == focused_hwnd;
}

static inline int mb_win_ime_can_place(int ime_active, const void *slot_hwnd, const void *focused_hwnd) {
  return ime_active != 0 && mb_win_ime_is_focused(slot_hwnd, focused_hwnd);
}

static inline int mb_win_ime_should_create_caret(int ime_active, int was_active, const void *slot_hwnd,
                                                 const void *focused_hwnd) {
  return ime_active != 0 && !was_active && mb_win_ime_is_focused(slot_hwnd, focused_hwnd);
}

static inline int mb_win_ime_should_destroy_caret(int ime_active, int was_active, const void *slot_hwnd,
                                                  const void *focused_hwnd) {
  return !ime_active && was_active != 0 && mb_win_ime_is_focused(slot_hwnd, focused_hwnd);
}

static inline int mb_win_ime_can_cancel_composition(const void *slot_hwnd, const void *focused_hwnd) {
  return mb_win_ime_is_focused(slot_hwnd, focused_hwnd);
}

#endif
