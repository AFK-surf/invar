// How an embedded surface (win.h / mac_embed.h mb_embed_attach_ex, mb_embed_set_flags) takes the pointer and the focus,
// decided here as mac_app.m and win_app.c ask it, so each platform's CI tests one copy of it (embed_flags_test.c):
//   MB_EMBED_NON_ACTIVATING  a press on the surface is the app's as any, but the surface never takes the keys (the
//                            Mac's first responder, Windows' focus) nor activates the window it is in: what had the
//                            keys in the embedding host keeps them
//   MB_EMBED_CLICK_THROUGH   the pointer goes through the surface to what is under it (the Mac's hitTest: nil,
//                            Windows' HTTRANSPARENT), the app seeing none of it
//   MB_EMBED_WINDOW_CLICK_THROUGH
//                            remote macOS overlay opt-in: lets hit_rects toggle window-level ignoresMouseEvents on a
//                            transparent borderless window even when non-interactive backdrop views (e.g.
//                            NSVisualEffectView / NSGlassEffectView) share the window with IVInputView
// Flags beyond MB_EMBED_FLAGS_MASK are dropped (a host built against a later Invar asking for what this one does not
// know gets the surface as it was), and only an embedded surface has any: a window of the app's own is never asked.
#ifndef MB_EMBED_FLAGS_H
#define MB_EMBED_FLAGS_H

#include <stdint.h>

#define MB_EMBED_NON_ACTIVATING 1
#define MB_EMBED_CLICK_THROUGH 2
#define MB_EMBED_WINDOW_CLICK_THROUGH 4
#define MB_EMBED_FLAGS_MASK (MB_EMBED_NON_ACTIVATING | MB_EMBED_CLICK_THROUGH | MB_EMBED_WINDOW_CLICK_THROUGH)

// What WM_MOUSEACTIVATE / WM_POINTERACTIVATE answer: 0 defers to DefWindowProc, else MA_NOACTIVATE / PA_NOACTIVATE
// (winuser.h; win_app.c checks they agree).
#define MB_EMBED_MA_DEFAULT 0
#define MB_EMBED_MA_NOACTIVATE 3
#define MB_WIN_PA_NOACTIVATE 3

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

// Whether an embedded surface explicitly authorizes window-level ignoresMouseEvents driven by hit_rects on a
// transparent borderless overlay window (allowing non-interactive backdrop views without guessing the view tree).
static inline int mb_embed_owns_window_click_through(int embedded, int32_t flags) {
  return embedded && (mb_embed_flags_sanitize(flags) & MB_EMBED_WINDOW_CLICK_THROUGH) != 0;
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

// Whether a standalone Windows floating panel (`panel` nonzero, not `embedded`) opted out of press-time activation
// (`"activateOnPress": false` in the window spec).
static inline int mb_win_panel_non_activating_on_press(int embedded, int panel, int no_activate_on_press) {
  return !embedded && panel && no_activate_on_press;
}

// Whether a pointer press on a Windows surface or window gives it keyboard focus (SetFocus / press-time WebView2
// MoveFocus): false for a non-activating embedded surface and for a standalone panel with `"activateOnPress": false`.
// Explicit focus requests (NativeView::focus, focus_back, foreground IME recovery) still use `mb_embed_should_focus`.
static inline int mb_win_should_focus_on_press(int embedded, int32_t embed_flags, int panel,
                                               int no_activate_on_press) {
  return mb_embed_should_focus(embedded, embed_flags) &&
         !mb_win_panel_non_activating_on_press(embedded, panel, no_activate_on_press);
}

// What Windows' WM_MOUSEACTIVATE answers for a window or embedded surface: MB_EMBED_MA_NOACTIVATE for a
// non-activating embedded surface or a standalone panel with `"activateOnPress": false`, else MB_EMBED_MA_DEFAULT.
static inline int mb_win_mouse_activate(int embedded, int32_t embed_flags, int panel, int no_activate_on_press) {
  if (mb_embed_is_non_activating(embedded, embed_flags) ||
      mb_win_panel_non_activating_on_press(embedded, panel, no_activate_on_press)) {
    return MB_EMBED_MA_NOACTIVATE;
  }
  return MB_EMBED_MA_DEFAULT;
}

// What Windows' WM_POINTERACTIVATE answers for a primary touch contact: MB_WIN_PA_NOACTIVATE for a standalone panel
// with `"activateOnPress": false`, else MB_EMBED_MA_DEFAULT (DefWindowProc).
static inline int mb_win_pointer_activate(int embedded, int panel, int no_activate_on_press) {
  return mb_win_panel_non_activating_on_press(embedded, panel, no_activate_on_press) ? MB_WIN_PA_NOACTIVATE
                                                                                     : MB_EMBED_MA_DEFAULT;
}

// Whether a double-click on a `.moves_window(true)` drag region toggles maximize/restore: skipped for a standalone
// panel with `"activateOnPress": false` so a double-click never invokes activating ShowWindow(SW_MAXIMIZE/SW_RESTORE).
static inline int mb_win_should_dblclick_zoom(int embedded, int panel, int no_activate_on_press) {
  return !mb_win_panel_non_activating_on_press(embedded, panel, no_activate_on_press);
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

// ---- Presenting a hidden embedded surface at once, its bounds and its root window's cloak ----
// (mac_embed.h / win.h mb_embed_present_now_ex, mb_embed_clear_visual, mb_embed_set_bounds, mb_embed_set_root_cloaked;
// decided here so that both platforms' CI test one copy: embed_flags_test.c)
//
// mb_embed_present_now_ex's flags:
//   MB_EMBED_PRESENT_NO_DWM_FLUSH  Windows: the frame's GPU work finished and its composition committed, the
//                                  compositor's next composition not waited for (DwmFlush); macOS: nothing (no-op)
//   MB_EMBED_PRESENT_SYNC_PARENT   before the frame is drawn, the surface takes its parent's whole size (Windows: the
//                                  child window set to the parent window's client rect, at 0,0; macOS: the box set to
//                                  its superview's bounds), hidden or not, nothing shown or activated; a parent of no
//                                  size (0 wide or high) leaves the surface as it is
// Bits beyond MB_EMBED_PRESENT_FLAGS_MASK are dropped (ignored).
//
// Invariants:
//  1. mb_embed_present_now_ex(wid, 0) is exactly mb_embed_present_now(wid).
//  2. A present asked inside another (a frame, a tick or an app's frame on the stack) returns 0 and touches nothing:
//     the outer one's frame and its commit are left as they are.
//  3. mb_embed_set_bounds never shows, hides, activates nor re-orders the surface; called inside a frame it only sets
//     the size (the WM_SIZE / frame change it sends back draws nothing there: drawn by the next frame).
//  4. A root window cloaked by mb_embed_set_root_cloaked is uncloaked once no embedded surface of it asks it any more:
//     turned off, detached, or closed (its slot freed), whichever comes first; an uncloak that fails is kept owed and
//     called again (asked again, at the next ask or detach, at every tick and on a timer of its own backing off)
//     until it succeeds or the window is gone. A root never cloaked without the entry that keeps it owed.
//     Never left cloaked by Invar.
#ifndef MB_EMBED_PRESENT_NO_DWM_FLUSH
#define MB_EMBED_PRESENT_NO_DWM_FLUSH 1u
#endif
#define MB_EMBED_PRESENT_SYNC_PARENT 2u
#define MB_EMBED_PRESENT_FLAGS_MASK (MB_EMBED_PRESENT_NO_DWM_FLUSH | MB_EMBED_PRESENT_SYNC_PARENT)

// The present flags kept: those known, the rest dropped.
static inline uint32_t mb_embed_present_flags_sanitize(uint32_t flags) { return flags & MB_EMBED_PRESENT_FLAGS_MASK; }

// Whether a present with `flags` waits for the compositor's next composition (Windows' DwmFlush) after its commit.
static inline int mb_embed_present_waits_compositor(uint32_t flags) {
  return (mb_embed_present_flags_sanitize(flags) & MB_EMBED_PRESENT_NO_DWM_FLUSH) == 0;
}

// Whether a present with `flags` first sizes the surface to its parent, the parent `parent_w` x `parent_h` (Windows:
// its client rect's pixels; macOS: its bounds' points): only asked, and only to a parent of some size.
static inline int mb_embed_present_syncs_parent(uint32_t flags, double parent_w, double parent_h) {
  return (mb_embed_present_flags_sanitize(flags) & MB_EMBED_PRESENT_SYNC_PARENT) != 0 && parent_w > 0.0 &&
         parent_h > 0.0;
}

// mb_embed_set_bounds' units: Windows, the parent window's client coordinates in the DPI awareness of the host's
// thread (physical pixels where it is per-monitor v2 aware); macOS, points of the parent NSView's coordinates.
// Whether mb_embed_set_bounds(wid, x, y, w, h)'s size is taken: none negative (0 wide or high is, a surface of no
// size, drawn by nothing). Where it is placed (x, y) is the host's, any value.
static inline int mb_embed_bounds_ok(int32_t w, int32_t h) { return w >= 0 && h >= 0; }

// Whether a present asked now may draw (invariant 2): none of a frame (`frame_depth`), a draw (`draw_depth`), a tick
// (`in_tick`) or another present (`present_depth`) on the stack.
static inline int mb_embed_present_may_enter(int frame_depth, int draw_depth, int in_tick, int present_depth) {
  return frame_depth <= 0 && draw_depth <= 0 && !in_tick && present_depth <= 0;
}

// What each embedded surface asked of its root window's cloak (Windows: DWMWA_CLOAK on GetAncestor(child, GA_ROOT)).
// `slots`, one entry a slot: `root` the window it cloaked (0 none), `on` whether it asks it cloaked now; an entry with
// a root and `on` 0 owes that root's uncloak (asked off, the uncloak failed: asked off again, it is called again).
// `roots`, `roots_n` entries: every root window Invar has cloaked and not yet seen uncloaked, whoever asks it (0: a
// free entry). A root takes its entry before it is cloaked, and keeps it till its uncloak succeeds or its window is
// gone: moving a surface to another root or dropping it never needs a new entry, so no uncloak owed is ever lost; a
// new root asked while every entry is taken is refused (not cloaked). A root no slot asks (`on`) is owed its uncloak,
// retried (mb_embed_root_cloak_retry) until it succeeds (invariant 4).
typedef struct {
  uintptr_t root;
  int on;
} MbEmbedRootCloak;

typedef struct {
  MbEmbedRootCloak *slots;
  int n;
  uintptr_t *roots;
  int roots_n;
} MbEmbedCloakBook;

// The platform's call: cloak (`on`) or uncloak `root`, 1 when done. An uncloak of a window that no longer exists is
// done (1): nothing is left to uncloak.
typedef int (*mb_embed_cloak_fn)(uintptr_t root, int on, void *ctx);

// Whether a slot other than `except` asks root window `root` cloaked.
static inline int mb_embed_root_cloak_held(const MbEmbedCloakBook *b, int except, uintptr_t root) {
  if (!b || !b->slots || !root) return 0;
  for (int k = 0; k < b->n; k++)
    if (k != except && b->slots[k].on && b->slots[k].root == root) return 1;
  return 0;
}

// `root`'s entry in the book (0: a free one; -1: none).
static inline int mb_embed_root_cloak_find(const MbEmbedCloakBook *b, uintptr_t root) {
  for (int k = 0; b && b->roots && k < b->roots_n; k++)
    if (b->roots[k] == root) return k;
  return -1;
}

// Whether any uncloak is owed: a root cloaked by Invar that no slot asks. A retry has something to do.
static inline int mb_embed_root_cloak_owed(const MbEmbedCloakBook *b) {
  for (int k = 0; b && b->roots && k < b->roots_n; k++)
    if (b->roots[k] && !mb_embed_root_cloak_held(b, -1, b->roots[k])) return 1;
  return 0;
}

// `root` uncloaked (or gone): its entry freed, nothing owes it any more.
static inline void mb_embed_root_cloak_forget(MbEmbedCloakBook *b, uintptr_t root) {
  if (!root) return;
  int at = mb_embed_root_cloak_find(b, root);
  if (at >= 0) b->roots[at] = 0;
  for (int k = 0; b->slots && k < b->n; k++)
    if (!b->slots[k].on && b->slots[k].root == root) b->slots[k].root = 0;
}

// Every owed uncloak tried again: done, forgotten; failed, kept. A slot's debt of a root another slot asks again is
// that slot's now: let go of.
static inline void mb_embed_root_cloak_retry(MbEmbedCloakBook *b, mb_embed_cloak_fn fn, void *ctx) {
  if (!b || !b->slots || !fn) return;
  for (int k = 0; b->roots && k < b->roots_n; k++) {
    uintptr_t r = b->roots[k];
    if (!r) continue;
    if (mb_embed_root_cloak_held(b, -1, r)) {
      for (int s = 0; s < b->n; s++)
        if (!b->slots[s].on && b->slots[s].root == r) b->slots[s].root = 0;
    } else if (fn(r, 0, ctx)) {
      mb_embed_root_cloak_forget(b, r);
    }
  }
}

// Slot `wid` asking root window `root` cloaked (`on` nonzero, `root` nonzero) or not, the platform's calls made
// through `fn`; what is owed retried first.
// On: `root` given its entry (refused, 0, nothing changed, when it has none and every entry is taken) and cloaked
// (refused, 0, nothing changed); then the root the slot had before, another one (the surface moved), uncloaked if no
// other slot asks it. 1 once `root` is cloaked and the slot's: the old root's uncloak refused leaves it owed (its
// entry kept, retried), not this call's failure.
// Off: the root it had cloaked (not the one it is in now) uncloaked if no other slot asks it. 1 when done or nothing
// needed doing (it asked nothing, or another slot still asks it); 0 when refused: the slot still owes it, and asking
// off again calls it again.
static inline int mb_embed_root_cloak_set(MbEmbedCloakBook *b, int wid, uintptr_t root, int on, mb_embed_cloak_fn fn,
                                          void *ctx) {
  if (!b || !b->slots || !b->roots || !fn || wid < 0 || wid >= b->n || (on && !root)) return 0;
  mb_embed_root_cloak_retry(b, fn, ctx);
  MbEmbedRootCloak *s = &b->slots[wid];
  uintptr_t had = s->root;
  uintptr_t want = on ? root : 0;
  uintptr_t uncloak = had && had != want && !mb_embed_root_cloak_held(b, wid, had) ? had : 0;
  if (on) {
    int at = mb_embed_root_cloak_find(b, root);
    if (at < 0) at = mb_embed_root_cloak_find(b, 0);  // (a free entry)
    if (at < 0) return 0;
    if (!fn(root, 1, ctx)) return 0;
    b->roots[at] = root;
    s->root = root;
    s->on = 1;
    if (uncloak && fn(uncloak, 0, ctx)) mb_embed_root_cloak_forget(b, uncloak);
    return 1;
  }
  s->on = 0;
  if (!uncloak) {
    s->root = 0;
    return 1;
  }
  if (!fn(uncloak, 0, ctx)) return 0;  // (s->root still `had`: owed)
  mb_embed_root_cloak_forget(b, uncloak);
  s->root = 0;
  return 1;
}

// Slot `wid` gone (detached, closed): what it asked or owed let go of, its root uncloaked if no other slot asks it,
// owed (its entry kept, retried) if that is refused; what is owed retried first.
static inline void mb_embed_root_cloak_drop(MbEmbedCloakBook *b, int wid, mb_embed_cloak_fn fn, void *ctx) {
  if (!b || !b->slots || !fn || wid < 0 || wid >= b->n) return;
  mb_embed_root_cloak_retry(b, fn, ctx);
  uintptr_t had = b->slots[wid].root;
  b->slots[wid].root = 0;
  b->slots[wid].on = 0;
  if (had && !mb_embed_root_cloak_held(b, wid, had) && fn(had, 0, ctx)) mb_embed_root_cloak_forget(b, had);
}

#endif
