#include <assert.h>
#define IV_REMOTE_TEST_COOLDOWN 1
#include "../../host/native/apple_mesh_valid.h"
#include "../native/remote.m"

extern int mb_atlas_upload(int, int, int, int, int, const void *);
extern void mb_render_atlas_reset(void);
extern uint64_t mb_text_atlas_gen_calls_for_test(void);
extern uint64_t iv_host_atlas_reset_count_for_test(void);
extern void mb_text_set_scale(double);
static int glyphs;
static int outside_resets;
static int mesh_sync_val = -1;
static int lr_frame_mode;  // 0=off, 1=happy in-frame, 2=in-frame upload refused
static int lr_frame_rc;
static uint64_t lr_frame_resets_delta, lr_frame_gen_calls_delta;
static uint32_t lr_frame_expected_gen;
static iv_gpu_lease last[3];
static int packets[3], reject, n;
static float scene[IV_MAX_UPDATES + 1][IV_INSTANCE_FLOATS];
static iv_frame received[3];
static iv_base bases[3];

void ivr_pointer(int a, int b, double x, double y, int c) {}
void ivr_wheel(int a, double x, double y, double u, double v, int c) {}
void ivr_key(int a, int b, int c) {}
void ivr_text(int a, int b, const char *p, int c, int d, int e) {}
void ivr_state(int a) {}
void ivr_mesh_sync(int enabled) { mesh_sync_val = enabled; }
static int oneshot_layer = 0, oneshot_retry_ok = -1, oneshot_calls = 0;
static float oneshot_rect[IV_INSTANCE_FLOATS];
void ivr_outside(int kind, int b, int c) {
  if (kind == 22) outside_resets++;
  if (kind == 22 && oneshot_layer) {
    ++oneshot_calls;
    oneshot_retry_ok = ivr_layer_render(1, oneshot_layer, 16, 16, 1.0, oneshot_rect, 1);
  }
}
void ivr_frame(int wid, double w, double h, double scale, double ms) {
  assert(iv_remote_restart(epoch + 1) == IV_NO_SPACE);
  uint8_t mask = 255;
  for (int i = 0; i < glyphs; i++)
    if (!mb_atlas_upload(0, 256 * (i % 8), 256 * (i / 8), 1, 1, &mask)) break;
  if (lr_frame_mode) {
    float rect[IV_INSTANCE_FLOATS] = {0};
    rect[2] = 16; rect[3] = 16; rect[5] = 0; rect[11] = 1; rect[18] = 16; rect[19] = 16;
    if (lr_frame_mode == 2) {
      // Simulate glyph upload refusal + text generation bump during frame build.
      assert(mb_atlas_upload(0, -1, 0, 1, 1, &mask) == 0);
      mb_text_set_scale(scale + 1.0);
    }
    uint64_t r0 = iv_host_atlas_reset_count_for_test();
    uint64_t g0 = mb_text_atlas_gen_calls_for_test();
    lr_frame_expected_gen = frame.atlas_generation;
    lr_frame_rc = ivr_layer_render(wid, 55, 16, 16, 1.0, rect, 1);
    lr_frame_resets_delta = iv_host_atlas_reset_count_for_test() - r0;
    lr_frame_gen_calls_delta = mb_text_atlas_gen_calls_for_test() - g0;
    if (lr_frame_mode == 2) mb_text_set_scale(scale);
    lr_frame_mode = 0;
  }
  ivr_present(*scene, wid == 1 ? n : 0, 0, 0, 0);
}
static void notify(void *ctx) {}
static int receive_packet(void *ctx, const iv_gpu_lease *l, const uint8_t *data, size_t len) {
  if (reject) return 0;
  int i = l->surface;
  iv_base *base = &bases[i];
  if (l->generation != base->generation) {
    *base = (iv_base){l->epoch, l->generation, 0, i, 0, sink_caps, sink.abi_version};
  }
  iv_frame *f = &received[i];
  f->struct_size = sizeof(*f);
  static float rows[IV_MAX_INSTANCES * IV_INSTANCE_FLOATS];
  assert(iv_wire_decode(data, len, base, f, rows, IV_MAX_INSTANCES * IV_INSTANCE_FLOATS) == IV_OK);
  base->serial = f->serial;
  base->atlas_generation = f->atlas_generation;
  packets[i]++;
  last[i] = *l;
  return 1;
}

static void scanout(void) {
  iv_gpu_lease held[5];
  uint64_t ticket = iv_remote_request(1);
  for (int i = 0; i < 5; i++) {
    iv_remote_invalidate(1);
    assert(iv_remote_tick(ivr_now()) == IV_OK && packets[1] == i + 1);
    held[i] = last[1];
    iv_remote_retire(&held[i], IV_RELEASED);
    assert(!iv_remote_take(1));
  }
  iv_remote_presented(&held[0]);
  assert(iv_remote_take(1) == ticket && !iv_remote_take(1));
  ticket = iv_remote_request(1);
  iv_remote_presented(&held[4]);
  assert(!iv_remote_take(1));
  assert(iv_remote_tick(ivr_now()) == IV_OK);
  iv_remote_retire(&last[1], IV_RELEASED);
  iv_remote_cancel(1, ticket);
  iv_remote_presented(&last[1]);
  assert(!iv_remote_take(1));
}

static int starved, failed, image_failed;
static void diagnostic(void *ctx, int wid, int kind, int detail, double elapsed) {
  assert(wid == 1 && ctx == &failed);
  if (kind == IV_DIAG_SLOT_STARVATION) {
    assert(elapsed >= 100 && detail == IV_SLOTS);
    starved++;
  } else if (kind == IV_DIAG_IMAGE_FAILED) {
    assert(detail == IV_LIMIT);
    image_failed++;
  } else {
    assert(kind == IV_DIAG_ENCODE_FAILED && detail != IV_OK);
    failed++;
  }
}

static void pressure(void) {
  iv_gpu_lease busy[IV_SLOTS];
  for (int i = 0; i < IV_SLOTS; i++) {
    iv_remote_invalidate(1);
    assert(iv_remote_tick(ivr_now()) == IV_OK);
    busy[i] = last[1];
  }
  iv_remote_invalidate(1);
  double start = ivr_now();
  assert(iv_remote_tick(start + 101) == IV_OK && starved == 1);
  assert(iv_remote_tick(start + 200) == IV_OK && starved == 1);
  assert(iv_remote_tick(start + 1102) == IV_OK && starved == 2);
  for (int i = 0; i < IV_SLOTS; i++) iv_remote_retire(&busy[i], IV_HIDDEN);
  assert(!surfaces[@1]->starved_since_ms && !surfaces[@1]->last_starved_diag_ms);
  reject = 1;
  assert(iv_remote_tick(ivr_now()) == IV_NO_SPACE && failed == 1);
  reject = 0;
  n = 1;
  scene[0][5] = 13;
  scene[0][12] = NAN;
  assert(iv_remote_tick(ivr_now()) == IV_INVALID && failed == 2);
  memset(scene, 0, sizeof(scene));
  n = 0;
}

static void draw_images(int count) {
  n = count;
  iv_remote_invalidate(1);
  int before = packets[1];
  assert(iv_remote_tick(ivr_now()) == IV_OK && packets[1] == before + 1);
  iv_remote_retire(&last[1], IV_RELEASED);
}

static void await_image(int image) {
  dispatch_sync(decode_queue, ^{});
  double info[4];
  for (int i = 0; i < 100 && !ivr_image_info(image, info); i++)
    [NSRunLoop.currentRunLoop runUntilDate:[NSDate dateWithTimeIntervalSinceNow:0.001]];
  assert(ivr_image_info(image, info) == 1);
}

// Surface 1 has 256 resident images, but only two are still visible.
// A new text surface shares its atlas budget with the first surface.
static void atlas_pressure(void *parent, int wid) {
  IVSurface *owner = surfaces[@1];
  assert(owner->bound_images.count == 256);
  if (wid == 2) assert(ivr_attach(parent, 0, 0) == 2);
  else iv_remote_invalidate(1);
  IVSurface *requester = surfaces[@(wid)];
  int before = packets[wid], lost = mb_render_atlas_lost_bumps();
  glyphs = 68;
  n = 2;
  assert(iv_remote_tick(ivr_now()) == IV_LIMIT);
  assert(mb_render_atlas_lost_bumps() != lost && requester->pending && packets[wid] == before);
  assert(owner->bound_images.count == 2 && owner->bound_images[@2] && owner->bound_images[@259]);
  assert(failed == 2 && !image_failed);
  mb_render_atlas_reset();
  assert(iv_remote_tick(ivr_now()) == IV_OK && packets[wid] == before + 1);
  assert(received[wid].update_count == (wid == 1 ? 70 : 68) && !requester->pending);
  iv_remote_retire(&last[wid], IV_RELEASED);
  glyphs = 0;
  if (wid == 2) ivr_detach(2);
}

static void pictures(void *parent) {
  uint8_t blob[20] = "MBRAWPRE";
  blob[8] = blob[12] = 1;
  for (int i = 1; i <= 260; i++) assert(ivr_image_load(blob, sizeof(blob), 0) == i);
  await_image(260);
  assert(ivr_attach(parent, 0, 0) == 2);
  float row[IV_INSTANCE_FLOATS] = {[2]=10, [3]=10, [5]=4, [20]=1};
  double moves = 0;
  ivr_group_set(3, row, &moves, 1);
  scene[0][5] = 13;
  scene[0][12] = 3;
  scene[0][14] = 1;
  draw_images(1);
  assert(received[1].update_count == 1 && received[1].updates[0].id == 1);
  assert(packets[2] == 1 && !received[2].update_count);
  iv_remote_retire(&last[2], IV_RELEASED);
  ivr_group_drop(3);
  ivr_image_free(1);
  n = 0;
  assert(iv_remote_tick(ivr_now()) == IV_OK && packets[2] == 1);
  assert(received[1].updates[0].format == IV_DROP);
  iv_remote_retire(&last[1], IV_RELEASED);
  ivr_detach(2);
  for (int i = 0; i <= IV_MAX_UPDATES; i++) {
    memcpy(scene[i], row, sizeof(row));
    scene[i][20] = i + 2;
  }
  draw_images(IV_MAX_UPDATES);
  scene[1][20] = 259;
  uint64_t full_serial = last[1].serial;
  draw_images(2);
  assert(last[1].serial == full_serial + 2 && (received[1].flags & IV_FULL_RESOURCES));
  assert(surfaces[@1]->bound_images[@2] && surfaces[@1]->bound_images[@259]);
  // All 256 are pinned on the preceding frame. The refused frame itself
  // must refresh the working set before recovery can evict anything.
  draw_images(IV_MAX_UPDATES);
  atlas_pressure(parent, 1);
  assert(iv_remote_resize(1, 100, 100, 1) == IV_OK);
  draw_images(2);
  assert(received[1].update_count == 70);
  assert(iv_remote_restart(2) == IV_OK);
  glyphs = 68;
  draw_images(2);
  assert(received[1].update_count == 70 && !image_failed && failed == 2);
  glyphs = 0;
  mb_render_atlas_reset();
  draw_images(IV_MAX_UPDATES);
  draw_images(2);
  atlas_pressure(parent, 2);
  mb_render_atlas_reset();
  // A single draw larger than the atlas budget gets one retry, then stops.
  glyphs = 129;
  iv_remote_invalidate(1);
  assert(iv_remote_tick(ivr_now()) == IV_LIMIT && surfaces[@1]->pending && failed == 2);
  assert(iv_remote_tick(ivr_now()) == IV_LIMIT && !surfaces[@1]->pending && failed == 3);
  glyphs = 0;
  draw_images(2);
  n = IV_MAX_UPDATES + 1;
  iv_remote_invalidate(1);
  assert(iv_remote_tick(ivr_now()) == IV_LIMIT && image_failed == 1);
  for (int i = 2; i <= 260; i++) ivr_image_free(i);
  assert(!atomic_load(&decoded_bytes));
  glyphs = 0;
  draw_images(0);
  // Two 4 MiB images leave no room for the replay header.
  NSMutableData *large = [NSMutableData dataWithLength:16 + IV_MAX_BYTES / 2];
  uint8_t *raw = large.mutableBytes;
  memcpy(raw, "MBRAWPRE", 8);
  raw[9] = raw[13] = 4;
  for (int i = 0; i < 2; i++) {
    scene[i][20] = ivr_image_load(raw, (int)large.length, 0);
    await_image((int)scene[i][20]);
  }
  draw_images(1);
  assert(iv_remote_resize(1, 100, 100, 1) == IV_OK);
  n = 2;
  assert(iv_remote_tick(ivr_now()) == IV_LIMIT && image_failed == 2 && failed == 3);
  float first = scene[0][20];
  scene[0][20] = scene[1][20];
  draw_images(1);
  assert(surfaces[@1]->bound_images.count == 1 && !surfaces[@1]->bound_images[@((int)first)]);
  ivr_image_free((int)first);
  ivr_image_free((int)scene[0][20]);
  assert(!atomic_load(&decoded_bytes));

  // The image alone fits replay. The next frame's instances do not fit
  // alongside it, so encode must evict the unused image and retry.
  large = [NSMutableData dataWithLength:16 + 2048 * 1023 * 4];
  raw = large.mutableBytes;
  memcpy(raw, "MBRAWPRE", 8);
  raw[9] = 8;
  raw[12] = 255;
  raw[13] = 3;
  int huge = ivr_image_load(raw, (int)large.length, 0);
  await_image(huge);
  scene[0][20] = huge;
  draw_images(1);
  memset(scene, 0, sizeof(scene));
  assert(iv_remote_resize(1, 100, 100, 1) == IV_OK);
  draw_images(40);
  assert(!surfaces[@1]->bound_images.count && failed == 3 && image_failed == 2);
  ivr_image_free(huge);

  frame.backdrop = 77;
  scene[0][20] = frame.backdrop;
  assert(!pin_images(surfaces[@1], *scene, 1, YES).count);
  frame.backdrop = 0;

  // Op-only freed/missing image is skipped (best-effort), whereas the same missing image
  // referenced by BOTH scene and op stays in strict missing and fails bind_images with IV_INVALID.
  {
    float lr_inst[IV_INSTANCE_FLOATS] = {0};
    lr_inst[5] = 4.0f;
    lr_inst[20] = 888.0f;  // non-existent / freed image
    iv_op lr = {.kind = IV_OP_LAYER_RENDER,
                .u.layer_render = {.layer = 1, .width = 16, .height = 16, .scale = 1.0f,
                                   .instance_count = 1, .instances = lr_inst}};
    NSSet<NSNumber *> *op_miss = nil;
    scene[0][20] = 0;
    NSSet<NSNumber *> *sc_miss = pin_images_with_ops(surfaces[@1], *scene, 1, YES, &lr, 1, &op_miss);
    assert(!sc_miss.count && !op_miss.count);
    scene[0][20] = 888.0f;  // now ALSO referenced by scene -> must stay strict!
    sc_miss = pin_images_with_ops(surfaces[@1], *scene, 1, YES, &lr, 1, &op_miss);
    assert([sc_miss containsObject:@888] && !op_miss.count);
    static uint8_t scratch_pkt[IV_MAX_BYTES];
    assert(bind_images(surfaces[@1], sc_miss, op_miss, scratch_pkt) == IV_INVALID);
    scene[0][20] = 0;
  }
}

static void accessibility(void) {
  IVSurface *s = current = surfaces[@1];
  ax_children((__bridge void *)s);
  assert(ivr_ax_enabled());
  const char *tree = "T\0371\0370\nN\0370\037Root\037v\0370\0370\03780\03780\037\037\037\037\037\037\037\0370\0371\n"
                     "N\0371\037Button\037\0371\0371\03720\03720\037Old\037\037\037\037\037\037a\0371\037";
  ivr_ax_tree(tree, (int)strlen(tree));
  NSArray *roots = s->children;
  IVElement *e = s->elements[@1];
  assert(e && [e.accessibilityLabel isEqual:@"Old"]);
  const char *delta = "T\0370\0371\nN\0371\037Button\037s\0371\0371\03720\03720\037New\037V\037Help\0370\0373\0375\037ai\0371\037";
  ivr_ax_tree(delta, (int)strlen(delta));
  assert(s->children == roots && s->focus == e && [e.accessibilityLabel isEqual:@"New"]);
  assert([e.accessibilityValue isEqual:@3] && [e.accessibilityHelp isEqual:@"Help"] &&
         e.isAccessibilitySelected && [e.verbs isEqual:@"ai"]);
  ivr_ax_tree("T\0370\0371", 5);
  assert(s->children == roots && s->focus == e);
  assert([e accessibilityPerformPress]);
  s->ax_last_query_ms -= 11000;
  assert(ivr_ax_enabled() && ivr_ax_next());
  assert(!ivr_ax_enabled() && !s->elements && !s->children && !s->focus && !e.surface);
  s->pending = 0;
  ax_children((__bridge void *)s);
  assert(ivr_ax_enabled() && s->pending);
  current = nil;
}

static void put32_le(uint8_t *p, uint32_t v) {
  p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}
static void put64_le(uint8_t *p, uint64_t v) {
  put32_le(p, (uint32_t)v); put32_le(p + 4, (uint32_t)(v >> 32));
}

static uint64_t test_fail_total = 0;

static void feed_report_ex(uint64_t rep_epoch, uint64_t rep_inst, uint64_t rep_ops, uint64_t rep_lost,
                           uint32_t flags, uint64_t fail_total,
                           uint32_t count, const uint32_t *reasons, const uint32_t *seqs,
                           const uint32_t *layers, const uint32_t *auxs) {
  uint8_t buf[IV_REPORT_HEADER_BYTES + IV_REPORT_RECORD_BYTES * 16];
  assert(count <= 16);
  put32_le(buf + 0, IV_REPORT_V2);
  put32_le(buf + 4, count);
  put32_le(buf + 8, flags);
  put32_le(buf + 12, 0);
  put64_le(buf + 16, rep_epoch);
  put64_le(buf + 24, rep_inst);
  put64_le(buf + 32, rep_ops);
  put64_le(buf + 40, rep_lost);
  put64_le(buf + 48, fail_total);
  for (uint32_t i = 0; i < count; ++i) {
    uint8_t *p = buf + IV_REPORT_HEADER_BYTES + IV_REPORT_RECORD_BYTES * i;
    put32_le(p + 0, reasons[i]);
    put32_le(p + 4, seqs ? seqs[i] : 0);
    put32_le(p + 8, layers ? layers[i] : 0);
    put32_le(p + 12, auxs ? auxs[i] : 0);
  }
  iv_remote_ops_report(buf, IV_REPORT_HEADER_BYTES + IV_REPORT_RECORD_BYTES * count);
}

static void feed_report(uint64_t rep_epoch, uint64_t rep_inst, uint64_t rep_ops, uint64_t rep_lost,
                        uint32_t count, const uint32_t *reasons, const uint32_t *seqs, const uint32_t *layers) {
  test_fail_total += count;
  feed_report_ex(rep_epoch, rep_inst, rep_ops, rep_lost, 0, test_fail_total, count, reasons, seqs, layers, NULL);
}

static void layer_render_atlas_and_reasons(NSView *parent) {
  iv_remote_sink v2 = {.struct_size = sizeof(v2), .abi_version = IV_WIRE_V2, .context = NULL,
                       .wake = notify, .packet = receive_packet,
                       .capabilities = IV_CAP_SHADER | IV_CAP_LAYER};
  uint64_t ep = epoch + 1;
  assert(iv_remote_configure(&v2, ep) == IV_OK);
  assert(ivr_attach((__bridge void *)parent, 0, 0) == 1);

  // (1) Happy path in-frame: stamps frame.atlas_generation without calling mb_host_atlas_generation().
  lr_frame_mode = 1;
  iv_remote_invalidate(1);
  assert(iv_remote_tick(ivr_now()) == IV_OK);
  iv_remote_retire(&last[1], IV_RELEASED);
  assert(lr_frame_rc == 1 && lr_frame_resets_delta == 0 && lr_frame_gen_calls_delta == 0);
  assert(unacked_ops.count == 1 && unacked_ops[0]->op.kind == IV_OP_LAYER_RENDER &&
         unacked_ops[0]->op.u.layer_render.atlas_generation == lr_frame_expected_gen);
  feed_report(ep, 1, next_op_seq, 0, 0, NULL, NULL, NULL);

  // (2) Happy path out-of-frame: stamps last_frame_atlas_gen without calling mb_host_atlas_generation().
  float rect[IV_INSTANCE_FLOATS] = {0};
  rect[2] = 16; rect[3] = 16; rect[5] = 0; rect[11] = 1; rect[18] = 16; rect[19] = 16;
  uint64_t r0 = iv_host_atlas_reset_count_for_test();
  uint64_t g0 = mb_text_atlas_gen_calls_for_test();
  assert(ivr_layer_render(1, 56, 16, 16, 1.0, rect, 1) == 1);
  assert(iv_host_atlas_reset_count_for_test() == r0);
  assert(mb_text_atlas_gen_calls_for_test() == g0);
  assert(unacked_ops.count == 1 && unacked_ops[0]->op.u.layer_render.atlas_generation == lr_frame_expected_gen);
  feed_report(ep, 1, next_op_seq, 0, 0, NULL, NULL, NULL);

  // (3) In-frame upload refused during build: hook MUST return 0, never call mb_host_atlas_generation() or reset atlas.
  lr_frame_mode = 2;
  iv_remote_invalidate(1);
  assert(iv_remote_tick(ivr_now()) == IV_LIMIT);  // refused upload closes frame with IV_LIMIT
  assert(lr_frame_rc == 0 && lr_frame_resets_delta == 0 && lr_frame_gen_calls_delta == 0);
  assert(unacked_ops.count == 0);

  // Recover with a clean frame.
  iv_remote_invalidate(1);
  assert(iv_remote_tick(ivr_now()) == IV_OK);
  iv_remote_retire(&last[1], IV_RELEASED);

  // (4) Out-of-frame upload refused: hook MUST return 0, never call mb_host_atlas_generation() or reset atlas.
  uint8_t mask = 255;
  assert(mb_atlas_upload(0, 0, 0, 1, 1, &mask) == 0);  // !drawing -> refused = 1
  r0 = iv_host_atlas_reset_count_for_test();
  g0 = mb_text_atlas_gen_calls_for_test();
  assert(ivr_layer_render(1, 57, 16, 16, 1.0, rect, 1) == 0);
  assert(iv_host_atlas_reset_count_for_test() == r0);
  assert(mb_text_atlas_gen_calls_for_test() == g0);

  // Also test out-of-frame text generation bump alone (refused == 0 after clean frame, generation++ via scale change).
  iv_remote_invalidate(1);
  assert(iv_remote_tick(ivr_now()) == IV_OK);
  iv_remote_retire(&last[1], IV_RELEASED);
  assert(iv_host_atlas_refused() == 0);
  mb_text_set_scale(3.0);
  r0 = iv_host_atlas_reset_count_for_test();
  g0 = mb_text_atlas_gen_calls_for_test();
  assert(ivr_layer_render(1, 58, 16, 16, 1.0, rect, 1) == 0);
  assert(iv_host_atlas_reset_count_for_test() == r0);
  assert(mb_text_atlas_gen_calls_for_test() == g0);

  // (5) K9: atlas lost bumped without refused or text generation change (via iv_remote_restart):
  //     hook MUST return 0 without calling mb_host_atlas_generation() or resetting atlas.
  iv_remote_invalidate(1);
  assert(iv_remote_tick(ivr_now()) == IV_OK);
  iv_remote_retire(&last[1], IV_RELEASED);
  ep = epoch + 1;
  assert(iv_remote_restart(ep) == IV_OK);
  assert(iv_host_atlas_refused() == 0);
  r0 = iv_host_atlas_reset_count_for_test();
  g0 = mb_text_atlas_gen_calls_for_test();
  assert(ivr_layer_render(1, 59, 16, 16, 1.0, rect, 1) == 0);
  assert(iv_host_atlas_reset_count_for_test() == r0);
  assert(mb_text_atlas_gen_calls_for_test() == g0);

  // Sync a clean frame after restart.
  iv_remote_invalidate(1);
  assert(iv_remote_tick(ivr_now()) == IV_OK);
  iv_remote_retire(&last[1], IV_RELEASED);

  // (6) Unified cross-op coverage & per-layer blocking across SHADER_RUN / LAYER_RENDER / MESH_DRAW:
  //     (a) SHADER_RUN(77) fails, but a newer non-failed LAYER_RENDER(77) in the same acked batch covers it ->
  //         ignored completely: NO block, NO reset!
  test_fail_total = 0;
  const char *msl = "fragment float4 invar_frag(InvarFrag in [[stage_in]]) { return float4(1,0,0,1); }";
  assert(ivr_shader_create(1, 10, msl, (int)strlen(msl)) == 1);
  assert(ivr_shader_run(1, 10, 77, 16, 16, NULL, 0, NULL, 0, 0) == 1);
  uint64_t sr_seq1 = next_op_seq;
  assert(ivr_layer_render(1, 77, 16, 16, 1.0, rect, 1) == 1);
  uint64_t lr_seq1 = next_op_seq;
  int resets_before = outside_resets;
  uint32_t r_sr[1] = {IV_OP_FAIL_LAYER_BUDGET}, s_sr[1] = {(uint32_t)sr_seq1}, l_sr[1] = {77};
  feed_report(ep, 2, lr_seq1, 0, 1, r_sr, s_sr, l_sr);
  assert(!is_layer_blocked(77) && outside_resets == resets_before);

  //     (b) If the newer write ALSO failed in the same report, the earlier failure is NOT covered ->
  //         layer 77 is blocked across all write hooks, while unrelated layer 78 is NOT blocked!
  iv_remote_set_layer_cooldown_for_test(50.0, 200.0, 1000.0);
  assert(ivr_shader_run(1, 10, 77, 16, 16, NULL, 0, NULL, 0, 0) == 1);
  uint64_t sr_seq2 = next_op_seq;
  assert(ivr_layer_render(1, 77, 16, 16, 1.0, rect, 1) == 1);
  uint64_t lr_seq2 = next_op_seq;
  resets_before = outside_resets;
  uint32_t r_both[2] = {IV_OP_FAIL_LAYER_PENDING, IV_OP_FAIL_LAYER_CONTENT};
  uint32_t s_both[2] = {(uint32_t)sr_seq2, (uint32_t)lr_seq2};
  uint32_t l_both[2] = {77, 77};
  feed_report(ep, 2, lr_seq2, 0, 2, r_both, s_both, l_both);
  assert(is_layer_blocked(77) && outside_resets == resets_before && reset_delayed_at_ms > 1000.0);
  assert(ivr_shader_run(1, 10, 77, 16, 16, NULL, 0, NULL, 0, 0) == 0);
  assert(ivr_layer_render(1, 77, 16, 16, 1.0, rect, 1) == 0);
  // Unrelated layer 78 is unaffected!
  assert(!is_layer_blocked(78) && ivr_layer_render(1, 78, 16, 16, 1.0, rect, 1) == 1);
  // Once block + grace expires, delayed reset fires exactly once (not twice for 2 records).
  layer_test_now_ms = 1060.0;
  flush_reset_tail();
  assert(!is_layer_blocked(77) && outside_resets == resets_before + 1 && !reset_pending_tail);
  ivr_layer_destroy(1, 77);
  assert(!is_layer_blocked(77));
  feed_report(ep, 2, next_op_seq, 0, 0, NULL, NULL, NULL);

  // (7) Global reset throttle bound (multi-layer shared budget storm) + persistent vs transient LAYER_DROP unblock:
  {
    iv_remote_set_layer_cooldown_for_test(50.0, 200.0, 2000.0);
    int r0_cnt = outside_resets;
    // 10 distinct layers fail persistently during [2000, 2027]: each blocks itself and owes a delayed reset
    // (0 wasted immediate resets while blocked!).
    for (int i = 0; i < 10; ++i) {
      layer_test_now_ms = 2000.0 + i * 3.0;
      uint32_t lid = (uint32_t)(100 + i);
      assert(ivr_layer_render(1, (int)lid, 16, 16, 1.0, rect, 1) == 1);
      uint64_t qs = next_op_seq;
      uint32_t r[1] = {IV_OP_FAIL_LAYER_BUDGET}, s[1] = {(uint32_t)qs}, l[1] = {lid};
      feed_report(ep, 2, qs, 0, 1, r, s, l);
      assert(is_layer_blocked((int)lid));
    }
    assert(outside_resets == r0_cnt && reset_delayed_at_ms == 2060.0);
    // At t=2060 (layer 100 unblock + 10 ms grace): 1 reset fires immediately (starts 50 ms global cooldown until 2110).
    layer_test_now_ms = 2060.0;
    flush_reset_tail();
    assert(outside_resets == r0_cnt + 1 && reset_cooldown_until_ms == 2110.0);
    // At t=2090 (layers 101..109 expire inside the 50 ms global cooldown): coalesced into reset_pending_tail (0 extra resets).
    layer_test_now_ms = 2090.0;
    flush_reset_tail();
    assert(outside_resets == r0_cnt + 1 && reset_pending_tail);
    // At t=2110 (global cooldown expires): exactly 1 tail reset fires (total 2 in first cycle),
    // and global cooldown doubles 50 -> 100 ms (until 2210)!
    layer_test_now_ms = 2110.0;
    flush_reset_tail();
    assert(outside_resets == r0_cnt + 2 && !reset_pending_tail && reset_cooldown_ms == 100.0);
    // Persistent (BUDGET) blocked layer 100 IS unblocked early on any LAYER_DROP ack (and promotes its owed reset),
    // whereas transient (PENDING) blocked layer 120 is NOT unblocked by LAYER_DROP ack!
    layer_test_now_ms = 2115.0;
    assert(ivr_layer_render(1, 120, 16, 16, 1.0, rect, 1) == 1);
    uint64_t sq_tr = next_op_seq;
    uint32_t r_tr[1] = {IV_OP_FAIL_LAYER_PENDING}, s_tr[1] = {(uint32_t)sq_tr}, l_tr[1] = {120};
    feed_report(ep, 2, sq_tr, 0, 1, r_tr, s_tr, l_tr);
    assert(is_layer_blocked(120));
    // Re-block layer 100 with BUDGET at t=2115 (its per-layer cooldown is now 100 ms, until 2215):
    assert(ivr_layer_render(1, 100, 16, 16, 1.0, rect, 1) == 1);
    uint64_t sq_pe = next_op_seq;
    uint32_t r_pe[1] = {IV_OP_FAIL_LAYER_BUDGET}, s_pe[1] = {(uint32_t)sq_pe}, l_pe[1] = {100};
    feed_report(ep, 2, sq_pe, 0, 1, r_pe, s_pe, l_pe);
    assert(is_layer_blocked(100));
    // Destroy an unrelated layer 78 -> LAYER_DROP ack unblocks persistent 100 (and promotes its owed reset -> tail),
    // NOT transient 120!
    ivr_layer_destroy(1, 78);
    feed_report(ep, 2, next_op_seq, 0, 0, NULL, NULL, NULL);
    assert(!is_layer_blocked(100) && reset_pending_tail);
    assert(is_layer_blocked(120));
    // Transient 120 unblocks once its 50 ms cooldown expires (t=2165):
    layer_test_now_ms = 2165.0;
    assert(!is_layer_blocked(120));
    // Persistent 100 was NOT permanently rejected: after its own cooldown expires it also works!
    // Quiet period (>= 2 * 100 ms since 2210 -> 2800) resets global cooldown back to base (50 ms):
    layer_test_now_ms = 2210.0;
    flush_reset_tail();  // tail fires (doubling to 200 ms, until 2410)
    assert(reset_cooldown_ms == 200.0);
    layer_test_now_ms = 2410.0;
    flush_reset_tail();  // no pending tail -> exits cooldown
    layer_test_now_ms = 2900.0;  // quiet >= 2 * 200 ms
    int r_q = outside_resets;
    assert(ivr_layer_render(1, 121, 16, 16, 1.0, rect, 1) == 1);
    uint64_t sq_q = next_op_seq;
    uint32_t r_q1[1] = {IV_OP_FAIL_LAYER_CONTENT}, s_q1[1] = {(uint32_t)sq_q}, l_q1[1] = {121};
    feed_report(ep, 2, sq_q, 0, 1, r_q1, s_q1, l_q1);
    layer_test_now_ms = 2960.0;
    flush_reset_tail();
    assert(outside_resets == r_q + 1 && reset_cooldown_ms == 50.0);
  }

  // (8) Watermark (layer_event_seq) + soft IV_OP_FAIL_LAYER_INPUT_MISSING + fail_total reconciliation & OVERFLOW + v1 ignored:
  {
    iv_remote_set_layer_cooldown_for_test(50.0, 200.0, 4000.0);
    assert(ivr_layer_render(1, 81, 16, 16, 1.0, rect, 1) == 1);
    uint64_t q1 = next_op_seq;
    assert(ivr_layer_render(1, 82, 16, 16, 1.0, rect, 1) == 1);
    uint64_t q2 = next_op_seq;
    int r0_cnt = outside_resets;
    // Soft record on q1 fires immediately and sets layer_event_seq = q2!
    uint32_t rs1[1] = {IV_OP_FAIL_LAYER_INPUT_MISSING}, s1[1] = {(uint32_t)q1}, l1[1] = {81};
    feed_report(ep, 2, q1, 0, 1, rs1, s1, l1);
    assert(outside_resets == r0_cnt + 1 && layer_event_seq == q2 && !reset_pending_tail);
    // q2 <= layer_event_seq fails hard later: blocks 82, does NOT arm reset_pending_tail or delayed reset!
    layer_test_now_ms = 4010.0;
    uint32_t rc[1] = {IV_OP_FAIL_LAYER_CONTENT}, s2[1] = {(uint32_t)q2}, l2[1] = {82};
    feed_report(ep, 2, q2, 0, 1, rc, s2, l2);
    assert(is_layer_blocked(82) && outside_resets == r0_cnt + 1 && !reset_pending_tail && reset_delayed_at_ms == 0);

    // Soft IV_OP_FAIL_LAYER_INPUT_MISSING: uncovered -> triggers throttled reset, does NOT block target!
    layer_test_now_ms = 4200.0;
    flush_reset_tail();
    assert(ivr_layer_render(1, 85, 16, 16, 1.0, rect, 1) == 1);
    uint64_t q_soft = next_op_seq;
    r0_cnt = outside_resets;
    uint32_t r_soft[1] = {IV_OP_FAIL_LAYER_INPUT_MISSING}, s_soft[1] = {(uint32_t)q_soft}, l_soft[1] = {85};
    feed_report(ep, 2, q_soft, 0, 1, r_soft, s_soft, l_soft);
    assert(!is_layer_blocked(85) && outside_resets == r0_cnt + 1);

    // fail_total jump > count (dropped report): conservatively triggers throttled reset!
    layer_test_now_ms = 4400.0;
    flush_reset_tail();
    r0_cnt = outside_resets;
    test_fail_total += 2;  // 2 records dropped in a lost report!
    feed_report_ex(ep, 2, next_op_seq, 0, 0, test_fail_total, 0, NULL, NULL, NULL, NULL);
    assert(outside_resets == r0_cnt + 1);

    // IV_REPORT_FLAG_OVERFLOW: conservatively triggers throttled reset!
    layer_test_now_ms = 4600.0;
    flush_reset_tail();
    r0_cnt = outside_resets;
    feed_report_ex(ep, 2, next_op_seq, 0, IV_REPORT_FLAG_OVERFLOW, test_fail_total, 0, NULL, NULL, NULL, NULL);
    assert(outside_resets == r0_cnt + 1);

    // Old IV_REPORT_V1 packet and v2 packet with non-zero reserved field are ignored cleanly.
    uint8_t old_v1[40] = {0};
    put32_le(old_v1, IV_REPORT_V1);
    put64_le(old_v1 + 8, ep);
    put64_le(old_v1 + 16, 999);  // different instance -> would restart if parsed!
    r0_cnt = outside_resets;
    iv_remote_ops_report(old_v1, sizeof(old_v1));
    assert(outside_resets == r0_cnt && dev_instance == 2);
    uint8_t bad_rsv[IV_REPORT_HEADER_BYTES] = {0};
    put32_le(bad_rsv + 0, IV_REPORT_V2);
    put32_le(bad_rsv + 12, 1);  // non-zero reserved!
    put64_le(bad_rsv + 16, ep);
    put64_le(bad_rsv + 24, 999);
    iv_remote_ops_report(bad_rsv, sizeof(bad_rsv));
    assert(outside_resets == r0_cnt && dev_instance == 2);

    // Device restart clears blocked_layers!
    assert(is_layer_blocked(82) == NO);
    assert(ivr_layer_render(1, 86, 16, 16, 1.0, rect, 1) == 1);
    uint64_t q86 = next_op_seq;
    uint32_t r86[1] = {IV_OP_FAIL_LAYER_LIMIT}, s86[1] = {(uint32_t)q86}, l86[1] = {86};
    feed_report(ep, 2, q86, 0, 1, r86, s86, l86);
    assert(is_layer_blocked(86));
    ep = epoch + 1;
    assert(iv_remote_restart(ep) == IV_OK);
    assert(!is_layer_blocked(86) && blocked_layers.count == 0 && reset_delayed_at_ms == 0);
    last_frame_lost = mb_render_atlas_lost_bumps();
    last_frame_text_gen = mb_text_generation_now();

    // seq_lo 32-bit wraparound match (0xffffffff -> 0x100000000 -> 0x100000001):
    iv_remote_set_layer_cooldown_for_test(50.0, 200.0, 5000.0);
    next_op_seq = acked_op_seq = sent_op_seq = 0xfffffffeULL;
    dev_instance = 2;
    dev_fail_total = 0;
    test_fail_total = 0;
    assert(ivr_layer_render(1, 87, 16, 16, 1.0, rect, 1) == 1);  // seq 0xffffffff
    uint64_t w1 = next_op_seq;
    assert(ivr_layer_render(1, 87, 16, 16, 1.0, rect, 1) == 1);  // seq 0x100000000 (covers w1!)
    uint64_t w2 = next_op_seq;
    assert((uint32_t)w1 == 0xffffffffU && (uint32_t)w2 == 0U);
    r0_cnt = outside_resets;
    uint32_t rw[1] = {IV_OP_FAIL_LAYER_PENDING}, sw[1] = {(uint32_t)w1}, lw[1] = {87};
    feed_report(ep, 2, w2, 0, 1, rw, sw, lw);
    assert(!is_layer_blocked(87) && outside_resets == r0_cnt);

    // Per-layer cooldown falls back to base after a quiet period >= 2 x cooldown.
    {
      double T = 6000.0;
      layer_test_now_ms = T;
      flush_reset_tail();
      uint32_t rr7[1] = {IV_OP_FAIL_LAYER_CONTENT}, ll7[1] = {88}, ss7[1];
      assert(ivr_layer_render(1, 88, 16, 16, 1.0, rect, 1) == 1);
      ss7[0] = (uint32_t)next_op_seq;
      feed_report(ep, 2, next_op_seq, 0, 1, rr7, ss7, ll7);  // until T+50, cooldown -> 100
      layer_test_now_ms = T + 60.0;
      assert(ivr_layer_render(1, 88, 16, 16, 1.0, rect, 1) == 1);
      ss7[0] = (uint32_t)next_op_seq;
      feed_report(ep, 2, next_op_seq, 0, 1, rr7, ss7, ll7);  // until T+160, cooldown -> 200
      layer_test_now_ms = T + 500.0;                          // quiet 440 >= 2 x 200
      assert(ivr_layer_render(1, 88, 16, 16, 1.0, rect, 1) == 1);
      ss7[0] = (uint32_t)next_op_seq;
      feed_report(ep, 2, next_op_seq, 0, 1, rr7, ss7, ll7);
      assert(blocked_layers[@(88)]->until_ms == T + 550.0);
      ivr_layer_destroy(1, 88);
      feed_report(ep, 2, next_op_seq, 0, 0, NULL, NULL, NULL);
    }

    // content_lost inside an active global cooldown only arms the tail;
    // an event arriving after cooldown expiry while tail is pending is covered by that tail (no extra tail).
    {
      layer_test_now_ms = 7000.0;
      flush_reset_tail();
      layer_test_now_ms = 7400.0;
      flush_reset_tail();
      int rr = outside_resets;
      feed_report_ex(ep, 2, next_op_seq, 0, IV_REPORT_FLAG_OVERFLOW, test_fail_total, 0, NULL, NULL, NULL, NULL);
      assert(outside_resets == rr + 1 && reset_cooldown_until_ms > 7400.0);
      layer_test_now_ms = 7401.0;
      feed_report_ex(ep, 2, next_op_seq, dev_content_lost + 1, 0, test_fail_total, 0, NULL, NULL, NULL, NULL);
      assert(outside_resets == rr + 1 && reset_pending_tail);
      layer_test_now_ms = reset_cooldown_until_ms + 1.0;  // expired, timer not yet run
      feed_report_ex(ep, 2, next_op_seq, dev_content_lost, IV_REPORT_FLAG_OVERFLOW, test_fail_total, 0, NULL, NULL, NULL, NULL);
      assert(outside_resets == rr + 2 && !reset_pending_tail);
    }

    // One-shot hard failure: 0 immediate resets while blocked; after unblock + grace, UI is woken
    // exactly once and its redraw succeeds; 0 further resets over 20 s!
    {
      iv_remote_set_layer_cooldown_for_test(250.0, 2000.0, 8500.0);  // grace = 50 ms
      memcpy(oneshot_rect, rect, sizeof(oneshot_rect));
      assert(ivr_layer_render(1, 89, 16, 16, 1.0, rect, 1) == 1);
      uint32_t r8r[1] = {IV_OP_FAIL_LAYER_PENDING}, r8s[1] = {(uint32_t)next_op_seq}, r8l[1] = {89};
      int rr = outside_resets;
      oneshot_calls = 0;
      oneshot_retry_ok = -1;
      oneshot_layer = 89;
      feed_report(ep, 2, next_op_seq, 0, 1, r8r, r8s, r8l);
      assert(outside_resets == rr && oneshot_calls == 0 && is_layer_blocked(89));
      for (int k = 1; k <= 20; ++k) {
        layer_test_now_ms = 8500.0 + 1000.0 * k;
        flush_reset_tail();
      }
      assert(outside_resets == rr + 1 && oneshot_calls == 1 && oneshot_retry_ok == 1 && !is_layer_blocked(89));
      oneshot_layer = 0;
    }

    // Per-frame writer grace: layer 90 fails hard (blocked 250 ms, grace 50 ms), per-frame writes are
    // refused during [9000, 9250), then accepted at 9266 (within 50 ms grace) -> 0 extra resets!
    {
      iv_remote_set_layer_cooldown_for_test(250.0, 2000.0, 9000.0);
      assert(ivr_layer_render(1, 90, 16, 16, 1.0, rect, 1) == 1);
      uint32_t r9r[1] = {IV_OP_FAIL_LAYER_PENDING}, r9s[1] = {(uint32_t)next_op_seq}, r9l[1] = {90};
      int rr = outside_resets;
      feed_report(ep, 2, next_op_seq, 0, 1, r9r, r9s, r9l);
      assert(is_layer_blocked(90) && outside_resets == rr);
      // Refused during block:
      layer_test_now_ms = 9100.0;
      assert(ivr_layer_render(1, 90, 16, 16, 1.0, rect, 1) == 0);
      // Next frame 16 ms after unblock (9266 < 9300 grace): accepted, clears owed_reset!
      layer_test_now_ms = 9266.0;
      assert(ivr_layer_render(1, 90, 16, 16, 1.0, rect, 1) == 1);
      // After grace expires: 0 resets fired!
      layer_test_now_ms = 9500.0;
      flush_reset_tail();
      assert(outside_resets == rr);
    }

    // Persistent hard failure unblocked early by any LAYER_DROP ack promotes its delayed reset to immediate!
    {
      iv_remote_set_layer_cooldown_for_test(250.0, 2000.0, 10000.0);
      assert(ivr_layer_render(1, 91, 16, 16, 1.0, rect, 1) == 1);
      uint32_t rpr[1] = {IV_OP_FAIL_LAYER_BUDGET}, rps[1] = {(uint32_t)next_op_seq}, rpl[1] = {91};
      int rr = outside_resets;
      feed_report(ep, 2, next_op_seq, 0, 1, rpr, rps, rpl);
      assert(is_layer_blocked(91) && outside_resets == rr && reset_delayed_at_ms == 10300.0);
      // Unrelated LAYER_DROP ack at t=10010 immediately unblocks 91 AND fires the promoted reset!
      layer_test_now_ms = 10010.0;
      ivr_layer_destroy(1, 90);
      feed_report(ep, 2, next_op_seq, 0, 0, NULL, NULL, NULL);
      assert(!is_layer_blocked(91) && outside_resets == rr + 1 && reset_delayed_at_ms == 0);
    }

    // [review c1] A persistent early unblock must not be swallowed when the report's own entry flush
    // already sent a reset: that reset's redraw of 93 was refused (93 still blocked), so 93 must
    // still get one redraw after the unblock.
    {
      iv_remote_set_layer_cooldown_for_test(250.0, 2000.0, 12000.0);  // grace = 50 ms
      memcpy(oneshot_rect, rect, sizeof(oneshot_rect));
      assert(ivr_layer_render(1, 92, 16, 16, 1.0, rect, 1) == 1);  // 92 exists so its DROP is queued later
      feed_report(ep, 2, next_op_seq, 0, 0, NULL, NULL, NULL);
      int rr = outside_resets;
      layer_test_now_ms = 12010.0;  // immediate reset, global cooldown until 12260
      feed_report_ex(ep, 2, next_op_seq, dev_content_lost, IV_REPORT_FLAG_OVERFLOW, test_fail_total, 0, NULL, NULL, NULL, NULL);
      layer_test_now_ms = 12015.0;  // inside the cooldown: arms the tail (due 12260)
      feed_report_ex(ep, 2, next_op_seq, dev_content_lost, IV_REPORT_FLAG_OVERFLOW, test_fail_total, 0, NULL, NULL, NULL, NULL);
      assert(outside_resets == rr + 1 && reset_pending_tail);
      layer_test_now_ms = 12020.0;  // 93 fails persistently: blocked until 12270, owes a reset at 12320
      assert(ivr_layer_render(1, 93, 16, 16, 1.0, rect, 1) == 1);
      uint32_t c1r[1] = {IV_OP_FAIL_LAYER_BUDGET}, c1s[1] = {(uint32_t)next_op_seq}, c1l[1] = {93};
      feed_report(ep, 2, next_op_seq, 0, 1, c1r, c1s, c1l);
      assert(is_layer_blocked(93) && blocked_layers[@(93)]->owed_reset);
      layer_test_now_ms = 12021.0;
      ivr_layer_destroy(1, 92);  // unrelated DROP queued after 93's block began
      oneshot_calls = 0;
      oneshot_retry_ok = -1;
      oneshot_layer = 93;
      layer_test_now_ms = 12262.0;  // tail due (timer not yet run), 93 still blocked; report acks the DROP
      feed_report(ep, 2, next_op_seq, 0, 0, NULL, NULL, NULL);
      assert(outside_resets == rr + 2 && oneshot_calls == 1 && oneshot_retry_ok == 0);  // tail redraw refused
      assert(!is_layer_blocked(93));  // early unblock by the DROP ack
      for (int k = 1; k <= 20; ++k) {
        layer_test_now_ms = 12262.0 + 100.0 * k;
        flush_reset_tail();
      }
      oneshot_layer = 0;
      assert(oneshot_retry_ok == 1);  // 93 was redrawn after the unblock
      ivr_layer_destroy(1, 93);
      feed_report(ep, 2, next_op_seq, 0, 0, NULL, NULL, NULL);
    }

    // [review g11] Persistent block must NOT be unblocked by a LAYER_DROP queued BEFORE the block began.
    {
      iv_remote_set_layer_cooldown_for_test(250.0, 2000.0, 15000.0);
      assert(ivr_layer_render(1, 96, 16, 16, 1.0, rect, 1) == 1);
      assert(ivr_layer_render(1, 97, 16, 16, 1.0, rect, 1) == 1);
      uint64_t s97 = next_op_seq;
      ivr_layer_destroy(1, 96);  // queued BEFORE 97 is blocked!
      uint64_t sdrop_before = next_op_seq;
      uint32_t g11r[1] = {IV_OP_FAIL_LAYER_BUDGET}, g11s[1] = {(uint32_t)s97}, g11l[1] = {97};
      feed_report(ep, 2, s97, 0, 1, g11r, g11s, g11l);  // 97 blocked with blocked_at_seq == sdrop_before
      assert(is_layer_blocked(97));
      feed_report(ep, 2, sdrop_before, 0, 0, NULL, NULL, NULL);  // ack pre-block DROP
      assert(is_layer_blocked(97));  // must remain blocked!
      // A DROP queued AFTER 97's block began DOES unblock 97:
      assert(ivr_layer_render(1, 98, 16, 16, 1.0, rect, 1) == 1);
      ivr_layer_destroy(1, 98);
      feed_report(ep, 2, next_op_seq, 0, 0, NULL, NULL, NULL);
      assert(!is_layer_blocked(97));
      ivr_layer_destroy(1, 97);
      feed_report(ep, 2, next_op_seq, 0, 0, NULL, NULL, NULL);
    }

    // [review t1] Real clock, no ticks and no reports after the failure: only the delayed-reset timer
    // can wake the UI. (t1) owed by the hard failure; (t1b) owed only by a refused write.
    {
      iv_remote_set_layer_cooldown_for_test(500.0, 2000.0, 0.0);  // real clock: timers armed, grace = 50 ms
      memcpy(oneshot_rect, rect, sizeof(oneshot_rect));
      assert(ivr_layer_render(1, 94, 16, 16, 1.0, rect, 1) == 1);
      uint32_t t1r[1] = {IV_OP_FAIL_LAYER_PENDING}, t1s[1] = {(uint32_t)next_op_seq}, t1l[1] = {94};
      int rr = outside_resets;
      oneshot_calls = 0;
      oneshot_retry_ok = -1;
      oneshot_layer = 94;
      feed_report(ep, 2, next_op_seq, 0, 1, t1r, t1s, t1l);
      if (!is_layer_blocked(94)) {
        fprintf(stderr, "[review t1] block window (500ms) expired early before waiting on timer\n");
        assert(0);
      }
      assert(outside_resets == rr);
      NSDate *deadline = [NSDate dateWithTimeIntervalSinceNow:5.0];
      while (oneshot_calls == 0 && deadline.timeIntervalSinceNow > 0)
        [NSRunLoop.currentRunLoop runUntilDate:[NSDate dateWithTimeIntervalSinceNow:0.01]];
      assert(oneshot_calls == 1 && oneshot_retry_ok == 1 && outside_resets == rr + 1);

      iv_remote_set_layer_cooldown_for_test(500.0, 2000.0, 0.0);
      assert(ivr_layer_render(1, 95, 16, 16, 1.0, rect, 1) == 1);
      layer_event_seq = next_op_seq;  // failure predates the last reset: block without an owed reset
      uint32_t t2r[1] = {IV_OP_FAIL_LAYER_PENDING}, t2s[1] = {(uint32_t)next_op_seq}, t2l[1] = {95};
      oneshot_layer = 0;
      feed_report(ep, 2, next_op_seq, 0, 1, t2r, t2s, t2l);
      if (!is_layer_blocked(95)) {
        fprintf(stderr, "[review t1b] block window (500ms) expired early before refused write\n");
        assert(0);
      }
      assert(reset_delayed_at_ms == 0);
      assert(ivr_layer_render(1, 95, 16, 16, 1.0, rect, 1) == 0);  // refused: now owed
      if (!is_layer_blocked(95)) {
        fprintf(stderr, "[review t1b] block window (500ms) expired early right after refused write\n");
        assert(0);
      }
      rr = outside_resets;
      oneshot_calls = 0;
      oneshot_retry_ok = -1;
      oneshot_layer = 95;
      deadline = [NSDate dateWithTimeIntervalSinceNow:5.0];
      while (oneshot_calls == 0 && deadline.timeIntervalSinceNow > 0)
        [NSRunLoop.currentRunLoop runUntilDate:[NSDate dateWithTimeIntervalSinceNow:0.01]];
      oneshot_layer = 0;
      assert(oneshot_calls == 1 && oneshot_retry_ok == 1 && outside_resets == rr + 1);
      ivr_layer_destroy(1, 94);
      ivr_layer_destroy(1, 95);
      feed_report(ep, 2, next_op_seq, 0, 0, NULL, NULL, NULL);
    }

    // Device restart re-bases fail_total: a later gap on the new instance is still detected.
    {
      iv_remote_set_layer_cooldown_for_test(50.0, 200.0, 11000.0);
      test_fail_total += 10;
      feed_report_ex(ep, 2, next_op_seq, dev_content_lost, 0, test_fail_total, 0, NULL, NULL, NULL, NULL);
      assert(dev_fail_total == test_fail_total);
      feed_report_ex(ep, 3, next_op_seq, 0, 0, 0, 0, NULL, NULL, NULL, NULL);  // new instance, fresh counters
      assert(dev_instance == 3 && dev_fail_total == 0);
      int rr = outside_resets;
      feed_report_ex(ep, 3, next_op_seq, 0, 0, 2, 0, NULL, NULL, NULL, NULL);  // 2 records lost on instance 3
      assert(outside_resets == rr + 1);
    }
    iv_remote_set_layer_cooldown_for_test(2000.0, 64000.0, 0.0);
  }

  ivr_detach(1);
}

static void mesh_draw_guest_tests(NSView *parent) {
  const float verts[4 * 4] = {
      0, 0, 0, 0,  16, 0, 1, 0,  16, 16, 1, 1,  0, 16, 0, 1,
  };
  const int32_t indices[6] = {0, 1, 2, 0, 2, 3};
  float cmd[24] = {0};
  cmd[0] = 0; cmd[1] = 6; cmd[2] = 0;
  cmd[3] = (float)(IV_LAYER_TEX_BASE + 501);
  cmd[7] = 1.0f; cmd[8] = 8; cmd[9] = 8; cmd[10] = 0.125f; cmd[11] = 0.125f;
  cmd[20] = 1; cmd[21] = 1; cmd[22] = 1;

  // (1) IV_CAP_MESH without IV_CAP_SHADER must be rejected by iv_remote_configure.
  iv_remote_sink bad = {.struct_size = sizeof(bad), .abi_version = IV_WIRE_V2,
                        .wake = notify, .packet = receive_packet, .capabilities = IV_CAP_MESH};
  assert(iv_remote_configure(&bad, epoch + 1) == IV_UNSUPPORTED);

  // (2) Without IV_CAP_MESH: ivr_mesh_supported()==0, sync==0, hook returns 0 and enqueues nothing!
  uint64_t ep_nomesh = epoch + 1;
  iv_remote_sink nomesh = {.struct_size = sizeof(nomesh), .abi_version = IV_WIRE_V2,
                           .wake = notify, .packet = receive_packet,
                           .capabilities = IV_CAP_SHADER | IV_CAP_LAYER};
  assert(iv_remote_configure(&nomesh, ep_nomesh) == IV_OK);
  assert(ivr_mesh_supported() == 0 && mesh_sync_val == 0);
  assert(ivr_attach((__bridge void *)parent, 0, 0) == 1);
  assert(ivr_mesh_draw_batch(1, 201, 16, 16, 1, verts, 4, indices, 6, cmd, 1) == 0);
  assert(unacked_ops.count == 0);
  ivr_detach(1);

  // (3) With IV_CAP_SHADER | IV_CAP_LAYER | IV_CAP_MESH:
  uint64_t ep = epoch + 1;
  iv_remote_sink cfg = {.struct_size = sizeof(cfg), .abi_version = IV_WIRE_V2,
                        .wake = notify, .packet = receive_packet,
                        .capabilities = IV_CAP_SHADER | IV_CAP_LAYER | IV_CAP_MESH};
  assert(iv_remote_configure(&cfg, ep) == IV_OK);
  assert(ivr_mesh_supported() == 1 && mesh_sync_val == 1);
  assert(ivr_attach((__bridge void *)parent, 0, 0) == 1);

  // (4) LAYER_DROP coalescing must stop at MESH_DRAW(L): [MESH(L), DROP(L), MESH(L), DROP(L)] all kept.
  assert(ivr_mesh_draw_batch(1, 210, 16, 16, 1, verts, 4, indices, 6, cmd, 1) == 1);
  ivr_layer_destroy(1, 210);
  assert(ivr_mesh_draw_batch(1, 210, 16, 16, 1, verts, 4, indices, 6, cmd, 1) == 1);
  ivr_layer_destroy(1, 210);
  assert(unacked_ops.count == 4);
  assert(unacked_ops[0]->op.kind == IV_OP_MESH_DRAW && unacked_ops[1]->op.kind == IV_OP_LAYER_DROP &&
         unacked_ops[2]->op.kind == IV_OP_MESH_DRAW && unacked_ops[3]->op.kind == IV_OP_LAYER_DROP);
  // Ack those 4 ops so window is clean.
  feed_report(ep, 3, next_op_seq, 0, 0, NULL, NULL, NULL);
  assert(unacked_ops.count == 0);

  // (5) All 4 unified layer-write failure reason codes on MESH_DRAW block only that layer + emit throttled reset:
  test_fail_total = 0;
  const uint32_t mesh_reasons[4] = {
      IV_OP_FAIL_LAYER_LIMIT, IV_OP_FAIL_LAYER_BUDGET,
      IV_OP_FAIL_LAYER_PENDING, IV_OP_FAIL_LAYER_INTERNAL,
  };
  for (int i = 0; i < 4; ++i) {
    iv_remote_set_layer_cooldown_for_test(50.0, 200.0, 5000.0 + i * 500.0);
    uint32_t lid = (uint32_t)(220 + i);
    assert(ivr_mesh_draw_batch(1, (int)lid, 16, 16, 1, verts, 4, indices, 6, cmd, 1) == 1);
    uint64_t qs = next_op_seq;
    int resets0 = outside_resets;
    uint32_t r[1] = {mesh_reasons[i]}, s1[1] = {(uint32_t)qs}, l1[1] = {lid};
    feed_report(ep, 3, qs, 0, 1, r, s1, l1);
    assert(is_layer_blocked((int)lid) && outside_resets == resets0 && reset_delayed_at_ms > 5000.0 + i * 500.0);
    assert(ivr_mesh_draw_batch(1, (int)lid, 16, 16, 1, verts, 4, indices, 6, cmd, 1) == 0);
    // Unrelated layer 230 is NOT blocked.
    assert(!is_layer_blocked(230));
    if (i == 0) {
      // Destroy while STILL blocked clears block immediately.
      ivr_layer_destroy(1, (int)lid);
      assert(!is_layer_blocked((int)lid));
      assert(ivr_mesh_draw_batch(1, (int)lid, 16, 16, 1, verts, 4, indices, 6, cmd, 1) == 1);
    } else {
      // Once block + grace expires, delayed reset fires once!
      layer_test_now_ms = 5060.0 + i * 500.0;
      flush_reset_tail();
      assert(!is_layer_blocked((int)lid) && outside_resets == resets0 + 1);
      ivr_layer_destroy(1, (int)lid);
      assert(!is_layer_blocked((int)lid));
      assert(ivr_mesh_draw_batch(1, (int)lid, 16, 16, 1, verts, 4, indices, 6, cmd, 1) == 1);
    }
    ivr_layer_destroy(1, (int)lid);
    feed_report(ep, 3, next_op_seq, 0, 0, NULL, NULL, NULL);
  }
  iv_remote_set_layer_cooldown_for_test(2000.0, 64000.0, 0.0);

  // (6) Hook return-value parity table: standalone validation vs remote guest hook.
  {
    float nan_verts[16];
    memcpy(nan_verts, verts, sizeof(verts));
    nan_verts[0] = NAN;
    int32_t neg_idx[6] = {0, 1, -1, 0, 2, 3};
    int32_t oob_idx[6] = {0, 1, 4, 0, 2, 3};
    float c_ic0[24], c_ic1[24], c_ic2[24], c_ic4[24], c_img[24], c_self[24], c_res[24];
    float c_oob_io[24], c_bm7[24], c_sm3[24], c_overlap[48], c_65[65 * 24];
    memcpy(c_ic0, cmd, sizeof(cmd)); c_ic0[1] = 0;
    memcpy(c_ic1, cmd, sizeof(cmd)); c_ic1[1] = 1;
    memcpy(c_ic2, cmd, sizeof(cmd)); c_ic2[1] = 2;
    memcpy(c_ic4, cmd, sizeof(cmd)); c_ic4[1] = 4;
    memcpy(c_img, cmd, sizeof(cmd)); c_img[3] = 7;
    memcpy(c_self, cmd, sizeof(cmd)); c_self[3] = (float)(IV_LAYER_TEX_BASE + 240);
    memcpy(c_res, cmd, sizeof(cmd)); c_res[23] = 1.0f;
    memcpy(c_oob_io, cmd, sizeof(cmd)); c_oob_io[0] = 4; c_oob_io[1] = 3;
    memcpy(c_bm7, cmd, sizeof(cmd)); c_bm7[5] = 7;
    memcpy(c_sm3, cmd, sizeof(cmd)); c_sm3[6] = 3;
    memcpy(c_overlap, cmd, sizeof(cmd)); memcpy(c_overlap + 24, cmd, sizeof(cmd));
    for (int i = 0; i < 65; ++i) {
      memcpy(c_65 + i * 24, cmd, sizeof(cmd));
      c_65[i * 24 + 1] = 3;
    }
    struct {
      const char *name;
      const float *v; int nv;
      const int32_t *idx; int ni;
      const float *c; int nc;
      int expect_standalone;
      int expect_remote;
    } tbl[] = {
      {"valid",            verts,     4, indices, 6, cmd,       1,  1, 1},
      {"ic=0",             verts,     4, indices, 6, c_ic0,     1,  0, 0},
      {"ic=1",             verts,     4, indices, 6, c_ic1,     1,  0, 0},
      {"ic=2",             verts,     4, indices, 6, c_ic2,     1,  0, 0},
      {"ic=4_non_mult3",   verts,     4, indices, 6, c_ic4,     1,  1, 0},
      {"n_cmds=0",         verts,     4, indices, 6, cmd,       0,  1, 0},
      {"n_verts=0",        verts,     0, indices, 0, cmd,       0,  1, 0},
      {"n_cmds=65",        verts,     4, indices, 6, c_65,      65, 1, 0},
      {"nan_vert",         nan_verts, 4, indices, 6, cmd,       1,  1, 0},
      {"image_tex0",       verts,     4, indices, 6, c_img,     1,  1, 0},
      {"self_ref_tex0",    verts,     4, indices, 6, c_self,    1,  0, 0},
      {"reserved_c23!=0",  verts,     4, indices, 6, c_res,     1,  1, 0},
      {"io+ic_oob",        verts,     4, indices, 6, c_oob_io,  1,  0, 0},
      {"idx_oob",          verts,     4, oob_idx, 6, cmd,       1,  0, 0},
      {"neg_idx",          verts,     4, neg_idx, 6, cmd,       1,  0, 0},
      {"bm=7",             verts,     4, indices, 6, c_bm7,     1,  0, 0},
      {"sm=3",             verts,     4, indices, 6, c_sm3,     1,  0, 0},
      {"sum_ic_exceeds",   verts,     4, indices, 6, c_overlap, 2,  1, 0},
    };
    for (size_t i = 0; i < sizeof(tbl) / sizeof(tbl[0]); ++i) {
      int sa = apple_mesh_validate_standalone(IV_LAYER_TEX_BASE, 240, 16, 16,
                                              tbl[i].v, tbl[i].nv, tbl[i].idx, tbl[i].ni, tbl[i].c, tbl[i].nc);
      int rm = ivr_mesh_draw_batch(1, 240, 16, 16, 1, tbl[i].v, tbl[i].nv, tbl[i].idx, tbl[i].ni, tbl[i].c, tbl[i].nc);
      assert(sa == tbl[i].expect_standalone);
      assert(rm == tbl[i].expect_remote);
    }
    ivr_layer_destroy(1, 240);
    feed_report(ep, 3, next_op_seq, 0, 0, NULL, NULL, NULL);
  }

  // (7) HOL unblocking:
  //     (7a) Unsent head MESH_DRAW (~2.097 MB) + max scene (24576 inst) -> replaced in place at the
  //          same seq by LAYER_DROP(250), ships immediately (op_count == 1), layer 250 blocked + reset,
  //          and subsequent op ships cleanly!
  {
    iv_remote_set_layer_cooldown_for_test(50.0, 200.0, 9000.0);
    const uint32_t big_vc = 131060;  // 2,097,116 B (36 B under 2 MiB op cap)
    float *big_v = calloc(big_vc * 4, sizeof(float));
    assert(big_v);
    assert(ivr_mesh_draw_batch(1, 250, 16, 16, 1, big_v, (int)big_vc, indices, 6, cmd, 1) == 1);
    uint64_t hol_seq = next_op_seq;
    assert(hol_seq > sent_op_seq);
    assert(ivr_mesh_draw_batch(1, 251, 16, 16, 1, verts, 4, indices, 6, cmd, 1) == 1);
    assert(unacked_ops.count == 2);
    static float huge_scene[IV_MAX_INSTANCES][IV_INSTANCE_FLOATS];
    memset(huge_scene, 0, sizeof(huge_scene));
    for (int i = 0; i < IV_MAX_INSTANCES; ++i) {
      huge_scene[i][2] = 2; huge_scene[i][3] = 2; huge_scene[i][11] = 1;
      huge_scene[i][18] = 100; huge_scene[i][19] = 100;
    }
    int r0_cnt = outside_resets;
    IVSurface *s = surfaces[@(1)];
    assert(s && s->host);
    assert(iv_host_begin(s->host, 0, &s->target_bounds, &frame) == IV_OK);
    current = drawing = s;
    s->full = s->pending = 0;
    frame_lost = mb_render_atlas_lost_bumps();
    frame_text_gen = mb_text_generation_now();
    ivr_present(*huge_scene, IV_MAX_INSTANCES, 0, 0, 0);
    current = nil;
    assert(result == IV_OK);
    assert(received[1].instance_count == IV_MAX_INSTANCES && received[1].op_count == 1);
    assert(unacked_ops[0]->seq == hol_seq && unacked_ops[0]->op.kind == IV_OP_LAYER_DROP &&
           unacked_ops[0]->op.u.layer_drop.layer == 250);
    assert(is_layer_blocked(250) && outside_resets == r0_cnt && reset_delayed_at_ms == 9060.0);
    // HOL block is transient (NOT persistent): an unrelated LAYER_DROP ack must NOT unblock 250.
    assert(ivr_mesh_draw_batch(1, 259, 16, 16, 1, verts, 4, indices, 6, cmd, 1) == 1);
    ivr_layer_destroy(1, 259);
    feed_report(ep, 3, next_op_seq, 0, 0, NULL, NULL, NULL);
    assert(is_layer_blocked(250));
    layer_test_now_ms = 9060.0;
    flush_reset_tail();
    assert(!is_layer_blocked(250) && outside_resets == r0_cnt + 1);
    iv_remote_retire(&last[1], IV_RELEASED);
    // Ack & clean up 250/251, and verify window byte accounting stays exact after HOL replacement.
    ivr_layer_destroy(1, 250);
    ivr_layer_destroy(1, 251);
    feed_report(ep, 3, next_op_seq, 0, 0, NULL, NULL, NULL);
    assert(unacked_ops.count == 0 && unacked_op_bytes == 0);

    // (7a-ii) HOL respects layer_event_seq watermark: if head->seq <= layer_event_seq,
    //         head is replaced and blocked, but no delayed reset is armed.
    iv_remote_set_layer_cooldown_for_test(50.0, 200.0, 9200.0);
    assert(ivr_mesh_draw_batch(1, 254, 16, 16, 1, big_v, (int)big_vc, indices, 6, cmd, 1) == 1);
    layer_event_seq = next_op_seq;
    assert(iv_host_begin(s->host, 0, &s->target_bounds, &frame) == IV_OK);
    current = drawing = s;
    s->full = s->pending = 0;
    frame_lost = mb_render_atlas_lost_bumps();
    frame_text_gen = mb_text_generation_now();
    ivr_present(*huge_scene, IV_MAX_INSTANCES, 0, 0, 0);
    current = nil;
    assert(result == IV_OK && is_layer_blocked(254) && reset_delayed_at_ms == 0);
    iv_remote_retire(&last[1], IV_RELEASED);
    ivr_layer_destroy(1, 254);
    feed_report(ep, 3, next_op_seq, 0, 0, NULL, NULL, NULL);

    // (7a-iii) Image-upload pressure (NOT head+scene > 8 MiB) must NOT trigger HOL replacement!
    iv_remote_set_layer_cooldown_for_test(50.0, 200.0, 9400.0);
    last_frame_lost = mb_render_atlas_lost_bumps();
    last_frame_text_gen = mb_text_generation_now();
    {
      NSMutableData *img_big = [NSMutableData dataWithLength:16 + 2048 * 1023 * 4];
      uint8_t *raw = img_big.mutableBytes;
      memcpy(raw, "MBRAWPRE", 8);
      raw[9] = 8; raw[12] = 255; raw[13] = 3;
      int huge_img = ivr_image_load(raw, (int)img_big.length, 0);
      await_image(huge_img);
      // Frame 1 binds huge_img on surface 1.
      float one_img[IV_INSTANCE_FLOATS] = {0};
      one_img[2] = 10; one_img[3] = 10; one_img[5] = 4; one_img[11] = 1;
      one_img[18] = 10; one_img[19] = 10; one_img[20] = (float)huge_img;
      assert(iv_host_begin(s->host, 0, &s->target_bounds, &frame) == IV_OK);
      current = drawing = s;
      s->full = s->pending = 0;
      frame_lost = mb_render_atlas_lost_bumps();
      frame_text_gen = mb_text_generation_now();
      ivr_present(one_img, 1, 0, 0, 0);
      current = nil;
      assert(result == IV_OK);
      iv_remote_retire(&last[1], IV_RELEASED);
      // Queue a small LAYER_RENDER on layer 257, then present a moderate scene (without huge_img)
      // that forces IV_LIMIT until huge_img is evicted -> head 257 must NOT be sacrificed!
      float small_rect[IV_INSTANCE_FLOATS] = {0};
      small_rect[2] = 16; small_rect[3] = 16; small_rect[5] = 4; small_rect[11] = 1;
      small_rect[18] = 16; small_rect[19] = 16;
      assert(ivr_layer_render(1, 257, 16, 16, 1.0, small_rect, 1) == 1);
      // Resize forces a full resource replay of huge_img alongside the new scene, hitting IV_LIMIT
      // with op_count == 1 -> head 257 must NOT be sacrificed (evict_image must run instead)!
      assert(iv_remote_resize(1, 101, 100, 1) == IV_OK);
      int r_p1 = outside_resets;
      assert(iv_host_begin(s->host, 0, &s->target_bounds, &frame) == IV_OK);
      current = drawing = s;
      s->full = 1; s->pending = 0;
      frame_lost = mb_render_atlas_lost_bumps();
      frame_text_gen = mb_text_generation_now();
      ivr_present(*huge_scene, IV_MAX_UPDATES, 0, 0, 0);
      current = nil;
      assert(result == IV_OK);
      assert(unacked_ops.count == 1 && unacked_ops[0]->op.kind == IV_OP_LAYER_RENDER);
      assert(!is_layer_blocked(257) && outside_resets == r_p1 && reset_delayed_at_ms == 0);
      iv_remote_retire(&last[1], IV_RELEASED);
      assert(iv_remote_resize(1, 100, 100, 1) == IV_OK);
      ivr_image_free(huge_img);
      ivr_layer_destroy(1, 257);
      feed_report(ep, 3, next_op_seq, 0, 0, NULL, NULL, NULL);
    }

    // (7b) Already-sent head MESH_DRAW (seq <= sent_op_seq) + max scene MUST NOT be replaced!
    assert(ivr_mesh_draw_batch(1, 252, 16, 16, 1, big_v, (int)big_vc, indices, 6, cmd, 1) == 1);
    free(big_v);
    sent_op_seq = next_op_seq;  // simulate already sent in an earlier packet!
    assert(iv_host_begin(s->host, 0, &s->target_bounds, &frame) == IV_OK);
    current = drawing = s;
    s->full = s->pending = 0;
    frame_lost = mb_render_atlas_lost_bumps();
    frame_text_gen = mb_text_generation_now();
    ivr_present(*huge_scene, IV_MAX_INSTANCES, 0, 0, 0);
    current = nil;
    assert(result == IV_OK);
    assert(received[1].op_count == 0);
    assert(unacked_ops.count == 1 && unacked_ops[0]->op.kind == IV_OP_MESH_DRAW);
    iv_remote_retire(&last[1], IV_RELEASED);
    ivr_layer_destroy(1, 252);
    feed_report(ep, 3, next_op_seq, 0, 0, NULL, NULL, NULL);
    iv_remote_set_layer_cooldown_for_test(2000.0, 64000.0, 0.0);
  }

  // (8) MESH_DRAW covers an earlier failed write on the same layer in acked_batch,
  //     plus 12-frame storm bound across all 3 layer write ops (SHADER_RUN + LAYER_RENDER + MESH_DRAW)
  //     with UI destroying and recreating layers on every reset -> resets <= 2 over 12 frames.
  {
    iv_remote_set_layer_cooldown_for_test(500.0, 2000.0, 12000.0);
    last_frame_lost = mb_render_atlas_lost_bumps();
    last_frame_text_gen = mb_text_generation_now();
    const char *src = "float4 invar_frag(float2 uv) { return float4(1,0,0,1); }";
    assert(ivr_shader_create(1, 90, src, (int)strlen(src)) == 1);
    feed_report(ep, 3, next_op_seq, 0, 0, NULL, NULL, NULL);
    float rect[IV_INSTANCE_FLOATS] = {0};
    rect[2] = 16; rect[3] = 16; rect[5] = 4; rect[11] = 1; rect[18] = 16; rect[19] = 16;
    // Cross-op coverage by MESH_DRAW: LAYER_RENDER fails on 255, newer MESH_DRAW on 255 succeeds in same batch.
    assert(ivr_layer_render(1, 255, 16, 16, 1.0, rect, 1) == 1);
    uint64_t cov_s1 = next_op_seq;
    assert(ivr_mesh_draw_batch(1, 255, 16, 16, 1, verts, 4, indices, 6, cmd, 1) == 1);
    uint64_t cov_s2 = next_op_seq;
    int r_cov = outside_resets;
    uint32_t rc[1] = {IV_OP_FAIL_LAYER_PENDING}, sc[1] = {(uint32_t)cov_s1}, lc[1] = {255};
    feed_report(ep, 3, cov_s2, 0, 1, rc, sc, lc);
    assert(!is_layer_blocked(255) && outside_resets == r_cov);
    ivr_layer_destroy(1, 255);
    feed_report(ep, 3, next_op_seq, 0, 0, NULL, NULL, NULL);
    // Non-clear MESH_DRAW (clear=0) MUST preserve flags=0 and MUST NOT cover an earlier failed CLEAR write!
    assert(ivr_mesh_draw_batch(1, 256, 16, 16, 1, verts, 4, indices, 6, cmd, 1) == 1);
    uint64_t nc_s1 = next_op_seq;
    assert(ivr_mesh_draw_batch(1, 256, 16, 16, 0, verts, 4, indices, 6, cmd, 1) == 1);
    assert((unacked_ops.lastObject->op.u.mesh_draw.flags & IV_MESH_FLAG_CLEAR) == 0);
    uint64_t nc_s2 = next_op_seq;
    int r_nc = outside_resets;
    uint32_t rnc[1] = {IV_OP_FAIL_LAYER_PENDING}, snc[1] = {(uint32_t)nc_s1}, lnc[1] = {256};
    feed_report(ep, 3, nc_s2, 0, 1, rnc, snc, lnc);
    assert(is_layer_blocked(256) && outside_resets == r_nc && reset_delayed_at_ms > 12000.0);
    ivr_layer_destroy(1, 256);
    feed_report(ep, 3, next_op_seq, 0, 0, NULL, NULL, NULL);

    // 12-frame storm bound across all 3 layer write ops (SHADER_RUN + LAYER_RENDER + MESH_DRAW)
    // with base=100ms, 12 frames x 16ms (= 192ms, spanning past unblock+grace so delayed resets fire)
    // and UI destroying/recreating layers on every reset -> 1 <= total_resets <= 2!
    iv_remote_set_layer_cooldown_for_test(100.0, 2000.0, 14000.0);
    int r_start = outside_resets;
    int seen_resets = outside_resets;
    for (int f = 0; f < 12; ++f) {
      layer_test_now_ms = 14000.0 + f * 16.0;
      flush_reset_tail();
      if (outside_resets != seen_resets) {
        seen_resets = outside_resets;
        ivr_layer_destroy(1, 260);
        ivr_layer_destroy(1, 261);
        ivr_layer_destroy(1, 262);
      }
      uint32_t rs[3], ss[3], ls[3];
      uint32_t nf = 0;
      if (ivr_shader_run(1, 90, 260, 16, 16, NULL, 0, NULL, 0, 0) == 1) {
        rs[nf] = IV_OP_FAIL_LAYER_BUDGET; ss[nf] = (uint32_t)next_op_seq; ls[nf] = 260; nf++;
      }
      if (ivr_layer_render(1, 261, 16, 16, 1.0, rect, 1) == 1) {
        rs[nf] = IV_OP_FAIL_LAYER_BUDGET; ss[nf] = (uint32_t)next_op_seq; ls[nf] = 261; nf++;
      }
      if (ivr_mesh_draw_batch(1, 262, 16, 16, 1, verts, 4, indices, 6, cmd, 1) == 1) {
        rs[nf] = IV_OP_FAIL_LAYER_BUDGET; ss[nf] = (uint32_t)next_op_seq; ls[nf] = 262; nf++;
      }
      if (f == 0) assert(nf == 3);
      feed_report(ep, 3, next_op_seq, 0, nf, nf ? rs : NULL, nf ? ss : NULL, nf ? ls : NULL);
    }
    int total_resets = outside_resets - r_start;
    // Per-frame storm: grace window lets per-frame retries settle without triggering wasted resets.
    assert(total_resets == 0);
    // Persistent storm with LAYER_DROP acks on each reset across 12 frames: resets bounded in [1, 2].
    iv_remote_set_layer_cooldown_for_test(500.0, 2000.0, 15000.0);
    assert(ivr_layer_render(1, 269, 16, 16, 1.0, rect, 1) == 1);
    feed_report(ep, 3, next_op_seq, 0, 0, NULL, NULL, NULL);
    r_start = outside_resets;
    seen_resets = outside_resets;
    for (int f = 0; f < 12; ++f) {
      layer_test_now_ms = 15000.0 + f * 16.0;
      flush_reset_tail();
      if (outside_resets != seen_resets) {
        seen_resets = outside_resets;
        ivr_layer_destroy(1, 260);
        ivr_layer_destroy(1, 261);
        ivr_layer_destroy(1, 262);
      }
      uint32_t rs[3], ss[3], ls[3];
      uint32_t nf = 0;
      if (ivr_shader_run(1, 90, 260, 16, 16, NULL, 0, NULL, 0, 0) == 1) {
        rs[nf] = IV_OP_FAIL_LAYER_BUDGET; ss[nf] = (uint32_t)next_op_seq; ls[nf] = 260; nf++;
      }
      if (ivr_layer_render(1, 261, 16, 16, 1.0, rect, 1) == 1) {
        rs[nf] = IV_OP_FAIL_LAYER_BUDGET; ss[nf] = (uint32_t)next_op_seq; ls[nf] = 261; nf++;
      }
      if (ivr_mesh_draw_batch(1, 262, 16, 16, 1, verts, 4, indices, 6, cmd, 1) == 1) {
        rs[nf] = IV_OP_FAIL_LAYER_BUDGET; ss[nf] = (uint32_t)next_op_seq; ls[nf] = 262; nf++;
      }
      if (f == 1) ivr_layer_destroy(1, 269);  // unrelated LAYER_DROP ack promotes persistent resets
      feed_report(ep, 3, next_op_seq, 0, nf, nf ? rs : NULL, nf ? ss : NULL, nf ? ls : NULL);
    }
    total_resets = outside_resets - r_start;
    assert(total_resets >= 1 && total_resets <= 2);

    // Multi-cycle storm bound (>= 3 global cooldown cycles: 50 -> 100 -> 200 ms, then quiet fallback -> 50 ms):
    {
      iv_remote_set_layer_cooldown_for_test(50.0, 200.0, 20000.0);
      int cyc_r = outside_resets;
      // Cycle 1 [20000, 20050): immediate + 1 tail = 2 resets, cooldown doubles 50 -> 100.
      feed_report_ex(ep, 3, next_op_seq, 0, IV_REPORT_FLAG_OVERFLOW, test_fail_total, 0, NULL, NULL, NULL, NULL);
      layer_test_now_ms = 20010.0;
      feed_report_ex(ep, 3, next_op_seq, 0, IV_REPORT_FLAG_OVERFLOW, test_fail_total, 0, NULL, NULL, NULL, NULL);
      assert(outside_resets - cyc_r == 1 && reset_pending_tail);
      layer_test_now_ms = 20050.0;
      flush_reset_tail();
      assert(outside_resets - cyc_r == 2 && reset_cooldown_ms == 100.0);
      // Cycle 2 [20050, 20150): 1 tail = +1 reset (<= 2), cooldown doubles 100 -> 200.
      cyc_r = outside_resets;
      layer_test_now_ms = 20080.0;
      feed_report_ex(ep, 3, next_op_seq, 0, IV_REPORT_FLAG_OVERFLOW, test_fail_total, 0, NULL, NULL, NULL, NULL);
      assert(outside_resets - cyc_r == 0 && reset_pending_tail);
      layer_test_now_ms = 20150.0;
      flush_reset_tail();
      assert(outside_resets - cyc_r == 1 && reset_cooldown_ms == 200.0);
      // Cycle 3 [20150, 20350): 1 tail = +1 reset (<= 2), cooldown caps at 200.
      cyc_r = outside_resets;
      layer_test_now_ms = 20200.0;
      feed_report_ex(ep, 3, next_op_seq, 0, IV_REPORT_FLAG_OVERFLOW, test_fail_total, 0, NULL, NULL, NULL, NULL);
      layer_test_now_ms = 20350.0;
      flush_reset_tail();
      assert(outside_resets - cyc_r == 1 && reset_cooldown_ms == 200.0);
      // Exit cooldown at 20550, quiet >= 2*200 -> 21000 -> fallback to base 50 ms!
      layer_test_now_ms = 20550.0;
      flush_reset_tail();
      layer_test_now_ms = 21000.0;
      cyc_r = outside_resets;
      feed_report_ex(ep, 3, next_op_seq, 0, IV_REPORT_FLAG_OVERFLOW, test_fail_total, 0, NULL, NULL, NULL, NULL);
      assert(outside_resets - cyc_r == 1 && reset_cooldown_ms == 50.0);
    }
    ivr_layer_destroy(1, 260);
    ivr_layer_destroy(1, 261);
    ivr_layer_destroy(1, 262);
    feed_report(ep, 3, next_op_seq, 0, 0, NULL, NULL, NULL);
    // [review c2] An accepted non-CLEAR MESH_DRAW must not cancel the owed full redraw of a target
    // whose content the hard failure removed (it draws over a fresh, cleared target).
    {
      iv_remote_set_layer_cooldown_for_test(250.0, 2000.0, 30000.0);  // grace = 50 ms
      assert(ivr_mesh_draw_batch(1, 270, 16, 16, 1, verts, 4, indices, 6, cmd, 1) == 1);
      uint32_t c2r[1] = {IV_OP_FAIL_LAYER_PENDING}, c2s[1] = {(uint32_t)next_op_seq}, c2l[1] = {270};
      int rr = outside_resets;
      feed_report(ep, 3, next_op_seq, 0, 1, c2r, c2s, c2l);  // blocked until 30250, owes a reset at 30300
      assert(is_layer_blocked(270) && outside_resets == rr);
      layer_test_now_ms = 30260.0;  // unblocked, inside the grace
      assert(ivr_mesh_draw_batch(1, 270, 16, 16, 0, verts, 4, indices, 6, cmd, 1) == 1);  // non-CLEAR
      layer_test_now_ms = 30400.0;
      flush_reset_tail();
      assert(outside_resets == rr + 1);  // the owed full redraw still goes out
      ivr_layer_destroy(1, 270);
      feed_report(ep, 3, next_op_seq, 0, 0, NULL, NULL, NULL);
    }
    // [review g12] A non-CLEAR MESH_DRAW in the unacked window must not cover an earlier failure.
    {
      iv_remote_set_layer_cooldown_for_test(250.0, 2000.0, 31000.0);
      assert(ivr_mesh_draw_batch(1, 271, 16, 16, 1, verts, 4, indices, 6, cmd, 1) == 1);
      uint64_t s_fail = next_op_seq;
      assert(ivr_mesh_draw_batch(1, 271, 16, 16, 0, verts, 4, indices, 6, cmd, 1) == 1);  // unacked non-CLEAR
      uint32_t g12r[1] = {IV_OP_FAIL_LAYER_PENDING}, g12s[1] = {(uint32_t)s_fail}, g12l[1] = {271};
      feed_report(ep, 3, s_fail, 0, 1, g12r, g12s, g12l);  // ack only s_fail; non-CLEAR remains unacked
      assert(is_layer_blocked(271));  // non-CLEAR in unacked window must NOT cover s_fail
      ivr_layer_destroy(1, 271);
      feed_report(ep, 3, next_op_seq, 0, 0, NULL, NULL, NULL);
    }
    // [review c3] Behavioral: a target whose owed reset matures while re-blocked by a pre-watermark
    // late failure keeps its owed reset across the tail reset and is redrawn once the new block ends.
    {
      iv_remote_set_layer_cooldown_for_test(250.0, 2000.0, 32000.0);  // grace = 50 ms
      assert(ivr_mesh_draw_batch(1, 272, 16, 16, 1, verts, 4, indices, 6, cmd, 1) == 1);
      uint64_t s1 = next_op_seq;
      assert(ivr_mesh_draw_batch(1, 272, 16, 16, 0, verts, 4, indices, 6, cmd, 1) == 1);  // non-CLEAR: does not cover s1
      uint64_t s2 = next_op_seq;
      uint32_t r1[1] = {IV_OP_FAIL_LAYER_PENDING}, q1[1] = {(uint32_t)s1}, l1[1] = {272};
      feed_report(ep, 3, s1, 0, 1, r1, q1, l1);  // blocked [32000, 32250), owed at 32300
      layer_test_now_ms = 32010.0;  // immediate reset -> layer_event_seq >= s2; cooldown until 32260
      feed_report_ex(ep, 3, s1, dev_content_lost, IV_REPORT_FLAG_OVERFLOW, test_fail_total, 0, NULL, NULL, NULL, NULL);
      layer_test_now_ms = 32015.0;  // arm tail due at 32260
      feed_report_ex(ep, 3, s1, dev_content_lost, IV_REPORT_FLAG_OVERFLOW, test_fail_total, 0, NULL, NULL, NULL, NULL);
      layer_test_now_ms = 32255.0;  // pre-watermark late failure re-blocks 272 past 32300 (until 32755)
      uint32_t r2[1] = {IV_OP_FAIL_LAYER_PENDING}, q2[1] = {(uint32_t)s2}, l2[1] = {272};
      feed_report(ep, 3, s2, 0, 1, r2, q2, l2);
      int rr = outside_resets;
      oneshot_calls = 0; oneshot_retry_ok = -1; oneshot_layer = 272;
      layer_test_now_ms = 32310.0;  // tail reset fires while 272 still blocked (refused)
      flush_reset_tail();
      assert(outside_resets == rr + 1 && oneshot_calls == 1 && oneshot_retry_ok == 0);
      for (int k = 1; k <= 20; ++k) { layer_test_now_ms = 32310.0 + 100.0 * k; flush_reset_tail(); }
      oneshot_layer = 0;
      assert(oneshot_retry_ok == 1 && outside_resets == rr + 2);
      ivr_layer_destroy(1, 272);
      feed_report(ep, 3, next_op_seq, 0, 0, NULL, NULL, NULL);
    }
    iv_remote_set_layer_cooldown_for_test(2000.0, 64000.0, 0.0);
  }

  ivr_detach(1);
}

int main(void) {
  @autoreleasepool {
    iv_remote_sink cfg = {sizeof(cfg), IV_WIRE_V1, NULL, notify, receive_packet};
    NSView *parent = [[NSView alloc] initWithFrame:NSMakeRect(0, 0, 100, 100)];
    assert(iv_remote_configure(&cfg, 1) == IV_OK);
    assert(ivr_attach((__bridge void *)parent, 0, 0) == 1);
    iv_remote_set_diagnostic(diagnostic, &failed);
    scanout();
    pressure();
    accessibility();
    pictures((__bridge void *)parent);
    iv_remote_set_diagnostic(NULL, NULL);
    ivr_detach(1);
    layer_render_atlas_and_reasons(parent);
    mesh_draw_guest_tests(parent);
    puts("delayed receipts, diagnostics, retained images, atlas and byte pressure, AX deltas, layer_render atlas/reasons, mesh_draw guest/parity and idle wake ok");
  }
}
