#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "linux_place.h"
#include "window_place.h"

static void make_key(unsigned char out[32], const char *name) {
  mb_sha256_2(NULL, 0, (const unsigned char *)name, strlen(name), out);
}

static void test_seal_load_and_lru(void) {
  MbLinuxPlaces a = {0}, b = {0};
  assert(mb_linux_places_keep_primary(&a, 1120, 680, 1, 220, 140, 0) == 1);
  assert(mb_linux_places_keep_primary(&a, 1120, 680, 1, 220, 140, 0) == 0);
  assert(mb_linux_places_keep_primary(&a, 1120, 680, 1, 220, 140, 1) == 1);

  unsigned char k0[32], k1[32], k_evicted[32];
  make_key(k0, "role-0");
  make_key(k1, "role-1");
  make_key(k_evicted, "role-evict");
  assert(mb_linux_places_keep_role(&a, k_evicted, 10, 20) == 1);
  for (int i = 0; i < 16; i++) {
    char name[32];
    snprintf(name, sizeof name, "role-%d", i);
    unsigned char k[32];
    make_key(k, name);
    assert(mb_linux_places_keep_role(&a, k, 100 + i, 200 + i) == 1);
  }
  int x = 0, y = 0;
  assert(!mb_linux_places_find_role(&a, k_evicted, &x, &y));
  assert(mb_linux_places_find_role(&a, k0, &x, &y) && x == 100 && y == 200);
  assert(mb_linux_places_find_role(&a, k1, &x, &y) && x == 101 && y == 201);
  // Updating existing role moves it to slot 0 without duplicating.
  assert(mb_linux_places_keep_role(&a, k0, -500, 300) == 1);
  assert(mb_linux_places_keep_role(&a, k0, -500, 300) == 0);
  assert(mb_linux_role_place_index(&a, k0) == 0);

  mb_linux_places_seal(&a);
  MbLinuxPlaces copy = a;
  assert(mb_linux_places_load(&b, &copy) == 1);
  assert(b.primary.valid == 1 && b.primary.w == 1120 && b.primary.h == 680);
  assert(b.primary.has_pos == 1 && b.primary.x == 220 && b.primary.y == 140 && b.primary.maximized == 1);
  assert(mb_linux_places_find_role(&b, k0, &x, &y) && x == -500 && y == 300);

  // Tampering fails validation.
  copy = a;
  copy.primary.x ^= 1;
  assert(mb_linux_places_load(&b, &copy) == 0);

  // Bad magic/version fails validation.
  copy = a;
  copy.magic = 0;
  assert(mb_linux_places_load(&b, &copy) == 0);
  copy = a;
  copy.version = 99;
  assert(mb_linux_places_load(&b, &copy) == 0);

  // Duplicate role keys fail validation even if re-sealed.
  copy = a;
  copy.roles[1] = copy.roles[0];
  mb_linux_places_seal(&copy);
  assert(mb_linux_places_load(&b, &copy) == 0);
}

static void test_frame_pos_conversion(void) {
  int lx = 0, ly = 0;
  // Openbox 1px left border + 20px titlebar at 1x scale: (221, 160) -> (220, 140).
  mb_linux_x11_client_to_logical_frame_pos(221, 160, 1, 20, 1, &lx, &ly);
  assert(lx == 220 && ly == 140);
  // 2x HiDPI scale with 2px left + 40px top frame: (442, 320) -> (220, 140).
  mb_linux_x11_client_to_logical_frame_pos(442, 320, 2, 40, 2, &lx, &ly);
  assert(lx == 220 && ly == 140);
  // CSD / inset window with 0 frame extents on negative-offset left monitor.
  mb_linux_x11_client_to_logical_frame_pos(-1600, 200, 0, 0, 2, &lx, &ly);
  assert(lx == -800 && ly == 100);
}

static void test_monitor_matching(void) {
  // Two monitors: left [-1920, 0, 1920x1040], primary [0, 32, 2560x1408].
  const double works[8] = {
      -1920.0, 0.0, 1920.0, 1040.0,
      0.0, 32.0, 2560.0, 1408.0,
  };
  assert(mb_linux_place_match_monitor(200, 140, 1000, 700, works, 2) == 1);
  assert(mb_linux_place_match_monitor(-1500, 100, 900, 600, works, 2) == 0);
  // Spanning monitors picks the one with larger overlap.
  assert(mb_linux_place_match_monitor(-200, 100, 900, 600, works, 2) == 1);
  // Disconnected right monitor -> rejected.
  assert(mb_linux_place_match_monitor(3000, 100, 900, 600, works, 2) == -1);
  // Titlebar far above work area -> rejected.
  assert(mb_linux_place_match_monitor(200, -100, 900, 600, works, 2) == -1);
  // Titlebar below bottom edge -> rejected.
  assert(mb_linux_place_match_monitor(200, 1420, 900, 600, works, 2) == -1);
  // Small window flush with the bottom edge of a single 1920x1080 monitor -> accepted; 1px below -> rejected.
  const double single[4] = {0.0, 0.0, 1920.0, 1080.0};
  assert(mb_linux_place_match_monitor(100, 1000, 200, 80, single, 1) == 0);
  assert(mb_linux_place_match_monitor(100, 1001, 200, 80, single, 1) == -1);
  // Post-clamp off-screen case: oversized window at (-2000, 100) overlaps before clamping,
  // but once clamped to 1920x700 its right edge is -80 and must be rejected.
  assert(mb_linux_place_match_monitor(-2000, 100, 3000, 700, single, 1) == 0);
  assert(mb_linux_place_match_monitor(-2000, 100, 1920, 700, single, 1) == -1);
}

// Version 2 keeps a role's whole frame size with its origin, so the role opens again where its own frame says it was
// (a frame 816 wide, 8 + 8 of the window manager's around 800, from x 1516: centre 1924, right of x 1920); version 1
// files (origins alone) are still read.
static void test_frame_sizes_and_v1(void) {
  MbLinuxPlaces a, b;
  memset(&a, 0, sizeof a);
  unsigned char k[32];
  make_key(k, "split");
  assert(mb_linux_places_keep_role_frame(&a, k, 1516, 100, 816, 639) == 1);
  assert(mb_linux_places_keep_role_frame(&a, k, 1516, 100, 816, 639) == 0);
  mb_linux_places_seal(&a);
  MbLinuxPlaces copy = a;
  assert(mb_linux_places_parse(&copy, sizeof copy, &b) == 1);
  int x = 0, y = 0, fw = 0, fh = 0;
  assert(mb_linux_places_find_role_frame(&b, k, &x, &y, &fw, &fh) && x == 1516 && fw == 816 && fh == 639);
  assert(x + fw / 2 == 1924);
  // A frame given in one size only is refused as a pair: none kept.
  assert(mb_linux_places_keep_role_frame(&a, k, 1516, 100, 816, 0) == 1);
  assert(mb_linux_places_find_role_frame(&a, k, &x, &y, &fw, &fh) && fw == 0 && fh == 0);
  // A version 1 file: origins read, frame sizes unknown.
  MbLinuxPlacesV1 old;
  memset(&old, 0, sizeof old);
  old.magic = MB_LINUX_PLACE_MAGIC;
  old.version = 1u;
  old.primary.valid = 1, old.primary.w = 900, old.primary.h = 700;
  memcpy(old.roles[0].key, k, 32);
  old.roles[0].x = 1516, old.roles[0].y = 100;
  size_t payload = (size_t)((const unsigned char *)old.digest - (const unsigned char *)&old);
  mb_sha256_2((const unsigned char *)"linux-places-v1", 15, (const unsigned char *)&old, payload, old.digest);
  memset(&b, 0, sizeof b);
  assert(mb_linux_places_parse(&old, sizeof old, &b) == 1);
  assert(b.primary.valid == 1 && b.primary.w == 900);
  assert(mb_linux_places_find_role_frame(&b, k, &x, &y, &fw, &fh) && x == 1516 && y == 100 && fw == 0 && fh == 0);
  // Tampered, or neither size: refused.
  old.roles[0].x++;
  assert(mb_linux_places_parse(&old, sizeof old, &b) == 0);
  assert(mb_linux_places_parse(&old, sizeof old - 1, &b) == 0);
}

static void test_secondary_restore_screen(void) {
  MbLinuxPlaces p;
  memset(&p, 0, sizeof p);
  unsigned char k_v2[32], k_v1[32], k_shrunk[32], k_gone[32];
  make_key(k_v2, "viewer-v2");
  make_key(k_v1, "viewer-v1");
  make_key(k_shrunk, "viewer-shrunk");
  make_key(k_gone, "viewer-gone");

  MbPlaceRect bounds[3] = {
      {0.0, 0.0, 1920.0, 1080.0},
      {-1280.0, 100.0, 1280.0, 1024.0},
      {1920.0, 0.0, 2560.0, 1440.0},
  };
  MbPlaceRect works[3] = {
      {0.0, 0.0, 1920.0, 1040.0},
      {-1280.0, 125.0, 1280.0, 999.0},
      {1920.0, 0.0, 2560.0, 1400.0},
  };

  assert(mb_linux_places_keep_role_frame(&p, k_v2, 2200, 120, 816, 639) == 1);
  assert(mb_linux_places_keep_role_frame(&p, k_v1, -900, 220, 0, 0) == 1);
  assert(mb_linux_places_keep_role_frame(&p, k_shrunk, -1700, 200, 600, 400) == 1);
  assert(mb_linux_places_keep_role_frame(&p, k_gone, 6000, 200, 800, 600) == 1);

  int px = 0, py = 0, fw = 0, fh = 0, matched = 0;
  MbPlaceRect at;

  // v2 exact frame restores onto right screen [2].
  assert(mb_linux_places_find_role_frame(&p, k_v2, &px, &py, &fw, &fh) && fw == 816 && fh == 639);
  MbPlaceRect was_v2 = {(double)px, (double)py, (double)fw, (double)fh};
  int idx = mb_place_pick_secondary_screen(0, 1, 0, 1, was_v2, bounds, works, 3, 0, &matched);
  assert(idx == 2 && matched == 1);
  MbPlaceIn in = {0};
  in.bounds = bounds[idx];
  in.work = works[idx];
  in.want_w = was_v2.w;
  in.want_h = was_v2.h;
  in.has_saved = 1;
  in.saved = was_v2;
  in.saved_was = was_v2;
  in.saved_matched = matched;
  assert(mb_place_window(&in, &at) == MB_PLACE_SAVED && at.x == 2200.0 && at.y == 120.0);

  // at_cursor overrides restore_screen.
  idx = mb_place_pick_secondary_screen(1, 1, 0, 1, was_v2, bounds, works, 3, 0, &matched);
  assert(idx == 0 && matched == 0);

  // v1 (fw=0, fh=0) uses fallback/kept client size + margin.
  assert(mb_linux_places_find_role_frame(&p, k_v1, &px, &py, &fw, &fh) && fw == 0 && fh == 0);
  MbPlaceRect was_v1 = {(double)px, (double)py, 800.0 + 16.0, 600.0 + 39.0};
  idx = mb_place_pick_secondary_screen(0, 1, 0, 1, was_v1, bounds, works, 3, 0, &matched);
  assert(idx == 1 && matched == 1);

  // Pass-2 shrunk overlap picks screen [1] and clamps inside work[1].
  assert(mb_linux_places_find_role_frame(&p, k_shrunk, &px, &py, &fw, &fh));
  MbPlaceRect was_shrunk = {(double)px, (double)py, (double)fw, (double)fh};
  assert(!mb_place_on_target(bounds[1], was_shrunk));
  idx = mb_place_pick_secondary_screen(0, 1, 0, 1, was_shrunk, bounds, works, 3, 0, &matched);
  assert(idx == 1 && matched == 1);
  memset(&in, 0, sizeof in);
  in.bounds = bounds[idx];
  in.work = works[idx];
  in.want_w = was_shrunk.w;
  in.want_h = was_shrunk.h;
  in.has_saved = 1;
  in.saved = was_shrunk;
  in.saved_was = was_shrunk;
  in.saved_matched = matched;
  assert(mb_place_window(&in, &at) == MB_PLACE_SAVED && at.x == works[1].x && at.y == 200.0);

  // Disconnected screen falls back to default screen [0].
  assert(mb_linux_places_find_role_frame(&p, k_gone, &px, &py, &fw, &fh));
  MbPlaceRect was_gone = {(double)px, (double)py, (double)fw, (double)fh};
  idx = mb_place_pick_secondary_screen(0, 1, 0, 1, was_gone, bounds, works, 3, 0, &matched);
  assert(idx == 0 && matched == 0);
  memset(&in, 0, sizeof in);
  in.bounds = bounds[idx];
  in.work = works[idx];
  in.want_w = was_gone.w;
  in.want_h = was_gone.h;
  in.has_saved = 1;
  in.saved = was_gone;
  in.saved_was = was_gone;
  in.saved_matched = 0;
  assert(mb_place_window(&in, &at) == MB_PLACE_CENTER);
}

int main(void) {
  test_seal_load_and_lru();
  test_frame_pos_conversion();
  test_monitor_matching();
  test_frame_sizes_and_v1();
  test_secondary_restore_screen();
  fprintf(stderr, "linux_place_test: ok\n");
  return 0;
}
