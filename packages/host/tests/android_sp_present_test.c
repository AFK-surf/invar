// Unit tests for packages/host/native/android_sp_present.h (surface_part's frames for present_sample slots 53..58).
#include <assert.h>
#include <stdio.h>
#include "android_sp_present.h"

int main(void) {
  MBSpPresent p = {0};
  double out[6];

  // nothing drawn: nothing to take
  assert(mb_sp_present_take(&p, out) == 0);

  // 1 hit, taken: 1, the hit's sub, age and shown
  mb_sp_present_note(&p, 1, 0, 0, 0u, 0, 0, 3u, 2, 2);
  assert(mb_sp_present_take(&p, out) == 1);
  assert(out[0] == 1.0 && out[1] == 0.0 && out[2] == 0.0 && out[3] == 3.0 && out[4] == 2.0 && out[5] == 2.0);
  // the same counts again (a frame that drew none of its own): nothing new
  mb_sp_present_note(&p, 1, 0, 0, 0u, 0, 0, 3u, 2, 2);
  assert(mb_sp_present_take(&p, out) == 0);

  // the counts reset (a benchmark beginning), then 1 hit: 1, never 0 though the count reads 1 as before
  mb_sp_present_reset_seen(&p);
  mb_sp_present_note(&p, 1, 0, 0, 0u, 0, 0, 5u, 1, 3);
  assert(mb_sp_present_take(&p, out) == 1);
  assert(out[0] == 1.0 && out[1] == 0.0 && out[3] == 5.0 && out[4] == 1.0 && out[5] == 3.0);

  // hits and misses summed over several frames, the last miss's reason kept; a full uint32 sub exactly
  mb_sp_present_note(&p, 3, 1, 4, 0xc0000000u, -1, 0, 1u, 1, 1);
  mb_sp_present_note(&p, 4, 3, 9, 0xffffffffu, -1, 1, 1u, 1, 1);
  assert(mb_sp_present_take(&p, out) == 1);
  assert(out[0] == 3.0 && out[1] == 3.0 && out[2] == 9.0 && out[3] == 4294967295.0 && out[4] == -1.0 && out[5] == 1.0);

  // a miss, then hits alone in the same span: the miss kept (sp_diag's last_* still the miss's, the hit's apart)
  mb_sp_present_note(&p, 4, 4, 1, 0x18u, -1, 0, 1u, 1, 1);
  mb_sp_present_note(&p, 6, 4, 1, 0x18u, -1, 0, 2u, 1, 4);
  mb_sp_present_note(&p, 9, 4, 1, 0x18u, -1, 0, 7u, 2, 5);
  assert(mb_sp_present_take(&p, out) == 1);
  assert(out[0] == 5.0 && out[1] == 1.0 && out[2] == 1.0 && out[3] == 24.0 && out[4] == -1.0 && out[5] == 0.0);

  // the next span hits alone: MB_SP_HIT (0) and the last hit's, never the miss of a span already taken
  mb_sp_present_note(&p, 10, 4, 1, 0x18u, -1, 0, 2u, 1, 6);
  mb_sp_present_note(&p, 12, 4, 1, 0x18u, -1, 0, 3u, 2, 7);
  assert(mb_sp_present_take(&p, out) == 1);
  assert(out[0] == 3.0 && out[1] == 0.0 && out[2] == 0.0 && out[3] == 3.0 && out[4] == 2.0 && out[5] == 7.0);

  // a span whose hits come first, then a miss: the miss
  mb_sp_present_note(&p, 13, 4, 1, 0x18u, -1, 0, 4u, 1, 8);
  mb_sp_present_note(&p, 13, 5, 6, 2u, 3, 1, 4u, 1, 8);
  assert(mb_sp_present_take(&p, out) == 1);
  assert(out[0] == 1.0 && out[1] == 1.0 && out[2] == 6.0 && out[3] == 2.0 && out[4] == 3.0 && out[5] == 1.0);

  // the counts wrapping round uint32: still the frames drawn since
  p.seen_hits = 0xffffffffu;
  mb_sp_present_note(&p, 1, 5, 0, 0u, 2, 2, 0u, 2, 2);
  assert(mb_sp_present_take(&p, out) == 1);
  assert(out[0] == 2.0 && out[1] == 0.0);

  // the log's own span beside present_sample's, both noted from the same counts (android_host.c's surface_part line):
  // a miss said at once; the first hit said at once, its own span alone (never the miss before it, already said);
  // hits alone 5 s later said as hits (reason 0); a reset, then 1 hit: said at once, never wrapped round uint32
  {
    MBSpPresent pres = {0};
    MBSpLog lg = {0};
    double lo[6];
    const int64_t s = 1000000000LL;
#define NOTE(h, m, r, sb, a, sh, hs, ha, hsh)                     \
  do {                                                          \
    mb_sp_present_note(&pres, h, m, r, sb, a, sh, hs, ha, hsh); \
    mb_sp_present_note(&lg.span, h, m, r, sb, a, sh, hs, ha, hsh); \
  } while (0)
    NOTE(0, 1, 1, 0x18u, -1, 0, 0u, 0, 0);
    assert(mb_sp_log_due(&lg, 10 * s, lo) == 1);
    assert(lo[0] == 0.0 && lo[1] == 1.0 && lo[2] == 1.0 && lo[3] == 24.0 && lo[4] == -1.0 && lo[5] == 0.0);
    // (a hit 1 s later, the first: said at once, the hit's own, not the miss's)
    NOTE(1, 1, 1, 0x18u, -1, 0, 2u, 1, 1);
    assert(mb_sp_log_due(&lg, 11 * s, lo) == 1);
    assert(lo[0] == 1.0 && lo[1] == 0.0 && lo[2] == 0.0 && lo[3] == 2.0 && lo[4] == 1.0 && lo[5] == 1.0);
    // (hits before 5 s: kept, not said)
    NOTE(3, 1, 1, 0x18u, -1, 0, 3u, 1, 3);
    assert(mb_sp_log_due(&lg, 14 * s, lo) == 0);
    // (5 s on: the span's hits alone, reason 0, never the old miss)
    NOTE(4, 1, 1, 0x18u, -1, 0, 4u, 2, 4);
    assert(mb_sp_log_due(&lg, 16 * s, lo) == 1);
    assert(lo[0] == 3.0 && lo[1] == 0.0 && lo[2] == 0.0 && lo[3] == 4.0 && lo[4] == 2.0 && lo[5] == 4.0);
    // (present_sample's span its own: everything since it was last taken, the miss kept over the hits after it)
    assert(mb_sp_present_take(&pres, out) == 1);
    assert(out[0] == 4.0 && out[1] == 1.0 && out[2] == 1.0 && out[3] == 24.0);
    // (nothing new: nothing due)
    NOTE(4, 1, 1, 0x18u, -1, 0, 4u, 2, 4);
    assert(mb_sp_log_due(&lg, 16 * s + 1, lo) == 0);
    // (a miss 1 s after the last said: kept, not yet due; then sp_diag reset: the log lets it go, nothing left to say;
    // present_sample's span still says it, taken as before)
    NOTE(4, 2, 1, 0x18u, -1, 0, 4u, 2, 4);
    assert(mb_sp_log_due(&lg, 17 * s, lo) == 0);
    mb_sp_present_reset_seen(&pres);
    mb_sp_log_reset(&lg);
    assert(mb_sp_log_due(&lg, 17 * s + 1, lo) == 0);
    assert(mb_sp_present_take(&pres, out) == 1 && out[1] == 1.0);
    // (then 1 hit: said at once as 1 hit alone, not 2^32 - 3, nor the miss from before the reset)
    NOTE(1, 0, 0, 0u, 0, 0, 5u, 1, 1);
    assert(mb_sp_log_due(&lg, 17 * s + 2, lo) == 1);
    assert(lo[0] == 1.0 && lo[1] == 0.0 && lo[2] == 0.0 && lo[3] == 5.0 && lo[4] == 1.0 && lo[5] == 1.0);
    assert(mb_sp_present_take(&pres, out) == 1);
    assert(out[0] == 1.0 && out[1] == 0.0 && out[2] == 0.0 && out[3] == 5.0);
#undef NOTE
  }

  printf("android_sp_present_test: all passed\n");
  return 0;
}
