// The remote host on Windows: no window and no Direct3D device. win_text.cpp shapes and rasterizes text into the
// atlas iv_host.c cuts into tiles, and every frame goes to the embedder's sink as an IV_WIRE packet. Surfaces are
// logical: their size comes from iv_remote_resize and their input from the iv_remote_input_* calls. Wire v2 carries
// ordered GPU ops (HLSL custom shaders, offscreen layer_render, 2D mesh batches, and 3D passes) with Report v3
// acknowledgement and failure feedback.
//
// Threads: every entry point runs on the embedder's main thread. Image decoding (a pool of at most three threads),
// timers and mb_app_call from other threads leave their result in an inbox and call the sink's wake; the next
// iv_remote_tick takes it in before it draws.
#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <objbase.h>
#include <wincodec.h>
#include <limits.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <atomic>
#include <deque>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "remote_common.h"
#include "raw_premul.h"
#include "win_orient.h"
#include "gpu3d_exec.h"

// The retained groups (@hostapi.group_set) are kept here, as remote.m keeps them, so the images a frame uses are
// found among the same drawn-out instances it encodes. iv_host.c holds its own copy under the mb_host_group_* names.
#define mb_host_groups_here ivr_win_groups_here
#define mb_host_group_drop ivr_group_drop
#define mb_host_group_set ivr_group_set
#define mb_host_ways_here ivr_win_ways_here
#define mb_host_group_way ivr_win_group_way
#define mb_host_self_drive ivr_win_self_drive
#include "groups.h"
#undef mb_host_groups_here
#undef mb_host_group_drop
#undef mb_host_group_set
#undef mb_host_ways_here
#undef mb_host_group_way
#undef mb_host_self_drive

static_assert(IV_G3D_CAP_SUPPORTED == MB_GPU3D_CAP_SUPPORTED &&
              IV_G3D_CAP_MSAA_4X == MB_GPU3D_CAP_MSAA_4X &&
              IV_G3D_CAP_FLOAT_TARGETS == MB_GPU3D_CAP_FLOAT_TARGETS &&
              IV_G3D_CAP_FLOAT_MSAA == MB_GPU3D_CAP_FLOAT_MSAA &&
              IV_G3D_CAP_DEPTH_SAMPLE == MB_GPU3D_CAP_DEPTH_SAMPLE &&
              IV_G3D_CAP_DEPTH_RESOLVE_4X == MB_GPU3D_CAP_DEPTH_RESOLVE_4X &&
              IV_G3D_CAP_BGRA8_TARGETS == MB_GPU3D_CAP_BGRA8_TARGETS,
              "wire 3D cap bits must match gpu3d_exec.h");
static_assert(IV_G3D_TARGET_FLOAT16 == MB_GPU3D_TARGET_FLOAT16 &&
              IV_G3D_TARGET_DEPTH == MB_GPU3D_TARGET_DEPTH &&
              IV_G3D_TARGET_MSAA_4X == MB_GPU3D_TARGET_MSAA_4X &&
              IV_G3D_TARGET_MIPMAPS == MB_GPU3D_TARGET_MIPMAPS,
              "wire 3D target flag bits must match gpu3d_exec.h");

extern "C" {
// The app's side (remote.pion).
void ivr_frame(int, double, double, double, double);
void ivr_pointer(int, int, double, double, int);
void ivr_wheel(int, double, double, double, double, int);
void ivr_key(int, int, int);
void ivr_text(int, int, const char *, int, int, int);
void ivr_outside(int, int, int);
void ivr_state(int);
void ivr_shader_sync(int);
void ivr_mesh_sync(int);
void ivr_gpu3d_sync(int);
void ivr_import_sync(int);
// The text's (win_text.cpp) and the atlas's (iv_host.c).
int32_t mb_render_atlas_lost_bumps(void);
int32_t mb_text_generation_now(void);
// win_text.cpp's refusals, kept for each surface (as win.h's mb_text_refusals): one surface's refused glyphs ask for
// one frame, and another surface's frame drawn whole never asks again for them.
typedef struct {
  int in_frame, asked;
} mb_text_refusals;
void mb_text_window(mb_text_refusals *r);
// iv_layout.h's (that header's inline C is not C++).
iv_result iv_layout_encode(iv_host *host, const iv_frame *frame, const float *instances, size_t floats,
                           uint8_t *packet, size_t capacity, size_t *written, iv_gpu_lease *lease);
}

enum {
  MaxSurfaces = 32,
  MaxImages = 2048,
  MaxDeadlines = 256,
  DecodeThreads = 3,
  MaxUnackedOps = 1024,
  MaxQueuedOpBytes = 16 * 1024 * 1024,
  MaxQueuedG3dUploadBytes = 12 * 1024 * 1024,
  MaxQueuedOpsReports = 64
};
static const size_t MaxDecodedBytes = (size_t)32 * IV_MAX_BYTES;

struct Surface {
  int wid, clear, flags, focused, pending, full, paused, atlas_retry, pressing, drag_asked;
  iv_host *host;
  double layout_w, layout_h;
  iv_bounds target_bounds;
  iv_remote_slot_state frames;
  std::map<int, uint64_t> bound;  // images bound to the host: id -> the last frame that used it
  uint64_t image_frame_seq;
  unsigned image_drops, buttons;  // buttons: the pointer buttons held (bit per button)
  std::set<int> keys;             // the keys held
  std::vector<std::string> actions;
  std::string ax_message;
  std::vector<double> hit_rects;
  iv_remote_unhandled_key_fn unhandled;
  iv_remote_unhandled_key_handler_fn handler;
  void *handler_context;
  mb_text_refusals text_refusals;
};

struct Image {
  int state, w, h, ow, oh;  // state: 0 decoding, 1 ready, -1 failed
  uint64_t token;
  uint8_t *px;  // BGRA premultiplied
  size_t len;
};

struct QueuedOp {
  uint64_t seq;
  iv_op op;
  std::vector<uint8_t> storage;
  size_t wire_bytes;
};

struct BlockedLayer {
  double cooldown_ms, until_ms, last_fail_ms, settle_at_ms;
  uint64_t blocked_at_seq;
  bool persistent, owed_reset, deferred;
};

struct G3dBufferInfo {
  uint32_t usage;
  uint32_t total_length;
  std::vector<uint8_t> shadow;
  bool has_shadow;
};

// What another thread leaves for the main thread: a call (mb_app_call) or a decoded image.
struct Job;
struct Mail {
  Mail *next;
  void (*fn)(void *);
  void *arg;
  Job *job;
};
struct Job {
  Mail mail;
  int id, limit;
  uint8_t *data;
  size_t n;
  Image out;  // the decoded picture (out.px NULL: none), out.token the image it is for
};

static iv_remote_sink sink;
static uint32_t sink_caps;
static uint64_t sink_live_bytes = IV_GPU_LIVE_BYTES;
static uint64_t epoch, generation;
static int configured;
static Surface *surfaces[MaxSurfaces + 1];  // by id, 1..MaxSurfaces
static std::vector<Surface *> *doomed;      // detached while in use: freed once no call is under way
static Surface *current, *drawing;
static iv_frame frame;
static int32_t frame_lost, frame_text_gen;
static int32_t last_frame_lost, last_frame_text_gen;
static uint32_t last_frame_atlas_gen;
static iv_result result;
static int ticking, busy, scheduled_in_tick, scheduled_external, modifiers, hovered;
static double event_ms = -1;
static std::atomic<DWORD> main_thread;  // set as the host is configured or a surface attached
static iv_remote_input_v1 input_cb;
static iv_remote_diag_fn diagnostic_fn;
static void *diagnostic_context;

struct G3dLayerRtInfo {
  int w, h;
  bool f16, mips;
  size_t rt_bytes;
};

// Wire v2 GPU ops & report state
static std::map<uint32_t, std::string> shader_programs;
static std::map<uint32_t, uint64_t> program_def_seq;
static std::set<uint32_t> enqueued_programs, failed_programs, layers_sent;
static std::map<uint32_t, BlockedLayer> blocked_layers;
static std::map<uint32_t, G3dBufferInfo> g3d_buffers;
static std::set<uint32_t> g3d_samplers, g3d_pipelines;
static std::set<uint32_t> g3d_failed_buffers, g3d_failed_samplers, g3d_failed_pipelines;
static size_t g3d_live_buffer_bytes;
static std::map<uint32_t, G3dLayerRtInfo> g3d_layer_rt;
static size_t g3d_live_rt_bytes;
static size_t unacked_g3d_upload_bytes;
static uint64_t g3d_reset_seq;
static uint32_t g3d_runtime_caps;
static std::deque<QueuedOp> unacked_ops;
static size_t unacked_op_bytes;
static uint64_t next_op_seq, acked_op_seq, sent_op_seq;
static uint64_t dev_instance, dev_content_lost, dev_fail_total;
static bool epoch_ops_sent;
static uint64_t stream_gen;
static bool in_ops_report, ops_report_overflow;
static std::deque<std::vector<uint8_t>> queued_ops_reports;
static std::set<int> owed_surfaces;
static bool owed_timer_armed;
static uint64_t owed_timer_gen, owed_last_acked_seq, owed_timer_fires, owed_timer_stale_fires;
static uint32_t owed_idle_fires, owed_timer_inflight, owed_timer_last_delay_ms;
static double reset_cooldown_ms = 2000.0, reset_cooldown_until_ms, reset_last_sent_ms;
static double reset_delayed_at_ms, reset_timer_target_ms;
static bool reset_pending_tail;
static uint64_t reset_timer_gen, layer_event_seq;
static double layer_cooldown_base_ms = 2000.0;
static double layer_cooldown_max_ms = 64000.0;

static std::map<int, Image *> *images;
static int next_image;
static uint64_t next_token;
static size_t queued_bytes;
static std::atomic<size_t> decoded_bytes;
static PTP_POOL decode_pool;
static TP_CALLBACK_ENVIRON decode_env;

// Another thread wakes the sink only while a surface is attached: after the last detach the embedder may free the
// sink's context, so the last detach waits out every wake under way (inbox_idle) and lets no other begin.
static SRWLOCK inbox_lock = SRWLOCK_INIT;
static CONDITION_VARIABLE inbox_idle = CONDITION_VARIABLE_INIT;
static Mail *inbox, **inbox_tail = &inbox;
static int inbox_all, inbox_wake_live, inbox_wake_inflight;
static void (*inbox_wake)(void *);
static void *inbox_wake_context;

struct Deadline {
  double at, since;
  uint64_t gen;
  int wid;  // 0: request_all; >0: starvation check; -1: owed_timer; -2: reset_timer
};
static Deadline deadlines[MaxDeadlines + 2];
static int deadline_count;
static PTP_TIMER timer;

static Surface *surface(int id) { return id > 0 && id <= MaxSurfaces ? surfaces[id] : NULL; }
static int on_main(void) {
  DWORD t = main_thread.load(std::memory_order_relaxed);
  return t && GetCurrentThreadId() == t;
}

extern "C" double ivr_now(void) {
  static LARGE_INTEGER hz;
  LARGE_INTEGER t;
  if (!hz.QuadPart) QueryPerformanceFrequency(&hz);
  QueryPerformanceCounter(&t);
  return (double)t.QuadPart * 1000.0 / (double)hz.QuadPart;
}

static double layer_now_ms(void) { return ivr_now(); }

static void diagnose(Surface *s, int kind, int detail, double elapsed) {
  if (diagnostic_fn) diagnostic_fn(diagnostic_context, s->wid, kind, detail, elapsed);
}
void iv_remote_set_diagnostic(iv_remote_diag_fn callback, void *context) {
  diagnostic_fn = callback;
  diagnostic_context = context;
}

static bool shader_enabled(void) {
  return sink.abi_version >= IV_WIRE_V2 && (sink_caps & IV_CAP_SHADER) != 0;
}
static bool layer_render_enabled(void) {
  return sink.abi_version >= IV_WIRE_V2 && (sink_caps & IV_CAP_SHADER) != 0 && (sink_caps & IV_CAP_LAYER) != 0;
}
static bool mesh_enabled(void) {
  return sink.abi_version >= IV_WIRE_V2 && (sink_caps & IV_CAP_SHADER) != 0 && (sink_caps & IV_CAP_MESH) != 0;
}
static bool gpu3d_enabled(void) {
  return sink.abi_version >= IV_WIRE_V2 &&
         (sink_caps & (IV_CAP_SHADER | IV_CAP_LAYER | IV_CAP_GPU3D)) ==
             (IV_CAP_SHADER | IV_CAP_LAYER | IV_CAP_GPU3D);
}

static int is_valid_utf8(const uint8_t *s, size_t n) {
  size_t i = 0;
  while (i < n) {
    uint8_t c = s[i];
    if (c < 0x80) i += 1;
    else if ((c & 0xe0) == 0xc0) {
      if (i + 1 >= n || (s[i + 1] & 0xc0) != 0x80) return 0;
      uint32_t cp = ((uint32_t)(c & 0x1f) << 6) | (uint32_t)(s[i + 1] & 0x3f);
      if (cp < 0x80) return 0;
      i += 2;
    } else if ((c & 0xf0) == 0xe0) {
      if (i + 2 >= n || (s[i + 1] & 0xc0) != 0x80 || (s[i + 2] & 0xc0) != 0x80) return 0;
      uint32_t cp = ((uint32_t)(c & 0x0f) << 12) | ((uint32_t)(s[i + 1] & 0x3f) << 6) | (uint32_t)(s[i + 2] & 0x3f);
      if (cp < 0x800 || (cp >= 0xd800 && cp <= 0xdfff)) return 0;
      i += 3;
    } else if ((c & 0xf8) == 0xf0) {
      if (i + 3 >= n || (s[i + 1] & 0xc0) != 0x80 || (s[i + 2] & 0xc0) != 0x80 || (s[i + 3] & 0xc0) != 0x80)
        return 0;
      uint32_t cp = ((uint32_t)(c & 0x07) << 18) | ((uint32_t)(s[i + 1] & 0x3f) << 12) |
                    ((uint32_t)(s[i + 2] & 0x3f) << 6) | (uint32_t)(s[i + 3] & 0x3f);
      if (cp < 0x10000 || cp > 0x10ffff) return 0;
      i += 4;
    } else return 0;
  }
  return 1;
}

static uint32_t rd32_le(const uint8_t *p) {
  return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static uint64_t rd64_le(const uint8_t *p) { return (uint64_t)rd32_le(p) | ((uint64_t)rd32_le(p + 4) << 32); }

// ---- The inbox, the timer ----

static void post(Mail *m, int all) {
  AcquireSRWLockExclusive(&inbox_lock);
  if (m) {
    *inbox_tail = m;
    inbox_tail = &m->next;
  }
  if (all) inbox_all = 1;
  void (*wake)(void *) = inbox_wake_live ? inbox_wake : NULL;
  void *context = inbox_wake_context;
  if (wake) ++inbox_wake_inflight;
  ReleaseSRWLockExclusive(&inbox_lock);
  if (!wake) return;
  wake(context);
  AcquireSRWLockExclusive(&inbox_lock);
  if (!--inbox_wake_inflight) WakeAllConditionVariable(&inbox_idle);
  ReleaseSRWLockExclusive(&inbox_lock);
}

static void wakes_from_threads(int live) {
  if (!live && timer) {
    SetThreadpoolTimer(timer, NULL, 0, 0);
    WaitForThreadpoolTimerCallbacks(timer, TRUE);
  }
  AcquireSRWLockExclusive(&inbox_lock);
  inbox_wake_live = live;
  while (!live && inbox_wake_inflight) SleepConditionVariableSRW(&inbox_idle, &inbox_lock, INFINITE, 0);
  inbox_wake = live ? sink.wake : NULL;
  inbox_wake_context = live ? sink.context : NULL;
  ReleaseSRWLockExclusive(&inbox_lock);
}

static VOID CALLBACK timer_fired(PTP_CALLBACK_INSTANCE, PVOID, PTP_TIMER) { post(NULL, 0); }

static void arm_timer(void) {
  if (!deadline_count) {
    if (timer) SetThreadpoolTimer(timer, NULL, 0, 0);
    return;
  }
  if (!timer && !(timer = CreateThreadpoolTimer(timer_fired, NULL, NULL))) return;
  double first = deadlines[0].at;
  for (int i = 1; i < deadline_count; i++) first = fmin(first, deadlines[i].at);
  double ms = fmin(fmax(ceil(first - ivr_now()), 1.0), 86400000.0);
  ULARGE_INTEGER due;
  due.QuadPart = (ULONGLONG)(-(LONGLONG)(ms * 10000.0));
  FILETIME ft = {due.LowPart, due.HighPart};
  SetThreadpoolTimer(timer, &ft, 0, 0);
}

// Returns 0 if table is full, 1 if inserted new entry, 2 if updated existing entry.
// Protocol recovery timers (wid < 0) have 2 reserved slots above MaxDeadlines so they can never be starved.
static int add_deadline(double at, int wid, double since, uint64_t gen = 0) {
  int i = 0;
  int normal_count = 0;
  while (i < deadline_count &&
         (wid ? deadlines[i].wid != wid : deadlines[i].wid || fabs(deadlines[i].at - at) >= 1)) {
    if (deadlines[i].wid >= 0) ++normal_count;
    i++;
  }
  if (i == deadline_count) {
    if (wid >= 0 && normal_count >= MaxDeadlines) return 0;
    if (deadline_count >= MaxDeadlines + 2) return 0;
    deadlines[deadline_count++] = {at, since, gen, wid};
    arm_timer();
    return 1;
  }
  if (!wid) at = fmin(at, deadlines[i].at);
  deadlines[i] = {at, since, gen, wid};
  arm_timer();
  return 2;
}

static void schedule(Surface *s);
static unsigned available(Surface *s, double now);
extern "C" void ivr_request_all(void);
static void deliver(Job *j);
static void on_owed_timer(uint64_t gen);
static bool flush_reset_tail(void);

static void drain(void) {
  AcquireSRWLockExclusive(&inbox_lock);
  Mail *order = inbox;
  int all = inbox_all;
  inbox = NULL;
  inbox_tail = &inbox;
  inbox_all = 0;
  ReleaseSRWLockExclusive(&inbox_lock);
  while (order) {
    Mail *next = order->next;
    if (order->job) deliver(order->job);
    else {
      order->fn(order->arg);
      free(order);
    }
    order = next;
  }
  double now = ivr_now();
  for (int i = 0; i < deadline_count;) {
    if (deadlines[i].at > now) {
      i++;
      continue;
    }
    Deadline d = deadlines[i];
    deadlines[i] = deadlines[--deadline_count];
    if (d.wid == 0) {
      all = 1;
    } else if (d.wid == -1) {
      on_owed_timer(d.gen);
    } else if (d.wid == -2) {
      if (d.gen == reset_timer_gen) {
        reset_timer_target_ms = 0;
        flush_reset_tail();
      }
    } else {
      Surface *s = surface(d.wid);
      if (s && s->host && s->pending && !s->paused && s->frames.starved_since_ms == d.since) available(s, now);
    }
  }
  arm_timer();
  if (all) ivr_request_all();
}

static void free_doomed(void) {
  if (busy || !doomed) return;
  for (Surface *s : *doomed) delete s;
  doomed->clear();
}

struct Dispatch {
  Surface *saved;
  double saved_ms;
  Dispatch(Surface *s, int mods, double ms) : saved(current), saved_ms(event_ms) {
    ++busy;
    current = s;
    if (mods >= 0) modifiers = mods & 15;
    if (ms >= 0) event_ms = ms;
  }
  ~Dispatch() {
    current = saved;
    event_ms = saved_ms;
    --busy;
    free_doomed();
  }
};

// ---- Scheduling ----

static unsigned available(Surface *s, double now) {
  unsigned slot;
  double elapsed = 0;
  int events = iv_remote_slots_available(&s->frames, now, &slot, &elapsed);
  if ((events & IV_REMOTE_STARVE_BEGAN) && diagnostic_fn) add_deadline(now + 100, s->wid, now);
  if (events & IV_REMOTE_STARVE_DIAG) diagnose(s, IV_DIAG_SLOT_STARVATION, IV_SLOTS, elapsed);
  return slot;
}

static void schedule(Surface *s) {
  if (!s || !s->host) return;
  s->pending = 1;
  if (s->paused || available(s, ivr_now()) == IV_SLOTS) return;
  int *flag = ticking ? &scheduled_in_tick : &scheduled_external;
  if (!*flag) {
    *flag = 1;
    sink.wake(sink.context);
  }
}

static Surface *pick_surface(int wid) {
  Surface *s = current ? current : (wid > 0 ? surface(wid) : NULL);
  if (!s) {
    for (int i = 1; i <= MaxSurfaces; ++i) {
      if (!surfaces[i]) continue;
      s = surfaces[i];
      if (!s->paused) break;
    }
  }
  return (s && s->host) ? s : NULL;
}

static void schedule_any(int wid) {
  Surface *s = pick_surface(wid);
  if (s && s != drawing) schedule(s);
}

extern "C" {

void ivr_request_all(void) {
  if (!on_main()) return post(NULL, 1);
  for (int i = 1; i <= MaxSurfaces; i++) schedule(surfaces[i]);
}
void ivr_request_surface(int wid) {
  if (wid > 0) schedule(surface(wid));
  else if (current) schedule(current);
  else ivr_request_all();
}
static void wake_now(void) { post(NULL, 1); }
void *ivr_wake_ptr(void) { return (void *)wake_now; }
void ivr_wake_after(double ms) {
  if (!on_main()) return post(NULL, 1);
  add_deadline(ivr_now() + fmin(fmax(ms, 0), 86400000), 0, 0);
}

void mb_host_request_frame(void) {
  if (drawing && on_main()) schedule(drawing);
  else ivr_request_all();
}
int mb_app_call(void (*fn)(void *), void *arg) {
  if (!fn) return 0;
  if (on_main() && !ticking) {
    fn(arg);
    return 1;
  }
  Mail *m = (Mail *)calloc(1, sizeof(Mail));
  if (!m) return 0;
  m->fn = fn;
  m->arg = arg;
  post(m, 0);
  return 1;
}

double ivr_wall(void) {
  FILETIME ft;
  GetSystemTimeAsFileTime(&ft);
  ULARGE_INTEGER t = {{ft.dwLowDateTime, ft.dwHighDateTime}};
  return (double)(t.QuadPart - 116444736000000000ULL) / 10000.0;
}
double ivr_event_time(void) { return event_ms; }
int ivr_mods(void) { return modifiers; }
int ivr_current(void) { return current ? current->wid : 0; }
int ivr_window_state(int id) {
  Surface *s = surface(id);
  return s ? 1 | (s->focused << 1) : 0;
}
void ivr_window_drag(void) {
  if (current && current->pressing) current->drag_asked = 1;
}

}  // extern "C"

// ---- Wire v2 ops queue, cooldowns, owed timer, and device reports (mirrors remote.m) ----

static bool is_layer_write_op(const iv_op *op, uint32_t *target_layer_out, bool *overwrites_out) {
  if (!op) return false;
  uint32_t layer = 0;
  bool overwrites = true;
  if (op->kind == IV_OP_SHADER_RUN) layer = op->u.shader_run.layer;
  else if (op->kind == IV_OP_LAYER_IMPORT) layer = op->u.layer_import.layer;
  else if (op->kind == IV_OP_LAYER_RENDER) layer = op->u.layer_render.layer;
  else if (op->kind == IV_OP_MESH_DRAW) {
    layer = op->u.mesh_draw.layer;
    overwrites = (op->u.mesh_draw.flags & IV_MESH_FLAG_CLEAR) != 0;
  } else if (op->kind == IV_OP_G3D_PASS) {
    layer = op->u.g3d_pass.layer;
    overwrites = (op->u.g3d_pass.data != NULL && op->u.g3d_pass.length >= 4U && rd32_le(op->u.g3d_pass.data) != 0);
  } else return false;
  if (target_layer_out) *target_layer_out = layer;
  if (overwrites_out) *overwrites_out = overwrites;
  return true;
}

static bool is_g3d_upload_op(uint32_t kind) { return kind == IV_OP_G3D_BUFFER || kind == IV_OP_G3D_PIPELINE; }

static bool is_object_def_op(const iv_op *op, uint32_t *obj_id_out) {
  if (op && op->kind == IV_OP_PROGRAM) {
    if (obj_id_out) *obj_id_out = op->u.program.id;
    return true;
  }
  return false;
}

static bool is_layer_write_reason(iv_op_fail_reason reason) {
  return reason == IV_OP_FAIL_LAYER_LIMIT || reason == IV_OP_FAIL_LAYER_BUDGET ||
         reason == IV_OP_FAIL_LAYER_PENDING || reason == IV_OP_FAIL_LAYER_INTERNAL ||
         reason == IV_OP_FAIL_LAYER_CONTENT || reason == IV_OP_FAIL_LAYER_INPUT_MISSING ||
         reason == IV_OP_FAIL_LAYER_IMPORT;
}

static size_t op_wire_size(const iv_op *op) {
  if (op->kind == IV_OP_PROGRAM) return 8U + 12U + op->u.program.length;
  if (op->kind == IV_OP_PROGRAM_DROP) return 8U + 4U;
  if (op->kind == IV_OP_LAYER_DROP) return 8U + 4U;
  if (op->kind == IV_OP_SHADER_RUN) return 8U + 40U + 4U * op->u.shader_run.uniform_count;
  if (op->kind == IV_OP_LAYER_RENDER) return 8U + 24U + (size_t)op->u.layer_render.instance_count * 4U * IV_INSTANCE_FLOATS;
  if (op->kind == IV_OP_MESH_DRAW)
    return 8U + 28U + (size_t)op->u.mesh_draw.vertex_count * (4U * IV_MESH_VERT_FLOATS) +
           (size_t)op->u.mesh_draw.index_count * 4U +
           (size_t)op->u.mesh_draw.command_count * (4U * IV_MESH_CMD_FLOATS);
  if (op->kind == IV_OP_G3D_BUFFER) return 8U + 20U + op->u.g3d_buffer.length;
  if (op->kind == IV_OP_G3D_BUFFER_DROP) return 8U + 4U;
  if (op->kind == IV_OP_G3D_SAMPLER) return 8U + 24U;
  if (op->kind == IV_OP_G3D_SAMPLER_DROP) return 8U + 4U;
  if (op->kind == IV_OP_G3D_PIPELINE) return 8U + 8U + op->u.g3d_pipeline.length;
  if (op->kind == IV_OP_G3D_PIPELINE_DROP) return 8U + 4U;
  if (op->kind == IV_OP_G3D_PASS) return 8U + 20U + op->u.g3d_pass.length;
  if (op->kind == IV_OP_G3D_RESET) return 8U;
  if (op->kind == IV_OP_LAYER_IMPORT) return 8U + 20U;
  return 0;
}

static double layer_refusal_grace_ms(void) {
  return layer_cooldown_base_ms >= 250.0 ? 50.0 : fmin(50.0, 0.2 * layer_cooldown_base_ms);
}

static void recompute_delayed_reset(void) {
  double earliest = 0;
  for (auto &kv : blocked_layers) {
    if (kv.second.owed_reset && (earliest == 0 || kv.second.settle_at_ms < earliest))
      earliest = kv.second.settle_at_ms;
  }
  reset_delayed_at_ms = earliest;
}

static void schedule_reset_timer(void) {
  double due = reset_cooldown_until_ms;
  if (reset_delayed_at_ms > 0 && (due == 0 || reset_delayed_at_ms < due)) due = reset_delayed_at_ms;
  if (due == 0) {
    reset_timer_target_ms = 0;
    return;
  }
  if (reset_timer_target_ms > 0 && reset_timer_target_ms <= due) return;
  uint64_t gen = ++reset_timer_gen;
  double delay_ms = fmin(fmax(due - layer_now_ms(), 1.0), 86400000.0);
  if (add_deadline(ivr_now() + delay_ms, -2, 0, gen) > 0) reset_timer_target_ms = due;
}

static bool emit_reset_now(double now, bool is_tail) {
  if (!shader_enabled()) return false;
  if (is_tail) reset_cooldown_ms = fmin(2.0 * reset_cooldown_ms, layer_cooldown_max_ms);
  else if (reset_last_sent_ms == 0 || now - reset_last_sent_ms >= 2.0 * reset_cooldown_ms)
    reset_cooldown_ms = layer_cooldown_base_ms;
  reset_last_sent_ms = now;
  reset_cooldown_until_ms = now + reset_cooldown_ms;
  reset_pending_tail = false;
  layer_event_seq = next_op_seq;
  if (next_op_seq > g3d_reset_seq) g3d_reset_seq = next_op_seq;
  ivr_outside(22, 0, 0);
  return true;
}

static bool flush_reset_tail(void) {
  double now = layer_now_ms();
  for (auto &kv : blocked_layers)
    if (kv.second.until_ms > 0 && now >= kv.second.until_ms) kv.second.until_ms = 0;
  bool any_delayed_ready = false;
  for (auto &kv : blocked_layers) {
    if (kv.second.owed_reset && now >= kv.second.settle_at_ms) {
      if (kv.second.until_ms > 0) {
        kv.second.settle_at_ms = kv.second.until_ms + layer_refusal_grace_ms();
      } else {
        kv.second.owed_reset = false;
        kv.second.settle_at_ms = 0;
        any_delayed_ready = true;
      }
    }
  }
  bool sent = false;
  if (reset_cooldown_until_ms > 0 && now >= reset_cooldown_until_ms) {
    if (reset_pending_tail) sent = emit_reset_now(now, true);
    else reset_cooldown_until_ms = 0;
  }
  if (any_delayed_ready && !sent) {
    if (reset_cooldown_until_ms == 0) sent = emit_reset_now(now, false);
    else reset_pending_tail = true;
  }
  recompute_delayed_reset();
  schedule_reset_timer();
  return sent;
}

static void request_reset(double not_before) {
  if (!shader_enabled()) return;
  double now = layer_now_ms();
  if (not_before > now) {
    if (reset_delayed_at_ms == 0 || not_before < reset_delayed_at_ms) reset_delayed_at_ms = not_before;
    schedule_reset_timer();
    return;
  }
  if (flush_reset_tail()) return;
  if (reset_cooldown_until_ms == 0) emit_reset_now(now, false);
  else reset_pending_tail = true;
  recompute_delayed_reset();
  schedule_reset_timer();
}

static BlockedLayer &layer_entry(uint32_t layer_id) {
  auto it = blocked_layers.find(layer_id);
  if (it == blocked_layers.end()) {
    BlockedLayer b = {};
    b.cooldown_ms = layer_cooldown_base_ms;
    it = blocked_layers.emplace(layer_id, b).first;
  }
  return it->second;
}

static BlockedLayer *block_layer(uint32_t layer_id, bool persistent) {
  if (!layer_id) return NULL;
  double now = layer_now_ms();
  BlockedLayer &b = layer_entry(layer_id);
  if (b.until_ms > now) {
    if (persistent) b.persistent = true;
    return &b;
  } else if (b.last_fail_ms > 0 && now - b.last_fail_ms >= 2.0 * b.cooldown_ms) {
    b.cooldown_ms = layer_cooldown_base_ms;
  }
  b.persistent = persistent;
  b.until_ms = now + b.cooldown_ms;
  b.cooldown_ms = fmin(2.0 * b.cooldown_ms, layer_cooldown_max_ms);
  b.last_fail_ms = now;
  b.blocked_at_seq = next_op_seq;
  return &b;
}

static bool layer_refuses_write(int layer_id) {
  auto it = blocked_layers.find((uint32_t)layer_id);
  if (it == blocked_layers.end() || it->second.until_ms == 0) return false;
  if (layer_now_ms() >= it->second.until_ms) {
    it->second.until_ms = 0;
    return false;
  }
  if (!it->second.owed_reset) {
    it->second.owed_reset = true;
    it->second.settle_at_ms = it->second.until_ms + layer_refusal_grace_ms();
    request_reset(it->second.settle_at_ms);
  }
  return true;
}

static void clear_layer_owed_reset(int layer_id) {
  auto it = blocked_layers.find((uint32_t)layer_id);
  if (it != blocked_layers.end() && it->second.owed_reset) {
    it->second.owed_reset = false;
    it->second.settle_at_ms = 0;
    recompute_delayed_reset();
  }
}

static size_t guest_layer_tex_bytes(int w, int h, bool f16, bool mips) {
  size_t bpp = f16 ? 8U : 4U;
  size_t total = (size_t)w * (size_t)h * bpp;
  if (mips) {
    uint32_t mw = (uint32_t)w, mh = (uint32_t)h;
    while (mw > 1U || mh > 1U) {
      if (mw > 1U) mw >>= 1;
      if (mh > 1U) mh >>= 1;
      total += (size_t)mw * (size_t)mh * bpp;
    }
  }
  return total;
}

static void g3d_clear_layer_rt_mirror(uint32_t lid) {
  auto it = g3d_layer_rt.find(lid);
  if (it != g3d_layer_rt.end()) {
    g3d_live_rt_bytes = g3d_live_rt_bytes >= it->second.rt_bytes ? (g3d_live_rt_bytes - it->second.rt_bytes) : 0;
    g3d_layer_rt.erase(it);
  }
}

struct OpQueueTx {
  size_t start_size;
  uint64_t start_seq;
  size_t start_bytes;
  size_t start_upload;
  bool active;
  OpQueueTx()
      : start_size(unacked_ops.size()),
        start_seq(next_op_seq),
        start_bytes(unacked_op_bytes),
        start_upload(unacked_g3d_upload_bytes),
        active(true) {}
  void commit() noexcept { active = false; }
  ~OpQueueTx() {
    if (!active) return;
    while (unacked_ops.size() > start_size) unacked_ops.pop_back();
    next_op_seq = start_seq;
    unacked_op_bytes = start_bytes;
    unacked_g3d_upload_bytes = start_upload;
  }
};

static bool queue_op(const iv_op *op, const uint8_t *payload, size_t payload_len) {
  if (iv_wire_op_check(op) != IV_OK) return false;
  size_t bytes = op_wire_size(op);
  if (!bytes) return false;
  bool is_drop = (op->kind == IV_OP_PROGRAM_DROP || op->kind == IV_OP_LAYER_DROP ||
                  op->kind == IV_OP_G3D_BUFFER_DROP || op->kind == IV_OP_G3D_SAMPLER_DROP ||
                  op->kind == IV_OP_G3D_PIPELINE_DROP || op->kind == IV_OP_G3D_RESET);
  if (is_drop) {
    if (op->kind == IV_OP_G3D_RESET) {
      if (!unacked_ops.empty() && unacked_ops.back().op.kind == IV_OP_G3D_RESET) return true;
    } else {
      for (size_t i = unacked_ops.size(); i > 0; --i) {
        const QueuedOp &prev = unacked_ops[i - 1];
        if (op->kind == IV_OP_PROGRAM_DROP) {
          if (prev.op.kind == IV_OP_PROGRAM_DROP && prev.op.u.program_drop.id == op->u.program_drop.id) return true;
          if (prev.op.kind == IV_OP_PROGRAM && prev.op.u.program.id == op->u.program_drop.id) break;
        } else if (op->kind == IV_OP_LAYER_DROP) {
          if (prev.op.kind == IV_OP_LAYER_DROP && prev.op.u.layer_drop.layer == op->u.layer_drop.layer) return true;
          uint32_t pt = 0;
          if (is_layer_write_op(&prev.op, &pt, NULL) && pt == op->u.layer_drop.layer) break;
        } else if (op->kind == IV_OP_G3D_BUFFER_DROP) {
          if (prev.op.kind == IV_OP_G3D_RESET) break;
          if (prev.op.kind == IV_OP_G3D_BUFFER_DROP && prev.op.u.g3d_buffer_drop.id == op->u.g3d_buffer_drop.id)
            return true;
          if (prev.op.kind == IV_OP_G3D_BUFFER && prev.op.u.g3d_buffer.id == op->u.g3d_buffer_drop.id) break;
        } else if (op->kind == IV_OP_G3D_SAMPLER_DROP) {
          if (prev.op.kind == IV_OP_G3D_RESET) break;
          if (prev.op.kind == IV_OP_G3D_SAMPLER_DROP && prev.op.u.g3d_sampler_drop.id == op->u.g3d_sampler_drop.id)
            return true;
          if (prev.op.kind == IV_OP_G3D_SAMPLER && prev.op.u.g3d_sampler.id == op->u.g3d_sampler_drop.id) break;
        } else if (op->kind == IV_OP_G3D_PIPELINE_DROP) {
          if (prev.op.kind == IV_OP_G3D_RESET) break;
          if (prev.op.kind == IV_OP_G3D_PIPELINE_DROP && prev.op.u.g3d_pipeline_drop.id == op->u.g3d_pipeline_drop.id)
            return true;
          if (prev.op.kind == IV_OP_G3D_PIPELINE && prev.op.u.g3d_pipeline.id == op->u.g3d_pipeline_drop.id) break;
        }
      }
    }
  } else {
    if (unacked_ops.size() >= (size_t)MaxUnackedOps) return false;
    if (unacked_op_bytes >= (size_t)MaxQueuedOpBytes || bytes > (size_t)MaxQueuedOpBytes - unacked_op_bytes)
      return false;
    if (is_g3d_upload_op(op->kind) &&
        (unacked_g3d_upload_bytes >= (size_t)MaxQueuedG3dUploadBytes ||
         bytes > (size_t)MaxQueuedG3dUploadBytes - unacked_g3d_upload_bytes))
      return false;
  }
  try {
    QueuedOp item;
    item.seq = next_op_seq + 1;
    item.op = *op;
    item.wire_bytes = bytes;
    if (payload && payload_len) {
      item.storage.assign(payload, payload + payload_len);
      const uint8_t *base = item.storage.data();
      if (op->kind == IV_OP_PROGRAM) item.op.u.program.source = (const char *)base;
      else if (op->kind == IV_OP_LAYER_RENDER) item.op.u.layer_render.instances = (const float *)base;
      else if (op->kind == IV_OP_MESH_DRAW) {
        size_t vb = (size_t)op->u.mesh_draw.vertex_count * (4U * IV_MESH_VERT_FLOATS);
        size_t ib = (size_t)op->u.mesh_draw.index_count * 4U;
        item.op.u.mesh_draw.verts = (const float *)base;
        item.op.u.mesh_draw.indices = (const uint32_t *)(base + vb);
        item.op.u.mesh_draw.cmds = (const float *)(base + vb + ib);
      } else if (op->kind == IV_OP_G3D_BUFFER) item.op.u.g3d_buffer.data = base;
      else if (op->kind == IV_OP_G3D_PIPELINE) item.op.u.g3d_pipeline.data = base;
      else if (op->kind == IV_OP_G3D_PASS) item.op.u.g3d_pass.data = base;
    }
    unacked_ops.push_back(std::move(item));
    next_op_seq = unacked_ops.back().seq;
    unacked_op_bytes += bytes;
    if (is_g3d_upload_op(op->kind)) unacked_g3d_upload_bytes += bytes;
    return true;
  } catch (...) {
    return false;
  }
}

static bool has_active_owed_surface(void) {
  for (int wid : owed_surfaces) {
    Surface *s = surface(wid);
    if (s && s->host && !s->paused) return true;
  }
  return false;
}

static void arm_owed_timer(void) {
  if (owed_timer_armed || !has_active_owed_surface()) return;
  uint64_t gen = owed_timer_gen;
  uint32_t shift = owed_idle_fires < 6 ? owed_idle_fires : 6;
  uint32_t delay_ms = 100U << shift;
  int added = add_deadline(ivr_now() + (double)delay_ms, -1, 0, gen);
  if (added <= 0) return;
  owed_timer_armed = true;
  owed_timer_last_delay_ms = delay_ms;
  if (added == 1) ++owed_timer_inflight;
}

static void on_owed_timer(uint64_t gen) {
  if (owed_timer_inflight > 0) --owed_timer_inflight;
  if (gen != owed_timer_gen) {
    ++owed_timer_stale_fires;
    return;
  }
  owed_timer_armed = false;
  if (!has_active_owed_surface()) return;
  ++owed_timer_fires;
  if (acked_op_seq == owed_last_acked_seq) {
    if (owed_idle_fires < 6) ++owed_idle_fires;
  } else {
    owed_idle_fires = 0;
    owed_last_acked_seq = acked_op_seq;
  }
  for (int wid : owed_surfaces) {
    Surface *s = surface(wid);
    if (s && s->host && !s->paused) schedule(s);
  }
  if (!unacked_ops.empty()) arm_owed_timer();
}

static void handle_device_restart(uint64_t new_instance, uint64_t new_ops_applied,
                                  uint64_t new_content_lost, uint64_t new_fail_total,
                                  bool only_if_had_gpu) {
  ++stream_gen;
  bool had_gpu = !enqueued_programs.empty() || !layers_sent.empty() || !blocked_layers.empty() ||
                 !failed_programs.empty() || !g3d_buffers.empty() || !g3d_samplers.empty() ||
                 !g3d_pipelines.empty() || !unacked_ops.empty() || acked_op_seq > 0 || !shader_programs.empty();
  unacked_ops.clear();
  owed_surfaces.clear();
  owed_timer_armed = false;
  ++owed_timer_gen;
  owed_idle_fires = 0;
  owed_last_acked_seq = new_ops_applied;
  reset_cooldown_ms = layer_cooldown_base_ms;
  reset_cooldown_until_ms = 0;
  reset_last_sent_ms = 0;
  reset_delayed_at_ms = 0;
  reset_timer_target_ms = 0;
  reset_pending_tail = false;
  ++reset_timer_gen;
  layer_event_seq = 0;
  g3d_reset_seq = new_ops_applied;
  unacked_op_bytes = 0;
  unacked_g3d_upload_bytes = 0;
  acked_op_seq = sent_op_seq = next_op_seq = new_ops_applied;
  dev_instance = new_instance;
  dev_content_lost = new_content_lost;
  dev_fail_total = new_fail_total;
  enqueued_programs.clear();
  program_def_seq.clear();
  failed_programs.clear();
  layers_sent.clear();
  blocked_layers.clear();
  g3d_buffers.clear();
  g3d_live_buffer_bytes = 0;
  g3d_layer_rt.clear();
  g3d_live_rt_bytes = 0;
  g3d_samplers.clear();
  g3d_pipelines.clear();
  g3d_failed_buffers.clear();
  g3d_failed_samplers.clear();
  g3d_failed_pipelines.clear();
  if (shader_enabled() && !shader_programs.empty()) {
    for (auto &kv : shader_programs) {
      iv_op op = {};
      op.kind = IV_OP_PROGRAM;
      op.u.program.id = kv.first;
      op.u.program.lang = IV_SHADER_LANG_HLSL;
      op.u.program.length = (uint32_t)kv.second.size();
      op.u.program.source = kv.second.data();
      if (queue_op(&op, (const uint8_t *)kv.second.data(), kv.second.size())) {
        enqueued_programs.insert(kv.first);
        program_def_seq[kv.first] = unacked_ops.back().seq;
      }
    }
  }
  if (shader_enabled() && (!only_if_had_gpu || had_gpu)) ivr_outside(22, 0, 0);
  if (!unacked_ops.empty()) schedule_any(0);
}

// ---- Configuration, surfaces ----

iv_result iv_remote_configure(const iv_remote_sink *config, uint64_t start) {
  for (int i = 1; i <= MaxSurfaces; i++)
    if (surfaces[i]) return IV_NO_SPACE;
  if (ticking) return IV_NO_SPACE;
  iv_remote_sink_config valid;
  iv_result rc = iv_remote_validate_sink(config, start, epoch, epoch_ops_sent ? 1 : 0, &valid);
  if (rc != IV_OK) return rc;
  if (valid.caps & IV_CAP_IMPORT) return IV_UNSUPPORTED;
  if ((valid.caps & IV_CAP_SHADER) && start == epoch && epoch_ops_sent) return IV_STALE;
  try {
    main_thread.store(GetCurrentThreadId(), std::memory_order_relaxed);
    if (start != epoch) epoch_ops_sent = false;
    sink = valid.sink;
    sink_caps = valid.caps;
    sink_live_bytes = valid.live_bytes;
    g3d_runtime_caps = valid.gpu3d_caps;
    epoch = start;
    configured = 1;
    shader_programs.clear();
    program_def_seq.clear();
    enqueued_programs.clear();
    failed_programs.clear();
    layers_sent.clear();
    blocked_layers.clear();
    g3d_buffers.clear();
    g3d_samplers.clear();
    g3d_pipelines.clear();
    g3d_failed_buffers.clear();
    g3d_failed_samplers.clear();
    g3d_failed_pipelines.clear();
    g3d_live_buffer_bytes = 0;
    g3d_layer_rt.clear();
    g3d_live_rt_bytes = 0;
    unacked_g3d_upload_bytes = 0;
    g3d_reset_seq = 0;
    unacked_ops.clear();
    ++stream_gen;
    queued_ops_reports.clear();
    ops_report_overflow = false;
    owed_surfaces.clear();
    owed_timer_armed = false;
    ++owed_timer_gen;
    owed_idle_fires = 0;
    owed_last_acked_seq = 0;
    reset_cooldown_ms = layer_cooldown_base_ms;
    reset_cooldown_until_ms = 0;
    reset_last_sent_ms = 0;
    reset_delayed_at_ms = 0;
    reset_timer_target_ms = 0;
    reset_pending_tail = false;
    ++reset_timer_gen;
    layer_event_seq = 0;
    last_frame_lost = mb_render_atlas_lost_bumps();
    last_frame_text_gen = mb_text_generation_now();
    last_frame_atlas_gen = (uint32_t)(last_frame_text_gen + last_frame_lost);
    unacked_op_bytes = 0;
    next_op_seq = acked_op_seq = sent_op_seq = 0;
    dev_instance = dev_content_lost = dev_fail_total = 0;
    scheduled_in_tick = scheduled_external = 0;
    ivr_shader_sync(shader_enabled() ? 1 : 0);
    ivr_mesh_sync(mesh_enabled() ? 1 : 0);
    ivr_gpu3d_sync(gpu3d_enabled() ? 1 : 0);
    ivr_import_sync(0);
    return IV_OK;
  } catch (...) {
    return IV_NO_SPACE;
  }
}

static iv_result rebind(Surface *s, uint64_t e) {
  iv_result rc = iv_host_bind(s->host, e, ++generation);
  if (rc == IV_OK) {
    iv_remote_slots_reset(&s->frames);
    schedule(s);
  }
  return rc;
}

iv_result iv_remote_restart(uint64_t next) {
  if (!epoch || next <= epoch) return IV_STALE;
  if (ticking || drawing) return IV_NO_SPACE;
  for (int i = 1; i <= MaxSurfaces; i++) {
    Surface *s = surfaces[i];
    if (!s) continue;
    iv_result rc = rebind(s, next);
    if (rc != IV_OK) return rc;
    epoch = next;
    s->frames.due = 0;
  }
  epoch = next;
  epoch_ops_sent = false;
  queued_ops_reports.clear();
  ops_report_overflow = false;
  handle_device_restart(0, 0, 0, 0, true);
  return IV_OK;
}

iv_result iv_remote_resize(int id, double w, double h, double scale) {
  return iv_remote_resize_with_target(id, w, h, scale, NULL);
}

iv_result iv_remote_resize_with_target(int id, double w, double h, double scale, const iv_bounds *target) {
  Surface *s = surface(id);
  if (!s) return IV_STALE;
  if (ticking) return IV_NO_SPACE;
  iv_bounds b;
  double layout_w, layout_h;
  iv_result rc = iv_remote_compute_bounds(w, h, scale, target, &b, &layout_w, &layout_h);
  if (rc != IV_OK) return rc;
  s->target_bounds = b;
  s->layout_w = layout_w;
  s->layout_h = layout_h;
  return rebind(s, epoch);
}

extern "C" int ivr_attach(void *parent, int clear, int flags) {
  (void)parent;
  int wid = 1;
  while (wid <= MaxSurfaces && surfaces[wid]) ++wid;
  if (!configured || drawing || wid > MaxSurfaces) return -1;
  main_thread.store(GetCurrentThreadId(), std::memory_order_relaxed);
  Surface *s = new Surface();
  s->wid = wid;
  s->clear = clear;
  s->flags = mb_embed_flags_sanitize(flags);
  if (iv_host_create(epoch, (uint32_t)wid, ++generation, &s->host) != IV_OK) {
    delete s;
    return -1;
  }
  if (sink.abi_version >= IV_WIRE_V2 &&
      iv_host_set_abi(s->host, IV_WIRE_V2,
                      sink_caps & (IV_CAP_SHADER | IV_CAP_LAYER | IV_CAP_MESH | IV_CAP_GPU3D | IV_CAP_IMPORT)) != IV_OK) {
    iv_host_destroy(s->host);
    delete s;
    return -1;
  }
  int first = 1;
  for (int i = 1; i <= MaxSurfaces; i++) first &= surfaces[i] == NULL;
  surfaces[wid] = s;
  if (first) wakes_from_threads(1);
  schedule(s);
  return wid;
}

extern "C" void ivr_detach(int id) {
  Surface *s = surface(id);
  if (!s) return;
  if (drawing == s) drawing = NULL;
  if (s->focused) modifiers = 0;
  owed_surfaces.erase(id);
  surfaces[id] = NULL;
  iv_host_destroy(s->host);
  s->host = NULL;
  int any = 0;
  for (int i = 1; i <= MaxSurfaces; i++) any |= surfaces[i] != NULL;
  if (!any) {
    scheduled_in_tick = scheduled_external = 0;
    deadline_count = 0;
    owed_timer_armed = false;
    owed_timer_inflight = 0;
    ++owed_timer_gen;
    reset_timer_target_ms = 0;
    ++reset_timer_gen;
    wakes_from_threads(0);
  }
  if (!busy) delete s;
  else {
    if (!doomed) doomed = new std::vector<Surface *>();
    doomed->push_back(s);
  }
}

void *iv_remote_view(int) { return NULL; }
void iv_remote_set_unhandled_key(int id, iv_remote_unhandled_key_fn callback) {
  if (Surface *s = surface(id)) {
    s->unhandled = callback;
    s->handler = NULL;
    s->handler_context = NULL;
  }
}
void iv_remote_set_unhandled_key_handler(int id, iv_remote_unhandled_key_handler_fn callback, void *context) {
  if (Surface *s = surface(id)) {
    s->unhandled = NULL;
    s->handler = callback;
    s->handler_context = callback ? context : NULL;
  }
}
static void cancel_presses(Surface *s);
static void set_focus(Surface *s, int focused);
void iv_remote_flags(int id, int bits) {
  Surface *s = surface(id);
  if (!s) return;
  Dispatch keep(s, -1, -1);
  int before = s->flags;
  s->flags = mb_embed_flags_sanitize(bits);
  if (mb_embed_is_click_through(1, s->flags) && !mb_embed_is_click_through(1, before)) cancel_presses(s);
  if (s->host && s->focused && mb_embed_should_resign_focus(before, s->flags)) set_focus(s, 0);
}
void iv_remote_set_hit_rects(int id, const double *rects, int count) {
  Surface *s = surface(id);
  if (!s) return;
  if (count < 0 || !rects) count = 0;
  s->hit_rects.assign(rects, rects + (size_t)count * 4);
  if (input_cb.set_hit_rects) input_cb.set_hit_rects(input_cb.context, id, count ? s->hit_rects.data() : NULL, count);
}
void iv_remote_set_paused(int id, int paused) {
  Surface *s = surface(id);
  if (!s || s->paused == (paused != 0)) return;
  s->paused = paused != 0;
  if (s->paused) s->frames.starved_since_ms = s->frames.last_starved_diag_ms = 0;
  else {
    if (s->pending || s->frames.wanted || s->frames.due) schedule(s);
    if (owed_surfaces.count(id) && !unacked_ops.empty()) arm_owed_timer();
  }
}

void iv_remote_invalidate(int id) { schedule(surface(id)); }

uint64_t iv_remote_request(int id) {
  Surface *s = surface(id);
  if (!s) return 0;
  uint64_t ticket = iv_host_request(s->host);
  iv_remote_slots_request(&s->frames, ticket);
  schedule(s);
  return ticket;
}
void iv_remote_cancel(int id, uint64_t ticket) {
  Surface *s = surface(id);
  if (!s) return;
  iv_remote_slots_cancel(&s->frames, ticket);
  iv_host_cancel(s->host, ticket);
}
uint64_t iv_remote_take(int id) {
  Surface *s = surface(id);
  return s ? iv_remote_slots_take(&s->frames) : 0;
}
void iv_remote_presented(const iv_gpu_lease *l) {
  Surface *s = l ? surface((int)l->surface) : NULL;
  if (!s) return;
  uint64_t ticket = iv_remote_slots_presented(&s->frames, l);
  if (ticket) iv_host_cancel(s->host, ticket);
}
void iv_remote_retire(const iv_gpu_lease *l, int outcome) {
  Surface *s = l ? surface((int)l->surface) : NULL;
  int was_full;
  if (!s || !iv_remote_slots_retire(&s->frames, l, &outcome, &was_full)) return;
  iv_host_retire(s->host, l, outcome);
  if (outcome == IV_CANCELED || (s->pending && (was_full || (!scheduled_in_tick && !scheduled_external)))) schedule(s);
}
void iv_remote_abort(int id) {
  if (drawing && drawing->wid == id) {
    iv_host_abort(drawing->host);
    drawing = NULL;
  }
}

// ---- Report v3 ingestion ----

struct ReportHeader {
  uint32_t count, flags, g3d_caps;
  uint64_t epoch, inst, ops, lost, fail_total;
};

static bool parse_ops_report_header(const uint8_t *bytes, size_t length, ReportHeader *h) {
  if (!bytes || length < IV_REPORT_HEADER_BYTES || length > IV_REPORT_MAX) return false;
  uint32_t ver = rd32_le(bytes + 0);
  h->count = rd32_le(bytes + 4);
  h->flags = rd32_le(bytes + 8);
  h->g3d_caps = rd32_le(bytes + 12);
  if (ver != IV_REPORT_V3 || (h->flags & ~(uint32_t)IV_REPORT_FLAG_OVERFLOW) != 0 ||
      h->count > IV_REPORT_MAX_RECORDS ||
      length != IV_REPORT_HEADER_BYTES + IV_REPORT_RECORD_BYTES * (size_t)h->count)
    return false;
  h->epoch = rd64_le(bytes + 16);
  h->inst = rd64_le(bytes + 24);
  h->ops = rd64_le(bytes + 32);
  h->lost = rd64_le(bytes + 40);
  h->fail_total = rd64_le(bytes + 48);
  return true;
}

static void iv_remote_ops_report_one(const uint8_t *bytes, size_t length) {
  ReportHeader h = {};
  if (!parse_ops_report_header(bytes, length, &h)) {
    flush_reset_tail();
    return;
  }
  if (!h.inst || h.epoch != epoch) {
    flush_reset_tail();
    return;
  }
  bool need_reset_event = false;
  if (gpu3d_enabled() && h.g3d_caps != g3d_runtime_caps) {
    g3d_runtime_caps = h.g3d_caps;
    if (next_op_seq > g3d_reset_seq) g3d_reset_seq = next_op_seq;
    need_reset_event = true;
  }
  uint64_t gen = stream_gen;
  bool tail_sent = flush_reset_tail();
  if (gen != stream_gen) return;
  if (!dev_instance || (h.inst != dev_instance && acked_op_seq == 0)) {
    dev_instance = h.inst;
    dev_content_lost = h.lost;
    dev_fail_total = 0;
  } else if (h.inst != dev_instance) {
    g3d_runtime_caps = gpu3d_enabled() ? h.g3d_caps : 0;
    handle_device_restart(h.inst, h.ops, h.lost, h.fail_total, false);
    return;
  }
  if (h.ops > next_op_seq) {
    g3d_runtime_caps = gpu3d_enabled() ? h.g3d_caps : 0;
    handle_device_restart(h.inst, h.ops, h.lost, h.fail_total, false);
    return;
  }
  uint64_t prev_acked = acked_op_seq;
  std::vector<QueuedOp> acked_batch;
  if (h.ops > acked_op_seq) {
    size_t ack_n = 0;
    for (const QueuedOp &q : unacked_ops) {
      if (q.seq <= h.ops) ++ack_n;
      else break;
    }
    acked_batch.reserve(ack_n);
    acked_op_seq = h.ops;
    while (!unacked_ops.empty() && unacked_ops.front().seq <= acked_op_seq) {
      unacked_op_bytes -= unacked_ops.front().wire_bytes;
      if (is_g3d_upload_op(unacked_ops.front().op.kind))
        unacked_g3d_upload_bytes -= unacked_ops.front().wire_bytes;
      acked_batch.push_back(std::move(unacked_ops.front()));
      unacked_ops.pop_front();
    }
  }
  if (h.lost > dev_content_lost) {
    dev_content_lost = h.lost;
    need_reset_event = true;
  }
  uint64_t fail_delta = h.fail_total >= dev_fail_total ? (h.fail_total - dev_fail_total) : 0;
  if (h.fail_total > dev_fail_total) dev_fail_total = h.fail_total;
  bool records_dropped = (h.flags & IV_REPORT_FLAG_OVERFLOW) != 0 || fail_delta > (uint64_t)h.count;
  if (records_dropped) need_reset_event = true;

  std::set<uint32_t> failed_write_seqs, failed_g3d_seqs;
  for (uint32_t i = 0; i < h.count; ++i) {
    const uint8_t *p = bytes + IV_REPORT_HEADER_BYTES + IV_REPORT_RECORD_BYTES * (size_t)i;
    iv_op_fail_reason reason = (iv_op_fail_reason)rd32_le(p + 0);
    uint32_t seq_lo = rd32_le(p + 4);
    if (is_layer_write_reason(reason) || reason == IV_OP_FAIL_PROGRAM_MISSING) failed_write_seqs.insert(seq_lo);
    else if (reason == IV_OP_FAIL_G3D_OBJECT_CONTENT || reason == IV_OP_FAIL_G3D_OBJECT_INTERNAL)
      failed_g3d_seqs.insert(seq_lo);
  }
  if (!acked_batch.empty() && !blocked_layers.empty() && !records_dropped) {
    for (const QueuedOp &it : acked_batch) {
      uint32_t tgt = 0;
      if (!is_layer_write_op(&it.op, &tgt, NULL)) continue;
      if (failed_write_seqs.count((uint32_t)it.seq)) continue;
      auto bit = blocked_layers.find(tgt);
      if (bit != blocked_layers.end()) bit->second.deferred = false;
    }
  }
  bool any_promoted = false;
  if (!acked_batch.empty() && !blocked_layers.empty()) {
    double now = layer_now_ms();
    bool any_unblocked = false;
    for (auto &kv : blocked_layers) {
      if (!kv.second.persistent || kv.second.until_ms <= 0) continue;
      uint32_t blid = kv.first;
      for (const QueuedOp &it : acked_batch) {
        if (it.op.kind == IV_OP_LAYER_DROP && it.op.u.layer_drop.layer != blid && it.seq > kv.second.blocked_at_seq) {
          kv.second.until_ms = 0;
          any_unblocked = true;
          if (kv.second.owed_reset) {
            kv.second.settle_at_ms = now;
            any_promoted = true;
          }
          break;
        }
      }
    }
    if (any_unblocked) recompute_delayed_reset();
  }
  std::vector<uint32_t> lost_layers;
  std::set<uint32_t> lost_layers_seen;
  for (uint32_t i = 0; i < h.count; ++i) {
    const uint8_t *p = bytes + IV_REPORT_HEADER_BYTES + IV_REPORT_RECORD_BYTES * (size_t)i;
    iv_op_fail_reason reason = (iv_op_fail_reason)rd32_le(p + 0);
    uint32_t seq_lo = rd32_le(p + 4);
    uint32_t rec_layer = rd32_le(p + 8);
    uint32_t aux = rd32_le(p + 12);
    if (reason == IV_OP_FAIL_COMPILE || reason == IV_OP_FAIL_PROGRAM_LIMIT || reason == IV_OP_FAIL_PROGRAM_MISSING) {
      uint32_t obj_id = aux;
      uint64_t fail_seq = 0;
      for (const QueuedOp &it : acked_batch) {
        if ((uint32_t)it.seq != seq_lo) continue;
        fail_seq = it.seq;
        if (!obj_id) {
          uint32_t oid = 0;
          if (is_object_def_op(&it.op, &oid)) obj_id = oid;
        }
        break;
      }
      if (obj_id && shader_programs.count(obj_id)) {
        auto dit = program_def_seq.find(obj_id);
        bool superseded = (fail_seq > 0 && dit != program_def_seq.end() && dit->second > fail_seq);
        if (!superseded) failed_programs.insert(obj_id);
      }
    } else if (is_layer_write_reason(reason)) {
      if (reason == IV_OP_FAIL_LAYER_IMPORT) continue;
      uint64_t fail_seq = 0;
      uint32_t target_layer = rec_layer;
      for (const QueuedOp &it : acked_batch) {
        uint32_t tgt = 0;
        if ((uint32_t)it.seq == seq_lo && is_layer_write_op(&it.op, &tgt, NULL)) {
          fail_seq = it.seq;
          target_layer = tgt;
          break;
        }
      }
      if (!target_layer) continue;
      bool covered = false;
      if (fail_seq) {
        for (const QueuedOp &it : acked_batch) {
          if (it.seq <= fail_seq) continue;
          if (it.op.kind == IV_OP_LAYER_DROP && it.op.u.layer_drop.layer == target_layer) { covered = true; break; }
          uint32_t tgt = 0;
          bool overwrites = false;
          if (is_layer_write_op(&it.op, &tgt, &overwrites) && overwrites && tgt == target_layer &&
              !failed_write_seqs.count((uint32_t)it.seq)) { covered = true; break; }
        }
      }
      bool by_inflight_write = false;
      for (const QueuedOp &it : unacked_ops) {
        if (covered) break;
        if (fail_seq && it.seq <= fail_seq) continue;
        if (it.op.kind == IV_OP_LAYER_DROP && it.op.u.layer_drop.layer == target_layer) {
          covered = true;
          by_inflight_write = false;
          break;
        }
        uint32_t tgt = 0;
        bool overwrites = false;
        if (it.op.kind != IV_OP_LAYER_IMPORT && is_layer_write_op(&it.op, &tgt, &overwrites) &&
            overwrites && tgt == target_layer)
          by_inflight_write = true;
      }
      if (!covered && by_inflight_write) {
        bool waits = true;
        if (reason == IV_OP_FAIL_LAYER_LIMIT || reason == IV_OP_FAIL_LAYER_BUDGET) {
          BlockedLayer &d = layer_entry(target_layer);
          waits = !d.deferred;
          d.deferred = true;
        }
        if (waits) continue;
      }
      if (covered) continue;
      if (reason != IV_OP_FAIL_LAYER_INPUT_MISSING) {
        bool persistent = (reason == IV_OP_FAIL_LAYER_LIMIT || reason == IV_OP_FAIL_LAYER_BUDGET);
        BlockedLayer *b = block_layer(target_layer, persistent);
        if (b && (!fail_seq || fail_seq > layer_event_seq)) {
          b->owed_reset = true;
          b->settle_at_ms = b->until_ms + layer_refusal_grace_ms();
          request_reset(b->settle_at_ms);
          if (gen != stream_gen) return;
          if (lost_layers_seen.insert(target_layer).second) lost_layers.push_back(target_layer);
        }
      } else if (!fail_seq || fail_seq > layer_event_seq) {
        need_reset_event = true;
      }
    } else if (reason == IV_OP_FAIL_G3D_OBJECT_CONTENT || reason == IV_OP_FAIL_G3D_OBJECT_INTERNAL) {
      uint32_t obj_kind = rec_layer, obj_id = aux;
      if (!obj_id || (obj_kind != IV_G3D_OBJ_BUFFER && obj_kind != IV_G3D_OBJ_SAMPLER &&
                      obj_kind != IV_G3D_OBJ_PIPELINE))
        continue;
      uint32_t def_op_kind = obj_kind == IV_G3D_OBJ_BUFFER ? IV_OP_G3D_BUFFER :
                             obj_kind == IV_G3D_OBJ_SAMPLER ? IV_OP_G3D_SAMPLER : IV_OP_G3D_PIPELINE;
      uint32_t drop_op_kind = obj_kind == IV_G3D_OBJ_BUFFER ? IV_OP_G3D_BUFFER_DROP :
                              obj_kind == IV_G3D_OBJ_SAMPLER ? IV_OP_G3D_SAMPLER_DROP : IV_OP_G3D_PIPELINE_DROP;
      uint64_t fail_seq = 0;
      for (const QueuedOp &it : acked_batch) {
        if ((uint32_t)it.seq == seq_lo && it.op.kind == def_op_kind) {
          uint32_t iid = def_op_kind == IV_OP_G3D_BUFFER ? it.op.u.g3d_buffer.id :
                         def_op_kind == IV_OP_G3D_SAMPLER ? it.op.u.g3d_sampler.id : it.op.u.g3d_pipeline.id;
          if (iid == obj_id) { fail_seq = it.seq; break; }
        }
      }
      if (fail_seq && fail_seq <= g3d_reset_seq) continue;
      bool live_now = (obj_kind == IV_G3D_OBJ_BUFFER && g3d_buffers.count(obj_id)) ||
                      (obj_kind == IV_G3D_OBJ_SAMPLER && g3d_samplers.count(obj_id)) ||
                      (obj_kind == IV_G3D_OBJ_PIPELINE && g3d_pipelines.count(obj_id));
      if (!live_now) continue;
      bool covered = false;
      if (fail_seq) {
        for (const QueuedOp &it : acked_batch) {
          if (it.seq <= fail_seq) continue;
          if (it.op.kind == IV_OP_G3D_RESET) { covered = true; break; }
          if (it.op.kind == drop_op_kind) {
            uint32_t did = drop_op_kind == IV_OP_G3D_BUFFER_DROP ? it.op.u.g3d_buffer_drop.id :
                           drop_op_kind == IV_OP_G3D_SAMPLER_DROP ? it.op.u.g3d_sampler_drop.id :
                           it.op.u.g3d_pipeline_drop.id;
            if (did == obj_id) { covered = true; break; }
          } else if (it.op.kind == def_op_kind && !failed_g3d_seqs.count((uint32_t)it.seq)) {
            uint32_t did = def_op_kind == IV_OP_G3D_BUFFER ? it.op.u.g3d_buffer.id :
                           def_op_kind == IV_OP_G3D_SAMPLER ? it.op.u.g3d_sampler.id : it.op.u.g3d_pipeline.id;
            bool completes = (def_op_kind != IV_OP_G3D_BUFFER) ||
                             (it.op.u.g3d_buffer.offset + it.op.u.g3d_buffer.length == it.op.u.g3d_buffer.total_length);
            if (did == obj_id && completes) { covered = true; break; }
          }
        }
      }
      for (const QueuedOp &it : unacked_ops) {
        if (covered) break;
        if (fail_seq && it.seq <= fail_seq) continue;
        if (it.op.kind == IV_OP_G3D_RESET) { covered = true; break; }
        if (it.op.kind == drop_op_kind) {
          uint32_t did = drop_op_kind == IV_OP_G3D_BUFFER_DROP ? it.op.u.g3d_buffer_drop.id :
                         drop_op_kind == IV_OP_G3D_SAMPLER_DROP ? it.op.u.g3d_sampler_drop.id :
                         it.op.u.g3d_pipeline_drop.id;
          if (did == obj_id) { covered = true; break; }
        } else if (it.op.kind == def_op_kind) {
          uint32_t did = def_op_kind == IV_OP_G3D_BUFFER ? it.op.u.g3d_buffer.id :
                         def_op_kind == IV_OP_G3D_SAMPLER ? it.op.u.g3d_sampler.id : it.op.u.g3d_pipeline.id;
          if (did == obj_id) { covered = true; break; }
        }
      }
      if (covered) continue;
      if (obj_kind == IV_G3D_OBJ_BUFFER) g3d_failed_buffers.insert(obj_id);
      else if (obj_kind == IV_G3D_OBJ_SAMPLER) g3d_failed_samplers.insert(obj_id);
      else g3d_failed_pipelines.insert(obj_id);
      if (reason == IV_OP_FAIL_G3D_OBJECT_INTERNAL && (!fail_seq || fail_seq > g3d_reset_seq))
        need_reset_event = true;
    }
  }
  if (!lost_layers.empty() && shader_enabled()) {
    for (uint32_t lid : lost_layers) {
      g3d_clear_layer_rt_mirror(lid);
      ivr_outside(27, (int)lid, 0);
      if (gen != stream_gen) return;
    }
  }
  if (need_reset_event && !tail_sent) {
    request_reset(0);
    if (gen != stream_gen) return;
  } else if (any_promoted) {
    flush_reset_tail();
    if (gen != stream_gen) return;
  }
  if (h.ops > prev_acked && !owed_surfaces.empty()) {
    std::vector<int> stale;
    for (int wid : owed_surfaces) {
      Surface *s = surface(wid);
      if (s && s->host) schedule(s);
      else stale.push_back(wid);
    }
    for (int wid : stale) owed_surfaces.erase(wid);
    if (!owed_surfaces.empty() && !unacked_ops.empty()) arm_owed_timer();
  } else if (owed_surfaces.empty() && !unacked_ops.empty()) {
    schedule_any(0);
  }
}

void iv_remote_ops_report(const uint8_t *bytes, size_t length) {
  try {
    if (in_ops_report) {
      if (queued_ops_reports.size() < (size_t)MaxQueuedOpsReports) {
        std::vector<uint8_t> copy;
        if (bytes && length > 0 && length <= IV_REPORT_MAX) copy.assign(bytes, bytes + length);
        queued_ops_reports.push_back(std::move(copy));
      } else {
        ReportHeader h = {};
        if (parse_ops_report_header(bytes, length, &h) && h.inst != 0 && h.epoch == epoch)
          ops_report_overflow = true;
      }
      return;
    }
    in_ops_report = true;
    struct ReportGuard {
      ~ReportGuard() { in_ops_report = false; }
    } report_guard;
    iv_remote_ops_report_one(bytes, length);
    while (!queued_ops_reports.empty() || ops_report_overflow) {
      if (!queued_ops_reports.empty()) {
        std::vector<uint8_t> next = std::move(queued_ops_reports.front());
        queued_ops_reports.pop_front();
        iv_remote_ops_report_one(next.empty() ? NULL : next.data(), next.size());
      } else {
        ops_report_overflow = false;
        if (shader_enabled()) request_reset(0);
      }
    }
  } catch (...) {
    in_ops_report = false;
  }
}

uint64_t iv_remote_owed_timer_fires_for_test(void) { return owed_timer_fires; }
uint64_t iv_remote_owed_timer_stale_fires_for_test(void) { return owed_timer_stale_fires; }
uint32_t iv_remote_owed_timer_delay_ms_for_test(void) { return owed_timer_last_delay_ms; }
uint32_t iv_remote_owed_timer_inflight_for_test(void) { return owed_timer_inflight; }

// ---- Images ----

static Image *image(int id) {
  if (!images) return NULL;
  auto it = images->find(id);
  return it == images->end() ? NULL : it->second;
}

static void swizzle(uint8_t *out, const uint8_t *src, size_t bytes) {
  for (size_t i = 0; i < bytes; i += 4) {
    uint8_t r = src[i];
    out[i] = src[i + 2];
    out[i + 1] = src[i + 1];
    out[i + 2] = r;
    out[i + 3] = src[i + 3];
  }
}

static int decode(Job *j) {
  int w, h, tw, th;
  if (mb_raw_premul_is(j->data, j->n)) {
    if (!mb_raw_premul_parse(j->data, j->n, &w, &h)) return 0;
    j->out.ow = w;
    j->out.oh = h;
    mb_raw_premul_target_size(w, h, j->limit, IV_MAX_SIDE, &tw, &th);
    size_t n = (size_t)tw * th * 4;
    if (n >= (size_t)IV_MAX_BYTES || !(j->out.px = (uint8_t *)malloc(n))) return 0;
    const uint8_t *src = j->data + MB_RAW_PREMUL_HEADER_BYTES;
    if (tw == w && th == h) memcpy(j->out.px, src, n);
    else mb_raw_premul_downscale(src, w, h, j->out.px, tw, th);
    swizzle(j->out.px, j->out.px, n);
    j->out.w = tw;
    j->out.h = th;
    j->out.len = n;
    return 1;
  }
  HRESULT co = CoInitializeEx(NULL, COINIT_MULTITHREADED);
  IWICImagingFactory *wic = NULL;
  IWICStream *stream = NULL;
  IWICBitmapDecoder *dec = NULL;
  IWICBitmapFrameDecode *frame_in = NULL;
  IWICBitmapScaler *scaler = NULL;
  IWICFormatConverter *conv = NULL;
  IWICBitmapFlipRotator *turn = NULL;
  UINT sw = 0, sh = 0, dw = 0, dh = 0;
  int ok = 0;
  if (SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, NULL, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic))) &&
      SUCCEEDED(wic->CreateStream(&stream)) && j->n <= MAXDWORD &&
      SUCCEEDED(stream->InitializeFromMemory(j->data, (DWORD)j->n)) &&
      SUCCEEDED(wic->CreateDecoderFromStream(stream, NULL, WICDecodeMetadataCacheOnDemand, &dec)) &&
      SUCCEEDED(dec->GetFrame(0, &frame_in)) && SUCCEEDED(frame_in->GetSize(&sw, &sh)) && sw && sh &&
      sw <= INT_MAX && sh <= INT_MAX) {
    UINT16 o = orientation(frame_in);
    j->out.ow = (int)(o >= 5 ? sh : sw);
    j->out.oh = (int)(o >= 5 ? sw : sh);
    mb_raw_premul_target_size((int)sw, (int)sh, j->limit, IV_MAX_SIDE, &tw, &th);
    IWICBitmapSource *src = frame_in;
    if ((size_t)tw * th * 4 < (size_t)IV_MAX_BYTES &&
        (((UINT)tw == sw && (UINT)th == sh) ||
         (SUCCEEDED(wic->CreateBitmapScaler(&scaler)) &&
          SUCCEEDED(scaler->Initialize(frame_in, (UINT)tw, (UINT)th, WICBitmapInterpolationModeFant)) &&
          (src = scaler) != NULL)) &&
        SUCCEEDED(wic->CreateFormatConverter(&conv)) &&
        SUCCEEDED(conv->Initialize(src, GUID_WICPixelFormat32bppPBGRA, WICBitmapDitherTypeNone, NULL, 0,
                                   WICBitmapPaletteTypeCustom))) {
      src = conv;
      if (o == 1 || (SUCCEEDED(wic->CreateBitmapFlipRotator(&turn)) && SUCCEEDED(turn->Initialize(conv, upright(o))) &&
                     (src = turn) != NULL)) {
        src->GetSize(&dw, &dh);
        size_t n = (size_t)dw * dh * 4;
        if (n && n < (size_t)IV_MAX_BYTES && (j->out.px = (uint8_t *)malloc(n)) &&
            SUCCEEDED(src->CopyPixels(NULL, dw * 4, (UINT)n, j->out.px))) {
          j->out.w = (int)dw;
          j->out.h = (int)dh;
          j->out.len = n;
          ok = 1;
        }
      }
    }
  }
  if (!ok) {
    free(j->out.px);
    j->out.px = NULL;
  }
  IUnknown *made[] = {turn, conv, scaler, frame_in, dec, stream, wic};
  for (IUnknown *u : made)
    if (u) u->Release();
  if (SUCCEEDED(co)) CoUninitialize();
  return ok;
}

static VOID CALLBACK decode_work(PTP_CALLBACK_INSTANCE, PVOID context) {
  Job *j = (Job *)context;
  if (decode(j)) {
    size_t had = decoded_bytes.load();
    do {
      if (j->out.len > MaxDecodedBytes - had) {
        free(j->out.px);
        j->out.px = NULL;
        break;
      }
    } while (!decoded_bytes.compare_exchange_weak(had, had + j->out.len));
  }
  free(j->data);
  j->data = NULL;
  post(&j->mail, 0);
}

static void deliver(Job *j) {
  queued_bytes -= j->n;
  Image *im = image(j->id);
  if (!im || im->token != j->out.token) {
    if (j->out.px) decoded_bytes -= j->out.len;
    free(j->out.px);
  } else {
    *im = j->out;
    im->state = im->px ? 1 : -1;
    ivr_outside(1, j->id, im->state);
  }
  free(j);
}

static iv_result unbind_image(Surface *s, int id) {
  iv_update u = {};
  u.id = (uint32_t)id;
  u.format = IV_DROP;
  iv_result rc = iv_host_image(s->host, &u);
  if (rc == IV_OK) {
    s->bound.erase(id);
    s->image_drops++;
  }
  return rc;
}

static iv_result evict_image(Surface *s) {
  int victim = 0;
  uint64_t oldest = s->image_frame_seq;
  for (auto &b : s->bound)
    if (b.second < oldest) {
      oldest = b.second;
      victim = b.first;
    }
  return victim ? unbind_image(s, victim) : IV_LIMIT;
}

static iv_result drain_drops(Surface *s, uint8_t *packet) {
  iv_frame empty = frame;
  empty.instance_count = empty.damage_count = 0;
  empty.op_count = 0;
  empty.ops_first_seq = 0;
  empty.ops = NULL;
  size_t length;
  iv_gpu_lease lease;
  iv_result rc;
  do {
    rc = iv_host_encode(s->host, &empty, NULL, 0, packet, IV_MAX_BYTES, &length, &lease);
  } while (rc == IV_LIMIT && evict_image(s) == IV_OK);
  if (rc != IV_OK) return rc;
  iv_host_retire(s->host, &lease, IV_CANCELED);
  iv_frame next;
  rc = iv_host_begin(s->host, lease.slot, &s->target_bounds, &next);
  if (rc != IV_OK) return rc;
  s->image_drops = 0;
  frame.serial = next.serial;
  frame.ticket = next.ticket;
  return IV_OK;
}

static void scan_instance_images(Surface *s, const float *data, int count, uint64_t seq, float max_img,
                                 bool collect, bool op_only, const std::set<int> &strict_missing,
                                 std::set<int> &missing) {
  for (int i = 0; i < count; i++, data += IV_INSTANCE_FLOATS) {
    float tid = data[20];
    if (!(tid > 0 && tid <= max_img && tid == truncf(tid)) || (uint32_t)tid == frame.backdrop) continue;
    int id = (int)tid;
    auto b = s->bound.find(id);
    if (b != s->bound.end()) {
      if (b->second < seq) b->second = seq;
    } else if (collect) {
      if (op_only) {
        if (strict_missing.count(id)) continue;
        Image *im = image(id);
        if (!im || im->state != 1) continue;
      }
      missing.insert(id);
    }
  }
}

static void pin_images_with_ops(Surface *s, const float *data, int count, bool collect,
                                const iv_op *ops, uint32_t op_count,
                                std::set<int> &missing, std::set<int> &op_missing) {
  // Advance by 2: scene images get scene_seq (never evicted this frame); op-only images get
  // scene_seq - 1 so they can be evicted if packet size forces ops to be truncated or dropped.
  s->image_frame_seq += 2;
  uint64_t scene_seq = s->image_frame_seq;
  uint64_t op_seq = scene_seq - 1;
  float max_img = (float)(shader_enabled() ? IV_LAYER_TEX_BASE : 0xffffffU);
  scan_instance_images(s, data, count, scene_seq, max_img, collect, false, missing, missing);
  for (uint32_t i = 0; i < op_count; ++i) {
    if (ops[i].kind != IV_OP_LAYER_RENDER || !ops[i].u.layer_render.instance_count) continue;
    scan_instance_images(s, ops[i].u.layer_render.instances, (int)ops[i].u.layer_render.instance_count,
                         op_seq, max_img, collect, true, missing, op_missing);
  }
}

static iv_result bind_images(Surface *s, const std::set<int> &missing, const std::set<int> &op_missing,
                             uint8_t *packet, std::vector<int> &bound_op_only) {
  for (int id : missing) {
    Image *im = image(id);
    if (!im || im->state != 1) return IV_INVALID;
  }
  const size_t most = IV_MAX_UPDATES;
  if (missing.size() > most) return IV_LIMIT;
  while (s->bound.size() + missing.size() > most) {
    iv_result rc = evict_image(s);
    if (rc != IV_OK) return rc;
  }
  if (s->image_drops + s->bound.size() + missing.size() > most) {
    iv_result rc = drain_drops(s, packet);
    if (rc != IV_OK) return rc;
  }
  for (int id : missing) {
    Image *im = image(id);
    iv_update u = {(uint32_t)id, IV_BGRA8_PREMUL, {0, 0, (uint32_t)im->w, (uint32_t)im->h}, (uint32_t)im->len, im->px};
    iv_result rc = iv_host_image(s->host, &u);
    while (rc == IV_LIMIT) {
      if (!s->image_drops || s->image_drops + s->bound.size() < most) {
        rc = evict_image(s);
        if (rc != IV_OK) return rc;
      }
      if (s->image_drops && s->image_drops + s->bound.size() >= most) {
        rc = drain_drops(s, packet);
        if (rc != IV_OK) return rc;
      }
      rc = iv_host_image(s->host, &u);
    }
    if (rc != IV_OK) return rc;
    s->bound[id] = s->image_frame_seq;
  }
  // Best-effort bind for op-only images at scene_seq - 1 so eviction can always reclaim them for the scene.
  uint64_t op_seq = s->image_frame_seq - 1;
  for (int id : op_missing) {
    Image *im = image(id);
    if (!im || im->state != 1) continue;
    if (s->bound.size() >= most && evict_image(s) != IV_OK) break;
    if (s->image_drops + s->bound.size() >= most && drain_drops(s, packet) != IV_OK) break;
    iv_update u = {(uint32_t)id, IV_BGRA8_PREMUL, {0, 0, (uint32_t)im->w, (uint32_t)im->h}, (uint32_t)im->len, im->px};
    if (iv_host_image(s->host, &u) == IV_OK) {
      s->bound[id] = op_seq;
      bound_op_only.push_back(id);
    }
  }
  return IV_OK;
}

extern "C" {

int ivr_image_load(const uint8_t *data, int n, int limit) {
  int any = 0;
  for (int i = 1; i <= MaxSurfaces; i++) any |= surfaces[i] != NULL;
  if (!data || n <= 0 || !any || (images && images->size() >= (size_t)MaxImages) ||
      (size_t)n > (size_t)8 * IV_MAX_BYTES - queued_bytes)
    return 0;
  if (!decode_pool) {
    if (!(decode_pool = CreateThreadpool(NULL))) return 0;
    SetThreadpoolThreadMaximum(decode_pool, DecodeThreads);
    InitializeThreadpoolEnvironment(&decode_env);
    SetThreadpoolCallbackPool(&decode_env, decode_pool);
  }
  if (!images) images = new std::map<int, Image *>();
  Job *j = (Job *)calloc(1, sizeof(Job));
  Image *im = (Image *)calloc(1, sizeof(Image));
  if (j && im && (j->data = (uint8_t *)malloc((size_t)n))) {
    memcpy(j->data, data, (size_t)n);
    // Keep image IDs strictly below IV_LAYER_TEX_BASE so they never enter the reserved layer namespace.
    const int max_img_id = (int)(IV_LAYER_TEX_BASE - 1U);
    do next_image = next_image % max_img_id + 1;
    while (images->count(next_image));
    j->mail.job = j;
    j->id = next_image;
    j->limit = limit;
    j->n = (size_t)n;
    j->out.token = im->token = ++next_token;
  }
  if (!j || !j->data || !TrySubmitThreadpoolCallback(decode_work, j, &decode_env)) {
    if (j) free(j->data);
    free(j);
    free(im);
    return 0;
  }
  queued_bytes += (size_t)n;
  (*images)[next_image] = im;
  return next_image;
}

int ivr_image_info(int id, double *out) {
  Image *im = image(id);
  if (!im) return -1;
  if (im->state == 1) {
    out[0] = im->w;
    out[1] = im->h;
    out[2] = im->ow;
    out[3] = im->oh;
  }
  return im->state;
}

int ivr_image_pixels(int id, uint8_t *out, int n) {
  Image *im = image(id);
  if (!im || im->state != 1 || n < 0 || (size_t)n < im->len) return 0;
  swizzle(out, im->px, im->len);
  return 1;
}

void ivr_image_free(int id) {
  Image *im = image(id);
  if (!im) return;
  images->erase(id);
  if (im->state == 1) {
    decoded_bytes -= im->len;
    for (int i = 1; i <= MaxSurfaces; i++) {
      Surface *s = surfaces[i];
      if (!s || !s->bound.count(id)) continue;
      iv_result rc = unbind_image(s, id);
      if (rc == IV_OK) schedule(s);
      else diagnose(s, IV_DIAG_IMAGE_FAILED, rc, 0);
    }
  }
  free(im->px);
  free(im);
}

// ---- Frames ----

void ivr_dirty(double x, double y, double w, double h) {
  if (drawing) iv_remote_dirty_rect(&frame, &drawing->full, x, y, w, h);
}

}  // extern "C"

static iv_result expand_rows(const float **rows, int *count, float **storage) {
  if (*count < 0 || *count > IV_MAX_INSTANCES) return IV_LIMIT;
  if (*count && !*rows) return IV_INVALID;
  int groups = 0;
  for (int i = 0; i < *count; i++) {
    const float *v = *rows + (size_t)i * IV_INSTANCE_FLOATS;
    if (!(v[5] >= 0 && v[5] <= 16777216.0f) || truncf(v[5]) != v[5]) return IV_INVALID;
    if (v[5] == 8 && !(fabsf(v[12]) <= 16777216.0f)) return IV_INVALID;
    if (v[5] != MB_GROUP_HEAD) continue;
    if (!(v[12] > 0 && v[12] <= 16777216.0f && v[13] >= 0 && v[13] <= 16777216.0f && v[14] >= 1 && v[14] <= *count - i) ||
        truncf(v[12]) != v[12] || truncf(v[13]) != v[13] || truncf(v[14]) != v[14])
      return IV_INVALID;
    i += (int)v[14] - 1;
    groups = 1;
  }
  if (groups) {
    *storage = (float *)malloc((size_t)*count * IV_INSTANCE_FLOATS * sizeof(float));
    if (!*storage) return IV_NO_SPACE;
    int expanded = mb_groups_floats(*storage, *rows, *count);
    if (expanded < 0 || expanded > *count) return IV_LIMIT;
    *count = expanded;
    *rows = *storage;
  }
  return IV_OK;
}

extern "C" void ivr_present(const float *data, int count, double r, double g, double b) {
  Surface *s = drawing;
  if (!s || s != current) return;
  static uint8_t packet[IV_MAX_BYTES];
  size_t length = 0;
  iv_gpu_lease lease;
  float *storage = NULL;
  try {
    result = expand_rows(&data, &count, &storage);
  if (result != IV_OK) {
    free(storage);
    diagnose(s, IV_DIAG_ENCODE_FAILED, result, 0);
    return;
  }
  frame.instance_count = (uint32_t)count;
  int lost = mb_render_atlas_lost_bumps() != frame_lost;
  iv_op ops_buf[IV_MAX_OPS];
  uint32_t op_count = 0;
  uint64_t ops_first_seq = 0;
  if (shader_enabled() && !unacked_ops.empty()) {
    unsigned compile_units = 0;
    ops_first_seq = unacked_ops.front().seq;
    for (const QueuedOp &item : unacked_ops) {
      if (op_count >= IV_MAX_OPS) break;
      unsigned units = (item.op.kind == IV_OP_PROGRAM) ? 1U :
                       (item.op.kind == IV_OP_G3D_PIPELINE) ? (unsigned)IV_G3D_PIPELINE_COMPILE_UNITS : 0U;
      if (units && compile_units + units > IV_MAX_COMPILE_PER_PACKET) break;
      compile_units += units;
      ops_buf[op_count++] = item.op;
    }
  }
  std::set<int> missing, op_missing;
  std::vector<int> bound_op_only;
  pin_images_with_ops(s, data, count, !lost, ops_buf, op_count, missing, op_missing);
  if (lost) {
    free(storage);
    result = IV_LIMIT;
    return;
  }
  result = bind_images(s, missing, op_missing, packet, bound_op_only);
  if (result != IV_OK) {
    free(storage);
    diagnose(s, IV_DIAG_IMAGE_FAILED, result, 0);
    return;
  }
  if (!s->clear) {
    frame.clear[0] = (float)r;
    frame.clear[1] = (float)g;
    frame.clear[2] = (float)b;
    frame.clear[3] = 1;
  }
  if (owed_surfaces.count(s->wid)) frame.damage_count = 0;
  if (sink.abi_version >= IV_WIRE_V2) {
    frame.op_count = op_count;
    frame.ops_first_seq = op_count ? ops_first_seq : 0;
    frame.ops = op_count ? ops_buf : NULL;
    frame.ops_bytes = 0;
    frame.ops_wire = NULL;
  }
  struct StorageGuard {
    float *p;
    ~StorageGuard() { free(p); }
  } storage_guard{storage};
  storage = NULL;
  size_t floats = (size_t)count * IV_INSTANCE_FLOATS;
  int retrying = 0;
  bool kept_head_op_images_for_stage = false;
  auto unbind_unused_op_images = [&](uint32_t keep_ops) {
    if (bound_op_only.empty()) return;
    std::set<int> needed;
    float max_img = (float)(shader_enabled() ? IV_LAYER_TEX_BASE : 0xffffffU);
    for (uint32_t i = 0; i < keep_ops; ++i) {
      if (ops_buf[i].kind != IV_OP_LAYER_RENDER || !ops_buf[i].u.layer_render.instance_count) continue;
      const float *p = ops_buf[i].u.layer_render.instances;
      for (uint32_t k = 0; k < ops_buf[i].u.layer_render.instance_count; ++k, p += IV_INSTANCE_FLOATS) {
        float tid = p[20];
        if (tid > 0 && tid <= max_img && tid == truncf(tid)) needed.insert((int)tid);
      }
    }
    std::vector<int> kept_ids;
    for (int id : bound_op_only) {
      if (needed.count(id)) {
        kept_ids.push_back(id);
      } else {
        auto bit = s->bound.find(id);
        if (bit != s->bound.end() && bit->second < s->image_frame_seq) unbind_image(s, id);
      }
    }
    bound_op_only.swap(kept_ids);
  };
  for (;;) {
    if (frame.origin_x != 0 || frame.origin_y != 0)
      result = iv_layout_encode(s->host, &frame, data, floats, packet, sizeof(packet), &length, &lease);
    else
      result = iv_host_encode(s->host, &frame, data, floats, packet, sizeof(packet), &length, &lease);
    if (retrying && result == IV_STALE) {
      result = IV_LIMIT;
      break;
    }
    if (result != IV_LIMIT) break;
    if (frame.op_count > 0) {
      if (frame.op_count == 1 && !unacked_ops.empty()) {
        QueuedOp &head = unacked_ops.front();
        uint32_t hol_layer = 0;
        size_t head_scene_bytes = 168U + (size_t)frame.damage_count * 16U +
                                  (size_t)frame.instance_count * IV_INSTANCE_FLOATS * 4U + head.wire_bytes;
        if (head_scene_bytes > (size_t)IV_MAX_BYTES && head.seq > sent_op_seq &&
            is_layer_write_op(&head.op, &hol_layer, NULL)) {
          iv_op drop = {};
          drop.kind = IV_OP_LAYER_DROP;
          drop.u.layer_drop.layer = hol_layer;
          size_t dbytes = op_wire_size(&drop);
          unacked_op_bytes = unacked_op_bytes - head.wire_bytes + dbytes;
          head.op = drop;
          head.storage.clear();
          head.wire_bytes = dbytes;
          ops_buf[0] = drop;
          unbind_unused_op_images(1);
          BlockedLayer *b = block_layer(hol_layer, false);
          if (b && head.seq > layer_event_seq) {
            b->owed_reset = true;
            b->settle_at_ms = b->until_ms + layer_refusal_grace_ms();
            request_reset(b->settle_at_ms);
          }
          retrying = 1;
          continue;
        }
      }
      frame.op_count /= 2;
      if (!frame.op_count) {
        frame.ops_first_seq = 0;
        frame.ops = NULL;
        // H10: Try staging head op's images in this packet (with op_count == 0) before unbinding them,
        // so the head op can execute in the next packet without re-uploading the same images.
        if (!kept_head_op_images_for_stage && !bound_op_only.empty()) {
          unbind_unused_op_images(1);
          kept_head_op_images_for_stage = true;
        } else {
          unbind_unused_op_images(0);
        }
      } else {
        unbind_unused_op_images(frame.op_count);
      }
      retrying = 1;
      continue;
    }
    if (kept_head_op_images_for_stage && !bound_op_only.empty()) {
      // Scene + head-op image(s) alone did not fit: unbind op-only images so the main scene can ship,
      // and replace the unstageable head layer-render op with a drop + block for bounded forward progress.
      kept_head_op_images_for_stage = false;
      unbind_unused_op_images(0);
      if (!unacked_ops.empty()) {
        QueuedOp &head = unacked_ops.front();
        uint32_t hol_layer = 0;
        if (head.op.kind == IV_OP_LAYER_RENDER && head.seq > sent_op_seq &&
            is_layer_write_op(&head.op, &hol_layer, NULL)) {
          iv_op drop = {};
          drop.kind = IV_OP_LAYER_DROP;
          drop.u.layer_drop.layer = hol_layer;
          size_t dbytes = op_wire_size(&drop);
          unacked_op_bytes = unacked_op_bytes - head.wire_bytes + dbytes;
          head.op = drop;
          head.storage.clear();
          head.wire_bytes = dbytes;
          BlockedLayer *b = block_layer(hol_layer, false);
          if (b && head.seq > layer_event_seq) {
            b->owed_reset = true;
            b->settle_at_ms = b->until_ms + layer_refusal_grace_ms();
            request_reset(b->settle_at_ms);
          }
        }
      }
      retrying = 1;
      continue;
    }
    retrying = 1;
    iv_result eviction = evict_image(s);
    if (eviction == IV_LIMIT) break;
    if (eviction != IV_OK) {
      diagnose(s, IV_DIAG_IMAGE_FAILED, eviction, 0);
      break;
    }
  }
  uint32_t sent_ops = frame.op_count;
  frame.ops = NULL;
  frame.op_count = 0;
  frame.ops_first_seq = 0;
  if (result != IV_OK) {
    diagnose(s, IV_DIAG_ENCODE_FAILED, result, 0);
    return;
  }
  s->image_drops = 0;
  drawing = NULL;
  iv_remote_slots_assign(&s->frames, &lease, frame.ticket);
  if (!sink.packet(sink.context, &lease, packet, length)) {
    iv_remote_retire(&lease, IV_CANCELED);
    result = IV_NO_SPACE;
    diagnose(s, IV_DIAG_ENCODE_FAILED, result, 0);
  } else {
    s->atlas_retry = 0;
    if (sent_ops > 0 && unacked_ops.size() >= sent_ops) {
      uint64_t last_sent = unacked_ops[sent_ops - 1].seq;
      if (last_sent > sent_op_seq) sent_op_seq = last_sent;
      epoch_ops_sent = true;
    }
    // Packet is already accepted by the sink; post-submission bookkeeping must never re-diagnose encode failure.
    try {
      if (sent_ops < unacked_ops.size()) {
        bool newly_owed = owed_surfaces.insert(s->wid).second;
        if (newly_owed) {
          owed_idle_fires = 0;
          owed_last_acked_seq = acked_op_seq;
          owed_timer_armed = false;
          ++owed_timer_gen;
        }
        arm_owed_timer();
      } else {
        owed_surfaces.erase(s->wid);
      }
    } catch (...) {}
  }
  } catch (...) {
    frame.ops = NULL;
    frame.op_count = 0;
    frame.ops_first_seq = 0;
    free(storage);
    result = IV_NO_SPACE;
    diagnose(s, IV_DIAG_ENCODE_FAILED, result, 0);
  }
}

static void recover_atlas(Surface *s) {
  int evicted = 0;
  for (int i = 1; i <= MaxSurfaces; i++) {
    Surface *other = surfaces[i];
    if (!other) continue;
    std::vector<int> stale;
    for (auto &b : other->bound)
      if (b.second < other->image_frame_seq) stale.push_back(b.first);
    for (int id : stale) {
      iv_result rc = unbind_image(other, id);
      if (rc == IV_OK) evicted = 1;
      else diagnose(other, IV_DIAG_IMAGE_FAILED, rc, 0);
    }
  }
  if (evicted || !s->atlas_retry) {
    s->atlas_retry = 1;
    schedule(s);
  } else diagnose(s, IV_DIAG_ENCODE_FAILED, IV_LIMIT, 0);
}

iv_result iv_remote_tick(double ms) {
  if (ticking || current) return IV_NO_SPACE;
  if (!configured || !isfinite(ms)) return IV_INVALID;
  ++busy;
  ticking = 1;
  drain();
  flush_reset_tail();
  scheduled_in_tick = scheduled_external = 0;
  iv_result rc = IV_OK;
  for (int i = 1; i <= MaxSurfaces; i++) {
    Surface *s = surfaces[i];
    if (!s || !s->host || !s->pending || s->paused || !(s->layout_w > 0)) continue;
    unsigned slot = available(s, ms);
    if (slot == IV_SLOTS) continue;
    mb_text_window(&s->text_refusals);
    result = iv_host_begin(s->host, slot, &s->target_bounds, &frame);
    if (result == IV_OK) {
      current = drawing = s;
      s->full = s->pending = 0;
      frame_lost = mb_render_atlas_lost_bumps();
      frame_text_gen = mb_text_generation_now();
      last_frame_atlas_gen = frame.atlas_generation;
      last_frame_lost = frame_lost;
      last_frame_text_gen = frame_text_gen;
      ivr_frame(s->wid, s->layout_w, s->layout_h, frame.scale, ms);
      iv_remote_abort(s->wid);
      current = NULL;
      mb_text_window(NULL);
      if (s->host && mb_render_atlas_lost_bumps() != frame_lost) {
        result = IV_LIMIT;
        recover_atlas(s);
      }
    } else mb_text_window(NULL);
    if (result != IV_OK) rc = result;
  }
  ticking = 0;
  --busy;
  free_doomed();
  return rc;
}

// ---- Windowless input ----

iv_result iv_remote_set_input_callbacks(const iv_remote_input_v1 *callbacks) {
  iv_remote_input_v1 valid;
  iv_result rc = iv_remote_validate_input_v1(callbacks, &valid);
  if (rc == IV_OK) input_cb = valid;
  return rc;
}

void iv_remote_input_pointer(int id, int kind, double x, double y, int button, int mods, double ms) {
  Surface *s = surface(id);
  if (!s || mb_embed_is_click_through(1, s->flags)) return;
  Dispatch d(s, mods, ms);
  unsigned bit = button >= 0 && button < 32 ? 1u << button : 0;
  hovered = id;
  switch (kind) {
    case IV_REMOTE_POINTER_DOWN:
      s->buttons |= bit;
      s->pressing = button == 0;
      s->drag_asked = 0;
      ivr_pointer(id, 0, x, y, button);
      s->pressing = 0;
      if (s->drag_asked && s->host && input_cb.request_drag) input_cb.request_drag(input_cb.context, id);
      s->drag_asked = 0;
      break;
    case IV_REMOTE_POINTER_MOVE: ivr_pointer(id, 1, x, y, 0); break;
    case IV_REMOTE_POINTER_UP:
      if (!(s->buttons & bit)) break;
      s->buttons &= ~bit;
      ivr_pointer(id, 2, x, y, button);
      break;
    case IV_REMOTE_POINTER_LEAVE: ivr_pointer(id, 7, -1, -1, 0); break;
    case IV_REMOTE_POINTER_CANCEL:
      if (!(s->buttons & bit)) break;
      s->buttons &= ~bit;
      ivr_pointer(id, 3, -1, -1, button);
      break;
    default: break;
  }
}

void iv_remote_input_wheel(int id, double x, double y, double dx, double dy, int phase, int mods, double ms) {
  Surface *s = surface(id);
  if (!s || mb_embed_is_click_through(1, s->flags)) return;
  Dispatch d(s, mods, ms);
  hovered = id;
  ivr_wheel(id, x, y, dx, dy, (phase & 15) | ((mods & 15) << 4));
}

static void cancel_presses(Surface *s) {
  Dispatch d(s, -1, -1);
  for (int b = 0; b < 32 && s->host; b++)
    if (s->buttons & (1u << b)) {
      s->buttons &= ~(1u << b);
      ivr_pointer(s->wid, 3, -1, -1, b);
    }
}

void iv_remote_input_capture_lost(int id) {
  if (Surface *s = surface(id)) cancel_presses(s);
}

static void set_focus(Surface *s, int focused) {
  Dispatch d(s, -1, -1);
  s->focused = focused != 0;
  if (!focused) {
    std::set<int> held;
    held.swap(s->keys);
    for (int code : held) ivr_outside(19, code, 0);
    if (held.count(1032)) ivr_outside(18, 0, 0);
    modifiers = 0;
  }
  int state = 0;
  for (int i = 1; i <= MaxSurfaces; i++) state |= ivr_window_state(i);
  ivr_state(state);
  schedule(s);
}

void iv_remote_input_focus(int id, int focused) {
  Surface *s = surface(id);
  if (s && !(focused && mb_embed_is_non_activating(1, s->flags))) set_focus(s, focused);
}

int iv_remote_input_key(int id, int down, int keycode, int mods, double ms) {
  Surface *s = surface(id);
  if (!s) return 0;
  Dispatch d(s, mods, ms);
  if (!keycode) {
    ivr_key(id, 0, modifiers);
    return 0;
  }
  if (!down) {
    if (!s->keys.erase(keycode)) return 0;
    if (keycode == 1032) ivr_outside(18, 0, 0);
    ivr_outside(19, keycode, modifiers);
    return 1;
  }
  if (keycode >= 1000 && keycode != 1032 && (modifiers & (2 | 8))) {
    if (s->handler && s->handler(id, keycode, modifiers, s->handler_context)) return 1;
    if (s->unhandled) s->unhandled(id, keycode, modifiers);
    if (!s->host) return 1;
  }
  int repeat = !s->keys.insert(keycode).second;
  if (keycode == 1032 && !repeat) ivr_outside(18, 0, 1);
  ivr_key(id, keycode, modifiers);
  return 1;
}

void iv_remote_input_text_utf16(int id, int kind, const uint16_t *utf16, size_t length, int sel_start,
                                int sel_count) {
  Surface *s = surface(id);
  if (!s) return;
  size_t n = iv_remote_utf16_to_utf8(utf16, length, NULL, 0);
  if (n > INT_MAX) return;
  std::string text(n, '\0');
  iv_remote_utf16_to_utf8(utf16, length, &text[0], n);
  Dispatch d(s, -1, -1);
  ivr_text(id, kind, text.c_str(), (int)n, sel_start, sel_count);
}

void iv_remote_input_ax_action(int id, const char *utf8, size_t length) {
  Surface *s = surface(id);
  if (!s || !utf8 || !length) return;
  s->actions.emplace_back(utf8, length);
  schedule(s);
}

int iv_remote_hit_test(int id, double x, double y) {
  Surface *s = surface(id);
  if (!s || mb_embed_is_click_through(1, s->flags)) return 0;
  int count = (int)(s->hit_rects.size() / 4);
  return iv_remote_hit_rects_contains(count ? s->hit_rects.data() : NULL, count, x, y) &&
         (!sink.hit || sink.hit(sink.context, id, x, y));
}

// ---- The app's outputs: cursor, IME, clipboard, accessibility ----

extern "C" {

void ivr_cursor(int kind) {
  int id = current ? current->wid : hovered;
  if (input_cb.set_cursor && surface(id)) input_cb.set_cursor(input_cb.context, id, kind);
}

void ivr_ime(int on, double x, double y, double w, double h, const char *p, int n, int a, int b) {
  if (!current || !input_cb.set_ime) return;
  int start = a > 0 ? a : 0, count = b - start > 0 ? b - start : 0;
  int len = on && p && n > 0 ? n : 0;
  input_cb.set_ime(input_cb.context, current->wid, on != 0, x, y, w, h, len ? p : "", (size_t)len, start, count);
}

int ivr_clipboard_set(const char *p, int n) {
  if (!input_cb.set_clipboard || n < 0 || (n && !p)) return 0;
  return input_cb.set_clipboard(input_cb.context, n ? p : "", (size_t)n) != 0;
}

int ivr_ax_enabled(void) { return current && (input_cb.set_ax_tree || !current->actions.empty()); }
void ivr_ax_tree(const char *p, int n) {
  if (current && input_cb.set_ax_tree && n >= 0)
    input_cb.set_ax_tree(input_cb.context, current->wid, (const uint8_t *)p, (size_t)n);
}
int ivr_ax_count(void) { return current ? (int)current->actions.size() : 0; }
const char *ivr_ax_next(void) {
  if (!ivr_ax_count()) return NULL;
  current->ax_message = current->actions.front();
  current->actions.erase(current->actions.begin());
  return current->ax_message.c_str();
}

// ---- Wire v2 GPU ops (HLSL custom shaders, offscreen layer render, 2D meshes, and 3D passes) ----

int ivr_shader_lang(void) { return IV_SHADER_LANG_HLSL; }
int ivr_shader_supported(void) { return shader_enabled() ? 1 : 0; }
int ivr_layer_supported(void) { return shader_enabled() ? 1 : 0; }
int ivr_layer_render_supported(void) { return layer_render_enabled() ? 1 : 0; }
int ivr_mesh_supported(void) { return mesh_enabled() ? 1 : 0; }
int ivr_import_supported(void) { return 0; }
int ivr_gpu3d_enabled(void) { return gpu3d_enabled() ? 1 : 0; }
int ivr_gpu3d_caps(void) { return gpu3d_enabled() ? (int)g3d_runtime_caps : 0; }

int ivr_shader_create(int wid, int id, const char *hlsl, int hlsl_len) {
  if (!shader_enabled() || id <= 0 || !hlsl || hlsl_len <= 0 || hlsl_len > IV_MAX_SHADER_SOURCE) return 0;
  if (memchr(hlsl, 0, (size_t)hlsl_len) != NULL || !is_valid_utf8((const uint8_t *)hlsl, (size_t)hlsl_len)) return 0;
  try {
    uint32_t pid = (uint32_t)id;
    std::string src(hlsl, (size_t)hlsl_len);
    auto it = shader_programs.find(pid);
    if (enqueued_programs.count(pid) && !failed_programs.count(pid) && it != shader_programs.end() && it->second == src)
      return 1;
    if (!enqueued_programs.count(pid) && enqueued_programs.size() >= IV_MAX_PROGRAMS) return 0;
    iv_op op = {};
    op.kind = IV_OP_PROGRAM;
    op.u.program.id = pid;
    op.u.program.lang = IV_SHADER_LANG_HLSL;
    op.u.program.length = (uint32_t)hlsl_len;
    op.u.program.source = src.data();
    OpQueueTx tx;
    if (!queue_op(&op, (const uint8_t *)src.data(), src.size())) return 0;
    uint64_t def_seq = unacked_ops.back().seq;
    auto &slot_src = shader_programs[pid];
    auto &slot_seq = program_def_seq[pid];
    enqueued_programs.insert(pid);
    slot_src = std::move(src);
    slot_seq = def_seq;
    failed_programs.erase(pid);
    tx.commit();
    schedule_any(wid);
    return 1;
  } catch (...) {
    return 0;
  }
}

void ivr_shader_destroy(int id) {
  if (id <= 0) return;
  try {
    uint32_t pid = (uint32_t)id;
    bool was_enqueued = enqueued_programs.count(pid) != 0;
    if (was_enqueued) {
      iv_op op = {};
      op.kind = IV_OP_PROGRAM_DROP;
      op.u.program_drop.id = pid;
      if (!queue_op(&op, NULL, 0)) return;
      schedule_any(0);
    }
    shader_programs.erase(pid);
    program_def_seq.erase(pid);
    failed_programs.erase(pid);
    enqueued_programs.erase(pid);
  } catch (...) {}
}

int ivr_shader_run(int wid, int prog_id, int layer_id, int w, int h, const double *uniforms, int n_uniforms,
                   const int *tex_ids, int n_tex, int flags) {
  if (!shader_enabled() || prog_id <= 0 || layer_id <= 0 ||
      layer_id > (int)(0xffffffU - IV_LAYER_TEX_BASE) || w <= 0 || w > IV_MAX_SIDE || h <= 0 || h > IV_MAX_SIDE)
    return 0;
  if (flags & ~(IV_SHADER_FLAG_FLOAT16 | IV_SHADER_FLAG_MIPMAPS)) return 0;
  if (n_uniforms < 0 || (n_uniforms > 0 && !uniforms) || n_tex < 0 || (n_tex > 0 && !tex_ids)) return 0;
  try {
    uint32_t pid = (uint32_t)prog_id, lid = (uint32_t)layer_id;
    if (failed_programs.count(pid)) return 0;
    auto pit = shader_programs.find(pid);
    if (pit == shader_programs.end()) return 0;
    if (layer_refuses_write(layer_id)) return 0;
    if (!layers_sent.count(lid) && layers_sent.size() >= IV_MAX_LAYERS) return 0;
    bool want_f16 = (flags & IV_SHADER_FLAG_FLOAT16) != 0;
    bool want_mips = ((flags & IV_SHADER_FLAG_MIPMAPS) != 0) && (w > 1 || h > 1);
    if (guest_layer_tex_bytes(w, h, want_f16, want_mips) > (size_t)sink_live_bytes) return 0;

    iv_op run = {};
    run.kind = IV_OP_SHADER_RUN;
    run.u.shader_run.program = pid;
    run.u.shader_run.layer = lid;
    run.u.shader_run.width = (uint32_t)w;
    run.u.shader_run.height = (uint32_t)h;
    run.u.shader_run.flags = (uint32_t)flags;
    int nt = n_tex > IV_MAX_SHADER_INPUTS ? IV_MAX_SHADER_INPUTS : n_tex;
    uint32_t target_tid = (uint32_t)IV_LAYER_TEX_BASE + lid;
    for (int i = 0; i < nt; ++i) {
      if (tex_ids[i] < 0) return 0;
      uint32_t tid = (uint32_t)tex_ids[i];
      if (tid != 0 && (tid <= IV_LAYER_TEX_BASE || tid > 0xffffffU || tid == target_tid)) return 0;
      run.u.shader_run.inputs[i] = tid;
    }
    int nu = n_uniforms > IV_MAX_SHADER_UNIFORMS ? IV_MAX_SHADER_UNIFORMS : n_uniforms;
    run.u.shader_run.uniform_count = (uint32_t)nu;
    for (int i = 0; i < nu; ++i) {
      float fv = (float)uniforms[i];
      if (!isfinite(fv)) return 0;
      run.u.shader_run.uniforms[i] = fv;
    }
    if (iv_wire_op_check(&run) != IV_OK) return 0;

    bool need_prog = !enqueued_programs.count(pid);
    if (need_prog && enqueued_programs.size() >= IV_MAX_PROGRAMS) return 0;
    iv_op prog_op = {};
    prog_op.kind = IV_OP_PROGRAM;
    prog_op.u.program.id = pid;
    prog_op.u.program.lang = IV_SHADER_LANG_HLSL;
    prog_op.u.program.length = (uint32_t)pit->second.size();
    prog_op.u.program.source = pit->second.data();
    if (need_prog && iv_wire_op_check(&prog_op) != IV_OK) return 0;
    size_t need_count = need_prog ? 2U : 1U;
    size_t need_bytes = op_wire_size(&run) + (need_prog ? op_wire_size(&prog_op) : 0U);
    if (unacked_ops.size() >= (size_t)MaxUnackedOps || need_count > (size_t)MaxUnackedOps - unacked_ops.size() ||
        unacked_op_bytes >= (size_t)MaxQueuedOpBytes || need_bytes > (size_t)MaxQueuedOpBytes - unacked_op_bytes)
      return 0;
    OpQueueTx tx;
    uint64_t prog_def_seq_new = 0;
    if (need_prog) {
      if (!queue_op(&prog_op, (const uint8_t *)pit->second.data(), pit->second.size())) return 0;
      prog_def_seq_new = unacked_ops.back().seq;
    }
    if (!queue_op(&run, NULL, 0)) return 0;
    if (need_prog) {
      auto &slot_seq = program_def_seq[pid];
      enqueued_programs.insert(pid);
      slot_seq = prog_def_seq_new;
    }
    layers_sent.insert(lid);
    tx.commit();
    g3d_clear_layer_rt_mirror(lid);
    clear_layer_owed_reset(layer_id);
    schedule_any(wid);
    return 1;
  } catch (...) {
    return 0;
  }
}

int ivr_layer_import(int, int, int, int, int, int) { return 0; }

void ivr_layer_destroy(int wid, int layer_id) {
  if (layer_id <= 0) return;
  try {
    uint32_t lid = (uint32_t)layer_id;
    bool was_sent = layers_sent.count(lid) != 0;
    if (was_sent) {
      iv_op op = {};
      op.kind = IV_OP_LAYER_DROP;
      op.u.layer_drop.layer = lid;
      if (!queue_op(&op, NULL, 0)) return;
      schedule_any(wid);
    }
    g3d_clear_layer_rt_mirror(lid);
    blocked_layers.erase(lid);
    recompute_delayed_reset();
    layers_sent.erase(lid);
  } catch (...) {}
}

int ivr_layer_render(int wid, int layer_id, int pw, int ph, double scale, const float *inst, int count) {
  if (!layer_render_enabled()) return 0;
  if (layer_id <= 0 || layer_id > (int)(0xffffffU - IV_LAYER_TEX_BASE) ||
      pw <= 0 || pw > IV_MAX_SIDE || ph <= 0 || ph > IV_MAX_SIDE ||
      !isfinite(scale) || !(scale > 0.0 && scale <= 16.0) || count < 0 || count > IV_MAX_INSTANCES ||
      (count > 0 && !inst))
    return 0;
  try {
    if (layer_refuses_write(layer_id)) return 0;
    if (iv_host_atlas_refused()) return 0;
    int32_t cur_lost = mb_render_atlas_lost_bumps();
    int32_t cur_text_gen = mb_text_generation_now();
    if (drawing ? (cur_lost != frame_lost || cur_text_gen != frame_text_gen)
                : (cur_lost != last_frame_lost || cur_text_gen != last_frame_text_gen))
      return 0;
    uint32_t op_atlas_gen = drawing ? frame.atlas_generation : last_frame_atlas_gen;
    uint32_t lid = (uint32_t)layer_id;
    if (!layers_sent.count(lid) && layers_sent.size() >= IV_MAX_LAYERS) return 0;
    if (guest_layer_tex_bytes(pw, ph, false, false) > (size_t)sink_live_bytes) return 0;
    const float *rows = inst;
    int n = count;
    float *storage = NULL;
    struct LayerStorageGuard {
      float *p;
      ~LayerStorageGuard() { free(p); }
    } storage_guard{NULL};
    if (n > 0) {
      iv_result er = expand_rows(&rows, &n, &storage);
      storage_guard.p = storage;
      if (er != IV_OK) return 0;
    }
    if (n > IV_MAX_LAYER_RENDER_INSTANCES) return 0;
    size_t inst_bytes = (size_t)n * IV_INSTANCE_FLOATS * sizeof(float);
    if (8U + 24U + inst_bytes > (size_t)IV_MAX_LAYER_RENDER_BYTES) return 0;
    iv_op op = {};
    op.kind = IV_OP_LAYER_RENDER;
    op.u.layer_render.layer = lid;
    op.u.layer_render.width = (uint32_t)pw;
    op.u.layer_render.height = (uint32_t)ph;
    op.u.layer_render.atlas_generation = op_atlas_gen;
    op.u.layer_render.instance_count = (uint32_t)n;
    op.u.layer_render.scale = (float)scale;
    op.u.layer_render.instances = inst_bytes ? rows : NULL;
    OpQueueTx tx;
    bool ok = queue_op(&op, inst_bytes ? (const uint8_t *)rows : NULL, inst_bytes);
    if (!ok) return 0;
    layers_sent.insert(lid);
    tx.commit();
    g3d_clear_layer_rt_mirror(lid);
    clear_layer_owed_reset(layer_id);
    schedule_any(wid);
    return 1;
  } catch (...) {
    return 0;
  }
}

int ivr_mesh_draw_batch(int wid, int target_layer_id, int phys_w, int phys_h, int clear,
                        const float *verts, int n_verts, const int32_t *indices, int n_indices,
                        const float *cmds, int n_cmds) {
  if (!mesh_enabled()) return 0;
  if (target_layer_id <= 0 || target_layer_id > (int)(0xffffffU - IV_LAYER_TEX_BASE) ||
      phys_w <= 0 || phys_w > IV_MAX_SIDE || phys_h <= 0 || phys_h > IV_MAX_SIDE)
    return 0;
  if (n_verts <= 0 || n_indices < 3 || n_cmds <= 0 || n_cmds > IV_MAX_MESH_CMDS || !verts || !indices || !cmds)
    return 0;
  try {
    uint32_t lid = (uint32_t)target_layer_id;
    if (layer_refuses_write(target_layer_id)) return 0;
    if (!layers_sent.count(lid) && layers_sent.size() >= IV_MAX_LAYERS) return 0;
    if (guest_layer_tex_bytes(phys_w, phys_h, false, false) > (size_t)sink_live_bytes) return 0;
    if ((uint32_t)n_verts > IV_MAX_MESH_DRAW_BYTES / (4U * IV_MESH_VERT_FLOATS) ||
        (uint32_t)n_indices > IV_MAX_MESH_DRAW_BYTES / 4U)
      return 0;
    size_t vbytes = (size_t)n_verts * (4U * IV_MESH_VERT_FLOATS);
    size_t ibytes = (size_t)n_indices * 4U;
    size_t cbytes = (size_t)n_cmds * (4U * IV_MESH_CMD_FLOATS);
    if (8U + 28U + vbytes + ibytes + cbytes > (size_t)IV_MAX_MESH_DRAW_BYTES) return 0;
    for (int i = 0; i < n_indices; ++i)
      if (indices[i] < 0) return 0;
    std::vector<uint8_t> packed(vbytes + ibytes + cbytes);
    memcpy(packed.data(), verts, vbytes);
    uint32_t *dst_i = (uint32_t *)(packed.data() + vbytes);
    for (int i = 0; i < n_indices; ++i) dst_i[i] = (uint32_t)indices[i];
    memcpy(packed.data() + vbytes + ibytes, cmds, cbytes);
    iv_op op = {};
    op.kind = IV_OP_MESH_DRAW;
    op.u.mesh_draw.layer = lid;
    op.u.mesh_draw.width = (uint32_t)phys_w;
    op.u.mesh_draw.height = (uint32_t)phys_h;
    op.u.mesh_draw.flags = clear ? IV_MESH_FLAG_CLEAR : 0;
    op.u.mesh_draw.vertex_count = (uint32_t)n_verts;
    op.u.mesh_draw.index_count = (uint32_t)n_indices;
    op.u.mesh_draw.command_count = (uint32_t)n_cmds;
    op.u.mesh_draw.verts = (const float *)packed.data();
    op.u.mesh_draw.indices = (const uint32_t *)(packed.data() + vbytes);
    op.u.mesh_draw.cmds = (const float *)(packed.data() + vbytes + ibytes);
    OpQueueTx tx;
    if (!queue_op(&op, packed.data(), packed.size())) return 0;
    layers_sent.insert(lid);
    tx.commit();
    g3d_clear_layer_rt_mirror(lid);
    if (clear) clear_layer_owed_reset(target_layer_id);
    schedule_any(wid);
    return 1;
  } catch (...) {
    return 0;
  }
}

static bool g3d_enqueue_buffer_chunks(uint32_t id, uint32_t usage, const uint8_t *data, uint32_t total_len) {
  size_t n_chunks = ((size_t)total_len + IV_G3D_CHUNK_MAX - 1U) / IV_G3D_CHUNK_MAX;
  size_t total_wire = n_chunks * (8U + 20U) + (size_t)total_len;
  if (unacked_ops.size() >= (size_t)MaxUnackedOps || n_chunks > (size_t)MaxUnackedOps - unacked_ops.size() ||
      unacked_op_bytes >= (size_t)MaxQueuedOpBytes || total_wire > (size_t)MaxQueuedOpBytes - unacked_op_bytes ||
      unacked_g3d_upload_bytes >= (size_t)MaxQueuedG3dUploadBytes ||
      total_wire > (size_t)MaxQueuedG3dUploadBytes - unacked_g3d_upload_bytes)
    return false;
  size_t start_size = unacked_ops.size();
  uint64_t start_seq = next_op_seq;
  size_t start_bytes = unacked_op_bytes;
  size_t start_upload = unacked_g3d_upload_bytes;
  for (uint32_t off = 0; off < total_len;) {
    uint32_t clen = total_len - off > IV_G3D_CHUNK_MAX ? IV_G3D_CHUNK_MAX : (total_len - off);
    iv_op op = {};
    op.kind = IV_OP_G3D_BUFFER;
    op.u.g3d_buffer.id = id;
    op.u.g3d_buffer.usage = usage;
    op.u.g3d_buffer.total_length = total_len;
    op.u.g3d_buffer.offset = off;
    op.u.g3d_buffer.length = clen;
    op.u.g3d_buffer.data = data + off;
    if (!queue_op(&op, data + off, clen)) {
      while (unacked_ops.size() > start_size) unacked_ops.pop_back();
      next_op_seq = start_seq;
      unacked_op_bytes = start_bytes;
      unacked_g3d_upload_bytes = start_upload;
      return false;
    }
    off += clen;
  }
  return true;
}

int ivr_gpu3d_buffer_create(int wid, int id, int usage, const uint8_t *data, int len) {
  if (!gpu3d_enabled() || id <= 0 || usage < 0 || usage > 3 || !data || len <= 0 || len > IV_G3D_BUFFER_MAX)
    return 0;
  if ((usage == 1 && (len % 2) != 0) || (usage == 2 && (len % 4) != 0) || (usage == 3 && len > 65536)) return 0;
  try {
    uint32_t bid = (uint32_t)id;
    auto oit = g3d_buffers.find(bid);
    if (oit == g3d_buffers.end() && g3d_buffers.size() >= IV_MAX_G3D_BUFFERS) return 0;
    size_t old_len = oit != g3d_buffers.end() ? oit->second.total_length : 0;
    size_t used_other = g3d_live_buffer_bytes - old_len;
    if (used_other > (size_t)IV_GPU3D_LIVE_BYTES || (size_t)len > (size_t)IV_GPU3D_LIVE_BYTES - used_other) return 0;
    G3dBufferInfo info;
    info.usage = (uint32_t)usage;
    info.total_length = (uint32_t)len;
    info.has_shadow = (len <= IV_G3D_SHADOW_MAX);
    if (info.has_shadow) info.shadow.assign(data, data + len);
    OpQueueTx tx;
    if (!g3d_enqueue_buffer_chunks(bid, (uint32_t)usage, data, (uint32_t)len)) return 0;
    g3d_buffers[bid] = std::move(info);
    tx.commit();
    g3d_live_buffer_bytes = g3d_live_buffer_bytes - old_len + (size_t)len;
    g3d_failed_buffers.erase(bid);
    schedule_any(wid);
    return 1;
  } catch (...) {
    return 0;
  }
}

int ivr_gpu3d_buffer_update(int wid, int id, int offset, const uint8_t *data, int len) {
  if (!gpu3d_enabled() || id <= 0 || offset < 0 || !data || len <= 0) return 0;
  try {
    uint32_t bid = (uint32_t)id;
    auto it = g3d_buffers.find(bid);
    if (it == g3d_buffers.end() || !it->second.has_shadow) return 0;
    G3dBufferInfo &info = it->second;
    if ((size_t)offset > info.total_length || (size_t)len > info.total_length - (size_t)offset) return 0;
    std::vector<uint8_t> next_shadow = info.shadow;
    memcpy(next_shadow.data() + (size_t)offset, data, (size_t)len);
    if (!g3d_enqueue_buffer_chunks(bid, info.usage, next_shadow.data(), info.total_length)) return 0;
    info.shadow = std::move(next_shadow);
    g3d_failed_buffers.erase(bid);
    schedule_any(wid);
    return 1;
  } catch (...) {
    return 0;
  }
}

void ivr_gpu3d_buffer_destroy(int wid, int id) {
  if (id <= 0) return;
  try {
    uint32_t bid = (uint32_t)id;
    auto it = g3d_buffers.find(bid);
    if (it == g3d_buffers.end()) {
      g3d_failed_buffers.erase(bid);
      return;
    }
    iv_op drop = {};
    drop.kind = IV_OP_G3D_BUFFER_DROP;
    drop.u.g3d_buffer_drop.id = bid;
    if (!queue_op(&drop, NULL, 0)) return;
    g3d_live_buffer_bytes -= it->second.total_length;
    g3d_buffers.erase(it);
    g3d_failed_buffers.erase(bid);
    schedule_any(wid);
  } catch (...) {}
}

int ivr_gpu3d_sampler_create(int wid, int id, int wrap_s, int wrap_t, int mag_f, int min_f, int cmp_f) {
  if (!gpu3d_enabled() || id <= 0 || wrap_s < 0 || wrap_s > 2 || wrap_t < 0 || wrap_t > 2 ||
      mag_f < 0 || mag_f > 5 || min_f < 0 || min_f > 5 || cmp_f < 0 || cmp_f > 8)
    return 0;
  try {
    uint32_t sid = (uint32_t)id;
    if (!g3d_samplers.count(sid) && g3d_samplers.size() >= IV_MAX_G3D_SAMPLERS) return 0;
    iv_op op = {};
    op.kind = IV_OP_G3D_SAMPLER;
    op.u.g3d_sampler.id = sid;
    op.u.g3d_sampler.wrap_s = (uint32_t)wrap_s;
    op.u.g3d_sampler.wrap_t = (uint32_t)wrap_t;
    op.u.g3d_sampler.mag_f = (uint32_t)mag_f;
    op.u.g3d_sampler.min_f = (uint32_t)min_f;
    op.u.g3d_sampler.cmp_f = (uint32_t)cmp_f;
    OpQueueTx tx;
    if (!queue_op(&op, NULL, 0)) return 0;
    g3d_samplers.insert(sid);
    tx.commit();
    g3d_failed_samplers.erase(sid);
    schedule_any(wid);
    return 1;
  } catch (...) {
    return 0;
  }
}

void ivr_gpu3d_sampler_destroy(int wid, int id) {
  if (id <= 0) return;
  try {
    uint32_t sid = (uint32_t)id;
    if (!g3d_samplers.count(sid)) {
      g3d_failed_samplers.erase(sid);
      return;
    }
    iv_op drop = {};
    drop.kind = IV_OP_G3D_SAMPLER_DROP;
    drop.u.g3d_sampler_drop.id = sid;
    if (!queue_op(&drop, NULL, 0)) return;
    g3d_samplers.erase(sid);
    g3d_failed_samplers.erase(sid);
    schedule_any(wid);
  } catch (...) {}
}

int ivr_gpu3d_pipeline_create(int wid, int id, const uint8_t *desc, int desc_len) {
  if (!gpu3d_enabled() || id <= 0 || !desc || desc_len <= 0 || desc_len > IV_G3D_PIPELINE_MAX) return 0;
  try {
    uint32_t pid = (uint32_t)id;
    if (!g3d_pipelines.count(pid) && g3d_pipelines.size() >= IV_MAX_G3D_PIPELINES) return 0;
    iv_op op = {};
    op.kind = IV_OP_G3D_PIPELINE;
    op.u.g3d_pipeline.id = pid;
    op.u.g3d_pipeline.length = (uint32_t)desc_len;
    op.u.g3d_pipeline.data = desc;
    OpQueueTx tx;
    if (!queue_op(&op, desc, (size_t)desc_len)) return 0;
    g3d_pipelines.insert(pid);
    tx.commit();
    g3d_failed_pipelines.erase(pid);
    schedule_any(wid);
    return 1;
  } catch (...) {
    return 0;
  }
}

void ivr_gpu3d_pipeline_destroy(int wid, int id) {
  if (id <= 0) return;
  try {
    uint32_t pid = (uint32_t)id;
    if (!g3d_pipelines.count(pid)) {
      g3d_failed_pipelines.erase(pid);
      return;
    }
    iv_op drop = {};
    drop.kind = IV_OP_G3D_PIPELINE_DROP;
    drop.u.g3d_pipeline_drop.id = pid;
    if (!queue_op(&drop, NULL, 0)) return;
    g3d_pipelines.erase(pid);
    g3d_failed_pipelines.erase(pid);
    schedule_any(wid);
  } catch (...) {}
}

static int guest_g3d_pass_scan_cb(void *, int kind, int32_t id) {
  if (id <= 0) return 0;
  uint32_t uid = (uint32_t)id;
  if (kind == MB_GPU3D_SCAN_PIPELINE) return g3d_pipelines.count(uid) && !g3d_failed_pipelines.count(uid);
  if (kind == MB_GPU3D_SCAN_BUFFER) return g3d_buffers.count(uid) && !g3d_failed_buffers.count(uid);
  if (kind == MB_GPU3D_SCAN_SAMPLER) return g3d_samplers.count(uid) && !g3d_failed_samplers.count(uid);
  if (kind == MB_GPU3D_SCAN_TEXTURE) return id > (int32_t)IV_LAYER_TEX_BASE && id <= 0xffffff;
  return 0;
}

int ivr_gpu3d_pass_run(int wid, int target_layer_id, int phys_w, int phys_h, int flags,
                       const uint8_t *pass_bytes, int pass_len) {
  if (!gpu3d_enabled() || target_layer_id <= 0 || target_layer_id > (int)(0xffffffU - IV_LAYER_TEX_BASE) ||
      phys_w <= 0 || phys_w > IV_MAX_SIDE || phys_h <= 0 || phys_h > IV_MAX_SIDE ||
      !pass_bytes || pass_len <= 0 || pass_len > IV_G3D_PASS_MAX)
    return 0;
  try {
    if (!iv_gpu3d_target_flags_allowed((uint32_t)flags, g3d_runtime_caps)) return 0;
    if (layer_refuses_write(target_layer_id)) return 0;
    uint32_t lid = (uint32_t)target_layer_id;
    if (!layers_sent.count(lid) && layers_sent.size() >= IV_MAX_LAYERS) return 0;
    bool want_f16 = (flags & MB_GPU3D_TARGET_FLOAT16) != 0;
    bool has_depth = (flags & MB_GPU3D_TARGET_DEPTH) != 0;
    int samples = (flags & MB_GPU3D_TARGET_MSAA_4X) ? 4 : 1;
    bool mips = ((flags & MB_GPU3D_TARGET_MIPMAPS) != 0) && (phys_w > 1 || phys_h > 1);
    int exec_fmt = want_f16 ? MB_GPU3D_FMT_RGBA16_FLOAT : MB_GPU3D_FMT_BGRA8_UNORM;
    int depth_fmt = has_depth ? MB_GPU3D_FMT_DEPTH24_STENCIL8 : MB_GPU3D_FMT_NONE;
    if (guest_layer_tex_bytes(phys_w, phys_h, want_f16, mips) > (size_t)sink_live_bytes) return 0;
    auto rtit = g3d_layer_rt.find(lid);
    size_t old_rt = rtit != g3d_layer_rt.end() ? rtit->second.rt_bytes : 0;
    uint64_t new_rt = mb_gpu3d_calc_rt_mem(phys_w, phys_h, exec_fmt, depth_fmt, samples, 1);
    size_t other_rt = g3d_live_rt_bytes >= old_rt ? (g3d_live_rt_bytes - old_rt) : 0;
    if (other_rt > (size_t)IV_GPU3D_RT_LIVE_BYTES || new_rt > (uint64_t)((size_t)IV_GPU3D_RT_LIVE_BYTES - other_rt))
      return 0;
    int has_cc = 0;
    if (!mb_gpu3d_pass_scan(pass_bytes, (int64_t)pass_len, phys_w, phys_h, depth_fmt, samples,
                            (int32_t)(IV_LAYER_TEX_BASE + lid), &has_cc, guest_g3d_pass_scan_cb, NULL))
      return 0;
    iv_op op = {};
    op.kind = IV_OP_G3D_PASS;
    op.u.g3d_pass.layer = lid;
    op.u.g3d_pass.width = (uint32_t)phys_w;
    op.u.g3d_pass.height = (uint32_t)phys_h;
    op.u.g3d_pass.flags = (uint32_t)flags;
    op.u.g3d_pass.length = (uint32_t)pass_len;
    op.u.g3d_pass.data = pass_bytes;
    OpQueueTx tx;
    if (!queue_op(&op, pass_bytes, (size_t)pass_len)) return 0;
    layers_sent.insert(lid);
    if (new_rt > 0) g3d_layer_rt[lid] = {phys_w, phys_h, want_f16, mips, (size_t)new_rt};
    else g3d_layer_rt.erase(lid);
    tx.commit();
    g3d_live_rt_bytes = (g3d_live_rt_bytes >= old_rt ? (g3d_live_rt_bytes - old_rt) : 0) + (size_t)new_rt;
    if (has_cc) clear_layer_owed_reset(target_layer_id);
    schedule_any(wid);
    return 1;
  } catch (...) {
    return 0;
  }
}

void ivr_gpu3d_reset(int wid) {
  if (!gpu3d_enabled()) return;
  try {
    iv_op op = {};
    op.kind = IV_OP_G3D_RESET;
    if (!queue_op(&op, NULL, 0)) return;
    g3d_buffers.clear();
    g3d_live_buffer_bytes = 0;
    g3d_layer_rt.clear();
    g3d_live_rt_bytes = 0;
    g3d_samplers.clear();
    g3d_pipelines.clear();
    g3d_failed_buffers.clear();
    g3d_failed_samplers.clear();
    g3d_failed_pipelines.clear();
    if (next_op_seq > g3d_reset_seq) g3d_reset_seq = next_op_seq;
    schedule_any(wid);
  } catch (...) {}
}

}  // extern "C"
