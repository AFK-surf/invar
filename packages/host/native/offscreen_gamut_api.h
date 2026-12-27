// Offscreen color-gamut state accessor shared between apple_render.m, apple_film.m, and non-Apple compat stubs.
// Kept out of apple.h so unrelated native targets do not rebuild when this narrow hook changes,
// and named without the apple_ prefix because cross-platform compat code includes it on non-Apple hosts.
#pragma once
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/// Current offscreen gamut override: 1 = P3, 0 = sRGB, -1 = unset (follow window/default).
int32_t mb_render_get_offscreen_gamut(void);

#ifdef __cplusplus
}
#endif
