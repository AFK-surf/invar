// Pure state-machine helpers for Windows canvas vs. embedded native view pointer routing.
// Shared by win_app.c and standalone host unit tests (packages/host/tests/win_pointer_route_test.c).
#pragma once

// Reconcile tracked right-button state against the live logical button state.
// WM_RBUTTONDOWN does not hold SetCapture, so releasing the right button outside the window
// drops WM_RBUTTONUP; returns 1 when a stale right_down was cleared (1 -> 0) so the host can
// also emit pointer-cancel (kind 3, button 2) to keep app button state in sync.
static inline int mb_win_route_reconcile_right_down(int *right_down, int rbutton_logical_down) {
  if (right_down && *right_down && !rbutton_logical_down) {
    *right_down = 0;
    return 1;
  }
  return 0;
}

// Whether a Win32 mouse message may be offered to embedded native views (mb_views_input).
// While the canvas holds an active drag (left/middle capture or right button down), mouse moves
// and releases belong exclusively to the canvas so dragging over a native view cannot be stolen.
static inline int mb_win_route_should_try_views(int mouse_captured_mask, int right_down) {
  return mouse_captured_mask == 0 && right_down == 0;
}

// Called after mb_views_input() took a mouse message for an embedded native view.
// Returns 1 if the canvas must emit pointer-leave (kind 7, -1, -1, 0) on this transition
// (clearing *canvas_hovered from 1 -> 0); returns 0 if already left or while a button is held on move.
static inline int mb_win_route_on_view_took_mouse(int *canvas_hovered, int is_move, int is_button_down,
                                                  int buttons_held) {
  if (!canvas_hovered || !*canvas_hovered) return 0;
  if (is_button_down) {
    *canvas_hovered = 0;
    return 1;
  }
  if (is_move && !buttons_held) {
    *canvas_hovered = 0;
    return 1;
  }
  return 0;
}

// Called on WM_MOUSELEAVE for the host window.
// Emits pointer-leave once if the canvas currently holds hover and no canvas drag is active.
static inline int mb_win_route_on_canvas_mouse_leave(int *canvas_hovered, int mouse_captured_mask, int right_down) {
  if (!canvas_hovered || !*canvas_hovered) return 0;
  if (mouse_captured_mask != 0 || right_down != 0) return 0;
  *canvas_hovered = 0;
  return 1;
}

// Called after a canvas button-up releases a drag.
// If no canvas button remains held and the release landed outside the client area or over a
// pass-through native view, clears *canvas_hovered and returns 1 to emit pointer-leave.
static inline int mb_win_route_on_canvas_up_leave(int *canvas_hovered, int mouse_captured_mask, int right_down,
                                                  int in_client, int pass_through) {
  if (!canvas_hovered || !*canvas_hovered) return 0;
  if (mouse_captured_mask != 0 || right_down != 0) return 0;
  if (in_client && !pass_through) return 0;
  *canvas_hovered = 0;
  return 1;
}

// Called when client-area pointer input (WM_MOUSEMOVE / WM_LBUTTONDOWN) arrives on a window.
// When the pointer crosses from HTMAXBUTTON into HTCLIENT, WM_MOUSEMOVE can arrive before
// WM_NCMOUSELEAVE; returns 1 when stale snap hover (snap_state != 0 && !snap_held) should be cleared.
static inline int mb_win_route_should_clear_snap_on_client_mouse(int snap_state, int snap_held) {
  return snap_state != 0 && !snap_held;
}
