// The app thread owns the clock. Only the pending request crosses threads,
// under the event lock. A late tick from a stopped clock cannot fill it.
#ifndef MB_OHOS_REFRESH_H
#define MB_OHOS_REFRESH_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <native_display_soloist/native_display_soloist.h>
#include "frame_pace.h"

// A change in the display's rate alone must not restart drawing.
typedef struct {
  double density, font;
  bool dark;
} OhosAppearance;

static inline bool oh_device_redraw(bool told, OhosAppearance old, OhosAppearance next) {
  return !told || old.dark != next.dark || old.density != next.density || old.font != next.font;
}

// Wait for the target beat without keeping the continuous clock running.
// The earliest timer wins. An ordinary frame request still preempts it.
static inline bool oh_refresh_pace(double began, double top, double hz, double *wake_at) {
  int every = mb_frame_pace_every(top, hz);
  if (began < 0 || every <= 1) return false;
  double at = began + mb_frame_pace_tick_wake_ms(1000.0 / top, every);
  if (!isfinite(at)) return false;
  if (at < *wake_at) *wake_at = at;
  return true;
}

typedef struct {
  OH_DisplaySoloist *clock;
  int running, failed;
  uintptr_t generation;
} OhosRefresh;

static inline int oh_refresh_rate(int hz, int shown, int drawing) {
  return shown && drawing && hz > 60 ? hz : 0;
}

static inline void oh_refresh_stop(OhosRefresh *r) {
  if (OH_DisplaySoloist_Stop(r->clock) != 0) {
    OH_DisplaySoloist_Destroy(r->clock);
    r->clock = NULL;
  }
  r->running = 0;
}

// End of the clock's lifetime, not an idle gap between frames.
static inline void oh_refresh_destroy(OhosRefresh *r) {
  if (r->running) OH_DisplaySoloist_Stop(r->clock);
  if (r->clock) OH_DisplaySoloist_Destroy(r->clock);
  *r = (OhosRefresh){0};
}

// Zero means a one-shot NativeVSync request. Never reuse its tag for a stream.
static inline uintptr_t oh_refresh_tag(OhosRefresh *r, int hz) {
  if (!hz || hz == r->failed) return 0;
  if (!r->running) {
    r->generation++;
    if (!r->generation) r->generation = 1;
  }
  return r->generation;
}

// API 18 reports the current rate, not a list of panel modes. Do not
// advertise a range beyond what the window's display has reported.
static inline int oh_refresh_start(OhosRefresh *r, int hz, OH_DisplaySoloist_FrameCallback tick) {
  if (r->running) return 1;
  if (!r->clock) r->clock = OH_DisplaySoloist_Create(false);
  DisplaySoloist_ExpectedRateRange range = {.min = 60, .max = hz, .expected = hz};
  if (r->clock && OH_DisplaySoloist_SetExpectedFrameRateRange(r->clock, &range) == 0 &&
      OH_DisplaySoloist_Start(r->clock, tick, (void *)r->generation) == 0) {
    r->running = hz;
    r->failed = 0;
    return 1;
  }
  r->failed = hz;
  return 0;
}
#endif
