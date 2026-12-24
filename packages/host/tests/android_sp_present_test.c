// Unit tests for packages/host/native/android_sp_present.h (surface_part's frames for present_sample slots 53..92).
#include <assert.h>
#include <stdio.h>
#include "android_sp_present.h"

static void test_diag(void) {
  MBSpPresent p = {0};
  uint32_t by[11] = {0}, bits[17] = {0}, area[6] = {0};
  double out[6], reasons[10], diag[24];
  by[1] = bits[1] = bits[2] = 1;
  mb_sp_present_note_ex(&p, 0, 1, 1, 6, -1, 0, 0, 0, 0, by, bits, area, 7);
  assert(mb_sp_present_take_diag(&p, out, reasons, diag));
  assert(out[1] == 1 && reasons[0] == 1 && diag[1] == 1 && diag[2] == 1 && diag[23] == 7);
  by[1]++;
  bits[2]++;
  bits[16]++;
  by[4] = 10;
  area[0] = 4;
  area[1] = 6;
  for (int i = 0; i < 4; i++) area[i + 2] = i + 1;
  for (int i = 0; i < 2; i++)
    mb_sp_present_note_ex(&p, 0, 12, 4, 950, -1, 0, 0, 0, 0, by, bits, area, 0);
  assert(mb_sp_present_take_diag(&p, out, reasons, diag));
  assert(out[1] == 11 && reasons[0] == 1 && reasons[3] == 10 && diag[23] == 0);
  for (int i = 0; i < 17; i++) assert(diag[i] == (i == 2 || i == 16));
  for (int i = 0; i < 6; i++) assert(diag[17 + i] == area[i]);
  mb_sp_present_reset_seen(&p);
  mb_sp_present_note_ex(&p, 0, 12, 4, 950, -1, 0, 0, 0, 0, by, bits, area, 5);
  assert(mb_sp_present_take_diag(&p, out, reasons, diag));
  for (int i = 0; i < 17; i++) assert(diag[i] == bits[i]);
  for (int i = 0; i < 6; i++) assert(diag[17 + i] == area[i]);
  assert(diag[23] == 5 && !mb_sp_present_take_diag(&p, out, reasons, diag));
}

// the misses for a layer written and the hits showing one: what each gained since last taken, seen from 0 after a reset
static void test_layers(void) {
  MBSpPresent p = {0};
  double out[2];
  mb_sp_present_note_layers(&p, 2, 5);
  mb_sp_present_note_layers(&p, 3, 9);
  mb_sp_present_take_layers(&p, out);
  assert(out[0] == 3 && out[1] == 9);
  mb_sp_present_note_layers(&p, 4, 9);
  mb_sp_present_reset_seen(&p);
  mb_sp_present_note_layers(&p, 1, 2);
  mb_sp_present_take_layers(&p, out);
  assert(out[0] == 2 && out[1] == 2);
  mb_sp_present_take_layers(&p, out);
  assert(out[0] == 0 && out[1] == 0);
}

// the first frames after the surface came back: 3 lines once armed, causes said together, an arm mid-way starting anew
static void test_resume_log(void) {
  MBResumeLog r = {0};
  int seq = 0;
  unsigned cause = 0;
  // never armed: nothing said
  assert(!mb_resume_log_step(&r, &seq, &cause));
  assert(seq == 0 && cause == 0);

  // armed by each of a surface's comings back before any frame: their causes said together, 3 frames exactly
  mb_resume_log_arm(&r, MB_RESUME_SURFACE_CREATED);
  mb_resume_log_arm(&r, MB_RESUME_TRIM);
  mb_resume_log_arm(&r, MB_RESUME_RESIZE);
  for (int i = 1; i <= 3; i++) {
    assert(mb_resume_log_step(&r, &seq, &cause));
    assert(seq == i && cause == 0x7u);
  }
  assert(r.cause == 0);
  seq = 99;
  cause = 99;
  assert(!mb_resume_log_step(&r, &seq, &cause));
  assert(seq == 99 && cause == 99);
  assert(!mb_resume_log_step(&r, NULL, NULL));

  // armed again after one frame said: the 3 begin anew from 1, the new cause beside the old
  mb_resume_log_arm(&r, MB_RESUME_SURFACE_CREATED);
  assert(mb_resume_log_step(&r, &seq, &cause));
  assert(seq == 1 && cause == MB_RESUME_SURFACE_CREATED);
  mb_resume_log_arm(&r, MB_RESUME_RESIZE);
  for (int i = 1; i <= 3; i++) {
    assert(mb_resume_log_step(&r, &seq, &cause));
    assert(seq == i && cause == (MB_RESUME_SURFACE_CREATED | MB_RESUME_RESIZE));
  }
  assert(!mb_resume_log_step(&r, &seq, &cause));

  // the next arm after the 3 said: its own cause alone
  mb_resume_log_arm(&r, MB_RESUME_TRIM);
  assert(mb_resume_log_step(&r, NULL, &cause) && cause == MB_RESUME_TRIM);
}

// two GL threads' own logs (android_host.c's resume_log is _Thread_local: MainActivity's and an OverActivity's views),
// armed and stepped in turn: neither's count nor causes reach the other
static void test_resume_log_two_views(void) {
  MBResumeLog main_view = {0}, over_view = {0};
  int seq = 0;
  unsigned cause = 0;
  mb_resume_log_arm(&main_view, MB_RESUME_SURFACE_CREATED);
  assert(!mb_resume_log_step(&over_view, &seq, &cause));
  assert(mb_resume_log_step(&main_view, &seq, &cause) && seq == 1 && cause == MB_RESUME_SURFACE_CREATED);
  mb_resume_log_arm(&over_view, MB_RESUME_RESIZE);
  assert(mb_resume_log_step(&over_view, &seq, &cause) && seq == 1 && cause == MB_RESUME_RESIZE);
  assert(mb_resume_log_step(&main_view, &seq, &cause) && seq == 2 && cause == MB_RESUME_SURFACE_CREATED);
  mb_resume_log_arm(&main_view, MB_RESUME_TRIM);
  assert(mb_resume_log_step(&over_view, &seq, &cause) && seq == 2 && cause == MB_RESUME_RESIZE);
  for (int i = 1; i <= 3; i++) {
    assert(mb_resume_log_step(&main_view, &seq, &cause));
    assert(seq == i && cause == (MB_RESUME_SURFACE_CREATED | MB_RESUME_TRIM));
  }
  assert(!mb_resume_log_step(&main_view, &seq, &cause));
  assert(mb_resume_log_step(&over_view, &seq, &cause) && seq == 3 && cause == MB_RESUME_RESIZE);
  assert(!mb_resume_log_step(&over_view, &seq, &cause));
  assert(main_view.cause == 0 && over_view.cause == 0);
}

int main(void) {
  test_layers();
  test_diag();
  test_resume_log();
  test_resume_log_two_views();
  MBSpPresent p = {0};
  double out[6];

  // nothing drawn: nothing to take
  assert(mb_sp_present_take(&p, out) == 0);

  // 1 hit, taken: 1, the hit's sub, age and shown
  mb_sp_present_note(&p, 1, 0, 0, 0u, 0, 0, 3u, 2, 2, NULL);
  assert(mb_sp_present_take(&p, out) == 1);
  assert(out[0] == 1.0 && out[1] == 0.0 && out[2] == 0.0 && out[3] == 3.0 && out[4] == 2.0 && out[5] == 2.0);
  // the same counts again (a frame that drew none of its own): nothing new
  mb_sp_present_note(&p, 1, 0, 0, 0u, 0, 0, 3u, 2, 2, NULL);
  assert(mb_sp_present_take(&p, out) == 0);

  // the counts reset (a benchmark beginning), then 1 hit: 1, never 0 though the count reads 1 as before
  mb_sp_present_reset_seen(&p);
  mb_sp_present_note(&p, 1, 0, 0, 0u, 0, 0, 5u, 1, 3, NULL);
  assert(mb_sp_present_take(&p, out) == 1);
  assert(out[0] == 1.0 && out[1] == 0.0 && out[3] == 5.0 && out[4] == 1.0 && out[5] == 3.0);

  // hits and misses summed over several frames, the last miss's reason kept; a full uint32 sub exactly
  mb_sp_present_note(&p, 3, 1, 4, 0xc0000000u, -1, 0, 1u, 1, 1, NULL);
  mb_sp_present_note(&p, 4, 3, 9, 0xffffffffu, -1, 1, 1u, 1, 1, NULL);
  assert(mb_sp_present_take(&p, out) == 1);
  assert(out[0] == 3.0 && out[1] == 3.0 && out[2] == 9.0 && out[3] == 4294967295.0 && out[4] == -1.0 && out[5] == 1.0);

  // a miss, then hits alone in the same span: the miss kept (sp_diag's last_* still the miss's, the hit's apart)
  mb_sp_present_note(&p, 4, 4, 1, 0x18u, -1, 0, 1u, 1, 1, NULL);
  mb_sp_present_note(&p, 6, 4, 1, 0x18u, -1, 0, 2u, 1, 4, NULL);
  mb_sp_present_note(&p, 9, 4, 1, 0x18u, -1, 0, 7u, 2, 5, NULL);
  assert(mb_sp_present_take(&p, out) == 1);
  assert(out[0] == 5.0 && out[1] == 1.0 && out[2] == 1.0 && out[3] == 24.0 && out[4] == -1.0 && out[5] == 0.0);

  // the next span hits alone: MB_SP_HIT (0) and the last hit's, never the miss of a span already taken
  mb_sp_present_note(&p, 10, 4, 1, 0x18u, -1, 0, 2u, 1, 6, NULL);
  mb_sp_present_note(&p, 12, 4, 1, 0x18u, -1, 0, 3u, 2, 7, NULL);
  assert(mb_sp_present_take(&p, out) == 1);
  assert(out[0] == 3.0 && out[1] == 0.0 && out[2] == 0.0 && out[3] == 3.0 && out[4] == 2.0 && out[5] == 7.0);

  // a span whose hits come first, then a miss: the miss
  mb_sp_present_note(&p, 13, 4, 1, 0x18u, -1, 0, 4u, 1, 8, NULL);
  mb_sp_present_note(&p, 13, 5, 6, 2u, 3, 1, 4u, 1, 8, NULL);
  assert(mb_sp_present_take(&p, out) == 1);
  assert(out[0] == 1.0 && out[1] == 1.0 && out[2] == 6.0 && out[3] == 2.0 && out[4] == 3.0 && out[5] == 1.0);

  // the counts wrapping round uint32: still the frames drawn since
  p.seen_hits = 0xffffffffu;
  mb_sp_present_note(&p, 1, 5, 0, 0u, 2, 2, 0u, 2, 2, NULL);
  assert(mb_sp_present_take(&p, out) == 1);
  assert(out[0] == 2.0 && out[1] == 0.0);

  // the log's own span beside present_sample's, both noted from the same counts (android_host.c's surface_part line):
  // a miss said at once; the first hit said at once, its own span alone (never the miss before it, already said);
  // hits alone 5 s later said as hits (reason 0); a reset, then 1 hit: said at once, never wrapped round uint32
  {
    MBSpPresent pres = {0};
    MBSpLog lg = {0};
    double lo[8];
    const int64_t s = 1000000000LL;
#define NOTE(h, m, r, sb, a, sh, hs, ha, hsh)                     \
  do {                                                          \
    mb_sp_present_note(&pres, h, m, r, sb, a, sh, hs, ha, hsh, NULL); \
    mb_sp_present_note(&lg.span, h, m, r, sb, a, sh, hs, ha, hsh, NULL); \
  } while (0)
    NOTE(0, 1, 1, 0x18u, -1, 0, 0u, 0, 0);
    assert(mb_sp_log_due(&lg, 10 * s, 2, 1, lo) == 1);
    assert(lo[6] == 2 && lo[7] == 1);
    assert(lo[0] == 0.0 && lo[1] == 1.0 && lo[2] == 1.0 && lo[3] == 24.0 && lo[4] == -1.0 && lo[5] == 0.0);
    // (a hit 1 s later, the first: said at once, the hit's own, not the miss's)
    NOTE(1, 1, 1, 0x18u, -1, 0, 2u, 1, 1);
    assert(mb_sp_log_due(&lg, 11 * s, 2, 3, lo) == 1);
    assert(lo[6] == 0 && lo[7] == 2);
    assert(lo[0] == 1.0 && lo[1] == 0.0 && lo[2] == 0.0 && lo[3] == 2.0 && lo[4] == 1.0 && lo[5] == 1.0);
    // (hits before 5 s: kept, not said)
    NOTE(3, 1, 1, 0x18u, -1, 0, 3u, 1, 3);
    assert(mb_sp_log_due(&lg, 14 * s, 4, 4, lo) == 0);
    // (5 s on: the span's hits alone, reason 0, never the old miss)
    NOTE(4, 1, 1, 0x18u, -1, 0, 4u, 2, 4);
    assert(mb_sp_log_due(&lg, 16 * s, 7, 5, lo) == 1);
    assert(lo[6] == 5 && lo[7] == 2);
    assert(lo[0] == 3.0 && lo[1] == 0.0 && lo[2] == 0.0 && lo[3] == 4.0 && lo[4] == 2.0 && lo[5] == 4.0);
    // (present_sample's span its own: everything since it was last taken, the miss kept over the hits after it)
    assert(mb_sp_present_take(&pres, out) == 1);
    assert(out[0] == 4.0 && out[1] == 1.0 && out[2] == 1.0 && out[3] == 24.0);
    // (nothing new: nothing due)
    NOTE(4, 1, 1, 0x18u, -1, 0, 4u, 2, 4);
    assert(mb_sp_log_due(&lg, 16 * s + 1, 7, 5, lo) == 0);
    // (a miss 1 s after the last said: kept, not yet due; then sp_diag reset: the log lets it go, nothing left to say;
    // present_sample's span still says it, taken as before)
    NOTE(4, 2, 1, 0x18u, -1, 0, 4u, 2, 4);
    assert(mb_sp_log_due(&lg, 17 * s, 9, 7, lo) == 0);
    mb_sp_present_reset_seen(&pres);
    mb_sp_log_reset(&lg);
    assert(mb_sp_log_due(&lg, 17 * s + 1, 0, 0, lo) == 0);
    assert(mb_sp_present_take(&pres, out) == 1 && out[1] == 1.0);
    // (then 1 hit: said at once as 1 hit alone, not 2^32 - 3, nor the miss from before the reset)
    NOTE(1, 0, 0, 0u, 0, 0, 5u, 1, 1);
    assert(mb_sp_log_due(&lg, 17 * s + 2, 1, 2, lo) == 1);
    assert(lo[6] == 1 && lo[7] == 2);
    assert(lo[0] == 1.0 && lo[1] == 0.0 && lo[2] == 0.0 && lo[3] == 5.0 && lo[4] == 1.0 && lo[5] == 1.0);
    assert(mb_sp_present_take(&pres, out) == 1);
    assert(out[0] == 1.0 && out[1] == 0.0 && out[2] == 0.0 && out[3] == 5.0);
#undef NOTE
  }

  // the misses by reason (slots 59..68): what each of sp_diag's miss_by_reason gained since last seen, summed over the
  // span, reason r at r - 1
  {
    MBSpPresent q = {0};
    double o6[6], rs[10];
    uint32_t mbr[11] = {0};
    // (nothing drawn: nothing taken, `rs` left alone)
    for (int i = 0; i < 10; i++) rs[i] = -7.0;
    assert(mb_sp_present_take_ex(&q, o6, rs) == 0);
    for (int i = 0; i < 10; i++) assert(rs[i] == -7.0);
    // (frame 1: 2 precond, 1 union_area; frame 2: 1 more precond, 3 run_key, 1 hist_invalid: summed across frames)
    mbr[1] = 2;
    mbr[10] = 1;
    mb_sp_present_note(&q, 0, 3, 10, 1u, -1, 0, 0u, 0, 0, mbr);
    mbr[1] = 3;
    mbr[6] = 3;
    mbr[9] = 1;
    mb_sp_present_note(&q, 2, 8, 9, 0u, -1, 0, 1u, 1, 1, mbr);
    assert(mb_sp_present_take_ex(&q, o6, rs) == 1);
    assert(o6[0] == 2.0 && o6[1] == 8.0 && o6[2] == 9.0);
    assert(rs[0] == 3.0 && rs[1] == 0.0 && rs[2] == 0.0 && rs[3] == 0.0 && rs[4] == 0.0 && rs[5] == 3.0 &&
           rs[6] == 0.0 && rs[7] == 0.0 && rs[8] == 1.0 && rs[9] == 1.0);
    // (taken: never counted again; the same counts noted again add none)
    mb_sp_present_note(&q, 2, 8, 9, 0u, -1, 0, 1u, 1, 1, mbr);
    assert(mb_sp_present_take_ex(&q, o6, rs) == 0);
    // (a later span: only its own gains, each reason at its own index)
    mbr[2] = 1;
    mbr[3] = 1;
    mbr[4] = 1;
    mbr[5] = 1;
    mbr[7] = 2;
    mbr[8] = 1;
    mb_sp_present_note(&q, 2, 15, 8, 0u, 9, 0, 1u, 1, 1, mbr);
    assert(mb_sp_present_take_ex(&q, o6, rs) == 1);
    assert(o6[1] == 7.0);
    assert(rs[0] == 0.0 && rs[1] == 1.0 && rs[2] == 1.0 && rs[3] == 1.0 && rs[4] == 1.0 && rs[5] == 0.0 &&
           rs[6] == 2.0 && rs[7] == 1.0 && rs[8] == 0.0 && rs[9] == 0.0);
    // (a reason's count wrapping round uint32: still the misses since)
    q.seen_by_reason[6] = 0xfffffffeu;
    q.seen_misses = 0xfffffffeu;
    mbr[6] = 3;
    mb_sp_present_note(&q, 2, 3, 6, 0u, -1, 0, 1u, 1, 1, mbr);
    assert(mb_sp_present_take_ex(&q, o6, rs) == 1);
    assert(o6[1] == 5.0 && rs[5] == 5.0 && rs[0] == 0.0 && rs[9] == 0.0);
    // (sp_diag reset: seen from 0 again, the first miss after it 1, never 2^32 - n nor the counts from before)
    mb_sp_present_reset_seen(&q);
    for (int r = 0; r < 11; r++) assert(q.seen_by_reason[r] == 0);
    memset(mbr, 0, sizeof mbr);
    mbr[4] = 1;
    mb_sp_present_note(&q, 0, 1, 4, 0u, -1, 0, 0u, 0, 0, mbr);
    assert(mb_sp_present_take_ex(&q, o6, rs) == 1);
    assert(o6[1] == 1.0 && rs[3] == 1.0 && rs[0] == 0.0 && rs[5] == 0.0 && rs[9] == 0.0);
    // (a reason that gained without the totals (sp_diag read mid-update): still a span to take)
    mbr[4] = 2;
    mb_sp_present_note(&q, 0, 1, 4, 0u, -1, 0, 0u, 0, 0, mbr);
    assert(mb_sp_present_take_ex(&q, o6, rs) == 1);
    assert(o6[0] == 0.0 && o6[1] == 0.0 && rs[3] == 1.0);
    // (NULL: the reasons neither seen nor summed, the rest as before; a NULL `reasons_out` lets them go)
    mb_sp_present_note(&q, 0, 2, 4, 0u, -1, 0, 0u, 0, 0, NULL);
    assert(q.seen_by_reason[4] == 2);
    assert(mb_sp_present_take_ex(&q, o6, NULL) == 1 && o6[1] == 1.0);
    mbr[4] = 5;
    mb_sp_present_note(&q, 0, 5, 4, 0u, -1, 0, 0u, 0, 0, mbr);
    assert(mb_sp_present_take(&q, o6) == 1 && o6[1] == 3.0);
    for (int i = 0; i < 10; i++) assert(q.acc_by_reason[i] == 0.0);
    // (taken by the 2-argument take: let go of, never in the next span)
    mbr[1] = 1;
    mb_sp_present_note(&q, 0, 6, 1, 0u, -1, 0, 0u, 0, 0, mbr);
    assert(mb_sp_present_take_ex(&q, o6, rs) == 1);
    assert(rs[0] == 1.0 && rs[3] == 0.0);
  }

  // the log's span beside present_sample's, both noted with the misses by reason: each its own, the log's taken and
  // reset never touching present_sample's
  {
    MBSpPresent pres = {0};
    MBSpLog lg = {0};
    double lo[8], o6[6], rs[10];
    uint32_t mbr[11] = {0};
    mbr[2] = 1;
    mb_sp_present_note(&pres, 0, 1, 2, 0u, -1, 0, 0u, 0, 0, mbr);
    mb_sp_present_note(&lg.span, 0, 1, 2, 0u, -1, 0, 0u, 0, 0, mbr);
    assert(mb_sp_log_due(&lg, 1, 0, 0, lo) == 1);
    for (int i = 0; i < 10; i++) assert(lg.span.acc_by_reason[i] == 0.0);
    mbr[2] = 2;
    mb_sp_present_note(&pres, 0, 2, 2, 0u, -1, 0, 0u, 0, 0, mbr);
    mb_sp_present_note(&lg.span, 0, 2, 2, 0u, -1, 0, 0u, 0, 0, mbr);
    mb_sp_log_reset(&lg);
    for (int r = 0; r < 11; r++) assert(lg.span.seen_by_reason[r] == 0);
    assert(mb_sp_present_take_ex(&pres, o6, rs) == 1);
    assert(o6[1] == 2.0 && rs[1] == 2.0);
  }

  printf("android_sp_present_test: all passed\n");
  return 0;
}
