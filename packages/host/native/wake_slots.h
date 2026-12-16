// The app's wakes (@hostapi.wake_after) as the Linux and Windows hosts keep them (linux_app.c, win_app.c): each
// window's its own, as macOS's, iOS's, Android's and the web's are. A window's frame lets go of the wake its frame
// before asked as it begins (the app asks again, as each frame ends, for each moment it still waits on: fx_frame_end),
// and a wake met asks a frame of its window alone. One wake for the run (what they were) let a frame of one window take
// back the wake another's frame had just asked for, and woke every window for any one's. A wake asked outside any
// window's frame where no window is in place (`MB_WAKE_LOOSE`: an embedded run before its first window) is the run's:
// met, every window is asked a frame. Kept free of GTK and Win32 so packages/host/tests/wake_slots_test.c runs it.
#pragma once

#include <math.h>

#ifndef MB_WAKE_SLOTS
#define MB_WAKE_SLOTS 32  // (the hosts' MB_WINS at most: linux.h 16, win.h 32)
#endif
#define MB_WAKE_LOOSE (-1)

typedef struct MBWakeSlots {
  // each window's wake (ms, the host's clock) where `armed`
  double at[MB_WAKE_SLOTS];
  unsigned char armed[MB_WAKE_SLOTS];
  // the run's own, asked where no window is in place, where `loose_armed`
  double loose;
  unsigned char loose_armed;
} MBWakeSlots;
// (none asked as made: all zero, as a static one is ({0}), what each field says by its `armed`, any time a wake's)

static inline void mb_wake_slots_init(MBWakeSlots *w) {
  for (int k = 0; k < MB_WAKE_SLOTS; k++) {
    w->at[k] = 0.0;
    w->armed[k] = 0;
  }
  w->loose = 0.0;
  w->loose_armed = 0;
}

// Window `k`'s (MB_WAKE_LOOSE: the run's) wake asked for `t`: the earliest kept.
static inline void mb_wake_slots_ask(MBWakeSlots *w, int k, double t) {
  if (!isfinite(t)) return;
  int own = k >= 0 && k < MB_WAKE_SLOTS;
  double *s = own ? &w->at[k] : &w->loose;
  unsigned char *on = own ? &w->armed[k] : &w->loose_armed;
  if (!*on || t < *s) {
    *s = t;
    *on = 1;
  }
}

// Window `k`'s frame begun: the wake its frames asked let go of (its frame asks again for what it still waits on).
static inline void mb_wake_slots_frame_begun(MBWakeSlots *w, int k) {
  if (k >= 0 && k < MB_WAKE_SLOTS) w->armed[k] = 0;
}

// Window `k` closed (or its slot made anew): its wake gone with it.
static inline void mb_wake_slots_drop(MBWakeSlots *w, int k) {
  if (k >= 0 && k < MB_WAKE_SLOTS) w->armed[k] = 0;
}

// The earliest of all the wakes, -1 none: what the run's loop waits no longer than.
static inline double mb_wake_slots_next(const MBWakeSlots *w) {
  int any = w->loose_armed;
  double n = w->loose;
  for (int k = 0; k < MB_WAKE_SLOTS; k++) {
    if (w->armed[k] && (!any || w->at[k] < n)) {
      n = w->at[k];
      any = 1;
    }
  }
  return any ? (n < 0.0 ? 0.0 : n) : -1.0;
}

// The wakes met by `now`, each let go of: `due(k, ctx)` for each window whose wake is met, and `due(MB_WAKE_LOOSE,
// ctx)` once for the run's. How many were met.
static inline int mb_wake_slots_due(MBWakeSlots *w, double now, void (*due)(int k, void *ctx), void *ctx) {
  int met = 0;
  for (int k = 0; k < MB_WAKE_SLOTS; k++) {
    if (w->armed[k] && now >= w->at[k]) {
      w->armed[k] = 0;
      met++;
      due(k, ctx);
    }
  }
  if (w->loose_armed && now >= w->loose) {
    w->loose_armed = 0;
    met++;
    due(MB_WAKE_LOOSE, ctx);
  }
  return met;
}
