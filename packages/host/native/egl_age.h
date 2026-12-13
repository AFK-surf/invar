#ifndef MB_EGL_AGE_H
#define MB_EGL_AGE_H

#include <stddef.h>
#include <string.h>

// Khronos EGL_EXT_buffer_age and EGL_KHR_partial_update share enum value 0x313D.
#define MB_EGL_BUFFER_AGE_ENUM 0x313D

// Whether `ext` (a space-separated EGL extension string) contains `name` as a whole token.
static inline int mb_egl_has_ext(const char *ext, const char *name) {
  if (!ext || !name || !name[0]) return 0;
  size_t len = strlen(name);
  for (const char *p = ext; (p = strstr(p, name)) != NULL; p += len) {
    char end = p[len];
    if ((p == ext || p[-1] == ' ') && (!end || end == ' ')) return 1;
  }
  return 0;
}

// Decide whether an EGL window surface may query buffer age (0x313D) and call eglSetDamageRegionKHR.
// Per Khronos EGL_KHR_partial_update, EGL_BUFFER_AGE_KHR (0x313D) is defined by EGL_KHR_partial_update
// itself when EGL_SWAP_BEHAVIOR == EGL_BUFFER_DESTROYED, even if EGL_EXT_buffer_age is not advertised.
// When only EGL_EXT_buffer_age is present, buffer age may still be queried on EGL_BUFFER_PRESERVED
// surfaces, whereas eglSetDamageRegionKHR requires EGL_KHR_partial_update + EGL_BUFFER_DESTROYED.
static inline void mb_android_egl_age_caps(const char *ext, int has_set_damage, int is_destroyed,
                                           int *can_query_age, int *can_partial_update) {
  int has_ext_age = mb_egl_has_ext(ext, "EGL_EXT_buffer_age");
  int has_khr_partial = mb_egl_has_ext(ext, "EGL_KHR_partial_update");
  int destroyed = is_destroyed ? 1 : 0;
  int query_age = (has_ext_age || (has_khr_partial && destroyed)) ? 1 : 0;
  int partial_update = (has_set_damage && has_khr_partial && destroyed) ? 1 : 0;
  if (can_query_age) *can_query_age = query_age;
  if (can_partial_update) *can_partial_update = partial_update;
}

#endif  // MB_EGL_AGE_H
