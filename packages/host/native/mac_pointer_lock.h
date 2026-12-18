// macOS pointer lock lifecycle (@hostapi.set_pointer_lock): binds the lock to the specific
// window (`lock_wid` + weak `lock_win`) that requested it, enforces visibility/occlusion/focus
// preconditions on entry and sync, and guarantees balanced cursor associate/unhide on every
// release path. Included by mac_app.m and unit-tested directly by mac_pointer_lock_test.m.
#ifndef INVAR_MAC_POINTER_LOCK_H
#define INVAR_MAC_POINTER_LOCK_H

#ifndef MB_POINTER_LOCK_ASSOCIATE
#define MB_POINTER_LOCK_ASSOCIATE(assoc) CGAssociateMouseAndMouseCursorPosition((assoc))
#endif
#ifndef MB_POINTER_LOCK_HIDE
#define MB_POINTER_LOCK_HIDE() [NSCursor hide]
#endif
#ifndef MB_POINTER_LOCK_UNHIDE
#define MB_POINTER_LOCK_UNHIDE() [NSCursor unhide]
#endif

static int lock_on;
static int lock_wid = -1;
static __weak NSWindow *lock_win;
static double lock_dx, lock_dy;

static BOOL mac_pointer_lock_window_valid(int wid, NSWindow *expected_win) {
  if (wid < 0 || displays_off() || !MB_APP_IS_ACTIVE()) return NO;
  MBWinSlot *slot = win_slot_of(wid);
  NSWindow *w = slot.win;
  if (!w) return NO;
  if (expected_win && w != expected_win) return NO;
  if (!w.isKeyWindow || !w.isVisible || w.isMiniaturized) return NO;
  if ((w.occlusionState & NSWindowOcclusionStateVisible) == 0) return NO;
  return YES;
}

static BOOL mac_pointer_lock_held_by(int wid) {
  if (!lock_on || lock_wid != wid) return NO;
  NSWindow *held = lock_win;
  MBWinSlot *slot = win_slot_of(wid);
  return held != nil && slot && slot.win == held;
}

static void lock_moved(int wid, NSEvent *e) {
  if (!mac_pointer_lock_held_by(wid)) return;
  lock_dx += e.deltaX;
  lock_dy += e.deltaY;
}

static void lock_set(int on) {
  if (!on) {
    lock_wid = -1;
    lock_win = nil;
  }
  if (on == lock_on) return;
  lock_on = on;
  lock_dx = lock_dy = 0;
  MB_POINTER_LOCK_ASSOCIATE(on ? false : true);
  if (on) MB_POINTER_LOCK_HIDE();
  else MB_POINTER_LOCK_UNHIDE();
}

static void mac_pointer_lock_release(void) {
  if (lock_on) lock_set(0);
}

static void mac_pointer_lock_release_window(int wid, NSWindow *w) {
  if (!lock_on) return;
  NSWindow *held = lock_win;
  if (lock_wid == wid || (w && held == w) || held == nil) lock_set(0);
}

static void mac_pointer_lock_sync(void) {
  if (!lock_on) return;
  NSWindow *held = lock_win;
  if (!held || !mac_pointer_lock_window_valid(lock_wid, held)) lock_set(0);
}

void mb_host_pointer_lock(int32_t on) {
  // Held only for the calling window while it is key, visible, non-miniaturized, and unobstructed.
  if (on) {
    if (!mac_pointer_lock_window_valid(win_active, nil)) return;
    MBWinSlot *slot = win_slot_of(win_active);
    if (lock_on && (lock_wid != win_active || lock_win != slot.win)) {
      lock_dx = lock_dy = 0;
    }
    lock_wid = win_active;
    lock_win = slot.win;
    lock_set(1);
    return;
  }
  MBWinSlot *slot = win_slot_of(win_active);
  mac_pointer_lock_release_window(win_active, slot.win);
  mac_pointer_lock_sync();
}

int32_t mb_host_pointer_locked(void) { return mac_pointer_lock_held_by(win_active) ? 1 : 0; }

void mb_host_pointer_delta(double *out) {
  if (!mac_pointer_lock_held_by(win_active)) {
    out[0] = 0;
    out[1] = 0;
    return;
  }
  out[0] = lock_dx;
  out[1] = lock_dy;
  lock_dx = lock_dy = 0;
}

#endif
