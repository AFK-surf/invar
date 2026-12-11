// Pure-C policy and easing helpers for whole-window fade-out / fade-in during updater restarts.
// Shared across macOS (`mac_app.m`), Windows (`win_app.c` / `win_life.h` / `win_update.h`), and
// Linux (`linux_app.c` / `linux_update.h`). Zero OS headers (tested by `update_fade_test.c`).
#ifndef MB_UPDATE_FADE_H
#define MB_UPDATE_FADE_H

#include <stdint.h>

enum {
  MB_UPDATE_FADE_OUT_MS = 200,
  MB_UPDATE_FADE_IN_MS = 260,
  MB_UPDATE_FADE_STEP_MS = 16
};

// Matches Win32 WS_EX_LAYERED without pulling in <windows.h>.
#define MB_UPDATE_FADE_EX_LAYERED 0x00080000u

// True when a restart-update fade transition should run for a window (skipped under reduced motion,
// scripted/bench runs, native fullscreen spaces, embedded surfaces, and child windows).
static inline int mb_update_fade_should_run(
    int reduced_motion, int scripted, int bench, int fullscreen, int embedded, int child_window) {
  return (!reduced_motion && !scripted && !bench && !fullscreen && !embedded && !child_window) ? 1 : 0;
}

// True when the current process was relaunched by `stillfail-updater` (which injects a non-empty
// `STILLFAIL_UPDATER_NONCE` into the new build's environment).
static inline int mb_update_fade_is_relaunch(const char *nonce_env) {
  return (nonce_env && nonce_env[0] != '\0') ? 1 : 0;
}

// True when the fade timer has reached or passed `duration_ms` (fail-closed on NaN / <= 0).
static inline int mb_update_fade_done(double elapsed_ms, double duration_ms) {
  if (!(duration_ms > 0.0)) return 1;
  return !(elapsed_ms < duration_ms) ? 1 : 0;
}

// Window opacity in [0.0, 1.0] at `elapsed_ms` into a `duration_ms` fade:
//   - fade-out (`fade_in == 0`): cubic ease-in-out from 1.0 to 0.0
//   - fade-in  (`fade_in != 0`): quartic ease-out from 0.0 to 1.0
static inline double mb_update_fade_alpha(int fade_in, double elapsed_ms, double duration_ms) {
  if (!(duration_ms > 0.0)) return fade_in ? 1.0 : 0.0;
  double u = elapsed_ms / duration_ms;
  if (!(u > 0.0)) u = 0.0;
  if (u >= 1.0) u = 1.0;
  if (fade_in) {
    double inv = 1.0 - u;
    return 1.0 - inv * inv * inv * inv;
  }
  double e;
  if (u < 0.5) {
    e = 4.0 * u * u * u;
  } else {
    double t = -2.0 * u + 2.0;
    e = 1.0 - (t * t * t) * 0.5;
  }
  return 1.0 - e;
}

// Computes updated Win32 `GWL_EXSTYLE` layered bit for GDI-redirected (`!no_redir`) window fade,
// preserving any pre-existing `WS_EX_LAYERED` owned by click-through (`layered_by_other`) or caller.
static inline uint32_t mb_update_fade_layered_ex_style(
    uint32_t cur_ex, int fading, int *layered_by_fade, int layered_by_other) {
  int owned = layered_by_fade ? *layered_by_fade : 0;
  uint32_t next = cur_ex;
  if (fading) {
    if ((next & MB_UPDATE_FADE_EX_LAYERED) == 0u) {
      next |= MB_UPDATE_FADE_EX_LAYERED;
      owned = 1;
    }
  } else if (owned) {
    if (!layered_by_other) next &= ~MB_UPDATE_FADE_EX_LAYERED;
    owned = 0;
  }
  if (layered_by_fade) *layered_by_fade = owned;
  return next;
}

#endif
