// surface_part's frames as @hostapi.present_sample says them (slots 53..58; android_host.c): the frames drawn as a part
// of the surface alone (hits) and drawn whole (misses) since the app's thread last took them, and the last frame's
// reason, sub, age and shown. Fed from gles_render.h's sp_diag counts, which only grow but are put back to 0 as a
// benchmark begins (gl_surface_part_diag_reset): what was seen of them is put back with them
// (mb_sp_present_reset_seen, under the caller's lock with the reset itself), so each frame is counted once.
// No lock of its own, no JNI: the caller holds its mutex round each call (packages/host/tests/android_sp_present_test.c).
#ifndef MB_ANDROID_SP_PRESENT_H
#define MB_ANDROID_SP_PRESENT_H

#include <stdint.h>
#include <string.h>

typedef struct {
  uint32_t seen_hits;
  uint32_t seen_misses;
  double acc[6];
  int has;
} MBSpPresent;

// sp_diag's counts now and its last frame's: what they gained since last seen added, the last frame's kept
static inline void mb_sp_present_note(MBSpPresent *p, uint32_t hits, uint32_t misses, int reason, uint32_t sub,
                                      int age, int shown) {
  uint32_t dh = hits - p->seen_hits;
  uint32_t dm = misses - p->seen_misses;
  p->seen_hits = hits;
  p->seen_misses = misses;
  if (!dh && !dm) return;
  p->acc[0] += (double)dh;
  p->acc[1] += (double)dm;
  p->acc[2] = (double)reason;
  p->acc[3] = (double)sub;
  p->acc[4] = (double)age;
  p->acc[5] = (double)shown;
  p->has = 1;
}

// sp_diag's counts put back to 0 (gl_surface_part_diag_reset, with this under the same lock): seen from 0 again
static inline void mb_sp_present_reset_seen(MBSpPresent *p) {
  p->seen_hits = 0;
  p->seen_misses = 0;
}

// what was added since the last taken into `out` (6), put back to none: 1, else 0 (nothing drawn since)
static inline int mb_sp_present_take(MBSpPresent *p, double out[6]) {
  if (!p->has) return 0;
  memcpy(out, p->acc, sizeof p->acc);
  memset(p->acc, 0, sizeof p->acc);
  p->has = 0;
  return 1;
}

#endif
