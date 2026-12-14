// A glyph's picture trimmed to its ink, a pixel of room left on each side (apple_text.m, linux_text.c, win_text.cpp;
// android's MBText.java and web/host.js the same): the hosts make a picture's edges on whole pixels round the ink's
// outline, a pixel or two of room beyond it, and how much of that room the drawn ink leaves empty differs side to side
// (an outline's fraction rounded out, smoothing's widened stems): the picture's middle then sat up to half a pixel off
// its ink's (ui's View::words_optical_ink centres a line by its glyphs' pictures). Trimmed, what is drawn is the same,
// moved by whole pixels; only empty rows and columns go.
#ifndef MB_GLYPH_TRIM_H
#define MB_GLYPH_TRIM_H

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

// `*px` (`*pw` by `*ph` pixels of `bpp` bytes, its cover at byte `ao` of each; row 0 its top) trimmed to its ink with
// one empty pixel round it, no larger than `max` pixels a side; `*dx` and `*dy` set to where its new left and top are
// from its old (-1 where its ink reached that edge: a pixel of room added there). 0 where it has no ink (the picture
// left as it is), 1 otherwise. Where it would be larger than `max`, or a copy cannot be made, it is kept whole (dx = dy
// = 0).
static inline int mb_glyph_trim(uint8_t **px, int *pw, int *ph, int bpp, int ao, int max, int *dx, int *dy) {
  int w = *pw, h = *ph;
  const uint8_t *p = *px;
  *dx = *dy = 0;
  if (!p || w <= 0 || h <= 0) return 0;
  int top = h, bot = -1, lft = w, rgt = -1;
  for (int y = 0; y < h; y++) {
    const uint8_t *row = p + (size_t)y * w * bpp + ao;
    int x = 0;
    while (x < w && !row[(size_t)x * bpp]) x++;
    if (x == w) continue;
    int x1 = w - 1;
    while (!row[(size_t)x1 * bpp]) x1--;
    if (top == h) top = y;
    bot = y;
    if (x < lft) lft = x;
    if (x1 > rgt) rgt = x1;
  }
  if (bot < 0) return 0;
  int iw = rgt - lft + 1, ih = bot - top + 1, nw = iw + 2, nh = ih + 2;
  if ((nw == w && nh == h && lft == 1 && top == 1) || nw > max || nh > max) return 1;
  uint8_t *t = (uint8_t *)calloc((size_t)nw * nh, (size_t)bpp);
  if (!t) return 1;
  for (int y = 0; y < ih; y++)
    memcpy(t + ((size_t)(y + 1) * nw + 1) * bpp, p + ((size_t)(y + top) * w + lft) * bpp, (size_t)iw * bpp);
  free(*px);
  *px = t;
  *pw = nw;
  *ph = nh;
  *dx = lft - 1;
  *dy = top - 1;
  return 1;
}

#endif
