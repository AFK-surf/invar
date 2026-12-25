// surface_part's frames as @hostapi.present_sample says them (slots 53..92, 117 and 118;
// android_host.c): the frames drawn as a part of the surface alone (hits) and drawn whole (misses) since the app's
// thread last took them, the last frame's reason, sub, age and shown, and the misses of each reason. Fed from gles_render.h's sp_diag counts, which only grow but are put back to 0 as a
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
  // (sp_diag's miss_by_reason as last seen, [0] (MB_SP_HIT) unused; and the misses of reasons 1..10 since last taken,
  // reason r at r - 1)
  uint32_t seen_by_reason[11];
  double acc[6];
  double acc_by_reason[10];
  uint32_t seen_pre_bits[17], seen_cur_area[6];
  double acc_pre_bits[17], acc_cur_area[6];
  uint32_t ab_mask;
  int has;
  // (sp_diag's miss_layer_written and hits_with_layer)
  uint32_t seen_layers[2];
  double acc_layers[2];
} MBSpPresent;

// sp_diag's counts now and its kept frame's (`reason`..`shown`: the last miss once any was seen, gles_render.h's
// sp_diag_record), and the last hit's (`hit_*`): what they gained since last seen added. The kept frame is a miss
// wherever this span (since last taken) has one: a miss now writes its reason; hits alone after a miss in the span
// leave that miss; a span of hits alone says the last hit (reason 0), never a miss from a span already taken.
// `miss_by_reason` (11, sp_diag's: reasons 1..10, NULL where not said): what each reason gained since last seen added.
static inline void mb_sp_present_note(MBSpPresent *p, uint32_t hits, uint32_t misses, int reason, uint32_t sub,
                                      int age, int shown, uint32_t hit_sub, int hit_age, int hit_shown,
                                      const uint32_t *miss_by_reason) {
  uint32_t dh = hits - p->seen_hits;
  uint32_t dm = misses - p->seen_misses;
  p->seen_hits = hits;
  p->seen_misses = misses;
  int any_reason = 0;
  if (miss_by_reason) {
    for (int r = 1; r < 11; r++) {
      uint32_t dr = miss_by_reason[r] - p->seen_by_reason[r];
      p->seen_by_reason[r] = miss_by_reason[r];
      p->acc_by_reason[r - 1] += (double)dr;
      if (dr) any_reason = 1;
    }
  }
  if (!dh && !dm) {
    if (any_reason) p->has = 1;
    return;
  }
  p->acc[0] += (double)dh;
  p->acc[1] += (double)dm;
  if (dm) {
    p->acc[2] = (double)reason;
    p->acc[3] = (double)sub;
    p->acc[4] = (double)age;
    p->acc[5] = (double)shown;
  } else if (p->acc[1] == 0.0) {
    p->acc[2] = 0.0;
    p->acc[3] = (double)hit_sub;
    p->acc[4] = (double)hit_age;
    p->acc[5] = (double)hit_shown;
  }
  p->has = 1;
}

// Each precondition counts independently. The area split counts the same misses twice:
// once by scroll clip inclusion and once by fraction of the view.
static inline void mb_sp_present_note_ex(MBSpPresent *p, uint32_t hits, uint32_t misses, int reason, uint32_t sub,
                                         int age, int shown, uint32_t hit_sub, int hit_age, int hit_shown,
                                         const uint32_t *by, const uint32_t bits[17], const uint32_t area[6],
                                         uint32_t ab_mask) {
  mb_sp_present_note(p, hits, misses, reason, sub, age, shown, hit_sub, hit_age, hit_shown, by);
  for (int i = 0; i < 17; i++) {
    p->acc_pre_bits[i] += bits[i] - p->seen_pre_bits[i];
    p->seen_pre_bits[i] = bits[i];
  }
  for (int i = 0; i < 6; i++) {
    p->acc_cur_area[i] += area[i] - p->seen_cur_area[i];
    p->seen_cur_area[i] = area[i];
  }
  p->ab_mask = ab_mask;
}

// The frames drawn whole for a layer written, and the hits showing a layer: parts of the misses and hits noted above.
static inline void mb_sp_present_note_layers(MBSpPresent *p, uint32_t miss_written, uint32_t hits_with) {
  p->acc_layers[0] += (double)(miss_written - p->seen_layers[0]);
  p->acc_layers[1] += (double)(hits_with - p->seen_layers[1]);
  p->seen_layers[0] = miss_written;
  p->seen_layers[1] = hits_with;
}

// Their counts since last taken into `out` (slots 117 and 118), put back to none (with mb_sp_present_take_diag's).
static inline void mb_sp_present_take_layers(MBSpPresent *p, double out[2]) {
  memcpy(out, p->acc_layers, sizeof p->acc_layers);
  memset(p->acc_layers, 0, sizeof p->acc_layers);
}

// sp_diag's counts put back to 0 (gl_surface_part_diag_reset, with this under the same lock): seen from 0 again
static inline void mb_sp_present_reset_seen(MBSpPresent *p) {
  p->seen_hits = 0;
  p->seen_misses = 0;
  memset(p->seen_pre_bits, 0, sizeof p->seen_pre_bits);
  memset(p->seen_cur_area, 0, sizeof p->seen_cur_area);
  memset(p->seen_by_reason, 0, sizeof p->seen_by_reason);
  memset(p->seen_layers, 0, sizeof p->seen_layers);
}

// what was added since the last taken into `out` (6) and the misses by reason into `reasons_out` (10, reasons 1..10;
// NULL: let go of), put back to none: 1, else 0 (nothing drawn since, outputs left alone)
// diag holds slots 69..92 (NULL to discard them).
static inline int mb_sp_present_take_diag(MBSpPresent *p, double out[6], double reasons_out[10], double diag[24]) {
  if (!p->has) return 0;
  memcpy(out, p->acc, sizeof p->acc);
  if (reasons_out) memcpy(reasons_out, p->acc_by_reason, sizeof p->acc_by_reason);
  if (diag) {
    memcpy(diag, p->acc_pre_bits, sizeof p->acc_pre_bits);
    memcpy(diag + 17, p->acc_cur_area, sizeof p->acc_cur_area);
    diag[23] = p->ab_mask;
  }
  memset(p->acc_pre_bits, 0, sizeof p->acc_pre_bits);
  memset(p->acc_cur_area, 0, sizeof p->acc_cur_area);
  memset(p->acc, 0, sizeof p->acc);
  memset(p->acc_by_reason, 0, sizeof p->acc_by_reason);
  p->has = 0;
  return 1;
}

static inline int mb_sp_present_take_ex(MBSpPresent *p, double out[6], double reasons_out[10]) {
  return mb_sp_present_take_diag(p, out, reasons_out, NULL);
}

// (the same, the misses by reason let go of)
static inline int mb_sp_present_take(MBSpPresent *p, double out[6]) { return mb_sp_present_take_ex(p, out, NULL); }

// The INVAR_PROBE log's own span (android_host.c's surface_part line), apart from present_sample's: the same notes,
// said at the first hit since the counts were reset and then at most every 5 s, each line what its own span gained
// and its kept frame (never a span said before, never counts from before a reset).
typedef struct {
  MBSpPresent span;
  int64_t last_ns;
  int hit_said;
  uint32_t last_floor, last_red;
} MBSpLog;

#define MB_SP_LOG_EVERY_NS 5000000000LL

// whether the log's span is due at `now_ns` (anything in it, and its first hit since reset, nothing said yet, or 5 s
// since the last said): taken into `out` (6 surface fields and two instance counts), 1; else 0, the span kept
static inline int mb_sp_log_due(MBSpLog *l, int64_t now_ns, uint32_t floor_skipped, uint32_t red_start,
                                double out[8]) {
  if (!l->span.has) return 0;
  int first_hit = !l->hit_said && l->span.acc[0] > 0.0;
  if (!first_hit && l->last_ns && now_ns - l->last_ns < MB_SP_LOG_EVERY_NS) return 0;
  if (first_hit) l->hit_said = 1;
  l->last_ns = now_ns;
  out[6] = floor_skipped - l->last_floor;
  out[7] = red_start - l->last_red;
  l->last_floor = floor_skipped;
  l->last_red = red_start;
  return mb_sp_present_take(&l->span, out);
}

// sp_diag's counts put back to 0: the log's span let go of with them (nothing from before a reset ever said), seen
// from 0 again, the first hit said anew
static inline void mb_sp_log_reset(MBSpLog *l) { memset(l, 0, sizeof *l); }

// The first frames after the surface came back (android_host.c's resume_frame line): surfaceCreated, resize or trim
// arms it, the next 3 frames drawn each say one line, then it is silent until armed again. Causes armed before the
// 3 are said are said together; an arm while they are being said starts the 3 anew. GL thread only, no lock.
enum {
  MB_RESUME_SURFACE_CREATED = 1u << 0,
  MB_RESUME_RESIZE = 1u << 1,
  MB_RESUME_TRIM = 1u << 2,
};

typedef struct {
  int left;
  int seq;
  unsigned cause;
} MBResumeLog;

static inline void mb_resume_log_arm(MBResumeLog *r, unsigned cause_bit) {
  r->left = 3;
  r->seq = 0;
  r->cause |= cause_bit;
}

// whether this frame says its line (its number from 1 into `out_seq`, the causes into `out_cause`): 1, else 0
static inline int mb_resume_log_step(MBResumeLog *r, int *out_seq, unsigned *out_cause) {
  if (r->left <= 0) return 0;
  r->left--;
  r->seq++;
  if (out_seq) *out_seq = r->seq;
  if (out_cause) *out_cause = r->cause;
  if (r->left == 0) r->cause = 0;
  return 1;
}

// sp_diag's counts and kept frame as the frame's own note read them (never taken a second time)
typedef struct {
  uint32_t hits;
  uint32_t misses;
  int32_t last_reason;
  uint32_t last_sub;
  int32_t last_age;
  int32_t last_shown;
} MBResumeSpSnap;

#endif
