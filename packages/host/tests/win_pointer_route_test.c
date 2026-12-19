// Unit tests for Windows canvas vs. embedded native view pointer routing and hover-leave
// transitions (`win_pointer_route.h`).
#include <stdio.h>
#include <stdlib.h>
#include "win_pointer_route.h"

static int failures = 0;

static void check(int cond, const char *msg) {
  if (!cond) {
    fprintf(stderr, "FAIL: %s\n", msg);
    failures++;
  }
}

int main(void) {
  // 1. Canvas drag protection: native views must NEVER steal mouse events while canvas owns capture or right button.
  check(mb_win_route_should_try_views(0, 0) == 1, "idle pointer may route to native views");
  check(mb_win_route_should_try_views(1, 0) == 0, "left-button canvas capture blocks native view routing");
  check(mb_win_route_should_try_views(2, 0) == 0, "middle-button canvas capture blocks native view routing");
  check(mb_win_route_should_try_views(0, 1) == 0, "right-button canvas drag blocks native view routing");

  // 2. Canvas -> native view move emits pointer-leave EXACTLY ONCE, and subsequent moves inside view emit none.
  int canvas_hovered = 1;
  check(mb_win_route_on_view_took_mouse(&canvas_hovered, 1, 0, 0) == 1,
        "first move into native view emits canvas pointer-leave");
  check(canvas_hovered == 0, "canvas_hovered cleared after moving into native view");
  check(mb_win_route_on_view_took_mouse(&canvas_hovered, 1, 0, 0) == 0,
        "subsequent moves inside native view do not re-emit pointer-leave");

  // 3. WM_MOUSELEAVE after leaving to native view must NOT double-emit pointer-leave.
  check(mb_win_route_on_canvas_mouse_leave(&canvas_hovered, 0, 0) == 0,
        "WM_MOUSELEAVE after native-view leave does not double-emit pointer-leave");

  // 4. Moving back onto canvas re-arms canvas_hovered; next native view entry or WM_MOUSELEAVE emits once again.
  canvas_hovered = 1;
  check(mb_win_route_on_view_took_mouse(&canvas_hovered, 1, 0, 1) == 0,
        "move into native view with button held does not emit hover leave");
  check(canvas_hovered == 1, "canvas_hovered stays set while button held on move");
  check(mb_win_route_on_view_took_mouse(&canvas_hovered, 0, 1, 1) == 1,
        "button-down directly into native view forces canvas pointer-leave");
  check(canvas_hovered == 0, "canvas_hovered cleared on button-down into native view");

  // 5. WM_MOUSELEAVE while dragging on canvas must NOT emit leave prematurely.
  canvas_hovered = 1;
  check(mb_win_route_on_canvas_mouse_leave(&canvas_hovered, 1, 0) == 0,
        "WM_MOUSELEAVE during left-button canvas drag does not emit leave");
  check(canvas_hovered == 1, "canvas_hovered preserved during drag");
  check(mb_win_route_on_canvas_mouse_leave(&canvas_hovered, 0, 1) == 0,
        "WM_MOUSELEAVE during right-button canvas drag does not emit leave");
  check(mb_win_route_on_canvas_mouse_leave(&canvas_hovered, 0, 0) == 1,
        "WM_MOUSELEAVE when idle emits pointer-leave once");
  check(canvas_hovered == 0, "canvas_hovered cleared after idle WM_MOUSELEAVE");

  // 6. Button-up ending over a pass-through native view or outside client area emits leave once.
  canvas_hovered = 1;
  check(mb_win_route_on_canvas_up_leave(&canvas_hovered, 1, 0, 1, 1) == 0,
        "button-up with another button still captured does not emit leave");
  check(mb_win_route_on_canvas_up_leave(&canvas_hovered, 0, 0, 1, 0) == 0,
        "button-up on canvas inside client rect keeps hover");
  check(canvas_hovered == 1, "canvas_hovered stays set when releasing on canvas");
  check(mb_win_route_on_canvas_up_leave(&canvas_hovered, 0, 0, 1, 1) == 1,
        "button-up over pass-through native view emits canvas pointer-leave");
  check(canvas_hovered == 0, "canvas_hovered cleared after releasing over native view");
  check(mb_win_route_on_canvas_up_leave(&canvas_hovered, 0, 0, 1, 1) == 0,
        "duplicate button-up leave does not re-emit");

  canvas_hovered = 1;
  check(mb_win_route_on_canvas_up_leave(&canvas_hovered, 0, 0, 0, 0) == 1,
        "button-up outside client rect emits canvas pointer-leave");
  check(canvas_hovered == 0, "canvas_hovered cleared after releasing outside window");

  // 7. Right-button released outside window (WM_RBUTTONUP lost): reconcile clears stale right_down
  //    and reports 1 (so host emits pointer-cancel button 2) while restoring native-view routing & leave.
  int right_down = 1;
  check(mb_win_route_should_try_views(0, right_down) == 0,
        "active right-button drag blocks native view routing while MK_RBUTTON is held");
  check(mb_win_route_reconcile_right_down(&right_down, 1) == 0,
        "reconcile returns 0 and preserves right_down while logical right button is still held");
  check(right_down == 1, "right_down stays 1 while held");
  check(mb_win_route_reconcile_right_down(&right_down, 0) == 1,
        "reconcile returns 1 and clears stale right_down once logical right button is released");
  check(right_down == 0, "right_down cleared to 0");
  check(mb_win_route_reconcile_right_down(&right_down, 0) == 0,
        "subsequent reconcile returns 0 when already cleared (no duplicate cancel)");
  check(mb_win_route_should_try_views(0, right_down) == 1,
        "native view routing recovers immediately after stale right_down is cleared");
  canvas_hovered = 1;
  check(mb_win_route_on_view_took_mouse(&canvas_hovered, 1, 0, 0) == 1,
        "canvas pointer-leave recovers immediately after stale right_down is cleared");
  check(canvas_hovered == 0, "canvas_hovered cleared on recovered native-view entry");

  // 8. Client mouse input (WM_MOUSEMOVE / WM_LBUTTONDOWN) clears stale HTMAXBUTTON snap hover
  //    when WM_MOUSEMOVE arrives before WM_NCMOUSELEAVE, without disturbing an active snap press.
  check(mb_win_route_should_clear_snap_on_client_mouse(1, 0) == 1,
        "stale snap hover (snap_state=1, snap_held=0) clears on client mouse input");
  check(mb_win_route_should_clear_snap_on_client_mouse(0, 0) == 0,
        "idle snap state (snap_state=0, snap_held=0) does not trigger redundant clear");
  check(mb_win_route_should_clear_snap_on_client_mouse(2, 1) == 0,
        "held snap press (snap_state=2, snap_held=1) is not cleared by client mouse input");
  check(mb_win_route_should_clear_snap_on_client_mouse(1, 1) == 0,
        "held snap state (snap_state=1, snap_held=1) is not cleared by client mouse input");

  // End-to-end transition: pointer hovers HTMAXBUTTON (snap_state=1, snap_held=0) and crosses
  // directly into HTCLIENT where WM_MOUSEMOVE arrives before WM_NCMOUSELEAVE.
  int snap_state = 1;
  int snap_held = 0;
  if (mb_win_route_should_clear_snap_on_client_mouse(snap_state, snap_held)) snap_state = 0;
  check(snap_state == 0,
        "HTMAXBUTTON -> HTCLIENT WM_MOUSEMOVE clears snap_state immediately before WM_NCMOUSELEAVE");
  check(mb_win_route_should_clear_snap_on_client_mouse(snap_state, snap_held) == 0,
        "subsequent client WM_MOUSEMOVE sees already-cleared snap_state");

  if (failures > 0) {
    fprintf(stderr, "win_pointer_route_test: %d failure(s)\n", failures);
    return 1;
  }
  printf("win_pointer_route_test: ok\n");
  return 0;
}
