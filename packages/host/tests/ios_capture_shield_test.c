// Pure-C unit tests for ios_capture_shield.h (iOS QA1838 capture-exclusion
// privacy overlay lifecycle and lock-free off-main-thread coalescing).
//   cc -std=c11 -Wall -Wextra -Werror -O2 -pthread -Ipackages/host/native \
//     packages/host/tests/ios_capture_shield_test.c \
//     -o target/ios_capture_shield_test && target/ios_capture_shield_test
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#include "ios_capture_shield.h"

static int failed;
#define CHECK(c, ...)                                                   \
  do {                                                                  \
    if (!(c)) {                                                         \
      failed++;                                                         \
      fprintf(stderr, "%s:%d: failed: %s: ", __FILE__, __LINE__, #c);   \
      fprintf(stderr, __VA_ARGS__);                                     \
      fprintf(stderr, "\n");                                            \
    }                                                                   \
  } while (0)

static void test_valid_wid(void) {
  CHECK(mb_ios_capture_shield_valid_wid(0) == 1, "wid 0 is valid");
  CHECK(mb_ios_capture_shield_valid_wid(-1) == 0, "negative wid is invalid");
  CHECK(mb_ios_capture_shield_valid_wid(1) == 0, "positive wid is invalid");
  CHECK(mb_ios_capture_shield_valid_wid(99) == 0, "unknown wid is invalid");
}

static void test_foreground_toggles_never_cover_active_window(void) {
  MBIosCaptureShieldState st = MB_IOS_CAPTURE_SHIELD_STATE_INIT;
  CHECK(mb_ios_capture_shield_connect(&st, 1, 0) == MB_IOS_SHIELD_NONE, "connect active, desired=0");
  CHECK(mb_ios_capture_shield_set_desired(&st, 1) == MB_IOS_SHIELD_NONE, "enable in foreground stays uncovered");
  CHECK(st.shown == 0, "not shown while active");
  CHECK(mb_ios_capture_shield_set_desired(&st, 0) == MB_IOS_SHIELD_NONE, "disable in foreground is no-op");
  CHECK(st.shown == 0, "still not shown");
}

static void test_resign_background_become_active(void) {
  MBIosCaptureShieldState st = MB_IOS_CAPTURE_SHIELD_STATE_INIT;
  CHECK(mb_ios_capture_shield_connect(&st, 1, 0) == MB_IOS_SHIELD_NONE, "connect active");
  CHECK(mb_ios_capture_shield_set_desired(&st, 1) == MB_IOS_SHIELD_NONE, "enable exclusion");
  CHECK(mb_ios_capture_shield_resign_active(&st, 1) == MB_IOS_SHIELD_SHOW, "resign shows shield");
  CHECK(st.shown == 1 && st.active == 0, "shield shown on resign");
  // Entering background after resign is idempotent.
  CHECK(mb_ios_capture_shield_enter_background(&st, 1) == MB_IOS_SHIELD_NONE, "background after resign is no-op");
  CHECK(st.shown == 1, "shield remains shown in background");
  // Returning active removes shield immediately while preserving desired=1.
  CHECK(mb_ios_capture_shield_become_active(&st, 1) == MB_IOS_SHIELD_HIDE, "become active hides shield");
  CHECK(st.shown == 0 && st.active == 1, "shield cleared on become active");
  // Direct enter-background without prior resign also covers synchronously.
  CHECK(mb_ios_capture_shield_enter_background(&st, 1) == MB_IOS_SHIELD_SHOW, "direct background shows shield");
  CHECK(st.shown == 1 && st.active == 0, "shield shown on direct background");
  CHECK(mb_ios_capture_shield_become_active(&st, 1) == MB_IOS_SHIELD_HIDE, "become active hides again");
  CHECK(st.shown == 0, "shield cleared again");
}

static void test_hot_toggle_while_inactive_or_background(void) {
  MBIosCaptureShieldState st = MB_IOS_CAPTURE_SHIELD_STATE_INIT;
  CHECK(mb_ios_capture_shield_connect(&st, 1, 0) == MB_IOS_SHIELD_NONE, "connect active");
  CHECK(mb_ios_capture_shield_resign_active(&st, 0) == MB_IOS_SHIELD_NONE, "resign with desired=0 stays clear");
  CHECK(st.shown == 0, "not shown when desired=0");
  // Enable while inactive -> show immediately.
  CHECK(mb_ios_capture_shield_set_desired(&st, 1) == MB_IOS_SHIELD_SHOW, "enable while inactive shows shield");
  CHECK(st.shown == 1, "shield shown after hot enable");
  // Repeated enable is idempotent.
  CHECK(mb_ios_capture_shield_set_desired(&st, 1) == MB_IOS_SHIELD_NONE, "repeated enable is no-op");
  // Disable while inactive -> hide immediately.
  CHECK(mb_ios_capture_shield_set_desired(&st, 0) == MB_IOS_SHIELD_HIDE, "disable while inactive hides shield");
  CHECK(st.shown == 0, "shield cleared after hot disable");
  // Repeated disable is idempotent.
  CHECK(mb_ios_capture_shield_set_desired(&st, 0) == MB_IOS_SHIELD_NONE, "repeated disable is no-op");
  // Become active when already hidden is idempotent.
  CHECK(mb_ios_capture_shield_become_active(&st, 0) == MB_IOS_SHIELD_NONE, "become active after hot disable is no-op");
}

static void test_rapid_foreground_background_cycles(void) {
  MBIosCaptureShieldState st = MB_IOS_CAPTURE_SHIELD_STATE_INIT;
  CHECK(mb_ios_capture_shield_connect(&st, 1, 1) == MB_IOS_SHIELD_NONE, "connect active with desired=1");
  int shows = 0, hides = 0;
  for (int i = 0; i < 8; i++) {
    if (mb_ios_capture_shield_resign_active(&st, 1) == MB_IOS_SHIELD_SHOW) shows++;
    if (mb_ios_capture_shield_become_active(&st, 1) == MB_IOS_SHIELD_HIDE) hides++;
    if (mb_ios_capture_shield_resign_active(&st, 1) == MB_IOS_SHIELD_SHOW) shows++;
    CHECK(mb_ios_capture_shield_enter_background(&st, 1) == MB_IOS_SHIELD_NONE, "bg idempotent");
    if (mb_ios_capture_shield_become_active(&st, 1) == MB_IOS_SHIELD_HIDE) hides++;
  }
  CHECK(shows == 16 && hides == 16 && st.shown == 0 && st.active == 1,
        "balanced show/hide cycles (%d/%d)", shows, hides);
}

static void test_multi_scene_and_disconnect_lifecycle(void) {
  MBIosCaptureShieldState scene_a = MB_IOS_CAPTURE_SHIELD_STATE_INIT;
  MBIosCaptureShieldState scene_b = MB_IOS_CAPTURE_SHIELD_STATE_INIT;
  // Pre-connect desired=1: scene A connects active, scene B connects inactive (e.g. background launch).
  CHECK(mb_ios_capture_shield_connect(&scene_a, 1, 1) == MB_IOS_SHIELD_NONE, "scene A connects active");
  CHECK(mb_ios_capture_shield_connect(&scene_b, 0, 1) == MB_IOS_SHIELD_SHOW, "scene B connects inactive -> shielded");
  CHECK(scene_a.shown == 0 && scene_b.shown == 1, "independent scene shield states");

  // Global hot-toggle OFF clears only scene B; scene A stays unchanged.
  CHECK(mb_ios_capture_shield_set_desired(&scene_a, 0) == MB_IOS_SHIELD_NONE, "scene A unaffected");
  CHECK(mb_ios_capture_shield_set_desired(&scene_b, 0) == MB_IOS_SHIELD_HIDE, "scene B hides shield");
  CHECK(scene_a.shown == 0 && scene_b.shown == 0, "both scenes clear");

  // Global hot-toggle ON shields only inactive scene B.
  CHECK(mb_ios_capture_shield_set_desired(&scene_a, 1) == MB_IOS_SHIELD_NONE, "scene A still active");
  CHECK(mb_ios_capture_shield_set_desired(&scene_b, 1) == MB_IOS_SHIELD_SHOW, "scene B shields again");

  // Disconnect while shielded must hide and clear state; disconnect while active is no-op.
  CHECK(mb_ios_capture_shield_disconnect(&scene_b) == MB_IOS_SHIELD_HIDE, "disconnect shielded scene hides");
  CHECK(scene_b.connected == 0 && scene_b.shown == 0, "scene B fully cleared");
  CHECK(mb_ios_capture_shield_disconnect(&scene_b) == MB_IOS_SHIELD_NONE, "repeated disconnect is no-op");
  CHECK(mb_ios_capture_shield_disconnect(&scene_a) == MB_IOS_SHIELD_NONE, "disconnect unshielded scene is no-op");
  CHECK(scene_a.connected == 0 && scene_a.shown == 0, "scene A cleared");

  // Events on a disconnected scene never show a shield.
  CHECK(mb_ios_capture_shield_resign_active(&scene_b, 1) == MB_IOS_SHIELD_NONE, "resign while disconnected is no-op");
  CHECK(mb_ios_capture_shield_set_desired(&scene_b, 1) == MB_IOS_SHIELD_NONE, "desired while disconnected is no-op");

  // Reconnecting with desired=1 resumes normal behavior.
  CHECK(mb_ios_capture_shield_connect(&scene_b, 0, 1) == MB_IOS_SHIELD_SHOW, "reconnect inactive shows shield");
  CHECK(mb_ios_capture_shield_become_active(&scene_b, 1) == MB_IOS_SHIELD_HIDE, "become active hides");
}

static void test_off_main_burst_coalescing(void) {
  MBIosCaptureShieldHub hub = MB_IOS_CAPTURE_SHIELD_HUB_INIT;
  MBIosCaptureShieldState st = MB_IOS_CAPTURE_SHIELD_STATE_INIT;
  CHECK(mb_ios_capture_shield_connect(&st, 0, 0) == MB_IOS_SHIELD_NONE, "connect inactive, desired=0");

  // 8192 off-main toggles ending in 0 must coalesce into exactly 1 dispatch.
  int dispatches = 0;
  for (int i = 0; i < 8192; i++) {
    int32_t v = (i & 1) == 0 ? 1 : 0;  // last iteration (i=8191) writes 0
    if (mb_ios_capture_shield_hub_set_desired(&hub, v, 0)) dispatches++;
  }
  CHECK(dispatches == 1, "8192 off-main calls coalesced into 1 dispatch (got %d)", dispatches);
  int32_t d = mb_ios_capture_shield_hub_take_main_desired(&hub);
  CHECK(d == 0, "coalesced dispatch sees final desired=0");
  CHECK(mb_ios_capture_shield_set_desired(&st, d) == MB_IOS_SHIELD_NONE, "no stale shield shown");
  CHECK(st.shown == 0, "remains unshielded");

  // Next burst of 7001 off-main toggles ending in 1 must coalesce into 1 dispatch and show shield.
  dispatches = 0;
  for (int i = 0; i < 7001; i++) {
    int32_t v = (i & 1) == 0 ? 1 : 0;  // last iteration (i=7000) writes 1
    if (mb_ios_capture_shield_hub_set_desired(&hub, v, 0)) dispatches++;
  }
  CHECK(dispatches == 1, "7001 off-main calls coalesced into 1 dispatch (got %d)", dispatches);
  d = mb_ios_capture_shield_hub_take_main_desired(&hub);
  CHECK(d == 1, "coalesced dispatch sees final desired=1");
  CHECK(mb_ios_capture_shield_set_desired(&st, d) == MB_IOS_SHIELD_SHOW, "shield shown for final desired=1");
  CHECK(st.shown == 1, "shield shown");
}

static uint32_t prng_next(uint32_t *state) {
  uint32_t x = *state;
  if (x == 0) x = 0x9e3779b9u;
  x ^= x << 13;
  x ^= x >> 17;
  x ^= x << 5;
  *state = x;
  return x;
}

#define STRESS_WORKERS 4

typedef struct {
  int id;
  uint32_t seed;
} StressCallerArg;

static MBIosCaptureShieldHub g_stress_hub;
static _Atomic int32_t g_stress_queued;
static _Atomic int32_t g_stress_round;
static _Atomic int32_t g_stress_active_workers;
static _Atomic int32_t g_stress_calls[STRESS_WORKERS];
static _Atomic int32_t g_stress_left;
static _Atomic int32_t g_stress_total_blocks;

static void *stress_caller(void *arg) {
  StressCallerArg *a = (StressCallerArg *)arg;
  int32_t seen = 0;
  int spin = 0;
  for (;;) {
    int32_t cur = atomic_load(&g_stress_round);
    if (cur < 0) {
      atomic_fetch_sub(&g_stress_left, 1);
      break;
    }
    if (cur == seen) {
      if ((++spin & 63) == 0) sched_yield();
      continue;
    }
    spin = 0;
    seen = cur;
    if (a->id < atomic_load(&g_stress_active_workers)) {
      int32_t calls = atomic_load(&g_stress_calls[a->id]);
      for (int32_t i = 0; i < calls; i++) {
        int32_t v = (int32_t)(prng_next(&a->seed) & 1u);
        if (mb_ios_capture_shield_hub_set_desired(&g_stress_hub, v, 0)) {
          atomic_fetch_add(&g_stress_queued, 1);
          atomic_fetch_add_explicit(&g_stress_total_blocks, 1, memory_order_relaxed);
        }
        if ((prng_next(&a->seed) & 15u) == 0) sched_yield();
      }
      atomic_fetch_sub(&g_stress_left, 1);
    }
  }
  return NULL;
}

static void stress_apply_action(MBIosCaptureShieldAction act, int *shown, int *twice) {
  if (act == MB_IOS_SHIELD_SHOW) {
    if (*shown) (*twice)++;
    *shown = 1;
  } else if (act == MB_IOS_SHIELD_HIDE) {
    if (!*shown) (*twice)++;
    *shown = 0;
  }
}

static void test_concurrent_coalescing_no_lost_update(void) {
  int32_t rounds = 400;
  const char *env_rounds = getenv("INVAR_SHIELD_STRESS_ROUNDS");
  if (env_rounds && atoi(env_rounds) > 0) rounds = (int32_t)atoi(env_rounds);
  atomic_store(&g_stress_hub.desired, 0);
  atomic_store(&g_stress_hub.sync_scheduled, 0);
  atomic_store(&g_stress_queued, 0);
  atomic_store(&g_stress_round, 0);
  atomic_store(&g_stress_active_workers, 0);
  atomic_store(&g_stress_left, 0);
  atomic_store(&g_stress_total_blocks, 0);

  uint32_t seed = 1u;
  pthread_t threads[STRESS_WORKERS];
  StressCallerArg args[STRESS_WORKERS];
  int created = 0;
  int create_failed = 0;

  for (int i = 0; i < STRESS_WORKERS; i++) {
    args[i] = (StressCallerArg){
      .id = i,
      .seed = prng_next(&seed),
    };
    int rc = pthread_create(&threads[i], NULL, stress_caller, &args[i]);
    if (rc != 0) {
      CHECK(rc == 0, "spawn stress caller %d failed (rc=%d)", i, rc);
      create_failed = 1;
      break;
    }
    created++;
  }
  if (create_failed) {
    atomic_store(&g_stress_left, created);
    atomic_store(&g_stress_round, -1);
    for (int i = 0; i < created; i++) pthread_join(threads[i], NULL);
    return;
  }

  int bad = 0;
  int first_bad = -1;
  int twice = 0;

  for (int32_t r = 1; r <= rounds; r++) {
    MBIosCaptureShieldState st = MB_IOS_CAPTURE_SHIELD_STATE_INIT;
    int32_t n = 1 + (int32_t)(prng_next(&seed) % STRESS_WORKERS);
    int shown = 0;
    stress_apply_action(
        mb_ios_capture_shield_connect(
            &st, (int32_t)(prng_next(&seed) & 1u), mb_ios_capture_shield_hub_load_desired(&g_stress_hub)),
        &shown, &twice);

    for (int32_t i = 0; i < n; i++) {
      atomic_store(&g_stress_calls[i], 1 + (int32_t)(prng_next(&seed) % 5u));
    }
    atomic_store(&g_stress_active_workers, n);
    atomic_store(&g_stress_left, n);
    atomic_store(&g_stress_round, r);

    while (atomic_load(&g_stress_left) > 0 || atomic_load(&g_stress_queued) > 0) {
      if (atomic_load(&g_stress_queued) > 0) {
        atomic_fetch_sub(&g_stress_queued, 1);
        stress_apply_action(
            mb_ios_capture_shield_set_desired(&st, mb_ios_capture_shield_hub_take_main_desired(&g_stress_hub)),
            &shown, &twice);
      }
      switch (prng_next(&seed) % 12u) {
        case 0:
          stress_apply_action(
              mb_ios_capture_shield_resign_active(&st, mb_ios_capture_shield_hub_load_desired(&g_stress_hub)),
              &shown, &twice);
          break;
        case 1:
          stress_apply_action(
              mb_ios_capture_shield_enter_background(&st, mb_ios_capture_shield_hub_load_desired(&g_stress_hub)),
              &shown, &twice);
          break;
        case 2:
          stress_apply_action(
              mb_ios_capture_shield_become_active(&st, mb_ios_capture_shield_hub_load_desired(&g_stress_hub)),
              &shown, &twice);
          break;
        case 3:
          stress_apply_action(mb_ios_capture_shield_disconnect(&st), &shown, &twice);
          break;
        case 4:
          stress_apply_action(
              mb_ios_capture_shield_connect(
                  &st, (int32_t)(prng_next(&seed) & 1u), mb_ios_capture_shield_hub_load_desired(&g_stress_hub)),
              &shown, &twice);
          break;
        case 5:
          if (mb_ios_capture_shield_hub_set_desired(&g_stress_hub, (int32_t)(prng_next(&seed) & 1u), 1)) {
            stress_apply_action(
                mb_ios_capture_shield_set_desired(&st, mb_ios_capture_shield_hub_take_main_desired(&g_stress_hub)),
                &shown, &twice);
          }
          break;
        default:
          break;
      }
    }
    while (atomic_load(&g_stress_queued) > 0) {
      atomic_fetch_sub(&g_stress_queued, 1);
      stress_apply_action(
          mb_ios_capture_shield_set_desired(&st, mb_ios_capture_shield_hub_take_main_desired(&g_stress_hub)),
          &shown, &twice);
    }

    int want = (st.connected && !st.active && mb_ios_capture_shield_hub_load_desired(&g_stress_hub)) ? 1 : 0;
    if (shown != want || st.shown != want) {
      if (bad == 0) first_bad = (int)r;
      bad++;
    }
  }

  atomic_store(&g_stress_left, created);
  atomic_store(&g_stress_round, -1);
  for (int i = 0; i < created; i++) pthread_join(threads[i], NULL);

  CHECK(bad == 0, "%d-round concurrent stress had %d mismatches (first at round %d)", (int)rounds, bad, first_bad);
  CHECK(twice == 0, "%d-round concurrent stress had %d redundant show/hide actions", (int)rounds, twice);
  CHECK(atomic_load_explicit(&g_stress_total_blocks, memory_order_relaxed) > 0, "stress queued main-queue blocks");
}

static void test_presented_controller_full_window_filter(void) {
  MBIosCaptureShieldRect portrait = { 0.0, 0.0, 393.0, 852.0 };
  MBIosCaptureShieldRect landscape = { 0.0, 0.0, 852.0, 393.0 };

  // Fullscreen landscape modal or fullscreen video controller fills window bounds -> authoritative.
  CHECK(mb_ios_capture_shield_presented_fills_window(0, 1, landscape, landscape) == 1,
        "fullscreen landscape modal fills window");
  MBIosCaptureShieldRect subpixel_jitter = { 0.25, 0.0, 851.75, 393.0 };
  CHECK(mb_ios_capture_shield_presented_fills_window(0, 1, subpixel_jitter, landscape) == 1,
        "sub-pixel coordinate conversion jitter still counts as full-window");

  // Dismissing fullscreen modal is ignored even if its frame still covers the window.
  CHECK(mb_ios_capture_shield_presented_fills_window(1, 1, landscape, landscape) == 0,
        "dismissing fullscreen modal must not be chosen");

  // Presented view in another window is ignored.
  CHECK(mb_ios_capture_shield_presented_fills_window(0, 0, portrait, portrait) == 0,
        "presented view in a different window must not be chosen");

  // Half-sheet (medium detent) over portrait page does not fill window -> keep underlying controller.
  MBIosCaptureShieldRect half_sheet = { 0.0, 426.0, 393.0, 426.0 };
  CHECK(mb_ios_capture_shield_presented_fills_window(0, 1, half_sheet, portrait) == 0,
        "half-sheet must not override underlying controller");

  // Page sheet with top card inset (~54pt) does not fill window.
  MBIosCaptureShieldRect page_sheet = { 0.0, 54.0, 393.0, 798.0 };
  CHECK(mb_ios_capture_shield_presented_fills_window(0, 1, page_sheet, portrait) == 0,
        "page sheet with top inset must not override underlying controller");

  // System alert (UIAlertController) centered in window does not fill window.
  MBIosCaptureShieldRect sys_alert = { 61.5, 356.0, 270.0, 140.0 };
  CHECK(mb_ios_capture_shield_presented_fills_window(0, 1, sys_alert, portrait) == 0,
        "system alert must not override underlying controller");

  // Share sheet (UIActivityViewController) over bottom half does not fill window.
  MBIosCaptureShieldRect share_sheet = { 0.0, 320.0, 393.0, 532.0 };
  CHECK(mb_ios_capture_shield_presented_fills_window(0, 1, share_sheet, portrait) == 0,
        "share sheet must not override underlying controller");

  // Unloaded / zero-sized view never overrides.
  MBIosCaptureShieldRect empty = { 0.0, 0.0, 0.0, 0.0 };
  CHECK(mb_ios_capture_shield_presented_fills_window(0, 1, empty, portrait) == 0,
        "unloaded view must not override underlying controller");
}

int main(void) {
  test_valid_wid();
  test_foreground_toggles_never_cover_active_window();
  test_resign_background_become_active();
  test_hot_toggle_while_inactive_or_background();
  test_rapid_foreground_background_cycles();
  test_multi_scene_and_disconnect_lifecycle();
  test_off_main_burst_coalescing();
  test_concurrent_coalescing_no_lost_update();
  test_presented_controller_full_window_filter();
  if (failed) {
    fprintf(stderr, "ios_capture_shield_test: %d failed\n", failed);
    return 1;
  }
  printf("ios_capture_shield_test: OK\n");
  return 0;
}
