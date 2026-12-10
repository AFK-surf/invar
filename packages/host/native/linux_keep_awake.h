// The display kept on (@hostapi.keep_awake) on Linux: what is asked of org.freedesktop.ScreenSaver and when, apart
// from how (linux_device.h makes the calls on the session bus, each one async on the GTK main loop: nothing waits on
// the bus). Pure C, no GLib: its tests drive it with calls of their own (packages/host/tests/linux_keep_awake_test.c).
//
// One call at most under way at a time (the bus got, or Inhibit), so no answer is ever stale; as each comes back it
// goes on toward what is asked now (`want`), whatever was asked meanwhile:
// - kept on twice: one Inhibit; let go twice (or never kept): no UnInhibit;
// - let go while the bus or Inhibit is still on its way: its cookie, as it comes, let go of at once (no inhibition
//   left behind); kept on again before then: the cookie kept;
// - no session bus, or no screen saver on it (a headless run, a bare window manager): nothing held, nothing retried
//   by itself, and the next keep_awake(1) tries again from the bus.

#ifndef MB_LINUX_KEEP_AWAKE_H
#define MB_LINUX_KEEP_AWAKE_H

#include <stdint.h>

typedef struct mb_keep_awake mb_keep_awake;

// How it is asked (each started, never waited on; its end told back by mb_keep_awake_bus_got /
// mb_keep_awake_inhibited, on the same thread, later).
typedef struct mb_keep_awake_calls {
  void (*bus_get)(mb_keep_awake *k);                     // the session bus: then mb_keep_awake_bus_got
  void (*inhibit)(mb_keep_awake *k);                     // Inhibit(app, reason): then mb_keep_awake_inhibited
  void (*uninhibit)(mb_keep_awake *k, uint32_t cookie);  // UnInhibit(cookie): nothing told back
} mb_keep_awake_calls;

struct mb_keep_awake {
  const mb_keep_awake_calls *calls;
  void *user;
  int want;         // what was asked last (keep_awake's `on`)
  int bus;          // the session bus got
  int busy;         // the bus or Inhibit under way
  int held;         // an inhibition held, by `cookie`
  uint32_t cookie;
};

static inline void mb_keep_awake_init(mb_keep_awake *k, const mb_keep_awake_calls *calls, void *user) {
  k->calls = calls;
  k->user = user;
  k->want = 0;
  k->bus = 0;
  k->busy = 0;
  k->held = 0;
  k->cookie = 0;
}

// On toward what is asked, unless a call is under way (its end goes on from there).
static inline void mb_keep_awake_step(mb_keep_awake *k) {
  if (k->busy) return;
  if (k->want && !k->held) {
    k->busy = 1;
    if (k->bus) k->calls->inhibit(k);
    else k->calls->bus_get(k);
  } else if (!k->want && k->held) {
    uint32_t cookie = k->cookie;
    k->held = 0;
    k->cookie = 0;
    k->calls->uninhibit(k, cookie);
  }
}

// keep_awake(on): the display kept on, or let go.
static inline void mb_keep_awake_set(mb_keep_awake *k, int on) {
  k->want = on != 0;
  mb_keep_awake_step(k);
}

// The session bus got (`ok`), or none: on toward what is asked; none, nothing more till it is asked again.
static inline void mb_keep_awake_bus_got(mb_keep_awake *k, int ok) {
  if (!k->busy || k->bus) return;
  k->busy = 0;
  if (!ok) return;
  k->bus = 1;
  mb_keep_awake_step(k);
}

// Inhibit answered with `cookie` (`ok`), or failed: held then, and on toward what is asked (let go of at once where
// that was asked meanwhile); failed, nothing held, the bus got again as it is next asked (it may have gone).
static inline void mb_keep_awake_inhibited(mb_keep_awake *k, int ok, uint32_t cookie) {
  if (!k->busy || !k->bus) return;
  k->busy = 0;
  if (!ok) {
    k->bus = 0;
    return;
  }
  k->held = 1;
  k->cookie = cookie;
  mb_keep_awake_step(k);
}

#endif
