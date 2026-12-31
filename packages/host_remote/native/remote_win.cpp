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
int ivr_ax_now(int);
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

enum { MaxSurfaces = 32, MaxImages = 2048, MaxDeadlinesPerSurface = 256, DecodeThreads = 3 };
static const size_t MaxDecodedBytes = (size_t)32 * IV_MAX_BYTES;

struct Surface {
  int wid, clear, flags, focused, pending, full, dirty_told, force_present, need_full, has_submitted, paused,
      atlas_retry, pressing, drag_asked;
  uint64_t attach_token;
  float last_clear[4];
  uint32_t last_backdrop;
  uint32_t last_instance_count;
  uint64_t last_op_seq;
  uint64_t last_stream_gen;
  double starve_at, starve_since;
  iv_host *host;
  double layout_w, layout_h;
  iv_bounds target_bounds;
  iv_remote_slot_state frames;
  std::map<int, uint64_t> bound;  // images bound to the host: id -> the last frame that used it
  uint64_t image_frame_seq;
  uint64_t committed_scene_seq;
  unsigned present_depth;
  uint16_t extra_unbinds_since_submit;
  uint64_t head_max_clean_stream_gen;
  uint64_t head_max_clean_frame_gen;
  uint64_t head_max_clean_seq;
  uint32_t head_max_clean_deps;
  unsigned buttons;  // buttons: the pointer buttons held (bit per button)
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
static int tick_attempted, tick_progress, tick_head_unresidable;
static uint64_t tick_head_stream_gen, tick_head_seq, tick_prev_sent_op_seq;
static int tick_retry_wids[MaxSurfaces];
static int tick_retry_count;

static void add_tick_retry_wid(int wid) {
  for (int i = 0; i < tick_retry_count; ++i)
    if (tick_retry_wids[i] == wid) return;
  if (tick_retry_count < MaxSurfaces) tick_retry_wids[tick_retry_count++] = wid;
}
static double event_ms = -1;
static std::atomic<DWORD> main_thread;  // set as the host is configured or a surface attached
static iv_remote_input_v1 input_cb;
static int ax_inactive;    // iv_remote_set_ax_active(0): nothing reads the widgets out
static int ax_letting_go;  // (the app is asked as if nothing did: it lets go of what it keeps of what it told)
static iv_remote_ax_counts ax_counts;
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
  double at;
  int wid;  // 0: broadcast wake; >0: frame wake scoped to surface wid
  uint64_t token;
  int shared;  // 1: process-shared wake (falls back to broadcast if target surface detaches/reuses)
};
static std::vector<Deadline> deadlines;
static std::atomic<uint64_t> surface_attach_tokens[MaxSurfaces + 1];
static uint64_t next_attach_token;
static iv_remote_op_timers op_timers;
static PTP_TIMER timer;
static void invalidate_present_baseline(Surface *s) {
  s->has_submitted = 0;
  s->need_full = 1;
}

#ifdef IV_REMOTE_WIN_TEST_HOOKS
static int fail_timer_create_for_test;
static int fail_next_encode_for_test;
static int fail_next_image_bind_for_test;
extern "C" void iv_remote_win_fail_next_encode_for_test(void) { fail_next_encode_for_test = 1; }
extern "C" void iv_remote_win_fail_next_image_bind_for_test(void) { fail_next_image_bind_for_test = 1; }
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
  static std::atomic<LONGLONG> hz;
  LONGLONG freq = hz.load(std::memory_order_relaxed);
  if (!freq) {
    LARGE_INTEGER f;
    QueryPerformanceFrequency(&f);
    freq = f.QuadPart;
    hz.store(freq, std::memory_order_relaxed);
  }
  LARGE_INTEGER t;
  QueryPerformanceCounter(&t);
  return (double)t.QuadPart * 1000.0 / (double)freq;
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
  int has_other = 0;
  double other_at = 0.0;
  for (const Deadline &d : deadlines) {
    if (!has_other || d.at < other_at) {
      other_at = d.at;
      has_other = 1;
    }
  }
  for (int i = 1; i <= MaxSurfaces; i++) {
    Surface *s = surfaces[i];
    if (s && s->starve_at > 0.0 && (!has_other || s->starve_at < other_at)) {
      other_at = s->starve_at;
      has_other = 1;
    }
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

// Each target (surface or broadcast, private or shared) keeps up to MaxDeadlinesPerSurface earliest pending wakes
// independently so one surface or private wake flood can never starve another; the frames they bring re-arm anything
// further out. Same-target deadlines within a millisecond coalesce to the earlier instant.
static void add_deadline(double at, int wid, uint64_t token, int shared) {
  size_t wid_count = 0;
  size_t latest_idx = (size_t)-1;
  for (size_t i = 0; i < deadlines.size(); i++) {
    if (deadlines[i].wid != wid || deadlines[i].shared != shared) continue;
    if (deadlines[i].token == token && fabs(deadlines[i].at - at) < 1.0) {
      deadlines[i].at = fmin(deadlines[i].at, at);
      arm_timer();
      return;
    }
    wid_count++;
    if (latest_idx == (size_t)-1 || deadlines[i].at > deadlines[latest_idx].at) latest_idx = i;
  }
  if (wid_count < MaxDeadlinesPerSurface) {
    deadlines.push_back({at, wid, token, shared});
  } else if (latest_idx != (size_t)-1 && at < deadlines[latest_idx].at) {
    deadlines[latest_idx] = {at, wid, token, shared};
  } else {
    return;
  }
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
  std::vector<Deadline> wake_targets;
  for (size_t i = 0; i < deadlines.size();) {
    if (deadlines[i].at > now) {
      i++;
      continue;
    }
    Deadline d = deadlines[i];
    deadlines[i] = deadlines.back();
    deadlines.pop_back();
    if (!d.wid) all = 1;
    else wake_targets.push_back(d);
  }
  for (int i = 1; i <= MaxSurfaces; i++) {
    Surface *s = surfaces[i];
    if (s && s->starve_at > 0.0 && s->starve_at <= now) {
      double since = s->starve_since;
      s->starve_at = 0.0;
      if (s->host && s->pending && !s->paused && s->frames.starved_since_ms == since) available(s, now);
    }
  }
  int op_done_mask = 0;
  uint64_t op_gen = 0;
  int due_slot;
  while ((due_slot = iv_remote_op_timers_pop_due(&op_timers, now, op_done_mask, &op_gen)) != IV_REMOTE_TIMER_NONE) {
    op_done_mask |= (1 << due_slot);
    ivo_timer(slot_to_core_timer(due_slot), op_gen);
  }
  arm_timer();
  std::vector<Surface *> live_targets;
  for (const Deadline &wt : wake_targets) {
    Surface *s = surface(wt.wid);
    if (s && s->attach_token == wt.token) live_targets.push_back(s);
    else if (wt.shared) all = 1;
  }
  if (all) ivr_request_all();
  else for (Surface *s : live_targets) schedule(s);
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
  if ((events & IV_REMOTE_STARVE_BEGAN) && diagnostic_fn) {
    s->starve_at = now + 100;
    s->starve_since = now;
    arm_timer();
  }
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
struct WakeAfterArg {
  int wid;
  uint64_t token;
  double target_at;
  int shared;
};
void ivr_wake_after_for(int wid, double ms);
void ivr_wake_after_shared(int wid, double ms);
static void wake_after_on_main(void *arg) {
  WakeAfterArg *a = (WakeAfterArg *)arg;
  int wid = a->wid;
  uint64_t tok = a->token;
  double target_at = a->target_at;
  int shared = a->shared;
  free(a);
  if (wid > 0) {
    Surface *s = surface(wid);
    if (s && s->attach_token == tok) {
      add_deadline(target_at, wid, tok, shared);
    } else if (shared) {
      add_deadline(target_at, 0, 0, 1);
    }
  } else if (shared) {
    add_deadline(target_at, 0, 0, 1);
  }
}
static void wake_after_impl(int wid, double ms, int shared) {
  double delay = isfinite(ms) ? fmin(fmax(ms, 0), 86400000) : 0;
  double target_at = ivr_now() + delay;
  if (!on_main()) {
    int post_wid = 0;
    uint64_t tok = 0;
    if (wid <= 0) {
      if (!shared) {
        post(NULL, 1);
        return;
      }
    } else if (wid > MaxSurfaces) {
      if (!shared) return;
    } else {
      tok = surface_attach_tokens[wid].load(std::memory_order_acquire);
      if (tok) post_wid = wid;
      else if (!shared) return;
    }
    WakeAfterArg *a = (WakeAfterArg *)malloc(sizeof(WakeAfterArg));
    Mail *m = a ? (Mail *)calloc(1, sizeof(Mail)) : NULL;
    if (!a || !m) {
      free(a);
      free(m);
      post(NULL, 1);
      return;
    }
    a->wid = post_wid;
    a->token = tok;
    a->target_at = target_at;
    a->shared = shared;
    m->fn = wake_after_on_main;
    m->arg = a;
    post(m, 0);
    return;
  }
  if (wid > 0) {
    Surface *s = surface(wid);
    if (s) add_deadline(target_at, wid, s->attach_token, shared);
    else if (shared) add_deadline(target_at, 0, 0, 1);
  } else if (current) {
    add_deadline(target_at, current->wid, current->attach_token, shared);
  } else {
    add_deadline(target_at, 0, 0, shared);
  }
}
void ivr_wake_after_for(int wid, double ms) { wake_after_impl(wid, ms, 0); }
void ivr_wake_after_shared(int wid, double ms) { wake_after_impl(wid, ms, 1); }
void ivr_wake_after(double ms) { ivr_wake_after_for(0, ms); }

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
int ivr_platform(void) { return 3; }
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

static int host_next_surface(int after) {
  for (int i = after + 1; i <= MaxSurfaces; i++) {
    if (surfaces[i] && surfaces[i]->host) return i;
  }
  return 0;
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
    host_next_surface,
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
  deadlines.clear();
  for (int i = 1; i <= MaxSurfaces; i++) surface_attach_tokens[i].store(0, std::memory_order_release);
  if (op_timers.owed.armed) ivo_timer_cancelled(IVO_TIMER_OWED);
  memset(&op_timers, 0, sizeof(op_timers));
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
    s->has_submitted = 0;
    s->need_full = 0;
    s->extra_unbinds_since_submit = 0;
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
  uint64_t tok = ++next_attach_token;
  s->attach_token = tok;
  surface_attach_tokens[wid].store(tok, std::memory_order_release);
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
  if (id > 0 && id <= MaxSurfaces) surface_attach_tokens[id].store(0, std::memory_order_release);
  surfaces[id] = NULL;
  iv_host_destroy(s->host);
  s->host = NULL;
  for (size_t i = 0; i < deadlines.size();) {
    if (deadlines[i].wid == id) {
      if (deadlines[i].shared) {
        // Keep process-shared wakes alive as broadcast so surviving surfaces advance the shared timer.
        deadlines[i].wid = 0;
        deadlines[i].token = 0;
        i++;
      } else {
        deadlines[i] = deadlines.back();
        deadlines.pop_back();
      }
    } else {
      i++;
    }
  }
  if (!any_surface_attached()) {
    scheduled_in_tick = scheduled_external = 0;
    deadlines.clear();
    wakes_from_threads(0);
  } else {
    arm_timer();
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
  bool owed = ivo_resume_owed(id);
  if (s->pending || s->frames.wanted || s->frames.due || owed) schedule(s);
}

void iv_remote_invalidate(int id) {
  Surface *s = surface(id);
  if (!s) return;
  s->force_present = 1;
  schedule(s);
}

uint64_t iv_remote_request(int id) {
  Surface *s = surface(id);
  if (!s) return 0;
  uint64_t ticket = iv_host_request(s->host);
  iv_remote_slots_request(&s->frames, ticket);
  s->force_present = 1;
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
  if (outcome == IV_CANCELED) {
    invalidate_present_baseline(s);
  }
  if (outcome == IV_CANCELED || (s->pending && (was_full || (!scheduled_in_tick && !scheduled_external)))) schedule(s);
}
void iv_remote_abort(int id) {
  if (drawing && drawing->wid == id) {
    invalidate_present_baseline(drawing);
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

static inline uint64_t frame_idx_of(uint64_t age) { return age > 0 ? (age - 1) / 3 : 0; }

static iv_result unbind_image(Surface *s, int id) {
  iv_host_res before, after;
  iv_host_resources(s->host, &before);
  iv_update u = {};
  u.id = (uint32_t)id;
  u.format = IV_DROP;
  iv_result rc = iv_host_image(s->host, &u);
  if (rc == IV_OK) {
    s->bound.erase(id);
    iv_host_resources(s->host, &after);
    if (after.pending_drops <= before.pending_drops && s->extra_unbinds_since_submit < IV_MAX_UPDATES + 1)
      ++s->extra_unbinds_since_submit;
  }
  return rc;
}

static iv_result evict_image_parent(Surface *s, uint64_t cur_frame_idx) {
  int victim = 0;
  uint64_t oldest_idx = cur_frame_idx;
  for (auto &b : s->bound) {
    uint64_t fidx = frame_idx_of(b.second);
    if (fidx < oldest_idx) {
      oldest_idx = fidx;
      victim = b.first;
    }
  }
  return victim ? unbind_image(s, victim) : IV_LIMIT;
}

static iv_result evict_image_below(Surface *s, uint64_t limit_seq) {
  int victim = 0;
  uint64_t oldest = limit_seq;
  for (auto &b : s->bound) {
    if (b.second < oldest) {
      oldest = b.second;
      victim = b.first;
    }
  }
  return victim ? unbind_image(s, victim) : IV_LIMIT;
}

static iv_result evict_image_no_ops(Surface *s, uint64_t scene_seq) {
  int victim = 0;
  uint64_t oldest = scene_seq;
  for (auto &b : s->bound) {
    if (b.second >= scene_seq) continue;
    if (iv_host_image_needs_drop(s->host, (uint32_t)b.first)) continue;
    if (b.second < oldest) {
      oldest = b.second;
      victim = b.first;
    }
  }
  if (victim) return unbind_image(s, victim);
  return evict_image_below(s, scene_seq);
}

// A sent image can occupy its ID until the next successful encode: drain the drops privately, then cancel to force
// a full replay. No intermediate frame or ticket is published to the consumer.
static iv_result drain_drops(Surface *s, uint8_t *packet, uint64_t cur_frame_idx, int raw_mode, uint64_t raw_limit) {
  iv_frame empty = frame;
  empty.instance_count = empty.damage_count = 0;
  empty.op_count = 0;
  empty.ops_first_seq = 0;
  empty.ops = NULL;
  empty.ops_bytes = 0;
  empty.ops_wire = NULL;
  size_t length = 0;
  iv_gpu_lease lease;
  iv_result rc;
  do {
    rc = iv_host_encode(s->host, &empty, NULL, 0, packet, IV_MAX_BYTES, &length, &lease);
  } while (rc == IV_LIMIT &&
           (raw_mode ? evict_image_below(s, raw_limit) : evict_image_parent(s, cur_frame_idx)) == IV_OK);
  if (rc != IV_OK) return rc;
  iv_host_retire(s->host, &lease, IV_CANCELED);
  iv_frame next;
  rc = iv_host_begin(s->host, lease.slot, &s->target_bounds, &next);
  if (rc != IV_OK) return rc;
  s->extra_unbinds_since_submit = 0;
  frame.serial = next.serial;
  frame.ticket = next.ticket;
  return IV_OK;
}

struct IdList {
  uint32_t ids[IV_MAX_UPDATES];
  uint32_t count;
  int overflow;
};

static int id_list_has(const IdList *list, uint32_t id) {
  for (uint32_t i = 0; i < list->count; ++i)
    if (list->ids[i] == id) return 1;
  return 0;
}

static void id_list_add_sorted(IdList *list, uint32_t id) {
  uint32_t pos = 0;
  while (pos < list->count && list->ids[pos] < id) ++pos;
  if (pos < list->count && list->ids[pos] == id) return;
  if (list->count >= IV_MAX_UPDATES) {
    list->overflow = 1;
    return;
  }
  if (pos < list->count)
    memmove(&list->ids[pos + 1], &list->ids[pos], (list->count - pos) * sizeof(uint32_t));
  list->ids[pos] = id;
  ++list->count;
}

static void collect_instance_image_ids(const float *data, int count, float max_img, uint32_t backdrop, IdList *out) {
  for (int i = 0; i < count; i++, data += IV_INSTANCE_FLOATS) {
    float tid = mb_inst_tid(data);
    if (!(tid > 0 && tid <= max_img && tid == truncf(tid)) || (uint32_t)tid == backdrop) continue;
    id_list_add_sorted(out, (uint32_t)tid);
  }
}

static void collect_op_ready_images(const iv_op *op, float max_img, uint32_t backdrop, IdList *out,
                                    uint32_t *total_distinct_out, size_t *total_bytes_out) {
  out->count = 0;
  out->overflow = 0;
  if (total_distinct_out) *total_distinct_out = 0;
  if (total_bytes_out) *total_bytes_out = 0;
  if (!op || op->kind != IV_OP_LAYER_RENDER || !op->u.layer_render.instance_count) return;
  std::set<uint32_t> seen;
  const float *d = op->u.layer_render.instances;
  uint32_t n = op->u.layer_render.instance_count;
  uint32_t distinct = 0;
  size_t sum_bytes = 0;
  for (uint32_t i = 0; i < n; ++i, d += IV_INSTANCE_FLOATS) {
    float tid = mb_inst_tid(d);
    if (!(tid > 0 && tid <= max_img && tid == truncf(tid)) || (uint32_t)tid == backdrop) continue;
    uint32_t id = (uint32_t)tid;
    Image *im = image((int)id);
    if (!im || im->state != 1) continue;
    if (!seen.insert(id).second) continue;
    ++distinct;
    sum_bytes += im->len;
  }
  for (uint32_t id : seen) {
    if (out->count < IV_MAX_UPDATES) out->ids[out->count++] = id;
    else out->overflow = 1;
  }
  if (total_distinct_out) *total_distinct_out = distinct;
  if (total_bytes_out) *total_bytes_out = sum_bytes;
}

struct SimState {
  iv_host_sim host;
  uint32_t ids[IV_MAX_UPDATES];
  uint64_t ages[IV_MAX_UPDATES];
  uint32_t count;
};

static void sim_state_init(SimState *st, Surface *s) {
  iv_host_sim_init(&st->host, s->host, s->extra_unbinds_since_submit);
  st->count = 0;
  for (auto &b : s->bound) {
    if (st->count >= IV_MAX_UPDATES) break;
    st->ids[st->count] = (uint32_t)b.first;
    st->ages[st->count] = b.second;
    ++st->count;
  }
}

static int sim_find(const SimState *st, uint32_t id) {
  for (uint32_t i = 0; i < st->count; ++i)
    if (st->ids[i] == id) return (int)i;
  return -1;
}

static void sim_set_age(SimState *st, uint32_t id, uint64_t age) {
  int idx = sim_find(st, id);
  if (idx >= 0) {
    st->ages[idx] = age;
    return;
  }
  if (st->count >= IV_MAX_UPDATES) return;
  uint32_t pos = 0;
  while (pos < st->count && st->ids[pos] < id) ++pos;
  if (pos < st->count) {
    memmove(&st->ids[pos + 1], &st->ids[pos], (st->count - pos) * sizeof(uint32_t));
    memmove(&st->ages[pos + 1], &st->ages[pos], (st->count - pos) * sizeof(uint64_t));
  }
  st->ids[pos] = id;
  st->ages[pos] = age;
  ++st->count;
}

static iv_result sim_unbind_at(SimState *st, uint32_t idx) {
  uint32_t id = st->ids[idx];
  iv_result rc = iv_host_sim_drop(&st->host, id);
  if (rc == IV_OK) {
    if (idx + 1U < st->count) {
      memmove(&st->ids[idx], &st->ids[idx + 1U], (st->count - idx - 1U) * sizeof(uint32_t));
      memmove(&st->ages[idx], &st->ages[idx + 1U], (st->count - idx - 1U) * sizeof(uint64_t));
    }
    --st->count;
  }
  return rc;
}

static iv_result sim_evict_parent(SimState *st, uint64_t cur_frame_idx) {
  int victim = -1;
  uint64_t oldest_idx = cur_frame_idx;
  for (uint32_t i = 0; i < st->count; ++i) {
    uint64_t fidx = frame_idx_of(st->ages[i]);
    if (fidx < oldest_idx) {
      oldest_idx = fidx;
      victim = (int)i;
    }
  }
  return victim >= 0 ? sim_unbind_at(st, (uint32_t)victim) : IV_LIMIT;
}

static iv_result sim_evict_below(SimState *st, uint64_t limit_seq) {
  int victim = -1;
  uint64_t oldest = limit_seq;
  for (uint32_t i = 0; i < st->count; ++i) {
    if (st->ages[i] < oldest) {
      oldest = st->ages[i];
      victim = (int)i;
    }
  }
  return victim >= 0 ? sim_unbind_at(st, (uint32_t)victim) : IV_LIMIT;
}

static void sim_drain_drops(SimState *st) { iv_host_sim_drain_drops(&st->host); }

static uint32_t sim_count_new_phys(const iv_host_sim *h, const uint32_t *ids, uint32_t count) {
  uint32_t n = 0;
  for (uint32_t i = 0; i < count; ++i)
    if (!iv_host_sim_has_tombstone(h, ids[i])) ++n;
  return n;
}

static uint32_t host_count_new_phys(const iv_host *h, const uint32_t *ids, uint32_t count) {
  uint32_t n = 0;
  for (uint32_t i = 0; i < count; ++i)
    if (!iv_host_image_has_tombstone(h, ids[i])) ++n;
  return n;
}

static iv_result host_bind_single_with_rule(Surface *s, uint32_t id, uint64_t stamp_seq, uint64_t cur_frame_idx,
                                            int raw_mode, uint64_t raw_limit, uint8_t *packet, int stop_on_limit) {
  Image *im = image((int)id);
  if (!im || im->state != 1) return IV_INVALID;
  iv_update u = {id, IV_BGRA8_PREMUL, {0, 0, (uint32_t)im->w, (uint32_t)im->h}, (uint32_t)im->len, im->px};
#ifdef IV_REMOTE_WIN_TEST_HOOKS
  iv_result rc;
  if (fail_next_image_bind_for_test) {
    fail_next_image_bind_for_test = 0;
    rc = IV_NO_SPACE;
  } else {
    rc = iv_host_image(s->host, &u);
  }
#else
  iv_result rc = iv_host_image(s->host, &u);
#endif
  while (rc == IV_LIMIT) {
    iv_host_res rs;
    iv_host_resources(s->host, &rs);
    unsigned need_phys = iv_host_image_has_tombstone(s->host, id) ? 0U : 1U;
    if (rs.live_images + rs.tombstones + need_phys > IV_MAX_UPDATES && rs.tombstones > 0) {
      rc = drain_drops(s, packet, cur_frame_idx, raw_mode, raw_limit);
      if (rc != IV_OK) return rc;
    } else {
      rc = raw_mode ? evict_image_below(s, raw_limit) : evict_image_parent(s, cur_frame_idx);
      if (rc != IV_OK) return stop_on_limit ? IV_LIMIT : rc;
      iv_host_resources(s->host, &rs);
      need_phys = iv_host_image_has_tombstone(s->host, id) ? 0U : 1U;
      if (rs.live_images + rs.tombstones + need_phys > IV_MAX_UPDATES && rs.tombstones > 0) {
        rc = drain_drops(s, packet, cur_frame_idx, raw_mode, raw_limit);
        if (rc != IV_OK) return rc;
      }
    }
    rc = iv_host_image(s->host, &u);
  }
  if (rc == IV_OK) s->bound[(int)id] = stamp_seq;
  return rc;
}

static int sim_ops_prefix_lossless(const iv_host_sim *h, const iv_op *ops, uint32_t k, float max_img,
                                   uint32_t backdrop) {
  for (uint32_t i = 0; i < k; ++i) {
    if (ops[i].kind != IV_OP_LAYER_RENDER || !ops[i].u.layer_render.instance_count) continue;
    const float *d = ops[i].u.layer_render.instances;
    uint32_t n = ops[i].u.layer_render.instance_count;
    for (uint32_t j = 0; j < n; ++j, d += IV_INSTANCE_FLOATS) {
      float tid = mb_inst_tid(d);
      if (!(tid > 0 && tid <= max_img && tid == truncf(tid)) || (uint32_t)tid == backdrop) continue;
      uint32_t id = (uint32_t)tid;
      Image *im = image((int)id);
      if (!im || im->state != 1) continue;
      if (!iv_host_sim_has_pixels(h, id)) return 0;
    }
  }
  return 1;
}

enum PathPOutcome {
  PATH_P_OK = 0,
  PATH_P_REPLACED = 1,
  PATH_P_FAILED = 2,
};

static PathPOutcome sim_run_path_p(SimState *st, const IdList *scene_ids, const iv_op *ops, uint32_t op_count,
                                   const size_t *op_prefix_bytes, uint32_t eff_dmg, uint32_t inst_count,
                                   uint64_t scene_seq, uint64_t op_seq, uint64_t cur_frame_idx, float max_img,
                                   uint32_t backdrop, uint32_t *k_out, int *parent_drain_reachable_out) {
  *k_out = 0;
  if (parent_drain_reachable_out) *parent_drain_reachable_out = 0;

  IdList scene_missing = {};
  for (uint32_t i = 0; i < scene_ids->count; ++i) {
    uint32_t id = scene_ids->ids[i];
    if (sim_find(st, id) >= 0) {
      sim_set_age(st, id, scene_seq);
    } else {
      Image *im = image((int)id);
      if (!im || im->state != 1) return PATH_P_FAILED;
      id_list_add_sorted(&scene_missing, id);
    }
  }
  if (scene_ids->overflow) return PATH_P_FAILED;

  std::set<uint32_t> op_missing;
  for (uint32_t i = 0; i < op_count; ++i) {
    if (ops[i].kind != IV_OP_LAYER_RENDER || !ops[i].u.layer_render.instance_count) continue;
    const float *d = ops[i].u.layer_render.instances;
    uint32_t n = ops[i].u.layer_render.instance_count;
    for (uint32_t j = 0; j < n; ++j, d += IV_INSTANCE_FLOATS) {
      float tid = mb_inst_tid(d);
      if (!(tid > 0 && tid <= max_img && tid == truncf(tid)) || (uint32_t)tid == backdrop) continue;
      uint32_t id = (uint32_t)tid;
      if (sim_find(st, id) >= 0) {
        if (!id_list_has(scene_ids, id)) sim_set_age(st, id, op_seq);
      } else if (!id_list_has(&scene_missing, id)) {
        Image *im = image((int)id);
        if (!im || im->state != 1) continue;
        op_missing.insert(id);
      }
    }
  }

  if (scene_missing.count > 0) {
    iv_host_res rs;
    iv_host_sim_resources(&st->host, &rs);
    while (rs.live_images + scene_missing.count > IV_MAX_UPDATES) {
      if (sim_evict_parent(st, cur_frame_idx) != IV_OK) return PATH_P_FAILED;
      iv_host_sim_resources(&st->host, &rs);
    }
    if (parent_drain_reachable_out && !st->host.replay) {
      unsigned parent_drops = rs.pending_drops + st->host.extra_unbinds;
      if (parent_drops > 0 && rs.live_images + parent_drops + scene_missing.count > IV_MAX_UPDATES)
        *parent_drain_reachable_out = 1;
    }
    uint32_t new_phys = sim_count_new_phys(&st->host, scene_missing.ids, scene_missing.count);
    if (rs.live_images + rs.tombstones + new_phys > IV_MAX_UPDATES && rs.tombstones > 0) sim_drain_drops(st);
    for (uint32_t i = 0; i < scene_missing.count; ++i) {
      uint32_t id = scene_missing.ids[i];
      Image *im = image((int)id);
      iv_result rc = iv_host_sim_bind(&st->host, id, (uint32_t)im->len);
      while (rc == IV_LIMIT) {
        iv_host_sim_resources(&st->host, &rs);
        if (parent_drain_reachable_out && !st->host.replay) {
          unsigned parent_drops = rs.pending_drops + st->host.extra_unbinds;
          if (parent_drops > 0 && rs.live_images + parent_drops >= IV_MAX_UPDATES) *parent_drain_reachable_out = 1;
        }
        unsigned need_phys = iv_host_sim_has_tombstone(&st->host, id) ? 0U : 1U;
        if (rs.live_images + rs.tombstones + need_phys > IV_MAX_UPDATES && rs.tombstones > 0) {
          sim_drain_drops(st);
        } else {
          if (sim_evict_parent(st, cur_frame_idx) != IV_OK) return PATH_P_FAILED;
          iv_host_sim_resources(&st->host, &rs);
          if (parent_drain_reachable_out && !st->host.replay) {
            unsigned parent_drops = rs.pending_drops + st->host.extra_unbinds;
            if (parent_drops > 0 && rs.live_images + parent_drops >= IV_MAX_UPDATES) *parent_drain_reachable_out = 1;
          }
          need_phys = iv_host_sim_has_tombstone(&st->host, id) ? 0U : 1U;
          if (rs.live_images + rs.tombstones + need_phys > IV_MAX_UPDATES && rs.tombstones > 0) sim_drain_drops(st);
        }
        rc = iv_host_sim_bind(&st->host, id, (uint32_t)im->len);
      }
      if (rc != IV_OK) return PATH_P_FAILED;
      sim_set_age(st, id, scene_seq);
    }
  }

  for (uint32_t id : op_missing) {
    if (sim_find(st, id) >= 0) continue;
    Image *im = image((int)id);
    if (!im || im->state != 1) continue;
    iv_host_res rs;
    iv_host_sim_resources(&st->host, &rs);
    if (rs.live_images >= IV_MAX_UPDATES) {
      if (sim_evict_parent(st, cur_frame_idx) != IV_OK) break;
      iv_host_sim_resources(&st->host, &rs);
    }
    if (parent_drain_reachable_out && !st->host.replay) {
      unsigned parent_drops = rs.pending_drops + st->host.extra_unbinds;
      if (parent_drops > 0 && rs.live_images + parent_drops + 1U > IV_MAX_UPDATES) *parent_drain_reachable_out = 1;
    }
    unsigned need_phys = iv_host_sim_has_tombstone(&st->host, id) ? 0U : 1U;
    if (rs.live_images + rs.tombstones + need_phys > IV_MAX_UPDATES && rs.tombstones > 0) sim_drain_drops(st);
    iv_result rc = iv_host_sim_bind(&st->host, id, (uint32_t)im->len);
    while (rc == IV_LIMIT) {
      iv_host_sim_resources(&st->host, &rs);
      if (parent_drain_reachable_out && !st->host.replay) {
        unsigned parent_drops = rs.pending_drops + st->host.extra_unbinds;
        if (parent_drops > 0 && rs.live_images + parent_drops >= IV_MAX_UPDATES) *parent_drain_reachable_out = 1;
      }
      need_phys = iv_host_sim_has_tombstone(&st->host, id) ? 0U : 1U;
      if (rs.live_images + rs.tombstones + need_phys > IV_MAX_UPDATES && rs.tombstones > 0) {
        sim_drain_drops(st);
      } else {
        if (sim_evict_parent(st, cur_frame_idx) != IV_OK) break;
        iv_host_sim_resources(&st->host, &rs);
        if (parent_drain_reachable_out && !st->host.replay) {
          unsigned parent_drops = rs.pending_drops + st->host.extra_unbinds;
          if (parent_drops > 0 && rs.live_images + parent_drops >= IV_MAX_UPDATES) *parent_drain_reachable_out = 1;
        }
        need_phys = iv_host_sim_has_tombstone(&st->host, id) ? 0U : 1U;
        if (rs.live_images + rs.tombstones + need_phys > IV_MAX_UPDATES && rs.tombstones > 0) sim_drain_drops(st);
      }
      rc = iv_host_sim_bind(&st->host, id, (uint32_t)im->len);
    }
    if (rc == IV_OK) sim_set_age(st, id, op_seq);
  }

  uint32_t op_n = op_count;
  for (;;) {
    iv_result rc = iv_host_sim_encode(&st->host, eff_dmg, inst_count, op_prefix_bytes[op_n]);
    if (rc == IV_OK) {
      *k_out = op_n;
      return PATH_P_OK;
    }
    if (op_n == 1U && ivo_can_replace_head(eff_dmg, inst_count)) return PATH_P_REPLACED;
    if (op_n > 0U) {
      op_n /= 2U;
      continue;
    }
    while (sim_evict_parent(st, cur_frame_idx) == IV_OK) {
      if (iv_host_sim_encode(&st->host, eff_dmg, inst_count, 0U) == IV_OK) {
        *k_out = 0;
        return PATH_P_OK;
      }
    }
    return PATH_P_FAILED;
  }
}

static int sim_l3_try_bind_set(const SimState *base, const uint32_t *need_ids, uint32_t need_count,
                               const uint32_t *victims, uint32_t victim_count, uint64_t op_seq,
                               SimState *out_state, uint32_t *out_evict_count, int *out_drained) {
  SimState t = *base;
  uint32_t evicted = 0;
  int drained = 0;
  if (need_count > 0) {
    iv_host_res rs;
    iv_host_sim_resources(&t.host, &rs);
    while (rs.live_images + need_count > IV_MAX_UPDATES) {
      if (evicted >= victim_count) return 0;
      int idx = sim_find(&t, victims[evicted++]);
      if (idx < 0 || sim_unbind_at(&t, (uint32_t)idx) != IV_OK) return 0;
      iv_host_sim_resources(&t.host, &rs);
    }
    uint32_t new_phys = sim_count_new_phys(&t.host, need_ids, need_count);
    if (rs.live_images + rs.tombstones + new_phys > IV_MAX_UPDATES && rs.tombstones > 0) {
      sim_drain_drops(&t);
      drained = 1;
    }
    for (uint32_t i = 0; i < need_count; ++i) {
      uint32_t id = need_ids[i];
      Image *im = image((int)id);
      if (!im || im->state != 1) return 0;
      iv_result rc = iv_host_sim_bind(&t.host, id, (uint32_t)im->len);
      while (rc == IV_LIMIT) {
        iv_host_sim_resources(&t.host, &rs);
        unsigned need_phys = iv_host_sim_has_tombstone(&t.host, id) ? 0U : 1U;
        if (rs.live_images + rs.tombstones + need_phys > IV_MAX_UPDATES && rs.tombstones > 0) {
          sim_drain_drops(&t);
          drained = 1;
        } else {
          if (evicted >= victim_count) return 0;
          int idx = sim_find(&t, victims[evicted++]);
          if (idx < 0 || sim_unbind_at(&t, (uint32_t)idx) != IV_OK) return 0;
          iv_host_sim_resources(&t.host, &rs);
          need_phys = iv_host_sim_has_tombstone(&t.host, id) ? 0U : 1U;
          if (rs.live_images + rs.tombstones + need_phys > IV_MAX_UPDATES && rs.tombstones > 0) {
            sim_drain_drops(&t);
            drained = 1;
          }
        }
        rc = iv_host_sim_bind(&t.host, id, (uint32_t)im->len);
      }
      if (rc != IV_OK) return 0;
      sim_set_age(&t, id, op_seq);
    }
  }
  if (out_state) *out_state = t;
  if (out_evict_count) *out_evict_count = evicted;
  if (out_drained) *out_drained = drained;
  return 1;
}

static uint32_t sim_build_ordered_victims(const SimState *st, uint64_t op_seq, const IdList *exclude,
                                          uint32_t *out_victims) {
  uint32_t idxs[IV_MAX_UPDATES];
  uint32_t n = 0;
  for (uint32_t i = 0; i < st->count; ++i) {
    if (st->ages[i] >= op_seq) continue;
    if (exclude && id_list_has(exclude, st->ids[i])) continue;
    idxs[n++] = i;
  }
  for (uint32_t i = 1; i < n; ++i) {
    uint32_t cur = idxs[i];
    uint64_t age = st->ages[cur];
    uint32_t j = i;
    while (j > 0 && st->ages[idxs[j - 1]] > age) {
      idxs[j] = idxs[j - 1];
      --j;
    }
    idxs[j] = cur;
  }
  for (uint32_t i = 0; i < n; ++i) out_victims[i] = st->ids[idxs[i]];
  return n;
}

static void sort_ids_desc_bytes_asc_id(uint32_t *ids, uint32_t count) {
  for (uint32_t i = 1; i < count; ++i) {
    uint32_t cur = ids[i];
    size_t cb = image((int)cur)->len;
    uint32_t j = i;
    while (j > 0) {
      uint32_t prev = ids[j - 1];
      size_t pb = image((int)prev)->len;
      if (pb > cb || (pb == cb && prev < cur)) break;
      ids[j] = prev;
      --j;
    }
    ids[j] = cur;
  }
}

struct PathFResult {
  int ok;
  uint32_t k_f;
  int head_preuploaded;
  int did_prep_evict;
};

static PathFResult sim_run_path_f(SimState *st, const IdList *scene_ids, const iv_op *ops, uint32_t op_count,
                                  const size_t *op_prefix_bytes, uint32_t eff_dmg, uint32_t inst_count,
                                  uint64_t scene_seq, uint64_t op_seq, uint64_t dropped_op_seq, float max_img,
                                  uint32_t backdrop) {
  PathFResult res = {0, 0, 0, 0};
  if (scene_ids->overflow) return res;

  IdList scene_missing = {};
  for (uint32_t i = 0; i < scene_ids->count; ++i) {
    uint32_t id = scene_ids->ids[i];
    if (sim_find(st, id) >= 0) {
      sim_set_age(st, id, scene_seq);
    } else {
      Image *im = image((int)id);
      if (!im || im->state != 1) return res;
      id_list_add_sorted(&scene_missing, id);
    }
  }
  for (uint32_t i = 0; i < op_count; ++i) {
    if (ops[i].kind != IV_OP_LAYER_RENDER || !ops[i].u.layer_render.instance_count) continue;
    uint64_t stamp = (i == 0) ? op_seq : dropped_op_seq;
    const float *d = ops[i].u.layer_render.instances;
    uint32_t n = ops[i].u.layer_render.instance_count;
    for (uint32_t j = 0; j < n; ++j, d += IV_INSTANCE_FLOATS) {
      float tid = mb_inst_tid(d);
      if (!(tid > 0 && tid <= max_img && tid == truncf(tid)) || (uint32_t)tid == backdrop) continue;
      uint32_t id = (uint32_t)tid;
      int idx = sim_find(st, id);
      if (idx >= 0 && st->ages[idx] < stamp) st->ages[idx] = stamp;
    }
  }

  if (scene_missing.count > 0) {
    iv_host_res rs;
    iv_host_sim_resources(&st->host, &rs);
    while (rs.live_images + scene_missing.count > IV_MAX_UPDATES) {
      if (sim_evict_below(st, scene_seq) != IV_OK) return res;
      iv_host_sim_resources(&st->host, &rs);
    }
    uint32_t new_phys = sim_count_new_phys(&st->host, scene_missing.ids, scene_missing.count);
    if (rs.live_images + rs.tombstones + new_phys > IV_MAX_UPDATES && rs.tombstones > 0) sim_drain_drops(st);
    for (uint32_t i = 0; i < scene_missing.count; ++i) {
      uint32_t id = scene_missing.ids[i];
      Image *im = image((int)id);
      iv_result rc = iv_host_sim_bind(&st->host, id, (uint32_t)im->len);
      while (rc == IV_LIMIT) {
        iv_host_sim_resources(&st->host, &rs);
        unsigned need_phys = iv_host_sim_has_tombstone(&st->host, id) ? 0U : 1U;
        if (rs.live_images + rs.tombstones + need_phys > IV_MAX_UPDATES && rs.tombstones > 0) {
          sim_drain_drops(st);
        } else {
          if (sim_evict_below(st, scene_seq) != IV_OK) return res;
          iv_host_sim_resources(&st->host, &rs);
          need_phys = iv_host_sim_has_tombstone(&st->host, id) ? 0U : 1U;
          if (rs.live_images + rs.tombstones + need_phys > IV_MAX_UPDATES && rs.tombstones > 0) sim_drain_drops(st);
        }
        rc = iv_host_sim_bind(&st->host, id, (uint32_t)im->len);
      }
      if (rc != IV_OK) return res;
      sim_set_age(st, id, scene_seq);
    }
  }

  uint32_t bound_prefix = 0;
  for (uint32_t i = 0; i < op_count; ++i) {
    IdList all_ready = {};
    collect_op_ready_images(&ops[i], max_img, backdrop, &all_ready, NULL, NULL);
    if (all_ready.overflow) break;
    IdList re_pin = {};
    IdList need = {};
    for (uint32_t k = 0; k < all_ready.count; ++k) {
      uint32_t id = all_ready.ids[k];
      int idx = sim_find(st, id);
      if (idx >= 0) {
        if (st->ages[idx] < op_seq) id_list_add_sorted(&re_pin, id);
      } else {
        id_list_add_sorted(&need, id);
      }
    }
    uint32_t victims[IV_MAX_UPDATES];
    uint32_t vcount = sim_build_ordered_victims(st, op_seq, &re_pin, victims);
    SimState trial;
    uint32_t v_joint = 0;
    int drained = 0;
    int fits_ok = sim_l3_try_bind_set(st, need.ids, need.count, victims, vcount, op_seq, &trial, &v_joint, &drained);
    size_t probe_bytes = (i == 0) ? 0U : op_prefix_bytes[i + 1];
    if (fits_ok && iv_host_sim_encode(&trial.host, eff_dmg, inst_count, probe_bytes) == IV_OK) {
      *st = trial;
      for (uint32_t k = 0; k < re_pin.count; ++k) sim_set_age(st, re_pin.ids[k], op_seq);
      bound_prefix = i + 1;
      continue;
    }
    if (i == 0 && fits_ok) {
      uint32_t sorted_need[IV_MAX_UPDATES];
      memcpy(sorted_need, need.ids, need.count * sizeof(uint32_t));
      sort_ids_desc_bytes_asc_id(sorted_need, need.count);
      uint32_t accepted[IV_MAX_UPDATES];
      uint32_t acc_count = 0;
      SimState best_trial = *st;
      for (uint32_t k = 0; k < need.count; ++k) {
        accepted[acc_count] = sorted_need[k];
        SimState cand;
        uint32_t ce = 0;
        int cd = 0;
        if (sim_l3_try_bind_set(st, accepted, acc_count + 1U, victims, vcount, op_seq, &cand, &ce, &cd) &&
            iv_host_sim_encode(&cand.host, eff_dmg, inst_count, 0U) == IV_OK) {
          best_trial = cand;
          ++acc_count;
        }
      }
      if (acc_count > 0) {
        *st = best_trial;
        for (uint32_t k = 0; k < re_pin.count; ++k) sim_set_age(st, re_pin.ids[k], op_seq);
        res.head_preuploaded = 1;
        break;
      }
      if (v_joint > 0) {
        SimState prep = *st;
        SimState best_prep = *st;
        uint32_t best_m = 0;
        for (uint32_t m = 1; m <= v_joint; ++m) {
          int idx = sim_find(&prep, victims[m - 1]);
          if (idx < 0 || sim_unbind_at(&prep, (uint32_t)idx) != IV_OK) break;
          if (iv_host_sim_encode_delta(&prep.host, eff_dmg, inst_count, 0U) == IV_OK) {
            best_m = m;
            best_prep = prep;
          }
        }
        if (best_m > 0) {
          *st = best_prep;
          for (uint32_t k = 0; k < re_pin.count; ++k) sim_set_age(st, re_pin.ids[k], op_seq);
          res.head_preuploaded = 1;
          res.did_prep_evict = 1;
          break;
        }
      }
    }
    break;
  }

  if (bound_prefix == 0 && !res.head_preuploaded) {
    for (uint32_t i = 0; i < st->count; ++i)
      if (st->ages[i] == op_seq) st->ages[i] = dropped_op_seq;
  }

  uint32_t op_n = bound_prefix;
  for (;;) {
    if (iv_host_sim_encode(&st->host, eff_dmg, inst_count, op_prefix_bytes[op_n]) == IV_OK) {
      res.ok = 1;
      res.k_f = op_n;
      return res;
    }
    if (op_n > 1U) {
      op_n /= 2U;
      continue;
    }
    if (op_n == 1U) {
      if (ivo_can_replace_head(eff_dmg, inst_count)) {
        res.ok = 1;
        res.k_f = 1U;
        return res;
      }
      SimState try1 = *st;
      int fit1 = 0;
      while (sim_evict_below(&try1, op_seq) == IV_OK) {
        if (iv_host_sim_encode(&try1.host, eff_dmg, inst_count, op_prefix_bytes[1]) == IV_OK) {
          *st = try1;
          fit1 = 1;
          break;
        }
      }
      if (fit1) {
        res.ok = 1;
        res.k_f = 1U;
        return res;
      }
      op_n = 0;
      for (uint32_t i = 0; i < st->count; ++i)
        if (st->ages[i] == op_seq) st->ages[i] = dropped_op_seq;
      continue;
    }
    int victim = -1;
    uint64_t oldest = scene_seq;
    for (uint32_t i = 0; i < st->count; ++i) {
      if (st->ages[i] >= scene_seq || iv_host_sim_needs_drop(&st->host, st->ids[i])) continue;
      if (st->ages[i] < oldest) {
        oldest = st->ages[i];
        victim = (int)i;
      }
    }
    if (victim >= 0) {
      if (sim_unbind_at(st, (uint32_t)victim) != IV_OK) return res;
      continue;
    }
    if (sim_evict_below(st, scene_seq) != IV_OK) return res;
  }
}

static void demote_op_seq_unreferenced(Surface *s, const iv_op *ops, uint32_t op_count, float max_img,
                                       uint32_t backdrop, uint64_t op_seq, uint64_t dropped_op_seq) {
  IdList keep = {};
  for (uint32_t i = 0; i < op_count; ++i) {
    if (ops[i].kind != IV_OP_LAYER_RENDER || !ops[i].u.layer_render.instance_count) continue;
    collect_instance_image_ids(ops[i].u.layer_render.instances, (int)ops[i].u.layer_render.instance_count, max_img,
                               backdrop, &keep);
  }
  for (auto &b : s->bound) {
    if (b.second == op_seq && !id_list_has(&keep, (uint32_t)b.first)) b.second = dropped_op_seq;
  }
}

static iv_result host_bind_scene_l2(Surface *s, const IdList *scene_ids, uint64_t scene_seq, uint64_t cur_frame_idx,
                                    uint8_t *packet) {
  if (scene_ids->overflow) return IV_LIMIT;
  IdList scene_missing = {};
  for (uint32_t i = 0; i < scene_ids->count; ++i) {
    uint32_t id = scene_ids->ids[i];
    if (s->bound.count((int)id)) {
      s->bound[(int)id] = scene_seq;
    } else {
      Image *im = image((int)id);
      if (!im || im->state != 1) return IV_INVALID;
      id_list_add_sorted(&scene_missing, id);
    }
  }
  if (scene_missing.count > 0) {
    iv_host_res rs;
    iv_host_resources(s->host, &rs);
    while (rs.live_images + scene_missing.count > IV_MAX_UPDATES) {
      iv_result rc = evict_image_below(s, scene_seq);
      if (rc != IV_OK) return rc;
      iv_host_resources(s->host, &rs);
    }
    uint32_t new_phys = host_count_new_phys(s->host, scene_missing.ids, scene_missing.count);
    if (rs.live_images + rs.tombstones + new_phys > IV_MAX_UPDATES && rs.tombstones > 0) {
      iv_result rc = drain_drops(s, packet, cur_frame_idx, 1, scene_seq);
      if (rc != IV_OK) return rc;
    }
    for (uint32_t i = 0; i < scene_missing.count; ++i) {
      iv_result rc = host_bind_single_with_rule(s, scene_missing.ids[i], scene_seq, cur_frame_idx, 1, scene_seq,
                                                packet, 0);
      if (rc != IV_OK) return rc;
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
  if (drawing) {
    drawing->dirty_told = 1;
    iv_remote_dirty_rect(&frame, &drawing->full, x, y, w, h);
  }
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

static int host_has_pending_updates(const iv_host *h, uint16_t extra_unbinds) {
  iv_host_sim sim;
  iv_host_sim_init(&sim, h, extra_unbinds);
  if (sim.replay || sim.begun_full || sim.dirty_tile_count > 0) return 1;
  for (unsigned i = 0; i < IV_MAX_UPDATES; ++i) {
    if (!sim.images[i].id) continue;
    if (sim.images[i].drop || sim.images[i].dirty) return 1;
  }
  return 0;
}

static void rollback_nested_images(Surface *s, const IdList *entry_live,
                                   const std::vector<std::pair<int, uint64_t>> &entry_ages) {
  std::vector<int> newly;
  for (auto &b : s->bound)
    if (!id_list_has(entry_live, (uint32_t)b.first)) newly.push_back(b.first);
  for (int id : newly) unbind_image(s, id);
  for (auto &p : entry_ages)
    if (s->bound.count(p.first)) s->bound[p.first] = p.second;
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
    if (s->present_depth == 0) invalidate_present_baseline(s);
    free(storage);
    diagnose(s, IV_DIAG_ENCODE_FAILED, result, 0);
    return;
  }

  int nested = (s->present_depth > 0);
  ++s->present_depth;

  uint32_t saved_inst_count = frame.instance_count;
  float saved_clear[4];
  memcpy(saved_clear, frame.clear, sizeof(saved_clear));
  uint32_t saved_damage_count = frame.damage_count;

  std::vector<std::pair<int, uint64_t>> entry_ages;
  entry_ages.reserve(s->bound.size());
  IdList entry_live_ids = {};
  for (auto &b : s->bound) {
    entry_ages.push_back(b);
    if (iv_host_image_has_pixels(s->host, (uint32_t)b.first)) id_list_add_sorted(&entry_live_ids, (uint32_t)b.first);
  }
  iv_host_res entry_res;
  iv_host_resources(s->host, &entry_res);
  uint32_t entry_live_count = entry_res.live_images;

  float max_img = (float)(ivo_shader_enabled() ? IV_LAYER_TEX_BASE : 0xffffffU);
  uint64_t entry_stream_gen = ivo_g.stream_gen;
  uint64_t entry_prev_sent = ivo_g.sent_op_seq;
  uint64_t entry_frame_gen = frame.generation;
  uint64_t entry_head_seq = 0;
  IdList entry_head_ready_ids = {};
  uint32_t entry_head_ready_distinct = 0;
  size_t entry_head_ready_bytes = 0;
  int track_l0 = (!nested && ticking && ivo_shader_enabled() && ivo_g.unacked_ops.count > 0);
  if (track_l0) {
    const ivo_queued_op *head = &ivo_g.unacked_ops.items[0];
    entry_head_seq = head->seq;
    if (!tick_attempted || tick_head_seq == 0 || tick_head_stream_gen != entry_stream_gen ||
        tick_head_seq != entry_head_seq) {
      tick_head_stream_gen = entry_stream_gen;
      tick_head_seq = entry_head_seq;
      tick_prev_sent_op_seq = entry_prev_sent;
      tick_progress = 0;
      tick_head_unresidable = 0;
      tick_retry_count = 0;
    }
    collect_op_ready_images(&head->op, max_img, frame.backdrop, &entry_head_ready_ids, &entry_head_ready_distinct,
                            &entry_head_ready_bytes);
    if (entry_head_seq > entry_prev_sent && ivo_is_layer_write_op(&head->op, NULL)) {
      if (entry_head_ready_ids.overflow || entry_head_ready_distinct > IV_MAX_UPDATES ||
          168U + (size_t)entry_head_ready_distinct * 32U + entry_head_ready_bytes > (size_t)IV_MAX_BYTES) {
        tick_head_unresidable = 1;
      }
    }
    tick_attempted = 1;
  }

  int lost = mb_render_atlas_lost_bumps() != frame_lost;
  ivo_present_batch batch;
  ivo_fill(&batch);

  IdList scene_ids = {};
  collect_instance_image_ids(data, count, max_img, frame.backdrop, &scene_ids);

  {
    float cur_clear[4];
    if (!s->clear) {
      cur_clear[0] = (float)r;
      cur_clear[1] = (float)g;
      cur_clear[2] = (float)b;
      cur_clear[3] = 1.0f;
    } else {
      memcpy(cur_clear, frame.clear, sizeof(cur_clear));
    }
    int clear_same = cur_clear[0] == s->last_clear[0] && cur_clear[1] == s->last_clear[1] &&
                     cur_clear[2] == s->last_clear[2] && cur_clear[3] == s->last_clear[3];
    int ops_active = ivo_owed(s->wid) || batch.op_count > 0 || ivo_g.unacked_ops.count > 0 ||
                     ivo_g.g3d_late.count > 0 || ivo_g.imports_pending.count > 0 ||
                     ivo_g.imports_settling.count > 0 || ivo_g.reset_pending_tail ||
                     ivo_g.next_op_seq != s->last_op_seq || ivo_g.stream_gen != s->last_stream_gen;
    int atlas_refused = iv_host_atlas_refused() ? 1 : 0;
    int text_gen_changed = mb_text_generation_now() != frame_text_gen;
    iv_remote_skip_check skip = {};
    skip.nested = nested;
    skip.has_submitted = s->has_submitted;
    skip.dirty_told = s->dirty_told;
    skip.full = (s->full || s->need_full) ? 1 : 0;
    skip.damage_count = frame.damage_count;
    skip.frame_flags = frame.flags;
    skip.force_present = s->force_present;
    skip.wanted_ticket = s->frames.wanted;
    skip.frame_ticket = frame.ticket;
    skip.atlas_retry = s->atlas_retry;
    skip.atlas_lost = lost;
    skip.atlas_refused = atlas_refused;
    skip.text_gen_changed = text_gen_changed;
    skip.extra_unbinds = s->extra_unbinds_since_submit;
    skip.ops_active = ops_active;
    skip.clear_same = clear_same;
    skip.backdrop_same = frame.backdrop == s->last_backdrop;
    skip.instance_count_same = (uint32_t)count == s->last_instance_count;
    if (iv_remote_can_skip_unchanged(&skip)) {
      int scene_unbound = scene_ids.overflow ? 1 : 0;
      for (uint32_t i = 0; !scene_unbound && i < scene_ids.count; ++i) {
        uint32_t id = scene_ids.ids[i];
        if (!s->bound.count((int)id) || !iv_host_image_clean_sent(s->host, id)) scene_unbound = 1;
      }
      skip.scene_images_unbound = scene_unbound;
      if (!scene_unbound) skip.host_dirty = host_has_pending_updates(s->host, s->extra_unbinds_since_submit);
      if (iv_remote_can_skip_unchanged(&skip)) {
        ivo_fill_end(&batch);
        free(storage);
        iv_host_abort(s->host);
        drawing = NULL;
        --s->present_depth;
        result = IV_OK;
        return;
      }
    }
  }

  frame.instance_count = (uint32_t)count;

  s->image_frame_seq += 3;
  uint64_t scene_seq = s->image_frame_seq;
  uint64_t op_seq = scene_seq - 1;
  uint64_t dropped_op_seq = scene_seq - 2;
  uint64_t cur_frame_idx = frame_idx_of(scene_seq);

  if (lost) {
    if (!nested) {
      invalidate_present_baseline(s);
      for (uint32_t i = 0; i < scene_ids.count; ++i) {
        auto it = s->bound.find((int)scene_ids.ids[i]);
        if (it != s->bound.end()) it->second = scene_seq;
      }
      uint32_t lost_op_count = (sink.abi_version >= IV_WIRE_V2) ? batch.op_count : 0U;
      for (uint32_t i = 0; i < lost_op_count; ++i) {
        if (batch.ops[i].kind != IV_OP_LAYER_RENDER || !batch.ops[i].u.layer_render.instance_count) continue;
        const float *d = batch.ops[i].u.layer_render.instances;
        uint32_t n_op = batch.ops[i].u.layer_render.instance_count;
        for (uint32_t j = 0; j < n_op; ++j, d += IV_INSTANCE_FLOATS) {
          float tid = mb_inst_tid(d);
          if (!(tid > 0 && tid <= max_img && tid == truncf(tid)) || (uint32_t)tid == frame.backdrop) continue;
          auto it = s->bound.find((int)tid);
          if (it != s->bound.end() && it->second < op_seq) it->second = op_seq;
        }
      }
      s->committed_scene_seq = scene_seq;
      if (track_l0) add_tick_retry_wid(s->wid);
    }
    ivo_fill_end(&batch);
    free(storage);
    if (nested) {
      frame.instance_count = saved_inst_count;
      memcpy(frame.clear, saved_clear, sizeof(saved_clear));
      frame.damage_count = saved_damage_count;
    }
    --s->present_depth;
    result = IV_LIMIT;
    return;
  }

  if (!s->clear) {
    frame.clear[0] = (float)r;
    frame.clear[1] = (float)g;
    frame.clear[2] = (float)b;
    frame.clear[3] = 1;
  }
  if ((!nested && s->need_full) || ivo_owed(s->wid)) {
    s->full = 1;
    frame.damage_count = 0;
  }
  uint32_t eff_dmg = frame.damage_count;
  uint32_t allow_op_count = (sink.abi_version >= IV_WIRE_V2) ? batch.op_count : 0U;

  size_t op_prefix_bytes[IV_MAX_OPS + 1];
  op_prefix_bytes[0] = 0;
  for (uint32_t i = 0; i < allow_op_count; ++i)
    op_prefix_bytes[i + 1] = op_prefix_bytes[i] + ivo_op_wire_size(&batch.ops[i]);

  // --- Path P dry-run ---
  SimState sim_p;
  sim_state_init(&sim_p, s);
  uint32_t k_parent = 0;
  int parent_drain_reachable = 0;
  PathPOutcome p_out = sim_run_path_p(&sim_p, &scene_ids, batch.ops, allow_op_count, op_prefix_bytes, eff_dmg,
                                      (uint32_t)count, scene_seq, op_seq, cur_frame_idx, max_img, frame.backdrop,
                                      &k_parent, &parent_drain_reachable);

  int use_path_f = 0;
  uint32_t path_p_target_k = k_parent;
  int path_p_is_replaced = (p_out == PATH_P_REPLACED);

  if (p_out == PATH_P_FAILED) {
    use_path_f = 1;
  } else if (p_out == PATH_P_OK) {
    int p_lossless = sim_ops_prefix_lossless(&sim_p.host, batch.ops, k_parent, max_img, frame.backdrop);
    if (p_lossless) {
      if (k_parent == 0 && allow_op_count > 0) {
        SimState sim_f;
        sim_state_init(&sim_f, s);
        PathFResult fres = sim_run_path_f(&sim_f, &scene_ids, batch.ops, allow_op_count, op_prefix_bytes, eff_dmg,
                                          (uint32_t)count, scene_seq, op_seq, dropped_op_seq, max_img, frame.backdrop);
        if (fres.ok) {
          IdList head_ready = {};
          collect_op_ready_images(&batch.ops[0], max_img, frame.backdrop, &head_ready, NULL, NULL);
          int preserves_head_clean = 1;
          uint32_t p_bound_missing = 0, f_bound_missing = 0;
          for (uint32_t i = 0; i < head_ready.count; ++i) {
            uint32_t id = head_ready.ids[i];
            if (iv_host_image_clean_sent(s->host, id) && !iv_host_sim_has_pixels(&sim_f.host, id))
              preserves_head_clean = 0;
            if (!id_list_has(&entry_live_ids, id)) {
              if (iv_host_sim_has_pixels(&sim_p.host, id)) ++p_bound_missing;
              if (iv_host_sim_has_pixels(&sim_f.host, id)) ++f_bound_missing;
            }
          }
          int strictly_advances = (fres.k_f >= 1U) || (preserves_head_clean && f_bound_missing > p_bound_missing) ||
                                  (p_bound_missing == 0 && fres.did_prep_evict);
          int zero_extra_evict = 1;
          for (uint32_t i = 0; i < entry_live_ids.count; ++i) {
            uint32_t id = entry_live_ids.ids[i];
            if (iv_host_sim_has_pixels(&sim_p.host, id) && !iv_host_sim_has_pixels(&sim_f.host, id)) {
              zero_extra_evict = 0;
              break;
            }
          }
          int retransmit = (batch.ops_first_seq <= ivo_g.sent_op_seq);
          if (strictly_advances && (zero_extra_evict || retransmit)) use_path_f = 1;
        }
      }
    } else {
      if (!parent_drain_reachable) {
        use_path_f = 1;
      } else {
        SimState sim_full;
        sim_state_init(&sim_full, s);
        sim_drain_drops(&sim_full);
        uint32_t k_full = 0;
        PathPOutcome full_out = sim_run_path_p(&sim_full, &scene_ids, batch.ops, allow_op_count, op_prefix_bytes,
                                               eff_dmg, (uint32_t)count, scene_seq, op_seq, cur_frame_idx, max_img,
                                               frame.backdrop, &k_full, NULL);
        if (full_out != PATH_P_OK ||
            !sim_ops_prefix_lossless(&sim_full.host, batch.ops, k_full, max_img, frame.backdrop)) {
          use_path_f = 1;
        } else {
          uint32_t k_lossless = 0;
          for (uint32_t k = k_parent; k > 0; --k) {
            uint32_t cand = k - 1;
            if (sim_ops_prefix_lossless(&sim_p.host, batch.ops, cand, max_img, frame.backdrop) &&
                iv_host_sim_encode(&sim_p.host, eff_dmg, (uint32_t)count, op_prefix_bytes[cand]) == IV_OK) {
              k_lossless = cand;
              break;
            }
          }
          SimState sim_f;
          sim_state_init(&sim_f, s);
          PathFResult fres = sim_run_path_f(&sim_f, &scene_ids, batch.ops, allow_op_count, op_prefix_bytes, eff_dmg,
                                            (uint32_t)count, scene_seq, op_seq, dropped_op_seq, max_img,
                                            frame.backdrop);
          int route_f = 0;
          if (fres.ok) {
            int cond_i = 1;
            for (uint32_t i = 0; i < entry_live_ids.count; ++i) {
              uint32_t id = entry_live_ids.ids[i];
              if (iv_host_sim_has_pixels(&sim_full.host, id) && !iv_host_sim_has_pixels(&sim_f.host, id)) {
                cond_i = 0;
                break;
              }
            }
            int cond_ii = 0;
            if (k_lossless == 0 && batch.ops_first_seq <= ivo_g.sent_op_seq) {
              if (fres.k_f >= 1U) {
                cond_ii = 1;
              } else {
                IdList head_ready = {};
                collect_op_ready_images(&batch.ops[0], max_img, frame.backdrop, &head_ready, NULL, NULL);
                int preserves_clean = 1;
                uint32_t f_bound_missing = 0;
                for (uint32_t i = 0; i < head_ready.count; ++i) {
                  uint32_t id = head_ready.ids[i];
                  if (iv_host_image_clean_sent(s->host, id) && !iv_host_sim_has_pixels(&sim_f.host, id))
                    preserves_clean = 0;
                  if (!id_list_has(&entry_live_ids, id) && iv_host_sim_has_pixels(&sim_f.host, id)) ++f_bound_missing;
                }
                if (preserves_clean &&
                    (f_bound_missing >= 1U || (fres.did_prep_evict && sim_f.host.image_count < entry_live_count)))
                  cond_ii = 1;
              }
            }
            if (cond_i || cond_ii) route_f = 1;
          }
          if (route_f) use_path_f = 1;
          else path_p_target_k = k_lossless;
        }
      }
    }
  }

  // --- Execute chosen path ---
  int head_preuploaded = 0;
  uint32_t initial_op_count = 0;
  iv_result bind_rc = IV_OK;

  if (!use_path_f) {
    IdList scene_missing = {};
    for (uint32_t i = 0; i < scene_ids.count; ++i) {
      uint32_t id = scene_ids.ids[i];
      if (s->bound.count((int)id)) {
        s->bound[(int)id] = scene_seq;
      } else {
        Image *im = image((int)id);
        if (!im || im->state != 1) { bind_rc = IV_INVALID; break; }
        id_list_add_sorted(&scene_missing, id);
      }
    }
    if (!nested) s->committed_scene_seq = scene_seq;
    if (bind_rc == IV_OK) {
      std::set<uint32_t> op_missing;
      for (uint32_t i = 0; i < allow_op_count; ++i) {
        if (batch.ops[i].kind != IV_OP_LAYER_RENDER || !batch.ops[i].u.layer_render.instance_count) continue;
        const float *d = batch.ops[i].u.layer_render.instances;
        uint32_t n_op = batch.ops[i].u.layer_render.instance_count;
        for (uint32_t j = 0; j < n_op; ++j, d += IV_INSTANCE_FLOATS) {
          float tid = mb_inst_tid(d);
          if (!(tid > 0 && tid <= max_img && tid == truncf(tid)) || (uint32_t)tid == frame.backdrop) continue;
          uint32_t id = (uint32_t)tid;
          if (s->bound.count((int)id)) {
            if (!id_list_has(&scene_ids, id)) s->bound[(int)id] = op_seq;
          } else if (!id_list_has(&scene_missing, id)) {
            Image *im = image((int)id);
            if (!im || im->state != 1) continue;
            op_missing.insert(id);
          }
        }
      }
      if (scene_missing.count > 0) {
        iv_host_res rs;
        iv_host_resources(s->host, &rs);
        while (rs.live_images + scene_missing.count > IV_MAX_UPDATES) {
          bind_rc = evict_image_parent(s, cur_frame_idx);
          if (bind_rc != IV_OK) break;
          iv_host_resources(s->host, &rs);
        }
        if (bind_rc == IV_OK) {
          uint32_t new_phys = host_count_new_phys(s->host, scene_missing.ids, scene_missing.count);
          if (rs.live_images + rs.tombstones + new_phys > IV_MAX_UPDATES && rs.tombstones > 0)
            bind_rc = drain_drops(s, packet, cur_frame_idx, 0, 0);
        }
        for (uint32_t i = 0; bind_rc == IV_OK && i < scene_missing.count; ++i) {
          bind_rc = host_bind_single_with_rule(s, scene_missing.ids[i], scene_seq, cur_frame_idx, 0, 0, packet, 0);
        }
      }
      for (uint32_t id : op_missing) {
        if (bind_rc != IV_OK) break;
        if (s->bound.count((int)id)) continue;
        Image *im = image((int)id);
        if (!im || im->state != 1) continue;
        iv_host_res rs;
        iv_host_resources(s->host, &rs);
        if (rs.live_images >= IV_MAX_UPDATES) {
          iv_result ev_rc = evict_image_parent(s, cur_frame_idx);
          if (ev_rc != IV_OK) {
            if (ev_rc != IV_LIMIT) bind_rc = ev_rc;
            break;
          }
        }
        iv_host_resources(s->host, &rs);
        unsigned need_phys = iv_host_image_has_tombstone(s->host, id) ? 0U : 1U;
        if (rs.live_images + rs.tombstones + need_phys > IV_MAX_UPDATES && rs.tombstones > 0) {
          iv_result dr_rc = drain_drops(s, packet, cur_frame_idx, 0, 0);
          if (dr_rc != IV_OK) {
            bind_rc = dr_rc;
            break;
          }
        }
        iv_result op_rc = host_bind_single_with_rule(s, id, op_seq, cur_frame_idx, 0, 0, packet, 1);
        if (op_rc != IV_OK && op_rc != IV_LIMIT) {
          bind_rc = op_rc;
          break;
        }
      }
    }
    initial_op_count = path_p_is_replaced ? 1U : path_p_target_k;
  } else {
    for (uint32_t i = 0; i < allow_op_count; ++i) {
      if (batch.ops[i].kind != IV_OP_LAYER_RENDER || !batch.ops[i].u.layer_render.instance_count) continue;
      uint64_t stamp = (i == 0) ? op_seq : dropped_op_seq;
      const float *d = batch.ops[i].u.layer_render.instances;
      uint32_t n_op = batch.ops[i].u.layer_render.instance_count;
      for (uint32_t j = 0; j < n_op; ++j, d += IV_INSTANCE_FLOATS) {
        float tid = mb_inst_tid(d);
        if (!(tid > 0 && tid <= max_img && tid == truncf(tid)) || (uint32_t)tid == frame.backdrop) continue;
        auto it = s->bound.find((int)tid);
        if (it != s->bound.end() && it->second < stamp) it->second = stamp;
      }
    }
    bind_rc = host_bind_scene_l2(s, &scene_ids, scene_seq, cur_frame_idx, packet);
    if (!nested) s->committed_scene_seq = scene_seq;

    uint32_t bound_prefix = 0;
    if (bind_rc == IV_OK) {
      for (uint32_t i = 0; i < allow_op_count; ++i) {
        IdList all_ready = {};
        collect_op_ready_images(&batch.ops[i], max_img, frame.backdrop, &all_ready, NULL, NULL);
        if (all_ready.overflow) break;
        IdList re_pin = {};
        IdList need = {};
        for (uint32_t k = 0; k < all_ready.count; ++k) {
          uint32_t id = all_ready.ids[k];
          auto it = s->bound.find((int)id);
          if (it != s->bound.end()) {
            if (it->second < op_seq) id_list_add_sorted(&re_pin, id);
          } else {
            id_list_add_sorted(&need, id);
          }
        }
        SimState st_now;
        sim_state_init(&st_now, s);
        uint32_t victims[IV_MAX_UPDATES];
        uint32_t vcount = sim_build_ordered_victims(&st_now, op_seq, &re_pin, victims);
        SimState trial;
        uint32_t v_joint = 0;
        int drained = 0;
        int fits_ok = sim_l3_try_bind_set(&st_now, need.ids, need.count, victims, vcount, op_seq, &trial, &v_joint,
                                          &drained);
        size_t probe_bytes = (i == 0) ? 0U : op_prefix_bytes[i + 1];
        if (fits_ok && iv_host_sim_encode(&trial.host, eff_dmg, (uint32_t)count, probe_bytes) == IV_OK) {
          for (uint32_t v = 0; v < v_joint && bind_rc == IV_OK; ++v) bind_rc = unbind_image(s, (int)victims[v]);
          if (bind_rc == IV_OK && drained) {
            iv_host_res rs;
            iv_host_resources(s->host, &rs);
            if (rs.tombstones > 0) bind_rc = drain_drops(s, packet, cur_frame_idx, 1, op_seq);
          }
          for (uint32_t k = 0; k < re_pin.count; ++k) s->bound[(int)re_pin.ids[k]] = op_seq;
          for (uint32_t k = 0; bind_rc == IV_OK && k < need.count; ++k) {
            bind_rc = host_bind_single_with_rule(s, need.ids[k], op_seq, cur_frame_idx, 1, op_seq, packet, 0);
          }
          if (bind_rc != IV_OK) break;
          bound_prefix = i + 1;
          continue;
        }
        if (i == 0 && fits_ok) {
          uint32_t sorted_need[IV_MAX_UPDATES];
          memcpy(sorted_need, need.ids, need.count * sizeof(uint32_t));
          sort_ids_desc_bytes_asc_id(sorted_need, need.count);
          uint32_t accepted[IV_MAX_UPDATES];
          uint32_t acc_count = 0;
          uint32_t best_evict = 0;
          int best_drain = 0;
          for (uint32_t k = 0; k < need.count; ++k) {
            accepted[acc_count] = sorted_need[k];
            SimState cand;
            uint32_t ce = 0;
            int cd = 0;
            if (sim_l3_try_bind_set(&st_now, accepted, acc_count + 1U, victims, vcount, op_seq, &cand, &ce, &cd) &&
                iv_host_sim_encode(&cand.host, eff_dmg, (uint32_t)count, 0U) == IV_OK) {
              best_evict = ce;
              best_drain = cd;
              ++acc_count;
            }
          }
          if (acc_count > 0) {
            for (uint32_t v = 0; v < best_evict && bind_rc == IV_OK; ++v) bind_rc = unbind_image(s, (int)victims[v]);
            if (bind_rc == IV_OK && best_drain) {
              iv_host_res rs;
              iv_host_resources(s->host, &rs);
              if (rs.tombstones > 0) bind_rc = drain_drops(s, packet, cur_frame_idx, 1, op_seq);
            }
            for (uint32_t k = 0; k < re_pin.count; ++k) s->bound[(int)re_pin.ids[k]] = op_seq;
            for (uint32_t k = 0; bind_rc == IV_OK && k < acc_count; ++k) {
              bind_rc = host_bind_single_with_rule(s, accepted[k], op_seq, cur_frame_idx, 1, op_seq, packet, 0);
            }
            head_preuploaded = 1;
            break;
          }
          if (v_joint > 0) {
            SimState prep = st_now;
            uint32_t best_m = 0;
            for (uint32_t m = 1; m <= v_joint; ++m) {
              int idx = sim_find(&prep, victims[m - 1]);
              if (idx < 0 || sim_unbind_at(&prep, (uint32_t)idx) != IV_OK) break;
              if (iv_host_sim_encode_delta(&prep.host, eff_dmg, (uint32_t)count, 0U) == IV_OK) best_m = m;
            }
            if (best_m > 0) {
              for (uint32_t v = 0; v < best_m && bind_rc == IV_OK; ++v) bind_rc = unbind_image(s, (int)victims[v]);
              for (uint32_t k = 0; k < re_pin.count; ++k) s->bound[(int)re_pin.ids[k]] = op_seq;
              head_preuploaded = 1;
              break;
            }
          }
        }
        break;
      }
      if (bound_prefix == 0 && !head_preuploaded) {
        demote_op_seq_unreferenced(s, NULL, 0, max_img, frame.backdrop, op_seq, dropped_op_seq);
      }
    }
    initial_op_count = bound_prefix;
  }

  if (bind_rc != IV_OK) {
    result = bind_rc;
    ivo_fill_end(&batch);
    free(storage);
    if (nested) {
      rollback_nested_images(s, &entry_live_ids, entry_ages);
      frame.instance_count = saved_inst_count;
      memcpy(frame.clear, saved_clear, sizeof(saved_clear));
      frame.damage_count = saved_damage_count;
    } else {
      invalidate_present_baseline(s);
      if (track_l0) add_tick_retry_wid(s->wid);
    }
    --s->present_depth;
    diagnose(s, IV_DIAG_IMAGE_FAILED, result, 0);
    return;
  }

  // Real-host verification of executable op prefix: never emit a LAYER_RENDER with a missing ready image.
  // Preserve v29 Case 2 synchronous REPLACED when real host confirms both delta and FULL exceed IV_MAX_BYTES.
  int force_sync_replace = 0;
  if (sink.abi_version >= IV_WIRE_V2 && initial_op_count > 0) {
    uint32_t verified = 0;
    for (uint32_t i = 0; i < initial_op_count; ++i) {
      int ok = 1;
      if (batch.ops[i].kind == IV_OP_LAYER_RENDER && batch.ops[i].u.layer_render.instance_count) {
        const float *d = batch.ops[i].u.layer_render.instances;
        uint32_t n_op = batch.ops[i].u.layer_render.instance_count;
        for (uint32_t j = 0; j < n_op; ++j, d += IV_INSTANCE_FLOATS) {
          float tid = mb_inst_tid(d);
          if (!(tid > 0 && tid <= max_img && tid == truncf(tid)) || (uint32_t)tid == frame.backdrop) continue;
          uint32_t id = (uint32_t)tid;
          Image *im = image((int)id);
          if (!im || im->state != 1) continue;
          if (!iv_host_image_has_pixels(s->host, id)) {
            ok = 0;
            break;
          }
        }
      }
      if (!ok) break;
      verified = i + 1;
    }
    if (verified < initial_op_count) {
      int clear_ok = 1;
      for (int ci = 0; ci < 4; ++ci)
        if (!isfinite(frame.clear[ci]) || frame.clear[ci] < 0.0f || frame.clear[ci] > 1.0f) clear_ok = 0;
      if (clear_ok && !use_path_f && path_p_is_replaced && verified == 0 &&
          ivo_can_replace_head(frame.damage_count, (uint32_t)frame.instance_count)) {
        iv_host_sim real_sim;
        iv_host_sim_init(&real_sim, s->host, s->extra_unbinds_since_submit);
        if (iv_host_sim_encode(&real_sim, frame.damage_count, (uint32_t)frame.instance_count, op_prefix_bytes[1]) ==
            IV_LIMIT) {
          force_sync_replace = 1;
        }
      }
      if (!force_sync_replace) {
        initial_op_count = verified;
        demote_op_seq_unreferenced(s, initial_op_count ? batch.ops : NULL, initial_op_count, max_img, frame.backdrop,
                                   op_seq, dropped_op_seq);
      }
    }
  }

  if (sink.abi_version >= IV_WIRE_V2) {
    frame.op_count = initial_op_count;
    frame.ops_first_seq = initial_op_count ? batch.ops_first_seq : 0;
    frame.ops = initial_op_count ? batch.ops : NULL;
    frame.ops_bytes = 0;
    frame.ops_wire = NULL;
  } else {
    frame.op_count = 0;
    frame.ops_first_seq = 0;
    frame.ops = NULL;
    frame.ops_bytes = 0;
    frame.ops_wire = NULL;
  }

  uint64_t saved_stream_gen = ivo_g.stream_gen;
  size_t floats = (size_t)count * IV_INSTANCE_FLOATS;
  int retrying = 0;
  int replaced_continuation = 0;
  int replaced_fallback_raw = 0;

  for (;;) {
    if (force_sync_replace) {
      force_sync_replace = 0;
      result = IV_LIMIT;
    } else {
#ifdef IV_REMOTE_WIN_TEST_HOOKS
      if (fail_next_encode_for_test) {
        fail_next_encode_for_test = 0;
        result = IV_NO_SPACE;
      } else
#endif
      if (frame.origin_x != 0 || frame.origin_y != 0)
        result = iv_layout_encode(s->host, &frame, data, floats, packet, sizeof(packet), &length, &lease);
      else
        result = iv_host_encode(s->host, &frame, data, floats, packet, sizeof(packet), &length, &lease);
    }
    if (retrying && result == IV_STALE) {
      result = IV_LIMIT;
      break;
    }
    if (result != IV_LIMIT) break;

    if (frame.op_count > 1U) {
      frame.op_count /= 2U;
      demote_op_seq_unreferenced(s, batch.ops, frame.op_count, max_img, frame.backdrop, op_seq, dropped_op_seq);
      retrying = 1;
      continue;
    }
    if (frame.op_count == 1U) {
      if (ivo_can_replace_head(frame.damage_count, (uint32_t)frame.instance_count)) {
        saved_stream_gen = ivo_g.stream_gen;
        int shrink = ivo_shrink(&batch, 1U, frame.damage_count, (uint32_t)frame.instance_count);
        if (shrink == IVO_SHRINK_REPLACED) {
          retrying = 1;
          if (drawing != s || !iv_host_is_drawing(s->host)) {
            result = IV_LIMIT;
            break;
          }
          if (saved_stream_gen != ivo_g.stream_gen) {
            frame.op_count = 0;
            frame.ops_first_seq = 0;
            frame.ops = NULL;
            ivo_mark_owed(s->wid);
          }
          iv_result rebind_rc = host_bind_scene_l2(s, &scene_ids, scene_seq, cur_frame_idx, packet);
          if (rebind_rc != IV_OK) {
            result = rebind_rc;
            break;
          }
          replaced_continuation = 1;
          replaced_fallback_raw = 0;
          continue;
        }
      }
      if (!use_path_f || replaced_continuation) {
        frame.op_count = 0;
        frame.ops_first_seq = 0;
        frame.ops = NULL;
        retrying = 1;
        continue;
      }
      SimState try1;
      sim_state_init(&try1, s);
      size_t one_op_bytes = frame.ops ? ivo_op_wire_size(&frame.ops[0]) : 0U;
      int can_fit1 = 0;
      while (sim_evict_below(&try1, op_seq) == IV_OK) {
        if (iv_host_sim_encode(&try1.host, frame.damage_count, (uint32_t)frame.instance_count, one_op_bytes) == IV_OK) {
          can_fit1 = 1;
          break;
        }
      }
      if (can_fit1) {
        iv_result ev = evict_image_below(s, op_seq);
        if (ev == IV_OK) {
          retrying = 1;
          continue;
        }
      }
      frame.op_count = 0;
      frame.ops_first_seq = 0;
      frame.ops = NULL;
      demote_op_seq_unreferenced(s, NULL, 0, max_img, frame.backdrop, op_seq, dropped_op_seq);
      retrying = 1;
      continue;
    }

    retrying = 1;
    iv_result eviction;
    if ((!use_path_f && !replaced_continuation) || (replaced_continuation && !replaced_fallback_raw)) {
      eviction = evict_image_parent(s, cur_frame_idx);
      if (eviction == IV_LIMIT && replaced_continuation) {
        replaced_fallback_raw = 1;
        demote_op_seq_unreferenced(s, NULL, 0, max_img, frame.backdrop, op_seq, dropped_op_seq);
        eviction = evict_image_no_ops(s, scene_seq);
      }
    } else {
      eviction = evict_image_no_ops(s, scene_seq);
    }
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
  frame.ops_bytes = 0;
  frame.ops_wire = NULL;
  free(storage);

  if (result != IV_OK) {
    ivo_fill_end(&batch);
    if (nested) {
      rollback_nested_images(s, &entry_live_ids, entry_ages);
      frame.instance_count = saved_inst_count;
      memcpy(frame.clear, saved_clear, sizeof(saved_clear));
      frame.damage_count = saved_damage_count;
    } else {
      invalidate_present_baseline(s);
      if (track_l0) add_tick_retry_wid(s->wid);
    }
    --s->present_depth;
    diagnose(s, IV_DIAG_ENCODE_FAILED, result, 0);
    return;
  }

  if (nested) s->committed_scene_seq = scene_seq;
  s->extra_unbinds_since_submit = 0;
  int had_force = s->force_present;
  s->force_present = 0;
  drawing = NULL;
  iv_remote_slots_assign(&s->frames, &lease, frame.ticket);
  if (!sink.packet(sink.context, &lease, packet, length)) {
    s->force_present = s->force_present || had_force;
    invalidate_present_baseline(s);
    ivo_fill_end(&batch);
    iv_remote_retire(&lease, IV_CANCELED);
    result = IV_NO_SPACE;
    if (track_l0) add_tick_retry_wid(s->wid);
    --s->present_depth;
    diagnose(s, IV_DIAG_ENCODE_FAILED, result, 0);
    return;
  }
  s->has_submitted = 1;
  if (!nested) s->need_full = 0;
  memcpy(s->last_clear, frame.clear, sizeof(s->last_clear));
  s->last_backdrop = frame.backdrop;
  s->last_instance_count = (uint32_t)count;
  s->last_op_seq = ivo_g.next_op_seq;
  s->last_stream_gen = ivo_g.stream_gen;
  s->atlas_retry = 0;
  if (saved_stream_gen == ivo_g.stream_gen) {
    ivo_sent(&batch, sent_ops, s->wid);
    if (track_l0) {
      if (ivo_g.sent_op_seq > entry_prev_sent) tick_progress = 1;
      if (s->head_max_clean_stream_gen != entry_stream_gen ||
          s->head_max_clean_frame_gen != entry_frame_gen ||
          s->head_max_clean_seq != entry_head_seq) {
        s->head_max_clean_stream_gen = entry_stream_gen;
        s->head_max_clean_frame_gen = entry_frame_gen;
        s->head_max_clean_seq = entry_head_seq;
        s->head_max_clean_deps = 0;
      }
      uint32_t post_clean = 0;
      for (uint32_t i = 0; i < entry_head_ready_ids.count; ++i)
        if (iv_host_image_clean_sent(s->host, entry_head_ready_ids.ids[i])) ++post_clean;
      if (post_clean > s->head_max_clean_deps) {
        s->head_max_clean_deps = post_clean;
        tick_progress = 1;
      }
      if ((size_t)sent_ops < ivo_g.unacked_ops.count) add_tick_retry_wid(s->wid);
    }
  } else {
    ivo_fill_end(&batch);
    ivo_mark_owed(s->wid);
    if (track_l0) add_tick_retry_wid(s->wid);
  }
  --s->present_depth;
}

// The atlas is process-wide: a different surface's cached images may have blocked this upload before the
// requesting surface even presented.
static void recover_atlas(Surface *s) {
  // Step 1: evict all unused images (age < committed_scene_seq - 1) across surfaces.
  int evicted = 0;
  for (int i = 1; i <= MaxSurfaces; i++) {
    Surface *other = surfaces[i];
    if (!other) continue;
    uint64_t cut = other->committed_scene_seq > 1 ? other->committed_scene_seq - 1 : 0;
    std::vector<int> stale;
    for (auto &b : other->bound)
      if (b.second < cut) stale.push_back(b.first);
    for (int id : stale) {
      iv_result rc = unbind_image(other, id);
      if (rc == IV_OK) evicted = 1;
      else diagnose(other, IV_DIAG_IMAGE_FAILED, rc, 0);
    }
  }
  if (evicted) {
    s->atlas_retry = 1;
    schedule(s);
    return;
  }
  // Step 2: allow one reset retry even without an eviction.
  if (!s->atlas_retry) {
    s->atlas_retry = 1;
    schedule(s);
    return;
  }
  // Step 3: post-reset op-only yield, one image at a time on surfaces blocking the atlas.
  for (int i = 1; i <= MaxSurfaces; i++) {
    Surface *other = surfaces[i];
    if (!other || !other->host || !iv_host_atlas_blocked(other->host)) continue;
    while (iv_host_atlas_blocked(other->host)) {
      iv_result rc = evict_image_below(other, other->committed_scene_seq);
      if (rc == IV_OK) evicted = 1;
      else {
        if (rc != IV_LIMIT) diagnose(other, IV_DIAG_IMAGE_FAILED, rc, 0);
        break;
      }
    }
  }
  if (evicted) schedule(s);
  else diagnose(s, IV_DIAG_ENCODE_FAILED, IV_LIMIT, 0);
}

iv_result iv_remote_tick(double ms) {
  if (ticking || current) return IV_NO_SPACE;
  if (!configured || !isfinite(ms)) return IV_INVALID;
  ++busy;
  ticking = 1;  // (from here: calls posted while the inbox is taken in wait for the next tick, a nested tick refused)
  drain();
  ivo_tick();
  scheduled_in_tick = scheduled_external = 0;
  tick_attempted = tick_progress = tick_head_unresidable = 0;
  tick_retry_count = 0;
  tick_head_stream_gen = ivo_g.stream_gen;
  tick_head_seq = ivo_g.unacked_ops.count > 0 ? ivo_g.unacked_ops.items[0].seq : 0;
  tick_prev_sent_op_seq = ivo_g.sent_op_seq;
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
      s->full = s->dirty_told = s->pending = 0;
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
        invalidate_present_baseline(s);
        result = IV_LIMIT;
        recover_atlas(s);
      }
    } else mb_text_window(NULL);
    if (result != IV_OK) rc = result;
  }

  int need_reset = 0;
  double reset_at = 0.0;
  if (tick_head_unresidable && ivo_g.stream_gen == tick_head_stream_gen &&
      ivo_g.unacked_ops.count > 0 && ivo_g.unacked_ops.items[0].seq == tick_head_seq) {
    bool req = false;
    double sat = 0.0;
    if (ivo_settle_head_to_drop(tick_head_stream_gen, tick_head_seq, &req, &sat)) {
      for (int i = 0; i < tick_retry_count; ++i) {
        ivo_mark_owed(tick_retry_wids[i]);
        schedule(surface(tick_retry_wids[i]));
      }
      if (req) { need_reset = 1; reset_at = sat; }
    }
  } else if (tick_attempted) {
    if (tick_progress || ivo_g.sent_op_seq > tick_prev_sent_op_seq) {
      ivo_g.head_stall_seq = 0;
      ivo_g.head_stall_ticks = 0;
    } else if (ivo_g.stream_gen == tick_head_stream_gen && ivo_g.unacked_ops.count > 0 &&
               ivo_g.unacked_ops.items[0].seq == tick_head_seq) {
      if (ivo_g.head_stall_seq != tick_head_seq) {
        ivo_g.head_stall_seq = tick_head_seq;
        ivo_g.head_stall_ticks = 1;
      } else {
        ++ivo_g.head_stall_ticks;
      }
      for (int i = 0; i < tick_retry_count; ++i) ivo_mark_owed(tick_retry_wids[i]);
      if (ivo_g.head_stall_ticks >= 4U) {
        bool req = false;
        double sat = 0.0;
        if (ivo_settle_head_to_drop(tick_head_stream_gen, tick_head_seq, &req, &sat)) {
          for (int i = 0; i < tick_retry_count; ++i) {
            ivo_mark_owed(tick_retry_wids[i]);
            schedule(surface(tick_retry_wids[i]));
          }
          if (req) { need_reset = 1; reset_at = sat; }
        }
      }
    }
  }

  ticking = 0;
  if (need_reset) ivo_request_reset(reset_at);
  --busy;
  free_doomed();
  return rc;
}

// ---- Windowless input ----

// What takes the widgets now has none of them: whatever was told before let go of, and each surface told whole. From
// within a tick or a callback the app is asked for it, and tells it with its next frame.
static void ax_tell_whole(void) {
  for (int id = 1; id <= MaxSurfaces; id++) {
    Surface *s = surface(id);
    if (!s) continue;
    if (ticking || current) {
      s->actions.push_back("{\"action\":\"resend\",\"wid\":" + std::to_string(id) + "}");
      schedule(s);
      continue;
    }
    Dispatch d(s, -1, -1);
    ax_letting_go = 1;
    ivr_ax_now(id);
    ax_letting_go = 0;
    if (!ivr_ax_now(id)) schedule(s);
  }
}

iv_result iv_remote_set_input_callbacks(const iv_remote_input_v1 *callbacks) {
  iv_remote_input_v1 valid;
  iv_result rc = iv_remote_validate_input_v1(callbacks, &valid);
  if (rc != IV_OK) return rc;
  bool another = valid.set_ax_tree != input_cb.set_ax_tree || valid.context != input_cb.context;
  input_cb = valid;
  if (another && valid.set_ax_tree && !ax_inactive) ax_tell_whole();
  return IV_OK;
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

iv_result iv_remote_set_ax_active(int active) {
  if (ticking || current) return IV_BUSY;
  if (!active == ax_inactive) return IV_OK;
  ax_inactive = !active;
  if (active) {
    if (input_cb.set_ax_tree) ax_tell_whole();
    return IV_OK;
  }
  // What the app keeps of what it told is let go of, whether or not anything takes it still.
  for (int id = 1; id <= MaxSurfaces; id++) {
    Surface *s = surface(id);
    if (!s) continue;
    Dispatch d(s, -1, -1);
    ivr_ax_now(id);
  }
  return IV_OK;
}

void iv_remote_get_ax_counts(iv_remote_ax_counts *out) {
  if (!out) return;
  *out = ax_counts;
  out->active = !ax_inactive;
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

void ivr_haptic(int kind) { (void)kind; }

// The tree is made for an embedder that takes it (set_ax_tree) while something reads it, or, for one that never says
// what does, while actions wait. Asked once as a frame begins, and for an answer at once.
int ivr_ax_enabled(void) {
  int on = current && !ax_inactive && !ax_letting_go && (input_cb.set_ax_tree || !current->actions.empty());
  if (on) ax_counts.passes++;
  return on;
}
void ivr_ax_tree(const char *p, int n) {
  if (!current || !input_cb.set_ax_tree || n < 0) return;
  ax_counts.updates++;
  ax_counts.bytes += (uint64_t)n;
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
int ivr_gpu3d_pipeline_status(int id) { return ivo_gpu3d_pipeline_status(id); }

int ivr_gpu3d_pass_run(int wid, int target_layer_id, int phys_w, int phys_h, int flags,
                       const uint8_t *pass_bytes, int pass_len) {
  return ivo_gpu3d_pass_run(wid, target_layer_id, phys_w, phys_h, flags, pass_bytes, pass_len);
}
void ivr_gpu3d_reset(int wid) { ivo_gpu3d_reset(wid); }
int ivr_gpu3d_last_error(void) { return ivo_gpu3d_last_error(); }
void ivr_gpu3d_refused(void) { ivo_gpu3d_refused(); }

}  // extern "C"
