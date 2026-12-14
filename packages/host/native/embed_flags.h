// How an embedded surface (win.h / apple.h mb_embed_attach_ex, mb_embed_set_flags) takes the pointer and the focus,
// decided here as mac_app.m and win_app.c ask it, so each platform's CI tests one copy of it (embed_flags_test.c):
//   MB_EMBED_NON_ACTIVATING  a press on the surface is the app's as any, but the surface never takes the keys (the
//                            Mac's first responder, Windows' focus) nor activates the window it is in: what had the
//                            keys in the embedding host keeps them
//   MB_EMBED_CLICK_THROUGH   the pointer goes through the surface to what is under it (the Mac's hitTest: nil,
//                            Windows' HTTRANSPARENT), the app seeing none of it
// Flags beyond MB_EMBED_FLAGS_MASK are dropped (a host built against a later Invar asking for what this one does not
// know gets the surface as it was), and only an embedded surface has any: a window of the app's own is never asked.
#ifndef MB_EMBED_FLAGS_H
#define MB_EMBED_FLAGS_H

#include <stdint.h>

#define MB_EMBED_NON_ACTIVATING 1
#define MB_EMBED_CLICK_THROUGH 2
#define MB_EMBED_FLAGS_MASK (MB_EMBED_NON_ACTIVATING | MB_EMBED_CLICK_THROUGH)

// What WM_MOUSEACTIVATE answers (mb_embed_win_mouse_activate): 0 the window's own handling (DefWindowProc), else
// MA_NOACTIVATE's value (winuser.h; win_app.c checks they agree).
#define MB_EMBED_MA_DEFAULT 0
#define MB_EMBED_MA_NOACTIVATE 3

// The flags kept: those known, the rest dropped.
static inline int32_t mb_embed_flags_sanitize(int32_t flags) { return flags & MB_EMBED_FLAGS_MASK; }

// Whether the pointer goes through surface `embedded` (nonzero: an embedded surface) with `flags`.
static inline int mb_embed_is_click_through(int embedded, int32_t flags) {
  return embedded && (mb_embed_flags_sanitize(flags) & MB_EMBED_CLICK_THROUGH) != 0;
}

// Whether surface `embedded` with `flags` never takes the keys nor activates its window.
static inline int mb_embed_is_non_activating(int embedded, int32_t flags) {
  return embedded && (mb_embed_flags_sanitize(flags) & MB_EMBED_NON_ACTIVATING) != 0;
}

// Whether a press on the surface gives it the keys (the Mac's makeFirstResponder:, Windows' SetFocus): every window
// of the app's own and an embedded surface but a non-activating one.
static inline int mb_embed_should_focus(int embedded, int32_t flags) {
  return !mb_embed_is_non_activating(embedded, flags);
}

// Whether the surface takes the first press in a window not active (the Mac's acceptsFirstMouse:) for its flags
// alone: a non-activating one does, its press the app's without a click to activate the window first. Otherwise the
// platform's own answer (`otherwise`: the Mac's, a borderless window's yes).
static inline int mb_embed_accepts_first_mouse(int embedded, int32_t flags, int otherwise) {
  return mb_embed_is_non_activating(embedded, flags) ? 1 : (otherwise != 0);
}

// What Windows' WM_MOUSEACTIVATE answers for the surface: MB_EMBED_MA_NOACTIVATE for a non-activating embedded one
// (the root window not activated, the focus where it was), else MB_EMBED_MA_DEFAULT.
static inline int mb_embed_win_mouse_activate(int embedded, int32_t flags) {
  return mb_embed_is_non_activating(embedded, flags) ? MB_EMBED_MA_NOACTIVATE : MB_EMBED_MA_DEFAULT;
}

// Whether the flags a surface changes to (mb_embed_set_flags) take the keys from it where it has them: only as
// non-activating is turned on (`before` without it, `after` with it); the host's to give them to what it wants.
static inline int mb_embed_should_resign_focus(int32_t before, int32_t after) {
  return (mb_embed_flags_sanitize(before) & MB_EMBED_NON_ACTIVATING) == 0 &&
         (mb_embed_flags_sanitize(after) & MB_EMBED_NON_ACTIVATING) != 0;
}

// What turning click-through on (`before` without it, `after` with it) drops of a press the surface's canvas holds
// (Windows: `captured_mask` bit 1 the primary, 2 the middle, captured; `right_down` the secondary): each one held
// cancelled for the app (never let go: no press reaches the surface any more, and an up without its down never
// does either), the capture let go, and the web views' pointer on the surface cleared (views).
typedef struct {
  int views, release, primary, middle, secondary;
} MbEmbedPointerDrop;
static inline MbEmbedPointerDrop mb_embed_click_through_drop(int32_t before, int32_t after, int captured_mask,
                                                             int right_down) {
  MbEmbedPointerDrop d = {0, 0, 0, 0, 0};
  if (!mb_embed_is_click_through(1, after) || mb_embed_is_click_through(1, before)) return d;
  d.views = 1;
  d.primary = (captured_mask & 1) != 0;
  d.middle = (captured_mask & 2) != 0;
  d.secondary = right_down != 0;
  d.release = captured_mask != 0;
  return d;
}

// Whether a button's up reaches the canvas of surface `embedded` with `flags`: on a click-through embedded surface only
// the up of a down it holds (`held`), so that none comes without its down.
static inline int mb_embed_canvas_takes_up(int embedded, int32_t flags, int held) {
  return held || !mb_embed_is_click_through(embedded, flags);
}

// A surface's mouse buttons, one bit each, as its press is held by the canvas or by a web view in it.
#define MB_EMBED_BTN_L 1
#define MB_EMBED_BTN_R 2
#define MB_EMBED_BTN_M 4
#define MB_EMBED_BTN_X1 8
#define MB_EMBED_BTN_X2 16

// The buttons whose up is swallowed after a drop (`*suppress`): each press a drop cancelled, the canvas's (`d`) or a
// web view's (`views_held`, MB_EMBED_BTN_*), so that its up, whenever and wherever on the surface it comes (on the
// canvas or a web view, click-through turned off again before the button is let go included), is handed to neither
// as an up without its down.
static inline void mb_embed_suppress_after_drop(int *suppress, MbEmbedPointerDrop d, int views_held) {
  *suppress |= (d.primary ? MB_EMBED_BTN_L : 0) | (d.middle ? MB_EMBED_BTN_M : 0) |
               (d.secondary ? MB_EMBED_BTN_R : 0) | views_held;
}
// A button (`bit`) going down on the surface, wherever: its up is that press's again.
static inline void mb_embed_suppress_on_down(int *suppress, int bit) { *suppress &= ~bit; }
// A button (`bit`) let go on the surface, before it is handed to a web view or the canvas: whether this up is
// swallowed (its press cancelled by a drop), cleared.
static inline int mb_embed_suppress_on_up(int *suppress, int bit) {
  int was = (*suppress & bit) != 0;
  *suppress &= ~bit;
  return was;
}

// The web views' pointer on surface `wid` dropped (Windows' win_views.cpp: the view hovered, of window
// `hovered_wid`; the view a button went down on, of `captured_wid`; 0 none): each of `wid`'s cleared. `*leave_hovered`
// / `*leave_captured`: told it left (the captured one only where it is not the hovered one, told once); the return,
// whether the mouse's capture its press took is let go.
static inline int mb_embed_views_drop(int wid, int *hovered, int hovered_wid, int *captured, int captured_wid,
                                      int *leave_hovered, int *leave_captured) {
  int h = *hovered && hovered_wid == wid, c = *captured && captured_wid == wid;
  *leave_hovered = h;
  *leave_captured = c && (!h || *captured != *hovered);
  if (h) *hovered = 0;
  if (c) *captured = 0;
  return c;
}

#endif
