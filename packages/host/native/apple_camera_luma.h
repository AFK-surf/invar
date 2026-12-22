// A camera's frame of brightness (view_control 31, @hostapi.view_luma) out of the plane its frames keep it in: pure C,
// for apple_camera.h's queue and packages/host/tests/apple_views_test.m.
#ifndef INVAR_APPLE_CAMERA_LUMA_H
#define INVAR_APPLE_CAMERA_LUMA_H
#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

// The size a plane of `sw` x `sh` is given at: its longer side at most `max_dim` (its own size where <= 0), its
// proportions kept, never larger than it is nor empty.
static inline void mb_luma_size(size_t sw, size_t sh, int32_t max_dim, size_t *w, size_t *h) {
  size_t most = sw > sh ? sw : sh;
  *w = sw;
  *h = sh;
  if (max_dim <= 0 || most <= (size_t)max_dim) return;
  double k = (double)max_dim / (double)most;
  *w = (size_t)fmax(1, round((double)sw * k));
  *h = (size_t)fmax(1, round((double)sh * k));
}

// `src` (`sw` x `sh`, its rows `stride` bytes apart) into `dst`, `w` x `h` bytes with none between its rows, each the
// mean of the pixels it stands for. `w` and `h` as mb_luma_size gives them. 0 where there is nothing to read.
static inline int mb_luma_copy(const uint8_t *src, size_t stride, size_t sw, size_t sh, uint8_t *dst, size_t w, size_t h) {
  if (!src || !dst || !w || !h || w > sw || h > sh || stride < sw) return 0;
  if (w == sw && h == sh) {
    for (size_t y = 0; y < h; y++) memcpy(dst + y * w, src + y * stride, w);
    return 1;
  }
  for (size_t y = 0; y < h; y++) {
    size_t y0 = y * sh / h, y1 = (y + 1) * sh / h;
    for (size_t x = 0; x < w; x++) {
      size_t x0 = x * sw / w, x1 = (x + 1) * sw / w, n = (y1 - y0) * (x1 - x0);
      uint64_t sum = 0;
      for (size_t sy = y0; sy < y1; sy++) {
        const uint8_t *row = src + sy * stride;
        for (size_t sx = x0; sx < x1; sx++) sum += row[sx];
      }
      dst[y * w + x] = (uint8_t)((sum + n / 2) / n);
    }
  }
  return 1;
}
#endif
