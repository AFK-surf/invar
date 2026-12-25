#ifndef MB_WIN_IME_H
#define MB_WIN_IME_H

#include <stddef.h>
#include <stdint.h>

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

// How tall the system caret is made for a caret's line from `top` to `bottom` (the window's pixels): the line's whole
// height, what an input method that reads the caret's rectangle (or asks IMR_QUERYCHARPOSITION's cLineHeight) clears
// with its candidates; 1 at least, as CreateCaret takes no caret of no height.
static inline int mb_win_ime_caret_px(int top, int bottom) {
  return bottom > top ? bottom - top : 1;
}

// Whether IMR_QUERYCHARPOSITION for character `char_pos` of the composition is answered with the caret's line. Only
// the focused window with an active field answers, and only for the first character (0) while nothing is composed
// yet (`marked_len` 0): the caret stands where that character will. For any other character, or once a composition
// is under way, the caret's rectangle the host holds is not known to be that character's (nor to have been laid out
// since the composition last changed), so it is not answered: the input method then goes by the candidate form and
// the system caret (ime_place).
static inline int mb_win_ime_answers_char_pos(int ime_active, const void *slot_hwnd, const void *focused_hwnd,
                                              unsigned long char_pos, int marked_len) {
  return mb_win_ime_can_place(ime_active, slot_hwnd, focused_hwnd) && marked_len == 0 && char_pos == 0;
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

// Record the new epoch before cancellation, which can reenter the window procedure.
static inline int mb_win_ime_change_session(int32_t *current, int32_t session) {
  if (*current == session) return 0;
  *current = session;
  return 1;
}

// Whether an activating field (0 -> 1) or newly focused field session may reclaim keyboard focus from a same-window
// Invar-owned web view child. Non-foreground windows, non-activating embedded surfaces, external controls, and
// cross-window web views are never stolen from.
static inline int mb_win_ime_should_steal_focus(int ime_active, int was_active, int recovery_pending, int is_foreground,
                                                int may_focus, const void *slot_hwnd, const void *focus_hwnd,
                                                int is_child, int web_owns_focus) {
  return ime_active != 0 && (!was_active || recovery_pending != 0) && is_foreground != 0 && may_focus != 0 &&
         slot_hwnd != NULL && focus_hwnd != NULL && focus_hwnd != slot_hwnd && is_child != 0 && web_owns_focus != 0;
}

#endif
