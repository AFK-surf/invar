#ifndef IV_LAYOUT_H
#define IV_LAYOUT_H

#include "iv_host.h"
#include <math.h>

typedef struct {
  float x, y, width, height;
  uint32_t pixels_w, pixels_h;
} iv_extent;

static inline iv_result iv_layout_extent(const iv_bounds *b, iv_extent *out) {
  if (!(b->scale > 0 && b->scale <= 16) ||
      !(b->width > 0 && b->height > 0 && b->left >= 0 && b->right >= 0 && b->top >= 0 && b->bottom >= 0))
    return IV_INVALID;
  double s = b->scale, x = floor(((double)b->x - b->left) * s), y = floor(((double)b->y - b->top) * s);
  double w = ceil(((double)b->x + b->width + b->right) * s) - x;
  double height = ceil(((double)b->y + b->height + b->bottom) * s) - y;
  if (!(w > 0 && w <= IV_MAX_SIDE && height > 0 && height <= IV_MAX_SIDE &&
        fabs(x / s) <= 16777216.0 && fabs(y / s) <= 16777216.0 && w / s <= 16777216.0 && height / s <= 16777216.0)) return IV_LIMIT;
  *out = (iv_extent){(float)(x / s), (float)(y / s), (float)(w / s), (float)(height / s),
                     (uint32_t)w, (uint32_t)height};
  return IV_OK;
}

// Unlike iv_host_encode, instances here are in layout coordinates.
iv_result iv_layout_encode(iv_host *host, const iv_frame *frame, const float *instances, size_t floats,
                           uint8_t *packet, size_t capacity, size_t *written, iv_gpu_lease *lease);

#endif
