// Pure C/C++ triple-buffered DXGI shared-texture ring state machine for
// headless Windows embed rendering (`ui::LayerWithExternalTexture` / DComp).
//
// Invariants:
// 1. A slot marked `in_use` (handed to the host compositor) is NEVER picked
//    for writing until the host releases it with the exact delivery token
//    `(slot, gen, frame_serial)`.
// 2. If all 3 slots are simultaneously in flight, `pick_slot` returns -1
//    (fail-open backpressure, never blocks the UI thread or tears a live frame).
// 3. `next_gen` and `next_serial` are strictly monotonic across same-size reuse,
//    resizes, TDR device rebuilds, and surface detach/reattach (`init_from`),
//    so late or duplicate host releases can never unlock a newer frame.
#pragma once

#include <stdint.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MB_WIN_SHARED_TEX_SLOTS 3

typedef struct {
  int in_use;
  int width;
  int height;
  uint64_t gen;
  uint64_t frame_serial;
} MbWinSharedTexSlot;

typedef struct {
  MbWinSharedTexSlot slots[MB_WIN_SHARED_TEX_SLOTS];
  int last_committed;
  uint64_t next_gen;
  uint64_t next_serial;
} MbWinSharedTexRing;

static inline void mb_win_shared_tex_init_from(MbWinSharedTexRing *r,
                                               uint64_t start_gen,
                                               uint64_t start_serial) {
  if (!r) return;
  memset(r, 0, sizeof(*r));
  r->last_committed = -1;
  r->next_gen = start_gen > 0 ? start_gen : 1;
  r->next_serial = start_serial;
}

static inline void mb_win_shared_tex_init(MbWinSharedTexRing *r) {
  mb_win_shared_tex_init_from(r, 1, 0);
}

// Resets all slot allocations (e.g. on TDR device teardown or surface close)
// while preserving the monotonic `next_gen` and `next_serial` counters so
// delayed host releases from prior generations can never unlock a fresh slot.
static inline void mb_win_shared_tex_reset_slots(MbWinSharedTexRing *r) {
  if (!r) return;
  uint64_t keep_gen = r->next_gen > 0 ? r->next_gen : 1;
  uint64_t keep_serial = r->next_serial;
  memset(r, 0, sizeof(*r));
  r->last_committed = -1;
  r->next_gen = keep_gen;
  r->next_serial = keep_serial;
}

// Selects an idle slot for rendering `(want_w, want_h)` excluding any bit in
// `exclude_mask`. Prefers an idle slot already allocated at `(want_w, want_h)`
// to avoid unnecessary reallocation. Returns slot index [0..MB_WIN_SHARED_TEX_SLOTS-1]
// or -1 if invalid size or all candidate slots are currently held/excluded.
static inline int mb_win_shared_tex_pick_slot_excluding(const MbWinSharedTexRing *r,
                                                        int want_w,
                                                        int want_h,
                                                        uint32_t exclude_mask,
                                                        int *out_need_alloc) {
  if (out_need_alloc) *out_need_alloc = 0;
  if (!r || want_w <= 0 || want_h <= 0) return -1;
  int start = (r->last_committed + 1) % MB_WIN_SHARED_TEX_SLOTS;
  if (start < 0) start = 0;

  int first_idle = -1;
  for (int i = 0; i < MB_WIN_SHARED_TEX_SLOTS; i++) {
    int idx = (start + i) % MB_WIN_SHARED_TEX_SLOTS;
    if ((exclude_mask & (1u << idx)) != 0) continue;
    const MbWinSharedTexSlot *s = &r->slots[idx];
    if (s->in_use) continue;
    if (s->gen != 0 && s->width == want_w && s->height == want_h) {
      if (out_need_alloc) *out_need_alloc = 0;
      return idx;
    }
    if (first_idle < 0) first_idle = idx;
  }
  if (first_idle >= 0) {
    if (out_need_alloc) *out_need_alloc = 1;
    return first_idle;
  }
  return -1;
}

static inline int mb_win_shared_tex_pick_slot(const MbWinSharedTexRing *r,
                                              int want_w,
                                              int want_h,
                                              int *out_need_alloc) {
  return mb_win_shared_tex_pick_slot_excluding(r, want_w, want_h, 0u, out_need_alloc);
}

static inline uint64_t mb_win_shared_tex_alloc_done(MbWinSharedTexRing *r,
                                                    int slot,
                                                    int w,
                                                    int h) {
  if (!r || slot < 0 || slot >= MB_WIN_SHARED_TEX_SLOTS || w <= 0 || h <= 0) {
    return 0;
  }
  if (r->next_gen == 0) r->next_gen = 1;
  uint64_t gen = r->next_gen++;
  r->slots[slot].in_use = 0;
  r->slots[slot].width = w;
  r->slots[slot].height = h;
  r->slots[slot].gen = gen;
  r->slots[slot].frame_serial = 0;
  return gen;
}

static inline void mb_win_shared_tex_alloc_failed(MbWinSharedTexRing *r, int slot) {
  if (!r || slot < 0 || slot >= MB_WIN_SHARED_TEX_SLOTS) return;
  r->slots[slot].in_use = 0;
  r->slots[slot].width = 0;
  r->slots[slot].height = 0;
  r->slots[slot].gen = 0;
  r->slots[slot].frame_serial = 0;
}

static inline uint64_t mb_win_shared_tex_commit(MbWinSharedTexRing *r, int slot) {
  if (!r || slot < 0 || slot >= MB_WIN_SHARED_TEX_SLOTS || r->slots[slot].gen == 0) {
    return 0;
  }
  uint64_t serial = ++r->next_serial;
  r->slots[slot].in_use = 1;
  r->slots[slot].frame_serial = serial;
  r->last_committed = slot;
  return serial;
}

static inline int mb_win_shared_tex_release(MbWinSharedTexRing *r,
                                            int slot,
                                            uint64_t expected_gen,
                                            uint64_t expected_serial) {
  if (!r || slot < 0 || slot >= MB_WIN_SHARED_TEX_SLOTS ||
      expected_gen == 0 || expected_serial == 0) {
    return 0;
  }
  MbWinSharedTexSlot *s = &r->slots[slot];
  if (!s->in_use || s->gen != expected_gen || s->frame_serial != expected_serial) return 0;
  s->in_use = 0;
  return 1;
}

static inline int mb_win_shared_tex_in_flight(const MbWinSharedTexRing *r) {
  if (!r) return 0;
  int n = 0;
  for (int i = 0; i < MB_WIN_SHARED_TEX_SLOTS; i++) {
    if (r->slots[i].in_use) n++;
  }
  return n;
}

#ifdef __cplusplus
}
#endif
