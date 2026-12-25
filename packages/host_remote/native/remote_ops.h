// Platform-neutral V2 operation stream state machine of the remote host: unacknowledged op queue,
// shader/layer/mesh/3D/import admission and mirrors, report processing and re-entrancy FIFO,
// per-layer failure cooldowns, throttled resets and owed-surface retry timers. Plain C11 (no OS
// headers) so the AppKit host (remote.m), windowless hosts and native C tests compile one copy.
// Nothing here is exported: all symbols are internal to the host library.
#ifndef IV_REMOTE_OPS_H
#define IV_REMOTE_OPS_H

#include "iv_remote.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// ---- Constants ----

enum {
  IVO_MAX_UNACKED_OPS = 1024,
  IVO_MAX_QUEUED_OP_BYTES = 16 * 1024 * 1024,
  IVO_MAX_QUEUED_G3D_UPLOAD_BYTES = 12 * 1024 * 1024,
  IVO_MAX_QUEUED_OPS_REPORTS = 64,
};

enum {
  IVO_TIMER_RESET = 1,
  IVO_TIMER_OWED = 2,
};

enum {
  IVO_SURFACE_NONE = 0,
  IVO_SURFACE_PAUSED = 1,
  IVO_SURFACE_ACTIVE = 2,
};

enum {
  IVO_SHRINK_NO_OPS = 0,    // the frame carries no ops: the host goes on to evict an image
  IVO_SHRINK_REPLACED = 1,  // the head op was replaced in place by a LAYER_DROP: retry, frame fields untouched
  IVO_SHRINK_HALVE = 2,     // the host halves its frame's op count, then retries
};

// ---- Reference-counted byte buffer ----

typedef struct ivo_blob {
  uint32_t refs;
  size_t len;
  uint8_t *data;
} ivo_blob;

ivo_blob *ivo_blob_new(const void *src, size_t len);
ivo_blob *ivo_blob_new_uninit(size_t len);
ivo_blob *ivo_blob_retain(ivo_blob *b);
void ivo_blob_release(ivo_blob *b);

// ---- Typed tables ----

typedef struct {
  uint32_t *items;
  size_t count;
  size_t cap;
} ivo_u32_set;

typedef struct {
  int *items;
  size_t count;
  size_t cap;
} ivo_i32_set;

typedef struct {
  uint32_t id;
  uint64_t def_seq;
  ivo_blob *source;
} ivo_prog_entry;

typedef struct {
  ivo_prog_entry *items;
  size_t count;
  size_t cap;
} ivo_prog_map;

typedef struct {
  uint32_t layer_id;
  bool persistent;
  bool owed_reset;
  bool deferred;
  double until_ms;
  double settle_at_ms;
  double cooldown_ms;
  double last_fail_ms;
  uint64_t blocked_at_seq;
} ivo_blocked_layer;

typedef struct {
  ivo_blocked_layer *items;
  size_t count;
  size_t cap;
} ivo_blocked_map;

typedef struct {
  uint32_t id;
  uint32_t usage;
  uint32_t total_length;
  ivo_blob *shadow;  // NULL when total_length > IV_G3D_SHADOW_MAX
} ivo_g3d_buffer;

typedef struct {
  ivo_g3d_buffer *items;
  size_t count;
  size_t cap;
} ivo_g3d_buffer_map;

typedef struct {
  uint32_t key;
  uint64_t value;
} ivo_u64_entry;

typedef struct {
  ivo_u64_entry *items;
  size_t count;
  size_t cap;
} ivo_u64_map;

typedef struct {
  uint64_t seq;
  iv_op op;
  ivo_blob *source;
  size_t wire_bytes;
} ivo_queued_op;

typedef struct {
  ivo_queued_op *items;
  size_t count;
  size_t cap;
} ivo_op_queue;

typedef struct {
  int request;
  int state;
  uint64_t seq;
  uint32_t layer;
  bool muted;
} ivo_import;

typedef struct {
  ivo_import *items;
  size_t count;
  size_t cap;
} ivo_import_queue;

typedef struct {
  ivo_blob **items;  // NULL slot represents an empty/malformed report queued for FIFO drain
  size_t count;
  size_t cap;
} ivo_report_queue;

// ---- Global op-stream state (one process-wide instance, not exported) ----

typedef struct {
  uint32_t abi_version;
  uint32_t shader_lang;
  uint32_t caps;
  uint64_t live_bytes;

  ivo_prog_map shader_programs;
  ivo_u32_set enqueued_programs;
  ivo_u32_set failed_programs;
  ivo_u32_set layers_sent;
  ivo_blocked_map blocked_layers;

  ivo_g3d_buffer_map g3d_buffers;
  ivo_u32_set g3d_samplers;
  ivo_u64_map g3d_pipelines;  // id -> seq of its latest define op
  ivo_u32_set g3d_failed_buffers;
  ivo_u32_set g3d_failed_samplers;
  ivo_u32_set g3d_failed_pipelines;
  ivo_u32_set g3d_late;  // pipelines whose result comes in a report after the one that acknowledges them
  int g3d_error;         // why the last 3D call was refused (MB_GPU3D_ERR_*)
  size_t g3d_live_buffer_bytes;
  ivo_u64_map g3d_layer_rt_bytes;
  ivo_u32_set g3d_layer_special_target;
  size_t g3d_live_rt_bytes;
  size_t unacked_g3d_upload_bytes;
  uint64_t g3d_reset_seq;
  uint64_t g3d_ending_seq;  // acknowledged as a report last asked for a reset: what is defined up to here ends with it
  uint32_t g3d_runtime_caps;

  ivo_op_queue unacked_ops;
  ivo_import_queue imports_pending;
  ivo_import_queue imports_settling;

  bool in_ops_report;
  bool ops_report_overflow;
  ivo_report_queue queued_ops_reports;

  int import_next_request;  // never reset
  bool epoch_ops_sent;
  uint64_t stream_gen;

  ivo_i32_set owed_surfaces;
  bool owed_timer_armed;
  uint64_t owed_timer_gen;
  uint64_t owed_last_acked_seq;
  uint64_t owed_timer_fires;
  uint64_t owed_timer_stale_fires;
  uint32_t owed_idle_fires;
  uint32_t owed_timer_inflight;
  uint32_t owed_timer_last_delay_ms;

  double reset_cooldown_ms;
  double reset_cooldown_until_ms;
  double reset_last_sent_ms;
  double reset_delayed_at_ms;
  double reset_timer_target_ms;
  bool reset_pending_tail;
  uint64_t reset_timer_gen;
  uint64_t layer_event_seq;
  double layer_cooldown_base_ms;
  double layer_cooldown_max_ms;
  double clock_override_ms;  // 0 in production; written only by test cooldown helper

  size_t unacked_op_bytes;
  uint64_t next_op_seq;
  uint64_t acked_op_seq;
  uint64_t sent_op_seq;
  uint64_t dev_instance;
  uint64_t dev_content_lost;
  uint64_t dev_fail_total;
  uint64_t head_stall_seq;
  uint32_t head_stall_ticks;
} ivo_state;

extern ivo_state ivo_g;

// ---- Link-time host hooks (defined once per host or test binary) ----
//
// now_ms, epoch, surface_state, next_surface (the lowest attached surface above `after`, or 0): plain queries. They must not call back into the core or the application.
// arm_timer: schedules a later, asynchronous call of ivo_timer(which, gen). It must never call ivo_timer before
//   returning. delay_ms is already clamped to [1.0, 86400000.0] by the core; the host only converts units.
// schedule_any, schedule_surface: ask the host to schedule a frame. A paused surface keeps the request until it is
//   resumed. They may run the embedder's wake or diagnostic
//   callback before returning; those callbacks must not re-enter the remote host (see iv_remote.h).
// outside: notifies the application, which may re-enter any entry point of the remote host before the call
//   returns (configure and restart included). The core holds no pointer into its tables across this call.

typedef struct {
  double (*now_ms)(void);
  uint64_t (*epoch)(void);
  int (*surface_state)(int wid);
  int (*next_surface)(int after);
  void (*arm_timer)(int which, double delay_ms, uint64_t gen);
  void (*schedule_any)(int wid);
  void (*schedule_surface)(int wid);
  void (*outside)(int kind, int a, int b);
} ivo_host_fns;

extern const ivo_host_fns ivo_host;

// ---- Frame-local op batch for present ----
//
// op_count and ops_first_seq are the initial values filled by ivo_fill; the live count lives on the host's
// frame across retries and callbacks. filled_count governs blob release in ivo_fill_end / ivo_sent.

typedef struct {
  iv_op ops[IV_MAX_OPS];
  ivo_blob *blobs[IV_MAX_OPS];
  uint32_t filled_count;
  uint32_t op_count;
  uint64_t ops_first_seq;
} ivo_present_batch;

// ---- Core lifecycle & timer / surface hooks ----

// Configures the op stream. When IV_CAP_SHADER is granted in `caps`, `shader_lang` must be
// IV_SHADER_LANG_MSL or IV_SHADER_LANG_HLSL.
void ivo_configure(uint32_t abi_version, uint32_t shader_lang, uint32_t caps, uint32_t gpu3d_caps,
                   uint64_t live_bytes, bool epoch_changed);
void ivo_settle_imports(void);
void ivo_restart(void);
void ivo_tick(void);
void ivo_report(const uint8_t *bytes, size_t length);
void ivo_timer(int which, uint64_t gen);
// Called by a host that cancels a still-armed timer slot before it fires (e.g. a single-slot timer replaced on
// Windows). For IVO_TIMER_OWED, decrements owed_timer_inflight without counting a stale fire or altering armed/gen.
void ivo_timer_cancelled(int which);
void ivo_surface_detached(int wid);
bool ivo_owed(int wid);
// Surface `wid` can tick again. Arms the owed timer if it slept because every surface was paused; true when the surface
// has something to send, so the host schedules it.
bool ivo_resume_owed(int wid);

// Strict RFC 3629 UTF-8 validator for shader source bytes on hosts without Foundation's NSString.
bool ivo_utf8_valid(const char *bytes, size_t len);

// ---- Capability queries ----

bool ivo_shader_enabled(void);
bool ivo_layer_render_enabled(void);
bool ivo_mesh_enabled(void);
bool ivo_gpu3d_enabled(void);
bool ivo_import_enabled(void);

// ---- App-facing op entries ----

int ivo_shader_create(int wid, int id, const char *src, int len);
void ivo_shader_destroy(int id);
int ivo_shader_run(int wid, int prog_id, int layer_id, int w, int h, const double *uniforms, int n_uniforms,
                   const int *tex_ids, int n_tex, int flags);
int ivo_layer_import(int wid, int frame, int layer_id, int w, int h, int flags);
void ivo_layer_destroy(int wid, int layer_id);

bool ivo_layer_render_begin(int layer_id, int pw, int ph, double scale, const float *inst, int count);
bool ivo_layer_render_admit(int layer_id, int pw, int ph);
// Size checks and the copy of the expanded rows. out must be valid, and rows must hold n complete instances
// when n > 0. Returns false when the batch is over a limit or the copy fails; *out stays NULL for an empty
// batch. The caller frees its expansion buffer right after this call.
bool ivo_layer_render_copy(const float *rows, int n, ivo_blob **out);
// Enqueues the op and updates the mirrors. n and inst_data are the ones a successful ivo_layer_render_copy
// produced; the caller's reference to inst_data is consumed on every path.
int ivo_layer_render_commit(int wid, int layer_id, int pw, int ph, double scale, uint32_t atlas_gen, int n,
                            ivo_blob *inst_data);

int ivo_mesh_draw_batch(int wid, int target_layer_id, int phys_w, int phys_h, int clear,
                        const float *verts, int n_verts,
                        const int32_t *indices, int n_indices,
                        const float *cmds, int n_cmds);

int ivo_gpu3d_caps(void);
int ivo_gpu3d_buffer_create(int wid, int id, int usage, const uint8_t *data, int len);
int ivo_gpu3d_buffer_update(int wid, int id, int offset, const uint8_t *data, int len);
void ivo_gpu3d_buffer_destroy(int wid, int id);
int ivo_gpu3d_sampler_create(int wid, int id, int wrap_s, int wrap_t, int mag_f, int min_f, int cmp_f);
void ivo_gpu3d_sampler_destroy(int wid, int id);
int ivo_gpu3d_pipeline_create(int wid, int id, const uint8_t *desc, int desc_len);
void ivo_gpu3d_pipeline_destroy(int wid, int id);
enum { IVO_G3D_PIPELINE_FAILED = -1, IVO_G3D_PIPELINE_PENDING = 0, IVO_G3D_PIPELINE_READY = 1 };
// What the device has said of the pipeline so far. A pending pipeline becomes ready or failed only in ivo_report,
// which asks for a frame when it does.
int ivo_gpu3d_pipeline_status(int id);
// With a device that compiles pipelines late, a pass whose pipeline is still compiling is refused as one that
// waits (MB_GPU3D_ERR_WAITS): ui keeps it and draws it later.
int ivo_gpu3d_pass_run(int wid, int target_layer_id, int phys_w, int phys_h, int flags,
                       const uint8_t *pass_bytes, int pass_len);
void ivo_gpu3d_reset(int wid);
// Why the last ivo_gpu3d_* call was refused (MB_GPU3D_ERR_*). Always MB_GPU3D_ERR_NONE with a device that compiles
// pipelines as it takes them in.
int ivo_gpu3d_last_error(void);
// The app asked for a 3D object no device takes yet.
void ivo_gpu3d_refused(void);

// ---- Present handoffs ----

void ivo_fill(ivo_present_batch *batch);
int ivo_shrink(ivo_present_batch *batch, uint32_t frame_op_count, uint32_t frame_damage_count,
               uint32_t frame_instance_count);
void ivo_sent(ivo_present_batch *batch, uint32_t sent_ops, int wid);
void ivo_fill_end(ivo_present_batch *batch);
bool ivo_is_layer_write_op(const iv_op *op, uint32_t *target_layer_out);
size_t ivo_op_wire_size(const iv_op *op);
void ivo_mark_owed(int wid);
bool ivo_can_replace_head(uint32_t frame_damage_count, uint32_t frame_instance_count);
bool ivo_settle_head_to_drop(uint64_t expected_stream_gen, uint64_t expected_head_seq,
                             bool *request_reset_out, double *settle_at_out);

// ---- Owed-timer test readouts ----

uint64_t ivo_owed_timer_fires(void);
uint64_t ivo_owed_timer_stale_fires(void);
uint32_t ivo_owed_timer_delay_ms(void);
uint32_t ivo_owed_timer_inflight(void);

// ---- Table & state helpers ----

bool ivo_u32_set_has(const ivo_u32_set *s, uint32_t key);
void ivo_u32_set_add(ivo_u32_set *s, uint32_t key);
void ivo_u32_set_remove(ivo_u32_set *s, uint32_t key);
ivo_blocked_layer *ivo_blocked_find(ivo_blocked_map *m, uint32_t layer_id);
void ivo_blocked_clear(ivo_blocked_map *m);
ivo_g3d_buffer *ivo_g3d_buffer_find(ivo_g3d_buffer_map *m, uint32_t id);
bool ivo_is_layer_blocked(int layer_id);
void ivo_request_reset(double not_before);
// Retains source when the op is added to the queue; a drop or reset op that only deduplicates returns true
// without retaining. The caller's reference is untouched either way.
bool ivo_queue_op(const iv_op *op, ivo_blob *source);

#ifdef IVO_TEST_FAULT_INJECT
void ivo_test_fail_recoverable_after(int n);
void ivo_test_fail_bookkeeping_after(int n);
size_t ivo_test_live_blobs(void);
#endif

#ifdef __cplusplus
}
#endif
#endif
