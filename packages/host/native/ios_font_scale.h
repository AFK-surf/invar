// Pure helper for converting iOS Dynamic Type Body font point size to
// @hostapi.font_scale. Shared between ios_app.m and standalone unit tests.
#ifndef INVAR_IOS_FONT_SCALE_H
#define INVAR_IOS_FONT_SCALE_H

#include <math.h>

// UIFontTextStyleBody at UIContentSizeCategoryLarge is 17 pt (-> 1.0).
#define MB_IOS_FONT_SCALE_BASE_PT 17.0
// Safe positive clamp accommodating xSmall (~0.82) through AX5 (~3.12) and
// sitting inside the web host's (0.25, 8.0) guard band.
#define MB_IOS_FONT_SCALE_MIN 0.5
#define MB_IOS_FONT_SCALE_MAX 4.0

static inline double mb_ios_font_scale_from_body_pt(double body_pt) {
  if (!isfinite(body_pt) || body_pt <= 0.0) return 1.0;
  double scale = body_pt / MB_IOS_FONT_SCALE_BASE_PT;
  if (!isfinite(scale) || scale <= 0.0) return 1.0;
  if (scale < MB_IOS_FONT_SCALE_MIN) return MB_IOS_FONT_SCALE_MIN;
  if (scale > MB_IOS_FONT_SCALE_MAX) return MB_IOS_FONT_SCALE_MAX;
  return scale;
}

#endif
