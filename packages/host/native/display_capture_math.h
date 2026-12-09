#ifndef MB_DISPLAY_CAPTURE_MATH_H
#define MB_DISPLAY_CAPTURE_MATH_H

#include <limits.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

// Shared pure-C sizing, BGRA8 pixel sanitization/downscaling, and main-thread in-flight capture
// cancellation tracker for desktop display backdrop capture (`mb_host_display_capture`).
// Zero OS headers so macOS, Windows, and Linux CI unit tests exercise the exact same code.

enum {
  MB_CAPTURE_MAX_DIM = 8192,
  MB_CAPTURE_MAX_INFLIGHT = 4,
};

// Computes target physical pixel dimensions for a captured display of `src_w x src_h`.
// `max_dim == 0` preserves native resolution up to `MB_CAPTURE_MAX_DIM`; `max_dim > 0` caps
// `max(out_w, out_h)` to `min(max_dim, MB_CAPTURE_MAX_DIM)` while preserving aspect ratio (>= 1).
// Returns 1 on success, 0 on invalid arguments.
static inline int mb_capture_fit_dims(int32_t src_w, int32_t src_h, int32_t max_dim, int32_t *out_w, int32_t *out_h) {
  if (src_w <= 0 || src_h <= 0 || max_dim < 0 || !out_w || !out_h) return 0;
  int32_t cap = (max_dim > 0 && max_dim < MB_CAPTURE_MAX_DIM) ? max_dim : MB_CAPTURE_MAX_DIM;
  int32_t longer = src_w > src_h ? src_w : src_h;
  if (longer <= cap) {
    *out_w = src_w;
    *out_h = src_h;
    return 1;
  }
  int64_t dw = ((int64_t)src_w * (int64_t)cap + (int64_t)(longer / 2)) / (int64_t)longer;
  int64_t dh = ((int64_t)src_h * (int64_t)cap + (int64_t)(longer / 2)) / (int64_t)longer;
  if (dw < 1) dw = 1;
  if (dh < 1) dh = 1;
  if (dw > cap) dw = cap;
  if (dh > cap) dh = cap;
  *out_w = (int32_t)dw;
  *out_h = (int32_t)dh;
  return 1;
}

// Forces alpha = 0xFF across a top-down BGRA8 image (Win32 GDI BitBlt leaves alpha bytes as 0x00).
static inline void mb_capture_force_opaque_bgra(uint8_t *bgra, int32_t w, int32_t h, int32_t row_bytes) {
  if (!bgra || w <= 0 || h <= 0 || row_bytes < w * 4) return;
  for (int32_t y = 0; y < h; y++) {
    uint8_t *row = bgra + (size_t)y * (size_t)row_bytes;
    for (int32_t x = 0; x < w; x++) {
      row[(size_t)x * 4u + 3u] = 0xFFu;
    }
  }
}

// Box-filter downscales a top-down BGRA8 image (`dw <= sw`, `dh <= sh`) and writes opaque alpha (0xFF).
// Returns 1 on success, 0 on invalid arguments or upscaling requests.
static inline int mb_capture_downscale_bgra_box(const uint8_t *src, int32_t sw, int32_t sh, int32_t s_stride,
                                                uint8_t *dst, int32_t dw, int32_t dh, int32_t d_stride) {
  if (!src || !dst || sw <= 0 || sh <= 0 || dw <= 0 || dh <= 0) return 0;
  if (dw > sw || dh > sh) return 0;
  if (s_stride < sw * 4 || d_stride < dw * 4) return 0;
  for (int32_t dy = 0; dy < dh; dy++) {
    int32_t sy0 = (int32_t)(((int64_t)dy * (int64_t)sh) / (int64_t)dh);
    int32_t sy1 = (int32_t)(((int64_t)(dy + 1) * (int64_t)sh) / (int64_t)dh);
    if (sy1 <= sy0) sy1 = sy0 + 1;
    if (sy1 > sh) sy1 = sh;
    uint8_t *drow = dst + (size_t)dy * (size_t)d_stride;
    for (int32_t dx = 0; dx < dw; dx++) {
      int32_t sx0 = (int32_t)(((int64_t)dx * (int64_t)sw) / (int64_t)dw);
      int32_t sx1 = (int32_t)(((int64_t)(dx + 1) * (int64_t)sw) / (int64_t)dw);
      if (sx1 <= sx0) sx1 = sx0 + 1;
      if (sx1 > sw) sx1 = sw;
      uint64_t sb = 0, sg = 0, sr = 0, cnt = 0;
      for (int32_t sy = sy0; sy < sy1; sy++) {
        const uint8_t *srow = src + (size_t)sy * (size_t)s_stride;
        for (int32_t sx = sx0; sx < sx1; sx++) {
          const uint8_t *p = srow + (size_t)sx * 4u;
          sb += p[0];
          sg += p[1];
          sr += p[2];
          cnt++;
        }
      }
      uint8_t *dp = drow + (size_t)dx * 4u;
      uint64_t half = cnt / 2u;
      dp[0] = (uint8_t)((sb + half) / cnt);
      dp[1] = (uint8_t)((sg + half) / cnt);
      dp[2] = (uint8_t)((sr + half) / cnt);
      dp[3] = 0xFFu;
    }
  }
  return 1;
}

typedef struct mb_capture_slot {
  int active;
  int32_t req_id;
  int32_t layer_id;
  int cancelled;
} mb_capture_slot;

typedef struct mb_capture_inflight {
  int32_t next_req_id;
  mb_capture_slot slots[MB_CAPTURE_MAX_INFLIGHT];
} mb_capture_inflight;

static inline void mb_capture_inflight_reset(mb_capture_inflight *t) {
  if (!t) return;
  memset(t, 0, sizeof *t);
  t->next_req_id = 1;
}

// Registers a new in-flight capture for `layer_id` (main/render thread only).
// Rejects (returns 0) if an uncancelled capture for the same `layer_id` is already in flight
// (avoiding redundant full-display allocations) or if all `MB_CAPTURE_MAX_INFLIGHT` slots are busy.
// Cancelled slots (e.g. after `mb_host_layer_destroy`) do not block a fresh capture on a reused `layer_id`.
static inline int32_t mb_capture_inflight_begin(mb_capture_inflight *t, int32_t layer_id) {
  if (!t || layer_id <= 0) return 0;
  int free_idx = -1;
  for (int i = 0; i < MB_CAPTURE_MAX_INFLIGHT; i++) {
    if (!t->slots[i].active) {
      if (free_idx < 0) free_idx = i;
    } else if (t->slots[i].layer_id == layer_id && !t->slots[i].cancelled) {
      return 0;
    }
  }
  if (free_idx < 0) return 0;
  if (t->next_req_id <= 0) t->next_req_id = 1;
  int32_t req_id = t->next_req_id;
  t->next_req_id = (t->next_req_id == INT32_MAX) ? 1 : (t->next_req_id + 1);
  t->slots[free_idx].active = 1;
  t->slots[free_idx].req_id = req_id;
  t->slots[free_idx].layer_id = layer_id;
  t->slots[free_idx].cancelled = 0;
  return req_id;
}

// Marks all active in-flight captures targeting `layer_id` as cancelled (called from `mb_host_layer_destroy`).
static inline void mb_capture_inflight_cancel_layer(mb_capture_inflight *t, int32_t layer_id) {
  if (!t || layer_id <= 0) return;
  for (int i = 0; i < MB_CAPTURE_MAX_INFLIGHT; i++) {
    if (t->slots[i].active && t->slots[i].layer_id == layer_id) {
      t->slots[i].cancelled = 1;
    }
  }
}

// Completes and frees slot for `req_id` (main/render thread only).
// Returns 1 if the capture is still live and uncancelled (caller may upload into `*out_layer_id`),
// or 0 if cancelled or unknown (caller must drop pixels without creating/uploading any GPU texture).
static inline int mb_capture_inflight_finish(mb_capture_inflight *t, int32_t req_id, int32_t *out_layer_id) {
  if (out_layer_id) *out_layer_id = 0;
  if (!t || req_id <= 0) return 0;
  for (int i = 0; i < MB_CAPTURE_MAX_INFLIGHT; i++) {
    if (t->slots[i].active && t->slots[i].req_id == req_id) {
      int live = !t->slots[i].cancelled;
      if (out_layer_id) *out_layer_id = t->slots[i].layer_id;
      t->slots[i].active = 0;
      t->slots[i].req_id = 0;
      t->slots[i].layer_id = 0;
      t->slots[i].cancelled = 0;
      return live;
    }
  }
  return 0;
}

// Selects the display index containing `(px, py)` from `n` screen rectangles packed as
// `[x0, y0, w0, h0, x1, y1, w1, h1, ...]`:
// - `y_upper_inclusive == 0`: top-left convention `[x, x+w) x [y, y+h)`.
// - `y_upper_inclusive != 0`: Cocoa bottom-left convention `[x, x+w) x (y, y+h]` matching
//   `NSEvent.mouseLocation` (where Quartz top row `y=0` maps to Cocoa `y=maxY`, so stacked monitors
//   assign the lower monitor's top menu bar row to the lower monitor rather than the monitor above).
// Falls back to the nearest rectangle by squared Euclidean distance for outer display edges.
// Returns `-1` when `n <= 0` or `rects4 == NULL` or no rectangle has positive dimensions.
static inline int mb_screen_index_for_point(
    double px, double py, const double *rects4, int n, int y_upper_inclusive) {
  if (!rects4 || n <= 0) return -1;
  for (int i = 0; i < n; i++) {
    double x = rects4[i * 4 + 0];
    double y = rects4[i * 4 + 1];
    double w = rects4[i * 4 + 2];
    double h = rects4[i * 4 + 3];
    if (w <= 0.0 || h <= 0.0) continue;
    int in_x = (px >= x && px < x + w);
    int in_y = y_upper_inclusive ? (py > y && py <= y + h) : (py >= y && py < y + h);
    if (in_x && in_y) return i;
  }
  int best = -1;
  double best_d2 = 0.0;
  for (int i = 0; i < n; i++) {
    double x = rects4[i * 4 + 0];
    double y = rects4[i * 4 + 1];
    double w = rects4[i * 4 + 2];
    double h = rects4[i * 4 + 3];
    if (w <= 0.0 || h <= 0.0) continue;
    double cx = px < x ? x : (px > x + w ? x + w : px);
    double cy = py < y ? y : (py > y + h ? y + h : py);
    double dx = px - cx;
    double dy = py - cy;
    double d2 = dx * dx + dy * dy;
    if (best < 0 || d2 < best_d2) {
      best = i;
      best_d2 = d2;
    }
  }
  return best;
}

#endif
