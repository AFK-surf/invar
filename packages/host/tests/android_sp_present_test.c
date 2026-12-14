// Unit tests for packages/host/native/android_sp_present.h (surface_part's frames for present_sample slots 53..58).
#include <assert.h>
#include <stdio.h>
#include "android_sp_present.h"

int main(void) {
  MBSpPresent p = {0};
  double out[6];

  // nothing drawn: nothing to take
  assert(mb_sp_present_take(&p, out) == 0);

  // 1 hit, taken: 1
  mb_sp_present_note(&p, 1, 0, 0, 3u, 2, 2);
  assert(mb_sp_present_take(&p, out) == 1);
  assert(out[0] == 1.0 && out[1] == 0.0 && out[2] == 0.0 && out[3] == 3.0 && out[4] == 2.0 && out[5] == 2.0);
  // the same counts again (a frame that drew none of its own): nothing new
  mb_sp_present_note(&p, 1, 0, 0, 3u, 2, 2);
  assert(mb_sp_present_take(&p, out) == 0);

  // the counts reset (a benchmark beginning), then 1 hit: 1, never 0 though the count reads 1 as before
  mb_sp_present_reset_seen(&p);
  mb_sp_present_note(&p, 1, 0, 0, 5u, 1, 3);
  assert(mb_sp_present_take(&p, out) == 1);
  assert(out[0] == 1.0 && out[1] == 0.0 && out[3] == 5.0 && out[4] == 1.0 && out[5] == 3.0);

  // hits and misses summed over several frames, the last frame's reason kept; a full uint32 sub exactly
  mb_sp_present_note(&p, 3, 1, 4, 0xc0000000u, -1, 0);
  mb_sp_present_note(&p, 4, 3, 9, 0xffffffffu, -1, 1);
  assert(mb_sp_present_take(&p, out) == 1);
  assert(out[0] == 3.0 && out[1] == 3.0 && out[2] == 9.0 && out[3] == 4294967295.0 && out[4] == -1.0 && out[5] == 1.0);

  // the counts wrapping round uint32: still the frames drawn since
  p.seen_hits = 0xffffffffu;
  mb_sp_present_note(&p, 1, 3, 0, 0u, 2, 2);
  assert(mb_sp_present_take(&p, out) == 1);
  assert(out[0] == 2.0 && out[1] == 0.0);

  printf("android_sp_present_test: all passed\n");
  return 0;
}
