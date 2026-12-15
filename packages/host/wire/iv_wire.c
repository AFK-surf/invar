#include "iv_wire.h"

#include <float.h>
#include <string.h>

_Static_assert(sizeof(float) == 4 && FLT_RADIX == 2 && FLT_MANT_DIG == 24 && FLT_MAX_EXP == 128,
               "wire v1 needs binary32");

// Little-endian header, damage rects, update descriptors, instances, then pixel runs.
// Every offset must equal the next canonical position. There are no gaps or aliases.
enum { HEADER = 152, RECT = 16, UPDATE = 32, BOTH = IV_FULL_FRAME | IV_FULL_RESOURCES };

_Static_assert(HEADER + RECT * IV_MAX_DAMAGE + UPDATE * IV_MAX_UPDATES +
                   4ULL * IV_MAX_INSTANCES * IV_INSTANCE_FLOATS <= IV_MAX_BYTES,
               "fixed sections must fit before counting pixel bytes");

static uint32_t get32(const uint8_t *p) {
  return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static void put32(uint8_t *p, uint32_t v) {
  p[0] = (uint8_t)v;
  p[1] = (uint8_t)(v >> 8);
  p[2] = (uint8_t)(v >> 16);
  p[3] = (uint8_t)(v >> 24);
}

static uint64_t get64(const uint8_t *p) {
  return get32(p) | (uint64_t)get32(p + 4) << 32;
}

static void put64(uint8_t *p, uint64_t v) {
  put32(p, (uint32_t)v);
  put32(p + 4, (uint32_t)(v >> 32));
}

static float getf(const uint8_t *p) {
  uint32_t u = get32(p);
  float f;
  memcpy(&f, &u, 4);
  return f;
}

static void putf(uint8_t *p, float f) {
  uint32_t u;
  memcpy(&u, &f, 4);
  put32(p, u);
}

static iv_rect get_rect(const uint8_t *p) {
  return (iv_rect){get32(p), get32(p + 4), get32(p + 8), get32(p + 12)};
}

static void put_rect(uint8_t *p, iv_rect r) {
  put32(p, r.x);
  put32(p + 4, r.y);
  put32(p + 8, r.width);
  put32(p + 12, r.height);
}

static int fits(iv_rect r, uint32_t w, uint32_t h) {
  return r.width && r.width <= w && r.x <= w - r.width &&
         r.height && r.height <= h && r.y <= h - r.height;
}

static int bounded(float v) {
  uint32_t u;
  memcpy(&u, &v, 4);
  return (u & 0x7fffffffU) <= 0x4b800000U;  // finite, at most 2^24 in magnitude
}

static int valid_instances(const float *native, const uint8_t *wire, uint32_t count) {
  uint32_t lens_end = 0;
  unsigned depth = 0;
  for (uint32_t i = 0; i < count; ++i) {
    size_t start = (size_t)i * IV_INSTANCE_FLOATS;
    int child = i < lens_end;
    float kind = 0;
    for (unsigned j = 0; j < IV_INSTANCE_FLOATS; ++j) {
      float v = native ? native[start + j] : getf(wire + 4 * (start + j));
      // packages/ui/src/scene.pion uses +/-1e9 for the unbounded square clip.
      if (!bounded(v) && !(j >= 16 && j < 20 && (v == 1e9f || v == -1e9f))) return 0;
      if (j == 5) {
        if (v < 0 || v > 18 || v != (float)(int)v || v == 13) return 0;
        kind = v;
        // Metal and GLES consume lens children in a flat pass. Reject the records
        // they skip so no child can change the enclosing pass's blur stack.
        if (child && (kind == 5 || kind == 6 || kind == 8 || kind == 9 ||
                      kind == 12 || kind == 14 || kind == 15)) return 0;
        if (kind == 14 && ++depth > 4) return 0;  // MB_BLUR_LAYERS
        if (kind == 15) {
          if (!depth) return 0;
          --depth;
        }
      }
      if (j == 12 && kind == 8) {
        if (v < 0 || v > (float)(count - i - 1) || v != (float)(int)v) return 0;
        lens_end = i + 1 + (uint32_t)v;
      }
      if (j == 20 && child && v < 0) return 0;
    }
  }
  return depth == 0;
}

typedef struct {
  uint32_t updates, instances, pixels, floats;
} Layout;

static iv_result layout(const iv_frame *f, Layout *l) {
  if (f->abi_version != IV_WIRE_V1 || (f->capabilities & ~(uint32_t)IV_CAP_BACKDROP) ||
      (f->flags & ~(uint32_t)BOTH))
    return IV_UNSUPPORTED;
  if (f->instance_count > IV_MAX_INSTANCES || f->damage_count > IV_MAX_DAMAGE ||
      f->update_count > IV_MAX_UPDATES || f->width > IV_MAX_SIDE || f->height > IV_MAX_SIDE)
    return IV_LIMIT;
  if (!f->surface || f->slot >= IV_SLOTS || !f->epoch || !f->generation || !f->serial ||
      !f->width || !f->height || !bounded(f->origin_x) || !bounded(f->origin_y) ||
      !bounded(f->scale) || !(f->scale > 0 && f->scale <= 16) ||
      !bounded(f->logical_width) || !bounded(f->logical_height) ||
      !(f->logical_width > 0 && f->logical_height > 0)) return IV_INVALID;
  double dx = (double)f->logical_width * f->scale - f->width;
  double dy = (double)f->logical_height * f->scale - f->height;
  if (dx <= -1 || dx >= 1 || dy <= -1 || dy >= 1) return IV_INVALID;
  for (int i = 0; i < 4; ++i)
    if (!bounded(f->clear[i]) || f->clear[i] < 0 || f->clear[i] > 1) return IV_INVALID;
  if (f->backdrop && !(f->capabilities & IV_CAP_BACKDROP)) return IV_INVALID;
  if ((f->flags & IV_FULL_RESOURCES) && !(f->flags & IV_FULL_FRAME)) return IV_INVALID;
  if (f->flags & IV_FULL_FRAME) {
    if (f->damage_count || f->base_serial) return IV_INVALID;
  } else if (!f->base_serial || f->base_serial >= f->serial) {
    return IV_INVALID;
  }
  l->updates = HEADER + RECT * f->damage_count;
  l->instances = l->updates + UPDATE * f->update_count;
  l->floats = f->instance_count * IV_INSTANCE_FLOATS;
  l->pixels = l->instances + l->floats * 4;
  return IV_OK;
}

static iv_result patch_size(const iv_update *u, uint32_t *end) {
  if (!u->id) return IV_INVALID;
  iv_rect r = u->rect;
  if (u->format == IV_DROP)
    return (r.x || r.y || r.width || r.height || u->length) ? IV_INVALID : IV_OK;
  if (u->format != IV_R8 && u->format != IV_BGRA8_PREMUL) return IV_UNSUPPORTED;
  if (!fits(r, IV_MAX_SIDE, IV_MAX_SIDE)) return IV_INVALID;
  uint64_t size = (uint64_t)r.width * r.height * (u->format == IV_R8 ? 1 : 4);
  if (size > IV_MAX_BYTES - *end) return IV_LIMIT;
  if (size != u->length) return IV_INVALID;
  *end += u->length;
  return IV_OK;
}

iv_result iv_wire_encode(const iv_frame *f, const float *instances, size_t floats,
                         uint8_t *dst, size_t capacity, size_t *written) {
  if (!written) return IV_INVALID;
  *written = 0;
  if (!f || f->struct_size < sizeof(*f) || !dst) return IV_INVALID;
  Layout l;
  iv_result result = layout(f, &l);
  if (result != IV_OK) return result;
  if (l.floats > floats || (l.floats && !instances)) return IV_INVALID;
  uint32_t end = l.pixels;
  for (uint32_t i = 0; i < f->damage_count; ++i)
    if (!fits(f->damage[i], f->width, f->height)) return IV_INVALID;
  for (uint32_t i = 0; i < f->update_count; ++i) {
    const iv_update *u = &f->updates[i];
    result = patch_size(u, &end);
    if (result != IV_OK) return result;
    if (u->length && !u->pixels) return IV_INVALID;
  }
  if (end > capacity) return IV_NO_SPACE;
  if (!valid_instances(instances, NULL, f->instance_count)) return IV_INVALID;

  memcpy(dst, "IVFR", 4);
  put32(dst + 4, HEADER);
  put32(dst + 8, f->abi_version);
  put32(dst + 12, f->capabilities);
  put32(dst + 16, end);
  put32(dst + 20, f->flags);
  put64(dst + 24, f->epoch);
  put32(dst + 32, f->surface);
  put32(dst + 36, f->slot);
  put64(dst + 40, f->generation);
  put64(dst + 48, f->serial);
  put64(dst + 56, f->base_serial);
  put64(dst + 64, f->ticket);
  put32(dst + 72, f->atlas_generation);
  put32(dst + 76, f->width);
  put32(dst + 80, f->height);
  putf(dst + 84, f->scale);
  putf(dst + 88, f->origin_x);
  putf(dst + 92, f->origin_y);
  putf(dst + 96, f->logical_width);
  putf(dst + 100, f->logical_height);
  for (int i = 0; i < 4; ++i) putf(dst + 104 + i * 4, f->clear[i]);
  put32(dst + 120, f->backdrop);
  put32(dst + 124, f->instance_count);
  put32(dst + 128, f->damage_count);
  put32(dst + 132, f->update_count);
  put32(dst + 136, HEADER);
  put32(dst + 140, l.updates);
  put32(dst + 144, l.instances);
  put32(dst + 148, l.pixels);
  for (uint32_t i = 0; i < f->damage_count; ++i) put_rect(dst + HEADER + RECT * i, f->damage[i]);
  uint32_t pos = l.pixels;
  for (uint32_t i = 0; i < f->update_count; ++i) {
    const iv_update *u = &f->updates[i];
    uint8_t *p = dst + l.updates + UPDATE * i;
    put32(p, u->id);
    put32(p + 4, u->format);
    put_rect(p + 8, u->rect);
    put32(p + 24, pos);
    put32(p + 28, u->length);
    if (u->length) memcpy(dst + pos, u->pixels, u->length);
    pos += u->length;
  }
  for (uint32_t i = 0; i < l.floats; ++i) putf(dst + l.instances + 4 * i, instances[i]);
  *written = end;
  return IV_OK;
}

iv_result iv_wire_decode(const uint8_t *src, size_t length, const iv_base *base,
                         iv_frame *out, float *instances, size_t capacity) {
  if (!src || !base || !out || out->struct_size < sizeof(*out)) return IV_INVALID;
  if (length > IV_MAX_BYTES) return IV_LIMIT;
  if (length < HEADER || memcmp(src, "IVFR", 4) || get32(src + 4) != HEADER ||
      get32(src + 16) != length) return IV_INVALID;
  iv_frame f = {0};
  f.struct_size = sizeof(f);
  f.abi_version = get32(src + 8);
  f.capabilities = get32(src + 12);
  f.flags = get32(src + 20);
  f.epoch = get64(src + 24);
  f.surface = get32(src + 32);
  f.slot = get32(src + 36);
  f.generation = get64(src + 40);
  f.serial = get64(src + 48);
  f.base_serial = get64(src + 56);
  f.ticket = get64(src + 64);
  f.atlas_generation = get32(src + 72);
  f.width = get32(src + 76);
  f.height = get32(src + 80);
  f.scale = getf(src + 84);
  f.origin_x = getf(src + 88);
  f.origin_y = getf(src + 92);
  f.logical_width = getf(src + 96);
  f.logical_height = getf(src + 100);
  for (int i = 0; i < 4; ++i) f.clear[i] = getf(src + 104 + 4 * i);
  f.backdrop = get32(src + 120);
  f.instance_count = get32(src + 124);
  f.damage_count = get32(src + 128);
  f.update_count = get32(src + 132);
  Layout l;
  iv_result result = layout(&f, &l);
  if (result != IV_OK) return result;
  if (f.capabilities & ~base->capabilities) return IV_UNSUPPORTED;
  if (l.pixels > length || get32(src + 136) != HEADER || get32(src + 140) != l.updates ||
      get32(src + 144) != l.instances || get32(src + 148) != l.pixels) return IV_INVALID;
  if (f.epoch != base->epoch || f.surface != base->surface || f.generation != base->generation ||
      f.serial <= base->serial) return IV_STALE;
  if ((!base->serial || f.atlas_generation != base->atlas_generation) && f.flags != BOTH)
    return IV_NEED_FULL;
  if (!(f.flags & IV_FULL_FRAME) && f.base_serial != base->serial) return IV_NEED_FULL;
  for (uint32_t i = 0; i < f.damage_count; ++i) {
    f.damage[i] = get_rect(src + HEADER + RECT * i);
    if (!fits(f.damage[i], f.width, f.height)) return IV_INVALID;
  }
  uint32_t end = l.pixels;
  for (uint32_t i = 0; i < f.update_count; ++i) {
    const uint8_t *p = src + l.updates + UPDATE * i;
    iv_update *u = &f.updates[i];
    u->id = get32(p);
    u->format = get32(p + 4);
    u->rect = get_rect(p + 8);
    u->length = get32(p + 28);
    if (get32(p + 24) != end) return IV_INVALID;
    u->pixels = u->length ? src + end : NULL;
    result = patch_size(u, &end);
    if (result != IV_OK) return result;
    if (end > length) return IV_INVALID;
  }
  if (end != length) return IV_INVALID;
  if (l.floats > capacity || (l.floats && !instances)) return IV_NO_SPACE;
  const uint8_t *data = src + l.instances;
  if (!valid_instances(NULL, data, f.instance_count)) return IV_INVALID;
  for (uint32_t i = 0; i < l.floats; ++i) instances[i] = getf(data + 4 * i);
  *out = f;
  return IV_OK;
}
