// Unit tests for packages/host/native/egl_age.h (Khronos EGL_EXT_buffer_age / EGL_KHR_partial_update).
#include <assert.h>
#include <stdio.h>
#include "egl_age.h"

int main(void) {
  int can_query_age = -1;
  int can_partial_update = -1;

  assert(MB_EGL_BUFFER_AGE_ENUM == 0x313D);

  // 1. EGL_KHR_partial_update only + EGL_BUFFER_DESTROYED + eglSetDamageRegionKHR present.
  mb_android_egl_age_caps("EGL_KHR_image EGL_KHR_partial_update EGL_KHR_swap_buffers_with_damage", 1, 1,
                          &can_query_age, &can_partial_update);
  assert(can_query_age == 1);
  assert(can_partial_update == 1);

  // 2. EGL_KHR_partial_update only + EGL_BUFFER_PRESERVED (strict Khronos spec compliance).
  mb_android_egl_age_caps("EGL_KHR_partial_update EGL_KHR_swap_buffers_with_damage", 1, 0,
                          &can_query_age, &can_partial_update);
  assert(can_query_age == 0);
  assert(can_partial_update == 0);

  // 3. EGL_KHR_partial_update only + EGL_BUFFER_DESTROYED + eglSetDamageRegionKHR missing.
  mb_android_egl_age_caps("EGL_KHR_partial_update", 0, 1, &can_query_age, &can_partial_update);
  assert(can_query_age == 1);
  assert(can_partial_update == 0);

  // 4. EGL_EXT_buffer_age only + EGL_BUFFER_PRESERVED.
  mb_android_egl_age_caps("EGL_EXT_buffer_age EGL_KHR_swap_buffers_with_damage", 1, 0,
                          &can_query_age, &can_partial_update);
  assert(can_query_age == 1);
  assert(can_partial_update == 0);

  // 5. Both EGL_EXT_buffer_age and EGL_KHR_partial_update + EGL_BUFFER_DESTROYED + set_damage.
  mb_android_egl_age_caps("EGL_EXT_buffer_age EGL_KHR_partial_update", 1, 1,
                          &can_query_age, &can_partial_update);
  assert(can_query_age == 1);
  assert(can_partial_update == 1);

  // 5b. Both extensions + EGL_BUFFER_PRESERVED: buffer age stays enabled, partial update stays off.
  mb_android_egl_age_caps("EGL_EXT_buffer_age EGL_KHR_partial_update", 1, 0,
                          &can_query_age, &can_partial_update);
  assert(can_query_age == 1);
  assert(can_partial_update == 0);

  // 6. Extension token boundary / prefix / suffix / empty / NULL protection.
  const char *bad_exts[] = {
      NULL,
      "",
      " ",
      "EGL_KHR_partial_update_foo",
      "EGL_EXT_buffer_age2",
      "FOO_EGL_KHR_partial_update",
      "FOO_EGL_EXT_buffer_age",
      "EGL_KHR_partial_update_foo EGL_EXT_buffer_age2",
  };
  for (size_t i = 0; i < sizeof(bad_exts) / sizeof(bad_exts[0]); i++) {
    mb_android_egl_age_caps(bad_exts[i], 1, 1, &can_query_age, &can_partial_update);
    assert(can_query_age == 0);
    assert(can_partial_update == 0);
  }

  // Prefixed decoy followed by exact token still matches.
  mb_android_egl_age_caps("EGL_KHR_partial_update_foo EGL_KHR_partial_update", 1, 1,
                          &can_query_age, &can_partial_update);
  assert(can_query_age == 1);
  assert(can_partial_update == 1);

  mb_android_egl_age_caps("EGL_EXT_buffer_age2 EGL_EXT_buffer_age", 0, 0,
                          &can_query_age, &can_partial_update);
  assert(can_query_age == 1);
  assert(can_partial_update == 0);

  // Direct mb_egl_has_ext edge cases and NULL output pointers.
  assert(mb_egl_has_ext("EGL_KHR_partial_update", NULL) == 0);
  assert(mb_egl_has_ext("EGL_KHR_partial_update", "") == 0);
  mb_android_egl_age_caps("EGL_KHR_partial_update", 1, 1, NULL, NULL);

  puts("egl_age_test: all assertions passed");
  return 0;
}
