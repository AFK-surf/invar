// Standalone C unit test for ios_font_scale.h UIFontTextStyleBody conversion and clamping.
// (All 12 UIKit Dynamic Type categories are verified separately against the linked iOS host archive.)
//   cc -std=c11 -Wall -Wextra -Werror -Ipackages/host/native \
//     packages/host/tests/ios_font_scale_test.c -lm \
//     -o target/ios_font_scale_test && target/ios_font_scale_test
#include <math.h>
#include <stdio.h>
#include <stdlib.h>

#include "ios_font_scale.h"

#define CHECK(cond)                                                          \
  do {                                                                       \
    if (!(cond)) {                                                           \
      fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);        \
      abort();                                                               \
    }                                                                        \
  } while (0)

static int approx(double a, double b) {
  return fabs(a - b) < 1e-9;
}

int main(void) {
  // Large (default) -> 1.0
  CHECK(approx(mb_ios_font_scale_from_body_pt(17.0), 1.0));
  // xSmall (~14 pt) -> ~0.8235
  CHECK(approx(mb_ios_font_scale_from_body_pt(14.0), 14.0 / 17.0));
  // xxxLarge (~23 pt) -> ~1.3529
  CHECK(approx(mb_ios_font_scale_from_body_pt(23.0), 23.0 / 17.0));
  // Accessibility XXXL (~53 pt) -> ~3.1176 (unclamped)
  CHECK(approx(mb_ios_font_scale_from_body_pt(53.0), 53.0 / 17.0));
  // Clamp boundaries
  CHECK(approx(mb_ios_font_scale_from_body_pt(8.5), MB_IOS_FONT_SCALE_MIN));
  CHECK(approx(mb_ios_font_scale_from_body_pt(1.0), MB_IOS_FONT_SCALE_MIN));
  CHECK(approx(mb_ios_font_scale_from_body_pt(68.0), MB_IOS_FONT_SCALE_MAX));
  CHECK(approx(mb_ios_font_scale_from_body_pt(120.0), MB_IOS_FONT_SCALE_MAX));
  // Non-positive and non-finite inputs fall back to 1.0
  CHECK(approx(mb_ios_font_scale_from_body_pt(0.0), 1.0));
  CHECK(approx(mb_ios_font_scale_from_body_pt(-17.0), 1.0));
  CHECK(approx(mb_ios_font_scale_from_body_pt(NAN), 1.0));
  CHECK(approx(mb_ios_font_scale_from_body_pt(INFINITY), 1.0));
  CHECK(approx(mb_ios_font_scale_from_body_pt(-INFINITY), 1.0));
  printf("ios_font_scale_test: OK\n");
  return 0;
}
