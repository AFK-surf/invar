#include "remote_common.h"
#include "../../host/remote/iv_layout.h"
#include "../../host/native/hit_rects.h"
#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

iv_result iv_remote_validate_sink(const iv_remote_sink *config, uint64_t start, uint64_t epoch, int epoch_ops_sent,
                                  iv_remote_sink_config *out) {
  if (!config || config->struct_size < offsetof(iv_remote_sink, capabilities) || !config->packet || !config->wake ||
      !start)
    return IV_INVALID;
  if (config->abi_version != IV_WIRE_V1 && config->abi_version != IV_WIRE_V2) return IV_UNSUPPORTED;
  uint32_t caps = config->struct_size >= offsetof(iv_remote_sink, capabilities) + sizeof(uint32_t)
                      ? config->capabilities : 0;
  uint32_t g3d_caps = config->struct_size >= offsetof(iv_remote_sink, gpu3d_caps) + sizeof(uint32_t)
                          ? config->gpu3d_caps : 0;
  uint64_t live_bytes = IV_GPU_LIVE_BYTES;
  if (config->struct_size >= offsetof(iv_remote_sink, live_bytes) + sizeof(uint64_t) && config->live_bytes != 0) {
    if (config->live_bytes < (uint64_t)IV_GPU_LIVE_BYTES || config->live_bytes > (uint64_t)IV_GPU_LIVE_BYTES_MAX)
      return IV_INVALID;
    live_bytes = config->live_bytes;
  }
  uint32_t allowed = config->abi_version == IV_WIRE_V2
                         ? (IV_CAP_BACKDROP | IV_CAP_SHADER | IV_CAP_LAYER | IV_CAP_MESH | IV_CAP_GPU3D | IV_CAP_IMPORT)
                         : IV_CAP_BACKDROP;
  if (caps & ~allowed) return IV_UNSUPPORTED;
  if ((caps & (IV_CAP_LAYER | IV_CAP_MESH | IV_CAP_IMPORT)) && !(caps & IV_CAP_SHADER)) return IV_UNSUPPORTED;
  if ((caps & IV_CAP_GPU3D) && (caps & (IV_CAP_SHADER | IV_CAP_LAYER)) != (IV_CAP_SHADER | IV_CAP_LAYER))
    return IV_UNSUPPORTED;
  if (start < epoch) return IV_STALE;
  if ((caps & IV_CAP_SHADER) && start == epoch && epoch_ops_sent) return IV_STALE;
  memset(&out->sink, 0, sizeof(out->sink));
  memcpy(&out->sink, config, config->struct_size < sizeof(out->sink) ? config->struct_size : sizeof(out->sink));
  out->caps = caps;
  out->gpu3d_caps = (caps & IV_CAP_GPU3D) ? g3d_caps : 0;
  out->live_bytes = live_bytes;
  return IV_OK;
}

iv_result iv_remote_compute_bounds(double w, double h, double scale, const iv_bounds *target, iv_bounds *bounds,
                                   double *layout_w, double *layout_h) {
  iv_bounds b = {.width = (float)w, .height = (float)h, .scale = (float)scale};
  if (!(b.width > 0 && b.height > 0 && b.scale > 0 && b.scale <= 16 &&
        (double)b.width * b.scale <= IV_MAX_SIDE && (double)b.height * b.scale <= IV_MAX_SIDE &&
        b.width <= 16777216.0 && b.height <= 16777216.0))
    return IV_INVALID;
  if (target) {
    if (target->scale && target->scale != b.scale) return IV_INVALID;
    b = *target;
    b.scale = (float)scale;
  }
  iv_extent e;
  iv_result rc = iv_layout_extent(&b, &e);
  if (rc != IV_OK) return rc;
  *bounds = b;
  *layout_w = target ? w : e.width;
  *layout_h = target ? h : e.height;
  return IV_OK;
}

static void unstarve(iv_remote_slot_state *s) { s->starved_since_ms = s->last_starved_diag_ms = 0; }

int iv_remote_slots_available(iv_remote_slot_state *s, double now, unsigned *slot, double *elapsed_ms) {
  for (unsigned i = 0; i < IV_SLOTS; i++)
    if (!s->leases[i].serial) {
      unstarve(s);
      *slot = i;
      return 0;
    }
  int events = 0;
  *slot = IV_SLOTS;
  if (!s->starved_since_ms || now < s->starved_since_ms) {
    s->starved_since_ms = now;
    events |= IV_REMOTE_STARVE_BEGAN;
  }
  double elapsed = now - s->starved_since_ms;
  if (elapsed >= 100 && (!s->last_starved_diag_ms || now - s->last_starved_diag_ms >= 1000)) {
    s->last_starved_diag_ms = now;
    *elapsed_ms = elapsed;
    events |= IV_REMOTE_STARVE_DIAG;
  }
  return events;
}

void iv_remote_slots_reset(iv_remote_slot_state *s) {
  memset(s->released, 0, sizeof(s->released));
  memset(s->leases, 0, sizeof(s->leases));
}

void iv_remote_slots_request(iv_remote_slot_state *s, uint64_t ticket) {
  s->wanted = ticket;
  s->due = 0;
  memset(s->released, 0, sizeof(s->released));
}

void iv_remote_slots_cancel(iv_remote_slot_state *s, uint64_t ticket) {
  if (s->wanted == ticket) s->wanted = 0;
  if (s->due == ticket) s->due = 0;
}

uint64_t iv_remote_slots_take(iv_remote_slot_state *s) {
  uint64_t ticket = s->due;
  s->due = 0;
  return ticket;
}

void iv_remote_slots_assign(iv_remote_slot_state *s, const iv_gpu_lease *lease, uint64_t ticket) {
  s->leases[lease->slot] = *lease;
  s->ticket[lease->slot] = ticket;
  s->discarded[lease->slot] = 0;
}

uint64_t iv_remote_slots_presented(iv_remote_slot_state *s, const iv_gpu_lease *l) {
  if (!l || !s->wanted || !l->serial || l->slot >= IV_SLOTS) return 0;
  // The wire host forgets a ticket on retire. Retain only released leases
  // carrying the current request, and consume it exactly once on display.
  const iv_gpu_lease *held = &s->leases[l->slot];
  if (held->epoch != l->epoch || held->generation != l->generation) return 0;
  if (held->serial == l->serial) {
    if (s->discarded[l->slot] || s->ticket[l->slot] != s->wanted) return 0;
  } else {
    int found = 0;
    for (unsigned i = 0; i < IV_REMOTE_SCANOUT_FRAMES; i++)
      if (s->released[i].serial == l->serial && s->released[i].slot == l->slot) found = 1;
    if (!found) return 0;
  }
  uint64_t ticket = s->wanted;
  s->due = ticket;
  s->wanted = 0;
  return ticket;
}

int iv_remote_slots_retire(iv_remote_slot_state *s, const iv_gpu_lease *l, int *outcome, int *was_full) {
  if (!l || l->slot >= IV_SLOTS || *outcome < IV_RELEASED || *outcome > IV_CANCELED) return 0;
  iv_gpu_lease *slot = &s->leases[l->slot];
  if (!slot->serial || slot->epoch != l->epoch || slot->generation != l->generation || slot->serial != l->serial)
    return 0;
  if (*outcome == IV_CANCELED && !s->discarded[l->slot]) {
    for (unsigned i = 0; i < IV_REMOTE_SCANOUT_FRAMES; i++)
      if (s->released[i].serial > l->serial) s->released[i].serial = 0;
    // No later delta built on a discarded packet may earn a receipt.
    for (unsigned i = 0; i < IV_SLOTS; i++)
      if (s->leases[i].serial > l->serial) s->discarded[i] = 1;
  } else if (s->discarded[l->slot]) *outcome = IV_HIDDEN;
  if (*outcome == IV_RELEASED && s->wanted && s->ticket[l->slot] == s->wanted)
    s->released[s->release_index++ % IV_REMOTE_SCANOUT_FRAMES] = *l;
  *was_full = 1;
  for (unsigned i = 0; i < IV_SLOTS; i++)
    if (!s->leases[i].serial) {
      *was_full = 0;
      break;
    }
  unstarve(s);
  slot->serial = 0;
  return 1;
}

void iv_remote_dirty_rect(iv_frame *frame, int *full, double x, double y, double w, double h) {
  if (*full) return;
  if (w < 0 || h < 0 || !isfinite(x) || !isfinite(y) || !isfinite(w) || !isfinite(h) ||
      frame->damage_count == IV_MAX_DAMAGE) {
    *full = 1;
    frame->damage_count = 0;
    return;
  }
  x -= frame->origin_x;
  y -= frame->origin_y;
  double x0 = fmax(0, floor(x * frame->scale)), y0 = fmax(0, floor(y * frame->scale));
  double x1 = fmin(frame->width, ceil((x + w) * frame->scale));
  double y1 = fmin(frame->height, ceil((y + h) * frame->scale));
  if (x1 > x0 && y1 > y0)
    frame->damage[frame->damage_count++] =
        (iv_rect){(uint32_t)x0, (uint32_t)y0, (uint32_t)(x1 - x0), (uint32_t)(y1 - y0)};
}

iv_result iv_remote_validate_input_v1(const iv_remote_input_v1 *in, iv_remote_input_v1 *out) {
  if (!in) {
    memset(out, 0, sizeof(*out));
    return IV_OK;
  }
  // (the version read only where the caller's struct holds it)
  if (in->struct_size < offsetof(iv_remote_input_v1, abi_version) + sizeof(in->abi_version)) return IV_INVALID;
  if (in->abi_version != IV_REMOTE_INPUT_ABI_V1) return IV_UNSUPPORTED;
  if (in->struct_size < sizeof(*in)) return IV_INVALID;
  *out = *in;
  return IV_OK;
}

int iv_remote_hit_rects_contains(const double *rects, int count, double x, double y) {
  if (count <= 0 || !rects) return 1;
  if (!isfinite(x) || !isfinite(y)) return 0;
  for (int i = 0; i < count; i++) {
    const double *r = rects + (size_t)i * 4;
    if (mb_hit_rects_is_valid_rect(r[0], r[1], r[2], r[3]) && x >= r[0] && x < r[0] + r[2] && y >= r[1] &&
        y < r[1] + r[3])
      return 1;
  }
  return 0;
}

static size_t put_utf8(uint32_t c, char *out, size_t capacity, size_t at) {
  unsigned char b[4];
  size_t n;
  if (c < 0x80) {
    b[0] = (unsigned char)c;
    n = 1;
  } else if (c < 0x800) {
    b[0] = (unsigned char)(0xC0 | (c >> 6));
    b[1] = (unsigned char)(0x80 | (c & 0x3F));
    n = 2;
  } else if (c < 0x10000) {
    b[0] = (unsigned char)(0xE0 | (c >> 12));
    b[1] = (unsigned char)(0x80 | ((c >> 6) & 0x3F));
    b[2] = (unsigned char)(0x80 | (c & 0x3F));
    n = 3;
  } else {
    b[0] = (unsigned char)(0xF0 | (c >> 18));
    b[1] = (unsigned char)(0x80 | ((c >> 12) & 0x3F));
    b[2] = (unsigned char)(0x80 | ((c >> 6) & 0x3F));
    b[3] = (unsigned char)(0x80 | (c & 0x3F));
    n = 4;
  }
  if (out && at <= capacity && n <= capacity - at) memcpy(out + at, b, n);  // (never at + n: it could wrap)
  return n;
}

size_t iv_remote_utf16_to_utf8(const uint16_t *utf16, size_t length, char *out, size_t capacity) {
  size_t at = 0;
  for (size_t i = 0; utf16 && i < length; i++) {
    uint32_t c = utf16[i];
    if (c >= 0xD800 && c <= 0xDBFF && i + 1 < length && utf16[i + 1] >= 0xDC00 && utf16[i + 1] <= 0xDFFF) {
      c = 0x10000 + ((c - 0xD800) << 10) + (utf16[i + 1] - 0xDC00u);
      i++;
    } else if (c >= 0xD800 && c <= 0xDFFF) {
      c = 0xFFFD;
    }
    size_t n = put_utf8(c, out, capacity, at);
    at = n > SIZE_MAX - at ? SIZE_MAX : at + n;  // (a length past SIZE_MAX stays there: nothing more is written)
  }
  return at;
}

int iv_remote_op_timers_arm(iv_remote_op_timers *t, int which, double at_ms, uint64_t gen) {
  if (!t) return 0;
  if (which == IV_REMOTE_TIMER_RESET) {
    t->reset.armed = 1;
    t->reset.at_ms = at_ms;
    t->reset.gen = gen;
    return 0;
  }
  if (which == IV_REMOTE_TIMER_OWED) {
    int replaced = t->owed.armed ? 1 : 0;
    t->owed.armed = 1;
    t->owed.at_ms = at_ms;
    t->owed.gen = gen;
    return replaced;
  }
  return 0;
}

int iv_remote_op_timers_earliest(const iv_remote_op_timers *t, int can_wake, int has_other, double other_at_ms,
                                 double *out_at_ms) {
  int found = 0;
  double best = 0.0;
  if (has_other) {
    found = 1;
    best = other_at_ms;
  }
  if (t && can_wake) {
    if (t->reset.armed && (!found || t->reset.at_ms < best)) {
      found = 1;
      best = t->reset.at_ms;
    }
    if (t->owed.armed && (!found || t->owed.at_ms < best)) {
      found = 1;
      best = t->owed.at_ms;
    }
  }
  if (found && out_at_ms) *out_at_ms = best;
  return found;
}

int iv_remote_op_timers_pop_due(iv_remote_op_timers *t, double now_ms, int done_mask, uint64_t *out_gen) {
  if (!t) return IV_REMOTE_TIMER_NONE;
  int r_due = t->reset.armed && !(done_mask & (1 << IV_REMOTE_TIMER_RESET)) && t->reset.at_ms <= now_ms;
  int o_due = t->owed.armed && !(done_mask & (1 << IV_REMOTE_TIMER_OWED)) && t->owed.at_ms <= now_ms;
  if (!r_due && !o_due) return IV_REMOTE_TIMER_NONE;
  int pick = IV_REMOTE_TIMER_NONE;
  if (r_due && o_due) {
    pick = (t->owed.at_ms < t->reset.at_ms) ? IV_REMOTE_TIMER_OWED : IV_REMOTE_TIMER_RESET;
  } else {
    pick = r_due ? IV_REMOTE_TIMER_RESET : IV_REMOTE_TIMER_OWED;
  }
  if (pick == IV_REMOTE_TIMER_RESET) {
    if (out_gen) *out_gen = t->reset.gen;
    t->reset.armed = 0;
    t->reset.at_ms = 0.0;
    t->reset.gen = 0;
  } else {
    if (out_gen) *out_gen = t->owed.gen;
    t->owed.armed = 0;
    t->owed.at_ms = 0.0;
    t->owed.gen = 0;
  }
  return pick;
}

int iv_remote_can_skip_unchanged(const iv_remote_skip_check *c) {
  if (!c) return 0;
  return !c->nested && c->has_submitted && c->dirty_told && !c->full && c->damage_count == 0 &&
         c->frame_flags == 0 && !c->force_present && c->wanted_ticket == 0 && c->frame_ticket == 0 &&
         !c->atlas_retry && !c->atlas_lost && !c->atlas_refused && !c->text_gen_changed &&
         c->extra_unbinds == 0 && !c->host_dirty && !c->ops_active && !c->scene_images_unbound &&
         c->clear_same && c->backdrop_same && c->instance_count_same;
}

uint32_t iv_remote_next_image_id(uint32_t prev) {
  return prev % (IV_LAYER_TEX_BASE - 1U) + 1U;
}
