// What pointing devices the machine has (@hostapi.pointer_kinds, @hostapi.hover_kinds), as Chromium tells the CSS
// interaction media features (`pointer`, `hover`, `any-pointer`, `any-hover`): the sets its `ui::GetAvailablePointerAndHoverTypes`
// gives Blink, from the same system facts. Pure, no system's headers: Windows (win_app.c) and Linux (linux_app.c) read
// the facts and hand them here (packages/host/tests/hotkey_and_single_instance_test.c).
//
// A coarse pointer is a touch digitizer as the system reports one: a remote desktop's virtual digitizer counts as Chromium
// counts it, it is not told apart from a touch screen.
#ifndef MB_POINTER_KINDS_H
#define MB_POINTER_KINDS_H

// The sets (ui/base/pointer/pointer_device.h): a pointer's, none, coarse or fine; a hover's, none or able to.
enum {
  MB_POINTER_NONE = 1,
  MB_POINTER_COARSE = 2,
  MB_POINTER_FINE = 4,
  MB_HOVER_NONE = 1,
  MB_HOVER_HOVER = 2,
};

// GetSystemMetrics(SM_DIGITIZER)'s bits (winuser.h).
enum {
  MB_NID_INTEGRATED_TOUCH = 0x01,
  MB_NID_EXTERNAL_TOUCH = 0x02,
  MB_NID_READY = 0x80,
};

// GetAutoRotationState's states that say the machine is no tablet (AR_NOT_SUPPORTED, AR_LAPTOP, AR_NOSENSOR), and the
// power roles of a tablet (PlatformRoleMobile 2, PlatformRoleSlate 8).
enum {
  MB_AR_NOT_A_TABLET = 0x10 | 0x20 | 0x80,
  MB_ROLE_MOBILE = 2,
  MB_ROLE_SLATE = 8,
};

// Whether a Windows machine is used as a tablet (base/win/win_util.cc IsDeviceUsedAsATablet): it can be touched
// (SM_MAXIMUMTOUCHES), is not docked (SM_SYSTEMDOCKED), can turn (`rotation`: GetAutoRotationState's, -1 where it cannot
// be asked), and is a mobile's or a slate's by its power role, folded flat (SM_CONVERTIBLESLATEMODE 0).
static inline int mb_win_used_as_tablet(int max_touches, int docked, int rotation, int role, int slate_mode) {
  if (max_touches <= 0) return 0;
  if (docked) return 0;
  if (rotation >= 0 && (rotation & MB_AR_NOT_A_TABLET)) return 0;
  if (role != MB_ROLE_MOBILE && role != MB_ROLE_SLATE) return 0;
  return slate_mode == 0;
}

// Whether a Windows machine has a touch digitizer ready (pointer_device_win.cc IsTouchDevicePresent).
static inline int mb_win_touch_ready(int digitizer) {
  return (digitizer & MB_NID_READY) && (digitizer & (MB_NID_INTEGRATED_TOUCH | MB_NID_EXTERNAL_TOUCH));
}

// Windows (pointer_device_win.cc GetAvailablePointerAndHoverTypesImpl): a tablet in use is coarse and cannot hover;
// else a touch digitizer ready adds coarse, a mouse (SM_MOUSEPRESENT) adds fine and hovering.
static inline void mb_win_pointer_kinds(int digitizer, int mouse_present, int used_as_tablet, int *pointer, int *hover) {
  if (used_as_tablet) {
    *pointer = MB_POINTER_COARSE;
    *hover = MB_HOVER_NONE;
    return;
  }
  int p = mb_win_touch_ready(digitizer) ? MB_POINTER_COARSE : 0;
  int h = MB_HOVER_NONE;
  if (mouse_present) {
    p |= MB_POINTER_FINE;
    h = MB_HOVER_HOVER;
  }
  *pointer = p ? p : MB_POINTER_NONE;
  *hover = h;
}

// Whether Windows' sets are to be read (again) as they are asked: never read yet, or read before the first window
// was there to be told of a pointing device coming or going (`told`: RegisterPointerDeviceNotifications asked, done or
// refused; `has_window`: the first window made), so the window made after asks to be told and the sets are read anew.
static inline int mb_win_pointer_kinds_stale(int read, int told, int has_window) {
  return !read || (!told && has_window);
}

// Linux (pointer_device_linux.cc): a touch screen among the input devices adds coarse; a mouse, a touchpad or a
// pointing stick adds fine and hovering. With no seat yet (`have_seat` 0: no display open) nothing is said (0, the
// sets left as they are): the ui takes its system's until there is a seat to read and be told of. 1 said.
static inline int mb_linux_pointer_kinds(int have_seat, int touch_screens, int mice, int *pointer, int *hover) {
  if (!have_seat) return 0;
  int p = touch_screens > 0 ? MB_POINTER_COARSE : 0;
  int h = MB_HOVER_NONE;
  if (mice > 0) {
    p |= MB_POINTER_FINE;
    h = MB_HOVER_HOVER;
  }
  *pointer = p ? p : MB_POINTER_NONE;
  *hover = h;
  return 1;
}

#endif
