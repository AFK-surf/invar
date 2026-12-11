// Pure-C unit test for `update_fade.h` (update restart whole-window fade policy, easing, and Win32 style).
#include <assert.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>

#include "update_fade.h"

static void check_near(double got, double want, double eps) {
  double d = got - want;
  if (d < 0.0) d = -d;
  assert(d <= eps);
}

int main(void) {
  // 1. Policy guards: only runs when every exclusion flag is 0.
  assert(mb_update_fade_should_run(0, 0, 0, 0, 0, 0) == 1);
  assert(mb_update_fade_should_run(1, 0, 0, 0, 0, 0) == 0);  // reduced_motion
  assert(mb_update_fade_should_run(0, 1, 0, 0, 0, 0) == 0);  // scripted
  assert(mb_update_fade_should_run(0, 0, 1, 0, 0, 0) == 0);  // bench
  assert(mb_update_fade_should_run(0, 0, 0, 1, 0, 0) == 0);  // fullscreen
  assert(mb_update_fade_should_run(0, 0, 0, 0, 1, 0) == 0);  // embedded
  assert(mb_update_fade_should_run(0, 0, 0, 0, 0, 1) == 0);  // child_window

  // 2. Updater relaunch detection via STILLFAIL_UPDATER_NONCE.
  assert(mb_update_fade_is_relaunch(NULL) == 0);
  assert(mb_update_fade_is_relaunch("") == 0);
  assert(mb_update_fade_is_relaunch("nonce-42") == 1);

  // 3. Completion predicate (including zero/negative/NaN fail-closed safety).
  assert(mb_update_fade_done(0.0, 200.0) == 0);
  assert(mb_update_fade_done(199.9, 200.0) == 0);
  assert(mb_update_fade_done(200.0, 200.0) == 1);
  assert(mb_update_fade_done(250.0, 200.0) == 1);
  assert(mb_update_fade_done(0.0, 0.0) == 1);
  assert(mb_update_fade_done(-5.0, -1.0) == 1);
  assert(mb_update_fade_done(NAN, 200.0) == 1);
  assert(mb_update_fade_done(10.0, NAN) == 1);

  // 4. Fade-out curve: endpoints, midpoint symmetry, monotonic decrease, clamping.
  check_near(mb_update_fade_alpha(0, -10.0, 200.0), 1.0, 1e-9);
  check_near(mb_update_fade_alpha(0, 0.0, 200.0), 1.0, 1e-9);
  check_near(mb_update_fade_alpha(0, 100.0, 200.0), 0.5, 1e-9);
  check_near(mb_update_fade_alpha(0, 200.0, 200.0), 0.0, 1e-9);
  check_near(mb_update_fade_alpha(0, 300.0, 200.0), 0.0, 1e-9);
  double prev = 1.0;
  for (int ms = 1; ms <= 200; ms++) {
    double a = mb_update_fade_alpha(0, (double)ms, 200.0);
    assert(a <= prev + 1e-12 && a >= 0.0 && a <= 1.0);
    prev = a;
  }

  // 5. Fade-in curve: endpoints, ease-out concavity (faster start), monotonic increase, clamping.
  check_near(mb_update_fade_alpha(1, -10.0, 260.0), 0.0, 1e-9);
  check_near(mb_update_fade_alpha(1, 0.0, 260.0), 0.0, 1e-9);
  check_near(mb_update_fade_alpha(1, 130.0, 260.0), 0.9375, 1e-9);
  check_near(mb_update_fade_alpha(1, 260.0, 260.0), 1.0, 1e-9);
  check_near(mb_update_fade_alpha(1, 400.0, 260.0), 1.0, 1e-9);
  prev = 0.0;
  for (int ms = 1; ms <= 260; ms++) {
    double a = mb_update_fade_alpha(1, (double)ms, 260.0);
    assert(a >= prev - 1e-12 && a >= 0.0 && a <= 1.0);
    prev = a;
  }

  // 6. Win32 GDI-redirected WS_EX_LAYERED ownership and preservation.
  int owned = 0;
  uint32_t ex = mb_update_fade_layered_ex_style(0u, 1, &owned, 0);
  assert(ex == MB_UPDATE_FADE_EX_LAYERED && owned == 1);
  // Leaving fade without another owner strips WS_EX_LAYERED.
  ex = mb_update_fade_layered_ex_style(ex, 0, &owned, 0);
  assert(ex == 0u && owned == 0);
  // If click-through also owns WS_EX_LAYERED, leaving fade preserves it.
  ex = mb_update_fade_layered_ex_style(0u, 1, &owned, 0);
  assert(ex == MB_UPDATE_FADE_EX_LAYERED && owned == 1);
  ex = mb_update_fade_layered_ex_style(ex, 0, &owned, 1);
  assert(ex == MB_UPDATE_FADE_EX_LAYERED && owned == 0);
  // Pre-existing WS_EX_LAYERED is never claimed or cleared.
  ex = mb_update_fade_layered_ex_style(MB_UPDATE_FADE_EX_LAYERED, 1, &owned, 0);
  assert(ex == MB_UPDATE_FADE_EX_LAYERED && owned == 0);
  ex = mb_update_fade_layered_ex_style(ex, 0, &owned, 0);
  assert(ex == MB_UPDATE_FADE_EX_LAYERED && owned == 0);

  printf("update_fade_test: ok\n");
  return 0;
}
