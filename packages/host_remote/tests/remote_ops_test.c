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
#include "../../host/native/gpu3d_exec.h"
#include "../native/remote_ops.h"

// ---- Fake host harness ----

static double fake_now_ms = 1000.0;
static void trace_int(uint64_t v);
static uint64_t fake_epoch = 1;
// What the device says it can do in 3D, from the start and in every report.
static uint32_t fake_g3d_caps = IV_G3D_CAP_SUPPORTED | IV_G3D_CAP_BGRA8_TARGETS;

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
  trace_int((uint64_t)which << 32 | (uint32_t)delay_ms);
  timers[timer_count].which = which;
  timers[timer_count].delay_ms = delay_ms;
  timers[timer_count].gen = gen;
  timers[timer_count].fired = false;
  ++timer_count;
}
static int host_next_surface(int after) {
  for (int i = after + 1; i < MAX_SURFACES; ++i) {
    if (fake_surface_states[i] != IVO_SURFACE_NONE) return i;
  }
  return 0;
}
// A frame asked for, as the hosts keep it: until the surface ticks, however long it is paused before that.
static bool fake_pending[MAX_SURFACES];
static void host_schedule_any(int wid) {
  trace_int(1000U + (uint64_t)wid);
  if (sched_any_count < MAX_SCHED) sched_any_log[sched_any_count++] = wid;
  // (any one, rather one that can tick)
  for (int i = 1; wid <= 0 && i < MAX_SURFACES; ++i) {
    if (fake_surface_states[i] == IVO_SURFACE_ACTIVE) wid = i;
  }
  if (wid > 0 && wid < MAX_SURFACES) fake_pending[wid] = true;
}
static void host_schedule_surface(int wid) {
  trace_int(2000U + (uint64_t)wid);
  if (sched_surf_count < MAX_SCHED) sched_surf_log[sched_surf_count++] = wid;
  if (wid > 0 && wid < MAX_SURFACES) fake_pending[wid] = true;
}
static void host_outside(int kind, int a, int b) {
  trace_int((uint64_t)kind << 40 | (uint64_t)(uint32_t)a << 20 | (uint32_t)b);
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
    .next_surface = host_next_surface,
    .arm_timer = host_arm_timer,
    .schedule_any = host_schedule_any,
    .schedule_surface = host_schedule_surface,
    .outside = host_outside,
};

static void reset_harness(uint32_t caps, uint64_t epoch_val) {
  fake_now_ms = 1000.0;
  fake_epoch = epoch_val;
  memset(fake_surface_states, 0, sizeof(fake_surface_states));
  memset(fake_pending, 0, sizeof(fake_pending));
  fake_surface_states[1] = IVO_SURFACE_ACTIVE;
  timer_count = 0;
  outside_count = 0;
  outside_hook = NULL;
  sched_any_count = 0;
  sched_surf_count = 0;
  ivo_g.layer_cooldown_base_ms = 2000.0;
  ivo_g.layer_cooldown_max_ms = 64000.0;
  ivo_g.clock_override_ms = 0.0;
  ivo_configure(IV_WIRE_V2, IV_SHADER_LANG_MSL, caps, fake_g3d_caps, IV_GPU_LIVE_BYTES, true);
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
  wr32_le(buf + 12, fake_g3d_caps);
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
  assert(ivo_resume_owed(1));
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
  assert(ivo_resume_owed(2) && !ivo_resume_owed(1));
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

// Reads items and cap of all 17 core tables after ivo_configure switches back to IV_WIRE_V1.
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
  ivo_u32_set_add(&ivo_g.g3d_late, 99U);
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
         ivo_g.g3d_failed_samplers.cap > 0 && ivo_g.g3d_failed_pipelines.cap > 0 && ivo_g.g3d_late.cap > 0 &&
         ivo_g.g3d_layer_rt_bytes.cap > 0 && ivo_g.g3d_layer_special_target.cap > 0 &&
         ivo_g.unacked_ops.cap > 0 && ivo_g.imports_pending.cap > 0 && ivo_g.owed_surfaces.cap > 0);

  ivo_configure(IV_WIRE_V1, IV_SHADER_LANG_MSL, 0U, 0U, IV_GPU_LIVE_BYTES, true);
  assert(ivo_g.shader_programs.cap == 0 && ivo_g.shader_programs.items == NULL);
  assert(ivo_g.enqueued_programs.cap == 0 && ivo_g.enqueued_programs.items == NULL);
  assert(ivo_g.g3d_late.cap == 0 && ivo_g.g3d_late.items == NULL);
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

  // Cut short by the length alone: the bytes after `len` would complete each sequence, so a validator that
  // reads past `len` accepts them. One per lead class: each has its own bounds check.
  assert(!ivo_utf8_valid("\xC2\x80", 1));
  assert(!ivo_utf8_valid("\xDF\xBF", 1));
  assert(!ivo_utf8_valid("\xE0\xA0\x80", 2));
  assert(!ivo_utf8_valid("\xE1\x80\x80", 2));
  assert(!ivo_utf8_valid("\xEE\x80\x80", 2));
  assert(!ivo_utf8_valid("\xED\x9F\xBF", 2));
  assert(!ivo_utf8_valid("\xF0\x90\x80\x80", 3));
  assert(!ivo_utf8_valid("\xF1\x80\x80\x80", 3));
  assert(!ivo_utf8_valid("\xF4\x8F\xBF\xBF", 3));

  // Max shader source length (IV_MAX_SHADER_SOURCE, 256 KiB): clean, a 4-byte sequence at the tail, then
  // one whose last byte is not a continuation.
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
  // Truncated at the very end of the allocation: a 2-byte lead as the last byte, then a 3-byte and a 4-byte
  // sequence each missing its last byte.
  memset(big + IV_MAX_SHADER_SOURCE - 4, 'a', 4);
  big[IV_MAX_SHADER_SOURCE - 1] = 0xC2U;
  assert(!ivo_utf8_valid((const char *)big, IV_MAX_SHADER_SOURCE));
  big[IV_MAX_SHADER_SOURCE - 2] = 0xE2U;
  big[IV_MAX_SHADER_SOURCE - 1] = 0x82U;
  assert(!ivo_utf8_valid((const char *)big, IV_MAX_SHADER_SOURCE));
  big[IV_MAX_SHADER_SOURCE - 3] = 0xF0U;
  big[IV_MAX_SHADER_SOURCE - 2] = 0x9FU;
  big[IV_MAX_SHADER_SOURCE - 1] = 0x98U;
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

// Reads ivo_shader_run() return value and ivo_g.failed_programs across stale/current COMPILE,
// PROGRAM_LIMIT, PROGRAM_MISSING, destroy, device-restart replay, and lazy re-enqueue paths.
static void test_program_failure_settle(void) {
  const char *bad_src = "bad !";
  const char *good_src = "float4 invar_frag(float2 uv) { return float4(uv,0,1); }";
  const char *good_src2 = "float4 invar_frag2(float2 uv) { return float4(1,uv.x,0,1); }";

  // 1. Single report acking seq 2 with COMPILE failure only for stale seq 1 -> run succeeds.
  reset_harness(IV_CAP_SHADER | IV_CAP_LAYER, 10);
  assert(ivo_shader_create(1, 13, bad_src, (int)strlen(bad_src)) == 1);
  assert(ivo_shader_create(1, 13, good_src, (int)strlen(good_src)) == 1);
  assert(ivo_g.next_op_seq == 2U);
  {
    uint32_t reasons[1] = {IV_OP_FAIL_COMPILE};
    uint32_t seqs[1] = {1U};
    uint32_t auxs[1] = {13U};
    send_report(10, 901, 2U, 0, 0, 1U, 1U, reasons, seqs, NULL, auxs);
  }
  assert(ivo_g.acked_op_seq == 2U && ivo_g.unacked_ops.count == 0U);
  assert(!ivo_u32_set_has(&ivo_g.failed_programs, 13U));
  assert(ivo_shader_run(1, 13, 2, 8, 8, NULL, 0, NULL, 0, 0) == 1);

  // 2. Two separate reports: ack 1 with COMPILE(seq 1) while seq 2 is already queued, then ack 2 clean -> run succeeds.
  reset_harness(IV_CAP_SHADER | IV_CAP_LAYER, 11);
  assert(ivo_shader_create(1, 13, bad_src, (int)strlen(bad_src)) == 1);
  assert(ivo_shader_create(1, 13, good_src, (int)strlen(good_src)) == 1);
  {
    uint32_t reasons[1] = {IV_OP_FAIL_COMPILE};
    uint32_t seqs[1] = {1U};
    uint32_t auxs[1] = {13U};
    send_report(11, 902, 1U, 0, 0, 1U, 1U, reasons, seqs, NULL, auxs);
  }
  assert(!ivo_u32_set_has(&ivo_g.failed_programs, 13U));
  send_report(11, 902, 2U, 0, 0, 1U, 0U, NULL, NULL, NULL, NULL);
  assert(!ivo_u32_set_has(&ivo_g.failed_programs, 13U));
  assert(ivo_shader_run(1, 13, 2, 8, 8, NULL, 0, NULL, 0, 0) == 1);

  // 3. Latest definition itself fails (COMPILE on seq 2) -> run rejected.
  reset_harness(IV_CAP_SHADER | IV_CAP_LAYER, 12);
  assert(ivo_shader_create(1, 13, bad_src, (int)strlen(bad_src)) == 1);
  assert(ivo_shader_create(1, 13, good_src, (int)strlen(good_src)) == 1);
  {
    uint32_t reasons[1] = {IV_OP_FAIL_COMPILE};
    uint32_t seqs[1] = {2U};
    uint32_t auxs[1] = {13U};
    send_report(12, 903, 2U, 0, 0, 1U, 1U, reasons, seqs, NULL, auxs);
  }
  assert(ivo_u32_set_has(&ivo_g.failed_programs, 13U));
  assert(ivo_shader_run(1, 13, 2, 8, 8, NULL, 0, NULL, 0, 0) == 0);

  // 4. Both versions fail (COMPILE on seq 1 and seq 2) -> run rejected.
  reset_harness(IV_CAP_SHADER | IV_CAP_LAYER, 13);
  assert(ivo_shader_create(1, 13, bad_src, (int)strlen(bad_src)) == 1);
  assert(ivo_shader_create(1, 13, good_src, (int)strlen(good_src)) == 1);
  {
    uint32_t reasons[2] = {IV_OP_FAIL_COMPILE, IV_OP_FAIL_COMPILE};
    uint32_t seqs[2] = {1U, 2U};
    uint32_t auxs[2] = {13U, 13U};
    send_report(13, 904, 2U, 0, 0, 2U, 2U, reasons, seqs, NULL, auxs);
  }
  assert(ivo_u32_set_has(&ivo_g.failed_programs, 13U));
  assert(ivo_shader_run(1, 13, 2, 8, 8, NULL, 0, NULL, 0, 0) == 0);

  // 5. PROGRAM_MISSING before redefinition (ignored) vs after redefinition (rejected).
  reset_harness(IV_CAP_SHADER | IV_CAP_LAYER, 14);
  assert(ivo_shader_create(1, 13, bad_src, (int)strlen(bad_src)) == 1);   // seq 1
  assert(ivo_shader_run(1, 13, 2, 8, 8, NULL, 0, NULL, 0, 0) == 1);      // seq 2 (before redef)
  assert(ivo_shader_create(1, 13, good_src, (int)strlen(good_src)) == 1); // seq 3 (redef)
  {
    uint32_t reasons[1] = {IV_OP_FAIL_PROGRAM_MISSING};
    uint32_t seqs[1] = {2U};
    uint32_t auxs[1] = {13U};
    send_report(14, 905, 3U, 0, 0, 1U, 1U, reasons, seqs, NULL, auxs);
  }
  assert(!ivo_u32_set_has(&ivo_g.failed_programs, 13U));
  assert(ivo_shader_run(1, 13, 2, 8, 8, NULL, 0, NULL, 0, 0) == 1);      // seq 4 (after redef)
  {
    uint32_t reasons[1] = {IV_OP_FAIL_PROGRAM_MISSING};
    uint32_t seqs[1] = {4U};
    uint32_t auxs[1] = {13U};
    send_report(14, 905, 4U, 0, 0, 2U, 1U, reasons, seqs, NULL, auxs);
  }
  assert(ivo_u32_set_has(&ivo_g.failed_programs, 13U));
  assert(ivo_shader_run(1, 13, 2, 8, 8, NULL, 0, NULL, 0, 0) == 0);

  // 6. Late failure record after ivo_shader_destroy leaves no failed_programs entry;
  //    destroy followed by immediate reuse with the same id ignores stale seq 1 across PROGRAM_DROP.
  reset_harness(IV_CAP_SHADER | IV_CAP_LAYER, 15);
  assert(ivo_shader_create(1, 13, bad_src, (int)strlen(bad_src)) == 1);  // seq 1
  ivo_shader_destroy(13);                                                // seq 2 (PROGRAM_DROP)
  {
    uint32_t reasons[1] = {IV_OP_FAIL_COMPILE};
    uint32_t seqs[1] = {1U};
    uint32_t auxs[1] = {13U};
    send_report(15, 906, 2U, 0, 0, 1U, 1U, reasons, seqs, NULL, auxs);
  }
  assert(!ivo_u32_set_has(&ivo_g.failed_programs, 13U));
  assert(ivo_g.failed_programs.count == 0U);

  reset_harness(IV_CAP_SHADER | IV_CAP_LAYER, 150);
  assert(ivo_shader_create(1, 13, bad_src, (int)strlen(bad_src)) == 1);   // seq 1
  ivo_shader_destroy(13);                                                 // seq 2 (PROGRAM_DROP)
  assert(ivo_shader_create(1, 13, good_src, (int)strlen(good_src)) == 1); // seq 3
  {
    uint32_t reasons[1] = {IV_OP_FAIL_COMPILE};
    uint32_t seqs[1] = {1U};
    uint32_t auxs[1] = {13U};
    send_report(150, 9060, 3U, 0, 0, 1U, 1U, reasons, seqs, NULL, auxs);
  }
  assert(!ivo_u32_set_has(&ivo_g.failed_programs, 13U));
  assert(ivo_shader_run(1, 13, 2, 8, 8, NULL, 0, NULL, 0, 0) == 1);

  // 7. Device restart replay in ascending id order updates def_seq from pre-restart values;
  //    assert mirrored def_seq matches queued PROGRAM op seq before delivering failure.
  reset_harness(IV_CAP_SHADER | IV_CAP_LAYER, 16);
  assert(ivo_shader_create(1, 13, good_src, (int)strlen(good_src)) == 1);   // seq 1 (id 13)
  assert(ivo_shader_create(1, 12, good_src2, (int)strlen(good_src2)) == 1); // seq 2 (id 12)
  send_report(16, 907, 2U, 0, 0, 0U, 0U, NULL, NULL, NULL, NULL);
  // Restart (new instance 908) replays ascending by id: id 12 -> seq 1, id 13 -> seq 2.
  send_report(16, 908, 0U, 0, 0, 0U, 0U, NULL, NULL, NULL, NULL);
  assert(ivo_g.next_op_seq == 2U && ivo_g.unacked_ops.count == 2U);
  {
    uint64_t qseq12 = 0U, qseq13 = 0U;
    for (size_t i = 0; i < ivo_g.unacked_ops.count; ++i) {
      const ivo_queued_op *it = &ivo_g.unacked_ops.items[i];
      assert(it->op.kind == IV_OP_PROGRAM);
      if (it->op.u.program.id == 12U) qseq12 = it->seq;
      if (it->op.u.program.id == 13U) qseq13 = it->seq;
    }
    assert(qseq12 == 1U && qseq13 == 2U);
    uint64_t mseq12 = 0U, mseq13 = 0U;
    for (size_t i = 0; i < ivo_g.shader_programs.count; ++i) {
      if (ivo_g.shader_programs.items[i].id == 12U) mseq12 = ivo_g.shader_programs.items[i].def_seq;
      if (ivo_g.shader_programs.items[i].id == 13U) mseq13 = ivo_g.shader_programs.items[i].def_seq;
    }
    assert(mseq12 == qseq12 && mseq13 == qseq13);
  }
  {
    uint32_t reasons[1] = {IV_OP_FAIL_COMPILE};
    uint32_t seqs[1] = {2U};
    uint32_t auxs[1] = {13U};
    send_report(16, 908, 2U, 0, 0, 1U, 1U, reasons, seqs, NULL, auxs);
  }
  assert(ivo_u32_set_has(&ivo_g.failed_programs, 13U));
  assert(ivo_shader_run(1, 13, 2, 8, 8, NULL, 0, NULL, 0, 0) == 0);
  assert(!ivo_u32_set_has(&ivo_g.failed_programs, 12U));
  assert(ivo_shader_run(1, 12, 3, 8, 8, NULL, 0, NULL, 0, 0) == 1);

  // 8. PROGRAM_LIMIT: stale seq 1 ignored when seq 2 exists; current seq 2 rejected.
  reset_harness(IV_CAP_SHADER | IV_CAP_LAYER, 17);
  assert(ivo_shader_create(1, 13, bad_src, (int)strlen(bad_src)) == 1);
  assert(ivo_shader_create(1, 13, good_src, (int)strlen(good_src)) == 1);
  {
    uint32_t reasons[1] = {IV_OP_FAIL_PROGRAM_LIMIT};
    uint32_t seqs[1] = {1U};
    uint32_t auxs[1] = {13U};
    send_report(17, 909, 2U, 0, 0, 1U, 1U, reasons, seqs, NULL, auxs);
  }
  assert(!ivo_u32_set_has(&ivo_g.failed_programs, 13U));
  assert(ivo_shader_run(1, 13, 2, 8, 8, NULL, 0, NULL, 0, 0) == 1);
  reset_harness(IV_CAP_SHADER | IV_CAP_LAYER, 18);
  assert(ivo_shader_create(1, 13, bad_src, (int)strlen(bad_src)) == 1);
  assert(ivo_shader_create(1, 13, good_src, (int)strlen(good_src)) == 1);
  {
    uint32_t reasons[1] = {IV_OP_FAIL_PROGRAM_LIMIT};
    uint32_t seqs[1] = {2U};
    uint32_t auxs[1] = {13U};
    send_report(18, 910, 2U, 0, 0, 1U, 1U, reasons, seqs, NULL, auxs);
  }
  assert(ivo_u32_set_has(&ivo_g.failed_programs, 13U));
  assert(ivo_shader_run(1, 13, 2, 8, 8, NULL, 0, NULL, 0, 0) == 0);

  // 9. Adjacent duplicate report carrying stale seq 1 does not mark current seq 2 failed.
  reset_harness(IV_CAP_SHADER | IV_CAP_LAYER, 19);
  assert(ivo_shader_create(1, 13, bad_src, (int)strlen(bad_src)) == 1);
  assert(ivo_shader_create(1, 13, good_src, (int)strlen(good_src)) == 1);
  {
    uint32_t reasons[1] = {IV_OP_FAIL_COMPILE};
    uint32_t seqs[1] = {1U};
    uint32_t auxs[1] = {13U};
    send_report(19, 911, 2U, 0, 0, 1U, 1U, reasons, seqs, NULL, auxs);
    assert(!ivo_u32_set_has(&ivo_g.failed_programs, 13U));
    send_report(19, 911, 2U, 0, 0, 1U, 1U, reasons, seqs, NULL, auxs);
    assert(!ivo_u32_set_has(&ivo_g.failed_programs, 13U));
  }
  assert(ivo_shader_run(1, 13, 2, 8, 8, NULL, 0, NULL, 0, 0) == 1);

  // 10. Duplicate report arriving after a later redefinition and clean ack stays ignored.
  reset_harness(IV_CAP_SHADER | IV_CAP_LAYER, 20);
  assert(ivo_shader_create(1, 13, bad_src, (int)strlen(bad_src)) == 1);   // seq 1
  {
    uint32_t reasons[1] = {IV_OP_FAIL_COMPILE};
    uint32_t seqs[1] = {1U};
    uint32_t auxs[1] = {13U};
    send_report(20, 912, 1U, 0, 0, 1U, 1U, reasons, seqs, NULL, auxs);
    assert(ivo_u32_set_has(&ivo_g.failed_programs, 13U));
    assert(ivo_shader_run(1, 13, 2, 8, 8, NULL, 0, NULL, 0, 0) == 0);
    assert(ivo_shader_create(1, 13, good_src, (int)strlen(good_src)) == 1); // seq 2
    send_report(20, 912, 2U, 0, 0, 1U, 0U, NULL, NULL, NULL, NULL);
    assert(!ivo_u32_set_has(&ivo_g.failed_programs, 13U));
    // Re-deliver the first report verbatim.
    send_report(20, 912, 1U, 0, 0, 1U, 1U, reasons, seqs, NULL, auxs);
    assert(!ivo_u32_set_has(&ivo_g.failed_programs, 13U));
  }
  assert(ivo_shader_run(1, 13, 2, 8, 8, NULL, 0, NULL, 0, 0) == 1);

  // 11. Duplicate report for the current definition's failure keeps it failed.
  reset_harness(IV_CAP_SHADER | IV_CAP_LAYER, 21);
  assert(ivo_shader_create(1, 13, good_src, (int)strlen(good_src)) == 1); // seq 1
  assert(ivo_shader_create(1, 13, bad_src, (int)strlen(bad_src)) == 1);   // seq 2
  {
    uint32_t reasons[1] = {IV_OP_FAIL_COMPILE};
    uint32_t seqs[1] = {2U};
    uint32_t auxs[1] = {13U};
    send_report(21, 913, 2U, 0, 0, 1U, 1U, reasons, seqs, NULL, auxs);
    assert(ivo_u32_set_has(&ivo_g.failed_programs, 13U));
    assert(ivo_shader_run(1, 13, 2, 8, 8, NULL, 0, NULL, 0, 0) == 0);
    send_report(21, 913, 2U, 0, 0, 1U, 1U, reasons, seqs, NULL, auxs);
    assert(ivo_u32_set_has(&ivo_g.failed_programs, 13U));
    assert(ivo_shader_run(1, 13, 2, 8, 8, NULL, 0, NULL, 0, 0) == 0);
  }

  // 12. Lazy re-enqueue after restart replay budget overflow + unqueued definition not settled.
  reset_harness(IV_CAP_SHADER | IV_CAP_LAYER, 22);
  {
    char *big_src = (char *)malloc((size_t)IV_MAX_SHADER_SOURCE);
    assert(big_src != NULL);
    memset(big_src, 'a', (size_t)IV_MAX_SHADER_SOURCE);
    for (int id = 1; id <= 64; ++id) {
      assert(ivo_shader_create(1, id, big_src, IV_MAX_SHADER_SOURCE) == 1);
      send_report(22, 914, ivo_g.next_op_seq, 0, 0, 0U, 0U, NULL, NULL, NULL, NULL);
    }
    free(big_src);
    assert(ivo_g.shader_programs.count == 64U);
    // Restart: only 63 programs fit in the 16 MiB queued op budget; id 64 stays def_seq == 0.
    send_report(22, 915, 0U, 0, 0, 0U, 0U, NULL, NULL, NULL, NULL);
    assert(ivo_g.unacked_ops.count == 63U);
    assert(ivo_g.shader_programs.items[63].id == 64U && ivo_g.shader_programs.items[63].def_seq == 0U);
    assert(!ivo_u32_set_has(&ivo_g.enqueued_programs, 64U));
    send_report(22, 915, 63U, 0, 0, 0U, 0U, NULL, NULL, NULL, NULL);
    // Unmatched report referencing unqueued id 64 (def_seq == 0) must not settle it as failed.
    uint32_t reasons[1] = {IV_OP_FAIL_COMPILE};
    uint32_t seqs[1] = {10U};
    uint32_t auxs[1] = {64U};
    send_report(22, 915, 63U, 0, 0, 1U, 1U, reasons, seqs, NULL, auxs);
    assert(!ivo_u32_set_has(&ivo_g.failed_programs, 64U));
    // Lazy re-enqueue via ivo_shader_run must emit PROGRAM(seq 64), update def_seq to 64, and emit SHADER_RUN(seq 65).
    assert(ivo_shader_run(1, 64, 2, 8, 8, NULL, 0, NULL, 0, 0) == 1);
    assert(ivo_g.unacked_ops.count == 2U);
    assert(ivo_g.unacked_ops.items[0].op.kind == IV_OP_PROGRAM && ivo_g.unacked_ops.items[0].seq == 64U);
    assert(ivo_g.shader_programs.items[63].def_seq == 64U);
    assert(ivo_g.unacked_ops.items[1].op.kind == IV_OP_SHADER_RUN && ivo_g.unacked_ops.items[1].seq == 65U);
    seqs[0] = 64U;
    send_report(22, 915, 65U, 0, 0, 2U, 1U, reasons, seqs, NULL, auxs);
    assert(ivo_u32_set_has(&ivo_g.failed_programs, 64U));
    assert(ivo_shader_run(1, 64, 2, 8, 8, NULL, 0, NULL, 0, 0) == 0);
  }

  // 13. Matched op id takes precedence over a conflicting aux field.
  reset_harness(IV_CAP_SHADER | IV_CAP_LAYER, 23);
  assert(ivo_shader_create(1, 13, good_src, (int)strlen(good_src)) == 1);   // seq 1 (id 13)
  assert(ivo_shader_create(1, 14, good_src2, (int)strlen(good_src2)) == 1); // seq 2 (id 14)
  {
    uint32_t reasons[1] = {IV_OP_FAIL_COMPILE};
    uint32_t seqs[1] = {1U};
    uint32_t auxs[1] = {14U}; // conflicts with matched op's program id 13
    send_report(23, 916, 2U, 0, 0, 1U, 1U, reasons, seqs, NULL, auxs);
  }
  assert(ivo_u32_set_has(&ivo_g.failed_programs, 13U));
  assert(!ivo_u32_set_has(&ivo_g.failed_programs, 14U));
  assert(ivo_shader_run(1, 13, 2, 8, 8, NULL, 0, NULL, 0, 0) == 0);
  assert(ivo_shader_run(1, 14, 3, 8, 8, NULL, 0, NULL, 0, 0) == 1);

  // 14. Valid 64-bit sequence with low 32 bits == 0 (2^32): both in-batch and duplicate-report paths settle as failed.
  {
    const uint64_t wrap = (uint64_t)UINT32_MAX + 1U;
    // 14a. Op still in acked_batch.
    reset_harness(IV_CAP_SHADER | IV_CAP_LAYER, 24);
    ivo_g.next_op_seq = (uint64_t)UINT32_MAX;
    ivo_g.acked_op_seq = (uint64_t)UINT32_MAX;
    ivo_g.sent_op_seq = (uint64_t)UINT32_MAX;
    assert(ivo_shader_create(1, 14, bad_src, (int)strlen(bad_src)) == 1); // seq == 2^32, seq_lo == 0
    assert(ivo_g.next_op_seq == wrap);
    uint32_t reasons[1] = {IV_OP_FAIL_COMPILE};
    uint32_t seqs[1] = {0U};
    uint32_t auxs[1] = {14U};
    send_report(24, 917, wrap, 0, 0, 1U, 1U, reasons, seqs, NULL, auxs);
    assert(ivo_u32_set_has(&ivo_g.failed_programs, 14U));
    assert(ivo_shader_run(1, 14, 2, 8, 8, NULL, 0, NULL, 0, 0) == 0);

    // 14b. Duplicate report after acked_batch is already empty.
    reset_harness(IV_CAP_SHADER | IV_CAP_LAYER, 25);
    ivo_g.next_op_seq = (uint64_t)UINT32_MAX;
    ivo_g.acked_op_seq = (uint64_t)UINT32_MAX;
    ivo_g.sent_op_seq = (uint64_t)UINT32_MAX;
    assert(ivo_shader_create(1, 15, bad_src, (int)strlen(bad_src)) == 1); // seq == 2^32, seq_lo == 0
    assert(ivo_g.next_op_seq == wrap);
    send_report(25, 918, wrap, 0, 0, 0U, 0U, NULL, NULL, NULL, NULL);
    assert(ivo_g.unacked_ops.count == 0U);
    assert(!ivo_u32_set_has(&ivo_g.failed_programs, 15U));
    auxs[0] = 15U;
    send_report(25, 918, wrap, 0, 0, 1U, 1U, reasons, seqs, NULL, auxs);
    assert(ivo_u32_set_has(&ivo_g.failed_programs, 15U));
    assert(ivo_shader_run(1, 15, 2, 8, 8, NULL, 0, NULL, 0, 0) == 0);

    // 14c. Stale seq_lo == 0 report (seq == 2^32) redelivered after redefinition at 2^32 + 1 must be ignored
    // (reconstructs to 2^32 < 2^32 + 1 instead of falling back to fail_seq == 0).
    reset_harness(IV_CAP_SHADER | IV_CAP_LAYER, 27);
    ivo_g.next_op_seq = (uint64_t)UINT32_MAX;
    ivo_g.acked_op_seq = (uint64_t)UINT32_MAX;
    ivo_g.sent_op_seq = (uint64_t)UINT32_MAX;
    assert(ivo_shader_create(1, 17, bad_src, (int)strlen(bad_src)) == 1); // seq == 2^32, seq_lo == 0
    assert(ivo_g.next_op_seq == wrap);
    auxs[0] = 17U;
    send_report(27, 920, wrap, 0, 0, 1U, 1U, reasons, seqs, NULL, auxs);
    assert(ivo_u32_set_has(&ivo_g.failed_programs, 17U));
    assert(ivo_shader_create(1, 17, good_src, (int)strlen(good_src)) == 1); // def_seq == 2^32 + 1
    assert(ivo_g.next_op_seq == wrap + 1U);
    send_report(27, 920, wrap + 1U, 0, 0, 1U, 0U, NULL, NULL, NULL, NULL);
    assert(!ivo_u32_set_has(&ivo_g.failed_programs, 17U));
    // Redeliver the exact old report (rep_ops == 2^32, seq_lo == 0): must reconstruct to 2^32 and be ignored.
    send_report(27, 920, wrap, 0, 0, 1U, 1U, reasons, seqs, NULL, auxs);
    assert(!ivo_u32_set_has(&ivo_g.failed_programs, 17U));
    assert(ivo_shader_run(1, 17, 2, 8, 8, NULL, 0, NULL, 0, 0) == 1);
  }

  // 15. Stale report redelivered after 32-bit wraparound: reconstruct against rep_ops, not acked_op_seq.
  {
    const uint64_t wrap = (uint64_t)UINT32_MAX + 1U;
    reset_harness(IV_CAP_SHADER | IV_CAP_LAYER, 26);
    assert(ivo_shader_create(1, 101, good_src, (int)strlen(good_src)) == 1); // seq 1
    assert(ivo_shader_create(1, 102, good_src, (int)strlen(good_src)) == 1); // seq 2
    assert(ivo_shader_create(1, 16, bad_src, (int)strlen(bad_src)) == 1);    // seq 3
    assert(ivo_shader_create(1, 103, good_src, (int)strlen(good_src)) == 1); // seq 4
    assert(ivo_shader_create(1, 104, good_src, (int)strlen(good_src)) == 1); // seq 5
    uint32_t reasons[1] = {IV_OP_FAIL_COMPILE};
    uint32_t seqs[1] = {3U};
    uint32_t auxs[1] = {16U};
    send_report(26, 919, 5U, 0, 0, 1U, 1U, reasons, seqs, NULL, auxs);
    assert(ivo_u32_set_has(&ivo_g.failed_programs, 16U));

    // Advance sequence counters past 2^32, redefine program 16 at 2^32 + 2, and advance acked_op_seq to 2^32 + 10.
    ivo_g.next_op_seq = wrap + 1U;
    ivo_g.acked_op_seq = wrap + 1U;
    ivo_g.sent_op_seq = wrap + 1U;
    assert(ivo_shader_create(1, 16, good_src, (int)strlen(good_src)) == 1); // def_seq == 2^32 + 2
    assert(ivo_g.next_op_seq == wrap + 2U);
    send_report(26, 919, wrap + 2U, 0, 0, 1U, 0U, NULL, NULL, NULL, NULL);
    ivo_g.next_op_seq = wrap + 10U;
    ivo_g.acked_op_seq = wrap + 10U;
    ivo_g.sent_op_seq = wrap + 10U;
    assert(!ivo_u32_set_has(&ivo_g.failed_programs, 16U));

    // Redeliver the exact old report (rep_ops=5, seq_lo=3): must reconstruct to 3 (< 2^32 + 2), not 2^32 + 3.
    send_report(26, 919, 5U, 0, 0, 1U, 1U, reasons, seqs, NULL, auxs);
    assert(!ivo_u32_set_has(&ivo_g.failed_programs, 16U));
    assert(ivo_shader_run(1, 16, 2, 8, 8, NULL, 0, NULL, 0, 0) == 1);
  }
}

static float f32_from_bits(uint32_t bits) {
  float v;
  memcpy(&v, &bits, 4);
  return v;
}

static void test_layer_render_logical_size(void) {
  reset_harness(IV_CAP_SHADER | IV_CAP_LAYER, 1);
  const uint32_t scales[8] = {
      0x3A800000U,  // S10 = 2^-10
      0x3A7FFFFFU,  // S10p
      0x33800000U,  // S24 = 2^-24
      0x337FFFFFU,  // S24p
      0x34400000U,  // S3 = 3 * 2^-24
      0x343FFFFFU,  // S3p
      0x00800000U,  // FMIN = FLT_MIN
      0x00000001U,  // DEN = smallest subnormal
  };
  assert(ivo_layer_render_begin(20, 16384, 1, (double)f32_from_bits(scales[0]), NULL, 0));
  assert(ivo_layer_render_begin(20, 16384, 1, 0x1p-10 - 0x1p-40, NULL, 0));
  assert(!ivo_layer_render_begin(20, 16384, 1, (double)f32_from_bits(scales[1]), NULL, 0));
  assert(!ivo_layer_render_begin(20, 1, 16384, (double)f32_from_bits(scales[1]), NULL, 0));
  assert(!ivo_layer_render_begin(20, 1, 1, (double)f32_from_bits(scales[3]), NULL, 0));
  assert(!ivo_layer_render_begin(20, 1, 1, 1e-50, NULL, 0));

  const int dims[4][2] = {{16384, 1}, {1, 16384}, {1, 1}, {3, 1}};
  const bool expect[8][4] = {
      {true, true, true, true},     // S10
      {false, false, true, true},   // S10p
      {false, false, true, false},  // S24
      {false, false, false, false}, // S24p
      {false, false, true, true},   // S3
      {false, false, true, false},  // S3p
      {false, false, false, false}, // FMIN
      {false, false, false, false}, // DEN
  };
  for (size_t si = 0; si < 8; ++si) {
    float sc = f32_from_bits(scales[si]);
    for (size_t di = 0; di < 4; ++di) {
      iv_op op = {
          .kind = IV_OP_LAYER_RENDER,
          .u.layer_render = {
              .layer = 20U,
              .width = (uint32_t)dims[di][0],
              .height = (uint32_t)dims[di][1],
              .scale = sc,
          },
      };
      bool begin_ok = ivo_layer_render_begin(20, dims[di][0], dims[di][1], (double)sc, NULL, 0);
      bool wire_ok = (iv_wire_op_check(&op) == IV_OK);
      assert(begin_ok == expect[si][di]);
      assert(wire_ok == expect[si][di]);
    }
  }
}

static void test_head_settle_and_helpers(void) {
  reset_harness(IV_CAP_SHADER | IV_CAP_LAYER | IV_CAP_MESH, 100);
  float inst[IV_INSTANCE_FLOATS] = {0};
  inst[2] = 10.0f;
  inst[3] = 10.0f;
  inst[5] = 4.0f;
  inst[20] = 1.0f;
  ivo_blob *blob = NULL;
  assert(ivo_layer_render_copy(inst, 1, &blob));
  assert(ivo_layer_render_commit(1, 77, 16, 16, 1.0, 1U, 1, blob) == 1);
  assert(ivo_g.unacked_ops.count == 1U);
  uint64_t seq = ivo_g.unacked_ops.items[0].seq;
  uint64_t sg = ivo_g.stream_gen;
  uint32_t target = 0;
  assert(ivo_is_layer_write_op(&ivo_g.unacked_ops.items[0].op, &target) && target == 77U);
  assert(ivo_op_wire_size(&ivo_g.unacked_ops.items[0].op) == 8U + 24U + 4U * IV_INSTANCE_FLOATS);
  assert(!ivo_can_replace_head(0U, 1U));

  // Mismatched stream_gen or seq must be refused without mutating the queue.
  bool req_reset = false;
  double settle_at = 0.0;
  assert(!ivo_settle_head_to_drop(sg + 1U, seq, &req_reset, &settle_at));
  assert(!ivo_settle_head_to_drop(sg, seq + 1U, &req_reset, &settle_at));
  assert(ivo_g.unacked_ops.items[0].op.kind == IV_OP_LAYER_RENDER);

  // Already-sent head (seq <= sent_op_seq) must not be rewritten.
  ivo_g.sent_op_seq = seq;
  assert(!ivo_settle_head_to_drop(sg, seq, &req_reset, &settle_at));
  assert(ivo_g.unacked_ops.items[0].op.kind == IV_OP_LAYER_RENDER);
  ivo_g.sent_op_seq = 0U;

  // Never-sent head settles in place to IV_OP_LAYER_DROP, resets stall state, and blocks target layer.
  ivo_g.head_stall_seq = seq;
  ivo_g.head_stall_ticks = 4U;
  assert(ivo_settle_head_to_drop(sg, seq, &req_reset, &settle_at));
  assert(ivo_g.unacked_ops.items[0].op.kind == IV_OP_LAYER_DROP);
  assert(ivo_g.unacked_ops.items[0].op.u.layer_drop.layer == 77U);
  assert(ivo_g.unacked_ops.items[0].source == NULL);
  assert(ivo_g.head_stall_seq == 0U && ivo_g.head_stall_ticks == 0U);
  assert(ivo_is_layer_blocked(77));
  assert(req_reset && settle_at > 0.0);

  // ivo_mark_owed marks surface owed and arms timer.
  ivo_mark_owed(1);
  assert(ivo_owed(1));
  ivo_configure(IV_WIRE_V1, 0, 0, 0, IV_GPU_LIVE_BYTES, true);
}

// Reads ivo_gpu3d_pipeline_status, sched_any_count and outside_log as reports tell of pipelines.
static void test_pipeline_status(void) {
  const uint8_t desc[16] = {1};
  const uint32_t pipe_kind = IV_G3D_OBJ_PIPELINE;
  reset_harness(ALL_CAPS, 1);
  assert(ivo_gpu3d_pipeline_status(0) == IVO_G3D_PIPELINE_FAILED);
  assert(ivo_gpu3d_pipeline_status(7) == IVO_G3D_PIPELINE_FAILED);

  // Acknowledged one by one: each ready as the device has it, and a frame asked for each time.
  assert(ivo_gpu3d_pipeline_create(1, 7, desc, 16) == 1);
  assert(ivo_gpu3d_pipeline_create(1, 8, desc, 16) == 1);
  assert(ivo_gpu3d_pipeline_status(7) == IVO_G3D_PIPELINE_PENDING);
  send_report(1, 10, 0, 0, 0, 0, 0, NULL, NULL, NULL, NULL);
  assert(ivo_gpu3d_pipeline_status(7) == IVO_G3D_PIPELINE_PENDING);
  fake_pending[1] = false;
  send_report(1, 10, 1, 0, 0, 0, 0, NULL, NULL, NULL, NULL);
  assert(fake_pending[1]);
  assert(ivo_gpu3d_pipeline_status(7) == IVO_G3D_PIPELINE_READY);
  assert(ivo_gpu3d_pipeline_status(8) == IVO_G3D_PIPELINE_PENDING);

  // A report of an older epoch says nothing.
  send_report(999, 10, 2, 0, 0, 0, 0, NULL, NULL, NULL, NULL);
  assert(ivo_gpu3d_pipeline_status(8) == IVO_G3D_PIPELINE_PENDING);

  // A compile error: failed, no reset, and the others stay ready. The last op leaves no unacknowledged one behind to
  // ask for a frame in its place.
  uint32_t seq = 2, content = IV_OP_FAIL_G3D_OBJECT_CONTENT, id = 8;
  fake_pending[1] = false;
  outside_count = 0;
  send_report(1, 10, 2, 0, 0, 1, 1, &content, &seq, &pipe_kind, &id);
  assert(ivo_g.unacked_ops.count == 0 && fake_pending[1]);
  assert(ivo_gpu3d_pipeline_status(8) == IVO_G3D_PIPELINE_FAILED);
  assert(ivo_gpu3d_pipeline_status(7) == IVO_G3D_PIPELINE_READY);
  assert(outside_count == 0);
  ivo_gpu3d_pipeline_destroy(1, 8);
  assert(ivo_gpu3d_pipeline_status(8) == IVO_G3D_PIPELINE_FAILED);

  // Released before the device was asked, then made again under the same id: only the newest counts.
  assert(ivo_gpu3d_pipeline_create(1, 9, desc, 16) == 1);  // seq 4 (3 is the drop above)
  ivo_gpu3d_pipeline_destroy(1, 9);                        // seq 5
  assert(ivo_gpu3d_pipeline_create(1, 9, desc, 16) == 1);  // seq 6
  send_report(1, 10, 4, 0, 0, 1, 0, NULL, NULL, NULL, NULL);
  assert(ivo_gpu3d_pipeline_status(9) == IVO_G3D_PIPELINE_PENDING);
  send_report(1, 10, 6, 0, 0, 1, 0, NULL, NULL, NULL, NULL);
  assert(ivo_gpu3d_pipeline_status(9) == IVO_G3D_PIPELINE_READY);

  // A second start of the device: everything made before is gone, whatever it said.
  send_report(1, 11, 0, 0, 0, 0, 0, NULL, NULL, NULL, NULL);
  assert(ivo_gpu3d_pipeline_status(7) == IVO_G3D_PIPELINE_FAILED);
  assert(outside_count == 1 && outside_log[0].kind == 22);

  // Four reports that end in a reset. It is throttled by one just before: meanwhile the pipeline is neither ready
  // (the device may not have it) nor failed (it is not its shader), and it is no longer known once the reset is told.
  for (int how = 0; how < 4; ++how) {
    reset_harness(ALL_CAPS, 1);
    send_report(1, 10, 0, 0, 0, 0, 0, NULL, NULL, NULL, NULL);
    ivo_request_reset(0.0);
    assert(outside_count == 1);
    assert(ivo_gpu3d_pipeline_create(1, 7, desc, 16) == 1);
    outside_count = 0;
    uint32_t internal = IV_OP_FAIL_G3D_OBJECT_INTERNAL, one = (uint32_t)ivo_g.next_op_seq, seven = 7;
    if (how == 0) send_report(1, 10, one, 0, 0, 1, 1, &internal, &one, &pipe_kind, &seven);
    if (how == 1) send_report(1, 10, one, 1, 0, 0, 0, NULL, NULL, NULL, NULL);
    if (how == 2) send_report(1, 10, one, 0, IV_REPORT_FLAG_OVERFLOW, 0, 0, NULL, NULL, NULL, NULL);
    if (how == 3) send_report(1, 10, one, 0, 0, 3, 0, NULL, NULL, NULL, NULL);
    assert(outside_count == 0);
    assert(ivo_gpu3d_pipeline_status(7) == IVO_G3D_PIPELINE_PENDING);
    // one made after the report does not wait for that reset to be ready
    assert(ivo_gpu3d_pipeline_create(1, 8, desc, 16) == 1);
    send_report(1, 10, ivo_g.next_op_seq, how == 1 ? 1 : 0, 0, how == 0 ? 1 : how == 3 ? 3 : 0, 0, NULL, NULL, NULL,
                NULL);
    assert(ivo_gpu3d_pipeline_status(7) == IVO_G3D_PIPELINE_PENDING);
    assert(ivo_gpu3d_pipeline_status(8) == IVO_G3D_PIPELINE_READY);
    fake_now_ms += 2.0 * ivo_g.layer_cooldown_base_ms;
    assert(timer_count > 0);
    for (int i = 0, n = timer_count; i < n; ++i) {
      if (!timers[i].fired && timers[i].which == IVO_TIMER_RESET) fire_timer_at(i);
    }
    assert(outside_count == 1 && outside_log[0].kind == 22);
    ivo_gpu3d_reset(1);  // what the app side does when it hears that
    assert(ivo_gpu3d_pipeline_status(7) == IVO_G3D_PIPELINE_FAILED);
    // and the same id made again after it is judged by its own report alone
    assert(ivo_gpu3d_pipeline_create(1, 7, desc, 16) == 1);
    send_report(1, 10, ivo_g.next_op_seq, how == 1 ? 1 : 0, 0, how == 0 ? 1 : how == 3 ? 3 : 0, 0, NULL, NULL, NULL,
                NULL);
    assert(ivo_gpu3d_pipeline_status(7) == IVO_G3D_PIPELINE_READY);
  }

  // The device starts again, counting its ops from 0, while such a reset is owed: what is made then is not taken for
  // something that ends with it.
  reset_harness(ALL_CAPS, 1);
  send_report(1, 10, 0, 0, 0, 0, 0, NULL, NULL, NULL, NULL);
  ivo_request_reset(0.0);
  for (int id2 = 1; id2 <= 4; ++id2) assert(ivo_gpu3d_pipeline_create(1, id2, desc, 16) == 1);
  send_report(1, 10, ivo_g.next_op_seq, 0, IV_REPORT_FLAG_OVERFLOW, 0, 0, NULL, NULL, NULL, NULL);
  assert(ivo_gpu3d_pipeline_status(4) == IVO_G3D_PIPELINE_PENDING);
  uint64_t before = ivo_g.next_op_seq;
  send_report(1, 11, 0, 0, 0, 0, 0, NULL, NULL, NULL, NULL);
  ivo_gpu3d_reset(1);
  assert(ivo_gpu3d_pipeline_create(1, 7, desc, 16) == 1);
  assert(ivo_g.next_op_seq < before);
  send_report(1, 11, ivo_g.next_op_seq, 0, 0, 0, 0, NULL, NULL, NULL, NULL);
  assert(ivo_gpu3d_pipeline_status(7) == IVO_G3D_PIPELINE_READY);
}

// The frames asked for, as a host's tick makes them. Returns the surfaces that sent the definition, as bits; `ticked` has
// all that had a frame.
static unsigned ticked;
static unsigned tick_surfaces(void) {
  unsigned sent = 0;
  ticked = 0;
  for (int wid = 1; wid < MAX_SURFACES; ++wid) {
    if (!fake_pending[wid] || fake_surface_states[wid] != IVO_SURFACE_ACTIVE) continue;
    fake_pending[wid] = false;
    ticked |= 1U << wid;
    ivo_present_batch batch;
    ivo_fill(&batch);
    if (batch.op_count > 0U && batch.ops[0].kind == IV_OP_G3D_PIPELINE) sent |= 1U << wid;
    ivo_sent(&batch, batch.op_count, wid);
  }
  return sent;
}
static void pause_surface(int wid) { fake_surface_states[wid] = IVO_SURFACE_PAUSED; }
static void resume_surface(int wid) {
  fake_surface_states[wid] = IVO_SURFACE_ACTIVE;
  if (ivo_resume_owed(wid)) fake_pending[wid] = true;
}
static bool owed_timer_waits(void) {
  return ivo_g.owed_timer_armed && timer_count > 0 && timers[timer_count - 1].gen == ivo_g.owed_timer_gen &&
         !timers[timer_count - 1].fired;
}

// Only what the hosts do: pause, resume, fire the timer, tick. Surface 1 makes the pipeline, 3 waits for it too.
static void test_pipeline_retry_handoff(void) {
  const uint8_t desc[16] = {1};
  // Surface 1 pauses after its frame, whose report is lost, or before it. Every surface that can tick is asked, so it does
  // not matter that one of them pauses, goes or has no free buffer before its frame; and the timer runs on.
  for (int how = 0; how < 6; ++how) {
    reset_harness(ALL_CAPS, 1);
    fake_surface_states[2] = fake_surface_states[3] = IVO_SURFACE_ACTIVE;
    send_report(1, 10, 0, 0, 0, 0, 0, NULL, NULL, NULL, NULL);
    assert(ivo_gpu3d_pipeline_create(1, 7, desc, 16) == 1);
    if (how < 3) assert(tick_surfaces() == 1U << 1);
    pause_surface(1);
    assert(owed_timer_waits());
    fire_timer_at(timer_count - 1);
    assert(fake_pending[2] && fake_pending[3] && owed_timer_waits());
    if (how % 3 == 0) pause_surface(2);
    if (how % 3 == 1) fake_surface_states[2] = IVO_SURFACE_NONE, ivo_surface_detached(2);
    if (how % 3 == 2) fake_pending[2] = false;
    assert(tick_surfaces() == 1U << 3 && owed_timer_waits());
    assert(ivo_gpu3d_pipeline_status(7) == IVO_G3D_PIPELINE_PENDING);
    fire_timer_at(timer_count - 1);  // that report is lost too
    assert(fake_pending[3] && (tick_surfaces() & (1U << 3)) && owed_timer_waits());
    send_report(1, 10, 1, 0, 0, 0, 0, NULL, NULL, NULL, NULL);
    assert(ivo_gpu3d_pipeline_status(7) == IVO_G3D_PIPELINE_READY && fake_pending[3]);
  }

  // All paused: the timer goes to sleep, and whichever is resumed first sends and starts it again, from any of them.
  for (int first = 1; first <= 3; ++first) {
    for (int sent = 0; sent < 2; ++sent) {
      reset_harness(ALL_CAPS, 1);
      fake_surface_states[2] = fake_surface_states[3] = IVO_SURFACE_ACTIVE;
      send_report(1, 10, 0, 0, 0, 0, 0, NULL, NULL, NULL, NULL);
      assert(ivo_gpu3d_pipeline_create(1, 7, desc, 16) == 1);
      if (sent) assert(tick_surfaces() == 1U << 1);
      for (int wid = 1; wid <= 3; ++wid) pause_surface(wid);
      int armed = timer_count;
      sched_surf_count = sched_any_count = 0;
      fire_timer_at(timer_count - 1);
      assert(timer_count == armed && !ivo_g.owed_timer_armed && sched_surf_count == 0 && sched_any_count == 0);
      resume_surface(first);
      assert(owed_timer_waits() && tick_surfaces() == 1U << first && owed_timer_waits());
      send_report(1, 10, 1, 0, 0, 0, 0, NULL, NULL, NULL, NULL);
      assert(ivo_gpu3d_pipeline_status(7) == IVO_G3D_PIPELINE_READY);
      (void)tick_surfaces();
      // Acknowledged: nothing is owed, by the timer or by a surface that resumes.
      armed = timer_count;
      if (ivo_g.owed_timer_armed) fire_timer_at(timer_count - 1);
      for (int wid = 1; wid <= 3; ++wid) {
        if (wid == first) continue;
        fake_pending[wid] = false;
        resume_surface(wid);
        assert(!fake_pending[wid] || ivo_owed(wid));
      }
      assert(timer_count == armed && !ivo_g.owed_timer_armed);
    }
  }
}

// The report came, and the app has yet to hear of it: in a frame of any surface. Surface 1 sent the definition and is
// paused; the others never sent it, so they owe the device nothing.
static void test_pipeline_report_handoff(void) {
  const uint8_t desc[16] = {1};
  uint32_t seq = 1, content = IV_OP_FAIL_G3D_OBJECT_CONTENT, kind = IV_G3D_OBJ_PIPELINE, id = 7;
  for (int failed = 0; failed < 2; ++failed) {
    // how 0: 2 pauses after the report; 1: 2 closes; 2..4: all paused before the report, and only one is resumed
    for (int how = 0; how < 5; ++how) {
      reset_harness(ALL_CAPS, 1);
      fake_surface_states[2] = fake_surface_states[3] = IVO_SURFACE_ACTIVE;
      send_report(1, 10, 0, 0, 0, 0, 0, NULL, NULL, NULL, NULL);
      assert(ivo_gpu3d_pipeline_create(1, 7, desc, 16) == 1);
      assert(tick_surfaces() == 1U << 1);
      pause_surface(1);
      if (how >= 2) pause_surface(2), pause_surface(3);
      send_report(1, 10, 1, 0, 0, (uint64_t)failed, (uint32_t)failed, &content, &seq, &kind, &id);
      assert(ivo_gpu3d_pipeline_status(7) == (failed ? IVO_G3D_PIPELINE_FAILED : IVO_G3D_PIPELINE_READY));
      if (how == 0) pause_surface(2);
      if (how == 1) fake_surface_states[2] = IVO_SURFACE_NONE, ivo_surface_detached(2);
      if (how >= 2) resume_surface(how - 1);
      assert(tick_surfaces() == 0U && ticked == 1U << (how < 2 ? 3 : how - 1));

      // Heard: each surface has the one frame it was asked for, and the device is asked for nothing more.
      for (int wid = 1; wid <= 3; ++wid) {
        if (fake_surface_states[wid] == IVO_SURFACE_PAUSED) resume_surface(wid);
      }
      assert(tick_surfaces() == 0U);
      if (ivo_g.owed_timer_armed) fire_timer_at(timer_count - 1);
      assert(!ivo_g.owed_timer_armed);
      assert(tick_surfaces() == 0U && ticked == 0U);
    }
  }
}

// ---- Who waits for a pipeline, and who wakes it: every case ----
//
// Three surfaces, two pipelines, and all that can happen between the first definition and the app hearing of both:
// a surface pauses, resumes, closes, opens or ticks; its packet arrives or is lost; so is the report; the timer fires.
// Every state the core can come to by any order of these is visited (breadth first, each reached again by its shortest
// path, since the core's state is not copied). From each, once nothing more is lost, paused or closed, and with no frame
// asked for by the app, both pipelines must be heard of: by any surface that can tick, or if none can, by whichever is
// resumed or opened first. And then all is still: no frame owed to one that can tick, no timer running.
//
// Three times over: with a device that compiles as it takes in, and with one that compiles late, whose embedder is told
// when to take a report (iv_gpu_device.wake) or takes one only with a frame. There, the two compiles end whenever they
// like after their op came, and no report is lost: one that had a result would end in a reset (test_late_pipeline_status).

enum { PM_SURFACES = 3, PM_STATES = 1 << 18 };
enum { PM_PAUSE, PM_RESUME, PM_CLOSE, PM_OPEN, PM_TICK, PM_TICK_LOST, PM_PER_SURFACE };
enum { PM_FIRE = PM_PER_SURFACE * PM_SURFACES, PM_REPORT_1, PM_REPORT_2, PM_DROP_1, PM_DROP_2, PM_DEFINE, PM_DONE_1, PM_DONE_2, PM_ACTIONS };
enum { PM_AT_ONCE, PM_LATE, PM_LATE_WAKE, PM_DEVICES };

typedef struct {
  unsigned heard;    // pipelines the app has seen an end of, as bits
  unsigned told;     // ops acknowledged by the reports that came
  unsigned reports;  // on their way: 1 << how many ops they acknowledge
  uint64_t applied;  // by the device
  // of a device that compiles late, pipelines as bits:
  unsigned done;     // compiled
  unsigned said;     // in a report since
  unsigned results;  // told by the reports that came
} pm_world;

typedef struct {
  uint64_t key;
  int32_t parent;
  int32_t action;
} pm_state;

static pm_world pm;
static int pm_device;
static pm_state pm_states[PM_STATES];
static int32_t pm_index[PM_STATES * 2];
static int pm_count;

static void pm_start(void) {
  const uint8_t desc[16] = {1};
  fake_g3d_caps &= ~(uint32_t)IV_G3D_CAP_LATE_PIPELINES;
  if (pm_device != PM_AT_ONCE) fake_g3d_caps |= IV_G3D_CAP_LATE_PIPELINES;
  reset_harness(ALL_CAPS, 1);
  for (int wid = 1; wid <= PM_SURFACES; ++wid) fake_surface_states[wid] = IVO_SURFACE_ACTIVE;
  send_report(1, 10, 0, 0, 0, 0, 0, NULL, NULL, NULL, NULL);
  memset(&pm, 0, sizeof(pm));
  assert(ivo_gpu3d_pipeline_create(1, 1, desc, 16) == 1);
}

static bool pm_timer(void) { return ivo_g.owed_timer_armed; }

// The device's report, taken by its embedder: on its way until PM_REPORT_1 (they come in order, so one stands for all).
static void pm_take(void) {
  pm.said = pm.done;
  pm.reports |= 2U;
}

static void pm_tick(int wid, bool arrives) {
  fake_pending[wid] = false;
  for (int id = 1; id <= (int)ivo_g.next_op_seq; ++id) {  // (as ui's frame begins)
    bool pending = ivo_gpu3d_pipeline_status(id) == IVO_G3D_PIPELINE_PENDING;
    assert(pending == (pm_device == PM_AT_ONCE ? (unsigned)id > pm.told : !(pm.results & 1U << id)));
    if (!pending) pm.heard |= 1U << id;
  }
  ivo_present_batch batch;
  ivo_fill(&batch);
  if (arrives && batch.op_count > 0U) {
    uint64_t last = batch.ops_first_seq + batch.op_count - 1U;
    if (last > pm.applied) pm.applied = last;
    if (pm_device == PM_AT_ONCE) pm.reports |= 1U << pm.applied;
    else pm_take();
  } else if (arrives && pm.done != pm.said) {
    pm_take();
  }
  ivo_sent(&batch, batch.op_count, wid);
}

static bool pm_can(int action) {
  if (action < PM_FIRE) {
    int wid = action / PM_PER_SURFACE + 1, state = fake_surface_states[wid];
    switch (action % PM_PER_SURFACE) {
      case PM_PAUSE: return state == IVO_SURFACE_ACTIVE;
      case PM_RESUME: return state == IVO_SURFACE_PAUSED;
      case PM_CLOSE: return state != IVO_SURFACE_NONE;
      case PM_OPEN: return state == IVO_SURFACE_NONE;
      default: return state == IVO_SURFACE_ACTIVE && fake_pending[wid];
    }
  }
  if (action == PM_FIRE) return pm_timer();
  if (action == PM_DEFINE) return ivo_g.next_op_seq < 2U;
  if (action >= PM_DONE_1) {
    unsigned id = 1U + (unsigned)(action - PM_DONE_1);
    return pm_device != PM_AT_ONCE && pm.applied >= id && !(pm.done & 1U << id);
  }
  if (pm_device != PM_AT_ONCE) return action == PM_REPORT_1 && pm.reports != 0U;
  return (pm.reports & (1U << (1 + (action - PM_REPORT_1) % 2))) != 0U;
}

static void pm_do(int action) {
  const uint8_t desc[16] = {1};
  if (action < PM_FIRE) {
    int wid = action / PM_PER_SURFACE + 1;
    switch (action % PM_PER_SURFACE) {
      case PM_PAUSE: pause_surface(wid); return;
      case PM_RESUME: resume_surface(wid); return;
      case PM_CLOSE:
        fake_surface_states[wid] = IVO_SURFACE_NONE;
        fake_pending[wid] = false;
        ivo_surface_detached(wid);
        return;
      case PM_OPEN:  // (a surface opens with its first frame asked for)
        fake_surface_states[wid] = IVO_SURFACE_ACTIVE;
        fake_pending[wid] = true;
        return;
      default: pm_tick(wid, action % PM_PER_SURFACE == PM_TICK); return;
    }
  }
  if (action == PM_FIRE) {
    fire_timer_at(timer_count - 1);
    return;
  }
  if (action == PM_DEFINE) {
    assert(ivo_gpu3d_pipeline_create(3, 2, desc, 16) == 1);
    return;
  }
  if (action >= PM_DONE_1) {
    pm.done |= 2U << (action - PM_DONE_1);
    if (pm_device == PM_LATE_WAKE) pm_take();
    return;
  }
  if (pm_device != PM_AT_ONCE) {
    uint32_t reasons[2], seqs[2], kinds[2], ids[2], n = 0;
    for (uint32_t id = 1; id <= 2; ++id) {
      if (!((pm.said & ~pm.results) & 1U << id)) continue;
      reasons[n] = id == 1U ? IV_OP_G3D_PIPELINE_READY : IV_OP_FAIL_G3D_OBJECT_CONTENT;
      seqs[n] = ids[n] = id;
      kinds[n++] = IV_G3D_OBJ_PIPELINE;
    }
    pm.results = pm.said;
    pm.reports = 0U;
    pm.told = (unsigned)pm.applied;
    send_report(1, 10, pm.applied, 0, 0, (pm.results >> 1 & 1U) + (pm.results >> 2 & 1U), n, reasons, seqs, kinds, ids);
    return;
  }
  unsigned ops = 1U + (unsigned)(action - PM_REPORT_1) % 2U;
  pm.reports &= ~(1U << ops);
  if (action >= PM_DROP_1) return;
  if (ops > pm.told) pm.told = ops;
  send_report(1, 10, ops, 0, 0, 0, 0, NULL, NULL, NULL, NULL);
}

static uint64_t pm_key(void) {
  uint64_t key = 0;
  for (int wid = 1; wid <= PM_SURFACES; ++wid) {
    key = key << 4 | (uint32_t)fake_surface_states[wid] << 2 | (uint32_t)fake_pending[wid] << 1 | (uint32_t)ivo_owed(wid);
  }
  key = key << 1 | (uint32_t)pm_timer();
  key = key << 2 | (uint32_t)ivo_g.next_op_seq;
  key = key << 2 | (uint32_t)ivo_g.sent_op_seq;
  key = key << 2 | (uint32_t)ivo_g.acked_op_seq;
  key = key << 2 | (uint32_t)pm.applied;
  key = key << 2 | pm.reports >> 1;
  key = key << 2 | pm.done >> 1;
  key = key << 2 | pm.said >> 1;
  key = key << 2 | pm.results >> 1;
  return key << 2 | pm.heard >> 1;
}

static void pm_add(int parent, int action) {
  uint64_t key = pm_key();
  size_t at = (size_t)((key * 0x9e3779b97f4a7c15ULL) >> 32) % (PM_STATES * 2);
  for (; pm_index[at]; at = (at + 1U) % (PM_STATES * 2)) {
    if (pm_states[pm_index[at] - 1].key == key) return;
  }
  assert(pm_count < PM_STATES);
  pm_states[pm_count] = (pm_state){key, parent, action};
  pm_index[at] = ++pm_count;
}

static void pm_goto(int state) {
  int path[128], n = 0;
  for (int at = state; pm_states[at].parent >= 0; at = pm_states[at].parent) {
    assert(n < 128);
    path[n++] = pm_states[at].action;
  }
  pm_start();
  while (n > 0) pm_do(path[--n]);
  assert(pm_key() == pm_states[state].key);
}

static bool pm_any(int state) {
  for (int wid = 1; wid <= PM_SURFACES; ++wid) {
    if (fake_surface_states[wid] == state) return true;
  }
  return false;
}

// Nothing is lost any more and nobody touches a surface: runs until all is still. False if it never is.
static bool pm_settles(void) {
  for (int step = 0; step < 32; ++step) {
    bool ran = false;
    for (int action = 0; action < PM_ACTIONS; ++action) {
      if (action >= PM_DROP_1 && action < PM_DONE_1) continue;
      bool goes_on = action < PM_FIRE ? action % PM_PER_SURFACE == PM_TICK : action != PM_FIRE;
      if (goes_on && pm_can(action)) pm_do(action), ran = true;
    }
    if (ran) continue;
    if (!pm_timer()) return true;
    pm_do(PM_FIRE);
  }
  return false;
}

static bool pm_heard(void) { return pm.heard == (ivo_g.next_op_seq == 1U ? 2U : 6U); }

static void pm_fail(int state, const char *what) {
  static const char *names[] = {"pause", "resume", "close", "open", "tick", "tick, packet lost"};
  static const char *others[] = {"timer", "report of 1", "report of 2", "report of 1 lost", "report of 2 lost", "define 2",
                                 "1 compiled", "2 compiled"};
  int path[128], n = 0;
  for (int at = state; pm_states[at].parent >= 0; at = pm_states[at].parent) path[n++] = pm_states[at].action;
  fprintf(stderr, "pipelines, device %d: %s, after: surface 1 defines 1", pm_device, what);
  while (n-- > 0) {
    if (path[n] < PM_FIRE) fprintf(stderr, "; %d %s", path[n] / PM_PER_SURFACE + 1, names[path[n] % PM_PER_SURFACE]);
    else fprintf(stderr, "; %s", others[path[n] - PM_FIRE]);
  }
  fprintf(stderr, "\n");
  assert(!"a pipeline is not heard of");
}

static void test_pipeline_every_case(int device) {
  int slept = 0;
  pm_device = device;
  pm_count = 0;
  memset(pm_index, 0, sizeof(pm_index));
  pm_start();
  pm_add(-1, 0);
  for (int state = 0; state < pm_count; ++state) {
    pm_goto(state);
    if (!pm_settles()) pm_fail(state, "never still");
    if (pm_any(IVO_SURFACE_ACTIVE)) {
      if (!pm_heard()) pm_fail(state, "not heard of");
    } else {
      ++slept;
      int by = pm_any(IVO_SURFACE_PAUSED) ? PM_RESUME : PM_OPEN;
      for (int wid = 1; wid <= PM_SURFACES; ++wid) {
        int action = (wid - 1) * PM_PER_SURFACE + by;
        pm_goto(state);
        if (!pm_can(action)) continue;
        pm_do(action);
        if (!pm_settles()) pm_fail(state, "never still once one is back");
        if (!pm_heard()) pm_fail(state, "not heard of once one is back");
      }
    }
    for (int action = 0; action < PM_ACTIONS; ++action) {
      pm_goto(state);
      if (!pm_can(action)) continue;
      pm_do(action);
      pm_add(state, action);
    }
  }
  printf("pipelines, device %d: %d states, %d with no surface that can tick\n", device, pm_count, slept);
  fake_g3d_caps &= ~(uint32_t)IV_G3D_CAP_LATE_PIPELINES;
}

// Reads sched_surf_log, sched_any_count, ivo_owed and timers where the report that covers a pipeline never comes.
static void test_pipeline_report_lost(void) {
  const uint8_t desc[16] = {1};
  ivo_present_batch batch;
  // The last packet carried everything, and nothing else is drawn: the surface that sent it owes it again, later and
  // later, until a report covers it.
  reset_harness(ALL_CAPS, 1);
  send_report(1, 10, 0, 0, 0, 0, 0, NULL, NULL, NULL, NULL);
  assert(ivo_gpu3d_pipeline_create(1, 7, desc, 16) == 1);
  ivo_fill(&batch);
  assert(batch.op_count == 1);
  ivo_sent(&batch, 1, 1);
  uint32_t delay = 100U;
  for (int i = 0; i < 9; ++i) {
    assert(ivo_owed(1) && ivo_g.owed_timer_armed && ivo_owed_timer_delay_ms() == delay);
    sched_surf_count = 0;
    fire_timer_at(timer_count - 1);
    assert(sched_surf_count == 1 && sched_surf_log[0] == 1);
    assert(ivo_gpu3d_pipeline_status(7) == IVO_G3D_PIPELINE_PENDING);
    ivo_fill(&batch);
    assert(batch.op_count == 1 && batch.ops_first_seq == 1 && batch.ops[0].kind == IV_OP_G3D_PIPELINE);
    ivo_sent(&batch, 1, 1);
    delay = delay < 6400U ? delay * 2U : 6400U;
  }
  // The device had it all along and answers the repeated op with where it stands.
  fake_pending[1] = false;
  send_report(1, 10, 1, 0, 0, 0, 0, NULL, NULL, NULL, NULL);
  assert(ivo_gpu3d_pipeline_status(7) == IVO_G3D_PIPELINE_READY && fake_pending[1]);
  ivo_fill(&batch);
  ivo_sent(&batch, batch.op_count, 1);
  assert(!ivo_owed(1));
  int armed = timer_count;
  sched_surf_count = sched_any_count = 0;
  fire_timer_at(timer_count - 1);
  assert(timer_count == armed && sched_surf_count == 0 && sched_any_count == 0);

  // The lost report was the one that told of a compile error: the next one shows a failure was missed, and a reset
  // ends the handle.
  assert(ivo_gpu3d_pipeline_create(1, 8, desc, 16) == 1);
  ivo_fill(&batch);
  ivo_sent(&batch, batch.op_count, 1);
  outside_count = 0;
  send_report(1, 10, 2, 0, 0, 1, 0, NULL, NULL, NULL, NULL);
  assert(outside_count == 1 && outside_log[0].kind == 22);

  // Paused, then gone, with the definition sent by surface 1 alone: any other surface takes over.
  for (int gone = 0; gone < 2; ++gone) {
    reset_harness(ALL_CAPS, 1);
    fake_surface_states[1] = fake_surface_states[2] = IVO_SURFACE_ACTIVE;
    send_report(1, 10, 0, 0, 0, 0, 0, NULL, NULL, NULL, NULL);
    assert(ivo_gpu3d_pipeline_create(1, 7, desc, 16) == 1);
    ivo_fill(&batch);
    ivo_sent(&batch, 1, 1);
    fake_surface_states[1] = gone ? IVO_SURFACE_NONE : IVO_SURFACE_PAUSED;
    if (gone) ivo_surface_detached(1);
    sched_any_count = sched_surf_count = 0;
    fire_timer_at(timer_count - 1);
    assert(sched_any_count == 0 && sched_surf_count == 1 && sched_surf_log[0] == 2);
    fake_pending[1] = false;
    assert(tick_surfaces() == 1U << 2 && ivo_owed(2) && owed_timer_waits());
    send_report(1, 10, 1, 0, 0, 0, 0, NULL, NULL, NULL, NULL);
    assert(ivo_gpu3d_pipeline_status(7) == IVO_G3D_PIPELINE_READY);
  }

  // The connection ends before the report: the new stream ends the handle, and the old timer does nothing.
  reset_harness(ALL_CAPS, 1);
  send_report(1, 10, 0, 0, 0, 0, 0, NULL, NULL, NULL, NULL);
  assert(ivo_gpu3d_pipeline_create(1, 7, desc, 16) == 1);
  ivo_fill(&batch);
  ivo_sent(&batch, 1, 1);
  outside_count = 0;
  fake_epoch = 2;
  ivo_restart();
  assert(outside_count == 1 && outside_log[0].kind == 22);
  assert(ivo_gpu3d_pipeline_status(7) == IVO_G3D_PIPELINE_FAILED && !ivo_owed(1));
  armed = timer_count;
  sched_surf_count = sched_any_count = 0;
  fire_timer_at(timer_count - 1);
  assert(timer_count == armed && sched_surf_count == 0 && sched_any_count == 0);

  // Nobody waits for a shader or a layer in this way: sent in full, they owe nothing.
  assert(ivo_shader_create(1, 1, "fragment float4 f() { return 1; }", 33) == 1);
  ivo_fill(&batch);
  ivo_sent(&batch, batch.op_count, 1);
  assert(!ivo_owed(1) && timer_count == armed);
}


// ---- Pipelines the device compiles late (IV_OP_G3D_PIPELINE_LATE) ----

// A pass that draws one triangle of buffer 2 with `pipe`.
static size_t pass_with(uint8_t bytes[108], uint32_t pipe) {
  memset(bytes, 0, 108);
  wr32_le(bytes + 0, 1U);            // has_clear_color
  wr32_le(bytes + 16, 0x3f800000U);  // clear_a = 1.0f
  wr32_le(bytes + 20, 1U);           // has_clear_depth
  wr32_le(bytes + 24, 0x3f800000U);  // clear_depth = 1.0f
  wr32_le(bytes + 36, 16U);          // vp_w
  wr32_le(bytes + 40, 16U);          // vp_h
  wr32_le(bytes + 44, 1U);           // n_draws
  wr32_le(bytes + 48, pipe);
  wr32_le(bytes + 52, 1U);           // n_vb
  wr32_le(bytes + 56, 2U);           // vb_id
  wr32_le(bytes + 68, 3U);           // vertex_count
  wr32_le(bytes + 76, 1U);           // instance_count
  return 108;
}
static int run_pass(uint32_t pipe) {
  uint8_t bytes[108];
  size_t n = pass_with(bytes, pipe);
  return ivo_gpu3d_pass_run(1, 11, 16, 16, IV_G3D_TARGET_DEPTH | IV_G3D_TARGET_MIPMAPS, bytes, (int)n);
}

// The guest of a device that compiles late, which has taken what came so far.
static void late_start(void) {
  fake_g3d_caps |= IV_G3D_CAP_LATE_PIPELINES;
  reset_harness(ALL_CAPS, 1);
  send_report(1, 10, 0, 0, 0, 0, 0, NULL, NULL, NULL, NULL);
}
static void late_end(void) { fake_g3d_caps &= ~(uint32_t)IV_G3D_CAP_LATE_PIPELINES; }

// A report with one record of the pipeline that op `seq` defined.
static void send_late(uint64_t ops, uint64_t fail_total, uint32_t reason, uint32_t seq, uint32_t id) {
  const uint32_t kind = IV_G3D_OBJ_PIPELINE;
  send_report(1, 10, ops, 0, 0, fail_total, 1, &reason, &seq, &kind, &id);
}
static void fire_reset_timers(void) {
  for (int i = 0, n = timer_count; i < n; ++i) {
    if (!timers[i].fired && timers[i].which == IVO_TIMER_RESET) fire_timer_at(i);
  }
}

static void test_late_pipeline_status(void) {
  const uint8_t desc[16] = {1};
  ivo_present_batch batch;

  // The bit is no news to the app: nothing it made is ended where the first report brings it.
  reset_harness(ALL_CAPS, 1);
  fake_g3d_caps |= IV_G3D_CAP_LATE_PIPELINES;
  send_report(1, 10, 0, 0, 0, 0, 0, NULL, NULL, NULL, NULL);
  assert(outside_count == 0);
  assert(ivo_gpu3d_pipeline_create(1, 7, desc, 16) == 1);
  assert(ivo_g.unacked_ops.items[0].op.kind == IV_OP_G3D_PIPELINE_LATE);

  // Acknowledged is not ready: each is when its own record says so, and a frame is asked for then.
  late_start();
  assert(ivo_gpu3d_pipeline_create(1, 7, desc, 16) == 1);
  assert(ivo_gpu3d_pipeline_create(1, 8, desc, 16) == 1);
  ivo_fill(&batch);
  assert(batch.op_count == 2 && batch.ops[0].kind == IV_OP_G3D_PIPELINE_LATE);
  ivo_sent(&batch, 2, 1);
  send_report(1, 10, 2, 0, 0, 0, 0, NULL, NULL, NULL, NULL);
  assert(ivo_gpu3d_pipeline_status(7) == IVO_G3D_PIPELINE_PENDING);
  assert(ivo_gpu3d_pipeline_status(8) == IVO_G3D_PIPELINE_PENDING);
  fake_pending[1] = false;
  send_late(2, 1, IV_OP_G3D_PIPELINE_READY, 2, 8);
  assert(fake_pending[1]);
  assert(ivo_gpu3d_pipeline_status(7) == IVO_G3D_PIPELINE_PENDING);
  assert(ivo_gpu3d_pipeline_status(8) == IVO_G3D_PIPELINE_READY);
  fake_pending[1] = false;
  send_late(2, 2, IV_OP_FAIL_G3D_OBJECT_CONTENT, 1, 7);
  assert(fake_pending[1]);
  assert(ivo_gpu3d_pipeline_status(7) == IVO_G3D_PIPELINE_FAILED);
  assert(ivo_gpu3d_pipeline_status(8) == IVO_G3D_PIPELINE_READY);
  assert(outside_count == 0);

  // Refused at once, or known already: in the report that acknowledges it.
  assert(ivo_gpu3d_pipeline_create(1, 9, desc, 16) == 1);
  send_late(3, 3, IV_OP_FAIL_G3D_OBJECT_CONTENT, 3, 9);
  assert(ivo_gpu3d_pipeline_status(9) == IVO_G3D_PIPELINE_FAILED);
  assert(ivo_gpu3d_pipeline_create(1, 8, desc, 16) == 1);
  assert(ivo_gpu3d_pipeline_status(8) == IVO_G3D_PIPELINE_PENDING);
  send_late(4, 4, IV_OP_G3D_PIPELINE_READY, 4, 8);
  assert(ivo_gpu3d_pipeline_status(8) == IVO_G3D_PIPELINE_READY);

  // Only the record of the op that defined it last counts, also where the id was dropped in between.
  for (int dropped = 0; dropped < 2; ++dropped) {
    late_start();
    assert(ivo_gpu3d_pipeline_create(1, 7, desc, 16) == 1);
    if (dropped) ivo_gpu3d_pipeline_destroy(1, 7);
    assert(ivo_gpu3d_pipeline_create(1, 7, desc, 16) == 1);
    uint32_t last = (uint32_t)ivo_g.next_op_seq;
    send_late(last, 1, IV_OP_FAIL_G3D_OBJECT_CONTENT, 1, 7);
    assert(ivo_gpu3d_pipeline_status(7) == IVO_G3D_PIPELINE_PENDING);
    send_late(last, 2, IV_OP_G3D_PIPELINE_READY, 1, 7);
    assert(ivo_gpu3d_pipeline_status(7) == IVO_G3D_PIPELINE_PENDING);
    send_late(last, 3, IV_OP_G3D_PIPELINE_READY, last, 7);
    assert(ivo_gpu3d_pipeline_status(7) == IVO_G3D_PIPELINE_READY);
    assert(outside_count == 0);
  }
  // One dropped is nobody's, whatever still comes for it.
  assert(ivo_gpu3d_pipeline_create(1, 5, desc, 16) == 1);
  uint32_t seq5 = (uint32_t)ivo_g.next_op_seq;
  ivo_gpu3d_pipeline_destroy(1, 5);
  send_late(ivo_g.next_op_seq, 4, IV_OP_FAIL_G3D_OBJECT_INTERNAL, seq5, 5);
  assert(ivo_gpu3d_pipeline_status(5) == IVO_G3D_PIPELINE_FAILED && outside_count == 0);
  // A record of an op the device has not acknowledged is no result, nor is one of another object or of an older epoch.
  assert(ivo_gpu3d_pipeline_create(1, 6, desc, 16) == 1);
  uint32_t seq6 = (uint32_t)ivo_g.next_op_seq, six = 6, ready = IV_OP_G3D_PIPELINE_READY, sampler = IV_G3D_OBJ_SAMPLER,
           pipe = IV_G3D_OBJ_PIPELINE;
  send_late(seq6 - 1U, 5, IV_OP_G3D_PIPELINE_READY, seq6, 6);
  send_report(1, 10, seq6, 0, 0, 6, 1, &ready, &seq6, &sampler, &six);
  send_report(999, 10, seq6, 0, 0, 7, 1, &ready, &seq6, &pipe, &six);
  assert(ivo_gpu3d_pipeline_status(6) == IVO_G3D_PIPELINE_PENDING);
  send_late(seq6, 7, IV_OP_G3D_PIPELINE_READY, seq6, 6);
  assert(ivo_gpu3d_pipeline_status(6) == IVO_G3D_PIPELINE_READY && outside_count == 0);

  // Reports that end in a reset, throttled by one just before: the device fails for another reason than the shader (0),
  // or a report was lost that may have been the one with the result (1). Pending until the reset is told, then unknown.
  for (int how = 0; how < 2; ++how) {
    late_start();
    ivo_request_reset(0.0);
    assert(ivo_gpu3d_pipeline_create(1, 7, desc, 16) == 1);
    uint32_t one = (uint32_t)ivo_g.next_op_seq;
    send_report(1, 10, one, 0, 0, 0, 0, NULL, NULL, NULL, NULL);
    outside_count = 0;
    if (how == 0) send_late(one, 1, IV_OP_FAIL_G3D_OBJECT_INTERNAL, one, 7);
    if (how == 1) send_report(1, 10, one, 0, 0, 1, 0, NULL, NULL, NULL, NULL);
    assert(outside_count == 0);
    assert(ivo_gpu3d_pipeline_status(7) == IVO_G3D_PIPELINE_PENDING);
    fake_now_ms += 2.0 * ivo_g.layer_cooldown_base_ms;
    fire_reset_timers();
    assert(outside_count == 1 && outside_log[0].kind == 22);
    // What still comes of it before the app has reset is no reason to tell it to again.
    send_late(one, 2, IV_OP_FAIL_G3D_OBJECT_INTERNAL, one, 7);
    assert(outside_count == 1 && !ivo_g.reset_pending_tail);
    ivo_gpu3d_reset(1);
    assert(ivo_gpu3d_pipeline_status(7) == IVO_G3D_PIPELINE_FAILED && ivo_g.g3d_late.count == 0);
    // Made again under the same id: what is still said of the old one is not taken for it.
    assert(ivo_gpu3d_pipeline_create(1, 7, desc, 16) == 1);
    uint32_t again = (uint32_t)ivo_g.next_op_seq;
    send_late(again, 3, IV_OP_G3D_PIPELINE_READY, one, 7);
    assert(ivo_gpu3d_pipeline_status(7) == IVO_G3D_PIPELINE_PENDING);
    send_late(again, 4, IV_OP_G3D_PIPELINE_READY, again, 7);
    assert(ivo_gpu3d_pipeline_status(7) == IVO_G3D_PIPELINE_READY);
  }

  // The device starts again: nothing more is awaited from the one before.
  late_start();
  assert(ivo_gpu3d_pipeline_create(1, 7, desc, 16) == 1);
  send_report(1, 10, 1, 0, 0, 0, 0, NULL, NULL, NULL, NULL);
  send_report(1, 11, 0, 0, 0, 0, 0, NULL, NULL, NULL, NULL);
  assert(outside_count == 1 && outside_log[0].kind == 22);
  assert(ivo_gpu3d_pipeline_status(7) == IVO_G3D_PIPELINE_FAILED && ivo_g.g3d_late.count == 0);
  // And so if the connection does, to a device without the bit: that one is sent the op it knows.
  late_end();
  fake_epoch = 2;
  ivo_restart();
  send_report(2, 12, 0, 0, 0, 0, 0, NULL, NULL, NULL, NULL);
  assert(ivo_gpu3d_pipeline_create(1, 7, desc, 16) == 1);
  assert(ivo_g.unacked_ops.items[ivo_g.unacked_ops.count - 1U].op.kind == IV_OP_G3D_PIPELINE);
  send_report(2, 12, ivo_g.next_op_seq, 0, 0, 0, 0, NULL, NULL, NULL, NULL);
  assert(ivo_gpu3d_pipeline_status(7) == IVO_G3D_PIPELINE_READY);
}

// Reads ivo_gpu3d_last_error after each way a call is refused: ui draws a pass again only if it was refused as one that
// waits.
static void test_late_pipeline_pass(void) {
  const uint8_t desc[16] = {1}, vertices[16] = {0};
  late_start();
  assert(ivo_gpu3d_buffer_create(1, 2, 0, vertices, 16) == 1);  // op 1
  assert(ivo_gpu3d_pipeline_create(1, 4, desc, 16) == 1);       // op 2
  size_t queued = ivo_g.unacked_ops.count;
  assert(run_pass(4) == 0 && ivo_gpu3d_last_error() == MB_GPU3D_ERR_WAITS);  // not sent yet
  send_report(1, 10, 2, 0, 0, 0, 0, NULL, NULL, NULL, NULL);
  assert(run_pass(4) == 0 && ivo_gpu3d_last_error() == MB_GPU3D_ERR_WAITS);  // compiling
  assert(queued == 2 && ivo_g.unacked_ops.count == 0);                      // nothing of it is sent

  // Whatever else is wrong with the pass comes first: waiting would not mend it.
  uint8_t bytes[108];
  int n = (int)pass_with(bytes, 4);
  assert(ivo_gpu3d_pass_run(1, 11, 0, 16, 0, bytes, n) == 0 && ivo_gpu3d_last_error() == MB_GPU3D_ERR_INVALID);
  assert(ivo_gpu3d_pass_run(1, 11, 16, 16, IV_G3D_TARGET_DEPTH, bytes, n - 4) == 0);
  assert(ivo_gpu3d_last_error() == MB_GPU3D_ERR_INVALID);
  wr32_le(bytes + 56, 77U);  // no such buffer
  assert(ivo_gpu3d_pass_run(1, 11, 16, 16, IV_G3D_TARGET_DEPTH, bytes, n) == 0);
  assert(ivo_gpu3d_last_error() == MB_GPU3D_ERR_INVALID);
  assert(run_pass(5) == 0 && ivo_gpu3d_last_error() == MB_GPU3D_ERR_INVALID);  // no such pipeline

  // The other calls: refused for good, or for now.
  assert(ivo_gpu3d_buffer_create(1, 3, 9, vertices, 16) == 0 && ivo_gpu3d_last_error() == MB_GPU3D_ERR_INVALID);
  assert(ivo_gpu3d_buffer_update(1, 3, 0, vertices, 16) == 0 && ivo_gpu3d_last_error() == MB_GPU3D_ERR_INVALID);
  assert(ivo_gpu3d_sampler_create(1, 3, 9, 0, 0, 0, 0) == 0 && ivo_gpu3d_last_error() == MB_GPU3D_ERR_INVALID);
  assert(ivo_gpu3d_pipeline_create(1, 3, desc, 0) == 0 && ivo_gpu3d_last_error() == MB_GPU3D_ERR_INVALID);

  send_late(2, 1, IV_OP_G3D_PIPELINE_READY, 2, 4);
  assert(run_pass(4) == 1 && ivo_g.unacked_ops.count == 1);
  assert(ivo_g.unacked_ops.items[0].op.kind == IV_OP_G3D_PASS);
  while (ivo_gpu3d_sampler_create(1, 1, 0, 0, 0, 0, 0) == 1) {}
  assert(ivo_gpu3d_last_error() == MB_GPU3D_ERR_FULL);
  assert(run_pass(4) == 0 && ivo_gpu3d_last_error() == MB_GPU3D_ERR_FULL);
  assert(ivo_gpu3d_buffer_create(1, 3, 0, vertices, 16) == 0 && ivo_gpu3d_last_error() == MB_GPU3D_ERR_FULL);
  assert(ivo_gpu3d_buffer_update(1, 2, 0, vertices, 16) == 0 && ivo_gpu3d_last_error() == MB_GPU3D_ERR_FULL);
  assert(ivo_gpu3d_pipeline_create(1, 3, desc, 16) == 0 && ivo_gpu3d_last_error() == MB_GPU3D_ERR_FULL);
  send_report(1, 10, ivo_g.next_op_seq, 0, 0, 1, 0, NULL, NULL, NULL, NULL);

  // Defined again: compiling again, and what it was before is no longer drawn with.
  assert(ivo_gpu3d_pipeline_create(1, 4, desc, 16) == 1);
  assert(run_pass(4) == 0 && ivo_gpu3d_last_error() == MB_GPU3D_ERR_WAITS);
  uint32_t seq = (uint32_t)ivo_g.next_op_seq;
  send_late(seq, 2, IV_OP_FAIL_G3D_OBJECT_CONTENT, seq, 4);
  assert(run_pass(4) == 0 && ivo_gpu3d_last_error() == MB_GPU3D_ERR_INVALID);
  assert(outside_count == 0);
  late_end();
}

// They count as uploads, of which only so much may wait to be sent.
static void test_late_pipeline_uploads(void) {
  static uint8_t desc[IV_G3D_PIPELINE_MAX] = {1};
  late_start();
  size_t each = 0U;
  int id = 1;
  while (ivo_gpu3d_pipeline_create(1, id, desc, (int)sizeof(desc)) == 1) {
    ++id;
    if (!each) each = ivo_g.unacked_op_bytes;
    assert(ivo_g.unacked_g3d_upload_bytes == ivo_g.unacked_op_bytes);
  }
  assert(ivo_gpu3d_last_error() == MB_GPU3D_ERR_FULL && ivo_g.unacked_g3d_upload_bytes <= IVO_MAX_QUEUED_G3D_UPLOAD_BYTES);
  assert(ivo_g.unacked_g3d_upload_bytes + each > IVO_MAX_QUEUED_G3D_UPLOAD_BYTES);
  send_report(1, 10, ivo_g.next_op_seq, 0, 0, 0, 0, NULL, NULL, NULL, NULL);
  assert(ivo_g.unacked_g3d_upload_bytes == 0U);
  late_end();
}

// The device was given all, and its answer can only come with a frame: one is asked for at 100, 200 and then every
// 400 ms, without any surface owing it (which would have it drawn whole), until there is one.
static void test_late_pipeline_timer(void) {
  const uint8_t desc[16] = {1};
  ivo_present_batch batch;
  late_start();
  fake_surface_states[2] = IVO_SURFACE_ACTIVE;
  assert(ivo_gpu3d_pipeline_create(1, 7, desc, 16) == 1);
  ivo_fill(&batch);
  ivo_sent(&batch, batch.op_count, 1);
  send_report(1, 10, 1, 0, 0, 0, 0, NULL, NULL, NULL, NULL);
  const uint32_t delays[] = {100, 100, 200, 400, 400, 400, 400};  // (the first was armed before the device answered)
  for (int i = 0; i < 7; ++i) {
    assert(ivo_g.owed_timer_armed && ivo_owed_timer_delay_ms() == delays[i]);
    fake_pending[1] = fake_pending[2] = false;
    fire_timer_at(timer_count - 1);
    assert(fake_pending[1] && fake_pending[2]);
    assert(ivo_g.owed_timer_armed);  // already, for the frame asked for may never come
    assert(tick_surfaces() == 0U && !ivo_owed(1) && !ivo_owed(2));
  }

  // All paused: it sleeps, and whichever is resumed asks again.
  pause_surface(1), pause_surface(2);
  fire_timer_at(timer_count - 1);
  assert(!ivo_g.owed_timer_armed);
  resume_surface(2);
  assert(ivo_g.owed_timer_armed && fake_pending[2]);
  (void)tick_surfaces();

  // Heard: nothing more is asked for.
  send_late(1, 1, IV_OP_G3D_PIPELINE_READY, 1, 7);
  assert(fake_pending[2]);
  (void)tick_surfaces();
  fire_timer_at(timer_count - 1);
  assert(!ivo_g.owed_timer_armed && !fake_pending[2]);
  // Nor is a dropped one waited for.
  assert(ivo_gpu3d_pipeline_create(1, 7, desc, 16) == 1);
  ivo_gpu3d_pipeline_destroy(1, 7);
  (void)tick_surfaces();
  send_report(1, 10, ivo_g.next_op_seq, 0, 0, 1, 0, NULL, NULL, NULL, NULL);
  (void)tick_surfaces();
  if (ivo_g.owed_timer_armed) fire_timer_at(timer_count - 1);
  assert(!ivo_g.owed_timer_armed);
  late_end();
}


// ---- A device that does not compile late: everything as before there was such a thing ----
//
// 200,000 calls in an order drawn from a fixed seed, and all that comes of them (every op as it goes on the wire, every
// timer, frame asked for, event and return value) in one sum. It was taken from remote_ops.c before it knew
// IV_G3D_CAP_LATE_PIPELINES. A change meant for these devices too changes it: take it anew then.
static const uint64_t TRACE_SUM = 0xf1d60b277b615bb1ULL;

static uint64_t trace_sum;
static bool tracing;
static void trace_bytes(const void *bytes, size_t n) {
  const uint8_t *p = (const uint8_t *)bytes;
  for (size_t i = 0; i < n; ++i) trace_sum = (trace_sum ^ p[i]) * 0x100000001b3ULL;
}
static void trace_int(uint64_t v) {
  if (!tracing) return;
  uint8_t b[8];
  wr64_le(b, v);
  trace_bytes(b, 8);
}
static uint32_t trace_random(uint32_t below) {
  static uint32_t x = 0;
  if (x == 0U) x = 0x2545f491U;
  x ^= x << 13;
  x ^= x >> 17;
  x ^= x << 5;
  return x % below;
}
static void trace_op(const iv_op *op) {
  static uint8_t wire[1 << 16];
  const float quad[IV_INSTANCE_FLOATS] = {[2] = 10, [3] = 10, [11] = 1};
  iv_frame f = {.struct_size = sizeof(f), .abi_version = IV_WIRE_V2, .capabilities = ALL_CAPS, .epoch = 1,
                .generation = 1, .serial = 2, .base_serial = 1, .surface = 1, .atlas_generation = 1, .width = 16, .height = 16, .scale = 1,
                .logical_width = 16, .logical_height = 16, .instance_count = 1, .op_count = 1, .ops_first_seq = 1,
                .ops = op};
  size_t n = 0;
  assert(iv_wire_encode(&f, quad, IV_INSTANCE_FLOATS, wire, sizeof(wire), &n) == IV_OK);
  trace_bytes(wire, n);
}

static void test_early_device_as_before(void) {
  uint8_t data[64];
  for (size_t i = 0; i < sizeof(data); ++i) data[i] = (uint8_t)(i * 7U);
  reset_harness(ALL_CAPS, 1);
  fake_surface_states[2] = fake_surface_states[3] = IVO_SURFACE_ACTIVE;
  ivo_g.layer_cooldown_base_ms = 20.0;
  trace_sum = 0xcbf29ce484222325ULL;
  tracing = true;
  uint64_t instance = 10, applied = 0, fails = 0;
  uint32_t ops_seen = 0, passes = 0;
  for (int step = 0; step < 200000; ++step) {
    uint32_t what = trace_random(20), id = 1U + trace_random(4);
    int wid = 1 + (int)trace_random(3);
    if (what < 2) {
      trace_int((uint64_t)ivo_gpu3d_buffer_create(wid, (int)id, 0, data, 16 + 4 * (int)trace_random(12)));
    } else if (what == 2) {
      int offset = 4 * (int)trace_random(6), len = 4 + (int)trace_random(9);
      trace_int((uint64_t)ivo_gpu3d_buffer_update(wid, (int)id, offset, data, len));
    } else if (what == 3) {
      if (trace_random(3) == 0U) ivo_gpu3d_buffer_destroy(wid, (int)id);
      else trace_int((uint64_t)ivo_gpu3d_sampler_create(wid, (int)id, (int)trace_random(4), 0, 0, 0, 0));
    } else if (what < 7) {
      data[0] = (uint8_t)trace_random(4);
      trace_int((uint64_t)ivo_gpu3d_pipeline_create(wid, (int)id, data, 1 + (int)trace_random(32)));
    } else if (what == 7) {
      ivo_gpu3d_pipeline_destroy(wid, (int)id);
    } else if (what < 10) {
      uint8_t bytes[108];
      size_t n = pass_with(bytes, id);
      wr32_le(bytes + 56, 1U + trace_random(4));
      int ran = ivo_gpu3d_pass_run(wid, 11, 16, 16 * (int)trace_random(9), IV_G3D_TARGET_DEPTH, bytes, (int)n);
      trace_int((uint64_t)ran);
      passes += (uint32_t)ran;
    } else if (what < 13) {
      if (fake_surface_states[wid] != IVO_SURFACE_ACTIVE) continue;
      fake_pending[wid] = false;
      ivo_present_batch batch;
      ivo_fill(&batch);
      trace_int(batch.ops_first_seq);
      for (uint32_t i = 0; i < batch.op_count; ++i) trace_op(&batch.ops[i]);
      ops_seen += batch.op_count;
      bool arrives = trace_random(4) != 0U;
      if (arrives && batch.op_count > 0U) applied = batch.ops_first_seq + batch.op_count - 1U;
      ivo_sent(&batch, batch.op_count, wid);
    } else if (what < 16) {
      uint32_t reasons[2], seqs[2], kinds[2], ids[2], n = trace_random(4) == 0U ? 1U + trace_random(2) : 0U;
      for (uint32_t i = 0; i < n; ++i) {
        reasons[i] = trace_random(6) == 0U ? IV_OP_FAIL_G3D_OBJECT_INTERNAL : IV_OP_FAIL_G3D_OBJECT_CONTENT;
        seqs[i] = (uint32_t)applied - trace_random(3);
        kinds[i] = 1U + trace_random(3);
        ids[i] = 1U + trace_random(4);
      }
      fails += n + (trace_random(50) == 0U ? 1U : 0U);
      if (trace_random(300) == 0U) ++instance, applied = 0, fails = 0, n = 0;
      send_report(1, instance, applied, 0, 0, fails, n, reasons, seqs, kinds, ids);
    } else if (what == 16) {
      for (int i = 0; i < timer_count; ++i) {
        if (!timers[i].fired) {
          fire_timer_at(i);
          break;
        }
      }
      int kept = 0;
      for (int i = 0; i < timer_count; ++i) {
        if (!timers[i].fired) timers[kept++] = timers[i];
      }
      timer_count = kept;
    } else if (what == 17) {
      if (fake_surface_states[wid] == IVO_SURFACE_ACTIVE) pause_surface(wid);
      else resume_surface(wid);
      trace_int(ivo_owed(wid));
    } else if (what == 18) {
      fake_now_ms += (double)trace_random(40);
      if (trace_random(8) == 0U) ivo_gpu3d_reset(wid);
    } else {
      for (int i = 1; i <= 4; ++i) trace_int((uint64_t)ivo_gpu3d_pipeline_status(i));
      trace_int((uint64_t)ivo_gpu3d_caps());
      assert(ivo_gpu3d_last_error() == MB_GPU3D_ERR_NONE);  // (as ui took it: no host told it more)
    }
  }
  tracing = false;
  ivo_g.layer_cooldown_base_ms = 2000.0;
  assert(ops_seen > 10000U && passes > 1000U);
  if (trace_sum != TRACE_SUM) fprintf(stderr, "sum 0x%016llx, %u ops, %u passes\n", (unsigned long long)trace_sum, ops_seen, passes);
  assert(trace_sum == TRACE_SUM);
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
  test_program_failure_settle();
  assert_no_leaked_blobs();
  test_layer_render_logical_size();
  assert_no_leaked_blobs();
  test_head_settle_and_helpers();
  assert_no_leaked_blobs();
  test_pipeline_status();
  assert_no_leaked_blobs();
  test_pipeline_report_lost();
  assert_no_leaked_blobs();
  test_pipeline_retry_handoff();
  test_pipeline_report_handoff();
  for (int device = 0; device < PM_DEVICES; ++device) test_pipeline_every_case(device);
  assert_no_leaked_blobs();
  test_early_device_as_before();
  assert_no_leaked_blobs();
  test_late_pipeline_status();
  assert_no_leaked_blobs();
  test_late_pipeline_pass();
  test_late_pipeline_uploads();
  assert_no_leaked_blobs();
  test_late_pipeline_timer();
  assert_no_leaked_blobs();
  puts("remote_ops_test ok");
  return 0;
}
