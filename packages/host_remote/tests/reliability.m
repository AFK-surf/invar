#include <assert.h>
#define IV_REMOTE_TEST_COOLDOWN 1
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
void ivr_outside(int kind, int b, int c) {
  if (kind == 22) outside_resets++;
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

static void feed_report(uint64_t rep_epoch, uint64_t rep_inst, uint64_t rep_ops, uint64_t rep_lost,
                        uint32_t count, const uint32_t *reasons, const uint32_t *fields, const uint32_t *layers) {
  uint8_t buf[40 + 12 * 8];
  assert(count <= 8);
  put32_le(buf, IV_REPORT_V1);
  put32_le(buf + 4, count);
  put64_le(buf + 8, rep_epoch);
  put64_le(buf + 16, rep_inst);
  put64_le(buf + 24, rep_ops);
  put64_le(buf + 32, rep_lost);
  for (uint32_t i = 0; i < count; ++i) {
    uint8_t *p = buf + 40 + 12 * i;
    put32_le(p, reasons[i]);
    put32_le(p + 4, fields[i]);
    put32_le(p + 8, layers[i]);
  }
  iv_remote_ops_report(buf, 40 + 12 * count);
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

  // (6) Same layer written by SHADER_RUN and LAYER_RENDER (even with prog_id == layer_render seq_lo):
  //     (a) SHADER_RUN fails with IV_OP_FAIL_LAYER_BUDGET -> rejects layer for SHADER_RUN only,
  //         does NOT block LAYER_RENDER or trigger reset.
  const char *msl = "fragment float4 invar_frag(InvarFrag in [[stage_in]]) { return float4(1,0,0,1); }";
  int colliding_prog = (int)(next_op_seq + 3);  // matches upcoming LAYER_RENDER seq_lo!
  assert(ivr_shader_create(1, colliding_prog, msl, (int)strlen(msl)) == 1);
  assert(ivr_shader_run(1, colliding_prog, 77, 16, 16, NULL, 0, NULL, 0, 0) == 1);
  assert(ivr_layer_render(1, 77, 16, 16, 1.0, rect, 1) == 1);
  uint64_t lr_seq1 = next_op_seq;
  assert((uint32_t)lr_seq1 == (uint32_t)colliding_prog);
  int resets_before = outside_resets;
  uint32_t r_sr[1] = {IV_OP_FAIL_LAYER_BUDGET};
  uint32_t f_sr[1] = {(uint32_t)colliding_prog};
  uint32_t l_sr[1] = {77};
  feed_report(ep, 2, lr_seq1, 0, 1, r_sr, f_sr, l_sr);
  assert([rejected_layers containsObject:@77]);
  assert(ivr_shader_run(1, colliding_prog, 77, 16, 16, NULL, 0, NULL, 0, 0) == 0);
  assert(!layer_blocked && outside_resets == resets_before);
  assert(ivr_layer_render(1, 77, 16, 16, 1.0, rect, 1) == 1);

  //     (b) LAYER_RENDER fails with IV_OP_FAIL_LAYER_RENDER_BUDGET -> blocks LAYER_RENDER + 1 reset,
  //         does NOT add layer 77 to rejected_layers (SHADER_RUN on 77 still succeeds).
  ivr_layer_destroy(1, 77);
  feed_report(ep, 2, next_op_seq, 0, 0, NULL, NULL, NULL);
  assert(![rejected_layers containsObject:@77]);
  assert(ivr_shader_run(1, colliding_prog, 77, 16, 16, NULL, 0, NULL, 0, 0) == 1);
  assert(ivr_layer_render(1, 77, 16, 16, 1.0, rect, 1) == 1);
  uint64_t lr_seq2 = next_op_seq;
  resets_before = outside_resets;
  uint32_t r_lr[1] = {IV_OP_FAIL_LAYER_RENDER_BUDGET};
  uint32_t f_lr[1] = {(uint32_t)lr_seq2};
  uint32_t l_lr[1] = {77};
  feed_report(ep, 2, lr_seq2, 0, 1, r_lr, f_lr, l_lr);
  assert(layer_blocked && outside_resets == resets_before + 1);
  assert(ivr_layer_render(1, 77, 16, 16, 1.0, rect, 1) == 0);
  assert(![rejected_layers containsObject:@77]);
  assert(ivr_shader_run(1, colliding_prog, 77, 16, 16, NULL, 0, NULL, 0, 0) == 1);

  // (7) Cooldown backoff, drop_unblocks gating, success-no-reset, and quiet-period fallback
  //     using 50 ms base / 200 ms max (test-only setter, not exported from guest dylib).
  {
    iv_remote_set_layer_cooldown_for_test(50.0, 200.0, 1000.0);
    // (7a) 1st failure after quiet period at t=1000: blocked (50 ms), drop_unblocks == YES -> LAYER_DROP ack unblocks immediately.
    assert(ivr_layer_render(1, 80, 16, 16, 1.0, rect, 1) == 1);
    uint64_t s1 = next_op_seq;
    uint32_t r1[1] = {IV_OP_FAIL_LAYER_CONTENT}, f1[1] = {(uint32_t)s1}, l1[1] = {80};
    feed_report(ep, 2, s1, 0, 1, r1, f1, l1);
    assert(layer_blocked && layer_drop_unblocks && layer_cooldown_ms == 100.0);
    assert(ivr_layer_render(1, 80, 16, 16, 1.0, rect, 1) == 0);
    ivr_layer_destroy(1, 80);
    feed_report(ep, 2, next_op_seq, 0, 0, NULL, NULL, NULL);
    assert(!layer_blocked && !layer_drop_unblocks);

    // (7b) Immediate 2nd failure at t=1010: blocked (100 ms -> until 1110), drop_unblocks == NO -> LAYER_DROP ack MUST NOT unblock!
    layer_test_now_ms = 1010.0;
    assert(ivr_layer_render(1, 80, 16, 16, 1.0, rect, 1) == 1);
    uint64_t s2 = next_op_seq;
    uint32_t f2[1] = {(uint32_t)s2};
    feed_report(ep, 2, s2, 0, 1, r1, f2, l1);
    assert(layer_blocked && !layer_drop_unblocks && layer_cooldown_ms == 200.0);
    ivr_layer_destroy(1, 80);
    feed_report(ep, 2, next_op_seq, 0, 0, NULL, NULL, NULL);
    assert(layer_blocked);
    assert(ivr_layer_render(1, 80, 16, 16, 1.0, rect, 1) == 0);
    // Still blocked at +99 ms (1109 < 1110), unblocked at +100 ms (1110).
    layer_test_now_ms = 1109.0;
    assert(ivr_layer_render(1, 80, 16, 16, 1.0, rect, 1) == 0);
    layer_test_now_ms = 1110.0;
    assert(ivr_layer_render(1, 80, 16, 16, 1.0, rect, 1) == 1);

    // (7c) Successful LAYER_RENDER ack MUST NOT reset cooldown (stays 200 ms, NOT 50 ms).
    feed_report(ep, 2, next_op_seq, 0, 0, NULL, NULL, NULL);
    assert(layer_cooldown_ms == 200.0);
    layer_test_now_ms = 1120.0;
    assert(ivr_layer_render(1, 80, 16, 16, 1.0, rect, 1) == 1);
    uint64_t s3 = next_op_seq;
    uint32_t f3[1] = {(uint32_t)s3};
    feed_report(ep, 2, s3, 0, 1, r1, f3, l1);
    assert(layer_blocked && !layer_drop_unblocks && layer_cooldown_ms == 200.0);
    // Still blocked at +199 ms (1319 < 1320; would be unblocked at 1170 if success had reset cooldown to 50 ms!).
    layer_test_now_ms = 1319.0;
    assert(ivr_layer_render(1, 80, 16, 16, 1.0, rect, 1) == 0);
    layer_test_now_ms = 1320.0;
    assert(ivr_layer_render(1, 80, 16, 16, 1.0, rect, 1) == 1);

    // (7d) Quiet period (>= 2 * cooldown = 400 ms since s3 fail at t=1120 -> t=1520):
    //      cooldown falls back to base (50 ms) and drop_unblocks is restored to YES!
    layer_test_now_ms = 1520.0;
    uint64_t s4 = next_op_seq;
    uint32_t f4[1] = {(uint32_t)s4};
    feed_report(ep, 2, s4, 0, 1, r1, f4, l1);
    assert(layer_blocked && layer_drop_unblocks && layer_cooldown_ms == 100.0);
    ivr_layer_destroy(1, 80);
    feed_report(ep, 2, next_op_seq, 0, 0, NULL, NULL, NULL);
    assert(!layer_blocked);
    iv_remote_set_layer_cooldown_for_test(2000.0, 64000.0, 0.0);
  }

  // (8) N-a: multiple LAYER_RENDER ops already queued before an event fail across separate reports ->
  //     only 1 reset, 1 cooldown doubling, unchanged blocked_until & drop_unblocks; a strictly newer
  //     op (seq > layer_event_seq) failing afterwards starts the 2nd event.
  {
    iv_remote_set_layer_cooldown_for_test(50.0, 200.0, 2000.0);
    assert(ivr_layer_render(1, 81, 16, 16, 1.0, rect, 1) == 1);
    uint64_t q1 = next_op_seq;
    assert(ivr_layer_render(1, 82, 16, 16, 1.0, rect, 1) == 1);
    uint64_t q2 = next_op_seq;
    assert(ivr_layer_render(1, 83, 16, 16, 1.0, rect, 1) == 1);
    uint64_t q3 = next_op_seq;

    int resets0 = outside_resets;
    uint32_t rc[1] = {IV_OP_FAIL_LAYER_CONTENT};
    uint32_t f1[1] = {(uint32_t)q1}, l1[1] = {81};
    feed_report(ep, 2, q1, 0, 1, rc, f1, l1);
    assert(outside_resets == resets0 + 1);
    assert(layer_blocked && layer_drop_unblocks && layer_cooldown_ms == 100.0);
    assert(layer_event_seq == q3);
    double until1 = layer_blocked_until_ms;

    // 2nd and 3rd pre-queued ops fail in separate later reports -> same event (seq <= layer_event_seq).
    layer_test_now_ms = 2010.0;
    uint32_t f2[1] = {(uint32_t)q2}, l2[1] = {82};
    feed_report(ep, 2, q2, 0, 1, rc, f2, l2);
    assert(outside_resets == resets0 + 1);
    assert(layer_cooldown_ms == 100.0 && layer_blocked_until_ms == until1 && layer_drop_unblocks);

    layer_test_now_ms = 2020.0;
    uint32_t f3[1] = {(uint32_t)q3}, l3[1] = {83};
    feed_report(ep, 2, q3, 0, 1, rc, f3, l3);
    assert(outside_resets == resets0 + 1);
    assert(layer_cooldown_ms == 100.0 && layer_blocked_until_ms == until1 && layer_drop_unblocks);

    // After cooldown expires, a strictly newer op (seq > layer_event_seq) failing IS the 2nd event.
    layer_test_now_ms = 2050.0;
    assert(ivr_layer_render(1, 84, 16, 16, 1.0, rect, 1) == 1);
    uint64_t q4 = next_op_seq;
    assert(q4 > layer_event_seq);
    uint32_t f4[1] = {(uint32_t)q4}, l4[1] = {84};
    feed_report(ep, 2, q4, 0, 1, rc, f4, l4);
    assert(outside_resets == resets0 + 2);
    assert(layer_blocked && !layer_drop_unblocks && layer_cooldown_ms == 200.0 && layer_event_seq == q4);
  }

  // (9) N-b: all budget/limit/pending/internal LAYER_RENDER reason codes (9..12) must block & reset
  //     (never misrouted to SHADER_RUN's rejected_layers).
  {
    const uint32_t lr_reasons[4] = {
        IV_OP_FAIL_LAYER_RENDER_LIMIT,
        IV_OP_FAIL_LAYER_RENDER_BUDGET,
        IV_OP_FAIL_LAYER_RENDER_PENDING,
        IV_OP_FAIL_LAYER_RENDER_INTERNAL,
    };
    for (int i = 0; i < 4; ++i) {
      iv_remote_set_layer_cooldown_for_test(50.0, 200.0, 3000.0 + i * 1000.0);
      uint32_t lid = (uint32_t)(90 + i);
      assert(ivr_layer_render(1, (int)lid, 16, 16, 1.0, rect, 1) == 1);
      uint64_t qs = next_op_seq;
      int resets0 = outside_resets;
      uint32_t r[1] = {lr_reasons[i]}, f[1] = {(uint32_t)qs}, l[1] = {lid};
      feed_report(ep, 2, qs, 0, 1, r, f, l);
      assert(layer_blocked && outside_resets == resets0 + 1);
      assert(![rejected_layers containsObject:@(lid)]);
    }
    iv_remote_set_layer_cooldown_for_test(2000.0, 64000.0, 0.0);
  }

  ivr_detach(1);
}

// Standalone apple_render.m:4085-4106 validation mirror for hook parity table.
static int standalone_f32_exact_int(float f, int32_t *out) {
  if (!(f == f) || f < -16777216.0f || f > 16777216.0f) return 0;
  int32_t v = (int32_t)f;
  if ((float)v != f) return 0;
  *out = v;
  return 1;
}

static int standalone_mesh_valid(int32_t target_layer_id, int32_t phys_w, int32_t phys_h,
                                 const float *verts, int32_t n_verts,
                                 const int32_t *indices, int32_t n_indices,
                                 const float *cmds, int32_t n_cmds) {
  if (target_layer_id <= 0 || phys_w <= 0 || phys_h <= 0) return 0;
  if (n_verts < 0 || n_indices < 0 || n_cmds < 0) return 0;
  if (n_verts > 0 && !verts) return 0;
  if (n_indices > 0 && !indices) return 0;
  if (n_cmds > 0 && !cmds) return 0;
  int32_t target_tid = IV_LAYER_TEX_BASE + target_layer_id;
  for (int32_t i = 0; i < n_cmds; i++) {
    const float *c = cmds + (size_t)i * 24;
    int32_t io = 0, ic = 0, bv = 0, t0 = 0, t1 = 0, bm = 0, sm = 0;
    if (!standalone_f32_exact_int(c[0], &io) || !standalone_f32_exact_int(c[1], &ic) ||
        !standalone_f32_exact_int(c[2], &bv) || !standalone_f32_exact_int(c[3], &t0) ||
        !standalone_f32_exact_int(c[4], &t1) || !standalone_f32_exact_int(c[5], &bm) ||
        !standalone_f32_exact_int(c[6], &sm)) return 0;
    if (t0 == target_tid || t1 == target_tid) return 0;
    if (bm < 0 || bm > 6 || sm < 0 || sm > 2) return 0;
    if (ic < 3 || io < 0 || ic > n_indices - io || bv < 0 || bv >= n_verts) return 0;
    int32_t max_rel = n_verts - bv;
    for (int32_t k = 0; k < ic; k++) {
      int32_t idx = indices[io + k];
      if (idx < 0 || idx >= max_rel) return 0;
    }
  }
  return 1;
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

  // (5) All 4 IV_OP_FAIL_MESH_* reason codes (13..16) -> rejected_layers, NO layer_blocked, NO OUTSIDE_GPU_RESET!
  const uint32_t mesh_reasons[4] = {
      IV_OP_FAIL_MESH_LIMIT, IV_OP_FAIL_MESH_BUDGET,
      IV_OP_FAIL_MESH_PENDING, IV_OP_FAIL_MESH_INTERNAL,
  };
  for (int i = 0; i < 4; ++i) {
    uint32_t lid = (uint32_t)(220 + i);
    assert(ivr_mesh_draw_batch(1, (int)lid, 16, 16, 1, verts, 4, indices, 6, cmd, 1) == 1);
    uint64_t qs = next_op_seq;
    int resets0 = outside_resets;
    uint32_t r[1] = {mesh_reasons[i]}, f1[1] = {0}, l1[1] = {lid};
    feed_report(ep, 3, qs, 0, 1, r, f1, l1);
    assert([rejected_layers containsObject:@(lid)]);
    assert(!layer_blocked && outside_resets == resets0);
    // Subsequent mesh_draw_batch on rejected layer returns 0.
    assert(ivr_mesh_draw_batch(1, (int)lid, 16, 16, 1, verts, 4, indices, 6, cmd, 1) == 0);
    // Destroy clears rejection.
    ivr_layer_destroy(1, (int)lid);
    assert(![rejected_layers containsObject:@(lid)]);
    assert(ivr_mesh_draw_batch(1, (int)lid, 16, 16, 1, verts, 4, indices, 6, cmd, 1) == 1);
    ivr_layer_destroy(1, (int)lid);
    feed_report(ep, 3, next_op_seq, 0, 0, NULL, NULL, NULL);
  }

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
      int sa = standalone_mesh_valid(240, 16, 16, tbl[i].v, tbl[i].nv, tbl[i].idx, tbl[i].ni, tbl[i].c, tbl[i].nc);
      int rm = ivr_mesh_draw_batch(1, 240, 16, 16, 1, tbl[i].v, tbl[i].nv, tbl[i].idx, tbl[i].ni, tbl[i].c, tbl[i].nc);
      assert(sa == tbl[i].expect_standalone);
      assert(rm == tbl[i].expect_remote);
    }
    ivr_layer_destroy(1, 240);
    feed_report(ep, 3, next_op_seq, 0, 0, NULL, NULL, NULL);
  }

  // (7) Known limitation pinned: large scene (~6.2 MiB) + large ~1.9 MiB MESH_DRAW exceeds 8 MiB packet ->
  //     op_count halves to 0, frame still succeeds, op stays at head of unacked_ops (HOL) until scene shrinks!
  {
    const uint32_t big_vc = 131060;  // 2,097,116 B (36 B under 2 MiB op cap)
    float *big_v = calloc(big_vc * 4, sizeof(float));
    assert(big_v);
    assert(ivr_mesh_draw_batch(1, 250, 16, 16, 1, big_v, (int)big_vc, indices, 6, cmd, 1) == 1);
    free(big_v);
    assert(unacked_ops.count == 1);
    // Max scene (24576 instances = 6.291 MB) + ~2.097 MB op + 168 B header > 8 MiB packet cap!
    static float huge_scene[IV_MAX_INSTANCES][IV_INSTANCE_FLOATS];
    memset(huge_scene, 0, sizeof(huge_scene));
    for (int i = 0; i < IV_MAX_INSTANCES; ++i) {
      huge_scene[i][2] = 2; huge_scene[i][3] = 2; huge_scene[i][11] = 1;
      huge_scene[i][18] = 100; huge_scene[i][19] = 100;
    }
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
    // Packet succeeded with 0 ops (op_count halved to 0); MESH_DRAW remains at head of unacked_ops (HOL)!
    assert(received[1].instance_count == IV_MAX_INSTANCES && received[1].op_count == 0);
    assert(unacked_ops.count == 1 && unacked_ops[0]->op.kind == IV_OP_MESH_DRAW);
    iv_remote_retire(&last[1], IV_RELEASED);
    // Once scene shrinks to 0 instances, the ~1.92 MiB MESH_DRAW ships cleanly!
    n = 0;
    iv_remote_invalidate(1);
    assert(iv_remote_tick(ivr_now()) == IV_OK);
    assert(received[1].op_count == 1);
    iv_remote_retire(&last[1], IV_RELEASED);
    ivr_layer_destroy(1, 250);
    feed_report(ep, 3, next_op_seq, 0, 0, NULL, NULL, NULL);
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
