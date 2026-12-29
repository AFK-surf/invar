// The remote host's platform-neutral core (remote_common.c), as both the AppKit and the windowless hosts run it:
// sink validation, target bounds, slot/ticket/receipt state, damage clipping and the windowless input helpers.
//   cc -std=c11 -Wall -Wextra -Werror -O2 packages/host_remote/tests/remote_common_test.c \
//     packages/host_remote/native/remote_common.c -o target/remote_common_test && target/remote_common_test
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../native/remote_common.h"

static int failed;
#define CHECK(c)                                                      \
  do {                                                                \
    if (!(c)) {                                                       \
      fprintf(stderr, "%s:%d: failed: %s\n", __FILE__, __LINE__, #c); \
      failed = 1;                                                     \
    }                                                                 \
  } while (0)

static double not_a_number(void) { return strtod("nan", NULL); }

static void wake(void *context) { (void)context; }
static int packet(void *context, const iv_gpu_lease *lease, const uint8_t *bytes, size_t length) {
  (void)context, (void)lease, (void)bytes, (void)length;
  return 1;
}

static iv_remote_sink full_sink(uint32_t abi, uint32_t caps) {
  iv_remote_sink s;
  memset(&s, 0, sizeof(s));
  s.struct_size = sizeof(s);
  s.abi_version = abi;
  s.wake = wake;
  s.packet = packet;
  s.capabilities = caps;
  return s;
}

static void test_validate_sink(void) {
  iv_remote_sink_config out;
  memset(&out, 0xAB, sizeof(out));
  iv_remote_sink s = full_sink(IV_WIRE_V1, 0);
  CHECK(iv_remote_validate_sink(NULL, 1, 0, 0, &out) == IV_INVALID);
  CHECK(iv_remote_validate_sink(&s, 0, 0, 0, &out) == IV_INVALID);  // zero start
  s.packet = NULL;
  CHECK(iv_remote_validate_sink(&s, 1, 0, 0, &out) == IV_INVALID);
  s = full_sink(IV_WIRE_V1, 0);
  s.wake = NULL;
  CHECK(iv_remote_validate_sink(&s, 1, 0, 0, &out) == IV_INVALID);
  s = full_sink(IV_WIRE_V1, 0);
  s.struct_size = (uint32_t)offsetof(iv_remote_sink, capabilities) - 1;
  CHECK(iv_remote_validate_sink(&s, 1, 0, 0, &out) == IV_INVALID);
  s = full_sink(3, 0);
  CHECK(iv_remote_validate_sink(&s, 1, 0, 0, &out) == IV_UNSUPPORTED);
  s = full_sink(0, 0);
  CHECK(iv_remote_validate_sink(&s, 1, 0, 0, &out) == IV_UNSUPPORTED);

  // The oldest sink: no capabilities field at all. Later fields are never read and come back zero.
  s = full_sink(IV_WIRE_V1, IV_CAP_SHADER);
  s.gpu3d_caps = 7;
  s.live_bytes = 1;
  s.struct_size = (uint32_t)offsetof(iv_remote_sink, capabilities);
  CHECK(iv_remote_validate_sink(&s, 5, 0, 0, &out) == IV_OK);
  CHECK(out.caps == 0 && out.gpu3d_caps == 0 && out.live_bytes == IV_GPU_LIVE_BYTES);
  CHECK(out.sink.capabilities == 0 && out.sink.gpu3d_caps == 0 && out.sink.live_bytes == 0);
  CHECK(out.sink.packet == packet && out.sink.wake == wake && out.sink.struct_size == s.struct_size);

  // V1 takes only the backdrop.
  s = full_sink(IV_WIRE_V1, IV_CAP_BACKDROP);
  CHECK(iv_remote_validate_sink(&s, 1, 0, 0, &out) == IV_OK && out.caps == IV_CAP_BACKDROP);
  s = full_sink(IV_WIRE_V1, IV_CAP_SHADER);
  CHECK(iv_remote_validate_sink(&s, 1, 0, 0, &out) == IV_UNSUPPORTED);
  s = full_sink(IV_WIRE_V2, 64);
  CHECK(iv_remote_validate_sink(&s, 1, 0, 0, &out) == IV_UNSUPPORTED);
  // Layer, mesh and import require shaders; 3D requires shaders and layers.
  static const uint32_t needs_shader[] = {IV_CAP_LAYER, IV_CAP_MESH, IV_CAP_IMPORT};
  for (unsigned i = 0; i < 3; i++) {
    s = full_sink(IV_WIRE_V2, needs_shader[i]);
    CHECK(iv_remote_validate_sink(&s, 1, 0, 0, &out) == IV_UNSUPPORTED);
    s = full_sink(IV_WIRE_V2, needs_shader[i] | IV_CAP_SHADER);
    CHECK(iv_remote_validate_sink(&s, 1, 0, 0, &out) == IV_OK);
  }
  s = full_sink(IV_WIRE_V2, IV_CAP_GPU3D | IV_CAP_SHADER);
  CHECK(iv_remote_validate_sink(&s, 1, 0, 0, &out) == IV_UNSUPPORTED);

  // 3D caps are kept only with IV_CAP_GPU3D.
  s = full_sink(IV_WIRE_V2, IV_CAP_SHADER | IV_CAP_LAYER);
  s.gpu3d_caps = 0x7F;
  CHECK(iv_remote_validate_sink(&s, 1, 0, 0, &out) == IV_OK && out.gpu3d_caps == 0 && out.sink.gpu3d_caps == 0x7F);
  s.capabilities |= IV_CAP_GPU3D;
  CHECK(iv_remote_validate_sink(&s, 1, 0, 0, &out) == IV_OK && out.gpu3d_caps == 0x7F);

  // Live bytes: 0 is the default, else within [IV_GPU_LIVE_BYTES, IV_GPU_LIVE_BYTES_MAX].
  s = full_sink(IV_WIRE_V2, 0);
  CHECK(iv_remote_validate_sink(&s, 1, 0, 0, &out) == IV_OK && out.live_bytes == IV_GPU_LIVE_BYTES);
  s.live_bytes = (uint64_t)IV_GPU_LIVE_BYTES - 1;
  CHECK(iv_remote_validate_sink(&s, 1, 0, 0, &out) == IV_INVALID);
  s.live_bytes = (uint64_t)IV_GPU_LIVE_BYTES_MAX + 1;
  CHECK(iv_remote_validate_sink(&s, 1, 0, 0, &out) == IV_INVALID);
  s.live_bytes = (uint64_t)IV_GPU_LIVE_BYTES_MAX;
  CHECK(iv_remote_validate_sink(&s, 1, 0, 0, &out) == IV_OK && out.live_bytes == IV_GPU_LIVE_BYTES_MAX);
  // A live_bytes field cut off by struct_size is not read.
  s.live_bytes = 3;
  s.struct_size = (uint32_t)offsetof(iv_remote_sink, live_bytes);
  CHECK(iv_remote_validate_sink(&s, 1, 0, 0, &out) == IV_OK && out.live_bytes == IV_GPU_LIVE_BYTES);

  // Epochs: never older; the same one with IV_CAP_SHADER only before any op was sent in it.
  s = full_sink(IV_WIRE_V2, IV_CAP_SHADER | IV_CAP_IMPORT);
  CHECK(iv_remote_validate_sink(&s, 4, 5, 0, &out) == IV_STALE);
  CHECK(iv_remote_validate_sink(&s, 5, 5, 0, &out) == IV_OK);
  CHECK(iv_remote_validate_sink(&s, 5, 5, 1, &out) == IV_STALE);
  CHECK(iv_remote_validate_sink(&s, 6, 5, 1, &out) == IV_OK);
  s = full_sink(IV_WIRE_V2, IV_CAP_SHADER);
  CHECK(iv_remote_validate_sink(&s, 5, 5, 0, &out) == IV_OK);
  CHECK(iv_remote_validate_sink(&s, 5, 5, 1, &out) == IV_STALE);
  CHECK(iv_remote_validate_sink(&s, 6, 5, 1, &out) == IV_OK);
  s = full_sink(IV_WIRE_V2, 0);
  CHECK(iv_remote_validate_sink(&s, 5, 5, 1, &out) == IV_OK);
  s = full_sink(IV_WIRE_V2, IV_CAP_BACKDROP);
  CHECK(iv_remote_validate_sink(&s, 5, 5, 1, &out) == IV_OK);
  s = full_sink(IV_WIRE_V1, IV_CAP_BACKDROP);
  CHECK(iv_remote_validate_sink(&s, 5, 5, 1, &out) == IV_OK);
}

static void test_compute_bounds(void) {
  iv_bounds b;
  double lw = -1, lh = -1;
  CHECK(iv_remote_compute_bounds(100, 50, 2, NULL, &b, &lw, &lh) == IV_OK);
  CHECK(b.width == 100 && b.height == 50 && b.scale == 2 && b.x == 0 && b.left == 0 && lw == 100 && lh == 50);
  // A fractional scale rounds the extent out to whole pixels.
  CHECK(iv_remote_compute_bounds(10.25, 10, 1.5, NULL, &b, &lw, &lh) == IV_OK);
  CHECK(fabs(lw - 16.0 / 1.5) < 1e-6 && lh == 10);

  double bad[][3] = {{0, 10, 1}, {10, -1, 1}, {10, 10, 0}, {10, 10, 16.5}, {-1, 10, 1},
                     {10, -1, 1}, {10, 10, -1}, {16385, 10, 1}, {10, 8193, 2}};
  bad[4][0] = bad[5][1] = bad[6][2] = not_a_number();
  for (unsigned i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
    lw = lh = -7;
    CHECK(iv_remote_compute_bounds(bad[i][0], bad[i][1], bad[i][2], NULL, &b, &lw, &lh) == IV_INVALID);
    CHECK(lw == -7 && lh == -7);
  }
  CHECK(iv_remote_compute_bounds(16384, 10, 1, NULL, &b, &lw, &lh) == IV_OK);

  // A target replaces the view: its outsets grow the pixels, the layout stays the window's points.
  iv_bounds t;
  memset(&t, 0, sizeof(t));
  t.x = 10, t.y = 20, t.width = 30, t.height = 40, t.left = 2, t.top = 3, t.right = 4, t.bottom = 5;
  CHECK(iv_remote_compute_bounds(200, 100, 2, &t, &b, &lw, &lh) == IV_OK);
  CHECK(b.x == 10 && b.width == 30 && b.left == 2 && b.bottom == 5 && b.scale == 2 && lw == 200 && lh == 100);
  t.scale = 2;
  CHECK(iv_remote_compute_bounds(200, 100, 2, &t, &b, &lw, &lh) == IV_OK);
  t.scale = 3;
  CHECK(iv_remote_compute_bounds(200, 100, 2, &t, &b, &lw, &lh) == IV_INVALID);
  t.scale = 0;
  t.left = -1;
  CHECK(iv_remote_compute_bounds(200, 100, 2, &t, &b, &lw, &lh) == IV_INVALID);  // iv_layout_extent's refusal
  t.left = 0;
  t.width = 9000;
  CHECK(iv_remote_compute_bounds(200, 100, 2, &t, &b, &lw, &lh) == IV_LIMIT);  // over IV_MAX_SIDE pixels
}

static iv_gpu_lease lease(uint32_t slot, uint64_t serial) {
  iv_gpu_lease l = {7, 3, serial, 1, slot};
  return l;
}

static void test_slots(void) {
  iv_remote_slot_state s;
  memset(&s, 0, sizeof(s));
  unsigned slot = 99;
  double elapsed = -1;
  CHECK(iv_remote_slots_available(&s, 1000, &slot, &elapsed) == 0 && slot == 0);

  // Fill every slot: the request's ticket rides each one.
  iv_remote_slots_request(&s, 42);
  CHECK(s.wanted == 42 && s.due == 0);
  for (uint32_t i = 0; i < IV_SLOTS; i++) {
    iv_gpu_lease l = lease(i, 10 + i);
    iv_remote_slots_assign(&s, &l, 42);
  }

  // Starvation: began once, reported after 100 ms, then at most once a second.
  CHECK(iv_remote_slots_available(&s, 1000, &slot, &elapsed) == IV_REMOTE_STARVE_BEGAN && slot == IV_SLOTS);
  CHECK(iv_remote_slots_available(&s, 1050, &slot, &elapsed) == 0);
  CHECK(iv_remote_slots_available(&s, 1100, &slot, &elapsed) == IV_REMOTE_STARVE_DIAG && elapsed == 100);
  CHECK(iv_remote_slots_available(&s, 1500, &slot, &elapsed) == 0);
  CHECK(iv_remote_slots_available(&s, 2100, &slot, &elapsed) == IV_REMOTE_STARVE_DIAG && elapsed == 1100);
  // A clock going back starts the stall over.
  CHECK(iv_remote_slots_available(&s, 900, &slot, &elapsed) == IV_REMOTE_STARVE_BEGAN);

  // Retire: stale leases are ignored, a release keeps its lease for a later presentation.
  int outcome = IV_RELEASED, full = -1;
  iv_gpu_lease stale = lease(0, 99);
  CHECK(!iv_remote_slots_retire(&s, &stale, &outcome, &full));
  iv_gpu_lease wrong_epoch = lease(0, 10);
  wrong_epoch.epoch = 8;
  CHECK(!iv_remote_slots_retire(&s, &wrong_epoch, &outcome, &full));
  outcome = 3;
  iv_gpu_lease l0 = lease(0, 10);
  CHECK(!iv_remote_slots_retire(&s, &l0, &outcome, &full));
  outcome = IV_RELEASED;
  CHECK(iv_remote_slots_retire(&s, &l0, &outcome, &full) && outcome == IV_RELEASED && full == 1);
  CHECK(s.starved_since_ms == 0 && s.last_starved_diag_ms == 0 && s.leases[0].serial == 0 && s.release_index == 1);
  CHECK(!iv_remote_slots_retire(&s, &l0, &outcome, &full));  // only once
  CHECK(iv_remote_slots_available(&s, 5000, &slot, &elapsed) == 0 && slot == 0);

  // Presented after its retire, through the released ring: the ticket is due once, then taken once.
  CHECK(iv_remote_slots_presented(&s, &l0) == 42 && s.due == 42 && s.wanted == 0);
  CHECK(iv_remote_slots_presented(&s, &l0) == 0);
  CHECK(iv_remote_slots_take(&s) == 42 && iv_remote_slots_take(&s) == 0);

  // A lease still held presents directly; one of another request earns nothing.
  iv_remote_slots_request(&s, 43);
  iv_gpu_lease l1 = lease(1, 11);
  CHECK(iv_remote_slots_presented(&s, &l1) == 0);  // carries 42
  iv_gpu_lease l3 = lease(0, 13);
  iv_remote_slots_assign(&s, &l3, 43);
  iv_gpu_lease bad_slot = lease(IV_SLOTS, 13);
  CHECK(iv_remote_slots_presented(&s, &bad_slot) == 0);
  CHECK(iv_remote_slots_presented(&s, NULL) == 0);
  CHECK(iv_remote_slots_presented(&s, &l3) == 43);
  iv_remote_slots_cancel(&s, 43);
  CHECK(s.due == 0);

  // IV_CANCELED discards every later lease and released entry: none earns a receipt, and they retire hidden.
  iv_remote_slots_request(&s, 44);
  memset(&s.leases, 0, sizeof(s.leases));
  iv_gpu_lease a = lease(0, 20), b = lease(1, 21), c = lease(2, 22);
  iv_remote_slots_assign(&s, &a, 44);
  iv_remote_slots_assign(&s, &b, 44);
  iv_remote_slots_assign(&s, &c, 44);
  outcome = IV_RELEASED;
  CHECK(iv_remote_slots_retire(&s, &c, &outcome, &full) && full == 1);  // 22 released...
  outcome = IV_CANCELED;
  CHECK(iv_remote_slots_retire(&s, &a, &outcome, &full) && outcome == IV_CANCELED && full == 0);
  CHECK(s.discarded[1] && !s.discarded[0]);
  CHECK(iv_remote_slots_presented(&s, &c) == 0);  // ...but built on 20: forgotten
  CHECK(iv_remote_slots_presented(&s, &b) == 0);
  outcome = IV_RELEASED;
  CHECK(iv_remote_slots_retire(&s, &b, &outcome, &full) && outcome == IV_HIDDEN);
  // A canceled lease already discarded retires hidden and cascades nothing further.
  iv_gpu_lease d = lease(0, 30), e = lease(1, 31);
  iv_remote_slots_assign(&s, &d, 44);
  iv_remote_slots_assign(&s, &e, 44);
  s.discarded[0] = 1;
  outcome = IV_CANCELED;
  CHECK(iv_remote_slots_retire(&s, &d, &outcome, &full) && outcome == IV_HIDDEN && !s.discarded[1]);
  outcome = IV_RELEASED;
  CHECK(iv_remote_slots_retire(&s, &e, &outcome, &full) && outcome == IV_RELEASED);
  CHECK(iv_remote_slots_presented(&s, &e) == 44);

  // The 64-entry ring wraps: the oldest released lease falls out.
  memset(&s, 0, sizeof(s));
  iv_remote_slots_request(&s, 50);
  for (uint64_t serial = 1; serial <= (uint64_t)IV_REMOTE_SCANOUT_FRAMES + 1; serial++) {
    iv_gpu_lease l = lease(0, serial);
    iv_remote_slots_assign(&s, &l, 50);
    outcome = IV_RELEASED;
    CHECK(iv_remote_slots_retire(&s, &l, &outcome, &full));
  }
  CHECK(s.release_index == (unsigned)IV_REMOTE_SCANOUT_FRAMES + 1);
  iv_gpu_lease first = lease(0, 1), second = lease(0, 2);
  iv_gpu_lease other = lease(0, IV_REMOTE_SCANOUT_FRAMES + 2);  // the slot's current lease must match epoch
  iv_remote_slots_assign(&s, &other, 50);
  CHECK(iv_remote_slots_presented(&s, &first) == 0);
  CHECK(iv_remote_slots_presented(&s, &second) == 50);
  // A new request forgets the ring; a reset forgets the leases but keeps the tickets.
  iv_remote_slots_request(&s, 51);
  CHECK(iv_remote_slots_presented(&s, &second) == 0);
  iv_remote_slots_reset(&s);
  CHECK(s.leases[0].serial == 0 && s.wanted == 51 && s.ticket[0] == 50);
  iv_remote_slots_cancel(&s, 50);
  CHECK(s.wanted == 51);
  iv_remote_slots_cancel(&s, 51);
  CHECK(s.wanted == 0);
}

static void test_dirty(void) {
  iv_frame f;
  memset(&f, 0, sizeof(f));
  f.width = 200, f.height = 100, f.scale = 2, f.origin_x = 10, f.origin_y = 5;
  int full = 0;
  iv_remote_dirty_rect(&f, &full, 10.25, 5, 10, 10);  // pixels out to whole ones, origin-relative
  CHECK(f.damage_count == 1 && f.damage[0].x == 0 && f.damage[0].y == 0 && f.damage[0].width == 21 &&
        f.damage[0].height == 20);
  iv_remote_dirty_rect(&f, &full, 0, 0, 5, 5);  // left of the origin: clipped away
  CHECK(f.damage_count == 1);
  iv_remote_dirty_rect(&f, &full, 100, 50, 100, 100);  // clipped to the frame
  CHECK(f.damage_count == 2 && f.damage[1].x == 180 && f.damage[1].y == 90 && f.damage[1].width == 20 &&
        f.damage[1].height == 10);
  iv_remote_dirty_rect(&f, &full, 0, 0, -1, 1);  // a negative width: everything
  CHECK(full && f.damage_count == 0);
  iv_remote_dirty_rect(&f, &full, 10, 5, 1, 1);
  CHECK(f.damage_count == 0);

  memset(&f, 0, sizeof(f));
  f.width = 1000, f.height = 1000, f.scale = 1;
  full = 0;
  for (int i = 0; i < IV_MAX_DAMAGE; i++) iv_remote_dirty_rect(&f, &full, i, 0, 1, 1);
  CHECK(!full && f.damage_count == (uint32_t)IV_MAX_DAMAGE);
  iv_remote_dirty_rect(&f, &full, 0, 10, 1, 1);  // one past the list: a full redraw
  CHECK(full && f.damage_count == 0);

  // Zero-extent rect keeps full=0 and damage_count=0; negative height and non-finite inputs force full.
  memset(&f, 0, sizeof(f));
  f.width = 200, f.height = 100, f.scale = 2;
  full = 0;
  iv_remote_dirty_rect(&f, &full, 0, 0, 0, 0);
  CHECK(!full && f.damage_count == 0);
  iv_remote_dirty_rect(&f, &full, 0, 0, 10, -1);
  CHECK(full && f.damage_count == 0);
  double bad_rects[5][4] = {
      {0, 0, 10, 10}, {0, 0, 10, 10}, {0, 0, 10, 10}, {0, 0, 10, 10}, {0, 0, INFINITY, 10},
  };
  bad_rects[0][0] = bad_rects[1][1] = bad_rects[2][2] = bad_rects[3][3] = not_a_number();
  for (unsigned i = 0; i < 5; i++) {
    memset(&f, 0, sizeof(f));
    f.width = 200, f.height = 100, f.scale = 2;
    full = 0;
    iv_remote_dirty_rect(&f, &full, bad_rects[i][0], bad_rects[i][1], bad_rects[i][2], bad_rects[i][3]);
    CHECK(full && f.damage_count == 0);
  }
}

static void test_can_skip_unchanged(void) {
  CHECK(iv_remote_can_skip_unchanged(NULL) == 0);
  iv_remote_skip_check base;
  memset(&base, 0, sizeof(base));
  base.has_submitted = 1;
  base.dirty_told = 1;
  base.clear_same = 1;
  base.backdrop_same = 1;
  base.instance_count_same = 1;
  CHECK(iv_remote_can_skip_unchanged(&base) == 1);

  // Every single guard must independently veto skipping.
#define CHECK_VETO(assign)                \
  do {                                    \
    iv_remote_skip_check t = base;        \
    t.assign;                             \
    CHECK(iv_remote_can_skip_unchanged(&t) == 0); \
  } while (0)
  CHECK_VETO(nested = 1);
  CHECK_VETO(has_submitted = 0);
  CHECK_VETO(dirty_told = 0);
  CHECK_VETO(full = 1);
  CHECK_VETO(damage_count = 1);
  CHECK_VETO(frame_flags = IV_FULL_FRAME);
  CHECK_VETO(force_present = 1);
  CHECK_VETO(wanted_ticket = 1);
  CHECK_VETO(frame_ticket = 1);
  CHECK_VETO(atlas_retry = 1);
  CHECK_VETO(atlas_lost = 1);
  CHECK_VETO(atlas_refused = 1);
  CHECK_VETO(text_gen_changed = 1);
  CHECK_VETO(extra_unbinds = 1);
  CHECK_VETO(host_dirty = 1);
  CHECK_VETO(ops_active = 1);
  CHECK_VETO(scene_images_unbound = 1);
  CHECK_VETO(clear_same = 0);
  CHECK_VETO(backdrop_same = 0);
  CHECK_VETO(instance_count_same = 0);
#undef CHECK_VETO
}

static void set_cursor(void *context, int id, int cursor) { (void)context, (void)id, (void)cursor; }

static void test_input(void) {
  iv_remote_input_v1 in, out;
  memset(&in, 0, sizeof(in));
  memset(&out, 0xCD, sizeof(out));
  CHECK(iv_remote_validate_input_v1(NULL, &out) == IV_OK && out.struct_size == 0 && !out.set_cursor);
  in.struct_size = sizeof(in);
  in.abi_version = 2;
  CHECK(iv_remote_validate_input_v1(&in, &out) == IV_UNSUPPORTED);
  in.abi_version = IV_REMOTE_INPUT_ABI_V1;
  in.struct_size = sizeof(in) - 1;
  CHECK(iv_remote_validate_input_v1(&in, &out) == IV_INVALID);
  // A struct holding its size alone: its version is never read.
  struct { uint32_t struct_size; } size_only = {sizeof(size_only)};
  CHECK(iv_remote_validate_input_v1((const iv_remote_input_v1 *)(const void *)&size_only, &out) == IV_INVALID);
  in.struct_size = sizeof(in);
  in.set_cursor = set_cursor;
  in.context = &in;
  CHECK(iv_remote_validate_input_v1(&in, &out) == IV_OK && out.set_cursor == set_cursor && out.context == &in &&
        !out.set_ime && !out.request_drag);

  double rects[] = {0, 0, 10, 10, 20, 20, 5, 5, 50, 50, 0, 5, 60, 60, 0, 5};
  rects[10] = not_a_number();
  CHECK(iv_remote_hit_rects_contains(NULL, 0, 1e9, 1e9));  // no rects: the whole surface
  CHECK(iv_remote_hit_rects_contains(rects, 0, 100, 100));
  CHECK(iv_remote_hit_rects_contains(rects, 4, 0, 0) && iv_remote_hit_rects_contains(rects, 4, 9.99, 9.99));
  CHECK(!iv_remote_hit_rects_contains(rects, 4, 10, 5));  // half open
  CHECK(iv_remote_hit_rects_contains(rects, 4, 22, 24));
  CHECK(!iv_remote_hit_rects_contains(rects, 4, 52, 52) && !iv_remote_hit_rects_contains(rects, 4, 60, 62));
  CHECK(!iv_remote_hit_rects_contains(rects, 4, not_a_number(), 1));
  CHECK(!iv_remote_hit_rects_contains(rects + 8, 2, 52, 52));  // only invalid rects: nothing hits

  char buf[32];
  const uint16_t ascii[] = {'h', 'i'};
  CHECK(iv_remote_utf16_to_utf8(ascii, 2, buf, sizeof(buf)) == 2 && memcmp(buf, "hi", 2) == 0);
  const uint16_t cjk[] = {0x00E9, 0x4E2D, 0x6587};  // é 中 文
  CHECK(iv_remote_utf16_to_utf8(cjk, 3, buf, sizeof(buf)) == 8 &&
        memcmp(buf, "\xC3\xA9\xE4\xB8\xAD\xE6\x96\x87", 8) == 0);
  const uint16_t emoji[] = {0xD83D, 0xDE00, 'x'};  // U+1F600
  CHECK(iv_remote_utf16_to_utf8(emoji, 3, buf, sizeof(buf)) == 5 && memcmp(buf, "\xF0\x9F\x98\x80x", 5) == 0);
  const uint16_t lone[] = {0xD83D, 'a', 0xDE00, 0xD800};  // a high, a low and a trailing high alone
  CHECK(iv_remote_utf16_to_utf8(lone, 4, buf, sizeof(buf)) == 10 &&
        memcmp(buf, "\xEF\xBF\xBD" "a" "\xEF\xBF\xBD\xEF\xBF\xBD", 10) == 0);
  // Measuring and a short buffer: whole characters only, then nothing past the first that does not fit.
  CHECK(iv_remote_utf16_to_utf8(emoji, 3, NULL, 0) == 5);
  memset(buf, '#', sizeof(buf));
  CHECK(iv_remote_utf16_to_utf8(cjk, 3, buf, 4) == 8 && memcmp(buf, "\xC3\xA9##", 4) == 0);
  CHECK(iv_remote_utf16_to_utf8(NULL, 3, buf, sizeof(buf)) == 0);
}

// Reads iv_remote_op_timers_arm() return value and slot armed/at_ms/gen fields.
static void test_op_timers_arm_and_replace(void) {
  iv_remote_op_timers t;
  memset(&t, 0, sizeof(t));
  CHECK(iv_remote_op_timers_arm(NULL, IV_REMOTE_TIMER_OWED, 100.0, 1) == 0);
  CHECK(iv_remote_op_timers_arm(&t, IV_REMOTE_TIMER_NONE, 100.0, 1) == 0);
  // First arm of OWED returns 0; replacing an armed OWED returns 1.
  CHECK(iv_remote_op_timers_arm(&t, IV_REMOTE_TIMER_OWED, 200.0, 10) == 0);
  CHECK(t.owed.armed == 1 && t.owed.at_ms == 200.0 && t.owed.gen == 10);
  CHECK(iv_remote_op_timers_arm(&t, IV_REMOTE_TIMER_OWED, 300.0, 11) == 1);
  CHECK(t.owed.armed == 1 && t.owed.at_ms == 300.0 && t.owed.gen == 11);
  // Replacing an already-popped OWED slot returns 0.
  uint64_t gen = 0;
  CHECK(iv_remote_op_timers_pop_due(&t, 300.0, 0, &gen) == IV_REMOTE_TIMER_OWED && gen == 11);
  CHECK(t.owed.armed == 0);
  CHECK(iv_remote_op_timers_arm(&t, IV_REMOTE_TIMER_OWED, 400.0, 12) == 0);
  // Arming and replacing RESET always returns 0 (no inflight counter for reset).
  CHECK(iv_remote_op_timers_arm(&t, IV_REMOTE_TIMER_RESET, 150.0, 20) == 0);
  CHECK(t.reset.armed == 1 && t.reset.at_ms == 150.0 && t.reset.gen == 20);
  CHECK(iv_remote_op_timers_arm(&t, IV_REMOTE_TIMER_RESET, 250.0, 21) == 0);
  CHECK(t.reset.armed == 1 && t.reset.at_ms == 250.0 && t.reset.gen == 21);
}

// Reads iv_remote_op_timers_earliest() return value, out_at_ms, and dedicated slot armed flags.
static void test_op_timers_earliest_and_can_wake(void) {
  iv_remote_op_timers t;
  memset(&t, 0, sizeof(t));
  double at = -1.0;
  CHECK(iv_remote_op_timers_earliest(&t, 1, 0, 0.0, &at) == 0);
  CHECK(iv_remote_op_timers_earliest(&t, 1, 1, 500.0, &at) == 1 && at == 500.0);

  iv_remote_op_timers_arm(&t, IV_REMOTE_TIMER_RESET, 400.0, 1);
  CHECK(iv_remote_op_timers_earliest(&t, 1, 1, 500.0, &at) == 1 && at == 400.0);
  CHECK(iv_remote_op_timers_earliest(&t, 1, 1, 350.0, &at) == 1 && at == 350.0);

  iv_remote_op_timers_arm(&t, IV_REMOTE_TIMER_OWED, 300.0, 2);
  CHECK(iv_remote_op_timers_earliest(&t, 1, 0, 0.0, &at) == 1 && at == 300.0);

  // When can_wake == 0 (no attached surfaces), dedicated slots stay armed but do not arm the OS timer.
  CHECK(iv_remote_op_timers_earliest(&t, 0, 0, 0.0, &at) == 0);
  CHECK(t.reset.armed == 1 && t.owed.armed == 1);
  CHECK(iv_remote_op_timers_earliest(&t, 0, 1, 600.0, &at) == 1 && at == 600.0);
  // Once can_wake returns to 1, the still-armed dedicated slots participate again.
  CHECK(iv_remote_op_timers_earliest(&t, 1, 1, 600.0, &at) == 1 && at == 300.0);
}

// Reads iv_remote_op_timers_pop_due() return value, out_gen, and slot armed flags for ordering and tie-breaks.
static void test_op_timers_pop_due_order_and_ties(void) {
  iv_remote_op_timers t;
  memset(&t, 0, sizeof(t));
  uint64_t gen = 0;

  // Exact tie: RESET fires before OWED.
  iv_remote_op_timers_arm(&t, IV_REMOTE_TIMER_OWED, 1000.0, 200);
  iv_remote_op_timers_arm(&t, IV_REMOTE_TIMER_RESET, 1000.0, 100);
  CHECK(iv_remote_op_timers_pop_due(&t, 999.0, 0, &gen) == IV_REMOTE_TIMER_NONE);
  CHECK(iv_remote_op_timers_pop_due(&t, 1000.0, 0, &gen) == IV_REMOTE_TIMER_RESET && gen == 100);
  CHECK(t.reset.armed == 0 && t.owed.armed == 1);
  CHECK(iv_remote_op_timers_pop_due(&t, 1000.0, 1 << IV_REMOTE_TIMER_RESET, &gen) == IV_REMOTE_TIMER_OWED &&
        gen == 200);
  CHECK(t.owed.armed == 0);

  // 1-ULP difference: OWED strictly earlier by 1 ULP fires before RESET.
  double earlier = nextafter(1000.0, -INFINITY);
  CHECK(earlier < 1000.0);
  iv_remote_op_timers_arm(&t, IV_REMOTE_TIMER_RESET, 1000.0, 300);
  iv_remote_op_timers_arm(&t, IV_REMOTE_TIMER_OWED, earlier, 400);
  CHECK(iv_remote_op_timers_pop_due(&t, 1000.0, 0, &gen) == IV_REMOTE_TIMER_OWED && gen == 400);
  CHECK(t.owed.armed == 0 && t.reset.armed == 1);
  CHECK(iv_remote_op_timers_pop_due(&t, 1000.0, 1 << IV_REMOTE_TIMER_OWED, &gen) == IV_REMOTE_TIMER_RESET &&
        gen == 300);
  CHECK(t.reset.armed == 0);
}

// Reads iv_remote_op_timers_pop_due() and arm() across callback re-arming, replacement, and stale expiry.
static void test_op_timers_pop_due_rearm_and_stale(void) {
  iv_remote_op_timers t;
  memset(&t, 0, sizeof(t));
  uint64_t gen = 0;

  // Both due at 500.0: RESET fires first; callback re-arms RESET at 500.0 (must not re-fire in same pass)
  // and replaces OWED with a newer gen at 500.0 (must fire the newer gen, not the old one).
  iv_remote_op_timers_arm(&t, IV_REMOTE_TIMER_RESET, 500.0, 1);
  iv_remote_op_timers_arm(&t, IV_REMOTE_TIMER_OWED, 500.0, 10);
  int done = 0;
  int first = iv_remote_op_timers_pop_due(&t, 500.0, done, &gen);
  CHECK(first == IV_REMOTE_TIMER_RESET && gen == 1 && t.reset.armed == 0);
  done |= (1 << first);
  // Simulated callback: re-arms RESET (already cleared, returns 0) and replaces OWED (still armed, returns 1).
  CHECK(iv_remote_op_timers_arm(&t, IV_REMOTE_TIMER_RESET, 500.0, 2) == 0);
  CHECK(iv_remote_op_timers_arm(&t, IV_REMOTE_TIMER_OWED, 500.0, 11) == 1);
  int second = iv_remote_op_timers_pop_due(&t, 500.0, done, &gen);
  CHECK(second == IV_REMOTE_TIMER_OWED && gen == 11 && t.owed.armed == 0);
  done |= (1 << second);
  // Neither slot fires again in the same pass even though RESET is armed at 500.0.
  CHECK(iv_remote_op_timers_pop_due(&t, 500.0, done, &gen) == IV_REMOTE_TIMER_NONE);
  CHECK(t.reset.armed == 1 && t.reset.gen == 2);
  // Next pass (done == 0) picks up the re-armed RESET.
  CHECK(iv_remote_op_timers_pop_due(&t, 500.0, 0, &gen) == IV_REMOTE_TIMER_RESET && gen == 2);

  // Stale gen kept to expiry (not replaced): pops with old gen so core counts a stale fire.
  iv_remote_op_timers_arm(&t, IV_REMOTE_TIMER_OWED, 600.0, 99);
  CHECK(iv_remote_op_timers_pop_due(&t, 600.0, 0, &gen) == IV_REMOTE_TIMER_OWED && gen == 99);
}

static void test_next_image_id(void) {
  const uint32_t max_id = IV_LAYER_TEX_BASE - 1U;
  CHECK(iv_remote_next_image_id(0U) == 1U);
  CHECK(iv_remote_next_image_id(1U) == 2U);
  CHECK(iv_remote_next_image_id(max_id - 1U) == max_id);
  CHECK(iv_remote_next_image_id(max_id) == 1U);
  const uint32_t samples[] = {0U, 1U, max_id - 1U, max_id, IV_LAYER_TEX_BASE, 0xfffffeU, 0xffffffU, UINT32_MAX};
  for (size_t i = 0; i < sizeof(samples) / sizeof(samples[0]); i++) {
    uint32_t next = iv_remote_next_image_id(samples[i]);
    CHECK(next >= 1U && next < IV_LAYER_TEX_BASE);
  }
}

int main(void) {
  test_validate_sink();
  test_compute_bounds();
  test_slots();
  test_dirty();
  test_can_skip_unchanged();
  test_input();
  test_op_timers_arm_and_replace();
  test_op_timers_earliest_and_can_wake();
  test_op_timers_pop_due_order_and_ties();
  test_op_timers_pop_due_rearm_and_stale();
  test_next_image_id();
  if (failed) return 1;
  printf("remote_common_test: ok\n");
  return 0;
}
