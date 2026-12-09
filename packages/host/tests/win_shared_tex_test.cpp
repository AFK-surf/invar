// Portable unit tests for `packages/host/native/win_shared_tex.h`.
// Runs cleanly on macOS, Linux, and Windows with ASan/UBSan or MSVC /WX.
#include <stdio.h>
#include <stdlib.h>

#include "win_shared_tex.h"

static int g_checks = 0;
static int g_failed = 0;

#define CHECK(cond)                                                          \
  do {                                                                       \
    g_checks++;                                                              \
    if (!(cond)) {                                                           \
      fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);        \
      g_failed++;                                                            \
    }                                                                        \
  } while (0)

int main(void) {
  MbWinSharedTexRing r;
  mb_win_shared_tex_init(&r);
  CHECK(mb_win_shared_tex_in_flight(&r) == 0);

  // Invalid dimensions fail closed.
  int need = 99;
  CHECK(mb_win_shared_tex_pick_slot(&r, 0, 100, &need) == -1);
  CHECK(mb_win_shared_tex_pick_slot(&r, 100, -1, &need) == -1);

  // Fill all 3 slots at 360x900.
  int s0 = mb_win_shared_tex_pick_slot(&r, 360, 900, &need);
  CHECK(s0 == 0 && need == 1);
  uint64_t g0 = mb_win_shared_tex_alloc_done(&r, s0, 360, 900);
  CHECK(g0 == 1);
  uint64_t f0 = mb_win_shared_tex_commit(&r, s0);
  CHECK(f0 == 1 && mb_win_shared_tex_in_flight(&r) == 1);

  int s1 = mb_win_shared_tex_pick_slot(&r, 360, 900, &need);
  CHECK(s1 == 1 && need == 1);
  uint64_t g1 = mb_win_shared_tex_alloc_done(&r, s1, 360, 900);
  CHECK(g1 == 2);
  uint64_t f1 = mb_win_shared_tex_commit(&r, s1);
  CHECK(f1 == 2 && mb_win_shared_tex_in_flight(&r) == 2);

  int s2 = mb_win_shared_tex_pick_slot(&r, 360, 900, &need);
  CHECK(s2 == 2 && need == 1);
  uint64_t g2 = mb_win_shared_tex_alloc_done(&r, s2, 360, 900);
  CHECK(g2 == 3);
  uint64_t f2 = mb_win_shared_tex_commit(&r, s2);
  CHECK(f2 == 3 && mb_win_shared_tex_in_flight(&r) == 3);

  // All 3 slots in flight -> fail-open backpressure (-1), never overwrites live slot.
  CHECK(mb_win_shared_tex_pick_slot(&r, 360, 900, &need) == -1);

  // Release with wrong gen or wrong serial is ignored.
  CHECK(mb_win_shared_tex_release(&r, s0, 999, f0) == 0);
  CHECK(mb_win_shared_tex_release(&r, s0, g0, 999) == 0);
  CHECK(mb_win_shared_tex_release(&r, s0, 0, f0) == 0);
  CHECK(mb_win_shared_tex_release(&r, s0, g0, 0) == 0);
  CHECK(mb_win_shared_tex_release(&r, -1, g0, f0) == 0);
  CHECK(mb_win_shared_tex_release(&r, 3, g0, f0) == 0);
  CHECK(mb_win_shared_tex_in_flight(&r) == 3);

  // Release slot 0 -> same-size reuse requires no reallocation (`need == 0`)
  // and receives a strictly new `frame_serial` so stale duplicate release of
  // `f0` can NEVER unlock the newer frame `f3` even though `(slot, gen)` match!
  CHECK(mb_win_shared_tex_release(&r, s0, g0, f0) == 1);
  CHECK(mb_win_shared_tex_release(&r, s0, g0, f0) == 0);  // duplicate release ignored
  CHECK(mb_win_shared_tex_in_flight(&r) == 2);

  int s3 = mb_win_shared_tex_pick_slot(&r, 360, 900, &need);
  CHECK(s3 == 0 && need == 0);
  uint64_t f3 = mb_win_shared_tex_commit(&r, s3);
  CHECK(f3 == 4 && mb_win_shared_tex_in_flight(&r) == 3);
  // Stale release for prior delivery `(s0, g0, f0)` MUST NOT unlock active `f3`!
  CHECK(mb_win_shared_tex_release(&r, s0, g0, f0) == 0);
  CHECK(mb_win_shared_tex_in_flight(&r) == 3);
  CHECK(mb_win_shared_tex_release(&r, s3, g0, f3) == 1);
  CHECK(mb_win_shared_tex_in_flight(&r) == 2);

  // Exclude-mask skips a busy/timed-out idle slot and picks another idle slot.
  CHECK(mb_win_shared_tex_release(&r, s1, g1, f1) == 1);
  int s_ex = mb_win_shared_tex_pick_slot_excluding(&r, 360, 900, (1u << 0), &need);
  CHECK(s_ex == 1 && need == 0);
  CHECK(mb_win_shared_tex_pick_slot_excluding(&r, 360, 900, (1u << 0) | (1u << 1), &need) == -1);

  // Release slot 2, resize to 420x900 -> picks idle slot and requests realloc (`need == 1`).
  CHECK(mb_win_shared_tex_release(&r, s2, g2, f2) == 1);
  int sr = mb_win_shared_tex_pick_slot(&r, 420, 900, &need);
  CHECK(sr >= 0 && need == 1);
  uint64_t gr = mb_win_shared_tex_alloc_done(&r, sr, 420, 900);
  CHECK(gr == 4);
  uint64_t fr = mb_win_shared_tex_commit(&r, sr);
  CHECK(fr == 5);

  // Allocation failure leaves slot cleanly empty and idle.
  int sf = mb_win_shared_tex_pick_slot(&r, 420, 900, &need);
  CHECK(sf >= 0 && sf != sr && need == 1);
  mb_win_shared_tex_alloc_failed(&r, sf);
  CHECK(r.slots[sf].gen == 0 && r.slots[sf].in_use == 0);

  // TDR / teardown reset clears slots while keeping monotonic `next_gen` and `next_serial`.
  mb_win_shared_tex_reset_slots(&r);
  CHECK(mb_win_shared_tex_in_flight(&r) == 0);
  CHECK(r.next_gen == 5);
  CHECK(r.next_serial == 5);
  int st = mb_win_shared_tex_pick_slot(&r, 420, 900, &need);
  CHECK(st == 0 && need == 1);
  uint64_t gt = mb_win_shared_tex_alloc_done(&r, st, 420, 900);
  CHECK(gt == 5);
  uint64_t ft = mb_win_shared_tex_commit(&r, st);
  CHECK(ft == 6);
  // Stale release from pre-TDR `(sr, gr, fr)` cannot unlock post-TDR slot!
  CHECK(mb_win_shared_tex_release(&r, st, g0, f0) == 0);
  CHECK(mb_win_shared_tex_release(&r, st, gr, fr) == 0);
  CHECK(mb_win_shared_tex_in_flight(&r) == 1);
  CHECK(mb_win_shared_tex_release(&r, st, gt, ft) == 1);
  CHECK(mb_win_shared_tex_in_flight(&r) == 0);

  // Re-opening a surface on the same wid using `init_from` preserves monotonic tokens.
  uint64_t saved_gen = r.next_gen;
  uint64_t saved_serial = r.next_serial;
  mb_win_shared_tex_init_from(&r, saved_gen, saved_serial);
  int s_re = mb_win_shared_tex_pick_slot(&r, 360, 900, &need);
  CHECK(s_re == 0 && need == 1);
  uint64_t g_re = mb_win_shared_tex_alloc_done(&r, s_re, 360, 900);
  uint64_t f_re = mb_win_shared_tex_commit(&r, s_re);
  CHECK(g_re > gt && f_re > ft);
  CHECK(mb_win_shared_tex_release(&r, s_re, gt, ft) == 0);
  CHECK(mb_win_shared_tex_release(&r, s_re, g_re, f_re) == 1);

  if (g_failed) {
    fprintf(stderr, "win_shared_tex_test: FAILED (%d/%d)\n", g_failed, g_checks);
    return 1;
  }
  printf("win_shared_tex_test: PASS checks=%d\n", g_checks);
  return 0;
}
