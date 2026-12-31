#include "iv_layout.h"
#include "../native/embed_receipt.h"
#include "../native/groups.h"
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <wchar.h>
#endif

_Static_assert(MB_GROUP_INST == IV_INSTANCE_FLOATS, "instance layout");

enum { MONO_TILE = 256, COLOR_TILE = 128, FULL = IV_FULL_FRAME | IV_FULL_RESOURCES };
typedef struct {
  iv_update data;
  uint32_t top, end;
  int drop, sent;
} Image;

struct iv_host {
  iv_host *next;
  uint64_t epoch, generation, serial;
  uint32_t surface, atlas, abi_version, capabilities;
  MbReceipt receipt;
  struct { uint64_t serial, ticket; } slots[IV_SLOTS];
  int replay;
  uint8_t dirty[IV_MAX_UPDATES];
  Image images[IV_MAX_UPDATES];
  unsigned image_count;
  size_t bytes;
};

static iv_host *hosts, *drawing;
static iv_frame begun;
static uint64_t process_epoch, tickets;
static int32_t lost;
static int32_t rearm_bumps;
static iv_update tiles[IV_MAX_UPDATES];
static unsigned tile_count;
static size_t tile_bytes;
static int refused;
static size_t refused_bytes;
static uint64_t atlas_reset_count;

void mb_text_set_scale(double scale);
int32_t mb_host_atlas_generation(void);
int32_t mb_host_atlas_size(int32_t color);

int32_t mb_render_atlas_lost_bumps(void) { return lost; }
int32_t mb_render_atlas_rearm_bumps(void) { return rearm_bumps; }
int iv_host_atlas_refused(void) { return refused; }
uint64_t iv_host_atlas_reset_count_for_test(void) { return atlas_reset_count; }

static void replay_resources(iv_host *h) {
  h->replay = 1;
  for (unsigned i = 0; i < IV_MAX_UPDATES; ++i) {
    Image *p = &h->images[i];
    if (!p->data.pixels) *p = (Image){0};
    else p->sent = p->drop = 0;
  }
}

// Wire full replay has no damage. Instances are known only at encode time.
static int fits_replay(const iv_host *h, size_t extra) {
  enum { V1_UPDATE = 32 };
  unsigned header = h->abi_version == IV_WIRE_V2 ? IV_WIRE_V2_HEADER_BYTES : IV_WIRE_V1_HEADER_BYTES;
  unsigned count = tile_count + h->image_count + (extra != 0);
  return count <= IV_MAX_UPDATES &&
         header + count * V1_UPDATE + tile_bytes + h->bytes + extra <= IV_MAX_BYTES;
}

void mb_render_atlas_reset(void) {
  atlas_reset_count++;
  for (unsigned j = 0; j < tile_count; ++j) free((void *)tiles[j].pixels);
  tile_count = 0;
  tile_bytes = 0;
  for (iv_host *h = hosts; h; h = h->next) replay_resources(h);
}

int32_t mb_host_atlas_pages_now(int32_t color) {
  int32_t side = mb_host_atlas_size(color);
  return side > 0 ? IV_MAX_SIDE / side : 0;
}

static unsigned bytes_per_pixel(uint32_t format) { return format == IV_R8 ? 1u : 4u; }

// Text placement is process-wide. A surface consumes its own dirty tiles only
// after a successful encode. Each tile is tightly packed, even across pages.
static uint8_t *tile_at(uint32_t id, uint32_t format, unsigned x, unsigned y, unsigned edge, unsigned bottom) {
  unsigned bpp = bytes_per_pixel(format);
  unsigned j = 0;
  for (; j < tile_count; ++j)
    if (tiles[j].id == id && tiles[j].format == format && tiles[j].rect.x == x && tiles[j].rect.y == y) break;
  if (j == tile_count) {
    unsigned bytes = edge * edge * bpp;
    if (j == IV_MAX_UPDATES) return NULL;
    // Every bound surface must be able to replay this process-wide tile.
    for (iv_host *h = hosts; h; h = h->next)
      if (h->epoch == process_epoch && !fits_replay(h, bytes)) {
        refused_bytes = bytes;
        return NULL;
      }
    uint8_t *pixels = calloc(1, bytes);
    if (!pixels) return NULL;
    tiles[j] = (iv_update){id, format, {x, y, edge, 0}, 0, pixels};
    ++tile_count;
    tile_bytes += bytes;
  }
  // Reserve the whole tile, but omit untouched trailing rows on the wire.
  // Retain the high-water mark for surfaces that missed earlier uploads.
  unsigned rows = bottom - y < edge ? bottom - y : edge;
  if (rows > tiles[j].rect.height) {
    tiles[j].rect.height = rows;
    tiles[j].length = rows * edge * bpp;
  }
  for (iv_host *h = hosts; h; h = h->next) h->dirty[j] = 1;
  return (uint8_t *)tiles[j].pixels;
}

// One atlas upload cut into `edge`-sided tiles of `format`: IV_R8 copies a byte a
// pixel; IV_BGRA8_PREMUL takes RGBA and stores it BGRA, all four channels as given
// (a Windows atlas's ClearType coverage and colour glyphs alike).
static int atlas_upload_fmt(uint32_t id, uint32_t format, int side, int edge, int x, int y, int w, int h,
                            const void *pixels) {
  if (side < edge) edge = side;
  if (edge <= 0 || side % edge || !drawing || !pixels || x < 0 || y < 0 || w <= 0 || h <= 0 || x > side - w ||
      y > IV_MAX_SIDE - h || y % side > side - h) {
    refused = 1;
    return 0;
  }
  for (int ty = y / edge * edge; ty < y + h; ty += edge) {
    for (int tx = x / edge * edge; tx < x + w; tx += edge) {
      uint8_t *tile = tile_at(id, format, (unsigned)tx, (unsigned)ty, (unsigned)edge, (unsigned)(y + h));
      if (!tile) {
        // Invalidate partial uploads even if the caller aborts before encode.
        if (!refused) lost = lost == INT32_MAX ? 1 : lost + 1;
        refused = 1;
        return 0;
      }
      int start = x > tx ? x : tx, end = x + w < tx + edge ? x + w : tx + edge;
      for (int row = y > ty ? y : ty; row < y + h && row < ty + edge; ++row) {
        size_t src = (size_t)(row - y) * (size_t)w + (size_t)(start - x);
        size_t dst = (size_t)(row - ty) * (size_t)edge + (size_t)(start - tx);
        const uint8_t *p = pixels;
        if (format == IV_R8) memcpy(tile + dst, p + src, (size_t)(end - start));
        else for (int i = 0; i < end - start; ++i) {
          const uint8_t *rgba = p + 4 * (src + (size_t)i);
          uint8_t *bgra = tile + 4 * (dst + (size_t)i);
          bgra[0] = rgba[2]; bgra[1] = rgba[1]; bgra[2] = rgba[0]; bgra[3] = rgba[3];
        }
      }
    }
  }
  return 1;
}

#ifndef _WIN32
// Core Text: an R8 mask atlas and an RGBA colour atlas apart (apple_text.m).
int mb_atlas_upload(int color, int x, int y, int w, int h, const void *pixels) {
  return atlas_upload_fmt(color ? IV_ATLAS_COLOR : IV_ATLAS_MASK, color ? IV_BGRA8_PREMUL : IV_R8,
                          mb_host_atlas_size(color), color ? COLOR_TILE : MONO_TILE, x, y, w, h, pixels);
}
#else
// DirectWrite (win_text.cpp, win.h): one RGBA atlas holds every glyph, ClearType's
// three coverages and colour glyphs alike, sent whole as IV_ATLAS_MASK in
// IV_BGRA8_PREMUL tiles (never folded to R8). What win_render.cpp gives a window
// is given here to a producer with no device.
int mb_atlas_size = 4096;

static int win_text_tuning;

int mb_atlas_fits(int x, int y, int w, int h) {
  int side = mb_host_atlas_size(0);
  // (each bound taken apart before any sum, so a place or size near INT_MAX is refused, never wrapped round)
  if (side <= 0 || w <= 0 || h <= 0 || w > side || h > side || x < 0 || y < 0) return 0;
  int page = y / side, ly = y - page * side;
  return page < mb_host_atlas_pages_now(0) && x <= side - w && ly <= side - h;
}

int mb_atlas_upload(int x, int y, int w, int h, const void *rgba) {
  return atlas_upload_fmt(IV_ATLAS_MASK, IV_BGRA8_PREMUL, mb_host_atlas_size(0), COLOR_TILE, x, y, w, h, rgba);
}

// Text tuning changes how glyphs are drawn (win_text.cpp); the consumer's
// renderer applies its gamma, so the producer only keeps the setting.
void mb_render_set_win_text_tuning(int on) { win_text_tuning = on != 0; }
int iv_host_win_text_tuning_for_test(void) { return win_text_tuning; }

// No presented frame to read back here.
int mb_render_snapshot(const wchar_t *path) {
  (void)path;
  return 0;
}
#endif

static int live(iv_host *h) { return h && h->epoch == process_epoch; }

iv_result iv_host_bind(iv_host *h, uint64_t epoch, uint64_t generation) {
  if (!h || !epoch || !generation) return IV_INVALID;
  if (epoch < process_epoch || (epoch == h->epoch && generation <= h->generation)) return IV_STALE;
  if (drawing) return IV_NO_SPACE;
  if (epoch != process_epoch || (h->epoch != epoch && !fits_replay(h, 0))) {
    process_epoch = epoch;
    lost = lost == INT32_MAX ? 1 : lost + 1;
    rearm_bumps = rearm_bumps == INT32_MAX ? 1 : rearm_bumps + 1;
  }
  if (h->epoch != epoch) h->receipt.due = 0;
  h->receipt.armed = 0;
  h->epoch = epoch;
  h->generation = generation;
  h->serial = 0;
  replay_resources(h);
  memset(h->slots, 0, sizeof(h->slots));
  return IV_OK;
}

iv_result iv_host_create(uint64_t epoch, uint32_t surface, uint64_t generation, iv_host **out) {
  if (!surface || !out) return IV_INVALID;
  for (iv_host *p = hosts; p; p = p->next) if (p->surface == surface) return IV_INVALID;
  iv_host *h = calloc(1, sizeof(*h));
  if (!h) return IV_NO_SPACE;
  iv_result rc = iv_host_bind(h, epoch, generation);
  if (rc != IV_OK) {
    free(h);
    return rc;
  }
  h->surface = surface;
  h->abi_version = IV_WIRE_V1;
  h->capabilities = 0;
  h->next = hosts;
  *out = hosts = h;
  return IV_OK;
}

iv_result iv_host_set_abi(iv_host *h, uint32_t abi_version, uint32_t capabilities) {
  if (!live(h)) return IV_STALE;
  if (drawing) return IV_NO_SPACE;
  if (abi_version != IV_WIRE_V1 && abi_version != IV_WIRE_V2) return IV_UNSUPPORTED;
  uint32_t allowed = abi_version == IV_WIRE_V2
                         ? (IV_CAP_BACKDROP | IV_CAP_SHADER | IV_CAP_LAYER | IV_CAP_MESH | IV_CAP_GPU3D | IV_CAP_IMPORT)
                         : IV_CAP_BACKDROP;
  if (capabilities & ~allowed) return IV_UNSUPPORTED;
  if ((capabilities & (IV_CAP_LAYER | IV_CAP_MESH | IV_CAP_IMPORT)) && !(capabilities & IV_CAP_SHADER))
    return IV_UNSUPPORTED;
  if ((capabilities & IV_CAP_GPU3D) &&
      (capabilities & (IV_CAP_SHADER | IV_CAP_LAYER)) != (IV_CAP_SHADER | IV_CAP_LAYER))
    return IV_UNSUPPORTED;
  h->abi_version = abi_version;
  h->capabilities = capabilities;
  return IV_OK;
}

void iv_host_abort(iv_host *h) {
  if (drawing == h) drawing = NULL;
}

void iv_host_destroy(iv_host *h) {
  if (!h) return;
  iv_host_abort(h);
  iv_host **link = &hosts;
  while (*link != h) link = &(*link)->next;
  *link = h->next;
  for (unsigned j = 0; j < IV_MAX_UPDATES; ++j) free((void *)h->images[j].data.pixels);
  free(h);
  if (!hosts) {
    mb_render_atlas_reset();
    lost = lost == INT32_MAX ? 1 : lost + 1;
    rearm_bumps = rearm_bumps == INT32_MAX ? 1 : rearm_bumps + 1;
  }
}

iv_result iv_host_image(iv_host *h, const iv_update *u) {
  if (!live(h)) return IV_STALE;
  if (!u || !u->id || u->id > 0xffffff) return IV_INVALID;
  Image *image = NULL;
  for (unsigned i = 0; i < IV_MAX_UPDATES; ++i) {
    Image *p = &h->images[i];
    if (!image && !p->data.id) image = p;
    if (p->data.id == u->id) { image = p; break; }
  }
  if (!image) return IV_LIMIT;
  iv_update *a = &image->data;
  iv_rect r = u->rect;
  if (u->format == IV_DROP) {
    if (u->length || r.x || r.y || r.width || r.height) return IV_INVALID;
    if (a->id) {
      if (a->pixels) --h->image_count;
      h->bytes -= a->length;
      free((void *)a->pixels);
      if (!image->sent || h->replay) *image = (Image){0};
      else *image = (Image){.data.id = u->id, .drop = 1, .sent = 1};
    }
    return IV_OK;
  }
  if (u->format != IV_BGRA8_PREMUL || !u->pixels || !r.width || !r.height ||
      r.width > IV_MAX_SIDE || r.height > IV_MAX_SIDE || u->length != 4 * r.width * r.height)
    return IV_INVALID;
  if (!a->pixels) {
    if (r.x || r.y) return IV_INVALID;
    if (!fits_replay(h, u->length)) return IV_LIMIT;
    uint8_t *p = malloc(u->length);
    if (!p) return IV_NO_SPACE;
    *a = *u;
    a->pixels = p;
    ++h->image_count;
    h->bytes += u->length;
  }
  if (r.width > a->rect.width || r.height > a->rect.height ||
      r.x > a->rect.width - r.width || r.y > a->rect.height - r.height) return IV_INVALID;
  for (unsigned j = 0; j < r.height; ++j)
    memcpy((uint8_t *)a->pixels + 4 * ((r.y + j) * a->rect.width + r.x),
           u->pixels + 4 * j * r.width, 4 * r.width);
  if (!image->end || r.y < image->top) image->top = r.y;
  if (r.y + r.height > image->end) image->end = r.y + r.height;
  return IV_OK;
}

iv_result iv_host_begin(iv_host *h, uint32_t slot, const iv_bounds *b, iv_frame *f) {
  if (!live(h)) return IV_STALE;
  if (!b || !f || slot >= IV_SLOTS) return IV_INVALID;
  iv_extent e;
  iv_result rc = iv_layout_extent(b, &e);
  if (rc != IV_OK) return rc;
  if (drawing || h->slots[slot].serial) return IV_NO_SPACE;
  if (h->serial == UINT64_MAX) return IV_LIMIT;
  drawing = h;
  refused = 0;
  refused_bytes = 0;
  mb_receipt_arm(&h->receipt);
  mb_text_set_scale(b->scale);
  uint32_t atlas = mb_host_atlas_generation();
  int full = h->replay || atlas != h->atlas;
  // Populate `begun` field-by-field rather than via a large compound literal: MSVC 19.43 /O2 /std:c11
  // can dead-store-eliminate `begun` when immediately followed by `*f = begun;`.
  memset(&begun, 0, sizeof(begun));
  begun.struct_size = sizeof(*f);
  begun.abi_version = h->abi_version;
  begun.capabilities = h->capabilities;
  begun.surface = h->surface;
  begun.epoch = h->epoch;
  begun.generation = h->generation;
  begun.serial = h->serial + 1;
  begun.slot = slot;
  begun.atlas_generation = atlas;
  begun.flags = full ? FULL : 0;
  begun.base_serial = full ? 0 : h->serial;
  begun.ticket = mb_receipt_frame_ticket(&h->receipt);
  begun.width = e.pixels_w;
  begun.height = e.pixels_h;
  begun.scale = b->scale;
  begun.origin_x = e.x;
  begun.origin_y = e.y;
  begun.logical_width = e.width;
  begun.logical_height = e.height;
  *f = begun;
  return IV_OK;
}
static iv_result collect(iv_host *h, iv_frame *f) {
  int full = f->flags & IV_FULL_RESOURCES;
  for (unsigned i = 0; i < tile_count; ++i) {
    if (!full && !h->dirty[i]) continue;
    if (f->update_count == IV_MAX_UPDATES) return IV_LIMIT;
    f->updates[f->update_count++] = tiles[i];
  }
  for (unsigned i = 0; i < IV_MAX_UPDATES; ++i) {
    Image *p = &h->images[i];
    if (!full && p->drop) {
      if (f->update_count == IV_MAX_UPDATES) return IV_LIMIT;
      f->updates[f->update_count++] = (iv_update){.id = p->data.id, .format = IV_DROP};
    }
    if (!p->data.pixels || (!full && !p->end)) continue;
    if (f->update_count == IV_MAX_UPDATES) return IV_LIMIT;
    iv_update u = p->data;
    if (!full) {
      u.rect.y = p->top;
      u.rect.height = p->end - p->top;
      u.length = 4 * u.rect.width * u.rect.height;
      u.pixels += 4 * u.rect.width * p->top;
    }
    f->updates[f->update_count++] = u;
  }
  return IV_OK;
}

static int clip_moves(const float *box) {
  if (!box[0] && !box[1] && !box[2] && !box[3]) return 0;
  int mask = 0;
  for (int j = 0; j < 4; j++)
    if (fabsf(box[j]) < 1e8f) mask |= 1 << j;
  return mask;
}

// After expansion the header cut and each retained clip share layout coordinates.
static void localize(float *v, float x, float y) {
  float kind = v[5];
  if (kind == 12) return;  // segment payload, not a drawable rect
  int moves = clip_moves(v + 16) | (clip_moves(v + 40) << 4) | (clip_moves(v + 60) << 14);
  if (kind != 17) {
    if (v[32]) moves |= 256;
    for (int j = 0; j < 4; j++)
      if (v[53 + 2 * j]) moves |= 512 << j;
  }
  mb_group_inst_moved(v, moves, -x, -y, 0, 0, 0, 0, 0, 0);
  // Only adaptive ink stores an absolute sample point here. A bubble tail
  // shares the negative ink range but requires both coordinates to stay zero.
  int tail = v[23] < -0.5f && v[23] > -2.5f && !v[21] && !v[22];
  if (kind == 7 || (kind == 2 && v[23] < 0) || (kind == 0 && v[23] < 0 && !tail) ||
      ((kind == 10 || kind == 11 || kind == 18) && v[23] > 0)) {
    v[21] -= x;
    v[22] -= y;
  }
}

static iv_result encode(iv_host *h, const iv_frame *in, const float *data, size_t floats,
                        uint8_t *dst, size_t capacity, size_t *written, iv_gpu_lease *out, int layout) {
  if (!written) return IV_INVALID;
  *written = 0;
  if (!live(h) || drawing != h) return IV_STALE;
  if (!in || !out || in->struct_size != sizeof(*in) || in->abi_version != h->abi_version ||
      in->update_count || (in->instance_count && !data)) return IV_INVALID;
  if (in->surface != h->surface || in->epoch != h->epoch || in->generation != h->generation ||
      in->serial != begun.serial || in->slot != begun.slot) return IV_STALE;
  if (refused) {
    iv_host_abort(h);
    return IV_LIMIT;
  }
  if (in->instance_count > IV_MAX_INSTANCES || in->damage_count > IV_MAX_DAMAGE) return IV_LIMIT;
  size_t n = (size_t)in->instance_count * IV_INSTANCE_FLOATS;
  if (n > floats) return IV_INVALID;
  // Group expansion converts these fields to integers before wire validation.
  int groups = 0;
  for (unsigned j = 0; j < in->instance_count; ++j) {
    const float *v = data + (size_t)j * IV_INSTANCE_FLOATS;
    if (!(v[5] >= 0 && v[5] <= 0x1p24f) || truncf(v[5]) != v[5]) return IV_INVALID;
    if (v[5] == 8 && !(fabsf(v[12]) <= 0x1p24f)) return IV_INVALID;
    if (v[5] == MB_GROUP_HEAD) {
      if (!(v[12] > 0 && v[12] <= 0x1p24f && v[13] >= 0 && v[13] <= 0x1p24f &&
            v[14] >= 1 && v[14] <= (float)(in->instance_count - j)) ||
          truncf(v[12]) != v[12] || truncf(v[13]) != v[13] || truncf(v[14]) != v[14]) return IV_INVALID;
      j += (unsigned)v[14] - 1;
      groups = 1;
    }
  }
  iv_frame f = begun;
  f.ticket = mb_receipt_frame_ticket(&h->receipt);
  f.backdrop = in->backdrop;
  if (f.backdrop) f.capabilities |= IV_CAP_BACKDROP;
  if (h->abi_version == IV_WIRE_V2 && (h->capabilities & IV_CAP_SHADER))
    f.capabilities |= h->capabilities & (IV_CAP_SHADER | IV_CAP_LAYER | IV_CAP_MESH | IV_CAP_GPU3D | IV_CAP_IMPORT);
  if (in->op_count) {
    if (h->abi_version != IV_WIRE_V2 || !(h->capabilities & IV_CAP_SHADER)) return IV_UNSUPPORTED;
    f.op_count = in->op_count;
    f.ops_first_seq = in->ops_first_seq;
    f.ops = in->ops;
    f.ops_bytes = in->ops_bytes;
    f.ops_wire = in->ops_wire;
  }
  memcpy(f.clear, in->clear, sizeof(f.clear));
  if (!in->damage_count || f.flags == FULL) {
    f.flags |= IV_FULL_FRAME;
    f.base_serial = 0;
  } else {
    f.damage_count = in->damage_count;
    memcpy(f.damage, in->damage, f.damage_count * sizeof(iv_rect));
  }
  f.instance_count = in->instance_count;
  float *expanded = NULL;
  int move = layout && n && (f.origin_x || f.origin_y);
  if (groups || move) {
    expanded = malloc(n * sizeof(float));
    if (!expanded) return IV_NO_SPACE;
    if (groups) f.instance_count = mb_groups_floats(expanded, data, in->instance_count);
    else memcpy(expanded, data, n * sizeof(float));
    if (move)
      for (unsigned i = 0; i < f.instance_count; ++i)
        localize(expanded + i * IV_INSTANCE_FLOATS, f.origin_x, f.origin_y);
    data = expanded;
  }
  iv_result rc;
  for (;;) {
    rc = collect(h, &f);
    if (rc == IV_OK) rc = iv_wire_encode(&f, data, n, dst, capacity, written);
    if (rc != IV_LIMIT || (f.flags & IV_FULL_RESOURCES)) break;
    // Drops and damage can put a delta over the limit even when the live set fits.
    f.flags = FULL;
    f.base_serial = 0;
    f.damage_count = f.update_count = 0;
  }
  free(expanded);
  if (rc != IV_OK) return rc;
  for (unsigned i = 0; i < IV_MAX_UPDATES; ++i) {
    Image *p = &h->images[i];
    if (!p->data.pixels) *p = (Image){0};
    else {
      p->sent = 1;
      p->drop = p->end = 0;
    }
  }
  memset(h->dirty, 0, sizeof(h->dirty));
  h->replay = 0;
  h->serial = h->slots[f.slot].serial = f.serial;
  h->slots[f.slot].ticket = f.ticket;
  h->atlas = f.atlas_generation;
  *out = (iv_gpu_lease){h->epoch, h->generation, f.serial, h->surface, f.slot};
  drawing = NULL;
  return IV_OK;
}

iv_result iv_host_encode(iv_host *h, const iv_frame *in, const float *data, size_t floats,
                         uint8_t *dst, size_t capacity, size_t *written, iv_gpu_lease *out) {
  return encode(h, in, data, floats, dst, capacity, written, out, 0);
}

iv_result iv_layout_encode(iv_host *h, const iv_frame *in, const float *data, size_t floats,
                           uint8_t *dst, size_t capacity, size_t *written, iv_gpu_lease *out) {
  return encode(h, in, data, floats, dst, capacity, written, out, 1);
}

static int matches(iv_host *h, const iv_gpu_lease *l) {
  return live(h) && l && l->epoch == h->epoch && l->generation == h->generation &&
         l->surface == h->surface && l->slot < IV_SLOTS && l->serial && h->slots[l->slot].serial == l->serial;
}

uint64_t iv_host_request(iv_host *h) { return live(h) ? mb_receipt_ask(&h->receipt, &tickets) : 0; }
void iv_host_cancel(iv_host *h, uint64_t t) { if (live(h)) mb_receipt_cancel(&h->receipt, t); }
uint64_t iv_host_take(iv_host *h) { return live(h) ? mb_receipt_take(&h->receipt) : 0; }

void iv_host_presented(iv_host *h, const iv_gpu_lease *l) {
  if (matches(h, l)) mb_receipt_presented(&h->receipt, h->slots[l->slot].ticket);
}

void iv_host_retire(iv_host *h, const iv_gpu_lease *l, int outcome) {
  if (!matches(h, l) || outcome < IV_RELEASED || outcome > IV_CANCELED) return;
  h->slots[l->slot].serial = 0;
  if (outcome == IV_CANCELED) {
    iv_host_abort(h);
    replay_resources(h);
  }
}

void iv_host_resources(const iv_host *h, iv_host_res *out) {
  if (!out) return;
  memset(out, 0, sizeof(*out));
  if (!h) return;
  for (unsigned i = 0; i < IV_MAX_UPDATES; ++i) {
    const Image *p = &h->images[i];
    if (!p->data.id) continue;
    if (p->data.pixels) ++out->live_images;
    else ++out->tombstones;
    if (p->drop) ++out->pending_drops;
  }
  out->image_bytes = h->bytes;
  out->replay = h->replay ? 1 : 0;
  out->packet_full = ((drawing == h && (begun.flags & IV_FULL_RESOURCES) != 0) || h->replay) ? 1 : 0;
}

int iv_host_image_has_pixels(const iv_host *h, uint32_t id) {
  if (!h || !id) return 0;
  for (unsigned i = 0; i < IV_MAX_UPDATES; ++i)
    if (h->images[i].data.id == id) return h->images[i].data.pixels != NULL ? 1 : 0;
  return 0;
}

int iv_host_image_has_tombstone(const iv_host *h, uint32_t id) {
  if (!h || !id) return 0;
  for (unsigned i = 0; i < IV_MAX_UPDATES; ++i)
    if (h->images[i].data.id == id) return h->images[i].data.pixels == NULL ? 1 : 0;
  return 0;
}

int iv_host_image_clean_sent(const iv_host *h, uint32_t id) {
  if (!h || !id) return 0;
  for (unsigned i = 0; i < IV_MAX_UPDATES; ++i) {
    const Image *p = &h->images[i];
    if (p->data.id == id)
      return (p->data.pixels != NULL && p->sent != 0 && p->drop == 0 && p->end == 0) ? 1 : 0;
  }
  return 0;
}

int iv_host_image_needs_drop(const iv_host *h, uint32_t id) {
  if (!h || !id) return 0;
  for (unsigned i = 0; i < IV_MAX_UPDATES; ++i) {
    const Image *p = &h->images[i];
    if (p->data.id == id) return (p->sent != 0 && !h->replay) ? 1 : 0;
  }
  return 0;
}

int iv_host_is_drawing(const iv_host *h) { return (h && drawing == h) ? 1 : 0; }

int iv_host_atlas_blocked(const iv_host *h) {
  if (!h || h->epoch != process_epoch || !refused || !refused_bytes) return 0;
  return !fits_replay(h, refused_bytes) ? 1 : 0;
}

void iv_host_sim_init(iv_host_sim *sim, const iv_host *h, uint16_t extra_unbinds) {
  if (!sim) return;
  memset(sim, 0, sizeof(*sim));
  if (!h) return;
  sim->abi_version = h->abi_version;
  sim->tile_count = tile_count;
  sim->tile_bytes = tile_bytes;
  for (unsigned i = 0; i < tile_count; ++i) {
    sim->tile_full_wire_bytes += tiles[i].length;
    if (h->dirty[i]) {
      ++sim->dirty_tile_count;
      sim->dirty_tile_bytes += tiles[i].length;
    }
  }
  sim->image_count = h->image_count;
  sim->image_bytes = h->bytes;
  sim->replay = h->replay ? 1 : 0;
  sim->begun_full = (drawing == h && (begun.flags & IV_FULL_RESOURCES) != 0) ? 1 : 0;
  sim->extra_unbinds = extra_unbinds > IV_MAX_UPDATES + 1 ? (uint16_t)(IV_MAX_UPDATES + 1) : extra_unbinds;
  for (unsigned i = 0; i < IV_MAX_UPDATES; ++i) {
    const Image *p = &h->images[i];
    if (!p->data.id) continue;
    iv_host_sim_image *d = &sim->images[i];
    d->id = p->data.id;
    d->bytes = p->data.length;
    d->has_pixels = p->data.pixels != NULL ? 1 : 0;
    d->drop = p->drop ? 1 : 0;
    d->sent = p->sent ? 1 : 0;
    d->dirty = p->end != 0 ? 1 : 0;
    d->dirty_bytes = (p->data.pixels && p->end != 0) ? (uint32_t)(4U * p->data.rect.width * (p->end - p->top)) : 0U;
  }
}

void iv_host_sim_resources(const iv_host_sim *sim, iv_host_res *out) {
  if (!out) return;
  memset(out, 0, sizeof(*out));
  if (!sim) return;
  for (unsigned i = 0; i < IV_MAX_UPDATES; ++i) {
    const iv_host_sim_image *p = &sim->images[i];
    if (!p->id) continue;
    if (p->has_pixels) ++out->live_images;
    else ++out->tombstones;
    if (p->drop) ++out->pending_drops;
  }
  out->image_bytes = sim->image_bytes;
  out->replay = sim->replay ? 1 : 0;
  out->packet_full = (sim->begun_full || sim->replay) ? 1 : 0;
}

int iv_host_sim_has_pixels(const iv_host_sim *sim, uint32_t id) {
  if (!sim || !id) return 0;
  for (unsigned i = 0; i < IV_MAX_UPDATES; ++i)
    if (sim->images[i].id == id) return sim->images[i].has_pixels ? 1 : 0;
  return 0;
}

int iv_host_sim_has_tombstone(const iv_host_sim *sim, uint32_t id) {
  if (!sim || !id) return 0;
  for (unsigned i = 0; i < IV_MAX_UPDATES; ++i)
    if (sim->images[i].id == id) return sim->images[i].has_pixels == 0 ? 1 : 0;
  return 0;
}

int iv_host_sim_clean_sent(const iv_host_sim *sim, uint32_t id) {
  if (!sim || !id) return 0;
  for (unsigned i = 0; i < IV_MAX_UPDATES; ++i) {
    const iv_host_sim_image *p = &sim->images[i];
    if (p->id == id) return (p->has_pixels && p->sent && !p->drop && !p->dirty) ? 1 : 0;
  }
  return 0;
}

int iv_host_sim_needs_drop(const iv_host_sim *sim, uint32_t id) {
  if (!sim || !id) return 0;
  for (unsigned i = 0; i < IV_MAX_UPDATES; ++i)
    if (sim->images[i].id == id) return (sim->images[i].sent && !sim->replay) ? 1 : 0;
  return 0;
}

int iv_host_sim_fits_replay(const iv_host_sim *sim, size_t extra) {
  if (!sim) return 0;
  enum { V1_UPDATE = 32 };
  unsigned header = sim->abi_version == IV_WIRE_V2 ? IV_WIRE_V2_HEADER_BYTES : IV_WIRE_V1_HEADER_BYTES;
  unsigned count = sim->tile_count + sim->image_count + (extra != 0);
  return count <= IV_MAX_UPDATES &&
         header + count * V1_UPDATE + sim->tile_bytes + sim->image_bytes + extra <= IV_MAX_BYTES;
}

iv_result iv_host_sim_drop(iv_host_sim *sim, uint32_t id) {
  if (!sim || !id || id > 0xffffffU) return IV_INVALID;
  iv_host_sim_image *p = NULL;
  iv_host_sim_image *free_slot = NULL;
  for (unsigned i = 0; i < IV_MAX_UPDATES; ++i) {
    if (sim->images[i].id == id) { p = &sim->images[i]; break; }
    if (!free_slot && !sim->images[i].id) free_slot = &sim->images[i];
  }
  if (!p && !free_slot) return IV_LIMIT;
  if (!p) return IV_OK;
  uint8_t had_drop = p->drop;
  if (p->has_pixels) {
    --sim->image_count;
    sim->image_bytes -= p->bytes;
  }
  if (!p->sent || sim->replay) {
    memset(p, 0, sizeof(*p));
  } else {
    memset(p, 0, sizeof(*p));
    p->id = id;
    p->drop = 1;
    p->sent = 1;
  }
  if (p->drop <= had_drop && sim->extra_unbinds < IV_MAX_UPDATES + 1) ++sim->extra_unbinds;
  return IV_OK;
}

// Whole-image bind simulation only (not partial patches or live image resize).
iv_result iv_host_sim_bind(iv_host_sim *sim, uint32_t id, uint32_t bytes) {
  if (!sim || !id || id > 0xffffffU || !bytes) return IV_INVALID;
  iv_host_sim_image *slot = NULL;
  for (unsigned i = 0; i < IV_MAX_UPDATES; ++i) {
    if (!slot && !sim->images[i].id) slot = &sim->images[i];
    if (sim->images[i].id == id) { slot = &sim->images[i]; break; }
  }
  if (!slot) return IV_LIMIT;
  if (!slot->has_pixels) {
    if (!iv_host_sim_fits_replay(sim, bytes)) return IV_LIMIT;
    slot->id = id;
    slot->bytes = bytes;
    slot->has_pixels = 1;
    ++sim->image_count;
    sim->image_bytes += bytes;
  }
  slot->dirty = 1;
  slot->dirty_bytes = bytes;
  return IV_OK;
}

void iv_host_sim_drain_drops(iv_host_sim *sim) {
  if (!sim) return;
  sim->replay = 1;
  sim->begun_full = 1;
  sim->extra_unbinds = 0;
  sim->dirty_tile_count = 0;
  sim->dirty_tile_bytes = 0;
  for (unsigned i = 0; i < IV_MAX_UPDATES; ++i) {
    iv_host_sim_image *p = &sim->images[i];
    if (!p->has_pixels) memset(p, 0, sizeof(*p));
    else {
      p->sent = 0;
      p->drop = 0;
      p->dirty = 0;
      p->dirty_bytes = 0;
    }
  }
}

iv_result iv_host_sim_encode(const iv_host_sim *sim, uint32_t damage_count, uint32_t instance_count,
                             size_t ops_wire_bytes) {
  if (!sim) return IV_INVALID;
  if (instance_count > IV_MAX_INSTANCES || damage_count > IV_MAX_DAMAGE) return IV_LIMIT;
  size_t header = sim->abi_version == IV_WIRE_V2 ? IV_WIRE_V2_HEADER_BYTES : IV_WIRE_V1_HEADER_BYTES;
  size_t inst_bytes = (size_t)instance_count * IV_INSTANCE_FLOATS * 4U;
  int full = (sim->begun_full || sim->replay) ? 1 : 0;
  for (;;) {
    uint32_t dmg = (!damage_count || full) ? 0U : damage_count;
    uint32_t u_cnt = full ? sim->tile_count : sim->dirty_tile_count;
    size_t pix_bytes = full ? sim->tile_full_wire_bytes : sim->dirty_tile_bytes;
    int over = u_cnt > IV_MAX_UPDATES;
    for (unsigned i = 0; !over && i < IV_MAX_UPDATES; ++i) {
      const iv_host_sim_image *p = &sim->images[i];
      if (!full && p->drop) {
        if (u_cnt == IV_MAX_UPDATES) { over = 1; break; }
        ++u_cnt;
      }
      if (!p->has_pixels || (!full && !p->dirty)) continue;
      if (u_cnt == IV_MAX_UPDATES) { over = 1; break; }
      ++u_cnt;
      pix_bytes += full ? p->bytes : p->dirty_bytes;
    }
    if (!over) {
      size_t fixed = header + (size_t)dmg * 16U + (size_t)u_cnt * 32U + inst_bytes;
      if (fixed <= IV_MAX_BYTES && ops_wire_bytes <= IV_MAX_BYTES - fixed &&
          pix_bytes <= IV_MAX_BYTES - fixed - ops_wire_bytes)
        return IV_OK;
    }
    if (full) return IV_LIMIT;
    full = 1;
  }
}

iv_result iv_host_sim_encode_delta(const iv_host_sim *sim, uint32_t damage_count, uint32_t instance_count,
                                   size_t ops_wire_bytes) {
  if (!sim) return IV_INVALID;
  if (sim->begun_full || sim->replay) return IV_LIMIT;
  if (instance_count > IV_MAX_INSTANCES || damage_count > IV_MAX_DAMAGE) return IV_LIMIT;
  size_t header = sim->abi_version == IV_WIRE_V2 ? IV_WIRE_V2_HEADER_BYTES : IV_WIRE_V1_HEADER_BYTES;
  size_t inst_bytes = (size_t)instance_count * IV_INSTANCE_FLOATS * 4U;
  uint32_t dmg = damage_count;
  uint32_t u_cnt = sim->dirty_tile_count;
  size_t pix_bytes = sim->dirty_tile_bytes;
  if (u_cnt > IV_MAX_UPDATES) return IV_LIMIT;
  for (unsigned i = 0; i < IV_MAX_UPDATES; ++i) {
    const iv_host_sim_image *p = &sim->images[i];
    if (p->drop) {
      if (u_cnt == IV_MAX_UPDATES) return IV_LIMIT;
      ++u_cnt;
    }
    if (!p->has_pixels || !p->dirty) continue;
    if (u_cnt == IV_MAX_UPDATES) return IV_LIMIT;
    ++u_cnt;
    pix_bytes += p->dirty_bytes;
  }
  size_t fixed = header + (size_t)dmg * 16U + (size_t)u_cnt * 32U + inst_bytes;
  if (fixed <= IV_MAX_BYTES && ops_wire_bytes <= IV_MAX_BYTES - fixed &&
      pix_bytes <= IV_MAX_BYTES - fixed - ops_wire_bytes)
    return IV_OK;
  return IV_LIMIT;
}
