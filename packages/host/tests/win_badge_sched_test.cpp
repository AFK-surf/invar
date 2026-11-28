// Portable unit tests for packages/host/native/win_badge_sched.h.
// Verifies transient Shell SetOverlayIcon failure backoff retry (including clear n=0)
// and bounded termination after kMaxRetries on persistent failure.
#include <cstdint>
#include <cstdio>
#include <functional>
#include <vector>

#include "win_badge_sched.h"

static int failed = 0;
#define CHECK(c)                                                        \
  do {                                                                  \
    if (!(c)) {                                                         \
      std::printf("%s:%d: failed: %s\n", __FILE__, __LINE__, #c);       \
      failed = 1;                                                       \
    }                                                                   \
  } while (0)

struct FakeBadgeOps {
  using IconHandle = int;
  int next_icon = 1;
  int fail_remaining = 0;
  int set_calls = 0;
  int reset_calls = 0;
  int last_n = -1;
  bool last_had_icon = false;
  std::vector<int> destroyed;
  std::function<void()> on_set_overlay;

  bool is_window(uintptr_t hwnd) { return hwnd != 0; }
  IconHandle render_icon(int n, int px) {
    (void)n;
    (void)px;
    return next_icon++;
  }
  void destroy_icon(IconHandle icon) { destroyed.push_back(icon); }
  bool set_overlay(uintptr_t hwnd, IconHandle icon, const wchar_t *desc) {
    (void)hwnd;
    (void)desc;
    set_calls++;
    if (on_set_overlay) {
      auto cb = on_set_overlay;
      on_set_overlay = nullptr;
      cb();
    }
    if (fail_remaining > 0) {
      fail_remaining--;
      return false;
    }
    last_had_icon = (icon != 0);
    last_n = desc ? 1 : 0;
    return true;
  }
  void reset_taskbar() { reset_calls++; }
};

static void test_transient_failure_retry_and_clear(void) {
  mb::WinBadgeScheduler<FakeBadgeOps> sched;
  FakeBadgeOps ops;
  const uintptr_t h = 0x1001;

  // 1. Set badge n=5, fail once transiently -> backoff 50ms -> retry succeeds.
  CHECK(sched.on_taskbar_ready(h, 5, 16));
  ops.fail_remaining = 1;
  uint32_t wait1 = sched.drain(ops, 1000);
  CHECK(wait1 == 50);
  CHECK(ops.set_calls == 1);
  CHECK(ops.reset_calls == 1);

  // Before deadline (1020ms): no call yet, remaining 30ms.
  uint32_t wait2 = sched.drain(ops, 1020);
  CHECK(wait2 == 30);
  CHECK(ops.set_calls == 1);

  // At deadline (1050ms): retries and succeeds, no further wait.
  uint32_t wait3 = sched.drain(ops, 1050);
  CHECK(wait3 == UINT32_MAX);
  CHECK(ops.set_calls == 2);
  CHECK(ops.last_had_icon == true);

  // 2. Clear badge n=0, fail once transiently -> backoff 50ms -> retry clears overlay.
  CHECK(sched.on_set_badge(h, 0, 0));
  ops.fail_remaining = 1;
  uint32_t cwait1 = sched.drain(ops, 2000);
  CHECK(cwait1 == 50);
  CHECK(ops.set_calls == 3);
  CHECK(ops.reset_calls == 2);

  uint32_t cwait2 = sched.drain(ops, 2050);
  CHECK(cwait2 == UINT32_MAX);
  CHECK(ops.set_calls == 4);
  CHECK(ops.last_had_icon == false);
  CHECK(ops.last_n == 0);
}

static void test_persistent_failure_bounded_stop(void) {
  mb::WinBadgeScheduler<FakeBadgeOps> sched;
  FakeBadgeOps ops;
  const uintptr_t h = 0x2002;

  CHECK(sched.on_taskbar_ready(h, 3, 16));
  ops.fail_remaining = 100;  // Always fail.

  const uint32_t expected_waits[5] = {50, 100, 200, 400, 800};
  uint64_t now = 10000;
  for (int i = 0; i < 5; i++) {
    uint32_t w = sched.drain(ops, now);
    CHECK(w == expected_waits[i]);
    now += w;
  }
  // 6th attempt (initial + 5 retries) fails and stops retrying (returns UINT32_MAX).
  uint32_t final_w = sched.drain(ops, now);
  CHECK(final_w == UINT32_MAX);
  CHECK(ops.set_calls == 6);
  CHECK(ops.reset_calls == 6);

  // Subsequent drain does nothing (no infinite loop).
  CHECK(sched.drain(ops, now + 10000) == UINT32_MAX);
  CHECK(ops.set_calls == 6);
}

static void test_duplicate_set_badge_preserves_backoff(void) {
  mb::WinBadgeScheduler<FakeBadgeOps> sched;
  FakeBadgeOps ops;
  const uintptr_t h = 0x3003;

  CHECK(sched.on_taskbar_ready(h, 5, 16));
  ops.fail_remaining = 100;

  // Initial attempt at t=0 fails -> 50ms backoff.
  CHECK(sched.drain(ops, 0) == 50);
  CHECK(ops.set_calls == 1);

  // Repeated identical on_set_badge(h, 5, 16) every 10ms over 100ms must not bypass backoff:
  // only t=50 fires a retry (total 2 calls in [0, 100]).
  for (uint64_t t = 10; t <= 100; t += 10) {
    CHECK(!sched.on_set_badge(h, 5, 16));
    sched.drain(ops, t);
  }
  CHECK(ops.set_calls == 2);

  // Exhaust remaining retries (t=150, 350, 750, 1550 -> 4 more calls, total 6).
  uint64_t now = 150;
  for (;;) {
    uint32_t w = sched.drain(ops, now);
    if (w == UINT32_MAX) break;
    now += w;
  }
  CHECK(ops.set_calls == 6);

  // After kMaxRetries exhausted, repeated identical on_set_badge(h, 5, 16) triggers 0 extra attempts.
  for (int i = 0; i < 5; i++) {
    CHECK(!sched.on_set_badge(h, 5, 16));
    CHECK(sched.drain(ops, now + 10000 + (uint64_t)i * 10) == UINT32_MAX);
  }
  CHECK(ops.set_calls == 6);

  // Changing badge count to 6 resets retries and succeeds once Shell recovers.
  ops.fail_remaining = 0;
  CHECK(sched.on_set_badge(h, 6, 16));
  CHECK(sched.drain(ops, now + 20000) == UINT32_MAX);
  CHECK(ops.set_calls == 7);
  CHECK(ops.last_had_icon == true);

  // Taskbar rebuild also resets retries cleanly.
  ops.fail_remaining = 1;
  CHECK(sched.on_taskbar_ready(h, 6, 16));
  CHECK(sched.drain(ops, now + 30000) == 50);
  CHECK(sched.drain(ops, now + 30050) == UINT32_MAX);
  CHECK(ops.set_calls == 9);
}

static void test_in_flight_duplicate_and_distinct_set_badge(void) {
  mb::WinBadgeScheduler<FakeBadgeOps> sched;
  FakeBadgeOps ops;
  const uintptr_t h = 0x4004;

  // 1. Inject 10 identical on_set_badge(h, 5, 16) calls while set_overlay is in-flight and about to fail:
  //    must NOT re-enqueue or bypass backoff (only 1 set_overlay call, returns 50ms backoff).
  CHECK(sched.on_taskbar_ready(h, 5, 16));
  ops.fail_remaining = 1;
  ops.on_set_overlay = [&]() {
    for (int i = 0; i < 10; i++) {
      CHECK(!sched.on_set_badge(h, 5, 16));
    }
  };
  CHECK(sched.drain(ops, 0) == 50);
  CHECK(ops.set_calls == 1);

  // Retry at t=50 succeeds.
  CHECK(sched.drain(ops, 50) == UINT32_MAX);
  CHECK(ops.set_calls == 2);

  // 2. Inject a DISTINCT on_set_badge(h, 6, 16) while set_overlay(h, 7, 16) is in-flight:
  //    must enqueue and immediately follow up with the new badge value.
  CHECK(sched.on_set_badge(h, 7, 16));
  ops.fail_remaining = 0;
  ops.on_set_overlay = [&]() { CHECK(sched.on_set_badge(h, 6, 16)); };
  CHECK(sched.drain(ops, 100) == UINT32_MAX);
  CHECK(ops.set_calls == 4);
  CHECK(ops.last_had_icon == true);
}

int main(void) {
  test_transient_failure_retry_and_clear();
  test_persistent_failure_bounded_stop();
  test_duplicate_set_badge_preserves_backoff();
  test_in_flight_duplicate_and_distinct_set_badge();
  if (failed) return 1;
  std::printf("win_badge_sched: ok\n");
  return 0;
}
