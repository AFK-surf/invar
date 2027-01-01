#include <assert.h>
#define IV_REMOTE_TEST_COOLDOWN 1
#include "../../host/native/apple_mesh_valid.h"
#include "../../host/remote/iv_host.h"
static int observe_drain_drops_encode = 0;
static int drain_drops_encode_calls = 0;
static uint32_t drain_drops_max_op_count = 0;
static int drain_drops_nonnull_ops = 0;
static int fail_next_encode_no_space = 0;
static int fail_next_image_bind_no_space = 0;
static iv_result test_iv_host_encode(iv_host *host, const iv_frame *f, const float *instances, size_t floats,
                                     uint8_t *packet, size_t capacity, size_t *written, iv_gpu_lease *lease) {
  if (fail_next_encode_no_space) {
    fail_next_encode_no_space = 0;
    return IV_NO_SPACE;
  }
  if (observe_drain_drops_encode && f && f->instance_count == 0U && f->damage_count == 0U && instances == NULL &&
      floats == 0U) {
    ++drain_drops_encode_calls;
    if (f->op_count > drain_drops_max_op_count) drain_drops_max_op_count = f->op_count;
    if (f->ops || f->ops_first_seq || f->ops_bytes || f->ops_wire) drain_drops_nonnull_ops = 1;
  }
  return iv_host_encode(host, f, instances, floats, packet, capacity, written, lease);
}
static iv_result test_iv_host_image(iv_host *host, const iv_update *u) {
  if (fail_next_image_bind_no_space && u && u->format != IV_DROP) {
    fail_next_image_bind_no_space = 0;
    return IV_NO_SPACE;
  }
  return iv_host_image(host, u);
}
#define iv_host_encode test_iv_host_encode
#ifdef iv_host_image
#undef iv_host_image
#endif
#define iv_host_image test_iv_host_image
#include "../native/remote.m"
#undef iv_host_image
#undef iv_host_encode

// Compatibility aliases for the C op-stream core (packages/host_remote/native/remote_ops.h).
#include "../../host/native/gpu3d_exec.h"

static inline const ivo_queued_op *ivo_op_at(size_t i) { return &ivo_g.unacked_ops.items[i]; }
static inline const ivo_queued_op *ivo_op_last(void) { return &ivo_g.unacked_ops.items[ivo_g.unacked_ops.count - 1]; }
static inline const ivo_import *ivo_import_pending_at(size_t i) { return &ivo_g.imports_pending.items[i]; }
static inline uint32_t rd32_le(const uint8_t *p) {
  return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static inline uint64_t rd64_le(const uint8_t *p) { return (uint64_t)rd32_le(p) | ((uint64_t)rd32_le(p + 4) << 32); }

#define next_op_seq ivo_g.next_op_seq
#define acked_op_seq ivo_g.acked_op_seq
#define sent_op_seq ivo_g.sent_op_seq
#define unacked_op_bytes ivo_g.unacked_op_bytes
#define unacked_g3d_upload_bytes ivo_g.unacked_g3d_upload_bytes
#define g3d_live_buffer_bytes ivo_g.g3d_live_buffer_bytes
#define g3d_live_rt_bytes ivo_g.g3d_live_rt_bytes
#define g3d_reset_seq ivo_g.g3d_reset_seq
#define g3d_runtime_caps ivo_g.g3d_runtime_caps
#define layer_event_seq ivo_g.layer_event_seq
#define reset_cooldown_ms ivo_g.reset_cooldown_ms
#define reset_cooldown_until_ms ivo_g.reset_cooldown_until_ms
#define reset_delayed_at_ms ivo_g.reset_delayed_at_ms
#define reset_pending_tail ivo_g.reset_pending_tail
#define dev_instance ivo_g.dev_instance
#define dev_content_lost ivo_g.dev_content_lost
#define dev_fail_total ivo_g.dev_fail_total
#define in_ops_report ivo_g.in_ops_report
#define ops_report_overflow ivo_g.ops_report_overflow
#define import_next_request ivo_g.import_next_request
#define epoch_ops_sent ivo_g.epoch_ops_sent
#define stream_gen ivo_g.stream_gen
#define layer_test_now_ms ivo_g.clock_override_ms
#define unacked_ops ivo_g.unacked_ops
#define blocked_layers ivo_g.blocked_layers
#define imports_pending ivo_g.imports_pending
#define imports_settling ivo_g.imports_settling
#define queued_ops_reports ivo_g.queued_ops_reports
#define g3d_buffers ivo_g.g3d_buffers
#define g3d_failed_buffers ivo_g.g3d_failed_buffers
#define g3d_layer_special_target ivo_g.g3d_layer_special_target
#define MaxUnackedOps IVO_MAX_UNACKED_OPS
#define MaxQueuedOpBytes IVO_MAX_QUEUED_OP_BYTES
#define MaxQueuedG3dUploadBytes IVO_MAX_QUEUED_G3D_UPLOAD_BYTES
#define MaxQueuedOpsReports IVO_MAX_QUEUED_OPS_REPORTS
#define is_layer_blocked ivo_is_layer_blocked
#define flush_reset_tail ivo_tick
#define request_reset ivo_request_reset
#define IVBlockedLayer ivo_blocked_layer

extern int mb_atlas_upload(int, int, int, int, int, const void *);
extern void mb_host_glyph(int32_t key, double *out);
extern void mb_host_glyph_put(int32_t key, int32_t x, int32_t y);
extern int32_t mb_host_atlas_generation(void);
extern int32_t mb_host_text_key(uint16_t *text, double size, int32_t weight, int32_t style);
extern void mb_render_atlas_reset(void);
extern uint64_t mb_text_atlas_gen_calls_for_test(void);
extern uint64_t iv_host_atlas_reset_count_for_test(void);
extern void mb_text_set_scale(double);
extern void mb_host_face_set_ligatures(int32_t, int32_t);
static int glyphs, notify_calls, in_tick_reschedule, key_reschedule;
static int glyph_put_tiles, glyph_put_seen = -1, glyph_put_placed_count, glyph_put_frames;
static uint8_t glyph_put_placed[256];
static int dual_put_tiles[4], dual_put_base[4], dual_put_seen[4] = {-1, -1, -1, -1}, dual_put_frames[4];
static uint8_t dual_put_placed[4][256];
static int outside_resets;
static int shader_sync_val = -1;
static int mesh_sync_val = -1;
static int gpu3d_sync_val = -1;
static int import_sync_val = -1;
static int lr_frame_mode;  // 0=off, 1=happy in-frame, 2=in-frame upload refused
static int lr_frame_rc;
static uint64_t lr_frame_resets_delta, lr_frame_gen_calls_delta;
static uint32_t lr_frame_expected_gen;
static iv_gpu_lease last[3];
static int packets[3], reject, n;
static float scene[IV_MAX_UPDATES + 1][IV_INSTANCE_FLOATS];
static const float *custom_present_rows = NULL;
static int custom_present_count = 0;
static double custom_present_r = 0, custom_present_g = 0, custom_present_b = 0;
static int dirty_hook_mode = 0;  // 0=none, 1=(0,0,0,0), 2=oob, 3=neg-h, 4=rect
static void idle_diag_pre_present_hook(int wid);
static void (*frame_pre_present_hook)(int wid) = NULL;
static iv_frame received[3];
static iv_base bases[3];
static NSData *last_raw_pkt[3];

void ivr_pointer(int a, int b, double x, double y, int c) {}
void ivr_wheel(int a, double x, double y, double u, double v, int c) {}
void ivr_key(int wid, int b, int c) {
  if (key_reschedule) ivr_request_surface(wid);
}
void ivr_text(int a, int b, const char *p, int c, int d, int e) {}
int ivr_ax_now(int id) { return 0; }
void ivr_state(int a) {}
void ivr_shader_sync(int enabled) { shader_sync_val = enabled; }
void ivr_mesh_sync(int enabled) { mesh_sync_val = enabled; }
void ivr_gpu3d_sync(int enabled) { gpu3d_sync_val = enabled; }
void ivr_import_sync(int enabled) { import_sync_val = enabled; }
static int oneshot_layer = 0, oneshot_retry_ok = -1, oneshot_calls = 0;
static int last_reset_seen_g3d_caps = -1;
static float oneshot_rect[IV_INSTANCE_FLOATS];
static int layer_lost_ids[64];
static int layer_lost_count = 0;
static int layer_lost_reenter_prog = 0;
static int layer_lost_reenter_target = 0;
static int layer_lost_reenter_calls = 0;
typedef struct { int kind; int b; int c; } outside_ev;
static outside_ev outside_log[128];
static int outside_log_count = 0;
static int import_reenter_on_fail_req = 0;
static int import_reenter_frame = 0;
static int import_reenter_layer = 0;
static int import_reenter_new_req = 0;
static int import_reenter_restart_req = 0;
static uint64_t import_reenter_restart_epoch = 0;
static int import_reenter_cfg_req = 0;
static const iv_remote_sink *import_reenter_cfg_sink = NULL;
static uint64_t import_reenter_cfg_epoch = 0;
static int import_entry_reset_restart = 0;
static uint64_t import_entry_reset_epoch = 0;
static int import_entry_reset_new_req = 0;
static int import_reenter_destroy_req = 0;
static int import_reenter_destroy_layer = 0;
static int import_nested_restart_req = 0;
static uint64_t import_nested_restart_epoch = 0;
static int import_nested_restart_new_req = 0;
static int import_nested_empty_restart_req = 0;
static uint64_t import_nested_empty_restart_epoch = 0;
static void (*outside_hook)(int kind, int b, int c) = NULL;
void ivr_outside(int kind, int b, int c) {
  if (outside_log_count < 128) outside_log[outside_log_count++] = (outside_ev){kind, b, c};
  if (kind == 22) {
    outside_resets++;
    last_reset_seen_g3d_caps = ivr_gpu3d_caps();
  }
  if (kind == 22 && oneshot_layer) {
    ++oneshot_calls;
    oneshot_retry_ok = ivr_layer_render(1, oneshot_layer, 16, 16, 1.0, oneshot_rect, 1);
  }
  if (kind == 22 && import_entry_reset_restart) {
    import_entry_reset_restart = 0;
    assert(iv_remote_restart(import_entry_reset_epoch) == IV_OK);
    import_entry_reset_new_req = ivr_layer_import(1, 95, 845, 16, 16, 0);
  }
  if (kind == 27) {
    assert(c == 0);
    if (layer_lost_count < 64) layer_lost_ids[layer_lost_count++] = b;
    if (layer_lost_reenter_target > 0) {
      ++layer_lost_reenter_calls;
      // Sibling failing layer (136) in the same report must already be blocked before any callback runs.
      assert(ivr_shader_run(1, layer_lost_reenter_prog, 136, 16, 16, NULL, 0, NULL, 0, 0) == 0);
      assert(ivr_shader_run(1, layer_lost_reenter_prog, layer_lost_reenter_target, 16, 16, NULL, 0, NULL, 0, 0) == 1);
    }
  }
  if (kind == 28 && b == import_reenter_on_fail_req && c == 0) {
    import_reenter_on_fail_req = 0;
    import_reenter_new_req = ivr_layer_import(1, import_reenter_frame, import_reenter_layer, 16, 16, 0);
  }
  if (kind == 28 && b == import_reenter_restart_req && c == 1) {
    import_reenter_restart_req = 0;
    assert(iv_remote_restart(import_reenter_restart_epoch) == IV_OK);
  }
  if (kind == 28 && b == import_reenter_cfg_req && c == 1) {
    import_reenter_cfg_req = 0;
    assert(iv_remote_configure(import_reenter_cfg_sink, import_reenter_cfg_epoch) == IV_OK);
  }
  if (kind == 28 && b == import_reenter_destroy_req && c == 1) {
    import_reenter_destroy_req = 0;
    ivr_layer_destroy(1, import_reenter_destroy_layer);
  }
  if (kind == 28 && b == import_nested_restart_req && c == 0) {
    import_nested_restart_req = 0;
    import_nested_restart_new_req = ivr_layer_import(1, 98, 848, 16, 16, 0);
    assert(iv_remote_restart(import_nested_restart_epoch) == IV_OK);
  }
  if (kind == 28 && b == import_nested_empty_restart_req && c == 0) {
    import_nested_empty_restart_req = 0;
    assert(iv_remote_restart(import_nested_empty_restart_epoch) == IV_OK);
  }
  if (outside_hook) outside_hook(kind, b, c);
}
void ivr_frame(int wid, double w, double h, double scale, double ms) {
  assert(iv_remote_restart(epoch + 1) == IV_NO_SPACE);
  uint8_t mask = 255;
  for (int i = 0; i < glyphs; i++)
    if (!mb_atlas_upload(0, 256 * (i % 8), 256 * (i / 8), 1, 1, &mask)) break;
  if (glyph_put_tiles > 0) {
    glyph_put_frames++;
    int32_t gen = mb_host_atlas_generation();
    if (gen != glyph_put_seen) {
      glyph_put_seen = gen;
      memset(glyph_put_placed, 0, sizeof(glyph_put_placed));
      glyph_put_placed_count = 0;
    }
    static uint32_t w_str[3] = {1, 2, 'W'};
    int32_t key = mb_host_text_key((uint16_t *)(w_str + 2), 15, 400, 0);
    double m[7];
    for (int i = 0; i < glyph_put_tiles; i++) {
      if (glyph_put_placed[i]) continue;
      mb_host_glyph(key, m);
      mb_host_glyph_put(key, 256 * (i % 16), 256 * (i / 16));
      glyph_put_placed[i] = 1;
      glyph_put_placed_count++;
    }
  }
  if (wid > 0 && wid < 4 && dual_put_tiles[wid] > 0) {
    dual_put_frames[wid]++;
    int32_t gen = mb_host_atlas_generation();
    if (gen != dual_put_seen[wid]) {
      dual_put_seen[wid] = gen;
      memset(dual_put_placed[wid], 0, sizeof(dual_put_placed[wid]));
    }
    static uint32_t w_str[3] = {1, 2, 'W'};
    int32_t key = mb_host_text_key((uint16_t *)(w_str + 2), 15, 400, 0);
    double m[7];
    int base = dual_put_base[wid];
    for (int i = 0; i < dual_put_tiles[wid]; i++) {
      if (dual_put_placed[wid][i]) continue;
      mb_host_glyph(key, m);
      int idx = base + i;
      mb_host_glyph_put(key, 256 * (idx % 16), 256 * (idx / 16));
      dual_put_placed[wid][i] = 1;
    }
  }
  if (lr_frame_mode) {
    float rect[IV_INSTANCE_FLOATS] = {0};
    rect[2] = 16; rect[3] = 16; rect[5] = 0; rect[11] = 1; rect[18] = 16; rect[19] = 16;
    if (lr_frame_mode == 2) {
      // Simulate glyph upload refusal + text generation bump during frame build.
      assert(mb_atlas_upload(0, -1, 0, 1, 1, &mask) == 0);
      mb_host_face_set_ligatures(1, 0);
    }
    uint64_t r0 = iv_host_atlas_reset_count_for_test();
    uint64_t g0 = mb_text_atlas_gen_calls_for_test();
    lr_frame_expected_gen = frame.atlas_generation;
    lr_frame_rc = ivr_layer_render(wid, 55, 16, 16, 1.0, rect, 1);
    lr_frame_resets_delta = iv_host_atlas_reset_count_for_test() - r0;
    lr_frame_gen_calls_delta = mb_text_atlas_gen_calls_for_test() - g0;
    if (lr_frame_mode == 2) mb_host_face_set_ligatures(1, 1);
    lr_frame_mode = 0;
  }
  if (frame_pre_present_hook) frame_pre_present_hook(wid);
  if (custom_present_rows) {
    ivr_present(custom_present_rows, custom_present_count, custom_present_r, custom_present_g, custom_present_b);
  } else {
    ivr_present(*scene, wid == 1 ? n : 0, custom_present_r, custom_present_g, custom_present_b);
  }
  if (in_tick_reschedule == wid) {
    ivr_request_surface(wid);
    ivr_request_surface(wid);
  }
}
static void notify(void *ctx) { ++notify_calls; }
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
  last_raw_pkt[i] = [NSData dataWithBytes:data length:len];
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

static int starved, failed, image_failed, diag_allow_wid2;
static void diagnostic(void *ctx, int wid, int kind, int detail, double elapsed) {
  assert((wid == 1 || (diag_allow_wid2 && wid == 2)) && ctx == &failed);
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
  assert(!surfaces[@1]->frames.starved_since_ms && !surfaces[@1]->frames.last_starved_diag_ms);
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
  // Same check through mb_host_glyph_put (text.pion placement path): budget refusal must not rearm asked.
  glyph_put_seen = -1;
  glyph_put_frames = 0;
  glyph_put_tiles = 129;
  iv_remote_invalidate(1);
  for (int t = 0; t < 10 && glyph_put_frames < 10; t++) {
    iv_remote_tick(ivr_now());
    if (!surfaces[@1]->pending && !t) continue;
    if (!surfaces[@1]->pending) break;
  }
  assert(glyph_put_frames <= 3 && !surfaces[@1]->pending && failed >= 4);
  glyph_put_tiles = 10;
  glyph_put_frames = 0;
  iv_remote_invalidate(1);
  assert(iv_remote_tick(ivr_now()) == IV_OK && glyph_put_frames == 1 && glyph_put_placed_count == 10);
  iv_remote_retire(&last[1], IV_RELEASED);
  glyph_put_tiles = 0;
  // Dual-surface budget isolation: per-surface mb_text_window + targeted text_wake must stop both cases.
  // Scenario A: surface 1 idle at 3 tiles, surface 2 oversized at 129 tiles -> surface 2 stops in 2 frames, 1 stays still.
  assert(ivr_attach(parent, 0, 0) == 2);
  diag_allow_wid2 = 1;
  n = 0;
  mb_render_atlas_reset();
  dual_put_seen[1] = dual_put_seen[2] = -1;
  dual_put_frames[1] = dual_put_frames[2] = 0;
  dual_put_tiles[1] = 3;
  dual_put_base[1] = 0;
  dual_put_tiles[2] = 0;
  iv_remote_invalidate(1);
  assert(iv_remote_tick(ivr_now()) == IV_OK);
  iv_remote_retire(&last[1], IV_RELEASED);
  assert(dual_put_frames[1] == 1);
  dual_put_tiles[2] = 129;
  dual_put_base[2] = 3;
  iv_remote_invalidate(2);
  for (int t = 0; t < 10; t++) {
    int p1_b = packets[1], p2_b = packets[2];
    iv_remote_tick(ivr_now());
    if (packets[1] > p1_b) iv_remote_retire(&last[1], IV_RELEASED);
    if (packets[2] > p2_b) iv_remote_retire(&last[2], IV_RELEASED);
    if (!surfaces[@1]->pending && !surfaces[@2]->pending) break;
  }
  printf("dual-surface A: s1_frames=%d s2_frames=%d s1_pending=%d s2_pending=%d\n",
         dual_put_frames[1], dual_put_frames[2], surfaces[@1]->pending, surfaces[@2]->pending);
  assert(dual_put_frames[1] == 1 && dual_put_frames[2] == 2);
  assert(!surfaces[@1]->pending && !surfaces[@2]->pending);
  // Scenario B: both surfaces draw 70 disjoint tiles each (140 > 128 budget) -> converge in finite frames with no
  // ping-pong and both surfaces presenting a packet.
  ivr_detach(2);
  assert(ivr_attach(parent, 0, 0) == 2);
  mb_render_atlas_reset();
  dual_put_seen[1] = dual_put_seen[2] = -1;
  dual_put_frames[1] = dual_put_frames[2] = 0;
  dual_put_tiles[1] = 70;
  dual_put_base[1] = 0;
  dual_put_tiles[2] = 70;
  dual_put_base[2] = 70;
  int p1_dual = packets[1], p2_dual = packets[2];
  iv_remote_invalidate(1);
  iv_remote_invalidate(2);
  for (int t = 0; t < 12; t++) {
    int p1_b = packets[1], p2_b = packets[2];
    iv_remote_tick(ivr_now());
    if (packets[1] > p1_b) iv_remote_retire(&last[1], IV_RELEASED);
    if (packets[2] > p2_b) iv_remote_retire(&last[2], IV_RELEASED);
    if (!surfaces[@1]->pending && !surfaces[@2]->pending) break;
  }
  int s1_d = packets[1] - p1_dual, s2_d = packets[2] - p2_dual;
  printf("dual-surface B: s1_frames=%d s2_frames=%d s1_pkts=%d s2_pkts=%d s1_pending=%d s2_pending=%d\n",
         dual_put_frames[1], dual_put_frames[2], s1_d, s2_d, surfaces[@1]->pending, surfaces[@2]->pending);
  assert(!surfaces[@1]->pending && !surfaces[@2]->pending);
  assert(dual_put_frames[1] <= 4 && dual_put_frames[2] <= 4);
  assert(s1_d >= 1 && s2_d >= 1);
  dual_put_tiles[1] = dual_put_tiles[2] = 0;
  diag_allow_wid2 = 0;
  ivr_detach(2);
  failed = 3;
  mb_render_atlas_reset();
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

  scene[0][5] = 11;
  scene[0][20] = 1;  // a reversed gradient, even after image 1 has gone
  assert(!pin_images(surfaces[@1], *scene, 1, YES).count);
  scene[0][5] = 4;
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
  // Nothing is told while nothing asks. The elements stay, and the next query asks for them to be brought up to date.
  assert(!ivr_ax_enabled() && !s->ax_fresh && s->children == roots && s->focus == e && e.surface == s);
  s->pending = 0;
  assert([e.accessibilityLabel isEqual:@"New"]);
  assert(ivr_ax_enabled() && s->pending);
  // Told whole again, a node is the element it was.
  ivr_ax_tree(tree, (int)strlen(tree));
  assert(s->ax_fresh && s->elements[@1] == e && [e.accessibilityLabel isEqual:@"Old"]);
  // A surface that was asked and has the keyboard is told of.
  s->ax_last_query_ms -= 11000;
  s->focused = 1;
  assert(ivr_ax_enabled());
  s->focused = 0;
  assert(!ivr_ax_enabled());
  current = nil;
}

static void put32_le(uint8_t *p, uint32_t v) {
  p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}
static void put64_le(uint8_t *p, uint64_t v) {
  put32_le(p, (uint32_t)v); put32_le(p + 4, (uint32_t)(v >> 32));
}

static uint64_t test_fail_total = 0;

static uint32_t test_rep_g3d_caps = 0;

static NSData *make_report(uint64_t rep_epoch, uint64_t rep_inst, uint64_t rep_ops, uint64_t rep_lost,
                           uint32_t flags, uint64_t fail_total,
                           uint32_t count, const uint32_t *reasons, const uint32_t *seqs,
                           const uint32_t *layers, const uint32_t *auxs) {
  uint8_t buf[IV_REPORT_HEADER_BYTES + IV_REPORT_RECORD_BYTES * 16];
  assert(count <= 16);
  put32_le(buf + 0, IV_REPORT_V3);
  put32_le(buf + 4, count);
  put32_le(buf + 8, flags);
  put32_le(buf + 12, test_rep_g3d_caps);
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
  return [NSData dataWithBytes:buf length:IV_REPORT_HEADER_BYTES + IV_REPORT_RECORD_BYTES * count];
}

static void feed_data(NSData *report) { iv_remote_ops_report(report.bytes, report.length); }

static void feed_report_ex(uint64_t rep_epoch, uint64_t rep_inst, uint64_t rep_ops, uint64_t rep_lost,
                           uint32_t flags, uint64_t fail_total,
                           uint32_t count, const uint32_t *reasons, const uint32_t *seqs,
                           const uint32_t *layers, const uint32_t *auxs) {
  feed_data(make_report(rep_epoch, rep_inst, rep_ops, rep_lost, flags, fail_total, count, reasons, seqs, layers,
                        auxs));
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
  assert(unacked_ops.count == 1 && ivo_op_at(0)->op.kind == IV_OP_LAYER_RENDER &&
         ivo_op_at(0)->op.u.layer_render.atlas_generation == lr_frame_expected_gen);
  feed_report(ep, 1, next_op_seq, 0, 0, NULL, NULL, NULL);

  // (2) Happy path out-of-frame: stamps last_frame_atlas_gen without calling mb_host_atlas_generation().
  float rect[IV_INSTANCE_FLOATS] = {0};
  rect[2] = 16; rect[3] = 16; rect[5] = 0; rect[11] = 1; rect[18] = 16; rect[19] = 16;
  uint64_t r0 = iv_host_atlas_reset_count_for_test();
  uint64_t g0 = mb_text_atlas_gen_calls_for_test();
  assert(ivr_layer_render(1, 56, 16, 16, 1.0, rect, 1) == 1);
  assert(iv_host_atlas_reset_count_for_test() == r0);
  assert(mb_text_atlas_gen_calls_for_test() == g0);
  assert(unacked_ops.count == 1 && ivo_op_at(0)->op.u.layer_render.atlas_generation == lr_frame_expected_gen);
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

  // Also test out-of-frame text generation bump alone (refused == 0 after clean frame, generation++ via face change).
  iv_remote_invalidate(1);
  assert(iv_remote_tick(ivr_now()) == IV_OK);
  iv_remote_retire(&last[1], IV_RELEASED);
  assert(iv_host_atlas_refused() == 0);
  mb_host_face_set_ligatures(1, 0);
  r0 = iv_host_atlas_reset_count_for_test();
  g0 = mb_text_atlas_gen_calls_for_test();
  assert(ivr_layer_render(1, 58, 16, 16, 1.0, rect, 1) == 0);
  assert(iv_host_atlas_reset_count_for_test() == r0);
  assert(mb_text_atlas_gen_calls_for_test() == g0);
  mb_host_face_set_ligatures(1, 1);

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

  // (5b) Wire v2 ops (including pending ops from another surface) veto zero-damage unchanged skip.
  {
    assert(ivr_attach((__bridge void *)parent, 0, 0) == 2);
    assert(iv_remote_tick(ivr_now()) == IV_OK);
    iv_remote_retire(&last[2], IV_RELEASED);
    frame_pre_present_hook = idle_diag_pre_present_hook;
    dirty_hook_mode = 1;
    int p1 = packets[1];
    // With all ops acked and unchanged state, zero-damage skips.
    ivr_request_surface(1);
    assert(iv_remote_tick(ivr_now()) == IV_OK && packets[1] == p1);
    // Queueing a layer render op (even targeting surface 2) vetoes skip on surface 1.
    assert(ivr_layer_render(2, 60, 16, 16, 1.0, rect, 1) == 1);
    ivr_request_surface(1);
    assert(iv_remote_tick(ivr_now()) == IV_OK && packets[1] == p1 + 1);
    iv_remote_retire(&last[1], IV_RELEASED);
    iv_remote_retire(&last[2], IV_RELEASED);
    feed_report(ep, 2, next_op_seq, 0, 0, NULL, NULL, NULL);
    // Once acked and surface 1 has synced, zero-damage skips again.
    p1 = packets[1];
    ivr_request_surface(1);
    assert(iv_remote_tick(ivr_now()) == IV_OK && packets[1] == p1);
    dirty_hook_mode = 0;
    frame_pre_present_hook = NULL;
    ivr_layer_destroy(2, 60);
    feed_report(ep, 2, next_op_seq, 0, 0, NULL, NULL, NULL);
    ivr_detach(2);
  }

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
    layer_lost_count = 0;
    uint32_t rc[1] = {IV_OP_FAIL_LAYER_CONTENT}, s2[1] = {(uint32_t)q2}, l2[1] = {82};
    feed_report(ep, 2, q2, 0, 1, rc, s2, l2);
    assert(is_layer_blocked(82) && outside_resets == r0_cnt + 1 && !reset_pending_tail && reset_delayed_at_ms == 0);
    assert(layer_lost_count == 0);  // stale fail_seq <= layer_event_seq must not emit outside_layer_lost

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

    // Old IV_REPORT_V1 and IV_REPORT_V2 packets are ignored cleanly.
    uint8_t old_v1[40] = {0};
    put32_le(old_v1, IV_REPORT_V1);
    put64_le(old_v1 + 8, ep);
    put64_le(old_v1 + 16, 999);  // different instance -> would restart if parsed!
    r0_cnt = outside_resets;
    iv_remote_ops_report(old_v1, sizeof(old_v1));
    assert(outside_resets == r0_cnt && dev_instance == 2);
    uint8_t old_v2[IV_REPORT_HEADER_BYTES] = {0};
    put32_le(old_v2 + 0, IV_REPORT_V2);
    put64_le(old_v2 + 16, ep);
    put64_le(old_v2 + 24, 999);
    iv_remote_ops_report(old_v2, sizeof(old_v2));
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

    // (8b) outside_layer_lost (27): uncovered hard fail, ordering, dedup, covered/soft suppression, and re-entrancy:
    {
      iv_remote_set_layer_cooldown_for_test(50.0, 200.0, 4800.0);
      assert(ivr_shader_run(1, 10, 130, 16, 16, NULL, 0, NULL, 0, 0) == 1);
      uint64_t q130 = next_op_seq;
      layer_lost_count = 0;
      uint32_t r1[1] = {IV_OP_FAIL_LAYER_BUDGET}, s1[1] = {(uint32_t)q130}, l1[1] = {130};
      feed_report(ep, 2, q130, 0, 1, r1, s1, l1);
      assert(layer_lost_count == 1 && layer_lost_ids[0] == 130);

      assert(ivr_shader_run(1, 10, 131, 16, 16, NULL, 0, NULL, 0, 0) == 1);
      uint64_t q131a = next_op_seq;
      assert(ivr_shader_run(1, 10, 132, 16, 16, NULL, 0, NULL, 0, 0) == 1);
      uint64_t q132 = next_op_seq;
      assert(ivr_layer_render(1, 131, 16, 16, 1.0, rect, 1) == 1);
      uint64_t q131b = next_op_seq;
      layer_lost_count = 0;
      uint32_t r3[3] = {IV_OP_FAIL_LAYER_BUDGET, IV_OP_FAIL_LAYER_LIMIT, IV_OP_FAIL_LAYER_PENDING};
      uint32_t s3[3] = {(uint32_t)q131a, (uint32_t)q132, (uint32_t)q131b};
      uint32_t l3[3] = {131, 132, 131};
      feed_report(ep, 2, q131b, 0, 3, r3, s3, l3);
      assert(layer_lost_count == 2 && layer_lost_ids[0] == 131 && layer_lost_ids[1] == 132);

      assert(ivr_shader_run(1, 10, 133, 16, 16, NULL, 0, NULL, 0, 0) == 1);
      uint64_t q133a = next_op_seq;
      assert(ivr_shader_run(1, 10, 133, 16, 16, NULL, 0, NULL, 0, 0) == 1);
      uint64_t q133b = next_op_seq;
      layer_lost_count = 0;
      uint32_t rcov[1] = {IV_OP_FAIL_LAYER_BUDGET}, scov[1] = {(uint32_t)q133a}, lcov[1] = {133};
      feed_report(ep, 2, q133b, 0, 1, rcov, scov, lcov);
      assert(layer_lost_count == 0);

      assert(ivr_shader_run(1, 10, 134, 16, 16, NULL, 0, NULL, 0, 0) == 1);
      uint64_t q134 = next_op_seq;
      layer_lost_count = 0;
      uint32_t rsoft[1] = {IV_OP_FAIL_LAYER_INPUT_MISSING}, ssoft[1] = {(uint32_t)q134}, lsoft[1] = {134};
      feed_report(ep, 2, q134, 0, 1, rsoft, ssoft, lsoft);
      assert(layer_lost_count == 0);

      // Re-entrancy: one report fails 135 and 136 while a write to 137 is unacked. From inside each event the
      // listener writes 136 (refused: every layer of the report is blocked before the first event) and 138
      // (queued), and the queued sequences stay consecutive.
      assert(ivr_shader_run(1, 10, 135, 16, 16, NULL, 0, NULL, 0, 0) == 1);
      uint64_t q135 = next_op_seq;
      assert(ivr_shader_run(1, 10, 136, 16, 16, NULL, 0, NULL, 0, 0) == 1);
      uint64_t q136 = next_op_seq;
      assert(ivr_shader_run(1, 10, 137, 16, 16, NULL, 0, NULL, 0, 0) == 1);
      uint64_t q137 = next_op_seq;
      layer_lost_count = 0;
      layer_lost_reenter_prog = 10;
      layer_lost_reenter_target = 138;
      layer_lost_reenter_calls = 0;
      uint32_t rre[2] = {IV_OP_FAIL_LAYER_BUDGET, IV_OP_FAIL_LAYER_BUDGET};
      uint32_t sre[2] = {(uint32_t)q135, (uint32_t)q136};
      uint32_t lre[2] = {135, 136};
      feed_report(ep, 2, q136, 0, 2, rre, sre, lre);
      layer_lost_reenter_target = 0;
      assert(layer_lost_count == 2 && layer_lost_ids[0] == 135 && layer_lost_ids[1] == 136);
      assert(layer_lost_reenter_calls == 2);
      assert(unacked_ops.count == 3);
      assert(ivo_op_at(0)->seq == q137);
      assert(ivo_op_at(1)->seq == q137 + 1);
      assert(ivo_op_at(2)->seq == q137 + 2);
      feed_report(ep, 2, next_op_seq, 0, 0, NULL, NULL, NULL);
      for (int lid = 130; lid <= 138; ++lid) ivr_layer_destroy(1, lid);
      feed_report(ep, 2, next_op_seq, 0, 0, NULL, NULL, NULL);
    }

    // (8c) Defer a persistent LIMIT/BUDGET failure covered only by an in-flight write at most once per layer.
    {
      iv_remote_set_layer_cooldown_for_test(50.0, 200.0, 5500.0);

      // (a) BUDGET deferred once on first report, then blocked + outside_layer_lost on second report.
      {
        layer_lost_count = 0;
        assert(ivr_shader_run(1, 10, 140, 16, 16, NULL, 0, NULL, 0, 0) == 1);
        uint64_t w1 = next_op_seq;
        assert(ivr_shader_run(1, 10, 140, 16, 16, NULL, 0, NULL, 0, 0) == 1);
        uint64_t w2 = next_op_seq;
        double d0 = reset_delayed_at_ms;
        uint32_t r1[1] = {IV_OP_FAIL_LAYER_BUDGET}, s1[1] = {(uint32_t)w1}, l1[1] = {140};
        feed_report(ep, 2, w1, 0, 1, r1, s1, l1);
        assert(layer_lost_count == 0);
        IVBlockedLayer *b = ivo_blocked_find(&blocked_layers, 140);
        assert(b != nil && b->until_ms == 0 && !b->owed_reset && b->deferred);
        assert(reset_delayed_at_ms == d0);
        assert(ivr_shader_run(1, 10, 140, 16, 16, NULL, 0, NULL, 0, 0) == 1);  // W3
        uint32_t r2[1] = {IV_OP_FAIL_LAYER_BUDGET}, s2[1] = {(uint32_t)w2}, l2[1] = {140};
        feed_report(ep, 2, w2, 0, 1, r2, s2, l2);
        assert(layer_lost_count == 1 && layer_lost_ids[0] == 140);
        assert(is_layer_blocked(140));
        assert(ivr_shader_run(1, 10, 140, 16, 16, NULL, 0, NULL, 0, 0) == 0);
        feed_report(ep, 2, next_op_seq, 0, 0, NULL, NULL, NULL);
      }

      // (b) Two consecutive BUDGET failures in a single report while W3 is in flight -> 1 outside_layer_lost.
      {
        layer_lost_count = 0;
        assert(ivr_shader_run(1, 10, 141, 16, 16, NULL, 0, NULL, 0, 0) == 1);
        uint64_t w1 = next_op_seq;
        assert(ivr_shader_run(1, 10, 141, 16, 16, NULL, 0, NULL, 0, 0) == 1);
        uint64_t w2 = next_op_seq;
        assert(ivr_shader_run(1, 10, 141, 16, 16, NULL, 0, NULL, 0, 0) == 1);
        uint32_t r[2] = {IV_OP_FAIL_LAYER_BUDGET, IV_OP_FAIL_LAYER_BUDGET};
        uint32_t s[2] = {(uint32_t)w1, (uint32_t)w2};
        uint32_t l[2] = {141, 141};
        feed_report(ep, 2, w2, 0, 2, r, s, l);
        assert(layer_lost_count == 1 && layer_lost_ids[0] == 141);
        feed_report(ep, 2, next_op_seq, 0, 0, NULL, NULL, NULL);
      }

      // (c) A succeeding write clears deferred so a later BUDGET failure defers once again.
      {
        layer_lost_count = 0;
        assert(ivr_shader_run(1, 10, 142, 16, 16, NULL, 0, NULL, 0, 0) == 1);
        uint64_t w1 = next_op_seq;
        assert(ivr_shader_run(1, 10, 142, 16, 16, NULL, 0, NULL, 0, 0) == 1);
        uint64_t w2 = next_op_seq;
        double d0 = reset_delayed_at_ms;
        uint32_t r1[1] = {IV_OP_FAIL_LAYER_BUDGET}, s1[1] = {(uint32_t)w1}, l1[1] = {142};
        feed_report(ep, 2, w1, 0, 1, r1, s1, l1);
        assert(layer_lost_count == 0 && !is_layer_blocked(142) && reset_delayed_at_ms == d0);
        double d1 = reset_delayed_at_ms;
        feed_report(ep, 2, w2, 0, 0, NULL, NULL, NULL);
        assert(layer_lost_count == 0 && !is_layer_blocked(142) && reset_delayed_at_ms == d1);
        IVBlockedLayer *b = ivo_blocked_find(&blocked_layers, 142);
        assert(b != nil && !b->deferred);
        assert(ivr_shader_run(1, 10, 142, 16, 16, NULL, 0, NULL, 0, 0) == 1);
        uint64_t w5 = next_op_seq;
        assert(ivr_shader_run(1, 10, 142, 16, 16, NULL, 0, NULL, 0, 0) == 1);
        double d2 = reset_delayed_at_ms;
        uint32_t r3[1] = {IV_OP_FAIL_LAYER_BUDGET}, s3[1] = {(uint32_t)w5}, l3[1] = {142};
        feed_report(ep, 2, w5, 0, 1, r3, s3, l3);
        assert(layer_lost_count == 0 && !is_layer_blocked(142) && reset_delayed_at_ms == d2);
        assert(ivo_blocked_find(&blocked_layers, 142) != NULL && ivo_blocked_find(&blocked_layers, 142)->deferred);
        feed_report(ep, 2, next_op_seq, 0, 0, NULL, NULL, NULL);
      }

      // (d) Same as (a) with IV_OP_FAIL_LAYER_LIMIT.
      {
        layer_lost_count = 0;
        assert(ivr_shader_run(1, 10, 143, 16, 16, NULL, 0, NULL, 0, 0) == 1);
        uint64_t w1 = next_op_seq;
        assert(ivr_shader_run(1, 10, 143, 16, 16, NULL, 0, NULL, 0, 0) == 1);
        uint64_t w2 = next_op_seq;
        double d0 = reset_delayed_at_ms;
        uint32_t r1[1] = {IV_OP_FAIL_LAYER_LIMIT}, s1[1] = {(uint32_t)w1}, l1[1] = {143};
        feed_report(ep, 2, w1, 0, 1, r1, s1, l1);
        assert(layer_lost_count == 0);
        IVBlockedLayer *b = ivo_blocked_find(&blocked_layers, 143);
        assert(b != nil && b->until_ms == 0 && !b->owed_reset && b->deferred);
        assert(reset_delayed_at_ms == d0);
        assert(ivr_shader_run(1, 10, 143, 16, 16, NULL, 0, NULL, 0, 0) == 1);
        uint32_t r2[1] = {IV_OP_FAIL_LAYER_LIMIT}, s2[1] = {(uint32_t)w2}, l2[1] = {143};
        feed_report(ep, 2, w2, 0, 1, r2, s2, l2);
        assert(layer_lost_count == 1 && layer_lost_ids[0] == 143);
        assert(is_layer_blocked(143));
        assert(ivr_shader_run(1, 10, 143, 16, 16, NULL, 0, NULL, 0, 0) == 0);
        feed_report(ep, 2, next_op_seq, 0, 0, NULL, NULL, NULL);
      }

      // (e) Transient CONTENT failures covered by in-flight writes keep deferring without setting deferred.
      {
        layer_lost_count = 0;
        assert(ivr_shader_run(1, 10, 144, 16, 16, NULL, 0, NULL, 0, 0) == 1);
        uint64_t w1 = next_op_seq;
        assert(ivr_shader_run(1, 10, 144, 16, 16, NULL, 0, NULL, 0, 0) == 1);
        uint64_t w2 = next_op_seq;
        uint32_t r1[1] = {IV_OP_FAIL_LAYER_CONTENT}, s1[1] = {(uint32_t)w1}, l1[1] = {144};
        feed_report(ep, 2, w1, 0, 1, r1, s1, l1);
        assert(layer_lost_count == 0 && !is_layer_blocked(144));
        assert(ivr_shader_run(1, 10, 144, 16, 16, NULL, 0, NULL, 0, 0) == 1);
        uint32_t r2[1] = {IV_OP_FAIL_LAYER_CONTENT}, s2[1] = {(uint32_t)w2}, l2[1] = {144};
        feed_report(ep, 2, w2, 0, 1, r2, s2, l2);
        assert(layer_lost_count == 0 && !is_layer_blocked(144));
        IVBlockedLayer *b = ivo_blocked_find(&blocked_layers, 144);
        assert(b == nil || !b->deferred);
        feed_report(ep, 2, next_op_seq, 0, 0, NULL, NULL, NULL);
      }

      // (f) ivr_layer_destroy clears the deferred entry so the reused layer ID defers once again.
      {
        layer_lost_count = 0;
        assert(ivr_shader_run(1, 10, 145, 16, 16, NULL, 0, NULL, 0, 0) == 1);
        uint64_t w1 = next_op_seq;
        assert(ivr_shader_run(1, 10, 145, 16, 16, NULL, 0, NULL, 0, 0) == 1);
        uint32_t r1[1] = {IV_OP_FAIL_LAYER_BUDGET}, s1[1] = {(uint32_t)w1}, l1[1] = {145};
        feed_report(ep, 2, w1, 0, 1, r1, s1, l1);
        ivr_layer_destroy(1, 145);
        assert(ivo_blocked_find(&blocked_layers, 145) == NULL);
        assert(ivr_shader_run(1, 10, 145, 16, 16, NULL, 0, NULL, 0, 0) == 1);
        uint64_t w1p = next_op_seq;
        assert(ivr_shader_run(1, 10, 145, 16, 16, NULL, 0, NULL, 0, 0) == 1);
        uint32_t r2[1] = {IV_OP_FAIL_LAYER_BUDGET}, s2[1] = {(uint32_t)w1p}, l2[1] = {145};
        feed_report(ep, 2, w1p, 0, 1, r2, s2, l2);
        assert(layer_lost_count == 0 && !is_layer_blocked(145));
        feed_report(ep, 2, next_op_seq, 0, 0, NULL, NULL, NULL);
      }

      // (g) A LAYER_DROP queued after an in-flight overwrite covers the failure without creating an entry.
      {
        layer_lost_count = 0;
        assert(ivr_shader_run(1, 10, 146, 16, 16, NULL, 0, NULL, 0, 0) == 1);
        uint64_t w1 = next_op_seq;
        assert(ivr_shader_run(1, 10, 146, 16, 16, NULL, 0, NULL, 0, 0) == 1);
        ivr_layer_destroy(1, 146);
        uint32_t r1[1] = {IV_OP_FAIL_LAYER_BUDGET}, s1[1] = {(uint32_t)w1}, l1[1] = {146};
        feed_report(ep, 2, w1, 0, 1, r1, s1, l1);
        assert(layer_lost_count == 0 && ivo_blocked_find(&blocked_layers, 146) == NULL);
        feed_report(ep, 2, next_op_seq, 0, 0, NULL, NULL, NULL);
      }

      // (h) Three consecutive failures (W1, W2, W3 queued before reports): 2nd report blocks + emits 27;
      //     3rd report (for W3 accepted before block) keeps cooldown/until/settle unchanged.
      {
        layer_lost_count = 0;
        assert(ivr_shader_run(1, 10, 147, 16, 16, NULL, 0, NULL, 0, 0) == 1);
        uint64_t w1 = next_op_seq;
        assert(ivr_shader_run(1, 10, 147, 16, 16, NULL, 0, NULL, 0, 0) == 1);
        uint64_t w2 = next_op_seq;
        assert(ivr_shader_run(1, 10, 147, 16, 16, NULL, 0, NULL, 0, 0) == 1);
        uint64_t w3 = next_op_seq;
        uint32_t r1[1] = {IV_OP_FAIL_LAYER_BUDGET}, s1[1] = {(uint32_t)w1}, l1[1] = {147};
        feed_report(ep, 2, w1, 0, 1, r1, s1, l1);
        uint32_t r2[1] = {IV_OP_FAIL_LAYER_BUDGET}, s2[1] = {(uint32_t)w2}, l2[1] = {147};
        feed_report(ep, 2, w2, 0, 1, r2, s2, l2);
        assert(layer_lost_count == 1 && layer_lost_ids[0] == 147 && is_layer_blocked(147));
        IVBlockedLayer *b = ivo_blocked_find(&blocked_layers, 147);
        assert(b != nil);
        double h_cd = b->cooldown_ms, h_until = b->until_ms, h_settle = b->settle_at_ms;
        uint32_t r3[1] = {IV_OP_FAIL_LAYER_BUDGET}, s3[1] = {(uint32_t)w3}, l3[1] = {147};
        feed_report(ep, 2, w3, 0, 1, r3, s3, l3);
        assert(layer_lost_count == 2 && layer_lost_ids[1] == 147);
        assert(b->cooldown_ms == h_cd && b->until_ms == h_until && b->settle_at_ms == h_settle);
      }

      // (i) W1 BUDGET covered by succeeding W2 in same batch, W3 BUDGET defers once, then W4 BUDGET blocks.
      {
        layer_lost_count = 0;
        assert(ivr_shader_run(1, 10, 148, 16, 16, NULL, 0, NULL, 0, 0) == 1);
        uint64_t w1 = next_op_seq;
        assert(ivr_shader_run(1, 10, 148, 16, 16, NULL, 0, NULL, 0, 0) == 1);
        assert(ivr_shader_run(1, 10, 148, 16, 16, NULL, 0, NULL, 0, 0) == 1);
        uint64_t w3 = next_op_seq;
        assert(ivr_shader_run(1, 10, 148, 16, 16, NULL, 0, NULL, 0, 0) == 1);
        uint64_t w4 = next_op_seq;
        uint32_t r1[2] = {IV_OP_FAIL_LAYER_BUDGET, IV_OP_FAIL_LAYER_BUDGET};
        uint32_t s1[2] = {(uint32_t)w1, (uint32_t)w3};
        uint32_t l1[2] = {148, 148};
        feed_report(ep, 2, w3, 0, 2, r1, s1, l1);
        assert(layer_lost_count == 0 && !is_layer_blocked(148));
        assert(ivr_shader_run(1, 10, 148, 16, 16, NULL, 0, NULL, 0, 0) == 1);
        uint32_t r2[1] = {IV_OP_FAIL_LAYER_BUDGET}, s2[1] = {(uint32_t)w4}, l2[1] = {148};
        feed_report(ep, 2, w4, 0, 1, r2, s2, l2);
        assert(layer_lost_count == 1 && layer_lost_ids[0] == 148 && is_layer_blocked(148));
        feed_report(ep, 2, next_op_seq, 0, 0, NULL, NULL, NULL);
      }

      // (j) Overflow report does not clear deferred on an acked write with no record.
      {
        iv_remote_set_layer_cooldown_for_test(50.0, 200.0, 5600.0);
        layer_lost_count = 0;
        assert(ivr_shader_run(1, 10, 149, 16, 16, NULL, 0, NULL, 0, 0) == 1);
        uint64_t w1 = next_op_seq;
        assert(ivr_shader_run(1, 10, 149, 16, 16, NULL, 0, NULL, 0, 0) == 1);
        uint32_t r1[1] = {IV_OP_FAIL_LAYER_BUDGET}, s1[1] = {(uint32_t)w1}, l1[1] = {149};
        feed_report(ep, 2, w1, 0, 1, r1, s1, l1);
        assert(ivr_shader_run(1, 10, 149, 16, 16, NULL, 0, NULL, 0, 0) == 1);
        uint64_t w3 = next_op_seq;
        int resets_j0 = outside_resets;
        feed_report_ex(ep, 2, w3, 0, IV_REPORT_FLAG_OVERFLOW, test_fail_total, 0, NULL, NULL, NULL, NULL);
        assert(outside_resets == resets_j0 + 1);
        IVBlockedLayer *b = ivo_blocked_find(&blocked_layers, 149);
        assert(b != nil && b->deferred);
        feed_report(ep, 2, next_op_seq, 0, 0, NULL, NULL, NULL);
      }

      // (k) A block does not clear deferred: after cooldown expiry, the first persistent failure
      //     with an in-flight write blocks immediately instead of deferring a second time.
      {
        layer_test_now_ms = 5700.0;
        layer_lost_count = 0;
        assert(ivr_shader_run(1, 10, 150, 16, 16, NULL, 0, NULL, 0, 0) == 1);
        uint64_t w1 = next_op_seq;
        assert(ivr_shader_run(1, 10, 150, 16, 16, NULL, 0, NULL, 0, 0) == 1);
        uint64_t w2 = next_op_seq;
        uint32_t r1[1] = {IV_OP_FAIL_LAYER_BUDGET}, s1[1] = {(uint32_t)w1}, l1[1] = {150};
        feed_report(ep, 2, w1, 0, 1, r1, s1, l1);
        assert(layer_lost_count == 0);
        assert(ivr_shader_run(1, 10, 150, 16, 16, NULL, 0, NULL, 0, 0) == 1);
        uint64_t w3 = next_op_seq;
        uint32_t r2[1] = {IV_OP_FAIL_LAYER_BUDGET}, s2[1] = {(uint32_t)w2}, l2[1] = {150};
        feed_report(ep, 2, w2, 0, 1, r2, s2, l2);
        assert(layer_lost_count == 1 && layer_lost_ids[0] == 150 && is_layer_blocked(150));
        IVBlockedLayer *b = ivo_blocked_find(&blocked_layers, 150);
        assert(b != NULL && b->deferred);
        uint32_t r3[1] = {IV_OP_FAIL_LAYER_BUDGET}, s3[1] = {(uint32_t)w3}, l3[1] = {150};
        feed_report(ep, 2, w3, 0, 1, r3, s3, l3);
        assert(layer_lost_count == 2 && layer_lost_ids[1] == 150);
        b = ivo_blocked_find(&blocked_layers, 150);
        layer_test_now_ms = b->settle_at_ms + 1.0;
        int resets_k0 = outside_resets;
        feed_report(ep, 2, next_op_seq, 0, 0, NULL, NULL, NULL);
        b = ivo_blocked_find(&blocked_layers, 150);
        assert(outside_resets == resets_k0 + 1 && !is_layer_blocked(150) && b->deferred);
        assert(ivr_shader_run(1, 10, 150, 16, 16, NULL, 0, NULL, 0, 0) == 1);
        uint64_t w4 = next_op_seq;
        assert(ivr_shader_run(1, 10, 150, 16, 16, NULL, 0, NULL, 0, 0) == 1);
        uint32_t r4[1] = {IV_OP_FAIL_LAYER_BUDGET}, s4[1] = {(uint32_t)w4}, l4[1] = {150};
        feed_report(ep, 2, w4, 0, 1, r4, s4, l4);
        assert(layer_lost_count == 3 && layer_lost_ids[2] == 150 && is_layer_blocked(150));
        feed_report(ep, 2, next_op_seq, 0, 0, NULL, NULL, NULL);
      }

      for (int lid = 140; lid <= 150; ++lid) ivr_layer_destroy(1, lid);
      feed_report(ep, 2, next_op_seq, 0, 0, NULL, NULL, NULL);
    }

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
      assert(ivo_blocked_find(&blocked_layers, 88)->until_ms == T + 550.0);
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
      assert(is_layer_blocked(93) && ivo_blocked_find(&blocked_layers, 93)->owed_reset);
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
  assert(ivr_shader_supported() == 1 && shader_sync_val == 1);
  assert(ivr_layer_supported() == 1 && ivr_layer_render_supported() == 1);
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
  assert(ivr_shader_supported() == 1 && shader_sync_val == 1);
  assert(ivr_layer_supported() == 1 && ivr_layer_render_supported() == 1);
  assert(ivr_mesh_supported() == 1 && mesh_sync_val == 1);
  assert(ivr_attach((__bridge void *)parent, 0, 0) == 1);

  // (4) LAYER_DROP coalescing must stop at MESH_DRAW(L): [MESH(L), DROP(L), MESH(L), DROP(L)] all kept.
  assert(ivr_mesh_draw_batch(1, 210, 16, 16, 1, verts, 4, indices, 6, cmd, 1) == 1);
  ivr_layer_destroy(1, 210);
  assert(ivr_mesh_draw_batch(1, 210, 16, 16, 1, verts, 4, indices, 6, cmd, 1) == 1);
  ivr_layer_destroy(1, 210);
  assert(unacked_ops.count == 4);
  assert(ivo_op_at(0)->op.kind == IV_OP_MESH_DRAW && ivo_op_at(1)->op.kind == IV_OP_LAYER_DROP &&
         ivo_op_at(2)->op.kind == IV_OP_MESH_DRAW && ivo_op_at(3)->op.kind == IV_OP_LAYER_DROP);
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
    assert(ivo_op_at(0)->seq == hol_seq && ivo_op_at(0)->op.kind == IV_OP_LAYER_DROP &&
           ivo_op_at(0)->op.u.layer_drop.layer == 250);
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
      assert(unacked_ops.count == 1 && ivo_op_at(0)->op.kind == IV_OP_LAYER_RENDER);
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
    assert(unacked_ops.count == 1 && ivo_op_at(0)->op.kind == IV_OP_MESH_DRAW);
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
    assert((ivo_op_last()->op.u.mesh_draw.flags & IV_MESH_FLAG_CLEAR) == 0);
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

static void g3d_put_i32(uint8_t *buf, size_t *pos, int32_t v) {
  uint32_t u = (uint32_t)v;
  buf[(*pos)++] = (uint8_t)u;
  buf[(*pos)++] = (uint8_t)(u >> 8);
  buf[(*pos)++] = (uint8_t)(u >> 16);
  buf[(*pos)++] = (uint8_t)(u >> 24);
}
static void g3d_put_f32(uint8_t *buf, size_t *pos, float f) {
  uint32_t u = 0; memcpy(&u, &f, 4); g3d_put_i32(buf, pos, (int32_t)u);
}
static size_t g3d_build_pass(uint8_t *buf, int has_cc, int pipe_id, int vb_id, int tex_id, int samp_id) {
  size_t pos = 0;
  g3d_put_i32(buf, &pos, has_cc);
  g3d_put_f32(buf, &pos, 0.0f); g3d_put_f32(buf, &pos, 0.0f); g3d_put_f32(buf, &pos, 0.0f); g3d_put_f32(buf, &pos, 1.0f);
  g3d_put_i32(buf, &pos, 0); g3d_put_f32(buf, &pos, 1.0f);
  g3d_put_i32(buf, &pos, 0); g3d_put_i32(buf, &pos, 0); g3d_put_i32(buf, &pos, 16); g3d_put_i32(buf, &pos, 16);
  g3d_put_i32(buf, &pos, 1);  // n_draws
  g3d_put_i32(buf, &pos, pipe_id);
  g3d_put_i32(buf, &pos, 1); g3d_put_i32(buf, &pos, vb_id);
  g3d_put_i32(buf, &pos, 0); g3d_put_i32(buf, &pos, 0); g3d_put_i32(buf, &pos, 3); g3d_put_i32(buf, &pos, 0); g3d_put_i32(buf, &pos, 1);
  g3d_put_i32(buf, &pos, 0);  // n_u
  if (tex_id) {
    g3d_put_i32(buf, &pos, 1); g3d_put_i32(buf, &pos, 0); g3d_put_i32(buf, &pos, 0);
    g3d_put_i32(buf, &pos, tex_id); g3d_put_i32(buf, &pos, samp_id);
  } else {
    g3d_put_i32(buf, &pos, 0);
  }
  g3d_put_i32(buf, &pos, 0); g3d_put_i32(buf, &pos, 0); g3d_put_i32(buf, &pos, 0); g3d_put_i32(buf, &pos, 0); g3d_put_i32(buf, &pos, 0);
  return pos;
}

static void gpu3d_guest_tests(NSView *parent) {
  uint64_t ep = epoch + 1;
  uint32_t init_caps = (uint32_t)(MB_GPU3D_CAP_SUPPORTED | MB_GPU3D_CAP_BGRA8_TARGETS);
  // 0) §10.7 byte-for-byte parity when IV_CAP_GPU3D is NOT negotiated: calling every ivr_gpu3d_* hook
  //    must be a no-op and produce an identical wire packet (aside from monotonic serial/slot) to
  //    the baseline without any 3D calls, with IV_CAP_GPU3D clear in the wire header.
  {
    iv_remote_sink base_cfg = {sizeof(base_cfg), IV_WIRE_V2, NULL, notify, receive_packet, NULL,
                               IV_CAP_BACKDROP | IV_CAP_SHADER | IV_CAP_LAYER, 0};
    assert(iv_remote_configure(&base_cfg, ep) == IV_OK);
    assert(ivr_gpu3d_enabled() == 0 && ivr_gpu3d_caps() == 0);
    assert(ivr_attach((__bridge void *)parent, 0, 0) == 1);
    iv_remote_invalidate(1);
    assert(iv_remote_tick(1000.0) == IV_OK);
    NSMutableData *pkt_base = [last_raw_pkt[1] mutableCopy];
    assert(pkt_base != nil && pkt_base.length >= 168);
    assert((rd32_le((const uint8_t *)pkt_base.bytes + 12) & IV_CAP_GPU3D) == 0);
    uint64_t ser_base = rd64_le((const uint8_t *)pkt_base.bytes + 48);
    iv_remote_retire(&last[1], IV_CANCELED);

    uint8_t dummy_b[16] = {1, 2, 3, 4};
    uint8_t dummy_pass[256];
    size_t dplen = g3d_build_pass(dummy_pass, 1, 1, 1, 0, 0);
    assert(ivr_gpu3d_buffer_create(1, 1, 0, dummy_b, 16) == 0);
    assert(ivr_gpu3d_buffer_update(1, 1, 0, dummy_b, 4) == 0);
    assert(ivr_gpu3d_sampler_create(1, 1, 0, 0, 1, 1, 0) == 0);
    assert(ivr_gpu3d_pipeline_create(1, 1, dummy_b, 16) == 0);
    assert(ivr_gpu3d_pass_run(1, 301, 16, 16, 0, dummy_pass, (int)dplen) == 0);
    ivr_gpu3d_buffer_destroy(1, 1);
    ivr_gpu3d_sampler_destroy(1, 1);
    ivr_gpu3d_pipeline_destroy(1, 1);
    ivr_gpu3d_reset(1);
    iv_remote_invalidate(1);
    assert(iv_remote_tick(1000.0) == IV_OK);
    NSMutableData *pkt_after = [last_raw_pkt[1] mutableCopy];
    assert(pkt_after.length == pkt_base.length);
    assert(rd64_le((const uint8_t *)pkt_after.bytes + 48) == ser_base + 1);
    // Normalize only slot (36..40) and serial (48..56) so every other header & payload byte matches.
    memset((uint8_t *)pkt_base.mutableBytes + 36, 0, 4);
    memset((uint8_t *)pkt_after.mutableBytes + 36, 0, 4);
    memset((uint8_t *)pkt_base.mutableBytes + 48, 0, 8);
    memset((uint8_t *)pkt_after.mutableBytes + 48, 0, 8);
    assert([pkt_after isEqualToData:pkt_base]);
    iv_remote_retire(&last[1], IV_RELEASED);
    ivr_detach(1);
    ++ep;
  }
  // 1) IV_CAP_GPU3D requires both SHADER and LAYER.
  {
    iv_remote_sink bad = {sizeof(bad), IV_WIRE_V2, NULL, notify, receive_packet, NULL,
                          IV_CAP_SHADER | IV_CAP_GPU3D, init_caps};
    assert(iv_remote_configure(&bad, ep) == IV_UNSUPPORTED);
  }
  // 2) Configure with IV_CAP_GPU3D (+ IV_CAP_MESH for mixed-write mirror tests) + initial runtime caps.
  iv_remote_sink cfg = {sizeof(cfg), IV_WIRE_V2, NULL, notify, receive_packet, NULL,
                        IV_CAP_BACKDROP | IV_CAP_SHADER | IV_CAP_LAYER | IV_CAP_MESH | IV_CAP_GPU3D, init_caps};
  assert(iv_remote_configure(&cfg, ep) == IV_OK);
  assert(gpu3d_sync_val == 1);
  assert((uint32_t)ivr_gpu3d_caps() == init_caps);
  assert(ivr_attach((__bridge void *)parent, 0, 0) == 1);
  test_fail_total = 0;
  test_rep_g3d_caps = init_caps;
  iv_remote_set_layer_cooldown_for_test(50.0, 200.0, 1000.0);

  // 3) ASan pointer-fixup test: create buffer, immediately overwrite source bytes, verify queued copy intact.
  uint8_t src_b[32];
  for (int i = 0; i < 32; ++i) src_b[i] = (uint8_t)(0x40 + i);
  assert(ivr_gpu3d_buffer_create(1, 1, 0, src_b, 32) == 1);
  memset(src_b, 0xff, sizeof(src_b));
  assert(unacked_ops.count == 1 && ivo_op_at(0)->op.kind == IV_OP_G3D_BUFFER);
  assert(ivo_op_at(0)->op.u.g3d_buffer.data[0] == 0x40 && ivo_op_at(0)->op.u.g3d_buffer.data[31] == 0x5f);
  // Direct queue_op pointer fixup check: stack pointer must be repointed to owned blob.
  {
    uint8_t stack_buf[8] = {1, 2, 3, 4, 5, 6, 7, 8};
    ivo_blob *owned = ivo_blob_new(stack_buf, sizeof(stack_buf));
    iv_op qop = {0};
    qop.kind = IV_OP_G3D_BUFFER;
    qop.u.g3d_buffer.id = 999;
    qop.u.g3d_buffer.total_length = 8;
    qop.u.g3d_buffer.length = 8;
    qop.u.g3d_buffer.data = stack_buf;
    assert(ivo_queue_op(&qop, owned));
    memset(stack_buf, 0xee, sizeof(stack_buf));
    assert(ivo_op_last()->op.u.g3d_buffer.data == owned->data);
    assert(ivo_op_last()->op.u.g3d_buffer.data[0] == 1);
    ivo_queued_op *last_op = &unacked_ops.items[unacked_ops.count - 1];
    unacked_op_bytes -= last_op->wire_bytes;
    unacked_g3d_upload_bytes -= last_op->wire_bytes;
    ivo_blob_release(last_op->source);
    unacked_ops.count -= 1;
    ivo_blob_release(owned);
    next_op_seq -= 1;
  }

  // 4) buffer_update: small (<= 1 MiB) updates shadow and enqueues full replacement; > 1 MiB returns 0.
  uint8_t patch_b[4] = {0xaa, 0xbb, 0xcc, 0xdd};
  assert(ivr_gpu3d_buffer_update(1, 1, 4, patch_b, 4) == 1);
  assert(unacked_ops.count == 2);
  assert(ivo_op_at(1)->op.u.g3d_buffer.offset == 0 && ivo_op_at(1)->op.u.g3d_buffer.length == 32);
  assert(ivo_op_at(1)->op.u.g3d_buffer.data[0] == 0x40 && ivo_op_at(1)->op.u.g3d_buffer.data[4] == 0xaa);
  // Ack those 2 ops.
  feed_report(ep, 10, next_op_seq, 0, 0, NULL, NULL, NULL);
  assert(unacked_ops.count == 0 && unacked_g3d_upload_bytes == 0);

  // Large buffer (> 1 MiB shadow cap): create succeeds, update returns 0!
  uint8_t *big2m = calloc(1, 2 * 1024 * 1024);
  assert(big2m != NULL);
  assert(ivr_gpu3d_buffer_create(1, 2, 0, big2m, 2 * 1024 * 1024) == 1);
  assert(ivr_gpu3d_buffer_update(1, 2, 0, patch_b, 4) == 0);
  feed_report(ep, 10, next_op_seq, 0, 0, NULL, NULL, NULL);

  // 5) Atomic chunk admission & 12 MiB 3D upload sub-quota:
  //    Fill 9 MiB in 3D upload window -> 3 MiB left of 12 MiB sub-quota -> 6 MiB create returns 0 and enqueues ZERO chunks!
  //    Meanwhile, a 2D SHADER_RUN still succeeds because 4 MiB headroom is reserved!
  uint8_t *buf6m = calloc(1, 6 * 1024 * 1024);
  uint8_t *buf3m = calloc(1, 3 * 1024 * 1024);
  assert(buf6m && buf3m);
  assert(ivr_gpu3d_buffer_create(1, 3, 0, buf6m, 6 * 1024 * 1024) == 1);
  assert(ivr_gpu3d_buffer_create(1, 4, 0, buf3m, 3 * 1024 * 1024) == 1);
  NSUInteger before_fail_cnt = unacked_ops.count;
  assert(ivr_gpu3d_buffer_create(1, 5, 0, buf6m, 6 * 1024 * 1024) == 0);
  assert(unacked_ops.count == before_fail_cnt);  // zero partial chunks enqueued!
  assert(ivo_g3d_buffer_find(&g3d_buffers, 5) == NULL);
  // 2D shader create + run still succeeds in the reserved 4 MiB headroom!
  const char *msl = "float4 invar_frag(float2 uv) { return float4(1,0,0,1); }";
  assert(ivr_shader_create(1, 50, msl, (int)strlen(msl)) == 1);
  assert(ivr_shader_run(1, 50, 300, 16, 16, NULL, 0, NULL, 0, 0) == 1);
  // Drop & reset bypass window caps even when total window reaches MaxUnackedOps!
  ivr_gpu3d_buffer_destroy(1, 4);
  assert(ivo_op_last()->op.kind == IV_OP_G3D_BUFFER_DROP);
  while (unacked_ops.count < MaxUnackedOps) {
    assert(ivr_shader_run(1, 50, 300, 16, 16, NULL, 0, NULL, 0, 0) == 1);
  }
  assert(unacked_ops.count == MaxUnackedOps);
  ivr_gpu3d_reset(1);
  assert(ivo_op_last()->op.kind == IV_OP_G3D_RESET);
  feed_report(ep, 10, next_op_seq, 0, 0, NULL, NULL, NULL);
  free(big2m); free(buf6m); free(buf3m);

  // 6) Pre-scan & LAYER_DROP coalescing with G3D_PASS.
  uint8_t pass_cc[256], pass_nocc[256], pass_badtex[256];
  size_t len_cc = g3d_build_pass(pass_cc, 1, 10, 10, 0, 0);
  size_t len_nocc = g3d_build_pass(pass_nocc, 0, 10, 10, 0, 0);
  size_t len_badtex = g3d_build_pass(pass_badtex, 1, 10, 10, 42, 10);  // non-layer texture id 42!
  // Missing pipeline/buffer -> pre-scan rejects synchronously!
  assert(ivr_gpu3d_pass_run(1, 310, 16, 16, 0, pass_cc, (int)len_cc) == 0);
  uint8_t dummy_p[16] = {1, 2, 3};
  assert(ivr_gpu3d_buffer_create(1, 10, 0, src_b, 16) == 1);
  assert(ivr_gpu3d_sampler_create(1, 10, 0, 0, 1, 1, 0) == 1);
  assert(ivr_gpu3d_pipeline_create(1, 10, dummy_p, sizeof(dummy_p)) == 1);
  // Non-layer texture input -> pre-scan rejects synchronously!
  assert(ivr_gpu3d_pass_run(1, 310, 16, 16, 0, pass_badtex, (int)len_badtex) == 0);
  // Valid pass succeeds; LAYER_DROP -> G3D_PASS -> LAYER_DROP does NOT coalesce away 2nd LAYER_DROP!
  assert(ivr_gpu3d_pass_run(1, 310, 16, 16, 0, pass_cc, (int)len_cc) == 1);
  ivr_layer_destroy(1, 310);
  assert(ivr_gpu3d_pass_run(1, 310, 16, 16, 0, pass_cc, (int)len_cc) == 1);
  NSUInteger before_ld2 = unacked_ops.count;
  ivr_layer_destroy(1, 310);
  assert(unacked_ops.count == before_ld2 + 1 && ivo_op_last()->op.kind == IV_OP_LAYER_DROP);
  feed_report(ep, 10, next_op_seq, 0, 0, NULL, NULL, NULL);

  // 7) Compile quota in ivr_present: 3 pipelines (2 units each) -> first packet carries at most 2 pipelines (4 units)!
  assert(ivr_gpu3d_pipeline_create(1, 11, dummy_p, sizeof(dummy_p)) == 1);
  assert(ivr_gpu3d_pipeline_create(1, 12, dummy_p, sizeof(dummy_p)) == 1);
  assert(ivr_gpu3d_pipeline_create(1, 13, dummy_p, sizeof(dummy_p)) == 1);
  iv_remote_invalidate(1);
  assert(iv_remote_tick(1000.0) == IV_OK);
  assert(received[1].op_count == 2);  // 2 pipelines = 4 compile units!
  iv_remote_retire(&last[1], IV_RELEASED);
  feed_report(ep, 10, next_op_seq, 0, 0, NULL, NULL, NULL);

  // 8) Resource failure recovery:
  //    (a) CONTENT failure -> adds to failed_pipelines, NO reset (0 resets), pass referencing it returns 0!
  int r_before = outside_resets;
  assert(ivr_gpu3d_pipeline_create(1, 14, dummy_p, sizeof(dummy_p)) == 1);
  uint64_t seq14 = next_op_seq;
  uint32_t rc_r[1] = {IV_OP_FAIL_G3D_OBJECT_CONTENT}, rc_s[1] = {(uint32_t)seq14}, rc_k[1] = {IV_G3D_OBJ_PIPELINE}, rc_id[1] = {14};
  test_fail_total += 1;
  feed_report_ex(ep, 10, seq14, 0, 0, test_fail_total, 1, rc_r, rc_s, rc_k, rc_id);
  assert(outside_resets == r_before);  // NO reset on CONTENT failure!
  uint8_t pass14[256];
  size_t len14 = g3d_build_pass(pass14, 1, 14, 10, 0, 0);
  assert(ivr_gpu3d_pass_run(1, 311, 16, 16, 0, pass14, (int)len14) == 0);  // blocked by failed_pipelines!

  //    (b) INTERNAL failure -> emits 1 throttled reset!
  layer_test_now_ms = 2000.0;
  flush_reset_tail();
  r_before = outside_resets;
  assert(ivr_gpu3d_pipeline_create(1, 15, dummy_p, sizeof(dummy_p)) == 1);
  uint64_t seq15 = next_op_seq;
  uint32_t ri_r[1] = {IV_OP_FAIL_G3D_OBJECT_INTERNAL}, ri_s[1] = {(uint32_t)seq15}, ri_k[1] = {IV_G3D_OBJ_PIPELINE}, ri_id[1] = {15};
  test_fail_total += 1;
  feed_report_ex(ep, 10, seq15, 0, 0, test_fail_total, 1, ri_r, ri_s, ri_k, ri_id);
  assert(outside_resets == r_before + 1);

  //    (c) Covered INTERNAL failure (replace k fails, replace k+1 succeeds) -> NO reset AND NOT in failed_buffers!
  layer_test_now_ms = 3000.0;
  flush_reset_tail();
  r_before = outside_resets;
  assert(ivr_gpu3d_buffer_create(1, 16, 0, src_b, 16) == 1);
  uint64_t seq16a = next_op_seq;
  assert(ivr_gpu3d_buffer_create(1, 16, 0, src_b, 16) == 1);
  uint64_t seq16b = next_op_seq;
  uint32_t cv_r[1] = {IV_OP_FAIL_G3D_OBJECT_INTERNAL}, cv_s[1] = {(uint32_t)seq16a}, cv_k[1] = {IV_G3D_OBJ_BUFFER}, cv_id[1] = {16};
  test_fail_total += 1;
  feed_report_ex(ep, 10, seq16b, 0, 0, test_fail_total, 1, cv_r, cv_s, cv_k, cv_id);
  assert(outside_resets == r_before);  // covered -> no reset!
  assert(!ivo_u32_set_has(&g3d_failed_buffers, 16));  // covered failure must not be left in failed_buffers

  //    (d) Failure queued BEFORE an emitted reset (watermark g3d_reset_seq), reported AFTER -> ignored (0 resets, not marked failed)!
  layer_test_now_ms = 4000.0;
  flush_reset_tail();
  assert(ivr_gpu3d_buffer_create(1, 17, 0, src_b, 16) == 1);
  uint64_t seq17 = next_op_seq;
  request_reset(0);  // emits reset immediately -> advances g3d_reset_seq >= seq17 without queuing G3D_RESET
  layer_test_now_ms = 4200.0;
  flush_reset_tail();
  r_before = outside_resets;
  uint32_t wm_r[1] = {IV_OP_FAIL_G3D_OBJECT_INTERNAL}, wm_s[1] = {(uint32_t)seq17}, wm_k[1] = {IV_G3D_OBJ_BUFFER}, wm_id[1] = {17};
  test_fail_total += 1;
  feed_report_ex(ep, 10, seq17, 0, 0, test_fail_total, 1, wm_r, wm_s, wm_k, wm_id);
  assert(outside_resets == r_before && !ivo_u32_set_has(&g3d_failed_buffers, 17));
  ivr_gpu3d_reset(1);
  feed_report_ex(ep, 10, next_op_seq, 0, 0, test_fail_total, 0, NULL, NULL, NULL, NULL);

  //    (e) G3D_PASS coverage: pass1 (with clear) fails, pass2 (without clear) succeeds -> NOT covered (blocks target)!
  assert(ivr_gpu3d_buffer_create(1, 10, 0, src_b, 16) == 1);
  assert(ivr_gpu3d_pipeline_create(1, 10, dummy_p, sizeof(dummy_p)) == 1);
  assert(ivr_gpu3d_pass_run(1, 320, 16, 16, 0, pass_cc, (int)len_cc) == 1);
  uint64_t seq_p1 = next_op_seq;
  assert(ivr_gpu3d_pass_run(1, 320, 16, 16, 0, pass_nocc, (int)len_nocc) == 1);
  uint64_t seq_p2 = next_op_seq;
  uint32_t pr[1] = {IV_OP_FAIL_LAYER_BUDGET}, ps[1] = {(uint32_t)seq_p1}, pl[1] = {320};
  test_fail_total += 1;
  feed_report_ex(ep, 10, seq_p2, 0, 0, test_fail_total, 1, pr, ps, pl, NULL);
  assert(is_layer_blocked(320));

  //    (e2) [g1] Clearing G3D_PASS covers an earlier failure on the same target (does NOT block).
  {
    assert(ivr_gpu3d_pass_run(1, 323, 16, 16, 0, pass_cc, (int)len_cc) == 1);
    uint64_t s_a = next_op_seq;
    assert(ivr_gpu3d_pass_run(1, 323, 16, 16, 0, pass_cc, (int)len_cc) == 1);
    uint64_t s_b = next_op_seq;
    uint32_t g1r[1] = {IV_OP_FAIL_LAYER_BUDGET}, g1s[1] = {(uint32_t)s_a}, g1l[1] = {323};
    test_fail_total += 1;
    feed_report_ex(ep, 10, s_b, 0, 0, test_fail_total, 1, g1r, g1s, g1l, NULL);
    assert(!is_layer_blocked(323));
    ivr_layer_destroy(1, 323);
    feed_report_ex(ep, 10, next_op_seq, 0, 0, test_fail_total, 0, NULL, NULL, NULL, NULL);
  }

  //    (e3) [has_cc owed-reset] After unblock inside grace: non-clear G3D_PASS does NOT cancel owed
  //         reset (owed reset still fires); clearing G3D_PASS DOES cancel owed reset (0 resets).
  {
    iv_remote_set_layer_cooldown_for_test(250.0, 2000.0, 40000.0);  // grace = 50 ms
    assert(ivr_gpu3d_pass_run(1, 321, 16, 16, 0, pass_cc, (int)len_cc) == 1);
    uint32_t h1r[1] = {IV_OP_FAIL_LAYER_PENDING}, h1s[1] = {(uint32_t)next_op_seq}, h1l[1] = {321};
    int rr = outside_resets;
    test_fail_total += 1;
    feed_report_ex(ep, 10, next_op_seq, 0, 0, test_fail_total, 1, h1r, h1s, h1l, NULL);
    assert(is_layer_blocked(321) && outside_resets == rr);
    layer_test_now_ms = 40260.0;  // unblocked, inside grace
    assert(ivr_gpu3d_pass_run(1, 321, 16, 16, 0, pass_nocc, (int)len_nocc) == 1);  // non-clear!
    layer_test_now_ms = 40400.0;
    flush_reset_tail();
    assert(outside_resets == rr + 1);  // owed full redraw still fired!

    iv_remote_set_layer_cooldown_for_test(250.0, 2000.0, 42000.0);  // grace = 50 ms
    assert(ivr_gpu3d_pass_run(1, 322, 16, 16, 0, pass_cc, (int)len_cc) == 1);
    uint32_t h2r[1] = {IV_OP_FAIL_LAYER_PENDING}, h2s[1] = {(uint32_t)next_op_seq}, h2l[1] = {322};
    rr = outside_resets;
    test_fail_total += 1;
    feed_report_ex(ep, 10, next_op_seq, 0, 0, test_fail_total, 1, h2r, h2s, h2l, NULL);
    assert(is_layer_blocked(322) && outside_resets == rr);
    layer_test_now_ms = 42260.0;  // unblocked, inside grace
    assert(ivr_gpu3d_pass_run(1, 322, 16, 16, 0, pass_cc, (int)len_cc) == 1);  // clearing!
    layer_test_now_ms = 42400.0;
    flush_reset_tail();
    assert(outside_resets == rr);  // clearing pass canceled owed reset!
    ivr_layer_destroy(1, 321);
    ivr_layer_destroy(1, 322);
    feed_report_ex(ep, 10, next_op_seq, 0, 0, test_fail_total, 0, NULL, NULL, NULL, NULL);
    iv_remote_set_layer_cooldown_for_test(50.0, 200.0, 4500.0);
  }

  //    (e4) [g2] Failure reported for an object already destroyed by the app is ignored.
  {
    layer_test_now_ms = 4600.0;
    flush_reset_tail();
    assert(ivr_gpu3d_buffer_create(1, 21, 0, src_b, 16) == 1);
    uint64_t s21 = next_op_seq;
    feed_report_ex(ep, 10, s21, 0, 0, test_fail_total, 0, NULL, NULL, NULL, NULL);
    ivr_gpu3d_buffer_destroy(1, 21);
    feed_report_ex(ep, 10, next_op_seq, 0, 0, test_fail_total, 0, NULL, NULL, NULL, NULL);
    int rr = outside_resets;
    uint32_t g2r[1] = {IV_OP_FAIL_G3D_OBJECT_INTERNAL}, g2s[1] = {(uint32_t)s21}, g2k[1] = {IV_G3D_OBJ_BUFFER}, g2id[1] = {21};
    test_fail_total += 1;
    feed_report_ex(ep, 10, next_op_seq, 0, 0, test_fail_total, 1, g2r, g2s, g2k, g2id);
    assert(outside_resets == rr && !ivo_u32_set_has(&g3d_failed_buffers, 21));
  }

  //    (e5) [g3] ivr_gpu3d_reset() advances g3d_reset_seq watermark itself (without request_reset).
  {
    assert(ivr_gpu3d_buffer_create(1, 22, 0, src_b, 16) == 1);
    uint64_t wm_before = g3d_reset_seq;
    ivr_gpu3d_reset(1);
    assert(g3d_reset_seq == next_op_seq && g3d_reset_seq > wm_before);
    feed_report_ex(ep, 10, next_op_seq, 0, 0, test_fail_total, 0, NULL, NULL, NULL, NULL);
  }

  //    (f) Runtime gpu3d_caps change in report v3 -> updates ivr_gpu3d_caps() and triggers 1 reset!
  layer_test_now_ms = 5000.0;
  flush_reset_tail();  // settles layer 320's owed delayed reset and starts [5000, 5050) cooldown
  layer_test_now_ms = 5200.0;
  flush_reset_tail();  // exits cooldown
  r_before = outside_resets;
  test_rep_g3d_caps = 0;
  feed_report_ex(ep, 10, next_op_seq, 0, 0, test_fail_total, 0, NULL, NULL, NULL, NULL);
  assert(ivr_gpu3d_caps() == 0 && outside_resets == r_before + 1);

  //    (g) Caps update MUST happen BEFORE entry flush_reset_tail(): when an entry tail reset fires
  //        on the same report that transitions gpu3d_caps from 0 -> non-zero, UI's reset handler
  //        must already see the new non-zero capabilities.
  uint32_t full_caps = (uint32_t)(MB_GPU3D_CAP_SUPPORTED | MB_GPU3D_CAP_MSAA_4X |
                                  MB_GPU3D_CAP_FLOAT_TARGETS | MB_GPU3D_CAP_FLOAT_MSAA |
                                  MB_GPU3D_CAP_BGRA8_TARGETS);
  {
    layer_test_now_ms = 6000.0;
    flush_reset_tail();
    // Immediate reset at 6000 (cooldown [6000, 6050)), arm tail at 6010.
    feed_report_ex(ep, 10, next_op_seq, dev_content_lost, IV_REPORT_FLAG_OVERFLOW, test_fail_total, 0, NULL, NULL, NULL, NULL);
    layer_test_now_ms = 6010.0;
    feed_report_ex(ep, 10, next_op_seq, dev_content_lost, IV_REPORT_FLAG_OVERFLOW, test_fail_total, 0, NULL, NULL, NULL, NULL);
    assert(reset_pending_tail);
    layer_test_now_ms = 6100.0;  // tail due; same report brings gpu3d_caps 0 -> full_caps
    last_reset_seen_g3d_caps = -1;
    test_rep_g3d_caps = full_caps;
    feed_report_ex(ep, 10, next_op_seq, dev_content_lost, 0, test_fail_total, 0, NULL, NULL, NULL, NULL);
    assert(ivr_gpu3d_caps() == (int)full_caps);
    assert(last_reset_seen_g3d_caps == (int)full_caps);
  }

  //    (h) Target flags admission, depth/MSAA pass-scan enforcement, and attachment budget mirror.
  {
    assert(ivr_gpu3d_buffer_create(1, 10, 0, src_b, 16) == 1);
    assert(ivr_gpu3d_pipeline_create(1, 10, dummy_p, sizeof(dummy_p)) == 1);
    // Build a pass with has_cc=1, has_cd=1 (viewport 64x64).
    uint8_t pass_cc_cd[256];
    size_t pos_cd = 0;
    g3d_put_i32(pass_cc_cd, &pos_cd, 1);
    g3d_put_f32(pass_cc_cd, &pos_cd, 0); g3d_put_f32(pass_cc_cd, &pos_cd, 0);
    g3d_put_f32(pass_cc_cd, &pos_cd, 0); g3d_put_f32(pass_cc_cd, &pos_cd, 1);
    g3d_put_i32(pass_cc_cd, &pos_cd, 1); g3d_put_f32(pass_cc_cd, &pos_cd, 1.0f);  // has_cd=1
    g3d_put_i32(pass_cc_cd, &pos_cd, 0); g3d_put_i32(pass_cc_cd, &pos_cd, 0);
    g3d_put_i32(pass_cc_cd, &pos_cd, 64); g3d_put_i32(pass_cc_cd, &pos_cd, 64);
    g3d_put_i32(pass_cc_cd, &pos_cd, 1);
    g3d_put_i32(pass_cc_cd, &pos_cd, 10); g3d_put_i32(pass_cc_cd, &pos_cd, 1); g3d_put_i32(pass_cc_cd, &pos_cd, 10);
    g3d_put_i32(pass_cc_cd, &pos_cd, 0); g3d_put_i32(pass_cc_cd, &pos_cd, 0); g3d_put_i32(pass_cc_cd, &pos_cd, 3);
    g3d_put_i32(pass_cc_cd, &pos_cd, 0); g3d_put_i32(pass_cc_cd, &pos_cd, 1);
    g3d_put_i32(pass_cc_cd, &pos_cd, 0); g3d_put_i32(pass_cc_cd, &pos_cd, 0);
    g3d_put_i32(pass_cc_cd, &pos_cd, 0); g3d_put_i32(pass_cc_cd, &pos_cd, 0); g3d_put_i32(pass_cc_cd, &pos_cd, 0);
    g3d_put_i32(pass_cc_cd, &pos_cd, 0); g3d_put_i32(pass_cc_cd, &pos_cd, 0);

    // Unknown flag bit rejected; DEPTH without clear_depth rejected; MSAA_4X without clear_color rejected.
    assert(ivr_gpu3d_pass_run(1, 330, 64, 64, 16, pass_cc_cd, (int)pos_cd) == 0);
    assert(ivr_gpu3d_pass_run(1, 330, 16, 16, MB_GPU3D_TARGET_DEPTH, pass_cc, (int)len_cc) == 0);
    assert(ivr_gpu3d_pass_run(1, 330, 16, 16, MB_GPU3D_TARGET_MSAA_4X, pass_nocc, (int)len_nocc) == 0);

    // Runtime caps without FLOAT_MSAA rejects FLOAT16|MSAA_4X while allowing FLOAT16 and MSAA_4X separately.
    test_rep_g3d_caps = (uint32_t)(MB_GPU3D_CAP_SUPPORTED | MB_GPU3D_CAP_MSAA_4X | MB_GPU3D_CAP_FLOAT_TARGETS);
    feed_report_ex(ep, 10, next_op_seq, dev_content_lost, 0, test_fail_total, 0, NULL, NULL, NULL, NULL);
    assert(ivr_gpu3d_pass_run(1, 330, 64, 64, MB_GPU3D_TARGET_FLOAT16 | MB_GPU3D_TARGET_MSAA_4X, pass_cc_cd, (int)pos_cd) == 0);
    assert(ivr_gpu3d_pass_run(1, 330, 64, 64, MB_GPU3D_TARGET_FLOAT16, pass_cc_cd, (int)pos_cd) == 1);
    ivr_layer_destroy(1, 330);

    // Restore full_caps: attachment mirror tracks exact mb_gpu3d_calc_rt_mem under the separate
    // IV_GPU3D_RT_LIVE_BYTES (1024 MiB) ledger, independent of IV_GPU3D_LIVE_BYTES (128 MiB buffers),
    // and releases on LAYER_DROP, non-3D rebuild (LAYER_RENDER / 8-bit SHADER_RUN / MESH_DRAW), and G3D_RESET.
    test_rep_g3d_caps = full_caps;
    feed_report_ex(ep, 10, next_op_seq, dev_content_lost, 0, test_fail_total, 0, NULL, NULL, NULL, NULL);
    assert(ivr_gpu3d_pass_run(1, 330, 64, 64,
                              IV_G3D_TARGET_FLOAT16 | IV_G3D_TARGET_DEPTH |
                                  IV_G3D_TARGET_MSAA_4X | IV_G3D_TARGET_MIPMAPS,
                              pass_cc_cd, (int)pos_cd) == 1);
    uint64_t exp_rt = mb_gpu3d_calc_rt_mem(64, 64, MB_GPU3D_FMT_RGBA16_FLOAT, MB_GPU3D_FMT_DEPTH32_FLOAT, 4, 1);
    assert(g3d_live_rt_bytes == (size_t)exp_rt && g3d_live_rt_bytes > 0);
    ivr_layer_destroy(1, 330);
    assert(g3d_live_rt_bytes == 0);
    // [adapted t03 + separate RT ledger boundaries + independence]
    {
      int dm = IV_G3D_TARGET_DEPTH | IV_G3D_TARGET_MSAA_4X;
      uint64_t rt_56 = mb_gpu3d_calc_rt_mem(4096, 4096, MB_GPU3D_FMT_BGRA8_UNORM, MB_GPU3D_FMT_DEPTH32_FLOAT, 4, 1);
      uint64_t rt_57 = mb_gpu3d_calc_rt_mem(4096, 3185, MB_GPU3D_FMT_BGRA8_UNORM, MB_GPU3D_FMT_DEPTH32_FLOAT, 4, 1);
      uint64_t rt_58 = mb_gpu3d_calc_rt_mem(64, 49, MB_GPU3D_FMT_BGRA8_UNORM, MB_GPU3D_FMT_DEPTH32_FLOAT, 4, 1);
      uint64_t rt_59 = mb_gpu3d_calc_rt_mem(64, 2, MB_GPU3D_FMT_BGRA8_UNORM, MB_GPU3D_FMT_DEPTH32_FLOAT, 4, 1);
      assert(rt_56 > (uint64_t)IV_GPU3D_RT_LIVE_BYTES / 2 && rt_56 < (uint64_t)IV_GPU3D_RT_LIVE_BYTES);
      assert(rt_56 + rt_57 + rt_58 <= (uint64_t)IV_GPU3D_RT_LIVE_BYTES &&
             rt_56 + rt_57 + rt_58 + rt_59 > (uint64_t)IV_GPU3D_RT_LIVE_BYTES);
      // Repeating a >512 MiB pass on the same layer replaces its old mirror (kills m02).
      assert(ivr_gpu3d_pass_run(1, 334, 4096, 4096, dm, pass_cc_cd, (int)pos_cd) == 1);
      assert(ivr_gpu3d_pass_run(1, 334, 4096, 4096, dm, pass_cc_cd, (int)pos_cd) == 1);
      assert(g3d_live_rt_bytes == (size_t)rt_56);
      // Fill RT ledger to 1,073,740,032 B (just fits <= 1024 MiB), then 4,608 B more is rejected!
      assert(ivr_gpu3d_pass_run(1, 335, 4096, 3185, dm, pass_cc_cd, (int)pos_cd) == 1);
      int32_t vp_h49 = 49, vp_h2 = 2, vp_h64 = 64;
      memcpy(pass_cc_cd + 40, &vp_h49, 4);
      assert(ivr_gpu3d_pass_run(1, 336, 64, 49, dm, pass_cc_cd, (int)pos_cd) == 1);
      assert(g3d_live_rt_bytes == (size_t)(rt_56 + rt_57 + rt_58));
      memcpy(pass_cc_cd + 40, &vp_h2, 4);
      assert(ivr_gpu3d_pass_run(1, 337, 64, 2, dm, pass_cc_cd, (int)pos_cd) == 0);
      memcpy(pass_cc_cd + 40, &vp_h64, 4);
      feed_report_ex(ep, 10, next_op_seq, dev_content_lost, 0, test_fail_total, 0, NULL, NULL, NULL, NULL);
      // Ledger independence: with RT at ~1024 MiB, buffer ledger still accepts full 128 MiB and rejects +16 B!
      // (Drop buffer 10 first so live buffer bytes start at 0, then recreate 16 x 8 MiB.)
      ivr_gpu3d_buffer_destroy(1, 10);
      feed_report_ex(ep, 10, next_op_seq, dev_content_lost, 0, test_fail_total, 0, NULL, NULL, NULL, NULL);
      uint8_t *big8m = (uint8_t *)calloc(1, IV_G3D_BUFFER_MAX);
      assert(big8m != NULL);
      for (int bi = 0; bi < 16; ++bi) {
        assert(ivr_gpu3d_buffer_create(1, 500 + bi, 0, big8m, IV_G3D_BUFFER_MAX) == 1);
        feed_report_ex(ep, 10, next_op_seq, dev_content_lost, 0, test_fail_total, 0, NULL, NULL, NULL, NULL);
      }
      assert(g3d_live_buffer_bytes == (size_t)IV_GPU3D_LIVE_BYTES);
      assert(ivr_gpu3d_buffer_create(1, 599, 0, src_b, 16) == 0);
      // With buffers at 128 MiB (100% full), drop RT layers and run a 576 MiB RT pass -> SUCCEEDS!
      ivr_layer_destroy(1, 334);
      ivr_layer_destroy(1, 335);
      ivr_layer_destroy(1, 336);
      assert(g3d_live_rt_bytes == 0);
      // Point pass_cc_cd's vertex buffer at id 500 (buffer 10 was dropped).
      int32_t vb500 = 500; memcpy(pass_cc_cd + 56, &vb500, 4);
      assert(ivr_gpu3d_pass_run(1, 334, 4096, 4096, dm, pass_cc_cd, (int)pos_cd) == 1);
      assert(g3d_live_rt_bytes == (size_t)rt_56);
      int32_t vb10 = 10; memcpy(pass_cc_cd + 56, &vb10, 4);
      free(big8m);
      ivr_gpu3d_reset(1);
      assert(g3d_live_rt_bytes == 0 && g3d_live_buffer_bytes == 0);
      ivr_layer_destroy(1, 334);
      feed_report_ex(ep, 10, next_op_seq, dev_content_lost, 0, test_fail_total, 0, NULL, NULL, NULL, NULL);
    }
    // [t04 + m07 killer] 8-bit LAYER_RENDER, SHADER_RUN, and MESH_DRAW over a FLOAT16 3D target clear
    // the guest attachment mirror (kills m05, m06, m07).
    {
      int fl = IV_G3D_TARGET_FLOAT16 | IV_G3D_TARGET_DEPTH | IV_G3D_TARGET_MSAA_4X;
      float rect0[IV_INSTANCE_FLOATS] = {0};
      static const float mv[4 * 4] = {0, 0, 0, 0, 16, 0, 1, 0, 16, 16, 1, 1, 0, 16, 0, 1};
      static const int32_t mi[6] = {0, 1, 2, 0, 2, 3};
      float mc[24] = {0};
      mc[0] = 0.0f; mc[1] = 6.0f; mc[7] = 1.0f; mc[16] = 1.0f;
      assert(ivr_gpu3d_buffer_create(1, 10, 0, src_b, 16) == 1);
      assert(ivr_gpu3d_pipeline_create(1, 10, dummy_p, sizeof(dummy_p)) == 1);
      // (1) LAYER_RENDER clears mirror (m05)
      assert(ivr_gpu3d_pass_run(1, 335, 64, 64, fl, pass_cc_cd, (int)pos_cd) == 1);
      assert(g3d_live_rt_bytes > 0);
      assert(ivr_layer_render(1, 335, 16, 16, 1.0, rect0, 1) == 1);
      assert(g3d_live_rt_bytes == 0);
      // (2) 8-bit SHADER_RUN clears mirror (m06)
      assert(ivr_gpu3d_pass_run(1, 336, 64, 64, fl, pass_cc_cd, (int)pos_cd) == 1);
      assert(g3d_live_rt_bytes > 0);
      assert(ivr_shader_create(1, 4097, "x", 1) == 1);
      assert(ivr_shader_run(1, 4097, 336, 64, 64, NULL, 0, NULL, 0, 0) == 1);
      assert(g3d_live_rt_bytes == 0);
      // (3) MESH_DRAW clears mirror (m07)
      assert(ivr_gpu3d_pass_run(1, 337, 64, 64, fl, pass_cc_cd, (int)pos_cd) == 1);
      assert(g3d_live_rt_bytes > 0);
      assert(ivr_mesh_draw_batch(1, 337, 16, 16, 1, mv, 4, mi, 6, mc, 1) == 1);
      assert(g3d_live_rt_bytes == 0);
      ivr_layer_destroy(1, 335);
      ivr_layer_destroy(1, 336);
      ivr_layer_destroy(1, 337);
      feed_report_ex(ep, 10, next_op_seq, dev_content_lost, 0, test_fail_total, 0, NULL, NULL, NULL, NULL);
    }
    feed_report_ex(ep, 10, next_op_seq, dev_content_lost, 0, test_fail_total, 0, NULL, NULL, NULL, NULL);
  }

  test_rep_g3d_caps = 0;
  iv_remote_set_layer_cooldown_for_test(2000.0, 64000.0, 0.0);
  ivr_detach(1);
}

static void targeted_wake(void *parent) {
  n = 0;
  memset(scene, 0, sizeof(scene));
  // Drain any pending frame on surface 1 before attaching surface 2.
  if (surfaces[@1]->pending) {
    assert(iv_remote_tick(ivr_now()) == IV_OK);
    iv_remote_retire(&last[1], IV_RELEASED);
  }
  assert(ivr_attach(parent, 0, 0) == 2);
  assert(iv_remote_tick(ivr_now()) == IV_OK);
  iv_remote_retire(&last[2], IV_RELEASED);
  assert(!surfaces[@1]->pending && !surfaces[@2]->pending);

  // 1. Targeted request for surface 2 with current == nil must not dirty surface 1.
  int p1 = packets[1], p2 = packets[2];
  ivr_request_surface(2);
  assert(!surfaces[@1]->pending && surfaces[@2]->pending);
  assert(iv_remote_tick(ivr_now()) == IV_OK);
  assert(packets[1] == p1 && packets[2] == p2 + 1);
  iv_remote_retire(&last[2], IV_RELEASED);

  // Unknown positive wid must not broadcast.
  ivr_request_surface(999);
  assert(!surfaces[@1]->pending && !surfaces[@2]->pending);

  // 2. In-tick animation schedule must not swallow a subsequent external urgent wake.
  in_tick_reschedule = 2;
  ivr_request_surface(2);
  int before = notify_calls;
  assert(iv_remote_tick(ivr_now()) == IV_OK);
  iv_remote_retire(&last[2], IV_RELEASED);
  // Two in-tick schedule() calls coalesce to 1 wake.
  assert(notify_calls == before + 1 && scheduled_in_tick && !scheduled_external);

  // External invalidate while scheduled_in_tick == YES must still wake once, then coalesce.
  iv_remote_invalidate(2);
  assert(notify_calls == before + 2 && scheduled_external);
  iv_remote_invalidate(2);
  iv_remote_invalidate(1);
  assert(notify_calls == before + 2);

  // 3. Keyboard input path (input.h) runs with ticking == NO and wakes even after in-tick schedule.
  assert(iv_remote_tick(ivr_now()) == IV_OK);
  iv_remote_retire(&last[1], IV_RELEASED);
  iv_remote_retire(&last[2], IV_RELEASED);
  assert(scheduled_in_tick && !scheduled_external);
  before = notify_calls;
  key_reschedule = 1;
  NSEvent *keyDown = [NSEvent keyEventWithType:NSEventTypeKeyDown location:NSZeroPoint modifierFlags:0
      timestamp:0 windowNumber:0 context:nil characters:@"a" charactersIgnoringModifiers:@"a"
      isARepeat:NO keyCode:0];
  assert(event((__bridge void *)surfaces[@2], (__bridge void *)keyDown, 0, 0) == 1);
  key_reschedule = 0;
  assert(notify_calls == before + 1 && scheduled_external);

  in_tick_reschedule = 0;
  assert(iv_remote_tick(ivr_now()) == IV_OK);
  iv_remote_retire(&last[2], IV_RELEASED);
  ivr_detach(2);
}

static int wake_after_hook_wid = 0;
static int wake_after_target_wid = 0;  // 0: ivr_wake_after; >0: ivr_wake_after_for(target_wid, ms)
static double wake_after_hook_ms = 0;
static void idle_diag_pre_present_hook(int wid) {
  if (wake_after_hook_wid == wid) {
    int twid = wake_after_target_wid;
    wake_after_hook_wid = 0;
    wake_after_target_wid = 0;
    if (twid > 0) ivr_wake_after_for(twid, wake_after_hook_ms);
    else ivr_wake_after(wake_after_hook_ms);
  }
  if (wid == 1) {
    if (dirty_hook_mode == 1) ivr_dirty(0, 0, 0, 0);
    else if (dirty_hook_mode == 2) ivr_dirty(500, 500, 10, 10);
    else if (dirty_hook_mode == 3) ivr_dirty(0, 0, 10, -1);
    else if (dirty_hook_mode == 4) ivr_dirty(2, 2, 10, 10);
  }
}

static void pump_until(BOOL (^done)(void), double timeout_ms) {
  double t0 = ivr_now();
  while (!done() && ivr_now() - t0 < timeout_ms) {
    [NSRunLoop.currentRunLoop runUntilDate:[NSDate dateWithTimeIntervalSinceNow:0.005]];
  }
}

static void idle_wake_and_noop_skip(void *parent) {
  n = 0;
  memset(scene, 0, sizeof(scene));
  custom_present_r = custom_present_g = custom_present_b = 0;
  if (surfaces[@1]->pending) {
    assert(iv_remote_tick(ivr_now()) == IV_OK);
    iv_remote_retire(&last[1], IV_RELEASED);
  }
  assert(ivr_attach(parent, 0, 0) == 2);
  assert(iv_remote_tick(ivr_now()) == IV_OK);
  iv_remote_retire(&last[2], IV_RELEASED);
  assert(!surfaces[@1]->pending && !surfaces[@2]->pending);

  // 1. ivr_wake_after called during surface 2's frame wakes ONLY surface 2 (never idle sibling 1).
  frame_pre_present_hook = idle_diag_pre_present_hook;
  wake_after_hook_wid = 2;
  wake_after_target_wid = 0;
  wake_after_hook_ms = 15;
  ivr_request_surface(2);
  assert(iv_remote_tick(ivr_now()) == IV_OK);
  iv_remote_retire(&last[2], IV_RELEASED);
  assert(!surfaces[@1]->pending && !surfaces[@2]->pending);
  pump_until(^BOOL { return surfaces[@2]->pending != 0; }, 1000.0);
  assert(surfaces[@2]->pending && !surfaces[@1]->pending);
  int p1 = packets[1], p2 = packets[2];
  assert(iv_remote_tick(ivr_now()) == IV_OK);
  assert(packets[1] == p1 && packets[2] == p2 + 1);
  iv_remote_retire(&last[2], IV_RELEASED);

  // 1b. Logical window switch: ivr_wake_after_for(2, 15) during surface 1's dispatch wakes ONLY surface 2.
  wake_after_hook_wid = 1;
  wake_after_target_wid = 2;
  wake_after_hook_ms = 15;
  ivr_request_surface(1);
  assert(iv_remote_tick(ivr_now()) == IV_OK);
  iv_remote_retire(&last[1], IV_RELEASED);
  assert(!surfaces[@1]->pending && !surfaces[@2]->pending);
  pump_until(^BOOL { return surfaces[@2]->pending != 0; }, 1000.0);
  assert(surfaces[@2]->pending && !surfaces[@1]->pending);
  assert(iv_remote_tick(ivr_now()) == IV_OK);
  iv_remote_retire(&last[2], IV_RELEASED);

  // 1c. Unknown positive wid in ivr_wake_after_for(999, 15) must not broadcast.
  ivr_wake_after_for(999, 15);
  [NSRunLoop.currentRunLoop runUntilDate:[NSDate dateWithTimeIntervalSinceNow:0.06]];
  assert(!surfaces[@1]->pending && !surfaces[@2]->pending);

  // 2. Detaching surface 2 while its scoped wake is armed and reusing wid=2 must not wake the new surface.
  wake_after_hook_wid = 2;
  wake_after_target_wid = 0;
  wake_after_hook_ms = 25;
  ivr_request_surface(2);
  assert(iv_remote_tick(ivr_now()) == IV_OK);
  iv_remote_retire(&last[2], IV_RELEASED);
  ivr_detach(2);
  assert(ivr_attach(parent, 0, 0) == 2);
  assert(iv_remote_tick(ivr_now()) == IV_OK);
  iv_remote_retire(&last[2], IV_RELEASED);
  assert(!surfaces[@1]->pending && !surfaces[@2]->pending);
  [NSRunLoop.currentRunLoop runUntilDate:[NSDate dateWithTimeIntervalSinceNow:0.08]];
  assert(!surfaces[@1]->pending && !surfaces[@2]->pending);

  // 2b. Background-thread ivr_wake_after_for(2, 30) + detach + reuse wid=2 must not wake the new surface.
  {
    dispatch_group_t grp = dispatch_group_create();
    dispatch_group_async(grp, dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0), ^{
      assert(!NSThread.isMainThread);
      ivr_wake_after_for(2, 30);
    });
    assert(dispatch_group_wait(grp, dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC)) == 0);
    ivr_detach(2);
    assert(ivr_attach(parent, 0, 0) == 2);
    assert(iv_remote_tick(ivr_now()) == IV_OK);
    iv_remote_retire(&last[2], IV_RELEASED);
    assert(!surfaces[@1]->pending && !surfaces[@2]->pending);
    [NSRunLoop.currentRunLoop runUntilDate:[NSDate dateWithTimeIntervalSinceNow:0.09]];
    assert(!surfaces[@1]->pending && !surfaces[@2]->pending);
  }

  // 3. ivr_wake_after called outside any surface dispatch (current == nil) still broadcasts to all.
  ivr_wake_after(15);
  pump_until(^BOOL { return surfaces[@1]->pending && surfaces[@2]->pending; }, 1000.0);
  assert(surfaces[@1]->pending && surfaces[@2]->pending);
  assert(iv_remote_tick(ivr_now()) == IV_OK);
  iv_remote_retire(&last[1], IV_RELEASED);
  iv_remote_retire(&last[2], IV_RELEASED);

  // 4. Zero-damage unchanged frames skip wire encoding/submit, while every real change still submits.
  p1 = packets[1];
  dirty_hook_mode = 1;  // ivr_dirty(0, 0, 0, 0)
  ivr_request_surface(1);
  assert(iv_remote_tick(ivr_now()) == IV_OK && packets[1] == p1);
  dirty_hook_mode = 2;  // clipped out-of-bounds dirty rect
  ivr_request_surface(1);
  assert(iv_remote_tick(ivr_now()) == IV_OK && packets[1] == p1);

  // Calling ivr_present without ivr_dirty (dirty_told == 0) never skips.
  dirty_hook_mode = 0;
  ivr_request_surface(1);
  assert(iv_remote_tick(ivr_now()) == IV_OK && packets[1] == p1 + 1);
  iv_remote_retire(&last[1], IV_RELEASED);
  p1 = packets[1];

  // Negative height dirty rect forces full redraw.
  dirty_hook_mode = 3;
  ivr_request_surface(1);
  assert(iv_remote_tick(ivr_now()) == IV_OK && packets[1] == p1 + 1);
  assert(received[1].flags & IV_FULL_FRAME);
  iv_remote_retire(&last[1], IV_RELEASED);
  p1 = packets[1];

  // Positive in-bounds dirty rect sends a delta packet.
  dirty_hook_mode = 4;
  ivr_request_surface(1);
  assert(iv_remote_tick(ivr_now()) == IV_OK && packets[1] == p1 + 1);
  assert(received[1].damage_count == 1 && received[1].flags == 0);
  iv_remote_retire(&last[1], IV_RELEASED);
  p1 = packets[1];

  // 4b. Failed outer encode (IV_NO_SPACE) invalidates skip baseline AND forces IV_FULL_FRAME on retry
  //     both when the retry reports zero damage AND when the retry reports unrelated partial damage.
  fail_next_encode_no_space = 1;
  dirty_hook_mode = 4;
  ivr_request_surface(1);
  assert(iv_remote_tick(ivr_now()) == IV_NO_SPACE && packets[1] == p1);
  // Zero-damage retry must NOT skip and must emit IV_FULL_FRAME.
  dirty_hook_mode = 1;
  ivr_request_surface(1);
  assert(iv_remote_tick(ivr_now()) == IV_OK && packets[1] == p1 + 1);
  assert(received[1].flags & IV_FULL_FRAME);
  iv_remote_retire(&last[1], IV_RELEASED);
  p1 = packets[1];
  // Unrelated partial-damage retry after IV_NO_SPACE must STILL emit IV_FULL_FRAME.
  fail_next_encode_no_space = 1;
  dirty_hook_mode = 4;
  ivr_request_surface(1);
  assert(iv_remote_tick(ivr_now()) == IV_NO_SPACE && packets[1] == p1);
  dirty_hook_mode = 4;
  ivr_request_surface(1);
  assert(iv_remote_tick(ivr_now()) == IV_OK && packets[1] == p1 + 1);
  assert((received[1].flags & IV_FULL_FRAME) && received[1].damage_count == 0);
  iv_remote_retire(&last[1], IV_RELEASED);
  p1 = packets[1];
  // Failed expand_rows (count = -1) also invalidates baseline so zero-damage retry emits IV_FULL_FRAME.
  custom_present_rows = *scene;
  custom_present_count = -1;
  dirty_hook_mode = 4;
  ivr_request_surface(1);
  assert(iv_remote_tick(ivr_now()) == IV_LIMIT && packets[1] == p1);
  custom_present_rows = NULL;
  custom_present_count = 0;
  dirty_hook_mode = 1;
  ivr_request_surface(1);
  assert(iv_remote_tick(ivr_now()) == IV_OK && packets[1] == p1 + 1);
  assert(received[1].flags & IV_FULL_FRAME);
  iv_remote_retire(&last[1], IV_RELEASED);
  p1 = packets[1];

  // Explicit iv_remote_invalidate overrides zero-damage skip once; subsequent unchanged ticks skip again.
  dirty_hook_mode = 1;
  iv_remote_invalidate(1);
  assert(iv_remote_tick(ivr_now()) == IV_OK && packets[1] == p1 + 1);
  iv_remote_retire(&last[1], IV_RELEASED);
  p1 = packets[1];
  ivr_request_surface(1);
  assert(iv_remote_tick(ivr_now()) == IV_OK && packets[1] == p1);

  // Explicit iv_remote_request (with receipt ticket) overrides zero-damage skip.
  uint64_t tkt = iv_remote_request(1);
  assert(iv_remote_tick(ivr_now()) == IV_OK && packets[1] == p1 + 1 && received[1].ticket == tkt);
  iv_remote_cancel(1, tkt);
  iv_remote_retire(&last[1], IV_RELEASED);
  p1 = packets[1];

  // Clear color change or instance count change overrides zero-damage skip.
  custom_present_r = 0.25;
  ivr_request_surface(1);
  assert(iv_remote_tick(ivr_now()) == IV_OK && packets[1] == p1 + 1);
  iv_remote_retire(&last[1], IV_RELEASED);
  custom_present_r = 0;
  ivr_request_surface(1);
  assert(iv_remote_tick(ivr_now()) == IV_OK && packets[1] == p1 + 2);
  iv_remote_retire(&last[1], IV_RELEASED);
  p1 = packets[1];
  n = 1;
  scene[0][2] = scene[0][3] = 8;
  ivr_request_surface(1);
  assert(iv_remote_tick(ivr_now()) == IV_OK && packets[1] == p1 + 1);
  iv_remote_retire(&last[1], IV_RELEASED);
  n = 0;
  memset(scene, 0, sizeof(scene));
  ivr_request_surface(1);
  assert(iv_remote_tick(ivr_now()) == IV_OK && packets[1] == p1 + 2);
  iv_remote_retire(&last[1], IV_RELEASED);
  p1 = packets[1];

  // Resize or IV_CANCELED resets has_submitted so the next frame submits even with zero damage.
  assert(iv_remote_resize(1, 100, 100, 1) == IV_OK);
  assert(iv_remote_tick(ivr_now()) == IV_OK && packets[1] == p1 + 1);
  iv_remote_retire(&last[1], IV_CANCELED);
  assert(iv_remote_tick(ivr_now()) == IV_OK && packets[1] == p1 + 2);
  iv_remote_retire(&last[1], IV_RELEASED);
  p1 = packets[1];

  // Dirty glyph upload or pending image drop overrides zero-damage skip.
  glyphs = 1;
  ivr_request_surface(1);
  assert(iv_remote_tick(ivr_now()) == IV_OK && packets[1] == p1 + 1);
  iv_remote_retire(&last[1], IV_RELEASED);
  glyphs = 0;
  p1 = packets[1];
  uint8_t tiny[20] = "MBRAWPRE";
  tiny[8] = tiny[12] = 1;
  int img = ivr_image_load(tiny, sizeof(tiny), 0);
  assert(img > 0);
  await_image(img);
  // Transient image bind failure (IV_NO_SPACE) must invalidate baseline so subsequent zero/out-of-bounds
  // damage and unrelated partial damage retries emit IV_FULL_FRAME.
  scene[0][2] = scene[0][3] = 4; scene[0][5] = 4; scene[0][20] = (float)img;
  n = 1;
  fail_next_image_bind_no_space = 1;
  dirty_hook_mode = 4;
  ivr_request_surface(1);
  assert(iv_remote_tick(ivr_now()) == IV_NO_SPACE && packets[1] == p1);
  // Remove image, report only out-of-bounds damage: must NOT skip and must emit IV_FULL_FRAME.
  n = 0;
  memset(scene, 0, sizeof(scene));
  dirty_hook_mode = 2;
  ivr_request_surface(1);
  assert(iv_remote_tick(ivr_now()) == IV_OK && packets[1] == p1 + 1);
  assert(received[1].flags & IV_FULL_FRAME);
  iv_remote_retire(&last[1], IV_RELEASED);
  p1 = packets[1];
  // Bind failure followed by unrelated partial damage retry must ALSO emit IV_FULL_FRAME.
  scene[0][2] = scene[0][3] = 4; scene[0][5] = 4; scene[0][20] = (float)img;
  n = 1;
  fail_next_image_bind_no_space = 1;
  dirty_hook_mode = 4;
  ivr_request_surface(1);
  assert(iv_remote_tick(ivr_now()) == IV_NO_SPACE && packets[1] == p1);
  n = 0;
  memset(scene, 0, sizeof(scene));
  dirty_hook_mode = 4;
  ivr_request_surface(1);
  assert(iv_remote_tick(ivr_now()) == IV_OK && packets[1] == p1 + 1);
  assert((received[1].flags & IV_FULL_FRAME) && received[1].damage_count == 0);
  iv_remote_retire(&last[1], IV_RELEASED);
  p1 = packets[1];
  dirty_hook_mode = 1;
  scene[0][2] = scene[0][3] = 4; scene[0][5] = 4; scene[0][20] = (float)img;
  n = 1;
  ivr_request_surface(1);
  assert(iv_remote_tick(ivr_now()) == IV_OK && packets[1] == p1 + 1);
  iv_remote_retire(&last[1], IV_RELEASED);
  p1 = packets[1];
  // Same image bound & clean: zero-damage skips.
  ivr_request_surface(1);
  assert(iv_remote_tick(ivr_now()) == IV_OK && packets[1] == p1);
  // Freeing the bound image queues IV_DROP: must submit even with zero damage.
  n = 0;
  memset(scene, 0, sizeof(scene));
  ivr_image_free(img);
  assert(iv_remote_tick(ivr_now()) == IV_OK && packets[1] == p1 + 1);
  assert(received[1].update_count >= 1 && received[1].updates[0].format == IV_DROP);
  iv_remote_retire(&last[1], IV_RELEASED);

  dirty_hook_mode = 0;
  frame_pre_present_hook = NULL;
  ivr_detach(2);
}

static void configurable_live_bytes_tests(NSView *parent) {
  const uint32_t all_caps = IV_CAP_SHADER | IV_CAP_LAYER | IV_CAP_MESH | IV_CAP_GPU3D;
  const uint32_t g3d_caps = (uint32_t)(MB_GPU3D_CAP_SUPPORTED | MB_GPU3D_CAP_MSAA_4X |
                                       MB_GPU3D_CAP_FLOAT_TARGETS | MB_GPU3D_CAP_FLOAT_MSAA |
                                       MB_GPU3D_CAP_BGRA8_TARGETS);
  uint64_t ep = epoch + 100;

  // 1) Legacy struct_size (omitting live_bytes) ignores out-of-range trailing bytes (256 and 2 GiB)
  //    and defaults to IV_GPU_LIVE_BYTES (128 MiB).
  const uint64_t legacy_garbage[2] = {256ULL, 2ULL * 1024 * 1024 * 1024};
  for (size_t gi = 0; gi < 2; ++gi) {
    iv_remote_sink legacy_cfg = {
        (uint32_t)offsetof(iv_remote_sink, live_bytes), IV_WIRE_V2, NULL, notify, receive_packet, NULL,
        all_caps, g3d_caps, legacy_garbage[gi]};
    assert(iv_remote_configure(&legacy_cfg, ep) == IV_OK);
    assert(sink_live_bytes == (uint64_t)IV_GPU_LIVE_BYTES);
  }

  // 2) Out-of-range live_bytes rejected fail-closed with IV_INVALID without clobbering sink_live_bytes.
  const uint64_t bad_vals[] = {
      256ULL,
      64ULL * 1024 * 1024,
      (uint64_t)IV_GPU_LIVE_BYTES - 1ULL,
      (uint64_t)IV_GPU_LIVE_BYTES_MAX + 1ULL,
      2ULL * 1024 * 1024 * 1024,
  };
  for (size_t i = 0; i < sizeof(bad_vals) / sizeof(bad_vals[0]); ++i) {
    iv_remote_sink bad = {sizeof(bad), IV_WIRE_V2, NULL, notify, receive_packet, NULL, all_caps, g3d_caps, bad_vals[i]};
    assert(iv_remote_configure(&bad, ep + 1) == IV_INVALID);
    assert(sink_live_bytes == (uint64_t)IV_GPU_LIVE_BYTES);
  }

  // Build minimal valid shader, layer_render, mesh, and gpu3d pass payloads to exercise all 4 pre-checks.
  assert(ivr_attach((__bridge void *)parent, 0, 0) == 1);
  assert(iv_remote_resize(1, 100, 100, 1) == IV_OK);
  assert(iv_remote_tick(ivr_now()) == IV_OK);
  iv_remote_retire(&last[1], IV_RELEASED);
  assert(ivr_shader_create(1, 701, "void main(){}", 13) == 1);
  float rect[IV_INSTANCE_FLOATS] = {0};
  float mverts[3 * IV_MESH_VERT_FLOATS] = {0, 0, 0, 0,  16, 0, 1, 0,  0, 16, 0, 1};
  int32_t midx[3] = {0, 1, 2};
  float mcmd[IV_MESH_CMD_FLOATS] = {0};
  mcmd[1] = 3.0f;
  uint8_t dummy_p[16] = {1};
  uint8_t src_b[16] = {0};
  assert(ivr_gpu3d_buffer_create(1, 701, 0, src_b, 16) == 1);
  assert(ivr_gpu3d_pipeline_create(1, 701, dummy_p, sizeof(dummy_p)) == 1);
  uint8_t g3d_pass[256];
  size_t pos = 0;
  g3d_put_i32(g3d_pass, &pos, 1);
  g3d_put_f32(g3d_pass, &pos, 0); g3d_put_f32(g3d_pass, &pos, 0);
  g3d_put_f32(g3d_pass, &pos, 0); g3d_put_f32(g3d_pass, &pos, 1);
  g3d_put_i32(g3d_pass, &pos, 0); g3d_put_f32(g3d_pass, &pos, 1.0f);
  g3d_put_i32(g3d_pass, &pos, 0); g3d_put_i32(g3d_pass, &pos, 0);
  g3d_put_i32(g3d_pass, &pos, 64); g3d_put_i32(g3d_pass, &pos, 64);
  g3d_put_i32(g3d_pass, &pos, 1);
  g3d_put_i32(g3d_pass, &pos, 701); g3d_put_i32(g3d_pass, &pos, 1); g3d_put_i32(g3d_pass, &pos, 701);
  g3d_put_i32(g3d_pass, &pos, 0); g3d_put_i32(g3d_pass, &pos, 0); g3d_put_i32(g3d_pass, &pos, 3);
  g3d_put_i32(g3d_pass, &pos, 0); g3d_put_i32(g3d_pass, &pos, 1);
  g3d_put_i32(g3d_pass, &pos, 0); g3d_put_i32(g3d_pass, &pos, 0);
  g3d_put_i32(g3d_pass, &pos, 0); g3d_put_i32(g3d_pass, &pos, 0);
  g3d_put_i32(g3d_pass, &pos, 0); g3d_put_i32(g3d_pass, &pos, 0); g3d_put_i32(g3d_pass, &pos, 0);

  // Under 128 MiB default: all 4 pre-checks reject > 128 MiB single target.
  assert(ivr_shader_run(1, 701, 710, 6016, 3384, NULL, 0, NULL, 0, IV_SHADER_FLAG_FLOAT16) == 0);
  assert(ivr_layer_render(1, 711, 6016, 6016, 1.0, rect, 1) == 0);
  assert(ivr_mesh_draw_batch(1, 712, 6016, 6016, 1, mverts, 3, midx, 3, mcmd, 1) == 0);
  assert(ivr_gpu3d_pass_run(1, 713, 6016, 3384, MB_GPU3D_TARGET_FLOAT16, g3d_pass, (int)pos) == 0);
  ivr_detach(1);

  // 3) Re-configure with 256 MiB: takes new value; invalid re-configure preserves 256 MiB.
  ep += 1;
  iv_remote_sink cfg256 = {sizeof(cfg256), IV_WIRE_V2, NULL, notify, receive_packet, NULL,
                           all_caps, g3d_caps, 256ULL * 1024 * 1024};
  assert(iv_remote_configure(&cfg256, ep) == IV_OK);
  assert(sink_live_bytes == 256ULL * 1024 * 1024);
  iv_remote_sink bad_re = cfg256;
  bad_re.live_bytes = 256ULL;
  assert(iv_remote_configure(&bad_re, ep + 1) == IV_INVALID);
  assert(sink_live_bytes == 256ULL * 1024 * 1024);

  assert(ivr_attach((__bridge void *)parent, 0, 0) == 1);
  assert(iv_remote_resize(1, 100, 100, 1) == IV_OK);
  assert(iv_remote_tick(ivr_now()) == IV_OK);
  iv_remote_retire(&last[1], IV_RELEASED);
  assert(ivr_shader_create(1, 701, "void main(){}", 13) == 1);
  assert(ivr_gpu3d_buffer_create(1, 701, 0, src_b, 16) == 1);
  assert(ivr_gpu3d_pipeline_create(1, 701, dummy_p, sizeof(dummy_p)) == 1);

  // Under 256 MiB: all 4 pre-checks accept > 128 MiB targets and reject > 256 MiB targets.
  assert(ivr_shader_run(1, 701, 710, 6016, 3384, NULL, 0, NULL, 0, IV_SHADER_FLAG_FLOAT16) == 1);
  assert(ivr_shader_run(1, 701, 710, 8193, 4096, NULL, 0, NULL, 0, IV_SHADER_FLAG_FLOAT16) == 0);
  assert(ivr_layer_render(1, 711, 6016, 6016, 1.0, rect, 1) == 1);
  assert(ivr_layer_render(1, 711, 8193, 8192, 1.0, rect, 1) == 0);
  assert(ivr_mesh_draw_batch(1, 712, 6016, 6016, 1, mverts, 3, midx, 3, mcmd, 1) == 1);
  assert(ivr_mesh_draw_batch(1, 712, 8193, 8192, 1, mverts, 3, midx, 3, mcmd, 1) == 0);
  assert(ivr_gpu3d_pass_run(1, 713, 6016, 3384, MB_GPU3D_TARGET_FLOAT16, g3d_pass, (int)pos) == 1);
  assert(ivr_gpu3d_pass_run(1, 713, 8193, 4096, MB_GPU3D_TARGET_FLOAT16, g3d_pass, (int)pos) == 0);

  // 4) Guest > device mismatch (256 MiB guest, 128 MiB device rejects 155 MiB op with IV_OP_FAIL_LAYER_BUDGET):
  //    guest blocks that layer via the existing persistent-failure path; dropping another layer (711)
  //    clears the persistent block early (on a true single-op mismatch, re-issuing the oversized op
  //    would fail and re-block again with 2s->64s cooldown backoff).
  iv_remote_set_layer_cooldown_for_test(500.0, 2000.0, 50000.0);
  uint32_t seq_710 = (uint32_t)next_op_seq;
  assert(ivr_shader_run(1, 701, 710, 6016, 3384, NULL, 0, NULL, 0, IV_SHADER_FLAG_FLOAT16) == 1);
  seq_710 = (uint32_t)next_op_seq;
  uint32_t fr[1] = {IV_OP_FAIL_LAYER_BUDGET}, fs[1] = {seq_710}, fl[1] = {710};
  feed_report(ep, 20, next_op_seq, 0, 1, fr, fs, fl);
  assert(is_layer_blocked(710));
  assert(ivr_shader_run(1, 701, 710, 6016, 3384, NULL, 0, NULL, 0, IV_SHADER_FLAG_FLOAT16) == 0);  // blocked!
  // Dropping another layer (711) unblocks persistent BUDGET failure on 710 early.
  layer_test_now_ms = 50050.0;
  ivr_layer_destroy(1, 711);
  feed_report(ep, 20, next_op_seq, 0, 0, NULL, NULL, NULL);
  assert(!is_layer_blocked(710));
  iv_remote_set_layer_cooldown_for_test(2000.0, 64000.0, 0.0);

  // 5) iv_remote_restart preserves sink_live_bytes (256 MiB).
  ep += 1;
  assert(iv_remote_restart(ep) == IV_OK);
  assert(sink_live_bytes == 256ULL * 1024 * 1024);
  assert(iv_remote_tick(ivr_now()) == IV_OK);
  iv_remote_retire(&last[1], IV_RELEASED);
  assert(ivr_layer_render(1, 711, 6016, 6016, 1.0, rect, 1) == 1);
  ivr_detach(1);

  // 6) Re-configure with live_bytes == 0 reverts to IV_GPU_LIVE_BYTES (128 MiB).
  ep += 1;
  iv_remote_sink cfg0 = cfg256;
  cfg0.live_bytes = 0;
  assert(iv_remote_configure(&cfg0, ep) == IV_OK);
  assert(sink_live_bytes == (uint64_t)IV_GPU_LIVE_BYTES);
}

static void layer_import_guest_tests(NSView *parent) {
  uint64_t ep = 300;
  // 1) Capability gating & full capability chain: IV_CAP_SHADER | IV_CAP_IMPORT ONLY
  iv_remote_sink no_imp = {sizeof(no_imp), IV_WIRE_V2, NULL, notify, receive_packet, NULL, IV_CAP_SHADER};
  assert(iv_remote_configure(&no_imp, ep) == IV_OK);
  assert(import_sync_val == 0 && ivr_import_supported() == 0);
  assert(ivr_layer_import(1, 1, 801, 16, 16, 0) == 0);

  // Invalid grant: IV_CAP_IMPORT without IV_CAP_SHADER must be rejected
  iv_remote_sink bad_imp = {sizeof(bad_imp), IV_WIRE_V2, NULL, notify, receive_packet, NULL, IV_CAP_IMPORT};
  assert(iv_remote_configure(&bad_imp, ep + 1) == IV_UNSUPPORTED);

  ep += 2;
  iv_remote_sink cfg = {sizeof(cfg), IV_WIRE_V2, NULL, notify, receive_packet, NULL, IV_CAP_SHADER | IV_CAP_IMPORT};
  assert(iv_remote_configure(&cfg, ep) == IV_OK);
  test_fail_total = 0;
  assert(import_sync_val == 1 && ivr_import_supported() == 1);
  assert(ivr_attach((__bridge void *)parent, 0, 0) == 1);
  assert(iv_remote_resize(1, 100, 100, 1) == IV_OK);
  assert(iv_remote_tick(ivr_now()) == IV_OK);
  // Full capability chain: emitted packet must carry IV_CAP_SHADER | IV_CAP_IMPORT
  assert((received[1].capabilities & (IV_CAP_SHADER | IV_CAP_IMPORT)) == (IV_CAP_SHADER | IV_CAP_IMPORT));
  iv_remote_retire(&last[1], IV_RELEASED);

  // 2) Admission rejections
  assert(ivr_layer_import(1, 0, 801, 16, 16, 0) == 0);                     // frame <= 0
  assert(ivr_layer_import(1, 1, 0, 16, 16, 0) == 0);                       // layer <= 0
  assert(ivr_layer_import(1, 1, 801, 0, 16, 0) == 0);                      // w <= 0
  assert(ivr_layer_import(1, 1, 801, 16, 0, 0) == 0);                      // h <= 0
  assert(ivr_layer_import(1, 1, 801, IV_MAX_SIDE + 1, 16, 0) == 0);        // w > IV_MAX_SIDE
  assert(ivr_layer_import(1, 1, 801, 16, 16, 2) == 0);                     // unknown flag
  assert(ivr_layer_import(1, 1, 801, 8192, 8192, 0) == 0);                 // 256 MiB > 128 MiB budget

  // 3D special target rejected
  ivo_u32_set_add(&g3d_layer_special_target, 802);
  assert(ivr_layer_import(1, 1, 802, 16, 16, 0) == 0);
  ivo_u32_set_remove(&g3d_layer_special_target, 802);

  // 3) Enqueue -> packet contains op & iv_wire_import_frames finds it; ack -> (28, req, 1)
  outside_log_count = 0;
  int req1 = ivr_layer_import(1, 42, 801, 32, 24, IV_IMPORT_FLAG_MIPMAPS);
  assert(req1 > 0);
  // Duplicate in-flight on same layer rejected
  assert(ivr_layer_import(1, 43, 801, 32, 24, 0) == 0);
  assert(iv_remote_tick(ivr_now()) == IV_OK);
  uint32_t frames_out[8] = {0};
  size_t nf = iv_wire_import_frames(last_raw_pkt[1].bytes, last_raw_pkt[1].length, frames_out, 8);
  assert(nf == 1 && frames_out[0] == 42);
  iv_remote_retire(&last[1], IV_RELEASED);

  // Claim branch (first report before any device instance is claimed, ops_applied == 0):
  // must NOT emit event 28; import stays in flight.
  feed_report_ex(ep, 49, 0, 0, 0, test_fail_total, 0, NULL, NULL, NULL, NULL);
  assert(outside_log_count == 0 && imports_pending.count == 1);
  // Second half of claim branch (instance changes while acked_op_seq == 0):
  // still claims the new instance without emitting event 28; import stays in flight.
  feed_report_ex(ep, 50, 0, 0, 0, test_fail_total, 0, NULL, NULL, NULL, NULL);
  assert(outside_log_count == 0 && imports_pending.count == 1);

  // Ack req1 cleanly -> exactly one (28, req1, 1)
  feed_report(ep, 50, next_op_seq, 0, 0, NULL, NULL, NULL);
  assert(outside_log_count == 1);
  assert(outside_log[0].kind == 28 && outside_log[0].b == req1 && outside_log[0].c == 1);
  assert(imports_pending.count == 0);

  // 4) Soft fail (IV_OP_FAIL_LAYER_IMPORT) -> (28, req, 0), NO block, NO reset
  outside_log_count = 0;
  int r_before = outside_resets;
  int req_soft = ivr_layer_import(1, 44, 801, 16, 16, 0);
  assert(req_soft > req1);
  uint64_t seq_soft = next_op_seq;
  uint32_t sfr[1] = {IV_OP_FAIL_LAYER_IMPORT}, sfs[1] = {(uint32_t)seq_soft}, sfl[1] = {801};
  feed_report(ep, 50, seq_soft, 0, 1, sfr, sfs, sfl);
  assert(outside_log_count == 1 && outside_log[0].kind == 28 && outside_log[0].b == req_soft && outside_log[0].c == 0);
  assert(!is_layer_blocked(801) && outside_resets == r_before);

  // 5) Hard fail (IV_OP_FAIL_LAYER_BUDGET) -> (28, req, 0) + layer blocked + outside_layer_lost
  iv_remote_set_layer_cooldown_for_test(250.0, 2000.0, 20000.0);
  outside_log_count = 0;
  layer_lost_count = 0;
  int req_hard = ivr_layer_import(1, 45, 803, 16, 16, 0);
  assert(req_hard > req_soft);
  uint64_t seq_hard = next_op_seq;
  uint32_t hfr[1] = {IV_OP_FAIL_LAYER_BUDGET}, hfs[1] = {(uint32_t)seq_hard}, hfl[1] = {803};
  feed_report(ep, 50, seq_hard, 0, 1, hfr, hfs, hfl);
  assert(is_layer_blocked(803));
  assert(ivr_layer_import(1, 46, 803, 16, 16, 0) == 0);  // blocked layer rejected
  // Event 27 (803, 0) emitted BEFORE event 28 (req_hard, 0)
  int idx28 = -1, idx27 = -1;
  for (int i = 0; i < outside_log_count; ++i) {
    if (outside_log[i].kind == 28 && outside_log[i].b == req_hard && outside_log[i].c == 0) idx28 = i;
    if (outside_log[i].kind == 27 && outside_log[i].b == 803) idx27 = i;
  }
  assert(idx27 >= 0 && idx28 > idx27);

  // 6) Overflow report -> (28, req, 0)
  outside_log_count = 0;
  int req_ovf = ivr_layer_import(1, 47, 804, 16, 16, 0);
  assert(req_ovf > req_hard);
  layer_test_now_ms = 20010.0;
  feed_report_ex(ep, 50, next_op_seq, dev_content_lost, IV_REPORT_FLAG_OVERFLOW, test_fail_total, 0, NULL, NULL, NULL, NULL);
  int saw_ovf_0 = 0, saw_ovf_rst = 0;
  for (int i = 0; i < outside_log_count; ++i) {
    if (outside_log[i].kind == 28 && outside_log[i].b == req_ovf && outside_log[i].c == 0) saw_ovf_0++;
    if (outside_log[i].kind == 22) saw_ovf_rst++;
  }
  assert(saw_ovf_0 == 1 && (saw_ovf_rst >= 1 || reset_pending_tail));

  // 7) Earlier hard fail A + in-flight import B on same layer (2 reports), B soft-fails -> A's layer_lost still fires!
  iv_remote_set_layer_cooldown_for_test(250.0, 2000.0, 22000.0);
  assert(ivr_shader_create(1, 801, "void main(){}", 13) == 1);
  feed_report(ep, 50, next_op_seq, 0, 0, NULL, NULL, NULL);
  assert(ivr_shader_run(1, 801, 805, 16, 16, NULL, 0, NULL, 0, 0) == 1);
  uint64_t seqA = next_op_seq;
  int reqB = ivr_layer_import(1, 48, 805, 16, 16, 0);
  assert(reqB > req_ovf);
  uint64_t seqB = next_op_seq;
  outside_log_count = 0;
  layer_lost_count = 0;
  // Report 1: A hard-fails while B is still in flight -> B must NOT cover A (by_inflight_write excludes IMPORT)
  uint32_t ar[1] = {IV_OP_FAIL_LAYER_BUDGET}, as[1] = {(uint32_t)seqA}, al[1] = {805};
  feed_report(ep, 50, seqA, 0, 1, ar, as, al);
  assert(is_layer_blocked(805));
  assert(layer_lost_count == 1 && layer_lost_ids[0] == 805);
  // Report 2: B soft-fails -> (28, reqB, 0)
  outside_log_count = 0;
  uint32_t br[1] = {IV_OP_FAIL_LAYER_IMPORT}, bs[1] = {(uint32_t)seqB}, bl[1] = {805};
  feed_report(ep, 50, seqB, 0, 1, br, bs, bl);
  assert(outside_log_count == 1 && outside_log[0].kind == 28 && outside_log[0].b == reqB && outside_log[0].c == 0);

  // 8) Entry tail reset + same report acks import -> result is still 1; enqueue does NOT clear owed reset
  iv_remote_set_layer_cooldown_for_test(250.0, 2000.0, 25000.0);
  assert(ivr_shader_run(1, 801, 806, 16, 16, NULL, 0, NULL, 0, 0) == 1);
  uint64_t s806 = next_op_seq;
  uint32_t r806[1] = {IV_OP_FAIL_LAYER_BUDGET}, sq806[1] = {(uint32_t)s806}, l806[1] = {806};
  feed_report(ep, 50, s806, 0, 1, r806, sq806, l806);
  assert(is_layer_blocked(806) && ivo_blocked_find(&blocked_layers, 806)->owed_reset);
  // Arm a global tail reset
  layer_test_now_ms = 25010.0;
  feed_report_ex(ep, 50, next_op_seq, dev_content_lost, IV_REPORT_FLAG_OVERFLOW, test_fail_total, 0, NULL, NULL, NULL, NULL);
  layer_test_now_ms = 25015.0;
  feed_report_ex(ep, 50, next_op_seq, dev_content_lost, IV_REPORT_FLAG_OVERFLOW, test_fail_total, 0, NULL, NULL, NULL, NULL);
  assert(reset_pending_tail);
  // Enqueue import on 806 itself after its cooldown expires (until_ms < now < settle_at_ms):
  // layer_refuses_write(806) now allows writes, but importing into 806 must NOT clear its owed_reset.
  layer_test_now_ms = ivo_blocked_find(&blocked_layers, 806)->until_ms + 1.0;
  assert(layer_test_now_ms < ivo_blocked_find(&blocked_layers, 806)->settle_at_ms);
  int req_owed_806 = ivr_layer_import(1, 56, 806, 16, 16, 0);
  assert(req_owed_806 > reqB && ivo_blocked_find(&blocked_layers, 806)->owed_reset);
  int req_tail = ivr_layer_import(1, 49, 807, 16, 16, 0);
  assert(req_tail > req_owed_806 && ivo_blocked_find(&blocked_layers, 806)->owed_reset);
  // Advance past tail deadline: same report flushes entry tail reset (22) AND acks req_tail -> (28, req_tail, 1)
  outside_log_count = 0;
  layer_test_now_ms = 25400.0;
  feed_report(ep, 50, next_op_seq, 0, 0, NULL, NULL, NULL);
  int idx_reset = -1, idx_imp_ok = -1, saw_reset = 0, saw_imp_ok = 0;
  for (int i = 0; i < outside_log_count; ++i) {
    if (outside_log[i].kind == 22) { if (idx_reset < 0) idx_reset = i; saw_reset++; }
    if (outside_log[i].kind == 28 && outside_log[i].b == req_tail && outside_log[i].c == 1) {
      if (idx_imp_ok < 0) idx_imp_ok = i;
      saw_imp_ok++;
    }
  }
  assert(saw_reset == 1 && saw_imp_ok == 1 && idx_reset >= 0 && idx_imp_ok > idx_reset);

  // 9) LAYER_DROP after IMPORT must NOT be swallowed by an earlier LAYER_DROP for the same layer
  ivr_layer_destroy(1, 807);
  uint64_t s_drop1 = next_op_seq;
  int req_mid = ivr_layer_import(1, 50, 807, 16, 16, 0);
  assert(req_mid > req_tail);
  ivr_layer_destroy(1, 807);
  uint64_t s_drop2 = next_op_seq;
  assert(s_drop2 > s_drop1 + 1);  // second DROP was queued after IMPORT, not deduped against first DROP
  // Verify the second DROP is actually in unacked_ops after the IMPORT
  int found_drop2 = 0;
  for (size_t qi = 0; qi < unacked_ops.count; ++qi) {
    const ivo_queued_op *q = ivo_op_at(qi);
    if (q->seq == s_drop2 && q->op.kind == IV_OP_LAYER_DROP && q->op.u.layer_drop.layer == 807) found_drop2 = 1;
  }
  assert(found_drop2 == 1);
  // Ack all three: req_mid was muted by destroy -> NO event 28
  outside_log_count = 0;
  feed_report(ep, 50, next_op_seq, 0, 0, NULL, NULL, NULL);
  assert(outside_log_count == 0 && imports_pending.count == 0);

  // 10) Destroy while in flight -> no event, AND 9th import still rejected until ack
  int reqs8[8] = {0};
  for (int i = 0; i < 8; ++i) {
    reqs8[i] = ivr_layer_import(1, 60 + i, 810 + i, 16, 16, 0);
    assert(reqs8[i] > 0);
  }
  assert(ivr_layer_import(1, 68, 820, 16, 16, 0) == 0);  // 9th rejected (max 8)
  outside_log_count = 0;
  ivr_layer_destroy(1, 810);  // mute slot 0
  assert(outside_log_count == 0);
  assert(ivr_layer_import(1, 68, 820, 16, 16, 0) == 0);  // STILL rejected until ack!
  feed_report(ep, 50, next_op_seq, 0, 0, NULL, NULL, NULL);
  // Slot 0 muted -> 7 events (reqs8[1..7] with state 1), none for reqs8[0]
  assert(outside_log_count == 7);
  for (int i = 0; i < 7; ++i) {
    assert(outside_log[i].kind == 28 && outside_log[i].b == reqs8[i + 1] && outside_log[i].c == 1);
  }
  // Now 9th slot is free again
  int req_after8 = ivr_layer_import(1, 68, 820, 16, 16, 0);
  assert(req_after8 > reqs8[7]);
  feed_report(ep, 50, next_op_seq, 0, 0, NULL, NULL, NULL);

  // 11) iv_remote_restart -> (22, 0, 0) BEFORE (28, req, 0); re-entrant import in callback stays in flight
  outside_log_count = 0;
  int req_rst = ivr_layer_import(1, 70, 821, 16, 16, 0);
  assert(req_rst > req_after8);
  import_reenter_on_fail_req = req_rst;
  import_reenter_frame = 71;
  import_reenter_layer = 822;
  import_reenter_new_req = 0;
  ep += 1;
  assert(iv_remote_restart(ep) == IV_OK);
  test_fail_total = 0;
  assert(import_reenter_new_req > req_rst);
  assert(imports_pending.count == 1 && ivo_import_pending_at(0)->request == import_reenter_new_req);
  int idx_imp0 = -1, idx_rst22 = -1;
  for (int i = 0; i < outside_log_count; ++i) {
    if (outside_log[i].kind == 28 && outside_log[i].b == req_rst && outside_log[i].c == 0) idx_imp0 = i;
    if (outside_log[i].kind == 22) idx_rst22 = i;
  }
  assert(idx_rst22 >= 0 && idx_imp0 > idx_rst22);
  // Ack the re-entrant import on the new epoch -> settles to 1
  outside_log_count = 0;
  feed_report(ep, 51, next_op_seq, 0, 0, NULL, NULL, NULL);
  assert(outside_log_count == 1 && outside_log[0].kind == 28 &&
         outside_log[0].b == import_reenter_new_req && outside_log[0].c == 1);

  // 12) Instance change in report -> (22, 0, 0) BEFORE (28, req, 0); re-entrant import stays in flight
  outside_log_count = 0;
  int req_inst = ivr_layer_import(1, 72, 823, 16, 16, 0);
  assert(req_inst > import_reenter_new_req);
  import_reenter_on_fail_req = req_inst;
  import_reenter_frame = 73;
  import_reenter_layer = 824;
  import_reenter_new_req = 0;
  feed_report(ep, 52, 0, 0, 0, NULL, NULL, NULL);  // instance_id 51 -> 52 triggers handle_device_restart
  assert(import_reenter_new_req > req_inst);
  assert(imports_pending.count == 1 && ivo_import_pending_at(0)->request == import_reenter_new_req);
  idx_imp0 = -1;
  idx_rst22 = -1;
  for (int i = 0; i < outside_log_count; ++i) {
    if (outside_log[i].kind == 28 && outside_log[i].b == req_inst && outside_log[i].c == 0) idx_imp0 = i;
    if (outside_log[i].kind == 22) idx_rst22 = i;
  }
  assert(idx_rst22 >= 0 && idx_imp0 > idx_rst22);
  ivr_detach(1);

  // 13) First report (before any device instance is claimed) with content_lost == 1 -> (28, req, 0);
  // subsequent import when content_lost stays steady at 1 -> (28, req, 1).
  ep += 1;
  assert(iv_remote_configure(&cfg, ep) == IV_OK);
  test_fail_total = 0;
  assert(ivr_attach((__bridge void *)parent, 0, 0) == 1);
  assert(iv_remote_resize(1, 100, 100, 1) == IV_OK);
  outside_log_count = 0;
  int req_cl = ivr_layer_import(1, 74, 825, 16, 16, 0);
  assert(req_cl > import_reenter_new_req);  // monotonic even across iv_remote_configure!
  feed_report_ex(ep, 60, next_op_seq, 1, 0, test_fail_total, 0, NULL, NULL, NULL, NULL);
  int saw_cl_0 = 0;
  for (int i = 0; i < outside_log_count; ++i) {
    if (outside_log[i].kind == 28 && outside_log[i].b == req_cl && outside_log[i].c == 0) saw_cl_0++;
  }
  assert(saw_cl_0 == 1);
  // Now dev_content_lost == 1; a later import acknowledged with steady rep_lost == 1 must succeed.
  outside_log_count = 0;
  int req_cl_steady = ivr_layer_import(1, 740, 825, 16, 16, 0);
  assert(req_cl_steady > req_cl);
  feed_report_ex(ep, 60, next_op_seq, 1, 0, test_fail_total, 0, NULL, NULL, NULL, NULL);
  int saw_cl_1 = 0;
  for (int i = 0; i < outside_log_count; ++i) {
    if (outside_log[i].kind == 28 && outside_log[i].b == req_cl_steady && outside_log[i].c == 1) saw_cl_1++;
  }
  assert(saw_cl_1 == 1);
  ivr_detach(1);

  // 14) Reconfigure while one import is active and one is muted:
  // active emits (28, req, 0) once after sync; muted emits nothing; re-entrant import obeys new caps and survives.
  ep += 1;
  assert(iv_remote_configure(&cfg, ep) == IV_OK);
  test_fail_total = 0;
  assert(ivr_attach((__bridge void *)parent, 0, 0) == 1);
  assert(iv_remote_resize(1, 100, 100, 1) == IV_OK);
  int req_cfg_active = ivr_layer_import(1, 75, 826, 16, 16, 0);
  int req_cfg_muted = ivr_layer_import(1, 76, 827, 16, 16, 0);
  assert(req_cfg_active > req_cl && req_cfg_muted > req_cfg_active);
  ivr_layer_destroy(1, 827);
  ivr_detach(1);
  // Failed configure (stale epoch) must leave imports_pending untouched and emit nothing.
  outside_log_count = 0;
  assert(iv_remote_configure(&cfg, ep - 1) == IV_STALE);
  assert(outside_log_count == 0 && imports_pending.count == 2);
  outside_log_count = 0;
  import_reenter_on_fail_req = req_cfg_active;
  import_reenter_frame = 77;
  import_reenter_layer = 828;
  import_reenter_new_req = 0;
  ep += 1;
  assert(iv_remote_configure(&cfg, ep) == IV_OK);
  test_fail_total = 0;
  int saw_cfg_active = 0, saw_cfg_muted = 0;
  for (int i = 0; i < outside_log_count; ++i) {
    if (outside_log[i].kind == 28 && outside_log[i].b == req_cfg_active && outside_log[i].c == 0) saw_cfg_active++;
    if (outside_log[i].kind == 28 && outside_log[i].b == req_cfg_muted) saw_cfg_muted++;
  }
  assert(saw_cfg_active == 1 && saw_cfg_muted == 0);
  assert(import_reenter_new_req > req_cfg_muted);
  assert(imports_pending.count == 1 && ivo_import_pending_at(0)->request == import_reenter_new_req);

  // Reconfigure again WITHOUT IV_CAP_IMPORT: previous re-entrant request settles with 0, and a re-entrant
  // import inside that callback is rejected under the new capabilities.
  int req_cfg_prev = import_reenter_new_req;
  outside_log_count = 0;
  import_reenter_on_fail_req = req_cfg_prev;
  import_reenter_frame = 78;
  import_reenter_layer = 829;
  import_reenter_new_req = -1;
  iv_remote_sink cfg_no_import = cfg;
  cfg_no_import.capabilities = IV_CAP_SHADER;
  ep += 1;
  assert(iv_remote_configure(&cfg_no_import, ep) == IV_OK);
  test_fail_total = 0;
  int saw_cfg_prev = 0;
  for (int i = 0; i < outside_log_count; ++i) {
    if (outside_log[i].kind == 28 && outside_log[i].b == req_cfg_prev && outside_log[i].c == 0) saw_cfg_prev++;
  }
  assert(saw_cfg_prev == 1);
  assert(import_reenter_new_req == 0);
  assert(imports_pending.count == 0);

  // 15) Re-entrant restart & reconfigure inside settlement callback of batch [A, B]
  //     (also carrying a hard failure on another layer 839):
  //     exact order is (27, 839, 0), (28, A, 1), (22, 0, 0), (28, B, 0) for restart.
  ep += 1;
  assert(iv_remote_configure(&cfg, ep) == IV_OK);
  test_fail_total = 0;
  assert(ivr_attach((__bridge void *)parent, 0, 0) == 1);
  assert(iv_remote_resize(1, 100, 100, 1) == IV_OK);
  assert(ivr_shader_create(1, 801, "void main(){}", 13) == 1);
  feed_report(ep, 70, next_op_seq, 0, 0, NULL, NULL, NULL);
  int req_ra = ivr_layer_import(1, 80, 830, 16, 16, 0);
  int req_rb = ivr_layer_import(1, 81, 831, 16, 16, 0);
  assert(ivr_shader_run(1, 801, 839, 16, 16, NULL, 0, NULL, 0, 0) == 1);
  uint64_t seq_ra_fail = next_op_seq;
  assert(req_ra > 0 && req_rb > req_ra);
  outside_log_count = 0;
  import_reenter_restart_req = req_ra;
  import_reenter_restart_epoch = ep + 1;
  uint32_t rar[1] = {IV_OP_FAIL_LAYER_BUDGET}, ras[1] = {(uint32_t)seq_ra_fail}, ral[1] = {839};
  feed_report(ep, 70, next_op_seq, 0, 1, rar, ras, ral);
  ep += 1;
  test_fail_total = 0;
  assert(outside_log_count == 4);
  assert(outside_log[0].kind == 27 && outside_log[0].b == 839 && outside_log[0].c == 0);
  assert(outside_log[1].kind == 28 && outside_log[1].b == req_ra && outside_log[1].c == 1);
  assert(outside_log[2].kind == 22);
  assert(outside_log[3].kind == 28 && outside_log[3].b == req_rb && outside_log[3].c == 0);
  assert(imports_settling.count == 0 && imports_pending.count == 0);
  // Same with iv_remote_configure inside req_ca's callback (no surfaces attached):
  int req_ca = ivr_layer_import(1, 82, 832, 16, 16, 0);
  int req_cb = ivr_layer_import(1, 83, 833, 16, 16, 0);
  assert(req_ca > req_rb && req_cb > req_ca);
  ivr_detach(1);
  outside_log_count = 0;
  import_reenter_cfg_req = req_ca;
  import_reenter_cfg_sink = &cfg;
  import_reenter_cfg_epoch = ep + 1;
  feed_report(ep, 71, next_op_seq, 0, 0, NULL, NULL, NULL);
  ep += 1;
  test_fail_total = 0;
  assert(outside_log_count == 2);
  assert(outside_log[0].kind == 28 && outside_log[0].b == req_ca && outside_log[0].c == 1);
  assert(outside_log[1].kind == 28 && outside_log[1].b == req_cb && outside_log[1].c == 0);
  assert(imports_settling.count == 0 && imports_pending.count == 0);

  // 16) Same-epoch reconfigure with IV_CAP_SHADER:
  // allowed before any op is sent; rejected with IV_STALE once an op was sent in that epoch (with or without
  // IV_CAP_IMPORT); ep + 1 succeeds; without IV_CAP_SHADER same-epoch reconfigure still succeeds while keeping
  // epoch_ops_sent set for any subsequent IV_CAP_SHADER reconfigure in the same epoch.
  assert(iv_remote_configure(&cfg, ep) == IV_OK);  // no op sent in ep yet -> OK
  assert(ivr_attach((__bridge void *)parent, 0, 0) == 1);
  assert(iv_remote_resize(1, 100, 100, 1) == IV_OK);
  int req_ep = ivr_layer_import(1, 84, 834, 16, 16, 0);
  assert(req_ep > req_cb);
  assert(iv_remote_tick(ivr_now()) == IV_OK);
  assert(sent_op_seq > 0);
  iv_remote_retire(&last[1], IV_RELEASED);
  ivr_detach(1);
  outside_log_count = 0;
  assert(iv_remote_configure(&cfg, ep) == IV_STALE);  // op was sent in ep -> IV_STALE, untouched
  assert(iv_remote_configure(&cfg_no_import, ep) == IV_STALE);  // IV_CAP_SHADER alone -> IV_STALE, untouched
  assert(outside_log_count == 0 && imports_pending.count == 1);
  // Same-epoch reconfigure WITHOUT IV_CAP_SHADER is still allowed and settles the pending import with 0,
  // while keeping epoch_ops_sent set so IV_CAP_SHADER / IV_CAP_IMPORT remain IV_STALE in this epoch:
  iv_remote_sink cfg_no_shader = cfg;
  cfg_no_shader.capabilities = 0;
  cfg_no_shader.gpu3d_caps = 0;
  assert(iv_remote_configure(&cfg_no_shader, ep) == IV_OK);
  assert(outside_log_count == 1 && outside_log[0].kind == 28 && outside_log[0].b == req_ep && outside_log[0].c == 0);
  assert(imports_pending.count == 0 && imports_settling.count == 0);
  assert(iv_remote_configure(&cfg_no_import, ep) == IV_STALE);
  assert(iv_remote_configure(&cfg, ep) == IV_STALE);
  ep += 1;
  assert(iv_remote_configure(&cfg, ep) == IV_OK);
  test_fail_total = 0;
  // Also test starting with IV_CAP_SHADER only: send an op -> same epoch with SHADER or IMPORT returns IV_STALE;
  // V2 without SHADER succeeds at the same epoch, and chaining back to SHADER / IMPORT at that epoch still returns
  // IV_STALE until ep + 1.
  ep += 1;
  assert(iv_remote_configure(&cfg_no_import, ep) == IV_OK);  // no op sent in ep yet -> OK
  assert(ivr_attach((__bridge void *)parent, 0, 0) == 1);
  assert(iv_remote_resize(1, 100, 100, 1) == IV_OK);
  assert(ivr_shader_create(1, 801, "void main(){}", 13) == 1);
  assert(iv_remote_tick(ivr_now()) == IV_OK);
  assert(sent_op_seq > 0);
  iv_remote_retire(&last[1], IV_RELEASED);
  ivr_detach(1);
  assert(iv_remote_configure(&cfg_no_import, ep) == IV_STALE);
  assert(iv_remote_configure(&cfg, ep) == IV_STALE);
  assert(iv_remote_configure(&cfg_no_shader, ep) == IV_OK);
  assert(iv_remote_configure(&cfg_no_import, ep) == IV_STALE);
  assert(iv_remote_configure(&cfg, ep) == IV_STALE);
  ep += 1;
  assert(iv_remote_configure(&cfg, ep) == IV_OK);
  test_fail_total = 0;

  // 17) Truncated report: SHADER_RUN A hard-fails + IMPORT B soft-fails (omitted by overflow) on same layer ->
  // B is NOT proven, so A is NOT covered (layer blocked + outside_layer_lost), and B settles 0.
  // Control (non-truncated, B succeeds): B covers A (layer not blocked, no outside_layer_lost, B settles 1).
  iv_remote_set_layer_cooldown_for_test(250.0, 2000.0, 30000.0);
  assert(ivr_attach((__bridge void *)parent, 0, 0) == 1);
  assert(iv_remote_resize(1, 100, 100, 1) == IV_OK);
  assert(ivr_shader_create(1, 801, "void main(){}", 13) == 1);
  feed_report(ep, 80, next_op_seq, 0, 0, NULL, NULL, NULL);
  assert(ivr_shader_run(1, 801, 835, 16, 16, NULL, 0, NULL, 0, 0) == 1);
  uint64_t seq_cA = next_op_seq;
  int req_cB = ivr_layer_import(1, 85, 835, 16, 16, 0);
  assert(req_cB > req_ep);
  outside_log_count = 0;
  layer_lost_count = 0;
  uint32_t cr[1] = {IV_OP_FAIL_LAYER_BUDGET}, cs[1] = {(uint32_t)seq_cA}, cl[1] = {835};
  test_fail_total += 2;  // 2 failures happened, only 1 record fits (overflow)
  feed_report_ex(ep, 80, next_op_seq, 0, IV_REPORT_FLAG_OVERFLOW, test_fail_total, 1, cr, cs, cl, NULL);
  assert(is_layer_blocked(835) && layer_lost_count == 1 && layer_lost_ids[0] == 835);
  int saw_cB_0 = 0;
  for (int i = 0; i < outside_log_count; ++i) {
    if (outside_log[i].kind == 28 && outside_log[i].b == req_cB && outside_log[i].c == 0) saw_cB_0++;
  }
  assert(saw_cB_0 == 1);
  // Control (non-truncated, B succeeds on layer 836): B covers A's BUDGET failure
  assert(ivr_shader_run(1, 801, 836, 16, 16, NULL, 0, NULL, 0, 0) == 1);
  uint64_t seq_dA = next_op_seq;
  int req_dB = ivr_layer_import(1, 86, 836, 16, 16, 0);
  assert(req_dB > req_cB);
  outside_log_count = 0;
  layer_lost_count = 0;
  uint32_t dr[1] = {IV_OP_FAIL_LAYER_BUDGET}, ds[1] = {(uint32_t)seq_dA}, dl[1] = {836};
  feed_report(ep, 80, next_op_seq, 0, 1, dr, ds, dl);
  assert(!is_layer_blocked(836) && layer_lost_count == 0);
  int saw_dB_1 = 0;
  for (int i = 0; i < outside_log_count; ++i) {
    if (outside_log[i].kind == 28 && outside_log[i].b == req_dB && outside_log[i].c == 1) saw_dB_1++;
  }
  assert(saw_dB_1 == 1);

  // 18) Request ID exhaustion (INT_MAX): one more accepted, next rejected (no wrap to 1)
  int saved_next_req = import_next_request;
  import_next_request = INT_MAX - 1;
  int req_max = ivr_layer_import(1, 87, 837, 16, 16, 0);
  assert(req_max == INT_MAX);
  assert(ivr_layer_import(1, 88, 838, 16, 16, 0) == 0);
  import_next_request = saved_next_req;
  feed_report(ep, 80, next_op_seq, 0, 0, NULL, NULL, NULL);

  // 19) Non-first-report content_lost increase -> (28, req, 0) AND reset requested/emitted;
  //     rep_ops > next_op_seq -> (22, 0, 0) before (28, req, 0).
  int req_loss = ivr_layer_import(1, 89, 839, 16, 16, 0);
  assert(req_loss > 0);
  outside_log_count = 0;
  layer_test_now_ms = 35000.0;
  feed_report(ep, 80, next_op_seq, 1, 0, NULL, NULL, NULL);
  int saw_loss_0 = 0, saw_loss_rst = 0;
  for (int i = 0; i < outside_log_count; ++i) {
    if (outside_log[i].kind == 28 && outside_log[i].b == req_loss && outside_log[i].c == 0) saw_loss_0++;
    if (outside_log[i].kind == 22) saw_loss_rst++;
  }
  assert(saw_loss_0 == 1 && (saw_loss_rst >= 1 || reset_pending_tail));
  int req_oob = ivr_layer_import(1, 90, 840, 16, 16, 0);
  assert(req_oob > req_loss);
  outside_log_count = 0;
  feed_report(ep, 80, next_op_seq + 10, 1, 0, NULL, NULL, NULL);
  int idx_oob0 = -1, idx_oob22 = -1;
  for (int i = 0; i < outside_log_count; ++i) {
    if (outside_log[i].kind == 28 && outside_log[i].b == req_oob && outside_log[i].c == 0) idx_oob0 = i;
    if (outside_log[i].kind == 22) idx_oob22 = i;
  }
  assert(idx_oob22 >= 0 && idx_oob0 > idx_oob22);

  // 20) Entry flush_reset_tail() callback restarts into ep+1 and enqueues new import B:
  //     old-epoch report must abort immediately after flush_reset_tail(); acked_op_seq == 0, dev_instance == 0,
  //     B stays pending with no event; new-epoch report then acknowledges B -> (28, B, 1).
  ep += 1;
  ivr_detach(1);
  assert(iv_remote_configure(&cfg, ep) == IV_OK);
  test_fail_total = 0;
  iv_remote_set_layer_cooldown_for_test(250.0, 2000.0, 40000.0);
  assert(ivr_attach((__bridge void *)parent, 0, 0) == 1);
  assert(iv_remote_resize(1, 100, 100, 1) == IV_OK);
  int req_gA = ivr_layer_import(1, 91, 841, 16, 16, 0);
  assert(req_gA > 0);
  // Arm a tail reset via two overflows
  layer_test_now_ms = 40010.0;
  feed_report_ex(ep, 90, 0, 0, IV_REPORT_FLAG_OVERFLOW, test_fail_total, 0, NULL, NULL, NULL, NULL);
  layer_test_now_ms = 40015.0;
  feed_report_ex(ep, 90, 0, 0, IV_REPORT_FLAG_OVERFLOW, test_fail_total, 0, NULL, NULL, NULL, NULL);
  assert(reset_pending_tail);
  // Advance past tail deadline; inside entry flush_reset_tail()'s (22) callback, restart to ep+1 and enqueue B
  outside_log_count = 0;
  import_entry_reset_restart = 1;
  import_entry_reset_epoch = ep + 1;
  import_entry_reset_new_req = 0;
  layer_test_now_ms = 40400.0;
  feed_report(ep, 90, 1, 0, 0, NULL, NULL, NULL);
  ep += 1;
  int req_gB = import_entry_reset_new_req;
  assert(req_gB > req_gA);
  assert(acked_op_seq == 0 && dev_instance == 0);
  assert(imports_pending.count == 1 && ivo_import_pending_at(0)->request == req_gB);
  for (int i = 0; i < outside_log_count; ++i) {
    assert(!(outside_log[i].kind == 28 && outside_log[i].b == req_gB));
  }
  // Now a report on the new epoch acknowledges B -> (28, req_gB, 1)
  outside_log_count = 0;
  feed_report(ep, 91, next_op_seq, 0, 0, NULL, NULL, NULL);
  assert(outside_log_count == 1 && outside_log[0].kind == 28 && outside_log[0].b == req_gB && outside_log[0].c == 1);

  // 21) Destroy sibling layer B inside A's settlement callback:
  //     B is already in imports_settling and must be muted so only (28, A, 1) is emitted.
  int req_ma = ivr_layer_import(1, 96, 846, 16, 16, 0);
  int req_mb = ivr_layer_import(1, 97, 847, 16, 16, 0);
  assert(req_ma > req_gB && req_mb > req_ma);
  outside_log_count = 0;
  import_reenter_destroy_req = req_ma;
  import_reenter_destroy_layer = 847;
  feed_report(ep, 91, next_op_seq, 0, 0, NULL, NULL, NULL);
  assert(outside_log_count == 1);
  assert(outside_log[0].kind == 28 && outside_log[0].b == req_ma && outside_log[0].c == 1);
  assert(imports_settling.count == 0 && imports_pending.count == 0);

  // 22) Nested restart inside a failure callback during restart:
  //     Enqueue A & B, restart(ep+1); inside (28, A, 0) enqueue C and restart(ep+2).
  //     Exact order must be (22), (28, A, 0), (22), (28, B, 0), (28, C, 0).
  int req_na = ivr_layer_import(1, 99, 849, 16, 16, 0);
  int req_nb = ivr_layer_import(1, 100, 850, 16, 16, 0);
  assert(req_na > req_mb && req_nb > req_na);
  outside_log_count = 0;
  import_nested_restart_req = req_na;
  import_nested_restart_epoch = ep + 2;
  import_nested_restart_new_req = 0;
  assert(iv_remote_restart(ep + 1) == IV_OK);
  ep += 2;
  int req_nc = import_nested_restart_new_req;
  assert(req_nc > req_nb);
  assert(outside_log_count == 5);
  assert(outside_log[0].kind == 22);
  assert(outside_log[1].kind == 28 && outside_log[1].b == req_na && outside_log[1].c == 0);
  assert(outside_log[2].kind == 22);
  assert(outside_log[3].kind == 28 && outside_log[3].b == req_nb && outside_log[3].c == 0);
  assert(outside_log[4].kind == 28 && outside_log[4].b == req_nc && outside_log[4].c == 0);
  assert(imports_settling.count == 0 && imports_pending.count == 0);

  // 24) Nested empty restart: live GPU state + A & B in flight; restart(ep+1); inside (28, A, 0)
  //     call restart(ep+2) without enqueuing anything. Must still emit exactly one (22) before (28, A, 0),
  //     and (28, B, 0) exactly once.
  int req_ea = ivr_layer_import(1, 101, 852, 16, 16, 0);
  int req_eb = ivr_layer_import(1, 102, 853, 16, 16, 0);
  assert(req_ea > req_nc && req_eb > req_ea);
  outside_log_count = 0;
  import_nested_empty_restart_req = req_ea;
  import_nested_empty_restart_epoch = ep + 2;
  assert(iv_remote_restart(ep + 1) == IV_OK);
  ep += 2;
  assert(outside_log_count == 3);
  assert(outside_log[0].kind == 22);
  assert(outside_log[1].kind == 28 && outside_log[1].b == req_ea && outside_log[1].c == 0);
  assert(outside_log[2].kind == 28 && outside_log[2].b == req_eb && outside_log[2].c == 0);
  assert(imports_settling.count == 0 && imports_pending.count == 0);

  // 23) Synchronous reset inside record loop's request_reset(b->settle_at_ms):
  //     With 0 cooldown/grace, request_reset fires (22) immediately; restarting inside that (22)
  //     callback must abort the old report (no stale (27) or settlement from the old report).
  ivr_detach(1);
  ep += 1;
  assert(iv_remote_configure(&cfg, ep) == IV_OK);
  test_fail_total = 0;
  iv_remote_set_layer_cooldown_for_test(0.0, 0.0, 50000.0);
  assert(ivr_attach((__bridge void *)parent, 0, 0) == 1);
  assert(iv_remote_resize(1, 100, 100, 1) == IV_OK);
  assert(ivr_shader_create(1, 801, "void main(){}", 13) == 1);
  feed_report(ep, 92, next_op_seq, 0, 0, NULL, NULL, NULL);
  assert(ivr_shader_run(1, 801, 851, 16, 16, NULL, 0, NULL, 0, 0) == 1);
  uint64_t seq_i_fail = next_op_seq;
  outside_log_count = 0;
  import_entry_reset_restart = 1;
  import_entry_reset_epoch = ep + 1;
  import_entry_reset_new_req = 0;
  uint32_t ir[1] = {IV_OP_FAIL_LAYER_BUDGET}, iseq[1] = {(uint32_t)seq_i_fail}, il[1] = {851};
  feed_report(ep, 92, next_op_seq, 0, 1, ir, iseq, il);
  ep += 1;
  test_fail_total = 0;
  int req_iB = import_entry_reset_new_req;
  assert(req_iB > req_nc);
  assert(acked_op_seq == 0 && dev_instance == 0);
  assert(imports_pending.count == 1 && ivo_import_pending_at(0)->request == req_iB);
  for (int i = 0; i < outside_log_count; ++i) {
    assert(outside_log[i].kind != 27);
    assert(!(outside_log[i].kind == 28 && outside_log[i].b == req_iB));
  }
  outside_log_count = 0;
  feed_report(ep, 93, next_op_seq, 0, 0, NULL, NULL, NULL);
  assert(outside_log_count == 1 && outside_log[0].kind == 28 && outside_log[0].b == req_iB && outside_log[0].c == 1);

  ivr_detach(1);
  iv_remote_set_layer_cooldown_for_test(2000.0, 64000.0, 0.0);
}

// Reports delivered from inside a listener callback are queued and read in order once the outer report is done.
static NSArray<NSData *> *reenter_feed;  // fed, in order, by the hook at its trigger
static int reenter_kind, reenter_b, reenter_c, reenter_fired;
static void reenter_once(int kind, int b, int c) {
  if (reenter_fired || kind != reenter_kind || (reenter_b && b != reenter_b) || (reenter_c >= 0 && c != reenter_c))
    return;
  reenter_fired = 1;
  for (NSData *r in reenter_feed) feed_data(r);
}
// Scenario 2: a feed per trigger.
static NSData *nest_on27, *nest_on28a, *nest_on28b;
static int nest_req_a, nest_req_b;
static uint64_t nest_seq_b;
static void nest_hook(int kind, int b, int c) {
  if (kind == 27 && nest_on27) {
    NSData *r = nest_on27;
    nest_on27 = nil;
    feed_data(r);
  } else if (kind == 28 && b == nest_req_a && nest_on28a) {
    NSData *r = nest_on28a;
    nest_on28a = nil;
    feed_data(r);
  } else if (kind == 28 && b == nest_req_b && nest_on28b) {
    NSData *r = nest_on28b;
    nest_on28b = nil;
    assert(acked_op_seq == nest_seq_b);  // rep2 is read before either rep3
    feed_data(r);
    assert(in_ops_report && queued_ops_reports.count == 2);  // behind the first rep3, drained after it
  }
}
// Scenario 3: restart or same-epoch reconfigure inside a settlement, after queuing a report of the old stream.
static int bound_req;
static NSData *bound_old;
static uint64_t bound_restart_epoch;
static const iv_remote_sink *bound_cfg;
static uint64_t bound_cfg_epoch;
static int bound_new_req;
static uint64_t bound_new_inst;
// bound_old and 64 copies more: the queue is full and has overflowed before the stream starts over.
static void bound_fill(void) {
  for (NSUInteger i = 0; i <= MaxQueuedOpsReports; ++i) feed_data(bound_old);
  assert(queued_ops_reports.count == MaxQueuedOpsReports && ops_report_overflow);
}
static void bound_hook(int kind, int b, int c) {
  if (kind != 28 || b != bound_req || c != 1) return;
  bound_req = 0;
  if (bound_restart_epoch) {
    bound_fill();
    assert(iv_remote_restart(bound_restart_epoch) == IV_OK);
    assert(queued_ops_reports.count == 0 && !ops_report_overflow);
    bound_new_req = ivr_layer_import(1, 141, 932, 16, 16, 0);
    assert(bound_new_req > 0);
    feed_data(make_report(bound_restart_epoch, bound_new_inst, next_op_seq, 0, 0, 0, 0, NULL, NULL, NULL, NULL));
    assert(queued_ops_reports.count == 1);
  } else {
    ivr_detach(1);
    bound_fill();
    assert(iv_remote_configure(bound_cfg, bound_cfg_epoch) == IV_OK);
    assert(queued_ops_reports.count == 0 && !ops_report_overflow);
  }
}

// Scenario 4c: the flood at (22), then a ninth frame tried inside the first failure told.
static int ninth_on_fail, ninth_req;
static void full_hook(int kind, int b, int c) {
  reenter_once(kind, b, c);
  if (kind == 28 && c == 0 && ninth_on_fail) {
    ninth_on_fail = 0;
    ninth_req = ivr_layer_import(1, 169, 969, 16, 16, 0);
  }
}

static int find_event(int kind, int b, int c) {
  for (int i = 0; i < outside_log_count; ++i) {
    if (outside_log[i].kind == kind && (!b || outside_log[i].b == b) && (c < 0 || outside_log[i].c == c)) return i;
  }
  return -1;
}
static int count_import_events(int req) {
  int k = 0;
  for (int i = 0; i < outside_log_count; ++i) {
    if (outside_log[i].kind == 28 && outside_log[i].b == req) ++k;
  }
  return k;
}

static void fresh_import_stream(NSView *parent, const iv_remote_sink *cfg, uint64_t ep) {
  ivr_detach(1);
  assert(iv_remote_configure(cfg, ep) == IV_OK);
  test_fail_total = 0;
  assert(ivr_attach((__bridge void *)parent, 0, 0) == 1);
  assert(iv_remote_resize(1, 100, 100, 1) == IV_OK);
}

static void ops_report_reentrancy_tests(NSView *parent) {
  uint64_t ep = 500;
  iv_remote_sink cfg = {sizeof(cfg), IV_WIRE_V2, NULL, notify, receive_packet, NULL, IV_CAP_SHADER | IV_CAP_IMPORT};

  // 1) The entry flush_reset_tail() (22) callback delivers rep2 while rep1 is unread. rep1 acknowledges A with
  //    one failure record, rep2 acknowledges B with one more. Read in order, neither looks like it dropped a
  //    record: A then B settle with 1, and the failure total is exact.
  fresh_import_stream(parent, &cfg, ep);
  iv_remote_set_layer_cooldown_for_test(250.0, 2000.0, 70000.0);
  int req_a = ivr_layer_import(1, 131, 901, 16, 16, 0);
  uint64_t seq_a = next_op_seq;
  int req_b = ivr_layer_import(1, 132, 902, 16, 16, 0);
  uint64_t seq_b = next_op_seq;
  assert(req_a > 0 && req_b > req_a && seq_b > seq_a);
  layer_test_now_ms = 70010.0;
  feed_report_ex(ep, 110, 0, 0, IV_REPORT_FLAG_OVERFLOW, 0, 0, NULL, NULL, NULL, NULL);
  layer_test_now_ms = 70015.0;
  feed_report_ex(ep, 110, 0, 0, IV_REPORT_FLAG_OVERFLOW, 0, 0, NULL, NULL, NULL, NULL);
  assert(reset_pending_tail && imports_pending.count == 2);
  uint32_t fr[1] = {IV_OP_FAIL_COMPILE}, fa1[1] = {999}, fa2[1] = {998};
  NSData *rep1 = make_report(ep, 110, seq_a, 0, 0, 1, 1, fr, NULL, NULL, fa1);
  NSData *rep2 = make_report(ep, 110, seq_b, 0, 0, 2, 1, fr, NULL, NULL, fa2);
  reenter_feed = @[ rep2 ];
  reenter_kind = 22, reenter_b = 0, reenter_c = -1, reenter_fired = 0;
  outside_hook = reenter_once;
  outside_log_count = 0;
  int resets_before = outside_resets;
  layer_test_now_ms = 70400.0;
  feed_data(rep1);
  outside_hook = NULL;
  assert(reenter_fired && outside_resets == resets_before + 1);
  int i22 = find_event(22, 0, -1), ia = find_event(28, req_a, 1), ib = find_event(28, req_b, 1);
  assert(i22 >= 0 && ia > i22 && ib > ia);
  assert(count_import_events(req_a) == 1 && count_import_events(req_b) == 1);
  assert(outside_log_count == 3 && !reset_pending_tail);
  assert(dev_fail_total == 2 && acked_op_seq == seq_b && dev_instance == 110);
  assert(imports_pending.count == 0 && imports_settling.count == 0);
  assert(!in_ops_report && queued_ops_reports.count == 0 && !ops_report_overflow);

  // 2) Nested deliveries from outside_layer_lost (27) and from the settlements (28): rep2 is fed in (27),
  //    rep3 in (28, A); while rep2 drains, (28, B) feeds rep3 again. Strict FIFO, each import told once.
  ep += 1;
  fresh_import_stream(parent, &cfg, ep);
  iv_remote_set_layer_cooldown_for_test(250.0, 2000.0, 80000.0);
  assert(ivr_shader_create(1, 911, "void main(){}", 13) == 1);
  feed_report(ep, 120, next_op_seq, 0, 0, NULL, NULL, NULL);
  int req_n1 = ivr_layer_import(1, 133, 912, 16, 16, 0);
  assert(ivr_shader_run(1, 911, 913, 16, 16, NULL, 0, NULL, 0, 0) == 1);
  uint64_t seq_fail = next_op_seq;
  int req_n2 = ivr_layer_import(1, 134, 914, 16, 16, 0);
  uint64_t seq_n2 = next_op_seq;
  nest_seq_b = seq_n2;
  int req_n3 = ivr_layer_import(1, 135, 915, 16, 16, 0);
  uint64_t seq_n3 = next_op_seq;
  assert(req_n1 > 0 && req_n2 > req_n1 && req_n3 > req_n2);
  uint32_t br[1] = {IV_OP_FAIL_LAYER_BUDGET}, bs[1] = {(uint32_t)seq_fail}, bl[1] = {913};
  test_fail_total += 1;
  NSData *n_rep1 = make_report(ep, 120, seq_fail, 0, 0, test_fail_total, 1, br, bs, bl, NULL);
  nest_on27 = make_report(ep, 120, seq_n2, 0, 0, test_fail_total, 0, NULL, NULL, NULL, NULL);
  NSData *n_rep3 = make_report(ep, 120, seq_n3, 0, 0, test_fail_total, 0, NULL, NULL, NULL, NULL);
  nest_on28a = n_rep3;
  nest_on28b = n_rep3;
  nest_req_a = req_n1, nest_req_b = req_n2;
  outside_hook = nest_hook;
  outside_log_count = 0;
  feed_data(n_rep1);
  outside_hook = NULL;
  assert(!nest_on27 && !nest_on28a && !nest_on28b);
  int i27 = find_event(27, 913, 0), in1 = find_event(28, req_n1, 1), in2 = find_event(28, req_n2, 1),
      in3 = find_event(28, req_n3, 1);
  assert(i27 >= 0 && in1 > i27 && in2 > in1 && in3 > in2);
  assert(count_import_events(req_n1) == 1 && count_import_events(req_n2) == 1 && count_import_events(req_n3) == 1);
  assert(acked_op_seq == seq_n3 && dev_fail_total == test_fail_total && is_layer_blocked(913));
  assert(!in_ops_report && queued_ops_reports.count == 0 && !ops_report_overflow);

  // 3a) Inside (28, A, 1): queue a report of the old epoch, restart into ep + 1, import N and queue its report.
  //     The old report is discarded; the new one drains on the new stream and settles N with 1.
  ep += 1;
  fresh_import_stream(parent, &cfg, ep);
  int req_r = ivr_layer_import(1, 136, 931, 16, 16, 0);
  assert(req_r > 0);
  bound_req = req_r;
  bound_old = make_report(ep, 130, next_op_seq, 0, 0, 0, 0, NULL, NULL, NULL, NULL);
  bound_restart_epoch = ep + 1;
  bound_new_inst = 131;
  bound_new_req = 0;
  outside_hook = bound_hook;
  outside_log_count = 0;
  feed_report(ep, 130, next_op_seq, 0, 0, NULL, NULL, NULL);
  outside_hook = NULL;
  ep += 1;
  assert(bound_req == 0 && bound_new_req > req_r);
  int ir = find_event(28, req_r, 1), ir22 = find_event(22, 0, -1), irn = find_event(28, bound_new_req, 1);
  assert(ir >= 0 && ir22 > ir && irn > ir22);
  assert(count_import_events(bound_new_req) == 1);
  assert(epoch == ep && dev_instance == 131 && acked_op_seq == 1 && imports_pending.count == 0);
  assert(!in_ops_report && queued_ops_reports.count == 0 && !ops_report_overflow);

  // 3b) Inside (28, A, 1): detach, queue a report of this epoch, reconfigure the same epoch (no op sent yet).
  //     The queued report would claim instance 140 for the new stream; it is discarded instead.
  ep += 1;
  fresh_import_stream(parent, &cfg, ep);
  int req_c = ivr_layer_import(1, 137, 933, 16, 16, 0);
  assert(req_c > 0 && !epoch_ops_sent);
  bound_req = req_c;
  bound_old = make_report(ep, 140, 0, 0, 0, 0, 0, NULL, NULL, NULL, NULL);
  bound_restart_epoch = 0;
  bound_cfg = &cfg;
  bound_cfg_epoch = ep;
  outside_hook = bound_hook;
  outside_log_count = 0;
  feed_report(ep, 139, next_op_seq, 0, 0, NULL, NULL, NULL);
  outside_hook = NULL;
  assert(bound_req == 0 && find_event(28, req_c, 1) >= 0 && count_import_events(req_c) == 1);
  assert(epoch == ep && dev_instance == 0 && acked_op_seq == 0 && next_op_seq == 0);
  assert(!in_ops_report && queued_ops_reports.count == 0 && !ops_report_overflow);

  // 4a) The queue holds 64. Past that, a malformed report or one of an old epoch is simply dropped: no overflow,
  //     the import still in flight stays in flight, no reset.
  assert(MaxQueuedOpsReports == 64);
  ep += 1;
  fresh_import_stream(parent, &cfg, ep);
  iv_remote_set_layer_cooldown_for_test(0.0, 0.0, 90000.0);
  int req_q1 = ivr_layer_import(1, 138, 941, 16, 16, 0);
  uint64_t seq_q1 = next_op_seq;
  int req_q2 = ivr_layer_import(1, 139, 942, 16, 16, 0);
  uint64_t seq_q2 = next_op_seq;
  assert(req_q1 > 0 && req_q2 > req_q1);
  NSData *idle = make_report(ep, 150, seq_q1, 0, 0, 0, 0, NULL, NULL, NULL, NULL);
  NSMutableArray<NSData *> *full = [NSMutableArray new];
  for (NSUInteger i = 0; i < MaxQueuedOpsReports; ++i) [full addObject:idle];
  uint8_t junk[8] = {1, 2, 3, 4, 5, 6, 7, 8};
  [full addObject:[NSData dataWithBytes:junk length:sizeof(junk)]];
  [full addObject:make_report(ep - 1, 150, seq_q1, 0, 0, 0, 0, NULL, NULL, NULL, NULL)];
  [full addObject:make_report(ep, 0, seq_q1, 0, 0, 0, 0, NULL, NULL, NULL, NULL)];
  reenter_feed = full;
  reenter_kind = 28, reenter_b = req_q1, reenter_c = 1, reenter_fired = 0;
  outside_hook = reenter_once;
  outside_log_count = 0;
  resets_before = outside_resets;
  feed_data(idle);
  outside_hook = NULL;
  assert(reenter_fired && outside_log_count == 1 && outside_resets == resets_before);
  assert(imports_pending.count == 1 && ivo_import_pending_at(0)->request == req_q2 && count_import_events(req_q2) == 0);
  assert(!in_ops_report && queued_ops_reports.count == 0 && !ops_report_overflow);

  // 4b) 63 idle reports, a 64th acknowledging q2 and a 65th acknowledging q3: the 65th is dropped. The 64 drain
  //     in order (q2 settles 1), then q3, still in flight, is told 0 (its acknowledgement was the one dropped)
  //     and a reset is requested.
  int req_q3 = ivr_layer_import(1, 140, 943, 16, 16, 0);
  uint64_t seq_q3 = next_op_seq;
  assert(req_q3 > req_q2);
  NSMutableArray<NSData *> *over = [NSMutableArray new];
  for (NSUInteger i = 0; i < MaxQueuedOpsReports - 1; ++i) [over addObject:idle];
  [over addObject:make_report(ep, 150, seq_q2, 0, 0, 0, 0, NULL, NULL, NULL, NULL)];
  [over addObject:make_report(ep, 150, seq_q3, 0, 0, 0, 0, NULL, NULL, NULL, NULL)];
  reenter_feed = over;
  reenter_kind = 22, reenter_b = 0, reenter_c = -1, reenter_fired = 0;
  // Trigger: the reset of a dropped-record report (overflow flag) settles nothing and reads as (22).
  outside_hook = reenter_once;
  outside_log_count = 0;
  resets_before = outside_resets;
  layer_test_now_ms = 95000.0;
  feed_report_ex(ep, 150, seq_q1, 0, IV_REPORT_FLAG_OVERFLOW, 0, 0, NULL, NULL, NULL, NULL);
  outside_hook = NULL;
  assert(reenter_fired);
  int iq2 = find_event(28, req_q2, 1), iq3 = find_event(28, req_q3, 0);
  assert(iq2 >= 0 && iq3 > iq2 && count_import_events(req_q2) == 1 && count_import_events(req_q3) == 1);
  assert(outside_resets >= resets_before + 2 || reset_pending_tail);
  // q3 keeps its place, muted, until its op is acknowledged.
  assert(imports_pending.count == 1 && ivo_import_pending_at(0)->request == req_q3 && ivo_import_pending_at(0)->muted);
  assert(imports_settling.count == 0 && acked_op_seq == seq_q2);
  assert(!in_ops_report && queued_ops_reports.count == 0 && !ops_report_overflow);
  outside_log_count = 0;
  feed_report(ep, 150, seq_q3, 0, 0, NULL, NULL, NULL);
  assert(count_import_events(req_q3) == 0 && imports_pending.count == 0);

  // 4c) Overflow with IV_MAX_IMPORTS imports in flight: each is told 0 once, but keeps its place until its op is
  //     acknowledged, so a ninth frame is refused (inside the settlement and after) and a packet never lends more
  //     than IV_MAX_IMPORTS frames. A late acknowledgement frees a place without telling anything again.
  ep += 1;
  fresh_import_stream(parent, &cfg, ep);
  iv_remote_set_layer_cooldown_for_test(0.0, 0.0, 100000.0);
  int full_req[IV_MAX_IMPORTS];
  uint64_t full_seq[IV_MAX_IMPORTS];
  for (int i = 0; i < IV_MAX_IMPORTS; ++i) {
    full_req[i] = ivr_layer_import(1, 151 + i, 951 + i, 16, 16, 0);
    full_seq[i] = next_op_seq;
    assert(full_req[i] > 0);
  }
  assert(imports_pending.count == IV_MAX_IMPORTS);
  NSData *idle_c = make_report(ep, 160, 0, 0, 0, 0, 0, NULL, NULL, NULL, NULL);
  NSMutableArray<NSData *> *flood = [NSMutableArray new];
  for (NSUInteger i = 0; i < MaxQueuedOpsReports + 1; ++i) [flood addObject:idle_c];
  reenter_feed = flood;
  reenter_kind = 22, reenter_b = 0, reenter_c = -1, reenter_fired = 0;
  ninth_on_fail = 1, ninth_req = -1;
  outside_hook = full_hook;
  outside_log_count = 0;
  feed_report_ex(ep, 160, 0, 0, IV_REPORT_FLAG_OVERFLOW, 0, 0, NULL, NULL, NULL, NULL);
  outside_hook = NULL;
  assert(reenter_fired && ninth_req == 0);
  for (int i = 0; i < IV_MAX_IMPORTS; ++i) {
    assert(count_import_events(full_req[i]) == 1 && find_event(28, full_req[i], 0) >= 0);
  }
  assert(imports_pending.count == IV_MAX_IMPORTS && imports_settling.count == 0);
  assert(!in_ops_report && queued_ops_reports.count == 0 && !ops_report_overflow);
  assert(ivr_layer_import(1, 170, 970, 16, 16, 0) == 0);
  assert(iv_remote_tick(ivr_now()) == IV_OK);
  uint32_t lent[2 * IV_MAX_IMPORTS] = {0};
  size_t lent_n = iv_wire_import_frames(last_raw_pkt[1].bytes, last_raw_pkt[1].length, lent, 2 * IV_MAX_IMPORTS);
  assert(lent_n == IV_MAX_IMPORTS);
  iv_remote_retire(&last[1], IV_RELEASED);
  outside_log_count = 0;
  feed_report(ep, 160, full_seq[0], 0, 0, NULL, NULL, NULL);
  assert(outside_log_count == 0 && imports_pending.count == IV_MAX_IMPORTS - 1);
  assert(ivr_layer_import(1, 170, 970, 16, 16, 0) > 0);

  reenter_feed = nil;
  nest_on27 = nest_on28a = nest_on28b = nil;
  bound_old = nil;
  ivr_detach(1);
  iv_remote_set_layer_cooldown_for_test(2000.0, 64000.0, 0.0);
}

static float drain_reenter_scene[2][IV_INSTANCE_FLOATS];
static int drain_reenter_fired = 0;
static void drain_reenter_hook(int kind, int b, int c) {
  (void)b;
  (void)c;
  if (kind != 22 || drain_reenter_fired) return;
  drain_reenter_fired = 1;
  observe_drain_drops_encode = 1;
  ivr_present(*drain_reenter_scene, 2, 0, 0, 0);
  observe_drain_drops_encode = 0;
}

// Verifies that drain_drops clears outer op fields on its private empty iv_frame copy
// when re-entering ivr_present from outside(22) during head-of-queue drop replacement.
// Catches omitting clears of op_count and the populated structured op fields (ops,
// ops_first_seq); ops_bytes and ops_wire are already 0/NULL on this structured-op path,
// so omitting their clears alone is not distinguished by this test.
static void drain_drops_reentry_clears_ops(NSView *parent) {
  iv_remote_sink cfg = {sizeof(cfg), IV_WIRE_V2, NULL, notify, receive_packet};
  cfg.capabilities = IV_CAP_SHADER | IV_CAP_LAYER | IV_CAP_MESH;
  uint64_t ep = epoch + 1;
  assert(iv_remote_configure(&cfg, ep) == IV_OK);
  iv_remote_set_layer_cooldown_for_test(-100.0, -100.0, 60000.0);
  assert(ivr_attach((__bridge void *)parent, 0, 0) == 1);
  assert(iv_remote_resize(1, 100, 100, 1) == IV_OK);

  uint8_t blob[20] = "MBRAWPRE";
  blob[8] = blob[12] = 1;
  int ids[IV_MAX_UPDATES + 1];
  for (int i = 0; i <= IV_MAX_UPDATES; ++i) {
    ids[i] = ivr_image_load(blob, sizeof(blob), 0);
    assert(ids[i] > 0);
  }
  await_image(ids[IV_MAX_UPDATES]);

  float row[IV_INSTANCE_FLOATS] = {0};
  row[2] = 10; row[3] = 10; row[5] = 4; row[20] = (float)ids[0];
  for (int i = 0; i < IV_MAX_UPDATES; ++i) {
    memcpy(scene[i], row, sizeof(row));
    scene[i][20] = (float)ids[i];
  }
  n = IV_MAX_UPDATES;
  assert(iv_remote_tick(ivr_now()) == IV_OK);
  iv_remote_retire(&last[1], IV_RELEASED);

  // Queue one large MESH_DRAW as the sole unacked op so scene + op exceeds IV_MAX_BYTES.
  const int n_verts = 131060;
  float *mverts = (float *)calloc((size_t)n_verts * IV_MESH_VERT_FLOATS, sizeof(float));
  assert(mverts != NULL);
  int32_t m_idx[3] = {0, 1, 2};
  float m_cmd[IV_MESH_CMD_FLOATS] = {0};
  m_cmd[1] = 3.0f;
  m_cmd[7] = m_cmd[8] = 1.0f;
  assert(ivr_mesh_draw_batch(1, 991, 64, 64, 1, mverts, n_verts, m_idx, 3, m_cmd, 1) == 1);
  free(mverts);

  // Nested present inside outside(22) binds an unbound image while all IV_MAX_UPDATES
  // slots are full, forcing evict_image + drain_drops while outer frame.op_count == 1.
  memcpy(drain_reenter_scene[0], row, sizeof(row));
  drain_reenter_scene[0][20] = (float)ids[0];
  memcpy(drain_reenter_scene[1], row, sizeof(row));
  drain_reenter_scene[1][20] = (float)ids[IV_MAX_UPDATES];

  // Outer scene sized so scene + MESH_DRAW exceeds IV_MAX_BYTES while scene alone fits.
  const int outer_inst = IV_MAX_INSTANCES;
  float *outer_rows = (float *)calloc((size_t)outer_inst * IV_INSTANCE_FLOATS, sizeof(float));
  assert(outer_rows != NULL);
  for (int i = 0; i < outer_inst; ++i) {
    outer_rows[(size_t)i * IV_INSTANCE_FLOATS + 2] = 4;
    outer_rows[(size_t)i * IV_INSTANCE_FLOATS + 3] = 4;
    outer_rows[(size_t)i * IV_INSTANCE_FLOATS + 11] = 1;
  }

  drain_reenter_fired = 0;
  drain_drops_encode_calls = 0;
  drain_drops_max_op_count = 0;
  drain_drops_nonnull_ops = 0;
  outside_hook = drain_reenter_hook;
  custom_present_rows = outer_rows;
  custom_present_count = outer_inst;
  assert(iv_remote_tick(ivr_now()) == IV_LIMIT);
  custom_present_rows = NULL;
  custom_present_count = 0;
  outside_hook = NULL;
  free(outer_rows);

  assert(drain_reenter_fired == 1);
  assert(drain_drops_encode_calls >= 1);
  assert(drain_drops_max_op_count == 0);
  assert(drain_drops_nonnull_ops == 0);

  if (last[1].serial) iv_remote_retire(&last[1], IV_RELEASED);
  for (int i = 0; i <= IV_MAX_UPDATES; ++i) ivr_image_free(ids[i]);
  ivr_detach(1);
  iv_remote_set_layer_cooldown_for_test(2000.0, 64000.0, 0.0);
}

static int load_raw_premul_img(int w, int h) {
  size_t len = 16 + (size_t)w * (size_t)h * 4;
  uint8_t *buf = calloc(1, len);
  assert(buf != NULL);
  memcpy(buf, "MBRAWPRE", 8);
  buf[8] = (uint8_t)(w & 255);
  buf[9] = (uint8_t)((w >> 8) & 255);
  buf[12] = (uint8_t)(h & 255);
  buf[13] = (uint8_t)((h >> 8) & 255);
  int id = ivr_image_load(buf, (int)len, 0);
  free(buf);
  assert(id > 0);
  await_image(id);
  return id;
}

static void make_img_inst(float *row, int img_id) {
  memset(row, 0, IV_INSTANCE_FLOATS * sizeof(float));
  row[2] = 10;
  row[3] = 10;
  row[5] = 4;
  row[20] = (float)img_id;
}

static int nested_bad5_fired = 0;
static void nested_bad5_hook(int kind, int b, int c) {
  (void)b;
  (void)c;
  if (kind != 22 || nested_bad5_fired) return;
  nested_bad5_fired = 1;
  // Early expand_rows failure on bad[5]=NaN must preserve outer frame.ops.
  float bad[IV_INSTANCE_FLOATS] = {0};
  bad[5] = NAN;
  ivr_present(bad, 1, 0, 0, 0);
  // Also test a nested present that binds a new image then fails at wire stage (bad[0]=NaN):
  // wait: bad[5] is tested alone here so outer frame.ops stays intact and outer sends DROP.
}

static int cross_stream_fired = 0;
static void cross_stream_hook(int kind, int b, int c) {
  (void)b;
  (void)c;
  if (kind != 22 || cross_stream_fired) return;
  cross_stream_fired = 1;
  // Simulate cross-stream change during REPLACED outside(22) callback.
  ++stream_gen;
}

static int p14_mode = 0;
static const float *p14_op_rows = NULL;
static int p14_op_count = 0;
static int p14_layer = 0;
static void p14_hook(int wid) {
  if (!p14_mode) return;
  p14_mode = 0;
  assert(ivr_layer_render(wid, p14_layer, 64, 64, 1.0, p14_op_rows, p14_op_count) == 1);
}

static void dirty4_hook(int wid) {
  (void)wid;
  ivr_dirty(0, 0, 10, 10);
  ivr_dirty(20, 0, 10, 10);
  ivr_dirty(40, 0, 10, 10);
  ivr_dirty(60, 0, 10, 10);
}

static void op_image_backoff_tests(NSView *parent) {
  iv_remote_sink cfg = {sizeof(cfg), IV_WIRE_V2, NULL, notify, receive_packet};
  cfg.capabilities = IV_CAP_SHADER | IV_CAP_LAYER | IV_CAP_MESH;
  uint64_t ep = epoch + 1;

  // 0. Zero-side-effect iv_host query helpers never call mb_host_atlas_generation() + iv_host_sim vs real iv_host diff.
  {
    assert(iv_remote_configure(&cfg, ++ep) == IV_OK);
    assert(ivr_attach((__bridge void *)parent, 0, 0) == 1);
    IVSurface *s1 = surfaces[@1];
    uint64_t g0 = mb_text_atlas_gen_calls_for_test();
    iv_host_res rs;
    iv_host_resources(s1->host, &rs);
    assert(rs.live_images == 0 && rs.tombstones == 0 && rs.pending_drops == 0);
    assert(!iv_host_image_clean_sent(s1->host, 1));
    assert(!iv_host_image_needs_drop(s1->host, 1));
    assert(!iv_host_is_drawing(s1->host));
    assert(!iv_host_atlas_blocked(s1->host));
    iv_host_sim sim;
    iv_host_sim_init(&sim, s1->host, 0);
    assert(mb_text_atlas_gen_calls_for_test() == g0);

    // Differential check: full-slot unknown-ID IV_DROP returns IV_LIMIT in both real iv_host and iv_host_sim,
    // and iv_host_sim_encode_delta rejects replay=1 while iv_host_sim_encode accepts FULL.
    uint8_t px[4] = {255, 255, 255, 255};
    for (uint32_t i = 1; i <= IV_MAX_UPDATES; ++i) {
      iv_update u = {i, IV_BGRA8_PREMUL, {0, 0, 1, 1}, 4, px};
      assert(iv_host_image(s1->host, &u) == IV_OK);
      assert(iv_host_sim_bind(&sim, i, 4) == IV_OK);
    }
    iv_update drop_unk = {9999U, IV_DROP, {0, 0, 0, 0}, 0, NULL};
    assert(iv_host_image(s1->host, &drop_unk) == IV_LIMIT);
    assert(iv_host_sim_drop(&sim, 9999U) == IV_LIMIT);
    iv_host_res r_real, r_sim;
    iv_host_resources(s1->host, &r_real);
    iv_host_sim_resources(&sim, &r_sim);
    assert(r_real.live_images == r_sim.live_images && r_real.tombstones == r_sim.tombstones);
    assert(iv_host_sim_encode(&sim, 0, 1, 0) == IV_OK);
    assert(iv_host_sim_encode_delta(&sim, 0, 1, 0) == IV_LIMIT);  // begun_full/replay -> delta-only rejects
    ivr_detach(1);
  }

  // 1. Defect 1: Same-priority pinning no longer blocks scene binding.
  {
    assert(iv_remote_configure(&cfg, ++ep) == IV_OK);
    assert(ivr_attach((__bridge void *)parent, 0, 0) == 1);
    int ids[IV_MAX_UPDATES + 1];
    for (int i = 0; i <= IV_MAX_UPDATES; ++i) ids[i] = load_raw_premul_img(1, 1);
    float *srows = calloc(IV_MAX_UPDATES, IV_INSTANCE_FLOATS * sizeof(float));
    for (int i = 0; i < IV_MAX_UPDATES; ++i) make_img_inst(srows + i * IV_INSTANCE_FLOATS, ids[i]);
    custom_present_rows = srows;
    custom_present_count = IV_MAX_UPDATES;
    assert(iv_remote_tick(ivr_now()) == IV_OK);
    iv_remote_retire(&last[1], IV_RELEASED);

    assert(ivr_layer_render(1, 101, 16, 16, 1.0, srows, IV_MAX_UPDATES) == 1);
    float one[IV_INSTANCE_FLOATS];
    make_img_inst(one, ids[IV_MAX_UPDATES]);
    custom_present_rows = one;
    custom_present_count = 1;
    iv_remote_invalidate(1);
    assert(iv_remote_tick(ivr_now()) == IV_OK);
    assert(surfaces[@1]->bound_images[@(ids[IV_MAX_UPDATES])] != nil);
    assert(received[1].op_count == 0);  // no lossy LAYER_RENDER emitted
    iv_remote_retire(&last[1], IV_RELEASED);
    custom_present_rows = NULL;
    custom_present_count = 0;
    free(srows);
    for (int i = 0; i <= IV_MAX_UPDATES; ++i) ivr_image_free(ids[i]);
    ivr_detach(1);
  }

  // 2. Defect 2 + L0 4-tick bounded settlement: zero lossy LAYER_RENDER, settles on tick 4.
  {
    assert(iv_remote_configure(&cfg, ++ep) == IV_OK);
    iv_remote_set_layer_cooldown_for_test(2000.0, 64000.0, 50000.0);
    assert(ivr_attach((__bridge void *)parent, 0, 0) == 1);
    int bigA = load_raw_premul_img(1088, 1088);  // ~4.73 MiB
    int bigB = load_raw_premul_img(1088, 1088);  // ~4.73 MiB
    float rowA[IV_INSTANCE_FLOATS], rowB[IV_INSTANCE_FLOATS];
    make_img_inst(rowA, bigA);
    make_img_inst(rowB, bigB);
    custom_present_rows = rowA;
    custom_present_count = 1;
    assert(iv_remote_tick(ivr_now()) == IV_OK);
    iv_remote_retire(&last[1], IV_RELEASED);

    assert(ivr_layer_render(1, 102, 64, 64, 1.0, rowB, 1) == 1);
    for (int t = 1; t <= 3; ++t) {
      iv_remote_invalidate(1);
      assert(iv_remote_tick(ivr_now()) == IV_OK);
      assert(received[1].op_count == 0);
      assert(surfaces[@1]->bound_images[@(bigB)] == nil);
      assert(unacked_ops.items[0].op.kind == IV_OP_LAYER_RENDER);
      assert(ivo_g.head_stall_ticks == (uint32_t)t);
      iv_remote_retire(&last[1], IV_RELEASED);
    }
    // Tick 4 settles head to IV_OP_LAYER_DROP.
    iv_remote_invalidate(1);
    assert(iv_remote_tick(ivr_now()) == IV_OK);
    assert(received[1].op_count == 0);
    assert(unacked_ops.items[0].op.kind == IV_OP_LAYER_DROP);
    assert(unacked_ops.items[0].op.u.layer_drop.layer == 102U);
    iv_remote_retire(&last[1], IV_RELEASED);
    // Next tick delivers IV_OP_LAYER_DROP.
    assert(iv_remote_tick(ivr_now()) == IV_OK);
    assert(received[1].op_count == 1);
    iv_remote_retire(&last[1], IV_RELEASED);
    custom_present_rows = NULL;
    custom_present_count = 0;
    ivr_image_free(bigA);
    ivr_image_free(bigB);
    ivr_detach(1);
  }

  // 3. Defect 3: 0-op encoding livelock broken by Path F demotion/eviction.
  {
    assert(iv_remote_configure(&cfg, ++ep) == IV_OK);
    assert(ivr_attach((__bridge void *)parent, 0, 0) == 1);
    int bigA = load_raw_premul_img(1088, 1088);
    float rowA[IV_INSTANCE_FLOATS];
    make_img_inst(rowA, bigA);
    custom_present_rows = rowA;
    custom_present_count = 1;
    assert(iv_remote_tick(ivr_now()) == IV_OK);
    iv_remote_retire(&last[1], IV_CANCELED);  // force FULL replay
    assert(ivr_layer_render(1, 103, 64, 64, 1.0, rowA, 1) == 1);

    float *quads = calloc(IV_MAX_INSTANCES, IV_INSTANCE_FLOATS * sizeof(float));
    for (int i = 0; i < IV_MAX_INSTANCES; ++i) {
      quads[(size_t)i * IV_INSTANCE_FLOATS + 2] = 4;
      quads[(size_t)i * IV_INSTANCE_FLOATS + 3] = 4;
      quads[(size_t)i * IV_INSTANCE_FLOATS + 11] = 1;
    }
    custom_present_rows = quads;
    custom_present_count = IV_MAX_INSTANCES;
    iv_remote_invalidate(1);
    assert(iv_remote_tick(ivr_now()) == IV_OK);
    assert(received[1].op_count == 0);
    iv_remote_retire(&last[1], IV_RELEASED);
    custom_present_rows = NULL;
    custom_present_count = 0;
    free(quads);
    ivr_image_free(bigA);
    ivr_detach(1);
  }

  // 4. Defect 4: Invariant 3 immediate 1-tick settlement (both >8 MiB byte set and >256 distinct images).
  {
    assert(iv_remote_configure(&cfg, ++ep) == IV_OK);
    iv_remote_set_layer_cooldown_for_test(2000.0, 64000.0, 60000.0);
    assert(ivr_attach((__bridge void *)parent, 0, 0) == 1);
    n = 0;
    assert(iv_remote_tick(ivr_now()) == IV_OK);
    iv_remote_retire(&last[1], IV_RELEASED);

    // 4a: 2 x 4.73 MiB > 8 MiB
    int big1 = load_raw_premul_img(1088, 1088);
    int big2 = load_raw_premul_img(1088, 1088);
    float two[2 * IV_INSTANCE_FLOATS];
    make_img_inst(two, big1);
    make_img_inst(two + IV_INSTANCE_FLOATS, big2);
    assert(ivr_layer_render(1, 104, 64, 64, 1.0, two, 2) == 1);
    iv_remote_invalidate(1);
    assert(iv_remote_tick(ivr_now()) == IV_OK);
    assert(received[1].op_count == 0);
    assert(unacked_ops.items[0].op.kind == IV_OP_LAYER_DROP);
    assert(unacked_ops.items[0].op.u.layer_drop.layer == 104U);
    iv_remote_retire(&last[1], IV_RELEASED);
    ivr_image_free(big1);
    ivr_image_free(big2);
    ivr_detach(1);

    // 4b: 257 distinct 1x1 ready images (> IV_MAX_UPDATES overflow flag!)
    assert(iv_remote_configure(&cfg, ++ep) == IV_OK);
    iv_remote_set_layer_cooldown_for_test(2000.0, 64000.0, 60000.0);
    assert(ivr_attach((__bridge void *)parent, 0, 0) == 1);
    n = 0;
    assert(iv_remote_tick(ivr_now()) == IV_OK);
    iv_remote_retire(&last[1], IV_RELEASED);
    int ids[IV_MAX_UPDATES + 1];
    float *many = calloc(IV_MAX_UPDATES + 1, IV_INSTANCE_FLOATS * sizeof(float));
    for (int i = 0; i <= IV_MAX_UPDATES; ++i) {
      ids[i] = load_raw_premul_img(1, 1);
      make_img_inst(many + i * IV_INSTANCE_FLOATS, ids[i]);
    }
    assert(ivr_layer_render(1, 105, 64, 64, 1.0, many, IV_MAX_UPDATES + 1) == 1);
    iv_remote_invalidate(1);
    assert(iv_remote_tick(ivr_now()) == IV_OK);
    assert(received[1].op_count == 0);
    assert(unacked_ops.items[0].op.kind == IV_OP_LAYER_DROP);
    assert(unacked_ops.items[0].op.u.layer_drop.layer == 105U);
    iv_remote_retire(&last[1], IV_RELEASED);
    free(many);
    for (int i = 0; i <= IV_MAX_UPDATES; ++i) ivr_image_free(ids[i]);
    ivr_detach(1);
  }

  // 5. Defect 5: Cross-surface recover_atlas 3-step backoff yields op-only images on surface 1.
  {
    mb_render_atlas_reset();
    assert(iv_remote_configure(&cfg, ++ep) == IV_OK);
    assert(ivr_attach((__bridge void *)parent, 0, 0) == 1);
    int ids[IV_MAX_UPDATES];
    float *srows = calloc(IV_MAX_UPDATES, IV_INSTANCE_FLOATS * sizeof(float));
    for (int i = 0; i < IV_MAX_UPDATES; ++i) {
      ids[i] = load_raw_premul_img(1, 1);
      make_img_inst(srows + i * IV_INSTANCE_FLOATS, ids[i]);
    }
    custom_present_rows = srows;
    custom_present_count = IV_MAX_UPDATES;
    assert(iv_remote_tick(ivr_now()) == IV_OK);
    iv_remote_retire(&last[1], IV_RELEASED);
    // Surface 1 now draws 2 scene images while op references the other 254 (op-only).
    assert(ivr_layer_render(1, 106, 16, 16, 1.0, srows + 2 * IV_INSTANCE_FLOATS, IV_MAX_UPDATES - 2) == 1);
    custom_present_count = 2;
    iv_remote_invalidate(1);
    assert(iv_remote_tick(ivr_now()) == IV_OK);
    iv_remote_retire(&last[1], IV_RELEASED);
    custom_present_rows = NULL;
    custom_present_count = 0;
    n = 0;
    // Surface 2 needs 3 atlas tiles (256 + 3 > 256):
    // Step 2: first refusal sets atlas_retry with ZERO evictions on s1.
    // Step 3: each subsequent refusal yields 1 op-only image on s1 (256 -> 255 -> 254 -> 253), then succeeds.
    assert(ivr_attach((__bridge void *)parent, 0, 0) == 2);
    int before2 = packets[2];
    glyphs = 3;
    assert(iv_remote_tick(ivr_now()) == IV_LIMIT);
    assert(surfaces[@1]->bound_images.count == IV_MAX_UPDATES);
    assert(surfaces[@2]->atlas_retry == YES);
    assert(packets[2] == before2);
    for (int step = 1; step <= 3; ++step) {
      mb_render_atlas_reset();
      assert(iv_remote_tick(ivr_now()) == IV_LIMIT);
      assert(surfaces[@1]->bound_images.count == (NSUInteger)(IV_MAX_UPDATES - step));
      assert(packets[2] == before2);
    }
    mb_render_atlas_reset();
    assert(iv_remote_tick(ivr_now()) == IV_OK);
    assert(packets[2] == before2 + 1);
    assert(surfaces[@1]->bound_images.count == IV_MAX_UPDATES - 3);
    iv_remote_retire(&last[2], IV_RELEASED);
    glyphs = 0;
    free(srows);
    for (int i = 0; i < IV_MAX_UPDATES; ++i) ivr_image_free(ids[i]);
    ivr_detach(2);
    ivr_detach(1);
  }

  // 6. Defect 6: No drifting image_drops counter on !sent unbind.
  {
    assert(iv_remote_configure(&cfg, ++ep) == IV_OK);
    assert(ivr_attach((__bridge void *)parent, 0, 0) == 1);
    IVSurface *s1 = surfaces[@1];
    int img = load_raw_premul_img(1, 1);
    IVImage *im = images[@(img)];
    for (int i = 0; i < 260; ++i) {
      iv_update u = {(uint32_t)img, IV_BGRA8_PREMUL, {0, 0, (uint32_t)im->w, (uint32_t)im->h},
                     (uint32_t)im->pixels.length, im->pixels.bytes};
      assert(iv_host_image(s1->host, &u) == IV_OK);
      s1->bound_images[@(img)] = @(3);
      assert(unbind_image(s1, @(img)) == IV_OK);
    }
    iv_host_res rs;
    iv_host_resources(s1->host, &rs);
    assert(rs.tombstones == 0 && rs.pending_drops == 0);
    assert(s1->extra_unbinds_since_submit == IV_MAX_UPDATES + 1);  // saturating witness
    float row[IV_INSTANCE_FLOATS];
    make_img_inst(row, img);
    custom_present_rows = row;
    custom_present_count = 1;
    drain_drops_encode_calls = 0;
    observe_drain_drops_encode = 1;
    iv_remote_invalidate(1);
    assert(iv_remote_tick(ivr_now()) == IV_OK);
    observe_drain_drops_encode = 0;
    assert(drain_drops_encode_calls == 0);
    assert(s1->extra_unbinds_since_submit == 0);
    iv_remote_retire(&last[1], IV_RELEASED);
    custom_present_rows = NULL;
    custom_present_count = 0;
    ivr_image_free(img);
    ivr_detach(1);
  }

  // 7. L3 largest-first pre-upload + L0 head_max_clean_deps 7-image incremental pre-upload (>4 ticks, no false settle).
  {
    assert(iv_remote_configure(&cfg, ++ep) == IV_OK);
    iv_remote_set_layer_cooldown_for_test(2000.0, 64000.0, 70000.0);
    assert(ivr_attach((__bridge void *)parent, 0, 0) == 1);
    n = 0;
    assert(iv_remote_tick(ivr_now()) == IV_OK);
    iv_remote_retire(&last[1], IV_RELEASED);

    // 7 ready images of 1024x288 (1,179,648 B each; total 8,257,536 B + headers <= 8 MiB fits_replay OK).
    // Scene uses 24,576 imageless quads (~6.29 MiB), leaving ~2.09 MiB per delta packet -> at most 1 image per tick!
    int imgs[7];
    for (int i = 0; i < 7; ++i) imgs[i] = load_raw_premul_img(1024, 288);
    float op_rows[7 * IV_INSTANCE_FLOATS];
    for (int i = 0; i < 7; ++i) make_img_inst(op_rows + i * IV_INSTANCE_FLOATS, imgs[i]);
    assert(ivr_layer_render(1, 107, 64, 64, 1.0, op_rows, 7) == 1);

    float *quads = calloc(IV_MAX_INSTANCES, IV_INSTANCE_FLOATS * sizeof(float));
    for (int i = 0; i < IV_MAX_INSTANCES; ++i) {
      quads[(size_t)i * IV_INSTANCE_FLOATS + 2] = 4;
      quads[(size_t)i * IV_INSTANCE_FLOATS + 3] = 4;
      quads[(size_t)i * IV_INSTANCE_FLOATS + 11] = 1;
    }
    custom_present_rows = quads;
    custom_present_count = IV_MAX_INSTANCES;

    // Ticks 1..6: each tick uploads 1 image, head_max_clean_deps rises 1..6, head_stall_ticks stays 0 (>4 ticks!).
    for (uint32_t t = 1; t <= 6; ++t) {
      iv_remote_invalidate(1);
      assert(iv_remote_tick(ivr_now()) == IV_OK);
      assert(received[1].op_count == 0);
      assert(unacked_ops.items[0].op.kind == IV_OP_LAYER_RENDER);
      assert(surfaces[@1]->head_max_clean_deps == t);
      assert(ivo_g.head_stall_ticks == 0);
      iv_remote_retire(&last[1], IV_RELEASED);
    }
    // Tick 7 binds the 7th image and emits the head op!
    iv_remote_invalidate(1);
    assert(iv_remote_tick(ivr_now()) == IV_OK);
    assert(sent_op_seq >= 1);
    assert(received[1].op_count == 1);
    assert(ivo_g.head_stall_ticks == 0);
    iv_remote_retire(&last[1], IV_RELEASED);
    custom_present_rows = NULL;
    custom_present_count = 0;
    free(quads);
    for (int i = 0; i < 7; ++i) ivr_image_free(imgs[i]);
    ivr_detach(1);
  }

  // 8. Nested bad[5]=NaN early return preserves outer frame.ops + REPLACED cross-stream saved_stream_gen.
  {
    assert(iv_remote_configure(&cfg, ++ep) == IV_OK);
    iv_remote_set_layer_cooldown_for_test(-100.0, -100.0, 80000.0);
    assert(ivr_attach((__bridge void *)parent, 0, 0) == 1);
    n = 0;
    assert(iv_remote_tick(ivr_now()) == IV_OK);
    iv_remote_retire(&last[1], IV_RELEASED);

    const int n_verts = 131060;
    float *mverts = calloc((size_t)n_verts * IV_MESH_VERT_FLOATS, sizeof(float));
    int32_t m_idx[3] = {0, 1, 2};
    float m_cmd[IV_MESH_CMD_FLOATS] = {0};
    m_cmd[1] = 3.0f;
    m_cmd[7] = m_cmd[8] = 1.0f;
    assert(ivr_mesh_draw_batch(1, 108, 64, 64, 1, mverts, n_verts, m_idx, 3, m_cmd, 1) == 1);

    float *outer_rows = calloc(IV_MAX_INSTANCES, IV_INSTANCE_FLOATS * sizeof(float));
    for (int i = 0; i < IV_MAX_INSTANCES; ++i) {
      outer_rows[(size_t)i * IV_INSTANCE_FLOATS + 2] = 4;
      outer_rows[(size_t)i * IV_INSTANCE_FLOATS + 3] = 4;
      outer_rows[(size_t)i * IV_INSTANCE_FLOATS + 11] = 1;
    }
    // 8a: nested bad[5]=NaN preserves outer frame.ops -> outer sends LAYER_DROP.
    nested_bad5_fired = 0;
    outside_hook = nested_bad5_hook;
    custom_present_rows = outer_rows;
    custom_present_count = IV_MAX_INSTANCES;
    assert(iv_remote_tick(ivr_now()) == IV_OK);
    outside_hook = NULL;
    assert(nested_bad5_fired == 1);
    assert(received[1].op_count == 1);
    assert(unacked_ops.items[0].op.kind == IV_OP_LAYER_DROP);
    iv_remote_retire(&last[1], IV_RELEASED);

    // 8b: REPLACED cross-stream saved_stream_gen mismatch drops stale batch and marks owed.
    ivr_detach(1);
    assert(iv_remote_configure(&cfg, ++ep) == IV_OK);
    iv_remote_set_layer_cooldown_for_test(-100.0, -100.0, 81000.0);
    assert(ivr_attach((__bridge void *)parent, 0, 0) == 1);
    custom_present_rows = NULL;
    custom_present_count = 0;
    n = 0;
    assert(iv_remote_tick(ivr_now()) == IV_OK);
    iv_remote_retire(&last[1], IV_RELEASED);
    assert(ivr_mesh_draw_batch(1, 109, 64, 64, 1, mverts, n_verts, m_idx, 3, m_cmd, 1) == 1);
    cross_stream_fired = 0;
    outside_hook = cross_stream_hook;
    custom_present_rows = outer_rows;
    custom_present_count = IV_MAX_INSTANCES;
    assert(iv_remote_tick(ivr_now()) == IV_OK);
    outside_hook = NULL;
    assert(cross_stream_fired == 1);
    assert(received[1].op_count == 0);
    assert(ivo_owed(1));
    iv_remote_retire(&last[1], IV_RELEASED);

    custom_present_rows = NULL;
    custom_present_count = 0;
    free(outer_rows);
    free(mverts);
    ivr_detach(1);
    iv_remote_set_layer_cooldown_for_test(2000.0, 64000.0, 0.0);
  }

  // 9a. v28 three-frame complete loop (prep-eviction -> Case 1a pre-upload -> head emit):
  // A=1025x1024 (4,198,400 B), X=B=611x858 (2,096,952 B), A+X+B > 8 MiB.
  // Pick IDs so parent NSMutableSet enumerates X before B.
  // Frame 1: scene {A, X} (FULL, both clean-sent). Enqueue head render(B) + suffix render(X).
  // Frame 2 (prep-eviction): 6,291,656 B delta, IV_DROP(X) only, A still clean, B unbound, op_count == 0.
  // Frame 3 (Case 1a -> Path F pre-upload): 8,388,608 B delta, uploads B, X unbound, op_count == 0.
  // Frame 4 (head emit): 6,291,912 B delta, emits 1-instance render(B) (seq=1).
  {
    assert(iv_remote_configure(&cfg, ++ep) == IV_OK);
    iv_remote_set_layer_cooldown_for_test(2000.0, 64000.0, 90000.0);
    assert(ivr_attach((__bridge void *)parent, 0, 0) == 1);
    int imgA = load_raw_premul_img(1025, 1024);  // 4,198,400 B
    int img1 = load_raw_premul_img(611, 858);    // 2,096,952 B
    int img2 = load_raw_premul_img(611, 858);    // 2,096,952 B
    NSMutableSet<NSNumber *> *probe = [NSMutableSet setWithObjects:@(img1), @(img2), nil];
    NSArray<NSNumber *> *ord = probe.allObjects;
    int imgX = ord[0].intValue;
    int imgB = ord[1].intValue;

    float f1_rows[2 * IV_INSTANCE_FLOATS], rowX[IV_INSTANCE_FLOATS], rowB[IV_INSTANCE_FLOATS];
    make_img_inst(f1_rows, imgA);
    make_img_inst(f1_rows + IV_INSTANCE_FLOATS, imgX);
    make_img_inst(rowX, imgX);
    make_img_inst(rowB, imgB);
    custom_present_rows = f1_rows;
    custom_present_count = 2;
    assert(iv_remote_tick(ivr_now()) == IV_OK);
    assert((received[1].flags & IV_FULL_FRAME) != 0);
    assert(iv_host_image_clean_sent(surfaces[@1]->host, (uint32_t)imgA) == 1);
    assert(iv_host_image_clean_sent(surfaces[@1]->host, (uint32_t)imgX) == 1);
    iv_remote_retire(&last[1], IV_RELEASED);

    assert(ivr_layer_render(1, 110, 64, 64, 1.0, rowB, 1) == 1);
    assert(ivr_layer_render(1, 111, 64, 64, 1.0, rowX, 1) == 1);

    float *quads = calloc(IV_MAX_INSTANCES, IV_INSTANCE_FLOATS * sizeof(float));
    make_img_inst(quads, imgA);
    for (int i = 1; i < IV_MAX_INSTANCES; ++i) {
      quads[(size_t)i * IV_INSTANCE_FLOATS + 2] = 4;
      quads[(size_t)i * IV_INSTANCE_FLOATS + 3] = 4;
      quads[(size_t)i * IV_INSTANCE_FLOATS + 11] = 1;
    }
    custom_present_rows = quads;
    custom_present_count = IV_MAX_INSTANCES;

    // Frame 2 (prep-eviction): 6,291,656 B, IV_DROP(X) only, A still clean, B unbound.
    iv_remote_invalidate(1);
    assert(iv_remote_tick(ivr_now()) == IV_OK);
    assert((received[1].flags & IV_FULL_RESOURCES) == 0);
    assert(last_raw_pkt[1].length == 6291656U);
    assert(received[1].op_count == 0);
    assert(received[1].update_count == 1 && received[1].updates[0].id == (uint32_t)imgX &&
           received[1].updates[0].format == IV_DROP);
    assert(iv_host_image_clean_sent(surfaces[@1]->host, (uint32_t)imgA) == 1);
    assert(iv_host_image_has_pixels(surfaces[@1]->host, (uint32_t)imgX) == 0);
    assert(iv_host_image_has_pixels(surfaces[@1]->host, (uint32_t)imgB) == 0);
    iv_remote_retire(&last[1], IV_RELEASED);

    // Frame 3 (Case 1a -> Path F pre-upload): 8,388,608 B exact delta, uploads B, X unbound.
    iv_remote_invalidate(1);
    assert(iv_remote_tick(ivr_now()) == IV_OK);
    assert((received[1].flags & IV_FULL_RESOURCES) == 0);
    assert(last_raw_pkt[1].length == 8388608U);
    assert(received[1].op_count == 0);
    assert(iv_host_image_clean_sent(surfaces[@1]->host, (uint32_t)imgA) == 1);
    assert(iv_host_image_clean_sent(surfaces[@1]->host, (uint32_t)imgB) == 1);
    assert(iv_host_image_has_pixels(surfaces[@1]->host, (uint32_t)imgX) == 0);
    iv_remote_retire(&last[1], IV_RELEASED);

    // Frame 4 (head emit): 6,291,912 B delta, emits 1-instance render(B) (seq=1).
    iv_remote_invalidate(1);
    assert(iv_remote_tick(ivr_now()) == IV_OK);
    assert((received[1].flags & IV_FULL_RESOURCES) == 0);
    assert(last_raw_pkt[1].length == 6291912U);
    assert(received[1].op_count == 1);
    assert(received[1].ops_first_seq == 1);
    assert(sent_op_seq == 1);
    iv_remote_retire(&last[1], IV_RELEASED);

    custom_present_rows = NULL;
    custom_present_count = 0;
    free(quads);
    ivr_image_free(imgA);
    ivr_image_free(img1);
    ivr_image_free(img2);
    ivr_detach(1);
    iv_remote_set_layer_cooldown_for_test(2000.0, 64000.0, 0.0);
  }

  // 9b. v23 Case 1b witnessed branch:
  // 255 sent images on Frame 1: B=1024x509 (2,084,864 B), X (1x1), 252 x 1x1, plus T (1x1).
  // Unbind T -> 254 live + 1 tombstone (T). Frame 2: 24,576 scene insts using all old except X + T + new U (1x1);
  // head render(new A, 12 insts) + suffix render(X).
  // parent_drain_reachable is true (254 + 1 + 2 > 256), sim_full witness keeps X -> stays on Path P 0-op delta, X preserved!
  {
    assert(iv_remote_configure(&cfg, ++ep) == IV_OK);
    iv_remote_set_layer_cooldown_for_test(2000.0, 64000.0, 92000.0);
    assert(ivr_attach((__bridge void *)parent, 0, 0) == 1);
    int imgB = load_raw_premul_img(1024, 509);  // 2,084,864 B
    int imgX = load_raw_premul_img(1, 1);
    int imgT = load_raw_premul_img(1, 1);
    int imgU = load_raw_premul_img(1, 1);
    int imgA = load_raw_premul_img(1024, 512);  // 2,097,152 B (> free delta space with 24,576 quads)
    int rest[252];
    for (int i = 0; i < 252; ++i) rest[i] = load_raw_premul_img(1, 1);

    float *f1 = calloc(255, IV_INSTANCE_FLOATS * sizeof(float));
    make_img_inst(f1, imgB);
    make_img_inst(f1 + IV_INSTANCE_FLOATS, imgX);
    make_img_inst(f1 + 2 * IV_INSTANCE_FLOATS, imgT);
    for (int i = 0; i < 252; ++i) make_img_inst(f1 + (3 + i) * IV_INSTANCE_FLOATS, rest[i]);
    custom_present_rows = f1;
    custom_present_count = 255;
    assert(iv_remote_tick(ivr_now()) == IV_OK);
    iv_remote_retire(&last[1], IV_RELEASED);

    IVSurface *s1 = surfaces[@1];
    assert(unbind_image(s1, @(imgT)) == IV_OK);
    assert(iv_host_image_has_tombstone(s1->host, (uint32_t)imgT) == 1);

    float opA_rows[12 * IV_INSTANCE_FLOATS];
    for (int i = 0; i < 12; ++i) make_img_inst(opA_rows + i * IV_INSTANCE_FLOATS, imgA);
    float opX_row[IV_INSTANCE_FLOATS];
    make_img_inst(opX_row, imgX);
    assert(ivr_layer_render(1, 112, 64, 64, 1.0, opA_rows, 12) == 1);
    assert(ivr_layer_render(1, 113, 64, 64, 1.0, opX_row, 1) == 1);

    float *f2 = calloc(IV_MAX_INSTANCES, IV_INSTANCE_FLOATS * sizeof(float));
    make_img_inst(f2, imgB);
    make_img_inst(f2 + IV_INSTANCE_FLOATS, imgT);
    make_img_inst(f2 + 2 * IV_INSTANCE_FLOATS, imgU);
    for (int i = 0; i < 252; ++i) make_img_inst(f2 + (3 + i) * IV_INSTANCE_FLOATS, rest[i]);
    for (int i = 255; i < IV_MAX_INSTANCES; ++i) {
      f2[(size_t)i * IV_INSTANCE_FLOATS + 2] = 4;
      f2[(size_t)i * IV_INSTANCE_FLOATS + 3] = 4;
      f2[(size_t)i * IV_INSTANCE_FLOATS + 11] = 1;
    }
    custom_present_rows = f2;
    custom_present_count = IV_MAX_INSTANCES;
    drain_drops_encode_calls = 0;
    observe_drain_drops_encode = 1;
    iv_remote_invalidate(1);
    assert(iv_remote_tick(ivr_now()) == IV_OK);
    observe_drain_drops_encode = 0;
    assert((received[1].flags & IV_FULL_RESOURCES) == 0);
    assert(drain_drops_encode_calls == 0);
    assert(received[1].op_count == 0);
    assert(iv_host_image_has_pixels(s1->host, (uint32_t)imgX) == 1);
    assert(s1->bound_images.count == IV_MAX_UPDATES);
    iv_remote_retire(&last[1], IV_RELEASED);

    custom_present_rows = NULL;
    custom_present_count = 0;
    free(f1);
    free(f2);
    ivr_image_free(imgB);
    ivr_image_free(imgX);
    ivr_image_free(imgT);
    ivr_image_free(imgU);
    ivr_image_free(imgA);
    for (int i = 0; i < 252; ++i) ivr_image_free(rest[i]);
    ivr_detach(1);
    iv_remote_set_layer_cooldown_for_test(2000.0, 64000.0, 0.0);
  }

  // 10. P1-4 regression: queue empty at iv_remote_tick entry, first op enqueued inside ivr_frame.
  {
    // 10a: 257-image op enqueued inside ivr_frame settles in 1 tick (Invariant 3).
    assert(iv_remote_configure(&cfg, ++ep) == IV_OK);
    iv_remote_set_layer_cooldown_for_test(2000.0, 64000.0, 95000.0);
    assert(ivr_attach((__bridge void *)parent, 0, 0) == 1);
    n = 0;
    assert(iv_remote_tick(ivr_now()) == IV_OK);
    iv_remote_retire(&last[1], IV_RELEASED);
    int ids257[IV_MAX_UPDATES + 1];
    float *rows257 = calloc(IV_MAX_UPDATES + 1, IV_INSTANCE_FLOATS * sizeof(float));
    for (int i = 0; i <= IV_MAX_UPDATES; ++i) {
      ids257[i] = load_raw_premul_img(1, 1);
      make_img_inst(rows257 + i * IV_INSTANCE_FLOATS, ids257[i]);
    }
    assert(unacked_ops.count == 0);
    p14_mode = 1;
    p14_op_rows = rows257;
    p14_op_count = IV_MAX_UPDATES + 1;
    p14_layer = 120;
    frame_pre_present_hook = p14_hook;
    iv_remote_invalidate(1);
    assert(iv_remote_tick(ivr_now()) == IV_OK);
    frame_pre_present_hook = NULL;
    assert(unacked_ops.count == 1 && unacked_ops.items[0].op.kind == IV_OP_LAYER_DROP &&
           unacked_ops.items[0].op.u.layer_drop.layer == 120U);
    assert(ivo_owed(1));
    iv_remote_retire(&last[1], IV_RELEASED);
    free(rows257);
    for (int i = 0; i <= IV_MAX_UPDATES; ++i) ivr_image_free(ids257[i]);
    ivr_detach(1);

    // 10b: Normal op enqueued inside ivr_frame that fails on first tick marks owed and bumps head_stall_ticks == 1.
    assert(iv_remote_configure(&cfg, ++ep) == IV_OK);
    iv_remote_set_layer_cooldown_for_test(2000.0, 64000.0, 96000.0);
    assert(ivr_attach((__bridge void *)parent, 0, 0) == 1);
    int bA = load_raw_premul_img(1088, 1088);
    int bB = load_raw_premul_img(1088, 1088);
    float rA[IV_INSTANCE_FLOATS], rB[IV_INSTANCE_FLOATS];
    make_img_inst(rA, bA);
    make_img_inst(rB, bB);
    custom_present_rows = rA;
    custom_present_count = 1;
    assert(iv_remote_tick(ivr_now()) == IV_OK);
    iv_remote_retire(&last[1], IV_RELEASED);
    assert(unacked_ops.count == 0);
    p14_mode = 1;
    p14_op_rows = rB;
    p14_op_count = 1;
    p14_layer = 121;
    frame_pre_present_hook = p14_hook;
    iv_remote_invalidate(1);
    assert(iv_remote_tick(ivr_now()) == IV_OK);
    frame_pre_present_hook = NULL;
    assert(received[1].op_count == 0);
    assert(unacked_ops.count == 1 && unacked_ops.items[0].op.kind == IV_OP_LAYER_RENDER);
    assert(ivo_g.head_stall_ticks == 1);
    assert(ivo_owed(1));
    iv_remote_retire(&last[1], IV_RELEASED);
    custom_present_rows = NULL;
    custom_present_count = 0;
    ivr_image_free(bA);
    ivr_image_free(bB);
    ivr_detach(1);

    // 10c: Strict zero-packet IV_LIMIT (24,576 scene insts + new 4 MiB scene image -> 0 packets, no ivo_sent)
    // still marks owed and bumps head_stall_ticks == 1.
    assert(iv_remote_configure(&cfg, ++ep) == IV_OK);
    iv_remote_set_layer_cooldown_for_test(2000.0, 64000.0, 97000.0);
    assert(ivr_attach((__bridge void *)parent, 0, 0) == 1);
    n = 0;
    assert(iv_remote_tick(ivr_now()) == IV_OK);
    iv_remote_retire(&last[1], IV_RELEASED);
    int bigScene = load_raw_premul_img(1024, 1024);  // 4 MiB
    int tinyOp = load_raw_premul_img(1, 1);
    float opRow[IV_INSTANCE_FLOATS];
    make_img_inst(opRow, tinyOp);
    float *q10c = calloc(IV_MAX_INSTANCES, IV_INSTANCE_FLOATS * sizeof(float));
    make_img_inst(q10c, bigScene);
    for (int i = 1; i < IV_MAX_INSTANCES; ++i) {
      q10c[(size_t)i * IV_INSTANCE_FLOATS + 2] = 4;
      q10c[(size_t)i * IV_INSTANCE_FLOATS + 3] = 4;
      q10c[(size_t)i * IV_INSTANCE_FLOATS + 11] = 1;
    }
    assert(unacked_ops.count == 0);
    int before_pkts = packets[1];
    p14_mode = 1;
    p14_op_rows = opRow;
    p14_op_count = 1;
    p14_layer = 122;
    frame_pre_present_hook = p14_hook;
    custom_present_rows = q10c;
    custom_present_count = IV_MAX_INSTANCES;
    iv_remote_invalidate(1);
    assert(iv_remote_tick(ivr_now()) == IV_LIMIT);
    frame_pre_present_hook = NULL;
    assert(packets[1] == before_pkts);
    assert(unacked_ops.count == 1 && unacked_ops.items[0].op.kind == IV_OP_LAYER_RENDER);
    assert(ivo_g.head_stall_ticks == 1);
    assert(ivo_owed(1));
    custom_present_rows = NULL;
    custom_present_count = 0;
    free(q10c);
    ivr_image_free(bigScene);
    ivr_image_free(tinyOp);
    ivr_detach(1);
    iv_remote_set_layer_cooldown_for_test(2000.0, 64000.0, 0.0);
  }

  // 11. P1 dynamic NSMutableDictionary same-age order-flip regression:
  // Dynamically probe a 3-key + 4th-key combination whose Foundation NSMutableDictionary enumeration
  // flips its first two same-age entries upon inserting the 4th key. Place 1x1 on pre-flip first and
  // 1024x768 (3 MiB) on post-flip first; FULL 24,576-instance frame must evict ONLY the 3 MiB image.
  {
    assert(iv_remote_configure(&cfg, ++ep) == IV_OK);
    assert(ivr_attach((__bridge void *)parent, 0, 0) == 1);
    int probe_id = load_raw_premul_img(1, 1);
    ivr_image_free(probe_id);
    int base_id = probe_id + 1;
    int flip_base = -1, small_id = -1, big_id = -1;
    for (int shift = 0; shift < 64 && flip_base < 0; ++shift) {
      int k0 = base_id + shift, k1 = k0 + 1, k2 = k0 + 2, k3 = k0 + 3;
      NSMutableDictionary<NSNumber *, NSNumber *> *d = [NSMutableDictionary dictionary];
      d[@(k0)] = @3;
      d[@(k1)] = @3;
      d[@(k2)] = @3;
      NSNumber *first_before = nil;
      for (NSNumber *k in d) { first_before = k; break; }
      d[@(k3)] = @6;
      NSNumber *first_after = nil;
      for (NSNumber *k in d) {
        if (k.intValue != k3) { first_after = k; break; }
      }
      if (first_before && first_after && first_before.intValue != first_after.intValue) {
        flip_base = k0;
        small_id = first_before.intValue;
        big_id = first_after.intValue;
      }
    }
    assert(flip_base > 0);
    // Advance image IDs up to flip_base.
    for (int id = base_id; id < flip_base; ++id) {
      int tmp = load_raw_premul_img(1, 1);
      assert(tmp == id);
      ivr_image_free(tmp);
    }
    int k_ids[4];
    for (int i = 0; i < 4; ++i) {
      int expect = flip_base + i;
      k_ids[i] = (expect == big_id) ? load_raw_premul_img(1024, 768) : load_raw_premul_img(1, 1);
      assert(k_ids[i] == expect);
    }
    // Frame 1: bind k_ids[0..2] at the same age, then retire IV_CANCELED to force FULL on Frame 2.
    float f1[3 * IV_INSTANCE_FLOATS];
    for (int i = 0; i < 3; ++i) make_img_inst(f1 + i * IV_INSTANCE_FLOATS, k_ids[i]);
    custom_present_rows = f1;
    custom_present_count = 3;
    assert(iv_remote_tick(ivr_now()) == IV_OK);
    iv_remote_retire(&last[1], IV_CANCELED);

    // Frame 2 (FULL): scene uses k_ids[3] (triggers dict rehash flipping big_id ahead of small_id) + 24,575 quads.
    float *q11 = calloc(IV_MAX_INSTANCES, IV_INSTANCE_FLOATS * sizeof(float));
    make_img_inst(q11, k_ids[3]);
    for (int i = 1; i < IV_MAX_INSTANCES; ++i) {
      q11[(size_t)i * IV_INSTANCE_FLOATS + 2] = 4;
      q11[(size_t)i * IV_INSTANCE_FLOATS + 3] = 4;
      q11[(size_t)i * IV_INSTANCE_FLOATS + 11] = 1;
    }
    custom_present_rows = q11;
    custom_present_count = IV_MAX_INSTANCES;
    iv_remote_invalidate(1);
    assert(iv_remote_tick(ivr_now()) == IV_OK);
    assert(iv_host_image_has_pixels(surfaces[@1]->host, (uint32_t)big_id) == 0);
    assert(iv_host_image_has_pixels(surfaces[@1]->host, (uint32_t)small_id) == 1);
    iv_remote_retire(&last[1], IV_RELEASED);

    custom_present_rows = NULL;
    custom_present_count = 0;
    free(q11);
    for (int i = 0; i < 4; ++i) ivr_image_free(k_ids[i]);
    ivr_detach(1);
  }

  // 12. P2-1 force_sync_replace real trigger:
  // B=1024x1024 (4 MiB) sent; 24,576 scene insts referencing B + 4 damage rects + unsent render(new A=1280x1024,
  // 8,191 insts): A cannot bind (B+A > 8 MiB), op wire + scene + 4 damage > 8 MiB -> force_sync_replace fires
  // synchronous outside(22) and emits DROP in 6,291,700 B packet without encoding missing-image LAYER_RENDER.
  {
    assert(iv_remote_configure(&cfg, ++ep) == IV_OK);
    iv_remote_set_layer_cooldown_for_test(-100.0, -100.0, 98000.0);
    assert(ivr_attach((__bridge void *)parent, 0, 0) == 1);
    int imgB = load_raw_premul_img(1024, 1024);  // 4,194,304 B
    int imgA = load_raw_premul_img(1280, 1024);  // 5,242,880 B (B+A > 8 MiB)
    float rowB[IV_INSTANCE_FLOATS];
    make_img_inst(rowB, imgB);
    custom_present_rows = rowB;
    custom_present_count = 1;
    assert(iv_remote_tick(ivr_now()) == IV_OK);
    assert(iv_host_image_clean_sent(surfaces[@1]->host, (uint32_t)imgB) == 1);
    iv_remote_retire(&last[1], IV_RELEASED);

    float *opA = calloc(8191, IV_INSTANCE_FLOATS * sizeof(float));
    for (int i = 0; i < 8191; ++i) make_img_inst(opA + (size_t)i * IV_INSTANCE_FLOATS, imgA);
    assert(ivr_layer_render(1, 125, 64, 64, 1.0, opA, 8191) == 1);

    float *q12 = calloc(IV_MAX_INSTANCES, IV_INSTANCE_FLOATS * sizeof(float));
    make_img_inst(q12, imgB);
    for (int i = 1; i < IV_MAX_INSTANCES; ++i) {
      q12[(size_t)i * IV_INSTANCE_FLOATS + 2] = 4;
      q12[(size_t)i * IV_INSTANCE_FLOATS + 3] = 4;
      q12[(size_t)i * IV_INSTANCE_FLOATS + 11] = 1;
    }
    custom_present_rows = q12;
    custom_present_count = IV_MAX_INSTANCES;
    outside_log_count = 0;
    frame_pre_present_hook = dirty4_hook;
    ivr_request_surface(1);
    assert(iv_remote_tick(ivr_now()) == IV_OK);
    frame_pre_present_hook = NULL;
    int saw_22 = 0;
    for (int i = 0; i < outside_log_count; ++i)
      if (outside_log[i].kind == 22 && outside_log[i].b == 0) saw_22 = 1;
    assert(saw_22 == 1);
    assert(last_raw_pkt[1].length == 6291700U);
    assert(received[1].op_count == 1);
    assert(unacked_ops.items[0].op.kind == IV_OP_LAYER_DROP && unacked_ops.items[0].op.u.layer_drop.layer == 125U);
    iv_remote_retire(&last[1], IV_RELEASED);

    custom_present_rows = NULL;
    custom_present_count = 0;
    free(opA);
    free(q12);
    ivr_image_free(imgB);
    ivr_image_free(imgA);
    ivr_detach(1);
    iv_remote_set_layer_cooldown_for_test(2000.0, 64000.0, 0.0);
  }
}

static void mac_remote_hit_rects_tests(void) {
  iv_mac_input inp = {0};
  inp.struct_size = sizeof(inp);
  inp.abi_version = IV_WIRE_V1;
  double rect[4] = {20.0, 20.0, 60.0, 40.0};
  double invalid_rect[4] = {0.0, 0.0, 0.0, 0.0};

  // (a) Regular titled host window with a sibling NSView below IVInputView:
  //     w.ignoresMouseEvents stays NO, hits inside go to IVInputView, hits outside fall through to sibling.
  {
    NSWindow *w = [[NSWindow alloc] initWithContentRect:NSMakeRect(0, 0, 200, 100)
                                              styleMask:NSWindowStyleMaskTitled
                                                backing:NSBackingStoreBuffered
                                                  defer:NO];
    w.releasedWhenClosed = NO;
    [w setOpaque:NO];
    [w setIgnoresMouseEvents:NO];
    NSView *content = w.contentView;
    NSView *sibling = [[NSView alloc] initWithFrame:content.bounds];
    [content addSubview:sibling];
    void *viewPtr = NULL;
    assert(iv_mac_attach((__bridge void *)content, &inp, 0, &viewPtr) == IV_OK);
    NSView *ivView = (__bridge NSView *)viewPtr;

    iv_mac_set_hit_rects(viewPtr, rect, 1);
    assert(w.ignoresMouseEvents == NO);
    // content is non-flipped (200x100); logical y_top in [20, 60) -> y_bottom in (40, 80].
    assert([content hitTest:NSMakePoint(50.0, 60.0)] == ivView);
    assert([content hitTest:NSMakePoint(50.0, 90.0)] == sibling);
    assert([content hitTest:NSMakePoint(80.0, 60.0)] == sibling);
    // Even with all-invalid rects (0 clickable regions), regular host window stays clickable.
    iv_mac_set_hit_rects(viewPtr, invalid_rect, 1);
    assert(w.ignoresMouseEvents == NO);
    assert([content hitTest:NSMakePoint(50.0, 60.0)] == sibling);
    // Empty array restores full-surface hit-testing.
    iv_mac_set_hit_rects(viewPtr, NULL, 0);
    assert(w.ignoresMouseEvents == NO);
    assert([content hitTest:NSMakePoint(50.0, 90.0)] == ivView);

    iv_mac_detach(viewPtr);
    [w close];
  }

  // (b) Pure non-opaque borderless window with a visible sibling NSView still keeps w.ignoresMouseEvents == NO.
  {
    NSWindow *w = [[NSWindow alloc] initWithContentRect:NSMakeRect(0, 0, 200, 100)
                                              styleMask:NSWindowStyleMaskBorderless
                                                backing:NSBackingStoreBuffered
                                                  defer:NO];
    w.releasedWhenClosed = NO;
    [w setOpaque:NO];
    [w setIgnoresMouseEvents:NO];
    NSView *content = w.contentView;
    NSView *sibling = [[NSView alloc] initWithFrame:content.bounds];
    [content addSubview:sibling];
    void *viewPtr = NULL;
    assert(iv_mac_attach((__bridge void *)content, &inp, 0, &viewPtr) == IV_OK);
    NSView *ivView = (__bridge NSView *)viewPtr;

    iv_mac_set_hit_rects(viewPtr, invalid_rect, 1);
    assert(w.ignoresMouseEvents == NO);
    assert([content hitTest:NSMakePoint(50.0, 60.0)] == sibling);

    iv_mac_set_hit_rects(viewPtr, rect, 1);
    assert(w.ignoresMouseEvents == NO);
    assert([content hitTest:NSMakePoint(50.0, 60.0)] == ivView);
    assert([content hitTest:NSMakePoint(50.0, 90.0)] == sibling);

    // (c) Hiding the sibling makes the window a pure overlay, so window-level passthrough engages.
    [sibling setHidden:YES];
    iv_mac_set_hit_rects(viewPtr, invalid_rect, 1);
    assert(w.ignoresMouseEvents == YES);

    // Unhiding the sibling restores w.ignoresMouseEvents == NO and drops the saved snapshot.
    [sibling setHidden:NO];
    iv_mac_set_hit_rects(viewPtr, invalid_rect, 1);
    assert(w.ignoresMouseEvents == NO);

    // Host explicitly enabling ignoresMouseEvents after exiting pure overlay mode must not be overwritten.
    [w setIgnoresMouseEvents:YES];
    iv_mac_set_hit_rects(viewPtr, invalid_rect, 1);
    assert(w.ignoresMouseEvents == YES);

    // Restoring NO and hiding the sibling again takes a fresh snapshot and re-engages passthrough.
    [w setIgnoresMouseEvents:NO];
    [sibling setHidden:YES];
    iv_mac_set_hit_rects(viewPtr, invalid_rect, 1);
    assert(w.ignoresMouseEvents == YES);
    [sibling setHidden:NO];
    iv_mac_set_hit_rects(viewPtr, invalid_rect, 1);
    assert(w.ignoresMouseEvents == NO);

    // Empty array restores full-surface hit-testing.
    iv_mac_set_hit_rects(viewPtr, NULL, 0);
    assert(w.ignoresMouseEvents == NO);
    assert([content hitTest:NSMakePoint(50.0, 90.0)] == ivView);

    iv_mac_detach(viewPtr);
    [w close];
  }

  // (d) Pure non-opaque borderless overlay window (only IVInputView inside plain container) toggles ignoresMouseEvents.
  {
    NSWindow *w = [[NSWindow alloc] initWithContentRect:NSMakeRect(0, 0, 200, 100)
                                              styleMask:NSWindowStyleMaskBorderless
                                                backing:NSBackingStoreBuffered
                                                  defer:NO];
    w.releasedWhenClosed = NO;
    [w setOpaque:NO];
    [w setIgnoresMouseEvents:NO];
    NSView *content = w.contentView;
    NSView *container = [[NSView alloc] initWithFrame:content.bounds];
    [content addSubview:container];
    void *viewPtr = NULL;
    assert(iv_mac_attach((__bridge void *)container, &inp, 0, &viewPtr) == IV_OK);

    iv_mac_set_hit_rects(viewPtr, invalid_rect, 1);
    assert(w.ignoresMouseEvents == YES);

    iv_mac_set_hit_rects(viewPtr, NULL, 0);
    assert(w.ignoresMouseEvents == NO);

    iv_mac_detach(viewPtr);
    [w close];
  }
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
    targeted_wake((__bridge void *)parent);
    iv_remote_set_diagnostic(NULL, NULL);
    idle_wake_and_noop_skip((__bridge void *)parent);
    ivr_detach(1);
    layer_render_atlas_and_reasons(parent);
    mesh_draw_guest_tests(parent);
    gpu3d_guest_tests(parent);
    configurable_live_bytes_tests(parent);
    layer_import_guest_tests(parent);
    ops_report_reentrancy_tests(parent);
    drain_drops_reentry_clears_ops(parent);
    op_image_backoff_tests(parent);
    mac_remote_hit_rects_tests();
    puts("delayed receipts, diagnostics, retained images, atlas and byte pressure, AX deltas, layer_render atlas/reasons, mesh_draw guest/parity, gpu3d guest/recovery, configurable live_bytes, layer_import guest, ops report re-entrancy, idle wake and op-image backoff ok");
  }
}
