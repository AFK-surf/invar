// Include once in the desktop host that dispatches MB_OUTSIDE_NOTICE. Only the dispatching thread can
// claim a tap. A nested tap gets its own chance, even when the outer one has already been claimed.
#pragma once
#include <stdint.h>

static uint64_t notice_front_seq;  // advanced by an explicit front or a successful claim
static uint64_t notice_claim_seq;
#ifdef _MSC_VER
static __declspec(thread) int notice_claimable;
#else
static _Thread_local int notice_claimable;
#endif

typedef struct {
  uint64_t fronts;
  int was_claimable;
} mb_notice_scope;

// Only an actual front in a nested callback counts for the enclosing tap. Subtract claims to count fronts.
static inline mb_notice_scope mb_notice_begin(void) {
  mb_notice_scope scope = {notice_front_seq - notice_claim_seq, notice_claimable};
  notice_claimable = 1;
  return scope;
}

static inline int mb_notice_claim(void) {
  if (!notice_claimable) return 0;
  notice_claimable = 0;
  notice_front_seq++;
  notice_claim_seq++;
  return 1;
}

// Whether the host still owes this tap its default action.
static inline int mb_notice_end(mb_notice_scope scope) {
  int bring = notice_claimable && notice_front_seq - notice_claim_seq == scope.fronts;
  notice_claimable = scope.was_claimable;
  return bring;
}
