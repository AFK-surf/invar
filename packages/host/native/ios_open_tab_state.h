// Pure-C 4-state presentation/dismissal/reopen state machine for iOS SFSafariViewController
// tabs opened via `open_tab` and closed via `close_tab` (e.g. in-app OAuth / loopback login flows).
// Kept free of UIKit imports so host unit tests can exercise every transition directly.
#ifndef MB_IOS_OPEN_TAB_STATE_H
#define MB_IOS_OPEN_TAB_STATE_H

#include <stdint.h>

typedef enum {
  MB_IOS_TAB_IDLE = 0,
  MB_IOS_TAB_PRESENTING = 1,
  MB_IOS_TAB_PRESENTED = 2,
  MB_IOS_TAB_DISMISSING = 3,
} MBIosOpenTabPhase;

typedef enum {
  MB_IOS_TAB_ACT_NONE = 0,
  MB_IOS_TAB_ACT_PRESENT = 1,
  MB_IOS_TAB_ACT_DISMISS = 2,
} MBIosOpenTabAction;

typedef struct {
  uint64_t next_gen;
  uint64_t active_gen;
  MBIosOpenTabPhase phase;
  int close_pending;
  uint64_t reopen_gen;
} MBIosOpenTabState;

static inline uint64_t mb_ios_open_tab_next_gen(MBIosOpenTabState *s) {
  s->next_gen += 1;
  if (s->next_gen == 0) s->next_gen = 1;
  return s->next_gen;
}

// Returns the latest logically targeted tab generation:
// - `reopen_gen` if a newer serialized reopen is queued;
// - `active_gen` if currently PRESENTING or PRESENTED;
// - 0 if IDLE or DISMISSING with no reopen queued.
static inline uint64_t mb_ios_open_tab_latest_gen(const MBIosOpenTabState *s) {
  if (s->reopen_gen != 0) return s->reopen_gen;
  if (s->phase == MB_IOS_TAB_PRESENTING || s->phase == MB_IOS_TAB_PRESENTED) return s->active_gen;
  return 0;
}

// Requests presenting a new in-app browser tab.
// - IDLE: starts presenting immediately (returns ACT_PRESENT and writes new gen to *out_gen).
// - PRESENTING: allocates reopen_gen and marks close_pending so current tab dismisses once presented.
// - PRESENTED: allocates reopen_gen and begins dismissing current tab (returns ACT_DISMISS and writes current gen).
// - DISMISSING: allocates reopen_gen to run once dismissal completes.
static inline MBIosOpenTabAction mb_ios_open_tab_request_open(MBIosOpenTabState *s, uint64_t *out_gen) {
  if (s->phase == MB_IOS_TAB_IDLE) {
    s->active_gen = mb_ios_open_tab_next_gen(s);
    s->reopen_gen = 0;
    s->phase = MB_IOS_TAB_PRESENTING;
    s->close_pending = 0;
    if (out_gen) *out_gen = s->active_gen;
    return MB_IOS_TAB_ACT_PRESENT;
  }
  if (s->phase == MB_IOS_TAB_PRESENTING) {
    s->reopen_gen = mb_ios_open_tab_next_gen(s);
    s->close_pending = 1;
    if (out_gen) *out_gen = 0;
    return MB_IOS_TAB_ACT_NONE;
  }
  if (s->phase == MB_IOS_TAB_PRESENTED) {
    s->reopen_gen = mb_ios_open_tab_next_gen(s);
    s->close_pending = 0;
    s->phase = MB_IOS_TAB_DISMISSING;
    if (out_gen) *out_gen = s->active_gen;
    return MB_IOS_TAB_ACT_DISMISS;
  }
  s->reopen_gen = mb_ios_open_tab_next_gen(s);
  if (out_gen) *out_gen = 0;
  return MB_IOS_TAB_ACT_NONE;
}

// Called when `presentViewController:animated:completion:` completes for `gen`.
// Returns ACT_DISMISS if a close or reopen arrived while presenting.
static inline MBIosOpenTabAction mb_ios_open_tab_presented(MBIosOpenTabState *s, uint64_t gen) {
  if (s->phase != MB_IOS_TAB_PRESENTING || s->active_gen != gen) return MB_IOS_TAB_ACT_NONE;
  s->phase = MB_IOS_TAB_PRESENTED;
  if (s->close_pending) {
    s->close_pending = 0;
    s->phase = MB_IOS_TAB_DISMISSING;
    return MB_IOS_TAB_ACT_DISMISS;
  }
  return MB_IOS_TAB_ACT_NONE;
}

// Requests closing the tracked tab. `expected_gen == 0` targets the current latest tab (main thread);
// non-zero `expected_gen` is a cross-thread captured generation and is ignored without side effects
// if it does not match `mb_ios_open_tab_latest_gen(s)`.
static inline MBIosOpenTabAction mb_ios_open_tab_request_close(MBIosOpenTabState *s, uint64_t expected_gen) {
  if (s->phase == MB_IOS_TAB_IDLE) return MB_IOS_TAB_ACT_NONE;
  uint64_t latest = mb_ios_open_tab_latest_gen(s);
  if (expected_gen != 0 && expected_gen != latest) return MB_IOS_TAB_ACT_NONE;
  s->reopen_gen = 0;
  if (s->phase == MB_IOS_TAB_PRESENTING) {
    s->close_pending = 1;
    return MB_IOS_TAB_ACT_NONE;
  }
  if (s->phase == MB_IOS_TAB_PRESENTED) {
    s->close_pending = 0;
    s->phase = MB_IOS_TAB_DISMISSING;
    return MB_IOS_TAB_ACT_DISMISS;
  }
  return MB_IOS_TAB_ACT_NONE;
}

// Called when SFSafariViewControllerDelegate `safariViewControllerDidFinish:` fires before dismissal finishes.
// Moves the tracked tab into DISMISSING while preserving `active_gen` and `reopen_gen`.
static inline void mb_ios_open_tab_begin_dismiss(MBIosOpenTabState *s, uint64_t gen) {
  if (s->active_gen == gen && (s->phase == MB_IOS_TAB_PRESENTED || s->phase == MB_IOS_TAB_PRESENTING)) {
    s->phase = MB_IOS_TAB_DISMISSING;
  }
}

// Called when dismissal cannot proceed because a child modal is presented above the Safari view.
// Restores PRESENTED with close_pending=1 so the tab is not abandoned and child modals are not dismissed.
static inline void mb_ios_open_tab_dismiss_blocked(MBIosOpenTabState *s, uint64_t gen) {
  if (s->active_gen != gen || s->phase != MB_IOS_TAB_DISMISSING) return;
  s->phase = MB_IOS_TAB_PRESENTED;
  s->close_pending = 1;
}

// Called after a blocking child modal disappears so a deferred close or serialized reopen resumes automatically
// without clearing `reopen_gen`.
static inline MBIosOpenTabAction mb_ios_open_tab_retry_blocked(MBIosOpenTabState *s, uint64_t gen) {
  if (s->active_gen == gen && s->phase == MB_IOS_TAB_PRESENTED && (s->close_pending || s->reopen_gen != 0)) {
    s->close_pending = 0;
    s->phase = MB_IOS_TAB_DISMISSING;
    return MB_IOS_TAB_ACT_DISMISS;
  }
  return MB_IOS_TAB_ACT_NONE;
}

// Called when an interactive swipe-down dismissal is cancelled by the user.
// Returns ACT_DISMISS if a close or reopen was requested so the caller retries programmatic dismissal.
static inline MBIosOpenTabAction mb_ios_open_tab_dismiss_cancelled(MBIosOpenTabState *s, uint64_t gen) {
  if (s->active_gen != gen) return MB_IOS_TAB_ACT_NONE;
  if (s->phase == MB_IOS_TAB_DISMISSING || s->close_pending || s->reopen_gen != 0) {
    s->close_pending = 0;
    s->phase = MB_IOS_TAB_DISMISSING;
    return MB_IOS_TAB_ACT_DISMISS;
  }
  s->phase = MB_IOS_TAB_PRESENTED;
  return MB_IOS_TAB_ACT_NONE;
}

// Called when dismissal completes (programmatic completion or SFSafariViewControllerDelegate didFinish transition).
// If a serialized reopen was queued, reuses its `reopen_gen` directly as the new `active_gen` so any
// cross-thread close captured while it was queued still matches once it is presented.
static inline MBIosOpenTabAction mb_ios_open_tab_dismissed(MBIosOpenTabState *s, uint64_t gen,
                                                           uint64_t *out_next_gen) {
  if (s->active_gen == 0 || s->active_gen != gen) {
    if (out_next_gen) *out_next_gen = 0;
    return MB_IOS_TAB_ACT_NONE;
  }
  uint64_t next = s->reopen_gen;
  s->active_gen = 0;
  s->phase = MB_IOS_TAB_IDLE;
  s->close_pending = 0;
  s->reopen_gen = 0;
  if (next != 0) {
    s->active_gen = next;
    s->phase = MB_IOS_TAB_PRESENTING;
    if (out_next_gen) *out_next_gen = next;
    return MB_IOS_TAB_ACT_PRESENT;
  }
  if (out_next_gen) *out_next_gen = 0;
  return MB_IOS_TAB_ACT_NONE;
}

// Clears active tracking without resetting `next_gen` so stale completions never match future tabs.
static inline void mb_ios_open_tab_reset(MBIosOpenTabState *s) {
  s->active_gen = 0;
  s->phase = MB_IOS_TAB_IDLE;
  s->close_pending = 0;
  s->reopen_gen = 0;
}

#endif
