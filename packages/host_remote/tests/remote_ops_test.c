// Unit tests for the platform-neutral V2 op-stream state machine (remote_ops.c).
// Plain C11: defines its own link-time ivo_host table with a fake clock, captured timers,
// and re-entrant outside hooks.

#include <assert.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if !defined(_WIN32)
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

#ifndef IVO_TEST_FAULT_INJECT
#define IVO_TEST_FAULT_INJECT 1
#endif
#include "../native/remote_ops.h"

// ---- Fake host harness ----

static double fake_now_ms = 1000.0;
static uint64_t fake_epoch = 1;

enum { MAX_SURFACES = 8, MAX_TIMERS = 64, MAX_OUTSIDE = 64, MAX_SCHED = 64 };
static int fake_surface_states[MAX_SURFACES];

typedef struct {
  int which;
  double delay_ms;
  uint64_t gen;
  bool fired;
} fake_timer;

static fake_timer timers[MAX_TIMERS];
static int timer_count = 0;

typedef struct {
  int kind;
  int a;
  int b;
} outside_event;

static outside_event outside_log[MAX_OUTSIDE];
static int outside_count = 0;
static void (*outside_hook)(int kind, int a, int b) = NULL;

static int sched_any_log[MAX_SCHED];
static int sched_any_count = 0;
static int sched_surf_log[MAX_SCHED];
static int sched_surf_count = 0;

static double host_now_ms(void) { return fake_now_ms; }
static uint64_t host_epoch(void) { return fake_epoch; }
static int host_surface_state(int wid) {
  if (wid < 0 || wid >= MAX_SURFACES) return IVO_SURFACE_NONE;
  return fake_surface_states[wid];
}
static void host_arm_timer(int which, double delay_ms, uint64_t gen) {
  assert(timer_count < MAX_TIMERS);
  timers[timer_count].which = which;
  timers[timer_count].delay_ms = delay_ms;
  timers[timer_count].gen = gen;
  timers[timer_count].fired = false;
  ++timer_count;
}
static void host_schedule_any(int wid) {
  if (sched_any_count < MAX_SCHED) sched_any_log[sched_any_count++] = wid;
}
static void host_schedule_surface(int wid) {
  if (sched_surf_count < MAX_SCHED) sched_surf_log[sched_surf_count++] = wid;
}
static void host_outside(int kind, int a, int b) {
  if (outside_count < MAX_OUTSIDE) {
    outside_log[outside_count].kind = kind;
    outside_log[outside_count].a = a;
    outside_log[outside_count].b = b;
    ++outside_count;
  }
  if (outside_hook) outside_hook(kind, a, b);
}

const ivo_host_fns ivo_host = {
    .now_ms = host_now_ms,
    .epoch = host_epoch,
    .surface_state = host_surface_state,
    .arm_timer = host_arm_timer,
    .schedule_any = host_schedule_any,
    .schedule_surface = host_schedule_surface,
    .outside = host_outside,
};

static void reset_harness(uint32_t caps, uint64_t epoch_val) {
  fake_now_ms = 1000.0;
  fake_epoch = epoch_val;
  memset(fake_surface_states, 0, sizeof(fake_surface_states));
  fake_surface_states[1] = IVO_SURFACE_ACTIVE;
  timer_count = 0;
  outside_count = 0;
  outside_hook = NULL;
  sched_any_count = 0;
  sched_surf_count = 0;
  ivo_g.layer_cooldown_base_ms = 2000.0;
  ivo_g.layer_cooldown_max_ms = 64000.0;
  ivo_g.clock_override_ms = 0.0;
  ivo_configure(IV_WIRE_V2, IV_SHADER_LANG_MSL, caps, IV_G3D_CAP_SUPPORTED | IV_G3D_CAP_BGRA8_TARGETS,
                IV_GPU_LIVE_BYTES, true);
  ivo_settle_imports();
  outside_count = 0;
  sched_any_count = 0;
  sched_surf_count = 0;
  timer_count = 0;
}

static void wr32_le(uint8_t *p, uint32_t v) {
  p[0] = (uint8_t)(v & 0xffU);
  p[1] = (uint8_t)((v >> 8) & 0xffU);
  p[2] = (uint8_t)((v >> 16) & 0xffU);
  p[3] = (uint8_t)((v >> 24) & 0xffU);
}
static void wr64_le(uint8_t *p, uint64_t v) {
  wr32_le(p, (uint32_t)(v & 0xffffffffULL));
  wr32_le(p + 4, (uint32_t)(v >> 32));
}

static size_t build_report(uint8_t *buf, uint64_t ep, uint64_t inst, uint64_t ops, uint64_t lost,
                           uint32_t flags, uint64_t fail_total, uint32_t count,
                           const uint32_t *reasons, const uint32_t *seqs, const uint32_t *layers,
                           const uint32_t *auxs) {
  memset(buf, 0, IV_REPORT_HEADER_BYTES + (size_t)count * IV_REPORT_RECORD_BYTES);
  wr32_le(buf + 0, IV_REPORT_V3);
  wr32_le(buf + 4, count);
  wr32_le(buf + 8, flags);
  wr32_le(buf + 12, IV_G3D_CAP_SUPPORTED | IV_G3D_CAP_BGRA8_TARGETS);
  wr64_le(buf + 16, ep);
  wr64_le(buf + 24, inst);
  wr64_le(buf + 32, ops);
  wr64_le(buf + 40, lost);
  wr64_le(buf + 48, fail_total);
  for (uint32_t i = 0; i < count; ++i) {
    uint8_t *r = buf + IV_REPORT_HEADER_BYTES + (size_t)i * IV_REPORT_RECORD_BYTES;
    wr32_le(r + 0, reasons ? reasons[i] : 0U);
    wr32_le(r + 4, seqs ? seqs[i] : 0U);
    wr32_le(r + 8, layers ? layers[i] : 0U);
    wr32_le(r + 12, auxs ? auxs[i] : 0U);
  }
  return IV_REPORT_HEADER_BYTES + (size_t)count * IV_REPORT_RECORD_BYTES;
}

static void send_report(uint64_t ep, uint64_t inst, uint64_t ops, uint64_t lost,
                        uint32_t flags, uint64_t fail_total, uint32_t count,
                        const uint32_t *reasons, const uint32_t *seqs, const uint32_t *layers,
                        const uint32_t *auxs) {
  uint8_t buf[IV_REPORT_HEADER_BYTES + 16 * IV_REPORT_RECORD_BYTES];
  assert(count <= 16);
  size_t len = build_report(buf, ep, inst, ops, lost, flags, fail_total, count, reasons, seqs, layers, auxs);
  ivo_report(buf, len);
}

static void fire_timer_at(int idx) {
  assert(idx >= 0 && idx < timer_count);
  assert(!timers[idx].fired);
  timers[idx].fired = true;
  ivo_timer(timers[idx].which, timers[idx].gen);
}

static const uint32_t ALL_CAPS = IV_CAP_SHADER | IV_CAP_LAYER | IV_CAP_MESH | IV_CAP_GPU3D | IV_CAP_IMPORT;

// ---- Test cases ----

// Reads ivo_g.next_op_seq, ivo_g.acked_op_seq, ivo_g.dev_instance, and outside_count before first configure.
static void test_pre_configure_reports(void) {
  ivo_report(NULL, 0);
  uint8_t bad[8] = {1, 2, 3, 4, 5, 6, 7, 8};
  ivo_report(bad, sizeof(bad));
  send_report(999, 1, 0, 0, 0, 0, 0, NULL, NULL, NULL, NULL);
  assert(ivo_g.next_op_seq == 0);
  assert(ivo_g.acked_op_seq == 0);
  assert(ivo_g.dev_instance == 0);
  assert(outside_count == 0);
}

// Reads ivo_g.unacked_ops.count for DROP deduplication across all resource types.
static void test_drop_dedup(void) {
  reset_harness(ALL_CAPS, 1);
  const char *src = "fragment float4 f() { return float4(1); }";
  assert(ivo_shader_create(1, 1, src, (int)strlen(src)) == 1);
  ivo_shader_destroy(1);
  size_t c1 = ivo_g.unacked_ops.count;
  assert(c1 == 2);
  // Duplicate PROGRAM_DROP is deduplicated when no newer PROGRAM intervenes.
  iv_op pdrop = {.kind = IV_OP_PROGRAM_DROP, .u.program_drop = {.id = 1}};
  assert(ivo_queue_op(&pdrop, NULL));
  assert(ivo_g.unacked_ops.count == c1);

  // LAYER_DROP deduplication and barrier by shader_run.
  assert(ivo_shader_create(1, 2, src, (int)strlen(src)) == 1);
  assert(ivo_shader_run(1, 2, 10, 16, 16, NULL, 0, NULL, 0, 0) == 1);
  ivo_layer_destroy(1, 10);
  size_t c2 = ivo_g.unacked_ops.count;
  iv_op ldrop = {.kind = IV_OP_LAYER_DROP, .u.layer_drop = {.layer = 10}};
  assert(ivo_queue_op(&ldrop, NULL));
  assert(ivo_g.unacked_ops.count == c2);
  assert(ivo_shader_run(1, 2, 10, 16, 16, NULL, 0, NULL, 0, 0) == 1);
  ivo_layer_destroy(1, 10);
  assert(ivo_g.unacked_ops.count == c2 + 2);

  // G3D_BUFFER_DROP, G3D_SAMPLER_DROP, G3D_PIPELINE_DROP, and G3D_RESET deduplication.
  uint8_t bdata[16] = {1, 2, 3, 4};
  assert(ivo_gpu3d_buffer_create(1, 5, 0, bdata, 16) == 1);
  ivo_gpu3d_buffer_destroy(1, 5);
  size_t cb = ivo_g.unacked_ops.count;
  iv_op bdrop = {.kind = IV_OP_G3D_BUFFER_DROP, .u.g3d_buffer_drop = {.id = 5}};
  assert(ivo_queue_op(&bdrop, NULL));
  assert(ivo_g.unacked_ops.count == cb);

  assert(ivo_gpu3d_sampler_create(1, 6, 0, 0, 0, 0, 0) == 1);
  ivo_gpu3d_sampler_destroy(1, 6);
  size_t cs = ivo_g.unacked_ops.count;
  iv_op sdrop = {.kind = IV_OP_G3D_SAMPLER_DROP, .u.g3d_sampler_drop = {.id = 6}};
  assert(ivo_queue_op(&sdrop, NULL));
  assert(ivo_g.unacked_ops.count == cs);

  uint8_t pdesc[8] = {1, 2, 3, 4, 5, 6, 7, 8};
  assert(ivo_gpu3d_pipeline_create(1, 7, pdesc, 8) == 1);
  ivo_gpu3d_pipeline_destroy(1, 7);
  size_t cp = ivo_g.unacked_ops.count;
  iv_op pidrop = {.kind = IV_OP_G3D_PIPELINE_DROP, .u.g3d_pipeline_drop = {.id = 7}};
  assert(ivo_queue_op(&pidrop, NULL));
  assert(ivo_g.unacked_ops.count == cp);

  ivo_gpu3d_reset(1);
  size_t cr = ivo_g.unacked_ops.count;
  ivo_gpu3d_reset(1);
  assert(ivo_g.unacked_ops.count == cr);
}

// Reads ivo_g.unacked_ops.count, ivo_g.unacked_op_bytes, and ivo_g.unacked_g3d_upload_bytes at all 3 caps.
static void test_queue_limits(void) {
  reset_harness(ALL_CAPS, 1);
  const char *src = "fragment float4 f() { return float4(1); }";
  assert(ivo_shader_create(1, 1, src, (int)strlen(src)) == 1);
  // 1) IVO_MAX_UNACKED_OPS
  while (ivo_g.unacked_ops.count < IVO_MAX_UNACKED_OPS) {
    assert(ivo_shader_run(1, 1, 10, 16, 16, NULL, 0, NULL, 0, 0) == 1);
  }
  assert(ivo_shader_run(1, 1, 10, 16, 16, NULL, 0, NULL, 0, 0) == 0);
  // Drop bypasses IVO_MAX_UNACKED_OPS.
  ivo_layer_destroy(1, 10);
  assert(ivo_g.unacked_ops.count == IVO_MAX_UNACKED_OPS + 1);

  // 2) IVO_MAX_QUEUED_G3D_UPLOAD_BYTES (12 MiB)
  reset_harness(ALL_CAPS, 2);
  uint8_t *big = (uint8_t *)calloc(1, 1024U * 1024U);
  assert(big != NULL);
  int added = 0;
  for (int id = 1; id <= 15; ++id) {
    int ok = ivo_gpu3d_buffer_create(1, id, 0, big, 1024 * 1024);
    if (ok) ++added;
    else break;
  }
  assert(added == 11);  // 11 * (1 MiB + 4*28) <= 12 MiB; 12th exceeds 12 MiB
  assert(ivo_g.unacked_g3d_upload_bytes <= IVO_MAX_QUEUED_G3D_UPLOAD_BYTES);
  assert(ivo_gpu3d_buffer_create(1, 99, 0, big, 1024 * 1024) == 0);

  // 3) IVO_MAX_QUEUED_OP_BYTES (16 MiB) using large layer_render ops
  // (800 instances * IV_INSTANCE_FLOATS * 4 + 32 header = 204,832 bytes each):
  // 81 * 204,832 = 16,591,392 <= 16,777,216; 82nd (16,796,224) is rejected.
  reset_harness(ALL_CAPS, 3);
  float *inst = (float *)calloc(800, IV_INSTANCE_FLOATS * sizeof(float));
  assert(inst != NULL);
  const size_t op800_bytes = 32U + 800U * IV_INSTANCE_FLOATS * 4U;
  assert(op800_bytes == 204832U);
  for (int i = 0; i < 81; ++i) {
    assert(ivo_layer_render_begin(20, 16, 16, 1.0, inst, 800));
    assert(ivo_layer_render_admit(20, 16, 16));
    ivo_blob *blob = NULL;
    assert(ivo_layer_render_copy(inst, 800, &blob));
    assert(ivo_layer_render_commit(1, 20, 16, 16, 1.0, 1, 800, blob) == 1);
    assert(ivo_g.unacked_op_bytes == (size_t)(i + 1) * op800_bytes);
  }
  assert(ivo_g.unacked_ops.count == 81U);
  {
    ivo_blob *blob = NULL;
    assert(ivo_layer_render_copy(inst, 800, &blob));
    assert(ivo_layer_render_commit(1, 20, 16, 16, 1.0, 1, 800, blob) == 0);
    assert(ivo_g.unacked_ops.count == 81U);
    assert(ivo_g.unacked_op_bytes == 81U * op800_bytes);
  }
  // Fill remaining 185,824 bytes to hit IVO_MAX_QUEUED_OP_BYTES (16,777,216) exactly:
  // 725 instances -> 32 + 725 * 256 = 185,632 bytes; then 172-byte shader -> 20 + 172 = 192 bytes.
  {
    ivo_blob *blob = NULL;
    assert(ivo_layer_render_copy(inst, 725, &blob));
    assert(ivo_layer_render_commit(1, 20, 16, 16, 1.0, 1, 725, blob) == 1);
    assert(ivo_g.unacked_op_bytes == 81U * op800_bytes + 185632U);
    char exact_src[173];
    memset(exact_src, ' ', 172);
    memcpy(exact_src, "fragment float4 f() { return float4(1); }", 41);
    exact_src[172] = '\0';
    assert(ivo_shader_create(1, 1, exact_src, 172) == 1);
    assert(ivo_g.unacked_op_bytes == (size_t)IVO_MAX_QUEUED_OP_BYTES);
    // One more non-drop op of any size must be rejected without changing the byte ledger.
    assert(ivo_shader_run(1, 1, 20, 16, 16, NULL, 0, NULL, 0, 0) == 0);
    assert(ivo_g.unacked_op_bytes == (size_t)IVO_MAX_QUEUED_OP_BYTES);
  }
  free(inst);
  free(big);
}

// Reads ivo_g.acked_op_seq, ivo_g.unacked_ops.count, ivo_g.unacked_op_bytes, and ivo_g.unacked_g3d_upload_bytes.
static void test_report_ack_and_prune(void) {
  reset_harness(ALL_CAPS, 1);
  const char *src = "fragment float4 f() { return float4(1); }";
  assert(ivo_shader_create(1, 1, src, (int)strlen(src)) == 1);
  uint8_t b[32] = {0};
  assert(ivo_gpu3d_buffer_create(1, 2, 0, b, 32) == 1);
  assert(ivo_g.unacked_ops.count == 2);
  assert(ivo_g.unacked_op_bytes > 0 && ivo_g.unacked_g3d_upload_bytes > 0);
  send_report(1, 10, 1, 0, 0, 0, 0, NULL, NULL, NULL, NULL);
  assert(ivo_g.acked_op_seq == 1);
  assert(ivo_g.unacked_ops.count == 1);
  assert(ivo_g.unacked_g3d_upload_bytes > 0);
  send_report(1, 10, 2, 0, 0, 0, 0, NULL, NULL, NULL, NULL);
  assert(ivo_g.acked_op_seq == 2);
  assert(ivo_g.unacked_ops.count == 0);
  assert(ivo_g.unacked_op_bytes == 0);
  assert(ivo_g.unacked_g3d_upload_bytes == 0);
}

// Reads ivo_g.dev_instance, ivo_g.stream_gen, ivo_g.unacked_ops.items, and outside_log on device restart.
static void test_device_restart_instance_and_ops_gt_next(void) {
  reset_harness(ALL_CAPS, 1);
  const char *s1 = "fragment float4 f1() { return float4(1); }";
  const char *s2 = "fragment float4 f2() { return float4(1); }";
  assert(ivo_shader_create(1, 5, s1, (int)strlen(s1)) == 1);
  assert(ivo_shader_create(1, 2, s2, (int)strlen(s2)) == 1);
  send_report(1, 100, 2, 0, 0, 0, 0, NULL, NULL, NULL, NULL);
  assert(ivo_g.dev_instance == 100 && ivo_g.unacked_ops.count == 0);
  uint64_t g0 = ivo_g.stream_gen;

  // Instance change after acked_op_seq > 0 triggers restart and re-queues programs sorted by ID.
  outside_count = 0;
  send_report(1, 101, 0, 0, 0, 0, 0, NULL, NULL, NULL, NULL);
  assert(ivo_g.dev_instance == 101);
  assert(ivo_g.stream_gen == g0 + 1);
  assert(ivo_g.unacked_ops.count == 2);
  assert(ivo_g.unacked_ops.items[0].op.u.program.id == 2);
  assert(ivo_g.unacked_ops.items[1].op.u.program.id == 5);
  assert(outside_count == 1 && outside_log[0].kind == 22);

  // ops > next_op_seq also triggers device restart.
  uint64_t g1 = ivo_g.stream_gen;
  outside_count = 0;
  send_report(1, 101, 999, 0, 0, 0, 0, NULL, NULL, NULL, NULL);
  assert(ivo_g.stream_gen == g1 + 1);
  assert(outside_count == 1 && outside_log[0].kind == 22);

  // Explicit ivo_restart() must evaluate had_gpu BEFORE clearing unacked_ops:
  // with only an unacked G3D_RESET op (no programs/layers/3D tables), restart still emits outside(22).
  reset_harness(ALL_CAPS, 2);
  ivo_gpu3d_reset(1);
  assert(ivo_g.unacked_ops.count == 1 && ivo_g.shader_programs.count == 0 && ivo_g.layers_sent.count == 0);
  outside_count = 0;
  ivo_restart();
  assert(outside_count == 1 && outside_log[0].kind == 22);
}

// Re-entrancy state for test_report_reentrancy_and_overflow.
static int overflow_inject_count = 0;
static void overflow_hook(int kind, int a, int b) {
  (void)a;
  (void)b;
  if (kind == 28 && overflow_inject_count > 0) {
    int n = overflow_inject_count;
    overflow_inject_count = 0;
    for (int i = 0; i < n; ++i) {
      send_report(fake_epoch, 200, 1, 0, 0, 0, 0, NULL, NULL, NULL, NULL);
    }
  }
}

// Reads ivo_g.queued_ops_reports.count, ivo_g.ops_report_overflow, and outside_log on re-entrant overflow.
static void test_report_reentrancy_and_overflow(void) {
  reset_harness(ALL_CAPS, 1);
  int req1 = ivo_layer_import(1, 10, 50, 16, 16, 0);
  int req2 = ivo_layer_import(1, 11, 51, 16, 16, 0);
  assert(req1 > 0 && req2 > req1);
  // Ack seq 1 -> settles req1 -> outside(28) injects 65 valid reports (64 queued + 1 overflow).
  overflow_inject_count = IVO_MAX_QUEUED_OPS_REPORTS + 1;
  outside_hook = overflow_hook;
  send_report(1, 200, 1, 0, 0, 0, 0, NULL, NULL, NULL, NULL);
  outside_hook = NULL;
  assert(!ivo_g.in_ops_report);
  assert(ivo_g.queued_ops_reports.count == 0);
  assert(!ivo_g.ops_report_overflow);
  // req1 succeeded (1), req2 failed (0) due to overflow, and outside(22) reset was emitted.
  bool saw_req1_ok = false, saw_req2_fail = false, saw_reset = false;
  for (int i = 0; i < outside_count; ++i) {
    if (outside_log[i].kind == 28 && outside_log[i].a == req1 && outside_log[i].b == 1) saw_req1_ok = true;
    if (outside_log[i].kind == 28 && outside_log[i].a == req2 && outside_log[i].b == 0) saw_req2_fail = true;
    if (outside_log[i].kind == 22) saw_reset = true;
  }
  assert(saw_req1_ok && saw_req2_fail && saw_reset);
}

// Reads ivo_owed_timer_delay_ms(), ivo_owed(1), timers, and ivo_owed_timer_stale_fires().
static void test_owed_timer_backoff_and_stale(void) {
  reset_harness(ALL_CAPS, 1);
  for (int i = 1; i <= 6; ++i) {
    char src[64];
    int n = snprintf(src, sizeof(src), "fragment float4 f%d() { return float4(1); }", i);
    assert(ivo_shader_create(1, i, src, n) == 1);
  }
  ivo_present_batch batch;
  ivo_fill(&batch);
  assert(batch.op_count == 4);
  ivo_sent(&batch, batch.op_count, 1);
  assert(ivo_owed(1));
  assert(timer_count == 1 && timers[0].which == IVO_TIMER_OWED && timers[0].delay_ms == 100.0);

  uint32_t expected[] = {200, 400, 800, 1600, 3200, 6400, 6400};
  for (size_t i = 0; i < sizeof(expected) / sizeof(expected[0]); ++i) {
    int tid = timer_count - 1;
    fire_timer_at(tid);
    assert(ivo_owed_timer_delay_ms() == expected[i]);
  }
  // Ack 4 ops -> next fire resets backoff to 100 ms.
  send_report(1, 300, 4, 0, 0, 0, 0, NULL, NULL, NULL, NULL);
  fire_timer_at(timer_count - 1);
  assert(ivo_owed_timer_delay_ms() == 100U);

  // Stale fire across restart.
  int stale_id = timer_count - 1;
  uint64_t stale_before = ivo_owed_timer_stale_fires();
  fake_epoch = 2;
  ivo_restart();
  fire_timer_at(stale_id);
  assert(ivo_owed_timer_stale_fires() == stale_before + 1);
}

// Reads sched_surf_log, ivo_owed(wid), and ivo_g.owed_timer_armed for multi-surface, pause/resume, and detach.
static void test_owed_two_surfaces_pause_detach(void) {
  reset_harness(ALL_CAPS, 1);
  fake_surface_states[1] = IVO_SURFACE_ACTIVE;
  fake_surface_states[2] = IVO_SURFACE_ACTIVE;
  for (int i = 1; i <= 6; ++i) {
    char src[64];
    int n = snprintf(src, sizeof(src), "fragment float4 f%d() { return float4(1); }", i);
    assert(ivo_shader_create(1, i, src, n) == 1);
  }
  // Mark surface 2 owed first, then surface 1 owed -> ascending order schedules 1 then 2.
  ivo_present_batch b2;
  ivo_fill(&b2);
  ivo_sent(&b2, b2.op_count, 2);
  ivo_present_batch b1;
  ivo_fill(&b1);
  ivo_sent(&b1, b1.op_count, 1);
  assert(ivo_owed(1) && ivo_owed(2));

  sched_surf_count = 0;
  fire_timer_at(timer_count - 1);
  assert(sched_surf_count == 2 && sched_surf_log[0] == 1 && sched_surf_log[1] == 2);

  // Pause both surfaces: timer fire disarms without re-arming; resuming re-arms.
  fake_surface_states[1] = IVO_SURFACE_PAUSED;
  fake_surface_states[2] = IVO_SURFACE_PAUSED;
  int t_before = timer_count;
  fire_timer_at(timer_count - 1);
  assert(timer_count == t_before);
  assert(!ivo_g.owed_timer_armed);

  fake_surface_states[1] = IVO_SURFACE_ACTIVE;
  assert(ivo_owed(1));
  ivo_resume_owed();
  assert(ivo_g.owed_timer_armed && timer_count == t_before + 1);

  // Detach surface 1 and re-attach same wid: wid 1 is no longer owed.
  ivo_surface_detached(1);
  assert(!ivo_owed(1));
  fake_surface_states[1] = IVO_SURFACE_ACTIVE;
  assert(!ivo_owed(1));

  // With empty unacked_ops and an active owed surface, ivo_resume_owed() must NOT arm the owed timer.
  send_report(1, 300, ivo_g.next_op_seq, 0, 0, 0, 0, NULL, NULL, NULL, NULL);
  assert(ivo_g.unacked_ops.count == 0);
  fake_surface_states[2] = IVO_SURFACE_ACTIVE;
  assert(ivo_owed(2));
  ivo_g.owed_timer_armed = false;
  int t_empty = timer_count;
  ivo_resume_owed();
  assert(!ivo_g.owed_timer_armed && timer_count == t_empty);
}

// Reads ivo_g.reset_cooldown_ms, ivo_g.reset_pending_tail, outside_log, and timers on reset cooldown & delayed reset.
static void test_reset_cooldown_tail_and_delayed(void) {
  reset_harness(ALL_CAPS, 1);
  ivo_g.layer_cooldown_base_ms = 500.0;
  ivo_g.layer_cooldown_max_ms = 2000.0;
  ivo_g.reset_cooldown_ms = 500.0;

  // Immediate reset starts [1000, 1500) cooldown.
  ivo_request_reset(0.0);
  assert(outside_count == 1 && outside_log[0].kind == 22);
  assert(ivo_g.reset_cooldown_until_ms == 1500.0);
  assert(timer_count == 1 && timers[0].which == IVO_TIMER_RESET);

  // Second request during cooldown sets pending tail without emitting immediately.
  ivo_request_reset(0.0);
  assert(outside_count == 1 && ivo_g.reset_pending_tail);

  // Firing reset timer at 1500 emits tail and doubles cooldown to 1000 ms.
  fake_now_ms = 1500.0;
  fire_timer_at(0);
  assert(outside_count == 2 && outside_log[1].kind == 22);
  assert(!ivo_g.reset_pending_tail && ivo_g.reset_cooldown_ms == 1000.0);

  // Delayed per-layer reset after cooldown expires.
  fake_now_ms = 5000.0;
  ivo_tick();
  const char *src = "fragment float4 f() { return float4(1); }";
  assert(ivo_shader_create(1, 1, src, (int)strlen(src)) == 1);
  assert(ivo_shader_run(1, 1, 30, 16, 16, NULL, 0, NULL, 0, 0) == 1);
  uint32_t r[1] = {IV_OP_FAIL_LAYER_PENDING}, s[1] = {(uint32_t)ivo_g.next_op_seq}, l[1] = {30};
  send_report(1, 400, ivo_g.next_op_seq, 0, 0, 1, 1, r, s, l, NULL);
  assert(ivo_is_layer_blocked(30));
  int rt = timer_count - 1;
  assert(timers[rt].which == IVO_TIMER_RESET);
  int oc = outside_count;
  fake_now_ms += timers[rt].delay_ms + 1.0;
  fire_timer_at(rt);
  assert(!ivo_is_layer_blocked(30));
  assert(outside_count == oc + 1 && outside_log[oc].kind == 22);
}

// Reads ivo_blocked_layer.until_ms (effective block duration) and ivo_is_layer_blocked across repeated failures and quiet-window reset.
static void test_layer_block_doubling_and_cap(void) {
  reset_harness(ALL_CAPS, 1);
  ivo_g.layer_cooldown_base_ms = 500.0;
  ivo_g.layer_cooldown_max_ms = 2000.0;
  ivo_g.reset_cooldown_ms = 500.0;
  const char *src = "fragment float4 f() { return float4(1); }";
  assert(ivo_shader_create(1, 1, src, (int)strlen(src)) == 1);

  double expected_block[] = {500.0, 1000.0, 2000.0, 2000.0};
  for (size_t i = 0; i < 4; ++i) {
    assert(ivo_shader_run(1, 1, 40, 16, 16, NULL, 0, NULL, 0, 0) == 1);
    uint32_t r[1] = {IV_OP_FAIL_LAYER_PENDING}, s[1] = {(uint32_t)ivo_g.next_op_seq}, l[1] = {40};
    double t0 = fake_now_ms;
    send_report(1, 500, ivo_g.next_op_seq, 0, 0, (uint64_t)(i + 1), 1, r, s, l, NULL);
    ivo_blocked_layer *b = ivo_blocked_find(&ivo_g.blocked_layers, 40);
    assert(b != NULL);
    assert(b->until_ms == t0 + expected_block[i]);
    // Advance just past block expiry (less than 2 * cooldown so it keeps doubling).
    fake_now_ms = b->until_ms + 1.0;
    assert(!ivo_is_layer_blocked(40));
  }
  // Quiet window >= 2 * cooldown_ms (4000 ms) resets cooldown back to base (500 ms).
  fake_now_ms += 5000.0;
  assert(ivo_shader_run(1, 1, 40, 16, 16, NULL, 0, NULL, 0, 0) == 1);
  uint32_t r[1] = {IV_OP_FAIL_LAYER_PENDING}, s[1] = {(uint32_t)ivo_g.next_op_seq}, l[1] = {40};
  double t_quiet = fake_now_ms;
  send_report(1, 500, ivo_g.next_op_seq, 0, 0, 5, 1, r, s, l, NULL);
  ivo_blocked_layer *b = ivo_blocked_find(&ivo_g.blocked_layers, 40);
  assert(b != NULL && b->until_ms == t_quiet + 500.0);
}

// Reads ivo_shrink return values, batch.ops[0], batch.blobs[0], batch.op_count, unacked_ops, sent_op_seq, and owed.
static void test_hol_drop_threshold(void) {
  reset_harness(ALL_CAPS, 1);
  float inst[IV_INSTANCE_FLOATS];
  memset(inst, 0, sizeof(inst));
  assert(ivo_layer_render_begin(60, 16, 16, 1.0, inst, 1));
  assert(ivo_layer_render_admit(60, 16, 16));
  ivo_blob *blob = NULL;
  assert(ivo_layer_render_copy(inst, 1, &blob));
  assert(ivo_layer_render_commit(1, 60, 16, 16, 1.0, 1, 1, blob) == 1);

  ivo_present_batch batch;
  ivo_fill(&batch);
  assert(batch.op_count == 1 && batch.ops[0].kind == IV_OP_LAYER_RENDER && batch.blobs[0] != NULL);
  size_t wire_b = ivo_g.unacked_ops.items[0].wire_bytes;
  // Choose instance count just below the 168 + damage*16 + inst*(IV_INSTANCE_FLOATS*4) + wire_b > IV_MAX_BYTES threshold.
  uint32_t below_inst = (uint32_t)((IV_MAX_BYTES - 168U - wire_b) / (IV_INSTANCE_FLOATS * 4U));
  assert(168U + (size_t)below_inst * IV_INSTANCE_FLOATS * 4U + wire_b <= IV_MAX_BYTES);
  int sr1 = ivo_shrink(&batch, 1U, 0, below_inst);
  assert(sr1 == IVO_SHRINK_HALVE && batch.op_count == 1U);
  assert(ivo_g.unacked_ops.items[0].op.kind == IV_OP_LAYER_RENDER);  // not dropped below threshold
  ivo_fill_end(&batch);

  // One more instance pushes over IV_MAX_BYTES -> multi-op frame_op_count must still halve without HoL drop,
  // and frame_op_count == 1 replaces HoL with LAYER_DROP in place.
  ivo_fill(&batch);
  uint32_t over_inst = below_inst + 1U;
  assert(168U + (size_t)over_inst * IV_INSTANCE_FLOATS * 4U + wire_b > IV_MAX_BYTES);
  assert(ivo_shrink(&batch, 4U, 0, over_inst) == IVO_SHRINK_HALVE && batch.op_count == 1U);
  assert(ivo_g.unacked_ops.items[0].op.kind == IV_OP_LAYER_RENDER);
  int sr2 = ivo_shrink(&batch, 1U, 0, over_inst);
  assert(sr2 == IVO_SHRINK_REPLACED && batch.op_count == 1U);
  assert(batch.ops[0].kind == IV_OP_LAYER_DROP && batch.ops[0].u.layer_drop.layer == 60);
  assert(batch.blobs[0] == NULL);
  assert(ivo_g.unacked_ops.items[0].op.kind == IV_OP_LAYER_DROP);
  assert(ivo_is_layer_blocked(60));
  // Host's frame_op_count is authoritative: even while batch.op_count is still 1, frame_op_count == 0 -> NO_OPS,
  // and ivo_sent(&batch, 0, 1) leaves sent_op_seq unchanged and marks surface 1 owed.
  assert(ivo_shrink(&batch, 0U, 0, over_inst) == IVO_SHRINK_NO_OPS);
  assert(ivo_g.sent_op_seq == 0U);
  ivo_sent(&batch, 0U, 1);
  assert(ivo_g.sent_op_seq == 0U);
  assert(ivo_owed(1));
}

// Reads ivo_g.imports_pending.count, outside_log, and ivo_layer_import return value for settle & mute.
static void test_import_settle_and_mute(void) {
  reset_harness(ALL_CAPS, 1);
  int req1 = ivo_layer_import(1, 100, 70, 16, 16, 0);
  int req2 = ivo_layer_import(1, 101, 71, 16, 16, 0);
  assert(req1 > 0 && req2 > req1);
  assert(ivo_g.imports_pending.count == 2);
  // Destroy layer 71 mutes req2 but keeps it in imports_pending until ack.
  ivo_layer_destroy(1, 71);
  assert(ivo_g.imports_pending.count == 2 && ivo_g.imports_pending.items[1].muted);
  // Ack all -> only req1 fires outside(28, req1, 1); muted req2 emits nothing.
  outside_count = 0;
  send_report(1, 600, ivo_g.next_op_seq, 0, 0, 0, 0, NULL, NULL, NULL, NULL);
  assert(ivo_g.imports_pending.count == 0);
  assert(outside_count == 1 && outside_log[0].kind == 28 && outside_log[0].a == req1 && outside_log[0].b == 1);
}

// Re-entrancy state for test_outside_reentrancy.
static int reenter_mode = 0;
static void reenter_cb(int kind, int a, int b) {
  (void)a;
  (void)b;
  if (reenter_mode == 1 && kind == 22) {
    reenter_mode = 2;
    assert(ivo_shader_run(1, 1, 80, 16, 16, NULL, 0, NULL, 0, 0) == 1);
    ivo_layer_destroy(1, 81);
  } else if (reenter_mode == 10 && kind == 27) {
    reenter_mode = 11;
    fake_epoch += 1;
    ivo_restart();
  }
}

// Reads ivo_g.unacked_ops.count, ivo_g.stream_gen, outside_log, and reenter_mode across re-entrant outside callbacks.
static void test_outside_reentrancy(void) {
  reset_harness(ALL_CAPS, 1);
  const char *src = "fragment float4 f() { return float4(1); }";
  assert(ivo_shader_create(1, 1, src, (int)strlen(src)) == 1);
  assert(ivo_shader_run(1, 1, 81, 16, 16, NULL, 0, NULL, 0, 0) == 1);
  send_report(1, 700, ivo_g.next_op_seq, 0, 0, 0, 0, NULL, NULL, NULL, NULL);

  reenter_mode = 1;
  outside_hook = reenter_cb;
  ivo_request_reset(0.0);
  outside_hook = NULL;
  assert(reenter_mode == 2);
  assert(ivo_g.unacked_ops.count == 2);  // shader_run(80) + layer_drop(81)

  // Re-entrant restart inside outside(27) stops report processing via stream_gen check:
  // with two failed layers in one report, only the first outside(27) is delivered.
  send_report(1, 700, ivo_g.next_op_seq, 0, 0, 0, 0, NULL, NULL, NULL, NULL);
  assert(ivo_shader_run(1, 1, 82, 16, 16, NULL, 0, NULL, 0, 0) == 1);
  uint32_t seq82 = (uint32_t)ivo_g.next_op_seq;
  assert(ivo_shader_run(1, 1, 83, 16, 16, NULL, 0, NULL, 0, 0) == 1);
  uint32_t seq83 = (uint32_t)ivo_g.next_op_seq;
  uint64_t g_before = ivo_g.stream_gen;
  outside_count = 0;
  reenter_mode = 10;
  outside_hook = reenter_cb;
  uint32_t r[2] = {IV_OP_FAIL_LAYER_BUDGET, IV_OP_FAIL_LAYER_BUDGET};
  uint32_t s[2] = {seq82, seq83};
  uint32_t l[2] = {82, 83};
  send_report(1, 700, ivo_g.next_op_seq, 0, 0, 2, 2, r, s, l, NULL);
  outside_hook = NULL;
  assert(reenter_mode == 11 && ivo_g.stream_gen == g_before + 1);
  int count27 = 0;
  for (int i = 0; i < outside_count; ++i) {
    if (outside_log[i].kind == 27) ++count27;
  }
  assert(count27 == 1);
}

// Reads ivo_g3d_buffer.shadow->data and queue counters when ivo_gpu3d_buffer_update fails to enqueue.
static void test_g3d_buffer_update_failure_preserves_shadow(void) {
  reset_harness(ALL_CAPS, 1);
  uint8_t init_data[32];
  for (int i = 0; i < 32; ++i) init_data[i] = (uint8_t)(0x10 + i);
  assert(ivo_gpu3d_buffer_create(1, 10, 0, init_data, 32) == 1);
  send_report(1, 800, ivo_g.next_op_seq, 0, 0, 0, 0, NULL, NULL, NULL, NULL);

  // Fail the next recoverable allocation inside ivo_gpu3d_buffer_update.
  uint8_t patch[4] = {0xaa, 0xbb, 0xcc, 0xdd};
  size_t q_before = ivo_g.unacked_ops.count;
  uint64_t seq_before = ivo_g.next_op_seq;
  size_t ob_before = ivo_g.unacked_op_bytes;
  size_t ub_before = ivo_g.unacked_g3d_upload_bytes;
  size_t lb_before = ivo_g.g3d_live_buffer_bytes;

  ivo_test_fail_recoverable_after(0);
  assert(ivo_gpu3d_buffer_update(1, 10, 4, patch, 4) == 0);
  ivo_test_fail_recoverable_after(-1);

  assert(ivo_g.unacked_ops.count == q_before);
  assert(ivo_g.next_op_seq == seq_before);
  assert(ivo_g.unacked_op_bytes == ob_before);
  assert(ivo_g.unacked_g3d_upload_bytes == ub_before);
  assert(ivo_g.g3d_live_buffer_bytes == lb_before);
  ivo_g3d_buffer *buf = ivo_g3d_buffer_find(&ivo_g.g3d_buffers, 10);
  assert(buf != NULL && buf->shadow != NULL);
  assert(memcmp(buf->shadow->data, init_data, 32) == 0);

  // Also fail allocation 1 (chunk blob inside g3d_enqueue_buffer_chunks after next_shadow succeeds):
  // original shadow and all byte ledgers must remain untouched until enqueue succeeds.
  ivo_test_fail_recoverable_after(1);
  assert(ivo_gpu3d_buffer_update(1, 10, 4, patch, 4) == 0);
  ivo_test_fail_recoverable_after(-1);
  assert(ivo_g.unacked_ops.count == q_before);
  assert(ivo_g.next_op_seq == seq_before);
  assert(ivo_g.unacked_op_bytes == ob_before);
  assert(ivo_g.unacked_g3d_upload_bytes == ub_before);
  assert(ivo_g.g3d_live_buffer_bytes == lb_before);
  buf = ivo_g3d_buffer_find(&ivo_g.g3d_buffers, 10);
  assert(buf != NULL && buf->shadow != NULL);
  assert(memcmp(buf->shadow->data, init_data, 32) == 0);

  // Retry succeeds and updates shadow.
  assert(ivo_gpu3d_buffer_update(1, 10, 4, patch, 4) == 1);
  buf = ivo_g3d_buffer_find(&ivo_g.g3d_buffers, 10);
  assert(buf->shadow->data[4] == 0xaa && buf->shadow->data[0] == 0x10);
}

// Reads queue count, next_op_seq, unacked_op_bytes, unacked_g3d_upload_bytes, g3d_live_buffer_bytes, and shadow
// when the second chunk allocation of a multi-chunk 3D buffer create fails.
static void test_g3d_multichunk_second_chunk_alloc_failure(void) {
  reset_harness(ALL_CAPS, 1);
  // Seed buffer 11 with a small initial shadow so we verify replacement failure preserves original shadow too.
  uint8_t orig[32];
  for (int i = 0; i < 32; ++i) orig[i] = (uint8_t)(0x20 + i);
  assert(ivo_gpu3d_buffer_create(1, 11, 0, orig, 32) == 1);
  send_report(1, 850, ivo_g.next_op_seq, 0, 0, 0, 0, NULL, NULL, NULL, NULL);

  size_t len = (size_t)IV_G3D_CHUNK_MAX + 128U;  // 2 chunks (<= 1 MiB so shadow is also allocated)
  uint8_t *big = (uint8_t *)malloc(len);
  assert(big != NULL);
  memset(big, 0x77, len);

  size_t q_before = ivo_g.unacked_ops.count;
  uint64_t seq_before = ivo_g.next_op_seq;
  size_t ob_before = ivo_g.unacked_op_bytes;
  size_t ub_before = ivo_g.unacked_g3d_upload_bytes;
  size_t lb_before = ivo_g.g3d_live_buffer_bytes;

  // Allocation order in ivo_gpu3d_buffer_create: 0 = shadow copy, 1 = chunk 0, 2 = chunk 1 -> fail at 2.
  ivo_test_fail_recoverable_after(2);
  assert(ivo_gpu3d_buffer_create(1, 11, 0, big, (int)len) == 0);
  ivo_test_fail_recoverable_after(-1);

  assert(ivo_g.unacked_ops.count == q_before);
  assert(ivo_g.next_op_seq == seq_before);
  assert(ivo_g.unacked_op_bytes == ob_before);
  assert(ivo_g.unacked_g3d_upload_bytes == ub_before);
  assert(ivo_g.g3d_live_buffer_bytes == lb_before);
  ivo_g3d_buffer *buf = ivo_g3d_buffer_find(&ivo_g.g3d_buffers, 11);
  assert(buf != NULL && buf->total_length == 32 && buf->shadow != NULL);
  assert(memcmp(buf->shadow->data, orig, 32) == 0);

  // Next call retries and succeeds cleanly.
  assert(ivo_gpu3d_buffer_create(1, 11, 0, big, (int)len) == 1);
  assert(ivo_g.unacked_ops.count == q_before + 2);
  assert(ivo_g.next_op_seq == seq_before + 2);
  assert(ivo_g.g3d_live_buffer_bytes == len);
  free(big);

  // Also exercise pipeline create so blob reference balance is checked on that path too.
  uint8_t pipe_desc[16] = {1, 2, 3, 4};
  assert(ivo_gpu3d_pipeline_create(1, 5, pipe_desc, (int)sizeof(pipe_desc)) == 1);
}

// Reads items and cap of all 16 core tables after ivo_configure switches back to IV_WIRE_V1.
static void test_configure_frees_table_storage(void) {
  reset_harness(ALL_CAPS, 1);
  const char *src = "fragment float4 f() { return float4(1); }";
  assert(ivo_shader_create(1, 1, src, (int)strlen(src)) == 1);
  assert(ivo_shader_run(1, 1, 10, 16, 16, NULL, 0, NULL, 0, 0) == 1);
  uint8_t bdata[16] = {1, 2, 3, 4};
  assert(ivo_gpu3d_buffer_create(1, 2, 0, bdata, 16) == 1);
  assert(ivo_gpu3d_sampler_create(1, 3, 0, 0, 0, 0, 0) == 1);
  uint8_t pdesc[8] = {1, 2, 3, 4, 5, 6, 7, 8};
  assert(ivo_gpu3d_pipeline_create(1, 4, pdesc, 8) == 1);
  uint8_t pass_bytes[108];
  memset(pass_bytes, 0, sizeof(pass_bytes));
  wr32_le(pass_bytes + 0, 1U);            // has_clear_color
  wr32_le(pass_bytes + 16, 0x3f800000U);  // clear_a = 1.0f
  wr32_le(pass_bytes + 20, 1U);           // has_clear_depth
  wr32_le(pass_bytes + 24, 0x3f800000U);  // clear_depth = 1.0f
  wr32_le(pass_bytes + 36, 16U);          // vp_w
  wr32_le(pass_bytes + 40, 16U);          // vp_h
  wr32_le(pass_bytes + 44, 1U);           // n_draws = 1
  wr32_le(pass_bytes + 48, 4U);           // pipe_id = 4
  wr32_le(pass_bytes + 52, 1U);           // n_vb = 1
  wr32_le(pass_bytes + 56, 2U);           // vb_id = 2
  wr32_le(pass_bytes + 68, 3U);           // vertex_count = 3
  wr32_le(pass_bytes + 76, 1U);           // instance_count = 1
  assert(ivo_gpu3d_pass_run(1, 11, 16, 16, IV_G3D_TARGET_DEPTH | IV_G3D_TARGET_MIPMAPS, pass_bytes,
                            (int)sizeof(pass_bytes)) == 1);
  assert(ivo_layer_import(1, 100, 12, 16, 16, 0) > 0);
  ivo_u32_set_add(&ivo_g.failed_programs, 99U);
  ivo_u32_set_add(&ivo_g.g3d_failed_buffers, 99U);
  ivo_u32_set_add(&ivo_g.g3d_failed_samplers, 99U);
  ivo_u32_set_add(&ivo_g.g3d_failed_pipelines, 99U);
  uint32_t r[1] = {IV_OP_FAIL_LAYER_PENDING}, s[1] = {2U}, l[1] = {10U};
  send_report(1, 950, 2U, 0, 0, 1, 1, r, s, l, NULL);
  ivo_present_batch batch;
  ivo_fill(&batch);
  ivo_sent(&batch, 0U, 1);
  assert(ivo_g.shader_programs.cap > 0 && ivo_g.enqueued_programs.cap > 0 && ivo_g.failed_programs.cap > 0 &&
         ivo_g.layers_sent.cap > 0 && ivo_g.blocked_layers.cap > 0 && ivo_g.g3d_buffers.cap > 0 &&
         ivo_g.g3d_samplers.cap > 0 && ivo_g.g3d_pipelines.cap > 0 && ivo_g.g3d_failed_buffers.cap > 0 &&
         ivo_g.g3d_failed_samplers.cap > 0 && ivo_g.g3d_failed_pipelines.cap > 0 &&
         ivo_g.g3d_layer_rt_bytes.cap > 0 && ivo_g.g3d_layer_special_target.cap > 0 &&
         ivo_g.unacked_ops.cap > 0 && ivo_g.imports_pending.cap > 0 && ivo_g.owed_surfaces.cap > 0);

  ivo_configure(IV_WIRE_V1, IV_SHADER_LANG_MSL, 0U, 0U, IV_GPU_LIVE_BYTES, true);
  assert(ivo_g.shader_programs.cap == 0 && ivo_g.shader_programs.items == NULL);
  assert(ivo_g.enqueued_programs.cap == 0 && ivo_g.enqueued_programs.items == NULL);
  assert(ivo_g.failed_programs.cap == 0 && ivo_g.failed_programs.items == NULL);
  assert(ivo_g.layers_sent.cap == 0 && ivo_g.layers_sent.items == NULL);
  assert(ivo_g.blocked_layers.cap == 0 && ivo_g.blocked_layers.items == NULL);
  assert(ivo_g.g3d_buffers.cap == 0 && ivo_g.g3d_buffers.items == NULL);
  assert(ivo_g.g3d_samplers.cap == 0 && ivo_g.g3d_samplers.items == NULL);
  assert(ivo_g.g3d_pipelines.cap == 0 && ivo_g.g3d_pipelines.items == NULL);
  assert(ivo_g.g3d_failed_buffers.cap == 0 && ivo_g.g3d_failed_buffers.items == NULL);
  assert(ivo_g.g3d_failed_samplers.cap == 0 && ivo_g.g3d_failed_samplers.items == NULL);
  assert(ivo_g.g3d_failed_pipelines.cap == 0 && ivo_g.g3d_failed_pipelines.items == NULL);
  assert(ivo_g.g3d_layer_rt_bytes.cap == 0 && ivo_g.g3d_layer_rt_bytes.items == NULL);
  assert(ivo_g.g3d_layer_special_target.cap == 0 && ivo_g.g3d_layer_special_target.items == NULL);
  assert(ivo_g.unacked_ops.cap == 0 && ivo_g.unacked_ops.items == NULL);
  assert(ivo_g.imports_pending.cap == 0 && ivo_g.imports_pending.items == NULL);
  assert(ivo_g.owed_surfaces.cap == 0 && ivo_g.owed_surfaces.items == NULL);
}

// Reads ivo_g.unacked_ops.items[*].op.u.program.lang across create, restart replay, and shader_run re-enqueue
// for both IV_SHADER_LANG_HLSL and IV_SHADER_LANG_MSL.
static void test_shader_lang_all_three_program_paths(void) {
  const uint32_t langs[2] = {IV_SHADER_LANG_HLSL, IV_SHADER_LANG_MSL};
  const char *src = "float4 invar_frag(float2 uv) { return float4(uv, 0, 1); }";
  for (int li = 0; li < 2; ++li) {
    uint32_t lang = langs[li];
    reset_harness(ALL_CAPS, (uint64_t)(li + 1));
    ivo_configure(IV_WIRE_V2, lang, ALL_CAPS, IV_G3D_CAP_SUPPORTED | IV_G3D_CAP_BGRA8_TARGETS, IV_GPU_LIVE_BYTES,
                  true);
    ivo_settle_imports();

    // Path 1: ivo_shader_create
    assert(ivo_shader_create(1, 7, src, (int)strlen(src)) == 1);
    assert(ivo_g.unacked_ops.count == 1U);
    assert(ivo_g.unacked_ops.items[0].op.kind == IV_OP_PROGRAM);
    assert(ivo_g.unacked_ops.items[0].op.u.program.lang == lang);

    // Path 2: device restart replay
    send_report(fake_epoch, 100 + (uint64_t)li, ivo_g.next_op_seq, 0, 0, 0, 0, NULL, NULL, NULL, NULL);
    assert(ivo_g.unacked_ops.count == 0U);
    ivo_restart();
    assert(ivo_g.unacked_ops.count == 1U);
    assert(ivo_g.unacked_ops.items[0].op.kind == IV_OP_PROGRAM);
    assert(ivo_g.unacked_ops.items[0].op.u.program.lang == lang);

    // Path 3: ivo_shader_run re-enqueues a program that is in shader_programs but not yet in enqueued_programs
    send_report(fake_epoch, 100 + (uint64_t)li, ivo_g.next_op_seq, 0, 0, 0, 0, NULL, NULL, NULL, NULL);
    assert(ivo_g.unacked_ops.count == 0U);
    ivo_u32_set_remove(&ivo_g.enqueued_programs, 7U);
    assert(ivo_shader_run(1, 7, 10, 16, 16, NULL, 0, NULL, 0, 0) == 1);
    assert(ivo_g.unacked_ops.count == 2U);
    assert(ivo_g.unacked_ops.items[0].op.kind == IV_OP_PROGRAM);
    assert(ivo_g.unacked_ops.items[0].op.u.program.lang == lang);
    assert(ivo_g.unacked_ops.items[1].op.kind == IV_OP_SHADER_RUN);
  }
}

// Reads ivo_owed_timer_inflight(), ivo_owed_timer_stale_fires(), ivo_owed_timer_fires(), ivo_g.owed_timer_armed,
// ivo_g.owed_timer_gen, sched_any_count, and sched_surf_count across ivo_timer_cancelled().
static void test_timer_cancelled_owed_inflight(void) {
  reset_harness(ALL_CAPS, 1);
  uint32_t base_inflight = ivo_owed_timer_inflight();
  // Enqueue 5 shader programs so a single present hits IV_MAX_COMPILE_PER_PACKET (4) and owes surface 1.
  for (int i = 1; i <= 5; ++i) {
    char src[64];
    snprintf(src, sizeof(src), "float4 f%d(float2 uv) { return float4(uv, 0, 1); }", i);
    assert(ivo_shader_create(1, i, src, (int)strlen(src)) == 1);
  }
  ivo_present_batch b = {0};
  ivo_fill(&b);
  assert(b.op_count == 4U);
  ivo_sent(&b, 4U, 1);
  assert(ivo_g.owed_timer_armed);
  assert(ivo_owed_timer_inflight() == base_inflight + 1U);
  uint64_t gen_before = ivo_g.owed_timer_gen;
  uint64_t fires_before = ivo_owed_timer_fires();
  uint64_t stale_before = ivo_owed_timer_stale_fires();

  // Cancelling a reset timer is a no-op on owed inflight.
  ivo_timer_cancelled(IVO_TIMER_RESET);
  assert(ivo_owed_timer_inflight() == base_inflight + 1U);

  // Simulate host replacing an armed OWED slot when a second arm occurs after restart.
  ivo_restart();
  // Restart clears owed_timer_armed and bumps owed_timer_gen without decrementing inflight.
  assert(!ivo_g.owed_timer_armed);
  assert(ivo_owed_timer_inflight() == base_inflight + 1U);
  // Present again on surface 1 to arm the new generation while the old slot is still in flight.
  ivo_present_batch b2 = {0};
  ivo_fill(&b2);
  assert(b2.op_count == 4U);
  ivo_sent(&b2, 4U, 1);
  assert(ivo_g.owed_timer_armed);
  assert(ivo_owed_timer_inflight() == base_inflight + 2U);
  uint64_t new_gen = ivo_g.owed_timer_gen;
  assert(new_gen == gen_before + 2U);

  int sa_before = sched_any_count, ss_before = sched_surf_count;
  // Host cancels the replaced old slot: inflight drops by 1, new gen and owed_timer_armed stay intact.
  ivo_timer_cancelled(IVO_TIMER_OWED);
  assert(ivo_owed_timer_inflight() == base_inflight + 1U);
  assert(ivo_g.owed_timer_armed);
  assert(ivo_g.owed_timer_gen == new_gen);
  assert(ivo_owed_timer_stale_fires() == stale_before);
  assert(ivo_owed_timer_fires() == fires_before);
  assert(sched_any_count == sa_before && sched_surf_count == ss_before);

  // Clear owed need (ack all replayed ops) and deliver the new generation: inflight drops by 1, armed clears.
  send_report(fake_epoch, 2, ivo_g.next_op_seq, 0, 0, 0, 0, NULL, NULL, NULL, NULL);
  assert(ivo_g.unacked_ops.count == 0U);
  ivo_timer(IVO_TIMER_OWED, new_gen);
  assert(ivo_owed_timer_inflight() == base_inflight);
  assert(!ivo_g.owed_timer_armed);

  // Drain any prior inflight with a bounded loop, then verify calling at 0 does not underflow.
  for (uint32_t i = 0; i < base_inflight; ++i) ivo_timer_cancelled(IVO_TIMER_OWED);
  assert(ivo_owed_timer_inflight() == 0U);
  ivo_timer_cancelled(IVO_TIMER_OWED);
  assert(ivo_owed_timer_inflight() == 0U);
}

// Reads ivo_utf8_valid() return value across RFC 3629 valid and invalid byte sequences.
static void test_utf8_valid(void) {
  assert(ivo_utf8_valid("", 0));
  assert(ivo_utf8_valid(NULL, 0));
  assert(!ivo_utf8_valid(NULL, 1));

  // Valid: ASCII, C0 controls, C1 (U+0080..U+009F), 2/3/4-byte boundaries, BOM, noncharacters.
  const char c0[2] = {0x01, 0x1F};
  assert(ivo_utf8_valid(c0, sizeof(c0)));
  assert(ivo_utf8_valid("\x7F", 1));
  assert(ivo_utf8_valid("\xC2\x80", 2));              // U+0080 (C1 start)
  assert(ivo_utf8_valid("\xC2\x9F", 2));              // U+009F (C1 end)
  assert(ivo_utf8_valid("\xDF\xBF", 2));              // U+07FF
  assert(ivo_utf8_valid("\xE0\xA0\x80", 3));          // U+0800
  assert(ivo_utf8_valid("\xED\x9F\xBF", 3));          // U+D7FF (before surrogates)
  assert(ivo_utf8_valid("\xEE\x80\x80", 3));          // U+E000 (after surrogates)
  assert(ivo_utf8_valid("\xEF\xBB\xBF", 3));          // U+FEFF (BOM)
  assert(ivo_utf8_valid("\xEF\xB7\x90", 3));          // U+FDD0 (noncharacter)
  assert(ivo_utf8_valid("\xEF\xBF\xBE", 3));          // U+FFFE (noncharacter)
  assert(ivo_utf8_valid("\xEF\xBF\xBF", 3));          // U+FFFF (noncharacter)
  assert(ivo_utf8_valid("\xF0\x90\x80\x80", 4));      // U+10000
  assert(ivo_utf8_valid("\xF4\x8F\xBF\xBF", 4));      // U+10FFFF (max Unicode scalar)

  // Invalid: lone/misplaced continuations, overlongs, surrogates, > U+10FFFF, truncated, 5/6-byte leads.
  assert(!ivo_utf8_valid("\x80", 1));
  assert(!ivo_utf8_valid("\xA9", 1));
  assert(!ivo_utf8_valid("a\xA9", 2));
  assert(!ivo_utf8_valid("\xBF", 1));
  assert(!ivo_utf8_valid("\xC0\x80", 2));             // overlong NUL
  assert(!ivo_utf8_valid("\xC1\xBF", 2));             // overlong ASCII
  assert(!ivo_utf8_valid("\xE0\x9F\xBF", 3));         // overlong 3-byte
  assert(!ivo_utf8_valid("\xED\xA0\x80", 3));         // U+D800 surrogate
  assert(!ivo_utf8_valid("\xED\xBF\xBF", 3));         // U+DFFF surrogate
  assert(!ivo_utf8_valid("\xED\xA0\x80\xED\xB0\x80", 6));  // CESU-8 surrogate pair
  assert(!ivo_utf8_valid("\xF0\x8F\xBF\xBF", 4));     // overlong 4-byte
  assert(!ivo_utf8_valid("\xF4\x90\x80\x80", 4));     // U+110000 (> max)
  assert(!ivo_utf8_valid("\xF5\x80\x80\x80", 4));     // invalid 4-byte lead
  assert(!ivo_utf8_valid("\xF8\x88\x80\x80\x80", 5)); // 5-byte lead
  assert(!ivo_utf8_valid("\xFC\x84\x80\x80\x80\x80", 6));  // 6-byte lead
  assert(!ivo_utf8_valid("\xC2", 1));                 // truncated 2-byte
  assert(!ivo_utf8_valid("\xE2\x82", 2));             // truncated 3-byte
  assert(!ivo_utf8_valid("\xF0\x9F\x98", 3));         // truncated 4-byte
  assert(!ivo_utf8_valid("\xE1\x80" "A", 3));         // misplaced continuation

  // Max shader source length (IV_MAX_SHADER_SOURCE, 256 KiB): clean and truncated tail.
  unsigned char *big = (unsigned char *)malloc(IV_MAX_SHADER_SOURCE);
  assert(big != NULL);
  memset(big, 'a', IV_MAX_SHADER_SOURCE);
  assert(ivo_utf8_valid((const char *)big, IV_MAX_SHADER_SOURCE));
  big[IV_MAX_SHADER_SOURCE - 4] = 0xF0U;
  big[IV_MAX_SHADER_SOURCE - 3] = 0x9FU;
  big[IV_MAX_SHADER_SOURCE - 2] = 0x98U;
  big[IV_MAX_SHADER_SOURCE - 1] = 0x80U;
  assert(ivo_utf8_valid((const char *)big, IV_MAX_SHADER_SOURCE));
  big[IV_MAX_SHADER_SOURCE - 1] = 0xC2U;
  assert(!ivo_utf8_valid((const char *)big, IV_MAX_SHADER_SOURCE));
  free(big);
}

// Reads ivo_test_live_blobs() after tearing down state via ivo_configure.
static void assert_no_leaked_blobs(void) {
  ivo_configure(IV_WIRE_V2, IV_SHADER_LANG_MSL, 0U, 0U, IV_GPU_LIVE_BYTES, true);
  assert(ivo_test_live_blobs() == 0U);
}

#if !defined(_WIN32)
static void abort_on_outside_hook(int kind, int a, int b) {
  (void)kind;
  (void)a;
  (void)b;
  _exit(3);
}
#endif

// Reads child exit signal (SIGABRT, not exit 3 from outside) when a bookkeeping allocation fails on a notifying report path.
static void test_bookkeeping_alloc_failure_aborts(void) {
#if !defined(_WIN32)
  reset_harness(ALL_CAPS, 1);
  assert(ivo_layer_import(1, 500, 90, 16, 16, 0) > 0);
  fflush(stdout);
  fflush(stderr);
  pid_t pid = fork();
  assert(pid >= 0);
  if (pid == 0) {
    // In child: arm an outside hook that exits 3 if reached, then fail the first bookkeeping
    // allocation inside report_one (fresh allocation for the acked prefix, independent of table capacity).
    outside_hook = abort_on_outside_hook;
    ivo_test_fail_bookkeeping_after(0);
    send_report(1, 900, ivo_g.next_op_seq, 0, 0, 0, 0, NULL, NULL, NULL, NULL);
    _exit(0);  // must not reach here
  }
  int status = 0;
  assert(waitpid(pid, &status, 0) == pid);
  assert(WIFSIGNALED(status) && WTERMSIG(status) == SIGABRT);
#else
  puts("remote_ops_test: bookkeeping abort test skipped on Windows (no fork)");
#endif
}

int main(void) {
  test_pre_configure_reports();
  assert_no_leaked_blobs();
  test_bookkeeping_alloc_failure_aborts();
  assert_no_leaked_blobs();
  test_drop_dedup();
  assert_no_leaked_blobs();
  test_queue_limits();
  assert_no_leaked_blobs();
  test_report_ack_and_prune();
  assert_no_leaked_blobs();
  test_device_restart_instance_and_ops_gt_next();
  assert_no_leaked_blobs();
  test_report_reentrancy_and_overflow();
  assert_no_leaked_blobs();
  test_owed_timer_backoff_and_stale();
  assert_no_leaked_blobs();
  test_owed_two_surfaces_pause_detach();
  assert_no_leaked_blobs();
  test_reset_cooldown_tail_and_delayed();
  assert_no_leaked_blobs();
  test_layer_block_doubling_and_cap();
  assert_no_leaked_blobs();
  test_hol_drop_threshold();
  assert_no_leaked_blobs();
  test_import_settle_and_mute();
  assert_no_leaked_blobs();
  test_outside_reentrancy();
  assert_no_leaked_blobs();
  test_g3d_buffer_update_failure_preserves_shadow();
  assert_no_leaked_blobs();
  test_g3d_multichunk_second_chunk_alloc_failure();
  assert_no_leaked_blobs();
  test_configure_frees_table_storage();
  assert_no_leaked_blobs();
  test_shader_lang_all_three_program_paths();
  assert_no_leaked_blobs();
  test_timer_cancelled_owed_inflight();
  assert_no_leaked_blobs();
  test_utf8_valid();
  assert_no_leaked_blobs();
  puts("remote_ops_test ok");
  return 0;
}
