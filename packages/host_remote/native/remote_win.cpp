// The remote host on Windows: no window and no Direct3D device. win_text.cpp shapes and rasterizes text into the
// atlas iv_host.c cuts into tiles, and every frame goes to the embedder's sink as an IV_WIRE packet. Surfaces are
// logical: their size comes from iv_remote_resize and their input from the iv_remote_input_* calls. Wire v2 GPU ops
// (shaders in HLSL, layers, meshes, 3D, imports) are produced via the shared remote_ops.c core.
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
#include <map>
#include <set>
#include <string>
#include <vector>

#include "remote_common.h"
#include "remote_ops.h"
#include "raw_premul.h"
#include "win_orient.h"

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

enum { MaxSurfaces = 32, MaxImages = 2048, MaxDeadlines = 256, DecodeThreads = 3 };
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
  int wid;  // 0: every surface asked for a frame; else that surface's slot starvation checked again
};
static Deadline deadlines[MaxDeadlines];
static int deadline_count;
static iv_remote_op_timers op_timers;
static PTP_TIMER timer;

#ifdef IV_REMOTE_WIN_TEST_HOOKS
static int fail_timer_create_for_test;
extern "C" void iv_remote_win_set_fail_timer_create_for_test(int fail) {
  fail_timer_create_for_test = fail ? 1 : 0;
}
extern "C" void iv_remote_win_drop_timer_for_test(void) {
  if (timer) {
    SetThreadpoolTimer(timer, NULL, 0, 0);
    WaitForThreadpoolTimerCallbacks(timer, TRUE);
    CloseThreadpoolTimer(timer);
    timer = NULL;
  }
}
extern "C" void iv_remote_win_set_layer_cooldown_for_test(double base_ms, double max_ms, double now_ms) {
  ivo_g.layer_cooldown_base_ms = base_ms;
  ivo_g.layer_cooldown_max_ms = max_ms;
  ivo_g.clock_override_ms = now_ms;
  ivo_g.reset_cooldown_ms = base_ms;
  ivo_g.reset_cooldown_until_ms = 0;
  ivo_g.reset_last_sent_ms = 0;
  ivo_g.reset_delayed_at_ms = 0;
  ivo_g.reset_timer_target_ms = 0;
  ivo_g.reset_pending_tail = false;
  ++ivo_g.reset_timer_gen;
  ivo_g.layer_event_seq = 0;
  ivo_blocked_clear(&ivo_g.blocked_layers);
}
extern "C" void iv_remote_win_set_clock_for_test(double now_ms) {
  ivo_g.clock_override_ms = now_ms;
}
#endif

static int any_surface_attached(void) {
  for (int i = 1; i <= MaxSurfaces; i++)
    if (surfaces[i]) return 1;
  return 0;
}

static int core_to_slot_timer(int which) {
  switch (which) {
    case IVO_TIMER_RESET: return IV_REMOTE_TIMER_RESET;
    case IVO_TIMER_OWED: return IV_REMOTE_TIMER_OWED;
  }
  abort();
}

static int slot_to_core_timer(int which) {
  switch (which) {
    case IV_REMOTE_TIMER_RESET: return IVO_TIMER_RESET;
    case IV_REMOTE_TIMER_OWED: return IVO_TIMER_OWED;
  }
  abort();
}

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

static void diagnose(Surface *s, int kind, int detail, double elapsed) {
  if (diagnostic_fn) diagnostic_fn(diagnostic_context, s->wid, kind, detail, elapsed);
}
void iv_remote_set_diagnostic(iv_remote_diag_fn callback, void *context) {
  diagnostic_fn = callback;
  diagnostic_context = context;
}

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

// Wakes from other threads on (a surface attached) or off (the last detached: every wake under way returned).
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

static int ensure_timer(void) {
  if (timer) return 1;
#ifdef IV_REMOTE_WIN_TEST_HOOKS
  if (fail_timer_create_for_test) return 0;
#endif
  timer = CreateThreadpoolTimer(timer_fired, NULL, NULL);
  return timer != NULL;
}

static void arm_timer(void) {
  int has_other = deadline_count > 0;
  double other_at = 0.0;
  if (has_other) {
    other_at = deadlines[0].at;
    for (int i = 1; i < deadline_count; i++) other_at = fmin(other_at, deadlines[i].at);
  }
  double first = 0.0;
  if (!iv_remote_op_timers_earliest(&op_timers, any_surface_attached(), has_other, other_at, &first)) {
    if (timer) SetThreadpoolTimer(timer, NULL, 0, 0);
    return;
  }
  if (!ensure_timer()) return;
  double ms = fmin(fmax(ceil(first - ivr_now()), 1.0), 86400000.0);
  ULARGE_INTEGER due;
  due.QuadPart = (ULONGLONG)(-(LONGLONG)(ms * 10000.0));  // relative, in 100 ns
  FILETIME ft = {due.LowPart, due.HighPart};
  SetThreadpoolTimer(timer, &ft, 0, 0);
}

// A surface's starvation check replaces its last; a frame deadline within a millisecond of another joins it.
static void add_deadline(double at, int wid, double since) {
  int i = 0;
  while (i < deadline_count && (wid ? deadlines[i].wid != wid : deadlines[i].wid || fabs(deadlines[i].at - at) >= 1))
    i++;
  if (i == MaxDeadlines) return;  // (MaxDeadlines wakes already pending: the frames they bring ask again)
  if (i == deadline_count) deadline_count++;
  else if (!wid) at = fmin(at, deadlines[i].at);
  deadlines[i] = {at, since, wid};
  arm_timer();
}

static void schedule(Surface *s);
static unsigned available(Surface *s, double now);
extern "C" void ivr_request_all(void);
static void deliver(Job *j);

// The inbox taken in on the main thread: posted calls, decoded images, due timers.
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
    Surface *s = surface(d.wid);
    if (!d.wid) all = 1;
    else if (s && s->host && s->pending && !s->paused && s->frames.starved_since_ms == d.since) available(s, now);
  }
  int op_done_mask = 0;
  uint64_t op_gen = 0;
  int due_slot;
  while ((due_slot = iv_remote_op_timers_pop_due(&op_timers, now, op_done_mask, &op_gen)) != IV_REMOTE_TIMER_NONE) {
    op_done_mask |= (1 << due_slot);
    ivo_timer(slot_to_core_timer(due_slot), op_gen);
  }
  arm_timer();
  if (all) ivr_request_all();
}

static void free_doomed(void) {
  if (busy || !doomed) return;
  for (Surface *s : *doomed) delete s;
  doomed->clear();
}

// An input or text call on surface `s`: the current surface, its event time and modifiers, as an AppKit event sets.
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
  // A demand-driven sink may never tick again until a lease returns: look again in 100 ms.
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

// What win_text.cpp asks of its host: a frame (the one surface drawing, while one is), and a call made on the main
// thread between frames.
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
  return (double)(t.QuadPart - 116444736000000000ULL) / 10000.0;  // 100 ns since 1601 to ms since 1970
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

// ---- Op-stream host hooks ----

static uint64_t host_epoch(void) { return epoch; }

static int host_surface_state(int wid) {
  Surface *s = surface(wid);
  if (!s || !s->host) return IVO_SURFACE_NONE;
  return s->paused ? IVO_SURFACE_PAUSED : IVO_SURFACE_ACTIVE;
}

static Surface *pick_surface(int wid) {
  Surface *s = current ? current : (wid > 0 ? surface(wid) : NULL);
  if (!s) {
    for (int i = 1; i <= MaxSurfaces; i++) {
      if (!surfaces[i]) continue;
      s = surfaces[i];
      if (!s->paused) break;
    }
  }
  return (s && s->host) ? s : NULL;
}

static void host_schedule_any(int wid) {
  Surface *s = pick_surface(wid);
  if (s && s != drawing) schedule(s);
}

static void host_schedule_surface(int wid) { schedule(surface(wid)); }

static void host_arm_timer(int which, double delay_ms, uint64_t gen) {
  int slot = core_to_slot_timer(which);
  double at = ivr_now() + delay_ms;
  if (iv_remote_op_timers_arm(&op_timers, slot, at, gen)) ivo_timer_cancelled(which);
  arm_timer();
}

extern "C" const ivo_host_fns ivo_host = {
    ivr_now,
    host_epoch,
    host_surface_state,
    host_arm_timer,
    host_schedule_any,
    host_schedule_surface,
    ivr_outside,
};

// ---- Configuration, surfaces ----

iv_result iv_remote_configure(const iv_remote_sink *config, uint64_t start) {
  for (int i = 1; i <= MaxSurfaces; i++)
    if (surfaces[i]) return IV_NO_SPACE;
  if (ticking) return IV_NO_SPACE;
  iv_remote_sink_config valid;
  iv_result rc = iv_remote_validate_sink(config, start, epoch, ivo_g.epoch_ops_sent ? 1 : 0, &valid);
  if (rc != IV_OK) return rc;
  if (valid.sink.abi_version >= IV_WIRE_V2 && (valid.caps & IV_CAP_SHADER)) {
    if (!ensure_timer()) return IV_NO_SPACE;
  }
  bool epoch_changed = (start != epoch);
  main_thread.store(GetCurrentThreadId(), std::memory_order_relaxed);
  sink = valid.sink;
  sink_caps = valid.caps;
  epoch = start;
  configured = 1;
  ivo_configure(valid.sink.abi_version, IV_SHADER_LANG_HLSL, valid.caps, valid.gpu3d_caps, valid.live_bytes,
                epoch_changed);
  last_frame_lost = mb_render_atlas_lost_bumps();
  last_frame_text_gen = mb_text_generation_now();
  last_frame_atlas_gen = (uint32_t)(last_frame_text_gen + last_frame_lost);
  scheduled_in_tick = scheduled_external = 0;
  ivr_shader_sync(ivo_shader_enabled() ? 1 : 0);
  ivr_mesh_sync(ivo_mesh_enabled() ? 1 : 0);
  ivr_gpu3d_sync(ivo_gpu3d_enabled() ? 1 : 0);
  ivr_import_sync(ivo_import_enabled() ? 1 : 0);
  ivo_settle_imports();
  return IV_OK;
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
    epoch = next;  // iv_host_bind has already advanced the process epoch.
    s->frames.due = 0;
  }
  epoch = next;
  ivo_restart();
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
  (void)parent;  // a logical surface, whatever the parent: no OS view is made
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
  if (first) {
    wakes_from_threads(1);
    arm_timer();
  }
  schedule(s);
  return wid;
}

extern "C" void ivr_detach(int id) {
  Surface *s = surface(id);
  if (!s) return;
  if (drawing == s) drawing = NULL;
  if (s->focused) modifiers = 0;
  ivo_surface_detached(id);
  surfaces[id] = NULL;
  iv_host_destroy(s->host);
  s->host = NULL;
  if (!any_surface_attached()) {
    scheduled_in_tick = scheduled_external = 0;
    deadline_count = 0;
    wakes_from_threads(0);
  }
  if (!busy) delete s;
  else {
    if (!doomed) doomed = new std::vector<Surface *>();
    doomed->push_back(s);
  }
}

void *iv_remote_view(int) { return NULL; }  // every surface here is logical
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
// Click-through takes the surface out of the pointer's way (its presses canceled); non-activating, out of focus.
void iv_remote_flags(int id, int bits) {
  Surface *s = surface(id);
  if (!s) return;
  Dispatch keep(s, -1, -1);  // (s outlives the app detaching it as its presses are canceled)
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
  if (s->paused) {
    s->frames.starved_since_ms = s->frames.last_starved_diag_ms = 0;
    return;
  }
  bool owed = ivo_owed(id);
  if (s->pending || s->frames.wanted || s->frames.due || owed) schedule(s);
  if (owed) ivo_resume_owed();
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

void iv_remote_ops_report(const uint8_t *bytes, size_t length) {
  if (!on_main()) return;
  if (sink.abi_version < IV_WIRE_V2) return;
  ivo_report(bytes, length);
}
uint64_t iv_remote_owed_timer_fires_for_test(void) { return ivo_owed_timer_fires(); }
uint64_t iv_remote_owed_timer_stale_fires_for_test(void) { return ivo_owed_timer_stale_fires(); }
uint32_t iv_remote_owed_timer_delay_ms_for_test(void) { return ivo_owed_timer_delay_ms(); }
uint32_t iv_remote_owed_timer_inflight_for_test(void) { return ivo_owed_timer_inflight(); }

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

// MBRAWPRE (RGBA, premultiplied) or any picture WIC reads, turned upright by its EXIF orientation: BGRA premultiplied.
static int decode(Job *j) {
  int w, h, tw, th;
  if (mb_raw_premul_is(j->data, j->n)) {
    if (!mb_raw_premul_parse(j->data, j->n, &w, &h)) return 0;  // malformed: never read as another format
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
    // Count decoded pixels waiting in the inbox too: they are freed on the main thread.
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
    if (j->out.px) decoded_bytes -= j->out.len;  // freed while decoding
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

// A sent image can occupy its ID until the next successful encode: drain the drops privately, then cancel to force
// a full replay. No intermediate frame or ticket is published to the consumer.
static iv_result drain_drops(Surface *s, uint8_t *packet) {
  iv_frame empty = frame;
  empty.instance_count = empty.damage_count = 0;
  empty.op_count = 0;
  empty.ops_first_seq = 0;
  empty.ops = NULL;
  empty.ops_bytes = 0;
  empty.ops_wire = NULL;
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

// The images the frame and its layer-render ops draw, pinned to this frame before any eviction; unbound scene images
// go into `missing` (strict), unbound op-only images go into `op_missing` (best-effort).
static void scan_instance_images(Surface *s, const float *data, int count, uint64_t seq, float max_img, int collect,
                                 int op_only, const std::set<int> *strict_missing, std::set<int> &missing) {
  for (int i = 0; i < count; i++, data += IV_INSTANCE_FLOATS) {
    float tid = data[20];
    if (!(tid > 0 && tid <= max_img && tid == truncf(tid)) || (uint32_t)tid == frame.backdrop) continue;
    int key = (int)tid;
    auto b = s->bound.find(key);
    if (b != s->bound.end()) {
      b->second = seq;
    } else if (collect) {
      if (op_only) {
        if (strict_missing && strict_missing->count(key)) continue;
        Image *im = image(key);
        if (!im || im->state != 1) continue;
      }
      missing.insert(key);
    }
  }
}

static void pin_images_with_ops(Surface *s, const float *data, int count, int collect, const iv_op *ops,
                                uint32_t op_count, std::set<int> &missing, std::set<int> &op_missing) {
  uint64_t seq = ++s->image_frame_seq;
  float max_img = (float)(ivo_shader_enabled() ? IV_LAYER_TEX_BASE : 0xffffffU);
  scan_instance_images(s, data, count, seq, max_img, collect, 0, NULL, missing);
  for (uint32_t i = 0; i < op_count; ++i) {
    if (ops[i].kind != IV_OP_LAYER_RENDER || !ops[i].u.layer_render.instance_count) continue;
    scan_instance_images(s, ops[i].u.layer_render.instances, (int)ops[i].u.layer_render.instance_count, seq, max_img,
                         collect, 1, &missing, op_missing);
  }
}

static iv_result bind_images(Surface *s, const std::set<int> &missing, const std::set<int> &op_missing,
                             uint8_t *packet) {
  for (int id : missing) {
    Image *im = image(id);
    if (!im || im->state != 1) return IV_INVALID;
  }
  // A full ID table needs one private drain for the whole batch: reclaim every slot before any upload.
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
  // Best-effort bind for op-only images: never fail the frame on IV_LIMIT or unready images.
  for (int id : op_missing) {
    if (s->bound.count(id)) continue;
    Image *im = image(id);
    if (!im || im->state != 1) continue;
    if (s->bound.size() >= most && evict_image(s) != IV_OK) break;
    if (s->image_drops + s->bound.size() + 1 > most && drain_drops(s, packet) != IV_OK) break;
    iv_update u = {(uint32_t)id, IV_BGRA8_PREMUL, {0, 0, (uint32_t)im->w, (uint32_t)im->h}, (uint32_t)im->len, im->px};
    iv_result rc = iv_host_image(s->host, &u);
    while (rc == IV_LIMIT) {
      if (!s->image_drops || s->image_drops + s->bound.size() < most) {
        if (evict_image(s) != IV_OK) break;
      }
      if (s->image_drops && s->image_drops + s->bound.size() >= most) {
        if (drain_drops(s, packet) != IV_OK) break;
      }
      rc = iv_host_image(s->host, &u);
    }
    if (rc == IV_OK) s->bound[id] = s->image_frame_seq;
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
    do next_image = (int)iv_remote_next_image_id((uint32_t)next_image);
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

// Retained group headers drawn out, as the host's renderer would, so images are pinned among what is encoded.
static iv_result expand_rows(const float **rows, int *count, float **storage) {
  if (*count < 0 || *count > IV_MAX_INSTANCES) return IV_LIMIT;
  if (*count && !*rows) return IV_INVALID;
  int groups = 0;
  // Match the host's checks before the group walker converts floats to integers.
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
  result = expand_rows(&data, &count, &storage);
  if (result != IV_OK) {
    free(storage);
    diagnose(s, IV_DIAG_ENCODE_FAILED, result, 0);
    return;
  }
  frame.instance_count = (uint32_t)count;
  int lost = mb_render_atlas_lost_bumps() != frame_lost;
  ivo_present_batch batch;
  ivo_fill(&batch);
  std::set<int> missing, op_missing;
  pin_images_with_ops(s, data, count, !lost, batch.ops, batch.op_count, missing, op_missing);
  if (lost) {
    ivo_fill_end(&batch);
    free(storage);
    result = IV_LIMIT;
    return;
  }
  result = bind_images(s, missing, op_missing, packet);
  if (result != IV_OK) {
    ivo_fill_end(&batch);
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
  if (ivo_owed(s->wid)) {
    frame.damage_count = 0;
  }
  if (sink.abi_version >= IV_WIRE_V2) {
    frame.op_count = batch.op_count;
    frame.ops_first_seq = batch.op_count ? batch.ops_first_seq : 0;
    frame.ops = batch.op_count ? batch.ops : NULL;
    frame.ops_bytes = 0;
    frame.ops_wire = NULL;
  }
  size_t floats = (size_t)count * IV_INSTANCE_FLOATS;
  // Resource admission cannot account for the instance payload yet: shrink ops or evict images until the scene fits.
  int retrying = 0;
  for (;;) {
    if (frame.origin_x != 0 || frame.origin_y != 0)
      result = iv_layout_encode(s->host, &frame, data, floats, packet, sizeof(packet), &length, &lease);
    else
      result = iv_host_encode(s->host, &frame, data, floats, packet, sizeof(packet), &length, &lease);
    // A refused upload can close the underlying frame on the first call.
    if (retrying && result == IV_STALE) {
      result = IV_LIMIT;
      if (ivo_shader_enabled()) break;
    }
    if (result != IV_LIMIT) break;
    int shrink = ivo_shrink(&batch, frame.op_count, frame.damage_count, (uint32_t)frame.instance_count);
    if (shrink == IVO_SHRINK_REPLACED) {
      retrying = 1;
      continue;
    }
    if (shrink == IVO_SHRINK_HALVE) {
      frame.op_count /= 2;
      if (!frame.op_count) {
        frame.ops_first_seq = 0;
        frame.ops = NULL;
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
  free(storage);
  if (result != IV_OK) {
    ivo_fill_end(&batch);
    diagnose(s, IV_DIAG_ENCODE_FAILED, result, 0);
    return;
  }
  s->image_drops = 0;
  drawing = NULL;
  iv_remote_slots_assign(&s->frames, &lease, frame.ticket);
  if (!sink.packet(sink.context, &lease, packet, length)) {
    ivo_fill_end(&batch);
    iv_remote_retire(&lease, IV_CANCELED);
    result = IV_NO_SPACE;
    diagnose(s, IV_DIAG_ENCODE_FAILED, result, 0);
  } else {
    s->atlas_retry = 0;
    ivo_sent(&batch, sent_ops, s->wid);
  }
}

// The atlas is process-wide: a different surface's cached images may have blocked this upload before the
// requesting surface even presented.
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
  // Allow one reset even without an eviction. A second refusal without progress means the working set itself
  // exceeds the replay budget.
  if (evicted || !s->atlas_retry) {
    s->atlas_retry = 1;
    schedule(s);
  } else diagnose(s, IV_DIAG_ENCODE_FAILED, IV_LIMIT, 0);
}

iv_result iv_remote_tick(double ms) {
  if (ticking || current) return IV_NO_SPACE;
  if (!configured || !isfinite(ms)) return IV_INVALID;
  ++busy;
  ticking = 1;  // (from here: calls posted while the inbox is taken in wait for the next tick, a nested tick refused)
  drain();
  ivo_tick();
  scheduled_in_tick = scheduled_external = 0;
  iv_result rc = IV_OK;
  for (int i = 1; i <= MaxSurfaces; i++) {
    Surface *s = surfaces[i];
    if (!s || !s->host || !s->pending || s->paused || !(s->layout_w > 0)) continue;  // (not sized yet)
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
      // (asked while the press went in: the window moves once it has, as a title bar's would)
      if (s->drag_asked && s->host && input_cb.request_drag) input_cb.request_drag(input_cb.context, id);
      s->drag_asked = 0;
      break;
    case IV_REMOTE_POINTER_MOVE: ivr_pointer(id, 1, x, y, 0); break;
    case IV_REMOTE_POINTER_UP:
      if (!(s->buttons & bit)) break;  // a press canceled (or never seen) has no up
      s->buttons &= ~bit;
      ivr_pointer(id, 2, x, y, button);
      break;
    case IV_REMOTE_POINTER_LEAVE: ivr_pointer(id, 7, -1, -1, 0); break;
    case IV_REMOTE_POINTER_CANCEL:
      if (!(s->buttons & bit)) break;
      s->buttons &= ~bit;
      ivr_pointer(id, 3, -1, -1, button);  // the host's cancel: the press ends without an up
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
    // Keys held as focus leaves are let go: the app hears them come up.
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
  if (s && !(focused && mb_embed_is_non_activating(1, s->flags))) set_focus(s, focused);  // (non-activating: never taken)
}

int iv_remote_input_key(int id, int down, int keycode, int mods, double ms) {
  Surface *s = surface(id);
  if (!s) return 0;
  Dispatch d(s, mods, ms);
  if (!keycode) {  // the modifiers alone changed
    ivr_key(id, 0, modifiers);
    return 0;
  }
  if (!down) {
    if (!s->keys.erase(keycode)) return 0;
    if (keycode == 1032) ivr_outside(18, 0, 0);
    ivr_outside(19, keycode, modifiers);
    return 1;
  }
  // A character with Control or the Windows key is a shortcut: the unhandled key handler sees it first, and one it
  // consumes never reaches the app.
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

// The tree is made for an embedder that takes it (set_ax_tree), or while actions wait.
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

// ---- Wire v2 GPU ops (backed by remote_ops.c) ----

int ivr_shader_supported(void) { return ivo_shader_enabled() ? 1 : 0; }
int ivr_layer_supported(void) { return ivo_shader_enabled() ? 1 : 0; }
int ivr_layer_render_supported(void) { return ivo_layer_render_enabled() ? 1 : 0; }
int ivr_mesh_supported(void) { return ivo_mesh_enabled() ? 1 : 0; }
int ivr_import_supported(void) { return ivo_import_enabled() ? 1 : 0; }
int ivr_gpu3d_enabled(void) { return ivo_gpu3d_enabled() ? 1 : 0; }
int ivr_gpu3d_caps(void) { return ivo_gpu3d_caps(); }

int ivr_shader_create(int wid, int id, const char *src, int src_len) {
  if (!ivo_shader_enabled() || id <= 0 || !src || src_len <= 0 || src_len > IV_MAX_SHADER_SOURCE) return 0;
  if (memchr(src, 0, (size_t)src_len) != NULL) return 0;
  if (!ivo_utf8_valid(src, (size_t)src_len)) return 0;
  return ivo_shader_create(wid, id, src, src_len);
}
void ivr_shader_destroy(int id) { ivo_shader_destroy(id); }

int ivr_shader_run(int wid, int prog_id, int layer_id, int w, int h, const double *uniforms, int n_uniforms,
                   const int *tex_ids, int n_tex, int flags) {
  return ivo_shader_run(wid, prog_id, layer_id, w, h, uniforms, n_uniforms, tex_ids, n_tex, flags);
}

int ivr_layer_render(int wid, int layer_id, int pw, int ph, double scale, const float *inst, int count) {
  if (!ivo_layer_render_begin(layer_id, pw, ph, scale, inst, count)) return 0;
  if (iv_host_atlas_refused()) return 0;
  int32_t cur_lost = mb_render_atlas_lost_bumps();
  int32_t cur_text_gen = mb_text_generation_now();
  if (drawing ? (cur_lost != frame_lost || cur_text_gen != frame_text_gen)
              : (cur_lost != last_frame_lost || cur_text_gen != last_frame_text_gen))
    return 0;
  uint32_t op_atlas_gen = drawing ? frame.atlas_generation : last_frame_atlas_gen;
  if (!ivo_layer_render_admit(layer_id, pw, ph)) return 0;
  const float *rows = inst;
  int n = count;
  float *storage = NULL;
  if (n > 0) {
    if (expand_rows(&rows, &n, &storage) != IV_OK) {
      free(storage);
      return 0;
    }
  }
  ivo_blob *inst_data = NULL;
  bool copied = ivo_layer_render_copy(rows, n, &inst_data);
  free(storage);
  if (!copied) return 0;
  return ivo_layer_render_commit(wid, layer_id, pw, ph, scale, op_atlas_gen, n, inst_data);
}

void ivr_layer_destroy(int wid, int layer_id) { ivo_layer_destroy(wid, layer_id); }

int ivr_layer_import(int wid, int frame_id, int layer_id, int w, int h, int flags) {
  return ivo_layer_import(wid, frame_id, layer_id, w, h, flags);
}

int ivr_mesh_draw_batch(int wid, int target_layer_id, int phys_w, int phys_h, int clear,
                        const float *verts, int n_verts,
                        const int32_t *indices, int n_indices,
                        const float *cmds, int n_cmds) {
  return ivo_mesh_draw_batch(wid, target_layer_id, phys_w, phys_h, clear, verts, n_verts, indices, n_indices, cmds,
                             n_cmds);
}

int ivr_gpu3d_buffer_create(int wid, int id, int usage, const uint8_t *data, int len) {
  return ivo_gpu3d_buffer_create(wid, id, usage, data, len);
}
int ivr_gpu3d_buffer_update(int wid, int id, int offset, const uint8_t *data, int len) {
  return ivo_gpu3d_buffer_update(wid, id, offset, data, len);
}
void ivr_gpu3d_buffer_destroy(int wid, int id) { ivo_gpu3d_buffer_destroy(wid, id); }

int ivr_gpu3d_sampler_create(int wid, int id, int wrap_s, int wrap_t, int mag_f, int min_f, int cmp_f) {
  return ivo_gpu3d_sampler_create(wid, id, wrap_s, wrap_t, mag_f, min_f, cmp_f);
}
void ivr_gpu3d_sampler_destroy(int wid, int id) { ivo_gpu3d_sampler_destroy(wid, id); }

int ivr_gpu3d_pipeline_create(int wid, int id, const uint8_t *desc, int desc_len) {
  return ivo_gpu3d_pipeline_create(wid, id, desc, desc_len);
}
void ivr_gpu3d_pipeline_destroy(int wid, int id) { ivo_gpu3d_pipeline_destroy(wid, id); }

int ivr_gpu3d_pass_run(int wid, int target_layer_id, int phys_w, int phys_h, int flags,
                       const uint8_t *pass_bytes, int pass_len) {
  return ivo_gpu3d_pass_run(wid, target_layer_id, phys_w, phys_h, flags, pass_bytes, pass_len);
}
void ivr_gpu3d_reset(int wid) { ivo_gpu3d_reset(wid); }

}  // extern "C"
